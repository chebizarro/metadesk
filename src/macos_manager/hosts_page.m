#import "hosts_page.h"
#import "hosts_launch.h"
#import "host_qr.h"
#import "ui.h"
#import "identity_model.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <stdatomic.h>
#include "host_presence.h"
#include "fips_embed.h"
#include "md_time.h"
#include "relay_check.h"

static NSTextField *Field(NSString *placeholder, NSString *value) {
    NSTextField *field = MDKeyField(placeholder, placeholder);
    field.stringValue = value ?: @"";
    return field;
}

/* Checkbox list for choosing tag memberships or hosts to import. Nothing is
 * chosen for the user except existing tag memberships. */
@interface MDHostChoices : NSObject
- (instancetype)initWithRows:(NSArray<NSDictionary *> *)rows importing:(BOOL)importing selected:(NSSet<NSString *> *)selected;
@property(nonatomic, readonly) NSView *view;
@property(nonatomic, copy) dispatch_block_t changed;
- (NSSet<NSString *> *)keys;
@end
@implementation MDHostChoices {
    NSArray<NSDictionary *> *_rows;
    NSMutableArray<NSButton *> *_boxes;
    BOOL _importing;
}
- (instancetype)initWithRows:(NSArray<NSDictionary *> *)rows importing:(BOOL)importing selected:(NSSet<NSString *> *)selected {
    if (!(self = [super init])) return nil;
    _rows = rows; _importing = importing; _boxes = [NSMutableArray array];
    NSStackView *list = [NSStackView stackViewWithViews:@[]];
    list.orientation = NSUserInterfaceLayoutOrientationVertical; list.alignment = NSLayoutAttributeLeading;
    list.spacing = importing ? 12 : 6; list.edgeInsets = NSEdgeInsetsMake(8, 10, 8, 10);
    list.translatesAutoresizingMaskIntoConstraints = NO;
    for (NSDictionary *row in rows) {
        NSString *key = row[importing ? @"key" : @"id"];
        NSString *title = importing ? ([row[@"label"] length] ? row[@"label"] : @"Unnamed host") : row[@"label"];
        NSButton *box = [NSButton checkboxWithTitle:MDHostBoundText(title, 128) target:self action:@selector(toggle:)];
        box.state = [selected containsObject:key] ? NSControlStateValueOn : NSControlStateValueOff;
        [_boxes addObject:box];
        if (!importing) { [list addArrangedSubview:box]; continue; }
        NSTextField *npub = MDValue(row[@"npub"]);
        npub.font = [NSFont monospacedSystemFontOfSize:NSFont.smallSystemFontSize weight:NSFontWeightRegular];
        NSMutableArray *details = [NSMutableArray arrayWithArray:@[@[@"Fingerprint", MDKeyValue(row[@"fingerprint"])],
            @[@"Public key", npub], @[@"Requests", row[@"caps"] ?: @""]]];
        if ([row[@"alias"] length]) [details insertObject:@[@"NIP-05", [row[@"alias"] stringByAppendingString:@" (not verified)"]] atIndex:0];
        NSGridView *grid = MDDetails(details);
        for (NSInteger r = 0; r < grid.numberOfRows; ++r) {
            NSTextField *label = (NSTextField *)[grid cellAtColumnIndex:0 rowIndex:r].contentView;
            if ([label isKindOfClass:NSTextField.class]) { label.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize]; label.textColor = NSColor.secondaryLabelColor; }
            NSTextField *value = (NSTextField *)[grid cellAtColumnIndex:1 rowIndex:r].contentView;
            if ([value isKindOfClass:NSTextField.class]) value.font = [value.font fontWithSize:NSFont.smallSystemFontSize];
        }
        NSView *entry = [NSView new];
        for (NSView *v in @[box, grid]) { v.translatesAutoresizingMaskIntoConstraints = NO; [entry addSubview:v]; }
        [NSLayoutConstraint activateConstraints:@[
            [box.topAnchor constraintEqualToAnchor:entry.topAnchor], [box.leadingAnchor constraintEqualToAnchor:entry.leadingAnchor],
            [grid.topAnchor constraintEqualToAnchor:box.bottomAnchor constant:4], [grid.bottomAnchor constraintEqualToAnchor:entry.bottomAnchor],
            [grid.leadingAnchor constraintEqualToAnchor:entry.leadingAnchor constant:20], [grid.trailingAnchor constraintEqualToAnchor:entry.trailingAnchor]]];
        [list addArrangedSubview:entry];
        [entry.widthAnchor constraintEqualToAnchor:list.widthAnchor constant:-20].active = YES;
    }
    NSScrollView *scroll = [NSScrollView new];
    scroll.hasVerticalScroller = YES; scroll.autohidesScrollers = YES; scroll.borderType = NSBezelBorder;
    NSView *document = [NSView new];
    document.translatesAutoresizingMaskIntoConstraints = NO;
    [document addSubview:list];
    scroll.documentView = document;
    [NSLayoutConstraint activateConstraints:@[
        [list.topAnchor constraintEqualToAnchor:document.topAnchor], [list.bottomAnchor constraintEqualToAnchor:document.bottomAnchor],
        [list.leadingAnchor constraintEqualToAnchor:document.leadingAnchor], [list.trailingAnchor constraintEqualToAnchor:document.trailingAnchor],
        [document.topAnchor constraintEqualToAnchor:scroll.contentView.topAnchor],
        [document.widthAnchor constraintEqualToAnchor:scroll.contentView.widthAnchor]]];
    NSLayoutConstraint *fit = [scroll.heightAnchor constraintEqualToAnchor:document.heightAnchor constant:2];
    fit.priority = NSLayoutPriorityDefaultLow; fit.active = YES;
    [scroll.heightAnchor constraintLessThanOrEqualToConstant:importing ? 260 : 150].active = YES;
    [scroll.heightAnchor constraintGreaterThanOrEqualToConstant:40].active = YES;
    if (!importing) { _view = scroll; return self; }
    NSButton *all = MDButton(@"Select All", self, @selector(selectAll:));
    NSButton *none = MDButton(@"Select None", self, @selector(selectNone:));
    NSStackView *buttons = MDRow(@[all, none]);
    _view = MDColumn(@[scroll, buttons], MDItemSpacing);
    return self;
}
- (void)toggle:(id)sender { (void)sender; if (self.changed) self.changed(); }
- (void)selectAll:(id)sender { for (NSButton *b in _boxes) b.state = NSControlStateValueOn; [self toggle:sender]; }
- (void)selectNone:(id)sender { for (NSButton *b in _boxes) b.state = NSControlStateValueOff; [self toggle:sender]; }
- (NSSet<NSString *> *)keys {
    NSMutableSet *keys = [NSMutableSet set];
    for (NSUInteger i = 0; i < _boxes.count; ++i) if (_boxes[i].state == NSControlStateValueOn) {
        NSString *key = _rows[i][_importing ? @"key" : @"id"];
        if (key) [keys addObject:key];
    }
    return keys;
}
@end

@interface MDHostTable : MDTable
@end
@implementation MDHostTable
/* Return opens the selected host's review, like a double-click. */
- (void)keyDown:(NSEvent *)event {
    if ([event.charactersIgnoringModifiers isEqual:@"\r"] && self.selectedRow >= 0 && self.doubleAction) {
        [NSApp sendAction:self.doubleAction to:self.target from:self];
        return;
    }
    [super keyDown:event];
}
@end

@interface MDHostsPage () <NSTextFieldDelegate, NSTableViewDataSource, NSTableViewDelegate, NSMenuDelegate> {
    dispatch_queue_t _queue;
    MDHostsWorker *_worker;
    MDHostsBook *_book;
    MDHostsLaunch *_launch;
    BOOL _presencePageSelected;
    NSView *_presenceControls;
    NSTextField *_lanUnavailable;
    BOOL _presenceVisible, _lanFailed;
    MdFipsEmbed *_lanBrowser;
    CFFileDescriptorRef _lanFD;
    MdFipsLanSnapshot _lan;
    MdPresenceObservation _lanObservations[MD_PRESENCE_REFRESH_LIMIT];
    size_t _lanObservationCount;
    NSButton *_checkAvailability;
    NSDictionary<NSString *, NSNumber *> *_presence;
    atomic_bool _closing, _dirty, _wakeQueued;
    BOOL _busy, _launched, _started, _roleEditing;
    SEL _pendingCommand;             /* host-list command chosen before the list opened */
    NSUInteger _generation, _launchGeneration;
    NSArray<NSDictionary *> *_rows;
    NSString *_lastOwner, *_savedBootstrap, *_relayDraft, *_directoryDraft, *_query, *_diagnosticText;
    NSArray<NSString *> *_lastOwnerHosts;
    NSTextField *_address, *_route;
    MDStatusView *_message, *_connection, *_rotation, *_sync, *_issueStatus;
    NSTextField *_detailKey, *_detailFingerprint, *_detailNotes, *_emptyTitle, *_emptyDetail;
    NSGridView *_details;
    NSView *_empty;
    NSSegmentedControl *_scope;
    NSPopUpButton *_tags, *_issues, *_actions;
    NSStackView *_connectionRow, *_issueRow;
    NSTableView *_table;
    NSButton *_review, *_scan, *_saved, *_edit, *_copyKey, *_control, *_issue, *_saveRelays;
    MDCallout *_banner;
    MDSetupPanel *_setup;
    NSView *_content, *_relayView;
    NSTextField *_relayField, *_directoryField, *_noSelection;
    MDStatusView *_relayStatus, *_relayMessage;
    BOOL _relayRequest, _identityDirty; /* a save from the Relays section; accounts or roles changed */
    BOOL _relaysLoaded;                 /* the Relays page shows the persisted list */
    NSButton *_checkRelays;
    NSStackView *_relayChecks;          /* one status line per checked relay */
    NSMutableArray<NSValue *> *_runningChecks; /* MdRelayCheck *, owned and freed on main */
    dispatch_group_t _checkGroup;
    NSUInteger _checkGeneration;
    NSUInteger _suspensions;            /* outstanding suspendForRoleEdit: calls not yet resumed */
    NSUInteger _ownerEpoch;             /* advances when the book's owner is suspended, resumed or known stale */
    NSString *_expectedClient;          /* client-role key from Identity's last reload ("" = none, nil = unknown) */
    NSInteger _accounts; /* signer accounts known on the worker; -1 unknown */
    MdLaunchMessage _phase;
}
- (BOOL)closing;
- (void)lanChanged;
@end

static void LanReadable(CFFileDescriptorRef fd, CFOptionFlags flags, void *context) {
    (void)fd; (void)flags;
    [(__bridge MDHostsPage *)context lanChanged];
}

static bool IsClosing(void *context) { return [(__bridge MDHostsPage *)context closing]; }

@implementation MDHostsPage
- (instancetype)initWithWorker:(MDHostsWorker *)worker {
    if ((self=[super initWithNibName:nil bundle:nil])) _worker=worker;
    return self;
}
- (BOOL)closing { return atomic_load(&_closing); }
- (NSTableView *)hostTable {
    MDHostTable *table = [MDHostTable new];
    NSTableColumn *star = MDColumnNamed(table, @"Favorite", @"", 22, nil);
    star.resizingMask = NSTableColumnNoResizing; star.minWidth = star.maxWidth = 22;
    star.headerToolTip = @"Favorite";
    star.sortDescriptorPrototype = [NSSortDescriptor sortDescriptorWithKey:@"favorite" ascending:NO];
    MDColumnNamed(table, @"Name", @"Name", 180, @"title").minWidth = 110;
    MDColumnNamed(table, @"Availability", @"Availability", 168, nil).minWidth = 130;
    MDColumnNamed(table, @"LAN", @"LAN", 100, nil).hidden = !md_fips_embed_lan_supported();
    MDColumnNamed(table, @"Alias", @"NIP-05", 120, @"alias").minWidth = 80;
    MDColumnNamed(table, @"Tags", @"Tags", 90, @"tagText").minWidth = 60;
    NSTableColumn *last = MDColumnNamed(table, @"Last", @"Last Connected", 112, nil);
    last.minWidth = 100;
    last.sortDescriptorPrototype = [NSSortDescriptor sortDescriptorWithKey:@"lastConnected" ascending:NO];
    MDFinishColumns(table, @"Name");
    table.dataSource = self; table.delegate = self;
    table.target = self; table.doubleAction = @selector(reviewSaved:);
    table.accessibilityLabel = @"Saved hosts";
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Host"];
    [menu addItemWithTitle:@"Connect…" action:@selector(reviewSaved:) keyEquivalent:@""].target = self;
    [menu addItemWithTitle:@"Edit…" action:@selector(edit:) keyEquivalent:@""].target = self;
    [menu addItem:NSMenuItem.separatorItem];
    [menu addItemWithTitle:@"Copy Public Key" action:@selector(copyPublicKey:) keyEquivalent:@""].target = self;
    [menu addItemWithTitle:@"Check Public Announcement…" action:@selector(checkAnnouncement:) keyEquivalent:@""].target = self;
    menu.delegate = self;
    table.menu = menu;
    return table;
}
- (void)loadView {
    atomic_init(&_closing, false); atomic_init(&_dirty, false); atomic_init(&_wakeQueued, false);
    _queue = dispatch_queue_create("metadesk.macos-manager.hosts", DISPATCH_QUEUE_SERIAL);
    _runningChecks = [NSMutableArray array];
    _checkGroup = dispatch_group_create();
    __weak MDHostsPage *weakSelf = self;
    if (!_worker) _worker = [[MDHostsWorker alloc] initWithChange:^{ [weakSelf signalChanged]; }];
    _worker.presenceChanged = ^{ dispatch_async(dispatch_get_main_queue(), ^{ [weakSelf presenceChanged]; }); };
    _relayDraft = @""; _directoryDraft = @""; _query = @"";

    /* Connect: an aligned form with its actions in a trailing column. */
    _address = MDKeyField(@"Host npub, connection link or NIP-05 name", @"Host");
    _address.delegate = self; _address.target = self; _address.action = @selector(reviewEntry:);
    _route = MDKeyField(@"Optional IPv4 or IPv6 address", @"Route hint");
    _route.delegate = self;
    _review = MDButton(@"Review and Connect…", self, @selector(reviewEntry:));
    /* Scanning fills in Host, so it sits with Host. */
    _scan = MDButton(@"Scan QR Code…", self, @selector(scanQR:));
    _scan.toolTip = @"Read a host’s nprofile from a QR code image";
    NSStackView *hostRow = MDRow(@[_address, _scan]);
    NSStackView *reviewRow = MDRow(@[]); [reviewRow addView:_review inGravity:NSStackViewGravityTrailing];
    NSGridView *connect = MDForm(@[@[@"Host", hostRow], @[@"Route hint", _route], @[NSNull.null, reviewRow]]);
    _accounts = -1;
    _banner = [MDCallout new];
    _message = [MDStatusView new];
    _connection = [MDStatusView new];
    _control = MDButton(@"Cancel Connection", self, @selector(control:));
    _connectionRow = MDRow(@[_connection, _control]); _connectionRow.alignment = NSLayoutAttributeCenterY;
    _connectionRow.hidden = YES;
    _rotation = [MDStatusView new];

    /* Saved hosts: header with scope, tag filter and an action menu. */
    _scope = [NSSegmentedControl segmentedControlWithLabels:@[@"All Hosts", @"Quick Connect"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(filter:)];
    _scope.selectedSegment = 0; _scope.accessibilityLabel = @"Show";
    [_scope setToolTip:@"Favorites first, then hosts you tried recently on this Mac" forSegment:1];
    _tags = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    [_tags addItemWithTitle:@"All Tags"]; _tags.target = self; _tags.action = @selector(filter:);
    _tags.accessibilityLabel = @"Filter by tag";
    _actions = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:YES];
    _actions.bezelStyle = NSBezelStyleRegularSquare; _actions.bordered = YES;
    [_actions addItemWithTitle:@""];
    _actions.itemArray[0].image = [NSImage imageWithSystemSymbolName:@"ellipsis.circle" accessibilityDescription:@"More Actions"];
    for (NSArray *a in @[@[@"Import Hosts…", NSStringFromSelector(@selector(importHosts:))],
                         @[@"Export Hosts…", NSStringFromSelector(@selector(exportHosts:))], @[@"-", @""],
                         @[@"Browse Public Announcements…", NSStringFromSelector(@selector(browseAnnouncements:))],
                         @[@"Address Book Relays…", NSStringFromSelector(@selector(editRelays:))]]) {
        if ([a[0] isEqual:@"-"]) { [_actions.menu addItem:NSMenuItem.separatorItem]; continue; }
        NSMenuItem *item = [_actions.menu addItemWithTitle:a[0] action:NSSelectorFromString(a[1]) keyEquivalent:@""];
        item.target = self;
    }
    _actions.accessibilityLabel = @"More actions"; _actions.toolTip = @"Import, export and relay settings";
    _actions.itemArray.lastObject.title = @"Relay Settings…";
    NSStackView *header = MDRow(@[MDHeader(@"Saved Hosts")]);
    header.alignment = NSLayoutAttributeCenterY;
    for (NSView *v in @[_scope, _tags, _actions]) [header addView:v inGravity:NSStackViewGravityTrailing];
    _sync = [MDStatusView new];
    NSStackView *syncRow = MDRow(@[_sync]); syncRow.alignment = NSLayoutAttributeCenterY;
    _issueStatus = [MDStatusView new];
    _issues = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    _issues.target = self; _issues.action = @selector(issueSelection:);
    _issues.accessibilityLabel = @"Address book issues";
    [_issues setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    _issue = MDButton(@"Review Conflict…", self, @selector(handleIssue:));
    _issueRow = MDRow(@[_issueStatus, _issues, _issue]); _issueRow.alignment = NSLayoutAttributeCenterY;
    _issueRow.hidden = YES;

    _table = [self hostTable];
    NSTextField *emptyTitle = nil, *emptyDetail = nil; NSView *empty = nil;
    NSView *list = MDTableArea(MDTableScroll(_table), &empty, &emptyTitle, &emptyDetail);
    _empty = empty; _emptyTitle = emptyTitle; _emptyDetail = emptyDetail;

    _detailKey = MDValue(@""); _detailKey.font = [NSFont monospacedSystemFontOfSize:NSFont.systemFontSize weight:NSFontWeightRegular];
    _detailFingerprint = MDValue(@""); _detailFingerprint.font = _detailKey.font;
    _detailNotes = MDValue(@""); _detailNotes.lineBreakMode = NSLineBreakByTruncatingTail;
    _detailKey.accessibilityLabel = @"Public key"; _detailFingerprint.accessibilityLabel = @"Fingerprint"; _detailNotes.accessibilityLabel = @"Notes";
    _details = MDForm(@[@[@"Public key", _detailKey], @[@"Fingerprint", _detailFingerprint], @[@"Notes", _detailNotes]]);
    _details.rowSpacing = 4;
    _noSelection = MDNote(@"Select a host to see its key and notes.");
    _saved = MDButton(@"Connect…", self, @selector(reviewSaved:));
    _edit = MDButton(@"Edit…", self, @selector(edit:));
    _copyKey = MDButton(@"Copy Public Key", self, @selector(copyPublicKey:));
    _saved.toolTip = @"Review the selected host, then connect";
    _checkAvailability = MDButton(@"Check availability", self, @selector(checkAvailability:));
    _checkAvailability.toolTip = @"Check this host’s private availability. Your signer may ask for approval.";
    NSStackView *hostActions = MDRow(@[_copyKey, _edit, _checkAvailability]); hostActions.alignment = NSLayoutAttributeCenterY;
    [hostActions addView:_saved inGravity:NSStackViewGravityTrailing];

    NSButton *refreshAvailability = MDButton(@"Refresh Availability", self, @selector(refreshAvailability:));
    _presenceControls = MDRow(@[refreshAvailability, MDNote(
        @"Relays can see recipient keys, timing, and approximate size. This can reveal how many hosts you saved and when the Manager is in use.")]);
    NSStackView *stack = nil;
    NSMutableArray<NSView *> *content = [@[_banner, connect, _message, _connectionRow, _rotation,
                                         MDSeparator(), header, syncRow, _issueRow, _presenceControls] mutableCopy];
    _lanUnavailable = MDNote(@MD_FIPS_LAN_UNAVAILABLE);
    _lanUnavailable.hidden = md_fips_embed_lan_supported();
    [content addObject:_lanUnavailable];
    [content addObjectsFromArray:@[list, _details, _noSelection, hostActions]];
    _content = MDPage(content, &stack);
    [stack setCustomSpacing:MDGroupSpacing afterView:_banner];
    [stack setCustomSpacing:MDGroupSpacing afterView:_rotation];
    [stack setCustomSpacing:MDGroupSpacing afterView:stack.arrangedSubviews[5]];
    [stack setCustomSpacing:6 afterView:header];
    [stack setCustomSpacing:12 afterView:list];
    stack.detachesHiddenViews = YES;
    _setup = [MDSetupPanel new];
    NSView *root = [NSView new];
    for (NSView *v in @[_content, _setup]) {
        v.translatesAutoresizingMaskIntoConstraints = NO; [root addSubview:v];
        [NSLayoutConstraint activateConstraints:@[[v.topAnchor constraintEqualToAnchor:root.topAnchor], [v.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
            [v.leadingAnchor constraintEqualToAnchor:root.leadingAnchor], [v.trailingAnchor constraintEqualToAnchor:root.trailingAnchor]]];
    }
    self.view = root;
    [self relaySettingsView];
    for (NSNotificationName name in @[NSWindowDidChangeOcclusionStateNotification,
            NSWindowDidMiniaturizeNotification, NSWindowDidDeminiaturizeNotification,
            NSApplicationDidHideNotification, NSApplicationDidUnhideNotification])
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(presenceWindowChanged:) name:name object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(secretRefused:) name:MDSecretRefusedNotification object:nil];
    [self render];
}
/* Sheets and their "is a sheet open?" checks use the main window, whichever
 * section is showing: Relays and the menu bar act on Hosts while it is not the
 * visible page. */
- (NSWindow *)sheetWindow { return self.presentingWindow ?: self.view.window; }
- (BOOL)canNavigate { return !self.closing && !_roleEditing; }
- (BOOL)blocked {
    MDHostsState state = _book.state;
    return !_book || _roleEditing || state == MDHostsOpening || (state >= MDHostsNoClientRole && state <= MDHostsCacheUnavailable);
}
- (void)stopLAN {
    if (_lanFD) {
        CFFileDescriptorInvalidate(_lanFD); /* borrowed descriptor, never closed here */
        CFRelease(_lanFD);
        _lanFD = NULL;
    }
    md_fips_embed_stop(_lanBrowser);
    _lanBrowser = NULL;
    _lan.count = 0;
}
- (void)dealloc { [self stopLAN]; }
- (void)reloadLANColumn {
    NSInteger column = [_table columnWithIdentifier:@"LAN"];
    if (column >= 0 && _rows.count)
        [_table reloadDataForRowIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, _rows.count)]
                          columnIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)column]];
}
- (void)syncLAN {
    _lanObservationCount = _presenceVisible && _book ? [_worker copyPresence:_lanObservations] : 0;
    BOOL wanted = NO;
    for (size_t i = 0; i < _lanObservationCount; ++i)
        if (_lanObservations[i].fips_node[0]) { wanted = YES; break; }
    if (!wanted) { [self stopLAN]; _lanFailed = NO; }
    else if (!_lanBrowser && !_lanFailed && md_fips_embed_lan_supported()) {
        _lanBrowser = md_fips_embed_lan_browser();
        int fd = md_fips_embed_lan_fd(_lanBrowser);
        if (fd >= 0 && !md_fips_embed_lan_read(_lanBrowser, &_lan)) {
            CFFileDescriptorContext context = {.info = (__bridge void *)self};
            _lanFD = CFFileDescriptorCreate(NULL, fd, false, LanReadable, &context);
            CFRunLoopSourceRef source = _lanFD ? CFFileDescriptorCreateRunLoopSource(NULL, _lanFD, 0) : NULL;
            if (source) {
                CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
                CFRelease(source);
                CFFileDescriptorEnableCallBacks(_lanFD, kCFFileDescriptorReadCallBack);
            } else _lanFailed = YES;
        } else _lanFailed = YES;
        if (_lanFailed) [self stopLAN];
    }
    _lanUnavailable.hidden = md_fips_embed_lan_supported() && !_lanFailed;
}
- (void)lanChanged {
    if (!_lanFD) return;
    if (md_fips_embed_lan_read(_lanBrowser, &_lan)) {
        _lanFailed = YES;
        [self stopLAN];
        _lanUnavailable.hidden = NO;
    } else CFFileDescriptorEnableCallBacks(_lanFD, kCFFileDescriptorReadCallBack);
    [self reloadLANColumn];
}
- (void)presenceWindowChanged:(NSNotification *)note {
    (void)note;
    NSWindow *window = self.sheetWindow;
    _presenceVisible = !self.closing && !_roleEditing && _presencePageSelected &&
        window.isVisible && !window.isMiniaturized && !NSApp.hidden;
    [_worker setPresenceVisible:_presenceVisible];
    [self syncLAN];
    [self reloadLANColumn];
}
- (void)setPresencePageSelected:(BOOL)selected {
    _presencePageSelected = selected;
    [self presenceWindowChanged:nil];
}
- (void)retryLAN {
    if (_lanFailed) { _lanFailed = NO; [self syncLAN]; [self reloadLANColumn]; }
}
- (void)refreshAvailability:(id)sender {
    (void)sender;
    [_worker refreshPresence];
    [self retryLAN];
}
- (void)checkAvailability:(id)sender {
    (void)sender;
    if ([self canPerform:_cmd]) {
        [_worker checkPresenceForKey:self.selected[@"key"]];
        [self retryLAN];
    }
}
- (void)presenceChanged {
    if (self.closing || _roleEditing || !_book) return;
    _presence = [_worker presenceSnapshot];
    [self syncLAN];
    [self reloadLANColumn];
    NSInteger column = [_table columnWithIdentifier:@"Availability"];
    if (column >= 0 && _rows.count)
        [_table reloadDataForRowIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, _rows.count)]
                          columnIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)column]];
}
- (void)activate {
    if (!_started) { _started = YES; [self reloadBook]; }
    else if (_identityDirty) [self reconcileIdentity];
}
/* Identity reloaded its accounts and roles. First-run guidance depends on
 * them, so a blocked page reopens. If the client role now names a different
 * key than the open book's owner (changed outside the manager), Hosts goes
 * through the same suspend and resume an in-app rebind uses. A label edit
 * leaves both alone. */
- (void)identityChanged:(NSString *)clientKey {
    _expectedClient = clientKey; /* nil: accounts could not be read */
    _identityDirty = YES;
    /* Once a mismatch is known, nothing the current owner's operations
     * started may still present a review, save or start a client: they are
     * fenced by the owner epoch, and their completion reconciles instead.
     * Operations started after this (including the reload reconciliation
     * starts) carry the new epoch and are always delivered. */
    if (_book && clientKey && ![(_book.owner ?: @"") isEqual:clientKey]) { ++_ownerEpoch; ++_generation; }
    [self reconcileIdentity];
}
- (void)reconcileIdentity {
    if (!_identityDirty || !_started || self.closing || _roleEditing || _busy) return; /* run: rechecks when it finishes */
    _identityDirty = NO;
    if (self.blocked) { [self reloadBook]; return; }
    NSString *owner = _book.owner ?: @"";
    if (_expectedClient && ![owner isEqual:_expectedClient])
        [self suspendForRoleEdit:^{ [self resumeAfterRoleEdit]; }];
}
/* Suspensions are counted: reconciliation and an in-app bind can overlap.
 * Hosts stays suspended until every one has resumed, then reopens once, for
 * whichever owner is saved by then. Each caller's ready runs only after the
 * book is closed (later suspensions queue behind the first one's close). */
- (void)suspendForRoleEdit:(dispatch_block_t)ready {
    BOOL first = _suspensions++ == 0;
    _roleEditing = YES; [self presenceWindowChanged:nil]; ++_ownerEpoch; ++_generation; _book = nil; [self render];
    if (_launch && _phase < MD_LAUNCH_CONNECTED) {
        [_launch close:nil]; _launch=nil; ++_launchGeneration; _launched=NO;
        [self showConnection:@"Unfinished connection cancelled before changing the client role." kind:MDStatusInfo];
    }
    dispatch_async(_queue, ^{ @autoreleasepool {
        if (first) [self->_worker close];
        dispatch_async(dispatch_get_main_queue(), ready);
    } });
}
- (void)resumeAfterRoleEdit {
    if (!_suspensions || --_suspensions) return; /* another suspension is still outstanding */
    _roleEditing=NO; [self presenceWindowChanged:nil]; ++_ownerEpoch;
    if (!self.closing && _started) [self reloadBook];
}
- (void)close:(dispatch_block_t)drained {
    atomic_store(&_closing, true);
    [self presenceWindowChanged:nil];
    [NSNotificationCenter.defaultCenter removeObserver:self];
    [NSNotificationCenter.defaultCenter removeObserver:self name:MDSecretRefusedNotification object:nil];
    MDHostsLaunch *launch = _launch;
    _launch = nil; _book = nil; _rows = nil; _lastOwner = nil; _lastOwnerHosts = nil;
    dispatch_group_t group = dispatch_group_create();
    [self cancelRelayChecks];
    dispatch_group_enter(group);
    dispatch_group_notify(_checkGroup, dispatch_get_main_queue(), ^{ dispatch_group_leave(group); });
    if (launch) {
        dispatch_group_enter(group);
        [launch close:^{ dispatch_group_leave(group); }];
    }
    dispatch_group_async(group, _queue, ^{ @autoreleasepool { [self->_worker close]; } });
    dispatch_group_notify(group, dispatch_get_main_queue(), drained);
}
- (void)signalChanged {
    if (self.closing) return;
    atomic_store(&_dirty, true);
    [self scheduleSnapshot];
}
- (void)scheduleSnapshot {
    if (self.closing || atomic_exchange(&_wakeQueued, true)) return;
    dispatch_async(_queue, ^{ @autoreleasepool {
        atomic_store(&self->_dirty, false);
        MDHostsBook *book = self.closing ? nil : [self->_worker snapshot];
        dispatch_async(dispatch_get_main_queue(), ^{
            atomic_store(&self->_wakeQueued, false);
            if (self.closing || self->_roleEditing) return;
            if (book && !self->_busy) [self showBook:book];
            /* Operations take their own snapshot. If a wakeup raced with one,
             * refresh after it completes rather than dropping the notification. */
            if (self->_busy) atomic_store(&self->_dirty, true);
            else if (atomic_load(&self->_dirty)) [self scheduleSnapshot];
        });
    } });
}
- (void)run:(id (^)(MDHostsWorker *))work done:(void (^)(id))done {
    if (_busy || _roleEditing || self.closing) return;
    _busy = YES; [self render];
    NSUInteger epoch = _ownerEpoch; /* the owner this operation belongs to */
    dispatch_async(_queue, ^{ @autoreleasepool {
        id result = self.closing ? nil : work(self->_worker);
        MDHostsBook *book = self.closing ? nil : [self->_worker snapshot];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self.closing) return;
            self->_busy = NO;
            if (self->_roleEditing) return;
            /* Started for an owner that has since been superseded: drop its
             * results and reconcile (the change that advanced the epoch left
             * reconciliation pending, since the page was busy). */
            if (epoch != self->_ownerEpoch) {
                if (self->_message.kind == MDStatusWorking) [self note:nil kind:MDStatusNone];
                if (self->_relayMessage.kind == MDStatusWorking) {
                    [self->_relayMessage setText:@"The client role changed while saving. The saved list is shown; save again if it isn’t what you want." kind:MDStatusInfo];
                    [self relaysAppeared];
                }
                [self render]; [self reconcileIdentity]; return;
            }
            if (book) [self showBook:book];
            if (done) done(result);
            if (self->_identityDirty) [self reconcileIdentity];
            if (atomic_load(&self->_dirty)) [self scheduleSnapshot];
        });
    } });
}
- (void)showBook:(MDHostsBook *)book {
    if (_lastOwner && book.owner && ![_lastOwner isEqual:book.owner]) {
        NSString *hosts = _lastOwnerHosts.count ? [@" Previous hosts: " stringByAppendingString:[_lastOwnerHosts componentsJoinedByString:@", "]] : @"";
        [_rotation setText:[@"Your client key changed. Hosts that granted access to the old key don’t know the new one: request access again, and ask each host’s admin to remove the old grant." stringByAppendingString:hosts] kind:MDStatusWarning];
        if (_launch && _phase < MD_LAUNCH_CONNECTED) {
            [_launch close:nil]; _launch = nil; ++_launchGeneration; _launched = NO;
            [self showConnection:@"Connection cancelled because the client role changed." kind:MDStatusInfo];
        }
    }
    if (book.owner && !book.unavailable) {
        _lastOwner = book.owner;
        NSMutableArray *names = [NSMutableArray array];
        for (NSDictionary *row in book.rows) { if (names.count >= 12) break; [names addObject:row[@"title"]]; }
        _lastOwnerHosts = names;
    }
    _book = book;
    _presence = book ? [_worker presenceSnapshot] : nil;
    [self render];
}
/* Feedback for the last action: what happened, or what to do next. */
- (void)note:(NSString *)text kind:(MDStatusKind)kind { [_message setText:text kind:text.length ? kind : MDStatusNone]; }
- (void)noteResult:(NSString *)error success:(NSString *)success {
    if (error.length) [self note:error kind:MDStatusError]; else [self note:success kind:MDStatusOK];
}
- (void)showConnection:(NSString *)text kind:(MDStatusKind)kind {
    NSString *line = _diagnosticText.length && kind != MDStatusOK ? [NSString stringWithFormat:@"%@ %@", text ?: @"", _diagnosticText] : text;
    [_connection setText:line kind:kind];
    _connectionRow.hidden = !text.length;
    _control.hidden = !_launched;
}
- (MDStatusKind)syncKind {
    if (_roleEditing) return MDStatusWorking;
    if (!_book || _book.unavailable) return _book ? MDStatusError : MDStatusWorking;
    NSString *status = _book.status;
    if ([status isEqual:@"Address book synced."]) return MDStatusOK;
    if ([status hasSuffix:@"…"]) return MDStatusWorking;
    return MDStatusWarning;
}
- (NSButton *)step:(NSString *)title action:(SEL)action {
    return MDButton(title, self, action);
}
/* Each condition a new install can be in, named in plain words with the one
 * next step. Nothing here changes what the model allows. */
- (void)renderState {
    MDHostsState state = _roleEditing || !_book ? MDHostsOpening : _book.state;
    NSString *detail = MDHostBoundText(_book.unavailable ?: @"", 400);
    BOOL blocked = YES;
    switch (state) {
        case MDHostsOpening:
            [_setup showSymbol:nil title:_roleEditing ? @"Switching Client Account…" : @"Opening Your Host List…" text:nil primary:nil secondary:nil working:YES]; break;
        case MDHostsNoClientRole:
            if (_accounts == 0)
                [_setup showSymbol:@"person.crop.circle.badge.plus" title:@"Add Your Signer Account"
                    text:@"Metadesk reads your encrypted host list and connects using an account in your external signer, such as a remote (NIP-46) or local (NIP-5F) signer. Add that account’s public key to get started."
                    primary:MDProminentButton(@"Add Signer Account…", self, @selector(beginAddingSignerAccount:)) secondary:nil working:NO];
            else
                [_setup showSymbol:@"person.crop.circle.badge.checkmark" title:@"Choose an Account for Connecting"
                    text:@"None of your signer accounts is set up for connecting yet. In Identity, select one and choose Use for Client; your signer will be asked to prove it holds the key."
                    primary:MDProminentButton(@"Open Identity", self, @selector(openIdentity:)) secondary:nil working:NO];
            break;
        case MDHostsSignerUnavailable:
            [_setup showSymbol:@"lock" title:@"Your Signer Isn’t Available"
                text:[detail stringByAppendingString:@" Unlock your signer or start it, then try again."]
                primary:MDProminentButton(@"Try Again", self, @selector(refresh:)) secondary:[self step:@"Open Identity" action:@selector(openIdentity:)] working:NO]; break;
        case MDHostsCredentialFailed:
            [_setup showSymbol:@"key" title:@"Remote Signer Pairing Unavailable"
                text:[detail stringByAppendingString:@" If the pairing is missing, pair the signer again in Identity."]
                primary:MDProminentButton(@"Open Identity", self, @selector(openIdentity:)) secondary:[self step:@"Try Again" action:@selector(refresh:)] working:NO]; break;
        case MDHostsCacheUnavailable:
            [_setup showSymbol:@"externaldrive.badge.exclamationmark" title:@"Can’t Open Your Host List"
                text:[detail stringByAppendingString:@" If another copy of Metadesk Manager is open, quit it, then try again."]
                primary:MDProminentButton(@"Try Again", self, @selector(refresh:)) secondary:[self step:@"Storage Settings…" action:@selector(editRelays:)] working:NO]; break;
        default: blocked = NO;
    }
    _setup.hidden = !blocked; _content.hidden = blocked;
    if (blocked) { [_banner showTitle:nil text:nil kind:MDStatusNone buttons:@[]]; return; }
    BOOL can = _book.canReview;
    NSString *then = (can || !_book.canReviewKey) ? @"" : @" To connect by name, wait for sync. To connect sooner, use the host’s public key.";
    switch (state) {
        case MDHostsNoRelays:
            [_banner showTitle:@"Choose Relays to Sync Your Hosts"
                text:@"Choose relays before reviewing or connecting to hosts. Metadesk never chooses a relay for you."
                kind:MDStatusWarning buttons:@[[self step:@"Set Up Relays…" action:@selector(editRelays:)]]]; break;
        case MDHostsSyncing:
            [_banner showTitle:@"Syncing Your Host List…" text:[@"This usually takes a few seconds." stringByAppendingString:then] kind:MDStatusWorking buttons:@[]]; break;
        case MDHostsAuthPending:
            [_banner showTitle:@"Waiting for a Relay to Sign You In" text:[@"A relay asked Metadesk to sign in with your client account. Approve it in your signer if it asks." stringByAppendingString:then]
                kind:MDStatusWorking buttons:@[]]; break;
        case MDHostsRelaysOffline:
            [_banner showTitle:@"Can’t Reach Your Relays" text:[@"Showing your cached hosts." stringByAppendingString:then]
                kind:MDStatusWarning buttons:@[[self step:@"Try Again" action:@selector(refresh:)], [self step:@"Relay Settings…" action:@selector(editRelays:)]]]; break;
        case MDHostsRelayRefused:
            [_banner showTitle:@"A Relay Refused Your Host List" text:[MDHostBoundText(_book.status, 200) stringByAppendingFormat:@" Check the relay or choose another.%@", then]
                kind:MDStatusError buttons:@[[self step:@"Relay Settings…" action:@selector(editRelays:)], [self step:@"Try Again" action:@selector(refresh:)]]]; break;
        case MDHostsReplayNeeded:
            [_banner showTitle:@"Catch-Up Was Incomplete" text:[@"Some updates may be missing." stringByAppendingString:then]
                kind:MDStatusWarning buttons:@[[self step:@"Try Again" action:@selector(refresh:)]]]; break;
        case MDHostsDocumentError: {
            NSString *message = MDHostBoundText(_book.status, 200);
            if (!_book.canReviewKey)
                message = [message stringByAppendingString:@" Host review is unavailable until your saved hosts and their details can be read."];
            [_banner showTitle:@"Part of Your Host List Can’t Be Read" text:message
                kind:MDStatusError buttons:@[[self step:@"Try Again" action:@selector(refresh:)]]]; break;
        }
        default: [_banner showTitle:nil text:nil kind:MDStatusNone buttons:@[]];
    }
}
- (void)render {
    [self syncLAN];
    _presenceControls.hidden = !_book.presenceEligible;
    NSString *status = _book.status ?: @"Opening the address book…";
    if (_roleEditing) status = @"Reloading the client role…";
    [_sync setText:status kind:[self syncKind]];
    [_relayStatus setText:status kind:[self syncKind]];
    _saveRelays.enabled = _relaysLoaded && !_roleEditing && !_busy && !self.closing;
    _checkRelays.enabled = !self.closing;
    _review.enabled = [self can:@selector(reviewEntry:) sheet:NO];
    _scan.enabled = [self can:@selector(scanQR:) sheet:NO];
    _address.enabled = _route.enabled = !_roleEditing && !self.closing;
    NSString *tag = _tags.selectedItem.representedObject;
    [_tags removeAllItems]; [_tags addItemWithTitle:@"All Tags"];
    if (_book.tags.count) [_tags.menu addItem:NSMenuItem.separatorItem];
    for (NSDictionary *entry in _book.tags) {
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:entry[@"label"] action:NULL keyEquivalent:@""];
        item.representedObject = entry[@"id"]; [_tags.menu addItem:item];
        if ([tag isEqual:entry[@"id"]]) [_tags selectItem:item];
    }
    _tags.enabled = _book.tags.count != 0 && _scope.selectedSegment == 0;
    NSString *issue = _issues.selectedItem.representedObject;
    [_issues removeAllItems];
    for (NSDictionary *entry in _book.issues) {
        NSString *coord = entry[@"coordinate"];
        NSString *collection = [coord componentsSeparatedByString:@":"].lastObject ?: @"";
        NSString *title = [NSString stringWithFormat:@"%@ (%@)", MDHostBoundText(entry[@"message"], 160), MDHostBoundText(collection, 64)];
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:NULL keyEquivalent:@""];
        item.representedObject = coord; [_issues.menu addItem:item];
        if ([issue isEqual:coord]) [_issues selectItem:item];
    }
    NSUInteger issues = _book.issues.count;
    _issueRow.hidden = !issues;
    [_issueStatus setText:issues == 1 ? @"1 sync issue:" : [NSString stringWithFormat:@"%lu sync issues:", (unsigned long)issues] kind:MDStatusWarning];
    [self issueSelection:nil];
    [self filter:nil];
    [self renderState];
    /* The plain sync line only shows the healthy state; anything else is
     * explained by the callout above the form. */
    BOOL quiet = !_banner.hidden || _roleEditing || !_book || _book.state != MDHostsSynced;
    _sync.hidden = quiet; _sync.superview.hidden = quiet;
    [self resolvePendingCommand];
}
- (NSDictionary *)selected { NSInteger index = _table.selectedRow; return index >= 0 && (NSUInteger)index < _rows.count ? _rows[index] : nil; }
- (NSArray<NSDictionary *> *)sorted:(NSArray<NSDictionary *> *)rows {
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:rows.count];
    for (NSDictionary *row in rows) {
        NSMutableDictionary *r = [row mutableCopy];
        r[@"tagText"] = [row[@"tags"] componentsJoinedByString:@", "] ?: @"";
        [out addObject:r];
    }
    /* Quick Connect keeps the model's order: favorites, then recent attempts. */
    if (_scope.selectedSegment == 0 && _table.sortDescriptors.count) [out sortUsingDescriptors:_table.sortDescriptors];
    return out;
}
- (void)filter:(id)sender {
    (void)sender;
    NSString *selection = self.selected[@"key"];
    BOOL quick = _scope.selectedSegment == 1;
    _tags.enabled = !quick && _book.tags.count != 0;
    _rows = [self sorted:quick ? _book.quick : [_book rowsMatching:_query ?: @"" tag:_tags.selectedItem.representedObject]];
    [_table reloadData]; [_table deselectAll:nil];
    NSUInteger index = selection ? [[_rows valueForKey:@"key"] indexOfObject:selection] : NSNotFound;
    if (index != NSNotFound) [_table selectRowIndexes:[NSIndexSet indexSetWithIndex:index] byExtendingSelection:NO];
    [self updateEmptyState];
    [self updateSelection];
}
- (void)updateEmptyState {
    BOOL filtered = _query.length || _tags.selectedItem.representedObject;
    _empty.hidden = _rows.count != 0;
    if (_rows.count) return;
    if (!_book) { _emptyTitle.stringValue = @"Opening Address Book…"; _emptyDetail.stringValue = @""; }
    else if (_book.unavailable) { _emptyTitle.stringValue = @"Host List Unavailable"; _emptyDetail.stringValue = @""; }
    else if (_scope.selectedSegment == 1) { _emptyTitle.stringValue = @"No Favorites or Recent Hosts"; _emptyDetail.stringValue = @"Hosts you mark as favorites, or connect to, appear here."; }
    else if (filtered) { _emptyTitle.stringValue = @"No Matching Hosts"; _emptyDetail.stringValue = @"Try a different search or tag."; }
    else if (!_book.canReview) { _emptyTitle.stringValue = @"No Saved Hosts"; _emptyDetail.stringValue = @"Hosts you save appear here. You can add hosts once your host list has synced."; }
    else { _emptyTitle.stringValue = @"No Saved Hosts"; _emptyDetail.stringValue = @"Enter a host’s npub or NIP-05 name above, choose Review and Connect, then Save Host — or import a hosts file."; }
}
- (void)tableView:(NSTableView *)table sortDescriptorsDidChange:(NSArray<NSSortDescriptor *> *)old {
    (void)table; (void)old;
    if (_scope.selectedSegment == 1 && _table.sortDescriptors.count) _scope.selectedSegment = 0;
    [self filter:nil];
}
- (NSInteger)numberOfRowsInTableView:(NSTableView *)table { (void)table; return (NSInteger)_rows.count; }
- (NSView *)tableView:(NSTableView *)table viewForTableColumn:(NSTableColumn *)column row:(NSInteger)row {
    NSDictionary *r = _rows[(NSUInteger)row];
    NSString *identifier = column.identifier;
    if ([identifier isEqual:@"Favorite"]) {
        NSTableCellView *cell = [table makeViewWithIdentifier:@"FavoriteCell" owner:nil];
        if (!cell) {
            cell = [NSTableCellView new]; cell.identifier = @"FavoriteCell";
            NSImageView *image = [NSImageView new];
            image.translatesAutoresizingMaskIntoConstraints = NO; image.contentTintColor = NSColor.systemYellowColor;
            [cell addSubview:image]; cell.imageView = image;
            [image.centerXAnchor constraintEqualToAnchor:cell.centerXAnchor].active = YES;
            [image.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor].active = YES;
        }
        BOOL favorite = [r[@"favorite"] boolValue];
        cell.imageView.image = favorite ? [NSImage imageWithSystemSymbolName:@"star.fill" accessibilityDescription:@"Favorite"] : nil;
        cell.accessibilityLabel = favorite ? @"Favorite" : @"Not a favorite";
        return cell;
    }
    if ([identifier isEqual:@"Name"]) return MDCell(table, @"NameCell", r[@"title"]);
    if ([identifier isEqual:@"Availability"]) {
        long long issued = [_presence[r[@"key"]] longLongValue];
        long long elapsed = (long long)NSDate.date.timeIntervalSince1970 - issued;
        NSString *status = @"Availability unknown";
        if (issued && elapsed >= 0 && elapsed < MD_PRESENCE_REPLY_TTL)
            status = elapsed < 60 ? @"Available, checked just now" :
                [NSString stringWithFormat:@"Available, checked %lld min ago", elapsed / 60];
        return MDCell(table, @"AvailabilityCell", status);
    }
    if ([identifier isEqual:@"LAN"]) {
        const char *key = [r[@"key"] UTF8String];
        uint64_t now = md_monotonic_ns();
        BOOL seen = NO;
        for (size_t i = 0; key && i < _lanObservationCount; ++i)
            if (!strcmp(key, _lanObservations[i].key)) {
                seen = md_presence_seen_on_lan(&_lanObservations[i], now, &_lan);
                break;
            }
        return MDCell(table, @"LANCell", seen ? @MD_PRESENCE_SEEN_ON_LAN : @"");
    }
    if ([identifier isEqual:@"Alias"]) return MDCell(table, @"AliasCell", [r[@"alias"] length] ? r[@"alias"] : @"—");
    if ([identifier isEqual:@"Tags"]) return MDCell(table, @"TagsCell", MDHostBoundText(r[@"tagText"], 512));
    NSString *when = @"Never";
    if ([r[@"lastConnected"] longLongValue] > 0) {
        NSDate *date = [NSDate dateWithTimeIntervalSince1970:[r[@"lastConnected"] doubleValue]];
        static NSRelativeDateTimeFormatter *relative;
        if (!relative) { relative = [NSRelativeDateTimeFormatter new]; relative.unitsStyle = NSRelativeDateTimeFormatterUnitsStyleShort; relative.dateTimeStyle = NSRelativeDateTimeFormatterStyleNamed; }
        when = [relative localizedStringForDate:date relativeToDate:NSDate.date];
    }
    NSTableCellView *cell = MDCell(table, @"LastCell", when);
    if ([r[@"lastConnected"] longLongValue] > 0)
        cell.textField.toolTip = [NSDateFormatter localizedStringFromDate:[NSDate dateWithTimeIntervalSince1970:[r[@"lastConnected"] doubleValue]]
            dateStyle:NSDateFormatterLongStyle timeStyle:NSDateFormatterShortStyle];
    cell.textField.textColor = [r[@"lastConnected"] longLongValue] > 0 ? NSColor.labelColor : NSColor.secondaryLabelColor;
    return cell;
}
- (NSString *)tableView:(NSTableView *)table typeSelectStringForTableColumn:(NSTableColumn *)column row:(NSInteger)row {
    (void)table; (void)column;
    return _rows[(NSUInteger)row][@"title"];
}
- (void)tableViewSelectionDidChange:(NSNotification *)notification {
    (void)notification;
    [self updateSelection];
}
- (void)menuNeedsUpdate:(NSMenu *)menu {
    (void)menu;
    NSInteger clicked = _table.clickedRow;
    if (clicked >= 0 && ![_table isRowSelected:clicked])
        [_table selectRowIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)clicked] byExtendingSelection:NO];
}
- (void)updateSelection {
    NSDictionary *row = self.selected;
    _saved.enabled = [self can:@selector(reviewSaved:) sheet:NO];
    _edit.enabled = [self can:@selector(edit:) sheet:NO];
    _copyKey.enabled = [self can:@selector(copyPublicKey:) sheet:NO];
    _checkAvailability.hidden = !row || !_book || _book.presenceEligible;
    _checkAvailability.enabled = [self can:@selector(checkAvailability:) sheet:NO];
    _details.hidden = !row;
    _noSelection.hidden = row != nil || !_rows.count;
    if (!row) return;
    _detailKey.stringValue = MDHostNpub(row[@"key"]) ?: @"Unknown public key";
    _detailKey.toolTip = _detailKey.stringValue;
    _detailFingerprint.stringValue = MDHostFingerprint(row[@"key"]) ?: @"";
    _detailNotes.stringValue = [row[@"notes"] length] ? row[@"notes"] : @"None";
    _detailNotes.toolTip = [row[@"notes"] length] ? row[@"notes"] : nil;
    _detailNotes.textColor = [row[@"notes"] length] ? NSColor.labelColor : NSColor.secondaryLabelColor;
}
- (void)publicAnnouncementsForAuthor:(NSString *)author {
    NSString *urls = _savedBootstrap ?: @"";
    NSUInteger generation = _generation;
    [self note:@"Checking public announcements…" kind:MDStatusWorking];
    [self run:^id(MDHostsWorker *worker) {
        (void)worker;
        MdRelayPlan plan = {0};
        BOOL valid = YES;
        for (NSString *url in [urls componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]) {
            if (url.length && !md_relay_plan_add(&plan, url.UTF8String, MD_RELAY_CONFIGURED)) { valid = NO; break; }
        }
        MdPublicHosts result = {0};
        if (valid) md_host_announcement_browse(&plan, author.UTF8String, &result);
        md_relay_plan_clear(&plan);
        return [NSData dataWithBytes:&result length:sizeof(result)];
    } done:^(NSData *data) {
        [self note:nil kind:MDStatusNone];
        [self render];
        NSWindow *window = self.sheetWindow;
        if (!window || window.attachedSheet || generation != self->_generation || data.length != sizeof(MdPublicHosts)) return;
        MdPublicHosts result;
        [data getBytes:&result length:sizeof(result)];
        NSTimeInterval now = NSDate.date.timeIntervalSince1970;
        NSMutableString *list = [NSMutableString string];
        for (size_t i = 0; i < result.count; ++i) {
            const MdPublicHost *host = &result.hosts[i];
            NSTimeInterval expires = host->created_at + MD_HOST_ANNOUNCEMENT_TTL;
            if (expires <= now) continue;
            NSString *stamp = [NSDateFormatter localizedStringFromDate:[NSDate dateWithTimeIntervalSince1970:expires]
                                                           dateStyle:NSDateFormatterNoStyle timeStyle:NSDateFormatterMediumStyle];
            [list appendFormat:@"%s\nExpires at %@\n\n",host->author,stamp];
        }
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"Public Announcements";
        alert.informativeText = !result.requested ? @"Configure address book relays to browse." :
            result.complete < result.requested ? @"Some relays did not finish the query. Results may be incomplete." :
            !list.length ? @"No unexpired announcement found on these relays. Host availability is unknown." :
            @"These host accounts were publicly announced. An announcement does not confirm that a host is connectable.";
        if (list.length) {
            NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0,0,460,200)];
            scroll.hasVerticalScroller = YES;
            NSTextView *text = [[NSTextView alloc] initWithFrame:scroll.bounds];
            text.editable = NO; text.selectable = YES;
            text.font = [NSFont monospacedSystemFontOfSize:NSFont.smallSystemFontSize weight:NSFontWeightRegular];
            text.string = list;
            scroll.documentView = text;
            alert.accessoryView = scroll;
        }
        [alert addButtonWithTitle:@"Close"];
        [alert beginSheetModalForWindow:window completionHandler:nil];
    }];
}
- (void)browseAnnouncements:(id)sender {
    (void)sender;
    if ([self canPerform:_cmd]) [self publicAnnouncementsForAuthor:nil];
}
- (void)checkAnnouncement:(id)sender {
    (void)sender;
    if ([self canPerform:_cmd]) [self publicAnnouncementsForAuthor:self.selected[@"key"]];
}
/* Copy Public Key and Edit > Copy with a host selected put that host's npub
 * on the pasteboard; only ever in response to the user's command. */
- (void)copyPublicKey:(id)sender {
    (void)sender;
    NSString *npub = MDHostNpub(self.selected[@"key"]);
    if (npub) { [NSPasteboard.generalPasteboard clearContents]; [NSPasteboard.generalPasteboard setString:npub forType:NSPasteboardTypeString]; }
}
- (void)copy:(id)sender { [self copyPublicKey:sender]; }
/* A secret key is cleared without being echoed, and the undo stack that held
 * the typed or pasted text is discarded so Undo cannot bring it back. */
- (BOOL)rejectSecret:(NSTextField *)field input:(MDHostInput)input {
    if (input != MDHostSecret) return NO;
    NSTextView *editor = (NSTextView *)field.currentEditor;
    if (editor) {
        NSUndoManager *undo = editor.undoManager;
        editor.string = @"";
        [undo removeAllActions];
    }
    [field.window.undoManager removeAllActions];
    field.stringValue = @"";
    [self note:@"Private keys are not host addresses, so the field was cleared. Enter the host’s public npub, nprofile or NIP-05 name." kind:MDStatusError];
    return YES;
}
/* The field editor refused secret-key input before it reached the field. */
- (void)secretRefused:(NSNotification *)note {
    if (note.object == _address || note.object == _route)
        [self note:@"Private keys are not host addresses, so that text wasn’t entered. Enter the host’s public npub, nprofile or NIP-05 name." kind:MDStatusError];
}
- (void)controlTextDidChange:(NSNotification *)note {
    if (note.object == _address || note.object == _route) {
        NSTextField *field = note.object;
        NSTextView *editor = (NSTextView *)field.currentEditor;
        [self rejectSecret:field input:MDClassifyHostInput(editor ? editor.string : field.stringValue)];
    }
}
- (void)refresh:(id)sender {
    (void)sender;
    if ([self canPerform:_cmd]) [self reloadBook];
}
- (void)focusHostEntry:(id)sender {
    (void)sender;
    if ([self canPerform:_cmd]) [self.sheetWindow makeFirstResponder:_address];
}
- (void)focusSearch:(id)sender { (void)sender; }
- (void)setSearchText:(NSString *)text {
    _query = text ?: @"";
    [self filter:nil];
}
- (BOOL)validateMenuItem:(NSMenuItem *)item { return [self validateUserInterfaceItem:item]; }
- (BOOL)validateToolbarItem:(NSToolbarItem *)item { return [self validateUserInterfaceItem:item]; }
/* One predicate per action, shared by menu validation, buttons and the
 * handlers themselves (which also run when invoked from a menu or the app).
 * Buttons ignore the sheet check: a sheet already blocks their window. */
- (BOOL)can:(SEL)action sheet:(BOOL)checkSheet {
    BOOL open = !self.closing && !_roleEditing && !(checkSheet && self.sheetWindow.attachedSheet);
    BOOL idle = open && !_busy;
    NSDictionary *row = self.selected;
    if (action == @selector(focusHostEntry:)) return open && !self.blocked; /* the Host field is hidden behind a first-run panel */
    if (action == @selector(focusSearch:) || action == @selector(editRelays:)) return !self.closing && !(checkSheet && self.sheetWindow.attachedSheet);
    if (action == @selector(refresh:) || action == @selector(browseAnnouncements:)) return idle;
    if (action == @selector(checkAnnouncement:)) return idle && row != nil;
    if (action == @selector(checkAvailability:)) return idle && row && _book && !_book.presenceEligible;
    if (action == @selector(reviewEntry:) || action == @selector(scanQR:)) return idle && !_launched && _book.canReviewKey;
    if (action == @selector(reviewSaved:)) return idle && !_launched && _book.canReviewKey && row &&
        [_book addressForKey:row[@"key"]] && (![row[@"alias"] length] || _book.canReview);
    if (action == @selector(importHosts:)) return idle && _book.canEdit;
    if (action == @selector(exportHosts:)) return idle && _book.canExport;
    if (action == @selector(edit:)) return idle && _book.canEdit && row;
    if (action == @selector(copy:) || action == @selector(copyPublicKey:)) return row != nil;
    return [self respondsToSelector:action];
}
- (BOOL)canPerform:(SEL)action { return [self can:action sheet:YES]; }
/* Host-list commands (md-n44v) are offered the same way from every section:
 * when they can run now, before Hosts has opened the list (they then run or
 * explain once it has), or when a setup step they need is missing, which
 * choosing them explains. Busy, a sheet or a client-role edit turn them off. */
static BOOL HostListCommand(SEL action) {
    return action == @selector(importHosts:) || action == @selector(exportHosts:) || action == @selector(scanQR:);
}
- (BOOL)offers:(SEL)action {
    if ([self canPerform:action]) return YES;
    if (!HostListCommand(action) || self.closing || _roleEditing || _busy || self.sheetWindow.attachedSheet) return NO;
    return !_started || [self setupFor:action] != nil;
}
/* The missing setup step behind an unavailable host-list command, as
 * @[title, text, button, action], or nil when there is none. */
- (NSArray<NSString *> *)setupFor:(SEL)action {
    if (!HostListCommand(action) || !_book || [self canPerform:action]) return nil;
    NSString *task = action == @selector(importHosts:) ? @"To import hosts" :
        action == @selector(exportHosts:) ? @"To export hosts" : @"To connect from a QR code";
    NSString *needs = [task stringByAppendingString:@", Metadesk opens your encrypted host list with the signer account you use for connecting. "];
    switch (_book.state) {
        case MDHostsNoClientRole:
            return _accounts == 0 ?
                @[@"Add a Client Account First", [needs stringByAppendingString:@"Add that account first, then try again."],
                  @"Add Signer Account…", NSStringFromSelector(@selector(beginAddingSignerAccount:))] :
                @[@"Choose an Account for Connecting First", [needs stringByAppendingString:@"In Identity, select one of your signer accounts and choose Use for Client, then try again."],
                  @"Open Identity", NSStringFromSelector(@selector(openIdentity:))];
        case MDHostsSignerUnavailable:
            return @[@"Your Signer Isn’t Available", [needs stringByAppendingString:@"Unlock your signer or start it, then try again."],
                     @"Open Identity", NSStringFromSelector(@selector(openIdentity:))];
        case MDHostsCredentialFailed:
            return @[@"Remote Signer Pairing Unavailable", [needs stringByAppendingString:@"If the pairing is missing, pair the signer again in Identity."],
                     @"Open Identity", NSStringFromSelector(@selector(openIdentity:))];
        case MDHostsCacheUnavailable:
            return @[@"Can’t Open Your Host List", [needs stringByAppendingString:@"If another copy of Metadesk Manager is open, quit it, then try again."],
                     @"Storage Settings…", NSStringFromSelector(@selector(editRelays:))];
        default: return nil;
    }
}
/* Gate for the host-list command handlers: YES to run now. Otherwise explains
 * the missing setup step, or waits for the list to open and decides then. */
- (BOOL)begin:(SEL)action {
    if ([self canPerform:action]) return YES;
    NSWindow *window = self.sheetWindow;
    if (!HostListCommand(action) || self.closing || _roleEditing || !window || window.attachedSheet) return NO;
    if (!_book || _book.state == MDHostsOpening) { _pendingCommand = action; [self resolvePendingCommand]; return NO; }
    NSArray<NSString *> *setup = _busy ? nil : [self setupFor:action];
    if (!setup) return NO;
    NSAlert *alert = MDAlert(setup[0], setup[1]);
    [alert addButtonWithTitle:setup[2]];
    [alert addButtonWithTitle:@"Cancel"].keyEquivalent = @"\e";
    [alert beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
        /* After the alert has gone, so the next step can present its own sheet. */
        if (response == NSAlertFirstButtonReturn) dispatch_async(dispatch_get_main_queue(), ^{
            if (!self.closing) [NSApp sendAction:NSSelectorFromString(setup[3]) to:self from:nil];
        });
    }];
    return NO;
}
/* A command chosen while the list was still opening runs, or explains what it
 * needs, once the list has opened; it doesn't wait past that. */
- (void)resolvePendingCommand {
    SEL action = _pendingCommand;
    if (!action || _busy || self.closing || _roleEditing || !_book || _book.state == MDHostsOpening) return;
    _pendingCommand = NULL;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.closing) return;
        if ([self canPerform:action] || [self setupFor:action]) [NSApp sendAction:action to:self from:nil];
        else if (!self.blocked) [self note:@"That command is available once your host list has synced." kind:MDStatusInfo];
    });
}
- (BOOL)validateUserInterfaceItem:(id<NSValidatedUserInterfaceItem>)item { return [self offers:item.action]; }
/* Relay setup has one home, the Relays section; Hosts links to it. */
- (void)editRelays:(id)sender {
    (void)sender;
    if (self.showRelays) self.showRelays();
    if (_relayField.window) [_relayField.window makeFirstResponder:_relayField];
}
/* First-run buttons call the app explicitly; a nil-target action could
 * resolve back to this controller while it is the visible page. */
- (void)openIdentity:(id)sender { (void)sender; if (self.showIdentity) self.showIdentity(NO); }
- (void)beginAddingSignerAccount:(id)sender { (void)sender; if (self.showIdentity) self.showIdentity(YES); }
- (NSView *)relaySettingsView {
    if (_relayView) return _relayView;
    _relayField = MDKeyField(@"wss://relay.example.com", @"Bootstrap relays");
    _relayField.target = self; _relayField.action = @selector(saveRelays:);
    _directoryField = MDKeyField(@"Default", @"Private state folder");
    _saveRelays = MDButton(@"Save and Sync", self, @selector(saveRelays:));
    _checkRelays = MDButton(@"Check Relays", self, @selector(checkRelays:));
    _checkRelays.toolTip = @"Connect to each listed relay and read its relay information. Nothing is saved or published.";
    _relayChecks = MDColumn(@[], MDItemSpacing);
    _relayChecks.accessibilityLabel = @"Relay check results";
    _relayStatus = [MDStatusView new];
    _relayMessage = [MDStatusView new];
    NSStackView *save = MDRow(@[_saveRelays, _checkRelays]);
    NSGridView *form = MDForm(@[@[@"Relays", _relayField],
        @[NSNull.null, MDNote(@"Separate several relays with spaces. Nothing is used unless you list it; ws:// addresses are unencrypted. Enter international hostnames in their xn-- form.")],
        @[@"State folder", _directoryField],
        @[NSNull.null, MDNote(@"Leave empty unless you keep a separate private cache.")],
        @[NSNull.null, save], @[NSNull.null, _relayChecks], @[NSNull.null, _relayMessage], @[NSNull.null, _relayStatus]]);
    [_relayMessage setText:nil kind:MDStatusNone];
    _relayView = MDColumn(@[MDHeader(@"Address Book Relays"),
        MDNote(@"Your encrypted host list syncs through these bootstrap relays. The Linux Manager uses the same list."), form], MDRowSpacing);
    return _relayView;
}
/* Check Relays: each relay listed in the field (saved or not) is dialled and
 * its NIP-11 document read by the shared core check, in parallel. Results
 * use the same wording as the Linux Manager. Nothing is saved or published. */
- (void)cancelRelayChecks {
    for (NSValue *check in _runningChecks) md_relay_check_cancel(check.pointerValue);
}
- (void)checkRelays:(id)sender {
    (void)sender;
    if (self.closing) return;
    [self cancelRelayChecks];
    NSUInteger generation = ++_checkGeneration;
    for (NSView *line in _relayChecks.arrangedSubviews.copy) [line removeFromSuperview];
    NSMutableOrderedSet<NSString *> *urls = [NSMutableOrderedSet orderedSet];
    for (NSString *token in [_relayField.stringValue componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet])
        if (token.length && urls.count < MD_RELAY_TARGET_MAX) [urls addObject:token];
    if (!urls.count) {
        MDStatusView *line = [MDStatusView new];
        [line setText:@"Add a relay to check it." kind:MDStatusInfo];
        [_relayChecks addArrangedSubview:line];
        return;
    }
    for (NSString *url in urls) {
        MDStatusView *line = [MDStatusView new];
        char pending[64];
        [line setText:[NSString stringWithFormat:@"%@ — %@", url, @(md_relay_check_pending(url.UTF8String, true, pending, sizeof(pending)))]
                 kind:MDStatusWorking];
        [_relayChecks addArrangedSubview:line];
        MdRelayCheck *check = md_relay_check_new();
        if (!check) { [line setText:[url stringByAppendingString:@" — Not checked"] kind:MDStatusError]; continue; }
        NSValue *handle = [NSValue valueWithPointer:check];
        [_runningChecks addObject:handle];
        dispatch_group_enter(_checkGroup);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
            MdRelayCheckResult result;
            md_relay_check_run(check, url.UTF8String, MD_RELAY_CHECK_TIMEOUT_MS, &result);
            char text[256];
            md_relay_check_describe(&result, text, sizeof(text));
            NSString *summary = @(text);
            dispatch_async(dispatch_get_main_queue(), ^{
                [self->_runningChecks removeObject:handle];
                md_relay_check_free(check);
                if (generation == self->_checkGeneration && !self.closing)
                    [line setText:[NSString stringWithFormat:@"%@ — %@", url, summary]
                             kind:result.reach == MD_RELAY_CHECK_REACHABLE ? MDStatusOK :
                                  result.reach == MD_RELAY_CHECK_CANCELLED ? MDStatusNone : MDStatusError];
                dispatch_group_leave(self->_checkGroup);
            });
        } });
    }
}
/* The Relays page shows the persisted list every time it appears, whether
 * or not Hosts has been opened; Save stays off until it has loaded. */
- (void)relaysAppeared {
    if (self.closing || _relayField.currentEditor) return;
    _relaysLoaded = NO; [self render];
    __weak MDHostsPage *weakSelf = self;
    dispatch_async(_queue, ^{ @autoreleasepool {
        NSString *error = nil;
        NSString *saved = MDHostsBootstrap(nil, &error);
        dispatch_async(dispatch_get_main_queue(), ^{
            MDHostsPage *page = weakSelf;
            if (!page || page.closing) return;
            BOOL editing = page->_relayField.currentEditor != nil;
            if (saved) { page->_savedBootstrap = page->_relayDraft = saved; if (!editing) page->_relayField.stringValue = saved; }
            else { page->_savedBootstrap = nil; if (!editing) page->_relayField.stringValue = @"";
                [page->_relayMessage setText:@"The saved relay list can’t be read. Saving replaces it (you’ll be asked first)." kind:MDStatusWarning]; }
            page->_relaysLoaded = YES;
            [page render];
        });
    } });
}
/* Save writes exactly the list shown, then syncs it; an empty list is saved
 * and nothing connects. Refresh (View > Refresh) only syncs the saved list. */
- (void)saveRelays:(id)sender {
    (void)sender;
    if (!_relaysLoaded || _busy || _roleEditing || self.closing) return;
    _relayDraft = _relayField.stringValue; _directoryDraft = _directoryField.stringValue;
    _relayRequest = YES;
    _started = YES; /* the book is opened (and synced) by this save */
    [self reloadBookSaving:YES replaceUnreadable:NO];
}
- (void)reloadBook {
    [self reloadBookSaving:NO replaceUnreadable:NO];
}
- (void)reloadBookSaving:(BOOL)save replaceUnreadable:(BOOL)replace {
    if (_busy || _roleEditing || self.closing) return;
    NSUInteger generation = ++_generation;
    NSString *draft = _relayDraft ?: @"";
    NSString *directory = MDHostTrim(_directoryDraft ?: @"");
    BOOL fromRelays = _relayRequest; _relayRequest = NO;
    [self note:nil kind:MDStatusNone];
    if (fromRelays) [_relayMessage setText:@"Saving relays…" kind:MDStatusWorking];
    [self run:^id(MDHostsWorker *worker) {
        NSString *configError = nil, *cacheError = nil;
        NSString *saved = MDHostsBootstrap(nil, &configError);
        if (self.closing) return nil;
        BOOL needsConfirmation = save && !saved && !replace;
        NSString *relays = saved;
        if (save && (saved || replace)) {
            configError = nil;
            relays = MDHostsBootstrap(draft, &configError);
        }
        if (self.closing) return nil;
        BOOL opened = [worker openDirectory:directory error:&cacheError];
        BOOL network = relays.length != 0; /* an empty list contacts nothing */
        BOOL syncing = opened && network && !self.closing && [worker startRelays:relays];
        if (opened && network && !syncing)
            cacheError = @"Could not configure address book relays. Cached data remains available.";
        NSInteger accounts = self.accountCount ? (NSInteger)self.accountCount() : (NSInteger)MDIdentityAccounts(nil, NULL).count;
        return @[relays ?: NSNull.null, configError ?: cacheError ?: @"", @(needsConfirmation), @(accounts)];
    } done:^(NSArray *result) {
        if (result[0] != NSNull.null) {
            /* Refresh keeps an unsaved edit in the field; Save shows what it wrote. */
            BOOL unedited = !self->_relaysLoaded || [self->_relayField.stringValue isEqual:self->_savedBootstrap ?: @""];
            self->_relayDraft = self->_savedBootstrap = result[0];
            if (!self->_relayField.currentEditor && (save || unedited)) self->_relayField.stringValue = result[0];
            self->_relaysLoaded = YES;
        }
        self->_accounts = [result[3] integerValue];
        NSString *error = result[1];
        if (fromRelays) [self->_relayMessage setText:error.length ? error : [result[2] boolValue] ? nil :
            [result[0] isEqual:@""] ? @"Relays cleared. Nothing will sync until you add one." : @"Relays saved. Syncing…"
            kind:error.length ? MDStatusError : MDStatusOK];
        else [self note:error kind:MDStatusError];
        [self render];
        NSWindow *window = self.sheetWindow;
        if (![result[2] boolValue] || !window || window.attachedSheet) return;
        MDSheet *sheet = [[MDSheet alloc] initWithTitle:@"Replace Unreadable Relay Settings?"
            message:@"Metadesk couldn’t read the saved relay settings file. Replace it with the relays in Address Book Relays? If that list is empty, every saved relay is removed. "
                    @"The Linux Manager reads the same file."
              width:500];
        [sheet addButton:@"Replace Settings" role:MDSheetDestructive response:NSAlertSecondButtonReturn];
        [sheet addButton:@"Keep Existing File" role:MDSheetCancel response:NSAlertFirstButtonReturn];
        [sheet makeCancelAlsoDefault];
        [sheet beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
            if (response == NSAlertSecondButtonReturn && generation == self->_generation) {
                self->_relayRequest = fromRelays;
                [self reloadBookSaving:YES replaceUnreadable:YES];
            } else if (fromRelays) [self->_relayMessage setText:@"The saved relay file was kept unchanged." kind:MDStatusInfo];
        }];
    }];
}
- (void)openConnectionLink:(NSString *)uri {
    if (!self.canNavigate || self.sheetWindow.attachedSheet) return;
    const char *profile = md_identity_profile_input(uri.UTF8String, true);
    if (!profile) { [self note:@"This is not a valid Metadesk connection link." kind:MDStatusError]; return; }
    /* As with a paste, let the regular Review action resolve the identity. */
    [self.sheetWindow makeFirstResponder:nil];
    _route.stringValue = @"";
    _address.stringValue = @(profile);
    [self focusHostEntry:nil];
}
- (void)reviewEntry:(id)sender {
    (void)sender;
    if (![self canPerform:_cmd]) return;
    [self reviewInput:_address.stringValue fromImage:NO];
}
- (void)reviewInput:(NSString *)address fromImage:(BOOL)fromImage {
    MDHostInput input = MDClassifyHostInput(address);
    BOOL rejected = [self rejectSecret:_address input:input];
    rejected |= [self rejectSecret:_route input:MDClassifyHostInput(_route.stringValue)];
    if (rejected) return;
    if (fromImage) {
        address = MDHostQRProfile(address);
        if (!address) { [self note:@"That QR code doesn’t contain a host’s public nprofile, so nothing was reviewed." kind:MDStatusError]; return; }
        input = MDHostPublic;
    }
    if (input != MDHostPublic && input != MDHostName) {
        [self note:@"Enter the host’s connection link, public key or NIP-05 name. An IP address goes in Route hint." kind:MDStatusError]; return;
    }
    NSString *route = fromImage ? @"" : MDHostTrim(_route.stringValue);
    if (!MDHostRouteValid(route)) { [self note:@"The route hint must be an IPv4 or IPv6 address, or empty." kind:MDStatusError]; return; }
    if (fromImage) { _address.stringValue = address; _route.stringValue = @""; }
    [self resolve:address route:route];
}
- (void)scanQR:(id)sender {
    (void)sender;
    NSWindow *window = self.sheetWindow;
    if (![self begin:_cmd] || !window) return;
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.canChooseDirectories = NO;
    panel.allowsMultipleSelection = NO;
    panel.allowedContentTypes = @[UTTypeImage];
    panel.message = @"Choose an image of the host’s QR code. Only a public nprofile is accepted.";
    panel.prompt = @"Scan";
    NSUInteger generation = _generation;
    [panel beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
        if (response != NSModalResponseOK || self.closing || generation != self->_generation) return;
        NSURL *url = panel.URL;
        [self run:^id(MDHostsWorker *worker) { (void)worker; return MDReadHostQR(url); }
             done:^(NSString *value) {
            if (generation != self->_generation) return;
            if (!value.length) [self note:@"No single QR code was found in that image. Choose an image that contains exactly one QR code." kind:MDStatusError];
            else [self reviewInput:value fromImage:YES];
        }];
    }];
}
- (void)reviewSaved:(id)sender {
    (void)sender;
    if (![self canPerform:_cmd]) return;
    /* Resolve by the selected pin; the worker reuses its saved name/hints. */
    [self resolve:self.selected[@"key"] route:@""];
}
- (void)resolve:(NSString *)address route:(NSString *)route {
    if (!_book.canReviewKey || _launched) return;
    if (MDClassifyHostInput(address) == MDHostName && !_book.canReview) {
        [self note:@"Wait for your host list to sync before reviewing a NIP-05 name." kind:MDStatusInfo];
        return;
    }
    [self note:@"Checking the host’s identity…" kind:MDStatusWorking];
    [self run:^id(MDHostsWorker *worker) {
        NSString *error = nil;
        MDHostReview *review = [worker resolve:address route:route cancelled:IsClosing data:(__bridge void *)self error:&error];
        return review ?: (id)error;
    } done:^(id value) {
        if ([value isKindOfClass:NSString.class]) [self note:value kind:MDStatusError]; else [self note:nil kind:MDStatusNone];
        if ([value isKindOfClass:MDHostReview.class]) [self presentReview:value];
    }];
}
/* First-contact and key-change reviews. Both are trust decisions, so no
 * button answers Return; Escape cancels or keeps the saved key. A changed key
 * offers only Keep Old Key or Replace Key, which needs the exact fingerprint. */
- (void)presentReview:(MDHostReview *)review {
    NSWindow *window = self.sheetWindow;
    if (!window || window.attachedSheet || self.closing) return;
    BOOL mismatch = review.oldKey != nil;
    NSUInteger generation = _generation;
    BOOL canSave = _book.canReview && _book.canEdit && (!mismatch || [_book canReplaceReview:review]);
    NSString *alias = review.alias ? [MDHostBoundText(review.alias, 320) stringByAppendingString:@" — verified now"] : @"None";
    NSMutableArray *rows = [NSMutableArray array];
    NSTextField *confirmation = nil;
    __block id observer = nil;
    MDSheet *sheet;
    if (mismatch) {
        sheet = [[MDSheet alloc] initWithTitle:@"This Host’s Key Has Changed"
            message:@"The key published for this host no longer matches the one you saved, so connecting is blocked. "
                    @"Keep the saved key unless the host’s owner confirms they changed it."
              width:540];
        [rows addObject:@[@"Saved fingerprint", MDKeyValue(MDHostFingerprint(review.oldKey))]];
        NSTextField *newFingerprint = MDKeyValue(review.fingerprint);
        newFingerprint.selectable = NO; /* typed confirmation: not offered for copying */
        [rows addObject:@[@"New fingerprint", newFingerprint]];
        [rows addObject:@[@"New public key", MDKeyValue(review.npub)]];
        [rows addObject:@[@"NIP-05", alias]];
    } else {
        sheet = [[MDSheet alloc] initWithTitle:@"Verify This Host"
            message:@"Before you connect or save this host, ask its owner to read you the fingerprint their Metadesk shows, and check that it matches."
              width:540];
        [rows addObject:@[@"Fingerprint", MDKeyValue(review.fingerprint)]];
        [rows addObject:@[@"Public key", MDKeyValue(review.npub)]];
        [rows addObject:@[@"NIP-05", alias]];
        [rows addObject:@[@"Requests", MDHostCapsText(review.caps)]];
        if (review.route.length) [rows addObject:@[@"Route hint", MDHostBoundText(review.route, 64)]];
    }
    NSGridView *details = MDDetails(rows);
    NSMutableArray *content = [NSMutableArray arrayWithObject:details];
    NSButton *replace = nil;
    if (mismatch) {
        [sheet addButton:@"Keep Old Key" role:MDSheetCancel response:NSAlertFirstButtonReturn];
        if (canSave) {
            confirmation = Field(@"Type the new fingerprint exactly", nil);
            confirmation.accessibilityLabel = @"New fingerprint, typed to confirm";
            confirmation.font = [NSFont monospacedSystemFontOfSize:NSFont.systemFontSize weight:NSFontWeightRegular];
            MDSetTypedOnly(confirmation);
            NSTextField *hint = MDNote(@"Type the new fingerprint yourself, as the host’s owner reads it to you — pasting isn’t accepted here. You’ll review the host again before connecting.");
            [content addObject:MDForm(@[@[@"Confirm", confirmation], @[NSNull.null, hint]])];
            replace = [sheet addButton:@"Replace Key" role:MDSheetDestructive response:NSAlertSecondButtonReturn];
            replace.enabled = NO;
            MDHostsBook *book = _book;
            __weak NSButton *weakReplace = replace;
            observer = [NSNotificationCenter.defaultCenter addObserverForName:NSControlTextDidChangeNotification object:confirmation queue:nil
                usingBlock:^(NSNotification *note) { weakReplace.enabled = [book canConfirmReview:review fingerprint:((NSTextField *)note.object).stringValue]; }];
            sheet.initialFirstResponder = confirmation;
        }
    } else {
        [sheet addButton:@"Cancel" role:MDSheetCancel response:NSAlertFirstButtonReturn];
        NSButton *save = [sheet addButton:@"Save Host" role:MDSheetOther response:NSAlertThirdButtonReturn];
        save.enabled = canSave;
        if (review.cachedDetailsMayBeOutdated)
            [content addObject:MDNote(@"Saved host details may be out of date until sync completes.")];
        if (!canSave) [content addObject:MDNote(@"Saving requires a synced, writable host list.")];
        [sheet addButton:@"Connect" role:MDSheetAction response:NSAlertSecondButtonReturn];
    }
    NSStackView *body = MDColumn(content, MDGroupSpacing);
    if (confirmation) MDAlignForms(@[details, content[1]]);
    sheet.accessory = body;
    [sheet beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
        if (observer) [NSNotificationCenter.defaultCenter removeObserver:observer];
        if (self.closing || generation != self->_generation) return;
        if (mismatch ? response == NSAlertSecondButtonReturn && canSave : response == NSAlertThirdButtonReturn && canSave) {
            NSString *value = confirmation.stringValue;
            if (mismatch && ![self->_book canConfirmReview:review fingerprint:value]) {
                [self note:@"The saved key was kept. Replacing it needs the exact new fingerprint." kind:MDStatusError]; return;
            }
            [self run:^id(MDHostsWorker *worker) { return [worker saveReview:review confirmation:value]; }
                done:^(NSString *message) { [self noteResult:message success:mismatch ? @"Key replaced. Review the host again to connect." : @"Host saved."]; }];
        } else if (!mismatch && response == NSAlertSecondButtonReturn) [self startLaunch:review];
    }];
}
- (void)startLaunch:(MDHostReview *)review {
    if (_launched || _busy) return;
    [self run:^id(MDHostsWorker *worker) {
        NSString *error = nil;
        NSMutableData *config = [NSMutableData dataWithLength:sizeof(MdManagedLaunch)];
        return [worker launchConfig:config.mutableBytes review:review error:&error] ? config : (id)error;
    } done:^(id value) {
        if (![value isKindOfClass:NSData.class]) { [self note:value ?: @"Connection unavailable." kind:MDStatusError]; return; }
        NSData *data = value; const MdManagedLaunch *config = data.bytes;
        self->_launched = YES; self->_phase = 0; self->_diagnosticText = nil;
        self->_control.title = @"Cancel Connection";
        [self note:nil kind:MDStatusNone];
        [self showConnection:MDHostLaunchText(0, 0) kind:MDStatusWorking];
        NSString *owner = self->_book.owner, *key = review.key;
        __weak MDHostsPage *weakSelf = self;
        NSUInteger launchGeneration = ++self->_launchGeneration;
        self->_launch = [[MDHostsLaunch alloc] initWithUpdate:^(MdLaunchMessage message) {
            [weakSelf progress:message key:key owner:owner generation:launchGeneration];
        }];
        [self->_launch start:config manager:nil bundle:nil path:nil];
        [self render];
    }];
}
- (void)progress:(MdLaunchMessage)m key:(NSString *)key owner:(NSString *)owner generation:(NSUInteger)generation {
    if (self.closing || !_launch || generation != _launchGeneration) return;
    if (m >= MD_LAUNCH_RELAY_AUTH && m <= MD_LAUNCH_RELAY_REJECTED) {
        NSString *reason = MDHostLaunchDiagnostic(m);
        if (reason.length) {
            _diagnosticText = _diagnosticText.length ? [@[_diagnosticText, reason] componentsJoinedByString:@" "] : reason;
            [self showConnection:MDHostLaunchText(_phase, _phase) kind:_connection.kind];
        }
        return;
    }
    NSString *phase = MDHostLaunchText(m, _phase);
    if (m == MD_LAUNCH_CONNECTED || m == MD_LAUNCH_FAILED || md_managed_launch_signer_failed(m)) {
        MdRecentOutcome outcome = MDHostLaunchOutcome(m, _phase);
        dispatch_async(_queue, ^{ @autoreleasepool {
            if (!self.closing) { [self->_worker recordKey:key owner:owner outcome:outcome]; [self signalChanged]; }
        } });
    }
    MDStatusKind kind = MDStatusWorking;
    if (m == MD_LAUNCH_CONNECTED || m == MD_LAUNCH_RETRYING) {
        _control.title = @"Disconnect"; _diagnosticText = nil;
        kind = m == MD_LAUNCH_CONNECTED ? MDStatusOK : MDStatusWorking;
    } else if (m >= MD_LAUNCH_FAILED) {
        _launched = NO; [_launch close:nil]; _launch = nil;
        if (m != MD_LAUNCH_FAILED) _diagnosticText = nil;
        kind = m == MD_LAUNCH_FAILED || m == MD_LAUNCH_VERSION_MISMATCH ||
            md_managed_launch_signer_failed(m) ? MDStatusError : MDStatusInfo;
    }
    [self showConnection:phase kind:kind];
    if (m <= MD_LAUNCH_CONNECTED) _phase = m;
    [self render];
}
- (void)control:(id)sender { (void)sender; [_launch control]; }
- (void)edit:(id)sender {
    (void)sender;
    NSDictionary *row = self.selected;
    NSWindow *window = self.sheetWindow;
    if (![self canPerform:_cmd] || !window) return;
    MDHostsBook *book = _book;
    NSUInteger generation = _generation;
    NSString *key = row[@"key"];
    MDSheet *sheet = [[MDSheet alloc] initWithTitle:[NSString stringWithFormat:@"Edit “%@”", MDHostBoundText(row[@"title"], 64)]
        message:@"The label, notes and tags are stored encrypted in your address book." width:520];
    NSTextField *label = Field(@"Name shown in your host list", row[@"label"]), *notes = Field(@"Optional", row[@"notes"]);
    label.accessibilityLabel = @"Label"; notes.accessibilityLabel = @"Notes";
    NSTextField *newTag = Field(@"Add a new tag (optional)", nil); newTag.accessibilityLabel = @"New tag";
    NSButton *favorite = [NSButton checkboxWithTitle:@"Favorite — show first in Quick Connect" target:nil action:NULL];
    favorite.state = [row[@"favorite"] boolValue] ? NSControlStateValueOn : NSControlStateValueOff;
    MDHostChoices *choices = [[MDHostChoices alloc] initWithRows:book.tags importing:NO selected:[NSSet setWithArray:row[@"tagIDs"] ?: @[]]];
    NSMutableArray *form = [NSMutableArray arrayWithArray:@[@[@"Label", label], @[@"Notes", notes], @[NSNull.null, favorite]]];
    if (book.tags.count) [form addObject:@[@"Tags", choices.view]];
    [form addObject:@[book.tags.count ? NSNull.null : @"Tags", newTag]];
    sheet.accessory = MDForm(form);
    sheet.initialFirstResponder = label;
    [sheet addButton:@"Remove Host…" role:MDSheetDestructive response:NSAlertThirdButtonReturn];
    [sheet addButton:@"Cancel" role:MDSheetCancel response:NSAlertFirstButtonReturn];
    [sheet addButton:@"Save" role:MDSheetDefault response:NSAlertSecondButtonReturn];
    [sheet beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
        if (self.closing || generation != self->_generation || response == NSAlertFirstButtonReturn) return;
        void (^edit)(BOOL) = ^(BOOL remove) {
            NSString *name = label.stringValue, *memo = notes.stringValue, *tag = MDHostTrim(newTag.stringValue);
            BOOL fav = favorite.state == NSControlStateValueOn;
            NSSet *membership = [choices keys];
            [self run:^id(MDHostsWorker *worker) {
                return [worker editKey:key book:book label:name notes:memo favorite:fav tagIDs:membership newTag:tag remove:remove];
            } done:^(NSString *message) { [self noteResult:message success:remove ? @"Host removed." : @"Host updated."]; }];
        };
        if (response == NSAlertSecondButtonReturn) edit(NO);
        else if (response == NSAlertThirdButtonReturn && self.sheetWindow) {
            NSAlert *remove = MDAlert([NSString stringWithFormat:@"Remove “%@” from Your Hosts?", MDHostBoundText(row[@"title"], 64)],
                @"This removes the saved host, its notes and its tags from your address book. It doesn’t revoke any access the host has given you.");
            MDAlertDestructive(remove, @"Remove Host");
            [remove beginSheetModalForWindow:self.sheetWindow completionHandler:^(NSModalResponse confirm) {
                if (confirm == NSAlertSecondButtonReturn && generation == self->_generation && !self.closing) edit(YES);
            }];
        }
    }];
}
- (NSDictionary *)selectedIssue {
    NSString *coordinate = _issues.selectedItem.representedObject;
    for (NSDictionary *entry in _book.issues) if ([entry[@"coordinate"] isEqual:coordinate]) return entry;
    return nil;
}
- (void)issueSelection:(id)sender {
    (void)sender;
    NSDictionary *entry = [self selectedIssue];
    BOOL conflict = [entry[@"conflict"] boolValue], retry = [entry[@"retry"] boolValue];
    _issue.title = retry ? @"Retry Pending Edit" : @"Review Conflict…";
    _issue.enabled = !_busy && [entry[@"ready"] boolValue] && (conflict || retry);
}
- (void)handleIssue:(id)sender {
    (void)sender;
    NSDictionary *entry = [self selectedIssue];
    NSString *coordinate = entry[@"coordinate"];
    MDHostsBook *book = _book;
    if (_busy || !coordinate || ![entry[@"ready"] boolValue]) return;
    if ([entry[@"retry"] boolValue]) {
        [self run:^id(MDHostsWorker *worker) { return [worker retryIssue:coordinate book:book]; }
            done:^(NSString *message) { [self noteResult:message success:@"Pending edit synced."]; }];
        return;
    }
    [self run:^id(MDHostsWorker *worker) { (void)worker; return [book conflictText:coordinate]; }
        done:^(NSString *text) {
        if (!text || !self.sheetWindow) return;
        NSWindow *window = self.sheetWindow;
        if (window.attachedSheet) return;
        MDSheet *sheet = [[MDSheet alloc] initWithTitle:@"Resolve a Sync Conflict"
            message:@"Your edit and a newer version from another device changed the same part of your address book. "
                    @"Compare them, then keep the newer version or reapply your edit on top of it." width:600];
        NSScrollView *scroll = [NSScrollView new];
        scroll.hasVerticalScroller = YES; scroll.autohidesScrollers = YES; scroll.borderType = NSBezelBorder;
        NSTextView *display = [NSTextView new];
        display.editable = NO; display.selectable = YES; display.richText = NO;
        display.horizontallyResizable = NO; display.verticallyResizable = YES;
        display.autoresizingMask = NSViewWidthSizable;
        display.textContainer.widthTracksTextView = YES;
        display.textContainerInset = NSMakeSize(6, 6);
        display.font = [NSFont monospacedSystemFontOfSize:NSFont.smallSystemFontSize weight:NSFontWeightRegular];
        display.textColor = NSColor.textColor; display.backgroundColor = NSColor.textBackgroundColor;
        display.string = MDHostBoundText(text, 65536);
        display.accessibilityLabel = @"Both versions";
        scroll.documentView = display;
        [scroll.heightAnchor constraintEqualToConstant:240].active = YES;
        sheet.accessory = scroll;
        [sheet addButton:@"Cancel" role:MDSheetCancel response:NSAlertFirstButtonReturn];
        [sheet addButton:@"Keep Newer Version" role:MDSheetAction response:NSAlertSecondButtonReturn];
        [sheet addButton:@"Reapply My Edit" role:MDSheetAction response:NSAlertThirdButtonReturn];
        [sheet beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
            if (self.closing || (response != NSAlertSecondButtonReturn && response != NSAlertThirdButtonReturn)) return;
            [self run:^id(MDHostsWorker *worker) { return [worker resolveIssue:coordinate book:book reapply:response == NSAlertThirdButtonReturn]; }
                done:^(NSString *message) { [self noteResult:message success:@"Conflict resolved."]; }];
        }];
    }];
}
- (void)importHosts:(id)sender {
    (void)sender;
    if (![self begin:_cmd] || !self.sheetWindow) return;
    MDHostsBook *book = _book;
    NSUInteger generation = _generation;
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.canChooseDirectories = NO; panel.allowsMultipleSelection = NO;
    panel.message = @"Choose a metadesk-hosts/1 file exported from Metadesk.";
    panel.prompt = @"Review";
    [panel beginSheetModalForWindow:self.sheetWindow completionHandler:^(NSModalResponse response) {
        if (response != NSModalResponseOK || self.closing || generation != self->_generation) return;
        NSURL *url = panel.URL;
        [self run:^id(MDHostsWorker *worker) { return [worker readImport:url book:book]; }
            done:^(NSArray *rows) {
            if (!rows.count) { [self note:rows ? @"That file has no hosts you haven’t already saved." : @"That file isn’t a metadesk-hosts/1 hosts file, or it couldn’t be read." kind:rows ? MDStatusInfo : MDStatusError]; return; }
            [self reviewImport:rows book:book];
        }];
    }];
}
- (void)reviewImport:(NSArray *)rows book:(MDHostsBook *)book {
    NSWindow *window = self.sheetWindow;
    if (!window || window.attachedSheet) return;
    MDSheet *sheet = [[MDSheet alloc] initWithTitle:@"Import Hosts"
        message:@"Choose only hosts whose fingerprints you recognize. NIP-05 names in a file aren’t verified, and hosts you’ve already saved won’t change."
          width:560];
    MDHostChoices *choices = [[MDHostChoices alloc] initWithRows:rows importing:YES selected:[NSSet set]];
    sheet.accessory = choices.view;
    [sheet addButton:@"Cancel" role:MDSheetCancel response:NSAlertFirstButtonReturn];
    NSButton *importButton = [sheet addButton:@"Import Selected" role:MDSheetAction response:NSAlertSecondButtonReturn];
    importButton.enabled = NO;
    __weak MDHostChoices *weakChoices = choices; __weak NSButton *weakImport = importButton;
    choices.changed = ^{ weakImport.enabled = weakChoices.keys.count != 0; };
    [sheet beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
        if (response != NSAlertSecondButtonReturn || self.closing) return;
        NSSet *keys = choices.keys;
        if (!keys.count) return;
        [self run:^id(MDHostsWorker *worker) { return [worker applyImport:rows selected:keys book:book]; }
            done:^(NSString *message) { [self noteResult:message success:keys.count == 1 ? @"1 host imported." : [NSString stringWithFormat:@"%lu hosts imported.", (unsigned long)keys.count]]; }];
    }];
}
- (void)exportHosts:(id)sender {
    (void)sender;
    if (![self begin:_cmd] || !self.sheetWindow) return;
    MDHostsBook *book = _book;
    NSUInteger generation = _generation;
    NSAlert *alert = MDAlert(@"Export Hosts as Plain Text?",
        @"Anyone who can read the file will see your hosts’ public keys, labels and notes. It doesn’t contain anything that lets someone connect, and no access grants.");
    MDAlertConfirm(alert, @"Export…");
    [alert beginSheetModalForWindow:self.sheetWindow completionHandler:^(NSModalResponse response) {
        if (response != NSAlertFirstButtonReturn || self.closing || generation != self->_generation || !self.sheetWindow) return;
        NSSavePanel *panel = [NSSavePanel savePanel]; panel.nameFieldStringValue = @"metadesk-hosts.json";
        panel.allowedContentTypes = @[UTTypeJSON];
        panel.message = @"The export is plain text.";
        [panel beginSheetModalForWindow:self.sheetWindow completionHandler:^(NSModalResponse selected) {
            if (selected != NSModalResponseOK || self.closing || generation != self->_generation) return;
            NSURL *url = panel.URL;
            [self run:^id(MDHostsWorker *worker) { return [worker exportBook:book to:url]; }
                done:^(NSString *message) { [self note:message kind:[message isEqual:@"Plaintext address book exported."] ? MDStatusOK : MDStatusError]; }];
        }];
    }];
}
@end
