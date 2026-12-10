// macky_prep_bench: time of the D3D12 "Preparing the game" step without a game.
//
// Builds a pipeline list from the DXIL fixtures of the tests (tests/fixtures/d3d12_root_binding,
// tests/fixtures/d3d12_compute): N graphics PSOs (render target format x blend x cull variants of
// one VS/PS pair) and the compute PSOs, then runs PrepareD3D12Pipelines the way the x64 bridge does
// (compile guard, indexed archive store, converter cache) on a fresh cache ("cold") and again on a
// new device over the same cache ("warm"). Prints the median of each over --rounds runs (the old --rondas still works).
//
//   macky_prep_bench [--rounds N] [--fixtures <tests/fixtures>]
//
// The cache goes to a temporary folder that is removed at the end. Metal keeps its own system
// cache of compiled functions, so "cold" here is cold for macky-core, not for the OS.

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/d3d12/d3d12_pso_list.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/shader_prep.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <unistd.h>

namespace d12 = macky::d3d12;

namespace {

std::vector<uint8_t> ReadAll(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

d12::RootSignatureDesc GraphicsRoot() {
    d12::RootSignatureDesc d;
    d.version = d12::kRootSignatureVersion1_1;
    d.flags = 0x1;
    d12::RootParameter c;
    c.type = d12::kRootParam32BitConstants;
    c.num_32bit_values = 4;
    d12::RootParameter cbv;
    cbv.type = d12::kRootParamCbv;
    cbv.shader_register = 1;
    d12::RootParameter srv;
    srv.visibility = 5;
    srv.ranges.push_back({d12::kRangeSrv, 0xFFFFFFFFu, 0, 0, 0x1, 1});
    d12::RootParameter smp;
    smp.visibility = 5;
    smp.ranges.push_back({d12::kRangeSampler, 1, 0, 0, 0, 0});
    d.params = {c, cbv, srv, smp};
    return d;
}

d12::RootSignatureDesc ComputeRoot() {
    d12::RootSignatureDesc d;
    d.version = d12::kRootSignatureVersion1_1;
    d12::RootParameter c;
    c.type = d12::kRootParam32BitConstants;
    c.num_32bit_values = 2;
    d12::RootParameter uav;
    uav.ranges.push_back({d12::kRangeUav, 1, 0, 0, 0, 0});
    d.params = {c, uav};
    return d;
}

double Median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0.0 : v[v.size() / 2];
}

} // namespace

int main(int argc, char** argv) {
    int rounds = 5;
    std::string fixtures = MACKY_PREP_BENCH_FIXTURES;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--rounds") || !std::strcmp(argv[i], "--rondas")) rounds = std::max(1, std::atoi(argv[i + 1]));
        else if (!std::strcmp(argv[i], "--fixtures")) fixtures = argv[i + 1];
    }
    if (!d12::MetalShaderConverterLinked()) {
        std::printf("macky_prep_bench: Metal Shader Converter is not linked\n");
        return 2;
    }
    const std::vector<uint8_t> vs = ReadAll(fixtures + "/d3d12_root_binding/root_binding_vs.dxil");
    const std::vector<uint8_t> ps = ReadAll(fixtures + "/d3d12_root_binding/root_binding_ps.dxil");
    const std::vector<uint8_t> cs[2] = {ReadAll(fixtures + "/d3d12_compute/compute_rmw.dxil"),
                                        ReadAll(fixtures + "/d3d12_compute/compute_atomic.dxil")};
    if (vs.empty() || ps.empty() || cs[0].empty() || cs[1].empty()) {
        std::printf("macky_prep_bench: missing fixtures in %s\n", fixtures.c_str());
        return 2;
    }
    std::vector<uint8_t> grs, crs;
    std::string err;
    if (!d12::SerializeRootSignature(GraphicsRoot(), grs, err) || !d12::SerializeRootSignature(ComputeRoot(), crs, err)) {
        std::printf("macky_prep_bench: root signature: %s\n", err.c_str());
        return 2;
    }

    // The list: 4 formats x 4 blend states x 2 cull modes = 32 graphics PSOs, plus 2 compute.
    std::vector<d12::D3D12PsoKey> keys;
    const uint32_t formats[4] = {28 /*R8G8B8A8_UNORM*/, 87 /*B8G8R8A8_UNORM*/, 10 /*R16G16B16A16_FLOAT*/,
                                 24 /*R10G10B10A2_UNORM*/};
    for (uint32_t f : formats) {
        for (uint32_t b = 0; b < 4; ++b) {
            for (uint32_t cull = 1; cull <= 2; ++cull) {
                d12::D3D12PsoKey k;
                k.shaders[0] = d12::DxilContentHash(vs.data(), vs.size());
                k.shaders[1] = d12::DxilContentHash(ps.data(), ps.size());
                k.root_signature = d12::DxilContentHash(grs.data(), grs.size());
                d12::D3D12PsoState& s = k.state;
                s.topology_type = 3;   // TRIANGLE
                s.num_render_targets = 1;
                s.rtv_formats[0] = f;
                s.sample_count = 1;
                s.sample_mask = 0xFFFFFFFFu;
                s.blend[0].write_mask = b == 3 ? 0x7 : 0xF;
                if (b == 1 || b == 2) {
                    s.blend[0].enable = 1;
                    s.blend[0].src = b == 1 ? 5 : 2;   // SRC_ALPHA / ONE
                    s.blend[0].dst = b == 1 ? 6 : 2;   // INV_SRC_ALPHA / ONE
                    s.blend[0].op = s.blend[0].op_alpha = 1;
                    s.blend[0].src_alpha = s.blend[0].dst_alpha = 2;
                }
                s.fill_mode = 3;
                s.cull_mode = cull;
                s.depth_clip = 1;
                s.num_elements = 2;
                s.elements[0] = {d12::SemanticHash("POSITION"), 0, 16 /*R32G32_FLOAT*/, 0, 0, 0, 0};
                s.elements[1] = {d12::SemanticHash("TEXCOORD"), 0, 16, 0, 8, 0, 0};
                d12::NormalizePsoState(&s);
                keys.push_back(k);
            }
        }
    }
    for (const auto& c : cs) {
        d12::D3D12PsoKey k;
        k.shaders[0] = d12::DxilContentHash(c.data(), c.size());
        k.root_signature = d12::DxilContentHash(crs.data(), crs.size());
        k.state.compute = 1;
        d12::NormalizePsoState(&k.state);
        keys.push_back(k);
    }

    std::vector<double> cold, warm;
    d12::D3D12PrepareStats last_cold, last_warm;
    for (int r = 0; r < rounds; ++r) {
        std::string tmp = std::filesystem::temp_directory_path().string() + "/macky_prep_bench_XXXXXX";
        if (!mkdtemp(tmp.data())) return 2;
        const d12::DxilSourceStore sources(tmp + "/dxil_src");
        sources.PutShader(keys[0].shaders[0], vs.data(), vs.size());
        sources.PutShader(keys[0].shaders[1], ps.data(), ps.size());
        for (const auto& c : cs) sources.PutShader(d12::DxilContentHash(c.data(), c.size()), c.data(), c.size());
        sources.PutRootSignature(keys[0].root_signature, grs);
        sources.PutRootSignature(keys.back().root_signature, crs);
        d12::D3D12PsoList list;
        list.Open(tmp + "/pso_user_d3d12.tsv");
        for (const auto& k : keys) list.Add(k);
        for (int pass = 0; pass < 2; ++pass) {
            auto dev = d12::D3D12Device::Create();
            if (!dev) {
                std::printf("macky_prep_bench: no Metal 4 device\n");
                return 2;
            }
            auto tr = d12::CreateMetalShaderConverterTranslator(tmp);
            auto guard = d12::OpenD3D12CompileGuard(tmp, tr->Identity());
            tr->SetCompileGuard(guard);
            auto& comp = dev->Gpu().Compiler();
            comp.SetCompileGuard(guard);
            comp.OpenArchiveStore(tmp + "/pso_archive_d3d12", "d3d12 1 | " + tr->Identity());
            const d12::D3D12PrepareStats st = d12::PrepareD3D12Pipelines(*dev, *tr, list, sources);
            (pass == 0 ? cold : warm).push_back(st.seconds);
            (pass == 0 ? last_cold : last_warm) = st;
        }
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
    }
    std::printf("macky_prep_bench: %zu PSOs listed (%d rounds)\n", keys.size(), rounds);
    std::printf("  cold: median %.1f ms (built %u, not buildable %u, from archive %u)\n", Median(cold) * 1e3,
                last_cold.built, last_cold.not_buildable, last_cold.from_archive);
    std::printf("  warm: median %.1f ms (built %u, not buildable %u, from archive %u)\n", Median(warm) * 1e3,
                last_warm.built, last_warm.not_buildable, last_warm.from_archive);
    return 0;
}
