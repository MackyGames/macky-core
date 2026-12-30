// wininet.dll shims for PE32+ guests over BSD sockets + HTTP/1.1, HTTPS via Security.framework SecureTransport
// (see the header for the covered imports and the documented Mac deviations). Semantics follow the WinINet
// documentation and Wine's dlls/wininet, studied as the reference (session / connect / request handles,
// HttpSendRequest receiving the response headers before returning, HttpQueryInfo with CUSTOM in the buffer,
// URL_COMPONENTS in bytes / WCHARs, INTERNET_SCHEME values from wininet.h).

#include "macky/x64_recomp/x64_shims_wininet.hpp"

#include "macky/x64_recomp/x64_http_trace.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#pragma clang diagnostic ignored "-Wdeprecated-declarations" // SecureTransport is deprecated but still the linked TLS path

namespace macky {

namespace {

using namespace wininet;
using E = X64HybridExecutor;
using R = X64CpuState;

constexpr uint64_t kTebLastError = 0x68;
constexpr size_t kMaxIo = 64u << 10;

void Ret(R& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }
void SetErr(E& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }
bool Ok(R& cpu, E& e) { SetErr(e, 0); Ret(cpu, 1); return true; }
bool Fail(R& cpu, E& e, uint32_t code) { SetErr(e, code); Ret(cpu, 0); return true; }
bool RetHandle(R& cpu, E& e, uint64_t h) { SetErr(e, 0); Ret(cpu, h); return true; }
bool FailHandle(R& cpu, E& e, uint32_t code) { SetErr(e, code); Ret(cpu, 0); return true; }

// ------------------------------------------------------------------------------------------------------------------
// Text: guest UTF-16 / ANSI <-> host UTF-8
// ------------------------------------------------------------------------------------------------------------------

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) { out.push_back(static_cast<char>(0xE0 | (cp >> 12))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else { out.push_back(static_cast<char>(0xF0 | (cp >> 18))); out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
}

std::u16string Utf8ToWide(const std::string& s) {
    std::u16string out;
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp = c; size_t n = 1;
        if (c >= 0xF0) { cp = c & 7; n = 4; }
        else if (c >= 0xE0) { cp = c & 15; n = 3; }
        else if (c >= 0xC0) { cp = c & 31; n = 2; }
        if (n > 1 && i + n <= s.size()) {
            for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<uint8_t>(s[i + k]) & 0x3F);
            i += n;
        } else { ++i; }
        if (cp >= 0x10000) { cp -= 0x10000; out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10))); out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF))); }
        else out.push_back(static_cast<char16_t>(cp));
    }
    return out;
}

std::string WideToUtf8(const std::u16string& w) {
    std::string out;
    for (size_t i = 0; i < w.size(); ++i) {
        uint32_t cp = w[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < w.size()) { cp = 0x10000 + ((cp - 0xD800) << 10) + (w[++i] - 0xDC00); }
        AppendUtf8(out, cp);
    }
    return out;
}

// Reads a null-terminated string of code units `C` (char for ANSI bytes, char16_t for UTF-16).
template <typename C>
std::basic_string<C> ReadZ(E& e, uint64_t va, size_t max_chars = 8192) {
    std::basic_string<C> s;
    if (!va) return s;
    for (size_t i = 0; i < max_chars; ++i) {
        C c = 0;
        if (!e.ReadMem(va + sizeof(C) * i, &c, sizeof(C))) break;
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

// Reads exactly `chars` code units (no null needed).
template <typename C>
std::basic_string<C> ReadN(E& e, uint64_t va, size_t chars) {
    std::basic_string<C> s(chars, C(0));
    if (chars && va) e.ReadMem(va, &s[0], chars * sizeof(C));
    return s;
}

bool WriteWide(E& e, uint64_t va, const std::u16string& w) {
    if (!va) return false;
    if (!w.empty() && !e.WriteMem(va, w.data(), w.size() * 2)) return false;
    const uint16_t z = 0;
    return e.WriteMem(va + w.size() * 2, &z, 2);
}

bool WriteAnsi(E& e, uint64_t va, const std::string& s) {
    if (!va) return false;
    if (!s.empty() && !e.WriteMem(va, s.data(), s.size())) return false;
    const char z = 0;
    return e.WriteMem(va + s.size(), &z, 1);
}

// Wide/ANSI guest text as host UTF-8.
std::string ReadWideZ(E& e, uint64_t va, size_t max_chars = 8192) { return WideToUtf8(ReadZ<char16_t>(e, va, max_chars)); }
std::string ReadWideN(E& e, uint64_t va, size_t chars) { return WideToUtf8(ReadN<char16_t>(e, va, chars)); }
std::string ReadAnsiZ(E& e, uint64_t va, size_t max_chars = 8192) { return ReadZ<char>(e, va, max_chars); }
std::string ReadAnsiN(E& e, uint64_t va, size_t chars) { return ReadN<char>(e, va, chars); }

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool IEquals(const std::string& a, const std::string& b) { return Lower(a) == Lower(b); }

std::string Trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t");
    return s.substr(b, e - b + 1);
}

std::string Base64(const std::string& in) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) { out.push_back(kTbl[(val >> valb) & 0x3F]); valb -= 6; }
    }
    if (valb > -6) out.push_back(kTbl[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

// ------------------------------------------------------------------------------------------------------------------
// Headers
// ------------------------------------------------------------------------------------------------------------------

struct Header { std::string name, value; };

int FindHeader(const std::vector<Header>& hs, const std::string& name, int skip = 0) {
    for (size_t i = 0; i < hs.size(); ++i) {
        if (!IEquals(hs[i].name, name)) continue;
        if (skip-- > 0) continue;
        return static_cast<int>(i);
    }
    return -1;
}

// Wine process_header: ADD_IF_NEW errors when present; REPLACE removes on empty value (needs ADD to add when
// missing); COALESCE merges into the first match; plain ADD inserts (duplicates allowed, as on Windows/Wine).
uint32_t ProcessHeader(std::vector<Header>& hs, const std::string& name, const std::string& value, uint32_t flags) {
    const int idx = FindHeader(hs, name);
    if (idx >= 0 && (flags & kAddreqAddIfNew)) return kErrHeaderAlreadyExists;
    if (flags & kAddreqReplace) {
        if (idx >= 0) {
            hs.erase(hs.begin() + idx);
            if (value.empty()) return 0;
        } else if (!(flags & kAddreqAdd)) return kErrHeaderNotFound;
        hs.push_back({name, value});
        return 0;
    }
    if ((flags & (kAddreqCoalesceWithComma | kAddreqCoalesceWithSemicolon)) && idx >= 0) {
        const char sep = (flags & kAddreqCoalesceWithComma) ? ',' : ';';
        hs[idx].value += std::string(1, sep) + " " + value;
        return 0;
    }
    hs.push_back({name, value});
    return 0;
}

void RemoveHeader(std::vector<Header>& hs, const std::string& name) {
    hs.erase(std::remove_if(hs.begin(), hs.end(), [&](const Header& h) { return IEquals(h.name, name); }), hs.end());
}

// Parses "Name: value" lines (CRLF separated) and applies the modifiers. Returns the first error.
uint32_t AddHeaderLines(std::vector<Header>& hs, const std::string& s, uint32_t flags) {
    size_t pos = 0;
    while (pos < s.size()) {
        size_t eol = s.find_first_of("\r\n", pos);
        if (eol == std::string::npos) eol = s.size();
        const std::string line = s.substr(pos, eol - pos);
        pos = eol;
        while (pos < s.size() && (s[pos] == '\r' || s[pos] == '\n')) ++pos;
        if (line.empty()) continue;
        const size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) return kErrInvalidHeader;
        const std::string name = Trim(line.substr(0, colon));
        const std::string value = Trim(line.substr(colon + 1));
        if (name.empty()) return kErrInvalidHeader;
        if (uint32_t err = ProcessHeader(hs, name, value, flags)) return err;
    }
    return 0;
}

// ------------------------------------------------------------------------------------------------------------------
// Connection: a BSD socket, optionally wrapped in SecureTransport
// ------------------------------------------------------------------------------------------------------------------

OSStatus TlsRead(SSLConnectionRef conn, void* data, size_t* len) {
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(conn));
    const ssize_t n = ::recv(fd, data, *len, 0);
    if (n > 0) { *len = static_cast<size_t>(n); return noErr; }
    if (n == 0) { *len = 0; return errSSLClosedGraceful; }
    *len = 0;
    if (errno == EINTR) return errSSLWouldBlock;
    return errSSLClosedAbort;
}

OSStatus TlsWrite(SSLConnectionRef conn, const void* data, size_t* len) {
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(conn));
    const ssize_t n = ::send(fd, data, *len, 0);
    if (n > 0) { *len = static_cast<size_t>(n); return noErr; }
    if (n == 0) { *len = 0; return errSSLClosedAbort; }
    *len = 0;
    if (errno == EINTR) return errSSLWouldBlock;
    return errSSLClosedAbort;
}

struct Conn {
    int fd = -1;
    SSLContextRef ssl = nullptr;

    ~Conn() { Close(); }
    Conn() = default;
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;

    void Close() {
        if (ssl) { SSLClose(ssl); CFRelease(ssl); ssl = nullptr; }
        if (fd >= 0) { ::close(fd); fd = -1; }
    }
    bool Valid() const { return fd >= 0; }

    void SetTimeouts(uint32_t send_ms, uint32_t recv_ms) {
        if (fd < 0) return;
        struct timeval sv { static_cast<time_t>(send_ms / 1000), static_cast<suseconds_t>((send_ms % 1000) * 1000) };
        struct timeval rv { static_cast<time_t>(recv_ms / 1000), static_cast<suseconds_t>((recv_ms % 1000) * 1000) };
        if (send_ms) ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sv, sizeof(sv));
        if (recv_ms) ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rv, sizeof(rv));
    }

    // Sends all n bytes. Returns n, or -1 with err set.
    int Send(const void* p, size_t n, uint32_t& err) {
        const uint8_t* q = static_cast<const uint8_t*>(p);
        size_t off = 0;
        while (off < n) {
            size_t done = 0;
            if (ssl) {
                const OSStatus st = SSLWrite(ssl, q + off, n - off, &done);
                if (done == 0) { err = (st == errSSLWouldBlock) ? kErrTimeout : kErrConnectionAborted; return -1; }
            } else {
                const ssize_t r = ::send(fd, q + off, n - off, 0);
                if (r < 0) {
                    if (errno == EINTR) continue;
                    err = (errno == EAGAIN || errno == EWOULDBLOCK) ? kErrTimeout : kErrConnectionAborted;
                    return -1;
                }
                if (r == 0) { err = kErrConnectionAborted; return -1; }
                done = static_cast<size_t>(r);
            }
            off += done;
        }
        return static_cast<int>(n);
    }

    // Receives up to n bytes. Returns the count (0 = orderly EOF), or -1 with err set.
    int Recv(void* p, size_t n, uint32_t& err) {
        for (;;) {
            if (ssl) {
                size_t done = 0;
                const OSStatus st = SSLRead(ssl, p, n, &done);
                if (done > 0) return static_cast<int>(done);
                if (st == errSSLClosedGraceful || st == errSSLClosedNoNotify) return 0;
                if (st == errSSLWouldBlock) { err = kErrTimeout; return -1; }
                err = kErrConnectionAborted;
                return -1;
            }
            const ssize_t r = ::recv(fd, p, n, 0);
            if (r < 0) {
                if (errno == EINTR) continue;
                err = (errno == EAGAIN || errno == EWOULDBLOCK) ? kErrTimeout : kErrConnectionAborted;
                return -1;
            }
            return static_cast<int>(r);
        }
    }
};

// SecTrust evaluation; any IGNORE flag accepts any failure (coarse, documented in the header).
bool TrustOk(SSLContextRef ssl, uint32_t ignore_flags) {
    SecTrustRef trust = nullptr;
    if (SSLCopyPeerTrust(ssl, &trust) != errSecSuccess || !trust) return false;
    CFErrorRef err = nullptr;
    const bool ok = SecTrustEvaluateWithError(trust, &err);
    if (err) CFRelease(err);
    CFRelease(trust);
    if (ok) return true;
    constexpr uint32_t kIgnore = kSecurityFlagIgnoreRevocation | kSecurityFlagIgnoreUnknownCa |
                                 kSecurityFlagIgnoreCertWrongUsage | kSecurityFlagIgnoreCertCnInvalid |
                                 kSecurityFlagIgnoreCertDateInvalid | kFlagIgnoreCertDateInvalid |
                                 kFlagIgnoreCertCnInvalid;
    return (ignore_flags & kIgnore) != 0;
}

// ------------------------------------------------------------------------------------------------------------------
// Objects and state
// ------------------------------------------------------------------------------------------------------------------

struct Obj {
    uint64_t handle = 0, parent = 0;
    uint32_t type = 0;
    uint64_t context = 0, callback = 0;
    uint32_t flags = 0;
    virtual ~Obj() = default;
};

struct Session : Obj {
    std::string agent, proxy, bypass;
    uint32_t access = kOpenTypeDirect;
    uint32_t connect_timeout = 60000, send_timeout = 30000, receive_timeout = 30000,
             data_send_timeout = 30000, data_receive_timeout = 30000;
    uint32_t connect_retries = 5, connect_backoff = 0, codepage = 1252;
    uint32_t version_major = 4, version_minor = 0;
    uint32_t http_major = 1, http_minor = 1;
    uint32_t secure_protocols = 0x2800; // TLS 1.2 | TLS 1.3 (same bits as winhttp)
};

struct Connect : Obj {
    std::string server, user, password;
    uint16_t port = 0;
    uint32_t service = kServiceHttp;
};

enum class Framing { kNone, kLength, kChunked, kClose };
enum class ChunkState { kSizeLine, kData, kDataCrlf, kTrailer, kDone };

struct Request : Obj {
    uint64_t session_handle = 0, connect_handle = 0;
    std::string verb = "GET", path = "/", version = "HTTP/1.1";
    std::vector<Header> req_headers, resp_headers;
    std::string raw_headers;      // normalized response header block (UTF-8), ends "\r\n\r\n"
    std::string resp_version, status_text;
    int status = 0;
    uint32_t send_timeout = 30000, receive_timeout = 30000;
    uint32_t security_flags = 0;
    uint32_t max_redirects = 10, redirect_count = 0;
    int state = 0;                // 0 created, 1 headers sent, 2 response received
    uint64_t total_length = 0, written = 0;

    Conn conn;
    Framing framing = Framing::kNone;
    uint64_t content_length = 0, decoded_total = 0;
    bool body_eof = false;
    std::vector<uint8_t> raw; size_t raw_pos = 0;   // socket bytes not yet decoded
    std::vector<uint8_t> body; size_t body_pos = 0; // decoded bytes ready for InternetReadFile
    ChunkState chunk_state = ChunkState::kSizeLine;
    uint64_t chunk_remaining = 0;
};

struct State {
    std::mutex mu;
    std::map<uint64_t, std::unique_ptr<Obj>> objs;
    uint64_t next_handle = 0x1000;

    uint64_t NewHandle() { uint64_t h = next_handle; next_handle += 4; return h; }
    Obj* Find(uint64_t h) {
        auto it = objs.find(h);
        return it == objs.end() ? nullptr : it->second.get();
    }
    template <typename T> T* FindAs(uint64_t h, uint32_t type) {
        Obj* o = Find(h);
        return (o && o->type == type) ? static_cast<T*>(o) : nullptr;
    }
};

// ------------------------------------------------------------------------------------------------------------------
// Status callbacks (info lives in a temporary guest block; the call runs on the guest thread)
// ------------------------------------------------------------------------------------------------------------------

bool Notify(E& e, Obj& o, uint32_t status, const void* info, uint32_t len) {
    if (!o.callback) return true;
    uint64_t buf = 0;
    if (info && len) {
        buf = e.HeapAlloc(len, true);
        if (buf) e.WriteMem(buf, info, len);
    }
    e.CallGuest(o.callback, {o.handle, o.context, status, buf, len});
    if (buf) e.HeapFree(buf);
    return !e.GuestCallFailed();
}

bool NotifyWide(E& e, Obj& o, uint32_t status, const std::string& utf8) {
    std::u16string w = Utf8ToWide(utf8);
    w.push_back(0);
    return Notify(e, o, status, w.data(), static_cast<uint32_t>(w.size() * 2));
}

bool NotifyU32(E& e, Obj& o, uint32_t status, uint32_t v) { return Notify(e, o, status, &v, 4); }
bool NotifyU64(E& e, Obj& o, uint32_t status, uint64_t v) { return Notify(e, o, status, &v, 8); }

// ------------------------------------------------------------------------------------------------------------------
// Socket body buffering
// ------------------------------------------------------------------------------------------------------------------

int RecvRaw(Request& rq, uint32_t& err) {
    uint8_t tmp[kMaxIo];
    const int n = rq.conn.Recv(tmp, sizeof(tmp), err);
    if (n > 0) rq.raw.insert(rq.raw.end(), tmp, tmp + n);
    return n;
}

// Consumes one CRLF-terminated line from raw (strips the CR). False when more bytes are needed.
bool ReadRawLine(Request& rq, std::string& line) {
    for (size_t i = rq.raw_pos; i < rq.raw.size(); ++i) {
        if (rq.raw[i] != '\n') continue;
        size_t end = i;
        if (end > rq.raw_pos && rq.raw[end - 1] == '\r') --end;
        line.assign(rq.raw.begin() + rq.raw_pos, rq.raw.begin() + end);
        rq.raw_pos = i + 1;
        return true;
    }
    return false;
}

void CompactRaw(Request& rq) {
    if (rq.raw_pos == rq.raw.size()) { rq.raw.clear(); rq.raw_pos = 0; }
    else if (rq.raw_pos > (1u << 20)) { rq.raw.erase(rq.raw.begin(), rq.raw.begin() + rq.raw_pos); rq.raw_pos = 0; }
}

// Moves raw -> body per the framing. May set body_eof.
void Decode(Request& rq) {
    const size_t avail = rq.raw.size() - rq.raw_pos;
    if (rq.framing == Framing::kLength) {
        const uint64_t remain = rq.content_length - rq.decoded_total;
        const size_t n = static_cast<size_t>(std::min<uint64_t>(avail, remain));
        rq.body.insert(rq.body.end(), rq.raw.begin() + rq.raw_pos, rq.raw.begin() + rq.raw_pos + n);
        rq.raw_pos += n; rq.decoded_total += n;
        if (rq.decoded_total >= rq.content_length) rq.body_eof = true;
    } else if (rq.framing == Framing::kClose) {
        rq.body.insert(rq.body.end(), rq.raw.begin() + rq.raw_pos, rq.raw.end());
        rq.decoded_total += avail; rq.raw_pos = rq.raw.size();
    } else if (rq.framing == Framing::kChunked) {
        for (;;) {
            if (rq.chunk_state == ChunkState::kDone) { rq.body_eof = true; break; }
            if (rq.chunk_state == ChunkState::kData) {
                if (rq.raw_pos >= rq.raw.size()) break;
                const size_t n = static_cast<size_t>(std::min<uint64_t>(rq.raw.size() - rq.raw_pos, rq.chunk_remaining));
                rq.body.insert(rq.body.end(), rq.raw.begin() + rq.raw_pos, rq.raw.begin() + rq.raw_pos + n);
                rq.raw_pos += n; rq.chunk_remaining -= n; rq.decoded_total += n;
                if (rq.chunk_remaining == 0) rq.chunk_state = ChunkState::kDataCrlf;
                continue;
            }
            std::string line;
            if (!ReadRawLine(rq, line)) break; // need more raw
            if (rq.chunk_state == ChunkState::kSizeLine) {
                rq.chunk_remaining = std::strtoull(line.c_str(), nullptr, 16);
                rq.chunk_state = (rq.chunk_remaining == 0) ? ChunkState::kTrailer : ChunkState::kData;
            } else if (rq.chunk_state == ChunkState::kDataCrlf) {
                rq.chunk_state = ChunkState::kSizeLine;
            } else if (rq.chunk_state == ChunkState::kTrailer) {
                if (line.empty()) rq.chunk_state = ChunkState::kDone;
            }
        }
    }
    CompactRaw(rq);
}

// Ensures body has unconsumed bytes. Returns 1 data, 0 EOF, -1 error (err set).
int FillBody(Request& rq, uint32_t& err) {
    if (rq.body_pos) { rq.body.erase(rq.body.begin(), rq.body.begin() + rq.body_pos); rq.body_pos = 0; }
    if (!rq.body.empty()) return 1;
    if (rq.body_eof || rq.framing == Framing::kNone) return 0;
    for (;;) {
        Decode(rq);
        if (!rq.body.empty()) return 1;
        if (rq.body_eof) return 0;
        const int n = RecvRaw(rq, err);
        if (n < 0) return -1;
        if (n == 0) {
            if (rq.framing == Framing::kChunked && rq.chunk_state != ChunkState::kDone) { err = kErrConnectionAborted; return -1; }
            rq.body_eof = true;
            return 0;
        }
    }
}

// ------------------------------------------------------------------------------------------------------------------
// Connection establishment
// ------------------------------------------------------------------------------------------------------------------

std::string AddrText(const struct sockaddr_storage& ss) {
    char buf[INET6_ADDRSTRLEN] = {};
    if (ss.ss_family == AF_INET) inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(&ss)->sin_addr, buf, sizeof(buf));
    else if (ss.ss_family == AF_INET6) inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(&ss)->sin6_addr, buf, sizeof(buf));
    return buf;
}

// Resolves (IPv4 first, then IPv6, as Wine) and connects with a bounded non-blocking connect + poll.
uint32_t OpenConnection(Request& rq, Session& ses, Connect& cn, E& e) {
    const bool secure = (rq.flags & kFlagSecure) != 0;
    const uint16_t port = cn.port ? cn.port : (secure ? kDefaultHttpsPort : kDefaultHttpPort);

    if (!NotifyWide(e, rq, kStatusResolvingName, cn.server)) return kErrInternalError;

    struct addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    int gai = ::getaddrinfo(cn.server.c_str(), nullptr, &hints, &res);
    if (gai != 0) {
        hints.ai_family = AF_INET6;
        gai = ::getaddrinfo(cn.server.c_str(), nullptr, &hints, &res);
    }
    if (gai != 0 || !res) return kErrNameNotResolved;

    struct sockaddr_storage ss {};
    std::memcpy(&ss, res->ai_addr, std::min<size_t>(res->ai_addrlen, sizeof(ss)));
    if (ss.ss_family == AF_INET) reinterpret_cast<sockaddr_in*>(&ss)->sin_port = htons(port);
    else if (ss.ss_family == AF_INET6) reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port = htons(port);
    const std::string addr = AddrText(ss);
    ::freeaddrinfo(res);

    if (!NotifyWide(e, rq, kStatusNameResolved, addr)) return kErrInternalError;
    if (!NotifyWide(e, rq, kStatusConnectingToServer, addr)) return kErrInternalError;

    const int fd = ::socket(ss.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return kErrCannotConnect;
    int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&ss), ss.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    uint32_t err = 0;
    if (rc < 0) {
        if (errno == EINPROGRESS) {
            struct pollfd pfd { fd, POLLOUT, 0 };
            const int timeout = ses.connect_timeout ? static_cast<int>(ses.connect_timeout) : 30000;
            const int pr = ::poll(&pfd, 1, timeout);
            if (pr == 0) err = kErrTimeout;
            else if (pr < 0) err = kErrCannotConnect;
            else {
                int soerr = 0; socklen_t sl = sizeof(soerr);
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                if (soerr) err = kErrCannotConnect;
            }
        } else err = kErrCannotConnect;
    }
    if (err) { ::close(fd); return err; }
    ::fcntl(fd, F_SETFL, flags); // back to blocking
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    rq.conn.fd = fd;
    rq.conn.SetTimeouts(rq.send_timeout, rq.receive_timeout);

    if (secure) {
        SSLContextRef ssl = SSLCreateContext(kCFAllocatorDefault, kSSLClientSide, kSSLStreamType);
        if (!ssl) { rq.conn.Close(); return kErrInternalError; }
        SSLSetIOFuncs(ssl, TlsRead, TlsWrite);
        SSLSetConnection(ssl, reinterpret_cast<SSLConnectionRef>(static_cast<intptr_t>(fd)));
        SSLSetPeerDomainName(ssl, cn.server.c_str(), cn.server.size());
        SSLSetProtocolVersionMin(ssl, kTLSProtocol12);
        SSLSetSessionOption(ssl, kSSLSessionOptionBreakOnServerAuth, true);
        for (;;) {
            const OSStatus st = SSLHandshake(ssl);
            if (st == noErr) break;
            if (st == errSSLServerAuthCompleted) {
                if (!TrustOk(ssl, rq.security_flags | rq.flags)) {
                    SSLClose(ssl); CFRelease(ssl); rq.conn.Close();
                    return kErrSecureInvalidCert;
                }
                continue;
            }
            if (st == errSSLWouldBlock) { SSLClose(ssl); CFRelease(ssl); rq.conn.Close(); return kErrTimeout; }
            SSLClose(ssl); CFRelease(ssl); rq.conn.Close();
            return kErrSecurityChannelError;
        }
        rq.conn.ssl = ssl;
    }

    if (!NotifyWide(e, rq, kStatusConnectedToServer, addr)) return kErrInternalError;
    return 0;
}

// ------------------------------------------------------------------------------------------------------------------
// Request wire format
// ------------------------------------------------------------------------------------------------------------------

bool NeedEscape(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7F || u >= 0x80 || c == ' ') return true;
    return std::strchr("\"#<>[\\]^`{|}", c) != nullptr;
}

std::string EscapePath(const std::string& path) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (char c : path) {
        if (c == '\r' || c == '\n') continue;
        if (NeedEscape(c)) {
            const unsigned char u = static_cast<unsigned char>(c);
            out.push_back('%'); out.push_back(kHex[u >> 4]); out.push_back(kHex[u & 15]);
        } else out.push_back(c);
    }
    return out;
}

std::string BuildWireRequest(Request& rq) {
    std::string req = rq.verb + " " + EscapePath(rq.path) + " " + rq.version + "\r\n";
    for (const Header& h : rq.req_headers) req += h.name + ": " + h.value + "\r\n";
    req += "\r\n";
    return req;
}

// Adds the automatic headers at send time (Wine send_request).
void AddAutoHeaders(Request& rq, Session& ses, Connect& cn) {
    if (!ses.agent.empty()) ProcessHeader(rq.req_headers, "User-Agent", ses.agent, kAddreqAddIfNew);
    const bool secure = (rq.flags & kFlagSecure) != 0;
    const uint16_t port = cn.port ? cn.port : (secure ? kDefaultHttpsPort : kDefaultHttpPort);
    std::string host = cn.server;
    if (port != kDefaultHttpPort && port != kDefaultHttpsPort) host += ":" + std::to_string(port);
    ProcessHeader(rq.req_headers, "Host", host, kAddreqAddIfNew);

    const bool chunked = [&] {
        const int i = FindHeader(rq.req_headers, "Transfer-Encoding");
        return i >= 0 && IEquals(Trim(rq.req_headers[i].value), "chunked");
    }();
    if (!chunked && (rq.total_length || rq.verb == "POST" || rq.verb == "PUT"))
        ProcessHeader(rq.req_headers, "Content-Length", std::to_string(rq.total_length), kAddreqAddIfNew);
    ProcessHeader(rq.req_headers, "Connection", "Keep-Alive", kAddreqAddIfNew);
    if (rq.flags & (kFlagReload | kFlagPragmaNocache)) {
        ProcessHeader(rq.req_headers, "Pragma", "no-cache", kAddreqAddIfNew);
        ProcessHeader(rq.req_headers, "Cache-Control", "no-cache", kAddreqAddIfNew);
    }
    if (!cn.user.empty() && !(rq.flags & kFlagNoAuth)) {
        if (FindHeader(rq.req_headers, "Authorization") < 0) {
            const std::string cred = cn.user + ":" + cn.password;
            ProcessHeader(rq.req_headers, "Authorization", "Basic " + Base64(cred), kAddreqAddIfNew);
        }
    }
}

// ------------------------------------------------------------------------------------------------------------------
// Response parsing
// ------------------------------------------------------------------------------------------------------------------

// Reads a line, refilling raw from the socket as needed. False on EOF/error before a full line.
bool ReadLineBlocking(Request& rq, std::string& line, uint32_t& err) {
    for (;;) {
        if (ReadRawLine(rq, line)) return true;
        const int n = RecvRaw(rq, err);
        if (n <= 0) return false;
    }
}

const char* AttributeName(uint32_t attr) {
    static const char* const kTable[] = {
        "Mime-Version", "Content-Type", "Content-Transfer-Encoding", "Content-ID", nullptr, "Content-Length",
        "Content-Language", "Allow", "Public", "Date", "Expires", "Last-Modified", nullptr, "URI", "From", nullptr,
        nullptr, "Pragma", nullptr, "Status", nullptr, nullptr, nullptr, "Connection", "Accept", "Accept-Charset",
        "Accept-Encoding", "Accept-Language", "Authorization", "Content-Encoding", nullptr, nullptr, "If-Modified-Since",
        "Location", nullptr, "Referer", "Retry-After", "Server", nullptr, "User-Agent", "WWW-Authenticate",
        "Proxy-Authenticate", "Accept-Ranges", "Set-Cookie", "Cookie", nullptr, nullptr, nullptr, "Age", "Cache-Control",
        "Content-Base", "Content-Location", "Content-MD5", "Content-Range", "ETag", "Host", "If-Match", "If-None-Match",
        "If-Range", "If-Unmodified-Since", "Max-Forwards", "Proxy-Authorization", "Range", "Transfer-Encoding", "Upgrade",
        "Vary", "Via", "Warning", "Expect", "Proxy-Connection", "Unless-Modified-Since",
    };
    if (attr < sizeof(kTable) / sizeof(kTable[0])) return kTable[attr];
    return nullptr;
}

// Parses the status line + headers into the request. Returns a WinINet error (0 ok).
uint32_t ReadReply(Request& rq, uint32_t& reply_len) {
    uint32_t err = 0;
    std::string line;
    int status = 0;
    std::string version, text;
    for (;;) {
        if (!ReadLineBlocking(rq, line, err)) return err ? err : kErrInvalidServerResponse;
        if (line.empty()) continue;
        const size_t sp1 = line.find(' ');
        if (sp1 == std::string::npos) return kErrInvalidServerResponse;
        version = line.substr(0, sp1);
        size_t p = line.find_first_not_of(' ', sp1);
        if (p == std::string::npos || p + 3 > line.size()) return kErrInvalidServerResponse;
        for (int k = 0; k < 3; ++k) if (!std::isdigit(static_cast<unsigned char>(line[p + k]))) return kErrInvalidServerResponse;
        status = std::atoi(line.substr(p, 3).c_str());
        size_t t = line.find_first_not_of(' ', p + 3);
        text = (t == std::string::npos) ? std::string() : line.substr(t);
        if (status != 100) break; // skip "100 Continue"
    }
    rq.status = status;
    rq.resp_version = version;
    rq.status_text = text;

    std::string raw = version + " " + std::to_string(status) + " " + text + "\r\n";
    rq.resp_headers.clear();
    for (;;) {
        if (!ReadLineBlocking(rq, line, err)) break;
        if (line.empty()) { raw += "\r\n"; break; }
        const size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) continue;
        std::string name = line.substr(0, colon);
        while (!name.empty() && name.back() == ' ') name.pop_back();
        const std::string value = Trim(line.substr(colon + 1));
        rq.resp_headers.push_back({name, value});
        raw += name + ": " + value + "\r\n";
    }
    rq.raw_headers = raw;
    reply_len = static_cast<uint32_t>(raw.size());

    // Body framing (Wine set_content_length).
    rq.decoded_total = 0; rq.body_eof = false; rq.body.clear(); rq.body_pos = 0;
    rq.chunk_state = ChunkState::kSizeLine; rq.chunk_remaining = 0;
    if (status == 204 || status == 304 || status == 101 || rq.verb == "HEAD") {
        rq.framing = Framing::kNone; rq.body_eof = true;
    } else {
        const int te = FindHeader(rq.resp_headers, "Transfer-Encoding");
        const int cl = FindHeader(rq.resp_headers, "Content-Length");
        if (te >= 0 && IEquals(Trim(rq.resp_headers[te].value), "chunked")) {
            rq.framing = Framing::kChunked;
        } else if (cl >= 0) {
            rq.framing = Framing::kLength;
            rq.content_length = std::strtoull(Trim(rq.resp_headers[cl].value).c_str(), nullptr, 10);
        } else {
            rq.framing = Framing::kClose;
        }
    }
    return 0;
}

// ------------------------------------------------------------------------------------------------------------------
// URL cracking (Wine url.c semantics, parametrized over char / char16_t)
// ------------------------------------------------------------------------------------------------------------------

template <typename C> struct UrlPartsT {
    size_t scheme_off = 0, scheme_len = 0;
    size_t user_off = 0, user_len = 0;
    size_t pass_off = 0, pass_len = 0;
    size_t host_off = 0, host_len = 0;
    size_t path_off = 0, path_len = 0;
    size_t extra_off = 0, extra_len = 0;
    int scheme = 0;
    uint16_t port = 0;
    bool has_user = false, has_pass = false;
};

template <typename C>
uint32_t CrackParse(const std::basic_string<C>& url, UrlPartsT<C>& p) {
    using S = std::basic_string<C>;
    const size_t npos = S::npos;
    auto lower = [](C c) -> char {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(static_cast<char>(c))));
    };
    auto is_scheme = [&](const C* start, size_t n, const char* lit) {
        if (n != std::strlen(lit)) return false;
        for (size_t i = 0; i < n; ++i) if (lower(start[i]) != lit[i]) return false;
        return true;
    };
    const size_t colon = url.find(C(':'));
    if (colon == npos) return kErrInvalidUrl; // Wine: no scheme separator is a malformed URL
    if (is_scheme(url.data(), colon, "http")) p.scheme = kSchemeHttp;
    else if (is_scheme(url.data(), colon, "https")) p.scheme = kSchemeHttps;
    else return kErrUnrecognizedScheme;
    p.scheme_off = 0; p.scheme_len = colon;
    if (colon + 2 >= url.size() || url[colon + 1] != C('/') || url[colon + 2] != C('/')) return kErrInvalidUrl;
    size_t pos = colon + 3;
    if (pos >= url.size()) return kErrInvalidUrl;

    const size_t path_start = url.find(C('/'), pos);
    const size_t authority_end = (path_start == npos) ? url.size() : path_start;
    const size_t at = url.find(C('@'), pos);
    if (at != npos && at < authority_end) {
        const size_t uc = url.find(C(':'), pos);
        if (uc != npos && uc < at) {
            p.has_user = true; p.user_off = pos; p.user_len = uc - pos;
            p.has_pass = true; p.pass_off = uc + 1; p.pass_len = at - (uc + 1);
        } else {
            p.has_user = true; p.user_off = pos; p.user_len = at - pos;
        }
        pos = at + 1;
    }
    const size_t pc = url.find(C(':'), pos);
    if (pc != npos && pc < authority_end) {
        p.host_off = pos; p.host_len = pc - pos;
        const size_t pn = authority_end - (pc + 1);
        if (pn == 0 || pn > 5) return kErrInvalidUrl;
        unsigned long v = 0;
        for (size_t i = 0; i < pn; ++i) {
            const char ch = static_cast<char>(url[pc + 1 + i]);
            if (ch < '0' || ch > '9') return kErrInvalidUrl;
            v = v * 10 + static_cast<unsigned long>(ch - '0');
        }
        if (v > 65535) return kErrInvalidUrl;
        p.port = static_cast<uint16_t>(v);
    } else {
        p.host_off = pos; p.host_len = authority_end - pos;
        p.port = (p.scheme == kSchemeHttps) ? kDefaultHttpsPort : kDefaultHttpPort;
    }
    if (path_start == npos) {
        p.path_off = url.size(); p.path_len = 0;
        p.extra_off = url.size(); p.extra_len = 0;
    } else {
        const size_t q = url.find(C('?'), path_start);
        if (q != npos) {
            p.path_off = path_start; p.path_len = q - path_start;
            p.extra_off = q; p.extra_len = url.size() - q;
        } else {
            p.path_off = path_start; p.path_len = url.size() - path_start;
            p.extra_off = url.size(); p.extra_len = 0;
        }
    }
    return 0;
}

// guest URL_COMPONENTS field offsets (x64, pack 8; identical for URL_COMPONENTSA and URL_COMPONENTSW)
constexpr uint64_t kUcSchemePtr = 8, kUcSchemeLen = 16, kUcScheme = 20, kUcHostPtr = 24, kUcHostLen = 32,
                   kUcPort = 36, kUcUserPtr = 40, kUcUserLen = 48, kUcPassPtr = 56, kUcPassLen = 64,
                   kUcPathPtr = 72, kUcPathLen = 80, kUcExtraPtr = 88, kUcExtraLen = 96;

// Writes one component per Wine set_component. `overflow` accumulates ERROR_INSUFFICIENT_BUFFER.
template <typename C>
uint32_t SetComp(E& e, uint64_t uc, uint64_t ptr_off, uint64_t len_off, uint64_t base_va, size_t off, size_t len,
                 uint32_t flags, bool& overflow) {
    constexpr size_t unit = sizeof(C);
    uint64_t caller_ptr = 0; uint32_t caller_len = 0;
    e.ReadU64(uc + ptr_off, caller_ptr);
    e.ReadU32(uc + len_off, caller_len);
    // NULL pointer = point into the URL: the function fills in the pointer and the length.
    if (!caller_ptr) {
        if (len && (flags & (kIcuDecode | kIcuEscape))) return kErrInvalidParameter;
        e.WriteU64(uc + ptr_off, base_va + off * unit);
        e.WriteU32(uc + len_off, static_cast<uint32_t>(len));
        return 0;
    }
    if (!caller_len) return kErrInvalidParameter;
    if (len >= caller_len) {
        e.WriteU32(uc + len_off, static_cast<uint32_t>(len + 1));
        overflow = true;
        return 0;
    }
    std::basic_string<C> s(len, C(0));
    if (len) e.ReadMem(base_va + off * unit, &s[0], len * unit);
    if (len) e.WriteMem(caller_ptr, s.data(), len * unit);
    const C z = 0;
    e.WriteMem(caller_ptr + len * unit, &z, unit);
    e.WriteU32(uc + len_off, static_cast<uint32_t>(len));
    return 0;
}

template <typename C>
bool CrackUrlHandler(R& cpu, E& e) {
    const uint64_t url_va = e.Arg(0);
    uint32_t len = static_cast<uint32_t>(e.Arg(1));
    const uint32_t flags = static_cast<uint32_t>(e.Arg(2));
    const uint64_t uc = e.Arg(3);
    if (!url_va || !uc) return Fail(cpu, e, kErrInvalidParameter);
    uint32_t struct_size = 0; e.ReadU32(uc, struct_size);
    if (struct_size != kUrlComponentsSize) return Fail(cpu, e, kErrInvalidParameter);
    std::basic_string<C> url = len ? ReadN<C>(e, url_va, len) : ReadZ<C>(e, url_va);
    if (flags & kIcuDecode) {
        std::basic_string<C> dec;
        auto hexv = [](C c) -> int {
            const char ch = static_cast<char>(c);
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
        };
        for (size_t i = 0; i < url.size(); ++i) {
            if (url[i] == C('%') && i + 2 < url.size() && hexv(url[i + 1]) >= 0 && hexv(url[i + 2]) >= 0) {
                dec.push_back(static_cast<C>(hexv(url[i + 1]) * 16 + hexv(url[i + 2])));
                i += 2;
            } else dec.push_back(url[i]);
        }
        url = dec;
    }
    UrlPartsT<C> p;
    if (uint32_t perr = CrackParse(url, p)) return Fail(cpu, e, perr);

    uint64_t base_va = url_va;
    if (flags & kIcuDecode) {
        base_va = e.HeapAlloc((url.size() + 1) * sizeof(C), true);
        if (base_va) {
            if (!url.empty()) e.WriteMem(base_va, url.data(), url.size() * sizeof(C));
            const C z = 0;
            e.WriteMem(base_va + url.size() * sizeof(C), &z, sizeof(C));
        }
    }
    bool overflow = false;
    uint32_t err = 0;
    auto comp = [&](uint64_t ptr_off, uint64_t len_off, size_t off, size_t ln) {
        if (!err) err = SetComp<C>(e, uc, ptr_off, len_off, base_va, off, ln, flags, overflow);
    };
    comp(kUcSchemePtr, kUcSchemeLen, p.scheme_off, p.scheme_len);
    comp(kUcUserPtr, kUcUserLen, p.has_user ? p.user_off : url.size(), p.user_len);
    comp(kUcPassPtr, kUcPassLen, p.has_pass ? p.pass_off : url.size(), p.pass_len);
    comp(kUcHostPtr, kUcHostLen, p.host_off, p.host_len);
    comp(kUcPathPtr, kUcPathLen, p.path_off, p.path_len);
    comp(kUcExtraPtr, kUcExtraLen, p.extra_off, p.extra_len);
    e.WriteU32(uc + kUcScheme, static_cast<uint32_t>(p.scheme));
    e.WriteMem(uc + kUcPort, &p.port, 2);
    if (err) return Fail(cpu, e, err);
    if (overflow) return Fail(cpu, e, kErrInsufficientBuffer);
    return Ok(cpu, e);
}

} // namespace

// ------------------------------------------------------------------------------------------------------------------
// Registration
// ------------------------------------------------------------------------------------------------------------------

void RegisterX64WinInetShims(X64HybridExecutor& ex) {
    using H = X64HybridExecutor::ImportHandler;
    auto st = std::make_shared<State>();
    const bool trace = http_trace::Enabled(); // x64_http_trace.hpp: what a line may carry
    auto describe = [st](uint64_t h) {
        Obj* o = st->Find(h);
        if (!o || o->type != kHandleTypeHttpRequest) return std::string();
        const Request& rq = static_cast<const Request&>(*o);
        Obj* co = st->Find(rq.connect_handle);
        std::string s = " " + rq.verb + " " + (co ? static_cast<const Connect*>(co)->server : std::string("?")) +
                        http_trace::SafePath(rq.path);
        if (rq.state >= 2) s += " status " + std::to_string(rq.status);
        return s;
    };
    auto reg = [&](const char* name, H h) {
        if (trace) {
            h = [name, describe, h = std::move(h)](R& cpu, E& e) {
                const uint64_t a0 = e.Arg(0), a1 = e.Arg(1);
                const bool option = std::strstr(name, "Option") != nullptr;
                std::string what = describe(a0);
                const bool ok = h(cpu, e);
                const uint64_t ret = cpu.gpr[R::RAX];
                uint32_t err = 0;
                e.ReadU32(e.Teb() + kTebLastError, err);
                if (std::strncmp(name, "HttpOpenRequest", 15) == 0) what = describe(ret);
                else if (std::strncmp(name, "HttpSendRequest", 15) == 0) what = describe(a0);
                if (option) what += " option " + std::to_string(static_cast<uint32_t>(a1));
                std::fprintf(stderr, "[wininet] %s(0x%llx)%s -> 0x%llx err %u\n", name, (unsigned long long)a0, what.c_str(),
                             (unsigned long long)ret, ret ? 0u : err);
                return ok;
            };
        }
        ex.RegisterImport(std::string("wininet.dll!") + name, std::move(h));
    };

    // ---- InternetOpenA / InternetOpenW -----------------------------------------------------------------------------
    auto regOpen = [&](const char* name, bool wide) {
        reg(name, [st, wide](R& cpu, E& e) {
            const std::string agent = wide ? ReadWideZ(e, e.Arg(0)) : ReadAnsiZ(e, e.Arg(0));
            const uint32_t access = static_cast<uint32_t>(e.Arg(1));
            const std::string proxy = wide ? ReadWideZ(e, e.Arg(2)) : ReadAnsiZ(e, e.Arg(2));
            const std::string bypass = wide ? ReadWideZ(e, e.Arg(3)) : ReadAnsiZ(e, e.Arg(3));
            const uint32_t flags = static_cast<uint32_t>(e.Arg(4));
            if (access != kOpenTypePreconfig && access != kOpenTypeDirect && access != kOpenTypeProxy &&
                access != kOpenTypePreconfigNoAutoproxy)
                return FailHandle(cpu, e, kErrInvalidParameter);
            auto ses = std::make_unique<Session>();
            ses->type = kHandleTypeInternet;
            ses->flags = flags;
            ses->agent = agent;
            ses->access = (access == kOpenTypeProxy) ? kOpenTypeProxy : kOpenTypeDirect;
            if (access == kOpenTypeProxy) { ses->proxy = proxy; ses->bypass = bypass; }
            const uint64_t h = st->NewHandle();
            ses->handle = h;
            st->objs[h] = std::move(ses);
            return RetHandle(cpu, e, h);
        });
    };
    regOpen("InternetOpenA", false);
    regOpen("InternetOpenW", true);

    // ---- InternetConnectA / InternetConnectW -----------------------------------------------------------------------
    auto regConnect = [&](const char* name, bool wide) {
        reg(name, [st, wide](R& cpu, E& e) {
            const uint64_t hs = e.Arg(0);
            const std::string server = wide ? ReadWideZ(e, e.Arg(1)) : ReadAnsiZ(e, e.Arg(1));
            const uint16_t port = static_cast<uint16_t>(e.Arg(2));
            const std::string user = wide ? ReadWideZ(e, e.Arg(3)) : ReadAnsiZ(e, e.Arg(3));
            const std::string pass = wide ? ReadWideZ(e, e.Arg(4)) : ReadAnsiZ(e, e.Arg(4));
            const uint32_t service = static_cast<uint32_t>(e.Arg(5));
            const uint32_t flags = static_cast<uint32_t>(e.Arg(6));
            const uint64_t context = e.Arg(7);
            Obj* po = st->Find(hs);
            if (!po) return FailHandle(cpu, e, kErrInvalidHandle);
            if (po->type != kHandleTypeInternet) return FailHandle(cpu, e, kErrIncorrectHandleType);
            if (server.empty()) return FailHandle(cpu, e, kErrInvalidParameter);
            if (service != kServiceHttp) return FailHandle(cpu, e, kErrProtocolNotFound);
            Session& ses = static_cast<Session&>(*po);
            auto cn = std::make_unique<Connect>();
            cn->type = kHandleTypeConnectHttp;
            cn->parent = hs;
            cn->flags = flags;
            cn->callback = ses.callback;
            cn->context = context ? context : ses.context;
            cn->server = server;
            cn->port = port;
            cn->user = user;
            cn->password = pass;
            cn->service = service;
            const uint64_t h = st->NewHandle();
            cn->handle = h;
            st->objs[h] = std::move(cn);
            NotifyU64(e, ses, kStatusHandleCreated, h);
            return RetHandle(cpu, e, h);
        });
    };
    regConnect("InternetConnectA", false);
    regConnect("InternetConnectW", true);

    // ---- HttpOpenRequestA / HttpOpenRequestW -----------------------------------------------------------------------
    auto regOpenRequest = [&](const char* name, bool wide) {
        reg(name, [st, wide](R& cpu, E& e) {
            const uint64_t hc = e.Arg(0);
            std::string verb = wide ? ReadWideZ(e, e.Arg(1)) : ReadAnsiZ(e, e.Arg(1));
            std::string object = wide ? ReadWideZ(e, e.Arg(2)) : ReadAnsiZ(e, e.Arg(2));
            std::string version = wide ? ReadWideZ(e, e.Arg(3)) : ReadAnsiZ(e, e.Arg(3));
            const std::string referrer = wide ? ReadWideZ(e, e.Arg(4)) : ReadAnsiZ(e, e.Arg(4));
            const uint64_t types_va = e.Arg(5);
            const uint32_t flags = static_cast<uint32_t>(e.Arg(6));
            const uint64_t context = e.Arg(7);
            Obj* po = st->Find(hc);
            if (!po) return FailHandle(cpu, e, kErrInvalidHandle);
            if (po->type != kHandleTypeConnectHttp) return FailHandle(cpu, e, kErrIncorrectHandleType);
            Connect& cn = static_cast<Connect&>(*po);
            Obj* so = st->Find(cn.parent);
            if (!so) return FailHandle(cpu, e, kErrInvalidHandle);
            Session& ses = static_cast<Session&>(*so);
            if (verb.empty()) verb = "GET";
            if (version.empty()) version = "HTTP/1.1";
            std::string path = object.empty() ? "/" : (object[0] == '/' ? object : "/" + object);
            auto rq = std::make_unique<Request>();
            rq->type = kHandleTypeHttpRequest;
            rq->parent = hc;
            rq->session_handle = cn.parent; rq->connect_handle = hc;
            rq->flags = flags;
            rq->callback = cn.callback;
            rq->context = context ? context : cn.context;
            rq->verb = verb; rq->path = path; rq->version = version;
            rq->send_timeout = ses.send_timeout; rq->receive_timeout = ses.receive_timeout;
            if (!referrer.empty()) ProcessHeader(rq->req_headers, "Referer", referrer, kAddreqAdd | kAddreqCoalesceWithComma);
            if (types_va) {
                std::string accept;
                for (size_t i = 0; i < 256; ++i) {
                    uint64_t tp = 0;
                    if (!e.ReadU64(types_va + 8 * i, tp) || !tp) break;
                    const std::string t = wide ? ReadWideZ(e, tp) : ReadAnsiZ(e, tp);
                    if (t.empty()) continue;
                    if (!accept.empty()) accept += ", ";
                    accept += t;
                }
                if (!accept.empty()) ProcessHeader(rq->req_headers, "Accept", accept, kAddreqAdd | kAddreqCoalesceWithComma);
            }
            const uint64_t h = st->NewHandle();
            rq->handle = h;
            st->objs[h] = std::move(rq);
            NotifyU64(e, cn, kStatusHandleCreated, h);
            return RetHandle(cpu, e, h);
        });
    };
    regOpenRequest("HttpOpenRequestA", false);
    regOpenRequest("HttpOpenRequestW", true);

    // ---- HttpAddRequestHeadersA / HttpAddRequestHeadersW -----------------------------------------------------------
    auto regAddHeaders = [&](const char* name, bool wide) {
        reg(name, [st, wide](R& cpu, E& e) {
            Request* rq = st->FindAs<Request>(e.Arg(0), kHandleTypeHttpRequest);
            if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
            const uint64_t headers_va = e.Arg(1);
            const uint32_t len = static_cast<uint32_t>(e.Arg(2));
            const uint32_t modifiers = static_cast<uint32_t>(e.Arg(3));
            if (!headers_va) return Fail(cpu, e, kErrInvalidParameter);
            if (rq->state >= 1) return Fail(cpu, e, kErrIncorrectHandleState);
            std::string text;
            if (len == ~0u) text = wide ? ReadWideZ(e, headers_va) : ReadAnsiZ(e, headers_va);
            else text = wide ? ReadWideN(e, headers_va, len) : ReadAnsiN(e, headers_va, len);
            if (text.empty()) return Ok(cpu, e);
            if (uint32_t err = AddHeaderLines(rq->req_headers, text, modifiers)) return Fail(cpu, e, err);
            return Ok(cpu, e);
        });
    };
    regAddHeaders("HttpAddRequestHeadersA", false);
    regAddHeaders("HttpAddRequestHeadersW", true);

    // ---- HttpSendRequestA / HttpSendRequestW -----------------------------------------------------------------------
    auto regSend = [&](const char* name, bool wide) {
        reg(name, [st, wide](R& cpu, E& e) {
            Request* rq = st->FindAs<Request>(e.Arg(0), kHandleTypeHttpRequest);
            if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
            const uint64_t headers_va = e.Arg(1);
            const uint32_t headers_len = static_cast<uint32_t>(e.Arg(2));
            const uint64_t optional_va = e.Arg(3);
            const uint32_t optional_len = static_cast<uint32_t>(e.Arg(4));
            Obj* so = st->Find(rq->session_handle);
            Obj* co = st->Find(rq->connect_handle);
            if (!so || !co) return Fail(cpu, e, kErrInvalidHandle);
            Session& ses = static_cast<Session&>(*so);
            Connect& cn = static_cast<Connect&>(*co);

            std::string send_headers;
            bool have_headers = false;
            if (headers_va) {
                if (headers_len == ~0u) send_headers = wide ? ReadWideZ(e, headers_va) : ReadAnsiZ(e, headers_va);
                else send_headers = wide ? ReadWideN(e, headers_va, headers_len) : ReadAnsiN(e, headers_va, headers_len);
                have_headers = true;
            }
            std::vector<uint8_t> body(optional_len);
            if (optional_len) {
                if (!optional_va || !e.ReadMem(optional_va, body.data(), optional_len))
                    return Fail(cpu, e, kErrInvalidParameter);
            }

            rq->state = 0;
            rq->resp_headers.clear(); rq->raw_headers.clear();
            rq->body.clear(); rq->body_pos = 0; rq->raw.clear(); rq->raw_pos = 0; rq->body_eof = false;
            rq->conn.Close();
            rq->redirect_count = 0;
            rq->total_length = optional_len; rq->written = 0;
            AddAutoHeaders(*rq, ses, cn);
            if (have_headers) {
                if (uint32_t herr = AddHeaderLines(rq->req_headers, send_headers, kAddreqAdd | kAddreqReplace))
                    return Fail(cpu, e, herr);
            }

            bool resend_body = true;
            uint32_t err = 0;
            for (;;) {
                err = OpenConnection(*rq, ses, cn, e);
                if (err) break;
                const std::string wire = BuildWireRequest(*rq);
                if (!Notify(e, *rq, kStatusSendingRequest, nullptr, 0)) return false;
                uint32_t serr = 0;
                if (rq->conn.Send(wire.data(), wire.size(), serr) < 0) { err = serr; break; }
                if (resend_body && !body.empty()) {
                    if (rq->conn.Send(body.data(), body.size(), serr) < 0) { err = serr; break; }
                    rq->written = body.size();
                }
                rq->state = 1;
                const uint32_t sent = static_cast<uint32_t>(wire.size() + (resend_body ? body.size() : 0));
                if (!NotifyU32(e, *rq, kStatusRequestSent, sent)) return false;

                if (!Notify(e, *rq, kStatusReceivingResponse, nullptr, 0)) return false;
                uint32_t reply_len = 0;
                err = ReadReply(*rq, reply_len);
                if (!NotifyU32(e, *rq, kStatusResponseReceived, reply_len)) return false;
                if (err) break;

                const int status = rq->status;
                const bool is_redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
                if (!is_redirect || (rq->flags & kFlagNoAutoRedirect)) { rq->state = 2; break; }
                if (++rq->redirect_count > rq->max_redirects) { err = kErrRedirectFailed; break; }
                const int li = FindHeader(rq->resp_headers, "Location");
                if (li < 0) { rq->state = 2; break; }
                const std::string location = Trim(rq->resp_headers[li].value);
                if (!NotifyWide(e, *rq, kStatusRedirect, location)) return false;

                // Resolve the (possibly relative) redirect target.
                std::string new_server = cn.server;
                uint16_t new_port = cn.port;
                bool new_secure = (rq->flags & kFlagSecure) != 0;
                std::string new_path;
                bool absolute = false;
                {
                    std::u16string wloc;
                    for (char c : location) wloc.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
                    UrlPartsT<char16_t> p;
                    if (CrackParse(wloc, p) == 0) {
                        absolute = true;
                        new_secure = p.scheme == kSchemeHttps;
                        new_server = WideToUtf8(wloc.substr(p.host_off, p.host_len));
                        new_port = p.port;
                        new_path = WideToUtf8(wloc.substr(p.path_off, p.path_len)) + WideToUtf8(wloc.substr(p.extra_off, p.extra_len));
                        if (new_path.empty()) new_path = "/";
                    }
                }
                if (!absolute) {
                    if (!location.empty() && location[0] == '/') {
                        new_path = location;
                    } else {
                        const size_t slash = rq->path.rfind('/');
                        new_path = rq->path.substr(0, slash == std::string::npos ? 0 : slash + 1) + location;
                    }
                }
                if (new_secure) rq->flags |= kFlagSecure; else rq->flags &= ~kFlagSecure;
                cn.server = new_server; cn.port = new_port;
                rq->path = new_path;
                if (status != 307 && status != 308 && rq->verb == "POST") {
                    rq->verb = "GET"; rq->total_length = 0;
                    resend_body = false;
                    RemoveHeader(rq->req_headers, "Content-Length");
                    RemoveHeader(rq->req_headers, "Transfer-Encoding");
                }
                std::string host = new_server;
                const uint16_t dp = new_secure ? kDefaultHttpsPort : kDefaultHttpPort;
                if (new_port && new_port != dp) host += ":" + std::to_string(new_port);
                ProcessHeader(rq->req_headers, "Host", host, kAddreqAdd | kAddreqReplace);
                rq->conn.Close(); // no pooling: every hop gets a fresh socket (same host included)
                rq->state = 0;
            }
            if (err) { rq->state = 0; rq->conn.Close(); return Fail(cpu, e, err); }
            return Ok(cpu, e);
        });
    };
    regSend("HttpSendRequestA", false);
    regSend("HttpSendRequestW", true);

    // ---- HttpQueryInfoA / HttpQueryInfoW ---------------------------------------------------------------------------
    auto regQueryInfo = [&](const char* name, bool wide) {
        reg(name, [st, wide](R& cpu, E& e) {
            Request* rq = st->FindAs<Request>(e.Arg(0), kHandleTypeHttpRequest);
            if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
            const uint32_t level = static_cast<uint32_t>(e.Arg(1));
            const uint64_t buf_va = e.Arg(2);
            const uint64_t len_va = e.Arg(3);
            const uint64_t index_va = e.Arg(4);
            if (!len_va) return Fail(cpu, e, kErrInvalidParameter);
            uint32_t buflen = 0; e.ReadU32(len_va, buflen);
            uint32_t index = 0; if (index_va) e.ReadU32(index_va, index);
            const bool request_only = (level & kQueryFlagRequestHeaders) != 0;
            const uint32_t attr = level & ~(kQueryFlagRequestHeaders | kQueryFlagSystemTime |
                                            kQueryFlagNumber | kQueryFlagCoalesce);
            if (!request_only && rq->state < 2) return Fail(cpu, e, kErrIncorrectHandleState);

            // HTTP_QUERY_CUSTOM: the header name sits in the caller's buffer on input.
            std::string custom_name;
            if (attr == kQueryCustom && buf_va) {
                custom_name = wide ? ReadWideZ(e, buf_va) : ReadAnsiZ(e, buf_va);
            }

            std::string text;
            bool have = false;
            auto header_value = [&](const std::string& hname) -> bool {
                const std::vector<Header>& hs = request_only ? rq->req_headers : rq->resp_headers;
                const int idx = FindHeader(hs, hname, static_cast<int>(index));
                if (idx < 0) return false;
                text = hs[idx].value;
                return true;
            };
            if (attr == kQueryCustom) {
                if (custom_name.empty()) return Fail(cpu, e, kErrInvalidParameter);
                have = header_value(custom_name);
            } else if (attr == kQueryRawHeaders || attr == kQueryRawHeadersCrlf) {
                std::string block;
                if (request_only) {
                    block = rq->verb + " " + rq->path + " " + rq->version + "\r\n";
                    for (const Header& h : rq->req_headers) block += h.name + ": " + h.value + "\r\n";
                    block += "\r\n";
                } else block = rq->raw_headers;
                if (attr == kQueryRawHeadersCrlf) { text = block; have = true; }
                else {
                    std::string nul;
                    for (char c : block) if (c != '\r') nul.push_back(c == '\n' ? '\0' : c);
                    if (!nul.empty() && nul.back() == '\0') nul.pop_back();
                    text = nul; have = true;
                }
            } else if (attr == kQueryVersion) {
                text = rq->state >= 2 ? rq->resp_version : rq->version; have = true;
            } else if (attr == kQueryStatusText) {
                text = rq->status_text; have = true;
            } else if (attr == kQueryRequestMethod) {
                text = rq->verb; have = true;
            } else if (attr == kQueryStatusCode) {
                text = std::to_string(rq->status); have = true;
            } else {
                const char* aname = AttributeName(attr);
                if (!aname) return Fail(cpu, e, kErrInvalidParameter);
                have = header_value(aname);
            }
            if (!have) return Fail(cpu, e, kErrHeaderNotFound);

            uint32_t err = 0;
            if (level & kQueryFlagNumber) {
                const uint32_t number = static_cast<uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
                if (!buf_va || buflen < 4) { buflen = 4; err = kErrInsufficientBuffer; }
                else { e.WriteU32(buf_va, number); buflen = 4; }
            } else if (level & kQueryFlagSystemTime) {
                return Fail(cpu, e, kErrInvalidQueryRequest);
            } else if (wide) {
                const std::u16string w = Utf8ToWide(text);
                const uint32_t need = static_cast<uint32_t>((w.size() + 1) * 2);
                if (!buf_va || buflen < need) { buflen = need; err = kErrInsufficientBuffer; }
                else { WriteWide(e, buf_va, w); buflen = static_cast<uint32_t>(w.size() * 2); }
            } else {
                const uint32_t need = static_cast<uint32_t>(text.size() + 1);
                if (!buf_va || buflen < need) { buflen = need; err = kErrInsufficientBuffer; }
                else { WriteAnsi(e, buf_va, text); buflen = static_cast<uint32_t>(text.size()); }
            }
            e.WriteU32(len_va, buflen);
            if (err) return Fail(cpu, e, err);
            if (index_va) e.WriteU32(index_va, index + 1);
            return Ok(cpu, e);
        });
    };
    regQueryInfo("HttpQueryInfoA", false);
    regQueryInfo("HttpQueryInfoW", true);

    // ---- InternetReadFile ------------------------------------------------------------------------------------------
    reg("InternetReadFile", [st](R& cpu, E& e) {
        Request* rq = st->FindAs<Request>(e.Arg(0), kHandleTypeHttpRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        const uint64_t buf_va = e.Arg(1);
        const uint32_t to_read = static_cast<uint32_t>(e.Arg(2));
        const uint64_t read_va = e.Arg(3);
        if (!read_va) return Fail(cpu, e, kErrInvalidParameter);
        if (to_read && !buf_va) return Fail(cpu, e, kErrInvalidParameter);
        if (rq->state < 2) return Fail(cpu, e, kErrIncorrectHandleState);
        uint32_t total = 0, err = 0;
        while (total < to_read) {
            if (rq->body_pos >= rq->body.size()) {
                if (rq->body_eof) break;
                const int r = FillBody(*rq, err);
                if (r < 0) return Fail(cpu, e, err);
                if (r == 0) break;
            }
            const uint32_t n = std::min<uint32_t>(to_read - total, static_cast<uint32_t>(rq->body.size() - rq->body_pos));
            if (buf_va) e.WriteMem(buf_va + total, rq->body.data() + rq->body_pos, n);
            rq->body_pos += n; total += n;
        }
        e.WriteU32(read_va, total);
        if (rq->body_eof && rq->body_pos >= rq->body.size()) rq->conn.Close(); // no pooling: release at end of body
        return Ok(cpu, e);
    });

    // ---- InternetQueryDataAvailable ---------------------------------------------------------------------------------
    reg("InternetQueryDataAvailable", [st](R& cpu, E& e) {
        Request* rq = st->FindAs<Request>(e.Arg(0), kHandleTypeHttpRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        const uint64_t avail_va = e.Arg(1);
        if (!avail_va) return Fail(cpu, e, kErrInvalidParameter);
        if (rq->state < 2) return Fail(cpu, e, kErrIncorrectHandleState);
        uint32_t count = 0, err = 0;
        if (rq->body_pos < rq->body.size()) count = static_cast<uint32_t>(rq->body.size() - rq->body_pos);
        else if (!rq->body_eof && rq->framing != Framing::kNone) {
            const int r = FillBody(*rq, err);
            if (r < 0) return Fail(cpu, e, err);
            count = static_cast<uint32_t>(rq->body.size() - rq->body_pos);
        }
        e.WriteU32(avail_va, count);
        return Ok(cpu, e);
    });

    // ---- InternetWriteFile -------------------------------------------------------------------------------------------
    reg("InternetWriteFile", [st](R& cpu, E& e) {
        Request* rq = st->FindAs<Request>(e.Arg(0), kHandleTypeHttpRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        const uint64_t buf_va = e.Arg(1);
        const uint32_t to_write = static_cast<uint32_t>(e.Arg(2));
        const uint64_t written_va = e.Arg(3);
        if (!written_va) return Fail(cpu, e, kErrInvalidParameter);
        if (to_write && !buf_va) return Fail(cpu, e, kErrInvalidParameter);
        if (rq->state != 1 || !rq->conn.Valid()) return Fail(cpu, e, kErrIncorrectHandleState);
        std::vector<uint8_t> buf(to_write);
        if (to_write && !e.ReadMem(buf_va, buf.data(), to_write)) return Fail(cpu, e, kErrInvalidParameter);
        uint32_t err = 0;
        const int n = rq->conn.Send(buf.data(), buf.size(), err);
        if (n < 0) return Fail(cpu, e, err);
        rq->written += static_cast<uint64_t>(n);
        e.WriteU32(written_va, static_cast<uint32_t>(n));
        return Ok(cpu, e);
    });

    // ---- InternetQueryOptionA / InternetQueryOptionW -----------------------------------------------------------------
    auto regQueryOption = [&](const char* name, bool wide) {
        reg(name, [st, wide](R& cpu, E& e) {
            Obj* o = st->Find(e.Arg(0));
            if (!o) return Fail(cpu, e, kErrInvalidHandle);
            const uint32_t option = static_cast<uint32_t>(e.Arg(1));
            const uint64_t buf_va = e.Arg(2);
            const uint64_t buflen_va = e.Arg(3);
            if (!buflen_va) return Fail(cpu, e, kErrInvalidParameter);
            uint32_t buflen = 0; e.ReadU32(buflen_va, buflen);
            auto out32 = [&](uint32_t v) {
                if (!buf_va || buflen < 4) { e.WriteU32(buflen_va, 4); return Fail(cpu, e, kErrInsufficientBuffer); }
                e.WriteU32(buf_va, v); e.WriteU32(buflen_va, 4); return Ok(cpu, e);
            };
            auto out64 = [&](uint64_t v) {
                if (!buf_va || buflen < 8) { e.WriteU32(buflen_va, 8); return Fail(cpu, e, kErrInsufficientBuffer); }
                e.WriteU64(buf_va, v); e.WriteU32(buflen_va, 8); return Ok(cpu, e);
            };
            auto outStr = [&](const std::string& s) {
                if (wide) {
                    const std::u16string w = Utf8ToWide(s);
                    const uint32_t need = static_cast<uint32_t>((w.size() + 1) * 2);
                    if (!buf_va || buflen < need) { e.WriteU32(buflen_va, need); return Fail(cpu, e, kErrInsufficientBuffer); }
                    WriteWide(e, buf_va, w); e.WriteU32(buflen_va, static_cast<uint32_t>(w.size() * 2)); return Ok(cpu, e);
                }
                const uint32_t need = static_cast<uint32_t>(s.size() + 1);
                if (!buf_va || buflen < need) { e.WriteU32(buflen_va, need); return Fail(cpu, e, kErrInsufficientBuffer); }
                WriteAnsi(e, buf_va, s); e.WriteU32(buflen_va, static_cast<uint32_t>(s.size())); return Ok(cpu, e);
            };
            Session* ses = o->type == kHandleTypeInternet ? static_cast<Session*>(o) : nullptr;
            Request* rq = o->type == kHandleTypeHttpRequest ? static_cast<Request*>(o) : nullptr;
            switch (option) {
                case kOptionContextValue: return out64(o->context);
                case kOptionCallback: return out64(o->callback);
                case kOptionHandleType: {
                    uint32_t ht = kHandleTypeInternet;
                    if (o->type == kHandleTypeConnectHttp) ht = kHandleTypeConnectHttp;
                    else if (o->type == kHandleTypeHttpRequest) ht = kHandleTypeHttpRequest;
                    return out32(ht);
                }
                case kOptionParentHandle: return out64(o->parent);
                case kOptionConnectTimeout: case kOptionSendTimeout: case kOptionReceiveTimeout:
                case kOptionDataSendTimeout: case kOptionDataReceiveTimeout: {
                    uint32_t v = 0;
                    const Session* s = ses;
                    if (!s && rq) s = static_cast<Session*>(st->Find(rq->session_handle));
                    if (!s) {
                        Obj* ps = st->Find(o->parent);
                        if (ps && ps->type == kHandleTypeInternet) s = static_cast<Session*>(ps);
                    }
                    if (s) {
                        if (option == kOptionConnectTimeout) v = s->connect_timeout;
                        else if (option == kOptionSendTimeout) v = s->send_timeout;
                        else if (option == kOptionReceiveTimeout) v = s->receive_timeout;
                        else if (option == kOptionDataSendTimeout) v = s->data_send_timeout;
                        else v = s->data_receive_timeout;
                    }
                    return out32(v);
                }
                case kOptionConnectRetries: {
                    const Session* s = ses ? ses : (rq ? static_cast<Session*>(st->Find(rq->session_handle)) : nullptr);
                    return out32(s ? s->connect_retries : 0);
                }
                case kOptionConnectBackoff: {
                    const Session* s = ses ? ses : (rq ? static_cast<Session*>(st->Find(rq->session_handle)) : nullptr);
                    return out32(s ? s->connect_backoff : 0);
                }
                case kOptionUserAgent: {
                    const Session* s = ses ? ses : (rq ? static_cast<Session*>(st->Find(rq->session_handle)) : nullptr);
                    if (!s) return Fail(cpu, e, kErrInvalidOption);
                    return outStr(s->agent);
                }
                case kOptionUrl: {
                    if (!rq) return Fail(cpu, e, kErrInvalidOption);
                    Obj* co = st->Find(rq->connect_handle);
                    if (!co) return Fail(cpu, e, kErrInvalidHandle);
                    Connect& cn = static_cast<Connect&>(*co);
                    const bool secure = (rq->flags & kFlagSecure) != 0;
                    std::string url = std::string(secure ? "https://" : "http://") + cn.server;
                    const uint16_t dp = secure ? kDefaultHttpsPort : kDefaultHttpPort;
                    if (cn.port && cn.port != dp) url += ":" + std::to_string(cn.port);
                    url += rq->path;
                    return outStr(url);
                }
                case kOptionSecurityFlags: {
                    if (!rq) return Fail(cpu, e, kErrInvalidOption);
                    uint32_t f = rq->security_flags;
                    if (rq->conn.ssl) f |= kSecurityFlagSecure | kSecurityFlagStrengthStrong;
                    return out32(f);
                }
                case kOptionSecurityKeyBitness: return out32(rq && rq->conn.ssl ? 128 : 0);
                case kOptionVersion: {
                    const Session* s = ses ? ses : (rq ? static_cast<Session*>(st->Find(rq->session_handle)) : nullptr);
                    if (!buf_va || buflen < 8) { e.WriteU32(buflen_va, 8); return Fail(cpu, e, kErrInsufficientBuffer); }
                    e.WriteU32(buf_va, s ? s->version_major : 4);
                    e.WriteU32(buf_va + 4, s ? s->version_minor : 0);
                    e.WriteU32(buflen_va, 8);
                    return Ok(cpu, e);
                }
                case kOptionHttpVersion: {
                    const Session* s = ses ? ses : (rq ? static_cast<Session*>(st->Find(rq->session_handle)) : nullptr);
                    if (!buf_va || buflen < 8) { e.WriteU32(buflen_va, 8); return Fail(cpu, e, kErrInsufficientBuffer); }
                    e.WriteU32(buf_va, s ? s->http_major : 1);
                    e.WriteU32(buf_va + 4, s ? s->http_minor : 1);
                    e.WriteU32(buflen_va, 8);
                    return Ok(cpu, e);
                }
                case kOptionCodepage: {
                    const Session* s = ses ? ses : (rq ? static_cast<Session*>(st->Find(rq->session_handle)) : nullptr);
                    return out32(s ? s->codepage : 1252);
                }
                case kOptionKeepConnection: return out32(1);
                case kOptionRequestFlags: return out32(0);
                case kOptionOfflineMode: return out32(0);
                default: return Fail(cpu, e, kErrInvalidOption);
            }
        });
    };
    regQueryOption("InternetQueryOptionA", false);
    regQueryOption("InternetQueryOptionW", true);

    // ---- InternetSetOptionA / InternetSetOptionW ---------------------------------------------------------------------
    auto regSetOption = [&](const char* name, bool wide) {
        reg(name, [st, wide](R& cpu, E& e) {
            Obj* o = st->Find(e.Arg(0));
            if (!o) return Fail(cpu, e, kErrInvalidHandle);
            const uint32_t option = static_cast<uint32_t>(e.Arg(1));
            const uint64_t buf_va = e.Arg(2);
            const uint32_t buflen = static_cast<uint32_t>(e.Arg(3));
            if (!buf_va && buflen) return Fail(cpu, e, kErrInvalidParameter);
            auto rd32 = [&](uint32_t& v) { return buf_va && buflen >= 4 && e.ReadU32(buf_va, v); };
            uint32_t v = 0;
            switch (option) {
                case kOptionContextValue: {
                    if (!buf_va || buflen < 8) return Fail(cpu, e, kErrBadOptionLength);
                    uint64_t ctx = 0; e.ReadU64(buf_va, ctx); o->context = ctx;
                    return Ok(cpu, e);
                }
                case kOptionCallback: {
                    if (!buf_va || buflen < 8) return Fail(cpu, e, kErrBadOptionLength);
                    uint64_t cb = 0; e.ReadU64(buf_va, cb); o->callback = cb;
                    return Ok(cpu, e);
                }
                case kOptionConnectTimeout: case kOptionSendTimeout: case kOptionReceiveTimeout:
                case kOptionDataSendTimeout: case kOptionDataReceiveTimeout: {
                    if (!rd32(v)) return Fail(cpu, e, kErrBadOptionLength);
                    if (o->type == kHandleTypeInternet) {
                        Session& s = static_cast<Session&>(*o);
                        if (option == kOptionConnectTimeout) s.connect_timeout = v;
                        else if (option == kOptionSendTimeout) s.send_timeout = v;
                        else if (option == kOptionReceiveTimeout) s.receive_timeout = v;
                        else if (option == kOptionDataSendTimeout) s.data_send_timeout = v;
                        else s.data_receive_timeout = v;
                    } else if (o->type == kHandleTypeHttpRequest) {
                        Request& r = static_cast<Request&>(*o);
                        if (option == kOptionSendTimeout || option == kOptionDataSendTimeout) r.send_timeout = v;
                        else if (option == kOptionReceiveTimeout || option == kOptionDataReceiveTimeout) r.receive_timeout = v;
                        if (r.conn.Valid()) r.conn.SetTimeouts(r.send_timeout, r.receive_timeout);
                    } else return Fail(cpu, e, kErrIncorrectHandleType);
                    return Ok(cpu, e);
                }
                case kOptionConnectRetries: case kOptionConnectBackoff: case kOptionCodepage: {
                    if (o->type != kHandleTypeInternet) return Fail(cpu, e, kErrIncorrectHandleType);
                    if (!rd32(v)) return Fail(cpu, e, kErrBadOptionLength);
                    Session& s = static_cast<Session&>(*o);
                    if (option == kOptionConnectRetries) s.connect_retries = v;
                    else if (option == kOptionConnectBackoff) s.connect_backoff = v;
                    else s.codepage = v;
                    return Ok(cpu, e);
                }
                case kOptionSecurityFlags: {
                    if (o->type != kHandleTypeHttpRequest) return Fail(cpu, e, kErrIncorrectHandleType);
                    if (!rd32(v)) return Fail(cpu, e, kErrBadOptionLength);
                    constexpr uint32_t kAccepted = kSecurityFlagIgnoreRevocation | kSecurityFlagIgnoreUnknownCa |
                                                   kSecurityFlagIgnoreCertWrongUsage |
                                                   kSecurityFlagIgnoreCertCnInvalid | kSecurityFlagIgnoreCertDateInvalid |
                                                   0x4000 | 0x8000;
                    if (v & ~kAccepted) return Fail(cpu, e, kErrInvalidParameter);
                    static_cast<Request&>(*o).security_flags = v;
                    return Ok(cpu, e);
                }
                case kOptionUserAgent: {
                    if (o->type != kHandleTypeInternet) return Fail(cpu, e, kErrIncorrectHandleType);
                    std::string s;
                    if (!buf_va) s.clear();
                    else if (wide) {
                        if (buflen == 0) s = ReadWideZ(e, buf_va);
                        else {
                            std::u16string w = ReadN<char16_t>(e, buf_va, buflen / 2);
                            while (!w.empty() && w.back() == 0) w.pop_back();
                            s = WideToUtf8(w);
                        }
                    } else {
                        if (buflen == 0) s = ReadAnsiZ(e, buf_va);
                        else { s = ReadAnsiN(e, buf_va, buflen); while (!s.empty() && s.back() == '\0') s.pop_back(); }
                    }
                    static_cast<Session&>(*o).agent = s;
                    return Ok(cpu, e);
                }
                case kOptionHttpVersion: {
                    Session* s = o->type == kHandleTypeInternet ? static_cast<Session*>(o)
                                : (o->type == kHandleTypeHttpRequest ? static_cast<Session*>(st->Find(static_cast<Request&>(*o).session_handle)) : nullptr);
                    if (!s) return Fail(cpu, e, kErrIncorrectHandleType);
                    if (!buf_va || buflen < 8) return Fail(cpu, e, kErrBadOptionLength);
                    uint32_t major = 0, minor = 0;
                    e.ReadU32(buf_va, major); e.ReadU32(buf_va + 4, minor);
                    s->http_major = major; s->http_minor = minor;
                    return Ok(cpu, e);
                }
                case kOptionProxy: case kOptionRefresh: case kOptionSettingsChanged: case kOptionOfflineMode:
                case kOptionDisableAutodial: case kOptionKeepConnection:
                    return Ok(cpu, e); // accepted, inert on the direct-connection Mac path
                default:
                    return Fail(cpu, e, kErrInvalidOption);
            }
        });
    };
    regSetOption("InternetSetOptionA", false);
    regSetOption("InternetSetOptionW", true);

    // ---- InternetSetStatusCallbackA / InternetSetStatusCallbackW ----------------------------------------------------
    auto regSetCallback = [&](const char* name) {
        reg(name, [st](R& cpu, E& e) {
            Obj* o = st->Find(e.Arg(0));
            if (!o) { SetErr(e, kErrInvalidHandle); Ret(cpu, kInvalidStatusCallback); return true; }
            const uint64_t prev = o->callback;
            o->callback = e.Arg(1);
            SetErr(e, 0);
            Ret(cpu, prev);
            return true;
        });
    };
    regSetCallback("InternetSetStatusCallbackA");
    regSetCallback("InternetSetStatusCallbackW");

    // ---- InternetCrackUrlA / InternetCrackUrlW ----------------------------------------------------------------------
    reg("InternetCrackUrlA", [st](R& cpu, E& e) { (void)st; return CrackUrlHandler<char>(cpu, e); });
    reg("InternetCrackUrlW", [st](R& cpu, E& e) { (void)st; return CrackUrlHandler<char16_t>(cpu, e); });

    // ---- InternetCloseHandle ----------------------------------------------------------------------------------------
    reg("InternetCloseHandle", [st](R& cpu, E& e) {
        const uint64_t h = e.Arg(0);
        Obj* o = st->Find(h);
        if (!o) return Fail(cpu, e, kErrInvalidHandle);
        NotifyU64(e, *o, kStatusHandleClosing, h);
        if (o->type == kHandleTypeHttpRequest) {
            Request& rq = static_cast<Request&>(*o);
            if (rq.conn.Valid()) {
                Notify(e, *o, kStatusClosingConnection, nullptr, 0);
                rq.conn.Close();
                Notify(e, *o, kStatusConnectionClosed, nullptr, 0);
            }
        }
        // Close descendants first (a session closes its connects and their requests).
        std::vector<uint64_t> doomed;
        for (auto& [hh, obj] : st->objs) {
            if (obj->parent == h) doomed.push_back(hh);
        }
        for (uint64_t dh : doomed) {
            Obj* d = st->Find(dh);
            if (!d) continue;
            std::vector<uint64_t> grand;
            for (auto& [hh, obj] : st->objs) if (obj->parent == dh) grand.push_back(hh);
            for (uint64_t gh : grand) st->objs.erase(gh);
            st->objs.erase(dh);
        }
        st->objs.erase(h);
        return Ok(cpu, e);
    });
}

} // namespace macky
