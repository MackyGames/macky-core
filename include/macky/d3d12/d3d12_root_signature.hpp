#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace macky::d3d12 {

// Root signatures as data, independent of any guest or host ABI (pure C++17).
//
// D3D12 hands root signatures around as a DXBC container holding one "RTS0" part: the
// output of D3D12SerializeRootSignature / D3D12SerializeVersionedRootSignature and the
// input of ID3D12Device::CreateRootSignature (which also accepts a compiled shader whose
// container carries an RTS0 part). This module parses and writes that format so the guest
// bridge can keep the layout a game builds in code (AoMRT is bindless and no shader embeds
// RTS0) and hand it to the DXIL -> Metal translator.
//
// RTS0 layout (offsets relative to the start of the part), as written by the D3D12 runtime and
// read by vkd3d-shader (shader_parse_root_signature) and DXC:
//   header  u32 Version (1 = 1.0, 2 = 1.1), NumParameters, ParametersOffset,
//           NumStaticSamplers, StaticSamplersOffset, Flags
//   param   u32 ParameterType, ShaderVisibility, PayloadOffset           (12 bytes each)
//   payload table: u32 NumDescriptorRanges, DescriptorRangesOffset
//                  range 1.0: Type, NumDescriptors, BaseShaderRegister, RegisterSpace, Offset (20 B)
//                  range 1.1: Type, NumDescriptors, BaseShaderRegister, RegisterSpace, Flags, Offset (24 B)
//           constants: ShaderRegister, RegisterSpace, Num32BitValues
//           descriptor 1.0: ShaderRegister, RegisterSpace; 1.1: + Flags
//   sampler D3D12_STATIC_SAMPLER_DESC, 13 x u32 (52 bytes)

// D3D_ROOT_SIGNATURE_VERSION
constexpr uint32_t kRootSignatureVersion1_0 = 1;
constexpr uint32_t kRootSignatureVersion1_1 = 2;

// D3D12_ROOT_PARAMETER_TYPE
enum RootParameterType : uint32_t {
    kRootParamDescriptorTable = 0,
    kRootParam32BitConstants = 1,
    kRootParamCbv = 2,
    kRootParamSrv = 3,
    kRootParamUav = 4,
};

// D3D12_DESCRIPTOR_RANGE_TYPE
enum DescriptorRangeType : uint32_t {
    kRangeSrv = 0,
    kRangeUav = 1,
    kRangeCbv = 2,
    kRangeSampler = 3,
};

constexpr uint32_t kDescriptorRangeOffsetAppend = 0xFFFFFFFFu;   // D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
constexpr uint32_t kShaderVisibilityMax = 7;                      // D3D12_SHADER_VISIBILITY_MESH

struct RootDescriptorRange {
    uint32_t type = kRangeSrv;
    uint32_t num_descriptors = 1;   // 0xFFFFFFFF = unbounded
    uint32_t base_register = 0;
    uint32_t space = 0;
    uint32_t flags = 0;             // 1.1 only (D3D12_DESCRIPTOR_RANGE_FLAGS)
    uint32_t offset = kDescriptorRangeOffsetAppend;
};

struct RootParameter {
    uint32_t type = kRootParamDescriptorTable;
    uint32_t visibility = 0;        // D3D12_SHADER_VISIBILITY
    std::vector<RootDescriptorRange> ranges;   // descriptor table
    uint32_t shader_register = 0;   // constants / root descriptors
    uint32_t space = 0;
    uint32_t num_32bit_values = 0;  // constants
    uint32_t flags = 0;             // root descriptors, 1.1 only (D3D12_ROOT_DESCRIPTOR_FLAGS)
};

struct StaticSampler {
    uint32_t filter = 0;
    uint32_t address_u = 1, address_v = 1, address_w = 1;
    float mip_lod_bias = 0.0f;
    uint32_t max_anisotropy = 0;
    uint32_t comparison_func = 0;
    uint32_t border_color = 0;
    float min_lod = 0.0f;
    float max_lod = 0.0f;
    uint32_t shader_register = 0;
    uint32_t space = 0;
    uint32_t visibility = 0;
};

struct RootSignatureDesc {
    uint32_t version = kRootSignatureVersion1_0;
    std::vector<RootParameter> params;
    std::vector<StaticSampler> samplers;
    uint32_t flags = 0;   // D3D12_ROOT_SIGNATURE_FLAGS
};

// Structural checks the D3D12 runtime makes before serializing (E_INVALIDARG + error blob on
// Windows): enum ranges, 1.1-only flags in a 1.0 description, sampler ranges mixed with
// CBV/SRV/UAV ranges in one table. Register overlap checks are not done (open).
bool ValidateRootSignature(const RootSignatureDesc& desc, std::string& error);

// DXBC container with one RTS0 part, checksum filled in. false (error set) if Validate fails.
bool SerializeRootSignature(const RootSignatureDesc& desc, std::vector<uint8_t>& out, std::string& error);

// Accepts a DXBC container holding an RTS0 part (serialized root signature or compiled shader)
// or a bare RTS0 part. false (error set) on malformed data or a container without RTS0.
bool ParseRootSignature(const uint8_t* data, size_t size, RootSignatureDesc& out, std::string& error);

// ---- Top-level argument buffer (Metal Shader Converter explicit layout) ---------------------
// Shaders converted with a root signature read one buffer, the top-level argument buffer bound
// at buffer(2) (kIRArgumentBufferBindPoint), holding the root arguments in root parameter order
// (manual 4.0 p. 4, 27): 32-bit constants as N x 4 bytes (4-byte aligned), root CBV/SRV/UAV as an
// 8-byte GPU address, descriptor tables as the 8-byte GPU address of their first
// IRDescriptorTableEntry (8-byte aligned). When the root signature has static samplers, one more
// 8-byte GPU address follows the last parameter: a table of sampler entries, one per static sampler
// in description order, that the engine must fill (the converter does not embed them; with a null
// pointer samples come back as nearest + clamp to edge, without an error). The offsets are the ones IRRootSignatureGetResourceLocations reports
// (checked by test_d3d12_msc for MSC 4.0.3).
struct RootArgumentLayout {
    struct Param {
        uint32_t type = kRootParamDescriptorTable;   // RootParameterType
        uint32_t offset = 0;                         // bytes from the start of the buffer
        uint32_t size = 0;                           // bytes
    };
    static constexpr uint32_t kNoStaticSamplers = 0xFFFFFFFFu;
    std::vector<Param> params;
    uint32_t static_samplers = kNoStaticSamplers;   // offset of the static sampler table's address
    uint32_t size = 0;   // whole buffer, rounded up to 8 bytes
    bool operator==(const RootArgumentLayout& o) const;
    bool operator!=(const RootArgumentLayout& o) const { return !(*this == o); }
};
RootArgumentLayout ComputeRootArgumentLayout(const RootSignatureDesc& desc);

// ---- DXBC container helpers ----------------------------------------------------------------
constexpr uint32_t FourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) | (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

// The DXBC checksum: MD5 over bytes [20, size) with the container's own final block (bit count
// at the start of the last block, (bits >> 2) | 1 at its end). Same algorithm as the D3D
// compilers and the DXIL validator write into bytes [4, 20).
void ComputeDxbcChecksum(const uint8_t* data, size_t size, uint32_t out[4]);
// True when data is a well-formed DXBC container (sizes consistent) whose checksum matches.
bool DxbcChecksumValid(const uint8_t* data, size_t size);
// Finds the first part with `fourcc`. false if the container is malformed or has no such part.
bool FindDxbcPart(const uint8_t* data, size_t size, uint32_t fourcc, const uint8_t** part, size_t* part_size);

} // namespace macky::d3d12
