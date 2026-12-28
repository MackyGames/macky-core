#include <map>
#include "d3d12_frame_trace.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace macky::d3d12::trace {

using namespace macky::gpu;

namespace {

constexpr uint64_t kMaxBytes = 3ull << 30;   // saved per trace

struct Saved {
    GpuBuffer* buffer = nullptr;
    std::string file;
    size_t bytes = 0;
};
struct Known {
    GpuTexture* view = nullptr;
    GpuTexture* resource = nullptr;
};

struct State {
    std::recursive_mutex mu;
    std::string root;
    std::unordered_map<uint64_t, Known> views;
    int frames_left = 0;        // presents still traced
    int flush_in = 0;           // presents until the copies are written
    GpuTimeline flush_at = 0;
    int count = 0;
    uint32_t seq = 0;
    uint64_t bytes = 0;
    bool outputs = false;
    std::vector<std::string> inputs;
    std::string dir;
    FILE* log = nullptr;
    std::vector<Saved> saved;
    State() {
        const char* e = std::getenv("MACKY_D3D12_TRACE");
        if (e) root = e;
    }
};
State& S() {
    static State s;
    return s;
}

std::string Fmt(const char* f, ...) {
    char b[512];
    va_list a;
    va_start(a, f);
    std::vsnprintf(b, sizeof(b), f, a);
    va_end(a);
    return b;
}

uint32_t Bpp(GpuFormat f) {
    switch (f) {
        case GpuFormat::R8Uint:
        case GpuFormat::R8Unorm: return 1;
        case GpuFormat::R16Uint:
        case GpuFormat::R16Float:
        case GpuFormat::RG8Unorm: return 2;
        case GpuFormat::RGBA16Float:
        case GpuFormat::RG32Float:
        case GpuFormat::RG32Uint:
        case GpuFormat::RGBA16Unorm: return 8;
        case GpuFormat::RGBA32Float:
        case GpuFormat::RGBA32Uint: return 16;
        default: return 4;   // the 32-bit colour formats and depth
    }
}

std::string Describe(const GpuTexture* t) {
    if (!t) return "none";
    return Fmt("id%llx fmt%u type%u %ux%ux%u mips%u", static_cast<unsigned long long>(t->resource_id),
               static_cast<unsigned>(t->desc.format), static_cast<unsigned>(t->desc.type), t->desc.width, t->desc.height,
               t->desc.depth, t->desc.mip_levels);
}

void SaveBuffer(GpuDevice& dev, GpuCommandList* list, uint32_t seq, const std::string& what, uint64_t va, size_t bytes) {
    State& s = S();
    const size_t have = dev.AddressableBytes(va);
    bytes = std::min(bytes, have) & ~size_t(3);
    if (!bytes || s.bytes + bytes > kMaxBytes) return;
    GpuBuffer* b = dev.CreateBuffer(bytes, true);
    if (!b) return;
    list->CopyBuffer(b->gpu_address, va, bytes);
    s.bytes += bytes;
    s.saved.push_back({b, Fmt("%s/%05u_%s.bin", s.dir.c_str(), seq, what.c_str()), bytes});
}

// The descriptor heap entry behind a GPU handle, and how many follow it in the heap.
const void* CpuOfGpuHandle(GpuDevice& dev, uint64_t va, uint32_t* count = nullptr) {
    void* cpu = nullptr;
    const size_t bytes = dev.AddressableBytes(va, &cpu);
    if (count) *count = static_cast<uint32_t>(bytes / sizeof(D3D12GpuDescriptor));
    return cpu;
}

// Every descriptor of the tables, with the register it is at. Unbounded ranges stop at `cap`.
template <typename F>
void ForEachDescriptor(GpuDevice& dev, const D3D12RootSignature& sig, const uint8_t* args, uint32_t cap, F&& fn) {
    const auto& params = sig.Desc().params;
    for (size_t p = 0; p < params.size() && p < sig.Layout().params.size(); ++p) {
        if (params[p].type != kRootParamDescriptorTable) continue;
        uint64_t base = 0;
        std::memcpy(&base, args + sig.Layout().params[p].offset, 8);
        if (!base) continue;
        uint32_t next = 0;
        for (const RootDescriptorRange& r : params[p].ranges) {
            const uint32_t at = r.offset == kDescriptorRangeOffsetAppend ? next : r.offset;
            const bool unbounded = r.num_descriptors == 0xFFFFFFFFu;
            if (!unbounded) next = at + r.num_descriptors;
            if (r.type == kRangeSampler) continue;
            const uint32_t n = unbounded ? 0 : std::min(r.num_descriptors, cap);
            for (uint32_t i = 0; i < n; ++i) {
                const auto* d = static_cast<const D3D12GpuDescriptor*>(CpuOfGpuHandle(dev, base));
                if (!d) break;
                fn(p, r, r.base_register + i, d[at + i]);
            }
        }
    }
}

const char kRange[4] = {'t', 'u', 'b', 's'};

} // namespace

bool Enabled() { return !S().root.empty(); }
bool Active() { return Enabled() && S().frames_left > 0; }
bool SaveOutputs() { return S().outputs; }
bool SaveInputsOf(const std::string& label) {
    for (const std::string& k : S().inputs)
        if (label.find(k) != std::string::npos) return true;
    return false;
}

void NoteView(uint64_t id, GpuTexture* view, GpuTexture* resource) {
    if (!Enabled() || !id) return;
    std::lock_guard<std::recursive_mutex> l(S().mu);
    S().views[id] = {view, resource};
}

uint32_t NextSequence() { return ++S().seq; }

void Line(const std::string& text) {
    std::lock_guard<std::recursive_mutex> l(S().mu);
    if (S().log) std::fprintf(S().log, "%s\n", text.c_str());
}

void SaveTexture(GpuDevice& dev, GpuCommandList* list, uint32_t seq, const std::string& what, GpuTexture* t) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    if (!t || !s.log) return;
    const bool bc = gpu::IsBlockCompressed(t->desc.format);
    const uint32_t w = std::max(1u, t->desc.width), h = std::max(1u, t->desc.height);
    const uint32_t cols = bc ? (w + 3) / 4 : w, rows = bc ? (h + 3) / 4 : h;
    const uint32_t block = bc ? gpu::BlockBytes(t->desc.format) : Bpp(t->desc.format);
    const uint32_t pitch = (cols * block + 255) & ~255u;
    const size_t bytes = size_t(pitch) * rows;
    if (s.bytes + bytes > kMaxBytes || t->desc.sample_count > 1) return;
    GpuBuffer* b = dev.CreateBuffer(bytes, true);
    if (!b) return;
    GpuTextureRegion r{};
    r.w = w;
    r.h = h;
    r.d = 1;
    list->CopyTextureToBuffer(t, r, b->gpu_address, pitch, pitch * rows);
    s.bytes += bytes;
    s.saved.push_back({b, Fmt("%s/%05u_%s_f%u_%ux%u_p%u.raw", s.dir.c_str(), seq, what.c_str(),
                              static_cast<unsigned>(t->desc.format), w, h, pitch), bytes});
}

void Bindings(GpuDevice& dev, GpuCommandList* list, uint32_t seq, const std::string& label, const D3D12RootSignature& sig,
              const uint8_t* args, bool save) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    if (!s.log) return;
    const bool in = save && SaveInputsOf(label);
    const auto& params = sig.Desc().params;
    for (size_t p = 0; p < params.size() && p < sig.Layout().params.size(); ++p) {
        const RootArgumentLayout::Param& a = sig.Layout().params[p];
        if (a.type == kRootParam32BitConstants) {
            std::string v;
            for (uint32_t i = 0; i + 4 <= a.size; i += 4) {
                uint32_t x = 0;
                std::memcpy(&x, args + a.offset + i, 4);
                v += Fmt(" %x", x);
            }
            Line(Fmt("    p%zu consts b%u,space%u:", p, params[p].shader_register, params[p].space) + v);
        } else if (a.type != kRootParamDescriptorTable) {
            uint64_t va = 0;
            std::memcpy(&va, args + a.offset, 8);
            const char c = a.type == kRootParamCbv ? 'b' : a.type == kRootParamSrv ? 't' : 'u';
            Line(Fmt("    p%zu root %c%u,space%u: %llx (%zu bytes)", p, c, params[p].shader_register, params[p].space,
                     static_cast<unsigned long long>(va), va ? dev.AddressableBytes(va) : 0));
            if (in && va) SaveBuffer(dev, list, seq, Fmt("in_%c%u_s%u", c, params[p].shader_register, params[p].space), va, 65536);
        } else {
            uint64_t base = 0;
            std::memcpy(&base, args + a.offset, 8);
            std::string v;
            for (const RootDescriptorRange& r : params[p].ranges)
                v += Fmt(" %c%u+%d,space%u@%d", kRange[r.type & 3], r.base_register, int(r.num_descriptors), r.space, int(r.offset));
            Line(Fmt("    p%zu table %llx:", p, static_cast<unsigned long long>(base)) + v);
        }
    }
    ForEachDescriptor(dev, sig, args, 64, [&](size_t p, const RootDescriptorRange& r, uint32_t reg, const D3D12GpuDescriptor& d) {
        if (!d.gpu_va && !d.texture_view_id) return;
        const std::string slot = Fmt("%c%u_s%u", kRange[r.type & 3], reg, r.space);
        auto it = d.gpu_va ? s.views.end() : s.views.find(d.texture_view_id);
        std::string what = d.gpu_va ? Fmt("buffer %llx %u bytes", static_cast<unsigned long long>(d.gpu_va), uint32_t(d.metadata))
                                    : it == s.views.end() ? Fmt("unknown id%llx", static_cast<unsigned long long>(d.texture_view_id))
                                                          : Describe(it->second.view) + " of " + dev.LabelOf(it->second.resource);
        Line(Fmt("      p%zu %s ", p, slot.c_str()) + what);
        if (!in || r.type == kRangeUav) return;
        if (d.gpu_va) SaveBuffer(dev, list, seq, "in_" + slot, d.gpu_va, std::min<size_t>(uint32_t(d.metadata), 4u << 20));
        else if (it != s.views.end()) SaveTexture(dev, list, seq, "in_" + slot, it->second.view);
    });
    if (!in) return;
    // Bindless tables: what each slot holds, for the indices the constant buffers carry.
    for (size_t p = 0; p < params.size() && p < sig.Layout().params.size(); ++p) {
        if (params[p].type != kRootParamDescriptorTable) continue;
        for (const RootDescriptorRange& r : params[p].ranges) {
            if (r.num_descriptors != 0xFFFFFFFFu || r.type == kRangeSampler) continue;
            uint64_t base = 0;
            std::memcpy(&base, args + sig.Layout().params[p].offset, 8);
            uint32_t n = 0;
            const auto* d = static_cast<const D3D12GpuDescriptor*>(CpuOfGpuHandle(dev, base, &n));
            if (!d) continue;
            FILE* f = std::fopen(Fmt("%s/%05u_bindless_p%zu_%c%u_s%u.txt", s.dir.c_str(), seq, p, kRange[r.type & 3],
                                     r.base_register, r.space).c_str(), "w");
            if (!f) continue;
            for (uint32_t i = r.offset == kDescriptorRangeOffsetAppend ? 0 : r.offset, k = 0; i < n; ++i, ++k) {
                if (d[i].gpu_va) std::fprintf(f, "%u buffer %llx %u\n", k, static_cast<unsigned long long>(d[i].gpu_va), uint32_t(d[i].metadata));
                else if (auto it = s.views.find(d[i].texture_view_id); d[i].texture_view_id && it != s.views.end())
                    std::fprintf(f, "%u %s\n", k, Describe(it->second.view).c_str());
            }
            std::fclose(f);
        }
    }
}

void SaveUavs(GpuDevice& dev, GpuCommandList* list, uint32_t seq, const D3D12RootSignature& sig, const uint8_t* args) {
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    ForEachDescriptor(dev, sig, args, 16, [&](size_t, const RootDescriptorRange& r, uint32_t reg, const D3D12GpuDescriptor& d) {
        if (r.type != kRangeUav || d.gpu_va || !d.texture_view_id) return;
        auto it = s.views.find(d.texture_view_id);
        if (it != s.views.end()) SaveTexture(dev, list, seq, Fmt("out_u%u", reg), it->second.view);
    });
}

namespace {
struct HistoryDraw {
    DrawNote n;
    std::string label;
    uint64_t frame = 0;
    uint32_t bytes = 0;
    uint8_t data[96];
};
std::mutex g_history_mu;
std::deque<HistoryDraw> g_history;
uint64_t g_frame = 0;
// Bytes of stream 0 at the first vertex the draw reads.
uint32_t FirstVertex(GpuDevice& dev, const DrawNote& n, uint8_t* out) {
    int64_t v = n.start;
    void* cpu = nullptr;
    if (n.indexed) {
        const uint64_t at = n.ib + uint64_t(n.start) * (n.index32 ? 4 : 2);
        if (dev.AddressableBytes(at, &cpu) < 4 || !cpu) return 0;
        uint32_t i = 0;
        std::memcpy(&i, cpu, n.index32 ? 4 : 2);
        v = int64_t(i) + n.base_vertex;
    }
    cpu = nullptr;
    if (!n.vb[0]) return 0;
    const size_t have = dev.AddressableBytes(n.vb[0] + uint64_t(v * n.vb_stride[0]), &cpu);
    if (!cpu) return 0;
    const uint32_t b = uint32_t(std::min<size_t>(have, 96));
    std::memcpy(out, cpu, b);
    return b;
}
} // namespace

bool HistoryOn() {
    static const bool on = std::getenv("MACKY_DUMP_PRESENT_FLASH") && std::getenv("MACKY_DUMP_PRESENT_DIR");
    return on;
}

void NoteDraw(GpuDevice& dev, const DrawNote& n) {
    HistoryDraw d;
    d.n = n;
    d.label = n.label;
    d.bytes = FirstVertex(dev, n, d.data);
    std::lock_guard<std::mutex> l(g_history_mu);
    d.frame = g_frame;
    g_history.push_back(std::move(d));
    while (!g_history.empty() && g_history.front().frame + 9 < g_frame) g_history.pop_front();
}

void DumpHistory(GpuDevice& dev, uint64_t present) {
    const std::string file = Fmt("%s/draws_%06llu.txt", std::getenv("MACKY_DUMP_PRESENT_DIR"), static_cast<unsigned long long>(present));
    FILE* f = std::fopen(file.c_str(), "w");
    if (!f) return;
    std::lock_guard<std::mutex> l(g_history_mu);
    for (const HistoryDraw& d : g_history) {
        const DrawNote& n = d.n;
        uint8_t now[96];
        const uint32_t b = FirstVertex(dev, n, now);
        std::fprintf(f, "f%lld list%p %s topo%u n%u i%u s%u bv%d si%u ib%llx", static_cast<long long>(d.frame + 1) - static_cast<long long>(present), n.list,
                     d.label.c_str(), n.topology, n.count, n.instances, n.start, n.base_vertex, n.start_instance, static_cast<unsigned long long>(n.ib));
        for (int i = 0; i < 4; ++i)
            if (n.vb[i]) std::fprintf(f, " vb%d %llx/%u/%u", i, static_cast<unsigned long long>(n.vb[i]), n.vb_size[i], n.vb_stride[i]);
        std::fprintf(f, " %s |", b == d.bytes && !std::memcmp(now, d.data, b) ? "same" : "CHANGED");
        for (uint32_t i = 0; i + 4 <= std::min(d.bytes, 64u); i += 4) {
            float x;
            std::memcpy(&x, d.data + i, 4);
            std::fprintf(f, " %.4g", x);
        }
        std::fprintf(f, "\n");
    }
    std::fclose(f);
}

void OnPresent(GpuDevice& dev) {
    if (HistoryOn()) {
        std::lock_guard<std::mutex> l(g_history_mu);
        ++g_frame;
    }
    if (!Enabled()) return;
    State& s = S();
    std::lock_guard<std::recursive_mutex> l(s.mu);
    if (s.frames_left > 0) {
        Line("---- present ----");
        if (--s.frames_left == 0) {
            s.flush_in = 3;
        }
        return;
    }
    if (s.flush_in > 0) {
        if (--s.flush_in == 1) s.flush_at = dev.SubmittedValue();
        if (s.flush_in == 0 && dev.CompletedValue() < s.flush_at) s.flush_in = 1, s.flush_at = std::min(s.flush_at, dev.SubmittedValue());
        if (s.flush_in > 0) return;
        for (Saved& v : s.saved) {
            if (FILE* f = std::fopen(v.file.c_str(), "wb")) {
                std::fwrite(v.buffer->cpu, 1, v.bytes, f);
                std::fclose(f);
            }
            dev.Destroy(v.buffer);
        }
        std::fprintf(stderr, "[d3d12] frame trace %s: %zu files, %.0f MiB\n", s.dir.c_str(), s.saved.size(), double(s.bytes) / 1048576.0);
        s.saved.clear();
        s.bytes = 0;
        std::fclose(s.log);
        s.log = nullptr;
        return;
    }
    const std::string go = s.root + "/go";
    std::ifstream f(go);
    if (!f) return;
    s.outputs = false;
    s.inputs.clear();
    for (std::string line; std::getline(f, line);) {
        if (line == "out") s.outputs = true;
        else if (line.rfind("in ", 0) == 0) s.inputs.push_back(line.substr(3));
    }
    f.close();
    std::error_code ec;
    std::filesystem::remove(go, ec);
    s.dir = s.root + "/frame" + std::to_string(++s.count);
    std::filesystem::create_directories(s.dir, ec);
    s.log = std::fopen((s.dir + "/trace.txt").c_str(), "w");
    s.seq = 0;
    s.frames_left = s.log ? 2 : 0;
}

bool Watched(gpu::GpuDevice& dev, const gpu::GpuTexture* tex) {
    static const char* name = std::getenv("MACKY_D3D12_WATCH");
    return name && *name && tex && dev.LabelOf(tex).find(name) != std::string::npos;
}

void WatchLine(gpu::GpuDevice& dev, const gpu::GpuTexture* tex, const std::string& what, const uint8_t* cpu,
               size_t row_bytes, size_t rows, size_t pitch) {
    static int lines = 0;
    if (++lines > 2000) return;
    std::string s = "[d3d12] watch " + dev.LabelOf(tex) + ": " + what;
    if (cpu) {
        std::map<uint8_t, size_t> count;
        for (size_t y = 0; y < rows; ++y)
            for (size_t x = 0; x < row_bytes; ++x) ++count[cpu[y * pitch + x]];
        s += " bytes";
        int n = 0;
        for (const auto& [v, k] : count) {
            if (++n > 8) {
                s += " ...";
                break;
            }
            s += " " + std::to_string(v) + "x" + std::to_string(k);
        }
    }
    std::fprintf(stderr, "%s\n", s.c_str());
}

} // namespace macky::d3d12::trace
