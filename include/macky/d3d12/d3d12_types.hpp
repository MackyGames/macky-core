#pragma once

#include "macky/dxgi/dxgi_types.hpp"

#include <cstddef>
#include <cstdint>

namespace macky::d3d12 {

// Direct3D 12 vocabulary in pure C++17. Enum values follow d3d12.h / d3dcommon.h of the
// Windows SDK. Pointers to COM interfaces become pointers to the macky::d3d12 classes.

using dxgi::DXGI_FORMAT;
using dxgi::DXGI_SAMPLE_DESC;
using dxgi::HRESULT;

class D3D12Resource;

enum D3D12_COMMAND_LIST_TYPE : uint32_t {
    D3D12_COMMAND_LIST_TYPE_DIRECT = 0,
    D3D12_COMMAND_LIST_TYPE_BUNDLE = 1,
    D3D12_COMMAND_LIST_TYPE_COMPUTE = 2,
    D3D12_COMMAND_LIST_TYPE_COPY = 3,
};

struct D3D12_COMMAND_QUEUE_DESC {
    D3D12_COMMAND_LIST_TYPE Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    int32_t Priority = 0;
    uint32_t Flags = 0;
    uint32_t NodeMask = 0;
};

enum D3D12_HEAP_TYPE : uint32_t {
    D3D12_HEAP_TYPE_DEFAULT = 1,
    D3D12_HEAP_TYPE_UPLOAD = 2,
    D3D12_HEAP_TYPE_READBACK = 3,
    D3D12_HEAP_TYPE_CUSTOM = 4,
};

struct D3D12_HEAP_PROPERTIES {
    D3D12_HEAP_TYPE Type = D3D12_HEAP_TYPE_DEFAULT;
    uint32_t CPUPageProperty = 0;        // D3D12_CPU_PAGE_PROPERTY_UNKNOWN
    uint32_t MemoryPoolPreference = 0;   // D3D12_MEMORY_POOL_UNKNOWN
    uint32_t CreationNodeMask = 1;
    uint32_t VisibleNodeMask = 1;
};

enum D3D12_HEAP_FLAGS : uint32_t { D3D12_HEAP_FLAG_NONE = 0 };

enum D3D12_RESOURCE_DIMENSION : uint32_t {
    D3D12_RESOURCE_DIMENSION_UNKNOWN = 0,
    D3D12_RESOURCE_DIMENSION_BUFFER = 1,
    D3D12_RESOURCE_DIMENSION_TEXTURE1D = 2,
    D3D12_RESOURCE_DIMENSION_TEXTURE2D = 3,
    D3D12_RESOURCE_DIMENSION_TEXTURE3D = 4,
};

enum D3D12_TEXTURE_LAYOUT : uint32_t {
    D3D12_TEXTURE_LAYOUT_UNKNOWN = 0,
    D3D12_TEXTURE_LAYOUT_ROW_MAJOR = 1,
};

enum D3D12_RESOURCE_FLAGS : uint32_t {
    D3D12_RESOURCE_FLAG_NONE = 0,
    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET = 0x1,
    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL = 0x2,
    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS = 0x4,
    D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE = 0x8,
};

struct D3D12_RESOURCE_DESC {
    D3D12_RESOURCE_DIMENSION Dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    uint64_t Alignment = 0;
    uint64_t Width = 0;
    uint32_t Height = 1;
    uint16_t DepthOrArraySize = 1;
    uint16_t MipLevels = 1;
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_UNKNOWN;
    DXGI_SAMPLE_DESC SampleDesc{};
    D3D12_TEXTURE_LAYOUT Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    uint32_t Flags = D3D12_RESOURCE_FLAG_NONE;   // D3D12_RESOURCE_FLAGS
};

enum D3D12_RESOURCE_STATES : uint32_t {
    D3D12_RESOURCE_STATE_COMMON = 0,
    D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER = 0x1,
    D3D12_RESOURCE_STATE_INDEX_BUFFER = 0x2,
    D3D12_RESOURCE_STATE_RENDER_TARGET = 0x4,
    D3D12_RESOURCE_STATE_UNORDERED_ACCESS = 0x8,
    D3D12_RESOURCE_STATE_DEPTH_WRITE = 0x10,
    D3D12_RESOURCE_STATE_DEPTH_READ = 0x20,
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE = 0x40,
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE = 0x80,
    D3D12_RESOURCE_STATE_STREAM_OUT = 0x100,
    D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT = 0x200,
    D3D12_RESOURCE_STATE_COPY_DEST = 0x400,
    D3D12_RESOURCE_STATE_COPY_SOURCE = 0x800,
    D3D12_RESOURCE_STATE_RESOLVE_DEST = 0x1000,
    D3D12_RESOURCE_STATE_RESOLVE_SOURCE = 0x2000,
    D3D12_RESOURCE_STATE_GENERIC_READ = 0x1 | 0x2 | 0x40 | 0x80 | 0x200 | 0x800,
    D3D12_RESOURCE_STATE_PRESENT = 0,
};

enum D3D12_RESOURCE_BARRIER_TYPE : uint32_t {
    D3D12_RESOURCE_BARRIER_TYPE_TRANSITION = 0,
    D3D12_RESOURCE_BARRIER_TYPE_ALIASING = 1,
    D3D12_RESOURCE_BARRIER_TYPE_UAV = 2,
};

enum D3D12_RESOURCE_BARRIER_FLAGS : uint32_t {
    D3D12_RESOURCE_BARRIER_FLAG_NONE = 0,
    D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY = 0x1,
    D3D12_RESOURCE_BARRIER_FLAG_END_ONLY = 0x2,
};

constexpr uint32_t D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES = 0xFFFFFFFFu;

struct D3D12_RESOURCE_TRANSITION_BARRIER {
    D3D12Resource* pResource;
    uint32_t Subresource;
    uint32_t StateBefore;   // D3D12_RESOURCE_STATES
    uint32_t StateAfter;
};

struct D3D12_RESOURCE_ALIASING_BARRIER {
    D3D12Resource* pResourceBefore;
    D3D12Resource* pResourceAfter;
};

struct D3D12_RESOURCE_UAV_BARRIER {
    D3D12Resource* pResource;
};

struct D3D12_RESOURCE_BARRIER {
    D3D12_RESOURCE_BARRIER_TYPE Type;
    D3D12_RESOURCE_BARRIER_FLAGS Flags;
    union {
        D3D12_RESOURCE_TRANSITION_BARRIER Transition;
        D3D12_RESOURCE_ALIASING_BARRIER Aliasing;
        D3D12_RESOURCE_UAV_BARRIER UAV;
    };

    static D3D12_RESOURCE_BARRIER MakeTransition(D3D12Resource* r, uint32_t before, uint32_t after,
                                                 uint32_t sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition = {r, sub, before, after};
        return b;
    }
};

enum D3D12_DESCRIPTOR_HEAP_TYPE : uint32_t {
    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV = 0,
    D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER = 1,
    D3D12_DESCRIPTOR_HEAP_TYPE_RTV = 2,
    D3D12_DESCRIPTOR_HEAP_TYPE_DSV = 3,
    D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES = 4,
};

enum D3D12_DESCRIPTOR_HEAP_FLAGS : uint32_t {
    D3D12_DESCRIPTOR_HEAP_FLAG_NONE = 0,
    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE = 0x1,
};

struct D3D12_DESCRIPTOR_HEAP_DESC {
    D3D12_DESCRIPTOR_HEAP_TYPE Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    uint32_t NumDescriptors = 0;
    D3D12_DESCRIPTOR_HEAP_FLAGS Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    uint32_t NodeMask = 0;
};

struct D3D12_CPU_DESCRIPTOR_HANDLE {
    size_t ptr = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE Offset(int32_t index, uint32_t increment) const {
        return {ptr + static_cast<size_t>(static_cast<int64_t>(index) * increment)};
    }
};

struct D3D12_GPU_DESCRIPTOR_HANDLE {
    uint64_t ptr = 0;
};

using D3D12_GPU_VIRTUAL_ADDRESS = uint64_t;

enum D3D12_RTV_DIMENSION : uint32_t {
    D3D12_RTV_DIMENSION_UNKNOWN = 0,
    D3D12_RTV_DIMENSION_TEXTURE2D = 4,
    D3D12_RTV_DIMENSION_TEXTURE2DARRAY = 5,
};

struct D3D12_RENDER_TARGET_VIEW_DESC {
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_UNKNOWN;
    D3D12_RTV_DIMENSION ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    uint32_t MipSlice = 0;
    uint32_t FirstArraySlice = 0;   // Texture2D: PlaneSlice
};

enum D3D12_DSV_DIMENSION : uint32_t {
    D3D12_DSV_DIMENSION_UNKNOWN = 0,
    D3D12_DSV_DIMENSION_TEXTURE2D = 3,
    D3D12_DSV_DIMENSION_TEXTURE2DARRAY = 4,
};

struct D3D12_DEPTH_STENCIL_VIEW_DESC {   // 24 bytes
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_UNKNOWN;
    D3D12_DSV_DIMENSION ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    uint32_t Flags = 0;
    uint32_t MipSlice = 0;
    uint32_t FirstArraySlice = 0;   // Texture2DArray only
    uint32_t ArraySize = 1;
};

// ---- Shader-visible views (CBV / SRV / UAV / sampler), Windows x64 layouts -------------------
struct D3D12_CONSTANT_BUFFER_VIEW_DESC {   // 16 bytes
    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation = 0;
    uint32_t SizeInBytes = 0;
    uint32_t pad = 0;
};

enum D3D12_SRV_DIMENSION : uint32_t {
    D3D12_SRV_DIMENSION_UNKNOWN = 0,
    D3D12_SRV_DIMENSION_BUFFER = 1,
    D3D12_SRV_DIMENSION_TEXTURE1D = 2,
    D3D12_SRV_DIMENSION_TEXTURE1DARRAY = 3,
    D3D12_SRV_DIMENSION_TEXTURE2D = 4,
    D3D12_SRV_DIMENSION_TEXTURE2DARRAY = 5,
    D3D12_SRV_DIMENSION_TEXTURE2DMS = 6,
    D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY = 7,
    D3D12_SRV_DIMENSION_TEXTURE3D = 8,
    D3D12_SRV_DIMENSION_TEXTURECUBE = 9,
    D3D12_SRV_DIMENSION_TEXTURECUBEARRAY = 10,
    D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE = 11,
};

constexpr uint32_t D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING = 0x1688;   // R, G, B, A
constexpr uint32_t D3D12_BUFFER_SRV_FLAG_RAW = 0x1;
constexpr uint32_t D3D12_BUFFER_UAV_FLAG_RAW = 0x1;

// The union starts at +16 (D3D12_BUFFER_SRV has a UINT64). `u` keeps it raw; the accessors name
// the fields the frontend reads. Buffer: FirstElement (u64), NumElements, StructureByteStride,
// Flags. Texture1D/3D/Cube: MostDetailedMip, MipLevels, ResourceMinLODClamp. Texture2D:
// MostDetailedMip, MipLevels, PlaneSlice, ResourceMinLODClamp. Texture2DArray: MostDetailedMip,
// MipLevels, FirstArraySlice, ArraySize, PlaneSlice, ResourceMinLODClamp.
struct D3D12_SHADER_RESOURCE_VIEW_DESC {   // 40 bytes
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_UNKNOWN;
    D3D12_SRV_DIMENSION ViewDimension = D3D12_SRV_DIMENSION_UNKNOWN;
    uint32_t Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    uint32_t pad = 0;
    uint32_t u[6]{};
    uint64_t BufferFirstElement() const { return u[0] | (static_cast<uint64_t>(u[1]) << 32); }
    uint32_t BufferNumElements() const { return u[2]; }
    uint32_t BufferStride() const { return u[3]; }
    uint32_t BufferFlags() const { return u[4]; }
    uint32_t MostDetailedMip() const { return u[0]; }
    uint32_t MipLevels() const { return u[1]; }
};

enum D3D12_UAV_DIMENSION : uint32_t {
    D3D12_UAV_DIMENSION_UNKNOWN = 0,
    D3D12_UAV_DIMENSION_BUFFER = 1,
    D3D12_UAV_DIMENSION_TEXTURE1D = 2,
    D3D12_UAV_DIMENSION_TEXTURE1DARRAY = 3,
    D3D12_UAV_DIMENSION_TEXTURE2D = 4,
    D3D12_UAV_DIMENSION_TEXTURE2DARRAY = 5,
    D3D12_UAV_DIMENSION_TEXTURE3D = 8,
};

// Union at +8. Buffer: FirstElement (u64 at u[0..1]), NumElements u[2], StructureByteStride u[3],
// CounterOffsetInBytes (u64 at u[4..5]), Flags u[6]. Texture*: MipSlice u[0], ...
struct D3D12_UNORDERED_ACCESS_VIEW_DESC {   // 40 bytes
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_UNKNOWN;
    D3D12_UAV_DIMENSION ViewDimension = D3D12_UAV_DIMENSION_UNKNOWN;
    uint32_t u[8]{};
    uint64_t BufferFirstElement() const { return u[0] | (static_cast<uint64_t>(u[1]) << 32); }
    uint32_t BufferNumElements() const { return u[2]; }
    uint32_t BufferStride() const { return u[3]; }
    uint32_t BufferFlags() const { return u[6]; }
    uint32_t MipSlice() const { return u[0]; }
};

enum D3D12_TEXTURE_ADDRESS_MODE : uint32_t {
    D3D12_TEXTURE_ADDRESS_MODE_WRAP = 1,
    D3D12_TEXTURE_ADDRESS_MODE_MIRROR = 2,
    D3D12_TEXTURE_ADDRESS_MODE_CLAMP = 3,
    D3D12_TEXTURE_ADDRESS_MODE_BORDER = 4,
    D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE = 5,
};

// D3D12_FILTER bits: mip linear 0x1, mag linear 0x4, min linear 0x10, anisotropic 0x40, reduction
// type in bits 7-8 (1 = comparison, 2 = minimum, 3 = maximum).
constexpr uint32_t D3D12_FILTER_MIN_MAG_MIP_POINT = 0x0;
constexpr uint32_t D3D12_FILTER_MIN_MAG_MIP_LINEAR = 0x15;
constexpr uint32_t D3D12_FILTER_ANISOTROPIC = 0x55;

struct D3D12_SAMPLER_DESC {   // 52 bytes
    uint32_t Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    D3D12_TEXTURE_ADDRESS_MODE AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    D3D12_TEXTURE_ADDRESS_MODE AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    D3D12_TEXTURE_ADDRESS_MODE AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    float MipLODBias = 0.0f;
    uint32_t MaxAnisotropy = 1;
    uint32_t ComparisonFunc = 0;   // D3D12_COMPARISON_FUNC (0 = none)
    float BorderColor[4]{};
    float MinLOD = 0.0f;
    float MaxLOD = 3.402823466e+38f;
};

enum D3D12_CLEAR_FLAGS : uint32_t {
    D3D12_CLEAR_FLAG_DEPTH = 0x1,
    D3D12_CLEAR_FLAG_STENCIL = 0x2,
};

struct D3D12_CLEAR_VALUE {
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_UNKNOWN;
    float Color[4]{};
    float Depth = 1.0f;
    uint8_t Stencil = 0;
};

struct D3D12_VIEWPORT {
    float TopLeftX = 0.0f;
    float TopLeftY = 0.0f;
    float Width = 0.0f;
    float Height = 0.0f;
    float MinDepth = 0.0f;
    float MaxDepth = 1.0f;
};

struct D3D12_RECT {   // RECT
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
};

struct D3D12_RANGE {
    size_t Begin = 0;
    size_t End = 0;
};

struct D3D12_VERTEX_BUFFER_VIEW {
    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation = 0;
    uint32_t SizeInBytes = 0;
    uint32_t StrideInBytes = 0;
};

struct D3D12_INDEX_BUFFER_VIEW {
    D3D12_GPU_VIRTUAL_ADDRESS BufferLocation = 0;
    uint32_t SizeInBytes = 0;
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_R16_UINT;
};

enum D3D_PRIMITIVE_TOPOLOGY : uint32_t {
    D3D_PRIMITIVE_TOPOLOGY_UNDEFINED = 0,
    D3D_PRIMITIVE_TOPOLOGY_POINTLIST = 1,
    D3D_PRIMITIVE_TOPOLOGY_LINELIST = 2,
    D3D_PRIMITIVE_TOPOLOGY_LINESTRIP = 3,
    D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST = 4,
    D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP = 5,
    D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ = 10,
    D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ = 11,
    D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ = 12,
    D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ = 13,
    D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST = 33,   // N control points: 32 + N, up to 64
    D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST = 64,
};

enum D3D12_PRIMITIVE_TOPOLOGY_TYPE : uint32_t {
    D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED = 0,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT = 1,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE = 2,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE = 3,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH = 4,
};

// ---- Pipeline state ------------------------------------------------------------------------
enum D3D12_INPUT_CLASSIFICATION : uint32_t {
    D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA = 0,
    D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA = 1,
};

constexpr uint32_t D3D12_APPEND_ALIGNED_ELEMENT = 0xFFFFFFFFu;

// Element i feeds [[attribute(i)]] in the MSL vertex shader (DXBC semantics are not translated here).
struct D3D12_INPUT_ELEMENT_DESC {
    const char* SemanticName = nullptr;
    uint32_t SemanticIndex = 0;
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_UNKNOWN;
    uint32_t InputSlot = 0;
    uint32_t AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
    D3D12_INPUT_CLASSIFICATION InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    uint32_t InstanceDataStepRate = 0;
};

struct D3D12_INPUT_LAYOUT_DESC {
    const D3D12_INPUT_ELEMENT_DESC* pInputElementDescs = nullptr;
    uint32_t NumElements = 0;
};

enum D3D12_BLEND : uint32_t {
    D3D12_BLEND_ZERO = 1,
    D3D12_BLEND_ONE = 2,
    D3D12_BLEND_SRC_COLOR = 3,
    D3D12_BLEND_INV_SRC_COLOR = 4,
    D3D12_BLEND_SRC_ALPHA = 5,
    D3D12_BLEND_INV_SRC_ALPHA = 6,
    D3D12_BLEND_DEST_ALPHA = 7,
    D3D12_BLEND_INV_DEST_ALPHA = 8,
    D3D12_BLEND_DEST_COLOR = 9,
    D3D12_BLEND_INV_DEST_COLOR = 10,
    D3D12_BLEND_SRC_ALPHA_SAT = 11,
    D3D12_BLEND_BLEND_FACTOR = 14,
    D3D12_BLEND_INV_BLEND_FACTOR = 15,
};

enum D3D12_BLEND_OP : uint32_t {
    D3D12_BLEND_OP_ADD = 1,
    D3D12_BLEND_OP_SUBTRACT = 2,
    D3D12_BLEND_OP_REV_SUBTRACT = 3,
    D3D12_BLEND_OP_MIN = 4,
    D3D12_BLEND_OP_MAX = 5,
};

constexpr uint8_t D3D12_COLOR_WRITE_ENABLE_ALL = 0xF;   // R=1 G=2 B=4 A=8

struct D3D12_RENDER_TARGET_BLEND_DESC {
    int32_t BlendEnable = 0;
    int32_t LogicOpEnable = 0;   // unsupported (Metal has no logic ops): PSO creation fails
    D3D12_BLEND SrcBlend = D3D12_BLEND_ONE;
    D3D12_BLEND DestBlend = D3D12_BLEND_ZERO;
    D3D12_BLEND_OP BlendOp = D3D12_BLEND_OP_ADD;
    D3D12_BLEND SrcBlendAlpha = D3D12_BLEND_ONE;
    D3D12_BLEND DestBlendAlpha = D3D12_BLEND_ZERO;
    D3D12_BLEND_OP BlendOpAlpha = D3D12_BLEND_OP_ADD;
    uint32_t LogicOp = 0;
    uint8_t RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
};

constexpr uint32_t kMaxRenderTargets = 8;   // gpu::GpuPipelineDesc::color[8]

struct D3D12_BLEND_DESC {
    int32_t AlphaToCoverageEnable = 0;   // unsupported: PSO creation fails
    int32_t IndependentBlendEnable = 0;
    D3D12_RENDER_TARGET_BLEND_DESC RenderTarget[kMaxRenderTargets]{};
};

enum D3D12_FILL_MODE : uint32_t {
    D3D12_FILL_MODE_WIREFRAME = 2,
    D3D12_FILL_MODE_SOLID = 3,
};

enum D3D12_CULL_MODE : uint32_t {
    D3D12_CULL_MODE_NONE = 1,
    D3D12_CULL_MODE_FRONT = 2,
    D3D12_CULL_MODE_BACK = 3,
};

struct D3D12_RASTERIZER_DESC {
    D3D12_FILL_MODE FillMode = D3D12_FILL_MODE_SOLID;
    D3D12_CULL_MODE CullMode = D3D12_CULL_MODE_BACK;
    int32_t FrontCounterClockwise = 0;
    int32_t DepthBias = 0;
    float DepthBiasClamp = 0.0f;   // non-zero unsupported by gpu::SetRasterState: PSO creation fails
    float SlopeScaledDepthBias = 0.0f;
    int32_t DepthClipEnable = 1;
    int32_t MultisampleEnable = 0;
    int32_t AntialiasedLineEnable = 0;
    uint32_t ForcedSampleCount = 0;
    uint32_t ConservativeRaster = 0;
};

enum D3D12_COMPARISON_FUNC : uint32_t {
    D3D12_COMPARISON_FUNC_NEVER = 1,
    D3D12_COMPARISON_FUNC_LESS = 2,
    D3D12_COMPARISON_FUNC_EQUAL = 3,
    D3D12_COMPARISON_FUNC_LESS_EQUAL = 4,
    D3D12_COMPARISON_FUNC_GREATER = 5,
    D3D12_COMPARISON_FUNC_NOT_EQUAL = 6,
    D3D12_COMPARISON_FUNC_GREATER_EQUAL = 7,
    D3D12_COMPARISON_FUNC_ALWAYS = 8,
};

enum D3D12_DEPTH_WRITE_MASK : uint32_t {
    D3D12_DEPTH_WRITE_MASK_ZERO = 0,
    D3D12_DEPTH_WRITE_MASK_ALL = 1,
};

enum D3D12_STENCIL_OP : uint32_t {
    D3D12_STENCIL_OP_KEEP = 1,
    D3D12_STENCIL_OP_ZERO = 2,
    D3D12_STENCIL_OP_REPLACE = 3,
    D3D12_STENCIL_OP_INCR_SAT = 4,
    D3D12_STENCIL_OP_DECR_SAT = 5,
    D3D12_STENCIL_OP_INVERT = 6,
    D3D12_STENCIL_OP_INCR = 7,
    D3D12_STENCIL_OP_DECR = 8,
};

struct D3D12_DEPTH_STENCILOP_DESC {
    D3D12_STENCIL_OP StencilFailOp = D3D12_STENCIL_OP_KEEP;
    D3D12_STENCIL_OP StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    D3D12_STENCIL_OP StencilPassOp = D3D12_STENCIL_OP_KEEP;
    D3D12_COMPARISON_FUNC StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
};

struct D3D12_DEPTH_STENCIL_DESC {
    int32_t DepthEnable = 0;
    D3D12_DEPTH_WRITE_MASK DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    D3D12_COMPARISON_FUNC DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    int32_t StencilEnable = 0;
    uint8_t StencilReadMask = 0xFF;
    uint8_t StencilWriteMask = 0xFF;
    D3D12_DEPTH_STENCILOP_DESC FrontFace{};
    D3D12_DEPTH_STENCILOP_DESC BackFace{};
};

// Shader stage as MSL source (the DXBC/DXIL -> MSL translation lives upstream of this frontend).
// hash 0 -> FNV-1a of source + entry. Compiled once and cached by gpu::GpuCompiler.
struct D3D12_MSL_SHADER {
    const char* msl = nullptr;
    const char* entry = nullptr;
    uint64_t hash = 0;
};

struct D3D12_GRAPHICS_PIPELINE_STATE_DESC {
    D3D12_MSL_SHADER VS{};
    D3D12_MSL_SHADER PS{};   // msl == nullptr: depth-only pipeline
    D3D12_BLEND_DESC BlendState{};
    uint32_t SampleMask = 0xFFFFFFFFu;
    D3D12_RASTERIZER_DESC RasterizerState{};
    D3D12_DEPTH_STENCIL_DESC DepthStencilState{};
    D3D12_INPUT_LAYOUT_DESC InputLayout{};
    D3D12_PRIMITIVE_TOPOLOGY_TYPE PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    uint32_t NumRenderTargets = 1;
    DXGI_FORMAT RTVFormats[kMaxRenderTargets]{};
    DXGI_FORMAT DSVFormat = dxgi::DXGI_FORMAT_UNKNOWN;
    DXGI_SAMPLE_DESC SampleDesc{};
};

// Root parameters (no root signature object in this slice): root parameter N binds at
// [[buffer(N)]] for the vertex and fragment stages, N < gpu::kVertexBufferBase (16).
constexpr uint32_t kMaxRootParameters = 16;
constexpr uint32_t kMaxRoot32BitConstants = 64;   // per root parameter (256 B)

} // namespace macky::d3d12
