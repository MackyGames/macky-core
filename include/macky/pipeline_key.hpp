#pragma once

// Pipeline key of the Metal backend and the per-user pipeline list built from it.
//
// Design taken from NX2Apple (docs/development.md, "Prewarm lists", "The prepare step",
// "Pipeline bases and the pipeline archive"), reimplemented: the backend appends one line per
// pipeline it builds that no list has yet (`pso_user.tsv`, grows only, nothing is ever
// trimmed); every start rebuilds the whole list in parallel before the first frame. A line
// names shaders by the content hash of their ORIGINAL D3D9 bytecode (never the MSL we generate
// nor the translator version) and holds the normalized fixed pipeline state: no compiled code,
// no game bytes and nothing personal, so a list recorded on one Mac works on any other and on
// later translators (bundle seed list, committed per game).

#include "macky/render_core.hpp"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace macky {

constexpr uint32_t kPsoKeyMaxAttrs = 20;  // programmable: v0..v15; fixed function: up to kGpuAttrCount (17) slots
constexpr uint32_t kPsoKeyZeroFormat = 0xFFu; // attribute fed by the zero stream (no element)
constexpr uint32_t kPsoKeyVersion = 2;        // first token of every list line ("P2"); 1 had no flat / sample-variant fields
constexpr uint32_t kPsoKeyProgrammable = 0x80000000u; // ff_bits of a programmable vertex stage

// Plain bytes (no padding, zero-initialised), compared with memcmp and hashed over 64-bit
// words: no heap allocation per Draw. Everything a MTLRenderPipelineDescriptor needs besides
// the shader functions (which the shader hashes and the masks below select).
struct PipelineKey {
    uint64_t vertex_shader = 0, pixel_shader = 0; // CreateShader handles (bytecode hashes); 0 = fixed function
    uint32_t ff_bits = 0;                         // FF function constants (programmable: kPsoKeyProgrammable)
    uint32_t attr_count = 0;
    uint32_t attrs[kPsoKeyMaxAttrs] = {};         // reg/slot | format << 8 | stream << 16
    uint32_t attr_offsets[kPsoKeyMaxAttrs] = {};
    uint32_t stream_mask = 0;                     // streams bound (stride below)
    uint32_t strides[kGpuMaxStreams] = {};
    uint32_t blend = 0;                           // 0 = off, else 1
    uint32_t blend_rgb = 0, blend_alpha = 0;      // src | dst << 8 | op << 16
    uint32_t write_mask = 0;                      // D3DCOLORWRITEENABLE per render target (4 bits each, RT0 low)
    uint32_t color_formats[kGpuMaxRenderTargets] = {}; // MTLPixelFormat per colour attachment (0 = none)
    uint32_t depth_format = 0;                    // MTLPixelFormat
    uint32_t sample_count = 1;
    uint32_t float_rt_mask = 0;                   // pixel shader colour outputs written unclamped (MACKY_RT<n>_FLOAT)
    uint32_t flat_shade = 0;                      // 1: fixed-function fragment variant for D3DSHADE_FLAT (ff_fragment_flat)
    uint32_t dec_masks = 0;                       // vertex inputs read as 10-10-10-2: udec3 mask | dec3n mask << 16
    uint32_t step_rates[kGpuMaxStreams] = {};     // 0 = per vertex, n = per instance every n (instancing)

    bool operator==(const PipelineKey& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
};
static_assert(std::has_unique_object_representations_v<PipelineKey>, "PipelineKey must have no padding bytes");
static_assert(sizeof(PipelineKey) % 8 == 0, "PipelineKey is hashed in 64-bit words");

// Zeroes what no pipeline reads, so one pipeline has one key (and one list line): blend off
// clears its factors, a colour target with no format clears its write-mask nibble, unused
// streams clear stride and step rate. Applied to live keys and to every key read from a list.
void NormalizePipelineKey(PipelineKey* key);

struct PipelineKeyHash {
    size_t operator()(const PipelineKey& k) const;
};

// One list line, without the trailing newline: "P1\t<hex fields...>\t<check>". The check is an
// FNV-1a of everything before it, so a line damaged inside still reads as corrupt.
std::string FormatPipelineKey(const PipelineKey& key);
// False: corrupt, truncated, another format version, or fields out of range.
bool ParsePipelineKey(std::string_view line, PipelineKey* out);

struct PsoListStats {
    uint32_t lines = 0;      // non-empty, non-comment lines read
    uint32_t corrupt = 0;    // lines that did not parse (kept in the file, ignored)
    uint32_t other_version = 0; // intact lines of another format version (ignored, not corrupt)
    uint32_t duplicates = 0; // valid lines whose key was already known
};

// Append-only list of pipeline keys: seed list (bundle, read-only) first, then the user's file.
// Add() appends one line with a single O_APPEND write, so a crash leaves a whole line or a torn
// last line that the next read ignores (and the next append starts on a fresh line).
class PsoList {
public:
    // Reads `seed_path` (may be empty / absent) and `user_path`; remembers user_path for Add().
    void Open(const std::string& user_path, const std::string& seed_path = "");
    bool UserFileExisted() const { return user_existed_; }
    // Reads one more list file into the set (no user file involved); false if it cannot be opened.
    bool LoadFile(const std::string& path);
    // Keys in load order (seed, then user), then those added since.
    std::vector<PipelineKey> Keys() const;
    size_t Size() const;
    bool Contains(const PipelineKey& key) const;
    // False when the key was already in the list or the append failed.
    bool Add(const PipelineKey& key);
    PsoListStats Stats() const;

private:
    bool ReadLocked(const std::string& path); // mu_ held
    mutable std::mutex mu_;
    std::string user_path_;
    bool user_existed_ = false;
    std::vector<PipelineKey> keys_;
    std::unordered_set<PipelineKey, PipelineKeyHash> set_;
    PsoListStats stats_;
};

// Seed-list export: the keys of `paths` (a user's pso_user.tsv, other seeds), normalized and
// deduplicated in first-seen order, as the text of a pso_manifest.tsv. Corrupt lines are dropped.
// The text holds only shader-bytecode hashes and pipeline state (what FormatPipelineKey writes).
std::string ExportPsoSeed(const std::vector<std::string>& paths, PsoListStats* stats = nullptr);

} // namespace macky
