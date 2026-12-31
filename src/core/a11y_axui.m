/*
 * metadesk — a11y_axui.m
 * macOS accessibility backend: AXUIElement (spec §2.3.2).
 *
 * Uses the macOS Accessibility API to:
 *   1. Check md_macos_accessibility_allowed() for permissions
 *   2. Walk the AX hierarchy of every GUI application
 *   3. Extract: AXRole, AXTitle/AXDescription, AXFrame, AXEnabled etc.
 *   4. Build an MdA11yNode tree
 *   5. Act on one exact element by its id: AXPress, menu AXPick, AXFocused,
 *      row AXSelected, AXRaise, or a coordinate click at a point whose
 *      native hit was just verified to be that element (or part of it)
 *   6. AXObserver change notifications, one observer per GUI app, following
 *      app launches and terminations through NSWorkspace KVO
 *
 * Serialization is handled by the platform-agnostic a11y.c.
 *
 * Requires the user to list the host under System Settings > Privacy &
 * Security > Accessibility (named Device Control and Data Access from
 * macOS 27; see md_macos_accessibility_pane()).
 *
 * Built as Objective-C (.m) for NSWorkspace, NSRunningApplication.
 */
#include "a11y.h"

#include "macos_permissions.h"
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <pthread.h>
#include <time.h>
#include "log.h"
#define MD_LOG_TAG "a11y_axui"

/* Maximum tree depth to prevent infinite recursion */
#define MD_AX_MAX_DEPTH 32

/* Maximum children per node */
#define MD_AX_MAX_CHILDREN 256

/* Children read for a single-node resolve (an action result's neighbourhood) */
#define MD_AX_RESOLVE_MAX_CHILDREN 24

/* Elements visited when an id is not in the last walk's registry */
#define MD_AX_SEARCH_BUDGET 20000

/* Ancestors of a target that may answer a hit test for it: a label inside a
 * cell inside a row, or inside a button. Containers never qualify. */
#define MD_AX_HIT_ANCESTOR_HOPS 2

/* Bound each AX IPC used to register observers, so a launching or hung app
 * costs about a second instead of the default six per notification. */
#define MD_AX_REGISTER_TIMEOUT_S 1.0f

/* Stop issuing walk IPC after the deadline. An IPC already in flight can
 * extend it by up to one messaging timeout. */
#define MD_AX_WALK_TIMEOUT_S 0.5f
#define MD_AX_WALK_MAX_NODES 4096
#define MD_AX_WALK_MAX_NS (2 * NSEC_PER_SEC)

/* Older SDKs do not expose the generic AXCreated name, but AX accepts
 * notification names as CFStrings. We still also register AXWindowCreated below
 * because that is the public macOS window-creation notification. */
#ifndef kAXCreatedNotification
#define kAXCreatedNotification CFSTR("AXCreated")
#endif

/* ── Backend-private state ───────────────────────────────────── */

typedef struct {
    pid_t              pid;
    AXUIElementRef     app_elem;
    AXObserverRef      observer;
    CFRunLoopSourceRef source;
} AXObserverRecord;

typedef struct {
    int                connected;
    uint64_t           next_id;          /* atomic */
    MdA11yCtx         *ctx;
    /* Serialises desktop walks only. Actions, resolves and app tracking
     * never wait for a walk, which can take seconds on a busy desktop. */
    pthread_mutex_t    walk_lock;
    /* id (CFString) → AXUIElementRef, rebuilt by every full walk. */
    pthread_mutex_t    registry_lock;
    CFMutableDictionaryRef registry;
    CFMutableDictionaryRef query_registry; /* last scoped/depth-limited walk */
    /* Observers, the event thread and app tracking. */
    pthread_mutex_t    lock;
    AXObserverRecord  *observers;
    size_t             observer_count;
    size_t             observer_capacity;
    pid_t             *known_pids;       /* GUI apps seen by the last reconcile */
    size_t             known_count;
    pid_t             *quiet_pids;       /* unsupported apps, logged once */
    size_t             quiet_count;
    size_t             quiet_capacity;
    pthread_t          event_thread;
    int                event_thread_started;
    CFRunLoopRef       event_run_loop;
    int                stop_requested;   /* set before CFRunLoopRun races */
    int                reconcile_pending;/* app change seen before the loop ran */
    int                subscribed;       /* observers registered; the callback
                                          * itself lives on the MdA11yCtx */
    void              *tracker;          /* retained MDAXAppTracker */
} AXUIState;

/* ── Helpers ─────────────────────────────────────────────────── */

static char *make_node_id(AXUIState *st) {
    char buf[32];
    snprintf(buf, sizeof(buf), "n%lu",
             (unsigned long)__atomic_fetch_add(&st->next_id, 1, __ATOMIC_RELAXED));
    return strdup(buf);
}

/* Typed AX mappings: no raw native role escapes into a tree. */
static const struct { const char *ax_role; enum MdA11yRole role; } ax_roles[] = {
    { "AXApplication", MD_A11Y_ROLE_APPLICATION },
    { "AXWindow", MD_A11Y_ROLE_WINDOW },
    { "AXButton", MD_A11Y_ROLE_BUTTON },
    { "AXCheckBox", MD_A11Y_ROLE_CHECK_BOX },
    { "AXRadioButton", MD_A11Y_ROLE_RADIO_BUTTON },
    { "AXTextField", MD_A11Y_ROLE_TEXT },
    { "AXTextArea", MD_A11Y_ROLE_TEXT },
    { "AXStaticText", MD_A11Y_ROLE_LABEL },
    { "AXImage", MD_A11Y_ROLE_IMAGE },
    { "AXGroup", MD_A11Y_ROLE_PANEL },
    { "AXList", MD_A11Y_ROLE_LIST },
    { "AXTable", MD_A11Y_ROLE_TABLE },
    { "AXRow", MD_A11Y_ROLE_TABLE_ROW },
    { "AXColumn", MD_A11Y_ROLE_TABLE_COLUMN },
    { "AXCell", MD_A11Y_ROLE_TABLE_CELL },
    { "AXScrollArea", MD_A11Y_ROLE_SCROLL_PANE },
    { "AXScrollBar", MD_A11Y_ROLE_SCROLL_BAR },
    { "AXSlider", MD_A11Y_ROLE_SLIDER },
    { "AXMenuBar", MD_A11Y_ROLE_MENU },
    { "AXMenu", MD_A11Y_ROLE_MENU },
    { "AXMenuItem", MD_A11Y_ROLE_MENU_ITEM },
    { "AXToolbar", MD_A11Y_ROLE_TOOL_BAR },
    { "AXTabGroup", MD_A11Y_ROLE_PAGE_TAB_LIST },
    { "AXTab", MD_A11Y_ROLE_TAB },
    { "AXComboBox", MD_A11Y_ROLE_COMBO_BOX },
    { "AXPopUpButton", MD_A11Y_ROLE_COMBO_BOX },
    { "AXProgressIndicator", MD_A11Y_ROLE_PROGRESS_BAR },
    { "AXLink", MD_A11Y_ROLE_LINK },
    { "AXWebArea", MD_A11Y_ROLE_DOCUMENT_WEB },
    { "AXSheet", MD_A11Y_ROLE_DIALOG },
    { "AXDialog", MD_A11Y_ROLE_DIALOG },
    { "AXSplitGroup", MD_A11Y_ROLE_SPLIT_PANE },
    { "AXOutline", MD_A11Y_ROLE_TREE },
    { "AXOutlineRow", MD_A11Y_ROLE_TREE_ITEM },
    { "AXHeading", MD_A11Y_ROLE_HEADING },
    { "AXMenuBarItem", MD_A11Y_ROLE_MENU_ITEM },
    { "AXValueIndicator", MD_A11Y_ROLE_LABEL },
    { "AXSplitter", MD_A11Y_ROLE_SEPARATOR },
    { "AXDisclosureTriangle", MD_A11Y_ROLE_TOGGLE_BUTTON },
    { "AXMenuButton", MD_A11Y_ROLE_BUTTON },
    { "AXColorWell", MD_A11Y_ROLE_COLOR_CHOOSER },
    { "AXDateField", MD_A11Y_ROLE_DATE_EDITOR },
    { "AXTimeField", MD_A11Y_ROLE_DATE_EDITOR },
    { "AXIncrementor", MD_A11Y_ROLE_SPIN_BUTTON },
    { "AXLevelIndicator", MD_A11Y_ROLE_PROGRESS_BAR },
    { "AXBusyIndicator", MD_A11Y_ROLE_PROGRESS_BAR },
    { "AXGrid", MD_A11Y_ROLE_TABLE },
    { "AXDockItem", MD_A11Y_ROLE_BUTTON },
    { "AXRadioGroup", MD_A11Y_ROLE_PANEL },
    { "AXPopover", MD_A11Y_ROLE_DIALOG },
    { "AXListMarker", MD_A11Y_ROLE_LABEL },
    { "AXOpaqueProviderGroup", MD_A11Y_ROLE_PANEL },
    { "AXRuler", MD_A11Y_ROLE_UNKNOWN },
    { "AXRulerMarker", MD_A11Y_ROLE_UNKNOWN },
    { "AXUnknown", MD_A11Y_ROLE_UNKNOWN },
    { "AXSystemWide", MD_A11Y_ROLE_UNKNOWN },
};

/* Used by the native drift test; iterates the actual production mapping. */
size_t md_a11y_axui_role_mapping_count(void) {
    return sizeof(ax_roles) / sizeof(ax_roles[0]);
}
enum MdA11yRole md_a11y_axui_role_mapping_at(size_t index) {
    return index < md_a11y_axui_role_mapping_count()
        ? ax_roles[index].role : MD_A11Y_ROLE_UNKNOWN;
}
/* Bounded process-lifetime set. Once full, suppress new diagnostics rather
 * than logging repeatedly; store complete names to avoid truncation collisions. */
static void log_unmapped_role_once(const char *role) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static char *seen[32];
    static size_t count;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(seen[i], role) == 0) {
            pthread_mutex_unlock(&lock);
            return;
        }
    }
    if (count < sizeof(seen) / sizeof(seen[0])) {
        char *copy = strdup(role);
        if (copy) {
            seen[count++] = copy;
            MD_LOG_I("unmapped AX role: %s", role);
        }
    }
    pthread_mutex_unlock(&lock);
}

static const char *normalize_role(const char *ax_role) {
    if (ax_role) {
        for (size_t i = 0; i < md_a11y_axui_role_mapping_count(); i++)
            if (strcmp(ax_role, ax_roles[i].ax_role) == 0)
                return md_a11y_role_name(ax_roles[i].role);
        log_unmapped_role_once(ax_role);
    }
    return md_a11y_role_name(MD_A11Y_ROLE_UNKNOWN);
}

/* Native test seams exercise the production string mapping without CF. */
const char *md_a11y_axui_normalize_role(const char *ax_role) {
    return normalize_role(ax_role);
}
const char *md_a11y_axui_native_role_at(size_t index) {
    return index < md_a11y_axui_role_mapping_count() ? ax_roles[index].ax_role : NULL;
}

/* ── Tree walking ────────────────────────────────────────────── */

/* Batch-fetch multiple AX attributes in one IPC round-trip.
 * Returns a CFArrayRef of attribute values (caller must CFRelease).
 * Missing/errored attributes appear as kCFNull in the array. */
static CFArrayRef ax_copy_multi(AXUIElementRef elem, CFArrayRef attrs, AXError *error) {
    CFArrayRef values = NULL;
    *error = AXUIElementCopyMultipleAttributeValues(elem, attrs,
                      0 /* options */, &values);
    if (*error != kAXErrorSuccess) {
        if (values) CFRelease(values);
        return NULL;
    }
    return values;
}

/* Extract a CFStringRef from a batch result array at index, or NULL. */
static char *batch_get_string(CFArrayRef values, CFIndex idx) {
    if (!values || idx >= CFArrayGetCount(values)) return NULL;
    CFTypeRef val = CFArrayGetValueAtIndex(values, idx);
    if (!val || val == kCFNull) return NULL;
    if (CFGetTypeID(val) != CFStringGetTypeID()) return NULL;
    CFStringRef str = (CFStringRef)val;
    CFIndex len = CFStringGetMaximumSizeForEncoding(
        CFStringGetLength(str), kCFStringEncodingUTF8) + 1;
    char *buf = malloc((size_t)len);
    if (!buf) return NULL;
    if (!CFStringGetCString(str, buf, len, kCFStringEncodingUTF8)) {
        free(buf);
        return NULL;
    }
    return buf;
}

static char *axui_element_id(AXUIElementRef elem) {
    pid_t pid = 0;
    if (!elem || AXUIElementGetPid(elem, &pid) != kAXErrorSuccess) return NULL;
    char id[64];
    snprintf(id, sizeof(id), "ax%ld:%lx", (long)pid, (unsigned long)CFHash(elem));
    return strdup(id);
}

/* "ax<pid>:<hash>" → pid and hash. */
static bool axui_parse_id(const char *id, pid_t *pid, unsigned long *hash) {
    if (!id || strncmp(id, "ax", 2) != 0) return false;
    char *end = NULL;
    errno = 0;
    long p = strtol(id + 2, &end, 10);
    if (errno || end == id + 2 || *end != ':' || p <= 0 || p > INT32_MAX) return false;
    const char *h = end + 1;
    unsigned long v = strtoul(h, &end, 16);
    if (errno || end == h || *end) return false;
    *pid = (pid_t)p;
    *hash = v;
    return true;
}

static AXUIElementRef axui_element_at_point(MdA11yCtx *ctx, int x, int y) {
    AXUIState *st = ctx ? ctx->backend_data : NULL;
    if (!st || !st->connected || !md_macos_accessibility_allowed()) return NULL;
    AXUIElementRef desktop = AXUIElementCreateSystemWide();
    if (!desktop) return NULL;
    AXUIElementRef hit = NULL;
    AXError error = AXUIElementCopyElementAtPosition(desktop, x, y, &hit);
    CFRelease(desktop);
    if (error != kAXErrorSuccess) {
        if (hit) CFRelease(hit);
        return NULL;
    }
    return hit;
}

#ifndef MD_AXUI_COPY_WINDOW_LIST
#define MD_AXUI_COPY_WINDOW_LIST() \
    CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | \
                               kCGWindowListExcludeDesktopElements, kCGNullWindowID)
#endif

typedef struct {
    pid_t pid;
    int layer;
    char owner[96];
} AxCover;

static long axui_dict_long(CFDictionaryRef d, CFStringRef key) {
    CFNumberRef n = d ? CFDictionaryGetValue(d, key) : NULL;
    long v = 0;
    if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberLongType, &v);
    return v;
}

/* The accessibility hit test sees through window-server overlays from other
 * processes (the screenshot selection layer, shields, some utility panels)
 * that still receive the pointer. So a point is clear only when the
 * frontmost on-screen window under it, other than the window server's own
 * cursor and menu-bar windows and fully transparent ones, belongs to the
 * target's process. Fills *cover and returns true otherwise. */
static bool axui_window_covers(int x, int y, pid_t target_pid, AxCover *cover) {
    memset(cover, 0, sizeof(*cover));
    CFArrayRef windows = MD_AXUI_COPY_WINDOW_LIST();
    if (!windows) {
        snprintf(cover->owner, sizeof(cover->owner), "window list unavailable");
        return true;
    }
    bool covered = true;
    snprintf(cover->owner, sizeof(cover->owner), "no window of pid %d", (int)target_pid);
    for (CFIndex i = 0; i < CFArrayGetCount(windows); i++) {
        CFDictionaryRef w = CFArrayGetValueAtIndex(windows, i);
        if (!w || CFGetTypeID(w) != CFDictionaryGetTypeID()) continue;
        CFDictionaryRef bounds = CFDictionaryGetValue(w, kCGWindowBounds);
        CGRect r;
        if (!bounds || CFGetTypeID(bounds) != CFDictionaryGetTypeID() ||
            !CGRectMakeWithDictionaryRepresentation(bounds, &r) ||
            !CGRectContainsPoint(r, CGPointMake(x, y)))
            continue;
        CFNumberRef alpha_n = CFDictionaryGetValue(w, kCGWindowAlpha);
        double alpha = 1;
        if (alpha_n && CFGetTypeID(alpha_n) == CFNumberGetTypeID())
            CFNumberGetValue(alpha_n, kCFNumberDoubleType, &alpha);
        if (alpha <= 0) continue;
        char owner[96] = "";
        CFStringRef name = CFDictionaryGetValue(w, kCGWindowOwnerName);
        if (name && CFGetTypeID(name) == CFStringGetTypeID())
            CFStringGetCString(name, owner, sizeof(owner), kCFStringEncodingUTF8);
        if (!strcmp(owner, "Window Server")) continue;
        cover->pid = (pid_t)axui_dict_long(w, kCGWindowOwnerPID);
        cover->layer = (int)axui_dict_long(w, kCGWindowLayer);
        snprintf(cover->owner, sizeof(cover->owner), "%s", owner[0] ? owner : "unnamed");
        covered = cover->pid != target_pid;
        break;
    }
    CFRelease(windows);
    return covered;
}

static char *axui_hit_test(MdA11yCtx *ctx, int x, int y) {
    AXUIElementRef hit = axui_element_at_point(ctx, x, y);
    pid_t pid = 0;
    AxCover cover = { 0 };
    if (hit && (AXUIElementGetPid(hit, &pid) != kAXErrorSuccess ||
                axui_window_covers(x, y, pid, &cover))) {
        CFRelease(hit);
        return NULL;
    }
    char *id = axui_element_id(hit);
    if (hit) CFRelease(hit);
    return id;
}

typedef struct {
    int max_depth;                    /* deepest depth included */
    int max_children;                 /* children read per node */
    CFMutableDictionaryRef registry;  /* full walks record id → element */
    unsigned nodes_left;
    uint64_t deadline;
    bool truncated;
} WalkLimits;

static uint64_t walk_now(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static WalkLimits walk_limits(int depth, int children, CFMutableDictionaryRef registry) {
    return (WalkLimits){ depth, children, registry, MD_AX_WALK_MAX_NODES,
                         walk_now() + MD_AX_WALK_MAX_NS, false };
}

static bool walk_exhausted(WalkLimits *lim) {
    if (lim->nodes_left && walk_now() < lim->deadline) return false;
    lim->truncated = true;
    return true;
}

static void registry_record(CFMutableDictionaryRef registry, const char *id, AXUIElementRef elem) {
    if (!registry || !id) return;
    CFStringRef key = CFStringCreateWithCString(NULL, id, kCFStringEncodingUTF8);
    if (!key) return;
    CFDictionarySetValue(registry, key, elem);
    CFRelease(key);
}

static MdA11yNode *walk_element(AXUIState *st, AXUIElementRef elem, int depth,
                                WalkLimits *lim) {
    if (!elem || depth > lim->max_depth || walk_exhausted(lim))
        return NULL;
    --lim->nodes_left;
    /* Application timeouts do not replace the timeout on other elements. */
    AXUIElementSetMessagingTimeout(elem, MD_AX_WALK_TIMEOUT_S);

    MdA11yNode *node = calloc(1, sizeof(MdA11yNode));
    if (!node) return NULL;

    char *stable_id = axui_element_id(elem);
    node->id = stable_id ? stable_id : make_node_id(st);
    registry_record(lim->registry, stable_id, elem);

    /* Batch-request all scalar attributes in one IPC call.
     * Indices: 0=Role, 1=Title, 2=Description, 3=Value,
     *          4=Enabled, 5=Focused, 6=Selected, 7=Position, 8=Size */
    CFStringRef attr_keys[] = {
        kAXRoleAttribute,          /* 0 */
        kAXTitleAttribute,         /* 1 */
        kAXDescriptionAttribute,   /* 2 */
        kAXValueAttribute,         /* 3 */
        kAXEnabledAttribute,       /* 4 */
        kAXFocusedAttribute,       /* 5 */
        kAXSelectedAttribute,      /* 6 */
        kAXPositionAttribute,      /* 7 */
        kAXSizeAttribute,          /* 8 */
    };
    enum { AX_ROLE=0, AX_TITLE, AX_DESC, AX_VALUE,
           AX_ENABLED, AX_FOCUSED, AX_SELECTED, AX_POS, AX_SIZE,
           AX_ATTR_COUNT };
    CFArrayRef attr_names = CFArrayCreate(NULL, (const void **)attr_keys,
                                         AX_ATTR_COUNT,
                                         &kCFTypeArrayCallBacks);
    AXError scalar_error;
    CFArrayRef vals = ax_copy_multi(elem, attr_names, &scalar_error);
    CFRelease(attr_names);
    if (vals && CFArrayGetCount(vals) < AX_ATTR_COUNT) {
        CFRelease(vals);
        vals = NULL;
    }

    /* Role */
    char *raw_role = vals ? batch_get_string(vals, AX_ROLE) : NULL;
    const char *normalized = normalize_role(raw_role);
    node->role = strdup(normalized);
    free(raw_role);

    /* Label: try Title, then Description, then Value for text roles */
    node->label = vals ? batch_get_string(vals, AX_TITLE) : NULL;
    if (!node->label || node->label[0] == '\0') {
        free(node->label);
        node->label = vals ? batch_get_string(vals, AX_DESC) : NULL;
    }
    if (!node->label || node->label[0] == '\0') {
        enum MdA11yRole role = md_a11y_role_lookup(node->role);
        if (role == MD_A11Y_ROLE_LABEL || role == MD_A11Y_ROLE_TEXT) {
            free(node->label);
            node->label = vals ? batch_get_string(vals, AX_VALUE) : NULL;
        }
    }

    /* States — extract from batch results instead of per-attribute IPC */
    {
        char *states[8];
        int scount = 0;

        if (vals) {
            /* Enabled */
            CFTypeRef v = CFArrayGetValueAtIndex(vals, AX_ENABLED);
            if (v && v != kCFNull && CFGetTypeID(v) == CFBooleanGetTypeID()
                && CFBooleanGetValue((CFBooleanRef)v))
                states[scount++] = strdup(md_a11y_state_name(MD_A11Y_STATE_ENABLED));

            /* Focused */
            v = CFArrayGetValueAtIndex(vals, AX_FOCUSED);
            if (v && v != kCFNull && CFGetTypeID(v) == CFBooleanGetTypeID()
                && CFBooleanGetValue((CFBooleanRef)v))
                states[scount++] = strdup(md_a11y_state_name(MD_A11Y_STATE_FOCUSED));

            /* Selected */
            v = CFArrayGetValueAtIndex(vals, AX_SELECTED);
            if (v && v != kCFNull && CFGetTypeID(v) == CFBooleanGetTypeID()
                && CFBooleanGetValue((CFBooleanRef)v))
                states[scount++] = strdup(md_a11y_state_name(MD_A11Y_STATE_SELECTED));

            /* Visible/showing if position exists */
            v = CFArrayGetValueAtIndex(vals, AX_POS);
            if (v && v != kCFNull) {
                states[scount++] = strdup(md_a11y_state_name(MD_A11Y_STATE_VISIBLE));
                states[scount++] = strdup(md_a11y_state_name(MD_A11Y_STATE_SHOWING));
            }
        }

        if (scount > 0) {
            node->states = calloc((size_t)scount, sizeof(char *));
            if (node->states) {
                memcpy(node->states, states, (size_t)scount * sizeof(char *));
                node->state_count = scount;
            } else {
                for (int i = 0; i < scount; i++) free(states[i]);
            }
        }
    }

    /* Bounds — extract from batch position/size */
    if (vals) {
        CFTypeRef posValue = CFArrayGetValueAtIndex(vals, AX_POS);
        CFTypeRef sizeValue = CFArrayGetValueAtIndex(vals, AX_SIZE);
        if (posValue && posValue != kCFNull && sizeValue && sizeValue != kCFNull &&
            CFGetTypeID(posValue) == AXValueGetTypeID() &&
            CFGetTypeID(sizeValue) == AXValueGetTypeID()) {
            CGPoint pos;
            CGSize size;
            if (AXValueGetValue(posValue, kAXValueCGPointType, &pos) &&
                AXValueGetValue(sizeValue, kAXValueCGSizeType, &size)) {
                node->x = (int)pos.x;
                node->y = (int)pos.y;
                node->w = (int)size.width;
                node->h = (int)size.height;
            }
        }
    }

    if (vals) CFRelease(vals);

    /* Children, only where they will be included */
    if (scalar_error == kAXErrorCannotComplete) {
        lim->truncated = true;
        return node;
    }
    if (depth >= lim->max_depth || walk_exhausted(lim)) return node;
    CFTypeRef childrenRef = NULL;
    AXError err = AXUIElementCopyAttributeValue(elem, kAXChildrenAttribute,
                                                 &childrenRef);
    if (err == kAXErrorCannotComplete) lim->truncated = true;
    if (err == kAXErrorSuccess && childrenRef &&
        CFGetTypeID(childrenRef) == CFArrayGetTypeID()) {
        CFArrayRef children = (CFArrayRef)childrenRef;
        CFIndex count = CFArrayGetCount(children);
        if (count > lim->max_children) {
            lim->truncated = true;
            count = lim->max_children;
        }

        if (count > 0) {
            node->children = calloc((size_t)count, sizeof(MdA11yNode *));
            if (node->children) {
                int actual = 0;
                for (CFIndex i = 0; i < count && !walk_exhausted(lim); i++) {
                    AXUIElementRef child = (AXUIElementRef)CFArrayGetValueAtIndex(children, i);
                    MdA11yNode *child_node = walk_element(st, child, depth + 1, lim);
                    if (child_node)
                        node->children[actual++] = child_node;
                }
                node->child_count = actual;
            }
        }
    }
    if (childrenRef) CFRelease(childrenRef);

    return node;
}

/* ── Element lookup by id ────────────────────────────────────── */

#ifndef MD_AXUI_IS_ELEMENT
#define MD_AXUI_IS_ELEMENT(v) (CFGetTypeID(v) == AXUIElementGetTypeID())
#endif

static CFTypeRef axui_copy_attr(AXUIElementRef elem, CFStringRef attr) {
    CFTypeRef value = NULL;
    if (AXUIElementCopyAttributeValue(elem, attr, &value) != kAXErrorSuccess) {
        if (value) CFRelease(value);
        return NULL;
    }
    return value;
}

static AXUIElementRef axui_copy_element_attr(AXUIElementRef elem, CFStringRef attr) {
    CFTypeRef value = axui_copy_attr(elem, attr);
    if (value && MD_AXUI_IS_ELEMENT(value)) return (AXUIElementRef)value;
    if (value) CFRelease(value);
    return NULL;
}

static bool axui_bool_attr(AXUIElementRef elem, CFStringRef attr, bool *out) {
    CFTypeRef value = axui_copy_attr(elem, attr);
    bool ok = value && CFGetTypeID(value) == CFBooleanGetTypeID();
    if (ok) *out = CFBooleanGetValue((CFBooleanRef)value);
    if (value) CFRelease(value);
    return ok;
}

static void axui_string_attr(AXUIElementRef elem, CFStringRef attr, char *buf, size_t size) {
    buf[0] = '\0';
    CFTypeRef value = axui_copy_attr(elem, attr);
    if (value && CFGetTypeID(value) == CFStringGetTypeID() &&
        !CFStringGetCString((CFStringRef)value, buf, (CFIndex)size, kCFStringEncodingUTF8))
        buf[0] = '\0';
    if (value) CFRelease(value);
}

static void axui_describe(AXUIElementRef elem, char *role, size_t role_size,
                          char *label, size_t label_size) {
    axui_string_attr(elem, kAXRoleAttribute, role, role_size);
    axui_string_attr(elem, kAXTitleAttribute, label, label_size);
    if (!label[0]) axui_string_attr(elem, kAXDescriptionAttribute, label, label_size);
    if (!label[0]) axui_string_attr(elem, kAXValueAttribute, label, label_size);
}

static bool axui_element_alive(AXUIElementRef elem) {
    CFTypeRef role = NULL;
    AXError err = AXUIElementCopyAttributeValue(elem, kAXRoleAttribute, &role);
    if (role) CFRelease(role);
    return err == kAXErrorSuccess;
}

static bool axui_id_matches(AXUIElementRef elem, const char *id) {
    char *eid = axui_element_id(elem);
    bool match = eid && strcmp(eid, id) == 0;
    free(eid);
    return match;
}

/* Breadth-first search of one application for the element named by id.
 * Used when the id came from a walk older than the registry (or from an
 * element that appeared since). Bounded by MD_AX_SEARCH_BUDGET. */
static AXUIElementRef axui_search_app(pid_t pid, const char *id, unsigned long hash) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return NULL;
    CFMutableArrayRef queue = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (!queue) {
        CFRelease(app);
        return NULL;
    }
    CFArrayAppendValue(queue, app);
    CFRelease(app);
    AXUIElementRef found = NULL;
    uint64_t deadline = walk_now() + MD_AX_WALK_MAX_NS;
    for (CFIndex head = 0; head < CFArrayGetCount(queue) && head < MD_AX_SEARCH_BUDGET &&
         walk_now() < deadline; head++) {
        AXUIElementRef elem = (AXUIElementRef)CFArrayGetValueAtIndex(queue, head);
        AXUIElementSetMessagingTimeout(elem, MD_AX_WALK_TIMEOUT_S);
        if ((unsigned long)CFHash(elem) == hash && axui_id_matches(elem, id)) {
            found = (AXUIElementRef)CFRetain(elem);
            break;
        }
        CFTypeRef children = axui_copy_attr(elem, kAXChildrenAttribute);
        if (children && CFGetTypeID(children) == CFArrayGetTypeID()) {
            CFIndex count = CFArrayGetCount(children);
            if (count > MD_AX_MAX_CHILDREN) count = MD_AX_MAX_CHILDREN;
            for (CFIndex i = 0; i < count && CFArrayGetCount(queue) < MD_AX_SEARCH_BUDGET; i++)
                CFArrayAppendValue(queue, CFArrayGetValueAtIndex(children, i));
        }
        if (children) CFRelease(children);
    }
    CFRelease(queue);
    return found;
}

/* Owned live element for id, or NULL: the last walk's registry first, then
 * a bounded search of the application the id names. */
static AXUIElementRef axui_copy_element(AXUIState *st, const char *id) {
    pid_t pid;
    unsigned long hash;
    if (!axui_parse_id(id, &pid, &hash)) return NULL;
    AXUIElementRef elem = NULL;
    CFStringRef key = CFStringCreateWithCString(NULL, id, kCFStringEncodingUTF8);
    pthread_mutex_lock(&st->registry_lock);
    const void *value = st->registry && key ? CFDictionaryGetValue(st->registry, key) : NULL;
    if (!value && st->query_registry && key)
        value = CFDictionaryGetValue(st->query_registry, key);
    if (value) elem = (AXUIElementRef)CFRetain(value);
    pthread_mutex_unlock(&st->registry_lock);
    if (elem && !axui_element_alive(elem)) {
        CFRelease(elem);
        elem = NULL;
    }
    if (!elem) {
        elem = axui_search_app(pid, id, hash);
        if (elem && key) {
            pthread_mutex_lock(&st->registry_lock);
            if (st->registry) CFDictionarySetValue(st->registry, key, elem);
            pthread_mutex_unlock(&st->registry_lock);
        }
    }
    if (key) CFRelease(key);
    return elem;
}

static MdA11yNode *axui_resolve(MdA11yCtx *ctx, const char *id, int depth) {
    AXUIState *st = ctx ? ctx->backend_data : NULL;
    if (!st || !st->connected || !id || !md_macos_accessibility_allowed()) return NULL;
    @autoreleasepool {
        AXUIElementRef elem = axui_copy_element(st, id);
        if (!elem) return NULL;
        WalkLimits lim = walk_limits(depth < 0 || depth > MD_AX_MAX_DEPTH ? MD_AX_MAX_DEPTH : depth,
                                     MD_AX_RESOLVE_MAX_CHILDREN, NULL);
        MdA11yNode *node = walk_element(st, elem, 0, &lim);
        if (node) node->truncated = lim.truncated;
        CFRelease(elem);
        return node;
    }
}

static AXUIElementRef axui_copy_focused_element(void) {
    AXUIElementRef desktop = AXUIElementCreateSystemWide();
    if (!desktop) return NULL;
    AXUIElementSetMessagingTimeout(desktop, MD_AX_WALK_TIMEOUT_S);
    AXUIElementRef focused = axui_copy_element_attr(desktop, kAXFocusedUIElementAttribute);
    if (!focused) {
        AXUIElementRef app = axui_copy_element_attr(desktop, kAXFocusedApplicationAttribute);
        if (app) {
            AXUIElementSetMessagingTimeout(app, MD_AX_WALK_TIMEOUT_S);
            focused = axui_copy_element_attr(app, kAXFocusedUIElementAttribute);
            CFRelease(app);
        }
    }
    CFRelease(desktop);
    return focused;
}

static MdA11yNode *axui_focused(MdA11yCtx *ctx) {
    AXUIState *st = ctx ? ctx->backend_data : NULL;
    if (!st || !st->connected || !md_macos_accessibility_allowed()) return NULL;
    @autoreleasepool {
        AXUIElementRef focused = axui_copy_focused_element();
        if (!focused) return NULL;
        WalkLimits lim = walk_limits(1, MD_AX_RESOLVE_MAX_CHILDREN, NULL);
        MdA11yNode *node = walk_element(st, focused, 0, &lim);
        if (node) node->truncated = lim.truncated;
        CFRelease(focused);
        return node;
    }
}

typedef struct {
    AXUIElementRef target;
    CFStringRef expected;
} AxTextEdit;

static bool axui_prepare_text_edit(MdA11yCtx *ctx, const char *id, const char *text,
                                   bool replace, void **out) {
    *out = NULL;
    if (!ctx->backend_data || !md_macos_accessibility_allowed()) return false;
    AXUIElementRef focused = axui_copy_focused_element();
    if (!focused) return false;
    if (!axui_id_matches(focused, id)) {
        CFRelease(focused);
        return false;
    }

    CFTypeRef subrole = axui_copy_attr(focused, kAXSubroleAttribute);
    bool secure = subrole && CFEqual(subrole, kAXSecureTextFieldSubrole);
    if (subrole) CFRelease(subrole);
    CFTypeRef before = secure ? NULL : axui_copy_attr(focused, kAXValueAttribute);
    CFStringRef request = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
    CFMutableStringRef expected = NULL;
    if (request && before && CFGetTypeID(before) == CFStringGetTypeID()) {
        CFIndex len = CFStringGetLength((CFStringRef)before);
        CFRange range = CFRangeMake(0, len);
        bool known = replace;
        if (!replace) {
            /* AX selection offsets and CFString indices are both UTF-16. */
            CFTypeRef selection = axui_copy_attr(focused, kAXSelectedTextRangeAttribute);
            known = selection && CFGetTypeID(selection) == AXValueGetTypeID() &&
                    AXValueGetValue((AXValueRef)selection, kAXValueCFRangeType, &range) &&
                    range.location >= 0 && range.location <= len &&
                    range.length >= 0 && range.length <= len - range.location;
            if (selection) CFRelease(selection);
        }
        if (known) {
            expected = CFStringCreateMutableCopy(NULL, 0, (CFStringRef)before);
            if (expected) CFStringReplace(expected, range, request);
        }
        /* A value that already matched proves nothing about delivery. */
        if (expected && !CFEqual(expected, before)) {
            AxTextEdit *edit = malloc(sizeof(*edit));
            if (edit) {
                *edit = (AxTextEdit){ focused, expected };
                *out = edit;
            }
        }
    }
    if (request) CFRelease(request);
    if (before) CFRelease(before);

    /* Sampling itself takes IPC; narrow the race between the focus check
     * and posting global keys. AX and CGEvent are not an atomic operation. */
    AXUIElementRef current = axui_copy_focused_element();
    bool still_focused = current && CFEqual(current, focused);
    if (current) CFRelease(current);
    if (!*out) {
        if (expected) CFRelease(expected);
        CFRelease(focused);
    } else if (!still_focused) {
        free(*out);
        *out = NULL;
        CFRelease(expected);
        CFRelease(focused);
    }
    return still_focused;
}

static const char *axui_finish_text_edit(void *data, bool check) {
    AxTextEdit *edit = data;
    if (!edit) return "no observable AX text change to verify";
    const char *reason = NULL;
    if (check) {
        CFTypeRef after = axui_copy_attr(edit->target, kAXValueAttribute);
        if (!after || CFGetTypeID(after) != CFStringGetTypeID())
            reason = "target AXValue could not be read back";
        else if (!CFEqual(after, edit->expected))
            reason = "target AXValue did not reflect the requested edit";
        if (after) CFRelease(after);
    }
    CFRelease(edit->target);
    CFRelease(edit->expected);
    free(edit);
    return reason;
}

static const char *axui_ax_error_name(AXError err) {
    switch (err) {
    case kAXErrorSuccess: return "success";
    case kAXErrorFailure: return "failure";
    case kAXErrorIllegalArgument: return "illegal argument";
    case kAXErrorInvalidUIElement: return "invalid UI element";
    case kAXErrorInvalidUIElementObserver: return "invalid observer";
    case kAXErrorCannotComplete: return "cannot complete";
    case kAXErrorAttributeUnsupported: return "attribute unsupported";
    case kAXErrorActionUnsupported: return "action unsupported";
    case kAXErrorNotificationUnsupported: return "notification unsupported";
    case kAXErrorNotImplemented: return "not implemented";
    case kAXErrorNotificationAlreadyRegistered: return "notification already registered";
    case kAXErrorNotificationNotRegistered: return "notification not registered";
    case kAXErrorAPIDisabled: return "api disabled";
    case kAXErrorNoValue: return "no value";
    case kAXErrorParameterizedAttributeUnsupported: return "parameterized attribute unsupported";
    case kAXErrorNotEnoughPrecision: return "not enough precision";
    default: return "unknown";
    }
}

/* ── Semantic actions ────────────────────────────────────────── */

typedef enum {
    AXP_PRESS = 1,   /* AXPress */
    AXP_PICK,        /* AXPick, for menu items */
    AXP_FOCUS,       /* AXFocused = true, after bringing the window forward */
    AXP_SELECT_ROW,  /* AXSelected on the row (or the table's AXSelectedRows) */
    AXP_RAISE,       /* AXRaise + AXMain on a window */
    AXP_POINT,       /* coordinate click at a verified point */
} AxPlanStep;

typedef struct {
    bool menu_item;      /* AXMenuItem / AXMenuBarItem */
    bool row;            /* a row, or a cell or text inside one */
    bool window;
    bool can_press, can_pick, can_raise;
    bool focus_settable;
} AxFacts;

#define AXP_MAX 6

/* Ordered methods for a verb. Pure, so tests pin the policy. A pointer
 * click at a verified point is always the last resort. */
static int axui_plan(MdA11yVerb verb, const AxFacts *f, AxPlanStep plan[AXP_MAX]) {
    int n = 0;
    switch (verb) {
    case MD_A11Y_VERB_CLICK:
        if (f->menu_item && f->can_pick) plan[n++] = AXP_PICK;
        if (f->can_press) plan[n++] = AXP_PRESS;
        if (f->row) plan[n++] = AXP_SELECT_ROW;
        break;
    case MD_A11Y_VERB_FOCUS:
        if (f->focus_settable) plan[n++] = AXP_FOCUS;
        if (f->row) plan[n++] = AXP_SELECT_ROW;
        if (f->window && f->can_raise) plan[n++] = AXP_RAISE;
        break;
    case MD_A11Y_VERB_POINT:
        break;
    }
    plan[n++] = AXP_POINT;
    return n;
}

static bool role_is(const char *role, const char *name) { return strcmp(role, name) == 0; }

/* Roles that span many elements: never accepted as "part of" a target. */
static bool axui_container_role(const char *role) {
    static const char *const containers[] = {
        "AXApplication", "AXWindow", "AXSheet", "AXDrawer", "AXScrollArea",
        "AXSplitGroup", "AXTabGroup", "AXList", "AXTable", "AXOutline",
        "AXBrowser", "AXGrid", "AXLayoutArea", "AXWebArea", "AXSystemWide",
        "AXMenuBar", "AXMenu", "AXToolbar",
    };
    for (size_t i = 0; i < sizeof(containers) / sizeof(containers[0]); i++)
        if (role_is(role, containers[i])) return true;
    return false;
}

static bool axui_has_action(AXUIElementRef elem, CFStringRef action) {
    CFArrayRef names = NULL;
    if (AXUIElementCopyActionNames(elem, &names) != kAXErrorSuccess || !names) {
        if (names) CFRelease(names);
        return false;
    }
    bool has = CFArrayContainsValue(names, CFRangeMake(0, CFArrayGetCount(names)), action);
    CFRelease(names);
    return has;
}

static bool axui_settable(AXUIElementRef elem, CFStringRef attr) {
    Boolean settable = false;
    return AXUIElementIsAttributeSettable(elem, attr, &settable) == kAXErrorSuccess && settable;
}

static bool axui_frame(AXUIElementRef elem, CGRect *rect) {
    CFTypeRef pos = axui_copy_attr(elem, kAXPositionAttribute);
    CFTypeRef size = axui_copy_attr(elem, kAXSizeAttribute);
    bool ok = pos && size &&
              CFGetTypeID(pos) == AXValueGetTypeID() && CFGetTypeID(size) == AXValueGetTypeID() &&
              AXValueGetValue(pos, kAXValueCGPointType, &rect->origin) &&
              AXValueGetValue(size, kAXValueCGSizeType, &rect->size);
    if (pos) CFRelease(pos);
    if (size) CFRelease(size);
    return ok && rect->size.width >= 1 && rect->size.height >= 1;
}

/* The row a click on this element selects: the element when it is a row, or
 * the nearest row above a cell, text, image or group, before any container.
 * Owned, or NULL. */
static AXUIElementRef axui_copy_row(AXUIElementRef elem, const char *role) {
    if (role_is(role, "AXRow")) return (AXUIElementRef)CFRetain(elem);
    if (!role_is(role, "AXCell") && !role_is(role, "AXStaticText") &&
        !role_is(role, "AXImage") && !role_is(role, "AXGroup"))
        return NULL;
    AXUIElementRef cur = (AXUIElementRef)CFRetain(elem);
    for (int hop = 0; hop < 3 && cur; hop++) {
        AXUIElementRef parent = axui_copy_element_attr(cur, kAXParentAttribute);
        CFRelease(cur);
        cur = parent;
        if (!cur) break;
        char prole[64];
        axui_string_attr(cur, kAXRoleAttribute, prole, sizeof(prole));
        if (role_is(prole, "AXRow")) return cur;
        if (axui_container_role(prole)) break;
    }
    if (cur) CFRelease(cur);
    return NULL;
}

static bool axui_is_selected(AXUIElementRef elem) {
    bool selected = false;
    return axui_bool_attr(elem, kAXSelectedAttribute, &selected) && selected;
}

/* Select a row in its table or outline and confirm it took. */
static const char *axui_select_row(AXUIElementRef row) {
    if (axui_settable(row, kAXSelectedAttribute) &&
        AXUIElementSetAttributeValue(row, kAXSelectedAttribute, kCFBooleanTrue) == kAXErrorSuccess &&
        axui_is_selected(row))
        return "AXSelected";
    AXUIElementRef table = axui_copy_element_attr(row, kAXParentAttribute);
    const char *method = NULL;
    if (table && axui_settable(table, kAXSelectedRowsAttribute)) {
        CFArrayRef rows = CFArrayCreate(NULL, (const void **)&row, 1, &kCFTypeArrayCallBacks);
        if (rows && AXUIElementSetAttributeValue(table, kAXSelectedRowsAttribute, rows) == kAXErrorSuccess &&
            axui_is_selected(row))
            method = "AXSelectedRows";
        if (rows) CFRelease(rows);
    }
    if (table) CFRelease(table);
    return method;
}

/* Keyboard focus lands in the key window of the active application:
 * activate the app and raise the element's window first. Best effort. */
static void axui_bring_forward(AXUIElementRef elem, const char *role) {
    pid_t pid = 0;
    if (AXUIElementGetPid(elem, &pid) != kAXErrorSuccess || pid <= 0) return;
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (app) {
        AXUIElementSetAttributeValue(app, kAXFrontmostAttribute, kCFBooleanTrue);
        CFRelease(app);
    }
    AXUIElementRef window = role_is(role, "AXWindow") ? (AXUIElementRef)CFRetain(elem)
                          : axui_copy_element_attr(elem, kAXWindowAttribute);
    if (window) {
        AXUIElementSetAttributeValue(window, kAXMainAttribute, kCFBooleanTrue);
        AXUIElementPerformAction(window, kAXRaiseAction);
        CFRelease(window);
    }
}

static bool axui_has_focus(AXUIElementRef elem) {
    bool focused = false;
    if (axui_bool_attr(elem, kAXFocusedAttribute, &focused) && focused) return true;
    pid_t pid = 0;
    if (AXUIElementGetPid(elem, &pid) != kAXErrorSuccess) return false;
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    AXUIElementRef current = app ? axui_copy_element_attr(app, kAXFocusedUIElementAttribute) : NULL;
    bool same = current && CFEqual(current, elem);
    if (current) CFRelease(current);
    if (app) CFRelease(app);
    return same;
}

typedef enum { AXHIT_OTHER, AXHIT_SELF, AXHIT_DESCENDANT, AXHIT_ANCESTOR } AxHit;

static const char *axui_hit_name(AxHit hit) {
    switch (hit) {
    case AXHIT_SELF: return "the target";
    case AXHIT_DESCENDANT: return "an element inside the target";
    case AXHIT_ANCESTOR: return "the target's enclosing element";
    default: return "another element";
    }
}

/* How a native hit relates to the target. A click on the target's centre
 * reaches the target when the hit is the target, lies inside it, or is a
 * close non-container ancestor that answers for it (a SwiftUI label inside
 * its row, a title inside its button). Anything else is another element
 * covering or clipping the target. */
static AxHit axui_hit_relation(AXUIElementRef hit, AXUIElementRef target) {
    if (CFEqual(hit, target)) return AXHIT_SELF;
    pid_t hit_pid = 0, target_pid = 0;
    if (AXUIElementGetPid(hit, &hit_pid) != kAXErrorSuccess ||
        AXUIElementGetPid(target, &target_pid) != kAXErrorSuccess || hit_pid != target_pid)
        return AXHIT_OTHER;
    AXUIElementRef cur = (AXUIElementRef)CFRetain(hit);
    for (int depth = 0; depth < MD_AX_MAX_DEPTH && cur; depth++) {
        AXUIElementRef parent = axui_copy_element_attr(cur, kAXParentAttribute);
        CFRelease(cur);
        cur = parent;
        if (cur && CFEqual(cur, target)) {
            CFRelease(cur);
            return AXHIT_DESCENDANT;
        }
    }
    if (cur) CFRelease(cur);
    cur = (AXUIElementRef)CFRetain(target);
    for (int hop = 0; hop < MD_AX_HIT_ANCESTOR_HOPS && cur; hop++) {
        AXUIElementRef parent = axui_copy_element_attr(cur, kAXParentAttribute);
        CFRelease(cur);
        cur = parent;
        if (!cur) break;
        char role[64];
        axui_string_attr(cur, kAXRoleAttribute, role, sizeof(role));
        if (axui_container_role(role)) break;
        if (CFEqual(cur, hit)) {
            CFRelease(cur);
            return AXHIT_ANCESTOR;
        }
    }
    if (cur) CFRelease(cur);
    return AXHIT_OTHER;
}

static MdA11yActOutcome axui_refuse(MdA11yActResult *res, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static MdA11yActOutcome axui_refuse(MdA11yActResult *res, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(res->reason, sizeof(res->reason), fmt, ap);
    va_end(ap);
    res->method = NULL;
    return MD_A11Y_ACT_REFUSED;
}

/* A point at the target's centre whose native hit is the target or a part
 * of it, for the caller's pointer click. Refuses anything else. */
static MdA11yActOutcome axui_verified_point(MdA11yCtx *ctx, AXUIElementRef elem,
                                            const char *id, MdA11yActResult *res, AxHit *rel) {
    CGRect rect;
    if (!axui_frame(elem, &rect))
        return axui_refuse(res, "target %s has no on-screen bounds (it may be in a closed "
                           "menu, collapsed, or scrolled out of view)", id);
    double cx = rect.origin.x + rect.size.width / 2, cy = rect.origin.y + rect.size.height / 2;
    if (cx < INT_MIN || cx > INT_MAX || cy < INT_MIN || cy > INT_MAX)
        return axui_refuse(res, "target %s centre is out of range", id);
    int x = (int)cx, y = (int)cy;
    AXUIElementRef hit = axui_element_at_point(ctx, x, y);
    if (!hit)
        return axui_refuse(res, "no native hit at (%d,%d), the centre of target %s, so the "
                           "platform cannot confirm what a click there would reach", x, y, id);
    *rel = axui_hit_relation(hit, elem);
    if (*rel == AXHIT_OTHER) {
        char role[64], label[96];
        axui_describe(hit, role, sizeof(role), label, sizeof(label));
        pid_t pid = 0;
        AXUIElementGetPid(hit, &pid);
        CFRelease(hit);
        return axui_refuse(res, "the point (%d,%d) at the centre of target %s hits another "
                           "element (%s \"%s\", pid %d): the target is covered or clipped",
                           x, y, id, role[0] ? role : "unknown role", label, (int)pid);
    }
    CFRelease(hit);
    pid_t target_pid = 0;
    AxCover cover = { .owner = "the target's process is unknown" };
    if (AXUIElementGetPid(elem, &target_pid) != kAXErrorSuccess ||
        axui_window_covers(x, y, target_pid, &cover)) {
        if (cover.pid)
            return axui_refuse(res, "the point (%d,%d) at the centre of target %s is under a "
                               "window of %s (pid %d, layer %d) that the accessibility hit "
                               "test does not see: a click there would reach that window",
                               x, y, id, cover.owner, (int)cover.pid, cover.layer);
        return axui_refuse(res, "the window server cannot confirm that the point (%d,%d) at the "
                           "centre of target %s is on the target's window (%s)",
                           x, y, id, cover.owner);
    }
    res->x = x;
    res->y = y;
    res->method = "coordinate-click";
    return MD_A11Y_ACT_POINT;
}

static const char *axui_step_name(AxPlanStep step) {
    switch (step) {
    case AXP_PRESS: return "AXPress";
    case AXP_PICK: return "AXPick";
    case AXP_FOCUS: return "AXFocused";
    case AXP_SELECT_ROW: return "AXSelected";
    case AXP_RAISE: return "AXRaise";
    case AXP_POINT: return "coordinate-click";
    }
    return "?";
}

static void note_failure(char *tried, size_t size, AxPlanStep step, const char *why) {
    size_t used = strlen(tried);
    snprintf(tried + used, size - used, "%s%s %s", used ? "; " : "", axui_step_name(step), why);
}

static MdA11yActOutcome axui_act(MdA11yCtx *ctx, const char *id, MdA11yVerb verb,
                                 MdA11yActResult *res) {
    memset(res, 0, sizeof(*res));
    AXUIState *st = ctx ? ctx->backend_data : NULL;
    if (!st || !st->connected)
        return axui_refuse(res, "macOS accessibility backend not connected");
    if (!md_macos_accessibility_allowed())
        return axui_refuse(res, "macOS accessibility permission not granted to this executable (%s)",
                           md_macos_accessibility_pane());
    pid_t pid;
    unsigned long hash;
    if (!axui_parse_id(id, &pid, &hash))
        return axui_refuse(res, "%s is not a macOS accessibility node id", id ? id : "(null)");
    @autoreleasepool {
        AXUIElementRef elem = axui_copy_element(st, id);
        if (!elem)
            return axui_refuse(res, "target %s is not in the current accessibility tree of pid %d "
                               "(it may have closed or changed; find it again)", id, (int)pid);
        char role[64];
        axui_string_attr(elem, kAXRoleAttribute, role, sizeof(role));
        bool enabled = true;
        if (axui_bool_attr(elem, kAXEnabledAttribute, &enabled) && !enabled) {
            CFRelease(elem);
            return axui_refuse(res, "target %s (%s) is disabled", id, role);
        }
        AXUIElementRef row = verb == MD_A11Y_VERB_POINT ? NULL : axui_copy_row(elem, role);
        AxFacts facts = {
            .menu_item = role_is(role, "AXMenuItem") || role_is(role, "AXMenuBarItem"),
            .row = row != NULL,
            .window = role_is(role, "AXWindow"),
        };
        if (verb == MD_A11Y_VERB_CLICK) {
            facts.can_press = axui_has_action(elem, kAXPressAction);
            facts.can_pick = facts.menu_item && axui_has_action(elem, kAXPickAction);
        } else if (verb == MD_A11Y_VERB_FOCUS) {
            facts.focus_settable = axui_settable(elem, kAXFocusedAttribute);
            facts.can_raise = facts.window && axui_has_action(elem, kAXRaiseAction);
        }
        AxPlanStep plan[AXP_MAX];
        int steps = axui_plan(verb, &facts, plan);
        char tried[200] = "";
        MdA11yActOutcome outcome = MD_A11Y_ACT_REFUSED;
        bool decided = false;
        for (int i = 0; i < steps && !decided; i++) {
            AXError err = kAXErrorSuccess;
            switch (plan[i]) {
            case AXP_PRESS:
            case AXP_PICK:
                err = AXUIElementPerformAction(elem, plan[i] == AXP_PICK ? kAXPickAction : kAXPressAction);
                if (err == kAXErrorSuccess || err == kAXErrorCannotComplete) {
                    /* CannotComplete: the request reached the app, which did
                     * not answer in time (a modal panel or menu tracking
                     * blocks its reply). It may have acted, so never follow
                     * it with another method. */
                    res->method = axui_step_name(plan[i]);
                    res->unconfirmed = err == kAXErrorCannotComplete;
                    if (res->unconfirmed)
                        snprintf(res->reason, sizeof(res->reason), "the application did not "
                                 "acknowledge %s in time; it may be busy or showing a modal UI",
                                 res->method);
                    outcome = MD_A11Y_ACT_DONE;
                    decided = true;
                } else {
                    note_failure(tried, sizeof(tried), plan[i], axui_ax_error_name(err));
                }
                break;
            case AXP_FOCUS:
                axui_bring_forward(elem, role);
                err = AXUIElementSetAttributeValue(elem, kAXFocusedAttribute, kCFBooleanTrue);
                if (err == kAXErrorSuccess && axui_has_focus(elem)) {
                    res->method = "AXFocused";
                    outcome = MD_A11Y_ACT_DONE;
                    decided = true;
                } else {
                    note_failure(tried, sizeof(tried), plan[i],
                                 err ? axui_ax_error_name(err) : "did not take focus");
                }
                break;
            case AXP_SELECT_ROW: {
                if (verb == MD_A11Y_VERB_FOCUS) axui_bring_forward(row, "AXRow");
                const char *method = axui_select_row(row);
                if (method) {
                    if (verb == MD_A11Y_VERB_FOCUS) {
                        AXUIElementRef table = axui_copy_element_attr(row, kAXParentAttribute);
                        if (table) {
                            AXUIElementSetAttributeValue(table, kAXFocusedAttribute, kCFBooleanTrue);
                            CFRelease(table);
                        }
                    }
                    res->method = method;
                    if (row && !CFEqual(row, elem))
                        snprintf(res->reason, sizeof(res->reason), "selected the row containing the target");
                    outcome = MD_A11Y_ACT_DONE;
                    decided = true;
                } else {
                    note_failure(tried, sizeof(tried), plan[i], "selection not settable or not taken");
                }
                break;
            }
            case AXP_RAISE: {
                axui_bring_forward(elem, role);
                bool main_window = false;
                if (axui_bool_attr(elem, kAXMainAttribute, &main_window) && main_window) {
                    res->method = "AXRaise";
                    outcome = MD_A11Y_ACT_DONE;
                    decided = true;
                } else {
                    note_failure(tried, sizeof(tried), plan[i], "window did not become main");
                }
                break;
            }
            case AXP_POINT: {
                AxHit rel = AXHIT_OTHER;
                outcome = axui_verified_point(ctx, elem, id, res, &rel);
                if (outcome == MD_A11Y_ACT_REFUSED) {
                    if (tried[0]) {
                        char why[sizeof(res->reason)];
                        snprintf(why, sizeof(why), "%s", res->reason);
                        snprintf(res->reason, sizeof(res->reason), "%s; then %s", tried, why);
                    }
                } else if (verb != MD_A11Y_VERB_POINT || rel != AXHIT_SELF) {
                    const char *why = tried[0] ? tried
                                    : verb == MD_A11Y_VERB_POINT ? NULL
                                    : "no accessibility action applies to this element";
                    snprintf(res->reason, sizeof(res->reason), "%s%sclicked the verified centre (hit: %s)",
                             why ? why : "", why ? "; " : "", axui_hit_name(rel));
                }
                decided = true;
                break;
            }
            }
        }
        if (row) CFRelease(row);
        CFRelease(elem);
        return outcome;
    }
}

/* ── Change subscriptions and app tracking ───────────────────── */

static const CFStringRef axui_change_notifications[] = {
    kAXFocusedUIElementChangedNotification,
    kAXCreatedNotification,
    kAXWindowCreatedNotification,
    kAXUIElementDestroyedNotification,
    kAXValueChangedNotification,
};

static size_t axui_notification_count(void) {
    return sizeof(axui_change_notifications) / sizeof(axui_change_notifications[0]);
}

static void axui_release_record(AXObserverRecord *rec) {
    if (rec->observer && rec->app_elem) {
        for (size_t n = 0; n < axui_notification_count(); n++)
            AXObserverRemoveNotification(rec->observer, rec->app_elem,
                                         axui_change_notifications[n]);
    }
    if (rec->observer) CFRelease(rec->observer);
    if (rec->app_elem) CFRelease(rec->app_elem);
    memset(rec, 0, sizeof(*rec));
}

static void axui_release_observer_records(AXObserverRecord *records,
                                          size_t count) {
    if (!records) return;
    for (size_t i = 0; i < count; i++)
        axui_release_record(&records[i]);
    free(records);
}

static void axui_observer_cb(AXObserverRef observer, AXUIElementRef element,
                             CFStringRef notification, void *refcon) {
    (void)observer;
    (void)element;
    (void)notification;

    @autoreleasepool {
        MdA11yCtx *ctx = refcon;
        if (!ctx) return;

        AXUIState *st = ctx->backend_data;
        if (!st) return;

        md_a11y_change_dispatch(ctx);
    }
}

static bool pid_in(const pid_t *pids, size_t count, pid_t pid) {
    for (size_t i = 0; i < count; i++)
        if (pids[i] == pid) return true;
    return false;
}

static bool axui_has_record(const AXUIState *st, pid_t pid) {
    for (size_t i = 0; i < st->observer_count; i++)
        if (st->observers[i].pid == pid) return true;
    return false;
}

/* Many apps (agents, helpers, apps without AX support) refuse observers.
 * Name each one once, at debug level; startup logs a single summary. */
static void axui_note_unsupported(AXUIState *st, pid_t pid, const char *what, AXError err) {
    if (pid_in(st->quiet_pids, st->quiet_count, pid)) return;
    if (st->quiet_count == st->quiet_capacity) {
        size_t capacity = st->quiet_capacity ? st->quiet_capacity * 2 : 16;
        pid_t *grown = realloc(st->quiet_pids, capacity * sizeof(*grown));
        if (!grown) return;
        st->quiet_pids = grown;
        st->quiet_capacity = capacity;
    }
    st->quiet_pids[st->quiet_count++] = pid;
    MD_LOG_D("AX change notifications unavailable for pid %d (%s: %s)", (int)pid, what,
             axui_ax_error_name(err));
}

/* Create and register one application's observer. 0 with *out filled. */
static int axui_observe_app(MdA11yCtx *ctx, AXUIState *st, pid_t pid, AXObserverRecord *out) {
    if (pid <= 0) return -1;
    AXUIElementRef app_elem = AXUIElementCreateApplication(pid);
    if (!app_elem) return -1;
    AXUIElementSetMessagingTimeout(app_elem, MD_AX_REGISTER_TIMEOUT_S);

    AXObserverRef observer = NULL;
    AXError err = AXObserverCreate(pid, axui_observer_cb, &observer);
    if (err != kAXErrorSuccess || !observer) {
        axui_note_unsupported(st, pid, "observer", err);
        if (observer) CFRelease(observer);
        CFRelease(app_elem);
        return -1;
    }

    int registered = 0;
    AXError last = kAXErrorSuccess;
    for (size_t n = 0; n < axui_notification_count(); n++) {
        err = AXObserverAddNotification(observer, app_elem, axui_change_notifications[n], ctx);
        if (err == kAXErrorSuccess || err == kAXErrorNotificationAlreadyRegistered) {
            registered++;
            continue;
        }
        /* Notification support varies by app and by notification name
         * (notably generic AXCreated); one useful registration is enough.
         * An app that does not answer will not answer the next one either. */
        last = err;
        if (err == kAXErrorCannotComplete || err == kAXErrorAPIDisabled ||
            err == kAXErrorInvalidUIElement)
            break;
    }
    CFRunLoopSourceRef source = registered ? AXObserverGetRunLoopSource(observer) : NULL;
    if (!source) {
        axui_note_unsupported(st, pid, "notifications", registered ? kAXErrorFailure : last);
        AXObserverRecord rec = { pid, app_elem, observer, NULL };
        axui_release_record(&rec);
        return -1;
    }
    *out = (AXObserverRecord){ pid, app_elem, observer, source };
    return 0;
}

static int axui_append_record(AXUIState *st, const AXObserverRecord *rec) {
    pthread_mutex_lock(&st->lock);
    if (st->observer_count == st->observer_capacity) {
        size_t capacity = st->observer_capacity ? st->observer_capacity * 2 : 16;
        AXObserverRecord *grown = realloc(st->observers, capacity * sizeof(*grown));
        if (!grown) {
            pthread_mutex_unlock(&st->lock);
            return -1;
        }
        st->observers = grown;
        st->observer_capacity = capacity;
    }
    st->observers[st->observer_count++] = *rec;
    pthread_mutex_unlock(&st->lock);
    return 0;
}

/* GUI applications now running (regular or accessory activation policy).
 * NSWorkspace refreshes this list only while the main run loop runs, which
 * the host provides on macOS (src/host/main.c). Caller frees. */
static pid_t *axui_gui_pids(size_t *count) {
    *count = 0;
    @autoreleasepool {
        NSArray<NSRunningApplication *> *apps = [[NSWorkspace sharedWorkspace] runningApplications];
        pid_t *pids = calloc(apps.count ? apps.count : 1, sizeof(pid_t));
        if (!pids) return NULL;
        for (NSRunningApplication *app in apps) {
            if ((app.activationPolicy == NSApplicationActivationPolicyRegular ||
                 app.activationPolicy == NSApplicationActivationPolicyAccessory) &&
                app.processIdentifier > 0)
                pids[(*count)++] = app.processIdentifier;
        }
        return pids;
    }
}

/* Bring observers in line with the GUI apps now running: drop the ones that
 * terminated, register the ones that appeared, and retry `retry` (a known
 * app whose launch state just changed). Runs on the event thread (loop set),
 * or on the subscriber before that thread exists (loop NULL), never both.
 * Returns how many apps appeared or left. */
static size_t axui_reconcile(MdA11yCtx *ctx, AXUIState *st, const pid_t *pids, size_t count,
                             pid_t retry, CFRunLoopRef loop) {
    size_t changes = 0;
    pthread_mutex_lock(&st->lock);
    for (size_t i = st->observer_count; i-- > 0;) {
        if (pid_in(pids, count, st->observers[i].pid)) continue;
        AXObserverRecord rec = st->observers[i];
        st->observers[i] = st->observers[--st->observer_count];
        pthread_mutex_unlock(&st->lock);
        if (loop && rec.source) CFRunLoopRemoveSource(loop, rec.source, kCFRunLoopDefaultMode);
        MD_LOG_D("stopped observing pid %d: it terminated", (int)rec.pid);
        axui_release_record(&rec);
        pthread_mutex_lock(&st->lock);
    }
    pthread_mutex_unlock(&st->lock);

    for (size_t i = 0; i < st->known_count; i++)
        if (!pid_in(pids, count, st->known_pids[i])) changes++;
    for (size_t i = 0; i < count; i++) {
        pid_t pid = pids[i];
        bool known = pid_in(st->known_pids, st->known_count, pid);
        if (!known) changes++;
        if ((known && pid != retry) || axui_has_record(st, pid)) continue;
        AXObserverRecord rec;
        if (axui_observe_app(ctx, st, pid, &rec) != 0) continue;
        if (axui_append_record(st, &rec) != 0) {
            axui_release_record(&rec);
            continue;
        }
        if (loop) CFRunLoopAddSource(loop, rec.source, kCFRunLoopDefaultMode);
        if (known || loop) MD_LOG_D("observing pid %d", (int)pid);
    }

    pid_t *known = malloc((count ? count : 1) * sizeof(*known));
    if (known) {
        memcpy(known, pids, count * sizeof(*known));
        free(st->known_pids);
        st->known_pids = known;
        st->known_count = count;
    }
    /* A reused pid belongs to a new app: let it be reported again. */
    size_t kept = 0;
    for (size_t i = 0; i < st->quiet_count; i++)
        if (pid_in(pids, count, st->quiet_pids[i])) st->quiet_pids[kept++] = st->quiet_pids[i];
    st->quiet_count = kept;
    return changes;
}

static void axui_run_reconcile(MdA11yCtx *ctx, AXUIState *st, pid_t *pids, size_t count,
                               pid_t retry) {
    size_t changes = axui_reconcile(ctx, st, pids, count, retry, CFRunLoopGetCurrent());
    free(pids);
    /* An app that appeared, left, or finished launching changes the tree. */
    if (changes || retry > 0) md_a11y_change_dispatch(ctx);
}

/* Called on the main thread by the app tracker. Hands the current app list
 * to the event thread, which owns the observers once it runs. */
static void axui_request_reconcile(MdA11yCtx *ctx, AXUIState *st, pid_t retry) {
    size_t count = 0;
    pid_t *pids = axui_gui_pids(&count);
    if (!pids) return;
    pthread_mutex_lock(&st->lock);
    CFRunLoopRef loop = st->event_run_loop;
    if (loop && !st->stop_requested) {
        CFRunLoopPerformBlock(loop, kCFRunLoopDefaultMode, ^{
            axui_run_reconcile(ctx, st, pids, count, retry);
        });
        CFRunLoopWakeUp(loop);
        pids = NULL;
    } else if (!st->stop_requested) {
        st->reconcile_pending = 1;
    }
    pthread_mutex_unlock(&st->lock);
    free(pids);
}

/* Follows app launches and terminations, event-driven: KVO on NSWorkspace's
 * runningApplications (inserted/removed apps, of every activation policy),
 * and on each launched app's activationPolicy and finishedLaunching, since a
 * new app often starts as prohibited and becomes a regular app as it
 * finishes launching. KVO is delivered on the main thread. */
static void *const kMDAXWorkspaceContext = (void *)&kMDAXWorkspaceContext;
static void *const kMDAXAppContext = (void *)&kMDAXAppContext;

@interface MDAXAppTracker : NSObject
- (instancetype)initWithContext:(MdA11yCtx *)ctx state:(AXUIState *)st;
- (void)start;
- (void)stop;
@end

@implementation MDAXAppTracker {
    pthread_mutex_t _mu;
    MdA11yCtx *_ctx;
    AXUIState *_st;
    NSMutableSet<NSRunningApplication *> *_watched;
    BOOL _observingWorkspace;
}

- (instancetype)initWithContext:(MdA11yCtx *)ctx state:(AXUIState *)st {
    if ((self = [super init])) {
        pthread_mutex_init(&_mu, NULL);
        _ctx = ctx;
        _st = st;
        _watched = [NSMutableSet set];
    }
    return self;
}

- (void)dealloc {
    pthread_mutex_destroy(&_mu);
}

- (void)start {
    pthread_mutex_lock(&_mu);
    [[NSWorkspace sharedWorkspace] addObserver:self forKeyPath:@"runningApplications"
        options:NSKeyValueObservingOptionNew | NSKeyValueObservingOptionOld
        context:kMDAXWorkspaceContext];
    _observingWorkspace = YES;
    pthread_mutex_unlock(&_mu);
}

/* _mu held */
- (void)watch:(NSRunningApplication *)app {
    if ([_watched containsObject:app]) return;
    [app addObserver:self forKeyPath:@"activationPolicy" options:0 context:kMDAXAppContext];
    [app addObserver:self forKeyPath:@"finishedLaunching" options:0 context:kMDAXAppContext];
    [_watched addObject:app];
}

/* _mu held */
- (void)unwatch:(NSRunningApplication *)app {
    if (![_watched containsObject:app]) return;
    [app removeObserver:self forKeyPath:@"activationPolicy" context:kMDAXAppContext];
    [app removeObserver:self forKeyPath:@"finishedLaunching" context:kMDAXAppContext];
    [_watched removeObject:app];
}

- (void)stop {
    pthread_mutex_lock(&_mu);
    _st = NULL;
    _ctx = NULL;
    if (_observingWorkspace) {
        [[NSWorkspace sharedWorkspace] removeObserver:self forKeyPath:@"runningApplications"
                                              context:kMDAXWorkspaceContext];
        _observingWorkspace = NO;
    }
    for (NSRunningApplication *app in [_watched allObjects]) [self unwatch:app];
    pthread_mutex_unlock(&_mu);
}

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    if (context != kMDAXWorkspaceContext && context != kMDAXAppContext) {
        [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
        return;
    }
    pthread_mutex_lock(&_mu);
    if (!_st) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    pid_t retry = 0;
    if (context == kMDAXWorkspaceContext) {
        NSKeyValueChange kind = [change[NSKeyValueChangeKindKey] unsignedIntegerValue];
        if (kind == NSKeyValueChangeInsertion) {
            for (NSRunningApplication *app in change[NSKeyValueChangeNewKey]) {
                MD_LOG_D("app launched: pid %d", (int)app.processIdentifier);
                [self watch:app];
            }
        } else if (kind == NSKeyValueChangeRemoval) {
            for (NSRunningApplication *app in change[NSKeyValueChangeOldKey]) {
                MD_LOG_D("app terminated: pid %d", (int)app.processIdentifier);
                [self unwatch:app];
            }
        }
    } else {
        retry = ((NSRunningApplication *)object).processIdentifier;
    }
    axui_request_reconcile(_ctx, _st, retry);
    pthread_mutex_unlock(&_mu);
}

@end

static void *axui_event_loop_thread(void *data) {
    MdA11yCtx *ctx = data;
    AXUIState *st = ctx ? ctx->backend_data : NULL;
    if (!st) return NULL;

    @autoreleasepool {
        CFRunLoopRef run_loop = CFRunLoopGetCurrent();
        CFRetain(run_loop);

        pthread_mutex_lock(&st->lock);
        if (st->stop_requested) {
            /* destroy() won the race — it never saw our run loop */
            pthread_mutex_unlock(&st->lock);
            CFRelease(run_loop);
            return NULL;
        }
        st->event_run_loop = run_loop;
        for (size_t i = 0; i < st->observer_count; i++) {
            if (st->observers[i].source) {
                CFRunLoopAddSource(run_loop, st->observers[i].source,
                                   kCFRunLoopDefaultMode);
            }
        }
        bool pending = st->reconcile_pending;
        st->reconcile_pending = 0;
        pthread_mutex_unlock(&st->lock);

        /* An app launched or quit between subscribing and this loop
         * starting: catch up once, then follow events. */
        if (pending) {
            size_t count = 0;
            pid_t *pids = axui_gui_pids(&count);
            if (pids) axui_run_reconcile(ctx, st, pids, count, 0);
        }

        /* Event-driven: teardown stops this by enqueuing a CFRunLoopStop
         * block on this loop (see axui_teardown_subscription) — no polling
         * wake-up needed, and the stop is honoured even if it was enqueued
         * between the publish above and this call. */
        CFRunLoopRun();

        pthread_mutex_lock(&st->lock);
        for (size_t i = 0; i < st->observer_count; i++) {
            if (st->observers[i].source) {
                CFRunLoopRemoveSource(run_loop, st->observers[i].source,
                                      kCFRunLoopDefaultMode);
            }
        }
        st->event_run_loop = NULL;
        pthread_mutex_unlock(&st->lock);

        CFRelease(run_loop);
    }

    return NULL;
}

/* ── Vtable implementation ───────────────────────────────────── */

static int axui_init(MdA11yCtx *ctx) {
    /* Fail fast without accessibility trust instead of waiting on AX IPC. */
    if (!md_macos_accessibility_allowed()) {
        MD_LOG_E("accessibility permission not granted — list this executable in %s",
                 md_macos_accessibility_pane());
        return -1;
    }

    AXUIState *st = calloc(1, sizeof(AXUIState));
    if (!st) return -1;

    pthread_mutex_init(&st->lock, NULL);
    pthread_mutex_init(&st->walk_lock, NULL);
    pthread_mutex_init(&st->registry_lock, NULL);
    st->connected = 1;
    st->ctx = ctx;
    ctx->backend_data = st;
    return 0;
}

static int axui_get_tree_unlocked(MdA11yCtx *ctx, MdA11yNode **out_root,
                                  bool all_apps, int max_depth) {
    AXUIState *st = ctx->backend_data;
    if (!st || !st->connected || !out_root) return -1;

    __atomic_store_n(&st->next_id, 0, __ATOMIC_RELAXED);

    /* Create root "desktop" node */
    MdA11yNode *root = calloc(1, sizeof(MdA11yNode));
    if (!root) return -1;

    root->id = strdup("desktop");
    root->role = strdup(md_a11y_role_name(MD_A11Y_ROLE_DESKTOP));
    root->label = strdup("Desktop");

    CFMutableDictionaryRef registry = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    WalkLimits lim = walk_limits(max_depth, MD_AX_MAX_CHILDREN, registry);
    --lim.nodes_left; /* synthetic desktop root */

    @autoreleasepool {
        NSWorkspace *ws = NSWorkspace.sharedWorkspace;
        NSRunningApplication *front = all_apps ? nil : ws.frontmostApplication;
        NSArray<NSRunningApplication *> *apps = all_apps ? ws.runningApplications :
            front ? @[front] : @[];

        /* Count GUI apps (those with an activation policy of regular or accessory) */
        NSMutableArray<NSRunningApplication *> *guiApps = [NSMutableArray array];
        for (NSRunningApplication *app in apps) {
            if (app.activationPolicy == NSApplicationActivationPolicyRegular ||
                app.activationPolicy == NSApplicationActivationPolicyAccessory) {
                [guiApps addObject:app];
            }
        }

        int app_count = max_depth ? (int)guiApps.count : 0;
        if (app_count > MD_AX_MAX_CHILDREN) {
            lim.truncated = true;
            app_count = MD_AX_MAX_CHILDREN;
        }

        if (app_count > 0) {
            root->children = calloc((size_t)app_count, sizeof(MdA11yNode *));
            if (root->children) {
                int actual = 0;
                for (int i = 0; i < app_count && !walk_exhausted(&lim); i++) {
                    NSRunningApplication *nsApp = guiApps[(NSUInteger)i];
                    pid_t pid = nsApp.processIdentifier;

                    AXUIElementRef appElem = AXUIElementCreateApplication(pid);
                    if (!appElem) continue;

                    MdA11yNode *app_node = walk_element(st, appElem, 1, &lim);
                    if (app_node) {
                        /* Override label with localized app name if available */
                        if (nsApp.localizedName) {
                            free(app_node->label);
                            app_node->label = strdup([nsApp.localizedName UTF8String]);
                        }
                        root->children[actual++] = app_node;
                    }

                    CFRelease(appElem);
                }
                root->child_count = actual;
            }
        }
    }

    /* Ids handed out by this walk resolve without another walk. A
     * desktop-only response has no native ids and must not evict the cache. */
    if (registry && root->child_count) {
        pthread_mutex_lock(&st->registry_lock);
        CFMutableDictionaryRef *slot = all_apps && max_depth == MD_AX_MAX_DEPTH
            ? &st->registry : &st->query_registry;
        CFMutableDictionaryRef old = *slot;
        *slot = registry;
        pthread_mutex_unlock(&st->registry_lock);
        if (old) CFRelease(old);
    } else if (registry) {
        CFRelease(registry);
    }

    root->truncated = lim.truncated;
    *out_root = root;
    return 0;
}

static MdA11yNode *axui_query_desktop(MdA11yCtx *ctx, bool all_apps, int depth) {
    AXUIState *st = ctx ? ctx->backend_data : NULL;
    if (!st || !md_macos_accessibility_allowed()) return NULL;
    int max_depth = depth < 0 || depth > MD_AX_MAX_DEPTH ? MD_AX_MAX_DEPTH : depth;
    MdA11yNode *root = NULL;
    pthread_mutex_lock(&st->walk_lock);
    axui_get_tree_unlocked(ctx, &root, all_apps, max_depth);
    pthread_mutex_unlock(&st->walk_lock);
    return root;
}

static int axui_get_tree(MdA11yCtx *ctx, MdA11yNode **out_root) {
    *out_root = axui_query_desktop(ctx, true, -1);
    return *out_root ? 0 : -1;
}

static void axui_forget_apps(AXUIState *st) {
    free(st->known_pids);
    st->known_pids = NULL;
    st->known_count = 0;
    free(st->quiet_pids);
    st->quiet_pids = NULL;
    st->quiet_count = st->quiet_capacity = 0;
}

static int axui_subscribe_changes(MdA11yCtx *ctx, MdA11yChangeCb cb,
                                  void *userdata) {
    AXUIState *st = ctx ? ctx->backend_data : NULL;
    if (!st || !st->connected || !cb) return -1;
    (void)userdata; /* callback + userdata are stored on ctx by a11y.c */

    pthread_mutex_lock(&st->lock);
    if (st->subscribed) {
        /* Observers already registered; a11y.c swapped the callback. */
        pthread_mutex_unlock(&st->lock);
        return 0;
    }
    st->subscribed = 1; /* claim; released below on failure */
    st->stop_requested = 0;
    st->reconcile_pending = 0;
    pthread_mutex_unlock(&st->lock);

    if (!md_macos_accessibility_allowed()) {
        MD_LOG_I("accessibility permission required for AXObserver subscriptions (%s)",
                 md_macos_accessibility_pane());
        pthread_mutex_lock(&st->lock);
        st->subscribed = 0;
        pthread_mutex_unlock(&st->lock);
        return -1;
    }

    /* The AXObserver API is scoped to one target application PID. The backend
     * snapshots the whole desktop, so subscribe with one observer per GUI app,
     * then follow launches and terminations (MDAXAppTracker). */
    size_t app_count = 0;
    pid_t *pids = axui_gui_pids(&app_count);
    if (pids) axui_reconcile(ctx, st, pids, app_count, 0, NULL);
    free(pids);
    MD_LOG_I("AX change observers registered for %zu of %zu GUI apps; %zu unsupported or "
             "not responding (named at debug level); following app launches",
             st->observer_count, st->known_count, st->quiet_count);
    if (st->observer_count == 0) {
        MD_LOG_E("failed to create any AXObserver subscriptions");
        pthread_mutex_lock(&st->lock);
        st->subscribed = 0;
        pthread_mutex_unlock(&st->lock);
        axui_forget_apps(st);
        return -1;
    }

    int err = pthread_create(&st->event_thread, NULL,
                             axui_event_loop_thread, ctx);
    if (err != 0) {
        pthread_mutex_lock(&st->lock);
        st->subscribed = 0;
        AXObserverRecord *cleanup_records = st->observers;
        size_t cleanup_count = st->observer_count;
        st->observers = NULL;
        st->observer_count = st->observer_capacity = 0;
        pthread_mutex_unlock(&st->lock);

        axui_release_observer_records(cleanup_records, cleanup_count);
        axui_forget_apps(st);
        return -1;
    }

    MDAXAppTracker *tracker = [[MDAXAppTracker alloc] initWithContext:ctx state:st];
    [tracker start];
    pthread_mutex_lock(&st->lock);
    st->event_thread_started = 1;
    st->tracker = (__bridge_retained void *)tracker;
    pthread_mutex_unlock(&st->lock);
    /* Catch an app that launched while observers were being registered. */
    axui_request_reconcile(ctx, st, 0);

    return 0;
}

/* Single teardown path shared by unsubscribe and destroy. Stops app
 * tracking, then the backend-owned run loop thread (which removes its
 * CFRunLoop sources on the way out), joins it, then removes every AX
 * notification and releases the observers. The user callback is not
 * touched here: a11y.c has already cleared and drained it before calling us.
 *
 * The observers are scheduled only on the backend's own thread, never on
 * the caller's run loop, so joining that thread is what guarantees no
 * AXObserver callback is still executing when this returns. If this were
 * ever reached from the event thread itself (unsubscribe inside the
 * callback — documented as unsupported) the join is skipped to avoid
 * self-deadlock. Idempotent. */
static void axui_teardown_subscription(AXUIState *st) {
    pthread_t event_thread;
    int join_thread = 0;
    CFRunLoopRef run_loop = NULL;

    pthread_mutex_lock(&st->lock);
    void *tracker_ref = st->tracker;
    st->tracker = NULL;
    pthread_mutex_unlock(&st->lock);
    if (tracker_ref) {
        /* stop waits for a KVO callout in progress. KVO does not retain its
         * observer, so the last release happens on the main thread, after
         * any callout there has returned. */
        MDAXAppTracker *tracker = (__bridge_transfer MDAXAppTracker *)tracker_ref;
        [tracker stop];
        dispatch_async(dispatch_get_main_queue(), ^{ (void)tracker; });
    }

    pthread_mutex_lock(&st->lock);
    st->subscribed = 0;
    /* Order matters: stop_requested is set under the same lock the
     * thread uses to publish its run loop, so the stop can never be
     * lost to a thread that has not started running yet. */
    st->stop_requested = 1;
    if (st->event_run_loop) {
        run_loop = st->event_run_loop;
        CFRetain(run_loop);
    }
    if (st->event_thread_started) {
        event_thread = st->event_thread;
        join_thread = 1;
        st->event_thread_started = 0;
    }
    pthread_mutex_unlock(&st->lock);

    if (run_loop) {
        /* CFRunLoopStop() only takes effect on a loop that is currently
         * running (it flags the current mode), so a stop issued between the
         * thread publishing its loop and entering CFRunLoopRun() would be
         * lost and the join below would hang. Enqueue the stop as a block
         * instead: the run loop keeps it and performs it on its next pass in
         * this mode, whether the loop is already running or about to start,
         * and CFRunLoopStop from inside the loop is never lost. */
        CFRunLoopPerformBlock(run_loop, kCFRunLoopDefaultMode, ^{
            CFRunLoopStop(CFRunLoopGetCurrent());
        });
        CFRunLoopWakeUp(run_loop);
        CFRelease(run_loop);
    }

    if (join_thread && !pthread_equal(pthread_self(), event_thread))
        pthread_join(event_thread, NULL);

    pthread_mutex_lock(&st->lock);
    AXObserverRecord *records = st->observers;
    size_t record_count = st->observer_count;
    st->observers = NULL;
    st->observer_count = st->observer_capacity = 0;
    pthread_mutex_unlock(&st->lock);

    axui_release_observer_records(records, record_count);
    axui_forget_apps(st);
}

static void axui_unsubscribe_changes(MdA11yCtx *ctx) {
    AXUIState *st = ctx ? ctx->backend_data : NULL;
    if (!st) return;
    axui_teardown_subscription(st);
}

static void axui_destroy(MdA11yCtx *ctx) {
    AXUIState *st = ctx->backend_data;
    if (!st) return;

    pthread_mutex_lock(&st->lock);
    st->connected = 0;
    pthread_mutex_unlock(&st->lock);

    axui_teardown_subscription(st);
    /* A walk or resolve still running would be a caller lifetime bug;
     * taking the walk lock at least waits for a walk in progress. */
    pthread_mutex_lock(&st->walk_lock);
    pthread_mutex_unlock(&st->walk_lock);
    if (st->registry) CFRelease(st->registry);
    if (st->query_registry) CFRelease(st->query_registry);
    pthread_mutex_destroy(&st->registry_lock);
    pthread_mutex_destroy(&st->walk_lock);
    pthread_mutex_destroy(&st->lock);
    free(st);
    ctx->backend_data = NULL;
}

/* ── Singleton vtable ────────────────────────────────────────── */

static bool axui_is_connected(const MdA11yCtx *ctx) {
    const AXUIState *st = ctx->backend_data;
    /* Tree walks need trust, not observers: change subscriptions are optional. */
    return st && st->connected && md_macos_accessibility_allowed();
}

static const MdA11yBackend axui_backend = {
    .is_connected      = axui_is_connected,
    .hit_test          = axui_hit_test,
    .act               = axui_act,
    .resolve           = axui_resolve,
    .focused           = axui_focused,
    .prepare_text_edit = axui_prepare_text_edit,
    .finish_text_edit  = axui_finish_text_edit,
    .init              = axui_init,
    .get_tree          = axui_get_tree,
    .query_desktop     = axui_query_desktop,
    .subscribe_changes   = axui_subscribe_changes,
    .unsubscribe_changes = axui_unsubscribe_changes,
    .destroy             = axui_destroy,
};

const MdA11yBackend *md_a11y_backend_create(void) {
    return &axui_backend;
}
