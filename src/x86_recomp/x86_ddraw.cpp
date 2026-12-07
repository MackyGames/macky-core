// ddraw.dll for guest code: guest COM objects built with x86_com.
//
// Every COM method is __stdcall: the handler pops `this` plus the declared arguments. The counts
// below include `this` and follow the ddraw.h vtable order (DirectX 7 SDK) exactly; a wrong count
// unbalances the guest stack. Watch SetDisplayMode: 3 arguments in IDirectDraw, 5 from
// IDirectDraw2 on. Versions only append slots, so one builder fills every version's table.

#include "x86_ddraw.hpp"

#include "x86_com.hpp"

#include "macky/ddraw_blit.hpp"
#include "macky/ddraw_types.hpp"
#include "macky/win32_registry.hpp"
#include "macky/win32_system.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {

namespace {

using com::Guid;
using com::Handler;
using com::Method;
using com::Ret;

// ---- ddraw.h values not in ddraw_types.hpp (checked against Wine include/ddraw.h) ----
constexpr HRESULT DDERR_ALREADYINITIALIZED = MakeDdHresult(5);
constexpr HRESULT DDERR_INVALIDCAPS = MakeDdHresult(100);
constexpr HRESULT DDERR_INVALIDMODE = MakeDdHresult(120);
constexpr HRESULT DDERR_INVALIDPIXELFORMAT = MakeDdHresult(145);
constexpr HRESULT DDERR_NOCLIPLIST = MakeDdHresult(205);
constexpr HRESULT DDERR_NOTFOUND = MakeDdHresult(255);
constexpr HRESULT DDERR_REGIONTOOSMALL = MakeDdHresult(566);
constexpr HRESULT DDERR_SURFACENOTATTACHED = MakeDdHresult(460);
constexpr HRESULT DDERR_VERTICALBLANKINPROGRESS = MakeDdHresult(537);
constexpr HRESULT DDERR_PRIMARYSURFACEALREADYEXISTS = MakeDdHresult(564);
constexpr HRESULT DDERR_NOCLIPPERATTACHED = MakeDdHresult(568);
constexpr HRESULT DDERR_NOPALETTEATTACHED = MakeDdHresult(572);
constexpr HRESULT DDERR_NOTAOVERLAYSURFACE = MakeDdHresult(580);
constexpr HRESULT DDERR_NOTFLIPPABLE = MakeDdHresult(582);
constexpr HRESULT DDERR_MOREDATA = MakeDdHresult(690);

constexpr DWORD DDCAPS_BLT = 0x00000040u;
constexpr DWORD DDCAPS_BLTSTRETCH = 0x00000200u;
constexpr DWORD DDCAPS_PALETTE = 0x00008000u;
constexpr DWORD DDCAPS_COLORKEY = 0x00400000u;
constexpr DWORD DDCAPS_BLTCOLORFILL = 0x04000000u;
constexpr DWORD DDCKEYCAPS_DESTBLT = 0x00000001u;
constexpr DWORD DDCKEYCAPS_SRCBLT = 0x00000200u;
constexpr DWORD DDFXCAPS_BLTMIRRORLEFTRIGHT = 0x00000040u;
constexpr DWORD DDFXCAPS_BLTMIRRORUPDOWN = 0x00000080u;

constexpr DWORD DDPCAPS_4BIT = 0x00000001u;
constexpr DWORD DDPCAPS_8BITENTRIES = 0x00000002u;
constexpr DWORD DDPCAPS_8BIT = 0x00000004u;
constexpr DWORD DDPCAPS_1BIT = 0x00000100u;
constexpr DWORD DDPCAPS_2BIT = 0x00000200u;

constexpr DWORD DDSCL_FULLSCREEN = 0x00000001u;
constexpr DWORD DDSCL_EXCLUSIVE = 0x00000010u;
constexpr DWORD DDFLIP_NOVSYNC = 0x00000008u;
constexpr DWORD DDWAITVB_BLOCKBEGIN = 0x00000001u;
constexpr DWORD DDWAITVB_BLOCKBEGINEVENT = 0x00000002u;
constexpr DWORD DDWAITVB_BLOCKEND = 0x00000004u;
constexpr DWORD DDEDM_REFRESHRATES = 0x00000001u;
constexpr DWORD DDROP_SRCCOPY = 0x00CC0020u;
constexpr DWORD DDROP_BLACKNESS = 0x00000042u;
constexpr DWORD DDROP_WHITENESS = 0x00FF0062u;

constexpr uint32_t H(HRESULT h) { return static_cast<uint32_t>(h); }

// ---- Interfaces -----------------------------------------------------------------------------
enum DdVer : uint32_t { kDD1, kDD2, kDD4, kDD7, kDdVerCount };
constexpr size_t kDdSlots[kDdVerCount] = {23, 24, 28, 30};
constexpr const char* kDdNames[kDdVerCount] = {"IDirectDraw", "IDirectDraw2", "IDirectDraw4", "IDirectDraw7"};

enum SurfVer : uint32_t { kS1, kS2, kS3, kS4, kS7, kSurfVerCount };
constexpr size_t kSurfSlots[kSurfVerCount] = {36, 39, 40, 45, 49};
constexpr const char* kSurfNames[kSurfVerCount] = {"IDirectDrawSurface", "IDirectDrawSurface2", "IDirectDrawSurface3",
                                                   "IDirectDrawSurface4", "IDirectDrawSurface7"};

constexpr Guid kIID_IUnknown{0x00000000u, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr Guid kIID_DD[kDdVerCount] = {
    {0x6C14DB80u, 0xA733, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}},
    {0xB3A6F3E0u, 0x2B43, 0x11CF, {0xA2, 0xDE, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56}},
    {0x9C59509Au, 0x39BD, 0x11D1, {0x8C, 0x4A, 0x00, 0xC0, 0x4F, 0xD9, 0x30, 0xC5}},
    {0x15E65EC0u, 0x3B9C, 0x11D2, {0xB9, 0x2F, 0x00, 0x60, 0x97, 0x97, 0xEA, 0x5B}},
};
constexpr Guid kIID_Surf[kSurfVerCount] = {
    {0x6C14DB81u, 0xA733, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}},
    {0x57805885u, 0x6EEC, 0x11CF, {0x94, 0x41, 0xA8, 0x23, 0x03, 0xC1, 0x0E, 0x27}},
    {0xDA044E00u, 0x69B2, 0x11D0, {0xA1, 0xD5, 0x00, 0xAA, 0x00, 0xB8, 0xDF, 0xBB}},
    {0x0B2B8630u, 0xAD35, 0x11D0, {0x8E, 0xA6, 0x00, 0x60, 0x97, 0x97, 0xEA, 0x5B}},
    {0x06675A80u, 0x3B9B, 0x11D2, {0xB9, 0x2F, 0x00, 0x60, 0x97, 0x97, 0xEA, 0x5B}},
};
constexpr Guid kIID_Palette{0x6C14DB84u, 0xA733, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
constexpr Guid kIID_Clipper{0x6C14DB85u, 0xA733, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};

uint32_t DescSizeForSurf(uint32_t v) { return v >= kS4 ? 124u : 108u; }
uint32_t DescSizeForDd(uint32_t v) { return v >= kDD4 ? 124u : 108u; }
SurfVer SurfVerForDd(uint32_t v) { return v == kDD7 ? kS7 : (v == kDD4 ? kS4 : kS1); }

// host_id = kind << 24 | serial
constexpr uint32_t kKindDD = 1u, kKindSurface = 2u, kKindPalette = 3u, kKindClipper = 4u;
uint32_t KindOf(uint32_t host_id) { return host_id >> 24; }

// ---- Virtual display ------------------------------------------------------------------------
// Refresh is 60 Hz like the D3D9 adapter modes (x86_shims_dx.cpp). Vertical blank timing is the
// VGA 640x480@60 frame: 525 lines, 480 visible (VESA DMT), scaled to the mode height.
constexpr uint64_t kFrameMicros = 16667u;
constexpr uint64_t kVisibleLines = 480u, kTotalLines = 525u;

struct DisplayMode {
    uint32_t width = 0, height = 0, bpp = 32, refresh = 60;
};

DDPIXELFORMAT PixelFormatFor(uint32_t bpp) {
    DDPIXELFORMAT pf{};
    pf.dwSize = sizeof(DDPIXELFORMAT);
    pf.dwFlags = DDPF_RGB;
    pf.dwRGBBitCount = bpp;
    switch (bpp) {
    case 8: pf.dwFlags |= DDPF_PALETTEINDEXED8; break;
    case 16: pf.dwRBitMask = 0xF800u; pf.dwGBitMask = 0x07E0u; pf.dwBBitMask = 0x001Fu; break; // RGB565
    default: pf.dwRBitMask = 0x00FF0000u; pf.dwGBitMask = 0x0000FF00u; pf.dwBBitMask = 0x000000FFu; break;
    }
    return pf;
}

// Modes reported by EnumDisplayModes: the host desktop at 32 bpp (what GetDisplayMode answers
// before SetDisplayMode, as in the D3D9 shim) plus the classic DirectDraw-era resolutions at 8,
// 16 and 32 bpp. SetDisplayMode accepts any size at 8/16/24/32 bpp: the mode is virtual.
std::vector<DisplayMode> EnumerableModes() {
    uint32_t w = 0, h = 0;
    GetHostPrimaryDisplaySize(w, h);
    std::vector<DisplayMode> modes;
    const std::pair<uint32_t, uint32_t> sizes[] = {{640, 480}, {800, 600}, {1024, 768}};
    for (uint32_t bpp : {8u, 16u, 32u}) {
        for (const auto& s : sizes) modes.push_back({s.first, s.second, bpp, 60});
    }
    const bool listed = std::any_of(modes.begin(), modes.end(), [&](const DisplayMode& m) { return m.width == w && m.height == h; });
    if (!listed) modes.push_back({w, h, 32, 60});
    return modes;
}

bool ValidBpp(uint32_t bpp) { return bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32; }
uint32_t PitchFor(uint32_t width, uint32_t bpp) {
    // DWORD-aligned rows, the Win32 DIB rule. PENDING: real drivers may pad more; games read lPitch.
    return ((width * bpp / 8u) + 3u) & ~3u;
}

// ---- Host objects -----------------------------------------------------------------------------
struct DirectDraw {
    uint32_t id = 0;
    uint32_t ifaces[kDdVerCount]{};
    uint32_t hwnd = 0, coop = 0;
    uint32_t primary = 0; // host id of its primary surface
};

struct Surface {
    uint32_t id = 0;
    uint32_t dd = 0;
    uint32_t dd_iface = 0; // interface that created it (GetDDInterface)
    uint32_t ifaces[kSurfVerCount]{};
    uint32_t width = 0, height = 0, pitch = 0, bpp = 0;
    DDPIXELFORMAT pf{};
    uint32_t caps = 0, caps2 = 0;
    uint32_t mem = 0, mem_bytes = 0;
    bool own_mem = true; // false after SetSurfaceDesc(lpSurface): the game's memory
    uint32_t locks = 0;
    bool has_ck_src = false, has_ck_dst = false;
    DDCOLORKEY ck_src{}, ck_dst{};
    uint32_t palette = 0;           // guest IDirectDrawPalette, AddRef'd
    uint32_t clipper = 0;           // guest IDirectDrawClipper, AddRef'd
    std::vector<uint32_t> attached; // AddAttachedSurface: guest interfaces, AddRef'd
    std::vector<uint32_t> chain;    // front buffer of a flipping chain: [front, back1, ...]
    uint32_t chain_owner = 0;       // implicit back buffer: the front's host id
    uint32_t uniqueness = 1, priority = 0, lod = 0;
    std::map<std::array<uint8_t, 16>, std::vector<uint8_t>> private_data;
};

struct Palette {
    uint32_t id = 0;
    uint32_t iface = 0;
    uint32_t caps = 0;
    uint32_t count = 256;
    std::array<PALETTEENTRY, 256> entries{};
};

struct Clipper {
    uint32_t id = 0;
    uint32_t iface = 0;
    uint32_t hwnd = 0;
    std::vector<DDRECT> rects;
};

struct State {
    X86HybridExecutor* exec = nullptr;
    bool tables_built = false;
    uint32_t vt_dd[kDdVerCount]{};
    uint32_t vt_surf[kSurfVerCount]{};
    uint32_t vt_pal = 0, vt_clip = 0;
    uint32_t next_serial = 1;
    std::unordered_map<uint32_t, DirectDraw> dds;
    std::unordered_map<uint32_t, Surface> surfaces;
    std::unordered_map<uint32_t, Palette> palettes;
    std::unordered_map<uint32_t, Clipper> clippers;
    DisplayMode mode;
    bool mode_set = false;
    uint32_t str_desc = 0, str_name = 0; // DirectDrawEnumerate strings
    std::vector<uint32_t> present_buf;
    // Optional GPU presenter (SetDDrawPresenter). Null: CPU conversion + present callback.
    ddraw::DDrawPresenter* presenter = nullptr;
    ddraw::ScalingMode present_mode = ddraw::ScalingMode::Nearest;
    bool present_to_layer = false;
    bool presenter_bound = false;   // the presenter holds the visible primary's pixels
    uint32_t presenter_pal = ~0u;   // guest palette last copied into the presenter (~0: none yet)

    X86HybridExecutor& E() { return *exec; }
    uint32_t NewId(uint32_t kind) { return (kind << 24) | (next_serial++ & 0xFFFFFFu); }

    DisplayMode CurrentMode() const {
        if (mode_set) return mode;
        DisplayMode m;
        GetHostPrimaryDisplaySize(m.width, m.height);
        return m;
    }

    // -- refcounts: per interface pointer, in the guest object --
    uint32_t RefOf(uint32_t va) {
        uint32_t r = 0;
        return (va && E().ReadGuestU32(va + 4u, r)) ? r : 0u;
    }
    uint32_t AddRefVa(uint32_t va) {
        const uint32_t r = RefOf(va) + 1u;
        E().WriteGuestU32(va + 4u, r);
        return r;
    }
    template <size_t N>
    bool AllZero(const uint32_t (&ifaces)[N]) {
        for (uint32_t va : ifaces) if (va && RefOf(va)) return false;
        return true;
    }
    uint32_t ReleaseVa(uint32_t va) {
        com::GuestComObject o{};
        if (!com::ReadComObject(E(), va, o) || o.refcount == 0) return 0;
        --o.refcount;
        E().WriteGuestU32(va + 4u, o.refcount);
        if (o.refcount == 0) MaybeDestroy(o.host_id);
        return o.refcount;
    }

    void MaybeDestroy(uint32_t id) {
        switch (KindOf(id)) {
        case kKindDD: {
            auto it = dds.find(id);
            if (it != dds.end() && AllZero(it->second.ifaces)) {
                for (uint32_t va : it->second.ifaces) com::FreeComObject(E(), va);
                dds.erase(it);
            }
            break;
        }
        case kKindSurface: {
            auto it = surfaces.find(id);
            if (it == surfaces.end()) break;
            if (it->second.chain_owner && surfaces.count(it->second.chain_owner)) break; // lives with its front
            if (AllZero(it->second.ifaces)) DestroySurface(id);
            break;
        }
        case kKindPalette: {
            auto it = palettes.find(id);
            if (it != palettes.end()) {
                if (presenter_pal == it->second.iface) presenter_pal = ~0u; // the VA may be reused
                com::FreeComObject(E(), it->second.iface);
                palettes.erase(it);
            }
            break;
        }
        case kKindClipper: {
            auto it = clippers.find(id);
            if (it != clippers.end()) { com::FreeComObject(E(), it->second.iface); clippers.erase(it); }
            break;
        }
        default: break;
        }
    }

    void DestroySurface(uint32_t id) {
        auto it = surfaces.find(id);
        if (it == surfaces.end()) return;
        Surface s = std::move(it->second);
        surfaces.erase(it);
        // Before its memory goes back to the heap: the presenter may still wrap it (zero copy).
        if (IsVisiblePrimary(s)) DetachPresenter();
        for (uint32_t va : s.ifaces) com::FreeComObject(E(), va);
        if (s.own_mem && s.mem) E().HeapFreeBlock(s.mem);
        if (s.palette) ReleaseVa(s.palette);
        if (s.clipper) ReleaseVa(s.clipper);
        for (uint32_t va : s.attached) ReleaseVa(va);
        for (size_t i = 1; i < s.chain.size(); ++i) DestroySurface(s.chain[i]); // the whole complex surface goes
        auto d = dds.find(s.dd);
        if (d != dds.end() && d->second.primary == id) d->second.primary = 0;
    }

    // -- lookups from guest interface pointers --
    template <typename T>
    T* Lookup(std::unordered_map<uint32_t, T>& map, uint32_t kind, uint32_t va, uint32_t* ver = nullptr) {
        com::GuestComObject o{};
        if (!com::ReadComObject(E(), va, o) || KindOf(o.host_id) != kind) return nullptr;
        auto it = map.find(o.host_id);
        if (it == map.end()) return nullptr;
        if (ver) *ver = o.iface;
        return &it->second;
    }
    DirectDraw* DD(uint32_t va, uint32_t* ver = nullptr) { return Lookup(dds, kKindDD, va, ver); }
    Surface* Surf(uint32_t va, uint32_t* ver = nullptr) { return Lookup(surfaces, kKindSurface, va, ver); }
    Palette* Pal(uint32_t va) { return Lookup(palettes, kKindPalette, va); }
    Clipper* Clip(uint32_t va) { return Lookup(clippers, kKindClipper, va); }
    Surface* SurfById(uint32_t id) {
        auto it = surfaces.find(id);
        return it == surfaces.end() ? nullptr : &it->second;
    }

    // Interface pointer of version v with one more reference (created on first use).
    uint32_t RefDdIface(DirectDraw& d, uint32_t v) {
        if (d.ifaces[v]) { AddRefVa(d.ifaces[v]); return d.ifaces[v]; }
        return d.ifaces[v] = com::AllocComObject(E(), vt_dd[v], d.id, v);
    }
    uint32_t RefSurfIface(Surface& s, uint32_t v) {
        if (s.ifaces[v]) { AddRefVa(s.ifaces[v]); return s.ifaces[v]; }
        return s.ifaces[v] = com::AllocComObject(E(), vt_surf[v], s.id, v);
    }

    uint8_t* Pixels(const Surface& s) { return s.mem ? E().TranslateGuestPtr(s.mem, s.mem_bytes) : nullptr; }

    // -- surface descriptions --
    // Reads a DDSURFACEDESC (108) or DDSURFACEDESC2 (124) into a DDSURFACEDESC2; false for any
    // other dwSize. The first 104 bytes are the same in both; DDSCAPS is the first DDSCAPS2 dword.
    bool ReadDesc(uint32_t va, DDSURFACEDESC2& d) {
        d = DDSURFACEDESC2{};
        uint32_t size = 0;
        if (!va || !E().ReadGuestU32(va, size) || (size != 108u && size != 124u)) return false;
        return E().ReadGuestBytes(va, &d, size);
    }
    // Writes a description of s with the size the caller put in dwSize (108 or 124).
    bool WriteDesc(uint32_t va, const Surface& s, uint32_t lp_surface) {
        uint32_t size = 0;
        if (!va || !E().ReadGuestU32(va, size) || (size != 108u && size != 124u)) return false;
        DDSURFACEDESC2 d{};
        d.dwSize = size;
        d.dwFlags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT;
        d.dwHeight = s.height;
        d.dwWidth = s.width;
        d.lPitch = static_cast<LONG>(s.pitch);
        if (s.chain.size() > 1) { d.dwFlags |= DDSD_BACKBUFFERCOUNT; d.dwBackBufferCount = static_cast<DWORD>(s.chain.size() - 1); }
        if (s.has_ck_src) { d.dwFlags |= DDSD_CKSRCBLT; d.ddckCKSrcBlt = s.ck_src; }
        if (s.has_ck_dst) { d.dwFlags |= DDSD_CKDESTBLT; d.ddckCKDestBlt = s.ck_dst; }
        if (lp_surface) { d.dwFlags |= DDSD_LPSURFACE; d.lpSurface = lp_surface; }
        d.ddpfPixelFormat = s.pf;
        d.ddsCaps.dwCaps = s.caps;
        if (size == 124u) d.ddsCaps.dwCaps2 = s.caps2;
        return E().WriteGuestBytes(va, &d, size);
    }
    void WriteModeDesc(uint32_t va, uint32_t size, const DisplayMode& m, bool with_refresh) {
        DDSURFACEDESC2 d{};
        d.dwSize = size;
        d.dwFlags = DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
        d.dwWidth = m.width;
        d.dwHeight = m.height;
        d.lPitch = static_cast<LONG>(PitchFor(m.width, m.bpp));
        d.dwRefreshRate = with_refresh ? m.refresh : 0u;
        d.ddpfPixelFormat = PixelFormatFor(m.bpp);
        E().WriteGuestBytes(va, &d, size);
    }

    // -- presentation --
    static bool IsVisiblePrimary(const Surface& s) { return (s.caps & DDSCAPS_PRIMARYSURFACE) && !s.chain_owner; }

    // Copies the guest palette into the presenter (PALETTEENTRY is R, G, B, flags: the layout
    // SetPalette takes). Entries past a 1/2/4-bit palette's count stay black, like the CPU path
    // with no palette. Skipped when that palette is already there, unless `force` (SetEntries).
    void SyncPresenterPalette(uint32_t pal_iface, bool force) {
        if (!force && pal_iface == presenter_pal) return;
        std::array<uint32_t, 256> e{};
        if (const Palette* p = pal_iface ? Pal(pal_iface) : nullptr) std::memcpy(e.data(), p->entries.data(), p->count * 4u);
        presenter->SetPalette(e.data());
        presenter_pal = pal_iface;
    }

    // The visible primary, bound in the presenter (zero copy when the guest memory is page
    // aligned) and, with a layer, presented. No CPU conversion.
    void PresentToPresenter(const Surface& s) {
        const uint8_t* px = Pixels(s);
        if (!px) return;
        if (s.bpp == 8) SyncPresenterPalette(s.palette, false);
        const bool p8 = s.bpp == 8;
        presenter_bound = presenter->UploadOrBindSurface(px, s.width, s.height, s.pitch, s.bpp, p8 ? 0u : s.pf.dwRBitMask,
                                                         p8 ? 0u : s.pf.dwGBitMask, p8 ? 0u : s.pf.dwBBitMask);
        if (!presenter_bound) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::fprintf(stderr, "[ddraw] DDrawPresenter rejected the primary (%ux%u, %u bpp, pitch %u)\n", s.width, s.height,
                             s.bpp, s.pitch);
            }
            return;
        }
        if (present_to_layer) presenter->PresentToLayer(present_mode);
    }

    // The presenter forgets the primary and its cached bytesNoCopy wrappers (the whole flipping
    // chain), so the GPU never reads guest memory that was freed or handed back to the game.
    void DetachPresenter() {
        if (presenter) presenter->DetachSurface();
        presenter_bound = false;
    }

    // SetEntries on the visible primary's palette: new colours, same pixels (no re-upload).
    void PresentPaletteChange(uint32_t pal_iface) {
        SyncPresenterPalette(pal_iface, true);
        if (presenter_bound && present_to_layer) presenter->PresentToLayer(present_mode);
    }

    // The visible primary, converted to BGRA for the host window (or sent to the presenter).
    void PresentIfPrimary(const Surface& s) {
        if (!IsVisiblePrimary(s)) return;
        if (presenter) { PresentToPresenter(s); return; }
        if (!E().HasPresentFrameCallback()) return;
        const uint8_t* px = Pixels(s);
        if (!px) return;
        present_buf.resize(static_cast<size_t>(s.width) * s.height);
        const Palette* pal = s.palette ? Pal(s.palette) : nullptr;
        for (uint32_t y = 0; y < s.height; ++y) {
            const uint8_t* row = px + static_cast<size_t>(y) * s.pitch;
            uint32_t* out = present_buf.data() + static_cast<size_t>(y) * s.width;
            for (uint32_t x = 0; x < s.width; ++x) {
                uint32_t c = 0;
                switch (s.bpp) {
                case 8: {
                    if (pal) { const PALETTEENTRY& e = pal->entries[row[x]]; c = (uint32_t{e.peRed} << 16) | (uint32_t{e.peGreen} << 8) | e.peBlue; }
                    break;
                }
                case 16: {
                    uint16_t v; std::memcpy(&v, row + x * 2u, 2);
                    const uint32_t r = (v >> 11) & 31u, g = (v >> 5) & 63u, b = v & 31u;
                    c = (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
                    break;
                }
                case 24: c = row[x * 3u] | (uint32_t{row[x * 3u + 1]} << 8) | (uint32_t{row[x * 3u + 2]} << 16); break;
                default: std::memcpy(&c, row + x * 4u, 4); break;
                }
                out[x] = 0xFF000000u | c;
            }
        }
        E().NotifyPresentFrame(s.width, s.height, present_buf.data());
    }

    // Blocks the calling guest thread until the next vertical blank on the virtual clock.
    void WaitVblank(bool until_end) {
        const uint64_t now = E().PeekVirtualMicros();
        const uint64_t phase = now % kFrameMicros;
        const uint64_t vb_start = kFrameMicros * kVisibleLines / kTotalLines;
        uint64_t target = (phase < vb_start) ? vb_start : kFrameMicros + vb_start;
        if (until_end) target = (phase < vb_start) ? kFrameMicros : 2 * kFrameMicros;
        E().SleepCurrentThread(target - phase);
    }
};

using StatePtr = std::shared_ptr<State>;

// ---- Surface creation -----------------------------------------------------------------------
uint32_t AllocPixels(State& st, Surface& s) {
    s.pitch = PitchFor(s.width, s.bpp);
    s.mem_bytes = s.pitch * s.height;
    s.mem = st.E().HeapAllocBlock(s.mem_bytes, true);
    return s.mem;
}

uint32_t CreateSurface(State& st, uint32_t dd_va, uint32_t desc_va, uint32_t out_va, uint32_t outer) {
    uint32_t ddv = 0;
    DirectDraw* dd = st.DD(dd_va, &ddv);
    if (!dd || !out_va) return H(DDERR_INVALIDPARAMS);
    st.E().WriteGuestU32(out_va, 0u);
    if (outer) return com::kCLASS_E_NOAGGREGATION;
    DDSURFACEDESC2 d{};
    if (!st.ReadDesc(desc_va, d)) return H(DDERR_INVALIDPARAMS);
    const uint32_t caps = (d.dwFlags & DDSD_CAPS) ? d.ddsCaps.dwCaps : DDSCAPS_OFFSCREENPLAIN;
    const bool primary = (caps & DDSCAPS_PRIMARYSURFACE) != 0;
    const bool flip = (caps & DDSCAPS_FLIP) != 0;
    uint32_t back_count = 0;
    if (flip) {
        if (!(caps & DDSCAPS_COMPLEX) || !(d.dwFlags & DDSD_BACKBUFFERCOUNT) || d.dwBackBufferCount == 0) return H(DDERR_INVALIDCAPS);
        back_count = d.dwBackBufferCount;
    }

    Surface base;
    base.dd = dd->id;
    base.dd_iface = dd_va;
    const DisplayMode m = st.CurrentMode();
    if (primary) {
        if (dd->primary && st.SurfById(dd->primary)) return H(DDERR_PRIMARYSURFACEALREADYEXISTS);
        base.width = m.width;
        base.height = m.height;
        base.pf = PixelFormatFor(m.bpp);
    } else {
        if ((d.dwFlags & (DDSD_WIDTH | DDSD_HEIGHT)) != (DDSD_WIDTH | DDSD_HEIGHT) || !d.dwWidth || !d.dwHeight) {
            return H(DDERR_INVALIDPARAMS);
        }
        base.width = d.dwWidth;
        base.height = d.dwHeight;
        if (d.dwFlags & DDSD_PIXELFORMAT) {
            base.pf = d.ddpfPixelFormat;
        } else if (caps & DDSCAPS_ZBUFFER) {
            // IDirectDraw::CreateSurface describes depth with dwZBufferBitDepth (DDSD_ZBUFFERBITDEPTH).
            const uint32_t depth = (d.dwFlags & DDSD_ZBUFFERBITDEPTH) ? d.dwMipMapCount : 16u;
            base.pf = DDPIXELFORMAT{};
            base.pf.dwSize = sizeof(DDPIXELFORMAT);
            base.pf.dwFlags = DDPF_ZBUFFER;
            base.pf.dwZBufferBitDepth = depth;
        } else {
            base.pf = PixelFormatFor(m.bpp);
        }
    }
    if (base.pf.dwFlags & DDPF_FOURCC) return H(DDERR_INVALIDPIXELFORMAT); // PENDING: DXTn surfaces
    base.bpp = base.pf.dwRGBBitCount;
    if (!ValidBpp(base.bpp)) return H(DDERR_INVALIDPIXELFORMAT);
    if (d.dwFlags & DDSD_CKSRCBLT) { base.has_ck_src = true; base.ck_src = d.ddckCKSrcBlt; }
    if (d.dwFlags & DDSD_CKDESTBLT) { base.has_ck_dst = true; base.ck_dst = d.ddckCKDestBlt; }
    base.caps2 = d.dwSize == 124u ? d.ddsCaps.dwCaps2 : 0u;
    const uint32_t mem_caps = (caps & DDSCAPS_SYSTEMMEMORY) ? 0u : (DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM);

    // Front (or the only) surface.
    Surface front = base;
    front.id = st.NewId(kKindSurface);
    front.caps = caps | mem_caps | (primary ? DDSCAPS_VISIBLE : 0u) | (flip ? DDSCAPS_FRONTBUFFER : 0u);
    if (!AllocPixels(st, front)) return H(DDERR_OUTOFMEMORY);
    front.chain.clear();
    if (flip) front.chain.push_back(front.id);
    const uint32_t front_id = front.id;
    st.surfaces.emplace(front_id, std::move(front));

    // Implicit back buffers: the first has DDSCAPS_BACKBUFFER, all are FLIP|COMPLEX.
    for (uint32_t i = 1; i <= back_count; ++i) {
        Surface b = base;
        b.id = st.NewId(kKindSurface);
        b.caps = (caps & ~(DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER | DDSCAPS_VISIBLE)) | mem_caps |
                 (i == 1 ? DDSCAPS_BACKBUFFER : 0u);
        b.chain_owner = front_id;
        b.has_ck_src = b.has_ck_dst = false;
        if (!AllocPixels(st, b)) { st.DestroySurface(front_id); return H(DDERR_OUTOFMEMORY); }
        const uint32_t bid = b.id;
        st.surfaces.emplace(bid, std::move(b));
        st.surfaces[front_id].chain.push_back(bid);
    }

    Surface& f = st.surfaces[front_id];
    const uint32_t iface = st.RefSurfIface(f, SurfVerForDd(ddv));
    if (!iface) { st.DestroySurface(front_id); return H(DDERR_OUTOFMEMORY); }
    if (primary) dd->primary = front_id;
    st.E().WriteGuestU32(out_va, iface);
    return H(DD_OK);
}

// Next surface in a flipping chain (the ring wraps from the last back buffer to the front).
Surface* ChainNext(State& st, Surface& s) {
    Surface* front = s.chain_owner ? st.SurfById(s.chain_owner) : &s;
    if (!front || front->chain.size() < 2) return nullptr;
    for (size_t i = 0; i < front->chain.size(); ++i) {
        if (front->chain[i] == s.id) return st.SurfById(front->chain[(i + 1) % front->chain.size()]);
    }
    return nullptr;
}

// ---- Blt ------------------------------------------------------------------------------------
ddraw::BlitSurfaceView ViewOf(State& st, const Surface& s) {
    ddraw::BlitSurfaceView v;
    v.data = st.Pixels(s);
    v.width = s.width;
    v.height = s.height;
    v.pitch = s.pitch;
    v.bpp = s.bpp;
    return v;
}

bool ReadRect(State& st, uint32_t va, ddraw::Rect& r) {
    DDRECT d{};
    if (!st.E().ReadGuestBytes(va, &d, sizeof(d))) return false;
    r = {d.left, d.top, d.right, d.bottom};
    return true;
}

bool Inside(const ddraw::Rect& r, const Surface& s) {
    return r.left >= 0 && r.top >= 0 && r.right <= static_cast<int32_t>(s.width) && r.bottom <= static_cast<int32_t>(s.height) &&
           r.right > r.left && r.bottom > r.top;
}

uint32_t Blt(State& st, uint32_t dst_va, uint32_t dst_rect_va, uint32_t src_va, uint32_t src_rect_va, uint32_t flags, uint32_t fx_va) {
    Surface* d = st.Surf(dst_va);
    if (!d) return H(DDERR_INVALIDOBJECT);
    DDBLTFX fx{};
    const bool has_fx = fx_va && st.E().ReadGuestBytes(fx_va, &fx, sizeof(fx));
    ddraw::BlitParams p;
    p.dst_rect = {0, 0, static_cast<int32_t>(d->width), static_cast<int32_t>(d->height)};
    if (dst_rect_va && !ReadRect(st, dst_rect_va, p.dst_rect)) return H(DDERR_INVALIDPARAMS);

    // Without a clipper DirectDraw does not clip: a rectangle outside the surface fails.
    std::vector<ddraw::Rect> clip;
    const Clipper* c = d->clipper ? st.Clip(d->clipper) : nullptr;
    if (c) for (const DDRECT& r : c->rects) clip.push_back({r.left, r.top, r.right, r.bottom});
    if (!c && !Inside(p.dst_rect, *d)) return H(DDERR_INVALIDRECT);
    p.clip_rects = clip.empty() ? nullptr : clip.data();
    p.clip_count = clip.size();

    Surface* s = nullptr;
    if (flags & (DDBLT_COLORFILL | DDBLT_DEPTHFILL)) {
        if (!has_fx) return H(DDERR_INVALIDPARAMS);
        p.color_fill = true;
        p.fill_color = fx.dwFillColor; // dwFillDepth shares the union
    } else if ((flags & DDBLT_ROP) && has_fx && fx.dwROP != DDROP_SRCCOPY) {
        if (fx.dwROP == DDROP_BLACKNESS) { p.color_fill = true; p.fill_color = 0u; }
        else if (fx.dwROP == DDROP_WHITENESS) { p.color_fill = true; p.fill_color = 0xFFFFFFFFu; }
        else return H(DDERR_UNSUPPORTED); // PENDING: other raster operations
    } else {
        s = st.Surf(src_va);
        if (!s) return H(DDERR_INVALIDPARAMS);
        if (src_rect_va) {
            if (!ReadRect(st, src_rect_va, p.src_rect)) return H(DDERR_INVALIDPARAMS);
            if (!Inside(p.src_rect, *s)) return H(DDERR_INVALIDRECT);
            p.has_src = true;
        }
        if ((flags & DDBLT_KEYSRCOVERRIDE) && has_fx) {
            p.use_src_ckey = true; p.src_ckey_low = fx.ddckSrcColorkey.dwColorSpaceLowValue; p.src_ckey_high = fx.ddckSrcColorkey.dwColorSpaceHighValue;
        } else if ((flags & DDBLT_KEYSRC) && s->has_ck_src) {
            p.use_src_ckey = true; p.src_ckey_low = s->ck_src.dwColorSpaceLowValue; p.src_ckey_high = s->ck_src.dwColorSpaceHighValue;
        }
        if ((flags & DDBLT_DDFX) && has_fx) {
            p.mirror_lr = (fx.dwDDFX & DDBLTFX_MIRRORLEFTRIGHT) != 0;
            p.mirror_ud = (fx.dwDDFX & DDBLTFX_MIRRORUPDOWN) != 0;
        }
    }
    if ((flags & DDBLT_KEYDESTOVERRIDE) && has_fx) {
        p.use_dst_ckey = true; p.dst_ckey_low = fx.ddckDestColorkey.dwColorSpaceLowValue; p.dst_ckey_high = fx.ddckDestColorkey.dwColorSpaceHighValue;
    } else if ((flags & DDBLT_KEYDEST) && d->has_ck_dst) {
        p.use_dst_ckey = true; p.dst_ckey_low = d->ck_dst.dwColorSpaceLowValue; p.dst_ckey_high = d->ck_dst.dwColorSpaceHighValue;
    }
    const ddraw::BlitSurfaceView dv = ViewOf(st, *d);
    ddraw::BlitSurfaceView sv;
    if (s) sv = ViewOf(st, *s);
    if (!ddraw::BlitSurface(dv, s ? &sv : nullptr, p)) return H(DDERR_INVALIDPARAMS);
    ++d->uniqueness;
    st.PresentIfPrimary(*d);
    return H(DD_OK);
}

uint32_t BltFast(State& st, uint32_t dst_va, uint32_t x, uint32_t y, uint32_t src_va, uint32_t src_rect_va, uint32_t trans) {
    Surface* d = st.Surf(dst_va);
    Surface* s = st.Surf(src_va);
    if (!d || !s) return H(DDERR_INVALIDPARAMS);
    ddraw::BlitParams p;
    p.src_rect = {0, 0, static_cast<int32_t>(s->width), static_cast<int32_t>(s->height)};
    if (src_rect_va && !ReadRect(st, src_rect_va, p.src_rect)) return H(DDERR_INVALIDPARAMS);
    if (!Inside(p.src_rect, *s)) return H(DDERR_INVALIDRECT);
    p.has_src = true;
    const int32_t dx = static_cast<int32_t>(x), dy = static_cast<int32_t>(y);
    p.dst_rect = {dx, dy, dx + (p.src_rect.right - p.src_rect.left), dy + (p.src_rect.bottom - p.src_rect.top)};
    if (!Inside(p.dst_rect, *d)) return H(DDERR_INVALIDRECT); // BltFast never clips
    if ((trans & DDBLTFAST_SRCCOLORKEY) && s->has_ck_src) {
        p.use_src_ckey = true; p.src_ckey_low = s->ck_src.dwColorSpaceLowValue; p.src_ckey_high = s->ck_src.dwColorSpaceHighValue;
    }
    if ((trans & DDBLTFAST_DESTCOLORKEY) && d->has_ck_dst) {
        p.use_dst_ckey = true; p.dst_ckey_low = d->ck_dst.dwColorSpaceLowValue; p.dst_ckey_high = d->ck_dst.dwColorSpaceHighValue;
    }
    const ddraw::BlitSurfaceView dv = ViewOf(st, *d), sv = ViewOf(st, *s);
    if (!ddraw::BlitSurface(dv, &sv, p)) return H(DDERR_INVALIDPARAMS);
    ++d->uniqueness;
    st.PresentIfPrimary(*d);
    return H(DD_OK);
}

// ---- Palette / clipper creation ---------------------------------------------------------------
uint32_t PaletteCount(uint32_t caps) {
    if (caps & DDPCAPS_8BIT) return 256;
    if (caps & DDPCAPS_4BIT) return 16;
    if (caps & DDPCAPS_2BIT) return 4;
    if (caps & DDPCAPS_1BIT) return 2;
    return 0;
}

// Reads `count` entries: PALETTEENTRYs, or single bytes with DDPCAPS_8BITENTRIES (kept in peRed).
bool ReadEntries(State& st, uint32_t caps, uint32_t va, uint32_t count, PALETTEENTRY* out) {
    if (caps & DDPCAPS_8BITENTRIES) {
        std::vector<uint8_t> b(count);
        if (!st.E().ReadGuestBytes(va, b.data(), count)) return false;
        for (uint32_t i = 0; i < count; ++i) out[i] = PALETTEENTRY{b[i], 0, 0, 0};
        return true;
    }
    return st.E().ReadGuestBytes(va, out, count * sizeof(PALETTEENTRY));
}

uint32_t CreatePalette(State& st, uint32_t flags, uint32_t table_va, uint32_t out_va, uint32_t outer) {
    if (!out_va) return H(DDERR_INVALIDPARAMS);
    st.E().WriteGuestU32(out_va, 0u);
    if (outer) return com::kCLASS_E_NOAGGREGATION;
    const uint32_t count = PaletteCount(flags);
    if (!count || !table_va) return H(DDERR_INVALIDPARAMS);
    Palette pal;
    pal.id = st.NewId(kKindPalette);
    pal.caps = flags;
    pal.count = count;
    if (!ReadEntries(st, flags, table_va, count, pal.entries.data())) return H(DDERR_INVALIDPARAMS);
    pal.iface = com::AllocComObject(st.E(), st.vt_pal, pal.id, 0);
    if (!pal.iface) return H(DDERR_OUTOFMEMORY);
    st.E().WriteGuestU32(out_va, pal.iface);
    st.palettes.emplace(pal.id, std::move(pal));
    return H(DD_OK);
}

uint32_t CreateClipper(State& st, uint32_t out_va, uint32_t outer) {
    if (!out_va) return H(DDERR_INVALIDPARAMS);
    st.E().WriteGuestU32(out_va, 0u);
    if (outer) return com::kCLASS_E_NOAGGREGATION;
    Clipper c;
    c.id = st.NewId(kKindClipper);
    c.iface = com::AllocComObject(st.E(), st.vt_clip, c.id, 0);
    if (!c.iface) return H(DDERR_OUTOFMEMORY);
    st.E().WriteGuestU32(out_va, c.iface);
    st.clippers.emplace(c.id, std::move(c));
    return H(DD_OK);
}

// Is the palette attached to a visible primary? (palette animation in 8-bit modes)
void PresentPaletteOwners(State& st, uint32_t pal_iface) {
    for (auto& [id, s] : st.surfaces) {
        if (s.palette != pal_iface) continue;
        if (st.presenter && State::IsVisiblePrimary(s)) st.PresentPaletteChange(pal_iface);
        else st.PresentIfPrimary(s);
    }
}

// ---- DDCAPS / identifiers -------------------------------------------------------------------
// DDCAPS (DX3 316 bytes, DX5 364, DX6/7 380): the caller's dwSize decides how much is written.
// Offsets: dwCaps 4, dwCaps2 8, dwCKeyCaps 12, dwFXCaps 16, dwPalCaps 24, dwVidMemTotal 60,
// dwVidMemFree 64.
void WriteCaps(State& st, uint32_t va) {
    if (!va) return;
    uint32_t size = 0;
    if (!st.E().ReadGuestU32(va, size) || size < 68u) return;
    size = std::min(size, 380u);
    std::vector<uint8_t> buf(size, 0);
    auto put = [&](size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4); };
    put(0, size);
    put(4, DDCAPS_BLT | DDCAPS_BLTSTRETCH | DDCAPS_PALETTE | DDCAPS_COLORKEY | DDCAPS_BLTCOLORFILL);
    put(12, DDCKEYCAPS_SRCBLT | DDCKEYCAPS_DESTBLT);
    put(16, DDFXCAPS_BLTMIRRORLEFTRIGHT | DDFXCAPS_BLTMIRRORUPDOWN);
    put(24, DDPCAPS_8BIT);
    put(60, static_cast<uint32_t>(kMax32BitReportedVramBytes));
    put(64, static_cast<uint32_t>(kMax32BitReportedVramBytes));
    st.E().WriteGuestBytes(va, buf.data(), size);
}

// DDDEVICEIDENTIFIER (IDirectDraw4, 1064 bytes) / DDDEVICEIDENTIFIER2 (IDirectDraw7, 1068):
// szDriver[512], szDescription[512], liDriverVersion, dwVendorId, dwDeviceId, dwSubSysId,
// dwRevision, guidDeviceIdentifier (+ dwWHQLLevel). Same adapter as IDirect3D9::GetAdapterIdentifier
// (HostGpuAdapterIdentity, win32_registry.hpp).
uint32_t WriteDeviceIdentifier(State& st, uint32_t va, bool v2) {
    if (!va) return H(DDERR_INVALIDPARAMS);
    const std::vector<uint8_t> buf = DDrawDeviceIdentifierBytes(v2);
    st.E().WriteGuestBytes(va, buf.data(), buf.size());
    return H(DD_OK);
}

// ---- IDirectDraw / 2 / 4 / 7 --------------------------------------------------------------------
std::vector<Handler> DirectDrawSlots(const StatePtr& st, DdVer v) {
    std::vector<Handler> s(kDdSlots[v]);
    s[0] = Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // QueryInterface(riid, ppv)
        DirectDraw* d = st->DD(a[0]);
        if (!d || !a[2]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[2], 0u);
        for (uint32_t ver = 0; ver < kDdVerCount; ++ver) {
            if (com::GuidEquals(e, a[1], kIID_DD[ver])) { e.WriteGuestU32(a[2], st->RefDdIface(*d, ver)); return com::kS_OK; }
        }
        if (com::GuidEquals(e, a[1], kIID_IUnknown)) { e.WriteGuestU32(a[2], st->RefDdIface(*d, kDD1)); return com::kS_OK; }
        return com::kE_NOINTERFACE; // PENDING: IDirect3D/2/3/7 (Direct3D immediate mode)
    });
    s[1] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return st->AddRefVa(a[0]); });
    s[2] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return st->ReleaseVa(a[0]); });
    s[3] = Method(1, Ret(H(DD_OK))); // Compact
    s[4] = Method(4, [st](X86HybridExecutor&, const uint32_t* a) { return CreateClipper(*st, a[2], a[3]); }); // (flags, lplp, outer)
    s[5] = Method(5, [st](X86HybridExecutor&, const uint32_t* a) { return CreatePalette(*st, a[1], a[2], a[3], a[4]); });
    s[6] = Method(4, [st](X86HybridExecutor&, const uint32_t* a) { return CreateSurface(*st, a[0], a[1], a[2], a[3]); });
    s[7] = Method(3, Ret(H(DDERR_UNSUPPORTED))); // DuplicateSurface. PENDING
    s[8] = Method(5, [st, v](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // EnumDisplayModes(flags, lpDDSD, ctx, cb)
        if (!a[4]) return H(DDERR_INVALIDPARAMS);
        DDSURFACEDESC2 filter{};
        const bool has_filter = a[2] && st->ReadDesc(a[2], filter);
        std::vector<DisplayMode> modes;
        for (const DisplayMode& m : EnumerableModes()) {
            if (has_filter) {
                if ((filter.dwFlags & DDSD_WIDTH) && filter.dwWidth != m.width) continue;
                if ((filter.dwFlags & DDSD_HEIGHT) && filter.dwHeight != m.height) continue;
                if ((filter.dwFlags & DDSD_PIXELFORMAT) && filter.ddpfPixelFormat.dwRGBBitCount != m.bpp) continue;
                if ((filter.dwFlags & DDSD_REFRESHRATE) && filter.dwRefreshRate && filter.dwRefreshRate != m.refresh) continue;
            }
            modes.push_back(m);
        }
        const uint32_t size = DescSizeForDd(v);
        const uint32_t buf = e.HeapAllocBlock(size, true);
        if (!buf) return H(DDERR_OUTOFMEMORY);
        const bool refresh = (a[1] & DDEDM_REFRESHRATES) != 0;
        const uint32_t ctx = a[3];
        return com::GuestEnum(e, a[4], modes.size(),
            [st, modes, buf, size, refresh, ctx](X86HybridExecutor&, size_t i) {
                st->WriteModeDesc(buf, size, modes[i], refresh);
                return std::vector<uint32_t>{buf, ctx};
            },
            [buf](X86HybridExecutor& e2) { e2.HeapFreeBlock(buf); }, H(DD_OK));
    });
    s[9] = Method(5, Ret(H(DDERR_UNSUPPORTED))); // EnumSurfaces. PENDING
    s[10] = Method(1, Ret(H(DD_OK)));            // FlipToGDISurface
    s[11] = Method(3, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // GetCaps(drv, hel)
        if (!a[1] && !a[2]) return H(DDERR_INVALIDPARAMS);
        WriteCaps(*st, a[1]);
        WriteCaps(*st, a[2]);
        return H(DD_OK);
    });
    s[12] = Method(2, [st, v](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetDisplayMode(lpDDSD)
        uint32_t size = 0;
        if (!a[1] || !e.ReadGuestU32(a[1], size) || (size != 108u && size != 124u)) return H(DDERR_INVALIDPARAMS);
        (void)v;
        st->WriteModeDesc(a[1], size, st->CurrentMode(), true);
        return H(DD_OK);
    });
    s[13] = Method(3, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetFourCCCodes(lpNum, lpCodes)
        if (!a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], 0u); // PENDING: DXTn
        return H(DD_OK);
    });
    s[14] = Method(2, [st, v](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetGDISurface(lplp)
        DirectDraw* d = st->DD(a[0]);
        if (!d || !a[1]) return H(DDERR_INVALIDPARAMS);
        Surface* p = d->primary ? st->SurfById(d->primary) : nullptr;
        if (!p) { e.WriteGuestU32(a[1], 0u); return H(DDERR_NOTFOUND); }
        e.WriteGuestU32(a[1], st->RefSurfIface(*p, SurfVerForDd(v)));
        return H(DD_OK);
    });
    s[15] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetMonitorFrequency
        if (!a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], st->CurrentMode().refresh);
        return H(DD_OK);
    });
    s[16] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetScanLine
        if (!a[1]) return H(DDERR_INVALIDPARAMS);
        const uint64_t line = (e.PeekVirtualMicros() % kFrameMicros) * kTotalLines / kFrameMicros;
        if (line >= kVisibleLines) return H(DDERR_VERTICALBLANKINPROGRESS);
        e.WriteGuestU32(a[1], static_cast<uint32_t>(line * st->CurrentMode().height / kVisibleLines));
        return H(DD_OK);
    });
    s[17] = Method(2, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetVerticalBlankStatus
        if (!a[1]) return H(DDERR_INVALIDPARAMS);
        const uint64_t line = (e.PeekVirtualMicros() % kFrameMicros) * kTotalLines / kFrameMicros;
        e.WriteGuestU32(a[1], line >= kVisibleLines ? 1u : 0u);
        return H(DD_OK);
    });
    s[18] = Method(2, Ret(H(DDERR_ALREADYINITIALIZED))); // Initialize: created by DirectDrawCreate
    s[19] = Method(1, [st](X86HybridExecutor&, const uint32_t*) { st->mode_set = false; return H(DD_OK); }); // RestoreDisplayMode
    s[20] = Method(3, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // SetCooperativeLevel(hwnd, flags)
        DirectDraw* d = st->DD(a[0]);
        if (!d) return H(DDERR_INVALIDOBJECT);
        // DDSCL_EXCLUSIVE and DDSCL_FULLSCREEN only go together (ddraw.h / SDK docs).
        if (((a[2] & DDSCL_EXCLUSIVE) != 0) != ((a[2] & DDSCL_FULLSCREEN) != 0)) return H(DDERR_INVALIDPARAMS);
        d->hwnd = a[1];
        d->coop = a[2];
        return H(DD_OK);
    });
    // SetDisplayMode: IDirectDraw (w, h, bpp); IDirectDraw2/4/7 (w, h, bpp, refresh, flags).
    auto set_mode = [st](uint32_t w, uint32_t h, uint32_t bpp, uint32_t refresh) -> uint32_t {
        if (!w || !h || !ValidBpp(bpp)) return H(DDERR_INVALIDMODE);
        st->mode = DisplayMode{w, h, bpp, refresh ? refresh : 60u};
        st->mode_set = true;
        return H(DD_OK);
    };
    if (v == kDD1) {
        s[21] = Method(4, [set_mode](X86HybridExecutor&, const uint32_t* a) { return set_mode(a[1], a[2], a[3], 0); });
    } else {
        s[21] = Method(6, [set_mode](X86HybridExecutor&, const uint32_t* a) { return set_mode(a[1], a[2], a[3], a[4]); });
    }
    s[22] = Method(3, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // WaitForVerticalBlank(flags, hEvent)
        if (a[1] & DDWAITVB_BLOCKBEGINEVENT) return H(DDERR_UNSUPPORTED);
        if (a[1] & (DDWAITVB_BLOCKBEGIN | DDWAITVB_BLOCKEND)) st->WaitVblank((a[1] & DDWAITVB_BLOCKEND) != 0);
        return H(DD_OK);
    });
    if (v >= kDD2) {
        s[23] = Method(4, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetAvailableVidMem(caps, total, free)
            if (!a[2] && !a[3]) return H(DDERR_INVALIDPARAMS);
            uint64_t used = 0;
            for (const auto& [id, s2] : st->surfaces) if (s2.caps & DDSCAPS_VIDEOMEMORY) used += s2.mem_bytes;
            const uint64_t total = kMax32BitReportedVramBytes;
            if (a[2]) e.WriteGuestU32(a[2], static_cast<uint32_t>(total));
            if (a[3]) e.WriteGuestU32(a[3], static_cast<uint32_t>(used < total ? total - used : 0));
            return H(DD_OK);
        });
    }
    if (v >= kDD4) {
        s[24] = Method(3, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetSurfaceFromDC. PENDING (no GetDC)
            if (a[2]) e.WriteGuestU32(a[2], 0u);
            return H(DDERR_NOTFOUND);
        });
        s[25] = Method(1, Ret(H(DD_OK))); // RestoreAllSurfaces: nothing is ever lost
        s[26] = Method(1, Ret(H(DD_OK))); // TestCooperativeLevel
        s[27] = Method(3, [st, v](X86HybridExecutor&, const uint32_t* a) { return WriteDeviceIdentifier(*st, a[1], v == kDD7); });
    }
    if (v >= kDD7) {
        s[28] = Method(4, Ret(H(DDERR_UNSUPPORTED))); // StartModeTest
        s[29] = Method(3, Ret(H(DDERR_UNSUPPORTED))); // EvaluateMode
    }
    return s;
}

// ---- IDirectDrawSurface / 2 / 3 / 4 / 7 -----------------------------------------------------------
std::vector<Handler> SurfaceSlots(const StatePtr& st, SurfVer v) {
    std::vector<Handler> s(kSurfSlots[v]);
    const HRESULT not_overlay = DDERR_NOTAOVERLAYSURFACE;
    s[0] = Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // QueryInterface
        Surface* sf = st->Surf(a[0]);
        if (!sf || !a[2]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[2], 0u);
        for (uint32_t ver = 0; ver < kSurfVerCount; ++ver) {
            if (com::GuidEquals(e, a[1], kIID_Surf[ver])) { e.WriteGuestU32(a[2], st->RefSurfIface(*sf, ver)); return com::kS_OK; }
        }
        if (com::GuidEquals(e, a[1], kIID_IUnknown)) { e.WriteGuestU32(a[2], st->RefSurfIface(*sf, kS1)); return com::kS_OK; }
        return com::kE_NOINTERFACE; // PENDING: IDirect3DTexture/2, IDirect3DDevice (HAL/RGB)
    });
    s[1] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return st->AddRefVa(a[0]); });
    s[2] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return st->ReleaseVa(a[0]); });
    s[3] = Method(2, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // AddAttachedSurface(lpDDS)
        Surface* sf = st->Surf(a[0]);
        if (!sf || !st->Surf(a[1]) || a[0] == a[1]) return H(DDERR_INVALIDPARAMS);
        st->AddRefVa(a[1]);
        sf->attached.push_back(a[1]);
        return H(DD_OK);
    });
    s[4] = Method(2, Ret(H(not_overlay))); // AddOverlayDirtyRect
    s[5] = Method(6, [st](X86HybridExecutor&, const uint32_t* a) { return Blt(*st, a[0], a[1], a[2], a[3], a[4], a[5]); });
    s[6] = Method(4, Ret(H(DDERR_UNSUPPORTED))); // BltBatch: never implemented by DirectDraw
    s[7] = Method(6, [st](X86HybridExecutor&, const uint32_t* a) { return BltFast(*st, a[0], a[1], a[2], a[3], a[4], a[5]); });
    s[8] = Method(3, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // DeleteAttachedSurface(flags, lpDDS)
        Surface* sf = st->Surf(a[0]);
        if (!sf) return H(DDERR_INVALIDOBJECT);
        if (!a[2]) {
            std::vector<uint32_t> all;
            all.swap(sf->attached);
            for (uint32_t va : all) st->ReleaseVa(va);
            return H(DD_OK);
        }
        auto it = std::find(sf->attached.begin(), sf->attached.end(), a[2]);
        if (it == sf->attached.end()) return H(DDERR_SURFACENOTATTACHED);
        sf->attached.erase(it);
        st->ReleaseVa(a[2]);
        return H(DD_OK);
    });
    s[9] = Method(3, [st, v](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // EnumAttachedSurfaces(ctx, cb)
        Surface* sf = st->Surf(a[0]);
        if (!sf || !a[2]) return H(DDERR_INVALIDPARAMS);
        std::vector<uint32_t> ids;
        if (Surface* n = ChainNext(*st, *sf)) ids.push_back(n->id);
        for (uint32_t va : sf->attached) if (Surface* t = st->Surf(va)) ids.push_back(t->id);
        const uint32_t size = DescSizeForSurf(v);
        const uint32_t buf = e.HeapAllocBlock(size, true);
        if (!buf) return H(DDERR_OUTOFMEMORY);
        const uint32_t ctx = a[1];
        // Each surface passed to the callback carries a reference the callee releases.
        return com::GuestEnum(e, a[2], ids.size(),
            [st, ids, buf, size, ctx, v](X86HybridExecutor& e2, size_t i) {
                Surface* t = st->SurfById(ids[i]);
                uint32_t iface = 0;
                if (t) {
                    iface = st->RefSurfIface(*t, v);
                    e2.WriteGuestU32(buf, size);
                    st->WriteDesc(buf, *t, 0u);
                }
                return std::vector<uint32_t>{iface, buf, ctx};
            },
            [buf](X86HybridExecutor& e2) { e2.HeapFreeBlock(buf); }, H(DD_OK));
    });
    s[10] = Method(4, Ret(H(not_overlay))); // EnumOverlayZOrders
    s[11] = Method(3, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // Flip(target, flags)
        Surface* f = st->Surf(a[0]);
        if (!f || !(f->caps & DDSCAPS_FRONTBUFFER) || f->chain.size() < 2) return H(DDERR_NOTFLIPPABLE);
        std::vector<Surface*> ring;
        for (uint32_t id : f->chain) {
            Surface* m = st->SurfById(id);
            if (!m) return H(DDERR_NOTFLIPPABLE);
            if (m->locks) return H(DDERR_SURFACEBUSY);
            ring.push_back(m);
        }
        if (a[1]) {
            // Flip to a given buffer of the chain: only those two swap.
            Surface* t = st->Surf(a[1]);
            if (!t || std::find(ring.begin(), ring.end(), t) == ring.end() || t == f) return H(DDERR_INVALIDPARAMS);
            std::swap(f->mem, t->mem);
            std::swap(f->own_mem, t->own_mem);
        } else {
            // The COM objects stay put; the memory moves one step: front <- back1 <- back2 ... <- front.
            const uint32_t first_mem = ring[0]->mem;
            const bool first_own = ring[0]->own_mem;
            for (size_t i = 0; i + 1 < ring.size(); ++i) { ring[i]->mem = ring[i + 1]->mem; ring[i]->own_mem = ring[i + 1]->own_mem; }
            ring.back()->mem = first_mem;
            ring.back()->own_mem = first_own;
        }
        for (Surface* m : ring) ++m->uniqueness;
        st->PresentIfPrimary(*f);
        // The flip happens at the vertical blank of the 60 Hz virtual display.
        if (!(a[2] & DDFLIP_NOVSYNC) && (f->caps & DDSCAPS_PRIMARYSURFACE)) st->WaitVblank(false);
        return H(DD_OK);
    });
    s[12] = Method(3, [st, v](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetAttachedSurface(lpCaps, lplp)
        Surface* sf = st->Surf(a[0]);
        if (!sf || !a[1] || !a[2]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[2], 0u);
        uint32_t want = 0;
        e.ReadGuestU32(a[1], want); // DDSCAPS / DDSCAPS2: dwCaps first
        std::vector<Surface*> cands;
        if (Surface* n = ChainNext(*st, *sf)) cands.push_back(n);
        for (uint32_t va : sf->attached) if (Surface* t = st->Surf(va)) cands.push_back(t);
        for (Surface* c : cands) {
            if ((c->caps & want) == want) { e.WriteGuestU32(a[2], st->RefSurfIface(*c, v)); return H(DD_OK); }
        }
        return H(DDERR_NOTFOUND);
    });
    s[13] = Method(2, Ret(H(DD_OK))); // GetBltStatus: blits are synchronous
    s[14] = Method(2, [st, v](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetCaps(lpCaps)
        Surface* sf = st->Surf(a[0]);
        if (!sf || !a[1]) return H(DDERR_INVALIDPARAMS);
        const uint32_t caps[4] = {sf->caps, sf->caps2, 0, 0};
        e.WriteGuestBytes(a[1], caps, v >= kS4 ? 16u : 4u);
        return H(DD_OK);
    });
    s[15] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetClipper(lplp)
        Surface* sf = st->Surf(a[0]);
        if (!sf || !a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], sf->clipper);
        if (!sf->clipper) return H(DDERR_NOCLIPPERATTACHED);
        st->AddRefVa(sf->clipper);
        return H(DD_OK);
    });
    s[16] = Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetColorKey(flags, lpKey)
        Surface* sf = st->Surf(a[0]);
        if (!sf || !a[2]) return H(DDERR_INVALIDPARAMS);
        if (a[1] & DDCKEY_SRCBLT) {
            if (!sf->has_ck_src) return H(DDERR_NOCOLORKEY);
            e.WriteGuestBytes(a[2], &sf->ck_src, sizeof(DDCOLORKEY));
            return H(DD_OK);
        }
        if (a[1] & DDCKEY_DESTBLT) {
            if (!sf->has_ck_dst) return H(DDERR_NOCOLORKEY);
            e.WriteGuestBytes(a[2], &sf->ck_dst, sizeof(DDCOLORKEY));
            return H(DD_OK);
        }
        return H(DDERR_NOCOLORKEY); // overlay keys: no overlays
    });
    s[17] = Method(2, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetDC. PENDING: GDI on surfaces
        if (a[1]) e.WriteGuestU32(a[1], 0u);
        return H(DDERR_UNSUPPORTED);
    });
    s[18] = Method(2, Ret(H(DD_OK))); // GetFlipStatus: flips complete immediately
    s[19] = Method(3, Ret(H(not_overlay))); // GetOverlayPosition
    s[20] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetPalette(lplp)
        Surface* sf = st->Surf(a[0]);
        if (!sf || !a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], sf->palette);
        if (!sf->palette) return H(DDERR_NOPALETTEATTACHED);
        st->AddRefVa(sf->palette);
        return H(DD_OK);
    });
    s[21] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetPixelFormat(lpPF)
        Surface* sf = st->Surf(a[0]);
        if (!sf || !a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestBytes(a[1], &sf->pf, sizeof(DDPIXELFORMAT));
        return H(DD_OK);
    });
    s[22] = Method(2, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // GetSurfaceDesc(lpDDSD)
        Surface* sf = st->Surf(a[0]);
        if (!sf) return H(DDERR_INVALIDOBJECT);
        return st->WriteDesc(a[1], *sf, 0u) ? H(DD_OK) : H(DDERR_INVALIDPARAMS);
    });
    s[23] = Method(3, Ret(H(DDERR_ALREADYINITIALIZED))); // Initialize
    s[24] = Method(1, Ret(H(DD_OK))); // IsLost: guest memory is never lost
    s[25] = Method(5, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // Lock(rect, lpDDSD, flags, hEvent)
        Surface* sf = st->Surf(a[0]);
        if (!sf) return H(DDERR_INVALIDOBJECT);
        uint32_t lp = sf->mem;
        if (a[1]) {
            ddraw::Rect r;
            if (!ReadRect(*st, a[1], r)) return H(DDERR_INVALIDPARAMS);
            if (!Inside(r, *sf)) return H(DDERR_INVALIDRECT);
            lp += static_cast<uint32_t>(r.top) * sf->pitch + static_cast<uint32_t>(r.left) * (sf->bpp / 8u);
        }
        if (!st->WriteDesc(a[2], *sf, lp)) return H(DDERR_INVALIDPARAMS);
        ++sf->locks;
        return H(DD_OK);
    });
    s[26] = Method(2, Ret(H(DDERR_UNSUPPORTED))); // ReleaseDC. PENDING with GetDC
    s[27] = Method(1, Ret(H(DD_OK))); // Restore
    s[28] = Method(2, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // SetClipper(lpClipper)
        Surface* sf = st->Surf(a[0]);
        if (!sf) return H(DDERR_INVALIDOBJECT);
        if (a[1] && !st->Clip(a[1])) return H(DDERR_INVALIDPARAMS);
        if (a[1] == sf->clipper) return H(DD_OK);
        if (a[1]) st->AddRefVa(a[1]);
        const uint32_t old = sf->clipper;
        sf->clipper = a[1];
        if (old) st->ReleaseVa(old);
        return H(DD_OK);
    });
    s[29] = Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // SetColorKey(flags, lpKey)
        Surface* sf = st->Surf(a[0]);
        if (!sf) return H(DDERR_INVALIDOBJECT);
        DDCOLORKEY k{};
        if (a[2] && !e.ReadGuestBytes(a[2], &k, sizeof(k))) return H(DDERR_INVALIDPARAMS);
        if (!(a[1] & DDCKEY_COLORSPACE)) k.dwColorSpaceHighValue = k.dwColorSpaceLowValue;
        if (a[1] & DDCKEY_SRCBLT) { sf->has_ck_src = a[2] != 0; sf->ck_src = k; }
        else if (a[1] & DDCKEY_DESTBLT) { sf->has_ck_dst = a[2] != 0; sf->ck_dst = k; }
        else if (a[1] & (DDCKEY_SRCOVERLAY | DDCKEY_DESTOVERLAY)) return H(not_overlay);
        else return H(DDERR_INVALIDPARAMS);
        return H(DD_OK);
    });
    s[30] = Method(3, Ret(H(not_overlay))); // SetOverlayPosition
    s[31] = Method(2, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // SetPalette(lpPalette)
        Surface* sf = st->Surf(a[0]);
        if (!sf) return H(DDERR_INVALIDOBJECT);
        if (a[1] && !st->Pal(a[1])) return H(DDERR_INVALIDPARAMS);
        if (a[1] == sf->palette) return H(DD_OK);
        if (a[1]) st->AddRefVa(a[1]);
        const uint32_t old = sf->palette;
        sf->palette = a[1];
        if (old) st->ReleaseVa(old);
        st->PresentIfPrimary(*sf);
        return H(DD_OK);
    });
    s[32] = Method(2, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // Unlock(lpSurfaceData | lpRect)
        Surface* sf = st->Surf(a[0]);
        if (!sf) return H(DDERR_INVALIDOBJECT);
        if (!sf->locks) return H(DDERR_NOTLOCKED);
        --sf->locks;
        ++sf->uniqueness;
        st->PresentIfPrimary(*sf);
        return H(DD_OK);
    });
    s[33] = Method(6, Ret(H(not_overlay))); // UpdateOverlay
    s[34] = Method(2, Ret(H(not_overlay))); // UpdateOverlayDisplay
    s[35] = Method(3, Ret(H(not_overlay))); // UpdateOverlayZOrder
    if (v >= kS2) {
        s[36] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetDDInterface(lplpDD)
            Surface* sf = st->Surf(a[0]);
            if (!sf || !a[1]) return H(DDERR_INVALIDPARAMS);
            if (!st->DD(sf->dd_iface)) { e.WriteGuestU32(a[1], 0u); return H(DDERR_INVALIDOBJECT); }
            st->AddRefVa(sf->dd_iface);
            e.WriteGuestU32(a[1], sf->dd_iface);
            return H(DD_OK);
        });
        s[37] = Method(2, Ret(H(DD_OK))); // PageLock
        s[38] = Method(2, Ret(H(DD_OK))); // PageUnlock
    }
    if (v >= kS3) {
        s[39] = Method(3, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // SetSurfaceDesc(lpDDSD, flags)
            Surface* sf = st->Surf(a[0]);
            DDSURFACEDESC2 d{};
            if (!sf || !st->ReadDesc(a[1], d)) return H(DDERR_INVALIDPARAMS);
            if (d.dwFlags & DDSD_WIDTH) sf->width = d.dwWidth;
            if (d.dwFlags & DDSD_HEIGHT) sf->height = d.dwHeight;
            if (d.dwFlags & DDSD_PIXELFORMAT) { sf->pf = d.ddpfPixelFormat; sf->bpp = d.ddpfPixelFormat.dwRGBBitCount; }
            sf->pitch = (d.dwFlags & DDSD_PITCH) ? static_cast<uint32_t>(d.lPitch) : PitchFor(sf->width, sf->bpp);
            if (d.dwFlags & DDSD_LPSURFACE) {
                if (State::IsVisiblePrimary(*sf)) st->DetachPresenter(); // the old memory may be freed below
                if (sf->own_mem && sf->mem) st->E().HeapFreeBlock(sf->mem);
                sf->mem = d.lpSurface;
                sf->own_mem = false; // the game's memory: never freed here
            }
            sf->mem_bytes = sf->pitch * sf->height;
            return H(DD_OK);
        });
    }
    if (v >= kS4) {
        auto read_guid = [](X86HybridExecutor& e, uint32_t va, std::array<uint8_t, 16>& g) {
            return va && e.ReadGuestBytes(va, g.data(), 16);
        };
        s[40] = Method(5, [st, read_guid](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // SetPrivateData(guid, data, size, flags)
            Surface* sf = st->Surf(a[0]);
            std::array<uint8_t, 16> g{};
            if (!sf || !read_guid(e, a[1], g)) return H(DDERR_INVALIDPARAMS);
            std::vector<uint8_t> data(a[3]);
            if (a[3] && !e.ReadGuestBytes(a[2], data.data(), a[3])) return H(DDERR_INVALIDPARAMS);
            sf->private_data[g] = std::move(data);
            return H(DD_OK);
        });
        s[41] = Method(4, [st, read_guid](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetPrivateData(guid, data, lpSize)
            Surface* sf = st->Surf(a[0]);
            std::array<uint8_t, 16> g{};
            uint32_t size = 0;
            if (!sf || !read_guid(e, a[1], g) || !a[3] || !e.ReadGuestU32(a[3], size)) return H(DDERR_INVALIDPARAMS);
            auto it = sf->private_data.find(g);
            if (it == sf->private_data.end()) return H(DDERR_NOTFOUND);
            const uint32_t need = static_cast<uint32_t>(it->second.size());
            e.WriteGuestU32(a[3], need);
            if (!a[2] || size < need) return H(DDERR_MOREDATA);
            e.WriteGuestBytes(a[2], it->second.data(), need);
            return H(DD_OK);
        });
        s[42] = Method(2, [st, read_guid](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // FreePrivateData(guid)
            Surface* sf = st->Surf(a[0]);
            std::array<uint8_t, 16> g{};
            if (!sf || !read_guid(e, a[1], g)) return H(DDERR_INVALIDPARAMS);
            return sf->private_data.erase(g) ? H(DD_OK) : H(DDERR_NOTFOUND);
        });
        s[43] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetUniquenessValue(lpValue)
            Surface* sf = st->Surf(a[0]);
            if (!sf || !a[1]) return H(DDERR_INVALIDPARAMS);
            e.WriteGuestU32(a[1], sf->uniqueness);
            return H(DD_OK);
        });
        s[44] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // ChangeUniquenessValue
            Surface* sf = st->Surf(a[0]);
            if (!sf) return H(DDERR_INVALIDOBJECT);
            ++sf->uniqueness;
            return H(DD_OK);
        });
    }
    if (v >= kS7) {
        auto setter = [st](uint32_t Surface::*field) {
            return Method(2, [st, field](X86HybridExecutor&, const uint32_t* a) -> uint32_t {
                Surface* sf = st->Surf(a[0]);
                if (!sf) return H(DDERR_INVALIDOBJECT);
                sf->*field = a[1];
                return H(DD_OK);
            });
        };
        auto getter = [st](uint32_t Surface::*field) {
            return Method(2, [st, field](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
                Surface* sf = st->Surf(a[0]);
                if (!sf || !a[1]) return H(DDERR_INVALIDPARAMS);
                e.WriteGuestU32(a[1], sf->*field);
                return H(DD_OK);
            });
        };
        s[45] = setter(&Surface::priority);
        s[46] = getter(&Surface::priority);
        s[47] = setter(&Surface::lod);
        s[48] = getter(&Surface::lod);
    }
    return s;
}

// ---- IDirectDrawPalette (7 slots) ----------------------------------------------------------------
std::vector<Handler> PaletteSlots(const StatePtr& st) {
    std::vector<Handler> s(7);
    s[0] = Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        Palette* p = st->Pal(a[0]);
        if (!p || !a[2]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[2], 0u);
        if (!com::GuidEquals(e, a[1], kIID_Palette) && !com::GuidEquals(e, a[1], kIID_IUnknown)) return com::kE_NOINTERFACE;
        st->AddRefVa(a[0]);
        e.WriteGuestU32(a[2], a[0]);
        return com::kS_OK;
    });
    s[1] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return st->AddRefVa(a[0]); });
    s[2] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return st->ReleaseVa(a[0]); });
    s[3] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetCaps(lpdwCaps)
        Palette* p = st->Pal(a[0]);
        if (!p || !a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], p->caps);
        return H(DD_OK);
    });
    s[4] = Method(5, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetEntries(flags, base, count, lpEntries)
        Palette* p = st->Pal(a[0]);
        if (!p || !a[4] || a[2] > p->count || a[3] > p->count - a[2]) return H(DDERR_INVALIDPARAMS);
        if (p->caps & DDPCAPS_8BITENTRIES) {
            for (uint32_t i = 0; i < a[3]; ++i) e.WriteGuestBytes(a[4] + i, &p->entries[a[2] + i].peRed, 1);
        } else {
            e.WriteGuestBytes(a[4], &p->entries[a[2]], a[3] * sizeof(PALETTEENTRY));
        }
        return H(DD_OK);
    });
    s[5] = Method(4, Ret(H(DDERR_ALREADYINITIALIZED))); // Initialize(lpDD, flags, lpTable)
    s[6] = Method(5, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // SetEntries(flags, start, count, lpEntries)
        Palette* p = st->Pal(a[0]);
        if (!p || !a[4] || a[2] > p->count || a[3] > p->count - a[2]) return H(DDERR_INVALIDPARAMS);
        if (!ReadEntries(*st, p->caps, a[4], a[3], &p->entries[a[2]])) return H(DDERR_INVALIDPARAMS);
        PresentPaletteOwners(*st, a[0]);
        return H(DD_OK);
    });
    return s;
}

// ---- IDirectDrawClipper (9 slots) ----------------------------------------------------------------
std::vector<Handler> ClipperSlots(const StatePtr& st) {
    std::vector<Handler> s(9);
    s[0] = Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        Clipper* c = st->Clip(a[0]);
        if (!c || !a[2]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[2], 0u);
        if (!com::GuidEquals(e, a[1], kIID_Clipper) && !com::GuidEquals(e, a[1], kIID_IUnknown)) return com::kE_NOINTERFACE;
        st->AddRefVa(a[0]);
        e.WriteGuestU32(a[2], a[0]);
        return com::kS_OK;
    });
    s[1] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return st->AddRefVa(a[0]); });
    s[2] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return st->ReleaseVa(a[0]); });
    s[3] = Method(4, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetClipList(lpRect, lpClipList, lpdwSize)
        Clipper* c = st->Clip(a[0]);
        if (!c || !a[3]) return H(DDERR_INVALIDPARAMS);
        // PENDING: a clipper with only an HWND should answer the window's visible region.
        if (c->rects.empty()) return H(DDERR_NOCLIPLIST);
        std::vector<DDRECT> rects;
        ddraw::Rect filter{};
        const bool has_filter = a[1] && ReadRect(*st, a[1], filter);
        RGNDATAHEADER hdr{};
        hdr.rcBound = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
        for (DDRECT r : c->rects) {
            if (has_filter) {
                r = {std::max(r.left, filter.left), std::max(r.top, filter.top), std::min(r.right, filter.right), std::min(r.bottom, filter.bottom)};
                if (r.right <= r.left || r.bottom <= r.top) continue;
            }
            rects.push_back(r);
            hdr.rcBound = {std::min(hdr.rcBound.left, r.left), std::min(hdr.rcBound.top, r.top),
                           std::max(hdr.rcBound.right, r.right), std::max(hdr.rcBound.bottom, r.bottom)};
        }
        if (rects.empty()) hdr.rcBound = {0, 0, 0, 0};
        const uint32_t need = static_cast<uint32_t>(sizeof(RGNDATAHEADER) + rects.size() * sizeof(DDRECT));
        if (!a[2]) { e.WriteGuestU32(a[3], need); return H(DD_OK); }
        uint32_t have = 0;
        e.ReadGuestU32(a[3], have);
        if (have < need) { e.WriteGuestU32(a[3], need); return H(DDERR_REGIONTOOSMALL); }
        hdr.dwSize = sizeof(RGNDATAHEADER);
        hdr.iType = RDH_RECTANGLES;
        hdr.nCount = static_cast<DWORD>(rects.size());
        hdr.nRgnSize = static_cast<DWORD>(rects.size() * sizeof(DDRECT));
        e.WriteGuestBytes(a[2], &hdr, sizeof(hdr));
        if (!rects.empty()) e.WriteGuestBytes(a[2] + sizeof(hdr), rects.data(), rects.size() * sizeof(DDRECT));
        e.WriteGuestU32(a[3], need);
        return H(DD_OK);
    });
    s[4] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // GetHWnd(lphWnd)
        Clipper* c = st->Clip(a[0]);
        if (!c || !a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], c->hwnd);
        return H(DD_OK);
    });
    s[5] = Method(3, Ret(H(DDERR_ALREADYINITIALIZED))); // Initialize(lpDD, flags)
    s[6] = Method(2, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // IsClipListChanged(lpbChanged)
        if (!a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], 0u);
        return H(DD_OK);
    });
    s[7] = Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // SetClipList(lpClipList, flags)
        Clipper* c = st->Clip(a[0]);
        if (!c) return H(DDERR_INVALIDOBJECT);
        c->rects.clear();
        if (!a[1]) return H(DD_OK);
        RGNDATAHEADER hdr{};
        if (!e.ReadGuestBytes(a[1], &hdr, sizeof(hdr)) || hdr.nCount > 65536u) return H(DDERR_INVALIDPARAMS);
        c->rects.resize(hdr.nCount);
        if (hdr.nCount && !e.ReadGuestBytes(a[1] + hdr.dwSize, c->rects.data(), hdr.nCount * sizeof(DDRECT))) {
            c->rects.clear();
            return H(DDERR_INVALIDPARAMS);
        }
        return H(DD_OK);
    });
    s[8] = Method(3, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t { // SetHWnd(flags, hWnd)
        Clipper* c = st->Clip(a[0]);
        if (!c) return H(DDERR_INVALIDOBJECT);
        c->hwnd = a[2];
        return H(DD_OK);
    });
    return s;
}

bool EnsureTables(const StatePtr& st) {
    if (st->tables_built) return true;
    X86HybridExecutor& e = st->E();
    for (uint32_t v = 0; v < kDdVerCount; ++v) {
        st->vt_dd[v] = com::BuildTable(e, kDdNames[v], DirectDrawSlots(st, static_cast<DdVer>(v)));
        if (!st->vt_dd[v]) return false;
    }
    for (uint32_t v = 0; v < kSurfVerCount; ++v) {
        st->vt_surf[v] = com::BuildTable(e, kSurfNames[v], SurfaceSlots(st, static_cast<SurfVer>(v)));
        if (!st->vt_surf[v]) return false;
    }
    st->vt_pal = com::BuildTable(e, "IDirectDrawPalette", PaletteSlots(st));
    st->vt_clip = com::BuildTable(e, "IDirectDrawClipper", ClipperSlots(st));
    const char desc[] = "Primary Display Driver";
    const char name[] = "display";
    st->str_desc = e.GuestAlloc(sizeof(desc));
    st->str_name = e.GuestAlloc(sizeof(name));
    if (!st->vt_pal || !st->vt_clip || !st->str_desc || !st->str_name) return false;
    e.WriteGuestBytes(st->str_desc, desc, sizeof(desc));
    e.WriteGuestBytes(st->str_name, name, sizeof(name));
    st->tables_built = true;
    return true;
}

uint32_t NewDirectDraw(const StatePtr& st, uint32_t ver, uint32_t out_va) {
    if (!EnsureTables(st)) return H(DDERR_OUTOFMEMORY);
    DirectDraw d;
    d.id = st->NewId(kKindDD);
    d.ifaces[ver] = com::AllocComObject(st->E(), st->vt_dd[ver], d.id, ver);
    if (!d.ifaces[ver]) return H(DDERR_OUTOFMEMORY);
    st->E().WriteGuestU32(out_va, d.ifaces[ver]);
    st->dds.emplace(d.id, d);
    return H(DD_OK);
}

// One bridge state per executor, for SetDDrawPresenter. Weak: the import handlers own the state.
std::mutex g_states_mu;
std::unordered_map<const X86HybridExecutor*, std::weak_ptr<State>> g_states;

} // namespace

void RegisterDDrawShims(X86HybridExecutor& exec) {
    auto st = std::make_shared<State>();
    st->exec = &exec;
    {
        std::lock_guard<std::mutex> lock(g_states_mu);
        for (auto it = g_states.begin(); it != g_states.end();) it = it->second.expired() ? g_states.erase(it) : std::next(it);
        g_states[&exec] = st;
    }

    // DirectDrawCreate(lpGUID, lplpDD, pUnkOuter): IDirectDraw. lpGUID may be NULL,
    // DDCREATE_HARDWAREONLY or DDCREATE_EMULATIONONLY; there is only one device.
    exec.RegisterImportHandler("DirectDrawCreate", Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        if (!a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], 0u);
        if (a[2]) return com::kCLASS_E_NOAGGREGATION;
        return NewDirectDraw(st, kDD1, a[1]);
    }));
    // DirectDrawCreateEx(lpGUID, lplpDD, iid, pUnkOuter): only IID_IDirectDraw7 is accepted.
    exec.RegisterImportHandler("DirectDrawCreateEx", Method(4, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        if (!a[1]) return H(DDERR_INVALIDPARAMS);
        e.WriteGuestU32(a[1], 0u);
        if (a[3]) return com::kCLASS_E_NOAGGREGATION;
        if (!com::GuidEquals(e, a[2], kIID_DD[kDD7])) return H(DDERR_INVALIDPARAMS);
        return NewDirectDraw(st, kDD7, a[1]);
    }));
    // DirectDrawEnumerateA(lpCallback, lpContext): cb(lpGUID = NULL, desc, name, ctx) for the primary.
    exec.RegisterImportHandler("DirectDrawEnumerateA", Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        if (!a[0]) return H(DDERR_INVALIDPARAMS);
        if (!EnsureTables(st)) return H(DDERR_OUTOFMEMORY);
        const uint32_t ctx = a[1], d = st->str_desc, n = st->str_name;
        return com::GuestEnum(e, a[0], 1, [ctx, d, n](X86HybridExecutor&, size_t) { return std::vector<uint32_t>{0u, d, n, ctx}; },
                              nullptr, H(DD_OK));
    }));
    // DirectDrawEnumerateExA(lpCallback, lpContext, dwFlags): cb(lpGUID, desc, name, ctx, hMonitor = NULL).
    exec.RegisterImportHandler("DirectDrawEnumerateExA", Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        if (!a[0]) return H(DDERR_INVALIDPARAMS);
        if (!EnsureTables(st)) return H(DDERR_OUTOFMEMORY);
        const uint32_t ctx = a[1], d = st->str_desc, n = st->str_name;
        return com::GuestEnum(e, a[0], 1, [ctx, d, n](X86HybridExecutor&, size_t) { return std::vector<uint32_t>{0u, d, n, ctx, 0u}; },
                              nullptr, H(DD_OK));
    }));
    // DirectDrawCreateClipper(dwFlags, lplpDDClipper, pUnkOuter): a clipper with no DirectDraw owner.
    exec.RegisterImportHandler("DirectDrawCreateClipper", Method(3, [st](X86HybridExecutor&, const uint32_t* a) -> uint32_t {
        if (!EnsureTables(st)) return H(DDERR_OUTOFMEMORY);
        return CreateClipper(*st, a[1], a[2]);
    }));
}

bool SetDDrawPresenter(X86HybridExecutor& exec, ddraw::DDrawPresenter* presenter, ddraw::ScalingMode mode,
                       DDrawPresentTarget target) {
    StatePtr st;
    {
        std::lock_guard<std::mutex> lock(g_states_mu);
        auto it = g_states.find(&exec);
        if (it != g_states.end()) st = it->second.lock();
    }
    if (!st) return false;
    if (st->presenter && st->presenter != presenter) st->presenter->DetachSurface(); // drop its guest pointers
    st->presenter = presenter;
    st->present_mode = mode;
    st->present_to_layer = target == DDrawPresentTarget::Layer;
    st->presenter_bound = false;
    st->presenter_pal = ~0u;
    if (!presenter) return true;
    // A primary that already exists goes to the presenter right away.
    for (auto& [id, s] : st->surfaces) {
        if (State::IsVisiblePrimary(s)) st->PresentToPresenter(s);
    }
    return true;
}

std::vector<uint8_t> DDrawDeviceIdentifierBytes(bool v2) {
    std::vector<uint8_t> buf(v2 ? 1068u : 1064u, 0);
    const GpuAdapterIdentity& gpu = HostGpuAdapterIdentity();
    const std::string driver = UmdFileName(kUmdPathWow);
    std::memcpy(buf.data(), driver.c_str(), std::min<size_t>(driver.size(), 511));
    std::memcpy(buf.data() + 512, gpu.name.c_str(), std::min<size_t>(gpu.name.size(), 511));
    const uint64_t version = AdapterDriverVersionQuad();
    std::memcpy(buf.data() + 1024, &version, 8);
    std::memcpy(buf.data() + 1032, &gpu.vendor_id, 4);
    std::memcpy(buf.data() + 1036, &gpu.device_id, 4);
    std::memcpy(buf.data() + 1040, &gpu.subsys_id, 4);
    std::memcpy(buf.data() + 1044, &gpu.revision, 4);
    std::memcpy(buf.data() + 1048, kAdapterDeviceIdentifier, 16);
    return buf;
}

} // namespace macky
