#pragma once

#include <cstdint>

namespace macky {

class X64HybridExecutor;

/**
 * msvcp140.dll iostream runtime for PE32+ guests (x64_shims_msvcp140_iostream.cpp): ios_base, basic_ios, basic_streambuf,
 * basic_istream, basic_ostream and basic_iostream for char and wchar_t, plus std::cout / cerr / clog / cin (and the w*
 * twins). Objects live in GUEST memory with the MSVC 2019/2022 x64 layouts, so the code the game inlines (width(), flags(),
 * rdstate(), setp()/setg() through the _IGfirst... pointers, a derived std::stringbuf) reads and writes them directly:
 *
 *   ios_base (0x48)        +0x00 vptr, +0x08 _Stdstr (size_t), +0x10 _Mystate, +0x14 _Except, +0x18 _Fmtfl, +0x20 _Prec,
 *                          +0x28 _Wide, +0x30 _Arr, +0x38 _Calls, +0x40 _Ploc (locale*; a locale is one _Locimp*).
 *   basic_ios (0x60)       ios_base + +0x48 _Mystrbuf, +0x50 _Tiestr, +0x58 _Fillch (char or wchar_t).
 *   basic_streambuf (0x68) +0x00 vptr, +0x08 _Gfirst, +0x10 _Pfirst, +0x18 _IGfirst, +0x20 _IPfirst, +0x28 _Gnext,
 *                          +0x30 _Pnext, +0x38 _IGnext, +0x40 _IPnext, +0x48 int _Gcount, +0x4C int _Pcount,
 *                          +0x50 int* _IGcount, +0x58 int* _IPcount, +0x60 _Plocale. (Checked against the guest's own
 *                          std::stringbuf in AoMRT_s.exe: its _Seekhigh sits at +0x68 and _Mystate at +0x70.)
 *                          *_IGcount / *_IPcount are the bytes left to read / room left to write.
 *   streambuf vtable       0 dtor, 1 _Lock, 2 _Unlock, 3 overflow, 4 pbackfail, 5 showmanyc, 6 underflow, 7 uflow, 8 xsgetn,
 *                          9 xsputn, 10 seekoff, 11 seekpos, 12 setbuf, 13 sync, 14 imbue. Every method that needs one of
 *                          these goes through the object's own vtable with CallGuest, because std::stringbuf and
 *                          std::filebuf are compiled into the game and override them.
 *   basic_ostream (0x68)   vbptr (+0) then the virtual basic_ios at +8. basic_istream (0x70): vbptr, _Chcount (+8), basic_ios
 *                          at +0x10. basic_iostream (0x78): istream part (+0, _Chcount +8), ostream vbptr (+0x10), basic_ios
 *                          at +0x18. A vbtable is {0, offset of the basic_ios from the vbptr}. The constructors take the
 *                          hidden "most derived" flag after the declared arguments (r9 / r8): non-zero builds the virtual base
 *                          and sets the vbptr, zero leaves both to the derived class (as the game's ostringstream does).
 *
 * The classic ("C") locale rules apply: widen/narrow are the identity on ASCII, numbers are formatted by the host with the
 * flags/width/precision/fill of the stream. Exceptions masks (ios_base::exceptions) are not supported: a state that hits an
 * armed mask stops the run instead of throwing. Not covered: wide istream, num_get/num_put as facets, ios_base callbacks
 * and iword/pword, std::ios_base::Init (the std streams are built at registration instead).
 *
 * The std stream objects are real guest cells in a fixed region; the IAT slots of the image that import cout / cerr / clog /
 * cin (and wcout...) are patched to point at them. cout and clog write to the host's stdout / stderr through a built-in
 * stdio streambuf, cerr to stderr (unitbuf, tied to cout), cin reads end of file.
 */
namespace msvcp140_iostream {

inline constexpr uint64_t kDataBase = 0x00007FFC'00004000ull; // fixed region holding vtables, vbtables and the std streams
inline constexpr uint64_t kDataSize = 0x4000;

// ios_base / basic_ios field offsets.
inline constexpr uint64_t kIosVptr = 0x00, kIosStdstr = 0x08, kIosState = 0x10, kIosExcept = 0x14, kIosFmtfl = 0x18,
                          kIosPrec = 0x20, kIosWide = 0x28, kIosArr = 0x30, kIosCalls = 0x38, kIosPloc = 0x40,
                          kIosStrbuf = 0x48, kIosTie = 0x50, kIosFill = 0x58, kIosSize = 0x60;
// basic_streambuf field offsets.
inline constexpr uint64_t kSbVptr = 0x00, kSbGfirst = 0x08, kSbPfirst = 0x10, kSbIGfirst = 0x18, kSbIPfirst = 0x20,
                          kSbGnext = 0x28, kSbPnext = 0x30, kSbIGnext = 0x38, kSbIPnext = 0x40, kSbGcount = 0x48,
                          kSbPcount = 0x4C, kSbIGcount = 0x50, kSbIPcount = 0x58, kSbPlocale = 0x60, kSbSize = 0x68;
// Layouts of the stream classes.
inline constexpr uint64_t kOstreamIosOff = 0x08, kIstreamIosOff = 0x10, kIstreamChcount = 0x08, kIostreamIosOff = 0x18,
                          kIostreamOstreamOff = 0x10;
// iostate / fmtflags / seekdir / openmode.
inline constexpr uint32_t kGoodbit = 0, kEofbit = 1, kFailbit = 2, kBadbit = 4, kStatmask = 0x17;
inline constexpr uint32_t kSkipws = 0x1, kUnitbuf = 0x2, kUppercase = 0x4, kShowbase = 0x8, kShowpoint = 0x10, kShowpos = 0x20,
                          kLeft = 0x40, kRight = 0x80, kInternal = 0x100, kDec = 0x200, kOct = 0x400, kHex = 0x800,
                          kScientific = 0x1000, kFixed = 0x2000, kBoolalpha = 0x4000;

// Static cells (offsets inside the region).
inline constexpr uint64_t kVbtOstream = 0x100, kVbtIstream = 0x108, kVbtIostreamIstream = 0x110, kVbtIostreamOstream = 0x118;
inline constexpr uint64_t kCout = 0x400, kCerr = 0x480, kClog = 0x500, kCin = 0x580, kWcout = 0x600, kWcerr = 0x680,
                          kWclog = 0x700, kWcin = 0x780;                  // the std stream objects
inline constexpr uint64_t kStdbufOut = 0x900, kStdbufErr = 0x980, kStdbufIn = 0xA00, kWStdbufOut = 0xA80,
                          kWStdbufErr = 0xB00, kWStdbufIn = 0xB80;        // their streambufs (kSbSize each)
inline constexpr uint64_t kVtArea = 0x1000;                               // vtables are bump-allocated from here

} // namespace msvcp140_iostream

// Registers every msvcp140 iostream import by bare name and binds the std stream data imports of the loaded image. Call after
// the image is loaded and after RegisterX64Msvcp140LocaleShims (RegisterX64CrtAndKernelBaseShims does). Maps kDataBase when it
// is not mapped yet; harmless if already mapped.
void RegisterX64Msvcp140IostreamShims(X64HybridExecutor& ex);

} // namespace macky
