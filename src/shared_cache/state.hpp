// Internal helpers shared by shared_cache.cpp and seed_update.cpp (not a public header): small file
// utilities and the "already sent" state under <state_dir>/cache_compartida/.
#pragma once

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

// pso_enviado.txt: Fnv64 (hex) of every normalized P2 line already sent or already known by the Worker side.
std::unordered_set<uint64_t> LoadSentPso(const std::string& state_dir);
void AppendSentPso(const std::string& state_dir, const std::vector<uint64_t>& hashes);

// Coverage baseline of what was sent (or came from a signed seed), tied to one exe hash.
struct CovBaseline {
    std::string bits;                          // bitmap, same layout as exec.bin
    std::unordered_set<std::string> edges;     // "kind from to" lines
};
CovBaseline LoadBaseline(const std::string& state_dir, const std::string& sha256, size_t bitmap_size);
void SaveBaseline(const std::string& state_dir, const std::string& sha256, const CovBaseline& b, const std::vector<std::string>& new_edges);

// Normalized P2 lines of a list file (corrupt ones dropped), file order, no duplicates.
std::vector<std::string> NormalizedPsoLines(const std::string& text);

}  // namespace macky::shared_cache::detail
