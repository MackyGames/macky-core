// dinput8.dll bridge (src/x86_recomp/x86_dinput8.cpp) driven by real guest x86 code: every COM
// call goes through the guest vtable as a game would do it, and the stack pointer is measured
// around each call, so a wrong stdcall argument count shows up as a nonzero delta. Input comes
// from a DInputHostState written mid-run by a test import (TestInject), headless, without SDL_Init.

#include "macky/dinput8_types.hpp"
#include "macky/pe_loader.hpp"
#include "macky/x86_hybrid.hpp"

#include "../src/x86_recomp/x86_dinput8.hpp"

#include <cassert>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

namespace {

// Layouts (the header asserts them too; repeated here so this test fails loudly on its own).
static_assert(sizeof(macky::DI_GUID) == 16, "");
static_assert(sizeof(macky::DIDEVICEINSTANCEA) == 580, "");
static_assert(sizeof(macky::DIDEVCAPS) == 44, "");
static_assert(sizeof(macky::DIOBJECTDATAFORMAT) == 16, "");
static_assert(sizeof(macky::DIDATAFORMAT) == 24, "");
static_assert(sizeof(macky::DIDEVICEOBJECTDATA) == 20, "");
static_assert(sizeof(macky::DIPROPHEADER) == 16, "");
static_assert(sizeof(macky::DIPROPDWORD) == 20, "");
static_assert(sizeof(macky::DIPROPRANGE) == 24, "");
static_assert(sizeof(macky::DIMOUSESTATE) == 16, "");
static_assert(sizeof(macky::DIMOUSESTATE2) == 20, "");
static_assert(sizeof(macky::DIJOYSTATE) == 80, "");
static_assert(sizeof(macky::DIJOYSTATE2) == 272, "");
static_assert(offsetof(macky::DIDEVICEINSTANCEA, dwDevType) == 36, "");
static_assert(offsetof(macky::DIDEVICEINSTANCEA, guidFFDriver) == 560, "");
static_assert(offsetof(macky::DIJOYSTATE, rgdwPOV) == 32 && offsetof(macky::DIJOYSTATE, rgbButtons) == 48, "");

void WriteU16(std::vector<uint8_t>& buf, size_t off, uint16_t v) { std::memcpy(buf.data() + off, &v, 2); }
void WriteU32(std::vector<uint8_t>& buf, size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4); }

// PE32 whose entry point (.text, VA 0x00401000) is patched after LoadPe, importing `names` from
// DINPUT8.dll. The IAT slot of names[i] is at VA 0x00403060 + 4*i. (Same image as test_ddraw.)
std::vector<uint8_t> BuildImportPe(const std::vector<std::string>& names) {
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
    std::memcpy(pe.data() + 0x880, "DINPUT8.dll", 12);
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
    static constexpr uint32_t kMemArg = 0x80000000u; // push dword [addr] instead of an immediate
    void push(uint32_t v) {
        if (v & kMemArg) { u8(0xFF); u8(0x35); u32(v & ~kMemArg); }
        else { u8(0x68); u32(v); }
    }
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
        return Around(args, [&] { u8(0xFF); u8(0x15); u32(iat); });
    }
    uint32_t Com(uint32_t obj_slot, uint32_t slot, std::initializer_list<uint32_t> args) {
        return Around(args, [&] {
            u8(0xA1); u32(obj_slot);                         // mov eax, [obj_slot]
            u8(0x50);                                        // push eax (this)
            u8(0x8B); u8(0x08);                              // mov ecx, [eax]
            u8(0xFF); u8(0x91); u32(slot * 4u);              // call [ecx + slot*4]
        });
    }
};

// IDirectInput8A slots
constexpr uint32_t kRelease = 2, kDiCreateDevice = 3, kDiEnumDevices = 4, kDiGetDeviceStatus = 5;
// IDirectInputDevice8A slots
constexpr uint32_t kDGetCaps = 3, kDEnumObjects = 4, kDGetProp = 5, kDSetProp = 6, kDAcquire = 7, kDUnacquire = 8,
                   kDGetState = 9, kDGetData = 10, kDSetFormat = 11, kDSetCoop = 13, kDGetObjectInfo = 14,
                   kDGetInfo = 15, kDPoll = 25, kDCreateEffect = 18, kDBuildActionMap = 29;

constexpr uint8_t DIK_ESCAPE = 0x01, DIK_W = 0x11, DIK_SPACE = 0x39, DIK_LEFT = 0xCB;

void TestDInput8Bridge() {
    using namespace macky;
    auto pe_bytes = BuildImportPe({"DirectInput8Create", "TestInject"});
    constexpr uint32_t kIatCreate = 0x00403060u, kIatInject = 0x00403064u;
    PeImage pe;
    assert(pe.LoadFromBytes(pe_bytes));
    X86HybridExecutor exec;
    assert(exec.LoadPe(pe));

    DInputHostState host;
    host.joystick_connected = true; // enumerated and creatable from the start
    RegisterDInput8Shims(exec, &host);

    // Mid-run input: what a frame of SDL events would have produced after Acquire.
    int inject_calls = 0;
    exec.RegisterImportHandler("TestInject", [&host, &inject_calls](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        ++inject_calls;
        host.SetKey(DIK_W, true);
        host.SetKey(DIK_SPACE, true);
        host.SetKey(DIK_ESCAPE, true);
        host.SetKey(DIK_ESCAPE, false); // a tap shorter than a frame: lost by GetDeviceState, kept by GetDeviceData
        host.SetKey(DIK_LEFT, true);
        host.AddMouseMotion(5, -3, 120);
        host.AddMouseMotion(2, 1, 0);
        host.SetMouseButton(0, true);
        host.SetMouseButton(4, true);
        {
            std::lock_guard<std::mutex> lock(host.mutex);
            host.joy_axes[0] = 32767;  // X full right
            host.joy_axes[1] = -32768; // Y full up
            host.joy_axes[2] = 0;      // Z centred
            host.joy_axes[3] = 16384;  // Rx half right
            host.joy_axes[5] = 32767;  // Rz: the 360 layout has no Rz, must stay 0
            host.joy_pov[0] = 9000;
            host.joy_buttons[0] = 0x80;
            host.joy_buttons[9] = 0x80;
            host.joy_buttons[12] = 0x80; // beyond the 10 buttons of the layout: must stay 0
        }
        cpu.regs[0] = 0;
        return true; // stdcall, no arguments
    });

    const uint32_t D = exec.GuestAlloc(0x10000);
    assert(D != 0);
    // Interface pointers
    const uint32_t pDI = D + 0x00, pKbd = D + 0x04, pMouse = D + 0x08, pJoy = D + 0x0C, pDIw = D + 0x10, pDIold = D + 0x14,
                   pBad = D + 0x18, pEff = D + 0x1C;
    // GUIDs
    const uint32_t gIidA = D + 0x40, gIidW = D + 0x50, gKbd = D + 0x60, gMouse = D + 0x70, gJoy = D + 0x80, gKey = D + 0x90,
                   gX = D + 0xA0, gY = D + 0xB0, gZ = D + 0xC0, gRx = D + 0xD0, gRy = D + 0xE0, gRz = D + 0xF0,
                   gSlider = D + 0x100, gPov = D + 0x110, gBogus = D + 0x120;
    // Results
    const uint32_t kHr = D + 0x200, kDelta = D + 0x400;
    // Inputs / outputs
    const uint32_t kEnumAll = D + 0x600, kEnumKbd = D + 0x680, kEnumPad = D + 0x6C0, kEnumObj = D + 0x700;
    const uint32_t kPropBuf = D + 0x780, kPropRange = D + 0x7A0, kPropRangeOut = D + 0x7C0, kPropDead = D + 0x7E0;
    const uint32_t kCaps = D + 0x800, kInfo = D + 0x840, kObjInfo = D + 0xAA0;
    const uint32_t kKbdState = D + 0xC00, kKbdState2 = D + 0xD00, kMouseState = D + 0xE00, kMouseState2 = D + 0xE20,
                   kJoyState = D + 0xE40, kJoyEarly = D + 0xEA0, kData = D + 0xF00, kDataCount = D + 0xFF0;
    const uint32_t kDfKbd = D + 0x1000, kDfMouse = D + 0x1020, kDfJoy = D + 0x1040;
    const uint32_t kOdfKbd = D + 0x1100, kOdfMouse = D + 0x2100, kOdfJoy = D + 0x2200;
    const uint32_t kCbDev = D + 0x2600, kCbObj = D + 0x2680, kCode = D + 0x3000;

    auto put_guid = [&](uint32_t va, const DI_GUID& g) { exec.WriteGuestBytes(va, &g, sizeof(g)); };
    put_guid(gIidA, IID_IDirectInput8A);
    put_guid(gIidW, IID_IDirectInput8W);
    put_guid(gKbd, GUID_SysKeyboard);
    put_guid(gMouse, GUID_SysMouse);
    put_guid(gJoy, GUID_Joystick);
    put_guid(gKey, GUID_Key);
    put_guid(gX, GUID_XAxis);
    put_guid(gY, GUID_YAxis);
    put_guid(gZ, GUID_ZAxis);
    put_guid(gRx, GUID_RxAxis);
    put_guid(gRy, GUID_RyAxis);
    put_guid(gRz, GUID_RzAxis);
    put_guid(gSlider, GUID_Slider);
    put_guid(gPov, GUID_POV);
    put_guid(gBogus, DI_GUID{0x12345678u, 1, 2, {3, 4, 5, 6, 7, 8, 9, 10}});

    // c_dfDIKeyboard, c_dfDIMouse2 and c_dfDIJoystick as dinput8.lib defines them.
    auto put_odf = [&](uint32_t va, uint32_t pguid, uint32_t ofs, uint32_t type, uint32_t flags) {
        const DIOBJECTDATAFORMAT o{pguid, ofs, type, flags};
        exec.WriteGuestBytes(va, &o, sizeof(o));
    };
    for (uint32_t i = 0; i < 256; ++i) put_odf(kOdfKbd + i * 16, gKey, i, DIDFT_OPTIONAL | DIDFT_BUTTON | DIDFT_MAKEINSTANCE(i), 0);
    const DIDATAFORMAT df_kbd{24, 16, DIDF_RELAXIS, 256, 256, kOdfKbd};
    exec.WriteGuestBytes(kDfKbd, &df_kbd, sizeof(df_kbd));

    put_odf(kOdfMouse + 0, gX, 0, DIDFT_AXIS | DIDFT_ANYINSTANCE, 0);
    put_odf(kOdfMouse + 16, gY, 4, DIDFT_AXIS | DIDFT_ANYINSTANCE, 0);
    put_odf(kOdfMouse + 32, gZ, 8, DIDFT_OPTIONAL | DIDFT_AXIS | DIDFT_ANYINSTANCE, 0);
    for (uint32_t i = 0; i < 8; ++i) {
        put_odf(kOdfMouse + 48 + i * 16, 0, 12 + i, (i == 0 ? 0u : DIDFT_OPTIONAL) | DIDFT_BUTTON | DIDFT_ANYINSTANCE, 0);
    }
    const DIDATAFORMAT df_mouse{24, 16, DIDF_RELAXIS, 20, 11, kOdfMouse};
    exec.WriteGuestBytes(kDfMouse, &df_mouse, sizeof(df_mouse));

    const uint32_t axis_any = DIDFT_OPTIONAL | DIDFT_AXIS | DIDFT_ANYINSTANCE;
    const uint32_t axis_guids[6] = {gX, gY, gZ, gRx, gRy, gRz};
    uint32_t n = 0;
    for (uint32_t i = 0; i < 6; ++i) put_odf(kOdfJoy + 16 * n++, axis_guids[i], i * 4, axis_any, DIDOI_ASPECTPOSITION);
    put_odf(kOdfJoy + 16 * n++, gSlider, 24, axis_any, DIDOI_ASPECTPOSITION);
    put_odf(kOdfJoy + 16 * n++, gSlider, 28, axis_any, DIDOI_ASPECTPOSITION);
    for (uint32_t i = 0; i < 4; ++i) put_odf(kOdfJoy + 16 * n++, gPov, 32 + i * 4, DIDFT_OPTIONAL | DIDFT_POV | DIDFT_ANYINSTANCE, 0);
    for (uint32_t i = 0; i < 32; ++i) put_odf(kOdfJoy + 16 * n++, 0, 48 + i, DIDFT_OPTIONAL | DIDFT_BUTTON | DIDFT_ANYINSTANCE, 0);
    assert(n == 44);
    const DIDATAFORMAT df_joy{24, 16, DIDF_ABSAXIS, 80, 44, kOdfJoy};
    exec.WriteGuestBytes(kDfJoy, &df_joy, sizeof(df_joy));

    // Properties
    const DIPROPDWORD prop_buf{{20, 16, 0, DIPH_DEVICE}, 16};
    exec.WriteGuestBytes(kPropBuf, &prop_buf, sizeof(prop_buf));
    const DIPROPRANGE prop_range{{24, 16, 0, DIPH_DEVICE}, -1000, 1000};
    exec.WriteGuestBytes(kPropRange, &prop_range, sizeof(prop_range));
    const DIPROPRANGE prop_range_out{{24, 16, 12, DIPH_BYOFFSET}, 0, 0}; // Rx by its c_dfDIJoystick offset
    exec.WriteGuestBytes(kPropRangeOut, &prop_range_out, sizeof(prop_range_out));
    const DIPROPDWORD prop_dead{{20, 16, 16, DIPH_BYOFFSET}, 2000}; // Ry deadzone 20 %
    exec.WriteGuestBytes(kPropDead, &prop_dead, sizeof(prop_dead));
    exec.WriteGuestU32(kCaps, sizeof(DIDEVCAPS));
    exec.WriteGuestU32(kInfo, sizeof(DIDEVICEINSTANCEA));
    exec.WriteGuestU32(kObjInfo, sizeof(DIDEVICEOBJECTINSTANCEA));
    exec.WriteGuestU32(kDataCount, 8);

    // Device enumeration callback: BOOL CALLBACK cb(LPCDIDEVICEINSTANCEA, LPVOID ctx).
    // ctx = {count, (dwDevType, guidInstance.Data1)[]}; returns DIENUM_CONTINUE.
    const uint8_t cb_dev[] = {
        0x8B, 0x44, 0x24, 0x08,       // mov eax, [esp+8]   ctx
        0x8B, 0x08,                   // mov ecx, [eax]     count
        0x8B, 0x54, 0x24, 0x04,       // mov edx, [esp+4]   lpddi
        0x53,                         // push ebx
        0x8B, 0x5A, 0x24,             // mov ebx, [edx+36]  dwDevType
        0x89, 0x5C, 0xC8, 0x04,       // mov [eax+ecx*8+4], ebx
        0x8B, 0x5A, 0x04,             // mov ebx, [edx+4]   guidInstance.Data1
        0x89, 0x5C, 0xC8, 0x08,       // mov [eax+ecx*8+8], ebx
        0x5B,                         // pop ebx
        0xFF, 0x00,                   // inc dword [eax]
        0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
        0xC2, 0x08, 0x00,             // ret 8
    };
    exec.WriteGuestBytes(kCbDev, cb_dev, sizeof(cb_dev));
    // Object enumeration callback: counts objects, returns DIENUM_CONTINUE.
    const uint8_t cb_obj[] = {
        0x8B, 0x44, 0x24, 0x08,       // mov eax, [esp+8]
        0xFF, 0x00,                   // inc dword [eax]
        0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
        0xC2, 0x08, 0x00,             // ret 8
    };
    exec.WriteGuestBytes(kCbObj, cb_obj, sizeof(cb_obj));

    constexpr uint32_t kHinst = 0x00400000u, kHwnd = 0x1234u;
    Asm a;
    a.hr_base = kHr;
    a.delta_base = kDelta;
    // DirectInput8Create: wrong interface / old version first, then the real one.
    const uint32_t c_create_w = a.Import(kIatCreate, {kHinst, 0x0800, gIidW, pDIw, 0});
    const uint32_t c_create_old = a.Import(kIatCreate, {kHinst, 0x0700, gIidA, pDIold, 0});
    const uint32_t c_create = a.Import(kIatCreate, {kHinst, 0x0800, gIidA, pDI, 0});
    const uint32_t c_enum_all = a.Com(pDI, kDiEnumDevices, {DI8DEVCLASS_ALL, kCbDev, kEnumAll, DIEDFL_ATTACHEDONLY});
    const uint32_t c_enum_kbd = a.Com(pDI, kDiEnumDevices, {DI8DEVCLASS_KEYBOARD, kCbDev, kEnumKbd, DIEDFL_ATTACHEDONLY});
    const uint32_t c_enum_pad = a.Com(pDI, kDiEnumDevices, {DI8DEVTYPE_GAMEPAD, kCbDev, kEnumPad, DIEDFL_ATTACHEDONLY});
    const uint32_t c_status = a.Com(pDI, kDiGetDeviceStatus, {gJoy});
    const uint32_t c_bad = a.Com(pDI, kDiCreateDevice, {gBogus, pBad, 0});
    const uint32_t c_cd_kbd = a.Com(pDI, kDiCreateDevice, {gKbd, pKbd, 0});
    const uint32_t c_cd_mouse = a.Com(pDI, kDiCreateDevice, {gMouse, pMouse, 0});
    const uint32_t c_cd_joy = a.Com(pDI, kDiCreateDevice, {gJoy, pJoy, 0});
    // Keyboard: buffered (16 entries).
    const uint32_t c_acq_nofmt = a.Com(pKbd, kDAcquire, {});
    const uint32_t c_fmt_kbd = a.Com(pKbd, kDSetFormat, {kDfKbd});
    const uint32_t c_coop_kbd = a.Com(pKbd, kDSetCoop, {kHwnd, DISCL_NONEXCLUSIVE | DISCL_FOREGROUND});
    const uint32_t c_coop_kbd_bad = a.Com(pKbd, kDSetCoop, {kHwnd, DISCL_EXCLUSIVE | DISCL_BACKGROUND});
    const uint32_t c_buf_kbd = a.Com(pKbd, kDSetProp, {DIPROP_BUFFERSIZE, kPropBuf});
    const uint32_t c_acq_kbd = a.Com(pKbd, kDAcquire, {});
    const uint32_t c_acq_kbd2 = a.Com(pKbd, kDAcquire, {});
    // Mouse
    const uint32_t c_fmt_mouse = a.Com(pMouse, kDSetFormat, {kDfMouse});
    const uint32_t c_coop_mouse = a.Com(pMouse, kDSetCoop, {kHwnd, DISCL_EXCLUSIVE | DISCL_FOREGROUND});
    const uint32_t c_acq_mouse = a.Com(pMouse, kDAcquire, {});
    // Joystick: range -1000..1000 on every axis, 20 % deadzone on Ry.
    const uint32_t c_fmt_joy = a.Com(pJoy, kDSetFormat, {kDfJoy});
    const uint32_t c_coop_joy = a.Com(pJoy, kDSetCoop, {kHwnd, DISCL_EXCLUSIVE | DISCL_FOREGROUND});
    const uint32_t c_range = a.Com(pJoy, kDSetProp, {DIPROP_RANGE, kPropRange});
    const uint32_t c_dead = a.Com(pJoy, kDSetProp, {DIPROP_DEADZONE, kPropDead});
    const uint32_t c_range_get = a.Com(pJoy, kDGetProp, {DIPROP_RANGE, kPropRangeOut});
    const uint32_t c_caps = a.Com(pJoy, kDGetCaps, {kCaps});
    const uint32_t c_info = a.Com(pJoy, kDGetInfo, {kInfo});
    const uint32_t c_objinfo = a.Com(pJoy, kDGetObjectInfo, {kObjInfo, 32, DIPH_BYOFFSET}); // the hat
    const uint32_t c_enum_obj = a.Com(pJoy, kDEnumObjects, {kCbObj, kEnumObj, DIDFT_ALL});
    const uint32_t c_enum_axes = a.Com(pJoy, kDEnumObjects, {kCbObj, kEnumObj + 4, DIDFT_AXIS});
    const uint32_t c_state_early = a.Com(pJoy, kDGetState, {80, kJoyEarly}); // not acquired yet
    const uint32_t c_eff = a.Com(pJoy, kDCreateEffect, {gX, 0, pEff, 0});
    const uint32_t c_amap = a.Com(pJoy, kDBuildActionMap, {0, 0, 0});
    const uint32_t c_acq_joy = a.Com(pJoy, kDAcquire, {});
    // One frame of host input, then the game's per-frame reads.
    const uint32_t c_inject = a.Import(kIatInject, {});
    const uint32_t c_poll_kbd = a.Com(pKbd, kDPoll, {});
    const uint32_t c_poll_mouse = a.Com(pMouse, kDPoll, {});
    const uint32_t c_poll_joy = a.Com(pJoy, kDPoll, {});
    const uint32_t c_st_kbd = a.Com(pKbd, kDGetState, {256, kKbdState});
    const uint32_t c_st_kbd_bad = a.Com(pKbd, kDGetState, {255, kKbdState2});
    const uint32_t c_data_kbd = a.Com(pKbd, kDGetData, {sizeof(DIDEVICEOBJECTDATA), kData, kDataCount, 0});
    const uint32_t c_st_mouse = a.Com(pMouse, kDGetState, {20, kMouseState});
    const uint32_t c_st_mouse2 = a.Com(pMouse, kDGetState, {20, kMouseState2});
    const uint32_t c_data_mouse = a.Com(pMouse, kDGetData, {sizeof(DIDEVICEOBJECTDATA), kData, kDataCount, 0}); // not buffered
    const uint32_t c_st_joy = a.Com(pJoy, kDGetState, {80, kJoyState});
    const uint32_t c_unacq_kbd = a.Com(pKbd, kDUnacquire, {});
    const uint32_t c_st_kbd_unacq = a.Com(pKbd, kDGetState, {256, kKbdState2});
    const uint32_t c_rel_kbd = a.Com(pKbd, kRelease, {});
    const uint32_t c_rel_mouse = a.Com(pMouse, kRelease, {});
    const uint32_t c_rel_joy = a.Com(pJoy, kRelease, {});
    const uint32_t c_rel_di = a.Com(pDI, kRelease, {});
    a.u8(0x31); a.u8(0xC0); a.u8(0xC3); // xor eax, eax; ret
    assert(a.code.size() < 0x8000);
    exec.WriteGuestBytes(kCode, a.code.data(), a.code.size());
    uint8_t entry[7] = {0xB8, 0, 0, 0, 0, 0xFF, 0xE0}; // mov eax, kCode; jmp eax
    std::memcpy(entry + 1, &kCode, 4);
    exec.WriteGuestBytes(0x00401000u, entry, sizeof(entry));

    auto res = exec.RunFromEntry(4000000);
    if (!res.halted_cleanly) std::cerr << "[test_dinput8] run: " << res.error << "\n";
    assert(res.halted_cleanly);
    assert(inject_calls == 1);

    auto rd = [&](uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; };
    auto hr = [&](uint32_t i) { return rd(kHr + i * 4u); };
    for (uint32_t i = 0; i < a.calls; ++i) {
        if (rd(kDelta + i * 4u) != 0u) std::cerr << "[test_dinput8] call " << i << " left ESP off by " << static_cast<int32_t>(rd(kDelta + i * 4u)) << "\n";
        assert(rd(kDelta + i * 4u) == 0u);
    }
    for (uint32_t i : {c_create, c_enum_all, c_enum_kbd, c_enum_pad, c_status, c_cd_kbd, c_cd_mouse, c_cd_joy, c_fmt_kbd,
                       c_coop_kbd, c_buf_kbd, c_acq_kbd, c_fmt_mouse, c_coop_mouse, c_acq_mouse, c_fmt_joy, c_coop_joy, c_range,
                       c_dead, c_range_get, c_caps, c_info, c_objinfo, c_enum_obj, c_enum_axes, c_acq_joy, c_inject, c_poll_joy,
                       c_st_kbd, c_data_kbd, c_st_mouse, c_st_mouse2, c_st_joy, c_unacq_kbd}) {
        if (hr(i) != 0u) std::cerr << "[test_dinput8] call " << i << " hr=0x" << std::hex << hr(i) << std::dec << "\n";
        assert(hr(i) == DI_OK);
    }
    assert(hr(c_create_w) == DIERR_NOINTERFACE && rd(pDIw) == 0);
    assert(hr(c_create_old) == DIERR_OLDDIRECTINPUTVERSION && rd(pDIold) == 0);
    assert(hr(c_bad) == DIERR_DEVICENOTREG && rd(pBad) == 0);
    assert(hr(c_acq_nofmt) == DIERR_INVALIDPARAM);
    assert(hr(c_coop_kbd_bad) == DIERR_UNSUPPORTED);
    assert(hr(c_acq_kbd2) == DI_NOEFFECT);
    assert(hr(c_state_early) == DIERR_NOTACQUIRED);
    assert(hr(c_eff) == DIERR_UNSUPPORTED && rd(pEff) == 0);
    assert(hr(c_amap) == DIERR_UNSUPPORTED);
    assert(hr(c_poll_kbd) == DI_NOEFFECT && hr(c_poll_mouse) == DI_NOEFFECT);
    assert(hr(c_st_kbd_bad) == DIERR_INVALIDPARAM);
    assert(hr(c_data_mouse) == DIERR_NOTBUFFERED);
    assert(hr(c_st_kbd_unacq) == DIERR_NOTACQUIRED);

    // EnumDevices: mouse, keyboard, controller; class and type filters.
    assert(rd(kEnumAll) == 3);
    assert(rd(kEnumAll + 4) == 0x212u && rd(kEnumAll + 8) == GUID_SysMouse.Data1);
    assert(rd(kEnumAll + 12) == 0x413u && rd(kEnumAll + 16) == GUID_SysKeyboard.Data1);
    assert(rd(kEnumAll + 20) == 0x10215u);
    assert(rd(kEnumKbd) == 1 && rd(kEnumKbd + 4) == 0x413u);
    assert(rd(kEnumPad) == 1 && rd(kEnumPad + 4) == 0x10215u);

    // Interface pointers are distinct guest objects.
    assert(rd(pDI) && rd(pKbd) && rd(pMouse) && rd(pJoy));
    assert(rd(pKbd) != rd(pMouse) && rd(pMouse) != rd(pJoy));

    // Keyboard state: held keys at their DIK offsets; the Escape tap is not held any more.
    uint8_t keys[256];
    exec.ReadGuestBytes(kKbdState, keys, sizeof(keys));
    for (uint32_t k = 0; k < 256; ++k) {
        const bool down = k == DIK_W || k == DIK_SPACE || k == DIK_LEFT;
        assert(keys[k] == (down ? 0x80 : 0x00));
    }
    // Keyboard buffer: the five transitions in order, Escape tap included, rising sequence numbers.
    assert(rd(kDataCount) == 5);
    DIDEVICEOBJECTDATA ev[5];
    exec.ReadGuestBytes(kData, ev, sizeof(ev));
    const uint32_t want_ofs[5] = {DIK_W, DIK_SPACE, DIK_ESCAPE, DIK_ESCAPE, DIK_LEFT};
    const uint32_t want_dat[5] = {0x80, 0x80, 0x80, 0x00, 0x80};
    for (int i = 0; i < 5; ++i) {
        assert(ev[i].dwOfs == want_ofs[i] && ev[i].dwData == want_dat[i]);
        if (i) assert(ev[i].dwSequence > ev[i - 1].dwSequence);
    }

    // Mouse: relative deltas since Acquire, then zero on the next read; buttons 0 and 4.
    DIMOUSESTATE2 m{}, m2{};
    exec.ReadGuestBytes(kMouseState, &m, sizeof(m));
    exec.ReadGuestBytes(kMouseState2, &m2, sizeof(m2));
    assert(m.lX == 7 && m.lY == -2 && m.lZ == 120);
    assert(m.rgbButtons[0] == 0x80 && m.rgbButtons[4] == 0x80 && m.rgbButtons[1] == 0 && m.rgbButtons[7] == 0);
    assert(m2.lX == 0 && m2.lY == 0 && m2.lZ == 0 && m2.rgbButtons[0] == 0x80);

    // Joystick: axes in -1000..1000, hat at 90 degrees, unmapped hats centred, buttons 0 and 9.
    DIJOYSTATE j{};
    exec.ReadGuestBytes(kJoyState, &j, sizeof(j));
    assert(j.lX == 1000 && j.lY == -1000 && j.lZ == 0 && j.lRx == 500 && j.lRy == 0);
    assert(j.lRz == 0 && j.rglSlider[0] == 0 && j.rglSlider[1] == 0);
    assert(j.rgdwPOV[0] == 9000 && j.rgdwPOV[1] == DI_POV_CENTERED && j.rgdwPOV[2] == DI_POV_CENTERED && j.rgdwPOV[3] == DI_POV_CENTERED);
    for (int b = 0; b < 32; ++b) assert(j.rgbButtons[b] == ((b == 0 || b == 9) ? 0x80 : 0x00));

    // Properties, capabilities, identity, objects.
    DIPROPRANGE range_out{};
    exec.ReadGuestBytes(kPropRangeOut, &range_out, sizeof(range_out));
    assert(range_out.lMin == -1000 && range_out.lMax == 1000);
    DIDEVCAPS caps{};
    exec.ReadGuestBytes(kCaps, &caps, sizeof(caps));
    assert(caps.dwSize == 44 && caps.dwDevType == 0x10215u && caps.dwAxes == 5 && caps.dwButtons == 10 && caps.dwPOVs == 1);
    assert(caps.dwFlags & DIDC_ATTACHED);
    DIDEVICEINSTANCEA info{};
    exec.ReadGuestBytes(kInfo, &info, sizeof(info));
    assert(info.dwDevType == 0x10215u && info.guidProduct.Data1 == 0x028E045Eu);
    assert(std::string(info.tszProductName) == "Controller (XBOX 360 For Windows)");
    DIDEVICEOBJECTINSTANCEA oi{};
    exec.ReadGuestBytes(kObjInfo, &oi, sizeof(oi));
    assert(oi.guidType == GUID_POV && oi.dwOfs == 32 && (oi.dwType & DIDFT_POV));
    assert(rd(kEnumObj) == 16);    // 5 axes + hat + 10 buttons
    assert(rd(kEnumObj + 4) == 5); // axes only

    // Release returns the remaining count.
    assert(hr(c_rel_kbd) == 0 && hr(c_rel_mouse) == 0 && hr(c_rel_joy) == 0 && hr(c_rel_di) == 0);

    std::cout << "[test_dinput8] " << a.calls
              << " guest COM calls stack-balanced; EnumDevices, keyboard state + buffer, mouse deltas, joystick range/hat/buttons OK.\n";
}

void TestScancodeMap() {
    // A few anchors of the SDL_Scancode -> DIK table.
    assert(macky::DikFromSdlScancode(4) == 0x1E);   // A
    assert(macky::DikFromSdlScancode(26) == 0x11);  // W
    assert(macky::DikFromSdlScancode(41) == 0x01);  // Escape
    assert(macky::DikFromSdlScancode(44) == 0x39);  // Space
    assert(macky::DikFromSdlScancode(80) == 0xCB);  // Left
    assert(macky::DikFromSdlScancode(88) == 0x9C);  // KP Enter
    assert(macky::DikFromSdlScancode(227) == 0xDB); // Left Command -> DIK_LWIN
    assert(macky::DikFromSdlScancode(0) == 0);
}

} // namespace

int main() {
    TestScancodeMap();
    TestDInput8Bridge();
    return 0;
}
