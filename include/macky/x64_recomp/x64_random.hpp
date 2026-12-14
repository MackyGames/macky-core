#pragma once

#include <cstdint>
#include <functional>
#include <optional>

namespace macky {

class X64HybridExecutor;

/**
 * Randomness family, with the Windows signatures, return values and errors:
 *  - advapi32 / cryptbase!SystemFunction036 (RtlGenRandom, BOOLEAN) and bcryptprimitives!ProcessPrng (BOOL, TRUE).
 *  - bcrypt!BCryptGenRandom (NTSTATUS; BCRYPT_USE_SYSTEM_PREFERRED_RNG with a NULL handle, or a handle from
 *    BCryptOpenAlgorithmProvider; flag 0x1 BCRYPT_RNG_USE_ENTROPY_IN_BUFFER needs a handle and is accepted),
 *    BCryptOpenAlgorithmProvider / BCryptCloseAlgorithmProvider for L"RNG" only. Any other algorithm id
 *    stops the run (ShimFailed) when it is a real crypto algorithm (hashes, ciphers, signatures, KDFs: not
 *    implemented here) and returns STATUS_NOT_FOUND when it is unknown.
 *  - advapi32!CryptAcquireContextA/W (PROV_RSA_FULL / PROV_RSA_AES with CRYPT_VERIFYCONTEXT, no key store:
 *    named containers fail with NTE_BAD_KEYSET), CryptGenRandom, CryptReleaseContext (errors via last error).
 *  - UCRT rand_s (errno_t, 0..UINT_MAX, written to *out; a NULL out gives EINVAL).
 * Registered by bare name, so every api-set that forwards to these DLLs shares them. The synthetic
 * export tables of advapi32, cryptbase, bcrypt and bcryptprimitives list them (x64_hybrid.cpp), for
 * guests that resolve by name hash.
 *
 * Source of bytes:
 *  - Default (`seed` empty): real host entropy, arc4random_buf. Same as Windows: cryptographic random bytes.
 *  - Deterministic mode (`seed` set; X64CrtShimConfig::random_seed): ONE SplitMix64 stream seeded with `seed`,
 *    shared by every API of the family in call order. It is a byte stream: each request takes the next bytes
 *    (a 64-bit word is generated per 8 bytes, the remainder stays for the next call, little-endian), so the
 *    bytes a guest sees depend only on the seed and how many bytes it asked for before, not on which
 *    API or chunk size it used. NOT cryptographically secure: for tests and reproducible debugging only.
 *    Two executors with the same seed and the same call sequence get the same bytes.
 *
 * `set_errno` stores the UCRT errno (rand_s); optional.
 */
// Returns the family's byte source (same stream the APIs above draw from, thread-safe), for other shims such as
// ole32!CoCreateGuid.
using X64RandomFill = std::function<void(uint8_t*, size_t)>;
X64RandomFill RegisterX64RandomShims(X64HybridExecutor& ex, std::optional<uint64_t> seed = std::nullopt,
                                     std::function<void(X64HybridExecutor&, uint32_t)> set_errno = {});

// Exports of the synthetic modules for `module` (lowercase DLL name), for x64_hybrid.cpp.
// Null-terminated array; nullptr when the module has none from this family.
const char* const* X64RandomExports(const char* module);

} // namespace macky
