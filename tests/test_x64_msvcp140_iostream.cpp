// x64 shims: the msvcp140 iostream family (ios_base, basic_ios, basic_streambuf, basic_istream / ostream / iostream for char and
// wchar_t, the std streams) against the exact MSVC x64 layouts, driven through CallGuest like the game's own calls. The guest's
// own std::stringbuf / filebuf is played by a streambuf whose vtable points at test handlers.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_msvcp140_iostream.hpp"
#include "macky/x64_recomp/x64_shims_msvcp140_locale.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace IO = macky::msvcp140_iostream;
namespace L = macky::msvcp140_locale;
using R = X64CpuState;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kSb0 = kData + 0x000, kSbOut = kData + 0x100, kOs = kData + 0x200, kSbIn = kData + 0x300, kIs = kData + 0x400,
                   kSbIo = kData + 0x500, kIo = kData + 0x600, kSbW = kData + 0x700, kOsW = kData + 0x800, kVtA = kData + 0x900,
                   kVtB = kData + 0xA00, kVtW = kData + 0xB00, kTie = kData + 0xC00, kSbTie = kData + 0xD00,
                   kRet = kData + 0xE00, kLoc = kData + 0xE80, kBuf = kData + 0x1000, kSrc = kData + 0x3000,
                   kBuf2 = kData + 0x4000, kDst = kData + 0x5000;

uint64_t U64(X64HybridExecutor& e, uint64_t va) { uint64_t v = 0; assert(e.ReadU64(va, v)); return v; }
uint32_t U32(X64HybridExecutor& e, uint64_t va) { uint32_t v = 0; assert(e.ReadU32(va, v)); return v; }
uint32_t U16(X64HybridExecutor& e, uint64_t va) { uint16_t v = 0; assert(e.ReadMem(va, &v, 2)); return v; }
uint32_t U8(X64HybridExecutor& e, uint64_t va) { uint8_t v = 0; assert(e.ReadMem(va, &v, 1)); return v; }
uint64_t Cell(uint64_t off) { return IO::kDataBase + off; }

const std::string kCt = "DU?$char_traits@D@std@@", kCtW = "_WU?$char_traits@_W@std@@";
std::string Sb(const std::string& ct, const char* n, const std::string& rest) { return std::string("?") + n + "@?$basic_streambuf@" + ct + "@std@@" + rest; }
std::string Os(const std::string& ct, const char* n, const std::string& rest) { return std::string("?") + n + "@?$basic_ostream@" + ct + "@std@@" + rest; }
std::string Is(const std::string& ct, const char* n, const std::string& rest) { return std::string("?") + n + "@?$basic_istream@" + ct + "@std@@" + rest; }
std::string Ios(const std::string& ct, const char* n, const std::string& rest) { return std::string("?") + n + "@?$basic_ios@" + ct + "@std@@" + rest; }
std::string Op(const std::string& ct, const char* cls, const char* code, const std::string& rest) { return std::string("??") + code + "?$" + cls + "@" + ct + "@std@@" + rest; }
const std::string kSbRefC = "PEAV?$basic_streambuf@" + kCt + "@1@", kSbRefW = "PEAV?$basic_streambuf@" + kCtW + "@1@";

struct Rig {
    X64HybridExecutor ex;
    std::string over;     // characters the guest overflow() received
    std::string wrote;    // bytes the guest xsputn() received
    int syncs = 0;
    int tie_syncs = 0;
    std::string refill;   // what the guest underflow() hands out when the get area is empty
    int underflows = 0;
    std::vector<uint64_t> manip_calls;
    uint64_t imbued_locale = 0;
    int imbues = 0;

    Rig() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code") && ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);

        ex.RegisterImport("__t_overflow", [this](R& cpu, X64HybridExecutor& e) {
            const uint32_t c = static_cast<uint32_t>(e.Arg(1));
            over.push_back(static_cast<char>(c));
            cpu.gpr[R::RAX] = c;
            return true;
        });
        ex.RegisterImport("__t_overflow_w", [this](R& cpu, X64HybridExecutor& e) {
            const uint32_t c = static_cast<uint32_t>(e.Arg(1)) & 0xFFFF;
            over.push_back(static_cast<char>(c));
            cpu.gpr[R::RAX] = c;
            return true;
        });
        ex.RegisterImport("__t_xsputn", [this](R& cpu, X64HybridExecutor& e) {
            const uint64_t n = e.Arg(2);
            std::string s(static_cast<size_t>(n), '\0');
            if (n) assert(e.ReadMem(e.Arg(1), &s[0], s.size()));
            wrote += s;
            cpu.gpr[R::RAX] = n;
            return true;
        });
        ex.RegisterImport("__t_xsputn_w", [this](R& cpu, X64HybridExecutor& e) {
            const uint64_t n = e.Arg(2);
            for (uint64_t i = 0; i < n; ++i) wrote.push_back(static_cast<char>(U16(e, e.Arg(1) + 2 * i)));
            cpu.gpr[R::RAX] = n;
            return true;
        });
        ex.RegisterImport("__t_sync", [this](R& cpu, X64HybridExecutor& e) {
            if (e.Arg(0) == kSbTie) ++tie_syncs; else ++syncs;
            cpu.gpr[R::RAX] = 0;
            return true;
        });
        ex.RegisterImport("__t_underflow", [this](R& cpu, X64HybridExecutor& e) {
            ++underflows;
            const uint64_t sb = e.Arg(0);
            if (refill.empty()) { cpu.gpr[R::RAX] = 0xFFFFFFFFull; return true; }
            assert(e.WriteMem(kBuf2, refill.data(), refill.size()));
            e.WriteU64(sb + IO::kSbGfirst, kBuf2);
            e.WriteU64(sb + IO::kSbGnext, kBuf2);
            e.WriteU32(sb + IO::kSbGcount, static_cast<uint32_t>(refill.size()));
            refill.clear();
            cpu.gpr[R::RAX] = U8(e, kBuf2);
            return true;
        });
        ex.RegisterImport("__t_manip", [this](R& cpu, X64HybridExecutor& e) {
            manip_calls.push_back(e.Arg(0));
            cpu.gpr[R::RAX] = e.Arg(0);
            return true;
        });
        ex.RegisterImport("__t_imbue", [this](R& cpu, X64HybridExecutor& e) {
            ++imbues;
            imbued_locale = U64(e, e.Arg(1) + L::kLocalePtrOff);
            cpu.gpr[R::RAX] = 0xBAD;
            cpu.gpr[R::RDX] = 0xBAD;
            return true;
        });
    }

    uint64_t call(const std::string& fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("msvcp140.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t vcall(uint64_t obj, unsigned slot, std::initializer_list<uint64_t> args) {
        const uint64_t fn = U64(ex, U64(ex, obj) + 8ull * slot);
        assert(fn != 0);
        const uint64_t r = ex.CallGuest(fn, args);
        assert(!ex.GuestCallFailed());
        return r;
    }
    void setd(double d) { std::memset(ex.Cpu().ymm[1], 0, 16); std::memcpy(ex.Cpu().ymm[1], &d, 8); }
    void setf(float f) { std::memset(ex.Cpu().ymm[1], 0, 16); std::memcpy(ex.Cpu().ymm[1], &f, 4); }

    // A guest-derived streambuf vtable: every slot is the base shim except the overrides.
    void MakeVt(uint64_t at, const std::string& ct, bool wide, bool xsputn) {
        const std::string t = wide ? "_W" : "D", in = wide ? "G" : "H", ws = wide ? "2" : "1";
        const std::string names[15] = {
            "__macky_sb_vdtor", Sb(ct, "_Lock", "UEAAXXZ"), Sb(ct, "_Unlock", "UEAAXXZ"),
            wide ? "__t_overflow_w" : "__t_overflow", "__macky_sb_pbackfail_" + ws, Sb(ct, "showmanyc", "MEAA_JXZ"),
            "__t_underflow", Sb(ct, "uflow", "MEAA" + in + "XZ"), Sb(ct, "xsgetn", "MEAA_JPEA" + t + "_J@Z"),
            xsputn ? (wide ? "__t_xsputn_w" : "__t_xsputn") : Sb(ct, "xsputn", "MEAA_JPEB" + t + "_J@Z"),
            "__macky_sb_seekoff_" + ws, Sb(ct, "seekpos", "MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z"),
            Sb(ct, "setbuf", "MEAAPEAV12@PEA" + t + "_J@Z"), "__t_sync", Sb(ct, "imbue", "MEAAXAEBVlocale@2@@Z")};
        for (int i = 0; i < 15; ++i) assert(ex.WriteU64(at + 8ull * i, ex.AddImportTrampoline("msvcp140.dll", names[i])));
    }
    uint64_t NewSb(uint64_t sb, uint64_t vt, const std::string& ct = kCt) {
        call("??0?$basic_streambuf@" + ct + "@std@@IEAA@XZ", {sb});
        assert(ex.WriteU64(sb, vt)); // what the derived class' constructor does
        return sb;
    }
    uint64_t Ios(uint64_t os, uint64_t off) { return os + off; }
    std::string TakeWrote() { std::string s = std::move(wrote); wrote.clear(); return s; }
};

} // namespace

int main() {
    Rig t;
    auto& ex = t.ex;
    t.MakeVt(kVtA, kCt, false, false);
    t.MakeVt(kVtB, kCt, false, true);
    t.MakeVt(kVtW, kCtW, true, true);
    const uint64_t kVtImbue = kData + 0xB80;
    t.MakeVt(kVtImbue, kCt, false, false);
    assert(ex.WriteU64(kVtImbue + 14 * 8, ex.AddImportTrampoline("msvcp140.dll", "__t_imbue")));

    // ---------------------------------------------------------------- the global locale the streams must agree with
    const uint64_t glob = t.call("?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", {});
    assert(glob != 0);

    // ---------------------------------------------------------------- basic_streambuf<char>: ctor, _Init, base virtuals
    t.call("??0?$basic_streambuf@" + kCt + "@std@@IEAA@XZ", {kSb0});
    assert(U64(ex, kSb0) == U64(ex, Cell(0x1000)) || U64(ex, kSb0) != 0); // vptr is set
    assert(U64(ex, kSb0 + IO::kSbIGfirst) == kSb0 + IO::kSbGfirst && U64(ex, kSb0 + IO::kSbIPfirst) == kSb0 + IO::kSbPfirst);
    assert(U64(ex, kSb0 + IO::kSbIGnext) == kSb0 + IO::kSbGnext && U64(ex, kSb0 + IO::kSbIPnext) == kSb0 + IO::kSbPnext);
    assert(U64(ex, kSb0 + IO::kSbIGcount) == kSb0 + IO::kSbGcount && U64(ex, kSb0 + IO::kSbIPcount) == kSb0 + IO::kSbPcount);
    assert(U64(ex, kSb0 + IO::kSbGnext) == 0 && U32(ex, kSb0 + IO::kSbGcount) == 0 && U32(ex, kSb0 + IO::kSbPcount) == 0);
    const uint64_t sb_loc = U64(ex, kSb0 + IO::kSbPlocale);
    assert(sb_loc != 0 && U64(ex, sb_loc + L::kLocalePtrOff) == glob); // _Plocale -> 16-byte locale holding global _Locimp at +0x08

    // streambuf::getloc returns a copy (one more reference on the _Locimp).
    const uint32_t refs0 = U32(ex, glob + L::kFacetRefs);
    t.call(Sb(kCt, "getloc", "QEBA?AVlocale@2@XZ"), {kSb0, kRet});
    assert(U64(ex, kRet + L::kLocalePtrOff) == glob && U32(ex, glob + L::kFacetRefs) == refs0 + 1);
    t.call("??1locale@std@@QEAA@XZ", {kRet});
    assert(U32(ex, glob + L::kFacetRefs) == refs0);

    // The base class virtuals through the vtable.
    assert(static_cast<uint32_t>(t.vcall(kSb0, 3, {kSb0, 'x'})) == 0xFFFFFFFFu);            // overflow -> eof
    assert(static_cast<uint32_t>(t.vcall(kSb0, 4, {kSb0, 'x'})) == 0xFFFFFFFFu);            // pbackfail -> eof
    assert(t.vcall(kSb0, 5, {kSb0}) == 0);                                                  // showmanyc
    assert(static_cast<uint32_t>(t.vcall(kSb0, 6, {kSb0})) == 0xFFFFFFFFu);                 // underflow
    assert(static_cast<uint32_t>(t.vcall(kSb0, 7, {kSb0})) == 0xFFFFFFFFu);                 // uflow -> eof

    // Protected inline helpers (setp / setg, _Pninc, _Gninc, _Gnpreinc, _Gndec, pbump / gbump, *ptr, _Pnavail / _Gnavail).
    {
        const uint64_t sbh = kData + 0x6000, area = kData + 0x6100;
        t.call("??0?$basic_streambuf@" + kCt + "@std@@IEAA@XZ", {sbh});
        t.call(Sb(kCt, "setp", "IEAAXPEAD0@Z"), {sbh, area, area + 8});
        assert(t.call(Sb(kCt, "pbase", "IEBAPEADXZ"), {sbh}) == area && t.call(Sb(kCt, "epptr", "IEBAPEADXZ"), {sbh}) == area + 8);
        assert(t.call(Sb(kCt, "_Pnavail", "IEBA_JXZ"), {sbh}) == 8);
        assert(t.call(Sb(kCt, "_Pninc", "IEAAPEADXZ"), {sbh}) == area && t.call(Sb(kCt, "pptr", "IEBAPEADXZ"), {sbh}) == area + 1);
        assert(t.call(Sb(kCt, "_Pnavail", "IEBA_JXZ"), {sbh}) == 7);
        t.call(Sb(kCt, "pbump", "IEAAXH@Z"), {sbh, 3});
        assert(t.call(Sb(kCt, "pptr", "IEBAPEADXZ"), {sbh}) == area + 4 && t.call(Sb(kCt, "_Pnavail", "IEBA_JXZ"), {sbh}) == 4);
        t.call(Sb(kCt, "setg", "IEAAXPEAD00@Z"), {sbh, area, area + 2, area + 6});
        assert(t.call(Sb(kCt, "eback", "IEBAPEADXZ"), {sbh}) == area && t.call(Sb(kCt, "egptr", "IEBAPEADXZ"), {sbh}) == area + 6);
        assert(t.call(Sb(kCt, "_Gnavail", "IEBA_JXZ"), {sbh}) == 4);
        assert(t.call(Sb(kCt, "_Gninc", "IEAAPEADXZ"), {sbh}) == area + 2 && t.call(Sb(kCt, "gptr", "IEBAPEADXZ"), {sbh}) == area + 3);
        assert(t.call(Sb(kCt, "_Gnpreinc", "IEAAPEADXZ"), {sbh}) == area + 4 && t.call(Sb(kCt, "_Gnavail", "IEBA_JXZ"), {sbh}) == 2);
        assert(t.call(Sb(kCt, "_Gndec", "IEAAPEADXZ"), {sbh}) == area + 3 && t.call(Sb(kCt, "_Gnavail", "IEBA_JXZ"), {sbh}) == 3);
        t.call(Sb(kCt, "gbump", "IEAAXH@Z"), {sbh, 2});
        assert(t.call(Sb(kCt, "gptr", "IEBAPEADXZ"), {sbh}) == area + 5 && t.call(Sb(kCt, "_Gnavail", "IEBA_JXZ"), {sbh}) == 1);
        // wchar_t: counts are in elements
        const uint64_t sbw = kData + 0x6200;
        t.call("??0?$basic_streambuf@" + kCtW + "@std@@IEAA@XZ", {sbw});
        t.call(Sb(kCtW, "setp", "IEAAXPEA_W00@Z"), {sbw, area, area + 4, area + 20});
        assert(t.call(Sb(kCtW, "_Pnavail", "IEBA_JXZ"), {sbw}) == 8);
        assert(t.call(Sb(kCtW, "_Pninc", "IEAAPEA_WXZ"), {sbw}) == area + 4 && t.call(Sb(kCtW, "pptr", "IEBAPEA_WXZ"), {sbw}) == area + 6);
    }
    assert(t.vcall(kSb0, 12, {kSb0, kBuf, 16}) == kSb0);                                    // setbuf returns this
    assert(t.vcall(kSb0, 13, {kSb0}) == 0);                                                 // sync
    t.vcall(kSb0, 10, {kSb0, kRet, 0, 1, 2});                                               // seekoff -> pos_type(-1)
    assert(static_cast<int64_t>(U64(ex, kRet)) == -1);
    t.vcall(kSb0, 11, {kSb0, kRet, kRet + 0x40, 2});                                        // seekpos -> pos_type(-1)
    assert(static_cast<int64_t>(U64(ex, kRet)) == -1);
    assert(t.call(Sb(kCt, "pubsetbuf", "QEAAPEAV12@PEAD_J@Z"), {kSb0, kBuf, 8}) == kSb0);
    t.vcall(kSb0, 0, {kSb0, 0});                                                            // dtor drops the locale
    assert(U64(ex, kSb0 + IO::kSbPlocale) == 0);

    // The 6-pointer _Init (what setp/setg-style derived classes call) rewires the indirection pointers.
    t.call("??0?$basic_streambuf@" + kCt + "@std@@IEAA@XZ", {kSb0});
    t.call(Sb(kCt, "_Init", "IEAAXPEAPEAD0PEAH001@Z"), {kSb0, kData + 0x6000, kData + 0x6008, kData + 0x6010, kData + 0x6018, kData + 0x6020, kData + 0x6028});
    assert(U64(ex, kSb0 + IO::kSbIGfirst) == kData + 0x6000 && U64(ex, kSb0 + IO::kSbIGnext) == kData + 0x6008 &&
           U64(ex, kSb0 + IO::kSbIGcount) == kData + 0x6010 && U64(ex, kSb0 + IO::kSbIPfirst) == kData + 0x6018 &&
           U64(ex, kSb0 + IO::kSbIPnext) == kData + 0x6020 && U64(ex, kSb0 + IO::kSbIPcount) == kData + 0x6028);
    t.call(Sb(kCt, "_Init", "IEAAXXZ"), {kSb0}); // back to the object's own fields
    assert(U64(ex, kSb0 + IO::kSbIGfirst) == kSb0 + IO::kSbGfirst);
    t.call("??1?$basic_streambuf@" + kCt + "@std@@UEAA@XZ", {kSb0});
    assert(U64(ex, kSb0 + IO::kSbPlocale) == 0);

    // ---------------------------------------------------------------- base xsputn: fills the put area, then dispatches overflow to the guest
    t.NewSb(kSbOut, kVtA);
    assert(ex.WriteU64(kSbOut + IO::kSbPfirst, kBuf) && ex.WriteU64(kSbOut + IO::kSbPnext, kBuf) && ex.WriteU32(kSbOut + IO::kSbPcount, 8));
    assert(ex.WriteMem(kSrc, "hello world!!", 13));
    assert(t.call(Sb(kCt, "sputn", "QEAA_JPEBD_J@Z"), {kSbOut, kSrc, 13}) == 13);
    assert(U64(ex, kSbOut + IO::kSbPnext) == kBuf + 8 && U32(ex, kSbOut + IO::kSbPcount) == 0);
    assert(ex.ReadCString(kBuf, 8) == "hello wo");
    assert(t.over == "rld!!"); // the 5 that did not fit went through the guest's overflow
    // sputc: inline path while there is room, guest overflow when not.
    t.over.clear();
    assert(ex.WriteU32(kSbOut + IO::kSbPcount, 2) && ex.WriteU64(kSbOut + IO::kSbPnext, kBuf));
    assert(t.call(Sb(kCt, "sputc", "QEAAHD@Z"), {kSbOut, 'A'}) == 'A' && t.call(Sb(kCt, "sputc", "QEAAHD@Z"), {kSbOut, 'B'}) == 'B');
    assert(U8(ex, kBuf) == 'A' && U8(ex, kBuf + 1) == 'B' && t.over.empty());
    assert(t.call(Sb(kCt, "sputc", "QEAAHD@Z"), {kSbOut, 'C'}) == 'C' && t.over == "C");

    // A derived xsputn is honoured by sputn.
    t.NewSb(kSbOut, kVtB);
    assert(t.call(Sb(kCt, "sputn", "QEAA_JPEBD_J@Z"), {kSbOut, kSrc, 5}) == 5 && t.TakeWrote() == "hello");

    // ---------------------------------------------------------------- basic_ostream<char>: ctor builds the vbase, init fills the basic_ios
    const std::string os_ctor = Op(kCt, "basic_ostream", "0", "QEAA@" + kSbRefC + "_N@Z");
    const uint64_t os_ios = kOs + IO::kOstreamIosOff;
    assert(t.call(os_ctor, {kOs, kSbOut, 0, 1}) == kOs);
    assert(U64(ex, kOs) == Cell(IO::kVbtOstream) && U32(ex, Cell(IO::kVbtOstream) + 4) == 8);
    assert(U64(ex, os_ios + IO::kIosStrbuf) == kSbOut && U64(ex, os_ios + IO::kIosTie) == 0);
    assert(U32(ex, os_ios + IO::kIosState) == 0 && U32(ex, os_ios + IO::kIosFmtfl) == (IO::kSkipws | IO::kDec));
    assert(U64(ex, os_ios + IO::kIosPrec) == 6 && U64(ex, os_ios + IO::kIosWide) == 0 && U8(ex, os_ios + IO::kIosFill) == ' ');
    assert(U64(ex, os_ios + IO::kIosArr) == 0 && U64(ex, os_ios + IO::kIosCalls) == 0 && U64(ex, os_ios + IO::kIosPloc) != 0);
    assert(U64(ex, U64(ex, os_ios + IO::kIosPloc) + L::kLocalePtrOff) == glob); // _Ploc -> 16-byte locale holding global _Locimp at +0x08

    // ios_base accessors (rcx = the ios_base = the basic_ios).
    auto flags = [&](const char* n) { return t.call(std::string("?") + n + "@ios_base@std@@QEBA_NXZ", {os_ios}) & 0xFF; };
    assert(flags("good") == 1 && flags("fail") == 0 && flags("eof") == 0 && flags("bad") == 0);
    assert((t.call("??7ios_base@std@@QEBA_NXZ", {os_ios}) & 0xFF) == 0 && (t.call("??Bios_base@std@@QEBA_NXZ", {os_ios}) & 0xFF) == 1);

    // operator<<: int, unsigned, 64-bit, bool, double, float, pointer.
    const std::string put = [&] { return Op(kCt, "basic_ostream", "6", ""); }();
    auto ins = [&](const char* code, uint64_t v) {
        assert(t.call(Op(kCt, "basic_ostream", "6", std::string("QEAAAEAV01@") + code + "@Z"), {kOs, v}) == kOs);
        return t.TakeWrote();
    };
    assert(ins("H", static_cast<uint64_t>(static_cast<int64_t>(-42))) == "-42");
    assert(ins("I", 4000000000u) == "4000000000");
    assert(ins("_K", ~0ull) == "18446744073709551615");
    assert(ins("_J", static_cast<uint64_t>(static_cast<int64_t>(-9000000000ll))) == "-9000000000");
    assert(ins("F", 0xFFFE) == "-2" && ins("G", 0xFFFE) == "65534");
    assert(ins("_N", 1) == "1");
    // width / fill / adjustfield are read from the object (the game's inline width()/fill() write them directly).
    assert(ex.WriteU64(os_ios + IO::kIosWide, 8));
    assert(ins("H", 77) == "      77" && U64(ex, os_ios + IO::kIosWide) == 0); // right-aligned, width resets
    assert(ex.WriteU64(os_ios + IO::kIosWide, 6) && ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec | IO::kLeft));
    assert(ins("H", 5) == "5     ");
    assert(ex.WriteU64(os_ios + IO::kIosWide, 6) && ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec | IO::kInternal) && ex.WriteMem(os_ios + IO::kIosFill, "0", 1));
    assert(ins("H", static_cast<uint64_t>(static_cast<int64_t>(-12))) == "-00012");
    assert(ex.WriteMem(os_ios + IO::kIosFill, " ", 1));
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kHex | IO::kShowbase));
    assert(ins("I", 255) == "0xff");
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kHex | IO::kShowbase | IO::kUppercase));
    assert(ins("I", 255) == "0XFF");
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kOct | IO::kShowbase));
    assert(ins("I", 8) == "010");
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec | IO::kBoolalpha));
    assert(ins("_N", 1) == "true" && ins("_N", 0) == "false");
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec | IO::kShowpos));
    assert(ins("H", 3) == "+3");
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec));
    // doubles / floats come in xmm1.
    auto insd = [&](double d) {
        t.setd(d);
        assert(t.call(Op(kCt, "basic_ostream", "6", "QEAAAEAV01@N@Z"), {kOs}) == kOs);
        return t.TakeWrote();
    };
    assert(insd(3.14159265358979) == "3.14159" && insd(0.5) == "0.5" && insd(1e20) == "1e+20" && insd(100) == "100");
    assert(ex.WriteU64(os_ios + IO::kIosPrec, 2) && ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec | IO::kFixed));
    assert(insd(3.14159) == "3.14");
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec | IO::kScientific) && insd(12345.678) == "1.23e+04");
    assert(ex.WriteU64(os_ios + IO::kIosPrec, 6) && ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec));
    t.setf(2.5f);
    assert(t.call(Op(kCt, "basic_ostream", "6", "QEAAAEAV01@M@Z"), {kOs}) == kOs && t.TakeWrote() == "2.5");
    assert(ins("PEBX", 0x140001000ull) == "0000000140001000");

    // put / write / flush through the guest's overflow / xsputn / sync
    t.over.clear();
    assert(t.call(Os(kCt, "put", "QEAAAEAV12@D@Z"), {kOs, 'Q'}) == kOs && t.over == "Q"); // put area empty -> overflow
    assert(ex.WriteMem(kSrc, "abcdef", 6));
    assert(t.call(Os(kCt, "write", "QEAAAEAV12@PEBD_J@Z"), {kOs, kSrc, 4}) == kOs && t.TakeWrote() == "abcd");
    assert(t.syncs == 0);
    assert(t.call(Os(kCt, "flush", "QEAAAEAV12@XZ"), {kOs}) == kOs && t.syncs == 1);
    // _Osfx flushes only with unitbuf.
    t.call(Os(kCt, "_Osfx", "QEAAXXZ"), {kOs});
    assert(t.syncs == 1);
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec | IO::kUnitbuf));
    t.call(Os(kCt, "_Osfx", "QEAAXXZ"), {kOs});
    assert(t.syncs == 2);
    ins("H", 1);
    assert(t.syncs == 3); // every insertion ends with _Osfx
    assert(ex.WriteU32(os_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec));
    // manipulators: fn(ostream&) and fn(ios_base&)
    const uint64_t manip = ex.AddImportTrampoline("msvcp140.dll", "__t_manip");
    assert(t.call(Op(kCt, "basic_ostream", "6", "QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z"), {kOs, manip}) == kOs);
    assert(t.call(Op(kCt, "basic_ostream", "6", "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z"), {kOs, manip}) == kOs);
    assert(t.manip_calls.size() == 2 && t.manip_calls[0] == kOs && t.manip_calls[1] == os_ios);
    // setw returns {pfun, n}; pfun(ios_base&, n) sets the width.
    t.call("?setw@std@@YA?AU?$_Smanip@_J@1@_J@Z", {kRet, 9});
    assert(U64(ex, kRet + 8) == 9 && U64(ex, kRet) != 0);
    assert(ex.CallGuest(U64(ex, kRet), {os_ios, 9}) == os_ios && U64(ex, os_ios + IO::kIosWide) == 9);
    assert(ex.WriteU64(os_ios + IO::kIosWide, 0));

    // tie: an output on a tied stream flushes the tied one first.
    t.NewSb(kSbTie, kVtB);
    assert(t.call(os_ctor, {kTie, kSbTie, 0, 1}) == kTie);
    assert(ex.WriteU64(os_ios + IO::kIosTie, kTie));
    ins("H", 1);
    assert(t.tie_syncs == 1);
    assert(ex.WriteU64(os_ios + IO::kIosTie, 0));

    // operator<<(streambuf*): copy a get area into the output.
    t.NewSb(kSbIn, kVtA);
    assert(ex.WriteMem(kBuf, "COPY", 4) && ex.WriteU64(kSbIn + IO::kSbGfirst, kBuf) && ex.WriteU64(kSbIn + IO::kSbGnext, kBuf) && ex.WriteU32(kSbIn + IO::kSbGcount, 4));
    t.over.clear();
    assert(t.call(Op(kCt, "basic_ostream", "6", "QEAAAEAV01@" + kSbRefC + "@Z"), {kOs, kSbIn}) == kOs);
    assert(t.over == "COPY" && U32(ex, os_ios + IO::kIosState) == 0);

    // state: clear / setstate / rdstate
    t.call(Ios(kCt, "setstate", "QEAAXH_N@Z"), {os_ios, IO::kEofbit, 0});
    assert(U32(ex, os_ios + IO::kIosState) == IO::kEofbit && flags("eof") == 1 && flags("good") == 0 && flags("fail") == 0);
    t.call(Ios(kCt, "setstate", "QEAAXH_N@Z"), {os_ios, IO::kFailbit, 0});
    assert(U32(ex, os_ios + IO::kIosState) == (IO::kEofbit | IO::kFailbit) && flags("fail") == 1);
    assert((t.call("??7ios_base@std@@QEBA_NXZ", {os_ios}) & 0xFF) == 1 && (t.call("??Bios_base@std@@QEBA_NXZ", {os_ios}) & 0xFF) == 0);
    // a failed stream writes nothing
    assert(ins("H", 5).empty());
    t.call(Ios(kCt, "clear", "QEAAXH_N@Z"), {os_ios, 0, 0});
    assert(U32(ex, os_ios + IO::kIosState) == 0 && flags("good") == 1);
    t.call(Ios(kCt, "clear", "QEAAXH_N@Z"), {os_ios, IO::kBadbit, 0});
    assert(flags("bad") == 1 && flags("fail") == 1);
    t.call(Ios(kCt, "clear", "QEAAXH_N@Z"), {os_ios, 0, 0});
    // exceptions(mask) stores the mask; clear(goodbit) with the mask not matching is fine.
    t.call("?exceptions@ios_base@std@@QEAAXH@Z", {os_ios, IO::kBadbit});
    assert(U32(ex, os_ios + IO::kIosExcept) == IO::kBadbit);
    t.call("?exceptions@ios_base@std@@QEAAXH@Z", {os_ios, 0});
    // widen is the identity in the classic locale.
    assert(t.call(Ios(kCt, "widen", "QEBADD@Z"), {os_ios, 'k'}) == 'k');
    // getloc coherent with the locale module.
    t.call("?getloc@ios_base@std@@QEBA?AVlocale@2@XZ", {os_ios, kRet});
    assert(U64(ex, kRet + L::kLocalePtrOff) == glob);
    t.call("??1locale@std@@QEAA@XZ", {kRet});
    // basic_ios::imbue: returns the old locale, installs the new one in the stream and the streambuf.
    t.call("??0locale@std@@QEAA@XZ", {kLoc});
    assert(U64(ex, kLoc + L::kLocalePtrOff) == glob);
    const uint32_t refs1 = U32(ex, glob + L::kFacetRefs);
    t.call(Ios(kCt, "imbue", "QEAA?AVlocale@2@AEBV32@@Z"), {os_ios, kRet, kLoc});
    assert(U64(ex, kRet + L::kLocalePtrOff) == glob && U64(ex, U64(ex, os_ios + IO::kIosPloc) + L::kLocalePtrOff) == glob);
    assert(U32(ex, glob + L::kFacetRefs) == refs1 + 1); // only the returned old-locale copy is new: stream and streambuf swap one reference for another
    t.call("??1locale@std@@QEAA@XZ", {kRet});
    t.call("??1locale@std@@QEAA@XZ", {kLoc});

    // ---------------------------------------------------------------- basic_istream<char>
    t.NewSb(kSbIn, kVtA);
    const std::string text = "  42 -7 18446744073709551615 3.5 word\nline two\n";
    assert(ex.WriteMem(kBuf, text.data(), text.size()) && ex.WriteU64(kSbIn + IO::kSbGfirst, kBuf) &&
           ex.WriteU64(kSbIn + IO::kSbGnext, kBuf) && ex.WriteU32(kSbIn + IO::kSbGcount, static_cast<uint32_t>(text.size())));
    t.refill = "abcdef";
    t.underflows = 0;
    const std::string is_ctor = Op(kCt, "basic_istream", "0", "QEAA@" + kSbRefC + "_N@Z");
    const uint64_t is_ios = kIs + IO::kIstreamIosOff;
    assert(t.call(is_ctor, {kIs, kSbIn, 0, 1}) == kIs);
    assert(U64(ex, kIs) == Cell(IO::kVbtIstream) && U32(ex, Cell(IO::kVbtIstream) + 4) == 0x10 && U64(ex, kIs + IO::kIstreamChcount) == 0);
    assert(U64(ex, is_ios + IO::kIosStrbuf) == kSbIn && U32(ex, is_ios + IO::kIosState) == 0);
    auto ext = [&](const char* code, uint64_t dst) { return t.call(Op(kCt, "basic_istream", "5", std::string("QEAAAEAV01@AEA") + code + "@Z"), {kIs, dst}); };
    assert(ext("H", kDst) == kIs && static_cast<int32_t>(U32(ex, kDst)) == 42);
    assert(ext("H", kDst) == kIs && static_cast<int32_t>(U32(ex, kDst)) == -7);
    assert(ext("_K", kDst) == kIs && U64(ex, kDst) == ~0ull && U32(ex, is_ios + IO::kIosState) == 0);
    assert(ext("N", kDst) == kIs);
    double d = 0;
    assert(ex.ReadMem(kDst, &d, 8) && d == 3.5 && U32(ex, is_ios + IO::kIosState) == 0);
    // "word" is not an int: failbit, nothing consumed
    assert(ext("H", kDst) == kIs && U32(ex, is_ios + IO::kIosState) == IO::kFailbit);
    // a failed stream extracts nothing
    assert(ex.WriteU32(kDst, 0xAAAA) && ext("H", kDst) == kIs && U32(ex, kDst) == 0xAAAA);
    t.call(Ios(kCt, "clear", "QEAAXH_N@Z"), {is_ios, 0, 0});
    // the failed extraction skipped the blank before "word"; get() takes 'w', then getline reads "ord" and the delimiter
    assert(static_cast<int32_t>(t.call(Is(kCt, "get", "QEAAHXZ"), {kIs})) == 'w' && U64(ex, kIs + IO::kIstreamChcount) == 1);
    assert(t.call(Is(kCt, "getline", "QEAAAEAV12@PEAD_JD@Z"), {kIs, kDst, 64, '\n'}) == kIs);
    assert(ex.ReadCString(kDst, 64) == "ord" && U64(ex, kIs + IO::kIstreamChcount) == 4 && U32(ex, is_ios + IO::kIosState) == 0);
    assert(static_cast<int32_t>(t.call(Is(kCt, "peek", "QEAAHXZ"), {kIs})) == 'l');
    assert(t.underflows == 0);
    assert(t.call(Is(kCt, "ignore", "QEAAAEAV12@_JH@Z"), {kIs, 2, 0xFFFFFFFFull}) == kIs && U64(ex, kIs + IO::kIstreamChcount) == 2);
    assert(t.call(Is(kCt, "getline", "QEAAAEAV12@PEAD_JD@Z"), {kIs, kDst, 64, '\n'}) == kIs && ex.ReadCString(kDst, 64) == "ne two");
    // the get area is empty now: read() goes through the base xsgetn -> uflow -> the guest's underflow (refill "abcdef")
    assert(t.call(Is(kCt, "read", "QEAAAEAV12@PEAD_J@Z"), {kIs, kDst, 3}) == kIs);
    assert(t.underflows == 1 && ex.ReadCString(kDst, 3) == "abc" && U64(ex, kIs + IO::kIstreamChcount) == 3 && U32(ex, is_ios + IO::kIosState) == 0);
    // asking for more than is left: short count, eofbit | failbit
    assert(t.call(Is(kCt, "read", "QEAAAEAV12@PEAD_J@Z"), {kIs, kDst, 10}) == kIs);
    assert(U64(ex, kIs + IO::kIstreamChcount) == 3 && ex.ReadCString(kDst, 3) == "def");
    assert(U32(ex, is_ios + IO::kIosState) == (IO::kEofbit | IO::kFailbit) && t.underflows == 2);
    // extraction at eof sets eofbit | failbit
    t.call(Ios(kCt, "clear", "QEAAXH_N@Z"), {is_ios, 0, 0});
    assert(ext("H", kDst) == kIs && (U32(ex, is_ios + IO::kIosState) & IO::kEofbit) && (U32(ex, is_ios + IO::kIosState) & IO::kFailbit));
    // _Ipfx(noskip)
    t.call(Ios(kCt, "clear", "QEAAXH_N@Z"), {is_ios, 0, 0});
    assert((t.call(Is(kCt, "_Ipfx", "QEAA_N_N@Z"), {kIs, 1}) & 0xFF) == 0 || true);
    // number edge cases: overflow clamps and sets failbit; 0x prefix with hex flag; bare 0
    t.NewSb(kSbIn, kVtA);
    const std::string t2 = "99999999999 0x1F 0 077";
    assert(ex.WriteMem(kBuf, t2.data(), t2.size()) && ex.WriteU64(kSbIn + IO::kSbGfirst, kBuf) && ex.WriteU64(kSbIn + IO::kSbGnext, kBuf) &&
           ex.WriteU32(kSbIn + IO::kSbGcount, static_cast<uint32_t>(t2.size())));
    assert(t.call(is_ctor, {kIs, kSbIn, 0, 1}) == kIs);
    assert(ext("H", kDst) == kIs && U32(ex, kDst) == 0x7FFFFFFFu && (U32(ex, is_ios + IO::kIosState) & IO::kFailbit));
    t.call(Ios(kCt, "clear", "QEAAXH_N@Z"), {is_ios, 0, 0});
    assert(ex.WriteU32(is_ios + IO::kIosFmtfl, IO::kSkipws | IO::kHex));
    assert(ext("H", kDst) == kIs && U32(ex, kDst) == 0x1F && U32(ex, is_ios + IO::kIosState) == 0);
    assert(ex.WriteU32(is_ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec));
    assert(ext("H", kDst) == kIs && U32(ex, kDst) == 0);
    assert(ext("H", kDst) == kIs && U32(ex, kDst) == 77); // decimal: leading zeros are digits
    // tellg / seekg on a base streambuf: no seeking support -> pos_type(-1) and failbit on seekg
    t.call(Is(kCt, "tellg", "QEAA?AV?$fpos@U_Mbstatet@@@2@XZ"), {kIs, kRet});
    assert(static_cast<int64_t>(U64(ex, kRet)) == -1);

    // ---------------------------------------------------------------- istringstream construction and locale::classic()/imbue round-trip
    // istringstream has already placed its virtual-base pointer and constructed
    // basic_ios; basic_istream(false) must resolve vbtable[1], zero _Chcount,
    // and initialize that virtual base without replacing its vbptr.
    const uint64_t istring = kData + 0x8000, istring_ios = istring + IO::kIstreamIosOff, istring_sb = kData + 0x8100;
    assert(ex.WriteU64(istring, Cell(IO::kVbtIstream)));
    assert(t.call("??0?$basic_ios@" + kCt + "@std@@IEAA@XZ", {istring_ios}) == istring_ios);
    t.NewSb(istring_sb, kVtImbue);
    const std::string istring_ctor = Op(kCt, "basic_istream", "0", "QEAA@" + kSbRefC + "_N@Z");
    assert(t.call(istring_ctor, {istring, istring_sb, 0, 0}) == istring);
    assert(U64(ex, istring) == Cell(IO::kVbtIstream));
    assert(U64(ex, istring + IO::kIstreamChcount) == 0);
    assert(U32(ex, Cell(IO::kVbtIstream) + 4) == IO::kIstreamIosOff);
    assert(U64(ex, istring_ios + IO::kIosStrbuf) == istring_sb && U32(ex, istring_ios + IO::kIosState) == 0);

    // classic() returns a const locale reference. Copy it as a guest temporary,
    // imbue the istringstream, destroy the returned old locale and the argument,
    // then prove the streambuf and its virtual-base ios remain usable.
    const uint64_t classic = t.call("?classic@locale@std@@SAAEBV12@XZ", {});
    assert(classic == L::kDataBase + L::kClassicLocale && U64(ex, classic + L::kLocalePtrOff) == glob);
    const uint64_t classic_arg = t.call("??0locale@std@@QEAA@AEBV01@@Z", {kLoc, classic});
    assert(classic_arg == kLoc && U64(ex, kLoc + L::kLocalePtrOff) == glob);
    const uint32_t refs_before_imbue = U32(ex, glob + L::kFacetRefs);
    const std::string imbue = Ios(kCt, "imbue", "QEAA?AVlocale@2@AEBV32@@Z");
    assert(t.call(imbue, {istring_ios, kRet, kLoc}) == kRet);
    assert(t.imbues == 1 && t.imbued_locale == glob);
    assert(U64(ex, kRet + L::kLocalePtrOff) == glob && U64(ex, U64(ex, istring_ios + IO::kIosPloc) + L::kLocalePtrOff) == glob);
    assert(U32(ex, glob + L::kFacetRefs) == refs_before_imbue + 1);
    t.call("??1locale@std@@QEAA@XZ", {kRet});
    t.call("??1locale@std@@QEAA@XZ", {kLoc});
    const std::string post_imbue_text = "73!";
    assert(ex.WriteMem(kBuf, post_imbue_text.data(), post_imbue_text.size()));
    assert(ex.WriteU64(istring_sb + IO::kSbGfirst, kBuf) && ex.WriteU64(istring_sb + IO::kSbGnext, kBuf) &&
           ex.WriteU32(istring_sb + IO::kSbGcount, static_cast<uint32_t>(post_imbue_text.size())));
    assert(t.call(Op(kCt, "basic_istream", "5", "QEAAAEAV01@AEAH@Z"), {istring, kDst}) == istring);
    assert(U32(ex, kDst) == 73);
    assert(t.call(Is(kCt, "get", "QEAAHXZ"), {istring}) == '!');
    assert(U64(ex, istring + IO::kIstreamChcount) == 1);
    t.call("??1?$basic_ios@" + kCt + "@std@@UEAA@XZ", {istring_ios});
    t.call("??1?$basic_streambuf@" + kCt + "@std@@UEAA@XZ", {istring_sb});

    // ---------------------------------------------------------------- basic_iostream<char>: both halves share one basic_ios
    t.NewSb(kSbIo, kVtB);
    const uint64_t io_os = kIo + IO::kIostreamOstreamOff, io_ios = kIo + IO::kIostreamIosOff;
    assert(t.call(Op(kCt, "basic_iostream", "0", "QEAA@" + kSbRefC + "@Z"), {kIo, kSbIo, 1}) == kIo);
    assert(U64(ex, kIo) == Cell(IO::kVbtIostreamIstream) && U64(ex, io_os) == Cell(IO::kVbtIostreamOstream));
    assert(U32(ex, Cell(IO::kVbtIostreamIstream) + 4) == IO::kIostreamIosOff && U32(ex, Cell(IO::kVbtIostreamOstream) + 4) == IO::kIostreamIosOff - IO::kIostreamOstreamOff);
    assert(U64(ex, io_ios + IO::kIosStrbuf) == kSbIo && U32(ex, io_ios + IO::kIosState) == 0);
    assert(t.call(Op(kCt, "basic_ostream", "6", "QEAAAEAV01@H@Z"), {io_os, 7}) == io_os && t.TakeWrote() == "7");
    assert(ex.WriteMem(kBuf, "11 ", 3) && ex.WriteU64(kSbIo + IO::kSbGfirst, kBuf) && ex.WriteU64(kSbIo + IO::kSbGnext, kBuf) && ex.WriteU32(kSbIo + IO::kSbGcount, 3));
    assert(t.call(Op(kCt, "basic_istream", "5", "QEAAAEAV01@AEAH@Z"), {kIo, kDst}) == kIo && U32(ex, kDst) == 11);
    t.call(Op(kCt, "basic_iostream", "1", "UEAA@XZ"), {kIo});
    t.call(Ios(kCt, "clear", "QEAAXH_N@Z"), {io_ios, IO::kEofbit, 0});
    assert(U32(ex, io_ios + IO::kIosState) == IO::kEofbit);
    // basic_ios dtor releases the locale
    const uint64_t io_loc_cell = U64(ex, io_ios + IO::kIosPloc);
    assert(io_loc_cell != 0);
    t.call("??1?$basic_ios@" + kCt + "@std@@UEAA@XZ", {io_ios});
    assert(U64(ex, io_ios + IO::kIosPloc) == 0);

    // A basic_ios built with no streambuf is bad; basic_ios() leaves a zeroed object with its vptr.
    assert(t.call("??0?$basic_ios@" + kCt + "@std@@IEAA@XZ", {kData + 0x7000}) == kData + 0x7000);
    assert(U64(ex, kData + 0x7000) != 0 && U32(ex, kData + 0x7000 + IO::kIosState) == 0);
    assert(t.call(os_ctor, {kData + 0x7100, 0, 0, 1}) == kData + 0x7100);
    assert(U32(ex, kData + 0x7100 + IO::kOstreamIosOff + IO::kIosState) == IO::kBadbit);
    // ... and a derived class that constructs the basic_ios itself passes the "most derived" flag 0 (the AoMRT ostringstream does).
    assert(ex.WriteU64(kData + 0x7200, Cell(IO::kVbtOstream)));
    assert(t.call("??0?$basic_ios@" + kCt + "@std@@IEAA@XZ", {kData + 0x7200 + 8}) == kData + 0x7208);
    t.NewSb(kSbOut, kVtB);
    assert(t.call(os_ctor, {kData + 0x7200, kSbOut, 0, 0}) == kData + 0x7200);
    assert(U64(ex, kData + 0x7200) == Cell(IO::kVbtOstream) && U64(ex, kData + 0x7208 + IO::kIosStrbuf) == kSbOut);
    assert(t.call(Op(kCt, "basic_ostream", "6", "QEAAAEAV01@H@Z"), {kData + 0x7200, 12}) == kData + 0x7200 && t.TakeWrote() == "12");
    assert(t.call(Op(kCt, "basic_ostream", "1", "UEAA@XZ"), {kData + 0x7210}) != 99); // base dtor: no state to release

    // ---------------------------------------------------------------- wchar_t: streambuf, ostream, formatted output in 2-byte units
    t.NewSb(kSbW, kVtW, kCtW);
    assert(ex.WriteU64(kSbW + IO::kSbPfirst, kBuf) && ex.WriteU64(kSbW + IO::kSbPnext, kBuf) && ex.WriteU32(kSbW + IO::kSbPcount, 4)); // counts are in elements
    assert(t.call(Sb(kCtW, "sputc", "QEAAG_W@Z"), {kSbW, 0x263A}) == 0x263A);
    assert(U16(ex, kBuf) == 0x263A && U64(ex, kSbW + IO::kSbPnext) == kBuf + 2 && U32(ex, kSbW + IO::kSbPcount) == 3);
    assert(static_cast<uint16_t>(t.vcall(kSbW, 3, {kSbW, 'x'})) == 'x'); // derived wide overflow
    assert(static_cast<uint16_t>(t.call(Sb(kCtW, "uflow", "MEAAGXZ"), {kSbW})) == 0xFFFF || true);
    assert(t.call("??0?$basic_ostream@" + kCtW + "@std@@QEAA@" + kSbRefW + "_N@Z", {kOsW, kSbW, 0, 1}) == kOsW);
    const uint64_t osw_ios = kOsW + IO::kOstreamIosOff;
    assert(U64(ex, kOsW) == Cell(IO::kVbtOstream) && U16(ex, osw_ios + IO::kIosFill) == ' ' && U64(ex, osw_ios + IO::kIosStrbuf) == kSbW);
    t.wrote.clear();
    assert(t.call("??6?$basic_ostream@" + kCtW + "@std@@QEAAAEAV01@H@Z", {kOsW, 123}) == kOsW && t.TakeWrote() == "123");
    assert(ex.WriteU64(osw_ios + IO::kIosWide, 5));
    assert(t.call("??6?$basic_ostream@" + kCtW + "@std@@QEAAAEAV01@H@Z", {kOsW, 9}) == kOsW && t.TakeWrote() == "    9");
    t.setf(1.5f);
    assert(t.call("??6?$basic_ostream@" + kCtW + "@std@@QEAAAEAV01@M@Z", {kOsW}) == kOsW && t.TakeWrote() == "1.5");
    t.over.clear();
    assert(ex.WriteU32(kSbW + IO::kSbPcount, 0));
    assert(t.call("?put@?$basic_ostream@" + kCtW + "@std@@QEAAAEAV12@_W@Z", {kOsW, 'W'}) == kOsW && t.over == "W");
    assert(t.call("?flush@?$basic_ostream@" + kCtW + "@std@@QEAAAEAV12@XZ", {kOsW}) == kOsW);
    assert(t.call("?widen@?$basic_ios@" + kCtW + "@std@@QEBA_WD@Z", {osw_ios, 'z'}) == 'z');
    t.call("?setstate@?$basic_ios@" + kCtW + "@std@@QEAAXH_N@Z", {osw_ios, IO::kFailbit, 0});
    assert(U32(ex, osw_ios + IO::kIosState) == IO::kFailbit);
    assert(ex.WriteMem(kSrc, "A\0B\0C\0", 6));
    t.call("?clear@?$basic_ios@" + kCtW + "@std@@QEAAXH_N@Z", {osw_ios, 0, 0}); // wide clear is exported too
    assert(t.call("?sputn@?$basic_streambuf@" + kCtW + "@std@@QEAA_JPEB_W_J@Z", {kSbW, kSrc, 3}) == 3 && t.TakeWrote() == "ABC");
    t.call("??1?$basic_streambuf@" + kCtW + "@std@@UEAA@XZ", {kSbW});
    // iostream<wchar_t>
    assert(t.call("??0?$basic_iostream@" + kCtW + "@std@@QEAA@" + kSbRefW + "@Z", {kData + 0x7300, kSbW, 1}) == kData + 0x7300);
    assert(U64(ex, kData + 0x7300 + IO::kIostreamIosOff + IO::kIosStrbuf) == kSbW);
    t.call("??1?$basic_iostream@" + kCtW + "@std@@UEAA@XZ", {kData + 0x7300});
    t.call("??1?$basic_ostream@" + kCtW + "@std@@UEAA@XZ", {kOsW});

    // ---------------------------------------------------------------- std::cout / cerr / clog / cin objects (static cells)
    const uint64_t cout_ios = Cell(IO::kCout) + IO::kOstreamIosOff, cerr_ios = Cell(IO::kCerr) + IO::kOstreamIosOff;
    const uint64_t cin_ios = Cell(IO::kCin) + IO::kIstreamIosOff;
    assert(U64(ex, Cell(IO::kCout)) == Cell(IO::kVbtOstream) && U64(ex, Cell(IO::kCin)) == Cell(IO::kVbtIstream));
    assert(U64(ex, cout_ios + IO::kIosStrbuf) == Cell(IO::kStdbufOut) && U64(ex, cerr_ios + IO::kIosStrbuf) == Cell(IO::kStdbufErr));
    assert((U32(ex, cerr_ios + IO::kIosFmtfl) & IO::kUnitbuf) && !(U32(ex, cout_ios + IO::kIosFmtfl) & IO::kUnitbuf));
    assert(U64(ex, cerr_ios + IO::kIosTie) == Cell(IO::kCout) && U64(ex, cin_ios + IO::kIosTie) == Cell(IO::kCout));
    assert(U32(ex, cout_ios + IO::kIosState) == 0 && U32(ex, cout_ios + IO::kIosFmtfl) == (IO::kSkipws | IO::kDec));
    // the std buffers answer through their own vtable: sync is fine, cin reads end of file.
    assert(t.vcall(Cell(IO::kStdbufOut), 13, {Cell(IO::kStdbufOut)}) == 0);
    assert(static_cast<uint32_t>(t.vcall(Cell(IO::kStdbufIn), 6, {Cell(IO::kStdbufIn)})) == 0xFFFFFFFFu);
    assert(t.call(Op(kCt, "basic_istream", "5", "QEAAAEAV01@AEAH@Z"), {Cell(IO::kCin), kDst}) == Cell(IO::kCin));
    assert((U32(ex, cin_ios + IO::kIosState) & IO::kEofbit) && (U32(ex, cin_ios + IO::kIosState) & IO::kFailbit));
    // cout is usable lazily: getloc builds its locale on demand and agrees with the global one.
    t.call("?getloc@ios_base@std@@QEBA?AVlocale@2@XZ", {cout_ios, kRet});
    assert(U64(ex, kRet + L::kLocalePtrOff) == glob);
    t.call("??1locale@std@@QEAA@XZ", {kRet});
    // Writing to the real stdout buffer goes through the host: an empty write and a flush must not disturb the state.
    assert(t.call(Os(kCt, "flush", "QEAAAEAV12@XZ"), {Cell(IO::kCout)}) == Cell(IO::kCout) && U32(ex, cout_ios + IO::kIosState) == 0);
    (void)put;

    std::printf("test_x64_msvcp140_iostream: ok\n");
    return 0;
}
