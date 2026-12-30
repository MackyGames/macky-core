#include "macky/host_dialog.hpp"
#include "macky/locale.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace macky {

MsgBoxSpec DecodeMessageBoxType(uint32_t t) {
    MsgBoxSpec s;
    const MsgBoxButton ok{kIdOk, L("macky.dialog.ok")}, cancel{kIdCancel, L("macky.dialog.cancel")},
        abort_{kIdAbort, L("macky.dialog.abort")}, retry{kIdRetry, L("macky.dialog.retry")},
        ignore{kIdIgnore, L("macky.dialog.ignore")}, yes{kIdYes, L("macky.dialog.yes")},
        no{kIdNo, L("macky.dialog.no")}, tryagain{kIdTryAgain, L("macky.dialog.try_again")},
        cont{kIdContinue, L("macky.dialog.continue")};
    switch (t & 0xFu) {
        case 1: s.buttons = {ok, cancel}; s.escape_id = kIdCancel; break;
        case 2: s.buttons = {abort_, retry, ignore}; s.escape_id = 0; break;
        case 3: s.buttons = {yes, no, cancel}; s.escape_id = kIdCancel; break;
        case 4: s.buttons = {yes, no}; s.escape_id = kIdNo; break;
        case 5: s.buttons = {retry, cancel}; s.escape_id = kIdCancel; break;
        case 6: s.buttons = {cancel, tryagain, cont}; s.escape_id = kIdCancel; break;
        default: s.buttons = {ok}; s.escape_id = kIdOk; break;
    }
    const size_t def = (t >> 8) & 0xFu;
    s.default_index = def < s.buttons.size() ? def : 0;
    switch (t & 0xF0u) {
        case 0x10: s.icon = MsgBoxIcon::Error; break;
        case 0x20: s.icon = MsgBoxIcon::Question; break;
        case 0x30: s.icon = MsgBoxIcon::Warning; break;
        case 0x40: s.icon = MsgBoxIcon::Info; break;
        default: s.icon = MsgBoxIcon::None; break;
    }
    s.topmost = (t & 0x40000u) != 0 || (t & 0x1000u) != 0;
    return s;
}

MsgBoxPolicy ParseMsgBoxPolicy(const char* value) {
    MsgBoxPolicy p;
    if (!value || !*value) return p;
    std::string v;
    for (const char* c = value; *c; ++c) v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*c))));
    struct { const char* n; int id; } names[] = {{"yes", kIdYes}, {"no", kIdNo}, {"ok", kIdOk}, {"cancel", kIdCancel}};
    for (auto& e : names)
        if (v == e.n) { p.ask = false; p.wanted_id = e.id; return p; }
    return p;
}

int ResolveAutoMessageBox(const MsgBoxSpec& spec, int wanted_id) {
    for (const auto& b : spec.buttons)
        if (b.id == wanted_id) return wanted_id;
    if (wanted_id == kIdCancel && spec.escape_id) return spec.escape_id;
    return spec.buttons.empty() ? kIdOk : spec.buttons[spec.default_index].id;
}

static void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string AnsiToUtf8(const std::string& bytes, uint32_t codepage) {
    static const uint16_t k1252[32] = {0x20AC, 0x81, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
                                       0x2039, 0x0152, 0x8D, 0x017D, 0x8F, 0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                       0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D, 0x017E, 0x0178};
    std::string out;
    out.reserve(bytes.size());
    for (unsigned char c : bytes) {
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (codepage == 1252 && c < 0xA0) AppendUtf8(out, k1252[c - 0x80]);
        else AppendUtf8(out, c);  // Latin-1 range (also 1252 0xA0-0xFF)
    }
    return out;
}

std::string GuestUtf16ToUtf8(const std::u16string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t cp = s[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        }
        AppendUtf8(out, cp);
    }
    return out;
}

namespace {
MessageBoxFilter& Filter() {
    static MessageBoxFilter fn;
    return fn;
}
}  // namespace

void SetMessageBoxFilter(MessageBoxFilter fn) { Filter() = std::move(fn); }

int HostMessageBox(const std::string& text, const std::string& caption, uint32_t utype, const char* policy_override) {
    if (Filter()) {
        if (const int id = Filter()(text, caption, utype)) return id;
    }
    const MsgBoxSpec spec = DecodeMessageBoxType(utype);
    const MsgBoxPolicy policy = ParseMsgBoxPolicy(policy_override ? policy_override : std::getenv("MACKY_MSGBOX"));
    if (!policy.ask) {
        const int id = ResolveAutoMessageBox(spec, policy.wanted_id);
        std::fprintf(stderr, "[MessageBox] MACKY_MSGBOX auto -> id %d (uType 0x%x) %s: %s\n", id, utype, caption.c_str(), text.c_str());
        return id;
    }
    return ShowNativeAlert(text, caption, spec);
}

}  // namespace macky
