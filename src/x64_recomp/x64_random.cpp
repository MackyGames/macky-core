#include "macky/x64_recomp/x64_random.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kStatusSuccess = 0;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kStatusNotFound = 0xC0000225u;

constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kNteBadUid = 0x80090001u;
constexpr uint32_t kNtePerm = 0x80090010u;
constexpr uint32_t kNteBadFlags = 0x80090009u;
constexpr uint32_t kNteBadProvider = 0x80090013u;
constexpr uint32_t kNteBadProvType = 0x80090014u;
constexpr uint32_t kNteBadKeyset = 0x80090016u;

constexpr uint32_t kBcryptRngUseEntropyInBuffer = 0x1;
constexpr uint32_t kBcryptUseSystemPreferredRng = 0x2;
constexpr uint32_t kProvRsaFull = 1, kProvRsaAes = 24;
constexpr uint32_t kCryptVerifyContext = 0xF0000000u, kCryptSilent = 0x40;
constexpr uint32_t kEinval = 22;
constexpr uint64_t kTebLastError = 0x68;

constexpr uint64_t kAlgHandleBase = 0x0000524E47000000ull; // opaque, 16-aligned: BCRYPT_ALG_HANDLE
constexpr uint64_t kProvHandleBase = 0x0000435250000000ull; // opaque: HCRYPTPROV

uint64_t SplitMix64(uint64_t& s) {
    uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

struct RandomState {
    std::optional<uint64_t> seed;
    uint64_t stream = 0;     // SplitMix64 state
    uint64_t word = 0;       // current word, consumed little-endian
    unsigned left = 0;       // bytes still unused in `word`
    std::set<uint64_t> algs; // open BCRYPT_ALG_HANDLEs (RNG)
    std::set<uint64_t> provs; // open HCRYPTPROVs
    uint64_t next_alg = 1, next_prov = 1;

    std::mutex mu;

    void Fill(uint8_t* p, size_t n) {
        std::lock_guard<std::mutex> lk(mu);
        if (!seed) {
            arc4random_buf(p, n);
            return;
        }
        while (n) {
            if (left == 0) {
                word = SplitMix64(stream);
                left = 8;
            }
            *p++ = static_cast<uint8_t>(word);
            word >>= 8;
            --left;
            --n;
        }
    }
};

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// NUL-terminated string at va, narrow or UTF-16 (ASCII range is enough for the ids compared here).
bool ReadName(X64HybridExecutor& e, uint64_t va, bool wide, std::string& out) {
    out.clear();
    for (size_t i = 0; i < 512; ++i) {
        uint16_t c = 0;
        if (wide) {
            if (!e.ReadMem(va + 2 * i, &c, 2)) return false;
        } else {
            uint8_t b = 0;
            if (!e.ReadMem(va + i, &b, 1)) return false;
            c = b;
        }
        if (c == 0) return true;
        out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return true; // overlong: compares unequal to every known id
}

// Fills [va, va + len) from the stream. False (an access violation in the real call) when any part is unmapped.
bool FillGuest(RandomState& st, X64HybridExecutor& e, uint64_t va, uint64_t len) {
    if (len == 0) return true;
    if (va == 0 || !e.Memory().IsMapped(va, static_cast<size_t>(len))) return false;
    std::vector<uint8_t> chunk(static_cast<size_t>(std::min<uint64_t>(len, 0x10000)));
    for (uint64_t done = 0; done < len;) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(chunk.size(), len - done));
        st.Fill(chunk.data(), n);
        if (!e.WriteMem(va + done, chunk.data(), n)) return false;
        done += n;
    }
    return true;
}

const char* const kRealCryptoAlgorithms[] = {
    "MD2", "MD4", "MD5", "SHA1", "SHA256", "SHA384", "SHA512", "AES", "DES", "DESX", "3DES", "3DES_112", "RC2", "RC4",
    "RSA", "DSA", "DH", "ECDH", "ECDSA", "ECDH_P256", "ECDH_P384", "ECDH_P521", "ECDSA_P256", "ECDSA_P384", "ECDSA_P521",
    "AES-CMAC", "AES-GMAC", "XTS-AES", "SP800_108_CTR_HMAC", "SP800_56A_CONCAT", "PBKDF2", "CAPI_KDF", "HKDF", "RSA_SIGN",
    "DSA", "ECDSA_ED25519", "ECDH_ED25519"};

const char* const kProviders[] = {"Microsoft Base Cryptographic Provider v1.0", "Microsoft Enhanced Cryptographic Provider v1.0",
                                  "Microsoft Strong Cryptographic Provider", "Microsoft Enhanced RSA and AES Cryptographic Provider",
                                  "Microsoft Enhanced RSA and AES Cryptographic Provider (Prototype)"};

} // namespace

X64RandomFill RegisterX64RandomShims(X64HybridExecutor& ex, std::optional<uint64_t> seed,
                                     std::function<void(X64HybridExecutor&, uint32_t)> set_errno) {
    using E = X64HybridExecutor;
    auto st = std::make_shared<RandomState>();
    st->seed = seed;
    st->stream = seed.value_or(0);

    auto ret = [](X64CpuState& cpu, uint64_t v) { cpu.gpr[X64CpuState::RAX] = v; };
    auto last_error = [](E& e, uint32_t err) { return e.WriteU32(e.Teb() + kTebLastError, err); };
    auto fail = [ret, last_error](X64CpuState& cpu, E& e, uint32_t err) {
        ret(cpu, 0);
        return last_error(e, err);
    };

    // BOOLEAN SystemFunction036(PVOID RandomBuffer, ULONG RandomBufferLength): ULONG length, unlike the SIZE_T of ProcessPrng.
    ex.RegisterImport("SystemFunction036", [st, ret](X64CpuState& cpu, E& e) {
        if (!FillGuest(*st, e, e.Arg(0), e.Arg(1) & 0xFFFFFFFFull)) return false;
        ret(cpu, 1);
        return true;
    });
    // BOOL ProcessPrng(PBYTE pbData, SIZE_T cbData): always TRUE.
    ex.RegisterImport("ProcessPrng", [st, ret](X64CpuState& cpu, E& e) {
        if (!FillGuest(*st, e, e.Arg(0), e.Arg(1))) return false;
        ret(cpu, 1);
        return true;
    });

    // NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE, PUCHAR pbBuffer, ULONG cbBuffer, ULONG dwFlags)
    ex.RegisterImport("BCryptGenRandom", [st, ret](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), buf = e.Arg(1);
        const uint64_t len = e.Arg(2) & 0xFFFFFFFFull;
        const uint32_t flags = static_cast<uint32_t>(e.Arg(3));
        auto status = [&](uint32_t s) { ret(cpu, s); return true; };
        if (flags & ~(kBcryptRngUseEntropyInBuffer | kBcryptUseSystemPreferredRng)) return status(kStatusInvalidParameter);
        if ((flags & kBcryptUseSystemPreferredRng) && (h != 0 || (flags & kBcryptRngUseEntropyInBuffer)))
            return status(kStatusInvalidParameter);
        if (h == 0 && !(flags & kBcryptUseSystemPreferredRng)) return status(kStatusInvalidParameter);
        if (h != 0 && !st->algs.count(h)) return status(kStatusInvalidHandle);
        if (buf == 0) return status(kStatusInvalidParameter);
        if (!FillGuest(*st, e, buf, len)) return false; // unmapped buffer: access violation
        return status(kStatusSuccess);
    });
    // NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE* phAlgorithm, LPCWSTR pszAlgId, LPCWSTR pszImplementation, ULONG dwFlags)
    ex.RegisterImport("BCryptOpenAlgorithmProvider", [st, ret](X64CpuState& cpu, E& e) {
        const uint64_t out = e.Arg(0), id = e.Arg(1), impl = e.Arg(2);
        const uint32_t flags = static_cast<uint32_t>(e.Arg(3));
        auto status = [&](uint32_t s) { ret(cpu, s); return true; };
        if (out == 0 || id == 0 || flags != 0) return status(kStatusInvalidParameter);
        std::string alg;
        if (!ReadName(e, id, true, alg)) return false;
        if (impl != 0) {
            std::string provider;
            if (!ReadName(e, impl, true, provider)) return false;
            if (Lower(provider) != "microsoft primitive provider") return status(kStatusNotFound);
        }
        if (Lower(alg) != "rng") {
            for (const char* known : kRealCryptoAlgorithms) {
                if (Lower(alg) == Lower(known)) {
                    return false; // ShimFailed on BCryptOpenAlgorithmProvider: real crypto is out of scope here
                }
            }
            return status(kStatusNotFound);
        }
        const uint64_t handle = kAlgHandleBase + 0x10 * st->next_alg++;
        if (!e.WriteU64(out, handle)) return false;
        st->algs.insert(handle);
        return status(kStatusSuccess);
    });
    // NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE, ULONG dwFlags)
    ex.RegisterImport("BCryptCloseAlgorithmProvider", [st, ret](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0);
        uint32_t s = kStatusSuccess;
        if (static_cast<uint32_t>(e.Arg(1)) != 0) s = kStatusInvalidParameter;
        else if (!st->algs.erase(h)) s = kStatusInvalidHandle;
        ret(cpu, s);
        return true;
    });

    // BOOL CryptAcquireContextA/W(HCRYPTPROV* phProv, LPCSTR szContainer, LPCSTR szProvider, DWORD dwProvType, DWORD dwFlags)
    auto acquire = [st, fail, ret](bool wide) {
        return [=](X64CpuState& cpu, E& e) {
            const uint64_t out = e.Arg(0), container = e.Arg(1), provider = e.Arg(2);
            const uint32_t type = static_cast<uint32_t>(e.Arg(3)), flags = static_cast<uint32_t>(e.Arg(4));
            if (out == 0) return fail(cpu, e, kErrorInvalidParameter);
            if (!e.WriteU64(out, 0)) return false;
            if (type != kProvRsaFull && type != kProvRsaAes) return fail(cpu, e, kNteBadProvType);
            if (provider != 0) {
                std::string name;
                if (!ReadName(e, provider, wide, name)) return false;
                bool known = false;
                for (const char* p : kProviders) known = known || Lower(name) == Lower(p);
                if (!known) return fail(cpu, e, kNteBadProvider);
            }
            if ((flags & kCryptVerifyContext) == kCryptVerifyContext) {
                // Ephemeral context: no container (NTE_BAD_FLAGS otherwise), only CRYPT_SILENT may accompany it.
                if (container != 0 || (flags & ~(kCryptVerifyContext | kCryptSilent)) != 0) return fail(cpu, e, kNteBadFlags);
                const uint64_t h = kProvHandleBase + 0x10 * st->next_prov++;
                st->provs.insert(h);
                ret(cpu, 1);
                return e.WriteU64(out, h);
            }
            // No persistent key store: the named / default container does not exist and cannot be created or deleted.
            return fail(cpu, e, (flags & (0x8 | 0x10)) ? kNtePerm : kNteBadKeyset);
        };
    };
    ex.RegisterImport("CryptAcquireContextA", acquire(false));
    ex.RegisterImport("CryptAcquireContextW", acquire(true));
    // BOOL CryptGenRandom(HCRYPTPROV, DWORD dwLen, BYTE* pbBuffer)
    ex.RegisterImport("CryptGenRandom", [st, fail, ret](X64CpuState& cpu, E& e) {
        if (!st->provs.count(e.Arg(0))) return fail(cpu, e, kNteBadUid);
        if (!FillGuest(*st, e, e.Arg(2), e.Arg(1) & 0xFFFFFFFFull)) return false;
        ret(cpu, 1);
        return true;
    });
    // BOOL CryptReleaseContext(HCRYPTPROV, DWORD dwFlags)
    ex.RegisterImport("CryptReleaseContext", [st, fail, ret](X64CpuState& cpu, E& e) {
        if (!st->provs.count(e.Arg(0))) return fail(cpu, e, kNteBadUid);
        if (static_cast<uint32_t>(e.Arg(1)) != 0) return fail(cpu, e, kNteBadFlags);
        st->provs.erase(e.Arg(0));
        ret(cpu, 1);
        return true;
    });

    // errno_t rand_s(unsigned int* randomValue)
    ex.RegisterImport("rand_s", [st, ret, set_errno](X64CpuState& cpu, E& e) {
        const uint64_t out = e.Arg(0);
        if (out == 0) {
            if (set_errno) set_errno(e, kEinval);
            ret(cpu, kEinval);
            return true;
        }
        uint32_t v = 0;
        st->Fill(reinterpret_cast<uint8_t*>(&v), 4);
        ret(cpu, 0);
        return e.WriteU32(out, v);
    });

    // msvcp140!?_Random_device@std@@YAIXZ: unsigned int std::_Random_device(void), what std::random_device calls
    // (one fresh 32-bit value per call, from the same stream as rand_s; the real one is rand_s too).
    ex.RegisterImport("?_Random_device@std@@YAIXZ", [st, ret](X64CpuState& cpu, E&) {
        uint32_t v = 0;
        st->Fill(reinterpret_cast<uint8_t*>(&v), 4);
        ret(cpu, v);
        return true;
    });
    return [st](uint8_t* p, size_t n) { st->Fill(p, n); };
}

const char* const* X64RandomExports(const char* module) {
    static const char* const kCryptbase[] = {"SystemFunction036", nullptr};
    static const char* const kAdvapi[] = {"SystemFunction036", "CryptAcquireContextA", "CryptAcquireContextW", "CryptGenRandom",
                                          "CryptReleaseContext", nullptr};
    static const char* const kBcrypt[] = {"BCryptGenRandom", "BCryptOpenAlgorithmProvider", "BCryptCloseAlgorithmProvider", nullptr};
    static const char* const kPrimitives[] = {"ProcessPrng", nullptr};
    static const char* const kUcrt[] = {"rand_s", nullptr};
    const std::string m = module;
    if (m == "cryptbase.dll") return kCryptbase;
    if (m == "advapi32.dll") return kAdvapi;
    if (m == "bcrypt.dll") return kBcrypt;
    if (m == "bcryptprimitives.dll") return kPrimitives;
    if (m == "ucrtbase.dll") return kUcrt;
    return nullptr;
}

} // namespace macky
