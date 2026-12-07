// Windows cursor files (.cur/.ico/.ani) and the guest -> host cursor slot (macky/host_cursor.hpp).
// Shared by the x86 and x64 USER32 shims and the D3D9 device cursor; moved out of
// x86_shims_win32_ui.cpp so the x64 executor publishes through the same slot.

#include "macky/host_cursor.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace macky {

namespace {
// ---------------------------------------------------------------------------------------------
// Windows cursor files (.cur/.ico/.ani)
// ---------------------------------------------------------------------------------------------
uint16_t Rd16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t Rd32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// One ICONDIR image: BITMAPINFOHEADER (height = XOR + AND), optional palette, XOR rows, AND rows,
// both bottom-up with rows padded to 32 bits.
bool DecodeIconDib(const uint8_t* p, size_t n, uint32_t hot_x, uint32_t hot_y, bool is_icon, DecodedWinCursor& out) {
    if (n < 40) return false;
    const uint32_t hs = Rd32(p);
    if (hs < 40 || hs > n) return false; // 40 = BITMAPINFOHEADER; V4/V5 headers are larger
    const int32_t w = static_cast<int32_t>(Rd32(p + 4));
    const int32_t h2 = static_cast<int32_t>(Rd32(p + 8));
    const uint16_t bpp = Rd16(p + 14);
    const uint32_t comp = Rd32(p + 16);
    const uint32_t clr_used = Rd32(p + 32);
    if (comp != 0) return false; // BI_RGB only
    const int32_t h = (h2 < 0 ? -h2 : h2) / 2;
    if (w <= 0 || w > 256 || h <= 0 || h > 256) return false;
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 24 && bpp != 32) return false;
    const uint32_t ncolors = bpp <= 8 ? (clr_used ? std::min<uint32_t>(clr_used, 1u << bpp) : (1u << bpp)) : 0u;
    const size_t pal_off = hs;
    const size_t xor_off = pal_off + static_cast<size_t>(ncolors) * 4u;
    const size_t xor_stride = ((static_cast<size_t>(w) * bpp + 31u) / 32u) * 4u;
    const size_t and_stride = ((static_cast<size_t>(w) + 31u) / 32u) * 4u;
    const size_t and_off = xor_off + xor_stride * static_cast<size_t>(h);
    if (and_off + and_stride * static_cast<size_t>(h) > n) return false;

    const uint32_t uw = static_cast<uint32_t>(w), uh = static_cast<uint32_t>(h);
    out.image.width = uw;
    out.image.height = uh;
    out.image.hot_x = std::min(hot_x, uw - 1u);
    out.image.hot_y = std::min(hot_y, uh - 1u);
    out.monochrome = bpp == 1;
    out.is_icon = is_icon;
    out.and_mask.assign(static_cast<size_t>(uw) * uh, 0);
    out.xor_bgra.assign(static_cast<size_t>(uw) * uh, 0);
    bool any_alpha = false;
    for (uint32_t y = 0; y < uh; ++y) {
        const uint8_t* xr = p + xor_off + xor_stride * (uh - 1u - y); // bottom-up -> top-down
        const uint8_t* ar = p + and_off + and_stride * (uh - 1u - y);
        for (uint32_t x = 0; x < uw; ++x) {
            uint32_t c = 0;
            if (bpp <= 8) {
                uint32_t idx = 0;
                if (bpp == 1) idx = (xr[x >> 3] >> (7u - (x & 7u))) & 1u;
                else if (bpp == 4) idx = (x & 1u) ? (xr[x >> 1] & 0x0Fu) : (xr[x >> 1] >> 4);
                else idx = xr[x];
                if (idx < ncolors) {
                    const uint8_t* e = p + pal_off + idx * 4u;
                    c = (static_cast<uint32_t>(e[2]) << 16) | (static_cast<uint32_t>(e[1]) << 8) | e[0];
                }
            } else if (bpp == 24) {
                const uint8_t* e = xr + x * 3u;
                c = (static_cast<uint32_t>(e[2]) << 16) | (static_cast<uint32_t>(e[1]) << 8) | e[0];
            } else {
                const uint8_t* e = xr + x * 4u;
                c = (static_cast<uint32_t>(e[3]) << 24) | (static_cast<uint32_t>(e[2]) << 16) |
                    (static_cast<uint32_t>(e[1]) << 8) | e[0];
                any_alpha = any_alpha || e[3] != 0;
            }
            const size_t i = static_cast<size_t>(y) * uw + x;
            out.xor_bgra[i] = c;
            out.and_mask[i] = static_cast<uint8_t>((ar[x >> 3] >> (7u - (x & 7u))) & 1u);
        }
    }

    // Host RGBA: a 32-bit image with alpha uses it; otherwise the classic AND/XOR rule
    // (AND 0 -> XOR color, AND 1 + XOR 0 -> transparent, AND 1 + XOR != 0 -> inverts the screen,
    // which a color cursor cannot express: drawn opaque black so outlines stay visible).
    out.image.rgba.assign(static_cast<size_t>(uw) * uh * 4u, 0);
    for (size_t i = 0; i < out.xor_bgra.size(); ++i) {
        const uint32_t c = out.xor_bgra[i];
        uint8_t* d = &out.image.rgba[i * 4u];
        uint8_t a = 0;
        uint32_t rgb = c & 0x00FFFFFFu;
        if (any_alpha) {
            a = static_cast<uint8_t>(c >> 24);
        } else if (!out.and_mask[i]) {
            a = 0xFF;
        } else if (rgb != 0) {
            a = 0xFF;
            rgb = 0;
        }
        d[0] = static_cast<uint8_t>(rgb >> 16);
        d[1] = static_cast<uint8_t>(rgb >> 8);
        d[2] = static_cast<uint8_t>(rgb);
        d[3] = a;
    }
    return true;
}

bool DecodeIconDir(const uint8_t* d, size_t n, DecodedWinCursor& out) {
    if (n < 6 || Rd16(d) != 0) return false;
    const uint16_t type = Rd16(d + 2);
    const uint16_t count = Rd16(d + 4);
    if ((type != 1 && type != 2) || count == 0 || 6u + 16u * static_cast<size_t>(count) > n) return false;
    // Closest to the 32x32 system cursor size, then most bits per pixel.
    int best = -1;
    long best_dist = 0;
    uint16_t best_bpp = 0;
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* e = d + 6 + 16 * i;
        const uint32_t off = Rd32(e + 12);
        if (off >= n || n - off < 40 || Rd32(d + off) < 40) continue; // PNG entries start with \x89PNG
        const long ew = e[0] ? e[0] : 256, eh = e[1] ? e[1] : 256;
        const long dist = std::labs(ew - 32) + std::labs(eh - 32);
        const uint16_t bpp = Rd16(d + off + 14);
        if (best < 0 || dist < best_dist || (dist == best_dist && bpp > best_bpp)) {
            best = i; best_dist = dist; best_bpp = bpp;
        }
    }
    if (best < 0) return false;
    const uint8_t* e = d + 6 + 16 * best;
    const uint32_t off = Rd32(e + 12);
    const uint32_t sz = Rd32(e + 8);
    const size_t avail = std::min<size_t>(n - off, sz ? sz : n - off);
    const bool is_icon = type == 1;
    // CURSORDIRENTRY reuses wPlanes/wBitCount as the hotspot; icons are hit at their center.
    const uint32_t hx = is_icon ? (e[0] ? e[0] : 256u) / 2u : Rd16(e + 4);
    const uint32_t hy = is_icon ? (e[1] ? e[1] : 256u) / 2u : Rd16(e + 6);
    return DecodeIconDib(d + off, avail, hx, hy, is_icon, out);
}

// RIFF "ACON": "anih" (header: jifRate at +28), optional "rate" (jiffies per step) and "seq "
// (frame index per step), and LIST "fram" with one "icon" chunk per frame, each a complete
// .cur/.ico file. Without "seq " the steps are the frames in order; without "rate" every step lasts
// jifRate. A jiffy is 1/60 s. The first step is also the static image.
bool DecodeAni(const uint8_t* d, size_t n, DecodedWinCursor& out) {
    if (n < 12 || std::memcmp(d, "RIFF", 4) != 0 || std::memcmp(d + 8, "ACON", 4) != 0) return false;
    uint32_t default_jif = 10; // the Windows default
    std::vector<uint32_t> rates, seq;
    std::vector<DecodedWinCursor> frames;
    size_t pos = 12;
    while (pos + 8 <= n) {
        const uint8_t* id = d + pos;
        size_t len = Rd32(d + pos + 4);
        const size_t body = pos + 8;
        if (len > n - body) len = n - body;
        if (std::memcmp(id, "anih", 4) == 0 && len >= 32) {
            default_jif = Rd32(d + body + 28);
        } else if (std::memcmp(id, "rate", 4) == 0) {
            for (size_t i = 0; i + 4 <= len; i += 4) rates.push_back(Rd32(d + body + i));
        } else if (std::memcmp(id, "seq ", 4) == 0) {
            for (size_t i = 0; i + 4 <= len; i += 4) seq.push_back(Rd32(d + body + i));
        } else if (std::memcmp(id, "LIST", 4) == 0 && len >= 4 && std::memcmp(d + body, "fram", 4) == 0) {
            size_t ip = body + 4;
            const size_t end = body + len;
            while (ip + 8 <= end) {
                size_t ilen = Rd32(d + ip + 4);
                if (ilen > end - (ip + 8)) ilen = end - (ip + 8);
                if (std::memcmp(d + ip, "icon", 4) == 0) {
                    DecodedWinCursor f;
                    if (DecodeIconDir(d + ip + 8, ilen, f)) frames.push_back(std::move(f));
                    else frames.emplace_back(); // keep indexes aligned with "seq "
                }
                ip += 8 + ilen + (ilen & 1u);
            }
        }
        pos = body + len + (len & 1u);
    }
    size_t first = frames.size();
    for (size_t i = 0; i < frames.size(); ++i)
        if (frames[i].image.width) { first = i; break; }
    if (first == frames.size()) return false;
    const size_t nsteps = seq.empty() ? frames.size() : seq.size();
    std::vector<DecodedWinCursor::Step> steps;
    size_t base = first; // the frame of the first step is the static image (GetIconInfo, 1-frame case)
    for (size_t st = 0; st < nsteps; ++st) {
        const size_t fi = seq.empty() ? st : seq[st];
        if (fi >= frames.size() || !frames[fi].image.width) continue;
        if (steps.empty()) base = fi;
        const uint32_t jif = st < rates.size() ? rates[st] : default_jif;
        DecodedWinCursor::Step step;
        step.image = frames[fi].image;
        step.ms = std::max<uint32_t>(1u, static_cast<uint32_t>((static_cast<uint64_t>(jif) * 1000u + 30u) / 60u));
        steps.push_back(std::move(step));
    }
    out = std::move(frames[base]);
    if (steps.size() > 1) out.steps = std::move(steps);
    return true;
}


// Host slot: the two guest layers (see host_cursor.hpp) and the state composed from them.
struct CursorLayer {
    HostCursorImage image;
    std::vector<DecodedWinCursor::Step> steps; // animated cursor (USER32 layer only)
    uint32_t system_id = kIdcArrow;            // system cursor shown while has_image == false
    bool has_image = false;
    bool visible = false;
};
std::mutex g_host_cursor_mu;
CursorLayer g_user32_layer{{}, {}, kIdcArrow, false, true};
CursorLayer g_d3d_layer;          // device cursor: hidden until ShowCursor(TRUE)
bool g_d3d_owns = false;          // the last writer was the device cursor (it wins while shown)
bool g_custom_published = false;  // the game has published a cursor of its own (either layer)
HostCursorState g_host_cursor;
std::atomic<uint64_t> g_host_cursor_seq{0};
std::atomic<uint64_t> g_d3d_generation{0};

bool SameImage(const HostCursorImage& a, const HostCursorImage& b) {
    return a.width == b.width && a.height == b.height && a.hot_x == b.hot_x && a.hot_y == b.hot_y && a.rgba == b.rgba;
}

bool SameSteps(const std::vector<DecodedWinCursor::Step>& a, const std::vector<DecodedWinCursor::Step>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].ms != b[i].ms || !SameImage(a[i].image, b[i].image)) return false;
    return true;
}

// Recomposes the published slot; bumps seq only when what the host shows changes. Caller holds
// g_host_cursor_mu.
void ComposeHostCursorLocked() {
    HostCursorState next;
    if (g_d3d_owns && g_d3d_layer.visible && g_d3d_layer.has_image) {
        next.custom = true;
        next.image = g_d3d_layer.image;
        next.visible = true;
    } else {
        next.custom = g_user32_layer.has_image;
        if (next.custom) {
            next.image = g_user32_layer.image;
            next.steps = g_user32_layer.steps;
        } else {
            next.system_id = g_user32_layer.system_id;
        }
        next.visible = g_user32_layer.visible || !g_custom_published;
    }
    if (next.custom == g_host_cursor.custom && next.visible == g_host_cursor.visible &&
        (next.custom ? (SameImage(next.image, g_host_cursor.image) && SameSteps(next.steps, g_host_cursor.steps))
                     : next.system_id == g_host_cursor.system_id))
        return;
    next.seq = g_host_cursor_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
    g_host_cursor = std::move(next);
}
} // namespace

bool DecodeWindowsCursor(const uint8_t* data, size_t size, DecodedWinCursor& out) {
    out = DecodedWinCursor{};
    if (!data || size < 6) return false;
    if (size >= 12 && std::memcmp(data, "RIFF", 4) == 0) return DecodeAni(data, size, out);
    return DecodeIconDir(data, size, out);
}

void PublishHostCursor(const HostCursorImage* image, bool visible) {
    std::lock_guard<std::mutex> lock(g_host_cursor_mu);
    g_user32_layer.has_image = image != nullptr;
    g_user32_layer.image = image ? *image : HostCursorImage{};
    g_user32_layer.steps.clear();
    g_user32_layer.system_id = kIdcArrow;
    g_user32_layer.visible = visible;
    g_d3d_owns = false;
    if (image) g_custom_published = true;
    ComposeHostCursorLocked();
}

void PublishHostCursorDecoded(const DecodedWinCursor& cursor, bool visible) {
    std::lock_guard<std::mutex> lock(g_host_cursor_mu);
    g_user32_layer.has_image = true;
    g_user32_layer.image = cursor.image;
    // A single step is just the static image.
    g_user32_layer.steps = cursor.steps.size() > 1 ? cursor.steps : std::vector<DecodedWinCursor::Step>{};
    g_user32_layer.system_id = kIdcArrow;
    g_user32_layer.visible = visible;
    g_d3d_owns = false;
    g_custom_published = true;
    ComposeHostCursorLocked();
}

void PublishHostSystemCursor(uint32_t idc, bool visible) {
    std::lock_guard<std::mutex> lock(g_host_cursor_mu);
    g_user32_layer.has_image = false;
    g_user32_layer.image = HostCursorImage{};
    g_user32_layer.steps.clear();
    g_user32_layer.system_id = IsSystemCursorId(idc) ? idc : kIdcArrow;
    g_user32_layer.visible = visible;
    g_d3d_owns = false;
    ComposeHostCursorLocked();
}

uint64_t HostCursorD3DGeneration() { return g_d3d_generation.load(std::memory_order_acquire); }

bool IsSystemCursorId(uint32_t idc) {
    switch (idc) {
        case 0x7F00u: case 0x7F01u: case 0x7F02u: case 0x7F03u: case 0x7F04u: case 0x7F82u: case 0x7F83u:
        case 0x7F84u: case 0x7F85u: case 0x7F86u: case 0x7F88u: case 0x7F89u: case 0x7F8Au: case 0x7F8Bu:
            return true;
        default: return false;
    }
}

SystemCursorKind SystemCursorKindFor(uint32_t idc) {
    switch (idc) {
        case 0x7F01u: return SystemCursorKind::IBeam;
        case 0x7F02u: return SystemCursorKind::Wait;
        case 0x7F03u: return SystemCursorKind::Crosshair;
        case 0x7F8Au: return SystemCursorKind::WaitArrow;
        case 0x7F82u: return SystemCursorKind::SizeNWSE;
        case 0x7F83u: return SystemCursorKind::SizeNESW;
        case 0x7F84u: return SystemCursorKind::SizeWE;
        case 0x7F85u: return SystemCursorKind::SizeNS;
        case 0x7F86u: return SystemCursorKind::SizeAll;
        case 0x7F88u: return SystemCursorKind::No;
        case 0x7F89u: return SystemCursorKind::Hand;
        default: return SystemCursorKind::Arrow; // ARROW, UPARROW, HELP and anything unknown
    }
}

void PublishHostCursorVisibility(bool visible) {
    std::lock_guard<std::mutex> lock(g_host_cursor_mu);
    g_user32_layer.visible = visible;
    ComposeHostCursorLocked();
}

void PublishD3DCursorImage(const HostCursorImage* image) {
    std::lock_guard<std::mutex> lock(g_host_cursor_mu);
    g_d3d_layer.has_image = image != nullptr;
    g_d3d_layer.image = image ? *image : HostCursorImage{};
    if (image) g_custom_published = true;
    g_d3d_owns = true;
    g_d3d_generation.fetch_add(1, std::memory_order_acq_rel);
    ComposeHostCursorLocked();
}

void PublishD3DCursorVisibility(bool shown) {
    std::lock_guard<std::mutex> lock(g_host_cursor_mu);
    g_d3d_layer.visible = shown;
    if (shown) g_d3d_owns = true;
    g_d3d_generation.fetch_add(1, std::memory_order_acq_rel);
    ComposeHostCursorLocked();
}

bool HostCursorFromA8R8G8B8(const uint8_t* bgra, size_t size, uint32_t width, uint32_t height, uint32_t pitch,
                            uint32_t hot_x, uint32_t hot_y, HostCursorImage& out) {
    if (!bgra || width == 0 || height == 0 || pitch < static_cast<uint64_t>(width) * 4u) return false;
    if (static_cast<uint64_t>(pitch) * (height - 1u) + static_cast<uint64_t>(width) * 4u > size) return false;
    out.width = width;
    out.height = height;
    out.hot_x = std::min(hot_x, width - 1u);
    out.hot_y = std::min(hot_y, height - 1u);
    out.rgba.resize(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* s = bgra + static_cast<size_t>(y) * pitch;
        uint8_t* d = out.rgba.data() + static_cast<size_t>(y) * width * 4u;
        for (uint32_t x = 0; x < width; ++x, s += 4, d += 4) {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            d[3] = s[3];
        }
    }
    return true;
}

uint64_t HostCursorSeq() { return g_host_cursor_seq.load(std::memory_order_acquire); }

HostCursorState GetHostCursor() {
    std::lock_guard<std::mutex> lock(g_host_cursor_mu);
    return g_host_cursor;
}


bool DecodeIconResource(const uint8_t* bits, size_t size, bool is_icon, DecodedWinCursor& out) {
    out = DecodedWinCursor{};
    if (!bits) return false;
    uint32_t hx = 0, hy = 0;
    if (!is_icon) { // cursor resource: WORD xHotspot, WORD yHotspot, then the DIB
        if (size < 4) return false;
        hx = Rd16(bits);
        hy = Rd16(bits + 2);
        bits += 4;
        size -= 4;
    }
    return DecodeIconDib(bits, size, hx, hy, is_icon, out);
}

} // namespace macky
