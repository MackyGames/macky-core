// ddraw.dll bridge (src/x86_recomp/x86_ddraw.cpp) driven by real guest x86 code: every COM call
// goes through the guest vtable as a game would do it, and the stack pointer is measured around
// each call, so a wrong stdcall argument count shows up as a nonzero delta.

#include "macky/ddraw_types.hpp"
#include "macky/pe_loader.hpp"
#include "macky/x86_hybrid.hpp"

#include "../src/x86_recomp/x86_ddraw.hpp"

#include <cassert>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

namespace {

void WriteU16(std::vector<uint8_t>& buf, size_t off, uint16_t v) { std::memcpy(buf.data() + off, &v, 2); }
void WriteU32(std::vector<uint8_t>& buf, size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4); }

// PE32 whose entry point (.text, VA 0x00401000) is patched after LoadPe, importing `names` from
// DDRAW.dll. The IAT slot of names[i] is at VA 0x00403060 + 4*i.
std::vector<uint8_t> BuildDdrawImportPe(const std::vector<std::string>& names) {
    std::vector<uint8_t> pe(0xA00, 0);
    WriteU16(pe, 0x00, 0x5A4Du);
    WriteU32(pe, 0x3C, 0x80u);
    WriteU32(pe, 0x80, 0x00004550u);
    WriteU16(pe, 0x84, 0x014Cu);
    WriteU16(pe, 0x86, 3u);
    WriteU16(pe, 0x94, 0xE0u);
    WriteU16(pe, 0x98, 0x010Bu);
    WriteU32(pe, 0x98 + 16, 0x1000u);
    WriteU32(pe, 0x98 + 28, 0x00400000u);
    WriteU32(pe, 0x98 + 56, 0x4000u);
    WriteU32(pe, 0x98 + 92, 16u);
    WriteU32(pe, 0x98 + 104, 0x3000u);
    WriteU32(pe, 0x98 + 108, 40u);
    auto write_sec = [&](size_t idx, const char* name, uint32_t va, uint32_t roff, uint32_t chars) {
        const size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        WriteU32(pe, off + 8, 0x200u);
        WriteU32(pe, off + 12, va);
        WriteU32(pe, off + 16, 0x200u);
        WriteU32(pe, off + 20, roff);
        WriteU32(pe, off + 36, chars);
    };
    write_sec(0, ".text", 0x1000, 0x400, 0x60000020u);
    write_sec(1, ".data", 0x2000, 0x600, 0xC0000040u);
    write_sec(2, ".idata", 0x3000, 0x800, 0xC0000040u);
    WriteU32(pe, 0x800 + 0, 0x3040u);
    WriteU32(pe, 0x800 + 12, 0x3080u);
    WriteU32(pe, 0x800 + 16, 0x3060u);
    std::memcpy(pe.data() + 0x880, "DDRAW.dll", 10);
    uint32_t hint_rva = 0x3090u;
    for (size_t i = 0; i < names.size(); ++i) {
        WriteU32(pe, 0x840 + i * 4, hint_rva);
        WriteU32(pe, 0x860 + i * 4, hint_rva);
        std::memcpy(pe.data() + 0x800 + (hint_rva - 0x3000u) + 2, names[i].c_str(), names[i].size() + 1);
        hint_rva += static_cast<uint32_t>((2 + names[i].size() + 1 + 1) & ~size_t{1});
    }
    pe[0x400] = 0xC3; // patched after LoadPe
    return pe;
}

// Tiny assembler for the call sequences. Each call records its EAX in hr[n] and
// (ESP before - ESP after) in delta[n].
struct Asm {
    std::vector<uint8_t> code;
    uint32_t hr_base = 0, delta_base = 0;
    uint32_t calls = 0;

    void u8(uint8_t b) { code.push_back(b); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    // Arguments with kMemArg set are pushed from memory (push dword [addr]): interface pointers
    // only known at run time. Test addresses and flags never use bit 31.
    static constexpr uint32_t kMemArg = 0x80000000u;
    void push(uint32_t v) {
        if (v & kMemArg) { u8(0xFF); u8(0x35); u32(v & ~kMemArg); }
        else { u8(0x68); u32(v); }
    }

    // Pushes args right to left; `emit_call` performs the call itself.
    template <typename F>
    uint32_t Around(std::initializer_list<uint32_t> args, F emit_call) {
        u8(0x89); u8(0xE3);                                  // mov ebx, esp
        std::vector<uint32_t> v(args);
        for (auto it = v.rbegin(); it != v.rend(); ++it) push(*it);
        emit_call();
        u8(0xA3); u32(hr_base + calls * 4u);                 // mov [hr+n], eax
        u8(0x29); u8(0xE3);                                  // sub ebx, esp
        u8(0x89); u8(0x1D); u32(delta_base + calls * 4u);    // mov [delta+n], ebx
        return calls++;
    }
    uint32_t Import(uint32_t iat, std::initializer_list<uint32_t> args) {
        return Around(args, [&] { u8(0xFF); u8(0x15); u32(iat); }); // call [iat]
    }
    // this = *obj_slot; call [vtbl + slot*4] with (this, args...).
    uint32_t Com(uint32_t obj_slot, uint32_t slot, std::initializer_list<uint32_t> args) {
        return Around(args, [&] {
            u8(0xA1); u32(obj_slot);                         // mov eax, [obj_slot]
            u8(0x50);                                        // push eax (this)
            u8(0x8B); u8(0x08);                              // mov ecx, [eax]
            u8(0xFF); u8(0x91); u32(slot * 4u);              // call [ecx + slot*4]
        });
    }
};

// IDirectDraw* slots (ddraw.h order)
uint32_t Mem(uint32_t addr) { return addr | Asm::kMemArg; }

constexpr uint32_t kQueryInterface = 0, kRelease = 2;
constexpr uint32_t kDdCreateClipper = 4, kDdCreatePalette = 5, kDdCreateSurface = 6, kDdSetCoop = 20, kDdSetDisplayMode = 21,
                   kDdGetDisplayMode = 12;
// IDirectDrawSurface* slots
constexpr uint32_t kSBlt = 5, kSFlip = 11, kSSetPalette = 31, kSGetAttached = 12, kSGetColorKey = 16, kSLock = 25, kSSetColorKey = 29,
                   kSUnlock = 32, kSGetSurfaceDesc = 22;
// IDirectDrawPalette / IDirectDrawClipper slots
constexpr uint32_t kPalGetEntries = 4, kPalSetEntries = 6;
constexpr uint32_t kClipGetHWnd = 4, kClipSetHWnd = 8;

void TestDdrawBridge() {
    auto pe_bytes = BuildDdrawImportPe({"DirectDrawCreate", "DirectDrawCreateEx", "DirectDrawCreateClipper"});
    constexpr uint32_t kIatCreate = 0x00403060u, kIatCreateEx = 0x00403064u;
    macky::PeImage pe;
    assert(pe.LoadFromBytes(pe_bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    macky::RegisterDDrawShims(exec);

    const uint32_t D = exec.GuestAlloc(0x8000);
    assert(D != 0);
    // Pointers
    const uint32_t pDD1 = D + 0x00, pDD7 = D + 0x04, pPrimary = D + 0x08, pBack = D + 0x0C, pPal = D + 0x10, pClip = D + 0x14,
                   pOff = D + 0x18, pDD1b = D + 0x1C, pDD7x = D + 0x20;
    // Inputs / outputs
    const uint32_t kIidDD7 = D + 0x500, kIidDD = D + 0x510, kDescPrimary = D + 0x600, kCapsBack = D + 0x700, kLock1 = D + 0x720,
                   kLock2 = D + 0x7A0, kLock3 = D + 0x820, kFx = D + 0x900, kDescOff = D + 0x980, kCk = D + 0xA00,
                   kCkOut = D + 0xA10, kRectLeft = D + 0xA20, kRectRight = D + 0xA30, kRectDst = D + 0xA40,
                   kPalIn = D + 0xB00, kPalNew = D + 0xF00, kPalOut = D + 0x1000, kHwndOut = D + 0x1400,
                   kFxKey = D + 0x1480, kModeDesc = D + 0x1500, kDescQuery = D + 0x1580, kFxRight = D + 0x1600;
    const uint32_t kCode = D + 0x2000;

    const macky::DWORD iid_dd7[4] = {0x15E65EC0u, 0x11D23B9Cu, 0x60002FB9u, 0x5BEA9797u};
    const macky::DWORD iid_dd[4] = {0x6C14DB80u, 0x11CEA733u, 0x200021A5u, 0x60E50BAFu};
    exec.WriteGuestBytes(kIidDD7, iid_dd7, 16);
    exec.WriteGuestBytes(kIidDD, iid_dd, 16);

    macky::DDSURFACEDESC2 prim{};
    prim.dwSize = sizeof(prim);
    prim.dwFlags = macky::DDSD_CAPS | macky::DDSD_BACKBUFFERCOUNT;
    prim.ddsCaps.dwCaps = macky::DDSCAPS_PRIMARYSURFACE | macky::DDSCAPS_FLIP | macky::DDSCAPS_COMPLEX;
    prim.dwBackBufferCount = 1;
    exec.WriteGuestBytes(kDescPrimary, &prim, sizeof(prim));
    const macky::DDSCAPS2 back_caps{macky::DDSCAPS_BACKBUFFER, 0, 0, {0}};
    exec.WriteGuestBytes(kCapsBack, &back_caps, sizeof(back_caps));
    for (uint32_t va : {kLock1, kLock2, kLock3, kModeDesc, kDescQuery}) exec.WriteGuestU32(va, sizeof(macky::DDSURFACEDESC2));

    macky::DDBLTFX fx{};
    fx.dwSize = sizeof(fx);
    fx.dwFillColor = 0x00FF0000u; // red
    exec.WriteGuestBytes(kFx, &fx, sizeof(fx));
    macky::DDSURFACEDESC2 off{};
    off.dwSize = sizeof(off);
    off.dwFlags = macky::DDSD_CAPS | macky::DDSD_WIDTH | macky::DDSD_HEIGHT;
    off.dwWidth = 4;
    off.dwHeight = 4;
    off.ddsCaps.dwCaps = macky::DDSCAPS_OFFSCREENPLAIN;
    exec.WriteGuestBytes(kDescOff, &off, sizeof(off));
    const macky::DDCOLORKEY ck{0x00FF00FFu, 0x00FF00FFu};
    exec.WriteGuestBytes(kCk, &ck, sizeof(ck));
    const macky::DDRECT left{0, 0, 2, 4}, right{2, 0, 4, 4}, dst{10, 10, 14, 14};
    exec.WriteGuestBytes(kRectLeft, &left, sizeof(left));
    exec.WriteGuestBytes(kRectRight, &right, sizeof(right));
    exec.WriteGuestBytes(kRectDst, &dst, sizeof(dst));
    macky::DDBLTFX fx_key = fx;
    fx_key.dwFillColor = 0x00FF00FFu; // magenta: the key color, on the left half
    exec.WriteGuestBytes(kFxKey, &fx_key, sizeof(fx_key));
    macky::DDBLTFX fx_right = fx;
    fx_right.dwFillColor = 0x000000FFu; // blue on the right half
    exec.WriteGuestBytes(kFxRight, &fx_right, sizeof(fx_right));
    for (uint32_t i = 0; i < 256; ++i) {
        const macky::PALETTEENTRY e{static_cast<uint8_t>(i), static_cast<uint8_t>(255 - i), 7, 0};
        exec.WriteGuestBytes(kPalIn + i * 4u, &e, 4);
    }
    for (uint32_t i = 0; i < 4; ++i) {
        const macky::PALETTEENTRY e{0xAA, 0xBB, static_cast<uint8_t>(i), 0};
        exec.WriteGuestBytes(kPalNew + i * 4u, &e, 4);
    }

    Asm a;
    a.hr_base = D + 0x100;
    a.delta_base = D + 0x300;
    const uint32_t c_create = a.Import(kIatCreate, {0, pDD1, 0});
    const uint32_t c_coop = a.Com(pDD1, kDdSetCoop, {0x1234u, 0x11u}); // EXCLUSIVE | FULLSCREEN
    const uint32_t c_mode1 = a.Com(pDD1, kDdSetDisplayMode, {640, 480, 16});             // IDirectDraw: 3 args
    const uint32_t c_qi7 = a.Com(pDD1, kQueryInterface, {kIidDD7, pDD7});
    const uint32_t c_mode7 = a.Com(pDD7, kDdSetDisplayMode, {640, 480, 32, 60, 0});      // IDirectDraw7: 5 args
    const uint32_t c_getmode = a.Com(pDD7, kDdGetDisplayMode, {kModeDesc});
    const uint32_t c_qi1 = a.Com(pDD7, kQueryInterface, {kIidDD, pDD1b});
    const uint32_t c_createex = a.Import(kIatCreateEx, {0, pDD7x, kIidDD7, 0});
    const uint32_t c_prim = a.Com(pDD7, kDdCreateSurface, {kDescPrimary, pPrimary, 0});
    const uint32_t c_att = a.Com(pPrimary, kSGetAttached, {kCapsBack, pBack});
    const uint32_t c_lock1 = a.Com(pBack, kSLock, {0, kLock1, 1, 0});
    const uint32_t c_unl1 = a.Com(pBack, kSUnlock, {0});
    const uint32_t c_lock2 = a.Com(pBack, kSLock, {0, kLock2, 1, 0});
    const uint32_t c_unl2 = a.Com(pBack, kSUnlock, {0});
    const uint32_t c_unl_extra = a.Com(pBack, kSUnlock, {0}); // not locked
    const uint32_t c_fill = a.Com(pBack, kSBlt, {0, 0, 0, macky::DDBLT_COLORFILL | macky::DDBLT_WAIT, kFx});
    const uint32_t c_off = a.Com(pDD7, kDdCreateSurface, {kDescOff, pOff, 0});
    const uint32_t c_offl = a.Com(pOff, kSBlt, {kRectLeft, 0, 0, macky::DDBLT_COLORFILL, kFxKey});
    const uint32_t c_offr = a.Com(pOff, kSBlt, {kRectRight, 0, 0, macky::DDBLT_COLORFILL, kFxRight});
    const uint32_t c_ck = a.Com(pOff, kSSetColorKey, {macky::DDCKEY_SRCBLT, kCk});
    const uint32_t c_ckget = a.Com(pOff, kSGetColorKey, {macky::DDCKEY_SRCBLT, kCkOut});
    const uint32_t c_ckblt = a.Com(pBack, kSBlt, {kRectDst, Mem(pOff), 0, macky::DDBLT_KEYSRC | macky::DDBLT_WAIT, 0});
    const uint32_t c_flip = a.Com(pPrimary, kSFlip, {0, 1}); // DDFLIP_WAIT
    const uint32_t c_lock3 = a.Com(pPrimary, kSLock, {0, kLock3, 1, 0});
    const uint32_t c_unl3 = a.Com(pPrimary, kSUnlock, {0});
    const uint32_t c_desc = a.Com(pPrimary, kSGetSurfaceDesc, {kDescQuery});
    const uint32_t c_pal = a.Com(pDD7, kDdCreatePalette, {0x44u, kPalIn, pPal, 0}); // DDPCAPS_8BIT | ALLOW256
    const uint32_t c_palset = a.Com(pPal, kPalSetEntries, {0, 10, 4, kPalNew});
    const uint32_t c_palget = a.Com(pPal, kPalGetEntries, {0, 0, 256, kPalOut});
    const uint32_t c_palbad = a.Com(pPal, kPalGetEntries, {0, 250, 10, kPalOut}); // past the end
    const uint32_t c_clip = a.Com(pDD7, kDdCreateClipper, {0, pClip, 0});
    const uint32_t c_hset = a.Com(pClip, kClipSetHWnd, {0, 0x5678u});
    const uint32_t c_hget = a.Com(pClip, kClipGetHWnd, {kHwndOut});
    const uint32_t c_rel_pal = a.Com(pPal, kRelease, {});
    const uint32_t c_rel_clip = a.Com(pClip, kRelease, {});
    const uint32_t c_rel_off = a.Com(pOff, kRelease, {});
    const uint32_t c_rel_back = a.Com(pBack, kRelease, {});
    const uint32_t c_rel_prim = a.Com(pPrimary, kRelease, {});
    const uint32_t c_rel_dd7x = a.Com(pDD7x, kRelease, {});
    const uint32_t c_rel_dd7 = a.Com(pDD7, kRelease, {});
    const uint32_t c_rel_dd1a = a.Com(pDD1, kRelease, {});
    const uint32_t c_rel_dd1b = a.Com(pDD1, kRelease, {});
    a.u8(0x31); a.u8(0xC0); a.u8(0xC3); // xor eax, eax; ret
    assert(a.code.size() < 0x6000);
    exec.WriteGuestBytes(kCode, a.code.data(), a.code.size());
    // Entry: mov eax, kCode; jmp eax
    uint8_t entry[7] = {0xB8, 0, 0, 0, 0, 0xFF, 0xE0};
    std::memcpy(entry + 1, &kCode, 4);
    exec.WriteGuestBytes(0x00401000u, entry, sizeof(entry));

    auto res = exec.RunFromEntry(2000000);
    if (!res.halted_cleanly) std::cerr << "[test_ddraw] run: " << res.error << "\n";
    assert(res.halted_cleanly);

    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    auto hr = [&](uint32_t n) { return rd(a.hr_base + n * 4u); };
    // Stack balance for every call, SetDisplayMode with 3 (DD1) and 5 (DD7) arguments included.
    for (uint32_t n = 0; n < a.calls; ++n) {
        if (rd(a.delta_base + n * 4u) != 0u) std::cerr << "[test_ddraw] call " << n << " left ESP off by " << static_cast<int32_t>(rd(a.delta_base + n * 4u)) << "\n";
        assert(rd(a.delta_base + n * 4u) == 0u);
    }
    for (uint32_t n : {c_create, c_coop, c_mode1, c_qi7, c_mode7, c_getmode, c_qi1, c_createex, c_prim, c_att, c_lock1, c_unl1,
                       c_lock2, c_unl2, c_fill, c_off, c_offl, c_offr, c_ck, c_ckget, c_ckblt, c_flip, c_lock3, c_unl3, c_desc,
                       c_pal, c_palset, c_palget, c_clip, c_hset, c_hget}) {
        if (hr(n) != 0u) std::cerr << "[test_ddraw] call " << n << " hr=0x" << std::hex << hr(n) << std::dec << "\n";
        assert(hr(n) == 0u);
    }
    assert(hr(c_unl_extra) == static_cast<uint32_t>(macky::DDERR_NOTLOCKED));
    assert(hr(c_palbad) == static_cast<uint32_t>(macky::DDERR_INVALIDPARAMS));

    // QueryInterface: DD1 -> DD7 is another pointer; DD7 -> DD1 gives back the same DD1 pointer.
    assert(rd(pDD1) != 0 && rd(pDD7) != 0 && rd(pDD7) != rd(pDD1));
    assert(rd(pDD1b) == rd(pDD1));
    assert(rd(pDD7x) != 0 && rd(pDD7x) != rd(pDD7)); // DirectDrawCreateEx: a new object

    // GetDisplayMode after SetDisplayMode(640, 480, 32, 60)
    macky::DDSURFACEDESC2 mode{};
    exec.ReadGuestBytes(kModeDesc, &mode, sizeof(mode));
    assert(mode.dwWidth == 640 && mode.dwHeight == 480 && mode.ddpfPixelFormat.dwRGBBitCount == 32 && mode.dwRefreshRate == 60);

    // Lock: same pointer twice, DWORD-aligned pitch covering the row.
    macky::DDSURFACEDESC2 l1{}, l2{}, l3{};
    exec.ReadGuestBytes(kLock1, &l1, sizeof(l1));
    exec.ReadGuestBytes(kLock2, &l2, sizeof(l2));
    exec.ReadGuestBytes(kLock3, &l3, sizeof(l3));
    assert(l1.lpSurface != 0 && l1.lpSurface == l2.lpSurface);
    assert(l1.dwWidth == 640 && l1.dwHeight == 480 && l1.lPitch >= 640 * 4 && (l1.lPitch % 4) == 0);
    assert((l1.dwFlags & macky::DDSD_LPSURFACE) && (l1.ddsCaps.dwCaps & macky::DDSCAPS_BACKBUFFER));

    // Flip: the primary now shows the back buffer's memory, with the fill and the keyed blit in it.
    assert(l3.lpSurface == l1.lpSurface);
    const uint32_t pitch = static_cast<uint32_t>(l3.lPitch);
    auto px = [&](uint32_t x, uint32_t y) { return rd(l3.lpSurface + y * pitch + x * 4u); };
    assert(px(0, 0) == 0x00FF0000u && px(639, 479) == 0x00FF0000u); // color fill
    assert(px(10, 10) == 0x00FF0000u && px(11, 13) == 0x00FF0000u); // keyed-out half: still red
    assert(px(12, 10) == 0x000000FFu && px(13, 13) == 0x000000FFu); // copied half: blue
    assert(px(14, 10) == 0x00FF0000u);
    macky::DDCOLORKEY ck_out{};
    exec.ReadGuestBytes(kCkOut, &ck_out, sizeof(ck_out));
    assert(ck_out.dwColorSpaceLowValue == 0x00FF00FFu && ck_out.dwColorSpaceHighValue == 0x00FF00FFu);
    // The primary keeps its identity (front buffer caps, one back buffer) after the flip.
    macky::DDSURFACEDESC2 q{};
    exec.ReadGuestBytes(kDescQuery, &q, sizeof(q));
    assert((q.ddsCaps.dwCaps & macky::DDSCAPS_PRIMARYSURFACE) && (q.ddsCaps.dwCaps & macky::DDSCAPS_FRONTBUFFER));
    assert(q.dwBackBufferCount == 1 && q.dwWidth == 640);

    // Palette: SetEntries(10..13) over the creation table.
    for (uint32_t i = 0; i < 256; ++i) {
        macky::PALETTEENTRY e{};
        exec.ReadGuestBytes(kPalOut + i * 4u, &e, 4);
        if (i >= 10 && i < 14) assert(e.peRed == 0xAA && e.peGreen == 0xBB && e.peBlue == i - 10);
        else assert(e.peRed == static_cast<uint8_t>(i) && e.peGreen == static_cast<uint8_t>(255 - i) && e.peBlue == 7);
    }
    // Clipper
    assert(rd(kHwndOut) == 0x5678u);

    // Release returns the interface's remaining count. DD1 had two references (create + QI from DD7).
    assert(hr(c_rel_pal) == 0 && hr(c_rel_clip) == 0 && hr(c_rel_off) == 0);
    assert(hr(c_rel_back) == 0); // GetAttachedSurface's reference
    assert(hr(c_rel_prim) == 0 && hr(c_rel_dd7x) == 0 && hr(c_rel_dd7) == 0);
    assert(hr(c_rel_dd1a) == 1 && hr(c_rel_dd1b) == 0);
    std::cout << "[test_ddraw] " << a.calls
              << " guest COM calls stack-balanced (SetDisplayMode 3 vs 5 args), QI DD1<->DD7, flip chain + Lock/Blt/key/Flip, palette, clipper OK.\n";
}

// End to end on a real Metal device (headless): guest code builds a P8 flipping chain with a
// palette, fills the back buffer with index 1 and flips; the GPU frame must show palette entry 1.
// Then SetEntries changes entry 1 with no Blt and no Flip, and the next GPU frame must show the
// new colour without the surface being uploaded again (palette animation as on 8-bit hardware).
// The two host checks run inside the guest program through a test-only import ("Checkpoint").
bool TestDdrawPresenterEndToEnd() {
    macky::ddraw::DDrawPresenter presenter;
    if (!presenter.InitializeHeadless()) {
        std::cerr << "[test_ddraw] no Metal device: cannot run the DDrawPresenter end-to-end test\n";
        return false;
    }
    auto pe_bytes = BuildDdrawImportPe({"DirectDrawCreateEx", "Checkpoint"});
    constexpr uint32_t kIatCreateEx = 0x00403060u, kIatCheckpoint = 0x00403064u;
    macky::PeImage pe;
    assert(pe.LoadFromBytes(pe_bytes));
    macky::X86HybridExecutor exec;
    assert(exec.LoadPe(pe));
    macky::RegisterDDrawShims(exec);
    assert(macky::SetDDrawPresenter(exec, &presenter, macky::ddraw::ScalingMode::Nearest, macky::DDrawPresentTarget::Headless));

    constexpr uint32_t kW = 64, kH = 48;
    const macky::PALETTEENTRY kEntry1{0x12, 0x34, 0x56, 0}, kEntry1New{0xC8, 0x1E, 0x8C, 0};
    auto rgba = [](const macky::PALETTEENTRY& e) {
        return uint32_t{e.peRed} | (uint32_t{e.peGreen} << 8) | (uint32_t{e.peBlue} << 16) | 0xFF000000u;
    };
    std::vector<uint32_t> frames[2];
    uint64_t uploads_at[2] = {0, 0};
    int checkpoints = 0;
    // stdcall with no arguments (com::Method needs at least `this`): EAX = 0 when the read-back worked.
    exec.RegisterImportHandler("Checkpoint", [&](macky::HybridCpuState& cpu, macky::X86HybridExecutor&) -> bool {
        assert(checkpoints < 2);
        const macky::ddraw::PresenterStats& st = presenter.Stats();
        uploads_at[checkpoints] = st.zero_copy_binds + st.copy_uploads;
        const bool ok = presenter.PresentToTexture(kW, kH, macky::ddraw::ScalingMode::Nearest, frames[checkpoints]);
        ++checkpoints;
        cpu.regs[0] = ok ? 0u : 1u;
        return true;
    });

    const uint32_t D = exec.GuestAlloc(0x4000);
    assert(D != 0);
    const uint32_t pDD7 = D + 0x00, pPrimary = D + 0x04, pBack = D + 0x08, pPal = D + 0x0C;
    const uint32_t kIidDD7 = D + 0x500, kDescPrimary = D + 0x600, kCapsBack = D + 0x700, kFx = D + 0x780, kPalIn = D + 0x800,
                   kPalNew = D + 0xC00;
    const uint32_t kCode = D + 0x1000;

    const macky::DWORD iid_dd7[4] = {0x15E65EC0u, 0x11D23B9Cu, 0x60002FB9u, 0x5BEA9797u};
    exec.WriteGuestBytes(kIidDD7, iid_dd7, 16);
    macky::DDSURFACEDESC2 prim{};
    prim.dwSize = sizeof(prim);
    prim.dwFlags = macky::DDSD_CAPS | macky::DDSD_BACKBUFFERCOUNT;
    prim.ddsCaps.dwCaps = macky::DDSCAPS_PRIMARYSURFACE | macky::DDSCAPS_FLIP | macky::DDSCAPS_COMPLEX;
    prim.dwBackBufferCount = 1;
    exec.WriteGuestBytes(kDescPrimary, &prim, sizeof(prim));
    const macky::DDSCAPS2 back_caps{macky::DDSCAPS_BACKBUFFER, 0, 0, {0}};
    exec.WriteGuestBytes(kCapsBack, &back_caps, sizeof(back_caps));
    macky::DDBLTFX fx{};
    fx.dwSize = sizeof(fx);
    fx.dwFillColor = 1u; // palette index 1
    exec.WriteGuestBytes(kFx, &fx, sizeof(fx));
    for (uint32_t i = 0; i < 256; ++i) {
        const macky::PALETTEENTRY e = i == 1 ? kEntry1 : macky::PALETTEENTRY{static_cast<uint8_t>(i), 0, 0, 0};
        exec.WriteGuestBytes(kPalIn + i * 4u, &e, 4);
    }
    exec.WriteGuestBytes(kPalNew, &kEntry1New, 4);

    Asm a;
    a.hr_base = D + 0x100;
    a.delta_base = D + 0x300;
    const uint32_t c_create = a.Import(kIatCreateEx, {0, pDD7, kIidDD7, 0});
    const uint32_t c_coop = a.Com(pDD7, kDdSetCoop, {0x1234u, 0x11u});           // EXCLUSIVE | FULLSCREEN
    const uint32_t c_mode = a.Com(pDD7, kDdSetDisplayMode, {kW, kH, 8, 60, 0});  // 8-bit palettized mode
    const uint32_t c_prim = a.Com(pDD7, kDdCreateSurface, {kDescPrimary, pPrimary, 0});
    const uint32_t c_att = a.Com(pPrimary, kSGetAttached, {kCapsBack, pBack});
    const uint32_t c_pal = a.Com(pDD7, kDdCreatePalette, {0x44u, kPalIn, pPal, 0}); // DDPCAPS_8BIT | ALLOW256
    const uint32_t c_setpal = a.Com(pPrimary, kSSetPalette, {Mem(pPal)});
    const uint32_t c_fill = a.Com(pBack, kSBlt, {0, 0, 0, macky::DDBLT_COLORFILL | macky::DDBLT_WAIT, kFx});
    const uint32_t c_flip = a.Com(pPrimary, kSFlip, {0, 1}); // DDFLIP_WAIT
    const uint32_t c_chk1 = a.Import(kIatCheckpoint, {});
    const uint32_t c_entries = a.Com(pPal, kPalSetEntries, {0, 1, 1, kPalNew}); // entry 1 only, no Blt, no Flip
    const uint32_t c_chk2 = a.Import(kIatCheckpoint, {});
    const uint32_t c_rel_pal = a.Com(pPal, kRelease, {});
    const uint32_t c_rel_back = a.Com(pBack, kRelease, {});
    const uint32_t c_rel_prim = a.Com(pPrimary, kRelease, {});
    const uint32_t c_rel_dd = a.Com(pDD7, kRelease, {});
    a.u8(0x31); a.u8(0xC0); a.u8(0xC3); // xor eax, eax; ret
    assert(a.code.size() < 0x3000);
    exec.WriteGuestBytes(kCode, a.code.data(), a.code.size());
    uint8_t entry[7] = {0xB8, 0, 0, 0, 0, 0xFF, 0xE0};
    std::memcpy(entry + 1, &kCode, 4);
    exec.WriteGuestBytes(0x00401000u, entry, sizeof(entry));

    auto res = exec.RunFromEntry(2000000);
    if (!res.halted_cleanly) std::cerr << "[test_ddraw] presenter run: " << res.error << "\n";
    assert(res.halted_cleanly);

    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    for (uint32_t n = 0; n < a.calls; ++n) assert(rd(a.delta_base + n * 4u) == 0u);
    for (uint32_t n : {c_create, c_coop, c_mode, c_prim, c_att, c_pal, c_setpal, c_fill, c_flip, c_chk1, c_entries, c_chk2}) {
        if (rd(a.hr_base + n * 4u) != 0u) std::cerr << "[test_ddraw] presenter call " << n << " hr=0x" << std::hex << rd(a.hr_base + n * 4u) << std::dec << "\n";
        assert(rd(a.hr_base + n * 4u) == 0u);
    }
    assert(rd(a.hr_base + c_rel_pal * 4u) == 1u); // the primary still holds the palette
    assert(rd(a.hr_base + c_rel_back * 4u) == 0u && rd(a.hr_base + c_rel_prim * 4u) == 0u && rd(a.hr_base + c_rel_dd * 4u) == 0u);
    assert(checkpoints == 2);

    // After Flip: every pixel on the GPU is palette entry 1.
    assert(frames[0].size() == size_t{kW} * kH);
    for (uint32_t px : frames[0]) {
        if (px != rgba(kEntry1)) std::cerr << "[test_ddraw] after Flip: 0x" << std::hex << px << " want 0x" << rgba(kEntry1) << std::dec << "\n";
        assert(px == rgba(kEntry1));
    }
    // After SetEntries: the new colour, and the surface was not uploaded again.
    assert(frames[1].size() == size_t{kW} * kH);
    for (uint32_t px : frames[1]) {
        if (px != rgba(kEntry1New)) std::cerr << "[test_ddraw] after SetEntries: 0x" << std::hex << px << " want 0x" << rgba(kEntry1New) << std::dec << "\n";
        assert(px == rgba(kEntry1New));
    }
    assert(uploads_at[0] >= 1 && uploads_at[1] == uploads_at[0]);
    // Releasing the primary (refcount 0) freed its chain's guest memory: the presenter must
    // have dropped the surface and its bytesNoCopy wrappers before that, and refuse to present.
    assert(presenter.Stats().detaches == 1);
    assert(!presenter.HasBoundSurface());
    std::vector<uint32_t> after_release;
    assert(!presenter.PresentToTexture(kW, kH, macky::ddraw::ScalingMode::Nearest, after_release));
    assert(macky::SetDDrawPresenter(exec, nullptr)); // back to the CPU path
    std::cout << "[test_ddraw] DDrawPresenter end-to-end: P8 Flip on Metal shows entry 1, SetEntries animates it with "
              << uploads_at[0] << " upload(s) total; Release of the primary detached the presenter.\n";
    return true;
}

} // namespace

int main() {
    TestDdrawBridge();
    if (!TestDdrawPresenterEndToEnd()) return 1;
    return 0;
}
