#pragma once

#include <cstdint>

namespace macky {

using HRESULT = int32_t;
using DWORD = uint32_t;
using UINT = uint32_t;
using BOOL = int32_t;
using FLOAT = float;
using D3DCOLOR = uint32_t;

constexpr HRESULT D3D_OK = 0;
constexpr HRESULT E_FAIL = static_cast<HRESULT>(0x80004005u);
constexpr HRESULT D3DERR_INVALIDCALL = static_cast<HRESULT>(0x8876086Cu);

constexpr UINT D3D_SDK_VERSION = 32;
constexpr UINT D3DADAPTER_DEFAULT = 0;

enum class D3DDEVTYPE : uint32_t {
    HAL = 1,
    REF = 2,
    SW = 3,
};

enum class D3DPRIMITIVETYPE : uint32_t {
    POINTLIST = 1,
    LINELIST = 2,
    LINESTRIP = 3,
    TRIANGLELIST = 4,
    TRIANGLESTRIP = 5,
    TRIANGLEFAN = 6,
};

constexpr DWORD D3DCLEAR_TARGET = 0x00000001u;
constexpr DWORD D3DCLEAR_ZBUFFER = 0x00000002u;
constexpr DWORD D3DCLEAR_STENCIL = 0x00000004u;

constexpr DWORD D3DFVF_XYZ = 0x002u;
constexpr DWORD D3DFVF_XYZRHW = 0x004u;
constexpr DWORD D3DFVF_DIFFUSE = 0x040u;
constexpr DWORD D3DFVF_TEX1 = 0x100u;

constexpr DWORD D3DFMT_A8R8G8B8 = 21u;
constexpr DWORD D3DFMT_X8R8G8B8 = 22u;

struct D3DLOCKED_RECT {
    int32_t Pitch;
    void* pBits;
};

struct D3DADAPTER_IDENTIFIER9 {
    char Driver[512];
    char Description[512];
    char DeviceName[32];
    uint64_t DriverVersion;
    DWORD VendorId;
    DWORD DeviceId;
    DWORD SubSysId;
    DWORD Revision;
    uint8_t DeviceIdentifier[16];
    DWORD WHQLLevel;
};

struct D3DPRESENT_PARAMETERS {
    UINT BackBufferWidth;
    UINT BackBufferHeight;
    DWORD BackBufferFormat;
    UINT BackBufferCount;
    DWORD MultiSampleType;
    DWORD MultiSampleQuality;
    DWORD SwapEffect;
    void* hDeviceWindow; // SDL_Window* on macOS
    BOOL Windowed;
    BOOL EnableAutoDepthStencil;
    DWORD AutoDepthStencilFormat;
    DWORD Flags;
    UINT FullScreen_RefreshRateInHz;
    UINT PresentationInterval;
};

struct D3DCAPS9 {
    D3DDEVTYPE DeviceType;
    UINT AdapterOrdinal;
    DWORD Caps;
    DWORD Caps2;
    DWORD Caps3;
    DWORD PresentationIntervals;
    DWORD DevCaps;
    DWORD MaxTextureWidth;
    DWORD MaxTextureHeight;
    DWORD MaxVertexBlendMatrices;
    DWORD VertexShaderVersion;
    DWORD MaxVertexShaderConst;
    DWORD PixelShaderVersion;
    FLOAT MaxPixelShaderValue;
};

struct D3DVIEWPORT9 {
    DWORD X;
    DWORD Y;
    DWORD Width;
    DWORD Height;
    FLOAT MinZ;
    FLOAT MaxZ;
};

constexpr D3DCOLOR D3DCOLOR_ARGB(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

constexpr D3DCOLOR D3DCOLOR_XRGB(uint8_t r, uint8_t g, uint8_t b) {
    return D3DCOLOR_ARGB(0xFF, r, g, b);
}

} // namespace macky
