// bcrypt.dll (CNG) shims over CommonCrypto (see the header).

#include "macky/x64_recomp/x64_shims_bcrypt.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#pragma clang diagnostic ignored "-Wdeprecated-declarations" // CC_MD5 / CC_SHA1: CNG still offers them

namespace macky {

namespace {

using namespace bcrypt;
using E = X64HybridExecutor;

constexpr uint64_t kAlgBase = 0x0000524E47000000ull; // same base as the former x64_random.cpp handles
constexpr uint64_t kHashBase = 0x0000424341000000ull;
constexpr uint64_t kKeyBase = 0x00004B4559000000ull;

enum class Alg { Rng, Md5, Sha1, Sha256, Sha384, Sha512, Aes, EcdsaP256, EcdsaP384, EcdsaP521 };
enum class Mode { Cbc, Ecb, Gcm };

bool IsHash(Alg a) { return a >= Alg::Md5 && a <= Alg::Sha512; }
bool IsEcdsa(Alg a) { return a == Alg::EcdsaP256 || a == Alg::EcdsaP384 || a == Alg::EcdsaP521; }

uint32_t EcdsaBits(Alg a) { return a == Alg::EcdsaP256 ? 256u : a == Alg::EcdsaP384 ? 384u : a == Alg::EcdsaP521 ? 521u : 0u; }
uint32_t EcdsaCoord(Alg a) { return a == Alg::EcdsaP256 ? 32u : a == Alg::EcdsaP384 ? 48u : a == Alg::EcdsaP521 ? 66u : 0u; }
uint32_t EcdsaPubMagic(Alg a) { return a == Alg::EcdsaP256 ? 0x31534345u : a == Alg::EcdsaP384 ? 0x33534345u : 0x35534345u; }
uint32_t EcdsaPrivMagic(Alg a) { return a == Alg::EcdsaP256 ? 0x32534345u : a == Alg::EcdsaP384 ? 0x34534345u : 0x36534345u; }
constexpr uint32_t kStatusInvalidSignature = 0xC000A000u;

uint32_t DigestLen(Alg a) {
    switch (a) {
        case Alg::Md5: return 16;
        case Alg::Sha1: return 20;
        case Alg::Sha256: return 32;
        case Alg::Sha384: return 48;
        case Alg::Sha512: return 64;
        default: return 0;
    }
}
uint32_t HashBlockLen(Alg a) { return (a == Alg::Sha384 || a == Alg::Sha512) ? 128 : 64; }
CCHmacAlgorithm HmacAlg(Alg a) {
    switch (a) {
        case Alg::Md5: return kCCHmacAlgMD5;
        case Alg::Sha1: return kCCHmacAlgSHA1;
        case Alg::Sha256: return kCCHmacAlgSHA256;
        case Alg::Sha384: return kCCHmacAlgSHA384;
        default: return kCCHmacAlgSHA512;
    }
}
const char16_t* AlgName(Alg a) {
    switch (a) {
        case Alg::Rng: return u"RNG";
        case Alg::Md5: return u"MD5";
        case Alg::Sha1: return u"SHA1";
        case Alg::Sha256: return u"SHA256";
        case Alg::Sha384: return u"SHA384";
        case Alg::Sha512: return u"SHA512";
        case Alg::Aes: return u"AES";
        case Alg::EcdsaP256: return u"ECDSA_P256";
        case Alg::EcdsaP384: return u"ECDSA_P384";
        default: return u"ECDSA_P521";
    }
}
const char16_t* ModeName(Mode m) {
    return m == Mode::Cbc ? u"ChainingModeCBC" : m == Mode::Ecb ? u"ChainingModeECB" : u"ChainingModeGCM";
}

struct AlgObj {
    Alg alg;
    bool hmac = false;
    Mode mode = Mode::Cbc;
};

struct HashObj {
    Alg alg = Alg::Sha256;
    bool hmac = false;
    bool reusable = false;
    bool finished = false;
    std::vector<uint8_t> secret;
    CC_MD5_CTX md5;
    CC_SHA1_CTX sha1;
    CC_SHA256_CTX s256;
    CC_SHA512_CTX s512; // SHA-384 and SHA-512
    CCHmacContext hm;

    void Init() {
        finished = false;
        if (hmac) {
            CCHmacInit(&hm, HmacAlg(alg), secret.data(), secret.size());
            return;
        }
        switch (alg) {
            case Alg::Md5: CC_MD5_Init(&md5); break;
            case Alg::Sha1: CC_SHA1_Init(&sha1); break;
            case Alg::Sha256: CC_SHA256_Init(&s256); break;
            case Alg::Sha384: CC_SHA384_Init(&s512); break;
            default: CC_SHA512_Init(&s512); break;
        }
    }
    void Update(const uint8_t* p, size_t n) {
        if (hmac) { CCHmacUpdate(&hm, p, n); return; }
        while (n) { // CC_LONG is 32-bit
            const CC_LONG c = static_cast<CC_LONG>(std::min<size_t>(n, 0x40000000));
            switch (alg) {
                case Alg::Md5: CC_MD5_Update(&md5, p, c); break;
                case Alg::Sha1: CC_SHA1_Update(&sha1, p, c); break;
                case Alg::Sha256: CC_SHA256_Update(&s256, p, c); break;
                case Alg::Sha384: CC_SHA384_Update(&s512, p, c); break;
                default: CC_SHA512_Update(&s512, p, c); break;
            }
            p += c;
            n -= c;
        }
    }
    void Final(uint8_t* out) {
        if (hmac) { CCHmacFinal(&hm, out); return; }
        switch (alg) {
            case Alg::Md5: CC_MD5_Final(out, &md5); break;
            case Alg::Sha1: CC_SHA1_Final(out, &sha1); break;
            case Alg::Sha256: CC_SHA256_Final(out, &s256); break;
            case Alg::Sha384: CC_SHA384_Final(out, &s512); break;
            default: CC_SHA512_Final(out, &s512); break;
        }
    }
};

struct KeyObj {
    Alg alg = Alg::Aes;
    Mode mode = Mode::Cbc;
    std::vector<uint8_t> key;
    SecKeyRef sec_key = nullptr;
    bool finalized = true;
    bool is_private = false;
    uint32_t bit_len = 0;
    KeyObj() = default;
    KeyObj(const KeyObj&) = delete;
    KeyObj& operator=(const KeyObj&) = delete;
    ~KeyObj() { if (sec_key) CFRelease(sec_key); }
};

bool DerToP1363(const uint8_t* d, size_t n, size_t coord, std::vector<uint8_t>& out) {
    size_t pos = 0;
    auto read_len = [&](size_t& len) -> bool {
        if (pos >= n) return false;
        const uint8_t b = d[pos++];
        if (!(b & 0x80)) { len = b; return pos + len <= n; }
        const size_t cnt = b & 0x7F;
        if (cnt == 0 || cnt > 2 || pos + cnt > n) return false;
        len = 0;
        for (size_t i = 0; i < cnt; ++i) len = (len << 8) | d[pos++];
        return pos + len <= n;
    };
    size_t seq_len = 0;
    if (pos >= n || d[pos++] != 0x30 || !read_len(seq_len)) return false;
    out.assign(coord * 2, 0);
    for (int part = 0; part < 2; ++part) {
        size_t ilen = 0;
        if (pos >= n || d[pos++] != 0x02 || !read_len(ilen)) return false;
        const uint8_t* p = d + pos;
        pos += ilen;
        while (ilen > 0 && *p == 0) { ++p; --ilen; }
        if (ilen > coord) return false;
        std::memcpy(out.data() + part * coord + (coord - ilen), p, ilen);
    }
    return true;
}

void P1363ToDer(const uint8_t* sig, size_t coord, std::vector<uint8_t>& out) {
    auto enc_int = [](const uint8_t* p, size_t n, std::vector<uint8_t>& dst) {
        while (n > 1 && *p == 0) { ++p; --n; }
        const bool pad = (p[0] & 0x80) != 0;
        dst.push_back(0x02);
        dst.push_back(static_cast<uint8_t>(n + (pad ? 1 : 0)));
        if (pad) dst.push_back(0x00);
        dst.insert(dst.end(), p, p + n);
    };
    std::vector<uint8_t> body;
    enc_int(sig, coord, body);
    enc_int(sig + coord, coord, body);
    out.clear();
    out.push_back(0x30);
    if (body.size() < 128) {
        out.push_back(static_cast<uint8_t>(body.size()));
    } else {
        out.push_back(0x81);
        out.push_back(static_cast<uint8_t>(body.size()));
    }
    out.insert(out.end(), body.begin(), body.end());
}

SecKeyRef MakeEcSecKey(const std::vector<uint8_t>& x963, uint32_t bits, bool is_priv) {
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, x963.data(), static_cast<CFIndex>(x963.size()));
    if (!data) return nullptr;
    int b = static_cast<int>(bits);
    CFNumberRef sz = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &b);
    const void* keys[3] = {kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits};
    const void* vals[3] = {kSecAttrKeyTypeECSECPrimeRandom, is_priv ? kSecAttrKeyClassPrivate : kSecAttrKeyClassPublic, sz};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    SecKeyRef k = SecKeyCreateWithData(data, attrs, nullptr);
    CFRelease(attrs);
    CFRelease(sz);
    CFRelease(data);
    return k;
}

// ---- AES-GCM on top of AES-ECB (CommonCrypto's GCM entry points are SPI) ----

bool AesBlock(const std::vector<uint8_t>& key, const uint8_t in[16], uint8_t out[16]) {
    size_t moved = 0;
    return CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode, key.data(), key.size(), nullptr, in, 16, out, 16, &moved) ==
               kCCSuccess &&
           moved == 16;
}

void GfMul(uint8_t x[16], const uint8_t h[16]) { // x = x * h in GF(2^128), GCM bit order
    uint8_t z[16] = {}, v[16];
    std::memcpy(v, h, 16);
    for (int i = 0; i < 128; ++i) {
        if ((x[i / 8] >> (7 - i % 8)) & 1)
            for (int j = 0; j < 16; ++j) z[j] ^= v[j];
        const bool lsb = v[15] & 1;
        for (int j = 15; j > 0; --j) v[j] = static_cast<uint8_t>((v[j] >> 1) | (v[j - 1] << 7));
        v[0] >>= 1;
        if (lsb) v[0] ^= 0xE1;
    }
    std::memcpy(x, z, 16);
}

void GhashUpdate(uint8_t y[16], const uint8_t h[16], const uint8_t* p, size_t n) { // zero-padded last block
    while (n) {
        const size_t c = std::min<size_t>(16, n);
        for (size_t i = 0; i < c; ++i) y[i] ^= p[i];
        GfMul(y, h);
        p += c;
        n -= c;
    }
}

// Computes the keystream-xored data and the full 16-byte tag. `ct_in_is_input`: true when `in` is the ciphertext (decrypt).
bool GcmRun(const std::vector<uint8_t>& key, const uint8_t* nonce, size_t nlen, const uint8_t* aad, size_t alen, const uint8_t* in,
            size_t n, bool decrypt, uint8_t* out, uint8_t tag[16]) {
    uint8_t h[16] = {}, zero[16] = {}, j0[16] = {};
    if (!AesBlock(key, zero, h)) return false;
    if (nlen == 12) {
        std::memcpy(j0, nonce, 12);
        j0[15] = 1;
    } else {
        GhashUpdate(j0, h, nonce, nlen);
        uint8_t len[16] = {};
        const uint64_t bits = static_cast<uint64_t>(nlen) * 8;
        for (int i = 0; i < 8; ++i) len[15 - i] = static_cast<uint8_t>(bits >> (8 * i));
        GhashUpdate(j0, h, len, 16);
    }
    uint8_t y[16] = {};
    GhashUpdate(y, h, aad, alen);
    uint8_t ctr[16], ks[16];
    std::memcpy(ctr, j0, 16);
    for (size_t off = 0; off < n; off += 16) {
        for (int i = 15; i >= 12; --i) if (++ctr[i] != 0) break; // inc32
        if (!AesBlock(key, ctr, ks)) return false;
        const size_t c = std::min<size_t>(16, n - off);
        uint8_t blk[16] = {};
        std::memcpy(blk, in + off, c);
        for (size_t i = 0; i < c; ++i) out[off + i] = static_cast<uint8_t>(in[off + i] ^ ks[i]);
        // GHASH always runs over the ciphertext
        if (decrypt) { for (size_t i = c; i < 16; ++i) blk[i] = 0; }
        else { std::memcpy(blk, out + off, c); for (size_t i = c; i < 16; ++i) blk[i] = 0; }
        for (int i = 0; i < 16; ++i) y[i] ^= blk[i];
        GfMul(y, h);
    }
    uint8_t len[16] = {};
    const uint64_t abits = static_cast<uint64_t>(alen) * 8, cbits = static_cast<uint64_t>(n) * 8;
    for (int i = 0; i < 8; ++i) {
        len[7 - i] = static_cast<uint8_t>(abits >> (8 * i));
        len[15 - i] = static_cast<uint8_t>(cbits >> (8 * i));
    }
    for (int i = 0; i < 16; ++i) y[i] ^= len[i];
    GfMul(y, h);
    uint8_t ej0[16];
    if (!AesBlock(key, j0, ej0)) return false;
    for (int i = 0; i < 16; ++i) tag[i] = static_cast<uint8_t>(y[i] ^ ej0[i]);
    return true;
}

struct BcryptState {
    std::mutex mu;
    std::map<uint64_t, AlgObj> algs;
    std::map<uint64_t, std::shared_ptr<HashObj>> hashes;
    std::map<uint64_t, std::shared_ptr<KeyObj>> keys;
    uint64_t next_alg = 1, next_hash = 1, next_key = 1;
    std::set<std::string> traced;
    X64RandomFill fill;
};

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ReadWide(E& e, uint64_t va, std::string& out) {
    out.clear();
    for (size_t i = 0; i < 512; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2)) return false;
        if (c == 0) return true;
        out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return true;
}

bool ReadBytes(E& e, uint64_t va, uint64_t n, std::vector<uint8_t>& out) {
    out.assign(static_cast<size_t>(n), 0);
    if (n == 0) return true;
    if (va == 0) return false;
    return e.ReadMem(va, out.data(), static_cast<size_t>(n));
}

const char* const* ExportList() {
    static const char* const kList[] = {
        "BCryptGenRandom", "BCryptOpenAlgorithmProvider", "BCryptCloseAlgorithmProvider", "BCryptGetProperty", "BCryptSetProperty",
        "BCryptCreateHash", "BCryptHashData", "BCryptFinishHash", "BCryptDuplicateHash", "BCryptDestroyHash", "BCryptHash",
        "BCryptDeriveKeyPBKDF2", "BCryptGenerateSymmetricKey", "BCryptImportKey", "BCryptExportKey", "BCryptDestroyKey",
        "BCryptEncrypt", "BCryptDecrypt", "BCryptGenerateKeyPair", "BCryptFinalizeKeyPair", "BCryptImportKeyPair",
        "BCryptSignHash", "BCryptVerifySignature", nullptr};
    return kList;
}

} // namespace

const char* const* X64BcryptExports(const char* module) { return std::string(module) == "bcrypt.dll" ? ExportList() : nullptr; }

void RegisterX64BcryptShims(X64HybridExecutor& ex, X64RandomFill fill) {
    auto st = std::make_shared<BcryptState>();
    st->fill = fill ? std::move(fill) : X64RandomFill([](uint8_t* p, size_t n) { arc4random_buf(p, n); });

    auto ret = [](X64CpuState& cpu, uint64_t v) { cpu.gpr[X64CpuState::RAX] = v; };
    auto u32 = [](E& e, int i) { return static_cast<uint32_t>(e.Arg(i)); };
    // Every handler returns an NTSTATUS in RAX and `true` (the run continues); `false` = access violation / ShimFailed.
#define BC_STATUS(s) do { ret(cpu, (s)); return true; } while (0)

    // ---- RNG (moved from x64_random.cpp, same semantics) ----
    // NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE, PUCHAR pbBuffer, ULONG cbBuffer, ULONG dwFlags)
    ex.RegisterImport("BCryptGenRandom", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), buf = e.Arg(1);
        const uint64_t len = e.Arg(2) & 0xFFFFFFFFull;
        const uint32_t flags = u32(e, 3);
        if (flags & ~(0x1u | 0x2u)) BC_STATUS(kStatusInvalidParameter);
        if ((flags & 0x2) && (h != 0 || (flags & 0x1))) BC_STATUS(kStatusInvalidParameter);
        if (h == 0 && !(flags & 0x2)) BC_STATUS(kStatusInvalidParameter);
        if (h != 0) {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->algs.find(h);
            if (it == st->algs.end() || it->second.alg != Alg::Rng) BC_STATUS(kStatusInvalidHandle);
        }
        if (buf == 0) BC_STATUS(kStatusInvalidParameter);
        if (len != 0) {
            if (!e.Memory().IsMapped(buf, static_cast<size_t>(len))) return false;
            std::vector<uint8_t> chunk(static_cast<size_t>(std::min<uint64_t>(len, 0x10000)));
            for (uint64_t done = 0; done < len;) {
                const size_t n = static_cast<size_t>(std::min<uint64_t>(chunk.size(), len - done));
                st->fill(chunk.data(), n);
                if (!e.WriteMem(buf + done, chunk.data(), n)) return false;
                done += n;
            }
        }
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE* phAlgorithm, LPCWSTR pszAlgId, LPCWSTR pszImplementation, ULONG dwFlags)
    ex.RegisterImport("BCryptOpenAlgorithmProvider", [=](X64CpuState& cpu, E& e) {
        const uint64_t out = e.Arg(0), id = e.Arg(1), impl = e.Arg(2);
        const uint32_t flags = u32(e, 3);
        if (out == 0 || id == 0) BC_STATUS(kStatusInvalidParameter);
        std::string name;
        if (!ReadWide(e, id, name)) return false;
        if (impl != 0) {
            std::string provider;
            if (!ReadWide(e, impl, provider)) return false;
            if (Lower(provider) != "microsoft primitive provider") BC_STATUS(kStatusNotFound);
        }
        const std::string n = Lower(name);
        AlgObj a;
        if (n == "rng") a.alg = Alg::Rng;
        else if (n == "md5") a.alg = Alg::Md5;
        else if (n == "sha1") a.alg = Alg::Sha1;
        else if (n == "sha256") a.alg = Alg::Sha256;
        else if (n == "sha384") a.alg = Alg::Sha384;
        else if (n == "sha512") a.alg = Alg::Sha512;
        else if (n == "aes") a.alg = Alg::Aes;
        else if (n == "ecdsa_p256") a.alg = Alg::EcdsaP256;
        else if (n == "ecdsa_p384") a.alg = Alg::EcdsaP384;
        else if (n == "ecdsa_p521") a.alg = Alg::EcdsaP521;
        else {
            static const char* const kReal[] = {"md2", "md4", "des", "desx", "3des", "3des_112", "rc2", "rc4", "rsa", "dsa", "dh",
                                                "ecdh", "ecdsa", "ecdh_p256", "ecdh_p384", "ecdh_p521",
                                                "aes-cmac", "aes-gmac", "xts-aes", "sp800_108_ctr_hmac",
                                                "sp800_56a_concat", "pbkdf2", "capi_kdf", "hkdf", "rsa_sign", "ecdsa_ed25519",
                                                "ecdh_ed25519"};
            for (const char* k : kReal)
                if (n == k) {
                    std::fprintf(stderr, "[bcrypt] BCryptOpenAlgorithmProvider(%s): real CNG algorithm not implemented\n", name.c_str());
                    return false; // ShimFailed: do not invent a handle
                }
            BC_STATUS(kStatusNotFound);
        }
        const uint32_t allowed = a.alg == Alg::Rng ? 0u : IsHash(a.alg) ? (0x1u | kAlgHandleHmacFlag) : 0x1u;
        if (flags & ~allowed) BC_STATUS(kStatusInvalidParameter);
        a.hmac = (flags & kAlgHandleHmacFlag) != 0;
        uint64_t handle;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            handle = kAlgBase + 0x10 * st->next_alg++;
            if (st->traced.insert(n + (a.hmac ? "/hmac" : "")).second)
                std::fprintf(stderr, "[bcrypt] BCryptOpenAlgorithmProvider(%s%s)\n", name.c_str(), a.hmac ? ", HMAC" : "");
        }
        if (!e.WriteU64(out, handle)) return false;
        std::lock_guard<std::mutex> lk(st->mu);
        st->algs[handle] = a;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE, ULONG dwFlags)
    ex.RegisterImport("BCryptCloseAlgorithmProvider", [=](X64CpuState& cpu, E& e) {
        if (u32(e, 1) != 0) BC_STATUS(kStatusInvalidParameter);
        std::lock_guard<std::mutex> lk(st->mu);
        BC_STATUS(st->algs.erase(e.Arg(0)) ? kStatusSuccess : kStatusInvalidHandle);
    });

    // ---- properties ----
    // NTSTATUS BCryptGetProperty(BCRYPT_HANDLE, LPCWSTR pszProperty, PUCHAR pbOutput, ULONG cbOutput, ULONG* pcbResult, ULONG dwFlags)
    ex.RegisterImport("BCryptGetProperty", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), prop_va = e.Arg(1), pb = e.Arg(2), pcb = e.Arg(4);
        const uint32_t cb = u32(e, 3), flags = u32(e, 5);
        if (prop_va == 0 || pcb == 0 || flags != 0) BC_STATUS(kStatusInvalidParameter);
        std::string prop;
        if (!ReadWide(e, prop_va, prop)) return false;
        Alg alg;
        Mode mode = Mode::Cbc;
        bool is_key = false;
        size_t key_bits = 0;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (auto a = st->algs.find(h); a != st->algs.end()) { alg = a->second.alg; mode = a->second.mode; }
            else if (auto hh = st->hashes.find(h); hh != st->hashes.end()) alg = hh->second->alg;
            else if (auto k = st->keys.find(h); k != st->keys.end()) {
                alg = k->second->alg;
                mode = k->second->mode;
                is_key = true;
                key_bits = IsEcdsa(alg) ? k->second->bit_len : k->second->key.size() * 8;
            } else BC_STATUS(kStatusInvalidHandle);
        }
        std::vector<uint8_t> v;
        auto put32 = [&](uint32_t x) { v.resize(4); std::memcpy(v.data(), &x, 4); };
        const std::string p = prop;
        if (p == "ObjectLength") {
            if (alg == Alg::Rng) BC_STATUS(kStatusNotSupported);
            put32(alg == Alg::Aes ? 654 : IsHash(alg) ? (HashBlockLen(alg) == 128 ? 0x1B8 : 0x120) : 0);
        } else if (p == "HashDigestLength" || p == "HashLength") {
            if (!IsHash(alg)) BC_STATUS(kStatusNotSupported);
            put32(DigestLen(alg));
        } else if (p == "HashBlockLength") {
            if (!IsHash(alg)) BC_STATUS(kStatusNotSupported);
            put32(HashBlockLen(alg));
        } else if (p == "BlockLength") {
            if (alg == Alg::Aes) put32(16);
            else if (IsHash(alg)) put32(HashBlockLen(alg));
            else BC_STATUS(kStatusNotSupported);
        } else if (p == "ChainingMode") {
            if (alg != Alg::Aes) BC_STATUS(kStatusNotSupported);
            const char16_t* s = ModeName(mode);
            const size_t len = std::char_traits<char16_t>::length(s) + 1;
            v.resize(len * 2);
            std::memcpy(v.data(), s, len * 2);
        } else if (p == "AlgorithmName") {
            const char16_t* s = AlgName(alg);
            const size_t len = std::char_traits<char16_t>::length(s) + 1;
            v.resize(len * 2);
            std::memcpy(v.data(), s, len * 2);
        } else if (p == "KeyLengths") {
            if (is_key) BC_STATUS(kStatusNotSupported);
            uint32_t s[3] = {128, 256, 64};
            if (IsEcdsa(alg)) { s[0] = s[1] = EcdsaBits(alg); s[2] = 0; }
            else if (alg != Alg::Aes) BC_STATUS(kStatusNotSupported);
            v.resize(12);
            std::memcpy(v.data(), s, 12);
        } else if (p == "KeyLength" || p == "KeyStrength") {
            if (is_key) put32(static_cast<uint32_t>(key_bits));
            else if (IsEcdsa(alg)) put32(EcdsaBits(alg));
            else BC_STATUS(kStatusNotSupported);
        } else if (p == "SignatureLength") {
            if (!IsEcdsa(alg)) BC_STATUS(kStatusNotSupported);
            put32(EcdsaCoord(alg) * 2);
        } else if (p == "AuthTagLength") {
            if (alg != Alg::Aes) BC_STATUS(kStatusNotSupported);
            const uint32_t s[3] = {12, 16, 1}; // BCRYPT_AUTH_TAG_LENGTHS_STRUCT {min, max, increment} for GCM
            v.resize(12);
            std::memcpy(v.data(), s, 12);
        } else {
            BC_STATUS(kStatusNotSupported);
        }
        if (!e.WriteU32(pcb, static_cast<uint32_t>(v.size()))) return false;
        if (pb == 0) BC_STATUS(kStatusSuccess);
        if (cb < v.size()) BC_STATUS(kStatusBufferTooSmall);
        if (!e.WriteMem(pb, v.data(), v.size())) return false;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptSetProperty(BCRYPT_HANDLE, LPCWSTR pszProperty, PUCHAR pbInput, ULONG cbInput, ULONG dwFlags)
    ex.RegisterImport("BCryptSetProperty", [=](X64CpuState& cpu, E& e) {
        const uint64_t h = e.Arg(0), prop_va = e.Arg(1), pb = e.Arg(2);
        const uint32_t cb = u32(e, 3), flags = u32(e, 4);
        if (prop_va == 0 || pb == 0 || flags != 0) BC_STATUS(kStatusInvalidParameter);
        std::string prop, value;
        if (!ReadWide(e, prop_va, prop)) return false;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (!st->algs.count(h) && !st->keys.count(h) && !st->hashes.count(h)) BC_STATUS(kStatusInvalidHandle);
        }
        if (prop != "ChainingMode") BC_STATUS(kStatusNotSupported);
        std::vector<uint8_t> raw;
        if (cb < 2 || cb > 256 || !ReadBytes(e, pb, cb, raw)) BC_STATUS(kStatusInvalidParameter);
        for (size_t i = 0; i + 1 < raw.size(); i += 2) {
            const uint16_t c = static_cast<uint16_t>(raw[i] | (raw[i + 1] << 8));
            if (c == 0) break;
            value.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        }
        Mode m;
        if (value == "ChainingModeCBC") m = Mode::Cbc;
        else if (value == "ChainingModeECB") m = Mode::Ecb;
        else if (value == "ChainingModeGCM") m = Mode::Gcm;
        else BC_STATUS(kStatusNotSupported); // CFB / CCM: not implemented
        std::lock_guard<std::mutex> lk(st->mu);
        if (auto a = st->algs.find(h); a != st->algs.end()) {
            if (a->second.alg != Alg::Aes) BC_STATUS(kStatusNotSupported);
            a->second.mode = m;
        } else if (auto k = st->keys.find(h); k != st->keys.end()) {
            k->second->mode = m;
        } else {
            BC_STATUS(kStatusNotSupported);
        }
        BC_STATUS(kStatusSuccess);
    });

    // ---- hashing ----
    // NTSTATUS BCryptCreateHash(hAlg, BCRYPT_HASH_HANDLE* phHash, PUCHAR pbHashObject, ULONG cbHashObject, PUCHAR pbSecret, ULONG cbSecret, ULONG dwFlags)
    ex.RegisterImport("BCryptCreateHash", [=](X64CpuState& cpu, E& e) {
        const uint64_t ha = e.Arg(0), out = e.Arg(1), secret = e.Arg(4);
        const uint32_t cb_secret = u32(e, 5), flags = u32(e, 6);
        if (out == 0 || (flags & ~kHashReusableFlag)) BC_STATUS(kStatusInvalidParameter);
        AlgObj a;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->algs.find(ha);
            if (it == st->algs.end()) BC_STATUS(kStatusInvalidHandle);
            a = it->second;
        }
        if (!IsHash(a.alg)) BC_STATUS(kStatusNotSupported);
        auto h = std::make_shared<HashObj>();
        h->alg = a.alg;
        h->hmac = a.hmac;
        h->reusable = (flags & kHashReusableFlag) != 0;
        if (a.hmac && cb_secret != 0 && !ReadBytes(e, secret, cb_secret, h->secret)) BC_STATUS(kStatusInvalidParameter);
        h->Init();
        uint64_t handle;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            handle = kHashBase + 0x10 * st->next_hash++;
            st->hashes[handle] = h;
        }
        if (!e.WriteU64(out, handle)) return false;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptHashData(hHash, PUCHAR pbInput, ULONG cbInput, ULONG dwFlags)
    ex.RegisterImport("BCryptHashData", [=](X64CpuState& cpu, E& e) {
        std::shared_ptr<HashObj> h;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->hashes.find(e.Arg(0));
            if (it == st->hashes.end()) BC_STATUS(kStatusInvalidHandle);
            h = it->second;
        }
        const uint64_t n = e.Arg(2) & 0xFFFFFFFFull;
        if (u32(e, 3) != 0 || (n != 0 && e.Arg(1) == 0) || h->finished) BC_STATUS(kStatusInvalidParameter);
        std::vector<uint8_t> data;
        if (!ReadBytes(e, e.Arg(1), n, data)) return false;
        h->Update(data.data(), data.size());
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptFinishHash(hHash, PUCHAR pbOutput, ULONG cbOutput, ULONG dwFlags)
    ex.RegisterImport("BCryptFinishHash", [=](X64CpuState& cpu, E& e) {
        std::shared_ptr<HashObj> h;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->hashes.find(e.Arg(0));
            if (it == st->hashes.end()) BC_STATUS(kStatusInvalidHandle);
            h = it->second;
        }
        if (u32(e, 3) != 0 || e.Arg(1) == 0 || u32(e, 2) != DigestLen(h->alg) || h->finished) BC_STATUS(kStatusInvalidParameter);
        uint8_t digest[64];
        h->Final(digest);
        if (!e.WriteMem(e.Arg(1), digest, DigestLen(h->alg))) return false;
        if (h->reusable) h->Init();
        else h->finished = true;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptDuplicateHash(hHash, BCRYPT_HASH_HANDLE* phNewHash, PUCHAR pbHashObject, ULONG cbHashObject, ULONG dwFlags)
    ex.RegisterImport("BCryptDuplicateHash", [=](X64CpuState& cpu, E& e) {
        const uint64_t out = e.Arg(1);
        if (out == 0 || u32(e, 4) != 0) BC_STATUS(kStatusInvalidParameter);
        std::shared_ptr<HashObj> copy;
        uint64_t handle;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->hashes.find(e.Arg(0));
            if (it == st->hashes.end()) BC_STATUS(kStatusInvalidHandle);
            copy = std::make_shared<HashObj>(*it->second);
            handle = kHashBase + 0x10 * st->next_hash++;
            st->hashes[handle] = copy;
        }
        if (!e.WriteU64(out, handle)) return false;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptDestroyHash(hHash)
    ex.RegisterImport("BCryptDestroyHash", [=](X64CpuState& cpu, E& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        BC_STATUS(st->hashes.erase(e.Arg(0)) ? kStatusSuccess : kStatusInvalidHandle);
    });

    // NTSTATUS BCryptHash(hAlg, PUCHAR pbSecret, ULONG cbSecret, PUCHAR pbInput, ULONG cbInput, PUCHAR pbOutput, ULONG cbOutput)
    ex.RegisterImport("BCryptHash", [=](X64CpuState& cpu, E& e) {
        AlgObj a;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->algs.find(e.Arg(0));
            if (it == st->algs.end()) BC_STATUS(kStatusInvalidHandle);
            a = it->second;
        }
        if (!IsHash(a.alg)) BC_STATUS(kStatusNotSupported);
        const uint64_t cbs = e.Arg(2) & 0xFFFFFFFFull, cbi = e.Arg(4) & 0xFFFFFFFFull;
        if (e.Arg(5) == 0 || u32(e, 6) != DigestLen(a.alg) || (cbi != 0 && e.Arg(3) == 0)) BC_STATUS(kStatusInvalidParameter);
        HashObj h;
        h.alg = a.alg;
        h.hmac = a.hmac;
        std::vector<uint8_t> in;
        if (a.hmac && !ReadBytes(e, e.Arg(1), cbs, h.secret)) BC_STATUS(kStatusInvalidParameter);
        if (!ReadBytes(e, e.Arg(3), cbi, in)) return false;
        h.Init();
        h.Update(in.data(), in.size());
        uint8_t digest[64];
        h.Final(digest);
        if (!e.WriteMem(e.Arg(5), digest, DigestLen(a.alg))) return false;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptDeriveKeyPBKDF2(hPrf, PUCHAR pbPassword, ULONG cbPassword, PUCHAR pbSalt, ULONG cbSalt, ULONGLONG cIterations,
    //                                PUCHAR pbDerivedKey, ULONG cbDerivedKey, ULONG dwFlags)
    ex.RegisterImport("BCryptDeriveKeyPBKDF2", [=](X64CpuState& cpu, E& e) {
        AlgObj a;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->algs.find(e.Arg(0));
            if (it == st->algs.end()) BC_STATUS(kStatusInvalidHandle);
            a = it->second;
        }
        const uint64_t iters = e.Arg(5), cbk = e.Arg(7) & 0xFFFFFFFFull;
        if (!IsHash(a.alg) || !a.hmac || a.alg == Alg::Md5 || u32(e, 8) != 0 || iters == 0 || iters > 0xFFFFFFFFull ||
            e.Arg(6) == 0 || cbk == 0)
            BC_STATUS(kStatusInvalidParameter);
        std::vector<uint8_t> pw, salt, dk(static_cast<size_t>(cbk));
        if (!ReadBytes(e, e.Arg(1), e.Arg(2) & 0xFFFFFFFFull, pw) || !ReadBytes(e, e.Arg(3), e.Arg(4) & 0xFFFFFFFFull, salt)) return false;
        CCPseudoRandomAlgorithm prf = a.alg == Alg::Sha1 ? kCCPRFHmacAlgSHA1
                                    : a.alg == Alg::Sha256 ? kCCPRFHmacAlgSHA256
                                    : a.alg == Alg::Sha384 ? kCCPRFHmacAlgSHA384 : kCCPRFHmacAlgSHA512;
        static const uint8_t kEmpty = 0;
        if (CCKeyDerivationPBKDF(kCCPBKDF2, reinterpret_cast<const char*>(pw.empty() ? &kEmpty : pw.data()), pw.size(),
                                 salt.empty() ? &kEmpty : salt.data(), salt.size(), prf, static_cast<unsigned>(iters), dk.data(),
                                 dk.size()) != kCCSuccess)
            BC_STATUS(kStatusInvalidParameter);
        if (!e.WriteMem(e.Arg(6), dk.data(), dk.size())) return false;
        BC_STATUS(kStatusSuccess);
    });

    // ---- symmetric keys ----
    auto make_key = [st](E& e, uint64_t ha, const std::vector<uint8_t>& secret, uint64_t out, uint64_t& handle_out,
                         const Mode* mode = nullptr) -> uint32_t {
        AlgObj a;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->algs.find(ha);
            if (it == st->algs.end()) return kStatusInvalidHandle;
            a = it->second;
        }
        if (a.alg != Alg::Aes) return kStatusNotSupported;
        if (secret.size() != 16 && secret.size() != 24 && secret.size() != 32) return kStatusInvalidParameter;
        auto k = std::make_shared<KeyObj>();
        k->mode = mode ? *mode : a.mode;
        k->key = secret;
        uint64_t handle;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            handle = kKeyBase + 0x10 * st->next_key++;
            st->keys[handle] = k;
        }
        handle_out = handle;
        if (!e.WriteU64(out, handle)) return 0xFFFFFFFFu; // access violation marker
        return kStatusSuccess;
    };

    // NTSTATUS BCryptGenerateSymmetricKey(hAlg, BCRYPT_KEY_HANDLE* phKey, PUCHAR pbKeyObject, ULONG cbKeyObject, PUCHAR pbSecret, ULONG cbSecret, ULONG dwFlags)
    ex.RegisterImport("BCryptGenerateSymmetricKey", [=](X64CpuState& cpu, E& e) {
        if (e.Arg(1) == 0 || e.Arg(4) == 0 || u32(e, 6) != 0) BC_STATUS(kStatusInvalidParameter);
        std::vector<uint8_t> secret;
        if (!ReadBytes(e, e.Arg(4), e.Arg(5) & 0xFFFFFFFFull, secret)) return false;
        if (secret.size() > 32) secret.resize(32); // documented: what exceeds the longest key is ignored
        uint64_t handle = 0;
        const uint32_t s = make_key(e, e.Arg(0), secret, e.Arg(1), handle);
        if (s == 0xFFFFFFFFu) return false;
        BC_STATUS(s);
    });

    // NTSTATUS BCryptImportKey(hAlg, hImportKey, LPCWSTR pszBlobType, BCRYPT_KEY_HANDLE* phKey, PUCHAR pbKeyObject, ULONG cbKeyObject,
    //                          PUCHAR pbInput, ULONG cbInput, ULONG dwFlags)
    ex.RegisterImport("BCryptImportKey", [=](X64CpuState& cpu, E& e) {
        if (e.Arg(2) == 0 || e.Arg(3) == 0 || e.Arg(6) == 0 || u32(e, 8) != 0) BC_STATUS(kStatusInvalidParameter);
        std::string type;
        if (!ReadWide(e, e.Arg(2), type)) return false;
        const bool opaque = type == "OpaqueKeyBlob";
        if ((type != "KeyDataBlob" && !opaque) || e.Arg(1) != 0) BC_STATUS(kStatusNotSupported);
        const uint64_t cb = e.Arg(7) & 0xFFFFFFFFull;
        std::vector<uint8_t> blob;
        if (cb < 12 || !ReadBytes(e, e.Arg(6), cb, blob)) BC_STATUS(kStatusInvalidParameter);
        uint32_t magic, version, len;
        std::memcpy(&magic, &blob[0], 4);
        std::memcpy(&version, &blob[4], 4);
        std::memcpy(&len, &blob[8], 4);
        if (magic != (opaque ? kOpaqueKeyBlobMagic : kKeyDataBlobMagic) || version != 1) BC_STATUS(kStatusInvalidParameter);
        const uint64_t header = opaque ? 16 : 12;
        if (cb < header || len > cb - header) BC_STATUS(kStatusInvalidParameter);
        Mode mode{};
        if (opaque) {
            uint32_t m;
            std::memcpy(&m, &blob[12], 4);
            mode = static_cast<Mode>(m);
            if (mode != Mode::Cbc && mode != Mode::Ecb && mode != Mode::Gcm) BC_STATUS(kStatusInvalidParameter);
        }
        const auto first = blob.begin() + static_cast<std::ptrdiff_t>(header);
        std::vector<uint8_t> secret(first, first + len);
        uint64_t handle = 0;
        const uint32_t s = make_key(e, e.Arg(0), secret, e.Arg(3), handle, opaque ? &mode : nullptr);
        if (s == 0xFFFFFFFFu) return false;
        BC_STATUS(s);
    });

    // NTSTATUS BCryptExportKey(hKey, hExportKey, LPCWSTR pszBlobType, PUCHAR pbOutput, ULONG cbOutput, ULONG* pcbResult, ULONG dwFlags)
    ex.RegisterImport("BCryptExportKey", [=](X64CpuState& cpu, E& e) {
        std::shared_ptr<KeyObj> k;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->keys.find(e.Arg(0));
            if (it == st->keys.end()) BC_STATUS(kStatusInvalidHandle);
            k = it->second;
        }
        if (e.Arg(2) == 0 || e.Arg(5) == 0 || u32(e, 6) != 0) BC_STATUS(kStatusInvalidParameter);
        std::string type;
        if (!ReadWide(e, e.Arg(2), type)) return false;
        if (e.Arg(1) != 0) BC_STATUS(kStatusNotSupported);
        std::vector<uint8_t> blob;
        if (IsEcdsa(k->alg)) {
            if (!k->finalized || !k->sec_key) BC_STATUS(kStatusInvalidHandle);
            const bool want_priv = (type == "ECCPRIVATEBLOB");
            if (!want_priv && type != "ECCPUBLICBLOB") BC_STATUS(kStatusNotSupported);
            if (want_priv && !k->is_private) BC_STATUS(kStatusNotSupported);
            SecKeyRef target = k->sec_key;
            bool release_target = false;
            if (!want_priv && k->is_private) {
                target = SecKeyCopyPublicKey(k->sec_key);
                if (!target) BC_STATUS(kStatusUnsuccessful);
                release_target = true;
            }
            CFDataRef ext = SecKeyCopyExternalRepresentation(target, nullptr);
            if (release_target) CFRelease(target);
            if (!ext) BC_STATUS(kStatusUnsuccessful);
            const uint32_t coord = EcdsaCoord(k->alg);
            const size_t expected = 1 + (want_priv ? 3 : 2) * coord;
            const size_t ext_len = static_cast<size_t>(CFDataGetLength(ext));
            const uint8_t* ptr = CFDataGetBytePtr(ext);
            if (ext_len != expected || ptr[0] != 0x04) { CFRelease(ext); BC_STATUS(kStatusUnsuccessful); }
            blob.resize(8 + (want_priv ? 3 : 2) * coord);
            const uint32_t hdr[2] = {want_priv ? EcdsaPrivMagic(k->alg) : EcdsaPubMagic(k->alg), coord};
            std::memcpy(blob.data(), hdr, 8);
            std::memcpy(blob.data() + 8, ptr + 1, (want_priv ? 3 : 2) * coord);
            CFRelease(ext);
        } else {
            // An opaque blob holds the whole key object, chaining mode included. CNG does not document its layout and only the
            // provider that wrote it can read it back, so ours carries what KeyObj needs.
            const bool opaque = type == "OpaqueKeyBlob";
            if (type != "KeyDataBlob" && !opaque) BC_STATUS(kStatusNotSupported);
            const size_t header = opaque ? 16 : 12;
            blob.resize(header + k->key.size());
            const uint32_t hdr[4] = {opaque ? kOpaqueKeyBlobMagic : kKeyDataBlobMagic, 1, static_cast<uint32_t>(k->key.size()),
                                     static_cast<uint32_t>(k->mode)};
            std::memcpy(blob.data(), hdr, header);
            std::memcpy(blob.data() + header, k->key.data(), k->key.size());
        }
        if (!e.WriteU32(e.Arg(5), static_cast<uint32_t>(blob.size()))) return false;
        if (e.Arg(3) == 0) BC_STATUS(kStatusSuccess);
        if (u32(e, 4) < blob.size()) BC_STATUS(kStatusBufferTooSmall);
        if (!e.WriteMem(e.Arg(3), blob.data(), blob.size())) return false;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptDestroyKey(hKey)
    ex.RegisterImport("BCryptDestroyKey", [=](X64CpuState& cpu, E& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        BC_STATUS(st->keys.erase(e.Arg(0)) ? kStatusSuccess : kStatusInvalidHandle);
    });

    // NTSTATUS BCryptEncrypt / BCryptDecrypt(hKey, PUCHAR pbInput, ULONG cbInput, VOID* pPaddingInfo, PUCHAR pbIV, ULONG cbIV,
    //                                        PUCHAR pbOutput, ULONG cbOutput, ULONG* pcbResult, ULONG dwFlags)
    auto crypt = [=](bool decrypt) {
        return [=](X64CpuState& cpu, E& e) {
            std::shared_ptr<KeyObj> k;
            {
                std::lock_guard<std::mutex> lk(st->mu);
                auto it = st->keys.find(e.Arg(0));
                if (it == st->keys.end()) BC_STATUS(kStatusInvalidHandle);
                k = it->second;
            }
            const uint64_t pin = e.Arg(1), pad_info = e.Arg(3), piv = e.Arg(4), pout = e.Arg(6), pcb = e.Arg(8);
            const uint64_t cin = e.Arg(2) & 0xFFFFFFFFull, civ = e.Arg(5) & 0xFFFFFFFFull, cout = e.Arg(7) & 0xFFFFFFFFull;
            const uint32_t flags = u32(e, 9);
            if (pcb == 0 || (cin != 0 && pin == 0)) BC_STATUS(kStatusInvalidParameter);
            std::vector<uint8_t> in;
            if (!ReadBytes(e, pin, cin, in)) return false;

            std::vector<uint8_t> result;
            if (k->mode == Mode::Gcm) {
                if (flags != 0 || pad_info == 0) BC_STATUS(kStatusInvalidParameter);
                uint8_t info[88];
                if (!e.ReadMem(pad_info, info, sizeof info)) return false;
                uint32_t cb_size, cb_nonce, cb_auth, cb_tag, info_flags;
                uint64_t pb_nonce, pb_auth, pb_tag;
                std::memcpy(&cb_size, info + 0, 4);
                std::memcpy(&pb_nonce, info + 8, 8);
                std::memcpy(&cb_nonce, info + 16, 4);
                std::memcpy(&pb_auth, info + 24, 8);
                std::memcpy(&cb_auth, info + 32, 4);
                std::memcpy(&pb_tag, info + 40, 8);
                std::memcpy(&cb_tag, info + 48, 4);
                std::memcpy(&info_flags, info + 80, 4);
                if (cb_size < 88 || pb_nonce == 0 || cb_nonce == 0 || cb_nonce > 256 || pb_tag == 0 || cb_tag < 12 || cb_tag > 16)
                    BC_STATUS(kStatusInvalidParameter);
                if (info_flags & kAuthModeChainCalls) BC_STATUS(kStatusNotSupported);
                std::vector<uint8_t> nonce, aad, tag_in;
                if (!ReadBytes(e, pb_nonce, cb_nonce, nonce) || (cb_auth != 0 && !ReadBytes(e, pb_auth, cb_auth, aad))) BC_STATUS(kStatusInvalidParameter);
                if (pout == 0) {
                    if (!e.WriteU32(pcb, static_cast<uint32_t>(cin))) return false;
                    BC_STATUS(kStatusSuccess);
                }
                if (cout < cin) {
                    if (!e.WriteU32(pcb, static_cast<uint32_t>(cin))) return false;
                    BC_STATUS(kStatusBufferTooSmall);
                }
                result.assign(in.size(), 0);
                uint8_t tag[16];
                if (!GcmRun(k->key, nonce.data(), nonce.size(), aad.data(), aad.size(), in.data(), in.size(), decrypt, result.data(), tag))
                    BC_STATUS(kStatusUnsuccessful);
                if (decrypt) {
                    if (!ReadBytes(e, pb_tag, cb_tag, tag_in)) return false;
                    uint8_t diff = 0;
                    for (uint32_t i = 0; i < cb_tag; ++i) diff |= static_cast<uint8_t>(tag[i] ^ tag_in[i]);
                    if (diff != 0) BC_STATUS(kStatusAuthTagMismatch);
                } else if (!e.WriteMem(pb_tag, tag, cb_tag)) {
                    return false;
                }
            } else {
                if (flags & ~kBlockPadding) BC_STATUS(kStatusInvalidParameter);
                const bool pad = (flags & kBlockPadding) != 0;
                std::vector<uint8_t> iv(16, 0);
                if (k->mode == Mode::Cbc && piv != 0) {
                    if (civ != 16) BC_STATUS(kStatusInvalidParameter);
                    if (!e.ReadMem(piv, iv.data(), 16)) return false;
                }
                if (!decrypt && !pad && cin % 16 != 0) BC_STATUS(kStatusInvalidBufferSize);
                if (decrypt && (cin % 16 != 0 || (pad && cin == 0))) BC_STATUS(kStatusInvalidBufferSize);
                const size_t need = decrypt ? static_cast<size_t>(cin) : pad ? static_cast<size_t>((cin / 16 + 1) * 16) : static_cast<size_t>(cin);
                if (pout == 0) {
                    if (!e.WriteU32(pcb, static_cast<uint32_t>(need))) return false;
                    BC_STATUS(kStatusSuccess);
                }
                result.assign(need + 16, 0);
                size_t moved = 0;
                const CCOptions opt = static_cast<CCOptions>((k->mode == Mode::Ecb ? kCCOptionECBMode : 0) | ((pad && !decrypt) ? kCCOptionPKCS7Padding : 0)); // decrypt: padding is checked below, strictly
                if (cin == 0 && !pad) {
                    moved = 0;
                } else {
                    static const uint8_t kEmpty = 0;
                    const CCCryptorStatus rc = CCCrypt(decrypt ? kCCDecrypt : kCCEncrypt, kCCAlgorithmAES, opt, k->key.data(), k->key.size(),
                                                       k->mode == Mode::Ecb ? nullptr : iv.data(), in.empty() ? &kEmpty : in.data(), in.size(),
                                                       result.data(), result.size(), &moved);
                    if (rc != kCCSuccess) {
                        // CommonCrypto reports bad PKCS#7 padding as a decode error (or a buffer-too-small / unspecified one).
                        BC_STATUS(decrypt && pad ? kStatusUnsuccessful : kStatusInvalidParameter);
                    }
                }
                result.resize(moved);
                if (decrypt && pad) { // strict PKCS#7: every pad byte equals the count, 1..16
                    const uint8_t n = result.empty() ? 0 : result.back();
                    bool ok = n >= 1 && n <= 16 && n <= result.size();
                    for (size_t i = 0; ok && i < n; ++i) ok = result[result.size() - 1 - i] == n;
                    if (!ok) BC_STATUS(kStatusUnsuccessful);
                    result.resize(result.size() - n);
                    moved = result.size();
                }
                if (!e.WriteU32(pcb, static_cast<uint32_t>(moved))) return false;
                if (cout < moved) BC_STATUS(kStatusBufferTooSmall);
                if (k->mode == Mode::Cbc && piv != 0 && civ == 16) { // CNG hands back the chaining value in the caller's IV
                    const uint8_t* last = decrypt ? (in.size() >= 16 ? in.data() + in.size() - 16 : nullptr)
                                                  : (result.size() >= 16 ? result.data() + result.size() - 16 : nullptr);
                    if (last && !e.WriteMem(piv, last, 16)) return false;
                }
            }
            if (!e.WriteU32(pcb, static_cast<uint32_t>(result.size()))) return false;
            if (!result.empty() && !e.WriteMem(pout, result.data(), result.size())) return false;
            BC_STATUS(kStatusSuccess);
        };
    };
    ex.RegisterImport("BCryptEncrypt", crypt(false));
    ex.RegisterImport("BCryptDecrypt", crypt(true));

    // ---- asymmetric (ECDSA_P256 / P384 / P521 over Security.framework) ----
    // NTSTATUS BCryptGenerateKeyPair(hAlg, BCRYPT_KEY_HANDLE* phKey, ULONG dwLength, ULONG dwFlags)
    ex.RegisterImport("BCryptGenerateKeyPair", [=](X64CpuState& cpu, E& e) {
        const uint64_t ha = e.Arg(0), out = e.Arg(1);
        const uint32_t len = u32(e, 2), flags = u32(e, 3);
        AlgObj a;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->algs.find(ha);
            if (it == st->algs.end()) BC_STATUS(kStatusInvalidHandle);
            a = it->second;
        }
        if (out == 0 || flags != 0) BC_STATUS(kStatusInvalidParameter);
        if (!IsEcdsa(a.alg)) BC_STATUS(kStatusNotSupported);
        const uint32_t bits = EcdsaBits(a.alg);
        if (len != 0 && len != bits) BC_STATUS(kStatusInvalidParameter);
        auto k = std::make_shared<KeyObj>();
        k->alg = a.alg;
        k->finalized = false;
        k->is_private = true;
        k->bit_len = bits;
        uint64_t handle;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            handle = kKeyBase + 0x10 * st->next_key++;
            st->keys[handle] = k;
        }
        if (!e.WriteU64(out, handle)) return false;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptFinalizeKeyPair(hKey, ULONG dwFlags)
    ex.RegisterImport("BCryptFinalizeKeyPair", [=](X64CpuState& cpu, E& e) {
        if (u32(e, 1) != 0) BC_STATUS(kStatusInvalidParameter);
        std::shared_ptr<KeyObj> k;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->keys.find(e.Arg(0));
            if (it == st->keys.end()) BC_STATUS(kStatusInvalidHandle);
            k = it->second;
        }
        if (!IsEcdsa(k->alg) || k->finalized) BC_STATUS(kStatusInvalidHandle);
        int b = static_cast<int>(k->bit_len);
        CFNumberRef sz = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &b);
        const void* keys[2] = {kSecAttrKeyType, kSecAttrKeySizeInBits};
        const void* vals[2] = {kSecAttrKeyTypeECSECPrimeRandom, sz};
        CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        SecKeyRef sk = SecKeyCreateRandomKey(attrs, nullptr);
        CFRelease(attrs);
        CFRelease(sz);
        if (!sk) BC_STATUS(kStatusUnsuccessful);
        k->sec_key = sk;
        k->finalized = true;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptImportKeyPair(hAlg, hImportKey, LPCWSTR pszBlobType, BCRYPT_KEY_HANDLE* phKey, PUCHAR pbInput, ULONG cbInput, ULONG dwFlags)
    ex.RegisterImport("BCryptImportKeyPair", [=](X64CpuState& cpu, E& e) {
        const uint64_t ha = e.Arg(0), h_imp = e.Arg(1), type_va = e.Arg(2), out = e.Arg(3), pin = e.Arg(4);
        const uint32_t cb = u32(e, 5), flags = u32(e, 6);
        AlgObj a;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->algs.find(ha);
            if (it == st->algs.end()) BC_STATUS(kStatusInvalidHandle);
            a = it->second;
        }
        if (h_imp != 0 || type_va == 0 || out == 0 || pin == 0 || (flags & ~0x8u)) BC_STATUS(kStatusInvalidParameter);
        if (!IsEcdsa(a.alg)) BC_STATUS(kStatusNotSupported);
        std::string type;
        if (!ReadWide(e, type_va, type)) return false;
        const bool is_priv = (type == "ECCPRIVATEBLOB");
        if (!is_priv && type != "ECCPUBLICBLOB") BC_STATUS(kStatusNotSupported);
        const uint32_t coord = EcdsaCoord(a.alg);
        const uint32_t need = 8 + (is_priv ? 3 : 2) * coord;
        if (cb < need) BC_STATUS(kStatusInvalidParameter);
        std::vector<uint8_t> blob;
        if (!ReadBytes(e, pin, need, blob)) return false;
        uint32_t magic = 0, cb_key = 0;
        std::memcpy(&magic, blob.data(), 4);
        std::memcpy(&cb_key, blob.data() + 4, 4);
        if (cb_key != coord || magic != (is_priv ? EcdsaPrivMagic(a.alg) : EcdsaPubMagic(a.alg)))
            BC_STATUS(kStatusInvalidParameter);
        std::vector<uint8_t> x963(1 + (is_priv ? 3 : 2) * coord);
        x963[0] = 0x04;
        std::memcpy(x963.data() + 1, blob.data() + 8, (is_priv ? 3 : 2) * coord);
        SecKeyRef sk = MakeEcSecKey(x963, EcdsaBits(a.alg), is_priv);
        if (!sk) BC_STATUS(kStatusInvalidParameter);
        auto k = std::make_shared<KeyObj>();
        k->alg = a.alg;
        k->sec_key = sk;
        k->finalized = true;
        k->is_private = is_priv;
        k->bit_len = EcdsaBits(a.alg);
        uint64_t handle;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            handle = kKeyBase + 0x10 * st->next_key++;
            st->keys[handle] = k;
        }
        if (!e.WriteU64(out, handle)) return false;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptSignHash(hKey, pPaddingInfo, pbInput, cbInput, pbOutput, cbOutput, pcbResult, dwFlags)
    ex.RegisterImport("BCryptSignHash", [=](X64CpuState& cpu, E& e) {
        std::shared_ptr<KeyObj> k;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->keys.find(e.Arg(0));
            if (it == st->keys.end()) BC_STATUS(kStatusInvalidHandle);
            k = it->second;
        }
        const uint64_t pin = e.Arg(2), pout = e.Arg(4), pcb = e.Arg(6);
        const uint32_t cin = u32(e, 3), cout = u32(e, 5), flags = u32(e, 7);
        if (!IsEcdsa(k->alg) || !k->finalized || !k->sec_key || !k->is_private) BC_STATUS(kStatusInvalidHandle);
        if (pin == 0 || cin == 0 || pcb == 0 || flags != 0) BC_STATUS(kStatusInvalidParameter);
        const uint32_t coord = EcdsaCoord(k->alg);
        const uint32_t sig_len = coord * 2;
        if (!e.WriteU32(pcb, sig_len)) return false;
        if (pout == 0) BC_STATUS(kStatusSuccess);
        if (cout < sig_len) BC_STATUS(kStatusBufferTooSmall);
        std::vector<uint8_t> digest;
        if (!ReadBytes(e, pin, cin, digest)) return false;
        CFDataRef dref = CFDataCreate(kCFAllocatorDefault, digest.data(), static_cast<CFIndex>(digest.size()));
        CFDataRef der = SecKeyCreateSignature(k->sec_key, kSecKeyAlgorithmECDSASignatureDigestX962, dref, nullptr);
        CFRelease(dref);
        if (!der) BC_STATUS(kStatusUnsuccessful);
        std::vector<uint8_t> raw;
        const bool ok = DerToP1363(CFDataGetBytePtr(der), static_cast<size_t>(CFDataGetLength(der)), coord, raw);
        CFRelease(der);
        if (!ok || raw.size() != sig_len) BC_STATUS(kStatusUnsuccessful);
        if (!e.WriteMem(pout, raw.data(), sig_len)) return false;
        BC_STATUS(kStatusSuccess);
    });

    // NTSTATUS BCryptVerifySignature(hKey, pPaddingInfo, pbHash, cbHash, pbSignature, cbSignature, dwFlags)
    ex.RegisterImport("BCryptVerifySignature", [=](X64CpuState& cpu, E& e) {
        std::shared_ptr<KeyObj> k;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->keys.find(e.Arg(0));
            if (it == st->keys.end()) BC_STATUS(kStatusInvalidHandle);
            k = it->second;
        }
        const uint64_t phash = e.Arg(2), psig = e.Arg(4);
        const uint32_t chash = u32(e, 3), csig = u32(e, 5), flags = u32(e, 6);
        if (!IsEcdsa(k->alg) || !k->finalized || !k->sec_key) BC_STATUS(kStatusInvalidHandle);
        if (phash == 0 || chash == 0 || psig == 0 || flags != 0) BC_STATUS(kStatusInvalidParameter);
        const uint32_t coord = EcdsaCoord(k->alg);
        if (csig != coord * 2) BC_STATUS(kStatusInvalidSignature);
        std::vector<uint8_t> digest, raw_sig, der_sig;
        if (!ReadBytes(e, phash, chash, digest) || !ReadBytes(e, psig, csig, raw_sig)) return false;
        P1363ToDer(raw_sig.data(), coord, der_sig);
        SecKeyRef pub = k->sec_key;
        bool release_pub = false;
        if (k->is_private) {
            pub = SecKeyCopyPublicKey(k->sec_key);
            if (!pub) BC_STATUS(kStatusUnsuccessful);
            release_pub = true;
        }
        CFDataRef dref = CFDataCreate(kCFAllocatorDefault, digest.data(), static_cast<CFIndex>(digest.size()));
        CFDataRef sref = CFDataCreate(kCFAllocatorDefault, der_sig.data(), static_cast<CFIndex>(der_sig.size()));
        const bool ok = SecKeyVerifySignature(pub, kSecKeyAlgorithmECDSASignatureDigestX962, dref, sref, nullptr);
        CFRelease(sref);
        CFRelease(dref);
        if (release_pub) CFRelease(pub);
        BC_STATUS(ok ? kStatusSuccess : kStatusInvalidSignature);
    });
#undef BC_STATUS
}

} // namespace macky
