// COM family shims for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_com.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace macky {

namespace com {

namespace {

uint32_t Le32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint16_t Le16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }

int HexVal(char16_t c) {
    if (c >= u'0' && c <= u'9') return c - u'0';
    if (c >= u'a' && c <= u'f') return c - u'a' + 10;
    if (c >= u'A' && c <= u'F') return c - u'A' + 10;
    return -1;
}

} // namespace

std::u16string FormatGuid(const Guid& g) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", Le32(g.data()), Le16(g.data() + 4),
                  Le16(g.data() + 6), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return std::u16string(buf, buf + std::strlen(buf));
}

bool ParseGuid(const std::u16string& s, Guid& out) {
    if (s.size() != kGuidStringChars - 1 || s[0] != u'{' || s[37] != u'}') return false;
    static const int kDash[] = {9, 14, 19, 24};
    for (int d : kDash) if (s[d] != u'-') return false;
    uint8_t nib[32];
    size_t n = 0;
    for (size_t i = 1; i < 37; ++i) {
        if (i == 9 || i == 14 || i == 19 || i == 24) continue;
        const int v = HexVal(s[i]);
        if (v < 0) return false;
        nib[n++] = static_cast<uint8_t>(v);
    }
    uint8_t b[16];
    for (int i = 0; i < 16; ++i) b[i] = static_cast<uint8_t>(nib[2 * i] << 4 | nib[2 * i + 1]); // big-endian text order
    out[0] = b[3]; out[1] = b[2]; out[2] = b[1]; out[3] = b[0]; // Data1
    out[4] = b[5]; out[5] = b[4];                               // Data2
    out[6] = b[7]; out[7] = b[6];                               // Data3
    std::memcpy(out.data() + 8, b + 8, 8);                      // Data4 keeps text order
    return true;
}

void Registry::RegisterFactory(const Guid& clsid, Factory f) {
    std::lock_guard<std::mutex> lk(mu_);
    factories_[clsid] = std::move(f);
}

std::vector<Request> Registry::UnservedRequests() const {
    std::lock_guard<std::mutex> lk(mu_);
    return unserved_;
}

Apartment Registry::ApartmentOf(uint32_t tid, uint32_t* count) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = threads_.find(tid);
    if (count) *count = it == threads_.end() ? 0 : it->second.count;
    return it == threads_.end() ? Apartment::None : it->second.apt;
}

bool Registry::SecurityInitialized() const {
    std::lock_guard<std::mutex> lk(mu_);
    return security_;
}

namespace {

using R = X64CpuState;
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }
void Hr(X64CpuState& cpu, uint32_t hr) { cpu.gpr[R::RAX] = hr; }

bool ReadGuid(X64HybridExecutor& e, uint64_t va, Guid& g) { return va && e.ReadMem(va, g.data(), 16); }

bool ReadWide(X64HybridExecutor& e, uint64_t va, std::u16string& out) {
    out.clear();
    for (size_t i = 0; i < 64; ++i) {
        uint16_t c;
        if (!e.ReadMem(va + 2 * i, &c, 2)) return false;
        if (c == 0) return true;
        out.push_back(static_cast<char16_t>(c));
    }
    return true; // longer than any GUID string: the parser rejects it
}

} // namespace

void RegisterX64ComShimsImpl(X64HybridExecutor& ex, const std::shared_ptr<Registry>& reg_, X64RandomFill fill) {
    using H = X64HybridExecutor::ImportHandler;
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    const std::shared_ptr<Registry> rg = reg_;

    // Shared body of CoInitialize / CoInitializeEx.
    auto init = [rg](X64HybridExecutor& e, uint64_t reserved, Apartment want) -> uint32_t {
        if (reserved != 0) return kEInvalidArg;
        const uint32_t tid = e.CurrentThreadId();
        std::lock_guard<std::mutex> lk(rg->mu_);
        auto& t = rg->threads_[tid];
        if (t.apt == Apartment::None) {
            t.apt = want;
            t.count = 1;
            if (want == Apartment::Sta && rg->first_sta_ == 0) rg->first_sta_ = tid;
            return kSOk;
        }
        if (t.apt != want) return kRpcEChangedMode; // the count is not touched
        ++t.count;
        return kSFalse;
    };
    // HRESULT CoInitialize(LPVOID pvReserved): single-threaded apartment.
    reg("CoInitialize", [init](X64CpuState& cpu, X64HybridExecutor& e) { Hr(cpu, init(e, e.Arg(0), Apartment::Sta)); return true; });
    // HRESULT CoInitializeEx(LPVOID pvReserved, DWORD dwCoInit): COINIT_APARTMENTTHREADED (2) is STA, else MTA.
    reg("CoInitializeEx", [init](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t flags = static_cast<uint32_t>(e.Arg(1));
        Hr(cpu, init(e, e.Arg(0), (flags & kCoinitApartmentThreaded) ? Apartment::Sta : Apartment::Mta));
        return true;
    });
    // void CoUninitialize(void): balances one successful init (S_OK or S_FALSE) of this thread; extra calls are no-ops.
    reg("CoUninitialize", [rg](X64CpuState&, X64HybridExecutor& e) {
        const uint32_t tid = e.CurrentThreadId();
        std::lock_guard<std::mutex> lk(rg->mu_);
        auto it = rg->threads_.find(tid);
        if (it == rg->threads_.end()) return true;
        if (--it->second.count == 0) {
            if (rg->first_sta_ == tid) rg->first_sta_ = 0;
            rg->threads_.erase(it);
        }
        return true;
    });
    // HRESULT CoGetApartmentType(APTTYPE* pAptType, APTTYPEQUALIFIER* pAptQualifier)
    reg("CoGetApartmentType", [rg](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t type_p = e.Arg(0), qual_p = e.Arg(1);
        if (!type_p || !qual_p) { Hr(cpu, kEInvalidArg); return true; }
        int32_t type = kApttypeCurrent;
        uint32_t hr = kCoENotInitialized;
        {
            const uint32_t tid = e.CurrentThreadId();
            std::lock_guard<std::mutex> lk(rg->mu_);
            auto it = rg->threads_.find(tid);
            if (it != rg->threads_.end()) {
                hr = kSOk;
                type = it->second.apt == Apartment::Mta ? kApttypeMta : (rg->first_sta_ == tid ? kApttypeMainSta : kApttypeSta);
            }
        }
        if (!e.WriteU32(type_p, static_cast<uint32_t>(type)) || !e.WriteU32(qual_p, 0)) { Hr(cpu, kEPointer); return true; }
        Hr(cpu, hr);
        return true;
    });
    // HRESULT CoInitializeSecurity(...): once per process; a second call is too late.
    reg("CoInitializeSecurity", [rg](X64CpuState& cpu, X64HybridExecutor&) {
        std::lock_guard<std::mutex> lk(rg->mu_);
        if (rg->security_) { Hr(cpu, kRpcETooLate); return true; }
        rg->security_ = true;
        Hr(cpu, kSOk);
        return true;
    });
    // HRESULT CoSetProxyBlanket(IUnknown* pProxy, ...): accepted for any proxy.
    reg("CoSetProxyBlanket", [](X64CpuState& cpu, X64HybridExecutor& e) { Hr(cpu, e.Arg(0) ? kSOk : kEInvalidArg); return true; });

    // HRESULT CoCreateGuid(GUID* pguid): random (version 4, RFC 4122 variant).
    reg("CoCreateGuid", [fill](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        if (!p) { Hr(cpu, kEInvalidArg); return true; }
        Guid g;
        if (fill) fill(g.data(), 16); else arc4random_buf(g.data(), 16);
        g[7] = static_cast<uint8_t>((g[7] & 0x0F) | 0x40); // Data3 high nibble = version 4
        g[8] = static_cast<uint8_t>((g[8] & 0x3F) | 0x80); // Data4[0] top bits = 10
        Hr(cpu, e.WriteMem(p, g.data(), 16) ? kSOk : kEPointer);
        return true;
    });
    // int StringFromGUID2(REFGUID rguid, LPOLESTR lpsz, int cchMax): characters written with the NUL (39), 0 when it does not fit.
    reg("StringFromGUID2", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Guid g;
        const int32_t cch = static_cast<int32_t>(e.Arg(2));
        if (!ReadGuid(e, e.Arg(0), g) || !e.Arg(1) || cch < static_cast<int32_t>(kGuidStringChars)) { Ret(cpu, 0); return true; }
        std::u16string s = FormatGuid(g);
        s.push_back(u'\0');
        if (!e.WriteMem(e.Arg(1), s.data(), s.size() * 2)) { Ret(cpu, 0); return true; }
        Ret(cpu, kGuidStringChars);
        return true;
    });
    // HRESULT StringFromCLSID / StringFromIID(REFGUID, LPOLESTR* lplpsz): CoTaskMem string.
    auto string_from = [](X64CpuState& cpu, X64HybridExecutor& e) {
        Guid g;
        const uint64_t out_p = e.Arg(1);
        if (!out_p) { Hr(cpu, kEInvalidArg); return true; }
        e.WriteU64(out_p, 0);
        if (!ReadGuid(e, e.Arg(0), g)) { Hr(cpu, kEInvalidArg); return true; }
        std::u16string s = FormatGuid(g);
        s.push_back(u'\0');
        const uint64_t blk = e.HeapAlloc(s.size() * 2, true);
        if (!blk || !e.WriteMem(blk, s.data(), s.size() * 2) || !e.WriteU64(out_p, blk)) { Hr(cpu, kEPointer); return true; }
        Hr(cpu, kSOk);
        return true;
    };
    reg("StringFromCLSID", string_from);
    reg("StringFromIID", string_from);
    // HRESULT CLSIDFromString(LPCOLESTR, LPCLSID): NULL string is CLSID_NULL; bad text is CO_E_CLASSSTRING (ProgIDs: no registry).
    reg("CLSIDFromString", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t s_p = e.Arg(0), out_p = e.Arg(1);
        if (!out_p) { Hr(cpu, kEInvalidArg); return true; }
        Guid g{};
        if (s_p) {
            std::u16string s;
            if (!ReadWide(e, s_p, s) || !ParseGuid(s, g)) { Hr(cpu, kCoEClassString); return true; }
        }
        Hr(cpu, e.WriteMem(out_p, g.data(), 16) ? kSOk : kEInvalidArg);
        return true;
    });
    // HRESULT IIDFromString(LPCOLESTR, LPIID): NULL or malformed is E_INVALIDARG.
    reg("IIDFromString", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t s_p = e.Arg(0), out_p = e.Arg(1);
        Guid g;
        std::u16string s;
        if (!s_p || !out_p || !ReadWide(e, s_p, s) || !ParseGuid(s, g)) { Hr(cpu, kEInvalidArg); return true; }
        Hr(cpu, e.WriteMem(out_p, g.data(), 16) ? kSOk : kEInvalidArg);
        return true;
    });

    // HRESULT CoCreateInstance(REFCLSID, LPUNKNOWN pUnkOuter, DWORD dwClsContext, REFIID, LPVOID* ppv)
    reg("CoCreateInstance", [rg](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t ppv = e.Arg(4);
        if (!ppv) { Hr(cpu, kEPointer); return true; }
        if (!e.WriteU64(ppv, 0)) { Hr(cpu, kEPointer); return true; }
        Request rq;
        if (!ReadGuid(e, e.Arg(0), rq.clsid) || !ReadGuid(e, e.Arg(3), rq.iid)) { Hr(cpu, kEInvalidArg); return true; }
        rq.context = static_cast<uint32_t>(e.Arg(2));
        Factory f;
        bool fresh = false;
        {
            std::lock_guard<std::mutex> lk(rg->mu_);
            bool has_apt = rg->threads_.find(e.CurrentThreadId()) != rg->threads_.end();
            if (!has_apt) {
                // Windows COM implicit MTA: while any thread in the process holds an MTA init
                // (COINIT_MULTITHREADED), uninitialized threads implicitly join the MTA.
                for (const auto& kv : rg->threads_) {
                    if (kv.second.apt == Apartment::Mta && kv.second.count > 0) { has_apt = true; break; }
                }
            }
            if (!has_apt) { Hr(cpu, kCoENotInitialized); return true; }
            auto it = rg->factories_.find(rq.clsid);
            if (it != rg->factories_.end()) f = it->second;
            else if (rg->unserved_.size() < Registry::kMaxRequests &&
                     std::find(rg->unserved_.begin(), rg->unserved_.end(), rq) == rg->unserved_.end()) {
                rg->unserved_.push_back(rq);
                fresh = true;
            }
        }
        if (!f) {
            if (fresh) {
                const auto c = FormatGuid(rq.clsid), i = FormatGuid(rq.iid);
                std::fprintf(stderr, "[com] CoCreateInstance CLSID=%s IID=%s ctx=0x%X: class not registered\n",
                             std::string(c.begin(), c.end()).c_str(), std::string(i.begin(), i.end()).c_str(), rq.context);
            }
            Hr(cpu, kRegdbEClassNotReg);
            return true;
        }
        uint64_t obj = 0;
        const uint32_t hr = f(e, e.Arg(1), rq.iid, &obj);
        if (hr == kSOk || (hr & 0x80000000u) == 0) e.WriteU64(ppv, obj);
        Hr(cpu, hr);
        return true;
    });

    // RPC_STATUS UuidFromStringA(RPC_CSTR, UUID*): no braces; NULL gives the nil UUID (rpcrt4, PlayFab Party).
    reg("UuidFromStringA", [](X64CpuState& cpu, X64HybridExecutor& e) {
        constexpr uint32_t kRpcSInvalidStringUuid = 1705;
        Guid g{};
        if (e.Arg(0)) {
            const std::string s = e.ReadCString(e.Arg(0));
            if (!ParseGuid(u"{" + std::u16string(s.begin(), s.end()) + u"}", g)) { Ret(cpu, kRpcSInvalidStringUuid); return true; }
        }
        e.WriteMem(e.Arg(1), g.data(), g.size());
        Ret(cpu, 0);
        return true;
    });

    // Built-in CLSID_NetworkListManager ({DCB00C01-570F-4A9B-8D69-199FDBA5723B}):
    // Windows games (including AoM Retold's RelicLink) query INetworkListManager + IConnectionPointContainer
    // unconditionally and dereference the returned interface pointer. Report live IPv4/Internet connectivity and
    // accept IConnectionPoint::Advise / Unadvise cleanly.
    struct NlmState {
        std::mutex mu;
        uint64_t nlm_obj = 0, cpc_obj = 0, cp_obj = 0;
        uint32_t ref_count = 1;
        uint32_t next_cookie = 1;
        std::map<uint32_t, uint64_t> sinks;
        Guid iid_unk{}, iid_disp{}, iid_nlm{}, iid_cpc{}, iid_cp{}, iid_nlm_events{}, iid_net_events{}, iid_conn_events{};
        bool registered = false;
    };
    auto nlm = std::make_shared<NlmState>();
    ParseGuid(u"{00000000-0000-0000-C000-000000000046}", nlm->iid_unk);
    ParseGuid(u"{00020400-0000-0000-C000-000000000046}", nlm->iid_disp);
    ParseGuid(u"{DCB00000-570F-4A9B-8D69-199FDBA5723B}", nlm->iid_nlm);
    ParseGuid(u"{B196B284-BAB4-101A-B69C-00AA00341D07}", nlm->iid_cpc);
    ParseGuid(u"{B196B286-BAB4-101A-B69C-00AA00341D07}", nlm->iid_cp);
    ParseGuid(u"{DCB00001-570F-4A9B-8D69-199FDBA5723B}", nlm->iid_nlm_events);
    ParseGuid(u"{DCB00004-570F-4A9B-8D69-199FDBA5723B}", nlm->iid_net_events);
    ParseGuid(u"{DCB00007-570F-4A9B-8D69-199FDBA5723B}", nlm->iid_conn_events);

    constexpr uint32_t kENoInterface = 0x80004002u;
    constexpr uint32_t kENotImpl = 0x80004001u;
    constexpr uint32_t kConnectENoConnection = 0x80040200u;

    auto ensure_nlm = [nlm](X64HybridExecutor& e) -> bool {
        std::lock_guard<std::mutex> lk(nlm->mu);
        if (nlm->registered) return nlm->nlm_obj != 0;
        nlm->registered = true;

        auto make_obj = [&](const std::vector<std::string>& methods) -> uint64_t {
            const uint64_t vt = e.HeapAlloc(8 * methods.size(), true);
            const uint64_t obj = e.HeapAlloc(16, true);
            if (!vt || !obj) return 0;
            for (size_t i = 0; i < methods.size(); ++i) {
                const uint64_t tramp = e.AddImportTrampoline("macky_com_nlm", methods[i]);
                e.WriteU64(vt + 8 * i, tramp);
            }
            e.WriteU64(obj, vt);
            return obj;
        };

        auto regm = [&](const char* name, H h) { e.RegisterImport(name, std::move(h)); };
        regm("macky_nlm_qi", [nlm](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t ppv = e.Arg(2);
            if (!ppv) { Hr(cpu, kEPointer); return true; }
            e.WriteU64(ppv, 0);
            Guid want{};
            if (!ReadGuid(e, e.Arg(1), want)) { Hr(cpu, kEInvalidArg); return true; }
            std::lock_guard<std::mutex> lk(nlm->mu);
            uint64_t out = 0;
            if (want == nlm->iid_unk || want == nlm->iid_disp || want == nlm->iid_nlm) out = nlm->nlm_obj;
            else if (want == nlm->iid_cpc) out = nlm->cpc_obj;
            else if (want == nlm->iid_cp) out = nlm->cp_obj;
            if (!out) { Hr(cpu, kENoInterface); return true; }
            ++nlm->ref_count;
            e.WriteU64(ppv, out);
            Hr(cpu, kSOk);
            return true;
        });
        regm("macky_nlm_addref", [nlm](X64CpuState& cpu, X64HybridExecutor&) {
            std::lock_guard<std::mutex> lk(nlm->mu);
            Ret(cpu, ++nlm->ref_count);
            return true;
        });
        regm("macky_nlm_release", [nlm](X64CpuState& cpu, X64HybridExecutor&) {
            std::lock_guard<std::mutex> lk(nlm->mu);
            if (nlm->ref_count > 1) --nlm->ref_count;
            Ret(cpu, nlm->ref_count);
            return true;
        });
        regm("macky_nlm_notimpl", [](X64CpuState& cpu, X64HybridExecutor&) { Hr(cpu, kENotImpl); return true; });
        regm("macky_nlm_is_connected", [](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t p = e.Arg(1);
            if (!p) { Hr(cpu, kEPointer); return true; }
            const uint16_t vtrue = 0xFFFFu; // VARIANT_TRUE (-1)
            e.WriteMem(p, &vtrue, 2);
            Hr(cpu, kSOk);
            return true;
        });
        regm("macky_nlm_connectivity", [](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t p = e.Arg(1);
            if (!p) { Hr(cpu, kEPointer); return true; }
            e.WriteU32(p, 0x0050u); // NLM_CONNECTIVITY_IPV4_INTERNET (0x40) | NLM_CONNECTIVITY_IPV4_LOCALNETWORK (0x10)
            Hr(cpu, kSOk);
            return true;
        });
        regm("macky_cpc_find", [nlm](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t pp = e.Arg(2);
            if (!pp) { Hr(cpu, kEPointer); return true; }
            e.WriteU64(pp, 0);
            Guid want{};
            if (!ReadGuid(e, e.Arg(1), want)) { Hr(cpu, kEInvalidArg); return true; }
            std::lock_guard<std::mutex> lk(nlm->mu);
            if (want == nlm->iid_nlm_events || want == nlm->iid_net_events || want == nlm->iid_conn_events) {
                ++nlm->ref_count;
                e.WriteU64(pp, nlm->cp_obj);
                Hr(cpu, kSOk);
                return true;
            }
            Hr(cpu, kConnectENoConnection);
            return true;
        });
        regm("macky_cp_get_iid", [nlm](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t p = e.Arg(1);
            if (!p) { Hr(cpu, kEPointer); return true; }
            e.WriteMem(p, nlm->iid_nlm_events.data(), 16);
            Hr(cpu, kSOk);
            return true;
        });
        regm("macky_cp_get_cpc", [nlm](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t pp = e.Arg(1);
            if (!pp) { Hr(cpu, kEPointer); return true; }
            std::lock_guard<std::mutex> lk(nlm->mu);
            ++nlm->ref_count;
            e.WriteU64(pp, nlm->cpc_obj);
            Hr(cpu, kSOk);
            return true;
        });
        regm("macky_cp_advise", [nlm](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t sink = e.Arg(1), cookie_p = e.Arg(2);
            if (!sink || !cookie_p) { Hr(cpu, kEPointer); return true; }
            std::lock_guard<std::mutex> lk(nlm->mu);
            const uint32_t c = nlm->next_cookie++;
            nlm->sinks[c] = sink;
            e.WriteU32(cookie_p, c);
            Hr(cpu, kSOk);
            return true;
        });
        regm("macky_cp_unadvise", [nlm](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint32_t c = static_cast<uint32_t>(e.Arg(1));
            std::lock_guard<std::mutex> lk(nlm->mu);
            Hr(cpu, nlm->sinks.erase(c) ? kSOk : kConnectENoConnection);
            return true;
        });

        // INetworkListManager (IDispatch 0..6 + 9 NLM methods = 16 slots)
        nlm->nlm_obj = make_obj({
            "macky_nlm_qi", "macky_nlm_addref", "macky_nlm_release",
            "macky_nlm_notimpl", "macky_nlm_notimpl", "macky_nlm_notimpl", "macky_nlm_notimpl",
            "macky_nlm_notimpl", "macky_nlm_notimpl", "macky_nlm_notimpl", "macky_nlm_notimpl",
            "macky_nlm_is_connected", "macky_nlm_is_connected", "macky_nlm_connectivity",
            "macky_nlm_notimpl", "macky_nlm_notimpl",
        });
        // IConnectionPointContainer (IUnknown 0..2 + EnumConnectionPoints, FindConnectionPoint)
        nlm->cpc_obj = make_obj({
            "macky_nlm_qi", "macky_nlm_addref", "macky_nlm_release",
            "macky_nlm_notimpl", "macky_cpc_find",
        });
        // IConnectionPoint (IUnknown 0..2 + GetConnectionInterface, GetConnectionPointContainer, Advise, Unadvise, EnumConnections)
        nlm->cp_obj = make_obj({
            "macky_nlm_qi", "macky_nlm_addref", "macky_nlm_release",
            "macky_cp_get_iid", "macky_cp_get_cpc", "macky_cp_advise", "macky_cp_unadvise", "macky_nlm_notimpl",
        });
        return nlm->nlm_obj && nlm->cpc_obj && nlm->cp_obj;
    };

    Guid clsid_nlm{};
    ParseGuid(u"{DCB00C01-570F-4A9B-8D69-199FDBA5723B}", clsid_nlm);
    rg->RegisterFactory(clsid_nlm, [nlm, ensure_nlm](X64HybridExecutor& e, uint64_t outer, const Guid& want, uint64_t* obj) -> uint32_t {
        if (outer) return 0x80040110u; // CLASS_E_NOAGGREGATION
        if (!ensure_nlm(e)) return 0x8007000Eu; // E_OUTOFMEMORY
        std::lock_guard<std::mutex> lk(nlm->mu);
        if (want == nlm->iid_unk || want == nlm->iid_disp || want == nlm->iid_nlm) {
            ++nlm->ref_count;
            *obj = nlm->nlm_obj;
            return kSOk;
        }
        if (want == nlm->iid_cpc) {
            ++nlm->ref_count;
            *obj = nlm->cpc_obj;
            return kSOk;
        }
        return kENoInterface;
    });
}

} // namespace com

std::shared_ptr<com::Registry> RegisterX64ComShims(X64HybridExecutor& ex, X64RandomFill fill) {
    auto rg = std::make_shared<com::Registry>();
    com::RegisterX64ComShimsImpl(ex, rg, std::move(fill));
    return rg;
}

} // namespace macky
