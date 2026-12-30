// ws2_32.dll shims for PE32+ guests over BSD sockets (see the header).

#include "macky/x64_recomp/x64_shims_ws2_32.hpp"

#include "macky/x64_recomp/x64_http_trace.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace macky {

namespace ws2 {

uint32_t ErrnoToWsa(int err) {
    switch (err) {
        case 0: return 0;
        case EINTR: return 10004;
        case EBADF: return 10009;
        case EACCES: case EPERM: return 10013;
        case EFAULT: return 10014;
        case EINVAL: return 10022;
        case EMFILE: case ENFILE: return 10024;
        case EWOULDBLOCK: return 10035;
        case EINPROGRESS: return 10036;
        case EALREADY: return 10037;
        case ENOTSOCK: return 10038;
        case EDESTADDRREQ: return 10039;
        case EMSGSIZE: return 10040;
        case EPROTOTYPE: return 10041;
        case ENOPROTOOPT: return 10042;
        case EPROTONOSUPPORT: return 10043;
        case ESOCKTNOSUPPORT: return 10044;
        case EOPNOTSUPP: return 10045;
        case EPFNOSUPPORT: return 10046;
        case EAFNOSUPPORT: return 10047;
        case EADDRINUSE: return 10048;
        case EADDRNOTAVAIL: return 10049;
        case ENETDOWN: return 10050;
        case ENETUNREACH: return 10051;
        case ENETRESET: return 10052;
        case ECONNABORTED: return 10053;
        case ECONNRESET: case EPIPE: return 10054;
        case ENOBUFS: case ENOMEM: return 10055;
        case EISCONN: return 10056;
        case ENOTCONN: return 10057;
        case ESHUTDOWN: return 10058;
        case ETIMEDOUT: return 10060;
        case ECONNREFUSED: return 10061;
        case ELOOP: return 10062;
        case ENAMETOOLONG: return 10063;
        case EHOSTDOWN: return 10064;
        case EHOSTUNREACH: return 10065;
        case ENOTEMPTY: return 10066;
        default: return 10022;
    }
}

bool WinToHostSockaddr(const uint8_t* win, size_t len, std::vector<uint8_t>& host) {
    if (!win || len < 2) return false;
    uint16_t fam;
    std::memcpy(&fam, win, 2);
    if (fam == kWinAfInet) {
        if (len < 16) return false;
        sockaddr_in sa{};
        sa.sin_len = sizeof(sa);
        sa.sin_family = AF_INET;
        std::memcpy(&sa.sin_port, win + 2, 2);
        std::memcpy(&sa.sin_addr, win + 4, 4);
        host.assign(reinterpret_cast<uint8_t*>(&sa), reinterpret_cast<uint8_t*>(&sa) + sizeof(sa));
        return true;
    }
    if (fam == kWinAfInet6) {
        if (len < 28) return false;
        sockaddr_in6 sa{};
        sa.sin6_len = sizeof(sa);
        sa.sin6_family = AF_INET6;
        std::memcpy(&sa.sin6_port, win + 2, 2);
        std::memcpy(&sa.sin6_flowinfo, win + 4, 4);
        std::memcpy(&sa.sin6_addr, win + 8, 16);
        std::memcpy(&sa.sin6_scope_id, win + 24, 4);
        host.assign(reinterpret_cast<uint8_t*>(&sa), reinterpret_cast<uint8_t*>(&sa) + sizeof(sa));
        return true;
    }
    return false;
}

bool HostToWinSockaddr(const uint8_t* host, size_t len, std::vector<uint8_t>& win) {
    if (!host || len < 2) return false;
    const uint8_t fam = host[1];
    if (fam == AF_INET) {
        if (len < sizeof(sockaddr_in)) return false;
        sockaddr_in sa;
        std::memcpy(&sa, host, sizeof(sa));
        win.assign(16, 0);
        const uint16_t f = kWinAfInet;
        std::memcpy(win.data(), &f, 2);
        std::memcpy(win.data() + 2, &sa.sin_port, 2);
        std::memcpy(win.data() + 4, &sa.sin_addr, 4);
        return true;
    }
    if (fam == AF_INET6) {
        if (len < sizeof(sockaddr_in6)) return false;
        sockaddr_in6 sa;
        std::memcpy(&sa, host, sizeof(sa));
        win.assign(28, 0);
        const uint16_t f = kWinAfInet6;
        std::memcpy(win.data(), &f, 2);
        std::memcpy(win.data() + 2, &sa.sin6_port, 2);
        std::memcpy(win.data() + 4, &sa.sin6_flowinfo, 4);
        std::memcpy(win.data() + 8, &sa.sin6_addr, 16);
        std::memcpy(win.data() + 24, &sa.sin6_scope_id, 4);
        return true;
    }
    return false;
}

} // namespace ws2

namespace {

using R = X64CpuState;
using ws2::kSocketError;
constexpr uint64_t kTebLastError = 0x68;
constexpr size_t kMaxIo = 64u << 20;

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }
void RetInt(X64CpuState& cpu, int32_t v) { cpu.gpr[R::RAX] = static_cast<uint32_t>(v); }
void SetErr(X64HybridExecutor& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }
int32_t I32(uint64_t v) { return static_cast<int32_t>(static_cast<uint32_t>(v)); }

// Fails with a WSAE* code: SOCKET_ERROR (int).
bool Fail(X64CpuState& cpu, X64HybridExecutor& e, uint32_t code) {
    SetErr(e, code);
    RetInt(cpu, kSocketError);
    return true;
}
bool FailErrno(X64CpuState& cpu, X64HybridExecutor& e, int err = errno) { return Fail(cpu, e, ws2::ErrnoToWsa(err)); }
bool Ok(X64CpuState& cpu, X64HybridExecutor& e, int32_t v = 0) {
    (void)e;
    RetInt(cpu, v);
    return true;
}

struct Sock {
    int fd = -1;
    int family = 0, type = 0, proto = 0;
};

// Concurrent mode: a host thread in kevent() says when a pending overlapped receive has something to read, so that looking at the
// waits, which every guest thread does after nearly every import, costs no system call.
class RecvWatch {
public:
    explicit RecvWatch(X64HybridExecutor& ex) : ex_(ex), kq_(::kqueue()) {
        struct kevent ev;
        EV_SET(&ev, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        if (kq_ < 0 || ::kevent(kq_, &ev, 1, nullptr, 0, nullptr) != 0) Broken();
        else thread_ = std::thread([this] { Loop(); });
    }
    ~RecvWatch() {
        if (thread_.joinable()) {
            quit_.store(true, std::memory_order_relaxed);
            struct kevent ev;
            EV_SET(&ev, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
            ::kevent(kq_, &ev, 1, nullptr, 0, nullptr);
            thread_.join();
        }
        if (kq_ >= 0) ::close(kq_);
    }
    RecvWatch(const RecvWatch&) = delete;
    RecvWatch& operator=(const RecvWatch&) = delete;
    // One report the next time `fd` has data, an error or the end of the stream; at once if it has it already. close() disarms it.
    void Arm(int fd) {
        struct kevent ev;
        EV_SET(&ev, static_cast<uintptr_t>(fd), EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, nullptr);
        if (::kevent(kq_, &ev, 1, nullptr, 0, nullptr) != 0) Broken();
    }
    // Something was reported since the last call.
    bool Take() { return broken_ || (ready_.load(std::memory_order_relaxed) && ready_.exchange(false, std::memory_order_acquire)); }

private:
    void Broken() {
        if (!broken_) std::fprintf(stderr, "[ws2_32] kqueue: %s; pending receives are polled\n", std::strerror(errno));
        broken_ = true;
    }
    void Loop() {
        for (;;) {
            struct kevent evs[16];
            const int n = ::kevent(kq_, nullptr, 0, evs, 16, nullptr);
            if (quit_.load(std::memory_order_relaxed)) return;
            if (n <= 0) continue; // EINTR
            ready_.store(true, std::memory_order_release); // before the lock: a thread that blocks after it sees this
            ex_.HostEvent(quit_);
        }
    }
    X64HybridExecutor& ex_;
    int kq_;
    bool broken_ = false; // executor lock
    std::atomic<bool> ready_{false}, quit_{false};
    std::thread thread_;
};

struct State {
    std::mutex mu;
    uint32_t startups = 0;
    std::map<uint64_t, Sock> socks;
    uint64_t next_handle = 0x100;
    std::map<uint32_t, uint64_t> inet_ntoa_buf;  // guest thread -> 16-byte buffer
    std::map<uint32_t, uint64_t> hostent_block;  // guest thread -> last HOSTENT / SERVENT block (freed on the next call)
    std::map<uint32_t, uint64_t> servent_block;
    // Overlapped receives still waiting for a datagram (touched only with the execution token held: shims and the wait
    // poller). WSABUF arrays are captured at the call, as Winsock does; the buffers must stay valid until completion.
    struct PendingRecv {
        uint64_t socket = 0;
        std::vector<std::pair<uint64_t, uint32_t>> bufs; // (pointer, length)
        uint64_t from = 0, fromlen = 0;
        int wflags = 0;
        bool want_from = false;
        uint64_t ov = 0, event = 0;
    };
    std::vector<PendingRecv> pending;
    std::unique_ptr<RecvWatch> watch; // concurrent mode, from the first pending receive on
    std::set<uint32_t> host_waits; // guest threads in WaitForHost (AddHostWakeSource); token held
    // Result of each completed OVERLAPPED (Winsock error, flags) for WSAGetOverlappedResult.
    std::map<uint64_t, std::pair<uint32_t, uint32_t>> ov_result;

    ~State() {
        for (auto& [h, s] : socks) ::close(s.fd);
    }
    void CloseAll() {
        for (auto& [h, s] : socks) ::close(s.fd);
        socks.clear();
    }
    bool Fd(uint64_t h, int& fd) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = socks.find(h);
        if (it == socks.end()) return false;
        fd = it->second.fd;
        return true;
    }
    uint64_t Add(int fd, int family, int type, int proto) {
        std::lock_guard<std::mutex> lk(mu);
        const uint64_t h = next_handle;
        next_handle += 4;
        socks[h] = Sock{fd, family, type, proto};
        return h;
    }
    bool Initialised() {
        std::lock_guard<std::mutex> lk(mu);
        return startups > 0;
    }
};

int HostFamily(int win) {
    switch (win) {
        case ws2::kWinAfUnspec: return AF_UNSPEC;
        case ws2::kWinAfInet: return AF_INET;
        case ws2::kWinAfInet6: return AF_INET6;
        default: return -1;
    }
}
int WinFamily(int host) {
    switch (host) {
        case AF_INET: return ws2::kWinAfInet;
        case AF_INET6: return ws2::kWinAfInet6;
        default: return ws2::kWinAfUnspec;
    }
}

int HostMsgFlags(int w) {
    int f = 0;
    if (w & 1) f |= MSG_OOB;
    if (w & 2) f |= MSG_PEEK;
    if (w & 4) f |= MSG_DONTROUTE;
    if (w & 8) f |= MSG_WAITALL;
    return f;
}

std::string Narrow(const std::u16string& w) {
    std::string s;
    for (char16_t c : w) {
        if (c < 0x80) s += static_cast<char>(c);
        else if (c < 0x800) { s += static_cast<char>(0xC0 | (c >> 6)); s += static_cast<char>(0x80 | (c & 0x3F)); }
        else { s += static_cast<char>(0xE0 | (c >> 12)); s += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); s += static_cast<char>(0x80 | (c & 0x3F)); }
    }
    return s;
}
std::u16string Widen(const std::string& s) {
    std::u16string w;
    for (unsigned char c : s) w += static_cast<char16_t>(c); // names resolved here are ASCII (IDNA is the resolver's job)
    return w;
}
std::string ReadWString(X64HybridExecutor& e, uint64_t va, size_t max = 512) {
    std::u16string w;
    for (size_t i = 0; i < max; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + i * 2, &c, 2) || c == 0) break;
        w += static_cast<char16_t>(c);
    }
    return Narrow(w);
}

// Reads a Windows sockaddr from the guest and converts it. `len` is the guest's namelen.
bool ReadSockaddr(X64HybridExecutor& e, uint64_t va, int len, std::vector<uint8_t>& host) {
    if (!va || len < 2 || len > 256) return false;
    std::vector<uint8_t> w(static_cast<size_t>(len));
    if (!e.ReadMem(va, w.data(), w.size())) return false;
    return ws2::WinToHostSockaddr(w.data(), w.size(), host);
}
// Writes a host sockaddr to the guest buffer `va` (capacity *lenp), updates *lenp with the full Windows size.
void WriteSockaddr(X64HybridExecutor& e, uint64_t va, uint64_t lenp, const sockaddr_storage& ss) {
    std::vector<uint8_t> w;
    if (!va || !lenp) return;
    if (!ws2::HostToWinSockaddr(reinterpret_cast<const uint8_t*>(&ss), ss.ss_len ? ss.ss_len : sizeof(ss), w)) return;
    int32_t cap = 0;
    if (!e.ReadU32(lenp, reinterpret_cast<uint32_t&>(cap))) return;
    const size_t n = std::min<size_t>(w.size(), cap > 0 ? static_cast<size_t>(cap) : 0);
    if (n) e.WriteMem(va, w.data(), n);
    e.WriteU32(lenp, static_cast<uint32_t>(w.size()));
}

uint32_t EaiToWsa(int rc) {
    switch (rc) {
        case EAI_NONAME: return ws2::kWsaeHostNotFound;
        case EAI_AGAIN: return ws2::kWsaeTryAgain;
        case EAI_FAIL: return ws2::kWsaeNoRecovery;
        case EAI_FAMILY: return ws2::kWsaeAfNoSupport;
        case EAI_SOCKTYPE: return 10044;
        case EAI_SERVICE: return 10109; // WSATYPE_NOT_FOUND
        case EAI_BADFLAGS: return ws2::kWsaeInval;
        case EAI_MEMORY: return 8;      // WSA_NOT_ENOUGH_MEMORY
        case EAI_SYSTEM: return ws2::ErrnoToWsa(errno);
        default: return ws2::kWsaeNoData;
    }
}

int HostAiFlags(int w) {
    int f = 0;
    if (w & 1) f |= AI_PASSIVE;
    if (w & 2) f |= AI_CANONNAME;
    if (w & 4) f |= AI_NUMERICHOST;
    if (w & 8) f |= AI_NUMERICSERV;
    if (w & 0x100) f |= AI_ALL;
    if (w & 0x400) f |= AI_ADDRCONFIG;
    if (w & 0x800) f |= AI_V4MAPPED;
    return f;
}

// Blocks the guest thread until ready() (host state only) or `micros` of real time, without the execution token: the other
// guest threads run meanwhile. Real time, because the peer lives in it and the guest's clock is slower while a game loads.
// True: ready, and the thread gets the I/O boost (its peer's timeout is running).
bool WaitForHost(State& st, X64HybridExecutor& e, const std::function<bool()>& ready, bool infinite, uint64_t micros, const char* what) {
    struct Mark { // also on the unwind of a killed thread
        State& st;
        uint32_t tid;
        Mark(State& s, uint32_t t) : st(s), tid(t) { st.host_waits.insert(tid); }
        ~Mark() { st.host_waits.erase(tid); }
    } mark(st, e.CurrentThreadId());
    const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    auto left = [&]() -> uint64_t { // microseconds
        const uint64_t gone = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1000;
        return infinite ? ~0ull : gone >= micros ? 0 : micros - gone;
    };
    bool ok = false;
    const auto check = [&] { return (ok = ready()) || left() == 0; };
    // In slices of the guest's clock: the network ends the wait, so it must never count as a deadlock of the guest.
    while (!check() && !e.StopRequested()) {
        const uint64_t slice = std::clamp<uint64_t>(left(), 1, 100000);
        if (e.BlockCurrentThread(check, false, slice, what) == X64HybridExecutor::WaitResult::Ready) break;
    }
    if (ok) e.BoostCurrentThread();
    return ok;
}

// getaddrinfo on a host thread: a lookup takes tens to hundreds of ms and must not stop the guest's other threads.
int Lookup(State& st, X64HybridExecutor& e, const std::string& node, const std::string& service, const addrinfo& hints, addrinfo** res) {
    struct Job { // shared: a guest thread killed in the wait leaves the lookup to finish alone
        std::string node, service;
        addrinfo hints;
        addrinfo* res = nullptr;
        int rc = EAI_AGAIN, err = 0;
        std::atomic<bool> done{false};
        ~Job() { if (res) ::freeaddrinfo(res); }
    };
    auto job = std::make_shared<Job>();
    job->node = node;
    job->service = service;
    job->hints = hints;
    std::thread([job] {
        job->rc = ::getaddrinfo(job->node.empty() ? nullptr : job->node.c_str(), job->service.empty() ? nullptr : job->service.c_str(), &job->hints, &job->res);
        job->err = errno;
        job->done.store(true, std::memory_order_release);
    }).detach();
    if (!WaitForHost(st, e, [job] { return job->done.load(std::memory_order_acquire); }, true, 0, "getaddrinfo")) return EAI_AGAIN; // stopping
    *res = std::exchange(job->res, nullptr);
    errno = job->err; // EAI_SYSTEM
    return job->rc;
}

// Per-thread guest scratch blocks (freed when replaced).
uint64_t ReplaceBlock(X64HybridExecutor& e, std::map<uint32_t, uint64_t>& m, uint32_t tid, uint64_t size) {
    auto it = m.find(tid);
    if (it != m.end() && it->second) e.HeapFree(it->second);
    const uint64_t va = e.HeapAlloc(size, true);
    m[tid] = va;
    return va;
}

// Gathers a WSABUF array (u32 len, pad, ptr: 16 bytes each) into one host buffer.
bool GatherBufs(X64HybridExecutor& e, uint64_t bufs, uint32_t count, std::vector<uint8_t>& out) {
    if (!bufs || count == 0 || count > 1024) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t len = 0;
        uint64_t p = 0;
        if (!e.ReadU32(bufs + i * 16, len) || !e.ReadU64(bufs + i * 16 + 8, p)) return false;
        if (len > kMaxIo || out.size() + len > kMaxIo) return false;
        const size_t at = out.size();
        out.resize(at + len);
        if (len && !e.ReadMem(p, out.data() + at, len)) return false;
    }
    return true;
}
// Scatters received bytes over a WSABUF array.
void ScatterBufs(X64HybridExecutor& e, uint64_t bufs, uint32_t count, const uint8_t* data, size_t n) {
    size_t off = 0;
    for (uint32_t i = 0; i < count && off < n; ++i) {
        uint32_t len = 0;
        uint64_t p = 0;
        e.ReadU32(bufs + i * 16, len);
        e.ReadU64(bufs + i * 16 + 8, p);
        const size_t k = std::min<size_t>(len, n - off);
        if (k) e.WriteMem(p, data + off, k);
        off += k;
    }
}
uint64_t BufsCapacity(X64HybridExecutor& e, uint64_t bufs, uint32_t count) {
    uint64_t cap = 0;
    for (uint32_t i = 0; i < count && i < 1024; ++i) {
        uint32_t len = 0;
        e.ReadU32(bufs + i * 16, len);
        cap += len;
    }
    return std::min<uint64_t>(cap, kMaxIo);
}

bool SetNonBlocking(int fd, bool on) {
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl < 0) return false;
    fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    return ::fcntl(fd, F_SETFL, fl) == 0;
}

// The sockopts whose (level, name) means the same thing and take a plain int on both systems.
bool PlainIntOpt(int level, int name) {
    if (level == 0xFFFF) { // SOL_SOCKET
        switch (name) { case 0x4: case 0x8: case 0x20: case 0x1001: case 0x1002: case 0x1007: case 0x1008: case 0x2: case 0x10: return true; default: return false; }
        // SO_REUSEADDR, SO_KEEPALIVE, SO_BROADCAST, SO_SNDBUF, SO_RCVBUF, SO_ERROR, SO_TYPE, SO_ACCEPTCONN, SO_DONTROUTE
    }
    if (level == IPPROTO_TCP) return name == 1; // TCP_NODELAY
    if (level == IPPROTO_IP) return name == 2 || name == 3 || name == 4; // IP_HDRINCL, IP_TOS, IP_TTL
    if (level == IPPROTO_IPV6) return name == 27 || name == 4; // IPV6_V6ONLY, IPV6_UNICAST_HOPS
    return false;
}

// Generic send / recv core. flags are the Windows MSG_* bits.
struct Io {
    State& st;
    X64CpuState& cpu;
    X64HybridExecutor& e;
};

bool DoSend(Io io, uint64_t s, const std::vector<uint8_t>& data, int wflags, uint64_t to, int tolen, int64_t& sent) {
    int fd;
    if (!io.st.Fd(s, fd)) { SetErr(io.e, ws2::kWsaeNotSock); return false; }
    ssize_t n;
    if (to) {
        std::vector<uint8_t> ha;
        if (!ReadSockaddr(io.e, to, tolen, ha)) { SetErr(io.e, ws2::kWsaeAfNoSupport); return false; }
        n = ::sendto(fd, data.data(), data.size(), HostMsgFlags(wflags), reinterpret_cast<sockaddr*>(ha.data()), static_cast<socklen_t>(ha.size()));
    } else {
        n = ::send(fd, data.data(), data.size(), HostMsgFlags(wflags));
    }
    if (n < 0) { SetErr(io.e, ws2::ErrnoToWsa(errno)); return false; }
    sent = n;
    return true;
}

bool DoRecv(Io io, uint64_t s, size_t cap, int wflags, std::vector<uint8_t>& out, uint64_t from, uint64_t fromlen, bool want_from) {
    int fd;
    if (!io.st.Fd(s, fd)) { SetErr(io.e, ws2::kWsaeNotSock); return false; }
    out.assign(std::min(cap, kMaxIo), 0);
    sockaddr_storage ss{};
    socklen_t sl = sizeof(ss);
    ssize_t n = want_from ? ::recvfrom(fd, out.data(), out.size(), HostMsgFlags(wflags), reinterpret_cast<sockaddr*>(&ss), &sl)
                          : ::recv(fd, out.data(), out.size(), HostMsgFlags(wflags));
    if (n < 0) {
        const int err = errno;
        SetErr(io.e, ws2::ErrnoToWsa(err));
        return false;
    }
    out.resize(static_cast<size_t>(n));
    if (want_from && from && sl > 0) {
        if (ss.ss_len == 0) ss.ss_len = static_cast<uint8_t>(sl);
        WriteSockaddr(io.e, from, fromlen, ss);
    }
    return true;
}

// ---- overlapped I/O ------------------------------------------------------------------------------------------------
// OVERLAPPED (x64): Internal (NTSTATUS) at +0, InternalHigh (bytes) at +8, Offset/OffsetHigh at +16, hEvent at +24.
constexpr uint64_t kStatusPending = 0x103;
constexpr uint32_t kWsaIoPending = 997, kWsaIoIncomplete = 996, kWsaOperationAborted = 995;

uint64_t NtStatusOfWsa(uint32_t wsa) {
    switch (wsa) {
        case 0: return 0;
        case kWsaOperationAborted: return 0xC0000120; // STATUS_CANCELLED
        case ws2::kWsaeMsgSize: return 0x80000005;    // STATUS_BUFFER_OVERFLOW
        case ws2::kWsaeConnReset: return 0xC000020D;  // STATUS_CONNECTION_RESET
        case ws2::kWsaeNetUnreach: return 0xC000023C; // STATUS_NETWORK_UNREACHABLE
        case ws2::kWsaeHostUnreach: return 0xC000023D; // STATUS_HOST_UNREACHABLE
        case ws2::kWsaeConnRefused: return 0xC0000236; // STATUS_CONNECTION_REFUSED
        case ws2::kWsaeAcces: return 0xC0000022;      // STATUS_ACCESS_DENIED
        default: return 0xC0000001;                   // STATUS_UNSUCCESSFUL
    }
}

// Completes an OVERLAPPED: Internal / InternalHigh, the result for WSAGetOverlappedResult and hEvent signalled (the low
// bit of hEvent only keeps the completion off an I/O completion port).
void CompleteOverlapped(State& st, X64HybridExecutor& e, uint64_t ov, uint64_t event, uint32_t wsa, uint64_t bytes, uint32_t flags) {
    e.WriteU64(ov, NtStatusOfWsa(wsa));
    e.WriteU64(ov + 8, bytes);
    st.ov_result[ov] = {wsa, flags};
    if (event & ~1ull) X64SetEventHandleState(e, event & ~1ull, true);
}

// One non-blocking attempt at a pending receive. False: still nothing to read.
bool TryRecv(State& st, X64HybridExecutor& e, const State::PendingRecv& p, uint32_t& wsa, size_t& got, uint32_t& out_flags) {
    wsa = 0;
    got = 0;
    out_flags = 0;
    int fd;
    if (!st.Fd(p.socket, fd)) { wsa = kWsaOperationAborted; return true; }
    size_t cap = 0;
    for (auto& b : p.bufs) cap += b.second;
    cap = std::min(cap, kMaxIo);
    std::vector<uint8_t> data(cap ? cap : 1);
    sockaddr_storage ss{};
    iovec iov{data.data(), cap};
    msghdr m{};
    m.msg_name = &ss;
    m.msg_namelen = sizeof(ss);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    const ssize_t n = ::recvmsg(fd, &m, HostMsgFlags(p.wflags) | MSG_DONTWAIT);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return false;
        wsa = ws2::ErrnoToWsa(errno);
        return true;
    }
    got = static_cast<size_t>(n);
    size_t off = 0;
    for (auto& b : p.bufs) {
        if (off >= got) break;
        const size_t k = std::min<size_t>(b.second, got - off);
        if (k) e.WriteMem(b.first, data.data() + off, k);
        off += k;
    }
    if (p.want_from && p.from && m.msg_namelen > 0) {
        if (ss.ss_len == 0) ss.ss_len = static_cast<uint8_t>(m.msg_namelen);
        WriteSockaddr(e, p.from, p.fromlen, ss);
    }
    if (m.msg_flags & MSG_TRUNC) { wsa = ws2::kWsaeMsgSize; out_flags = 0x8000; } // MSG_PARTIAL
    return true;
}

// The wait poller: completes every pending receive that has a datagram (or an error) now.
void PumpPending(State& st, X64HybridExecutor& e) {
    struct Note {
        X64HybridExecutor& e;
        uint64_t calls = 0, from = X64HybridExecutor::WakeTrace() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
        ~Note() { e.NoteSocketPoll(calls, from ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from : 0); }
    } note{e};
    for (size_t i = 0; i < st.pending.size();) {
        ++note.calls;
        uint32_t wsa, flags;
        size_t got;
        if (!TryRecv(st, e, st.pending[i], wsa, got, flags)) { ++i; continue; }
        const auto p = std::move(st.pending[i]);
        st.pending.erase(st.pending.begin() + static_cast<std::ptrdiff_t>(i));
        CompleteOverlapped(st, e, p.ov, p.event, wsa, got, flags);
    }
}

void AddPending(State& st, X64HybridExecutor& e, State::PendingRecv p, int fd) {
    st.pending.push_back(std::move(p));
    if (e.ThreadMode() != X64ThreadMode::Concurrent) return;
    e.SetHostEventsPending(&st, st.pending.size());
    if (!st.watch) st.watch = std::make_unique<RecvWatch>(e);
    st.watch->Arm(fd);
}

// What the waits call. Serial mode asks the sockets every time, as its schedule always did.
void PollPending(State& st, X64HybridExecutor& e) {
    if (st.pending.empty()) return;
    if (!st.watch) return PumpPending(st, e);
    if (!st.watch->Take()) return;
    PumpPending(st, e);
    for (const auto& p : st.pending) // those with nothing to read yet, or whose datagram another receive took
        if (int fd; st.Fd(p.socket, fd)) st.watch->Arm(fd);
    e.SetHostEventsPending(&st, st.pending.size());
}

// closesocket / WSACleanup: the socket's pending receives end with WSA_OPERATION_ABORTED (all of them when socket == 0).
void AbortPending(State& st, X64HybridExecutor& e, uint64_t socket) {
    for (size_t i = 0; i < st.pending.size();) {
        if (socket && st.pending[i].socket != socket) { ++i; continue; }
        const auto p = std::move(st.pending[i]);
        st.pending.erase(st.pending.begin() + static_cast<std::ptrdiff_t>(i));
        CompleteOverlapped(st, e, p.ov, p.event, kWsaOperationAborted, 0, 0);
    }
    if (st.watch) e.SetHostEventsPending(&st, st.pending.size());
}

bool InterfaceAddresses(std::vector<std::vector<uint8_t>>& out) {
    ifaddrs* ifa = nullptr;
    if (::getifaddrs(&ifa) != 0) return false;
    for (ifaddrs* p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
        std::vector<uint8_t> w;
        if (ws2::HostToWinSockaddr(reinterpret_cast<const uint8_t*>(p->ifa_addr), p->ifa_addr->sa_len, w)) out.push_back(std::move(w));
    }
    ::freeifaddrs(ifa);
    return true;
}

// Builds an ADDRINFO list (x64: 48-byte nodes) in guest memory. wide: ai_canonname is a wchar_t string.
uint64_t BuildAddrInfo(X64HybridExecutor& e, const addrinfo* head, bool wide) {
    uint64_t first = 0, prev = 0;
    for (const addrinfo* a = head; a; a = a->ai_next) {
        std::vector<uint8_t> w;
        if (!a->ai_addr || !ws2::HostToWinSockaddr(reinterpret_cast<const uint8_t*>(a->ai_addr), a->ai_addr->sa_len, w)) continue;
        const std::string canon = a->ai_canonname ? a->ai_canonname : "";
        const size_t canon_bytes = canon.empty() ? 0 : (canon.size() + 1) * (wide ? 2 : 1);
        const uint64_t blk = e.HeapAlloc(48 + 32 + canon_bytes, true);
        if (!blk) break;
        const uint64_t sa_va = blk + 48, cn_va = blk + 80;
        const int32_t hdr[4] = {0, WinFamily(a->ai_family), a->ai_socktype, a->ai_protocol};
        e.WriteMem(blk, hdr, sizeof(hdr));
        e.WriteU64(blk + 16, w.size());
        e.WriteU64(blk + 24, canon_bytes ? cn_va : 0);
        e.WriteU64(blk + 32, sa_va);
        e.WriteU64(blk + 40, 0);
        e.WriteMem(sa_va, w.data(), w.size());
        if (canon_bytes) {
            if (wide) { const auto ws = Widen(canon); e.WriteMem(cn_va, ws.c_str(), (ws.size() + 1) * 2); }
            else e.WriteMem(cn_va, canon.c_str(), canon.size() + 1);
        }
        if (!first) first = blk;
        if (prev) e.WriteU64(prev + 40, blk);
        prev = blk;
    }
    return first;
}

void FreeAddrInfo(X64HybridExecutor& e, uint64_t va) {
    for (int guard = 0; va && guard < 4096; ++guard) {
        uint64_t next = 0;
        e.ReadU64(va + 40, next);
        e.HeapFree(va);
        va = next;
    }
}

// ADDRINFOEXW / ADDRINFOEXA list (x64: 72-byte nodes: flags, family, socktype, protocol, addrlen, canonname, addr, blob,
// bloblen, provider, next). No blob or provider: the DNS namespace has none.
uint64_t BuildAddrInfoEx(X64HybridExecutor& e, const addrinfo* head, bool wide) {
    uint64_t first = 0, prev = 0;
    for (const addrinfo* a = head; a; a = a->ai_next) {
        std::vector<uint8_t> w;
        if (!a->ai_addr || !ws2::HostToWinSockaddr(reinterpret_cast<const uint8_t*>(a->ai_addr), a->ai_addr->sa_len, w)) continue;
        const std::string canon = a->ai_canonname ? a->ai_canonname : "";
        const size_t canon_bytes = canon.empty() ? 0 : (canon.size() + 1) * (wide ? 2 : 1);
        const uint64_t blk = e.HeapAlloc(72 + 32 + canon_bytes, true);
        if (!blk) break;
        const uint64_t sa_va = blk + 72, cn_va = blk + 104;
        const int32_t hdr[4] = {0, WinFamily(a->ai_family), a->ai_socktype, a->ai_protocol};
        e.WriteMem(blk, hdr, sizeof(hdr));
        e.WriteU64(blk + 16, w.size());
        e.WriteU64(blk + 24, canon_bytes ? cn_va : 0);
        e.WriteU64(blk + 32, sa_va);
        e.WriteMem(sa_va, w.data(), w.size());
        if (canon_bytes) {
            if (wide) { const auto ws = Widen(canon); e.WriteMem(cn_va, ws.c_str(), (ws.size() + 1) * 2); }
            else e.WriteMem(cn_va, canon.c_str(), canon.size() + 1);
        }
        if (!first) first = blk;
        if (prev) e.WriteU64(prev + 64, blk);
        prev = blk;
    }
    return first;
}

void FreeAddrInfoEx(X64HybridExecutor& e, uint64_t va) {
    for (int guard = 0; va && guard < 4096; ++guard) {
        uint64_t next = 0;
        e.ReadU64(va + 64, next);
        e.HeapFree(va);
        va = next;
    }
}

// MACKY_X64_HTTP_TRACE: one line per connect / closesocket / name lookup, per failed call (WSAEWOULDBLOCK is normal flow and
// stays out), per send / recv that moved data and per call that took 5 ms or more. Only the function, socket, host fd,
// looked-up name, byte counts, error and times (host ms, the thread's own steps, its wait for the execution token, the
// call's own duration): never an address or data.
X64HybridExecutor::ImportHandler Traced(std::shared_ptr<State> st, std::string name, X64HybridExecutor::ImportHandler h) {
    struct Totals {
        std::mutex mu;
        std::map<uint64_t, std::pair<uint64_t, uint64_t>> io; // socket -> bytes sent, received
    };
    static const auto totals = std::make_shared<Totals>();
    return [st, name, h](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t a0 = e.Arg(0);
        const uint32_t tid = e.CurrentThreadId();
        const bool lookup = name == "getaddrinfo" || name == "GetAddrInfoW", close = name == "closesocket";
        const std::string host = !lookup || !a0 ? "" : name == "getaddrinfo" ? e.ReadCString(a0, 256) : ReadWString(e, a0, 256);
        int fd = -1;
        if (!lookup) st->Fd(a0, fd);
        const auto now = [] { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); };
        const uint64_t from = now();
        const bool r = h(cpu, e);
        const uint64_t took = (now() - from) / 1000000;
        const int32_t rc = static_cast<int32_t>(static_cast<uint32_t>(cpu.gpr[R::RAX]));
        uint32_t err = 0;
        e.ReadU32(e.Teb() + kTebLastError, err);
        std::lock_guard<std::mutex> lk(totals->mu);
        const bool io = rc > 0 && (name == "send" || name == "recv");
        if (io) (name == "send" ? totals->io[a0].first : totals->io[a0].second) += static_cast<uint32_t>(rc);
        if (!lookup && !close && !io && name != "connect" && took < 5 && (rc != kSocketError || err == ws2::kWsaeWouldBlock)) return r;
        char extra[320] = "";
        if (lookup) std::snprintf(extra, sizeof(extra), " %s", host.c_str());
        if (close) {
            std::snprintf(extra, sizeof(extra), " sent %llu received %llu", static_cast<unsigned long long>(totals->io[a0].first),
                          static_cast<unsigned long long>(totals->io[a0].second));
            totals->io.erase(a0);
        }
        std::fprintf(stderr, "[ws2_32] %llu ms t%u %s(0x%llx) fd %d%s -> %d err %u | steps %llu token wait %llu ms, call %llu ms\n",
                     static_cast<unsigned long long>(from / 1000000), tid, name.c_str(), static_cast<unsigned long long>(lookup ? 0 : a0), fd, extra, rc,
                     rc == kSocketError ? err : 0, static_cast<unsigned long long>(e.CurrentThreadSteps()),
                     static_cast<unsigned long long>(e.CurrentThreadTokenWaitNs() / 1000000), static_cast<unsigned long long>(took));
        return r;
    };
}

} // namespace

void RegisterX64Ws2_32Shims(X64HybridExecutor& ex) {
    using H = X64HybridExecutor::ImportHandler;
    auto st = std::make_shared<State>();
    // "ws2_32.dll!name" and, when the DLL exports it by ordinal, "ws2_32.dll!#n" (same handler).
    const bool trace = http_trace::Enabled();
    static constexpr const char* kTraced[] = {"connect", "closesocket", "send", "recv", "select", "WSAPoll", "getsockopt", "setsockopt",
                                              "ioctlsocket", "WSAIoctl", "getsockname", "getpeername", "getaddrinfo", "GetAddrInfoW"};
    auto reg = [&](const char* name, int ordinal, H h) {
        if (trace && std::find(std::begin(kTraced), std::end(kTraced), std::string_view(name)) != std::end(kTraced)) h = Traced(st, name, std::move(h));
        if (ordinal > 0) ex.RegisterImport("ws2_32.dll!#" + std::to_string(ordinal), h);
        ex.RegisterImport(std::string("ws2_32.dll!") + name, std::move(h));
    };

    // ---- lifecycle and errors ---------------------------------------------------------------------------------------
    // int WSAStartup(WORD wVersionRequested, LPWSADATA): WSADATA (x64, 408 bytes) { WORD wVersion, wHighVersion;
    // USHORT iMaxSockets, iMaxUdpDg; char* lpVendorInfo; char szDescription[257]; char szSystemStatus[129]; }.
    // Like Windows 10: iMaxSockets / iMaxUdpDg are 0 for versions >= 2.0, the highest version is 2.2.
    reg("WSAStartup", 115, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint16_t req = static_cast<uint16_t>(e.Arg(0));
        const uint64_t data = e.Arg(1);
        if (!data) { Ret(cpu, ws2::kWsaeFault); return true; }
        const uint8_t major = req & 0xFF, minor = req >> 8;
        std::vector<uint8_t> d(ws2::kSizeofWsaData, 0);
        uint16_t ver = req, high = 0x0202;
        if (major > 2 || (major == 2 && minor > 2)) ver = 0x0202;
        std::memcpy(d.data(), &ver, 2);
        std::memcpy(d.data() + 2, &high, 2);
        std::memcpy(d.data() + 16, "WinSock 2.0", 12);
        std::memcpy(d.data() + 16 + 257, "Running", 8);
        if (!e.WriteMem(data, d.data(), d.size())) { Ret(cpu, ws2::kWsaeFault); return true; }
        if (major == 0) { Ret(cpu, ws2::kWsaeVerNotSupported); return true; }
        { std::lock_guard<std::mutex> lk(st->mu); ++st->startups; }
        Ret(cpu, 0);
        return true;
    });
    // int WSACleanup(): balanced with WSAStartup; the last one closes every open socket.
    reg("WSACleanup", 116, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->startups == 0) return Fail(cpu, e, ws2::kWsaeNotInitialised);
        if (--st->startups == 0) {
            st->CloseAll();
            AbortPending(*st, e, 0);
            st->watch.reset(); // with its thread: it never waits for the lock held here once told to quit
        }
        return Ok(cpu, e);
    });
    reg("WSAGetLastError", 111, [](X64CpuState& cpu, X64HybridExecutor& e) {
        uint32_t v = 0;
        e.ReadU32(e.Teb() + kTebLastError, v);
        RetInt(cpu, static_cast<int32_t>(v));
        return true;
    });
    reg("WSASetLastError", 112, [](X64CpuState&, X64HybridExecutor& e) {
        SetErr(e, static_cast<uint32_t>(e.Arg(0)));
        return true;
    });

    // ---- byte order and address text --------------------------------------------------------------------------------
    reg("htonl", 8, [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, __builtin_bswap32(static_cast<uint32_t>(e.Arg(0)))); return true; });
    reg("htons", 9, [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, __builtin_bswap16(static_cast<uint16_t>(e.Arg(0)))); return true; });
    reg("ntohl", 14, [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, __builtin_bswap32(static_cast<uint32_t>(e.Arg(0)))); return true; });
    reg("ntohs", 15, [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, __builtin_bswap16(static_cast<uint16_t>(e.Arg(0)))); return true; });
    // inet_addr is registered by name in x64_shims_iphlpapi.cpp (with its late loader export); only the ordinal is added.
    ex.RegisterImport("ws2_32.dll!#11", [](X64CpuState& cpu, X64HybridExecutor& e) {
        in_addr a{};
        const std::string str = e.ReadCString(e.Arg(0), 64);
        Ret(cpu, inet_aton(str.c_str(), &a) ? a.s_addr : 0xFFFFFFFFu);
        return true;
    });
    // char* inet_ntoa(struct in_addr): the text lives in a per-thread 16-byte guest buffer.
    reg("inet_ntoa", 12, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t tid = e.CurrentThreadId();
        uint64_t buf;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->inet_ntoa_buf.find(tid);
            if (it == st->inet_ntoa_buf.end() || !it->second) it = st->inet_ntoa_buf.insert_or_assign(tid, e.HeapAlloc(16, true)).first;
            buf = it->second;
        }
        const uint32_t a = static_cast<uint32_t>(e.Arg(0));
        char text[16];
        const uint8_t* b = reinterpret_cast<const uint8_t*>(&a);
        std::snprintf(text, sizeof(text), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        if (buf) e.WriteMem(buf, text, std::strlen(text) + 1);
        Ret(cpu, buf);
        return true;
    });
    // INT inet_pton(INT Family, PCSTR, PVOID): 1 ok, 0 bad text, -1 bad family.
    reg("inet_pton", 0, [](X64CpuState& cpu, X64HybridExecutor& e) {
        const int fam = I32(e.Arg(0));
        const std::string text = e.ReadCString(e.Arg(1), 128);
        uint8_t out[16] = {};
        if (fam != ws2::kWinAfInet && fam != ws2::kWinAfInet6) { SetErr(e, ws2::kWsaeAfNoSupport); RetInt(cpu, -1); return true; }
        const int rc = ::inet_pton(HostFamily(fam), text.c_str(), out);
        if (rc == 1 && !e.WriteMem(e.Arg(2), out, fam == ws2::kWinAfInet ? 4 : 16)) { SetErr(e, ws2::kWsaeFault); RetInt(cpu, -1); return true; }
        RetInt(cpu, rc);
        return true;
    });
    // PCSTR inet_ntop(INT Family, const VOID*, PSTR, size_t)
    reg("inet_ntop", 0, [](X64CpuState& cpu, X64HybridExecutor& e) {
        const int fam = I32(e.Arg(0));
        const uint64_t src = e.Arg(1), dst = e.Arg(2), cap = e.Arg(3);
        if (fam != ws2::kWinAfInet && fam != ws2::kWinAfInet6) { SetErr(e, ws2::kWsaeAfNoSupport); Ret(cpu, 0); return true; }
        uint8_t in[16] = {};
        if (!src || !dst || !e.ReadMem(src, in, fam == ws2::kWinAfInet ? 4 : 16)) { SetErr(e, ws2::kWsaeFault); Ret(cpu, 0); return true; }
        char text[64];
        if (!::inet_ntop(HostFamily(fam), in, text, sizeof(text)) || std::strlen(text) + 1 > cap) { SetErr(e, ws2::kWsaeFault); Ret(cpu, 0); return true; }
        e.WriteMem(dst, text, std::strlen(text) + 1);
        Ret(cpu, dst);
        return true;
    });

    // ---- sockets ----------------------------------------------------------------------------------------------------
    auto make_socket = [st](X64CpuState& cpu, X64HybridExecutor& e, int af, int type, int proto) {
        if (!st->Initialised()) { SetErr(e, ws2::kWsaeNotInitialised); Ret(cpu, ws2::kInvalidSocket); return true; }
        const int hf = HostFamily(af);
        if (hf < 0 || (hf == AF_UNSPEC && proto == 0)) { SetErr(e, ws2::kWsaeAfNoSupport); Ret(cpu, ws2::kInvalidSocket); return true; }
        const int fd = ::socket(hf == AF_UNSPEC ? AF_INET : hf, type, proto);
        if (fd < 0) { SetErr(e, ws2::ErrnoToWsa(errno)); Ret(cpu, ws2::kInvalidSocket); return true; }
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)); // a closed peer is an error, not a SIGPIPE
        Ret(cpu, st->Add(fd, hf, type, proto));
        return true;
    };
    reg("socket", 23, [make_socket](X64CpuState& cpu, X64HybridExecutor& e) {
        return make_socket(cpu, e, I32(e.Arg(0)), I32(e.Arg(1)), I32(e.Arg(2)));
    });
    // SOCKET WSASocketW/A(af, type, protocol, LPWSAPROTOCOL_INFO, GROUP, DWORD flags): the info and flags are ignored.
    for (const char* n : {"WSASocketW", "WSASocketA"})
        reg(n, 0, [make_socket](X64CpuState& cpu, X64HybridExecutor& e) {
            return make_socket(cpu, e, I32(e.Arg(0)), I32(e.Arg(1)), I32(e.Arg(2)));
        });
    reg("closesocket", 3, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd = -1;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->socks.find(e.Arg(0));
            if (it == st->socks.end()) return Fail(cpu, e, ws2::kWsaeNotSock);
            fd = it->second.fd;
            st->socks.erase(it);
        }
        AbortPending(*st, e, e.Arg(0));
        if (::close(fd) != 0) return FailErrno(cpu, e);
        return Ok(cpu, e);
    });
    reg("shutdown", 22, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        const int how = I32(e.Arg(1));
        if (how < 0 || how > 2) return Fail(cpu, e, ws2::kWsaeInval);
        return ::shutdown(fd, how) == 0 ? Ok(cpu, e) : FailErrno(cpu, e);
    });
    reg("bind", 2, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        std::vector<uint8_t> ha;
        if (!ReadSockaddr(e, e.Arg(1), I32(e.Arg(2)), ha)) return Fail(cpu, e, ws2::kWsaeAfNoSupport);
        return ::bind(fd, reinterpret_cast<sockaddr*>(ha.data()), static_cast<socklen_t>(ha.size())) == 0 ? Ok(cpu, e) : FailErrno(cpu, e);
    });
    reg("connect", 4, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        std::vector<uint8_t> ha;
        if (!ReadSockaddr(e, e.Arg(1), I32(e.Arg(2)), ha)) return Fail(cpu, e, ws2::kWsaeAfNoSupport);
        if (::connect(fd, reinterpret_cast<sockaddr*>(ha.data()), static_cast<socklen_t>(ha.size())) == 0) return Ok(cpu, e);
        if (errno == EINPROGRESS) return Fail(cpu, e, ws2::kWsaeWouldBlock); // non-blocking connect in progress
        return FailErrno(cpu, e);
    });
    reg("listen", 13, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        int backlog = I32(e.Arg(1));
        if (backlog > SOMAXCONN || backlog < 0) backlog = SOMAXCONN; // SOMAXCONN is 0x7fffffff on Windows
        return ::listen(fd, backlog) == 0 ? Ok(cpu, e) : FailErrno(cpu, e);
    });
    reg("accept", 1, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) { SetErr(e, ws2::kWsaeNotSock); Ret(cpu, ws2::kInvalidSocket); return true; }
        sockaddr_storage ss{};
        socklen_t sl = sizeof(ss);
        const int nfd = ::accept(fd, reinterpret_cast<sockaddr*>(&ss), &sl);
        if (nfd < 0) { SetErr(e, ws2::ErrnoToWsa(errno)); Ret(cpu, ws2::kInvalidSocket); return true; }
        const int one = 1;
        ::setsockopt(nfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        WriteSockaddr(e, e.Arg(1), e.Arg(2), ss);
        Sock parent;
        { std::lock_guard<std::mutex> lk(st->mu); for (auto& [h, s] : st->socks) if (s.fd == fd) parent = s; }
        Ret(cpu, st->Add(nfd, parent.family, parent.type, parent.proto));
        return true;
    });
    auto name_of = [st](bool peer) {
        return [st, peer](X64CpuState& cpu, X64HybridExecutor& e) {
            int fd;
            if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
            if (!e.Arg(1) || !e.Arg(2)) return Fail(cpu, e, ws2::kWsaeFault);
            sockaddr_storage ss{};
            socklen_t sl = sizeof(ss);
            const int rc = peer ? ::getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &sl) : ::getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &sl);
            if (rc != 0) return FailErrno(cpu, e);
            WriteSockaddr(e, e.Arg(1), e.Arg(2), ss);
            return Ok(cpu, e);
        };
    };
    reg("getsockname", 6, name_of(false));
    reg("getpeername", 5, name_of(true));

    // int send(SOCKET, const char*, int len, int flags)
    reg("send", 19, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const int len = I32(e.Arg(2));
        if (len < 0 || static_cast<size_t>(len) > kMaxIo) return Fail(cpu, e, ws2::kWsaeInval);
        std::vector<uint8_t> d(static_cast<size_t>(len));
        if (len && !e.ReadMem(e.Arg(1), d.data(), d.size())) return Fail(cpu, e, ws2::kWsaeFault);
        int64_t sent = 0;
        if (!DoSend({*st, cpu, e}, e.Arg(0), d, I32(e.Arg(3)), 0, 0, sent)) { RetInt(cpu, kSocketError); return true; }
        return Ok(cpu, e, static_cast<int32_t>(sent));
    });
    // int sendto(SOCKET, const char*, int len, int flags, const sockaddr* to, int tolen)
    reg("sendto", 20, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const int len = I32(e.Arg(2));
        if (len < 0 || static_cast<size_t>(len) > kMaxIo) return Fail(cpu, e, ws2::kWsaeInval);
        std::vector<uint8_t> d(static_cast<size_t>(len));
        if (len && !e.ReadMem(e.Arg(1), d.data(), d.size())) return Fail(cpu, e, ws2::kWsaeFault);
        int64_t sent = 0;
        if (!DoSend({*st, cpu, e}, e.Arg(0), d, I32(e.Arg(3)), e.Arg(4), I32(e.Arg(5)), sent)) { RetInt(cpu, kSocketError); return true; }
        return Ok(cpu, e, static_cast<int32_t>(sent));
    });
    reg("recv", 16, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const int len = I32(e.Arg(2));
        if (len < 0) return Fail(cpu, e, ws2::kWsaeInval);
        std::vector<uint8_t> d;
        if (!DoRecv({*st, cpu, e}, e.Arg(0), static_cast<size_t>(len), I32(e.Arg(3)), d, 0, 0, false)) { RetInt(cpu, kSocketError); return true; }
        if (!d.empty() && !e.WriteMem(e.Arg(1), d.data(), d.size())) return Fail(cpu, e, ws2::kWsaeFault);
        return Ok(cpu, e, static_cast<int32_t>(d.size()));
    });
    // int recvfrom(SOCKET, char*, int len, int flags, sockaddr* from, int* fromlen)
    reg("recvfrom", 17, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const int len = I32(e.Arg(2));
        if (len < 0) return Fail(cpu, e, ws2::kWsaeInval);
        std::vector<uint8_t> d;
        if (!DoRecv({*st, cpu, e}, e.Arg(0), static_cast<size_t>(len), I32(e.Arg(3)), d, e.Arg(4), e.Arg(5), true)) { RetInt(cpu, kSocketError); return true; }
        if (!d.empty() && !e.WriteMem(e.Arg(1), d.data(), d.size())) return Fail(cpu, e, ws2::kWsaeFault);
        return Ok(cpu, e, static_cast<int32_t>(d.size()));
    });
    // Overlapped WSASend / WSASendTo / WSARecv / WSARecvFrom (an OVERLAPPED, no completion routine): as Winsock, hEvent is
    // reset at the call. A send is done at once (a datagram never waits for the peer): 0, with the OVERLAPPED completed
    // and hEvent signalled. A receive with a datagram ready completes the same way; otherwise SOCKET_ERROR +
    // WSA_IO_PENDING, Internal = STATUS_PENDING, and the wait poller completes it when the datagram arrives (the guest
    // waits on hEvent and collects it with WSAGetOverlappedResult). Completion routines (alertable APCs) are not
    // implemented: refused with WSAEOPNOTSUPP and logged.
    auto no_routine = [](X64CpuState& cpu, X64HybridExecutor& e, const char* fn, uint64_t routine) {
        if (!routine) return false;
        std::fprintf(stderr, "[ws2_32] %s with a completion routine is not implemented\n", fn);
        Fail(cpu, e, ws2::kWsaeOpNotSupp);
        return true;
    };
    auto send_common = [st, no_routine](X64CpuState& cpu, X64HybridExecutor& e, const char* fn, uint64_t to, int tolen, uint64_t ov, uint64_t routine) {
        if (no_routine(cpu, e, fn, routine)) return true;
        std::vector<uint8_t> d;
        if (!GatherBufs(e, e.Arg(1), static_cast<uint32_t>(e.Arg(2)), d)) return Fail(cpu, e, ws2::kWsaeFault);
        uint64_t event = 0;
        if (ov) {
            e.ReadU64(ov + 24, event);
            if (event & ~1ull) X64SetEventHandleState(e, event & ~1ull, false);
        }
        int64_t sent = 0;
        bool ok = DoSend({*st, cpu, e}, e.Arg(0), d, I32(e.Arg(4)), to, tolen, sent);
        if (!ok && ov) { // the socket is in non-blocking mode and its buffer is full: Winsock would pend; wait for room
            uint32_t err = 0;
            e.ReadU32(e.Teb() + kTebLastError, err);
            int fd;
            if (err == ws2::kWsaeWouldBlock && st->Fd(e.Arg(0), fd)) {
                pollfd pf{fd, POLLOUT, 0};
                e.RunMaybeSlow([&] { ::poll(&pf, 1, 1000); }, "WSASend");
                ok = DoSend({*st, cpu, e}, e.Arg(0), d, I32(e.Arg(4)), to, tolen, sent);
            }
        }
        if (!ok) { RetInt(cpu, kSocketError); return true; }
        if (e.Arg(3)) e.WriteU32(e.Arg(3), static_cast<uint32_t>(sent));
        if (ov) CompleteOverlapped(*st, e, ov, event, 0, static_cast<uint64_t>(sent), 0);
        return Ok(cpu, e);
    };
    auto recv_common = [st, no_routine](X64CpuState& cpu, X64HybridExecutor& e, const char* fn, bool want_from, uint64_t from, uint64_t fromlen,
                                         uint64_t ov, uint64_t routine) {
        if (no_routine(cpu, e, fn, routine)) return true;
        const uint32_t count = static_cast<uint32_t>(e.Arg(2));
        uint32_t flags = 0;
        if (e.Arg(4)) e.ReadU32(e.Arg(4), flags);
        if (!ov) {
            std::vector<uint8_t> d;
            if (!DoRecv({*st, cpu, e}, e.Arg(0), BufsCapacity(e, e.Arg(1), count), static_cast<int>(flags), d, from, fromlen, want_from)) { RetInt(cpu, kSocketError); return true; }
            ScatterBufs(e, e.Arg(1), count, d.data(), d.size());
            if (e.Arg(3)) e.WriteU32(e.Arg(3), static_cast<uint32_t>(d.size()));
            if (e.Arg(4)) e.WriteU32(e.Arg(4), 0);
            return Ok(cpu, e);
        }
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        if (!e.Arg(1) || count == 0 || count > 1024) return Fail(cpu, e, ws2::kWsaeFault);
        State::PendingRecv p;
        p.socket = e.Arg(0);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t len = 0;
            uint64_t ptr = 0;
            if (!e.ReadU32(e.Arg(1) + i * 16, len) || !e.ReadU64(e.Arg(1) + i * 16 + 8, ptr)) return Fail(cpu, e, ws2::kWsaeFault);
            p.bufs.emplace_back(ptr, len);
        }
        p.from = from;
        p.fromlen = fromlen;
        p.wflags = static_cast<int>(flags);
        p.want_from = want_from;
        p.ov = ov;
        e.ReadU64(ov + 24, p.event);
        if (p.event & ~1ull) X64SetEventHandleState(e, p.event & ~1ull, false);
        uint32_t wsa, out_flags;
        size_t got;
        if (TryRecv(*st, e, p, wsa, got, out_flags)) {
            CompleteOverlapped(*st, e, ov, p.event, wsa, got, out_flags);
            if (wsa) return Fail(cpu, e, wsa);
            if (e.Arg(3)) e.WriteU32(e.Arg(3), static_cast<uint32_t>(got));
            if (e.Arg(4)) e.WriteU32(e.Arg(4), out_flags);
            return Ok(cpu, e);
        }
        e.WriteU64(ov, kStatusPending);
        e.WriteU64(ov + 8, 0);
        st->ov_result.erase(ov);
        AddPending(*st, e, std::move(p), fd);
        return Fail(cpu, e, kWsaIoPending);
    };
    // int WSASend(SOCKET, LPWSABUF, DWORD count, LPDWORD sent, DWORD flags, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE)
    reg("WSASend", 0, [send_common](X64CpuState& cpu, X64HybridExecutor& e) {
        return send_common(cpu, e, "WSASend", 0, 0, e.Arg(5), e.Arg(6));
    });
    // int WSASendTo(SOCKET, LPWSABUF, DWORD count, LPDWORD sent, DWORD flags, const sockaddr* to, int tolen, ov, cr)
    reg("WSASendTo", 0, [send_common](X64CpuState& cpu, X64HybridExecutor& e) {
        return send_common(cpu, e, "WSASendTo", e.Arg(5), I32(e.Arg(6)), e.Arg(7), e.Arg(8));
    });
    // int WSARecv(SOCKET, LPWSABUF, DWORD count, LPDWORD received, LPDWORD flags (in/out), ov, cr)
    reg("WSARecv", 0, [recv_common](X64CpuState& cpu, X64HybridExecutor& e) {
        return recv_common(cpu, e, "WSARecv", false, 0, 0, e.Arg(5), e.Arg(6));
    });
    // int WSARecvFrom(SOCKET, LPWSABUF, DWORD count, LPDWORD received, LPDWORD flags, sockaddr* from, LPINT fromlen, ov, cr)
    reg("WSARecvFrom", 0, [recv_common](X64CpuState& cpu, X64HybridExecutor& e) {
        return recv_common(cpu, e, "WSARecvFrom", true, e.Arg(5), e.Arg(6), e.Arg(7), e.Arg(8));
    });
    // BOOL WSAGetOverlappedResult(SOCKET, LPWSAOVERLAPPED, LPDWORD transferred, BOOL fWait, LPDWORD flags)
    reg("WSAGetOverlappedResult", 0, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t ov = e.Arg(1);
        int fd;
        if (!st->Fd(e.Arg(0), fd)) { SetErr(e, ws2::kWsaeNotSock); RetInt(cpu, 0); return true; }
        uint64_t internal = 0;
        if (!ov || !e.ReadU64(ov, internal)) { SetErr(e, ws2::kWsaeFault); RetInt(cpu, 0); return true; }
        if (internal == kStatusPending) {
            if (static_cast<uint32_t>(e.Arg(3)) == 0) { SetErr(e, kWsaIoIncomplete); RetInt(cpu, 0); return true; }
            // The network completes it, not another guest thread: wait in 10 ms slices (other threads run meanwhile) with
            // a real poll on the socket between them, so the only thread waiting is not taken for a deadlock.
            State* sp = st.get();
            for (;;) {
                const auto r = e.BlockCurrentThread([sp, &e, ov] {
                    PollPending(*sp, e);
                    uint64_t v = kStatusPending;
                    e.ReadU64(ov, v);
                    return v != kStatusPending;
                }, false, 10000, "WSAGetOverlappedResult");
                if (r == X64HybridExecutor::WaitResult::Ready) break;
                if (r == X64HybridExecutor::WaitResult::Deadlock) return false;
                pollfd pf{fd, POLLIN, 0};
                e.RunMaybeSlow([&] { ::poll(&pf, 1, 10); }, "WSAGetOverlappedResult");
            }
            e.ReadU64(ov, internal);
        }
        uint64_t bytes = 0;
        e.ReadU64(ov + 8, bytes);
        uint32_t wsa = 0, flags = 0;
        if (auto it = st->ov_result.find(ov); it != st->ov_result.end()) { wsa = it->second.first; flags = it->second.second; }
        else if (internal != 0) wsa = ws2::kWsaeInval; // an OVERLAPPED no Winsock call completed
        if (e.Arg(2)) e.WriteU32(e.Arg(2), static_cast<uint32_t>(bytes));
        if (e.Arg(4)) e.WriteU32(e.Arg(4), flags);
        if (wsa) { SetErr(e, wsa); RetInt(cpu, 0); return true; }
        RetInt(cpu, 1);
        return true;
    });
    ex.AddHostWakeSource([weak = std::weak_ptr<State>(st)](uint32_t tid) {
        const auto sp = weak.lock();
        return sp && sp->host_waits.count(tid) != 0;
    });
    // Weak: the hook registry outlives the executor, the sockets must not.
    X64AddWaitPoller(ex, [weak = std::weak_ptr<State>(st)](X64HybridExecutor& e) {
        const auto sp = weak.lock();
        if (sp) PollPending(*sp, e);
    });

    // ---- options ----------------------------------------------------------------------------------------------------
    // int setsockopt(SOCKET, int level, int optname, const char* optval, int optlen)
    reg("setsockopt", 21, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        const int level = I32(e.Arg(1)), name = I32(e.Arg(2)), len = I32(e.Arg(4));
        if (len < 0 || len > 4096 || (len && !e.Arg(3))) return Fail(cpu, e, ws2::kWsaeFault);
        std::vector<uint8_t> v(static_cast<size_t>(len));
        if (len && !e.ReadMem(e.Arg(3), v.data(), v.size())) return Fail(cpu, e, ws2::kWsaeFault);
        auto as_int = [&]() { int x = 0; std::memcpy(&x, v.data(), std::min<size_t>(v.size(), 4)); return x; };
        int rc;
        if (level == 0xFFFF && name == 0x80) { // SO_LINGER: { u_short onoff, linger } -> { int, int }
            if (len < 4) return Fail(cpu, e, ws2::kWsaeInval);
            uint16_t on, secs;
            std::memcpy(&on, v.data(), 2);
            std::memcpy(&secs, v.data() + 2, 2);
            linger l{on, secs};
            rc = ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
        } else if (level == 0xFFFF && name == static_cast<int>(0xFFFFFF7Fu)) { // SO_DONTLINGER
            linger l{as_int() ? 0 : 1, 0};
            rc = ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
        } else if (level == 0xFFFF && name == static_cast<int>(0xFFFFFFFBu)) { // SO_EXCLUSIVEADDRUSE: no equivalent, address use is already exclusive by default
            return Ok(cpu, e);
        } else if (level == 0xFFFF && (name == 0x1005 || name == 0x1006)) { // SO_SNDTIMEO / SO_RCVTIMEO: DWORD ms -> timeval
            if (len < 4) return Fail(cpu, e, ws2::kWsaeInval);
            const uint32_t ms = static_cast<uint32_t>(as_int());
            timeval tv{static_cast<time_t>(ms / 1000), static_cast<suseconds_t>((ms % 1000) * 1000)};
            rc = ::setsockopt(fd, SOL_SOCKET, name == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, sizeof(tv));
        } else if (level == IPPROTO_IP && (name == 10 || name == 11)) { // IP_MULTICAST_TTL / _LOOP: DWORD on Windows, u_char on macOS
            const uint8_t b = static_cast<uint8_t>(as_int());
            rc = ::setsockopt(fd, IPPROTO_IP, name == 10 ? IP_MULTICAST_TTL : IP_MULTICAST_LOOP, &b, 1);
        } else if (level == IPPROTO_IP && (name == 9 || name == 12 || name == 13)) { // IP_MULTICAST_IF / ADD / DROP_MEMBERSHIP
            const int hn = name == 9 ? IP_MULTICAST_IF : name == 12 ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP;
            rc = ::setsockopt(fd, IPPROTO_IP, hn, v.data(), static_cast<socklen_t>(v.size()));
        } else if (PlainIntOpt(level, name)) {
            const int x = as_int();
            rc = ::setsockopt(fd, level, name, &x, sizeof(x));
        } else {
            return Fail(cpu, e, ws2::kWsaeNoProtoOpt);
        }
        return rc == 0 ? Ok(cpu, e) : FailErrno(cpu, e);
    });
    // int getsockopt(SOCKET, int level, int optname, char* optval, int* optlen)
    reg("getsockopt", 7, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        const int level = I32(e.Arg(1)), name = I32(e.Arg(2));
        const uint64_t val = e.Arg(3), lenp = e.Arg(4);
        uint32_t cap = 0;
        if (!val || !lenp || !e.ReadU32(lenp, cap)) return Fail(cpu, e, ws2::kWsaeFault);
        std::vector<uint8_t> out;
        if (level == 0xFFFF && name == 0x1007) { // SO_ERROR: translated to WSAE*
            int x = 0;
            socklen_t sl = sizeof(x);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &x, &sl) != 0) return FailErrno(cpu, e);
            const uint32_t w = ws2::ErrnoToWsa(x);
            out.assign(4, 0);
            const uint32_t v = x ? w : 0;
            std::memcpy(out.data(), &v, 4);
        } else if (level == 0xFFFF && (name == 0x1005 || name == 0x1006)) {
            timeval tv{};
            socklen_t sl = sizeof(tv);
            if (::getsockopt(fd, SOL_SOCKET, name == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, &sl) != 0) return FailErrno(cpu, e);
            const uint32_t ms = static_cast<uint32_t>(tv.tv_sec * 1000 + tv.tv_usec / 1000);
            out.assign(4, 0);
            std::memcpy(out.data(), &ms, 4);
        } else if (level == 0xFFFF && name == 0x80) {
            linger l{};
            socklen_t sl = sizeof(l);
            if (::getsockopt(fd, SOL_SOCKET, SO_LINGER, &l, &sl) != 0) return FailErrno(cpu, e);
            const uint16_t w[2] = {static_cast<uint16_t>(l.l_onoff), static_cast<uint16_t>(l.l_linger)};
            out.assign(4, 0);
            std::memcpy(out.data(), w, 4);
        } else if (PlainIntOpt(level, name)) {
            int x = 0;
            socklen_t sl = sizeof(x);
            if (::getsockopt(fd, level, name, &x, &sl) != 0) return FailErrno(cpu, e);
            out.assign(4, 0);
            std::memcpy(out.data(), &x, 4);
        } else {
            return Fail(cpu, e, ws2::kWsaeNoProtoOpt);
        }
        if (cap < out.size()) { e.WriteU32(lenp, static_cast<uint32_t>(out.size())); return Fail(cpu, e, ws2::kWsaeFault); }
        e.WriteMem(val, out.data(), out.size());
        e.WriteU32(lenp, static_cast<uint32_t>(out.size()));
        return Ok(cpu, e);
    });

    // ---- ioctl ------------------------------------------------------------------------------------------------------
    constexpr uint32_t kFionbio = 0x8004667E, kFionread = 0x4004667F, kSiocatmark = 0x40047307;
    constexpr uint32_t kSioUdpConnReset = 0x9800000C, kSioKeepaliveVals = 0x98000004, kSioAddressListQuery = 0x48000016;
    // Shared by ioctlsocket (in/out through one u_long*) and WSAIoctl.
    auto simple_ioctl = [st](X64CpuState& cpu, X64HybridExecutor& e, int fd, uint32_t cmd, uint64_t in, uint32_t inlen, uint64_t out, uint32_t outlen, uint32_t& written) -> bool {
        written = 0;
        if (cmd == kFionbio) {
            uint32_t v = 0;
            if (!in || inlen < 4 || !e.ReadU32(in, v)) return Fail(cpu, e, ws2::kWsaeFault);
            return SetNonBlocking(fd, v != 0) ? Ok(cpu, e) : FailErrno(cpu, e);
        }
        if (cmd == kFionread || cmd == kSiocatmark) {
            int x = 0;
            if (::ioctl(fd, cmd == kFionread ? FIONREAD : SIOCATMARK, &x) != 0) return FailErrno(cpu, e);
            if (!out || outlen < 4) return Fail(cpu, e, ws2::kWsaeFault);
            e.WriteU32(out, static_cast<uint32_t>(x));
            written = 4;
            return Ok(cpu, e);
        }
        if (cmd == kSioUdpConnReset || cmd == kSioKeepaliveVals) return Ok(cpu, e); // no ICMP-reset behaviour to disable / keepalive tuning
        if (cmd == kSioAddressListQuery) {
            std::vector<std::vector<uint8_t>> addrs;
            InterfaceAddresses(addrs);
            // SOCKET_ADDRESS_LIST { INT count; SOCKET_ADDRESS[count] { LPSOCKADDR; INT len } }, sockaddrs after the table
            const uint32_t table = 8 + static_cast<uint32_t>(addrs.size()) * 16;
            uint32_t need = table;
            for (auto& a : addrs) need += static_cast<uint32_t>((a.size() + 7) & ~size_t{7});
            written = need;
            if (!out || outlen < need) return Fail(cpu, e, ws2::kWsaeFault);
            std::vector<uint8_t> blob(need, 0);
            const uint32_t n = static_cast<uint32_t>(addrs.size());
            std::memcpy(blob.data(), &n, 4);
            uint32_t at = table;
            for (uint32_t i = 0; i < n; ++i) {
                const uint64_t p = out + at;
                const uint32_t l = static_cast<uint32_t>(addrs[i].size());
                std::memcpy(blob.data() + 8 + i * 16, &p, 8);
                std::memcpy(blob.data() + 8 + i * 16 + 8, &l, 4);
                std::memcpy(blob.data() + at, addrs[i].data(), addrs[i].size());
                at += static_cast<uint32_t>((addrs[i].size() + 7) & ~size_t{7});
            }
            e.WriteMem(out, blob.data(), blob.size());
            return Ok(cpu, e);
        }
        return Fail(cpu, e, ws2::kWsaeOpNotSupp);
    };
    // int ioctlsocket(SOCKET, long cmd, u_long* argp)
    reg("ioctlsocket", 10, [st, simple_ioctl](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        const uint32_t cmd = static_cast<uint32_t>(e.Arg(1));
        const uint64_t arg = e.Arg(2);
        uint32_t w = 0;
        if (cmd != kFionbio && cmd != kFionread && cmd != kSiocatmark) return Fail(cpu, e, ws2::kWsaeInval);
        return simple_ioctl(cpu, e, fd, cmd, arg, 4, arg, 4, w);
    });
    // int WSAIoctl(SOCKET, DWORD code, LPVOID in, DWORD inlen, LPVOID out, DWORD outlen, LPDWORD bytes, ov, cr)
    reg("WSAIoctl", 0, [st, simple_ioctl](X64CpuState& cpu, X64HybridExecutor& e) {
        int fd;
        if (!st->Fd(e.Arg(0), fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
        uint32_t written = 0;
        simple_ioctl(cpu, e, fd, static_cast<uint32_t>(e.Arg(1)), e.Arg(2), static_cast<uint32_t>(e.Arg(3)), e.Arg(4), static_cast<uint32_t>(e.Arg(5)), written);
        if (e.Arg(6)) e.WriteU32(e.Arg(6), written);
        return true; // cpu.RAX already holds 0 / SOCKET_ERROR from simple_ioctl
    });

    // ---- readiness --------------------------------------------------------------------------------------------------
    // Windows fd_set (x64): { u_int fd_count; SOCKET fd_array[64]; } = 8 + 64 * 8 bytes.
    reg("select", 18, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        // Waited with poll: a host descriptor above FD_SETSIZE is valid, and the guest's sets only hold SOCKET handles. One
        // pollfd per socket: macOS loses the POLLIN of an fd listed again with POLLPRI, and curl puts its socket in
        // readfds and exceptfds.
        struct Entry { int set; uint64_t handle; size_t at; };
        static constexpr short kEvents[3] = {POLLIN, POLLOUT, POLLPRI};
        std::vector<Entry> entries;
        std::vector<pollfd> p;
        uint64_t va[3] = {};
        for (int i = 0; i < 3; ++i) {
            va[i] = e.Arg(1 + i);
            if (!va[i]) continue;
            uint32_t cnt = 0;
            if (!e.ReadU32(va[i], cnt) || cnt > 64) return Fail(cpu, e, ws2::kWsaeFault);
            for (uint32_t k = 0; k < cnt; ++k) {
                uint64_t h = 0;
                e.ReadU64(va[i] + 8 + k * 8, h);
                int fd;
                if (!st->Fd(h, fd)) return Fail(cpu, e, ws2::kWsaeNotSock);
                size_t at = 0;
                while (at < p.size() && p[at].fd != fd) ++at;
                if (at == p.size()) p.push_back(pollfd{fd, 0, 0});
                p[at].events = static_cast<short>(p[at].events | kEvents[i]);
                entries.push_back({i, h, at});
            }
        }
        const uint64_t tvp = e.Arg(4);
        uint64_t micros = 0;
        if (tvp) {
            uint32_t sec = 0, usec = 0;
            e.ReadU32(tvp, sec);
            e.ReadU32(tvp + 4, usec);
            if (static_cast<int32_t>(sec) < 0 || static_cast<int32_t>(usec) < 0) return Fail(cpu, e, ws2::kWsaeInval);
            micros = uint64_t{sec} * 1000000 + usec;
        }
        if (!va[0] && !va[1] && !va[2] && !tvp) return Fail(cpu, e, ws2::kWsaeInval); // nothing to wait for and no timeout
        // Which entry is ready: a hang-up or an error is readable and writable (a failed connect too: the guest reads
        // SO_ERROR). A socket closed by another thread meanwhile ends the wait.
        auto hit = [&](size_t i) {
            const short r = p[entries[i].at].revents;
            switch (entries[i].set) {
                case 0: return (r & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0;
                case 1: return (r & (POLLOUT | POLLHUP | POLLERR | POLLNVAL)) != 0;
                default: return (r & (POLLPRI | POLLNVAL)) != 0;
            }
        };
        const bool ready_now = WaitForHost(*st, e, [&] {
            for (const Entry& x : entries) {
                int fd;
                if (!st->Fd(x.handle, fd) || fd != p[x.at].fd) { p[x.at] = pollfd{-1, 0, POLLNVAL}; return true; }
            }
            if (p.empty() || ::poll(p.data(), static_cast<nfds_t>(p.size()), 0) <= 0) return false;
            for (size_t i = 0; i < entries.size(); ++i) if (hit(i)) return true;
            return false;
        }, !tvp, micros, "select");
        for (const auto& pf : p) if (ready_now && pf.fd < 0) return Fail(cpu, e, ws2::kWsaeNotSock);
        int rc = 0;
        for (int i = 0; i < 3; ++i) {
            if (!va[i]) continue;
            uint32_t n = 0;
            for (size_t k = 0; k < entries.size(); ++k)
                if (ready_now && entries[k].set == i && hit(k)) e.WriteU64(va[i] + 8 + 8 * static_cast<uint64_t>(n++), entries[k].handle);
            e.WriteU32(va[i], n);
            rc += static_cast<int>(n);
        }
        return Ok(cpu, e, rc);
    });
    // int __WSAFDIsSet(SOCKET, fd_set*)
    reg("__WSAFDIsSet", 151, [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t s = e.Arg(0), set = e.Arg(1);
        uint32_t cnt = 0;
        if (!set || !e.ReadU32(set, cnt)) { RetInt(cpu, 0); return true; }
        for (uint32_t k = 0; k < cnt && k < 64; ++k) {
            uint64_t h = 0;
            e.ReadU64(set + 8 + k * 8, h);
            if (h == s) { RetInt(cpu, 1); return true; }
        }
        RetInt(cpu, 0);
        return true;
    });
    // int WSAPoll(LPWSAPOLLFD, ULONG nfds, INT timeout): WSAPOLLFD { SOCKET fd; SHORT events, revents; } (16 bytes)
    reg("WSAPoll", 0, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t arr = e.Arg(0);
        const uint32_t n = static_cast<uint32_t>(e.Arg(1));
        if (!arr || n == 0 || n > 1024) return Fail(cpu, e, ws2::kWsaeInval);
        std::vector<pollfd> p(n);
        for (uint32_t i = 0; i < n; ++i) {
            uint64_t h = 0;
            uint16_t ev = 0;
            e.ReadU64(arr + i * 16, h);
            e.ReadMem(arr + i * 16 + 8, &ev, 2);
            int fd = -1;
            if (!st->Fd(h, fd)) fd = -1;
            short he = 0;
            if (ev & 0x300) he |= POLLIN;   // POLLRDNORM | POLLRDBAND
            if (ev & 0x30) he |= POLLOUT;   // POLLWRNORM | POLLWRBAND
            if (ev & 0x400) he |= POLLPRI;
            p[i] = pollfd{fd, he, 0};
        }
        const int32_t ms = I32(e.Arg(2));
        const bool invalid = std::any_of(p.begin(), p.end(), [](const pollfd& f) { return f.fd < 0; });
        WaitForHost(*st, e, [&] { return invalid || ::poll(p.data(), n, 0) > 0; }, ms < 0, ms < 0 ? 0 : uint64_t(ms) * 1000, "WSAPoll");
        if (invalid) ::poll(p.data(), n, 0);
        for (uint32_t i = 0; i < n; ++i) {
            uint16_t rv = 0;
            if (p[i].fd < 0) rv = 4; // POLLNVAL
            else {
                if (p[i].revents & POLLIN) rv |= 0x100;
                if (p[i].revents & POLLOUT) rv |= 0x10;
                if (p[i].revents & POLLPRI) rv |= 0x400;
                if (p[i].revents & POLLERR) rv |= 1;
                if (p[i].revents & POLLHUP) rv |= 2;
                if (p[i].revents & POLLNVAL) rv |= 4;
            }
            e.WriteMem(arr + i * 16 + 10, &rv, 2);
        }
        int ready = 0;
        for (uint32_t i = 0; i < n; ++i) if (p[i].fd < 0 || p[i].revents) ++ready;
        return Ok(cpu, e, ready);
    });

    // ---- names ------------------------------------------------------------------------------------------------------
    // int gethostname(char*, int namelen): the macOS host name without its domain, like the DNS host name on Windows.
    reg("gethostname", 57, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!st->Initialised()) return Fail(cpu, e, ws2::kWsaeNotInitialised);
        char buf[256] = {};
        if (::gethostname(buf, sizeof(buf) - 1) != 0 || buf[0] == '\0') std::strcpy(buf, "Mac");
        std::string name(buf);
        if (const size_t dot = name.find('.'); dot != std::string::npos) name.resize(dot);
        const int cap = I32(e.Arg(1));
        if (!e.Arg(0) || cap < 0 || static_cast<size_t>(cap) < name.size() + 1) return Fail(cpu, e, ws2::kWsaeFault);
        e.WriteMem(e.Arg(0), name.c_str(), name.size() + 1);
        return Ok(cpu, e);
    });

    auto resolve = [st](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        if (!st->Initialised()) { SetErr(e, ws2::kWsaeNotInitialised); RetInt(cpu, ws2::kWsaeNotInitialised); return true; }
        std::string node, service;
        if (e.Arg(0)) node = wide ? ReadWString(e, e.Arg(0), 256) : e.ReadCString(e.Arg(0), 256);
        if (e.Arg(1)) service = wide ? ReadWString(e, e.Arg(1), 64) : e.ReadCString(e.Arg(1), 64);
        addrinfo hints{};
        if (e.Arg(2)) {
            int32_t h[4] = {};
            e.ReadMem(e.Arg(2), h, sizeof(h));
            hints.ai_flags = HostAiFlags(h[0]);
            hints.ai_family = HostFamily(h[1]) < 0 ? AF_UNSPEC : HostFamily(h[1]);
            hints.ai_socktype = h[2];
            hints.ai_protocol = h[3];
        }
        addrinfo* res = nullptr;
        const int rc = Lookup(*st, e, node, service, hints, &res);
        if (rc != 0) {
            const uint32_t w = EaiToWsa(rc);
            SetErr(e, w);
            RetInt(cpu, static_cast<int32_t>(w));
            return true;
        }
        const uint64_t list = BuildAddrInfo(e, res, wide);
        ::freeaddrinfo(res);
        if (!list) { SetErr(e, ws2::kWsaeNoData); RetInt(cpu, ws2::kWsaeNoData); return true; }
        e.WriteU64(e.Arg(3), list);
        RetInt(cpu, 0);
        return true;
    };
    reg("getaddrinfo", 0, [resolve](X64CpuState& cpu, X64HybridExecutor& e) { return resolve(cpu, e, false); });
    reg("GetAddrInfoW", 0, [resolve](X64CpuState& cpu, X64HybridExecutor& e) { return resolve(cpu, e, true); });
    // INT GetAddrInfoExW(PCWSTR name, PCWSTR service, DWORD nameSpace, LPGUID nspId, const ADDRINFOEXW* hints, PADDRINFOEXW* result,
    //                    timeval* timeout, LPOVERLAPPED, LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE cancelHandle)
    // The lookup is the host's getaddrinfo, done at the call. With an OVERLAPPED it behaves as Windows' asynchronous form:
    // WSA_IO_PENDING, the status in OVERLAPPED.Internal (GetAddrInfoExOverlappedResult) and hEvent signalled; a completion
    // routine is called once with (error, 0, overlapped). Only NS_ALL / NS_DNS without a provider GUID.
    auto resolve_ex = [st](X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t pname = e.Arg(0), pserv = e.Arg(1), nsid = e.Arg(3), phints = e.Arg(4), presult = e.Arg(5), ov = e.Arg(7),
                       routine = e.Arg(8), phandle = e.Arg(9);
        const uint32_t ns = static_cast<uint32_t>(e.Arg(2));
        if (!st->Initialised()) { SetErr(e, ws2::kWsaeNotInitialised); RetInt(cpu, ws2::kWsaeNotInitialised); return true; }
        if ((ns != 0 && ns != 12) || nsid) {
            std::fprintf(stderr, "[ws2_32] GetAddrInfoEx namespace %u / provider GUID is not supported\n", ns);
            SetErr(e, ws2::kWsaeInval);
            RetInt(cpu, ws2::kWsaeInval);
            return true;
        }
        if (!presult || (routine && !ov)) { SetErr(e, ws2::kWsaeInval); RetInt(cpu, ws2::kWsaeInval); return true; }
        std::string node, service;
        if (pname) node = wide ? ReadWString(e, pname, 256) : e.ReadCString(pname, 256);
        if (pserv) service = wide ? ReadWString(e, pserv, 64) : e.ReadCString(pserv, 64);
        addrinfo hints{};
        if (phints) {
            int32_t h[4] = {};
            e.ReadMem(phints, h, sizeof(h));
            hints.ai_flags = HostAiFlags(h[0]);
            hints.ai_family = HostFamily(h[1]) < 0 ? AF_UNSPEC : HostFamily(h[1]);
            hints.ai_socktype = h[2];
            hints.ai_protocol = h[3];
        }
        addrinfo* res = nullptr;
        const int rc = Lookup(*st, e, node, service, hints, &res);
        uint32_t status = 0;
        uint64_t list = 0;
        if (rc != 0) status = EaiToWsa(rc);
        else {
            list = BuildAddrInfoEx(e, res, wide);
            ::freeaddrinfo(res);
            if (!list) status = ws2::kWsaeNoData;
        }
        e.WriteU64(presult, list);
        if (!ov) {
            SetErr(e, status);
            RetInt(cpu, static_cast<int32_t>(status));
            return true;
        }
        // Asynchronous form: completed already, reported as pending and then completed.
        if (phandle) e.WriteU64(phandle, ov);
        e.WriteU64(ov, status);  // Internal
        e.WriteU64(ov + 8, 0);   // InternalHigh
        uint64_t event = 0;
        e.ReadU64(ov + 24, event);
        if (event & ~1ull) X64SetEventHandleState(e, event & ~1ull, true);
        if (routine) e.CallGuest(routine, {status, 0, ov});
        SetErr(e, 997);
        RetInt(cpu, 997); // WSA_IO_PENDING
        return true;
    };
    reg("GetAddrInfoExW", 0, [resolve_ex](X64CpuState& cpu, X64HybridExecutor& e) { return resolve_ex(cpu, e, true); });
    reg("GetAddrInfoExA", 0, [resolve_ex](X64CpuState& cpu, X64HybridExecutor& e) { return resolve_ex(cpu, e, false); });
    reg("FreeAddrInfoExW", 0, [](X64CpuState&, X64HybridExecutor& e) { FreeAddrInfoEx(e, e.Arg(0)); return true; });
    reg("FreeAddrInfoEx", 0, [](X64CpuState&, X64HybridExecutor& e) { FreeAddrInfoEx(e, e.Arg(0)); return true; });
    // INT GetAddrInfoExOverlappedResult(LPOVERLAPPED): the status the lookup left in Internal.
    reg("GetAddrInfoExOverlappedResult", 0, [](X64CpuState& cpu, X64HybridExecutor& e) {
        uint64_t internal = 0;
        if (!e.Arg(0) || !e.ReadU64(e.Arg(0), internal)) { RetInt(cpu, ws2::kWsaeInval); return true; }
        RetInt(cpu, static_cast<int32_t>(internal));
        return true;
    });
    // INT GetAddrInfoExCancel(LPHANDLE): every lookup has completed by the time the caller holds its handle.
    reg("GetAddrInfoExCancel", 0, [](X64CpuState& cpu, X64HybridExecutor&) { RetInt(cpu, 6 /* WSA_INVALID_HANDLE */); return true; });
    reg("freeaddrinfo", 0, [](X64CpuState&, X64HybridExecutor& e) { FreeAddrInfo(e, e.Arg(0)); return true; });
    reg("FreeAddrInfoW", 0, [](X64CpuState&, X64HybridExecutor& e) { FreeAddrInfo(e, e.Arg(0)); return true; });

    // int getnameinfo(const SOCKADDR*, socklen_t, PCHAR host, DWORD hostlen, PCHAR serv, DWORD servlen, INT flags)
    reg("getnameinfo", 0, [st](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!st->Initialised()) { SetErr(e, ws2::kWsaeNotInitialised); RetInt(cpu, ws2::kWsaeNotInitialised); return true; }
        std::vector<uint8_t> ha;
        if (!ReadSockaddr(e, e.Arg(0), I32(e.Arg(1)), ha)) { SetErr(e, ws2::kWsaeAfNoSupport); RetInt(cpu, ws2::kWsaeAfNoSupport); return true; }
        const uint32_t hostlen = static_cast<uint32_t>(e.Arg(3)), servlen = static_cast<uint32_t>(e.Arg(5));
        std::vector<char> host(std::max<uint32_t>(hostlen, 1)), serv(std::max<uint32_t>(servlen, 1));
        const int rc = ::getnameinfo(reinterpret_cast<sockaddr*>(ha.data()), static_cast<socklen_t>(ha.size()),
                                     hostlen ? host.data() : nullptr, hostlen, servlen ? serv.data() : nullptr, servlen, I32(e.Arg(6)) & 0x1F);
        if (rc != 0) {
            const uint32_t w = EaiToWsa(rc);
            SetErr(e, w);
            RetInt(cpu, static_cast<int32_t>(w));
            return true;
        }
        if (hostlen && e.Arg(2)) e.WriteMem(e.Arg(2), host.data(), std::strlen(host.data()) + 1);
        if (servlen && e.Arg(4)) e.WriteMem(e.Arg(4), serv.data(), std::strlen(serv.data()) + 1);
        RetInt(cpu, 0);
        return true;
    });

    // HOSTENT (x64, 32 bytes) { char* h_name; char** h_aliases; short h_addrtype; short h_length; char** h_addr_list; }
    // followed in the same block by: aliases[1] (NULL), addr_list[n+1], addresses, name.
    auto build_hostent = [st](X64CpuState& cpu, X64HybridExecutor& e, const std::string& name, const std::vector<uint32_t>& addrs) {
        const size_t n = addrs.size();
        const uint64_t size = 32 + 8 + 8 * (n + 1) + 4 * n + name.size() + 1;
        uint64_t blk;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            blk = ReplaceBlock(e, st->hostent_block, e.CurrentThreadId(), size);
        }
        if (!blk) { SetErr(e, 8); Ret(cpu, 0); return true; }
        const uint64_t aliases = blk + 32, list = blk + 40, ips = list + 8 * (n + 1), nm = ips + 4 * n;
        e.WriteU64(blk, nm);
        e.WriteU64(blk + 8, aliases);
        const uint16_t t[2] = {ws2::kWinAfInet, 4};
        e.WriteMem(blk + 16, t, 4);
        e.WriteU64(blk + 24, list);
        for (size_t i = 0; i < n; ++i) {
            e.WriteU64(list + 8 * i, ips + 4 * i);
            e.WriteMem(ips + 4 * i, &addrs[i], 4);
        }
        e.WriteMem(nm, name.c_str(), name.size() + 1);
        Ret(cpu, blk);
        return true;
    };
    reg("gethostbyname", 52, [st, build_hostent](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!st->Initialised()) { SetErr(e, ws2::kWsaeNotInitialised); Ret(cpu, 0); return true; }
        std::string name = e.ReadCString(e.Arg(0), 256);
        if (name.empty()) { char b[256] = {}; ::gethostname(b, sizeof(b) - 1); name = b; }
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_CANONNAME;
        addrinfo* res = nullptr;
        const int rc = Lookup(*st, e, name, "", hints, &res);
        if (rc != 0) { SetErr(e, EaiToWsa(rc)); Ret(cpu, 0); return true; }
        std::vector<uint32_t> ips;
        for (addrinfo* a = res; a; a = a->ai_next)
            if (a->ai_family == AF_INET) ips.push_back(reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr.s_addr);
        const std::string canon = res->ai_canonname ? res->ai_canonname : name;
        ::freeaddrinfo(res);
        if (ips.empty()) { SetErr(e, ws2::kWsaeNoData); Ret(cpu, 0); return true; }
        return build_hostent(cpu, e, canon, ips);
    });
    // HOSTENT* gethostbyaddr(const char* addr, int len, int type): IPv4 only
    reg("gethostbyaddr", 51, [st, build_hostent](X64CpuState& cpu, X64HybridExecutor& e) {
        if (!st->Initialised()) { SetErr(e, ws2::kWsaeNotInitialised); Ret(cpu, 0); return true; }
        uint32_t ip = 0;
        if (I32(e.Arg(2)) != ws2::kWinAfInet || I32(e.Arg(1)) != 4 || !e.ReadU32(e.Arg(0), ip)) { SetErr(e, ws2::kWsaeAfNoSupport); Ret(cpu, 0); return true; }
        sockaddr_in sa{};
        sa.sin_len = sizeof(sa);
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = ip;
        char host[NI_MAXHOST] = {};
        const int rc = ::getnameinfo(reinterpret_cast<sockaddr*>(&sa), sizeof(sa), host, sizeof(host), nullptr, 0, NI_NAMEREQD);
        if (rc != 0) { SetErr(e, EaiToWsa(rc)); Ret(cpu, 0); return true; }
        return build_hostent(cpu, e, host, {ip});
    });
    // SERVENT (x64, 32 bytes) { char* s_name; char** s_aliases; short s_port; char* s_proto; } + aliases[1] + strings
    auto build_servent = [st](X64CpuState& cpu, X64HybridExecutor& e, const servent* s) {
        if (!s) { SetErr(e, 10109 /* WSANO_DATA-like: WSATYPE_NOT_FOUND */); Ret(cpu, 0); return true; }
        const std::string nm = s->s_name ? s->s_name : "", pr = s->s_proto ? s->s_proto : "";
        uint64_t blk;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            blk = ReplaceBlock(e, st->servent_block, e.CurrentThreadId(), 32 + 8 + nm.size() + 1 + pr.size() + 1);
        }
        if (!blk) { SetErr(e, 8); Ret(cpu, 0); return true; }
        const uint64_t name_va = blk + 40, proto_va = name_va + nm.size() + 1;
        e.WriteU64(blk, name_va);
        e.WriteU64(blk + 8, blk + 32);
        const uint16_t port = static_cast<uint16_t>(s->s_port);
        e.WriteMem(blk + 16, &port, 2);
        e.WriteU64(blk + 24, proto_va);
        e.WriteMem(name_va, nm.c_str(), nm.size() + 1);
        e.WriteMem(proto_va, pr.c_str(), pr.size() + 1);
        Ret(cpu, blk);
        return true;
    };
    reg("getservbyname", 55, [build_servent](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string n = e.ReadCString(e.Arg(0), 128), p = e.Arg(1) ? e.ReadCString(e.Arg(1), 16) : "";
        return build_servent(cpu, e, ::getservbyname(n.c_str(), p.empty() ? nullptr : p.c_str()));
    });
    reg("getservbyport", 56, [build_servent](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string p = e.Arg(1) ? e.ReadCString(e.Arg(1), 16) : "";
        return build_servent(cpu, e, ::getservbyport(I32(e.Arg(0)), p.empty() ? nullptr : p.c_str()));
    });
}

} // namespace macky
