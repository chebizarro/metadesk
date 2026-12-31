#include "local_computer.h"
#include "macos_permissions.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* A nonactivating, opaque indicator above normal and fullscreen app windows.
 * The event tap never waits on a desktop API or on native injection. */
@interface MdLocalIndicator : NSPanel
@property(nonatomic, strong) NSTextField *label;
@property(nonatomic) uint64_t ticket;
@end
@implementation MdLocalIndicator
@end

struct LocalComputerPlatform {
    LocalComputer *policy;
    void *indicator;
    void *session_observer, *sleep_observer;
    CFMachPortRef tap;
    CFRunLoopSourceRef source;
    CGWindowID window_number;
    CGKeyCode reserved_key;
    bool reserved_down, shortcut_clean;
    uint64_t approval;
    const char *output;
    const LocalComputerApps *apps;
};

static const CGEventFlags chord = kCGEventFlagMaskControl | kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand;
static const CGEventFlags modifiers = kCGEventFlagMaskControl | kCGEventFlagMaskAlternate |
    kCGEventFlagMaskCommand | kCGEventFlagMaskShift;

static CGEventRef monitor(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *data)
{
    (void)proxy;
    LocalComputerPlatform *p = data;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        local_computer_stop(p->policy);
        return event;
    }
    if (!p->policy) return event;
    int64_t source = CGEventGetIntegerValueField(event, kCGEventSourceUnixProcessID);
    if (source == getpid()) return event; /* our own CGEvent injection, including cleanup */
    CGEventFlags flags = CGEventGetFlags(event) & modifiers;
    if (source == 0) {
        if (type == kCGEventFlagsChanged && p->reserved_key && !(flags & ~chord)) {
            if (!p->reserved_down && !flags) {
                CGKeyCode key = p->reserved_key;
                p->reserved_key = 0;
                if (key == kVK_ANSI_K && p->shortcut_clean) local_computer_resume(p->policy);
                if (key == kVK_ANSI_L) local_computer_approve(p->policy, p->approval);
            }
            return event;
        }
        if (type == kCGEventKeyDown || type == kCGEventKeyUp) {
            CGKeyCode key = (CGKeyCode)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
            if (type == kCGEventKeyUp && p->reserved_down && key == p->reserved_key) {
                p->reserved_down = false;
                if (!flags) {
                    p->reserved_key = 0;
                    if (key == kVK_ANSI_K && p->shortcut_clean) local_computer_resume(p->policy);
                    if (key == kVK_ANSI_L) local_computer_approve(p->policy, p->approval);
                }
                return NULL;
            }
            if (type == kCGEventKeyDown && flags == chord &&
                (key == kVK_ANSI_J || key == kVK_ANSI_K || key == kVK_ANSI_L)) {
                if (CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat)) return NULL;
                p->reserved_key = key;
                p->reserved_down = true;
                p->shortcut_clean = true;
                p->approval = ((__bridge MdLocalIndicator *)p->indicator).ticket;
                if (key == kVK_ANSI_J) local_computer_stop(p->policy);
                else if (key == kVK_ANSI_K) local_computer_activity(p->policy);
                return NULL;
            }
        }
        /* The confirmation request is already fenced against injection.
         * Let the user compose the shortcut, but submit only after key-up
         * and all modifiers are released. Other activity cancels it. */
        if (type == kCGEventFlagsChanged && !(flags & ~chord) &&
            local_computer_state(p->policy) == LOCAL_CONFIRMING) return event;
    }
    if (!p->reserved_down) p->reserved_key = 0;
    p->approval = 0;
    p->shortcut_clean = false;
    local_computer_activity(p->policy);
    return event;
}

static bool ready(void *data)
{
    LocalComputerPlatform *p = data;
    if (!p->window_number || !p->tap || !CFMachPortIsValid(p->tap) || !CGEventTapIsEnabled(p->tap) ||
        !AXIsProcessTrusted() || !CGPreflightPostEventAccess() || !CGPreflightListenEventAccess() ||
        !CGPreflightScreenCaptureAccess() || IsSecureEventInputEnabled()) return false;
    @autoreleasepool {
        NSArray<NSDictionary *> *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly, kCGNullWindowID));
        for (NSDictionary *info in windows) {
            if ([info[(__bridge NSString *)kCGWindowNumber] unsignedIntValue] == p->window_number)
                return [info[(__bridge NSString *)kCGWindowIsOnscreen] boolValue];
        }
        return false;
    }
}

static bool consent(void *data)
{
    LocalComputerPlatform *p = data;
    @autoreleasepool {
        NSMutableArray<NSString *> *apps = [NSMutableArray array];
        for (size_t i = 0; i < p->apps->count; i++) [apps addObject:@(p->apps->apps[i])];
        NSString *message = [NSString stringWithFormat:
            @"Share %@ with the program that launched this host? It can read screenshots. "
            "Input is restricted to: %@. To enable it, first use Control–Option–Command–K. "
            "Control–Option–Command–J stops input for this run.",
            p->output && *p->output ? @(p->output) : @"the primary display",
            apps.count ? [apps componentsJoinedByString:@", "] : @"no apps (capture only)"];
        CFOptionFlags response = 0;
        return CFUserNotificationDisplayAlert(60, kCFUserNotificationCautionAlertLevel, NULL, NULL, NULL,
            CFSTR("Allow Metadesk local computer use?"), (__bridge CFStringRef)message,
            CFSTR("Deny"), CFSTR("Allow"), NULL, &response) == 0 && response == kCFUserNotificationAlternateResponse;
    }
}

static pid_t window_owner(CGPoint point)
{
    /* AX alone can see through non-AX overlays. Require the frontmost
     * on-screen window covering the point to corroborate its owner. */
    NSArray<NSDictionary *> *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    for (NSDictionary *info in windows) {
        if ([info[(__bridge NSString *)kCGWindowAlpha] doubleValue] <= 0) continue;
        CGRect rect;
        if (CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)info[(__bridge NSString *)kCGWindowBounds],
                                                   &rect) && CGRectContainsPoint(rect, point))
            return [info[(__bridge NSString *)kCGWindowOwnerPID] intValue];
    }
    return 0;
}

static bool inspect(void *data, bool pointer, double x, double y, LocalComputerApp *target)
{
    (void)data;
    @autoreleasepool {
        if (pointer && isnan(x) && isnan(y)) {
            CGEventRef current = CGEventCreate(NULL);
            if (!current) return false;
            CGPoint point = CGEventGetLocation(current);
            CFRelease(current);
            x = point.x;
            y = point.y;
        }
        AXUIElementRef system = AXUIElementCreateSystemWide();
        if (!system) return false;
        AXUIElementSetMessagingTimeout(system, 0.15f);
        AXUIElementRef element = NULL;
        AXError rc;
        if (pointer) {
            rc = AXUIElementCopyElementAtPosition(system, (float)x, (float)y, &element);
        } else {
            CFTypeRef value = NULL;
            rc = AXUIElementCopyAttributeValue(system, kAXFocusedUIElementAttribute, &value);
            if (value && CFGetTypeID(value) == AXUIElementGetTypeID()) element = (AXUIElementRef)value;
            else if (value) CFRelease(value);
        }
        CFRelease(system);
        if (rc != kAXErrorSuccess || !element) { if (element) CFRelease(element); return false; }
        pid_t pid = 0;
        rc = AXUIElementGetPid(element, &pid);
        CFRelease(element);
        if (rc != kAXErrorSuccess || pid <= 0 || pid == getpid()) return false;
        if (pointer ? window_owner(CGPointMake(x, y)) != pid :
            NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier != pid) return false;
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        const char *id = app.bundleIdentifier.UTF8String;
        if (!app || app.terminated || !local_computer_app_id_valid(id)) return false;
        target->pid = pid;
        snprintf(target->app, sizeof(target->app), "%s", id);
        return true;
    }
}

static void display(void *data, LocalComputerState state, const char *target, const char *summary, uint64_t ticket)
{
    LocalComputerPlatform *p = data;
    @autoreleasepool {
        MdLocalIndicator *indicator = (__bridge MdLocalIndicator *)p->indicator;
        NSString *title = @"Metadesk: Agent is driving";
        if (state == LOCAL_CONFIRMING)
            title = [NSString stringWithFormat:@"Metadesk: ⌃⌥⌘L to allow once\nApp: %s\n%s", target, summary];
        if (state == LOCAL_PAUSED) title = @"Metadesk: Agent paused — ⌃⌥⌘K to resume";
        if (state == LOCAL_STOPPED) title = @"Metadesk: Agent input stopped — restart to re-enable";
        dispatch_async(dispatch_get_main_queue(), ^{
            indicator.ticket = 0;
            NSTextField *label = indicator.label;
            label.stringValue = [title stringByAppendingString:@"\n⌃⌥⌘J stops agent input"];
            NSRect frame = indicator.frame;
            CGFloat width = NSWidth(frame) - 24;
            CGFloat height = ceil([label.cell cellSizeForBounds:NSMakeRect(0, 0, width, CGFLOAT_MAX)].height);
            NSRect visible = indicator.screen.visibleFrame;
            CGFloat top = MIN(NSMaxY(frame), NSMaxY(visible));
            bool fits = height + 16 <= top - NSMinY(visible);
            if (!fits) {
                label.stringValue = @"Metadesk: Approval hidden — input not approved\n⌃⌥⌘J stops agent input";
                height = 74;
            }
            frame.origin.y = top - height - 16;
            frame.size.height = height + 16;
            [indicator setFrame:frame display:YES];
            label.frame = NSMakeRect(12, 8, width, height);
            if (fits) indicator.ticket = ticket;
        });
    }
}

/* Quartz may silently strip events from the requested mask. Do not arm
 * unless the installed tap actually covers keys, pointer, and scrolling. */
static bool tap_has_mask(CGEventMask expected)
{
    CGEventTapInformation taps[128];
    uint32_t count = 0;
    if (CGGetEventTapList((uint32_t)(sizeof(taps) / sizeof(taps[0])), taps, &count) != kCGErrorSuccess)
        return false;
    for (uint32_t i = 0; i < count && i < sizeof(taps) / sizeof(taps[0]); i++) {
        if (taps[i].tappingProcess == getpid() && taps[i].tapPoint == kCGSessionEventTap &&
            taps[i].enabled && (taps[i].eventsOfInterest & expected) == expected) return true;
    }
    return false;
}

LocalComputerPlatform *local_computer_platform_open(const LocalComputerApps *apps, const char *output)
{
    if (!AXIsProcessTrusted() || !CGPreflightPostEventAccess())
        fprintf(stderr, "host[local]: enable Accessibility for metadesk-host or its launcher (%s), then restart\n",
                md_macos_accessibility_pane());
    if (!CGPreflightScreenCaptureAccess())
        fprintf(stderr, "host[local]: enable Screen Recording (Screen & System Audio Recording) in System Settings, then restart\n");
    if (!CGPreflightListenEventAccess())
        fprintf(stderr, "host[local]: enable Input Monitoring for the global stop/takeover controls, then restart\n");
    if (!AXIsProcessTrusted() || !CGPreflightPostEventAccess() || !CGPreflightScreenCaptureAccess() ||
        !CGPreflightListenEventAccess() || IsSecureEventInputEnabled()) {
        if (IsSecureEventInputEnabled()) fprintf(stderr, "host[local]: Secure Keyboard Entry is active; input cannot be monitored\n");
        return NULL;
    }
    LocalComputerPlatform *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->apps = apps;
    p->output = output;
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSScreen *screen = NSScreen.mainScreen;
        if (!screen) goto fail;
        NSRect area = screen.visibleFrame;
        CGFloat width = MIN(640, NSWidth(area) - 24);
        if (width < 320 || NSHeight(area) < 120) goto fail;
        MdLocalIndicator *indicator = [[MdLocalIndicator alloc]
            initWithContentRect:NSMakeRect(NSMaxX(area) - width - 12, NSMaxY(area) - 102, width, 90)
            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
            backing:NSBackingStoreBuffered defer:NO];
        if (!indicator) goto fail;
        p->indicator = (__bridge_retained void *)indicator;
        indicator.canHide = NO;
        indicator.hidesOnDeactivate = NO;
        indicator.level = NSScreenSaverWindowLevel - 1;
        indicator.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
            NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorStationary;
        indicator.backgroundColor = NSColor.windowBackgroundColor;
        indicator.opaque = YES;
        indicator.hasShadow = YES;
        indicator.label = [NSTextField wrappingLabelWithString:@"Metadesk: waiting for local consent"];
        indicator.label.font = [NSFont boldSystemFontOfSize:15];
        indicator.label.maximumNumberOfLines = 0;
        indicator.label.lineBreakMode = NSLineBreakByCharWrapping;
        indicator.label.frame = NSMakeRect(12, 8, width - 24, 74);
        [indicator.contentView addSubview:indicator.label];
        [indicator orderFrontRegardless];
        if (!indicator.visible || indicator.windowNumber <= 0) goto fail;
        p->window_number = (CGWindowID)indicator.windowNumber;
        CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) |
            CGEventMaskBit(kCGEventFlagsChanged) | CGEventMaskBit(kCGEventScrollWheel) |
            CGEventMaskBit(kCGEventMouseMoved) | CGEventMaskBit(kCGEventLeftMouseDragged) |
            CGEventMaskBit(kCGEventRightMouseDragged) | CGEventMaskBit(kCGEventOtherMouseDragged) |
            CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventRightMouseDown) |
            CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp) |
            CGEventMaskBit(kCGEventRightMouseUp) | CGEventMaskBit(kCGEventOtherMouseUp);
        /* AppKit gesture event numbers share the tap mask namespace. Some
         * systems strip them; only the core input mask is required to arm. */
        CGEventMask gestures = NSEventMaskGesture | NSEventMaskMagnify | NSEventMaskRotate |
            NSEventMaskSwipe | NSEventMaskBeginGesture | NSEventMaskEndGesture | NSEventMaskSmartMagnify;
        p->tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                                  mask | gestures, monitor, p);
        if (!p->tap) p->tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap,
                                             kCGEventTapOptionDefault, mask, monitor, p);
        if (!p->tap) goto fail;
        p->source = CFMachPortCreateRunLoopSource(NULL, p->tap, 0);
        if (!p->source) goto fail;
        CFRunLoopAddSource(CFRunLoopGetMain(), p->source, kCFRunLoopCommonModes);
        CGEventTapEnable(p->tap, true);
        if (!tap_has_mask(mask)) goto fail;
        const LocalComputerCallbacks callbacks = {consent, ready, inspect, display};
        p->policy = local_computer_create(apps, &callbacks, p);
        if (!p->policy) goto fail;
        NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
        p->session_observer = (__bridge_retained void *)[workspace
            addObserverForName:NSWorkspaceSessionDidResignActiveNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) { (void)note; local_computer_stop(p->policy); }];
        p->sleep_observer = (__bridge_retained void *)[workspace
            addObserverForName:NSWorkspaceWillSleepNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) { (void)note; local_computer_stop(p->policy); }];
        return p;
    }
fail:
    fprintf(stderr, "host[local]: local consent, visible indicator or global input monitor unavailable; refusing desktop access\n");
    local_computer_platform_close(p);
    return NULL;
}

LocalComputer *local_computer_platform_policy(LocalComputerPlatform *p) { return p ? p->policy : NULL; }

typedef struct { int (*run)(void *); void *data; int result; } LocalRun;
static void *run_transport(void *data)
{
    LocalRun *run = data;
    @autoreleasepool { run->result = run->run(run->data); }
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp stop:nil];
        [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint
            modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0] atStart:YES];
    });
    return NULL;
}

int local_computer_platform_run(LocalComputerPlatform *p, int (*run)(void *), void *data)
{
    if (!p || !ready(p)) return -1;
    LocalRun work = {run, data, -1};
    pthread_t worker;
    if (pthread_create(&worker, NULL, run_transport, &work)) return -1;
    @autoreleasepool { [NSApp run]; }
    pthread_join(worker, NULL);
    return work.result;
}

void local_computer_platform_close(LocalComputerPlatform *p)
{
    if (!p) return;
    @autoreleasepool {
        if (p->session_observer) [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:CFBridgingRelease(p->session_observer)];
        if (p->sleep_observer) [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:CFBridgingRelease(p->sleep_observer)];
        if (p->tap) CFMachPortInvalidate(p->tap);
        if (p->source) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), p->source, kCFRunLoopCommonModes);
            CFRelease(p->source);
        }
        if (p->tap) CFRelease(p->tap);
        local_computer_destroy(p->policy);
        if (p->indicator) [CFBridgingRelease(p->indicator) orderOut:nil];
        free(p);
    }
}
