// crypt32.dll shims: system ROOT store from the macOS PEM bundle, memory stores, contexts (refcounts, CERT_INFO), names,
// properties, find, chains and chain policy.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_crypt32.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <Security/Security.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

using macky::X64HybridExecutor;
using macky::X64StopReason;
using namespace macky::crypt32;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kName = kData, kBuf = kData + 0x1000, kCb = kData + 0x5000, kPtr = kData + 0x5100, kTime = kData + 0x5200,
                   kPara = kData + 0x5300, kStatus = kData + 0x5400, kExtra = kData + 0x5500, kSrv = kData + 0x5600,
                   kDer = kData + 0x8000;
constexpr uint64_t kSystemRoot = 0x10000; // CERT_SYSTEM_STORE_CURRENT_USER

struct Guest {
    std::unique_ptr<X64HybridExecutor> ex = std::make_unique<X64HybridExecutor>();
    Guest() {
        assert(ex->Reset());
        assert(ex->MapRegion(kCode, 0x1000, "code"));
        assert(ex->MapRegion(kData, 0x20000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(*ex, cfg);
        const uint8_t r = 0xC3;
        assert(ex->WriteMem(kCode, &r, 1));
        assert(ex->Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t C(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex->CallGuest(ex->AddImportTrampoline("crypt32.dll", fn), a);
        assert(!ex->GuestCallFailed());
        return r;
    }
    uint32_t LastError() { uint32_t v = 0; assert(ex->ReadU32(ex->Teb() + 0x68, v)); return v; }
    void Str(uint64_t va, const char16_t* s) { assert(ex->WriteMem(va, s, 2 * (std::char_traits<char16_t>::length(s) + 1))); }
    void Ascii(uint64_t va, const char* s) { assert(ex->WriteMem(va, s, std::strlen(s) + 1)); }
    std::vector<uint8_t> R(uint64_t va, size_t n) { std::vector<uint8_t> v(n); assert(n == 0 || ex->ReadMem(va, v.data(), n)); return v; }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex->ReadU64(va, v)); return v; }
    uint32_t U32(uint64_t va) { uint32_t v = 0; assert(ex->ReadU32(va, v)); return v; }

    uint64_t OpenSystem(const char16_t* name, uint32_t flags = kSystemStoreCurrentUser) {
        Str(kName, name);
        return C("CertOpenStore", {kCertStoreProvSystemW, kX509AsnEncoding, 0, flags, kName});
    }
    std::vector<uint8_t> Der(uint64_t ctx) { return R(U64(ctx + 8), U32(ctx + 16)); }
    std::u16string Name(uint64_t ctx, uint32_t type, uint32_t flags = 0) {
        const uint32_t need = static_cast<uint32_t>(C("CertGetNameStringW", {ctx, type, flags, 0, 0, 0}));
        assert(need >= 1 && need < 512);
        assert(static_cast<uint32_t>(C("CertGetNameStringW", {ctx, type, flags, 0, kBuf, 512})) == need);
        std::u16string s(need - 1, 0);
        assert(ex->ReadMem(kBuf, s.data(), 2 * (need - 1)));
        return s;
    }
};

std::vector<uint8_t> Sha1(const std::vector<uint8_t>& v) { std::vector<uint8_t> d(20); CC_SHA1(v.data(), static_cast<CC_LONG>(v.size()), d.data()); return d; }

// Outer SEQUENCE length (header + content) of a DER blob.
size_t DerTotal(const std::vector<uint8_t>& d) {
    assert(d.size() > 4 && d[0] == 0x30);
    if (!(d[1] & 0x80)) return 2 + d[1];
    const size_t n = d[1] & 0x7F;
    size_t len = 0;
    for (size_t i = 0; i < n; ++i) len = (len << 8) | d[2 + i];
    return 2 + n + len;
}

void TestRootStore() {
    Guest g;
    const unsigned roots = macky::X64Crypt32RootCount();
    assert(roots > 50); // the macOS bundle carries well over fifty CAs
    const uint64_t store = g.OpenSystem(u"ROOT");
    assert(store != 0);
    unsigned n = 0;
    uint64_t ctx = 0, first = 0;
    std::vector<uint8_t> first_der;
    while ((ctx = g.C("CertEnumCertificatesInStore", {store, ctx})) != 0) {
        assert(g.U32(ctx) == kX509AsnEncoding);
        const auto der = g.Der(ctx);
        assert(!der.empty() && der[0] == 0x30 && DerTotal(der) == der.size());
        assert(g.U64(ctx + 32) == store);
        const uint64_t info = g.U64(ctx + 24);
        assert(info != 0);
        assert(g.U32(info) == 2);                       // v3
        assert(g.U32(info + 48) > 0 && g.U32(info + 80) > 0); // issuer / subject blobs
        assert(g.U64(info + 72) > g.U64(info + 64));    // NotAfter > NotBefore
        assert(g.U32(info + 120) > 0);                  // public key bits
        if (n == 0) { first = ctx; first_der = der; }
        ++n;
    }
    (void)first;
    assert(n == roots);
    assert(g.LastError() == kCryptENotFound);
    // the previous context is freed by Enum, so a stale handle no longer frees anything
    assert(g.C("CertFreeCertificateContext", {first}) == 0);
    assert(g.C("CertCloseStore", {store, 0}) == 1);
    assert(g.C("CertCloseStore", {store, 0}) == 0); // double close
    assert(g.LastError() == kErrorInvalidHandle);

    // "root" in other case and the CA / AuthRoot stores carry the same real certificates
    for (const char16_t* name : {u"root", u"Root", u"CA", u"AuthRoot"}) {
        const uint64_t s = g.OpenSystem(name, kSystemStoreLocalMachine);
        assert(s != 0);
        const uint64_t c = g.C("CertEnumCertificatesInStore", {s, 0});
        assert(c != 0 && g.Der(c)[0] == 0x30);
        assert(g.C("CertFreeCertificateContext", {c}) == 1);
        assert(g.C("CertCloseStore", {s, 0}) == 1);
    }
    // ANSI provider and the CertOpenSystemStore wrappers
    g.Ascii(kName, "ROOT");
    const uint64_t a = g.C("CertOpenStore", {kCertStoreProvSystemA, kX509AsnEncoding, 0, kSystemStoreCurrentUser, kName});
    assert(a != 0);
    assert(g.C("CertCloseStore", {a, 0}) == 1);
    g.Str(kName, u"ROOT");
    const uint64_t w = g.C("CertOpenSystemStoreW", {0, kName});
    assert(w != 0);
    assert(g.C("CertEnumCertificatesInStore", {w, 0}) != 0); // leaked on purpose: close with the context alive
    assert(g.C("CertCloseStore", {w, kCloseCheck}) == 0 && g.LastError() == kCryptEPendingClose);
    g.Ascii(kName, "ROOT");
    const uint64_t wa = g.C("CertOpenSystemStoreA", {0, kName});
    assert(wa != 0);
    assert(g.C("CertCloseStore", {wa, 0}) == 1);
    // the string provider names
    g.Ascii(kExtra, "System");
    g.Str(kName, u"ROOT");
    const uint64_t sp = g.C("CertOpenStore", {kExtra, kX509AsnEncoding, 0, kSystemStoreCurrentUser, kName});
    assert(sp != 0);
    assert(g.C("CertCloseStore", {sp, 0}) == 1);
}

void TestOtherStores() {
    Guest g;
    // MY and friends start empty
    const uint64_t my = g.OpenSystem(u"MY");
    assert(my != 0);
    assert(g.C("CertEnumCertificatesInStore", {my, 0}) == 0 && g.LastError() == kCryptENotFound);
    // OPEN_EXISTING on an unknown name fails; known names open
    assert(g.OpenSystem(u"NoSuchStore", kSystemStoreCurrentUser | kCertStoreOpenExisting) == 0 && g.LastError() == kErrorFileNotFound);
    assert(g.OpenSystem(u"MY", kSystemStoreCurrentUser | kCertStoreOpenExisting) != 0);
    // an unsupported provider and a null name
    assert(g.C("CertOpenStore", {5, kX509AsnEncoding, 0, 0, 0}) == 0 && g.LastError() == kErrorNotSupported);
    assert(g.C("CertOpenStore", {kCertStoreProvSystemW, kX509AsnEncoding, 0, kSystemStoreCurrentUser, 0}) == 0);
    // collection stores open empty
    const uint64_t col = g.C("CertOpenStore", {kCertStoreProvCollection, 0, 0, 0, 0});
    assert(col != 0 && g.C("CertEnumCertificatesInStore", {col, 0}) == 0);

    // memory store + adds, taken from the real ROOT store
    const uint64_t root = g.OpenSystem(u"ROOT");
    const uint64_t rc = g.C("CertEnumCertificatesInStore", {root, 0});
    assert(rc != 0);
    const auto der = g.Der(rc);
    assert(g.ex->WriteMem(kDer, der.data(), der.size()));
    const uint64_t mem = g.C("CertOpenStore", {kCertStoreProvMemory, kX509AsnEncoding, 0, 0, 0});
    assert(mem != 0);
    assert(g.C("CertEnumCertificatesInStore", {mem, 0}) == 0);
    assert(g.C("CertAddEncodedCertificateToStore", {mem, kX509AsnEncoding, kDer, der.size(), kAddNew, kPtr}) == 1);
    const uint64_t added = g.U64(kPtr);
    assert(added != 0 && g.Der(added) == der && g.U64(added + 32) == mem);
    assert(g.C("CertAddEncodedCertificateToStore", {mem, kX509AsnEncoding, kDer, der.size(), kAddNew, 0}) == 0);
    assert(g.LastError() == kCryptEExists);
    assert(g.C("CertAddEncodedCertificateToStore", {mem, kX509AsnEncoding, kDer, der.size(), kAddUseExisting, kPtr}) == 1);
    assert(g.C("CertFreeCertificateContext", {g.U64(kPtr)}) == 1);
    assert(g.C("CertAddCertificateContextToStore", {mem, rc, kAddAlways, 0}) == 1);
    uint64_t c = 0;
    unsigned count = 0;
    while ((c = g.C("CertEnumCertificatesInStore", {mem, c})) != 0) ++count;
    assert(count == 2);
    // garbage DER is refused with an ASN.1 error
    uint8_t junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    assert(g.ex->WriteMem(kDer + 0x2000, junk, 8));
    assert(g.C("CertAddEncodedCertificateToStore", {mem, kX509AsnEncoding, kDer + 0x2000, 8, kAddAlways, 0}) == 0);
    assert(g.LastError() == kCryptEAsn1BadTag);
    // CertCreateCertificateContext is standalone (hCertStore NULL) and refcounted
    const uint64_t sc = g.C("CertCreateCertificateContext", {kX509AsnEncoding, kDer, der.size()});
    assert(sc != 0 && g.U64(sc + 32) == 0 && g.Der(sc) == der);
    assert(g.C("CertCreateCertificateContext", {kX509AsnEncoding, kDer + 0x2000, 8}) == 0);
    // read-only stores refuse adds
    const uint64_t ro = g.C("CertOpenStore", {kCertStoreProvMemory, 0, 0, kCertStoreReadonly, 0});
    assert(g.C("CertAddEncodedCertificateToStore", {ro, kX509AsnEncoding, kDer, der.size(), kAddAlways, 0}) == 0 && g.LastError() == kEAccessDenied);
    // a system store keeps what was added between opens (MY is "persistent" for the process)
    assert(g.C("CertAddEncodedCertificateToStore", {my, kX509AsnEncoding, kDer, der.size(), kAddNew, 0}) == 1);
    assert(g.C("CertCloseStore", {my, 0}) == 1);
    const uint64_t my2 = g.OpenSystem(u"my");
    const uint64_t m1 = g.C("CertEnumCertificatesInStore", {my2, 0});
    assert(m1 != 0 && g.Der(m1) == der);
    assert(g.C("CertFreeCertificateContext", {m1}) == 1);
    assert(g.C("CertFreeCertificateContext", {sc}) == 1);
    assert(g.C("CertFreeCertificateContext", {rc}) == 1);
    assert(g.C("CertCloseStore", {mem, 0}) == 1);
}

void TestContextApis() {
    Guest g;
    const uint64_t store = g.OpenSystem(u"ROOT");
    // find by subject string (case-insensitive substring), as a TLS stack does
    g.Str(kName, u"isrg root x1");
    const uint64_t ctx = g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0x80007, kName, 0});
    assert(ctx != 0);
    assert(g.Name(ctx, 4) == u"ISRG Root X1");
    assert(g.Name(ctx, 4, 1) == u"ISRG Root X1"); // issuer side: self-signed
    assert(g.Name(ctx, 5) == u"ISRG Root X1");
    assert(g.Name(ctx, 6) == u"ISRG Root X1");     // DNS falls back to the CN
    assert(g.Name(ctx, 2) == u"CN=ISRG Root X1, O=Internet Security Research Group, C=US");
    g.Ascii(kExtra, "2.5.4.10");
    assert(static_cast<uint32_t>(g.C("CertGetNameStringW", {ctx, 3, 0, kExtra, kBuf, 100})) == 33);
    // truncation keeps the NUL and reports the copied count
    assert(static_cast<uint32_t>(g.C("CertGetNameStringW", {ctx, 4, 0, 0, kBuf, 5})) == 5);
    assert(g.R(kBuf, 10) == std::vector<uint8_t>({'I', 0, 'S', 0, 'R', 0, 'G', 0, 0, 0}));
    assert(static_cast<uint32_t>(g.C("CertGetNameStringA", {ctx, 4, 0, 0, 0, 0})) == 13);
    assert(static_cast<uint32_t>(g.C("CertGetNameStringA", {ctx, 4, 0, 0, kBuf, 64})) == 13);
    assert(g.ex->ReadCString(kBuf) == "ISRG Root X1");

    // properties
    const auto der = g.Der(ctx);
    assert(g.C("CertGetCertificateContextProperty", {ctx, 3, 0, kCb}) == 1 && g.U32(kCb) == 20);
    assert(g.C("CertGetCertificateContextProperty", {ctx, 3, kBuf, kCb}) == 1);
    assert(g.R(kBuf, 20) == Sha1(der));
    assert(g.ex->WriteU32(kCb, 4));
    assert(g.C("CertGetCertificateContextProperty", {ctx, 3, kBuf, kCb}) == 0 && g.LastError() == kErrorMoreData && g.U32(kCb) == 20);
    assert(g.ex->WriteU32(kCb, 64));
    assert(g.C("CertGetCertificateContextProperty", {ctx, 4, kBuf, kCb}) == 1 && g.U32(kCb) == 16);
    assert(g.ex->WriteU32(kCb, 64));
    assert(g.C("CertGetCertificateContextProperty", {ctx, 107, kBuf, kCb}) == 1 && g.U32(kCb) == 32);
    assert(g.ex->WriteU32(kCb, 64));
    assert(g.C("CertGetCertificateContextProperty", {ctx, 20, kBuf, kCb}) == 1 && g.U32(kCb) == 20); // SKI
    assert(g.ex->WriteU32(kCb, 64));
    assert(g.C("CertGetCertificateContextProperty", {ctx, 11, kBuf, kCb}) == 0 && g.LastError() == kCryptENotFound); // no friendly name

    // find by SHA-1 hash, by encoded subject name and EXISTING; enumeration of matches with prev
    const auto sha = Sha1(der);
    assert(g.ex->WriteMem(kDer + 0x3000, sha.data(), 20));
    assert(g.ex->WriteU32(kPara, 20) && g.ex->WriteU64(kPara + 8, kDer + 0x3000));
    const uint64_t byhash = g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0x10000, kPara, 0});
    assert(byhash != 0 && g.Der(byhash) == der);
    assert(g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0x10000, kPara, byhash}) == 0 && g.LastError() == kCryptENotFound);
    assert(g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0xD0000, ctx, 0}) != 0); // CERT_FIND_EXISTING
    const uint64_t info = g.U64(ctx + 24);
    assert(g.ex->WriteU32(kPara, g.U32(info + 80)) && g.ex->WriteU64(kPara + 8, g.U64(info + 88))); // subject blob of CERT_INFO
    const uint64_t byname = g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0x20007, kPara, 0});
    assert(byname != 0);
    assert(g.C("CertFreeCertificateContext", {byname}) == 1);
    assert(g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0x80007, kName, 0}) != 0);
    g.Str(kName, u"no such certificate subject");
    assert(g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0x80007, kName, 0}) == 0 && g.LastError() == kCryptENotFound);
    assert(g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0x990000, kName, 0}) == 0 && g.LastError() == kEInvalidArg);

    // refcounts: Duplicate keeps the context alive across Free; the store outlives a close while contexts are open
    assert(g.C("CertDuplicateCertificateContext", {ctx}) == ctx);
    assert(g.C("CertCloseStore", {store, 0}) == 1);
    assert(g.C("CertFreeCertificateContext", {ctx}) == 1);
    assert(g.Der(ctx) == der); // still alive: one reference left
    assert(g.C("CertFreeCertificateContext", {ctx}) == 1);
    assert(g.C("CertFreeCertificateContext", {ctx}) == 0); // gone
    assert(g.C("CertFreeCertificateContext", {0}) == 1);
    assert(g.C("CertDuplicateCertificateContext", {0}) == 0);
    assert(g.C("CertEnumCertificatesInStore", {0x1234, 0}) == 0 && g.LastError() == kErrorInvalidHandle);
    assert(static_cast<uint32_t>(g.C("CertGetNameStringW", {0x1234, 4, 0, 0, 0, 0})) == 1); // no context: empty name
}

void TestChains() {
    Guest g;
    const uint64_t store = g.OpenSystem(u"ROOT");
    g.Str(kName, u"ISRG Root X1");
    const uint64_t root = g.C("CertFindCertificateInStore", {store, kX509AsnEncoding, 0, 0x80007, kName, 0});
    assert(root != 0);

    // a real root chains to itself, fully trusted (Security.framework evaluates it against the ROOT anchors)
    assert(g.C("CertGetCertificateChain", {0, root, 0, 0, 0, 0, 0, kPtr}) == 1);
    const uint64_t chain = g.U64(kPtr);
    assert(chain != 0 && g.U32(chain) == 48);
    assert(g.U32(chain + 4) == 0 && g.U32(chain + 12) == 1);
    const uint64_t simple = g.U64(g.U64(chain + 16));
    assert(g.U32(simple) == 40 && g.U32(simple + 12) == 1);
    const uint64_t elem = g.U64(g.U64(simple + 16));
    assert(g.U32(elem) == 56 && g.Der(g.U64(elem + 8)) == g.Der(root));
    assert(g.ex->WriteU32(kStatus, 24));
    assert(g.C("CertVerifyCertificateChainPolicy", {1, chain, 0, kStatus}) == 1);
    assert(g.U32(kStatus + 4) == 0);
    // SSL policy: the server name is matched against SAN / CN
    g.Str(kSrv, u"example.com");
    assert(g.ex->WriteU32(kPara, 24) && g.ex->WriteU32(kPara + 4, 0));
    assert(g.ex->WriteU32(kExtra, 32) && g.ex->WriteU32(kExtra + 4, 2) && g.ex->WriteU32(kExtra + 8, 0) && g.ex->WriteU64(kExtra + 16, kSrv));
    assert(g.ex->WriteU64(kPara + 8, kExtra));
    assert(g.C("CertVerifyCertificateChainPolicy", {4, chain, kPara, kStatus}) == 1);
    assert(g.U32(kStatus + 4) == kCertECnNoMatch);
    g.Str(kSrv, u"isrg root x1");
    assert(g.C("CertVerifyCertificateChainPolicy", {4, chain, kPara, kStatus}) == 1 && g.U32(kStatus + 4) == 0);
    g.Str(kSrv, u"example.com");
    assert(g.ex->WriteU32(kExtra + 8, 0x1000)); // SECURITY_FLAG_IGNORE_CERT_CN_INVALID
    assert(g.C("CertVerifyCertificateChainPolicy", {4, chain, kPara, kStatus}) == 1 && g.U32(kStatus + 4) == 0);
    // unsupported policy and bad arguments
    assert(g.C("CertVerifyCertificateChainPolicy", {2, chain, 0, kStatus}) == 0 && g.LastError() == kErrorNotSupported);
    assert(g.C("CertVerifyCertificateChainPolicy", {1, 0x5555, 0, kStatus}) == 0);
    assert(g.C("CertDuplicateCertificateChain", {chain}) == chain);
    g.C("CertFreeCertificateChain", {chain});
    g.C("CertFreeCertificateChain", {chain}); // second free drops the duplicate
    assert(g.C("CertVerifyCertificateChainPolicy", {1, chain, 0, kStatus}) == 0);

    // far in the future the root is expired: NOT_TIME_VALID -> CERT_E_EXPIRED
    assert(g.ex->WriteU64(kTime, 0x01E8A0F5A3E00000ull * 0 + 157766400000000000ull * 2)); // ~ year 4000
    assert(g.C("CertGetCertificateChain", {0, root, kTime, 0, 0, 0, 0, kPtr}) == 1);
    const uint64_t late = g.U64(kPtr);
    assert((g.U32(late + 4) & kTrustNotTimeValid) != 0);
    assert(g.C("CertVerifyCertificateChainPolicy", {1, late, 0, kStatus}) == 1 && g.U32(kStatus + 4) == kCertEExpired);
    g.C("CertFreeCertificateChain", {late});

    // an untrusted self-signed copy (serial byte flipped, so it is not in ROOT) -> untrusted root
    auto der = g.Der(root);
    der.back() ^= 1; // last signature byte: still a well-formed self-signed certificate, but not in ROOT
    assert(g.ex->WriteMem(kDer, der.data(), der.size()));
    const uint64_t mem = g.C("CertOpenStore", {kCertStoreProvMemory, 0, 0, 0, 0});
    const uint64_t fake = g.C("CertCreateCertificateContext", {kX509AsnEncoding, kDer, der.size()});
    assert(fake != 0);
    {
        assert(g.C("CertGetCertificateChain", {0, fake, 0, mem, 0, 0, 0, kPtr}) == 1);
        const uint64_t fc = g.U64(kPtr);
        const uint32_t err = g.U32(fc + 4);
        assert(err != 0);
        assert(g.C("CertVerifyCertificateChainPolicy", {1, fc, 0, kStatus}) == 1 && g.U32(kStatus + 4) != 0);
        // CERT_CHAIN_POLICY_ALLOW_UNKNOWN_CA_FLAG lets an unknown root through
        if (err & kTrustUntrustedRoot) {
            assert(g.U32(kStatus + 4) == kCertEUntrustedRoot);
            assert(g.ex->WriteU32(kPara, 24) && g.ex->WriteU32(kPara + 4, 0x10) && g.ex->WriteU64(kPara + 8, 0));
            assert(g.C("CertVerifyCertificateChainPolicy", {1, fc, kPara, kStatus}) == 1 && g.U32(kStatus + 4) == 0);
        }
        g.C("CertFreeCertificateChain", {fc});
        assert(g.C("CertFreeCertificateContext", {fake}) == 1);
    }

    // CertFindChainInStore walks the store: every root forms a chain; a CERT_CHAIN_FIND_BY_ISSUER filter narrows it
    assert(g.ex->WriteU32(kPara, 64));
    for (uint64_t off = 4; off < 64; off += 4) assert(g.ex->WriteU32(kPara + off, 0));
    unsigned chains = 0;
    uint64_t cc = 0;
    while ((cc = g.C("CertFindChainInStore", {store, kX509AsnEncoding, 0, 1, kPara, cc})) != 0) {
        assert(g.U32(cc) == 48 && g.U32(cc + 4) == 0);
        if (++chains == 5) { g.C("CertFreeCertificateChain", {cc}); break; }
    }
    assert(chains == 5);
    const uint64_t info2 = g.U64(root + 24);
    assert(g.ex->WriteU32(kPara + 24, 1) && g.ex->WriteU64(kPara + 32, kPara + 0x100));
    assert(g.ex->WriteU32(kPara + 0x100, g.U32(info2 + 48)) && g.ex->WriteU64(kPara + 0x108, g.U64(info2 + 56)));
    const uint64_t one = g.C("CertFindChainInStore", {store, kX509AsnEncoding, 0, 1, kPara, 0});
    assert(one != 0);
    const uint64_t onesimple = g.U64(g.U64(one + 16));
    assert(g.Der(g.U64(g.U64(g.U64(onesimple + 16)) + 8)) == g.Der(root));
    assert(g.C("CertFindChainInStore", {store, kX509AsnEncoding, 0, 1, kPara, one}) == 0 && g.LastError() == kCryptENotFound);
    assert(g.C("CertFindChainInStore", {store, kX509AsnEncoding, 0, 7, kPara, 0}) == 0);
    assert(g.C("CertFreeCertificateContext", {root}) == 1);
}

// Writes CERT_NAME_INFO { 1 RDN { 1 ATTR { oid, type, value } } } at `at` (oid string and value follow it) and returns its VA.
uint64_t NameInfo(Guest& g, uint64_t at, const char* oid, uint32_t type, const std::vector<uint8_t>& value) {
    const uint64_t info = at, rdn = at + 0x10, attr = at + 0x20, oidva = at + 0x40, val = at + 0x80;
    g.Ascii(oidva, oid);
    if (!value.empty()) assert(g.ex->WriteMem(val, value.data(), value.size()));
    assert(g.ex->WriteU32(info, 1) && g.ex->WriteU64(info + 8, rdn));
    assert(g.ex->WriteU32(rdn, 1) && g.ex->WriteU64(rdn + 8, attr));
    assert(g.ex->WriteU64(attr, oidva) && g.ex->WriteU32(attr + 8, type) && g.ex->WriteU32(attr + 16, static_cast<uint32_t>(value.size())) &&
           g.ex->WriteU64(attr + 24, val));
    return info;
}

std::vector<uint8_t> Wide(const char16_t* s) {
    std::vector<uint8_t> v;
    for (; *s; ++s) { v.push_back(static_cast<uint8_t>(*s & 0xFF)); v.push_back(static_cast<uint8_t>(*s >> 8)); }
    return v;
}

// CryptEncodeObjectEx(X509_NAME) exactly as PartyWin.dll calls it (rva 0x2d5d39): CN as CERT_RDN_UTF8_STRING from a wide string.
std::vector<uint8_t> EncodeCn(Guest& g, const char16_t* cn) {
    const uint64_t info = NameInfo(g, kPara, "2.5.4.3", 13, Wide(cn));
    assert(g.ex->WriteU32(kCb, 0));
    assert(g.C("CryptEncodeObjectEx", {0x10001, 7, info, 0, 0, 0, kCb}) == 1); // size query
    const uint32_t need = g.U32(kCb);
    assert(g.ex->WriteU32(kCb, need - 1));
    assert(g.C("CryptEncodeObjectEx", {0x10001, 7, info, 0, 0, kBuf, kCb}) == 0 && g.LastError() == kErrorMoreData && g.U32(kCb) == need);
    assert(g.ex->WriteU32(kCb, 0x1000));
    assert(g.C("CryptEncodeObjectEx", {0x10001, 7, info, 0, 0, kBuf, kCb}) == 1 && g.U32(kCb) == need);
    return g.R(kBuf, need);
}

void TestEncodeName() {
    Guest g;
    // "Pä" -> UTF-8 50 C3 A4
    const std::vector<uint8_t> der = EncodeCn(g, u"P\u00e4");
    const std::vector<uint8_t> want = {0x30, 0x0E, 0x31, 0x0C, 0x30, 0x0A, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0C, 0x03, 0x50, 0xC3, 0xA4};
    assert(der == want);
    // X509_UNICODE_NAME with a printable string, NUL-terminated (cbData 0), and the ALLOC flag.
    const std::vector<uint8_t> w = Wide(u"AB");
    std::vector<uint8_t> wz = w; wz.push_back(0); wz.push_back(0);
    const uint64_t info = NameInfo(g, kPara, "2.5.4.6", 4, wz);
    assert(g.ex->WriteU32(kPara + 0x30, 0)); // cbData = 0
    assert(g.C("CryptEncodeObjectEx", {1, 20, info, 0x8000, 0, kPtr, kCb}) == 1);
    const std::vector<uint8_t> want2 = {0x30, 0x0D, 0x31, 0x0B, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13, 0x02, 'A', 'B'};
    assert(g.U32(kCb) == want2.size() && g.R(g.U64(kPtr), want2.size()) == want2);
    // Unsupported struct type: ERROR_FILE_NOT_FOUND.
    assert(g.C("CryptEncodeObjectEx", {1, 9999, info, 0, 0, kBuf, kCb}) == 0 && g.LastError() == kErrorFileNotFound);
}

void SystemTime(Guest& g, uint64_t va, uint16_t y, uint16_t mo, uint16_t d) {
    const uint16_t st[8] = {y, mo, 0, d, 12, 30, 15, 0};
    assert(g.ex->WriteMem(va, st, sizeof st));
}

void TestSelfSigned() {
    Guest g;
    const std::vector<uint8_t> name = EncodeCn(g, u"Microsoft Unified Security Test");
    assert(g.ex->WriteMem(kDer, name.data(), name.size()));
    assert(g.ex->WriteU32(kPtr, static_cast<uint32_t>(name.size())) && g.ex->WriteU64(kPtr + 8, kDer));
    SystemTime(g, kTime, 2026, 12, 20);
    SystemTime(g, kTime + 0x20, 2027, 6, 18);
    // As PartyWin.dll (rva 0x2d5a10): no key, flags 0, no prov info, default algorithm, start / end, no extensions.
    const uint64_t ctx = g.C("CertCreateSelfSignCertificate", {0, kPtr, 0, 0, 0, kTime, kTime + 0x20, 0});
    assert(ctx != 0);
    const std::vector<uint8_t> der = g.Der(ctx);
    assert(g.Name(ctx, 4) == u"Microsoft Unified Security Test");          // subject
    assert(g.Name(ctx, 4, 1) == u"Microsoft Unified Security Test");       // issuer
    const uint64_t info = g.U64(ctx + 24);
    assert(g.U32(info) == 2);                                              // CERT_V3
    assert(g.ex->ReadCString(g.U64(info + 24)) == "1.2.840.113549.1.1.5"); // sha1RSA
    assert(g.ex->ReadCString(g.U64(info + 96)) == "1.2.840.113549.1.1.1"); // rsaEncryption
    assert(g.U32(info + 8) == 16);                                         // 16-byte serial
    // Validity: 2026-12-20 12:30:15Z .. 2027-06-18 12:30:15Z (FILETIME).
    const uint64_t nb = g.U64(info + 64), na = g.U64(info + 72);
    assert(nb == (1797769815ull + 11644473600ull) * 10000000ull);
    assert(na == (1813321815ull + 11644473600ull) * 10000000ull);
    uint64_t t = nb - 1;
    assert(g.ex->WriteU64(kExtra, t));
    assert(static_cast<int32_t>(g.C("CertVerifyTimeValidity", {kExtra, info})) == -1);
    assert(g.ex->WriteU64(kExtra, nb + 1));
    assert(static_cast<int32_t>(g.C("CertVerifyTimeValidity", {kExtra, info})) == 0);
    assert(g.ex->WriteU64(kExtra, na + 1));
    assert(static_cast<int32_t>(g.C("CertVerifyTimeValidity", {kExtra, info})) == 1);
    // The signature verifies with the certificate's own public key.
    CFDataRef d = CFDataCreate(nullptr, der.data(), static_cast<CFIndex>(der.size()));
    SecCertificateRef sc = SecCertificateCreateWithData(nullptr, d);
    assert(sc);
    SecPolicyRef pol = SecPolicyCreateBasicX509();
    SecTrustRef trust = nullptr;
    assert(SecTrustCreateWithCertificates(sc, pol, &trust) == errSecSuccess);
    const void* anchor_v[1] = {sc};
    CFArrayRef anchors = CFArrayCreate(nullptr, anchor_v, 1, &kCFTypeArrayCallBacks);
    SecTrustSetAnchorCertificates(trust, anchors);
    CFDateRef when = CFDateCreate(nullptr, 1798000000.0 - kCFAbsoluteTimeIntervalSince1970);
    SecTrustSetVerifyDate(trust, when);
    assert(SecTrustEvaluateWithError(trust, nullptr)); // self-signed anchor: the signature must be valid
    CFRelease(when); CFRelease(anchors); CFRelease(trust); CFRelease(pol); CFRelease(sc); CFRelease(d);
    // The key stays with the context (Schannel needs it).
    std::vector<uint8_t> der2, priv;
    assert(macky::X64Crypt32ContextCert(*g.ex, ctx, der2, &priv) && der2 == der && priv.size() > 1000);
    // CryptHashCertificate2 "SHA256" over the DER (PartyWin's thumbprint, rva 0x2d55ad).
    g.Str(kName, u"SHA256");
    assert(g.ex->WriteU32(kCb, 32));
    assert(g.C("CryptHashCertificate2", {kName, 0, 0, g.U64(ctx + 8), g.U32(ctx + 16), kBuf, kCb}) == 1 && g.U32(kCb) == 32);
    std::vector<uint8_t> h(32);
    CC_SHA256(der.data(), static_cast<CC_LONG>(der.size()), h.data());
    assert(g.R(kBuf, 32) == h);
    assert(g.ex->WriteU32(kCb, 16));
    assert(g.C("CryptHashCertificate2", {kName, 0, 0, g.U64(ctx + 8), g.U32(ctx + 16), kBuf, kCb}) == 0 && g.LastError() == kErrorMoreData);
    g.Str(kName, u"FOO");
    assert(g.C("CryptHashCertificate2", {kName, 0, 0, g.U64(ctx + 8), g.U32(ctx + 16), kBuf, kCb}) == 0 && g.LastError() == 0x80090008u);
    // Defaults: start now, end one year later.
    const uint64_t ctx2 = g.C("CertCreateSelfSignCertificate", {0, kPtr, 0, 0, 0, 0, 0, 0});
    assert(ctx2 && ctx2 != ctx);
    const uint64_t info2 = g.U64(ctx2 + 24);
    const uint64_t span = g.U64(info2 + 72) - g.U64(info2 + 64);
    assert(span >= 365ull * 86400 * 10000000ull && span <= 366ull * 86400 * 10000000ull);
    assert(g.Der(ctx2) != der); // fresh key and serial
    // Existing key containers are not supported (logged).
    assert(g.C("CertCreateSelfSignCertificate", {0x1234, kPtr, 0, 0, 0, 0, 0, 0}) == 0 && g.LastError() == kErrorNotSupported);
    assert(g.C("CertFreeCertificateContext", {ctx}) == 1 && g.C("CertFreeCertificateContext", {ctx2}) == 1);
}

void TestCollection() {
    Guest g;
    // As PartyWin.dll (rva 0x2d6804 / 0x2d68ae / 0x2d68cc): a collection over "My" and "Root".
    const uint64_t coll = g.C("CertOpenStore", {kCertStoreProvCollection, 0, 0, 4, 0});
    assert(coll);
    const uint64_t root = g.OpenSystem(u"Root", kSystemStoreCurrentUser | 0xC004);
    const uint64_t my = g.OpenSystem(u"My", kSystemStoreCurrentUser | 0xC004);
    assert(root && my);
    assert(g.C("CertAddStoreToCollection", {coll, my, 0, 0}) == 1);
    assert(g.C("CertAddStoreToCollection", {coll, root, 0, 0}) == 1);
    assert(g.C("CertAddStoreToCollection", {root, my, 0, 0}) == 0 && g.LastError() == kErrorInvalidHandle); // not a collection
    assert(g.C("CertCloseStore", {root, 0}) == 1 && g.C("CertCloseStore", {my, 0}) == 1);
    unsigned n = 0;
    uint64_t c = 0, first = 0;
    std::vector<uint8_t> first_der;
    while ((c = g.C("CertEnumCertificatesInStore", {coll, c})) != 0) {
        if (!first) { first = g.C("CertDuplicateCertificateContext", {c}); first_der = g.Der(c); }
        ++n;
    }
    assert(n == macky::X64Crypt32RootCount());
    // Find by SHA-1 (CERT_FIND_SHA1_HASH, as PartyWin rva 0x2d64d6) over the siblings.
    const std::vector<uint8_t> h = Sha1(first_der);
    assert(g.ex->WriteMem(kExtra, h.data(), h.size()));
    assert(g.ex->WriteU32(kPara, 20) && g.ex->WriteU64(kPara + 8, kExtra));
    const uint64_t f = g.C("CertFindCertificateInStore", {coll, 0x10001, 0, 0x10000, kPara, 0});
    assert(f && g.Der(f) == first_der);
    assert(g.C("CertFreeCertificateContext", {f}) == 1 && g.C("CertFreeCertificateContext", {first}) == 1);
    assert(g.C("CertCloseStore", {coll, 0}) == 1);
}

void TestExports() {
    Guest g;
    assert(g.ex->AddLoaderModule("crypt32.dll"));
    assert(g.ex->Run(kCode, 0).reason == X64StopReason::Returned);
    assert(g.ex->LoaderModuleBase("crypt32.dll") != 0);
    assert(macky::X64Crypt32Exports("kernel32.dll") == nullptr);
    unsigned n = 0;
    for (const char* const* p = macky::X64Crypt32Exports("crypt32.dll"); *p; ++p) ++n;
    assert(n >= 12); // the twelve AoMRT_s.exe imports and their neighbours
}

} // namespace

int main() {
    TestRootStore();
    TestOtherStores();
    TestContextApis();
    TestChains();
    TestEncodeName();
    TestSelfSigned();
    TestCollection();
    TestExports();
    std::puts("[x64_crypt32] ROOT/CA/MY/memory stores, contexts, names, properties, find, chains, chain policy, X509_NAME, self-signed, collections OK");
    return 0;
}
