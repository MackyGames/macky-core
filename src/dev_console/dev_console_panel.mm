// AppKit side of the dev console: View > "Consola de desarrollo" and the floating NSPanel.
// Main thread only. The panel polls (hooks.poll) 3 times per second while it is visible and does
// nothing while hidden.
//
// Layout, top to bottom (most important first): status and frame time; frame budget; counters
// grouped by prefix; then a split view with the pending list above the log. Filters sit right above
// the list they filter, with a visible way to clear them and a line saying a filter is on
// (KB web-patterns/data-tables#filtering-and-search); every empty list says what it is and why it
// is empty (web-patterns/feedback-states#empty-states-content); text wraps instead of truncating
// and every row has the same height (web-patterns/data-tables#density-row-size-and-visual-appearance).
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#import <AppKit/AppKit.h>

#include "../appkit_menus.h"
#include "macky/dev_console.hpp"

#include <algorithm>

using macky::devconsole::FormatCounters;
using macky::devconsole::FormatSnapshot;
using macky::devconsole::LineMatchesFilter;
using macky::devconsole::ui::PanelHooks;

namespace {

constexpr NSUInteger kMaxShownLines = 1000;

NSTextView* MakeTextView(NSFont* mono) {
    NSTextView* v = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 600, 200)];
    v.editable = NO;
    v.selectable = YES;
    v.font = mono;
    v.textColor = NSColor.textColor;
    v.backgroundColor = NSColor.textBackgroundColor;
    v.autoresizingMask = NSViewWidthSizable;
    v.verticallyResizable = YES;
    v.horizontallyResizable = NO;
    v.textContainer.widthTracksTextView = YES;  // wrap, never truncate
    return v;
}

NSScrollView* MakeScroll(NSView* doc) {
    NSScrollView* sv = [[NSScrollView alloc] init];
    sv.hasVerticalScroller = YES;
    sv.borderType = NSBezelBorder;
    sv.translatesAutoresizingMaskIntoConstraints = NO;
    sv.documentView = doc;
    return sv;
}

NSTextField* SectionTitle(NSString* text) {
    NSTextField* t = [NSTextField labelWithString:text];
    t.font = [NSFont boldSystemFontOfSize:NSFont.smallSystemFontSize];
    return t;
}

NSString* NS(const std::string& s) { return MackyNS(s); }

}  // namespace

// Empty state: a title that names the situation and a description of what fills the list.
@interface MackyEmptyState : NSStackView
@property(nonatomic, strong) NSTextField* titleLabel;
@property(nonatomic, strong) NSTextField* bodyLabel;
+ (instancetype)emptyStateWithTitle:(NSString*)title body:(NSString*)body;
@end

@implementation MackyEmptyState
+ (instancetype)emptyStateWithTitle:(NSString*)title body:(NSString*)body {
    NSTextField* t = [NSTextField labelWithString:title];
    t.font = [NSFont boldSystemFontOfSize:NSFont.systemFontSize];
    t.alignment = NSTextAlignmentCenter;
    NSTextField* b = [NSTextField wrappingLabelWithString:body];
    b.textColor = NSColor.secondaryLabelColor;
    b.alignment = NSTextAlignmentCenter;
    b.preferredMaxLayoutWidth = 360;
    MackyEmptyState* st = [[self alloc] initWithFrame:NSZeroRect];
    [st addArrangedSubview:t];
    [st addArrangedSubview:b];
    st.titleLabel = t;
    st.bodyLabel = b;
    st.orientation = NSUserInterfaceLayoutOrientationVertical;
    st.alignment = NSLayoutAttributeCenterX;
    st.spacing = 4;
    st.translatesAutoresizingMaskIntoConstraints = NO;
    return st;
}
@end

@interface MackyDevConsoleController : NSObject
- (instancetype)initWithHooks:(const PanelHooks&)hooks;
- (void)toggle:(id)sender;
@end

@implementation MackyDevConsoleController {
    PanelHooks _hooks;
    NSPanel* _panel;
    NSTextField* _status;
    NSPopUpButton* _budget;
    NSTextField* _counters;
    MackyEmptyState* _countersEmpty;
    // pending
    NSTextField* _pendingTitle;
    NSTextView* _pendingView;
    NSScrollView* _pendingScroll;
    MackyEmptyState* _pendingEmpty;
    NSButton* _copyPending;
    NSString* _pendingShown;
    // log
    NSSearchField* _filter;
    NSSegmentedControl* _mode;
    NSButton* _clearFilter;
    NSTextField* _filterInfo;
    NSTextView* _logView;
    NSScrollView* _logScroll;
    MackyEmptyState* _logEmpty;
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

- (NSView*)buildPendingPane:(NSFont*)mono {
    _pendingTitle = SectionTitle(NS(macky::L("macky.devconsole.pending.title", {0ll})));
    _copyPending = [NSButton buttonWithTitle:NS(macky::L("macky.devconsole.pending.copy"))
                                      target:self
                                      action:@selector(copyPending:)];
    _copyPending.controlSize = NSControlSizeSmall;
    _copyPending.enabled = NO;
    NSView* spacer = [[NSView alloc] init];
    [spacer setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStackView* bar = [NSStackView stackViewWithViews:@[_pendingTitle, spacer, _copyPending]];
    bar.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    bar.translatesAutoresizingMaskIntoConstraints = NO;

    _pendingView = MakeTextView(mono);
    _pendingScroll = MakeScroll(_pendingView);
    _pendingEmpty = [MackyEmptyState emptyStateWithTitle:NS(macky::L("macky.devconsole.pending.empty_title"))
                                                    body:NS(macky::L("macky.devconsole.pending.empty_body"))];

    NSView* pane = [[NSView alloc] init];
    [pane addSubview:bar];
    [pane addSubview:_pendingScroll];
    [pane addSubview:_pendingEmpty];
    [NSLayoutConstraint activateConstraints:@[
        [bar.topAnchor constraintEqualToAnchor:pane.topAnchor],
        [bar.leadingAnchor constraintEqualToAnchor:pane.leadingAnchor],
        [bar.trailingAnchor constraintEqualToAnchor:pane.trailingAnchor],
        [_pendingScroll.topAnchor constraintEqualToAnchor:bar.bottomAnchor constant:6],
        [_pendingScroll.leadingAnchor constraintEqualToAnchor:pane.leadingAnchor],
        [_pendingScroll.trailingAnchor constraintEqualToAnchor:pane.trailingAnchor],
        [_pendingScroll.bottomAnchor constraintEqualToAnchor:pane.bottomAnchor constant:-6],
        [_pendingScroll.heightAnchor constraintGreaterThanOrEqualToConstant:60],
        [_pendingEmpty.centerXAnchor constraintEqualToAnchor:_pendingScroll.centerXAnchor],
        [_pendingEmpty.centerYAnchor constraintEqualToAnchor:_pendingScroll.centerYAnchor],
        [_pendingEmpty.widthAnchor constraintLessThanOrEqualToAnchor:_pendingScroll.widthAnchor constant:-24],
    ]];
    return pane;
}

// Bar: Log [filter text][All | Pending and errors][Clear filter][Copy log]; under it, "Filter on:
// n of m lines" while a filter is on. Four actions (the KB caps a toolbar at five).
- (NSView*)buildLogPane:(NSFont*)mono {
    NSTextField* title = SectionTitle(NS(macky::L("macky.devconsole.log.title")));
    _filter = [[NSSearchField alloc] init];
    _filter.placeholderString = NS(macky::L("macky.devconsole.log.filter_placeholder"));
    _filter.sendsSearchStringImmediately = YES;
    _filter.target = self;
    _filter.action = @selector(filterChanged:);
    _filter.controlSize = NSControlSizeSmall;
    _filter.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    [_filter setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [_filter.widthAnchor constraintGreaterThanOrEqualToConstant:160].active = YES;
    _mode = [NSSegmentedControl segmentedControlWithLabels:@[NS(macky::L("macky.devconsole.log.mode_all")),
                                                             NS(macky::L("macky.devconsole.log.mode_pending"))]
                                              trackingMode:NSSegmentSwitchTrackingSelectOne
                                                    target:self
                                                    action:@selector(filterChanged:)];
    _mode.selectedSegment = 0;
    _mode.controlSize = NSControlSizeSmall;
    _clearFilter = [NSButton buttonWithTitle:NS(macky::L("macky.devconsole.log.clear_filter"))
                                      target:self
                                      action:@selector(clearFilter:)];
    _clearFilter.controlSize = NSControlSizeSmall;
    _clearFilter.enabled = NO;
    NSButton* copy = [NSButton buttonWithTitle:NS(macky::L("macky.devconsole.copy_log")) target:self action:@selector(copyLog:)];
    copy.controlSize = NSControlSizeSmall;
    NSStackView* bar = [NSStackView stackViewWithViews:@[title, _filter, _mode, _clearFilter, copy]];
    bar.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    bar.spacing = 8;
    bar.translatesAutoresizingMaskIntoConstraints = NO;

    _filterInfo = [NSTextField labelWithString:@""];
    _filterInfo.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    _filterInfo.textColor = NSColor.controlAccentColor;
    _filterInfo.hidden = YES;
    _filterInfo.translatesAutoresizingMaskIntoConstraints = NO;

    _logView = MakeTextView(mono);
    _logScroll = MakeScroll(_logView);
    _logEmpty = [MackyEmptyState emptyStateWithTitle:@"" body:@""];

    NSView* pane = [[NSView alloc] init];
    [pane addSubview:bar];
    [pane addSubview:_filterInfo];
    [pane addSubview:_logScroll];
    [pane addSubview:_logEmpty];
    [NSLayoutConstraint activateConstraints:@[
        [bar.topAnchor constraintEqualToAnchor:pane.topAnchor constant:6],
        [bar.leadingAnchor constraintEqualToAnchor:pane.leadingAnchor],
        [bar.trailingAnchor constraintEqualToAnchor:pane.trailingAnchor],
        [_filterInfo.topAnchor constraintEqualToAnchor:bar.bottomAnchor constant:4],
        [_filterInfo.leadingAnchor constraintEqualToAnchor:pane.leadingAnchor],
        [_logScroll.topAnchor constraintEqualToAnchor:_filterInfo.bottomAnchor constant:4],
        [_logScroll.leadingAnchor constraintEqualToAnchor:pane.leadingAnchor],
        [_logScroll.trailingAnchor constraintEqualToAnchor:pane.trailingAnchor],
        [_logScroll.bottomAnchor constraintEqualToAnchor:pane.bottomAnchor],
        [_logScroll.heightAnchor constraintGreaterThanOrEqualToConstant:100],
        [_logEmpty.centerXAnchor constraintEqualToAnchor:_logScroll.centerXAnchor],
        [_logEmpty.centerYAnchor constraintEqualToAnchor:_logScroll.centerYAnchor],
        [_logEmpty.widthAnchor constraintLessThanOrEqualToAnchor:_logScroll.widthAnchor constant:-24],
    ]];
    return pane;
}

- (void)buildPanel {
    _panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(80, 120, 820, 720)
                                        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                   NSWindowStyleMaskResizable | NSWindowStyleMaskUtilityWindow)
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
    _panel.title = NS(_hooks.title);
    _panel.floatingPanel = YES;
    _panel.level = NSFloatingWindowLevel;
    _panel.hidesOnDeactivate = NO;
    _panel.releasedWhenClosed = NO;
    _panel.becomesKeyOnlyIfNeeded = YES;
    _panel.minSize = NSMakeSize(560, 520);
    NSView* content = _panel.contentView;
    NSFont* mono = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];

    // 1. Status and frame time.
    _status = [NSTextField labelWithString:@""];
    _status.font = mono;
    _status.maximumNumberOfLines = 0;
    _status.selectable = YES;

    // 2. Frame budget. Auto follows the display: on a 120 Hz ProMotion screen a game locked at 60
    // would show every frame as late, so the budget can be pinned.
    NSTextField* budgetLabel = [NSTextField labelWithString:NS(macky::L("macky.devconsole.label.budget"))];
    budgetLabel.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    _budget = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    _budget.controlSize = NSControlSizeSmall;
    _budget.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    // First item = what the budget is when nothing is pinned: the game's own (Options::frame_budget_ms)
    // when it set one, otherwise the display refresh. It must name the rate actually used.
    if (_hooks.game_budget_ms > 0.0) {
        [_budget addItemWithTitle:NS(macky::L("macky.devconsole.budget.game",
                                              {static_cast<long long>(1000.0 / _hooks.game_budget_ms + 0.5)}))];
    } else {
        const double hz = macky::devconsole::ui::MainDisplayRefreshHz();
        [_budget addItemWithTitle:NS(macky::L("macky.devconsole.budget.auto", {static_cast<long long>(hz > 1 ? hz + 0.5 : 60)}))];
    }
    for (NSNumber* n in @[@30, @60, @90, @120])
        [_budget addItemWithTitle:[NSString stringWithFormat:@"%@ Hz  (%.1f ms)", n, 1000.0 / n.doubleValue]];
    _budget.target = self;
    _budget.action = @selector(budgetChanged:);
    NSStackView* budgetRow = [NSStackView stackViewWithViews:@[budgetLabel, _budget]];
    budgetRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    budgetRow.spacing = 6;

    // 3. Counters.
    NSTextField* countersTitle = SectionTitle(NS(macky::L("macky.devconsole.counters.title")));
    _counters = [NSTextField labelWithString:@""];
    _counters.font = mono;
    _counters.maximumNumberOfLines = 0;
    _counters.selectable = YES;
    _counters.hidden = YES;
    _countersEmpty = [MackyEmptyState emptyStateWithTitle:NS(macky::L("macky.devconsole.counters.empty_title"))
                                                     body:NS(macky::L("macky.devconsole.counters.empty_body"))];
    _countersEmpty.alignment = NSLayoutAttributeLeading;
    _countersEmpty.titleLabel.alignment = NSTextAlignmentLeft;
    _countersEmpty.titleLabel.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize weight:NSFontWeightSemibold];
    _countersEmpty.bodyLabel.alignment = NSTextAlignmentLeft;
    _countersEmpty.bodyLabel.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    NSStackView* countersBox = [NSStackView stackViewWithViews:@[countersTitle, _counters, _countersEmpty]];
    countersBox.orientation = NSUserInterfaceLayoutOrientationVertical;
    countersBox.alignment = NSLayoutAttributeLeading;
    countersBox.spacing = 4;

    // 4 and 5. Pending above the log, resizable.
    NSSplitView* split = [[NSSplitView alloc] init];
    split.vertical = NO;
    split.dividerStyle = NSSplitViewDividerStyleThin;
    split.translatesAutoresizingMaskIntoConstraints = NO;
    [split addArrangedSubview:[self buildPendingPane:mono]];
    [split addArrangedSubview:[self buildLogPane:mono]];
    [split setHoldingPriority:NSLayoutPriorityDefaultLow + 1 forSubviewAtIndex:0];

    // Status + budget on the left (read first), counters in a column to their right: the log keeps
    // the height.
    NSStackView* left = [NSStackView stackViewWithViews:@[_status, budgetRow]];
    left.orientation = NSUserInterfaceLayoutOrientationVertical;
    left.alignment = NSLayoutAttributeLeading;
    left.spacing = 8;
    NSStackView* top = [NSStackView stackViewWithViews:@[left, countersBox]];
    top.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    top.alignment = NSLayoutAttributeTop;
    top.spacing = 32;
    top.translatesAutoresizingMaskIntoConstraints = NO;
    [left setContentHuggingPriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationHorizontal];
    // The header keeps its natural height; the split (pending + log) takes the rest of the window.
    for (NSStackView* st in @[top, left, countersBox])
        [st setHuggingPriority:NSLayoutPriorityRequired - 1 forOrientation:NSLayoutConstraintOrientationVertical];
    [split setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
    // Pull the header to its smallest size: below the labels' compression resistance (750), above
    // the split's holding priorities (250), so no empty state or wrapping label can stretch it.
    NSLayoutConstraint* shrink = [top.heightAnchor constraintEqualToConstant:0];
    shrink.priority = 700;
    shrink.active = YES;
    [content addSubview:top];
    [content addSubview:split];
    const CGFloat m = 12;
    [NSLayoutConstraint activateConstraints:@[
        [top.topAnchor constraintEqualToAnchor:content.topAnchor constant:m],
        [top.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:m],
        [top.trailingAnchor constraintLessThanOrEqualToAnchor:content.trailingAnchor constant:-m],
        [split.topAnchor constraintEqualToAnchor:top.bottomAnchor constant:12],
        [split.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:m],
        [split.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-m],
        [split.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-m],
    ]];
    [self updateLogEmptyState:0];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(windowClosed:)
                                                 name:NSWindowWillCloseNotification
                                               object:_panel];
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

- (void)windowClosed:(NSNotification*)n {
    [self stopTimer];
}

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

- (void)tick:(NSTimer*)t {
    [self refresh];
}

- (BOOL)filterActive {
    return _filter.stringValue.length > 0 || _mode.selectedSegment == 1;
}

- (void)updateLogEmptyState:(NSUInteger)shown {
    _logEmpty.hidden = shown > 0;
    if (shown > 0) return;
    const bool filtered = [self filterActive] && _lines.count > 0;
    _logEmpty.titleLabel.stringValue =
        NS(macky::L(filtered ? "macky.devconsole.log.no_match_title" : "macky.devconsole.log.empty_title"));
    _logEmpty.bodyLabel.stringValue =
        NS(macky::L(filtered ? "macky.devconsole.log.no_match_body" : "macky.devconsole.log.empty_body"));
}

// Rebuilds the visible log from the stored lines through the current filter.
- (void)renderLogKeepingBottom:(BOOL)keepBottom {
    const std::string text = _filter.stringValue.UTF8String ?: "";
    const bool only = _mode.selectedSegment == 1;
    NSMutableArray<NSString*>* shown = [NSMutableArray array];
    for (NSString* l in _lines)
        if (LineMatchesFilter(l.UTF8String ?: "", text, only)) [shown addObject:l];
    _logView.string = [shown componentsJoinedByString:@"\n"];
    if (keepBottom) [_logView scrollRangeToVisible:NSMakeRange(_logView.string.length, 0)];
    const BOOL active = [self filterActive];
    _clearFilter.enabled = active;
    _filterInfo.hidden = !active;
    if (active)
        _filterInfo.stringValue = NS(macky::L("macky.devconsole.log.filter_active",
                                              {static_cast<unsigned long long>(shown.count),
                                               static_cast<unsigned long long>(_lines.count)}));
    [self updateLogEmptyState:shown.count];
}

- (void)refreshPending {
    if (!_hooks.log) return;
    const std::vector<macky::devconsole::PendingEntry> list = _hooks.log->Pending();
    size_t width = 1;
    for (const auto& e : list) width = std::max(width, std::to_string(e.count).size());
    std::string text;
    for (const auto& e : list) {
        const std::string count = std::to_string(e.count);
        text += std::string(width - count.size(), ' ') + count + "×  " + e.text + "\n";
    }
    NSString* ns = NS(text);
    if (![ns isEqualToString:_pendingShown ?: @""]) {
        _pendingShown = ns;
        _pendingView.string = ns;
        _pendingTitle.stringValue = NS(macky::L("macky.devconsole.pending.title", {static_cast<long long>(list.size())}));
    }
    _pendingEmpty.hidden = !list.empty();
    _copyPending.enabled = !list.empty();
}

- (void)refresh {
    if (_hooks.poll) {
        const macky::devconsole::Snapshot snap = _hooks.poll();
        _status.stringValue = NS(FormatSnapshot(snap));
        const std::string counters = FormatCounters(snap.counters);
        _counters.hidden = counters.empty();
        _countersEmpty.hidden = !counters.empty();
        if (!counters.empty()) _counters.stringValue = NS(counters);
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
    if (_lines.count > kMaxShownLines) [_lines removeObjectsInRange:NSMakeRange(0, _lines.count - kMaxShownLines)];
    const NSRect vis = _logScroll.contentView.documentVisibleRect;
    const bool atBottom = NSMaxY(vis) >= NSHeight(_logView.frame) - 24.0;
    [self renderLogKeepingBottom:atBottom];
}

- (void)filterChanged:(id)sender {
    [self renderLogKeepingBottom:YES];
}

- (void)clearFilter:(id)sender {
    _filter.stringValue = @"";
    _mode.selectedSegment = 0;
    [self renderLogKeepingBottom:YES];
}

- (void)budgetChanged:(id)sender {
    const NSInteger i = _budget.indexOfSelectedItem;
    const double hz[] = {0, 30, 60, 90, 120};
    macky::devconsole::SetFrameBudgetMs(i > 0 && i < 5 ? 1000.0 / hz[i] : 0.0);
    [self refresh];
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
    [pb setString:NS(_hooks.log->PendingForCopy()) forType:NSPasteboardTypeString];
}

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

#else  // iOS (spike): no menu bar or floating panel yet (it would be a sheet over the game view).

#import <UIKit/UIKit.h>

#include "macky/dev_console.hpp"

namespace macky::devconsole::ui {

void InstallMenuAndPanel(const PanelHooks&) {}

double MainDisplayRefreshHz() {
    // UIScreen.mainScreen is deprecated in a scene world but still answers for the built-in display
    // (120 Hz on ProMotion iPads).
    const NSInteger fps = UIScreen.mainScreen.maximumFramesPerSecond;
    return fps > 0 ? static_cast<double>(fps) : 0.0;
}

}  // namespace macky::devconsole::ui

#endif  // TARGET_OS_OSX
