// SspiCli.dll / secur32.dll: Schannel DTLS over OpenSSL 3 (see the header).

#include "macky/x64_recomp/x64_shims_sspi.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crypt32.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#if MACKY_HAS_OPENSSL
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

namespace macky {

namespace {

using namespace sspi;
using E = X64HybridExecutor;
using Bytes = std::vector<uint8_t>;

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[X64CpuState::RAX] = v; }

std::string ReadWide(E& e, uint64_t va) {
    std::string out;
    for (size_t i = 0; va && i < 1024; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2) || !c) break;
        out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return out;
}

std::string ReadAnsi(E& e, uint64_t va) {
    std::string out;
    for (size_t i = 0; va && i < 1024; ++i) {
        uint8_t c = 0;
        if (!e.ReadMem(va + i, &c, 1) || !c) break;
        out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool IsSchannel(const std::string& package) {
    const std::string p = Lower(package);
    return p == "microsoft unified security protocol provider" || p == "schannel" || p == "default tls ssp";
}

// SecBuffer (x64): { ULONG cbBuffer; ULONG BufferType; void* pvBuffer } = 16 bytes; SecBufferDesc { ULONG ver, cBuffers; SecBuffer* }.
struct Buf {
    uint32_t cb = 0, type = 0;
    uint64_t pv = 0;
    uint64_t at = 0; // VA of the SecBuffer itself
    uint32_t Type() const { return type & 0x0FFFFFFF; } // SECBUFFER_ATTRMASK bits (READONLY...) above
};

bool ReadDesc(E& e, uint64_t desc, std::vector<Buf>& out) {
    out.clear();
    if (!desc) return true;
    uint32_t n = 0;
    uint64_t p = 0;
    if (!e.ReadU32(desc + 4, n) || !e.ReadU64(desc + 8, p) || n > 64) return false;
    for (uint32_t i = 0; i < n; ++i) {
        Buf b;
        b.at = p + 16ull * i;
        if (!e.ReadU32(b.at, b.cb) || !e.ReadU32(b.at + 4, b.type) || !e.ReadU64(b.at + 8, b.pv)) return false;
        out.push_back(b);
    }
    return true;
}

bool WriteBuf(E& e, const Buf& b) { return e.WriteU32(b.at, b.cb) && e.WriteU32(b.at + 4, b.type) && e.WriteU64(b.at + 8, b.pv); }

Buf* Find(std::vector<Buf>& v, uint32_t type) {
    for (Buf& b : v) if (b.Type() == type) return &b;
    return nullptr;
}

constexpr uint64_t kCredMagic = 0x4D43524544000000ull, kCtxtMagic = 0x4D43545854000000ull; // "MCRED" / "MCTXT"

#if MACKY_HAS_OPENSSL

struct Cred {
    bool server = false;
    uint32_t protocols = 0, flags = 0;
    Bytes cert_der, key;
};

struct Ctx {
    std::shared_ptr<Cred> cred;
    SSL_CTX* sctx = nullptr;
    SSL* ssl = nullptr;
    BIO* rbio = nullptr; // owned by ssl
    BIO* wbio = nullptr;
    bool server = false, done = false, failed = false, shutdown_requested = false, mutual = false, manual = true;
    uint32_t req = 0;
    uint16_t mtu = 1200;
    std::deque<Bytes> queue; // datagrams not handed out yet
    Bytes peer_der;
    ~Ctx() {
        if (ssl) SSL_free(ssl);
        if (sctx) SSL_CTX_free(sctx);
    }
};

struct State {
    std::mutex mu;
    uint64_t next = 1;
    std::map<uint64_t, std::shared_ptr<Cred>> creds;
    std::map<uint64_t, std::shared_ptr<Ctx>> ctxs;
    std::map<uint64_t, uint32_t> allocations; // FreeContextBuffer
    bool logged_handshake = false;
};

std::string SslErrors() {
    std::string s;
    char buf[256];
    while (unsigned long err = ERR_get_error()) {
        ERR_error_string_n(err, buf, sizeof buf);
        if (!s.empty()) s += "; ";
        s += buf;
    }
    return s.empty() ? "no OpenSSL error" : s;
}

int AcceptAnyPeer(int, X509_STORE_CTX*) { return 1; } // manual validation: the caller checks the certificate itself

// Record overhead of the negotiated suite: explicit nonce / IV in front of the data, tag (+ MAC and padding) behind it.
void RecordOverhead(SSL* ssl, uint32_t& header, uint32_t& trailer, uint32_t& block) {
    header = 13; // DTLS record header
    trailer = 0;
    block = 0;
    const SSL_CIPHER* c = SSL_get_current_cipher(ssl);
    if (!c) return;
    const EVP_CIPHER* evp = EVP_get_cipherbynid(SSL_CIPHER_get_cipher_nid(c));
    if (!evp) return;
    const int mode = EVP_CIPHER_get_mode(evp);
    if (mode == EVP_CIPH_GCM_MODE || mode == EVP_CIPH_CCM_MODE) { header += 8; trailer = 16; return; }
    if (SSL_CIPHER_is_aead(c)) { trailer = 16; return; } // ChaCha20-Poly1305: implicit nonce
    block = static_cast<uint32_t>(EVP_CIPHER_get_block_size(evp));
    header += static_cast<uint32_t>(EVP_CIPHER_get_iv_length(evp)); // DTLS 1.0/1.2 CBC: explicit IV
    const EVP_MD* md = EVP_get_digestbynid(SSL_CIPHER_get_digest_nid(c));
    trailer = static_cast<uint32_t>(md ? EVP_MD_get_size(md) : 0) + block; // MAC + up to one block of padding
}

void Drain(Ctx& c) {
    for (;;) {
        const size_t pending = BIO_ctrl_pending(c.wbio);
        if (pending == 0) break;
        Bytes d(std::max<size_t>(pending, 65536));
        const int n = BIO_read(c.wbio, d.data(), static_cast<int>(d.size()));
        if (n <= 0) break;
        d.resize(static_cast<size_t>(n));
        c.queue.push_back(std::move(d));
    }
}

#endif // MACKY_HAS_OPENSSL

const char* const* ExportList() {
    static const char* const kList[] = {"AcquireCredentialsHandleW", "AcquireCredentialsHandleA", "FreeCredentialsHandle",
                                        "InitializeSecurityContextW", "InitializeSecurityContextA", "AcceptSecurityContext",
                                        "DeleteSecurityContext", "QueryContextAttributesW", "QueryContextAttributesA",
                                        "EncryptMessage", "DecryptMessage", "FreeContextBuffer", "ApplyControlToken", nullptr};
    return kList;
}

} // namespace

bool X64SspiHasDtls() {
#if MACKY_HAS_OPENSSL
    return true;
#else
    return false;
#endif
}

void RegisterX64SspiShims(X64HybridExecutor& ex) {
    (void)ExportList;
#if !MACKY_HAS_OPENSSL
    auto acquire = [](X64CpuState& cpu, E& e, bool wide) {
        const std::string pkg = wide ? ReadWide(e, e.Arg(1)) : ReadAnsi(e, e.Arg(1));
        std::fprintf(stderr, "[sspi] AcquireCredentialsHandle('%s'): Schannel DTLS needs OpenSSL 3 at build time (MACKY_OPENSSL_ROOT)\n",
                     pkg.c_str());
        Ret(cpu, kSecESecpkgNotFound);
        return true;
    };
    ex.RegisterImport("AcquireCredentialsHandleW", [=](X64CpuState& cpu, E& e) { return acquire(cpu, e, true); });
    ex.RegisterImport("AcquireCredentialsHandleA", [=](X64CpuState& cpu, E& e) { return acquire(cpu, e, false); });
#else
    auto st = std::make_shared<State>();

    auto handle_id = [](E& e, uint64_t ph, uint64_t magic) -> uint64_t {
        uint64_t lo = 0, hi = 0;
        if (!ph || !e.ReadU64(ph, lo) || !e.ReadU64(ph + 8, hi) || hi != magic) return 0;
        return lo;
    };

    // SECURITY_STATUS AcquireCredentialsHandle(principal, package, fCredentialUse, pvLogonId, pAuthData, pGetKeyFn, pvGetKeyArgument,
    //                                          PCredHandle, PTimeStamp)
    auto acquire = [=](X64CpuState& cpu, E& e, bool wide) {
        const uint64_t ppkg = e.Arg(1), auth = e.Arg(4), phcred = e.Arg(7), pexpiry = e.Arg(8);
        const uint32_t use = static_cast<uint32_t>(e.Arg(2));
        const std::string pkg = wide ? ReadWide(e, ppkg) : ReadAnsi(e, ppkg);
        if (!IsSchannel(pkg)) {
            std::fprintf(stderr, "[sspi] AcquireCredentialsHandle: package '%s' is not supported\n", pkg.c_str());
            Ret(cpu, kSecESecpkgNotFound);
            return true;
        }
        if (!phcred || !(use & 3)) { Ret(cpu, kSecENoCredentials); return true; }
        auto cred = std::make_shared<Cred>();
        cred->server = (use & 1) != 0; // SECPKG_CRED_INBOUND
        uint32_t version = 0, ncreds = 0;
        uint64_t pacred = 0;
        if (auth) {
            // SCHANNEL_CRED (x64): dwVersion 0, cCreds 4, paCred 8, hRootStore 16, cMappers 24, aphMappers 32, cSupportedAlgs 40,
            // palgSupportedAlgs 48, grbitEnabledProtocols 56, dwMinimumCipherStrength 60, dwMaximumCipherStrength 64,
            // dwSessionLifespan 68, dwFlags 72, dwCredFormat 76.
            if (!e.ReadU32(auth, version)) return false;
            if (version != 4) {
                std::fprintf(stderr, "[sspi] AcquireCredentialsHandle: credential version %u is not supported (SCHANNEL_CRED 4 only)\n", version);
                Ret(cpu, kSecEUnknownCredentials);
                return true;
            }
            if (!e.ReadU32(auth + 4, ncreds) || !e.ReadU64(auth + 8, pacred) || !e.ReadU32(auth + 56, cred->protocols) ||
                !e.ReadU32(auth + 72, cred->flags)) return false;
        }
        const uint32_t dtls = cred->protocols & (kSpProtDtls10Server | kSpProtDtls10Client | kSpProtDtls12Server | kSpProtDtls12Client);
        if (!dtls) {
            std::fprintf(stderr, "[sspi] AcquireCredentialsHandle: protocols 0x%x without DTLS are not supported (TLS goes through WinHTTP)\n",
                         cred->protocols);
            Ret(cpu, kSecEAlgorithmMismatch);
            return true;
        }
        if (cred->flags & kSchUsePresharedKeyOnly) {
            std::fprintf(stderr, "[sspi] AcquireCredentialsHandle: SCH_USE_PRESHAREDKEY_ONLY (DTLS-PSK) is not implemented\n");
            Ret(cpu, kSecEUnsupportedFunction);
            return true;
        }
        if (ncreds) {
            uint64_t ctx = 0;
            if (!e.ReadU64(pacred, ctx)) return false;
            if (!X64Crypt32ContextCert(e, ctx, cred->cert_der, &cred->key) || cred->key.empty()) {
                std::fprintf(stderr, "[sspi] AcquireCredentialsHandle: the certificate has no private key this module can use\n");
                Ret(cpu, kSecENoCredentials);
                return true;
            }
        } else if (cred->server) {
            Ret(cpu, kSecENoCredentials); // a server needs its certificate
            return true;
        }
        std::lock_guard<std::mutex> lk(st->mu);
        const uint64_t id = st->next++;
        st->creds[id] = cred;
        e.WriteU64(phcred, id);
        e.WriteU64(phcred + 8, kCredMagic);
        if (pexpiry) e.WriteU64(pexpiry, 0x7FFFFFFFFFFFFFFFull);
        std::fprintf(stderr, "[sspi] AcquireCredentialsHandle(Schannel, %s, protocols=0x%x, flags=0x%x, %s)\n", cred->server ? "inbound" : "outbound",
                     cred->protocols, cred->flags, ncreds ? "own certificate" : "no certificate");
        Ret(cpu, kSecEOk);
        return true;
    };
    ex.RegisterImport("AcquireCredentialsHandleW", [=](X64CpuState& cpu, E& e) { return acquire(cpu, e, true); });
    ex.RegisterImport("AcquireCredentialsHandleA", [=](X64CpuState& cpu, E& e) { return acquire(cpu, e, false); });

    ex.RegisterImport("FreeCredentialsHandle", [=](X64CpuState& cpu, E& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        const uint64_t id = handle_id(e, e.Arg(0), kCredMagic);
        Ret(cpu, id && st->creds.erase(id) ? kSecEOk : kSecEInvalidHandle);
        return true;
    });

    // Builds the SSL object for a new context.
    auto new_ctx = [](const std::shared_ptr<Cred>& cred, bool server, std::shared_ptr<Ctx>& out) -> bool {
        auto c = std::make_shared<Ctx>();
        c->cred = cred;
        c->server = server;
        c->sctx = SSL_CTX_new(server ? DTLS_server_method() : DTLS_client_method());
        if (!c->sctx) return false;
        const bool v10 = cred->protocols & (kSpProtDtls10Server | kSpProtDtls10Client);
        const bool v12 = cred->protocols & (kSpProtDtls12Server | kSpProtDtls12Client);
        SSL_CTX_set_min_proto_version(c->sctx, v10 ? DTLS1_VERSION : DTLS1_2_VERSION);
        SSL_CTX_set_max_proto_version(c->sctx, v12 ? DTLS1_2_VERSION : DTLS1_VERSION);
        SSL_CTX_set_security_level(c->sctx, 1);
        SSL_CTX_set_options(c->sctx, SSL_OP_NO_QUERY_MTU | SSL_OP_NO_TICKET);
        SSL_CTX_set_read_ahead(c->sctx, 1);
        if (!cred->cert_der.empty()) {
            const uint8_t* p = cred->cert_der.data();
            X509* x = d2i_X509(nullptr, &p, static_cast<long>(cred->cert_der.size()));
            const uint8_t* k = cred->key.data();
            EVP_PKEY* key = d2i_PrivateKey(EVP_PKEY_RSA, nullptr, &k, static_cast<long>(cred->key.size()));
            const bool ok = x && key && SSL_CTX_use_certificate(c->sctx, x) == 1 && SSL_CTX_use_PrivateKey(c->sctx, key) == 1;
            if (x) X509_free(x);
            if (key) EVP_PKEY_free(key);
            if (!ok) return false;
        }
        c->ssl = SSL_new(c->sctx);
        c->rbio = BIO_new(BIO_s_dgram_mem());
        c->wbio = BIO_new(BIO_s_dgram_mem());
        if (!c->ssl || !c->rbio || !c->wbio) return false;
        SSL_set_bio(c->ssl, c->rbio, c->wbio);
        if (server) SSL_set_accept_state(c->ssl);
        else SSL_set_connect_state(c->ssl);
        out = std::move(c);
        return true;
    };

    // One ISC / ASC step on an existing or new context. Returns the SECURITY_STATUS.
    auto step = [=](E& e, Ctx& c, std::vector<Buf>& in, std::vector<Buf>& out, bool alloc, bool first) -> uint32_t {
        // Input: the received datagram and the path MTU.
        Bytes datagram;
        for (Buf& b : in) {
            if (b.Type() == kBufferDtlsMtu && b.cb >= 2) {
                uint16_t mtu = 0;
                if (e.ReadMem(b.pv, &mtu, 2) && mtu >= 256) c.mtu = mtu;
            } else if (b.Type() == kBufferToken && b.cb && b.pv && datagram.empty()) {
                datagram.resize(b.cb);
                if (!e.ReadMem(b.pv, datagram.data(), b.cb)) datagram.clear();
            } else if (b.Type() == kBufferPresharedKey || b.Type() == kBufferPresharedKeyIdentity) {
                std::fprintf(stderr, "[sspi] DTLS-PSK buffers are not implemented\n");
                return kSecEUnsupportedFunction;
            }
        }
        SSL_set_mtu(c.ssl, c.mtu);
        bool fatal = false;
        if (!datagram.empty() || c.queue.empty()) {
            if (!datagram.empty()) BIO_write(c.rbio, datagram.data(), static_cast<int>(datagram.size()));
            if (c.shutdown_requested) {
                SSL_shutdown(c.ssl);
                c.shutdown_requested = false;
            } else if (!c.done) {
                if (datagram.empty() && !first) DTLSv1_handle_timeout(c.ssl); // the caller's retransmission timer fired
                ERR_clear_error();
                const int r = SSL_do_handshake(c.ssl);
                if (r == 1) {
                    c.done = true;
                    if (X509* peer = SSL_get1_peer_certificate(c.ssl)) {
                        uint8_t* der = nullptr;
                        const int n = i2d_X509(peer, &der);
                        if (n > 0) c.peer_der.assign(der, der + n);
                        OPENSSL_free(der);
                        X509_free(peer);
                    }
                    if (!st->logged_handshake) {
                        st->logged_handshake = true;
                        std::fprintf(stderr, "[sspi] DTLS handshake done (%s, %s, %s, peer certificate %zu bytes)\n", c.server ? "server" : "client",
                                     SSL_get_version(c.ssl), SSL_get_cipher_name(c.ssl), c.peer_der.size());
                    }
                } else {
                    const int err = SSL_get_error(c.ssl, r);
                    if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
                        fatal = true;
                        std::fprintf(stderr, "[sspi] DTLS handshake failed (%s): %s\n", c.server ? "server" : "client", SslErrors().c_str());
                    }
                }
            } else if (!datagram.empty()) {
                // Done already: a retransmitted flight of the peer (DecryptMessage answered SEC_I_RENEGOTIATE); let OpenSSL answer it.
                uint8_t sink[64];
                SSL_read(c.ssl, sink, sizeof sink);
            }
            Drain(c);
        }
        Buf* token = Find(out, kBufferToken);
        Buf* alert = Find(out, kBufferAlert);
        for (Buf& b : out) if (b.Type() != kBufferToken && b.Type() != kBufferAlert) { b.cb = 0; WriteBuf(e, b); }
        auto put = [&](Buf* b, const Bytes& d) -> uint32_t {
            if (!b) return kSecEInvalidToken;
            if (alloc) {
                const uint64_t va = e.HeapAlloc(std::max<size_t>(d.size(), 1), false);
                if (!va || !e.WriteMem(va, d.data(), d.size())) return kSecEInsufficientMemory;
                std::lock_guard<std::mutex> lk(st->mu);
                st->allocations[va] = static_cast<uint32_t>(d.size());
                b->pv = va;
            } else {
                if (b->cb < d.size() || !b->pv) return kSecEBufferTooSmall;
                if (!e.WriteMem(b->pv, d.data(), d.size())) return kSecEInternalError;
            }
            b->cb = static_cast<uint32_t>(d.size());
            WriteBuf(e, *b);
            return kSecEOk;
        };
        if (fatal) {
            c.failed = true;
            if (token) { token->cb = 0; WriteBuf(e, *token); }
            if (!c.queue.empty() && alert) put(alert, c.queue.front()); // the alert record we send
            else if (alert) { alert->cb = 0; WriteBuf(e, *alert); }
            c.queue.clear();
            return kSecEIllegalMessage;
        }
        if (alert) { alert->cb = 0; WriteBuf(e, *alert); }
        if (c.queue.empty()) {
            if (token) { token->cb = 0; WriteBuf(e, *token); }
            return c.done ? kSecEOk : kSecIContinueNeeded;
        }
        const uint32_t s = put(token, c.queue.front());
        if (s != kSecEOk) return s; // the datagram stays queued
        c.queue.pop_front();
        if (!c.queue.empty()) return kSecIMessageFragment;
        return c.done ? kSecEOk : kSecIContinueNeeded;
    };

    // Shared tail of ISC / ASC: context lookup or creation, the step, the handles and attributes.
    auto handshake = [=](X64CpuState& cpu, E& e, bool server, uint64_t phcred, uint64_t phctx, uint32_t req, uint64_t pin,
                         uint64_t phnew, uint64_t pout, uint64_t pattr, uint64_t pexpiry) {
        std::shared_ptr<Ctx> c;
        bool first = false;
        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (phctx) {
                id = handle_id(e, phctx, kCtxtMagic);
                auto it = st->ctxs.find(id);
                if (!id || it == st->ctxs.end()) { Ret(cpu, kSecEInvalidHandle); return true; }
                c = it->second;
            } else {
                auto cr = st->creds.find(handle_id(e, phcred, kCredMagic));
                if (cr == st->creds.end()) { Ret(cpu, kSecEInvalidHandle); return true; }
                if (cr->second->server != server) { Ret(cpu, kSecENoCredentials); return true; }
                if (!new_ctx(cr->second, server, c)) {
                    std::fprintf(stderr, "[sspi] cannot build the DTLS context: %s\n", SslErrors().c_str());
                    Ret(cpu, kSecEInternalError);
                    return true;
                }
                c->req = req;
                c->mutual = server && (req & kReqMutualAuth);
                c->manual = server || (cr->second->flags & kSchCredManualCredValidation) || (req & kIscReqManualCredValidation);
                if (!c->manual) {
                    std::fprintf(stderr, "[sspi] automatic server certificate validation is not implemented (no MANUAL_CRED_VALIDATION)\n");
                    Ret(cpu, kSecEUnsupportedFunction);
                    return true;
                }
                SSL_set_verify(c->ssl, server ? (c->mutual ? SSL_VERIFY_PEER : SSL_VERIFY_NONE) : SSL_VERIFY_PEER, AcceptAnyPeer);
                id = st->next++;
                st->ctxs[id] = c;
                first = true;
            }
        }
        std::vector<Buf> in, out;
        if (!ReadDesc(e, pin, in) || !ReadDesc(e, pout, out)) return false;
        if (c->failed) { Ret(cpu, kSecEIllegalMessage); return true; }
        const uint32_t s = step(e, *c, in, out, (req & kReqAllocateMemory) != 0, first);
        if (phnew) { e.WriteU64(phnew, id); e.WriteU64(phnew + 8, kCtxtMagic); }
        // *_RET_* mirror the requested flags this provider honours (+ ALLOCATED_MEMORY when it allocated).
        if (pattr) e.WriteU32(pattr, req & (server ? 0x0000851Eu : 0x0008459Eu));
        if (pexpiry) e.WriteU64(pexpiry, 0x7FFFFFFFFFFFFFFFull);
        if (first && s != kSecEOk && s != kSecIContinueNeeded && s != kSecIMessageFragment) {
            std::lock_guard<std::mutex> lk(st->mu);
            st->ctxs.erase(id); // a failed first call leaves no context
        }
        Ret(cpu, s);
        return true;
    };

    // SECURITY_STATUS InitializeSecurityContext(phCredential, phContext, pszTargetName, fContextReq, Reserved1, TargetDataRep, pInput,
    //                                           Reserved2, phNewContext, pOutput, pfContextAttr, ptsExpiry)
    auto isc = [=](X64CpuState& cpu, E& e) {
        return handshake(cpu, e, false, e.Arg(0), e.Arg(1), static_cast<uint32_t>(e.Arg(3)), e.Arg(6), e.Arg(8), e.Arg(9), e.Arg(10), e.Arg(11));
    };
    ex.RegisterImport("InitializeSecurityContextW", isc);
    ex.RegisterImport("InitializeSecurityContextA", isc);
    // SECURITY_STATUS AcceptSecurityContext(phCredential, phContext, pInput, fContextReq, TargetDataRep, phNewContext, pOutput,
    //                                       pfContextAttr, ptsExpiry)
    ex.RegisterImport("AcceptSecurityContext", [=](X64CpuState& cpu, E& e) {
        return handshake(cpu, e, true, e.Arg(0), e.Arg(1), static_cast<uint32_t>(e.Arg(3)), e.Arg(2), e.Arg(5), e.Arg(6), e.Arg(7), e.Arg(8));
    });

    ex.RegisterImport("DeleteSecurityContext", [=](X64CpuState& cpu, E& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        const uint64_t id = handle_id(e, e.Arg(0), kCtxtMagic);
        Ret(cpu, id && st->ctxs.erase(id) ? kSecEOk : kSecEInvalidHandle);
        return true;
    });

    ex.RegisterImport("FreeContextBuffer", [=](X64CpuState& cpu, E& e) {
        const uint64_t va = e.Arg(0);
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->allocations.find(va);
        if (it != st->allocations.end()) {
            st->allocations.erase(it);
            e.HeapFree(va);
        }
        Ret(cpu, kSecEOk);
        return true;
    });

    // SECURITY_STATUS ApplyControlToken(phContext, pInput): SCHANNEL_SHUTDOWN (1) makes the next ISC / ASC emit close_notify.
    ex.RegisterImport("ApplyControlToken", [=](X64CpuState& cpu, E& e) {
        std::vector<Buf> in;
        if (!ReadDesc(e, e.Arg(1), in)) return false;
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->ctxs.find(handle_id(e, e.Arg(0), kCtxtMagic));
        if (it == st->ctxs.end()) { Ret(cpu, kSecEInvalidHandle); return true; }
        uint32_t code = 0;
        Buf* t = Find(in, kBufferToken);
        if (!t || t->cb < 4 || !e.ReadU32(t->pv, code)) { Ret(cpu, kSecEInvalidToken); return true; }
        if (code != 1) {
            std::fprintf(stderr, "[sspi] ApplyControlToken %u is not supported\n", code);
            Ret(cpu, kSecEUnsupportedFunction);
            return true;
        }
        it->second->shutdown_requested = true;
        Ret(cpu, kSecEOk);
        return true;
    });

    auto lookup = [=](E& e, uint64_t ph) -> std::shared_ptr<Ctx> {
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->ctxs.find(handle_id(e, ph, kCtxtMagic));
        return it == st->ctxs.end() ? nullptr : it->second;
    };

    // SECURITY_STATUS QueryContextAttributes(phContext, ulAttribute, pBuffer)
    auto qca = [=](X64CpuState& cpu, E& e) {
        auto c = lookup(e, e.Arg(0));
        const uint32_t attr = static_cast<uint32_t>(e.Arg(1));
        const uint64_t out = e.Arg(2);
        if (!c) { Ret(cpu, kSecEInvalidHandle); return true; }
        if (!out) { Ret(cpu, kSecEInvalidToken); return true; }
        switch (attr) {
            case kAttrStreamSizes: {
                if (!c->done) { Ret(cpu, kSecEInvalidHandle); return true; }
                uint32_t header = 0, trailer = 0, block = 0;
                RecordOverhead(c->ssl, header, trailer, block);
                const uint32_t v[5] = {header, trailer, 16384, 4, block}; // cbHeader, cbTrailer, cbMaximumMessage, cBuffers, cbBlockSize
                if (!e.WriteMem(out, v, sizeof v)) return false;
                Ret(cpu, kSecEOk);
                return true;
            }
            case kAttrRemoteCertContext: {
                if (c->peer_der.empty()) { Ret(cpu, kSecENoCredentials); return true; }
                const uint64_t ctx = X64Crypt32CreateContext(e, c->peer_der.data(), c->peer_der.size());
                if (!ctx) { Ret(cpu, kSecEInternalError); return true; }
                e.WriteU64(out, ctx);
                Ret(cpu, kSecEOk);
                return true;
            }
            case kAttrConnectionInfo: { // SecPkgContext_ConnectionInfo: protocol, cipher alg + strength, hash alg + strength, exch alg + strength
                if (!c->done) { Ret(cpu, kSecEInvalidHandle); return true; }
                const int ver = SSL_version(c->ssl);
                uint32_t proto = ver == DTLS1_2_VERSION ? (c->server ? kSpProtDtls12Server : kSpProtDtls12Client)
                                                        : (c->server ? kSpProtDtls10Server : kSpProtDtls10Client);
                const SSL_CIPHER* ci = SSL_get_current_cipher(c->ssl);
                int bits = 0;
                SSL_CIPHER_get_bits(ci, &bits);
                const int cnid = SSL_CIPHER_get_cipher_nid(ci);
                const uint32_t calg = (cnid == NID_aes_128_gcm || cnid == NID_aes_128_cbc) ? 0x660E : (cnid == NID_aes_256_gcm || cnid == NID_aes_256_cbc) ? 0x6610 : 0;
                const int dnid = SSL_CIPHER_get_digest_nid(ci);
                const uint32_t halg = dnid == NID_sha1 ? 0x8004 : dnid == NID_sha256 ? 0x800C : dnid == NID_sha384 ? 0x800D : 0;
                const uint32_t hbits = dnid == NID_sha1 ? 160 : dnid == NID_sha256 ? 256 : dnid == NID_sha384 ? 384 : 0;
                const int kx = SSL_CIPHER_get_kx_nid(ci);
                const uint32_t xalg = kx == NID_kx_ecdhe ? 0xAE06 : kx == NID_kx_rsa ? 0xA400 : kx == NID_kx_dhe ? 0xAA02 : 0;
                const uint32_t v[7] = {proto, calg, static_cast<uint32_t>(bits), halg, hbits, xalg, 0};
                if (!e.WriteMem(out, v, sizeof v)) return false;
                Ret(cpu, kSecEOk);
                return true;
            }
            default:
                std::fprintf(stderr, "[sspi] QueryContextAttributes attribute 0x%x is not supported\n", attr);
                Ret(cpu, kSecEUnsupportedFunction);
                return true;
        }
    };
    ex.RegisterImport("QueryContextAttributesW", qca);
    ex.RegisterImport("QueryContextAttributesA", qca);

    // SECURITY_STATUS EncryptMessage(phContext, fQOP, pMessage, MessageSeqNo): one DTLS record across STREAM_HEADER / DATA / STREAM_TRAILER.
    ex.RegisterImport("EncryptMessage", [=](X64CpuState& cpu, E& e) {
        auto c = lookup(e, e.Arg(0));
        if (!c) { Ret(cpu, kSecEInvalidHandle); return true; }
        if (!c->done || c->failed) { Ret(cpu, kSecEContextExpired); return true; }
        std::vector<Buf> bufs;
        if (!ReadDesc(e, e.Arg(2), bufs)) return false;
        Buf* hdr = Find(bufs, kBufferStreamHeader);
        Buf* data = Find(bufs, kBufferData);
        Buf* trl = Find(bufs, kBufferStreamTrailer);
        if (!hdr || !data || !trl) { Ret(cpu, kSecEInvalidToken); return true; }
        Bytes plain(data->cb);
        if (data->cb && !e.ReadMem(data->pv, plain.data(), data->cb)) return false;
        uint32_t header = 0, trailer = 0, block = 0;
        RecordOverhead(c->ssl, header, trailer, block);
        if (hdr->cb < header) { Ret(cpu, kSecEBufferTooSmall); return true; }
        ERR_clear_error();
        const int w = SSL_write(c->ssl, plain.data(), static_cast<int>(plain.size()));
        if (w <= 0 && !plain.empty()) {
            std::fprintf(stderr, "[sspi] EncryptMessage: %s\n", SslErrors().c_str());
            Ret(cpu, kSecEInternalError);
            return true;
        }
        Bytes rec;
        Bytes d(65536);
        const int n = BIO_read(c->wbio, d.data(), static_cast<int>(d.size()));
        if (n > 0) rec.assign(d.begin(), d.begin() + n);
        Drain(*c); // nothing else is expected; keep the BIO empty
        c->queue.clear();
        if (rec.size() < header + plain.size()) { Ret(cpu, kSecEInternalError); return true; }
        const size_t rest = rec.size() - header - plain.size();
        if (trl->cb < rest) { Ret(cpu, kSecEBufferTooSmall); return true; }
        if (!e.WriteMem(hdr->pv, rec.data(), header) || (plain.size() && !e.WriteMem(data->pv, rec.data() + header, plain.size())) ||
            (rest && !e.WriteMem(trl->pv, rec.data() + header + plain.size(), rest))) return false;
        hdr->cb = header;
        trl->cb = static_cast<uint32_t>(rest);
        WriteBuf(e, *hdr);
        WriteBuf(e, *trl);
        Ret(cpu, kSecEOk);
        return true;
    });

    // SECURITY_STATUS DecryptMessage(phContext, pMessage, MessageSeqNo, pfQOP): the first record of the datagram in the DATA buffer.
    ex.RegisterImport("DecryptMessage", [=](X64CpuState& cpu, E& e) {
        auto c = lookup(e, e.Arg(0));
        const uint64_t pqop = e.Arg(3);
        if (!c) { Ret(cpu, kSecEInvalidHandle); return true; }
        if (!c->done || c->failed) { Ret(cpu, kSecEContextExpired); return true; }
        std::vector<Buf> bufs;
        if (!ReadDesc(e, e.Arg(1), bufs)) return false;
        size_t di = bufs.size();
        for (size_t i = 0; i < bufs.size(); ++i) if (bufs[i].Type() == kBufferData) { di = i; break; }
        if (di == bufs.size()) { Ret(cpu, kSecEInvalidToken); return true; }
        std::vector<size_t> empties;
        for (size_t i = di + 1; i < bufs.size(); ++i) if (bufs[i].Type() == kBufferEmpty) empties.push_back(i);
        const Buf msg = bufs[di];
        Bytes dg(msg.cb);
        if (msg.cb && !e.ReadMem(msg.pv, dg.data(), msg.cb)) return false;
        if (dg.size() < 13) { Ret(cpu, kSecEIncompleteMessage); return true; }
        const size_t reclen = 13 + ((static_cast<size_t>(dg[11]) << 8) | dg[12]);
        if (reclen > dg.size()) { Ret(cpu, kSecEIncompleteMessage); return true; }
        const size_t extra = dg.size() - reclen;
        BIO_write(c->rbio, dg.data(), static_cast<int>(reclen));
        Bytes plain(16384 + 2048);
        ERR_clear_error();
        const int n = SSL_read(c->ssl, plain.data(), static_cast<int>(plain.size()));
        uint32_t status = kSecEOk;
        size_t got = 0;
        if (n > 0) got = static_cast<size_t>(n);
        else {
            const int err = SSL_get_error(c->ssl, n);
            if (err == SSL_ERROR_ZERO_RETURN) status = kSecIContextExpired; // close_notify
            else if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                Drain(*c);
                if (!c->queue.empty()) status = kSecIRenegotiate; // the peer retransmitted its flight: the next ISC / ASC answers
            } else {
                std::fprintf(stderr, "[sspi] DecryptMessage: %s\n", SslErrors().c_str());
                c->failed = true;
                status = kSecEIllegalMessage;
            }
        }
        uint32_t header = 0, trailer = 0, block = 0;
        RecordOverhead(c->ssl, header, trailer, block);
        if (got) {
            if (header + got > reclen) { Ret(cpu, kSecEInternalError); return true; }
            if (!e.WriteMem(msg.pv + header, plain.data(), got)) return false;
        }
        // Result buffers: STREAM_HEADER in place of DATA, then DATA, STREAM_TRAILER and EXTRA in the EMPTY buffers that follow.
        std::vector<Buf> res;
        if (got) {
            res.push_back({header, kBufferStreamHeader, msg.pv, 0});
            res.push_back({static_cast<uint32_t>(got), kBufferData, msg.pv + header, 0});
            res.push_back({static_cast<uint32_t>(reclen - header - got), kBufferStreamTrailer, msg.pv + header + got, 0});
        } else {
            res.push_back({static_cast<uint32_t>(reclen), kBufferStreamHeader, msg.pv, 0});
            res.push_back({0, kBufferData, msg.pv + reclen, 0});
        }
        if (extra || status == kSecIRenegotiate) {
            // SEC_I_RENEGOTIATE hands the handshake record back as EXTRA, as Schannel does, for the next ISC / ASC call.
            if (status == kSecIRenegotiate) res.push_back({static_cast<uint32_t>(reclen), kBufferExtra, msg.pv, 0});
            else res.push_back({static_cast<uint32_t>(extra), kBufferExtra, msg.pv + reclen, 0});
        }
        std::vector<size_t> slots{di};
        slots.insert(slots.end(), empties.begin(), empties.end());
        for (size_t k = 0; k < res.size() && k < slots.size(); ++k) {
            Buf b = res[k];
            b.at = bufs[slots[k]].at;
            WriteBuf(e, b);
        }
        if (pqop) e.WriteU32(pqop, 0);
        Ret(cpu, status);
        return true;
    });
#endif // MACKY_HAS_OPENSSL
}

const char* const* X64SspiExports(const char* module) {
    const std::string m = Lower(module);
    return m == "sspicli.dll" || m == "secur32.dll" ? ExportList() : nullptr;
}

} // namespace macky
