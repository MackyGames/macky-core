// SspiCli / Schannel DTLS shims: credentials over crypt32 self-signed certificates, an in-memory client <-> server handshake
// through InitializeSecurityContextW / AcceptSecurityContext (fragments, retransmission), stream sizes, remote certificates,
// EncryptMessage / DecryptMessage round trips (EXTRA, replay) and shutdown. The calls mirror PartyWin.dll (PlayFab Party).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_crypt32.hpp"
#include "macky/x64_recomp/x64_shims_sspi.hpp"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;
using namespace macky::sspi;
using Bytes = std::vector<uint8_t>;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x100000, kDataSize = 0x100000;

struct Guest {
    std::unique_ptr<X64HybridExecutor> ex = std::make_unique<X64HybridExecutor>();
    uint64_t next = kData;
    Guest() {
        assert(ex->Reset());
        assert(ex->MapRegion(kCode, 0x1000, "code"));
        assert(ex->MapRegion(kData, kDataSize, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(*ex, cfg);
        const uint8_t r = 0xC3;
        assert(ex->WriteMem(kCode, &r, 1));
        assert(ex->Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Alloc(size_t n) {
        const uint64_t va = next;
        next += (n + 15) & ~size_t(15);
        assert(next <= kData + kDataSize);
        return va;
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex->CallGuest(ex->AddImportTrampoline(dll, fn), a);
        assert(!ex->GuestCallFailed());
        return r;
    }
    uint64_t C(const char* fn, std::initializer_list<uint64_t> a) { return Call("crypt32.dll", fn, a); }
    uint32_t S(const char* fn, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(Call("SspiCli.dll", fn, a)); }
    uint64_t Wide(const char16_t* s) {
        const size_t n = std::char_traits<char16_t>::length(s) + 1;
        const uint64_t va = Alloc(2 * n);
        assert(ex->WriteMem(va, s, 2 * n));
        return va;
    }
    uint64_t Put(const Bytes& b) { const uint64_t va = Alloc(b.size() + 1); assert(b.empty() || ex->WriteMem(va, b.data(), b.size())); return va; }
    Bytes R(uint64_t va, size_t n) { Bytes v(n); assert(n == 0 || ex->ReadMem(va, v.data(), n)); return v; }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex->ReadU64(va, v)); return v; }
    uint32_t U32(uint64_t va) { uint32_t v = 0; assert(ex->ReadU32(va, v)); return v; }
    void W32(uint64_t va, uint32_t v) { assert(ex->WriteU32(va, v)); }
    void W64(uint64_t va, uint64_t v) { assert(ex->WriteU64(va, v)); }
};

// CN=<name> self-signed certificate, as PartyWin.dll creates it (rva 0x2d5c30 / 0x2d5a10).
uint64_t SelfSigned(Guest& g, const char16_t* cn) {
    const uint64_t value = g.Wide(cn);
    const uint64_t oid = g.Alloc(16);
    assert(g.ex->WriteMem(oid, "2.5.4.3", 8));
    const uint64_t attr = g.Alloc(32), rdn = g.Alloc(16), info = g.Alloc(16), cb = g.Alloc(8), out = g.Alloc(512), blob = g.Alloc(16);
    g.W64(attr, oid); g.W32(attr + 8, 13); g.W32(attr + 16, static_cast<uint32_t>(2 * std::char_traits<char16_t>::length(cn))); g.W64(attr + 24, value);
    g.W32(rdn, 1); g.W64(rdn + 8, attr);
    g.W32(info, 1); g.W64(info + 8, rdn);
    g.W32(cb, 512);
    assert(g.C("CryptEncodeObjectEx", {0x10001, 7, info, 0, 0, out, cb}) == 1);
    g.W32(blob, g.U32(cb)); g.W64(blob + 8, out);
    const uint64_t ctx = g.C("CertCreateSelfSignCertificate", {0, blob, 0, 0, 0, 0, 0, 0});
    assert(ctx);
    return ctx;
}

Bytes CertDer(Guest& g, uint64_t ctx) { return g.R(g.U64(ctx + 8), g.U32(ctx + 16)); }

// SCHANNEL_CRED version 4 with one certificate, as PartyWin.dll fills it (rva 0x2d4d4b..0x2d4e18).
uint64_t Credential(Guest& g, uint64_t cert, uint32_t protocols, bool server) {
    const uint64_t pcert = g.Alloc(8), sc = g.Alloc(80), handle = g.Alloc(16), expiry = g.Alloc(8);
    g.W64(pcert, cert);
    g.W32(sc, 4);
    g.W32(sc + 4, cert ? 1 : 0);
    g.W64(sc + 8, pcert);
    g.W32(sc + 56, protocols);
    g.W32(sc + 72, kSchCredManualCredValidation);
    const uint64_t pkg = g.Wide(u"Microsoft Unified Security Protocol Provider");
    assert(g.S("AcquireCredentialsHandleW", {0, pkg, server ? 1u : 2u, 0, sc, 0, 0, handle, expiry}) == kSecEOk);
    return handle;
}

struct Side {
    bool server = false;
    uint64_t cred = 0, ctx = 0, attr = 0, expiry = 0;
    bool has_ctx = false, done = false;
    uint32_t last = 0;
    uint32_t req = 0;
    uint16_t mtu = 300;
    std::deque<Bytes> inbox;
};

// One ISC / ASC call; returns the status and appends the output token (if any) to `sent`.
uint32_t Step(Guest& g, Side& s, const Bytes* datagram, std::deque<Bytes>& sent) {
    // Input: TOKEN (datagram) + EMPTY (for EXTRA) + DTLS_MTU.
    const uint64_t mtu = g.Alloc(2);
    assert(g.ex->WriteMem(mtu, &s.mtu, 2));
    const uint64_t inb = g.Alloc(48), ind = g.Alloc(16);
    uint32_t n = 0;
    if (datagram) {
        g.W32(inb, static_cast<uint32_t>(datagram->size())); g.W32(inb + 4, kBufferToken); g.W64(inb + 8, g.Put(*datagram));
        g.W32(inb + 16, 0); g.W32(inb + 20, kBufferEmpty); g.W64(inb + 24, 0);
        n = 2;
    }
    g.W32(inb + 16 * n, 2); g.W32(inb + 16 * n + 4, kBufferDtlsMtu); g.W64(inb + 16 * n + 8, mtu);
    ++n;
    g.W32(ind, 0); g.W32(ind + 4, n); g.W64(ind + 8, inb);
    // Output: TOKEN (caller's 2 KiB) + ALERT.
    const uint64_t tok = g.Alloc(2048), alert = g.Alloc(512), outb = g.Alloc(32), outd = g.Alloc(16);
    g.W32(outb, 2048); g.W32(outb + 4, kBufferToken); g.W64(outb + 8, tok);
    g.W32(outb + 16, 512); g.W32(outb + 20, kBufferAlert); g.W64(outb + 24, alert);
    g.W32(outd, 0); g.W32(outd + 4, 2); g.W64(outd + 8, outb);
    uint32_t st;
    if (s.server)
        st = g.S("AcceptSecurityContext", {s.cred, s.has_ctx ? s.ctx : 0, ind, s.req, 0x10, s.ctx, outd, s.attr, s.expiry});
    else
        st = g.S("InitializeSecurityContextW", {s.cred, s.has_ctx ? s.ctx : 0, 0, s.req, 0, 0x10, ind, 0, s.ctx, outd, s.attr, s.expiry});
    if (st == kSecEOk || st == kSecIContinueNeeded || st == kSecIMessageFragment) s.has_ctx = true;
    const uint32_t cb = g.U32(outb);
    if (cb) {
        assert(g.U64(outb + 8) == tok); // the caller's buffer, not an allocation
        assert(cb <= s.mtu);
        sent.push_back(g.R(tok, cb));
    }
    s.last = st;
    if (st == kSecEOk) s.done = true;
    return st;
}

// Steps until the side has nothing more to hand out (SEC_I_MESSAGE_FRAGMENT -> call again without input).
uint32_t Pump(Guest& g, Side& s, const Bytes* datagram, std::deque<Bytes>& sent) {
    uint32_t st = Step(g, s, datagram, sent);
    while (st == kSecIMessageFragment) st = Step(g, s, nullptr, sent);
    assert(st == kSecEOk || st == kSecIContinueNeeded);
    return st;
}

struct Pair {
    Guest g;
    uint64_t ccert = 0, scert = 0;
    Side c, s;
    Pair() {
        ccert = SelfSigned(g, u"Party client");
        scert = SelfSigned(g, u"Party server");
        c.cred = Credential(g, ccert, kSpProtDtls10Client | kSpProtDtls12Client, false);
        s.cred = Credential(g, scert, kSpProtDtls10Server | kSpProtDtls12Server, true);
        s.server = true;
        for (Side* x : {&c, &s}) { x->ctx = g.Alloc(16); x->attr = g.Alloc(8); x->expiry = g.Alloc(8); }
        c.req = 0x8449C; // PartyWin rva 0x2da237: MANUAL_CRED_VALIDATION | EXTENDED_ERROR | DATAGRAM | USE_SUPPLIED_CREDS | CONF | SEQ | REPLAY
        s.req = 0x841E;  // rva 0x2da1e8: EXTENDED_ERROR | DATAGRAM | CONF | SEQ | REPLAY | MUTUAL_AUTH
    }
    // Full handshake; `drop_client_flight` loses the client's second flight once to exercise retransmission.
    void Handshake(bool drop_client_flight) {
        Pump(g, c, nullptr, s.inbox); // ClientHello
        assert(!s.inbox.empty());
        bool dropped = false;
        for (int round = 0; round < 40 && !(c.done && s.done); ++round) {
            while (!s.inbox.empty()) {
                Bytes d = s.inbox.front();
                s.inbox.pop_front();
                Pump(g, s, &d, c.inbox);
            }
            while (!c.inbox.empty()) {
                Bytes d = c.inbox.front();
                c.inbox.pop_front();
                Pump(g, c, &d, s.inbox);
            }
            if (drop_client_flight && !dropped && s.inbox.size() > 0 && !c.done) {
                s.inbox.clear(); // lost in transit
                dropped = true;
                // The caller's timer: nothing before OpenSSL's 1 s timer, the whole flight again after it.
                std::deque<Bytes> early;
                Pump(g, c, nullptr, early);
                assert(early.empty());
                std::this_thread::sleep_for(std::chrono::milliseconds(1150));
                Pump(g, c, nullptr, s.inbox);
                assert(!s.inbox.empty());
            }
        }
        assert(c.done && s.done);
        assert(!drop_client_flight || dropped);
    }
};

void TestHandshakeAndMessages() {
    Pair p;
    Guest& g = p.g;
    p.Handshake(false);
    assert((p.g.U32(p.c.attr) & 0x400) && (p.g.U32(p.s.attr) & 0x2)); // DATAGRAM, MUTUAL_AUTH honoured
    // Stream sizes (PartyWin rva 0x2db745).
    const uint64_t sizes = g.Alloc(20);
    assert(g.S("QueryContextAttributesW", {p.c.ctx, kAttrStreamSizes, sizes}) == kSecEOk);
    const uint32_t header = g.U32(sizes), trailer = g.U32(sizes + 4);
    assert(header >= 13 && trailer >= 16 && g.U32(sizes + 8) == 16384);
    // Remote certificates (rva 0x2db93b / 0x2d7e91): each side sees the other's self-signed certificate.
    const uint64_t pr = g.Alloc(8);
    assert(g.S("QueryContextAttributesW", {p.c.ctx, kAttrRemoteCertContext, pr}) == kSecEOk);
    const uint64_t srv_seen = g.U64(pr);
    assert(CertDer(g, srv_seen) == CertDer(g, p.scert));
    assert(static_cast<int32_t>(g.C("CertVerifyTimeValidity", {0, g.U64(srv_seen + 24)})) == 0);
    assert(g.C("CertFreeCertificateContext", {srv_seen}) == 1);
    assert(g.S("QueryContextAttributesW", {p.s.ctx, kAttrRemoteCertContext, pr}) == kSecEOk);
    assert(CertDer(g, g.U64(pr)) == CertDer(g, p.ccert));
    assert(g.S("QueryContextAttributesW", {p.s.ctx, 0x77, pr}) == kSecEUnsupportedFunction);
    // EncryptMessage as rva 0x2d8cda: [STREAM_HEADER | DATA | STREAM_TRAILER] contiguous.
    auto encrypt = [&](Side& from, const std::string& text) {
        const uint64_t buf = g.Alloc(header + text.size() + trailer + 64), bufs = g.Alloc(48), desc = g.Alloc(16);
        assert(g.ex->WriteMem(buf + header, text.data(), text.size()));
        g.W32(bufs, header); g.W32(bufs + 4, kBufferStreamHeader); g.W64(bufs + 8, buf);
        g.W32(bufs + 16, static_cast<uint32_t>(text.size())); g.W32(bufs + 20, kBufferData); g.W64(bufs + 24, buf + header);
        g.W32(bufs + 32, trailer); g.W32(bufs + 36, kBufferStreamTrailer); g.W64(bufs + 40, buf + header + text.size());
        g.W32(desc, 0); g.W32(desc + 4, 3); g.W64(desc + 8, bufs);
        assert(g.S("EncryptMessage", {from.ctx, 0, desc, 0}) == kSecEOk);
        const uint32_t total = g.U32(bufs) + g.U32(bufs + 16) + g.U32(bufs + 32);
        Bytes rec = g.R(buf, total);
        assert(rec.size() > text.size() && std::string(rec.begin() + header, rec.begin() + header + text.size()) != text); // ciphertext
        return rec;
    };
    // DecryptMessage as rva 0x2d8440: DATA (datagram) + 3 EMPTY + ALERT. Returns {status, plaintext, extra bytes}.
    struct Dec { uint32_t status; std::string text; Bytes extra; };
    auto decrypt = [&](Side& to, const Bytes& dg) {
        const uint64_t buf = g.Put(dg), bufs = g.Alloc(80), desc = g.Alloc(16), alert = g.Alloc(64);
        g.W32(bufs, static_cast<uint32_t>(dg.size())); g.W32(bufs + 4, kBufferData); g.W64(bufs + 8, buf);
        for (int i = 1; i < 4; ++i) { g.W32(bufs + 16 * i, 0); g.W32(bufs + 16 * i + 4, kBufferEmpty); g.W64(bufs + 16 * i + 8, 0); }
        g.W32(bufs + 64, 64); g.W32(bufs + 68, kBufferAlert); g.W64(bufs + 72, alert);
        g.W32(desc, 0); g.W32(desc + 4, 5); g.W64(desc + 8, bufs);
        Dec d;
        d.status = g.S("DecryptMessage", {to.ctx, desc, 0, 0});
        for (int i = 0; i < 4; ++i) {
            const uint32_t cb = g.U32(bufs + 16 * i), type = g.U32(bufs + 16 * i + 4);
            const uint64_t pv = g.U64(bufs + 16 * i + 8);
            if (type == kBufferData) { const Bytes t = g.R(pv, cb); d.text.assign(t.begin(), t.end()); }
            if (type == kBufferExtra) d.extra = g.R(pv, cb);
        }
        assert(g.U32(bufs + 68) == kBufferAlert); // untouched
        return d;
    };
    const Bytes r1 = encrypt(p.c, "hello from the client");
    Dec d1 = decrypt(p.s, r1);
    assert(d1.status == kSecEOk && d1.text == "hello from the client" && d1.extra.empty());
    const Bytes r2 = encrypt(p.s, "and back");
    Dec d2 = decrypt(p.c, r2);
    assert(d2.status == kSecEOk && d2.text == "and back");
    // Two records in one datagram: the first comes back, the second as EXTRA.
    const Bytes a = encrypt(p.c, "first"), b = encrypt(p.c, "second");
    Bytes both = a;
    both.insert(both.end(), b.begin(), b.end());
    Dec d3 = decrypt(p.s, both);
    assert(d3.status == kSecEOk && d3.text == "first" && d3.extra == b);
    Dec d4 = decrypt(p.s, d3.extra);
    assert(d4.status == kSecEOk && d4.text == "second" && d4.extra.empty());
    // A replayed record is dropped without data and without error.
    Dec d5 = decrypt(p.s, r1);
    assert(d5.status == kSecEOk && d5.text.empty());
    // Shutdown (ApplyControlToken SCHANNEL_SHUTDOWN): the next ISC emits close_notify, the peer sees SEC_I_CONTEXT_EXPIRED.
    const uint64_t code = g.Alloc(4), tb = g.Alloc(16), td = g.Alloc(16);
    g.W32(code, 1);
    g.W32(tb, 4); g.W32(tb + 4, kBufferToken); g.W64(tb + 8, code);
    g.W32(td, 0); g.W32(td + 4, 1); g.W64(td + 8, tb);
    assert(g.S("ApplyControlToken", {p.c.ctx, td}) == kSecEOk);
    std::deque<Bytes> bye;
    assert(Step(g, p.c, nullptr, bye) == kSecEOk && bye.size() == 1);
    Dec d6 = decrypt(p.s, bye.front());
    assert(d6.status == kSecIContextExpired);
    assert(g.S("DeleteSecurityContext", {p.c.ctx}) == kSecEOk && g.S("DeleteSecurityContext", {p.c.ctx}) == kSecEInvalidHandle);
    assert(g.S("DeleteSecurityContext", {p.s.ctx}) == kSecEOk);
    assert(g.S("FreeCredentialsHandle", {p.c.cred}) == kSecEOk && g.S("FreeCredentialsHandle", {p.s.cred}) == kSecEOk);
}

void TestRetransmission() {
    Pair p;
    p.Handshake(true);
}

void TestRefusals() {
    Guest g;
    const uint64_t handle = g.Alloc(16), sc = g.Alloc(80);
    // Unknown package.
    assert(g.S("AcquireCredentialsHandleW", {0, g.Wide(u"Kerberos"), 2, 0, 0, 0, 0, handle, 0}) == kSecESecpkgNotFound);
    // TLS-only protocols (not DTLS).
    g.W32(sc, 4); g.W32(sc + 56, 0x800);
    const uint64_t pkg = g.Wide(u"Microsoft Unified Security Protocol Provider");
    assert(g.S("AcquireCredentialsHandleW", {0, pkg, 2, 0, sc, 0, 0, handle, 0}) == kSecEAlgorithmMismatch);
    // A DTLS server without a certificate.
    g.W32(sc + 56, kSpProtDtls12Server);
    assert(g.S("AcquireCredentialsHandleW", {0, pkg, 1, 0, sc, 0, 0, handle, 0}) == kSecENoCredentials);
    // PSK-only is a logged gap.
    g.W32(sc + 56, kSpProtDtls12Client); g.W32(sc + 72, kSchUsePresharedKeyOnly);
    assert(g.S("AcquireCredentialsHandleW", {0, pkg, 2, 0, sc, 0, 0, handle, 0}) == kSecEUnsupportedFunction);
    // Bad handles.
    g.W64(handle, 99); g.W64(handle + 8, 1);
    assert(g.S("FreeCredentialsHandle", {handle}) == kSecEInvalidHandle);
    assert(g.S("DeleteSecurityContext", {handle}) == kSecEInvalidHandle);
}

} // namespace

int main() {
    if (!macky::X64SspiHasDtls()) {
        std::puts("[x64_sspi] built without OpenSSL: Schannel DTLS refused (skipped)");
        return 0;
    }
    TestRefusals();
    TestHandshakeAndMessages();
    TestRetransmission();
    std::puts("[x64_sspi] Schannel DTLS credentials, handshake (fragments, retransmission), stream sizes, remote certs, encrypt/decrypt, shutdown OK");
    return 0;
}
