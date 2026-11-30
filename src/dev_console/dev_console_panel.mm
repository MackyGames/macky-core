// AppKit side of the dev console: View > "Consola de desarrollo" and the floating NSPanel.
// Main thread only. The panel polls (hooks.poll) 3 times per second while it is visible and does
// nothing while hidden.
#import <AppKit/AppKit.h>

#include "macky/dev_console.hpp"

using macky::devconsole::FormatSnapshot;
using macky::devconsole::ui::PanelHooks;

@interface MackyDevConsoleController : NSObject
- (instancetype)initWithHooks:(const PanelHooks&)hooks;
- (void)toggle:(id)sender;
- (void)copyLog:(id)sender;
- (void)refresh;
@end

@implementation MackyDevConsoleController {
    PanelHooks _hooks;
    NSPanel* _panel;
    NSTextField* _status;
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

    NSButton* copy = [NSButton buttonWithTitle:@"Copiar log" target:self action:@selector(copyLog:)];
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

- (void)refresh {
    if (_hooks.poll) _status.stringValue = [NSString stringWithUTF8String:FormatSnapshot(_hooks.poll()).c_str()];
    if (!_hooks.log) return;
    uint64_t total = 0;
    const std::vector<std::string> fresh = _hooks.log->LinesSince(_seen, &total);
    _seen = total;
    if (fresh.empty()) return;
    for (const std::string& l : fresh) {
        NSString* s = [[NSString alloc] initWithBytes:l.data() length:l.size() encoding:NSUTF8StringEncoding];
        [_lines addObject:s ?: [[NSString alloc] initWithBytes:l.data() length:l.size() encoding:NSISOLatin1StringEncoding]];
    }
    while (_lines.count > 200) [_lines removeObjectAtIndex:0];
    const NSRect vis = _scroll.contentView.documentVisibleRect;
    const bool atBottom = NSMaxY(vis) >= NSHeight(_logView.frame) - 24.0;
    _logView.string = [_lines componentsJoinedByString:@"\n"];
    if (atBottom) [_logView scrollRangeToVisible:NSMakeRange(_logView.string.length, 0)];
}

- (void)copyLog:(id)sender {
    NSPasteboard* pb = NSPasteboard.generalPasteboard;
    [pb clearContents];
    [pb setString:[_lines componentsJoinedByString:@"\n"] forType:NSPasteboardTypeString];
}

- (NSString*)debugStatusText { return _status.stringValue; }

@end

namespace macky::devconsole::ui {

static MackyDevConsoleController* g_controller = nil;

// "View" menu: reuse the one SDL/AppKit already made, else create it right before "Window".
static NSMenu* FindOrCreateViewMenu() {
    NSMenu* main = NSApp.mainMenu;
    if (!main) {
        main = [[NSMenu alloc] initWithTitle:@""];
        NSApp.mainMenu = main;
    }
    NSMenu* windowsMenu = NSApp.windowsMenu;
    NSInteger windowIdx = -1;
    for (NSInteger i = 0; i < main.numberOfItems; ++i) {
        NSMenuItem* it = [main itemAtIndex:i];
        if ([it.submenu.title isEqualToString:@"View"]) return it.submenu;
        if (windowIdx < 0 && ((windowsMenu && it.submenu == windowsMenu) || [it.submenu.title isEqualToString:@"Window"]))
            windowIdx = i;
    }
    NSMenu* sub = [[NSMenu alloc] initWithTitle:@"View"];
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:@"View" action:nil keyEquivalent:@""];
    item.submenu = sub;
    if (windowIdx >= 0) [main insertItem:item atIndex:windowIdx];
    else [main addItem:item];
    return sub;
}

void InstallMenuAndPanel(const PanelHooks& hooks) {
    @autoreleasepool {
        g_controller = [[MackyDevConsoleController alloc] initWithHooks:hooks];
        NSMenu* view = FindOrCreateViewMenu();
        if (view.numberOfItems > 0) [view addItem:[NSMenuItem separatorItem]];
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:@"Consola de desarrollo"
                                                      action:@selector(toggle:)
                                               keyEquivalent:@"d"];
        item.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
        item.target = g_controller;
        [view addItem:item];
    }
}

}  // namespace macky::devconsole::ui
