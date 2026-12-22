// x64 shims: winhttp.dll (WinHTTP HTTP/1.1 client over BSD sockets): session / connect / request handles, request
// headers and modifiers, Send / WriteData / ReceiveResponse, QueryHeaders (status number, raw CRLF, custom, content
// length 64), Content-Length / chunked / close framing, redirects, options, timeouts, status callbacks (sync and
// WINHTTP_FLAG_ASYNC flags), IE proxy config, GetProxyForUrl, CrackUrl / CreateUrl, handle closing and no fd leaks.
// An HTTP/1.1 server on 127.0.0.1 with an ephemeral port runs in a thread: no internet, no external dependency.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_http_trace.hpp"
#include "macky/x64_recomp/x64_shims_winhttp.hpp"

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
#include <chrono>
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
namespace wh = macky::winhttp;
using E = X64HybridExecutor;

namespace {

// --------------------------------------------------------------------------------------------------------------------
// Local HTTP/1.1 server (127.0.0.1, ephemeral port)
// --------------------------------------------------------------------------------------------------------------------

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::u16string Widen(const std::string& s) { return std::u16string(s.begin(), s.end()); } // ASCII host:port fragments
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
        size_t pos = 0;
        size_t eol = head.find("\r\n");
        const std::string first = head.substr(0, eol == std::string::npos ? head.size() : eol);
        pos = (eol == std::string::npos) ? head.size() : eol + 2;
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
        } else if (path == "/slow") {
            ::usleep(400000);
            SendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nslow");
        } else if (path == "/redirect") {
            SendAll(fd, "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:" + std::to_string(port) +
                            "/hello\r\nContent-Length: 0\r\n\r\n");
        } else if (path == "/close") {
            SendAll(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\nuntil eof");
        } else {
            SendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        }
    }
};

// --------------------------------------------------------------------------------------------------------------------
// Guest rig
// --------------------------------------------------------------------------------------------------------------------

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kW = kData, kW2 = kData + 0x400, kBuf = kData + 0x1000, kBuf2 = kData + 0x5000,
                   kLen = kData + 0x9000, kIe = kData + 0x9200, kOpt = kData + 0x9300, kInfo = kData + 0x9400,
                   kUc = kData + 0x9500, kComp = kData + 0xA000;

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
        macky::RegisterX64WinHttpShims(*ex);
        const uint8_t ret = 0xC3;
        assert(ex->WriteMem(kCode, &ret, 1));
        assert(ex->Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t C(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex->CallGuest(ex->AddImportTrampoline("winhttp.dll", fn), a);
        assert(!ex->GuestCallFailed());
        return r;
    }
    uint32_t LastError() { uint32_t v = 0; assert(ex->ReadU32(ex->Teb() + 0x68, v)); return v; }
    void Str(uint64_t va, const std::u16string& s) {
        if (!s.empty()) assert(ex->WriteMem(va, s.data(), 2 * s.size()));
        const uint16_t z = 0;
        assert(ex->WriteMem(va + 2 * s.size(), &z, 2));
    }
    void Str(uint64_t va, const char16_t* s) { Str(va, std::u16string(s)); }
    std::u16string W(uint64_t va, size_t max = 4096) {
        std::u16string s;
        for (size_t i = 0; i < max; ++i) {
            uint16_t c = 0;
            if (!ex->ReadMem(va + 2 * i, &c, 2) || !c) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }
    uint32_t U32(uint64_t va) { uint32_t v = 0; assert(ex->ReadU32(va, v)); return v; }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex->ReadU64(va, v)); return v; }
    std::string S8(uint64_t va, size_t n) {
        std::string s(n, 0);
        if (n) assert(ex->ReadMem(va, &s[0], n));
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

uint64_t OpenSession(Guest& g, uint32_t flags = 0) {
    g.Str(kW, u"macky-winhttp-test/1.0");
    const uint64_t s = g.C("WinHttpOpen", {kW, wh::kAccessTypeNoProxy, 0, 0, flags});
    assert(s != 0 && g.LastError() == 0);
    return s;
}
uint64_t OpenConnect(Guest& g, uint64_t ses, uint16_t port) {
    g.Str(kW, u"127.0.0.1");
    const uint64_t c = g.C("WinHttpConnect", {ses, kW, port, 0});
    assert(c != 0);
    return c;
}
uint64_t OpenRequest(Guest& g, uint64_t cn, const char16_t* verb, const char16_t* obj, uint32_t flags = 0) {
    g.Str(kW, verb);
    g.Str(kW2, obj);
    const uint64_t r = g.C("WinHttpOpenRequest", {cn, kW, kW2, 0, 0, 0, flags});
    assert(r != 0);
    return r;
}

// QueryHeaders string: first call with no buffer (ERROR_INSUFFICIENT_BUFFER + required bytes), then the value.
std::u16string QueryHdr(Guest& g, uint64_t rq, uint32_t level, uint64_t name_va = 0, uint32_t index = 0) {
    uint64_t index_va = 0;
    if (index) { g.ex->WriteU32(kBuf2, index); index_va = kBuf2; }
    g.ex->WriteU32(kLen, 0);
    assert(g.C("WinHttpQueryHeaders", {rq, level, name_va, 0, kLen, 0}) == 0);
    assert(g.LastError() == wh::kErrInsufficientBuffer);
    const uint32_t need = g.U32(kLen);
    assert(need >= 2 && need <= 0x4000);
    g.ex->WriteU32(kLen, need);
    assert(g.C("WinHttpQueryHeaders", {rq, level, name_va, kBuf, kLen, index_va}) == 1);
    assert(g.U32(kLen) <= need - 2);
    return g.W(kBuf);
}

uint32_t ReadAll(Guest& g, uint64_t rq, std::string* out = nullptr) {
    std::string acc;
    for (;;) {
        g.ex->WriteU32(kLen, 0xFFFFFFFFu);
        assert(g.C("WinHttpQueryDataAvailable", {rq, kLen}) == 1);
        const uint32_t avail = g.U32(kLen);
        if (!avail) break;
        g.ex->WriteU32(kLen, 0);
        assert(g.C("WinHttpReadData", {rq, kBuf2, 7, kLen}) == 1); // small reads loop over body chunks
        const uint32_t got = g.U32(kLen);
        assert(got > 0 && got <= 7);
        acc += g.S8(kBuf2, got);
    }
    if (out) *out = acc;
    return static_cast<uint32_t>(acc.size());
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

void TestGetAndQuery(Guest& g, Server& srv, uint16_t port) {
    // WinHttpOpen validation
    g.Str(kW, u"agent");
    assert(g.C("WinHttpOpen", {kW, 9, 0, 0, 0}) == 0 && g.LastError() == wh::kErrInvalidParameter);

    const uint64_t ses = OpenSession(g);
    // WinHttpConnect validation
    g.Str(kW, u"");
    assert(g.C("WinHttpConnect", {ses, kW, port, 0}) == 0 && g.LastError() == wh::kErrInvalidParameter);
    assert(g.C("WinHttpConnect", {ses + 100, kW, port, 0}) == 0 && g.LastError() == wh::kErrInvalidHandle);

    const uint64_t cn = OpenConnect(g, ses, port);
    // WinHttpOpenRequest handle type validation
    g.Str(kW, u"GET");
    assert(g.C("WinHttpOpenRequest", {ses, kW, 0, 0, 0, 0, 0}) == 0 && g.LastError() == wh::kErrIncorrectHandleType);

    const uint64_t rq = OpenRequest(g, cn, u"GET", u"/hello");

    // header modifiers: ADD|REPLACE replaces, ADD_IF_NEW errors on duplicates, invalid line rejected
    g.Str(kW, u"X-Test: one\r\n");
    assert(g.C("WinHttpAddRequestHeaders", {rq, kW, ~0ull, wh::kAddreqAdd | wh::kAddreqReplace}) == 1);
    g.Str(kW, u"X-Test: two");
    assert(g.C("WinHttpAddRequestHeaders", {rq, kW, 11, wh::kAddreqAdd | wh::kAddreqReplace}) == 1);
    g.Str(kW, u"X-Test: three");
    assert(g.C("WinHttpAddRequestHeaders", {rq, kW, ~0ull, wh::kAddreqAdd | wh::kAddreqAddIfNew}) == 0 &&
           g.LastError() == wh::kErrHeaderAlreadyExists);
    g.Str(kW, u"NoColonHere");
    assert(g.C("WinHttpAddRequestHeaders", {rq, kW, ~0ull, wh::kAddreqAdd}) == 0 &&
           g.LastError() == wh::kErrInvalidHeader);

    // QueryHeaders before the response is an incorrect handle state
    g.ex->WriteU32(kLen, 16);
    assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryStatusCode | wh::kQueryFlagNumber, 0, kBuf, kLen, 0}) == 0 &&
           g.LastError() == wh::kErrIncorrectHandleState);

    assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
    // AddRequestHeaders after send is an incorrect handle state
    g.Str(kW, u"X-Late: 1");
    assert(g.C("WinHttpAddRequestHeaders", {rq, kW, ~0ull, wh::kAddreqAdd}) == 0 &&
           g.LastError() == wh::kErrIncorrectHandleState);

    assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);

    // the server got the request headers: replaced X-Test, auto User-Agent and Host with the ephemeral port
    {
        const auto rs = srv.Reqs();
        assert(!rs.empty());
        const auto& h = rs.back().headers;
        assert(rs.back().method == "GET" && rs.back().target == "/hello");
        assert(h.at("x-test") == "two");
        assert(h.at("user-agent") == "macky-winhttp-test/1.0");
        assert(h.at("host") == "127.0.0.1:" + std::to_string(port));
        assert(h.at("connection") == "Keep-Alive");
    }

    // STATUS_CODE | FLAG_NUMBER: required size first, then the DWORD
    g.ex->WriteU32(kLen, 0);
    assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryStatusCode | wh::kQueryFlagNumber, 0, kBuf, kLen, 0}) == 0 &&
           g.LastError() == wh::kErrInsufficientBuffer && g.U32(kLen) == 4);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryStatusCode | wh::kQueryFlagNumber, 0, kBuf, kLen, 0}) == 1);
    assert(g.U32(kBuf) == 200 && g.U32(kLen) == 4);
    // without FLAG_NUMBER the status code is the decimal string
    assert(QueryHdr(g, rq, wh::kQueryStatusCode) == u"200");
    assert(QueryHdr(g, rq, wh::kQueryStatusText) == u"OK");
    assert(QueryHdr(g, rq, wh::kQueryVersion) == u"HTTP/1.1");
    assert(QueryHdr(g, rq, wh::kQueryContentType) == u"text/plain");
    assert(QueryHdr(g, rq, wh::kQueryRequestMethod) == u"GET");

    // CONTENT_LENGTH with FLAG_NUMBER64
    g.ex->WriteU32(kLen, 8);
    assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryContentLength | wh::kQueryFlagNumber64, 0, kBuf, kLen, 0}) == 1);
    assert(g.U64(kBuf) == 11 && g.U32(kLen) == 8);
    g.ex->WriteU32(kLen, 8);
    assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryContentLength | wh::kQueryFlagNumber, 0, kBuf, kLen, 0}) == 1);
    assert(g.U32(kBuf) == 11);

    // RAW_HEADERS_CRLF
    {
        const std::u16string raw = QueryHdr(g, rq, wh::kQueryRawHeadersCrlf);
        assert(raw.find(u"HTTP/1.1 200 OK\r\n") == 0);
        assert(raw.find(u"Content-Type: text/plain\r\n") != std::u16string::npos);
        assert(raw.find(u"X-Server-Tag: macky\r\n") != std::u16string::npos);
        assert(raw.size() >= 4 && raw.substr(raw.size() - 4) == u"\r\n\r\n");
    }
    // RAW_HEADERS (NUL-separated)
    {
        g.ex->WriteU32(kLen, 0);
        assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryRawHeaders, 0, 0, kLen, 0}) == 0 &&
               g.LastError() == wh::kErrInsufficientBuffer);
        const uint32_t need = g.U32(kLen);
        assert(need > 20 && need <= 0x4000);
        g.ex->WriteU32(kLen, need);
        assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryRawHeaders, 0, kBuf, kLen, 0}) == 1);
        const uint32_t got = g.U32(kLen);
        assert(got > 60 && got % 2 == 0 && got <= need);
        std::u16string raw(got / 2, 0);
        assert(g.ex->ReadMem(kBuf, raw.data(), got));
        assert(raw.compare(0, 15, u"HTTP/1.1 200 OK") == 0);
        assert(raw[15] == 0); // lines are NUL-separated in this flavor
        assert(raw.find(u"Content-Type: text/plain") != std::u16string::npos);
        assert(raw.find(u"X-Server-Tag: macky") != std::u16string::npos);
    }
    // CUSTOM
    {
        g.Str(kW, u"X-Server-Tag");
        assert(QueryHdr(g, rq, wh::kQueryCustom, kW) == u"macky");
        g.Str(kW, u"X-Missing");
        g.ex->WriteU32(kLen, 64);
        assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryCustom, kW, kBuf, kLen, 0}) == 0 &&
               g.LastError() == wh::kErrHeaderNotFound);
    }

    // body: QueryDataAvailable + ReadData, then EOF
    g.ex->WriteU32(kLen, 0xDEADBEEF);
    assert(g.C("WinHttpQueryDataAvailable", {rq, kLen}) == 1 && g.U32(kLen) == 11);
    g.ex->WriteU32(kLen, 0);
    assert(g.C("WinHttpReadData", {rq, kBuf, 64, kLen}) == 1 && g.U32(kLen) == 11);
    assert(g.S8(kBuf, 11) == "hello world");
    g.ex->WriteU32(kLen, 0xFFFF);
    assert(g.C("WinHttpQueryDataAvailable", {rq, kLen}) == 1 && g.U32(kLen) == 0);
    g.ex->WriteU32(kLen, 0xFF);
    assert(g.C("WinHttpReadData", {rq, kBuf, 64, kLen}) == 1 && g.U32(kLen) == 0);

    // options on the handles: handle type, parent, URL, context
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryOption", {ses, wh::kOptionHandleType, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == wh::kHandleTypeSession && g.U32(kLen) == 4);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryOption", {cn, wh::kOptionHandleType, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == wh::kHandleTypeConnect);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryOption", {rq, wh::kOptionHandleType, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == wh::kHandleTypeRequest);
    g.ex->WriteU32(kLen, 8);
    assert(g.C("WinHttpQueryOption", {rq, wh::kOptionParentHandle, kBuf, kLen}) == 1 && g.U64(kBuf) == cn);
    g.ex->WriteU32(kLen, 8);
    assert(g.C("WinHttpQueryOption", {ses, wh::kOptionParentHandle, kBuf, kLen}) == 1 && g.U64(kBuf) == 0);
    // URL query, two-step buffer sizing
    g.ex->WriteU32(kLen, 0);
    assert(g.C("WinHttpQueryOption", {rq, wh::kOptionUrl, 0, kLen}) == 0 && g.LastError() == wh::kErrInsufficientBuffer);
    {
        const uint32_t need = g.U32(kLen);
        g.ex->WriteU32(kLen, need);
        assert(g.C("WinHttpQueryOption", {rq, wh::kOptionUrl, kBuf, kLen}) == 1);
        assert(g.W(kBuf) == u"http://127.0.0.1:" + Widen(std::to_string(port)) + u"/hello");
    }
    g.ex->WriteU64(kOpt, 0x1122334455667788ull);
    assert(g.C("WinHttpSetOption", {rq, wh::kOptionContextValue, kOpt, 8}) == 1);
    g.ex->WriteU32(kLen, 8);
    assert(g.C("WinHttpQueryOption", {rq, wh::kOptionContextValue, kBuf, kLen}) == 1 &&
           g.U64(kBuf) == 0x1122334455667788ull);

    // close: request, connect, session; double close fails with ERROR_INVALID_HANDLE
    assert(g.C("WinHttpCloseHandle", {rq}) == 1);
    assert(g.C("WinHttpCloseHandle", {rq}) == 0 && g.LastError() == wh::kErrInvalidHandle);
    assert(g.C("WinHttpCloseHandle", {cn}) == 1);
    assert(g.C("WinHttpCloseHandle", {ses}) == 1);
}

void TestPostEcho(Guest& g, Server& srv, uint16_t port) {
    const uint64_t ses = OpenSession(g);
    const uint64_t cn = OpenConnect(g, ses, port);
    const uint64_t rq = OpenRequest(g, cn, u"POST", u"/echo");
    g.Str(kW, u"Content-Type: text/plain");
    assert(g.C("WinHttpAddRequestHeaders", {rq, kW, ~0ull, wh::kAddreqAdd | wh::kAddreqReplace}) == 1);

    const std::string payload = "hello write";
    assert(g.ex->WriteMem(kBuf2, payload.data(), payload.size()));
    assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, payload.size(), 0}) == 1);
    g.ex->WriteU32(kLen, 0);
    assert(g.C("WinHttpWriteData", {rq, kBuf2, payload.size(), kLen}) == 1);
    assert(g.U32(kLen) == payload.size());
    assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);

    {
        const auto rs = srv.Reqs();
        const auto& r = rs.back();
        assert(r.method == "POST" && r.target == "/echo");
        assert(r.body == payload);
        assert(r.headers.at("content-length") == std::to_string(payload.size()));
        assert(r.headers.at("content-type") == "text/plain");
    }

    std::string echoed;
    ReadAll(g, rq, &echoed);
    assert(echoed == payload);
    assert(g.C("WinHttpCloseHandle", {rq}) == 1);
    assert(g.C("WinHttpCloseHandle", {cn}) == 1);
    assert(g.C("WinHttpCloseHandle", {ses}) == 1);
}

void TestFraming(Guest& g, Server& srv, uint16_t port) {
    const uint64_t ses = OpenSession(g);
    const uint64_t cn = OpenConnect(g, ses, port);

    // chunked response
    {
        const uint64_t rq = OpenRequest(g, cn, u"GET", u"/chunked");
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
        assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);
        assert(QueryHdr(g, rq, wh::kQueryTransferEncoding) == u"chunked");
        std::string body;
        ReadAll(g, rq, &body);
        assert(body == "chunk onechunk two");
        assert(g.C("WinHttpCloseHandle", {rq}) == 1);
    }
    // close-delimited response (no Content-Length, no chunking)
    {
        const uint64_t rq = OpenRequest(g, cn, u"GET", u"/close");
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
        assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);
        std::string body;
        ReadAll(g, rq, &body);
        assert(body == "until eof");
        assert(g.C("WinHttpCloseHandle", {rq}) == 1);
    }
    // redirect: followed by default (301/302/303/307/308), GET /redirect -> GET /hello
    {
        const size_t before = srv.Reqs().size();
        const uint64_t rq = OpenRequest(g, cn, u"GET", u"/redirect");
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
        assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);
        g.ex->WriteU32(kLen, 4);
        assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryStatusCode | wh::kQueryFlagNumber, 0, kBuf, kLen, 0}) == 1);
        assert(g.U32(kBuf) == 200);
        std::string body;
        ReadAll(g, rq, &body);
        assert(body == "hello world");
        const auto rs = srv.Reqs();
        assert(rs.size() == before + 2);
        assert(rs[before].target == "/redirect" && rs[before + 1].target == "/hello");
        assert(g.C("WinHttpCloseHandle", {rq}) == 1);
    }
    // redirects disabled with WINHTTP_OPTION_DISABLE_FEATURE: the 302 reaches the caller
    {
        const size_t before = srv.Reqs().size();
        const uint64_t rq = OpenRequest(g, cn, u"GET", u"/redirect");
        g.ex->WriteU32(kOpt, wh::kDisableRedirects);
        assert(g.C("WinHttpSetOption", {rq, wh::kOptionDisableFeature, kOpt, 4}) == 1);
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
        assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);
        g.ex->WriteU32(kLen, 4);
        assert(g.C("WinHttpQueryHeaders", {rq, wh::kQueryStatusCode | wh::kQueryFlagNumber, 0, kBuf, kLen, 0}) == 1);
        assert(g.U32(kBuf) == 302);
        assert(QueryHdr(g, rq, wh::kQueryStatusText) == u"Found");
        assert(QueryHdr(g, rq, wh::kQueryLocation) ==
               u"http://127.0.0.1:" + Widen(std::to_string(port)) + u"/hello");
        assert(srv.Reqs().size() == before + 1);
        assert(g.C("WinHttpCloseHandle", {rq}) == 1);
    }
    assert(g.C("WinHttpCloseHandle", {cn}) == 1);
    assert(g.C("WinHttpCloseHandle", {ses}) == 1);
}

void TestOptionsAndTimeouts(Guest& g, uint16_t port) {
    const uint64_t ses = OpenSession(g);
    const uint64_t cn = OpenConnect(g, ses, port);

    // WinHttpSetTimeouts: values negative below -1 are invalid; stored and queried back
    assert(g.C("WinHttpSetTimeouts", {ses, 5000, 4000, 3000, 2000}) == 1);
    for (auto [opt, want] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
             {wh::kOptionResolveTimeout, 5000}, {wh::kOptionConnectTimeout, 4000},
             {wh::kOptionSendTimeout, 3000}, {wh::kOptionReceiveTimeout, 2000}}) {
        g.ex->WriteU32(kLen, 4);
        assert(g.C("WinHttpQueryOption", {ses, opt, kBuf, kLen}) == 1 && g.U32(kBuf) == want && g.U32(kLen) == 4);
    }
    assert(g.C("WinHttpSetTimeouts", {ses, static_cast<uint64_t>(static_cast<uint32_t>(-2)), 0, 0, 0}) == 0 &&
           g.LastError() == wh::kErrInvalidParameter);
    assert(g.C("WinHttpSetTimeouts", {cn, 1000, 1000, 1000, 1000}) == 0 &&
           g.LastError() == wh::kErrIncorrectHandleType);
    assert(g.C("WinHttpSetTimeouts", {ses + 100, 1000, 1000, 1000, 1000}) == 0 &&
           g.LastError() == wh::kErrInvalidHandle);

    // SECURE_PROTOCOLS set/query on the session
    g.ex->WriteU32(kOpt, wh::kSecureProtocolTls12 | wh::kSecureProtocolTls13);
    assert(g.C("WinHttpSetOption", {ses, wh::kOptionSecureProtocols, kOpt, 4}) == 1);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryOption", {ses, wh::kOptionSecureProtocols, kBuf, kLen}) == 1 && g.U32(kBuf) == 0x2800);

    // REDIRECT_POLICY set/query (session, connect and request expose it)
    g.ex->WriteU32(kOpt, wh::kRedirectPolicyAlways);
    assert(g.C("WinHttpSetOption", {ses, wh::kOptionRedirectPolicy, kOpt, 4}) == 1);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryOption", {ses, wh::kOptionRedirectPolicy, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == wh::kRedirectPolicyAlways);
    g.ex->WriteU32(kOpt, wh::kRedirectPolicyDisallowHttpsToHttp);
    assert(g.C("WinHttpSetOption", {ses, wh::kOptionRedirectPolicy, kOpt, 4}) == 1);

    // USER_AGENT: dwBufferLength is in bytes (the query reports the same units)
    {
        const std::u16string ua = u"macky-ua/2";
        g.Str(kOpt, ua);
        assert(g.C("WinHttpSetOption", {ses, wh::kOptionUserAgent, kOpt, ua.size() * 2}) == 1);
        g.ex->WriteU32(kLen, 0);
        assert(g.C("WinHttpQueryOption", {ses, wh::kOptionUserAgent, 0, kLen}) == 0 &&
               g.LastError() == wh::kErrInsufficientBuffer);
        const uint32_t need = g.U32(kLen);
        assert(need == (ua.size() + 1) * 2);
        g.ex->WriteU32(kLen, need);
        assert(g.C("WinHttpQueryOption", {ses, wh::kOptionUserAgent, kBuf, kLen}) == 1);
        assert(g.W(kBuf) == ua);
        assert(g.U32(kLen) == ua.size() * 2);
    }

    // unknown / wrong-type options
    assert(g.C("WinHttpSetOption", {ses, 9999, kOpt, 4}) == 0 && g.LastError() == wh::kErrInvalidOption);
    assert(g.C("WinHttpSetOption", {cn, wh::kOptionSecureProtocols, kOpt, 4}) == 0 &&
           g.LastError() == wh::kErrIncorrectHandleType);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryOption", {ses, 9999, kBuf, kLen}) == 0 && g.LastError() == wh::kErrInvalidParameter);

    // request: SECURITY_FLAGS accepted set (and rejected for unknown bits), MAX_HTTP_AUTOMATIC_REDIRECTS
    const uint64_t rq = OpenRequest(g, cn, u"GET", u"/hello");
    g.ex->WriteU32(kOpt, wh::kSecurityFlagIgnoreUnknownCa | wh::kSecurityFlagIgnoreCertCnInvalid);
    assert(g.C("WinHttpSetOption", {rq, wh::kOptionSecurityFlags, kOpt, 4}) == 1);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryOption", {rq, wh::kOptionSecurityFlags, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == (wh::kSecurityFlagIgnoreUnknownCa | wh::kSecurityFlagIgnoreCertCnInvalid));
    g.ex->WriteU32(kOpt, 0x80000000u);
    assert(g.C("WinHttpSetOption", {rq, wh::kOptionSecurityFlags, kOpt, 4}) == 0 &&
           g.LastError() == wh::kErrInvalidParameter);
    g.ex->WriteU32(kOpt, 3);
    assert(g.C("WinHttpSetOption", {rq, wh::kOptionMaxHttpAutomaticRedirects, kOpt, 4}) == 1);
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpQueryOption", {rq, wh::kOptionMaxHttpAutomaticRedirects, kBuf, kLen}) == 1 &&
           g.U32(kBuf) == 3);

    // CLIENT_CERT_CONTEXT: libHttpClient sets WINHTTP_NO_CLIENT_CERT_CONTEXT (NULL, 0) on every HTTPS request and gives up
    // with HRESULT_FROM_WIN32(last error) when it fails (libHttpClient.Win32.dll 0x18001d12b). Request handles over https
    // only; a real certificate is not implemented and must not be reported as set.
    const uint64_t srq = OpenRequest(g, cn, u"GET", u"/hello", wh::kFlagSecure);
    assert(g.C("WinHttpSetOption", {srq, wh::kOptionClientCertContext, 0, 0}) == 1 && g.LastError() == 0);
    assert(g.C("WinHttpSetOption", {srq, wh::kOptionClientCertContext, kOpt, 40}) == 0 &&
           g.LastError() == wh::kErrInvalidOption);
    assert(g.C("WinHttpSetOption", {rq, wh::kOptionClientCertContext, 0, 0}) == 0 &&
           g.LastError() == wh::kErrIncorrectHandleState);
    assert(g.C("WinHttpSetOption", {ses, wh::kOptionClientCertContext, 0, 0}) == 0 &&
           g.LastError() == wh::kErrIncorrectHandleType);
    assert(g.C("WinHttpCloseHandle", {srq}) == 1);

    // inert-but-accepted options
    g.ex->WriteU32(kOpt, 1);
    assert(g.C("WinHttpSetOption", {ses, wh::kOptionAutologonPolicy, kOpt, 4}) == 1);
    assert(g.C("WinHttpSetOption", {ses, wh::kOptionConnectRetries, kOpt, 4}) == 1);
    assert(g.C("WinHttpSetOption", {ses, wh::kOptionEnableFeature, kOpt, 4}) == 1);

    assert(g.C("WinHttpCloseHandle", {rq}) == 1);
    assert(g.C("WinHttpCloseHandle", {cn}) == 1);
    assert(g.C("WinHttpCloseHandle", {ses}) == 1);
}

void TestStatusCallback(Guest& g, uint16_t port) {
    std::vector<uint32_t> seen;
    const uint64_t cb = g.Fn("StatusCallback", [&](E& e) {
        seen.push_back(static_cast<uint32_t>(e.Arg(2)));
    });

    // ---- synchronous session: events fire in the Windows order during the calls --------------------------------
    {
        const uint64_t ses = OpenSession(g);
        assert(g.C("WinHttpSetStatusCallback", {ses + 100, cb, wh::kCallbackAllNotifications}) == ~0ull);
        assert(g.C("WinHttpSetStatusCallback", {ses, cb, wh::kCallbackAllNotifications}) == 0);
        const uint64_t cn = OpenConnect(g, ses, port);
        // the connect inherited the session callback: setting it again returns that pointer
        assert(g.C("WinHttpSetStatusCallback", {cn, cb, wh::kCallbackAllNotifications}) == cb);
        const uint64_t rq = OpenRequest(g, cn, u"GET", u"/hello");
        seen.clear();
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
        assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);
        std::string body;
        ReadAll(g, rq, &body);
        assert(body == "hello world");
        assert(g.C("WinHttpCloseHandle", {rq}) == 1);
        assert(HasInOrder(seen, {wh::kCallbackResolvingName, wh::kCallbackNameResolved,
                                 wh::kCallbackConnectingToServer, wh::kCallbackConnectedToServer,
                                 wh::kCallbackSendingRequest, wh::kCallbackRequestSent,
                                 wh::kCallbackReceivingResponse, wh::kCallbackResponseReceived,
                                 wh::kCallbackHandleClosing}));
        assert(!Contains(seen, wh::kCallbackSendrequestComplete)); // sync session: no async-only notifications
        assert(!Contains(seen, wh::kCallbackReadComplete));
        assert(g.C("WinHttpCloseHandle", {cn}) == 1);
        assert(g.C("WinHttpCloseHandle", {ses}) == 1);
        // clearing the callback returns the previous one
        const uint64_t ses2 = OpenSession(g);
        assert(g.C("WinHttpSetStatusCallback", {ses2, cb, wh::kCallbackAllNotifications}) == 0);
        assert(g.C("WinHttpSetStatusCallback", {ses2, 0, 0}) == cb);
        assert(g.C("WinHttpCloseHandle", {ses2}) == 1);
    }

    // ---- WINHTTP_FLAG_ASYNC: the async-only notifications still fire (synchronously, as documented) ------------
    {
        seen.clear();
        const uint64_t ses = OpenSession(g, wh::kFlagAsync);
        assert(g.C("WinHttpSetStatusCallback", {ses, cb, wh::kCallbackAllNotifications}) == 0);
        const uint64_t cn = OpenConnect(g, ses, port);
        const uint64_t rq = OpenRequest(g, cn, u"GET", u"/hello");
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
        assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);
        std::string body;
        ReadAll(g, rq, &body);
        assert(body == "hello world");
        assert(g.C("WinHttpCloseHandle", {rq}) == 1);
        assert(g.C("WinHttpCloseHandle", {cn}) == 1);
        assert(g.C("WinHttpCloseHandle", {ses}) == 1);
        assert(Contains(seen, wh::kCallbackHandleCreated));
        assert(Contains(seen, wh::kCallbackSendrequestComplete));
        assert(Contains(seen, wh::kCallbackHeadersAvailable));
        assert(Contains(seen, wh::kCallbackDataAvailable));
        assert(Contains(seen, wh::kCallbackReadComplete));
        assert(!Contains(seen, wh::kCallbackCloseComplete)); // only WinHttpWebSocketClose completes with it
        assert(seen.back() == wh::kCallbackHandleClosing);
    }

    // ---- async, callback-driven (PlayFab Party's pattern): each completion handler issues the next call ----------
    // READ_COMPLETE carries the caller's buffer and the bytes read; completions requested from inside a callback
    // arrive after it returns, so the chain never nests guest calls.
    {
        constexpr uint64_t kRead = kData + 0x18000;
        std::vector<uint32_t> lens;
        std::vector<uint64_t> ptrs;
        std::string body;
        int max_depth = 0, base_depth = -1;
        uint64_t rq = 0;
        const uint64_t chain = g.Fn("ChainCallback", [&](E& e) {
            const int depth = e.GuestCallDepth();
            if (base_depth < 0) base_depth = depth;
            max_depth = std::max(max_depth, depth - base_depth);
            const uint32_t status = static_cast<uint32_t>(e.Arg(2));
            if (status == wh::kCallbackSendrequestComplete) {
                assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);
            } else if (status == wh::kCallbackHeadersAvailable) {
                assert(g.C("WinHttpReadData", {rq, kRead, 4, 0}) == 1);
            } else if (status == wh::kCallbackReadComplete) {
                const uint32_t n = static_cast<uint32_t>(e.Arg(4));
                lens.push_back(n);
                ptrs.push_back(e.Arg(3));
                body += g.S8(kRead, n);
                if (n) assert(g.C("WinHttpReadData", {rq, kRead, 4, 0}) == 1);
            }
        });
        const uint64_t ses = OpenSession(g, wh::kFlagAsync);
        const uint64_t cn = OpenConnect(g, ses, port);
        rq = OpenRequest(g, cn, u"GET", u"/hello");
        assert(g.C("WinHttpSetStatusCallback", {rq, chain, wh::kCallbackAllNotifications}) == 0);
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
        assert(body == "hello world");
        assert((lens == std::vector<uint32_t>{4, 4, 3, 0}));
        for (uint64_t p : ptrs) assert(p == kRead);
        // A call made inside a callback nests only its own progress notifications (the test calls it through
        // CallGuest too, hence 2); without the queue each READ_COMPLETE would add 2 more.
        assert(max_depth <= 2);
        assert(g.C("WinHttpCloseHandle", {rq}) == 1);
        assert(g.C("WinHttpCloseHandle", {cn}) == 1);
        assert(g.C("WinHttpCloseHandle", {ses}) == 1);
    }

    // ---- request closed from its own callback (libHttpClient's pattern) ------------------------------------------
    // HANDLE_CLOSING waits for the running callback to return and is the last notification; its handler closes the
    // connect handle, the parent of the request being closed.
    {
        bool busy = false, closed = false;
        uint64_t rq = 0, cn = 0;
        const uint64_t closer = g.Fn("ClosingCallback", [&](E& e) {
            assert(!closed); // the context is gone after HANDLE_CLOSING
            const uint32_t status = static_cast<uint32_t>(e.Arg(2));
            if (status == wh::kCallbackSendrequestComplete) {
                assert(g.C("WinHttpReceiveResponse", {rq, 0}) == 1);
            } else if (status == wh::kCallbackHeadersAvailable) {
                busy = true;
                assert(g.C("WinHttpCloseHandle", {rq}) == 1);
                assert(g.C("WinHttpCloseHandle", {rq}) == 0); // already terminated
                busy = false;
            } else if (status == wh::kCallbackHandleClosing) {
                assert(!busy && g.U64(e.Arg(3)) == rq && e.Arg(1) == 0x77);
                closed = true;
                assert(g.C("WinHttpCloseHandle", {cn}) == 1);
            }
        });
        const uint64_t ses = OpenSession(g, wh::kFlagAsync);
        cn = OpenConnect(g, ses, port);
        rq = OpenRequest(g, cn, u"GET", u"/hello");
        assert(g.C("WinHttpSetStatusCallback", {rq, closer, wh::kCallbackAllNotifications}) == 0);
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0x77}) == 1);
        assert(closed);
        assert(g.C("WinHttpCloseHandle", {ses}) == 1);
    }
}

// Waiting for the server does not hold the execution token: another guest thread keeps its turns (AoM's audio mixer lost
// 340 to 540 ms per exchange), and it can close the handle, which ends the call with ERROR_WINHTTP_OPERATION_CANCELLED.
void TestWaitsOffToken(Guest& g, uint16_t port) {
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point from) { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - from).count(); };
    std::vector<uint32_t> seen;
    const uint64_t cb = g.Fn("SlowCallback", [&](E& e) { seen.push_back(static_cast<uint32_t>(e.Arg(2))); });
    const uint64_t ses = OpenSession(g, wh::kFlagAsync);
    assert(g.C("WinHttpSetStatusCallback", {ses, cb, wh::kCallbackAllNotifications}) == 0);
    const uint64_t cn = OpenConnect(g, ses, port);
    const uint64_t close = g.ex->AddImportTrampoline("winhttp.dll", "WinHttpCloseHandle");
    const uint64_t receive = g.ex->AddImportTrampoline("winhttp.dll", "WinHttpReceiveResponse");
    int rounds = 0;
    const uint64_t body = g.Fn("OffTokenMain", [&](E&) { // the main thread gives turns away only inside Run
    for (const bool cancel : {false, true}) {
        const uint64_t rq = OpenRequest(g, cn, u"GET", u"/slow");
        assert(g.C("WinHttpSendRequest", {rq, 0, 0, 0, 0, 0, 0}) == 1);
        bool waiting = true, ended = false;
        int turns = 0;
        const auto from = Clock::now();
        const uint64_t other = g.Fn("Other", [&](E& e) {
            while (waiting) {
                e.BlockCurrentThread([] { return false; }, false, 1000, "test");
                ::usleep(1000);
                ++turns;
                if (cancel && turns == 50) {
                    assert(e.CallGuest(receive, {rq, 0}) == 0 && g.LastError() == wh::kErrIncorrectHandleState); // in use
                    assert(e.CallGuest(close, {rq}) == 1);
                    assert(!Contains(seen, wh::kCallbackHandleClosing)); // the call in progress reports first
                }
            }
            ended = true;
        });
        assert(g.ex->CreateGuestThread(other, 0, {}));
        seen.clear();
        const uint64_t ok = g.C("WinHttpReceiveResponse", {rq, 0});
        const auto took = ms(from);
        waiting = false;
        assert(turns >= 50);
        if (cancel) {
            assert(ok == 0 && g.LastError() == wh::kErrOperationCancelled && took < 350);
            assert(HasInOrder(seen, {wh::kCallbackRequestError, wh::kCallbackHandleClosing}));
            assert(std::count(seen.begin(), seen.end(), wh::kCallbackHandleClosing) == 1);
            assert(g.C("WinHttpCloseHandle", {rq}) == 0 && g.LastError() == wh::kErrInvalidHandle);
        } else {
            std::string text;
            assert(ok == 1 && took >= 350);
            ReadAll(g, rq, &text);
            assert(text == "slow" && g.C("WinHttpCloseHandle", {rq}) == 1);
        }
        g.ex->BlockCurrentThread([&] { return ended; }, false, 1000000, "test"); // its captures end here
        assert(ended);
        ++rounds;
    }
    });
    assert(g.ex->Run(body, 1000000000).reason == X64StopReason::Returned && rounds == 2);
    assert(g.C("WinHttpCloseHandle", {ses}) == 1);
    ::usleep(400000); // the server's sleep over the cancelled request
}

void TestProxy(Guest& g, uint16_t port) {
    // WinHttpGetIEProxyConfigForCurrentUser: the Mac has no IE proxy; the struct comes back zeroed (no proxy)
    g.Fill(kIe, wh::kIeProxyConfigSize, 0xAA);
    assert(g.C("WinHttpGetIEProxyConfigForCurrentUser", {kIe}) == 1);
    for (size_t i = 0; i < wh::kIeProxyConfigSize; ++i) assert(g.S8(kIe + i, 1)[0] == 0);
    assert(g.C("WinHttpGetIEProxyConfigForCurrentUser", {0}) == 0 && g.LastError() == wh::kErrInvalidParameter);

    const uint64_t ses = OpenSession(g);
    const std::u16string url = u"http://127.0.0.1:" + Widen(std::to_string(port)) + u"/";
    g.Str(kW, url);
    g.Zero(kOpt, wh::kAutoProxyOptionsSize);
    g.Fill(kInfo, wh::kProxyInfoSize, 0xAA);

    // AUTODETECT | ALLOW_STATIC on a Mac with no proxy: direct configuration (NO_PROXY, no strings)
    g.ex->WriteU32(kOpt, wh::kAutoproxyAutoDetect | wh::kAutoproxyAllowStatic);
    g.ex->WriteU32(kOpt + 4, 1);
    assert(g.C("WinHttpGetProxyForUrl", {ses, kW, kOpt, kInfo}) == 1);
    assert(g.U32(kInfo) == wh::kAccessTypeNoProxy && g.U64(kInfo + 8) == 0 && g.U64(kInfo + 16) == 0);

    // AUTODETECT without ALLOW_STATIC: autodetection is not available -> ERROR_WINHTTP_AUTODETECTION_FAILED
    g.ex->WriteU32(kOpt, wh::kAutoproxyAutoDetect);
    assert(g.C("WinHttpGetProxyForUrl", {ses, kW, kOpt, kInfo}) == 0 &&
           g.LastError() == wh::kErrAutodetectionFailed);
    // CONFIG_URL with a null PAC URL is an invalid parameter
    g.ex->WriteU32(kOpt, wh::kAutoproxyConfigUrl);
    g.ex->WriteU64(kOpt + 8, 0);
    assert(g.C("WinHttpGetProxyForUrl", {ses, kW, kOpt, kInfo}) == 0 && g.LastError() == wh::kErrInvalidParameter);
    // AUTODETECT with zero detect flags is an invalid parameter
    g.ex->WriteU32(kOpt, wh::kAutoproxyAutoDetect);
    g.ex->WriteU32(kOpt + 4, 0);
    assert(g.C("WinHttpGetProxyForUrl", {ses, kW, kOpt, kInfo}) == 0 && g.LastError() == wh::kErrInvalidParameter);
    // handle validation
    assert(g.C("WinHttpGetProxyForUrl", {ses + 100, kW, kOpt, kInfo}) == 0 &&
           g.LastError() == wh::kErrInvalidHandle);
    {
        const uint64_t cn = OpenConnect(g, ses, port);
        assert(g.C("WinHttpGetProxyForUrl", {cn, kW, kOpt, kInfo}) == 0 &&
               g.LastError() == wh::kErrIncorrectHandleType);
        assert(g.C("WinHttpCloseHandle", {cn}) == 1);
    }
    assert(g.C("WinHttpCloseHandle", {ses}) == 1);
}

std::u16string Comp(Guest& g, uint64_t uc, uint32_t ptr_off, uint32_t len_off) {
    const uint64_t p = g.U64(uc + ptr_off);
    const uint32_t l = g.U32(uc + len_off);
    assert(p != 0);
    if (!l) return {};
    std::u16string s(l, 0);
    assert(g.ex->ReadMem(p, s.data(), 2 * l));
    return s;
}

void TestCrackUrl(Guest& g) {
    // point-into mode (all lpsz pointers NULL, lengths 0)
    {
        const std::u16string url = u"http://user:pass@127.0.0.1:8080/path/to?q=1";
        g.Str(kW, url);
        g.Zero(kUc, wh::kUrlComponentsSize);
        g.ex->WriteU32(kUc, wh::kUrlComponentsSize);
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 1);
        assert(g.U32(kUc + kUcScheme) == static_cast<uint32_t>(wh::kSchemeHttp));
        uint16_t p = 0; assert(g.ex->ReadMem(kUc + kUcPort, &p, 2));
        assert(p == 8080);
        assert(Comp(g, kUc, kUcSchemePtr, kUcSchemeLen) == u"http");
        assert(Comp(g, kUc, kUcUserPtr, kUcUserLen) == u"user");
        assert(Comp(g, kUc, kUcPassPtr, kUcPassLen) == u"pass");
        assert(Comp(g, kUc, kUcHostPtr, kUcHostLen) == u"127.0.0.1");
        assert(Comp(g, kUc, kUcPathPtr, kUcPathLen) == u"/path/to");
        assert(Comp(g, kUc, kUcExtraPtr, kUcExtraLen) == u"?q=1");
        // the pointers point INTO the URL buffer in this mode
        assert(g.U64(kUc + kUcSchemePtr) == kW);
        assert(g.U64(kUc + kUcPathPtr) == kW + 2 * url.find(u'/', 7));
    }
    // https with default port 443 and no userinfo
    {
        g.Str(kW, u"https://example.com/a");
        g.Zero(kUc, wh::kUrlComponentsSize);
        g.ex->WriteU32(kUc, wh::kUrlComponentsSize);
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 1);
        assert(g.U32(kUc + kUcScheme) == static_cast<uint32_t>(wh::kSchemeHttps));
        uint16_t p = 0; assert(g.ex->ReadMem(kUc + kUcPort, &p, 2));
        assert(p == 443);
        assert(Comp(g, kUc, kUcHostPtr, kUcHostLen) == u"example.com");
        assert(Comp(g, kUc, kUcPathPtr, kUcPathLen) == u"/a");
        assert(g.U32(kUc + kUcExtraLen) == 0);
        assert(g.U32(kUc + kUcUserLen) == 0 && g.U32(kUc + kUcPassLen) == 0);
    }
    // copy mode: buffers are filled and lengths exclude the null; too-small buffer -> ERROR_INSUFFICIENT_BUFFER
    {
        // every call starts from the caller's lengths (a filled struct holds the copied lengths, which no longer
        // have room for the null terminator), so each attempt sets the struct up fresh
        auto setup = [&](uint32_t path_len) {
            g.Zero(kUc, wh::kUrlComponentsSize);
            g.ex->WriteU32(kUc, wh::kUrlComponentsSize);
            g.ex->WriteU64(kUc + kUcHostPtr, kComp);
            g.ex->WriteU32(kUc + kUcHostLen, 16);
            g.ex->WriteU64(kUc + kUcPathPtr, kComp + 0x100);
            g.ex->WriteU32(kUc + kUcPathLen, path_len);
        };
        g.Str(kW, u"http://host:81/p?x");
        setup(2); // too small for "/p"
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 0 && g.LastError() == wh::kErrInsufficientBuffer);
        assert(g.U32(kUc + kUcPathLen) == 3);                    // required length includes the null
        assert(g.U32(kUc + kUcHostLen) == 4 && g.W(kComp) == u"host");
        setup(16);
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 1);
        assert(g.U32(kUc + kUcHostLen) == 4 && g.W(kComp) == u"host");
        assert(g.U32(kUc + kUcPathLen) == 2 && g.W(kComp + 0x100) == u"/p");
        // components left NULL still point into the URL
        assert(g.U64(kUc + kUcExtraPtr) == kW + 2 * g.W(kW).find(u'?'));
        assert(g.U32(kUc + kUcExtraLen) == 2);
    }
    // error cases
    {
        g.Str(kW, u"ftp://host/");
        g.Zero(kUc, wh::kUrlComponentsSize);
        g.ex->WriteU32(kUc, wh::kUrlComponentsSize);
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 0 && g.LastError() == wh::kErrUnrecognizedScheme);
        g.Str(kW, u"http//host/");
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 0 && g.LastError() == wh::kErrInvalidUrl);
        g.Str(kW, u"http:/host/");
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 0 && g.LastError() == wh::kErrInvalidUrl);
        g.Str(kW, u"http://host:99999/");
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 0 && g.LastError() == wh::kErrInvalidUrl);
        g.Str(kW, u"http://127.0.0.1/");
        g.ex->WriteU32(kUc, 88); // wrong dwStructSize
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, kUc}) == 0 && g.LastError() == wh::kErrInvalidParameter);
        g.ex->WriteU32(kUc, wh::kUrlComponentsSize);
        assert(g.C("WinHttpCrackUrl", {0, 0, 0, kUc}) == 0 && g.LastError() == wh::kErrInvalidParameter);
        assert(g.C("WinHttpCrackUrl", {kW, 0, 0, 0}) == 0 && g.LastError() == wh::kErrInvalidParameter);
    }
}

void TestCreateUrl(Guest& g) {
    auto set_comp = [&](uint32_t ptr_off, uint32_t len_off, uint64_t scratch, const char16_t* s) {
        g.Str(scratch, s);
        g.ex->WriteU64(kUc + ptr_off, scratch);
        g.ex->WriteU32(kUc + len_off, static_cast<uint32_t>(std::char_traits<char16_t>::length(s)));
    };
    auto create = [&](uint16_t port, const std::u16string& expected) {
        uint8_t p[2] = {static_cast<uint8_t>(port & 0xFF), static_cast<uint8_t>(port >> 8)};
        assert(g.ex->WriteMem(kUc + kUcPort, p, 2));
        g.ex->WriteU32(kLen, 256);
        assert(g.C("WinHttpCreateUrl", {kUc, 0, kBuf, kLen}) == 1);
        assert(g.W(kBuf) == expected);
        assert(g.U32(kLen) == expected.size());
    };
    g.Zero(kUc, wh::kUrlComponentsSize);
    g.ex->WriteU32(kUc, wh::kUrlComponentsSize);
    g.ex->WriteU32(kUc + kUcScheme, static_cast<uint32_t>(wh::kSchemeHttp));
    set_comp(kUcSchemePtr, kUcSchemeLen, kComp, u"http");
    set_comp(kUcHostPtr, kUcHostLen, kComp + 0x100, u"example.com");
    set_comp(kUcPathPtr, kUcPathLen, kComp + 0x200, u"/hello");
    assert(g.U32(kUc + kUcUserLen) == 0 && g.U32(kUc + kUcPassLen) == 0);
    assert(g.U32(kUc + kUcExtraLen) == 0);

    create(80, u"http://example.com/hello"); // default HTTP port is omitted
    create(8080, u"http://example.com:8080/hello");
    create(0, u"http://example.com/hello");  // nPort == 0 means unspecified -> default, not ":0"
    // user / password
    set_comp(kUcUserPtr, kUcUserLen, kComp + 0x300, u"u");
    set_comp(kUcPassPtr, kUcPassLen, kComp + 0x400, u"p");
    create(80, u"http://u:p@example.com/hello");
    // query extra info is appended verbatim
    set_comp(kUcExtraPtr, kUcExtraLen, kComp + 0x500, u"?q=1");
    create(80, u"http://u:p@example.com/hello?q=1");
    // insufficient buffer reports the required WCHAR count (string + null)
    g.ex->WriteU32(kLen, 4);
    assert(g.C("WinHttpCreateUrl", {kUc, 0, kBuf, kLen}) == 0 && g.LastError() == wh::kErrInsufficientBuffer);
    assert(g.U32(kLen) == std::u16string(u"http://u:p@example.com/hello?q=1").size() + 1);
    // a null buffer with enough reported room is invalid, and a bad struct size is invalid
    g.ex->WriteU32(kLen, 256);
    assert(g.C("WinHttpCreateUrl", {kUc, 0, 0, kLen}) == 0 && g.LastError() == wh::kErrInvalidParameter);
    g.ex->WriteU32(kUc, 88);
    assert(g.C("WinHttpCreateUrl", {kUc, 0, kBuf, kLen}) == 0 && g.LastError() == wh::kErrInvalidParameter);
}

} // namespace

// What a MACKY_X64_HTTP_TRACE line may show of a request target.
void TestTracePath() {
    using macky::http_trace::SafePath;
    assert(SafePath("/Client/LoginWithSteam?sdk=x&ticket=SECRET") == "/Client/LoginWithSteam");
    assert(SafePath("/u/76561190000000000/items") == "/u/*/items");
    assert(SafePath("/t/abcdefghijklmnopqrstuvwxyzabcdefghijklmnop") == "/t/*");
    assert(SafePath("/v2/a.png#SECRET") == "/v2/a.png");
}

int main() {
    TestTracePath();
    std::signal(SIGPIPE, SIG_IGN);
    Server srv;
    const int fds_before = [] {
        int n = 0;
        for (int i = 0; i < 1024; ++i) if (::fcntl(i, F_GETFD) != -1) ++n;
        return n;
    }();
    {
        Guest g;
        TestGetAndQuery(g, srv, srv.port);
        TestPostEcho(g, srv, srv.port);
        TestFraming(g, srv, srv.port);
        TestOptionsAndTimeouts(g, srv.port);
        TestStatusCallback(g, srv.port);
        TestWaitsOffToken(g, srv.port);
        TestProxy(g, srv.port);
        TestCrackUrl(g);
        TestCreateUrl(g);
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
    std::puts("[x64_winhttp] session/connect/request, headers, Send/Write/Receive, QueryHeaders, framing, redirects, "
              "options, timeouts, callbacks, proxy, CrackUrl/CreateUrl OK");
    return 0;
}
