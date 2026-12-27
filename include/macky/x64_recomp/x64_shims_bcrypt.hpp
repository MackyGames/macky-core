#pragma once

// bcrypt.dll (CNG) for PE32+ guests, over the CommonCrypto that ships in libSystem (no external dependency).
//
// Registered by bare import name. This module OWNS the BCRYPT_ALG_HANDLE table, so it also owns BCryptGenRandom,
// BCryptOpenAlgorithmProvider and BCryptCloseAlgorithmProvider (they moved here from x64_random.cpp, behavior unchanged for
// "RNG"); the byte source is the random family's X64RandomFill, so the reproducible seed of X64CrtShimConfig::random_seed
// still decides every random byte.
//
// Implemented:
//  - Algorithm providers: "RNG", "MD5", "SHA1", "SHA256", "SHA384", "SHA512" (flag BCRYPT_ALG_HANDLE_HMAC_FLAG 0x8 = HMAC),
//    "AES" (chaining modes CBC, ECB and GCM; CFB is refused with STATUS_NOT_SUPPORTED). Another real CNG algorithm id
//    (RSA, ECDSA, ECDH, DES, RC4, KDF ids...) stops the run (ShimFailed) so the next wall shows exactly what a game needs;
//    an unknown id answers STATUS_NOT_FOUND.
//  - BCryptGetProperty / BCryptSetProperty: ObjectLength, HashDigestLength / HashLength, HashBlockLength, BlockLength,
//    ChainingMode, KeyLengths, KeyLength, AuthTagLength, AlgorithmName.
//  - Hashing: BCryptCreateHash (HMAC secret, REUSABLE flag), BCryptHashData, BCryptFinishHash, BCryptDuplicateHash,
//    BCryptDestroyHash, one-shot BCryptHash, BCryptDeriveKeyPBKDF2 (HMAC-SHA1/256/384/512 PRF).
//  - AES: BCryptGenerateSymmetricKey, BCryptImportKey / BCryptExportKey (KeyDataBlob, OpaqueKeyBlob), BCryptDestroyKey, BCryptEncrypt,
//    BCryptDecrypt (CBC / ECB, optional BCRYPT_BLOCK_PADDING; GCM through BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO,
//    no chained calls). The IV buffer is updated in place for CBC, as on Windows.
//  - Asymmetric (BCryptGenerateKeyPair, BCryptFinalizeKeyPair, BCryptImportKeyPair, BCryptSignHash,
//    BCryptVerifySignature): registered, but no asymmetric provider can be opened (see above), so every handle that reaches
//    them is not a key pair and they answer STATUS_INVALID_HANDLE. Real RSA / ECDSA needs Security.framework (not
//    CommonCrypto) and is added the day a game opens such an algorithm.
//
// "Hash objects" supplied by the caller (pbHashObject / pbKeyObject) are accepted and ignored: state lives host-side,
// keyed by an opaque handle.

#include "macky/x64_recomp/x64_random.hpp"

#include <cstdint>

namespace macky {

class X64HybridExecutor;

namespace bcrypt {

inline constexpr uint32_t kStatusSuccess = 0;
inline constexpr uint32_t kStatusUnsuccessful = 0xC0000001u;
inline constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
inline constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
inline constexpr uint32_t kStatusNoMemory = 0xC0000017u;
inline constexpr uint32_t kStatusBufferTooSmall = 0xC0000023u;
inline constexpr uint32_t kStatusNotSupported = 0xC00000BBu;
inline constexpr uint32_t kStatusNotFound = 0xC0000225u;
inline constexpr uint32_t kStatusInvalidBufferSize = 0xC0000206u;
inline constexpr uint32_t kStatusAuthTagMismatch = 0xC000A002u;

inline constexpr uint32_t kAlgHandleHmacFlag = 0x8;
inline constexpr uint32_t kHashReusableFlag = 0x20;
inline constexpr uint32_t kBlockPadding = 0x1;
inline constexpr uint32_t kKeyDataBlobMagic = 0x4d42444b; // 'KDBM'
inline constexpr uint32_t kOpaqueKeyBlobMagic = 0x424f4b4d; // 'MKOB', ours: CNG leaves this blob's layout undocumented
inline constexpr uint32_t kAuthModeChainCalls = 0x1;

} // namespace bcrypt

// `fill` is the random family's byte source (RegisterX64RandomShims); empty -> arc4random_buf.
void RegisterX64BcryptShims(X64HybridExecutor& ex, X64RandomFill fill);

// Exports of the synthetic bcrypt.dll for x64_hybrid.cpp (guests that resolve by name hash). Null for other modules.
const char* const* X64BcryptExports(const char* module);

} // namespace macky
