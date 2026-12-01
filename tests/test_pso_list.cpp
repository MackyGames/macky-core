// Pipeline key <-> line round trip and the append-only pipeline list (no Metal needed).
#include "macky/pipeline_key.hpp"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;
using macky::PipelineKey;

static PipelineKey MakeKey(uint32_t seed) {
    PipelineKey k;
    k.vertex_shader = 0x1122334455667788ull + seed;
    k.pixel_shader = seed % 3 ? 0xFEDCBA9876543210ull ^ seed : 0;
    k.ff_bits = seed % 2 ? macky::kPsoKeyProgrammable : 0x12345u + seed;
    k.attr_count = 1 + seed % 5;
    for (uint32_t i = 0; i < k.attr_count; ++i) {
        k.attrs[i] = i | ((i == 2 ? macky::kPsoKeyZeroFormat : 4u) << 8) | (i << 16);
        k.attr_offsets[i] = 12u * i;
    }
    k.stream_mask = 0x5;
    k.strides[0] = 32; k.strides[2] = 16 + seed;
    k.blend = seed & 1; k.blend_rgb = 2 | (1 << 8) | (1 << 16); k.blend_alpha = 5 | (6 << 8) | (3 << 16);
    k.write_mask = 0xF | (seed & 0xF) << 4;
    k.color_formats[0] = 80; k.color_formats[1] = seed ? 115 : 0;
    k.depth_format = 260; k.sample_count = 1; k.float_rt_mask = seed & 3;
    k.step_rates[2] = seed % 4;
    k.flat_shade = (seed % 3 == 0 && !k.pixel_shader) ? 1 : 0;
    k.dec_masks = k.vertex_shader ? (seed & 3) | ((seed & 5) << 16) : 0;
    k.sample_count = 1u << (seed % 4);
    macky::NormalizePipelineKey(&k);
    return k;
}

int main() {
    // Round trip, including the extremes of every field.
    for (uint32_t s = 0; s < 50; ++s) {
        const PipelineKey k = MakeKey(s);
        PipelineKey back;
        const std::string line = macky::FormatPipelineKey(k);
        assert(line.find('\n') == std::string::npos && line.rfind("P2\t", 0) == 0);
        assert(macky::ParsePipelineKey(line, &back) && back == k);
        assert(macky::FormatPipelineKey(back) == line);
    }
    {
        PipelineKey k, back;
        k.attr_count = macky::kPsoKeyMaxAttrs;
        for (uint32_t i = 0; i < macky::kPsoKeyMaxAttrs; ++i) { k.attrs[i] = 0xFFFFFFFFu; k.attr_offsets[i] = 0xFFFFFFFFu; }
        k.vertex_shader = k.pixel_shader = ~0ull;
        assert(macky::ParsePipelineKey(macky::FormatPipelineKey(k), &back) && back == k);
    }
    // Damaged lines never parse: truncated, flipped digit, other version, empty fields.
    {
        PipelineKey out;
        const std::string line = macky::FormatPipelineKey(MakeKey(7));
        assert(!macky::ParsePipelineKey(line.substr(0, line.size() / 2), &out));
        std::string flipped = line;
        flipped[8] = flipped[8] == '1' ? '2' : '1';
        assert(!macky::ParsePipelineKey(flipped, &out));
        std::string v2 = line;
        v2[1] = '3';
        assert(!macky::ParsePipelineKey(v2, &out));
        // A line of the previous format version (P1, 18 fields) is not damage: ignored, counted apart.
        const std::string v1dir = (fs::temp_directory_path() / ("macky_pso_v1_" + std::to_string(getpid()))).string();
        {
            { std::ofstream f(v1dir); f << "P1\t1\t2\t3\t0\t-\t-\t0\t-\t0\t0\t0\t0\t-\t0\t1\t0\t-\t0\n" << macky::FormatPipelineKey(MakeKey(9)) << "\n";
            }
            macky::PsoList l;
            l.Open("", v1dir);
            assert(l.Size() == 1 && l.Stats().other_version == 1 && l.Stats().corrupt == 0);
        }
        fs::remove(v1dir);
        assert(!macky::ParsePipelineKey("", &out) && !macky::ParsePipelineKey("P1\t\t\t", &out) && !macky::ParsePipelineKey("garbage", &out));
    }

    const fs::path dir = fs::temp_directory_path() / ("macky_pso_list_test_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string user = (dir / "pso_user.tsv").string(), seed = (dir / "seed.tsv").string();
    {
        std::ofstream f(seed);
        f << "# seed\n" << macky::FormatPipelineKey(MakeKey(1)) << '\n' << macky::FormatPipelineKey(MakeKey(2)) << '\n';
    }
    {
        macky::PsoList list;
        list.Open(user, seed);
        assert(!list.UserFileExisted() && list.Size() == 2);
        assert(!list.Add(MakeKey(1)));           // already in the seed: not appended
        assert(list.Add(MakeKey(3)) && !list.Add(MakeKey(3)));
        assert(list.Size() == 3);
    }
    // Corrupt lines and duplicates in the user file, plus a torn last line.
    {
        std::ofstream f(user, std::ios::app | std::ios::binary);
        f << "not a key\n" << macky::FormatPipelineKey(MakeKey(3)) << '\n' << macky::FormatPipelineKey(MakeKey(4)) << '\n';
        const std::string torn = macky::FormatPipelineKey(MakeKey(5));
        f << torn.substr(0, torn.size() - 6); // no newline
    }
    {
        macky::PsoList list;
        list.Open(user, seed);
        const macky::PsoListStats st = list.Stats();
        assert(list.UserFileExisted());
        assert(st.corrupt == 2 && st.duplicates == 1);     // "not a key" and the torn line; key 3 twice
        assert(list.Size() == 4);                          // seed 1, 2 (seed order first), then 3, 4
        const auto keys = list.Keys();
        assert(keys[0] == MakeKey(1) && keys[1] == MakeKey(2) && keys[2] == MakeKey(3) && keys[3] == MakeKey(4));
        assert(list.Add(MakeKey(6)));                      // starts on a fresh line after the torn one
    }
    {
        macky::PsoList list;
        list.Open(user, seed);
        assert(list.Size() == 5 && list.Contains(MakeKey(6)) && list.Stats().corrupt == 2);
        // Concurrent appenders (threads here, processes in play): every line whole, nothing lost.
        std::vector<std::thread> th;
        for (int t = 0; t < 4; ++t) th.emplace_back([&list, t] { for (uint32_t i = 0; i < 50; ++i) list.Add(MakeKey(100 + t * 50 + i)); });
        for (auto& x : th) x.join();
        assert(list.Size() == 205);
    }
    {
        macky::PsoList list;
        list.Open(user, "");
        assert(list.Size() == 203 && list.Stats().corrupt == 2); // user file alone (seed keys 1-2 live in the seed)
    }
    // Normalization: what no pipeline reads is zeroed, so one pipeline has one line.
    {
        PipelineKey a = MakeKey(8), b = a;
        a.blend = 0; a.blend_rgb = 0x010302; a.blend_alpha = 0x020401; // blend off: factors irrelevant
        b.blend = 0; b.blend_rgb = 0; b.blend_alpha = 0;
        a.color_formats[2] = b.color_formats[2] = 0;
        a.write_mask |= 0xFu << 8; b.write_mask &= ~(0xFu << 8);      // RT2 has no format: its mask is irrelevant
        a.step_rates[5] = 3; a.strides[5] = 0x40;                      // stream 5 not bound
        macky::NormalizePipelineKey(&a);
        macky::NormalizePipelineKey(&b);
        assert(a == b);
        PipelineKey c = MakeKey(11), d = c;
        c.pixel_shader = d.pixel_shader = 5; c.flat_shade = 1; d.flat_shade = 0;   // flat variant is FF-only
        macky::NormalizePipelineKey(&c); macky::NormalizePipelineKey(&d);
        assert(c == d);
        PipelineKey e = MakeKey(12), f = e;
        e.vertex_shader = f.vertex_shader = 0; e.dec_masks = 3; f.dec_masks = 0;   // 10-10-10-2 is a VS variant
        macky::NormalizePipelineKey(&e); macky::NormalizePipelineKey(&f);
        assert(e == f);
    }
    // Export as a seed: normalized, deduplicated, corrupt dropped, only fixed fields.
    {
        const std::string other = (dir / "other.tsv").string();
        {
            std::ofstream f(other);
            f << macky::FormatPipelineKey(MakeKey(3)) << "\ngarbage\n" << macky::FormatPipelineKey(MakeKey(40)) << '\n';
        }
        macky::PsoListStats st;
        const std::string seed_text = macky::ExportPsoSeed({user, other}, &st);
        assert(st.corrupt == 3 && st.duplicates == 2); // corrupt: 2 in user + garbage; duplicates: key 3 twice in user, again in other
        size_t keys = 0;
        std::istringstream is(seed_text);
        for (std::string l; std::getline(is, l);) {
            if (l.empty() || l[0] == '#') continue;
            PipelineKey k;
            assert(macky::ParsePipelineKey(l, &k) && macky::FormatPipelineKey(k) == l);
            for (char c : l) assert(c == '\t' || c == ',' || c == '-' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == 'P');
            ++keys;
        }
        assert(keys == 204);
    }
    fs::remove_all(dir);
    std::cout << "[pso-list] key round trip, corrupt lines, duplicates, torn tail, seed: passed\n";
    return 0;
}
