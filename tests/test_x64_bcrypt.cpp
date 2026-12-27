// bcrypt.dll (CNG) shims: RNG, hashes (NIST / RFC vectors), HMAC, PBKDF2, AES-CBC / ECB / GCM, properties and errors.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_bcrypt.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;
using namespace macky::bcrypt;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kH = kData, kK = kData + 0x100, kName = kData + 0x200, kIn = kData + 0x1000, kOut = kData + 0x3000,
                   kIv = kData + 0x5000, kCb = kData + 0x5100, kInfo = kData + 0x5200, kNonce = kData + 0x5300,
                   kTag = kData + 0x5400, kAad = kData + 0x5500, kBlob = kData + 0x5600, kProp = kData + 0x5800;

struct Guest {
    std::unique_ptr<X64HybridExecutor> ex = std::make_unique<X64HybridExecutor>();
    explicit Guest(std::optional<uint64_t> seed = std::nullopt) {
        assert(ex->Reset());
        assert(ex->MapRegion(kCode, 0x1000, "code"));
        assert(ex->MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        cfg.random_seed = seed;
        macky::RegisterX64CrtAndKernelBaseShims(*ex, cfg);
        const uint8_t r = 0xC3;
        assert(ex->WriteMem(kCode, &r, 1));
        assert(ex->Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint32_t C(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex->CallGuest(ex->AddImportTrampoline("bcrypt.dll", fn), a);
        assert(!ex->GuestCallFailed());
        return static_cast<uint32_t>(r);
    }
    void W(uint64_t va, const std::vector<uint8_t>& v) { assert(v.empty() || ex->WriteMem(va, v.data(), v.size())); }
    void Str(uint64_t va, const char16_t* s) { assert(ex->WriteMem(va, s, 2 * (std::char_traits<char16_t>::length(s) + 1))); }
    void Ascii(uint64_t va, const std::string& s) { assert(ex->WriteMem(va, s.data(), s.size())); }
    std::vector<uint8_t> R(uint64_t va, size_t n) { std::vector<uint8_t> v(n); assert(n == 0 || ex->ReadMem(va, v.data(), n)); return v; }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex->ReadU64(va, v)); return v; }
    uint32_t U32(uint64_t va) { uint32_t v = 0; assert(ex->ReadU32(va, v)); return v; }

    uint64_t Open(const char16_t* alg, uint32_t flags = 0) {
        Str(kName, alg);
        assert(C("BCryptOpenAlgorithmProvider", {kH, kName, 0, flags}) == kStatusSuccess);
        return U64(kH);
    }
    uint64_t Create(uint64_t alg, const std::vector<uint8_t>& secret = {}, uint32_t flags = 0) {
        W(kK, secret);
        assert(C("BCryptCreateHash", {alg, kH, 0, 0, secret.empty() ? 0 : kK, secret.size(), flags}) == kStatusSuccess);
        return U64(kH);
    }
    std::vector<uint8_t> Digest(uint64_t hash, size_t len) {
        assert(C("BCryptFinishHash", {hash, kOut, len, 0}) == kStatusSuccess);
        return R(kOut, len);
    }
    void Feed(uint64_t hash, const std::string& s) {
        W(kIn, std::vector<uint8_t>(s.begin(), s.end()));
        assert(C("BCryptHashData", {hash, kIn, s.size(), 0}) == kStatusSuccess);
    }
    std::vector<uint8_t> OneShot(const char16_t* alg, const std::string& msg, size_t len) {
        const uint64_t a = Open(alg);
        const uint64_t h = Create(a);
        Feed(h, msg);
        auto d = Digest(h, len);
        assert(C("BCryptDestroyHash", {h}) == kStatusSuccess);
        assert(C("BCryptCloseAlgorithmProvider", {a, 0}) == kStatusSuccess);
        return d;
    }
};

std::string Hex(const std::vector<uint8_t>& v) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (uint8_t b : v) { s += d[b >> 4]; s += d[b & 15]; }
    return s;
}
std::vector<uint8_t> FromHex(const std::string& h) {
    std::vector<uint8_t> v;
    for (size_t i = 0; i + 1 < h.size(); i += 2) v.push_back(static_cast<uint8_t>(std::stoi(h.substr(i, 2), nullptr, 16)));
    return v;
}
std::vector<uint8_t> Bytes(const std::string& s) { return {s.begin(), s.end()}; }

void TestHashVectors() {
    Guest g;
    // FIPS 180 / RFC 1321 "abc" and "" vectors.
    assert(Hex(g.OneShot(u"MD5", "abc", 16)) == "900150983cd24fb0d6963f7d28e17f72");
    assert(Hex(g.OneShot(u"MD5", "", 16)) == "d41d8cd98f00b204e9800998ecf8427e");
    assert(Hex(g.OneShot(u"SHA1", "abc", 20)) == "a9993e364706816aba3e25717850c26c9cd0d89d");
    assert(Hex(g.OneShot(u"SHA256", "abc", 32)) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(Hex(g.OneShot(u"SHA256", "", 32)) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    assert(Hex(g.OneShot(u"SHA384", "abc", 48)) ==
           "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
    assert(Hex(g.OneShot(u"SHA512", "abc", 64)) ==
           "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");

    // Multi-part data + BCryptDuplicateHash: the copy continues independently.
    const uint64_t a = g.Open(u"SHA256");
    const uint64_t h = g.Create(a);
    g.Feed(h, "ab");
    assert(g.C("BCryptDuplicateHash", {h, kH + 8, 0, 0, 0}) == kStatusSuccess);
    const uint64_t h2 = g.U64(kH + 8);
    assert(h2 != h);
    g.Feed(h, "c");
    g.Feed(h2, "x");
    assert(Hex(g.Digest(h, 32)) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(Hex(g.Digest(h2, 32)) == Hex(g.OneShot(u"SHA256", "abx", 32)));
    // A finished hash cannot be fed again; wrong digest length is refused.
    assert(g.C("BCryptHashData", {h, kIn, 1, 0}) == kStatusInvalidParameter);
    const uint64_t h3 = g.Create(a);
    assert(g.C("BCryptFinishHash", {h3, kOut, 20, 0}) == kStatusInvalidParameter);
    // REUSABLE: Finish resets the object.
    const uint64_t h4 = g.Create(a, {}, kHashReusableFlag);
    g.Feed(h4, "abc");
    const auto d1 = g.Digest(h4, 32);
    g.Feed(h4, "abc");
    assert(g.Digest(h4, 32) == d1);
    for (uint64_t x : {h, h2, h3, h4}) assert(g.C("BCryptDestroyHash", {x}) == kStatusSuccess);
    assert(g.C("BCryptDestroyHash", {h}) == kStatusInvalidHandle);
    assert(g.C("BCryptCloseAlgorithmProvider", {a, 0}) == kStatusSuccess);

    // One-shot BCryptHash (Windows 10).
    const uint64_t a2 = g.Open(u"SHA1");
    g.W(kIn, Bytes("abc"));
    assert(g.C("BCryptHash", {a2, 0, 0, kIn, 3, kOut, 20}) == kStatusSuccess);
    assert(Hex(g.R(kOut, 20)) == "a9993e364706816aba3e25717850c26c9cd0d89d");
}

void TestHmacAndPbkdf2() {
    Guest g;
    // RFC 4231 test case 2 (key "Jefe", data "what do ya want for nothing?"), via the HMAC flag + secret.
    const uint64_t a = g.Open(u"SHA256", kAlgHandleHmacFlag);
    const uint64_t h = g.Create(a, Bytes("Jefe"));
    g.Feed(h, "what do ya want for nothing?");
    assert(Hex(g.Digest(h, 32)) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    // RFC 2202 case 2 for SHA-1 and MD5.
    const uint64_t a1 = g.Open(u"SHA1", kAlgHandleHmacFlag);
    const uint64_t h1 = g.Create(a1, Bytes("Jefe"));
    g.Feed(h1, "what do ya want for nothing?");
    assert(Hex(g.Digest(h1, 20)) == "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");
    const uint64_t a5 = g.Open(u"MD5", kAlgHandleHmacFlag);
    const uint64_t h5 = g.Create(a5, Bytes("Jefe"));
    g.Feed(h5, "what do ya want for nothing?");
    assert(Hex(g.Digest(h5, 16)) == "750c783e6ab0b503eaa86e310a5db738");
    // One-shot BCryptHash with a secret (RFC 4231 case 2 again).
    g.W(kK, Bytes("Jefe"));
    g.W(kIn, Bytes("what do ya want for nothing?"));
    assert(g.C("BCryptHash", {a, kK, 4, kIn, 28, kOut, 32}) == kStatusSuccess);
    assert(Hex(g.R(kOut, 32)) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    // RFC 6070: PBKDF2-HMAC-SHA1("password", "salt", 2 iterations, 20 bytes).
    g.W(kK, Bytes("password"));
    g.W(kIn, Bytes("salt"));
    assert(g.C("BCryptDeriveKeyPBKDF2", {a1, kK, 8, kIn, 4, 2, kOut, 20, 0}) == kStatusSuccess);
    assert(Hex(g.R(kOut, 20)) == "ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957");
    // PBKDF2 needs an HMAC provider.
    assert(g.C("BCryptDeriveKeyPBKDF2", {g.Open(u"SHA1"), kK, 8, kIn, 4, 2, kOut, 20, 0}) == kStatusInvalidParameter);
}

void TestProperties() {
    Guest g;
    struct Case { const char16_t* alg; uint32_t digest, block; };
    for (const Case& c : {Case{u"MD5", 16, 64}, Case{u"SHA1", 20, 64}, Case{u"SHA256", 32, 64}, Case{u"SHA384", 48, 128},
                          Case{u"SHA512", 64, 128}}) {
        const uint64_t a = g.Open(c.alg);
        g.Str(kProp, u"HashDigestLength");
        assert(g.C("BCryptGetProperty", {a, kProp, kOut, 4, kCb, 0}) == kStatusSuccess);
        assert(g.U32(kOut) == c.digest && g.U32(kCb) == 4);
        g.Str(kProp, u"HashLength");
        assert(g.C("BCryptGetProperty", {a, kProp, kOut, 4, kCb, 0}) == kStatusSuccess && g.U32(kOut) == c.digest);
        g.Str(kProp, u"BlockLength");
        assert(g.C("BCryptGetProperty", {a, kProp, kOut, 4, kCb, 0}) == kStatusSuccess && g.U32(kOut) == c.block);
        g.Str(kProp, u"ObjectLength");
        assert(g.C("BCryptGetProperty", {a, kProp, kOut, 4, kCb, 0}) == kStatusSuccess && g.U32(kOut) > 0);
        // size query with a NULL buffer, then a too-small one
        assert(g.C("BCryptGetProperty", {a, kProp, 0, 0, kCb, 0}) == kStatusSuccess && g.U32(kCb) == 4);
        assert(g.C("BCryptGetProperty", {a, kProp, kOut, 2, kCb, 0}) == kStatusBufferTooSmall);
    }
    const uint64_t aes = g.Open(u"AES");
    g.Str(kProp, u"BlockLength");
    assert(g.C("BCryptGetProperty", {aes, kProp, kOut, 4, kCb, 0}) == kStatusSuccess && g.U32(kOut) == 16);
    g.Str(kProp, u"KeyLengths");
    assert(g.C("BCryptGetProperty", {aes, kProp, kOut, 12, kCb, 0}) == kStatusSuccess);
    assert(g.U32(kOut) == 128 && g.U32(kOut + 4) == 256 && g.U32(kOut + 8) == 64);
    g.Str(kProp, u"AuthTagLength");
    assert(g.C("BCryptGetProperty", {aes, kProp, kOut, 12, kCb, 0}) == kStatusSuccess && g.U32(kOut) == 12 && g.U32(kOut + 4) == 16);
    g.Str(kProp, u"ChainingMode");
    assert(g.C("BCryptGetProperty", {aes, kProp, kOut, 64, kCb, 0}) == kStatusSuccess);
    assert(g.U32(kCb) == 2 * (std::char_traits<char16_t>::length(u"ChainingModeCBC") + 1)); // default CBC
    assert(std::memcmp(g.R(kOut, g.U32(kCb)).data(), u"ChainingModeCBC", g.U32(kCb)) == 0);
    // SetProperty ChainingMode
    g.Str(kName, u"ChainingModeGCM");
    g.Str(kProp, u"ChainingMode");
    assert(g.C("BCryptSetProperty", {aes, kProp, kName, 2 * 16, 0}) == kStatusSuccess);
    assert(g.C("BCryptGetProperty", {aes, kProp, kOut, 64, kCb, 0}) == kStatusSuccess);
    assert(std::memcmp(g.R(kOut, g.U32(kCb)).data(), u"ChainingModeGCM", g.U32(kCb)) == 0);
    g.Str(kName, u"ChainingModeCFB");
    assert(g.C("BCryptSetProperty", {aes, kProp, kName, 2 * 16, 0}) == kStatusNotSupported);
    g.Str(kProp, u"NoSuchProperty");
    assert(g.C("BCryptGetProperty", {aes, kProp, kOut, 4, kCb, 0}) == kStatusNotSupported);
    assert(g.C("BCryptGetProperty", {0xBAD0, kProp, kOut, 4, kCb, 0}) == kStatusInvalidHandle);
    // A key reports its length in bits.
    g.W(kK, std::vector<uint8_t>(24, 7));
    assert(g.C("BCryptGenerateSymmetricKey", {aes, kH, 0, 0, kK, 24, 0}) == kStatusSuccess);
    g.Str(kProp, u"KeyLength");
    assert(g.C("BCryptGetProperty", {g.U64(kH), kProp, kOut, 4, kCb, 0}) == kStatusSuccess && g.U32(kOut) == 192);
}

void TestAesCbcEcb() {
    Guest g;
    const uint64_t aes = g.Open(u"AES");
    // NIST SP 800-38A F.2.1 CBC-AES128: first block.
    const auto key = FromHex("2b7e151628aed2a6abf7158809cf4f3c"), iv = FromHex("000102030405060708090a0b0c0d0e0f"),
               pt = FromHex("6bc1bee22e409f96e93d7e117393172a"), ct = FromHex("7649abac8119b246cee98e9b12e9197d");
    g.W(kK, key);
    assert(g.C("BCryptGenerateSymmetricKey", {aes, kH, 0, 0, kK, 16, 0}) == kStatusSuccess);
    const uint64_t k = g.U64(kH);
    g.W(kIn, pt);
    g.W(kIv, iv);
    // no padding, exact block
    assert(g.C("BCryptEncrypt", {k, kIn, 16, 0, kIv, 16, kOut, 16, kCb, 0}) == kStatusSuccess);
    assert(g.U32(kCb) == 16 && g.R(kOut, 16) == ct);
    assert(g.R(kIv, 16) == ct); // the IV buffer now holds the chaining value
    g.W(kIv, iv);
    assert(g.C("BCryptDecrypt", {k, kOut, 16, 0, kIv, 16, kBlob, 16, kCb, 0}) == kStatusSuccess);
    assert(g.R(kBlob, 16) == pt);
    // padding round trip, odd length; size query first
    const std::string msg = "Age of Mythology: Retold save data!"; // 35 bytes
    g.W(kIn, Bytes(msg));
    g.W(kIv, iv);
    assert(g.C("BCryptEncrypt", {k, kIn, 35, 0, kIv, 16, 0, 0, kCb, kBlockPadding}) == kStatusSuccess && g.U32(kCb) == 48);
    assert(g.C("BCryptEncrypt", {k, kIn, 35, 0, kIv, 16, kOut, 47, kCb, kBlockPadding}) == kStatusBufferTooSmall);
    assert(g.C("BCryptEncrypt", {k, kIn, 35, 0, kIv, 16, kOut, 48, kCb, kBlockPadding}) == kStatusSuccess && g.U32(kCb) == 48);
    const auto cipher = g.R(kOut, 48);
    g.W(kIv, iv);
    g.W(kIn + 0x800, cipher);
    assert(g.C("BCryptDecrypt", {k, kIn + 0x800, 48, 0, kIv, 16, kBlob, 48, kCb, kBlockPadding}) == kStatusSuccess);
    assert(g.U32(kCb) == 35 && g.R(kBlob, 35) == Bytes(msg));
    // without padding a non-block length is refused; corrupt padding fails
    assert(g.C("BCryptEncrypt", {k, kIn, 35, 0, kIv, 16, kOut, 64, kCb, 0}) == kStatusInvalidBufferSize);
    auto broken = cipher;
    for (size_t i = 32; i < 48; ++i) broken[i] ^= 0x5A; // garbage last block: the padding cannot be valid
    g.W(kIn + 0x800, broken);
    g.W(kIv, iv);
    assert(g.C("BCryptDecrypt", {k, kIn + 0x800, 48, 0, kIv, 16, kBlob, 48, kCb, kBlockPadding}) == kStatusUnsuccessful);
    // bad IV length
    assert(g.C("BCryptEncrypt", {k, kIn, 16, 0, kIv, 8, kOut, 16, kCb, 0}) == kStatusInvalidParameter);
    // ECB: NIST F.1.1 ECB-AES128 first block
    g.Str(kName, u"ChainingModeECB");
    g.Str(kProp, u"ChainingMode");
    assert(g.C("BCryptSetProperty", {aes, kProp, kName, 2 * 16, 0}) == kStatusSuccess);
    assert(g.C("BCryptGenerateSymmetricKey", {aes, kH, 0, 0, kK, 16, 0}) == kStatusSuccess);
    const uint64_t ke = g.U64(kH);
    g.W(kIn, pt);
    assert(g.C("BCryptEncrypt", {ke, kIn, 16, 0, 0, 0, kOut, 16, kCb, 0}) == kStatusSuccess);
    assert(Hex(g.R(kOut, 16)) == "3ad77bb40d7a3660a89ecaf32466ef97");
    // KeyDataBlob export / import round trip
    assert(g.C("BCryptExportKey", {ke, 0, 0, 0, 0, kCb, 0}) == kStatusInvalidParameter);
    g.Str(kName, u"KeyDataBlob");
    assert(g.C("BCryptExportKey", {ke, 0, kName, kBlob, 28, kCb, 0}) == kStatusSuccess && g.U32(kCb) == 28);
    assert(g.U32(kBlob) == kKeyDataBlobMagic && g.U32(kBlob + 4) == 1 && g.U32(kBlob + 8) == 16 && g.R(kBlob + 12, 16) == key);
    assert(g.C("BCryptImportKey", {aes, 0, kName, kH, 0, 0, kBlob, 28, 0}) == kStatusSuccess);
    const uint64_t ki = g.U64(kH);
    assert(g.C("BCryptEncrypt", {ki, kIn, 16, 0, 0, 0, kOut + 0x100, 16, kCb, 0}) == kStatusSuccess);
    assert(Hex(g.R(kOut + 0x100, 16)) == "3ad77bb40d7a3660a89ecaf32466ef97");
    // OpaqueKeyBlob: size query, export, destroy, import back. Age of Mythology: Retold keeps the key of its DLC maps this way.
    {
        const uint64_t cbc = g.Open(u"AES");
        assert(g.C("BCryptGenerateSymmetricKey", {cbc, kH, 0, 0, kK, 16, 0}) == kStatusSuccess);
        const uint64_t kc = g.U64(kH);
        const std::vector<uint8_t> iv(16, 7), text(20, 'x');
        g.W(kIn, text);
        g.W(kIv, iv);
        assert(g.C("BCryptEncrypt", {kc, kIn, 20, 0, kIv, 16, kOut, 32, kCb, kBlockPadding}) == kStatusSuccess && g.U32(kCb) == 32);
        const std::vector<uint8_t> ct = g.R(kOut, 32);
        g.Str(kName, u"OpaqueKeyBlob");
        assert(g.C("BCryptExportKey", {kc, 0, kName, 0, 0, kCb, 0}) == kStatusSuccess);
        const uint32_t n = g.U32(kCb);
        assert(n > 16);
        assert(g.C("BCryptExportKey", {kc, 0, kName, kBlob, n - 1, kCb, 0}) == kStatusBufferTooSmall);
        assert(g.C("BCryptExportKey", {kc, 0, kName, kBlob, n, kCb, 0}) == kStatusSuccess);
        assert(g.C("BCryptDestroyKey", {kc}) == kStatusSuccess);
        assert(g.C("BCryptImportKey", {cbc, 0, kName, kH, 0, 0, kBlob, n - 1, 0}) == kStatusInvalidParameter);
        // The chaining mode travels with the key: the ECB provider gives back a CBC key.
        for (uint64_t alg : {cbc, aes}) {
            assert(g.C("BCryptImportKey", {alg, 0, kName, kH, 0, 0, kBlob, n, 0}) == kStatusSuccess);
            const uint64_t kb = g.U64(kH);
            g.W(kIn, ct);
            g.W(kIv, iv);
            assert(g.C("BCryptDecrypt", {kb, kIn, 32, 0, kIv, 16, kOut, 32, kCb, kBlockPadding}) == kStatusSuccess && g.U32(kCb) == 20);
            assert(g.R(kOut, 20) == text);
            assert(g.C("BCryptDestroyKey", {kb}) == kStatusSuccess);
        }
        g.Str(kName, u"KeyDataBlob");
        assert(g.C("BCryptImportKey", {cbc, 0, kName, kH, 0, 0, kBlob, n, 0}) == kStatusInvalidParameter);
    }
    // key sizes
    g.W(kK, std::vector<uint8_t>(15, 1));
    assert(g.C("BCryptGenerateSymmetricKey", {aes, kH, 0, 0, kK, 15, 0}) == kStatusInvalidParameter);
    {   // a longer secret is cut to the longest key, 32 bytes
        std::vector<uint8_t> longer(64, 7), head(longer.begin(), longer.begin() + 32), out[2];
        for (int i = 32; i < 64; ++i) longer[i] = static_cast<uint8_t>(i);
        for (int i = 0; i < 2; ++i) {
            g.W(kK, i ? head : longer);
            assert(g.C("BCryptGenerateSymmetricKey", {aes, kH, 0, 0, kK, i ? 32u : 64u, 0}) == kStatusSuccess);
            const uint64_t key = g.U64(kH);
            g.W(kIn, std::vector<uint8_t>(16, 9));
            assert(g.C("BCryptEncrypt", {key, kIn, 16, 0, 0, 0, kOut, 16, kCb, 0}) == kStatusSuccess);
            out[i] = g.R(kOut, 16);
            assert(g.C("BCryptDestroyKey", {key}) == kStatusSuccess);
        }
        assert(out[0] == out[1]);
    }
    for (uint64_t x : {k, ke, ki}) assert(g.C("BCryptDestroyKey", {x}) == kStatusSuccess);
    assert(g.C("BCryptDestroyKey", {k}) == kStatusInvalidHandle);
    assert(g.C("BCryptEncrypt", {k, kIn, 16, 0, 0, 0, kOut, 16, kCb, 0}) == kStatusInvalidHandle);
}

void TestAesGcm() {
    Guest g;
    const uint64_t aes = g.Open(u"AES");
    g.Str(kName, u"ChainingModeGCM");
    g.Str(kProp, u"ChainingMode");
    assert(g.C("BCryptSetProperty", {aes, kProp, kName, 2 * 16, 0}) == kStatusSuccess);
    auto run = [&](const std::vector<uint8_t>& key, const std::vector<uint8_t>& nonce, const std::vector<uint8_t>& aad,
                   const std::vector<uint8_t>& pt, const std::string& want_ct, const std::string& want_tag) {
        g.W(kK, key);
        assert(g.C("BCryptGenerateSymmetricKey", {aes, kH, 0, 0, kK, key.size(), 0}) == kStatusSuccess);
        const uint64_t k = g.U64(kH);
        g.W(kNonce, nonce);
        g.W(kAad, aad);
        g.W(kIn, pt);
        std::vector<uint8_t> info(88, 0);
        auto p32 = [&](size_t o, uint32_t v) { std::memcpy(&info[o], &v, 4); };
        auto p64 = [&](size_t o, uint64_t v) { std::memcpy(&info[o], &v, 8); };
        p32(0, 88); p32(4, 1); p64(8, kNonce); p32(16, static_cast<uint32_t>(nonce.size()));
        p64(24, aad.empty() ? 0 : kAad); p32(32, static_cast<uint32_t>(aad.size())); p64(40, kTag); p32(48, 16);
        g.W(kInfo, info);
        assert(g.C("BCryptEncrypt", {k, kIn, pt.size(), kInfo, 0, 0, kOut, pt.size(), kCb, 0}) == kStatusSuccess);
        assert(Hex(g.R(kOut, pt.size())) == want_ct && Hex(g.R(kTag, 16)) == want_tag);
        // decrypt back, then with a flipped tag bit
        const auto ct = g.R(kOut, pt.size());
        g.W(kIn + 0x800, ct);
        assert(g.C("BCryptDecrypt", {k, kIn + 0x800, ct.size(), kInfo, 0, 0, kOut + 0x800, ct.size(), kCb, 0}) == kStatusSuccess);
        assert(g.R(kOut + 0x800, pt.size()) == pt);
        auto bad = g.R(kTag, 16);
        bad[0] ^= 1;
        g.W(kTag, bad);
        assert(g.C("BCryptDecrypt", {k, kIn + 0x800, ct.size(), kInfo, 0, 0, kOut + 0x900, ct.size(), kCb, 0}) == kStatusAuthTagMismatch);
        assert(g.C("BCryptDestroyKey", {k}) == kStatusSuccess);
    };
    // GCM spec test cases 2 and 4 (128-bit key).
    run(std::vector<uint8_t>(16, 0), std::vector<uint8_t>(12, 0), {}, std::vector<uint8_t>(16, 0),
        "0388dace60b6a392f328c2b971b2fe78", "ab6e47d42cec13bdf53a67b21257bddf");
    run(FromHex("feffe9928665731c6d6a8f9467308308"), FromHex("cafebabefacedbaddecaf888"),
        FromHex("feedfacedeadbeeffeedfacedeadbeefabaddad2"),
        FromHex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39"),
        "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091",
        "5bc94fbc3221a5db94fae95ae7121a47");
    // chained calls are not supported
    uint32_t chain = kAuthModeChainCalls;
    g.W(kK, std::vector<uint8_t>(16, 0));
    assert(g.C("BCryptGenerateSymmetricKey", {aes, kH, 0, 0, kK, 16, 0}) == kStatusSuccess);
    std::vector<uint8_t> info(88, 0);
    const uint32_t sz = 88;
    std::memcpy(&info[0], &sz, 4);
    const uint64_t nn = kNonce, tt = kTag;
    const uint32_t n12 = 12, t16 = 16;
    std::memcpy(&info[8], &nn, 8); std::memcpy(&info[16], &n12, 4); std::memcpy(&info[40], &tt, 8); std::memcpy(&info[48], &t16, 4);
    std::memcpy(&info[80], &chain, 4);
    g.W(kInfo, info);
    assert(g.C("BCryptEncrypt", {g.U64(kH), kIn, 16, kInfo, 0, 0, kOut, 16, kCb, 0}) == kStatusNotSupported);
}

void TestRandom() {
    // Same stream as the legacy family: the seed decides, and BCryptGenRandom takes the bytes in call order.
    Guest a(0x1234), b(0x1234);
    for (Guest* g : {&a, &b}) {
        assert(g->C("BCryptGenRandom", {0, kOut, 16, 0x2}) == kStatusSuccess);
        g->Str(kName, u"RNG");
        assert(g->C("BCryptOpenAlgorithmProvider", {kH, kName, 0, 0}) == kStatusSuccess);
        assert(g->C("BCryptGenRandom", {g->U64(kH), kOut + 16, 16, 0}) == kStatusSuccess);
    }
    assert(a.R(kOut, 32) == b.R(kOut, 32));
    assert(a.R(kOut, 16) != std::vector<uint8_t>(16, 0));
    // RNG handle only for RNG; other kinds / flags / handles
    Guest g;
    const uint64_t sha = g.Open(u"SHA256");
    assert(g.C("BCryptGenRandom", {sha, kOut, 16, 0}) == kStatusInvalidHandle);
    assert(g.C("BCryptGenRandom", {0, kOut, 16, 0}) == kStatusInvalidParameter);
    assert(g.C("BCryptGenRandom", {0, kOut, 16, 0x2 | 0x8}) == kStatusInvalidParameter);
    assert(g.C("BCryptGenRandom", {0xBAD0, kOut, 16, 0}) == kStatusInvalidHandle);
    assert(g.C("BCryptGenRandom", {0, kOut, 0, 0x2}) == kStatusSuccess);
    // system-preferred RNG fills the whole buffer with fresh bytes
    g.W(kOut, std::vector<uint8_t>(64, 0));
    assert(g.C("BCryptGenRandom", {0, kOut, 64, 0x2}) == kStatusSuccess && g.R(kOut, 64) != std::vector<uint8_t>(64, 0));
}

void TestErrors() {
    Guest g;
    g.Str(kName, u"NoSuchAlgorithm");
    assert(g.C("BCryptOpenAlgorithmProvider", {kH, kName, 0, 0}) == kStatusNotFound);
    assert(g.C("BCryptOpenAlgorithmProvider", {0, kName, 0, 0}) == kStatusInvalidParameter);
    assert(g.C("BCryptOpenAlgorithmProvider", {kH, 0, 0, 0}) == kStatusInvalidParameter);
    g.Str(kName, u"AES");
    assert(g.C("BCryptOpenAlgorithmProvider", {kH, kName, 0, kAlgHandleHmacFlag}) == kStatusInvalidParameter); // HMAC is hash-only
    g.Str(kName, u"RNG");
    assert(g.C("BCryptOpenAlgorithmProvider", {kH, kName, 0, kAlgHandleHmacFlag}) == kStatusInvalidParameter);
    g.Str(kName, u"sha256"); // case-insensitive
    assert(g.C("BCryptOpenAlgorithmProvider", {kH, kName, 0, 0}) == kStatusSuccess);
    const uint64_t sha = g.U64(kH);
    assert(g.C("BCryptCloseAlgorithmProvider", {sha, 1}) == kStatusInvalidParameter);
    assert(g.C("BCryptCloseAlgorithmProvider", {sha, 0}) == kStatusSuccess);
    assert(g.C("BCryptCloseAlgorithmProvider", {sha, 0}) == kStatusInvalidHandle);
    assert(g.C("BCryptCreateHash", {sha, kH, 0, 0, 0, 0, 0}) == kStatusInvalidHandle);
    assert(g.C("BCryptHashData", {0x1234, kIn, 1, 0}) == kStatusInvalidHandle);
    assert(g.C("BCryptFinishHash", {0x1234, kOut, 32, 0}) == kStatusInvalidHandle);
    assert(g.C("BCryptDuplicateHash", {0x1234, kH, 0, 0, 0}) == kStatusInvalidHandle);
    // a key cannot be made from a hash provider; a hash cannot be made from AES
    const uint64_t s2 = g.Open(u"SHA1");
    g.W(kK, std::vector<uint8_t>(16, 1));
    assert(g.C("BCryptGenerateSymmetricKey", {s2, kH, 0, 0, kK, 16, 0}) == kStatusNotSupported);
    assert(g.C("BCryptCreateHash", {g.Open(u"AES"), kH, 0, 0, 0, 0, 0}) == kStatusNotSupported);
    // asymmetric entry points answer INVALID_HANDLE (no asymmetric provider can be opened)
    for (const char* fn : {"BCryptGenerateKeyPair", "BCryptFinalizeKeyPair", "BCryptImportKeyPair", "BCryptSignHash", "BCryptVerifySignature"})
        assert(g.C(fn, {0x1234, 0, 0, 0, 0, 0, 0, 0, 0}) == kStatusInvalidHandle);
    // every export is listed in the synthetic bcrypt.dll
    assert(g.ex->AddLoaderModule("bcrypt.dll"));
    assert(g.ex->Run(kCode, 0).reason == X64StopReason::Returned);
    assert(g.ex->LoaderModuleBase("bcrypt.dll") != 0);
    // an algorithm that is real but not implemented stops the run (no invented handle)
    g.Str(kName, u"RSA");
    const uint64_t r = g.ex->CallGuest(g.ex->AddImportTrampoline("bcrypt.dll", "BCryptOpenAlgorithmProvider"), {kH, kName, 0, 0});
    (void)r;
    assert(g.ex->GuestCallFailed());
}

void TestEcdsa() {
    Guest g;
    auto check_curve = [&](const char16_t* name, uint32_t bits, uint32_t coord) {
        const uint64_t alg = g.Open(name);
        assert(g.C("BCryptGenerateKeyPair", {alg, kH, bits, 0}) == kStatusSuccess);
        const uint64_t kpriv = g.U64(kH);
        assert(g.C("BCryptFinalizeKeyPair", {kpriv, 0}) == kStatusSuccess);

        // Export ECCPUBLICBLOB (size query then bytes)
        g.Str(kProp, u"ECCPUBLICBLOB");
        assert(g.C("BCryptExportKey", {kpriv, 0, kProp, 0, 0, kCb, 0}) == kStatusSuccess);
        const uint32_t pub_sz = g.U32(kCb);
        assert(pub_sz == 8 + 2 * coord);
        assert(g.C("BCryptExportKey", {kpriv, 0, kProp, kOut, pub_sz, kCb, 0}) == kStatusSuccess);

        // Import public key
        assert(g.C("BCryptImportKeyPair", {alg, 0, kProp, kH, kOut, pub_sz, 0}) == kStatusSuccess);
        const uint64_t kpub = g.U64(kH);

        // Sign a 32-byte digest (size query then sign)
        std::vector<uint8_t> digest(32, 0x5A);
        digest[0] = 0x11; digest[31] = 0xEE;
        g.W(kIn, digest);
        assert(g.C("BCryptSignHash", {kpriv, 0, kIn, 32, 0, 0, kCb, 0}) == kStatusSuccess);
        const uint32_t sig_sz = g.U32(kCb);
        assert(sig_sz == 2 * coord);
        assert(g.C("BCryptSignHash", {kpriv, 0, kIn, 32, kOut + 0x200, sig_sz, kCb, 0}) == kStatusSuccess);

        // Verify valid signature with imported public key
        assert(g.C("BCryptVerifySignature", {kpub, 0, kIn, 32, kOut + 0x200, sig_sz, 0}) == kStatusSuccess);
        // Flip 1 bit -> STATUS_INVALID_SIGNATURE (0xC000A000)
        auto sig = g.R(kOut + 0x200, sig_sz);
        sig[0] ^= 1;
        g.W(kOut + 0x200, sig);
        assert(g.C("BCryptVerifySignature", {kpub, 0, kIn, 32, kOut + 0x200, sig_sz, 0}) == 0xC000A000u);

        // Export & re-import ECCPRIVATEBLOB, re-sign and verify
        g.Str(kProp, u"ECCPRIVATEBLOB");
        assert(g.C("BCryptExportKey", {kpriv, 0, kProp, 0, 0, kCb, 0}) == kStatusSuccess);
        const uint32_t priv_sz = g.U32(kCb);
        assert(priv_sz == 8 + 3 * coord);
        assert(g.C("BCryptExportKey", {kpriv, 0, kProp, kOut + 0x400, priv_sz, kCb, 0}) == kStatusSuccess);
        assert(g.C("BCryptImportKeyPair", {alg, 0, kProp, kH, kOut + 0x400, priv_sz, 0}) == kStatusSuccess);
        const uint64_t kpriv2 = g.U64(kH);
        assert(g.C("BCryptSignHash", {kpriv2, 0, kIn, 32, kOut + 0x600, sig_sz, kCb, 0}) == kStatusSuccess);
        assert(g.C("BCryptVerifySignature", {kpub, 0, kIn, 32, kOut + 0x600, sig_sz, 0}) == kStatusSuccess);

        assert(g.C("BCryptDestroyKey", {kpriv2}) == kStatusSuccess);
        assert(g.C("BCryptDestroyKey", {kpub}) == kStatusSuccess);
        assert(g.C("BCryptDestroyKey", {kpriv}) == kStatusSuccess);
        assert(g.C("BCryptCloseAlgorithmProvider", {alg, 0}) == kStatusSuccess);
    };
    check_curve(u"ECDSA_P256", 256, 32);
    check_curve(u"ECDSA_P384", 384, 48);
}

} // namespace

int main() {
    TestHashVectors();
    TestHmacAndPbkdf2();
    TestProperties();
    TestAesCbcEcb();
    TestAesGcm();
    TestRandom();
    TestErrors();
    TestEcdsa();
    std::puts("[x64_bcrypt] CNG: hashes, HMAC, PBKDF2, AES-CBC/ECB/GCM, ECDSA_P256/P384, properties, RNG, errors OK");
    return 0;
}
