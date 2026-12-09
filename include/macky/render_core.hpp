#pragma once

#include "macky/d3d9_types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

struct SDL_Window;

namespace macky {

// ---- D3D9 -> Metal draw description (Phase 2 GPU path) ---------------------------------
//
// One layer: the bridge fills these with D3D9 values (D3DBLEND, D3DCMPFUNC, D3DCULL,
// D3DTEXTUREOP, D3DTA_*, D3DTADDRESS, D3DTEXF) and the backend maps them straight to Metal
// state objects (cached), so nothing is re-encoded per draw beyond the uniforms.

enum class GpuVertexFormat : uint8_t {
    Invalid,
    Float1, Float2, Float3, Float4,
    ColorBGRA8, // D3DDECLTYPE_D3DCOLOR (bytes B, G, R, A -> shader rgba)
    UByte4N,    // D3DDECLTYPE_UBYTE4N
    Short2N, Short4N, UShort2N, UShort4N,
    Half2, Half4,
    // Integer formats: only programmable vertex shaders read them (as float values, no normalization).
    UByte4,   // D3DDECLTYPE_UBYTE4
    Short2, Short4, // D3DDECLTYPE_SHORT2 / SHORT4
    // Packed 10-10-10-2 (programmable vertex shaders only; the MSL forces w = 1 as D3D9 does).
    UDec3,    // D3DDECLTYPE_UDEC3: unsigned 0..1023 (Metal UInt1010102Normalized, the MSL rescales)
    Dec3N,    // D3DDECLTYPE_DEC3N: signed normalized (Metal Int1010102Normalized)
};

// Fixed-function attribute slots (FF vertex shader in basic.metal).
enum GpuAttrSlot : uint32_t {
    kGpuAttrPosition = 0, // POSITION / POSITIONT (index 0)
    kGpuAttrColor0 = 1,   // COLOR0 (diffuse)
    kGpuAttrColor1 = 2,   // COLOR1 (specular)
    kGpuAttrTex0 = 3,     // TEXCOORD0..7 -> slots 3..10
    kGpuAttrNormal = 11,  // NORMAL (index 0): fixed-function lighting / texgen
    kGpuAttrPointSize = 12, // PSIZE (index 0): per-vertex point size, replaces D3DRS_POINTSIZE
    kGpuAttrBlendWeight = 13, // BLENDWEIGHT (index 0): D3DRS_VERTEXBLEND weights
    kGpuAttrBlendIndices = 14, // BLENDINDICES (index 0): D3DRS_INDEXEDVERTEXBLENDENABLE matrix indices
    kGpuAttrPosition1 = 15,    // POSITION (index 1): second position stream of D3DVBF_TWEENING
    kGpuAttrNormal1 = 16,      // NORMAL (index 1): second normal of D3DVBF_TWEENING
    kGpuAttrCount = 17,
};
constexpr uint32_t kGpuMaxStreams = 16;
constexpr uint32_t kGpuMaxStages = 8;    // D3DCAPS9.MaxTextureBlendStages / MaxSimultaneousTextures
constexpr uint32_t kGpuMaxTexCoords = 8; // TEXCOORD0..7
constexpr uint32_t kGpuMaxRenderTargets = 4; // D3DCAPS9.NumSimultaneousRTs
constexpr uint32_t kGpuMaxClipPlanes = 6;    // D3DCAPS9.MaxUserClipPlanes

enum class GpuPrimitive : uint8_t { Lines, LineStrip, Triangles, TriangleStrip, Points };

enum class GpuTextureFormat : uint8_t {
    BGRA8, // D3DFMT_A8R8G8B8 bytes / decoded 0xAARRGGBB pixels
    BGRX8, // D3DFMT_X8R8G8B8: alpha reads as 1
    BC1,   // DXT1
    BC2,   // DXT2 / DXT3
    BC3,   // DXT4 / DXT5
    A8,    // D3DFMT_A8: samples (0, 0, 0, a). Sampled textures only
    BGRA4, // D3DFMT_A4R4G4B4 bits (MTLPixelFormatABGR4Unorm read through a swizzle). Sampled textures only
    // Render target formats only (CreateRenderTarget; CreateTexture rejects them).
    R16F,    // D3DFMT_R16F          -> MTLPixelFormatR16Float     (samples r, 1, 1, 1)
    RG16F,   // D3DFMT_G16R16F       -> MTLPixelFormatRG16Float    (samples r, g, 1, 1)
    RGBA16F, // D3DFMT_A16B16G16R16F -> MTLPixelFormatRGBA16Float
    R32F,    // D3DFMT_R32F          -> MTLPixelFormatR32Float     (samples r, 1, 1, 1)
    // D3DFMT_A2R10G10B10 -> MTLPixelFormatBGR10A2Unorm: same bit layout (blue in bits 0-9, alpha
    // in 30-31), so a readback / Lock sees D3D9's bytes. RGB10A2Unorm is D3DFMT_A2B10G10R10.
    RGB10A2,
};

// Floating-point colour target: the pixel shader output is written unclamped (D3D9 clamps only
// fixed-point targets).
constexpr bool IsFloatTargetFormat(GpuTextureFormat f) {
    return f == GpuTextureFormat::R16F || f == GpuTextureFormat::RG16F || f == GpuTextureFormat::RGBA16F ||
           f == GpuTextureFormat::R32F;
}
// Bytes per pixel of a render target format.
constexpr uint32_t TargetBytesPerPixel(GpuTextureFormat f) {
    return f == GpuTextureFormat::R16F ? 2u : f == GpuTextureFormat::RGBA16F ? 8u : 4u;
}

// D3DRTYPE_TEXTURE / CUBETEXTURE / VOLUMETEXTURE -> MTLTextureType2D / Cube / 3D.
enum class GpuTextureType : uint8_t { Tex2D, Cube, Volume };

struct GpuTextureDesc {
    GpuTextureType type = GpuTextureType::Tex2D;
    uint32_t width = 0, height = 0; // cube: edge length (width == height)
    uint32_t depth = 1;             // volume only
    uint32_t levels = 1;            // mip levels; 0 = the full chain down to 1x1(x1)
    GpuTextureFormat format = GpuTextureFormat::BGRA8;
    // D3DUSAGE_AUTOGENMIPMAP: the full chain is allocated and GenerateMipmaps fills levels 1..N
    // from level 0 on the GPU. Not for BC formats (Metal cannot render to them).
    bool autogen_mipmaps = false;
};

// Texels [x0, x1) x [y0, y1) x [z0, z1) of one level.
struct GpuTextureBox {
    uint32_t x0 = 0, y0 = 0, z0 = 0, x1 = 0, y1 = 0, z1 = 1;
    bool Empty() const { return x0 >= x1 || y0 >= y1 || z0 >= z1; }
    bool Covers(const GpuTextureBox& o) const {
        return x0 <= o.x0 && y0 <= o.y0 && z0 <= o.z0 && x1 >= o.x1 && y1 >= o.y1 && z1 >= o.z1;
    }
    void Add(const GpuTextureBox& o) {
        if (o.Empty()) return;
        if (Empty()) { *this = o; return; }
        x0 = std::min(x0, o.x0); y0 = std::min(y0, o.y0); z0 = std::min(z0, o.z0);
        x1 = std::max(x1, o.x1); y1 = std::max(y1, o.y1); z1 = std::max(z1, o.z1);
    }
};

struct GpuVertexAttribute {
    GpuVertexFormat format = GpuVertexFormat::Invalid; // Invalid = absent
    uint32_t stream = 0;
    uint32_t offset = 0;
};

// One D3DVERTEXELEMENT9 (programmable vertex shaders bind inputs by usage / usage index).
struct GpuVertexElement {
    GpuVertexFormat format = GpuVertexFormat::Invalid;
    uint32_t stream = 0, offset = 0;
    uint32_t usage = 0, usage_index = 0; // D3DDECLUSAGE, UsageIndex
};
constexpr uint32_t kGpuMaxElements = 32;
constexpr uint32_t kGpuMaxSamplers = 16;

// D3DSAMP_* values as the game set them (the backend caches one MTLSamplerState per distinct set).
struct GpuSamplerState {
    uint32_t address_u = 1, address_v = 1, address_w = 1; // D3DTEXTUREADDRESS (WRAP 1 .. MIRRORONCE 5)
    uint32_t mag_filter = 1, min_filter = 1;              // D3DTEXTUREFILTERTYPE (POINT 1, LINEAR 2, ANISOTROPIC 3)
    uint32_t mip_filter = 0;                              // NONE 0 (level 0 only), POINT 1, LINEAR 2
    uint32_t max_anisotropy = 1;                          // 1..16, used when MAG or MIN is ANISOTROPIC
    uint32_t max_mip_level = 0;                           // D3DSAMP_MAXMIPLEVEL: most detailed level sampled (lodMinClamp)
    uint32_t border_color = 0;                            // D3DSAMP_BORDERCOLOR 0xAARRGGBB (ADDRESS = BORDER)
    uint32_t srgb = 0;                                    // D3DSAMP_SRGBTEXTURE: sampled through an sRGB texture view
    // D3DSAMP_MIPMAPLODBIAS: the DWORD the game set, reinterpreted as float (D3D9 stores it as
    // float bits). Applied by MTLSamplerDescriptor.lodBias (macOS 26+, S4.6, [-16, 15.999]).
    float lod_bias = 0.0f;
};

// A pixel shader sampler sN: texture and D3DSAMP_* state.
struct GpuSampler : GpuSamplerState {
    uint64_t texture = 0; // 0 = samples white
};

// What a compiled shader reads (CreateShader).
struct GpuShaderInfo {
    bool pixel = false;
    uint32_t sampler_mask = 0;        // pixel shader: samplers s# it samples
    uint32_t sampler_cube_mask = 0;   // ... declared dcl_cube (needs a cube texture)
    uint32_t sampler_volume_mask = 0; // ... declared dcl_volume (needs a volume texture)
};

// D3DQUERYTYPE_OCCLUSION / D3DQUERYTYPE_EVENT (CreateQuery).
enum class GpuQueryType : uint8_t { Occlusion, Event };

// Direct presentation counters since the backend was created (MetalBackend::PresentStats).
struct GpuPresentStats {
    uint64_t presented = 0;       // drawables handed to a present
    uint64_t skipped_hidden = 0;  // frames not shown: window hidden, no drawable requested
    uint64_t skipped_busy = 0;    // frames not shown: no drawable in time
    uint64_t waited = 0;          // presents that found the prefetch still running
};

// On-disk shader cache counters since the backend was created.
struct GpuShaderCacheStats {
    uint32_t msl_hits = 0, msl_misses = 0, msl_writes = 0; // bytecode_msl/<hash>.msl
    uint32_t pipeline_hits = 0, pipeline_misses = 0;        // MTLBinaryArchive lookups
    uint32_t archive_saves = 0;
    // In-memory side (process lifetime): CreateShader of a bytecode already translated, MSL
    // libraries compiled by Metal, render pipeline lookups that hit / missed the PipelineKey map.
    uint32_t msl_mem_hits = 0, msl_compiles = 0;
    uint64_t pso_hits = 0; // one per draw: 64-bit
    uint32_t pso_misses = 0;
    // Prepare step (MetalBackend::PreparePipelines), last run: list lines it named, pipelines it
    // built from their archive file (hits) / compiled cold / skipped (shader not available),
    // cold ones that no archive can hold (no colour written), shaders loaded and how many of them
    // were translated again from the saved bytecode, archive files written / compacted away, time.
    uint32_t prepare_lines = 0, prepare_archive_hits = 0, prepare_cold_compiles = 0, prepare_skipped = 0;
    uint32_t prepare_unarchivable = 0, prepare_shaders = 0, prepare_retranslated = 0;
    uint32_t prepare_files_written = 0, prepare_files_compacted = 0, prepare_workers = 0;
    double prepare_seconds = 0.0;
    uint32_t list_added = 0; // keys this run appended to pso_user.tsv
    // Negative cache and crash memory (macky/shader_prep.hpp): translations skipped because they
    // already failed with this translator; pipelines skipped by a crash / timeout verdict for this
    // macOS build (prepare step / draws); markers of a crashed earlier run turned into verdicts.
    uint32_t msl_negative_hits = 0, prepare_negative = 0, pso_negative_skips = 0, crash_recovered = 0;
    uint32_t prepare_files_pruned = 0; // archive files no list key reached, past the age or size cap
    // MACKY_PSO_ASYNC=1: pipelines compiled off the render thread, draws put off while one was not
    // ready (VIvid "put_off"), compiles dropped past the 60 s cap.
    uint32_t pso_async_compiles = 0, pso_put_off = 0, pso_timeouts = 0;
};

struct GpuVertexStream {
    uint64_t buffer = 0;          // persistent buffer (CreateBuffer); 0 = use `data`
    const void* data = nullptr;   // transient bytes (DrawPrimitiveUP / locked buffers)
    size_t size = 0;
    uint32_t offset = 0;          // stream offset in bytes
    uint32_t stride = 0;
    // SetStreamSourceFreq(D3DSTREAMSOURCE_INSTANCEDATA | n): the stream advances once every n
    // instances (MTLVertexStepFunctionPerInstance, stepRate n). 0 = per vertex.
    uint32_t instance_step_rate = 0;
};

struct GpuTextureStage : GpuSamplerState {
    // D3DTSS_* values as the game set them; D3DSAMP_* in the base.
    uint32_t color_op = 1, color_arg1 = 2, color_arg2 = 1, color_arg0 = 1;
    uint32_t alpha_op = 1, alpha_arg1 = 2, alpha_arg2 = 1, alpha_arg0 = 1;
    uint32_t result_arg = 1;
    uint32_t constant = 0;        // D3DTSS_CONSTANT (D3DCOLOR ARGB): what D3DTA_CONSTANT reads
    uint64_t texture = 0;         // 0 = no texture (samples as white)
    // Tex2D or Cube (FFP-01: a cube map on a fixed-function stage samples with the stage's
    // texcoord .xyz, e.g. D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR). Volume stages read white.
    GpuTextureType texture_type = GpuTextureType::Tex2D;
    // D3DTSS_BUMPENVMAT00, 01, 10, 11 and BUMPENVLSCALE / LOFFSET (floats as the game set them):
    // read when this stage is D3DTOP_BUMPENVMAP / BUMPENVMAPLUMINANCE.
    float bump_mat[4] = {0, 0, 0, 0};
    float bump_lscale = 0.0f, bump_loffset = 0.0f;
};

// Fixed-function vertex output texcoord n (= texture stage n: its D3DTSS_TEXCOORDINDEX and
// D3DTSS_TEXTURETRANSFORMFLAGS, matrix D3DTS_TEXTUREn). A pixel shader reads output n as tN.
struct GpuTexCoordGen {
    uint32_t index = 0;     // input set (TEXCOORDINDEX low word, 0..7)
    uint32_t gen = 0;       // TEXCOORDINDEX >> 16: D3DTSS_TCI_PASSTHRU 0, CAMERASPACENORMAL 1,
                            // CAMERASPACEPOSITION 2, CAMERASPACEREFLECTIONVECTOR 3, SPHEREMAP 4
    uint32_t transform = 0; // D3DTTFF_DISABLE 0, COUNT1..4, | D3DTTFF_PROJECTED 256
    float matrix[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; // row-major D3DMATRIX
};

// D3DLIGHT9 as the game set it (world space; the backend moves it to camera space with `view`).
constexpr uint32_t kGpuMaxLights = 8; // D3DCAPS9.MaxActiveLights
struct GpuLight {
    uint32_t type = 3; // D3DLIGHTTYPE: POINT 1, SPOT 2, DIRECTIONAL 3
    float diffuse[4]{}, specular[4]{}, ambient[4]{};
    float position[3]{}, direction[3]{};
    float range = 0, falloff = 0, attenuation0 = 0, attenuation1 = 0, attenuation2 = 0, theta = 0, phi = 0;
};

// D3DMATERIAL9.
struct GpuMaterial {
    float diffuse[4]{}, ambient[4]{}, specular[4]{}, emissive[4]{};
    float power = 0;
};

struct GpuDrawDesc {
    uint64_t target = 0;        // CreateRenderTarget handle (D3D9 render target 0)
    // D3D9 render targets 1..3 (SetRenderTarget(1..3)), 0 = unbound. Same size as `target`; the
    // pixel shader's oC1..oC3 go there (the fixed-function stage writes target 0 only).
    uint64_t extra_targets[kGpuMaxRenderTargets - 1]{};
    uint32_t extra_write_masks[kGpuMaxRenderTargets - 1] = {0xF, 0xF, 0xF}; // D3DRS_COLORWRITEENABLE1..3
    uint64_t depth_stencil = 0; // CreateDepthStencil handle; 0 = the target's own depth-stencil
    GpuPrimitive primitive = GpuPrimitive::Triangles;
    GpuVertexAttribute attrs[kGpuAttrCount];
    GpuVertexStream streams[kGpuMaxStreams];

    // Vertex range: non-indexed draws use vertex_start/count; indexed draws read `count`
    // indices from index_buffer (or index_data) at index_offset bytes, plus base_vertex.
    uint32_t vertex_start = 0, count = 0;
    bool indexed = false, index32 = false;
    uint64_t index_buffer = 0;
    const void* index_data = nullptr;
    size_t index_size = 0;
    uint32_t index_offset = 0;
    int32_t base_vertex = 0;

    bool pretransformed = false; // POSITIONT (XYZRHW): screen-space input
    float wvp[16]{};             // world * view * proj, row-major D3DMATRIX
    uint32_t default_diffuse = 0xFFFFFFFFu; // used when COLOR0 is absent (0xAARRGGBB)
    float viewport[6]{};         // X, Y, Width, Height, MinZ, MaxZ
    bool scissor_enable = false;
    int32_t scissor[4]{};        // left, top, right, bottom

    uint32_t cull = 1;           // D3DCULL
    bool depth_test = false, depth_write = false;
    uint32_t depth_func = 4;     // D3DCMPFUNC
    // D3DRS_STENCIL*: funcs are D3DCMPFUNC, ops D3DSTENCILOP. The plain set applies to clockwise
    // (front) faces; with two_sided_stencil the ccw_* set applies to counter-clockwise faces.
    bool stencil_enable = false, two_sided_stencil = false;
    uint32_t stencil_func = 8, stencil_fail = 1, stencil_zfail = 1, stencil_pass = 1;
    uint32_t ccw_stencil_func = 8, ccw_stencil_fail = 1, ccw_stencil_zfail = 1, ccw_stencil_pass = 1;
    uint32_t stencil_ref = 0, stencil_mask = 0xFFFFFFFFu, stencil_write_mask = 0xFFFFFFFFu;
    bool blend = false, separate_alpha = false;
    uint32_t src_blend = 2, dst_blend = 1, blend_op = 1;
    uint32_t src_blend_alpha = 2, dst_blend_alpha = 1, blend_op_alpha = 1;
    uint32_t blend_factor = 0xFFFFFFFFu;
    uint32_t write_mask = 0xF;   // D3DCOLORWRITEENABLE bits (R=1, G=2, B=4, A=8)
    bool alpha_test = false;
    uint32_t alpha_func = 8, alpha_ref = 0;
    uint32_t texture_factor = 0xFFFFFFFFu;
    GpuTextureStage stages[kGpuMaxStages];
    uint32_t stage_count = 0;    // stages before the first D3DTOP_DISABLE
    // Output texcoords of the fixed-function vertex stage (also feeds a pixel shader's tN).
    // Default: output n = input set 0, untransformed (set index per output).
    GpuTexCoordGen texcoords[kGpuMaxTexCoords];

    // ---- Rasterizer (D3DRS_FILLMODE, D3DRS_DEPTHBIAS / SLOPESCALEDEPTHBIAS).
    bool wireframe = false;      // D3DFILL_WIREFRAME: MTLTriangleFillModeLines
    // D3D9 depth bias: Offset = m * slope_scale + depth_bias, in z units (floats as the render
    // states hold them). Metal's constant bias is in units of the minimum resolvable depth: the
    // backend scales it by 2^24 (24-bit depth r, as D24S8 surfaces have; DXVK does the same).
    float depth_bias = 0.0f, slope_scale_depth_bias = 0.0f;
    // D3DRS_SRGBWRITEENABLE: colour written to render target 0 goes through linear -> sRGB
    // (D3D9 hardware converts before blending: done on the shader output).
    bool srgb_write = false;
    // D3DRS_SHADEMODE = D3DSHADE_FLAT: fixed-function colours come from the first vertex of each triangle.
    bool flat_shade = false;
    // D3DRS_MULTISAMPLEMASK on a multisampled target (bit i = sample i). Metal has no fixed-function
    // sample mask: a mask that enables none of the target's samples drops the draw (nothing written,
    // as in D3D9); any other mask draws every sample.
    uint32_t sample_mask = 0xFFFFFFFFu;

    // ---- Instancing (SetStreamSourceFreq): D3DSTREAMSOURCE_INDEXEDDATA | n on the geometry
    // stream -> n instances of an indexed draw; per-instance streams carry instance_step_rate.
    uint32_t instance_count = 1;

    // ---- Vertex blending (D3DRS_VERTEXBLEND 1..3 weights: 2..4 matrices WORLD..WORLD3),
    // untransformed vertices through the fixed-function vertex stage. Weights from BLENDWEIGHT;
    // the last matrix gets 1 - sum of the others.
    uint32_t vertex_blend = 0;     // D3DVBF_DISABLE 0, 1WEIGHTS 1, 2WEIGHTS 2, 3WEIGHTS 3
    float world_blend[3][16]{};    // D3DTS_WORLD1..3 (WORLDMATRIX(1..3)), row-major
    float proj[16]{};              // D3DTS_PROJECTION (used by vertex blending)
    // D3DRS_INDEXEDVERTEXBLENDENABLE: the matrix of each weight is D3DTS_WORLDMATRIX(index), the
    // index per vertex from BLENDINDICES (component k for weight k). `world_matrices` points at
    // world_matrix_count row-major matrices (WORLDMATRIX(0..n-1), valid during Draw); an index
    // past them is an unset matrix = identity. Works with vertex_blend 0 (D3DVBF_0WEIGHTS, one
    // matrix) .. 3.
    bool indexed_blend = false;
    const float* world_matrices = nullptr;
    uint32_t world_matrix_count = 0;
    // D3DVBF_TWEENING: position (and normal) = lerp(POSITION0, POSITION1, tween_factor)
    // (D3DRS_TWEENFACTOR) through the single WORLD matrix.
    bool tweening = false;
    float tween_factor = 0.0f;

    // ---- Fixed-function lighting (D3D9 "Mathematics of Lighting"), computed in camera space.
    // Used only by the fixed-function vertex stage with untransformed vertices; off = the vertex
    // colours (or default_diffuse) pass through as before.
    bool lighting_enabled = false;  // D3DRS_LIGHTING
    bool specular_enabled = false;  // D3DRS_SPECULARENABLE: specular computed and added after the stages
    bool color_vertex = true;       // D3DRS_COLORVERTEX
    bool local_viewer = true;       // D3DRS_LOCALVIEWER
    bool normalize_normals = false; // D3DRS_NORMALIZENORMALS
    uint32_t ambient_color = 0;     // D3DRS_AMBIENT (0xAARRGGBB)
    // D3DRS_*MATERIALSOURCE (D3DMCS_MATERIAL 0, COLOR1 1, COLOR2 2), used when color_vertex is on.
    uint32_t diffuse_source = 1, specular_source = 2, ambient_source = 0, emissive_source = 0;
    GpuMaterial material;
    float world[16]{}, view[16]{}; // row-major D3DMATRIX (D3DTS_WORLD, D3DTS_VIEW)
    GpuLight lights[kGpuMaxLights];
    uint32_t light_count = 0;      // enabled lights, lights[0..light_count-1]

    // ---- Points (D3DPT_POINTLIST). Sizes in pixels (floats as the render states hold them).
    float point_size = 1.0f;                            // D3DRS_POINTSIZE (PSIZE attribute wins)
    float point_size_min = 1.0f, point_size_max = 64.0f; // D3DRS_POINTSIZE_MIN / _MAX
    bool point_sprite_enable = false;                    // D3DRS_POINTSPRITEENABLE: texcoords = point coord
    bool point_scale_enable = false;                     // D3DRS_POINTSCALEENABLE
    float point_scale_a = 1.0f, point_scale_b = 0.0f, point_scale_c = 0.0f; // D3DRS_POINTSCALE_A/B/C

    // ---- Fog (D3DRS_FOG*). Table (pixel) fog wins over vertex fog. Factor f: 1 = no fog;
    // final rgb = f * colour + (1 - f) * fog_color, after the texture stages / a ps_1_x..2_x pixel
    // shader (ps_3_0 does its own fog). Modes are D3DFOGMODE: NONE 0, EXP 1, EXP2 2, LINEAR 3.
    bool fog_enable = false;     // D3DRS_FOGENABLE
    uint32_t fog_color = 0;      // D3DRS_FOGCOLOR (0xAARRGGBB, alpha ignored)
    uint32_t fog_table_mode = 0; // D3DRS_FOGTABLEMODE: per pixel, from depth
    uint32_t fog_vertex_mode = 0; // D3DRS_FOGVERTEXMODE: per vertex (fixed-function vertex stage);
                                  // NONE = the vertex's specular alpha, a vertex shader = its oFog
    bool fog_range = false;      // D3DRS_RANGEFOGENABLE: vertex fog from the eye distance, not z
    // Table fog depth: eye-relative w when the projection is perspective (D3DPRASTERCAPS_WFOG),
    // otherwise the z buffer value (ZFOG). The bridge decides from D3DTS_PROJECTION.
    bool fog_wfog = false;
    float fog_start = 0.0f, fog_end = 1.0f, fog_density = 1.0f; // D3DRS_FOGSTART / FOGEND / FOGDENSITY

    // ---- User clip planes (SetClipPlane / D3DRS_CLIPPLANEENABLE). A vertex is kept where
    // A*x + B*y + C*z + D*w >= 0. Fixed function: world space (untransformed vertices only;
    // POSITIONT is never clipped). Vertex shader: clip space (its output position).
    uint32_t clip_plane_enable = 0; // bit i = clip_planes[i]
    float clip_planes[kGpuMaxClipPlanes][4]{};

    // ---- Programmable shaders (CreateShader handles; 0 = fixed function for that stage).
    // A programmable vertex shader reads `elements` (the declaration or FVF) instead of
    // `attrs`; its float constants are vs_float[0..255] (float4), integer vs_int[16][4],
    // boolean vs_bool[16]. A programmable pixel shader samples `samplers` and reads ps_*
    // (ps_float: 224 float4). Constant arrays are read during Draw only.
    uint64_t vertex_shader = 0, pixel_shader = 0;
    GpuVertexElement elements[kGpuMaxElements];
    uint32_t element_count = 0;
    GpuSampler samplers[kGpuMaxSamplers];
    const float* vs_float = nullptr;
    const int32_t* vs_int = nullptr;
    const uint32_t* vs_bool = nullptr;
    const float* ps_float = nullptr;
    const int32_t* ps_int = nullptr;
    const uint32_t* ps_bool = nullptr;
};

// Draws whose render target (one of the colour targets) is also bound as a texture: a feedback
// loop (MetalBackend::Draw). Cumulative for the backend's life.
struct GpuFeedbackLoopStats {
    uint64_t copied = 0;  // the draw reads the target: it sampled a copy taken just before the draw
    uint64_t unbound = 0; // bound on a fixed-function stage that does not read it: bound as white
    uint64_t failed = 0;  // the copy could not be made: the draw was refused
};

/**
 * Pure C++17 interface to the Objective-C++ Metal backend (MTLDevice, CAMetalLayer, MTLRenderPipelineState).
 *
 * Two modes: Initialize() presents to an SDL window (CAMetalLayer); InitializeHeadless()
 * renders only offscreen (render targets + readback), which is what the x86 D3D9 bridge uses.
 */
class MetalBackend {
public:
    MetalBackend();
    ~MetalBackend();

    MetalBackend(const MetalBackend&) = delete;
    MetalBackend& operator=(const MetalBackend&) = delete;

    bool Initialize(SDL_Window* window, uint32_t width, uint32_t height, const std::string& metallib_path);
    // Offscreen only. metallib: the app bundle's macky_basic.metallib, else $MACKY_METALLIB, else `metallib_path`.
    bool InitializeHeadless(const std::string& metallib_path);
    bool IsReady() const;
    void Shutdown();

    void BeginFrame(float clear_r, float clear_g, float clear_b, float clear_a);
    uint64_t CreateTexture2D(uint32_t width, uint32_t height);
    void UpdateTexture2D(uint64_t handle, uint32_t width, uint32_t height, const void* bgra_pixels, uint32_t pitch);
    void DestroyTexture2D(uint64_t handle);
    void BindTexture2D(uint32_t stage, uint64_t handle);
    void DrawVertices(const void* data, size_t byte_size, uint32_t vertex_count);
    void EndFrameAndPresent();

    // ---- Offscreen D3D9 path -------------------------------------------------------------
    bool SupportsBCTextures() const;
    // 2D texture with one level; BC formats require SupportsBCTextures().
    uint64_t CreateTexture(uint32_t width, uint32_t height, GpuTextureFormat format);
    // 2D (with mipmaps), cube (6 faces x levels) or volume (width x height x depth x levels).
    uint64_t CreateTexture(const GpuTextureDesc& desc);
    // Uploads level 0 (face 0): `pitch` bytes per row (per block row for BC formats).
    void UploadTexture(uint64_t handle, const void* data, uint32_t pitch);
    // Uploads one whole level of one face (D3DCUBEMAP_FACES order: +X -X +Y -Y +Z -Z; 0 for 2D
    // and volume). Volumes take the level's depth slices back to back, `slice_pitch` bytes apart
    // (0 = pitch * block rows).
    void UploadTextureLevel(uint64_t handle, uint32_t level, uint32_t face, const void* data, uint32_t pitch,
                            uint32_t slice_pitch = 0);
    // Uploads part of a level: `data` is the first texel (block) of `box`. Draws already recorded
    // keep the old contents; everything outside `box` is kept. BC boxes lie on block edges (or
    // end at the level's edge).
    void UploadTextureRegion(uint64_t handle, uint32_t level, uint32_t face, const GpuTextureBox& box, const void* data,
                             uint32_t pitch, uint32_t slice_pitch = 0);
    // True when a partial upload costs no full copy: the GPU is done with the texture, or a spare
    // storage is ready. False: uploading the whole level is cheaper.
    bool TextureRegionIsCheap(uint64_t handle);
    // D3DUSAGE_AUTOGENMIPMAP: rebuilds levels 1..N from level 0 on the GPU (blit encoder), in order
    // with the draws already recorded. No-op for single-level or BC textures.
    void GenerateMipmaps(uint64_t handle);
    uint32_t TextureLevelCount(uint64_t handle) const; // 0 = unknown handle

    uint64_t CreateBuffer(size_t bytes);
    void UpdateBuffer(uint64_t handle, const void* data, size_t bytes);
    // Writes `bytes` at `offset` (D3D9 Lock range). The mode is the D3DLOCK_* hint the game gave:
    //   Preserve:    no hint. If the GPU may still read the buffer it is renamed and the old
    //                contents copied over, so earlier draws keep what they were recorded with.
    //   Discard:     D3DLOCK_DISCARD. Renamed when busy, without copying: the rest is undefined.
    //   NoOverwrite: D3DLOCK_NOOVERWRITE. Written in place even when busy: the game promises not
    //                to touch bytes a recorded draw reads.
    enum class BufferUpdate : uint8_t { Preserve, Discard, NoOverwrite };
    void UpdateBufferRange(uint64_t handle, size_t offset, const void* data, size_t bytes, BufferUpdate mode);
    void DestroyBuffer(uint64_t handle);

    // Colour target (BGRA8, or one of the render-target-only formats: R16F, RG16F, RGBA16F, R32F,
    // RGB10A2) with its own Depth32Float_Stencil8 depth-stencil, cleared to opaque black / depth 1
    // / stencil 0. The handle is also a texture handle (sampling the colour, e.g. for
    // render-to-texture; missing channels of R16F / RG16F / R32F sample as 1, as in D3D9).
    //
    // Multisampled (samples 2 / 4 / 8, D3DMULTISAMPLE_*): draws go to a hidden sampleCount-N colour
    // texture (and an N-sample own depth-stencil) and every pass ends with StoreAndMultisampleResolve
    // into the one-sample colour texture behind the handle. So readback, StretchRenderTarget (the
    // D3D9 resolve), present and sampling all see the resolved image; CPU writes (WriteRenderTarget)
    // are copied back into the samples before the next pass that loads them. Draws need a
    // depth-stencil with the same sample count (a mismatched one is replaced by the target's own).
    uint64_t CreateRenderTarget(uint32_t width, uint32_t height, GpuTextureFormat format = GpuTextureFormat::BGRA8,
                                uint32_t samples = 1);
    uint32_t RenderTargetSamples(uint64_t handle) const; // 1 for unknown handles
    // Whether a render target of `format` (resp. the Depth32Float_Stencil8 depth-stencil) can have
    // `samples` samples on the system default Metal device, resolve included (static: answers
    // IDirect3D9::CheckDeviceMultiSampleType before any device exists). 1 is always true.
    static bool SupportsSampleCount(GpuTextureFormat format, uint32_t samples);
    static bool SupportsDepthSampleCount(uint32_t samples);
    GpuTextureFormat RenderTargetFormat(uint64_t handle) const; // BGRA8 for unknown handles
    void DestroyRenderTarget(uint64_t handle);
    // Standalone Depth32Float_Stencil8 surface (D3D9 depth-stencil surface), cleared to depth 1 /
    // stencil 0. Draws and clears that name it share it between render targets; it must be at
    // least as large as the target it is used with.
    // `samples` > 1: multisampled (draw it only with targets of the same sample count; its depth
    // is not read back or written from the CPU, as D3D9 cannot lock it either).
    uint64_t CreateDepthStencil(uint32_t width, uint32_t height, uint32_t samples = 1);
    void DestroyDepthStencil(uint64_t handle);
    // D3D9 Clear: flags D3DCLEAR_TARGET (1) / ZBUFFER (2) / STENCIL (4); rects (left, top,
    // right, bottom) in pixels, none = whole target. Colour is 0xAARRGGBB; depth and stencil go
    // to `depth_stencil` (0 = the target's own).
    void ClearRenderTarget(uint64_t handle, uint32_t flags, uint32_t argb, float z, const int32_t* rects, uint32_t rect_count,
                           uint32_t stencil = 0, uint64_t depth_stencil = 0);
    // D3D9 shader bytecode (the CreateVertexShader / CreatePixelShader tokens) translated to
    // MSL and compiled once per unique bytecode (shared handle). 0 = it cannot run on the GPU
    // (logged once per bytecode): draws that use it fall back.
    uint64_t CreateShader(const uint32_t* tokens, size_t count, GpuShaderInfo* info = nullptr);
    // On-disk shader cache: <dir>/bytecode_msl/<hash>.msl (translated MSL per bytecode),
    // <dir>/bytecode/<hash>.bin (the bytecode, to translate again), <dir>/pso_user.tsv (pipeline
    // list, only grows) and <dir>/pso_archive/ (MTLBinaryArchive files with a .keys index). Without
    // a call: $MACKY_SHADER_CACHE_DIR, else ~/Library/Application Support/MackyGames/
    // <CFBundleName>/shader_cache inside an .app, else off. "" = off. MACKY_NO_SHADER_CACHE=1
    // always turns it off (cold-compile measurements). Call before the first CreateShader.
    void SetShaderCacheDir(const std::string& dir);
    std::string ShaderCacheDir() const;
    // Writes this session's new pipelines as an archive file now (Shutdown and Flush also do it).
    void SaveShaderCache();
    // Prepare step: builds in parallel every pipeline the lists name (<dir>/pso_user.tsv plus the
    // seed list: $MACKY_PSO_SEED, else Resources/pso_manifest.tsv of the .app) from the archives,
    // regenerates the single archive when something missed or session segments are loose, and
    // fills the caches Draw uses. Runs by itself at the end of InitializeHeadless / SetShaderCacheDir
    // (before the first frame); MACKY_PSO_PREPARE=0 skips it. Safe to call again (no-op per dir).
    void PreparePipelines();
    // progress(done, total) is called from the calling thread, and only when the step is slow
    // (past 0.5 s with 0.3 s or more still to go, as NX2Apple's front end); a last (total, total)
    // call follows if it was ever called. Set it before InitializeHeadless. Without one, progress
    // goes to stderr.
    using PrepareProgressFn = std::function<void(uint32_t done, uint32_t total)>;
    void SetPrepareProgressCallback(PrepareProgressFn fn);
    GpuShaderCacheStats ShaderCacheStats() const;
    // Pipelines being compiled off the render thread right now (MACKY_PSO_ASYNC=1; 0 otherwise).
    int PsoCompilesInFlight() const;
    // False when the draw cannot be expressed (unsupported format / missing data).
    bool Draw(const GpuDrawDesc& desc);
    GpuFeedbackLoopStats FeedbackLoopStats() const;
    // Waits for the GPU and copies the target out (argb: width*height 0xAARRGGBB, other formats
    // converted and clamped to 0..1, missing channels 1; depth optional, read from
    // `depth_stencil`, 0 = the target's own).
    bool ReadRenderTarget(uint64_t handle, uint32_t* argb, float* depth, uint64_t depth_stencil = 0);
    // The target's own bytes (width * height * TargetBytesPerPixel, rows packed): floats above 1.0
    // stay as they are.
    bool ReadRenderTargetRaw(uint64_t handle, void* out, size_t bytes);
    // Replaces the target contents (depth optional, written to `depth_stencil`; stencil kept).
    // argb is converted to the target's format.
    bool WriteRenderTarget(uint64_t handle, const uint32_t* argb, const float* depth, uint64_t depth_stencil = 0);

    // ---- Surface copies on the GPU (IDirect3DDevice9::StretchRect / UpdateSurface /
    // GetRenderTargetData), recorded in order with the draws: a copy sees every draw recorded
    // before it, draws recorded after it see the copy. No GPU wait.
    // Copies `src_rect` of `src` (a render target, or a 2D texture from CreateTexture) into
    // `dst_rect` of render target `dst`. Rects are {left, top, right, bottom}, non-empty and inside
    // each surface. Same size and same pixel format: a plain copy; otherwise (stretch, format
    // conversion, src == dst) a draw sampling with `filter` D3DTEXF_LINEAR (2) or nearest
    // (D3DTEXF_NONE 0 / POINT 1). Colour only: depth-stencil is never touched. False = not done.
    bool StretchRenderTarget(uint64_t src, const int32_t* src_rect, uint64_t dst, const int32_t* dst_rect, uint32_t filter);
    // StretchRect between two depth-stencil surfaces (CreateDepthStencil handles of the same size):
    // a whole-surface copy of depth and stencil, in order with the draws. False = not done.
    bool CopyDepthStencil(uint64_t src, uint64_t dst);
    // GetRenderTargetData without waiting: records a copy of the whole target into a staging
    // buffer and submits it. Returns a ticket (0 = failed) for EndReadback / CancelReadback.
    uint64_t BeginReadback(uint64_t handle);
    // Waits until the copy is done and copies `bytes` (rows packed, width * TargetBytesPerPixel:
    // the target's own bytes, floats unconverted) out. The ticket is consumed.
    bool EndReadback(uint64_t ticket, void* out, size_t bytes);
    void CancelReadback(uint64_t ticket);

    // ---- Queries (IDirect3DQuery9). Occlusion: samples that pass the depth / stencil test
    // between BeginQuery and EndQuery, counted by Metal (MTLVisibilityResultModeCounting); clears
    // are not counted. One occlusion query counts at a time (a BeginQuery ends the active one).
    // Event: EndQuery marks the point in the command stream; ready once the GPU passed it.
    uint64_t CreateQuery(GpuQueryType type);
    void DestroyQuery(uint64_t handle);
    void BeginQuery(uint64_t handle);
    void EndQuery(uint64_t handle);
    // True = ready (*value = visible samples; event: 1). False = the GPU has not finished it yet
    // (D3D9 S_FALSE); the command buffer holding it is submitted so it will finish. A query never
    // issued is ready with 0.
    bool GetQueryResult(uint64_t handle, uint64_t* value);
    // Submits the pending work without waiting (end of a frame).
    void Flush();

    // ---- Direct presentation (no GPU -> CPU readback) -------------------------------------
    // CAMetalLayer (as void*, so this header stays C++) the offscreen backend presents to;
    // nullptr detaches it. The layer gets this device and BGRA8Unorm.
    void SetPresentLayer(void* ca_metal_layer);
    bool HasPresentLayer() const;
    // Draws render target `rt_handle` into the layer's next drawable on the GPU (scaled to the
    // drawable size), after every draw already recorded, and presents it. No ReadRenderTarget,
    // no waitUntilCompleted. False: no layer, unknown target, or no drawable available.
    // The game thread never calls nextDrawable: the next drawable is requested on a background
    // queue after each present. A hidden window (minimized, ordered out, fully occluded) skips
    // the frame without asking for one; with every drawable in use it waits for one at most
    // 100 ms, never the 1 s of nextDrawable (src/render_core/drawable_source.hpp).
    bool PresentRenderTargetToLayer(uint64_t rt_handle);
    // Vsync the game asked for, in refreshes: 0 = D3DPRESENT_INTERVAL_IMMEDIATE (the layer's
    // displaySyncEnabled off), 1 = ONE / DEFAULT, 2..4 = TWO..FOUR (the drawable stays at least
    // that many 60 Hz refreshes). Default 1.
    void SetPresentInterval(uint32_t refreshes);
    // Window state for the direct presentation: -1 automatic (the layer's NSWindow, default),
    // 0 visible, 1 hidden (a host that knows better, tests).
    void SetPresentWindowHidden(int hidden);
    GpuPresentStats PresentStats() const;
    // Source rectangle (x, y, w, h in pixels of the presented target, i.e. the back buffer):
    // only that area is shown, stretched over the whole drawable (gamma and
    // filter as always: nearest when 1:1, linear when scaled). The rectangle is clamped to the target;
    // an empty one counts as none. ClearPresentSourceRect (or never calling it) shows the whole
    // target, as before. Takes effect on the next PresentRenderTargetToLayer.
    void SetPresentSourceRect(int32_t x, int32_t y, int32_t w, int32_t h);
    void ClearPresentSourceRect();
    // Proportions of the shown area: -1 automatic (default: kept while the layer's window is in
    // native macOS full screen, stretched over the whole drawable otherwise, as before), 0 always
    // stretched, 1 always kept. Kept = the largest rectangle of the shown area's shape, centered,
    // with black bars (macky/present_fit.hpp AspectFitRect); hosts map the mouse through the same
    // rectangle (present::MapWindowPointToGame with keep_aspect).
    void SetPresentKeepAspect(int keep);
    // IDirect3DDevice9::SetGammaRamp: D3DGAMMARAMP (red[256], green[256], blue[256] WORDs) the
    // direct presentation maps every channel through. nullptr = identity.
    void SetGammaRamp(const uint16_t* ramp);
    // Tests: with `on`, PresentRenderTargetToLayer waits for the GPU and keeps the drawable's
    // texture (the layer becomes readable: framebufferOnly off) for ReadLastPresented.
    void SetPresentReadback(bool on);
    // Copies the last presented drawable as 0xAARRGGBB (BGRA8) into `argb` (w x h pixels, the
    // drawable's size). False: no readback / nothing presented / size mismatch.
    bool ReadLastPresented(uint32_t* argb, uint32_t w, uint32_t h);

    std::string DeviceName() const;
    uint64_t RecommendedVramBytes() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace macky
