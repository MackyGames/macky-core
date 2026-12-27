#pragma once

#include "macky/d3d12/dxil_translator.hpp"

// D3D12 pipeline list and the local DXIL source store (the D3D9 design of macky/pipeline_key.hpp,
// with D3D12 keys; NX2Apple "Prewarm lists" / "The prepare step").
//
// - <cache>/pso_user_d3d12.tsv: one line per pipeline state the game ever created, append-only.
//   A line names shaders by the content hash of their ORIGINAL DXIL (never the metallib nor the
//   converter version), the root signature by the hash of its serialized RTS0 blob, and holds the
//   normalized pipeline state. Metadata only: no shader bytes, no game data, nothing personal, so
//   a list recorded on one Mac works on any other and with later converters (seed list per game).
// - <cache>/dxil_src/<hash>.dxil and <hash>.rts0: the DXIL and root signature bytes seen while
//   playing (the user's own copy, Application Support only, never in a repo) so the prepare step
//   can translate again after a converter change.
// - Prepare (every start, before the first frame): translate every listed pipeline in parallel
//   (warms the converter cache) and build its Metal pipeline, render or compute, into the indexed
//   archive store
//   (gpu::GpuCompiler::OpenArchiveStore, <cache>/pso_archive_d3d12, stamped with the translator
//   identity).
// - <cache>/d3d12_guard/: crash memory and verdicts of the D3D12 compiles (macky::prep
//   CompileGuard; OpenD3D12CompileGuard below): inflight/*.inflight markers around each Metal
//   Shader Converter translation and each Metal pipeline compile, and negative.tsv with the
//   refusals ("msc:<hash>"), the Metal pipeline refusals ("pso:<identity>", "cpso:<identity>" for
//   compute; per macOS build) and the crashes / timeouts of either, per macOS build. Metadata
//   only (keys, reasons, OS build).

#include "macky/d3d12/d3d12_root_signature.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace macky::prep {
class CompileGuard;
}

namespace macky::d3d12 {

class D3D12Device;
class DxilTranslator;

constexpr uint32_t kPsoKeyFormatD3D12 = 1;   // "D1" (first token of every line)
constexpr uint32_t kPsoMaxInputElements = 16;

struct D3D12PsoElement {
    uint32_t semantic_hash = 0;   // SemanticHash(SemanticName)
    uint32_t semantic_index = 0;
    uint32_t format = 0;          // DXGI_FORMAT
    uint32_t slot = 0;
    uint32_t offset = 0;          // resolved (D3D12_APPEND_ALIGNED_ELEMENT already applied)
    uint32_t per_instance = 0;
    uint32_t step_rate = 0;
};

struct D3D12PsoBlend {
    uint32_t enable = 0, src = 0, dst = 0, op = 0, src_alpha = 0, dst_alpha = 0, op_alpha = 0;
    uint32_t write_mask = 0, logic_enable = 0, logic_op = 0;
};

// Plain 32-bit words, no padding: compared with memcmp, written as hex words.
struct D3D12PsoState {
    uint32_t compute = 0;
    uint32_t topology_type = 0;   // D3D12_PRIMITIVE_TOPOLOGY_TYPE
    uint32_t num_render_targets = 0;
    uint32_t rtv_formats[8] = {};
    uint32_t dsv_format = 0;
    uint32_t sample_count = 0, sample_quality = 0, sample_mask = 0;
    uint32_t alpha_to_coverage = 0, independent_blend = 0;
    D3D12PsoBlend blend[8] = {};
    uint32_t fill_mode = 0, cull_mode = 0, front_ccw = 0, depth_bias = 0, depth_bias_clamp = 0;   // float bits
    uint32_t slope_scaled_depth_bias = 0, depth_clip = 0, multisample = 0, antialiased_line = 0;
    uint32_t forced_sample_count = 0, conservative = 0;
    uint32_t depth_enable = 0, depth_write_mask = 0, depth_func = 0;
    uint32_t stencil_enable = 0, stencil_read_mask = 0, stencil_write_mask = 0;
    uint32_t front_face[4] = {}, back_face[4] = {};   // fail, depth fail, pass, func
    uint32_t ib_strip_cut = 0;
    uint32_t num_elements = 0;
    D3D12PsoElement elements[kPsoMaxInputElements] = {};
};
static_assert(std::has_unique_object_representations_v<D3D12PsoState>, "D3D12PsoState must have no padding");
static_assert(sizeof(D3D12PsoState) % 4 == 0, "D3D12PsoState is written in 32-bit words");

// Zeroes what no pipeline reads (disabled blend factors, render targets past the count, stencil
// state with stencil off, compute's graphics state ...), so one pipeline has one line.
void NormalizePsoState(D3D12PsoState* s);
// FNV-1a 32 of the upper-cased semantic name ("TEXCOORD"); the converter reports "texcoord1".
uint32_t SemanticHash(std::string_view name);

// The emulation settings of a PSO with HS/DS/GS (DxilTranslator::TranslateEmulated): input
// topology from its topology type, and its input layout for the vertex stage's stage-in function.
DxilEmulation PsoEmulation(const D3D12PsoState& state);

struct D3D12PsoKey {
    // DXIL content hashes (DxilContentHash). Graphics: VS, PS, DS, HS, GS. Compute: CS in [0].
    uint64_t shaders[5] = {};
    uint64_t root_signature = 0;   // FNV-1a 64 of the serialized RTS0 blob; 0 = none
    D3D12PsoState state;

    bool operator==(const D3D12PsoKey& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
};
static_assert(std::has_unique_object_representations_v<D3D12PsoKey>, "D3D12PsoKey must have no padding");

struct D3D12PsoKeyHash {
    size_t operator()(const D3D12PsoKey& k) const;
};

// "D1\t<g|c>\t<vs>,<ps>,<ds>,<hs>,<gs>\t<rs>\t<state words, trailing zeros dropped>\t<check>".
std::string FormatPsoKey(const D3D12PsoKey& key);
bool ParsePsoKey(std::string_view line, D3D12PsoKey* out);

struct D3D12PsoListStats {
    uint32_t lines = 0, corrupt = 0, other_version = 0, duplicates = 0;
};

// Append-only list (seed first, then the user's file); one O_APPEND write per new line.
class D3D12PsoList {
public:
    void Open(const std::string& user_path, const std::string& seed_path = "");
    std::vector<D3D12PsoKey> Keys() const;
    size_t Size() const;
    bool Contains(const D3D12PsoKey& key) const;
    bool Add(const D3D12PsoKey& key);   // false: already listed, or the append failed
    D3D12PsoListStats Stats() const;

private:
    bool ReadLocked(const std::string& path);
    mutable std::mutex mu_;
    std::string user_path_;
    std::vector<D3D12PsoKey> keys_;
    std::unordered_set<D3D12PsoKey, D3D12PsoKeyHash> set_;
    D3D12PsoListStats stats_;
};

// DXIL / RTS0 bytes by content hash under <dir> (write once, atomic).
class DxilSourceStore {
public:
    explicit DxilSourceStore(std::string dir = "") : dir_(std::move(dir)) {}
    bool Enabled() const { return !dir_.empty(); }
    bool PutShader(uint64_t hash, const uint8_t* data, size_t size) const;
    bool GetShader(uint64_t hash, std::vector<uint8_t>& out) const;
    bool PutRootSignature(uint64_t hash, const std::vector<uint8_t>& blob) const;
    bool GetRootSignature(uint64_t hash, std::vector<uint8_t>& out) const;

private:
    std::string dir_;
};

struct D3D12PrepareStats {
    uint32_t listed = 0;      // keys in the list
    uint32_t translated = 0;  // pipelines whose every stage translated
    uint32_t built = 0;       // Metal pipelines built (compiled or straight from the archive)
    uint32_t from_archive = 0;
    uint32_t missing_source = 0;   // DXIL or root signature not in the source store
    uint32_t rejected = 0;    // a stage the converter refused
    uint32_t not_buildable = 0;   // translated, but the gpu core cannot build it (tessellation, geometry ...)
    uint32_t remembered = 0;  // skipped by a verdict of an earlier run (crash, timeout, refusal), any stage
    bool stopped = false;
    double seconds = 0.0;
    // Pipelines that did not get ready now. A remembered verdict is not news: the run that got it reported it.
    uint32_t Failed() const { return listed - std::min(listed, built + remembered); }
};

// Opens <cache_dir>/d3d12_guard/ (next to pso_archive_d3d12): one CompileGuard + NegativeCache
// shared by the converter (DxilTranslator::SetCompileGuard, keys "msc:<hash>") and the gpu core
// (gpu::GpuCompiler::SetCompileGuard, keys "pso:<identity>"). The negative file is reset when
// `tool_identity` (the translator's Identity(): converter version + the build of the library) or
// kD3D12GuardVersion changes. Turns the markers a crashed run left into "crash" verdicts first
// (RecoverCrashes); *recovered gets how many. nullptr when cache_dir is empty.
constexpr const char* kD3D12GuardVersion = "d3d12-guard 1";
std::shared_ptr<prep::CompileGuard> OpenD3D12CompileGuard(const std::string& cache_dir, const std::string& tool_identity,
                                                          size_t* recovered = nullptr);

// Rebuilds every listed pipeline with `threads` workers (0 = hardware concurrency - 1, max 8).
// The archive store of `device` should be open; it is flushed every kPrepareBatch pipelines, so a stop or a kill keeps
// what was built. `progress` is called from any worker, in no order. `stop` is asked before each pipeline.
constexpr size_t kPrepareBatch = 256;
D3D12PrepareStats PrepareD3D12Pipelines(D3D12Device& device, DxilTranslator& translator, const D3D12PsoList& list,
                                        const DxilSourceStore& sources, unsigned threads = 0,
                                        const std::function<void(uint32_t done, uint32_t total)>& progress = {},
                                        const std::function<bool()>& stop = {});

} // namespace macky::d3d12
