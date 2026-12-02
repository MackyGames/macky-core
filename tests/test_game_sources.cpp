// game_sources (Steam libraries, bottles, mounted discs, exe protection) and the msvcrt printf
// formatter of the x86 shims (src/x86_recomp/x86_shims_crt_printf.cpp). Everything runs on
// synthetic files in a temporary folder: no game file is needed.
#include "macky/game_sources.hpp"

#include "../src/x86_recomp/x86_shims_crt_printf.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;
using namespace macky::sources;

namespace {

void WriteFile(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

void TestKeyValues() {
    KvNode root;
    assert(ParseKeyValues("\"AppState\"\n{\n\t\"appid\"\t\t\"3314070\"\n\t\"name\" \"A \\\"quoted\\\" name\" // comment\n"
                          "\t\"UserConfig\" { \"language\" \"english\" }\n}\n",
                          root));
    const KvNode* st = root.Child("appstate"); // case-insensitive
    assert(st && st->is_block);
    assert(st->Get("appid") == "3314070");
    assert(st->Get("name") == "A \"quoted\" name");
    assert(st->Child("UserConfig") && st->Child("UserConfig")->Get("language") == "english");
    assert(st->Get("missing").empty());
    KvNode bad;
    assert(!ParseKeyValues("\"a\" { \"b\" \"c\" ", bad));  // unbalanced
    assert(!ParseKeyValues("\"a\" }", bad));
}

void TestSteam(const fs::path& tmp) {
    const fs::path root = tmp / "Steam";
    const fs::path lib2 = tmp / "Ext" / "SteamLibrary";
    const fs::path lib_old = tmp / "Old";
    WriteFile(root / "steamapps/libraryfolders.vdf",
              "\"libraryfolders\"\n{\n \"0\" { \"path\" \"" + root.string() + "\" \"apps\" { \"228980\" \"1\" } }\n"
              " \"1\" { \"path\" \"" + lib2.string() + "\" \"label\" \"Ext\" }\n"
              " \"2\" \"" + lib_old.string() + "\"\n \"3\" { \"path\" \"" + (tmp / "gone").string() + "\" }\n}\n");
    fs::create_directories(lib_old);
    WriteFile(lib2 / "steamapps/appmanifest_3314070.acf",
              "\"AppState\" { \"appid\" \"3314070\" \"name\" \"Game\" \"StateFlags\" \"4\" \"installdir\" \"Game Dir\" \"buildid\" \"18015495\" }");
    fs::create_directories(lib2 / "steamapps/common/Game Dir");
    // A manifest whose folder is missing (half-uninstalled) is skipped.
    WriteFile(root / "steamapps/appmanifest_42.acf", "\"AppState\" { \"installdir\" \"Nope\" }");

    const auto libs = SteamLibraries(root.string());
    assert(libs.size() == 3); // root, Ext (new format), Old (old format); the missing one is dropped
    assert(libs[0] == root.string());
    SteamApp app;
    assert(FindSteamApp(libs, 3314070, app));
    assert(app.library == lib2.string());
    assert(app.install_dir == (lib2 / "steamapps/common/Game Dir").string());
    assert(app.name == "Game" && app.build_id == "18015495" && app.fully_installed);
    assert(!FindSteamApp(libs, 42, app));
    assert(!FindSteamApp(libs, 7, app));
    // No libraryfolders.vdf: only the root.
    assert(SteamLibraries(lib2.string()).size() == 1);
}

void TestBottlesAndVolumes(const fs::path& tmp) {
    const fs::path bottles = tmp / "Bottles";
    fs::create_directories(bottles / "EA App/drive_c/Program Files/EA Games/Game UC");
    fs::create_directories(bottles / "Other/drive_c/Program Files (x86)");
    fs::create_directories(bottles / "NotABottle");
    const auto cs = FindBottleDriveCs({bottles.string()});
    std::vector<std::string> mine;
    for (const auto& c : cs)
        if (c.rfind(bottles.string(), 0) == 0) mine.push_back(c);
    assert(mine.size() == 2);
    const auto hits = FindInBottles(mine, {"Program Files/EA Games/Game UC", "Program Files (x86)/EA Games/Game UC"});
    assert(hits.size() == 1 && hits[0] == (bottles / "EA App/drive_c/Program Files/EA Games/Game UC").string());

    const fs::path vols = tmp / "Volumes";
    WriteFile(vols / "GAME_DISC1/AUTORUN.INF", "[autorun]\n");
    WriteFile(vols / "GAME_DISC1/Setup.exe", "MZ");
    WriteFile(vols / "Other/autorun.inf", "");
    setenv("MACKY_VOLUMES_ROOT", vols.c_str(), 1);
    const auto discs = FindMountedVolumesWith({"autorun.inf", "SETUP.EXE"});
    unsetenv("MACKY_VOLUMES_ROOT");
    assert(discs.size() == 1 && discs[0] == (vols / "GAME_DISC1").string());
}

// Minimal PE32: headers + one import descriptor in the first section. `entry_sec` holds the entry.
std::string MakePe(const std::vector<std::string>& sec_names, size_t entry_sec, uint32_t chars = 0x0122) {
    std::vector<uint8_t> f(0x400 + 0x200 * sec_names.size(), 0);
    auto w16 = [&f](size_t o, uint16_t v) { f[o] = v & 0xFF; f[o + 1] = v >> 8; };
    auto w32 = [&f](size_t o, uint32_t v) { for (int i = 0; i < 4; ++i) f[o + i] = (v >> (8 * i)) & 0xFF; };
    f[0] = 'M'; f[1] = 'Z';
    w32(0x3C, 0x80);
    w32(0x80, 0x00004550);
    w16(0x84, 0x14C);
    w16(0x86, static_cast<uint16_t>(sec_names.size()));
    w32(0x88, 0x67F42B1E);
    w16(0x94, 0xE0);
    w16(0x96, static_cast<uint16_t>(chars));
    const size_t opt = 0x98;
    w16(opt, 0x10B);
    w32(opt + 16, 0x1000 + 0x1000 * static_cast<uint32_t>(entry_sec) + 0x10); // entry
    w32(opt + 28, 0xA0000000);
    w32(opt + 56, 0x1000 + 0x1000 * static_cast<uint32_t>(sec_names.size()));
    w16(opt + 70, 0x8140);
    w32(opt + 96 + 8, 0x1000 + 0x100);  // import directory in the first section
    w32(opt + 96 + 40, 0x1000 + 0x180); // a base relocation directory
    w32(opt + 96 + 44, 8);
    const size_t st = opt + 0xE0;
    for (size_t i = 0; i < sec_names.size(); ++i) {
        std::memcpy(&f[st + 40 * i], sec_names[i].c_str(), std::min<size_t>(8, sec_names[i].size()));
        w32(st + 40 * i + 8, 0x1000);
        w32(st + 40 * i + 12, 0x1000 + 0x1000 * static_cast<uint32_t>(i));
        w32(st + 40 * i + 16, 0x200);
        w32(st + 40 * i + 20, 0x400 + 0x200 * static_cast<uint32_t>(i));
        w32(st + 40 * i + 36, 0x60000020);
    }
    // Import descriptors at file 0x400 + 0x100: two DLLs, then a zero descriptor.
    w32(0x500 + 12, 0x1000 + 0x140);
    w32(0x500 + 20 + 12, 0x1000 + 0x150);
    std::memcpy(&f[0x540], "steam_api.dll", 13);
    std::memcpy(&f[0x550], "KERNEL32.dll", 12);
    return std::string(f.begin(), f.end());
}

void TestInspectExe(const fs::path& tmp) {
    struct Case { std::vector<std::string> secs; size_t entry; Protection want; };
    const Case cases[] = {
        {{".text", ".rdata", ".bind"}, 2, Protection::SteamStub},
        {{".text", ".rdata", ".ooa"}, 2, Protection::OriginOoa},
        {{".text", "Stext", ".securom"}, 0, Protection::SecuRom},
        {{".text", "stxt774", "stxt371"}, 0, Protection::SafeDisc},
        {{".text", ".rdata"}, 0, Protection::None},
    };
    int n = 0;
    for (const auto& c : cases) {
        const fs::path p = tmp / ("exe" + std::to_string(n++) + ".exe");
        WriteFile(p, MakePe(c.secs, c.entry));
        const ExeInfo info = InspectExe(p.string());
        assert(info.ok);
        assert(info.protection == c.want);
        assert(info.machine == 0x14C && info.image_base == 0xA0000000u);
        assert(info.entry_section == c.secs[c.entry]);
        assert(info.large_address_aware && info.dynamic_base && info.has_relocations);
        assert(info.sections.size() == c.secs.size());
        assert(info.import_dlls.size() == 2 && info.import_dlls[0] == "steam_api.dll" && info.import_dlls[1] == "KERNEL32.dll");
        assert(info.sha256.size() == 64);
        assert(info.timestamp == 0x67F42B1Eu);
    }
    WriteFile(tmp / "text.exe", "not a PE");
    assert(!InspectExe((tmp / "text.exe").string()).ok);
    assert(!InspectExe((tmp / "missing.exe").string()).ok);
    assert(std::string(ProtectionName(Protection::SteamStub)) == "steamstub");
}

// Guest memory for the formatter: a flat buffer at guest VA 0x1000.
struct FakeGuest {
    std::vector<uint8_t> mem = std::vector<uint8_t>(0x1000, 0);
    uint32_t cursor = 0;
    uint32_t Put(const void* p, size_t n) {
        const uint32_t va = 0x1000u + cursor;
        std::memcpy(&mem[cursor], p, n);
        cursor += static_cast<uint32_t>((n + 3) & ~size_t(3));
        return va;
    }
    uint32_t Str(const std::string& s) { return Put(s.c_str(), s.size() + 1); }
    uint32_t WStr(const std::u16string& s) { return Put(s.c_str(), 2 * (s.size() + 1)); }
    macky::X86GuestReader Reader() const {
        return [this](uint32_t va, void* dst, size_t n) {
            if (va < 0x1000u || va - 0x1000u + n > mem.size()) return false;
            std::memcpy(dst, &mem[va - 0x1000u], n);
            return true;
        };
    }
};

std::string Fmt(FakeGuest& g, const std::string& fmt, const std::vector<std::pair<int, uint64_t>>& args) {
    // args: (size in bytes, value), laid out like the x86 stack (4 or 8 bytes each).
    std::vector<uint8_t> list;
    for (const auto& [size, v] : args)
        for (int i = 0; i < size; ++i) list.push_back(static_cast<uint8_t>(v >> (8 * i)));
    const uint32_t va = g.Put(list.data(), list.size());
    std::string out;
    assert(macky::X86FormatPrintf(g.Reader(), fmt, va, out));
    return out;
}

void TestPrintf() {
    FakeGuest g;
    const uint32_t s = g.Str("steam");
    const uint32_t w = g.WStr(u"Caf\u00e9\u20ac");
    // The SteamStub loader's own use: a path and a number.
    assert(Fmt(g, "%s://run/%u//", {{4, s}, {4, 3314070}}) == "steam://run/3314070//");
    assert(Fmt(g, "%d|%5d|%-5d|%05d|%+d|% d", {{4, uint32_t(-42)}, {4, 7}, {4, 7}, {4, 7}, {4, 7}, {4, 7}}) == "-42|    7|7    |00007|+7| 7");
    assert(Fmt(g, "%x %X %#x %o %08X", {{4, 0xbeef}, {4, 0xbeef}, {4, 0xbeef}, {4, 8}, {4, 0xC0DEC0DF}}) == "beef BEEF 0xbeef 10 C0DEC0DF");
    assert(Fmt(g, "%p", {{4, 0x12ff7c}}) == "0012FF7C");
    assert(Fmt(g, "%I64d %lld %I64x", {{8, uint64_t(-5)}, {8, 1ull << 40}, {8, 0x1122334455667788ull}}) == "-5 1099511627776 1122334455667788");
    assert(Fmt(g, "%hd %hu %hhd", {{4, 0x18000}, {4, 0xFFFF}, {4, 0x1FF}}) == "-32768 65535 -1");
    assert(Fmt(g, "%c%c%%", {{4, 'o'}, {4, 'k'}}) == "ok%");
    assert(Fmt(g, "[%.3s][%8s][%-8s]", {{4, s}, {4, s}, {4, s}}) == "[ste][   steam][steam   ]");
    assert(Fmt(g, "%*d|%-*d|%.*s", {{4, 4}, {4, 1}, {4, 3}, {4, 2}, {4, 2}, {4, s}}) == "   1|2  |st");
    assert(Fmt(g, "%s", {{4, 0}}) == "(null)");
    // Wide strings narrowed to cp1252: e-acute stays 0xE9, the euro sign becomes 0x80.
    assert(Fmt(g, "%S|%ls|%ws", {{4, w}, {4, w}, {4, w}}) == std::string("Caf\xE9\x80|Caf\xE9\x80|Caf\xE9\x80"));
    double d = 3.14159;
    uint64_t bits;
    std::memcpy(&bits, &d, 8);
    assert(Fmt(g, "%.2f %e %g", {{8, bits}, {8, bits}, {8, bits}}) == "3.14 3.141590e+00 3.14159");
    // %n and unknown conversions fail (the shim returns -1).
    std::string out;
    assert(!macky::X86FormatPrintf(g.Reader(), "%n", 0x1000u, out));
    assert(!macky::X86FormatPrintf(g.Reader(), "%q", 0x1000u, out));
    assert(!macky::X86FormatPrintf(g.Reader(), "%s", 0x9000u, out)); // unreadable va_list
}

} // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / ("macky_game_sources_" + std::to_string(getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    TestKeyValues();
    TestSteam(tmp);
    TestBottlesAndVolumes(tmp);
    TestInspectExe(tmp);
    TestPrintf();
    fs::remove_all(tmp);
    std::puts("game_sources: OK");
    return 0;
}
