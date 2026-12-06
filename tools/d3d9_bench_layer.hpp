#pragma once

#include <cstdint>

// d3d9_bench --layer (d3d9_bench_layer.mm): a CAMetalLayer of width x height for
// X86HybridExecutor::SetPresentMetalLayer, retained for the whole run.
struct BenchLayerOptions {
    uint32_t slow_ms = 0; // extra time of every nextDrawable
    bool hidden = false;  // window never shown; nextDrawable blocks and returns nil
};

void* BenchCreateLayer(uint32_t width, uint32_t height, const BenchLayerOptions& o);
