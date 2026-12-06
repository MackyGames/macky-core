#include "macky/formats/dbpf.hpp"
#include "macky/win32_vfs.hpp"

#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

namespace fs = std::filesystem;

namespace {

void WriteU32(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    std::memcpy(buf.data() + off, &v, 4);
}

void TestSyntheticDbpfAndRefPack(const fs::path& game_root) {
    // Build a minimal DBPF v1.1 (index v7.2) with 1 RefPack-compressed entry: "Hello, DBPF!!"
    // RefPack payload for "Hello, DBPF!!" (13 bytes):
    //   4-byte total size (24) + 0x10 0xFB + 3-byte BE uncomp size (13)
    //   + 0xE2 (lit 12 = (2+1)*4) "Hello, DBPF!" + 0xFD (stop + lit 1) "!"
    std::vector<uint8_t> entry_bytes = {
        24, 0, 0, 0,
        0x10, 0xFB,
        0x00, 0x00, 0x0D,
        0xE2, 'H', 'e', 'l', 'l', 'o', ',', ' ', 'D', 'B', 'P', 'F', '!',
        0xFD, '!'
    };
    assert(entry_bytes.size() == 24);

    const uint32_t data_offset = 96;
    const uint32_t idx_offset = data_offset + static_cast<uint32_t>(entry_bytes.size());
    std::vector<uint8_t> dbpf(idx_offset + 24, 0);

    std::memcpy(dbpf.data(), "DBPF", 4);
    WriteU32(dbpf, 4, 1);   // major
    WriteU32(dbpf, 8, 1);   // minor
    WriteU32(dbpf, 32, 7);  // index major
    WriteU32(dbpf, 36, 1);  // index count
    WriteU32(dbpf, 40, idx_offset);
    WriteU32(dbpf, 44, 24); // index size
    WriteU32(dbpf, 60, 2);  // index minor (7.2)

    std::memcpy(dbpf.data() + data_offset, entry_bytes.data(), entry_bytes.size());

    // Index entry (24 bytes)
    WriteU32(dbpf, idx_offset + 0, 0xCD7FE87Au);
    WriteU32(dbpf, idx_offset + 4, 1u);
    WriteU32(dbpf, idx_offset + 8, 2u);
    WriteU32(dbpf, idx_offset + 12, 3u);
    WriteU32(dbpf, idx_offset + 16, data_offset);
    WriteU32(dbpf, idx_offset + 20, static_cast<uint32_t>(entry_bytes.size()));

    fs::create_directories(game_root / "TSData" / "Res" / "Materials");
    {
        std::ofstream out(game_root / "TSData" / "Res" / "Materials" / "Materials.package", std::ios::binary);
        out.write(reinterpret_cast<const char*>(dbpf.data()), static_cast<std::streamsize>(dbpf.size()));
    }

    macky::formats::DbpfArchive archive;
    assert(archive.Open("C:\\tsdata\\res\\materials\\materials.package"));
    assert(archive.Entries().size() == 1);

    std::vector<uint8_t> decompressed;
    assert(archive.ReadEntryDecompressed(archive.Entries()[0], decompressed));
    std::string text(decompressed.begin(), decompressed.end());
    assert(text == "Hello, DBPF!!");
    archive.Close();
}

void TestIndexMinor1Uses20ByteEntries(const fs::path& game_root) {
    // Same layout as ui.package (index minor 1): 20-byte entries without the second instance word.
    const std::vector<uint8_t> payload = {'T', 'G', 'A', '!'};
    const uint32_t data_offset = 96;
    const uint32_t idx_offset = data_offset + static_cast<uint32_t>(payload.size());
    std::vector<uint8_t> dbpf(idx_offset + 20, 0);
    std::memcpy(dbpf.data(), "DBPF", 4);
    WriteU32(dbpf, 4, 1);
    WriteU32(dbpf, 8, 1);
    WriteU32(dbpf, 32, 7);
    WriteU32(dbpf, 36, 1);
    WriteU32(dbpf, 40, idx_offset);
    WriteU32(dbpf, 44, 20);
    WriteU32(dbpf, 60, 1); // index minor 1
    std::memcpy(dbpf.data() + data_offset, payload.data(), payload.size());
    WriteU32(dbpf, idx_offset + 0, 0x856DDBACu);
    WriteU32(dbpf, idx_offset + 4, 0x499DB772u);
    WriteU32(dbpf, idx_offset + 8, 0xEBC1F5EFu);
    WriteU32(dbpf, idx_offset + 12, data_offset);
    WriteU32(dbpf, idx_offset + 16, static_cast<uint32_t>(payload.size()));

    fs::create_directories(game_root / "TSData" / "Res" / "UI");
    {
        std::ofstream out(game_root / "TSData" / "Res" / "UI" / "ui.package", std::ios::binary);
        out.write(reinterpret_cast<const char*>(dbpf.data()), static_cast<std::streamsize>(dbpf.size()));
    }

    macky::formats::DbpfArchive archive;
    assert(archive.Open("C:\\tsdata\\res\\ui\\ui.package"));
    assert(archive.Entries().size() == 1);
    assert(archive.Entries()[0].instance_id == 0xEBC1F5EFu);
    std::vector<uint8_t> data;
    assert(archive.ReadEntryDecompressed(archive.Entries()[0], data));
    assert(data == payload);
}

std::vector<uint8_t> MakePackage(const std::vector<uint8_t>& payload) {
    const uint32_t data_offset = 96;
    const uint32_t idx_offset = data_offset + static_cast<uint32_t>(payload.size());
    std::vector<uint8_t> dbpf(idx_offset + 20, 0);
    std::memcpy(dbpf.data(), "DBPF", 4);
    WriteU32(dbpf, 36, 1);
    WriteU32(dbpf, 40, idx_offset);
    WriteU32(dbpf, 60, 1);
    std::memcpy(dbpf.data() + data_offset, payload.data(), payload.size());
    WriteU32(dbpf, idx_offset + 0, 0x11111111u);
    WriteU32(dbpf, idx_offset + 12, data_offset);
    WriteU32(dbpf, idx_offset + 16, static_cast<uint32_t>(payload.size()));
    return dbpf;
}

void TestMemoryAndHostFile(const fs::path& dir) {
    const std::vector<uint8_t> payload = {1, 2, 3, 4, 5};
    const std::vector<uint8_t> pkg = MakePackage(payload);

    macky::formats::DbpfArchive mem;
    assert(!mem.IsOpen());
    assert(mem.OpenMemory(pkg));
    assert(mem.IsOpen() && mem.Entries().size() == 1 && mem.Entries()[0].type_id == 0x11111111u);
    std::vector<uint8_t> out;
    assert(mem.ReadEntryRaw(mem.Entries()[0], out) && out == payload);
    mem.Close();
    assert(!mem.IsOpen() && mem.Entries().empty());

    const fs::path file = dir / "host.package";
    {
        std::ofstream f(file, std::ios::binary);
        f.write(reinterpret_cast<const char*>(pkg.data()), static_cast<std::streamsize>(pkg.size()));
    }
    macky::formats::DbpfArchive host;
    assert(host.OpenHostFile(file.string()));
    assert(host.Entries().size() == 1);
    assert(host.ReadEntryDecompressed(host.Entries()[0], out) && out == payload);
    assert(!host.OpenHostFile((dir / "missing.package").string()));
}

void TestRejectsBadInput() {
    macky::formats::DbpfArchive a;
    assert(!a.OpenMemory({}));                       // empty
    assert(!a.OpenMemory(std::vector<uint8_t>(96))); // no magic
    std::vector<uint8_t> pkg = MakePackage({1, 2, 3});
    WriteU32(pkg, 40, 0x7FFFFFF0u);                  // index beyond the file
    assert(!a.OpenMemory(pkg));
    pkg = MakePackage({1, 2, 3});
    WriteU32(pkg, 36, 0xFFFFFFFFu);                  // absurd entry count
    assert(!a.OpenMemory(pkg));
    assert(!a.IsOpen());

    // An entry that points past the end of the file cannot be read.
    pkg = MakePackage({1, 2, 3});
    assert(a.OpenMemory(pkg));
    macky::formats::DbpfEntry bad = a.Entries()[0];
    bad.size = 1000000;
    std::vector<uint8_t> out;
    assert(!a.ReadEntryRaw(bad, out));

    // RefPack: truncated and bad back-reference streams fail instead of reading out of range.
    std::vector<uint8_t> trunc = {10, 0, 0, 0, 0x10, 0xFB, 0, 0, 5, 0xE2};
    assert(!macky::formats::DbpfArchive::DecompressRefPack(trunc, out));
    std::vector<uint8_t> backref = {11, 0, 0, 0, 0x10, 0xFB, 0, 0, 5, 0x00, 0x05};
    assert(!macky::formats::DbpfArchive::DecompressRefPack(backref, out));
}

} // namespace

int main() {
    const fs::path temp_dir = fs::temp_directory_path() / "macky_dbpf_test";
    fs::remove_all(temp_dir);
    fs::create_directories(temp_dir);

    macky::Win32Vfs::Instance().SetGameRoot(temp_dir.string());
    TestSyntheticDbpfAndRefPack(temp_dir);
    TestIndexMinor1Uses20ByteEntries(temp_dir);
    TestMemoryAndHostFile(temp_dir);
    TestRejectsBadInput();

    fs::remove_all(temp_dir);
    std::cout << "[test_dbpf] All DBPF + RefPack tests passed.\n";
    return 0;
}
