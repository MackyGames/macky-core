// DirectDraw zero-copy presentation (macky::ddraw::DDrawPresenter).
//
// The guest surface is read straight from a linear MTLBuffer (the surface memory itself when
// it is page aligned, see ddraw_presenter.mm), so no texture upload or format conversion runs
// on the CPU. Pixels are decoded here, after the fetch:
//   mode 0  P8:     8-bit index -> 256-entry palette of PALETTEENTRY (wingdi.h: peRed byte 0,
//                   peGreen byte 1, peBlue byte 2, peFlags byte 3).
//   mode 1  16-bit: raw uint16 decoded with the DDPIXELFORMAT RGB masks (565, 555, any mask).
//   mode 2  24/32:  raw value decoded with the DDPIXELFORMAT masks (X8R8G8B8 = BGRA in memory,
//                   X8B8G8R8 = RGBA in memory, R8G8B8 for 24-bit).
// Channel expansion is exact: c / (2^bits - 1), so 31/31 and 63/63 give 1.0.
// Color key (DDCOLORKEY, ddraw.h): inclusive range on the raw value (the index for P8);
// keyed pixels are discarded and keep the render target clear colour.
// Scaling: 0 nearest (stretch to the target), 1 integer (largest whole factor, centred,
// black letterbox), 2 bilinear (taps are decoded first, then filtered).
//
// DDrawPresentParams must match the C++ struct in ddraw_presenter.mm byte for byte.

#include <metal_stdlib>
using namespace metal;

struct DDrawPresentParams {
    uint mode;            // 0 = P8, 1 = 16-bit, 2 = 24/32-bit
    uint scaling;         // 0 = nearest, 1 = integer, 2 = bilinear
    uint src_width;
    uint src_height;
    uint src_pitch;       // bytes per row of the guest surface
    uint bytes_per_pixel; // 1, 2, 3 or 4
    uint dst_width;
    uint dst_height;
    uint ckey_enabled;
    uint ckey_low;
    uint ckey_high;
    uint reserved;
    uint4 mask;           // r, g, b, unused
    uint4 shift;          // trailing zero count of each mask
    uint4 maxv;           // mask >> shift (2^bits - 1 for contiguous masks)
};

struct DDrawVaryings {
    float4 position [[position]];
};

// Fullscreen triangle without a vertex buffer: ids 0..2 -> (-1,-1), (3,-1), (-1,3).
vertex DDrawVaryings ddraw_present_vertex(uint vid [[vertex_id]]) {
    const float2 uv = float2(float((vid << 1) & 2u), float(vid & 2u));
    DDrawVaryings out;
    out.position = float4(uv * 2.0 - 1.0, 0.0, 1.0);
    return out;
}

// Byte-wise little-endian fetch: works for any pitch and any buffer alignment.
static uint ddraw_fetch(device const uchar* src, constant DDrawPresentParams& p, uint x, uint y) {
    const uint o = y * p.src_pitch + x * p.bytes_per_pixel;
    uint v = uint(src[o]);
    if (p.bytes_per_pixel > 1u) v |= uint(src[o + 1u]) << 8;
    if (p.bytes_per_pixel > 2u) v |= uint(src[o + 2u]) << 16;
    if (p.bytes_per_pixel > 3u) v |= uint(src[o + 3u]) << 24;
    return v;
}

static bool ddraw_keyed(constant DDrawPresentParams& p, uint raw) {
    return p.ckey_enabled != 0u && raw >= p.ckey_low && raw <= p.ckey_high;
}

static float ddraw_channel(uint raw, uint mask, uint shift, uint maxv) {
    if (maxv == 0u) return 0.0;
    return precise::divide(float((raw & mask) >> shift), float(maxv));
}

static float3 ddraw_decode(constant DDrawPresentParams& p, device const uint* palette, uint raw) {
    if (p.mode == 0u) {
        const uint e = palette[raw & 0xFFu];
        return float3(float(e & 0xFFu), float((e >> 8) & 0xFFu), float((e >> 16) & 0xFFu)) / 255.0;
    }
    return float3(ddraw_channel(raw, p.mask.x, p.shift.x, p.maxv.x),
                  ddraw_channel(raw, p.mask.y, p.shift.y, p.maxv.y),
                  ddraw_channel(raw, p.mask.z, p.shift.z, p.maxv.z));
}

fragment float4 ddraw_present_fragment(DDrawVaryings in [[stage_in]],
                                       constant DDrawPresentParams& p [[buffer(0)]],
                                       device const uchar* src [[buffer(1)]],
                                       device const uint* palette [[buffer(2)]]) {
    const uint2 px = uint2(in.position.xy);
    const uint2 src_size = uint2(p.src_width, p.src_height);

    if (p.scaling == 2u) {
        // Bilinear on decoded colours, texel centres at +0.5, edges clamped.
        float2 uv = (float2(px) + 0.5) * float2(src_size) / float2(p.dst_width, p.dst_height) - 0.5;
        uv = clamp(uv, float2(0.0), float2(src_size - 1u));
        const uint2 i0 = uint2(floor(uv));
        const uint2 i1 = min(i0 + 1u, src_size - 1u);
        const float2 t = uv - float2(i0);
        // The nearest tap decides the colour key, so keyed edges stay where nearest puts them.
        const uint2 n = uint2(uv + 0.5);
        if (ddraw_keyed(p, ddraw_fetch(src, p, n.x, n.y))) discard_fragment();

        const uint2 taps[4] = {uint2(i0.x, i0.y), uint2(i1.x, i0.y), uint2(i0.x, i1.y), uint2(i1.x, i1.y)};
        const float weights[4] = {(1.0 - t.x) * (1.0 - t.y), t.x * (1.0 - t.y), (1.0 - t.x) * t.y, t.x * t.y};
        float3 acc = float3(0.0);
        float wsum = 0.0;
        for (uint k = 0u; k < 4u; ++k) {
            const uint raw = ddraw_fetch(src, p, taps[k].x, taps[k].y);
            if (ddraw_keyed(p, raw)) continue; // keyed taps do not bleed into their neighbours
            acc += weights[k] * ddraw_decode(p, palette, raw);
            wsum += weights[k];
        }
        return float4(acc / wsum, 1.0); // wsum > 0: the nearest tap is unkeyed and weighs >= 0.25
    }

    uint2 s;
    if (p.scaling == 1u) {
        // Largest whole factor that fits (at least 1); a source larger than the target is
        // cropped around its centre.
        const uint f = max(1u, min(p.dst_width / p.src_width, p.dst_height / p.src_height));
        const int2 scaled = int2(src_size * f);
        const int2 origin = (int2(p.dst_width, p.dst_height) - scaled) / 2;
        const int2 local = int2(px) - origin;
        if (any(local < 0) || any(local >= scaled)) return float4(0.0, 0.0, 0.0, 1.0);
        s = uint2(local) / f;
    } else {
        // Nearest: exact integer mapping of the target pixel centre onto the source.
        s = ((2u * px + 1u) * src_size) / (2u * uint2(p.dst_width, p.dst_height));
        s = min(s, src_size - 1u);
    }

    const uint raw = ddraw_fetch(src, p, s.x, s.y);
    if (ddraw_keyed(p, raw)) discard_fragment();
    return float4(ddraw_decode(p, palette, raw), 1.0);
}
