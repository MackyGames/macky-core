#include "macky/x64_recomp/x64_files.hpp"

#include <cerrno>
#include <climits>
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

} // namespace macky
