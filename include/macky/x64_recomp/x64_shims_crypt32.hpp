#pragma once

// crypt32.dll certificate stores for PE32+ guests, backed by the real root CAs of macOS (/etc/ssl/cert.pem).
//
// Registered by bare import name. AoMRT_s.exe imports twelve entries (CertOpenStore, CertOpenSystemStoreW, CertCloseStore,
// CertEnumCertificatesInStore, CertFindCertificateInStore, CertDuplicateCertificateContext, CertFreeCertificateContext,
// CertGetNameStringW, CertGetCertificateContextProperty, CertFindChainInStore, CertFreeCertificateChain and
// CertVerifyCertificateChainPolicy); this module implements those and the neighbours a TLS stack tends to call next
// (CertOpenSystemStoreA, CertGetNameStringA, CertAddEncodedCertificateToStore, CertAddCertificateContextToStore,
// CertCreateCertificateContext, CertGetCertificateChain, CertDuplicateCertificateChain).
//
//  - Stores: CERT_STORE_PROV_MEMORY (2), SYSTEM_A (9) / SYSTEM_W (10), SYSTEM_REGISTRY_A (12) / W (13), COLLECTION (11, empty) and
//    the string provider names ("Memory", "System", "SystemRegistry", "Collection"). The system stores "ROOT", "CA" and
//    "AuthRoot" (case-insensitive, per location) start with the DER certificates decoded from the macOS PEM bundle; every other
//    system store ("MY", "TrustedPeople", ...) starts empty. Adds live in memory only: the bundle on disk is never written.
//  - CERT_CONTEXT (x64, 40 bytes) lives in the guest heap together with the DER bytes and a filled CERT_INFO (version, serial,
//    algorithms, issuer / subject names, validity, public key, extensions), so a guest can read either one. Contexts are
//    reference counted: Enum frees the previous context as on Windows, Duplicate adds a reference, Free drops one. A store stays
//    alive while contexts of it are alive.
//  - Chains: names are chained by issuer == subject over the leaf's store, the additional store and the ROOT / CA stores; the
//    trust verdict (signatures, validity, anchors) comes from Security.framework with the ROOT store as the only anchors.
//    CertVerifyCertificateChainPolicy supports BASE (1), SSL (4, server name against SAN / CN) and BASIC_CONSTRAINTS (5);
//    revocation is never checked (no network): a request for it yields CERT_TRUST_REVOCATION_STATUS_UNKNOWN.
//  - PartyWin.dll (PlayFab Party) imports: CryptEncodeObjectEx (X509_NAME / X509_UNICODE_NAME, every CERT_RDN_* string type,
//    SET OF sorted as DER requires, CRYPT_ENCODE_ALLOC_FLAG with LocalAlloc), CertCreateSelfSignCertificate (only the "new key"
//    form PartyWin uses: no provider / key handle, no CRYPT_KEY_PROV_INFO; RSA-2048 key from Security.framework, never stored in
//    a keychain and kept with the context for Schannel; X.509 v3, 16-byte random serial, sha1RSA by default as documented,
//    optional extensions), CertVerifyTimeValidity, CryptHashCertificate2 (SHA1/256/384/512, MD5) and CertAddStoreToCollection
//    (a collection enumerates and finds over its siblings, which it keeps alive after their handles close).
//  - Not implemented: CryptStringToBinary / CryptBinaryToString, CryptProtectData, CryptDecodeObjectEx, PFXImportCertStore,
//    other CryptEncodeObjectEx struct types (logged, ERROR_FILE_NOT_FOUND).

#include <cstdint>
#include <vector>

namespace macky {

class X64HybridExecutor;

namespace crypt32 {

inline constexpr uint32_t kCertStoreProvMemory = 2, kCertStoreProvSystemA = 9, kCertStoreProvSystemW = 10, kCertStoreProvCollection = 11,
                          kCertStoreProvSystemRegistryA = 12, kCertStoreProvSystemRegistryW = 13;
inline constexpr uint32_t kX509AsnEncoding = 1, kPkcs7AsnEncoding = 0x10000;
inline constexpr uint32_t kCertStoreOpenExisting = 0x4000, kCertStoreReadonly = 0x8000, kCertStoreDelete = 0x10;
inline constexpr uint32_t kSystemStoreCurrentUser = 0x10000, kSystemStoreLocalMachine = 0x20000;
inline constexpr uint32_t kCloseForce = 1, kCloseCheck = 2;
inline constexpr uint32_t kAddNew = 1, kAddUseExisting = 2, kAddReplaceExisting = 3, kAddAlways = 4;

// HRESULTs / Win32 errors left in the TEB LastErrorValue.
inline constexpr uint32_t kErrorFileNotFound = 2, kErrorInvalidHandle = 6, kErrorMoreData = 234, kErrorNotSupported = 50,
                          kErrorInvalidParameter = 87, kEAccessDenied = 0x80070005u, kEInvalidArg = 0x80070057u,
                          kCryptENotFound = 0x80092004u, kCryptEExists = 0x80092005u, kCryptEPendingClose = 0x8009200Fu,
                          kCryptEAsn1BadTag = 0x8009310Bu;

// CERT_TRUST_* error bits and the chain policy HRESULTs.
inline constexpr uint32_t kTrustNotTimeValid = 0x1, kTrustNotSignatureValid = 0x8, kTrustRevocationUnknown = 0x40,
                          kTrustUntrustedRoot = 0x20, kTrustPartialChain = 0x10000;
inline constexpr uint32_t kCertEExpired = 0x800B0101u, kCertEUntrustedRoot = 0x800B0109u, kCertEChaining = 0x800B010Au,
                          kCertECnNoMatch = 0x800B010Fu, kTrustECertSignature = 0x80096004u, kCryptENoRevocationCheck = 0x80092012u;

inline constexpr uint32_t kSizeofCertContext = 40, kSizeofCertInfo = 208;

} // namespace crypt32

void RegisterX64Crypt32Shims(X64HybridExecutor& ex);

// Exports of the synthetic crypt32.dll for x64_hybrid.cpp (guests that resolve by name hash). Null for other modules.
const char* const* X64Crypt32Exports(const char* module);

// For the SSPI / Schannel shims (x64_shims_sspi.cpp): the DER of a CERT_CONTEXT this module handed out and, when the module
// generated its key (CertCreateSelfSignCertificate), the PKCS#1 RSAPrivateKey. False for an unknown context.
bool X64Crypt32ContextCert(const X64HybridExecutor& ex, uint64_t ctx, std::vector<uint8_t>& der, std::vector<uint8_t>* private_key);

// A standalone CERT_CONTEXT (reference count 1, CertFreeCertificateContext releases it) for `der`; 0 when it does not parse.
uint64_t X64Crypt32CreateContext(X64HybridExecutor& ex, const uint8_t* der, size_t size);

// Number of root certificates decoded from the macOS PEM bundle (0 when the bundle is missing). Diagnostics / tests.
unsigned X64Crypt32RootCount();

} // namespace macky
