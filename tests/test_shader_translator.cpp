#include "macky/d3d9.hpp"
#include "macky/d3d9_shader_translator.hpp"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

namespace {

void CompileMslWithMetalToolchain(const std::string& msl_source, const std::string& name) {
    const fs::path tmp = fs::temp_directory_path() / "macky_shader_test";
    fs::create_directories(tmp);
    const fs::path src = tmp / (name + ".metal");
    const fs::path air = tmp / (name + ".air");
    {
        std::ofstream out(src);
        out << msl_source;
    }
    const std::string cmd = "xcrun -sdk macosx metal -c \"" + src.string() + "\" -o \"" + air.string() + "\"";
    const int rc = std::system(cmd.c_str());
    assert(rc == 0);
    fs::remove_all(tmp);
}

void TestSims2RoofVertexShader() {
    // Real Sims 2 vs_1_1 roof shader from Materials.package (with resolved numeric constant)
    const char* sims2_vs = R"(
        vs_1_1
        def c4, 0.25, -0.25, 0, 1
        dcl_position v0
        m4x4 oPos, v0, c0
        mad oT0.xy, v0, c4.xy, c4.zw
    )";

    macky::D3D9ShaderTranslator translator;
    auto res = translator.TranslateAsm(sims2_vs, "sims2_roof_vs");
    assert(res.success);
    assert(res.stage == macky::ShaderStage::Vertex);
    assert(res.profile == "vs_1_1");
    assert(res.default_constants.size() == 1);
    assert(res.default_constants[0].reg_index == 4);
    assert(res.source_hash != 0);

    CompileMslWithMetalToolchain(res.msl_source, "sims2_roof_vs");
}

void TestSims2PixelShader() {
    const char* sims2_ps = R"(
        ps_2_0
        def c0, 0, 0.5, 1, 2
        dcl t0.xy
        dcl_2d s0
        texld r0, t0, s0
        mul r0.rgb, r0, c0.z
        mov oC0, r0
    )";

    macky::D3D9ShaderTranslator translator;
    auto res = translator.TranslateAsm(sims2_ps, "sims2_basic_ps");
    assert(res.success);
    assert(res.stage == macky::ShaderStage::Pixel);
    assert(res.profile == "ps_2_0");

    CompileMslWithMetalToolchain(res.msl_source, "sims2_basic_ps");
}

void TestSims2Ps11AndModifiers() {
    const char* ps11 = R"(
        ps_1_1
        def c0, 0.5, 0.5, 0.5, 1.0
        tex t0
        dp3_sat r0, t0_bx2, c0
        +mul_x2 r0.a, t0.a, c0.a
        mov oC0, r0
    )";

    macky::D3D9ShaderTranslator translator;
    auto res = translator.TranslateAsm(ps11, "sims2_ps11");
    assert(res.success);
    assert(res.profile == "ps_1_1");
    CompileMslWithMetalToolchain(res.msl_source, "sims2_ps11");
}

void TestVertexAndIndexBuffers() {
    macky::IDirect3DVertexBuffer9 vb(64);
    void* ptr = nullptr;
    assert(vb.Lock(0, 64, &ptr, 0) == macky::D3D_OK);
    assert(ptr != nullptr);
    assert(vb.Unlock() == macky::D3D_OK);

    macky::IDirect3DIndexBuffer9 ib(12, 101);
    void* iptr = nullptr;
    assert(ib.Lock(0, 12, &iptr, 0) == macky::D3D_OK);
    assert(iptr != nullptr);
    assert(ib.Unlock() == macky::D3D_OK);
}

} // namespace

int main() {
    TestSims2RoofVertexShader();
    TestSims2PixelShader();
    TestSims2Ps11AndModifiers();
    TestVertexAndIndexBuffers();
    std::cout << "[test_shader_translator] D3D9 ASM -> Metal (.air) & buffers passed.\n";
    return 0;
}
