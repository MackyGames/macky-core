// AppKit side of the dev console: View > "Consola de desarrollo" and the floating NSPanel.
// Main thread only. The panel polls (hooks.poll) 3 times per second while it is visible and does
// nothing while hidden.
#import <AppKit/AppKit.h>

#include "../appkit_menus.h"
#include "macky/dev_console.hpp"

using macky::devconsole::FormatCounters;
using macky::devconsole::FormatSnapshot;
using macky::devconsole::LineMatchesFilter;
using macky::devconsole::ui::PanelHooks;

@interface MackyDevConsoleController : NSObject
- (instancetype)initWithHooks:(const PanelHooks&)hooks;
- (void)toggle:(id)sender;
- (void)copyLog:(id)sender;
- (void)copyPending:(id)sender;
- (void)filterChanged:(id)sender;
- (void)budgetChanged:(id)sender;
- (void)refresh;
@end

@implementation MackyDevConsoleController {
    PanelHooks _hooks;
    NSPanel* _panel;
    NSTextField* _status;
    NSTextField* _counters;
    NSPopUpButton* _budget;
    NSSearchField* _filter;
    NSSegmentedControl* _mode;
    NSTabViewItem* _pendingTab;
    NSTextView* _pendingView;
    NSTextField* _pendingEmpty;
    NSString* _pendingShown;
    NSTextView* _logView;
    NSScrollView* _scroll;
    NSTimer* _timer;
    NSMutableArray<NSString*>* _lines;
    uint64_t _seen;
}

- (instancetype)initWithHooks:(const PanelHooks&)hooks {
    if ((self = [super init])) {
        _hooks = hooks;
        _lines = [NSMutableArray array];
        _seen = 0;
        [self buildPanel];
    }
    return self;
}

static NSTextView* MakeTextView(NSFont* mono) {
    NSTextView* v = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 600, 300)];
    v.editable = NO;
    v.font = mono;
    v.textColor = NSColor.textColor;
    v.backgroundColor = NSColor.textBackgroundColor;
    v.autoresizingMask = NSViewWidthSizable;
    v.verticallyResizable = YES;
    v.horizontallyResizable = NO;
    v.textContainer.widthTracksTextView = YES;
    return v;
}

static NSScrollView* MakeScroll(NSView* doc) {
    NSScrollView* sv = [[NSScrollView alloc] init];
    sv.hasVerticalScroller = YES;
    sv.borderType = NSBezelBorder;
    sv.translatesAutoresizingMaskIntoConstraints = NO;
    sv.documentView = doc;
    return sv;
}

// Layout, top to bottom: status (left) and bridge counters (right); frame budget; then two tabs.
// "Log": filter field + All / Pending and errors, right above the text they filter, and Copy log.
// "Pending": the unique list, most frequent first, with its own Copy button.
- (void)buildPanel {
    NSRect frame = NSMakeRect(80, 120, 720, 640);
    _panel = [[NSPanel alloc] initWithContentRect:frame
                                        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                   NSWindowStyleMaskResizable | NSWindowStyleMaskUtilityWindow)
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
    _panel.title = [NSString stringWithUTF8String:_hooks.title.c_str()];
    _panel.floatingPanel = YES;
    _panel.level = NSFloatingWindowLevel;
    _panel.hidesOnDeactivate = NO;
    _panel.releasedWhenClosed = NO;
    _panel.becomesKeyOnlyIfNeeded = YES;
    _panel.minSize = NSMakeSize(520, 420);
    NSView* content = _panel.contentView;
    NSFont* mono = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];

    _status = [NSTextField labelWithString:@""];
    _status.font = mono;
    _status.maximumNumberOfLines = 0;
    _status.selectable = YES;
    [_status setContentCompressionResistancePriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationHorizontal];
    _counters = [NSTextField labelWithString:@""];
    _counters.font = mono;
    _counters.maximumNumberOfLines = 0;
    _counters.selectable = YES;
    _counters.textColor = NSColor.secondaryLabelColor;
    _counters.hidden = YES;  // collapses until a bridge publishes something
    _counters.alignment = NSTextAlignmentLeft;
    NSStackView* top = [NSStackView stackViewWithViews:@[_status, _counters]];
    top.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    top.alignment = NSLayoutAttributeTop;
    top.spacing = 24;
    top.distribution = NSStackViewDistributionGravityAreas;

    // Frame budget: Auto follows the display, but a ProMotion screen would call every 60 fps frame a hitch.
    NSTextField* budgetLabel = [NSTextField labelWithString:MackyNS(macky::L("macky.devconsole.label.budget"))];
    budgetLabel.font = [NSFont systemFontOfSize:11];
    _budget = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    _budget.controlSize = NSControlSizeSmall;
    _budget.font = [NSFont systemFontOfSize:11];
    const double hz = macky::devconsole::ui::MainDisplayRefreshHz();
    [_budget addItemWithTitle:MackyNS(macky::L("macky.devconsole.budget.auto", {static_cast<long long>(hz > 1 ? hz + 0.5 : 60)}))];
    for (NSNumber* n in @[@30, @60, @90, @120]) [_budget addItemWithTitle:[NSString stringWithFormat:@"%@ Hz", n]];
    _budget.target = self;
    _budget.action = @selector(budgetChanged:);
    NSStackView* budgetRow = [NSStackView stackViewWithViews:@[budgetLabel, _budget]];
    budgetRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    budgetRow.spacing = 6;

    // Log tab
    _filter = [[NSSearchField alloc] init];
    _filter.placeholderString = MackyNS(macky::L("macky.devconsole.log.filter_placeholder"));
    _filter.sendsSearchStringImmediately = YES;
    _filter.target = self;
    _filter.action = @selector(filterChanged:);
    _filter.controlSize = NSControlSizeSmall;
    _mode = [NSSegmentedControl segmentedControlWithLabels:@[MackyNS(macky::L("macky.devconsole.log.mode_all")),
                                                             MackyNS(macky::L("macky.devconsole.log.mode_pending"))]
                                              trackingMode:NSSegmentSwitchTrackingSelectOne
                                                    target:self action:@selector(filterChanged:)];
    _mode.selectedSegment = 0;
    _mode.controlSize = NSControlSizeSmall;
    NSButton* copy = [NSButton buttonWithTitle:MackyNS(macky::L("macky.devconsole.copy_log")) target:self action:@selector(copyLog:)];
    NSStackView* logBar = [NSStackView stackViewWithViews:@[_filter, _mode, copy]];
    logBar.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    logBar.spacing = 8;
    [_filter setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    _logView = MakeTextView(mono);
    _scroll = MakeScroll(_logView);
    NSView* logPage = [[NSView alloc] init];
    logBar.translatesAutoresizingMaskIntoConstraints = NO;
    [logPage addSubview:logBar];
    [logPage addSubview:_scroll];

    // Pending tab
    NSButton* copyPending = [NSButton buttonWithTitle:MackyNS(macky::L("macky.devconsole.pending.copy")) target:self action:@selector(copyPending:)];
    copyPending.translatesAutoresizingMaskIntoConstraints = NO;
    _pendingView = MakeTextView(mono);
    NSScrollView* pendingScroll = MakeScroll(_pendingView);
    _pendingEmpty = [NSTextField labelWithString:MackyNS(macky::L("macky.devconsole.pending.empty"))];
    _pendingEmpty.textColor = NSColor.secondaryLabelColor;
    _pendingEmpty.translatesAutoresizingMaskIntoConstraints = NO;
    NSView* pendingPage = [[NSView alloc] init];
    [pendingPage addSubview:pendingScroll];
    [pendingPage addSubview:_pendingEmpty];
    [pendingPage addSubview:copyPending];

    NSTabView* tabs = [[NSTabView alloc] init];
    tabs.translatesAutoresizingMaskIntoConstraints = NO;
    NSTabViewItem* logTab = [[NSTabViewItem alloc] initWithIdentifier:@"log"];
    logTab.label = MackyNS(macky::L("macky.devconsole.tab.log"));
    logTab.view = logPage;
    _pendingTab = [[NSTabViewItem alloc] initWithIdentifier:@"pending"];
    _pendingTab.label = MackyNS(macky::L("macky.devconsole.tab.pending", {0ll}));
    _pendingTab.view = pendingPage;
    [tabs addTabViewItem:logTab];
    [tabs addTabViewItem:_pendingTab];

    top.translatesAutoresizingMaskIntoConstraints = NO;
    budgetRow.translatesAutoresizingMaskIntoConstraints = NO;
    [content addSubview:top];
    [content addSubview:budgetRow];
    [content addSubview:tabs];
    const CGFloat m = 12;
    [NSLayoutConstraint activateConstraints:@[
        [top.topAnchor constraintEqualToAnchor:content.topAnchor constant:m],
        [top.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:m],
        [top.trailingAnchor constraintLessThanOrEqualToAnchor:content.trailingAnchor constant:-m],
        [budgetRow.topAnchor constraintEqualToAnchor:top.bottomAnchor constant:8],
        [budgetRow.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:m],
        [tabs.topAnchor constraintEqualToAnchor:budgetRow.bottomAnchor constant:8],
        [tabs.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:m],
        [tabs.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-m],
        [tabs.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-m],
        // log page
        [logBar.topAnchor constraintEqualToAnchor:logPage.topAnchor constant:8],
        [logBar.leadingAnchor constraintEqualToAnchor:logPage.leadingAnchor constant:8],
        [logBar.trailingAnchor constraintEqualToAnchor:logPage.trailingAnchor constant:-8],
        [_scroll.topAnchor constraintEqualToAnchor:logBar.bottomAnchor constant:8],
        [_scroll.leadingAnchor constraintEqualToAnchor:logPage.leadingAnchor constant:8],
        [_scroll.trailingAnchor constraintEqualToAnchor:logPage.trailingAnchor constant:-8],
        [_scroll.bottomAnchor constraintEqualToAnchor:logPage.bottomAnchor constant:-8],
        // pending page
        [pendingScroll.topAnchor constraintEqualToAnchor:pendingPage.topAnchor constant:8],
        [pendingScroll.leadingAnchor constraintEqualToAnchor:pendingPage.leadingAnchor constant:8],
        [pendingScroll.trailingAnchor constraintEqualToAnchor:pendingPage.trailingAnchor constant:-8],
        [pendingScroll.bottomAnchor constraintEqualToAnchor:copyPending.topAnchor constant:-8],
        [copyPending.trailingAnchor constraintEqualToAnchor:pendingPage.trailingAnchor constant:-8],
        [copyPending.bottomAnchor constraintEqualToAnchor:pendingPage.bottomAnchor constant:-8],
        [_pendingEmpty.centerXAnchor constraintEqualToAnchor:pendingScroll.centerXAnchor],
        [_pendingEmpty.centerYAnchor constraintEqualToAnchor:pendingScroll.centerYAnchor],
    ]];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(windowClosed:)
                                                 name:NSWindowWillCloseNotification object:_panel];
}

- (void)toggle:(id)sender;
- (void)copyLog:(id)sender;
- (void)copyPending:(id)sender;
- (void)filterChanged:(id)sender;
- (void)budgetChanged:(id)sender;
- (void)refresh;
@end

@implementation MackyDevConsoleController {
    PanelHooks _hooks;
    NSPanel* _panel;
    NSTextField* _status;
    NSTextField* _counters;
    NSPopUpButton* _budget;
    NSSearchField* _filter;
    NSSegmentedControl* _mode;
    NSTabViewItem* _pendingTab;
    NSTextView* _pendingView;
    NSTextField* _pendingEmpty;
    NSString* _pendingShown;
    NSTextView* _logView;
    NSScrollView* _scroll;
    NSTimer* _timer;
    NSMutableArray<NSString*>* _lines;
    uint64_t _seen;
}

- (instancetype)initWithHooks:(const PanelHooks&)hooks {
    if ((self = [super init])) {
        _hooks = hooks;
        _lines = [NSMutableArray array];
        _seen = 0;
        [self buildPanel];
    }
    return self;
}

- (void)buildPanel {
    NSRect frame = NSMakeRect(80, 120, 640, 520);
    _panel = [[NSPanel alloc] initWithContentRect:frame
                                        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                   NSWindowStyleMaskResizable | NSWindowStyleMaskUtilityWindow)
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
    _panel.title = [NSString stringWithUTF8String:_hooks.title.c_str()];
    _panel.floatingPanel = YES;
    _panel.level = NSFloatingWindowLevel;
    _panel.hidesOnDeactivate = NO;
    _panel.releasedWhenClosed = NO;
    _panel.becomesKeyOnlyIfNeeded = YES;
    _panel.minSize = NSMakeSize(420, 320);
    NSView* content = _panel.contentView;
    NSFont* mono = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];

    _status = [NSTextField labelWithString:@""];
    _status.font = mono;
    _status.maximumNumberOfLines = 0;
    _status.translatesAutoresizingMaskIntoConstraints = NO;
    _status.selectable = YES;

    NSButton* copy = [NSButton buttonWithTitle:MackyNS(macky::L("macky.devconsole.copy_log")) target:self action:@selector(copyLog:)];
    copy.translatesAutoresizingMaskIntoConstraints = NO;

    _scroll = [[NSScrollView alloc] init];
    _scroll.hasVerticalScroller = YES;
    _scroll.borderType = NSBezelBorder;
    _scroll.translatesAutoresizingMaskIntoConstraints = NO;
    _logView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 600, 300)];
    _logView.editable = NO;
    _logView.font = mono;
    _logView.textColor = NSColor.textColor;
    _logView.backgroundColor = NSColor.textBackgroundColor;
    _logView.autoresizingMask = NSViewWidthSizable;
    _logView.verticallyResizable = YES;
    _logView.horizontallyResizable = NO;
    _logView.textContainer.widthTracksTextView = YES;
    _scroll.documentView = _logView;

    [content addSubview:_status];
    [content addSubview:copy];
    [content addSubview:_scroll];
    const CGFloat m = 12;
    [NSLayoutConstraint activateConstraints:@[
        [_status.topAnchor constraintEqualToAnchor:content.topAnchor constant:m],
        [_status.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:m],
        [_status.trailingAnchor constraintLessThanOrEqualToAnchor:content.trailingAnchor constant:-m],
        [_scroll.topAnchor constraintEqualToAnchor:_status.bottomAnchor constant:m],
        [_scroll.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:m],
        [_scroll.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-m],
        [_scroll.bottomAnchor constraintEqualToAnchor:copy.topAnchor constant:-8],
        [copy.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-m],
        [copy.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-m],
    ]];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(windowClosed:)
                                                 name:NSWindowWillCloseNotification object:_panel];
}

- (void)toggle:(id)sender {
    if (_panel.visible) {
        [_panel orderOut:nil];
        [self stopTimer];
    } else {
        [self refresh];
        [_panel orderFront:nil];
        [self startTimer];
    }
}

- (void)windowClosed:(NSNotification*)n { [self stopTimer]; }

- (void)startTimer {
    if (_timer) return;
    _timer = [NSTimer timerWithTimeInterval:0.33 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    // Common modes: it keeps firing while the game's event pump or a menu tracks events.
    [[NSRunLoop mainRunLoop] addTimer:_timer forMode:NSRunLoopCommonModes];
}

- (void)stopTimer {
    [_timer invalidate];
    _timer = nil;
}

- (void)tick:(NSTimer*)t { [self refresh]; }

- (BOOL)logLineShown:(NSString*)line {
    const std::string text = _filter.stringValue.UTF8String ?: "";
    return LineMatchesFilter(line.UTF8String ?: "", text, _mode.selectedSegment == 1);
}

// Rebuilds the visible log from the stored lines through the current filter.
- (void)renderLogKeepingBottom:(BOOL)keepBottom {
    NSMutableArray<NSString*>* shown = [NSMutableArray array];
    for (NSString* l in _lines)
        if ([self logLineShown:l]) [shown addObject:l];
    _logView.string = [shown componentsJoinedByString:@"\n"];
    if (keepBottom) [_logView scrollRangeToVisible:NSMakeRange(_logView.string.length, 0)];
}

- (void)refreshPending {
    if (!_hooks.log) return;
    const std::vector<macky::devconsole::PendingEntry> list = _hooks.log->Pending();
    NSMutableString* text = [NSMutableString string];
    for (const auto& e : list)
        [text appendFormat:@"%6llu×  %@\n", (unsigned long long)e.count, [NSString stringWithUTF8String:e.text.c_str()] ?: @"?"];
    if (![text isEqualToString:_pendingShown ?: @""]) {
        _pendingShown = [text copy];
        _pendingView.string = text;
        _pendingTab.label = MackyNS(macky::L("macky.devconsole.tab.pending", {static_cast<long long>(list.size())}));
    }
    _pendingEmpty.hidden = !list.empty();
}

- (void)refresh {
    if (_hooks.poll) {
        const macky::devconsole::Snapshot snap = _hooks.poll();
        _status.stringValue = [NSString stringWithUTF8String:FormatSnapshot(snap).c_str()];
        const std::string counters = FormatCounters(snap.counters);
        _counters.hidden = counters.empty();
        if (!counters.empty()) _counters.stringValue = [NSString stringWithUTF8String:counters.c_str()];
    }
    if (!_hooks.log) return;
    [self refreshPending];
    uint64_t total = 0;
    const std::vector<std::string> fresh = _hooks.log->LinesSince(_seen, &total);
    _seen = total;
    if (fresh.empty()) return;
    for (const std::string& l : fresh) {
        NSString* s = [[NSString alloc] initWithBytes:l.data() length:l.size() encoding:NSUTF8StringEncoding];
        [_lines addObject:s ?: [[NSString alloc] initWithBytes:l.data() length:l.size() encoding:NSISOLatin1StringEncoding]];
    }
    while (_lines.count > 1000) [_lines removeObjectAtIndex:0];
    const NSRect vis = _scroll.contentView.documentVisibleRect;
    const bool atBottom = NSMaxY(vis) >= NSHeight(_logView.frame) - 24.0;
    [self renderLogKeepingBottom:atBottom];
}

- (void)filterChanged:(id)sender { [self renderLogKeepingBottom:YES]; }

- (void)budgetChanged:(id)sender {
    const NSInteger i = _budget.indexOfSelectedItem;
    const double hz[] = {0, 30, 60, 90, 120};
    macky::devconsole::SetFrameBudgetMs(i > 0 && i < 5 ? 1000.0 / hz[i] : 0.0);
}

- (void)copyLog:(id)sender {
    NSPasteboard* pb = NSPasteboard.generalPasteboard;
    [pb clearContents];
    [pb setString:_logView.string forType:NSPasteboardTypeString];  // what the filter shows
}

- (void)copyPending:(id)sender {
    if (!_hooks.log) return;
    NSPasteboard* pb = NSPasteboard.generalPasteboard;
    [pb clearContents];
    [pb setString:[NSString stringWithUTF8String:_hooks.log->PendingForCopy().c_str()] ?: @"" forType:NSPasteboardTypeString];
}

- (NSString*)debugStatusText { return _status.stringValue; }

@end

namespace macky::devconsole::ui {

static MackyDevConsoleController* g_controller = nil;

void InstallMenuAndPanel(const PanelHooks& hooks) {
    @autoreleasepool {
        g_controller = [[MackyDevConsoleController alloc] initWithHooks:hooks];
        NSMenu* view = MackyViewMenu();
        if (view.numberOfItems > 0) [view addItem:[NSMenuItem separatorItem]];
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:MackyNS(macky::L("macky.devconsole.menu_item"))
                                                      action:@selector(toggle:)
                                               keyEquivalent:@"d"];
        item.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
        item.target = g_controller;
        [view addItem:item];
    }
}

double MainDisplayRefreshHz() {
    NSScreen* sc = NSScreen.mainScreen;
    const NSInteger fps = sc ? sc.maximumFramesPerSecond : 0;
    return fps > 0 ? static_cast<double>(fps) : 0.0;
}

}  // namespace macky::devconsole::ui
