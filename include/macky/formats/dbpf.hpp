#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace macky::formats {

struct DbpfEntry {
    uint32_t type_id = 0;
    uint32_t group_id = 0;
    uint32_t instance_id = 0;
    uint32_t instance_id2 = 0; // only in index 7.2 (minor 2)
    uint32_t offset = 0;
    uint32_t size = 0;
};

/**
 * Read-only DBPF (.package) archive reader (EA games: The Sims 2 and others).
 * Supports DBPF v1.x (index 7.0/7.1/7.2) and RefPack (0x10FB) decompression.
 *
 * Three ways in:
 *  - Open(): path resolved by macky-core's Win32 VFS (what a game running under the shims sees).
 *  - OpenHostFile(): a plain host path (tools, debugging); no VFS involved.
 *  - OpenMemory(): the whole package already in memory.
 */
class DbpfArchive {
public:
    DbpfArchive() = default;
    ~DbpfArchive() { Close(); }
    DbpfArchive(const DbpfArchive&) = delete;
    DbpfArchive& operator=(const DbpfArchive&) = delete;

    bool Open(const std::string& win_or_posix_path);
    bool OpenHostFile(const std::string& host_path);
    bool OpenMemory(std::vector<uint8_t> bytes);
    void Close();

    bool IsOpen() const { return mode_ != Mode::None; }
    const std::vector<DbpfEntry>& Entries() const { return entries_; }
    bool ReadEntryRaw(const DbpfEntry& entry, std::vector<uint8_t>& out_data) const;
    bool ReadEntryDecompressed(const DbpfEntry& entry, std::vector<uint8_t>& out_data) const;

    static bool IsRefPackCompressed(const std::vector<uint8_t>& raw);
    static bool DecompressRefPack(const std::vector<uint8_t>& compressed, std::vector<uint8_t>& out_data);

private:
    enum class Mode { None, Vfs, Host, Memory };
    bool ReadAt(uint64_t offset, void* dst, size_t n) const;
    bool ParseIndex();

    Mode mode_ = Mode::None;
    void* handle_ = nullptr; // macky::HANDLE (Vfs) or std::FILE* (Host)
    std::vector<uint8_t> memory_;
    std::vector<DbpfEntry> entries_;
};

} // namespace macky::formats
