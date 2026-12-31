/* Native AX adapter with owned CF objects in place of WindowServer IPC.
 * Elements are CFStrings named in a small model; the production backend is
 * compiled against fakes of the AX calls it makes. */
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#include "md_test.h"
#include <string.h>

typedef struct {
    const char *name, *role, *parent, *title;
    const char *children[6];
    bool press, pick, raise;
    bool focus_settable, selected_settable, rows_settable;
    bool disabled;
    bool focus_ignored;     /* accepts AXFocused but does not take focus */
    AXError press_error;
    CGRect frame;
    int pid;                /* 0 = 123 */
    /* mutable state */
    bool selected, focused, main_window;
} FakeEl;

static FakeEl model[] = {
    { .name = "app", .role = "AXApplication", .children = {"win", "menuitem"} },
    { .name = "win", .role = "AXWindow", .parent = "app", .title = "Fixture", .raise = true,
      .children = {"button", "field", "table", "plain", "disabled"}, .frame = {{100, 100}, {400, 300}} },
    { .name = "button", .role = "AXButton", .parent = "win", .title = "Go", .press = true,
      .children = {"button-title"}, .frame = {{120, 200}, {80, 40}} },
    { .name = "button-title", .role = "AXStaticText", .parent = "button", .title = "Go",
      .frame = {{130, 210}, {60, 20}} },
    { .name = "field", .role = "AXTextField", .parent = "win", .focus_settable = true,
      .frame = {{120, 260}, {200, 24}} },
    { .name = "table", .role = "AXOutline", .parent = "win", .rows_settable = true,
      .children = {"row"}, .frame = {{300, 120}, {180, 200}} },
    { .name = "row", .role = "AXRow", .parent = "table", .selected_settable = true,
      .children = {"cell"}, .frame = {{300, 120}, {180, 24}} },
    { .name = "cell", .role = "AXCell", .parent = "row", .children = {"label"},
      .frame = {{300, 120}, {180, 24}} },
    { .name = "label", .role = "AXStaticText", .parent = "cell", .title = "Inbox",
      .frame = {{310, 124}, {60, 16}} },
    { .name = "plain", .role = "AXGroup", .parent = "win", .children = {"plain-text"},
      .frame = {{120, 320}, {100, 40}} },
    { .name = "plain-text", .role = "AXStaticText", .parent = "plain", .title = "Hello",
      .children = {"plain-inner"}, .frame = {{125, 325}, {90, 30}} },
    { .name = "plain-inner", .role = "AXImage", .parent = "plain-text", .frame = {{130, 330}, {10, 10}} },
    { .name = "menuitem", .role = "AXMenuItem", .parent = "app", .title = "Open", .press = true, .pick = true },
    { .name = "disabled", .role = "AXButton", .parent = "win", .press = true, .disabled = true,
      .frame = {{0, 0}, {10, 10}} },
    { .name = "occluder", .role = "AXButton", .title = "Cover", .pid = 456 },
};
#define MODEL_COUNT (sizeof(model) / sizeof(model[0]))

static AXUIElementRef front;
static AXError hit_error;
static int pressed_count;
static char last_action[64], last_pressed[64];
static int frontmost_sets, raises, hit_tests;
static void windows_only_target(void);

static FakeEl *fake(AXUIElementRef elem) {
    if (!elem || CFGetTypeID(elem) != CFStringGetTypeID()) return NULL;
    char name[64];
    if (!CFStringGetCString((CFStringRef)elem, name, sizeof(name), kCFStringEncodingUTF8)) return NULL;
    for (size_t i = 0; i < MODEL_COUNT; i++)
        if (!strcmp(model[i].name, name)) return &model[i];
    return NULL;
}
static FakeEl *named(const char *name) {
    for (size_t i = 0; i < MODEL_COUNT; i++)
        if (!strcmp(model[i].name, name)) return &model[i];
    return NULL;
}
static CFStringRef el(const char *name) {
    return CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
}
static void reset_model(void) {
    for (size_t i = 0; i < MODEL_COUNT; i++)
        model[i].selected = model[i].focused = model[i].main_window = false;
    pressed_count = frontmost_sets = raises = hit_tests = 0;
    windows_only_target();
    last_action[0] = last_pressed[0] = 0;
    hit_error = kAXErrorSuccess;
    front = NULL;
}

static AXUIElementRef fake_desktop(void) { return (AXUIElementRef)CFRetain(CFSTR("desktop")); }
static AXUIElementRef fake_app(pid_t pid) { (void)pid; return (AXUIElementRef)el("app"); }
static Boolean fake_trusted(void) { return true; }
static AXError fake_pid(AXUIElementRef elem, pid_t *pid) {
    FakeEl *f = fake(elem);
    *pid = f && f->pid ? f->pid : 123;
    return kAXErrorSuccess;
}
static AXError fake_hit(AXUIElementRef desktop, float x, float y, AXUIElementRef *out) {
    (void)desktop; (void)x; (void)y;
    hit_tests++;
    *out = front ? (AXUIElementRef)CFRetain(front) : NULL;
    return hit_error;
}
static AXError fake_perform(AXUIElementRef elem, CFStringRef action) {
    FakeEl *f = fake(elem);
    CFStringGetCString(action, last_action, sizeof(last_action), kCFStringEncodingUTF8);
    if (CFEqual(action, kAXRaiseAction)) { raises++; return kAXErrorSuccess; }
    if (!f) return kAXErrorInvalidUIElement;
    if (f->press_error) return f->press_error;
    if (CFEqual(action, kAXPressAction) && !f->press) return kAXErrorActionUnsupported;
    if (CFEqual(action, kAXPickAction) && !f->pick) return kAXErrorActionUnsupported;
    pressed_count++;
    snprintf(last_pressed, sizeof(last_pressed), "%s", f->name);
    return kAXErrorSuccess;
}
static AXError fake_actions(AXUIElementRef elem, CFArrayRef *names) {
    FakeEl *f = fake(elem);
    if (!f) return kAXErrorInvalidUIElement;
    CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (f->press) CFArrayAppendValue(list, kAXPressAction);
    if (f->pick) CFArrayAppendValue(list, kAXPickAction);
    if (f->raise) CFArrayAppendValue(list, kAXRaiseAction);
    *names = list;
    return kAXErrorSuccess;
}
static AXError fake_copy(AXUIElementRef elem, CFStringRef attr, CFTypeRef *out) {
    *out = NULL;
    FakeEl *f = fake(elem);
    if (!f) return kAXErrorInvalidUIElement;
    if (CFEqual(attr, kAXRoleAttribute)) *out = el(f->role);
    else if (CFEqual(attr, kAXTitleAttribute) && f->title) *out = el(f->title);
    else if (CFEqual(attr, kAXParentAttribute) && f->parent) *out = el(f->parent);
    else if (CFEqual(attr, kAXWindowAttribute) && f->parent) *out = el("win");
    else if (CFEqual(attr, kAXEnabledAttribute)) *out = CFRetain(f->disabled ? kCFBooleanFalse : kCFBooleanTrue);
    else if (CFEqual(attr, kAXSelectedAttribute)) *out = CFRetain(f->selected ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(attr, kAXFocusedAttribute)) *out = CFRetain(f->focused ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(attr, kAXMainAttribute)) *out = CFRetain(f->main_window ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(attr, kAXPositionAttribute) && f->frame.size.width > 0)
        *out = AXValueCreate(kAXValueCGPointType, &f->frame.origin);
    else if (CFEqual(attr, kAXSizeAttribute) && f->frame.size.width > 0)
        *out = AXValueCreate(kAXValueCGSizeType, &f->frame.size);
    else if (CFEqual(attr, kAXChildrenAttribute)) {
        CFMutableArrayRef kids = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        for (int i = 0; i < 6 && f->children[i]; i++) {
            CFStringRef child = el(f->children[i]);
            CFArrayAppendValue(kids, child);
            CFRelease(child);
        }
        *out = kids;
    }
    return *out ? kAXErrorSuccess : kAXErrorNoValue;
}
static AXError fake_copy_multi(AXUIElementRef elem, CFArrayRef attrs, AXCopyMultipleAttributeOptions options,
                               CFArrayRef *out) {
    (void)options;
    if (!fake(elem)) return kAXErrorInvalidUIElement;
    CFMutableArrayRef values = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (CFIndex i = 0; i < CFArrayGetCount(attrs); i++) {
        CFTypeRef value = NULL;
        fake_copy(elem, CFArrayGetValueAtIndex(attrs, i), &value);
        CFArrayAppendValue(values, value ? value : kCFNull);
        if (value) CFRelease(value);
    }
    *out = values;
    return kAXErrorSuccess;
}
static AXError fake_settable(AXUIElementRef elem, CFStringRef attr, Boolean *settable) {
    FakeEl *f = fake(elem);
    if (!f) return kAXErrorInvalidUIElement;
    *settable = (CFEqual(attr, kAXFocusedAttribute) && f->focus_settable) ||
                (CFEqual(attr, kAXSelectedAttribute) && f->selected_settable) ||
                (CFEqual(attr, kAXSelectedRowsAttribute) && f->rows_settable);
    return kAXErrorSuccess;
}
static AXError fake_set(AXUIElementRef elem, CFStringRef attr, CFTypeRef value) {
    FakeEl *f = fake(elem);
    if (!f) return kAXErrorInvalidUIElement;
    bool on = value == kCFBooleanTrue;
    if (CFEqual(attr, kAXFrontmostAttribute)) { frontmost_sets++; return kAXErrorSuccess; }
    if (CFEqual(attr, kAXMainAttribute)) { f->main_window = on; return kAXErrorSuccess; }
    if (CFEqual(attr, kAXFocusedAttribute)) {
        if (!f->focus_settable) return kAXErrorAttributeUnsupported;
        if (!f->focus_ignored) f->focused = on;
        return kAXErrorSuccess;
    }
    if (CFEqual(attr, kAXSelectedAttribute)) {
        if (!f->selected_settable) return kAXErrorAttributeUnsupported;
        f->selected = on;
        return kAXErrorSuccess;
    }
    return kAXErrorAttributeUnsupported;
}
static float last_timeout;
static AXError fake_timeout(AXUIElementRef elem, float seconds) {
    (void)elem;
    last_timeout = seconds;
    return kAXErrorSuccess;
}

/* Observers: one CFString per pid; creation fails for pids in observer_refuse. */
static pid_t observer_refuse = -100;
static int observers_created, notifications_added;
static AXError fake_observer_create(pid_t pid, AXObserverCallback cb, AXObserverRef *out) {
    (void)cb;
    if (pid == observer_refuse) return kAXErrorCannotComplete;
    char name[32];
    snprintf(name, sizeof(name), "observer-%d", (int)pid);
    *out = (AXObserverRef)el(name);
    observers_created++;
    return kAXErrorSuccess;
}
static AXError fake_observer_add(AXObserverRef o, AXUIElementRef e, CFStringRef n, void *refcon) {
    (void)o; (void)e; (void)n; (void)refcon;
    notifications_added++;
    return kAXErrorSuccess;
}
static AXError fake_observer_remove(AXObserverRef o, AXUIElementRef e, CFStringRef n) {
    (void)o; (void)e; (void)n;
    return kAXErrorSuccess;
}
static void fake_source_perform(void *info) { (void)info; }
static CFRunLoopSourceRef fake_observer_source(AXObserverRef o) {
    (void)o;
    static CFRunLoopSourceRef source;
    if (!source) {
        CFRunLoopSourceContext context = { .perform = fake_source_perform };
        source = CFRunLoopSourceCreate(NULL, 0, &context);
    }
    return source;
}

#define AXUIElementCreateSystemWide fake_desktop
#define AXUIElementCreateApplication fake_app
#define AXIsProcessTrusted fake_trusted
#define AXUIElementGetPid fake_pid
#define AXUIElementCopyElementAtPosition fake_hit
#define AXUIElementPerformAction fake_perform
#define AXUIElementCopyActionNames fake_actions
#define AXUIElementCopyAttributeValue fake_copy
#define AXUIElementCopyMultipleAttributeValues fake_copy_multi
#define AXUIElementIsAttributeSettable fake_settable
#define AXUIElementSetAttributeValue fake_set
#define AXUIElementSetMessagingTimeout fake_timeout
#define AXObserverCreate fake_observer_create
#define AXObserverAddNotification fake_observer_add
#define AXObserverRemoveNotification fake_observer_remove
#define AXObserverGetRunLoopSource fake_observer_source
#define MD_AXUI_IS_ELEMENT(v) (CFGetTypeID(v) == CFStringGetTypeID())

/* On-screen windows, front to back, as the window server reports them. */
typedef struct { int pid, layer; double alpha; const char *owner; CGRect frame; } FakeWin;
static FakeWin fake_windows[4];
static int fake_window_count = -1;   /* -1: the list is unavailable */
static CFArrayRef fake_window_list(void) {
    if (fake_window_count < 0) return NULL;
    CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (int i = 0; i < fake_window_count; i++) {
        const FakeWin *w = &fake_windows[i];
        CFDictionaryRef bounds = CGRectCreateDictionaryRepresentation(w->frame);
        CFNumberRef pid = CFNumberCreate(NULL, kCFNumberIntType, &w->pid);
        CFNumberRef layer = CFNumberCreate(NULL, kCFNumberIntType, &w->layer);
        CFNumberRef alpha = CFNumberCreate(NULL, kCFNumberDoubleType, &w->alpha);
        CFStringRef owner = CFStringCreateWithCString(NULL, w->owner, kCFStringEncodingUTF8);
        const void *keys[] = { kCGWindowBounds, kCGWindowOwnerPID, kCGWindowLayer, kCGWindowAlpha,
                               kCGWindowOwnerName };
        const void *vals[] = { bounds, pid, layer, alpha, owner };
        CFDictionaryRef d = CFDictionaryCreate(NULL, keys, vals, 5, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
        CFArrayAppendValue(list, d);
        CFRelease(d); CFRelease(bounds); CFRelease(pid); CFRelease(layer); CFRelease(alpha);
        CFRelease(owner);
    }
    return list;
}
static void windows_only_target(void) {
    fake_windows[0] = (FakeWin){ 123, 0, 1, "Fixture", {{0, 0}, {2000, 2000}} };
    fake_window_count = 1;
}
#define MD_AXUI_COPY_WINDOW_LIST() fake_window_list()
/* libmetadesk defines the real class; the copy under test needs its own name. */
#define MDAXAppTracker MDAXAppTrackerUnderTest
#include "../src/core/a11y_axui.m"

static AXUIState state;
static MdA11yCtx ctx = { .vtable = &axui_backend, .backend_data = &state };

static char *id_of(const char *name) {
    CFStringRef e = el(name);
    char *id = axui_element_id((AXUIElementRef)e);
    CFRelease(e);
    return id;
}

static MdA11yActOutcome act(const char *name, MdA11yVerb verb, MdA11yActResult *res) {
    char *id = id_of(name);
    MdA11yActOutcome outcome = axui_act(&ctx, id, verb, res);
    free(id);
    return outcome;
}

static void set_front(const char *name) {
    static CFStringRef held;
    if (held) CFRelease(held);
    held = name ? el(name) : NULL;
    front = (AXUIElementRef)held;
}

static bool plan_is(MdA11yVerb verb, AxFacts facts, const AxPlanStep *want, int count) {
    AxPlanStep plan[AXP_MAX];
    int n = axui_plan(verb, &facts, plan);
    if (n != count) return false;
    for (int i = 0; i < n; i++) if (plan[i] != want[i]) return false;
    return true;
}

static void test_plan_policy(void) {
    MD_CHECK(plan_is(MD_A11Y_VERB_CLICK, (AxFacts){ .can_press = true },
                     (AxPlanStep[]){ AXP_PRESS, AXP_POINT }, 2));
    MD_CHECK(plan_is(MD_A11Y_VERB_CLICK, (AxFacts){ .menu_item = true, .can_pick = true, .can_press = true },
                     (AxPlanStep[]){ AXP_PICK, AXP_PRESS, AXP_POINT }, 3));
    MD_CHECK(plan_is(MD_A11Y_VERB_CLICK, (AxFacts){ .row = true },
                     (AxPlanStep[]){ AXP_SELECT_ROW, AXP_POINT }, 2));
    MD_CHECK(plan_is(MD_A11Y_VERB_CLICK, (AxFacts){ 0 }, (AxPlanStep[]){ AXP_POINT }, 1));
    MD_CHECK(plan_is(MD_A11Y_VERB_FOCUS, (AxFacts){ .focus_settable = true, .can_press = true },
                     (AxPlanStep[]){ AXP_FOCUS, AXP_POINT }, 2));
    MD_CHECK(plan_is(MD_A11Y_VERB_FOCUS, (AxFacts){ .row = true },
                     (AxPlanStep[]){ AXP_SELECT_ROW, AXP_POINT }, 2));
    MD_CHECK(plan_is(MD_A11Y_VERB_FOCUS, (AxFacts){ .window = true, .can_raise = true },
                     (AxPlanStep[]){ AXP_RAISE, AXP_POINT }, 2));
    MD_CHECK(plan_is(MD_A11Y_VERB_POINT, (AxFacts){ .can_press = true, .row = true },
                     (AxPlanStep[]){ AXP_POINT }, 1));
    puts("  PASS: plans prefer AXPress/AXPick/AXFocused/AXSelected, point last");
}

static void test_semantic_click(void) {
    MdA11yActResult res;
    reset_model();
    set_front("occluder"); /* semantic methods never consult the hit test */
    MD_CHECK(act("button", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_DONE);
    MD_CHECK(!strcmp(res.method, "AXPress") && !strcmp(last_pressed, "button") && hit_tests == 0);

    reset_model();
    MD_CHECK(act("menuitem", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_DONE);
    MD_CHECK(!strcmp(res.method, "AXPick") && !strcmp(last_action, "AXPick"));

    /* A label in a source-list row selects the row; nothing is pressed. */
    reset_model();
    MD_CHECK(act("label", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_DONE);
    MD_CHECK(!strcmp(res.method, "AXSelected") && named("row")->selected && pressed_count == 0);
    MD_CHECK(strstr(res.reason, "row containing the target"));
    reset_model();
    MD_CHECK(act("row", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_DONE && named("row")->selected);
    puts("  PASS: AXPress, menu AXPick and row AXSelected act on the exact element");
}

static void test_unconfirmed_never_falls_back(void) {
    MdA11yActResult res;
    reset_model();
    named("button")->press_error = kAXErrorCannotComplete;
    set_front("button");
    MD_CHECK(act("button", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_DONE);
    MD_CHECK(res.unconfirmed && !strcmp(res.method, "AXPress") && hit_tests == 0);
    MD_CHECK(strstr(res.reason, "did not acknowledge"));
    named("button")->press_error = kAXErrorActionUnsupported;
    MD_CHECK(act("button", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_POINT);
    MD_CHECK(res.x == 160 && res.y == 220 && !strcmp(res.method, "coordinate-click"));
    MD_CHECK(strstr(res.reason, "AXPress action unsupported"));
    named("button")->press_error = kAXErrorSuccess;
    puts("  PASS: an unanswered AXPress is reported unconfirmed, a refused one falls back");
}

static void test_verified_point(void) {
    MdA11yActResult res;
    reset_model();
    /* Occluder from another app: refused, and the reason names it. */
    set_front("occluder");
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "hits another element") && strstr(res.reason, "Cover") &&
             strstr(res.reason, "pid 456") && !res.method);
    set_front("plain-text");
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_POINT);
    MD_CHECK(res.x == 170 && res.y == 340 && strstr(res.reason, "hit: the target"));
    set_front("plain-inner");
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_POINT);
    MD_CHECK(strstr(res.reason, "inside the target"));
    set_front("plain");      /* a close, non-container ancestor answers for it */
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_POINT);
    MD_CHECK(strstr(res.reason, "enclosing element"));
    set_front("button-title"); /* a sibling subtree: another element */
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_REFUSED);
    set_front("win");        /* the window is a container, never "part of" */
    MD_CHECK(act("button-title", MD_A11Y_VERB_POINT, &res) == MD_A11Y_ACT_REFUSED);
    set_front(NULL);
    hit_error = kAXErrorCannotComplete;
    MD_CHECK(act("plain-text", MD_A11Y_VERB_POINT, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "no native hit"));
    hit_error = kAXErrorSuccess;
    /* Pointer-only verbs never press, even with AXPress available. */
    set_front("button");
    MD_CHECK(act("button", MD_A11Y_VERB_POINT, &res) == MD_A11Y_ACT_POINT);
    MD_CHECK(pressed_count == 0 && res.reason[0] == '\0');
    /* No bounds: refused before any hit test. */
    int before = hit_tests;
    MD_CHECK(act("menuitem", MD_A11Y_VERB_POINT, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "no on-screen bounds") && hit_tests == before);
    puts("  PASS: coordinate clicks only at points whose native hit is the target or part of it");
}

/* The AX hit test sees through another process's overlay window (the
 * screenshot selection layer did exactly this on the qualification Mac), so
 * the window server must also place the target's own window frontmost. */
static void test_window_overlay(void) {
    MdA11yActResult res;
    reset_model();
    set_front("plain-text");
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_POINT);
    /* The window server's cursor window and a transparent window are not covers. */
    fake_windows[2] = fake_windows[0];
    fake_windows[0] = (FakeWin){ 88, 2147483630, 1, "Window Server", {{160, 330}, {28, 40}} };
    fake_windows[1] = (FakeWin){ 77, 25, 0, "Invisible", {{0, 0}, {2000, 2000}} };
    fake_window_count = 3;
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_POINT);
    /* An opaque overlay from another process is: refused, and named. */
    fake_windows[1] = (FakeWin){ 34015, 24, 1, "Screenshot", {{0, 0}, {1920, 1080}} };
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "window of Screenshot (pid 34015, layer 24)") && !res.method);
    char *id = id_of("plain-text");
    MD_CHECK(!md_a11y_target_at_point(&ctx, id, 170, 340));   /* the legacy hit too */
    /* An overlay elsewhere on screen does not matter. */
    fake_windows[1].frame = (CGRect){{1000, 0}, {100, 100}};
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_POINT);
    MD_CHECK(md_a11y_target_at_point(&ctx, id, 170, 340));
    /* No window of the target there, or no window list: cannot confirm. */
    fake_window_count = 0;
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "cannot confirm") && strstr(res.reason, "no window of pid 123"));
    fake_window_count = -1;
    MD_CHECK(act("plain-text", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "window list unavailable"));
    MD_CHECK(!md_a11y_target_at_point(&ctx, id, 170, 340));
    free(id);
    windows_only_target();
    puts("  PASS: a coordinate click is refused under another process's overlay window");
}

static void test_focus(void) {
    MdA11yActResult res;
    reset_model();
    MD_CHECK(act("field", MD_A11Y_VERB_FOCUS, &res) == MD_A11Y_ACT_DONE);
    MD_CHECK(!strcmp(res.method, "AXFocused") && named("field")->focused);
    MD_CHECK(frontmost_sets == 1 && raises == 1 && named("win")->main_window);
    reset_model();
    named("field")->focus_ignored = true;
    set_front("field");
    MD_CHECK(act("field", MD_A11Y_VERB_FOCUS, &res) == MD_A11Y_ACT_POINT);
    MD_CHECK(strstr(res.reason, "AXFocused did not take focus"));
    named("field")->focus_ignored = false;
    reset_model();
    MD_CHECK(act("cell", MD_A11Y_VERB_FOCUS, &res) == MD_A11Y_ACT_DONE);
    MD_CHECK(!strcmp(res.method, "AXSelected") && named("row")->selected);
    reset_model();
    MD_CHECK(act("win", MD_A11Y_VERB_FOCUS, &res) == MD_A11Y_ACT_DONE);
    MD_CHECK(!strcmp(res.method, "AXRaise") && named("win")->main_window);
    puts("  PASS: focus uses AXFocused after raising, rows select, windows raise");
}

static void test_refusals(void) {
    MdA11yActResult res;
    reset_model();
    set_front("disabled");
    MD_CHECK(act("disabled", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "disabled") && pressed_count == 0);
    MD_CHECK(axui_act(&ctx, "ax123:dead", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "not in the current accessibility tree of pid 123"));
    MD_CHECK(axui_act(&ctx, "n42", MD_A11Y_VERB_CLICK, &res) == MD_A11Y_ACT_REFUSED);
    MD_CHECK(strstr(res.reason, "not a macOS accessibility node id"));
    /* Legacy exact hit test still backs md_a11y_target_at_point. */
    char *id = id_of("button");
    set_front("occluder");
    MD_CHECK(!md_a11y_target_at_point(&ctx, id, 160, 220));
    set_front("button");
    MD_CHECK(md_a11y_target_at_point(&ctx, id, 160, 220));
    free(id);
    puts("  PASS: disabled, stale and foreign ids are refused with a reason");
}

static void test_registry_lookup(void) {
    /* Found by searching the app the id names, then remembered. */
    char *id = id_of("label");
    AXUIElementRef found = axui_copy_element(&state, id);
    MD_CHECK(found && fake(found) == named("label"));
    if (found) CFRelease(found);
    /* Resolve reads one node and its direct children, no desktop walk. */
    char *cell = id_of("cell");
    MdA11yNode *node = axui_resolve(&ctx, cell, 1);
    MD_CHECK(node && !strcmp(node->id, cell) && !strcmp(node->role, "table cell"));
    MD_CHECK(node && node->child_count == 1 && !strcmp(node->children[0]->id, id));
    MD_CHECK(node && node->children[0]->label && !strcmp(node->children[0]->label, "Inbox"));
    MD_CHECK(node && node->w == 180 && node->h == 24);
    md_a11y_node_free(node);
    node = axui_resolve(&ctx, "ax123:dead", 1);
    MD_CHECK(!node);
    /* A full walk records every id it hands out. */
    MdA11yNode *tree = NULL;
    MD_CHECK(axui_get_tree(&ctx, &tree) == 0 && tree);
    md_a11y_node_free(tree);
    pthread_mutex_lock(&state.registry_lock);
    CFStringRef key = CFStringCreateWithCString(NULL, cell, kCFStringEncodingUTF8);
    MD_CHECK(state.registry && CFDictionaryContainsKey(state.registry, key));
    CFRelease(key);
    pthread_mutex_unlock(&state.registry_lock);
    free(cell);
    free(id);
    puts("  PASS: ids resolve from the walk registry or one app's tree");
}

static void test_permission_pane(void) {
    MD_CHECK(!strcmp(md_macos_accessibility_list_name_for(26), "Accessibility"));
    MD_CHECK(!strcmp(md_macos_accessibility_list_name_for(27), "Device Control and Data Access"));
    MD_CHECK(strstr(md_macos_accessibility_pane_for(15), "Privacy & Security > Accessibility"));
    MD_CHECK(strstr(md_macos_accessibility_pane_for(28),
                    "Privacy & Security > Device Control and Data Access"));
    MD_CHECK(md_macos_major_version() > 10);
    puts("  PASS: permission messages name the pane for the running macOS");
}

static int changes_seen;
static pthread_mutex_t change_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t change_cv = PTHREAD_COND_INITIALIZER;
static void on_change(const MdA11yDelta *d, int n, void *u) {
    (void)d; (void)n; (void)u;
    pthread_mutex_lock(&change_mu);
    changes_seen++;
    pthread_cond_broadcast(&change_cv);
    pthread_mutex_unlock(&change_mu);
}

static void test_reconcile(void) {
    observers_created = 0;
    pid_t first[] = { 10, 11, -1 };
    /* -1 is skipped without a log line or an observer attempt. */
    MD_CHECK(axui_reconcile(&ctx, &state, first, 3, 0, NULL) == 3);
    MD_CHECK(state.observer_count == 2 && observers_created == 2);
    pid_t second[] = { 11, 12, 13 };
    observer_refuse = 13;
    MD_CHECK(axui_reconcile(&ctx, &state, second, 3, 0, NULL) == 4); /* 10, -1 left; 12, 13 came */
    MD_CHECK(state.observer_count == 2 && axui_has_record(&state, 11) && axui_has_record(&state, 12));
    MD_CHECK(!axui_has_record(&state, 10) && !axui_has_record(&state, 13));
    MD_CHECK(state.quiet_count == 1 && state.quiet_pids[0] == 13);
    /* A known, unregistered app is retried only for its own launch event. */
    observer_refuse = -100;
    MD_CHECK(axui_reconcile(&ctx, &state, second, 3, 0, NULL) == 0 && !axui_has_record(&state, 13));
    MD_CHECK(axui_reconcile(&ctx, &state, second, 3, 13, NULL) == 0 && axui_has_record(&state, 13));
    pid_t none[] = { 0 };
    MD_CHECK(axui_reconcile(&ctx, &state, none, 0, 0, NULL) == 3 && state.observer_count == 0);
    MD_CHECK(state.quiet_count == 0);
    puts("  PASS: observers follow apps that appear and terminate");
}

static void *loop_thread(void *data) {
    CFRunLoopRef *out = data;
    CFRunLoopSourceContext context = { .perform = fake_source_perform };
    CFRunLoopSourceRef keep = CFRunLoopSourceCreate(NULL, 0, &context);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), keep, kCFRunLoopDefaultMode);
    pthread_mutex_lock(&change_mu);
    *out = (CFRunLoopRef)CFRetain(CFRunLoopGetCurrent());
    pthread_cond_broadcast(&change_cv);
    pthread_mutex_unlock(&change_mu);
    CFRunLoopRun();
    CFRelease(keep);
    return NULL;
}

/* The tracker's KVO callout (main thread in the host) hands the app list
 * to the event thread, which reconciles and dispatches one change hint. */
static void test_tracker_to_event_thread(void) {
    MD_CHECK(pthread_mutex_init(&ctx.change_mu, NULL) == 0 && pthread_cond_init(&ctx.change_cv, NULL) == 0);
    ctx.change_cb = on_change;
    state.ctx = &ctx;
    MDAXAppTracker *tracker = [[MDAXAppTracker alloc] initWithContext:&ctx state:&state];
    NSDictionary *inserted = @{ NSKeyValueChangeKindKey: @(NSKeyValueChangeInsertion),
                                NSKeyValueChangeNewKey: @[] };
    /* Before the event loop runs, a change is remembered, not lost. */
    [tracker observeValueForKeyPath:@"runningApplications" ofObject:nil change:inserted
                            context:kMDAXWorkspaceContext];
    MD_CHECK(state.reconcile_pending == 1);
    state.reconcile_pending = 0;

    CFRunLoopRef loop = NULL;
    pthread_t thread;
    MD_CHECK(pthread_create(&thread, NULL, loop_thread, &loop) == 0);
    pthread_mutex_lock(&change_mu);
    while (!loop) pthread_cond_wait(&change_cv, &change_mu);
    pthread_mutex_unlock(&change_mu);
    state.event_run_loop = loop;
    int before = changes_seen;
    [tracker observeValueForKeyPath:@"runningApplications" ofObject:nil change:inserted
                            context:kMDAXWorkspaceContext];
    pthread_mutex_lock(&change_mu);
    while (changes_seen == before) pthread_cond_wait(&change_cv, &change_mu);
    pthread_mutex_unlock(&change_mu);
    MD_CHECK(state.known_count > 0); /* this test's own app list was reconciled */

    /* After stop, a late callout does nothing. */
    [tracker stop];
    before = changes_seen;
    state.reconcile_pending = 0;
    [tracker observeValueForKeyPath:@"runningApplications" ofObject:nil change:inserted
                            context:kMDAXWorkspaceContext];
    MD_CHECK(state.reconcile_pending == 0);

    CFRunLoopPerformBlock(loop, kCFRunLoopDefaultMode, ^{ CFRunLoopStop(CFRunLoopGetCurrent()); });
    CFRunLoopWakeUp(loop);
    pthread_join(thread, NULL);
    CFRelease(loop);
    state.event_run_loop = NULL;
    MD_CHECK(changes_seen == before);
    pid_t none[] = { 0 };
    axui_reconcile(&ctx, &state, none, 0, 0, NULL);
    puts("  PASS: app launches reach the event thread as one change hint");
}

static void test_walk_budgets(void) {
    CFStringRef app = el("app");
    WalkLimits lim = walk_limits(MD_AX_MAX_DEPTH, MD_AX_MAX_CHILDREN, NULL);
    lim.nodes_left = 2;
    MdA11yNode *root = walk_element(&state, (AXUIElementRef)app, 0, &lim);
    MD_CHECK(root && root->child_count == 1 && root->children[0]->child_count == 0);
    MD_CHECK(lim.truncated && lim.nodes_left == 0);
    MD_CHECK(last_timeout == MD_AX_WALK_TIMEOUT_S);
    md_a11y_node_free(root);

    lim = walk_limits(MD_AX_MAX_DEPTH, MD_AX_MAX_CHILDREN, NULL);
    lim.deadline = walk_now();
    root = walk_element(&state, (AXUIElementRef)app, 0, &lim);
    MD_CHECK(!root && lim.truncated && lim.nodes_left == MD_AX_WALK_MAX_NODES);
    md_a11y_node_free(root);
    CFRelease(app);
}

int main(void) {
    @autoreleasepool {
        state.connected = 1;
        pthread_mutex_init(&state.lock, NULL);
        pthread_mutex_init(&state.walk_lock, NULL);
        pthread_mutex_init(&state.registry_lock, NULL);
        test_plan_policy();
        test_semantic_click();
        test_unconfirmed_never_falls_back();
        test_verified_point();
        test_window_overlay();
        test_focus();
        test_refusals();
        test_registry_lookup();
        test_walk_budgets();
        test_permission_pane();
        test_reconcile();
        test_tracker_to_event_thread();
        free(state.known_pids);
        free(state.quiet_pids);
        free(state.observers);
        return md_test_report();
    }
}
