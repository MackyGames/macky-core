// MSXML SAX reader shims for PE32+ guests (see the header).
//
// Guest-visible contracts (vtable slots, as in msxml6.h):
//   ISAXXMLReader : IUnknown 0..2, getFeature 3, putFeature 4, getProperty 5, putProperty 6, get/putEntityResolver 7/8,
//                   get/putContentHandler 9/10, get/putDTDHandler 11/12, get/putErrorHandler 13/14, get/putBaseURL 15/16,
//                   get/putSecureBaseURL 17/18, parse 19, parseURL 20.
//   ISAXAttributes: IUnknown 0..2, getLength 3, getURI 4, getLocalName 5, getQName 6, getName 7, getIndexFromName 8,
//                   getIndexFromQName 9, getType 10, getTypeFromName 11, getTypeFromQName 12, getValue 13,
//                   getValueFromName 14, getValueFromQName 15.
//   ISAXLocator   : IUnknown 0..2, getColumnNumber 3, getLineNumber 4, getPublicId 5, getSystemId 6.
//   Driven in the guest: ISAXContentHandler putDocumentLocator 3, startDocument 4, endDocument 5, startPrefixMapping 6,
//                   endPrefixMapping 7, startElement 8, endElement 9, characters 10, processingInstruction 12;
//                   ISAXErrorHandler fatalError 4 (only for malformed XML / unreadable URLs).

#include "macky/x64_recomp/x64_shims_msxml_sax.hpp"

#include "macky/x64_recomp/x64_shims_oleaut32.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>

namespace macky {

namespace msxml_sax {

namespace {

constexpr char16_t kXmlNs[] = u"http://www.w3.org/XML/1998/namespace";
constexpr char16_t kXmlnsNs[] = u"http://www.w3.org/2000/xmlns/";

bool IsWs(char16_t c) { return c == u' ' || c == u'\t' || c == u'\n' || c == u'\r'; }
bool NameStart(char16_t c) { return (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || c == u'_' || c == u':' || c >= 0x80; }
bool NameChar(char16_t c) { return NameStart(c) || (c >= u'0' && c <= u'9') || c == u'-' || c == u'.'; }

std::u16string Widen(const char* s) { return std::u16string(s, s + std::strlen(s)); }

void AppendCodepoint(std::u16string& out, uint32_t cp) {
    if (cp < 0x10000) {
        out.push_back(static_cast<char16_t>(cp));
    } else {
        cp -= 0x10000;
        out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
        out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    }
}

struct Elem {
    std::u16string uri, local, qname;
    size_t bindings_before = 0;
    std::vector<std::u16string> declared;
};

class Parser {
public:
    Parser(const std::u16string& text, Sink& sink, const Options& opt, Error* err) : sink_(sink), opt_(opt), err_(err) {
        s_.reserve(text.size());
        for (size_t k = 0; k < text.size(); ++k) { // XML end-of-line handling: CRLF and lone CR become LF
            if (text[k] == u'\r') {
                s_.push_back(u'\n');
                if (k + 1 < text.size() && text[k + 1] == u'\n') ++k;
            } else {
                s_.push_back(text[k]);
            }
        }
        line_starts_.push_back(0);
        for (size_t k = 0; k < s_.size(); ++k) if (s_[k] == u'\n') line_starts_.push_back(k + 1);
        bindings_.push_back({u"xml", kXmlNs});
    }

    int32_t Run();

private:
    int32_t Fail(const char* msg, size_t at) {
        if (err_) {
            err_->from_parser = true;
            err_->hr = static_cast<int32_t>(kXmlEInvalid);
            err_->message = Widen(msg);
            err_->position = PosAt(at);
        }
        return static_cast<int32_t>(kXmlEInvalid);
    }
    int32_t SinkFail(int32_t hr, size_t at) {
        if (err_) {
            err_->from_parser = false;
            err_->hr = hr;
            err_->message.clear();
            err_->position = PosAt(at);
        }
        return hr;
    }
    Position PosAt(size_t at) const {
        auto it = std::upper_bound(line_starts_.begin(), line_starts_.end(), at);
        const size_t idx = static_cast<size_t>(it - line_starts_.begin()) - 1;
        return {static_cast<int>(idx) + 1, static_cast<int>(at - line_starts_[idx]) + 1};
    }
    void Mark(size_t at) { if (opt_.position) *opt_.position = PosAt(at); }
    void SkipWs() { while (i_ < s_.size() && IsWs(s_[i_])) ++i_; }
    bool ReadName(std::u16string& out) {
        out.clear();
        if (i_ >= s_.size() || !NameStart(s_[i_])) return false;
        while (i_ < s_.size() && NameChar(s_[i_])) out.push_back(s_[i_++]);
        return true;
    }
    bool Expand(const std::u16string& body, std::u16string& out) {
        if (body == u"lt") out.push_back(u'<');
        else if (body == u"gt") out.push_back(u'>');
        else if (body == u"amp") out.push_back(u'&');
        else if (body == u"quot") out.push_back(u'"');
        else if (body == u"apos") out.push_back(u'\'');
        else if (!body.empty() && body[0] == u'#') {
            const bool hex = body.size() > 1 && body[1] == u'x';
            const size_t start = hex ? 2 : 1;
            if (start >= body.size() || body.size() - start > 8) return false;
            uint32_t cp = 0;
            for (size_t k = start; k < body.size(); ++k) {
                const char16_t c = body[k];
                int v;
                if (c >= u'0' && c <= u'9') v = c - u'0';
                else if (hex && c >= u'a' && c <= u'f') v = c - u'a' + 10;
                else if (hex && c >= u'A' && c <= u'F') v = c - u'A' + 10;
                else return false;
                cp = cp * (hex ? 16 : 10) + static_cast<uint32_t>(v);
            }
            if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF) || cp == 0xFFFE || cp == 0xFFFF) return false;
            if (cp < 0x20 && cp != 9 && cp != 10 && cp != 13) return false;
            AppendCodepoint(out, cp);
        } else if (auto it = entities_.find(body); it != entities_.end()) {
            out += it->second; // general entities declared in the internal subset, inserted literally (no recursion)
        } else {
            return false;
        }
        return true;
    }
    // At '&': reads the reference and expands it into `out`.
    int32_t Reference(std::u16string& out) {
        const size_t semi = s_.find(u';', i_);
        if (semi == std::u16string::npos || semi - i_ > 1024) return Fail("unterminated entity reference", i_);
        if (!Expand(s_.substr(i_ + 1, semi - i_ - 1), out)) return Fail("reference to an undeclared entity", i_);
        i_ = semi + 1;
        return 0;
    }
    int32_t FlushText() {
        if (text_.empty()) return 0;
        Mark(i_);
        const int32_t hr = sink_.Characters(text_);
        text_.clear();
        return hr < 0 ? SinkFail(hr, i_) : 0;
    }
    int32_t SkipDoctype();
    int32_t StartTag();
    int32_t FinishElement(const Elem& el); // endElement + endPrefixMapping

    const char16_t* P() const { return s_.c_str() + i_; }
    bool At(const char16_t* lit) const { return s_.compare(i_, std::char_traits<char16_t>::length(lit), lit) == 0; }
    const std::u16string* Lookup(const std::u16string& prefix) const {
        for (size_t k = bindings_.size(); k-- > 0;) if (bindings_[k].first == prefix) return &bindings_[k].second;
        return nullptr;
    }

    Sink& sink_;
    Options opt_;
    Error* err_;
    std::u16string s_, text_;
    size_t i_ = 0;
    std::vector<size_t> line_starts_;
    std::vector<std::pair<std::u16string, std::u16string>> bindings_;
    std::vector<Elem> stack_;
    std::map<std::u16string, std::u16string> entities_;
    bool root_seen_ = false, root_done_ = false, doctype_seen_ = false;
};

#define MSAX_TRY(call, at)                    \
    do {                                      \
        const int32_t r_ = (call);            \
        if (r_ < 0) return SinkFail(r_, (at)); \
    } while (0)
#define MSAX_CHECK(call)                      \
    do {                                      \
        const int32_t r_ = (call);            \
        if (r_ != 0) return r_;               \
    } while (0)

int32_t Parser::FinishElement(const Elem& el) {
    Mark(i_);
    MSAX_TRY(sink_.EndElement(el.uri, el.local, el.qname), i_);
    if (opt_.namespaces) for (const auto& p : el.declared) MSAX_TRY(sink_.EndPrefixMapping(p), i_);
    bindings_.resize(el.bindings_before);
    return 0;
}

int32_t Parser::SkipDoctype() {
    // At "<!DOCTYPE": skips to the closing '>', reading <!ENTITY name "value"> of the internal subset.
    const size_t n = s_.size();
    i_ += 9;
    auto skip_quoted = [&](char16_t q) -> bool {
        const size_t e = s_.find(q, i_ + 1);
        if (e == std::u16string::npos) return false;
        i_ = e + 1;
        return true;
    };
    while (i_ < n && s_[i_] != u'>' && s_[i_] != u'[') {
        if (s_[i_] == u'"' || s_[i_] == u'\'') { if (!skip_quoted(s_[i_])) return Fail("unterminated DOCTYPE literal", i_); }
        else ++i_;
    }
    if (i_ >= n) return Fail("unterminated DOCTYPE", i_);
    if (s_[i_] == u'[') {
        ++i_;
        for (;;) {
            SkipWs();
            if (i_ >= n) return Fail("unterminated DOCTYPE internal subset", i_);
            if (s_[i_] == u']') { ++i_; break; }
            if (At(u"<!--")) {
                const size_t e = s_.find(u"-->", i_ + 4);
                if (e == std::u16string::npos) return Fail("unterminated comment", i_);
                i_ = e + 3;
            } else if (At(u"<!ENTITY")) {
                i_ += 8;
                SkipWs();
                const bool param = i_ < n && s_[i_] == u'%';
                if (param) { ++i_; SkipWs(); }
                std::u16string name;
                if (!ReadName(name)) return Fail("invalid entity name", i_);
                SkipWs();
                if (i_ < n && (s_[i_] == u'"' || s_[i_] == u'\'')) {
                    const char16_t q = s_[i_];
                    const size_t e = s_.find(q, i_ + 1);
                    if (e == std::u16string::npos) return Fail("unterminated entity value", i_);
                    std::u16string val;
                    const std::u16string raw = s_.substr(i_ + 1, e - i_ - 1);
                    for (size_t k = 0; k < raw.size(); ++k) { // character references are expanded at declaration time
                        if (raw[k] == u'&' && k + 1 < raw.size() && raw[k + 1] == u'#') {
                            const size_t semi = raw.find(u';', k);
                            std::u16string tmp;
                            if (semi != std::u16string::npos && Expand(raw.substr(k + 1, semi - k - 1), tmp)) { val += tmp; k = semi; continue; }
                        }
                        val.push_back(raw[k]);
                    }
                    if (!param && !entities_.count(name)) entities_[name] = val; // the first declaration wins
                    i_ = e + 1;
                }
                while (i_ < n && s_[i_] != u'>') {
                    if (s_[i_] == u'"' || s_[i_] == u'\'') { if (!skip_quoted(s_[i_])) return Fail("unterminated literal", i_); }
                    else ++i_;
                }
                if (i_ >= n) return Fail("unterminated entity declaration", i_);
                ++i_;
            } else if (At(u"<!") || At(u"<?")) {
                while (i_ < n && s_[i_] != u'>') {
                    if (s_[i_] == u'"' || s_[i_] == u'\'') { if (!skip_quoted(s_[i_])) return Fail("unterminated literal", i_); }
                    else ++i_;
                }
                if (i_ >= n) return Fail("unterminated declaration", i_);
                ++i_;
            } else if (s_[i_] == u'%') {
                const size_t e = s_.find(u';', i_);
                if (e == std::u16string::npos) return Fail("unterminated parameter entity reference", i_);
                i_ = e + 1;
            } else {
                return Fail("invalid content in the DOCTYPE internal subset", i_);
            }
        }
        SkipWs();
    }
    if (i_ >= n || s_[i_] != u'>') return Fail("unterminated DOCTYPE", i_);
    ++i_;
    return 0;
}

int32_t Parser::StartTag() {
    const size_t tag_at = i_;
    const size_t n = s_.size();
    ++i_; // '<'
    if (root_done_) return Fail("only one root element is allowed", tag_at);
    if (stack_.size() >= opt_.max_depth) return Fail("elements nested too deeply", tag_at);
    MSAX_CHECK(FlushText());
    std::u16string qname;
    if (!ReadName(qname)) return Fail("invalid element name", i_);
    std::vector<std::pair<std::u16string, std::u16string>> raw;
    bool empty = false;
    for (;;) {
        const size_t ws0 = i_;
        SkipWs();
        if (i_ >= n) return Fail("unexpected end of document inside a tag", i_);
        if (s_[i_] == u'>') { ++i_; break; }
        if (s_[i_] == u'/') {
            if (i_ + 1 < n && s_[i_ + 1] == u'>') { i_ += 2; empty = true; break; }
            return Fail("'/' not followed by '>' in a tag", i_);
        }
        if (i_ == ws0) return Fail("white space required between attributes", i_);
        std::u16string an;
        if (!ReadName(an)) return Fail("invalid attribute name", i_);
        SkipWs();
        if (i_ >= n || s_[i_] != u'=') return Fail("attribute without '='", i_);
        ++i_;
        SkipWs();
        if (i_ >= n || (s_[i_] != u'"' && s_[i_] != u'\'')) return Fail("attribute value must be quoted", i_);
        const char16_t q = s_[i_++];
        std::u16string val;
        for (;;) {
            if (i_ >= n) return Fail("unterminated attribute value", i_);
            const char16_t c = s_[i_];
            if (c == q) { ++i_; break; }
            if (c == u'<') return Fail("'<' is not allowed in an attribute value", i_);
            if (c == u'&') { MSAX_CHECK(Reference(val)); continue; }
            val.push_back(c == u'\t' || c == u'\n' ? u' ' : c); // attribute-value normalization
            ++i_;
        }
        for (const auto& a : raw) if (a.first == an) return Fail("duplicate attribute", i_);
        raw.emplace_back(std::move(an), std::move(val));
    }
    root_seen_ = true;

    Elem el;
    el.bindings_before = bindings_.size();
    std::vector<Attribute> attrs;
    std::vector<std::pair<std::u16string, std::u16string>> decls;
    if (opt_.namespaces) {
        auto is_decl = [](const std::u16string& q2) { return q2 == u"xmlns" || q2.compare(0, 6, u"xmlns:") == 0; };
        for (const auto& a : raw) {
            if (!is_decl(a.first)) continue;
            const std::u16string prefix = a.first == u"xmlns" ? std::u16string() : a.first.substr(6);
            if (a.first != u"xmlns" && prefix.empty()) return Fail("invalid namespace declaration", tag_at);
            bindings_.push_back({prefix, a.second});
            el.declared.push_back(prefix);
            decls.push_back({prefix, a.second});
        }
        Mark(tag_at);
        for (const auto& d : decls) MSAX_TRY(sink_.StartPrefixMapping(d.first, d.second), tag_at);
        const size_t colon = qname.find(u':');
        el.qname = qname;
        if (colon == std::u16string::npos) {
            el.local = qname;
            if (const auto* u = Lookup(u"")) el.uri = *u;
        } else {
            const auto* u = Lookup(qname.substr(0, colon));
            if (!u) return Fail("reference to an undeclared namespace prefix", tag_at);
            el.uri = *u;
            el.local = qname.substr(colon + 1);
        }
        for (const auto& a : raw) {
            Attribute at;
            at.qname = a.first;
            at.value = a.second;
            if (is_decl(a.first)) {
                if (!opt_.namespace_prefixes) continue;
                at.uri = kXmlnsNs;
                at.local_name = a.first == u"xmlns" ? u"xmlns" : a.first.substr(6);
            } else {
                const size_t c2 = a.first.find(u':');
                if (c2 == std::u16string::npos) {
                    at.local_name = a.first; // unprefixed attributes are in no namespace
                } else {
                    const auto* u = Lookup(a.first.substr(0, c2));
                    if (!u) return Fail("reference to an undeclared namespace prefix", tag_at);
                    at.uri = *u;
                    at.local_name = a.first.substr(c2 + 1);
                }
            }
            attrs.push_back(std::move(at));
        }
    } else {
        el.qname = qname; // without namespace processing uri and local name are empty
        for (const auto& a : raw) attrs.push_back({u"", u"", a.first, a.second});
    }
    Mark(tag_at);
    MSAX_TRY(sink_.StartElement(el.uri, el.local, el.qname, attrs), tag_at);
    if (empty) {
        MSAX_CHECK(FinishElement(el));
        if (stack_.empty()) root_done_ = true;
    } else {
        stack_.push_back(std::move(el));
    }
    return 0;
}

int32_t Parser::Run() {
    const size_t n = s_.size();
    if (n && s_[0] == 0xFEFF) i_ = 1;
    Mark(i_);
    MSAX_TRY(sink_.StartDocument(), i_);
    if (At(u"<?xml") && i_ + 5 < n && IsWs(s_[i_ + 5])) {
        const size_t e = s_.find(u"?>", i_);
        if (e == std::u16string::npos) return Fail("unterminated XML declaration", i_);
        i_ = e + 2;
    }
    while (i_ < n) {
        const char16_t c = s_[i_];
        if (c != u'<') {
            if (stack_.empty()) {
                if (!IsWs(c)) return Fail("invalid at the top level of the document", i_);
                ++i_;
                continue;
            }
            if (c == u'&') { MSAX_CHECK(Reference(text_)); continue; }
            size_t e = i_;
            while (e < n && s_[e] != u'<' && s_[e] != u'&') ++e;
            text_.append(s_, i_, e - i_);
            i_ = e;
            continue;
        }
        if (At(u"<!--")) {
            const size_t e = s_.find(u"-->", i_ + 4);
            if (e == std::u16string::npos) return Fail("unterminated comment", i_);
            i_ = e + 3;
        } else if (At(u"<![CDATA[")) {
            if (stack_.empty()) return Fail("invalid at the top level of the document", i_);
            const size_t e = s_.find(u"]]>", i_ + 9);
            if (e == std::u16string::npos) return Fail("unterminated CDATA section", i_);
            text_.append(s_, i_ + 9, e - i_ - 9);
            i_ = e + 3;
        } else if (At(u"<!DOCTYPE")) {
            if (root_seen_ || doctype_seen_) return Fail("DOCTYPE not allowed here", i_);
            doctype_seen_ = true;
            MSAX_CHECK(SkipDoctype());
        } else if (At(u"<?")) {
            const size_t at = i_;
            const size_t e = s_.find(u"?>", i_ + 2);
            if (e == std::u16string::npos) return Fail("unterminated processing instruction", i_);
            i_ += 2;
            std::u16string target;
            if (!ReadName(target)) return Fail("invalid processing instruction target", i_);
            std::u16string lower;
            for (char16_t ch : target) lower.push_back(ch >= u'A' && ch <= u'Z' ? static_cast<char16_t>(ch + 32) : ch);
            if (lower == u"xml") return Fail("the XML declaration is only allowed at the start of the document", at);
            while (i_ < e && IsWs(s_[i_])) ++i_;
            const std::u16string data = s_.substr(i_, e - i_);
            MSAX_CHECK(FlushText());
            Mark(at);
            MSAX_TRY(sink_.ProcessingInstruction(target, data), at);
            i_ = e + 2;
        } else if (At(u"</")) {
            const size_t at = i_;
            i_ += 2;
            std::u16string name;
            if (!ReadName(name)) return Fail("invalid end tag", i_);
            SkipWs();
            if (i_ >= n || s_[i_] != u'>') return Fail("end tag not terminated", i_);
            ++i_;
            if (stack_.empty() || stack_.back().qname != name) return Fail("end tag does not match the start tag", at);
            MSAX_CHECK(FlushText());
            const Elem el = std::move(stack_.back());
            stack_.pop_back();
            MSAX_CHECK(FinishElement(el));
            if (stack_.empty()) root_done_ = true;
        } else {
            MSAX_CHECK(StartTag());
        }
    }
    if (!stack_.empty()) return Fail("unexpected end of document: an element is not closed", n);
    if (!root_seen_) return Fail("the document has no root element", n);
    Mark(n);
    MSAX_TRY(sink_.EndDocument(), n);
    return 0;
}

#undef MSAX_TRY
#undef MSAX_CHECK

} // namespace

int32_t Parse(const std::u16string& text, Sink& sink, const Options& opt, Error* err) {
    if (err) *err = Error{};
    Parser p(text, sink, opt, err);
    return p.Run();
}

std::u16string DecodeBytes(const uint8_t* p, size_t n) {
    auto utf16 = [&](const uint8_t* b, size_t len, bool be) {
        std::u16string out;
        out.reserve(len / 2);
        for (size_t k = 0; k + 1 < len; k += 2)
            out.push_back(static_cast<char16_t>(be ? (b[k] << 8 | b[k + 1]) : (b[k + 1] << 8 | b[k])));
        return out;
    };
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) return Utf8ToUtf16(std::string(reinterpret_cast<const char*>(p) + 3, n - 3));
    if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) return utf16(p + 2, n - 2, false);
    if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) return utf16(p + 2, n - 2, true);
    if (n >= 2 && p[0] == '<' && p[1] == 0) return utf16(p, n, false);
    if (n >= 2 && p[0] == 0 && p[1] == '<') return utf16(p, n, true);
    const std::string head(reinterpret_cast<const char*>(p), std::min<size_t>(n, 200));
    std::string lower;
    for (char c : head) lower.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c);
    if (lower.compare(0, 5, "<?xml") == 0) {
        const size_t e = lower.find("encoding");
        if (e != std::string::npos) {
            const size_t q = lower.find_first_of("\"'", e);
            if (q != std::string::npos) {
                const size_t q2 = lower.find(lower[q], q + 1);
                const std::string enc = q2 == std::string::npos ? "" : lower.substr(q + 1, q2 - q - 1);
                if (enc == "iso-8859-1" || enc == "latin1" || enc == "windows-1252" || enc == "us-ascii" || enc == "ascii") {
                    std::u16string out;
                    out.reserve(n);
                    for (size_t k = 0; k < n; ++k) out.push_back(p[k]);
                    return out;
                }
            }
        }
    }
    return Utf8ToUtf16(std::string(reinterpret_cast<const char*>(p), n));
}

} // namespace msxml_sax

namespace {

using R = X64CpuState;
using msxml_sax::Attribute;
namespace ole = oleaut32;

constexpr const char* kDll = "msxml6.dll";
constexpr uint32_t kSOk = 0, kEInvalidArg = 0x80070057u, kENoInterface = 0x80004002u, kEFail = 0x80004005u,
                   kEOutOfMemory = 0x8007000Eu, kClassENoAggregation = 0x80040110u, kEPointer = 0x80004003u;
constexpr size_t kMaxInput = 512u << 20;

com::Guid MakeGuid(const char16_t* s) {
    com::Guid g{};
    com::ParseGuid(s, g);
    return g;
}
const com::Guid& IidUnknown() { static const com::Guid g = MakeGuid(u"{00000000-0000-0000-C000-000000000046}"); return g; }
const com::Guid& IidReader() { static const com::Guid g = MakeGuid(u"{A4F96ED0-F829-476E-81C0-CDC7BD2A0802}"); return g; }
const com::Guid& IidAttributes() { static const com::Guid g = MakeGuid(u"{F078ABE1-45D2-4832-91EA-4466CE2F25C9}"); return g; }
const com::Guid& IidLocator() { static const com::Guid g = MakeGuid(u"{9B7E472A-0DE4-4640-BFF3-84D38A051C31}"); return g; }

struct Reader {
    uint64_t va = 0, attrs_va = 0, locator_va = 0;
    uint32_t refs = 1, attrs_refs = 1, locator_refs = 1;
    uint64_t entity = 0, content = 0, dtd = 0, error = 0; // guest interface pointers, each held with one reference
    std::u16string base, secure_base, system_id;
    uint64_t base_va = 0, secure_va = 0, system_va = 0;
    std::map<std::u16string, bool> features;
    std::map<std::u16string, std::pair<uint16_t, uint64_t>> props; // scalar VARIANT properties: vt, 8 data bytes
    msxml_sax::Position pos;
    uint64_t scratch = 0, scratch_cap = 0; // strings of the callback in flight
    uint64_t blob = 0, blob_cap = 0;       // strings of the current element's attributes
    std::vector<Attribute> attrs;
    std::vector<std::array<uint64_t, 4>> attr_ptrs; // guest pointers of uri, local name, qname, value
    bool parsing = false;
};

struct State {
    std::mutex mu;
    std::map<uint64_t, std::unique_ptr<Reader>> readers;
    std::map<uint64_t, Reader*> by_attrs, by_locator;
    uint64_t vt_reader = 0, vt_attrs = 0, vt_locator = 0, empty_va = 0, cdata_va = 0;
    std::function<GuestFileLookup(const std::string&)> resolve;
    Reader* Find(const std::map<uint64_t, Reader*>& m, uint64_t va) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = m.find(va);
        return it == m.end() ? nullptr : it->second;
    }
    Reader* FindReader(uint64_t va) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = readers.find(va);
        return it == readers.end() ? nullptr : it->second.get();
    }
};

uint64_t Rd64(X64HybridExecutor& e, uint64_t va) { uint64_t v = 0; if (va) e.ReadU64(va, v); return v; }
uint32_t Rd32(X64HybridExecutor& e, uint64_t va) { uint32_t v = 0; if (va) e.ReadMem(va, &v, 4); return v; }
uint16_t Rd16(X64HybridExecutor& e, uint64_t va) { uint16_t v = 0; if (va) e.ReadMem(va, &v, 2); return v; }
void Wr64(X64HybridExecutor& e, uint64_t va, uint64_t v) { if (va) e.WriteU64(va, v); }
void Wr32(X64HybridExecutor& e, uint64_t va, uint32_t v) { if (va) e.WriteU32(va, v); }

bool ReadUtf16(X64HybridExecutor& e, uint64_t va, size_t cch, std::u16string& out) {
    out.clear();
    if (!cch) return true;
    if (!va || cch > (64u << 20)) return false;
    out.resize(cch);
    return e.ReadMem(va, out.data(), cch * 2);
}
bool ReadZ(X64HybridExecutor& e, uint64_t va, std::u16string& out, size_t max = 1u << 16) {
    out.clear();
    if (!va) return false;
    for (size_t k = 0; k < max; ++k) {
        uint16_t c;
        if (!e.ReadMem(va + 2 * k, &c, 2)) return false;
        if (!c) return true;
        out.push_back(static_cast<char16_t>(c));
    }
    return true;
}

// Writes the NUL-terminated strings back to back into a reusable guest buffer; ptrs gets each start.
bool PutStrings(X64HybridExecutor& e, uint64_t& buf, uint64_t& cap, const std::vector<const std::u16string*>& strs,
                std::vector<uint64_t>& ptrs) {
    size_t total = 0;
    for (auto* s : strs) total += 2 * (s->size() + 1);
    if (total > cap) {
        if (buf) e.HeapFree(buf);
        cap = std::max<size_t>(total, 1024);
        buf = e.HeapAlloc(cap, false);
        if (!buf) { cap = 0; return false; }
    }
    std::vector<char16_t> img;
    img.reserve(total / 2);
    ptrs.clear();
    for (auto* s : strs) {
        ptrs.push_back(buf + 2 * img.size());
        img.insert(img.end(), s->begin(), s->end());
        img.push_back(0);
    }
    return total == 0 || e.WriteMem(buf, img.data(), total);
}

uint64_t NewWide(X64HybridExecutor& e, uint64_t old, const std::u16string& s) {
    if (old) e.HeapFree(old);
    const uint64_t va = e.HeapAlloc(2 * (s.size() + 1), true);
    if (va && !s.empty()) e.WriteMem(va, s.data(), 2 * s.size());
    return va;
}

int32_t CallSlot(X64HybridExecutor& e, uint64_t iface, int slot, std::initializer_list<uint64_t> args) {
    const uint64_t vt = Rd64(e, iface);
    const uint64_t fn = Rd64(e, vt + 8u * slot);
    if (!iface || !vt || !fn) return static_cast<int32_t>(kEFail);
    const uint64_t r = e.CallGuest(fn, args);
    if (e.GuestCallFailed()) return static_cast<int32_t>(kEFail);
    return static_cast<int32_t>(static_cast<uint32_t>(r));
}
void GuestAddRef(X64HybridExecutor& e, uint64_t iface) { if (iface) CallSlot(e, iface, 1, {iface}); }
void GuestRelease(X64HybridExecutor& e, uint64_t iface) { if (iface) CallSlot(e, iface, 2, {iface}); }

// Parser events -> the guest's ISAXContentHandler.
class GuestSink : public msxml_sax::Sink {
public:
    GuestSink(X64HybridExecutor& e, Reader& r) : e_(e), r_(r) {}
    int32_t StartDocument() override {
        if (!r_.content) return 0;
        int32_t hr = CallSlot(e_, r_.content, 3, {r_.content, r_.locator_va});
        if (hr < 0) return hr;
        return CallSlot(e_, r_.content, 4, {r_.content});
    }
    int32_t EndDocument() override { return r_.content ? CallSlot(e_, r_.content, 5, {r_.content}) : 0; }
    int32_t StartPrefixMapping(const std::u16string& prefix, const std::u16string& uri) override {
        if (!r_.content) return 0;
        std::vector<uint64_t> p;
        if (!PutStrings(e_, r_.scratch, r_.scratch_cap, {&prefix, &uri}, p)) return static_cast<int32_t>(kEOutOfMemory);
        return CallSlot(e_, r_.content, 6, {r_.content, p[0], prefix.size(), p[1], uri.size()});
    }
    int32_t EndPrefixMapping(const std::u16string& prefix) override {
        if (!r_.content) return 0;
        std::vector<uint64_t> p;
        if (!PutStrings(e_, r_.scratch, r_.scratch_cap, {&prefix}, p)) return static_cast<int32_t>(kEOutOfMemory);
        return CallSlot(e_, r_.content, 7, {r_.content, p[0], prefix.size()});
    }
    int32_t StartElement(const std::u16string& uri, const std::u16string& local, const std::u16string& qname,
                         const std::vector<Attribute>& attrs) override {
        if (!r_.content) return 0;
        r_.attrs = attrs;
        r_.attr_ptrs.assign(attrs.size(), {});
        if (!attrs.empty()) {
            std::vector<const std::u16string*> strs;
            for (const auto& a : attrs) strs.insert(strs.end(), {&a.uri, &a.local_name, &a.qname, &a.value});
            std::vector<uint64_t> p;
            if (!PutStrings(e_, r_.blob, r_.blob_cap, strs, p)) return static_cast<int32_t>(kEOutOfMemory);
            for (size_t k = 0; k < attrs.size(); ++k) r_.attr_ptrs[k] = {p[4 * k], p[4 * k + 1], p[4 * k + 2], p[4 * k + 3]};
        }
        std::vector<uint64_t> p;
        if (!PutStrings(e_, r_.scratch, r_.scratch_cap, {&uri, &local, &qname}, p)) return static_cast<int32_t>(kEOutOfMemory);
        return CallSlot(e_, r_.content, 8, {r_.content, p[0], uri.size(), p[1], local.size(), p[2], qname.size(), r_.attrs_va});
    }
    int32_t EndElement(const std::u16string& uri, const std::u16string& local, const std::u16string& qname) override {
        if (!r_.content) return 0;
        std::vector<uint64_t> p;
        if (!PutStrings(e_, r_.scratch, r_.scratch_cap, {&uri, &local, &qname}, p)) return static_cast<int32_t>(kEOutOfMemory);
        return CallSlot(e_, r_.content, 9, {r_.content, p[0], uri.size(), p[1], local.size(), p[2], qname.size()});
    }
    int32_t Characters(const std::u16string& text) override {
        if (!r_.content) return 0;
        std::vector<uint64_t> p;
        if (!PutStrings(e_, r_.scratch, r_.scratch_cap, {&text}, p)) return static_cast<int32_t>(kEOutOfMemory);
        return CallSlot(e_, r_.content, 10, {r_.content, p[0], text.size()});
    }
    int32_t ProcessingInstruction(const std::u16string& target, const std::u16string& data) override {
        if (!r_.content) return 0;
        std::vector<uint64_t> p;
        if (!PutStrings(e_, r_.scratch, r_.scratch_cap, {&target, &data}, p)) return static_cast<int32_t>(kEOutOfMemory);
        return CallSlot(e_, r_.content, 12, {r_.content, p[0], target.size(), p[1], data.size()});
    }

private:
    X64HybridExecutor& e_;
    Reader& r_;
};

using Method = std::function<uint32_t(X64HybridExecutor&)>;

uint64_t BuildVtable(X64HybridExecutor& e, const char* iface, const std::vector<std::pair<const char*, Method>>& methods) {
    const uint64_t table = e.HeapAlloc(8 * methods.size(), true);
    if (!table) return 0;
    for (size_t k = 0; k < methods.size(); ++k) {
        const std::string full = std::string(iface) + "::" + methods[k].first;
        const uint64_t tramp = e.AddImportTrampoline(kDll, full);
        Method m = methods[k].second;
        e.RegisterImport(std::string(kDll) + "!" + full, [m](X64CpuState& cpu, X64HybridExecutor& ex) {
            const uint32_t hr = m(ex);
            if (ex.GuestCallFailed()) return false; // a guest callback faulted: stop the run
            cpu.gpr[R::RAX] = hr;
            return true;
        });
        e.WriteU64(table + 8 * k, tramp);
    }
    return table;
}

bool IsKnownFeature(const std::u16string& n, bool* def) {
    static const std::pair<const char16_t*, bool> kFeatures[] = {
        {u"http://xml.org/sax/features/namespaces", true},
        {u"http://xml.org/sax/features/namespace-prefixes", false},
        {u"http://xml.org/sax/features/external-general-entities", false},
        {u"http://xml.org/sax/features/external-parameter-entities", false},
        {u"http://xml.org/sax/features/lexical-handler/parameter-entities", false},
        {u"http://xml.org/sax/features/exhaustive-errors", false},
        {u"http://xml.org/sax/features/server-http-request", false},
        {u"http://xml.org/sax/features/schema-validation", false},
        {u"http://xml.org/sax/features/use-inline-schemas", true},
        {u"http://xml.org/sax/features/use-schema-location", true},
        {u"http://xml.org/sax/features/prohibit-dtd", true},
        {u"prohibit-dtd", true},
        {u"namespaces", true},
        {u"namespace-prefixes", false},
        {u"schema-validation", false},
        {u"exhaustive-errors", false},
    };
    for (const auto& f : kFeatures) {
        if (n == f.first) { if (def) *def = f.second; return true; }
    }
    return false;
}

constexpr const char16_t* kNamespacesFeature = u"http://xml.org/sax/features/namespaces";
constexpr const char16_t* kNamespacePrefixesFeature = u"http://xml.org/sax/features/namespace-prefixes";

bool Feature(const Reader& r, const char16_t* name) {
    auto it = r.features.find(name);
    if (it != r.features.end()) return it->second;
    bool def = false;
    IsKnownFeature(name, &def);
    return def;
}

void FreeReader(X64HybridExecutor& e, Reader& r) {
    for (uint64_t va : {r.va, r.attrs_va, r.locator_va, r.base_va, r.secure_va, r.system_va, r.scratch, r.blob})
        if (va) e.HeapFree(va);
}

// Reads the guest VARIANT of parse() into XML text.
uint32_t ReadInput(X64HybridExecutor& e, uint64_t var, std::u16string& text, int depth) {
    if (!var) return kEInvalidArg;
    const uint16_t vt = Rd16(e, var);
    uint64_t data = Rd64(e, var + ole::kVariantDataOffset);
    if (vt == (ole::kVtByref | ole::kVtVariant)) return depth ? kEInvalidArg : ReadInput(e, data, text, 1);
    auto bytes_to_text = [&](const std::vector<uint8_t>& b) { text = msxml_sax::DecodeBytes(b.data(), b.size()); };
    switch (vt) {
        case ole::kVtBstr:
        case ole::kVtBstr | ole::kVtByref: {
            if (vt & ole::kVtByref) data = Rd64(e, data);
            text.clear();
            if (!data) return kSOk; // NULL BSTR is the empty string
            const uint32_t bytes = Rd32(e, data - 4);
            if (bytes > kMaxInput) return kEInvalidArg;
            return ReadUtf16(e, data, bytes / 2, text) ? kSOk : kEInvalidArg;
        }
        case ole::kVtArray | ole::kVtUi1: {
            if (!data) return kEInvalidArg;
            const uint16_t dims = Rd16(e, data);
            const uint32_t cb = Rd32(e, data + 4);
            const uint64_t pv = Rd64(e, data + 16);
            if (dims != 1 || cb != 1 || !pv) return kEInvalidArg;
            const uint32_t count = Rd32(e, data + 24);
            if (count > kMaxInput) return kEInvalidArg;
            std::vector<uint8_t> b(count);
            if (count && !e.ReadMem(pv, b.data(), count)) return kEInvalidArg;
            bytes_to_text(b);
            return kSOk;
        }
        case ole::kVtUnknown: { // IStream (ISequentialStream::Read is slot 3)
            if (!data) return kEInvalidArg;
            const uint64_t buf = e.HeapAlloc(65536 + 8, true);
            if (!buf) return kEOutOfMemory;
            std::vector<uint8_t> all;
            uint32_t hr = kSOk;
            for (;;) {
                Wr32(e, buf + 65536, 0);
                const int32_t rc = CallSlot(e, data, 3, {data, buf, 65536, buf + 65536});
                if (e.GuestCallFailed()) { hr = kEFail; break; }
                const uint32_t got = Rd32(e, buf + 65536);
                if (got > 65536) { hr = kEFail; break; }
                if (got) {
                    const size_t old = all.size();
                    if (old + got > kMaxInput) { hr = kEInvalidArg; break; }
                    all.resize(old + got);
                    e.ReadMem(buf, all.data() + old, got);
                }
                if (rc < 0) { hr = static_cast<uint32_t>(rc); break; }
                if (got == 0 || rc == 1) break; // S_FALSE / zero bytes: end of stream
            }
            e.HeapFree(buf);
            if (hr == kSOk) bytes_to_text(all);
            return hr;
        }
        default:
            return kEInvalidArg;
    }
}

uint32_t RunParse(X64HybridExecutor& e, Reader& r, const std::u16string& text) {
    if (r.parsing) return kEFail;
    r.parsing = true;
    r.pos = {};
    GuestSink sink(e, r);
    msxml_sax::Options o;
    o.namespaces = Feature(r, kNamespacesFeature);
    o.namespace_prefixes = Feature(r, kNamespacePrefixesFeature);
    o.position = &r.pos;
    msxml_sax::Error err;
    const int32_t hr = msxml_sax::Parse(text, sink, o, &err);
    if (hr < 0 && err.from_parser && r.error && !e.GuestCallFailed()) {
        std::vector<uint64_t> p;
        r.pos = err.position; // the locator now points at the offending construct
        if (PutStrings(e, r.scratch, r.scratch_cap, {&err.message}, p))
            CallSlot(e, r.error, 4, {r.error, r.locator_va, p[0], static_cast<uint32_t>(hr)}); // fatalError
    }
    r.parsing = false;
    return static_cast<uint32_t>(hr);
}

int HexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

void RegisterX64MsxmlSaxShims(X64HybridExecutor&, com::Registry& reg, std::function<GuestFileLookup(const std::string&)> resolve) {
    auto st = std::make_shared<State>();
    st->resolve = std::move(resolve);

    // ---- vtables, built on the first CoCreateInstance (the guest heap must be mapped) -----------------------------------
    auto ensure = [st](X64HybridExecutor& e) -> bool {
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->vt_reader) return true;
        st->empty_va = e.HeapAlloc(2, true);
        st->cdata_va = e.HeapAlloc(12, true);
        if (!st->empty_va || !st->cdata_va) return false;
        const char16_t cd[] = u"CDATA";
        e.WriteMem(st->cdata_va, cd, sizeof cd);

        // QueryInterface / AddRef / Release shared by the three interfaces, parameterized by what they hand out.
        auto qi = [st](const com::Guid& own, int kind) -> Method {
            return [st, own, kind](X64HybridExecutor& ex2) -> uint32_t {
                const uint64_t self = ex2.Arg(0), ppv = ex2.Arg(2);
                com::Guid iid{};
                if (!ppv) return kEPointer;
                Wr64(ex2, ppv, 0);
                if (!ex2.Arg(1) || !ex2.ReadMem(ex2.Arg(1), iid.data(), 16)) return kEInvalidArg;
                if (iid != IidUnknown() && iid != own) return kENoInterface;
                Wr64(ex2, ppv, self);
                Reader* r = kind == 0 ? st->FindReader(self) : kind == 1 ? st->Find(st->by_attrs, self) : st->Find(st->by_locator, self);
                if (r) (kind == 0 ? r->refs : kind == 1 ? r->attrs_refs : r->locator_refs)++;
                return kSOk;
            };
        };
        auto addref = [st](int kind) -> Method {
            return [st, kind](X64HybridExecutor& ex2) -> uint32_t {
                const uint64_t self = ex2.Arg(0);
                Reader* r = kind == 0 ? st->FindReader(self) : kind == 1 ? st->Find(st->by_attrs, self) : st->Find(st->by_locator, self);
                return r ? ++(kind == 0 ? r->refs : kind == 1 ? r->attrs_refs : r->locator_refs) : 0;
            };
        };
        auto release_sub = [st](int kind) -> Method {
            return [st, kind](X64HybridExecutor& ex2) -> uint32_t {
                const uint64_t self = ex2.Arg(0);
                Reader* r = kind == 0 ? st->FindReader(self) : kind == 1 ? st->Find(st->by_attrs, self) : st->Find(st->by_locator, self);
                if (!r) return 0;
                uint32_t& c = kind == 0 ? r->refs : kind == 1 ? r->attrs_refs : r->locator_refs;
                if (c > 0) --c;
                if (kind != 0 || c != 0) return c; // attributes / locator objects live as long as their reader
                // Last reference of the reader: drop what it holds, then the guest memory.
                std::unique_ptr<Reader> owned;
                {
                    std::lock_guard<std::mutex> lk(st->mu);
                    auto it = st->readers.find(self);
                    if (it == st->readers.end()) return 0;
                    owned = std::move(it->second);
                    st->readers.erase(it);
                    st->by_attrs.erase(owned->attrs_va);
                    st->by_locator.erase(owned->locator_va);
                }
                for (uint64_t h : {owned->entity, owned->content, owned->dtd, owned->error}) GuestRelease(ex2, h);
                FreeReader(ex2, *owned);
                return 0;
            };
        };

        // ISAXXMLReader
        auto handler_get = [st](uint64_t Reader::*field) -> Method {
            return [st, field](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                const uint64_t out = ex2.Arg(1);
                if (!r || !out) return kEPointer;
                const uint64_t h = r->*field;
                GuestAddRef(ex2, h);
                Wr64(ex2, out, h);
                return kSOk;
            };
        };
        auto handler_put = [st](uint64_t Reader::*field) -> Method {
            return [st, field](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                if (!r) return kEPointer;
                const uint64_t nh = ex2.Arg(1);
                const uint64_t old = r->*field;
                GuestAddRef(ex2, nh); // the new one first: putting the same pointer twice must not drop it
                r->*field = nh;
                GuestRelease(ex2, old);
                return kSOk;
            };
        };
        auto wide_get = [st](uint64_t Reader::*va_field, std::u16string Reader::*str_field) -> Method {
            return [st, va_field, str_field](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                const uint64_t out = ex2.Arg(1);
                if (!r || !out) return kEPointer;
                if (!(r->*va_field)) r->*va_field = NewWide(ex2, 0, r->*str_field);
                Wr64(ex2, out, r->*va_field);
                return kSOk;
            };
        };
        auto wide_put = [st](uint64_t Reader::*va_field, std::u16string Reader::*str_field) -> Method {
            return [st, va_field, str_field](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                if (!r) return kEPointer;
                std::u16string s;
                if (ex2.Arg(1) && !ReadZ(ex2, ex2.Arg(1), s)) return kEInvalidArg;
                r->*str_field = s;
                if (r->*va_field) { ex2.HeapFree(r->*va_field); r->*va_field = 0; }
                return kSOk;
            };
        };
        auto parse_text = [st](X64HybridExecutor& ex2, Reader& r, const std::u16string& text) { return RunParse(ex2, r, text); };

        st->vt_reader = BuildVtable(e, "ISAXXMLReader", {
            {"QueryInterface", qi(IidReader(), 0)},
            {"AddRef", addref(0)},
            {"Release", release_sub(0)},
            {"getFeature", [st](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                std::u16string name;
                bool def = false;
                if (!r || !ex2.Arg(2) || !ReadZ(ex2, ex2.Arg(1), name)) return kEPointer;
                if (!IsKnownFeature(name, &def)) return kEInvalidArg;
                auto it = r->features.find(name);
                const uint16_t v = (it != r->features.end() ? it->second : def) ? 0xFFFF : 0; // VARIANT_TRUE / FALSE
                ex2.WriteMem(ex2.Arg(2), &v, 2);
                return kSOk;
            }},
            {"putFeature", [st](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                std::u16string name;
                if (!r || !ReadZ(ex2, ex2.Arg(1), name)) return kEPointer;
                if (!IsKnownFeature(name, nullptr)) return kEInvalidArg;
                r->features[name] = (ex2.Arg(2) & 0xFFFF) != 0;
                return kSOk;
            }},
            {"getProperty", [st](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                std::u16string name;
                if (!r || !ex2.Arg(2) || !ReadZ(ex2, ex2.Arg(1), name)) return kEPointer;
                auto it = r->props.find(name);
                if (it == r->props.end()) return kEInvalidArg;
                const uint64_t var = ex2.Arg(2);
                const uint8_t zero[ole::kSizeofVariant] = {};
                ex2.WriteMem(var, zero, sizeof zero);
                ex2.WriteMem(var, &it->second.first, 2);
                Wr64(ex2, var + ole::kVariantDataOffset, it->second.second);
                return kSOk;
            }},
            {"putProperty", [st](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                std::u16string name;
                if (!r || !ex2.Arg(2) || !ReadZ(ex2, ex2.Arg(1), name)) return kEPointer;
                const uint16_t vt = Rd16(ex2, ex2.Arg(2));
                switch (vt) { // only scalars are kept; object / string / array values (handlers MSXML would call) are accepted and unused
                    case ole::kVtBool: case ole::kVtI2: case ole::kVtI4: case ole::kVtUi2: case ole::kVtUi4: case ole::kVtInt:
                    case ole::kVtUint: case ole::kVtI8: case ole::kVtUi8: case ole::kVtR4: case ole::kVtR8:
                        r->props[name] = {vt, Rd64(ex2, ex2.Arg(2) + ole::kVariantDataOffset)};
                        break;
                    default:
                        break;
                }
                return kSOk;
            }},
            {"getEntityResolver", handler_get(&Reader::entity)},
            {"putEntityResolver", handler_put(&Reader::entity)},
            {"getContentHandler", handler_get(&Reader::content)},
            {"putContentHandler", handler_put(&Reader::content)},
            {"getDTDHandler", handler_get(&Reader::dtd)},
            {"putDTDHandler", handler_put(&Reader::dtd)},
            {"getErrorHandler", handler_get(&Reader::error)},
            {"putErrorHandler", handler_put(&Reader::error)},
            {"getBaseURL", wide_get(&Reader::base_va, &Reader::base)},
            {"putBaseURL", wide_put(&Reader::base_va, &Reader::base)},
            {"getSecureBaseURL", wide_get(&Reader::secure_va, &Reader::secure_base)},
            {"putSecureBaseURL", wide_put(&Reader::secure_va, &Reader::secure_base)},
            {"parse", [st, parse_text](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                if (!r) return kEPointer;
                std::u16string text;
                const uint32_t hr = ReadInput(ex2, ex2.Arg(1), text, 0); // a VARIANT is passed by hidden pointer on x64
                if (hr != kSOk) return hr;
                r->system_id.clear();
                return parse_text(ex2, *r, text);
            }},
            {"parseURL", [st, parse_text](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = st->FindReader(ex2.Arg(0));
                std::u16string wurl;
                if (!r || !ReadZ(ex2, ex2.Arg(1), wurl, 1u << 15)) return kEInvalidArg;
                std::string path = Utf16ToUtf8(wurl);
                // "file:///C:/x", "file://C:/x" and the "file:\\C:\x" form AoM builds: scheme, then any run of '/' or '\\' before the
                // drive letter. Percent escapes are decoded for file: URLs only.
                std::string lower_scheme = path.substr(0, 5);
                for (char& c : lower_scheme) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
                if (lower_scheme == "file:") {
                    size_t k = 5;
                    while (k < path.size() && (path[k] == '/' || path[k] == '\\')) ++k;
                    const bool drive = k + 1 < path.size() && path[k + 1] == ':';
                    path = (drive ? "" : "\\") + path.substr(k);
                    std::string dec;
                    for (size_t j = 0; j < path.size(); ++j) {
                        if (path[j] == '%' && j + 2 < path.size() && HexDigit(path[j + 1]) >= 0 && HexDigit(path[j + 2]) >= 0) {
                            dec.push_back(static_cast<char>(HexDigit(path[j + 1]) * 16 + HexDigit(path[j + 2])));
                            j += 2;
                        } else {
                            dec.push_back(path[j]);
                        }
                    }
                    path = dec;
                }
                std::vector<uint8_t> bytes;
                bool ok = false;
                if (path.find("://") == std::string::npos) {
                    const GuestFileLookup lk = st->resolve ? st->resolve(path) : GuestFileLookup{};
                    if (lk.status == GuestFileLookup::Found && !lk.host.empty() && S_ISREG(lk.st.st_mode) &&
                        static_cast<uint64_t>(lk.st.st_size) <= kMaxInput) {
                        if (FILE* f = std::fopen(lk.host.c_str(), "rb")) {
                            bytes.resize(static_cast<size_t>(lk.st.st_size));
                            ok = bytes.empty() || std::fread(bytes.data(), 1, bytes.size(), f) == bytes.size();
                            std::fclose(f);
                        }
                    }
                }
                r->system_id = wurl;
                if (r->system_va) { ex2.HeapFree(r->system_va); r->system_va = 0; }
                if (!ok) { // like MSXML: fatalError with the system error, then the failure
                    if (r->error) {
                        const std::u16string msg = u"System error: -2146697210.";
                        std::vector<uint64_t> p;
                        if (PutStrings(ex2, r->scratch, r->scratch_cap, {&msg}, p))
                            CallSlot(ex2, r->error, 4, {r->error, r->locator_va, p[0], msxml_sax::kInetEObjectNotFound});
                    }
                    return msxml_sax::kInetEObjectNotFound;
                }
                return parse_text(ex2, *r, msxml_sax::DecodeBytes(bytes.data(), bytes.size()));
            }},
        });

        // ISAXAttributes: the attributes of the startElement in flight (valid only inside that callback, like MSXML's).
        auto attr_owner = [st](X64HybridExecutor& ex2) { return st->Find(st->by_attrs, ex2.Arg(0)); };
        auto emit = [st](X64HybridExecutor& ex2, Reader& r, int idx, int which, uint64_t pp, uint64_t pc) -> uint32_t {
            if (idx < 0 || static_cast<size_t>(idx) >= r.attrs.size()) {
                Wr64(ex2, pp, 0);
                Wr32(ex2, pc, 0);
                return kEInvalidArg;
            }
            const Attribute& a = r.attrs[idx];
            uint64_t ptr;
            size_t cch;
            switch (which) {
                case 0: ptr = r.attr_ptrs[idx][0]; cch = a.uri.size(); break;
                case 1: ptr = r.attr_ptrs[idx][1]; cch = a.local_name.size(); break;
                case 2: ptr = r.attr_ptrs[idx][2]; cch = a.qname.size(); break;
                case 3: ptr = r.attr_ptrs[idx][3]; cch = a.value.size(); break;
                default: ptr = st->cdata_va; cch = 5; break; // every attribute is CDATA (no DTD)
            }
            Wr64(ex2, pp, ptr);
            Wr32(ex2, pc, static_cast<uint32_t>(cch));
            return kSOk;
        };
        auto by_index = [attr_owner, emit](int which) -> Method {
            return [attr_owner, emit, which](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = attr_owner(ex2);
                if (!r) return kEPointer;
                return emit(ex2, *r, static_cast<int32_t>(ex2.Arg(1)), which, ex2.Arg(2), ex2.Arg(3));
            };
        };
        auto find_name = [](X64HybridExecutor& ex2, const Reader& r) -> int {
            std::u16string u, l;
            if (!ReadUtf16(ex2, ex2.Arg(1), static_cast<int32_t>(ex2.Arg(2)), u) || !ReadUtf16(ex2, ex2.Arg(3), static_cast<int32_t>(ex2.Arg(4)), l)) return -1;
            for (size_t k = 0; k < r.attrs.size(); ++k) if (r.attrs[k].uri == u && r.attrs[k].local_name == l) return static_cast<int>(k);
            return -1;
        };
        auto find_q = [](X64HybridExecutor& ex2, const Reader& r) -> int {
            std::u16string q;
            if (!ReadUtf16(ex2, ex2.Arg(1), static_cast<int32_t>(ex2.Arg(2)), q)) return -1;
            for (size_t k = 0; k < r.attrs.size(); ++k) if (r.attrs[k].qname == q) return static_cast<int>(k);
            return -1;
        };
        st->vt_attrs = BuildVtable(e, "ISAXAttributes", {
            {"QueryInterface", qi(IidAttributes(), 1)},
            {"AddRef", addref(1)},
            {"Release", release_sub(1)},
            {"getLength", [attr_owner](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = attr_owner(ex2);
                if (!r || !ex2.Arg(1)) return kEPointer;
                Wr32(ex2, ex2.Arg(1), static_cast<uint32_t>(r->attrs.size()));
                return kSOk;
            }},
            {"getURI", by_index(0)},
            {"getLocalName", by_index(1)},
            {"getQName", by_index(2)},
            {"getName", [attr_owner](X64HybridExecutor& ex2) -> uint32_t { // (idx, &uri, &cchUri, &local, &cchLocal, &qname, &cchQ)
                Reader* r = attr_owner(ex2);
                if (!r) return kEPointer;
                const int32_t idx = static_cast<int32_t>(ex2.Arg(1));
                if (idx < 0 || static_cast<size_t>(idx) >= r->attrs.size()) return kEInvalidArg;
                const Attribute& a = r->attrs[idx];
                const auto& p = r->attr_ptrs[idx];
                Wr64(ex2, ex2.Arg(2), p[0]); Wr32(ex2, ex2.Arg(3), static_cast<uint32_t>(a.uri.size()));
                Wr64(ex2, ex2.Arg(4), p[1]); Wr32(ex2, ex2.Arg(5), static_cast<uint32_t>(a.local_name.size()));
                Wr64(ex2, ex2.Arg(6), p[2]); Wr32(ex2, ex2.Arg(7), static_cast<uint32_t>(a.qname.size()));
                return kSOk;
            }},
            {"getIndexFromName", [attr_owner, find_name](X64HybridExecutor& ex2) -> uint32_t { // (uri, cch, local, cch, &idx)
                Reader* r = attr_owner(ex2);
                if (!r || !ex2.Arg(5)) return kEPointer;
                const int i = find_name(ex2, *r);
                Wr32(ex2, ex2.Arg(5), static_cast<uint32_t>(i));
                return i < 0 ? kEInvalidArg : kSOk;
            }},
            {"getIndexFromQName", [attr_owner, find_q](X64HybridExecutor& ex2) -> uint32_t { // (qname, cch, &idx)
                Reader* r = attr_owner(ex2);
                if (!r || !ex2.Arg(3)) return kEPointer;
                const int i = find_q(ex2, *r);
                Wr32(ex2, ex2.Arg(3), static_cast<uint32_t>(i));
                return i < 0 ? kEInvalidArg : kSOk;
            }},
            {"getType", by_index(4)},
            {"getTypeFromName", [attr_owner, find_name, emit](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = attr_owner(ex2);
                return r ? emit(ex2, *r, find_name(ex2, *r), 4, ex2.Arg(5), ex2.Arg(6)) : kEPointer;
            }},
            {"getTypeFromQName", [attr_owner, find_q, emit](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = attr_owner(ex2);
                return r ? emit(ex2, *r, find_q(ex2, *r), 4, ex2.Arg(3), ex2.Arg(4)) : kEPointer;
            }},
            {"getValue", by_index(3)},
            {"getValueFromName", [attr_owner, find_name, emit](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = attr_owner(ex2);
                return r ? emit(ex2, *r, find_name(ex2, *r), 3, ex2.Arg(5), ex2.Arg(6)) : kEPointer;
            }},
            {"getValueFromQName", [attr_owner, find_q, emit](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = attr_owner(ex2);
                return r ? emit(ex2, *r, find_q(ex2, *r), 3, ex2.Arg(3), ex2.Arg(4)) : kEPointer;
            }},
        });

        // ISAXLocator
        auto loc_owner = [st](X64HybridExecutor& ex2) { return st->Find(st->by_locator, ex2.Arg(0)); };
        st->vt_locator = BuildVtable(e, "ISAXLocator", {
            {"QueryInterface", qi(IidLocator(), 2)},
            {"AddRef", addref(2)},
            {"Release", release_sub(2)},
            {"getColumnNumber", [loc_owner](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = loc_owner(ex2);
                if (!r || !ex2.Arg(1)) return kEPointer;
                Wr32(ex2, ex2.Arg(1), static_cast<uint32_t>(r->pos.column));
                return kSOk;
            }},
            {"getLineNumber", [loc_owner](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = loc_owner(ex2);
                if (!r || !ex2.Arg(1)) return kEPointer;
                Wr32(ex2, ex2.Arg(1), static_cast<uint32_t>(r->pos.line));
                return kSOk;
            }},
            {"getPublicId", [st, loc_owner](X64HybridExecutor& ex2) -> uint32_t {
                if (!loc_owner(ex2) || !ex2.Arg(1)) return kEPointer;
                Wr64(ex2, ex2.Arg(1), st->empty_va);
                return kSOk;
            }},
            {"getSystemId", [st, loc_owner](X64HybridExecutor& ex2) -> uint32_t {
                Reader* r = loc_owner(ex2);
                if (!r || !ex2.Arg(1)) return kEPointer;
                if (r->system_id.empty()) { Wr64(ex2, ex2.Arg(1), st->empty_va); return kSOk; }
                if (!r->system_va) r->system_va = NewWide(ex2, 0, r->system_id);
                Wr64(ex2, ex2.Arg(1), r->system_va);
                return kSOk;
            }},
        });
        return st->vt_reader && st->vt_attrs && st->vt_locator;
    };

    // ---- factory shared by the three CLSIDs -------------------------------------------------------------------------------
    auto make = [st, ensure](X64HybridExecutor& e, uint64_t outer, const com::Guid& iid, uint64_t* obj) -> uint32_t {
        if (outer) return kClassENoAggregation;
        if (iid != IidUnknown() && iid != IidReader()) return kENoInterface;
        if (!ensure(e)) return kEOutOfMemory;
        auto r = std::make_unique<Reader>();
        r->va = e.HeapAlloc(16, true);
        r->attrs_va = e.HeapAlloc(16, true);
        r->locator_va = e.HeapAlloc(16, true);
        if (!r->va || !r->attrs_va || !r->locator_va) {
            for (uint64_t va : {r->va, r->attrs_va, r->locator_va}) if (va) e.HeapFree(va);
            return kEOutOfMemory;
        }
        e.WriteU64(r->va, st->vt_reader);
        e.WriteU64(r->attrs_va, st->vt_attrs);
        e.WriteU64(r->locator_va, st->vt_locator);
        *obj = r->va;
        std::lock_guard<std::mutex> lk(st->mu);
        st->by_attrs[r->attrs_va] = r.get();
        st->by_locator[r->locator_va] = r.get();
        st->readers[r->va] = std::move(r);
        return kSOk;
    };
    for (const char16_t* clsid : {u"{88D96A0C-F192-11D4-A65F-0040963251E5}",   // SAXXMLReader60
                                  u"{7C6E29BC-8B8B-4C3D-859E-AF6CD158BE0F}",   // SAXXMLReader40
                                  u"{3124C396-FB13-4836-A6AD-1317F1713688}"})  // SAXXMLReader30
        reg.RegisterFactory(MakeGuid(clsid), make);
}

} // namespace macky
