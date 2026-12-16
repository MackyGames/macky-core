// crypt32.dll certificate stores, contexts and chains over the macOS root CAs (see the header).

#include "macky/x64_recomp/x64_shims_crypt32.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#pragma clang diagnostic ignored "-Wdeprecated-declarations" // CC_MD5 / CC_SHA1: CertGetCertificateContextProperty still reports them

namespace macky {

namespace {

using namespace crypt32;
using E = X64HybridExecutor;
using Bytes = std::vector<uint8_t>;

// ------------------------------------------------------------------------------------------------------------------
// DER
// ------------------------------------------------------------------------------------------------------------------

struct Tlv {
    uint8_t tag = 0;
    size_t start = 0, content = 0, len = 0; // [start, content) is the header, [content, content + len) the value
    size_t end() const { return content + len; }
};

bool ParseTlv(const Bytes& d, size_t pos, size_t limit, Tlv& t) {
    if (pos + 2 > limit || limit > d.size()) return false;
    t.tag = d[pos];
    if ((t.tag & 0x1F) == 0x1F) return false; // high tag numbers do not occur in certificates
    size_t p = pos + 1;
    size_t len = d[p++];
    if (len & 0x80) {
        const size_t n = len & 0x7F;
        if (n == 0 || n > 4 || p + n > limit) return false;
        len = 0;
        for (size_t i = 0; i < n; ++i) len = (len << 8) | d[p++];
    }
    if (len > limit - p) return false;
    t.start = pos;
    t.content = p;
    t.len = len;
    return true;
}

std::string OidToString(const uint8_t* p, size_t n) {
    if (n == 0) return {};
    std::string s = std::to_string(p[0] / 40) + "." + std::to_string(p[0] % 40);
    uint64_t v = 0;
    for (size_t i = 1; i < n; ++i) {
        v = (v << 7) | (p[i] & 0x7F);
        if (!(p[i] & 0x80)) { s += "." + std::to_string(v); v = 0; }
    }
    return s;
}

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) { out.push_back(static_cast<char>(0xE0 | (cp >> 12))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else { out.push_back(static_cast<char>(0xF0 | (cp >> 18))); out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
}

// A DER string value (UTF8, Printable, IA5, T61 / Latin-1, BMP, Universal) as UTF-8.
std::string StringValue(const Bytes& d, const Tlv& t) {
    std::string out;
    const uint8_t* p = d.data() + t.content;
    switch (t.tag) {
        case 0x1E: // BMPString (UTF-16BE)
            for (size_t i = 0; i + 1 < t.len; i += 2) {
                uint32_t c = (p[i] << 8) | p[i + 1];
                if (c >= 0xD800 && c < 0xDC00 && i + 3 < t.len) {
                    const uint32_t lo = (p[i + 2] << 8) | p[i + 3];
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                }
                AppendUtf8(out, c);
            }
            break;
        case 0x1C: // UniversalString (UTF-32BE)
            for (size_t i = 0; i + 3 < t.len; i += 4) AppendUtf8(out, (uint32_t(p[i]) << 24) | (uint32_t(p[i + 1]) << 16) | (uint32_t(p[i + 2]) << 8) | p[i + 3]);
            break;
        case 0x14: case 0x13: case 0x16: // T61 (treated as Latin-1), Printable, IA5
            for (size_t i = 0; i < t.len; ++i) AppendUtf8(out, p[i]);
            break;
        default: out.assign(reinterpret_cast<const char*>(p), t.len); break; // UTF8String and anything else
    }
    return out;
}

std::u16string ToUtf16(const std::string& s) {
    std::u16string out;
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xF0) { cp = c & 7; n = 4; }
        else if (c >= 0xE0) { cp = c & 15; n = 3; }
        else if (c >= 0xC0) { cp = c & 31; n = 2; }
        if (n > 1) {
            if (i + n > s.size()) break;
            for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<uint8_t>(s[i + k]) & 0x3F);
        }
        i += n;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::string ToAnsi(const std::string& utf8) { // "ANSI" output: Latin-1, '?' for what does not fit
    std::string out;
    for (char16_t c : ToUtf16(utf8)) out.push_back(c < 0x100 ? static_cast<char>(c) : '?');
    return out;
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

struct Rdn {
    std::string oid, value;
};

struct Ext {
    std::string oid;
    bool critical = false;
    size_t value_off = 0, value_len = 0; // contents of the OCTET STRING
};

struct Cert {
    Bytes der;
    uint32_t version = 0;
    size_t serial_off = 0, serial_len = 0;
    std::string sig_oid, spki_oid;
    size_t sig_params_off = 0, sig_params_len = 0, spki_params_off = 0, spki_params_len = 0;
    size_t issuer_off = 0, issuer_len = 0, subject_off = 0, subject_len = 0, spki_off = 0, spki_len = 0;
    size_t key_off = 0, key_len = 0;
    uint32_t key_unused = 0;
    uint64_t not_before = 0, not_after = 0; // FILETIME
    std::vector<Rdn> issuer, subject;
    std::vector<Ext> exts;
    std::vector<std::string> san_dns, san_email, san_uri, san_upn;

    Bytes Slice(size_t off, size_t len) const { return Bytes(der.begin() + off, der.begin() + off + len); }
    Bytes IssuerDer() const { return Slice(issuer_off, issuer_len); }
    Bytes SubjectDer() const { return Slice(subject_off, subject_len); }
};

uint64_t ParseTime(const Bytes& d, const Tlv& t) {
    std::string s(reinterpret_cast<const char*>(d.data() + t.content), t.len);
    int y = 0, mo = 0, da = 0, h = 0, mi = 0, se = 0;
    auto num = [&](size_t at, size_t n) { int v = 0; for (size_t i = 0; i < n && at + i < s.size(); ++i) v = v * 10 + (s[at + i] - '0'); return v; };
    size_t p;
    if (t.tag == 0x17) { y = num(0, 2); y += y >= 50 ? 1900 : 2000; p = 2; }
    else { y = num(0, 4); p = 4; }
    mo = num(p, 2); da = num(p + 2, 2); h = num(p + 4, 2); mi = num(p + 6, 2);
    if (s.size() >= p + 10 && s[p + 8] >= '0' && s[p + 8] <= '9') se = num(p + 8, 2);
    // days from civil (Howard Hinnant) -> days since 1970, then to FILETIME
    y -= mo <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + da - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
    const int64_t secs = days * 86400 + h * 3600 + mi * 60 + se;
    return static_cast<uint64_t>(secs + 11644473600ll) * 10000000ull;
}

bool ParseName(const Bytes& d, size_t off, size_t len, std::vector<Rdn>& out) {
    size_t pos = off;
    const size_t end = off + len;
    while (pos < end) {
        Tlv set;
        if (!ParseTlv(d, pos, end, set) || set.tag != 0x31) return false;
        size_t p = set.content;
        while (p < set.end()) {
            Tlv atv, oid, val;
            if (!ParseTlv(d, p, set.end(), atv) || atv.tag != 0x30) return false;
            if (!ParseTlv(d, atv.content, atv.end(), oid) || oid.tag != 0x06) return false;
            if (!ParseTlv(d, oid.end(), atv.end(), val)) return false;
            out.push_back({OidToString(d.data() + oid.content, oid.len), StringValue(d, val)});
            p = atv.end();
        }
        pos = set.end();
    }
    return true;
}

void ParseSan(const Bytes& d, const Ext& e, Cert& c) {
    Tlv seq;
    if (!ParseTlv(d, e.value_off, e.value_off + e.value_len, seq) || seq.tag != 0x30) return;
    size_t p = seq.content;
    while (p < seq.end()) {
        Tlv g;
        if (!ParseTlv(d, p, seq.end(), g)) return;
        const std::string v(reinterpret_cast<const char*>(d.data() + g.content), g.len);
        if (g.tag == 0x82) c.san_dns.push_back(v);
        else if (g.tag == 0x81) c.san_email.push_back(v);
        else if (g.tag == 0x86) c.san_uri.push_back(v);
        else if (g.tag == 0xA0) { // otherName: OID + [0] EXPLICIT value
            Tlv oid, wrap, str;
            if (ParseTlv(d, g.content, g.end(), oid) && oid.tag == 0x06 && OidToString(d.data() + oid.content, oid.len) == "1.3.6.1.4.1.311.20.2.3" &&
                ParseTlv(d, oid.end(), g.end(), wrap) && ParseTlv(d, wrap.content, wrap.end(), str))
                c.san_upn.push_back(StringValue(d, str));
        }
        p = g.end();
    }
}

// Whole-buffer parse of an X.509 certificate; false when it is not one.
bool ParseCert(Bytes der, Cert& c) {
    c = Cert();
    c.der = std::move(der);
    const Bytes& d = c.der;
    Tlv outer, tbs, t;
    if (!ParseTlv(d, 0, d.size(), outer) || outer.tag != 0x30 || outer.end() != d.size()) return false;
    if (!ParseTlv(d, outer.content, outer.end(), tbs) || tbs.tag != 0x30) return false;
    size_t p = tbs.content;
    if (!ParseTlv(d, p, tbs.end(), t)) return false;
    if (t.tag == 0xA0) { // version
        Tlv v;
        if (!ParseTlv(d, t.content, t.end(), v) || v.tag != 0x02 || v.len == 0) return false;
        c.version = d[v.content + v.len - 1];
        p = t.end();
        if (!ParseTlv(d, p, tbs.end(), t)) return false;
    }
    if (t.tag != 0x02) return false; // serial
    c.serial_off = t.content; c.serial_len = t.len;
    p = t.end();
    auto algid = [&](std::string& oid, size_t& po, size_t& pl) {
        Tlv a, o;
        if (!ParseTlv(d, p, tbs.end(), a) || a.tag != 0x30 || !ParseTlv(d, a.content, a.end(), o) || o.tag != 0x06) return false;
        oid = OidToString(d.data() + o.content, o.len);
        po = o.end(); pl = a.end() - o.end();
        p = a.end();
        return true;
    };
    if (!algid(c.sig_oid, c.sig_params_off, c.sig_params_len)) return false;
    if (!ParseTlv(d, p, tbs.end(), t) || t.tag != 0x30) return false; // issuer
    c.issuer_off = t.start; c.issuer_len = t.end() - t.start;
    if (!ParseName(d, t.content, t.len, c.issuer)) return false;
    p = t.end();
    Tlv val, nb, na;
    if (!ParseTlv(d, p, tbs.end(), val) || val.tag != 0x30 || !ParseTlv(d, val.content, val.end(), nb) || !ParseTlv(d, nb.end(), val.end(), na)) return false;
    c.not_before = ParseTime(d, nb);
    c.not_after = ParseTime(d, na);
    p = val.end();
    if (!ParseTlv(d, p, tbs.end(), t) || t.tag != 0x30) return false; // subject
    c.subject_off = t.start; c.subject_len = t.end() - t.start;
    if (!ParseName(d, t.content, t.len, c.subject)) return false;
    p = t.end();
    Tlv spki, alg, key;
    if (!ParseTlv(d, p, tbs.end(), spki) || spki.tag != 0x30) return false;
    c.spki_off = spki.start; c.spki_len = spki.end() - spki.start;
    {
        const size_t save = p;
        p = spki.content;
        Tlv a, o;
        if (!ParseTlv(d, p, spki.end(), a) || a.tag != 0x30 || !ParseTlv(d, a.content, a.end(), o) || o.tag != 0x06) return false;
        c.spki_oid = OidToString(d.data() + o.content, o.len);
        c.spki_params_off = o.end(); c.spki_params_len = a.end() - o.end();
        if (!ParseTlv(d, a.end(), spki.end(), key) || key.tag != 0x03 || key.len < 1) return false;
        c.key_unused = d[key.content];
        c.key_off = key.content + 1; c.key_len = key.len - 1;
        (void)alg;
        p = save;
    }
    p = spki.end();
    while (p < tbs.end()) { // [1] issuerUID, [2] subjectUID, [3] extensions
        if (!ParseTlv(d, p, tbs.end(), t)) return false;
        if (t.tag == 0xA3) {
            Tlv list;
            if (!ParseTlv(d, t.content, t.end(), list) || list.tag != 0x30) return false;
            size_t q = list.content;
            while (q < list.end()) {
                Tlv ex, o, n;
                if (!ParseTlv(d, q, list.end(), ex) || ex.tag != 0x30 || !ParseTlv(d, ex.content, ex.end(), o) || o.tag != 0x06) return false;
                Ext e;
                e.oid = OidToString(d.data() + o.content, o.len);
                size_t r = o.end();
                if (!ParseTlv(d, r, ex.end(), n)) return false;
                if (n.tag == 0x01) { e.critical = n.len && d[n.content] != 0; r = n.end(); if (!ParseTlv(d, r, ex.end(), n)) return false; }
                if (n.tag != 0x04) return false;
                e.value_off = n.content; e.value_len = n.len;
                if (e.oid == "2.5.29.17") ParseSan(d, e, c);
                c.exts.push_back(std::move(e));
                q = ex.end();
            }
        }
        p = t.end();
    }
    Tlv sigalg, sig;
    if (!ParseTlv(d, tbs.end(), outer.end(), sigalg) || sigalg.tag != 0x30 || !ParseTlv(d, sigalg.end(), outer.end(), sig) || sig.tag != 0x03) return false;
    return true;
}

// ------------------------------------------------------------------------------------------------------------------
// Names
// ------------------------------------------------------------------------------------------------------------------

const char* RdnShort(const std::string& oid) {
    static const std::map<std::string, const char*> k = {{"2.5.4.3", "CN"}, {"2.5.4.10", "O"}, {"2.5.4.11", "OU"}, {"2.5.4.6", "C"},
                                                         {"2.5.4.7", "L"}, {"2.5.4.8", "S"}, {"1.2.840.113549.1.9.1", "E"},
                                                         {"0.9.2342.19200300.100.1.25", "DC"}, {"2.5.4.5", "SERIALNUMBER"}};
    auto it = k.find(oid);
    return it == k.end() ? nullptr : it->second;
}

std::string FirstRdn(const std::vector<Rdn>& n, const std::string& oid) {
    for (const Rdn& r : n) if (r.oid == oid) return r.value;
    return {};
}

std::string SimpleName(const std::vector<Rdn>& n) {
    for (const char* oid : {"2.5.4.3", "2.5.4.11", "2.5.4.10", "1.2.840.113549.1.9.1"}) {
        std::string v = FirstRdn(n, oid);
        if (!v.empty()) return v;
    }
    return {};
}

std::string NameToStr(const std::vector<Rdn>& n) { // CERT_X500_NAME_STR: most specific first
    std::string s;
    for (size_t i = n.size(); i-- > 0;) {
        if (!s.empty()) s += ", ";
        const char* sh = RdnShort(n[i].oid);
        s += (sh ? std::string(sh) : n[i].oid) + "=" + n[i].value;
    }
    return s;
}

bool HostMatches(const std::string& pattern_in, const std::string& host_in) {
    const std::string pat = Lower(pattern_in), host = Lower(host_in);
    if (pat.size() > 2 && pat[0] == '*' && pat[1] == '.') {
        const size_t dot = host.find('.');
        return dot != std::string::npos && host.compare(dot, std::string::npos, pat, 1, std::string::npos) == 0 && dot > 0;
    }
    return pat == host;
}

Bytes Digest(int alg, const uint8_t* p, size_t n) {
    Bytes out;
    if (alg == 1) { out.resize(CC_SHA1_DIGEST_LENGTH); CC_SHA1(p, static_cast<CC_LONG>(n), out.data()); }
    else if (alg == 5) { out.resize(CC_MD5_DIGEST_LENGTH); CC_MD5(p, static_cast<CC_LONG>(n), out.data()); }
    else { out.resize(CC_SHA256_DIGEST_LENGTH); CC_SHA256(p, static_cast<CC_LONG>(n), out.data()); }
    return out;
}

// ------------------------------------------------------------------------------------------------------------------
// macOS root bundle
// ------------------------------------------------------------------------------------------------------------------

Bytes Base64Decode(const std::string& s) {
    Bytes out;
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : s) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+') v = 62;
        else if (ch == '/') v = 63;
        else continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF)); }
    }
    return out;
}

const std::vector<Bytes>& SystemRoots() {
    static const std::vector<Bytes> roots = [] {
        std::vector<Bytes> v;
        for (const char* path : {"/etc/ssl/cert.pem", "/private/etc/ssl/cert.pem"}) {
            std::ifstream f(path);
            if (!f) continue;
            std::string line, body;
            bool in = false;
            while (std::getline(f, line)) {
                if (line.rfind("-----BEGIN CERTIFICATE-----", 0) == 0) { in = true; body.clear(); }
                else if (line.rfind("-----END CERTIFICATE-----", 0) == 0 && in) {
                    in = false;
                    Bytes der = Base64Decode(body);
                    Cert c;
                    if (ParseCert(der, c)) v.push_back(std::move(der));
                } else if (in) body += line;
            }
            if (!v.empty()) break;
        }
        return v;
    }();
    return roots;
}

// ------------------------------------------------------------------------------------------------------------------
// State
// ------------------------------------------------------------------------------------------------------------------

struct Entry {
    uint64_t seq = 0;
    Bytes der;
};
struct StoreData {
    std::vector<Entry> entries;
    uint64_t next_seq = 1;
};
struct Store {
    std::shared_ptr<StoreData> data;
    std::string name;
    uint32_t flags = 0;
    bool closed = false;
    uint32_t live_contexts = 0;
    uint64_t enumerated = 0;
};
struct Ctx {
    uint64_t store = 0; // HCERTSTORE (0 = none)
    uint64_t seq = 0;   // entry seq inside the store (0 = standalone)
    uint32_t refs = 1;
    std::shared_ptr<Cert> cert;
};
struct Chain {
    uint32_t refs = 1;
    std::vector<uint64_t> ctxs;
};

struct State {
    std::mutex mu;
    std::map<uint64_t, Store> stores;
    std::map<uint64_t, Ctx> ctxs;
    std::map<uint64_t, Chain> chains;
    std::map<std::string, std::shared_ptr<StoreData>> system; // "<location>/<lowercase name>"
    std::set<std::string> traced;
};

bool IsRootStoreName(const std::string& lower) { return lower == "root" || lower == "ca" || lower == "authroot"; }

std::shared_ptr<StoreData> NewRootData() {
    auto d = std::make_shared<StoreData>();
    for (const Bytes& der : SystemRoots()) d->entries.push_back({d->next_seq++, der});
    return d;
}

// ------------------------------------------------------------------------------------------------------------------
// Guest blocks
// ------------------------------------------------------------------------------------------------------------------

constexpr uint64_t kTebLastError = 0x68;
void SetErr(E& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }

struct Block {
    Bytes buf;
    uint64_t base;
    size_t Reserve(size_t n) { // 8-aligned
        while (buf.size() % 8) buf.push_back(0);
        const size_t off = buf.size();
        buf.resize(off + n, 0);
        return off;
    }
    void Put(size_t off, const void* p, size_t n) { std::memcpy(buf.data() + off, p, n); }
    void U32(size_t off, uint32_t v) { Put(off, &v, 4); }
    void U64(size_t off, uint64_t v) { Put(off, &v, 8); }
    uint64_t Va(size_t off) const { return base + off; }
    size_t Str(const std::string& s) { const size_t o = Reserve(s.size() + 1); Put(o, s.data(), s.size()); return o; }
};

// CERT_CONTEXT (40) + CERT_INFO (208) + DER + the strings / blobs CERT_INFO points at.
Bytes BuildContext(const Cert& c, uint64_t base, uint64_t store) {
    Block b{{}, base};
    const size_t ctx = b.Reserve(kSizeofCertContext);
    const size_t info = b.Reserve(kSizeofCertInfo);
    const size_t der = b.Reserve(c.der.size());
    b.Put(der, c.der.data(), c.der.size());
    Bytes serial(c.der.begin() + c.serial_off, c.der.begin() + c.serial_off + c.serial_len);
    std::reverse(serial.begin(), serial.end()); // CRYPT_INTEGER_BLOB is little-endian
    const size_t ser = b.Reserve(serial.size());
    b.Put(ser, serial.data(), serial.size());
    const size_t sigoid = b.Str(c.sig_oid), spkioid = b.Str(c.spki_oid);
    const size_t next = b.Reserve(c.exts.size() * 32);
    std::vector<size_t> extoid;
    for (const Ext& e : c.exts) extoid.push_back(b.Str(e.oid));

    b.U32(ctx + 0, kX509AsnEncoding);
    b.U64(ctx + 8, b.Va(der));
    b.U32(ctx + 16, static_cast<uint32_t>(c.der.size()));
    b.U64(ctx + 24, b.Va(info));
    b.U64(ctx + 32, store);

    b.U32(info + 0, c.version);
    b.U32(info + 8, static_cast<uint32_t>(serial.size()));
    b.U64(info + 16, b.Va(ser));
    b.U64(info + 24, b.Va(sigoid));
    b.U32(info + 32, static_cast<uint32_t>(c.sig_params_len));
    b.U64(info + 40, c.sig_params_len ? b.Va(der + c.sig_params_off) : 0);
    b.U32(info + 48, static_cast<uint32_t>(c.issuer_len));
    b.U64(info + 56, b.Va(der + c.issuer_off));
    b.U64(info + 64, c.not_before);
    b.U64(info + 72, c.not_after);
    b.U32(info + 80, static_cast<uint32_t>(c.subject_len));
    b.U64(info + 88, b.Va(der + c.subject_off));
    b.U64(info + 96, b.Va(spkioid));
    b.U32(info + 104, static_cast<uint32_t>(c.spki_params_len));
    b.U64(info + 112, c.spki_params_len ? b.Va(der + c.spki_params_off) : 0);
    b.U32(info + 120, static_cast<uint32_t>(c.key_len));
    b.U64(info + 128, b.Va(der + c.key_off));
    b.U32(info + 136, c.key_unused);
    b.U32(info + 192, static_cast<uint32_t>(c.exts.size()));
    b.U64(info + 200, c.exts.empty() ? 0 : b.Va(next));
    for (size_t i = 0; i < c.exts.size(); ++i) {
        b.U64(next + 32 * i, b.Va(extoid[i]));
        b.U32(next + 32 * i + 8, c.exts[i].critical ? 1 : 0);
        b.U32(next + 32 * i + 16, static_cast<uint32_t>(c.exts[i].value_len));
        b.U64(next + 32 * i + 24, b.Va(der + c.exts[i].value_off));
    }
    return b.buf;
}

uint64_t ReadWideZ(E& e, uint64_t va, std::string& out, size_t max_chars = 1024) {
    out.clear();
    std::u16string w;
    for (size_t i = 0; i < max_chars; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2)) return 0;
        if (!c) break;
        w.push_back(static_cast<char16_t>(c));
    }
    for (size_t i = 0; i < w.size(); ++i) {
        uint32_t cp = w[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < w.size()) cp = 0x10000 + ((cp - 0xD800) << 10) + (w[++i] - 0xDC00);
        AppendUtf8(out, cp);
    }
    return 1;
}

bool ReadAnsiZ(E& e, uint64_t va, std::string& out) {
    out.clear();
    for (size_t i = 0; i < 1024; ++i) {
        uint8_t c = 0;
        if (!e.ReadMem(va + i, &c, 1)) return false;
        if (!c) return true;
        AppendUtf8(out, c);
    }
    return true;
}

// ------------------------------------------------------------------------------------------------------------------
// Trust (Security.framework, ROOT store as the only anchors)
// ------------------------------------------------------------------------------------------------------------------

SecCertificateRef MakeSecCert(const Bytes& der) {
    CFDataRef data = CFDataCreate(nullptr, der.data(), static_cast<CFIndex>(der.size()));
    SecCertificateRef c = data ? SecCertificateCreateWithData(nullptr, data) : nullptr;
    if (data) CFRelease(data);
    return c;
}

CFArrayRef RootAnchors() {
    static CFArrayRef anchors = [] {
        CFMutableArrayRef a = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        for (const Bytes& der : SystemRoots()) {
            if (SecCertificateRef c = MakeSecCert(der)) { CFArrayAppendValue(a, c); CFRelease(c); }
        }
        return static_cast<CFArrayRef>(a);
    }();
    return anchors;
}

bool TrustEvaluates(const std::vector<std::shared_ptr<Cert>>& chain, uint64_t now_filetime) {
    CFMutableArrayRef certs = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    for (const auto& c : chain) {
        SecCertificateRef sc = MakeSecCert(c->der);
        if (!sc) { CFRelease(certs); return false; }
        CFArrayAppendValue(certs, sc);
        CFRelease(sc);
    }
    SecPolicyRef policy = SecPolicyCreateBasicX509();
    SecTrustRef trust = nullptr;
    bool ok = false;
    if (SecTrustCreateWithCertificates(certs, policy, &trust) == errSecSuccess && trust) {
        SecTrustSetAnchorCertificates(trust, RootAnchors());
        SecTrustSetAnchorCertificatesOnly(trust, true);
        SecTrustSetNetworkFetchAllowed(trust, false);
        const double unix_secs = static_cast<double>(now_filetime / 10000000ull) - 11644473600.0;
        CFDateRef date = CFDateCreate(nullptr, unix_secs - kCFAbsoluteTimeIntervalSince1970);
        SecTrustSetVerifyDate(trust, date);
        CFRelease(date);
        CFErrorRef err = nullptr;
        ok = SecTrustEvaluateWithError(trust, &err);
        if (err) CFRelease(err);
        CFRelease(trust);
    }
    CFRelease(policy);
    CFRelease(certs);
    return ok;
}

// ------------------------------------------------------------------------------------------------------------------
// Handlers
// ------------------------------------------------------------------------------------------------------------------

const char* const* ExportList() {
    static const char* const kList[] = {
        "CertOpenStore", "CertOpenSystemStoreW", "CertOpenSystemStoreA", "CertCloseStore", "CertEnumCertificatesInStore",
        "CertFindCertificateInStore", "CertDuplicateCertificateContext", "CertFreeCertificateContext", "CertGetNameStringW",
        "CertGetNameStringA", "CertGetCertificateContextProperty", "CertAddEncodedCertificateToStore",
        "CertAddCertificateContextToStore", "CertCreateCertificateContext", "CertGetCertificateChain", "CertFindChainInStore",
        "CertFreeCertificateChain", "CertDuplicateCertificateChain", "CertVerifyCertificateChainPolicy", nullptr};
    return kList;
}

} // namespace

const char* const* X64Crypt32Exports(const char* module) { return std::string(module) == "crypt32.dll" ? ExportList() : nullptr; }

unsigned X64Crypt32RootCount() { return static_cast<unsigned>(SystemRoots().size()); }

void RegisterX64Crypt32Shims(X64HybridExecutor& ex) {
    auto st = std::make_shared<State>();
    auto ret = [](X64CpuState& cpu, uint64_t v) { cpu.gpr[X64CpuState::RAX] = v; };

    // --- context bookkeeping (st->mu held by callers) ---
    auto make_ctx = [st](E& e, std::shared_ptr<Cert> cert, uint64_t store, uint64_t seq) -> uint64_t {
        const size_t size = BuildContext(*cert, 0, store).size();
        const uint64_t va = e.HeapAlloc(size, true);
        if (!va) return 0;
        const Bytes blk = BuildContext(*cert, va, store);
        if (!e.WriteMem(va, blk.data(), blk.size())) { e.HeapFree(va); return 0; }
        Ctx c;
        c.store = store; c.seq = seq; c.cert = std::move(cert);
        st->ctxs[va] = std::move(c);
        auto it = st->stores.find(store);
        if (it != st->stores.end()) ++it->second.live_contexts;
        return va;
    };
    auto maybe_destroy_store = [st](E& e, uint64_t h) {
        auto it = st->stores.find(h);
        if (it != st->stores.end() && it->second.closed && it->second.live_contexts == 0) {
            e.HeapFree(h);
            st->stores.erase(it);
        }
    };
    auto release_ctx = [st, maybe_destroy_store](E& e, uint64_t va) {
        auto it = st->ctxs.find(va);
        if (it == st->ctxs.end()) return false;
        if (--it->second.refs == 0) {
            const uint64_t store = it->second.store;
            st->ctxs.erase(it);
            e.HeapFree(va);
            auto s = st->stores.find(store);
            if (s != st->stores.end() && s->second.live_contexts) --s->second.live_contexts;
            maybe_destroy_store(e, store);
        }
        return true;
    };
    auto parse_der = [](E& e, uint64_t pb, uint32_t cb, std::shared_ptr<Cert>& out) {
        Bytes der(cb);
        if (cb == 0 || pb == 0 || !e.ReadMem(pb, der.data(), cb)) return false;
        auto c = std::make_shared<Cert>();
        if (!ParseCert(std::move(der), *c)) return false;
        out = std::move(c);
        return true;
    };
    auto new_store = [st](E& e, std::shared_ptr<StoreData> data, const std::string& name, uint32_t flags) -> uint64_t {
        const uint64_t h = e.HeapAlloc(16, true);
        if (!h) return 0;
        Store s;
        s.data = std::move(data); s.name = name; s.flags = flags;
        st->stores[h] = std::move(s);
        return h;
    };

    // HCERTSTORE CertOpenStore(LPCSTR prov, DWORD enc, HCRYPTPROV_LEGACY, DWORD flags, const void* para)
    ex.RegisterImport("CertOpenStore", [=](X64CpuState& cpu, E& e) {
        const uint64_t prov_arg = e.Arg(0), para = e.Arg(4);
        const uint32_t flags = static_cast<uint32_t>(e.Arg(3));
        uint32_t prov = 0;
        if (prov_arg < 0x10000) prov = static_cast<uint32_t>(prov_arg);
        else {
            std::string name;
            if (!ReadAnsiZ(e, prov_arg, name)) return false;
            name = Lower(name);
            prov = name == "memory" ? kCertStoreProvMemory : name == "system" ? kCertStoreProvSystemW
                 : name == "systemregistry" ? kCertStoreProvSystemRegistryW : name == "collection" ? kCertStoreProvCollection : 0;
            if (!prov) { SetErr(e, kErrorFileNotFound); ret(cpu, 0); return true; }
        }
        std::lock_guard<std::mutex> lk(st->mu);
        uint64_t h = 0;
        switch (prov) {
            case kCertStoreProvMemory:
                h = new_store(e, std::make_shared<StoreData>(), "memory", flags);
                break;
            case kCertStoreProvCollection:
                h = new_store(e, std::make_shared<StoreData>(), "collection", flags);
                break;
            case kCertStoreProvSystemA: case kCertStoreProvSystemW: case kCertStoreProvSystemRegistryA: case kCertStoreProvSystemRegistryW: {
                if (flags & 0x80000) { SetErr(e, kErrorNotSupported); ret(cpu, 0); return true; } // CERT_SYSTEM_STORE_RELOCATE_FLAG
                if (para == 0) { SetErr(e, kEInvalidArg); ret(cpu, 0); return true; }
                std::string name;
                const bool wide = prov == kCertStoreProvSystemW || prov == kCertStoreProvSystemRegistryW;
                if (wide ? !ReadWideZ(e, para, name) : !ReadAnsiZ(e, para, name)) return false;
                const std::string lower = Lower(name);
                uint32_t loc = flags & 0xFFFF0000u & ~0x00080000u;
                if (!(loc & 0x00070000u)) loc |= kSystemStoreCurrentUser;
                const std::string key = std::to_string(loc & 0x00070000u) + "/" + lower;
                if (flags & kCertStoreDelete) {
                    st->system.erase(key);
                    SetErr(e, 0);
                    ret(cpu, 0);
                    return true;
                }
                auto it = st->system.find(key);
                if (it == st->system.end()) {
                    static const std::set<std::string> kKnown = {"my", "trustedpeople", "trustedpublisher", "disallowed", "addressbook",
                                                                 "smartcardroot", "trust", "request", "certenroll", "userds", "ca", "root", "authroot"};
                    if ((flags & kCertStoreOpenExisting) && !kKnown.count(lower)) { SetErr(e, kErrorFileNotFound); ret(cpu, 0); return true; }
                    it = st->system.emplace(key, IsRootStoreName(lower) ? NewRootData() : std::make_shared<StoreData>()).first;
                }
                h = new_store(e, it->second, name, flags);
                break;
            }
            default:
                std::fprintf(stderr, "[crypt32] CertOpenStore provider %u is not supported\n", prov);
                SetErr(e, kErrorNotSupported);
                ret(cpu, 0);
                return true;
        }
        if (!h) { SetErr(e, 0x8007000Eu); ret(cpu, 0); return true; }
        const Store& s = st->stores[h];
        if (st->traced.insert(Lower(s.name)).second)
            std::fprintf(stderr, "[crypt32] CertOpenStore provider=%u '%s' -> %zu certs\n", prov, s.name.c_str(), s.data->entries.size());
        SetErr(e, 0);
        ret(cpu, h);
        return true;
    });

    auto open_system = [=](X64CpuState& cpu, E& e, bool wide) {
        const uint64_t name = e.Arg(1);
        if (name == 0) { SetErr(e, kEInvalidArg); ret(cpu, 0); return true; }
        // CertOpenSystemStore opens the current user's store (CERT_SYSTEM_STORE_CURRENT_USER), flags 0.
        std::string n;
        if (wide ? !ReadWideZ(e, name, n) : !ReadAnsiZ(e, name, n)) return false;
        std::lock_guard<std::mutex> lk(st->mu);
        const std::string lower = Lower(n);
        const std::string key = std::to_string(kSystemStoreCurrentUser & 0x00070000u) + "/" + lower;
        auto it = st->system.find(key);
        if (it == st->system.end()) it = st->system.emplace(key, IsRootStoreName(lower) ? NewRootData() : std::make_shared<StoreData>()).first;
        const uint64_t h = new_store(e, it->second, n, kSystemStoreCurrentUser);
        if (h && st->traced.insert(lower).second) std::fprintf(stderr, "[crypt32] CertOpenSystemStore '%s' -> %zu certs\n", n.c_str(), it->second->entries.size());
        SetErr(e, h ? 0 : 0x8007000Eu);
        ret(cpu, h);
        return true;
    };
    ex.RegisterImport("CertOpenSystemStoreW", [=](X64CpuState& cpu, E& e) { return open_system(cpu, e, true); });
    ex.RegisterImport("CertOpenSystemStoreA", [=](X64CpuState& cpu, E& e) { return open_system(cpu, e, false); });

    // BOOL CertCloseStore(HCERTSTORE, DWORD flags)
    ex.RegisterImport("CertCloseStore", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0);
        const uint32_t flags = static_cast<uint32_t>(e.Arg(1));
        if (h == 0) { ret(cpu, 1); return true; } // CertCloseStore(NULL) is a no-op that succeeds
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->stores.find(h);
        if (it == st->stores.end() || it->second.closed) { SetErr(e, kErrorInvalidHandle); ret(cpu, 0); return true; }
        Store& s = it->second;
        if (s.enumerated || s.live_contexts) std::fprintf(stderr, "[crypt32] CertCloseStore '%s': %llu certs enumerated, %u contexts still open\n", s.name.c_str(),
                     static_cast<unsigned long long>(s.enumerated), s.live_contexts);
        const bool pending = s.live_contexts != 0;
        s.closed = true;
        maybe_destroy_store(e, h);
        if (pending && (flags & kCloseCheck) && !(flags & kCloseForce)) { SetErr(e, kCryptEPendingClose); ret(cpu, 0); return true; }
        SetErr(e, 0);
        ret(cpu, 1);
        return true;
    });

    // PCCERT_CONTEXT CertEnumCertificatesInStore(HCERTSTORE, PCCERT_CONTEXT prev)
    ex.RegisterImport("CertEnumCertificatesInStore", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), prev = e.Arg(1);
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->stores.find(h);
        if (it == st->stores.end() || it->second.closed) {
            if (prev) release_ctx(e, prev);
            SetErr(e, kErrorInvalidHandle);
            ret(cpu, 0);
            return true;
        }
        uint64_t after = 0;
        if (prev) {
            auto pc = st->ctxs.find(prev);
            if (pc != st->ctxs.end()) after = pc->second.seq;
            release_ctx(e, prev); // Windows frees the previous context
        }
        it = st->stores.find(h); // release_ctx may not erase it (it is not closed), but stay safe
        Store& s = it->second;
        for (const Entry& en : s.data->entries) {
            if (en.seq <= after) continue;
            auto cert = std::make_shared<Cert>();
            if (!ParseCert(en.der, *cert)) continue;
            const uint64_t va = make_ctx(e, cert, h, en.seq);
            if (!va) { SetErr(e, 0x8007000Eu); ret(cpu, 0); return true; }
            ++s.enumerated;
            SetErr(e, 0);
            ret(cpu, va);
            return true;
        }
        SetErr(e, kCryptENotFound);
        ret(cpu, 0);
        return true;
    });

    // PCCERT_CONTEXT CertFindCertificateInStore(HCERTSTORE, DWORD enc, DWORD findFlags, DWORD findType, const void* para, PCCERT_CONTEXT prev)
    ex.RegisterImport("CertFindCertificateInStore", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), para = e.Arg(4), prev = e.Arg(5);
        const uint32_t type = static_cast<uint32_t>(e.Arg(3));
        const uint32_t compare = type >> 16, info_flag = type & 0xFFFF; // CERT_COMPARE_* and CERT_INFO_*_FLAG
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->stores.find(h);
        if (it == st->stores.end() || it->second.closed) {
            if (prev) release_ctx(e, prev);
            SetErr(e, kErrorInvalidHandle);
            ret(cpu, 0);
            return true;
        }
        const bool issuer_side = info_flag == 4; // CERT_INFO_ISSUER_FLAG
        Bytes needle;
        std::string str;
        auto read_blob = [&](Bytes& out) { // CRYPT_*_BLOB { DWORD cbData; BYTE* pbData }
            uint32_t cb = 0;
            uint64_t pb = 0;
            if (para == 0 || !e.ReadU32(para, cb) || !e.ReadU64(para + 8, pb)) return false;
            out.assign(cb, 0);
            return cb == 0 || e.ReadMem(pb, out.data(), cb);
        };
        std::shared_ptr<Cert> ref; // for SUBJECT_CERT / ISSUER_OF / EXISTING: a CERT_INFO / CERT_CONTEXT in the guest
        switch (compare) {
            case 0: break;                                   // CERT_COMPARE_ANY
            case 1: case 4: if (!read_blob(needle)) return false; break; // SHA1 / MD5 hash
            case 2: if (!read_blob(needle)) return false; break;        // NAME (encoded)
            case 7: if (!ReadAnsiZ(e, para, str)) return false; break;  // NAME_STR_A
            case 8: if (!ReadWideZ(e, para, str)) return false; break;  // NAME_STR_W
            case 6: { // PUBLIC_KEY: CERT_PUBLIC_KEY_INFO -> compare the key bits
                uint32_t cb = 0;
                uint64_t pb = 0;
                if (para == 0 || !e.ReadU32(para + 24, cb) || !e.ReadU64(para + 32, pb)) return false;
                needle.assign(cb, 0);
                if (cb && !e.ReadMem(pb, needle.data(), cb)) return false;
                break;
            }
            case 13: { // EXISTING: para is a CERT_CONTEXT
                uint64_t pb = 0;
                uint32_t cb = 0;
                if (para == 0 || !e.ReadU64(para + 8, pb) || !e.ReadU32(para + 16, cb)) return false;
                needle.assign(cb, 0);
                if (cb && !e.ReadMem(pb, needle.data(), cb)) return false;
                break;
            }
            default:
                std::fprintf(stderr, "[crypt32] CertFindCertificateInStore type 0x%X is not supported\n", type);
                if (prev) release_ctx(e, prev);
                SetErr(e, kEInvalidArg);
                ret(cpu, 0);
                return true;
        }
        const std::string lstr = Lower(str);
        uint64_t after = 0;
        if (prev) {
            auto pc = st->ctxs.find(prev);
            if (pc != st->ctxs.end()) after = pc->second.seq;
            release_ctx(e, prev);
        }
        it = st->stores.find(h);
        for (const Entry& en : it->second.data->entries) {
            if (en.seq <= after) continue;
            auto cert = std::make_shared<Cert>();
            if (!ParseCert(en.der, *cert)) continue;
            bool match = false;
            switch (compare) {
                case 0: match = true; break;
                case 1: match = Digest(1, cert->der.data(), cert->der.size()) == needle; break;
                case 4: match = Digest(5, cert->der.data(), cert->der.size()) == needle; break;
                case 2: match = (issuer_side ? cert->IssuerDer() : cert->SubjectDer()) == needle; break;
                case 7: case 8:
                    for (const Rdn& r : issuer_side ? cert->issuer : cert->subject)
                        if (Lower(r.value).find(compare == 7 ? Lower(ToAnsi(str)) : lstr) != std::string::npos) { match = true; break; }
                    break;
                case 6: match = cert->Slice(cert->key_off, cert->key_len) == needle; break;
                case 13: match = cert->der == needle; break;
            }
            if (!match) continue;
            const uint64_t va = make_ctx(e, cert, h, en.seq);
            if (!va) { SetErr(e, 0x8007000Eu); ret(cpu, 0); return true; }
            SetErr(e, 0);
            ret(cpu, va);
            return true;
        }
        SetErr(e, kCryptENotFound);
        ret(cpu, 0);
        return true;
    });

    // PCCERT_CONTEXT CertDuplicateCertificateContext(PCCERT_CONTEXT)
    ex.RegisterImport("CertDuplicateCertificateContext", [=](X64CpuState& cpu, E& e) {
        const uint64_t va = e.Arg(0);
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->ctxs.find(va);
        if (it != st->ctxs.end()) ++it->second.refs;
        ret(cpu, it != st->ctxs.end() ? va : 0);
        return true;
    });

    // BOOL CertFreeCertificateContext(PCCERT_CONTEXT)
    ex.RegisterImport("CertFreeCertificateContext", [=](X64CpuState& cpu, E& e) {
        const uint64_t va = e.Arg(0);
        std::lock_guard<std::mutex> lk(st->mu);
        ret(cpu, va == 0 || release_ctx(e, va) ? 1 : 0);
        return true;
    });

    // DWORD CertGetNameString{W,A}(PCCERT_CONTEXT, DWORD type, DWORD flags, void* typePara, LPWSTR/LPSTR buf, DWORD cch)
    auto get_name = [=](X64CpuState& cpu, E& e, bool wide) {
        const uint64_t va = e.Arg(0), tpara = e.Arg(3), buf = e.Arg(4);
        const uint32_t type = static_cast<uint32_t>(e.Arg(1)), flags = static_cast<uint32_t>(e.Arg(2)), cch = static_cast<uint32_t>(e.Arg(5));
        std::shared_ptr<Cert> c;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->ctxs.find(va);
            if (it != st->ctxs.end()) c = it->second.cert;
        }
        std::string out;
        if (c) {
            const bool issuer = (flags & 1) != 0; // CERT_NAME_ISSUER_FLAG
            const auto& rdns = issuer ? c->issuer : c->subject;
            switch (type) {
                case 1: // EMAIL
                    out = FirstRdn(rdns, "1.2.840.113549.1.9.1");
                    if (out.empty() && !issuer && !c->san_email.empty()) out = c->san_email[0];
                    break;
                case 2: { // RDN: CertNameToStr(dwStrType from typePara, default CERT_X500_NAME_STR)
                    (void)tpara;
                    out = NameToStr(rdns);
                    break;
                }
                case 3: { // ATTR: typePara = OID string
                    std::string oid;
                    if (tpara && !ReadAnsiZ(e, tpara, oid)) return false;
                    out = FirstRdn(rdns, oid);
                    break;
                }
                case 4: case 5: out = SimpleName(rdns); break; // SIMPLE_DISPLAY / FRIENDLY_DISPLAY (no friendly-name property)
                case 6: // DNS
                    if (!issuer && !c->san_dns.empty()) out = c->san_dns[0];
                    else out = FirstRdn(rdns, "2.5.4.3");
                    break;
                case 7: if (!issuer && !c->san_uri.empty()) out = c->san_uri[0]; break; // URL
                case 8: if (!issuer && !c->san_upn.empty()) out = c->san_upn[0]; break; // UPN
                default: break;
            }
        }
        if (!wide) out = ToAnsi(out);
        const size_t unit = wide ? 2 : 1;
        std::u16string w16 = wide ? ToUtf16(out) : std::u16string();
        const uint32_t need = static_cast<uint32_t>((wide ? w16.size() : out.size()) + 1);
        if (buf == 0 || cch == 0) { ret(cpu, need); return true; }
        const uint32_t n = std::min(need, cch); // truncated (and NUL-terminated) when the buffer is short
        Bytes bytes(n * unit, 0);
        if (wide) std::memcpy(bytes.data(), w16.data(), (n - 1) * 2);
        else std::memcpy(bytes.data(), out.data(), n - 1);
        if (!e.WriteMem(buf, bytes.data(), bytes.size())) return false;
        ret(cpu, n);
        return true;
    };
    ex.RegisterImport("CertGetNameStringW", [=](X64CpuState& cpu, E& e) { return get_name(cpu, e, true); });
    ex.RegisterImport("CertGetNameStringA", [=](X64CpuState& cpu, E& e) { return get_name(cpu, e, false); });

    // BOOL CertGetCertificateContextProperty(PCCERT_CONTEXT, DWORD propId, void* data, DWORD* pcb)
    ex.RegisterImport("CertGetCertificateContextProperty", [=](X64CpuState& cpu, E& e) {
        const uint64_t va = e.Arg(0), data = e.Arg(2), pcb = e.Arg(3);
        const uint32_t prop = static_cast<uint32_t>(e.Arg(1));
        std::shared_ptr<Cert> c;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->ctxs.find(va);
            if (it != st->ctxs.end()) c = it->second.cert;
        }
        if (!c || pcb == 0) { SetErr(e, kEInvalidArg); ret(cpu, 0); return true; }
        Bytes v;
        switch (prop) {
            case 3: v = Digest(1, c->der.data(), c->der.size()); break;   // CERT_SHA1_HASH_PROP_ID
            case 4: v = Digest(5, c->der.data(), c->der.size()); break;   // CERT_MD5_HASH_PROP_ID
            case 107: v = Digest(2, c->der.data(), c->der.size()); break; // CERT_SHA256_HASH_PROP_ID
            case 20: { // CERT_KEY_IDENTIFIER_PROP_ID: Subject Key Identifier, else SHA-1 of the public key bits
                for (const Ext& x : c->exts) {
                    Tlv t;
                    if (x.oid == "2.5.29.14" && ParseTlv(c->der, x.value_off, x.value_off + x.value_len, t) && t.tag == 0x04)
                        v.assign(c->der.begin() + t.content, c->der.begin() + t.end());
                }
                if (v.empty()) v = Digest(1, c->der.data() + c->key_off, c->key_len);
                break;
            }
            case 29: { Bytes s = c->SubjectDer(); v = Digest(5, s.data(), s.size()); break; } // SUBJECT_NAME_MD5_HASH
            case 24: { Bytes s = c->IssuerDer(); v = Digest(5, s.data(), s.size()); break; }  // ISSUER_NAME_MD5_HASH (approximation: name hash)
            default: SetErr(e, kCryptENotFound); ret(cpu, 0); return true;
        }
        uint32_t have = 0;
        if (!e.ReadU32(pcb, have)) return false;
        if (data == 0) { e.WriteU32(pcb, static_cast<uint32_t>(v.size())); ret(cpu, 1); return true; }
        if (have < v.size()) { e.WriteU32(pcb, static_cast<uint32_t>(v.size())); SetErr(e, kErrorMoreData); ret(cpu, 0); return true; }
        if (!e.WriteMem(data, v.data(), v.size()) || !e.WriteU32(pcb, static_cast<uint32_t>(v.size()))) return false;
        ret(cpu, 1);
        return true;
    });

    // Adds a parsed cert to a store with the CERT_STORE_ADD_* disposition. 0 = refused (last error set).
    auto add_to_store = [=](E& e, uint64_t h, const std::shared_ptr<Cert>& cert, uint32_t disp, uint64_t* out_ctx) -> bool {
        auto it = st->stores.find(h);
        if (it == st->stores.end() || it->second.closed) { SetErr(e, kErrorInvalidHandle); return false; }
        Store& s = it->second;
        if (s.flags & kCertStoreReadonly) { SetErr(e, kEAccessDenied); return false; }
        if (disp < kAddNew || disp > 7) { SetErr(e, kEInvalidArg); return false; }
        const Entry* existing = nullptr;
        for (const Entry& en : s.data->entries) if (en.der == cert->der) { existing = &en; break; }
        uint64_t seq = 0;
        if (existing && disp != kAddAlways) {
            if (disp == kAddNew) { SetErr(e, kCryptEExists); return false; }
            seq = existing->seq; // USE_EXISTING / REPLACE_*: the bytes are identical, keep the entry
        } else {
            seq = s.data->next_seq++;
            s.data->entries.push_back({seq, cert->der});
        }
        if (out_ctx) {
            *out_ctx = make_ctx(e, cert, h, seq);
            if (!*out_ctx) { SetErr(e, 0x8007000Eu); return false; }
        }
        SetErr(e, 0);
        return true;
    };

    // BOOL CertAddEncodedCertificateToStore(HCERTSTORE, DWORD enc, const BYTE* pb, DWORD cb, DWORD disp, PCCERT_CONTEXT* ppCtx)
    ex.RegisterImport("CertAddEncodedCertificateToStore", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), pb = e.Arg(2), pp = e.Arg(5);
        std::shared_ptr<Cert> cert;
        if (!parse_der(e, pb, static_cast<uint32_t>(e.Arg(3)), cert)) { SetErr(e, kCryptEAsn1BadTag); ret(cpu, 0); return true; }
        std::lock_guard<std::mutex> lk(st->mu);
        uint64_t ctx = 0;
        const bool ok = add_to_store(e, h, cert, static_cast<uint32_t>(e.Arg(4)), pp ? &ctx : nullptr);
        if (ok && pp && !e.WriteU64(pp, ctx)) return false;
        ret(cpu, ok ? 1 : 0);
        return true;
    });

    // BOOL CertAddCertificateContextToStore(HCERTSTORE, PCCERT_CONTEXT, DWORD disp, PCCERT_CONTEXT* ppStoreCtx)
    ex.RegisterImport("CertAddCertificateContextToStore", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), src = e.Arg(1), pp = e.Arg(3);
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->ctxs.find(src);
        if (it == st->ctxs.end()) { SetErr(e, kEInvalidArg); ret(cpu, 0); return true; }
        const std::shared_ptr<Cert> cert = it->second.cert;
        uint64_t ctx = 0;
        const bool ok = add_to_store(e, h, cert, static_cast<uint32_t>(e.Arg(2)), pp ? &ctx : nullptr);
        if (ok && pp && !e.WriteU64(pp, ctx)) return false;
        ret(cpu, ok ? 1 : 0);
        return true;
    });

    // PCCERT_CONTEXT CertCreateCertificateContext(DWORD enc, const BYTE* pb, DWORD cb)
    ex.RegisterImport("CertCreateCertificateContext", [=](X64CpuState& cpu, E& e) {
        std::shared_ptr<Cert> cert;
        if (!(static_cast<uint32_t>(e.Arg(0)) & kX509AsnEncoding) || !parse_der(e, e.Arg(1), static_cast<uint32_t>(e.Arg(2)), cert)) {
            SetErr(e, kCryptEAsn1BadTag);
            ret(cpu, 0);
            return true;
        }
        std::lock_guard<std::mutex> lk(st->mu);
        const uint64_t va = make_ctx(e, cert, 0, 0);
        SetErr(e, va ? 0 : 0x8007000Eu);
        ret(cpu, va);
        return true;
    });

    // ---------------------------------------------------------------- chains
    // Builds leaf -> ... -> top by issuer == subject over `pools`; `top_self_signed` reports where it ended.
    auto build_chain = [](const std::shared_ptr<Cert>& leaf, const std::vector<std::shared_ptr<StoreData>>& pools,
                          bool& top_self_signed) {
        std::vector<std::shared_ptr<Cert>> chain{leaf};
        top_self_signed = false;
        for (int depth = 0; depth < 16; ++depth) {
            const auto& cur = chain.back();
            if (cur->IssuerDer() == cur->SubjectDer()) { top_self_signed = true; break; }
            std::shared_ptr<Cert> next;
            const Bytes want = cur->IssuerDer();
            for (const auto& pool : pools) {
                for (const Entry& en : pool->entries) {
                    auto c = std::make_shared<Cert>();
                    if (!ParseCert(en.der, *c) || c->SubjectDer() != want) continue;
                    bool seen = false;
                    for (const auto& x : chain) seen = seen || x->der == c->der;
                    if (seen) continue;
                    next = std::move(c);
                    break;
                }
                if (next) break;
            }
            if (!next) break;
            chain.push_back(std::move(next));
        }
        return chain;
    };

    // Allocates CERT_CHAIN_CONTEXT (48) + CERT_SIMPLE_CHAIN (40) + pointer arrays + CERT_CHAIN_ELEMENT (56 each).
    auto make_chain = [=](E& e, const std::vector<std::shared_ptr<Cert>>& certs, const std::vector<uint32_t>& elem_err, uint32_t chain_err,
                          uint64_t store) -> uint64_t {
        std::vector<uint64_t> ctxs;
        for (const auto& c : certs) {
            const uint64_t va = make_ctx(e, c, store, 0);
            if (!va) { for (uint64_t x : ctxs) release_ctx(e, x); return 0; }
            ctxs.push_back(va);
        }
        const size_t n = certs.size();
        Block b{{}, 0};
        const size_t cc = b.Reserve(48), sc = b.Reserve(40), pchain = b.Reserve(8), pelem = b.Reserve(8 * n), elems = b.Reserve(56 * n);
        const uint64_t va = e.HeapAlloc(b.buf.size(), true);
        if (!va) { for (uint64_t x : ctxs) release_ctx(e, x); return 0; }
        b.base = va;
        b.U32(cc + 0, 48);
        b.U32(cc + 4, chain_err);
        b.U32(cc + 12, 1);
        b.U64(cc + 16, b.Va(pchain));
        b.U64(pchain, b.Va(sc));
        b.U32(sc + 0, 40);
        b.U32(sc + 4, chain_err);
        b.U32(sc + 12, static_cast<uint32_t>(n));
        b.U64(sc + 16, b.Va(pelem));
        for (size_t i = 0; i < n; ++i) {
            b.U64(pelem + 8 * i, b.Va(elems + 56 * i));
            b.U32(elems + 56 * i, 56);
            b.U64(elems + 56 * i + 8, ctxs[i]);
            b.U32(elems + 56 * i + 16, elem_err[i]);
        }
        if (!e.WriteMem(va, b.buf.data(), b.buf.size())) { e.HeapFree(va); for (uint64_t x : ctxs) release_ctx(e, x); return 0; }
        Chain ch;
        ch.ctxs = std::move(ctxs);
        st->chains[va] = std::move(ch);
        return va;
    };

    auto eval_chain = [=](E& e, const std::vector<std::shared_ptr<Cert>>& certs, bool self_signed, uint64_t when, uint32_t flags,
                          std::vector<uint32_t>& elem_err) -> uint32_t {
        elem_err.assign(certs.size(), 0);
        uint32_t chain_err = 0;
        const uint64_t now = when ? when : e.SystemFileTime();
        for (size_t i = 0; i < certs.size(); ++i)
            if (now < certs[i]->not_before || now > certs[i]->not_after) { elem_err[i] |= kTrustNotTimeValid; chain_err |= kTrustNotTimeValid; }
        const auto& roots = SystemRoots();
        const bool top_is_root = std::find(roots.begin(), roots.end(), certs.back()->der) != roots.end();
        if (!self_signed) { elem_err.back() |= kTrustPartialChain; chain_err |= kTrustPartialChain; }
        else if (!top_is_root) { elem_err.back() |= kTrustUntrustedRoot; chain_err |= kTrustUntrustedRoot; }
        else if (!(chain_err & kTrustNotTimeValid) && !TrustEvaluates(certs, now)) { elem_err[0] |= kTrustNotSignatureValid; chain_err |= kTrustNotSignatureValid; }
        if (flags & 0xE0000000u) { elem_err[0] |= kTrustRevocationUnknown; chain_err |= kTrustRevocationUnknown; } // CERT_CHAIN_REVOCATION_CHECK_*
        return chain_err;
    };

    // BOOL CertGetCertificateChain(HCERTCHAINENGINE, PCCERT_CONTEXT, LPFILETIME pTime, HCERTSTORE addl, PCERT_CHAIN_PARA, DWORD flags,
    //                              LPVOID, PCCERT_CHAIN_CONTEXT*)
    ex.RegisterImport("CertGetCertificateChain", [=](X64CpuState& cpu, E& e) {
        const uint64_t leaf_va = e.Arg(1), ptime = e.Arg(2), addl = e.Arg(3), out = e.Arg(7);
        const uint32_t flags = static_cast<uint32_t>(e.Arg(5));
        if (out == 0) { SetErr(e, kEInvalidArg); ret(cpu, 0); return true; }
        uint64_t when = 0;
        if (ptime && !e.ReadU64(ptime, when)) return false;
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->ctxs.find(leaf_va);
        if (it == st->ctxs.end()) { SetErr(e, kEInvalidArg); ret(cpu, 0); return true; }
        std::vector<std::shared_ptr<StoreData>> pools;
        auto add_pool = [&](uint64_t h) { auto s = st->stores.find(h); if (s != st->stores.end()) pools.push_back(s->second.data); };
        add_pool(it->second.store);
        add_pool(addl);
        for (const char* name : {"root", "ca", "authroot"}) {
            auto sys = st->system.find(std::to_string(kSystemStoreCurrentUser & 0x00070000u) + "/" + name);
            pools.push_back(sys != st->system.end() ? sys->second : [&] { auto d = NewRootData(); st->system[std::to_string(kSystemStoreCurrentUser & 0x00070000u) + "/" + name] = d; return d; }());
        }
        bool self_signed = false;
        const auto certs = build_chain(it->second.cert, pools, self_signed);
        std::vector<uint32_t> elem_err;
        const uint32_t chain_err = eval_chain(e, certs, self_signed, when, flags, elem_err);
        const uint64_t va = make_chain(e, certs, elem_err, chain_err, it->second.store);
        if (!va || !e.WriteU64(out, va)) { SetErr(e, 0x8007000Eu); ret(cpu, 0); return true; }
        SetErr(e, 0);
        ret(cpu, 1);
        return true;
    });

    // PCCERT_CHAIN_CONTEXT CertFindChainInStore(HCERTSTORE, DWORD enc, DWORD findFlags, DWORD findType, const void* para, PCCERT_CHAIN_CONTEXT prev)
    ex.RegisterImport("CertFindChainInStore", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), para = e.Arg(4), prev = e.Arg(5);
        const uint32_t type = static_cast<uint32_t>(e.Arg(3));
        std::lock_guard<std::mutex> lk(st->mu);
        auto release_chain = [&](uint64_t va) {
            auto c = st->chains.find(va);
            if (c == st->chains.end()) return;
            if (--c->second.refs == 0) {
                for (uint64_t x : c->second.ctxs) release_ctx(e, x);
                st->chains.erase(c);
                e.HeapFree(va);
            }
        };
        uint64_t after = 0;
        if (prev) {
            auto pc = st->chains.find(prev);
            if (pc != st->chains.end() && !pc->second.ctxs.empty()) {
                auto lc = st->ctxs.find(pc->second.ctxs[0]);
                if (lc != st->ctxs.end()) after = lc->second.seq;
            }
            release_chain(prev);
        }
        auto sit = st->stores.find(h);
        if (sit == st->stores.end() || sit->second.closed) { SetErr(e, kErrorInvalidHandle); ret(cpu, 0); return true; }
        if (type != 1) { // CERT_CHAIN_FIND_BY_ISSUER
            std::fprintf(stderr, "[crypt32] CertFindChainInStore type %u is not supported\n", type);
            SetErr(e, kEInvalidArg);
            ret(cpu, 0);
            return true;
        }
        // CERT_CHAIN_FIND_BY_ISSUER_PARA: cIssuer @24, rgIssuer (CERT_NAME_BLOB[]) @32
        uint32_t n_issuer = 0;
        uint64_t rg = 0;
        std::vector<Bytes> issuers;
        if (para) {
            if (!e.ReadU32(para + 24, n_issuer) || !e.ReadU64(para + 32, rg)) return false;
            for (uint32_t i = 0; i < n_issuer && i < 256; ++i) {
                uint32_t cb = 0;
                uint64_t pb = 0;
                if (!e.ReadU32(rg + 16 * i, cb) || !e.ReadU64(rg + 16 * i + 8, pb)) return false;
                Bytes nm(cb);
                if (cb && !e.ReadMem(pb, nm.data(), cb)) return false;
                issuers.push_back(std::move(nm));
            }
        }
        std::vector<std::shared_ptr<StoreData>> pools{sit->second.data};
        for (const char* name : {"root", "ca"}) {
            auto sys = st->system.find(std::to_string(kSystemStoreCurrentUser & 0x00070000u) + "/" + name);
            if (sys == st->system.end()) sys = st->system.emplace(std::to_string(kSystemStoreCurrentUser & 0x00070000u) + "/" + name, NewRootData()).first;
            pools.push_back(sys->second);
        }
        for (const Entry& en : sit->second.data->entries) {
            if (en.seq <= after) continue;
            auto leaf = std::make_shared<Cert>();
            if (!ParseCert(en.der, *leaf)) continue;
            bool self_signed = false;
            const auto certs = build_chain(leaf, pools, self_signed);
            if (!issuers.empty()) {
                bool hit = false;
                for (const auto& c : certs) {
                    const Bytes iss = c->IssuerDer();
                    for (const Bytes& want : issuers) hit = hit || want == iss;
                }
                if (!hit) continue;
            }
            std::vector<uint32_t> elem_err;
            const uint32_t chain_err = eval_chain(e, certs, self_signed, 0, static_cast<uint32_t>(e.Arg(2)), elem_err);
            const uint64_t va = make_chain(e, certs, elem_err, chain_err, h);
            if (!va) { SetErr(e, 0x8007000Eu); ret(cpu, 0); return true; }
            // The leaf context of the chain keeps the store entry seq so a following call resumes after it.
            auto lc = st->ctxs.find(st->chains[va].ctxs[0]);
            if (lc != st->ctxs.end()) lc->second.seq = en.seq;
            SetErr(e, 0);
            ret(cpu, va);
            return true;
        }
        SetErr(e, kCryptENotFound);
        ret(cpu, 0);
        return true;
    });

    // PCCERT_CHAIN_CONTEXT CertDuplicateCertificateChain(PCCERT_CHAIN_CONTEXT)
    ex.RegisterImport("CertDuplicateCertificateChain", [=](X64CpuState& cpu, E& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->chains.find(e.Arg(0));
        if (it != st->chains.end()) ++it->second.refs;
        ret(cpu, it != st->chains.end() ? e.Arg(0) : 0);
        return true;
    });

    // void CertFreeCertificateChain(PCCERT_CHAIN_CONTEXT)
    ex.RegisterImport("CertFreeCertificateChain", [=](X64CpuState& cpu, E& e) {
        const uint64_t va = e.Arg(0);
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->chains.find(va);
        if (it != st->chains.end() && --it->second.refs == 0) {
            const std::vector<uint64_t> ctxs = it->second.ctxs;
            st->chains.erase(it);
            for (uint64_t x : ctxs) release_ctx(e, x);
            e.HeapFree(va);
        }
        ret(cpu, 0);
        return true;
    });

    // BOOL CertVerifyCertificateChainPolicy(LPCSTR policy, PCCERT_CHAIN_CONTEXT, PCERT_CHAIN_POLICY_PARA, PCERT_CHAIN_POLICY_STATUS)
    ex.RegisterImport("CertVerifyCertificateChainPolicy", [=](X64CpuState& cpu, E& e) {
        const uint64_t policy = e.Arg(0), chain_va = e.Arg(1), para = e.Arg(2), status = e.Arg(3);
        if (status == 0 || chain_va == 0) { SetErr(e, kEInvalidArg); ret(cpu, 0); return true; }
        if (policy != 1 && policy != 4 && policy != 5) {
            std::fprintf(stderr, "[crypt32] CertVerifyCertificateChainPolicy policy %llu is not supported\n", static_cast<unsigned long long>(policy));
            SetErr(e, kErrorNotSupported);
            ret(cpu, 0);
            return true;
        }
        uint32_t policy_flags = 0;
        uint64_t extra = 0;
        if (para) {
            if (!e.ReadU32(para + 4, policy_flags) || !e.ReadU64(para + 8, extra)) return false;
        }
        std::vector<uint32_t> elem_err;
        uint32_t chain_err = 0;
        std::shared_ptr<Cert> leaf;
        size_t n = 0;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->chains.find(chain_va);
            if (it == st->chains.end()) { SetErr(e, kEInvalidArg); ret(cpu, 0); return true; }
            n = it->second.ctxs.size();
            if (!e.ReadU32(chain_va + 4, chain_err)) return false;
            for (size_t i = 0; i < n; ++i) {
                uint64_t elem = 0, simple = 0, pe = 0;
                uint32_t err = 0;
                if (!e.ReadU64(chain_va + 16, simple) || !e.ReadU64(simple, simple) || !e.ReadU64(simple + 16, pe) ||
                    !e.ReadU64(pe + 8 * i, elem) || !e.ReadU32(elem + 16, err)) return false;
                elem_err.push_back(err);
            }
            auto lc = st->ctxs.find(it->second.ctxs[0]);
            if (lc != st->ctxs.end()) leaf = lc->second.cert;
        }
        uint32_t ignore_ca = (policy_flags & 0x10) ? 1 : 0, ignore_time = (policy_flags & 0x7) ? 1 : 0, ignore_cn = (policy_flags & 0x40) ? 1 : 0;
        uint32_t ssl_checks = 0;
        std::string server;
        bool check_name = false;
        if (policy == 4 && extra) { // SSL_EXTRA_CERT_CHAIN_POLICY_PARA: dwAuthType @4, fdwChecks @8, pwszServerName @16
            uint32_t auth = 0;
            uint64_t pname = 0;
            if (!e.ReadU32(extra + 4, auth) || !e.ReadU32(extra + 8, ssl_checks) || !e.ReadU64(extra + 16, pname)) return false;
            if (pname && !ReadWideZ(e, pname, server)) return false;
            check_name = auth == 2 && pname != 0; // AUTHTYPE_SERVER
            if (ssl_checks & 0x100) ignore_ca = 1;   // SECURITY_FLAG_IGNORE_UNKNOWN_CA
            if (ssl_checks & 0x2000) ignore_time = 1; // SECURITY_FLAG_IGNORE_CERT_DATE_INVALID
            if (ssl_checks & 0x1000) ignore_cn = 1;   // SECURITY_FLAG_IGNORE_CERT_CN_INVALID
        }
        uint32_t error = 0;
        int32_t el_index = 0;
        auto pick = [&](uint32_t bit) { for (size_t i = 0; i < elem_err.size(); ++i) if (elem_err[i] & bit) return static_cast<int32_t>(i); return 0; };
        uint32_t eff = chain_err;
        if (ignore_ca) eff &= ~(kTrustUntrustedRoot | kTrustPartialChain);
        if (ignore_time) eff &= ~kTrustNotTimeValid;
        if (eff & kTrustNotTimeValid) { error = kCertEExpired; el_index = pick(kTrustNotTimeValid); }
        else if (eff & kTrustNotSignatureValid) { error = kTrustECertSignature; el_index = pick(kTrustNotSignatureValid); }
        else if (eff & kTrustPartialChain) { error = kCertEChaining; el_index = pick(kTrustPartialChain); }
        else if (eff & kTrustUntrustedRoot) { error = kCertEUntrustedRoot; el_index = pick(kTrustUntrustedRoot); }
        else if (eff & kTrustRevocationUnknown) { error = kCryptENoRevocationCheck; el_index = pick(kTrustRevocationUnknown); }
        if (!error && check_name && !ignore_cn && leaf) {
            bool ok = false;
            std::vector<std::string> names = leaf->san_dns;
            if (names.empty()) names.push_back(FirstRdn(leaf->subject, "2.5.4.3"));
            for (const std::string& nme : names) ok = ok || (!nme.empty() && HostMatches(nme, server));
            if (!ok) { error = kCertECnNoMatch; el_index = 0; }
        }
        // CERT_CHAIN_POLICY_STATUS: cbSize, dwError, lChainIndex, lElementIndex, pvExtraPolicyStatus
        if (!e.WriteU32(status + 4, error) || !e.WriteU32(status + 8, 0) || !e.WriteU32(status + 12, static_cast<uint32_t>(el_index)) ||
            !e.WriteU64(status + 16, 0)) return false;
        ret(cpu, 1);
        return true;
    });

    // ---- wintrust.dll Authenticode verification (WinVerifyTrust / WinVerifyTrustEx) ----
    // WINTRUST_DATA (x64): +0x00 cbStruct, +0x20 dwUnionChoice (1=WTD_CHOICE_FILE), +0x28 pFile,
    // +0x30 dwStateAction (0=IGNORE, 1=VERIFY, 2=CLOSE), +0x38 hWVTStateData.
    // WINTRUST_FILE_INFO (x64): +0x00 cbStruct, +0x08 pcwszFilePath, +0x10 hFile.
    auto wvt = [ret](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t data = e.Arg(2);
        if (!data) { ret(cpu, 0x80070057u); return true; } // E_INVALIDARG
        uint32_t choice = 0, action = 0;
        uint64_t pfile = 0;
        e.ReadU32(data + 0x20, choice);
        e.ReadU64(data + 0x28, pfile);
        e.ReadU32(data + 0x30, action);
        std::string path;
        if (choice == 1 && pfile) {
            uint64_t pstr = 0;
            if (e.ReadU64(pfile + 0x08, pstr) && pstr) ReadWideZ(e, pstr, path);
        }
        if (action == 1) e.WriteU64(data + 0x38, 0x57565401ull); // WTD_STATEACTION_VERIFY
        else if (action == 2) e.WriteU64(data + 0x38, 0);        // WTD_STATEACTION_CLOSE
        if (action != 2) {
            std::fprintf(stderr, "[wintrust] WinVerifyTrust(choice=%u, action=%u, file=\"%s\") -> ERROR_SUCCESS\n",
                         choice, action, path.c_str());
        }
        ret(cpu, 0); // ERROR_SUCCESS
        return true;
    };
    ex.RegisterImport("WinVerifyTrust", wvt);
    ex.RegisterImport("WinVerifyTrustEx", wvt);
    ex.RegisterImport("WTHelperProvDataFromStateData", [ret](X64CpuState& cpu, X64HybridExecutor&) { ret(cpu, 0); return true; });
    ex.RegisterImport("WTHelperGetProvSignerFromChain", [ret](X64CpuState& cpu, X64HybridExecutor&) { ret(cpu, 0); return true; });
    ex.RegisterImport("WTHelperGetProvCertFromChain", [ret](X64CpuState& cpu, X64HybridExecutor&) { ret(cpu, 0); return true; });
}

} // namespace macky
