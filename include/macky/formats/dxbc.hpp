#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace macky::formats {

/// One chunk of a DXBC container (fourcc + payload location inside the blob).
struct DxbcChunk {
    std::string fourcc;
    size_t offset = 0; // payload start (after the 8-byte chunk header)
    size_t size = 0;
};

/// Metadata of a DXBC container that carries DXIL (shader model 6.x).
struct DxilInfo {
    std::string stage;        // "ps", "vs", "cs", ... ("kindN" if unknown)
    std::string sm;           // "6.2"
    uint64_t feature_flags = 0; // SFI0 chunk (0 when absent)
    std::string module_hash;  // 32 hex chars from the HASH chunk, "" when absent
    std::vector<DxbcChunk> chunks; // in container order

    /// Names of the SFI0 bits that are set, in bit order.
    std::vector<std::string> FlagNames() const;
    /// Comma-joined FlagNames(), or "-" when none (the manifest convention).
    std::string FlagsString() const;
    const DxbcChunk* FindChunk(const char* fourcc) const;
};

/// Name of one SFI0 bit (a single-bit mask), or nullptr when unknown.
const char* Sfi0FlagName(uint64_t bit);
inline constexpr uint64_t kSfi0RayQuery = 0x100000;

/// DXIL program kind (high 16 bits of the DXIL part's program version) -> stage name.
std::string DxilStageName(uint32_t kind);

/// Parses the container header, chunk table and the HASH, SFI0 and DXIL chunks.
/// Fails (false + error) on a bad magic/version/size, truncated chunks, or when there is no DXIL chunk (DXBC SM5).
bool ParseDxbc(const uint8_t* data, size_t size, DxilInfo& out, std::string* error = nullptr);
inline bool ParseDxbc(const std::vector<uint8_t>& blob, DxilInfo& out, std::string* error = nullptr) {
    return ParseDxbc(blob.data(), blob.size(), out, error);
}

/// True when the buffer starts with the DXBC magic.
bool LooksLikeDxbc(const uint8_t* data, size_t size);

/**
 * BANG engine ".hlslc" (version 7): engine header followed by a DXBC container.
 * Layout: u32 version=7, wstr source .hlsl, wstr entry point, u32 engine stage (0 VS, 1 PS, 2 GS,
 * 3 HS, 4 DS, 5 CS; VS and PS are swapped relative to DXIL), u32 unknown, u8 unknown,
 * u32 n_defines + n x (wstr name, wstr value), u32 n_includes + n x (wstr path, 16-byte SYSTEMTIME),
 * u32[3] numthreads, u32 unknown, u8[3] unknown, u32 dxbc_size, DXBC, 52-byte trailer.
 * wstr = u32 char count + UTF-16LE (no terminator); decoded here to UTF-8.
 */
struct Hlslc {
    std::string source;
    std::string entry_point;
    uint32_t header_stage = 0;
    std::vector<std::pair<std::string, std::string>> defines;
    std::vector<std::string> includes;
    uint32_t numthreads[3] = {0, 0, 0};
    std::vector<uint8_t> dxbc; // the DXBC container, copied out
    DxilInfo info;             // parsed from `dxbc`
};

/// Parses an .hlslc. Also checks that the engine stage matches the DXIL stage.
bool ParseHlslc(const uint8_t* data, size_t size, Hlslc& out, std::string* error = nullptr);
inline bool ParseHlslc(const std::vector<uint8_t>& blob, Hlslc& out, std::string* error = nullptr) {
    return ParseHlslc(blob.data(), blob.size(), out, error);
}

/// Engine stage id of an .hlslc header -> "vs"/"ps"/... ("" when unknown).
const char* HlslcStageName(uint32_t header_stage);

} // namespace macky::formats
