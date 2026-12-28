#pragma once

// One line of the D3D12 pipeline list (d3d12_pso_list.hpp): its fields, its text and its validation. Plain C++ without Metal
// or the converter, so the shared cache and the seed tools also build it on Linux (tools/ci/build_seed_tools.sh).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

namespace macky::d3d12 {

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

// Stricter than ParsePsoKey, for lines that travel between Macs (shared cache, seeds, importer): the line is exactly what
// FormatPsoKey writes for a normalized key, and every enum, flag and count is in range. The Worker applies the same rules
// (infra/cache-worker/src/validate.ts): change both together.
bool IsShareablePsoKey(const D3D12PsoKey& key);
bool ParseShareablePsoLine(std::string_view line, D3D12PsoKey* out);

} // namespace macky::d3d12
