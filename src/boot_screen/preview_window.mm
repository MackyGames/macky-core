#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include "macky/boot_screen_preview.hpp"

#include <algorithm>
#include <cmath>

using namespace macky;
using boot_screen::Preview;

@interface MackyPreviewView : NSView
@end
@implementation MackyPreviewView
- (CALayer*)makeBackingLayer { return [CAMetalLayer layer]; }
- (BOOL)wantsUpdateLayer { return YES; }
@end

@interface MackyPreviewController : NSObject <NSApplicationDelegate, NSWindowDelegate> {
@public
    Preview _preview;
}
@end

@implementation MackyPreviewController {
    NSWindow* _window;
    MackyPreviewView* _view;
    NSSlider* _slider;
    NSTextField* _value;
    NSButton *_blind, *_calm, *_play;
    CFTimeInterval _start, _last;
    BOOL _playing;
    CADisplayLink* _link;
}

- (void)applicationDidFinishLaunching:(NSNotification*)n {
    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1280, 800 + 48)
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable
                                            backing:NSBackingStoreBuffered defer:NO];
    _window.title = @(_preview.title.c_str());
    _window.delegate = self;
    _window.releasedWhenClosed = NO;
    NSView* root = _window.contentView;
    _view = [MackyPreviewView new];
    _view.wantsLayer = YES;
    _view.translatesAutoresizingMaskIntoConstraints = NO;
    [root addSubview:_view];

    _slider = [NSSlider sliderWithValue:0 minValue:0 maxValue:1 target:self action:@selector(moved:)];
    _slider.accessibilityLabel = @"Progress";
    _value = [NSTextField labelWithString:@"0 %"];
    _value.font = [NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightRegular];
    _blind = [NSButton checkboxWithTitle:@"No count" target:nil action:nil];
    _calm = [NSButton checkboxWithTitle:@"Reduce Motion" target:nil action:nil];
    _calm.state = boot_screen::ReduceMotionEnabled();
    _play = [NSButton buttonWithTitle:@"Play" target:self action:@selector(play:)];
    NSMutableArray* items = [@[ _play, _slider, _value, _blind, _calm ] mutableCopy];
    if (!_preview.variants.empty()) {
        NSPopUpButton* menu = [NSPopUpButton new];
        for (const auto& v : _preview.variants) [menu addItemWithTitle:@(v.c_str())];
        menu.target = self;
        menu.action = @selector(variant:);
        menu.accessibilityLabel = @"Image";
        [items addObject:menu];
    }
    if (_preview.open) [items addObject:[NSButton buttonWithTitle:@"Open" target:self action:@selector(open:)]];
    NSStackView* bar = [NSStackView stackViewWithViews:items];
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    bar.edgeInsets = NSEdgeInsetsMake(0, 14, 0, 14);
    bar.spacing = 12;
    [root addSubview:bar];
    [NSLayoutConstraint activateConstraints:@[
        [_view.topAnchor constraintEqualToAnchor:root.topAnchor], [_view.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
        [_view.trailingAnchor constraintEqualToAnchor:root.trailingAnchor], [_view.bottomAnchor constraintEqualToAnchor:bar.topAnchor],
        [bar.leadingAnchor constraintEqualToAnchor:root.leadingAnchor], [bar.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
        [bar.bottomAnchor constraintEqualToAnchor:root.bottomAnchor], [bar.heightAnchor constraintEqualToConstant:48],
        [_value.widthAnchor constraintEqualToConstant:44]
    ]];
    [_window center];
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    _start = _last = CACurrentMediaTime();
    _link = [_view displayLinkWithTarget:self selector:@selector(tick:)];
    [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}
- (void)moved:(id)sender {
    _playing = NO;
    _play.title = @"Play";
    if (_preview.reset) _preview.reset();
}
- (void)play:(id)sender {
    _playing = !_playing;
    _play.title = _playing ? @"Pause" : @"Play";
    if (_playing && _slider.doubleValue >= 1) {
        _slider.doubleValue = 0;
        if (_preview.reset) _preview.reset();
    }
}
- (void)open:(id)sender { _preview.open(); }
- (void)variant:(NSPopUpButton*)menu { _preview.pick(static_cast<int>(menu.indexOfSelectedItem)); }
- (void)tick:(CADisplayLink*)link {
    const CFTimeInterval now = CACurrentMediaTime();
    if (_playing) {
        _slider.doubleValue = std::min(1.0, _slider.doubleValue + (now - _last) / 24.0);
        if (_slider.doubleValue >= 1) {
            _playing = NO;
            _play.title = @"Play";
            if (_preview.open) _preview.open();
        }
    }
    _last = now;
    _value.stringValue = [NSString stringWithFormat:@"%.0f %%", std::floor(_slider.doubleValue * 100)];
    const CGFloat s = _window.backingScaleFactor;
    const NSSize size = _view.bounds.size;
    _view.layer.contentsScale = s;
    const boot_screen::State st = boot_screen::PreviewState(_preview, static_cast<float>(_slider.doubleValue), _blind.state == NSControlStateValueOn, now - _start, _calm.state == NSControlStateValueOn);
    _preview.draw((__bridge void*)_view.layer, st, static_cast<uint32_t>(size.width * s), static_cast<uint32_t>(size.height * s), static_cast<float>(s));
}
- (void)windowWillClose:(NSNotification*)n {
    [_link invalidate];
    [NSApp stop:nil];
    [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0] atStart:NO];
}
@end

namespace macky::boot_screen {

State PreviewState(const Preview& preview, float progress, bool blind, double time_s, bool reduce_motion) {
    std::vector<progress::StageDef> defs;
    for (const auto& s : preview.stages) defs.push_back(s.def);
    progress::Plan plan(defs);
    State st;
    const auto layout = plan.Take().stages;
    for (size_t i = 0; i < layout.size(); ++i) {
        const PreviewStage& s = preview.stages[i];
        if (progress < layout[i].start) break;
        plan.Begin(s.def.id);
        st.status = s.status;
        st.detail.clear();
        const float k = std::clamp((progress - layout[i].start) / (layout[i].end - layout[i].start), 0.0f, 1.0f);
        if (s.total && !blind) {
            const auto done = static_cast<uint64_t>(k * static_cast<float>(s.total));
            plan.Count(done, s.total);
            st.detail = s.unit;
            auto put = [&](const char* mark, uint64_t v) {
                if (const size_t at = st.detail.find(mark); at != std::string::npos) st.detail.replace(at, 3, std::to_string(v));
            };
            put("{0}", done);
            put("{1}", s.total);
        }
    }
    if (progress >= 1) plan.Finish();
    ApplySnapshot(plan.Take(), st);
    st.time_s = time_s;
    st.pulse = reduce_motion ? 0.5f : 0.5f + 0.5f * static_cast<float>(std::sin(time_s * 1.7));
    st.reduce_motion = reduce_motion;
    return st;
}

int RunPreview(Preview preview) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        MackyPreviewController* c = [MackyPreviewController new];
        c->_preview = std::move(preview);
        NSApp.delegate = c;
        [NSApp run];
    }
    return 0;
}

bool WritePng(const std::string& path, const std::vector<uint32_t>& pixels, uint32_t w, uint32_t h) {
    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef ctx = CGBitmapContextCreate(const_cast<uint32_t*>(pixels.data()), w, h, 8, w * 4, cs, kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
        CGImageRef img = CGBitmapContextCreateImage(ctx);
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:@(path.c_str())], CFSTR("public.png"), 1, nullptr);
        bool ok = false;
        if (dst) {
            CGImageDestinationAddImage(dst, img, nullptr);
            ok = CGImageDestinationFinalize(dst);
            CFRelease(dst);
        }
        CGImageRelease(img);
        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
        return ok;
    }
}

void PresentPixels(void* ca_metal_layer, const std::vector<uint32_t>& pixels, uint32_t w, uint32_t h) {
    static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    static id<MTLCommandQueue> queue = [device newCommandQueue];
    @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)ca_metal_layer;
        layer.device = device;
        layer.framebufferOnly = NO;
        layer.drawableSize = CGSizeMake(w, h);
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) return;
        id<MTLBuffer> data = [device newBufferWithBytes:pixels.data() length:pixels.size() * 4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:data sourceOffset:0 sourceBytesPerRow:w * 4 sourceBytesPerImage:pixels.size() * 4 sourceSize:MTLSizeMake(w, h, 1)
                toTexture:drawable.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
        [cb presentDrawable:drawable];
        [cb commit];
    }
}

} // namespace macky::boot_screen
