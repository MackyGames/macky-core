#include "macky/d3d12/d3d12_pso_key.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <iterator>
#include <vector>

namespace macky::d3d12 {

namespace {

constexpr size_t kStateWords = sizeof(D3D12PsoState) / 4;

uint64_t Fnv64(std::string_view s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c : s) { h ^= c; h *= 0x100000001b3ull; }
    return h;
}

inline uint64_t SplitMix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

void PutHex(std::string& out, uint64_t v) {
    char buf[20];
    const auto r = std::to_chars(buf, buf + sizeof(buf), v, 16);
    out.append(buf, r.ptr);
}

bool GetHex(std::string_view s, uint64_t* v) {
    if (s.empty() || s.size() > 16) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), *v, 16);
    return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

std::vector<std::string_view> Split(std::string_view s, char sep) {
    std::vector<std::string_view> f;
    size_t at = 0;
    while (true) {
        const size_t n = s.find(sep, at);
        f.push_back(s.substr(at, n == std::string_view::npos ? std::string_view::npos : n - at));
        if (n == std::string_view::npos) break;
        at = n + 1;
    }
    return f;
}

} // namespace

uint32_t SemanticHash(std::string_view name) {
    uint32_t h = 2166136261u;
    for (unsigned char c : name) {
        h ^= static_cast<uint8_t>(std::toupper(c));
        h *= 16777619u;
    }
    return h;
}

void NormalizePsoState(D3D12PsoState* s) {
    if (s->compute) {   // a compute PSO has no graphics state at all
        *s = D3D12PsoState{};
        s->compute = 1;
        return;
    }
    s->num_render_targets = std::min<uint32_t>(s->num_render_targets, 8);
    if (!s->independent_blend)
        for (uint32_t i = 1; i < 8; ++i) s->blend[i] = s->blend[0];
    s->independent_blend = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        D3D12PsoBlend& b = s->blend[i];
        if (i >= s->num_render_targets) {
            b = {};
            s->rtv_formats[i] = 0;
            continue;
        }
        if (!b.enable) b.src = b.dst = b.op = b.src_alpha = b.dst_alpha = b.op_alpha = 0;
        if (!b.logic_enable) b.logic_op = 0;
    }
    if (!s->depth_enable) s->depth_write_mask = s->depth_func = 0;
    if (!s->stencil_enable) {
        s->stencil_read_mask = s->stencil_write_mask = 0;
        std::fill(std::begin(s->front_face), std::end(s->front_face), 0u);
        std::fill(std::begin(s->back_face), std::end(s->back_face), 0u);
    }
    s->num_elements = std::min<uint32_t>(s->num_elements, kPsoMaxInputElements);
    for (uint32_t i = s->num_elements; i < kPsoMaxInputElements; ++i) s->elements[i] = {};
    for (uint32_t i = 0; i < s->num_elements; ++i)
        if (!s->elements[i].per_instance) s->elements[i].step_rate = 0;
}

size_t D3D12PsoKeyHash::operator()(const D3D12PsoKey& k) const {
    uint64_t words[sizeof(D3D12PsoKey) / 8];
    std::memcpy(words, &k, sizeof(words));
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint64_t w : words) h = SplitMix64(h ^ w);
    return static_cast<size_t>(h);
}
static_assert(sizeof(D3D12PsoKey) % 8 == 0, "D3D12PsoKey is hashed in 64-bit words");

std::string FormatPsoKey(const D3D12PsoKey& key) {
    std::string out = "D" + std::to_string(kPsoKeyFormatD3D12) + "\t";
    out += key.state.compute ? "c\t" : "g\t";
    for (int i = 0; i < 5; ++i) {
        if (i) out += ',';
        PutHex(out, key.shaders[i]);
    }
    out += '\t';
    PutHex(out, key.root_signature);
    out += '\t';
    uint32_t w[kStateWords];
    std::memcpy(w, &key.state, sizeof(w));
    size_t n = kStateWords;
    while (n > 0 && w[n - 1] == 0) --n;
    for (size_t i = 0; i < n; ++i) {
        if (i) out += '.';
        PutHex(out, w[i]);
    }
    if (n == 0) out += '-';
    out += '\t';
    PutHex(out, Fnv64(out));
    return out;
}

bool ParsePsoKey(std::string_view line, D3D12PsoKey* out) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    const size_t last = line.rfind('\t');
    if (last == std::string_view::npos) return false;
    uint64_t check = 0;
    if (!GetHex(line.substr(last + 1), &check) || check != Fnv64(line.substr(0, last + 1))) return false;
    const auto f = Split(line.substr(0, last), '\t');
    if (f.size() != 5 || f[0] != "D" + std::to_string(kPsoKeyFormatD3D12) || (f[1] != "g" && f[1] != "c")) return false;
    D3D12PsoKey k;
    const auto sh = Split(f[2], ',');
    if (sh.size() != 5) return false;
    for (int i = 0; i < 5; ++i)
        if (!GetHex(sh[i], &k.shaders[i])) return false;
    if (!GetHex(f[3], &k.root_signature)) return false;
    uint32_t w[kStateWords] = {};
    if (f[4] != "-") {
        const auto ws = Split(f[4], '.');
        if (ws.size() > kStateWords) return false;
        for (size_t i = 0; i < ws.size(); ++i) {
            uint64_t v = 0;
            if (!GetHex(ws[i], &v) || v > 0xFFFFFFFFull) return false;
            w[i] = static_cast<uint32_t>(v);
        }
    }
    std::memcpy(&k.state, w, sizeof(w));
    if ((f[1] == "c") != (k.state.compute != 0)) return false;
    *out = k;
    return true;
}

namespace {

// The largest value of each state word, in the order of D3D12PsoState.
const uint32_t* StateLimits() {
    static const auto limits = [] {
        constexpr uint32_t kAny = 0xFFFFFFFFu;   // bit masks, signed numbers and floats
        std::vector<uint32_t> m = {1, 4, 8};   // compute, topology type, render targets
        m.insert(m.end(), 9, 0xFF);   // DXGI_FORMAT of the targets and of the depth buffer
        m.insert(m.end(), {32, kAny, kAny, 1, 1});   // samples, quality (the standard patterns are 0xFFFFFFFF), mask, flags
        for (int i = 0; i < 8; ++i) m.insert(m.end(), {1, 0xFF, 0xFF, 5, 0xFF, 0xFF, 5, 0xF, 1, 15});
        m.insert(m.end(), {3, 3, 1, kAny, kAny, kAny, 1, 1, 1, 16, 1});   // rasterizer
        m.insert(m.end(), {1, 1, 8, 1, 0xFF, 0xFF});   // depth, stencil
        m.insert(m.end(), 8, 8);   // stencil operations and functions
        m.insert(m.end(), {2, kPsoMaxInputElements});   // strip cut, input elements
        for (uint32_t i = 0; i < kPsoMaxInputElements; ++i) m.insert(m.end(), {kAny, 0xFF, 0xFF, 31, 0xFFFF, 1, 0xFFFF});
        return m;
    }();
    static_assert(kStateWords == 236, "D3D12PsoState changed: StateLimits, the Worker and kPsoKeyFormatD3D12 follow it");
    return limits.data();
}

} // namespace

bool IsShareablePsoKey(const D3D12PsoKey& key) {
    D3D12PsoState normal = key.state;
    NormalizePsoState(&normal);
    if (std::memcmp(&normal, &key.state, sizeof(normal)) != 0 || !key.shaders[0]) return false;
    if (key.state.compute && std::any_of(key.shaders + 1, key.shaders + 5, [](uint64_t h) { return h != 0; })) return false;
    uint32_t w[kStateWords];
    std::memcpy(w, &key.state, sizeof(w));
    const uint32_t* limits = StateLimits();
    for (size_t i = 0; i < kStateWords; ++i)
        if (w[i] > limits[i]) return false;
    return true;
}

bool ParseShareablePsoLine(std::string_view line, D3D12PsoKey* out) {
    return ParsePsoKey(line, out) && IsShareablePsoKey(*out) && FormatPsoKey(*out) == line;
}

} // namespace macky::d3d12
