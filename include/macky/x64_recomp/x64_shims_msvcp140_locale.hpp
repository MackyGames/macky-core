#pragma once

#include <cstdint>

namespace macky {

class X64HybridExecutor;

/**
 * msvcp140.dll locale runtime for PE32+ guests (x64_shims_msvcp140_locale.cpp). No msvcp140.dll ships with the games, so
 * the imports of the std::locale family resolve to these shims. Objects live in GUEST memory with the MSVC x64 layout, so
 * the game's own inlined code (use_facet, locale::_Getfacet, ctype<char>::is, ...) reads them directly:
 *
 *   facet (0x10)         vptr, u32 _Myrefs (+8). vtable: [0] vector-deleting dtor, [1] _Incref, [2] _Decref.
 *   _Locimp (0x38)       facet, facet** _Facetvec (+0x10), size_t _Facetcount (+0x18), int _Catmask (+0x20),
 *                        bool _Xparent (+0x24), _Yarn<char> _Name (+0x28: char* ptr, char nul).
 *   locale (16)          +0x00 empty-base pad (8), +0x08 _Locimp* _Ptr (MSVC x64 multiple empty bases without empty_bases).
 *   locale::id (8):      size_t, 0 until first used, then ++_Id_cnt.
 *   _Lockit (4)          int _Locktype; kinds 0..3 are recursive process-wide locks (a contended one blocks the guest thread).
 *   ctype<char> (0x30)   facet, _Ctypevec {u32 page, const short* table (+0x18), int delfl, wchar_t* name}.
 *   ctype<wchar_t> (0x5C), codecvt<wchar_t> (0x3C) and time_get<char> (0x50) carry a _Cvtvec {u32 page, u32 mbcurmax,
 *                        int isclocale, u8 isleadbyte[32]} (44 bytes); codecvt<char> is a bare facet; collate: facet + _Collvec.
 *   Virtual slots (as MSVC orders overloads): ctype<char> 3..10 = tolower(range, ch), toupper(range, ch), widen(range, ch),
 *   narrow(range, ch); ctype<wchar_t> 3..14 = is(range, ch), scan_is, scan_not, tolower(r, c), toupper(r, c), widen(r, c),
 *   narrow(r, c); codecvt 3..9 = always_noconv, max_length, encoding, in, out, unshift, length; collate 3..5 = compare,
 *   transform, hash. The imported non-virtual wrappers (ctype::tolower, codecvt::in, ...) call the vtable slot, so a facet
 *   the game derives (e.g. a codecvt_utf8) is honoured.
 *
 * The classic ("C") locale is built by the first std::locale::_Init: ctype<char>, ctype<wchar_t>, codecvt<char>,
 * codecvt<wchar_t>, collate<char>, collate<wchar_t> and time_get<char> facets, _Name "C", _Catmask 0x3F, and it is also the
 * global locale (_Getgloballocale) until _Setgloballocale. time_get<char, istreambuf_iterator<char>> (std::get_time) is a
 * port of MSVC STL xloctime: the imported get(first, last, ios, state, tm, fmt, fmtend) and the virtuals 3..9
 * (do_date_order, do_get_time, do_get_date, do_get_weekday, do_get_monthname, do_get_year, do_get), "C" day/month names,
 * date order mdy; the iterators read the guest streambuf like the inline sgetc/sbumpc. Not covered here (UnsupportedImport
 * stops the run): the iostream classes, the numeric/money/messages facets (the iostream classes:
 * x64_shims_msvcp140_iostream.cpp). Facet ids not exported by the game's imports are not created.
 *
 * Data imports (locale::id objects, _Id_cnt) are real guest cells: the IAT slots of the image are patched to point at them.
 */
namespace msvcp140_locale {

inline constexpr uint64_t kDataBase = 0x00007FFC'00000000ull; // fixed region (kDataSize bytes) holding the static cells
inline constexpr uint64_t kDataSize = 0x4000;
// Offsets inside the region.
inline constexpr uint64_t kIdCtypeChar = 0x00, kIdCtypeWchar = 0x08, kIdCodecvtChar = 0x10, kIdCodecvtWchar = 0x18,
                          kIdCollateChar = 0x20, kIdCollateWchar = 0x28, kIdTimeGetChar = 0x30; // locale::id cells (u64)
inline constexpr uint64_t kIdCnt = 0x100;        // int locale::id::_Id_cnt
inline constexpr uint64_t kLocalePtrOff = 8, kLocaleSize = 16; // std::locale._Ptr offset and sizeof(std::locale)
inline constexpr uint64_t kClassicLocale = 0x108; // 16-byte locale object (0x108..0x117) returned by locale::classic()
inline constexpr uint64_t kGlobalLocimp = 0x120;  // _Locimp::_Global
inline constexpr uint64_t kClocptr = 0x128;       // _Locimp::_Clocptr
// _Locimp field offsets (see above).
inline constexpr uint64_t kFacetRefs = 8, kLocimpFacetvec = 0x10, kLocimpFacetcount = 0x18, kLocimpCatmask = 0x20,
                          kLocimpXparent = 0x24, kLocimpName = 0x28, kLocimpSize = 0x38;

} // namespace msvcp140_locale

// Registers every msvcp140 locale import by bare name and binds the data imports of the loaded image. Call after the image is
// loaded (RegisterX64CrtAndKernelBaseShims does). Maps kDataBase when it is not mapped yet; harmless if already mapped.
void RegisterX64Msvcp140LocaleShims(X64HybridExecutor& ex);

} // namespace macky
