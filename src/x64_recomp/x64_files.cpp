#include "macky/x64_recomp/x64_files.hpp"

#include "macky/mac_metadata.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <dirent.h>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace macky {
namespace {

constexpr uint32_t kErrFileNotFound = 2, kErrPathNotFound = 3, kErrAccessDenied = 5, kErrNotSameDevice = 17,
                   kErrSharingViolation = 32, kErrFileExists = 80, kErrInvalidParameter = 87, kErrInvalidName = 123,
                   kErrDirNotEmpty = 145, kErrAlreadyExists = 183, kErrDirectory = 267;

std::string Lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string RealPath(const std::string& p) {
    char buf[PATH_MAX];
    return ::realpath(p.c_str(), buf) ? std::string(buf) : std::string();
}

bool Inside(const std::string& path, const std::string& root) {
    if (root.empty() || path.size() < root.size() || path.compare(0, root.size(), root) != 0) return false;
    return path.size() == root.size() || root.back() == '/' || path[root.size()] == '/';
}

// Error for a lookup that is not Found (the common prefix of every operation); 0 when Found.
uint32_t MissingError(const GuestFileLookup& f) {
    switch (f.status) {
        case GuestFileLookup::Found: return 0;
        case GuestFileLookup::NameNotFound: return kErrFileNotFound;
        case GuestFileLookup::PathNotFound: return kErrPathNotFound;
        case GuestFileLookup::VolumeDevice: return kErrAccessDenied;
        case GuestFileLookup::NameInvalid:
        case GuestFileLookup::PathSyntaxBad: return kErrInvalidName;
        case GuestFileLookup::NotModelled: return kFileOpNotModelled;
    }
    return kErrInvalidName;
}

uint32_t ErrnoToWin32(int e) {
    switch (e) {
        case ENOENT: return kErrFileNotFound;
        case EEXIST: return kErrAlreadyExists;
        case ENOTEMPTY: return kErrDirNotEmpty;
        case ENOTDIR: return kErrPathNotFound;
        case EXDEV: return kErrNotSameDevice;
        default: return kErrAccessDenied;
    }
}

bool SameFile(const struct stat& a, const struct stat& b) { return a.st_dev == b.st_dev && a.st_ino == b.st_ino; }

} // namespace

bool IsGuestWritable(const GuestPathMap& map, const std::vector<std::string>& writable, const GuestFileLookup& f) {
    if (f.host.empty() || f.dos.size() < 4) return false;
    const std::string dos = Lower(f.dos);
    for (const std::string& w : writable) {
        std::string wl = Lower(w);
        while (wl.size() > 3 && wl.back() == '\\') wl.pop_back();
        if (wl.size() < 4) continue; // never a whole drive root
        if (!(dos.size() > wl.size() && dos.compare(0, wl.size(), wl) == 0 && dos[wl.size()] == '\\')) continue;
        const std::string root_host = RealPath(map.HostForDrivePath(w));
        if (root_host.empty()) continue;
        const size_t slash = f.host.find_last_of('/');
        if (slash == std::string::npos) continue;
        const std::string parent = RealPath(f.host.substr(0, slash));
        if (Inside(parent, root_host)) return true;
    }
    return false;
}

uint32_t GuestDeleteFile(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                         const std::string& name) {
    const GuestFileLookup f = map.FromWin32(cwd, name);
    if (f.status != GuestFileLookup::Found) return MissingError(f);
    if (f.IsDirectory()) return kErrAccessDenied;
    if (f.trailing_separator) return kErrInvalidName;
    if (!IsGuestWritable(map, writable, f)) return kErrAccessDenied;
    if (f.Attributes() & 0x1) return kErrAccessDenied; // read-only attribute
    return ::unlink(f.host.c_str()) == 0 ? 0 : ErrnoToWin32(errno);
}

uint32_t GuestRemoveDirectory(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                              const std::string& name) {
    const GuestFileLookup f = map.FromWin32(cwd, name);
    if (f.status != GuestFileLookup::Found) return MissingError(f);
    if (!f.IsDirectory()) return kErrDirectory;
    if (!IsGuestWritable(map, writable, f)) return kErrAccessDenied;
    return ::rmdir(f.host.c_str()) == 0 ? 0 : ErrnoToWin32(errno);
}

uint32_t GuestCreateDirectory(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                              const std::string& name) {
    const GuestFileLookup f = map.FromWin32(cwd, name);
    if (f.status == GuestFileLookup::Found || f.status == GuestFileLookup::VolumeDevice) return kErrAlreadyExists;
    if (f.status != GuestFileLookup::NameNotFound) return MissingError(f);
    if (f.ads) return kErrInvalidName;
    if (!IsGuestWritable(map, writable, f)) return kErrAccessDenied;
    return ::mkdir(f.host.c_str(), 0755) == 0 ? 0 : ErrnoToWin32(errno);
}

uint32_t GuestMoveFile(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                       const std::string& existing, const std::string& new_name, bool has_new_name, uint32_t flags) {
    if (flags & ~(kMoveReplaceExisting | kMoveCopyAllowed | kMoveDelayUntilReboot | kMoveWriteThrough | kMoveFailIfNotTrackable))
        return kErrInvalidParameter;
    const GuestFileLookup src = map.FromWin32(cwd, existing);
    if (src.status != GuestFileLookup::Found) return MissingError(src);
    if (flags & kMoveDelayUntilReboot) return kErrAccessDenied; // PendingFileRenameOperations needs elevation
    if (!has_new_name) return kErrInvalidParameter;
    if (src.trailing_separator && !src.IsDirectory()) return kErrInvalidName;
    const GuestFileLookup dst = map.FromWin32(cwd, new_name);
    if (dst.status == GuestFileLookup::Found) {
        if (SameFile(src.st, dst.st)) return IsGuestWritable(map, writable, src) ? 0 : kErrAccessDenied;
        if (!(flags & kMoveReplaceExisting)) return kErrAlreadyExists;
        if (dst.IsDirectory() || src.IsDirectory()) return kErrAccessDenied; // MoveFileEx never replaces a directory
    } else if (dst.status != GuestFileLookup::NameNotFound) {
        return dst.status == GuestFileLookup::VolumeDevice ? kErrAlreadyExists : MissingError(dst);
    } else if (dst.ads) {
        return kErrInvalidName;
    }
    // The source goes away and the destination changes: both must be writable.
    if (!IsGuestWritable(map, writable, src) || !IsGuestWritable(map, writable, dst)) return kErrAccessDenied;
    if (src.Attributes() & 0x1 && dst.status == GuestFileLookup::Found) return kErrAccessDenied;
    if (::rename(src.host.c_str(), dst.host.c_str()) == 0) return 0;
    if (errno == EXDEV && !src.IsDirectory()) {
        const uint32_t e = GuestCopyFile(map, writable, cwd, existing, new_name, !(flags & kMoveReplaceExisting));
        if (e != 0) return e;
        return ::unlink(src.host.c_str()) == 0 ? 0 : ErrnoToWin32(errno);
    }
    return ErrnoToWin32(errno);
}

uint32_t GuestCopyFile(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                       const std::string& existing, const std::string& new_name, bool fail_if_exists) {
    const GuestFileLookup src = map.FromWin32(cwd, existing);
    if (src.status != GuestFileLookup::Found) return MissingError(src);
    if (src.IsDirectory()) return kErrAccessDenied;
    if (src.trailing_separator) return kErrInvalidName;
    const GuestFileLookup dst = map.FromWin32(cwd, new_name);
    bool replacing = false;
    if (dst.status == GuestFileLookup::Found) {
        if (SameFile(src.st, dst.st)) return kErrSharingViolation;
        if (dst.IsDirectory()) return kErrAccessDenied;
        if (fail_if_exists) return kErrFileExists;
        if (dst.trailing_separator) return kErrInvalidName;
        replacing = true;
    } else if (dst.status != GuestFileLookup::NameNotFound) {
        return dst.status == GuestFileLookup::VolumeDevice ? kErrAccessDenied : MissingError(dst);
    } else if (dst.ads) {
        return kErrInvalidName;
    }
    if (!IsGuestWritable(map, writable, dst)) return kErrAccessDenied;
    if (replacing) {
        if (dst.Attributes() & 0x1) return kErrAccessDenied; // read-only destination
        struct stat l {};
        if (::lstat(dst.host.c_str(), &l) != 0 || S_ISLNK(l.st_mode)) return kErrAccessDenied; // never write through a link
    }
    const int in = ::open(src.host.c_str(), O_RDONLY);
    if (in < 0) return ErrnoToWin32(errno);
    const int out = ::open(dst.host.c_str(), O_WRONLY | O_CREAT | (replacing ? O_TRUNC : O_EXCL) | O_NOFOLLOW, src.st.st_mode & 0777);
    if (out < 0) { const uint32_t e = ErrnoToWin32(errno); ::close(in); return e; }
    uint32_t result = 0;
    char buf[1 << 16];
    for (;;) {
        const ssize_t n = ::read(in, buf, sizeof buf);
        if (n < 0) { result = ErrnoToWin32(errno); break; }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(out, buf + off, static_cast<size_t>(n - off));
            if (w < 0) { result = ErrnoToWin32(errno); break; }
            off += w;
        }
        if (result != 0) break;
    }
    ::close(in);
    ::close(out);
    if (result != 0) ::unlink(dst.host.c_str());
    return result;
}

GuestFileData GuestFileDataOf(const GuestFileLookup& f) {
    GuestFileData d;
    d.attributes = f.Attributes();
    uint64_t t[4] = {};
    f.FileTimes(t);
    d.creation = t[0];
    d.access = t[1];
    d.write = t[2];
    d.size = S_ISREG(f.st.st_mode) ? static_cast<uint64_t>(f.st.st_size) : 0;
    return d;
}

uint32_t GuestQueryFileData(const GuestPathMap& map, const std::string& cwd, const std::string& name, GuestFileData& out) {
    const GuestFileLookup f = map.FromWin32(cwd, name);
    switch (f.status) {
        case GuestFileLookup::Found:
            if (f.trailing_separator && !f.IsDirectory()) return kErrInvalidName; // "file\" names no file
            out = GuestFileDataOf(f);
            return 0;
        case GuestFileLookup::VolumeDevice:
        case GuestFileLookup::NameNotFound: return kErrFileNotFound;
        case GuestFileLookup::PathNotFound: return kErrPathNotFound;
        case GuestFileLookup::NotModelled:
            // A drive root nothing is mapped on still exists: DIRECTORY | HIDDEN | SYSTEM, as C:\ reports on Windows.
            if (AbsoluteDosPath(cwd, name).size() <= 3 && name.rfind("\\\\", 0) != 0 && name.rfind("//", 0) != 0) {
                out = GuestFileData();
                out.attributes = 0x16;
                return 0;
            }
            return kFileOpNotModelled;
        default: return MissingError(f);
    }
}

bool GuestWildcardMatch(const std::string& pattern, const std::string& name) {
    auto match = [](const std::string& p, const std::string& n) {
        size_t pi = 0, ni = 0, star = std::string::npos, mark = 0;
        auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        while (ni < n.size()) {
            if (pi < p.size() && p[pi] == '*') { star = pi++; mark = ni; }
            else if (pi < p.size() && (p[pi] == '?' || fold(p[pi]) == fold(n[ni]))) { ++pi; ++ni; }
            else if (star != std::string::npos) { pi = star + 1; ni = ++mark; }
            else return false;
        }
        while (pi < p.size() && p[pi] == '*') ++pi;
        return pi == p.size();
    };
    if (match(pattern, name)) return true;
    if (pattern.size() >= 2 && pattern.compare(pattern.size() - 2, 2, ".*") == 0 && name.find('.') == std::string::npos)
        return match(pattern.substr(0, pattern.size() - 2), name);
    return false;
}

uint32_t GuestListDirectory(const GuestPathMap& map, const std::string& cwd, const std::string& pattern_path,
                            std::vector<GuestFindEntry>& out) {
    out.clear();
    if (pattern_path.empty()) return kErrPathNotFound;
    size_t cut = pattern_path.find_last_of("\\/");
    if (cut == std::string::npos && pattern_path.size() >= 2 && pattern_path[1] == ':') cut = 1;
    const std::string dir = cut == std::string::npos ? "." : pattern_path.substr(0, cut + 1);
    const std::string pattern = cut == std::string::npos ? pattern_path : pattern_path.substr(cut + 1);
    if (dir.find_first_of("*?") != std::string::npos) return kErrInvalidName;
    if (pattern.empty()) return kErrFileNotFound;
    const GuestFileLookup d = map.FromWin32(cwd, dir);
    switch (d.status) {
        case GuestFileLookup::Found: break;
        case GuestFileLookup::NameNotFound:
        case GuestFileLookup::PathNotFound:
        case GuestFileLookup::VolumeDevice: return kErrPathNotFound;
        default: return MissingError(d);
    }
    if (!d.IsDirectory()) return kErrPathNotFound;
    DIR* dp = ::opendir(d.host.c_str());
    if (!dp) return errno == ENOENT || errno == ENOTDIR ? kErrPathNotFound : kErrAccessDenied;
    const bool root = d.dos.size() <= 3;
    auto add = [&](const std::string& name, const struct stat& st) {
        if (!GuestWildcardMatch(pattern, name)) return;
        GuestFileLookup f;
        f.status = GuestFileLookup::Found;
        f.st = st;
        out.push_back({name, GuestFileDataOf(f)});
    };
    if (!root) {
        add(".", d.st);
        struct stat up {};
        if (::stat((d.host + "/..").c_str(), &up) == 0) add("..", up);
    }
    while (const dirent* de = ::readdir(dp)) {
        const std::string name = de->d_name;
        if (name == "." || name == ".." || Utf8ToUtf16(name).size() > 259) continue; // cFileName holds 259 + NUL
        if (!GuestWildcardMatch(pattern, name) || IsMacMetadataFile(d.host, name)) continue;
        struct stat st {};
        if (::stat((d.host + "/" + name).c_str(), &st) != 0) continue; // a dangling link lists nothing
        add(name, st);
    }
    ::closedir(dp);
    std::stable_sort(out.begin(), out.end(), [](const GuestFindEntry& a, const GuestFindEntry& b) {
        const bool da = a.name == "." || a.name == "..", db = b.name == "." || b.name == "..";
        if (da != db) return da;
        return Lower(a.name) < Lower(b.name);
    });
    return out.empty() ? kErrFileNotFound : 0;
}

} // namespace macky
