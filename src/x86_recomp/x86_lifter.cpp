#include "macky/x86_lifter.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <set>
#include <unordered_set>
#include <sstream>
#include <utility>
#include <vector>

namespace macky {

// ---------------------------------------------------------------------------------------------
// CoverageMap
// ---------------------------------------------------------------------------------------------

namespace {

// Same names and order as Coverage::Kind in x86_hybrid.cpp.
constexpr const char* kEdgeKindNames[] = {"br", "call", "icall", "ijmp", "ret"};

bool ReadWholeFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool ParseHex32(const std::string& text, uint32_t& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(text.c_str(), &end, 16);
    if (end == text.c_str() || *end != '\0' || v > 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

std::string HexVa(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08x", v);
    return buf;
}

} // namespace

bool CoverageMap::LoadFromDirectory(const std::string& dir, uint32_t image_base, uint32_t size_of_image,
                                    std::string* error) {
    const std::string exec_path = dir + "/exec.bin";
    std::string raw;
    if (!ReadWholeFile(exec_path, raw)) {
        if (error) *error = "cannot read " + exec_path;
        return false;
    }
    CoverageMap fresh;
    if (!fresh.SetExecBits(std::vector<uint8_t>(raw.begin(), raw.end()), image_base, size_of_image, error)) {
        return false;
    }
    std::string edges;
    if (ReadWholeFile(dir + "/edges.txt", edges) && !fresh.ParseEdges(edges, error)) {
        return false;
    }
    *this = std::move(fresh);
    return true;
}

bool CoverageMap::LoadFromDirectory(const std::string& dir, const PeImage& pe, std::string* error) {
    if (!LoadFromDirectory(dir, pe.ImageBase(), pe.SizeOfImage(), error)) return false;
    DropImpossibleCalls(pe);
    return true;
}

size_t CoverageMap::DropImpossibleCalls(const PeImage& pe) {
    // Target of a `call rel32` at va (one segment / rep prefix allowed, as the recorder reads it).
    auto direct_call_target = [&](uint32_t va, uint32_t& target, uint32_t& next) -> bool {
        const uint8_t* p = pe.DataAtVa(va, 6);
        if (!p) return false;
        const uint32_t i = (p[0] == 0x3E || p[0] == 0x2E || p[0] == 0xF2 || p[0] == 0xF3) ? 1u : 0u;
        if (p[i] != 0xE8) return false;
        int32_t rel = 0;
        std::memcpy(&rel, p + i + 1, sizeof(rel));
        next = va + i + 5u;
        target = next + static_cast<uint32_t>(rel);
        return true;
    };
    const size_t before = edges_.size();
    edges_.erase(std::remove_if(edges_.begin(), edges_.end(), [&](const CoverageEdge& e) {
        if (e.kind != CoverageEdgeKind::Call && e.kind != CoverageEdgeKind::IndirectCall) return false;
        uint32_t target = 0, next = 0;
        if (e.kind == CoverageEdgeKind::Call && direct_call_target(e.from_va, target, next) && target != e.to_va) return true;
        // to_va right after `call from_va`: the caller's return point, reached when from_va returned.
        return e.to_va >= 5u && direct_call_target(e.to_va - 5u, target, next) && next == e.to_va && target == e.from_va;
    }), edges_.end());
    const size_t dropped = before - edges_.size();
    skipped_edge_lines_ += static_cast<uint32_t>(dropped);
    if (dropped) IndexEdges();
    return dropped;
}

bool CoverageMap::SetExecBits(std::vector<uint8_t> bits, uint32_t image_base, uint32_t size_of_image,
                              std::string* error) {
    const uint64_t expected = (static_cast<uint64_t>(size_of_image) + 7u) / 8u;
    if (bits.size() != expected) {
        if (error) {
            *error = "exec.bin has " + std::to_string(bits.size()) + " bytes, expected " +
                     std::to_string(expected) + " for SizeOfImage " + HexVa(size_of_image);
        }
        return false;
    }
    image_base_ = image_base;
    size_of_image_ = size_of_image;
    bits_ = std::move(bits);
    return true;
}

bool CoverageMap::ParseEdges(const std::string& text, std::string* error) {
    std::istringstream in(text);
    std::string line;
    size_t line_no = 0;
    uint32_t skipped = 0;
    std::vector<CoverageEdge> parsed;
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        std::istringstream ls(line);
        std::string kind, from_s, to_s;
        CoverageEdge e;
        if (!(ls >> kind >> from_s >> to_s) || !ParseHex32(from_s, e.from_va) || !ParseHex32(to_s, e.to_va)) {
            if (error) *error = "edges.txt line " + std::to_string(line_no) + " is malformed: '" + line + "'";
            return false; // nothing applied
        }
        bool known = false;
        for (uint8_t k = 0; k < 5; ++k) {
            if (kind == kEdgeKindNames[k]) {
                e.kind = static_cast<CoverageEdgeKind>(k);
                known = true;
                break;
            }
        }
        // A call that "arrives" at itself is a blocked import re-running its CALL, recorded by
        // coverage files written before the recorder ignored retries: not a function entry.
        const bool retry = e.from_va == e.to_va &&
                           (e.kind == CoverageEdgeKind::Call || e.kind == CoverageEdgeKind::IndirectCall);
        if (!known || retry) {
            ++skipped;
            continue;
        }
        parsed.push_back(e);
    }
    skipped_edge_lines_ += skipped;
    edges_.insert(edges_.end(), parsed.begin(), parsed.end());
    std::sort(edges_.begin(), edges_.end());
    edges_.erase(std::unique(edges_.begin(), edges_.end()), edges_.end());
    IndexEdges();
    return true;
}

void CoverageMap::Reset(uint32_t image_base, uint32_t size_of_image) {
    image_base_ = image_base;
    size_of_image_ = size_of_image;
    bits_.assign((static_cast<uint64_t>(size_of_image) + 7u) / 8u, 0);
    edges_.clear();
    indirect_.clear();
    ret_arrivals_.clear();
    ret_from_.clear();
    skipped_edge_lines_ = 0;
}

void CoverageMap::MarkExecuted(uint32_t va) {
    const uint32_t off = va - image_base_;
    if (off >= size_of_image_ || bits_.empty()) return;
    bits_[off >> 3] |= static_cast<uint8_t>(1u << (off & 7u));
}

void CoverageMap::AddEdge(CoverageEdgeKind kind, uint32_t from_va, uint32_t to_va) {
    CoverageEdge e;
    e.kind = kind;
    e.from_va = from_va;
    e.to_va = to_va;
    auto it = std::lower_bound(edges_.begin(), edges_.end(), e);
    if (it != edges_.end() && *it == e) return;
    edges_.insert(it, e);
    if (kind == CoverageEdgeKind::IndirectCall || kind == CoverageEdgeKind::IndirectJump) {
        indirect_.emplace(from_va, to_va);
    } else if (kind == CoverageEdgeKind::Return) {
        ret_arrivals_.insert(to_va);
        ret_from_.emplace(from_va, to_va);
    }
}

bool CoverageMap::IsExecuted(uint32_t va) const {
    const uint32_t off = va - image_base_;
    if (bits_.empty() || off >= size_of_image_) return false;
    return (bits_[off >> 3] >> (off & 7u)) & 1u;
}

uint64_t CoverageMap::ExecutedInstructionCount() const {
    uint64_t n = 0;
    for (uint8_t v : bits_) {
        for (; v; v &= static_cast<uint8_t>(v - 1u)) ++n;
    }
    return n;
}

std::vector<uint32_t> CoverageMap::IndirectTargets(uint32_t site_va) const {
    std::vector<uint32_t> out;
    auto range = indirect_.equal_range(site_va);
    for (auto it = range.first; it != range.second; ++it) out.push_back(it->second);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<uint32_t> CoverageMap::ReturnTargets(uint32_t site_va) const {
    std::vector<uint32_t> out;
    auto range = ret_from_.equal_range(site_va);
    for (auto it = range.first; it != range.second; ++it) out.push_back(it->second);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::set<uint32_t> CoverageMap::CalledFunctions() const {
    std::set<uint32_t> out;
    for (const auto& e : edges_) {
        if (e.kind == CoverageEdgeKind::Call || e.kind == CoverageEdgeKind::IndirectCall) out.insert(e.to_va);
    }
    return out;
}

void CoverageMap::IndexEdges() {
    indirect_.clear();
    ret_arrivals_.clear();
    ret_from_.clear();
    for (const auto& e : edges_) {
        if (e.kind == CoverageEdgeKind::IndirectCall || e.kind == CoverageEdgeKind::IndirectJump) {
            indirect_.emplace(e.from_va, e.to_va);
        } else if (e.kind == CoverageEdgeKind::Return) {
            ret_arrivals_.insert(e.to_va);
            ret_from_.emplace(e.from_va, e.to_va);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Runtime prelude (macky_lifted::X86State)
// ---------------------------------------------------------------------------------------------

std::string X86StaticLifter::RuntimePrelude() {
    return R"MACKY_PRELUDE(#ifndef MACKY_LIFTED_RUNTIME_PRELUDE
#define MACKY_LIFTED_RUNTIME_PRELUDE
// Emitted by macky::X86StaticLifter::RuntimePrelude(). Shared by every lifted source and the
// host runtime that drives it. Do not edit by hand: regenerate.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <type_traits>

namespace macky_lifted {

struct X86State;

// Runs guest code from eip until a RET pops the return address stored at frame_esp (or above),
// then leaves s.eip = that return address and s.esp past it, like the RET did. Owned by the host
// (the hybrid interpreter); lifted code calls it for uncovered/unsupported code and unknown
// indirect targets.
using InterpHook = void (*)(X86State& s, uint32_t eip, uint32_t frame_esp);
// Behaves like the import: the return address is on the guest stack; the hook pops it and the
// stdcall arguments and leaves the result in eax/edx.
using ImportHook = void (*)(X86State& s, uint32_t iat_va, const char* name);
// Host time slice: lifted code calls it on a loop back-edge once icount reaches preempt_at, with
// eax..edi saved in s. The host may run other guest threads (each on its own host stack) and
// returns with s as it was, icount advanced by their steps and preempt_at moved to the next slice.
using PreemptHook = void (*)(X86State& s);

inline void MissingInterp(X86State&, uint32_t eip, uint32_t frame_esp) {
    std::fprintf(stderr, "[macky_lifted] no interpreter hook: eip=0x%08x frame_esp=0x%08x\n", eip, frame_esp);
    std::abort();
}

inline void MissingImport(X86State&, uint32_t iat_va, const char* name) {
    std::fprintf(stderr, "[macky_lifted] no import hook: %s (IAT 0x%08x)\n", name, iat_va);
    std::abort();
}

inline void NoPreempt(X86State&) {}

struct alignas(16) V128 {
    uint8_t b[16];
};

inline float v_f32(const V128& v, int l) { float f; std::memcpy(&f, v.b + 4 * l, 4); return f; }
inline double v_f64(const V128& v, int l) { double d; std::memcpy(&d, v.b + 8 * l, 8); return d; }
inline uint32_t v_u32(const V128& v, int l) { uint32_t u; std::memcpy(&u, v.b + 4 * l, 4); return u; }
inline uint64_t v_u64(const V128& v, int l) { uint64_t u; std::memcpy(&u, v.b + 8 * l, 8); return u; }
inline void v_set_f32(V128& v, int l, float f) { std::memcpy(v.b + 4 * l, &f, 4); }
inline void v_set_f64(V128& v, int l, double d) { std::memcpy(v.b + 8 * l, &d, 8); }
inline void v_set_u32(V128& v, int l, uint32_t u) { std::memcpy(v.b + 4 * l, &u, 4); }
inline void v_set_u64(V128& v, int l, uint64_t u) { std::memcpy(v.b + 8 * l, &u, 8); }

enum class FOp : uint8_t { Add, Sub, Mul, Div, Min, Max, Sqrt };

template <class F> inline F fop(FOp op, F a, F b) {
    switch (op) {
        case FOp::Add: return a + b;
        case FOp::Sub: return a - b;
        case FOp::Mul: return a * b;
        case FOp::Div: return a / b;
        case FOp::Min: return a < b ? a : b; // NaN or equal: second operand, like MINSS
        case FOp::Max: return a > b ? a : b;
        case FOp::Sqrt: return std::sqrt(b);
    }
    return a;
}

template <class F> inline bool fcmp_pred(F a, F b, int pred) {
    switch (pred & 7) {
        case 0: return a == b;
        case 1: return a < b;
        case 2: return a <= b;
        case 3: return a != a || b != b;
        case 4: return !(a == b);
        case 5: return !(a < b);
        case 6: return !(a <= b);
        default: return a == a && b == b;
    }
}

template <class T> constexpr int bits_of() { return static_cast<int>(sizeof(T) * 8); }

inline uint32_t bit_scan_forward(uint32_t v) {
    uint32_t i = 0;
    while (!((v >> i) & 1u)) ++i;
    return i;
}

inline uint32_t bit_scan_reverse(uint32_t v) {
    uint32_t i = 31;
    while (!((v >> i) & 1u)) --i;
    return i;
}

inline uint32_t bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0x0000FF00u) | ((v << 8) & 0x00FF0000u) | (v << 24);
}

// MMX packed integer ops (0F xx without prefix), shared with the interpreter. a = destination mm, b = source.
namespace mmx {
template <typename T> void Load(uint64_t v, T (&o)[8 / sizeof(T)]) { std::memcpy(o, &v, 8); }
template <typename T> uint64_t Store(const T (&o)[8 / sizeof(T)]) { uint64_t v = 0; std::memcpy(&v, o, 8); return v; }
template <typename T, typename F> uint64_t Lanes(uint64_t a, uint64_t b, F f) {
    T x[8 / sizeof(T)], y[8 / sizeof(T)];
    Load(a, x); Load(b, y);
    for (size_t i = 0; i < 8 / sizeof(T); ++i) x[i] = static_cast<T>(f(x[i], y[i]));
    return Store(x);
}
template <typename T> T Sat(int64_t v) {
    if (v < static_cast<int64_t>(std::numeric_limits<T>::min())) return std::numeric_limits<T>::min();
    if (v > static_cast<int64_t>(std::numeric_limits<T>::max())) return std::numeric_limits<T>::max();
    return static_cast<T>(v);
}
// Interleave the low (hi=false) or high halves of a and b, lanes of type T.
template <typename T> uint64_t Unpack(uint64_t a, uint64_t b, bool hi) {
    constexpr size_t n = 8 / sizeof(T);
    T x[n], y[n], o[n];
    Load(a, x); Load(b, y);
    const size_t base = hi ? n / 2 : 0;
    for (size_t i = 0; i < n / 2; ++i) { o[2 * i] = x[base + i]; o[2 * i + 1] = y[base + i]; }
    return Store(o);
}
// Narrow a's lanes then b's lanes from S to D with saturation.
template <typename S, typename D> uint64_t Pack(uint64_t a, uint64_t b) {
    constexpr size_t n = 8 / sizeof(S);
    S x[n], y[n];
    D o[2 * n];
    Load(a, x); Load(b, y);
    for (size_t i = 0; i < n; ++i) { o[i] = Sat<D>(x[i]); o[n + i] = Sat<D>(y[i]); }
    uint64_t v = 0; std::memcpy(&v, o, 8); return v;
}
template <typename T> uint64_t ShiftLeft(uint64_t a, uint64_t cnt) {
    constexpr unsigned bits = sizeof(T) * 8;
    if (cnt >= bits) return 0;
    return Lanes<T>(a, 0, [&](T x, T) { return static_cast<T>(x << cnt); });
}
template <typename T> uint64_t ShiftRightLogical(uint64_t a, uint64_t cnt) {
    constexpr unsigned bits = sizeof(T) * 8;
    if (cnt >= bits) return 0;
    return Lanes<T>(a, 0, [&](T x, T) { return static_cast<T>(x >> cnt); });
}
template <typename T> uint64_t ShiftRightArith(uint64_t a, uint64_t cnt) {
    using S = std::make_signed_t<T>;
    constexpr unsigned bits = sizeof(T) * 8;
    const unsigned c = cnt >= bits ? bits - 1 : static_cast<unsigned>(cnt);
    return Lanes<S>(a, 0, [&](S x, S) { return static_cast<S>(x >> c); });
}

// Two-operand ops. Returns false for an opcode that is not one of them.
inline bool Binary(uint8_t op, uint64_t a, uint64_t b, uint64_t& out) {
    switch (op) {
    case 0x60: out = Unpack<uint8_t>(a, b, false); return true;   // punpcklbw
    case 0x61: out = Unpack<uint16_t>(a, b, false); return true;  // punpcklwd
    case 0x62: out = Unpack<uint32_t>(a, b, false); return true;  // punpckldq
    case 0x63: out = Pack<int16_t, int8_t>(a, b); return true;    // packsswb
    case 0x64: out = Lanes<int8_t>(a, b, [](int8_t x, int8_t y) { return x > y ? -1 : 0; }); return true;    // pcmpgtb
    case 0x65: out = Lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return x > y ? -1 : 0; }); return true; // pcmpgtw
    case 0x66: out = Lanes<int32_t>(a, b, [](int32_t x, int32_t y) { return x > y ? -1 : 0; }); return true; // pcmpgtd
    case 0x67: out = Pack<int16_t, uint8_t>(a, b); return true;   // packuswb
    case 0x68: out = Unpack<uint8_t>(a, b, true); return true;    // punpckhbw
    case 0x69: out = Unpack<uint16_t>(a, b, true); return true;   // punpckhwd
    case 0x6A: out = Unpack<uint32_t>(a, b, true); return true;   // punpckhdq
    case 0x6B: out = Pack<int32_t, int16_t>(a, b); return true;   // packssdw
    case 0x74: out = Lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return x == y ? 0xFF : 0; }); return true;        // pcmpeqb
    case 0x75: out = Lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return x == y ? 0xFFFF : 0; }); return true;   // pcmpeqw
    case 0x76: out = Lanes<uint32_t>(a, b, [](uint32_t x, uint32_t y) { return x == y ? 0xFFFFFFFFu : 0u; }); return true; // pcmpeqd
    case 0xD1: out = ShiftRightLogical<uint16_t>(a, b); return true; // psrlw
    case 0xD2: out = ShiftRightLogical<uint32_t>(a, b); return true; // psrld
    case 0xD3: out = ShiftRightLogical<uint64_t>(a, b); return true; // psrlq
    case 0xD4: out = a + b; return true;                              // paddq
    case 0xD5: out = Lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return static_cast<int16_t>(x * y); }); return true; // pmullw
    case 0xD8: out = Lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return Sat<uint8_t>(int64_t(x) - y); }); return true;   // psubusb
    case 0xD9: out = Lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return Sat<uint16_t>(int64_t(x) - y); }); return true; // psubusw
    case 0xDA: out = Lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return std::min(x, y); }); return true; // pminub
    case 0xDB: out = a & b; return true;                                                                      // pand
    case 0xDC: out = Lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return Sat<uint8_t>(int64_t(x) + y); }); return true;   // paddusb
    case 0xDD: out = Lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return Sat<uint16_t>(int64_t(x) + y); }); return true; // paddusw
    case 0xDE: out = Lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return std::max(x, y); }); return true; // pmaxub
    case 0xDF: out = ~a & b; return true;                                                                     // pandn
    case 0xE0: out = Lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return (unsigned(x) + y + 1) >> 1; }); return true;  // pavgb
    case 0xE1: out = ShiftRightArith<uint16_t>(a, b); return true; // psraw
    case 0xE2: out = ShiftRightArith<uint32_t>(a, b); return true; // psrad
    case 0xE3: out = Lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return (unsigned(x) + y + 1) >> 1; }); return true; // pavgw
    case 0xE4: out = Lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return (uint32_t(x) * y) >> 16; }); return true;   // pmulhuw
    case 0xE5: out = Lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return static_cast<int16_t>((int32_t(x) * y) >> 16); }); return true; // pmulhw
    case 0xE8: out = Lanes<int8_t>(a, b, [](int8_t x, int8_t y) { return Sat<int8_t>(int64_t(x) - y); }); return true;    // psubsb
    case 0xE9: out = Lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return Sat<int16_t>(int64_t(x) - y); }); return true; // psubsw
    case 0xEA: out = Lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return std::min(x, y); }); return true; // pminsw
    case 0xEB: out = a | b; return true;                                                                      // por
    case 0xEC: out = Lanes<int8_t>(a, b, [](int8_t x, int8_t y) { return Sat<int8_t>(int64_t(x) + y); }); return true;    // paddsb
    case 0xED: out = Lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return Sat<int16_t>(int64_t(x) + y); }); return true; // paddsw
    case 0xEE: out = Lanes<int16_t>(a, b, [](int16_t x, int16_t y) { return std::max(x, y); }); return true; // pmaxsw
    case 0xEF: out = a ^ b; return true;                                                                      // pxor
    case 0xF1: out = ShiftLeft<uint16_t>(a, b); return true; // psllw
    case 0xF2: out = ShiftLeft<uint32_t>(a, b); return true; // pslld
    case 0xF3: out = ShiftLeft<uint64_t>(a, b); return true; // psllq
    case 0xF4: out = uint64_t(uint32_t(a)) * uint32_t(b); return true; // pmuludq
    case 0xF5: { // pmaddwd
        int16_t x[4], y[4]; int32_t o[2];
        Load(a, x); Load(b, y);
        o[0] = int32_t(x[0]) * y[0] + int32_t(x[1]) * y[1];
        o[1] = int32_t(x[2]) * y[2] + int32_t(x[3]) * y[3];
        out = Store(o); return true;
    }
    case 0xF6: { // psadbw
        uint8_t x[8], y[8]; Load(a, x); Load(b, y);
        uint32_t sum = 0;
        for (int i = 0; i < 8; ++i) sum += x[i] > y[i] ? x[i] - y[i] : y[i] - x[i];
        out = sum; return true;
    }
    case 0xF8: out = Lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return x - y; }); return true;   // psubb
    case 0xF9: out = Lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return x - y; }); return true; // psubw
    case 0xFA: out = Lanes<uint32_t>(a, b, [](uint32_t x, uint32_t y) { return x - y; }); return true; // psubd
    case 0xFB: out = a - b; return true;                                                               // psubq
    case 0xFC: out = Lanes<uint8_t>(a, b, [](uint8_t x, uint8_t y) { return x + y; }); return true;   // paddb
    case 0xFD: out = Lanes<uint16_t>(a, b, [](uint16_t x, uint16_t y) { return x + y; }); return true; // paddw
    case 0xFE: out = Lanes<uint32_t>(a, b, [](uint32_t x, uint32_t y) { return x + y; }); return true; // paddd
    default: return false;
    }
}

// Opcodes Binary handles (0F xx, no prefix): exactly what the interpreter routes to it.
inline bool IsBinary(uint8_t op) {
    return (op >= 0x60 && op <= 0x6B) || (op >= 0x74 && op <= 0x76) || (op >= 0xD1 && op <= 0xFE &&
           op != 0xD6 && op != 0xD7 && op != 0xE6 && op != 0xE7 && op != 0xF0 && op != 0xF7 && op != 0xFF);
}
// PSxx mm, imm8 (0F 71/72/73): /2 srl, /4 sra, /6 sll; 0x73 only /2 /6. False for another /sub.
inline bool ShiftImm(uint8_t op, uint8_t sub, uint64_t& r, uint8_t imm) {
    if (op == 0x71) { if (sub == 2) r = ShiftRightLogical<uint16_t>(r, imm); else if (sub == 4) r = ShiftRightArith<uint16_t>(r, imm); else if (sub == 6) r = ShiftLeft<uint16_t>(r, imm); else return false; }
    else if (op == 0x72) { if (sub == 2) r = ShiftRightLogical<uint32_t>(r, imm); else if (sub == 4) r = ShiftRightArith<uint32_t>(r, imm); else if (sub == 6) r = ShiftLeft<uint32_t>(r, imm); else return false; }
    else { if (sub == 2) r = ShiftRightLogical<uint64_t>(r, imm); else if (sub == 6) r = ShiftLeft<uint64_t>(r, imm); else return false; }
    return true;
}
// PSHUFW mm, mm/m64, imm8.
inline uint64_t Pshufw(uint64_t src, uint8_t imm) {
    uint16_t w[4], o[4]; std::memcpy(w, &src, 8);
    for (int i = 0; i < 4; ++i) o[i] = w[(imm >> (2 * i)) & 3];
    uint64_t v = 0; std::memcpy(&v, o, 8); return v;
}
} // namespace mmx

struct X86State {
    uint8_t* guest_mem = nullptr; // flat 32-bit guest address space
    uint32_t eax = 0, ecx = 0, edx = 0, ebx = 0, esp = 0, ebp = 0, esi = 0, edi = 0;
    uint32_t eip = 0;     // return address popped by the last RET (callers compare it) / handoff VA
    uint32_t fs_base = 0; // fs: segment base (TEB)
    bool cf = false, zf = false, sf = false, of = false, af = false, df = false;
    uint8_t pf_byte = 1;  // PF = even parity of this byte, computed on demand
    uint32_t eflags_extra = 0; // AC / ID, round-tripped through PUSHFD/POPFD (CPU detection)
    double st[8] = {};
    int top = 0;
    uint16_t fpu_cw = 0x037Fu;
    uint16_t fpu_sw = 0; // C0..C3 and exception bits; TOP lives in `top`
    V128 xmm[8] = {};
    uint64_t mm[8] = {}; // MMX, apart from the x87 stack like the interpreter (EMMS is a no-op)
    uint32_t mxcsr = 0x1F80u;
    uint64_t icount = 0; // guest instructions run by lifted code (feeds the virtual clock)
    InterpHook interp = &MissingInterp;
    ImportHook import_call = &MissingImport;
    void* host = nullptr;
    uint64_t preempt_at = ~uint64_t{0}; // icount at which a loop back-edge calls preempt (never by default)
    PreemptHook preempt = &NoPreempt;
    // Lowest host stack address a lifted function may start at (0: no limit). Every guest CALL
    // between lifted functions is a host call: deep guest recursion (Sims2EP9 0xdb946b, all of
    // .text native with macky_recomp --static) would overflow the host stack. Below the guard the
    // call runs in the interpreter, which nests no host frame per guest call.
    uintptr_t host_stack_guard = 0;

    // ---- guest memory ----
    template <class T> T read(uint32_t a) const { T v; std::memcpy(&v, guest_mem + a, sizeof(T)); return v; }
    template <class T> void write(uint32_t a, T v) { std::memcpy(guest_mem + a, &v, sizeof(T)); }
    uint8_t read_u8(uint32_t a) const { return guest_mem[a]; }
    uint16_t read_u16(uint32_t a) const { return read<uint16_t>(a); }
    uint32_t read_u32(uint32_t a) const { return read<uint32_t>(a); }
    uint64_t read_u64(uint32_t a) const { return read<uint64_t>(a); }
    V128 read_v128(uint32_t a) const { return read<V128>(a); }
    float read_float(uint32_t a) const { return read<float>(a); }
    double read_f32(uint32_t a) const { return static_cast<double>(read<float>(a)); }
    double read_f64(uint32_t a) const { return read<double>(a); }
    void write_u8(uint32_t a, uint8_t v) { guest_mem[a] = v; }
    void write_u16(uint32_t a, uint16_t v) { write<uint16_t>(a, v); }
    void write_u32(uint32_t a, uint32_t v) { write<uint32_t>(a, v); }
    void write_u64(uint32_t a, uint64_t v) { write<uint64_t>(a, v); }
    void write_v128(uint32_t a, const V128& v) { write<V128>(a, v); }
    void write_float(uint32_t a, float v) { write<float>(a, v); }
    void write_f32(uint32_t a, double v) { write<float>(a, static_cast<float>(v)); }
    void write_f64(uint32_t a, double v) { write<double>(a, v); }

    double read_f80(uint32_t a) const {
        const uint64_t m = read<uint64_t>(a);
        const uint16_t se = read<uint16_t>(a + 8u);
        const int e = se & 0x7FFF;
        double v = 0.0;
        if (e == 0x7FFF) {
            v = (m << 1) ? std::numeric_limits<double>::quiet_NaN() : std::numeric_limits<double>::infinity();
        } else if (e != 0 || m != 0) {
            v = std::ldexp(static_cast<double>(m), e - 16383 - 63);
        }
        return (se & 0x8000) ? -v : v;
    }
    void write_f80(uint32_t a, double v) {
        uint64_t m = 0;
        uint16_t se = std::signbit(v) ? 0x8000 : 0;
        if (std::isnan(v)) {
            se = static_cast<uint16_t>(se | 0x7FFF);
            m = 0xC000000000000000ull;
        } else if (std::isinf(v)) {
            se = static_cast<uint16_t>(se | 0x7FFF);
            m = 0x8000000000000000ull;
        } else if (v != 0.0) {
            int e = 0;
            const double f = std::frexp(std::fabs(v), &e); // [0.5, 1)
            m = static_cast<uint64_t>(std::ldexp(f, 64));
            se = static_cast<uint16_t>(se | static_cast<uint16_t>(e - 1 + 16383));
        }
        write<uint64_t>(a, m);
        write<uint16_t>(a + 8u, se);
    }

    // ---- stack ----
    void push32(uint32_t v) { esp -= 4u; write<uint32_t>(esp, v); }
    uint32_t pop32() { const uint32_t v = read<uint32_t>(esp); esp += 4u; return v; }
    void push16(uint16_t v) { esp -= 2u; write<uint16_t>(esp, v); }
    uint16_t pop16() { const uint16_t v = read<uint16_t>(esp); esp += 2u; return v; }

    // ---- flags ----
    bool pf() const {
        uint8_t x = pf_byte;
        x = static_cast<uint8_t>(x ^ (x >> 4));
        x = static_cast<uint8_t>(x ^ (x >> 2));
        x = static_cast<uint8_t>(x ^ (x >> 1));
        return (x & 1u) == 0;
    }
    void set_pf(bool v) { pf_byte = v ? 0 : 1; }
    uint32_t get_eflags() const {
        return 0x202u | (cf ? 0x1u : 0u) | (pf() ? 0x4u : 0u) | (af ? 0x10u : 0u) | (zf ? 0x40u : 0u) |
               (sf ? 0x80u : 0u) | (df ? 0x400u : 0u) | (of ? 0x800u : 0u) | eflags_extra;
    }
    void set_eflags(uint32_t v) {
        cf = v & 0x1u; set_pf(v & 0x4u); af = v & 0x10u; zf = v & 0x40u;
        sf = v & 0x80u; df = v & 0x400u; of = v & 0x800u;
        eflags_extra = v & 0x240000u;
    }
    void lahf() {
        const uint32_t ah = (sf ? 0x80u : 0u) | (zf ? 0x40u : 0u) | (af ? 0x10u : 0u) | (pf() ? 0x4u : 0u) | 0x2u | (cf ? 0x1u : 0u);
        eax = (eax & 0xFFFF00FFu) | (ah << 8);
    }
    void sahf() {
        const uint32_t ah = (eax >> 8) & 0xFFu;
        sf = ah & 0x80u; zf = ah & 0x40u; af = ah & 0x10u; set_pf(ah & 0x4u); cf = ah & 0x1u;
    }

    template <class T> void set_szp(T r) {
        zf = r == 0;
        sf = ((r >> (bits_of<T>() - 1)) & 1) != 0;
        pf_byte = static_cast<uint8_t>(r);
    }
    template <class T> T alu_add(T a, T b, bool c = false) {
        const T r = static_cast<T>(a + b + static_cast<T>(c));
        cf = c ? (r <= a) : (r < a);
        of = (((~(a ^ b)) & (a ^ r)) >> (bits_of<T>() - 1)) & 1;
        af = ((a ^ b ^ r) >> 4) & 1;
        set_szp<T>(r);
        return r;
    }
    template <class T> T alu_sub(T a, T b, bool c = false) {
        const T r = static_cast<T>(a - b - static_cast<T>(c));
        cf = c ? (a <= b) : (a < b);
        of = (((a ^ b) & (a ^ r)) >> (bits_of<T>() - 1)) & 1;
        af = ((a ^ b ^ r) >> 4) & 1;
        set_szp<T>(r);
        return r;
    }
    template <class T> T alu_logic(T r) { cf = false; of = false; af = false; set_szp<T>(r); return r; }
    template <class T> T alu_and(T a, T b) { return alu_logic<T>(static_cast<T>(a & b)); }
    template <class T> T alu_or(T a, T b) { return alu_logic<T>(static_cast<T>(a | b)); }
    template <class T> T alu_xor(T a, T b) { return alu_logic<T>(static_cast<T>(a ^ b)); }
    template <class T> T alu_inc(T a) { const bool c = cf; const T r = alu_add<T>(a, 1); cf = c; return r; }
    template <class T> T alu_dec(T a) { const bool c = cf; const T r = alu_sub<T>(a, 1); cf = c; return r; }
    template <class T> T alu_neg(T a) { return alu_sub<T>(0, a); }

    // ---- shifts and rotates (count already masked by the caller's width rules) ----
    template <class T> T op_shl(T a, uint8_t n) {
        n &= 31u;
        if (!n) return a;
        constexpr int B = bits_of<T>();
        const uint64_t w = static_cast<uint64_t>(a) << n;
        const T r = static_cast<T>(w);
        cf = (w >> B) & 1u;
        of = (((r >> (B - 1)) & 1) != 0) != cf;
        af = false;
        set_szp<T>(r);
        return r;
    }
    template <class T> T op_shr(T a, uint8_t n) {
        n &= 31u;
        if (!n) return a;
        constexpr int B = bits_of<T>();
        const uint64_t v = a;
        cf = (v >> (n - 1)) & 1u;
        const T r = static_cast<T>(v >> n);
        of = ((a >> (B - 1)) & 1) != 0;
        af = false;
        set_szp<T>(r);
        return r;
    }
    template <class T> T op_sar(T a, uint8_t n) {
        n &= 31u;
        if (!n) return a;
        using S = typename std::make_signed<T>::type;
        const int64_t v = static_cast<S>(a);
        cf = (v >> (n - 1)) & 1;
        const T r = static_cast<T>(v >> n);
        of = false;
        af = false;
        set_szp<T>(r);
        return r;
    }
    template <class T> T op_rol(T a, uint8_t n) {
        n &= 31u;
        if (!n) return a;
        constexpr int B = bits_of<T>();
        const int k = n % B;
        const T r = k ? static_cast<T>((a << k) | (a >> (B - k))) : a;
        cf = r & 1u;
        of = (((r >> (B - 1)) & 1) != 0) != cf;
        return r;
    }
    template <class T> T op_ror(T a, uint8_t n) {
        n &= 31u;
        if (!n) return a;
        constexpr int B = bits_of<T>();
        const int k = n % B;
        const T r = k ? static_cast<T>((a >> k) | (a << (B - k))) : a;
        cf = ((r >> (B - 1)) & 1) != 0;
        of = cf != (((r >> (B - 2)) & 1) != 0);
        return r;
    }
    template <class T> T op_rcl(T a, uint8_t n) {
        constexpr int B = bits_of<T>();
        n = static_cast<uint8_t>((n & 31u) % (B + 1));
        if (!n) return a;
        T r = a;
        bool c = cf;
        for (uint8_t i = 0; i < n; ++i) {
            const bool out = ((r >> (B - 1)) & 1) != 0;
            r = static_cast<T>((r << 1) | (c ? 1 : 0));
            c = out;
        }
        cf = c;
        of = (((r >> (B - 1)) & 1) != 0) != cf;
        return r;
    }
    template <class T> T op_rcr(T a, uint8_t n) {
        constexpr int B = bits_of<T>();
        n = static_cast<uint8_t>((n & 31u) % (B + 1));
        if (!n) return a;
        of = (((a >> (B - 1)) & 1) != 0) != cf;
        T r = a;
        bool c = cf;
        for (uint8_t i = 0; i < n; ++i) {
            const bool out = (r & 1u) != 0;
            r = static_cast<T>((r >> 1) | (static_cast<T>(c ? 1 : 0) << (B - 1)));
            c = out;
        }
        cf = c;
        return r;
    }
    uint32_t op_shld(uint32_t a, uint32_t b, uint8_t n) {
        n &= 31u;
        if (!n) return a;
        const uint32_t r = (a << n) | (b >> (32 - n));
        cf = (a >> (32 - n)) & 1u;
        of = ((r ^ a) >> 31) & 1u;
        set_szp<uint32_t>(r);
        return r;
    }
    uint32_t op_shrd(uint32_t a, uint32_t b, uint8_t n) {
        n &= 31u;
        if (!n) return a;
        const uint32_t r = (a >> n) | (b << (32 - n));
        cf = (a >> (n - 1)) & 1u;
        of = ((r ^ a) >> 31) & 1u;
        set_szp<uint32_t>(r);
        return r;
    }

    // ---- multiply / divide (div* return false on #DE: the caller hands the insn to the interpreter) ----
    void mul8(uint8_t b) {
        const uint32_t p = static_cast<uint32_t>(static_cast<uint8_t>(eax)) * b;
        eax = (eax & 0xFFFF0000u) | (p & 0xFFFFu);
        cf = of = (p >> 8) != 0;
    }
    void mul16(uint16_t b) {
        const uint32_t p = static_cast<uint32_t>(static_cast<uint16_t>(eax)) * b;
        eax = (eax & 0xFFFF0000u) | (p & 0xFFFFu);
        edx = (edx & 0xFFFF0000u) | (p >> 16);
        cf = of = (p >> 16) != 0;
    }
    void mul32(uint32_t b) {
        const uint64_t p = static_cast<uint64_t>(eax) * b;
        eax = static_cast<uint32_t>(p);
        edx = static_cast<uint32_t>(p >> 32);
        cf = of = edx != 0;
    }
    void imul8(uint8_t b) {
        const int32_t p = static_cast<int32_t>(static_cast<int8_t>(eax)) * static_cast<int8_t>(b);
        eax = (eax & 0xFFFF0000u) | (static_cast<uint32_t>(p) & 0xFFFFu);
        cf = of = p != static_cast<int8_t>(p);
    }
    void imul16(uint16_t b) {
        const int32_t p = static_cast<int32_t>(static_cast<int16_t>(eax)) * static_cast<int16_t>(b);
        eax = (eax & 0xFFFF0000u) | (static_cast<uint32_t>(p) & 0xFFFFu);
        edx = (edx & 0xFFFF0000u) | (static_cast<uint32_t>(p) >> 16);
        cf = of = p != static_cast<int16_t>(p);
    }
    void imul32(uint32_t b) {
        const int64_t p = static_cast<int64_t>(static_cast<int32_t>(eax)) * static_cast<int32_t>(b);
        eax = static_cast<uint32_t>(p);
        edx = static_cast<uint32_t>(static_cast<uint64_t>(p) >> 32);
        cf = of = p != static_cast<int32_t>(p);
    }
    template <class T> T imul_trunc(T a, T b) {
        using S = typename std::make_signed<T>::type;
        const int64_t p = static_cast<int64_t>(static_cast<S>(a)) * static_cast<int64_t>(static_cast<S>(b));
        cf = of = p != static_cast<int64_t>(static_cast<S>(p));
        return static_cast<T>(p);
    }
    bool div8(uint8_t d) {
        if (!d) return false;
        const uint32_t n = static_cast<uint16_t>(eax);
        const uint32_t q = n / d;
        if (q > 0xFFu) return false;
        eax = (eax & 0xFFFF0000u) | ((n % d) << 8) | q;
        return true;
    }
    bool div16(uint16_t d) {
        if (!d) return false;
        const uint32_t n = (static_cast<uint32_t>(static_cast<uint16_t>(edx)) << 16) | static_cast<uint16_t>(eax);
        const uint32_t q = n / d;
        if (q > 0xFFFFu) return false;
        eax = (eax & 0xFFFF0000u) | q;
        edx = (edx & 0xFFFF0000u) | (n % d);
        return true;
    }
    bool div32(uint32_t d) {
        if (!d) return false;
        const uint64_t n = (static_cast<uint64_t>(edx) << 32) | eax;
        const uint64_t q = n / d;
        if (q > 0xFFFFFFFFull) return false;
        eax = static_cast<uint32_t>(q);
        edx = static_cast<uint32_t>(n % d);
        return true;
    }
    bool idiv8(uint8_t d) {
        const int32_t dv = static_cast<int8_t>(d);
        if (!dv) return false;
        const int32_t n = static_cast<int16_t>(eax);
        const int32_t q = n / dv;
        if (q < -128 || q > 127) return false;
        const int32_t r = n % dv;
        eax = (eax & 0xFFFF0000u) | ((static_cast<uint32_t>(r) & 0xFFu) << 8) | (static_cast<uint32_t>(q) & 0xFFu);
        return true;
    }
    bool idiv16(uint16_t d) {
        const int32_t dv = static_cast<int16_t>(d);
        if (!dv) return false;
        const int32_t n = static_cast<int32_t>((static_cast<uint32_t>(static_cast<uint16_t>(edx)) << 16) | static_cast<uint16_t>(eax));
        if (n == std::numeric_limits<int32_t>::min() && dv == -1) return false;
        const int32_t q = n / dv;
        if (q < -32768 || q > 32767) return false;
        const int32_t r = n % dv;
        eax = (eax & 0xFFFF0000u) | (static_cast<uint32_t>(q) & 0xFFFFu);
        edx = (edx & 0xFFFF0000u) | (static_cast<uint32_t>(r) & 0xFFFFu);
        return true;
    }
    bool idiv32(uint32_t d) {
        const int64_t dv = static_cast<int32_t>(d);
        if (!dv) return false;
        const int64_t n = static_cast<int64_t>((static_cast<uint64_t>(edx) << 32) | eax);
        if (n == std::numeric_limits<int64_t>::min() && dv == -1) return false;
        const int64_t q = n / dv;
        if (q < std::numeric_limits<int32_t>::min() || q > std::numeric_limits<int32_t>::max()) return false;
        eax = static_cast<uint32_t>(q);
        edx = static_cast<uint32_t>(n % dv);
        return true;
    }

    // ---- string instructions (rep: 0 none, 1 rep/repe, 2 repne) ----
    template <class T> void set_acc(T v) {
        if (sizeof(T) == 4) eax = static_cast<uint32_t>(v);
        else if (sizeof(T) == 2) eax = (eax & 0xFFFF0000u) | static_cast<uint32_t>(v);
        else eax = (eax & 0xFFFFFF00u) | static_cast<uint32_t>(v);
    }
    uint32_t str_step(uint32_t size) const { return df ? 0u - size : size; }
    template <class T> void str_movs(bool rep) {
        const uint32_t step = str_step(sizeof(T));
        if (!rep) { write<T>(edi, read<T>(esi)); esi += step; edi += step; return; }
        if (!df && ecx) {
            const uint64_t bytes = static_cast<uint64_t>(ecx) * sizeof(T);
            const uint64_t s0 = esi, d0 = edi;
            if (s0 + bytes <= 0x100000000ull && d0 + bytes <= 0x100000000ull && (d0 + bytes <= s0 || s0 + bytes <= d0)) {
                std::memcpy(guest_mem + edi, guest_mem + esi, static_cast<size_t>(bytes));
                esi += static_cast<uint32_t>(bytes); edi += static_cast<uint32_t>(bytes); ecx = 0;
                return;
            }
        }
        while (ecx) { write<T>(edi, read<T>(esi)); esi += step; edi += step; --ecx; }
    }
    template <class T> void str_stos(bool rep) {
        const uint32_t step = str_step(sizeof(T));
        const T v = static_cast<T>(eax);
        if (!rep) { write<T>(edi, v); edi += step; return; }
        if (sizeof(T) == 1 && !df && ecx && static_cast<uint64_t>(edi) + ecx <= 0x100000000ull) {
            std::memset(guest_mem + edi, static_cast<int>(v), ecx);
            edi += ecx; ecx = 0;
            return;
        }
        while (ecx) { write<T>(edi, v); edi += step; --ecx; }
    }
    template <class T> void str_lods(bool rep) {
        const uint32_t step = str_step(sizeof(T));
        if (!rep) { set_acc<T>(read<T>(esi)); esi += step; return; }
        while (ecx) { set_acc<T>(read<T>(esi)); esi += step; --ecx; }
    }
    template <class T> void str_cmps(int rep) {
        const uint32_t step = str_step(sizeof(T));
        if (!rep) { (void)alu_sub<T>(read<T>(esi), read<T>(edi)); esi += step; edi += step; return; }
        while (ecx) {
            (void)alu_sub<T>(read<T>(esi), read<T>(edi)); esi += step; edi += step; --ecx;
            if (rep == 1 ? !zf : zf) break;
        }
    }
    template <class T> void str_scas(int rep) {
        const uint32_t step = str_step(sizeof(T));
        if (!rep) { (void)alu_sub<T>(static_cast<T>(eax), read<T>(edi)); edi += step; return; }
        while (ecx) {
            (void)alu_sub<T>(static_cast<T>(eax), read<T>(edi)); edi += step; --ecx;
            if (rep == 1 ? !zf : zf) break;
        }
    }

    // ---- x87 (64-bit doubles, like the hybrid interpreter) ----
    double& st_ref(int i) { return st[(top + i) & 7]; }
    void fpu_push(double v) { top = (top - 1) & 7; st[top] = v; }
    double fpu_pop() { const double v = st[top]; top = (top + 1) & 7; return v; }
    uint16_t fpu_status() const { return static_cast<uint16_t>((fpu_sw & ~0x3800u) | ((static_cast<unsigned>(top) & 7u) << 11)); }
    void set_cc(bool c3, bool c2, bool c0) {
        fpu_sw = static_cast<uint16_t>((fpu_sw & ~0x4500u) | (c3 ? 0x4000u : 0u) | (c2 ? 0x400u : 0u) | (c0 ? 0x100u : 0u));
    }
    void fcom(double a, double b) {
        if (a != a || b != b) set_cc(true, true, true);
        else if (a < b) set_cc(false, false, true);
        else if (a == b) set_cc(true, false, false);
        else set_cc(false, false, false);
    }
    void fcomi(double a, double b) { // FCOMI / FUCOMI / UCOMISS / COMISD
        of = sf = af = false;
        if (a != a || b != b) { zf = true; set_pf(true); cf = true; }
        else if (a < b) { zf = false; set_pf(false); cf = true; }
        else if (a == b) { zf = true; set_pf(false); cf = false; }
        else { zf = false; set_pf(false); cf = false; }
    }
    static double round_rc(double v, unsigned rc) {
        switch (rc & 3u) {
            case 0: return std::nearbyint(v);
            case 1: return std::floor(v);
            case 2: return std::ceil(v);
            default: return std::trunc(v);
        }
    }
    double fpu_rnd(double v) const { return round_rc(v, fpu_cw >> 10); }
    template <class I> static I to_int_indefinite(double r) {
        const double lim = std::ldexp(1.0, bits_of<I>() - 1);
        if (!(r >= -lim && r < lim)) return std::numeric_limits<I>::min();
        return static_cast<I>(r);
    }
    template <class I> I fpu_to_int(double v, bool truncate) const {
        return to_int_indefinite<I>(truncate ? std::trunc(v) : fpu_rnd(v));
    }
    void fxam() {
        const double v = st_ref(0);
        if (std::isnan(v)) set_cc(false, false, true);
        else if (std::isinf(v)) set_cc(false, true, true);
        else if (v == 0.0) set_cc(true, false, false);
        else if (std::fpclassify(v) == FP_SUBNORMAL) set_cc(true, true, false);
        else set_cc(false, true, false);
        fpu_sw = static_cast<uint16_t>((fpu_sw & ~0x200u) | (std::signbit(v) ? 0x200u : 0u));
    }
    void fprem(bool ieee) {
        const double a = st_ref(0), b = st_ref(1);
        const double q = ieee ? std::nearbyint(a / b) : std::trunc(a / b);
        st_ref(0) = ieee ? std::remainder(a, b) : std::fmod(a, b);
        const double qm = std::fmod(std::fabs(q), 8.0);
        const unsigned qi = (qm == qm) ? static_cast<unsigned>(qm) : 0u;
        set_cc((qi >> 1) & 1u, false, (qi >> 2) & 1u);
        fpu_sw = static_cast<uint16_t>((fpu_sw & ~0x200u) | ((qi & 1u) ? 0x200u : 0u));
    }
    void fscale() {
        double e = std::trunc(st_ref(1));
        if (e > 100000.0) e = 100000.0;
        if (e < -100000.0) e = -100000.0;
        st_ref(0) = std::ldexp(st_ref(0), static_cast<int>(e));
    }
    void fninit() { fpu_cw = 0x037Fu; fpu_sw = 0; top = 0; }
    void fnclex() { fpu_sw = static_cast<uint16_t>(fpu_sw & 0x7F00u); }

    // ---- SSE / SSE2 ----
    float xf(int x, int l) const { return v_f32(xmm[x], l); }
    double xd(int x, int l) const { return v_f64(xmm[x], l); }
    uint32_t xu(int x, int l) const { return v_u32(xmm[x], l); }
    uint64_t xq(int x, int l) const { return v_u64(xmm[x], l); }
    void set_xf(int x, int l, float v) { v_set_f32(xmm[x], l, v); }
    void set_xd(int x, int l, double v) { v_set_f64(xmm[x], l, v); }
    void set_xu(int x, int l, uint32_t v) { v_set_u32(xmm[x], l, v); }
    void set_xq(int x, int l, uint64_t v) { v_set_u64(xmm[x], l, v); }
    void sse_ps(int d, V128 b, FOp op) { for (int l = 0; l < 4; ++l) set_xf(d, l, fop<float>(op, xf(d, l), v_f32(b, l))); }
    void sse_pd(int d, V128 b, FOp op) { for (int l = 0; l < 2; ++l) set_xd(d, l, fop<double>(op, xd(d, l), v_f64(b, l))); }
    void sse_ss(int d, float b, FOp op) { set_xf(d, 0, fop<float>(op, xf(d, 0), b)); }
    void sse_sd(int d, double b, FOp op) { set_xd(d, 0, fop<double>(op, xd(d, 0), b)); }
    void sse_logic(int d, V128 b, int kind) { // 0 and, 1 andn, 2 or, 3 xor
        for (int i = 0; i < 16; ++i) {
            const uint8_t a = xmm[d].b[i], v = b.b[i];
            xmm[d].b[i] = static_cast<uint8_t>(kind == 0 ? (a & v) : kind == 1 ? (~a & v) : kind == 2 ? (a | v) : (a ^ v));
        }
    }
    void sse_int(int d, V128 b, int kind) { // 0 paddd, 1 psubd, 2 paddq, 3 psubq
        if (kind < 2) {
            for (int l = 0; l < 4; ++l) set_xu(d, l, kind == 0 ? xu(d, l) + v_u32(b, l) : xu(d, l) - v_u32(b, l));
        } else {
            for (int l = 0; l < 2; ++l) set_xq(d, l, kind == 2 ? xq(d, l) + v_u64(b, l) : xq(d, l) - v_u64(b, l));
        }
    }
    void sse_cmpps(int d, V128 b, int pred) { for (int l = 0; l < 4; ++l) set_xu(d, l, fcmp_pred<float>(xf(d, l), v_f32(b, l), pred) ? 0xFFFFFFFFu : 0u); }
    void sse_cmppd(int d, V128 b, int pred) { for (int l = 0; l < 2; ++l) set_xq(d, l, fcmp_pred<double>(xd(d, l), v_f64(b, l), pred) ? ~0ull : 0ull); }
    void sse_cmpss(int d, float b, int pred) { set_xu(d, 0, fcmp_pred<float>(xf(d, 0), b, pred) ? 0xFFFFFFFFu : 0u); }
    void sse_cmpsd(int d, double b, int pred) { set_xq(d, 0, fcmp_pred<double>(xd(d, 0), b, pred) ? ~0ull : 0ull); }
    double mx_rnd(double v) const { return round_rc(v, mxcsr >> 13); }
    int32_t cvt_i32(double v, bool truncate) const { return to_int_indefinite<int32_t>(truncate ? std::trunc(v) : mx_rnd(v)); }
    void sse_cvt_dq_ps(int d, V128 b, int kind) { // 0 cvtdq2ps, 1 cvtps2dq, 2 cvttps2dq
        for (int l = 0; l < 4; ++l) {
            if (kind == 0) set_xf(d, l, static_cast<float>(static_cast<int32_t>(v_u32(b, l))));
            else set_xu(d, l, static_cast<uint32_t>(cvt_i32(v_f32(b, l), kind == 2)));
        }
    }
    void pshufd(int d, V128 b, uint8_t imm) { for (int l = 0; l < 4; ++l) set_xu(d, l, v_u32(b, (imm >> (2 * l)) & 3)); }
    void shufps(int d, V128 b, uint8_t imm) {
        const V128 a = xmm[d];
        set_xu(d, 0, v_u32(a, imm & 3)); set_xu(d, 1, v_u32(a, (imm >> 2) & 3));
        set_xu(d, 2, v_u32(b, (imm >> 4) & 3)); set_xu(d, 3, v_u32(b, (imm >> 6) & 3));
    }
    void shufpd(int d, V128 b, uint8_t imm) {
        const V128 a = xmm[d];
        set_xq(d, 0, v_u64(a, imm & 1)); set_xq(d, 1, v_u64(b, (imm >> 1) & 1));
    }
    void unpck(int d, V128 b, int kind) { // 0 unpcklps, 1 unpckhps, 2 unpcklpd, 3 unpckhpd
        const V128 a = xmm[d];
        if (kind == 0) { set_xu(d, 0, v_u32(a, 0)); set_xu(d, 1, v_u32(b, 0)); set_xu(d, 2, v_u32(a, 1)); set_xu(d, 3, v_u32(b, 1)); }
        else if (kind == 1) { set_xu(d, 0, v_u32(a, 2)); set_xu(d, 1, v_u32(b, 2)); set_xu(d, 2, v_u32(a, 3)); set_xu(d, 3, v_u32(b, 3)); }
        else if (kind == 2) { set_xq(d, 1, v_u64(b, 0)); }
        else { set_xq(d, 0, v_u64(a, 1)); set_xq(d, 1, v_u64(b, 1)); }
    }
};

} // namespace macky_lifted

#endif // MACKY_LIFTED_RUNTIME_PRELUDE
)MACKY_PRELUDE";
}

namespace {

// Emitted right after RuntimePrelude() in lifted sources only. Not part of ModuleAbiVersion():
// X86State and the host <-> module interface do not change, only how a lifted body uses them.
// Every lifted function keeps eax..edi and the guest base in locals (ARM64 registers). Guest
// stores go through `mem`, which clang cannot prove distinct from X86State, so registers kept in
// `s` were spilled and reloaded around every store; locals whose address never escapes cannot
// alias guest memory. `s` stays authoritative at every boundary: MACKY_LX_SAVE before control
// leaves the body (another lifted function, lifted_dispatch, s.interp, s.import_call, return)
// and MACKY_LX_LOAD after it when the body continues.
const char* LocalPrelude() {
    return R"MACKY_LOCAL(#ifndef MACKY_LIFTED_LOCAL_REGS
#define MACKY_LIFTED_LOCAL_REGS
#define MACKY_LX_ENTER \
    uint8_t* const mem = s.guest_mem; \
    uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx, ebx = s.ebx, esp = s.esp, ebp = s.ebp, esi = s.esi, edi = s.edi; \
    const uint32_t frame_esp = esp; \
    (void)mem; (void)frame_esp; (void)eax; (void)ecx; (void)edx; (void)ebx; (void)ebp; (void)esi; (void)edi
#define MACKY_LX_SAVE do { s.eax = eax; s.ecx = ecx; s.edx = edx; s.ebx = ebx; s.esp = esp; s.ebp = ebp; s.esi = esi; s.edi = edi; } while (0)
#define MACKY_LX_LOAD do { eax = s.eax; ecx = s.ecx; edx = s.edx; ebx = s.ebx; esp = s.esp; ebp = s.ebp; esi = s.esi; edi = s.edi; } while (0)
// Before every backward jump (a loop): a time slice the host can take, as a timer interrupt would
// on Windows (preempt_at stays at its maximum when the host does not slice).
#define MACKY_LX_PREEMPT do { if (__builtin_expect(s.icount >= s.preempt_at, 0)) { MACKY_LX_SAVE; s.preempt(s); MACKY_LX_LOAD; } } while (0)
#define MACKY_LX_INLINE inline __attribute__((always_inline))
namespace macky_lifted {
namespace lx { // the X86State members of the same name, on the local guest base / esp
template <class T> MACKY_LX_INLINE T ld(const uint8_t* m, uint32_t a) { T v; std::memcpy(&v, m + a, sizeof(T)); return v; }
template <class T> MACKY_LX_INLINE void st(uint8_t* m, uint32_t a, T v) { std::memcpy(m + a, &v, sizeof(T)); }
MACKY_LX_INLINE uint8_t read_u8(const uint8_t* m, uint32_t a) { return m[a]; }
MACKY_LX_INLINE uint16_t read_u16(const uint8_t* m, uint32_t a) { return ld<uint16_t>(m, a); }
MACKY_LX_INLINE uint32_t read_u32(const uint8_t* m, uint32_t a) { return ld<uint32_t>(m, a); }
MACKY_LX_INLINE uint64_t read_u64(const uint8_t* m, uint32_t a) { return ld<uint64_t>(m, a); }
MACKY_LX_INLINE V128 read_v128(const uint8_t* m, uint32_t a) { return ld<V128>(m, a); }
MACKY_LX_INLINE float read_float(const uint8_t* m, uint32_t a) { return ld<float>(m, a); }
MACKY_LX_INLINE double read_f32(const uint8_t* m, uint32_t a) { return static_cast<double>(ld<float>(m, a)); }
MACKY_LX_INLINE double read_f64(const uint8_t* m, uint32_t a) { return ld<double>(m, a); }
MACKY_LX_INLINE void write_u8(uint8_t* m, uint32_t a, uint8_t v) { m[a] = v; }
MACKY_LX_INLINE void write_u16(uint8_t* m, uint32_t a, uint16_t v) { st<uint16_t>(m, a, v); }
MACKY_LX_INLINE void write_u32(uint8_t* m, uint32_t a, uint32_t v) { st<uint32_t>(m, a, v); }
MACKY_LX_INLINE void write_u64(uint8_t* m, uint32_t a, uint64_t v) { st<uint64_t>(m, a, v); }
MACKY_LX_INLINE void write_v128(uint8_t* m, uint32_t a, const V128& v) { st<V128>(m, a, v); }
MACKY_LX_INLINE void write_f32(uint8_t* m, uint32_t a, double v) { st<float>(m, a, static_cast<float>(v)); }
MACKY_LX_INLINE void write_f64(uint8_t* m, uint32_t a, double v) { st<double>(m, a, v); }
MACKY_LX_INLINE void push32(uint8_t* m, uint32_t& esp, uint32_t v) { esp -= 4u; st<uint32_t>(m, esp, v); }
MACKY_LX_INLINE uint32_t pop32(const uint8_t* m, uint32_t& esp) { const uint32_t v = ld<uint32_t>(m, esp); esp += 4u; return v; }
MACKY_LX_INLINE void push16(uint8_t* m, uint32_t& esp, uint16_t v) { esp -= 2u; st<uint16_t>(m, esp, v); }
MACKY_LX_INLINE uint16_t pop16(const uint8_t* m, uint32_t& esp) { const uint16_t v = ld<uint16_t>(m, esp); esp += 2u; return v; }
// runs = {va, len, ...} (n pairs); bytes = their expected contents back to back.
MACKY_LX_INLINE bool code_matches(const uint8_t* m, const uint32_t* runs, uint32_t n, const uint8_t* bytes) {
    for (uint32_t i = 0; i < n; ++i) {
        if (std::memcmp(m + runs[2 * i], bytes, runs[2 * i + 1]) != 0) return false;
        bytes += runs[2 * i + 1];
    }
    return true;
}
} // namespace lx
} // namespace macky_lifted
using namespace macky_lifted::lx;
#endif // MACKY_LIFTED_LOCAL_REGS
)MACKY_LOCAL";
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Decoder: one x86 instruction -> C++ statements + control-flow facts
// ---------------------------------------------------------------------------------------------

namespace {

std::string H(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08xu", v);
    return buf;
}

std::string Hex2(uint32_t v) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02x", v & 0xFFu);
    return buf;
}

std::string LabelName(uint32_t va) { return "label_" + HexVa(va); }
std::string SubName(uint32_t va) { // sub_XXXXXXXX, as the header contract names them
    char buf[16];
    std::snprintf(buf, sizeof(buf), "sub_%08x", va);
    return buf;
}
std::string N(int v) { return std::to_string(v); }

const char* RegName(uint8_t idx) {
    static constexpr const char* kRegs[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    return kRegs[idx & 7u];
}

// A guest GPR inside a lifted body: the local of LocalPrelude()'s MACKY_LX_ENTER, not s.<reg>.
std::string StateReg(uint8_t idx) { return RegName(idx); }

// Runs `call` (an X86State member reading/writing these GPRs) with s.<reg> in sync for just them.
std::string WithRegs(std::initializer_list<uint8_t> regs, const std::string& call) {
    std::string in, out;
    for (uint8_t r : regs) {
        in += std::string("s.") + RegName(r) + " = " + RegName(r) + "; ";
        out += std::string(" ") + RegName(r) + " = s." + RegName(r) + ";";
    }
    return "{ " + in + call + out + " }";
}

std::string Push(int w, const std::string& v) { return "push" + std::to_string(w) + "(mem, esp, " + v + ");"; }
std::string Pop(int w) { return "pop" + std::to_string(w) + "(mem, esp)"; }

const char* TypeOf(int w) { return w == 8 ? "uint8_t" : w == 16 ? "uint16_t" : "uint32_t"; }
const char* STypeOf(int w) { return w == 8 ? "int8_t" : w == 16 ? "int16_t" : "int32_t"; }
std::string Sfx(int w) { return std::to_string(w); }

std::string RegRead(int w, uint8_t r) {
    if (w == 32) return StateReg(r);
    if (w == 16) return "static_cast<uint16_t>(" + StateReg(r) + ")";
    if (r < 4) return "static_cast<uint8_t>(" + StateReg(r) + ")";
    return "static_cast<uint8_t>(" + StateReg(static_cast<uint8_t>(r - 4)) + " >> 8)";
}

std::string RegWrite(int w, uint8_t r, const std::string& v) {
    if (w == 32) return StateReg(r) + " = " + v + ";";
    if (w == 16) {
        const std::string R = StateReg(r);
        return R + " = (" + R + " & 0xFFFF0000u) | static_cast<uint16_t>(" + v + ");";
    }
    if (r < 4) {
        const std::string R = StateReg(r);
        return R + " = (" + R + " & 0xFFFFFF00u) | static_cast<uint8_t>(" + v + ");";
    }
    const std::string R = StateReg(static_cast<uint8_t>(r - 4));
    return R + " = (" + R + " & 0xFFFF00FFu) | (static_cast<uint32_t>(static_cast<uint8_t>(" + v + ")) << 8);";
}

std::string MemRead(int w, const std::string& ea) { return "read_u" + Sfx(w) + "(mem, " + ea + ")"; }
std::string MemWrite(int w, const std::string& ea, const std::string& v) {
    return "write_u" + Sfx(w) + "(mem, " + ea + ", " + v + ");";
}

std::string ImmW(int w, uint32_t v) {
    if (w == 32) return H(v);
    const uint32_t mask = w == 8 ? 0xFFu : 0xFFFFu;
    return std::string("static_cast<") + TypeOf(w) + ">(" + H(v & mask) + ")";
}

const char* CondExpr(uint8_t cc) {
    static constexpr const char* kCond[16] = {
        "s.of", "!s.of", "s.cf", "!s.cf", "s.zf", "!s.zf", "(s.cf || s.zf)", "(!s.cf && !s.zf)",
        "s.sf", "!s.sf", "s.pf()", "!s.pf()", "(s.sf != s.of)", "(s.sf == s.of)",
        "(s.zf || (s.sf != s.of))", "(!s.zf && (s.sf == s.of))"};
    return kCond[cc & 0x0Fu];
}

std::string EscapeLiteral(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c == '\\' || c == '"') out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) continue;
        out += c;
    }
    return out;
}

/** Imports with a native macky:: binding (stdcall; pop the arguments, no return address). */
std::string NativeImportCode(const PeImport& imp) {
    if (imp.function_name == "CreateFileA") {
        return "{ uint32_t a0 = pop32(mem, esp), a1 = pop32(mem, esp), a2 = pop32(mem, esp), a3 = pop32(mem, esp), a4 = pop32(mem, esp), a5 = pop32(mem, esp), a6 = pop32(mem, esp); "
               "(void)a3; (void)a6; "
               "macky::HANDLE h = macky::CreateFileA(reinterpret_cast<const char*>(mem + a0), a1, a2, nullptr, a4, a5, nullptr); "
               "eax = macky::RegisterGuestHandle(h); }";
    }
    if (imp.function_name == "ReadFile") {
        return "{ uint32_t a0 = pop32(mem, esp), a1 = pop32(mem, esp), a2 = pop32(mem, esp), a3 = pop32(mem, esp), a4 = pop32(mem, esp); "
               "(void)a4; macky::DWORD br = 0; "
               "eax = static_cast<uint32_t>(macky::ReadFile(macky::LookupGuestHandle(a0), mem + a1, a2, &br, nullptr)); "
               "if (a3) std::memcpy(mem + a3, &br, 4); }";
    }
    if (imp.function_name == "CloseHandle") {
        return "{ uint32_t a0 = pop32(mem, esp); eax = static_cast<uint32_t>(macky::CloseGuestHandle(a0)); }";
    }
    return {};
}

enum class Flow : uint8_t { Next, Call, Jump, CondJump, IndirectJump, Return, ImportJump };
enum class CallKind : uint8_t { None, Direct, Indirect, Import };

struct Insn {
    uint32_t va = 0;
    uint32_t len = 0;
    Flow flow = Flow::Next;
    CallKind call = CallKind::None;
    std::string code;        // statements run before the control transfer (or the whole insn)
    std::string cond;        // CondJump
    std::string target_expr; // indirect call / jump target
    uint32_t target = 0;     // Jump / CondJump / direct call
    uint16_t ret_imm = 0;
    uint32_t iat_va = 0;
    std::string import_name; // "DLL!Function"
    std::string native;      // native binding for an import (empty: import hook)
    bool tail = false;       // Jump / CondJump target is another function's entry
    // Fused push/transfer (FusePushTransfer) and call-like RETs: where control goes back after
    // the callee returns (0: a plain call, va + len), the instruction whose coverage edges name
    // the indirect targets (0: va) and the guest instructions beyond the first this one stands for.
    uint32_t call_ret = 0;
    uint32_t edge_site = 0;
    uint32_t extra_steps = 0;
    std::vector<uint32_t> local_targets; // IndirectJump: observed targets inside the function
    std::vector<uint32_t> tail_targets;  // IndirectJump: observed targets that are function entries
    X86FallbackReason fallback = X86FallbackReason::None;
    std::string opcode_key;
};

struct Modrm {
    uint8_t mod = 0, reg = 0, rm = 0;
    uint32_t len = 0;    // modrm + sib + displacement bytes
    std::string addr;    // effective address including the segment base (mod != 3)
    std::string lea;     // effective address without segment base
    bool absolute = false; // [disp32]
    uint32_t disp = 0;
    bool IsReg() const { return mod == 3; }
};

std::string EaDecl(const Modrm& m) { return m.IsReg() ? std::string() : "const uint32_t ea = " + m.addr + "; "; }
std::string RmRead(const Modrm& m, int w) { return m.IsReg() ? RegRead(w, m.rm) : MemRead(w, "ea"); }
std::string RmWrite(const Modrm& m, int w, const std::string& v) {
    return m.IsReg() ? RegWrite(w, m.rm, v) : MemWrite(w, "ea", v);
}

std::string AluCall(int alu, int w, const std::string& a, const std::string& b) {
    const std::string T = TypeOf(w);
    switch (alu & 7) {
        case 0: return "s.alu_add<" + T + ">(" + a + ", " + b + ")";
        case 1: return "s.alu_or<" + T + ">(" + a + ", " + b + ")";
        case 2: return "s.alu_add<" + T + ">(" + a + ", " + b + ", s.cf)";
        case 3: return "s.alu_sub<" + T + ">(" + a + ", " + b + ", s.cf)";
        case 4: return "s.alu_and<" + T + ">(" + a + ", " + b + ")";
        case 6: return "s.alu_xor<" + T + ">(" + a + ", " + b + ")";
        default: return "s.alu_sub<" + T + ">(" + a + ", " + b + ")"; // sub, cmp
    }
}

/** dst <- dst op src; `write_r` stores the local `r`. cmp (7) only sets flags. */
std::string AluCode(int alu, int w, const std::string& pre, const std::string& dst, const std::string& src,
                    const std::string& write_r) {
    if ((alu & 7) == 7) return "{ " + pre + "(void)" + AluCall(alu, w, dst, src) + "; }";
    return "{ " + pre + "const " + TypeOf(w) + " r = " + AluCall(alu, w, dst, src) + "; " + write_r + " }";
}

std::string FArith(int r, const std::string& dst, const std::string& src) {
    switch (r & 7) {
        case 0: return dst + " += " + src + ";";
        case 1: return dst + " *= " + src + ";";
        case 2: return "s.fcom(" + dst + ", " + src + ");";
        case 3: return "s.fcom(" + dst + ", " + src + "); (void)s.fpu_pop();";
        case 4: return dst + " -= " + src + ";";
        case 5: return dst + " = " + src + " - " + dst + ";";
        case 6: return dst + " /= " + src + ";";
        default: return dst + " = " + src + " / " + dst + ";";
    }
}

std::string St(int i) { return "s.st_ref(" + N(i) + ")"; }

class Decoder {
public:
    Decoder(const PeImage& pe, uint32_t va) : pe_(pe), va_(va) { in_.va = va; }

    Insn Run() {
        uint8_t b = 0;
        for (;;) {
            if (!Byte(pfx_, b)) return Fail();
            bool is_prefix = true;
            switch (b) {
                case 0x66: p66_ = true; break;
                case 0x67: p67_ = true; break;
                case 0xF2: pF2_ = true; break;
                case 0xF3: pF3_ = true; break;
                case 0xF0: break; // LOCK: guest threads are cooperative slices on one host thread
                case 0x2E: case 0x36: case 0x3E: case 0x26: break; // flat segments
                case 0x64: fs_ = true; break;
                case 0x65: gs_ = true; break;
                default: is_prefix = false; break;
            }
            if (!is_prefix) break;
            if (++pfx_ >= 15) return Fail();
        }
        op_ = b;
        bool ok = false;
        if (!gs_ && !p67_) {
            if (op_ == 0x0F) {
                two_ = true;
                ok = Byte(pfx_ + 1, op2_) && TwoByte();
            } else {
                ok = OneByte();
            }
        }
        if (!ok) return Fail();
        return in_;
    }

private:
    bool Byte(uint32_t off, uint8_t& v) {
        const uint8_t* p = pe_.DataAtVa(va_ + off, 1);
        if (!p) {
            truncated_ = true;
            return false;
        }
        v = *p;
        return true;
    }

    bool Imm(uint32_t off, uint32_t size, uint32_t& v) {
        v = 0;
        for (uint32_t i = 0; i < size; ++i) {
            uint8_t b = 0;
            if (!Byte(off + i, b)) return false;
            v |= static_cast<uint32_t>(b) << (8 * i);
        }
        return true;
    }

    bool ImmS8(uint32_t off, uint32_t& v) {
        if (!Imm(off, 1, v)) return false;
        v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(v)));
        return true;
    }

    Insn Fail() {
        Insn out;
        out.va = va_;
        if (truncated_) {
            out.fallback = X86FallbackReason::OutsideImage;
            out.opcode_key = "truncated";
        } else {
            out.fallback = interp_only_ ? X86FallbackReason::InterpreterOnly : X86FallbackReason::Unsupported;
            out.opcode_key = Key();
        }
        return out;
    }

    std::string Key() const {
        std::string k;
        if (gs_) k += "65 ";
        if (p67_) k += "67 ";
        if (p66_) k += "66 ";
        if (pF2_) k += "f2 ";
        if (pF3_) k += "f3 ";
        k += Hex2(op_);
        if (two_) k += " " + Hex2(op2_);
        if (group_ >= 0) k += " /" + N(group_);
        return k;
    }

    bool InterpOnly() {
        interp_only_ = true;
        return false;
    }

    int W() const { return p66_ ? 16 : 32; }

    bool Finish(uint32_t len, std::string code) {
        in_.len = len;
        in_.code = std::move(code);
        return true;
    }

    std::string Bail() const { return "{ MACKY_LX_SAVE; s.interp(s, " + H(va_) + ", frame_esp); return; }"; }

    bool DecodeModrm(uint32_t off, Modrm& m) {
        uint8_t modrm = 0;
        if (!Byte(off, modrm)) return false;
        m.mod = (modrm >> 6) & 3u;
        m.reg = (modrm >> 3) & 7u;
        m.rm = modrm & 7u;
        if (m.mod == 3u) {
            m.len = 1;
            return true;
        }
        uint32_t bytes = 1;
        std::string expr;
        if (m.rm == 4u) {
            uint8_t sib = 0;
            if (!Byte(off + bytes, sib)) return false;
            bytes += 1;
            const uint32_t scale = 1u << ((sib >> 6) & 3u);
            const uint8_t index = (sib >> 3) & 7u;
            const uint8_t base = sib & 7u;
            if (base == 5u && m.mod == 0u) {
                uint32_t d = 0;
                if (!Imm(off + bytes, 4, d)) return false;
                bytes += 4;
                expr = H(d);
            } else {
                expr = StateReg(base);
            }
            if (index != 4u) {
                expr += " + " + StateReg(index);
                if (scale > 1u) expr += " * " + std::to_string(scale) + "u";
            }
        } else if (m.rm == 5u && m.mod == 0u) {
            uint32_t d = 0;
            if (!Imm(off + bytes, 4, d)) return false;
            bytes += 4;
            expr = H(d);
            m.absolute = true;
            m.disp = d;
        } else {
            expr = StateReg(m.rm);
        }
        if (m.mod == 1u) {
            uint32_t d = 0;
            if (!Imm(off + bytes, 1, d)) return false;
            bytes += 1;
            const int32_t disp = static_cast<int8_t>(d);
            expr += disp >= 0 ? " + " + std::to_string(disp) + "u" : " - " + std::to_string(-disp) + "u";
        } else if (m.mod == 2u) {
            uint32_t d = 0;
            if (!Imm(off + bytes, 4, d)) return false;
            bytes += 4;
            expr += " + " + H(d);
        }
        m.lea = "static_cast<uint32_t>(" + expr + ")";
        m.addr = fs_ ? "static_cast<uint32_t>(s.fs_base + " + expr + ")" : m.lea;
        m.len = bytes;
        return true;
    }

    std::string Acc(int w) const { return RegRead(w, 0); }
    std::string AccWrite(int w, const std::string& v) const { return RegWrite(w, 0, v); }

    // ---------------------------------------------------------------- one-byte opcodes
    bool OneByte() {
        const uint32_t o = pfx_ + 1;
        const uint8_t op = op_;
        uint32_t imm = 0;

        // ALU: add/or/adc/sbb/and/sub/xor/cmp in their six classic forms
        if (op < 0x40 && (op & 7u) < 6u) {
            const int alu = op >> 3;
            const int form = op & 7;
            if (form == 4 || form == 5) {
                const int w = form == 4 ? 8 : W();
                if (!Imm(o, static_cast<uint32_t>(w / 8), imm)) return false;
                return Finish(o + static_cast<uint32_t>(w / 8), AluCode(alu, w, "", Acc(w), ImmW(w, imm), AccWrite(w, "r")));
            }
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = (form & 1) ? W() : 8;
            const std::string pre = EaDecl(m);
            if (form < 2) {
                return Finish(o + m.len, AluCode(alu, w, pre, RmRead(m, w), RegRead(w, m.reg), RmWrite(m, w, "r")));
            }
            return Finish(o + m.len, AluCode(alu, w, pre, RegRead(w, m.reg), RmRead(m, w), RegWrite(w, m.reg, "r")));
        }
        if (op >= 0x40 && op <= 0x4F) { // INC/DEC r16/32
            const int w = W();
            const uint8_t r = op & 7u;
            const std::string fn = op < 0x48 ? "alu_inc" : "alu_dec";
            return Finish(o, "{ const " + std::string(TypeOf(w)) + " r = s." + fn + "<" + TypeOf(w) + ">(" + RegRead(w, r) + "); " + RegWrite(w, r, "r") + " }");
        }
        if (op >= 0x50 && op <= 0x57) { // PUSH r
            const uint8_t r = op & 7u;
            return Finish(o, p66_ ? Push(16, RegRead(16, r)) : Push(32, StateReg(r)));
        }
        if (op >= 0x58 && op <= 0x5F) { // POP r
            const uint8_t r = op & 7u;
            return Finish(o, p66_ ? "{ const uint16_t v = " + Pop(16) + "; " + RegWrite(16, r, "v") + " }" : StateReg(r) + " = " + Pop(32) + ";");
        }
        if (op == 0x60 && !p66_) {
            return Finish(o, "{ const uint32_t t = esp; push32(mem, esp, eax); push32(mem, esp, ecx); push32(mem, esp, edx); push32(mem, esp, ebx); "
                             "push32(mem, esp, t); push32(mem, esp, ebp); push32(mem, esp, esi); push32(mem, esp, edi); }");
        }
        if (op == 0x61 && !p66_) {
            return Finish(o, "{ edi = pop32(mem, esp); esi = pop32(mem, esp); ebp = pop32(mem, esp); esp += 4u; "
                             "ebx = pop32(mem, esp); edx = pop32(mem, esp); ecx = pop32(mem, esp); eax = pop32(mem, esp); }");
        }
        if (op == 0x68) {
            const uint32_t n = static_cast<uint32_t>(W() / 8);
            if (!Imm(o, n, imm)) return false;
            return Finish(o + n, p66_ ? Push(16, ImmW(16, imm)) : Push(32, H(imm)));
        }
        if (op == 0x6A) {
            if (!ImmS8(o, imm)) return false;
            return Finish(o + 1, p66_ ? Push(16, ImmW(16, imm)) : Push(32, H(imm)));
        }
        if (op == 0x69 || op == 0x6B) { // IMUL r, r/m, imm
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = W();
            const uint32_t n = op == 0x6B ? 1u : static_cast<uint32_t>(w / 8);
            if (op == 0x6B ? !ImmS8(o + m.len, imm) : !Imm(o + m.len, n, imm)) return false;
            const std::string T = TypeOf(w);
            return Finish(o + m.len + n, "{ " + EaDecl(m) + "const " + T + " r = s.imul_trunc<" + T + ">(" + RmRead(m, w) + ", " + ImmW(w, imm) + "); " + RegWrite(w, m.reg, "r") + " }");
        }
        if (op >= 0x70 && op <= 0x7F) { // Jcc rel8
            if (!ImmS8(o, imm)) return false;
            in_.flow = Flow::CondJump;
            in_.target = va_ + o + 1 + imm;
            in_.cond = CondExpr(op);
            return Finish(o + 1, "");
        }
        if (op >= 0x80 && op <= 0x83) { // group 1
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            group_ = m.reg;
            const int w = (op == 0x80 || op == 0x82) ? 8 : W();
            const uint32_t n = (op == 0x81) ? static_cast<uint32_t>(w / 8) : 1u;
            if (op == 0x83 ? !ImmS8(o + m.len, imm) : !Imm(o + m.len, n, imm)) return false;
            return Finish(o + m.len + n, AluCode(m.reg, w, EaDecl(m), RmRead(m, w), ImmW(w, imm), RmWrite(m, w, "r")));
        }
        if (op == 0x84 || op == 0x85) { // TEST r/m, r
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = op == 0x84 ? 8 : W();
            return Finish(o + m.len, "{ " + EaDecl(m) + "(void)s.alu_and<" + TypeOf(w) + ">(" + RmRead(m, w) + ", " + RegRead(w, m.reg) + "); }");
        }
        if (op == 0x86 || op == 0x87) { // XCHG r/m, r
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = op == 0x86 ? 8 : W();
            const std::string T = TypeOf(w);
            return Finish(o + m.len, "{ " + EaDecl(m) + "const " + T + " a = " + RmRead(m, w) + "; const " + T + " b = " + RegRead(w, m.reg) + "; " + RmWrite(m, w, "b") + " " + RegWrite(w, m.reg, "a") + " }");
        }
        if (op >= 0x88 && op <= 0x8B) { // MOV
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = (op & 1u) ? W() : 8;
            if (op <= 0x89) return Finish(o + m.len, "{ " + EaDecl(m) + RmWrite(m, w, RegRead(w, m.reg)) + " }");
            return Finish(o + m.len, "{ " + EaDecl(m) + RegWrite(w, m.reg, RmRead(m, w)) + " }");
        }
        if (op == 0x8D) { // LEA
            Modrm m;
            if (!DecodeModrm(o, m) || m.IsReg()) return false;
            return Finish(o + m.len, RegWrite(W(), m.reg, m.lea));
        }
        if (op == 0x8F) { // POP r/m
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            group_ = m.reg;
            if (m.reg != 0) return false;
            const int w = W();
            // The address is computed after ESP is incremented (Intel SDM, POP).
            return Finish(o + m.len, "{ const " + std::string(TypeOf(w)) + " v = " + Pop(w) + "; " + EaDecl(m) + RmWrite(m, w, "v") + " }");
        }
        if (op == 0x90) return Finish(o, ""); // NOP / PAUSE
        if (op >= 0x91 && op <= 0x97) {
            const int w = W();
            const uint8_t r = op & 7u;
            const std::string T = TypeOf(w);
            return Finish(o, "{ const " + T + " a = " + Acc(w) + "; " + AccWrite(w, RegRead(w, r)) + " " + RegWrite(w, r, "a") + " }");
        }
        if (op == 0x98) {
            return Finish(o, p66_ ? RegWrite(16, 0, "static_cast<uint16_t>(static_cast<int8_t>(eax))")
                                  : "eax = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(eax)));");
        }
        if (op == 0x99) {
            return Finish(o, p66_ ? RegWrite(16, 2, "(eax & 0x8000u) ? 0xFFFFu : 0u")
                                  : "edx = (eax & 0x80000000u) ? 0xFFFFFFFFu : 0u;");
        }
        if (op == 0x9B) return Finish(o, ""); // FWAIT
        if (op == 0x9C) return Finish(o, p66_ ? Push(16, "static_cast<uint16_t>(s.get_eflags())") : Push(32, "s.get_eflags()"));
        if (op == 0x9D) {
            return Finish(o, p66_ ? "s.set_eflags((s.get_eflags() & 0xFFFF0000u) | " + Pop(16) + ");" : "s.set_eflags(" + Pop(32) + ");");
        }
        if (op == 0x9E) return Finish(o, WithRegs({0}, "s.sahf();"));
        if (op == 0x9F) return Finish(o, WithRegs({0}, "s.lahf();"));
        if (op >= 0xA0 && op <= 0xA3) { // MOV acc <-> moffs32
            if (!Imm(o, 4, imm)) return false;
            const int w = (op & 1u) ? W() : 8;
            const std::string ea = fs_ ? "static_cast<uint32_t>(s.fs_base + " + H(imm) + ")" : H(imm);
            if (op <= 0xA1) return Finish(o + 4, AccWrite(w, MemRead(w, ea)));
            return Finish(o + 4, MemWrite(w, ea, Acc(w)));
        }
        if (op == 0xA8 || op == 0xA9) {
            const int w = op == 0xA8 ? 8 : W();
            if (!Imm(o, static_cast<uint32_t>(w / 8), imm)) return false;
            return Finish(o + static_cast<uint32_t>(w / 8), "(void)s.alu_and<" + std::string(TypeOf(w)) + ">(" + Acc(w) + ", " + ImmW(w, imm) + ");");
        }
        if ((op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF)) { // string instructions
            if (fs_) return false; // segment-overridden source not modelled
            const int w = (op & 1u) ? W() : 8;
            const std::string T = TypeOf(w);
            const bool rep = pF2_ || pF3_;
            const int crep = pF3_ ? 1 : pF2_ ? 2 : 0;
            switch (op & 0xFEu) {
                // ecx = 1, eax = 0, esi = 6, edi = 7: the GPRs each X86State::str_* reads or writes.
                case 0xA4: return Finish(o, WithRegs({1, 6, 7}, "s.str_movs<" + T + ">(" + (rep ? "true" : "false") + ");"));
                case 0xA6: return Finish(o, WithRegs({1, 6, 7}, "s.str_cmps<" + T + ">(" + N(crep) + ");"));
                case 0xAA: return Finish(o, WithRegs({0, 1, 7}, "s.str_stos<" + T + ">(" + (rep ? "true" : "false") + ");"));
                case 0xAC: return Finish(o, WithRegs({0, 1, 6}, "s.str_lods<" + T + ">(" + (rep ? "true" : "false") + ");"));
                default: return Finish(o, WithRegs({0, 1, 7}, "s.str_scas<" + T + ">(" + N(crep) + ");"));
            }
        }
        if (op >= 0xB0 && op <= 0xB7) {
            if (!Imm(o, 1, imm)) return false;
            return Finish(o + 1, RegWrite(8, op & 7u, ImmW(8, imm)));
        }
        if (op >= 0xB8 && op <= 0xBF) {
            const int w = W();
            if (!Imm(o, static_cast<uint32_t>(w / 8), imm)) return false;
            return Finish(o + static_cast<uint32_t>(w / 8), RegWrite(w, op & 7u, ImmW(w, imm)));
        }
        if (op == 0xC0 || op == 0xC1 || (op >= 0xD0 && op <= 0xD3)) { // group 2
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            group_ = m.reg;
            const int w = (op & 1u) ? W() : 8;
            uint32_t len = o + m.len;
            std::string count;
            if (op <= 0xC1) {
                if (!Imm(len, 1, imm)) return false;
                len += 1;
                count = "static_cast<uint8_t>(" + N(static_cast<int>(imm & 0xFFu)) + ")";
            } else if (op <= 0xD1) {
                count = "static_cast<uint8_t>(1)";
            } else {
                count = "static_cast<uint8_t>(ecx)";
            }
            static constexpr const char* kShift[8] = {"op_rol", "op_ror", "op_rcl", "op_rcr", "op_shl", "op_shr", "op_shl", "op_sar"};
            const std::string T = TypeOf(w);
            return Finish(len, "{ " + EaDecl(m) + "const " + T + " r = s." + kShift[m.reg] + "<" + T + ">(" + RmRead(m, w) + ", " + count + "); " + RmWrite(m, w, "r") + " }");
        }
        if ((op == 0xC2 || op == 0xC3) && !p66_) {
            in_.flow = Flow::Return;
            if (op == 0xC2) {
                if (!Imm(o, 2, imm)) return false;
                in_.ret_imm = static_cast<uint16_t>(imm);
                return Finish(o + 2, "");
            }
            return Finish(o, "");
        }
        if (op == 0xC6 || op == 0xC7) {
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            group_ = m.reg;
            if (m.reg != 0) return false;
            const int w = op == 0xC6 ? 8 : W();
            if (!Imm(o + m.len, static_cast<uint32_t>(w / 8), imm)) return false;
            return Finish(o + m.len + static_cast<uint32_t>(w / 8), "{ " + EaDecl(m) + RmWrite(m, w, ImmW(w, imm)) + " }");
        }
        if (op == 0xC8 && !p66_) { // ENTER imm16, 0
            uint32_t level = 0;
            if (!Imm(o, 2, imm) || !Imm(o + 2, 1, level)) return false;
            if (level != 0) return false;
            return Finish(o + 3, "push32(mem, esp, ebp); ebp = esp; esp -= " + H(imm) + ";");
        }
        if (op == 0xC9 && !p66_) return Finish(o, "esp = ebp; ebp = pop32(mem, esp);");
        if (op == 0xCC || op == 0xCD || op == 0xCE || op == 0xCF || op == 0xCA || op == 0xCB || op == 0xF4 ||
            op == 0xFA || op == 0xFB || op == 0x9A || op == 0xEA || (op >= 0xE4 && op <= 0xE7) || (op >= 0xEC && op <= 0xEF)) {
            return InterpOnly();
        }
        if (op == 0xD7) return Finish(o, RegWrite(8, 0, MemRead(8, fs_ ? "static_cast<uint32_t>(s.fs_base + ebx + (eax & 0xFFu))" : "static_cast<uint32_t>(ebx + (eax & 0xFFu))")));
        if (op >= 0xD8 && op <= 0xDF) return X87();
        if (op >= 0xE0 && op <= 0xE3) { // LOOPNE / LOOPE / LOOP / JECXZ
            if (!ImmS8(o, imm)) return false;
            in_.flow = Flow::CondJump;
            in_.target = va_ + o + 1 + imm;
            switch (op) {
                case 0xE0: in_.cond = "(ecx != 0u && !s.zf)"; break;
                case 0xE1: in_.cond = "(ecx != 0u && s.zf)"; break;
                case 0xE2: in_.cond = "(ecx != 0u)"; break;
                default: in_.cond = "(ecx == 0u)"; break;
            }
            return Finish(o + 1, op == 0xE3 ? "" : "ecx -= 1u;");
        }
        if (op == 0xE8 && !p66_) {
            if (!Imm(o, 4, imm)) return false;
            in_.flow = Flow::Call;
            in_.call = CallKind::Direct;
            in_.target = va_ + o + 4 + imm;
            return Finish(o + 4, "");
        }
        if ((op == 0xE9 || op == 0xEB) && !p66_) {
            const uint32_t n = op == 0xE9 ? 4u : 1u;
            if (op == 0xE9 ? !Imm(o, 4, imm) : !ImmS8(o, imm)) return false;
            in_.flow = Flow::Jump;
            in_.target = va_ + o + n + imm;
            return Finish(o + n, "");
        }
        if (op == 0xF5) return Finish(o, "s.cf = !s.cf;");
        if (op == 0xF8) return Finish(o, "s.cf = false;");
        if (op == 0xF9) return Finish(o, "s.cf = true;");
        if (op == 0xFC) return Finish(o, "s.df = false;");
        if (op == 0xFD) return Finish(o, "s.df = true;");
        if (op == 0xF6 || op == 0xF7) return Group3(o);
        if (op == 0xFE) {
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            group_ = m.reg;
            if (m.reg > 1) return false;
            const std::string fn = m.reg == 0 ? "alu_inc" : "alu_dec";
            return Finish(o + m.len, "{ " + EaDecl(m) + "const uint8_t r = s." + fn + "<uint8_t>(" + RmRead(m, 8) + "); " + RmWrite(m, 8, "r") + " }");
        }
        if (op == 0xFF) return Group5(o);
        return false;
    }

    bool Group3(uint32_t o) {
        Modrm m;
        if (!DecodeModrm(o, m)) return false;
        group_ = m.reg;
        const int w = op_ == 0xF6 ? 8 : W();
        const std::string T = TypeOf(w);
        const std::string pre = EaDecl(m);
        const std::string v = RmRead(m, w);
        switch (m.reg) {
            case 0:
            case 1: {
                uint32_t imm = 0;
                if (!Imm(o + m.len, static_cast<uint32_t>(w / 8), imm)) return false;
                return Finish(o + m.len + static_cast<uint32_t>(w / 8), "{ " + pre + "(void)s.alu_and<" + T + ">(" + v + ", " + ImmW(w, imm) + "); }");
            }
            case 2: return Finish(o + m.len, "{ " + pre + RmWrite(m, w, "static_cast<" + T + ">(~" + v + ")") + " }");
            case 3: return Finish(o + m.len, "{ " + pre + "const " + T + " r = s.alu_neg<" + T + ">(" + v + "); " + RmWrite(m, w, "r") + " }");
            // mul8/imul8 only write ax, the wider forms also dx (eax = 0, edx = 2).
            case 4: return Finish(o + m.len, "{ " + pre + WithRegs({0, 2}, "s.mul" + Sfx(w) + "(" + v + ");") + " }");
            case 5: return Finish(o + m.len, "{ " + pre + WithRegs({0, 2}, "s.imul" + Sfx(w) + "(" + v + ");") + " }");
            default: {
                // #DE (divide by zero / overflow): the interpreter re-runs this instruction and raises it.
                const std::string fn = m.reg == 6 ? "div" : "idiv";
                return Finish(o + m.len, "{ " + pre + WithRegs({0, 2}, "if (!s." + fn + Sfx(w) + "(" + v + ")) " + Bail()) + " }");
            }
        }
    }

    bool Group5(uint32_t o) {
        Modrm m;
        if (!DecodeModrm(o, m)) return false;
        group_ = m.reg;
        const int w = W();
        switch (m.reg) {
            case 0:
            case 1: {
                const std::string fn = m.reg == 0 ? "alu_inc" : "alu_dec";
                const std::string T = TypeOf(w);
                return Finish(o + m.len, "{ " + EaDecl(m) + "const " + T + " r = s." + fn + "<" + T + ">(" + RmRead(m, w) + "); " + RmWrite(m, w, "r") + " }");
            }
            case 2:
            case 4: {
                if (p66_) return false;
                const bool is_call = m.reg == 2;
                const PeImport* imp = (m.absolute && !fs_) ? pe_.FindImportByIatVa(m.disp) : nullptr;
                if (imp) {
                    in_.flow = is_call ? Flow::Call : Flow::ImportJump;
                    in_.call = is_call ? CallKind::Import : CallKind::None;
                    in_.iat_va = m.disp;
                    in_.import_name = imp->dll_name + "!" + imp->function_name;
                    in_.native = NativeImportCode(*imp);
                    return Finish(o + m.len, "");
                }
                in_.flow = is_call ? Flow::Call : Flow::IndirectJump;
                in_.call = is_call ? CallKind::Indirect : CallKind::None;
                in_.target_expr = m.IsReg() ? StateReg(m.rm) : MemRead(32, m.addr);
                return Finish(o + m.len, "");
            }
            case 6:
                if (p66_) return Finish(o + m.len, "{ " + EaDecl(m) + Push(16, RmRead(m, 16)) + " }");
                return Finish(o + m.len, "{ " + EaDecl(m) + Push(32, RmRead(m, 32)) + " }");
            default:
                return false; // far call / far jmp
        }
    }

    // ---------------------------------------------------------------- two-byte opcodes
    bool TwoByte() {
        const uint32_t o = pfx_ + 2;
        const uint8_t op = op2_;
        uint32_t imm = 0;
        if (op == 0x0B || op == 0x31 || op == 0xA2 || op == 0x34 || op == 0x35 || op == 0x00 || op == 0x01 ||
            op == 0x05 || op == 0x30 || op == 0x32 || op == 0x33) {
            return InterpOnly(); // ud2, rdtsc, cpuid, sysenter, system instructions
        }
        if (op == 0x1F || op == 0x18 || op == 0x0D) { // hinting NOP / prefetch
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            return Finish(o + m.len, "");
        }
        if (op == 0x77) return Finish(o, ""); // EMMS: MMX state is not modelled, like the interpreter
        if (op >= 0x40 && op <= 0x4F) { // CMOVcc
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = W();
            return Finish(o + m.len, "{ " + EaDecl(m) + "if (" + CondExpr(op) + ") { " + RegWrite(w, m.reg, RmRead(m, w)) + " } }");
        }
        if (op >= 0x80 && op <= 0x8F) { // Jcc rel32
            if (p66_ || !Imm(o, 4, imm)) return false;
            in_.flow = Flow::CondJump;
            in_.target = va_ + o + 4 + imm;
            in_.cond = CondExpr(op);
            return Finish(o + 4, "");
        }
        if (op >= 0x90 && op <= 0x9F) { // SETcc
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            return Finish(o + m.len, "{ " + EaDecl(m) + RmWrite(m, 8, std::string("(") + CondExpr(op) + ") ? 1u : 0u") + " }");
        }
        if (op == 0xA3 || op == 0xAB || op == 0xB3 || op == 0xBB || op == 0xBA) return BitTest(o);
        if (op == 0xA4 || op == 0xA5 || op == 0xAC || op == 0xAD) { // SHLD / SHRD
            if (p66_) return false;
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            uint32_t len = o + m.len;
            std::string count = "static_cast<uint8_t>(ecx)";
            if (op == 0xA4 || op == 0xAC) {
                if (!Imm(len, 1, imm)) return false;
                len += 1;
                count = "static_cast<uint8_t>(" + N(static_cast<int>(imm & 0xFFu)) + ")";
            }
            const std::string fn = op <= 0xA5 ? "op_shld" : "op_shrd";
            return Finish(len, "{ " + EaDecl(m) + "const uint32_t r = s." + fn + "(" + RmRead(m, 32) + ", " + StateReg(m.reg) + ", " + count + "); " + RmWrite(m, 32, "r") + " }");
        }
        if (op == 0xAF) {
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = W();
            const std::string T = TypeOf(w);
            return Finish(o + m.len, "{ " + EaDecl(m) + "const " + T + " r = s.imul_trunc<" + T + ">(" + RegRead(w, m.reg) + ", " + RmRead(m, w) + "); " + RegWrite(w, m.reg, "r") + " }");
        }
        if (op == 0xB0 || op == 0xB1) { // CMPXCHG
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = op == 0xB0 ? 8 : W();
            const std::string T = TypeOf(w);
            return Finish(o + m.len, "{ " + EaDecl(m) + "const " + T + " d = " + RmRead(m, w) + "; (void)s.alu_sub<" + T + ">(" + Acc(w) + ", d); if (s.zf) { " + RmWrite(m, w, RegRead(w, m.reg)) + " } else { " + AccWrite(w, "d") + " } }");
        }
        if (op == 0xC0 || op == 0xC1) { // XADD
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = op == 0xC0 ? 8 : W();
            const std::string T = TypeOf(w);
            return Finish(o + m.len, "{ " + EaDecl(m) + "const " + T + " d = " + RmRead(m, w) + "; const " + T + " r = s.alu_add<" + T + ">(d, " + RegRead(w, m.reg) + "); " + RegWrite(w, m.reg, "d") + " " + RmWrite(m, w, "r") + " }");
        }
        if (op == 0xB6 || op == 0xB7 || op == 0xBE || op == 0xBF) { // MOVZX / MOVSX
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int sw = (op & 1u) ? 16 : 8;
            const int dw = W();
            const std::string src = RmRead(m, sw);
            const std::string v = op >= 0xBE ? "static_cast<" + std::string(TypeOf(dw)) + ">(static_cast<" + STypeOf(sw) + ">(" + src + "))"
                                             : "static_cast<" + std::string(TypeOf(dw)) + ">(" + src + ")";
            return Finish(o + m.len, "{ " + EaDecl(m) + RegWrite(dw, m.reg, v) + " }");
        }
        if ((op == 0xBC || op == 0xBD) && !pF3_) { // BSF / BSR (destination unchanged when the source is 0)
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            const int w = W();
            const std::string T = TypeOf(w);
            const std::string fn = op == 0xBC ? "macky_lifted::bit_scan_forward" : "macky_lifted::bit_scan_reverse";
            return Finish(o + m.len, "{ " + EaDecl(m) + "const " + T + " v = " + RmRead(m, w) + "; s.zf = v == 0; if (v) { " + RegWrite(w, m.reg, "static_cast<" + T + ">(" + fn + "(v))") + " } }");
        }
        if (op >= 0xC8 && op <= 0xCF && !p66_) {
            const std::string R = StateReg(op & 7u);
            return Finish(o, R + " = macky_lifted::bswap32(" + R + ");");
        }
        if (op == 0xAE) {
            Modrm m;
            if (!DecodeModrm(o, m)) return false;
            group_ = m.reg;
            if (m.IsReg()) {
                if (m.reg >= 5) return Finish(o + m.len, ""); // lfence / mfence / sfence
                return false;
            }
            if (m.reg == 2) return Finish(o + m.len, "{ " + EaDecl(m) + "s.mxcsr = read_u32(mem, ea); }");
            if (m.reg == 3) return Finish(o + m.len, "{ " + EaDecl(m) + "write_u32(mem, ea, s.mxcsr); }");
            return false;
        }
        return Sse(o);
    }

    bool BitTest(uint32_t o) {
        Modrm m;
        if (!DecodeModrm(o, m)) return false;
        const int w = W();
        const std::string T = TypeOf(w);
        int kind = 0; // 0 bt, 1 bts, 2 btr, 3 btc
        uint32_t len = o + m.len;
        std::string bit;
        std::string pre = EaDecl(m);
        if (op2_ == 0xBA) {
            group_ = m.reg;
            if (m.reg < 4) return false;
            kind = m.reg - 4;
            uint32_t imm = 0;
            if (!Imm(len, 1, imm)) return false;
            len += 1;
            bit = N(static_cast<int>(imm & static_cast<uint32_t>(w - 1))) + "u";
        } else {
            kind = op2_ == 0xA3 ? 0 : op2_ == 0xAB ? 1 : op2_ == 0xB3 ? 2 : 3;
            if (m.IsReg()) {
                bit = "(" + StateReg(m.reg) + " & " + N(w - 1) + "u)";
            } else {
                // A register bit offset can address outside the operand (signed, in operand units).
                const std::string bo = "static_cast<" + std::string(STypeOf(w)) + ">(" + RegRead(w, m.reg) + ")";
                pre = "const int32_t bo = " + bo + "; const uint32_t ea = static_cast<uint32_t>(" + m.addr + " + static_cast<uint32_t>(bo >> " + (w == 32 ? "5" : "4") + ") * " + N(w / 8) + "u); ";
                bit = "(static_cast<uint32_t>(bo) & " + N(w - 1) + "u)";
            }
        }
        std::string code = "{ " + pre + "const uint32_t bit = " + bit + "; " + T + " v = " + RmRead(m, w) + "; s.cf = ((v >> bit) & 1u) != 0; ";
        if (kind == 0) {
            code += "(void)v; }";
        } else {
            const std::string mask = "(1u << bit)";
            const std::string nv = kind == 1 ? "v | " + mask : kind == 2 ? "v & ~" + mask : "v ^ " + mask;
            code += "v = static_cast<" + T + ">(" + nv + "); " + RmWrite(m, w, "v") + " }";
        }
        return Finish(len, code);
    }

    // ---------------------------------------------------------------- SSE / SSE2 (basic subset)
    bool Sse(uint32_t o) {
        const uint8_t op = op2_;
        Modrm m;
        if (!DecodeModrm(o, m)) return false;
        const uint32_t len = o + m.len;
        enum { NP, P66, PF3, PF2 } pk = pF3_ ? PF3 : pF2_ ? PF2 : p66_ ? P66 : NP;
        const std::string d = N(m.reg);
        const std::string rm = N(m.rm);
        const std::string pre = EaDecl(m);
        const std::string x128 = m.IsReg() ? "s.xmm[" + rm + "]" : "read_v128(mem, ea)";
        const std::string xf = m.IsReg() ? "s.xf(" + rm + ", 0)" : "read_float(mem, ea)";
        const std::string xd = m.IsReg() ? "s.xd(" + rm + ", 0)" : "read_f64(mem, ea)";
        const std::string x64 = m.IsReg() ? "s.xq(" + rm + ", 0)" : "read_u64(mem, ea)";
        auto fin = [&](const std::string& body, uint32_t extra = 0) { return Finish(len + extra, "{ " + pre + body + " }"); };
        auto imm8 = [&](uint32_t& v) { return Imm(len, 1, v); };

        // MMX (no prefix), through macky_lifted::mmx: the same code the interpreter runs. The
        // predicate repeats mmx::IsBinary, which lives in the generated prelude.
        if (pk == NP) {
            const std::string md = "s.mm[" + d + "]";
            const std::string q = m.IsReg() ? "s.mm[" + rm + "]" : "read_u64(mem, ea)";
            const bool binary = (op >= 0x60 && op <= 0x6B) || (op >= 0x74 && op <= 0x76) || (op >= 0xD1 && op <= 0xFE &&
                                op != 0xD6 && op != 0xD7 && op != 0xE6 && op != 0xE7 && op != 0xF0 && op != 0xF7 && op != 0xFF);
            if (binary) return fin("{ uint64_t o = 0; macky_lifted::mmx::Binary(" + N(op) + ", " + md + ", " + q + ", o); " + md + " = o; }");
            if (op == 0x6E) return fin(md + " = static_cast<uint64_t>(" + RmRead(m, 32) + ");"); // movd mm, r/m32
            if (op == 0x7E) return fin(RmWrite(m, 32, "static_cast<uint32_t>(" + md + ")"));     // movd r/m32, mm
            if (op == 0x70) { // pshufw
                uint32_t sel = 0;
                if (!imm8(sel)) return false;
                return fin(md + " = macky_lifted::mmx::Pshufw(" + q + ", static_cast<uint8_t>(" + N(static_cast<int>(sel & 0xFFu)) + "));", 1);
            }
            if (op >= 0x71 && op <= 0x73) { // psrl / psra / psll mm, imm8 (register form only, like the interpreter)
                group_ = m.reg;
                uint32_t cnt = 0;
                const bool valid = m.reg == 2 || m.reg == 6 || (m.reg == 4 && op != 0x73);
                if (!m.IsReg() || !valid || !imm8(cnt)) return false;
                return fin("{ uint64_t r = s.mm[" + rm + "]; macky_lifted::mmx::ShiftImm(" + N(op) + ", " + N(m.reg) +
                           ", r, static_cast<uint8_t>(" + N(static_cast<int>(cnt & 0xFFu)) + ")); s.mm[" + rm + "] = r; }", 1);
            }
        }

        switch (op) {
            case 0x10: // movups / movupd / movss / movsd (load)
            case 0x28: // movaps / movapd
                if (pk == NP || pk == P66) return fin("s.xmm[" + d + "] = " + x128 + ";");
                if (op == 0x28) return false;
                if (pk == PF3) return m.IsReg() ? fin("s.set_xu(" + d + ", 0, s.xu(" + rm + ", 0));")
                                                : fin("s.xmm[" + d + "] = macky_lifted::V128{}; s.set_xu(" + d + ", 0, read_u32(mem, ea));");
                return m.IsReg() ? fin("s.set_xq(" + d + ", 0, s.xq(" + rm + ", 0));")
                                 : fin("s.xmm[" + d + "] = macky_lifted::V128{}; s.set_xq(" + d + ", 0, read_u64(mem, ea));");
            case 0x11: // store forms
            case 0x29:
                if (pk == NP || pk == P66) return m.IsReg() ? fin("s.xmm[" + rm + "] = s.xmm[" + d + "];") : fin("write_v128(mem, ea, s.xmm[" + d + "]);");
                if (op == 0x29) return false;
                if (pk == PF3) return m.IsReg() ? fin("s.set_xu(" + rm + ", 0, s.xu(" + d + ", 0));") : fin("write_u32(mem, ea, s.xu(" + d + ", 0));");
                return m.IsReg() ? fin("s.set_xq(" + rm + ", 0, s.xq(" + d + ", 0));") : fin("write_u64(mem, ea, s.xq(" + d + ", 0));");
            case 0x12: // movlps / movlpd / movhlps
                if (pk == PF3 || pk == PF2) return false;
                return m.IsReg() ? fin("s.set_xq(" + d + ", 0, s.xq(" + rm + ", 1));") : fin("s.set_xq(" + d + ", 0, read_u64(mem, ea));");
            case 0x13:
                if (pk == PF3 || pk == PF2 || m.IsReg()) return false;
                return fin("write_u64(mem, ea, s.xq(" + d + ", 0));");
            case 0x16: // movhps / movhpd / movlhps
                if (pk == PF3 || pk == PF2) return false;
                return m.IsReg() ? fin("s.set_xq(" + d + ", 1, s.xq(" + rm + ", 0));") : fin("s.set_xq(" + d + ", 1, read_u64(mem, ea));");
            case 0x17:
                if (pk == PF3 || pk == PF2 || m.IsReg()) return false;
                return fin("write_u64(mem, ea, s.xq(" + d + ", 1));");
            case 0x14:
            case 0x15:
                if (pk == PF3 || pk == PF2) return false;
                return fin("s.unpck(" + d + ", " + x128 + ", " + N((op - 0x14) + (pk == P66 ? 2 : 0)) + ");");
            case 0x2A: // cvtsi2ss / cvtsi2sd / cvtpi2ps
                if (pk == PF3) return fin("s.set_xf(" + d + ", 0, static_cast<float>(static_cast<int32_t>(" + RmRead(m, 32) + ")));");
                if (pk == PF2) return fin("s.set_xd(" + d + ", 0, static_cast<double>(static_cast<int32_t>(" + RmRead(m, 32) + ")));");
                if (pk == NP) { // two int32 of mm/m64 -> the two low floats, upper half kept (x86_hybrid.cpp CVTPI2PS)
                    const std::string q = m.IsReg() ? "s.mm[" + rm + "]" : "read_u64(mem, ea)";
                    return fin("{ const uint64_t q = " + q + "; s.set_xf(" + d + ", 0, static_cast<float>(static_cast<int32_t>(static_cast<uint32_t>(q)))); "
                               "s.set_xf(" + d + ", 1, static_cast<float>(static_cast<int32_t>(static_cast<uint32_t>(q >> 32)))); }");
                }
                return false; // 66 0F 2A (cvtpi2pd): the interpreter does not run it either
            case 0x2C: // cvtt*2si
            case 0x2D: { // cvt*2si
                const std::string trunc = op == 0x2C ? "true" : "false";
                if (pk == PF3) return fin(RegWrite(32, m.reg, "static_cast<uint32_t>(s.cvt_i32(static_cast<double>(" + xf + "), " + trunc + "))"));
                if (pk == PF2) return fin(RegWrite(32, m.reg, "static_cast<uint32_t>(s.cvt_i32(" + xd + ", " + trunc + "))"));
                return false;
            }
            case 0x2E: // ucomiss / ucomisd
            case 0x2F: // comiss / comisd
                if (pk == NP) return fin("s.fcomi(static_cast<double>(s.xf(" + d + ", 0)), static_cast<double>(" + xf + "));");
                if (pk == P66) return fin("s.fcomi(s.xd(" + d + ", 0), " + xd + ");");
                return false;
            case 0x51: case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
                const char* fo = op == 0x51 ? "Sqrt" : op == 0x58 ? "Add" : op == 0x59 ? "Mul" : op == 0x5C ? "Sub" : op == 0x5D ? "Min" : op == 0x5E ? "Div" : "Max";
                const std::string F = std::string("macky_lifted::FOp::") + fo; // Sqrt ignores the destination
                if (pk == NP) return fin("s.sse_ps(" + d + ", " + x128 + ", " + F + ");");
                if (pk == P66) return fin("s.sse_pd(" + d + ", " + x128 + ", " + F + ");");
                if (pk == PF3) return fin("s.sse_ss(" + d + ", " + xf + ", " + F + ");");
                return fin("s.sse_sd(" + d + ", " + xd + ", " + F + ");");
            }
            case 0x54: case 0x55: case 0x56: case 0x57:
                if (pk == PF3 || pk == PF2) return false;
                return fin("s.sse_logic(" + d + ", " + x128 + ", " + N(op - 0x54) + ");");
            case 0x5A:
                if (pk == PF3) return fin("s.set_xd(" + d + ", 0, static_cast<double>(" + xf + "));");
                if (pk == PF2) return fin("s.set_xf(" + d + ", 0, static_cast<float>(" + xd + "));");
                if (pk == NP) {
                    const std::string lo = m.IsReg() ? "s.xq(" + rm + ", 0)" : "read_u64(mem, ea)";
                    return fin("{ macky_lifted::V128 v{}; macky_lifted::v_set_u64(v, 0, " + lo + "); s.set_xd(" + d + ", 0, static_cast<double>(macky_lifted::v_f32(v, 0))); s.set_xd(" + d + ", 1, static_cast<double>(macky_lifted::v_f32(v, 1))); }");
                }
                return fin("{ const macky_lifted::V128 v = " + x128 + "; s.xmm[" + d + "] = macky_lifted::V128{}; s.set_xf(" + d + ", 0, static_cast<float>(macky_lifted::v_f64(v, 0))); s.set_xf(" + d + ", 1, static_cast<float>(macky_lifted::v_f64(v, 1))); }");
            case 0x5B:
                if (pk == PF2) return false;
                return fin("s.sse_cvt_dq_ps(" + d + ", " + x128 + ", " + N(pk == NP ? 0 : pk == P66 ? 1 : 2) + ");");
            case 0xC2: {
                uint32_t pred = 0;
                if (!imm8(pred)) return false;
                const std::string p = N(static_cast<int>(pred & 7u));
                if (pk == NP) return fin("s.sse_cmpps(" + d + ", " + x128 + ", " + p + ");", 1);
                if (pk == P66) return fin("s.sse_cmppd(" + d + ", " + x128 + ", " + p + ");", 1);
                if (pk == PF3) return fin("s.sse_cmpss(" + d + ", " + xf + ", " + p + ");", 1);
                return fin("s.sse_cmpsd(" + d + ", " + xd + ", " + p + ");", 1);
            }
            case 0xC6: {
                uint32_t sel = 0;
                if (pk == PF3 || pk == PF2 || !imm8(sel)) return false;
                return fin(std::string("s.") + (pk == NP ? "shufps" : "shufpd") + "(" + d + ", " + x128 + ", static_cast<uint8_t>(" + N(static_cast<int>(sel & 0xFFu)) + "));", 1);
            }
            case 0x70: {
                uint32_t sel = 0;
                if (pk != P66 || !imm8(sel)) return false;
                return fin("s.pshufd(" + d + ", " + x128 + ", static_cast<uint8_t>(" + N(static_cast<int>(sel & 0xFFu)) + "));", 1);
            }
            case 0x6E:
                if (pk != P66) return false;
                return fin("{ const uint32_t v = " + RmRead(m, 32) + "; s.xmm[" + d + "] = macky_lifted::V128{}; s.set_xu(" + d + ", 0, v); }");
            case 0x7E:
                if (pk == P66) return fin(RmWrite(m, 32, "s.xu(" + d + ", 0)"));
                if (pk == PF3) return fin("{ const uint64_t q = " + x64 + "; s.xmm[" + d + "] = macky_lifted::V128{}; s.set_xq(" + d + ", 0, q); }");
                return false;
            case 0xD6:
                if (pk != P66) return false;
                return m.IsReg() ? fin("{ const uint64_t q = s.xq(" + d + ", 0); s.xmm[" + rm + "] = macky_lifted::V128{}; s.set_xq(" + rm + ", 0, q); }")
                                 : fin("write_u64(mem, ea, s.xq(" + d + ", 0));");
            case 0x6F: // movq mm, mm/m64 / movdqa / movdqu
                if (pk == NP) return fin("s.mm[" + d + "] = " + (m.IsReg() ? "s.mm[" + rm + "]" : std::string("read_u64(mem, ea)")) + ";");
                if (pk != P66 && pk != PF3) return false;
                return fin("s.xmm[" + d + "] = " + x128 + ";");
            case 0x7F: // movq mm/m64, mm / movdqa / movdqu stores
                if (pk == NP) return m.IsReg() ? fin("s.mm[" + rm + "] = s.mm[" + d + "];") : fin("write_u64(mem, ea, s.mm[" + d + "]);");
                if (pk != P66 && pk != PF3) return false;
                return m.IsReg() ? fin("s.xmm[" + rm + "] = s.xmm[" + d + "];") : fin("write_v128(mem, ea, s.xmm[" + d + "]);");
            case 0xDB: case 0xDF: case 0xEB: case 0xEF:
                if (pk != P66) return false;
                return fin("s.sse_logic(" + d + ", " + x128 + ", " + N(op == 0xDB ? 0 : op == 0xDF ? 1 : op == 0xEB ? 2 : 3) + ");");
            case 0xFE: case 0xFA: case 0xD4: case 0xFB:
                if (pk != P66) return false;
                return fin("s.sse_int(" + d + ", " + x128 + ", " + N(op == 0xFE ? 0 : op == 0xFA ? 1 : op == 0xD4 ? 2 : 3) + ");");
            default:
                return false;
        }
    }

    // ---------------------------------------------------------------- x87
    bool X87() {
        const uint32_t o = pfx_ + 1;
        uint8_t b1 = 0;
        Modrm m;
        if (!Byte(o, b1) || !DecodeModrm(o, m)) return false;
        const uint32_t len = o + m.len;
        group_ = m.reg;
        const uint8_t op = op_;
        if (!m.IsReg()) {
            const std::string pre = EaDecl(m);
            auto fin = [&](const std::string& body) { return Finish(len, "{ " + pre + body + " }"); };
            const int r = m.reg;
            switch (op) {
                case 0xD8: return fin(FArith(r, St(0), "read_f32(mem, ea)"));
                case 0xDC: return fin(FArith(r, St(0), "read_f64(mem, ea)"));
                case 0xDA: return fin(FArith(r, St(0), "static_cast<double>(static_cast<int32_t>(read_u32(mem, ea)))"));
                case 0xDE: return fin(FArith(r, St(0), "static_cast<double>(static_cast<int16_t>(read_u16(mem, ea)))"));
                case 0xD9:
                    switch (r) {
                        case 0: return fin("s.fpu_push(read_f32(mem, ea));");
                        case 2: return fin("write_f32(mem, ea, " + St(0) + ");");
                        case 3: return fin("write_f32(mem, ea, s.fpu_pop());");
                        case 5: return fin("s.fpu_cw = read_u16(mem, ea);");
                        case 7: return fin("write_u16(mem, ea, s.fpu_cw);");
                        default: return false; // fldenv / fnstenv
                    }
                case 0xDB:
                    switch (r) {
                        case 0: return fin("s.fpu_push(static_cast<double>(static_cast<int32_t>(read_u32(mem, ea))));");
                        case 1: return fin("write_u32(mem, ea, static_cast<uint32_t>(s.fpu_to_int<int32_t>(s.fpu_pop(), true)));");
                        case 2: return fin("write_u32(mem, ea, static_cast<uint32_t>(s.fpu_to_int<int32_t>(" + St(0) + ", false)));");
                        case 3: return fin("write_u32(mem, ea, static_cast<uint32_t>(s.fpu_to_int<int32_t>(s.fpu_pop(), false)));");
                        case 5: return fin("s.fpu_push(s.read_f80(ea));");
                        case 7: return fin("s.write_f80(ea, s.fpu_pop());");
                        default: return false;
                    }
                case 0xDD:
                    switch (r) {
                        case 0: return fin("s.fpu_push(read_f64(mem, ea));");
                        case 1: return fin("write_u64(mem, ea, static_cast<uint64_t>(s.fpu_to_int<int64_t>(s.fpu_pop(), true)));");
                        case 2: return fin("write_f64(mem, ea, " + St(0) + ");");
                        case 3: return fin("write_f64(mem, ea, s.fpu_pop());");
                        case 7: return fin("write_u16(mem, ea, s.fpu_status());");
                        default: return false; // frstor / fnsave
                    }
                default: // 0xDF
                    switch (r) {
                        case 0: return fin("s.fpu_push(static_cast<double>(static_cast<int16_t>(read_u16(mem, ea))));");
                        case 1: return fin("write_u16(mem, ea, static_cast<uint16_t>(s.fpu_to_int<int16_t>(s.fpu_pop(), true)));");
                        case 2: return fin("write_u16(mem, ea, static_cast<uint16_t>(s.fpu_to_int<int16_t>(" + St(0) + ", false)));");
                        case 3: return fin("write_u16(mem, ea, static_cast<uint16_t>(s.fpu_to_int<int16_t>(s.fpu_pop(), false)));");
                        case 5: return fin("s.fpu_push(static_cast<double>(static_cast<int64_t>(read_u64(mem, ea))));");
                        case 7: return fin("write_u64(mem, ea, static_cast<uint64_t>(s.fpu_to_int<int64_t>(s.fpu_pop(), false)));");
                        default: return false; // fbld / fbstp
                    }
            }
        }

        const int i = b1 & 7;
        const int r = m.reg;
        const std::string sti = St(i);
        static constexpr int kSwap[8] = {0, 1, 2, 3, 5, 4, 7, 6}; // DC/DE register forms
        switch (op) {
            case 0xD8: return Finish(len, FArith(r, St(0), sti));
            case 0xDC:
                if (r == 2 || r == 3) return false;
                return Finish(len, FArith(kSwap[r], sti, St(0)));
            case 0xDE:
                if (b1 == 0xD9) return Finish(len, "s.fcom(" + St(0) + ", " + St(1) + "); (void)s.fpu_pop(); (void)s.fpu_pop();");
                if (r == 2 || r == 3) return false;
                return Finish(len, FArith(kSwap[r], sti, St(0)) + " (void)s.fpu_pop();");
            case 0xD9:
                if (b1 >= 0xC0 && b1 <= 0xC7) return Finish(len, "{ const double v = " + sti + "; s.fpu_push(v); }");
                if (b1 >= 0xC8 && b1 <= 0xCF) return Finish(len, "{ const double t = " + St(0) + "; " + St(0) + " = " + sti + "; " + sti + " = t; }");
                switch (b1) {
                    case 0xD0: return Finish(len, "");
                    case 0xE0: return Finish(len, St(0) + " = -" + St(0) + ";");
                    case 0xE1: return Finish(len, St(0) + " = std::fabs(" + St(0) + ");");
                    case 0xE4: return Finish(len, "s.fcom(" + St(0) + ", 0.0);");
                    case 0xE5: return Finish(len, "s.fxam();");
                    case 0xE8: return Finish(len, "s.fpu_push(1.0);");
                    case 0xE9: return Finish(len, "s.fpu_push(3.321928094887362);");   // log2(10)
                    case 0xEA: return Finish(len, "s.fpu_push(1.4426950408889634);");  // log2(e)
                    case 0xEB: return Finish(len, "s.fpu_push(3.141592653589793);");   // pi
                    case 0xEC: return Finish(len, "s.fpu_push(0.30102999566398120);"); // log10(2)
                    case 0xED: return Finish(len, "s.fpu_push(0.6931471805599453);");  // ln(2)
                    case 0xEE: return Finish(len, "s.fpu_push(0.0);");
                    case 0xF0: return Finish(len, St(0) + " = std::exp2(" + St(0) + ") - 1.0;");
                    case 0xF1: return Finish(len, "{ const double x = s.fpu_pop(); " + St(0) + " = " + St(0) + " * std::log2(x); }");
                    case 0xF2: return Finish(len, St(0) + " = std::tan(" + St(0) + "); s.fpu_push(1.0); s.fpu_sw = static_cast<uint16_t>(s.fpu_sw & 0xFBFFu);");
                    case 0xF3: return Finish(len, "{ const double x = s.fpu_pop(); " + St(0) + " = std::atan2(" + St(0) + ", x); }");
                    case 0xF5: return Finish(len, "s.fprem(true);");
                    case 0xF6: return Finish(len, "s.top = (s.top - 1) & 7;");
                    case 0xF7: return Finish(len, "s.top = (s.top + 1) & 7;");
                    case 0xF8: return Finish(len, "s.fprem(false);");
                    case 0xF9: return Finish(len, "{ const double x = s.fpu_pop(); " + St(0) + " = " + St(0) + " * std::log2(x + 1.0); }");
                    case 0xFA: return Finish(len, St(0) + " = std::sqrt(" + St(0) + ");");
                    case 0xFB: return Finish(len, "{ const double v = " + St(0) + "; " + St(0) + " = std::sin(v); s.fpu_push(std::cos(v)); s.fpu_sw = static_cast<uint16_t>(s.fpu_sw & 0xFBFFu); }");
                    case 0xFC: return Finish(len, St(0) + " = s.fpu_rnd(" + St(0) + ");");
                    case 0xFD: return Finish(len, "s.fscale();");
                    case 0xFE: return Finish(len, St(0) + " = std::sin(" + St(0) + "); s.fpu_sw = static_cast<uint16_t>(s.fpu_sw & 0xFBFFu);");
                    case 0xFF: return Finish(len, St(0) + " = std::cos(" + St(0) + "); s.fpu_sw = static_cast<uint16_t>(s.fpu_sw & 0xFBFFu);");
                    default: return false;
                }
            case 0xDA:
            case 0xDB: {
                if (b1 < 0xE0) { // FCMOVcc
                    static constexpr const char* kFc[4] = {"s.cf", "s.zf", "(s.cf || s.zf)", "s.pf()"};
                    const std::string c = std::string(op == 0xDB ? "!" : "") + kFc[r & 3];
                    return Finish(len, "if (" + c + ") " + St(0) + " = " + sti + ";");
                }
                if (op == 0xDA) {
                    if (b1 == 0xE9) return Finish(len, "s.fcom(" + St(0) + ", " + St(1) + "); (void)s.fpu_pop(); (void)s.fpu_pop();");
                    return false;
                }
                if (b1 == 0xE2) return Finish(len, "s.fnclex();");
                if (b1 == 0xE3) return Finish(len, "s.fninit();");
                if (r == 5 || r == 6) return Finish(len, "s.fcomi(" + St(0) + ", " + sti + ");");
                return false;
            }
            case 0xDD:
                switch (r) {
                    case 0: return Finish(len, ""); // ffree: tags are not modelled
                    case 2: return Finish(len, sti + " = " + St(0) + ";");
                    case 3: return Finish(len, sti + " = " + St(0) + "; (void)s.fpu_pop();");
                    case 4: return Finish(len, "s.fcom(" + St(0) + ", " + sti + ");");
                    case 5: return Finish(len, "s.fcom(" + St(0) + ", " + sti + "); (void)s.fpu_pop();");
                    default: return false;
                }
            default: // 0xDF
                if (b1 == 0xE0) return Finish(len, "eax = (eax & 0xFFFF0000u) | s.fpu_status();");
                if (r == 5 || r == 6) return Finish(len, "s.fcomi(" + St(0) + ", " + sti + "); (void)s.fpu_pop();");
                return false;
        }
    }

    const PeImage& pe_;
    uint32_t va_;
    Insn in_;
    bool p66_ = false, p67_ = false, pF2_ = false, pF3_ = false, fs_ = false, gs_ = false;
    bool truncated_ = false, interp_only_ = false, two_ = false;
    uint32_t pfx_ = 0;
    uint8_t op_ = 0, op2_ = 0;
    int group_ = -1;
};

// ---------------------------------------------------------------------------------------------
// Program discovery (functions + basic blocks)
// ---------------------------------------------------------------------------------------------

class ProgramBuilder {
public:
    ProgramBuilder(const PeImage& pe, const LiftOptions& opt) : pe_(pe), opt_(opt) {}

    bool InBase(uint32_t va) const { return std::binary_search(opt_.base_entries.begin(), opt_.base_entries.end(), va); }

    bool Build(const std::vector<uint32_t>& roots) {
        cfg.root_va = roots.empty() ? 0 : roots.front();
        if (opt_.coverage && opt_.coverage->HasExecBits() && opt_.coverage->ImageBase() != pe_.ImageBase()) {
            cfg.error = "Coverage image base " + H(opt_.coverage->ImageBase()) + " does not match the PE (" + H(pe_.ImageBase()) + ")";
            return false;
        }
        // A base module's functions are known (jumps to them are tail calls) but never queued.
        known_.insert(opt_.base_entries.begin(), opt_.base_entries.end());
        for (uint32_t r : roots) Enqueue(r);
        for (;;) {
            while (!queue_.empty()) {
                if (cfg.functions.size() >= opt_.max_functions) {
                    cfg.error = "Exceeded maximum function count during CFG discovery";
                    return false;
                }
                const uint32_t va = queue_.front();
                queue_.pop_front();
                if (!Walk(va)) return false;
            }
            if (!AddOrphanVirtualRoots()) break;
        }
        cfg.success = true;
        return true;
    }

    // Virtual methods whose call edges coverage lost. Coverage recorded with a native module loaded
    // never sees an icall made from native code, and the interpreter logs the handoff's first
    // instruction as an arrival from the thread's stale previous EIP: `br` from an instruction that
    // is no branch, or `ret` to an address that follows no call. A function entered that way and
    // only that way (a vtable slot: Sims2EP9 0x920380, the cTSSimCOMDirector constructor, 0.57 M
    // s.interp handoffs) never becomes a root. Rule: an executed address that such an arrival
    // reached, that no lifted block contains, and that sits as an aligned dword in a non-code
    // section (the vtable) is a function root. Returns whether any root was added.
    // Second source: an executed address with no recorded arrival at all. A virtual method that
    // only native code ever called has no edge (an icall from lifted code is never recorded) and,
    // when its first run was a whole-function s.interp handoff, not even a stale `br`: Sims2EP9
    // 0x00f8c3c0 / 0x00f8c3e0 (`inc word [ecx+8]; ret`, a refcount AddRef, 10 M handoffs each in a
    // 45 min neighborhood session) and 0x00bfc3c4. The same vtable test applies.
    bool AddOrphanVirtualRoots() {
        const CoverageMap* c = opt_.coverage;
        if (!c || !c->HasExecBits() || c->Edges().empty()) return false;
        std::set<uint32_t> cand;
        std::unordered_set<uint32_t> arrived; // every edge target, explained or not
        arrived.reserve(c->Edges().size() * 2);
        for (const CoverageEdge& e : c->Edges()) arrived.insert(e.to_va);
        for (const CoverageEdge& e : c->Edges()) {
            const uint32_t t = e.to_va;
            if (known_.count(t) || !InExec(t) || !Executed(t) || InVerifyRange(t)) continue;
            bool unexplained = false;
            if (e.kind == CoverageEdgeKind::Return) {
                unexplained = !FollowsCall(t);
            } else if (e.kind == CoverageEdgeKind::Branch) {
                const uint8_t* p = pe_.DataAtVa(e.from_va, 2);
                const uint8_t b = p ? p[0] : 0;
                const bool branch = b == 0xEB || b == 0xE9 || (b >= 0x70 && b <= 0x7F) || (b >= 0xE0 && b <= 0xE3) ||
                                    (b == 0x0F && p[1] >= 0x80 && p[1] <= 0x8F);
                unexplained = !branch;
            }
            if (unexplained) cand.insert(t);
        }
        // Lifted block ranges (start -> end, exclusive), interpreter fallbacks left out: an address
        // inside one is a case label or a fallthrough, not an entry.
        std::map<uint32_t, uint32_t> lifted;
        for (const auto& [fva, fn] : cfg.functions) {
            for (const auto& [bva, blk] : fn.blocks) {
                if (blk.end == X86BlockEnd::Fallback || blk.end_va <= bva) continue;
                uint32_t& end = lifted[bva];
                end = std::max(end, blk.end_va);
            }
        }
        // Strictly inside: a block that starts at va is a jump target of that function and, when a
        // data dword also names it, an entry as well (Sims2EP9 0x00fb5ab0 / 0x00fb5ac0, `mov ecx,
        // [ecx+k]; mov eax, [ecx]; jmp [eax+n]` forwarding thunks some function also tail-jumps into:
        // 2.4 M + 1.3 M s.interp handoffs while they were only blocks).
        auto inside_lifted = [&](uint32_t va) {
            auto b = lifted.upper_bound(va);
            return b != lifted.begin() && va > std::prev(b)->first && va < std::prev(b)->second;
        };
        for (auto it = cand.begin(); it != cand.end();) it = inside_lifted(*it) ? cand.erase(it) : std::next(it);
        // Executed, not strictly inside a lifted block, and either reached by no recorded edge or
        // already the start of a lifted block (a jump target of some function).
        auto unseen_entry = [&](uint32_t v) {
            return InExec(v) && !known_.count(v) && Executed(v) && !InVerifyRange(v) && !inside_lifted(v) &&
                   (!arrived.count(v) || lifted.count(v));
        };
        bool added = false;
        for (const auto& sec : pe_.Sections()) {
            if (sec.characteristics & 0x20000020u) continue; // data sections only
            const uint32_t base = pe_.ImageBase() + sec.virtual_address;
            const uint8_t* d = pe_.DataAtVa(base, sec.raw_size);
            if (!d) continue;
            for (uint32_t off = 0; off + 4 <= sec.raw_size; off += 4) {
                uint32_t v = 0;
                std::memcpy(&v, d + off, 4);
                if (cand.erase(v) || unseen_entry(v)) {
                    Enqueue(v);
                    added = true;
                }
            }
        }
        // Callbacks handed over as code immediates (`push offset fn` / `mov reg, offset fn`), called
        // later through a pointer from native code: Sims2EP9 0x009f5710 (`push 0x9f5710` at 0x9f57cd,
        // 0.55 M s.interp handoffs in a neighborhood session). Only addresses no recorded edge reached
        // and in no lifted block at all: `mov reg, offset label; jmp reg` is a local jump and
        // `push R; jmp F` pushes a return address (SecuROM's disguised calls), neither an entry.
        for (const auto& sec : pe_.Sections()) {
            if (!(sec.characteristics & 0x20000020u)) continue; // code sections
            const uint32_t base = pe_.ImageBase() + sec.virtual_address;
            if (!InLiftRange(base)) continue;
            const uint8_t* d = pe_.DataAtVa(base, sec.raw_size);
            if (!d) continue;
            for (uint32_t off = 1; off + 4 <= sec.raw_size; ++off) {
                const uint8_t op = d[off - 1];
                if (op != 0x68 && (op < 0xB8 || op > 0xBF)) continue;
                if (!Executed(base + off - 1)) continue; // the push / mov itself ran
                uint32_t v = 0;
                std::memcpy(&v, d + off, 4);
                if (!arrived.count(v) && !lifted.count(v) && unseen_entry(v)) {
                    Enqueue(v);
                    added = true;
                }
            }
        }
        return added;
    }

    bool InExec(uint32_t va) const {
        if (!InLiftRange(va)) return false;
        for (const auto& sec : pe_.Sections()) {
            if (!(sec.characteristics & 0x20000020u)) continue; // MEM_EXECUTE | CNT_CODE
            const uint32_t rva = va - pe_.ImageBase();
            if (rva >= sec.virtual_address && rva - sec.virtual_address < sec.raw_size) {
                return pe_.DataAtVa(va, 1) != nullptr;
            }
        }
        return false;
    }

    const CoverageMap* Edges() const { return opt_.coverage; }
    const PeImage& Pe() const { return pe_; }

    bool InVerifyRange(uint32_t va) const {
        for (const auto& [begin, end] : opt_.verify_ranges) {
            if (va >= begin && va < end) return true;
        }
        return false;
    }

    X86ProgramCfg cfg;
    uint32_t push_transfers = 0;
    std::map<uint32_t, std::map<uint32_t, Insn>> insns; // function entry -> decoded instructions

private:
    bool Executed(uint32_t va) const {
        const CoverageMap* c = opt_.coverage;
        return !c || !c->HasExecBits() || c->IsExecuted(va);
    }

    bool InLiftRange(uint32_t va) const {
        if (opt_.lift_ranges.empty()) return true;
        for (const auto& [begin, end] : opt_.lift_ranges) {
            if (va >= begin && va < end) return true;
        }
        return false;
    }

    // A callee outside lift_ranges is not a function here: its call sites hand it to s.interp.
    void Enqueue(uint32_t va) {
        if (InLiftRange(va) && known_.insert(va).second) queue_.push_back(va);
    }

    bool IsTail(uint32_t target, uint32_t entry) const { return target != entry && known_.count(target) != 0; }

    // va is right after a CALL instruction (a return site): call rel32, or call r/m32 in its
    // 2, 3, 6 and 7-byte forms.
    bool FollowsCall(uint32_t va) const {
        auto at = [&](uint32_t back, uint8_t& b0, uint8_t& b1) {
            const uint8_t* p = pe_.DataAtVa(va - back, 2);
            if (!p) return false;
            b0 = p[0];
            b1 = p[1];
            return true;
        };
        uint8_t b0 = 0, b1 = 0;
        if (at(5, b0, b1) && b0 == 0xE8) return true;
        for (uint32_t back : {2u, 3u, 6u, 7u}) {
            if (at(back, b0, b1) && b0 == 0xFF && ((b1 >> 3) & 7u) == 2u) return true;
        }
        return false;
    }

    // A return address the game really returned to (always true without coverage edges).
    bool ReturnedTo(uint32_t va) const {
        const CoverageMap* c = opt_.coverage;
        return !c || c->Edges().empty() || c->IsReturnArrival(va);
    }

    // SecuROM moves functions into .securom and disguises their calls and jumps; Sims2EP9.exe
    // 0x1ec715d (`push 0x1ec717c; push 0x418ad1; ret`), 0x40fbb0 (`push 0x40fbc0; jmp [0x11d31ac]`),
    // 0x1ecbba7 (`push 0x1ecbbb1; ret`). `in` is a `push imm32` at va; when it starts one of
    //   push T; ret              == jmp T, T left in the dead slot below esp
    //   push R; push T; ret      == call T returning to R, T left in the dead slot
    //   push R; jmp T | jmp [m]  == call T | [m] returning to R
    // it becomes one instruction: T runs as a native call and the body goes on at R when T
    // returns there (any other return address hands the frame to the interpreter, as after a
    // CALL). Memory, registers, flags (push/jmp/ret change none) and steps match the sequence.
    // The disguised calls need R to be a return address the game used (coverage).
    void FusePushTransfer(uint32_t va, Insn& in) {
        if (in.flow != Flow::Next) return;
        const uint8_t* p = pe_.DataAtVa(va, 6);
        if (!p || p[0] != 0x68) return;
        uint32_t r = 0;
        std::memcpy(&r, p + 1, 4);
        const uint32_t n1 = va + 5;
        if (!InExec(n1) || !Executed(n1)) return;
        if (p[5] == 0xC3) {
            in.flow = Flow::Jump;
            in.target = r;
            in.len = 6;
            in.extra_steps = 1;
            in.code = "write_u32(mem, esp - 4u, " + H(r) + ");";
            ++push_transfers;
            return;
        }
        auto as_call = [&](CallKind kind, uint32_t len, uint32_t steps) {
            in.flow = Flow::Call;
            in.call = kind;
            in.call_ret = r;
            in.len = len;
            in.extra_steps = steps;
            in.code.clear();
            ++push_transfers;
        };
        Insn j = Decoder(pe_, n1).Run();
        if (j.fallback == X86FallbackReason::None && j.flow == Flow::ImportJump) {
            // An import returns from its shim (no guest RET for coverage to see): always to R,
            // unless the game patched the IAT slot, which s.import_call checks.
            as_call(CallKind::Import, 5 + j.len, 1);
            in.iat_va = j.iat_va;
            in.import_name = j.import_name;
            in.native.clear(); // the hook pops R like the import's own return address
            return;
        }
        if (!ReturnedTo(r)) return;
        if (p[5] == 0x68) {
            const uint8_t* q = pe_.DataAtVa(n1, 6);
            if (!q || q[5] != 0xC3 || !InExec(n1 + 5) || !Executed(n1 + 5)) return;
            uint32_t t = 0;
            std::memcpy(&t, q + 1, 4);
            if (t == r) return; // push X; push X; ret: a plain push, then `push X; ret` jumps to X
            as_call(CallKind::Direct, 11, 2);
            in.target = t;
            in.code = "write_u32(mem, esp - 8u, " + H(t) + ");"; // the slot RET popped
            return;
        }
        if (j.fallback != X86FallbackReason::None) return;
        if (j.flow == Flow::Jump && j.target != r) {
            as_call(CallKind::Direct, 5 + j.len, 1);
            in.target = j.target;
        } else if (j.flow == Flow::IndirectJump && p[5] == 0xFF) {
            const uint8_t* q = pe_.DataAtVa(n1, 2);
            if (!q || q[1] != 0x25) return; // jmp [disp32] only: its target does not depend on esp
            as_call(CallKind::Indirect, 5 + j.len, 1);
            in.target_expr = j.target_expr;
            in.edge_site = n1;
        }
    }

    // Executed entries of the switch table read by `jmp [disp32 + 4*index]` at `va` (FF 24 SIB, SIB =
    // scale 4, no base, index != esp). The table length is unknown: entries are taken while they point
    // into executable code within 128 KB of the function (jump tables end where byte-index tables or
    // data begin) and only those whose first instruction ran count. Capped at 1024 entries.
    // Without exec bits (static lifting) every entry counts, and MSVC's bounds check before the jump
    // (X86JumpTableBound) gives the length: entries the check rules out are skipped, not a stop.
    std::vector<uint32_t> SwitchTableTargets(uint32_t va, uint32_t entry) const {
        std::vector<uint32_t> out;
        const uint8_t* p = pe_.DataAtVa(va, 7);
        if (!p || p[0] != 0xFF || p[1] != 0x24 || (p[2] & 0xC7u) != 0x85u || ((p[2] >> 3) & 7u) == 4u) return out;
        uint32_t table = 0;
        std::memcpy(&table, p + 3, 4);
        const bool have_bits = opt_.coverage && opt_.coverage->HasExecBits();
        const uint32_t bound = have_bits ? 0u : X86JumpTableBound(pe_, va);
        if (bound) {
            for (uint32_t i = 0; i < bound; ++i) {
                const uint8_t* q = pe_.DataAtVa(table + 4u * i, 4);
                if (!q) break;
                uint32_t t = 0;
                std::memcpy(&t, q, 4);
                if (InExec(t)) out.push_back(t);
            }
            return out;
        }
        for (uint32_t i = 0; i < 1024; ++i) {
            const uint8_t* q = pe_.DataAtVa(table + 4u * i, 4);
            if (!q) break;
            uint32_t t = 0;
            std::memcpy(&t, q, 4);
            const uint32_t d = t > entry ? t - entry : entry - t;
            if (!InExec(t) || d > 0x20000u) break;
            if (Executed(t)) out.push_back(t);
        }
        return out;
    }

    bool Walk(uint32_t entry) {
        X86FunctionCfg fn;
        fn.entry_va = entry;
        fn.covered = Executed(entry);
        std::map<uint32_t, Insn> code;
        std::map<uint32_t, X86FallbackReason> stubs;
        std::set<uint32_t> leaders{entry};
        std::deque<uint32_t> work{entry};
        std::set<uint32_t> seen;
        // Code in verify_ranges is lifted only inside functions that start there (each checks
        // its own bytes on entry), and only if it looks like compiled code: SecuROM's VM
        // (0x24a0028: pushad; pushfd; spinlock; handlers chained by indirect jumps) stays in
        // the interpreter, which also keeps its handlers from being entered as functions.
        const bool verified_fn = InVerifyRange(entry);
        bool vm_like = false;
        std::vector<uint32_t> callees; // verified functions: enqueued once the walk is done (none if vm_like)
        auto enqueue = [&](uint32_t t) {
            if (verified_fn) callees.push_back(t);
            else Enqueue(t);
        };

        while (!work.empty()) {
            const uint32_t va = work.front();
            work.pop_front();
            if (!seen.insert(va).second) continue;

            if (!verified_fn && InVerifyRange(va)) {
                stubs[va] = X86FallbackReason::InterpreterOnly;
                leaders.insert(va);
                continue;
            }

            if (!InExec(va)) {
                if (!opt_.fallback_on_unsupported) {
                    cfg.error = "Instruction VA outside mapped sections: " + H(va);
                    return false;
                }
                stubs[va] = X86FallbackReason::OutsideImage;
                leaders.insert(va);
                continue;
            }
            if (!Executed(va)) {
                stubs[va] = X86FallbackReason::Uncovered;
                leaders.insert(va);
                continue;
            }
            if (code.size() >= opt_.max_instructions_per_function) {
                cfg.error = "Exceeded maximum instruction count in function " + H(entry);
                return false;
            }
            Insn in = Decoder(pe_, va).Run();
            if (!opt_.native_import_bindings) in.native.clear(); // every import goes through s.import_call
            if (in.fallback != X86FallbackReason::None) {
                if (!opt_.fallback_on_unsupported) {
                    cfg.error = (in.fallback == X86FallbackReason::OutsideImage ? "Truncated x86 instruction" : "Unsupported x86 opcode " + in.opcode_key) + " at VA " + H(va);
                    return false;
                }
                if (in.fallback == X86FallbackReason::Unsupported) ++cfg.unsupported_opcodes[in.opcode_key];
                stubs[va] = in.fallback;
                leaders.insert(va);
                continue;
            }
            FusePushTransfer(va, in);
            if (verified_fn && !vm_like) {
                const uint8_t* op = pe_.DataAtVa(va, 2);
                const uint8_t b0 = op ? (op[0] == 0x66 ? op[1] : op[0]) : 0;
                vm_like = in.flow == Flow::IndirectJump || b0 == 0x60 || b0 == 0x61 || b0 == 0x9C || b0 == 0x9D;
            }
            const uint32_t next = va + in.len;
            switch (in.flow) {
                case Flow::Next:
                    work.push_back(next);
                    break;
                case Flow::Call:
                    if (in.call == CallKind::Direct && (in.target != next || in.call_ret)) {
                        fn.direct_callees.insert(in.target);
                        enqueue(in.target);
                    } else if (in.call == CallKind::Indirect) {
                        fn.indirect_call_sites.insert(va);
                        if (Edges()) {
                            for (uint32_t t : Edges()->IndirectTargets(in.edge_site ? in.edge_site : va)) {
                                if (InExec(t)) enqueue(t);
                            }
                        }
                    }
                    if (!in.call_ret) {
                        work.push_back(next);
                    } else if (!IsTail(in.call_ret, entry)) { // a fused push/transfer goes on at R
                        leaders.insert(in.call_ret);
                        work.push_back(in.call_ret);
                    }
                    break;
                case Flow::Jump:
                case Flow::CondJump:
                    if (IsTail(in.target, entry)) {
                        in.tail = true;
                    } else {
                        leaders.insert(in.target);
                        work.push_back(in.target);
                    }
                    if (in.flow == Flow::CondJump) {
                        leaders.insert(next);
                        work.push_back(next);
                    }
                    break;
                case Flow::IndirectJump:
                    fn.indirect_jump_sites.insert(va);
                    {
                        // Without coverage (macky_recomp --static) the table alone names the cases.
                        std::vector<uint32_t> targets;
                        if (Edges()) targets = Edges()->IndirectTargets(va);
                        // Switch tables (`jmp [4*reg + table]`): the observed edges miss every case that only
                        // ran natively or was entered by an interpreter handoff (coverage recorded with a module
                        // loaded logs those arrivals as stale `br`). The table is in the exe: every entry whose
                        // code ran is a case. Sims2EP9 regex matcher 0xd69ed0 / 0xd6a360: 3.3 M s.interp
                        // handoffs, each a recursive nested run, until these cases were native.
                        for (uint32_t t : SwitchTableTargets(va, entry)) targets.push_back(t);
                        std::sort(targets.begin(), targets.end());
                        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
                        for (uint32_t t : targets) {
                            if (IsTail(t, entry)) {
                                in.tail_targets.push_back(t);
                            } else if (InExec(t)) {
                                in.local_targets.push_back(t);
                                leaders.insert(t);
                                work.push_back(t);
                            }
                        }
                    }
                    break;
                case Flow::Return:
                    // SecuROM's computed calls end in a RET whose target was pushed and whose
                    // return address points right after it (0x1ecbbdb: `xchg eax,[esp];
                    // add [esp+4],0x2b; ret`, 0x542871): coverage saw a RET arrive there.
                    if (!in.ret_imm && Edges() && Edges()->IsReturnArrival(next) && InExec(next) && Executed(next)) {
                        in.call_ret = next;
                        // What it called: entered with the return address on top, like a CALL. When
                        // the same RET really returned, its target follows a CALL: never a root.
                        for (uint32_t t : Edges()->ReturnTargets(va)) {
                            if (t != next && InExec(t) && !FollowsCall(t)) enqueue(t);
                        }
                        if (!IsTail(next, entry)) {
                            leaders.insert(next);
                            work.push_back(next);
                        }
                    }
                    break;
                case Flow::ImportJump:
                    break;
            }
            code.emplace(va, std::move(in));
        }

        if (vm_like) { // the whole function stays in the interpreter
            code.clear();
            stubs = {{entry, X86FallbackReason::InterpreterOnly}};
            leaders = {entry};
            callees.clear();
            fn.direct_callees.clear();
        }
        for (uint32_t t : callees) Enqueue(t);

        // Basic blocks: a leader runs until a control transfer or the next leader.
        for (uint32_t lead : leaders) {
            X86BasicBlock b;
            b.start_va = lead;
            b.covered = Executed(lead);
            auto st = stubs.find(lead);
            if (st != stubs.end()) {
                b.end_va = lead;
                b.end = X86BlockEnd::Fallback;
                b.fallback_reason = st->second;
                ++fn.fallback_blocks;
                fn.blocks.emplace(lead, b);
                continue;
            }
            if (!code.count(lead)) continue;
            uint32_t cur = lead;
            for (;;) {
                const Insn& in = code.at(cur);
                ++b.instruction_count;
                const uint32_t next = cur + in.len;
                bool stop = true;
                switch (in.flow) {
                    case Flow::Jump:
                        b.end = in.tail ? X86BlockEnd::TailCall : X86BlockEnd::Jump;
                        b.successors = {in.target};
                        break;
                    case Flow::CondJump:
                        b.end = X86BlockEnd::CondJump;
                        b.successors = {in.target, next};
                        break;
                    case Flow::IndirectJump:
                        b.end = X86BlockEnd::IndirectJump;
                        b.successors = in.local_targets;
                        break;
                    case Flow::Call:
                        if (in.call_ret) { // fused push/transfer: R follows
                            b.end = X86BlockEnd::Jump;
                            b.successors = {in.call_ret};
                        } else {
                            stop = false;
                        }
                        break;
                    case Flow::Return:
                        b.end = X86BlockEnd::Return;
                        if (in.call_ret) b.successors = {in.call_ret};
                        break;
                    case Flow::ImportJump: b.end = X86BlockEnd::ImportJump; break;
                    default: stop = false; break;
                }
                if (!stop && (leaders.count(next) || !code.count(next))) {
                    b.end = X86BlockEnd::FallThrough;
                    b.successors = {next};
                    stop = true;
                }
                if (stop) {
                    b.end_va = next;
                    break;
                }
                cur = next;
            }
            fn.blocks.emplace(lead, b);
        }
        fn.instruction_count = static_cast<uint32_t>(code.size());
        cfg.functions.emplace(entry, std::move(fn));
        insns.emplace(entry, std::move(code));
        return true;
    }

    const PeImage& pe_;
    const LiftOptions& opt_;
    std::deque<uint32_t> queue_;
    std::set<uint32_t> known_;
};

// ---------------------------------------------------------------------------------------------
// C++ emission
// ---------------------------------------------------------------------------------------------

class Emitter {
public:
    Emitter(const ProgramBuilder& pb, LiftResult& res) : pb_(pb), cfg_(pb.cfg), res_(res) {}

    std::string Function(const X86FunctionCfg& fn) {
        const auto& code = pb_.insns.at(fn.entry_va);
        refs_.clear();
        std::vector<uint32_t> order{fn.entry_va};
        for (const auto& [va, b] : fn.blocks) {
            if (va != fn.entry_va) order.push_back(va);
        }
        std::vector<std::string> bodies;
        for (size_t k = 0; k < order.size(); ++k) {
            const uint32_t next_emitted = k + 1 < order.size() ? order[k + 1] : 0xFFFFFFFFu;
            bodies.push_back(Block(fn, fn.blocks.at(order[k]), code, next_emitted));
        }
        std::ostringstream out;
        const std::string verify = VerifyTables(fn, code, out);
        out << "void " << SubName(fn.entry_va) << "(macky_lifted::X86State& s) {\n"
            << "    MACKY_LX_ENTER;\n" // GPRs + guest base in locals, frame_esp = esp (LocalPrelude())
            << "    if (__builtin_expect(reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) < s.host_stack_guard, 0)) { MACKY_LX_SAVE; s.interp(s, "
            << H(fn.entry_va) << ", frame_esp); return; }\n";
        if (!verify.empty()) {
            // Code from LiftOptions::verify_ranges: this call runs in the interpreter unless guest
            // memory still holds the bytes it was lifted from.
            out << "    if (__builtin_expect(!code_matches(mem, " << verify << "), 0)) { MACKY_LX_SAVE; s.interp(s, "
                << H(fn.entry_va) << ", frame_esp); return; }\n";
        }
        for (size_t k = 0; k < order.size(); ++k) {
            if (refs_.count(order[k])) out << LabelName(order[k]) << ":\n";
            out << bodies[k];
        }
        out << "}\n\n";
        return out.str();
    }

private:
    // Byte tables for the instructions of fn inside verify_ranges (merged runs); returns the
    // code_matches arguments after `mem`, or "" when the function has none.
    std::string VerifyTables(const X86FunctionCfg& fn, const std::map<uint32_t, Insn>& code, std::ostringstream& out) {
        std::vector<std::pair<uint32_t, uint32_t>> runs; // [begin, end)
        for (const auto& [va, in] : code) {
            if (!pb_.InVerifyRange(va)) continue;
            if (!runs.empty() && va <= runs.back().second) runs.back().second = std::max(runs.back().second, va + in.len);
            else runs.push_back({va, va + in.len});
        }
        if (runs.empty()) return {};
        ++res_.verified_functions;
        const std::string tag = HexVa(fn.entry_va);
        std::ostringstream bytes, ranges;
        size_t n = 0;
        for (const auto& [b, e] : runs) {
            ranges << H(b) << ", " << (e - b) << "u, ";
            const uint8_t* p = pb_.Pe().DataAtVa(b, e - b);
            for (uint32_t i = 0; p && i < e - b; ++i) bytes << static_cast<unsigned>(p[i]) << (++n % 32 ? "," : ",\n");
        }
        out << "static const uint8_t kCode_" << tag << "[] = {\n" << bytes.str() << "};\n"
            << "static const uint32_t kCodeRuns_" << tag << "[] = {" << ranges.str() << "};\n";
        return "kCodeRuns_" + tag + ", " + std::to_string(runs.size()) + "u, kCode_" + tag;
    }

    // `from`: the start of the block that jumps. A jump back to it or before it closes a loop and
    // passes the preemption point first (MACKY_LX_PREEMPT), so no native loop keeps the other guest
    // threads (fibers on this host thread) off the CPU for longer than a host time slice.
    std::string JumpTo(const X86FunctionCfg& fn, uint32_t t, uint32_t from) {
        if (fn.blocks.count(t)) {
            refs_.insert(t);
            if (t <= from) {
                ++res_.preempt_points;
                return "{ MACKY_LX_PREEMPT; goto " + LabelName(t) + "; }";
            }
            return "goto " + LabelName(t) + ";";
        }
        if (cfg_.functions.count(t)) return "{ MACKY_LX_SAVE; " + SubName(t) + "(s); return; }";
        if (pb_.InBase(t)) return "{ MACKY_LX_SAVE; if (!base_call(&s, " + H(t) + ")) s.interp(s, " + H(t) + ", frame_esp); return; }";
        return "{ MACKY_LX_SAVE; s.interp(s, " + H(t) + ", frame_esp); return; }";
    }

    // Runs right after MACKY_LX_LOAD, so the locals equal s: the interpreter path returns without saving.
    static std::string RetCheck(uint32_t ret) {
        return " if (s.eip != " + H(ret) + ") { s.interp(s, s.eip, frame_esp); return; }";
    }

    std::string CallCode(const Insn& in) {
        const uint32_t ret = in.call_ret ? in.call_ret : in.va + in.len;
        const std::string R = H(ret);
        switch (in.call) {
            case CallKind::Direct:
                if (in.target == ret) return Push(32, R); // call $+5: get-EIP idiom
                if (cfg_.functions.count(in.target)) return Push(32, R) + " MACKY_LX_SAVE; " + SubName(in.target) + "(s); MACKY_LX_LOAD;" + RetCheck(ret);
                if (pb_.InBase(in.target))
                    return Push(32, R) + " MACKY_LX_SAVE; if (!base_call(&s, " + H(in.target) + ")) s.interp(s, " + H(in.target) + ", s.esp); MACKY_LX_LOAD;" + RetCheck(ret);
                return Push(32, R) + " MACKY_LX_SAVE; s.interp(s, " + H(in.target) + ", s.esp); MACKY_LX_LOAD;" + RetCheck(ret);
            case CallKind::Import:
                ++res_.wrapped_calls_resolved;
                if (!in.native.empty()) return in.native;
                return Push(32, R) + " MACKY_LX_SAVE; s.import_call(s, " + H(in.iat_va) + ", \"" + EscapeLiteral(in.import_name) + "\"); MACKY_LX_LOAD;";
            default: {
                ++res_.indirect_dispatch_sites;
                std::string sw;
                if (pb_.Edges()) {
                    for (uint32_t t : pb_.Edges()->IndirectTargets(in.edge_site ? in.edge_site : in.va)) {
                        if (cfg_.functions.count(t)) sw += "case " + H(t) + ": " + SubName(t) + "(s); break; ";
                    }
                }
                const std::string fallback = "if (!lifted_dispatch(s, t)) s.interp(s, t, s.esp);";
                std::string body = sw.empty() ? fallback : "switch (t) { " + sw + "default: " + fallback + " break; }";
                return "{ const uint32_t t = " + in.target_expr + "; " + Push(32, R) + " MACKY_LX_SAVE; " + body + " MACKY_LX_LOAD; }" + RetCheck(ret);
            }
        }
    }

    std::string Block(const X86FunctionCfg& fn, const X86BasicBlock& b, const std::map<uint32_t, Insn>& code,
                      uint32_t next_emitted) {
        std::ostringstream out;
        if (b.end == X86BlockEnd::Fallback) {
            ++res_.fallback_stubs;
            out << "    MACKY_LX_SAVE;\n"
                << "    s.interp(s, " << H(b.start_va) << ", frame_esp); // " << Reason(b.fallback_reason) << "\n"
                << "    return;\n";
            return out.str();
        }
        uint32_t steps = 0; // guest instructions: a fused push/transfer stands for two or three
        for (uint32_t k = 0, va = b.start_va; k < b.instruction_count; ++k) {
            const Insn& in = code.at(va);
            steps += 1u + in.extra_steps;
            va += in.len;
        }
        out << "    s.icount += " << steps << "u;\n";
        uint32_t cur = b.start_va;
        const Insn* last = nullptr;
        for (uint32_t k = 0; k < b.instruction_count; ++k) {
            const Insn& in = code.at(cur);
            last = &in;
            if (!in.code.empty()) out << "    " << in.code << "\n";
            if (in.flow == Flow::Call) out << "    " << CallCode(in) << "\n";
            cur += in.len;
        }
        auto fall = [&](uint32_t t) {
            if (t != next_emitted) out << "    " << JumpTo(fn, t, b.start_va) << "\n";
        };
        switch (b.end) {
            case X86BlockEnd::FallThrough:
                fall(b.end_va);
                break;
            case X86BlockEnd::Jump:
            case X86BlockEnd::TailCall:
                fall(last->flow == Flow::Call ? last->call_ret : last->target); // fused push/transfer: R
                break;
            case X86BlockEnd::CondJump:
                out << "    if (" << last->cond << ") " << JumpTo(fn, last->target, b.start_va) << "\n";
                fall(b.end_va);
                break;
            case X86BlockEnd::Return:
                if (last->call_ret) {
                    // Call-like RET: when the slot it pops is not this frame's return address and
                    // the next one points right after it, the popped target runs as a native call
                    // and the body goes on here once it returns. Otherwise a plain RET.
                    ++res_.call_like_returns;
                    out << "    { const uint32_t t = pop32(mem, esp); if (esp - 4u != frame_esp && read_u32(mem, esp) == "
                        << H(last->call_ret) << ") { MACKY_LX_SAVE; if (!lifted_dispatch(s, t)) s.interp(s, t, s.esp); MACKY_LX_LOAD;"
                        << RetCheck(last->call_ret) << " " << JumpTo(fn, last->call_ret, b.start_va) << " }\n"
                        << "      s.eip = t; MACKY_LX_SAVE; return; }\n";
                    break;
                }
                out << "    s.eip = pop32(mem, esp);";
                if (last->ret_imm) out << " esp += " << last->ret_imm << "u;";
                out << " MACKY_LX_SAVE; return;\n";
                break;
            case X86BlockEnd::ImportJump:
                ++res_.wrapped_calls_resolved;
                if (!last->native.empty()) {
                    out << "    { const uint32_t ra = pop32(mem, esp); " << last->native << " s.eip = ra; MACKY_LX_SAVE; }\n";
                } else {
                    out << "    { const uint32_t ra = read_u32(mem, esp); MACKY_LX_SAVE; s.import_call(s, " << H(last->iat_va) << ", \""
                        << EscapeLiteral(last->import_name) << "\"); s.eip = ra; }\n";
                }
                out << "    return;\n";
                break;
            case X86BlockEnd::IndirectJump: {
                ++res_.indirect_dispatch_sites;
                std::string sw;
                bool backward = false;
                for (uint32_t t : last->local_targets) {
                    refs_.insert(t);
                    sw += "case " + H(t) + ": goto " + LabelName(t) + "; ";
                    backward = backward || t <= b.start_va;
                }
                if (backward) { // a loop through a jump table: one preemption point before the switch
                    ++res_.preempt_points;
                    out << "    MACKY_LX_PREEMPT;\n";
                }
                for (uint32_t t : last->tail_targets) {
                    if (cfg_.functions.count(t)) sw += "case " + H(t) + ": MACKY_LX_SAVE; " + SubName(t) + "(s); return; ";
                }
                out << "    { const uint32_t t = " << last->target_expr << "; ";
                if (!sw.empty()) out << "switch (t) { " << sw << "default: break; } ";
                out << "MACKY_LX_SAVE; if (esp == frame_esp && lifted_dispatch(s, t)) return; s.interp(s, t, frame_esp); return; }\n";
                break;
            }
            case X86BlockEnd::Fallback:
                break;
        }
        return out.str();
    }

    static const char* Reason(X86FallbackReason r) {
        switch (r) {
            case X86FallbackReason::Uncovered: return "uncovered";
            case X86FallbackReason::Unsupported: return "unsupported opcode";
            case X86FallbackReason::OutsideImage: return "outside executable image";
            case X86FallbackReason::InterpreterOnly: return "interpreter-only instruction";
            default: return "fallback";
        }
    }

    const ProgramBuilder& pb_;
    const X86ProgramCfg& cfg_;
    LiftResult& res_;
    std::set<uint32_t> refs_;
};

bool NeedsVfs(const ProgramBuilder& pb) {
    for (const auto& [entry, code] : pb.insns) {
        for (const auto& [va, in] : code) {
            if (!in.native.empty()) return true;
        }
    }
    return false;
}

LiftResult LiftRoots(const PeImage& pe, const std::vector<uint32_t>& roots, const std::string& name,
                     const LiftOptions& options) {
    LiftResult res;
    ProgramBuilder pb(pe, options);
    if (roots.empty() || !pb.InExec(roots.front())) {
        res.error = "Entry point VA outside mapped sections";
        return res;
    }
    if (!pb.Build(roots)) {
        res.error = pb.cfg.error;
        res.unsupported_opcodes = pb.cfg.unsupported_opcodes;
        return res;
    }
    const X86ProgramCfg& cfg = pb.cfg;
    res.unsupported_opcodes = cfg.unsupported_opcodes;
    res.push_transfers = pb.push_transfers;

    std::ostringstream out;
    out << "// Generated by macky::X86StaticLifter: x86 -> C++17, compiled ahead-of-time to ARM64.\n";
    if (NeedsVfs(pb)) out << "#include \"macky/win32_vfs.hpp\"\n";
    out << X86StaticLifter::RuntimePrelude() << LocalPrelude() << "\n";
    out << "namespace {\n\n";
    for (const auto& [va, fn] : cfg.functions) out << "void " << SubName(va) << "(macky_lifted::X86State& s);\n";
    out << "bool lifted_dispatch(macky_lifted::X86State& s, uint32_t va);\n\n";

    Emitter em(pb, res);
    for (const auto& [va, fn] : cfg.functions) {
        out << em.Function(fn);
        res.basic_blocks_discovered += static_cast<uint32_t>(fn.blocks.size());
        auto entry_block = fn.blocks.find(va);
        if (entry_block != fn.blocks.end() && entry_block->second.end != X86BlockEnd::Fallback) {
            ++res.functions_lifted;
            res.instructions_lifted += fn.instruction_count;
        }
    }

    out << "bool lifted_dispatch(macky_lifted::X86State& s, uint32_t va) {\n"
        << "    switch (va) {\n";
    for (const auto& [va, fn] : cfg.functions) out << "        case " << H(va) << ": " << SubName(va) << "(s); return true;\n";
    out << "        default: (void)s; return false;\n"
        << "    }\n"
        << "}\n\n"
        << "} // namespace\n\n";

    const std::string root = SubName(cfg.root_va);
    out << "// Runs the lifted root with a sentinel return address (0) and returns eax.\n"
        << "extern \"C\" uint32_t " << name << "_with_state(macky_lifted::X86State* state) {\n"
        << "    state->push32(0u);\n"
        << "    " << root << "(*state);\n"
        << "    return state->eax;\n"
        << "}\n\n"
        << "extern \"C\" uint32_t " << name << "(uint8_t* guest_mem, uint32_t stack_top) {\n"
        << "    macky_lifted::X86State s;\n"
        << "    s.guest_mem = guest_mem;\n"
        << "    s.esp = stack_top;\n"
        << "    return " << name << "_with_state(&s);\n"
        << "}\n\n"
        << "// Runs the lifted function at va as if CALLed (return address already pushed); false if unknown.\n"
        << "extern \"C\" bool " << name << "_call(macky_lifted::X86State* state, uint32_t va) {\n"
        << "    return lifted_dispatch(*state, va);\n"
        << "}\n";

    res.cpp_source = out.str();
    res.success = true;
    return res;
}

LiftedModuleSources LiftModuleChunks(const PeImage& pe, const std::vector<uint32_t>& roots, const LiftOptions& options,
                                     size_t per_chunk) {
    LiftedModuleSources mod;
    LiftResult& res = mod.stats;
    ProgramBuilder pb(pe, options);
    if (roots.empty() || !pb.InExec(roots.front())) {
        mod.error = "Entry point VA outside mapped sections";
        return mod;
    }
    if (!std::is_sorted(options.base_entries.begin(), options.base_entries.end())) {
        mod.error = "base_entries must be sorted";
        return mod;
    }
    const bool complement = !options.base_entries.empty();
    if (!pb.Build(roots)) {
        mod.error = pb.cfg.error;
        res.unsupported_opcodes = pb.cfg.unsupported_opcodes;
        return mod;
    }
    const X86ProgramCfg& cfg = pb.cfg;
    res.unsupported_opcodes = cfg.unsupported_opcodes;
    res.push_transfers = pb.push_transfers;
    per_chunk = std::max<size_t>(per_chunk, 1);

    // Functions live in a named namespace (external linkage across chunks); the module is built
    // with -fvisibility=hidden, so only the extern "C" ABI below leaves the .dylib.
    std::ostringstream hdr;
    hdr << "// Generated by macky::X86StaticLifter::LiftModule: x86 -> C++17, compiled ahead-of-time to ARM64.\n"
        << "#pragma once\n";
    if (NeedsVfs(pb)) hdr << "#include \"macky/win32_vfs.hpp\"\n";
    hdr << X86StaticLifter::RuntimePrelude() << LocalPrelude() << "\n"
        << "namespace macky_module {\n\n";
    for (const auto& [va, fn] : cfg.functions) hdr << "void " << SubName(va) << "(macky_lifted::X86State& s);\n";
    hdr << "bool lifted_dispatch(macky_lifted::X86State& s, uint32_t va);\n";
    if (complement) hdr << "extern bool (*base_call)(macky_lifted::X86State*, uint32_t va); // the base module's macky_module_call\n";
    hdr << "\n} // namespace macky_module\n";
    mod.common_header = hdr.str();

    Emitter em(pb, res);
    std::ostringstream chunk;
    size_t in_chunk = 0;
    auto flush = [&]() {
        if (in_chunk == 0) return;
        chunk << "} // namespace macky_module\n";
        mod.chunks.push_back(chunk.str());
        chunk.str(std::string());
        in_chunk = 0;
    };
    for (const auto& [va, fn] : cfg.functions) {
        if (in_chunk == 0) chunk << "#include \"module_common.hpp\"\n\nnamespace macky_module {\n\n";
        chunk << em.Function(fn);
        res.basic_blocks_discovered += static_cast<uint32_t>(fn.blocks.size());
        auto entry_block = fn.blocks.find(va);
        if (entry_block != fn.blocks.end() && entry_block->second.end != X86BlockEnd::Fallback) {
            ++res.functions_lifted;
            res.instructions_lifted += fn.instruction_count;
            mod.entries.push_back(va); // std::map order: already sorted
        }
        if (++in_chunk == per_chunk) flush();
    }
    flush();

    std::ostringstream disp;
    // lifted_dispatch: a sorted table and a binary search, not a switch. clang -O2 took 17 min on the
    // 124k-case switch of a whole Sims2EP9 .text (macky_recomp --static); the table compiles in seconds.
    disp << "#include \"module_common.hpp\"\n\n"
         << "namespace macky_module {\n\n";
    if (complement) {
        disp << "static bool NoBase(macky_lifted::X86State*, uint32_t) { return false; }\n"
             << "bool (*base_call)(macky_lifted::X86State*, uint32_t va) = &NoBase;\n\n";
    }
    if (cfg.functions.empty()) {
        disp << "bool lifted_dispatch(macky_lifted::X86State& s, uint32_t va) { (void)s; (void)va; return false; }\n\n";
    } else {
        disp << "using LiftedFn = void (*)(macky_lifted::X86State&);\n"
             << "const uint32_t kFnVas[] = {\n";
        for (const auto& [va, fn] : cfg.functions) disp << "    " << H(va) << ",\n";
        disp << "};\n"
             << "const LiftedFn kFns[] = {\n";
        for (const auto& [va, fn] : cfg.functions) disp << "    &" << SubName(va) << ",\n";
        disp << "};\n\n"
             << "bool lifted_dispatch(macky_lifted::X86State& s, uint32_t va) {\n"
             << "    size_t lo = 0, hi = sizeof(kFnVas) / sizeof(kFnVas[0]);\n"
             << "    while (lo < hi) {\n"
             << "        const size_t mid = lo + (hi - lo) / 2;\n"
             << "        if (kFnVas[mid] < va) lo = mid + 1; else hi = mid;\n"
             << "    }\n"
             << "    if (lo == sizeof(kFnVas) / sizeof(kFnVas[0]) || kFnVas[lo] != va) return "
             << (complement ? "base_call(&s, va)" : "false") << ";\n"
             << "    kFns[lo](s);\n"
             << "    return true;\n"
             << "}\n\n";
    }
    disp << "const uint32_t kEntries[] = {\n";
    for (uint32_t va : mod.entries) disp << "    " << H(va) << ",\n";
    disp << "    0u, // keeps the array non-empty\n"
         << "};\n\n"
         << "} // namespace macky_module\n\n"
         << "#define MACKY_MODULE_EXPORT extern \"C\" __attribute__((visibility(\"default\")))\n"
         << "MACKY_MODULE_EXPORT uint32_t macky_module_abi_version() { return " << H(X86StaticLifter::ModuleAbiVersion()) << "; }\n"
         << "MACKY_MODULE_EXPORT uint32_t macky_module_image_hash() { return " << H(X86StaticLifter::ImageCodeHash(pe)) << "; }\n"
         << "MACKY_MODULE_EXPORT size_t macky_module_entry_count() { return " << mod.entries.size() << "u; }\n"
         << "MACKY_MODULE_EXPORT const uint32_t* macky_module_entries() { return macky_module::kEntries; }\n"
         << "// Runs the lifted function at va as if CALLed (return address already pushed); false if unknown.\n"
         << "MACKY_MODULE_EXPORT bool macky_module_call(macky_lifted::X86State* state, uint32_t va) {\n"
         << "    return macky_module::lifted_dispatch(*state, va);\n"
         << "}\n";
    if (complement) {
        disp << "MACKY_MODULE_EXPORT uint32_t macky_module_base_hash() { return "
             << H(X86StaticLifter::EntriesHash(options.base_entries.data(), options.base_entries.size())) << "; }\n"
             << "MACKY_MODULE_EXPORT void macky_module_set_base(bool (*call)(macky_lifted::X86State*, uint32_t)) {\n"
             << "    macky_module::base_call = call ? call : &macky_module::NoBase;\n"
             << "}\n";
    }
    mod.dispatch_source = disp.str();
    mod.cfg = std::move(pb.cfg);
    mod.success = true;
    return mod;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// X86StaticLifter
// ---------------------------------------------------------------------------------------------

LiftResult X86StaticLifter::LiftEntryFunction(const PeImage& pe, const std::string& function_name,
                                              const LiftOptions& options) {
    return LiftAtVa(pe, pe.EntryPointVa(), function_name, options);
}

LiftResult X86StaticLifter::LiftAtVa(const PeImage& pe, uint32_t start_va, const std::string& function_name,
                                     const LiftOptions& options) {
    std::vector<uint32_t> roots{start_va};
    roots.insert(roots.end(), options.extra_roots.begin(), options.extra_roots.end());
    return LiftRoots(pe, roots, function_name, options);
}

LiftResult X86StaticLifter::LiftProgram(const PeImage& pe, const std::string& function_name,
                                        const LiftOptions& options) {
    std::vector<uint32_t> roots{pe.EntryPointVa()};
    if (options.seed_from_coverage && options.coverage) {
        ProgramBuilder probe(pe, options);
        for (uint32_t f : options.coverage->CalledFunctions()) {
            if (probe.InExec(f)) roots.push_back(f);
        }
    }
    roots.insert(roots.end(), options.extra_roots.begin(), options.extra_roots.end());
    return LiftRoots(pe, roots, function_name, options);
}

LiftedModuleSources X86StaticLifter::LiftModule(const PeImage& pe, const std::vector<uint32_t>& roots,
                                                const LiftOptions& options, size_t functions_per_chunk) {
    return LiftModuleChunks(pe, roots, options, functions_per_chunk);
}

uint32_t X86StaticLifter::EntriesHash(const uint32_t* entries, size_t count) {
    uint32_t h = 2166136261u; // FNV-1a over the little-endian VAs
    for (size_t i = 0; i < count; ++i) {
        for (int shift = 0; shift < 32; shift += 8) h = (h ^ ((entries[i] >> shift) & 0xFFu)) * 16777619u;
    }
    return h;
}

uint32_t X86StaticLifter::ModuleAbiVersion() {
    static const uint32_t version = [] {
        uint32_t h = 2166136261u; // FNV-1a over the prelude text
        for (unsigned char c : RuntimePrelude()) h = (h ^ c) * 16777619u;
        return h;
    }();
    return version;
}

uint32_t X86StaticLifter::ImageCodeHash(const PeImage& pe) {
    uint32_t h = 2166136261u;
    auto mix = [&h](uint32_t v) {
        for (int i = 0; i < 4; ++i) h = (h ^ ((v >> (8 * i)) & 0xFFu)) * 16777619u;
    };
    mix(pe.ImageBase());
    for (const auto& sec : pe.Sections()) {
        if (!(sec.characteristics & 0x20000020u) || sec.raw_size == 0) continue; // MEM_EXECUTE | CNT_CODE
        const uint8_t* p = pe.DataAtVa(pe.ImageBase() + sec.virtual_address, sec.raw_size);
        if (!p) continue;
        mix(sec.virtual_address);
        for (uint32_t i = 0; i < sec.raw_size; ++i) h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

X86InsnShape X86DecodeShape(const PeImage& pe, uint32_t va) {
    X86InsnShape out;
    using K = X86InsnShape::Kind;
    const Insn in = Decoder(pe, va).Run();
    if (in.fallback != X86FallbackReason::None) {
        if (in.fallback != X86FallbackReason::InterpreterOnly) return out;
        const uint8_t* p = pe.DataAtVa(va, 2);
        if (!p) return out;
        if (p[0] == 0x0F && (p[1] == 0xA2 || p[1] == 0x31)) { // cpuid, rdtsc: the interpreter runs them, then on
            out.kind = K::Next;
            out.len = 2;
            return out;
        }
        out.kind = K::Stop; // int3 padding, hlt, ud2, int n...: this path ends here
        out.len = 1;
        return out;
    }
    out.len = in.len;
    out.target = in.target;
    switch (in.flow) {
        case Flow::Next: out.kind = K::Next; break;
        case Flow::Call:
            if (in.call == CallKind::Direct) out.kind = in.target == va + in.len ? K::Next : K::Call; // call $+5: get-pc
            else out.kind = in.call == CallKind::Import ? K::ImportCall : K::IndirectCall;
            break;
        case Flow::Jump: out.kind = K::Jump; break;
        case Flow::CondJump: out.kind = K::CondJump; break;
        case Flow::IndirectJump: out.kind = K::IndirectJump; break;
        case Flow::Return: out.kind = K::Return; break;
        case Flow::ImportJump: out.kind = K::ImportJump; break;
    }
    return out;
}

uint32_t X86JumpTableBound(const PeImage& pe, uint32_t jmp_va) {
    const uint8_t* j = pe.DataAtVa(jmp_va, 3);
    if (!j || j[0] != 0xFF || j[1] != 0x24 || (j[2] & 0xC7u) != 0x85u) return 0;
    const uint32_t idx = (j[2] >> 3) & 7u;
    // The conditional jump to the default case: ja rel8 (77) or ja rel32 (0F 87).
    uint32_t cmp_end = 0;
    if (const uint8_t* q = pe.DataAtVa(jmp_va - 2, 2); q && q[0] == 0x77) cmp_end = jmp_va - 2;
    else if (const uint8_t* q6 = pe.DataAtVa(jmp_va - 6, 2); q6 && q6[0] == 0x0F && q6[1] == 0x87) cmp_end = jmp_va - 6;
    if (!cmp_end) return 0;
    uint32_t n = 0;
    bool found = false;
    if (const uint8_t* c = pe.DataAtVa(cmp_end - 3, 3); c && c[0] == 0x83 && c[1] == (0xF8u | idx)) { // cmp r32, imm8
        n = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(c[2])));
        found = true;
    } else if (const uint8_t* c6 = pe.DataAtVa(cmp_end - 6, 6); c6 && c6[0] == 0x81 && c6[1] == (0xF8u | idx)) { // cmp r32, imm32
        std::memcpy(&n, c6 + 2, 4);
        found = true;
    } else if (const uint8_t* c5 = pe.DataAtVa(cmp_end - 5, 5); c5 && idx == 0 && c5[0] == 0x3D) { // cmp eax, imm32
        std::memcpy(&n, c5 + 1, 4);
        found = true;
    }
    if (!found || n >= 4096) return 0;
    return n + 1;
}

X86ProgramCfg X86StaticLifter::BuildCfg(const PeImage& pe, const std::vector<uint32_t>& roots,
                                        const LiftOptions& options) {
    ProgramBuilder pb(pe, options);
    if (roots.empty()) {
        pb.cfg.error = "No roots";
        return pb.cfg;
    }
    pb.Build(roots);
    return pb.cfg;
}

} // namespace macky
