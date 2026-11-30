#pragma once

// DirectDraw structures and constants with the 32-bit guest layout (ddraw.h, DirectX 7 SDK).
// Every struct is read from or written to guest memory as-is, so guest pointers are stored as
// uint32_t and each size is pinned with a static_assert. Values come from ddraw.h / winerror.h.

#include <cstdint>

namespace macky {

using HRESULT = int32_t;
using DWORD = uint32_t;
using LONG = int32_t;

// --- Result codes -------------------------------------------------------------------------
// MAKE_DDHRESULT(code) = 0x88760000 | code (FACILITY_DD = 0x876, severity error).
constexpr HRESULT MakeDdHresult(uint32_t code) { return static_cast<HRESULT>(0x88760000u | code); }

constexpr HRESULT DD_OK = 0;
constexpr HRESULT DDERR_GENERIC = static_cast<HRESULT>(0x80004005u);       // E_FAIL
constexpr HRESULT DDERR_UNSUPPORTED = static_cast<HRESULT>(0x80004001u);   // E_NOTIMPL
constexpr HRESULT DDERR_INVALIDPARAMS = static_cast<HRESULT>(0x80070057u); // E_INVALIDARG
constexpr HRESULT DDERR_OUTOFMEMORY = static_cast<HRESULT>(0x8007000Eu);   // E_OUTOFMEMORY
constexpr HRESULT DDERR_INVALIDOBJECT = MakeDdHresult(130);
constexpr HRESULT DDERR_INVALIDRECT = MakeDdHresult(150);
constexpr HRESULT DDERR_NOCOLORKEY = MakeDdHresult(215);
constexpr HRESULT DDERR_SURFACEBUSY = MakeDdHresult(430);
constexpr HRESULT DDERR_SURFACELOST = MakeDdHresult(450);
constexpr HRESULT DDERR_WASSTILLDRAWING = MakeDdHresult(540);
constexpr HRESULT DDERR_NOTLOCKED = MakeDdHresult(584);

// --- DDSURFACEDESC(2).dwFlags --------------------------------------------------------------
constexpr DWORD DDSD_CAPS = 0x00000001u;
constexpr DWORD DDSD_HEIGHT = 0x00000002u;
constexpr DWORD DDSD_WIDTH = 0x00000004u;
constexpr DWORD DDSD_PITCH = 0x00000008u;
constexpr DWORD DDSD_BACKBUFFERCOUNT = 0x00000020u;
constexpr DWORD DDSD_ZBUFFERBITDEPTH = 0x00000040u;
constexpr DWORD DDSD_ALPHABITDEPTH = 0x00000080u;
constexpr DWORD DDSD_LPSURFACE = 0x00000800u;
constexpr DWORD DDSD_PIXELFORMAT = 0x00001000u;
constexpr DWORD DDSD_CKDESTOVERLAY = 0x00002000u;
constexpr DWORD DDSD_CKDESTBLT = 0x00004000u;
constexpr DWORD DDSD_CKSRCOVERLAY = 0x00008000u;
constexpr DWORD DDSD_CKSRCBLT = 0x00010000u;
constexpr DWORD DDSD_MIPMAPCOUNT = 0x00020000u;
constexpr DWORD DDSD_REFRESHRATE = 0x00040000u;
constexpr DWORD DDSD_LINEARSIZE = 0x00080000u;
constexpr DWORD DDSD_TEXTURESTAGE = 0x00100000u;
constexpr DWORD DDSD_FVF = 0x00200000u;
constexpr DWORD DDSD_SRCVBHANDLE = 0x00400000u;
constexpr DWORD DDSD_DEPTH = 0x00800000u;
constexpr DWORD DDSD_ALL = 0x00FFF9EEu;

// --- DDPIXELFORMAT.dwFlags -----------------------------------------------------------------
constexpr DWORD DDPF_ALPHAPIXELS = 0x00000001u;
constexpr DWORD DDPF_ALPHA = 0x00000002u;
constexpr DWORD DDPF_FOURCC = 0x00000004u;
constexpr DWORD DDPF_PALETTEINDEXED4 = 0x00000008u;
constexpr DWORD DDPF_PALETTEINDEXEDTO8 = 0x00000010u;
constexpr DWORD DDPF_PALETTEINDEXED8 = 0x00000020u;
constexpr DWORD DDPF_RGB = 0x00000040u;
constexpr DWORD DDPF_COMPRESSED = 0x00000080u;
constexpr DWORD DDPF_RGBTOYUV = 0x00000100u;
constexpr DWORD DDPF_YUV = 0x00000200u;
constexpr DWORD DDPF_ZBUFFER = 0x00000400u;
constexpr DWORD DDPF_PALETTEINDEXED1 = 0x00000800u;
constexpr DWORD DDPF_PALETTEINDEXED2 = 0x00001000u;
constexpr DWORD DDPF_ZPIXELS = 0x00002000u;
constexpr DWORD DDPF_STENCILBUFFER = 0x00004000u;
constexpr DWORD DDPF_ALPHAPREMULT = 0x00008000u;
constexpr DWORD DDPF_LUMINANCE = 0x00020000u;
constexpr DWORD DDPF_BUMPLUMINANCE = 0x00040000u;
constexpr DWORD DDPF_BUMPDUDV = 0x00080000u;

// --- DDSCAPS.dwCaps ------------------------------------------------------------------------
constexpr DWORD DDSCAPS_ALPHA = 0x00000002u;
constexpr DWORD DDSCAPS_BACKBUFFER = 0x00000004u;
constexpr DWORD DDSCAPS_COMPLEX = 0x00000008u;
constexpr DWORD DDSCAPS_FLIP = 0x00000010u;
constexpr DWORD DDSCAPS_FRONTBUFFER = 0x00000020u;
constexpr DWORD DDSCAPS_OFFSCREENPLAIN = 0x00000040u;
constexpr DWORD DDSCAPS_OVERLAY = 0x00000080u;
constexpr DWORD DDSCAPS_PALETTE = 0x00000100u;
constexpr DWORD DDSCAPS_PRIMARYSURFACE = 0x00000200u;
constexpr DWORD DDSCAPS_SYSTEMMEMORY = 0x00000800u;
constexpr DWORD DDSCAPS_TEXTURE = 0x00001000u;
constexpr DWORD DDSCAPS_3DDEVICE = 0x00002000u;
constexpr DWORD DDSCAPS_VIDEOMEMORY = 0x00004000u;
constexpr DWORD DDSCAPS_VISIBLE = 0x00008000u;
constexpr DWORD DDSCAPS_WRITEONLY = 0x00010000u;
constexpr DWORD DDSCAPS_ZBUFFER = 0x00020000u;
constexpr DWORD DDSCAPS_OWNDC = 0x00040000u;
constexpr DWORD DDSCAPS_LIVEVIDEO = 0x00080000u;
constexpr DWORD DDSCAPS_HWCODEC = 0x00100000u;
constexpr DWORD DDSCAPS_MODEX = 0x00200000u;
constexpr DWORD DDSCAPS_MIPMAP = 0x00400000u;
constexpr DWORD DDSCAPS_ALLOCONLOAD = 0x04000000u;
constexpr DWORD DDSCAPS_VIDEOPORT = 0x08000000u;
constexpr DWORD DDSCAPS_LOCALVIDMEM = 0x10000000u;
constexpr DWORD DDSCAPS_NONLOCALVIDMEM = 0x20000000u;
constexpr DWORD DDSCAPS_STANDARDVGAMODE = 0x40000000u;
constexpr DWORD DDSCAPS_OPTIMIZED = 0x80000000u;

// --- DDSCAPS2.dwCaps2 ----------------------------------------------------------------------
constexpr DWORD DDSCAPS2_HARDWAREDEINTERLACE = 0x00000002u;
constexpr DWORD DDSCAPS2_HINTDYNAMIC = 0x00000004u;
constexpr DWORD DDSCAPS2_HINTSTATIC = 0x00000008u;
constexpr DWORD DDSCAPS2_TEXTUREMANAGE = 0x00000010u;
constexpr DWORD DDSCAPS2_OPAQUE = 0x00000080u;
constexpr DWORD DDSCAPS2_CUBEMAP = 0x00000200u;

// --- Blt() dwFlags -------------------------------------------------------------------------
constexpr DWORD DDBLT_ALPHADEST = 0x00000001u;
constexpr DWORD DDBLT_ALPHADESTCONSTOVERRIDE = 0x00000002u;
constexpr DWORD DDBLT_ALPHADESTNEG = 0x00000004u;
constexpr DWORD DDBLT_ALPHADESTSURFACEOVERRIDE = 0x00000008u;
constexpr DWORD DDBLT_ALPHAEDGEBLEND = 0x00000010u;
constexpr DWORD DDBLT_ALPHASRC = 0x00000020u;
constexpr DWORD DDBLT_ALPHASRCCONSTOVERRIDE = 0x00000040u;
constexpr DWORD DDBLT_ALPHASRCNEG = 0x00000080u;
constexpr DWORD DDBLT_ALPHASRCSURFACEOVERRIDE = 0x00000100u;
constexpr DWORD DDBLT_ASYNC = 0x00000200u;
constexpr DWORD DDBLT_COLORFILL = 0x00000400u;
constexpr DWORD DDBLT_DDFX = 0x00000800u;
constexpr DWORD DDBLT_DDROPS = 0x00001000u;
constexpr DWORD DDBLT_KEYDEST = 0x00002000u;
constexpr DWORD DDBLT_KEYDESTOVERRIDE = 0x00004000u;
constexpr DWORD DDBLT_KEYSRC = 0x00008000u;
constexpr DWORD DDBLT_KEYSRCOVERRIDE = 0x00010000u;
constexpr DWORD DDBLT_ROP = 0x00020000u;
constexpr DWORD DDBLT_ROTATIONANGLE = 0x00040000u;
constexpr DWORD DDBLT_ZBUFFER = 0x00080000u;
constexpr DWORD DDBLT_WAIT = 0x01000000u;
constexpr DWORD DDBLT_DEPTHFILL = 0x02000000u;
constexpr DWORD DDBLT_DONOTWAIT = 0x08000000u;

// --- BltFast() dwTrans ---------------------------------------------------------------------
constexpr DWORD DDBLTFAST_NOCOLORKEY = 0x00000000u;
constexpr DWORD DDBLTFAST_SRCCOLORKEY = 0x00000001u;
constexpr DWORD DDBLTFAST_DESTCOLORKEY = 0x00000002u;
constexpr DWORD DDBLTFAST_WAIT = 0x00000010u;
constexpr DWORD DDBLTFAST_DONOTWAIT = 0x00000020u;

// --- DDBLTFX.dwDDFX ------------------------------------------------------------------------
constexpr DWORD DDBLTFX_ARITHSTRETCHY = 0x00000001u;
constexpr DWORD DDBLTFX_MIRRORLEFTRIGHT = 0x00000002u;
constexpr DWORD DDBLTFX_MIRRORUPDOWN = 0x00000004u;
constexpr DWORD DDBLTFX_NOTEARING = 0x00000008u;
constexpr DWORD DDBLTFX_ROTATE180 = 0x00000010u;
constexpr DWORD DDBLTFX_ROTATE270 = 0x00000020u;
constexpr DWORD DDBLTFX_ROTATE90 = 0x00000040u;
constexpr DWORD DDBLTFX_ZBUFFERRANGE = 0x00000080u;
constexpr DWORD DDBLTFX_ZBUFFERBASEDEST = 0x00000100u;

// --- Lock() dwFlags ------------------------------------------------------------------------
constexpr DWORD DDLOCK_SURFACEMEMORYPTR = 0x00000000u;
constexpr DWORD DDLOCK_WAIT = 0x00000001u;
constexpr DWORD DDLOCK_EVENT = 0x00000002u;
constexpr DWORD DDLOCK_READONLY = 0x00000010u;
constexpr DWORD DDLOCK_WRITEONLY = 0x00000020u;
constexpr DWORD DDLOCK_NOSYSLOCK = 0x00000800u;
constexpr DWORD DDLOCK_NOOVERWRITE = 0x00001000u;
constexpr DWORD DDLOCK_DISCARDCONTENTS = 0x00002000u;
constexpr DWORD DDLOCK_DONOTWAIT = 0x00004000u;

// --- SetColorKey()/GetColorKey() dwFlags ---------------------------------------------------
constexpr DWORD DDCKEY_COLORSPACE = 0x00000001u;
constexpr DWORD DDCKEY_DESTBLT = 0x00000002u;
constexpr DWORD DDCKEY_DESTOVERLAY = 0x00000004u;
constexpr DWORD DDCKEY_SRCBLT = 0x00000008u;
constexpr DWORD DDCKEY_SRCOVERLAY = 0x00000010u;

// --- Structures (guest layout) -------------------------------------------------------------
#pragma pack(push, 4)

struct DDCOLORKEY {
    DWORD dwColorSpaceLowValue;
    DWORD dwColorSpaceHighValue;
};
static_assert(sizeof(DDCOLORKEY) == 8, "DDCOLORKEY must match the guest layout");

struct DDPIXELFORMAT {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwFourCC;
    union { DWORD dwRGBBitCount; DWORD dwYUVBitCount; DWORD dwZBufferBitDepth; DWORD dwAlphaBitDepth; DWORD dwLuminanceBitCount; DWORD dwBumpBitCount; };
    union { DWORD dwRBitMask; DWORD dwYBitMask; DWORD dwStencilBitDepth; DWORD dwLuminanceBitMask; DWORD dwBumpDuBitMask; };
    union { DWORD dwGBitMask; DWORD dwUBitMask; DWORD dwZBitMask; DWORD dwBumpDvBitMask; };
    union { DWORD dwBBitMask; DWORD dwVBitMask; DWORD dwStencilBitMask; DWORD dwBumpLuminanceBitMask; };
    union { DWORD dwRGBAlphaBitMask; DWORD dwYUVAlphaBitMask; DWORD dwLuminanceAlphaBitMask; DWORD dwRGBZBitMask; DWORD dwYUVZBitMask; };
};
static_assert(sizeof(DDPIXELFORMAT) == 32, "DDPIXELFORMAT must match the guest layout");

struct DDSCAPS {
    DWORD dwCaps;
};
static_assert(sizeof(DDSCAPS) == 4, "DDSCAPS must match the guest layout");

struct DDSCAPS2 {
    DWORD dwCaps;
    DWORD dwCaps2;
    DWORD dwCaps3;
    union { DWORD dwCaps4; DWORD dwVolumeDepth; };
};
static_assert(sizeof(DDSCAPS2) == 16, "DDSCAPS2 must match the guest layout");

struct DDSURFACEDESC {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwHeight;
    DWORD dwWidth;
    union { LONG lPitch; DWORD dwLinearSize; };
    DWORD dwBackBufferCount;
    union { DWORD dwMipMapCount; DWORD dwZBufferBitDepth; DWORD dwRefreshRate; };
    DWORD dwAlphaBitDepth;
    DWORD dwReserved;
    uint32_t lpSurface; // guest pointer
    DDCOLORKEY ddckCKDestOverlay;
    DDCOLORKEY ddckCKDestBlt;
    DDCOLORKEY ddckCKSrcOverlay;
    DDCOLORKEY ddckCKSrcBlt;
    DDPIXELFORMAT ddpfPixelFormat;
    DDSCAPS ddsCaps;
};
static_assert(sizeof(DDSURFACEDESC) == 108, "DDSURFACEDESC must match the guest layout");

struct DDSURFACEDESC2 {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwHeight;
    DWORD dwWidth;
    union { LONG lPitch; DWORD dwLinearSize; };
    union { DWORD dwBackBufferCount; DWORD dwDepth; };
    union { DWORD dwMipMapCount; DWORD dwRefreshRate; DWORD dwSrcVBHandle; };
    DWORD dwAlphaBitDepth;
    DWORD dwReserved;
    uint32_t lpSurface; // guest pointer
    union { DDCOLORKEY ddckCKDestOverlay; DWORD dwEmptyFaceColor; };
    DDCOLORKEY ddckCKDestBlt;
    DDCOLORKEY ddckCKSrcOverlay;
    DDCOLORKEY ddckCKSrcBlt;
    union { DDPIXELFORMAT ddpfPixelFormat; DWORD dwFVF; };
    DDSCAPS2 ddsCaps;
    DWORD dwTextureStage;
};
static_assert(sizeof(DDSURFACEDESC2) == 124, "DDSURFACEDESC2 must match the guest layout");

struct DDBLTFX {
    DWORD dwSize;
    DWORD dwDDFX;
    DWORD dwROP;
    DWORD dwDDROP;
    DWORD dwRotationAngle;
    DWORD dwZBufferOpCode;
    DWORD dwZBufferLow;
    DWORD dwZBufferHigh;
    DWORD dwZBufferBaseDest;
    DWORD dwZDestConstBitDepth;
    union { DWORD dwZDestConst; uint32_t lpDDSZBufferDest; };
    DWORD dwZSrcConstBitDepth;
    union { DWORD dwZSrcConst; uint32_t lpDDSZBufferSrc; };
    DWORD dwAlphaEdgeBlendBitDepth;
    DWORD dwAlphaEdgeBlend;
    DWORD dwReserved;
    DWORD dwAlphaDestConstBitDepth;
    union { DWORD dwAlphaDestConst; uint32_t lpDDSAlphaDest; };
    DWORD dwAlphaSrcConstBitDepth;
    union { DWORD dwAlphaSrcConst; uint32_t lpDDSAlphaSrc; };
    union { DWORD dwFillColor; DWORD dwFillDepth; DWORD dwFillPixel; uint32_t lpDDSPattern; };
    DDCOLORKEY ddckDestColorkey;
    DDCOLORKEY ddckSrcColorkey;
};
static_assert(sizeof(DDBLTFX) == 100, "DDBLTFX must match the guest layout");

struct PALETTEENTRY {
    uint8_t peRed;
    uint8_t peGreen;
    uint8_t peBlue;
    uint8_t peFlags;
};
static_assert(sizeof(PALETTEENTRY) == 4, "PALETTEENTRY must match the guest layout");

struct DDRECT {
    LONG left;
    LONG top;
    LONG right;
    LONG bottom;
};
static_assert(sizeof(DDRECT) == 16, "RECT must match the guest layout");

struct RGNDATAHEADER {
    DWORD dwSize;
    DWORD iType; // RDH_RECTANGLES = 1
    DWORD nCount;
    DWORD nRgnSize;
    DDRECT rcBound;
};
static_assert(sizeof(RGNDATAHEADER) == 32, "RGNDATAHEADER must match the guest layout");

constexpr DWORD RDH_RECTANGLES = 1;

#pragma pack(pop)

} // namespace macky
