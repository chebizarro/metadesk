/* AppKit controls for live accessibility-action tests (md-m5um, md-2keg).
 *
 *   ax_controls_fixture TAG [--standalone]
 *
 * One window titled "Metadesk AX fixture TAG" with a button, an editable
 * text field, a source-list NSOutlineView, a menu item and a custom view
 * that only responds to a pointer click. Every effect is printed on stdout
 * ("PRESS 1", "TEXT hello", "SELECT Drafts", "MENU 1", "VIEWCLICK 1"), so a
 * test can tell which control an action reached. Without --standalone it
 * reads commands from stdin ("QUIT") and exits at EOF, so it never outlives
 * its test. */
#import <AppKit/AppKit.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void say(NSString *line) {
    printf("%s\n", line.UTF8String);
    fflush(stdout);
}

/* Pointer-only target: no accessibility action, like a SwiftUI label. */
@interface FxClickView : NSView
@end
@implementation FxClickView {
    int _clicks;
}
- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    [[NSColor systemTealColor] setFill];
    NSRectFill(self.bounds);
}
- (BOOL)isAccessibilityElement { return YES; }
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityStaticTextRole; }
- (NSString *)accessibilityLabel { return @"Fixture clickable"; }
- (void)mouseDown:(NSEvent *)event {
    (void)event;
    say([NSString stringWithFormat:@"VIEWCLICK %d", ++_clicks]);
}
@end

@interface Fx : NSObject <NSOutlineViewDataSource, NSOutlineViewDelegate, NSTextFieldDelegate>
@property NSArray<NSString *> *items;
@property NSOutlineView *outline;
@property int presses, menus;
@end

@implementation Fx
- (void)press:(id)sender { (void)sender; say([NSString stringWithFormat:@"PRESS %d", ++self.presses]); }
- (void)menu:(id)sender { (void)sender; say([NSString stringWithFormat:@"MENU %d", ++self.menus]); }
- (void)controlTextDidChange:(NSNotification *)note {
    NSTextField *field = note.object;
    say([@"TEXT " stringByAppendingString:field.stringValue]);
}
- (NSInteger)outlineView:(NSOutlineView *)view numberOfChildrenOfItem:(id)item {
    (void)view;
    return item ? 0 : (NSInteger)self.items.count;
}
- (id)outlineView:(NSOutlineView *)view child:(NSInteger)index ofItem:(id)item {
    (void)view; (void)item;
    return self.items[(NSUInteger)index];
}
- (BOOL)outlineView:(NSOutlineView *)view isItemExpandable:(id)item {
    (void)view; (void)item;
    return NO;
}
- (NSView *)outlineView:(NSOutlineView *)view viewForTableColumn:(NSTableColumn *)column item:(id)item {
    (void)column;
    NSTableCellView *cell = [view makeViewWithIdentifier:@"cell" owner:self];
    if (!cell) {
        cell = [[NSTableCellView alloc] initWithFrame:NSMakeRect(0, 0, 160, 22)];
        cell.identifier = @"cell";
        NSTextField *text = [NSTextField labelWithString:@""];
        text.frame = NSMakeRect(4, 2, 150, 18);
        [cell addSubview:text];
        cell.textField = text;
    }
    cell.textField.stringValue = item;
    return cell;
}
- (void)outlineViewSelectionDidChange:(NSNotification *)note {
    (void)note;
    NSInteger row = self.outline.selectedRow;
    if (row >= 0) say([@"SELECT " stringByAppendingString:[self.outline itemAtRow:row]]);
}
@end

static void *read_commands(void *unused) {
    (void)unused;
    char line[64];
    while (fgets(line, sizeof(line), stdin)) {
        if (!strcmp(line, "QUIT\n")) break;
    }
    say(@"BYE");
    exit(0);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *tag = argc > 1 ? argv[1] : "manual";
        bool standalone = argc > 2 && !strcmp(argv[2], "--standalone");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        static Fx *fx;
        fx = [Fx new];
        fx.items = @[ @"Inbox", @"Drafts", @"Sent" ];

        NSMenu *bar = [NSMenu new];
        NSMenuItem *app_item = [NSMenuItem new];
        [bar addItem:app_item];
        NSMenu *app_menu = [[NSMenu alloc] initWithTitle:@"Fixture"];
        [app_menu addItemWithTitle:@"Quit fixture" action:@selector(terminate:) keyEquivalent:@"q"];
        app_item.submenu = app_menu;
        NSMenuItem *fixture_item = [[NSMenuItem alloc] initWithTitle:@"Fixture" action:NULL keyEquivalent:@""];
        NSMenu *fixture_menu = [[NSMenu alloc] initWithTitle:@"Fixture"];
        NSMenuItem *entry = [[NSMenuItem alloc] initWithTitle:@"Fixture menu item"
                                                       action:@selector(menu:) keyEquivalent:@""];
        entry.target = fx;
        [fixture_menu addItem:entry];
        fixture_item.submenu = fixture_menu;
        [bar addItem:fixture_item];
        NSApp.mainMenu = bar;

        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(120, 160, 560, 320)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
            backing:NSBackingStoreBuffered defer:NO];
        window.title = [NSString stringWithFormat:@"Metadesk AX fixture %s", tag];
        NSView *content = window.contentView;

        NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(10, 10, 180, 300)];
        NSOutlineView *outline = [[NSOutlineView alloc] initWithFrame:scroll.bounds];
        NSTableColumn *column = [[NSTableColumn alloc] initWithIdentifier:@"name"];
        column.width = 170;
        [outline addTableColumn:column];
        outline.outlineTableColumn = column;
        outline.headerView = nil;
        outline.style = NSTableViewStyleSourceList;
        outline.dataSource = fx;
        outline.delegate = fx;
        outline.accessibilityLabel = @"Fixture sidebar";
        fx.outline = outline;
        scroll.documentView = outline;
        [content addSubview:scroll];

        NSButton *button = [NSButton buttonWithTitle:@"Fixture press" target:fx action:@selector(press:)];
        button.frame = NSMakeRect(210, 250, 160, 32);
        [content addSubview:button];

        NSTextField *field = [NSTextField textFieldWithString:@""];
        field.placeholderString = @"Fixture field";
        field.accessibilityLabel = @"Fixture field";
        field.frame = NSMakeRect(210, 200, 320, 24);
        field.delegate = fx;
        [content addSubview:field];

        FxClickView *clickable = [[FxClickView alloc] initWithFrame:NSMakeRect(210, 120, 160, 50)];
        [content addSubview:clickable];

        /* Every pointer press and key the app receives, wherever it lands,
         * so a test can tell an action that missed from one never sent. */
        [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown | NSEventMaskKeyDown
                                              handler:^NSEvent *(NSEvent *event) {
            if (event.type == NSEventTypeKeyDown)
                say([NSString stringWithFormat:@"EVENT key %@", event.characters]);
            else
                say([NSString stringWithFormat:@"EVENT mousedown %.0f %.0f", NSEvent.mouseLocation.x,
                     NSEvent.mouseLocation.y]);
            return event;
        }];
        [window makeKeyAndOrderFront:nil];
        [outline reloadData];
        [NSApp activateIgnoringOtherApps:YES];
        dispatch_async(dispatch_get_main_queue(), ^{
            say([NSString stringWithFormat:@"READY %d", getpid()]);
            if (getenv("FX_REPORT_FRAME")) {
                NSRect r = [clickable.window convertRectToScreen:[clickable convertRect:clickable.bounds toView:nil]];
                CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
                say([NSString stringWithFormat:@"CLICKABLE %.0f %.0f", NSMidX(r), top - NSMidY(r)]);
            }
            if (!standalone) {
                pthread_t thread;
                if (pthread_create(&thread, NULL, read_commands, NULL)) exit(2);
                pthread_detach(thread);
            }
        });
        [NSApp run];
    }
    return 0;
}
