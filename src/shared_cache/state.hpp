// Internal helpers shared by shared_cache.cpp and seed_update.cpp (not a public header): small file
// utilities and the "already sent" state under <state_dir>/cache_compartida/.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

namespace macky::shared_cache::detail {

namespace fs = std::filesystem;

bool ReadFile(const fs::path& p, std::string* out);
// tmp + rename: a crash leaves the old file or the new one.
bool WriteAtomic(const fs::path& p, const std::string& data);
uint64_t Fnv64(const std::string& s);
std::string Sha256Hex(const std::string& data);
std::string Base64(const std::string& data);
bool Gzip(const std::string& in, std::string* out);
bool Gunzip(const std::string& in, size_t limit, std::string* out);
bool IsEdgeLine(const std::string& line); // "kind hex hex", same as the Worker / importer

fs::path CacheDir(const std::string& state_dir); // <state_dir>/cache_compartida
fs::path QueueDir(const std::string& state_dir);

// pso_enviado.txt: Fnv64 (hex) of every normalized pipeline line already sent or already known by the Worker side.
std::unordered_set<uint64_t> LoadSentPso(const std::string& state_dir);
void AppendSentPso(const std::string& state_dir, const std::vector<uint64_t>& hashes);

// Coverage baseline of what was sent (or came from a signed seed), tied to one exe hash.
struct CovBaseline {
    std::string bits;                          // bitmap, same layout as exec.bin
    std::unordered_set<std::string> edges;     // "kind from to" lines
};
CovBaseline LoadBaseline(const std::string& state_dir, const std::string& sha256, size_t bitmap_size);
void SaveBaseline(const std::string& state_dir, const std::string& sha256, const CovBaseline& b, const std::vector<std::string>& new_edges);

// The two pipeline lists: Direct3D 9 (P2, macky/pipeline_key.hpp) and Direct3D 12 (D1, macky/d3d12/d3d12_pso_key.hpp).
struct PsoFormat {
    const char* user_file;   // in the shader cache folder: what the game learned
    const char* seed_file;   // in a signed seed and in the game repo's data/
    const char* user_header; // first line of a new user file
    const char* seed_header;
    bool (*normalize)(const std::string& line, std::string* out);   // false: corrupt, or not something to share
};
const std::array<PsoFormat, 2>& PsoFormats();

// Normalized lines of a list file (corrupt ones dropped), file order, no duplicates.
std::vector<std::string> NormalizedPsoLines(const PsoFormat& format, const std::string& text);

}  // namespace macky::shared_cache::detail
