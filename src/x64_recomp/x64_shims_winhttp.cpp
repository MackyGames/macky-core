// winhttp.dll shims for PE32+ guests over BSD sockets + HTTP/1.1, HTTPS via Security.framework SecureTransport
// (see the header for the covered imports and the documented Mac deviations). Semantics follow the WinHTTP
// documentation and Wine's dlls/winhttp (request.c / session.c / url.c / net.c), studied as the reference.

#include "macky/x64_recomp/x64_shims_winhttp.hpp"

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
#include <cwctype>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <atomic>
#include <string>
#include <vector>

#pragma clang diagnostic ignored "-Wdeprecated-declarations" // SecureTransport is deprecated but still the linked TLS path

namespace macky {

namespace {

using namespace winhttp;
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
int32_t I32(uint64_t v) { return static_cast<int32_t>(static_cast<uint32_t>(v)); }

// ------------------------------------------------------------------------------------------------------------------
// Text: guest UTF-16 <-> host UTF-8 (the same conversions crypt32 uses)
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

// Reads a null-terminated UTF-16 guest string (va == 0 -> "").
std::string ReadWideZ(E& e, uint64_t va, size_t max_chars = 8192) {
    if (!va) return {};
    std::u16string w;
    for (size_t i = 0; i < max_chars; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2)) break;
        if (!c) break;
        w.push_back(static_cast<char16_t>(c));
    }
    return WideToUtf8(w);
}

// Reads exactly `chars` UTF-16 code units (no null needed).
std::u16string ReadWideN(E& e, uint64_t va, size_t chars) {
    std::u16string w(chars, 0);
    if (chars && va) e.ReadMem(va, w.data(), chars * 2);
    return w;
}

bool WriteWide(E& e, uint64_t va, const std::u16string& w) {
    if (!va) return false;
    if (!w.empty() && !e.WriteMem(va, w.data(), w.size() * 2)) return false;
    const uint16_t z = 0;
    return e.WriteMem(va + w.size() * 2, &z, 2);
}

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

// Removes every header with that name (the redirect path drops a body it no longer sends).
void RemoveHeader(std::vector<Header>& hs, const std::string& name) {
    hs.erase(std::remove_if(hs.begin(), hs.end(), [&](const Header& h) { return IEquals(h.name, name); }), hs.end());
}

// Parses "Name: value" lines (CRLF separated) and applies the modifiers. Returns the first error.
uint32_t AddHeaderLines(std::vector<Header>& hs, const std::u16string& text, uint32_t flags) {
    const std::string s = WideToUtf8(text);
    size_t pos = 0;
    while (pos < s.size()) {
        size_t eol = s.find_first_of("\r\n", pos);
        if (eol == std::string::npos) eol = s.size();
        std::string line = s.substr(pos, eol - pos);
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

// Secure Transport I/O callbacks. They must move the whole length asked for: a short read returned
// as noErr makes SSLHandshake fail with -50 (paramErr) as soon as a TLS record arrives in more than
// one TCP segment, which is every real server certificate chain. A timeout (EAGAIN on the blocking
// socket with SO_RCVTIMEO/SO_SNDTIMEO) is reported as errSSLWouldBlock with the partial count, as the
// API expects, and becomes ERROR_WINHTTP_TIMEOUT.
OSStatus TlsRead(SSLConnectionRef conn, void* data, size_t* len) {
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(conn));
    const size_t want = *len;
    size_t got = 0;
    while (got < want) {
        const ssize_t n = ::recv(fd, static_cast<char*>(data) + got, want - got, 0);
        if (n > 0) { got += static_cast<size_t>(n); continue; }
        *len = got;
        if (n == 0) return errSSLClosedGraceful;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return errSSLWouldBlock;
        return errSSLClosedAbort;
    }
    *len = got;
    return noErr;
}

OSStatus TlsWrite(SSLConnectionRef conn, const void* data, size_t* len) {
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(conn));
    const size_t want = *len;
    size_t sent = 0;
    while (sent < want) {
        const ssize_t n = ::send(fd, static_cast<const char*>(data) + sent, want - sent, 0);
        if (n > 0) { sent += static_cast<size_t>(n); continue; }
        *len = sent;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return errSSLWouldBlock;
        return errSSLClosedAbort;
    }
    *len = sent;
    return noErr;
}

struct Conn {
    int fd = -1;
    SSLContextRef ssl = nullptr;
    std::mutex fd_mu;                 // fd's changes against Abort, which another guest thread calls during a host operation
    std::atomic<bool> aborted{false};

    ~Conn() { Close(); }
    Conn() = default;
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;

    void Close() {
        if (ssl) { SSLClose(ssl); CFRelease(ssl); ssl = nullptr; }
        std::lock_guard<std::mutex> lk(fd_mu);
        if (fd >= 0) { ::close(fd); fd = -1; }
    }
    void Open(int f) {
        std::lock_guard<std::mutex> lk(fd_mu);
        fd = f;
    }
    // Ends the blocking call in progress on it.
    void Abort() {
        std::lock_guard<std::mutex> lk(fd_mu);
        aborted = true;
        if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
    }
    bool Valid() const { return fd >= 0; }

    void SetTimeouts(uint32_t send_ms, uint32_t recv_ms) {
        if (fd < 0) return;
        struct timeval sv { send_ms / 1000, static_cast<suseconds_t>((send_ms % 1000) * 1000) };
        struct timeval rv { recv_ms / 1000, static_cast<suseconds_t>((recv_ms % 1000) * 1000) };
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
                if (done == 0) { err = (st == errSSLWouldBlock) ? kErrTimeout : kErrConnectionError; return -1; }
            } else {
                const ssize_t r = ::send(fd, q + off, n - off, 0);
                if (r < 0) {
                    if (errno == EINTR) continue;
                    err = (errno == EAGAIN || errno == EWOULDBLOCK) ? kErrTimeout : kErrConnectionError;
                    return -1;
                }
                if (r == 0) { err = kErrConnectionError; return -1; }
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
                err = kErrConnectionError;
                return -1;
            }
            const ssize_t r = ::recv(fd, p, n, 0);
            if (r < 0) {
                if (errno == EINTR) continue;
                err = (errno == EAGAIN || errno == EWOULDBLOCK) ? kErrTimeout : kErrConnectionError;
                return -1;
            }
            return static_cast<int>(r);
        }
    }
};

// SecTrust evaluation; any IGNORE flag accepts any failure (coarse, documented in the header).
bool TrustOk(SSLContextRef ssl, uint32_t security_flags) {
    SecTrustRef trust = nullptr;
    if (SSLCopyPeerTrust(ssl, &trust) != errSecSuccess || !trust) return false;
    CFErrorRef err = nullptr;
    const bool ok = SecTrustEvaluateWithError(trust, &err);
    if (err) CFRelease(err);
    CFRelease(trust);
    if (ok) return true;
    constexpr uint32_t kIgnore = kSecurityFlagIgnoreUnknownCa | kSecurityFlagIgnoreCertWrongUsage |
                                 kSecurityFlagIgnoreCertCnInvalid | kSecurityFlagIgnoreCertDateInvalid;
    return (security_flags & kIgnore) != 0;
}

// ------------------------------------------------------------------------------------------------------------------
// Objects and state
// ------------------------------------------------------------------------------------------------------------------

struct State;

struct Obj {
    State* owner = nullptr; // for completions delivered after the call that queued them
    uint64_t handle = 0, parent = 0;
    uint32_t type = 0;
    uint64_t context = 0, callback = 0;
    uint32_t notify_mask = 0, flags = 0;
    uint32_t redirect_policy = kRedirectPolicyDisallowHttpsToHttp, disable_flags = 0;
    virtual ~Obj() = default;
};

struct Session : Obj {
    std::string agent, proxy, bypass;
    uint32_t access = kAccessTypeNoProxy;
    uint32_t resolve_timeout = 0, connect_timeout = 60000, send_timeout = 30000, receive_timeout = 30000,
             receive_response_timeout = ~0u;
    uint32_t secure_protocols = kSecureProtocolTls12 | kSecureProtocolTls13;
};

struct Connect : Obj {
    std::string server;
    uint16_t port = 0;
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
    uint32_t resolve_timeout = 0, connect_timeout = 60000, send_timeout = 30000, receive_timeout = 30000,
             receive_response_timeout = ~0u;
    uint32_t security_flags = 0;
    uint32_t max_redirects = 10, redirect_count = 0;
    int state = 0;                // 0 created, 1 sent, 2 response received
    uint64_t total_length = 0, written = 0;

    Conn conn;
    Framing framing = Framing::kNone;
    uint64_t content_length = 0, decoded_total = 0;
    bool body_eof = false;
    std::vector<uint8_t> raw; size_t raw_pos = 0;   // socket bytes not yet decoded
    std::vector<uint8_t> body; size_t body_pos = 0; // decoded bytes ready for ReadData
    ChunkState chunk_state = ChunkState::kSizeLine;
    uint64_t chunk_remaining = 0;

    // A call is in HostIo: the request belongs to its host thread, other guest threads run and may close the handle.
    bool busy = false, close_pending = false;
};

struct State {
    std::mutex mu;
    std::map<uint64_t, std::shared_ptr<Obj>> objs;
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
    template <typename T> std::shared_ptr<T> Share(uint64_t h, uint32_t type) {
        auto it = objs.find(h);
        return it != objs.end() && it->second->type == type ? std::static_pointer_cast<T>(it->second) : nullptr;
    }
};

// ------------------------------------------------------------------------------------------------------------------
// Status callbacks (info lives in a temporary guest block; the call runs on the guest thread)
// ------------------------------------------------------------------------------------------------------------------

// Async completions (SENDREQUEST_COMPLETE, HEADERS_AVAILABLE, DATA_AVAILABLE, READ_COMPLETE,
// WRITE_COMPLETE, REQUEST_ERROR) for a call made from inside a status callback are queued and delivered
// once that callback has returned, as WinHTTP does from its worker thread: a client that issues the next
// WinHttpReadData from its READ_COMPLETE handler (PlayFab Party does) otherwise nests one guest call per
// read until CallGuest runs out of depth. Progress notifications stay inline.
struct PendingCompletion {
    State* st = nullptr;
    uint64_t handle = 0;
    uint32_t status = 0, len = 0;
    std::vector<uint8_t> info; // copied into a temporary guest block at delivery
    uint64_t guest_info = 0;   // or a guest pointer passed as is (READ_COMPLETE: the caller's buffer)
    std::shared_ptr<Obj> closed; // HANDLE_CLOSING: the handle is already out of the table, this keeps the object
};
thread_local int tl_callback_depth = 0;
thread_local bool tl_draining = false;
thread_local std::deque<PendingCompletion> tl_pending;

bool DrainCompletions(E& e);

bool Deliver(E& e, Obj& o, uint32_t status, const void* info, uint32_t len, uint64_t guest_info) {
    uint64_t buf = guest_info, tmp = 0;
    if (!buf && info && len) {
        tmp = buf = e.HeapAlloc(len, true);
        if (buf) e.WriteMem(buf, info, len);
    }
    ++tl_callback_depth;
    e.CallGuest(o.callback, {o.handle, o.context, status, buf, len});
    --tl_callback_depth;
    if (tmp) e.HeapFree(tmp);
    if (e.GuestCallFailed()) return false;
    return tl_callback_depth == 0 && !tl_draining ? DrainCompletions(e) : true;
}

bool DrainCompletions(E& e) {
    tl_draining = true;
    bool ok = true;
    while (ok && !tl_pending.empty()) {
        PendingCompletion p = std::move(tl_pending.front());
        tl_pending.pop_front();
        Obj* o = p.closed ? p.closed.get() : p.st ? p.st->Find(p.handle) : nullptr; // a handle closed meanwhile drops its completion
        if (!o || !o->callback || !(o->notify_mask & p.status)) continue;
        ok = Deliver(e, *o, p.status, p.info.data(), p.len, p.guest_info);
    }
    tl_draining = false;
    if (!ok) tl_pending.clear();
    return ok;
}

bool Notify(E& e, Obj& o, uint32_t status, const void* info, uint32_t len) {
    if (!o.callback || !(o.notify_mask & status)) return true;
    return Deliver(e, o, status, info, len, 0);
}

bool Complete(E& e, Obj& o, uint32_t status, const void* info, uint32_t len, uint64_t guest_info = 0) {
    if (!o.callback || !(o.notify_mask & status)) return true;
    if (tl_callback_depth > 0) {
        PendingCompletion p;
        p.st = o.owner; p.handle = o.handle; p.status = status; p.len = len; p.guest_info = guest_info;
        if (!guest_info && info && len) p.info.assign(static_cast<const uint8_t*>(info), static_cast<const uint8_t*>(info) + len);
        tl_pending.push_back(std::move(p));
        return true;
    }
    return Deliver(e, o, status, info, len, guest_info);
}

bool CompleteU32(E& e, Obj& o, uint32_t status, uint32_t v) { return Complete(e, o, status, &v, 4); }

bool NotifyWide(E& e, Obj& o, uint32_t status, const std::string& utf8) {
    std::u16string w = Utf8ToWide(utf8);
    w.push_back(0);
    return Notify(e, o, status, w.data(), static_cast<uint32_t>(w.size() * 2));
}

bool NotifyU32(E& e, Obj& o, uint32_t status, uint32_t v) { return Notify(e, o, status, &v, 4); }
bool NotifyU64(E& e, Obj& o, uint32_t status, uint64_t v) { return Notify(e, o, status, &v, 8); }

// HANDLE_CLOSING is the last notification of a handle and never arrives while another one of the same request is being
// handled (WINHTTP_STATUS_CALLBACK remarks): closed from inside a callback, it is delivered once that callback returns.
// libHttpClient frees the context it registered when it gets it.
bool NotifyClosing(E& e, std::shared_ptr<Obj> o) {
    if (!o->callback || !(o->notify_mask & kCallbackHandleClosing)) return true;
    const uint64_t h = o->handle;
    if (tl_callback_depth == 0) return Deliver(e, *o, kCallbackHandleClosing, &h, 8, 0);
    PendingCompletion p;
    p.handle = h; p.status = kCallbackHandleClosing; p.len = 8;
    p.info.assign(reinterpret_cast<const uint8_t*>(&h), reinterpret_cast<const uint8_t*>(&h) + 8);
    p.closed = std::move(o);
    tl_pending.push_back(std::move(p));
    return true;
}

bool NotifyRequestError(E& e, Obj& o, uint32_t api, uint32_t err) {
    uint8_t buf[kAsyncResultSize] = {};
    std::memcpy(buf, &api, 8); // dwResult is a DWORD_PTR
    std::memcpy(buf + 8, &err, 4);
    return Complete(e, o, kCallbackRequestError, buf, sizeof(buf));
}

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

// Ensures body has unconsumed bytes. Returns 1 data, 0 EOF, -1 error (err set), 2 when !receive and the socket has to be read.
int FillBody(Request& rq, uint32_t& err, bool receive = true) {
    if (rq.body_pos) { rq.body.erase(rq.body.begin(), rq.body.begin() + rq.body_pos); rq.body_pos = 0; }
    if (!rq.body.empty()) return 1;
    if (rq.body_eof || rq.framing == Framing::kNone) return 0;
    for (;;) {
        Decode(rq);
        if (!rq.body.empty()) return 1;
        if (rq.body_eof) return 0;
        if (!receive) return 2;
        const int n = RecvRaw(rq, err);
        if (n < 0) return -1;
        if (n == 0) {
            if (rq.framing == Framing::kChunked && rq.chunk_state != ChunkState::kDone) { err = kErrConnectionError; return -1; }
            rq.body_eof = true;
            return 0;
        }
    }
}

// ------------------------------------------------------------------------------------------------------------------
// Network exchanges off the execution token
// ------------------------------------------------------------------------------------------------------------------

using RequestPtr = std::shared_ptr<Request>;

// Runs one blocking exchange (a WinHTTP error, 0 ok) with RunOnHost: a server takes hundreds of ms to answer, and with the
// token held the whole guest stopped for as long. `work` may only touch the request, which it keeps alive.
uint32_t HostIo(E& e, const RequestPtr& rq, const char* what, std::function<uint32_t(Request&)> work) {
    struct Busy { // the unwind of a killed thread ends the exchange too
        RequestPtr rq;
        bool finished = false;
        explicit Busy(RequestPtr r) : rq(std::move(r)) { rq->busy = true; }
        ~Busy() {
            rq->busy = false;
            if (!finished) rq->conn.Abort();
        }
    } busy(rq);
    const auto err = std::make_shared<uint32_t>(0);
    busy.finished = e.RunOnHost([rq, err, work = std::move(work)] { *err = work(*rq); }, what);
    return !busy.finished || rq->close_pending ? kErrOperationCancelled : *err;
}

// The end of a call that used HostIo: a handle closed meanwhile gets its HANDLE_CLOSING now, after the call's own completion.
bool FinishClose(E& e, const RequestPtr& rq) {
    if (!rq->close_pending) return true;
    rq->close_pending = false;
    return NotifyClosing(e, rq);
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

struct Address { struct sockaddr_storage ss {}; std::string text; };

// IPv4 first, then IPv6, as Wine.
uint32_t Resolve(const std::string& server, uint16_t port, Address& out) {
    struct addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    int gai = ::getaddrinfo(server.c_str(), nullptr, &hints, &res);
    if (gai != 0) {
        hints.ai_family = AF_INET6;
        gai = ::getaddrinfo(server.c_str(), nullptr, &hints, &res);
    }
    if (gai != 0 || !res) return kErrNameNotResolved;
    struct sockaddr_storage& ss = out.ss;
    std::memcpy(&ss, res->ai_addr, std::min<size_t>(res->ai_addrlen, sizeof(ss)));
    if (ss.ss_family == AF_INET) reinterpret_cast<sockaddr_in*>(&ss)->sin_port = htons(port);
    else if (ss.ss_family == AF_INET6) reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port = htons(port);
    out.text = AddrText(ss);
    ::freeaddrinfo(res);
    return 0;
}

// Bounded non-blocking connect + poll, then the TLS handshake.
uint32_t Dial(Request& rq, const std::string& server, bool secure, const struct sockaddr_storage& ss) {
    const int fd = ::socket(ss.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return kErrCannotConnect;
    rq.conn.Open(fd);
    int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&ss), ss.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    uint32_t err = 0;
    if (rc < 0) {
        if (errno == EINPROGRESS) {
            struct pollfd pfd { fd, POLLOUT, 0 };
            const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            int pr = 0;
            while (!rq.conn.aborted && (pr = ::poll(&pfd, 1, 50)) == 0) // shutdown() does not end a pending connect
                if (rq.connect_timeout && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from >= rq.connect_timeout * 1000000ull) break;
            if (pr == 0) err = kErrTimeout;
            else if (pr < 0) err = kErrCannotConnect;
            else {
                int soerr = 0; socklen_t sl = sizeof(soerr);
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                if (soerr) err = kErrCannotConnect;
            }
        } else err = kErrCannotConnect;
    }
    if (err) { rq.conn.Close(); return err; }
    ::fcntl(fd, F_SETFL, flags); // back to blocking
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    rq.conn.SetTimeouts(rq.send_timeout, rq.receive_response_timeout);
    if (!secure) return 0;

    SSLContextRef ssl = SSLCreateContext(kCFAllocatorDefault, kSSLClientSide, kSSLStreamType);
    if (!ssl) { rq.conn.Close(); return kErrInternalError; }
    rq.conn.ssl = ssl; // Close releases it
    SSLSetIOFuncs(ssl, TlsRead, TlsWrite);
    SSLSetConnection(ssl, reinterpret_cast<SSLConnectionRef>(static_cast<intptr_t>(fd)));
    SSLSetPeerDomainName(ssl, server.c_str(), server.size());
    SSLSetProtocolVersionMin(ssl, kTLSProtocol12);
    SSLSetSessionOption(ssl, kSSLSessionOptionBreakOnServerAuth, true);
    for (;;) {
        const OSStatus st = SSLHandshake(ssl);
        if (st == noErr) return 0;
        if (st == errSSLServerAuthCompleted) {
            if (TrustOk(ssl, rq.security_flags)) continue;
            err = kErrSecureFailure;
        } else if (st == errSSLWouldBlock) {
            err = kErrTimeout;
        } else {
            std::fprintf(stderr, "[x64 winhttp] TLS handshake with %s failed: OSStatus %d -> ERROR_WINHTTP_SECURE_CHANNEL_ERROR\n",
                         server.c_str(), static_cast<int>(st));
            err = kErrSecureChannelError;
        }
        rq.conn.Close();
        return err;
    }
}

// Resolves and connects, each off the token, with the progress notifications in between on the guest thread.
uint32_t OpenConnection(const RequestPtr& rp, Connect& cn, E& e) {
    Request& rq = *rp;
    const bool secure = (rq.flags & kFlagSecure) != 0;
    const uint16_t port = cn.port ? cn.port : (secure ? kDefaultHttpsPort : kDefaultHttpPort);
    const std::string server = cn.server;

    if (!NotifyWide(e, rq, kCallbackResolvingName, server)) return kErrInternalError;
    const auto addr = std::make_shared<Address>();
    if (uint32_t err = HostIo(e, rp, "WinHTTP: resolving", [=](Request&) { return Resolve(server, port, *addr); })) return err;
    if (!NotifyWide(e, rq, kCallbackNameResolved, addr->text)) return kErrInternalError;
    if (!NotifyWide(e, rq, kCallbackConnectingToServer, addr->text)) return kErrInternalError;
    if (uint32_t err = HostIo(e, rp, "WinHTTP: connecting", [=](Request& r) { return Dial(r, server, secure, addr->ss); })) {
        if (err == kErrSecureFailure) NotifyU32(e, rq, kCallbackSecureFailure, 0);
        return err;
    }
    if (!NotifyWide(e, rq, kCallbackConnectedToServer, addr->text)) return kErrInternalError;
    return 0;
}

int FillBodyOffToken(E& e, const RequestPtr& rq, uint32_t& err) {
    const int have = FillBody(*rq, err, false);
    if (have != 2) return have;
    const auto got = std::make_shared<int>(-1);
    err = HostIo(e, rq, "WinHTTP: receiving", [got](Request& r) {
        uint32_t rerr = 0;
        *got = FillBody(r, rerr);
        return *got < 0 ? rerr : 0;
    });
    return err ? -1 : *got;
}

// Sends the bytes off the token (a WinHTTP error, 0 ok).
uint32_t SendAll(E& e, const RequestPtr& rq, std::vector<uint8_t> data) {
    return HostIo(e, rq, "WinHTTP: sending", [data = std::move(data)](Request& r) {
        uint32_t err = 0;
        return r.conn.Send(data.data(), data.size(), err) < 0 ? err : 0;
    });
}

// ------------------------------------------------------------------------------------------------------------------
// Request wire format
// ------------------------------------------------------------------------------------------------------------------

bool NeedEscape(char c, uint32_t flags) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (flags & kFlagEscapeDisable) return c == ' ' || u >= 0x80;
    if (u < 0x20 || u == 0x7F || u >= 0x80 || c == ' ') return true;
    if ((flags & kFlagEscapePercent) && c == '%') return true;
    return std::strchr("\"#<>[\\]^`{|}", c) != nullptr;
}

std::string EscapePath(const std::string& path, uint32_t flags) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    // Split off the query so ESCAPE_DISABLE_QUERY can treat it separately.
    const size_t q = path.find('?');
    const std::string base = path.substr(0, q);
    const std::string query = (q == std::string::npos) ? std::string() : path.substr(q);
    const uint32_t qflags = (flags & kFlagEscapeDisableQuery) ? kFlagEscapeDisable : flags;
    auto emit = [&](const std::string& seg, uint32_t f) {
        for (char c : seg) {
            if (c == '\r' || c == '\n') continue;
            if (NeedEscape(c, f)) {
                const unsigned char u = static_cast<unsigned char>(c);
                out.push_back('%'); out.push_back(kHex[u >> 4]); out.push_back(kHex[u & 15]);
            } else out.push_back(c);
        }
    };
    emit(base, flags);
    emit(query, qflags);
    return out;
}

std::string BuildWireRequest(Request& rq) {
    std::string req = rq.verb + " " + EscapePath(rq.path, rq.flags) + " " + rq.version + "\r\n";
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
    if (!(rq.disable_flags & kDisableKeepAlive))
        ProcessHeader(rq.req_headers, "Connection", "Keep-Alive", kAddreqAddIfNew);
    if (rq.flags & kFlagRefresh) {
        ProcessHeader(rq.req_headers, "Pragma", "no-cache", kAddreqAddIfNew);
        ProcessHeader(rq.req_headers, "Cache-Control", "no-cache", kAddreqAddIfNew);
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

// Parses the status line + headers into the request. Returns a WinHTTP error (0 ok).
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
// URL cracking / building (Wine url.c semantics)
// ------------------------------------------------------------------------------------------------------------------

struct UrlParts {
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

// guest URL_COMPONENTS field offsets (x64, pack 8)
constexpr uint64_t kUcSchemePtr = 8, kUcSchemeLen = 16, kUcScheme = 20, kUcHostPtr = 24, kUcHostLen = 32,
                   kUcPort = 36, kUcUserPtr = 40, kUcUserLen = 48, kUcPassPtr = 56, kUcPassLen = 64,
                   kUcPathPtr = 72, kUcPathLen = 80, kUcExtraPtr = 88, kUcExtraLen = 96;

uint32_t CrackUrlImpl(const std::u16string& url, uint32_t flags, UrlParts& p) {
    const size_t colon = url.find(u':');
    if (colon == std::u16string::npos) return kErrInvalidUrl; // Wine: no scheme separator is a malformed URL
    const std::u16string scheme = url.substr(0, colon);
    if (IEquals(WideToUtf8(scheme), "http")) p.scheme = kSchemeHttp;
    else if (IEquals(WideToUtf8(scheme), "https")) p.scheme = kSchemeHttps;
    else return kErrUnrecognizedScheme;
    p.scheme_off = 0; p.scheme_len = colon;
    if (colon + 2 >= url.size() || url[colon + 1] != u'/' || url[colon + 2] != u'/') return kErrInvalidUrl;
    size_t pos = colon + 3;
    if (pos >= url.size()) return kErrInvalidUrl;

    const size_t path_start = url.find(u'/', pos);
    const size_t authority_end = (path_start == std::u16string::npos) ? url.size() : path_start;
    // userinfo (only if '@' appears before any '/')
    const size_t at = url.find(u'@', pos);
    if (at != std::u16string::npos && at < authority_end) {
        const size_t uc = url.find(u':', pos);
        if (uc != std::u16string::npos && uc < at) {
            p.has_user = true; p.user_off = pos; p.user_len = uc - pos;
            p.has_pass = true; p.pass_off = uc + 1; p.pass_len = at - (uc + 1);
        } else {
            p.has_user = true; p.user_off = pos; p.user_len = at - pos;
        }
        pos = at + 1;
    }
    // host[:port]
    const size_t pc = url.find(u':', pos);
    if (pc != std::u16string::npos && pc < authority_end) {
        p.host_off = pos; p.host_len = pc - pos;
        const std::string portstr = WideToUtf8(url.substr(pc + 1, authority_end - (pc + 1)));
        char* endp = nullptr;
        const unsigned long v = std::strtoul(portstr.c_str(), &endp, 10);
        if (portstr.empty() || v > 65535) return kErrInvalidUrl;
        p.port = static_cast<uint16_t>(v);
    } else {
        p.host_off = pos; p.host_len = authority_end - pos;
        p.port = (p.scheme == kSchemeHttps) ? kDefaultHttpsPort : kDefaultHttpPort;
    }
    // path + extra
    if (path_start == std::u16string::npos) {
        p.path_off = url.size(); p.path_len = 0;
        p.extra_off = url.size(); p.extra_len = 0;
    } else {
        const size_t q = url.find(u'?', path_start);
        if (q != std::u16string::npos) {
            p.path_off = path_start; p.path_len = q - path_start;
            p.extra_off = q; p.extra_len = url.size() - q;
        } else {
            p.path_off = path_start; p.path_len = url.size() - path_start;
            p.extra_off = url.size(); p.extra_len = 0;
        }
    }
    return 0;
}

// Writes one component per Wine set_component. `overflow` accumulates ERROR_INSUFFICIENT_BUFFER.
uint32_t SetComp(E& e, uint64_t uc, uint64_t ptr_off, uint64_t len_off, uint64_t url_va, size_t off, size_t len,
                 uint32_t flags, bool& overflow) {
    uint64_t caller_ptr = 0; uint32_t caller_len = 0;
    e.ReadU64(uc + ptr_off, caller_ptr);
    e.ReadU32(uc + len_off, caller_len);
    // NULL pointer = point into the URL: the function fills in the pointer and the length.
    if (!caller_ptr) {
        if (len && (flags & (kIcuDecode | kIcuEscape))) return kErrInvalidParameter;
        e.WriteU64(uc + ptr_off, url_va + off * 2);
        e.WriteU32(uc + len_off, static_cast<uint32_t>(len));
        return 0;
    }
    if (!caller_len) return kErrInvalidParameter;
    if (len >= caller_len) {
        e.WriteU32(uc + len_off, static_cast<uint32_t>(len + 1));
        overflow = true;
        return 0;
    }
    std::u16string w = ReadWideN(e, url_va + off * 2, len);
    WriteWide(e, caller_ptr, w);
    e.WriteU32(uc + len_off, static_cast<uint32_t>(len));
    return 0;
}

// ------------------------------------------------------------------------------------------------------------------
// MACKY_X64_HTTP_TRACE (x64_http_trace.hpp: what a line may carry)
// ------------------------------------------------------------------------------------------------------------------

std::string DescribeHandle(State& st, uint64_t h) {
    Obj* o = st.Find(h);
    if (!o || o->type != kHandleTypeRequest) return {};
    const Request& rq = static_cast<const Request&>(*o);
    Obj* co = st.Find(rq.connect_handle);
    std::string s = " " + rq.verb + " " + ((rq.flags & kFlagSecure) ? "https://" : "http://") +
                    (co ? static_cast<const Connect*>(co)->server : std::string("?")) + http_trace::SafePath(rq.path);
    if (rq.state >= 2) s += " status " + std::to_string(rq.status);
    return s;
}

X64HybridExecutor::ImportHandler Traced(std::shared_ptr<State> st, const char* name, X64HybridExecutor::ImportHandler h) {
    return [st, name, h = std::move(h)](R& cpu, E& e) {
        uint64_t caller = 0;
        e.ReadU64(cpu.gpr[R::RSP], caller);
        const uint64_t a0 = e.Arg(0), a1 = e.Arg(1), a2 = e.Arg(2), a3 = e.Arg(3);
        const std::string fn = name;
        std::string what = DescribeHandle(*st, a0); // before the call: WinHttpCloseHandle drops the object
        if (fn == "WinHttpSetOption") {
            what += " option " + std::to_string(static_cast<uint32_t>(a1)) + (a2 ? "" : " NULL") + " len " +
                    std::to_string(static_cast<uint32_t>(a3));
        } else if (fn == "WinHttpQueryOption") what += " option " + std::to_string(static_cast<uint32_t>(a1));
        else if (fn == "WinHttpQueryHeaders") what += " level " + std::to_string(static_cast<uint32_t>(a1));
        else if (fn == "WinHttpConnect") what += " " + ReadWideZ(e, a1) + ":" + std::to_string(static_cast<uint16_t>(a2));
        else if (fn == "WinHttpSendRequest") what += " body " + std::to_string(static_cast<uint32_t>(e.Arg(4))) + "/" +
                                                     std::to_string(static_cast<uint32_t>(e.Arg(5)));
        else if (fn == "WinHttpWriteData" || fn == "WinHttpReadData") what += " bytes " + std::to_string(static_cast<uint32_t>(a2));
        const bool ok = h(cpu, e);
        const uint64_t ret = cpu.gpr[R::RAX];
        uint32_t err = 0;
        e.ReadU32(e.Teb() + kTebLastError, err);
        if (fn == "WinHttpOpenRequest") what = DescribeHandle(*st, ret);
        else if (fn == "WinHttpReceiveResponse") what = DescribeHandle(*st, a0);
        std::fprintf(stderr, "[winhttp] %s(0x%llx)%s -> 0x%llx err %u from 0x%llx\n", name, (unsigned long long)a0, what.c_str(),
                     (unsigned long long)ret, ret ? 0u : err, (unsigned long long)caller);
        return ok;
    };
}

} // namespace

// ------------------------------------------------------------------------------------------------------------------
// Registration
// ------------------------------------------------------------------------------------------------------------------

void RegisterX64WinHttpShims(X64HybridExecutor& ex) {
    using H = X64HybridExecutor::ImportHandler;
    auto st = std::make_shared<State>();
    const bool trace = http_trace::Enabled();
    auto reg = [&](const char* name, H h) {
        if (trace) h = Traced(st, name, std::move(h));
        ex.RegisterImport(std::string("winhttp.dll!") + name, std::move(h));
    };

    // ---- WinHttpOpen -----------------------------------------------------------------------------------------------
    reg("WinHttpOpen", [st](R& cpu, E& e) {
        const std::string agent = ReadWideZ(e, e.Arg(0));
        const uint32_t access = static_cast<uint32_t>(e.Arg(1));
        const std::string proxy = ReadWideZ(e, e.Arg(2));
        const std::string bypass = ReadWideZ(e, e.Arg(3));
        const uint32_t flags = static_cast<uint32_t>(e.Arg(4));
        if (access != kAccessTypeDefaultProxy && access != kAccessTypeNoProxy &&
            access != kAccessTypeNamedProxy && access != kAccessTypeAutomaticProxy)
            return FailHandle(cpu, e, kErrInvalidParameter);
        auto ses = std::make_shared<Session>();
        ses->type = kHandleTypeSession;
        ses->flags = flags;
        ses->agent = agent;
        ses->access = (access == kAccessTypeDefaultProxy || access == kAccessTypeAutomaticProxy) ? kAccessTypeNoProxy : access;
        if (access == kAccessTypeNamedProxy) { ses->proxy = proxy; ses->bypass = bypass; }
        const uint64_t h = st->NewHandle();
        ses->handle = h;
        ses->owner = st.get();
        st->objs[h] = std::move(ses);
        return RetHandle(cpu, e, h);
    });

    // ---- WinHttpConnect --------------------------------------------------------------------------------------------
    reg("WinHttpConnect", [st](R& cpu, E& e) {
        const uint64_t hs = e.Arg(0);
        const std::string server = ReadWideZ(e, e.Arg(1));
        const uint16_t port = static_cast<uint16_t>(e.Arg(2));
        Obj* po = st->Find(hs);
        if (!po) return FailHandle(cpu, e, kErrInvalidHandle);
        if (po->type != kHandleTypeSession) return FailHandle(cpu, e, kErrIncorrectHandleType);
        if (server.empty()) return FailHandle(cpu, e, kErrInvalidParameter);
        Session& ses = static_cast<Session&>(*po);
        auto cn = std::make_shared<Connect>();
        cn->type = kHandleTypeConnect;
        cn->parent = hs;
        cn->flags = ses.flags;
        cn->callback = ses.callback; cn->notify_mask = ses.notify_mask; cn->context = ses.context;
        cn->redirect_policy = ses.redirect_policy;
        cn->server = server; cn->port = port;
        const uint64_t h = st->NewHandle();
        cn->handle = h;
        cn->owner = st.get();
        st->objs[h] = std::move(cn);
        NotifyU64(e, ses, kCallbackHandleCreated, h);
        return RetHandle(cpu, e, h);
    });

    // ---- WinHttpOpenRequest ----------------------------------------------------------------------------------------
    reg("WinHttpOpenRequest", [st](R& cpu, E& e) {
        const uint64_t hc = e.Arg(0);
        std::string verb = ReadWideZ(e, e.Arg(1));
        std::string object = ReadWideZ(e, e.Arg(2));
        std::string version = ReadWideZ(e, e.Arg(3));
        const std::string referrer = ReadWideZ(e, e.Arg(4));
        const uint64_t types_va = e.Arg(5);
        const uint32_t flags = static_cast<uint32_t>(e.Arg(6));
        Obj* po = st->Find(hc);
        if (!po) return FailHandle(cpu, e, kErrInvalidHandle);
        if (po->type != kHandleTypeConnect) return FailHandle(cpu, e, kErrIncorrectHandleType);
        Connect& cn = static_cast<Connect&>(*po);
        Obj* so = st->Find(cn.parent);
        if (!so) return FailHandle(cpu, e, kErrInvalidHandle);
        Session& ses = static_cast<Session&>(*so);
        if (verb.empty()) verb = "GET";
        if (version.empty()) version = "HTTP/1.1";
        std::string path = object.empty() ? "/" : (object[0] == '/' ? object : "/" + object);
        auto rq = std::make_shared<Request>();
        rq->type = kHandleTypeRequest;
        rq->parent = hc;
        rq->session_handle = cn.parent; rq->connect_handle = hc;
        rq->flags = flags;
        rq->callback = cn.callback; rq->notify_mask = cn.notify_mask; rq->context = cn.context;
        rq->redirect_policy = cn.redirect_policy;
        rq->verb = verb; rq->path = path; rq->version = version;
        rq->resolve_timeout = ses.resolve_timeout; rq->connect_timeout = ses.connect_timeout;
        rq->send_timeout = ses.send_timeout; rq->receive_timeout = ses.receive_timeout;
        rq->receive_response_timeout = ses.receive_response_timeout;
        if (!referrer.empty()) ProcessHeader(rq->req_headers, "Referer", referrer, kAddreqAdd | kAddreqCoalesceWithComma);
        if (types_va) {
            for (size_t i = 0; i < 256; ++i) {
                uint64_t tp = 0;
                if (!e.ReadU64(types_va + 8 * i, tp) || !tp) break;
                const std::string t = ReadWideZ(e, tp);
                if (!t.empty()) ProcessHeader(rq->req_headers, "Accept", t, kAddreqAdd | kAddreqCoalesceWithComma);
            }
        }
        const uint64_t h = st->NewHandle();
        rq->handle = h;
        rq->owner = st.get();
        st->objs[h] = std::move(rq);
        NotifyU64(e, cn, kCallbackHandleCreated, h);
        return RetHandle(cpu, e, h);
    });

    // ---- WinHttpAddRequestHeaders ----------------------------------------------------------------------------------
    reg("WinHttpAddRequestHeaders", [st](R& cpu, E& e) {
        Request* rq = st->FindAs<Request>(e.Arg(0), kHandleTypeRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        const uint64_t headers_va = e.Arg(1);
        uint32_t len = static_cast<uint32_t>(e.Arg(2));
        const uint32_t modifiers = static_cast<uint32_t>(e.Arg(3));
        if (!headers_va) return Fail(cpu, e, kErrInvalidParameter);
        if (rq->state >= 1) return Fail(cpu, e, kErrIncorrectHandleState);
        std::u16string text;
        if (len == ~0u) text = Utf8ToWide(ReadWideZ(e, headers_va));
        else text = ReadWideN(e, headers_va, len);
        if (text.empty()) return Ok(cpu, e);
        if (uint32_t err = AddHeaderLines(rq->req_headers, text, modifiers)) return Fail(cpu, e, err);
        return Ok(cpu, e);
    });

    // ---- WinHttpSendRequest ----------------------------------------------------------------------------------------
    reg("WinHttpSendRequest", [st](R& cpu, E& e) {
        const RequestPtr rq = st->Share<Request>(e.Arg(0), kHandleTypeRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        if (rq->busy) return Fail(cpu, e, kErrIncorrectHandleState);
        const uint64_t headers_va = e.Arg(1);
        uint32_t headers_len = static_cast<uint32_t>(e.Arg(2));
        const uint64_t optional_va = e.Arg(3);
        const uint32_t optional_len = static_cast<uint32_t>(e.Arg(4));
        const uint32_t total_len = static_cast<uint32_t>(e.Arg(5));
        const uint64_t context = e.Arg(6);
        const auto so = st->Share<Session>(rq->session_handle, kHandleTypeSession); // kept: other threads run meanwhile
        const auto co = st->Share<Connect>(rq->connect_handle, kHandleTypeConnect);
        if (!so || !co) return Fail(cpu, e, kErrInvalidHandle);
        Session& ses = *so;
        Connect& cn = *co;
        const bool async = (ses.flags & kFlagAsync) != 0;

        rq->state = 0;
        rq->resp_headers.clear(); rq->raw_headers.clear();
        rq->body.clear(); rq->body_pos = 0; rq->raw.clear(); rq->raw_pos = 0; rq->body_eof = false;
        rq->total_length = total_len; rq->written = 0;
        if (context) rq->context = context;

        AddAutoHeaders(*rq, ses, cn);
        if (headers_va) {
            if (!headers_len) headers_len = static_cast<uint32_t>(ReadWideZ(e, headers_va).size());
            const std::u16string text = ReadWideN(e, headers_va, headers_len);
            if (uint32_t err = AddHeaderLines(rq->req_headers, text, kAddreqAdd | kAddreqReplace)) return Fail(cpu, e, err);
        }

        uint32_t err = OpenConnection(rq, cn, e);
        if (!err) {
            const std::string wire = BuildWireRequest(*rq);
            if (!Notify(e, *rq, kCallbackSendingRequest, nullptr, 0)) return false;
            std::vector<uint8_t> out(wire.begin(), wire.end());
            if (optional_len && optional_va) {
                out.resize(wire.size() + optional_len);
                e.ReadMem(optional_va, out.data() + wire.size(), optional_len);
            }
            err = SendAll(e, rq, std::move(out));
            if (!err && optional_va) rq->written = optional_len;
            if (!err) {
                rq->state = 1;
                const uint32_t sent = static_cast<uint32_t>(wire.size() + optional_len);
                if (!NotifyU32(e, *rq, kCallbackRequestSent, sent)) return false;
            }
        }
        if (async) {
            if (!err) { if (!Complete(e, *rq, kCallbackSendrequestComplete, nullptr, 0)) return false; }
            else if (!NotifyRequestError(e, *rq, kApiSendRequest, err)) return false;
        }
        if (!FinishClose(e, rq)) return false;
        if (err) return Fail(cpu, e, err);
        return Ok(cpu, e);
    });

    // ---- WinHttpWriteData ------------------------------------------------------------------------------------------
    reg("WinHttpWriteData", [st](R& cpu, E& e) {
        const RequestPtr rq = st->Share<Request>(e.Arg(0), kHandleTypeRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        if (rq->busy) return Fail(cpu, e, kErrIncorrectHandleState);
        const uint64_t buf_va = e.Arg(1);
        const uint32_t to_write = static_cast<uint32_t>(e.Arg(2));
        const uint64_t written_va = e.Arg(3);
        Obj* so = st->Find(rq->session_handle);
        const bool async = so && (so->flags & kFlagAsync);
        if (rq->state < 1 || !rq->conn.Valid()) return Fail(cpu, e, kErrIncorrectHandleState);
        std::vector<uint8_t> buf(to_write);
        if (to_write && !e.ReadMem(buf_va, buf.data(), to_write)) return Fail(cpu, e, kErrInvalidParameter);
        const uint32_t n = to_write;
        if (const uint32_t err = SendAll(e, rq, std::move(buf))) {
            if (async) NotifyRequestError(e, *rq, kApiWriteData, err);
            if (!FinishClose(e, rq)) return false;
            return Fail(cpu, e, err);
        }
        rq->written += static_cast<uint32_t>(n);
        if (written_va) e.WriteU32(written_va, static_cast<uint32_t>(n));
        if (async) { if (!CompleteU32(e, *rq, kCallbackWriteComplete, static_cast<uint32_t>(n))) return false; }
        return Ok(cpu, e);
    });

    // ---- WinHttpReceiveResponse ------------------------------------------------------------------------------------
    reg("WinHttpReceiveResponse", [st](R& cpu, E& e) {
        const RequestPtr rq = st->Share<Request>(e.Arg(0), kHandleTypeRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        if (rq->busy) return Fail(cpu, e, kErrIncorrectHandleState);
        const auto so = st->Share<Session>(rq->session_handle, kHandleTypeSession); // kept: other threads run meanwhile
        const auto co = st->Share<Connect>(rq->connect_handle, kHandleTypeConnect);
        if (!so || !co) return Fail(cpu, e, kErrInvalidHandle);
        Session& ses = *so;
        Connect& cn = *co;
        const bool async = (ses.flags & kFlagAsync) != 0;
        if (rq->state != 1) return Fail(cpu, e, kErrIncorrectHandleState);

        uint32_t err = 0;
        for (;;) {
            if (!Notify(e, *rq, kCallbackReceivingResponse, nullptr, 0)) return false;
            rq->conn.SetTimeouts(rq->send_timeout, rq->receive_response_timeout);
            const auto reply_len = std::make_shared<uint32_t>(0);
            err = HostIo(e, rq, "WinHTTP: waiting for the response", [reply_len](Request& r) { return ReadReply(r, *reply_len); });
            if (!NotifyU32(e, *rq, kCallbackResponseReceived, err ? 0 : *reply_len)) return false;
            if (err) break;
            rq->conn.SetTimeouts(rq->send_timeout, rq->receive_timeout);

            const int status = rq->status;
            const bool is_redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
            if (!is_redirect || (rq->disable_flags & kDisableRedirects) || rq->redirect_policy == kRedirectPolicyNever) {
                rq->state = 2; break;
            }
            if (++rq->redirect_count > rq->max_redirects) { err = kErrRedirectFailed; break; }
            const int li = FindHeader(rq->resp_headers, "Location");
            if (li < 0) { rq->state = 2; break; }
            std::string location = Trim(rq->resp_headers[li].value);
            if (!NotifyWide(e, *rq, kCallbackRedirect, location)) return false;

            // Resolve the (possibly relative) redirect target.
            std::u16string wloc = Utf8ToWide(location);
            UrlParts p;
            std::string new_server = cn.server; uint16_t new_port = cn.port;
            bool new_secure = (rq->flags & kFlagSecure) != 0;
            std::string new_path;
            if (CrackUrlImpl(wloc, 0, p) == 0) {
                const bool loc_secure = p.scheme == kSchemeHttps;
                if (!loc_secure && new_secure && rq->redirect_policy == kRedirectPolicyDisallowHttpsToHttp) { err = kErrRedirectFailed; break; }
                new_secure = loc_secure;
                new_server = WideToUtf8(wloc.substr(p.host_off, p.host_len));
                new_port = p.port;
                new_path = WideToUtf8(wloc.substr(p.path_off, p.path_len)) + WideToUtf8(wloc.substr(p.extra_off, p.extra_len));
                if (new_path.empty()) new_path = "/";
            } else if (!location.empty() && location[0] == '/') {
                new_path = location;
            } else {
                const size_t slash = rq->path.rfind('/');
                new_path = rq->path.substr(0, slash == std::string::npos ? 0 : slash + 1) + location;
            }
            if (new_secure) rq->flags |= kFlagSecure; else rq->flags &= ~kFlagSecure;
            cn.server = new_server; cn.port = new_port;
            rq->path = new_path;
            if (status != 307 && status != 308 && rq->verb == "POST") {
                // 301/302/303 turn a POST into a GET and drop the body it no longer sends.
                rq->verb = "GET"; rq->total_length = 0;
                RemoveHeader(rq->req_headers, "Content-Length");
                RemoveHeader(rq->req_headers, "Transfer-Encoding");
            }
            // Update the Host header for the new target.
            std::string host = new_server;
            const uint16_t dp = new_secure ? kDefaultHttpsPort : kDefaultHttpPort;
            if (new_port && new_port != dp) host += ":" + std::to_string(new_port);
            ProcessHeader(rq->req_headers, "Host", host, kAddreqAdd | kAddreqReplace);
            rq->conn.Close(); // no pooling: every hop gets a fresh socket (same host included)
            rq->state = 0;
            // Re-send to the new target, then loop to read its response.
            if (uint32_t oerr = OpenConnection(rq, cn, e)) { err = oerr; break; }
            const std::string wire = BuildWireRequest(*rq);
            if ((err = SendAll(e, rq, std::vector<uint8_t>(wire.begin(), wire.end())))) break;
            rq->state = 1;
        }
        if (async) {
            if (!err) { if (!Complete(e, *rq, kCallbackHeadersAvailable, nullptr, 0)) return false; }
            else if (!NotifyRequestError(e, *rq, kApiReceiveResponse, err)) return false;
        }
        if (!FinishClose(e, rq)) return false;
        if (err) return Fail(cpu, e, err);
        return Ok(cpu, e);
    });

    // ---- WinHttpQueryHeaders ---------------------------------------------------------------------------------------
    reg("WinHttpQueryHeaders", [st](R& cpu, E& e) {
        Request* rq = st->FindAs<Request>(e.Arg(0), kHandleTypeRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        const uint32_t level = static_cast<uint32_t>(e.Arg(1));
        const uint64_t name_va = e.Arg(2);
        const uint64_t buf_va = e.Arg(3);
        const uint64_t buflen_va = e.Arg(4);
        const uint64_t index_va = e.Arg(5);
        if (!buflen_va) return Fail(cpu, e, kErrInvalidParameter);
        uint32_t buflen = 0; e.ReadU32(buflen_va, buflen);
        uint32_t index = 0; if (index_va) e.ReadU32(index_va, index);
        const bool request_only = (level & kQueryFlagRequestHeaders) != 0;
        const uint32_t attr = level & ~(kQueryFlagRequestHeaders | kQueryFlagSystemTime | kQueryFlagNumber | kQueryFlagNumber64);
        if (!request_only && rq->state < 2 && attr != kQueryRequestMethod) return Fail(cpu, e, kErrIncorrectHandleState);

        // Compute the result as a string (or a number for STATUS_CODE).
        std::u16string wresult;
        bool have = false;
        uint32_t number = 0;
        auto header_value = [&](const std::string& name) -> bool {
            const std::vector<Header>& hs = request_only ? rq->req_headers : rq->resp_headers;
            const int idx = FindHeader(hs, name, static_cast<int>(index));
            if (idx < 0) return false;
            wresult = Utf8ToWide(hs[idx].value);
            return true;
        };
        if (attr == kQueryCustom) {
            const std::string name = ReadWideZ(e, name_va);
            have = header_value(name);
        } else if (attr == kQueryRawHeaders || attr == kQueryRawHeadersCrlf) {
            std::string block;
            if (request_only) {
                block = rq->verb + " " + rq->path + " " + rq->version + "\r\n";
                for (const Header& h : rq->req_headers) block += h.name + ": " + h.value + "\r\n";
                block += "\r\n";
            } else block = rq->raw_headers;
            if (attr == kQueryRawHeadersCrlf) { wresult = Utf8ToWide(block); have = true; }
            else {
                std::string nul;
                for (char c : block) if (c != '\r') nul.push_back(c == '\n' ? '\0' : c);
                if (!nul.empty() && nul.back() == '\0') nul.pop_back();
                wresult = Utf8ToWide(nul); have = true;
            }
        } else if (attr == kQueryVersion) {
            wresult = Utf8ToWide(rq->state >= 2 ? rq->resp_version : rq->version); have = true;
        } else if (attr == kQueryStatusText) {
            wresult = Utf8ToWide(rq->status_text); have = true;
        } else if (attr == kQueryRequestMethod) {
            wresult = Utf8ToWide(rq->verb); have = true;
        } else if (attr == kQueryStatusCode) {
            // As documented: the decimal text unless WINHTTP_QUERY_FLAG_NUMBER asks for a DWORD.
            wresult = Utf8ToWide(std::to_string(rq->status)); have = true;
        } else {
            const char* name = AttributeName(attr);
            if (!name) return Fail(cpu, e, kErrInvalidParameter);
            have = header_value(name);
        }
        if (!have) return Fail(cpu, e, kErrHeaderNotFound);

        uint32_t err = 0;
        if (level & kQueryFlagNumber) {
            number = static_cast<uint32_t>(std::strtoul(WideToUtf8(wresult).c_str(), nullptr, 10));
            if (!buf_va || buflen < 4) { buflen = 4; err = kErrInsufficientBuffer; }
            else { e.WriteU32(buf_va, number); buflen = 4; }
        } else if (level & kQueryFlagNumber64) {
            if (attr != kQueryContentLength) return Fail(cpu, e, kErrInvalidQueryRequest);
            const uint64_t v = std::strtoull(WideToUtf8(wresult).c_str(), nullptr, 10);
            if (!buf_va || buflen < 8) { buflen = 8; err = kErrInsufficientBuffer; }
            else { e.WriteU64(buf_va, v); buflen = 8; }
        } else if (level & kQueryFlagSystemTime) {
            // Minimal RFC1123 parse; a full SYSTEMTIME is out of scope for the AoM imports.
            return Fail(cpu, e, kErrInvalidQueryRequest);
        } else {
            const uint32_t need = static_cast<uint32_t>((wresult.size() + 1) * 2);
            if (!buf_va || buflen < need) { buflen = need; err = kErrInsufficientBuffer; }
            else { WriteWide(e, buf_va, wresult); buflen = static_cast<uint32_t>(wresult.size() * 2); }
        }
        e.WriteU32(buflen_va, buflen);
        if (err) return Fail(cpu, e, err);
        if (index_va) e.WriteU32(index_va, index + 1);
        return Ok(cpu, e);
    });

    // ---- WinHttpQueryDataAvailable ---------------------------------------------------------------------------------
    reg("WinHttpQueryDataAvailable", [st](R& cpu, E& e) {
        const RequestPtr rq = st->Share<Request>(e.Arg(0), kHandleTypeRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        if (rq->busy) return Fail(cpu, e, kErrIncorrectHandleState);
        const uint64_t avail_va = e.Arg(1);
        Obj* so = st->Find(rq->session_handle);
        const bool async = so && (so->flags & kFlagAsync);
        if (rq->state < 2) return Fail(cpu, e, kErrIncorrectHandleState);
        uint32_t count = 0, err = 0;
        if (rq->body_pos < rq->body.size()) count = static_cast<uint32_t>(rq->body.size() - rq->body_pos);
        else if (!rq->body_eof && rq->framing != Framing::kNone) {
            const int r = FillBodyOffToken(e, rq, err);
            if (r < 0) {
                if (async) NotifyRequestError(e, *rq, kApiQueryDataAvailable, err);
                if (!FinishClose(e, rq)) return false;
                return Fail(cpu, e, err);
            }
            count = static_cast<uint32_t>(rq->body.size() - rq->body_pos);
        }
        if (avail_va) e.WriteU32(avail_va, count);
        if (async) { if (!CompleteU32(e, *rq, kCallbackDataAvailable, count)) return false; }
        return Ok(cpu, e);
    });

    // ---- WinHttpReadData -------------------------------------------------------------------------------------------
    reg("WinHttpReadData", [st](R& cpu, E& e) {
        const RequestPtr rq = st->Share<Request>(e.Arg(0), kHandleTypeRequest);
        if (!rq) return Fail(cpu, e, st->Find(e.Arg(0)) ? kErrIncorrectHandleType : kErrInvalidHandle);
        if (rq->busy) return Fail(cpu, e, kErrIncorrectHandleState);
        const uint64_t buf_va = e.Arg(1);
        const uint32_t to_read = static_cast<uint32_t>(e.Arg(2));
        const uint64_t read_va = e.Arg(3);
        Obj* so = st->Find(rq->session_handle);
        const bool async = so && (so->flags & kFlagAsync);
        if (rq->state < 2) return Fail(cpu, e, kErrIncorrectHandleState);
        uint32_t total = 0, err = 0;
        while (total < to_read) {
            if (rq->body_pos >= rq->body.size()) {
                if (rq->body_eof) break;
                const int r = FillBodyOffToken(e, rq, err);
                if (r < 0) {
                    if (async) NotifyRequestError(e, *rq, kApiReadData, err);
                    if (!FinishClose(e, rq)) return false;
                    return Fail(cpu, e, err);
                }
                if (r == 0) break;
            }
            const uint32_t n = std::min<uint32_t>(to_read - total, static_cast<uint32_t>(rq->body.size() - rq->body_pos));
            if (buf_va) e.WriteMem(buf_va + total, rq->body.data() + rq->body_pos, n);
            rq->body_pos += n; total += n;
        }
        if (read_va) e.WriteU32(read_va, total);
        if (rq->body_eof && rq->body_pos >= rq->body.size()) rq->conn.Close(); // no pooling: release at end of body
        // READ_COMPLETE: lpvStatusInformation is the caller's buffer, dwStatusInformationLength the bytes read.
        if (async) { if (!Complete(e, *rq, kCallbackReadComplete, nullptr, total, buf_va)) return false; }
        return Ok(cpu, e);
    });

    // ---- WinHttpSetOption ------------------------------------------------------------------------------------------
    reg("WinHttpSetOption", [st](R& cpu, E& e) {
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
                if (buflen != 8) return Fail(cpu, e, kErrInsufficientBuffer);
                uint64_t ctx = 0; e.ReadU64(buf_va, ctx); o->context = ctx;
                return Ok(cpu, e);
            }
            case kOptionResolveTimeout: case kOptionConnectTimeout: case kOptionSendTimeout:
            case kOptionReceiveTimeout: case kOptionReceiveResponseTimeout: {
                if (!rd32(v)) return Fail(cpu, e, kErrInsufficientBuffer);
                if (o->type == kHandleTypeSession) {
                    Session& s = static_cast<Session&>(*o);
                    if (option == kOptionResolveTimeout) s.resolve_timeout = v;
                    else if (option == kOptionConnectTimeout) s.connect_timeout = v;
                    else if (option == kOptionSendTimeout) s.send_timeout = v;
                    else if (option == kOptionReceiveTimeout) s.receive_timeout = v;
                    else s.receive_response_timeout = v;
                } else if (o->type == kHandleTypeRequest) {
                    Request& r = static_cast<Request&>(*o);
                    if (option == kOptionResolveTimeout) r.resolve_timeout = v;
                    else if (option == kOptionConnectTimeout) r.connect_timeout = v;
                    else if (option == kOptionSendTimeout) r.send_timeout = v;
                    else if (option == kOptionReceiveTimeout) r.receive_timeout = v;
                    else r.receive_response_timeout = v;
                } else return Fail(cpu, e, kErrIncorrectHandleType);
                return Ok(cpu, e);
            }
            case kOptionSecurityFlags: {
                if (o->type != kHandleTypeRequest) return Fail(cpu, e, kErrIncorrectHandleType);
                if (!rd32(v)) return Fail(cpu, e, kErrInsufficientBuffer);
                constexpr uint32_t kAccepted = kSecurityFlagIgnoreUnknownCa | kSecurityFlagIgnoreCertWrongUsage |
                                               kSecurityFlagIgnoreCertCnInvalid | kSecurityFlagIgnoreCertDateInvalid;
                if (v & ~kAccepted) return Fail(cpu, e, kErrInvalidParameter);
                static_cast<Request&>(*o).security_flags = v;
                return Ok(cpu, e);
            }
            case kOptionSecureProtocols: {
                if (o->type != kHandleTypeSession) return Fail(cpu, e, kErrIncorrectHandleType);
                if (!rd32(v)) return Fail(cpu, e, kErrInsufficientBuffer);
                static_cast<Session&>(*o).secure_protocols = v;
                return Ok(cpu, e);
            }
            case kOptionDisableFeature: {
                if (o->type != kHandleTypeRequest) return Fail(cpu, e, kErrIncorrectHandleType);
                if (!rd32(v)) return Fail(cpu, e, kErrInsufficientBuffer);
                o->disable_flags |= v;
                return Ok(cpu, e);
            }
            case kOptionRedirectPolicy: {
                if (!rd32(v)) return Fail(cpu, e, kErrInsufficientBuffer);
                o->redirect_policy = v;
                return Ok(cpu, e);
            }
            case kOptionMaxHttpAutomaticRedirects: {
                if (o->type != kHandleTypeRequest) return Fail(cpu, e, kErrIncorrectHandleType);
                if (!rd32(v)) return Fail(cpu, e, kErrInvalidParameter);
                static_cast<Request&>(*o).max_redirects = v;
                return Ok(cpu, e);
            }
            case kOptionUserAgent: {
                if (o->type != kHandleTypeSession) return Fail(cpu, e, kErrIncorrectHandleType);
                // dwBufferLength is in bytes (as WinHttpQueryOption reports it), not characters.
                static_cast<Session&>(*o).agent = WideToUtf8(ReadWideN(e, buf_va, buflen / 2));
                return Ok(cpu, e);
            }
            case kOptionClientCertContext: {
                // NULL is WINHTTP_NO_CLIENT_CERT_CONTEXT: "if the server asks for a client certificate, send none", which
                // is what this TLS path does (a handshake without an identity). Handle checks as Wine request.c.
                if (o->type != kHandleTypeRequest) return Fail(cpu, e, kErrIncorrectHandleType);
                if (!(o->flags & kFlagSecure)) return Fail(cpu, e, kErrIncorrectHandleState);
                if (!buf_va) return Ok(cpu, e);
                std::fprintf(stderr, "[x64 winhttp] pending: WINHTTP_OPTION_CLIENT_CERT_CONTEXT with a certificate\n");
                return Fail(cpu, e, kErrInvalidOption);
            }
            case kOptionProxy: case kOptionCodepage: case kOptionAutologonPolicy:
            case kOptionConnectRetries: case kOptionEnableFeature:
                return Ok(cpu, e); // accepted, inert on the direct-connection Mac path
            default:
                return Fail(cpu, e, kErrInvalidOption);
        }
    });

    // ---- WinHttpQueryOption ----------------------------------------------------------------------------------------
    reg("WinHttpQueryOption", [st](R& cpu, E& e) {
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
            const std::u16string w = Utf8ToWide(s);
            const uint32_t need = static_cast<uint32_t>((w.size() + 1) * 2);
            if (!buf_va || buflen < need) { e.WriteU32(buflen_va, need); return Fail(cpu, e, kErrInsufficientBuffer); }
            WriteWide(e, buf_va, w); e.WriteU32(buflen_va, static_cast<uint32_t>(w.size() * 2)); return Ok(cpu, e);
        };
        Session* ses = o->type == kHandleTypeSession ? static_cast<Session*>(o) : nullptr;
        Request* rq = o->type == kHandleTypeRequest ? static_cast<Request*>(o) : nullptr;
        switch (option) {
            case kOptionContextValue: return out64(o->context);
            case kOptionHandleType: return out32(o->type);
            case kOptionParentHandle: return out64(o->parent);
            case kOptionCallback: return out64(o->callback);
            case kOptionResolveTimeout: case kOptionConnectTimeout: case kOptionSendTimeout:
            case kOptionReceiveTimeout: case kOptionReceiveResponseTimeout: {
                uint32_t v = 0;
                if (ses) {
                    if (option == kOptionResolveTimeout) v = ses->resolve_timeout;
                    else if (option == kOptionConnectTimeout) v = ses->connect_timeout;
                    else if (option == kOptionSendTimeout) v = ses->send_timeout;
                    else if (option == kOptionReceiveTimeout) v = ses->receive_timeout;
                    else v = ses->receive_response_timeout;
                } else if (rq) {
                    if (option == kOptionResolveTimeout) v = rq->resolve_timeout;
                    else if (option == kOptionConnectTimeout) v = rq->connect_timeout;
                    else if (option == kOptionSendTimeout) v = rq->send_timeout;
                    else if (option == kOptionReceiveTimeout) v = rq->receive_timeout;
                    else v = rq->receive_response_timeout;
                } else {
                    Obj* ps = st->Find(o->parent);
                    if (ps && ps->type == kHandleTypeSession) {
                        Session& s = static_cast<Session&>(*ps);
                        if (option == kOptionResolveTimeout) v = s.resolve_timeout;
                        else if (option == kOptionConnectTimeout) v = s.connect_timeout;
                        else if (option == kOptionSendTimeout) v = s.send_timeout;
                        else if (option == kOptionReceiveTimeout) v = s.receive_timeout;
                        else v = s.receive_response_timeout;
                    }
                }
                return out32(v);
            }
            case kOptionSecurityFlags: {
                if (!rq) return Fail(cpu, e, kErrInvalidParameter);
                uint32_t f = rq->security_flags;
                if (rq->conn.ssl) f |= kSecurityFlagSecure | kSecurityFlagStrengthStrong;
                return out32(f);
            }
            case kOptionSecurityKeyBitness: return out32(rq && rq->conn.ssl ? 128 : 0);
            case kOptionSecureProtocols: return ses ? out32(ses->secure_protocols) : Fail(cpu, e, kErrInvalidParameter);
            case kOptionUserAgent: return ses ? outStr(ses->agent) : Fail(cpu, e, kErrInvalidParameter);
            case kOptionRedirectPolicy: return out32(o->redirect_policy);
            case kOptionMaxHttpAutomaticRedirects: return rq ? out32(rq->max_redirects) : Fail(cpu, e, kErrInvalidParameter);
            case kOptionUrl: {
                if (!rq) return Fail(cpu, e, kErrInvalidParameter);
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
            case kOptionHttpVersion: {
                if (!buf_va || buflen < 8) { e.WriteU32(buflen_va, 8); return Fail(cpu, e, kErrInsufficientBuffer); }
                e.WriteU32(buf_va, 1); e.WriteU32(buf_va + 4, 1); e.WriteU32(buflen_va, 8); return Ok(cpu, e);
            }
            case kOptionConnectRetries: return out32(0);
            case kOptionAutologonPolicy: return out32(0);
            default: return Fail(cpu, e, kErrInvalidParameter);
        }
    });

    // ---- WinHttpSetTimeouts ----------------------------------------------------------------------------------------
    reg("WinHttpSetTimeouts", [st](R& cpu, E& e) {
        const int resolve = I32(e.Arg(1)), connect = I32(e.Arg(2)), send = I32(e.Arg(3)), receive = I32(e.Arg(4));
        if (resolve < -1 || connect < -1 || send < -1 || receive < -1) return Fail(cpu, e, kErrInvalidParameter);
        Obj* o = st->Find(e.Arg(0));
        if (!o) return Fail(cpu, e, kErrInvalidHandle);
        const uint32_t r = resolve < 0 ? 0 : resolve, s = send < 0 ? 0 : send, rc = receive < 0 ? 0 : receive;
        if (o->type == kHandleTypeSession) {
            Session& ses = static_cast<Session&>(*o);
            ses.resolve_timeout = r; ses.connect_timeout = connect; ses.send_timeout = s; ses.receive_timeout = rc;
        } else if (o->type == kHandleTypeRequest) {
            Request& rq = static_cast<Request&>(*o);
            rq.resolve_timeout = r; rq.connect_timeout = connect; rq.send_timeout = s; rq.receive_timeout = rc;
            if (rq.conn.Valid()) rq.conn.SetTimeouts(s, rc);
        } else return Fail(cpu, e, kErrIncorrectHandleType);
        return Ok(cpu, e);
    });

    // ---- WinHttpSetStatusCallback ----------------------------------------------------------------------------------
    reg("WinHttpSetStatusCallback", [st](R& cpu, E& e) {
        Obj* o = st->Find(e.Arg(0));
        if (!o) { SetErr(e, kErrInvalidHandle); Ret(cpu, kInvalidStatusCallback); return true; }
        const uint64_t prev = o->callback;
        o->callback = e.Arg(1);
        o->notify_mask = static_cast<uint32_t>(e.Arg(2));
        SetErr(e, 0);
        Ret(cpu, prev);
        return true;
    });

    // ---- WinHttpCloseHandle ----------------------------------------------------------------------------------------
    reg("WinHttpCloseHandle", [st](R& cpu, E& e) {
        const uint64_t h = e.Arg(0);
        auto it = st->objs.find(h);
        if (it == st->objs.end()) return Fail(cpu, e, kErrInvalidHandle);
        // Out of the table first: the callback may close the parent, which drops every child still listed.
        std::shared_ptr<Obj> o = std::move(it->second);
        st->objs.erase(it);
        // A request another thread is using: its exchange ends with ERROR_WINHTTP_OPERATION_CANCELLED, and that call delivers
        // HANDLE_CLOSING once it has reported so.
        const auto cancel = [](Obj& x) {
            if (x.type != kHandleTypeRequest) return false;
            Request& r = static_cast<Request&>(x);
            if (!r.busy) return false;
            r.close_pending = true;
            r.conn.Abort();
            return true;
        };
        const auto drop = [&](uint64_t hh) {
            auto d = st->objs.find(hh);
            if (d == st->objs.end()) return;
            cancel(*d->second);
            st->objs.erase(d);
        };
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
            for (uint64_t gh : grand) drop(gh);
            drop(dh);
        }
        // CLOSE_COMPLETE is not sent here: it belongs to WinHttpWebSocketClose.
        if (cancel(*o)) return Ok(cpu, e);
        if (!NotifyClosing(e, std::move(o))) return false;
        return Ok(cpu, e);
    });

    // ---- WinHttpGetIEProxyConfigForCurrentUser ---------------------------------------------------------------------
    reg("WinHttpGetIEProxyConfigForCurrentUser", [](R& cpu, E& e) {
        const uint64_t cfg = e.Arg(0);
        if (!cfg) return Fail(cpu, e, kErrInvalidParameter);
        const uint8_t zero[kIeProxyConfigSize] = {}; // fAutoDetect FALSE, all pointers NULL: no proxy on the Mac
        e.WriteMem(cfg, zero, sizeof(zero));
        return Ok(cpu, e);
    });

    // ---- WinHttpGetProxyForUrl -------------------------------------------------------------------------------------
    reg("WinHttpGetProxyForUrl", [st](R& cpu, E& e) {
        Obj* o = st->Find(e.Arg(0));
        if (!o) return Fail(cpu, e, kErrInvalidHandle);
        if (o->type != kHandleTypeSession) return Fail(cpu, e, kErrIncorrectHandleType);
        const uint64_t url_va = e.Arg(1), opt_va = e.Arg(2), info_va = e.Arg(3);
        if (!url_va || !opt_va || !info_va) return Fail(cpu, e, kErrInvalidParameter);
        uint32_t flags = 0, auto_flags = 0; uint64_t pac = 0;
        e.ReadU32(opt_va, flags);
        e.ReadU32(opt_va + 4, auto_flags);
        e.ReadU64(opt_va + 8, pac);
        if (!(flags & (kAutoproxyAutoDetect | kAutoproxyConfigUrl))) return Fail(cpu, e, kErrInvalidParameter);
        if ((flags & kAutoproxyAutoDetect) && !auto_flags) return Fail(cpu, e, kErrInvalidParameter);
        if ((flags & kAutoproxyConfigUrl) && !pac) return Fail(cpu, e, kErrInvalidParameter);
        if (flags & kAutoproxyAllowStatic) {
            // Direct configuration (the Mac has no system proxy): NO_PROXY, NULL pointers.
            e.WriteU32(info_va, kAccessTypeNoProxy);
            e.WriteU64(info_va + 8, 0);
            e.WriteU64(info_va + 16, 0);
            return Ok(cpu, e);
        }
        return Fail(cpu, e, kErrAutodetectionFailed); // no WPAD / PAC autodetection on the Mac
    });

    // ---- WinHttpCrackUrl -------------------------------------------------------------------------------------------
    reg("WinHttpCrackUrl", [](R& cpu, E& e) {
        const uint64_t url_va = e.Arg(0);
        uint32_t len = static_cast<uint32_t>(e.Arg(1));
        const uint32_t flags = static_cast<uint32_t>(e.Arg(2));
        const uint64_t uc = e.Arg(3);
        if (!url_va || !uc) return Fail(cpu, e, kErrInvalidParameter);
        uint32_t struct_size = 0; e.ReadU32(uc, struct_size);
        if (struct_size != kUrlComponentsSize) return Fail(cpu, e, kErrInvalidParameter);
        std::u16string url;
        if (!len) url = Utf8ToWide(ReadWideZ(e, url_va));
        else url = ReadWideN(e, url_va, len);
        if (flags & kIcuDecode) {
            std::u16string dec;
            for (size_t i = 0; i < url.size(); ++i) {
                if (url[i] == u'%' && i + 2 < url.size() && std::iswxdigit(url[i + 1]) && std::iswxdigit(url[i + 2])) {
                    const auto hexv = [](char16_t c) -> int {
                        if (c >= u'0' && c <= u'9') return c - u'0';
                        if (c >= u'a' && c <= u'f') return c - u'a' + 10;
                        return c - u'A' + 10;
                    };
                    dec.push_back(static_cast<char16_t>(hexv(url[i + 1]) * 16 + hexv(url[i + 2])));
                    i += 2;
                } else dec.push_back(url[i]);
            }
            url = dec;
        }
        UrlParts p;
        if (uint32_t err = CrackUrlImpl(url, flags, p)) return Fail(cpu, e, err);
        bool overflow = false;
        uint32_t err = 0;
        // The guest URL buffer may be shorter than the cracked string after ICU_DECODE; point-into mode then
        // references the transformed text, so keep a guest copy when decoding.
        uint64_t base_va = url_va;
        std::u16string guest_url = url;
        if (flags & kIcuDecode) {
            base_va = e.HeapAlloc((guest_url.size() + 1) * 2, true);
            if (base_va) WriteWide(e, base_va, guest_url);
        }
        auto comp = [&](uint64_t ptr_off, uint64_t len_off, size_t off, size_t ln) {
            if (!err) err = SetComp(e, uc, ptr_off, len_off, base_va, off, ln, flags, overflow);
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
    });

    // ---- WinHttpCreateUrl ------------------------------------------------------------------------------------------
    reg("WinHttpCreateUrl", [](R& cpu, E& e) {
        const uint64_t uc = e.Arg(0);
        const uint32_t flags = static_cast<uint32_t>(e.Arg(1));
        const uint64_t url_va = e.Arg(2);
        const uint64_t len_va = e.Arg(3);
        if (!uc || !len_va) return Fail(cpu, e, kErrInvalidParameter);
        uint32_t struct_size = 0; e.ReadU32(uc, struct_size);
        if (struct_size != kUrlComponentsSize) return Fail(cpu, e, kErrInvalidParameter);
        auto str = [&](uint64_t ptr_off, uint64_t len_off) -> std::u16string {
            uint64_t p = 0; uint32_t l = 0;
            e.ReadU64(uc + ptr_off, p);
            e.ReadU32(uc + len_off, l);
            if (!p) return {};
            if (!l) l = static_cast<uint32_t>(ReadWideZ(e, p).size());
            return ReadWideN(e, p, l);
        };
        const std::u16string scheme = str(kUcSchemePtr, kUcSchemeLen);
        const std::u16string user = str(kUcUserPtr, kUcUserLen);
        const std::u16string pass = str(kUcPassPtr, kUcPassLen);
        const std::u16string host = str(kUcHostPtr, kUcHostLen);
        const std::u16string path = str(kUcPathPtr, kUcPathLen);
        const std::u16string extra = str(kUcExtraPtr, kUcExtraLen);
        uint32_t nscheme = 0; e.ReadU32(uc + kUcScheme, nscheme);
        uint16_t port = 0; e.ReadMem(uc + kUcPort, &port, 2);
        int scheme_num = static_cast<int>(nscheme);
        std::u16string scheme_str = scheme;
        if (scheme_str.empty()) {
            if (!scheme_num) scheme_num = kSchemeHttp;
            scheme_str = Utf8ToWide(scheme_num == kSchemeHttps ? "https" : "http");
        } else {
            const std::string s = Lower(WideToUtf8(scheme_str));
            scheme_num = (s == "https") ? kSchemeHttps : kSchemeHttp;
        }
        std::u16string out = scheme_str + u"://";
        if (!user.empty()) {
            out += user;
            if (!pass.empty()) { out += u":"; out += pass; }
            out += u"@";
        }
        if (!host.empty()) {
            out += host;
            // nPort == 0 means "not given": the scheme's default, so it is not written.
            const bool default_port = !port || (scheme_num == kSchemeHttp && port == kDefaultHttpPort) ||
                                      (scheme_num == kSchemeHttps && port == kDefaultHttpsPort);
            if (!default_port) { out += u":"; out += Utf8ToWide(std::to_string(port)); }
            if (!path.empty() && path[0] != u'/') out += u"/";
        }
        out += path;
        out += extra;
        uint32_t required = 0; e.ReadU32(len_va, required);
        const uint32_t need = static_cast<uint32_t>(out.size() + 1);
        if (required < need) { e.WriteU32(len_va, need); return Fail(cpu, e, kErrInsufficientBuffer); }
        if (!url_va) return Fail(cpu, e, kErrInvalidParameter);
        WriteWide(e, url_va, out);
        e.WriteU32(len_va, static_cast<uint32_t>(out.size()));
        return Ok(cpu, e);
    });
}

} // namespace macky