// Windows keyboard model: HID -> VK/scancode/lParam, WM_CHAR from host text in cp1252, control
// characters, key state table, MapVirtualKey/ToAscii, GetLocaleInfoA code page, and the guest
// imports (GetKeyState, GetAsyncKeyState, GetKeyboardState, TranslateMessage, MapVirtualKeyA,
// Multi/WideChar conversions) through a tiny x86 program.
#include "macky/win32_keyboard.hpp"
#include "macky/win32_system.hpp"
#include "macky/x86_hybrid.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while (0)

using namespace macky::win32kbd;

static std::vector<PostedMessage> Key(HostKeyboard& k, unsigned hid, bool down, bool rep = false) {
    std::vector<PostedMessage> v;
    k.OnKey(hid, down, rep, v);
    return v;
}
static std::vector<PostedMessage> Text(HostKeyboard& k, const char* s) {
    std::vector<PostedMessage> v;
    k.OnText(s, v);
    return v;
}

static void TestKeyMap() {
    KeyInfo ki;
    CHECK(HidToKey(4, ki) && ki.vk == 'A' && ki.scancode == 0x1E && !ki.extended);
    CHECK(HidToKey(39, ki) && ki.vk == '0' && ki.scancode == 0x0B);
    CHECK(HidToKey(58, ki) && ki.vk == 0x70 && ki.scancode == 0x3B);      // F1
    CHECK(HidToKey(69, ki) && ki.vk == 0x7B && ki.scancode == 0x58);      // F12
    CHECK(HidToKey(80, ki) && ki.vk == 0x25 && ki.extended);              // Left
    CHECK(HidToKey(76, ki) && ki.vk == 0x2E && ki.extended);              // Delete
    CHECK(HidToKey(88, ki) && ki.vk == VK_RETURN && ki.extended);         // numpad Enter
    CHECK(HidToKey(87, ki) && ki.vk == 0x6B);                             // numpad +
    CHECK(HidToKey(225, ki) && ki.vk == VK_LSHIFT && ki.msg_vk == VK_SHIFT && ki.scancode == 0x2A);
    CHECK(HidToKey(229, ki) && ki.vk == VK_RSHIFT && ki.msg_vk == VK_SHIFT && ki.scancode == 0x36);
    CHECK(HidToKey(228, ki) && ki.vk == VK_RCONTROL && ki.msg_vk == VK_CONTROL && ki.extended);
    CHECK(HidToKey(230, ki) && ki.vk == VK_RMENU && ki.msg_vk == VK_MENU && ki.extended);
    CHECK(HidToKey(46, ki) && ki.vk == VK_OEM_PLUS);
    CHECK(HidToKey(100, ki) && ki.vk == VK_OEM_102);
    CHECK(!HidToKey(0, ki) && !HidToKey(200, ki));
    // lParam: repeat 1, scancode 0x1E, extended, context, previous, transition.
    CHECK(MakeKeyLParam(1, 0x1E, false, false, false, false) == 0x001E0001u);
    CHECK(MakeKeyLParam(1, 0x4B, true, false, true, true) == 0xC14B0001u);
    CHECK(MakeKeyLParam(1, 0x1E, false, true, false, false) == 0x201E0001u);
}

static void TestCp1252() {
    CHECK(Cp1252ToUtf16(0x80) == 0x20AC && Cp1252ToUtf16(0xF1) == 0xF1 && Cp1252ToUtf16(0x9F) == 0x0178);
    CHECK(Cp1252ToUtf16(0x81) == 0x81);
    uint8_t b = 0;
    CHECK(Utf16ToCp1252(0xF1, b) && b == 0xF1);   // ñ
    CHECK(Utf16ToCp1252(0x20AC, b) && b == 0x80); // €
    CHECK(Utf16ToCp1252(0xBF, b) && b == 0xBF);   // ¿
    CHECK(Utf16ToCp1252(0x2019, b) && b == 0x92);
    CHECK(!Utf16ToCp1252(0x4E2D, b));
    CHECK(!Utf16ToCp1252(0x85, b)); // U+0085 is not in cp1252 (0x85 there is the ellipsis)
    CHECK(Cp1252Upper('a') == 'A' && Cp1252Upper(0xF1) == 0xD1 && Cp1252Upper(0xF7) == 0xF7 && Cp1252Upper(0xFF) == 0x9F);
    CHECK(Cp1252Lower('Z') == 'z' && Cp1252Lower(0xD1) == 0xF1 && Cp1252Lower(0xD7) == 0xD7);
    // UTF-8 from SDL_TEXTINPUT: tildes, ñ, ¿, ¡, uppercase and lowercase kept as typed.
    CHECK((Utf8ToCp1252Chars("a") == std::vector<uint8_t>{'a'}));
    CHECK((Utf8ToCp1252Chars("A") == std::vector<uint8_t>{'A'}));
    CHECK((Utf8ToCp1252Chars("\xC3\xB1\xC3\x91") == std::vector<uint8_t>{0xF1, 0xD1}));
    CHECK((Utf8ToCp1252Chars("\xC2\xBF\xC2\xA1\xC3\xA1\xC3\xA9") == std::vector<uint8_t>{0xBF, 0xA1, 0xE1, 0xE9}));
    CHECK((Utf8ToCp1252Chars("\xE2\x82\xAC") == std::vector<uint8_t>{0x80}));
    CHECK((Utf8ToCp1252Chars("\xE4\xB8\xAD") == std::vector<uint8_t>{'?'}));  // no such character: default char
    CHECK((Utf8ToCp1252Chars("\n\r\t\x7F") == std::vector<uint8_t>{}));       // controls travel as key messages
}

// WM_CHAR in the guest language's ANSI page: what Sims 2 (0x697230) converts with the page of
// GetKeyboardLayout's language. A double-byte character arrives as two WM_CHAR, lead byte first.
static void TestGuestCodePage() {
    using V = std::vector<uint8_t>;
    CHECK((Utf8ToAnsiChars("\xD0\xAF\xD1\x8F", 1251) == V{0xDF, 0xFF}));                // Я я
    CHECK((Utf8ToAnsiChars("\xC5\x82\xC4\x8D", 1250) == V{0xB3, 0xE8}));                // ł č
    CHECK((Utf8ToAnsiChars("\xE0\xB8\x81", 874) == V{0xA1}));                           // ก
    CHECK((Utf8ToAnsiChars("\xE3\x81\x82" "a", 932) == V{0x82, 0xA0, 'a'}));               // あ a
    CHECK((Utf8ToAnsiChars("\xED\x95\x9C", 949) == V{0xC7, 0xD1}));                     // 한
    CHECK((Utf8ToAnsiChars("\xE4\xB8\xAD", 936) == V{0xD6, 0xD0}));                     // 中
    CHECK((Utf8ToAnsiChars("\xE4\xB8\xAD", 950) == V{0xA4, 0xA4}));                     // 中
    CHECK((Utf8ToAnsiChars("\xE4\xB8\xAD", 1251) == V{'?'}));                           // not in the page
    CHECK((Utf8ToAnsiChars("\xE2\x82\xAC\xC3\xB1", 1252) == V{0x80, 0xF1}));          // € ñ: cp1252 as before
    CHECK((Utf8ToAnsiChars("\n\x7F", 932) == V{}));                                      // controls stay key messages

    CHECK(macky::GetGuestLcid() == 0x0409u);
    CHECK(GuestAnsiCodePage() == 1252u && GuestKeyboardLayout() == 0x04090409u);           // en-US unchanged
    HostKeyboard k;
    macky::SetGuestLcid(0x0411);                                                           // ja-JP
    CHECK(GuestAnsiCodePage() == 932u && GuestKeyboardLayout() == 0x04090411u);
    auto m = Text(k, "\xE3\x81\x82");
    CHECK(m.size() == 2 && m[0].message == WM_CHAR && m[0].wparam == 0x82 && m[1].wparam == 0xA0);
    CHECK(m[0].lparam == m[1].lparam);
    macky::SetGuestLcid(0x0419);                                                           // ru-RU
    CHECK(GuestAnsiCodePage() == 1251u && GuestKeyboardLayout() == 0x04090419u);
    m = Text(k, "\xD0\xAF");
    CHECK(m.size() == 1 && m[0].wparam == 0xDF);
    macky::SetGuestLcid(0x041E);                                                           // th-TH
    CHECK(GuestAnsiCodePage() == 874u);
    macky::SetGuestLcid(0x0404);                                                           // zh-TW
    CHECK(GuestAnsiCodePage() == 950u);
    macky::SetGuestLcid(0x0409);
    CHECK(GuestKeyboardLayout() == 0x04090409u);
}

static void TestHostKeyboard() {
    HostKeyboard k;
    // Typing a letter: WM_KEYDOWN then the host text becomes WM_CHAR with the real character.
    auto m = Key(k, 4, true);
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && m[0].wparam == 'A' && m[0].lparam == 0x001E0001u);
    m = Text(k, "a");
    CHECK(m.size() == 1 && m[0].message == WM_CHAR && m[0].wparam == 'a' && m[0].lparam == 0x001E0001u); // lowercase
    m = Key(k, 4, false);
    CHECK(m.size() == 1 && m[0].message == WM_KEYUP && m[0].lparam == 0xC01E0001u);
    // Auto-repeat: previous-state bit set.
    Key(k, 4, true);
    m = Key(k, 4, true, true);
    CHECK(m[0].message == WM_KEYDOWN && (m[0].lparam & (1u << 30)));
    Key(k, 4, false);
    // Shift is generic VK_SHIFT in the message; Right shift has scancode 0x36.
    m = Key(k, 229, true);
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && m[0].wparam == VK_SHIFT && ((m[0].lparam >> 16) & 0xFF) == 0x36);
    Key(k, 229, false);
    // Backspace, Tab, Enter, Esc also produce WM_CHAR with the control code.
    m = Key(k, 42, true);
    CHECK(m.size() == 2 && m[0].wparam == VK_BACK && m[1].message == WM_CHAR && m[1].wparam == 0x08);
    Key(k, 42, false);
    m = Key(k, 40, true);
    CHECK(m.size() == 2 && m[1].message == WM_CHAR && m[1].wparam == 0x0D);
    Key(k, 40, false);
    m = Key(k, 43, true);
    CHECK(m.size() == 2 && m[1].message == WM_CHAR && m[1].wparam == 0x09);
    Key(k, 43, false);
    m = Key(k, 41, true);
    CHECK(m.size() == 2 && m[1].message == WM_CHAR && m[1].wparam == 0x1B);
    Key(k, 41, false);
    // Space comes as text, not as a control character.
    m = Key(k, 44, true);
    CHECK(m.size() == 1);
    Key(k, 44, false);
    // Ctrl+A -> WM_CHAR 0x01 (no text event arrives for it on macOS).
    Key(k, 224, true);
    m = Key(k, 4, true);
    CHECK(m.size() == 2 && m[1].message == WM_CHAR && m[1].wparam == 0x01);
    Key(k, 4, false);
    Key(k, 224, false);
    // Alt (Option) + F: system messages with the context bit; the text it composes is still WM_CHAR.
    m = Key(k, 226, true);
    CHECK(m.size() == 1 && m[0].message == WM_SYSKEYDOWN && m[0].wparam == VK_MENU && (m[0].lparam & (1u << 29)));
    m = Key(k, 9, true);
    CHECK(m.size() == 1 && m[0].message == WM_SYSKEYDOWN && (m[0].lparam & (1u << 29)));
    m = Text(k, "\xC6\x92");
    CHECK(m.size() == 1 && m[0].message == WM_CHAR && m[0].wparam == 0x83 && !(m[0].lparam & (1u << 29)));
    m = Key(k, 9, false);
    CHECK(m[0].message == WM_SYSKEYUP);
    m = Key(k, 226, false);
    CHECK(m.size() == 1 && m[0].message == WM_SYSKEYUP && m[0].wparam == VK_MENU && !(m[0].lparam & (1u << 29)));
    // F10 is always a system key.
    m = Key(k, 67, true);
    CHECK(m[0].message == WM_SYSKEYDOWN);
    Key(k, 67, false);
    // Focus lost releases what is still held.
    Key(k, 225, true);
    Key(k, 5, true);
    std::vector<PostedMessage> v;
    k.OnFocusLost(v);
    CHECK(v.size() == 2 && v[0].message == WM_KEYUP && v[1].message == WM_KEYUP);
    // A text event with several characters (IME commit) -> one WM_CHAR each.
    m = Text(k, "\xC3\xB1\x61");
    CHECK(m.size() == 2 && m[0].wparam == 0xF1 && m[1].wparam == 'a');
}

// Profile of the Mac release of The Sims 2 (Aspyr): the same message stream that port gives the
// engine. Backspace deletes through WM_KEYDOWN(VK_BACK) alone (the text control's key handler,
// 0x711bf3, does the work; its char handler 0x711b12 drops every code below 0x20 but LF).
static void TestSims2MacProfile() {
    HostKeyboard k;
    k.SetProfile(KeyboardProfile::Sims2Mac());
    // Backspace (the Mac "delete" key, HID 42): one WM_KEYDOWN, no WM_CHAR; up with the transition bits.
    auto m = Key(k, 42, true);
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && m[0].wparam == VK_BACK && m[0].lparam == 0x000E0001u);
    m = Key(k, 42, true, true); // auto-repeat keeps deleting: previous-state bit
    CHECK(m.size() == 1 && m[0].lparam == 0x400E0001u);
    m = Key(k, 42, false);
    CHECK(m.size() == 1 && m[0].message == WM_KEYUP && m[0].lparam == 0xC00E0001u);
    // Fn+Delete (forward delete, HID 76): VK_DELETE extended, no text.
    m = Key(k, 76, true);
    CHECK(m.size() == 1 && m[0].wparam == 0x2E && (m[0].lparam & (1u << 24)));
    Key(k, 76, false);
    // Fn+arrows arrive as Home/End/PgUp/PgDn (HID 74/77/75/78).
    const unsigned fn_hid[] = {74, 77, 75, 78};
    const uint32_t fn_vk[] = {0x24, 0x23, 0x21, 0x22};
    for (int i = 0; i < 4; ++i) {
        m = Key(k, fn_hid[i], true);
        CHECK(m.size() == 1 && m[0].wparam == fn_vk[i] && (m[0].lparam & (1u << 24)));
        Key(k, fn_hid[i], false);
    }
    // Tab, Enter, Esc: key messages only; keypad Enter is VK_RETURN with the extended bit.
    for (unsigned hid : {43u, 40u, 41u}) {
        m = Key(k, hid, true);
        CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN);
        Key(k, hid, false);
    }
    m = Key(k, 88, true);
    CHECK(m.size() == 1 && m[0].wparam == VK_RETURN && (m[0].lparam & (1u << 24)));
    Key(k, 88, false);
    // F13-F15 sit where SDL reports PrintScreen/ScrollLock/Pause on a Mac keyboard.
    m = Key(k, 70, true); CHECK(m[0].wparam == 0x7C); Key(k, 70, false);
    m = Key(k, 71, true); CHECK(m[0].wparam == 0x7D); Key(k, 71, false);
    m = Key(k, 72, true); CHECK(m[0].wparam == 0x7E); Key(k, 72, false);
    m = Key(k, 58, true); CHECK(m[0].wparam == 0x70); Key(k, 58, false); // F1 needs no Fn
    // Option never makes system messages (it composes characters), and the text stays WM_CHAR.
    m = Key(k, 226, true);
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && m[0].wparam == VK_MENU && !(m[0].lparam & (1u << 29)));
    m = Key(k, 9, true);
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && !(m[0].lparam & (1u << 29)));
    m = Text(k, "\xC6\x92");
    CHECK(m.size() == 1 && m[0].message == WM_CHAR && m[0].wparam == 0x83);
    Key(k, 9, false);
    m = Key(k, 226, false);
    CHECK(m.size() == 1 && m[0].message == WM_KEYUP);
    m = Key(k, 67, true); // F10 is a plain key here
    CHECK(m[0].message == WM_KEYDOWN);
    Key(k, 67, false);
    // Cmd acts as Ctrl: Cmd+Shift+C (cheat console) and Cmd+C/V.
    m = Key(k, 227, true);
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && m[0].wparam == VK_CONTROL && ((m[0].lparam >> 16) & 0xFF) == 0x1D &&
          !(m[0].lparam & (1u << 24)));
    CHECK(k.CtrlDown());
    m = Key(k, 225, true);
    CHECK(m.size() == 1 && m[0].wparam == VK_SHIFT);
    m = Key(k, 6, true);
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && m[0].wparam == 'C'); // no WM_CHAR 0x03
    Key(k, 6, false);
    Key(k, 225, false);
    // Real Ctrl and Cmd together: the guest Ctrl goes down once and up with the last one released.
    m = Key(k, 224, true);
    CHECK(m.empty());
    m = Key(k, 227, false);
    CHECK(m.empty() && k.CtrlDown());
    m = Key(k, 224, false);
    CHECK(m.size() == 1 && m[0].message == WM_KEYUP && m[0].wparam == VK_CONTROL && !k.CtrlDown());
    // Right Cmd is the right Ctrl (extended); losing focus releases it.
    m = Key(k, 231, true);
    CHECK(m.size() == 1 && m[0].wparam == VK_CONTROL && (m[0].lparam & (1u << 24)));
    std::vector<PostedMessage> v;
    k.OnFocusLost(v);
    CHECK(v.size() == 1 && v[0].message == WM_KEYUP && v[0].wparam == VK_CONTROL);
    // The default profile is still the Windows PC one.
    HostKeyboard w;
    m = Key(w, 42, true);
    CHECK(m.size() == 2 && m[1].message == WM_CHAR && m[1].wparam == 0x08);
    m = Key(w, 227, true);
    CHECK(m.size() == 1 && m[0].wparam == 0x5B); // Cmd = VK_LWIN
    m = Key(w, 70, true);
    CHECK(m[0].wparam == 0x2C); // PrintScreen
}

// Sims 2 accelerator key code for every WM_KEYDOWN that is not a modifier, as the game builds it:
// 0x694770 reads GetKeyState(VK_SHIFT/CONTROL/MENU) into 1/2/4 and the KEYD parser (0x7beefa)
// stores "Shift"/"Control"/"Alt" as 0x10000/0x20000/0x40000 over the VK.
static std::vector<uint32_t> GameKeyCodes(KeyStateTable& t, const std::vector<PostedMessage>& msgs) {
    std::vector<uint32_t> codes;
    for (const auto& m : msgs) {
        t.OnInputMessage(m.message, m.wparam, m.lparam);
        if (m.message != WM_KEYDOWN || m.wparam == VK_SHIFT || m.wparam == VK_CONTROL || m.wparam == VK_MENU) continue;
        uint32_t mods = 0;
        if (t.GetKeyState(VK_SHIFT) < 0) mods |= 1;
        if (t.GetKeyState(VK_CONTROL) < 0) mods |= 2;
        if (t.GetKeyState(VK_MENU) < 0) mods |= 4;
        codes.push_back((mods << 16) | m.wparam);
    }
    return codes;
}

static void TestSims2MacChords() {
    constexpr unsigned kCmd = 227, kRCmd = 231, kCtrl = 224, kShift = 225, kZ = 29, kY = 28, kBack = 42;
    HostKeyboard k;
    k.SetProfile(KeyboardProfile::Sims2Mac());
    KeyStateTable t;
    std::vector<PostedMessage> all;
    auto press = [&](unsigned hid, bool down, bool rep = false) {
        auto v = Key(k, hid, down, rep);
        all.insert(all.end(), v.begin(), v.end());
        return v;
    };
    // Cmd+Z: undo, "Control Z" (0x0ca297f4).
    press(kCmd, true);
    auto m = press(kZ, true);
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && m[0].wparam == 'Z');
    press(kZ, false);
    // Cmd+Y: redo, "Control Y" (0x6ca297fc).
    press(kY, true); press(kY, false);
    // Cmd+Shift+Z: Shift lifted, the guest gets Ctrl+Y; Shift comes back with the key up.
    m = press(kShift, true);
    CHECK(m.size() == 1 && m[0].wparam == VK_SHIFT);
    m = press(kZ, true);
    CHECK(m.size() == 2 && m[0].message == WM_KEYUP && m[0].wparam == VK_SHIFT &&
          m[1].message == WM_KEYDOWN && m[1].wparam == 'Y' && ((m[1].lparam >> 16) & 0xFF) == 0x15);
    m = press(kZ, true, true); // auto-repeat stays on Y
    CHECK(m.size() == 1 && m[0].wparam == 'Y' && (m[0].lparam & (1u << 30)));
    m = press(kZ, false);
    CHECK(m.size() == 2 && m[0].message == WM_KEYUP && m[0].wparam == 'Y' &&
          m[1].message == WM_KEYDOWN && m[1].wparam == VK_SHIFT);
    m = press(kShift, false);
    CHECK(m.size() == 1 && m[0].message == WM_KEYUP && m[0].wparam == VK_SHIFT);
    // Cmd+delete is Ctrl+Backspace, plain delete Backspace, Fn+delete Delete.
    m = press(kBack, true);
    CHECK(m.size() == 1 && m[0].wparam == VK_BACK);
    press(kBack, false);
    m = press(kCmd, false);
    CHECK(m.size() == 1 && m[0].message == WM_KEYUP && m[0].wparam == VK_CONTROL);
    press(kBack, true); press(kBack, false);
    press(76, true); press(76, false);
    const std::vector<uint32_t> want = {0x2005A, 0x20059, 0x20059, 0x20059, 0x20008, 0x08, 0x2E};
    CHECK(GameKeyCodes(t, all) == want);
    CHECK(t.GetKeyState(VK_CONTROL) >= 0 && t.GetKeyState(VK_SHIFT) >= 0);

    // Shift released before Z: it does not come back.
    press(kRCmd, true); press(kShift, true); press(kZ, true);
    CHECK(press(kShift, false).empty());
    m = press(kZ, false);
    CHECK(m.size() == 1 && m[0].message == WM_KEYUP && m[0].wparam == 'Y');
    press(kRCmd, false);
    // Real Control, or Cmd and Control together: Ctrl+Shift+Z goes through as it is.
    press(kCtrl, true); press(kShift, true);
    m = press(kZ, true);
    CHECK(m.size() == 1 && m[0].wparam == 'Z');
    press(kZ, false);
    press(kCmd, true);
    m = press(kZ, true);
    CHECK(m.size() == 1 && m[0].wparam == 'Z');
    press(kZ, false); press(kCmd, false); press(kShift, false); press(kCtrl, false);
    // Focus lost mid-chord: Y and Ctrl go up, the lifted Shift is not pressed again.
    press(kCmd, true); press(kShift, true); press(kZ, true);
    std::vector<PostedMessage> v;
    k.OnFocusLost(v);
    CHECK(v.size() == 2 && v[0].message == WM_KEYUP && v[0].wparam == 'Y' &&
          v[1].message == WM_KEYUP && v[1].wparam == VK_CONTROL);
    m = press(kCmd, true); // and the next Cmd works again
    CHECK(m.size() == 1 && m[0].message == WM_KEYDOWN && m[0].wparam == VK_CONTROL);
    press(kCmd, false);
    // The default (Windows PC) profile has no chords: Cmd is VK_LWIN.
    HostKeyboard w;
    Key(w, kCmd, true);
    m = Key(w, kBack, true);
    CHECK(m.size() == 2 && m[0].wparam == VK_BACK && m[1].message == WM_CHAR);
}

static void TestKeyState() {
    KeyStateTable t;
    CHECK(t.GetKeyState('A') == 0);
    HostKeyboard k;
    auto feed = [&](const std::vector<PostedMessage>& v) { for (auto& m : v) t.OnInputMessage(m.message, m.wparam, m.lparam); };
    feed(Key(k, 4, true));
    CHECK(t.GetKeyState('A') < 0);
    feed(Key(k, 4, false));
    CHECK(t.GetKeyState('A') == 0);
    // Left and right Shift: generic VK_SHIFT is down while either is.
    feed(Key(k, 229, true));
    CHECK(t.GetKeyState(VK_SHIFT) < 0 && t.GetKeyState(VK_RSHIFT) < 0 && t.GetKeyState(VK_LSHIFT) == 0);
    feed(Key(k, 225, true));
    feed(Key(k, 229, false));
    CHECK(t.GetKeyState(VK_SHIFT) < 0 && t.GetKeyState(VK_LSHIFT) < 0 && t.GetKeyState(VK_RSHIFT) == 0);
    feed(Key(k, 225, false));
    CHECK(t.GetKeyState(VK_SHIFT) == 0);
    // Alt: Windows posts SYSKEY messages; the Right Alt is extended.
    feed(Key(k, 230, true));
    CHECK(t.GetKeyState(VK_MENU) < 0 && t.GetKeyState(VK_RMENU) < 0);
    feed(Key(k, 230, false));
    CHECK(t.GetKeyState(VK_MENU) == 0);
    // Caps Lock: toggle bit flips on each key-down, key-down bit follows the key.
    feed(Key(k, 57, true));
    CHECK(t.GetKeyState(VK_CAPITAL) == static_cast<int16_t>(0x8001));
    feed(Key(k, 57, false));
    CHECK(t.GetKeyState(VK_CAPITAL) == 1);
    feed(Key(k, 57, true));
    feed(Key(k, 57, false));
    CHECK(t.GetKeyState(VK_CAPITAL) == 0);
    t.SetToggle(VK_CAPITAL, true);
    CHECK(t.GetKeyState(VK_CAPITAL) == 1);
    // Mouse buttons are VKs too.
    t.OnInputMessage(WM_LBUTTONDOWN, 1, 0);
    CHECK(t.GetKeyState(VK_LBUTTON) < 0);
    t.OnInputMessage(WM_LBUTTONUP, 0, 0);
    CHECK(t.GetKeyState(VK_LBUTTON) == 0);
    // GetKeyboardState layout and focus loss.
    feed(Key(k, 4, true));
    uint8_t st[256];
    t.GetKeyboardState(st);
    CHECK(st['A'] == 0x80 && st[VK_CAPITAL] == 0x01);
    t.OnInputMessage(WM_ACTIVATEAPP, 0, 0);
    CHECK(t.GetKeyState('A') == 0 && t.GetKeyState(VK_CAPITAL) == 1);
}

static void TestUsLayout() {
    CHECK(MapVirtualKeyUs('A', 0) == 0x1E && MapVirtualKeyUs(VK_SHIFT, 0) == 0x2A && MapVirtualKeyUs(VK_RETURN, 0) == 0x1C);
    CHECK(MapVirtualKeyUs(0x1E, 1) == 'A' && MapVirtualKeyUs(0x2A, 1) == VK_SHIFT && MapVirtualKeyUs(0x36, 3) == VK_RSHIFT);
    CHECK(MapVirtualKeyUs(0xE04B, 1) == 0x25 && MapVirtualKeyUs(0x4B, 1) == 0x25);
    CHECK(MapVirtualKeyUs('A', 2) == 'A' && MapVirtualKeyUs('1', 2) == '1' && MapVirtualKeyUs(VK_OEM_MINUS, 2) == '-');
    CHECK(UsLayoutChar('1', true) == '!' && UsLayoutChar(VK_OEM_3, true) == '~' && UsLayoutChar('Q', false) == 'q');
    CHECK(VkKeyScanUs('a') == 'A' && VkKeyScanUs('A') == ('A' | 0x100) && VkKeyScanUs('!') == ('1' | 0x100));
    CHECK(VkKeyScanUs(0xE9) == 0xFFFF);
    uint8_t st[256] = {};
    uint8_t ch = 0;
    CHECK(ToAsciiUs('A', st, ch) == 1 && ch == 'a');
    st[VK_SHIFT] = 0x80;
    CHECK(ToAsciiUs('A', st, ch) == 1 && ch == 'A');
    st[VK_CAPITAL] = 1;
    CHECK(ToAsciiUs('A', st, ch) == 1 && ch == 'a');       // Shift + Caps cancel on letters
    CHECK(ToAsciiUs('1', st, ch) == 1 && ch == '!');       // Caps does not touch digits
    st[VK_SHIFT] = 0; st[VK_CONTROL] = 0x80;
    CHECK(ToAsciiUs('C', st, ch) == 1 && ch == 0x03);
    CHECK(ToAsciiUs(0x70, st, ch) == 0);                   // F1 makes no character
}

static void TestLocale() {
    CHECK(LocaleInfoString(0x1004) == "1252");   // IDEFAULTANSICODEPAGE: 0 would make Sims 2 drop typed text
    CHECK(LocaleInfoString(0x000B) == "437");
    CHECK(LocaleInfoString(0x000E) == "." && LocaleInfoString(0x000F) == ",");
    CHECK(LocaleInfoString(0x0059) == "en" && LocaleInfoString(0x005A) == "US");
    CHECK(LocaleInfoString(0x20001004) == "1252"); // LOCALE_RETURN_NUMBER bit is masked off
    CHECK(LocaleInfoString(0x7FFF).empty());
}

// ---- Guest program: imports reach the model ----
static void W32(std::vector<uint8_t>& b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); }
static void W16(std::vector<uint8_t>& b, size_t off, uint16_t v) { std::memcpy(b.data() + off, &v, 2); }

static std::vector<uint8_t> BuildPe(const std::vector<uint8_t>& code, const std::vector<std::string>& names) {
    std::vector<uint8_t> pe(0xA00, 0);
    W16(pe, 0x00, 0x5A4Du);
    W32(pe, 0x3C, 0x80u);
    W32(pe, 0x80, 0x00004550u);
    W16(pe, 0x84, 0x014Cu);
    W16(pe, 0x86, 3u);
    W16(pe, 0x94, 0xE0u);
    W16(pe, 0x98, 0x010Bu);
    W32(pe, 0x98 + 16, 0x1000u);
    W32(pe, 0x98 + 28, 0x00400000u);
    W32(pe, 0x98 + 56, 0x4000u);
    W32(pe, 0x98 + 92, 16u);
    W32(pe, 0x98 + 104, 0x3000u);
    W32(pe, 0x98 + 108, 40u);
    auto sec = [&](size_t idx, const char* name, uint32_t va, uint32_t roff, uint32_t chars) {
        size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        W32(pe, off + 8, 0x200u);
        W32(pe, off + 12, va);
        W32(pe, off + 16, 0x200u);
        W32(pe, off + 20, roff);
        W32(pe, off + 36, chars);
    };
    sec(0, ".text", 0x1000, 0x400, 0x60000020u);
    sec(1, ".data", 0x2000, 0x600, 0xC0000040u);
    sec(2, ".idata", 0x3000, 0x800, 0xC0000040u);
    W32(pe, 0x800 + 0, 0x3040u);
    W32(pe, 0x800 + 12, 0x3080u);
    W32(pe, 0x800 + 16, 0x3060u);
    std::memcpy(pe.data() + 0x880, "KERNEL32.dll", 13);
    uint32_t hint = 0x3090u;
    for (size_t i = 0; i < names.size(); ++i) {
        W32(pe, 0x840 + i * 4, hint);
        W32(pe, 0x860 + i * 4, hint);
        std::memcpy(pe.data() + 0x800 + (hint - 0x3000u) + 2, names[i].c_str(), names[i].size() + 1);
        hint += static_cast<uint32_t>((2 + names[i].size() + 1 + 1) & ~size_t{1});
    }
    std::memcpy(pe.data() + 0x400, code.data(), code.size());
    return pe;
}

static void TestGuestImports() {
    const std::vector<std::string> names = {"GetAsyncKeyState", "GetKeyState", "TranslateMessage", "GetLocaleInfoA",
                                            "MapVirtualKeyA", "MultiByteToWideChar", "GetKeyboardState",
                                            "WideCharToMultiByte"};
    std::vector<uint8_t> code;
    auto push = [&](uint32_t v) { code.push_back(0x68); for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    auto call = [&](size_t idx) { const uint32_t a = 0x403060u + 4u * static_cast<uint32_t>(idx); code.push_back(0xFF); code.push_back(0x15); for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(a >> (8 * i))); };
    auto store = [&](uint32_t a) { code.push_back(0xA3); for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(a >> (8 * i))); };
    push('A'); call(0); store(0x402000);                         // GetAsyncKeyState('A')
    push(VK_SHIFT); call(1); store(0x402004);                    // GetKeyState(VK_SHIFT)
    push(0x402100); call(2); store(0x402008);                    // TranslateMessage(WM_KEYDOWN)
    push(0x402120); call(2); store(0x40200C);                    // TranslateMessage(WM_MOUSEMOVE)
    push(16); push(0x402140); push(0x1004); push(0x409); call(3); store(0x402010); // GetLocaleInfoA(ANSI cp)
    push(0); push('A'); call(4); store(0x402014);                // MapVirtualKeyA('A', VK->sc)
    push(2); push(0x402170); push(2); push(0x402160); push(0); push(1252); call(5); store(0x402018);
    push(0x402500); call(6); store(0x40201C);                    // GetKeyboardState
    push(0x4021A0); push(0); push(2); push(0x402190); push(2); push(0x402180); push(0); push(1252); call(7); store(0x402020);
    code.push_back(0xC3);

    auto bytes = BuildPe(code, names);
    W32(bytes, 0x600 + 0x104, WM_KEYDOWN);       // MSG at 0x402100: message
    W32(bytes, 0x600 + 0x124, 0x0200);           // MSG at 0x402120: WM_MOUSEMOVE
    bytes[0x600 + 0x160] = 0x80; bytes[0x600 + 0x161] = 0xF1;          // cp1252 bytes: € ñ
    W16(bytes, 0x600 + 0x180, 0x20AC); W16(bytes, 0x600 + 0x182, 0x4E2D); // U+20AC U+4E2D
    macky::PeImage pe;
    CHECK(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    CHECK(exec.LoadPe(pe));

    // The host presses 'A' and the Caps toggle is on; Shift was retrieved by the guest.
    exec.PostHostWindowEvent(WM_KEYDOWN, 'A', MakeKeyLParam(1, 0x1E, false, false, false, false));
    exec.SetHostKeyToggle(VK_CAPITAL, true);
    exec.AdvanceSyncKeys(WM_KEYDOWN, VK_SHIFT, MakeKeyLParam(1, 0x2A, false, false, false, false));
    CHECK(exec.AsyncKeyState('A') < 0 && exec.SyncKeyState('A') == 0); // posted, not retrieved yet

    auto res = exec.RunFromEntry(100000);
    CHECK(res.halted_cleanly);
    uint32_t v[9] = {};
    for (int i = 0; i < 9; ++i) CHECK(exec.ReadGuestU32(0x402000u + 4u * static_cast<uint32_t>(i), v[i]));
    CHECK((v[0] & 0x8000u) != 0);          // GetAsyncKeyState: down
    CHECK((v[1] & 0x8000u) != 0);          // GetKeyState(VK_SHIFT): down (synchronized)
    CHECK(v[2] == 1u && v[3] == 0u);       // TranslateMessage: key messages yes, others no, nothing posted
    CHECK(v[4] == 5u);                     // GetLocaleInfoA returns "1252\0"
    char loc[8] = {};
    CHECK(exec.ReadGuestBytes(0x402140u, loc, 5));
    CHECK(std::strcmp(loc, "1252") == 0);
    CHECK(v[5] == 0x1Eu);                  // MapVirtualKeyA('A', 0)
    CHECK(v[6] == 2u);
    uint16_t wide[2] = {};
    CHECK(exec.ReadGuestBytes(0x402170u, wide, 4));
    CHECK(wide[0] == 0x20AC && wide[1] == 0x00F1); // MultiByteToWideChar cp1252
    uint8_t ks[256] = {};
    CHECK(exec.ReadGuestBytes(0x402500u, ks, 256));
    CHECK(ks[VK_SHIFT] == 0x80 && ks[VK_CAPITAL] == 0x01 && ks['A'] == 0);
    CHECK(v[8] == 2u);
    uint8_t mb[2] = {};
    uint32_t used = 0;
    CHECK(exec.ReadGuestBytes(0x402190u, mb, 2) && exec.ReadGuestU32(0x4021A0u, used));
    CHECK(mb[0] == 0x80 && mb[1] == '?' && used == 1u); // WideCharToMultiByte cp1252, default char
    std::vector<macky::X86HybridExecutor::HostWindowEvent> pending;
    exec.DrainHostWindowEvents(pending);
    CHECK(pending.size() == 1); // TranslateMessage posted no WM_CHAR of its own
}

// SetHostInputFilter: the guest retrieves the adjusted message (once filtered, whether it peeks or
// removes it) and GetKeyState follows it.
static void TestHostInputFilter() {
    const std::vector<std::string> names = {"CreateWindowExA", "PeekMessageA", "GetKeyState"};
    std::vector<uint8_t> code;
    auto word = [&](uint32_t v) { for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    auto push = [&](uint32_t v) { code.push_back(0x68); word(v); };
    auto call = [&](uint32_t idx) { code.push_back(0xFF); code.push_back(0x15); word(0x403060u + 4u * idx); };
    auto store = [&](uint32_t a) { code.push_back(0xA3); word(a); };
    for (int i = 0; i < 8; ++i) push(0);                             // size, parent, menu, instance, param...
    push(0x10000000u); push(0); push(0x10); push(0); call(0);        // a visible window
    push(0); push(0); push(0); push(0); push(0x402100u); call(1);    // PM_NOREMOVE
    push(1); push(0); push(0); push(0); push(0x402120u); call(1);    // PM_REMOVE
    push(0x2E); call(2); store(0x402000u);
    push(VK_BACK); call(2); store(0x402004u);
    code.push_back(0xC3);
    macky::PeImage pe;
    CHECK(pe.LoadFromBytes(BuildPe(code, names)));
    macky::X86HybridExecutor exec;
    CHECK(exec.LoadPe(pe));
    int calls = 0;
    exec.SetHostInputFilter([&](macky::X86HybridExecutor&, macky::X86HybridExecutor::HostWindowEvent& ev) {
        ++calls;
        if (ev.message == WM_KEYDOWN && ev.wparam == VK_BACK) { ev.wparam = 0x2E; ev.lparam = 0x01530001u; }
    });
    exec.PostHostWindowEvent(WM_KEYDOWN, VK_BACK, 0x000E0001u);
    CHECK(exec.RunFromEntry(100000).halted_cleanly);
    for (uint32_t msg : {0x402100u, 0x402120u}) {
        uint32_t m = 0, wp = 0, lp = 0;
        CHECK(exec.ReadGuestU32(msg + 4, m) && exec.ReadGuestU32(msg + 8, wp) && exec.ReadGuestU32(msg + 12, lp));
        CHECK(m == WM_KEYDOWN && wp == 0x2E && lp == 0x01530001u);
    }
    uint32_t del = 0, back = 0;
    CHECK(exec.ReadGuestU32(0x402000u, del) && exec.ReadGuestU32(0x402004u, back));
    CHECK((del & 0x8000u) != 0 && back == 0 && calls == 1);
}

int main() {
    TestKeyMap();
    TestCp1252();
    TestGuestCodePage();
    TestHostKeyboard();
    TestSims2MacProfile();
    TestSims2MacChords();
    TestKeyState();
    TestUsLayout();
    TestLocale();
    TestGuestImports();
    TestHostInputFilter();
    std::puts("[test_win32_keyboard] OK");
    return 0;
}
