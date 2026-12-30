// Frame trace of the D3D12 slice (diagnostics, off by default): MACKY_D3D12_TRACE=<dir>. Creating <dir>/go traces the
// next two presents into <dir>/frame<N>/: trace.txt lists every render pass, draw and dispatch with its pipeline key and
// bound descriptors, and the textures they write are saved as raw texels (<seq>_<what>_<format>_<w>x<h>.raw).
// Lines of the go file narrow or widen it: "out" = save written textures, "in <key>" = also save the textures and
// constant buffers the pipelines whose label contains <key> read. With an empty file only trace.txt is written.
#pragma once

#include <cstdint>
#include <string>

#include "macky/d3d12/d3d12_device.hpp"

namespace macky::d3d12::trace {

bool Enabled();
bool Active();
void OnPresent(gpu::GpuDevice& dev);
// A texture descriptor was written: its resource id names this view from now on.
void NoteView(uint64_t resource_id, gpu::GpuTexture* view, gpu::GpuTexture* resource);
uint32_t NextSequence();
void Line(const std::string& text);
// `label`: the pipeline key. Logs the bound root arguments; saves inputs when asked. Outside a render pass only when
// `save` (a copy ends the pass).
void Bindings(gpu::GpuDevice& dev, gpu::GpuCommandList* list, uint32_t seq, const std::string& label,
              const D3D12RootSignature& sig, const uint8_t* args, bool save);
// The textures a dispatch wrote (its UAV ranges).
void SaveUavs(gpu::GpuDevice& dev, gpu::GpuCommandList* list, uint32_t seq, const D3D12RootSignature& sig,
              const uint8_t* args);
void SaveTexture(gpu::GpuDevice& dev, gpu::GpuCommandList* list, uint32_t seq, const std::string& what,
                 gpu::GpuTexture* tex);
// MACKY_D3D12_WATCH=<text>: logs every copy and clear into the textures whose name contains <text>, from the start of
// the run (independent of the frame trace). `cpu`: the source bytes when the CPU can read them.
bool Watched(gpu::GpuDevice& dev, const gpu::GpuTexture* tex);
void WatchLine(gpu::GpuDevice& dev, const gpu::GpuTexture* tex, const std::string& what, const uint8_t* cpu = nullptr,
               size_t row_bytes = 0, size_t rows = 0, size_t pitch = 0);
// Draw history (MACKY_DUMP_PRESENT_FLASH with MACKY_DUMP_PRESENT_DIR): the draws of the last presents are kept, and
// DumpHistory writes the ones around a present the flash detector picked (<dir>/draws_<present>.txt).
bool HistoryOn();
struct DrawNote {
    const void* list;
    const char* label;
    uint32_t topology, count, instances, start, start_instance;
    int32_t base_vertex;
    uint64_t ib, vb[4];
    uint32_t vb_size[4], vb_stride[4];
    bool indexed, index32;
};
void NoteDraw(gpu::GpuDevice& dev, const DrawNote& n);
void DumpHistory(gpu::GpuDevice& dev, uint64_t present);
bool SaveOutputs();
bool SaveInputsOf(const std::string& label);

} // namespace macky::d3d12::trace
