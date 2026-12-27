#include "macky/x64_recomp/x64_shims_wic.hpp"

#include <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace macky {
namespace {

using com::Guid;
using Bytes = std::vector<uint8_t>;

constexpr const char* kDll = "macky.wic";
constexpr uint32_t kSOk = 0, kEPointer = 0x80004003u, kENoInterface = 0x80004002u, kENotImpl = 0x80004001u, kEInvalidArg = 0x80070057u,
                   kEOutOfMemory = 0x8007000Eu, kClassENoAggregation = 0x80040110u;
// wincodec.h
constexpr uint32_t kErrWrongState = 0x88982F04u, kErrNotInitialized = 0x88982F0Cu, kErrComponentNotFound = 0x88982F50u,
                   kErrBadImage = 0x88982F60u, kErrFrameMissing = 0x88982F62u, kErrUnsupportedPixelFormat = 0x88982F80u,
                   kErrInsufficientBuffer = 0x88982F8Cu;
constexpr uint32_t kInterpolationNearest = 0, kInterpolationFant = 3;
constexpr uint32_t kComponentPixelFormat = 0x20; // WICPixelFormat
constexpr uint32_t kMaxSide = 32768;

Guid G(const char16_t* s) {
    Guid g{};
    com::ParseGuid(s, g);
    return g;
}

// GUID_WICPixelFormat* {6fddc324-4e03-4bfe-b185-3d77768dc9NN}
Guid Classic(uint8_t nn) {
    Guid g = G(u"{6FDDC324-4E03-4BFE-B185-3D77768DC900}");
    g[15] = nn;
    return g;
}
const Guid k8bppIndexed = Classic(0x04), k8bppGray = Classic(0x08), k24bppBGR = Classic(0x0C), k24bppRGB = Classic(0x0D),
           k32bppBGRA = Classic(0x0F), k32bppPBGRA = Classic(0x10), k32bppRGBA = G(u"{F5C7AD2D-6A8D-43DD-A7A8-A29935261AE9}");

const Guid kIidUnknown = G(u"{00000000-0000-0000-C000-000000000046}"), kIidFactory = G(u"{EC5EC8A9-C395-4314-9C77-54D7A935FF70}"),
           kIidSequentialStream = G(u"{0C733A30-2A1C-11CE-ADE5-00AA0044773D}"), kIidIStream = G(u"{0000000C-0000-0000-C000-000000000046}"),
           kIidStream = G(u"{135FF860-22B7-4DDF-B0F6-218F4F299A43}"), kIidDecoder = G(u"{9EDDE9E7-8DEE-47EA-99DF-E6FAF2ED44BF}"),
           kIidSource = G(u"{00000120-A8F2-4877-BA0A-FD2B6645FB94}"), kIidFrame = G(u"{3B16811B-6A43-4EC9-A813-3D930C13B940}"),
           kIidConverter = G(u"{00000301-A8F2-4877-BA0A-FD2B6645FB94}"), kIidScaler = G(u"{00000302-A8F2-4877-BA0A-FD2B6645FB94}"),
           kIidComponentInfo = G(u"{23BC3F0A-698B-4357-886B-F24D50671334}"),
           kIidPixelFormatInfo = G(u"{E8EDA601-3D48-431A-AB44-69059BE88BBE}");

// Bits per pixel of the documented formats ("Native Pixel Formats Overview"); 0 = not one of them.
uint32_t BitsPerPixel(const Guid& g) {
    static const std::map<Guid, uint32_t> kBits = [] {
        std::map<Guid, uint32_t> m;
        const std::pair<uint8_t, uint32_t> classic[] = {
            {0x01, 1},  {0x02, 2},  {0x03, 4},  {0x04, 8},  {0x05, 1},   {0x06, 2},   {0x07, 4},   {0x08, 8},   {0x09, 16}, {0x0A, 16},
            {0x0B, 16}, {0x0C, 24}, {0x0D, 24}, {0x0E, 32}, {0x0F, 32},  {0x10, 32},  {0x11, 32},  {0x12, 48},  {0x13, 16}, {0x14, 32},
            {0x15, 48}, {0x16, 64}, {0x17, 64}, {0x18, 96}, {0x19, 128}, {0x1A, 128}, {0x1B, 128}, {0x1C, 32},  {0x1D, 64}, {0x1E, 128},
            {0x1F, 64}, {0x3A, 64}, {0x3B, 48}, {0x3D, 32}, {0x3E, 16},  {0x3F, 32},  {0x40, 64},  {0x41, 128}, {0x42, 64}};
        for (const auto& c : classic) m[Classic(c.first)] = c.second;
        m[k32bppRGBA] = 32;
        m[G(u"{3CC4A650-A527-4D37-A916-3142C7EBEDBA}")] = 32; // 32bppPRGBA
        m[G(u"{D98C6B95-3EFE-47D6-BB25-EB1748AB0CF1}")] = 32; // 32bppRGB
        m[G(u"{05EC7C2B-F1E6-4961-AD46-E1CC810A87D2}")] = 16; // 16bppBGRA5551
        m[G(u"{E6CD0116-EEBA-4161-AA85-27DD9FB3A895}")] = 8;  // 8bppAlpha
        m[G(u"{25238D72-FCF9-4522-B514-5578E5AD55E0}")] = 32; // 32bppRGBA1010102
        m[G(u"{00DE6B9A-C101-434B-B502-D0165EE1122C}")] = 32; // 32bppRGBA1010102XR
        return m;
    }();
    const auto it = kBits.find(g);
    return it == kBits.end() ? 0 : it->second;
}

std::string Name(const Guid& g) {
    const auto s = com::FormatGuid(g);
    return std::string(s.begin(), s.end());
}

struct Bitmap {
    uint32_t w = 0, h = 0;
    Guid format{};
    uint32_t bytes = 0; // per pixel
    Bytes px;           // tightly packed rows
    Bytes palette;      // 8bppIndexed: RGB triplets
};
using BitmapRef = std::shared_ptr<const Bitmap>;

template <typename T>
struct Cf {
    T ref;
    explicit Cf(T r) : ref(r) {}
    ~Cf() { if (ref) CFRelease(ref); }
    Cf(const Cf&) = delete;
    Cf& operator=(const Cf&) = delete;
};

bool IsWicContainer(CFStringRef type) {
    if (!type) return false;
    for (CFStringRef t : {CFSTR("public.png"), CFSTR("public.jpeg"), CFSTR("com.microsoft.bmp"), CFSTR("com.compuserve.gif"), CFSTR("public.tiff")})
        if (CFEqual(type, t)) return true;
    return false;
}

// DDS, a WIC codec since Windows 8.1 (learn.microsoft.com, "DDS Format Overview" and "Native pixel formats overview"): BC1, BC2
// and BC3 UNORM, decoded to 32bppBGRA or 32bppPBGRA. One frame per array slice and mip level. Not through ImageIO: which DDS
// files it reads depends on the macOS version.
struct Dds {
    uint32_t w = 0, h = 0, mips = 1, slices = 1, bc = 0; // bc: 1, 2 or 3
    bool premultiplied = false;
    size_t data = 0;
    uint32_t block() const { return bc == 1 ? 8 : 16; }
};

uint32_t Le32(const uint8_t* p) { return p[0] | uint32_t{p[1]} << 8 | uint32_t{p[2]} << 16 | uint32_t{p[3]} << 24; }
bool IsDds(const Bytes& f) { return f.size() >= 4 && Le32(f.data()) == 0x20534444u; }

uint32_t ParseDds(const Bytes& f, Dds& d) {
    if (f.size() < 128 || Le32(&f[4]) != 124 || Le32(&f[76]) != 32) return kErrBadImage;
    d.h = Le32(&f[12]);
    d.w = Le32(&f[16]);
    d.mips = std::max(1u, Le32(&f[28]));
    d.data = 128;
    const uint32_t cc = Le32(&f[80]) & 4 ? Le32(&f[84]) : 0;
    auto fourcc = [](const char* t) { return Le32(reinterpret_cast<const uint8_t*>(t)); };
    bool flat = !(Le32(&f[112]) & 0x200200u); // DDSCAPS2_CUBEMAP, DDSCAPS2_VOLUME
    if (cc == fourcc("DX10")) {
        if (f.size() < 148) return kErrBadImage;
        const uint32_t format = Le32(&f[128]);
        d.bc = format == 71 ? 1 : format == 74 ? 2 : format == 77 ? 3 : 0; // DXGI_FORMAT_BC1/BC2/BC3_UNORM
        flat = flat && Le32(&f[132]) == 3 && !(Le32(&f[136]) & 4);          // TEXTURE2D, not TEXTURECUBE
        d.slices = std::max(1u, Le32(&f[140]));
        // DDS_ALPHA_MODE_PREMULTIPLIED. What Windows reports for DDS_ALPHA_MODE_UNKNOWN is not documented: straight here.
        d.premultiplied = (Le32(&f[144]) & 7) == 2;
        d.data = 148;
    } else {
        d.bc = cc == fourcc("DXT1") ? 1 : cc == fourcc("DXT2") || cc == fourcc("DXT3") ? 2 : cc == fourcc("DXT4") || cc == fourcc("DXT5") ? 3 : 0;
        d.premultiplied = cc == fourcc("DXT1") || cc == fourcc("DXT2") || cc == fourcc("DXT4");
    }
    if (!d.bc || !flat) {
        std::fprintf(stderr, "[wic] pending: DDS that is not a 2D BC1, BC2 or BC3 texture\n");
        return kErrUnsupportedPixelFormat;
    }
    // Block-compressed images have sides that are multiples of 4 ("Block compression", learn.microsoft.com).
    if (!d.w || !d.h || d.w > kMaxSide || d.h > kMaxSide || d.w % 4 || d.h % 4 || d.mips > 16 || d.slices > 2048) return kErrBadImage;
    return kSOk;
}

uint32_t DecodeDds(const Bytes& f, uint32_t index, BitmapRef& out) {
    Dds d;
    if (const uint32_t hr = ParseDds(f, d)) return hr;
    if (index >= d.mips * d.slices) return kErrFrameMissing;
    size_t at = d.data;
    uint32_t w = d.w, h = d.h;
    for (uint32_t i = 0; i < index; ++i) {
        at += size_t{(w + 3) / 4} * ((h + 3) / 4) * d.block();
        const bool last = (i + 1) % d.mips == 0;
        w = last ? d.w : std::max(1u, w / 2);
        h = last ? d.h : std::max(1u, h / 2);
    }
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    if (at > f.size() || f.size() - at < size_t{bw} * bh * d.block()) return kErrBadImage;
    auto b = std::make_shared<Bitmap>();
    b->w = w;
    b->h = h;
    b->format = d.premultiplied ? k32bppPBGRA : k32bppBGRA;
    b->bytes = 4;
    b->px.resize(size_t{w} * h * 4);
    const uint8_t* src = f.data() + at;
    for (uint32_t by = 0; by < bh; ++by)
        for (uint32_t bx = 0; bx < bw; ++bx, src += d.block()) {
            const uint8_t* color = src + d.block() - 8;
            const uint32_t c[2] = {color[0] | uint32_t{color[1]} << 8, color[2] | uint32_t{color[3]} << 8};
            uint32_t pal[4][4]; // BGRA
            for (int k = 0; k < 2; ++k) {
                const uint32_t bl = c[k] & 31, g = c[k] >> 5 & 63, r = c[k] >> 11;
                pal[k][0] = bl << 3 | bl >> 2;
                pal[k][1] = g << 2 | g >> 4;
                pal[k][2] = r << 3 | r >> 2;
                pal[k][3] = 255;
            }
            const bool four = d.bc != 1 || c[0] > c[1];
            for (int k = 0; k < 4; ++k) {
                pal[2][k] = four ? (2 * pal[0][k] + pal[1][k]) / 3 : (pal[0][k] + pal[1][k]) / 2;
                pal[3][k] = four ? (pal[0][k] + 2 * pal[1][k]) / 3 : 0;
            }
            uint32_t ramp[8] = {src[0], src[1]}; // BC3 alpha
            for (uint32_t k = 2; k < 8; ++k)
                ramp[k] = src[0] > src[1] ? ((8 - k) * src[0] + (k - 1) * src[1]) / 7 : k < 6 ? ((6 - k) * src[0] + (k - 1) * src[1]) / 5 : k == 6 ? 0 : 255;
            uint64_t alpha = 0;
            for (int k = 0; k < 8; ++k) alpha |= uint64_t{src[k]} << 8 * k;
            const uint32_t bits = Le32(color + 4);
            for (uint32_t t = 0; t < 16; ++t) {
                const uint32_t x = bx * 4 + t % 4, y = by * 4 + t / 4;
                if (x >= w || y >= h) continue;
                const uint32_t* q = pal[bits >> 2 * t & 3];
                uint8_t* px = b->px.data() + (size_t{y} * w + x) * 4;
                for (int k = 0; k < 4; ++k) px[k] = static_cast<uint8_t>(q[k]);
                if (d.bc == 2) px[3] = static_cast<uint8_t>((alpha >> 4 * t & 15) * 17);
                if (d.bc == 3) px[3] = static_cast<uint8_t>(ramp[alpha >> (16 + 3 * t) & 7]);
            }
        }
    out = std::move(b);
    return kSOk;
}

uint32_t OpenContainer(const Bytes& file, uint32_t& frames) {
    if (IsDds(file)) {
        Dds d;
        const uint32_t hr = ParseDds(file, d);
        frames = d.mips * d.slices;
        return hr;
    }
    Cf<CFDataRef> data(CFDataCreate(nullptr, file.data(), static_cast<CFIndex>(file.size())));
    Cf<CGImageSourceRef> src(data.ref ? CGImageSourceCreateWithData(data.ref, nullptr) : nullptr);
    if (!src.ref || !IsWicContainer(CGImageSourceGetType(src.ref))) return kErrComponentNotFound;
    frames = static_cast<uint32_t>(CGImageSourceGetCount(src.ref));
    return frames ? kSOk : kErrBadImage;
}

uint32_t DecodeFrame(const Bytes& file, uint32_t index, BitmapRef& out) {
    if (IsDds(file)) return DecodeDds(file, index, out);
    Cf<CFDataRef> data(CFDataCreate(nullptr, file.data(), static_cast<CFIndex>(file.size())));
    Cf<CGImageSourceRef> src(data.ref ? CGImageSourceCreateWithData(data.ref, nullptr) : nullptr);
    if (!src.ref) return kErrBadImage;
    if (index >= CGImageSourceGetCount(src.ref)) return kErrFrameMissing;
    if (CGImageSourceGetStatusAtIndex(src.ref, index) != kCGImageStatusComplete) return kErrBadImage;
    Cf<CGImageRef> img(CGImageSourceCreateImageAtIndex(src.ref, index, nullptr));
    if (!img.ref) return kErrBadImage;
    // The provider's bytes are the codec's output: no drawing, so no premultiplication and no colour matching.
    Cf<CFDataRef> raw(CGDataProviderCopyData(CGImageGetDataProvider(img.ref)));
    if (!raw.ref) return kErrBadImage;
    const size_t w = CGImageGetWidth(img.ref), h = CGImageGetHeight(img.ref), stride = CGImageGetBytesPerRow(img.ref);
    const size_t bpc = CGImageGetBitsPerComponent(img.ref), bpp = CGImageGetBitsPerPixel(img.ref);
    const CGBitmapInfo info = CGImageGetBitmapInfo(img.ref);
    const CGImageAlphaInfo alpha = CGImageGetAlphaInfo(img.ref);
    const uint32_t order = info & kCGBitmapByteOrderMask;
    CGColorSpaceRef cs = CGImageGetColorSpace(img.ref);
    const CGColorSpaceModel model = cs ? CGColorSpaceGetModel(cs) : kCGColorSpaceModelUnknown;
    if (!w || !h || w > kMaxSide || h > kMaxSide || stride < w * bpp / 8 ||
        static_cast<size_t>(CFDataGetLength(raw.ref)) < stride * (h - 1) + w * bpp / 8)
        return kErrBadImage;
    auto b = std::make_shared<Bitmap>();
    b->w = static_cast<uint32_t>(w);
    b->h = static_cast<uint32_t>(h);
    int src_of[4] = {0, 0, 0, 0}; // source byte of each output byte
    const bool big = order == kCGBitmapByteOrderDefault || order == kCGBitmapByteOrder32Big;
    const bool plain = !(info & kCGBitmapFloatComponents) && bpc == 8;
    auto layout = [&](const Guid& f, std::initializer_list<int> from) {
        b->format = f;
        b->bytes = static_cast<uint32_t>(from.size());
        std::copy(from.begin(), from.end(), src_of);
    };
    if (plain && model == kCGColorSpaceModelMonochrome && bpp == 8 && alpha == kCGImageAlphaNone) layout(k8bppGray, {0});
    else if (plain && model == kCGColorSpaceModelMonochrome && bpp == 16 && alpha == kCGImageAlphaLast && big) layout(k32bppBGRA, {0, 0, 0, 1});
    else if (plain && model == kCGColorSpaceModelIndexed && bpp == 8) {
        layout(k8bppIndexed, {0});
        b->palette.resize(CGColorSpaceGetColorTableCount(cs) * 3);
        CGColorSpaceRef base = CGColorSpaceGetBaseColorSpace(cs);
        if (!base || CGColorSpaceGetModel(base) != kCGColorSpaceModelRGB) return kErrUnsupportedPixelFormat;
        CGColorSpaceGetColorTable(cs, b->palette.data());
    } else if (plain && model == kCGColorSpaceModelRGB && bpp == 24 && alpha == kCGImageAlphaNone) layout(k24bppBGR, {2, 1, 0});
    else if (plain && model == kCGColorSpaceModelRGB && bpp == 32 && big && alpha == kCGImageAlphaLast) layout(k32bppBGRA, {2, 1, 0, 3});
    else if (plain && model == kCGColorSpaceModelRGB && bpp == 32 && big && alpha == kCGImageAlphaNoneSkipLast) layout(k24bppBGR, {2, 1, 0});
    else if (plain && model == kCGColorSpaceModelRGB && bpp == 32 && order == kCGBitmapByteOrder32Little && alpha == kCGImageAlphaFirst)
        layout(k32bppBGRA, {0, 1, 2, 3});
    else if (plain && model == kCGColorSpaceModelRGB && bpp == 32 && order == kCGBitmapByteOrder32Little && alpha == kCGImageAlphaNoneSkipFirst)
        layout(k24bppBGR, {0, 1, 2});
    else {
        std::fprintf(stderr, "[wic] pending: image layout %zu bpc %zu bpp alpha %u info %#x model %d\n", bpc, bpp,
                     static_cast<unsigned>(alpha), static_cast<unsigned>(info), static_cast<int>(model));
        return kErrUnsupportedPixelFormat;
    }
    b->px.resize(w * h * b->bytes);
    const uint8_t* s = CFDataGetBytePtr(raw.ref);
    uint8_t* d = b->px.data();
    const size_t step = bpp / 8;
    for (size_t y = 0; y < h; ++y)
        for (size_t x = 0; x < w; ++x)
            for (uint32_t c = 0; c < b->bytes; ++c) *d++ = s[y * stride + x * step + static_cast<size_t>(src_of[c])];
    out = std::move(b);
    return kSOk;
}

// Between the 8-bit-per-channel layouts; empty when the pair is not modelled.
BitmapRef Convert(const BitmapRef& in, const Guid& to) {
    if (in->format == to) return in;
    const bool dst_bgr = to == k32bppBGRA || to == k24bppBGR, dst_alpha = to == k32bppBGRA || to == k32bppRGBA;
    if (!dst_bgr && !dst_alpha && to != k24bppRGB) return nullptr;
    const bool gray = in->format == k8bppGray, indexed = in->format == k8bppIndexed;
    const bool premultiplied = in->format == k32bppPBGRA;
    const bool src_bgr = in->format == k32bppBGRA || in->format == k24bppBGR || premultiplied;
    if (!gray && !indexed && !src_bgr && in->format != k32bppRGBA && in->format != k24bppRGB) return nullptr;
    auto b = std::make_shared<Bitmap>();
    b->w = in->w;
    b->h = in->h;
    b->format = to;
    b->bytes = dst_alpha ? 4 : 3;
    const size_t n = size_t{in->w} * in->h;
    b->px.resize(n * b->bytes);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* s = in->px.data() + i * in->bytes;
        uint8_t r, g, bl, a = 255;
        if (gray) r = g = bl = s[0];
        else if (indexed) {
            const size_t p = size_t{s[0]} * 3;
            const bool ok = p + 3 <= in->palette.size();
            r = ok ? in->palette[p] : 0; g = ok ? in->palette[p + 1] : 0; bl = ok ? in->palette[p + 2] : 0;
        } else {
            r = s[src_bgr ? 2 : 0]; g = s[1]; bl = s[src_bgr ? 0 : 2];
            if (in->bytes == 4) a = s[3];
            if (premultiplied) {
                auto straight = [a](uint8_t v) { return static_cast<uint8_t>(a ? std::min(255, (v * 255 + a / 2) / a) : 0); };
                r = straight(r); g = straight(g); bl = straight(bl);
            }
        }
        uint8_t* d = b->px.data() + i * b->bytes;
        d[0] = dst_bgr ? bl : r; d[1] = g; d[2] = dst_bgr ? r : bl;
        if (dst_alpha) d[3] = a;
    }
    return b;
}

// Nearest neighbour, or Fant: the average of the source pixels a destination pixel covers, weighted by coverage.
BitmapRef Scale(const Bitmap& in, uint32_t w, uint32_t h, bool fant) {
    auto b = std::make_shared<Bitmap>();
    b->w = w;
    b->h = h;
    b->format = in.format;
    b->bytes = in.bytes;
    b->palette = in.palette;
    b->px.resize(size_t{w} * h * in.bytes);
    struct Span { uint32_t first; std::vector<double> weight; };
    auto spans = [](uint32_t from, uint32_t to) {
        std::vector<Span> v(to);
        const double k = static_cast<double>(from) / to;
        for (uint32_t i = 0; i < to; ++i) {
            const double lo = i * k, hi = std::min<double>(from, (i + 1) * k);
            v[i].first = std::min(from - 1, static_cast<uint32_t>(lo));
            for (uint32_t s = v[i].first; s < from && s < hi; ++s) v[i].weight.push_back((std::min<double>(s + 1, hi) - std::max<double>(s, lo)) / k);
        }
        return v;
    };
    const auto sx = spans(in.w, w), sy = spans(in.h, h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t* d = b->px.data() + (size_t{y} * w + x) * in.bytes;
            if (!fant) {
                const size_t px = size_t{x} * in.w / w, py = size_t{y} * in.h / h;
                std::memcpy(d, in.px.data() + (py * in.w + px) * in.bytes, in.bytes);
                continue;
            }
            for (uint32_t c = 0; c < in.bytes; ++c) {
                double sum = 0;
                for (size_t j = 0; j < sy[y].weight.size(); ++j)
                    for (size_t i = 0; i < sx[x].weight.size(); ++i)
                        sum += sy[y].weight[j] * sx[x].weight[i] * in.px[((sy[y].first + j) * in.w + sx[x].first + i) * in.bytes + c];
                d[c] = static_cast<uint8_t>(std::clamp(std::lround(sum), 0l, 255l));
            }
        }
    return b;
}

enum Kind { kFactory, kStream, kDecoder, kFrame, kConverter, kScaler, kFormatInfo, kKinds };

struct Object {
    Kind kind;
    uint32_t refs = 1;
    // stream
    bool ready = false;
    uint64_t mem = 0;
    uint32_t size = 0;
    // decoder
    std::shared_ptr<const Bytes> file;
    uint32_t frames = 0;
    // frame, converter, scaler
    BitmapRef bitmap;
    Guid format{}; // pixel format info
};

struct State {
    std::mutex mu;
    uint64_t vt[kKinds] = {};
    std::map<uint64_t, Object> objects;
    std::set<std::string> told;

    Object* Find(uint64_t va, Kind k) {
        auto it = objects.find(va);
        return it != objects.end() && it->second.kind == k ? &it->second : nullptr;
    }
    BitmapRef Source(uint64_t va, bool& known) { // an IWICBitmapSource of ours
        auto it = objects.find(va);
        known = it != objects.end() && (it->second.kind == kFrame || it->second.kind == kConverter || it->second.kind == kScaler);
        return known ? it->second.bitmap : nullptr;
    }
    uint64_t New(X64HybridExecutor& e, Object o) {
        const uint64_t va = e.HeapAlloc(16, true);
        if (va) {
            e.WriteU64(va, vt[o.kind]);
            objects[va] = std::move(o);
        }
        return va;
    }
    void Pending(const std::string& what) {
        if (told.insert(what).second) std::fprintf(stderr, "[wic] pending: %s\n", what.c_str());
    }
};
using St = std::shared_ptr<State>;
using Method = std::function<uint32_t(X64HybridExecutor&)>; // called with State::mu held
using Methods = std::vector<std::pair<const char*, Method>>;

bool ReadGuid(X64HybridExecutor& e, uint64_t va, Guid& g) { return va && e.ReadMem(va, g.data(), g.size()); }

bool Answers(Kind k, const Guid& iid) {
    if (iid == kIidUnknown) return true;
    switch (k) {
        case kFactory: return iid == kIidFactory;
        case kStream: return iid == kIidStream || iid == kIidIStream || iid == kIidSequentialStream;
        case kDecoder: return iid == kIidDecoder;
        case kFrame: return iid == kIidFrame || iid == kIidSource;
        case kConverter: return iid == kIidConverter || iid == kIidSource;
        case kScaler: return iid == kIidScaler || iid == kIidSource;
        case kFormatInfo: return iid == kIidPixelFormatInfo || iid == kIidComponentInfo;
        default: return false;
    }
}

uint64_t Build(X64HybridExecutor& e, const St& st, Kind kind, const char* iface, Methods own) {
    Methods all = {
        {"QueryInterface", [st, kind, iface](X64HybridExecutor& x) -> uint32_t {
            const uint64_t ppv = x.Arg(2);
            Guid iid{};
            if (!ppv || !x.WriteU64(ppv, 0)) return kEPointer;
            if (!ReadGuid(x, x.Arg(1), iid)) return kEInvalidArg;
            Object* o = st->Find(x.Arg(0), kind);
            if (!o) return kEPointer;
            if (!Answers(kind, iid)) { st->Pending(std::string(iface) + "::QueryInterface " + Name(iid)); return kENoInterface; }
            ++o->refs;
            x.WriteU64(ppv, x.Arg(0));
            return kSOk;
        }},
        {"AddRef", [st, kind](X64HybridExecutor& x) -> uint32_t {
            Object* o = st->Find(x.Arg(0), kind);
            return o ? ++o->refs : 0;
        }},
        {"Release", [st, kind](X64HybridExecutor& x) -> uint32_t {
            Object* o = st->Find(x.Arg(0), kind);
            if (!o) return 0;
            if (--o->refs) return o->refs;
            st->objects.erase(x.Arg(0));
            x.HeapFree(x.Arg(0));
            return 0;
        }},
    };
    all.insert(all.end(), own.begin(), own.end());
    const uint64_t table = e.HeapAlloc(8 * all.size(), true);
    if (!table) return 0;
    for (size_t k = 0; k < all.size(); ++k) {
        const std::string full = std::string(iface) + "::" + all[k].first;
        const Method m = all[k].second;
        const uint64_t tramp = e.AddImportTrampoline(kDll, full);
        e.RegisterImport(std::string(kDll) + "!" + full, [st, m, full](X64CpuState& cpu, X64HybridExecutor& x) {
            std::lock_guard<std::mutex> lk(st->mu);
            if (!m) st->Pending(full);
            cpu.gpr[0] = m ? m(x) : kENotImpl; // RAX
            return true;
        });
        e.WriteU64(table + 8 * k, tramp);
    }
    return table;
}

// IWICBitmapSource, slots 3..7
Methods SourceMethods(const St& st) {
    auto self = [st](X64HybridExecutor& x, BitmapRef& b) -> uint32_t {
        bool known = false;
        b = st->Source(x.Arg(0), known);
        return !known ? kEPointer : b ? kSOk : kErrNotInitialized;
    };
    return {
        {"GetSize", [self](X64HybridExecutor& x) -> uint32_t {
            BitmapRef b;
            if (!x.Arg(1) || !x.Arg(2)) return kEInvalidArg;
            if (const uint32_t hr = self(x, b)) return hr;
            return x.WriteU32(x.Arg(1), b->w) && x.WriteU32(x.Arg(2), b->h) ? kSOk : kEPointer;
        }},
        {"GetPixelFormat", [self](X64HybridExecutor& x) -> uint32_t {
            BitmapRef b;
            if (!x.Arg(1)) return kEInvalidArg;
            if (const uint32_t hr = self(x, b)) return hr;
            return x.WriteMem(x.Arg(1), b->format.data(), 16) ? kSOk : kEPointer;
        }},
        {"GetResolution", nullptr},
        {"CopyPalette", nullptr},
        // (const WICRect* prc, UINT cbStride, UINT cbBufferSize, BYTE* pbBuffer)
        {"CopyPixels", [self](X64HybridExecutor& x) -> uint32_t {
            BitmapRef b;
            const uint64_t stride = static_cast<uint32_t>(x.Arg(2)), size = static_cast<uint32_t>(x.Arg(3)), dst = x.Arg(4);
            if (!dst) return kEInvalidArg;
            if (const uint32_t hr = self(x, b)) return hr;
            int32_t r[4] = {0, 0, static_cast<int32_t>(b->w), static_cast<int32_t>(b->h)};
            if (x.Arg(1) && !x.ReadMem(x.Arg(1), r, sizeof r)) return kEPointer;
            if (r[0] < 0 || r[1] < 0 || r[2] <= 0 || r[3] <= 0 || int64_t{r[0]} + r[2] > b->w || int64_t{r[1]} + r[3] > b->h) return kEInvalidArg;
            const uint64_t row = uint64_t(r[2]) * b->bytes;
            if (stride < row) return kEInvalidArg;
            if (size < stride * (uint64_t(r[3]) - 1) + row) return kErrInsufficientBuffer;
            for (int32_t y = 0; y < r[3]; ++y)
                if (!x.WriteMem(dst + stride * uint64_t(y), b->px.data() + (size_t(r[1] + y) * b->w + size_t(r[0])) * b->bytes, row)) return kEPointer;
            return kSOk;
        }},
    };
}

Methods Join(Methods a, Methods b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

bool BuildAll(X64HybridExecutor& e, const St& st) {
    if (st->vt[kFactory]) return true;
    auto create = [st](Kind k) -> Method {
        return [st, k](X64HybridExecutor& x) -> uint32_t {
            if (!x.Arg(1)) return kEInvalidArg;
            Object o{};
            o.kind = k;
            o.refs = 1;
            const uint64_t va = st->New(x, std::move(o));
            x.WriteU64(x.Arg(1), va);
            return va ? kSOk : kEOutOfMemory;
        };
    };

    st->vt[kStream] = Build(e, st, kStream, "IWICStream", {
        {"Read", nullptr}, {"Write", nullptr}, {"Seek", nullptr}, {"SetSize", nullptr}, {"CopyTo", nullptr}, {"Commit", nullptr},
        {"Revert", nullptr}, {"LockRegion", nullptr}, {"UnlockRegion", nullptr}, {"Stat", nullptr}, {"Clone", nullptr},
        {"InitializeFromIStream", nullptr}, {"InitializeFromFilename", nullptr},
        {"InitializeFromMemory", [st](X64HybridExecutor& x) -> uint32_t { // (BYTE* buffer, DWORD size): the buffer is not copied
            Object* o = st->Find(x.Arg(0), kStream);
            if (!o || !x.Arg(1)) return kEInvalidArg;
            if (o->ready) return kErrWrongState;
            o->mem = x.Arg(1);
            o->size = static_cast<uint32_t>(x.Arg(2));
            o->ready = true;
            return kSOk;
        }},
        {"InitializeFromIStreamRegion", nullptr},
    });

    st->vt[kDecoder] = Build(e, st, kDecoder, "IWICBitmapDecoder", {
        {"QueryCapability", nullptr}, {"Initialize", nullptr}, {"GetContainerFormat", nullptr}, {"GetDecoderInfo", nullptr},
        {"CopyPalette", nullptr}, {"GetMetadataQueryReader", nullptr}, {"GetPreview", nullptr}, {"GetColorContexts", nullptr},
        {"GetThumbnail", nullptr},
        {"GetFrameCount", [st](X64HybridExecutor& x) -> uint32_t {
            Object* o = st->Find(x.Arg(0), kDecoder);
            if (!o || !x.Arg(1)) return kEInvalidArg;
            return x.WriteU32(x.Arg(1), o->frames) ? kSOk : kEPointer;
        }},
        {"GetFrame", [st](X64HybridExecutor& x) -> uint32_t { // (UINT index, IWICBitmapFrameDecode**)
            Object* o = st->Find(x.Arg(0), kDecoder);
            if (!o || !x.Arg(2)) return kEInvalidArg;
            x.WriteU64(x.Arg(2), 0);
            Object f{};
            f.kind = kFrame;
            f.refs = 1;
            if (const uint32_t hr = DecodeFrame(*o->file, static_cast<uint32_t>(x.Arg(1)), f.bitmap)) return hr;
            const uint64_t va = st->New(x, std::move(f));
            x.WriteU64(x.Arg(2), va);
            return va ? kSOk : kEOutOfMemory;
        }},
    });

    st->vt[kFrame] = Build(e, st, kFrame, "IWICBitmapFrameDecode", Join(SourceMethods(st), {
        {"GetMetadataQueryReader", nullptr}, {"GetColorContexts", nullptr}, {"GetThumbnail", nullptr}}));

    // A source argument that is not one of our objects would have to be called back through its own vtable: not modelled.
    auto source_arg = [st](X64HybridExecutor& x, const char* who, BitmapRef& b) -> uint32_t {
        if (!x.Arg(1)) return kEInvalidArg;
        bool known = false;
        b = st->Source(x.Arg(1), known);
        if (!known) { st->Pending(std::string(who) + " with a guest-implemented source"); return kENotImpl; }
        return b ? kSOk : kErrNotInitialized;
    };

    st->vt[kConverter] = Build(e, st, kConverter, "IWICFormatConverter", Join(SourceMethods(st), {
        // (IWICBitmapSource*, REFWICPixelFormatGUID, dither, IWICPalette*, double alphaThreshold, paletteTranslate)
        {"Initialize", [st, source_arg](X64HybridExecutor& x) -> uint32_t {
            Object* o = st->Find(x.Arg(0), kConverter);
            Guid to{};
            if (!o || !ReadGuid(x, x.Arg(2), to)) return kEInvalidArg;
            if (o->bitmap) return kErrWrongState;
            BitmapRef src;
            if (const uint32_t hr = source_arg(x, "IWICFormatConverter::Initialize", src)) return hr;
            BitmapRef out = Convert(src, to);
            if (!out) { st->Pending("conversion " + Name(src->format) + " -> " + Name(to)); return kErrUnsupportedPixelFormat; }
            o->bitmap = std::move(out);
            return kSOk;
        }},
        {"CanConvert", nullptr}}));

    st->vt[kScaler] = Build(e, st, kScaler, "IWICBitmapScaler", Join(SourceMethods(st), {
        {"Initialize", [st, source_arg](X64HybridExecutor& x) -> uint32_t { // (IWICBitmapSource*, UINT w, UINT h, mode)
            Object* o = st->Find(x.Arg(0), kScaler);
            const uint32_t w = static_cast<uint32_t>(x.Arg(2)), h = static_cast<uint32_t>(x.Arg(3)), mode = static_cast<uint32_t>(x.Arg(4));
            if (!o || !w || !h || w > kMaxSide || h > kMaxSide) return kEInvalidArg;
            if (o->bitmap) return kErrWrongState;
            BitmapRef src;
            if (const uint32_t hr = source_arg(x, "IWICBitmapScaler::Initialize", src)) return hr;
            if ((mode != kInterpolationNearest && mode != kInterpolationFant) || (mode == kInterpolationFant && src->format == k8bppIndexed)) {
                st->Pending("IWICBitmapScaler interpolation mode " + std::to_string(mode) + " on " + Name(src->format));
                return kENotImpl;
            }
            o->bitmap = Scale(*src, w, h, mode == kInterpolationFant);
            return kSOk;
        }}}));

    st->vt[kFormatInfo] = Build(e, st, kFormatInfo, "IWICPixelFormatInfo", {
        {"GetComponentType", [st](X64HybridExecutor& x) -> uint32_t {
            if (!x.Arg(1)) return kEInvalidArg;
            return x.WriteU32(x.Arg(1), kComponentPixelFormat) ? kSOk : kEPointer;
        }},
        {"GetCLSID", nullptr}, {"GetSigningStatus", nullptr}, {"GetAuthor", nullptr}, {"GetVendorGUID", nullptr}, {"GetVersion", nullptr},
        {"GetSpecVersion", nullptr}, {"GetFriendlyName", nullptr},
        {"GetFormatGUID", [st](X64HybridExecutor& x) -> uint32_t {
            Object* o = st->Find(x.Arg(0), kFormatInfo);
            if (!o || !x.Arg(1)) return kEInvalidArg;
            return x.WriteMem(x.Arg(1), o->format.data(), 16) ? kSOk : kEPointer;
        }},
        {"GetColorContext", nullptr},
        {"GetBitsPerPixel", [st](X64HybridExecutor& x) -> uint32_t {
            Object* o = st->Find(x.Arg(0), kFormatInfo);
            if (!o || !x.Arg(1)) return kEInvalidArg;
            return x.WriteU32(x.Arg(1), BitsPerPixel(o->format)) ? kSOk : kEPointer;
        }},
        {"GetChannelCount", nullptr}, {"GetChannelMask", nullptr},
    });

    const uint64_t factory = Build(e, st, kFactory, "IWICImagingFactory", {
        {"CreateDecoderFromFilename", nullptr},
        {"CreateDecoderFromStream", [st](X64HybridExecutor& x) -> uint32_t { // (IStream*, const GUID* vendor, options, IWICBitmapDecoder**)
            if (!x.Arg(1) || !x.Arg(4)) return kEInvalidArg;
            x.WriteU64(x.Arg(4), 0);
            Object* s = st->Find(x.Arg(1), kStream);
            if (!s) { st->Pending("CreateDecoderFromStream with a guest-implemented IStream"); return kENotImpl; }
            if (!s->ready) return kErrNotInitialized;
            auto file = std::make_shared<Bytes>(s->size);
            if (s->size && !x.ReadMem(s->mem, file->data(), file->size())) return kEPointer;
            Object d{};
            d.kind = kDecoder;
            d.refs = 1;
            if (const uint32_t hr = OpenContainer(*file, d.frames)) return hr;
            d.file = std::move(file);
            const uint64_t va = st->New(x, std::move(d));
            x.WriteU64(x.Arg(4), va);
            return va ? kSOk : kEOutOfMemory;
        }},
        {"CreateDecoderFromFileHandle", nullptr},
        {"CreateComponentInfo", [st](X64HybridExecutor& x) -> uint32_t { // (REFCLSID, IWICComponentInfo**): pixel formats only
            Guid g{};
            if (!x.Arg(2) || !ReadGuid(x, x.Arg(1), g)) return kEInvalidArg;
            x.WriteU64(x.Arg(2), 0);
            if (!BitsPerPixel(g)) { st->Pending("CreateComponentInfo " + Name(g)); return kErrComponentNotFound; }
            Object i{};
            i.kind = kFormatInfo;
            i.refs = 1;
            i.format = g;
            const uint64_t va = st->New(x, std::move(i));
            x.WriteU64(x.Arg(2), va);
            return va ? kSOk : kEOutOfMemory;
        }},
        {"CreateDecoder", nullptr}, {"CreateEncoder", nullptr}, {"CreatePalette", nullptr},
        {"CreateFormatConverter", create(kConverter)}, {"CreateBitmapScaler", create(kScaler)},
        {"CreateBitmapClipper", nullptr}, {"CreateBitmapFlipRotator", nullptr},
        {"CreateStream", create(kStream)},
        {"CreateColorContext", nullptr}, {"CreateColorTransformer", nullptr}, {"CreateBitmap", nullptr}, {"CreateBitmapFromSource", nullptr},
        {"CreateBitmapFromSourceRect", nullptr}, {"CreateBitmapFromMemory", nullptr}, {"CreateBitmapFromHBITMAP", nullptr},
        {"CreateBitmapFromHICON", nullptr}, {"CreateComponentEnumerator", nullptr}, {"CreateFastMetadataEncoderFromDecoder", nullptr},
        {"CreateFastMetadataEncoderFromFrameDecode", nullptr}, {"CreateQueryWriter", nullptr}, {"CreateQueryWriterFromReader", nullptr},
    });
    for (int k = kStream; k < kKinds; ++k) if (!st->vt[k]) return false;
    st->vt[kFactory] = factory; // last: it marks the set as complete
    return factory != 0;
}

} // namespace

void RegisterX64WicShims(com::Registry& reg) {
    auto st = std::make_shared<State>();
    auto make = [st](X64HybridExecutor& e, uint64_t outer, const Guid& iid, uint64_t* obj) -> uint32_t {
        if (outer) return kClassENoAggregation;
        std::lock_guard<std::mutex> lk(st->mu);
        if (!Answers(kFactory, iid)) { st->Pending("factory interface " + Name(iid)); return kENoInterface; }
        if (!BuildAll(e, st)) return kEOutOfMemory;
        Object o{};
        o.kind = kFactory;
        o.refs = 1;
        *obj = st->New(e, std::move(o));
        return *obj ? kSOk : kEOutOfMemory;
    };
    reg.RegisterFactory(G(u"{CACAF262-9370-4615-A13B-9F5539DA4C0A}"), make); // CLSID_WICImagingFactory1
    reg.RegisterFactory(G(u"{317D06E8-5F24-433D-BDF7-79CE68D8ABC2}"), make); // CLSID_WICImagingFactory2
}

} // namespace macky
