// GDI text on CoreText (see the header for the GDI conventions it copies). Table offsets are the OpenType ones: head
// unitsPerEm 18, macStyle 44; hhea ascender 4, descender 6, lineGap 8, advanceWidthMax 10; post isFixedPitch 12; OS/2
// xAvgCharWidth 2, usWeightClass 4, panose 32, fsSelection 62, usFirstCharIndex 64, usLastCharIndex 66, usWinAscent 74,
// usWinDescent 76, ulCodePageRange1 78 (version >= 1), usDefaultChar 90, usBreakChar 92 (version >= 2); name: count 2,
// stringOffset 4, records of 12 bytes from 6 (platformID, encodingID, languageID, nameID, length, offset).

#include "macky/x64_recomp/x64_gdi_text.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace macky::gditext {

namespace {

uint16_t Be16(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
int16_t Be16s(const uint8_t* p) { return static_cast<int16_t>(Be16(p)); }
uint32_t Be32(const uint8_t* p) { return static_cast<uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

std::vector<uint8_t> Table(CTFontRef f, CTFontTableTag tag) {
    std::vector<uint8_t> out;
    if (CFDataRef d = CTFontCopyTable(f, tag, kCTFontTableOptionNoOptions)) {
        out.assign(CFDataGetBytePtr(d), CFDataGetBytePtr(d) + CFDataGetLength(d));
        CFRelease(d);
    }
    return out;
}

std::u16string Lower(std::u16string s) {
    for (char16_t& c : s) if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
    return s;
}

CFStringRef Cf(const std::u16string& s) {
    return CFStringCreateWithCharacters(nullptr, reinterpret_cast<const UniChar*>(s.data()), static_cast<CFIndex>(s.size()));
}
std::u16string FromCf(CFStringRef s) {
    std::u16string out;
    if (!s) return out;
    out.resize(static_cast<size_t>(CFStringGetLength(s)));
    CFStringGetCharacters(s, CFRangeMake(0, CFStringGetLength(s)), reinterpret_cast<UniChar*>(out.data()));
    return out;
}

// Round half up, as GDI's fixed-point scaling does.
int32_t Rnd(double v) { return static_cast<int32_t>(std::floor(v + 0.5)); }

} // namespace

// ---- faces ---------------------------------------------------------------------------------------------------------------

struct Face {
    CTFontDescriptorRef desc = nullptr;
    std::u16string family;                  // Windows English nameID 1 (else the first nameID 1, else CoreText's family)
    std::vector<std::u16string> names;      // lower-case nameID 1 and 4 in every language: what lfFaceName can match
    uint16_t weight = 400;
    bool italic = false, fixed = false, truetype = true, has_os2 = false;
    uint16_t upem = 2048, adv_max = 0, win_asc = 0, win_desc = 0, first_char = 0x20, last_char = 0xFFFC, default_char = 0,
             break_char = 0x20;
    int16_t hhea_asc = 0, hhea_desc = 0, hhea_gap = 0, avg_width = 0;
    uint8_t panose[10] = {};
    uint32_t cp_range1 = 1;
    ~Face() { if (desc) CFRelease(desc); }
};

namespace {

void ParseNames(const std::vector<uint8_t>& t, Face& f) {
    if (t.size() < 6) return;
    const uint16_t count = Be16(&t[2]), base = Be16(&t[4]);
    std::u16string win_en, any_family;
    for (uint16_t i = 0; i < count && 6 + 12u * (i + 1) <= t.size(); ++i) {
        const uint8_t* r = &t[6 + 12u * i];
        const uint16_t platform = Be16(r), lang = Be16(r + 4), id = Be16(r + 6), len = Be16(r + 8), off = Be16(r + 10);
        if ((id != 1 && id != 4) || static_cast<size_t>(base) + off + len > t.size()) continue;
        const uint8_t* s = &t[base + off];
        std::u16string v;
        if (platform == 0 || platform == 3) {
            for (uint16_t k = 0; k + 1 < len; k += 2) v.push_back(static_cast<char16_t>(Be16(s + k)));
        } else if (platform == 1) {
            for (uint16_t k = 0; k < len; ++k) v.push_back(static_cast<char16_t>(s[k])); // Mac Roman: ASCII part is enough
        } else {
            continue;
        }
        if (v.empty()) continue;
        f.names.push_back(Lower(v));
        if (id == 1) {
            if (platform == 3 && lang == 0x0409 && win_en.empty()) win_en = v;
            if (any_family.empty()) any_family = v;
        }
    }
    f.family = !win_en.empty() ? win_en : any_family;
}

std::shared_ptr<Face> MakeFace(CTFontDescriptorRef desc) {
    CTFontRef ct = CTFontCreateWithFontDescriptor(desc, 16.0, nullptr);
    if (!ct) return nullptr;
    auto f = std::make_shared<Face>();
    f->desc = static_cast<CTFontDescriptorRef>(CFRetain(desc));
    ParseNames(Table(ct, kCTFontTableName), *f);
    if (f->family.empty()) {
        if (CFStringRef fam = CTFontCopyFamilyName(ct)) { f->family = FromCf(fam); CFRelease(fam); }
        f->names.push_back(Lower(f->family));
    }
    const std::vector<uint8_t> head = Table(ct, kCTFontTableHead), hhea = Table(ct, kCTFontTableHhea),
                               os2 = Table(ct, kCTFontTableOS2), post = Table(ct, kCTFontTablePost);
    if (head.size() >= 46) {
        f->upem = Be16(&head[18]);
        f->italic = (Be16(&head[44]) & 2) != 0;
    }
    if (!f->upem) f->upem = static_cast<uint16_t>(CTFontGetUnitsPerEm(ct));
    if (hhea.size() >= 12) {
        f->hhea_asc = Be16s(&hhea[4]);
        f->hhea_desc = Be16s(&hhea[6]);
        f->hhea_gap = Be16s(&hhea[8]);
        f->adv_max = Be16(&hhea[10]);
    }
    if (post.size() >= 16) f->fixed = Be32(&post[12]) != 0;
    if (os2.size() >= 78) {
        f->has_os2 = true;
        const uint16_t version = Be16(&os2[0]);
        f->avg_width = Be16s(&os2[2]);
        f->weight = Be16(&os2[4]);
        std::memcpy(f->panose, &os2[32], 10);
        f->italic = (Be16(&os2[62]) & 1) != 0;
        f->first_char = Be16(&os2[64]);
        f->last_char = Be16(&os2[66]);
        f->win_asc = Be16(&os2[74]);
        f->win_desc = Be16(&os2[76]);
        if (version >= 1 && os2.size() >= 82) f->cp_range1 = Be32(&os2[78]);
        if (version >= 2 && os2.size() >= 94) {
            f->default_char = Be16(&os2[90]);
            f->break_char = Be16(&os2[92]);
        }
        if (f->panose[3] == 9) f->fixed = true; // PAN_PROP_MONOSPACED
    } else {
        f->win_asc = static_cast<uint16_t>(std::max<int>(0, f->hhea_asc));
        f->win_desc = static_cast<uint16_t>(std::max<int>(0, -f->hhea_desc));
        f->avg_width = static_cast<int16_t>(f->adv_max / 2);
    }
    if (!f->win_asc && !f->win_desc) {
        f->win_asc = static_cast<uint16_t>(std::lround(CTFontGetAscent(ct) * f->upem / 16.0));
        f->win_desc = static_cast<uint16_t>(std::lround(CTFontGetDescent(ct) * f->upem / 16.0));
    }
    // TrueType outlines ('glyf') vs PostScript ones ('CFF '): GDI sets TMPF_TRUETYPE only for the first.
    f->truetype = !Table(ct, 'glyf').empty() || Table(ct, 'CFF ').empty();
    CFRelease(ct);
    return f;
}

bool Matches(const Face& f, const std::u16string& lower_name) {
    return std::find(f.names.begin(), f.names.end(), lower_name) != f.names.end();
}

} // namespace

// ---- realized font -------------------------------------------------------------------------------------------------------

Font::~Font() {
    if (ct_) CFRelease(static_cast<CTFontRef>(ct_));
}

uint32_t Font::UnitsPerEm() const { return face_->upem; }

uint16_t Font::GlyphOf(uint32_t code) const {
    UniChar u[2];
    CGGlyph g[2] = {0, 0};
    CFIndex n = 1;
    if (code >= 0x10000 && code <= 0x10FFFF) {
        code -= 0x10000;
        u[0] = static_cast<UniChar>(0xD800 + (code >> 10));
        u[1] = static_cast<UniChar>(0xDC00 + (code & 0x3FF));
        n = 2;
    } else {
        u[0] = static_cast<UniChar>(code);
    }
    if (!CTFontGetGlyphsForCharacters(static_cast<CTFontRef>(ct_), u, g, n)) return 0;
    return g[0];
}

int32_t Font::Advance(uint16_t glyph) const {
    CGGlyph g = glyph;
    CGSize adv{};
    CTFontGetAdvancesForGlyphs(static_cast<CTFontRef>(ct_), kCTFontOrientationHorizontal, &g, &adv, 1);
    return Rnd(adv.width) + (sim_bold_ ? 1 : 0);
}

bool Font::Outline(uint16_t glyph, const Mat2& m, bool antialias, GlyphMetrics* gm, std::vector<uint8_t>* cov, int* w,
                   int* h) const {
    const CTFontRef ct = static_cast<CTFontRef>(ct_);
    CGGlyph g = glyph;
    CGSize adv{};
    CTFontGetAdvancesForGlyphs(ct, kCTFontOrientationHorizontal, &g, &adv, 1);
    const double advance = adv.width + (sim_bold_ ? 1.0 : 0.0);
    *gm = GlyphMetrics{};
    gm->cell_inc_x = static_cast<int16_t>(Rnd(m.m11 * advance));
    gm->cell_inc_y = static_cast<int16_t>(Rnd(m.m12 * advance));
    *w = *h = 0;
    cov->clear();
    // MAT2 maps (x, y) to (eM11 x + eM21 y, eM12 x + eM22 y): CGAffineTransform {a, b, c, d} = {eM11, eM12, eM21, eM22}.
    const CGAffineTransform t = CGAffineTransformMake(m.m11, m.m12, m.m21, m.m22, 0, 0);
    CGPathRef path = CTFontCreatePathForGlyph(ct, g, &t);
    const CGRect box = path ? CGPathGetPathBoundingBox(path) : CGRectNull;
    if (!path || CGRectIsNull(box) || CGRectIsEmpty(box)) {
        if (path) CGPathRelease(path);
        // Empty glyph (space): a 1 x 1 black box at the pen and no bitmap. Guess: origin (0, 0), as Wine reports it.
        gm->black_box_x = gm->black_box_y = 1;
        return true;
    }
    const int left = static_cast<int>(std::floor(box.origin.x)), bottom = static_cast<int>(std::floor(box.origin.y));
    int right = static_cast<int>(std::ceil(box.origin.x + box.size.width)), top = static_cast<int>(std::ceil(box.origin.y + box.size.height));
    if (right == left) ++right;
    if (top == bottom) ++top;
    if (sim_bold_) ++right;
    *w = right - left;
    *h = top - bottom;
    gm->black_box_x = static_cast<uint32_t>(*w);
    gm->black_box_y = static_cast<uint32_t>(*h);
    gm->origin_x = left;
    gm->origin_y = top;
    cov->assign(static_cast<size_t>(*w) * *h, 0);
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGContextRef ctx = CGBitmapContextCreate(cov->data(), static_cast<size_t>(*w), static_cast<size_t>(*h), 8,
                                             static_cast<size_t>(*w), gray, kCGImageAlphaNone);
    CGColorSpaceRelease(gray);
    if (!ctx) {
        CGPathRelease(path);
        return false;
    }
    CGContextSetShouldAntialias(ctx, antialias);
    CGContextSetAllowsAntialiasing(ctx, antialias);
    CGContextSetGrayFillColor(ctx, 1.0, 1.0);
    CGContextTranslateCTM(ctx, -left, -bottom);
    CGContextAddPath(ctx, path);
    CGContextFillPath(ctx); // non-zero winding, as TrueType scan conversion
    if (sim_bold_) {        // GDI's emboldening: the outline again one pixel to the right
        CGContextTranslateCTM(ctx, 1, 0);
        CGContextAddPath(ctx, path);
        CGContextFillPath(ctx);
    }
    CGContextRelease(ctx);
    CGPathRelease(path);
    return true; // CGBitmapContext rows are top-down in memory
}

GlyphMetrics Font::MetricsOf(uint16_t glyph) const {
    GlyphMetrics gm;
    std::vector<uint8_t> cov;
    int w = 0, h = 0;
    Outline(glyph, Mat2{}, true, &gm, &cov, &w, &h);
    return gm;
}

Coverage Font::Render(uint16_t glyph, bool antialias) const {
    Coverage c;
    Outline(glyph, Mat2{}, antialias, &c.gm, &c.px, &c.w, &c.h);
    return c;
}

uint32_t Font::GlyphOutline(uint16_t glyph, uint32_t format, const Mat2& m, GlyphMetrics* gm, uint8_t* buf, uint32_t cap) const {
    format &= ~(kGgoGlyphIndex | kGgoUnhinted);
    const bool gray = format == kGgoGray2 || format == kGgoGray4 || format == kGgoGray8;
    if (format != kGgoMetrics && format != kGgoBitmap && !gray) return kGdiError; // GGO_NATIVE / GGO_BEZIER: not here
    std::vector<uint8_t> cov;
    int w = 0, h = 0;
    if (!Outline(glyph, m, format != kGgoBitmap, gm, &cov, &w, &h)) return kGdiError;
    if (format == kGgoMetrics) return 1; // Wine's value; GDI documents only "not GDI_ERROR"
    const uint32_t pitch = format == kGgoBitmap ? static_cast<uint32_t>((w + 31) / 32 * 4) : static_cast<uint32_t>((w + 3) & ~3);
    const uint32_t size = pitch * static_cast<uint32_t>(h);
    if (!buf || !cap) return size;
    if (cap < size) return kGdiError;
    std::memset(buf, 0, size);
    const uint32_t levels = format == kGgoGray2 ? 4 : format == kGgoGray4 ? 16 : 64;
    for (int y = 0; y < h; ++y) {
        uint8_t* row = buf + static_cast<size_t>(y) * pitch;
        const uint8_t* src = &cov[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) {
            if (format == kGgoBitmap) {
                if (src[x] >= 128) row[x >> 3] |= static_cast<uint8_t>(0x80 >> (x & 7));
            } else {
                row[x] = static_cast<uint8_t>((src[x] * levels + 128) / 256);
            }
        }
    }
    return size;
}

// ---- serialization -------------------------------------------------------------------------------------------------------

LogFont LogFont::FromLogFontW(const uint8_t* p) {
    LogFont lf;
    std::memcpy(&lf.height, p, 4);
    std::memcpy(&lf.width, p + 4, 4);
    std::memcpy(&lf.escapement, p + 8, 4);
    std::memcpy(&lf.orientation, p + 12, 4);
    std::memcpy(&lf.weight, p + 16, 4);
    lf.italic = p[20];
    lf.underline = p[21];
    lf.strike_out = p[22];
    lf.charset = p[23];
    lf.out_precision = p[24];
    lf.clip_precision = p[25];
    lf.quality = p[26];
    lf.pitch_and_family = p[27];
    for (int i = 0; i < 32; ++i) {
        char16_t c = 0;
        std::memcpy(&c, p + 28 + 2 * i, 2);
        if (!c) break;
        lf.face.push_back(c);
    }
    return lf;
}

void TextMetrics::ToTextMetricW(uint8_t out[60]) const {
    std::memset(out, 0, 60);
    const int32_t l[11] = {height, ascent, descent, internal_leading, external_leading, ave_char_width, max_char_width,
                           weight, overhang, digitized_aspect_x, digitized_aspect_y};
    std::memcpy(out, l, 44);
    const uint16_t ch[4] = {first_char, last_char, default_char, break_char};
    std::memcpy(out + 44, ch, 8);
    out[52] = italic;
    out[53] = underlined;
    out[54] = struck_out;
    out[55] = pitch_and_family;
    out[56] = charset;
}

void TextMetrics::ToTextMetricA(uint8_t out[56]) const {
    std::memset(out, 0, 56);
    const int32_t l[11] = {height, ascent, descent, internal_leading, external_leading, ave_char_width, max_char_width,
                           weight, overhang, digitized_aspect_x, digitized_aspect_y};
    std::memcpy(out, l, 44);
    // Wine's TEXTMETRICW -> A: each character clamped to 255.
    out[44] = static_cast<uint8_t>(std::min<uint16_t>(first_char, 255));
    out[45] = static_cast<uint8_t>(std::min<uint16_t>(last_char, 255));
    out[46] = static_cast<uint8_t>(std::min<uint16_t>(default_char, 255));
    out[47] = static_cast<uint8_t>(std::min<uint16_t>(break_char, 255));
    out[48] = italic;
    out[49] = underlined;
    out[50] = struck_out;
    out[51] = pitch_and_family;
    out[52] = charset;
}

void GlyphMetrics::ToGlyphMetrics(uint8_t out[20]) const {
    std::memcpy(out, &black_box_x, 4);
    std::memcpy(out + 4, &black_box_y, 4);
    std::memcpy(out + 8, &origin_x, 4);
    std::memcpy(out + 12, &origin_y, 4);
    std::memcpy(out + 16, &cell_inc_x, 2);
    std::memcpy(out + 18, &cell_inc_y, 2);
}

Mat2 Mat2::FromFixed(const uint8_t p[16]) {
    auto fx = [p](int i) {
        uint16_t fract = 0;
        int16_t value = 0;
        std::memcpy(&fract, p + 4 * i, 2);
        std::memcpy(&value, p + 4 * i + 2, 2);
        return value + fract / 65536.0;
    };
    Mat2 m;
    m.m11 = fx(0);
    m.m12 = fx(1);
    m.m21 = fx(2);
    m.m22 = fx(3);
    return m;
}

std::string Utf8(const std::u16string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size()) c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) { out.push_back(static_cast<char>(0xC0 | c >> 6)); out.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
        else if (c < 0x10000) { out.push_back(static_cast<char>(0xE0 | c >> 12)); out.push_back(static_cast<char>(0x80 | (c >> 6 & 0x3F))); out.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
        else { out.push_back(static_cast<char>(0xF0 | c >> 18)); out.push_back(static_cast<char>(0x80 | (c >> 12 & 0x3F))); out.push_back(static_cast<char>(0x80 | (c >> 6 & 0x3F))); out.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
    }
    return out;
}

// ---- font table and mapper -----------------------------------------------------------------------------------------------

struct FontTable::Impl {
    std::mutex mu;
    struct MemSet {
        uint64_t handle;
        std::vector<std::shared_ptr<Face>> faces;
    };
    std::vector<MemSet> mem;
    std::map<std::u16string, std::vector<std::shared_ptr<Face>>> sys; // lower-case name -> installed faces (empty: none)
    std::map<std::string, std::shared_ptr<const Font>> realized;

    // Installed faces whose family (or full name) is `name`.
    const std::vector<std::shared_ptr<Face>>& System(const std::u16string& name) {
        const std::u16string key = Lower(name);
        if (const auto it = sys.find(key); it != sys.end()) return it->second;
        std::vector<std::shared_ptr<Face>> found;
        CFStringRef s = Cf(name);
        for (CFStringRef attr : {kCTFontFamilyNameAttribute, kCTFontDisplayNameAttribute}) {
            const void* k[1] = {attr};
            const void* v[1] = {s};
            CFDictionaryRef d = CFDictionaryCreate(nullptr, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CTFontDescriptorRef desc = CTFontDescriptorCreateWithAttributes(d);
            CFSetRef mand = CFSetCreate(nullptr, k, 1, &kCFTypeSetCallBacks);
            if (CFArrayRef arr = CTFontDescriptorCreateMatchingFontDescriptors(desc, mand)) {
                for (CFIndex i = 0; i < CFArrayGetCount(arr); ++i) {
                    auto f = MakeFace(static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(arr, i)));
                    if (f && Matches(*f, key)) found.push_back(f);
                }
                CFRelease(arr);
            }
            CFRelease(mand);
            CFRelease(desc);
            CFRelease(d);
            if (!found.empty()) break;
        }
        CFRelease(s);
        return sys[key] = std::move(found);
    }

    std::vector<std::shared_ptr<Face>> Candidates(const std::u16string& name) {
        std::vector<std::shared_ptr<Face>> out;
        if (name.empty()) return out;
        const std::u16string key = Lower(name);
        for (const MemSet& m : mem)
            for (const auto& f : m.faces)
                if (Matches(*f, key)) out.push_back(f);
        // Installed faces of the same family compete too (on Windows a private font does not hide the installed ones, so a
        // bold request picks an installed bold face over emboldening a private regular one); private faces win a tie.
        const auto& sys_faces = System(name);
        out.insert(out.end(), sys_faces.begin(), sys_faces.end());
        return out;
    }

    // GDI's mapper: the requested face (through the default FontSubstitutes of Windows), else a face for the pitch and family.
    std::vector<std::shared_ptr<Face>> Map(const LogFont& lf) {
        static const std::pair<const char16_t*, const char16_t*> kSubstitutes[] = {
            {u"ms shell dlg", u"Microsoft Sans Serif"}, {u"ms shell dlg 2", u"Tahoma"}};
        std::vector<std::shared_ptr<Face>> c = Candidates(lf.face);
        if (c.empty())
            for (const auto& [from, to] : kSubstitutes)
                if (Lower(lf.face) == from) c = Candidates(to);
        if (c.empty()) {
            // Guess (GDI's mapper also weighs charset and the FontSubstitutes registry): fixed pitch / FF_MODERN -> Courier
            // New, FF_ROMAN -> Times New Roman, anything else -> Arial; Helvetica if the Mac lacks those.
            const uint8_t family = lf.pitch_and_family & 0xF0, pitch = lf.pitch_and_family & 3;
            const char16_t* fallback = (pitch == 1 || family == 0x30) ? u"Courier New" : family == 0x10 ? u"Times New Roman" : u"Arial";
            c = Candidates(fallback);
            if (c.empty()) c = Candidates(u"Helvetica");
        }
        return c;
    }
};

FontTable::FontTable() : impl_(std::make_unique<Impl>()) {}
FontTable::~FontTable() = default;

uint32_t FontTable::AddMemory(uint64_t handle, const void* data, size_t size) {
    if (!data || !size) return 0;
    CFDataRef d = CFDataCreate(nullptr, static_cast<const UInt8*>(data), static_cast<CFIndex>(size));
    CFArrayRef arr = CTFontManagerCreateFontDescriptorsFromData(d);
    CFRelease(d);
    Impl::MemSet set{handle, {}};
    if (arr) {
        for (CFIndex i = 0; i < CFArrayGetCount(arr); ++i)
            if (auto f = MakeFace(static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(arr, i)))) set.faces.push_back(f);
        CFRelease(arr);
    }
    const uint32_t n = static_cast<uint32_t>(set.faces.size());
    if (!n) return 0;
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->mem.push_back(std::move(set));
    impl_->realized.clear();
    return n;
}

bool FontTable::RemoveMemory(uint64_t handle) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto it = std::find_if(impl_->mem.begin(), impl_->mem.end(), [handle](const Impl::MemSet& m) { return m.handle == handle; });
    if (it == impl_->mem.end()) return false;
    impl_->mem.erase(it);
    impl_->realized.clear();
    return true;
}

std::u16string FontTable::MappedFamily(const LogFont& lf) { return Realize(lf)->FaceName(); }

std::shared_ptr<const Font> FontTable::Realize(const LogFont& lf) {
    const int32_t ints[5] = {lf.height, lf.width, lf.escapement, lf.orientation, lf.weight};
    const uint8_t bytes[8] = {lf.italic, lf.underline, lf.strike_out, lf.charset, lf.out_precision, lf.clip_precision, lf.quality,
                              lf.pitch_and_family};
    std::string key(reinterpret_cast<const char*>(ints), sizeof(ints));
    key.append(reinterpret_cast<const char*>(bytes), sizeof(bytes));
    key.append(reinterpret_cast<const char*>(lf.face.data()), lf.face.size() * 2);
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (const auto it = impl_->realized.find(key); it != impl_->realized.end()) return it->second;

    const std::vector<std::shared_ptr<Face>> cands = impl_->Map(lf);
    const int want_weight = lf.weight > 0 ? lf.weight : 400;
    std::shared_ptr<const Face> face;
    int best = 1 << 30;
    for (const auto& f : cands) {
        const int score = (f->italic != (lf.italic != 0) ? 10000 : 0) + std::abs(static_cast<int>(f->weight) - want_weight);
        if (score < best) { best = score; face = f; }
    }
    std::shared_ptr<Font> font(new Font());
    if (!face) { // no font at all on this Mac: a CoreText system font keeps the caller alive
        CTFontRef sys = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 16.0, nullptr);
        CTFontDescriptorRef d = CTFontCopyFontDescriptor(sys);
        face = MakeFace(d);
        CFRelease(d);
        CFRelease(sys);
    }
    font->face_ = face;
    font->sim_bold_ = want_weight > 550 && face->weight <= 550;
    font->sim_italic_ = lf.italic && !face->italic;

    const int cell = face->win_asc + face->win_desc;
    int32_t ppem;
    if (lf.height < 0) ppem = -lf.height;
    else {
        const int32_t h = lf.height ? lf.height : 16;
        ppem = cell ? static_cast<int32_t>((static_cast<int64_t>(face->upem) * h + cell / 2) / cell) : h;
    }
    ppem = std::max(1, ppem);
    font->ppem_ = ppem;
    const double scale = static_cast<double>(ppem) / face->upem;

    CGAffineTransform t = CGAffineTransformIdentity;
    if (lf.width > 0 && face->avg_width > 0) t.a = lf.width / (face->avg_width * scale); // lfWidth scales the average width
    if (font->sim_italic_) t.c = 0.2125;
    font->ct_ = CTFontCreateWithFontDescriptor(face->desc, ppem, &t);

    TextMetrics& tm = font->tm_;
    tm.ascent = Rnd(face->win_asc * scale);
    tm.descent = Rnd(face->win_desc * scale);
    tm.height = tm.ascent + tm.descent;
    tm.internal_leading = tm.height - ppem;
    const int gap = face->hhea_gap - (cell - (face->hhea_asc - face->hhea_desc));
    tm.external_leading = std::max(0, Rnd(gap * scale));
    tm.ave_char_width = lf.width > 0 ? lf.width : Rnd(face->avg_width * scale);
    tm.max_char_width = Rnd(face->adv_max * scale * t.a);
    if (font->sim_bold_) { ++tm.ave_char_width; ++tm.max_char_width; }
    tm.weight = font->sim_bold_ ? 700 : face->weight;
    tm.first_char = face->first_char;
    tm.last_char = face->last_char;
    tm.default_char = face->default_char ? face->default_char : static_cast<uint16_t>(face->first_char ? face->first_char - 1 : 0);
    tm.break_char = face->break_char ? face->break_char : 0x20;
    tm.italic = (face->italic || font->sim_italic_) ? 1 : 0;
    tm.underlined = lf.underline ? 1 : 0;
    tm.struck_out = lf.strike_out ? 1 : 0;
    uint8_t family = 0; // FF_DONTCARE
    switch (face->panose[0]) {
        case 3: family = 0x40; break; // PAN_FAMILY_SCRIPT -> FF_SCRIPT
        case 4: family = 0x50; break; // PAN_FAMILY_DECORATIVE -> FF_DECORATIVE
        default:
            if (face->fixed) family = 0x30;                                     // FF_MODERN
            else if (face->panose[1] >= 11 && face->panose[1] <= 13) family = 0x20; // sans serif styles -> FF_SWISS
            else if (face->panose[1] >= 2) family = 0x10;                       // serif styles -> FF_ROMAN
            break;
    }
    tm.pitch_and_family = static_cast<uint8_t>(family | (face->fixed ? 0 : 1) | 2 | (face->truetype ? 4 : 0));
    const bool symbol = (face->cp_range1 & 0x80000000u) != 0;
    tm.charset = symbol ? 2 : (lf.charset == 1 || lf.charset == 0) ? 0 : lf.charset;
    font->face_name_ = face->family;

    impl_->realized[key] = font;
    return font;
}

} // namespace macky::gditext
