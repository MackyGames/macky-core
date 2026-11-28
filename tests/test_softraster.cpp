// Reference rasterizer: a vs_1_1 shader plus the default texture stage (MODULATE) draws a
// textured quad, with the same vertex layout The Sims 2 uses for its UI quads.
#include "macky/d3d9_softraster.hpp"

#include <cassert>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

void TestVs11TexturedQuad() {
    using namespace macky::softraster;
    // color (D3DCOLOR) @0, texcoord float2 @4, position float2 @12; stride 20.
    struct Vtx { uint32_t color; float u, v, x, y; };
    const Vtx quad[4] = {
        {0xFFFFFFFFu, 0, 0, -1, 1}, {0xFFFFFFFFu, 1, 0, 0, 1}, {0xFFFFFFFFu, 1, 1, 0, -1}, {0xFFFFFFFFu, 0, 1, -1, -1},
    };
    const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
    const uint8_t decl[] = {0, 0, 0, 0, 4, 0, 10, 0,  0, 0, 4, 0, 1, 0, 5, 0,  0, 0, 12, 0, 1, 0, 0, 0,  0xFF, 0, 0, 0, 17, 0, 0, 0};
    const uint32_t texels[4] = {0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u}; // red

    DrawCall c;
    c.prim_type = 4;
    c.indexed = true;
    c.prim_count = 2;
    c.indices = reinterpret_cast<const uint8_t*>(idx);
    c.index_size = sizeof(idx);
    c.streams[0] = {reinterpret_cast<const uint8_t*>(quad), sizeof(quad), 0, sizeof(Vtx)};
    c.decl.assign(decl, decl + sizeof(decl));
    c.vs_tokens = {
        0xFFFE0101u,
        0x0000001Fu, 0x80000000u, 0x900F0000u, // dcl_position v0
        0x0000001Fu, 0x8000000Au, 0x900F0001u, // dcl_color v1
        0x0000001Fu, 0x80000005u, 0x900F0002u, // dcl_texcoord v2
        0x00000001u, 0xC00F0000u, 0x90E40000u, // mov oPos, v0
        0x00000001u, 0xD00F0000u, 0x90E40001u, // mov oD0, v1
        0x00000001u, 0xE00F0000u, 0x90E40002u, // mov oT0, v2
        0x0000FFFFu,
    };
    std::vector<float> consts(256 * 4, 0.0f);
    c.vs_const = consts.data();
    const float one = 1.0f;
    c.viewport[2] = 8; c.viewport[3] = 4;
    std::memcpy(&c.viewport[5], &one, 4);
    c.render_state = [](uint32_t st) -> uint32_t {
        switch (st) { case 22: return 3u; case 19: return 2u; case 20: return 1u; case 168: return 0xFu; case 25: return 8u; default: return 0u; }
    };
    c.tss[0][1] = 4; c.tss[0][2] = 2; c.tss[0][3] = 1; c.tss[0][4] = 2; c.tss[0][5] = 2; c.tss[0][6] = 1; c.tss[0][28] = 1;
    c.tss[1][1] = 1; c.tss[1][4] = 1;
    c.textures[0] = {2, 2, 21, reinterpret_cast<const uint8_t*>(texels), sizeof(texels)};

    Target t;
    t.width = 8; t.height = 4;
    t.color.assign(32, 0xFF000000u);
    Draw(c, t);
    assert(t.color[1 * 8 + 1] == 0xFFFF0000u); // inside the quad: texture * white = red
    assert(t.color[1 * 8 + 6] == 0xFF000000u); // right half untouched
    std::cout << "[test_softraster] vs_1_1 textured quad OK.\n";
}

void TestDxt1Decode() {
    using namespace macky::softraster;
    // One DXT1 block: c0 = pure red (0xF800), c1 = pure blue (0x001F), all indices 0 -> red.
    const uint8_t blk[8] = {0x00, 0xF8, 0x1F, 0x00, 0, 0, 0, 0};
    std::vector<uint32_t> px;
    assert(DecodeTexture({4, 4, 0x31545844u, blk, sizeof(blk)}, px));
    assert(px[0] == 0xFFFF0000u && px[15] == 0xFFFF0000u);
    std::cout << "[test_softraster] DXT1 decode OK.\n";
}

} // namespace

int main() {
    TestVs11TexturedQuad();
    TestDxt1Decode();
    return 0;
}
