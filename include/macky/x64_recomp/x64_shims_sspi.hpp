#pragma once

// SspiCli.dll / secur32.dll: the Schannel security package for PE32+ guests, DTLS only, over OpenSSL 3.
//
// Registered by bare import name. PlayFab Party (PartyWin.dll, AoM Retold) imports AcquireCredentialsHandleW,
// FreeCredentialsHandle, InitializeSecurityContextW, AcceptSecurityContext, DeleteSecurityContext, QueryContextAttributesW,
// EncryptMessage, DecryptMessage and FreeContextBuffer; the A variants and ApplyControlToken (SCHANNEL_SHUTDOWN) are added.
//
//  - Package: "Microsoft Unified Security Protocol Provider" or "Schannel" with a SCHANNEL_CRED (version 4) whose
//    grbitEnabledProtocols are DTLS bits (SP_PROT_DTLS1_0_* / SP_PROT_DTLS1_2_*). paCred[0] is a CERT_CONTEXT of the crypt32
//    shim whose key crypt32 generated (CertCreateSelfSignCertificate). TLS-only credentials, PSK credentials
//    (SCH_USE_PRESHAREDKEY_ONLY / SECBUFFER_PRESHARED_KEY*) and other packages are refused with a logged gap.
//  - The DTLS engine is an OpenSSL SSL object on datagram memory BIOs (BIO_s_dgram_mem): an input SECBUFFER_TOKEN is one received
//    datagram, an output SECBUFFER_TOKEN is one datagram to send. A flight larger than one datagram (SECBUFFER_DTLS_MTU, default
//    1200) is returned one datagram per call with SEC_I_MESSAGE_FRAGMENT; the caller sends it and calls again without input.
//    Statuses: SEC_I_CONTINUE_NEEDED, SEC_E_OK (handshake done; the last flight, if any, in the token), SEC_E_BUFFER_TOO_SMALL
//    (the datagram stays queued), SEC_E_ILLEGAL_MESSAGE / SEC_E_ALGORITHM_MISMATCH on a failed handshake (the alert datagram
//    goes to SECBUFFER_ALERT when present). Output tokens use the caller's buffers unless *_REQ_ALLOCATE_MEMORY (then
//    FreeContextBuffer releases them).
//  - Retransmission: Schannel's caller owns the timer. A call without input while the handshake is in progress runs
//    DTLSv1_handle_timeout, so OpenSSL retransmits its last flight once its own timer (1 s, doubling) has expired.
//  - Peer certificates are never validated by this module when the caller asked for manual validation (SCH_CRED_MANUAL_CRED_
//    VALIDATION or ISC_REQ_MANUAL_CRED_VALIDATION), as Schannel; the caller reads SECPKG_ATTR_REMOTE_CERT_CONTEXT. Automatic
//    validation is not implemented and fails closed (SEC_E_UNSUPPORTED_FUNCTION, logged). A server asked for
//    ASC_REQ_MUTUAL_AUTH requests the client certificate.
//  - EncryptMessage takes STREAM_HEADER / DATA / STREAM_TRAILER and writes one DTLS record across them in place (the trailer
//    length is updated). DecryptMessage takes one datagram in the first DATA buffer, decrypts its first record in place and
//    returns STREAM_HEADER / DATA / STREAM_TRAILER (+ EXTRA for the records after it) in the following EMPTY buffers; a
//    close_notify is SEC_I_CONTEXT_EXPIRED, a dropped record (replay, bad MAC) SEC_E_OK with an empty DATA buffer, and a
//    retransmitted handshake flight the peer needs answered SEC_I_RENEGOTIATE (the answer comes from the next ISC / ASC call).
//  - QueryContextAttributes: SECPKG_ATTR_STREAM_SIZES, SECPKG_ATTR_REMOTE_CERT_CONTEXT (a crypt32 CERT_CONTEXT the caller
//    frees), SECPKG_ATTR_CONNECTION_INFO.
//  - Without OpenSSL at build time (MACKY_HAS_OPENSSL unset) AcquireCredentialsHandle refuses Schannel with
//    SEC_E_SECPKG_NOT_FOUND and says why on stderr.

#include <cstdint>

namespace macky {

class X64HybridExecutor;

namespace sspi {

inline constexpr uint32_t kSecEOk = 0, kSecIContinueNeeded = 0x00090312, kSecIContextExpired = 0x00090317,
                          kSecIRenegotiate = 0x00090321, kSecIMessageFragment = 0x00090364, kSecEInsufficientMemory = 0x80090300,
                          kSecEInvalidHandle = 0x80090301, kSecEUnsupportedFunction = 0x80090302, kSecEInternalError = 0x80090304,
                          kSecESecpkgNotFound = 0x80090305, kSecEInvalidToken = 0x80090308, kSecEUnknownCredentials = 0x8009030D,
                          kSecENoCredentials = 0x8009030E, kSecEContextExpired = 0x80090317, kSecEIncompleteMessage = 0x80090318,
                          kSecEBufferTooSmall = 0x80090321, kSecEIllegalMessage = 0x80090326, kSecEAlgorithmMismatch = 0x80090331;

inline constexpr uint32_t kBufferEmpty = 0, kBufferData = 1, kBufferToken = 2, kBufferExtra = 5, kBufferStreamTrailer = 6,
                          kBufferStreamHeader = 7, kBufferAlert = 17, kBufferPresharedKey = 22, kBufferPresharedKeyIdentity = 23,
                          kBufferDtlsMtu = 24;

inline constexpr uint32_t kSpProtDtls10Server = 0x10000, kSpProtDtls10Client = 0x20000, kSpProtDtls12Server = 0x40000,
                          kSpProtDtls12Client = 0x80000;
inline constexpr uint32_t kSchCredManualCredValidation = 0x10, kSchUsePresharedKeyOnly = 0x800000;
inline constexpr uint32_t kReqMutualAuth = 0x2, kReqAllocateMemory = 0x100, kIscReqManualCredValidation = 0x80000;
inline constexpr uint32_t kAttrStreamSizes = 4, kAttrRemoteCertContext = 0x53, kAttrConnectionInfo = 0x5A;

} // namespace sspi

void RegisterX64SspiShims(X64HybridExecutor& ex);

// True when this build links OpenSSL (Schannel DTLS available).
bool X64SspiHasDtls();

// Exports of the synthetic sspicli.dll / secur32.dll for x64_hybrid.cpp (guests that resolve by name). Null for other modules.
const char* const* X64SspiExports(const char* module);

} // namespace macky
