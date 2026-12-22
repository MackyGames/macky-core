// x64 shims: ws2_32.dll over BSD sockets (by name and by ordinal): WSAStartup / WSACleanup, per-thread errors, byte order,
// address text, name resolution, loopback UDP / TCP with sockaddr translation, select / WSAPoll, options, fd cleanup.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_ws2_32.hpp"

#include <fcntl.h>
#include <arpa/inet.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

#include <cassert>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace w = macky::ws2;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kWsaData = kData, kA = kData + 0x1000, kB = kData + 0x1100, kBuf = kData + 0x2000, kBuf2 = kData + 0x3000,
                   kSet = kData + 0x4000, kTv = kData + 0x4400, kLen = kData + 0x4500, kWsabuf = kData + 0x4600;

struct Guest {
    std::unique_ptr<X64HybridExecutor> ex = std::make_unique<X64HybridExecutor>();
    Guest() {
        assert(ex->Reset());
        assert(ex->MapRegion(kCode, 0x1000, "code"));
        assert(ex->MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(*ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex->WriteMem(kCode, &ret, 1));
        assert(ex->Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t C(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex->CallGuest(ex->AddImportTrampoline("ws2_32.dll", fn), a);
        assert(!ex->GuestCallFailed());
        return r;
    }
    int32_t I(const char* fn, std::initializer_list<uint64_t> a) { return static_cast<int32_t>(C(fn, a)); }
    uint32_t Err() { return static_cast<uint32_t>(C("#111", {})); }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex->ReadU32(va, v); return v; }
    // Windows sockaddr_in at `va`
    void SetIn(uint64_t va, uint16_t port_host, const char* ip) {
        uint8_t sa[16] = {};
        const uint16_t f = 2, p = __builtin_bswap16(port_host);
        std::memcpy(sa, &f, 2);
        std::memcpy(sa + 2, &p, 2);
        assert(inet_pton(AF_INET, ip, sa + 4) == 1);
        ex->WriteMem(va, sa, 16);
    }
    uint16_t PortOf(uint64_t va) { uint16_t p = 0; ex->ReadMem(va + 2, &p, 2); return __builtin_bswap16(p); }
    int OpenFds() { int n = 0; for (int i = 0; i < 1024; ++i) if (::fcntl(i, F_GETFD) != -1) ++n; return n; }
};

constexpr uint64_t kInvalid = ~0ull;

// A wait on the network leaves the execution token: another guest thread runs during a select that times out (20 ms) and
// during a name lookup, and a select on a socket with data returns at once although that thread never stops.
void TestWaitsLetOthersRun() {
    Guest g;
    assert(g.I("WSAStartup", {0x0202, kWsaData}) == 0);
    const uint64_t s = g.C("socket", {2, 2, 17});
    g.SetIn(kA, 0, "127.0.0.1");
    assert(g.I("bind", {s, kA, 16}) == 0);
    g.ex->WriteU32(kLen, 16);
    assert(g.I("getsockname", {s, kB, kLen}) == 0);
    // call rax(rcx, rdx, r8, r9, rbx); ret
    const uint8_t call[] = {0x48, 0x83, 0xEC, 0x38, 0x48, 0x89, 0x5C, 0x24, 0x20, 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x38, 0xC3};
    const uint8_t spin[] = {0x48, 0xFF, 0x01, 0xEB, 0xFB}; // inc qword [rcx]; jmp $-3
    g.ex->WriteMem(kCode + 0x100, call, sizeof(call));
    g.ex->WriteMem(kCode + 0x200, spin, sizeof(spin));
    const uint64_t slot = kBuf + 0x800;
    g.ex->WriteU64(slot, 0);
    assert(g.ex->CreateGuestThread(kCode + 0x200, slot, {}));
    using R = macky::X64CpuState;
    auto in_run = [&](const char* fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t x, uint64_t& others) {
        uint64_t before = 0, after = 0;
        g.ex->ReadU64(slot, before);
        auto& gpr = g.ex->Cpu().gpr;
        gpr[R::RAX] = g.ex->AddImportTrampoline("ws2_32.dll", fn);
        gpr[R::RCX] = a; gpr[R::RDX] = b; gpr[R::R8] = c; gpr[R::R9] = d; gpr[R::RBX] = x;
        assert(g.ex->Run(kCode + 0x100, 2000000000).reason == X64StopReason::Returned);
        g.ex->ReadU64(slot, after);
        others = after - before;
        return static_cast<int32_t>(g.ex->Cpu().gpr[R::RAX]);
    };
    uint64_t others = 0;
    g.ex->WriteU32(kSet, 1); g.ex->WriteU64(kSet + 8, s);
    g.ex->WriteU32(kTv, 0); g.ex->WriteU32(kTv + 4, 20000);
    assert(in_run("select", 0, kSet, 0, 0, kTv, others) == 0 && g.R32(kSet) == 0);
    assert(others > 10000); // 20 ms of real time
    g.ex->WriteMem(kBuf, "127.0.0.1", 10);
    assert(in_run("getaddrinfo", kBuf, 0, 0, kLen, 0, others) == 0);
    assert(others > 0);
    assert(g.I("sendto", {s, kBuf, 4, 0, kB, 16}) == 4);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    g.ex->WriteU32(kSet, 1); g.ex->WriteU64(kSet + 8, s);
    g.ex->WriteU32(kTv, 30);
    assert(in_run("select", 0, kSet, 0, 0, kTv, others) == 1 && g.R32(kSet) == 1);
    assert(others <= 100000);
    // curl's sets: the same socket in readfds and exceptfds, and in all three.
    const uint64_t kSet2 = kSet + 0x210;
    for (const uint64_t wr : {uint64_t{0}, kBuf + 0x400}) {
        for (const uint64_t set : {kSet, kSet2, kBuf + 0x400}) { g.ex->WriteU32(set, 1); g.ex->WriteU64(set + 8, s); }
        assert(in_run("select", 0, kSet, wr, kSet2, kTv, others) == (wr ? 2 : 1));
        assert(g.R32(kSet) == 1 && g.R32(kSet2) == 0 && g.R32(kBuf + 0x400) == 1);
    }
}

// select on a socket whose host descriptor is above FD_SETSIZE (1024): a game with many open files gets there.
void TestSelectHighDescriptor() {
    rlimit rl{};
    assert(getrlimit(RLIMIT_NOFILE, &rl) == 0);
    if (rl.rlim_cur < 2048) { rl.rlim_cur = 2048; if (setrlimit(RLIMIT_NOFILE, &rl) != 0) { std::puts("select above 1024: skipped (descriptor limit)"); return; } }
    std::vector<int> fill;
    for (int fd; (fd = ::open("/dev/null", O_RDONLY)) >= 0;) { fill.push_back(fd); if (fd > 1100) break; }
    {
        Guest g;
        assert(g.I("WSAStartup", {0x0202, kWsaData}) == 0);
        const uint64_t s = g.C("socket", {2, 2, 17});
        g.ex->WriteU32(kTv, 1); g.ex->WriteU32(kTv + 4, 0);
        g.ex->WriteU32(kSet, 1); g.ex->WriteU64(kSet + 8, s);
        assert(g.I("select", {0, 0, kSet, 0, kTv}) == 1 && g.R32(kSet) == 1); // writable
    }
    for (int fd : fill) ::close(fd);
}

int CountFds() {
    int n = 0;
    for (int i = 0; i < 1024; ++i) if (::fcntl(i, F_GETFD) != -1) ++n;
    return n;
}

void TestPure() {
    assert(w::ErrnoToWsa(EWOULDBLOCK) == 10035 && w::ErrnoToWsa(ECONNREFUSED) == 10061 && w::ErrnoToWsa(EADDRINUSE) == 10048);
    assert(w::ErrnoToWsa(ETIMEDOUT) == 10060 && w::ErrnoToWsa(EBADF) == 10009 && w::ErrnoToWsa(ENOTSOCK) == 10038 && w::ErrnoToWsa(99999) == 10022);
    // Windows sockaddr_in -> macOS (sa_len + u8 family) and back.
    uint8_t win[16] = {2, 0, 0x1F, 0x90, 127, 0, 0, 1};
    std::vector<uint8_t> host, back;
    assert(w::WinToHostSockaddr(win, 16, host) && host.size() == sizeof(sockaddr_in));
    const auto* h = reinterpret_cast<const sockaddr_in*>(host.data());
    assert(h->sin_len == 16 && h->sin_family == AF_INET && h->sin_port == htons(8080) && h->sin_addr.s_addr == htonl(0x7F000001));
    assert(w::HostToWinSockaddr(host.data(), host.size(), back) && back.size() == 16 && std::memcmp(back.data(), win, 8) == 0);
    // AF_INET6 is 23 on Windows and 30 on macOS.
    uint8_t w6[28] = {23, 0, 0x01, 0xBB};
    w6[8 + 15] = 1; // ::1
    assert(w::WinToHostSockaddr(w6, 28, host) && host.size() == sizeof(sockaddr_in6));
    const auto* h6 = reinterpret_cast<const sockaddr_in6*>(host.data());
    assert(h6->sin6_family == AF_INET6 && AF_INET6 == 30 && h6->sin6_port == htons(443) && h6->sin6_addr.s6_addr[15] == 1);
    assert(w::HostToWinSockaddr(host.data(), host.size(), back) && back.size() == 28 && back[0] == 23 && back[1] == 0 && back[23] == 1);
    uint8_t unix_sa[16] = {1, 0}; // AF_UNIX on Windows
    assert(!w::WinToHostSockaddr(unix_sa, 16, host) && !w::WinToHostSockaddr(win, 8, host) && !w::WinToHostSockaddr(w6, 16, host));
}

} // namespace

int main() {
    TestPure();
    const int fds_before = CountFds();
    {
        Guest g;

        // ---- before WSAStartup: sockets and name functions fail with WSANOTINITIALISED -------------------------------
        assert(g.C("socket", {2, 2, 17}) == kInvalid && g.Err() == w::kWsaeNotInitialised);
        assert(g.I("WSACleanup", {}) == -1 && g.Err() == w::kWsaeNotInitialised);

        // ---- WSAStartup / WSACleanup, by name and by ordinal ---------------------------------------------------------
        std::vector<uint8_t> junk(w::kSizeofWsaData, 0xEE);
        g.ex->WriteMem(kWsaData, junk.data(), junk.size());
        assert(g.I("#115", {0x0202, kWsaData}) == 0);
        std::vector<uint8_t> d(w::kSizeofWsaData);
        g.ex->ReadMem(kWsaData, d.data(), d.size());
        uint16_t v, hv;
        std::memcpy(&v, d.data(), 2);
        std::memcpy(&hv, d.data() + 2, 2);
        assert(v == 0x0202 && hv == 0x0202);
        assert(std::strcmp(reinterpret_cast<char*>(d.data() + 16), "WinSock 2.0") == 0);
        assert(std::strcmp(reinterpret_cast<char*>(d.data() + 16 + 257), "Running") == 0);
        assert(g.I("WSAStartup", {0x0101, kWsaData}) == 0);
        g.ex->ReadMem(kWsaData, &v, 2);
        assert(v == 0x0101);
        assert(g.I("WSAStartup", {0x0302, kWsaData}) == 0); // above 2.2: the highest supported is offered
        g.ex->ReadMem(kWsaData, &v, 2);
        assert(v == 0x0202);
        assert(g.I("WSAStartup", {0x0000, kWsaData}) == static_cast<int32_t>(w::kWsaeVerNotSupported));
        assert(g.I("WSAStartup", {0x0202, 0}) == static_cast<int32_t>(w::kWsaeFault));
        assert(g.I("#116", {}) == 0 && g.I("WSACleanup", {}) == 0 && g.I("#116", {}) == 0); // three balanced starts
        assert(g.I("#116", {}) == -1 && g.Err() == w::kWsaeNotInitialised);
        assert(g.I("WSAStartup", {0x0202, kWsaData}) == 0);

        // ---- WSAGetLastError / WSASetLastError ------------------------------------------------------------------------
        g.C("#112", {1234});
        assert(g.Err() == 1234 && g.C("WSAGetLastError", {}) == 1234);
        g.C("WSASetLastError", {0});
        assert(g.Err() == 0);

        // ---- byte order -----------------------------------------------------------------------------------------------
        assert(g.C("#9", {0x1234}) == 0x3412 && g.C("htons", {0x1234}) == 0x3412 && g.C("#15", {0x3412}) == 0x1234 && g.C("ntohs", {0x3412}) == 0x1234);
        assert(g.C("#8", {0x11223344}) == 0x44332211 && g.C("htonl", {0x11223344}) == 0x44332211);
        assert(g.C("#14", {0x44332211}) == 0x11223344 && g.C("ntohl", {0x44332211}) == 0x11223344);
        assert(g.C("htons", {0x1FFFF}) == 0xFFFF);

        // ---- address text ---------------------------------------------------------------------------------------------
        g.ex->WriteMem(kBuf, "192.168.1.20", 13);
        assert(g.I("inet_pton", {2, kBuf, kA}) == 1);
        uint8_t ip[4];
        g.ex->ReadMem(kA, ip, 4);
        assert(ip[0] == 192 && ip[1] == 168 && ip[2] == 1 && ip[3] == 20);
        g.ex->WriteMem(kBuf, "300.1.1.1", 10);
        assert(g.I("inet_pton", {2, kBuf, kA}) == 0);
        assert(g.I("inet_pton", {99, kBuf, kA}) == -1 && g.Err() == w::kWsaeAfNoSupport);
        g.ex->WriteMem(kBuf, "::1", 4);
        assert(g.I("inet_pton", {23, kBuf, kB}) == 1);
        assert(g.C("inet_ntop", {23, kB, kBuf2, 64}) == kBuf2 && g.ex->ReadCString(kBuf2) == "::1");
        assert(g.C("inet_ntop", {2, kA, kBuf2, 64}) == kBuf2 && g.ex->ReadCString(kBuf2) == "192.168.1.20");
        assert(g.C("inet_ntop", {2, kA, kBuf2, 4}) == 0 && g.Err() == w::kWsaeFault); // buffer too small
        uint32_t net; std::memcpy(&net, ip, 4);
        const uint64_t s = g.C("inet_ntoa", {net});
        assert(s && g.ex->ReadCString(s) == "192.168.1.20" && g.C("#12", {net}) == s); // same per-thread buffer
        g.ex->WriteMem(kBuf, "10.0.0.7", 9);
        assert(g.C("#11", {kBuf}) == 0x0700000A); // network order of 10.0.0.7 read as a little-endian u32
        g.ex->WriteMem(kBuf, "not an ip", 10);
        assert(g.C("#11", {kBuf}) == 0xFFFFFFFFu);

        // ---- gethostname ----------------------------------------------------------------------------------------------
        assert(g.I("#57", {kBuf, 256}) == 0);
        const std::string host = g.ex->ReadCString(kBuf);
        assert(!host.empty() && host.find('.') == std::string::npos);
        assert(g.I("gethostname", {kBuf, 1}) == -1 && g.Err() == w::kWsaeFault);

        // ---- bad handles ----------------------------------------------------------------------------------------------
        assert(g.I("closesocket", {0x1234}) == -1 && g.Err() == w::kWsaeNotSock);
        assert(g.I("send", {0x1234, kBuf, 1, 0}) == -1 && g.Err() == w::kWsaeNotSock);
        assert(g.C("socket", {99, 1, 0}) == kInvalid && g.Err() == w::kWsaeAfNoSupport);

        // ---- loopback UDP: socket / bind / sendto / recvfrom / closesocket --------------------------------------------
        const uint64_t rx = g.C("#23", {2, 2, 17}), tx = g.C("WSASocketW", {2, 2, 17, 0, 0, 1});
        assert(rx != kInvalid && tx != kInvalid && rx != tx && rx < 0x100000 && (rx % 4) == 0);
        g.SetIn(kA, 0, "127.0.0.1");
        assert(g.I("#2", {rx, kA, 16}) == 0);
        g.ex->WriteU32(kLen, 16);
        std::vector<uint8_t> zero(16, 0);
        g.ex->WriteMem(kB, zero.data(), 16);
        assert(g.I("#6", {rx, kB, kLen}) == 0 && g.R32(kLen) == 16);
        uint16_t fam = 0;
        g.ex->ReadMem(kB, &fam, 2);
        const uint16_t port = g.PortOf(kB);
        assert(fam == 2 && port != 0); // Windows layout: u16 family at +0 (macOS would have sa_len there)
        g.SetIn(kA, port, "127.0.0.1");
        g.ex->WriteMem(kBuf, "hello udp", 9);
        assert(g.I("#20", {tx, kBuf, 9, 0, kA, 16}) == 9);
        g.ex->WriteMem(kBuf2, zero.data(), 16);
        g.ex->WriteU32(kLen, 16);
        assert(g.I("#17", {rx, kBuf2, 64, 0, kB, kLen}) == 9);
        assert(g.ex->ReadCString(kBuf2, 9) == "hello udp");
        g.ex->ReadMem(kB, &fam, 2);
        uint8_t src[4];
        g.ex->ReadMem(kB + 4, src, 4);
        assert(fam == 2 && g.R32(kLen) == 16 && src[0] == 127 && src[3] == 1 && g.PortOf(kB) != 0 && g.PortOf(kB) != port);
        // WSASendTo / WSARecvFrom (WSABUF { u32 len; ptr })
        g.ex->WriteU32(kWsabuf, 5); g.ex->WriteU64(kWsabuf + 8, kBuf);
        g.SetIn(kA, port, "127.0.0.1");
        assert(g.I("WSASendTo", {tx, kWsabuf, 1, kLen, 0, kA, 16, 0, 0}) == 0 && g.R32(kLen) == 5);
        g.ex->WriteU32(kWsabuf, 32); g.ex->WriteU64(kWsabuf + 8, kBuf2);
        g.ex->WriteU32(kLen + 8, 0);
        g.ex->WriteU32(kLen + 16, 16);
        assert(g.I("WSARecvFrom", {rx, kWsabuf, 1, kLen, kLen + 8, kB, kLen + 16, 0, 0}) == 0 && g.R32(kLen) == 5);
        assert(g.ex->ReadCString(kBuf2, 5) == "hello");
        // Overlapped WSARecvFrom / WSASendTo with events, as PlayFab Party (PartyWin rva 0x1be01e / 0x1c18b1 / 0x1baaff).
        {
            auto k32 = [&](const char* fn, std::initializer_list<uint64_t> a) { return g.ex->CallGuest(g.ex->AddImportTrampoline("kernel32.dll", fn), a); };
            const uint64_t rov = kBuf + 0x400, tov = kBuf + 0x440, rdata = kBuf + 0x500, rbuf = kBuf + 0x480, from = kBuf + 0x600;
            const uint64_t rev = k32("CreateEventW", {0, 1, 1, 0}), tev = k32("CreateEventW", {0, 1, 0, 0}); // receive event starts signalled
            assert(rev && tev);
            uint8_t zov[32] = {};
            auto land = [] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }; // loopback delivery is not instantaneous
            auto arm = [&](uint64_t ov, uint64_t ev) { g.ex->WriteMem(ov, zov, 32); g.ex->WriteU64(ov + 24, ev); };
            auto recv_ov = [&](uint32_t cap) {
                g.ex->WriteU32(rbuf, cap); g.ex->WriteU64(rbuf + 8, rdata);
                g.ex->WriteU32(kLen + 8, 0);
                g.ex->WriteU32(kLen + 16, 16);
                arm(rov, rev);
                return g.I("WSARecvFrom", {rx, rbuf, 1, kLen, kLen + 8, from, kLen + 16, rov, 0});
            };
            uint64_t internal = 0;
            // Nothing queued: pending, the event is reset, a non-waiting WSAGetOverlappedResult says WSA_IO_INCOMPLETE.
            assert(recv_ov(64) == -1 && g.Err() == 997);
            g.ex->ReadU64(rov, internal);
            assert(internal == 0x103);
            assert(static_cast<uint32_t>(k32("WaitForSingleObject", {rev, 0})) == 0x102);
            assert(g.I("WSAGetOverlappedResult", {rx, rov, kLen + 24, 0, kLen + 28}) == 0 && g.Err() == 996);
            // An overlapped send completes at once and signals its event.
            g.ex->WriteMem(kBuf, "overlapped!", 11);
            g.ex->WriteU32(kWsabuf, 11); g.ex->WriteU64(kWsabuf + 8, kBuf);
            arm(tov, tev);
            assert(g.I("WSASendTo", {tx, kWsabuf, 1, kLen, 0, kA, 16, tov, 0}) == 0 && g.R32(kLen) == 11);
            assert(static_cast<uint32_t>(k32("WaitForSingleObject", {tev, 0})) == 0);
            assert(g.I("WSAGetOverlappedResult", {tx, tov, kLen + 24, 0, kLen + 28}) == 1 && g.R32(kLen + 24) == 11);
            land();
            // The datagram arrives: a wait on the receive event completes the pending receive.
            assert(static_cast<uint32_t>(k32("WaitForSingleObject", {rev, 1000})) == 0);
            g.ex->ReadU64(rov, internal);
            assert(internal == 0);
            assert(g.I("WSAGetOverlappedResult", {rx, rov, kLen + 24, 0, kLen + 28}) == 1 && g.R32(kLen + 24) == 11 && g.R32(kLen + 28) == 0);
            assert(g.ex->ReadCString(rdata, 11) == "overlapped!" && g.R32(kLen + 16) == 16 && g.PortOf(from) != 0);
            // A datagram already queued: the receive completes at the call (0, counts written, event signalled).
            arm(tov, tev);
            assert(g.I("WSASendTo", {tx, kWsabuf, 1, kLen, 0, kA, 16, tov, 0}) == 0);
            land();
            assert(recv_ov(64) == 0 && g.R32(kLen) == 11);
            assert(static_cast<uint32_t>(k32("WaitForSingleObject", {rev, 0})) == 0);
            // Too small a buffer: WSAEMSGSIZE with the bytes that fit and MSG_PARTIAL.
            arm(tov, tev);
            assert(g.I("WSASendTo", {tx, kWsabuf, 1, kLen, 0, kA, 16, tov, 0}) == 0);
            land();
            assert(recv_ov(4) == -1 && g.Err() == w::kWsaeMsgSize);
            assert(g.I("WSAGetOverlappedResult", {rx, rov, kLen + 24, 0, kLen + 28}) == 0 && g.Err() == w::kWsaeMsgSize);
            assert(g.R32(kLen + 24) == 4 && g.R32(kLen + 28) == 0x8000);
            // A waiting WSAGetOverlappedResult completes the receive itself.
            assert(recv_ov(64) == -1 && g.Err() == 997);
            arm(tov, tev);
            assert(g.I("WSASendTo", {tx, kWsabuf, 1, kLen, 0, kA, 16, tov, 0}) == 0);
            assert(g.I("WSAGetOverlappedResult", {rx, rov, kLen + 24, 1, kLen + 28}) == 1 && g.R32(kLen + 24) == 11);
            // Completion routines are refused.
            assert(g.I("WSARecvFrom", {rx, rbuf, 1, kLen, kLen + 8, from, kLen + 16, rov, 0x1234}) == -1 && g.Err() == w::kWsaeOpNotSupp);
            // closesocket aborts a pending receive: STATUS_CANCELLED and the event signalled.
            const uint64_t tmp = g.C("socket", {2, 2, 17});
            g.SetIn(kB, 0, "127.0.0.1");
            assert(g.I("bind", {tmp, kB, 16}) == 0);
            g.ex->WriteU32(rbuf, 64); g.ex->WriteU64(rbuf + 8, rdata);
            arm(rov, rev);
            assert(g.I("WSARecvFrom", {tmp, rbuf, 1, kLen, kLen + 8, from, kLen + 16, rov, 0}) == -1 && g.Err() == 997);
            assert(g.I("closesocket", {tmp}) == 0);
            g.ex->ReadU64(rov, internal);
            assert(internal == 0xC0000120 && static_cast<uint32_t>(k32("WaitForSingleObject", {rev, 0})) == 0);
            k32("CloseHandle", {rev});
            k32("CloseHandle", {tev});
        }
        // Non-blocking read of an empty socket: WSAEWOULDBLOCK.
        g.ex->WriteU32(kLen, 1);
        assert(g.I("#10", {rx, 0x8004667E, kLen}) == 0);
        assert(g.I("recv", {rx, kBuf2, 8, 0}) == -1 && g.Err() == w::kWsaeWouldBlock);
        assert(g.I("ioctlsocket", {rx, 0x4004667F, kLen}) == 0 && g.R32(kLen) == 0); // FIONREAD
        assert(g.I("ioctlsocket", {rx, 0x12345, kLen}) == -1 && g.Err() == w::kWsaeInval);
        // select / __WSAFDIsSet / WSAPoll
        g.ex->WriteU32(kSet, 1); g.ex->WriteU64(kSet + 8, rx);
        g.ex->WriteU32(kTv, 0); g.ex->WriteU32(kTv + 4, 0);
        assert(g.I("select", {0, kSet, 0, 0, kTv}) == 0 && g.R32(kSet) == 0);
        g.SetIn(kA, port, "127.0.0.1");
        assert(g.I("sendto", {tx, kBuf, 3, 0, kA, 16}) == 3);
        g.ex->WriteU32(kTv, 1);
        g.ex->WriteU32(kSet, 1); g.ex->WriteU64(kSet + 8, rx);
        assert(g.I("select", {0, kSet, 0, 0, kTv}) == 1 && g.R32(kSet) == 1);
        assert(g.I("#151", {rx, kSet}) == 1 && g.I("__WSAFDIsSet", {tx, kSet}) == 0);
        g.ex->WriteU64(kSet + 0x100, rx); g.ex->WriteMem(kSet + 0x108, "\x00\x01\x00\x00", 4); // WSAPOLLFD: events POLLRDNORM
        assert(g.I("WSAPoll", {kSet + 0x100, 1, 100}) == 1);
        uint16_t rev = 0;
        g.ex->ReadMem(kSet + 0x10A, &rev, 2);
        assert(rev & 0x100);
        assert(g.I("recv", {rx, kBuf2, 64, 0}) == 3);
        // Options: SO_RCVBUF round trip, SO_BROADCAST, unknown option, SO_ERROR clear, SO_TYPE.
        g.ex->WriteU32(kBuf2, 65536);
        assert(g.I("#21", {rx, 0xFFFF, 0x1002, kBuf2, 4}) == 0);
        g.ex->WriteU32(kLen, 4);
        assert(g.I("#7", {rx, 0xFFFF, 0x1002, kBuf2 + 16, kLen}) == 0 && g.R32(kBuf2 + 16) >= 65536 && g.R32(kLen) == 4);
        assert(g.I("setsockopt", {rx, 0xFFFF, 0x20, kBuf2, 4}) == 0);
        assert(g.I("setsockopt", {rx, 0xFFFF, 0x7777, kBuf2, 4}) == -1 && g.Err() == w::kWsaeNoProtoOpt);
        g.ex->WriteU32(kLen, 4);
        assert(g.I("getsockopt", {rx, 0xFFFF, 0x1007, kBuf2 + 16, kLen}) == 0 && g.R32(kBuf2 + 16) == 0);
        assert(g.I("getsockopt", {rx, 0xFFFF, 0x1008, kBuf2 + 16, kLen}) == 0 && g.R32(kBuf2 + 16) == 2); // SOCK_DGRAM
        g.ex->WriteU32(kBuf2, 250); // SO_RCVTIMEO in ms
        assert(g.I("setsockopt", {rx, 0xFFFF, 0x1006, kBuf2, 4}) == 0);
        g.ex->WriteU32(kLen, 4);
        assert(g.I("getsockopt", {rx, 0xFFFF, 0x1006, kBuf2 + 16, kLen}) == 0 && g.R32(kBuf2 + 16) == 250);
        assert(g.I("#3", {rx}) == 0 && g.I("closesocket", {tx}) == 0);
        assert(g.I("closesocket", {rx}) == -1 && g.Err() == w::kWsaeNotSock);

        // ---- loopback TCP: listen / connect / accept / send / recv / shutdown --------------------------------------------
        const uint64_t ls = g.C("socket", {2, 1, 6}), cs = g.C("socket", {2, 1, 6});
        g.SetIn(kA, 0, "127.0.0.1");
        assert(g.I("bind", {ls, kA, 16}) == 0 && g.I("#13", {ls, 0x7FFFFFFF}) == 0);
        g.ex->WriteU32(kLen, 16);
        assert(g.I("getsockname", {ls, kB, kLen}) == 0);
        const uint16_t lport = g.PortOf(kB);
        g.SetIn(kA, lport, "127.0.0.1");
        assert(g.I("#4", {cs, kA, 16}) == 0);
        g.ex->WriteU32(kLen, 16);
        g.ex->WriteMem(kB, zero.data(), 16);
        const uint64_t as = g.C("#1", {ls, kB, kLen});
        assert(as != kInvalid && as != ls && as != cs && g.R32(kLen) == 16);
        g.ex->ReadMem(kB, &fam, 2);
        assert(fam == 2 && g.PortOf(kB) != lport);
        g.ex->WriteU32(kLen, 16);
        assert(g.I("#5", {cs, kB, kLen}) == 0 && g.PortOf(kB) == lport); // getpeername of the client = the listener
        g.ex->WriteMem(kBuf, "ping over tcp", 14);
        assert(g.I("#19", {cs, kBuf, 14, 0}) == 14);
        assert(g.I("#16", {as, kBuf2, 64, 0}) == 14 && g.ex->ReadCString(kBuf2) == "ping over tcp");
        g.ex->WriteU32(kWsabuf, 4); g.ex->WriteU64(kWsabuf + 8, kBuf);
        assert(g.I("WSASend", {as, kWsabuf, 1, kLen, 0, 0, 0}) == 0 && g.R32(kLen) == 4);
        g.ex->WriteU32(kWsabuf, 2); g.ex->WriteU64(kWsabuf + 8, kBuf2);
        g.ex->WriteU32(kWsabuf + 16, 8); g.ex->WriteU64(kWsabuf + 24, kBuf2 + 0x100); // two buffers: 2 + 8 bytes
        g.ex->WriteU32(kLen + 8, 0);
        assert(g.I("WSARecv", {cs, kWsabuf, 2, kLen, kLen + 8, 0, 0}) == 0 && g.R32(kLen) == 4);
        assert(g.ex->ReadCString(kBuf2, 2) == "pi" && g.ex->ReadCString(kBuf2 + 0x100, 2) == "ng");
        assert(g.I("shutdown", {cs, 1}) == 0);
        assert(g.I("recv", {as, kBuf2, 8, 0}) == 0); // orderly close from the peer
        assert(g.I("shutdown", {cs, 9}) == -1 && g.Err() == w::kWsaeInval);
        // Connection refused: nobody listens on the closed port.
        assert(g.I("closesocket", {ls}) == 0);
        const uint64_t c2 = g.C("socket", {2, 1, 6});
        assert(g.I("connect", {c2, kA, 16}) == -1 && g.Err() == w::kWsaeConnRefused);
        assert(g.I("closesocket", {c2}) == 0 && g.I("closesocket", {as}) == 0);
        // Left open on purpose: the last WSACleanup must close them.
        const uint64_t leak1 = g.C("socket", {2, 1, 6}), leak2 = g.C("socket", {2, 2, 17});
        assert(leak1 != kInvalid && leak2 != kInvalid);
        assert(g.C("socket", {2, 1, 6}) != kInvalid);

        // ---- getaddrinfo / GetAddrInfoW / getnameinfo / gethostbyname with numeric hosts -------------------------------
        g.ex->WriteMem(kBuf, "127.0.0.1", 10);
        g.ex->WriteMem(kBuf + 0x20, "8080", 5);
        const int32_t hints[12] = {4 /* AI_NUMERICHOST */, 2, 2 /* SOCK_DGRAM */, 17, 0, 0, 0, 0, 0, 0, 0, 0};
        g.ex->WriteMem(kBuf2, hints, 48);
        assert(g.I("getaddrinfo", {kBuf, kBuf + 0x20, kBuf2, kLen}) == 0);
        uint64_t ai = 0;
        g.ex->ReadU64(kLen, ai);
        int32_t aih[4];
        g.ex->ReadMem(ai, aih, 16);
        uint64_t alen = 0, asa = 0, anext = 1;
        g.ex->ReadU64(ai + 16, alen); g.ex->ReadU64(ai + 32, asa); g.ex->ReadU64(ai + 40, anext);
        assert(aih[1] == 2 && aih[2] == 2 && aih[3] == 17 && alen == 16 && anext == 0);
        g.ex->ReadMem(asa, &fam, 2);
        assert(fam == 2 && g.PortOf(asa) == 8080);
        g.C("freeaddrinfo", {ai});
        // wide
        const uint16_t wn[] = {'1', '2', '7', '.', '0', '.', '0', '.', '1', 0}, wsv[] = {'9', '0', 0};
        g.ex->WriteMem(kBuf, wn, sizeof(wn));
        g.ex->WriteMem(kBuf + 0x40, wsv, sizeof(wsv));
        assert(g.I("GetAddrInfoW", {kBuf, kBuf + 0x40, kBuf2, kLen}) == 0);
        g.ex->ReadU64(kLen, ai);
        g.ex->ReadU64(ai + 32, asa);
        assert(g.PortOf(asa) == 90);
        g.C("FreeAddrInfoW", {ai});
        // GetAddrInfoExW, synchronous and with an OVERLAPPED + event (as PlayFab Party, PartyWin rva 0x1acfea / 0x1b09a2).
        assert(g.I("GetAddrInfoExW", {kBuf, kBuf + 0x40, 0, 0, kBuf2, kLen, 0, 0, 0, 0}) == 0);
        g.ex->ReadU64(kLen, ai);
        g.ex->ReadU64(ai + 32, asa);
        uint64_t exnext = 1;
        g.ex->ReadU64(ai + 64, exnext);
        assert(g.PortOf(asa) == 90 && exnext == 0);
        g.C("FreeAddrInfoExW", {ai});
        {
            const uint64_t ov = kBuf + 0x100, hcancel = kBuf + 0x180;
            const uint64_t ev = g.ex->CallGuest(g.ex->AddImportTrampoline("kernel32.dll", "CreateEventW"), {0, 1, 0, 0});
            assert(ev);
            uint8_t zero[32] = {};
            g.ex->WriteMem(ov, zero, 32);
            g.ex->WriteU64(ov + 24, ev);
            g.ex->WriteU64(kLen, 0);
            assert(g.I("GetAddrInfoExW", {kBuf, kBuf + 0x40, 0, 0, kBuf2, kLen, 0, ov, 0, hcancel}) == 997); // WSA_IO_PENDING
            assert(static_cast<uint32_t>(g.ex->CallGuest(g.ex->AddImportTrampoline("kernel32.dll", "WaitForSingleObject"), {ev, 0})) == 0);
            assert(g.I("GetAddrInfoExOverlappedResult", {ov}) == 0);
            g.ex->ReadU64(kLen, ai);
            g.ex->ReadU64(ai + 32, asa);
            assert(g.PortOf(asa) == 90);
            g.C("FreeAddrInfoExW", {ai});
            // A failed asynchronous lookup reports through Internal too.
            const uint16_t bad[] = {'n', 'o', '.', 's', 'u', 'c', 'h', '.', 'i', 'n', 'v', 'a', 'l', 'i', 'd', 0};
            g.ex->WriteMem(kBuf + 0x200, bad, sizeof(bad));
            assert(g.I("GetAddrInfoExW", {kBuf + 0x200, 0, 0, 0, kBuf2, kLen, 0, ov, 0, 0}) == 997);
            assert(g.I("GetAddrInfoExOverlappedResult", {ov}) == static_cast<int32_t>(w::kWsaeHostNotFound));
        }
        // a name that cannot exist (numeric-only flag with text) -> WSAHOST_NOT_FOUND
        g.ex->WriteMem(kBuf, "no.such.host.invalid", 21);
        assert(g.I("getaddrinfo", {kBuf, 0, kBuf2, kLen}) == static_cast<int32_t>(w::kWsaeHostNotFound) && g.Err() == w::kWsaeHostNotFound);
        // getnameinfo numeric
        g.SetIn(kA, 443, "127.0.0.1");
        assert(g.I("getnameinfo", {kA, 16, kBuf, 64, kBuf + 0x80, 16, 2 | 8}) == 0);
        assert(g.ex->ReadCString(kBuf) == "127.0.0.1" && g.ex->ReadCString(kBuf + 0x80) == "443");
        // gethostbyname("127.0.0.1")
        g.ex->WriteMem(kBuf, "127.0.0.1", 10);
        const uint64_t he = g.C("#52", {kBuf});
        assert(he);
        uint64_t lst = 0, ent0 = 0;
        uint16_t at = 0, hl = 0;
        g.ex->ReadMem(he + 16, &at, 2); g.ex->ReadMem(he + 18, &hl, 2); g.ex->ReadU64(he + 24, lst); g.ex->ReadU64(lst, ent0);
        uint8_t hip[4];
        g.ex->ReadMem(ent0, hip, 4);
        assert(at == 2 && hl == 4 && hip[0] == 127 && hip[3] == 1);
        // getservbyname("http", "tcp") from /etc/services
        g.ex->WriteMem(kBuf, "http", 5);
        g.ex->WriteMem(kBuf + 0x10, "tcp", 4);
        const uint64_t se = g.C("#55", {kBuf, kBuf + 0x10});
        if (se) {
            uint16_t sp = 0;
            g.ex->ReadMem(se + 16, &sp, 2);
            assert(__builtin_bswap16(sp) == 80);
            assert(g.C("#56", {g.C("htons", {80}), kBuf + 0x10}) != 0);
        }

        // ---- WSAIoctl ---------------------------------------------------------------------------------------------------
        const uint64_t is = g.C("socket", {2, 2, 17});
        g.ex->WriteU32(kBuf, 0);
        assert(g.I("WSAIoctl", {is, 0x9800000C, kBuf, 4, 0, 0, kLen, 0, 0}) == 0); // SIO_UDP_CONNRESET accepted
        assert(g.I("WSAIoctl", {is, 0xDEADBEEF, 0, 0, 0, 0, kLen, 0, 0}) == -1 && g.Err() == w::kWsaeOpNotSupp);
        assert(g.I("WSAIoctl", {is, 0x48000016, 0, 0, kBuf2, 0x200, kLen, 0, 0}) == 0); // SIO_ADDRESS_LIST_QUERY
        assert(g.R32(kLen) >= 8 && g.R32(kBuf2) * 16 + 8 <= g.R32(kLen));
        assert(g.I("closesocket", {is}) == 0);
        // Final WSACleanup closes whatever is left (no handle survives it).
        assert(g.I("WSACleanup", {}) == 0);
        assert(g.I("closesocket", {leak1}) == -1 && g.Err() == w::kWsaeNotSock);
        assert(CountFds() == fds_before + 0 || CountFds() <= fds_before + 0);
        // Sockets still open when the executor is destroyed are closed by it.
        assert(g.I("WSAStartup", {0x0202, kWsaData}) == 0);
        assert(g.C("socket", {2, 1, 6}) != kInvalid && g.C("socket", {2, 2, 17}) != kInvalid);
    }
    // Destroying the executor leaves no socket behind.
    assert(CountFds() == fds_before);
    TestWaitsLetOthersRun();
    TestSelectHighDescriptor();
    std::puts("test_x64_ws2_32: ok");
    return 0;
}
