#include "macky/formats/dbpf.hpp"
#include "macky/win32_vfs.hpp"

#include <cstdio>
#include <cstring>

namespace macky::formats {

namespace {

uint32_t ReadU32LE(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

} // namespace

bool DbpfArchive::ReadAt(uint64_t offset, void* dst, size_t n) const {
    if (n == 0) {
        return mode_ != Mode::None;
    }
    switch (mode_) {
    case Mode::Memory:
        if (offset > memory_.size() || n > memory_.size() - offset) return false;
        std::memcpy(dst, memory_.data() + offset, n);
        return true;
    case Mode::Host: {
        auto* f = static_cast<std::FILE*>(handle_);
        if (fseeko(f, static_cast<off_t>(offset), SEEK_SET) != 0) return false;
        return std::fread(dst, 1, n, f) == n;
    }
    case Mode::Vfs: {
        auto h = static_cast<macky::HANDLE>(handle_);
        macky::LONG hi = static_cast<macky::LONG>(offset >> 32);
        macky::SetLastError(0); // 0xFFFFFFFF in the low word is only an error when GetLastError says so
        if (macky::SetFilePointer(h, static_cast<macky::LONG>(offset & 0xFFFFFFFFu), &hi, macky::FILE_BEGIN) ==
                macky::INVALID_SET_FILE_POINTER &&
            macky::GetLastError() != 0) {
            return false;
        }
        macky::DWORD br = 0;
        return macky::ReadFile(h, dst, static_cast<macky::DWORD>(n), &br, nullptr) == macky::WIN32_TRUE && br == n;
    }
    case Mode::None:
        break;
    }
    return false;
}

bool DbpfArchive::Open(const std::string& win_or_posix_path) {
    Close();
    macky::HANDLE h = macky::CreateFileA(
        win_or_posix_path.c_str(), macky::GENERIC_READ, macky::FILE_SHARE_READ, nullptr,
        macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == macky::INVALID_HANDLE_VALUE) {
        return false;
    }
    handle_ = h;
    mode_ = Mode::Vfs;
    if (!ParseIndex()) {
        Close();
        return false;
    }
    return true;
}

bool DbpfArchive::OpenHostFile(const std::string& host_path) {
    Close();
    std::FILE* f = std::fopen(host_path.c_str(), "rb");
    if (!f) {
        return false;
    }
    handle_ = f;
    mode_ = Mode::Host;
    if (!ParseIndex()) {
        Close();
        return false;
    }
    return true;
}

bool DbpfArchive::OpenMemory(std::vector<uint8_t> bytes) {
    Close();
    memory_ = std::move(bytes);
    mode_ = Mode::Memory;
    if (!ParseIndex()) {
        Close();
        return false;
    }
    return true;
}

bool DbpfArchive::ParseIndex() {
    uint8_t hdr[96]{};
    if (!ReadAt(0, hdr, sizeof(hdr))) {
        return false;
    }
    if (std::memcmp(hdr, "DBPF", 4) != 0) {
        return false;
    }

    const uint32_t idx_count = ReadU32LE(hdr + 36);
    const uint32_t idx_offset = ReadU32LE(hdr + 40);
    const uint32_t idx_minor = ReadU32LE(hdr + 60);
    // Index 7.0 and 7.1 (minor 0/1) use 20-byte entries; only 7.2 (minor 2) adds the second
    // instance word. Base/EP ui.package are minor 1 (index size / count = 20), Materials.package is minor 2.
    const uint32_t entry_stride = (idx_minor == 2) ? 24u : 20u;

    if (idx_count == 0) {
        return true;
    }
    // Guard against absurd counts from a corrupt header before allocating.
    if (idx_count > (1u << 24)) {
        return false;
    }
    std::vector<uint8_t> idx_buf(static_cast<size_t>(idx_count) * entry_stride);
    if (!ReadAt(idx_offset, idx_buf.data(), idx_buf.size())) {
        return false;
    }

    entries_.reserve(idx_count);
    for (uint32_t i = 0; i < idx_count; ++i) {
        const uint8_t* rec = idx_buf.data() + static_cast<size_t>(i) * entry_stride;
        DbpfEntry e;
        e.type_id = ReadU32LE(rec + 0);
        e.group_id = ReadU32LE(rec + 4);
        e.instance_id = ReadU32LE(rec + 8);
        if (entry_stride == 24u) {
            e.instance_id2 = ReadU32LE(rec + 12);
            e.offset = ReadU32LE(rec + 16);
            e.size = ReadU32LE(rec + 20);
        } else {
            e.offset = ReadU32LE(rec + 12);
            e.size = ReadU32LE(rec + 16);
        }
        entries_.push_back(e);
    }
    return true;
}

void DbpfArchive::Close() {
    if (mode_ == Mode::Vfs && handle_) {
        macky::CloseHandle(static_cast<macky::HANDLE>(handle_));
    } else if (mode_ == Mode::Host && handle_) {
        std::fclose(static_cast<std::FILE*>(handle_));
    }
    handle_ = nullptr;
    mode_ = Mode::None;
    memory_.clear();
    memory_.shrink_to_fit();
    entries_.clear();
}

bool DbpfArchive::ReadEntryRaw(const DbpfEntry& entry, std::vector<uint8_t>& out_data) const {
    if (mode_ == Mode::None) {
        return false;
    }
    out_data.resize(entry.size);
    return ReadAt(entry.offset, out_data.data(), entry.size);
}

bool DbpfArchive::IsRefPackCompressed(const std::vector<uint8_t>& raw) {
    if (raw.size() < 9) {
        return false;
    }
    const uint32_t declared_sz = ReadU32LE(raw.data());
    return declared_sz == raw.size() && (raw[4] & 0x1Eu) == 0x10u && raw[5] == 0xFBu;
}

bool DbpfArchive::DecompressRefPack(const std::vector<uint8_t>& compressed, std::vector<uint8_t>& out_data) {
    if (!IsRefPackCompressed(compressed)) {
        return false;
    }

    size_t pos = 4;
    const uint8_t flags = compressed[pos];
    pos += 2; // skip flags + 0xFB

    uint32_t uncomp_len = 0;
    if (flags & 0x80u) {
        if (pos + 4 > compressed.size()) return false;
        uncomp_len = (static_cast<uint32_t>(compressed[pos]) << 24) |
                     (static_cast<uint32_t>(compressed[pos + 1]) << 16) |
                     (static_cast<uint32_t>(compressed[pos + 2]) << 8) |
                     static_cast<uint32_t>(compressed[pos + 3]);
        pos += 4;
    } else {
        if (pos + 3 > compressed.size()) return false;
        uncomp_len = (static_cast<uint32_t>(compressed[pos]) << 16) |
                     (static_cast<uint32_t>(compressed[pos + 1]) << 8) |
                     static_cast<uint32_t>(compressed[pos + 2]);
        pos += 3;
    }

    out_data.clear();
    out_data.reserve(uncomp_len);

    auto copy_backref = [&](size_t offset, size_t count) -> bool {
        if (offset == 0 || offset > out_data.size()) {
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            out_data.push_back(out_data[out_data.size() - offset]);
        }
        return true;
    };

    while (pos < compressed.size()) {
        const uint8_t b0 = compressed[pos++];
        if (b0 < 0x80u) {
            if (pos >= compressed.size()) return false;
            const uint8_t b1 = compressed[pos++];
            const size_t lit = b0 & 0x03u;
            if (pos + lit > compressed.size()) return false;
            out_data.insert(out_data.end(), compressed.begin() + pos, compressed.begin() + pos + lit);
            pos += lit;
            const size_t copy_len = ((b0 & 0x1Cu) >> 2u) + 3u;
            const size_t offset = ((static_cast<size_t>(b0 & 0x60u)) << 3u) + b1 + 1u;
            if (!copy_backref(offset, copy_len)) return false;
        } else if (b0 < 0xC0u) {
            if (pos + 2 > compressed.size()) return false;
            const uint8_t b1 = compressed[pos++];
            const uint8_t b2 = compressed[pos++];
            const size_t lit = (b1 >> 6u) & 0x03u;
            if (pos + lit > compressed.size()) return false;
            out_data.insert(out_data.end(), compressed.begin() + pos, compressed.begin() + pos + lit);
            pos += lit;
            const size_t copy_len = (b0 & 0x3Fu) + 4u;
            const size_t offset = ((static_cast<size_t>(b1 & 0x3Fu)) << 8u) + b2 + 1u;
            if (!copy_backref(offset, copy_len)) return false;
        } else if (b0 < 0xE0u) {
            if (pos + 3 > compressed.size()) return false;
            const uint8_t b1 = compressed[pos++];
            const uint8_t b2 = compressed[pos++];
            const uint8_t b3 = compressed[pos++];
            const size_t lit = b0 & 0x03u;
            if (pos + lit > compressed.size()) return false;
            out_data.insert(out_data.end(), compressed.begin() + pos, compressed.begin() + pos + lit);
            pos += lit;
            const size_t copy_len = ((static_cast<size_t>(b0 & 0x0Cu)) << 6u) + b3 + 5u;
            const size_t offset = ((static_cast<size_t>(b0 & 0x10u)) << 12u) + (static_cast<size_t>(b1) << 8u) + b2 + 1u;
            if (!copy_backref(offset, copy_len)) return false;
        } else if (b0 < 0xFCu) {
            const size_t lit = ((b0 & 0x1Fu) + 1u) * 4u;
            if (pos + lit > compressed.size()) return false;
            out_data.insert(out_data.end(), compressed.begin() + pos, compressed.begin() + pos + lit);
            pos += lit;
        } else {
            const size_t lit = b0 & 0x03u;
            if (pos + lit > compressed.size()) return false;
            out_data.insert(out_data.end(), compressed.begin() + pos, compressed.begin() + pos + lit);
            pos += lit;
            break;
        }
    }

    if (out_data.size() > uncomp_len) {
        out_data.resize(uncomp_len);
    }
    return out_data.size() == uncomp_len;
}

bool DbpfArchive::ReadEntryDecompressed(const DbpfEntry& entry, std::vector<uint8_t>& out_data) const {
    std::vector<uint8_t> raw;
    if (!ReadEntryRaw(entry, raw)) {
        return false;
    }
    if (IsRefPackCompressed(raw)) {
        return DecompressRefPack(raw, out_data);
    }
    out_data = std::move(raw);
    return true;
}

} // namespace macky::formats
