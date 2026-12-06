#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace macky::formats {

/**
 * BAR v6 archive (BANG engine: Age of Empires / Age of Mythology Retold), little-endian,
 * verified on ShaderCacheDX12.bar:
 *
 *   0x000 char[4] "ESPN" | 0x004 u32 version = 6 | 0x008 u32 0x44332211 (byte-order mark)
 *   0x114 u32 checksum (unidentified algorithm, not validated) | 0x118 u32 file count
 *   0x120 u64 file table offset | 0x130 file data
 *   table: wstr root folder, u32 entry count, per entry:
 *     u64 offset, u32 size_on_disk, u32 size_uncompressed, u32 size_in_memory, wstr path, u32 compression
 *   wstr = u32 char count + UTF-16LE (no terminator); names are decoded to UTF-8.
 *
 * Only uncompressed entries (compression 0) can be read; others are listed but Read() fails.
 */
struct BarEntry {
    std::string name; // as stored, with backslashes
    uint64_t offset = 0;
    uint32_t size = 0;
    uint32_t size_uncompressed = 0;
    uint32_t size_in_memory = 0;
    uint32_t compression = 0;

    /// `name` with '\' replaced by '/'.
    std::string NormalizedName() const;
};

class Bar {
public:
    Bar() = default;
    ~Bar() { Close(); }
    Bar(const Bar&) = delete;
    Bar& operator=(const Bar&) = delete;

    /// Opens a host file read-only; only the header and table are read now, entries on demand.
    bool Open(const std::string& host_path, std::string* error = nullptr);
    /// Takes the whole archive from memory.
    bool OpenMemory(std::vector<uint8_t> bytes, std::string* error = nullptr);
    void Close();

    bool IsOpen() const { return mode_ != Mode::None; }
    const std::string& Root() const { return root_; }
    uint32_t Checksum() const { return checksum_; }
    const std::vector<BarEntry>& Entries() const { return entries_; }
    /// Index of the entry whose normalized name equals `name` (case-sensitive), or -1.
    int Find(const std::string& name) const;

    bool Read(const BarEntry& entry, std::vector<uint8_t>& out, std::string* error = nullptr) const;

private:
    enum class Mode { None, Host, Memory };
    bool ReadAt(uint64_t offset, void* dst, size_t n) const;
    bool ParseHeaderAndTable(uint64_t total_size, std::string* error);

    Mode mode_ = Mode::None;
    void* file_ = nullptr; // std::FILE*
    std::vector<uint8_t> memory_;
    std::string root_;
    uint32_t checksum_ = 0;
    std::vector<BarEntry> entries_;
};

/// Builds an uncompressed BAR v6 (for tests and tools). Entry names are stored as given.
std::vector<uint8_t> BuildBar(const std::string& root,
                              const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files);

} // namespace macky::formats
