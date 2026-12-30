// x64 shims: wininet.dll (WinINet HTTP/1.1 client over BSD sockets): session / connect / request handles, A and W
// variants of InternetOpen, InternetConnect, HttpOpenRequest, HttpAddRequestHeaders, HttpSendRequest,
// HttpQueryInfo, InternetQueryOption, InternetSetOption and InternetSetStatusCallback, InternetCrackUrlA/W,
// InternetReadFile with Content-Length and chunked framing, siblings InternetQueryDataAvailable and
// InternetWriteFile, status callbacks, handle closing and no fd leaks.
// An HTTP/1.1 server on 127.0.0.1 with an ephemeral port runs in a thread: no internet, no external dependency.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_wininet.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace wi = macky::wininet;
using E = X64HybridExecutor;

namespace {

// --------------------------------------------------------------------------------------------------------------------
// Local HTTP/1.1 server (127.0.0.1, ephemeral port)
// --------------------------------------------------------------------------------------------------------------------

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::u16string Widen(const std::string& s) { return std::u16string(s.begin(), s.end()); }
std::string Trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return {};
    const size_t e = s.find_last_not_of(" \t");
    return s.substr(b, e - b + 1);
}

struct Server {
    struct Req { std::string method, target, body; std::map<std::string, std::string> headers; };

    int listen_fd = -1;
    uint16_t port = 0;
    std::thread thread;
    std::atomic<bool> stop{false};
    std::mutex mu;
    std::vector<Req> reqs;

    Server() {
        listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(listen_fd >= 0);
        int one = 1;
        assert(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
        sockaddr_in sa{};
        sa.sin_len = sizeof(sa);
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = 0;
        assert(::bind(listen_fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0);
        socklen_t sl = sizeof(sa);
        assert(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&sa), &sl) == 0);
        port = ntohs(sa.sin_port);
        assert(port != 0);
        assert(::listen(listen_fd, 16) == 0);
        thread = std::thread([this] { Loop(); });
    }
    ~Server() {
        stop.store(true);
        if (thread.joinable()) thread.join();
        if (listen_fd >= 0) ::close(listen_fd);
    }

    std::vector<Req> Reqs() { std::lock_guard<std::mutex> l(mu); return reqs; }

    static void SendAll(int fd, const std::string& data) {
        size_t off = 0;
        while (off < data.size()) {
            const ssize_t n = ::send(fd, data.data() + off, data.size() - off, 0);
            if (n <= 0) return;
            off += static_cast<size_t>(n);
        }
    }

    void Loop() {
        while (!stop.load()) {
            pollfd p{listen_fd, POLLIN, 0};
            const int r = ::poll(&p, 1, 50);
            if (r <= 0) continue;
            const int c = ::accept(listen_fd, nullptr, nullptr);
            if (c < 0) continue;
            Serve(c);
            ::close(c);
        }
    }

    void Serve(int fd) {
        struct timeval tv { 2, 0 };
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        std::string rx;
        char tmp[4096];
        size_t hdr_end = std::string::npos;
        while ((hdr_end = rx.find("\r\n\r\n")) == std::string::npos) {
            const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) return;
            rx.append(tmp, static_cast<size_t>(n));
            if (rx.size() > (1u << 20)) return;
        }
        Req rq;
        const std::string head = rx.substr(0, hdr_end);
        size_t eol = head.find("\r\n");
        const std::string first = head.substr(0, eol == std::string::npos ? head.size() : eol);
        size_t pos = (eol == std::string::npos) ? head.size() : eol + 2;
        {
            const size_t sp1 = first.find(' ');
            const size_t sp2 = first.find(' ', sp1 == std::string::npos ? 0 : sp1 + 1);
            if (sp1 == std::string::npos) return;
            rq.method = first.substr(0, sp1);
            rq.target = first.substr(sp1 + 1, sp2 == std::string::npos ? std::string::npos : sp2 - (sp1 + 1));
        }
        size_t content_length = 0;
        while (pos < head.size()) {
            eol = head.find("\r\n", pos);
            const std::string line = head.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
            pos = (eol == std::string::npos) ? head.size() : eol + 2;
            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string name = Lower(Trim(line.substr(0, colon)));
            const std::string value = Trim(line.substr(colon + 1));
            rq.headers[name] = value;
            if (name == "content-length") content_length = std::strtoull(value.c_str(), nullptr, 10);
        }
        while (rx.size() < hdr_end + 4 + content_length) {
            const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            rx.append(tmp, static_cast<size_t>(n));
        }
        rq.body = rx.substr(hdr_end + 4, content_length);
        { std::lock_guard<std::mutex> l(mu); reqs.push_back(rq); }

        const std::string path = rq.target.substr(0, rq.target.find('?'));
        if (rq.method == "POST" && path == "/echo") {
            SendAll(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " +
                            std::to_string(rq.body.size()) + "\r\n\r\n" + rq.body);
        } else if (path == "/hello") {
            const std::string body = "hello world";
            SendAll(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nX-Server-Tag: macky\r\nContent-Length: " +
                            std::to_string(body.size()) + "\r\n\r\n" + body);
        } else if (path == "/chunked") {
            SendAll(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "9\r\nchunk one\r\n9\r\nchunk two\r\n0\r\n\r\n");
        } else {
            SendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        }
    }
};

// --------------------------------------------------------------------------------------------------------------------
// Guest rig
// --------------------------------------------------------------------------------------------------------------------

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kW = kData, kW2 = kData + 0x800, kA = kData + 0x1000, kBuf = kData + 0x2000,
                   kBuf2 = kData + 0x5000, kLen = kData + 0x9000, kOpt = kData + 0x9200,
                   kUc = kData + 0x9400, kCustom = kData + 0x9800, kComp = kData + 0xA000;

constexpr uint32_t kUcSchemePtr = 8, kUcSchemeLen = 16, kUcScheme = 20, kUcHostPtr = 24, kUcHostLen = 32,
                   kUcPort = 36, kUcUserPtr = 40, kUcUserLen = 48, kUcPassPtr = 56, kUcPassLen = 64,
                   kUcPathPtr = 72, kUcPathLen = 80, kUcExtraPtr = 88, kUcExtraLen = 96;

struct Guest {
    std::unique_ptr<X64HybridExecutor> ex = std::make_unique<X64HybridExecutor>();
    Guest() {
        assert(ex->Reset());
        assert(ex->MapRegion(kCode, 0x1000, "code"));
        assert(ex->MapRegion(kData, 0x20000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(*ex, cfg);
        macky::RegisterX64WinInetShims(*ex);
        const uint8_t ret = 0xC3;
        assert(ex->WriteMem(kCode, &ret, 1));
        assert(ex->Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t C(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex->CallGuest(ex->AddImportTrampoline("wininet.dll", fn), a);
        assert(!ex->GuestCallFailed());
        return r;
    }
    uint32_t LastError() { uint32_t v = 0; assert(ex->ReadU32(ex->Teb() + 0x68, v)); return v; }
    void StrW(uint64_t va, const std::u16string& s) {
        if (!s.empty()) assert(ex->WriteMem(va, s.data(), 2 * s.size()));
        const uint16_t z = 0;
        assert(ex->WriteMem(va + 2 * s.size(), &z, 2));
    }
    void StrW(uint64_t va, const char16_t* s) { StrW(va, std::u16string(s)); }
    void StrA(uint64_t va, const std::string& s) {
        if (!s.empty()) assert(ex->WriteMem(va, s.data(), s.size()));
        const char z = 0;
        assert(ex->WriteMem(va + s.size(), &z, 1));
    }
    void StrA(uint64_t va, const char* s) { StrA(va, std::string(s)); }
    std::u16string W(uint64_t va, size_t max = 4096) {
        std::u16string s;
        for (size_t i = 0; i < max; ++i) {
            uint16_t c = 0;
            if (!ex->ReadMem(va + 2 * i, &c, 2) || !c) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }
    std::string A(uint64_t va, size_t max = 4096) {
        std::string s;
        for (size_t i = 0; i < max; ++i) {
            char c = 0;
            if (!ex->ReadMem(va + i, &c, 1) || !c) break;
            s.push_back(c);
        }
        return s;
    }
    uint32_t U32(uint64_t va) { uint32_t v = 0; assert(ex->ReadU32(va, v)); return v; }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex->ReadU64(va, v)); return v; }
    uint16_t U16(uint64_t va) { uint16_t v = 0; assert(ex->ReadMem(va, &v, 2)); return v; }
    std::string S8(uint64_t va, size_t n) {
        std::string s(n, 0);
        if (n) assert(ex->ReadMem(va, &s[0], n));
        return s;
    }
    std::u16string S16(uint64_t va, size_t n) {
        std::u16string s(n, 0);
        if (n) assert(ex->ReadMem(va, &s[0], 2 * n));
        return s;
    }
    void Zero(uint64_t va, size_t n) {
        std::vector<uint8_t> z(n, 0);
        assert(ex->WriteMem(va, z.data(), n));
    }
    void Fill(uint64_t va, size_t n, uint8_t b) {
        std::vector<uint8_t> z(n, b);
        assert(ex->WriteMem(va, z.data(), n));
    }
    // A guest function reached through an import trampoline: the shims call it with CallGuest.
    uint64_t Fn(const char* name, std::function<void(E&)> body) {
        ex->RegisterImport(std::string("test.dll!") + name, [body](macky::X64CpuState& cpu, E& e) {
            body(e);
            cpu.gpr[macky::X64CpuState::RAX] = 0;
            return true;
        });
        return ex->AddImportTrampoline("test.dll", name);
    }
};

uint64_t OpenSessionW(Guest& g, const char16_t* agent = u"macky-wininet-test/1.0") {
    g.StrW(kW, agent);
    const uint64_t s = g.C("InternetOpenW", {kW, wi::kOpenTypeDirect, 0, 0, 0});
    assert(s != 0 && g.LastError() == 0);
    return s;
}
uint64_t OpenSessionA(Guest& g, const char* agent = "macky-wininet-a/1.0") {
    g.StrA(kA, agent);
    const uint64_t s = g.C("InternetOpenA", {kA, wi::kOpenTypeDirect, 0, 0, 0});
    assert(s != 0 && g.LastError() == 0);
    return s;
}
uint64_t OpenConnectW(Guest& g, uint64_t ses, uint16_t port) {
    g.StrW(kW, u"127.0.0.1");
    const uint64_t c = g.C("InternetConnectW", {ses, kW, port, 0, 0, wi::kServiceHttp, 0, 0});
    assert(c != 0 && g.LastError() == 0);
    return c;
}
uint64_t OpenConnectA(Guest& g, uint64_t ses, uint16_t port) {
    g.StrA(kA, "127.0.0.1");
    const uint64_t c = g.C("InternetConnectA", {ses, kA, port, 0, 0, wi::kServiceHttp, 0, 0});
    assert(c != 0 && g.LastError() == 0);
    return c;
}
uint64_t OpenRequestW(Guest& g, uint64_t cn, const char16_t* verb, const char16_t* obj, uint32_t flags = 0) {
    g.StrW(kW, verb);
    g.StrW(kW2, obj);
    const uint64_t r = g.C("HttpOpenRequestW", {cn, kW, kW2, 0, 0, 0, flags, 0});
    assert(r != 0 && g.LastError() == 0);
    return r;
}
uint64_t OpenRequestA(Guest& g, uint64_t cn, const char* verb, const char* obj, uint32_t flags = 0) {
    g.StrA(kA, verb);
    g.StrA(kA + 0x100, obj);
    const uint64_t r = g.C("HttpOpenRequestA", {cn, kA, kA + 0x100, 0, 0, 0, flags, 0});
    assert(r != 0 && g.LastError() == 0);
    return r;
}

// HttpQueryInfoW string: first call with a zero-length buffer (ERROR_INSUFFICIENT_BUFFER + required bytes), then the
// value. For HTTP_QUERY_CUSTOM the header name sits in the caller's buffer on input (WinINet has no separate name
// argument), so the probe reuses kCustom with length 0 and the result lands in kCustom.
std::u16string QueryInfoW(Guest& g, uint64_t rq, uint32_t level, const char16_t* name = nullptr) {
    const uint64_t buf = name ? kCustom : kBuf;
    if (name) g.StrW(kCustom, name);
    g.ex->WriteU32(kLen, 0);
    assert(g.C("HttpQueryInfoW", {rq, level, buf, kLen, 0}) == 0);
    assert(g.LastError() == wi::kErrInsufficientBuffer);
    const uint32_t need = g.U32(kLen);
    assert(need >= 2 && need <= 0x4000);
    g.ex->WriteU32(kLen, need);
    if (name) g.StrW(kCustom, name);
    assert(g.C("HttpQueryInfoW", {rq, level, buf, kLen, 0}) == 1);
    assert(g.U32(kLen) <= need - 2);
    return g.W(buf);
}
std::string QueryInfoA(Guest& g, uint64_t rq, uint32_t level, const char* name = nullptr) {
    const uint64_t buf = name ? kCustom : kBuf;
    if (name) g.StrA(kCustom, name);
    g.ex->WriteU32(kLen, 0);
    assert(g.C("HttpQueryInfoA", {rq, level, buf, kLen, 0}) == 0);
    assert(g.LastError() == wi::kErrInsufficientBuffer);
    const uint32_t need = g.U32(kLen);
    assert(need >= 1 && need <= 0x4000);
    g.ex->WriteU32(kLen, need);
    if (name) g.StrA(kCustom, name);
    assert(g.C("HttpQueryInfoA", {rq, level, buf, kLen, 0}) == 1);
    assert(g.U32(kLen) <= need - 1);
    return g.A(buf);
}

// FLAG_NUMBER query: four-byte DWORD, two-step sizing.
uint32_t QueryInfoNum(Guest& g, const char* fn, uint64_t rq, uint32_t level) {
    g.ex->WriteU32(kLen, 0);
    assert(g.C(fn, {rq, level | wi::kQueryFlagNumber, kBuf, kLen, 0}) == 0);
    assert(g.LastError() == wi::kErrInsufficientBuffer && g.U32(kLen) == 4);
    g.ex->WriteU32(kLen, 4);
    assert(g.C(fn, {rq, level | wi::kQueryFlagNumber, kBuf, kLen, 0}) == 1);
    assert(g.U32(kLen) == 4);
    return g.U32(kBuf);
}

std::string ReadAll(Guest& g, uint64_t rq, uint32_t chunk = 7) {
    std::string acc;
    for (;;) {
        g.ex->WriteU32(kLen, 0xFFFFFFFFu);
        assert(g.C("InternetReadFile", {rq, kBuf2, chunk, kLen}) == 1);
        const uint32_t got = g.U32(kLen);
        if (!got) break;
        assert(got <= chunk);
        acc += g.S8(kBuf2, got);
    }
    return acc;
}

bool Contains(const std::vector<uint32_t>& v, uint32_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }
bool HasInOrder(const std::vector<uint32_t>& seen, std::initializer_list<uint32_t> want) {
    size_t i = 0;
    for (uint32_t s : seen) {
        if (i < want.size() && s == *(want.begin() + static_cast<std::ptrdiff_t>(i))) ++i;
    }
    return i == want.size();
}

// --------------------------------------------------------------------------------------------------------------------
// Tests
// --------------------------------------------------------------------------------------------------------------------

void TestWideFlow(Guest& g, Server& srv, uint16_t port) {
    // InternetOpenW validation
    g.StrW(kW, u"agent");
    assert(g.C("InternetOpenW", {kW, 9, 0, 0, 0}) == 0 && g.LastError() == wi::kErrInvalidParameter);

    const uint64_t ses = OpenSessionW(g);
    // InternetConnectW validation
    g.StrW(kW, u"");
    assert(g.C("InternetConnectW", {ses, kW, port, 0, 0, wi::kServiceHttp, 0, 0}) == 0 &&
           g.LastError() == wi::kErrInvalidParameter);
    g.StrW(kW, u"127.0.0.1");
    assert(g.C("InternetConnectW", {ses + 100, kW, port, 0, 0, wi::kServiceHttp, 0, 0}) == 0 &&
           g.LastError() == wi::kErrInvalidHandle);
    assert(g.C("InternetConnectW", {ses, kW, port, 0, 0, 1, 0, 0}) == 0 &&
           g.LastError() == wi::kErrProtocolNotFound);

    const uint64_t cn = OpenConnectW(g, ses, port);
    // HttpOpenRequestW handle type validation
    g.StrW(kW, u"GET");
    assert(g.C("HttpOpenRequestW", {ses, kW, 0, 0, 0, 0, 0, 0}) == 0 &&
           g.LastError() == wi::kErrIncorrectHandleType);

    const uint64_t rq = OpenRequestW(g, cn, u"GET", u"/hello");

    // header modifiers: ADD|REPLACE replaces, ADD_IF_NEW errors on duplicates, invalid line rejected
    g.StrW(kW, u"X-Test: one\r\n");
    assert(g.C("HttpAddRequestHeadersW", {rq, kW, ~0ull, wi::kAddreqAdd | wi::kAddreqReplace}) == 1);
    g.StrW(kW, u"X-Test: two");
    assert(g.C("HttpAddRequestHeadersW", {rq, kW, 11, wi::kAddreqAdd | wi::kAddreqReplace}) == 1);
    g.StrW(kW, u"X-Test: three");
    assert(g.C("HttpAddRequestHeadersW", {rq, kW, ~0ull, wi::kAddreqAdd | wi::kAddreqAddIfNew}) == 0 &&
           g.LastError() == wi::kErrHeaderAlreadyExists);
    g.StrW(kW, u"NoColonHere");
    assert(g.C("HttpAddRequestHeadersW", {rq, kW, ~0ull, wi::kAddreqAdd}) == 0 &&
           g.LastError() == wi::kErrInvalidHeader);

    // HttpQueryInfo before HttpSendRequest is an incorrect handle state
    g.ex->WriteU32(kLen, 16);
    assert(g.C("HttpQueryInfoW", {rq, wi::kQueryStatusCode | wi::kQueryFlagNumber, kBuf, kLen, 0}) == 0 &&
           g.LastError() == wi::kErrIncorrectHandleState);

    assert(g.C("HttpSendRequestW", {rq, 0, 0, 0, 0}) == 1);
    // HttpAddRequestHeaders after HttpSendRequest is an incorrect handle state
    g.StrW(kW, u"X-Late: 1");
    assert(g.C("HttpAddRequestHeadersW", {rq, kW, ~0ull, wi::kAddreqAdd}) == 0 &&
           g.LastError() == wi::kErrIncorrectHandleState);

    // the server got the request headers: replaced X-Test, auto User-Agent and Host with the ephemeral port
    {
        const auto rs = srv.Reqs();
        assert(!rs.empty());
        const auto& h = rs.back().headers;
        assert(rs.back().method == "GET" && rs.back().target == "/hello");
        assert(h.at("x-test") == "two");
        assert(h.at("user-agent") == "macky-wininet-test/1.0");
        assert(h.at("host") == "127.0.0.1:" + std::to_string(port));
        assert(h.at("connection") == "Keep-Alive");
    }

    // HttpQueryInfoW: STATUS_CODE | FLAG_NUMBER, then the string flavors
    assert(QueryInfoNum(g, "HttpQueryInfoW", rq, wi::kQueryStatusCode) == 200);
    assert(QueryInfoW(g, rq, wi::kQueryStatusCode) == u"200");
    assert(QueryInfoW(g, rq, wi::kQueryStatusText) == u"OK");
    assert(QueryInfoW(g, rq, wi::kQueryVersion) == u"HTTP/1.1");
    assert(QueryInfoW(g, rq, wi::kQueryContentType) == u"text/plain");
    assert(QueryInfoW(g, rq, wi::kQueryRequestMethod) == u"GET");

    // RAW_HEADERS_CRLF
    {
        const std::u16string raw = QueryInfoW(g, rq, wi::kQueryRawHeadersCrlf);
        assert(raw.find(u"HTTP/1.1 200 OK\r\n") == 0);
        assert(raw.find(u"Content-Type: text/plain\r\n") != std::u16string::npos);
        assert(raw.find(u"X-Server-Tag: macky\r\n") != std::u16string::npos);
        assert(raw.size() >= 4 && raw.substr(raw.size() - 4) == u"\r\n\r\n");
    }
    // RAW_HEADERS (NUL-separated)
    {
        g.ex->WriteU32(kLen, 0);
        assert(g.C("HttpQueryInfoW", {rq, wi::kQueryRawHeaders, 0, kLen, 0}) == 0 &&
               g.LastError() == wi::kErrInsufficientBuffer);
        const uint32_t need = g.U32(kLen);
        assert(need > 20 && need <= 0x4000);
        g.ex->WriteU32(kLen, need);
        assert(g.C("HttpQueryInfoW", {rq, wi::kQueryRawHeaders, kBuf, kLen, 0}) == 1);
        const uint32_t got = g.U32(kLen);
        assert(got > 60 && got % 2 == 0 && got <= need);
        const std::u16string raw = g.S16(kBuf, got / 2);
        assert(raw.compare(0, 15, u"HTTP/1.1 200 OK") == 0);
        assert(raw[15] == 0); // lines are NUL-separated in this flavor
        assert(raw.find(u"Content-Type: text/plain") != std::u16string::npos);
        assert(raw.find(u"X-Server-Tag: macky") != std::u16string::npos);
    }
    // CUSTOM (name in the buffer, output overwrites it)
    assert(QueryInfoW(g, rq, wi::kQueryCustom, u"X-Server-Tag") == u"macky");
    g.StrW(kCustom, u"X-Missing");
    g.ex->WriteU32(kLen, 64);
    assert(g.C("HttpQueryInfoW", {rq, wi::kQueryCustom, kCustom, kLen, 0}) == 0 &&
           g.LastError() == wi::kErrHeaderNotFound);
    // CONTENT_LENGTH as text and as NUMBER
    assert(QueryInfoW(g, rq, wi::kQueryContentLength) == u"11");
    assert(QueryInfoNum(g, "HttpQueryInfoW", rq, wi::kQueryContentLength) == 11);
    // HTTP_QUERY_FLAG_REQUEST_HEADERS surfaces the request headers
    assert(QueryInfoW(g, rq, wi::kQueryCustom | wi::kQueryFlagRequestHeaders, u"X-Test") == u"two");

    // body via InternetReadFile, then EOF (0 bytes, still TRUE)
    g.ex->WriteU32(kLen, 0xDEADBEEF);
    assert(g.C("InternetReadFile", {rq, kBuf2, 64, kLen}) == 1 && g.U32(kLen) == 11);
    assert(g.S8(kBuf2, 11) == "hello world");
    g.ex->WriteU32(kLen, 0xFF);
    assert(g.C("InternetReadFile", {rq, kBuf2, 64, kLen}) == 1 && g.U32(kLen) == 0);
    g.ex->WriteU32(kLen, 0xFFFF);
    assert(g.C("InternetReadFile", {rq, kBuf2, 64, kLen}) == 1 && g.U32(kLen) == 0);

    // InternetQueryOptionW: handle type / parent
    g.ex->WriteU32(kLen, 4);
    assert(g.C("InternetQueryOptionW", {ses, wi::kOptionHandleType, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == wi::kHandleTypeInternet && g.U32(kLen) == 4);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("InternetQueryOptionW", {cn, wi::kOptionHandleType, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == wi::kHandleTypeConnectHttp);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("InternetQueryOptionW", {rq, wi::kOptionHandleType, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == wi::kHandleTypeHttpRequest);
    g.ex->WriteU32(kLen, 8);
    assert(g.C("InternetQueryOptionW", {rq, wi::kOptionParentHandle, kBuf, kLen}) == 1 && g.U64(kBuf) == cn);
    g.ex->WriteU32(kLen, 8);
    assert(g.C("InternetQueryOptionW", {ses, wi::kOptionParentHandle, kBuf, kLen}) == 1 && g.U64(kBuf) == 0);

    // URL query, two-step buffer sizing
    g.ex->WriteU32(kLen, 0);
    assert(g.C("InternetQueryOptionW", {rq, wi::kOptionUrl, 0, kLen}) == 0 &&
           g.LastError() == wi::kErrInsufficientBuffer);
    {
        const uint32_t need = g.U32(kLen);
        g.ex->WriteU32(kLen, need);
        assert(g.C("InternetQueryOptionW", {rq, wi::kOptionUrl, kBuf, kLen}) == 1);
        const std::u16string url = u"http://127.0.0.1:" + Widen(std::to_string(port)) + u"/hello";
        assert(g.W(kBuf) == url && g.U32(kLen) == url.size() * 2);
    }

    // USER_AGENT option query + set (W)
    g.ex->WriteU32(kLen, 0);
    assert(g.C("InternetQueryOptionW", {ses, wi::kOptionUserAgent, 0, kLen}) == 0 &&
           g.LastError() == wi::kErrInsufficientBuffer);
    {
        const uint32_t need = g.U32(kLen);
        g.ex->WriteU32(kLen, need);
        assert(g.C("InternetQueryOptionW", {ses, wi::kOptionUserAgent, kBuf, kLen}) == 1);
        assert(g.W(kBuf) == u"macky-wininet-test/1.0");
    }
    {
        const std::u16string ua = u"macky-ua/2";
        g.StrW(kOpt, ua);
        assert(g.C("InternetSetOptionW", {ses, wi::kOptionUserAgent, kOpt, (ua.size() + 1) * 2}) == 1);
        g.ex->WriteU32(kLen, 0);
        assert(g.C("InternetQueryOptionW", {ses, wi::kOptionUserAgent, 0, kLen}) == 0 &&
               g.LastError() == wi::kErrInsufficientBuffer);
        const uint32_t need = g.U32(kLen);
        assert(need == (ua.size() + 1) * 2);
        g.ex->WriteU32(kLen, need);
        assert(g.C("InternetQueryOptionW", {ses, wi::kOptionUserAgent, kBuf, kLen}) == 1);
        assert(g.W(kBuf) == ua && g.U32(kLen) == ua.size() * 2);
    }

    // timeouts: set then query back
    g.ex->WriteU32(kOpt, 5000);
    assert(g.C("InternetSetOptionW", {ses, wi::kOptionConnectTimeout, kOpt, 4}) == 1);
    g.ex->WriteU32(kOpt, 4000);
    assert(g.C("InternetSetOptionW", {ses, wi::kOptionSendTimeout, kOpt, 4}) == 1);
    g.ex->WriteU32(kOpt, 3000);
    assert(g.C("InternetSetOptionW", {ses, wi::kOptionReceiveTimeout, kOpt, 4}) == 1);
    for (auto [opt, want] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
             {wi::kOptionConnectTimeout, 5000}, {wi::kOptionSendTimeout, 4000},
             {wi::kOptionReceiveTimeout, 3000}}) {
        g.ex->WriteU32(kLen, 4);
        assert(g.C("InternetQueryOptionW", {ses, opt, kBuf, kLen}) == 1 && g.U32(kBuf) == want && g.U32(kLen) == 4);
    }

    // CONTEXT_VALUE set/query
    g.ex->WriteU64(kOpt, 0x1122334455667788ull);
    assert(g.C("InternetSetOptionW", {rq, wi::kOptionContextValue, kOpt, 8}) == 1);
    g.ex->WriteU32(kLen, 8);
    assert(g.C("InternetQueryOptionW", {rq, wi::kOptionContextValue, kBuf, kLen}) == 1 &&
           g.U64(kBuf) == 0x1122334455667788ull);

    // SECURITY_FLAGS on a request: accepted ignore bits, unknown bits rejected
    g.ex->WriteU32(kOpt, wi::kSecurityFlagIgnoreCertCnInvalid | wi::kSecurityFlagIgnoreCertDateInvalid);
    assert(g.C("InternetSetOptionW", {rq, wi::kOptionSecurityFlags, kOpt, 4}) == 1);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("InternetQueryOptionW", {rq, wi::kOptionSecurityFlags, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == (wi::kSecurityFlagIgnoreCertCnInvalid | wi::kSecurityFlagIgnoreCertDateInvalid));
    g.ex->WriteU32(kOpt, 0x80000000u);
    assert(g.C("InternetSetOptionW", {rq, wi::kOptionSecurityFlags, kOpt, 4}) == 0 &&
           g.LastError() == wi::kErrInvalidParameter);

    // unknown options / wrong handle types / invalid handles
    assert(g.C("InternetSetOptionW", {ses, 9999, kOpt, 4}) == 0 && g.LastError() == wi::kErrInvalidOption);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("InternetQueryOptionW", {ses, 9999, kBuf, kLen}) == 0 && g.LastError() == wi::kErrInvalidOption);
    g.ex->WriteU32(kOpt, 1000);
    assert(g.C("InternetSetOptionW", {cn, wi::kOptionConnectTimeout, kOpt, 4}) == 0 &&
           g.LastError() == wi::kErrIncorrectHandleType);
    assert(g.C("InternetSetOptionW", {ses + 100, wi::kOptionConnectTimeout, kOpt, 4}) == 0 &&
           g.LastError() == wi::kErrInvalidHandle);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("InternetQueryOptionW", {ses + 100, wi::kOptionConnectTimeout, kBuf, kLen}) == 0 &&
           g.LastError() == wi::kErrInvalidHandle);

    // close: request, connect, session; double close fails with ERROR_INVALID_HANDLE
    assert(g.C("InternetCloseHandle", {rq}) == 1);
    assert(g.C("InternetCloseHandle", {rq}) == 0 && g.LastError() == wi::kErrInvalidHandle);
    assert(g.C("InternetCloseHandle", {cn}) == 1);
    assert(g.C("InternetCloseHandle", {ses}) == 1);
}

void TestAnsiFlow(Guest& g, Server& srv, uint16_t port) {
    const uint64_t ses = OpenSessionA(g);
    const uint64_t cn = OpenConnectA(g, ses, port);
    const uint64_t rq = OpenRequestA(g, cn, "GET", "/hello");

    // HttpAddRequestHeadersA: null-terminated (dwHeadersLength == -1)
    g.StrA(kA + 0x200, "X-Ansi: yes\r\n");
    assert(g.C("HttpAddRequestHeadersA", {rq, kA + 0x200, ~0u, wi::kAddreqAdd | wi::kAddreqReplace}) == 1);

    // HttpSendRequestA with an extra header passed at send time (null-terminated)
    g.StrA(kA + 0x300, "X-Send: 1\r\n");
    assert(g.C("HttpSendRequestA", {rq, kA + 0x300, ~0u, 0, 0}) == 1);
    {
        const auto rs = srv.Reqs();
        assert(!rs.empty());
        const auto& h = rs.back().headers;
        assert(rs.back().method == "GET" && rs.back().target == "/hello");
        assert(h.at("x-ansi") == "yes");
        assert(h.at("x-send") == "1");
        assert(h.at("user-agent") == "macky-wininet-a/1.0");
    }

    // HttpQueryInfoA
    assert(QueryInfoNum(g, "HttpQueryInfoA", rq, wi::kQueryStatusCode) == 200);
    assert(QueryInfoA(g, rq, wi::kQueryStatusCode) == "200");
    assert(QueryInfoA(g, rq, wi::kQueryStatusText) == "OK");
    assert(QueryInfoA(g, rq, wi::kQueryContentType) == "text/plain");
    assert(QueryInfoA(g, rq, wi::kQueryContentLength) == "11");
    assert(QueryInfoA(g, rq, wi::kQueryCustom, "X-Server-Tag") == "macky");
    assert(QueryInfoA(g, rq, wi::kQueryCustom | wi::kQueryFlagRequestHeaders, "X-Ansi") == "yes");
    {
        const std::string raw = QueryInfoA(g, rq, wi::kQueryRawHeadersCrlf);
        assert(raw.find("HTTP/1.1 200 OK\r\n") == 0);
        assert(raw.find("Content-Type: text/plain\r\n") != std::string::npos);
        assert(raw.find("X-Server-Tag: macky\r\n") != std::string::npos);
        assert(raw.size() >= 4 && raw.substr(raw.size() - 4) == "\r\n\r\n");
    }

    // body
    assert(ReadAll(g, rq) == "hello world");

    // InternetQueryOptionA: handle type and URL
    g.ex->WriteU32(kLen, 4);
    assert(g.C("InternetQueryOptionA", {rq, wi::kOptionHandleType, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == wi::kHandleTypeHttpRequest);
    g.ex->WriteU32(kLen, 0);
    assert(g.C("InternetQueryOptionA", {rq, wi::kOptionUrl, 0, kLen}) == 0 &&
           g.LastError() == wi::kErrInsufficientBuffer);
    {
        const uint32_t need = g.U32(kLen);
        g.ex->WriteU32(kLen, need);
        assert(g.C("InternetQueryOptionA", {rq, wi::kOptionUrl, kBuf, kLen}) == 1);
        const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/hello";
        assert(g.A(kBuf) == url && g.U32(kLen) == url.size());
    }

    // InternetSetOptionA timeout + query back
    g.ex->WriteU32(kOpt, 1234);
    assert(g.C("InternetSetOptionA", {ses, wi::kOptionConnectTimeout, kOpt, 4}) == 1);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("InternetQueryOptionA", {ses, wi::kOptionConnectTimeout, kBuf, kLen}) == 1 && g.U32(kBuf) == 1234);

    assert(g.C("InternetCloseHandle", {rq}) == 1);
    assert(g.C("InternetCloseHandle", {cn}) == 1);
    assert(g.C("InternetCloseHandle", {ses}) == 1);
}

void TestPostEcho(Guest& g, Server& srv, uint16_t port) {
    const uint64_t ses = OpenSessionW(g);
    const uint64_t cn = OpenConnectW(g, ses, port);

    // Wide POST with body in HttpSendRequestW
    {
        const uint64_t rq = OpenRequestW(g, cn, u"POST", u"/echo");
        g.StrW(kW, u"Content-Type: text/plain");
        assert(g.C("HttpAddRequestHeadersW", {rq, kW, ~0ull, wi::kAddreqAdd | wi::kAddreqReplace}) == 1);
        const std::string payload = "hello write";
        assert(g.ex->WriteMem(kBuf2, payload.data(), payload.size()));
        assert(g.C("HttpSendRequestW", {rq, 0, 0, kBuf2, payload.size()}) == 1);
        {
            const auto rs = srv.Reqs();
            assert(!rs.empty());
            const auto& r = rs.back();
            assert(r.method == "POST" && r.target == "/echo");
            assert(r.body == payload);
            assert(r.headers.at("content-length") == std::to_string(payload.size()));
            assert(r.headers.at("content-type") == "text/plain");
        }
        assert(QueryInfoNum(g, "HttpQueryInfoW", rq, wi::kQueryStatusCode) == 200);
        assert(QueryInfoNum(g, "HttpQueryInfoW", rq, wi::kQueryContentLength) == payload.size());
        assert(QueryInfoW(g, rq, wi::kQueryContentLength) == Widen(std::to_string(payload.size())));
        assert(ReadAll(g, rq) == payload);
        assert(g.C("InternetCloseHandle", {rq}) == 1);
    }
    // ANSI POST with headers at send time and body in HttpSendRequestA
    {
        const uint64_t rq = OpenRequestA(g, cn, "POST", "/echo");
        g.StrA(kA + 0x200, "Content-Type: text/plain\r\n");
        const std::string payload = "ansi body";
        assert(g.ex->WriteMem(kBuf2, payload.data(), payload.size()));
        assert(g.C("HttpSendRequestA", {rq, kA + 0x200, ~0u, kBuf2, payload.size()}) == 1);
        {
            const auto rs = srv.Reqs();
            const auto& r = rs.back();
            assert(r.method == "POST" && r.target == "/echo");
            assert(r.body == payload);
            assert(r.headers.at("content-length") == std::to_string(payload.size()));
            assert(r.headers.at("content-type") == "text/plain");
        }
        assert(QueryInfoNum(g, "HttpQueryInfoA", rq, wi::kQueryStatusCode) == 200);
        assert(QueryInfoA(g, rq, wi::kQueryContentLength) == std::to_string(payload.size()));
        assert(ReadAll(g, rq) == payload);
        assert(g.C("InternetCloseHandle", {rq}) == 1);
    }

    assert(g.C("InternetCloseHandle", {cn}) == 1);
    assert(g.C("InternetCloseHandle", {ses}) == 1);
}

void TestChunkedAndDataAvailable(Guest& g, Server& srv, uint16_t port) {
    const uint64_t ses = OpenSessionW(g);
    const uint64_t cn = OpenConnectW(g, ses, port);
    const uint64_t rq = OpenRequestW(g, cn, u"GET", u"/chunked");
    assert(g.C("HttpSendRequestW", {rq, 0, 0, 0, 0}) == 1);
    assert(QueryInfoW(g, rq, wi::kQueryTransferEncoding) == u"chunked");
    assert(QueryInfoNum(g, "HttpQueryInfoW", rq, wi::kQueryStatusCode) == 200);

    // InternetQueryDataAvailable peeks the buffered body
    g.ex->WriteU32(kLen, 0xDEADBEEF);
    assert(g.C("InternetQueryDataAvailable", {rq, kLen, 0, 0}) == 1);
    const uint32_t avail = g.U32(kLen);
    assert(avail > 0 && avail <= 64);

    assert(ReadAll(g, rq) == "chunk onechunk two");
    // at EOF QueryDataAvailable reports 0
    g.ex->WriteU32(kLen, 0xFFFF);
    assert(g.C("InternetQueryDataAvailable", {rq, kLen, 0, 0}) == 1 && g.U32(kLen) == 0);

    assert(g.C("InternetCloseHandle", {rq}) == 1);
    assert(g.C("InternetCloseHandle", {cn}) == 1);
    assert(g.C("InternetCloseHandle", {ses}) == 1);
}

void TestSiblings(Guest& g, uint16_t port) {
    const uint64_t ses = OpenSessionW(g);
    const uint64_t cn = OpenConnectW(g, ses, port);
    const uint64_t rq = OpenRequestW(g, cn, u"GET", u"/hello");

    // InternetWriteFile / InternetQueryDataAvailable on a request that has not sent anything yet
    g.ex->WriteU32(kLen, 0xDEADBEEF);
    assert(g.C("InternetWriteFile", {rq, kBuf2, 5, kLen}) == 0 &&
           g.LastError() == wi::kErrIncorrectHandleState);
    assert(g.C("InternetQueryDataAvailable", {rq, kLen, 0, 0}) == 0 &&
           g.LastError() == wi::kErrIncorrectHandleState);
    // validation: null output pointer, invalid handle, wrong handle type
    assert(g.C("InternetWriteFile", {rq, kBuf2, 5, 0}) == 0 && g.LastError() == wi::kErrInvalidParameter);
    assert(g.C("InternetWriteFile", {rq + 100, kBuf2, 5, kLen}) == 0 && g.LastError() == wi::kErrInvalidHandle);
    assert(g.C("InternetWriteFile", {cn, kBuf2, 5, kLen}) == 0 &&
           g.LastError() == wi::kErrIncorrectHandleType);
    assert(g.C("InternetQueryDataAvailable", {rq, 0, 0, 0}) == 0 &&
           g.LastError() == wi::kErrInvalidParameter);

    // After HttpSendRequest the whole body is already on the wire and the response is received
    assert(g.C("HttpSendRequestW", {rq, 0, 0, 0, 0}) == 1);
    assert(g.C("InternetWriteFile", {rq, kBuf2, 5, kLen}) == 0 &&
           g.LastError() == wi::kErrIncorrectHandleState);
    assert(ReadAll(g, rq) == "hello world");

    assert(g.C("InternetCloseHandle", {rq}) == 1);
    assert(g.C("InternetCloseHandle", {cn}) == 1);
    assert(g.C("InternetCloseHandle", {ses}) == 1);
}

void TestStatusCallback(Guest& g, uint16_t port) {
    std::vector<uint32_t> seen;
    const uint64_t cb = g.Fn("StatusCallback", [&](E& e) {
        seen.push_back(static_cast<uint32_t>(e.Arg(2)));
    });

    const uint64_t ses = OpenSessionW(g);
    // invalid handle returns INTERNET_INVALID_STATUS_CALLBACK with ERROR_INVALID_HANDLE
    assert(g.C("InternetSetStatusCallbackW", {ses + 100, cb}) == wi::kInvalidStatusCallback);
    assert(g.LastError() == wi::kErrInvalidHandle);
    // setting returns the previous callback (initially none)
    assert(g.C("InternetSetStatusCallbackW", {ses, cb}) == 0);

    // InternetConnectW fires HANDLE_CREATED on the session and inherits the callback
    const uint64_t cn = OpenConnectW(g, ses, port);
    assert(Contains(seen, wi::kStatusHandleCreated));
    // setting the callback again on the child returns the inherited one
    assert(g.C("InternetSetStatusCallbackW", {cn, cb}) == cb);

    const uint64_t rq = OpenRequestW(g, cn, u"GET", u"/hello");
    seen.clear();
    assert(g.C("HttpSendRequestW", {rq, 0, 0, 0, 0}) == 1);
    assert(ReadAll(g, rq) == "hello world");
    assert(g.C("InternetCloseHandle", {rq}) == 1);
    assert(HasInOrder(seen, {wi::kStatusResolvingName, wi::kStatusNameResolved,
                             wi::kStatusConnectingToServer, wi::kStatusConnectedToServer,
                             wi::kStatusSendingRequest, wi::kStatusRequestSent,
                             wi::kStatusReceivingResponse, wi::kStatusResponseReceived,
                             wi::kStatusHandleClosing}));
    assert(!Contains(seen, wi::kStatusRequestComplete)); // no async worker thread

    // ANSI variant: clearing returns the previous callback, setting it again returns none
    assert(g.C("InternetSetStatusCallbackA", {ses, 0}) == cb);
    assert(g.C("InternetSetStatusCallbackA", {ses, cb}) == 0);
    assert(g.C("InternetCloseHandle", {cn}) == 1);
    assert(g.C("InternetCloseHandle", {ses}) == 1);
}

std::u16string CompW(Guest& g, uint64_t uc, uint32_t ptr_off, uint32_t len_off) {
    const uint64_t p = g.U64(uc + ptr_off);
    const uint32_t l = g.U32(uc + len_off);
    assert(p != 0);
    if (!l) return {};
    return g.S16(p, l);
}

std::string CompA(Guest& g, uint64_t uc, uint32_t ptr_off, uint32_t len_off) {
    const uint64_t p = g.U64(uc + ptr_off);
    const uint32_t l = g.U32(uc + len_off);
    assert(p != 0);
    if (!l) return {};
    return g.S8(p, l);
}

void TestCrackUrl(Guest& g) {
    // ---- URL_COMPONENTSW, point-into mode (all lpsz pointers NULL, lengths 0) ---------------------------------------
    {
        const std::u16string url = u"http://user:pass@127.0.0.1:8080/path/to?q=1";
        g.StrW(kW, url);
        g.Zero(kUc, wi::kUrlComponentsSize);
        g.ex->WriteU32(kUc, wi::kUrlComponentsSize);
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 1);
        assert(g.U32(kUc + kUcScheme) == static_cast<uint32_t>(wi::kSchemeHttp));
        assert(g.U16(kUc + kUcPort) == 8080);
        assert(CompW(g, kUc, kUcSchemePtr, kUcSchemeLen) == u"http");
        assert(CompW(g, kUc, kUcUserPtr, kUcUserLen) == u"user");
        assert(CompW(g, kUc, kUcPassPtr, kUcPassLen) == u"pass");
        assert(CompW(g, kUc, kUcHostPtr, kUcHostLen) == u"127.0.0.1");
        assert(CompW(g, kUc, kUcPathPtr, kUcPathLen) == u"/path/to");
        assert(CompW(g, kUc, kUcExtraPtr, kUcExtraLen) == u"?q=1");
        // the pointers point INTO the URL buffer in this mode
        assert(g.U64(kUc + kUcSchemePtr) == kW);
        assert(g.U64(kUc + kUcPathPtr) == kW + 2 * url.find(u'/', 7));
    }
    // https with default port 443 and no userinfo (wininet INTERNET_SCHEME_HTTPS == 4)
    {
        g.StrW(kW, u"https://example.com/a");
        g.Zero(kUc, wi::kUrlComponentsSize);
        g.ex->WriteU32(kUc, wi::kUrlComponentsSize);
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 1);
        assert(g.U32(kUc + kUcScheme) == static_cast<uint32_t>(wi::kSchemeHttps));
        assert(g.U16(kUc + kUcPort) == 443);
        assert(CompW(g, kUc, kUcHostPtr, kUcHostLen) == u"example.com");
        assert(CompW(g, kUc, kUcPathPtr, kUcPathLen) == u"/a");
        assert(g.U32(kUc + kUcExtraLen) == 0);
        assert(g.U32(kUc + kUcUserLen) == 0 && g.U32(kUc + kUcPassLen) == 0);
    }
    // URL_COMPONENTSW copy mode: buffers filled, lengths in WCHARs exclude the null; too small ->
    // ERROR_INSUFFICIENT_BUFFER with the required length (including the null)
    {
        auto setup = [&](uint32_t path_len) {
            g.Zero(kUc, wi::kUrlComponentsSize);
            g.ex->WriteU32(kUc, wi::kUrlComponentsSize);
            g.ex->WriteU64(kUc + kUcHostPtr, kComp);
            g.ex->WriteU32(kUc + kUcHostLen, 16);
            g.ex->WriteU64(kUc + kUcPathPtr, kComp + 0x100);
            g.ex->WriteU32(kUc + kUcPathLen, path_len);
        };
        g.StrW(kW, u"http://host:81/p?x");
        setup(2); // too small for "/p"
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrInsufficientBuffer);
        assert(g.U32(kUc + kUcPathLen) == 3);
        assert(g.U32(kUc + kUcHostLen) == 4 && g.W(kComp) == u"host");
        setup(16);
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 1);
        assert(g.U32(kUc + kUcHostLen) == 4 && g.W(kComp) == u"host");
        assert(g.U32(kUc + kUcPathLen) == 2 && g.W(kComp + 0x100) == u"/p");
        // components left NULL still point into the URL
        assert(g.U64(kUc + kUcExtraPtr) == kW + 2 * g.W(kW).find(u'?'));
        assert(g.U32(kUc + kUcExtraLen) == 2);
    }
    // ---- URL_COMPONENTSA (same 104-byte layout, pointers to ANSI bytes, lengths in bytes) ---------------------------
    {
        const std::string url = "http://example.com:81/p?x";
        g.StrA(kA, url);
        g.Zero(kUc, wi::kUrlComponentsSize);
        g.ex->WriteU32(kUc, wi::kUrlComponentsSize);
        assert(g.C("InternetCrackUrlA", {kA, 0, 0, kUc}) == 1);
        assert(g.U32(kUc + kUcScheme) == static_cast<uint32_t>(wi::kSchemeHttp));
        assert(g.U16(kUc + kUcPort) == 81);
        assert(CompA(g, kUc, kUcSchemePtr, kUcSchemeLen) == "http");
        assert(CompA(g, kUc, kUcHostPtr, kUcHostLen) == "example.com");
        assert(CompA(g, kUc, kUcPathPtr, kUcPathLen) == "/p");
        assert(CompA(g, kUc, kUcExtraPtr, kUcExtraLen) == "?x");
        assert(g.U64(kUc + kUcSchemePtr) == kA);
        assert(g.U64(kUc + kUcPathPtr) == kA + url.find('/', 7));
    }
    // URL_COMPONENTSA copy mode
    {
        const std::string url = "http://host:81/p?x";
        g.StrA(kA, url);
        auto setup = [&](uint32_t path_len) {
            g.Zero(kUc, wi::kUrlComponentsSize);
            g.ex->WriteU32(kUc, wi::kUrlComponentsSize);
            g.ex->WriteU64(kUc + kUcHostPtr, kComp);
            g.ex->WriteU32(kUc + kUcHostLen, 16);
            g.ex->WriteU64(kUc + kUcPathPtr, kComp + 0x100);
            g.ex->WriteU32(kUc + kUcPathLen, path_len);
        };
        setup(2);
        assert(g.C("InternetCrackUrlA", {kA, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrInsufficientBuffer);
        assert(g.U32(kUc + kUcPathLen) == 3);
        setup(16);
        assert(g.C("InternetCrackUrlA", {kA, 0, 0, kUc}) == 1);
        assert(g.U32(kUc + kUcHostLen) == 4 && g.A(kComp) == "host");
        assert(g.U32(kUc + kUcPathLen) == 2 && g.A(kComp + 0x100) == "/p");
    }
    // error cases
    {
        g.StrW(kW, u"zzz://host/");
        g.Zero(kUc, wi::kUrlComponentsSize);
        g.ex->WriteU32(kUc, wi::kUrlComponentsSize);
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrUnrecognizedScheme);
        g.StrW(kW, u"http//host/");
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrInvalidUrl);
        g.StrW(kW, u"http:/host/");
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrInvalidUrl);
        g.StrW(kW, u"http://host:99999/");
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrInvalidUrl);
        g.StrA(kA, "zzz://host/");
        assert(g.C("InternetCrackUrlA", {kA, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrUnrecognizedScheme);
        g.StrW(kW, u"http://127.0.0.1/");
        g.ex->WriteU32(kUc, 88); // wrong dwStructSize
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrInvalidParameter);
        g.ex->WriteU32(kUc, wi::kUrlComponentsSize);
        assert(g.C("InternetCrackUrlW", {0, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrInvalidParameter);
        assert(g.C("InternetCrackUrlW", {kW, 0, 0, 0}) == 0 && g.LastError() == wi::kErrInvalidParameter);
        assert(g.C("InternetCrackUrlA", {0, 0, 0, kUc}) == 0 && g.LastError() == wi::kErrInvalidParameter);
    }
}

} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    Server srv;
    const int fds_before = [] {
        int n = 0;
        for (int i = 0; i < 1024; ++i) if (::fcntl(i, F_GETFD) != -1) ++n;
        return n;
    }();
    {
        Guest g;
        TestWideFlow(g, srv, srv.port);
        TestAnsiFlow(g, srv, srv.port);
        TestPostEcho(g, srv, srv.port);
        TestChunkedAndDataAvailable(g, srv, srv.port);
        TestSiblings(g, srv.port);
        TestStatusCallback(g, srv.port);
        TestCrackUrl(g);
    }
    // no fd leaks: every socket opened by the shim is closed when the body ends or the handle closes
    int fds_after = -1;
    for (int i = 0; i < 50; ++i) {
        fds_after = 0;
        for (int fd = 0; fd < 1024; ++fd) if (::fcntl(fd, F_GETFD) != -1) ++fds_after;
        if (fds_after == fds_before) break;
        ::usleep(20000);
    }
    if (fds_after != fds_before) std::fprintf(stderr, "fd leak: before=%d after=%d\n", fds_before, fds_after);
    assert(fds_after == fds_before);
    std::puts("[x64_wininet] A/W InternetOpen/Connect/OpenRequest/AddRequestHeaders/SendRequest/QueryInfo/Options, "
              "callbacks, InternetReadFile (Content-Length + chunked), CrackUrlA/W, QueryDataAvailable, "
              "WriteFile and CloseHandle OK");
    return 0;
}
