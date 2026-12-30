#pragma once

// wininet.dll (WinINet) for PE32+ guests over real BSD sockets + HTTP/1.1 on macOS, with HTTPS through
// Security.framework SecureTransport (the same framework winhttp/crypt32 already link; no libcurl). Covers every
// wininet.dll import of AoMRT_s.exe (11) plus the symmetric A/W variants and the standard siblings
// InternetQueryDataAvailable / InternetWriteFile.
//
//  - HINTERNET handles are small multiples of 4 from a per-executor table (session / connect / HTTP request),
//    never host pointers. Closing a handle closes its descendants and its socket (no fd leaks); the table is
//    destroyed with the executor.
//  - Errors go to the TEB LastErrorValue of the calling guest thread (INTERNET_ERROR_BASE 12000 family, which
//    shares its numbering with winhttp, plus the Win32 errors the API also returns).
//  - Semantics follow the WinINet documentation and Wine's dlls/wininet as the reference: InternetConnect /
//    HttpOpenRequest / HttpSendRequest flow (HttpSendRequest sends headers + optional body and receives the
//    response headers before returning, so HttpQueryInfo works right after it); HttpAddRequestHeaders
//    ADD_IF_NEW / REPLACE / COALESCE; HttpQueryInfo HTTP_QUERY_CUSTOM reads the header name from the caller's
//    buffer (WinINet has no separate header-name pointer); strings in the A variants report byte lengths, the W
//    variants report byte lengths of UTF-16 (excluding the terminating null on success, including it on
//    ERROR_INSUFFICIENT_BUFFER); chunked and Content-Length body framing; automatic redirects
//    (301/302/303/307/308) unless INTERNET_FLAG_NO_AUTO_REDIRECT; URL_COMPONENTS / URL_COMPONENTSA are 104 bytes
//    on x64 (natural alignment, pack 8) with the wininet INTERNET_SCHEME values (HTTP = 3, HTTPS = 4, which
//    contradict winhttp.h).
//  - Documented deviations (Mac adaptations, kept honest):
//     * All operations complete synchronously before returning; status callbacks fire in the Windows order
//       during the call (no worker thread). Callbacks set on a handle are inherited by the handles created from
//       it, as documented for WinINet. The return value and LastError are the real ones.
//     * No connection pooling: one socket per request, closed when the body is fully read or the handle closes.
//     * No proxy tunneling: the proxy parameters are stored, connections go direct (the Mac has no IE proxy).
//     * No automatic authentication (401/407 reach the app), no cookie cache, no gzip/deflate decompression
//       (Accept-Encoding is never sent). Basic credentials passed to InternetConnect are sent as an
//       Authorization header when the request has none.
//     * No incremental upload: HttpSendRequest sends the whole body and receives the response headers, so
//       InternetWriteFile only accepts a request whose headers were sent and whose body is still pending (not
//       reachable through HttpSendRequest today) and returns ERROR_INTERNET_INCORRECT_HANDLE_STATE otherwise.
//     * The resolve timeout is stored but getaddrinfo runs blocking; connect uses a non-blocking connect +
//       poll, send/receive use SO_SNDTIMEO / SO_RCVTIMEO. TLS older than 1.2 is not offered (SecureTransport).
//     * Certificate trust is evaluated with SecTrust; any IGNORE_* flag accepts any trust failure (coarse),
//       otherwise the handshake fails with ERROR_INTERNET_SECURITY_CHANNEL_ERROR.
//     * ANSI (A) strings are handled as UTF-8 bytes on the wire (ASCII is exact); InternetCrackUrlA operates on
//       the guest bytes directly, so copy and point-into modes keep exact byte offsets.
//     * InternetCreateUrl and the FTP/Gopher/cache families are out of scope (not imported by AoMRT_s.exe).

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>

namespace macky {

namespace wininet {

// INTERNET_ERROR_BASE family (wininet.h) and the Win32 errors the shim returns.
inline constexpr uint32_t kErrorBase = 12000;
inline constexpr uint32_t kErrTimeout = 12002, kErrInternalError = 12004, kErrInvalidUrl = 12005,
                          kErrUnrecognizedScheme = 12006, kErrNameNotResolved = 12007,
                          kErrProtocolNotFound = 12008, kErrInvalidOption = 12009,
                          kErrBadOptionLength = 12010, kErrIncorrectHandleType = 12018,
                          kErrIncorrectHandleState = 12019, kErrCannotConnect = 12029,
                          kErrConnectionAborted = 12030, kErrSecureCertDateInvalid = 12037,
                          kErrSecureCertCnInvalid = 12038, kErrSecureInvalidCa = 12045,
                          kErrHeaderNotFound = 12150, kErrInvalidServerResponse = 12152,
                          kErrInvalidHeader = 12153, kErrInvalidQueryRequest = 12154,
                          kErrHeaderAlreadyExists = 12155, kErrRedirectFailed = 12156,
                          kErrSecurityChannelError = 12157, kErrSecureInvalidCert = 12169;
inline constexpr uint32_t kErrInvalidHandle = 6, kErrInvalidParameter = 87, kErrInsufficientBuffer = 122,
                          kErrNotEnoughMemory = 8, kErrIoPending = 997;

// InternetOpen access types, default ports, services.
inline constexpr uint32_t kOpenTypePreconfig = 0, kOpenTypeDirect = 1, kOpenTypeProxy = 3,
                          kOpenTypePreconfigNoAutoproxy = 4;
inline constexpr uint16_t kDefaultHttpPort = 80, kDefaultHttpsPort = 443;
inline constexpr uint32_t kServiceUrl = 0, kServiceHttp = 3;

// Request flags (wininet.h).
inline constexpr uint32_t kFlagSecure = 0x00800000, kFlagNoAutoRedirect = 0x00200000,
                          kFlagNoCookies = 0x00080000, kFlagNoAuth = 0x00040000,
                          kFlagIgnoreCertDateInvalid = 0x00002000, kFlagIgnoreCertCnInvalid = 0x00001000,
                          kFlagReload = 0x80000000, kFlagNoCacheWrite = 0x04000000,
                          kFlagKeepConnection = 0x00400000, kFlagPragmaNocache = 0x00000100,
                          kFlagAsync = 0x10000000;

// HttpAddRequestHeaders modifiers (same bit values as WinHTTP).
inline constexpr uint32_t kAddreqAddIfNew = 0x10000000, kAddreqAdd = 0x20000000,
                          kAddreqCoalesceWithComma = 0x40000000, kAddreqCoalesceWithSemicolon = 0x01000000,
                          kAddreqReplace = 0x80000000;

// HttpQueryInfo info levels and modifier flags.
inline constexpr uint32_t kQueryContentType = 1, kQueryContentLength = 5, kQueryVersion = 18,
                          kQueryStatusCode = 19, kQueryStatusText = 20, kQueryRawHeaders = 21,
                          kQueryRawHeadersCrlf = 22, kQueryLocation = 33, kQueryRequestMethod = 45,
                          kQueryTransferEncoding = 63, kQueryCustom = 65535;
inline constexpr uint32_t kQueryFlagRequestHeaders = 0x80000000, kQueryFlagSystemTime = 0x40000000,
                          kQueryFlagNumber = 0x20000000, kQueryFlagCoalesce = 0x10000000;

// InternetSetOption / InternetQueryOption options (the ones implemented).
inline constexpr uint32_t kOptionCallback = 1, kOptionConnectTimeout = 2, kOptionConnectRetries = 3,
                          kOptionConnectBackoff = 4, kOptionSendTimeout = 5, kOptionReceiveTimeout = 6,
                          kOptionDataSendTimeout = 7, kOptionDataReceiveTimeout = 8, kOptionHandleType = 9,
                          kOptionParentHandle = 21, kOptionKeepConnection = 22, kOptionRequestFlags = 23,
                          kOptionOfflineMode = 26, kOptionSecurityFlags = 31, kOptionUrl = 34,
                          kOptionSecurityKeyBitness = 36, kOptionRefresh = 37, kOptionProxy = 38,
                          kOptionSettingsChanged = 39, kOptionVersion = 40, kOptionUserAgent = 41,
                          kOptionContextValue = 45, kOptionHttpVersion = 59, kOptionCodepage = 68,
                          kOptionDisableAutodial = 70;
inline constexpr uint32_t kSecurityFlagIgnoreRevocation = 0x80, kSecurityFlagIgnoreUnknownCa = 0x100,
                          kSecurityFlagIgnoreCertWrongUsage = 0x200,
                          kSecurityFlagIgnoreCertCnInvalid = 0x1000,
                          kSecurityFlagIgnoreCertDateInvalid = 0x2000,
                          kSecurityFlagSecure = 0x1, kSecurityFlagStrengthStrong = 0x20000000;

// Handle types (INTERNET_OPTION_HANDLE_TYPE values, wininet.h).
inline constexpr uint32_t kHandleTypeInternet = 1, kHandleTypeConnectHttp = 4,
                          kHandleTypeHttpRequest = 13;

// Status-callback notifications (numbers differ from winhttp.h).
inline constexpr uint32_t kStatusResolvingName = 10, kStatusNameResolved = 11,
                          kStatusConnectingToServer = 20, kStatusConnectedToServer = 21,
                          kStatusSendingRequest = 30, kStatusRequestSent = 31,
                          kStatusReceivingResponse = 40, kStatusResponseReceived = 41,
                          kStatusClosingConnection = 50, kStatusConnectionClosed = 51,
                          kStatusHandleCreated = 60, kStatusHandleClosing = 70,
                          kStatusRequestComplete = 100, kStatusRedirect = 110,
                          kStatusStateChange = 200;
inline constexpr uint64_t kInvalidStatusCallback = ~0ull;

// x64 structure sizes: URL_COMPONENTS(A) is 104 bytes with natural alignment (pack 8); the offsets match
// WinHTTP's URL_COMPONENTS (same field order and types).
inline constexpr uint32_t kUrlComponentsSize = 104;
// INTERNET_SCHEME values from wininet.h (FTP=1, GOPHER=2, HTTP=3, HTTPS=4: contradicts winhttp.h).
inline constexpr int kSchemeFtp = 1, kSchemeGopher = 2, kSchemeHttp = 3, kSchemeHttps = 4;
// InternetCrackUrl flags.
inline constexpr uint32_t kIcuDecode = 0x10000000, kIcuEscape = 0x80000000;

} // namespace wininet

void RegisterX64WinInetShims(X64HybridExecutor& ex);

} // namespace macky
