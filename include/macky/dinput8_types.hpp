#pragma once

// DirectInput 8 guest-side types (32-bit Win32 layout) and the host input state the dinput8.dll
// shim reads (src/x86_recomp/x86_dinput8.cpp).
//
// Every struct mirrors dinput.h (DirectX 8 SDK, DIRECTINPUT_VERSION 0x0800) byte for byte: guest
// pointers are uint32_t, never host pointers. Values checked against dinput.h and Wine
// include/dinput.h.

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace macky {

// ---- Structures -------------------------------------------------------------------------------

struct DI_GUID {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t Data4[8];
};
static_assert(sizeof(DI_GUID) == 16, "GUID is 16 bytes");

constexpr bool operator==(const DI_GUID& a, const DI_GUID& b) {
    if (a.Data1 != b.Data1 || a.Data2 != b.Data2 || a.Data3 != b.Data3) return false;
    for (int i = 0; i < 8; ++i) {
        if (a.Data4[i] != b.Data4[i]) return false;
    }
    return true;
}
constexpr bool operator!=(const DI_GUID& a, const DI_GUID& b) { return !(a == b); }

struct DIDEVICEINSTANCEA {
    uint32_t dwSize;
    DI_GUID guidInstance;
    DI_GUID guidProduct;
    uint32_t dwDevType;
    char tszInstanceName[260];
    char tszProductName[260];
    DI_GUID guidFFDriver;
    uint16_t wUsagePage;
    uint16_t wUsage;
};
static_assert(sizeof(DIDEVICEINSTANCEA) == 580, "DIDEVICEINSTANCEA is 580 bytes");
constexpr uint32_t kDIDEVICEINSTANCEA_DX3_Size = 560; // up to tszProductName

struct DIDEVICEOBJECTINSTANCEA {
    uint32_t dwSize;
    DI_GUID guidType;
    uint32_t dwOfs;
    uint32_t dwType;
    uint32_t dwFlags;
    char tszName[260];
    uint32_t dwFFMaxForce;
    uint32_t dwFFForceResolution;
    uint16_t wCollectionNumber;
    uint16_t wDesignatorIndex;
    uint16_t wUsagePage;
    uint16_t wUsage;
    uint32_t dwDimension;
    uint16_t wExponent;
    uint16_t wReportId;
};
static_assert(sizeof(DIDEVICEOBJECTINSTANCEA) == 316, "DIDEVICEOBJECTINSTANCEA is 316 bytes");
constexpr uint32_t kDIDEVICEOBJECTINSTANCEA_DX3_Size = 292; // up to tszName

struct DIDEVCAPS {
    uint32_t dwSize;
    uint32_t dwFlags;
    uint32_t dwDevType;
    uint32_t dwAxes;
    uint32_t dwButtons;
    uint32_t dwPOVs;
    uint32_t dwFFSamplePeriod;
    uint32_t dwFFMinTimeResolution;
    uint32_t dwFirmwareRevision;
    uint32_t dwHardwareRevision;
    uint32_t dwFFDriverVersion;
};
static_assert(sizeof(DIDEVCAPS) == 44, "DIDEVCAPS is 44 bytes");
constexpr uint32_t kDIDEVCAPS_DX3_Size = 24; // up to dwPOVs

struct DIOBJECTDATAFORMAT {
    uint32_t pguid; // guest const GUID*, may be 0
    uint32_t dwOfs;
    uint32_t dwType;
    uint32_t dwFlags;
};
static_assert(sizeof(DIOBJECTDATAFORMAT) == 16, "DIOBJECTDATAFORMAT is 16 bytes");

struct DIDATAFORMAT {
    uint32_t dwSize;    // sizeof(DIDATAFORMAT)
    uint32_t dwObjSize; // sizeof(DIOBJECTDATAFORMAT)
    uint32_t dwFlags;   // DIDF_ABSAXIS / DIDF_RELAXIS
    uint32_t dwDataSize;
    uint32_t dwNumObjs;
    uint32_t rgodf; // guest DIOBJECTDATAFORMAT*
};
static_assert(sizeof(DIDATAFORMAT) == 24, "DIDATAFORMAT is 24 bytes");

struct DIDEVICEOBJECTDATA {
    uint32_t dwOfs;
    uint32_t dwData;
    uint32_t dwTimeStamp;
    uint32_t dwSequence;
    uint32_t uAppData; // UINT_PTR on 32-bit
};
static_assert(sizeof(DIDEVICEOBJECTDATA) == 20, "DIDEVICEOBJECTDATA is 20 bytes");
constexpr uint32_t kDIDEVICEOBJECTDATA_DX3_Size = 16; // no uAppData

struct DIPROPHEADER {
    uint32_t dwSize;
    uint32_t dwHeaderSize;
    uint32_t dwObj;
    uint32_t dwHow;
};
static_assert(sizeof(DIPROPHEADER) == 16, "DIPROPHEADER is 16 bytes");

struct DIPROPDWORD {
    DIPROPHEADER diph;
    uint32_t dwData;
};
static_assert(sizeof(DIPROPDWORD) == 20, "DIPROPDWORD is 20 bytes");

struct DIPROPRANGE {
    DIPROPHEADER diph;
    int32_t lMin;
    int32_t lMax;
};
static_assert(sizeof(DIPROPRANGE) == 24, "DIPROPRANGE is 24 bytes");

struct DIMOUSESTATE {
    int32_t lX;
    int32_t lY;
    int32_t lZ;
    uint8_t rgbButtons[4];
};
static_assert(sizeof(DIMOUSESTATE) == 16, "DIMOUSESTATE is 16 bytes");

struct DIMOUSESTATE2 {
    int32_t lX;
    int32_t lY;
    int32_t lZ;
    uint8_t rgbButtons[8];
};
static_assert(sizeof(DIMOUSESTATE2) == 20, "DIMOUSESTATE2 is 20 bytes");

struct DIJOYSTATE {
    int32_t lX;
    int32_t lY;
    int32_t lZ;
    int32_t lRx;
    int32_t lRy;
    int32_t lRz;
    int32_t rglSlider[2];
    uint32_t rgdwPOV[4];
    uint8_t rgbButtons[32];
};
static_assert(sizeof(DIJOYSTATE) == 80, "DIJOYSTATE is 80 bytes");

struct DIJOYSTATE2 {
    int32_t lX;
    int32_t lY;
    int32_t lZ;
    int32_t lRx;
    int32_t lRy;
    int32_t lRz;
    int32_t rglSlider[2];
    uint32_t rgdwPOV[4];
    uint8_t rgbButtons[128];
    int32_t lVX, lVY, lVZ, lVRx, lVRy, lVRz;
    int32_t rglVSlider[2];
    int32_t lAX, lAY, lAZ, lARx, lARy, lARz;
    int32_t rglASlider[2];
    int32_t lFX, lFY, lFZ, lFRx, lFRy, lFRz;
    int32_t rglFSlider[2];
};
static_assert(sizeof(DIJOYSTATE2) == 272, "DIJOYSTATE2 is 272 bytes");

// ---- HRESULTs ---------------------------------------------------------------------------------

inline constexpr uint32_t DI_OK = 0x00000000u;
inline constexpr uint32_t DI_FALSE = 0x00000001u; // S_FALSE
inline constexpr uint32_t DI_NOEFFECT = 0x00000001u;
inline constexpr uint32_t DI_NOTATTACHED = 0x00000001u;
inline constexpr uint32_t DI_BUFFEROVERFLOW = 0x00000001u;
inline constexpr uint32_t DI_PROPNOEFFECT = 0x00000001u;
inline constexpr uint32_t DI_POLLEDDEVICE = 0x00000002u;

inline constexpr uint32_t DIERR_OLDDIRECTINPUTVERSION = 0x8007047Eu;  // ERROR_OLD_WIN_VERSION
inline constexpr uint32_t DIERR_BETADIRECTINPUTVERSION = 0x80070481u; // ERROR_RMODE_APP
inline constexpr uint32_t DIERR_INVALIDPARAM = 0x80070057u;           // E_INVALIDARG
inline constexpr uint32_t DIERR_NOTACQUIRED = 0x8007000Cu;            // ERROR_INVALID_ACCESS
inline constexpr uint32_t DIERR_UNSUPPORTED = 0x80004001u;            // E_NOTIMPL
inline constexpr uint32_t DIERR_OBJECTNOTFOUND = 0x80070002u;         // ERROR_FILE_NOT_FOUND
inline constexpr uint32_t DIERR_NOTFOUND = 0x80070002u;
inline constexpr uint32_t DIERR_DEVICENOTREG = 0x80040154u;           // REGDB_E_CLASSNOTREG
inline constexpr uint32_t DIERR_NOINTERFACE = 0x80004002u;            // E_NOINTERFACE
inline constexpr uint32_t DIERR_GENERIC = 0x80004005u;                // E_FAIL
inline constexpr uint32_t DIERR_OUTOFMEMORY = 0x8007000Eu;            // E_OUTOFMEMORY
inline constexpr uint32_t DIERR_NOAGGREGATION = 0x80040110u;          // CLASS_E_NOAGGREGATION
inline constexpr uint32_t DIERR_NOTINITIALIZED = 0x80070015u;         // ERROR_NOT_READY
inline constexpr uint32_t DIERR_INPUTLOST = 0x8007001Eu;              // ERROR_READ_FAULT
inline constexpr uint32_t DIERR_ACQUIRED = 0x800700AAu;               // ERROR_BUSY
inline constexpr uint32_t DIERR_NOTBUFFERED = 0x80040207u;
inline constexpr uint32_t DIERR_READONLY = 0x80070005u;               // E_ACCESSDENIED

// ---- Flags and enumerations -------------------------------------------------------------------

inline constexpr uint32_t DIRECTINPUT_VERSION_8 = 0x0800u;

inline constexpr uint32_t DISCL_EXCLUSIVE = 0x00000001u;
inline constexpr uint32_t DISCL_NONEXCLUSIVE = 0x00000002u;
inline constexpr uint32_t DISCL_FOREGROUND = 0x00000004u;
inline constexpr uint32_t DISCL_BACKGROUND = 0x00000008u;
inline constexpr uint32_t DISCL_NOWINKEY = 0x00000010u;

inline constexpr uint32_t DI8DEVCLASS_ALL = 0u;
inline constexpr uint32_t DI8DEVCLASS_DEVICE = 1u;
inline constexpr uint32_t DI8DEVCLASS_POINTER = 2u;
inline constexpr uint32_t DI8DEVCLASS_KEYBOARD = 3u;
inline constexpr uint32_t DI8DEVCLASS_GAMECTRL = 4u;

inline constexpr uint32_t DI8DEVTYPE_DEVICE = 0x11u;
inline constexpr uint32_t DI8DEVTYPE_MOUSE = 0x12u;
inline constexpr uint32_t DI8DEVTYPE_KEYBOARD = 0x13u;
inline constexpr uint32_t DI8DEVTYPE_JOYSTICK = 0x14u;
inline constexpr uint32_t DI8DEVTYPE_GAMEPAD = 0x15u;
inline constexpr uint32_t DI8DEVTYPE_DRIVING = 0x16u;
inline constexpr uint32_t DI8DEVTYPE_FLIGHT = 0x17u;
inline constexpr uint32_t DI8DEVTYPE_1STPERSON = 0x18u;
inline constexpr uint32_t DI8DEVTYPEMOUSE_TRADITIONAL = 2u;
inline constexpr uint32_t DI8DEVTYPEKEYBOARD_PCENH = 4u;
inline constexpr uint32_t DI8DEVTYPEGAMEPAD_STANDARD = 2u;
inline constexpr uint32_t DIDEVTYPE_HID = 0x00010000u;

inline constexpr uint32_t DIEDFL_ALLDEVICES = 0x00000000u;
inline constexpr uint32_t DIEDFL_ATTACHEDONLY = 0x00000001u;
inline constexpr uint32_t DIEDFL_FORCEFEEDBACK = 0x00000100u;
inline constexpr uint32_t DIENUM_STOP = 0u;
inline constexpr uint32_t DIENUM_CONTINUE = 1u;

inline constexpr uint32_t DIDC_ATTACHED = 0x00000001u;
inline constexpr uint32_t DIDC_POLLEDDEVICE = 0x00000002u;
inline constexpr uint32_t DIDC_EMULATED = 0x00000004u;
inline constexpr uint32_t DIDC_POLLEDDATAFORMAT = 0x00000008u;

inline constexpr uint32_t DIDF_ABSAXIS = 0x00000001u;
inline constexpr uint32_t DIDF_RELAXIS = 0x00000002u;

inline constexpr uint32_t DIDFT_ALL = 0x00000000u;
inline constexpr uint32_t DIDFT_RELAXIS = 0x00000001u;
inline constexpr uint32_t DIDFT_ABSAXIS = 0x00000002u;
inline constexpr uint32_t DIDFT_AXIS = 0x00000003u;
inline constexpr uint32_t DIDFT_PSHBUTTON = 0x00000004u;
inline constexpr uint32_t DIDFT_TGLBUTTON = 0x00000008u;
inline constexpr uint32_t DIDFT_BUTTON = 0x0000000Cu;
inline constexpr uint32_t DIDFT_POV = 0x00000010u;
inline constexpr uint32_t DIDFT_COLLECTION = 0x00000040u;
inline constexpr uint32_t DIDFT_NODATA = 0x00000080u;
inline constexpr uint32_t DIDFT_TYPEMASK = 0x000000FFu;
inline constexpr uint32_t DIDFT_ANYINSTANCE = 0x00FFFF00u;
inline constexpr uint32_t DIDFT_INSTANCEMASK = 0x00FFFF00u;
inline constexpr uint32_t DIDFT_OPTIONAL = 0x80000000u;
constexpr uint32_t DIDFT_MAKEINSTANCE(uint32_t n) { return (n & 0xFFFFu) << 8; }
constexpr uint32_t DIDFT_GETINSTANCE(uint32_t t) { return (t >> 8) & 0xFFFFu; }

inline constexpr uint32_t DIDOI_ASPECTPOSITION = 0x00000100u;

inline constexpr uint32_t DIGDD_PEEK = 0x00000001u;

// DIPROP_* are MAKEDIPROP(n): the "GUID pointer" is the small integer n itself.
inline constexpr uint32_t DIPROP_BUFFERSIZE = 1u;
inline constexpr uint32_t DIPROP_AXISMODE = 2u;
inline constexpr uint32_t DIPROP_GRANULARITY = 3u;
inline constexpr uint32_t DIPROP_RANGE = 4u;
inline constexpr uint32_t DIPROP_DEADZONE = 5u;
inline constexpr uint32_t DIPROP_SATURATION = 6u;
inline constexpr uint32_t DIPROP_FFGAIN = 7u;
inline constexpr uint32_t DIPROP_AUTOCENTER = 9u;

inline constexpr uint32_t DIPH_DEVICE = 0u;
inline constexpr uint32_t DIPH_BYOFFSET = 1u;
inline constexpr uint32_t DIPH_BYID = 2u;
inline constexpr uint32_t DIPH_BYUSAGE = 3u;

inline constexpr uint32_t DIPROPAXISMODE_ABS = 0u;
inline constexpr uint32_t DIPROPAXISMODE_REL = 1u;

// POV centered (rgdwPOV): LOWORD 0xFFFF; DirectInput reports the whole dword as 0xFFFFFFFF.
inline constexpr uint32_t DI_POV_CENTERED = 0xFFFFFFFFu;

// ---- GUIDs ------------------------------------------------------------------------------------

inline constexpr DI_GUID IID_IUnknown_DI{0x00000000u, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
inline constexpr DI_GUID IID_IDirectInput8A{0xBF798030u, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
inline constexpr DI_GUID IID_IDirectInput8W{0xBF798031u, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
inline constexpr DI_GUID IID_IDirectInputDevice8A{0x54D41080u, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};
inline constexpr DI_GUID IID_IDirectInputDevice8W{0x54D41081u, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};

inline constexpr DI_GUID GUID_SysMouse{0x6F1D2B60u, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_SysKeyboard{0x6F1D2B61u, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_Joystick{0x6F1D2B70u, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

// Object type GUIDs (DIDEVICEOBJECTINSTANCE::guidType, DIOBJECTDATAFORMAT::pguid).
inline constexpr DI_GUID GUID_XAxis{0xA36D02E0u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_YAxis{0xA36D02E1u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_ZAxis{0xA36D02E2u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_RxAxis{0xA36D02F4u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_RyAxis{0xA36D02F5u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_RzAxis{0xA36D02E3u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_Slider{0xA36D02E4u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_Button{0xA36D02F0u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_Key{0x55728220u, 0xD33C, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
inline constexpr DI_GUID GUID_POV{0xA36D02F2u, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

// ---- Host input state -------------------------------------------------------------------------

// One input transition recorded by the host, so buffered reads (GetDeviceData) keep the order and
// the presses shorter than a frame. `offset` is the native object offset: the DIK code for the
// keyboard, the DIMOUSESTATE2 offset for the mouse (0/4/8 axes, 12+i buttons).
enum class DInputHostDevice : uint8_t { Keyboard = 0, Mouse = 1 };
struct DInputHostEvent {
    DInputHostDevice device = DInputHostDevice::Keyboard;
    uint32_t offset = 0;
    int32_t value = 0; // key/button: 0x80 or 0; mouse axis: relative delta
};

/**
 * Input the dinput8 shim reads, written by the host (the SDL2 event loop of the game runner) or by
 * a headless test. Writers on another thread than the guest take `mutex`; the helper methods do.
 *
 * - keys: DirectInput keyboard state indexed by DIK_* code (0x80 = down).
 * - mouse_x/y/z: running sums of the relative motion (dx, dy, wheel in WHEEL_DELTA units); each
 *   device keeps its own last-read value, so several devices can read the same mouse.
 * - joystick: DIJOYSTATE layout. Axes are normalized to -32768..32767 (centre 0) and the shim maps
 *   them to each device's DIPROP_RANGE; POVs are hundredths of a degree, DI_POV_CENTERED at rest.
 *   When joystick_connected is false the shim falls back to the first SDL2 game controller.
 */
struct DInputHostState {
    std::mutex mutex;

    uint8_t keys[256]{};

    int32_t mouse_x = 0;
    int32_t mouse_y = 0;
    int32_t mouse_z = 0;
    uint8_t mouse_buttons[8]{};

    bool joystick_connected = false;
    int32_t joy_axes[8]{}; // lX, lY, lZ, lRx, lRy, lRz, rglSlider[0], rglSlider[1]
    uint32_t joy_pov[4]{DI_POV_CENTERED, DI_POV_CENTERED, DI_POV_CENTERED, DI_POV_CENTERED};
    uint8_t joy_buttons[32]{};

    static constexpr size_t kEventRing = 1024;
    DInputHostEvent events[kEventRing]{};
    uint64_t event_count = 0; // total ever pushed; slot = event_count % kEventRing

    // Helpers that keep the state and the event ring consistent (they lock `mutex`).
    void SetKey(uint8_t dik, bool down) {
        std::lock_guard<std::mutex> lock(mutex);
        const uint8_t v = down ? 0x80u : 0x00u;
        if (keys[dik] == v) return;
        keys[dik] = v;
        PushLocked(DInputHostDevice::Keyboard, dik, v);
    }
    void AddMouseMotion(int32_t dx, int32_t dy, int32_t dz) {
        std::lock_guard<std::mutex> lock(mutex);
        mouse_x += dx;
        mouse_y += dy;
        mouse_z += dz;
        if (dx) PushLocked(DInputHostDevice::Mouse, 0u, dx);
        if (dy) PushLocked(DInputHostDevice::Mouse, 4u, dy);
        if (dz) PushLocked(DInputHostDevice::Mouse, 8u, dz);
    }
    void SetMouseButton(unsigned index, bool down) {
        if (index >= 8) return;
        std::lock_guard<std::mutex> lock(mutex);
        const uint8_t v = down ? 0x80u : 0x00u;
        if (mouse_buttons[index] == v) return;
        mouse_buttons[index] = v;
        PushLocked(DInputHostDevice::Mouse, 12u + index, v);
    }

    void PushLocked(DInputHostDevice dev, uint32_t offset, int32_t value) {
        events[event_count % kEventRing] = DInputHostEvent{dev, offset, value};
        ++event_count;
    }
};

} // namespace macky
