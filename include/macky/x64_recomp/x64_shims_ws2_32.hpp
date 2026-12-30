#pragma once

// ws2_32.dll (Winsock 2) for PE32+ guests, registered by name and by ordinal ("ws2_32.dll!#115"), over real BSD sockets
// on macOS. Covers every ws2_32 import of AoMRT_s.exe (39) plus the family around them (WSASend / WSARecv / WSAPoll...).
//
//  - SOCKET handles are small multiples of 4 from a per-executor table (never the host fd), INVALID_SOCKET = ~0.
//  - sockaddr is translated both ways (Windows: u16 family, no length byte; macOS: sa_len + u8 family; AF_INET6 is 23
//    on Windows and 30 on macOS), as are the MSG_* flags, the socket options that differ and errno -> WSAE* codes.
//  - WSAGetLastError / WSASetLastError are the TEB LastErrorValue of the calling guest thread (as on Windows).
//  - Every open socket is closed when the executor is destroyed or on the last WSACleanup (no fd leaks).
//  - Not registered here: ws2_32!inet_addr by name (x64_shims_iphlpapi.cpp owns it, plus its late loader export);
//    only its ordinal (#11) is added. Overlapped I/O and WSA events are not implemented (the AoM imports do not use them):
//    WSASend / WSARecv complete synchronously and ignore the OVERLAPPED / completion routine.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <vector>

namespace macky {

namespace ws2 {

inline constexpr uint64_t kInvalidSocket = ~0ull;
inline constexpr int kSocketError = -1;
// WSAE* codes used by the shim.
inline constexpr uint32_t kWsaeIntr = 10004, kWsaeBadf = 10009, kWsaeAcces = 10013, kWsaeFault = 10014, kWsaeInval = 10022,
                          kWsaeMfile = 10024, kWsaeWouldBlock = 10035, kWsaeInProgress = 10036, kWsaeNotSock = 10038,
                          kWsaeMsgSize = 10040, kWsaeNoProtoOpt = 10042, kWsaeProtoNoSupport = 10043,
                          kWsaeOpNotSupp = 10045, kWsaeAfNoSupport = 10047, kWsaeAddrInUse = 10048,
                          kWsaeAddrNotAvail = 10049, kWsaeNetUnreach = 10051, kWsaeConnAborted = 10053,
                          kWsaeConnReset = 10054, kWsaeIsConn = 10056, kWsaeNotConn = 10057, kWsaeTimedOut = 10060,
                          kWsaeConnRefused = 10061, kWsaeHostUnreach = 10065, kWsaeSysNotReady = 10091,
                          kWsaeVerNotSupported = 10092, kWsaeNotInitialised = 10093, kWsaeHostNotFound = 11001,
                          kWsaeTryAgain = 11002, kWsaeNoRecovery = 11003, kWsaeNoData = 11004;
inline constexpr uint16_t kWinAfUnspec = 0, kWinAfInet = 2, kWinAfInet6 = 23;
inline constexpr uint32_t kSizeofWsaData = 408; // WSADATA on x64

// Host errno -> WSAE* (anything unknown -> WSAEINVAL).
uint32_t ErrnoToWsa(int err);
// Windows sockaddr_in (16) / sockaddr_in6 (28) <-> macOS sockaddr. `win` is len bytes. False when the family or length is
// not supported (AF_INET / AF_INET6 only).
bool WinToHostSockaddr(const uint8_t* win, size_t len, std::vector<uint8_t>& host);
bool HostToWinSockaddr(const uint8_t* host, size_t len, std::vector<uint8_t>& win);

} // namespace ws2

void RegisterX64Ws2_32Shims(X64HybridExecutor& ex);

} // namespace macky
