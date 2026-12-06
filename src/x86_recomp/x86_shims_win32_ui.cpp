#include "macky/x86_hybrid.hpp"
#include "macky/host_cursor.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace macky {

namespace {
uint32_t g_wsa_last_error = 0;
uint32_t g_next_sock = 0x6000u;

struct DesktopSize { uint32_t w, h; };
DesktopSize HostDesktop() {
    DesktopSize d{};
    GetHostPrimaryDisplaySize(d.w, d.h);
    return d;
}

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

// ---------------------------------------------------------------------------------------------
// Guest HCURSOR / HBITMAP objects backed by decoded cursor files.
// Sims2EP9 0xeb99f2 loads a .cur with LoadImageA(0, path, IMAGE_CURSOR, 0, 0,
// LR_LOADFROMFILE|LR_DEFAULTSIZE), reads its hotspot and bitmaps with GetIconInfo + GetObjectA(hbmMask)
// + GetDIBits(32 bpp), turns AND/XOR into its own texture and calls DestroyCursor; an .ani goes
// through LoadCursorFromFileA and is later shown with SetCursor (0xeb9565).
// ---------------------------------------------------------------------------------------------
struct GuestBitmap {
    std::shared_ptr<const DecodedWinCursor> cur;
    bool is_mask = false;
    uint32_t width() const { return cur->image.width; }
    uint32_t height() const { return is_mask && cur->monochrome ? cur->image.height * 2u : cur->image.height; }
    uint16_t bpp() const { return is_mask ? 1u : 32u; }
};

std::mutex g_gdi_mu;
std::unordered_map<uint32_t, std::shared_ptr<const DecodedWinCursor>> g_cursors;
std::unordered_map<uint32_t, GuestBitmap> g_bitmaps;
uint32_t g_next_cursor_handle = 0x00C50004u;
uint32_t g_next_bitmap_handle = 0x00C60004u;
// LoadCursorA(NULL, IDC_*) hands out one stable handle per system cursor (base + IDC value), so
// SetCursor tells arrow, hand, hourglass... apart. Sims2EP9 builds its stock cursors this way
// (0xeb9d67 maps its cursor kind to an IDC and calls LoadCursorA at 0xeb9de2).
constexpr uint32_t kSystemCursorBase = 0x00C40000u;
constexpr uint32_t kArrowCursor = kSystemCursorBase + kIdcArrow;
bool IsSystemCursorHandle(uint32_t h) { return h > kSystemCursorBase && IsSystemCursorId(h - kSystemCursorBase); }
uint32_t g_current_cursor = kArrowCursor;
uint64_t g_published_d3d_generation = 0; // device-cursor generation at the last USER32 publish
int32_t g_show_count = 0;                  // ShowCursor display counter (visible while >= 0)

bool TraceCursors() {
    static const bool on = std::getenv("MACKY_TRACE_CURSOR") != nullptr;
    return on;
}

std::string ReadGuestWideUtf8(X86HybridExecutor& exec, uint32_t va) {
    std::string s;
    if (!va) return s;
    for (uint32_t i = 0; i < 4096u; ++i) {
        uint16_t ch = 0;
        if (!exec.ReadGuestBytes(va + i * 2u, &ch, 2) || ch == 0) break;
        if (ch < 0x80u) {
            s.push_back(static_cast<char>(ch));
        } else if (ch < 0x800u) {
            s.push_back(static_cast<char>(0xC0u | (ch >> 6)));
            s.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
        } else {
            s.push_back(static_cast<char>(0xE0u | (ch >> 12)));
            s.push_back(static_cast<char>(0x80u | ((ch >> 6) & 0x3Fu)));
            s.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
        }
    }
    return s;
}

// Reads a cursor file through the same VFS as CreateFileA (so relative paths and @temp files
// written by the guest resolve the same way) and returns a new HCURSOR, or 0 like Win32 on failure.
uint32_t LoadGuestCursorFile(const std::string& win_path, const char* api) {
    HANDLE f = CreateFileA(win_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE || f == nullptr) {
        if (TraceCursors()) std::fprintf(stderr, "[x86 cursor] %s '%s': file not found\n", api, win_path.c_str());
        return 0u;
    }
    std::vector<uint8_t> bytes;
    const DWORD size = GetFileSize(f, nullptr);
    if (size != 0xFFFFFFFFu && size <= 4u * 1024u * 1024u) {
        bytes.resize(size);
        DWORD got = 0;
        if (size == 0 || !ReadFile(f, bytes.data(), size, &got, nullptr)) got = 0;
        bytes.resize(got);
    }
    CloseHandle(f);
    auto cur = std::make_shared<DecodedWinCursor>();
    if (!DecodeWindowsCursor(bytes.data(), bytes.size(), *cur)) {
        std::fprintf(stderr, "[x86 cursor] %s '%s': unsupported cursor format (%zu bytes)\n", api,
                     win_path.c_str(), bytes.size());
        return 0u;
    }
    std::lock_guard<std::mutex> lock(g_gdi_mu);
    const uint32_t h = g_next_cursor_handle;
    g_next_cursor_handle += 4u;
    if (TraceCursors()) {
        std::fprintf(stderr, "[x86 cursor] %s '%s' -> 0x%08x %ux%u hot (%u,%u)%s\n", api, win_path.c_str(), h,
                     cur->image.width, cur->image.height, cur->image.hot_x, cur->image.hot_y,
                     cur->monochrome ? " 1bpp" : "");
    }
    g_cursors.emplace(h, std::move(cur));
    return h;
}

// Publishes the cursor the guest currently shows. Caller holds g_gdi_mu.
void PublishCurrentCursorLocked() {
    const bool visible = g_show_count >= 0 && g_current_cursor != 0u;
    g_published_d3d_generation = HostCursorD3DGeneration();
    const auto it = g_cursors.find(g_current_cursor);
    if (it != g_cursors.end()) PublishHostCursorDecoded(*it->second, visible);
    else if (IsSystemCursorHandle(g_current_cursor)) PublishHostSystemCursor(g_current_cursor - kSystemCursorBase, visible);
    else PublishHostSystemCursor(kIdcArrow, visible);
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

void X86HybridExecutor::RegisterWin32UiShims() {
    // COM / ole32
    RegisterImportHandler("CoInitialize", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t res = 0;
        if (!exec.Pop32(cpu, res)) return false;
        (void)res;
        cpu.regs[0] = 0u; // S_OK
        return true;
    });
    RegisterImportHandler("CoInitializeEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t res = 0, coinit = 0;
        if (!exec.Pop32(cpu, res) || !exec.Pop32(cpu, coinit)) return false;
        (void)res; (void)coinit;
        cpu.regs[0] = 0u; // S_OK
        return true;
    });
    RegisterImportHandler("CoInitializeSecurity", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 9; ++i) {
            uint32_t dummy = 0;
            if (!exec.Pop32(cpu, dummy)) return false;
        }
        cpu.regs[0] = 0u; // S_OK
        return true;
    });
    RegisterImportHandler("CoUninitialize", [](HybridCpuState&, X86HybridExecutor&) -> bool {
        return true;
    });
    RegisterImportHandler("CoTaskMemAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cb = 0;
        if (!exec.Pop32(cpu, cb)) return false;
        cpu.regs[0] = exec.GuestAlloc(cb);
        return true;
    });
    RegisterImportHandler("CoTaskMemFree", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t pv = 0;
        if (!exec.Pop32(cpu, pv)) return false;
        (void)pv;
        return true;
    });
    RegisterImportHandler("CoCreateInstance", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t clsid = 0, unk = 0, ctx = 0, riid = 0, ppv = 0;
        if (!exec.Pop32(cpu, clsid) || !exec.Pop32(cpu, unk) || !exec.Pop32(cpu, ctx) ||
            !exec.Pop32(cpu, riid) || !exec.Pop32(cpu, ppv)) return false;
        (void)unk; (void)ctx; (void)riid;
        uint8_t g[16]{};
        if (clsid) exec.ReadGuestBytes(clsid, g, 16);
        uint32_t d1 = 0; uint16_t d2 = 0, d3 = 0;
        std::memcpy(&d1, g, 4); std::memcpy(&d2, g + 4, 2); std::memcpy(&d3, g + 6, 2);
        std::fprintf(stderr, "[x86 CoCreateInstance] CLSID {%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X} -> E_NOINTERFACE\n",
                     d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
        if (ppv) exec.WriteGuestU32(ppv, 0u);
        cpu.regs[0] = 0x80004002u; // E_NOINTERFACE
        return true;
    });

    // Crypto / RNG (ADVAPI32 SystemFunction036 = RtlGenRandom, bcrypt BCryptGenRandom)
    auto gen_random = [](HybridCpuState& cpu, X86HybridExecutor& exec, uint32_t buf_va, uint32_t len, uint32_t ret_val) {
        if (buf_va && len > 0 && len <= 1048576u) {
            std::vector<uint8_t> tmp(len);
            arc4random_buf(tmp.data(), tmp.size());
            exec.WriteGuestBytes(buf_va, tmp.data(), tmp.size());
        }
        cpu.regs[0] = ret_val;
    };
    RegisterImportHandler("SystemFunction036", [gen_random](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf_va = 0, len = 0;
        if (!exec.Pop32(cpu, buf_va) || !exec.Pop32(cpu, len)) return false;
        gen_random(cpu, exec, buf_va, len, 1u); // TRUE
        return true;
    });
    RegisterImportHandler("RtlGenRandom", [gen_random](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf_va = 0, len = 0;
        if (!exec.Pop32(cpu, buf_va) || !exec.Pop32(cpu, len)) return false;
        gen_random(cpu, exec, buf_va, len, 1u);
        return true;
    });
    RegisterImportHandler("BCryptGenRandom", [gen_random](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t alg = 0, buf_va = 0, len = 0, flags = 0;
        if (!exec.Pop32(cpu, alg) || !exec.Pop32(cpu, buf_va) || !exec.Pop32(cpu, len) || !exec.Pop32(cpu, flags)) return false;
        (void)alg; (void)flags;
        gen_random(cpu, exec, buf_va, len, 0u); // STATUS_SUCCESS
        return true;
    });

    // Security / ADVAPI32 + LocalAlloc/LocalFree
    RegisterImportHandler("LocalAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t flags = 0, bytes = 0;
        if (!exec.Pop32(cpu, flags) || !exec.Pop32(cpu, bytes)) return false;
        cpu.regs[0] = exec.HeapAllocBlock(bytes, (flags & 0x40u) != 0); // LMEM_ZEROINIT
        return true;
    });
    RegisterImportHandler("LocalFree", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        if (h) exec.HeapFreeBlock(h);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ConvertStringSecurityDescriptorToSecurityDescriptorW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t str_va = 0, rev = 0, sd_out = 0, sz_out = 0;
        if (!exec.Pop32(cpu, str_va) || !exec.Pop32(cpu, rev) || !exec.Pop32(cpu, sd_out) || !exec.Pop32(cpu, sz_out)) return false;
        (void)str_va; (void)rev;
        uint32_t sd = exec.GuestAlloc(64u);
        if (sd_out) exec.WriteGuestU32(sd_out, sd);
        if (sz_out) exec.WriteGuestU32(sz_out, 64u);
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("ConvertStringSecurityDescriptorToSecurityDescriptorA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t str_va = 0, rev = 0, sd_out = 0, sz_out = 0;
        if (!exec.Pop32(cpu, str_va) || !exec.Pop32(cpu, rev) || !exec.Pop32(cpu, sd_out) || !exec.Pop32(cpu, sz_out)) return false;
        (void)str_va; (void)rev;
        uint32_t sd = exec.GuestAlloc(64u);
        if (sd_out) exec.WriteGuestU32(sd_out, sd);
        if (sz_out) exec.WriteGuestU32(sz_out, 64u);
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("InitializeSecurityDescriptor", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sd = 0, rev = 0;
        if (!exec.Pop32(cpu, sd) || !exec.Pop32(cpu, rev)) return false;
        (void)sd; (void)rev; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SetSecurityDescriptorDacl", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a, b, c, d;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) || !exec.Pop32(cpu, d)) return false;
        (void)a; (void)b; (void)c; (void)d; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("OpenProcessToken", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t proc = 0, access = 0, out_tok = 0;
        if (!exec.Pop32(cpu, proc) || !exec.Pop32(cpu, access) || !exec.Pop32(cpu, out_tok)) return false;
        (void)proc; (void)access;
        if (out_tok) exec.WriteGuestU32(out_tok, 0x401u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("OpenThreadToken", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t thr = 0, access = 0, as_self = 0, out_tok = 0;
        if (!exec.Pop32(cpu, thr) || !exec.Pop32(cpu, access) || !exec.Pop32(cpu, as_self) || !exec.Pop32(cpu, out_tok)) return false;
        (void)thr; (void)access; (void)as_self;
        if (out_tok) exec.WriteGuestU32(out_tok, 0x402u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("DuplicateToken", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t tok = 0, lvl = 0, out_tok = 0;
        if (!exec.Pop32(cpu, tok) || !exec.Pop32(cpu, lvl) || !exec.Pop32(cpu, out_tok)) return false;
        (void)tok; (void)lvl;
        if (out_tok) exec.WriteGuestU32(out_tok, 0x403u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("DuplicateTokenEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t tok = 0, access = 0, sa = 0, lvl = 0, type = 0, out_tok = 0;
        if (!exec.Pop32(cpu, tok) || !exec.Pop32(cpu, access) || !exec.Pop32(cpu, sa) ||
            !exec.Pop32(cpu, lvl) || !exec.Pop32(cpu, type) || !exec.Pop32(cpu, out_tok)) return false;
        (void)tok; (void)access; (void)sa; (void)lvl; (void)type;
        if (out_tok) exec.WriteGuestU32(out_tok, 0x404u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("AccessCheck", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sd = 0, tok = 0, desired = 0, gm = 0, ps = 0, ps_len = 0, granted = 0, status = 0;
        if (!exec.Pop32(cpu, sd) || !exec.Pop32(cpu, tok) || !exec.Pop32(cpu, desired) || !exec.Pop32(cpu, gm) ||
            !exec.Pop32(cpu, ps) || !exec.Pop32(cpu, ps_len) || !exec.Pop32(cpu, granted) || !exec.Pop32(cpu, status)) return false;
        (void)sd; (void)tok; (void)gm; (void)ps; (void)ps_len;
        if (granted) exec.WriteGuestU32(granted, desired);
        if (status) exec.WriteGuestU32(status, 1u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetTokenInformation", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t tok, cls, info, len, ret_len;
        if (!exec.Pop32(cpu, tok) || !exec.Pop32(cpu, cls) || !exec.Pop32(cpu, info) ||
            !exec.Pop32(cpu, len) || !exec.Pop32(cpu, ret_len)) return false;
        (void)tok; (void)cls;
        if (info && len > 0 && len <= 4096) {
            std::vector<uint8_t> zeros(len, 0);
            exec.WriteGuestBytes(info, zeros.data(), len);
        }
        if (ret_len) exec.WriteGuestU32(ret_len, len ? len : 64u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("BuildExplicitAccessWithNameW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("SetEntriesInAclW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cnt = 0, list = 0, old_acl = 0, new_acl_va = 0;
        if (!exec.Pop32(cpu, cnt) || !exec.Pop32(cpu, list) || !exec.Pop32(cpu, old_acl) || !exec.Pop32(cpu, new_acl_va)) return false;
        (void)cnt; (void)list; (void)old_acl;
        if (new_acl_va) exec.WriteGuestU32(new_acl_va, exec.GuestAlloc(64u));
        cpu.regs[0] = 0u; return true; // ERROR_SUCCESS
    });
    RegisterImportHandler("AllocateAndInitializeSid", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dummy = 0, sid_out = 0;
        for (int i = 0; i < 10; ++i) { if (!exec.Pop32(cpu, dummy)) return false; }
        if (!exec.Pop32(cpu, sid_out)) return false;
        if (sid_out) exec.WriteGuestU32(sid_out, exec.GuestAlloc(32u));
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("FreeSid", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sid = 0; if (!exec.Pop32(cpu, sid)) return false; (void)sid; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("GetLengthSid", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sid = 0; if (!exec.Pop32(cpu, sid)) return false; (void)sid; cpu.regs[0] = 12u; return true;
    });
    RegisterImportHandler("IsValidSecurityDescriptor", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sd = 0; if (!exec.Pop32(cpu, sd)) return false; (void)sd; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("InitializeAcl", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t acl = 0, len = 0, rev = 0;
        if (!exec.Pop32(cpu, acl) || !exec.Pop32(cpu, len) || !exec.Pop32(cpu, rev)) return false;
        (void)acl; (void)len; (void)rev; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("AddAccessAllowedAce", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t acl = 0, rev = 0, mask = 0, sid = 0;
        if (!exec.Pop32(cpu, acl) || !exec.Pop32(cpu, rev) || !exec.Pop32(cpu, mask) || !exec.Pop32(cpu, sid)) return false;
        (void)acl; (void)rev; (void)mask; (void)sid; cpu.regs[0] = 1u; return true;
    });
    for (const char* sd_fn : {"SetSecurityDescriptorOwner", "SetSecurityDescriptorGroup"}) {
        RegisterImportHandler(sd_fn, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t sd = 0, sid = 0, defaulted = 0;
            if (!exec.Pop32(cpu, sd) || !exec.Pop32(cpu, sid) || !exec.Pop32(cpu, defaulted)) return false;
            (void)sd; (void)sid; (void)defaulted; cpu.regs[0] = 1u; return true;
        });
    }
    RegisterImportHandler("SetSecurityInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 7; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("GetSecurityInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 8; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BuildSecurityDescriptorW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dummy = 0, sz_out = 0, sd_out = 0;
        for (int i = 0; i < 7; ++i) { if (!exec.Pop32(cpu, dummy)) return false; }
        if (!exec.Pop32(cpu, sz_out) || !exec.Pop32(cpu, sd_out)) return false;
        if (sz_out) exec.WriteGuestU32(sz_out, 64u);
        if (sd_out) exec.WriteGuestU32(sd_out, exec.GuestAlloc(64u));
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BuildTrusteeWithSidW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t t = 0, s = 0;
        if (!exec.Pop32(cpu, t) || !exec.Pop32(cpu, s)) return false;
        (void)t; (void)s; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("IsValidSid", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t s = 0; if (!exec.Pop32(cpu, s)) return false; cpu.regs[0] = (s != 0) ? 1u : 0u; return true;
    });

    // WinSock2 (WS2_32)
    RegisterImportHandler("WSAStartup", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ver = 0, wsa_va = 0;
        if (!exec.Pop32(cpu, ver) || !exec.Pop32(cpu, wsa_va)) return false;
        (void)ver;
        if (wsa_va != 0) {
            std::vector<uint8_t> zeros(400, 0);
            exec.WriteGuestBytes(wsa_va, zeros.data(), zeros.size());
            uint16_t v = 0x0202u;
            exec.WriteGuestBytes(wsa_va + 0u, &v, 2);
            exec.WriteGuestBytes(wsa_va + 2u, &v, 2);
        }
        g_wsa_last_error = 0u;
        cpu.regs[0] = 0u;
        return true;
    });
    RegisterImportHandler("WSACleanup", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("WSAGetLastError", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = g_wsa_last_error; return true;
    });
    RegisterImportHandler("WSASetLastError", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t err = 0; if (!exec.Pop32(cpu, err)) return false;
        g_wsa_last_error = err; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("socket", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = g_next_sock++; return true;
    });
    RegisterImportHandler("closesocket", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t s = 0; if (!exec.Pop32(cpu, s)) return false; (void)s; cpu.regs[0] = 0u; return true;
    });
    for (const char* name3 : {"bind", "connect", "ioctlsocket", "getsockname", "getpeername"}) {
        RegisterImportHandler(name3, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    for (const char* name2 : {"listen", "shutdown", "__WSAFDIsSet"}) {
        RegisterImportHandler(name2, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 2; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    for (const char* name5 : {"setsockopt", "getsockopt", "select"}) {
        RegisterImportHandler(name5, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    RegisterImportHandler("send", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t s = 0, buf = 0, len = 0, flags = 0;
        if (!exec.Pop32(cpu, s) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, len) || !exec.Pop32(cpu, flags)) return false;
        (void)s; (void)buf; (void)flags; cpu.regs[0] = len; return true;
    });
    RegisterImportHandler("sendto", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t s = 0, buf = 0, len = 0, flags = 0, to = 0, tolen = 0;
        if (!exec.Pop32(cpu, s) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, len) ||
            !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, to) || !exec.Pop32(cpu, tolen)) return false;
        (void)s; (void)buf; (void)flags; (void)to; (void)tolen; cpu.regs[0] = len; return true;
    });
    RegisterImportHandler("recv", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        g_wsa_last_error = 10035u; cpu.regs[0] = 0xFFFFFFFFu; return true;
    });
    RegisterImportHandler("recvfrom", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 6; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        g_wsa_last_error = 10035u; cpu.regs[0] = 0xFFFFFFFFu; return true;
    });
    RegisterImportHandler("accept", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        g_wsa_last_error = 10035u; cpu.regs[0] = 0xFFFFFFFFu; return true;
    });
    for (const char* name16 : {"htons", "ntohs"}) {
        RegisterImportHandler(name16, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t v = 0; if (!exec.Pop32(cpu, v)) return false;
            cpu.regs[0] = ((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu); return true;
        });
    }
    for (const char* name32 : {"htonl", "ntohl"}) {
        RegisterImportHandler(name32, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t v = 0; if (!exec.Pop32(cpu, v)) return false;
            cpu.regs[0] = __builtin_bswap32(v); return true;
        });
    }
    RegisterImportHandler("inet_addr", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cp = 0; if (!exec.Pop32(cpu, cp)) return false;
        if (cp == 0) { cpu.regs[0] = 0xFFFFFFFFu; return true; }
        const std::string s = exec.ReadGuestCString(cp, 64);
        unsigned b0 = 0, b1 = 0, b2 = 0, b3 = 0;
        char extra = 0;
        if (std::sscanf(s.c_str(), "%u.%u.%u.%u%c", &b0, &b1, &b2, &b3, &extra) == 4 &&
            b0 <= 255 && b1 <= 255 && b2 <= 255 && b3 <= 255) {
            cpu.regs[0] = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
        } else {
            cpu.regs[0] = 0xFFFFFFFFu;
        }
        return true;
    });
    RegisterImportHandler("inet_ntoa", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ip = 0; if (!exec.Pop32(cpu, ip)) return false;
        static uint32_t s_ntoa_va = 0;
        if (s_ntoa_va == 0) s_ntoa_va = exec.GuestAlloc(32u);
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                      ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
        if (s_ntoa_va) exec.WriteGuestBytes(s_ntoa_va, buf, std::strlen(buf) + 1);
        cpu.regs[0] = s_ntoa_va;
        return true;
    });
    RegisterImportHandler("gethostname", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t name_va = 0, namelen = 0;
        if (!exec.Pop32(cpu, name_va) || !exec.Pop32(cpu, namelen)) return false;
        const char kHost[] = "sims2-mac";
        if (name_va && namelen >= sizeof(kHost)) {
            exec.WriteGuestBytes(name_va, kHost, sizeof(kHost));
        }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("gethostbyname", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t name_va = 0; if (!exec.Pop32(cpu, name_va)) return false;
        (void)name_va; g_wsa_last_error = 11001u; cpu.regs[0] = 0u; return true;
    });

    // WINMM
    RegisterImportHandler("timeGetTime", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        cpu.regs[0] = static_cast<uint32_t>(10000ull + exec.VirtualMicros() / 1000ull); // same clock as GetTickCount
        return true;
    });
    RegisterImportHandler("timeBeginPeriod", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("timeEndPeriod", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("timeGetDevCaps", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptc = 0, cb = 0;
        if (!exec.Pop32(cpu, ptc) || !exec.Pop32(cpu, cb)) return false;
        if (ptc && cb >= 8u) { exec.WriteGuestU32(ptc, 1u); exec.WriteGuestU32(ptc + 4u, 1000000u); }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("timeSetEvent", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x6800u; return true;
    });
    RegisterImportHandler("timeKillEvent", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t id = 0; if (!exec.Pop32(cpu, id)) return false; (void)id; cpu.regs[0] = 0u; return true;
    });
    for (const char* zero0 : {"joyGetNumDevs", "waveOutGetNumDevs", "mixerGetNumDevs"}) {
        RegisterImportHandler(zero0, [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
            cpu.regs[0] = 0u; return true;
        });
    }
    for (const char* j3 : {"joyGetDevCapsA", "joyGetDevCapsW"}) {
        RegisterImportHandler(j3, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 6u; return true; // MMSYSERR_NODRIVER
        });
    }
    for (const char* j2 : {"joyGetPos", "joyGetPosEx"}) {
        RegisterImportHandler(j2, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 2; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 6u; return true;
        });
    }
    for (const char* mci4 : {"mciSendStringA", "mciSendStringW", "mciSendCommandA", "mciSendCommandW"}) {
        RegisterImportHandler(mci4, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    for (const char* ps3 : {"PlaySoundA", "PlaySoundW"}) {
        RegisterImportHandler(ps3, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 1u; return true;
        });
    }

    // BCrypt (bcrypt.dll) & CryptoAPI (ADVAPI32) & IPHLPAPI
    RegisterImportHandler("BCryptOpenAlgorithmProvider", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ph = 0, alg = 0, impl = 0, flags = 0;
        if (!exec.Pop32(cpu, ph) || !exec.Pop32(cpu, alg) || !exec.Pop32(cpu, impl) || !exec.Pop32(cpu, flags)) return false;
        (void)alg; (void)impl; (void)flags;
        if (ph) exec.WriteGuestU32(ph, 0x6900u);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BCryptCloseAlgorithmProvider", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 2; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BCryptGetProperty", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t obj = 0, prop = 0, out = 0, cb = 0, res = 0, flags = 0;
        if (!exec.Pop32(cpu, obj) || !exec.Pop32(cpu, prop) || !exec.Pop32(cpu, out) ||
            !exec.Pop32(cpu, cb) || !exec.Pop32(cpu, res) || !exec.Pop32(cpu, flags)) return false;
        (void)obj; (void)prop; (void)flags;
        if (out && cb >= 4u) exec.WriteGuestU32(out, 32u);
        if (res) exec.WriteGuestU32(res, 4u);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BCryptCreateHash", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t alg = 0, ph = 0;
        if (!exec.Pop32(cpu, alg) || !exec.Pop32(cpu, ph)) return false;
        for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        (void)alg; if (ph) exec.WriteGuestU32(ph, 0x6910u);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BCryptHashData", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BCryptFinishHash", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, out = 0, cb = 0, flags = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, out) || !exec.Pop32(cpu, cb) || !exec.Pop32(cpu, flags)) return false;
        (void)h; (void)flags;
        if (out && cb > 0) {
            std::vector<uint8_t> digest(cb, 0x42u);
            exec.WriteGuestBytes(out, digest.data(), digest.size());
        }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BCryptDestroyHash", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("BCryptDuplicateHash", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, ph = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, ph)) return false;
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        (void)h; if (ph) exec.WriteGuestU32(ph, 0x6911u);
        cpu.regs[0] = 0u; return true;
    });
    for (const char* ca5 : {"CryptAcquireContextA", "CryptAcquireContextW"}) {
        RegisterImportHandler(ca5, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t ph = 0; if (!exec.Pop32(cpu, ph)) return false;
            for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            if (ph) exec.WriteGuestU32(ph, 0x6920u);
            cpu.regs[0] = 1u; return true;
        });
    }
    RegisterImportHandler("CryptReleaseContext", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 2; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CryptGenRandom", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, len = 0, buf = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, len) || !exec.Pop32(cpu, buf)) return false;
        (void)h;
        if (buf && len > 0) {
            std::vector<uint8_t> rnd(len, 0);
            arc4random_buf(rnd.data(), rnd.size());
            exec.WriteGuestBytes(buf, rnd.data(), rnd.size());
        }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CryptCreateHash", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t d = 0, ph = 0;
        for (int i = 0; i < 4; ++i) { if (!exec.Pop32(cpu, d)) return false; }
        if (!exec.Pop32(cpu, ph)) return false;
        if (ph) exec.WriteGuestU32(ph, 0x6921u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CryptHashData", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CryptGetHashParam", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CryptDestroyHash", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetAdaptersInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t info = 0, sz = 0;
        if (!exec.Pop32(cpu, info) || !exec.Pop32(cpu, sz)) return false;
        (void)info; if (sz) exec.WriteGuestU32(sz, 0u);
        cpu.regs[0] = 232u; return true; // ERROR_NO_DATA
    });
    RegisterImportHandler("GetAdaptersAddresses", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t d = 0, sz = 0;
        for (int i = 0; i < 4; ++i) { if (!exec.Pop32(cpu, d)) return false; }
        if (!exec.Pop32(cpu, sz)) return false;
        if (sz) exec.WriteGuestU32(sz, 0u);
        cpu.regs[0] = 232u; return true;
    });
    RegisterImportHandler("GetNetworkParams", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t info = 0, sz = 0;
        if (!exec.Pop32(cpu, info) || !exec.Pop32(cpu, sz)) return false;
        (void)info; if (sz) exec.WriteGuestU32(sz, 0u);
        cpu.regs[0] = 232u; return true;
    });
    RegisterImportHandler("GetBestInterface", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dst = 0, idx = 0;
        if (!exec.Pop32(cpu, dst) || !exec.Pop32(cpu, idx)) return false;
        (void)dst; if (idx) exec.WriteGuestU32(idx, 1u);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("GetIpAddrTable", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 232u; return true;
    });

    // Extended WSA / getaddrinfo (WS2_32)
    for (const char* ws6 : {"WSASocketW", "WSASocketA"}) {
        RegisterImportHandler(ws6, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 6; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = g_next_sock++; return true;
        });
    }
    RegisterImportHandler("WSAIoctl", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t d = 0, out_bytes_va = 0;
        for (int i = 0; i < 6; ++i) { if (!exec.Pop32(cpu, d)) return false; }
        if (!exec.Pop32(cpu, out_bytes_va)) return false;
        for (int i = 0; i < 2; ++i) { if (!exec.Pop32(cpu, d)) return false; }
        if (out_bytes_va) exec.WriteGuestU32(out_bytes_va, 0u);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("WSACreateEvent", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0x210u; return true;
    });
    for (const char* ev1 : {"WSACloseEvent", "WSAResetEvent", "WSASetEvent"}) {
        RegisterImportHandler(ev1, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1u; return true;
        });
    }
    RegisterImportHandler("WSAWaitForMultipleEvents", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("WSAEventSelect", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("WSAGetOverlappedResult", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("WSASend", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t s = 0, bufs = 0, cnt = 0, sent_va = 0, flags = 0, ov = 0, cb = 0;
        if (!exec.Pop32(cpu, s) || !exec.Pop32(cpu, bufs) || !exec.Pop32(cpu, cnt) ||
            !exec.Pop32(cpu, sent_va) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, ov) ||
            !exec.Pop32(cpu, cb)) return false;
        (void)s; (void)flags; (void)ov; (void)cb;
        uint32_t len = 0;
        if (bufs && cnt > 0) exec.ReadGuestU32(bufs, len);
        if (sent_va) exec.WriteGuestU32(sent_va, len);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("WSASendTo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 9; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("WSARecv", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 7; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        g_wsa_last_error = 10035u; cpu.regs[0] = 0xFFFFFFFFu; return true;
    });
    RegisterImportHandler("WSARecvFrom", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 9; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        g_wsa_last_error = 10035u; cpu.regs[0] = 0xFFFFFFFFu; return true;
    });
    for (const char* ga4 : {"getaddrinfo", "GetAddrInfoW"}) {
        RegisterImportHandler(ga4, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t n = 0, s = 0, h = 0, res = 0;
            if (!exec.Pop32(cpu, n) || !exec.Pop32(cpu, s) || !exec.Pop32(cpu, h) || !exec.Pop32(cpu, res)) return false;
            (void)n; (void)s; (void)h; if (res) exec.WriteGuestU32(res, 0u);
            g_wsa_last_error = 11001u; cpu.regs[0] = 11001u; return true;
        });
    }
    for (const char* fa1 : {"freeaddrinfo", "FreeAddrInfoW"}) {
        RegisterImportHandler(fa1, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0u; return true;
        });
    }
    for (const char* gn7 : {"getnameinfo", "GetNameInfoW"}) {
        RegisterImportHandler(gn7, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 7; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    for (const char* ip3 : {"inet_pton", "InetPtonW"}) {
        RegisterImportHandler(ip3, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    for (const char* in4 : {"inet_ntop", "InetNtopW"}) {
        RegisterImportHandler(in4, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    RegisterImportHandler("WSAAsyncSelect", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });

    // OLEAUT32 (BSTR / VARIANT)
    RegisterImportHandler("SysAllocString", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t psz = 0; if (!exec.Pop32(cpu, psz)) return false;
        if (psz == 0) { cpu.regs[0] = 0u; return true; }
        std::vector<uint16_t> w;
        for (uint32_t i = 0; i < 65536u; ++i) {
            uint16_t ch = 0;
            if (!exec.ReadGuestBytes(psz + i * 2u, &ch, 2) || ch == 0) break;
            w.push_back(ch);
        }
        uint32_t byte_len = static_cast<uint32_t>(w.size() * 2u);
        w.push_back(0);
        uint32_t block = exec.GuestAlloc(4u + byte_len + 2u);
        if (block == 0) { cpu.regs[0] = 0u; return true; }
        exec.WriteGuestU32(block, byte_len);
        exec.WriteGuestBytes(block + 4u, w.data(), w.size() * 2u);
        cpu.regs[0] = block + 4u;
        return true;
    });
    RegisterImportHandler("SysAllocStringLen", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t psz = 0, len = 0; if (!exec.Pop32(cpu, psz) || !exec.Pop32(cpu, len)) return false;
        uint32_t byte_len = len * 2u;
        uint32_t block = exec.GuestAlloc(4u + byte_len + 2u);
        if (block == 0) { cpu.regs[0] = 0u; return true; }
        std::vector<uint16_t> w(len + 1u, 0);
        if (psz && len > 0) exec.ReadGuestBytes(psz, w.data(), byte_len);
        exec.WriteGuestU32(block, byte_len);
        exec.WriteGuestBytes(block + 4u, w.data(), w.size() * 2u);
        cpu.regs[0] = block + 4u;
        return true;
    });
    RegisterImportHandler("SysAllocStringByteLen", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t psz = 0, len = 0; if (!exec.Pop32(cpu, psz) || !exec.Pop32(cpu, len)) return false;
        uint32_t block = exec.GuestAlloc(4u + len + 2u);
        if (block == 0) { cpu.regs[0] = 0u; return true; }
        std::vector<uint8_t> buf(len + 2u, 0);
        if (psz && len > 0) exec.ReadGuestBytes(psz, buf.data(), len);
        exec.WriteGuestU32(block, len);
        exec.WriteGuestBytes(block + 4u, buf.data(), buf.size());
        cpu.regs[0] = block + 4u;
        return true;
    });
    RegisterImportHandler("SysFreeString", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t bstr = 0; if (!exec.Pop32(cpu, bstr)) return false; (void)bstr; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("SysStringLen", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t bstr = 0; if (!exec.Pop32(cpu, bstr)) return false;
        uint32_t byte_len = 0;
        if (bstr >= 4u) exec.ReadGuestU32(bstr - 4u, byte_len);
        cpu.regs[0] = byte_len / 2u; return true;
    });
    RegisterImportHandler("VariantInit", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t v = 0; if (!exec.Pop32(cpu, v)) return false;
        if (v) { std::vector<uint8_t> z(16, 0); exec.WriteGuestBytes(v, z.data(), z.size()); }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("VariantClear", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t v = 0; if (!exec.Pop32(cpu, v)) return false;
        if (v) { std::vector<uint8_t> z(16, 0); exec.WriteGuestBytes(v, z.data(), z.size()); }
        cpu.regs[0] = 0u; return true; // S_OK
    });
    RegisterImportHandler("VariantCopy", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dst = 0, src = 0; if (!exec.Pop32(cpu, dst) || !exec.Pop32(cpu, src)) return false;
        if (dst && src) { std::vector<uint8_t> b(16, 0); exec.ReadGuestBytes(src, b.data(), 16); exec.WriteGuestBytes(dst, b.data(), 16); }
        cpu.regs[0] = 0u; return true;
    });

    // IMM32 (all 8 + ImmDisableTextFrameService)
    RegisterImportHandler("ImmDisableTextFrameService", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t tid = 0; if (!exec.Pop32(cpu, tid)) return false; (void)tid; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("ImmGetContext", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd = 0; if (!exec.Pop32(cpu, hwnd)) return false; (void)hwnd; cpu.regs[0] = 0x6A00u; return true;
    });
    RegisterImportHandler("ImmReleaseContext", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd = 0, himc = 0; if (!exec.Pop32(cpu, hwnd) || !exec.Pop32(cpu, himc)) return false;
        (void)hwnd; (void)himc; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("ImmGetOpenStatus", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t himc = 0; if (!exec.Pop32(cpu, himc)) return false; (void)himc; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ImmSetOpenStatus", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t himc = 0, open = 0; if (!exec.Pop32(cpu, himc) || !exec.Pop32(cpu, open)) return false;
        (void)himc; (void)open; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("ImmNotifyIME", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("ImmGetCompositionStringW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ImmSetCompositionStringW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 6; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("ImmGetCandidateListW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });

    // SHELL32
    RegisterImportHandler("SHGetSpecialFolderLocation", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd = 0, nFolder = 0, ppidl = 0;
        if (!exec.Pop32(cpu, hwnd) || !exec.Pop32(cpu, nFolder) || !exec.Pop32(cpu, ppidl)) return false;
        (void)hwnd;
        uint32_t pidl = exec.GuestAlloc(8u);
        if (pidl) exec.WriteGuestU32(pidl, nFolder);
        if (ppidl) exec.WriteGuestU32(ppidl, pidl);
        cpu.regs[0] = 0u; return true; // S_OK
    });
    RegisterImportHandler("SHGetPathFromIDListA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t pidl = 0, psz = 0;
        if (!exec.Pop32(cpu, pidl) || !exec.Pop32(cpu, psz)) return false;
        uint32_t folder = 5u;
        if (pidl) exec.ReadGuestU32(pidl, folder);
        const char* p = (folder == 0x1Au || folder == 0x1Cu) ? "C:\\Users\\macky\\AppData\\Local"
                                                             : "C:\\Users\\macky\\Documents";
        if (psz) exec.WriteGuestBytes(psz, p, std::strlen(p) + 1);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SHGetFolderPathA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd = 0, csidl = 0, tok = 0, flags = 0, psz = 0;
        if (!exec.Pop32(cpu, hwnd) || !exec.Pop32(cpu, csidl) || !exec.Pop32(cpu, tok) ||
            !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, psz)) return false;
        (void)hwnd; (void)tok; (void)flags;
        const uint32_t f = csidl & 0xFFu;
        const char* p = (f == 0x1Au || f == 0x1Cu) ? "C:\\Users\\macky\\AppData\\Local"
                                                   : "C:\\Users\\macky\\Documents";
        if (psz) exec.WriteGuestBytes(psz, p, std::strlen(p) + 1);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("SHGetFolderPathW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd = 0, csidl = 0, tok = 0, flags = 0, psz = 0;
        if (!exec.Pop32(cpu, hwnd) || !exec.Pop32(cpu, csidl) || !exec.Pop32(cpu, tok) ||
            !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, psz)) return false;
        (void)hwnd; (void)tok; (void)flags;
        const uint32_t f = csidl & 0xFFu;
        const char* p = (f == 0x1Au || f == 0x1Cu) ? "C:\\Users\\macky\\AppData\\Local"
                                                   : "C:\\Users\\macky\\Documents";
        if (psz) {
            const size_t len = std::strlen(p);
            std::vector<uint16_t> w(len + 1u, 0);
            for (size_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(p[i]);
            exec.WriteGuestBytes(psz, w.data(), w.size() * 2u);
        }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("SHGetPathFromIDListW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t pidl = 0, psz = 0;
        if (!exec.Pop32(cpu, pidl) || !exec.Pop32(cpu, psz)) return false;
        uint32_t folder = 5u;
        if (pidl) exec.ReadGuestU32(pidl, folder);
        const char* p = (folder == 0x1Au || folder == 0x1Cu) ? "C:\\Users\\macky\\AppData\\Local"
                                                             : "C:\\Users\\macky\\Documents";
        if (psz) {
            const size_t len = std::strlen(p);
            std::vector<uint16_t> w(len + 1u, 0);
            for (size_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(p[i]);
            exec.WriteGuestBytes(psz, w.data(), w.size() * 2u);
        }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SHGetSpecialFolderPathA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd = 0, psz = 0, csidl = 0, fCreate = 0;
        if (!exec.Pop32(cpu, hwnd) || !exec.Pop32(cpu, psz) || !exec.Pop32(cpu, csidl) || !exec.Pop32(cpu, fCreate)) return false;
        (void)hwnd; (void)fCreate;
        const uint32_t f = csidl & 0xFFu;
        const char* p = (f == 0x1Au || f == 0x1Cu) ? "C:\\Users\\macky\\AppData\\Local"
                                                   : "C:\\Users\\macky\\Documents";
        if (psz) exec.WriteGuestBytes(psz, p, std::strlen(p) + 1);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SHGetSpecialFolderPathW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd = 0, psz = 0, csidl = 0, fCreate = 0;
        if (!exec.Pop32(cpu, hwnd) || !exec.Pop32(cpu, psz) || !exec.Pop32(cpu, csidl) || !exec.Pop32(cpu, fCreate)) return false;
        (void)hwnd; (void)fCreate;
        const uint32_t f = csidl & 0xFFu;
        const char* p = (f == 0x1Au || f == 0x1Cu) ? "C:\\Users\\macky\\AppData\\Local"
                                                   : "C:\\Users\\macky\\Documents";
        if (psz) {
            const size_t len = std::strlen(p);
            std::vector<uint16_t> w(len + 1u, 0);
            for (size_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(p[i]);
            exec.WriteGuestBytes(psz, w.data(), w.size() * 2u);
        }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SHGetKnownFolderPath", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t rfid = 0, flags = 0, tok = 0, ppsz = 0;
        if (!exec.Pop32(cpu, rfid) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, tok) || !exec.Pop32(cpu, ppsz)) return false;
        (void)rfid; (void)flags; (void)tok;
        const char kDocs[] = "C:\\Users\\macky\\Documents";
        const size_t len = sizeof(kDocs) - 1;
        uint32_t dst = exec.GuestAlloc((len + 1u) * 2u);
        if (dst) {
            std::vector<uint16_t> w(len + 1u, 0);
            for (size_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(kDocs[i]);
            exec.WriteGuestBytes(dst, w.data(), w.size() * 2u);
        }
        if (ppsz) exec.WriteGuestU32(ppsz, dst);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("SHGetMalloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t pp = 0; if (!exec.Pop32(cpu, pp)) return false;
        static uint32_t s_imalloc_va = 0;
        if (s_imalloc_va == 0) {
            uint32_t mem = exec.GuestAlloc(128u);
            if (mem) {
                const uint8_t ret4[] = {0x33, 0xC0, 0xC2, 0x04, 0x00};
                const uint8_t ret8[] = {0x33, 0xC0, 0xC2, 0x08, 0x00};
                const uint8_t ret12[] = {0x33, 0xC0, 0xC2, 0x0C, 0x00};
                uint32_t r4 = mem + 64u, r8 = mem + 72u, r12 = mem + 80u;
                exec.WriteGuestBytes(r4, ret4, sizeof(ret4));
                exec.WriteGuestBytes(r8, ret8, sizeof(ret8));
                exec.WriteGuestBytes(r12, ret12, sizeof(ret12));
                uint32_t vtbl = mem + 8u;
                exec.WriteGuestU32(vtbl + 0u, r12); // QueryInterface
                exec.WriteGuestU32(vtbl + 4u, r4);  // AddRef
                exec.WriteGuestU32(vtbl + 8u, r4);  // Release
                exec.WriteGuestU32(vtbl + 12u, r8); // Alloc
                exec.WriteGuestU32(vtbl + 16u, r12);// Realloc
                exec.WriteGuestU32(vtbl + 20u, r8); // Free
                exec.WriteGuestU32(vtbl + 24u, r8); // GetSize
                exec.WriteGuestU32(vtbl + 28u, r8); // DidAlloc
                exec.WriteGuestU32(vtbl + 32u, r4); // HeapMinimize
                exec.WriteGuestU32(mem, vtbl);
                s_imalloc_va = mem;
            }
        }
        if (pp) exec.WriteGuestU32(pp, s_imalloc_va);
        cpu.regs[0] = s_imalloc_va ? 0u : 0x80004005u; return true;
    });
    RegisterImportHandler("ShellExecuteA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 6; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 33u; return true;
    });

    // ole32 GUID helpers
    RegisterImportHandler("CoCreateGuid", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false;
        if (p) {
            uint8_t g[16]{};
            arc4random_buf(g, sizeof(g));
            g[6] = static_cast<uint8_t>((g[6] & 0x0Fu) | 0x40u);
            g[8] = static_cast<uint8_t>((g[8] & 0x3Fu) | 0x80u);
            exec.WriteGuestBytes(p, g, sizeof(g));
        }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("IIDFromString", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t str = 0, out = 0; if (!exec.Pop32(cpu, str) || !exec.Pop32(cpu, out)) return false;
        (void)str;
        if (out) { std::vector<uint8_t> z(16, 0); exec.WriteGuestBytes(out, z.data(), 16); }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("StringFromGUID2", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t guid = 0, sz_ptr = 0, cch = 0;
        if (!exec.Pop32(cpu, guid) || !exec.Pop32(cpu, sz_ptr) || !exec.Pop32(cpu, cch)) return false;
        (void)guid;
        const char kGuid[] = "{00000000-0000-0000-0000-000000000000}";
        const uint32_t len = static_cast<uint32_t>(sizeof(kGuid) - 1);
        if (sz_ptr && cch > len) {
            std::vector<uint16_t> w(len + 1u, 0);
            for (uint32_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(kGuid[i]);
            exec.WriteGuestBytes(sz_ptr, w.data(), w.size() * 2u);
        }
        cpu.regs[0] = (cch > len) ? (len + 1u) : 0u; return true;
    });

    // AVIFIL32 & MSVFW32
    RegisterImportHandler("AVIFileInit", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool { cpu.regs[0] = 0u; return true; });
    RegisterImportHandler("AVIFileExit", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool { cpu.regs[0] = 0u; return true; });
    RegisterImportHandler("AVIFileRelease", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("AVIStreamRelease", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("AVIFileOpenA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x80004005u; return true;
    });
    RegisterImportHandler("AVIFileCreateStreamA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x80004005u; return true;
    });
    RegisterImportHandler("AVIStreamSetFormat", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("AVIStreamWrite", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 8; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ICOpen", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ICClose", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ICSendMessage", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ICGetInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ICSeqCompressFrameStart", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 2; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ICSeqCompressFrameEnd", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ICSeqCompressFrame", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("ICCompressorFree", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0u; return true;
    });

    // USER32 & GDI32 batch (leaving CreateWindowExA as milestone gate)
    constexpr uint32_t kMainHwnd = 0x00010010u;
    constexpr uint32_t kMainHdc  = 0x00020010u;
    for (const char* u0_1 : {"WaitMessage", "EmptyClipboard", "CloseClipboard", "ReleaseCapture"}) {
        RegisterImportHandler(u0_1, [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
            cpu.regs[0] = 1u; return true;
        });
    }
    for (const char* u0_hwnd : {"GetDesktopWindow", "GetActiveWindow", "GetForegroundWindow"}) {
        RegisterImportHandler(u0_hwnd, [kMainHwnd](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
            cpu.regs[0] = kMainHwnd; return true;
        });
    }
    RegisterImportHandler("PostQuitMessage", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t c = 0; if (!exec.Pop32(cpu, c)) return false; (void)c; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("GetSystemMetrics", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0; if (!exec.Pop32(cpu, idx)) return false;
        const DesktopSize d = HostDesktop();
        uint32_t v = 0;
        if (idx == 0 || idx == 16) v = d.w;      // SM_CXSCREEN, SM_CXFULLSCREEN
        else if (idx == 1 || idx == 17) v = d.h; // SM_CYSCREEN, SM_CYFULLSCREEN
        else if (idx == 4) v = 24u;
        else if (idx == 32 || idx == 33) v = 4u;
        else if (idx == 80) v = 1u; // SM_CMONITORS
        cpu.regs[0] = v; return true;
    });
    RegisterImportHandler("RegisterWindowMessageA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t s = 0; if (!exec.Pop32(cpu, s)) return false; (void)s;
        static uint32_t next_msg = 0xC000u;
        cpu.regs[0] = next_msg++; return true;
    });
    RegisterImportHandler("RegisterClassA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0xC100u; return true;
    });
    RegisterImportHandler("RegisterClassExA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 0xC101u; return true;
    });
    RegisterImportHandler("SetActiveWindow", [kMainHwnd](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = kMainHwnd; return true;
    });
    // ShowCursor(bShow) -> new display counter; the cursor is drawn while it is >= 0. Sims2EP9
    // drives it to exactly -1 / 0 in loops (0xeb961c hide, 0xeb9641 show). The host keeps the
    // macOS arrow until the game publishes a cursor of its own (see host_cursor.hpp).
    RegisterImportHandler("ShowCursor", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t show = 0; if (!exec.Pop32(cpu, show)) return false;
        std::lock_guard<std::mutex> lock(g_gdi_mu);
        g_show_count += (show ? 1 : -1);
        PublishHostCursorVisibility(g_show_count >= 0 && g_current_cursor != 0u);
        cpu.regs[0] = static_cast<uint32_t>(g_show_count); return true;
    });
    RegisterImportHandler("GetKeyboardLayout", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t tid = 0; if (!exec.Pop32(cpu, tid)) return false; (void)tid; cpu.regs[0] = 0x04090409u; return true;
    });
    for (const char* u1_zero : {"IsIconic", "IsZoomed", "DispatchMessageA", "TranslateMessage",
                                "SetClipboardViewer", "IsClipboardFormatAvailable", "GetClipboardData",
                                "GetAsyncKeyState", "GetKeyState"}) {
        RegisterImportHandler(u1_zero, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a = 0; if (!exec.Pop32(cpu, a)) return false; (void)a; cpu.regs[0] = 0u; return true;
        });
    }
    for (const char* u1_one : {"OpenClipboard", "DestroyWindow", "UpdateWindow", "DeleteDC"}) {
        RegisterImportHandler(u1_one, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a = 0; if (!exec.Pop32(cpu, a)) return false; (void)a; cpu.regs[0] = 1u; return true;
        });
    }
    RegisterImportHandler("DestroyCursor", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        std::lock_guard<std::mutex> lock(g_gdi_mu);
        if (h != g_current_cursor) g_cursors.erase(h); // Win32 refuses to destroy the cursor in use
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("DeleteObject", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        std::lock_guard<std::mutex> lock(g_gdi_mu);
        g_bitmaps.erase(h);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("IsWindow", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; cpu.regs[0] = (h != 0) ? 1u : 0u; return true;
    });
    RegisterImportHandler("GetCursorPos", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t pt = 0; if (!exec.Pop32(cpu, pt)) return false;
        if (pt) { exec.WriteGuestU32(pt, 512u); exec.WriteGuestU32(pt + 4u, 384u); }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetCursorInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t pci = 0; if (!exec.Pop32(cpu, pci)) return false;
        if (pci) {
            exec.WriteGuestU32(pci + 0u, 20u);
            { std::lock_guard<std::mutex> lock(g_gdi_mu);
              exec.WriteGuestU32(pci + 4u, g_show_count >= 0 && g_current_cursor != 0u ? 1u : 0u);
              exec.WriteGuestU32(pci + 8u, g_current_cursor); }
            exec.WriteGuestU32(pci + 12u, 512u);
            exec.WriteGuestU32(pci + 16u, 384u);
        }
        cpu.regs[0] = 1u; return true;
    });
    // SetCursor(hCursor) -> previous cursor. A cursor loaded from a file is handed to the host
    // (main.cpp builds the native cursor); NULL hides it; any other handle is the system arrow.
    RegisterImportHandler("SetCursor", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        std::lock_guard<std::mutex> lock(g_gdi_mu);
        const uint32_t prev = g_current_cursor;
        g_current_cursor = h;
        // Republish also when a device cursor took the pointer since: the game choosing a USER32
        // cursor again (even the same one) hands it back.
        if (h != prev || g_published_d3d_generation != HostCursorD3DGeneration()) PublishCurrentCursorLocked();
        cpu.regs[0] = prev; return true;
    });
    RegisterImportHandler("CreateIconIndirect", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        // CreateIconIndirect(ICONINFO*): {fIcon, xHotspot, yHotspot, hbmMask, hbmColor}. A pair
        // of bitmaps that came from GetIconInfo gives back a real cursor/icon the host can show
        // (hotspot from the struct); bitmaps we know nothing about still yield a unique handle
        // (the game may only use it for the window icon, 0x4eaa09).
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false;
        uint32_t ii[5] = {0, 0, 0, 0, 0};
        if (!p || !exec.ReadGuestBytes(p, ii, sizeof(ii))) { cpu.regs[0] = 0u; return true; }
        std::lock_guard<std::mutex> lock(g_gdi_mu);
        const uint32_t h = g_next_cursor_handle;
        g_next_cursor_handle += 4u;
        auto bm = g_bitmaps.find(ii[4] ? ii[4] : ii[3]);
        if (bm != g_bitmaps.end() && bm->second.cur) {
            auto cur = std::make_shared<DecodedWinCursor>(*bm->second.cur);
            cur->image.hot_x = std::min(ii[1], std::max(cur->image.width, 1u) - 1u);
            cur->image.hot_y = std::min(ii[2], std::max(cur->image.height, 1u) - 1u);
            cur->is_icon = ii[0] != 0u;
            g_cursors.emplace(h, std::move(cur));
        }
        if (TraceCursors()) std::fprintf(stderr, "[x86 cursor] CreateIconIndirect fIcon=%u hot(%u,%u) -> %#x%s\n", ii[0], ii[1], ii[2], h,
                                         g_cursors.count(h) ? "" : " (no image)");
        cpu.regs[0] = h; return true;
    });
    RegisterImportHandler("LoadCursorFromFileA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false;
        cpu.regs[0] = p ? LoadGuestCursorFile(exec.ReadGuestCString(p, 1024), "LoadCursorFromFileA") : 0u;
        return true;
    });
    RegisterImportHandler("LoadCursorFromFileW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false;
        cpu.regs[0] = p ? LoadGuestCursorFile(ReadGuestWideUtf8(exec, p), "LoadCursorFromFileW") : 0u;
        return true;
    });
    RegisterImportHandler("GetDC", [kMainHdc](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = kMainHdc; return true;
    });
    RegisterImportHandler("GetSysColor", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0; if (!exec.Pop32(cpu, idx)) return false;
        cpu.regs[0] = (idx == 15u) ? 0x00F0F0F0u : 0u; return true;
    });
    RegisterImportHandler("GetSysColorBrush", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0; if (!exec.Pop32(cpu, idx)) return false;
        cpu.regs[0] = 0x6C00u + (idx & 0x1Fu); return true;
    });
    RegisterImportHandler("SetCapture", [kMainHwnd](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = kMainHwnd; return true;
    });
    RegisterImportHandler("CreateSolidBrush", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t c = 0; if (!exec.Pop32(cpu, c)) return false; (void)c; cpu.regs[0] = 0x6C20u; return true;
    });
    RegisterImportHandler("CreateCompatibleDC", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hdc = 0; if (!exec.Pop32(cpu, hdc)) return false; (void)hdc; cpu.regs[0] = 0x6C30u; return true;
    });
    RegisterImportHandler("GetStockObject", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t i = 0; if (!exec.Pop32(cpu, i)) return false; cpu.regs[0] = 0x6C40u + (i & 0x1Fu); return true;
    });
    for (const char* u2_one : {"ValidateRect", "SetCursorPos", "ScreenToClient", "ClientToScreen",
                               "ChangeClipboardChain", "ReleaseDC", "SetWindowTextA", "KillTimer",
                               "UnregisterClassA", "ShowWindow", "EndPaint", "GetDCOrgEx"}) {
        RegisterImportHandler(u2_one, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a = 0, b = 0; if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b)) return false;
            (void)a; (void)b; cpu.regs[0] = 1u; return true;
        });
    }
    RegisterImportHandler("EqualRect", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t r1 = 0, r2 = 0; if (!exec.Pop32(cpu, r1) || !exec.Pop32(cpu, r2)) return false;
        if (!r1 || !r2) { cpu.regs[0] = 0u; return true; }
        uint32_t a[4]{}, b[4]{};
        exec.ReadGuestBytes(r1, a, 16); exec.ReadGuestBytes(r2, b, 16);
        cpu.regs[0] = (std::memcmp(a, b, 16) == 0) ? 1u : 0u; return true;
    });
    for (const char* gr2 : {"GetWindowRect", "GetClientRect"}) {
        RegisterImportHandler(gr2, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t h = 0, rc = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, rc)) return false;
            (void)h;
            if (rc) {
                exec.WriteGuestU32(rc + 0u, 0u); exec.WriteGuestU32(rc + 4u, 0u);
                exec.WriteGuestU32(rc + 8u, 1024u); exec.WriteGuestU32(rc + 12u, 768u);
            }
            cpu.regs[0] = 1u; return true;
        });
    }
    RegisterImportHandler("GetWindowPlacement", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, pl = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, pl)) return false;
        (void)h;
        if (pl) {
            std::vector<uint8_t> z(44, 0);
            exec.WriteGuestBytes(pl, z.data(), z.size());
            exec.WriteGuestU32(pl + 0u, 44u);
            exec.WriteGuestU32(pl + 8u, 1u);
            exec.WriteGuestU32(pl + 36u, 1024u);
            exec.WriteGuestU32(pl + 40u, 768u);
        }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SetClipboardData", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t fmt = 0, mem = 0; if (!exec.Pop32(cpu, fmt) || !exec.Pop32(cpu, mem)) return false;
        (void)fmt; cpu.regs[0] = mem; return true;
    });
    RegisterImportHandler("BeginPaint", [kMainHdc](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, ps = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, ps)) return false;
        (void)h;
        if (ps) { std::vector<uint8_t> z(64, 0); exec.WriteGuestBytes(ps, z.data(), 64); exec.WriteGuestU32(ps, kMainHdc); }
        cpu.regs[0] = kMainHdc; return true;
    });
    RegisterImportHandler("GetWindowLongA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, idx = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, idx)) return false;
        (void)h; cpu.regs[0] = (idx == 0xFFFFFFF0u) ? 0x10CF0000u : 0u; return true;
    });
    RegisterImportHandler("SetWindowLongA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, idx = 0, nw = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, idx) || !exec.Pop32(cpu, nw)) return false;
        (void)h; (void)idx; (void)nw; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("LoadIconA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0; if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b)) return false;
        (void)a; (void)b; cpu.regs[0] = 0x6B20u; return true;
    });
    RegisterImportHandler("LoadCursorA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        // LoadCursorA(hInstance, lpCursorName): MAKEINTRESOURCE(IDC_*) with a NULL instance is a
        // system cursor; anything else (a module resource) falls back to the arrow.
        uint32_t inst = 0, name = 0; if (!exec.Pop32(cpu, inst) || !exec.Pop32(cpu, name)) return false;
        cpu.regs[0] = (inst == 0u && name <= 0xFFFFu && IsSystemCursorId(name)) ? kSystemCursorBase + name : kArrowCursor;
        if (TraceCursors()) std::fprintf(stderr, "[x86 cursor] LoadCursorA(%#x, %#x) -> %#x\n", inst, name, cpu.regs[0]);
        return true;
    });
    RegisterImportHandler("GetAncestor", [kMainHwnd](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0; if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b)) return false;
        (void)a; (void)b; cpu.regs[0] = kMainHwnd; return true;
    });
    // GetIconInfo(hIcon, ICONINFO*): {fIcon, xHotspot, yHotspot, hbmMask, hbmColor}. For a loaded
    // cursor the two bitmaps are new objects the caller frees with DeleteObject (0xeb9d1b); a
    // 1-bit cursor has no hbmColor and a w x 2h mask (AND on top, XOR below).
    RegisterImportHandler("GetIconInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ic = 0, pii = 0; if (!exec.Pop32(cpu, ic) || !exec.Pop32(cpu, pii)) return false;
        std::lock_guard<std::mutex> lock(g_gdi_mu);
        const auto it = g_cursors.find(ic);
        if (it == g_cursors.end()) {
            if (pii) { std::vector<uint8_t> z(20, 0); exec.WriteGuestBytes(pii, z.data(), 20); exec.WriteGuestU32(pii, 1u); }
            cpu.regs[0] = 1u; return true;
        }
        const auto& cur = it->second;
        const uint32_t hbm_mask = g_next_bitmap_handle;
        g_next_bitmap_handle += 4u;
        g_bitmaps[hbm_mask] = GuestBitmap{cur, true};
        uint32_t hbm_color = 0u;
        if (!cur->monochrome) {
            hbm_color = g_next_bitmap_handle;
            g_next_bitmap_handle += 4u;
            g_bitmaps[hbm_color] = GuestBitmap{cur, false};
        }
        if (pii) {
            const uint32_t ii[5] = {cur->is_icon ? 1u : 0u, cur->image.hot_x, cur->image.hot_y, hbm_mask, hbm_color};
            exec.WriteGuestBytes(pii, ii, sizeof(ii));
        }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetWindowThreadProcessId", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, pid_va = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, pid_va)) return false;
        (void)h; if (pid_va) exec.WriteGuestU32(pid_va, 1000u);
        cpu.regs[0] = 1001u; return true;
    });
    RegisterImportHandler("CharUpperBuffA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0, len = 0; if (!exec.Pop32(cpu, buf) || !exec.Pop32(cpu, len)) return false;
        if (buf && len > 0) {
            for (uint32_t i = 0; i < len; ++i) {
                uint8_t b = 0;
                if (exec.ReadGuestBytes(buf + i, &b, 1) && win32kbd::Cp1252Upper(b) != b) {
                    b = win32kbd::Cp1252Upper(b);
                    exec.WriteGuestBytes(buf + i, &b, 1);
                }
            }
        }
        cpu.regs[0] = len; return true;
    });
    RegisterImportHandler("CharLowerBuffA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0, len = 0; if (!exec.Pop32(cpu, buf) || !exec.Pop32(cpu, len)) return false;
        if (buf && len > 0) {
            for (uint32_t i = 0; i < len; ++i) {
                uint8_t b = 0;
                if (exec.ReadGuestBytes(buf + i, &b, 1) && win32kbd::Cp1252Lower(b) != b) {
                    b = win32kbd::Cp1252Lower(b);
                    exec.WriteGuestBytes(buf + i, &b, 1);
                }
            }
        }
        cpu.regs[0] = len; return true;
    });
    RegisterImportHandler("SelectObject", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hdc = 0, obj = 0; if (!exec.Pop32(cpu, hdc) || !exec.Pop32(cpu, obj)) return false;
        (void)hdc; (void)obj; cpu.regs[0] = 0x6C50u; return true;
    });
    RegisterImportHandler("GetClipBox", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hdc = 0, rc = 0; if (!exec.Pop32(cpu, hdc) || !exec.Pop32(cpu, rc)) return false;
        (void)hdc;
        if (rc) {
            const DesktopSize d = HostDesktop();
            exec.WriteGuestU32(rc + 0u, 0u); exec.WriteGuestU32(rc + 4u, 0u);
            exec.WriteGuestU32(rc + 8u, d.w); exec.WriteGuestU32(rc + 12u, d.h);
        }
        cpu.regs[0] = 2u; return true; // SIMPLEREGION
    });
    RegisterImportHandler("GetDeviceCaps", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hdc = 0, idx = 0; if (!exec.Pop32(cpu, hdc) || !exec.Pop32(cpu, idx)) return false;
        (void)hdc;
        const DesktopSize d = HostDesktop();
        uint32_t v = 0;
        if (idx == 8) v = d.w;       // HORZRES
        else if (idx == 10) v = d.h; // VERTRES
        else if (idx == 12) v = 32u;
        else if (idx == 14) v = 1u;
        else if (idx == 24) v = 0xFFFFFFFFu;
        else if (idx == 38) v = 0x7E99u;
        else if (idx == 88 || idx == 90) v = 96u;
        cpu.regs[0] = v; return true;
    });
    RegisterImportHandler("OffsetRect", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t rc = 0, dx = 0, dy = 0;
        if (!exec.Pop32(cpu, rc) || !exec.Pop32(cpu, dx) || !exec.Pop32(cpu, dy)) return false;
        if (rc) {
            int32_t r[4]{}; exec.ReadGuestBytes(rc, r, 16);
            r[0] += static_cast<int32_t>(dx); r[2] += static_cast<int32_t>(dx);
            r[1] += static_cast<int32_t>(dy); r[3] += static_cast<int32_t>(dy);
            exec.WriteGuestBytes(rc, r, 16);
        }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("IntersectRect", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dst = 0, s1 = 0, s2 = 0;
        if (!exec.Pop32(cpu, dst) || !exec.Pop32(cpu, s1) || !exec.Pop32(cpu, s2)) return false;
        if (!dst || !s1 || !s2) { cpu.regs[0] = 0u; return true; }
        int32_t a[4]{}, b[4]{}; exec.ReadGuestBytes(s1, a, 16); exec.ReadGuestBytes(s2, b, 16);
        int32_t r[4] = {std::max(a[0], b[0]), std::max(a[1], b[1]), std::min(a[2], b[2]), std::min(a[3], b[3])};
        const bool ok = (r[0] < r[2] && r[1] < r[3]);
        if (!ok) std::memset(r, 0, sizeof(r));
        exec.WriteGuestBytes(dst, r, 16);
        cpu.regs[0] = ok ? 1u : 0u; return true;
    });
    for (const char* u3_one : {"InvalidateRect", "GetClassInfoA", "FillRect"}) {
        RegisterImportHandler(u3_one, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 1u; return true;
        });
    }
    RegisterImportHandler("GetObjectA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, c = 0, pv = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, c) || !exec.Pop32(cpu, pv)) return false;
        {
            std::lock_guard<std::mutex> lock(g_gdi_mu);
            const auto it = g_bitmaps.find(h);
            if (it != g_bitmaps.end()) {
                // BITMAP {bmType, bmWidth, bmHeight, bmWidthBytes, WORD bmPlanes, WORD bmBitsPixel, bmBits}
                const GuestBitmap& b = it->second;
                const uint32_t width_bytes = b.is_mask ? ((b.width() + 15u) / 16u) * 2u : b.width() * 4u;
                uint8_t bm[24]{};
                const uint32_t f[4] = {0u, b.width(), b.height(), width_bytes};
                std::memcpy(bm, f, 16);
                const uint16_t planes = 1u, bits = b.bpp();
                std::memcpy(bm + 16, &planes, 2);
                std::memcpy(bm + 18, &bits, 2);
                const uint32_t n = pv ? std::min<uint32_t>(c, sizeof(bm)) : static_cast<uint32_t>(sizeof(bm));
                if (pv && n) exec.WriteGuestBytes(pv, bm, n);
                cpu.regs[0] = n; return true;
            }
        }
        if (pv && c > 0) { std::vector<uint8_t> z(c, 0); exec.WriteGuestBytes(pv, z.data(), z.size()); }
        cpu.regs[0] = c; return true;
    });
    RegisterImportHandler("CreateCompatibleBitmap", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x6C60u; return true;
    });
    for (const char* u4_one : {"PostMessageA", "AdjustWindowRectEx"}) {
        RegisterImportHandler(u4_one, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 1u; return true;
        });
    }
    for (const char* u4_zero : {"SendMessageA", "DefWindowProcA"}) {
        RegisterImportHandler(u4_zero, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    RegisterImportHandler("SetTimer", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, id = 0, el = 0, fn = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, id) || !exec.Pop32(cpu, el) || !exec.Pop32(cpu, fn)) return false;
        (void)h; (void)el; (void)fn; cpu.regs[0] = id ? id : 1u; return true;
    });
    RegisterImportHandler("CreateDCA", [kMainHdc](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = kMainHdc; return true;
    });
    RegisterImportHandler("SetRect", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t rc = 0, l = 0, t = 0, r = 0, b = 0;
        if (!exec.Pop32(cpu, rc) || !exec.Pop32(cpu, l) || !exec.Pop32(cpu, t) ||
            !exec.Pop32(cpu, r) || !exec.Pop32(cpu, b)) return false;
        if (rc) {
            exec.WriteGuestU32(rc + 0u, l); exec.WriteGuestU32(rc + 4u, t);
            exec.WriteGuestU32(rc + 8u, r); exec.WriteGuestU32(rc + 12u, b);
        }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("PeekMessageA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 5; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0u; return true;
    });
    // SystemParametersInfoA(uiAction, uiParam, pvParam, fWinIni). Only SPI_GETWORKAREA fills its
    // output: the multimon.h fallback (used when EnumDisplayMonitors is missing) reads the work area
    // from here, and an unwritten RECT left the window with a garbage width.
    RegisterImportHandler("SystemParametersInfoA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a[4]{};
        for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
        constexpr uint32_t kSpiGetWorkArea = 0x30u;
        if (a[0] == kSpiGetWorkArea && a[2]) {
            const DesktopSize d = HostDesktop();
            const uint32_t rc[4] = {0u, 0u, d.w, d.h};
            exec.WriteGuestBytes(a[2], rc, sizeof(rc));
        }
        cpu.regs[0] = 1u; return true;
    });
    // LoadImage{A,W}(hInst, name, type, cx, cy, fuLoad). Cursors and icons with LR_LOADFROMFILE
    // are decoded for real; everything else keeps the placeholder handle.
    for (const bool wide : {false, true}) {
        RegisterImportHandler(wide ? "LoadImageW" : "LoadImageA", [wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a[6]{};
            for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
            constexpr uint32_t kImageIcon = 1u, kImageCursor = 2u, kLrLoadFromFile = 0x10u;
            if ((a[2] == kImageCursor || a[2] == kImageIcon) && (a[5] & kLrLoadFromFile) && a[1] > 0xFFFFu) {
                const std::string path = wide ? ReadGuestWideUtf8(exec, a[1]) : exec.ReadGuestCString(a[1], 1024);
                cpu.regs[0] = LoadGuestCursorFile(path, wide ? "LoadImageW" : "LoadImageA");
                return true;
            }
            cpu.regs[0] = 0x6B30u; return true;
        });
    }
    RegisterImportHandler("MoveWindow", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 6; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CreateDIBSection", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hdc = 0, pbmi = 0, usage = 0, ppv = 0, hsec = 0, off = 0;
        if (!exec.Pop32(cpu, hdc) || !exec.Pop32(cpu, pbmi) || !exec.Pop32(cpu, usage) ||
            !exec.Pop32(cpu, ppv) || !exec.Pop32(cpu, hsec) || !exec.Pop32(cpu, off)) return false;
        (void)hdc; (void)pbmi; (void)usage; (void)hsec; (void)off;
        uint32_t bits = exec.GuestAlloc(1024u * 1024u);
        if (ppv) exec.WriteGuestU32(ppv, bits);
        cpu.regs[0] = bits ? 0x6C70u : 0u; return true;
    });
    RegisterImportHandler("SetWindowPos", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 7; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CreateCursor", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 7; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x6B02u; return true;
    });
    // GetDIBits(hdc, hbm, uStartScan, cScanLines, lpvBits, lpbmi, uUsage) on a cursor bitmap:
    // 32 bpp BI_RGB rows (bottom-up unless biHeight < 0). Mask bits read as 0x000000 / 0xFFFFFF.
    RegisterImportHandler("GetDIBits", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a[7]{};
        for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
        std::lock_guard<std::mutex> lock(g_gdi_mu);
        const auto it = g_bitmaps.find(a[1]);
        if (it == g_bitmaps.end() || !a[5]) { cpu.regs[0] = a[3]; return true; }
        const GuestBitmap& b = it->second;
        const uint32_t w = b.width(), h = b.height();
        int32_t bi_height = 0; uint16_t bit_count = 0; uint32_t compression = 0;
        exec.ReadGuestBytes(a[5] + 8u, &bi_height, 4);
        exec.ReadGuestBytes(a[5] + 14u, &bit_count, 2);
        exec.ReadGuestBytes(a[5] + 16u, &compression, 4);
        if (!a[4]) { // query: fill the BITMAPINFOHEADER
            const uint16_t planes = 1u, bpp = b.bpp();
            const uint32_t stride = ((w * bpp + 31u) / 32u) * 4u;
            exec.WriteGuestU32(a[5] + 4u, w);
            exec.WriteGuestU32(a[5] + 8u, h);
            exec.WriteGuestBytes(a[5] + 12u, &planes, 2);
            exec.WriteGuestBytes(a[5] + 14u, &bpp, 2);
            exec.WriteGuestU32(a[5] + 16u, 0u);
            exec.WriteGuestU32(a[5] + 20u, stride * h);
            cpu.regs[0] = 1u; return true;
        }
        if (bit_count != 32u || compression != 0u) { cpu.regs[0] = 0u; return true; }
        const bool top_down = bi_height < 0;
        const auto& cur = *b.cur;
        const uint32_t ch = cur.image.height;
        std::vector<uint32_t> row(w);
        uint32_t copied = 0;
        for (uint32_t i = 0; i < a[3]; ++i) {
            const uint32_t scan = a[2] + i;
            if (scan >= h) break;
            const uint32_t y = top_down ? scan : h - 1u - scan; // top-down row in the bitmap
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t px = 0;
                if (!b.is_mask) {
                    px = cur.xor_bgra[static_cast<size_t>(y) * w + x];
                } else if (y < ch) {
                    px = cur.and_mask[static_cast<size_t>(y) * w + x] ? 0x00FFFFFFu : 0u;
                } else { // 1-bit cursor: XOR half of the mask bitmap
                    px = (cur.xor_bgra[static_cast<size_t>(y - ch) * w + x] & 0x00FFFFFFu) ? 0x00FFFFFFu : 0u;
                }
                row[x] = px;
            }
            exec.WriteGuestBytes(a[4] + i * w * 4u, row.data(), w * 4u);
            ++copied;
        }
        cpu.regs[0] = copied; return true;
    });
    for (const char* dib7 : {"SetDIBits"}) {
        RegisterImportHandler(dib7, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t d = 0, lines = 0;
            for (int i = 0; i < 3; ++i) { if (!exec.Pop32(cpu, d)) return false; }
            if (!exec.Pop32(cpu, lines)) return false;
            for (int i = 0; i < 3; ++i) { if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = lines; return true;
        });
    }
    RegisterImportHandler("StretchBlt", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 11; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });

    // ADVAPI32 Registry (connected to Win32Registry in win32_system.hpp) & GetUserName
    // Guest UTF-16 string (at most 1024 units); read_w_ascii hands it to the A API as the
    // registry's UTF-8 (macky/win32_registry.hpp).
    auto read_w16 = [](X86HybridExecutor& exec, uint32_t va) -> std::u16string {
        std::u16string s;
        if (!va) return s;
        for (uint32_t i = 0; i < 1024u; ++i) {
            uint16_t ch = 0;
            if (!exec.ReadGuestBytes(va + i * 2u, &ch, 2) || ch == 0) break;
            s.push_back(static_cast<char16_t>(ch));
        }
        return s;
    };
    auto read_w_ascii = [read_w16](X86HybridExecutor& exec, uint32_t va) -> std::string {
        return macky::RegistryNarrow(read_w16(exec, va));
    };
    auto to_hkey = [](uint32_t h) -> HKEY {
        return reinterpret_cast<HKEY>(static_cast<uintptr_t>(h));
    };
    RegisterImportHandler("RegOpenKeyExA", [to_hkey](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, sub = 0, opts = 0, sam = 0, out = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, sub) || !exec.Pop32(cpu, opts) ||
            !exec.Pop32(cpu, sam) || !exec.Pop32(cpu, out)) return false;
        const std::string sub_s = sub ? exec.ReadGuestCString(sub, 1024) : "";
        HKEY res_k = nullptr;
        LSTATUS st = macky::RegOpenKeyExA(to_hkey(hk), sub ? sub_s.c_str() : nullptr, opts, sam, out ? &res_k : nullptr);
        if (out && st == 0) exec.WriteGuestU32(out, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(res_k)));
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegOpenKeyExW", [to_hkey, read_w_ascii](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, sub = 0, opts = 0, sam = 0, out = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, sub) || !exec.Pop32(cpu, opts) ||
            !exec.Pop32(cpu, sam) || !exec.Pop32(cpu, out)) return false;
        const std::string sub_s = sub ? read_w_ascii(exec, sub) : "";
        HKEY res_k = nullptr;
        LSTATUS st = macky::RegOpenKeyExA(to_hkey(hk), sub ? sub_s.c_str() : nullptr, opts, sam, out ? &res_k : nullptr);
        if (out && st == 0) exec.WriteGuestU32(out, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(res_k)));
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegOpenKeyA", [to_hkey](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, sub = 0, out = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, sub) || !exec.Pop32(cpu, out)) return false;
        const std::string sub_s = sub ? exec.ReadGuestCString(sub, 1024) : "";
        HKEY res_k = nullptr;
        LSTATUS st = macky::RegOpenKeyExA(to_hkey(hk), sub ? sub_s.c_str() : nullptr, 0u, KEY_ALL_ACCESS, out ? &res_k : nullptr);
        if (out && st == 0) exec.WriteGuestU32(out, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(res_k)));
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegCreateKeyExA", [to_hkey](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, sub = 0, rsv = 0, cls = 0, opts = 0, sam = 0, sa = 0, out = 0, disp_va = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, sub) || !exec.Pop32(cpu, rsv) ||
            !exec.Pop32(cpu, cls) || !exec.Pop32(cpu, opts) || !exec.Pop32(cpu, sam) ||
            !exec.Pop32(cpu, sa) || !exec.Pop32(cpu, out) || !exec.Pop32(cpu, disp_va)) return false;
        (void)sa;
        const std::string sub_s = sub ? exec.ReadGuestCString(sub, 1024) : "";
        const std::string cls_s = cls ? exec.ReadGuestCString(cls, 256) : "";
        HKEY res_k = nullptr;
        DWORD disp = 0;
        LSTATUS st = macky::RegCreateKeyExA(to_hkey(hk), sub ? sub_s.c_str() : nullptr, rsv,
                                            cls ? cls_s.c_str() : nullptr, opts, sam, nullptr,
                                            out ? &res_k : nullptr, disp_va ? &disp : nullptr);
        if (out && st == 0) exec.WriteGuestU32(out, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(res_k)));
        if (disp_va && st == 0) exec.WriteGuestU32(disp_va, disp);
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegCreateKeyExW", [to_hkey, read_w_ascii](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, sub = 0, rsv = 0, cls = 0, opts = 0, sam = 0, sa = 0, out = 0, disp_va = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, sub) || !exec.Pop32(cpu, rsv) ||
            !exec.Pop32(cpu, cls) || !exec.Pop32(cpu, opts) || !exec.Pop32(cpu, sam) ||
            !exec.Pop32(cpu, sa) || !exec.Pop32(cpu, out) || !exec.Pop32(cpu, disp_va)) return false;
        (void)sa;
        const std::string sub_s = sub ? read_w_ascii(exec, sub) : "";
        const std::string cls_s = cls ? read_w_ascii(exec, cls) : "";
        HKEY res_k = nullptr;
        DWORD disp = 0;
        LSTATUS st = macky::RegCreateKeyExA(to_hkey(hk), sub ? sub_s.c_str() : nullptr, rsv,
                                            cls ? cls_s.c_str() : nullptr, opts, sam, nullptr,
                                            out ? &res_k : nullptr, disp_va ? &disp : nullptr);
        if (out && st == 0) exec.WriteGuestU32(out, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(res_k)));
        if (disp_va && st == 0) exec.WriteGuestU32(disp_va, disp);
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegCreateKeyA", [to_hkey](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, sub = 0, out = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, sub) || !exec.Pop32(cpu, out)) return false;
        const std::string sub_s = sub ? exec.ReadGuestCString(sub, 1024) : "";
        HKEY res_k = nullptr;
        LSTATUS st = macky::RegCreateKeyExA(to_hkey(hk), sub ? sub_s.c_str() : nullptr, 0u, nullptr,
                                            REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, nullptr,
                                            out ? &res_k : nullptr, nullptr);
        if (out && st == 0) exec.WriteGuestU32(out, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(res_k)));
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegQueryValueExA", [to_hkey](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, val = 0, rsv = 0, type_va = 0, data_va = 0, cb_va = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, val) || !exec.Pop32(cpu, rsv) ||
            !exec.Pop32(cpu, type_va) || !exec.Pop32(cpu, data_va) || !exec.Pop32(cpu, cb_va)) return false;
        (void)rsv;
        const std::string val_s = val ? exec.ReadGuestCString(val, 512) : "";
        DWORD type = 0, cb = 0;
        if (cb_va) exec.ReadGuestU32(cb_va, cb);
        std::vector<BYTE> buf(data_va ? std::min<uint32_t>(cb, 65536u) : 0u, 0);
        LSTATUS st = macky::RegQueryValueExA(to_hkey(hk), val ? val_s.c_str() : nullptr, nullptr,
                                             type_va ? &type : nullptr,
                                             (data_va && !buf.empty()) ? buf.data() : nullptr,
                                             cb_va ? &cb : nullptr);
        if (type_va && (st == 0 || st == ERROR_MORE_DATA)) exec.WriteGuestU32(type_va, type);
        if (cb_va) exec.WriteGuestU32(cb_va, cb);
        if (st == 0 && data_va && cb > 0 && cb <= buf.size()) exec.WriteGuestBytes(data_va, buf.data(), cb);
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    // W data (UTF-16 strings, sizes in bytes of UTF-16) comes from the shared registry module.
    RegisterImportHandler("RegQueryValueExW", [to_hkey, read_w16](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, val = 0, rsv = 0, type_va = 0, data_va = 0, cb_va = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, val) || !exec.Pop32(cpu, rsv) ||
            !exec.Pop32(cpu, type_va) || !exec.Pop32(cpu, data_va) || !exec.Pop32(cpu, cb_va)) return false;
        (void)rsv;
        const std::u16string val_s = read_w16(exec, val);
        DWORD type = 0, cb = 0;
        if (cb_va) exec.ReadGuestU32(cb_va, cb);
        std::vector<BYTE> buf(data_va ? std::min<uint32_t>(cb, 65536u) : 0u, 0);
        BYTE probe = 0; // a zero-size guest buffer still asks for the data (ERROR_MORE_DATA)
        LSTATUS st = macky::RegQueryValueExW(to_hkey(hk), val ? val_s.c_str() : nullptr, nullptr,
                                             type_va ? &type : nullptr,
                                             data_va ? (buf.empty() ? &probe : buf.data()) : nullptr,
                                             cb_va ? &cb : nullptr);
        if (type_va && (st == 0 || st == ERROR_MORE_DATA)) exec.WriteGuestU32(type_va, type);
        if (cb_va && (st == 0 || st == ERROR_MORE_DATA)) exec.WriteGuestU32(cb_va, cb);
        if (st == 0 && data_va && cb > 0 && cb <= buf.size()) exec.WriteGuestBytes(data_va, buf.data(), cb);
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegSetValueExA", [to_hkey](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, val = 0, rsv = 0, type = 0, data_va = 0, cb = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, val) || !exec.Pop32(cpu, rsv) ||
            !exec.Pop32(cpu, type) || !exec.Pop32(cpu, data_va) || !exec.Pop32(cpu, cb)) return false;
        const std::string val_s = val ? exec.ReadGuestCString(val, 512) : "";
        std::vector<BYTE> buf(std::min<uint32_t>(cb, 65536u), 0);
        if (data_va && !buf.empty()) exec.ReadGuestBytes(data_va, buf.data(), buf.size());
        LSTATUS st = macky::RegSetValueExA(to_hkey(hk), val ? val_s.c_str() : nullptr, rsv, type,
                                           buf.empty() ? nullptr : buf.data(), static_cast<DWORD>(buf.size()));
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegSetValueExW", [to_hkey, read_w16](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0, val = 0, rsv = 0, type = 0, data_va = 0, cb = 0;
        if (!exec.Pop32(cpu, hk) || !exec.Pop32(cpu, val) || !exec.Pop32(cpu, rsv) ||
            !exec.Pop32(cpu, type) || !exec.Pop32(cpu, data_va) || !exec.Pop32(cpu, cb)) return false;
        const std::u16string val_s = read_w16(exec, val);
        std::vector<BYTE> buf(std::min<uint32_t>(cb, 65536u), 0);
        if (data_va && !buf.empty()) exec.ReadGuestBytes(data_va, buf.data(), buf.size());
        LSTATUS st = macky::RegSetValueExW(to_hkey(hk), val ? val_s.c_str() : nullptr, rsv, type,
                                           buf.empty() ? nullptr : buf.data(), static_cast<DWORD>(buf.size()));
        cpu.regs[0] = static_cast<uint32_t>(st); return true;
    });
    RegisterImportHandler("RegCloseKey", [to_hkey](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hk = 0; if (!exec.Pop32(cpu, hk)) return false;
        cpu.regs[0] = static_cast<uint32_t>(macky::RegCloseKey(to_hkey(hk))); return true;
    });
    // RegEnumKeyEx{A,W}(hKey, index, name, &cchName, reserved, class, &cchClass, lastWrite)
    for (const bool wide : {false, true}) {
        RegisterImportHandler(wide ? "RegEnumKeyExW" : "RegEnumKeyExA", [to_hkey, wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a[8] = {};
            for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
            DWORD cch = 0;
            if (a[3]) exec.ReadGuestU32(a[3], cch);
            const uint32_t cap = std::max<uint32_t>(1u, std::min<uint32_t>(cch, 4096u));
            if (a[3]) cch = std::min<DWORD>(cch, cap);
            LSTATUS st;
            if (wide) {
                std::vector<char16_t> name(cap);
                st = macky::RegEnumKeyExW(to_hkey(a[0]), a[1], a[2] ? name.data() : nullptr, a[3] ? &cch : nullptr);
                if (st == 0) exec.WriteGuestBytes(a[2], name.data(), (cch + 1u) * 2u);
            } else {
                std::vector<char> name(cap);
                st = macky::RegEnumKeyExA(to_hkey(a[0]), a[1], a[2] ? name.data() : nullptr, a[3] ? &cch : nullptr);
                if (st == 0) exec.WriteGuestBytes(a[2], name.data(), cch + 1u);
            }
            if (a[3] && (st == 0 || st == ERROR_MORE_DATA)) exec.WriteGuestU32(a[3], cch);
            if (st == 0 && a[6]) exec.WriteGuestU32(a[6], 0u);
            if (st == 0 && a[7]) { const uint32_t z[2] = {0, 0}; exec.WriteGuestBytes(a[7], z, 8); }
            cpu.regs[0] = static_cast<uint32_t>(st); return true;
        });
        // RegEnumValue{A,W}(hKey, index, name, &cchName, reserved, &type, data, &cbData)
        RegisterImportHandler(wide ? "RegEnumValueW" : "RegEnumValueA", [to_hkey, wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a[8] = {};
            for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
            DWORD cch = 0, cb = 0;
            if (a[3]) exec.ReadGuestU32(a[3], cch);
            if (a[7]) exec.ReadGuestU32(a[7], cb);
            const uint32_t cap = std::max<uint32_t>(1u, std::min<uint32_t>(cch, 4096u));
            if (a[3]) cch = std::min<DWORD>(cch, cap);
            std::vector<BYTE> data(std::max<uint32_t>(1u, std::min<uint32_t>(cb, 65536u)));
            if (a[7]) cb = std::min<DWORD>(cb, static_cast<DWORD>(data.size()));
            DWORD type = 0;
            LSTATUS st;
            if (wide) {
                std::vector<char16_t> name(cap);
                st = macky::RegEnumValueW(to_hkey(a[0]), a[1], a[2] ? name.data() : nullptr, a[3] ? &cch : nullptr, &type,
                                          a[6] ? data.data() : nullptr, a[7] ? &cb : nullptr);
                if (st == 0) exec.WriteGuestBytes(a[2], name.data(), (cch + 1u) * 2u);
            } else {
                std::vector<char> name(cap);
                st = macky::RegEnumValueA(to_hkey(a[0]), a[1], a[2] ? name.data() : nullptr, a[3] ? &cch : nullptr, &type,
                                          a[6] ? data.data() : nullptr, a[7] ? &cb : nullptr);
                if (st == 0) exec.WriteGuestBytes(a[2], name.data(), cch + 1u);
            }
            if (a[3] && st == 0) exec.WriteGuestU32(a[3], cch);
            if (a[5] && (st == 0 || st == ERROR_MORE_DATA)) exec.WriteGuestU32(a[5], type);
            if (a[7] && (st == 0 || st == ERROR_MORE_DATA)) exec.WriteGuestU32(a[7], cb);
            if (st == 0 && a[6] && cb > 0) exec.WriteGuestBytes(a[6], data.data(), cb);
            cpu.regs[0] = static_cast<uint32_t>(st); return true;
        });
    }
    for (const char* rd2 : {"RegDeleteKeyA", "RegDeleteKeyW", "RegDeleteValueA", "RegDeleteValueW"}) {
        RegisterImportHandler(rd2, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            for (int i = 0; i < 2; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
            cpu.regs[0] = 0u; return true;
        });
    }
    // RegQueryInfoKey{A,W}(hKey, class, &cchClass, reserved, &subkeys, &maxSubKeyLen, &maxClassLen,
    //                     &values, &maxValueNameLen, &maxValueLen, &cbSecurityDescriptor, &lastWrite)
    for (const bool wide : {false, true}) {
        RegisterImportHandler(wide ? "RegQueryInfoKeyW" : "RegQueryInfoKeyA", [to_hkey, wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a[12] = {};
            for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
            macky::RegKeyInfo info;
            const LSTATUS st = macky::RegQueryInfoKey(to_hkey(a[0]), wide, &info);
            if (st == 0) {
                const uint32_t outs[11] = {0, 0, 0, 0, info.subkeys, info.max_subkey_len, 0, info.values,
                                           info.max_value_name_len, info.max_value_len, 0};
                uint32_t cch_class = 0;
                if (a[1] && a[2] && exec.ReadGuestU32(a[2], cch_class) && cch_class > 0) {
                    const uint16_t nul = 0;
                    exec.WriteGuestBytes(a[1], &nul, wide ? 2u : 1u);
                }
                if (a[2]) exec.WriteGuestU32(a[2], 0u);
                for (int i = 4; i <= 10; ++i) if (a[i]) exec.WriteGuestU32(a[i], outs[i]);
                if (a[11]) { const uint32_t z[2] = {0, 0}; exec.WriteGuestBytes(a[11], z, 8); }
            }
            cpu.regs[0] = static_cast<uint32_t>(st); return true;
        });
    }
    RegisterImportHandler("GetUserNameA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0, pcb = 0; if (!exec.Pop32(cpu, buf) || !exec.Pop32(cpu, pcb)) return false;
        const char kUser[] = "macky";
        if (buf) exec.WriteGuestBytes(buf, kUser, sizeof(kUser));
        if (pcb) exec.WriteGuestU32(pcb, static_cast<uint32_t>(sizeof(kUser)));
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CreateWindowExA", [kMainHwnd](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ex_style = 0, cls = 0, name = 0, style = 0;
        uint32_t x = 0, y = 0, w = 0, h = 0;
        uint32_t parent = 0, menu = 0, hinst = 0, param = 0;
        if (!exec.Pop32(cpu, ex_style) || !exec.Pop32(cpu, cls) || !exec.Pop32(cpu, name) ||
            !exec.Pop32(cpu, style) || !exec.Pop32(cpu, x) || !exec.Pop32(cpu, y) ||
            !exec.Pop32(cpu, w) || !exec.Pop32(cpu, h) || !exec.Pop32(cpu, parent) ||
            !exec.Pop32(cpu, menu) || !exec.Pop32(cpu, hinst) || !exec.Pop32(cpu, param)) {
            return false;
        }
        (void)ex_style; (void)style; (void)x; (void)y; (void)parent; (void)menu; (void)hinst; (void)param;
        const std::string cls_str = (cls > 0xFFFFu) ? exec.ReadGuestCString(cls) : "";
        const std::string title_str = name ? exec.ReadGuestCString(name) : "";
        std::printf("[x86 CreateWindowExA] class='%s' title='%s' size=%ux%u -> hwnd=0x%08x\n",
                    cls_str.c_str(), title_str.c_str(), w, h, kMainHwnd);
        cpu.regs[0] = kMainHwnd;
        return true;
    });
    RegisterImportHandler("GetUserNameW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0, pcb = 0; if (!exec.Pop32(cpu, buf) || !exec.Pop32(cpu, pcb)) return false;
        const uint16_t kUserW[] = {'m','a','c','k','y',0};
        if (buf) exec.WriteGuestBytes(buf, kUserW, sizeof(kUserW));
        if (pcb) exec.WriteGuestU32(pcb, 6u);
        cpu.regs[0] = 1u; return true;
    });
    for (const char* gmi : {"GetMonitorInfoA", "GetMonitorInfoW"}) {
        const bool is_wide = (std::strcmp(gmi, "GetMonitorInfoW") == 0);
        RegisterImportHandler(gmi, [is_wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t hmon = 0, lpmi = 0;
            if (!exec.Pop32(cpu, hmon) || !exec.Pop32(cpu, lpmi)) return false;
            (void)hmon;
            if (!lpmi) { cpu.regs[0] = 0u; return true; }
            uint32_t cb = 0;
            exec.ReadGuestU32(lpmi, cb);
            if (cb >= 40u) {
                const DesktopSize d = HostDesktop();
                const uint32_t rects[9] = {
                    0u, 0u, d.w, d.h, // rcMonitor
                    0u, 0u, d.w, d.h, // rcWork
                    1u                   // MONITORINFOF_PRIMARY
                };
                exec.WriteGuestBytes(lpmi + 4u, rects, sizeof(rects));
            }
            if (!is_wide && cb >= 72u) {
                char dev[32]{};
                std::strncpy(dev, "\\\\.\\DISPLAY1", sizeof(dev) - 1);
                exec.WriteGuestBytes(lpmi + 40u, dev, sizeof(dev));
            } else if (is_wide && cb >= 104u) {
                uint16_t devw[32]{'\\','\\','.','\\','D','I','S','P','L','A','Y','1',0};
                exec.WriteGuestBytes(lpmi + 40u, devw, sizeof(devw));
            }
            cpu.regs[0] = 1u;
            return true;
        });
    }
    for (const char* mf : {"MonitorFromWindow", "MonitorFromRect"}) {
        RegisterImportHandler(mf, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a = 0, b = 0;
            if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b)) return false;
            (void)a; (void)b;
            cpu.regs[0] = 0x00010001u;
            return true;
        });
    }
    // EnumDisplayMonitors(hdc, lprcClip, lpfnEnum, dwData): one monitor, lpfnEnum(hMonitor, hdc,
    // &rcMonitor, dwData). It must exist: multimon.h only uses the real monitor APIs when all of
    // them resolve, and its fallback GetMonitorInfo rejects the HMONITOR that MonitorFromWindow
    // returns, leaving the caller's MONITORINFO unwritten.
    RegisterImportHandler("EnumDisplayMonitors", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hdc = 0, clip = 0, fn = 0, data = 0;
        if (!exec.Pop32(cpu, hdc) || !exec.Pop32(cpu, clip) || !exec.Pop32(cpu, fn) || !exec.Pop32(cpu, data)) return false;
        (void)clip;
        static uint32_t rc_va = 0;
        if (!rc_va) rc_va = exec.GuestAlloc(16u);
        if (!fn || !rc_va) { cpu.regs[0] = fn ? 0u : 1u; return true; }
        const DesktopSize d = HostDesktop();
        const uint32_t rc[4] = {0u, 0u, d.w, d.h};
        exec.WriteGuestBytes(rc_va, rc, sizeof(rc));
        exec.CallGuest(fn, {0x00010001u, hdc, rc_va, data}, [](HybridCpuState& c, X86HybridExecutor&) { c.regs[0] = 1u; });
        return true;
    });
    // EnumDisplayDevicesA(lpDevice, iDevNum, lpDisplayDevice, dwFlags): one adapter (or, with
    // lpDevice, one monitor on it), named like GetMonitorInfo's szDevice. Also required by multimon.h.
    RegisterImportHandler("EnumDisplayDevicesA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dev = 0, num = 0, out = 0, flags = 0;
        if (!exec.Pop32(cpu, dev) || !exec.Pop32(cpu, num) || !exec.Pop32(cpu, out) || !exec.Pop32(cpu, flags)) return false;
        (void)flags;
        uint32_t cb = 0;
        if (num != 0 || !out || !exec.ReadGuestU32(out, cb) || cb < 4u + 32u + 128u + 4u) { cpu.regs[0] = 0u; return true; }
        // DISPLAY_DEVICEA: cb, DeviceName[32], DeviceString[128], StateFlags, DeviceID[128], DeviceKey[128]
        std::vector<uint8_t> dd(std::min<uint32_t>(cb, 424u), 0);
        std::memcpy(dd.data(), &cb, 4);
        const char* name = dev ? "\\\\.\\DISPLAY1\\Monitor0" : "\\\\.\\DISPLAY1";
        const char* desc = dev ? "Generic PnP Monitor" : "Display Adapter";
        std::strncpy(reinterpret_cast<char*>(dd.data() + 4), name, 31);
        std::strncpy(reinterpret_cast<char*>(dd.data() + 36), desc, 127);
        const uint32_t state = dev ? 0x3u /* ACTIVE | ATTACHED */ : 0x5u; // ATTACHED_TO_DESKTOP | PRIMARY_DEVICE
        std::memcpy(dd.data() + 164, &state, 4);
        exec.WriteGuestBytes(out, dd.data(), dd.size());
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("MonitorFromPoint", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t x = 0, y = 0, flags = 0;
        if (!exec.Pop32(cpu, x) || !exec.Pop32(cpu, y) || !exec.Pop32(cpu, flags)) return false;
        (void)x; (void)y; (void)flags;
        cpu.regs[0] = 0x00010001u;
        return true;
    });
}

} // namespace macky
