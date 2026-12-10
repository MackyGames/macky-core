// macky_display_probe: opens a window the way a game does (size from PickWindowSizeForDisplay,
// EnableNativeFullscreen), takes it to native full screen and presents through the same
// DrawableSource a game's presenter uses, then says each second whether macOS shows the layer
// directly or through the compositor. Checks the full-screen path without opening a game:
//
//   MTL_HUD_ENABLED=1 build/macky_display_probe            # 10 s; the HUD should say "Direct"
//   build/macky_display_probe 30                           # seconds
//   build/macky_display_probe 10 window                    # stays in a window (old name: ventana) (HUD: Composited; state unknown)
//
// Each line: full screen, drawable against the layer's pixels, whether the window's shape fills the
// drawable with no bars (present_fit.hpp) and the state (Direct / Composited / unknown, from
// DrawableSource::DirectState). Esc or Cmd+Q ends it early. It takes the screen to its own Space
// for those seconds: run it only when that is fine.

#include "../src/render_core/drawable_source.hpp"
#include "macky/present_fit.hpp"
#include "macky/window_layer.hpp"
#include "macky/window_size.hpp"

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL2/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? std::max(1.0, std::atof(argv[1])) : 10.0;
    const bool windowed = argc > 2 && (std::strcmp(argv[2], "window") == 0 || std::strcmp(argv[2], "ventana") == 0);
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "display_probe: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    const int display = macky::present::DisplayForNewWindow();
    const macky::present::WindowSize size = macky::present::PickWindowSizeForDisplay(display, 1920, {1280, 720});
    macky::present::ScreenInsets in;
    macky::present::DisplayInsets(display, in);
    std::printf("display %d: notch %d pt; window %ux%u pt\n", display, in.top, size.w, size.h);
    SDL_Window* window = SDL_CreateWindow("macky_display_probe", SDL_WINDOWPOS_CENTERED_DISPLAY(display),
                                          SDL_WINDOWPOS_CENTERED_DISPLAY(display), static_cast<int>(size.w),
                                          static_cast<int>(size.h), SDL_WINDOW_METAL | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!window) {
        std::fprintf(stderr, "display_probe: SDL_CreateWindow: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_MetalView view = SDL_Metal_CreateView(window);
    CAMetalLayer* layer = (__bridge CAMetalLayer*)SDL_Metal_GetLayer(view);
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    macky::EnableNativeFullscreen(window);
    if (!windowed) macky::EnterNativeFullscreen(window);

    macky::present::DrawableSource drawables;
    drawables.SetLayer(layer);
    drawables.SetInterval(1);
    const auto start = std::chrono::steady_clock::now();
    auto next_report = start + std::chrono::seconds(1);
    uint64_t frame = 0;
    int direct_seconds = 0, reported = 0;
    bool quit = false;
    while (!quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE)) quit = true;
        }
        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - start).count() >= seconds) break;
        @autoreleasepool {
            id<CAMetalDrawable> d = drawables.Acquire();
            if (d) {
                // A slow gray-blue pulse: a moving image, nothing else on top.
                const double t = 0.5 + 0.5 * std::sin(static_cast<double>(frame++) * 0.05);
                MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = d.texture;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1 * t, 0.2 * t, 0.35 + 0.3 * t, 1.0);
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLCommandBuffer> cmd = [queue commandBuffer];
                [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
                [cmd presentDrawable:d];
                [cmd commit];
                drawables.Prefetch();
            }
        }
        if (now >= next_report) {
            next_report += std::chrono::seconds(1);
            NSView* v = (__bridge NSView*)view;
            const NSSize px = [v convertSizeToBacking:v.bounds.size];
            const CGSize ds = layer.drawableSize;
            const bool bars = !macky::present::SameShape(size.w, size.h, ds.width, ds.height);
            const int state = drawables.DirectState();
            if (state == 1) ++direct_seconds;
            ++reported;
            std::printf("t=%2d s  fullscreen %d  drawable %.0fx%.0f  layer %.0fx%.0f px  bars %s  %s",
                        reported, macky::WindowInNativeFullscreen(window) ? 1 : 0, ds.width, ds.height, px.width, px.height,
                        bars ? "yes" : "no", state == 1 ? "Direct" : state == 0 ? "Composited" : "unknown");
            if (state == 0) std::printf(" (0x%llx)", static_cast<unsigned long long>(drawables.CompositingStatus()));
            std::printf("\n");
            std::fflush(stdout);
        }
    }
    drawables.SetLayer(nil);
    std::printf("Direct in %d of %d seconds\n", direct_seconds, reported);
    SDL_Metal_DestroyView(view);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
