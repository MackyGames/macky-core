// UCRT api-ms-win-crt-filesystem-l1-1-0 for PE32+ guests (see the header).
//
// Names are resolved with GuestPathMap against the guest's current directory; the mutating calls (_mkdir, _rmdir, _unlink,
// remove, rename) go through x64_files.hpp, so the host is only ever written inside the writable prefixes. The CRT fd table
// does not exist in these shims (no _open / fopen), so _fstat64 only knows stdin / stdout / stderr.

#include "macky/x64_recomp/x64_shims_crt_fs.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <memory>
#include <type_traits>
#include <cstdio>
#include <cstring>
#include <utility>

namespace macky {

namespace crt_fs {

int ErrnoForWin32(uint32_t e) {
    switch (e) {
        case 0: return 0;
        case 1: case 87: return kEInval;
        case 2: case 3: case 15: case 18: case 123: case 206: return kENoEnt;
        case 4: return 24;   // EMFILE
        case 5: case 16: case 32: case 33: case 82: return kEAcces;
        case 6: return kEBadF;
        case 8: return 12;   // ENOMEM
        case 17: return kEXDev;
        case 80: case 183: return kEExist;
        case 145: return kENotEmpty;
        case 267: return kENotDir;
        default:
            if (e >= 19 && e <= 36) return kEAcces;
            if (e >= 188 && e <= 202) return 8; // ENOEXEC
            return kEInval;
    }
}

std::string FullPath(const std::string& cwd, const std::string& path) {
    std::string p = path;
    for (char& c : p) if (c == '/') c = '\\';
    if (p.rfind("\\\\", 0) == 0) return p; // UNC / device namespace: verbatim
    std::string abs = AbsoluteDosPath(cwd, p);
    if (!p.empty() && p.back() == '\\' && abs.size() > 3 && abs.back() != '\\') abs += '\\'; // GetFullPathName keeps it
    return abs;
}

namespace {
void Put(std::vector<uint8_t>& v, size_t off, uint64_t value, size_t n) {
    for (size_t i = 0; i < n; ++i) v[off + i] = static_cast<uint8_t>(value >> (8 * i));
}
bool HasExecExtension(const std::string& dos) {
    const size_t dot = dos.find_last_of('.');
    if (dot == std::string::npos || dos.find_first_of('\\', dot) != std::string::npos) return false;
    std::string ext = dos.substr(dot);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".exe" || ext == ".com" || ext == ".bat" || ext == ".cmd";
}
// UCRT replicates the owner permission bits into group and other.
uint16_t Perms(bool write, bool exec) {
    const uint16_t u = static_cast<uint16_t>(0x100 | (write ? 0x80 : 0) | (exec ? 0x40 : 0));
    return static_cast<uint16_t>(u | (u >> 3) | (u >> 6));
}
int64_t UnixSeconds(uint64_t filetime) {
    const int64_t s = static_cast<int64_t>(filetime / 10000000ull) - 11644473600ll;
    return s < 0 ? 0 : s;
}
void Layout(std::vector<uint8_t>& out, bool size32, uint32_t dev, uint16_t mode, uint64_t size, int64_t at, int64_t mt, int64_t ct) {
    out.assign(size32 ? 48 : 56, 0);
    Put(out, 0, dev, 4);   // st_dev
    Put(out, 6, mode, 2);  // st_mode (st_ino at 4 stays 0)
    Put(out, 8, 1, 2);     // st_nlink
    Put(out, 16, dev, 4);  // st_rdev
    if (size32) {
        Put(out, 20, size, 4);
        Put(out, 24, static_cast<uint64_t>(at), 8);
        Put(out, 32, static_cast<uint64_t>(mt), 8);
        Put(out, 40, static_cast<uint64_t>(ct), 8);
    } else {
        Put(out, 24, size, 8);
        Put(out, 32, static_cast<uint64_t>(at), 8);
        Put(out, 40, static_cast<uint64_t>(mt), 8);
        Put(out, 48, static_cast<uint64_t>(ct), 8);
    }
}
} // namespace

bool FillStat(const GuestFileLookup& f, bool size32, std::vector<uint8_t>& out) {
    const bool dir = f.IsDirectory();
    const uint64_t size = dir ? 0 : static_cast<uint64_t>(f.st.st_size);
    if (size32 && size > 0x7FFFFFFFull) return false;
    const bool ro = (f.Attributes() & 0x1) != 0;
    const uint16_t mode = static_cast<uint16_t>((dir ? 0x4000 : 0x8000) | Perms(!ro, dir || HasExecExtension(f.dos)));
    uint64_t t[4];
    f.FileTimes(t);
    const uint32_t dev = f.dos.empty() ? 2u : static_cast<uint32_t>(std::toupper(static_cast<unsigned char>(f.dos[0])) - 'A');
    Layout(out, size32, dev, mode, size, UnixSeconds(t[1]), UnixSeconds(t[2]), UnixSeconds(t[0]));
    return true;
}

void FillCharDeviceStat(bool size32, std::vector<uint8_t>& out) {
    Layout(out, size32, 0, static_cast<uint16_t>(0x2000 | Perms(true, false)), 0, 0, 0, 0);
}

} // namespace crt_fs

namespace {

using R = X64CpuState;

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }
constexpr uint64_t kMinus1 = ~0ull;

// Raw string (no path semantics) at a guest address: bytes for the A variants, UTF-16 units for the W ones.
template <class S>
S ReadRaw(const X64HybridExecutor& e, uint64_t va) {
    using C = typename S::value_type;
    S s;
    for (size_t i = 0; i < 0x8000; ++i) {
        C c = 0;
        if (!e.ReadMem(va + i * sizeof(C), &c, sizeof(C)) || c == 0) break;
        s.push_back(c);
    }
    return s;
}
template <class S>
void WriteRaw(X64HybridExecutor& e, uint64_t va, const S& s) {
    using C = typename S::value_type;
    e.WriteMem(va, s.c_str(), (s.size() + 1) * sizeof(C));
}
template <class C>
void ClearBuf(X64HybridExecutor& e, uint64_t va) {
    if (va) { const C z = 0; e.WriteMem(va, &z, sizeof(C)); }
}

std::string ReadPath(const X64HybridExecutor& e, uint64_t va, bool wide) {
    return wide ? Utf16ToUtf8(ReadRaw<std::u16string>(e, va)) : ReadRaw<std::string>(e, va);
}

bool HasWildcard(const std::string& s) { return s.find_first_of("*?") != std::string::npos; }

struct Fs {
    X64CrtFsEnv env;

    // errno + invalid-parameter handler (the UCRT calls it for every failed parameter validation).
    uint64_t Invalid(X64HybridExecutor& e, int err, uint64_t ret) {
        env.set_errno(e, err);
        if (env.invalid_parameter) env.invalid_parameter(e);
        return ret;
    }
    uint64_t Fail(X64HybridExecutor& e, int err, uint64_t ret = kMinus1) {
        env.set_errno(e, err);
        return ret;
    }
    void Trace(const char* api, const std::string& what, const char* result) const {
        if (env.trace_files) std::fprintf(stderr, "[x64 files] %s \"%s\" -> %s\n", api, what.c_str(), result);
    }

    // Result of a x64_files operation: 0 / -1 with errno. false = name not modelled (the run stops).
    bool Done(X64CpuState& cpu, X64HybridExecutor& e, const char* api, const std::string& what, uint32_t err) {
        if (err == kFileOpNotModelled) {
            std::fprintf(stderr, "[x64 files] %s \"%s\": name not modelled\n", api, what.c_str());
            return false;
        }
        Trace(api, what, err == 0 ? "ok" : ("error " + std::to_string(err)).c_str());
        Ret(cpu, err == 0 ? 0 : Fail(e, crt_fs::ErrnoForWin32(err)));
        return true;
    }

    // Resolves a name for a query. nullopt = name not modelled (stop). Otherwise the lookup, with Found / not.
    bool Lookup(X64HybridExecutor& e, const char* api, const std::string& name, GuestFileLookup& f) {
        f = env.paths().FromWin32(env.cwd(), name);
        if (f.status == GuestFileLookup::NotModelled) {
            std::fprintf(stderr, "[x64 files] %s \"%s\": %s not modelled\n", api, name.c_str(), f.why.c_str());
            return false;
        }
        Trace(api, name, f.status == GuestFileLookup::Found ? "found" : "missing");
        (void)e;
        return true;
    }

    // ---- stat family ----
    bool Stat(X64CpuState& cpu, X64HybridExecutor& e, bool wide, bool size32) {
        const uint64_t name_va = e.Arg(0), buf_va = e.Arg(1);
        if (!name_va || !buf_va) { Ret(cpu, Invalid(e, crt_fs::kEInval, kMinus1)); return true; }
        const std::string name = ReadPath(e, name_va, wide);
        if (name.empty() || HasWildcard(name)) { Ret(cpu, Fail(e, crt_fs::kENoEnt)); return true; }
        GuestFileLookup f;
        if (!Lookup(e, "stat", name, f)) return false;
        if (f.status != GuestFileLookup::Found || f.ads || (f.trailing_separator && !f.IsDirectory())) {
            Ret(cpu, Fail(e, crt_fs::kENoEnt));
            return true;
        }
        std::vector<uint8_t> out;
        if (!crt_fs::FillStat(f, size32, out)) { Ret(cpu, Fail(e, crt_fs::kEOverflow)); return true; }
        e.WriteMem(buf_va, out.data(), out.size());
        Ret(cpu, 0);
        return true;
    }

    bool Fstat(X64CpuState& cpu, X64HybridExecutor& e, bool size32) {
        const int fd = static_cast<int>(e.Arg(0));
        const uint64_t buf_va = e.Arg(1);
        if (!buf_va) { Ret(cpu, Invalid(e, crt_fs::kEInval, kMinus1)); return true; }
        if (fd < 0 || fd > 2) { Ret(cpu, Invalid(e, crt_fs::kEBadF, kMinus1)); return true; }
        std::vector<uint8_t> out;
        crt_fs::FillCharDeviceStat(size32, out);
        e.WriteMem(buf_va, out.data(), out.size());
        Ret(cpu, 0);
        return true;
    }

    // ---- _access / _waccess / _waccess_s: mode 0 existence, 2 write, 4 read, 6 both ----
    bool Access(X64CpuState& cpu, X64HybridExecutor& e, bool wide, bool secure) {
        const uint64_t name_va = e.Arg(0);
        const uint32_t mode = static_cast<uint32_t>(e.Arg(1));
        const uint64_t bad = secure ? static_cast<uint64_t>(crt_fs::kEInval) : kMinus1;
        if (!name_va || (mode & ~6u) != 0) { Ret(cpu, Invalid(e, crt_fs::kEInval, bad)); return true; }
        const std::string name = ReadPath(e, name_va, wide);
        auto fail = [&](int err) { Fail(e, err); Ret(cpu, secure ? static_cast<uint64_t>(err) : kMinus1); return true; };
        if (name.empty() || HasWildcard(name)) return fail(crt_fs::kENoEnt);
        GuestFileLookup f;
        if (!Lookup(e, "access", name, f)) return false;
        if (f.status != GuestFileLookup::Found || f.ads || (f.trailing_separator && !f.IsDirectory())) return fail(crt_fs::kENoEnt);
        // Write access: a read-only file, or anything the host view would refuse to change (outside the writable prefixes).
        if ((mode & 2) && ((!f.IsDirectory() && (f.Attributes() & 0x1)) || !IsGuestWritable(env.paths(), env.writable(), f)))
            return fail(crt_fs::kEAcces);
        Ret(cpu, 0);
        return true;
    }

    // ---- _chdir / _wchdir ----
    bool Chdir(X64CpuState& cpu, X64HybridExecutor& e, bool wide) {
        const uint64_t name_va = e.Arg(0);
        if (!name_va) { Ret(cpu, Invalid(e, crt_fs::kEInval, kMinus1)); return true; }
        const std::string name = ReadPath(e, name_va, wide);
        if (name.empty()) { Ret(cpu, Fail(e, crt_fs::kENoEnt)); return true; }
        GuestFileLookup f;
        if (!Lookup(e, "chdir", name, f)) return false;
        if (f.status == GuestFileLookup::Found && !f.ads && f.IsDirectory()) {
            env.set_cwd(f.dos);
            Ret(cpu, 0);
        } else if (f.status == GuestFileLookup::Found) {
            Ret(cpu, Fail(e, crt_fs::kENotDir));
        } else {
            Ret(cpu, Fail(e, crt_fs::kENoEnt));
        }
        return true;
    }

    // Copies `s` into the caller's buffer (units of the A / W variant) or into a fresh malloc block when buf is NULL.
    // Returns the buffer address, 0 with errno on failure. `min_alloc` is the smallest block malloc'ed for a NULL buffer.
    template <class S>
    uint64_t Deliver(X64HybridExecutor& e, uint64_t buf, uint64_t max_len, const S& s, uint64_t min_alloc) {
        using C = typename S::value_type;
        const uint64_t need = s.size() + 1;
        if (buf == 0) {
            const uint64_t block = e.HeapAlloc(std::max<uint64_t>(need, min_alloc) * sizeof(C), false);
            if (!block) return Fail(e, 12, 0); // ENOMEM
            WriteRaw(e, block, s);
            return block;
        }
        if (max_len == 0) return Invalid(e, crt_fs::kEInval, 0);
        if (need > max_len) return Fail(e, crt_fs::kERange, 0);
        WriteRaw(e, buf, s);
        return buf;
    }

    template <class S>
    S Out(const std::string& utf8) const {
        if constexpr (std::is_same_v<S, std::u16string>) return Utf8ToUtf16(utf8);
        else return utf8;
    }

    // char* _getcwd(char* buf, int maxlen) / wchar_t* _wgetcwd(wchar_t*, int)
    template <class S>
    uint64_t Getcwd(X64HybridExecutor& e, uint64_t buf, int64_t max_len) {
        const S cwd = Out<S>(env.cwd());
        if (max_len < 0) return Invalid(e, crt_fs::kEInval, 0);
        // A NULL buffer is allocated with the length it needs when maxlen is smaller (or 0).
        return Deliver(e, buf, static_cast<uint64_t>(max_len), cwd, buf ? 0 : static_cast<uint64_t>(max_len));
    }

    // char* _fullpath(char* abs, const char* rel, size_t max) and the wide one.
    template <class S>
    uint64_t Fullpath(X64HybridExecutor& e) {
        const uint64_t abs_va = e.Arg(0), rel_va = e.Arg(1), max_len = e.Arg(2);
        if (!rel_va) return Getcwd<S>(e, abs_va, static_cast<int64_t>(max_len));
        const std::string rel = ReadPath(e, rel_va, std::is_same_v<S, std::u16string>);
        if (rel.empty()) return Getcwd<S>(e, abs_va, static_cast<int64_t>(max_len));
        const S full = Out<S>(crt_fs::FullPath(env.cwd(), rel));
        Trace("fullpath", rel, "ok");
        return Deliver(e, abs_va, max_len, full, crt_fs::kMaxPath);
    }

    // errno_t _splitpath_s(path, drive, driveSize, dir, dirSize, fname, fnameSize, ext, extSize) and the legacy _splitpath.
    template <class S>
    uint64_t Splitpath(X64HybridExecutor& e, bool secure) {
        using C = typename S::value_type;
        const uint64_t path_va = e.Arg(0);
        uint64_t out[4], size[4];
        for (int i = 0; i < 4; ++i) {
            out[i] = e.Arg(secure ? 1 + 2 * i : 1 + i);
            size[i] = secure ? e.Arg(2 + 2 * i) : 0;
        }
        const uint64_t bad = secure ? static_cast<uint64_t>(crt_fs::kEInval) : 0;
        if (!path_va) return Invalid(e, crt_fs::kEInval, bad);
        if (secure)
            for (int i = 0; i < 4; ++i)
                if ((out[i] != 0) != (size[i] != 0)) return Invalid(e, crt_fs::kEInval, bad);
        const auto sp = crt_fs::SplitPath(ReadRaw<S>(e, path_va));
        const S* part[4] = {&sp.drive, &sp.dir, &sp.fname, &sp.ext};
        const size_t limit[4] = {crt_fs::kMaxDrive, crt_fs::kMaxDir, crt_fs::kMaxFname, crt_fs::kMaxExt};
        if (secure) {
            for (int i = 0; i < 4; ++i) {
                if (out[i] && size[i] < part[i]->size() + 1) {
                    for (int j = 0; j < 4; ++j) ClearBuf<C>(e, out[j]);
                    return Fail(e, crt_fs::kERange, static_cast<uint64_t>(crt_fs::kERange));
                }
            }
        }
        for (int i = 0; i < 4; ++i) {
            if (!out[i]) continue;
            WriteRaw(e, out[i], secure ? *part[i] : part[i]->substr(0, limit[i] - 1));
        }
        return 0;
    }

    // errno_t _makepath_s(buf, size, drive, dir, fname, ext) and the legacy _makepath (unbounded).
    template <class S>
    uint64_t Makepath(X64HybridExecutor& e, bool secure) {
        using C = typename S::value_type;
        const uint64_t buf = e.Arg(0);
        const int base = secure ? 2 : 1;
        const uint64_t size = secure ? e.Arg(1) : ~0ull;
        const uint64_t bad = secure ? static_cast<uint64_t>(crt_fs::kEInval) : 0;
        if (!buf || (secure && size == 0)) return Invalid(e, crt_fs::kEInval, bad);
        auto part = [&](int i) { const uint64_t va = e.Arg(base + i); return va ? ReadRaw<S>(e, va) : S(); };
        const S path = crt_fs::MakePath(part(0), part(1), part(2), part(3));
        if (secure && path.size() + 1 > size) {
            ClearBuf<C>(e, buf);
            return Fail(e, crt_fs::kERange, static_cast<uint64_t>(crt_fs::kERange));
        }
        WriteRaw(e, buf, path);
        return 0;
    }
};

} // namespace

void RegisterX64CrtFsShims(X64HybridExecutor& ex, X64CrtFsEnv env) {
    using H = X64HybridExecutor::ImportHandler;
    auto fs = std::make_shared<Fs>();
    fs->env = std::move(env);
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    auto reg_wa = [&](const char* narrow, const char* wide, std::function<bool(X64CpuState&, X64HybridExecutor&, bool)> fn) {
        reg(narrow, [fs, fn](X64CpuState& cpu, X64HybridExecutor& e) { return fn(cpu, e, false); });
        reg(wide, [fs, fn](X64CpuState& cpu, X64HybridExecutor& e) { return fn(cpu, e, true); });
    };

    // ---- path manipulation ----
    reg("_wsplitpath", [fs](X64CpuState& cpu, X64HybridExecutor& e) { fs->Splitpath<std::u16string>(e, false); (void)cpu; return true; });
    reg("_splitpath", [fs](X64CpuState& cpu, X64HybridExecutor& e) { fs->Splitpath<std::string>(e, false); (void)cpu; return true; });
    reg("_wsplitpath_s", [fs](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fs->Splitpath<std::u16string>(e, true)); return true; });
    reg("_splitpath_s", [fs](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fs->Splitpath<std::string>(e, true)); return true; });
    reg("_wmakepath", [fs](X64CpuState& cpu, X64HybridExecutor& e) { fs->Makepath<std::u16string>(e, false); (void)cpu; return true; });
    reg("_makepath", [fs](X64CpuState& cpu, X64HybridExecutor& e) { fs->Makepath<std::string>(e, false); (void)cpu; return true; });
    reg("_wmakepath_s", [fs](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fs->Makepath<std::u16string>(e, true)); return true; });
    reg("_makepath_s", [fs](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fs->Makepath<std::string>(e, true)); return true; });
    reg("_wfullpath", [fs](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fs->Fullpath<std::u16string>(e)); return true; });
    reg("_fullpath", [fs](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fs->Fullpath<std::string>(e)); return true; });

    // ---- stat ----
    reg("_stat64", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Stat(cpu, e, false, false); });
    reg("_wstat64", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Stat(cpu, e, true, false); });
    reg("_stat64i32", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Stat(cpu, e, false, true); });
    reg("_wstat64i32", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Stat(cpu, e, true, true); });
    reg("_fstat64", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Fstat(cpu, e, false); });
    reg("_fstat64i32", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Fstat(cpu, e, true); });

    // ---- access ----
    reg("_access", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Access(cpu, e, false, false); });
    reg("_waccess", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Access(cpu, e, true, false); });
    reg("_access_s", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Access(cpu, e, false, true); });
    reg("_waccess_s", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Access(cpu, e, true, true); });

    // ---- create / delete / move (x64_files.hpp: read-only outside the writable prefixes) ----
    using NameOp = uint32_t (*)(const GuestPathMap&, const std::vector<std::string>&, const std::string&, const std::string&);
    auto name_op = [&](const char* narrow, const char* wide, const char* api, NameOp op) {
        reg_wa(narrow, wide, [fs, api, op](X64CpuState& cpu, X64HybridExecutor& e, bool w) {
            const uint64_t va = e.Arg(0);
            if (!va) { Ret(cpu, fs->Invalid(e, crt_fs::kEInval, kMinus1)); return true; }
            const std::string name = ReadPath(e, va, w);
            const uint32_t err = name.empty() ? 3u : op(fs->env.paths(), fs->env.writable(), fs->env.cwd(), name);
            return fs->Done(cpu, e, api, name, err);
        });
    };
    name_op("_mkdir", "_wmkdir", "mkdir", GuestCreateDirectory);
    name_op("_rmdir", "_wrmdir", "rmdir", GuestRemoveDirectory);
    name_op("_unlink", "_wunlink", "unlink", GuestDeleteFile);
    name_op("remove", "_wremove", "remove", GuestDeleteFile);
    reg_wa("rename", "_wrename", [fs](X64CpuState& cpu, X64HybridExecutor& e, bool w) {
        const uint64_t from_va = e.Arg(0), to_va = e.Arg(1);
        if (!from_va || !to_va) { Ret(cpu, fs->Invalid(e, crt_fs::kEInval, kMinus1)); return true; }
        const std::string from = ReadPath(e, from_va, w), to = ReadPath(e, to_va, w);
        const uint32_t err = (from.empty() || to.empty()) ? 3u : GuestMoveFile(fs->env.paths(), fs->env.writable(), fs->env.cwd(), from, to, true, 0);
        return fs->Done(cpu, e, "rename", from + "\" -> \"" + to, err);
    });

    // ---- current directory / drive ----
    reg("_chdir", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Chdir(cpu, e, false); });
    reg("_wchdir", [fs](X64CpuState& cpu, X64HybridExecutor& e) { return fs->Chdir(cpu, e, true); });
    reg("_getcwd", [fs](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fs->Getcwd<std::string>(e, e.Arg(0), static_cast<int32_t>(e.Arg(1)))); return true; });
    reg("_wgetcwd", [fs](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fs->Getcwd<std::u16string>(e, e.Arg(0), static_cast<int32_t>(e.Arg(1)))); return true; });
    reg("_getdrive", [fs](X64CpuState& cpu, X64HybridExecutor&) {
        const std::string cwd = fs->env.cwd();
        Ret(cpu, cwd.empty() ? 3 : static_cast<uint64_t>(std::toupper(static_cast<unsigned char>(cwd[0])) - 'A' + 1));
        return true;
    });
    // int _chdrive(int drive): 1 = A:. Only C: exists, which is where the current directory already is.
    reg("_chdrive", [fs](X64CpuState& cpu, X64HybridExecutor& e) {
        const int drive = static_cast<int>(e.Arg(0));
        if (drive < 1 || drive > 26) { Ret(cpu, fs->Invalid(e, crt_fs::kEAcces, kMinus1)); return true; }
        Ret(cpu, drive == 3 ? 0 : fs->Fail(e, crt_fs::kEAcces));
        return true;
    });

    // ---- FILE* locks: guest threads run one at a time under the serial token, so there is nothing to wait for ----
    reg("_lock_file", [](X64CpuState&, X64HybridExecutor&) { return true; });
    reg("_unlock_file", [](X64CpuState&, X64HybridExecutor&) { return true; });
}

} // namespace macky
