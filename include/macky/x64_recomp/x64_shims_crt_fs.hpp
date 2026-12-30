#pragma once

// UCRT api-ms-win-crt-filesystem-l1-1-0 for PE32+ guests (x64_shims_crt_fs.cpp): path manipulation (_[w]splitpath[_s],
// _[w]makepath[_s], _[w]fullpath), stat / access / mkdir / rmdir / unlink / remove / rename / chdir / getcwd, _chdrive,
// _getdrive, _lock_file / _unlock_file and _fstat64[i32]. Every name goes through GuestPathMap and the mutating
// operations through x64_files.hpp, so the host view stays read-only outside the writable prefixes.

#include "macky/x64_recomp/x64_files.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_paths.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky {

namespace crt_fs {

// CRT limits (stdlib.h).
constexpr size_t kMaxPath = 260, kMaxDrive = 3, kMaxDir = 256, kMaxFname = 256, kMaxExt = 256;
// errno values of the UCRT (errno.h).
constexpr int kEPerm = 1, kENoEnt = 2, kEBadF = 9, kEAcces = 13, kEExist = 17, kEXDev = 18, kENotDir = 20, kEInval = 22,
              kERange = 34, kENotEmpty = 41, kEOverflow = 132;

// errno the UCRT picks for a Win32 error (its _dosmaperr table).
int ErrnoForWin32(uint32_t win32_error);

template <class S>
struct Split {
    S drive, dir, fname, ext;
};

// _splitpath rules: "X:" drive (only when the second character is ':'), the directory up to and including the last '\' or
// '/', the name up to the last '.' of what remains and the extension from that '.' (so ".cfg" is all extension).
template <class S>
Split<S> SplitPath(const S& p) {
    using C = typename S::value_type;
    Split<S> r;
    size_t i = 0;
    if (p.size() >= 2 && p[1] == static_cast<C>(':')) { r.drive = p.substr(0, 2); i = 2; }
    const size_t sep = p.find_last_of(S{static_cast<C>('\\'), static_cast<C>('/')});
    size_t name = i;
    if (sep != S::npos && sep >= i) { r.dir = p.substr(i, sep + 1 - i); name = sep + 1; }
    const size_t dot = p.find_last_of(static_cast<C>('.'));
    if (dot != S::npos && dot >= name) {
        r.fname = p.substr(name, dot - name);
        r.ext = p.substr(dot);
    } else {
        r.fname = p.substr(name);
    }
    return r;
}

// _makepath rules: first character of drive + ':', dir with a '\' appended when it does not end in a separator, name, and
// the extension with a '.' prepended when it has none.
template <class S>
S MakePath(const S& drive, const S& dir, const S& fname, const S& ext) {
    using C = typename S::value_type;
    S out;
    if (!drive.empty()) { out += drive[0]; out += static_cast<C>(':'); }
    if (!dir.empty()) {
        out += dir;
        if (dir.back() != static_cast<C>('\\') && dir.back() != static_cast<C>('/')) out += static_cast<C>('\\');
    }
    out += fname;
    if (!ext.empty()) {
        if (ext[0] != static_cast<C>('.')) out += static_cast<C>('.');
        out += ext;
    }
    return out;
}

// GetFullPathName of a drive path: resolved against cwd, "." / ".." collapsed, '/' accepted, a trailing '\' kept.
std::string FullPath(const std::string& cwd, const std::string& path);

// 64-bit `struct _stat64` (56 bytes) or `_stat64i32` (48 bytes) of a found host file. False when the size does not fit the
// 32-bit st_size (errno EOVERFLOW). `drive` is the 0-based drive letter index (C = 2).
bool FillStat(const GuestFileLookup& f, bool size32, std::vector<uint8_t>& out);
// The same for a character device (stdin / stdout / stderr of _fstat64).
void FillCharDeviceStat(bool size32, std::vector<uint8_t>& out);

} // namespace crt_fs

// What the shims need from the process: the path map, the writable prefixes, the current directory and errno.
struct X64CrtFsEnv {
    std::function<const GuestPathMap&()> paths;
    std::function<const std::vector<std::string>&()> writable;
    std::function<std::string()> cwd;
    std::function<void(const std::string& dos)> set_cwd;             // an existing directory, "C:\dir" or "C:\"
    std::function<void(X64HybridExecutor&, int)> set_errno;          // errno of the calling thread
    std::function<void(X64HybridExecutor&)> invalid_parameter;       // _set_invalid_parameter_handler routine, when one is set
    bool trace_files = false;
};

void RegisterX64CrtFsShims(X64HybridExecutor& ex, X64CrtFsEnv env);

} // namespace macky
