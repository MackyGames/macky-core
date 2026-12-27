// MessageBox mapping (uType -> buttons / IDs / icon), MACKY_MSGBOX policy and text conversion. No UI.
#include "macky/host_dialog.hpp"

#include <cstdio>
#include <cstdlib>

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                            \
        }                                                                            \
    } while (0)

using namespace macky;

static std::vector<int> Ids(const MsgBoxSpec& s) {
    std::vector<int> v;
    for (auto& b : s.buttons) v.push_back(b.id);
    return v;
}

int main() {
    CHECK((Ids(DecodeMessageBoxType(0)) == std::vector<int>{1}));
    CHECK((Ids(DecodeMessageBoxType(1)) == std::vector<int>{1, 2}));
    CHECK((Ids(DecodeMessageBoxType(2)) == std::vector<int>{3, 4, 5}));
    CHECK((Ids(DecodeMessageBoxType(3)) == std::vector<int>{6, 7, 2}));
    CHECK((Ids(DecodeMessageBoxType(4)) == std::vector<int>{6, 7}));
    CHECK((Ids(DecodeMessageBoxType(5)) == std::vector<int>{4, 2}));
    CHECK((Ids(DecodeMessageBoxType(6)) == std::vector<int>{2, 10, 11}));
    CHECK((Ids(DecodeMessageBoxType(9)) == std::vector<int>{1}));  // unknown -> OK

    // The two Sims 2 calls: 0x40014 (YESNO | ICONHAND | TOPMOST) and 0x40010 (OK | ICONHAND | TOPMOST).
    MsgBoxSpec s = DecodeMessageBoxType(0x40014);
    CHECK(s.icon == MsgBoxIcon::Error && s.topmost && s.default_index == 0 && s.escape_id == kIdNo);
    s = DecodeMessageBoxType(0x40010);
    CHECK(Ids(s) == std::vector<int>{1} && s.icon == MsgBoxIcon::Error && s.topmost);

    // Default buttons and icons.
    CHECK(DecodeMessageBoxType(0x103).default_index == 1);      // YESNOCANCEL, DEFBUTTON2
    CHECK(DecodeMessageBoxType(0x203).default_index == 2);
    CHECK(DecodeMessageBoxType(0x300).default_index == 0);      // DEFBUTTON4 on one button: clamped
    CHECK(DecodeMessageBoxType(0x20).icon == MsgBoxIcon::Question);
    CHECK(DecodeMessageBoxType(0x30).icon == MsgBoxIcon::Warning);
    CHECK(DecodeMessageBoxType(0x40).icon == MsgBoxIcon::Info);
    CHECK(DecodeMessageBoxType(0).icon == MsgBoxIcon::None);
    CHECK(DecodeMessageBoxType(2).escape_id == 0);              // ABORTRETRYIGNORE: Esc does nothing

    // Policy.
    CHECK(ParseMsgBoxPolicy(nullptr).ask && ParseMsgBoxPolicy("").ask && ParseMsgBoxPolicy("ask").ask);
    CHECK(ParseMsgBoxPolicy("bogus").ask);
    // The app's own answer goes first; 0 leaves the message to the usual path.
    std::string seen;
    macky::SetMessageBoxFilter([&](const std::string& text, const std::string& caption, uint32_t) {
        if (caption != "Steam Error") return 0;
        seen = text;
        return static_cast<int>(kIdOk);
    });
    CHECK(macky::HostMessageBox("no", "Steam Error", 0x10, "cancel") == kIdOk && seen == "no");
    CHECK(macky::HostMessageBox("save?", "Game", 0x4, "no") == kIdNo && seen == "no");
    macky::SetMessageBoxFilter({});
    CHECK(!ParseMsgBoxPolicy("YES").ask && ParseMsgBoxPolicy("yes").wanted_id == kIdYes);
    CHECK(ParseMsgBoxPolicy("no").wanted_id == kIdNo);
    CHECK(ParseMsgBoxPolicy("ok").wanted_id == kIdOk);
    CHECK(ParseMsgBoxPolicy("cancel").wanted_id == kIdCancel);

    // Auto resolution: valid ID as asked, otherwise the default button.
    CHECK(ResolveAutoMessageBox(DecodeMessageBoxType(4), kIdYes) == kIdYes);
    CHECK(ResolveAutoMessageBox(DecodeMessageBoxType(4), kIdNo) == kIdNo);
    CHECK(ResolveAutoMessageBox(DecodeMessageBoxType(4), kIdCancel) == kIdNo);   // escape ID
    CHECK(ResolveAutoMessageBox(DecodeMessageBoxType(0), kIdYes) == kIdOk);
    CHECK(ResolveAutoMessageBox(DecodeMessageBoxType(0x100 | 3), kIdOk) == kIdNo); // not valid -> default (2nd)
    CHECK(ResolveAutoMessageBox(DecodeMessageBoxType(2), kIdCancel) == kIdAbort);  // no Cancel, no Esc -> default

    // HostMessageBox with an explicit policy never opens UI.
    CHECK(HostMessageBox("t", "c", 0x40014, "yes") == kIdYes);
    CHECK(HostMessageBox("t", "c", 0x40014, "no") == kIdNo);
    CHECK(HostMessageBox("t", "c", 0x40010, "yes") == kIdOk);
    CHECK(HostMessageBox("t", "c", 3, "cancel") == kIdCancel);
    setenv("MACKY_MSGBOX", "yes", 1);
    CHECK(HostMessageBox("t", "c", 4) == kIdYes);
    unsetenv("MACKY_MSGBOX");

    // Text conversion.
    CHECK(AnsiToUtf8("abc") == "abc");
    CHECK(AnsiToUtf8("The Sims\x99 2") == "The Sims\xE2\x84\xA2 2");  // cp1252 0x99 = U+2122
    CHECK(AnsiToUtf8("\xE9") == "\xC3\xA9");                          // e acute
    CHECK(GuestUtf16ToUtf8(u"aé€") == "a\xC3\xA9\xE2\x82\xAC");
    CHECK(GuestUtf16ToUtf8(std::u16string{0xD83D, 0xDE00}) == "\xF0\x9F\x98\x80");

    std::puts("test_host_dialog OK");
    return 0;
}
