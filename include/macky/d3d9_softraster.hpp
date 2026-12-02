#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky::softraster {

// A texture as the game filled it: level 0 bytes in its D3DFORMAT.
struct Texture {
    uint32_t width = 0, height = 0, format = 0;
    const uint8_t* data = nullptr;
    size_t size = 0;
};

// Colour target (BGRA8, one uint32 per pixel: 0xAARRGGBB) and optional depth buffer.
struct Target {
    uint32_t width = 0, height = 0;
    std::vector<uint32_t> color;
    std::vector<float> depth; // empty: no depth testing
};

struct VertexStream {
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint32_t offset = 0, stride = 0;
};

/**
 * Everything one Draw*Primitive call needs, copied out of the device state.
 * vs_tokens empty = fixed-function vertex processing; ps_tokens empty = texture stage cascade.
 */
struct DrawCall {
    uint32_t prim_type = 4; // D3DPT_TRIANGLELIST
    bool indexed = false;
    int32_t base_vertex = 0;
    uint32_t start = 0;      // StartVertex or StartIndex
    uint32_t prim_count = 0;
    const uint8_t* indices = nullptr;
    size_t index_size = 0;
    bool index32 = false;

    VertexStream streams[16];
    std::vector<uint8_t> decl; // D3DVERTEXELEMENT9 list (8 bytes each, 0xFF-terminated); empty = use fvf
    uint32_t fvf = 0;

    std::vector<uint32_t> vs_tokens, ps_tokens;
    const float* vs_const = nullptr; // 256 float4
    const int32_t* vs_int = nullptr; // 16 int4
    const uint32_t* vs_bool = nullptr;
    const float* ps_const = nullptr; // 224 float4
    const int32_t* ps_int = nullptr;
    const uint32_t* ps_bool = nullptr;

    float world[16]{}, view[16]{}, proj[16]{}; // fixed-function transforms (row-major D3DMATRIX)
    // Fixed-function diffuse when the vertex has no COLOR0: white unlit, Material.Diffuse lit
    // (no lighting here: the material stands in for it). The bridge decides which.
    uint32_t material_diffuse = 0xFFFFFFFFu;

    uint32_t viewport[6]{}; // X, Y, Width, Height, MinZ (float bits), MaxZ (float bits)
    uint32_t scissor[4]{};  // left, top, right, bottom
    std::function<uint32_t(uint32_t)> render_state; // D3DRS_* -> value (with D3D defaults)
    uint32_t tss[8][33]{};
    uint32_t sampler[16][14]{};
    Texture textures[16];
};

void Draw(const DrawCall& call, Target& target);

// Clear(Flags, Color, Z) over the whole target or the given rectangles (left, top, right, bottom).
void Clear(Target& target, uint32_t flags, uint32_t color, float z, const std::vector<int32_t>& rects);

// Decodes level 0 of a texture to 0xAARRGGBB pixels (false for an unsupported format).
bool DecodeTexture(const Texture& t, std::vector<uint32_t>& out);

bool WritePng(const std::string& path, uint32_t width, uint32_t height, const uint32_t* argb);

} // namespace macky::softraster
