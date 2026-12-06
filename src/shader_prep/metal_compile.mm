// CompileMslWithMetal: the compile check of the D3D9 prep path (see include/macky/shader_prep.hpp).
// Objective-C++ with ARC (-fobjc-arc), like metal_backend.mm.

#include "macky/shader_prep.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <condition_variable>
#include <memory>
#include <mutex>

namespace macky::prep {

ConvertResult CompileMslWithMetal(const std::string& msl, const std::string& entry, double cap_seconds) {
    ConvertResult r;
    @autoreleasepool {
        static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            r.reason = "no Metal device";
            return r;
        }
        MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
        // Same maths as metal_backend.mm (NewMslCompileOptions): IEEE-safe, no fma fusion.
        if (@available(macOS 15.0, *)) {
            opts.mathMode = MTLMathModeSafe;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
        }
        NSString* src = [[NSString alloc] initWithBytes:msl.data() length:msl.size() encoding:NSUTF8StringEncoding];
        if (!src) {
            r.reason = "MSL is not UTF-8";
            return r;
        }
        struct State {
            std::mutex mu;
            std::condition_variable cv;
            bool fired = false, ok = false;
            std::string reason;
        };
        auto state = std::make_shared<State>(); // the handler may run after a timeout: it owns a reference
        NSString* fn_name = @(entry.c_str());
        [device newLibraryWithSource:src
                             options:opts
                   completionHandler:^(id<MTLLibrary> lib, NSError* error) {
                       const bool ok = lib && [lib newFunctionWithName:fn_name] != nil;
                       std::string why;
                       if (!lib) why = error ? error.localizedDescription.UTF8String : "compile failed";
                       else if (!ok) why = "entry point '" + std::string(fn_name.UTF8String) + "' not found";
                       {
                           std::lock_guard<std::mutex> lock(state->mu);
                           state->fired = true;
                           state->ok = ok;
                           state->reason = why;
                       }
                       state->cv.notify_all();
                   }];
        std::unique_lock<std::mutex> lock(state->mu);
        if (!state->cv.wait_for(lock, std::chrono::duration<double>(cap_seconds), [&] { return state->fired; })) {
            r.timed_out = true;
            char buf[64];
            std::snprintf(buf, sizeof(buf), "compile ran past %.0f s", cap_seconds);
            r.reason = buf;
            return r;
        }
        r.ok = state->ok;
        r.reason = state->reason;
    }
    return r;
}

} // namespace macky::prep
