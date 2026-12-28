/* Opt-in real Mac qualification of accessibility actions (md-m5um, md-t18t,
 * md-2keg). Gated like "AX owned clicks": MD_A11Y_LIVE_TESTS=1 and an
 * Accessibility grant, suite 'live'.
 *
 * The fixture app (tests/ax_controls_fixture.m) is launched after the
 * backend subscribed, so seeing it at all proves launch tracking. Actions
 * go through md_agent_act with the native backend and CGEvent input, only
 * into the fixture's own window; keystrokes are sent only while the
 * fixture is the frontmost app. Like the host, the main thread runs a run
 * loop (NSWorkspace needs it) while the test runs on a worker thread. */
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#include "agent.h"
#include "a11y_query.h"
#include "md_time.h"
#include "md_test.h"
#include <cjson/cJSON.h>
#include <poll.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static const char *fixture_path;
static char tag[64];
static pid_t fixture_pid;
static int fixture_in = -1, fixture_out = -1;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int changes;
static void changed(const MdA11yDelta *d, int n, void *u) {
    (void)d; (void)n; (void)u;
    pthread_mutex_lock(&mu);
    changes++;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
}
/* Event-driven wait for a change hint after `seen`, bounded for failure. */
static bool wait_change(int seen, int64_t ms) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    pthread_mutex_lock(&mu);
    while (changes <= seen) {
        if (pthread_cond_timedwait(&cv, &mu, &until) != 0) break;
    }
    bool ok = changes > seen;
    pthread_mutex_unlock(&mu);
    return ok;
}

static bool fixture_line(char *line, size_t size, int64_t ms) {
    size_t used = 0;
    int64_t deadline = md_now_ms() + ms;
    while (used + 1 < size) {
        int64_t left = deadline - md_now_ms();
        struct pollfd pfd = { .fd = fixture_out, .events = POLLIN };
        if (left <= 0 || poll(&pfd, 1, (int)left) <= 0) return false;
        char ch;
        if (read(fixture_out, &ch, 1) != 1) return false;
        if (ch == '\n') { line[used] = 0; return true; }
        line[used++] = ch;
    }
    return false;
}
/* Read fixture output until a line equals `want`. */
static bool expect_line(const char *want) {
    char line[256];
    while (fixture_line(line, sizeof(line), 8000)) {
        if (!strcmp(line, want)) return true;
    }
    fprintf(stderr, "fixture never printed '%s'\n", want);
    return false;
}

static bool spawn_fixture(void) {
    int in[2], out[2];
    if (pipe(in) || pipe(out)) return false;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, in[1]);
    posix_spawn_file_actions_addclose(&fa, out[0]);
    char *argv[] = { (char *)fixture_path, tag, NULL };
    int rc = posix_spawn(&fixture_pid, fixture_path, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(in[0]);
    close(out[1]);
    fixture_in = in[1];
    fixture_out = out[0];
    return rc == 0;
}

static bool text_contains(AXUIElementRef elem, CFStringRef attr, const char *want) {
    CFTypeRef value = NULL;
    if (AXUIElementCopyAttributeValue(elem, attr, &value) != kAXErrorSuccess || !value) return false;
    char buf[256] = "";
    bool ok = CFGetTypeID(value) == CFStringGetTypeID() &&
              CFStringGetCString(value, buf, sizeof(buf), kCFStringEncodingUTF8) && !strcmp(buf, want);
    CFRelease(value);
    return ok;
}
static AXUIElementRef find_elem(AXUIElementRef elem, const char *role, const char *label, int depth) {
    if (depth > 16) return NULL;
    if (text_contains(elem, kAXRoleAttribute, role) &&
        (text_contains(elem, kAXTitleAttribute, label) || text_contains(elem, kAXDescriptionAttribute, label) ||
         text_contains(elem, kAXValueAttribute, label)))
        return (AXUIElementRef)CFRetain(elem);
    CFArrayRef children = NULL;
    AXUIElementCopyAttributeValue(elem, kAXChildrenAttribute, (CFTypeRef *)&children);
    AXUIElementRef found = NULL;
    if (children) {
        for (CFIndex i = 0; i < CFArrayGetCount(children) && !found; i++)
            found = find_elem((AXUIElementRef)CFArrayGetValueAtIndex(children, i), role, label, depth + 1);
        CFRelease(children);
    }
    return found;
}
static bool element_id(AXUIElementRef elem, char *id, size_t size) {
    pid_t pid = 0;
    if (!elem || AXUIElementGetPid(elem, &pid) != kAXErrorSuccess) return false;
    snprintf(id, size, "ax%ld:%lx", (long)pid, (unsigned long)CFHash(elem));
    return true;
}
static bool id_for(AXUIElementRef app, const char *role, const char *label, char *id, size_t size) {
    AXUIElementRef elem = find_elem(app, role, label, 0);
    bool ok = element_id(elem, id, size);
    if (!ok) fprintf(stderr, "fixture element %s '%s' not found\n", role, label);
    if (elem) CFRelease(elem);
    return ok;
}
static bool row_id_for(AXUIElementRef app, const char *label, char *id, size_t size) {
    AXUIElementRef cur = find_elem(app, "AXStaticText", label, 0);
    for (int hop = 0; cur && hop < 4; hop++) {
        if (text_contains(cur, kAXRoleAttribute, "AXRow")) {
            bool ok = element_id(cur, id, size);
            CFRelease(cur);
            return ok;
        }
        CFTypeRef parent = NULL;
        AXUIElementCopyAttributeValue(cur, kAXParentAttribute, &parent);
        CFRelease(cur);
        cur = (AXUIElementRef)parent;
    }
    if (cur) CFRelease(cur);
    return false;
}

static bool fixture_frontmost(void) {
    __block pid_t front = 0;
    dispatch_sync(dispatch_get_main_queue(), ^{
        front = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
    });
    return front == fixture_pid;
}

/* Another process's opaque window stacked over the fixture's window (the
 * screenshot selection layer, a shield). The AX hit test sees through it,
 * but it takes the pointer and keyboard, so input cannot reach the fixture. */
static bool foreign_overlay(char *owner, size_t size) {
    owner[0] = '\0';
    NSArray *all = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID));
    NSDictionary *mine = nil;
    for (NSDictionary *w in all)
        if ([w[(id)kCGWindowOwnerPID] intValue] == fixture_pid && [w[(id)kCGWindowLayer] intValue] == 0) {
            mine = w;
            break;
        }
    if (!mine) return false;
    CGRect frame;
    CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)mine[(id)kCGWindowBounds], &frame);
    NSArray *above = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenAboveWindow, [mine[(id)kCGWindowNumber] unsignedIntValue]));
    for (NSDictionary *w in above) {
        CGRect r;
        CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)w[(id)kCGWindowBounds], &r);
        NSString *name = w[(id)kCGWindowOwnerName] ?: @"unnamed";
        if ([w[(id)kCGWindowOwnerPID] intValue] == fixture_pid || [w[(id)kCGWindowAlpha] doubleValue] <= 0 ||
            [name isEqualToString:@"Window Server"] || !CGRectContainsRect(r, frame))
            continue;
        snprintf(owner, size, "%s", name.UTF8String);
        return true;
    }
    return false;
}

/* One action: compact JSON result with the expected outcome and method. */
static cJSON *act(MdAgent *agent, const char *action, const char *id, const char *extra,
                  bool want_ok, const char *want_method) {
    char json[1024];
    snprintf(json, sizeof(json), "{\"v\":1,\"action\":\"%s\"%s%s%s,\"payload\":{%s}}", action,
             id ? ",\"target_id\":\"" : "", id ? id : "", id ? "\"" : "", extra ? extra : "");
    bool ok = false;
    int64_t start = md_now_ms();
    char *text = md_agent_act(agent, (const uint8_t *)json, (uint32_t)strlen(json), &ok);
    int64_t elapsed = md_now_ms() - start;
    printf("LIVE %s -> %s (%lld ms, %zu bytes)\n", action, text ? text : "(null)",
           (long long)elapsed, text ? strlen(text) : 0);
    MD_CHECK(text && strlen(text) < 8192);
    MD_CHECK(ok == want_ok);
    MD_CHECK(elapsed < 5000);
    cJSON *doc = text ? cJSON_Parse(text) : NULL;
    free(text);
    const char *method = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc, "method"));
    if (want_method) {
        MD_CHECK(method && !strcmp(method, want_method));
        if (!method || strcmp(method, want_method))
            fprintf(stderr, "expected method %s for %s\n", want_method, action);
    }
    return doc;
}

/* Simulate a successful event post whose keystrokes never arrive without
 * sending any keyboard input outside this test's fixture. */
static int dropped_text(MdInputCtx *ctx, const char *text) {
    (*(int *)ctx->backend_data)++;
    (void)text;
    return 0;
}

static int dropped_key(MdInputCtx *ctx, uint32_t key, int pressed) {
    (*(int *)ctx->backend_data)++;
    (void)key; (void)pressed;
    return 0;
}

static int observed_text(MdInputCtx *ctx, const char *text) {
    AXUIElementRef field = *(AXUIElementRef *)ctx->backend_data;
    CFStringRef value = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
    AXError rc = AXUIElementSetAttributeValue(field, kAXValueAttribute, value);
    CFRelease(value);
    return rc == kAXErrorSuccess ? 0 : -1;
}

static void check_unconfirmed(cJSON *doc) {
    const char *outcome = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc, "outcome"));
    MD_CHECK(outcome && !strcmp(outcome, "unconfirmed"));
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(doc, "confirmed")));
    MD_CHECK(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(doc, "reason")));
}

static int test_status;
static void *run_test(void *unused) {
    (void)unused;
    MdA11yCtx *a11y = md_a11y_create();
    MD_CHECK(a11y && md_a11y_is_connected(a11y));
    if (!a11y) return NULL;
    MD_CHECK(md_a11y_subscribe_changes(a11y, changed, NULL) == 0);
    MdInputConfig input_cfg = { .screen_width = 4096, .screen_height = 4096 };
    MdInput *input = md_input_create(&input_cfg);
    MD_CHECK(md_input_is_ready(input));
    MdAgentConfig cfg = { .a11y = a11y, .input = input, .tree_format = MD_TREE_FORMAT_JSON, .settle_ms = 100 };
    MdAgent *agent = md_agent_create(&cfg);
    char line[256];

    /* md-2keg: launched after subscribing; announced by a change hint. */
    pthread_mutex_lock(&mu);
    int seen = changes;
    pthread_mutex_unlock(&mu);
    MD_CHECK(spawn_fixture());
    char ready[32];
    MD_CHECK(fixture_line(line, sizeof(line), 10000));
    snprintf(ready, sizeof(ready), "READY %d", fixture_pid);
    MD_CHECK(!strcmp(line, ready));
    MD_CHECK(wait_change(seen, 10000));
    int64_t walk_start = md_now_ms();
    MdA11yNode *tree = md_a11y_walk(a11y);
    char title[128];
    snprintf(title, sizeof(title), "Metadesk AX fixture %s", tag);
    const MdA11yNode *found[1];
    MD_CHECK(tree && md_a11y_find(tree, "window", title, NULL, found, 1) == 1);
    printf("LIVE launched-after-start fixture visible in a walk (%lld ms)\n",
           (long long)(md_now_ms() - walk_start));
    md_a11y_node_free(tree);

    AXUIElementRef app = AXUIElementCreateApplication(fixture_pid);
    char button[64], field[64], drafts[64], sent_row[64], menu[64], clickable[64];
    MD_CHECK(id_for(app, "AXButton", "Fixture press", button, sizeof(button)));
    MD_CHECK(id_for(app, "AXTextField", "Fixture field", field, sizeof(field)));
    MD_CHECK(id_for(app, "AXStaticText", "Drafts", drafts, sizeof(drafts)));
    MD_CHECK(row_id_for(app, "Sent", sent_row, sizeof(sent_row)));
    MD_CHECK(id_for(app, "AXMenuItem", "Fixture menu item", menu, sizeof(menu)));
    MD_CHECK(id_for(app, "AXStaticText", "Fixture clickable", clickable, sizeof(clickable)));
    CFRelease(app);

    cJSON *doc = act(agent, "click", button, NULL, true, "AXPress");
    MD_CHECK(expect_line("PRESS 1"));
    cJSON *target = cJSON_GetObjectItemCaseSensitive(doc, "target");
    MD_CHECK(target && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(target, "id")), button));
    cJSON_Delete(doc);

    cJSON_Delete(act(agent, "click", drafts, NULL, true, "AXSelected"));
    MD_CHECK(expect_line("SELECT Drafts"));
    cJSON_Delete(act(agent, "focus", sent_row, NULL, true, "AXSelected"));
    MD_CHECK(expect_line("SELECT Sent"));
    cJSON_Delete(act(agent, "click", menu, NULL, true, NULL));
    MD_CHECK(expect_line("MENU 1"));
    char overlay[96];
    if (foreign_overlay(overlay, sizeof(overlay))) {
        /* The click would reach the overlay: refusing it is the result. */
        printf("LIVE %s covers the fixture: pointer and keyboard delivery are not checked\n", overlay);
        doc = act(agent, "click", clickable, NULL, false, NULL);
        const char *why = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc, "reason"));
        MD_CHECK(why && strstr(why, "under a window of") && strstr(why, overlay));
        cJSON_Delete(doc);
    } else {
        cJSON_Delete(act(agent, "click", clickable, NULL, true, "coordinate-click"));
        MD_CHECK(expect_line("VIEWCLICK 1"));
    }

    doc = act(agent, "focus", field, NULL, true, "AXFocused");
    cJSON_Delete(doc);
    static const MdInputBackend drop_backend = { .type_text = dropped_text, .key_event = dropped_key };
    int dropped = 0;
    MdInput drop_input = { .vtable = &drop_backend, .ready = true, .backend_data = &dropped };
    MdAgentConfig drop_cfg = cfg;
    drop_cfg.input = &drop_input;
    MdAgent *drop_agent = md_agent_create(&drop_cfg);
    doc = act(drop_agent, "type", button, "\"text\":\"blocked\"", false, NULL);
    const char *refusal = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc, "reason"));
    MD_CHECK(refusal && strstr(refusal, "keyboard focus") && dropped == 0);
    cJSON_Delete(doc);
    doc = act(drop_agent, "type", field, "\"text\":\"blocked\"", false, "type-text");
    check_unconfirmed(doc);
    const char *reason = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc, "reason"));
    MD_CHECK(reason && strstr(reason, "AXValue did not reflect"));
    cJSON_Delete(doc);
    MD_CHECK(dropped == 1);
    doc = act(drop_agent, "set_value", field, "\"text\":\"blocked\"", false, "select-all-and-type");
    check_unconfirmed(doc);
    reason = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc, "reason"));
    MD_CHECK(reason && strstr(reason, "AXValue did not reflect"));
    cJSON_Delete(doc);
    MD_CHECK(dropped > 1);
    doc = act(drop_agent, "key_combo", NULL, "\"keys\":[\"meta\",\"a\"]", false, "key-events");
    check_unconfirmed(doc);
    cJSON_Delete(doc);
    md_agent_destroy(drop_agent);

    /* Exercise positive readback while the overlay prevents real keystrokes.
     * The synthetic input backend edits only the owned fixture AX field. */
    if (overlay[0]) {
        AXUIElementRef fixture_app = AXUIElementCreateApplication(fixture_pid);
        AXUIElementRef fixture_field = find_elem(fixture_app, "AXTextField", "Fixture field", 0);
        MD_CHECK(fixture_field != NULL);
        if (fixture_field) {
            static const MdInputBackend observed_backend = {
                .type_text = observed_text,
            };
            MdInput observed_input = { .vtable = &observed_backend, .ready = true,
                                      .backend_data = &fixture_field };
            MdAgentConfig observed_cfg = cfg;
            observed_cfg.input = &observed_input;
            MdAgent *observed_agent = md_agent_create(&observed_cfg);
            cJSON_Delete(act(observed_agent, "type", field, "\"text\":\"observed\"", true, "type-text"));
            md_agent_destroy(observed_agent);
            CFRelease(fixture_field);
        }
        CFRelease(fixture_app);
    }

    if (!overlay[0] && fixture_frontmost() && !foreign_overlay(overlay, sizeof(overlay))) {
        cJSON_Delete(act(agent, "type", field, "\"text\":\"hello\"", true, "type-text"));
        MD_CHECK(expect_line("TEXT hello"));
        cJSON_Delete(act(agent, "set_value", field, "\"text\":\"world\"", true, "select-all-and-type"));
        MD_CHECK(expect_line("TEXT world"));
        doc = act(agent, "key_combo", NULL, "\"keys\":[\"meta\",\"a\"]", false, "key-events");
        check_unconfirmed(doc);
        cJSON *focused = cJSON_GetObjectItemCaseSensitive(doc, "focused");
        MD_CHECK(focused && cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(focused, "id")));
        cJSON_Delete(doc);
        cJSON_Delete(act(agent, "type", field, "\"text\":\"next\"", true, "type-text"));
        MD_CHECK(expect_line("TEXT next"));
        cJSON_Delete(act(agent, "set_value", field, "\"text\":\"\"", true, "select-all-and-type"));
        MD_CHECK(expect_line("TEXT "));
    } else {
        printf("LIVE real keyboard delivery skipped: fixture is not unobstructed and frontmost\n");
    }

    /* A stale id is refused with a reason, without acting. */
    doc = act(agent, "click", "ax1:deadbeef", NULL, false, NULL);
    MD_CHECK(strstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc, "reason")), "not in the current"));
    cJSON_Delete(doc);

    /* md-2keg: termination is followed too. */
    pthread_mutex_lock(&mu);
    seen = changes;
    pthread_mutex_unlock(&mu);
    MD_CHECK(write(fixture_in, "QUIT\n", 5) == 5);
    MD_CHECK(expect_line("BYE"));
    int status = 0;
    MD_CHECK(waitpid(fixture_pid, &status, 0) == fixture_pid);
    fixture_pid = 0;
    MD_CHECK(wait_change(seen, 10000));

    md_agent_destroy(agent);
    md_input_destroy(input);
    md_a11y_unsubscribe_changes(a11y);
    md_a11y_destroy(a11y);
    test_status = md_test_report();
    return NULL;
}

static void *test_thread(void *unused) {
    run_test(unused);
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{ CFRunLoopStop(CFRunLoopGetCurrent()); });
    CFRunLoopWakeUp(CFRunLoopGetMain());
    return NULL;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *live = getenv("MD_A11Y_LIVE_TESTS");
        if (!live || strcmp(live, "1")) return 77;
        if (argc < 2 || !AXIsProcessTrusted()) return 1;
        fixture_path = argv[1];
        snprintf(tag, sizeof(tag), "live-%d", getpid());
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u << 20);
        if (pthread_create(&thread, &attr, test_thread, NULL)) return 1;
        CFRunLoopRun();
        pthread_join(thread, NULL);
        if (fixture_pid > 0) {
            kill(fixture_pid, SIGTERM);
            waitpid(fixture_pid, NULL, 0);
        }
        return test_status;
    }
}
