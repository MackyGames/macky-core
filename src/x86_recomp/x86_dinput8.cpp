// dinput8.dll for guest code: guest COM objects built with x86_com.
//
// Every COM method is __stdcall: the handler pops `this` plus the declared arguments. The counts
// below include `this` and follow the dinput.h vtable order (DirectX 8 SDK, IDirectInput8A and
// IDirectInputDevice8A) exactly; a wrong count unbalances the guest stack.
//
// Behaviour references, in order of authority: the DirectX 8 SDK documentation of each method,
// then Wine dlls/dinput (device.c, keyboard.c, mouse.c, joystick_hid.c, dinput_main.c) where the
// documentation is silent. Each choice that rests on Wine says so.
//
// Data formats are honoured object by object (Wine device.c, create_DataFormat): the game's
// DIOBJECTDATAFORMAT list is matched against the device objects by GUID, type and instance, so
// c_dfDIKeyboard / c_dfDIMouse(2) / c_dfDIJoystick(2) and custom formats all land on the right
// offsets, and GetDeviceData reports dwOfs in the game's format.
//
// Mac adaptations (desviaciones documentadas):
// - Every game controller is presented as the Xbox 360 controller as Windows' HID driver shows
//   it to DirectInput: X/Y left stick, Rx/Ry right stick, Z = both triggers on one axis, 10
//   buttons, one hat (Microsoft Learn, "XInput and DirectInput features"). SDL2 maps any pad to
//   that layout, so a game sees the same device whatever pad the Mac has.
// - Command maps to the Windows keys (DIK_LWIN / DIK_RWIN), Option to Alt.
//
// Pending (marked, not filled in): SetEventNotification stores the handle but never signals it;
// action mapping (EnumDevicesBySemantics, BuildActionMap, SetActionMap, ConfigureDevices) and
// force feedback answer DIERR_UNSUPPORTED; focus loss does not produce DIERR_INPUTLOST.

#include "x86_dinput8.hpp"

#include "x86_com.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

using com::Handler;
using com::Method;
using com::Ret;

constexpr uint32_t DIERR_UNPLUGGED = 0x80040209u; // MAKE_DIHRESULT(1, 0x209)
constexpr uint32_t kInfinite = 0xFFFFFFFFu;

// ---- Device objects ---------------------------------------------------------------------------

enum class Kind { Keyboard, Mouse, Joystick };

struct Obj {
    DI_GUID guid;
    uint32_t native_off; // offset in the native buffer (DIK code / DIMOUSESTATE2 / DIJOYSTATE2)
    uint32_t type;       // DIDFT_* | DIDFT_MAKEINSTANCE(n)
    uint32_t flags;      // DIDOI_*
    std::string name;
    bool four_bytes() const { return (type & (DIDFT_AXIS | DIDFT_POV)) != 0; }
    bool is_axis() const { return (type & DIDFT_AXIS) != 0; }
    bool is_pov() const { return (type & DIDFT_POV) != 0; }
};

// Key names as Windows' US layout reports them (GetKeyNameText). Codes without an entry are
// valid DIK_* values whose name is still pending.
const char* KeyName(uint32_t dik) {
    static const char* const kMain[0x59] = {
        nullptr, "Esc", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", "Backspace", "Tab",
        "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "[", "]", "Enter", "Ctrl", "A", "S",
        "D", "F", "G", "H", "J", "K", "L", ";", "'", "`", "Shift", "\\", "Z", "X", "C", "V",
        "B", "N", "M", ",", ".", "/", "Right Shift", "Num *", "Alt", "Space", "Caps Lock", "F1", "F2", "F3",
        "F4", "F5", "F6", "F7", "F8", "F9", "F10", "Num Lock", "Scroll Lock", "Num 7", "Num 8", "Num 9", "Num -", "Num 4", "Num 5", "Num 6",
        "Num +", "Num 1", "Num 2", "Num 3", "Num 0", "Num Del", nullptr, nullptr, "\\", "F11", "F12"};
    if (dik < 0x59) return kMain[dik] ? kMain[dik] : "";
    switch (dik) {
    case 0x9C: return "Num Enter";
    case 0x9D: return "Right Ctrl";
    case 0xB5: return "Num /";
    case 0xB7: return "Prnt Scrn";
    case 0xB8: return "Right Alt";
    case 0xC5: return "Pause";
    case 0xC7: return "Home";
    case 0xC8: return "Up";
    case 0xC9: return "Page Up";
    case 0xCB: return "Left";
    case 0xCD: return "Right";
    case 0xCF: return "End";
    case 0xD0: return "Down";
    case 0xD1: return "Page Down";
    case 0xD2: return "Insert";
    case 0xD3: return "Delete";
    case 0xDB: return "Left Windows";
    case 0xDC: return "Right Windows";
    case 0xDD: return "Application";
    default: return "";
    }
}

// Every DIK_* code dinput.h defines: the keyboard's objects.
bool IsDikDefined(uint32_t k) {
    if (k >= 0x01 && k <= 0x53) return true;
    switch (k) {
    case 0x56: case 0x57: case 0x58: case 0x64: case 0x65: case 0x66: case 0x70: case 0x73: case 0x79: case 0x7B:
    case 0x7D: case 0x7E: case 0x8D: case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96:
    case 0x97: case 0x99: case 0x9C: case 0x9D: case 0xA0: case 0xA1: case 0xA2: case 0xA4: case 0xAE: case 0xB0:
    case 0xB2: case 0xB3: case 0xB5: case 0xB7: case 0xB8: case 0xC5: case 0xC7: case 0xC8: case 0xC9: case 0xCB:
    case 0xCD: case 0xCF: case 0xD0: case 0xD1: case 0xD2: case 0xD3: case 0xDB: case 0xDC: case 0xDD: case 0xDE:
    case 0xDF: case 0xE3: case 0xE5: case 0xE6: case 0xE7: case 0xE8: case 0xE9: case 0xEA: case 0xEB: case 0xEC:
    case 0xED:
        return true;
    default:
        return false;
    }
}

const std::vector<Obj>& Objects(Kind k) {
    static const std::vector<Obj> kKeyboard = [] {
        std::vector<Obj> v;
        for (uint32_t dik = 0; dik < 256; ++dik) {
            if (IsDikDefined(dik)) v.push_back({GUID_Key, dik, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(dik), 0, KeyName(dik)});
        }
        return v;
    }();
    // Wine mouse.c: axes are instances 0..2 (relative), buttons instances 3..10.
    static const std::vector<Obj> kMouse = [] {
        std::vector<Obj> v = {
            {GUID_XAxis, 0, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(0), DIDOI_ASPECTPOSITION, "X-axis"},
            {GUID_YAxis, 4, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(1), DIDOI_ASPECTPOSITION, "Y-axis"},
            {GUID_ZAxis, 8, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(2), DIDOI_ASPECTPOSITION, "Wheel"},
        };
        for (uint32_t i = 0; i < 8; ++i) {
            v.push_back({GUID_Button, 12 + i, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(3 + i), 0, "Button " + std::to_string(i)});
        }
        return v;
    }();
    // Xbox 360 controller through the Windows HID driver (see the header comment).
    static const std::vector<Obj> kJoystick = [] {
        std::vector<Obj> v = {
            {GUID_XAxis, 0, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(0), DIDOI_ASPECTPOSITION, "X Axis"},
            {GUID_YAxis, 4, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(1), DIDOI_ASPECTPOSITION, "Y Axis"},
            {GUID_ZAxis, 8, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(2), DIDOI_ASPECTPOSITION, "Z Axis"},
            {GUID_RxAxis, 12, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(3), DIDOI_ASPECTPOSITION, "X Rotation"},
            {GUID_RyAxis, 16, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(4), DIDOI_ASPECTPOSITION, "Y Rotation"},
            {GUID_POV, 32, DIDFT_POV | DIDFT_MAKEINSTANCE(0), 0, "Hat Switch"},
        };
        for (uint32_t i = 0; i < 10; ++i) {
            v.push_back({GUID_Button, 48 + i, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(i), 0, "Button " + std::to_string(i)});
        }
        return v;
    }();
    switch (k) {
    case Kind::Keyboard: return kKeyboard;
    case Kind::Mouse: return kMouse;
    default: return kJoystick;
    }
}

int ObjIndexByNative(Kind k, uint32_t native_off) {
    if (k == Kind::Mouse) return native_off < 12 ? static_cast<int>(native_off / 4) : static_cast<int>(3 + native_off - 12);
    if (k == Kind::Keyboard) {
        static const std::array<int16_t, 256> kIdx = [] {
            std::array<int16_t, 256> a{};
            a.fill(-1);
            const auto& objs = Objects(Kind::Keyboard);
            for (size_t i = 0; i < objs.size(); ++i) a[objs[i].native_off] = static_cast<int16_t>(i);
            return a;
        }();
        return native_off < 256 ? kIdx[native_off] : -1;
    }
    const auto& objs = Objects(Kind::Joystick);
    for (size_t i = 0; i < objs.size(); ++i) {
        if (objs[i].native_off == native_off) return static_cast<int>(i);
    }
    return -1;
}

// Identity of each device as DIDEVICEINSTANCE reports it.
// dwDevType: keyboard and mouse as Wine reports them (keyboard.c / mouse.c); the controller as
// Windows reports the Xbox 360 pad (HID | gamepad | standard subtype).
constexpr uint32_t kDevTypeKeyboard = DI8DEVTYPE_KEYBOARD | (DI8DEVTYPEKEYBOARD_PCENH << 8);
constexpr uint32_t kDevTypeMouse = DI8DEVTYPE_MOUSE | (DI8DEVTYPEMOUSE_TRADITIONAL << 8);
constexpr uint32_t kDevTypeJoystick = DIDEVTYPE_HID | DI8DEVTYPE_GAMEPAD | (DI8DEVTYPEGAMEPAD_STANDARD << 8);
// Product GUID of a HID device is {PIDVID-0000-0000-0000-"PIDVID"}: Microsoft VID 045E, PID 028E.
constexpr DI_GUID kGuidXbox360Product{0x028E045Eu, 0x0000, 0x0000, {0x00, 0x00, 'P', 'I', 'D', 'V', 'I', 'D'}};
// Instance GUIDs of HID devices are generated per machine on Windows; this one is macky's own.
constexpr DI_GUID kGuidJoystickInstance{0x4D41434Bu, 0x4A30, 0x11D0, {0x80, 0x00, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr const char* kJoystickName = "Controller (XBOX 360 For Windows)";

uint32_t DevType(Kind k) {
    return k == Kind::Keyboard ? kDevTypeKeyboard : k == Kind::Mouse ? kDevTypeMouse : kDevTypeJoystick;
}

// ---- Host-side state --------------------------------------------------------------------------

struct JoyRaw {
    int32_t axes[8]{};
    uint32_t pov[4]{DI_POV_CENTERED, DI_POV_CENTERED, DI_POV_CENTERED, DI_POV_CENTERED};
    uint8_t buttons[32]{};
};

struct Device {
    uint32_t id = 0;
    Kind kind = Kind::Keyboard;
    uint32_t guest_obj = 0;

    bool has_format = false;
    uint32_t data_size = 0;
    std::vector<int32_t> app_off;       // per object: offset in the game's format, -1 = not in it
    std::vector<uint32_t> pov_defaults; // optional POV entries with no object: always centered

    bool acquired = false;
    uint32_t coop = 0, hwnd = 0, event = 0;
    uint32_t buffer_size = 0;
    bool axis_abs = false;
    int32_t range_min[8]{}, range_max[8]{};
    uint32_t deadzone[8]{}, saturation[8]{};

    // Snapshots: keys (256), DIMOUSESTATE2 with running sums in lX/lY/lZ, or mapped DIJOYSTATE2.
    uint8_t native[sizeof(DIJOYSTATE2)]{};
    int32_t mouse_last[3]{};  // running sums at the last GetDeviceState
    int32_t mouse_evpos[3]{}; // running sums at the last ingested event (absolute buffered data)
    uint64_t ev_seq = 0;
    std::deque<DIDEVICEOBJECTDATA> queue;
    bool overflow = false;
};

struct State {
    X86HybridExecutor* exec = nullptr;
    DInputHostState* host = nullptr;
    DInputHostState own; // used when host == nullptr
    bool tables_built = false;
    uint32_t vt_di = 0, vt_dev = 0;
    uint32_t scratch_ddi = 0, scratch_doi = 0; // guest DIDEVICEINSTANCEA / DIDEVICEOBJECTINSTANCEA
    uint32_t next_id = 1;
    uint32_t sequence = 0; // DIDEVICEOBJECTDATA::dwSequence, shared by every device
    std::map<uint32_t, Device> devices;
    SDL_GameController* pad = nullptr;
    bool warned_event = false;

    ~State() {
        if (pad && (SDL_WasInit(SDL_INIT_GAMECONTROLLER) & SDL_INIT_GAMECONTROLLER)) SDL_GameControllerClose(pad);
    }
    X86HybridExecutor& E() { return *exec; }
    DInputHostState& Host() { return host ? *host : own; }
};
using StatePtr = std::shared_ptr<State>;

// ---- SDL2 sources (only when the runner initialized SDL) ---------------------------------------

void SyncOwnFromSdl(State& st) {
    if (st.host || !(SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO)) return;
    int n = 0;
    const Uint8* sdl_keys = SDL_GetKeyboardState(&n);
    if (sdl_keys) {
        uint8_t down[256]{};
        for (int sc = 0; sc < n; ++sc) {
            const uint8_t dik = DikFromSdlScancode(sc);
            if (dik && sdl_keys[sc]) down[dik] = 1;
        }
        for (int dik = 1; dik < 256; ++dik) st.own.SetKey(static_cast<uint8_t>(dik), down[dik] != 0);
    }
    // SDL buttons 1..5 are left, middle, right, X1, X2; DirectInput's order is left, right,
    // middle, X1, X2 (Wine mouse.c).
    const Uint32 b = SDL_GetMouseState(nullptr, nullptr);
    st.own.SetMouseButton(0, (b & SDL_BUTTON(SDL_BUTTON_LEFT)) != 0);
    st.own.SetMouseButton(1, (b & SDL_BUTTON(SDL_BUTTON_RIGHT)) != 0);
    st.own.SetMouseButton(2, (b & SDL_BUTTON(SDL_BUTTON_MIDDLE)) != 0);
    st.own.SetMouseButton(3, (b & SDL_BUTTON(SDL_BUTTON_X1)) != 0);
    st.own.SetMouseButton(4, (b & SDL_BUTTON(SDL_BUTTON_X2)) != 0);
}

bool SdlPadAvailable(State& st) {
    if (!(SDL_WasInit(SDL_INIT_GAMECONTROLLER) & SDL_INIT_GAMECONTROLLER)) return false;
    if (st.pad && !SDL_GameControllerGetAttached(st.pad)) {
        SDL_GameControllerClose(st.pad);
        st.pad = nullptr;
    }
    for (int i = 0; !st.pad && i < SDL_NumJoysticks(); ++i) {
        if (SDL_IsGameController(i)) st.pad = SDL_GameControllerOpen(i);
    }
    return st.pad != nullptr;
}

bool JoystickPresent(State& st) {
    if (st.host) {
        std::lock_guard<std::mutex> lock(st.host->mutex);
        if (st.host->joystick_connected) return true;
    }
    return SdlPadAvailable(st);
}

// Current controller in host terms (axes -32768..32767). False when none is connected.
bool ReadJoystick(State& st, JoyRaw& out) {
    if (st.host) {
        std::lock_guard<std::mutex> lock(st.host->mutex);
        if (st.host->joystick_connected) {
            std::memcpy(out.axes, st.host->joy_axes, sizeof(out.axes));
            std::memcpy(out.pov, st.host->joy_pov, sizeof(out.pov));
            std::memcpy(out.buttons, st.host->joy_buttons, sizeof(out.buttons));
            return true;
        }
    }
    if (!SdlPadAvailable(st)) return false;
    SDL_GameController* p = st.pad;
    auto ax = [p](SDL_GameControllerAxis a) { return static_cast<int32_t>(SDL_GameControllerGetAxis(p, a)); };
    out = JoyRaw{};
    out.axes[0] = ax(SDL_CONTROLLER_AXIS_LEFTX);
    out.axes[1] = ax(SDL_CONTROLLER_AXIS_LEFTY); // SDL and DirectInput both grow downwards
    // Z: both triggers on one axis, left towards the maximum and right towards the minimum
    // (the 360 pad under joy.cpl; por verificar contra un Windows real).
    out.axes[2] = std::clamp(ax(SDL_CONTROLLER_AXIS_TRIGGERLEFT) - ax(SDL_CONTROLLER_AXIS_TRIGGERRIGHT), -32768, 32767);
    out.axes[3] = ax(SDL_CONTROLLER_AXIS_RIGHTX);
    out.axes[4] = ax(SDL_CONTROLLER_AXIS_RIGHTY);
    static const SDL_GameControllerButton kButtons[10] = {
        SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
        SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_CONTROLLER_BUTTON_BACK,
        SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK};
    for (int i = 0; i < 10; ++i) out.buttons[i] = SDL_GameControllerGetButton(p, kButtons[i]) ? 0x80u : 0u;
    bool up = SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_DPAD_UP) != 0;
    bool down = SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_DPAD_DOWN) != 0;
    bool left = SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_DPAD_LEFT) != 0;
    bool right = SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) != 0;
    if (up && down) up = down = false;
    if (left && right) left = right = false;
    uint32_t pov = DI_POV_CENTERED;
    if (up) pov = right ? 4500u : left ? 31500u : 0u;
    else if (down) pov = right ? 13500u : left ? 22500u : 18000u;
    else if (right) pov = 9000u;
    else if (left) pov = 27000u;
    out.pov[0] = pov;
    return true;
}

// Host axis (-32768..32767) to the device range, with DIPROP_DEADZONE / DIPROP_SATURATION
// (0..10000 of the distance from the centre). Rounds towards lMin, so the default 0..65535 rests
// at 32767.
int32_t MapAxis(int32_t raw, int32_t lo, int32_t hi, uint32_t dead, uint32_t sat) {
    double n = raw >= 0 ? raw / 32767.0 : raw / 32768.0;
    double mag = std::fabs(n);
    const double d = dead / 10000.0, s = sat / 10000.0;
    if (mag <= d) mag = 0.0;
    else if (mag >= s || s <= d) mag = 1.0;
    else mag = (mag - d) / (s - d);
    n = std::copysign(mag, n);
    const double v = lo + (n + 1.0) * 0.5 * (static_cast<double>(hi) - lo);
    return static_cast<int32_t>(std::floor(v + 1e-9));
}

// ---- Device logic -----------------------------------------------------------------------------

void Enqueue(State& st, Device& d, uint32_t app_off, uint32_t data) {
    if (!d.acquired || d.buffer_size == 0) return;
    // Wine device.c: a full buffer drops its oldest entry and reports DI_BUFFEROVERFLOW once.
    while (d.queue.size() >= d.buffer_size) {
        d.queue.pop_front();
        d.overflow = true;
    }
    DIDEVICEOBJECTDATA ev{};
    ev.dwOfs = app_off;
    ev.dwData = data;
    ev.dwTimeStamp = static_cast<uint32_t>(st.E().PeekVirtualMicros() / 1000u); // GetTickCount clock
    ev.dwSequence = ++st.sequence;
    d.queue.push_back(ev);
}

void BuildJoyNative(const Device& d, const JoyRaw& raw, uint8_t* out) {
    std::memset(out, 0, sizeof(DIJOYSTATE2));
    for (const Obj& o : Objects(Kind::Joystick)) {
        if (o.is_axis()) {
            const uint32_t i = o.native_off / 4;
            const int32_t v = MapAxis(raw.axes[i], d.range_min[i], d.range_max[i], d.deadzone[i], d.saturation[i]);
            std::memcpy(out + o.native_off, &v, 4);
        } else if (o.is_pov()) {
            std::memcpy(out + o.native_off, &raw.pov[(o.native_off - 32) / 4], 4);
        } else {
            out[o.native_off] = (raw.buttons[o.native_off - 48] & 0x80u) ? 0x80u : 0u;
        }
    }
}

// Keyboard / mouse: moves the host events since d.ev_seq into the buffer. Host mutex held.
void IngestEvents(State& st, Device& d, const DInputHostState& h) {
    constexpr uint64_t kRing = DInputHostState::kEventRing;
    const auto want = d.kind == Kind::Keyboard ? DInputHostDevice::Keyboard : DInputHostDevice::Mouse;
    uint64_t first = d.ev_seq;
    if (h.event_count - first > kRing) {
        first = h.event_count - kRing;
        if (d.acquired && d.buffer_size) d.overflow = true;
        if (d.kind == Kind::Mouse) { // rebase the absolute position on the events still in the ring
            int32_t pos[3] = {h.mouse_x, h.mouse_y, h.mouse_z};
            for (uint64_t s = first; s < h.event_count; ++s) {
                const DInputHostEvent& ev = h.events[s % kRing];
                if (ev.device == DInputHostDevice::Mouse && ev.offset < 12) pos[ev.offset / 4] -= ev.value;
            }
            std::memcpy(d.mouse_evpos, pos, sizeof(pos));
        }
    }
    for (uint64_t s = first; s < h.event_count; ++s) {
        const DInputHostEvent& ev = h.events[s % kRing];
        if (ev.device != want) continue;
        uint32_t data = static_cast<uint32_t>(ev.value);
        if (d.kind == Kind::Mouse && ev.offset < 12) {
            int32_t& pos = d.mouse_evpos[ev.offset / 4];
            pos += ev.value;
            if (d.axis_abs) data = static_cast<uint32_t>(pos);
        }
        const int idx = ObjIndexByNative(d.kind, ev.offset);
        if (idx >= 0 && d.app_off[static_cast<size_t>(idx)] >= 0) Enqueue(st, d, static_cast<uint32_t>(d.app_off[static_cast<size_t>(idx)]), data);
    }
    d.ev_seq = h.event_count;
}

// Pulls fresh input into the device (snapshot + buffered events). DIERR_INPUTLOST when the
// controller went away; the device is then unacquired, as on Windows.
uint32_t Update(State& st, Device& d) {
    if (d.kind == Kind::Joystick) {
        JoyRaw raw;
        if (!ReadJoystick(st, raw)) {
            d.acquired = false;
            return DIERR_INPUTLOST;
        }
        uint8_t fresh[sizeof(DIJOYSTATE2)];
        BuildJoyNative(d, raw, fresh);
        const auto& objs = Objects(Kind::Joystick);
        for (size_t i = 0; i < objs.size(); ++i) {
            const uint32_t off = objs[i].native_off, n = objs[i].four_bytes() ? 4u : 1u;
            if (d.app_off[i] < 0 || std::memcmp(fresh + off, d.native + off, n) == 0) continue;
            uint32_t v = 0;
            std::memcpy(&v, fresh + off, n);
            Enqueue(st, d, static_cast<uint32_t>(d.app_off[i]), v);
        }
        std::memcpy(d.native, fresh, sizeof(fresh));
        return DI_OK;
    }
    SyncOwnFromSdl(st);
    DInputHostState& h = st.Host();
    std::lock_guard<std::mutex> lock(h.mutex);
    IngestEvents(st, d, h);
    if (d.kind == Kind::Keyboard) {
        std::memcpy(d.native, h.keys, 256);
    } else {
        DIMOUSESTATE2 m{};
        m.lX = h.mouse_x;
        m.lY = h.mouse_y;
        m.lZ = h.mouse_z;
        std::memcpy(m.rgbButtons, h.mouse_buttons, 8);
        std::memcpy(d.native, &m, sizeof(m));
    }
    return DI_OK;
}

// Acquire: the current input becomes the baseline (no events for what was already held).
uint32_t Baseline(State& st, Device& d) {
    d.queue.clear();
    d.overflow = false;
    if (d.kind == Kind::Joystick) {
        JoyRaw raw;
        if (!ReadJoystick(st, raw)) return DIERR_UNPLUGGED;
        BuildJoyNative(d, raw, d.native);
        return DI_OK;
    }
    SyncOwnFromSdl(st);
    DInputHostState& h = st.Host();
    std::lock_guard<std::mutex> lock(h.mutex);
    d.ev_seq = h.event_count;
    const int32_t sums[3] = {h.mouse_x, h.mouse_y, h.mouse_z};
    std::memcpy(d.mouse_last, sums, sizeof(sums));
    std::memcpy(d.mouse_evpos, sums, sizeof(sums));
    return DI_OK;
}

void FillState(Device& d, uint8_t* out) {
    std::memset(out, 0, d.data_size);
    for (uint32_t off : d.pov_defaults) std::memcpy(out + off, &DI_POV_CENTERED, 4);
    const auto& objs = Objects(d.kind);
    for (size_t i = 0; i < objs.size(); ++i) {
        if (d.app_off[i] < 0) continue;
        const Obj& o = objs[i];
        uint8_t* dst = out + d.app_off[i];
        if (d.kind == Kind::Mouse && o.is_axis()) {
            const uint32_t a = o.native_off / 4;
            int32_t sum = 0;
            std::memcpy(&sum, d.native + o.native_off, 4);
            const int32_t v = d.axis_abs ? sum : sum - d.mouse_last[a];
            std::memcpy(dst, &v, 4);
        } else if (o.four_bytes()) {
            std::memcpy(dst, d.native + o.native_off, 4);
        } else {
            *dst = d.native[o.native_off];
        }
    }
    if (d.kind == Kind::Mouse) std::memcpy(d.mouse_last, d.native, sizeof(d.mouse_last));
}

// Object addressed by (dwObj, dwHow): index, -2 for DIPH_DEVICE, -1 when not found.
int FindObj(const Device& d, uint32_t obj, uint32_t how) {
    const auto& objs = Objects(d.kind);
    if (how == DIPH_DEVICE) return obj == 0 ? -2 : -1;
    for (size_t i = 0; i < objs.size(); ++i) {
        if (how == DIPH_BYOFFSET && d.has_format && d.app_off[i] >= 0 && static_cast<uint32_t>(d.app_off[i]) == obj) return static_cast<int>(i);
        if (how == DIPH_BYID && (objs[i].type & DIDFT_INSTANCEMASK) == (obj & DIDFT_INSTANCEMASK) &&
            (objs[i].type & obj & DIDFT_TYPEMASK) != 0)
            return static_cast<int>(i);
    }
    return -1;
}

bool ReadGuid(const X86HybridExecutor& e, uint32_t va, DI_GUID& g) { return va != 0 && e.ReadGuestBytes(va, &g, sizeof(g)); }

void FillDeviceInstance(Kind k, DIDEVICEINSTANCEA& ddi) {
    std::memset(&ddi, 0, sizeof(ddi));
    ddi.dwSize = sizeof(ddi);
    ddi.dwDevType = DevType(k);
    ddi.wUsagePage = 0x01; // HID generic desktop
    const char* name = "";
    switch (k) {
    case Kind::Keyboard:
        ddi.guidInstance = ddi.guidProduct = GUID_SysKeyboard;
        ddi.wUsage = 0x06;
        name = "Keyboard";
        break;
    case Kind::Mouse:
        ddi.guidInstance = ddi.guidProduct = GUID_SysMouse;
        ddi.wUsage = 0x02;
        name = "Mouse";
        break;
    case Kind::Joystick:
        ddi.guidInstance = kGuidJoystickInstance;
        ddi.guidProduct = kGuidXbox360Product;
        ddi.wUsage = 0x05;
        name = kJoystickName;
        break;
    }
    std::snprintf(ddi.tszInstanceName, sizeof(ddi.tszInstanceName), "%s", name);
    std::snprintf(ddi.tszProductName, sizeof(ddi.tszProductName), "%s", name);
}

void FillObjectInstance(const Device& d, size_t i, DIDEVICEOBJECTINSTANCEA& doi) {
    const Obj& o = Objects(d.kind)[i];
    std::memset(&doi, 0, sizeof(doi));
    doi.dwSize = sizeof(doi);
    doi.guidType = o.guid;
    doi.dwOfs = d.has_format && d.app_off[i] >= 0 ? static_cast<uint32_t>(d.app_off[i]) : o.native_off;
    doi.dwType = o.type;
    doi.dwFlags = o.flags;
    std::snprintf(doi.tszName, sizeof(doi.tszName), "%s", o.name.c_str());
    doi.wUsagePage = d.kind == Kind::Keyboard ? 0x07 : o.is_axis() || o.is_pov() ? 0x01 : 0x09;
}

Device* DeviceOf(State& st, uint32_t this_va) {
    com::GuestComObject o{};
    if (!com::ReadComObject(st.E(), this_va, o) || o.vtbl != st.vt_dev) return nullptr;
    auto it = st.devices.find(o.host_id);
    return it == st.devices.end() ? nullptr : &it->second;
}

uint32_t AddRefObj(X86HybridExecutor& e, uint32_t this_va) {
    com::GuestComObject o{};
    if (!com::ReadComObject(e, this_va, o)) return 0;
    e.WriteGuestU32(this_va + 4, ++o.refcount);
    return o.refcount;
}

// Decrements; at zero frees the guest object and returns true in `freed`.
uint32_t ReleaseObj(X86HybridExecutor& e, uint32_t this_va, bool& freed) {
    freed = false;
    com::GuestComObject o{};
    if (!com::ReadComObject(e, this_va, o) || o.refcount == 0) return 0;
    if (--o.refcount == 0) {
        com::FreeComObject(e, this_va);
        freed = true;
        return 0;
    }
    e.WriteGuestU32(this_va + 4, o.refcount);
    return o.refcount;
}

// ---- IDirectInputDevice8A ---------------------------------------------------------------------

uint32_t SetDataFormat(State& st, Device& d, uint32_t df_va) {
    if (d.acquired) return DIERR_ACQUIRED;
    X86HybridExecutor& e = st.E();
    DIDATAFORMAT df{};
    if (!df_va || !e.ReadGuestBytes(df_va, &df, sizeof(df))) return DIERR_INVALIDPARAM;
    if (df.dwSize != sizeof(DIDATAFORMAT) || df.dwObjSize != sizeof(DIOBJECTDATAFORMAT) || df.dwDataSize == 0 ||
        (df.dwDataSize % 4) != 0 || df.dwDataSize > 0x10000u || df.dwNumObjs > 0x1000u)
        return DIERR_INVALIDPARAM;
    const auto& objs = Objects(d.kind);
    std::vector<int32_t> app(objs.size(), -1);
    std::vector<uint32_t> pov_defaults;
    for (uint32_t j = 0; j < df.dwNumObjs; ++j) {
        DIOBJECTDATAFORMAT odf{};
        if (!e.ReadGuestBytes(df.rgodf + j * sizeof(odf), &odf, sizeof(odf))) return DIERR_INVALIDPARAM;
        DI_GUID g{};
        const bool has_guid = odf.pguid != 0;
        if (has_guid && !ReadGuid(e, odf.pguid, g)) return DIERR_INVALIDPARAM;
        const uint32_t tbits = odf.dwType & DIDFT_TYPEMASK;
        const uint32_t inst = DIDFT_GETINSTANCE(odf.dwType);
        int found = -1;
        for (size_t i = 0; i < objs.size() && found < 0; ++i) {
            if (app[i] >= 0) continue;
            if (has_guid && g != objs[i].guid) continue;
            if (tbits && !(tbits & objs[i].type & DIDFT_TYPEMASK)) continue;
            if (inst != 0xFFFFu && DIDFT_GETINSTANCE(objs[i].type) != inst) continue;
            found = static_cast<int>(i);
        }
        if (found < 0) {
            if (!(odf.dwType & DIDFT_OPTIONAL)) return DIERR_INVALIDPARAM;
            if ((tbits & DIDFT_POV) && odf.dwOfs % 4 == 0 && odf.dwOfs + 4 <= df.dwDataSize) pov_defaults.push_back(odf.dwOfs);
            continue;
        }
        const uint32_t size = objs[static_cast<size_t>(found)].four_bytes() ? 4u : 1u;
        if (odf.dwOfs + size > df.dwDataSize || (size == 4 && odf.dwOfs % 4 != 0)) return DIERR_INVALIDPARAM;
        app[static_cast<size_t>(found)] = static_cast<int32_t>(odf.dwOfs);
    }
    d.app_off = std::move(app);
    d.pov_defaults = std::move(pov_defaults);
    d.data_size = df.dwDataSize;
    d.has_format = true;
    if (df.dwFlags & DIDF_ABSAXIS) d.axis_abs = true;
    else if (df.dwFlags & DIDF_RELAXIS) d.axis_abs = false;
    return DI_OK;
}

uint32_t SetProperty(State& st, Device& d, uint32_t prop, uint32_t ph_va) {
    X86HybridExecutor& e = st.E();
    DIPROPHEADER ph{};
    if (!ph_va || !e.ReadGuestBytes(ph_va, &ph, sizeof(ph)) || ph.dwHeaderSize != sizeof(DIPROPHEADER)) return DIERR_INVALIDPARAM;
    if (prop > 0xFFFFu) return DIERR_UNSUPPORTED; // a real GUID: no such property here
    const int target = FindObj(d, ph.dwObj, ph.dwHow);
    if (target == -1) return ph.dwHow == DIPH_DEVICE ? DIERR_INVALIDPARAM : DIERR_OBJECTNOTFOUND;
    switch (prop) {
    case DIPROP_BUFFERSIZE:
    case DIPROP_AXISMODE: {
        DIPROPDWORD p{};
        if (ph.dwSize != sizeof(p) || target != -2 || !e.ReadGuestBytes(ph_va, &p, sizeof(p))) return DIERR_INVALIDPARAM;
        if (d.acquired) return DIERR_ACQUIRED;
        if (prop == DIPROP_BUFFERSIZE) {
            d.buffer_size = std::min<uint32_t>(p.dwData, 0x10000u);
            while (d.queue.size() > d.buffer_size) d.queue.pop_front();
        } else {
            if (p.dwData != DIPROPAXISMODE_ABS && p.dwData != DIPROPAXISMODE_REL) return DIERR_INVALIDPARAM;
            d.axis_abs = p.dwData == DIPROPAXISMODE_ABS;
        }
        return DI_OK;
    }
    case DIPROP_RANGE:
    case DIPROP_DEADZONE:
    case DIPROP_SATURATION: {
        if (d.kind != Kind::Joystick) return DIERR_UNSUPPORTED;
        const auto& objs = Objects(d.kind);
        if (target >= 0 && !objs[static_cast<size_t>(target)].is_axis()) return DIERR_UNSUPPORTED;
        int32_t lo = 0, hi = 0;
        uint32_t value = 0;
        if (prop == DIPROP_RANGE) {
            DIPROPRANGE p{};
            if (ph.dwSize != sizeof(p) || !e.ReadGuestBytes(ph_va, &p, sizeof(p)) || p.lMin >= p.lMax) return DIERR_INVALIDPARAM;
            lo = p.lMin;
            hi = p.lMax;
        } else {
            DIPROPDWORD p{};
            if (ph.dwSize != sizeof(p) || !e.ReadGuestBytes(ph_va, &p, sizeof(p)) || p.dwData > 10000u) return DIERR_INVALIDPARAM;
            value = p.dwData;
        }
        for (size_t i = 0; i < objs.size(); ++i) {
            if (!objs[i].is_axis() || (target >= 0 && static_cast<size_t>(target) != i)) continue;
            const uint32_t a = objs[i].native_off / 4;
            if (prop == DIPROP_RANGE) {
                d.range_min[a] = lo;
                d.range_max[a] = hi;
            } else if (prop == DIPROP_DEADZONE) {
                d.deadzone[a] = value;
            } else {
                d.saturation[a] = value;
            }
        }
        // The snapshot follows the new range at once, without producing buffered events.
        JoyRaw raw;
        if (ReadJoystick(st, raw)) BuildJoyNative(d, raw, d.native);
        return DI_OK;
    }
    default:
        return DIERR_UNSUPPORTED;
    }
}

uint32_t GetProperty(State& st, Device& d, uint32_t prop, uint32_t ph_va) {
    X86HybridExecutor& e = st.E();
    DIPROPHEADER ph{};
    if (!ph_va || !e.ReadGuestBytes(ph_va, &ph, sizeof(ph)) || ph.dwHeaderSize != sizeof(DIPROPHEADER)) return DIERR_INVALIDPARAM;
    if (prop > 0xFFFFu) return DIERR_UNSUPPORTED;
    const int target = FindObj(d, ph.dwObj, ph.dwHow);
    if (target == -1) return ph.dwHow == DIPH_DEVICE ? DIERR_INVALIDPARAM : DIERR_OBJECTNOTFOUND;
    const auto& objs = Objects(d.kind);
    auto write_dword = [&](uint32_t v) -> uint32_t {
        if (ph.dwSize != sizeof(DIPROPDWORD)) return DIERR_INVALIDPARAM;
        e.WriteGuestU32(ph_va + 16, v);
        return DI_OK;
    };
    // Axis-level properties: an axis object, or the device (answers for the first axis).
    const int axis = target >= 0 ? (objs[static_cast<size_t>(target)].is_axis() ? target : -1) : (d.kind == Kind::Joystick ? 0 : -1);
    switch (prop) {
    case DIPROP_BUFFERSIZE: return target == -2 ? write_dword(d.buffer_size) : DIERR_INVALIDPARAM;
    case DIPROP_AXISMODE: return target == -2 ? write_dword(d.axis_abs ? DIPROPAXISMODE_ABS : DIPROPAXISMODE_REL) : DIERR_INVALIDPARAM;
    case DIPROP_GRANULARITY:
        if (target < 0) return DIERR_UNSUPPORTED;
        // The mouse wheel moves in WHEEL_DELTA steps (Wine mouse.c).
        return write_dword(d.kind == Kind::Mouse && objs[static_cast<size_t>(target)].native_off == 8 ? 120u : 1u);
    case DIPROP_RANGE: {
        if (d.kind != Kind::Joystick || axis < 0) return DIERR_UNSUPPORTED;
        if (ph.dwSize != sizeof(DIPROPRANGE)) return DIERR_INVALIDPARAM;
        const uint32_t a = objs[static_cast<size_t>(axis)].native_off / 4;
        e.WriteGuestU32(ph_va + 16, static_cast<uint32_t>(d.range_min[a]));
        e.WriteGuestU32(ph_va + 20, static_cast<uint32_t>(d.range_max[a]));
        return DI_OK;
    }
    case DIPROP_DEADZONE:
    case DIPROP_SATURATION: {
        if (d.kind != Kind::Joystick || axis < 0) return DIERR_UNSUPPORTED;
        const uint32_t a = objs[static_cast<size_t>(axis)].native_off / 4;
        return write_dword(prop == DIPROP_DEADZONE ? d.deadzone[a] : d.saturation[a]);
    }
    default:
        return DIERR_UNSUPPORTED;
    }
}

uint32_t GetDeviceData(State& st, Device& d, uint32_t cb, uint32_t rgdod, uint32_t inout_va, uint32_t flags) {
    X86HybridExecutor& e = st.E();
    if (!d.acquired) return DIERR_NOTACQUIRED;
    if (d.buffer_size == 0) return DIERR_NOTBUFFERED;
    if (cb != sizeof(DIDEVICEOBJECTDATA) && cb != kDIDEVICEOBJECTDATA_DX3_Size) return DIERR_INVALIDPARAM;
    uint32_t want = 0;
    if (!inout_va || !e.ReadGuestU32(inout_va, want)) return DIERR_INVALIDPARAM;
    const uint32_t hr_update = Update(st, d);
    if (hr_update != DI_OK) return hr_update;
    const bool peek = (flags & DIGDD_PEEK) != 0;
    const size_t take = std::min<size_t>(want == kInfinite ? d.queue.size() : want, d.queue.size());
    if (rgdod) {
        for (size_t i = 0; i < take; ++i) {
            if (!e.WriteGuestBytes(rgdod + static_cast<uint32_t>(i) * cb, &d.queue[i], cb)) return DIERR_INVALIDPARAM;
        }
    }
    const uint32_t hr = d.overflow ? DI_BUFFEROVERFLOW : DI_OK;
    if (!peek) {
        d.queue.erase(d.queue.begin(), d.queue.begin() + static_cast<std::ptrdiff_t>(take));
        d.overflow = false;
    }
    e.WriteGuestU32(inout_va, static_cast<uint32_t>(take));
    return hr;
}

uint32_t ReleaseDevice(const StatePtr& st, uint32_t this_va) {
    Device* d = DeviceOf(*st, this_va);
    if (!d) return 0;
    const uint32_t id = d->id;
    bool freed = false;
    const uint32_t left = ReleaseObj(st->E(), this_va, freed);
    if (freed) st->devices.erase(id);
    return left;
}

std::vector<Handler> DeviceSlots(const StatePtr& st) {
    // Wraps a body that needs the device: `this` that is not one of ours answers E_POINTER.
    auto dev = [st](size_t nargs, std::function<uint32_t(State&, Device&, const uint32_t*)> body) {
        return Method(nargs, [st, body = std::move(body)](X86HybridExecutor&, const uint32_t* a) -> uint32_t {
            Device* d = DeviceOf(*st, a[0]);
            return d ? body(*st, *d, a) : com::kE_POINTER;
        });
    };
    std::vector<Handler> s(32);
    // 0 QueryInterface(riid, ppvObj)
    s[0] = Method(3, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        if (!a[2]) return com::kE_POINTER;
        e.WriteGuestU32(a[2], 0u);
        DI_GUID g{};
        if (!ReadGuid(e, a[1], g)) return DIERR_INVALIDPARAM;
        if (g != IID_IUnknown_DI && g != IID_IDirectInputDevice8A) return DIERR_NOINTERFACE;
        AddRefObj(e, a[0]);
        e.WriteGuestU32(a[2], a[0]);
        return DI_OK;
    });
    s[1] = Method(1, [](X86HybridExecutor& e, const uint32_t* a) { return AddRefObj(e, a[0]); });
    s[2] = Method(1, [st](X86HybridExecutor&, const uint32_t* a) { return ReleaseDevice(st, a[0]); });
    // 3 GetCapabilities(lpDIDevCaps)
    s[3] = dev(2, [](State& S, Device& d, const uint32_t* a) -> uint32_t {
        uint32_t size = 0;
        if (!a[1] || !S.E().ReadGuestU32(a[1], size) || (size != sizeof(DIDEVCAPS) && size != kDIDEVCAPS_DX3_Size)) return DIERR_INVALIDPARAM;
        DIDEVCAPS c{};
        c.dwSize = size;
        c.dwFlags = DIDC_ATTACHED;
        // Our controller is sampled on Poll (SDL2), so it declares itself polled.
        if (d.kind == Kind::Joystick) c.dwFlags |= DIDC_POLLEDDEVICE | DIDC_POLLEDDATAFORMAT;
        c.dwDevType = DevType(d.kind);
        for (const Obj& o : Objects(d.kind)) {
            if (o.is_axis()) ++c.dwAxes;
            else if (o.is_pov()) ++c.dwPOVs;
            else ++c.dwButtons;
        }
        return S.E().WriteGuestBytes(a[1], &c, size) ? DI_OK : DIERR_INVALIDPARAM;
    });
    // 4 EnumObjects(lpCallback, pvRef, dwFlags)
    s[4] = dev(4, [st](State& S, Device& d, const uint32_t* a) -> uint32_t {
        if (!a[1]) return DIERR_INVALIDPARAM;
        const uint32_t type_filter = a[3] & DIDFT_TYPEMASK;
        if (a[3] & 0x7F000000u) return DI_OK; // force feedback / output / alias / vendor objects: none
        const auto& objs = Objects(d.kind);
        std::vector<size_t> list;
        for (size_t i = 0; i < objs.size(); ++i) {
            if (!type_filter || (objs[i].type & type_filter)) list.push_back(i);
        }
        const uint32_t ref = a[2], scratch = S.scratch_doi, id = d.id;
        return com::GuestEnum(S.E(), a[1], list.size(),
                              [st, list, ref, scratch, id](X86HybridExecutor& e, size_t i) {
                                  auto it = st->devices.find(id);
                                  if (it != st->devices.end()) {
                                      DIDEVICEOBJECTINSTANCEA doi{};
                                      FillObjectInstance(it->second, list[i], doi);
                                      e.WriteGuestBytes(scratch, &doi, sizeof(doi));
                                  }
                                  return std::vector<uint32_t>{scratch, ref};
                              },
                              nullptr, DI_OK);
    });
    // 5 GetProperty(rguidProp, pdiph) / 6 SetProperty(rguidProp, pdiph)
    s[5] = dev(3, [](State& S, Device& d, const uint32_t* a) { return GetProperty(S, d, a[1], a[2]); });
    s[6] = dev(3, [](State& S, Device& d, const uint32_t* a) { return SetProperty(S, d, a[1], a[2]); });
    // 7 Acquire()
    s[7] = dev(1, [](State& S, Device& d, const uint32_t*) -> uint32_t {
        if (!d.has_format) return DIERR_INVALIDPARAM;
        if (d.acquired) return DI_NOEFFECT;
        const uint32_t hr = Baseline(S, d);
        if (hr != DI_OK) return hr;
        d.acquired = true;
        return DI_OK;
    });
    // 8 Unacquire()
    s[8] = dev(1, [](State&, Device& d, const uint32_t*) -> uint32_t {
        if (!d.acquired) return DI_NOEFFECT;
        d.acquired = false;
        return DI_OK;
    });
    // 9 GetDeviceState(cbData, lpvData)
    s[9] = dev(3, [](State& S, Device& d, const uint32_t* a) -> uint32_t {
        if (!d.acquired) return DIERR_NOTACQUIRED;
        if (!a[2] || a[1] != d.data_size) return DIERR_INVALIDPARAM;
        const uint32_t hr = Update(S, d);
        if (hr != DI_OK) return hr;
        std::vector<uint8_t> buf(d.data_size);
        FillState(d, buf.data());
        return S.E().WriteGuestBytes(a[2], buf.data(), buf.size()) ? DI_OK : DIERR_INVALIDPARAM;
    });
    // 10 GetDeviceData(cbObjectData, rgdod, pdwInOut, dwFlags)
    s[10] = dev(5, [](State& S, Device& d, const uint32_t* a) { return GetDeviceData(S, d, a[1], a[2], a[3], a[4]); });
    // 11 SetDataFormat(lpdf)
    s[11] = dev(2, [](State& S, Device& d, const uint32_t* a) { return SetDataFormat(S, d, a[1]); });
    // 12 SetEventNotification(hEvent): pendiente, the handle is never signaled.
    s[12] = dev(2, [](State& S, Device& d, const uint32_t* a) -> uint32_t {
        if (d.acquired) return DIERR_ACQUIRED;
        d.event = a[1];
        if (a[1] && !S.warned_event) {
            S.warned_event = true;
            std::fprintf(stderr, "[dinput8] SetEventNotification(0x%x): pendiente, el evento no se señala\n", a[1]);
        }
        return DI_OK;
    });
    // 13 SetCooperativeLevel(hwnd, dwFlags)
    s[13] = dev(3, [](State&, Device& d, const uint32_t* a) -> uint32_t {
        const uint32_t f = a[2];
        const bool excl = f & DISCL_EXCLUSIVE, nonexcl = f & DISCL_NONEXCLUSIVE;
        const bool fg = f & DISCL_FOREGROUND, bg = f & DISCL_BACKGROUND;
        if (excl == nonexcl || fg == bg) return DIERR_INVALIDPARAM;
        if ((fg || excl) && !a[1]) return DIERR_INVALIDPARAM;
        // Exclusive background access to the keyboard is refused (SDK documentation).
        if (d.kind == Kind::Keyboard && excl && bg) return DIERR_UNSUPPORTED;
        d.coop = f;
        d.hwnd = a[1];
        return DI_OK;
    });
    // 14 GetObjectInfo(pdidoi, dwObj, dwHow)
    s[14] = dev(4, [](State& S, Device& d, const uint32_t* a) -> uint32_t {
        uint32_t size = 0;
        if (!a[1] || !S.E().ReadGuestU32(a[1], size) ||
            (size != sizeof(DIDEVICEOBJECTINSTANCEA) && size != kDIDEVICEOBJECTINSTANCEA_DX3_Size))
            return DIERR_INVALIDPARAM;
        const int i = FindObj(d, a[2], a[3]);
        if (i == -2) return DIERR_INVALIDPARAM;
        if (i < 0) return DIERR_OBJECTNOTFOUND;
        DIDEVICEOBJECTINSTANCEA doi{};
        FillObjectInstance(d, static_cast<size_t>(i), doi);
        doi.dwSize = size;
        return S.E().WriteGuestBytes(a[1], &doi, size) ? DI_OK : DIERR_INVALIDPARAM;
    });
    // 15 GetDeviceInfo(pdidi)
    s[15] = dev(2, [](State& S, Device& d, const uint32_t* a) -> uint32_t {
        uint32_t size = 0;
        if (!a[1] || !S.E().ReadGuestU32(a[1], size) || (size != sizeof(DIDEVICEINSTANCEA) && size != kDIDEVICEINSTANCEA_DX3_Size))
            return DIERR_INVALIDPARAM;
        DIDEVICEINSTANCEA ddi{};
        FillDeviceInstance(d.kind, ddi);
        ddi.dwSize = size;
        return S.E().WriteGuestBytes(a[1], &ddi, size) ? DI_OK : DIERR_INVALIDPARAM;
    });
    s[16] = Method(3, Ret(DI_OK));                 // RunControlPanel(hwndOwner, dwFlags): no panel on the Mac
    s[17] = Method(4, Ret(DI_OK));                 // Initialize(hinst, dwVersion, rguid): already initialized
    s[18] = Method(5, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // CreateEffect(rguid, lpeff, ppdeff, punkOuter)
        com::WriteOut(e, a[3], 0u);
        return DIERR_UNSUPPORTED;
    });
    s[19] = Method(4, Ret(DI_OK));                 // EnumEffects(lpCallback, pvRef, dwEffType): no effects
    s[20] = Method(3, Ret(DIERR_DEVICENOTREG));    // GetEffectInfo(pdei, rguid)
    s[21] = Method(2, Ret(DIERR_UNSUPPORTED));     // GetForceFeedbackState(pdwOut)
    s[22] = Method(2, Ret(DIERR_UNSUPPORTED));     // SendForceFeedbackCommand(dwFlags)
    s[23] = Method(4, Ret(DI_OK));                 // EnumCreatedEffectObjects(lpCallback, pvRef, fl): none
    s[24] = Method(2, Ret(DIERR_UNSUPPORTED));     // Escape(pesc)
    // 25 Poll(): refreshes the controller; keyboard and mouse need no polling (DI_NOEFFECT).
    s[25] = dev(1, [](State& S, Device& d, const uint32_t*) -> uint32_t {
        if (!d.acquired) return DIERR_NOTACQUIRED;
        const uint32_t hr = Update(S, d);
        if (hr != DI_OK) return hr;
        return d.kind == Kind::Joystick ? DI_OK : DI_NOEFFECT;
    });
    s[26] = Method(5, Ret(DIERR_UNSUPPORTED));     // SendDeviceData(cbObjectData, rgdod, pdwInOut, fl)
    s[27] = Method(5, Ret(DIERR_UNSUPPORTED));     // EnumEffectsInFile(lpszFileName, pec, pvRef, dwFlags)
    s[28] = Method(5, Ret(DIERR_UNSUPPORTED));     // WriteEffectToFile(lpszFileName, dwEntries, rgDiFileEft, dwFlags)
    s[29] = Method(4, Ret(DIERR_UNSUPPORTED));     // BuildActionMap(lpdiaf, lpszUserName, dwFlags): pendiente
    s[30] = Method(4, Ret(DIERR_UNSUPPORTED));     // SetActionMap(lpdiActionFormat, lptszUserName, dwFlags): pendiente
    s[31] = Method(2, Ret(DIERR_UNSUPPORTED));     // GetImageInfo(lpdiDevImageInfoHeader)
    return s;
}

// ---- IDirectInput8A ---------------------------------------------------------------------------

// Which device a GUID names: -1 for none of ours.
int KindOfGuid(const DI_GUID& g) {
    if (g == GUID_SysKeyboard) return static_cast<int>(Kind::Keyboard);
    if (g == GUID_SysMouse) return static_cast<int>(Kind::Mouse);
    if (g == GUID_Joystick || g == kGuidJoystickInstance) return static_cast<int>(Kind::Joystick);
    return -1;
}

uint32_t CreateDevice(const StatePtr& st, uint32_t guid_va, uint32_t out_va, uint32_t outer) {
    X86HybridExecutor& e = st->E();
    if (!out_va) return com::kE_POINTER;
    e.WriteGuestU32(out_va, 0u);
    DI_GUID g{};
    if (!ReadGuid(e, guid_va, g)) return DIERR_INVALIDPARAM;
    if (outer) return DIERR_NOAGGREGATION;
    const int k = KindOfGuid(g);
    if (k < 0) return DIERR_DEVICENOTREG;
    if (static_cast<Kind>(k) == Kind::Joystick && !JoystickPresent(*st)) return DIERR_DEVICENOTREG;
    Device d;
    d.id = st->next_id++;
    d.kind = static_cast<Kind>(k);
    d.app_off.assign(Objects(d.kind).size(), -1);
    d.axis_abs = d.kind == Kind::Joystick; // mouse axes start relative (SDK documentation)
    for (int i = 0; i < 8; ++i) {
        d.range_min[i] = 0;      // joystick axes default to 0..65535 (SDK documentation)
        d.range_max[i] = 65535;
        d.saturation[i] = 10000;
    }
    d.guest_obj = com::AllocComObject(e, st->vt_dev, d.id, 1u);
    if (!d.guest_obj) return DIERR_OUTOFMEMORY;
    e.WriteGuestU32(out_va, d.guest_obj);
    st->devices.emplace(d.id, std::move(d));
    return DI_OK;
}

uint32_t EnumDevices(const StatePtr& st, uint32_t dev_type, uint32_t cb, uint32_t ref, uint32_t flags) {
    if (!cb) return DIERR_INVALIDPARAM;
    std::vector<Kind> list;
    if (!(flags & DIEDFL_FORCEFEEDBACK)) { // nothing here has force feedback
        // Wine dinput_main.c order: mouse, keyboard, game controllers.
        const Kind order[3] = {Kind::Mouse, Kind::Keyboard, Kind::Joystick};
        const uint32_t t = dev_type & 0xFFu;
        for (Kind k : order) {
            if (k == Kind::Joystick && !JoystickPresent(*st)) continue;
            bool match = false;
            if (t == DI8DEVCLASS_ALL) match = true;
            else if (t == DI8DEVCLASS_POINTER) match = k == Kind::Mouse;
            else if (t == DI8DEVCLASS_KEYBOARD) match = k == Kind::Keyboard;
            else if (t == DI8DEVCLASS_GAMECTRL) match = k == Kind::Joystick;
            else if (t >= DI8DEVTYPE_DEVICE) match = (DevType(k) & 0xFFu) == t;
            if (match) list.push_back(k);
        }
    }
    const uint32_t scratch = st->scratch_ddi;
    return com::GuestEnum(st->E(), cb, list.size(),
                          [list, scratch, ref](X86HybridExecutor& e, size_t i) {
                              DIDEVICEINSTANCEA ddi{};
                              FillDeviceInstance(list[i], ddi);
                              e.WriteGuestBytes(scratch, &ddi, sizeof(ddi));
                              return std::vector<uint32_t>{scratch, ref};
                          },
                          nullptr, DI_OK);
}

std::vector<Handler> DirectInputSlots(const StatePtr& st) {
    std::vector<Handler> s(11);
    s[0] = Method(3, [](X86HybridExecutor& e, const uint32_t* a) -> uint32_t { // QueryInterface(riid, ppvObj)
        if (!a[2]) return com::kE_POINTER;
        e.WriteGuestU32(a[2], 0u);
        DI_GUID g{};
        if (!ReadGuid(e, a[1], g)) return DIERR_INVALIDPARAM;
        if (g != IID_IUnknown_DI && g != IID_IDirectInput8A) return DIERR_NOINTERFACE;
        AddRefObj(e, a[0]);
        e.WriteGuestU32(a[2], a[0]);
        return DI_OK;
    });
    s[1] = Method(1, [](X86HybridExecutor& e, const uint32_t* a) { return AddRefObj(e, a[0]); });
    s[2] = Method(1, [](X86HybridExecutor& e, const uint32_t* a) {
        bool freed = false;
        return ReleaseObj(e, a[0], freed);
    });
    // 3 CreateDevice(rguid, lplpDirectInputDevice, pUnkOuter)
    s[3] = Method(4, [st](X86HybridExecutor&, const uint32_t* a) { return CreateDevice(st, a[1], a[2], a[3]); });
    // 4 EnumDevices(dwDevType, lpCallback, pvRef, dwFlags)
    s[4] = Method(5, [st](X86HybridExecutor&, const uint32_t* a) { return EnumDevices(st, a[1], a[2], a[3], a[4]); });
    // 5 GetDeviceStatus(rguidInstance)
    s[5] = Method(2, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        DI_GUID g{};
        if (!ReadGuid(e, a[1], g)) return DIERR_INVALIDPARAM;
        const int k = KindOfGuid(g);
        if (k < 0) return DIERR_DEVICENOTREG;
        if (static_cast<Kind>(k) == Kind::Joystick && !JoystickPresent(*st)) return DI_NOTATTACHED;
        return DI_OK;
    });
    s[6] = Method(3, Ret(DI_OK)); // RunControlPanel(hwndOwner, dwFlags): no panel on the Mac
    // 7 Initialize(hinst, dwVersion)
    s[7] = Method(3, [](X86HybridExecutor&, const uint32_t* a) -> uint32_t {
        if (!a[1]) return DIERR_INVALIDPARAM;
        if (a[2] < DIRECTINPUT_VERSION_8) return DIERR_OLDDIRECTINPUTVERSION;
        if (a[2] > DIRECTINPUT_VERSION_8) return DIERR_BETADIRECTINPUTVERSION;
        return DI_OK;
    });
    s[8] = Method(4, Ret(DIERR_DEVICENOTREG)); // FindDevice(rguidClass, ptszName, pguidInstance)
    s[9] = Method(6, Ret(DIERR_UNSUPPORTED));  // EnumDevicesBySemantics(...): pendiente (action mapping)
    s[10] = Method(5, Ret(DIERR_UNSUPPORTED)); // ConfigureDevices(...): pendiente (action mapping)
    return s;
}

bool EnsureTables(const StatePtr& st) {
    if (st->tables_built) return true;
    X86HybridExecutor& e = st->E();
    st->vt_di = com::BuildTable(e, "IDirectInput8A", DirectInputSlots(st));
    st->vt_dev = com::BuildTable(e, "IDirectInputDevice8A", DeviceSlots(st));
    st->scratch_ddi = e.GuestAlloc(sizeof(DIDEVICEINSTANCEA));
    st->scratch_doi = e.GuestAlloc(sizeof(DIDEVICEOBJECTINSTANCEA));
    if (!st->vt_di || !st->vt_dev || !st->scratch_ddi || !st->scratch_doi) return false;
    st->tables_built = true;
    return true;
}

} // namespace

uint8_t DikFromSdlScancode(int sc) {
    // SDL_Scancode values are USB HID usages; DIK_* codes are PC set-1 scan codes (dinput.h).
    static const uint8_t kLetters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                         0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    if (sc >= 4 && sc <= 29) return kLetters[sc - 4];
    if (sc >= 30 && sc <= 38) return static_cast<uint8_t>(0x02 + (sc - 30)); // 1..9
    if (sc >= 58 && sc <= 67) return static_cast<uint8_t>(0x3B + (sc - 58)); // F1..F10
    switch (sc) {
    case 39: return 0x0B;  // 0
    case 40: return 0x1C;  // Return
    case 41: return 0x01;  // Escape
    case 42: return 0x0E;  // Backspace
    case 43: return 0x0F;  // Tab
    case 44: return 0x39;  // Space
    case 45: return 0x0C;  // -
    case 46: return 0x0D;  // =
    case 47: return 0x1A;  // [
    case 48: return 0x1B;  // ]
    case 49: return 0x2B;  // backslash
    case 50: return 0x2B;  // non-US # (same key position)
    case 51: return 0x27;  // ;
    case 52: return 0x28;  // '
    case 53: return 0x29;  // `
    case 54: return 0x33;  // ,
    case 55: return 0x34;  // .
    case 56: return 0x35;  // /
    case 57: return 0x3A;  // Caps Lock
    case 68: return 0x57;  // F11
    case 69: return 0x58;  // F12
    case 70: return 0xB7;  // Print Screen (DIK_SYSRQ)
    case 71: return 0x46;  // Scroll Lock
    case 72: return 0xC5;  // Pause
    case 73: return 0xD2;  // Insert
    case 74: return 0xC7;  // Home
    case 75: return 0xC9;  // Page Up
    case 76: return 0xD3;  // Delete
    case 77: return 0xCF;  // End
    case 78: return 0xD1;  // Page Down
    case 79: return 0xCD;  // Right
    case 80: return 0xCB;  // Left
    case 81: return 0xD0;  // Down
    case 82: return 0xC8;  // Up
    case 83: return 0x45;  // Num Lock / Clear
    case 84: return 0xB5;  // KP /
    case 85: return 0x37;  // KP *
    case 86: return 0x4A;  // KP -
    case 87: return 0x4E;  // KP +
    case 88: return 0x9C;  // KP Enter
    case 89: return 0x4F;  // KP 1
    case 90: return 0x50;  // KP 2
    case 91: return 0x51;  // KP 3
    case 92: return 0x4B;  // KP 4
    case 93: return 0x4C;  // KP 5
    case 94: return 0x4D;  // KP 6
    case 95: return 0x47;  // KP 7
    case 96: return 0x48;  // KP 8
    case 97: return 0x49;  // KP 9
    case 98: return 0x52;  // KP 0
    case 99: return 0x53;  // KP .
    case 100: return 0x56; // non-US backslash (DIK_OEM_102)
    case 101: return 0xDD; // Application
    case 102: return 0xDE; // Power
    case 103: return 0x8D; // KP =
    case 104: return 0x64; // F13
    case 105: return 0x65; // F14
    case 106: return 0x66; // F15
    case 127: return 0xA0; // Mute
    case 128: return 0xB0; // Volume Up
    case 129: return 0xAE; // Volume Down
    case 133: return 0xB3; // KP , (DIK_NUMPADCOMMA)
    case 135: return 0x73; // International1 (DIK_ABNT_C1 / JIS ro)
    case 136: return 0x70; // International2 (DIK_KANA)
    case 137: return 0x7D; // International3 (DIK_YEN)
    case 138: return 0x79; // International4 (DIK_CONVERT)
    case 139: return 0x7B; // International5 (DIK_NOCONVERT)
    case 224: return 0x1D; // Left Ctrl
    case 225: return 0x2A; // Left Shift
    case 226: return 0x38; // Left Alt / Option
    case 227: return 0xDB; // Left GUI / Command -> DIK_LWIN
    case 228: return 0x9D; // Right Ctrl
    case 229: return 0x36; // Right Shift
    case 230: return 0xB8; // Right Alt / Option
    case 231: return 0xDC; // Right GUI / Command -> DIK_RWIN
    default: return 0;
    }
}

void RegisterDInput8Shims(X86HybridExecutor& exec, DInputHostState* host_state) {
    auto st = std::make_shared<State>();
    st->exec = &exec;
    st->host = host_state;

    // DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter). Only the ANSI interface
    // exists here: IID_IDirectInput8W answers DIERR_NOINTERFACE. Argument checks follow Wine
    // dinput_main.c (E_POINTER for a NULL ppvOut, DIERR_INVALIDPARAM for a NULL hinst).
    exec.RegisterImportHandler("DirectInput8Create", Method(5, [st](X86HybridExecutor& e, const uint32_t* a) -> uint32_t {
        if (!a[3]) return com::kE_POINTER;
        e.WriteGuestU32(a[3], 0u);
        if (a[4]) return DIERR_NOAGGREGATION;
        DI_GUID g{};
        if (!ReadGuid(e, a[2], g)) return DIERR_INVALIDPARAM;
        if (g != IID_IDirectInput8A && g != IID_IUnknown_DI) {
            if (g == IID_IDirectInput8W) std::fprintf(stderr, "[dinput8] DirectInput8Create: IID_IDirectInput8W no implementado\n");
            return DIERR_NOINTERFACE;
        }
        if (!a[0]) return DIERR_INVALIDPARAM;
        if (a[1] < DIRECTINPUT_VERSION_8) return DIERR_OLDDIRECTINPUTVERSION;
        if (a[1] > DIRECTINPUT_VERSION_8) return DIERR_BETADIRECTINPUTVERSION;
        if (!EnsureTables(st)) return DIERR_OUTOFMEMORY;
        const uint32_t obj = com::AllocComObject(e, st->vt_di, 0u, 0u);
        if (!obj) return DIERR_OUTOFMEMORY;
        e.WriteGuestU32(a[3], obj);
        return DI_OK;
    }));
}

} // namespace macky
