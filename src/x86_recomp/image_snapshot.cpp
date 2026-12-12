#include "macky/image_snapshot.hpp"

#include "macky/x64_recomp/pe64_loader.hpp"

#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace macky {
namespace {

constexpr char kMagic[8] = {'M', 'K', 'S', 'N', 'A', 'P', '0', '1'};   // u32 image base
constexpr char kMagic64[8] = {'M', 'K', 'S', 'N', 'A', 'P', '0', '2'}; // u64 image base (PE32+)
constexpr uint32_t kMaxRanges = 65536; // x64 snapshots keep only the runs of live code that differ from the file
constexpr uint32_t kMaxRangeBytes = 0x10000000u;

void SetError(std::string* error, const std::string& text) {
    if (error) *error = text;
}

} // namespace

std::string DecryptedSnapshotPath(const std::string& state_dir, const std::string& exe_sha256) {
    return state_dir + "/decrypted/" + exe_sha256 + ".snap";
}

uint32_t SnapshotBytesHash(const uint8_t* data, size_t size) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < size; ++i) h = (h ^ data[i]) * 16777619u;
    return h;
}

bool WriteImageSnapshot(const std::string& path, const ImageSnapshot& snap, std::string* error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::path(path).parent_path();
    if (!dir.empty()) {
        fs::create_directories(dir, ec);
        ::chmod(dir.c_str(), 0700);
    }
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            SetError(error, "cannot write " + tmp);
            return false;
        }
        ::chmod(tmp.c_str(), 0600);
        auto put32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
        if (snap.image_base > 0xFFFFFFFFull) {
            out.write(kMagic64, sizeof(kMagic64));
            put32(static_cast<uint32_t>(snap.image_base));
            put32(static_cast<uint32_t>(snap.image_base >> 32));
        } else {
            out.write(kMagic, sizeof(kMagic));
            put32(static_cast<uint32_t>(snap.image_base));
        }
        put32(static_cast<uint32_t>(snap.ranges.size()));
        for (const auto& r : snap.ranges) {
            put32(r.rva);
            put32(static_cast<uint32_t>(r.bytes.size()));
            put32(SnapshotBytesHash(r.bytes.data(), r.bytes.size()));
            out.write(reinterpret_cast<const char*>(r.bytes.data()), static_cast<std::streamsize>(r.bytes.size()));
        }
        if (!out) {
            SetError(error, "short write " + tmp);
            return false;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        SetError(error, "cannot move snapshot to " + path + ": " + ec.message());
        return false;
    }
    return true;
}

bool ReadImageSnapshot(const std::string& path, ImageSnapshot* snap, std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        SetError(error, "no snapshot at " + path);
        return false;
    }
    char magic[8]{};
    in.read(magic, sizeof(magic));
    auto get32 = [&](uint32_t& v) { return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), 4)); };
    uint32_t count = 0;
    ImageSnapshot s;
    const bool v1 = std::memcmp(magic, kMagic, sizeof(kMagic)) == 0, v2 = std::memcmp(magic, kMagic64, sizeof(kMagic64)) == 0;
    uint32_t base_lo = 0, base_hi = 0;
    if (!in || !(v1 || v2) || !get32(base_lo) || (v2 && !get32(base_hi)) || !get32(count) || count > kMaxRanges) {
        SetError(error, "not a snapshot: " + path);
        return false;
    }
    s.image_base = (static_cast<uint64_t>(base_hi) << 32) | base_lo;
    for (uint32_t i = 0; i < count; ++i) {
        ImageSnapshot::Range r;
        uint32_t size = 0, hash = 0;
        if (!get32(r.rva) || !get32(size) || !get32(hash) || size > kMaxRangeBytes) {
            SetError(error, "truncated snapshot: " + path);
            return false;
        }
        r.bytes.resize(size);
        if (!in.read(reinterpret_cast<char*>(r.bytes.data()), size) || SnapshotBytesHash(r.bytes.data(), size) != hash) {
            SetError(error, "damaged snapshot: " + path);
            return false;
        }
        s.ranges.push_back(std::move(r));
    }
    if (snap) *snap = std::move(s);
    return true;
}

bool ApplyImageSnapshot(PeImage& pe, const ImageSnapshot& snap, std::string* error) {
    if (snap.image_base != pe.ImageBase()) {
        SetError(error, "snapshot is for another image base");
        return false;
    }
    for (const auto& r : snap.ranges) {
        if (!pe.OverlayRva(r.rva, r.bytes.data(), r.bytes.size())) {
            SetError(error, "snapshot range outside the file's sections");
            return false;
        }
    }
    return true;
}

bool ApplyImageSnapshot(Pe64Image& pe, const ImageSnapshot& snap, std::string* error) {
    if (snap.image_base != pe.ImageBase()) {
        SetError(error, "snapshot is for another image base");
        return false;
    }
    for (const auto& r : snap.ranges) {
        if (!pe.OverlayRva(r.rva, r.bytes.data(), r.bytes.size())) {
            SetError(error, "snapshot range outside the file's sections");
            return false;
        }
    }
    return true;
}

} // namespace macky
