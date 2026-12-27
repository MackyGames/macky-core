#pragma once
// Opens one of macky-core's own .metallib files. A build without Xcode's Metal compiler leaves the shader's source text in that
// file (CMakeLists.txt, macky_metallib): then Metal compiles it here, which macOS caches.
#import <Metal/Metal.h>

#include <cstring>

namespace macky {

inline id<MTLLibrary> OpenOwnMetalLibrary(id<MTLDevice> device, NSString* path, NSError** error) {
    NSData* file = [NSData dataWithContentsOfFile:path options:0 error:error];
    if (!file) return nil;
    if (file.length >= 4 && std::memcmp(file.bytes, "MTLB", 4) == 0) return [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:error];
    NSString* source = [[NSString alloc] initWithData:file encoding:NSUTF8StringEncoding];
    return source ? [device newLibraryWithSource:source options:[[MTLCompileOptions alloc] init] error:error] : nil;
}

} // namespace macky
