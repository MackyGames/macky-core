// Synthetic tests of macky::formats::Bar / Dxbc / Hlslc (ported from aomretold-mac/tests/test_prepare_shaders.py).
// No game files: the archives are built here.
#include "macky/formats/bar.hpp"
#include "macky/formats/dxbc.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace macky::formats;
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

namespace {

void PutU32(Bytes& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void PutU64(Bytes& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void PutBytes(Bytes& b, const Bytes& x) { b.insert(b.end(), x.begin(), x.end()); }
void PutW(Bytes& b, const std::string& s) { // ASCII only
    PutU32(b, static_cast<uint32_t>(s.size()));
    for (char c : s) {
        b.push_back(static_cast<uint8_t>(c));
        b.push_back(0);
    }
}

// Minimal DXBC with HASH, SFI0 and DXIL chunks.
Bytes MakeDxbc(uint32_t kind, uint32_t major, uint32_t minor, uint64_t flags) {
    std::vector<std::pair<std::string, Bytes>> chunks;
    Bytes sfi0;
    PutU64(sfi0, flags);
    Bytes hash;
    PutU32(hash, 0);
    for (int i = 0; i < 16; ++i) hash.push_back(static_cast<uint8_t>(i));
    Bytes dxil;
    PutU32(dxil, (kind << 16) | (major << 4) | minor);
    dxil.resize(16, 0);
    chunks = {{"SFI0", sfi0}, {"HASH", hash}, {"DXIL", dxil}};

    const uint32_t head = 32 + 4 * static_cast<uint32_t>(chunks.size());
    Bytes offsets, body;
    for (const auto& [fcc, data] : chunks) {
        PutU32(offsets, head + static_cast<uint32_t>(body.size()));
        body.insert(body.end(), fcc.begin(), fcc.end());
        PutU32(body, static_cast<uint32_t>(data.size()));
        PutBytes(body, data);
    }
    Bytes out = {'D', 'X', 'B', 'C'};
    out.resize(20, 0);
    PutU32(out, 1);
    PutU32(out, head + static_cast<uint32_t>(body.size()));
    PutU32(out, static_cast<uint32_t>(chunks.size()));
    PutBytes(out, offsets);
    PutBytes(out, body);
    return out;
}

Bytes MakeHlslc(uint32_t engine_stage, const Bytes& dxbc, uint32_t nt0 = 0, uint32_t nt1 = 0, uint32_t nt2 = 0) {
    Bytes b;
    PutU32(b, 7);
    PutW(b, "demo\\shader.hlsl");
    PutW(b, "Main");
    PutU32(b, engine_stage);
    PutU32(b, 6);
    b.push_back(0);
    PutU32(b, 1);
    PutW(b, "ENABLE_16_BIT");
    PutW(b, "");
    PutU32(b, 1);
    PutW(b, "demo\\common.hlsl");
    b.resize(b.size() + 16, 0);
    PutU32(b, nt0);
    PutU32(b, nt1);
    PutU32(b, nt2);
    b.resize(b.size() + 7, 0);
    PutU32(b, static_cast<uint32_t>(dxbc.size()));
    PutBytes(b, dxbc);
    PutU32(b, 12);
    b.resize(b.size() + 48, 0);
    return b;
}

Bytes Str(const char* s) { return Bytes(s, s + std::strlen(s)); }

void TestDxbcInfo() {
    DxilInfo info;
    std::string err;
    Bytes ps = MakeDxbc(0, 6, 2, 0x10);
    assert(ParseDxbc(ps, info, &err));
    assert(info.stage == "ps" && info.sm == "6.2" && info.feature_flags == 0x10);
    assert(info.FlagsString() == "minprec");
    assert(info.module_hash == "000102030405060708090a0b0c0d0e0f");
    assert(info.chunks.size() == 3 && info.chunks[0].fourcc == "SFI0" && info.FindChunk("DXIL"));
    assert(!info.FindChunk("RTS0"));

    Bytes cs = MakeDxbc(5, 6, 5, kSfi0RayQuery | 0x40000 | 0x4000);
    assert(ParseDxbc(cs, info, &err));
    assert(info.stage == "cs" && info.sm == "6.5");
    assert(info.FlagsString() == "waveops,lowprec16,rayquery"); // bit order
    assert(MakeDxbc(0, 6, 0, 0).size() > 0 && ParseDxbc(MakeDxbc(0, 6, 0, 0), info));
    assert(info.FlagsString() == "-");
    assert(ParseDxbc(MakeDxbc(99, 6, 0, 0), info) && info.stage == "kind99");
    assert(std::string(Sfi0FlagName(0x100000)) == "rayquery" && Sfi0FlagName(0x3) == nullptr);
}

void TestDxbcRejects() {
    DxilInfo info;
    std::string err;
    Bytes ok = MakeDxbc(0, 6, 2, 0);
    Bytes bad = ok;
    bad[0] = 'X';
    assert(!ParseDxbc(bad, info, &err) && !err.empty());
    bad = ok;
    bad[20] = 2; // container version
    assert(!ParseDxbc(bad, info));
    bad = ok;
    bad.push_back(0); // size field != blob size
    assert(!ParseDxbc(bad, info));
    bad = ok;
    bad[32] = 0xFF; // chunk offset points outside
    bad[33] = 0xFF;
    assert(!ParseDxbc(bad, info));
    assert(!ParseDxbc(Bytes(ok.begin(), ok.begin() + 10), info));
    assert(!ParseDxbc(Bytes{}, info));

    // DXBC without a DXIL chunk (SM5 style): header only + 0 chunks.
    Bytes sm5 = {'D', 'X', 'B', 'C'};
    sm5.resize(20, 0);
    PutU32(sm5, 1);
    PutU32(sm5, 32);
    PutU32(sm5, 0);
    assert(!ParseDxbc(sm5, info, &err) && err.find("DXIL") != std::string::npos);
    assert(LooksLikeDxbc(ok.data(), ok.size()) && !LooksLikeDxbc(ok.data(), 3));
}

void TestHlslc() {
    const Bytes ps = MakeDxbc(0, 6, 2, 0x10);
    const Bytes cs = MakeDxbc(5, 6, 5, kSfi0RayQuery);
    Hlslc h;
    std::string err;
    assert(ParseHlslc(MakeHlslc(1, ps), h, &err)); // engine 1 = PS
    assert(h.source == "demo\\shader.hlsl" && h.entry_point == "Main" && h.header_stage == 1);
    assert(h.defines.size() == 1 && h.defines[0].first == "ENABLE_16_BIT" && h.defines[0].second.empty());
    assert(h.includes.size() == 1 && h.includes[0] == "demo\\common.hlsl");
    assert(h.dxbc == ps && h.info.stage == "ps");
    assert(ParseHlslc(MakeHlslc(5, cs, 64, 1, 1), h) && h.numthreads[0] == 64 && h.numthreads[2] == 1);
    assert(!ParseHlslc(MakeHlslc(0, ps), h, &err)); // 0 = VS in the engine, but the DXIL is PS
    assert(err.find("stage") != std::string::npos);
    Bytes v6 = MakeHlslc(1, ps);
    v6[0] = 6;
    assert(!ParseHlslc(v6, h));
    Bytes cut = MakeHlslc(1, ps);
    cut.resize(60);
    assert(!ParseHlslc(cut, h));
}

struct Fixture {
    Bytes ps_dxbc = MakeDxbc(0, 6, 2, 0x10);
    Bytes cs_dxbc = MakeDxbc(5, 6, 5, kSfi0RayQuery | 0x40000 | 0x4000);
    std::vector<std::pair<std::string, Bytes>> files;
    Fixture() {
        files = {
            {"shader_cache_meta\\z_cs.hlslc", MakeHlslc(5, cs_dxbc, 64, 1, 1)},
            {"shader_cache_meta\\a_ps.hlslc", MakeHlslc(1, ps_dxbc)},
            {"readme.txt", Str("no es un shader")},
        };
    }
};

void TestBarRoundTrip(const fs::path& dir) {
    Fixture fx;
    const Bytes data = BuildBar("game\\render", fx.files);
    Bar bar;
    std::string err;
    assert(bar.OpenMemory(data, &err));
    assert(bar.Root() == "game\\render" && bar.Entries().size() == 3);
    for (size_t i = 0; i < fx.files.size(); ++i) {
        assert(bar.Entries()[i].name == fx.files[i].first && bar.Entries()[i].compression == 0);
        Bytes got;
        assert(bar.Read(bar.Entries()[i], got) && got == fx.files[i].second);
    }
    assert(bar.Entries()[0].NormalizedName() == "shader_cache_meta/z_cs.hlslc");
    assert(bar.Find("shader_cache_meta/a_ps.hlslc") == 1 && bar.Find("nope") == -1);

    // The shader path: BAR entry -> hlslc -> DXBC info, sorted by name like the Python manifest.
    Bytes blob;
    Hlslc h;
    assert(bar.Read(bar.Entries()[1], blob) && ParseHlslc(blob, h, &err));
    assert(h.info.stage == "ps" && h.info.sm == "6.2" && h.info.FlagsString() == "minprec");
    assert(bar.Read(bar.Entries()[0], blob) && ParseHlslc(blob, h, &err));
    assert(h.info.stage == "cs" && h.info.FlagsString() == "waveops,lowprec16,rayquery");

    // File-backed: only header + table are read at open, entries on demand.
    const fs::path p = dir / "test.bar";
    {
        std::ofstream f(p, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    Bar fb;
    assert(fb.Open(p.string(), &err));
    assert(fb.Entries().size() == 3);
    Bytes got;
    assert(fb.Read(fb.Entries()[2], got) && got == Str("no es un shader"));
    fb.Close();
    assert(!fb.IsOpen() && fb.Entries().empty());
    assert(!fb.Open((dir / "missing.bar").string(), &err) && !err.empty());

    // Unicode names survive the UTF-16 round trip.
    const Bytes uni = BuildBar("r", {{"caf\xC3\xA9\\\xF0\x9F\x8E\xAE.txt", Str("x")}});
    Bar ub;
    assert(ub.OpenMemory(uni) && ub.Entries()[0].name == "caf\xC3\xA9\\\xF0\x9F\x8E\xAE.txt");
}

void TestBarRejects() {
    Fixture fx;
    const Bytes data = BuildBar("game\\render", fx.files);
    Bar bar;
    std::string err;
    Bytes bad = data;
    bad[0] = 'X';
    assert(!bar.OpenMemory(bad, &err) && err.find("magic") != std::string::npos);
    bad = data;
    bad[4] = 5; // version
    assert(!bar.OpenMemory(bad, &err) && err.find("version") != std::string::npos);
    bad = data;
    bad[8] = 0; // byte-order mark
    assert(!bar.OpenMemory(bad));
    assert(!bar.OpenMemory(Bytes(data.begin(), data.begin() + 0x100)));
    bad = data;
    bad[0x118] = 9; // header count != table count
    assert(!bar.OpenMemory(bad, &err) && err.find("count") != std::string::npos);
    bad = data;
    bad[0x120 + 4] = 1; // table offset far beyond the file
    assert(!bar.OpenMemory(bad));
    assert(!bar.OpenMemory(Bytes(data.begin(), data.end() - 6))); // table truncated
    assert(!bar.IsOpen());

    // Compressed entries are listed but not readable.
    assert(bar.OpenMemory(data));
    BarEntry comp = bar.Entries()[0];
    comp.compression = 1;
    Bytes out;
    assert(!bar.Read(comp, out, &err) && err.find("compressed") != std::string::npos);
    BarEntry mismatch = bar.Entries()[0];
    mismatch.size_uncompressed += 1;
    assert(!bar.Read(mismatch, out));
}

} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / "macky_formats_bar_dxbc_test";
    fs::remove_all(dir);
    fs::create_directories(dir);
    TestDxbcInfo();
    TestDxbcRejects();
    TestHlslc();
    TestBarRoundTrip(dir);
    TestBarRejects();
    fs::remove_all(dir);
    std::cout << "[test_formats_bar_dxbc] All BAR / DXBC / hlslc tests passed.\n";
    return 0;
}
