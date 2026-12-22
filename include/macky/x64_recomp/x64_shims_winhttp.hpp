#pragma once

// winhttp.dll (WinHTTP) for PE32+ guests over real BSD sockets + HTTP/1.1 on macOS, with HTTPS through
// Security.framework SecureTransport (the same framework crypt32 already links; no libcurl). Covers every
// winhttp.dll import of AoMRT_s.exe (17) plus the standard siblings WinHttpCrackUrl / WinHttpCreateUrl.
//
//  - HINTERNET handles are small multiples of 4 from a per-executor table (session / connect / request),
//    never host pointers. Closing a handle closes its descendants and its socket (no fd leaks); the table
//    is destroyed with the executor.
//  - Errors go to the TEB LastErrorValue of the calling guest thread (WINHTTP_ERROR_BASE 12000 family).
//  - Semantics follow the WinHTTP documentation and Wine's dlls/winhttp (request.c / session.c / url.c /
//    net.c), studied as the reference: QueryHeaders string lengths exclude the terminating null on success
//    and include it on ERROR_INSUFFICIENT_BUFFER; AddRequestHeaders ADD_IF_NEW / REPLACE / COALESCE; the
//    synthesized "Status" header behind WINHTTP_QUERY_STATUS_CODE | FLAG_NUMBER; chunked and Content-Length
//    body framing; automatic redirects (301/302/303/307/308, default policy disallows https->http).
//  - Documented deviations (Mac adaptations, kept honest):
//     * WINHTTP_FLAG_ASYNC operations complete synchronously before returning; the status callbacks fire in
//       the clean Windows order during the call (no worker thread). The return value and LastError are the
//       real ones, so both sync-style and callback-style callers work.
//     * No connection pooling: one socket per request, closed when the body is fully read or the handle closes.
//     * No proxy tunneling: NAMED_PROXY is stored but connections go direct (the Mac has no IE proxy);
//       WinHttpGetIEProxyConfigForCurrentUser reports no proxy, WinHttpGetProxyForUrl fails autodetection
//       with ERROR_WINHTTP_AUTODETECTION_FAILED (or returns the direct configuration with ALLOW_STATIC).
//     * No automatic authentication (401/407 reach the app), no cookie cache, no gzip/deflate decompression
//       (Accept-Encoding is never sent, so responses stay identity unless the server forces compression).
//     * Request bodies written with WinHttpWriteData go to the wire as the caller passes them: the shim does
//       not chunk-encode a body when the caller sets Transfer-Encoding: chunked (the caller's bytes pass through).
//     * The resolve timeout is stored but getaddrinfo runs blocking; connect uses a non-blocking connect +
//       poll, send/receive use SO_SNDTIMEO / SO_RCVTIMEO. TLS older than 1.2 is not offered (SecureTransport).
//     * Certificate trust is evaluated with SecTrust; any SECURITY_FLAG_IGNORE_* flag accepts any trust
//       failure (coarse), otherwise the handshake fails with ERROR_WINHTTP_SECURE_FAILURE.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>

namespace macky {

namespace winhttp {

// WINHTTP_ERROR_BASE family (winhttp.h) and the Win32 errors the shim returns.
inline constexpr uint32_t kErrorBase = 12000;
inline constexpr uint32_t kErrTimeout = 12002, kErrInternalError = 12004, kErrInvalidUrl = 12005,
                          kErrUnrecognizedScheme = 12006, kErrNameNotResolved = 12007, kErrInvalidOption = 12009,
                          kErrOperationCancelled = 12017, kErrIncorrectHandleType = 12018, kErrIncorrectHandleState = 12019,
                          kErrCannotConnect = 12029, kErrConnectionError = 12030,
                          kErrSecureCertDateInvalid = 12037, kErrSecureCertCnInvalid = 12038,
                          kErrSecureInvalidCa = 12045, kErrCannotCallBeforeSend = 12101,
                          kErrHeaderNotFound = 12150, kErrInvalidServerResponse = 12152, kErrInvalidHeader = 12153,
                          kErrInvalidQueryRequest = 12154, kErrHeaderAlreadyExists = 12155, kErrRedirectFailed = 12156,
                          kErrSecureChannelError = 12157, kErrSecureInvalidCert = 12169, kErrSecureFailure = 12175,
                          kErrAutodetectionFailed = 12180;
inline constexpr uint32_t kErrInvalidHandle = 6, kErrInvalidParameter = 87, kErrInsufficientBuffer = 122,
                          kErrNotEnoughMemory = 8, kErrIoPending = 997;

// Access types, ports, open / open-request flags.
inline constexpr uint32_t kAccessTypeDefaultProxy = 0, kAccessTypeNoProxy = 1, kAccessTypeNamedProxy = 3,
                          kAccessTypeAutomaticProxy = 4;
inline constexpr uint16_t kDefaultHttpPort = 80, kDefaultHttpsPort = 443;
inline constexpr uint32_t kFlagAsync = 0x10000000;
inline constexpr uint32_t kFlagSecure = 0x00800000, kFlagRefresh = 0x00000100, kFlagEscapePercent = 0x00000004,
                          kFlagEscapeDisable = 0x00000040, kFlagEscapeDisableQuery = 0x00000080;

// WinHttpAddRequestHeaders modifiers.
inline constexpr uint32_t kAddreqAddIfNew = 0x10000000, kAddreqAdd = 0x20000000,
                          kAddreqCoalesceWithComma = 0x40000000, kAddreqCoalesceWithSemicolon = 0x01000000,
                          kAddreqReplace = 0x80000000;

// WinHttpQueryHeaders info levels (the HTTP header attributes) and modifier flags.
inline constexpr uint32_t kQueryContentType = 1, kQueryContentLength = 5, kQueryVersion = 18,
                          kQueryStatusCode = 19, kQueryStatusText = 20, kQueryRawHeaders = 21,
                          kQueryRawHeadersCrlf = 22, kQueryLocation = 33, kQueryRequestMethod = 45,
                          kQueryTransferEncoding = 63, kQueryCustom = 65535;
inline constexpr uint32_t kQueryFlagRequestHeaders = 0x80000000, kQueryFlagSystemTime = 0x40000000,
                          kQueryFlagNumber = 0x20000000, kQueryFlagNumber64 = 0x08000000;

// WinHttpSetOption / WinHttpQueryOption options (the ones implemented).
inline constexpr uint32_t kOptionCallback = 1, kOptionResolveTimeout = 2, kOptionConnectTimeout = 3,
                          kOptionConnectRetries = 4, kOptionSendTimeout = 5, kOptionReceiveTimeout = 6,
                          kOptionReceiveResponseTimeout = 7, kOptionHandleType = 9, kOptionParentHandle = 21,
                          kOptionSecurityFlags = 31, kOptionUrl = 34, kOptionSecurityKeyBitness = 36,
                          kOptionProxy = 38, kOptionUserAgent = 41, kOptionContextValue = 45, kOptionClientCertContext = 47,
                          kOptionDisableFeature = 63, kOptionCodepage = 68, kOptionAutologonPolicy = 77,
                          kOptionEnableFeature = 79, kOptionSecureProtocols = 84, kOptionRedirectPolicy = 88,
                          kOptionMaxHttpAutomaticRedirects = 89, kOptionHttpVersion = 59;
inline constexpr uint32_t kDisableCookies = 0x1, kDisableRedirects = 0x2, kDisableAuthentication = 0x4,
                          kDisableKeepAlive = 0x8;
inline constexpr uint32_t kRedirectPolicyNever = 0, kRedirectPolicyDisallowHttpsToHttp = 1,
                          kRedirectPolicyAlways = 2;
inline constexpr uint32_t kSecurityFlagIgnoreUnknownCa = 0x100, kSecurityFlagIgnoreCertWrongUsage = 0x200,
                          kSecurityFlagIgnoreCertCnInvalid = 0x1000, kSecurityFlagIgnoreCertDateInvalid = 0x2000,
                          kSecurityFlagSecure = 0x1, kSecurityFlagStrengthStrong = 0x20000000;
inline constexpr uint32_t kSecureProtocolTls12 = 0x800, kSecureProtocolTls13 = 0x2000;

// Handle types and status-callback notifications (winhttp.h).
inline constexpr uint32_t kHandleTypeSession = 1, kHandleTypeConnect = 2, kHandleTypeRequest = 3;
inline constexpr uint32_t kCallbackResolvingName = 0x00000001, kCallbackNameResolved = 0x00000002,
                          kCallbackConnectingToServer = 0x00000004, kCallbackConnectedToServer = 0x00000008,
                          kCallbackSendingRequest = 0x00000010, kCallbackRequestSent = 0x00000020,
                          kCallbackReceivingResponse = 0x00000040, kCallbackResponseReceived = 0x00000080,
                          kCallbackClosingConnection = 0x00000100, kCallbackConnectionClosed = 0x00000200,
                          kCallbackHandleCreated = 0x00000400, kCallbackHandleClosing = 0x00000800,
                          kCallbackRedirect = 0x00004000, kCallbackSecureFailure = 0x00010000,
                          kCallbackHeadersAvailable = 0x00020000, kCallbackDataAvailable = 0x00040000,
                          kCallbackReadComplete = 0x00080000, kCallbackWriteComplete = 0x00100000,
                          kCallbackRequestError = 0x00200000, kCallbackSendrequestComplete = 0x00400000,
                          kCallbackCloseComplete = 0x02000000;
inline constexpr uint32_t kCallbackAllNotifications = 0xFFFFFFFFu;
inline constexpr uint64_t kInvalidStatusCallback = ~0ull;
// WINHTTP_ASYNC_RESULT.dwResult values (the API that failed).
inline constexpr uint32_t kApiReceiveResponse = 1, kApiQueryDataAvailable = 2, kApiReadData = 3, kApiWriteData = 4,
                          kApiSendRequest = 5, kApiGetProxyForUrl = 6;

// x64 structure sizes (natural alignment, pack 8): URL_COMPONENTS, WINHTTP_PROXY_INFO,
// WINHTTP_CURRENT_USER_IE_PROXY_CONFIG, WINHTTP_AUTOPROXY_OPTIONS, WINHTTP_ASYNC_RESULT.
inline constexpr uint32_t kUrlComponentsSize = 104, kProxyInfoSize = 24, kIeProxyConfigSize = 32,
                          kAutoProxyOptionsSize = 32, kAsyncResultSize = 16;
// INTERNET_SCHEME (winhttp.h: contradicts wininet.h).
inline constexpr int kSchemeHttp = 1, kSchemeHttps = 2;
// WinHttpCrackUrl / WinHttpCreateUrl flags.
inline constexpr uint32_t kIcuDecode = 0x10000000, kIcuEscape = 0x80000000;
// WinHttpGetProxyForUrl flags.
inline constexpr uint32_t kAutoproxyAutoDetect = 0x1, kAutoproxyConfigUrl = 0x2, kAutoproxyAllowStatic = 0x200;

} // namespace winhttp

void RegisterX64WinHttpShims(X64HybridExecutor& ex);

} // namespace macky