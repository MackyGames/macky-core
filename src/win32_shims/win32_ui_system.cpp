// Pure host logic behind the USER32 / OLE32 / SHELL32 system shims (see macky/win32_ui_system.hpp).
#include "macky/win32_ui_system.hpp"

#include <cstring>
#include <mutex>
#include <vector>

namespace macky {

uint32_t GuestSystemMetric(uint32_t index, uint32_t w, uint32_t h) {
    constexpr uint32_t kCaption = 23u; // SM_CYCAPTION, Windows 10 at 96 dpi
    switch (index) {
        case 0: return w;            // SM_CXSCREEN
        case 1: return h;            // SM_CYSCREEN
        case 2: return 17u;          // SM_CXVSCROLL
        case 3: return 17u;          // SM_CYHSCROLL
        case 4: return kCaption;     // SM_CYCAPTION
        case 5: case 6: return 1u;   // SM_CXBORDER, SM_CYBORDER
        case 7: case 8: return 3u;   // SM_CXDLGFRAME (= SM_CXFIXEDFRAME), SM_CYDLGFRAME
        case 9: case 10: return 17u; // SM_CYVTHUMB, SM_CXHTHUMB
        case 11: case 12: return 32u; // SM_CXICON, SM_CYICON
        case 13: case 14: return 32u; // SM_CXCURSOR, SM_CYCURSOR
        case 15: return 20u;         // SM_CYMENU
        case 16: return w;           // SM_CXFULLSCREEN: work area == screen here
        case 17: return h > kCaption ? h - kCaption : 0u; // SM_CYFULLSCREEN: work area minus caption
        case 18: return 0u;          // SM_CYKANJIWINDOW
        case 19: return 1u;          // SM_MOUSEPRESENT
        case 20: case 21: return 17u; // SM_CYVSCROLL, SM_CXHSCROLL
        case 22: return 0u;          // SM_DEBUG
        // SM_SWAPBUTTON: SDL already reports the Mac's primary/secondary button as left/right, so the
        // guest must not swap them a second time.
        case 23: return 0u;
        case 28: return 136u;        // SM_CXMIN
        case 29: return 39u;         // SM_CYMIN
        case 30: case 31: return 22u; // SM_CXSIZE, SM_CYSIZE
        case 32: case 33: return 4u; // SM_CXSIZEFRAME, SM_CYSIZEFRAME
        case 34: return 136u;        // SM_CXMINTRACK
        case 35: return 39u;         // SM_CYMINTRACK
        case 36: case 37: return 4u; // SM_CXDOUBLECLK, SM_CYDOUBLECLK
        case 38: case 39: return 75u; // SM_CXICONSPACING, SM_CYICONSPACING
        case 40: return 0u;          // SM_MENUDROPALIGNMENT
        case 41: return 0u;          // SM_PENWINDOWS
        case 42: return 0u;          // SM_DBCSENABLED
        case 43: return 3u;          // SM_CMOUSEBUTTONS
        case 44: return 0u;          // SM_SECURE
        case 45: case 46: return 2u; // SM_CXEDGE, SM_CYEDGE
        case 47: return 160u;        // SM_CXMINSPACING
        case 48: return 24u;         // SM_CYMINSPACING
        case 49: case 50: return 16u; // SM_CXSMICON, SM_CYSMICON
        case 51: return 22u;         // SM_CYSMCAPTION
        case 52: case 53: return 22u; // SM_CXSMSIZE, SM_CYSMSIZE
        case 54: case 55: return 18u; // SM_CXMENUSIZE, SM_CYMENUSIZE
        case 56: return 8u;          // SM_ARRANGE (ARW_HIDE)
        case 57: return 160u;        // SM_CXMINIMIZED
        case 58: return 28u;         // SM_CYMINIMIZED
        case 59: return w;           // SM_CXMAXTRACK
        case 60: return h;           // SM_CYMAXTRACK
        case 61: return w;           // SM_CXMAXIMIZED
        case 62: return h > kCaption ? h - kCaption : 0u; // SM_CYMAXIMIZED
        case 63: return 3u;          // SM_NETWORK (network present)
        case 67: return 0u;          // SM_CLEANBOOT
        case 68: case 69: return 4u; // SM_CXDRAG, SM_CYDRAG
        case 70: return 0u;          // SM_SHOWSOUNDS
        case 71: case 72: return 13u; // SM_CXMENUCHECK, SM_CYMENUCHECK
        case 73: return 0u;          // SM_SLOWMACHINE
        case 74: return 0u;          // SM_MIDEASTENABLED
        case 75: return 1u;          // SM_MOUSEWHEELPRESENT
        case 76: case 77: return 0u; // SM_XVIRTUALSCREEN, SM_YVIRTUALSCREEN
        case 78: return w;           // SM_CXVIRTUALSCREEN
        case 79: return h;           // SM_CYVIRTUALSCREEN
        case 80: return 1u;          // SM_CMONITORS
        case 81: return 1u;          // SM_SAMEDISPLAYFORMAT
        case 82: return 0u;          // SM_IMMENABLED: no IME behind the Imm* shims yet (lote U2)
        case 83: case 84: return 1u; // SM_CXFOCUSBORDER, SM_CYFOCUSBORDER
        case 86: case 87: case 88: case 89: return 0u; // TABLETPC, MEDIACENTER, STARTER, SERVERR2
        case 90: return 1u;          // SM_MOUSEHORIZONTALWHEELPRESENT
        case 91: return 4u;          // SM_CXPADDEDBORDER
        case 4096: return 0u;        // SM_REMOTESESSION
        case 0x2000: return 0u;      // SM_SHUTTINGDOWN
        case 0x2001: return 0u;      // SM_REMOTECONTROL (0x2001)
        default: return 0u;
    }
}

// ---- SystemParametersInfo ----------------------------------------------------------------------

namespace {

std::mutex g_spi_mu;
GuestSpiSettings g_spi;

// What SPI_GET* writes through a plain pointer: a DWORD/UINT/BOOL.
bool SimpleSpiValue(uint32_t action, uint32_t& v) {
    switch (action) {
        case 0x01: v = 1; return true;        // SPI_GETBEEP
        case 0x05: v = 1; return true;        // SPI_GETBORDER
        case 0x0A: v = 31; return true;       // SPI_GETKEYBOARDSPEED
        case 0x0E: v = 300; return true;      // SPI_GETSCREENSAVETIMEOUT (seconds)
        case 0x12: v = 0; return true;        // SPI_GETGRIDGRANULARITY
        case 0x16: v = 1; return true;        // SPI_GETKEYBOARDDELAY
        case 0x1B: v = 0; return true;        // SPI_GETMENUDROPALIGNMENT
        case 0x26: v = 1; return true;        // SPI_GETDRAGFULLWINDOWS
        case 0x38: v = 0; return true;        // SPI_GETSHOWSOUNDS
        case 0x46: v = 0; return true;        // SPI_GETSCREENREADER
        case 0x4A: v = 1; return true;        // SPI_GETFONTSMOOTHING
        case 0x5F: v = 0; return true;        // SPI_GETSNAPTODEFBUTTON
        case 0x62: v = 4; return true;        // SPI_GETMOUSEHOVERWIDTH
        case 0x64: v = 4; return true;        // SPI_GETMOUSEHOVERHEIGHT
        case 0x66: v = 400; return true;      // SPI_GETMOUSEHOVERTIME
        case 0x6A: v = 400; return true;      // SPI_GETMENUSHOWDELAY
        case 0x70: v = 10; return true;       // SPI_GETMOUSESPEED
        case 0x1000: v = 0; return true;      // SPI_GETACTIVEWINDOWTRACKING
        case 0x1006: v = 1; return true;      // SPI_GETLISTBOXSMOOTHSCROLLING
        case 0x2000: v = 200000; return true; // SPI_GETFOREGROUNDLOCKTIMEOUT
        default: return false;
    }
}

} // namespace

void ResetGuestSpiSettings() {
    std::lock_guard<std::mutex> lock(g_spi_mu);
    g_spi = GuestSpiSettings{};
}

SpiResult GuestSystemParametersInfo(uint32_t action, uint32_t param, uint64_t pv, const SpiMemory& mem,
                                    const int32_t work_area[4], bool ptr64) {
    constexpr uint32_t kErrorInvalidParameter = 87u, kErrorNoAccess = 998u;
    std::lock_guard<std::mutex> lock(g_spi_mu);
    SpiResult r;
    auto ok = [&] { r.ok = true; r.error = 0; return r; };
    auto fail = [&](uint32_t e) { r.ok = false; r.error = e; return r; };
    auto put32 = [&](uint32_t v) {
        if (!pv) return fail(kErrorInvalidParameter);
        if (!mem.write(pv, &v, 4)) return fail(kErrorNoAccess);
        return ok();
    };
    // A {cbSize, ...} structure: uiParam and cbSize must both be its size, as Windows checks.
    std::vector<uint32_t> w;
    auto read_struct = [&](uint32_t size) {
        if (!pv || param != size) return false;
        w.assign(size / 4u, 0);
        if (!mem.read(pv, w.data(), size)) return false;
        return w[0] == size;
    };
    auto write_struct = [&](uint32_t size) { mem.write(pv, w.data(), size); };
    uint32_t simple = 0;
    switch (action) {
        case 0x03: { // SPI_GETMOUSE: threshold 1, threshold 2, acceleration
            const uint32_t m[3] = {6, 10, 1};
            if (!pv || !mem.write(pv, m, sizeof(m))) return fail(kErrorInvalidParameter);
            return ok();
        }
        case 0x10: return put32(g_spi.screensave);                        // SPI_GETSCREENSAVEACTIVE
        case 0x11: g_spi.screensave = param ? 1u : 0u; return ok();        // SPI_SETSCREENSAVEACTIVE (state only)
        case 0x30: { // SPI_GETWORKAREA: the work area is the whole desktop (no taskbar)
            if (!pv || !mem.write(pv, work_area, 16)) return fail(kErrorInvalidParameter);
            return ok();
        }
        case 0x68: return put32(g_spi.wheel_lines);                        // SPI_GETWHEELSCROLLLINES
        case 0x69: g_spi.wheel_lines = param; return ok();                 // SPI_SETWHEELSCROLLLINES (state only)
        case 0x3A: // SPI_GETSTICKYKEYS {cbSize, dwFlags}
            if (!read_struct(8)) return fail(kErrorInvalidParameter);
            w[1] = g_spi.sticky_flags;
            write_struct(8);
            return ok();
        case 0x3B: // SPI_SETSTICKYKEYS
            if (!read_struct(8)) return fail(kErrorInvalidParameter);
            g_spi.sticky_flags = w[1];
            return ok();
        case 0x32: // SPI_GETFILTERKEYS {cbSize, dwFlags, iWaitMSec, iDelayMSec, iRepeatMSec, iBounceMSec}
            if (!read_struct(24)) return fail(kErrorInvalidParameter);
            w[1] = g_spi.filter_flags; w[2] = g_spi.filter_wait; w[3] = g_spi.filter_delay;
            w[4] = g_spi.filter_repeat; w[5] = g_spi.filter_bounce;
            write_struct(24);
            return ok();
        case 0x33: // SPI_SETFILTERKEYS
            if (!read_struct(24)) return fail(kErrorInvalidParameter);
            g_spi.filter_flags = w[1]; g_spi.filter_wait = w[2]; g_spi.filter_delay = w[3];
            g_spi.filter_repeat = w[4]; g_spi.filter_bounce = w[5];
            return ok();
        case 0x34: // SPI_GETTOGGLEKEYS {cbSize, dwFlags}
            if (!read_struct(8)) return fail(kErrorInvalidParameter);
            w[1] = g_spi.toggle_flags;
            write_struct(8);
            return ok();
        case 0x35: // SPI_SETTOGGLEKEYS
            if (!read_struct(8)) return fail(kErrorInvalidParameter);
            g_spi.toggle_flags = w[1];
            return ok();
        case 0x3C: // SPI_GETACCESSTIMEOUT {cbSize, dwFlags, iTimeOutMSec}
            if (!read_struct(12)) return fail(kErrorInvalidParameter);
            w[1] = g_spi.access_flags; w[2] = g_spi.access_timeout;
            write_struct(12);
            return ok();
        case 0x3D: // SPI_SETACCESSTIMEOUT
            if (!read_struct(12)) return fail(kErrorInvalidParameter);
            g_spi.access_flags = w[1]; g_spi.access_timeout = w[2];
            return ok();
        case 0x48: // SPI_GETANIMATION {cbSize = 8, iMinAnimate}
            if (!read_struct(8)) return fail(kErrorInvalidParameter);
            w[1] = 1;
            write_struct(8);
            return ok();
        case 0x42: { // SPI_GETHIGHCONTRAST {cbSize, dwFlags, lpszDefaultScheme}: off
            const uint32_t size = ptr64 ? 16u : 12u;
            if (!read_struct(size)) return fail(kErrorInvalidParameter);
            for (size_t i = 1; i < w.size(); ++i) w[i] = 0;
            write_struct(size);
            return ok();
        }
        default:
            if (SimpleSpiValue(action, simple)) return put32(simple);
            r.unknown = true;
            return fail(kErrorInvalidParameter); // unknown action: FALSE like Windows
    }
}

bool ParseGuidString(const std::u16string& s, uint8_t out[16]) {
    if (s.size() != 38 || s[0] != u'{' || s[37] != u'}') return false;
    if (s[9] != u'-' || s[14] != u'-' || s[19] != u'-' || s[24] != u'-') return false;
    auto hex = [](char16_t c, uint32_t& v) {
        if (c >= u'0' && c <= u'9') v = static_cast<uint32_t>(c - u'0');
        else if (c >= u'a' && c <= u'f') v = static_cast<uint32_t>(c - u'a' + 10);
        else if (c >= u'A' && c <= u'F') v = static_cast<uint32_t>(c - u'A' + 10);
        else return false;
        return true;
    };
    // Positions of the hex digits, in text order, and the byte each pair lands in
    // (Data1 / Data2 / Data3 are little-endian in memory, Data4 is as written).
    static const int kDigitPos[16] = {1, 3, 5, 7, 10, 12, 15, 17, 20, 22, 25, 27, 29, 31, 33, 35};
    static const int kByteIdx[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    uint8_t tmp[16];
    for (int i = 0; i < 16; ++i) {
        uint32_t hi = 0, lo = 0;
        if (!hex(s[static_cast<size_t>(kDigitPos[i])], hi) || !hex(s[static_cast<size_t>(kDigitPos[i]) + 1], lo)) return false;
        tmp[kByteIdx[i]] = static_cast<uint8_t>(hi << 4 | lo);
    }
    std::memcpy(out, tmp, 16);
    return true;
}

std::u16string FormatGuid(const uint8_t g[16]) {
    static const char16_t* kHex = u"0123456789ABCDEF";
    static const int kByteIdx[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    std::u16string s = u"{";
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) s.push_back(u'-');
        const uint8_t b = g[kByteIdx[i]];
        s.push_back(kHex[b >> 4]);
        s.push_back(kHex[b & 0xF]);
    }
    s.push_back(u'}');
    return s;
}

bool GuestSpecialFolderPath(uint32_t csidl, std::string& out) {
    static const char kUser[] = "C:\\Users\\macky";
    const std::string user = kUser;
    switch (csidl & 0xFFu) {
        case 0x00: case 0x10: out = user + "\\Desktop"; return true;               // DESKTOP, DESKTOPDIRECTORY
        case 0x05: out = user + "\\Documents"; return true;                         // PERSONAL (routed to the save root by the VFS)
        case 0x0D: out = user + "\\Music"; return true;                             // MYMUSIC
        case 0x0E: out = user + "\\Videos"; return true;                            // MYVIDEO
        case 0x27: out = user + "\\Pictures"; return true;                          // MYPICTURES
        case 0x14: out = "C:\\Windows\\Fonts"; return true;                         // FONTS
        case 0x19: out = "C:\\Users\\Public\\Desktop"; return true;                 // COMMON_DESKTOPDIRECTORY
        // CSIDL_APPDATA (0x1A) keeps resolving to Local like before: the VFS and any settings the
        // game already wrote live there, and moving them to Roaming would orphan them.
        case 0x1A: case 0x1C: out = user + "\\AppData\\Local"; return true;         // APPDATA, LOCAL_APPDATA
        case 0x23: out = "C:\\ProgramData"; return true;                            // COMMON_APPDATA
        case 0x24: out = "C:\\Windows"; return true;                                // WINDOWS
        case 0x25: out = "C:\\Windows\\System32"; return true;                      // SYSTEM
        case 0x26: case 0x2A: out = "C:\\Program Files (x86)"; return true;         // PROGRAM_FILES, PROGRAM_FILESX86 (32-bit guest)
        case 0x28: out = user; return true;                                         // PROFILE
        case 0x2B: case 0x2C: out = "C:\\Program Files (x86)\\Common Files"; return true; // PROGRAM_FILES_COMMON(X86)
        case 0x2E: out = "C:\\Users\\Public\\Documents"; return true;               // COMMON_DOCUMENTS
        default: return false;
    }
}

} // namespace macky
