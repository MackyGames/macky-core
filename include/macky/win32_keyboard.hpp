#pragma once
// Windows keyboard model shared by every port: host key (SDL/HID usage) -> VK, scancode and
// lParam as Windows builds them, WM_CHAR from host text input in the guest ANSI code page
// (the guest language's: cp1252 for en-US), the GetKeyState/GetAsyncKeyState/GetKeyboardState table, MapVirtualKey, and the
// locale strings a game reads to pick its code page.
//
// Who generates WM_CHAR: the host, from the text the OS already composed (SDL_TEXTINPUT:
// dead keys, Option combinations, Spanish/other layouts, IME), plus the control characters
// Windows also delivers through WM_CHAR (Backspace, Tab, Enter, Esc, Ctrl+letter).
// TranslateMessage in the guest therefore only reports the key message as translated and posts
// nothing, so a character never arrives twice. Rebuilding text from VK + Shift state in the
// guest would need the host layout (a US map breaks on es-ES, dead keys and IME).
//
// SDL_Scancode values are the USB HID usage ids, so no SDL header is needed here.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace macky::win32kbd {

constexpr uint32_t WM_KEYDOWN = 0x0100, WM_KEYUP = 0x0101, WM_CHAR = 0x0102, WM_DEADCHAR = 0x0103,
                   WM_SYSKEYDOWN = 0x0104, WM_SYSKEYUP = 0x0105, WM_SYSCHAR = 0x0106,
                   WM_ACTIVATEAPP = 0x001C, WM_LBUTTONDOWN = 0x0201, WM_LBUTTONUP = 0x0202,
                   WM_RBUTTONDOWN = 0x0204, WM_RBUTTONUP = 0x0205, WM_MBUTTONDOWN = 0x0207,
                   WM_MBUTTONUP = 0x0208, WM_LBUTTONDBLCLK = 0x0203, WM_RBUTTONDBLCLK = 0x0206,
                   WM_MBUTTONDBLCLK = 0x0209;

constexpr uint8_t VK_LBUTTON = 0x01, VK_RBUTTON = 0x02, VK_MBUTTON = 0x04, VK_BACK = 0x08, VK_TAB = 0x09,
                  VK_RETURN = 0x0D, VK_SHIFT = 0x10, VK_CONTROL = 0x11, VK_MENU = 0x12, VK_PAUSE = 0x13,
                  VK_CAPITAL = 0x14, VK_ESCAPE = 0x1B, VK_SPACE = 0x20, VK_F10 = 0x79, VK_NUMLOCK = 0x90,
                  VK_SCROLL = 0x91, VK_LSHIFT = 0xA0, VK_RSHIFT = 0xA1, VK_LCONTROL = 0xA2,
                  VK_RCONTROL = 0xA3, VK_LMENU = 0xA4, VK_RMENU = 0xA5, VK_OEM_1 = 0xBA, VK_OEM_PLUS = 0xBB,
                  VK_OEM_COMMA = 0xBC, VK_OEM_MINUS = 0xBD, VK_OEM_PERIOD = 0xBE, VK_OEM_2 = 0xBF,
                  VK_OEM_3 = 0xC0, VK_OEM_4 = 0xDB, VK_OEM_5 = 0xDC, VK_OEM_6 = 0xDD, VK_OEM_7 = 0xDE,
                  VK_OEM_102 = 0xE2;

struct KeyInfo {
    uint8_t vk = 0;       // specific VK (VK_LSHIFT, VK_RCONTROL...) as GetKeyState sees it
    uint8_t msg_vk = 0;   // VK in wParam of WM_KEYDOWN: generic VK_SHIFT/CONTROL/MENU for modifiers
    uint8_t scancode = 0; // set-1 make code (lParam bits 16-23)
    bool extended = false; // lParam bit 24
};

// Key for a HID usage id (SDL_Scancode). False for keys Windows has no VK for.
bool HidToKey(unsigned hid, KeyInfo& out);

// lParam of WM_KEYDOWN/WM_KEYUP/WM_SYSKEY*/WM_CHAR: bits 0-15 repeat count, 16-23 scancode,
// 24 extended, 29 context (Alt held), 30 previous state (down before), 31 transition (key up).
uint32_t MakeKeyLParam(uint32_t repeat, uint8_t scancode, bool extended, bool context_alt, bool prev_down, bool key_up);

// ---- Guest ANSI code page (Windows-1252 and the guest language's page) ----
// Windows-1252 byte -> Unicode (0x81, 0x8D, 0x8F, 0x90, 0x9D map to themselves, as in Windows).
uint16_t Cp1252ToUtf16(uint8_t b);
// Unicode -> cp1252 byte; false when the code page has no such character.
bool Utf16ToCp1252(uint32_t cp, uint8_t& out);
// UTF-8 -> cp1252 bytes, unmappable characters become '?' (WideCharToMultiByte's default char).
// Control characters (< 0x20, 0x7F) are dropped: they travel as key messages, not as text.
std::vector<uint8_t> Utf8ToCp1252Chars(const std::string& utf8);
// UTF-8 -> bytes in a Windows ANSI code page (1252, 1250, 1251, 874, 932, 936, 949, 950...): a double-byte
// character gives its lead and trail bytes; unmappable characters become '?'; controls are dropped as above.
// A page macOS cannot convert falls back to cp1252.
std::vector<uint8_t> Utf8ToAnsiChars(const std::string& utf8, uint32_t codepage);
// ANSI code page of the guest language (GetGuestLcid; macky::locale_data), 1252 if unknown.
uint32_t GuestAnsiCodePage();
// HKL GetKeyboardLayout returns: the guest language over the US device layout (en-US: 0x04090409).
uint32_t GuestKeyboardLayout();
uint8_t Cp1252Upper(uint8_t b); // CharUpperA on cp1252
uint8_t Cp1252Lower(uint8_t b);

// String GetLocaleInfoA returns for the en-US guest locale (empty when LCTYPE is not modelled).
// IDEFAULTANSICODEPAGE (0x1004) is "1252": Sims 2 does atol() on it to pick its text code page,
// and 0 makes it silently drop every typed character (0x6972d3 -> 0x412273 returns false for 0x10).
std::string LocaleInfoString(uint32_t lctype);

// ---- Layout-dependent helpers for the guest's US keyboard (GetKeyboardLayout = 0x04090409) ----
// Character of `vk` on a US layout (0 when it makes none).
uint8_t UsLayoutChar(uint8_t vk, bool shift);
// MapVirtualKey(code, type): 0 VK->scancode, 1 scancode->VK, 2 VK->char, 3 scancode->VK (L/R).
uint32_t MapVirtualKeyUs(uint32_t code, uint32_t type);
// GetKeyNameText on the US layout: name of a key by its DirectInput code (scancode | 0x80 when
// extended, the same as lParam bits 16-24). "" for codes without a name.
const char* KeyNameUs(uint32_t dik);
// VkKeyScan: LOBYTE vk, HIBYTE shift state (1 shift, 2 ctrl, 4 alt); 0xFFFF when unmapped.
uint16_t VkKeyScanUs(uint8_t ch);
// ToAscii for the guest layout: bytes produced (0 or 1) using `down` (GetKeyboardState layout).
int ToAsciiUs(uint32_t vk, const uint8_t state[256], uint8_t& out);

// ---- Key state table (GetKeyState / GetAsyncKeyState / GetKeyboardState) ----
class KeyStateTable {
public:
    // Feed key messages (WM_KEYDOWN.. WM_SYSKEYUP), mouse-button messages and WM_ACTIVATEAPP.
    void OnInputMessage(uint32_t message, uint32_t wparam, uint32_t lparam);
    void ReleaseAll();                       // focus lost: no key stays down
    void SetToggle(uint32_t vk, bool on);    // Caps/Num/Scroll lock
    // SHORT as Windows returns: bit 15 key down, bit 0 toggled (lock keys).
    int16_t GetKeyState(uint32_t vk) const;
    // GetKeyboardState layout: bit 7 down, bit 0 toggle.
    void GetKeyboardState(uint8_t out[256]) const;
private:
    static uint8_t SpecificVk(uint32_t message_vk, uint32_t lparam);
    std::array<uint8_t, 256> down_{};
    std::array<uint8_t, 256> toggle_{};
};

// ---- Host side: SDL events -> guest window messages ----
struct PostedMessage {
    uint32_t message = 0, wparam = 0, lparam = 0;
};

// How the host keyboard is presented to the guest. Defaults are faithful to a Windows PC; a port
// of a game that also shipped natively on the Mac can ask for that port's behaviour.
struct KeyboardProfile {
    // Cmd (left/right GUI) acts as Ctrl (VK_CONTROL, scancode 0x1D): Cmd+C/V/X/A, Cmd+Shift+C.
    // Cmd+Q/H/M never get here, the app menu takes them first.
    bool cmd_as_ctrl = false;
    // Backspace, Tab, Enter, Esc and Ctrl+letter also send WM_CHAR with the control code, as
    // TranslateMessage does on Windows. Off: only WM_KEYDOWN/UP, text stays WM_CHAR.
    bool control_chars = true;
    // Alt held (or F10) turns key messages into WM_SYSKEY*/WM_SYSCHAR. Off: always WM_KEYDOWN/UP
    // (Option on a Mac composes characters, it is not a menu accelerator).
    bool sys_messages = true;
    // Mac keyboards have F13-F15 where a PC has PrintScreen/ScrollLock/Pause (SDL reports the PC
    // names): send VK_F13..VK_F15.
    bool mac_f13_f15 = false;
    // Mac edit chord sent as the keys a Windows game binds (needs cmd_as_ctrl): Cmd+Shift+Z (redo)
    // arrives as Ctrl+Y, with Shift lifted for the guest while the key is held.
    bool mac_chords = false;
    // Profile of the Mac release of The Sims 2 (Aspyr), documented in
    // sims2-mac/knowledge/exe/teclado-aspyr.md (cmd_as_ctrl and mac_chords are our choice, not Aspyr's).
    static KeyboardProfile Sims2Mac() { return {true, false, false, true, true}; }
};

class HostKeyboard {
public:
    void SetProfile(const KeyboardProfile& p) { profile_ = p; }
    const KeyboardProfile& profile() const { return profile_; }
    // SDL_KEYDOWN/SDL_KEYUP. `hid` is SDL_Scancode, `sdl_repeat` event.key.repeat.
    void OnKey(unsigned hid, bool down, bool sdl_repeat, std::vector<PostedMessage>& out);
    // SDL_TEXTINPUT (UTF-8): WM_CHAR per byte in the guest's ANSI code page (GuestAnsiCodePage; a
    // double-byte character makes two). Follows the SDL_KEYDOWN that made it.
    void OnText(const std::string& utf8, std::vector<PostedMessage>& out);
    // Window lost focus: WM_KEYUP for every key still down.
    void OnFocusLost(std::vector<PostedMessage>& out);
    // Host keys held (Option; Control or, with cmd_as_ctrl, Cmd).
    bool AltDown() const { return down_[0xE2] || down_[0xE6]; }
    bool CtrlDown() const {
        return down_[0xE0] || down_[0xE4] || (profile_.cmd_as_ctrl && (down_[0xE3] || down_[0xE7]));
    }
    static constexpr int kModSlots = 6; // guest left/right Shift, Ctrl, Alt
private:
    int ModSlot(unsigned hid) const;   // guest modifier a host key holds, -1 for none
    bool SlotHeld(int slot) const;      // some host key holds that guest modifier
    bool CmdDown() const;
    unsigned MacChord(unsigned hid) const; // HID the guest gets for a Mac chord on `hid`, 0 for none
    void SetGuestMod(int slot, bool down, std::vector<PostedMessage>& out);
    void Emit(const KeyInfo& ki, bool down, bool repeat, std::vector<PostedMessage>& out);
    KeyboardProfile profile_;
    std::array<bool, 256> down_{};
    std::array<bool, kModSlots> guest_mod_{};    // modifier down as the guest last saw it
    std::array<bool, kModSlots> chord_lifted_{}; // lifted for the guest while the chord key is held
    unsigned chord_hid_ = 0;                     // host key of the active Mac chord
    KeyInfo chord_key_{};                        // key the guest gets for it
    bool drop_lifted_ = false;                   // focus lost: do not put lifted modifiers back
    uint32_t last_lparam_ = 1;
};

} // namespace macky::win32kbd
