#pragma once

// UCRT api-ms-win-crt-stdio-l1-1-0 for PE32+ guests (x64_shims_crt_stdio.cpp): the FILE* family (fopen / _wfopen / _fsopen /
// freopen and their _s forms, fclose, fflush, fread, fwrite, fseek, ftell, fgetpos, fgets, fputs, fgetc, fputc, ungetc, the
// wide variants, setvbuf, feof / ferror / clearerr), the low-level descriptor layer (_open, _sopen_s, _read, _write, _close,
// _commit, _chsize_s, _setmode, _isatty, _fileno, _get_osfhandle, _open_osfhandle), tmpnam_s / _tempnam,
// __acrt_iob_func and the scanf engines (__stdio_common_vfscanf / vsscanf / vswscanf / vfwscanf). The vfprintf entry points
// are re-registered here so that a guest FILE* really receives the formatted text (x64_printf.cpp still answers for a
// stream this module does not know).
//
// Safety: every name goes through GuestPathMap::FromWin32 against the guest's current directory. A mode that can change a
// file ("w", "a", "r+", "w+", "a+", "x", or an _open with write access / _O_CREAT) is only honoured inside the writable
// prefixes (IsGuestWritable, the rule CreateFileW uses); anywhere else the call fails with EACCES (13) and the host disk is
// not touched. Each guest FILE* is a 64-byte block in the guest heap backed by a host FILE*; stdin / stdout / stderr are
// __acrt_iob_func(0 / 1 / 2) (stdout and stderr write to the host's stderr, stdin reads end-of-file at once).

#include "macky/x64_recomp/x64_files.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_paths.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky {

namespace crt_stdio {

// errno values of the UCRT used here (errno.h).
constexpr int kENoEnt = 2, kEBadF = 9, kENoMem = 12, kEAcces = 13, kEExist = 17, kEMFile = 24, kENoSpc = 28, kEInval = 22,
              kERange = 34, kEIlSeq = 42;

// _O_* flags of fcntl.h (the UCRT values).
constexpr int kOWrOnly = 0x1, kORdWr = 0x2, kOAppend = 0x8, kOCreat = 0x100, kOTrunc = 0x200, kOExcl = 0x400, kOText = 0x4000,
              kOBinary = 0x8000, kOWText = 0x10000, kOU16Text = 0x20000, kOU8Text = 0x40000;

enum class Enc { Ansi, Utf8, Utf16 };

// What a mode string or an _open flag set asks for.
struct OpenMode {
    bool read = false, write = false, append = false;
    bool create = false, trunc = false, excl = false;
    bool text = true;            // CRLF translation (the UCRT default, _fmode = 0)
    Enc enc = Enc::Ansi;         // ccs=UTF-8 / UTF-16LE / UNICODE (or _O_U8TEXT / _O_U16TEXT / _O_WTEXT)
    bool enc_explicit = false;
    bool Mutates() const { return write || create || trunc; }
};

// fopen mode: r | w | a, then any of + b t c n N S R T D x, spaces, and a final "ccs=UTF-8|UTF-16LE|UNICODE". The Windows-only
// suffixes carry no meaning on the host and are dropped. False for an invalid string (the UCRT answers EINVAL).
bool ParseFopenMode(const std::string& mode, OpenMode& out);
// _open / _sopen_s oflag. False for the invalid access combination.
bool ParseOflag(int oflag, OpenMode& out);
// The mode string fdopen needs on the host for the descriptor open() produced for `m`.
const char* HostFdopenMode(const OpenMode& m);

} // namespace crt_stdio

// What the shims need from the process: the path map, the writable prefixes, the current directory and errno.
struct X64CrtStdioEnv {
    std::function<const GuestPathMap&()> paths;
    std::function<const std::vector<std::string>&()> writable;
    std::function<std::string()> cwd;
    std::function<void(X64HybridExecutor&, int)> set_errno;     // errno of the calling thread
    std::function<void(X64HybridExecutor&)> invalid_parameter;  // _set_invalid_parameter_handler routine, when one is set
    // _open_osfhandle: a duplicate of the host descriptor behind a kernel32 file handle (-1 when it is not a file handle);
    // `writable` tells whether the handle was opened for writing. Empty = _open_osfhandle always fails with EBADF.
    std::function<int(uint64_t handle, bool& writable)> dup_handle_fd;
    bool trace_files = false;
};

void RegisterX64CrtStdioShims(X64HybridExecutor& ex, X64CrtStdioEnv env);

} // namespace macky
