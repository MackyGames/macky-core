#include "macky/x64_recomp/x64_shims_msvcp140_iostream.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_msvcp140_locale.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

using E = X64HybridExecutor;
using R = X64CpuState;
namespace IO = msvcp140_iostream;
namespace L = msvcp140_locale;

constexpr int64_t kStreamoffNone = -1;

// ---- guest memory helpers ----
uint64_t U64(E& e, uint64_t va) { uint64_t v = 0; e.ReadU64(va, v); return v; }
uint32_t U32(E& e, uint64_t va) { uint32_t v = 0; e.ReadU32(va, v); return v; }
int32_t I32(E& e, uint64_t va) { return static_cast<int32_t>(U32(e, va)); }
uint64_t Ret(R& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; return v; }
uint64_t Cell(uint64_t off) { return IO::kDataBase + off; }
bool InRegion(uint64_t va) { return va >= IO::kDataBase && va < IO::kDataBase + IO::kDataSize; }

bool RdElem(E& e, uint64_t va, int w, uint32_t& v) {
    v = 0;
    return e.ReadMem(va, &v, w); // little endian: the low w bytes
}
bool WrElem(E& e, uint64_t va, int w, uint32_t v) { return e.WriteMem(va, &v, w); }

uint32_t EofVal(int w) { return w == 1 ? 0xFFFFFFFFu : 0xFFFFu; }
uint32_t Norm(int w, uint64_t v) { return w == 1 ? static_cast<uint32_t>(v) : static_cast<uint32_t>(v & 0xFFFF); }
bool IsEof(int w, uint64_t v) { return Norm(w, v) == EofVal(w); }
uint32_t ToInt(int w, uint32_t el) { return w == 1 ? (el & 0xFF) : (el & 0xFFFF); }

// Virtual call on a guest object: vtable slot -> CallGuest. False when the callee stopped or the slot is empty.
bool CallVirt(E& e, uint64_t obj, unsigned slot, std::initializer_list<uint64_t> args, uint64_t* out = nullptr) {
    uint64_t vp = 0, fn = 0;
    if (!e.ReadU64(obj, vp) || !e.ReadU64(vp + 8ull * slot, fn) || fn == 0) return false;
    const uint64_t r = e.CallGuest(fn, args);
    if (e.GuestCallFailed()) return false;
    if (out) *out = r;
    return true;
}

uint64_t Tramp(E& e, const char* n) { return e.AddImportTrampoline("msvcp140.dll", n); }
bool CallImport(E& e, const char* n, std::initializer_list<uint64_t> args, uint64_t* out = nullptr) {
    const uint64_t r = e.CallGuest(Tramp(e, n), args);
    if (e.GuestCallFailed()) return false;
    if (out) *out = r;
    return true;
}

// ---- locale objects (a locale is one _Locimp*; the lifecycle goes through the locale shims) ----
constexpr const char* kLocCtor = "??0locale@std@@QEAA@XZ";
constexpr const char* kLocCopy = "??0locale@std@@QEAA@AEBV01@@Z";
constexpr const char* kLocDtor = "??1locale@std@@QEAA@XZ";

// The locale cell a `slot` (an _Ploc / _Plocale field) points to; created (and default-constructed = the global locale) on
// demand. The std streams start with a static cell holding 0, so they need no guest call while they are built.
bool LocEnsure(E& e, uint64_t slot, uint64_t& cell) {
    cell = U64(e, slot);
    if (!cell) {
        cell = e.HeapAlloc(L::kLocaleSize, true);
        if (!cell || !e.WriteU64(slot, cell)) return false;
    }
    if (U64(e, cell + L::kLocalePtrOff) == 0) return CallImport(e, kLocCtor, {cell});
    return true;
}
bool LocFree(E& e, uint64_t slot) {
    const uint64_t cell = U64(e, slot);
    if (!cell) return true;
    if (U64(e, cell + L::kLocalePtrOff) != 0 && !CallImport(e, kLocDtor, {cell})) return false;
    if (!InRegion(cell)) e.HeapFree(cell);
    return e.WriteU64(slot, 0);
}
// dst_cell = copy of the locale at src_cell (dst_cell holds a live locale).
bool LocAssign(E& e, uint64_t dst_cell, uint64_t src_cell) {
    // A locale's value is its _Locimp pointer at +0x08. Equal values are already
    // assigned; teardown first is unsafe when source and destination alias.
    if (U64(e, dst_cell + L::kLocalePtrOff) == U64(e, src_cell + L::kLocalePtrOff)) return true;
    if (U64(e, dst_cell + L::kLocalePtrOff) != 0 && !CallImport(e, kLocDtor, {dst_cell})) return false;
    return CallImport(e, kLocCopy, {dst_cell, src_cell});
}

// ---- mangled names ----
struct Wd {
    int w;
    const char* t; // element type code: "D" or "_W"
    std::string ct() const { return std::string(t) + "U?$char_traits@" + t + "@std@@"; }
    std::string In() const { return w == 1 ? "H" : "G"; } // int_type / wint_t
    std::string P(const char* cls, const std::string& name, const std::string& rest) const {
        return "?" + name + "@?$" + cls + "@" + ct() + "@std@@" + rest;
    }
    std::string Sb(const std::string& n, const std::string& rest) const { return P("basic_streambuf", n, rest); }
    std::string Os(const std::string& n, const std::string& rest) const { return P("basic_ostream", n, rest); }
    std::string Is(const std::string& n, const std::string& rest) const { return P("basic_istream", n, rest); }
    std::string Ios(const std::string& n, const std::string& rest) const { return P("basic_ios", n, rest); }
    std::string SbRef() const { return "PEAV?$basic_streambuf@" + ct() + "@1@"; }
    // Operators and constructors: "??<code>?$class@<traits>@std@@<rest>" (no '@' after the code).
    std::string Op(const char* cls, const std::string& code, const std::string& rest) const {
        return "??" + code + "?$" + cls + "@" + ct() + "@std@@" + rest;
    }
};
const Wd kWd[3] = {{0, ""}, {1, "D"}, {2, "_W"}};

struct SbNames {
    std::string lock, unlock, overflow, showmanyc, uflow, xsgetn, xsputn, seekpos, setbuf, sync, imbue, getloc;
};
SbNames MakeSbNames(const Wd& d) {
    const std::string t = d.t, in = d.In();
    return {d.Sb("_Lock", "UEAAXXZ"), d.Sb("_Unlock", "UEAAXXZ"), d.Sb("overflow", "MEAA" + in + in + "@Z"),
            d.Sb("showmanyc", "MEAA_JXZ"), d.Sb("uflow", "MEAA" + in + "XZ"), d.Sb("xsgetn", "MEAA_JPEA" + t + "_J@Z"),
            d.Sb("xsputn", "MEAA_JPEB" + t + "_J@Z"), d.Sb("seekpos", "MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z"),
            d.Sb("setbuf", "MEAAPEAV12@PEA" + t + "_J@Z"), d.Sb("sync", "MEAAHXZ"), d.Sb("imbue", "MEAAXAEBVlocale@2@@Z"),
            d.Sb("getloc", "QEBA?AVlocale@2@XZ")};
}

// ---- number formatting (classic locale) ----
std::string Digits(uint64_t v, unsigned base, bool upper) {
    if (v == 0) return "0";
    std::string s;
    const char* set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    while (v) { s.push_back(set[v % base]); v /= base; }
    std::reverse(s.begin(), s.end());
    return s;
}

// `bits` holds the value's low `width_bits` bits; signed values print as negative numbers only in decimal (hex / octal show
// the unsigned bit pattern of the type, as num_put does). `prefix` = sign + base prefix length (for internal padding).
std::string FmtInt(uint64_t bits, bool is_signed, int width_bits, uint32_t fl, size_t& prefix) {
    const uint32_t base_fl = fl & (IO::kOct | IO::kHex);
    uint64_t mag = width_bits == 64 ? bits : (bits & ((1ull << width_bits) - 1));
    bool neg = false;
    if (is_signed && base_fl == 0) {
        int64_t v = static_cast<int64_t>(bits);
        if (width_bits < 64) { const uint64_t m = 1ull << (width_bits - 1); v = static_cast<int64_t>((mag ^ m)) - static_cast<int64_t>(m); }
        neg = v < 0;
        mag = neg ? 0 - static_cast<uint64_t>(v) : static_cast<uint64_t>(v);
    }
    const unsigned base = base_fl == IO::kHex ? 16 : base_fl == IO::kOct ? 8 : 10;
    const bool upper = (fl & IO::kUppercase) != 0;
    std::string head;
    if (neg) head = "-";
    else if (base == 10 && (fl & IO::kShowpos)) head = "+";
    if ((fl & IO::kShowbase) && mag != 0) {
        if (base == 16) head += upper ? "0X" : "0x";
        else if (base == 8) head += "0";
    }
    prefix = head.size();
    return head + Digits(mag, base, upper);
}

std::string VFormat(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::string out;
    if (n < 0) out.clear();
    else if (static_cast<size_t>(n) < sizeof(buf)) out.assign(buf, static_cast<size_t>(n));
    else { out.resize(static_cast<size_t>(n) + 1); std::vsnprintf(&out[0], out.size(), fmt, ap2); out.resize(static_cast<size_t>(n)); }
    va_end(ap2);
    return out;
}

std::string FmtFloat(double v, uint32_t fl, int64_t prec, size_t& prefix) {
    const bool upper = (fl & IO::kUppercase) != 0;
    const uint32_t ff = fl & (IO::kFixed | IO::kScientific);
    char fmt[16];
    char* p = fmt;
    *p++ = '%';
    if (fl & IO::kShowpos) *p++ = '+';
    if (fl & IO::kShowpoint) *p++ = '#';
    const bool hexfloat = ff == (IO::kFixed | IO::kScientific);
    if (!hexfloat) { *p++ = '.'; *p++ = '*'; }
    *p++ = hexfloat ? (upper ? 'A' : 'a') : ff == IO::kFixed ? (upper ? 'F' : 'f') : ff == IO::kScientific ? (upper ? 'E' : 'e') : (upper ? 'G' : 'g');
    *p = 0;
    if (prec < 0) prec = 6;
    if (prec > 1000) prec = 1000;
    const std::string s = hexfloat ? VFormat(fmt, v) : VFormat(fmt, static_cast<int>(prec), v);
    prefix = (!s.empty() && (s[0] == '+' || s[0] == '-')) ? 1 : 0;
    return s;
}

void AppendUtf8(std::string& out, uint32_t c) {
    if (c < 0x80) out.push_back(static_cast<char>(c));
    else if (c < 0x800) { out.push_back(static_cast<char>(0xC0 | (c >> 6))); out.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
    else { out.push_back(static_cast<char>(0xE0 | (c >> 12))); out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
}

bool IsSpace(uint32_t c) { return c == ' ' || (c >= 9 && c <= 13); }

// ---------------------------------------------------------------------------------------------------------------------------
struct Impl {
    uint64_t vt_next = IO::kVtArea;
    bool built = false;
    uint64_t vt_ios = 0, vt_sb[3] = {}, vt_std[3] = {};

    // ---- region & static objects ----
    bool Ensure(E& e) {
        uint32_t probe = 0;
        if (!e.ReadU32(IO::kDataBase, probe)) {
            if (!e.MapRegion(IO::kDataBase, IO::kDataSize, "msvcp140_iostream")) return false;
            built = false;
        }
        if (!built) Build(e);
        return true;
    }

    uint64_t MakeVtable(E& e, const std::vector<std::string>& names) {
        const uint64_t at = Cell(vt_next);
        uint64_t off = 0;
        for (const std::string& n : names) { e.WriteU64(at + off, Tramp(e, n.c_str())); off += 8; }
        vt_next += off;
        return at;
    }

    std::vector<std::string> SbSlots(int w, bool stdbuf) const {
        const Wd& d = kWd[w];
        const SbNames n = MakeSbNames(d);
        const std::string ws = std::to_string(w);
        return {"__macky_sb_vdtor", n.lock, n.unlock, stdbuf ? "__macky_stdbuf_overflow_" + ws : n.overflow,
                "__macky_sb_pbackfail_" + ws, n.showmanyc, "__macky_sb_underflow_" + ws, n.uflow, n.xsgetn,
                stdbuf ? "__macky_stdbuf_xsputn_" + ws : n.xsputn, "__macky_sb_seekoff_" + ws, n.seekpos, n.setbuf,
                stdbuf ? "__macky_stdbuf_sync" : n.sync, n.imbue};
    }

    // A streambuf object with every pointer null and a lazily created locale (no guest call).
    void SbRaw(E& e, uint64_t sb, uint64_t vtable) {
        uint8_t zero[IO::kSbSize] = {};
        e.WriteMem(sb, zero, sizeof(zero));
        e.WriteU64(sb + IO::kSbVptr, vtable);
        SbInitPtrs(e, sb);
    }
    void SbInitPtrs(E& e, uint64_t sb) {
        e.WriteU64(sb + IO::kSbIGfirst, sb + IO::kSbGfirst);
        e.WriteU64(sb + IO::kSbIPfirst, sb + IO::kSbPfirst);
        e.WriteU64(sb + IO::kSbIGnext, sb + IO::kSbGnext);
        e.WriteU64(sb + IO::kSbIPnext, sb + IO::kSbPnext);
        e.WriteU64(sb + IO::kSbIGcount, sb + IO::kSbGcount);
        e.WriteU64(sb + IO::kSbIPcount, sb + IO::kSbPcount);
        e.WriteU64(sb + IO::kSbGfirst, 0);
        e.WriteU64(sb + IO::kSbPfirst, 0);
        e.WriteU64(sb + IO::kSbGnext, 0);
        e.WriteU64(sb + IO::kSbPnext, 0);
        e.WriteU32(sb + IO::kSbGcount, 0);
        e.WriteU32(sb + IO::kSbPcount, 0);
    }

    // basic_ios fields without guest calls (_Ploc points at a static cell holding 0 until first used).
    void IosRaw(E& e, uint64_t ios, uint64_t sb, int w, uint32_t fmtfl, uint64_t ploc_cell, uint64_t tie) {
        uint8_t zero[IO::kIosSize] = {};
        e.WriteMem(ios, zero, sizeof(zero));
        e.WriteU64(ios + IO::kIosVptr, vt_ios);
        e.WriteU32(ios + IO::kIosFmtfl, fmtfl);
        e.WriteU64(ios + IO::kIosPrec, 6);
        e.WriteU64(ios + IO::kIosPloc, ploc_cell);
        e.WriteU64(ios + IO::kIosStrbuf, sb);
        e.WriteU64(ios + IO::kIosTie, tie);
        WrElem(e, ios + IO::kIosFill, w, ' ');
        e.WriteU32(ios + IO::kIosStdstr, 1);
    }

    void Build(E& e) {
        built = true;
        vt_next = IO::kVtArea;
        e.WriteU64(Cell(IO::kVbtOstream), 0x0000000800000000ull);
        e.WriteU64(Cell(IO::kVbtIstream), 0x0000001000000000ull);
        e.WriteU64(Cell(IO::kVbtIostreamIstream), 0x0000001800000000ull);
        e.WriteU64(Cell(IO::kVbtIostreamOstream), 0x0000000800000000ull);
        vt_ios = MakeVtable(e, {"__macky_ios_vdtor"});
        for (int w = 1; w <= 2; ++w) {
            vt_sb[w] = MakeVtable(e, SbSlots(w, false));
            vt_std[w] = MakeVtable(e, SbSlots(w, true));
        }
        // The std streams. Locale cells sit at +0x60 of each stream object's spare tail (objects are 0x80 apart).
        struct S { uint64_t obj, sb; int w; bool in; uint32_t fl; uint64_t tie; };
        const uint64_t cout_ = Cell(IO::kCout), wcout_ = Cell(IO::kWcout);
        const S streams[] = {
            {Cell(IO::kCout), Cell(IO::kStdbufOut), 1, false, 0x201, 0},
            {Cell(IO::kCerr), Cell(IO::kStdbufErr), 1, false, 0x201 | IO::kUnitbuf, cout_ + IO::kOstreamIosOff},
            {Cell(IO::kClog), Cell(IO::kStdbufErr), 1, false, 0x201, cout_ + IO::kOstreamIosOff},
            {Cell(IO::kCin), Cell(IO::kStdbufIn), 1, true, 0x201, cout_},
            {Cell(IO::kWcout), Cell(IO::kWStdbufOut), 2, false, 0x201, 0},
            {Cell(IO::kWcerr), Cell(IO::kWStdbufErr), 2, false, 0x201 | IO::kUnitbuf, wcout_},
            {Cell(IO::kWclog), Cell(IO::kWStdbufErr), 2, false, 0x201, wcout_},
            {Cell(IO::kWcin), Cell(IO::kWStdbufIn), 2, true, 0x201, wcout_}};
        for (const S& s : streams) {
            SbRaw(e, s.sb, vt_std[s.w]);
            const uint64_t ploc_cell = s.obj + 0x70; // a 16-byte locale cell inside the 0x80 slot (0 = global, created on use)
            e.WriteU64(ploc_cell, 0);
            e.WriteU64(ploc_cell + L::kLocalePtrOff, 0);
            if (s.in) {
                e.WriteU64(s.obj, Cell(IO::kVbtIstream));
                e.WriteU64(s.obj + IO::kIstreamChcount, 0);
                IosRaw(e, s.obj + IO::kIstreamIosOff, s.sb, s.w, s.fl, ploc_cell, 0);
            } else {
                e.WriteU64(s.obj, Cell(IO::kVbtOstream));
                IosRaw(e, s.obj + IO::kOstreamIosOff, s.sb, s.w, s.fl, ploc_cell, s.tie);
            }
        }
        // cerr / clog tie: the _Tiestr is the cout object (the ostream part, whose address is the object's).
        e.WriteU64(Cell(IO::kCerr) + IO::kOstreamIosOff + IO::kIosTie, Cell(IO::kCout));
        e.WriteU64(Cell(IO::kClog) + IO::kOstreamIosOff + IO::kIosTie, 0);
        e.WriteU64(Cell(IO::kWcerr) + IO::kOstreamIosOff + IO::kIosTie, Cell(IO::kWcout));
        e.WriteU64(Cell(IO::kWclog) + IO::kOstreamIosOff + IO::kIosTie, 0);
        e.WriteU64(Cell(IO::kCin) + IO::kIstreamIosOff + IO::kIosTie, Cell(IO::kCout));
        e.WriteU64(Cell(IO::kWcin) + IO::kIstreamIosOff + IO::kIosTie, Cell(IO::kWcout));
    }

    // ---- ios_base / basic_ios ----
    // The basic_ios inside a stream object: vbptr -> vbtable[1].
    static bool IosOf(E& e, uint64_t obj, uint64_t& ios) {
        uint64_t vb = 0;
        if (!obj || !e.ReadU64(obj, vb) || !vb) return false;
        uint32_t off = 0;
        if (!e.ReadU32(vb + 4, off)) return false;
        ios = obj + static_cast<int64_t>(static_cast<int32_t>(off));
        return true;
    }
    uint32_t State(E& e, uint64_t ios) { return U32(e, ios + IO::kIosState); }

    // basic_ios::clear(state): false when the new state hits an armed exception mask (not modelled).
    bool Clear(E& e, uint64_t ios, uint32_t state) {
        const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
        const uint32_t s = (sb ? state : (state | IO::kBadbit)) & IO::kStatmask;
        e.WriteU32(ios + IO::kIosState, s);
        return (s & U32(e, ios + IO::kIosExcept)) == 0;
    }
    bool SetState(E& e, uint64_t ios, uint32_t bits) { return Clear(e, ios, State(e, ios) | bits); }

    // basic_ios::init (what the stream constructors run).
    bool IosInit(E& e, uint64_t ios, uint64_t sb, bool isstd, int w) {
        uint64_t cell = 0;
        if (!LocEnsure(e, ios + IO::kIosPloc, cell)) return false;
        e.WriteU32(ios + IO::kIosExcept, 0);
        e.WriteU32(ios + IO::kIosFmtfl, IO::kSkipws | IO::kDec);
        e.WriteU64(ios + IO::kIosPrec, 6);
        e.WriteU64(ios + IO::kIosWide, 0);
        e.WriteU64(ios + IO::kIosArr, 0);
        e.WriteU64(ios + IO::kIosCalls, 0);
        e.WriteU32(ios + IO::kIosStdstr, isstd ? 1 : 0);
        e.WriteU64(ios + IO::kIosStrbuf, sb);
        e.WriteU64(ios + IO::kIosTie, 0);
        WrElem(e, ios + IO::kIosFill, w, ' ');
        e.WriteU32(ios + IO::kIosState, 0);
        return Clear(e, ios, 0);
    }
    // basic_ios() : raw object, vptr set, everything else zero (init() fills it later).
    void IosCtor(E& e, uint64_t ios) {
        uint8_t zero[IO::kIosSize] = {};
        e.WriteMem(ios, zero, sizeof(zero));
        e.WriteU64(ios + IO::kIosVptr, vt_ios);
    }

    // ---- streambuf primitives (virtual calls through the object's own vtable) ----
    bool Sgetc(E& e, uint64_t sb, int w, uint64_t& meta) {
        const uint64_t ign = U64(e, sb + IO::kSbIGnext), igc = U64(e, sb + IO::kSbIGcount);
        if (I32(e, igc) > 0) {
            uint32_t el = 0;
            RdElem(e, U64(e, ign), w, el);
            meta = ToInt(w, el);
            return true;
        }
        if (!CallVirt(e, sb, 6, {sb}, &meta)) return false;
        meta = Norm(w, meta);
        return true;
    }
    bool Sbumpc(E& e, uint64_t sb, int w, uint64_t& meta) {
        const uint64_t ign = U64(e, sb + IO::kSbIGnext), igc = U64(e, sb + IO::kSbIGcount);
        const int32_t n = I32(e, igc);
        if (n > 0) {
            const uint64_t p = U64(e, ign);
            uint32_t el = 0;
            RdElem(e, p, w, el);
            e.WriteU32(igc, static_cast<uint32_t>(n - 1));
            e.WriteU64(ign, p + w);
            meta = ToInt(w, el);
            return true;
        }
        if (!CallVirt(e, sb, 7, {sb}, &meta)) return false;
        meta = Norm(w, meta);
        return true;
    }
    bool Sputc(E& e, uint64_t sb, int w, uint32_t ch, uint64_t& meta) {
        const uint64_t ipn = U64(e, sb + IO::kSbIPnext), ipc = U64(e, sb + IO::kSbIPcount);
        const int32_t n = I32(e, ipc);
        if (n > 0) {
            const uint64_t p = U64(e, ipn);
            WrElem(e, p, w, ch);
            e.WriteU32(ipc, static_cast<uint32_t>(n - 1));
            e.WriteU64(ipn, p + w);
            meta = ToInt(w, ch);
            return true;
        }
        if (!CallVirt(e, sb, 3, {sb, ToInt(w, ch)}, &meta)) return false;
        meta = Norm(w, meta);
        return true;
    }
    bool Sputn(E& e, uint64_t sb, uint64_t src, int64_t n, int64_t& done) {
        uint64_t r = 0;
        if (!CallVirt(e, sb, 9, {sb, src, static_cast<uint64_t>(n)}, &r)) return false;
        done = static_cast<int64_t>(r);
        return true;
    }
    bool Sgetn(E& e, uint64_t sb, uint64_t dst, int64_t n, int64_t& done) {
        uint64_t r = 0;
        if (!CallVirt(e, sb, 8, {sb, dst, static_cast<uint64_t>(n)}, &r)) return false;
        done = static_cast<int64_t>(r);
        return true;
    }
    bool Sync(E& e, uint64_t sb, int32_t& r) {
        uint64_t v = 0;
        if (!CallVirt(e, sb, 13, {sb}, &v)) return false;
        r = static_cast<int32_t>(v);
        return true;
    }

    // ---- ostream sentry / suffix ----
    // good() and tie() -> flush; ok = good().
    bool SentryEnter(E& e, uint64_t ios, int w, bool& ok) {
        if (State(e, ios) == 0) {
            const uint64_t tie = U64(e, ios + IO::kIosTie);
            if (tie && !FlushOstream(e, tie, w)) return false;
        }
        ok = State(e, ios) == 0;
        return true;
    }
    // _Osfx: unitbuf -> pubsync.
    bool Osfx(E& e, uint64_t ios) {
        const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
        if (State(e, ios) == 0 && (U32(e, ios + IO::kIosFmtfl) & IO::kUnitbuf) && sb) {
            int32_t r = 0;
            if (!Sync(e, sb, r)) return false;
            if (r == -1 && !SetState(e, ios, IO::kBadbit)) return false;
        }
        return true;
    }
    bool FlushOstream(E& e, uint64_t os, int) {
        uint64_t ios = 0;
        if (!IosOf(e, os, ios)) return false;
        const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
        if (sb && !(State(e, ios) & (IO::kFailbit | IO::kBadbit))) {
            int32_t r = 0;
            if (!Sync(e, sb, r)) return false;
            if (r == -1 && !SetState(e, ios, IO::kBadbit)) return false;
        }
        return true;
    }

    // Writes `text` (host chars, widened) padded to the stream width; resets the width. `prefix` = sign/base length.
    bool PadWrite(E& e, uint64_t ios, int w, const std::string& text, size_t prefix, uint32_t& state_bits) {
        const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
        const uint32_t fl = U64(e, ios + IO::kIosFmtfl) & 0xFFFFFFFFu;
        const int64_t width = static_cast<int64_t>(U64(e, ios + IO::kIosWide));
        uint32_t fill = 0;
        RdElem(e, ios + IO::kIosFill, w, fill);
        const size_t len = text.size();
        const size_t pad = width > static_cast<int64_t>(len) ? static_cast<size_t>(width) - len : 0;
        std::string out;
        const uint32_t adj = fl & (IO::kLeft | IO::kRight | IO::kInternal);
        std::vector<uint32_t> el;
        el.reserve(len + pad);
        auto addtext = [&](size_t from, size_t to) { for (size_t i = from; i < to; ++i) el.push_back(static_cast<unsigned char>(text[i])); };
        auto addpad = [&] { for (size_t i = 0; i < pad; ++i) el.push_back(fill); };
        if (adj == IO::kLeft) { addtext(0, len); addpad(); }
        else if (adj == IO::kInternal) { addtext(0, std::min(prefix, len)); addpad(); addtext(std::min(prefix, len), len); }
        else { addpad(); addtext(0, len); }
        std::vector<uint8_t> bytes(el.size() * static_cast<size_t>(w));
        for (size_t i = 0; i < el.size(); ++i) std::memcpy(&bytes[i * w], &el[i], static_cast<size_t>(w));
        e.WriteU64(ios + IO::kIosWide, 0);
        if (bytes.empty()) return true;
        // Stage the bytes in a scratch heap block: the guest's xsputn reads them from guest memory.
        const uint64_t tmp = e.HeapAlloc(bytes.size(), false);
        if (!tmp) return false;
        e.WriteMem(tmp, bytes.data(), bytes.size());
        int64_t done = 0;
        const bool ok = Sputn(e, sb, tmp, static_cast<int64_t>(el.size()), done);
        e.HeapFree(tmp);
        if (!ok) return false;
        if (done != static_cast<int64_t>(el.size())) state_bits |= IO::kBadbit;
        return true;
    }

    // A formatted insertion: sentry, write, ~sentry. Returns false when a guest call stopped.
    bool Insert(E& e, uint64_t os, int w, const std::string& text, size_t prefix) {
        uint64_t ios = 0;
        if (!IosOf(e, os, ios)) return false;
        bool ok = false;
        if (!SentryEnter(e, ios, w, ok)) return false;
        uint32_t bits = 0;
        if (ok) {
            if (!U64(e, ios + IO::kIosStrbuf)) bits |= IO::kBadbit;
            else if (!PadWrite(e, ios, w, text, prefix, bits)) return false;
        } else {
            e.WriteU64(ios + IO::kIosWide, 0);
        }
        if (bits && !SetState(e, ios, bits)) return false;
        return Osfx(e, ios);
    }

    // ---- input ----
    // _Ipfx(noskip): flush the tie, skip whitespace; false (and failbit) when the stream is not good.
    bool Ipfx(E& e, uint64_t ios, int w, bool noskip, bool& ok) {
        if (State(e, ios) == 0) {
            const uint64_t tie = U64(e, ios + IO::kIosTie);
            if (tie && !FlushOstream(e, tie, w)) return false;
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            if (!noskip && (U32(e, ios + IO::kIosFmtfl) & IO::kSkipws) && sb) {
                for (;;) {
                    uint64_t m = 0;
                    if (!Sgetc(e, sb, w, m)) return false;
                    if (IsEof(w, m)) { if (!SetState(e, ios, IO::kFailbit | IO::kEofbit)) return false; break; }
                    if (!IsSpace(static_cast<uint32_t>(m))) break;
                    if (!Sbumpc(e, sb, w, m)) return false;
                }
            }
        }
        if (State(e, ios) != 0) {
            if (!SetState(e, ios, IO::kFailbit)) return false;
            ok = false;
            return true;
        }
        ok = true;
        return true;
    }

    // Collects the characters of a number (after the sentry) and parses them. Result in `out`.
    struct Parsed { bool ok = false; bool eof = false; bool overflow = false; bool is_neg = false; uint64_t mag = 0; double dv = 0; };
    bool ScanInt(E& e, uint64_t sb, uint32_t fl, Parsed& r) {
        auto peek = [&](uint32_t& c, bool& at_eof) {
            uint64_t m = 0;
            if (!Sgetc(e, sb, 1, m)) return false;
            at_eof = IsEof(1, m);
            c = static_cast<uint32_t>(m);
            return true;
        };
        auto take = [&] { uint64_t m = 0; return Sbumpc(e, sb, 1, m); };
        std::string tok;
        uint32_t c = 0;
        bool eof = false;
        if (!peek(c, eof)) return false;
        bool neg = false;
        if (!eof && (c == '+' || c == '-')) { neg = c == '-'; if (!take() || !peek(c, eof)) return false; }
        unsigned base = (fl & IO::kHex) ? 16 : (fl & IO::kOct) ? 8 : (fl & IO::kDec) ? 10 : 0;
        bool digit_seen = false;
        if (!eof && c == '0' && (base == 0 || base == 16 || base == 8 || base == 10)) {
            // a leading zero is a digit; with base 0 or 16 it may start a 0x prefix
            if (!take() || !peek(c, eof)) return false;
            digit_seen = true;
            if (!eof && (c == 'x' || c == 'X') && (base == 0 || base == 16)) {
                if (!take() || !peek(c, eof)) return false;
                base = 16;
                digit_seen = false;
            } else if (base == 0) {
                base = 8;
            }
        }
        if (base == 0) base = 10;
        for (;;) {
            if (eof) break;
            unsigned d = 99;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            if (d >= base) break;
            tok.push_back(static_cast<char>(c));
            digit_seen = true;
            if (!take() || !peek(c, eof)) return false;
        }
        r.eof = eof;
        r.is_neg = neg;
        r.ok = digit_seen;
        if (digit_seen) {
            errno = 0;
            r.mag = tok.empty() ? 0 : std::strtoull(tok.c_str(), nullptr, static_cast<int>(base));
            r.overflow = errno == ERANGE;
        }
        return true;
    }
    bool ScanFloat(E& e, uint64_t sb, Parsed& r) {
        std::string tok;
        bool eof = false, digits = false, dot = false, expo = false;
        uint32_t c = 0;
        auto peek = [&] { uint64_t m = 0; if (!Sgetc(e, sb, 1, m)) return false; eof = IsEof(1, m); c = static_cast<uint32_t>(m); return true; };
        auto take = [&] { uint64_t m = 0; return Sbumpc(e, sb, 1, m); };
        if (!peek()) return false;
        if (!eof && (c == '+' || c == '-')) { tok.push_back(static_cast<char>(c)); if (!take() || !peek()) return false; }
        for (;;) {
            if (eof) break;
            if (c >= '0' && c <= '9') digits = true;
            else if (c == '.' && !dot && !expo) dot = true;
            else if ((c == 'e' || c == 'E') && digits && !expo) { expo = true; tok.push_back(static_cast<char>(c)); if (!take() || !peek()) return false; if (!eof && (c == '+' || c == '-')) { tok.push_back(static_cast<char>(c)); if (!take() || !peek()) return false; } continue; }
            else break;
            tok.push_back(static_cast<char>(c));
            if (!take() || !peek()) return false;
        }
        r.eof = eof;
        r.ok = digits;
        if (digits) {
            errno = 0;
            r.dv = std::strtod(tok.c_str(), nullptr);
            r.overflow = errno == ERANGE && std::isinf(r.dv);
        }
        return true;
    }

    // ---- stdio streambuf for the std streams ----
    static bool IsErrBuf(uint64_t sb) { return sb == Cell(IO::kStdbufErr) || sb == Cell(IO::kWStdbufErr); }
    static void HostWrite(uint64_t sb, const std::string& s) {
        FILE* f = IsErrBuf(sb) ? stderr : stdout;
        std::fwrite(s.data(), 1, s.size(), f);
        if (f == stderr) std::fflush(f);
    }
};

} // namespace

void RegisterX64Msvcp140IostreamShims(X64HybridExecutor& ex) {
    auto im = std::make_shared<Impl>();
    auto reg = [&ex](const std::string& name, std::function<bool(R&, E&)> fn) { ex.RegisterImport(name, std::move(fn)); };
    im->Ensure(ex);
    struct Data { const char* name; uint64_t off; };
    const Data data[] = {
        {"?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", IO::kCout},
        {"?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", IO::kCerr},
        {"?clog@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", IO::kClog},
        {"?cin@std@@3V?$basic_istream@DU?$char_traits@D@std@@@1@A", IO::kCin},
        {"?wcout@std@@3V?$basic_ostream@_WU?$char_traits@_W@std@@@1@A", IO::kWcout},
        {"?wcerr@std@@3V?$basic_ostream@_WU?$char_traits@_W@std@@@1@A", IO::kWcerr},
        {"?wclog@std@@3V?$basic_ostream@_WU?$char_traits@_W@std@@@1@A", IO::kWclog},
        {"?wcin@std@@3V?$basic_istream@_WU?$char_traits@_W@std@@@1@A", IO::kWcin}};
    for (const Data& d : data) ex.PatchImportSlots(d.name, Cell(d.off));

    // A handler that first makes sure the region is built (a Reset drops it).
    auto regp = [&](const std::string& name, std::function<bool(R&, E&, Impl&)> fn) {
        reg(name, [im, fn = std::move(fn)](R& cpu, E& e) { return im->Ensure(e) && fn(cpu, e, *im); });
    };

    // ---- ios_base: state accessors (rcx = the ios_base, i.e. the basic_ios) ----
    regp("?good@ios_base@std@@QEBA_NXZ", [](R& cpu, E& e, Impl& m) { Ret(cpu, m.State(e, e.Arg(0)) == 0); return true; });
    regp("?fail@ios_base@std@@QEBA_NXZ", [](R& cpu, E& e, Impl& m) { Ret(cpu, (m.State(e, e.Arg(0)) & (IO::kFailbit | IO::kBadbit)) != 0); return true; });
    regp("?eof@ios_base@std@@QEBA_NXZ", [](R& cpu, E& e, Impl& m) { Ret(cpu, (m.State(e, e.Arg(0)) & IO::kEofbit) != 0); return true; });
    regp("?bad@ios_base@std@@QEBA_NXZ", [](R& cpu, E& e, Impl& m) { Ret(cpu, (m.State(e, e.Arg(0)) & IO::kBadbit) != 0); return true; });
    regp("??7ios_base@std@@QEBA_NXZ", [](R& cpu, E& e, Impl& m) { Ret(cpu, (m.State(e, e.Arg(0)) & (IO::kFailbit | IO::kBadbit)) != 0); return true; });
    regp("??Bios_base@std@@QEBA_NXZ", [](R& cpu, E& e, Impl& m) { Ret(cpu, (m.State(e, e.Arg(0)) & (IO::kFailbit | IO::kBadbit)) == 0); return true; });
    regp("?exceptions@ios_base@std@@QEAAXH@Z", [](R&, E& e, Impl& m) {
        const uint64_t ios = e.Arg(0);
        e.WriteU32(ios + IO::kIosExcept, static_cast<uint32_t>(e.Arg(1)) & IO::kStatmask);
        return m.Clear(e, ios, m.State(e, ios)); // clear(rdstate()): would throw when the mask now matches
    });
    regp("?getloc@ios_base@std@@QEBA?AVlocale@2@XZ", [](R& cpu, E& e, Impl&) {
        const uint64_t ios = e.Arg(0), ret = e.Arg(1);
        uint64_t cell = 0;
        if (!LocEnsure(e, ios + IO::kIosPloc, cell)) return false;
        if (!CallImport(e, kLocCopy, {ret, cell})) return false;
        Ret(cpu, ret);
        return true;
    });
    regp("__macky_ios_vdtor", [](R& cpu, E& e, Impl&) {
        const uint64_t ios = e.Arg(0);
        if (!LocFree(e, ios + IO::kIosPloc)) return false;
        Ret(cpu, ios);
        return true; // the deleting form cannot know the most-derived block: it is leaked, never freed blindly
    });
    // setw(n) -> _Smanip<long long>{pfun, n}; pfun(ios_base&, long long) sets the width.
    reg("?setw@std@@YA?AU?$_Smanip@_J@1@_J@Z", [](R& cpu, E& e) {
        const uint64_t ret = e.Arg(0), n = e.Arg(1);
        Ret(cpu, ret);
        return e.WriteU64(ret, Tramp(e, "__macky_setw")) && e.WriteU64(ret + 8, n);
    });
    reg("__macky_setw", [](R& cpu, E& e) {
        Ret(cpu, e.Arg(0));
        return e.WriteU64(e.Arg(0) + IO::kIosWide, e.Arg(1));
    });
    // The stdio buffers' sync flushes the host stream behind them.
    reg("__macky_stdbuf_sync", [](R& cpu, E& e) {
        std::fflush(Impl::IsErrBuf(e.Arg(0)) ? stderr : stdout);
        Ret(cpu, 0);
        return true;
    });
    // std::uncaught_exception(): a shim never runs during unwinding, so there is none in flight.
    reg("?uncaught_exception@std@@YA_NXZ", [](R& cpu, E&) { Ret(cpu, 0); return true; });

    for (int w = 1; w <= 2; ++w) {
        const Wd& d = kWd[w];
        const std::string ws = std::to_string(w);
        const std::string T = d.t, IN = d.In();
        const SbNames sn = MakeSbNames(d);
        const uint32_t eof = EofVal(w);

        // ================= basic_ios<T> =================
        reg(d.Op("basic_ios", "0", "IEAA@XZ"), [im](R& cpu, E& e) {
            if (!im->Ensure(e)) return false;
            const uint64_t t = e.Arg(0);
            im->IosCtor(e, t);
            Ret(cpu, t);
            return true;
        });
        reg(d.Op("basic_ios", "1", "UEAA@XZ"), [im](R& cpu, E& e) {
            const uint64_t t = e.Arg(0);
            if (!LocFree(e, t + IO::kIosPloc)) return false;
            Ret(cpu, t);
            return true;
        });
        regp(d.Ios("clear", "QEAAXH_N@Z"), [](R&, E& e, Impl& m) { return m.Clear(e, e.Arg(0), static_cast<uint32_t>(e.Arg(1))); });
        regp(d.Ios("setstate", "QEAAXH_N@Z"), [](R&, E& e, Impl& m) {
            const uint64_t ios = e.Arg(0);
            return m.Clear(e, ios, m.State(e, ios) | static_cast<uint32_t>(e.Arg(1)));
        });
        regp(d.Ios("widen", "QEBA" + (w == 1 ? std::string("DD") : std::string("_WD")) + "@Z"), [](R& cpu, E& e, Impl&) {
            Ret(cpu, e.Arg(1) & 0xFF); // classic locale: identity on the char
            return true;
        });
        regp(d.Ios("narrow", "QEBAD" + T + "D@Z"), [](R& cpu, E& e, Impl&) {
            const uint64_t c = e.Arg(1) & (e.Arg(1) > 0xFF ? 0xFFFF : 0xFF);
            Ret(cpu, c <= 0xFF ? c : (e.Arg(2) & 0xFF)); // wide values that do not fit a char give the default
            return true;
        });
        regp(d.Ios("imbue", "QEAA?AVlocale@2@AEBV32@@Z"), [](R& cpu, E& e, Impl&) {
            const uint64_t ios = e.Arg(0), ret = e.Arg(1), loc = e.Arg(2);
            uint64_t cell = 0;
            if (!LocEnsure(e, ios + IO::kIosPloc, cell)) return false;
            if (!CallImport(e, kLocCopy, {ret, cell}) || !LocAssign(e, cell, loc)) return false; // old locale out, new one in
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            if (sb) {
                // pubimbue: imbue(loc), then _Plocale = loc
                if (!CallVirt(e, sb, 14, {sb, loc})) return false;
                uint64_t pc = 0;
                if (!LocEnsure(e, sb + IO::kSbPlocale, pc) || !LocAssign(e, pc, loc)) return false;
            }
            Ret(cpu, ret);
            return true;
        });

        // ================= basic_streambuf<T> =================
        reg(d.Op("basic_streambuf", "0", "IEAA@XZ"), [im, w](R& cpu, E& e) {
            if (!im->Ensure(e)) return false;
            const uint64_t t = e.Arg(0);
            im->SbRaw(e, t, im->vt_sb[w]);
            uint64_t cell = 0;
            if (!LocEnsure(e, t + IO::kSbPlocale, cell)) return false;
            Ret(cpu, t);
            return true;
        });
        reg(d.Op("basic_streambuf", "1", "UEAA@XZ"), [](R& cpu, E& e) {
            const uint64_t t = e.Arg(0);
            if (!LocFree(e, t + IO::kSbPlocale)) return false;
            Ret(cpu, t);
            return true;
        });
        reg("__macky_sb_vdtor", [](R& cpu, E& e) {
            const uint64_t t = e.Arg(0), flags = e.Arg(1);
            if (!LocFree(e, t + IO::kSbPlocale)) return false;
            if ((flags & 1) && !InRegion(t)) e.HeapFree(t);
            Ret(cpu, t);
            return true;
        });
        reg(d.Sb("_Init", "IEAAXXZ"), [im](R& cpu, E& e) {
            if (!im->Ensure(e)) return false;
            im->SbInitPtrs(e, e.Arg(0));
            Ret(cpu, e.Arg(0));
            return true;
        });
        reg(d.Sb("_Init", "IEAAXPEAPEA" + T + "0PEAH001@Z"), [](R&, E& e) {
            const uint64_t t = e.Arg(0);
            const uint64_t gf = e.Arg(1), gn = e.Arg(2), gc = e.Arg(3), pf = e.Arg(4), pn = e.Arg(5), pc = e.Arg(6);
            return e.WriteU64(t + IO::kSbIGfirst, gf) && e.WriteU64(t + IO::kSbIGnext, gn) && e.WriteU64(t + IO::kSbIGcount, gc) &&
                   e.WriteU64(t + IO::kSbIPfirst, pf) && e.WriteU64(t + IO::kSbIPnext, pn) && e.WriteU64(t + IO::kSbIPcount, pc);
        });
        // Protected inline helpers msvcp140 exports (a guest streambuf's overflow / underflow calls them). They work through the
        // indirect pointers: *_IGnext / *_IGcount (get area) and *_IPnext / *_IPcount (put area), counts in elements.
        {
            const std::string pt = "PEA" + T;
            auto ind = [](E& e, uint64_t sb, uint64_t off) { return U64(e, sb + off); };
            // _Gninc (post-increment), _Gnpreinc, _Gndec; _Pninc.
            auto step = [w, ind](uint64_t next_off, uint64_t count_off, int delta, bool pre) {
                return [=](R& cpu, E& e) {
                    const uint64_t sb = e.Arg(0), pn = ind(e, sb, next_off), pc = ind(e, sb, count_off);
                    const uint64_t p = U64(e, pn), np = p + static_cast<int64_t>(delta) * w;
                    e.WriteU32(pc, static_cast<uint32_t>(I32(e, pc) - delta));
                    e.WriteU64(pn, np);
                    Ret(cpu, pre ? np : p);
                    return true;
                };
            };
            reg(d.Sb("_Gninc", "IEAA" + pt + "XZ"), step(IO::kSbIGnext, IO::kSbIGcount, 1, false));
            reg(d.Sb("_Gnpreinc", "IEAA" + pt + "XZ"), step(IO::kSbIGnext, IO::kSbIGcount, 1, true));
            reg(d.Sb("_Gndec", "IEAA" + pt + "XZ"), step(IO::kSbIGnext, IO::kSbIGcount, -1, true));
            reg(d.Sb("_Pninc", "IEAA" + pt + "XZ"), step(IO::kSbIPnext, IO::kSbIPcount, 1, false));
            auto avail = [ind](uint64_t next_off, uint64_t count_off) {
                return [=](R& cpu, E& e) {
                    const uint64_t sb = e.Arg(0);
                    Ret(cpu, U64(e, ind(e, sb, next_off)) ? static_cast<uint64_t>(static_cast<int64_t>(I32(e, ind(e, sb, count_off)))) : 0);
                    return true;
                };
            };
            reg(d.Sb("_Gnavail", "IEBA_JXZ"), avail(IO::kSbIGnext, IO::kSbIGcount));
            reg(d.Sb("_Pnavail", "IEBA_JXZ"), avail(IO::kSbIPnext, IO::kSbIPcount));
            auto bump = [w, ind](uint64_t next_off, uint64_t count_off) {
                return [=](R&, E& e) {
                    const uint64_t sb = e.Arg(0), pn = ind(e, sb, next_off), pc = ind(e, sb, count_off);
                    const int32_t off = static_cast<int32_t>(e.Arg(1));
                    e.WriteU32(pc, static_cast<uint32_t>(I32(e, pc) - off));
                    e.WriteU64(pn, U64(e, pn) + static_cast<int64_t>(off) * w);
                    return true;
                };
            };
            reg(d.Sb("gbump", "IEAAXH@Z"), bump(IO::kSbIGnext, IO::kSbIGcount));
            reg(d.Sb("pbump", "IEAAXH@Z"), bump(IO::kSbIPnext, IO::kSbIPcount));
            // eback / gptr / egptr, pbase / pptr / epptr
            auto ptr = [w, ind](uint64_t base_off, uint64_t count_off) {
                return [=](R& cpu, E& e) {
                    const uint64_t sb = e.Arg(0);
                    uint64_t p = U64(e, ind(e, sb, base_off));
                    if (count_off) p += static_cast<int64_t>(I32(e, ind(e, sb, count_off))) * w;
                    Ret(cpu, p);
                    return true;
                };
            };
            reg(d.Sb("eback", "IEBA" + pt + "XZ"), ptr(IO::kSbIGfirst, 0));
            reg(d.Sb("gptr", "IEBA" + pt + "XZ"), ptr(IO::kSbIGnext, 0));
            reg(d.Sb("egptr", "IEBA" + pt + "XZ"), ptr(IO::kSbIGnext, IO::kSbIGcount));
            reg(d.Sb("pbase", "IEBA" + pt + "XZ"), ptr(IO::kSbIPfirst, 0));
            reg(d.Sb("pptr", "IEBA" + pt + "XZ"), ptr(IO::kSbIPnext, 0));
            reg(d.Sb("epptr", "IEBA" + pt + "XZ"), ptr(IO::kSbIPnext, IO::kSbIPcount));
            auto set3 = [w, ind](uint64_t first_off, uint64_t next_off, uint64_t count_off, bool two) {
                return [=](R&, E& e) {
                    const uint64_t sb = e.Arg(0), first = e.Arg(1), next = two ? e.Arg(1) : e.Arg(2), last = two ? e.Arg(2) : e.Arg(3);
                    e.WriteU64(ind(e, sb, first_off), first);
                    e.WriteU64(ind(e, sb, next_off), next);
                    e.WriteU32(ind(e, sb, count_off), static_cast<uint32_t>(static_cast<int64_t>(last - next) / w));
                    return true;
                };
            };
            reg(d.Sb("setg", "IEAAX" + pt + "00@Z"), set3(IO::kSbIGfirst, IO::kSbIGnext, IO::kSbIGcount, false));
            reg(d.Sb("setp", "IEAAX" + pt + "00@Z"), set3(IO::kSbIPfirst, IO::kSbIPnext, IO::kSbIPcount, false));
            reg(d.Sb("setp", "IEAAX" + pt + "0@Z"), set3(IO::kSbIPfirst, IO::kSbIPnext, IO::kSbIPcount, true));
        }
        reg(sn.getloc, [](R& cpu, E& e) {
            const uint64_t t = e.Arg(0), ret = e.Arg(1);
            uint64_t cell = 0;
            if (!LocEnsure(e, t + IO::kSbPlocale, cell) || !CallImport(e, kLocCopy, {ret, cell})) return false;
            Ret(cpu, ret);
            return true;
        });
        reg(sn.lock, [](R&, E&) { return true; });
        reg(sn.unlock, [](R&, E&) { return true; });
        // Base virtuals (also what a derived guest class inherits through the vtable thunks).
        reg(sn.overflow, [eof](R& cpu, E&) { Ret(cpu, eof); return true; });
        reg("__macky_sb_pbackfail_" + ws, [eof](R& cpu, E&) { Ret(cpu, eof); return true; });
        reg(sn.showmanyc, [](R& cpu, E&) { Ret(cpu, 0); return true; });
        reg("__macky_sb_underflow_" + ws, [eof](R& cpu, E&) { Ret(cpu, eof); return true; });
        regp(sn.uflow, [w, eof](R& cpu, E& e, Impl& m) {
            const uint64_t sb = e.Arg(0);
            uint64_t r = 0;
            if (!CallVirt(e, sb, 6, {sb}, &r)) return false;
            if (IsEof(w, r)) { Ret(cpu, eof); return true; }
            const uint64_t ign = U64(e, sb + IO::kSbIGnext), igc = U64(e, sb + IO::kSbIGcount);
            const uint64_t p = U64(e, ign);
            uint32_t el = 0;
            RdElem(e, p, w, el);
            e.WriteU32(igc, static_cast<uint32_t>(I32(e, igc) - 1));
            e.WriteU64(ign, p + w);
            (void)m;
            Ret(cpu, ToInt(w, el));
            return true;
        });
        regp(sn.xsgetn, [w](R& cpu, E& e, Impl& m) {
            const uint64_t sb = e.Arg(0);
            uint64_t dst = e.Arg(1);
            int64_t count = static_cast<int64_t>(e.Arg(2)), copied = 0;
            while (count > 0) {
                const uint64_t ign = U64(e, sb + IO::kSbIGnext), igc = U64(e, sb + IO::kSbIGcount);
                const int32_t avail = I32(e, igc);
                if (avail > 0) {
                    const int64_t n = std::min<int64_t>(avail, count); // counts are in elements, not bytes
                    std::vector<uint8_t> buf(static_cast<size_t>(n * w));
                    const uint64_t p = U64(e, ign);
                    e.ReadMem(p, buf.data(), buf.size());
                    e.WriteMem(dst, buf.data(), buf.size());
                    dst += buf.size();
                    copied += n;
                    count -= n;
                    e.WriteU64(ign, p + buf.size());
                    e.WriteU32(igc, static_cast<uint32_t>(avail - static_cast<int32_t>(n)));
                } else {
                    uint64_t meta = 0;
                    if (!CallVirt(e, sb, 7, {sb}, &meta)) return false;
                    if (IsEof(w, meta)) break;
                    WrElem(e, dst, w, static_cast<uint32_t>(meta));
                    dst += w;
                    ++copied;
                    --count;
                }
            }
            (void)m;
            Ret(cpu, static_cast<uint64_t>(copied));
            return true;
        });
        regp(sn.xsputn, [w](R& cpu, E& e, Impl&) {
            const uint64_t sb = e.Arg(0);
            uint64_t src = e.Arg(1);
            int64_t count = static_cast<int64_t>(e.Arg(2)), copied = 0;
            while (count > 0) {
                const uint64_t ipn = U64(e, sb + IO::kSbIPnext), ipc = U64(e, sb + IO::kSbIPcount);
                const int32_t room = I32(e, ipc);
                if (U64(e, ipn) && room > 0) {
                    const int64_t n = std::min<int64_t>(room, count);
                    std::vector<uint8_t> buf(static_cast<size_t>(n * w));
                    e.ReadMem(src, buf.data(), buf.size());
                    const uint64_t p = U64(e, ipn);
                    e.WriteMem(p, buf.data(), buf.size());
                    src += buf.size();
                    copied += n;
                    count -= n;
                    e.WriteU64(ipn, p + buf.size());
                    e.WriteU32(ipc, static_cast<uint32_t>(room - static_cast<int32_t>(n)));
                } else {
                    uint32_t el = 0;
                    RdElem(e, src, w, el);
                    uint64_t r = 0;
                    if (!CallVirt(e, sb, 3, {sb, ToInt(w, el)}, &r)) return false;
                    if (IsEof(w, r)) break;
                    src += w;
                    ++copied;
                    --count;
                }
            }
            Ret(cpu, static_cast<uint64_t>(copied));
            return true;
        });
        // seekoff / seekpos return pos_type(-1) (24 bytes through the hidden return pointer).
        auto write_bad_pos = [](E& e, uint64_t ret) {
            e.WriteU64(ret, static_cast<uint64_t>(kStreamoffNone));
            e.WriteU64(ret + 8, 0);
            e.WriteU64(ret + 16, 0);
        };
        reg("__macky_sb_seekoff_" + ws, [write_bad_pos](R& cpu, E& e) { write_bad_pos(e, e.Arg(1)); Ret(cpu, e.Arg(1)); return true; });
        reg(sn.seekpos, [write_bad_pos](R& cpu, E& e) { write_bad_pos(e, e.Arg(1)); Ret(cpu, e.Arg(1)); return true; });
        reg(sn.setbuf, [](R& cpu, E& e) { Ret(cpu, e.Arg(0)); return true; });
        reg(sn.sync, [](R& cpu, E&) { Ret(cpu, 0); return true; });
        reg(sn.imbue, [](R&, E&) { return true; });

        // Public wrappers.
        regp(d.Sb("sputc", "QEAA" + IN + T + "@Z"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t sb = e.Arg(0);
            const uint32_t ch = static_cast<uint32_t>(e.Arg(1));
            uint64_t r = 0;
            if (!m.Sputc(e, sb, w, ch, r)) return false;
            Ret(cpu, r);
            return true;
        });
        regp(d.Sb("sputn", "QEAA_JPEB" + T + "_J@Z"), [](R& cpu, E& e, Impl& m) {
            const uint64_t sb = e.Arg(0), s = e.Arg(1), n = e.Arg(2);
            int64_t done = 0;
            if (!m.Sputn(e, sb, s, static_cast<int64_t>(n), done)) return false;
            Ret(cpu, static_cast<uint64_t>(done));
            return true;
        });
        regp(d.Sb("sgetc", "QEAA" + IN + "XZ"), [w](R& cpu, E& e, Impl& m) {
            uint64_t r = 0;
            if (!m.Sgetc(e, e.Arg(0), w, r)) return false;
            Ret(cpu, r);
            return true;
        });
        regp(d.Sb("sbumpc", "QEAA" + IN + "XZ"), [w](R& cpu, E& e, Impl& m) {
            uint64_t r = 0;
            if (!m.Sbumpc(e, e.Arg(0), w, r)) return false;
            Ret(cpu, r);
            return true;
        });
        regp(d.Sb("snextc", "QEAA" + IN + "XZ"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t sb = e.Arg(0);
            uint64_t r = 0;
            if (!m.Sbumpc(e, sb, w, r)) return false;
            if (IsEof(w, r)) { Ret(cpu, r); return true; }
            if (!m.Sgetc(e, sb, w, r)) return false;
            Ret(cpu, r);
            return true;
        });
        regp(d.Sb("pubsetbuf", "QEAAPEAV12@PEA" + T + "_J@Z"), [](R& cpu, E& e, Impl&) {
            const uint64_t sb = e.Arg(0), s = e.Arg(1), n = e.Arg(2);
            uint64_t r = 0;
            if (!CallVirt(e, sb, 12, {sb, s, n}, &r)) return false;
            Ret(cpu, r);
            return true;
        });

        // The stdio buffers behind cout / cerr / clog.
        reg("__macky_stdbuf_overflow_" + ws, [eof, w](R& cpu, E& e) {
            const uint32_t c = ToInt(w, static_cast<uint32_t>(e.Arg(1)));
            if (c == eof) { Ret(cpu, 0); return true; }
            std::string s;
            AppendUtf8(s, c);
            Impl::HostWrite(e.Arg(0), s);
            Ret(cpu, c);
            return true;
        });
        reg("__macky_stdbuf_xsputn_" + ws, [w](R& cpu, E& e) {
            const uint64_t sb = e.Arg(0), src = e.Arg(1);
            const int64_t n = static_cast<int64_t>(e.Arg(2));
            std::string s;
            for (int64_t i = 0; i < n; ++i) {
                uint32_t el = 0;
                if (!RdElem(e, src + static_cast<uint64_t>(i) * w, w, el)) break;
                AppendUtf8(s, w == 1 ? (el & 0xFF) : el);
            }
            Impl::HostWrite(sb, s);
            Ret(cpu, static_cast<uint64_t>(n));
            return true;
        });

        // ================= basic_ostream<T> =================
        regp(d.Op("basic_ostream", "0", "QEAA@" + d.SbRef() + "_N@Z"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0), sb = e.Arg(1);
            const bool isstd = (e.Arg(2) & 0xFF) != 0;
            const bool most_derived = static_cast<uint32_t>(e.Arg(3)) != 0;
            if (most_derived) {
                e.WriteU64(t, Cell(IO::kVbtOstream));
                m.IosCtor(e, t + IO::kOstreamIosOff);
            }
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios) || !m.IosInit(e, ios, sb, isstd, w)) return false;
            Ret(cpu, t);
            return true;
        });
        reg(d.Op("basic_ostream", "1", "UEAA@XZ"), [](R& cpu, E& e) { Ret(cpu, e.Arg(0)); return true; });

        regp(d.Os("flush", "QEAAAEAV12@XZ"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0);
            if (!m.FlushOstream(e, t, w)) return false;
            Ret(cpu, t);
            return true;
        });
        regp(d.Os("_Osfx", "QEAAXXZ"), [](R&, E& e, Impl& m) {
            uint64_t ios = 0;
            return Impl::IosOf(e, e.Arg(0), ios) && m.Osfx(e, ios);
        });
        regp(d.Os("put", "QEAAAEAV12@" + T + "@Z"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0);
            const uint32_t ch = static_cast<uint32_t>(e.Arg(1));
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios)) return false;
            bool ok = false;
            if (!m.SentryEnter(e, ios, w, ok)) return false;
            uint32_t bits = 0;
            if (!ok) bits |= IO::kBadbit;
            else {
                uint64_t r = 0;
                if (!m.Sputc(e, U64(e, ios + IO::kIosStrbuf), w, ch, r)) return false;
                if (IsEof(w, r)) bits |= IO::kBadbit;
            }
            if (bits && !m.SetState(e, ios, bits)) return false;
            if (!m.Osfx(e, ios)) return false;
            Ret(cpu, t);
            return true;
        });
        regp(d.Os("write", "QEAAAEAV12@PEB" + T + "_J@Z"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0), s = e.Arg(1);
            const int64_t n = static_cast<int64_t>(e.Arg(2));
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios)) return false;
            bool ok = false;
            if (!m.SentryEnter(e, ios, w, ok)) return false;
            uint32_t bits = 0;
            if (!ok) bits |= IO::kBadbit;
            else {
                int64_t done = 0;
                if (!m.Sputn(e, U64(e, ios + IO::kIosStrbuf), s, n, done)) return false;
                if (done != n) bits |= IO::kBadbit;
            }
            if (bits && !m.SetState(e, ios, bits)) return false;
            if (!m.Osfx(e, ios)) return false;
            Ret(cpu, t);
            return true;
        });
        // tellp / seekp
        regp(d.Os("tellp", "QEAA?AV?$fpos@U_Mbstatet@@@2@XZ"), [](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0), ret = e.Arg(1);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios)) return false;
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            if (!(m.State(e, ios) & (IO::kFailbit | IO::kBadbit)) && sb) {
                if (!CallVirt(e, sb, 10, {sb, ret, 0, 1 /*cur*/, 2 /*out*/})) return false;
            } else {
                e.WriteU64(ret, static_cast<uint64_t>(kStreamoffNone));
                e.WriteU64(ret + 8, 0);
                e.WriteU64(ret + 16, 0);
            }
            Ret(cpu, ret);
            return true;
        });
        regp(d.Os("seekp", "QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z"), [](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0), pos = e.Arg(1);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios)) return false;
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            if (!(m.State(e, ios) & (IO::kFailbit | IO::kBadbit)) && sb) {
                const uint64_t res = e.HeapAlloc(32, true);
                if (!res) return false;
                const bool ok = CallVirt(e, sb, 11, {sb, res, pos, 2 /*out*/});
                const int64_t off = static_cast<int64_t>(U64(e, res)) + static_cast<int64_t>(U64(e, res + 8));
                e.HeapFree(res);
                if (!ok) return false;
                if (off == -1 && !m.SetState(e, ios, IO::kFailbit)) return false;
            }
            Ret(cpu, t);
            return true;
        });
        regp(d.Os("seekp", "QEAAAEAV12@_JH@Z"), [](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0), off = e.Arg(1), dir = e.Arg(2);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios)) return false;
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            if (!(m.State(e, ios) & (IO::kFailbit | IO::kBadbit)) && sb) {
                const uint64_t res = e.HeapAlloc(32, true);
                if (!res) return false;
                const bool ok = CallVirt(e, sb, 10, {sb, res, off, dir & 0xFFFFFFFF, 2 /*out*/});
                const int64_t pos = static_cast<int64_t>(U64(e, res)) + static_cast<int64_t>(U64(e, res + 8));
                e.HeapFree(res);
                if (!ok) return false;
                if (pos == -1 && !m.SetState(e, ios, IO::kFailbit)) return false;
            }
            Ret(cpu, t);
            return true;
        });

        // ---- operator<< (member overloads; the const char* / char / string forms are inline in the game) ----
        auto flags_of = [](E& e, uint64_t ios) { return U32(e, ios + IO::kIosFmtfl); };
        struct IntKind { const char* code; int bits; bool is_signed; };
        const IntKind ints[] = {{"F", 16, true}, {"G", 16, false}, {"H", 32, true}, {"I", 32, false}, {"J", 32, true},
                                {"K", 32, false}, {"_J", 64, true}, {"_K", 64, false}};
        for (const IntKind& k : ints) {
            regp(d.Op("basic_ostream", "6", std::string("QEAAAEAV01@") + k.code + "@Z"), [w, k, flags_of](R& cpu, E& e, Impl& m) {
                const uint64_t os = e.Arg(0), val = e.Arg(1);
                uint64_t ios = 0;
                if (!Impl::IosOf(e, os, ios)) return false;
                size_t prefix = 0;
                const std::string text = FmtInt(val, k.is_signed, k.bits, flags_of(e, ios), prefix);
                if (!m.Insert(e, os, w, text, prefix)) return false;
                Ret(cpu, os);
                return true;
            });
        }
        regp(d.Op("basic_ostream", "6", "QEAAAEAV01@_N@Z"), [w, flags_of](R& cpu, E& e, Impl& m) {
            const uint64_t os = e.Arg(0);
            const bool v = (e.Arg(1) & 0xFF) != 0;
            uint64_t ios = 0;
            if (!Impl::IosOf(e, os, ios)) return false;
            const uint32_t fl = flags_of(e, ios);
            size_t prefix = 0;
            const std::string text = (fl & IO::kBoolalpha) ? (v ? "true" : "false") : FmtInt(v ? 1 : 0, false, 32, fl, prefix);
            if (!m.Insert(e, os, w, text, prefix)) return false;
            Ret(cpu, os);
            return true;
        });
        for (const char* code : {"M", "N", "O"}) {
            const bool is_float = code[0] == 'M';
            regp(d.Op("basic_ostream", "6", std::string("QEAAAEAV01@") + code + "@Z"), [w, is_float, flags_of](R& cpu, E& e, Impl& m) {
                const uint64_t os = e.Arg(0);
                double v = 0;
                if (is_float) { float f = 0; std::memcpy(&f, cpu.ymm[1], 4); v = f; }
                else std::memcpy(&v, cpu.ymm[1], 8);
                uint64_t ios = 0;
                if (!Impl::IosOf(e, os, ios)) return false;
                size_t prefix = 0;
                const std::string text = FmtFloat(v, flags_of(e, ios), static_cast<int64_t>(U64(e, ios + IO::kIosPrec)), prefix);
                if (!m.Insert(e, os, w, text, prefix)) return false;
                Ret(cpu, os);
                return true;
            });
        }
        regp(d.Op("basic_ostream", "6", "QEAAAEAV01@PEBX@Z"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t os = e.Arg(0), p = e.Arg(1);
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%016llX", static_cast<unsigned long long>(p));
            if (!m.Insert(e, os, w, buf, 0)) return false;
            Ret(cpu, os);
            return true;
        });
        // Manipulators: fn(basic_ostream&) and fn(ios_base&).
        regp(d.Op("basic_ostream", "6", "QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z"), [](R& cpu, E& e, Impl&) {
            const uint64_t os = e.Arg(0), fn = e.Arg(1);
            const uint64_t r = e.CallGuest(fn, {os});
            if (e.GuestCallFailed()) return false;
            Ret(cpu, r);
            return true;
        });
        regp(d.Op("basic_ostream", "6", "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z"), [](R& cpu, E& e, Impl&) {
            const uint64_t os = e.Arg(0), fn = e.Arg(1);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, os, ios)) return false;
            e.CallGuest(fn, {ios});
            if (e.GuestCallFailed()) return false;
            Ret(cpu, os);
            return true;
        });
        // operator<<(basic_streambuf*): copy everything that can be read from it.
        regp(d.Op("basic_ostream", "6", "QEAAAEAV01@" + d.SbRef() + "@Z"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t os = e.Arg(0), src = e.Arg(1);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, os, ios)) return false;
            bool ok = false;
            if (!m.SentryEnter(e, ios, w, ok)) return false;
            uint32_t bits = 0;
            if (!ok) bits |= IO::kBadbit;
            else if (!src) bits |= IO::kFailbit;
            else {
                const uint64_t dst = U64(e, ios + IO::kIosStrbuf);
                int64_t n = 0;
                for (;;) {
                    uint64_t meta = 0;
                    if (!m.Sgetc(e, src, w, meta)) return false;
                    if (IsEof(w, meta)) break;
                    uint64_t r = 0;
                    if (!m.Sputc(e, dst, w, static_cast<uint32_t>(meta), r)) return false;
                    if (IsEof(w, r)) break;
                    if (!m.Sbumpc(e, src, w, meta)) return false;
                    ++n;
                }
                if (n == 0) bits |= IO::kFailbit;
            }
            if (bits && !m.SetState(e, ios, bits)) return false;
            if (!m.Osfx(e, ios)) return false;
            Ret(cpu, os);
            return true;
        });

        // ================= basic_iostream<T> =================
        regp(d.Op("basic_iostream", "0", "QEAA@" + d.SbRef() + "@Z"), [w](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0), sb = e.Arg(1);
            const bool most_derived = static_cast<uint32_t>(e.Arg(2)) != 0;
            if (most_derived) {
                e.WriteU64(t, Cell(IO::kVbtIostreamIstream));
                e.WriteU64(t + IO::kIostreamOstreamOff, Cell(IO::kVbtIostreamOstream));
                m.IosCtor(e, t + IO::kIostreamIosOff);
            }
            e.WriteU64(t + IO::kIstreamChcount, 0);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios) || !m.IosInit(e, ios, sb, false, w)) return false;
            Ret(cpu, t);
            return true;
        });
        reg(d.Op("basic_iostream", "1", "UEAA@XZ"), [](R& cpu, E& e) { Ret(cpu, e.Arg(0)); return true; });
    }

    // ================= basic_istream<char> =================
    {
        const Wd& d = kWd[1];
        const int w = 1;
        regp(d.Op("basic_istream", "0", "QEAA@" + d.SbRef() + "_N@Z"), [](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0), sb = e.Arg(1);
            const bool isstd = (e.Arg(2) & 0xFF) != 0;
            const bool most_derived = static_cast<uint32_t>(e.Arg(3)) != 0;
            if (most_derived) {
                e.WriteU64(t, Cell(IO::kVbtIstream));
                m.IosCtor(e, t + IO::kIstreamIosOff);
            }
            e.WriteU64(t + IO::kIstreamChcount, 0);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios) || !m.IosInit(e, ios, sb, isstd, 1)) return false;
            Ret(cpu, t);
            return true;
        });
        reg(d.Op("basic_istream", "1", "UEAA@XZ"), [](R& cpu, E& e) { Ret(cpu, e.Arg(0)); return true; });
        regp(d.Is("_Ipfx", "QEAA_N_N@Z"), [](R& cpu, E& e, Impl& m) {
            const uint64_t t = e.Arg(0);
            const bool noskip = (e.Arg(1) & 0xFF) != 0;
            uint64_t ios = 0;
            if (!Impl::IosOf(e, t, ios)) return false;
            bool ok = false;
            if (!m.Ipfx(e, ios, 1, noskip, ok)) return false;
            Ret(cpu, ok);
            return true;
        });

        // formatted extraction of integers and floating point
        struct InKind { const char* code; int bits; bool is_signed; };
        const InKind ints[] = {{"F", 16, true}, {"G", 16, false}, {"H", 32, true}, {"I", 32, false}, {"J", 32, true},
                               {"K", 32, false}, {"_J", 64, true}, {"_K", 64, false}};
        for (const InKind& k : ints) {
            regp(d.Op("basic_istream", "5", std::string("QEAAAEAV01@AEA") + k.code + "@Z"), [k](R& cpu, E& e, Impl& m) {
                const uint64_t is = e.Arg(0), dest = e.Arg(1);
                uint64_t ios = 0;
                if (!Impl::IosOf(e, is, ios)) return false;
                bool ok = false;
                if (!m.Ipfx(e, ios, 1, false, ok)) return false;
                if (ok) {
                    Impl::Parsed p;
                    if (!m.ScanInt(e, U64(e, ios + IO::kIosStrbuf), U32(e, ios + IO::kIosFmtfl), p)) return false;
                    uint32_t bits = p.eof ? IO::kEofbit : 0;
                    if (!p.ok) bits |= IO::kFailbit;
                    else {
                        const uint64_t mask = k.bits == 64 ? ~0ull : ((1ull << k.bits) - 1);
                        uint64_t value = 0;
                        if (k.is_signed) {
                            const uint64_t lim = 1ull << (k.bits - 1);
                            if (p.is_neg) {
                                if (p.overflow || p.mag > lim) { bits |= IO::kFailbit; value = lim; }
                                else value = 0 - p.mag;
                            } else if (p.overflow || p.mag > lim - 1) { bits |= IO::kFailbit; value = lim - 1; }
                            else value = p.mag;
                        } else {
                            if (p.overflow || p.mag > mask) { bits |= IO::kFailbit; value = mask; }
                            else value = p.is_neg ? 0 - p.mag : p.mag;
                        }
                        const uint64_t v = value & mask;
                        e.WriteMem(dest, &v, static_cast<size_t>(k.bits / 8));
                    }
                    if (!m.SetState(e, ios, bits)) return false;
                }
                Ret(cpu, is);
                return true;
            });
        }
        for (const char* code : {"M", "N", "O"}) {
            const bool is_float = code[0] == 'M';
            regp(d.Op("basic_istream", "5", std::string("QEAAAEAV01@AEA") + code + "@Z"), [is_float](R& cpu, E& e, Impl& m) {
                const uint64_t is = e.Arg(0), dest = e.Arg(1);
                uint64_t ios = 0;
                if (!Impl::IosOf(e, is, ios)) return false;
                bool ok = false;
                if (!m.Ipfx(e, ios, 1, false, ok)) return false;
                if (ok) {
                    Impl::Parsed p;
                    if (!m.ScanFloat(e, U64(e, ios + IO::kIosStrbuf), p)) return false;
                    uint32_t bits = p.eof ? IO::kEofbit : 0;
                    if (!p.ok) bits |= IO::kFailbit;
                    else {
                        if (p.overflow) bits |= IO::kFailbit;
                        if (is_float) { const float f = static_cast<float>(p.dv); e.WriteMem(dest, &f, 4); }
                        else e.WriteMem(dest, &p.dv, 8);
                    }
                    if (!m.SetState(e, ios, bits)) return false;
                }
                Ret(cpu, is);
                return true;
            });
        }

        // unformatted input: each one resets the character count (istream + 8)
        auto begin_unformatted = [](E& e, Impl& m, uint64_t is, uint64_t& ios, bool& ok) {
            if (!Impl::IosOf(e, is, ios)) return false;
            e.WriteU64(is + IO::kIstreamChcount, 0);
            return m.Ipfx(e, ios, 1, true, ok);
        };
        regp(d.Is("get", "QEAAHXZ"), [begin_unformatted](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0);
            uint64_t ios = 0, meta = 0xFFFFFFFFull;
            bool ok = false;
            if (!begin_unformatted(e, m, is, ios, ok)) return false;
            uint32_t bits = 0;
            if (ok) {
                if (!m.Sbumpc(e, U64(e, ios + IO::kIosStrbuf), 1, meta)) return false;
                if (IsEof(1, meta)) bits = IO::kEofbit | IO::kFailbit;
                else e.WriteU64(is + IO::kIstreamChcount, 1);
            }
            if (bits && !m.SetState(e, ios, bits)) return false;
            Ret(cpu, ok ? meta : 0xFFFFFFFFull);
            return true;
        });
        regp(d.Is("get", "QEAAAEAV12@AEAD@Z"), [begin_unformatted](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0), dest = e.Arg(1);
            uint64_t ios = 0, meta = 0;
            bool ok = false;
            if (!begin_unformatted(e, m, is, ios, ok)) return false;
            uint32_t bits = 0;
            if (ok) {
                if (!m.Sbumpc(e, U64(e, ios + IO::kIosStrbuf), 1, meta)) return false;
                if (IsEof(1, meta)) bits = IO::kEofbit | IO::kFailbit;
                else { e.WriteMem(dest, &meta, 1); e.WriteU64(is + IO::kIstreamChcount, 1); }
            }
            if (bits && !m.SetState(e, ios, bits)) return false;
            Ret(cpu, is);
            return true;
        });
        regp(d.Is("peek", "QEAAHXZ"), [begin_unformatted](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0);
            uint64_t ios = 0, meta = 0xFFFFFFFFull;
            bool ok = false;
            if (!begin_unformatted(e, m, is, ios, ok)) return false;
            if (ok) {
                if (!m.Sgetc(e, U64(e, ios + IO::kIosStrbuf), 1, meta)) return false;
                if (IsEof(1, meta) && !m.SetState(e, ios, IO::kEofbit)) return false;
            }
            Ret(cpu, ok ? meta : 0xFFFFFFFFull);
            return true;
        });
        regp(d.Is("read", "QEAAAEAV12@PEAD_J@Z"), [begin_unformatted](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0), dst = e.Arg(1);
            const int64_t n = static_cast<int64_t>(e.Arg(2));
            uint64_t ios = 0;
            bool ok = false;
            if (!begin_unformatted(e, m, is, ios, ok)) return false;
            if (ok) {
                int64_t got = 0;
                if (!m.Sgetn(e, U64(e, ios + IO::kIosStrbuf), dst, n, got)) return false;
                e.WriteU64(is + IO::kIstreamChcount, static_cast<uint64_t>(got));
                if (got != n && !m.SetState(e, ios, IO::kEofbit | IO::kFailbit)) return false;
            }
            Ret(cpu, is);
            return true;
        });
        regp(d.Is("getline", "QEAAAEAV12@PEAD_JD@Z"), [begin_unformatted](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0), dst = e.Arg(1);
            const int64_t n = static_cast<int64_t>(e.Arg(2));
            const uint32_t delim = static_cast<uint32_t>(e.Arg(3)) & 0xFF;
            uint64_t ios = 0;
            bool ok = false;
            if (!begin_unformatted(e, m, is, ios, ok)) return false;
            if (ok) {
                const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
                uint32_t bits = 0;
                int64_t cnt = 0, stored = 0;
                for (;;) {
                    uint64_t meta = 0;
                    if (!m.Sgetc(e, sb, 1, meta)) return false;
                    if (IsEof(1, meta)) { bits |= IO::kEofbit; break; }
                    if (static_cast<uint32_t>(meta) == delim) { if (!m.Sbumpc(e, sb, 1, meta)) return false; ++cnt; break; }
                    if (stored >= n - 1) { bits |= IO::kFailbit; break; }
                    if (!m.Sbumpc(e, sb, 1, meta)) return false;
                    e.WriteMem(dst + static_cast<uint64_t>(stored), &meta, 1);
                    ++stored;
                    ++cnt;
                }
                if (n > 0) { const uint8_t z = 0; e.WriteMem(dst + static_cast<uint64_t>(stored), &z, 1); }
                else bits |= IO::kFailbit;
                if (cnt == 0 && !(bits & IO::kFailbit)) bits |= IO::kFailbit;
                e.WriteU64(is + IO::kIstreamChcount, static_cast<uint64_t>(cnt));
                if (bits && !m.SetState(e, ios, bits)) return false;
            }
            Ret(cpu, is);
            return true;
        });
        regp(d.Is("ignore", "QEAAAEAV12@_JH@Z"), [begin_unformatted](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0);
            int64_t n = static_cast<int64_t>(e.Arg(1));
            const uint32_t delim = static_cast<uint32_t>(e.Arg(2));
            uint64_t ios = 0;
            bool ok = false;
            if (!begin_unformatted(e, m, is, ios, ok)) return false;
            if (ok) {
                const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
                int64_t cnt = 0;
                uint32_t bits = 0;
                while (n > 0 || n == INT64_MAX) {
                    uint64_t meta = 0;
                    if (!m.Sbumpc(e, sb, 1, meta)) return false;
                    if (IsEof(1, meta)) { bits |= IO::kEofbit; break; }
                    ++cnt;
                    if (n != INT64_MAX) --n;
                    if (delim != 0xFFFFFFFFu && static_cast<uint32_t>(meta) == (delim & 0xFF)) break;
                }
                e.WriteU64(is + IO::kIstreamChcount, static_cast<uint64_t>(cnt));
                if (bits && !m.SetState(e, ios, bits)) return false;
            }
            Ret(cpu, is);
            return true;
        });
        regp(d.Is("sync", "QEAAHXZ"), [](R& cpu, E& e, Impl& m) {
            uint64_t ios = 0;
            if (!Impl::IosOf(e, e.Arg(0), ios)) return false;
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            int32_t r = 0;
            if (!sb || m.State(e, ios) & IO::kBadbit) { Ret(cpu, 0xFFFFFFFFull); return true; }
            if (!m.Sync(e, sb, r)) return false;
            if (r == -1 && !m.SetState(e, ios, IO::kBadbit)) return false;
            Ret(cpu, static_cast<uint32_t>(r));
            return true;
        });
        // seekg / tellg
        regp(d.Is("tellg", "QEAA?AV?$fpos@U_Mbstatet@@@2@XZ"), [](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0), ret = e.Arg(1);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, is, ios)) return false;
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            if (!(m.State(e, ios) & (IO::kFailbit | IO::kBadbit)) && sb) {
                if (!CallVirt(e, sb, 10, {sb, ret, 0, 1 /*cur*/, 1 /*in*/})) return false;
            } else {
                e.WriteU64(ret, static_cast<uint64_t>(kStreamoffNone));
                e.WriteU64(ret + 8, 0);
                e.WriteU64(ret + 16, 0);
            }
            Ret(cpu, ret);
            return true;
        });
        regp(d.Is("seekg", "QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z"), [](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0), pos = e.Arg(1);
            uint64_t ios = 0;
            if (!Impl::IosOf(e, is, ios)) return false;
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            // seekg first clears eofbit (C++11)
            if (!m.Clear(e, ios, m.State(e, ios) & ~IO::kEofbit)) return false;
            if (!(m.State(e, ios) & (IO::kFailbit | IO::kBadbit)) && sb) {
                const uint64_t res = e.HeapAlloc(32, true);
                if (!res) return false;
                const bool ok = CallVirt(e, sb, 11, {sb, res, pos, 1 /*in*/});
                const int64_t off = static_cast<int64_t>(U64(e, res)) + static_cast<int64_t>(U64(e, res + 8));
                e.HeapFree(res);
                if (!ok) return false;
                if (off == -1 && !m.SetState(e, ios, IO::kFailbit)) return false;
            }
            Ret(cpu, is);
            return true;
        });
        regp(d.Is("seekg", "QEAAAEAV12@_JH@Z"), [](R& cpu, E& e, Impl& m) {
            const uint64_t is = e.Arg(0), off = e.Arg(1), dir = e.Arg(2) & 0xFFFFFFFF;
            uint64_t ios = 0;
            if (!Impl::IosOf(e, is, ios)) return false;
            const uint64_t sb = U64(e, ios + IO::kIosStrbuf);
            if (!m.Clear(e, ios, m.State(e, ios) & ~IO::kEofbit)) return false;
            if (!(m.State(e, ios) & (IO::kFailbit | IO::kBadbit)) && sb) {
                const uint64_t res = e.HeapAlloc(32, true);
                if (!res) return false;
                const bool ok = CallVirt(e, sb, 10, {sb, res, off, dir, 1 /*in*/});
                const int64_t pos = static_cast<int64_t>(U64(e, res)) + static_cast<int64_t>(U64(e, res + 8));
                e.HeapFree(res);
                if (!ok) return false;
                if (pos == -1 && !m.SetState(e, ios, IO::kFailbit)) return false;
            }
            Ret(cpu, is);
            return true;
        });
        (void)w;
    }

    // ---- _Fiopen: the FILE* a guest std::filebuf reads and writes (through the CRT stdio shims) ----
    for (int wide = 0; wide < 2; ++wide) {
        reg(wide ? "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z" : "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z", [wide](R& cpu, E& e) {
            const uint64_t name = e.Arg(0);
            const uint32_t mode = static_cast<uint32_t>(e.Arg(1)) & ~(0x04u | 0x40u | 0x80u); // ate / nocreate / noreplace
            const bool bin = (mode & 0x20) != 0;
            const uint32_t m = mode & ~0x20u;
            const char* text = nullptr;
            switch (m) {
                case 0x02: case 0x12: text = "w"; break;
                case 0x0A: case 0x08: text = "a"; break;
                case 0x01: text = "r"; break;
                case 0x03: text = "r+"; break;
                case 0x13: text = "w+"; break;
                case 0x0B: case 0x09: text = "a+"; break;
                default: break;
            }
            if (!text) { Ret(cpu, 0); return true; }
            std::string ms = text;
            if (bin) ms += 'b';
            const uint64_t buf = e.HeapAlloc(16, true);
            if (!buf) return false;
            if (wide) {
                for (size_t i = 0; i <= ms.size(); ++i) { const uint16_t c = static_cast<uint16_t>(static_cast<unsigned char>(ms[i])); e.WriteMem(buf + 2 * i, &c, 2); }
            } else {
                e.WriteMem(buf, ms.c_str(), ms.size() + 1);
            }
            const uint64_t fn = e.AddImportTrampoline("api-ms-win-crt-stdio-l1-1-0.dll", wide ? "_wfopen" : "fopen");
            const uint64_t file = e.CallGuest(fn, {name, buf});
            const bool failed = e.GuestCallFailed();
            e.HeapFree(buf);
            if (failed) return false;
            Ret(cpu, file);
            return true;
        });
    }
}

} // namespace macky
