// Windows keyboard model (see macky/win32_keyboard.hpp).
#include "macky/win32_keyboard.hpp"

#include "macky/win32_locale_data.hpp"
#include "macky/win32_system.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <cstring>

namespace macky::win32kbd {

namespace {

struct HidRow {
    uint8_t hid, vk, scancode;
    bool extended;
};

// HID usage -> VK / set-1 scancode / extended bit, as Windows reports them for a PC keyboard.
const HidRow kRows[] = {
    {4, 'A', 0x1E, false}, {5, 'B', 0x30, false}, {6, 'C', 0x2E, false}, {7, 'D', 0x20, false},
    {8, 'E', 0x12, false}, {9, 'F', 0x21, false}, {10, 'G', 0x22, false}, {11, 'H', 0x23, false},
    {12, 'I', 0x17, false}, {13, 'J', 0x24, false}, {14, 'K', 0x25, false}, {15, 'L', 0x26, false},
    {16, 'M', 0x32, false}, {17, 'N', 0x31, false}, {18, 'O', 0x18, false}, {19, 'P', 0x19, false},
    {20, 'Q', 0x10, false}, {21, 'R', 0x13, false}, {22, 'S', 0x1F, false}, {23, 'T', 0x14, false},
    {24, 'U', 0x16, false}, {25, 'V', 0x2F, false}, {26, 'W', 0x11, false}, {27, 'X', 0x2D, false},
    {28, 'Y', 0x15, false}, {29, 'Z', 0x2C, false},
    {30, '1', 0x02, false}, {31, '2', 0x03, false}, {32, '3', 0x04, false}, {33, '4', 0x05, false},
    {34, '5', 0x06, false}, {35, '6', 0x07, false}, {36, '7', 0x08, false}, {37, '8', 0x09, false},
    {38, '9', 0x0A, false}, {39, '0', 0x0B, false},
    {40, VK_RETURN, 0x1C, false}, {41, VK_ESCAPE, 0x01, false}, {42, VK_BACK, 0x0E, false},
    {43, VK_TAB, 0x0F, false}, {44, VK_SPACE, 0x39, false}, {45, VK_OEM_MINUS, 0x0C, false},
    {46, VK_OEM_PLUS, 0x0D, false}, {47, VK_OEM_4, 0x1A, false}, {48, VK_OEM_6, 0x1B, false},
    {49, VK_OEM_5, 0x2B, false}, {50, VK_OEM_5, 0x2B, false}, {51, VK_OEM_1, 0x27, false},
    {52, VK_OEM_7, 0x28, false}, {53, VK_OEM_3, 0x29, false}, {54, VK_OEM_COMMA, 0x33, false},
    {55, VK_OEM_PERIOD, 0x34, false}, {56, VK_OEM_2, 0x35, false}, {57, VK_CAPITAL, 0x3A, false},
    {58, 0x70, 0x3B, false}, {59, 0x71, 0x3C, false}, {60, 0x72, 0x3D, false}, {61, 0x73, 0x3E, false},
    {62, 0x74, 0x3F, false}, {63, 0x75, 0x40, false}, {64, 0x76, 0x41, false}, {65, 0x77, 0x42, false},
    {66, 0x78, 0x43, false}, {67, 0x79, 0x44, false}, {68, 0x7A, 0x57, false}, {69, 0x7B, 0x58, false},
    {70, 0x2C, 0x37, true},  // PrintScreen (VK_SNAPSHOT)
    {71, VK_SCROLL, 0x46, false}, {72, VK_PAUSE, 0x45, false},
    {73, 0x2D, 0x52, true},  // Insert
    {74, 0x24, 0x47, true},  // Home
    {75, 0x21, 0x49, true},  // PageUp
    {76, 0x2E, 0x53, true},  // Delete
    {77, 0x23, 0x4F, true},  // End
    {78, 0x22, 0x51, true},  // PageDown
    {79, 0x27, 0x4D, true}, {80, 0x25, 0x4B, true}, {81, 0x28, 0x50, true}, {82, 0x26, 0x48, true},
    {83, VK_NUMLOCK, 0x45, true}, {84, 0x6F, 0x35, true}, {85, 0x6A, 0x37, false}, {86, 0x6D, 0x4A, false},
    {87, 0x6B, 0x4E, false}, {88, VK_RETURN, 0x1C, true},
    {89, 0x61, 0x4F, false}, {90, 0x62, 0x50, false}, {91, 0x63, 0x51, false}, {92, 0x64, 0x4B, false},
    {93, 0x65, 0x4C, false}, {94, 0x66, 0x4D, false}, {95, 0x67, 0x47, false}, {96, 0x68, 0x48, false},
    {97, 0x69, 0x49, false}, {98, 0x60, 0x52, false}, {99, 0x6E, 0x53, false},
    {100, VK_OEM_102, 0x56, false},
    {101, 0x5D, 0x5D, true}, // Application (VK_APPS)
    {104, 0x7C, 0x64, false}, {105, 0x7D, 0x65, false}, {106, 0x7E, 0x66, false}, {107, 0x7F, 0x67, false},
    {108, 0x80, 0x68, false}, {109, 0x81, 0x69, false}, {110, 0x82, 0x6A, false}, {111, 0x83, 0x6B, false},
    {112, 0x84, 0x6C, false}, {113, 0x85, 0x6D, false}, {114, 0x86, 0x6E, false}, {115, 0x87, 0x76, false},
    {224, VK_LCONTROL, 0x1D, false}, {225, VK_LSHIFT, 0x2A, false}, {226, VK_LMENU, 0x38, false},
    {227, 0x5B, 0x5B, true}, // Left GUI (Command): VK_LWIN
    {228, VK_RCONTROL, 0x1D, true}, {229, VK_RSHIFT, 0x36, false}, {230, VK_RMENU, 0x38, true},
    {231, 0x5C, 0x5C, true}, // Right GUI: VK_RWIN
};

uint8_t GenericVk(uint8_t vk) {
    switch (vk) {
        case VK_LSHIFT: case VK_RSHIFT: return VK_SHIFT;
        case VK_LCONTROL: case VK_RCONTROL: return VK_CONTROL;
        case VK_LMENU: case VK_RMENU: return VK_MENU;
        default: return vk;
    }
}

const uint16_t kCp1252High[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};

bool IsLetterVk(uint32_t vk) { return vk >= 'A' && vk <= 'Z'; }

} // namespace

bool HidToKey(unsigned hid, KeyInfo& out) {
    for (const HidRow& r : kRows) {
        if (r.hid != hid) continue;
        out.vk = r.vk;
        out.msg_vk = GenericVk(r.vk);
        out.scancode = r.scancode;
        out.extended = r.extended;
        return true;
    }
    return false;
}

uint32_t MakeKeyLParam(uint32_t repeat, uint8_t scancode, bool extended, bool context_alt, bool prev_down, bool key_up) {
    return (repeat & 0xFFFFu) | (static_cast<uint32_t>(scancode) << 16) | (extended ? 1u << 24 : 0u) |
           (context_alt ? 1u << 29 : 0u) | (prev_down ? 1u << 30 : 0u) | (key_up ? 1u << 31 : 0u);
}

uint16_t Cp1252ToUtf16(uint8_t b) {
    return (b >= 0x80 && b <= 0x9F) ? kCp1252High[b - 0x80] : b;
}

bool Utf16ToCp1252(uint32_t cp, uint8_t& out) {
    if (cp < 0x80 || (cp >= 0xA0 && cp <= 0xFF)) { out = static_cast<uint8_t>(cp); return true; }
    for (uint32_t i = 0; i < 32; ++i) {
        if (kCp1252High[i] == cp && !(cp >= 0x80 && cp <= 0x9F)) { out = static_cast<uint8_t>(0x80 + i); return true; }
    }
    if (cp == 0x81 || cp == 0x8D || cp == 0x8F || cp == 0x90 || cp == 0x9D) { out = static_cast<uint8_t>(cp); return true; } // the five undefined slots
    return false;
}

namespace {

// Calls f(code point) for each character of a UTF-8 string; a malformed sequence is U+FFFD.
template <class F>
void ForEachCodePoint(const std::string& s, F f) {
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0xFFFDu;
        size_t len = 1;
        if (c < 0x80) cp = c;
        else if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1Fu; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0Fu; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07u; }
        if (len > 1) {
            if (i + len > s.size()) break;
            bool ok = true;
            for (size_t k = 1; k < len; ++k) {
                const uint8_t cc = static_cast<uint8_t>(s[i + k]);
                if ((cc & 0xC0) != 0x80) { ok = false; break; }
                cp = (cp << 6) | (cc & 0x3Fu);
            }
            if (!ok) { cp = 0xFFFDu; len = 1; }
        }
        i += len;
        f(cp);
    }
}

// One character in a Windows code page other than 1252 (CoreFoundation's tables, the ones the guest's
// MultiByteToWideChar uses too). 0 bytes when the page has no such character.
size_t EncodeAnsi(uint32_t cp, CFStringEncoding enc, uint8_t out[4]) {
    UniChar u[2];
    CFIndex n = 1;
    if (cp > 0xFFFFu) { cp -= 0x10000u; u[0] = static_cast<UniChar>(0xD800u + (cp >> 10)); u[1] = static_cast<UniChar>(0xDC00u + (cp & 0x3FFu)); n = 2; }
    else u[0] = static_cast<UniChar>(cp);
    CFStringRef str = CFStringCreateWithCharactersNoCopy(kCFAllocatorDefault, u, n, kCFAllocatorNull);
    if (!str) return 0;
    CFIndex used = 0;
    const CFIndex done = CFStringGetBytes(str, CFRangeMake(0, n), enc, 0, false, out, 4, &used);
    CFRelease(str);
    return done == n ? static_cast<size_t>(used) : 0u;
}

} // namespace

std::vector<uint8_t> Utf8ToCp1252Chars(const std::string& s) { return Utf8ToAnsiChars(s, 1252u); }

std::vector<uint8_t> Utf8ToAnsiChars(const std::string& s, uint32_t codepage) {
    std::vector<uint8_t> out;
    CFStringEncoding enc = kCFStringEncodingInvalidId;
    if (codepage != 1252u) enc = CFStringConvertWindowsCodepageToEncoding(codepage);
    if (enc != kCFStringEncodingInvalidId && !CFStringIsEncodingAvailable(enc)) enc = kCFStringEncodingInvalidId;
    ForEachCodePoint(s, [&](uint32_t cp) {
        if (cp < 0x20 || cp == 0x7F) return; // controls travel as key messages
        if (enc == kCFStringEncodingInvalidId) {
            uint8_t b = 0;
            out.push_back(Utf16ToCp1252(cp, b) ? b : static_cast<uint8_t>('?'));
            return;
        }
        uint8_t b[4];
        const size_t n = cp < 0x80 ? (b[0] = static_cast<uint8_t>(cp), 1u) : EncodeAnsi(cp, enc, b);
        if (n == 0) { out.push_back('?'); return; }
        out.insert(out.end(), b, b + n);
    });
    return out;
}

uint32_t GuestAnsiCodePage() {
    const uint32_t lcid = GetGuestLcid();
    const locale_data::LocaleId* id = locale_data::FindByLcid(lcid);
    if (!id) id = locale_data::FindByLcidOrLanguage(lcid);
    return id && id->acp ? id->acp : 1252u;
}

uint32_t GuestKeyboardLayout() {
    // Input language of the guest in the low word; the device layout stays US (0x0409), the one this
    // keyboard model maps (MapVirtualKey, ToAscii, key names). en-US gives 0x04090409, as before.
    return 0x04090000u | (GetGuestLcid() & 0xFFFFu);
}

uint8_t Cp1252Upper(uint8_t b) {
    if (b >= 'a' && b <= 'z') return static_cast<uint8_t>(b - 32);
    if (b >= 0xE0 && b <= 0xFE && b != 0xF7) return static_cast<uint8_t>(b - 32);
    if (b == 0x9C) return 0x8C;
    if (b == 0x9A) return 0x8A;
    if (b == 0x9E) return 0x8E;
    if (b == 0xFF) return 0x9F;
    return b;
}

uint8_t Cp1252Lower(uint8_t b) {
    if (b >= 'A' && b <= 'Z') return static_cast<uint8_t>(b + 32);
    if (b >= 0xC0 && b <= 0xDE && b != 0xD7) return static_cast<uint8_t>(b + 32);
    if (b == 0x8C) return 0x9C;
    if (b == 0x8A) return 0x9A;
    if (b == 0x8E) return 0x9E;
    if (b == 0x9F) return 0xFF;
    return b;
}

std::string LocaleInfoString(uint32_t lctype) {
    switch (lctype & 0xFFFFu) {
        case 0x0001: return "0409";                    // ILANGUAGE
        case 0x0002: return "English (United States)"; // SLANGUAGE
        case 0x1001: return "English";                 // SENGLANGUAGE
        case 0x0003: return "ENU";                     // SABBREVLANGNAME
        case 0x0004: return "English";                 // SNATIVELANGNAME
        case 0x0005: return "1";                       // ICOUNTRY
        case 0x0006: return "United States";           // SCOUNTRY
        case 0x1002: return "United States";           // SENGCOUNTRY
        case 0x0007: return "USA";                     // SABBREVCTRYNAME
        case 0x0008: return "United States";           // SNATIVECTRYNAME
        case 0x0009: return "0409";                    // IDEFAULTLANGUAGE
        case 0x000A: return "1";                       // IDEFAULTCOUNTRY
        case 0x000B: return "437";                     // IDEFAULTCODEPAGE (OEM)
        case 0x1004: return "1252";                    // IDEFAULTANSICODEPAGE
        case 0x1011: return "10000";                   // IDEFAULTMACCODEPAGE
        case 0x000C: return ",";                       // SLIST
        case 0x000D: return "1";                       // IMEASURE
        case 0x000E: return ".";                       // SDECIMAL
        case 0x000F: return ",";                       // STHOUSAND
        case 0x0010: return "3;0";                     // SGROUPING
        case 0x0011: return "2";                       // IDIGITS
        case 0x0012: return "1";                       // ILZERO
        case 0x0014: return "$";                       // SCURRENCY
        case 0x0015: return "USD";                     // SINTLSYMBOL
        case 0x0059: return "en";                      // SISO639LANGNAME
        case 0x005A: return "US";                      // SISO3166CTRYNAME
        default: return "";
    }
}

uint8_t UsLayoutChar(uint8_t vk, bool shift) {
    if (IsLetterVk(vk)) return shift ? vk : static_cast<uint8_t>(vk + 32);
    if (vk >= '0' && vk <= '9') {
        static const char kShifted[] = ")!@#$%^&*(";
        return shift ? static_cast<uint8_t>(kShifted[vk - '0']) : vk;
    }
    if (vk >= 0x60 && vk <= 0x69) return static_cast<uint8_t>('0' + (vk - 0x60));
    switch (vk) {
        case VK_SPACE: return ' ';
        case 0x6A: return '*';
        case 0x6B: return '+';
        case 0x6D: return '-';
        case 0x6E: return '.';
        case 0x6F: return '/';
        case VK_OEM_1: return shift ? ':' : ';';
        case VK_OEM_PLUS: return shift ? '+' : '=';
        case VK_OEM_COMMA: return shift ? '<' : ',';
        case VK_OEM_MINUS: return shift ? '_' : '-';
        case VK_OEM_PERIOD: return shift ? '>' : '.';
        case VK_OEM_2: return shift ? '?' : '/';
        case VK_OEM_3: return shift ? '~' : '`';
        case VK_OEM_4: return shift ? '{' : '[';
        case VK_OEM_5: case VK_OEM_102: return shift ? '|' : '\\';
        case VK_OEM_6: return shift ? '}' : ']';
        case VK_OEM_7: return shift ? '"' : '\'';
        default: return 0;
    }
}

uint32_t MapVirtualKeyUs(uint32_t code, uint32_t type) {
    switch (type) {
        case 0: { // VK -> scancode
            const uint32_t vk = code & 0xFFu;
            if (vk == VK_SHIFT) return 0x2A;
            if (vk == VK_CONTROL) return 0x1D;
            if (vk == VK_MENU) return 0x38;
            for (const HidRow& r : kRows) if (r.vk == vk) return r.scancode;
            return 0;
        }
        case 1: case 3: { // scancode -> VK
            const bool ext = (code & 0xFF00u) == 0xE000u;
            const uint32_t sc = code & 0xFFu;
            if (!ext && sc >= 0x47 && sc <= 0x53 && sc != 0x4A && sc != 0x4E) {
                static const uint8_t kNav[] = {0x24, 0x26, 0x21, 0, 0x25, 0x0C, 0x27, 0, 0x23, 0x28, 0x22, 0x2D, 0x2E};
                return kNav[sc - 0x47];
            }
            for (const HidRow& r : kRows) {
                if (r.scancode != sc || r.extended != ext) continue;
                if (r.vk >= 0x60 && r.vk <= 0x6F && sc != 0x37 && sc != 0x4A && sc != 0x4E && !ext) continue;
                return type == 1 ? GenericVk(r.vk) : r.vk;
            }
            return 0;
        }
        case 2: { // VK -> unshifted char, letters upper case
            const uint32_t vk = code & 0xFFu;
            if (IsLetterVk(vk)) return vk;
            return UsLayoutChar(static_cast<uint8_t>(vk), false);
        }
        default: return 0;
    }
}

uint16_t VkKeyScanUs(uint8_t ch) {
    for (uint32_t vk = 0x20; vk <= 0xE2; ++vk) {
        if (vk >= 0x60 && vk <= 0x6F) continue; // numpad duplicates the main block
        for (uint32_t shift = 0; shift < 2; ++shift) {
            if (UsLayoutChar(static_cast<uint8_t>(vk), shift != 0) == ch && ch != 0) {
                return static_cast<uint16_t>(vk | (shift << 8));
            }
        }
    }
    if (ch >= 1 && ch <= 26) return static_cast<uint16_t>(('A' + ch - 1) | (2u << 8)); // Ctrl+letter
    return 0xFFFFu;
}

int ToAsciiUs(uint32_t vk, const uint8_t state[256], uint8_t& out) {
    const bool shift = (state[VK_SHIFT] & 0x80) != 0;
    const bool ctrl = (state[VK_CONTROL] & 0x80) != 0;
    const bool caps = (state[VK_CAPITAL] & 0x01) != 0;
    if (vk > 0xFF) return 0;
    if (ctrl && IsLetterVk(vk)) { out = static_cast<uint8_t>(vk - 'A' + 1); return 1; }
    if (vk == VK_RETURN) { out = ctrl ? 0x0A : 0x0D; return 1; }
    if (vk == VK_BACK) { out = ctrl ? 0x7F : 0x08; return 1; }
    if (vk == VK_TAB) { out = 0x09; return 1; }
    if (vk == VK_ESCAPE) { out = 0x1B; return 1; }
    const bool eff = IsLetterVk(vk) ? (shift != caps) : shift;
    const uint8_t c = UsLayoutChar(static_cast<uint8_t>(vk), eff);
    if (!c) return 0;
    out = c;
    return 1;
}

// ---- KeyStateTable ----

uint8_t KeyStateTable::SpecificVk(uint32_t vk, uint32_t lparam) {
    const bool ext = (lparam & (1u << 24)) != 0;
    const uint32_t sc = (lparam >> 16) & 0xFFu;
    switch (vk) {
        case VK_SHIFT: return sc == 0x36 ? VK_RSHIFT : VK_LSHIFT;
        case VK_CONTROL: return ext ? VK_RCONTROL : VK_LCONTROL;
        case VK_MENU: return ext ? VK_RMENU : VK_LMENU;
        default: return static_cast<uint8_t>(vk);
    }
}

void KeyStateTable::OnInputMessage(uint32_t message, uint32_t wparam, uint32_t lparam) {
    auto set = [&](uint8_t vk, bool is_down) {
        down_[vk] = is_down ? 1 : 0;
        const uint8_t g = GenericVk(vk);
        if (g != vk) {
            const uint8_t l = g == VK_SHIFT ? VK_LSHIFT : g == VK_CONTROL ? VK_LCONTROL : VK_LMENU;
            down_[g] = (down_[l] || down_[l + 1]) ? 1 : 0;
        }
    };
    switch (message) {
        case WM_KEYDOWN: case WM_SYSKEYDOWN: {
            const uint8_t vk = SpecificVk(wparam & 0xFFu, lparam);
            const bool repeat = (lparam & (1u << 30)) != 0;
            if (!repeat && (vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL)) toggle_[vk] ^= 1;
            set(vk, true);
            break;
        }
        case WM_KEYUP: case WM_SYSKEYUP:
            set(SpecificVk(wparam & 0xFFu, lparam), false);
            break;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: down_[VK_LBUTTON] = 1; break;
        case WM_LBUTTONUP: down_[VK_LBUTTON] = 0; break;
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: down_[VK_RBUTTON] = 1; break;
        case WM_RBUTTONUP: down_[VK_RBUTTON] = 0; break;
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: down_[VK_MBUTTON] = 1; break;
        case WM_MBUTTONUP: down_[VK_MBUTTON] = 0; break;
        case WM_ACTIVATEAPP:
            if (wparam == 0) ReleaseAll();
            break;
        default: break;
    }
}

void KeyStateTable::ReleaseAll() { down_.fill(0); }

void KeyStateTable::SetToggle(uint32_t vk, bool on) {
    if (vk < 256) toggle_[vk] = on ? 1 : 0;
}

int16_t KeyStateTable::GetKeyState(uint32_t vk) const {
    if (vk > 0xFF) return 0;
    uint16_t r = 0;
    if (down_[vk]) r |= 0x8000u;
    if (toggle_[vk]) r |= 0x0001u;
    return static_cast<int16_t>(r);
}

void KeyStateTable::GetKeyboardState(uint8_t out[256]) const {
    for (size_t i = 0; i < 256; ++i) out[i] = static_cast<uint8_t>((down_[i] ? 0x80 : 0) | (toggle_[i] ? 0x01 : 0));
}

// ---- HostKeyboard ----

namespace {
// Guest modifier keys: left/right Shift, Ctrl, Alt, as the HID usage that names each one.
constexpr unsigned kModHid[HostKeyboard::kModSlots] = {225, 229, 224, 228, 226, 230};
constexpr unsigned kHidZ = 29, kHidY = 28;
constexpr int kSlotLShift = 0, kSlotRShift = 1, kSlotLCtrl = 2, kSlotRCtrl = 3;
} // namespace

int HostKeyboard::ModSlot(unsigned hid) const {
    for (int s = 0; s < kModSlots; ++s) {
        if (kModHid[s] == hid) return s;
    }
    if (profile_.cmd_as_ctrl && hid == 227) return kSlotLCtrl; // left Cmd is the left Ctrl
    if (profile_.cmd_as_ctrl && hid == 231) return kSlotRCtrl;
    return -1;
}

bool HostKeyboard::SlotHeld(int slot) const {
    if (down_[kModHid[slot]]) return true;
    if (profile_.cmd_as_ctrl && slot == kSlotLCtrl) return down_[227];
    if (profile_.cmd_as_ctrl && slot == kSlotRCtrl) return down_[231];
    return false;
}

bool HostKeyboard::CmdDown() const { return down_[227] || down_[231]; }

void HostKeyboard::Emit(const KeyInfo& ki, bool down, bool repeat, std::vector<PostedMessage>& out) {
    // Modifiers as the guest sees them (a Mac chord may have lifted one for its key).
    const bool alt = guest_mod_[4] || guest_mod_[5];
    const bool ctrl = guest_mod_[kSlotLCtrl] || guest_mod_[kSlotRCtrl];
    const bool is_alt_key = ki.msg_vk == VK_MENU;
    // Alt held without Ctrl (Ctrl+Alt is AltGr) makes the key message a "system" one; so do F10
    // and the Alt key itself (Windows posts WM_SYSKEYDOWN/UP for it).
    const bool sys = profile_.sys_messages && (is_alt_key || (alt && !ctrl) || ki.vk == VK_F10);
    const bool context = profile_.sys_messages && (down ? (alt && !ctrl) || is_alt_key : (alt && !ctrl && !is_alt_key));
    const uint32_t lp = MakeKeyLParam(1, ki.scancode, ki.extended, context, down ? repeat : true, !down);
    out.push_back({down ? (sys ? WM_SYSKEYDOWN : WM_KEYDOWN) : (sys ? WM_SYSKEYUP : WM_KEYUP), ki.msg_vk, lp});
    if (!down) return;
    last_lparam_ = lp;
    if (!profile_.control_chars) return;
    // Control characters Windows delivers through WM_CHAR (TranslateMessage on the key message).
    uint8_t ch = 0;
    switch (ki.msg_vk) {
        case VK_BACK: ch = ctrl ? 0x7F : 0x08; break;
        case VK_TAB: ch = 0x09; break;
        case VK_RETURN: ch = ctrl ? 0x0A : 0x0D; break;
        case VK_ESCAPE: ch = 0x1B; break;
        default:
            if (ctrl && !alt) {
                if (ki.msg_vk >= 'A' && ki.msg_vk <= 'Z') ch = static_cast<uint8_t>(ki.msg_vk - 'A' + 1);
                else if (ki.msg_vk == VK_OEM_4) ch = 0x1B;
                else if (ki.msg_vk == VK_OEM_5) ch = 0x1C;
                else if (ki.msg_vk == VK_OEM_6) ch = 0x1D;
                else if (ki.msg_vk == VK_SPACE) ch = 0x20;
            }
            break;
    }
    if (ch) out.push_back({sys ? WM_SYSCHAR : WM_CHAR, ch, lp & ~(1u << 31)});
}

void HostKeyboard::SetGuestMod(int slot, bool down, std::vector<PostedMessage>& out) {
    if (guest_mod_[slot] == down) return;
    guest_mod_[slot] = down;
    KeyInfo ki;
    HidToKey(kModHid[slot], ki);
    Emit(ki, down, false, out);
}

unsigned HostKeyboard::MacChord(unsigned hid) const {
    if (!profile_.mac_chords || !CmdDown()) return 0;
    if (down_[224] || down_[228] || AltDown()) return 0; // real Control or Option: not a Mac edit chord
    const bool shift = down_[225] || down_[229];
    return hid == kHidZ && shift ? kHidY : 0; // Cmd+Shift+Z: redo, which the guest knows as Ctrl+Y
}

void HostKeyboard::OnKey(unsigned hid, bool down, bool sdl_repeat, std::vector<PostedMessage>& out) {
    KeyInfo ki;
    if (hid >= down_.size() || !HidToKey(hid, ki)) return;
    if (profile_.mac_f13_f15 && hid >= 70 && hid <= 72) { // PrintScreen/ScrollLock/Pause = F13..F15 on a Mac
        ki.vk = ki.msg_vk = static_cast<uint8_t>(0x7C + (hid - 70));
        ki.scancode = static_cast<uint8_t>(0x64 + (hid - 70));
        ki.extended = false;
    }
    const bool was_down = down_[hid];
    const bool repeat = down && (was_down || sdl_repeat);
    down_[hid] = down;

    // Modifiers. Each guest modifier (left/right Shift, Ctrl, Alt) goes down with the first host key
    // that holds it and up with the last one: with Cmd as Ctrl, real Ctrl and Cmd share one guest
    // Ctrl, so releasing one while the other is held does not cut it. A modifier a Mac chord lifted
    // stays up for the guest until the chord key is released.
    if (const int slot = ModSlot(hid); slot >= 0) {
        const bool want = SlotHeld(slot) && !chord_lifted_[slot];
        if (want != guest_mod_[slot]) {
            guest_mod_[slot] = want;
            KeyInfo mk;
            HidToKey(kModHid[slot], mk);
            Emit(mk, want, false, out);
        } else if (down && repeat && want) {
            KeyInfo mk;
            HidToKey(kModHid[slot], mk);
            Emit(mk, true, true, out);
        }
        return;
    }

    // Mac edit chord: the key the game binds. Shift, which must not be seen with it, is lifted for the
    // guest before the key and put back after it.
    if (down && !repeat && chord_hid_ == 0) {
        if (const unsigned target = MacChord(hid)) {
            chord_hid_ = hid;
            HidToKey(target, chord_key_);
            for (int s : {kSlotLShift, kSlotRShift}) {
                chord_lifted_[s] = guest_mod_[s];
                if (chord_lifted_[s]) SetGuestMod(s, false, out);
            }
            Emit(chord_key_, true, false, out);
            return;
        }
    }
    if (chord_hid_ != 0 && hid == chord_hid_) {
        Emit(chord_key_, down, repeat, out);
        if (down) return;
        chord_hid_ = 0;
        for (int s = 0; s < kModSlots; ++s) {
            if (!chord_lifted_[s]) continue;
            chord_lifted_[s] = false;
            if (!drop_lifted_) SetGuestMod(s, SlotHeld(s), out);
        }
        return;
    }
    Emit(ki, down, repeat, out);
}

void HostKeyboard::OnText(const std::string& utf8, std::vector<PostedMessage>& out) {
    // Option on a Mac plays AltGr here: the OS already composed the character, so it is a plain
    // WM_CHAR even while Alt is down.
    const uint32_t lp = last_lparam_ & ~((1u << 31) | (1u << 29));
    // One WM_CHAR per byte in the guest's ANSI page, the page an ANSI window gets: a double-byte
    // character (932/936/949/950) arrives as two, lead byte first, as DefWindowProcA sends WM_IME_CHAR.
    for (uint8_t b : Utf8ToAnsiChars(utf8, GuestAnsiCodePage())) out.push_back({WM_CHAR, b, lp});
}

void HostKeyboard::OnFocusLost(std::vector<PostedMessage>& out) {
    // A chord key first, without putting back the modifiers it lifted: they are released next anyway.
    drop_lifted_ = true;
    if (chord_hid_ != 0) OnKey(chord_hid_, false, false, out);
    drop_lifted_ = false;
    for (unsigned hid = 0; hid < down_.size(); ++hid) {
        if (!down_[hid]) continue;
        OnKey(hid, false, false, out);
    }
}

// Key names as Windows' US layout reports them (GetKeyNameText). Codes without an entry are
// valid DIK_* values whose name is still pending.
const char* KeyNameUs(uint32_t dik) {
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


} // namespace macky::win32kbd
