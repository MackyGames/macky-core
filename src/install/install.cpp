#include "macky/install.hpp"

#include <copyfile.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace macky::install {
namespace {

constexpr const char* kPart = ".macky-part";
constexpr size_t kChunk = 4u << 20;

bool EndsWith(const std::string& s, const std::string& end) {
    return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

bool IsDir(const std::string& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

uint64_t SizeOf(const std::string& p, bool* exists) {
    struct stat st{};
    *exists = ::lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    return *exists ? static_cast<uint64_t>(st.st_size) : 0;
}

struct Fd {
    int fd = -1;
    ~Fd() { Close(); }
    bool Close() {
        const int f = fd;
        fd = -1;
        return f < 0 || ::close(f) == 0;
    }
};

// What a failed write means, asked in the order the player can fix it.
Result WriteFailure(int error, const std::string& dest_root) {
    if (error == ENOSPC || error == EDQUOT) return Result::NoSpace;
    if (!IsDir(dest_root)) return Result::DestMissing;
    if (error == EACCES || error == EPERM || error == EROFS) return Result::NotWritable;
    return Result::WriteError;
}
Result ReadFailure(const std::string& source_root) { return IsDir(source_root) ? Result::ReadError : Result::SourceMissing; }

// `tick(bytes)`: bytes just written; false = stop.
Result CopyFile(const std::string& from, const std::string& to, const std::string& source_root, const std::string& dest_root,
                std::vector<char>& buffer, const std::function<bool(uint64_t)>& tick) {
    const std::string part = to + kPart;
    ::unlink(part.c_str());
    struct stat st{};
    if (::stat(from.c_str(), &st) != 0) return ReadFailure(source_root);
    if (::copyfile(from.c_str(), part.c_str(), nullptr, COPYFILE_CLONE_FORCE) == 0) {
        ::chmod(part.c_str(), 0644);
        if (::rename(part.c_str(), to.c_str()) != 0) return WriteFailure(errno, dest_root);
        return tick(static_cast<uint64_t>(st.st_size)) ? Result::Ok : Result::Cancelled;
    }
    ::unlink(part.c_str());

    Fd in, out;
    in.fd = ::open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in.fd < 0) return ReadFailure(source_root);
    out.fd = ::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out.fd < 0) return WriteFailure(errno, dest_root);
    for (;;) {
        const ssize_t n = ::read(in.fd, buffer.data(), buffer.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            ::unlink(part.c_str());
            return ReadFailure(source_root);
        }
        if (n == 0) break;
        for (ssize_t written = 0; written < n;) {
            const ssize_t w = ::write(out.fd, buffer.data() + written, static_cast<size_t>(n - written));
            if (w < 0) {
                if (errno == EINTR) continue;
                const int e = errno;
                ::unlink(part.c_str());
                return WriteFailure(e, dest_root);
            }
            written += w;
        }
        if (!tick(static_cast<uint64_t>(n))) {
            ::unlink(part.c_str());
            return Result::Cancelled;
        }
    }
    // On the disk before it gets its name: a power cut must not leave a finished name over missing data.
    if (::fsync(out.fd) != 0 || !out.Close() || ::rename(part.c_str(), to.c_str()) != 0) {
        const int e = errno;
        ::unlink(part.c_str());
        return WriteFailure(e, dest_root);
    }
    return Result::Ok;
}

std::string OneLine(std::string s) {
    std::replace_if(s.begin(), s.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
    return s;
}

// fs::remove_all deletes while it lists, and exFAT skips entries when a folder changes under the listing: it ends in
// "Directory not empty" with most files still there. Here every folder is listed to the end first.
bool RemoveTree(const fs::path& path) {
    std::error_code ec;
    if (fs::is_directory(fs::symlink_status(path, ec))) {
        std::vector<fs::path> entries;
        for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) entries.push_back(it->path());
        if (ec) return false;
        for (const auto& e : entries)
            if (!RemoveTree(e)) return false;
    }
    fs::remove(path, ec);  // already gone is fine: macOS deletes "._name" together with "name"
    return !ec;
}

} // namespace

const char* ResultName(Result r) {
    switch (r) {
    case Result::Ok: return "ok";
    case Result::Cancelled: return "cancelled";
    case Result::SourceMissing: return "source_missing";
    case Result::DestMissing: return "dest_missing";
    case Result::NoSpace: return "no_space";
    case Result::NotOurs: return "not_ours";
    case Result::NotWritable: return "not_writable";
    case Result::ReadError: return "read_error";
    case Result::WriteError: return "write_error";
    }
    return "?";
}

bool ListTree(const std::string& root, Tree* out) {
    *out = {};
    std::error_code ec;
    fs::recursive_directory_iterator it(root, ec), end;
    if (ec) return false;
    const size_t skip = root.size() + (EndsWith(root, "/") ? 0 : 1);
    for (; it != end; it.increment(ec)) {
        if (ec) return false;
        const std::string path = it->path().string(), name = it->path().filename().string();
        if (name == ".DS_Store" || name.compare(0, 2, "._") == 0 || name == kMarkerName || EndsWith(name, kPart)) continue;
        bool regular = false;
        const uint64_t size = SizeOf(path, &regular);
        if (!regular) continue;
        out->files.push_back({path.substr(skip), size});
        out->bytes += size;
    }
    if (ec) return false;
    std::sort(out->files.begin(), out->files.end(), [](const FileEntry& a, const FileEntry& b) { return a.path < b.path; });
    return true;
}

bool ReadMarker(const std::string& dest, Marker* out) {
    std::ifstream in(dest + "/" + kMarkerName);
    if (!in) return false;
    *out = {};
    for (std::string line; std::getline(in, line);) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "game") out->game_id = value;
        if (key == "source") out->source = value;
        if (key == "origin") out->origin = value;
        if (key == "complete") out->complete = value == "1";
    }
    return !out->game_id.empty();
}

bool WriteMarker(const std::string& dest, const Marker& m) {
    const std::string path = dest + "/" + kMarkerName, part = path + kPart;
    {
        std::ofstream f(part, std::ios::trunc);
        f << "game=" << OneLine(m.game_id) << "\nsource=" << OneLine(m.source) << "\norigin=" << OneLine(m.origin)
          << "\ncomplete=" << (m.complete ? 1 : 0) << "\n";
        f.flush();
        if (!f) return false;
    }
    return ::rename(part.c_str(), path.c_str()) == 0;
}

uint64_t FreeSpace(const std::string& path) {
    std::error_code ec;
    fs::path p(path);
    while (!fs::exists(p, ec) && p.has_parent_path() && p != p.parent_path()) p = p.parent_path();
    struct statfs st{};
    return ::statfs(p.c_str(), &st) == 0 ? static_cast<uint64_t>(st.f_bavail) * st.f_bsize : 0;
}

Result CheckDestination(const std::string& dest, const std::string& game_id) {
    std::error_code ec;
    if (fs::exists(dest, ec)) {
        if (!IsDir(dest)) return Result::NotOurs;
        Marker m;
        if (ReadMarker(dest, &m)) {
            if (m.game_id != game_id) return Result::NotOurs;
        } else {
            for (fs::directory_iterator it(dest, ec), end; !ec && it != end; it.increment(ec))
                if (it->path().filename() != ".DS_Store") return Result::NotOurs;
            if (ec) return Result::NotWritable;
        }
        return ::access(dest.c_str(), W_OK) == 0 ? Result::Ok : Result::NotWritable;
    }
    const std::string parent = fs::path(dest).parent_path().string();
    if (!IsDir(parent)) return Result::DestMissing;
    return ::access(parent.c_str(), W_OK) == 0 ? Result::Ok : Result::NotWritable;
}

Result CopyGame(const std::string& source, const std::string& dest, Marker marker, const ProgressFn& progress) {
    std::error_code ec;
    if (!IsDir(source)) return Result::SourceMissing;
    // A copy inside its own original would copy itself forever, and one over it would destroy it.
    const std::string from = fs::weakly_canonical(source, ec).string() + "/", to = fs::weakly_canonical(dest, ec).string() + "/";
    if (from.compare(0, to.size(), to) == 0 || to.compare(0, from.size(), from) == 0) return Result::NotOurs;
    if (const Result r = CheckDestination(dest, marker.game_id); r != Result::Ok) return r;

    Tree tree;
    if (!ListTree(source, &tree)) return ReadFailure(source);
    fs::create_directory(dest, ec);
    if (ec) return WriteFailure(ec.value(), fs::path(dest).parent_path().string());
    marker.complete = false;
    if (!WriteMarker(dest, marker)) return WriteFailure(errno, dest);

    Progress p;
    p.total = tree.bytes;
    std::vector<const FileEntry*> missing;
    for (const auto& f : tree.files) {
        bool exists = false;
        if (SizeOf(dest + "/" + f.path, &exists) == f.size && exists) p.done += f.size;
        else missing.push_back(&f);
    }
    auto last = std::chrono::steady_clock::time_point{};
    auto report = [&](bool always) {
        const auto now = std::chrono::steady_clock::now();
        if (!progress || (!always && now - last < std::chrono::milliseconds(100))) return true;
        last = now;
        return progress(p);
    };
    if (!report(true)) return Result::Cancelled;
    std::vector<char> buffer(kChunk);
    for (const FileEntry* f : missing) {
        p.current = f->path;
        const std::string target = dest + "/" + f->path;
        fs::create_directories(fs::path(target).parent_path(), ec);
        if (ec) return WriteFailure(ec.value(), dest);
        const Result r = CopyFile(source + "/" + f->path, target, source, dest, buffer, [&](uint64_t n) {
            p.done += n;
            return report(false);
        });
        if (r != Result::Ok) {
            if (r != Result::Cancelled && progress) progress(p);  // names the file that failed
            return r;
        }
    }
    marker.complete = true;
    if (!WriteMarker(dest, marker)) return WriteFailure(errno, dest);
    report(true);
    return Result::Ok;
}

namespace {

bool HasLinks(const std::string& root) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
        if (ec) return true;  // unreadable: let CopyGame say what is wrong
        if (it->is_symlink(ec)) return true;
    }
    return !!ec;
}

// Missing, or a folder with nothing but .DS_Store.
bool IsEmptyOrMissing(const std::string& dest) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(dest, ec))) return true;
    if (!fs::is_directory(fs::symlink_status(dest, ec))) return false;
    for (fs::directory_iterator it(dest, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().filename() != ".DS_Store") return false;
    return !ec;
}

bool SameVolume(const std::string& a, const std::string& b) {
    struct stat sa{}, sb{};
    return ::stat(a.c_str(), &sa) == 0 && ::stat(b.c_str(), &sb) == 0 && sa.st_dev == sb.st_dev;
}

} // namespace

Result MoveGame(const std::string& source, const std::string& dest, Marker marker, const ProgressFn& progress) {
    std::error_code ec;
    if (!IsDir(source)) return Result::SourceMissing;
    const std::string from = fs::weakly_canonical(source, ec).string() + "/", to = fs::weakly_canonical(dest, ec).string() + "/";
    if (from.compare(0, to.size(), to) == 0 || to.compare(0, from.size(), from) == 0) return Result::NotOurs;
    if (const Result r = CheckDestination(dest, marker.game_id); r != Result::Ok) return r;

    const std::string parent = fs::path(dest).parent_path().string();
    if (!SameVolume(source, parent) || HasLinks(source) || !IsEmptyOrMissing(dest))
        return CopyGame(source, dest, marker, progress);

    Tree tree;
    if (!ListTree(source, &tree)) return ReadFailure(source);
    marker.complete = false;
    if (!WriteMarker(source, marker)) return WriteFailure(errno, source);
    if (IsDir(dest)) {
        fs::remove(fs::path(dest) / ".DS_Store", ec);
        fs::remove(dest, ec);
    }
    if (::rename(source.c_str(), dest.c_str()) != 0) {
        ::unlink((source + "/" + kMarkerName).c_str());  // the original stays as it was
        return CopyGame(source, dest, marker, progress);  // EXDEV and anything a copy can still do or explain
    }
    marker.complete = true;
    if (!WriteMarker(dest, marker)) return WriteFailure(errno, dest);
    if (progress) {
        Progress p;
        p.done = p.total = tree.bytes;
        progress(p);
    }
    return Result::Ok;
}

Result RemoveGame(const std::string& dest, const std::string& game_id) {
    std::error_code ec;
    if (!fs::exists(dest, ec)) return Result::DestMissing;
    Marker m;
    if (fs::is_symlink(dest, ec) || !ReadMarker(dest, &m) || m.game_id != game_id) return Result::NotOurs;
    // The marker goes last: a removal cut in the middle can be asked again.
    std::vector<fs::path> entries;
    for (fs::directory_iterator it(dest, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().filename() != kMarkerName) entries.push_back(it->path());
    if (ec) return Result::NotWritable;
    for (const auto& e : entries)
        if (!RemoveTree(e)) return Result::NotWritable;
    return RemoveTree(dest) ? Result::Ok : Result::NotWritable;
}

} // namespace macky::install
