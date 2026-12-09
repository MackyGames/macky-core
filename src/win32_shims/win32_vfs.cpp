#include "macky/win32_vfs.hpp"

#include <TargetConditionals.h>

#include "macky/win32_system.hpp"
#include "macky/dev_console.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#ifdef __APPLE__
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#endif

namespace fs = std::filesystem;

namespace macky {

namespace {

thread_local DWORD g_last_error = ERROR_SUCCESS;

std::mutex g_vfs_mutex;
std::unordered_map<std::string, std::string> g_path_cache;
std::unordered_map<std::string, std::string> g_file_map; // MapFile: lower-case guest path -> host file

struct FileHandle {
    std::FILE* fp = nullptr;
    bool readable = false;
    bool writable = false;
    // Logical position and size kept by the shim: the game's save loop calls SetFilePointer and
    // SetEndOfFile ~61k times per save, and each used to cost an fseek/ftell/fflush/ftruncate.
    int64_t pos = 0;
    int64_t size = 0;
    int last_op = 0; // 0 = fresh seek, 1 = read, 2 = write (stdio needs a seek between the two)
    // File-mapping object (CreateFileMapping): fp is null, map_fd is a private dup of the file.
    bool is_mapping = false;
    int map_fd = -1;
    uint64_t map_size = 0;
    DWORD map_protect = 0;
    // FILE_FLAG_OVERLAPPED at CreateFile: the x86 handler reads at the OVERLAPPED's offset (ReadFileAt).
    bool overlapped = false;
    // Read-only handles (no GENERIC_WRITE) never touch fp's buffer or position: they read from a
    // lazy PROT_READ mapping of the host file (a memcpy per call) or, if mmap is refused, with pread
    // at the shim's own position. read_map is valid for [0, read_len); read_gen is the value of
    // g_size_gen it was validated at.
    const uint8_t* read_map = nullptr;
    uint64_t read_len = 0;
    uint64_t read_gen = ~0ull;
    bool read_nomap = false; // mmap failed once: pread from now on
    bool dirty = false;      // writable: WriteFile data may still sit in fp's stdio buffer
};

// Writable handles with possibly buffered data. A read-only handle on the same file flushes them
// before it looks at the file again (Windows shows a write to every reader at once).
std::mutex g_writers_mutex;
std::vector<FileHandle*> g_writers;
void RegisterWriter(FileHandle* h) { std::lock_guard<std::mutex> l(g_writers_mutex); g_writers.push_back(h); }
void UnregisterWriter(FileHandle* h) {
    std::lock_guard<std::mutex> l(g_writers_mutex);
    g_writers.erase(std::remove(g_writers.begin(), g_writers.end(), h), g_writers.end());
}
void FlushDirtyWriters() {
    std::lock_guard<std::mutex> l(g_writers_mutex);
    for (FileHandle* w : g_writers) {
        if (w->dirty && w->fp) { std::fflush(w->fp); w->dirty = false; }
    }
}

// Bumped by every in-process operation that can shrink a file or grow it behind a reader (open with
// truncation or for writing, WriteFile past the end, SetEndOfFile). A read-only handle re-checks the
// file size when it changes (and whenever a read reaches the end of what it has mapped), so it reads
// up to the real size as Windows does and never touches pages the file no longer has. Truncation by
// another process while a handle has the file mapped cannot be seen (SIGBUS); the game owns its files.
std::atomic<uint64_t> g_size_gen{0};
inline void BumpSizeGen() { g_size_gen.fetch_add(1, std::memory_order_relaxed); }

void DropReadMap(FileHandle* h) {
    if (h->read_map) ::munmap(const_cast<uint8_t*>(h->read_map), static_cast<size_t>(h->read_len));
    h->read_map = nullptr;
    h->read_len = 0;
}

// fstat + (re)map when the size changed. Returns false on an fstat failure.
bool RefreshReadMap(FileHandle* h) {
    h->read_gen = g_size_gen.load(std::memory_order_relaxed);
    FlushDirtyWriters();
    struct stat st{};
    if (::fstat(fileno(h->fp), &st) != 0) return false;
    const uint64_t size = static_cast<uint64_t>(st.st_size);
    if (h->read_nomap) { h->read_len = size; return true; }
    if (size == h->read_len && (h->read_map || size == 0)) return true;
    DropReadMap(h);
    if (size > 0) {
        void* m = ::mmap(nullptr, static_cast<size_t>(size), PROT_READ, MAP_PRIVATE, fileno(h->fp), 0);
        if (m == MAP_FAILED) { h->read_nomap = true; h->read_len = size; return true; }
        h->read_map = static_cast<const uint8_t*>(m);
    }
    h->read_len = size;
    return true;
}

// Reads up to n bytes at off from a read-only handle. Returns bytes read, or -1 on error (errno set).
int64_t ReadOnlyAt(FileHandle* h, void* dst, size_t n, int64_t off) {
    if (n == 0) return 0;
    if (off < 0) { errno = EINVAL; return -1; }
    const uint64_t uoff = static_cast<uint64_t>(off);
    if (h->read_gen != g_size_gen.load(std::memory_order_relaxed) || uoff + n > h->read_len) {
        if (!RefreshReadMap(h)) return -1;
    }
    if (uoff >= h->read_len) return 0;
    const size_t avail = static_cast<size_t>(std::min<uint64_t>(n, h->read_len - uoff));
    if (h->read_map) {
        std::memcpy(dst, h->read_map + uoff, avail);
        return static_cast<int64_t>(avail);
    }
    size_t done = 0;
    while (done < avail) {
        const ssize_t got = ::pread(fileno(h->fp), static_cast<uint8_t*>(dst) + done, avail - done, static_cast<off_t>(uoff + done));
        if (got < 0) { if (errno == EINTR) continue; return -1; }
        if (got == 0) break;
        done += static_cast<size_t>(got);
    }
    return static_cast<int64_t>(done);
}

// stdio needs an fseek between a read and a write on the same stream; the shim skips redundant
// seeks, so the switch of direction pays for it here.
bool SyncDirection(FileHandle* h, int op) {
    if (h->last_op != 0 && h->last_op != op) {
        if (std::fseek(h->fp, static_cast<long>(h->pos), SEEK_SET) != 0) return false;
    }
    h->last_op = op;
    return true;
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string NormalizeSlashes(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    bool prev_slash = false;
    for (char c : input) {
        char normalized = (c == '\\') ? '/' : c;
        if (normalized == '/') {
            if (!prev_slash) {
                out.push_back('/');
                prev_slash = true;
            }
        } else {
            out.push_back(normalized);
            prev_slash = false;
        }
    }
    return out;
}

std::vector<std::string> SplitSegments(const std::string& path) {
    std::vector<std::string> segments;
    size_t start = 0;
    while (start < path.size()) {
        size_t slash = path.find('/', start);
        if (slash == std::string::npos) {
            slash = path.size();
        }
        std::string seg = path.substr(start, slash - start);
        if (!seg.empty() && seg != ".") {
            if (seg == ".." && !segments.empty()) {
                segments.pop_back();
            } else if (seg != "..") {
                segments.push_back(std::move(seg));
            }
        }
        start = slash + 1;
    }
    return segments;
}

// Per-directory index lower-case name -> real name, so a lookup that misses the exact spelling
// (every new file a save creates) does not list the whole folder. An entry is trusted only while
// the directory's mtime equals the one it was built at, so changes made from outside (or by any
// other shim call) are picked up on the next lookup; our own creations update it in place.
struct DirIndex {
    int64_t mtime_ns = 0;
    std::unordered_map<std::string, std::string> names; // first spelling in listing order wins
};
std::mutex g_dir_mutex;
std::unordered_map<std::string, DirIndex> g_dir_index;
bool g_dir_index_enabled = true; // tests switch it off to compare with the plain scan

bool DirMtimeNs(const std::string& dir, int64_t* out) {
    struct stat st{};
    if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
#ifdef __APPLE__
    *out = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000ll + st.st_mtimespec.tv_nsec;
#else
    *out = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000ll + st.st_mtim.tv_nsec;
#endif
    return true;
}

void ForgetDirIndex(const std::string& dir) {
    std::lock_guard<std::mutex> lock(g_dir_mutex);
    g_dir_index.erase(dir);
}

// A file or folder named `name` was just created in `dir` by us: keep the index current.
void NoteDirChild(const std::string& dir, const std::string& name) {
    std::lock_guard<std::mutex> lock(g_dir_mutex);
    auto it = g_dir_index.find(dir);
    if (it == g_dir_index.end()) return;
    int64_t m = 0;
    if (!DirMtimeNs(dir, &m)) { g_dir_index.erase(it); return; }
    it->second.names.emplace(ToLowerAscii(name), name);
    it->second.mtime_ns = m;
}

// Real spelling of `target_lower` in `dir` (empty: none). Same answer as scanning the folder.
bool FindInDir(const std::string& dir, const std::string& target_lower, std::string* real) {
    int64_t m = 0;
    if (g_dir_index_enabled && DirMtimeNs(dir, &m)) {
        std::lock_guard<std::mutex> lock(g_dir_mutex);
        auto it = g_dir_index.find(dir);
        if (it == g_dir_index.end() || it->second.mtime_ns != m) {
            DirIndex idx;
            idx.mtime_ns = m;
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(dir, ec)) {
                const std::string name = entry.path().filename().string();
                idx.names.emplace(ToLowerAscii(name), name);
            }
            it = g_dir_index.insert_or_assign(dir, std::move(idx)).first;
        }
        auto f = it->second.names.find(target_lower);
        if (f == it->second.names.end()) return false;
        *real = f->second;
        return true;
    }
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (ToLowerAscii(name) == target_lower) { *real = name; return true; }
    }
    return false;
}

std::string ResolveCaseInsensitiveSegments(const fs::path& base, const std::vector<std::string>& segments, bool create_mode) {
    if (segments.empty()) {
        return base.string();
    }

    fs::path current = base;
    for (size_t i = 0; i < segments.size(); ++i) {
        const std::string& target = segments[i];
        const bool is_last = (i + 1 == segments.size());

        fs::path direct = current / target;
        std::error_code ec;
        if (fs::exists(direct, ec)) {
            current = direct;
            continue;
        }

        const std::string target_lower = ToLowerAscii(target);
        bool matched = false;
        if (fs::is_directory(current, ec)) {
            std::string real;
            if (FindInDir(current.string(), target_lower, &real)) {
                current = current / real;
                matched = true;
            }
        }

        if (!matched) {
            if (create_mode && is_last) {
                current = current / target;
            } else {
                // Append remaining segments verbatim so caller receives a deterministic non-existent path
                for (size_t j = i; j < segments.size(); ++j) {
                    current /= segments[j];
                }
                break;
            }
        }
    }
    return current.string();
}

DWORD MapErrnoToWin32(int err) {
    switch (err) {
    case ENOENT:
        return ERROR_FILE_NOT_FOUND;
    case ENOTDIR:
        return ERROR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM:
        return ERROR_ACCESS_DENIED;
    case EEXIST:
        return ERROR_FILE_EXISTS;
    case ENOTEMPTY:
        return ERROR_DIR_NOT_EMPTY;
    case EISDIR:
    case EBUSY:
    case EROFS:
        return ERROR_ACCESS_DENIED;
    default:
        return ERROR_INVALID_PARAMETER;
    }
}

std::string TrimAscii(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

bool StartsWithNoCase(const std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    return s.size() >= n && ToLowerAscii(s.substr(0, n)) == ToLowerAscii(prefix);
}

bool EnvFlag(const char* name) {
    const char* v = std::getenv(name);
    return v && v[0] != '\0' && v[0] != '0';
}

// Writes `data` to `path` atomically (.tmp, fsync, rename) unless it already holds exactly that.
bool WriteFileAtomic(const fs::path& path, const std::string& data) {
    std::error_code ec;
    if (fs::exists(path, ec)) {
        std::ifstream in(path, std::ios::binary);
        std::ostringstream cur;
        cur << in.rdbuf();
        if (cur.str() == data) return true;
    }
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    std::FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    const bool ok = std::fwrite(data.data(), 1, data.size(), fp) == data.size() && std::fflush(fp) == 0 &&
                    ::fsync(fileno(fp)) == 0;
    std::fclose(fp);
    if (!ok) { fs::remove(tmp, ec); return false; }
    fs::rename(tmp, path, ec);
    return !ec;
}

// APFS fast path for CopyFileA: clonefile() into the same .tmp + fsync + rename as
// WriteFileAtomic, so the copy is copy-on-write (instant, no extra space) and still atomic.
// The first write to either file gets its own blocks: the source (a shipped template) never
// changes. Returns false without side effects when cloning is not possible (EXDEV: source on
// another volume, ENOTSUP: HFS+/exFAT/SMB, non-Apple hosts) and the caller byte-copies.
bool CloneFileAtomic(const std::string& src, const std::string& dst) {
#ifdef __APPLE__
    const std::string tmp = dst + ".tmp";
    ::unlink(tmp.c_str()); // clonefile() refuses an existing target (EEXIST)
    if (::clonefile(src.c_str(), tmp.c_str(), 0) != 0) return false;
    // The clone inherits the source mode: a read-only template (disc copy, bundle) would give
    // the game a save it cannot write, while the byte copy creates it writable.
    struct stat st{};
    if (::stat(tmp.c_str(), &st) == 0 && !(st.st_mode & S_IWUSR)) {
        ::chmod(tmp.c_str(), (st.st_mode & 07777) | S_IWUSR);
    }
    const int fd = ::open(tmp.c_str(), O_RDONLY);
    const bool synced = fd >= 0 && ::fsync(fd) == 0;
    if (fd >= 0) ::close(fd);
    if (!synced || ::rename(tmp.c_str(), dst.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
#else
    (void)src;
    (void)dst;
    return false;
#endif
}

// Drops read resolutions that point at (or under) a path that was just deleted or renamed, so a
// later lookup does not return the old spelling (matters on case-sensitive volumes).
void ForgetCachedPath(const std::string& posix_path) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    ForgetDirIndex(fs::path(posix_path).parent_path().string());
    ForgetDirIndex(posix_path);
    const std::string prefix = posix_path + "/";
    for (auto it = g_path_cache.begin(); it != g_path_cache.end();) {
        if (it->second == posix_path || it->second.compare(0, prefix.size(), prefix) == 0) {
            it = g_path_cache.erase(it);
        } else {
            ++it;
        }
    }
}

// Resolution for paths the guest mutates: create_mode resolves existing segments
// case-insensitively but never serves a generated override nor caches the result.
std::string ResolveForMutation(LPCSTR win_path) {
    std::string resolved = Win32Vfs::Instance().ResolvePath(win_path, true);
    while (resolved.size() > 1 && resolved.back() == '/') resolved.pop_back();
    return resolved;
}

bool ParentIsDirectory(const std::string& resolved) {
    std::error_code ec;
    const fs::path parent = fs::path(resolved).parent_path();
    return parent.empty() || fs::is_directory(parent, ec);
}

void FsyncDirectory(const fs::path& dir) {
    const int fd = ::open(dir.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

} // namespace

// See win32_vfs.hpp. Evidence for each change: aspyr_deep_dive.md §1.2 (Aspyr's
// Resources/Config/Graphics Rules.sgr: maxRes 2048 at every level, DirtyRect $Medium, no
// NVIDIA workaround props) and the UC SP9 script, whose NVIDIA branch without appControlledAA
// sets supportsDirtyRect false (-> dynamicRenderStrategy 0, full redraw every frame).
// Documented deviation from EA's UC script: its vendor chain (ATI / NVidia / Intel / S3) ends in
// "else # unsupported/unknown vendor -> setb useSoftwareRasterizer true", and Video Cards.sgr has no
// vendor for Apple (VendorId 0x106B), so the Apple GPU would fall to software (textureMemory 32,
// forceLowSettings, and the Mac block below never runs). Aspyr's Config/Graphics Rules.sgr line 65
// fixes "setb useSoftwareRasterizer false" with no vendor chain (so does EA's 2025 Legacy). Only that
// last branch changes; the known-vendor software branches (Mach/Rage, NV1/NV2, 810/815, S3) stay.
// Mandatory like saw_include: if EA changes the text, generation fails (logged) instead of silently
// leaving the game on software.
bool BuildMacGraphicsRules(const std::string& original, uint32_t display_width, uint32_t display_height,
                           std::string& out) {
    constexpr uint32_t kMaxRes = 2048;
    constexpr uint64_t kMaxTextureMB = 2048;
    // Default resolution: the host display, scaled down (aspect kept) to fit the 2048 cap.
    uint32_t dw = display_width ? display_width : 1024u, dh = display_height ? display_height : 768u;
    if (dw > kMaxRes || dh > kMaxRes) {
        const double k = std::min(static_cast<double>(kMaxRes) / dw, static_cast<double>(kMaxRes) / dh);
        dw = static_cast<uint32_t>(dw * k) & ~1u;
        dh = static_cast<uint32_t>(dh * k) & ~1u;
    }
    const uint64_t vram_mb = std::min<uint64_t>(kMax32BitReportedVramMB, kMaxTextureMB);

    std::ostringstream o;
    std::istringstream in(original);
    std::string line;
    bool saw_include = false, saw_options = false, saw_dirty_rect = false, in_screen_mode = false;
    bool saw_unknown_vendor = false;
    std::string prev_nonempty; // previous non-empty line, normalized (whitespace collapsed, lowercase)
    int res_lines = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string t = TrimAscii(line);
        const bool comment = !t.empty() && t[0] == '#';
        std::string norm;
        for (char c : t) {
            if (std::isspace(static_cast<unsigned char>(c))) { if (!norm.empty() && norm.back() != ' ') norm.push_back(' '); }
            else norm.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (comment) { // "#  unsupported/unknown vendor" == "# unsupported/unknown vendor"
            norm = "#";
            for (char c : t.substr(1)) {
                if (std::isspace(static_cast<unsigned char>(c))) { if (norm.back() != ' ') norm.push_back(' '); }
                else norm.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
            if (norm.size() > 1 && norm[1] != ' ') norm.insert(1, " ");
            while (!norm.empty() && norm.back() == ' ') norm.pop_back();
        }
        const std::string prev = prev_nonempty;
        if (!t.empty()) prev_nonempty = norm;
        if (!comment && norm == "setb usesoftwarerasterizer true" && prev == "# unsupported/unknown vendor") {
            const std::string indent = line.substr(0, line.find_first_not_of(" \t"));
            o << indent << "setb useSoftwareRasterizer false   # MackyGames (Aspyr/Legacy: unknown vendor = hardware)\n";
            saw_unknown_vendor = true;
            continue;
        }

        if (!comment && !saw_options && StartsWithNoCase(t, "option ")) {
            saw_options = true;
            o << "#############################################################################\n"
                 "# MackyGames (macOS/Metal): generated from this file, the original is untouched.\n"
                 "# The device is Metal: no NVIDIA driver workarounds, dirty rects on (Aspyr port).\n"
                 "if (not $useSoftwareRasterizer)\n"
                 "   setb supportsDirtyRect                   true\n"
                 "   boolProp createNVidiaWorkaroundTexture   false\n"
                 "   boolProp disableTexMemEstimateAdjustment false\n"
                 "   boolProp useShaders                      true\n"
                 "   uintProp antialiasingSupport             2\n"
                 "   log $logGroup $logLevelInfo \"MackyGames: macOS/Metal graphics rules\"\n"
                 "endif\n\n";
        }
        if (!comment && StartsWithNoCase(t, "option DirtyRect")) saw_dirty_rect = true;
        if (!comment && StartsWithNoCase(t, "option ScreenModeResolution")) in_screen_mode = true;
        else if (in_screen_mode && !comment && ToLowerAscii(t) == "end") in_screen_mode = false;

        if (in_screen_mode && !comment && StartsWithNoCase(t, "uintProp ")) {
            const std::string indent = line.substr(0, line.find_first_not_of(" \t"));
            std::istringstream ws(t);
            std::string kw, name;
            ws >> kw >> name;
            const std::string n = ToLowerAscii(name);
            uint32_t v = 0;
            if (n == "maxreswidth" || n == "maxresheight") v = kMaxRes;
            else if (n == "defaultreswidth") v = dw;
            else if (n == "defaultresheight") v = dh;
            if (v) {
                o << indent << "uintProp " << name << ' ' << v << "   # MackyGames (was: " << t << ")\n";
                ++res_lines;
                continue;
            }
        }

        o << line << '\n';
        if (!comment && ToLowerAscii(t) == "include \"video cards.sgr\"") {
            saw_include = true;
            o << "\n# MackyGames: textureMemory 0 (unknown) is what the D3D9 device reports\n"
                 "# (GetAvailableTextureMem), never the 32 MB fallback; capped at "
              << kMaxTextureMB << " MB.\n"
                 "if ($textureMemory = 0)\n"
                 "   seti textureMemory " << vram_mb << "\n"
                 "endif\n"
                 "if ($textureMemory > " << kMaxTextureMB << ")\n"
                 "   seti textureMemory " << kMaxTextureMB << "\n"
                 "endif\n"
                 "\n# MackyGames: no vendor in Video Cards.sgr covers Apple; name it so the game log reads\n"
                 "# \"Vendor: Apple\" (cardVendor is only compared with ATI/NVidia/NVIDIA/Intel/S3 and the\n"
                 "# -cardConfig Testing* names, none of which Apple matches).\n"
                 "if (not $isCardFound)\n"
                 "   set cardVendor Apple\n"
                 "endif\n";
        }
    }
    if (saw_include && !saw_unknown_vendor) {
        std::fprintf(stderr, "[vfs] rules script has no \"# unsupported/unknown vendor\" -> useSoftwareRasterizer true "
                             "branch: refusing to generate, the GPU would fall to software\n");
        return false;
    }
    if (!saw_include || !saw_options || !saw_dirty_rect || res_lines == 0) return false;
    out = o.str();
    if (original.find("\r\n") != std::string::npos) { // keep EA's CRLF line endings
        std::string crlf;
        crlf.reserve(out.size() + out.size() / 16);
        for (char c : out) { if (c == '\n') crlf.push_back('\r'); crlf.push_back(c); }
        out.swap(crlf);
    }
    return true;
}

// Weak fallback: test_x86_recomp builds win32_vfs.cpp on its own, without win32_system.cpp.
// Every real build links win32_system.cpp, whose strong definition (the Mac primary display,
// kept up to date by the host) replaces this one.
__attribute__((weak)) void GetHostPrimaryDisplaySize(uint32_t& width, uint32_t& height) {
    width = 1024;
    height = 768;
}

Win32Vfs::Win32Vfs() {
    if (const char* home = std::getenv("HOME"); home && home[0])
        override_root_ = std::string(home) + "/Library/Application Support/MackyGames/The Sims 2/vfs_overrides";
}

void Win32Vfs::SetOverrideRoot(const std::string& posix_path) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    override_root_ = posix_path;
    g_path_cache.clear();
}

// Called with g_vfs_mutex held, on a path that exists. Each source file gets its own folder
// (hash of its path): every EP/SP has its own Graphics Rules.sgr.
std::string Win32Vfs::MaybeOverride(const std::string& resolved) {
    if (override_root_.empty() || EnvFlag("MACKY_RAW_GRAPHICS_RULES")) return resolved;
    if (ToLowerAscii(fs::path(resolved).filename().string()) != "graphics rules.sgr") return resolved;
    std::ifstream in(resolved, std::ios::binary);
    if (!in) return resolved;
    std::ostringstream text;
    text << in.rdbuf();
    uint32_t w = 0, h = 0;
    GetHostPrimaryDisplaySize(w, h);
    std::string generated;
    if (!BuildMacGraphicsRules(text.str(), w, h, generated)) {
        std::fprintf(stderr, "[vfs] %s: not a Sims 2 rules script, served as is\n", resolved.c_str());
        return resolved;
    }
    uint64_t hash = 1469598103934665603ull; // FNV-1a
    for (char c : ToLowerAscii(resolved)) { hash ^= static_cast<unsigned char>(c); hash *= 1099511628211ull; } // APFS ignores case
    char dir[17];
    std::snprintf(dir, sizeof(dir), "%016llx", static_cast<unsigned long long>(hash));
    const fs::path out = fs::path(override_root_) / dir / "Graphics Rules.sgr";
    if (!WriteFileAtomic(out, generated)) {
        std::fprintf(stderr, "[vfs] cannot write %s, serving the original rules\n", out.c_str());
        return resolved;
    }
    std::fprintf(stderr, "[vfs] Graphics Rules.sgr -> %s (default %ux%u)\n", out.c_str(), w, h);
    return out.string();
}

Win32Vfs& Win32Vfs::Instance() {
    static Win32Vfs instance;
    return instance;
}

void Win32Vfs::SetGameRoot(const std::string& posix_path) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    game_root_ = posix_path;
    g_path_cache.clear();
}

void Win32Vfs::SetDocumentsStripPrefix(const std::string& rel_prefix) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    std::string norm = NormalizeSlashes(rel_prefix);
    while (!norm.empty() && norm.front() == '/') norm.erase(norm.begin());
    while (!norm.empty() && norm.back() == '/') norm.pop_back();
    documents_strip_prefix_ = ToLowerAscii(norm);
    g_path_cache.clear();
}

void Win32Vfs::SetDocumentsRoot(const std::string& posix_path) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    documents_root_ = posix_path;
    g_path_cache.clear();
    if (!documents_root_.empty()) {
        std::error_code ec;
        const fs::path docs_path(documents_root_);
        const fs::path games_root = docs_path.parent_path();
        const bool is_new_game_dir = !fs::exists(docs_path, ec);
        fs::create_directories(docs_path, ec);

        // Pin the shared parent Games folder only when creating a new game folder or if .icloud stubs exist
        if (!games_root.empty() && games_root.filename() == "Games") {
            bool has_icloud_stub = false;
            if (!is_new_game_dir) {
                for (const auto& entry : fs::directory_iterator(docs_path, ec)) {
                    if (entry.path().extension() == ".icloud") {
                        has_icloud_stub = true;
                        break;
                    }
                }
            }
#if TARGET_OS_OSX
            if (is_new_game_dir || has_icloud_stub) {
                const std::string cmd = "/usr/bin/brctl download \"" + games_root.string() + "\" >/dev/null 2>&1 &";
                (void)std::system(cmd.c_str());
            }
#else
            // iOS: no subprocesses. Saves in the app's own container are local; an iCloud Drive
            // folder would need NSFileManager startDownloadingUbiquitousItemAtURL from the host.
            (void)is_new_game_dir;
            (void)has_icloud_stub;
#endif
        }
    }
}

void Win32Vfs::SetDirIndexEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    g_dir_index_enabled = enabled;
    std::lock_guard<std::mutex> dlock(g_dir_mutex);
    g_dir_index.clear();
}

void Win32Vfs::ClearCache() {
    { std::lock_guard<std::mutex> dlock(g_dir_mutex); g_dir_index.clear(); }
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    g_path_cache.clear();
}

void Win32Vfs::MapFile(const std::string& win_path, const std::string& posix_path) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    std::string key = ToLowerAscii(NormalizeSlashes(win_path));
    if (key.size() >= 2 && key[1] == ':') key = key.substr(2);
    if (posix_path.empty()) g_file_map.erase(key);
    else g_file_map[key] = posix_path;
}

std::string Win32Vfs::ResolvePath(const std::string& win_path, bool create_mode) {
    if (win_path.empty()) {
        return {};
    }

    std::string norm = NormalizeSlashes(win_path);
    std::lock_guard<std::mutex> lock(g_vfs_mutex);

    const std::string cache_key = ToLowerAscii(norm);
    if (!create_mode && !g_file_map.empty()) {
        std::string key = cache_key;
        if (key.size() >= 2 && key[1] == ':') key = key.substr(2);
        if (auto it = g_file_map.find(key); it != g_file_map.end()) return it->second;
    }
    if (!create_mode) {
        auto it = g_path_cache.find(cache_key);
        if (it != g_path_cache.end()) {
            return it->second;
        }
    }

    // If already an existing absolute POSIX path and no drive prefix, resolve directly from "/"
    fs::path base_root = game_root_.empty() ? fs::current_path() : fs::path(game_root_);
    std::string rel = norm;

    // Strip Windows drive letter (e.g. "C:/...")
    if (rel.size() >= 2 && std::isalpha(static_cast<unsigned char>(rel[0])) && rel[1] == ':') {
        rel = rel.substr(2);
        if (!rel.empty() && rel[0] == '/') {
            rel = rel.substr(1);
        }
    } else if (!rel.empty() && rel[0] == '/') {
        // Native POSIX absolute path
        std::error_code ec;
        if (fs::exists(norm, ec)) {
            if (create_mode) return norm; // the cache only holds read resolutions (overrides)
            const std::string served = MaybeOverride(norm);
            g_path_cache[cache_key] = served;
            return served;
        }
        base_root = "/";
    }

    // Strip virtual Windows game install prefixes so absolute paths map onto game_root_
    if (base_root != "/") {
        const std::string rel_lower = ToLowerAscii(rel);
        static constexpr const char* kInstallPrefixes[] = {
            "program files/ea games/the sims 2 ultimate collection",
            "program files (x86)/ea games/the sims 2 ultimate collection",
            "program files/ea games/the sims 2",
            "program files (x86)/ea games/the sims 2",
            "program files/the sims 2",
            "program files (x86)/the sims 2",
        };
        for (const char* prefix : kInstallPrefixes) {
            const size_t plen = std::strlen(prefix);
            if (rel_lower == prefix) {
                rel.clear();
                break;
            }
            if (rel_lower.size() > plen && rel_lower[plen] == '/' && rel_lower.compare(0, plen, prefix) == 0) {
                rel = rel.substr(plen + 1);
                break;
            }
        }
    }

    // Route "Documents/..." or "users/.../Documents/..." to documents_root_ when configured
    if (!documents_root_.empty()) {
        const std::string rel_lower = ToLowerAscii(rel);
        const std::string docs_prefix = "documents/";
        const auto pos = rel_lower.find("/documents/");
        bool routed_docs = false;
        if (rel_lower.rfind(docs_prefix, 0) == 0) {
            base_root = documents_root_;
            rel = rel.substr(docs_prefix.size());
            routed_docs = true;
        } else if (pos != std::string::npos) {
            base_root = documents_root_;
            rel = rel.substr(pos + std::string("/documents/").size());
            routed_docs = true;
        }
        if (routed_docs && !documents_strip_prefix_.empty()) {
            const std::string sub_lower = ToLowerAscii(rel);
            const size_t slen = documents_strip_prefix_.size();
            if (sub_lower == documents_strip_prefix_) {
                rel.clear();
            } else if (sub_lower.size() > slen && sub_lower[slen] == '/' &&
                       sub_lower.compare(0, slen, documents_strip_prefix_) == 0) {
                rel = rel.substr(slen + 1);
            } else {
                // Also collapse intermediate parent creation (e.g. "EA Games") onto documents_root_.
                const size_t slash = documents_strip_prefix_.find('/');
                if (slash != std::string::npos && sub_lower == documents_strip_prefix_.substr(0, slash)) {
                    rel.clear();
                }
            }
        }
    }

    auto segments = SplitSegments(rel);
    std::string resolved = ResolveCaseInsensitiveSegments(base_root, segments, create_mode);

    std::error_code ec;
    if (!create_mode && fs::exists(resolved, ec)) { // the cache only holds read resolutions
        resolved = MaybeOverride(resolved);
        g_path_cache[cache_key] = resolved;
    }
    return resolved;
}

DWORD GetLastError() {
    return g_last_error;
}

void SetLastError(DWORD error) {
    g_last_error = error;
}

HANDLE CreateFileA(
    LPCSTR file_name,
    DWORD desired_access,
    DWORD /*share_mode*/,
    LPVOID /*security_attributes*/,
    DWORD creation_disposition,
    DWORD flags_and_attributes,
    HANDLE /*template_file*/) {
    if (!file_name || file_name[0] == '\0') {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }

    const bool want_read = (desired_access & GENERIC_READ) != 0;
    const bool want_write = (desired_access & GENERIC_WRITE) != 0;
    const bool create_mode = (creation_disposition == CREATE_NEW ||
                              creation_disposition == CREATE_ALWAYS ||
                              creation_disposition == OPEN_ALWAYS);

    const std::string resolved = Win32Vfs::Instance().ResolvePath(file_name, create_mode);
    std::error_code ec;
    const bool exists = fs::exists(resolved, ec);

    if (creation_disposition == OPEN_EXISTING && !exists) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (creation_disposition == TRUNCATE_EXISTING && !exists) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (creation_disposition == CREATE_NEW && exists) {
        SetLastError(ERROR_FILE_EXISTS);
        return INVALID_HANDLE_VALUE;
    }

    const char* mode = "rb";
    if (creation_disposition == CREATE_ALWAYS || creation_disposition == CREATE_NEW || creation_disposition == TRUNCATE_EXISTING) {
        mode = want_read ? "w+b" : "wb";
    } else if (creation_disposition == OPEN_ALWAYS) {
        mode = exists ? (want_write ? "r+b" : "rb") : (want_read ? "w+b" : "wb");
    } else { // OPEN_EXISTING
        mode = want_write ? "r+b" : "rb";
    }

    if (create_mode) {
        fs::path parent = fs::path(resolved).parent_path();
        if (!parent.empty()) {
            fs::create_directories(parent, ec);
        }
    }

    if (mode[0] != 'r' || mode[1] == '+') BumpSizeGen(); // truncating or writable open
    std::FILE* fp = std::fopen(resolved.c_str(), mode);
    if (!fp) {
        SetLastError(MapErrnoToWin32(errno));
        return INVALID_HANDLE_VALUE;
    }
    if (!exists) {
        const fs::path rp(resolved);
        NoteDirChild(rp.parent_path().string(), rp.filename().string());
    }

    if (creation_disposition == OPEN_ALWAYS && exists) {
        SetLastError(ERROR_ALREADY_EXISTS);
    } else {
        SetLastError(ERROR_SUCCESS);
    }

    auto* handle = new FileHandle;
    handle->fp = fp;
    handle->readable = want_read;
    handle->writable = want_write;
    handle->overlapped = (flags_and_attributes & 0x40000000u) != 0; // FILE_FLAG_OVERLAPPED
    if (want_write) RegisterWriter(handle);
    struct stat fst{};
    if (::fstat(fileno(fp), &fst) == 0) handle->size = static_cast<int64_t>(fst.st_size);
    return static_cast<HANDLE>(handle);
}

namespace {
// Shared body of ReadFile / ReadFileAt. at < 0: read at the handle's position and advance it.
BOOL ReadFileImpl(HANDLE file, LPVOID buffer, DWORD bytes_to_read, LPDWORD bytes_read, int64_t at) {
    if (bytes_read) {
        *bytes_read = 0;
    }
    if (file == INVALID_HANDLE_VALUE || !file || (!buffer && bytes_to_read > 0)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }

    auto* handle = static_cast<FileHandle*>(file);
    if (!handle->fp) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }

    devconsole::ScopedTimer read_timer(devconsole::Timer::kFileRead);   // file.read.ms / file.read.mib
    size_t read_count = 0;
    if (!handle->writable) {
        // Read-only: memcpy from the mapping (or pread), no stdio buffer, no seek.
        const int64_t got = ReadOnlyAt(handle, buffer, bytes_to_read, at >= 0 ? at : handle->pos);
        if (got < 0) {
            SetLastError(MapErrnoToWin32(errno));
            return WIN32_FALSE;
        }
        read_count = static_cast<size_t>(got);
    } else if (at >= 0) {
        // Offset read on a writable handle: stdio at that offset, then put the position back.
        if (std::fseek(handle->fp, static_cast<long>(at), SEEK_SET) != 0) {
            SetLastError(MapErrnoToWin32(errno));
            return WIN32_FALSE;
        }
        read_count = std::fread(buffer, 1, bytes_to_read, handle->fp);
        handle->last_op = 0;
        if (std::fseek(handle->fp, static_cast<long>(handle->pos), SEEK_SET) != 0) {
            SetLastError(MapErrnoToWin32(errno));
            return WIN32_FALSE;
        }
    } else {
        if (!SyncDirection(handle, 1)) {
            SetLastError(MapErrnoToWin32(errno));
            return WIN32_FALSE;
        }
        read_count = std::fread(buffer, 1, bytes_to_read, handle->fp);
    }
    read_timer.AddBytes(read_count);
    if (at < 0) handle->pos += static_cast<int64_t>(read_count);
    if (bytes_read) {
        *bytes_read = static_cast<DWORD>(read_count);
    }
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}
} // namespace

BOOL ReadFile(
    HANDLE file,
    LPVOID buffer,
    DWORD bytes_to_read,
    LPDWORD bytes_read,
    LPVOID /*overlapped*/) {
    return ReadFileImpl(file, buffer, bytes_to_read, bytes_read, -1);
}

BOOL ReadFileAt(HANDLE file, LPVOID buffer, DWORD bytes_to_read, LPDWORD bytes_read, uint64_t offset) {
    return ReadFileImpl(file, buffer, bytes_to_read, bytes_read, static_cast<int64_t>(offset));
}

bool IsOverlappedHandle(HANDLE file) {
    if (file == INVALID_HANDLE_VALUE || !file) return false;
    const auto* handle = static_cast<const FileHandle*>(file);
    return handle->fp && handle->overlapped && !handle->is_mapping;
}

BOOL WriteFile(
    HANDLE file,
    LPCVOID buffer,
    DWORD bytes_to_write,
    LPDWORD bytes_written,
    LPVOID /*overlapped*/) {
    if (bytes_written) {
        *bytes_written = 0;
    }
    if (file == INVALID_HANDLE_VALUE || !file || (!buffer && bytes_to_write > 0)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }

    auto* handle = static_cast<FileHandle*>(file);
    if (!handle->fp || !handle->writable) {
        SetLastError(ERROR_ACCESS_DENIED);
        return WIN32_FALSE;
    }

    if (!SyncDirection(handle, 2)) {
        SetLastError(MapErrnoToWin32(errno));
        return WIN32_FALSE;
    }
    const size_t written = std::fwrite(buffer, 1, bytes_to_write, handle->fp);
    handle->pos += static_cast<int64_t>(written);
    handle->size = std::max(handle->size, handle->pos);
    handle->dirty = true;
    BumpSizeGen(); // any write: a reader on the same file flushes and looks again
    if (bytes_written) {
        *bytes_written = static_cast<DWORD>(written);
    }
    if (written != bytes_to_write) {
        SetLastError(MapErrnoToWin32(errno));
        return WIN32_FALSE;
    }

    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

DWORD SetFilePointer(
    HANDLE file,
    LONG distance_to_move,
    PLONG distance_to_move_high,
    DWORD move_method) {
    if (file == INVALID_HANDLE_VALUE || !file) {
        SetLastError(ERROR_INVALID_HANDLE);
        return INVALID_SET_FILE_POINTER;
    }

    auto* handle = static_cast<FileHandle*>(file);
    if (!handle->fp) {
        SetLastError(ERROR_INVALID_HANDLE);
        return INVALID_SET_FILE_POINTER;
    }

    int64_t offset = static_cast<int64_t>(distance_to_move);
    if (distance_to_move_high) {
        offset = static_cast<int64_t>((static_cast<uint64_t>(static_cast<uint32_t>(*distance_to_move_high)) << 32) |
                                      static_cast<uint32_t>(distance_to_move));
    }

    int64_t target = 0;
    if (move_method == FILE_END && !handle->writable) {
        // Read-only: reads never use stdio's position, so the size is just an fstat.
        struct stat fst{};
        if (::fstat(fileno(handle->fp), &fst) != 0) {
            SetLastError(MapErrnoToWin32(errno));
            return INVALID_SET_FILE_POINTER;
        }
        target = static_cast<int64_t>(fst.st_size) + offset;
    } else if (move_method == FILE_END) {
        // The size may have moved under another handle: ask the file for it (rare path).
        if (std::fseek(handle->fp, 0, SEEK_END) != 0) {
            SetLastError(MapErrnoToWin32(errno));
            return INVALID_SET_FILE_POINTER;
        }
        const long end = std::ftell(handle->fp);
        if (end < 0) {
            SetLastError(MapErrnoToWin32(errno));
            return INVALID_SET_FILE_POINTER;
        }
        handle->pos = end;
        handle->size = end;
        handle->last_op = 0;
        target = end + offset;
    } else if (move_method == FILE_CURRENT) {
        target = handle->pos + offset;
    } else {
        target = offset;
    }
    if (target < 0) {
        SetLastError(131); // ERROR_NEGATIVE_SEEK
        return INVALID_SET_FILE_POINTER;
    }
    // Same place (FILE_CURRENT, 0 and rewinds to where we already are): no syscall at all.
    if (target != handle->pos && !handle->writable) {
        handle->pos = target; // read-only: the position is ours alone (no stdio seek)
    } else if (target != handle->pos) {
        if (std::fseek(handle->fp, static_cast<long>(target), SEEK_SET) != 0) {
            SetLastError(MapErrnoToWin32(errno));
            return INVALID_SET_FILE_POINTER;
        }
        handle->pos = target;
        handle->last_op = 0;
    }

    if (distance_to_move_high) {
        *distance_to_move_high = static_cast<LONG>(static_cast<uint64_t>(handle->pos) >> 32);
    }
    SetLastError(ERROR_SUCCESS);
    return static_cast<DWORD>(handle->pos & 0xFFFFFFFFu);
}

DWORD GetFileSize(HANDLE file, LPDWORD file_size_high) {
    if (file == INVALID_HANDLE_VALUE || !file) {
        SetLastError(ERROR_INVALID_HANDLE);
        return INVALID_FILE_SIZE;
    }
    auto* handle = static_cast<FileHandle*>(file);
    if (!handle->fp) {
        SetLastError(ERROR_INVALID_HANDLE);
        return INVALID_FILE_SIZE;
    }

    // A writable handle owns its size (kept on every write/truncate); a read-only one asks the
    // file, which another handle may have grown. Neither disturbs the stdio buffer or position.
    int64_t size = handle->size;
    if (!handle->writable) {
        struct stat fst{};
        size = ::fstat(fileno(handle->fp), &fst) == 0 ? static_cast<int64_t>(fst.st_size) : -1;
    }

    if (size < 0) {
        SetLastError(MapErrnoToWin32(errno));
        return INVALID_FILE_SIZE;
    }

    if (file_size_high) {
        *file_size_high = static_cast<DWORD>(static_cast<uint64_t>(size) >> 32);
    }
    SetLastError(ERROR_SUCCESS);
    return static_cast<DWORD>(size & 0xFFFFFFFFu);
}

DWORD GetFileAttributesA(LPCSTR file_name) {
    if (!file_name || file_name[0] == '\0') {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_FILE_ATTRIBUTES;
    }
    const std::string resolved = Win32Vfs::Instance().ResolvePath(file_name, false);
    std::error_code ec;
    if (!fs::exists(resolved, ec)) {
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_FILE_ATTRIBUTES;
    }
    SetLastError(ERROR_SUCCESS);
    return fs::is_directory(resolved, ec) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}

// The Sims 2 copies each product's shipped TSData\Res\UserData (Neighborhoods N001..N003,
// SC4Terrains, ...) into Documents with CreateDirectoryA + CopyFileA (both imported by
// Sims2EP9.exe) and then marks copiedShippedDataToUserDataFolder in userProps.xml. With
// always-TRUE stubs it marked every product as copied (262143) and the folder stayed empty.
BOOL CreateDirectoryA(LPCSTR path_name, LPVOID /*security_attributes*/) {
    if (!path_name || path_name[0] == '\0') {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    std::string resolved = Win32Vfs::Instance().ResolvePath(path_name, true);
    while (resolved.size() > 1 && resolved.back() == '/') resolved.pop_back();
    std::error_code ec;
    if (fs::exists(resolved, ec)) {
        SetLastError(ERROR_ALREADY_EXISTS);
        return WIN32_FALSE;
    }
    const fs::path parent = fs::path(resolved).parent_path();
    if (!parent.empty() && !fs::is_directory(parent, ec)) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    if (!fs::create_directory(resolved, ec)) {
        SetLastError(ec ? MapErrnoToWin32(ec.value()) : ERROR_ALREADY_EXISTS);
        return WIN32_FALSE;
    }
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

BOOL CopyFileA(LPCSTR existing_file_name, LPCSTR new_file_name, BOOL fail_if_exists) {
    if (!existing_file_name || !new_file_name || !existing_file_name[0] || !new_file_name[0]) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WIN32_FALSE;
    }
    const std::string src = Win32Vfs::Instance().ResolvePath(existing_file_name, false);
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) {
        SetLastError(fs::exists(src, ec) ? ERROR_ACCESS_DENIED : ERROR_FILE_NOT_FOUND);
        return WIN32_FALSE;
    }
    const std::string dst = Win32Vfs::Instance().ResolvePath(new_file_name, true);
    if (fs::exists(dst, ec)) {
        if (fail_if_exists) {
            SetLastError(ERROR_FILE_EXISTS);
            return WIN32_FALSE;
        }
        if (fs::is_directory(dst, ec)) {
            SetLastError(ERROR_ACCESS_DENIED);
            return WIN32_FALSE;
        }
    }
    if (!fs::is_directory(fs::path(dst).parent_path(), ec)) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    if (CloneFileAtomic(src, dst)) {
        SetLastError(ERROR_SUCCESS);
        return WIN32_TRUE;
    }
    std::ifstream in(src, std::ios::binary);
    if (!in) {
        SetLastError(ERROR_ACCESS_DENIED);
        return WIN32_FALSE;
    }
    std::ostringstream data;
    data << in.rdbuf();
    if (!WriteFileAtomic(dst, data.str())) {
        SetLastError(ERROR_ACCESS_DENIED);
        return WIN32_FALSE;
    }
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

// The Sims 2 saves through TempDBSegmentPackedFile_*.tmp files that it later deletes or renames
// over the real package (DeleteFileA / MoveFileExA, imported by Sims2EP9.exe). With always-TRUE
// stubs the .tmp files piled up in Documents and the package was never replaced.
BOOL DeleteFileA(LPCSTR file_name) {
    if (!file_name || file_name[0] == '\0') {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    const std::string resolved = ResolveForMutation(file_name);
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(resolved, ec);
    if (!fs::exists(st)) {
        SetLastError(ParentIsDirectory(resolved) ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    if (fs::is_directory(st)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return WIN32_FALSE;
    }
    if (::unlink(resolved.c_str()) != 0) {
        SetLastError(MapErrnoToWin32(errno));
        return WIN32_FALSE;
    }
    ForgetCachedPath(resolved);
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

BOOL MoveFileExA(LPCSTR existing_file_name, LPCSTR new_file_name, DWORD flags) {
    if (!existing_file_name || existing_file_name[0] == '\0') {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    if (flags & MOVEFILE_DELAY_UNTIL_REBOOT) {
        // Needs a PendingFileRenameOperations entry in HKLM; no reboot happens here.
        SetLastError(ERROR_ACCESS_DENIED);
        return WIN32_FALSE;
    }
    if (!new_file_name || new_file_name[0] == '\0') {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WIN32_FALSE;
    }
    const std::string src = ResolveForMutation(existing_file_name);
    std::error_code ec;
    const fs::file_status src_st = fs::symlink_status(src, ec);
    if (!fs::exists(src_st)) {
        SetLastError(ParentIsDirectory(src) ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    const std::string dst = ResolveForMutation(new_file_name);
    if (!ParentIsDirectory(dst)) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    const fs::file_status dst_st = fs::symlink_status(dst, ec);
    // A rename that only changes case resolves both names to the same file: allowed, like NTFS.
    const bool same_file = fs::exists(dst_st) && fs::equivalent(src, dst, ec);
    if (fs::exists(dst_st) && !same_file) {
        if (!(flags & MOVEFILE_REPLACE_EXISTING)) {
            SetLastError(ERROR_ALREADY_EXISTS);
            return WIN32_FALSE;
        }
        if (fs::is_directory(dst_st)) { // Windows never replaces a directory
            SetLastError(ERROR_ACCESS_DENIED);
            return WIN32_FALSE;
        }
    }
    if (::rename(src.c_str(), dst.c_str()) != 0) {
        const int err = errno;
        if (err != EXDEV || fs::is_directory(src_st)) {
            SetLastError(err == EXDEV ? ERROR_ACCESS_DENIED : MapErrnoToWin32(err));
            return WIN32_FALSE;
        }
        // Different volume: copy atomically onto the target, then drop the source.
        std::ifstream in(src, std::ios::binary);
        std::ostringstream data;
        data << in.rdbuf();
        if (!in.good() && !in.eof()) {
            SetLastError(ERROR_ACCESS_DENIED);
            return WIN32_FALSE;
        }
        in.close();
        if (!WriteFileAtomic(dst, data.str())) {
            SetLastError(ERROR_ACCESS_DENIED);
            return WIN32_FALSE;
        }
        ::unlink(src.c_str());
    }
    if (flags & MOVEFILE_WRITE_THROUGH) FsyncDirectory(fs::path(dst).parent_path());
    ForgetCachedPath(src);
    ForgetCachedPath(dst);
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

BOOL RemoveDirectoryA(LPCSTR path_name) {
    if (!path_name || path_name[0] == '\0') {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    const std::string resolved = ResolveForMutation(path_name);
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(resolved, ec);
    if (!fs::exists(st)) {
        SetLastError(ParentIsDirectory(resolved) ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND);
        return WIN32_FALSE;
    }
    if (!fs::is_directory(st)) {
        SetLastError(ERROR_DIRECTORY);
        return WIN32_FALSE;
    }
    if (::rmdir(resolved.c_str()) != 0) {
        const int err = errno;
        SetLastError((err == ENOTEMPTY || err == EEXIST) ? ERROR_DIR_NOT_EMPTY : MapErrnoToWin32(err));
        return WIN32_FALSE;
    }
    ForgetCachedPath(resolved);
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

BOOL SetEndOfFile(HANDLE file) {
    if (file == INVALID_HANDLE_VALUE || !file) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }
    auto* handle = static_cast<FileHandle*>(file);
    if (!handle->fp) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }
    if (!handle->writable) {
        SetLastError(ERROR_ACCESS_DENIED);
        return WIN32_FALSE;
    }
    // The file already ends here (the save loop's usual case): nothing to cut, no flush, no syscall.
    if (handle->size == handle->pos) {
        SetLastError(ERROR_SUCCESS);
        return WIN32_TRUE;
    }
    // Buffered writes first, or the cut would land before data stdio still holds.
    if (std::fflush(handle->fp) != 0) {
        SetLastError(MapErrnoToWin32(errno));
        return WIN32_FALSE;
    }
    if (::ftruncate(fileno(handle->fp), static_cast<off_t>(handle->pos)) != 0) {
        SetLastError(MapErrnoToWin32(errno));
        return WIN32_FALSE;
    }
    handle->size = handle->pos;
    BumpSizeGen();
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

BOOL CloseHandle(HANDLE object) {
    if (object == INVALID_HANDLE_VALUE || !object) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }
    auto* handle = static_cast<FileHandle*>(object);
    if (handle->fp) {
        if (handle->writable) UnregisterWriter(handle);
        std::fclose(handle->fp);
        handle->fp = nullptr;
    }
    if (handle->map_fd >= 0) ::close(handle->map_fd);
    DropReadMap(handle);
    delete handle;
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

// ---- Handle-level queries: GetFileType, FlushFileBuffers, file times (shims-k1) ----
namespace {
constexpr int64_t kFileTimeUnixEpoch = 116444736000000000ll; // 1970-01-01 as FILETIME (100 ns since 1601)

// The FileHandle behind a host HANDLE when it is an open disk file (not a mapping object).
FileHandle* AsDiskFile(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return nullptr;
    auto* f = static_cast<FileHandle*>(h);
    return (f->fp && !f->is_mapping) ? f : nullptr;
}

uint64_t TimespecToFileTime(const timespec& ts) {
    return static_cast<uint64_t>(kFileTimeUnixEpoch + static_cast<int64_t>(ts.tv_sec) * 10000000ll + ts.tv_nsec / 100);
}

timespec FileTimeToTimespec(uint64_t ft) {
    const int64_t ticks = static_cast<int64_t>(ft) - kFileTimeUnixEpoch; // 100 ns since 1970, may be negative
    int64_t sec = ticks / 10000000ll;
    int64_t rem = ticks % 10000000ll;
    if (rem < 0) { rem += 10000000ll; --sec; }
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(sec);
    ts.tv_nsec = static_cast<long>(rem * 100);
    return ts;
}
} // namespace

DWORD GetFileTypeHost(HANDLE file) {
    return AsDiskFile(file) ? 1u /* FILE_TYPE_DISK */ : 0u /* FILE_TYPE_UNKNOWN */;
}

BOOL FlushFileBuffersHost(HANDLE file) {
    FileHandle* f = AsDiskFile(file);
    if (!f) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }
    if (!f->writable) { // Windows needs GENERIC_WRITE on the handle
        SetLastError(ERROR_ACCESS_DENIED);
        return WIN32_FALSE;
    }
    if (std::fflush(f->fp) != 0 || ::fsync(fileno(f->fp)) != 0) {
        SetLastError(MapErrnoToWin32(errno));
        return WIN32_FALSE;
    }
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

bool QueryFileInfoHost(HANDLE file, HostFileInfo* out) {
    FileHandle* f = AsDiskFile(file);
    if (!f) {
        SetLastError(ERROR_INVALID_HANDLE);
        return false;
    }
    std::fflush(f->fp); // size and mtime must include what stdio still buffers
    struct stat st{};
    if (::fstat(fileno(f->fp), &st) != 0) {
        SetLastError(MapErrnoToWin32(errno));
        return false;
    }
    if (out) {
        out->is_directory = S_ISDIR(st.st_mode);
        out->read_only = (st.st_mode & S_IWUSR) == 0;
        out->creation_time = TimespecToFileTime(st.st_birthtimespec);
        out->access_time = TimespecToFileTime(st.st_atimespec);
        out->write_time = TimespecToFileTime(st.st_mtimespec);
        out->size = static_cast<uint64_t>(st.st_size);
        out->links = static_cast<uint32_t>(st.st_nlink);
        out->volume_serial = static_cast<uint32_t>(st.st_dev);
        out->file_index = static_cast<uint64_t>(st.st_ino);
    }
    SetLastError(ERROR_SUCCESS);
    return true;
}

BOOL SetFileTimeHost(HANDLE file, const uint64_t* creation, const uint64_t* access, const uint64_t* write) {
    FileHandle* f = AsDiskFile(file);
    if (!f) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }
    if (!f->writable) { // FILE_WRITE_ATTRIBUTES comes with GENERIC_WRITE
        SetLastError(ERROR_ACCESS_DENIED);
        return WIN32_FALSE;
    }
    // Buffered data first: stdio would otherwise write it at close and move the mtime again.
    if (std::fflush(f->fp) != 0) {
        SetLastError(MapErrnoToWin32(errno));
        return WIN32_FALSE;
    }
    const int fd = fileno(f->fp);
    // 0xFFFFFFFFFFFFFFFF = "leave this one" (the Win32 convention for a suspended update).
    auto used = [](const uint64_t* v) { return v && *v != ~0ull; };
    if (used(creation)) { // birth time: only setattrlist can set it
        struct attrlist al{};
        al.bitmapcount = ATTR_BIT_MAP_COUNT;
        al.commonattr = ATTR_CMN_CRTIME;
        timespec ts = FileTimeToTimespec(*creation);
        if (::fsetattrlist(fd, &al, &ts, sizeof(ts), 0) != 0) {
            SetLastError(MapErrnoToWin32(errno));
            return WIN32_FALSE;
        }
    }
    if (used(access) || used(write)) {
        timespec times[2];
        times[0].tv_sec = 0; times[0].tv_nsec = UTIME_OMIT; // atime
        times[1].tv_sec = 0; times[1].tv_nsec = UTIME_OMIT; // mtime
        if (used(access)) times[0] = FileTimeToTimespec(*access);
        if (used(write)) times[1] = FileTimeToTimespec(*write);
        if (::futimens(fd, times) != 0) {
            SetLastError(MapErrnoToWin32(errno));
            return WIN32_FALSE;
        }
    }
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
}

HANDLE CreateFileMappingHost(HANDLE file, DWORD protect, uint64_t max_size) {
    const bool writable_map = protect == PAGE_READWRITE;
    if (protect != PAGE_READONLY && protect != PAGE_READWRITE && protect != PAGE_WRITECOPY) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    auto* m = new FileHandle;
    m->is_mapping = true;
    m->map_protect = protect;
    if (file == INVALID_HANDLE_VALUE) {
        if (max_size == 0) {
            delete m;
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        m->map_size = max_size;
        SetLastError(ERROR_SUCCESS);
        return static_cast<HANDLE>(m);
    }
    auto* f = file ? static_cast<FileHandle*>(file) : nullptr;
    if (!f || !f->fp || f->is_mapping) {
        delete m;
        SetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    if (writable_map && !f->writable) {
        delete m;
        SetLastError(ERROR_ACCESS_DENIED);
        return nullptr;
    }
    // The mapping sees what stdio still buffers.
    std::fflush(f->fp);
    uint64_t size = static_cast<uint64_t>(f->size);
    struct stat st{};
    if (::fstat(fileno(f->fp), &st) == 0) size = static_cast<uint64_t>(st.st_size);
    if (max_size == 0) {
        if (size == 0) { // Windows: an empty file cannot be mapped whole
            delete m;
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        max_size = size;
    } else if (max_size > size) {
        if (!writable_map) { // read-only cannot grow the file
            delete m;
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        if (::ftruncate(fileno(f->fp), static_cast<off_t>(max_size)) != 0) { // grows it, as Windows does
            const int err = errno;
            delete m;
            SetLastError(MapErrnoToWin32(err));
            return nullptr;
        }
        f->size = std::max<int64_t>(f->size, static_cast<int64_t>(max_size));
    }
    m->map_fd = ::dup(fileno(f->fp));
    if (m->map_fd < 0) {
        const int err = errno;
        delete m;
        SetLastError(MapErrnoToWin32(err));
        return nullptr;
    }
    m->map_size = max_size;
    SetLastError(ERROR_SUCCESS);
    return static_cast<HANDLE>(m);
}

bool QueryFileMapping(HANDLE mapping, FileMappingInfo* out) {
    if (!mapping || mapping == INVALID_HANDLE_VALUE) return false;
    auto* m = static_cast<FileHandle*>(mapping);
    if (!m->is_mapping) return false;
    if (out) {
        out->size = m->map_size;
        out->protect = m->map_protect;
        out->anonymous = m->map_fd < 0;
    }
    return true;
}

int DupFileMappingFd(HANDLE mapping) {
    if (!mapping || mapping == INVALID_HANDLE_VALUE) return -1;
    auto* m = static_cast<FileHandle*>(mapping);
    return (m->is_mapping && m->map_fd >= 0) ? ::dup(m->map_fd) : -1;
}

namespace {
std::mutex g_handle_table_mutex;
std::unordered_map<uint32_t, HANDLE> g_guest_handles;
uint32_t g_next_guest_handle = 0x100u;
} // namespace

uint32_t RegisterGuestHandle(HANDLE host_handle) {
    if (host_handle == INVALID_HANDLE_VALUE || !host_handle) {
        return 0xFFFFFFFFu;
    }
    std::lock_guard<std::mutex> lock(g_handle_table_mutex);
    const uint32_t id = g_next_guest_handle;
    g_next_guest_handle += 4u;
    g_guest_handles[id] = host_handle;
    return id;
}

HANDLE LookupGuestHandle(uint32_t guest_handle) {
    std::lock_guard<std::mutex> lock(g_handle_table_mutex);
    auto it = g_guest_handles.find(guest_handle);
    if (it == g_guest_handles.end()) {
        return INVALID_HANDLE_VALUE;
    }
    return it->second;
}

BOOL CloseGuestHandle(uint32_t guest_handle) {
    HANDLE host = INVALID_HANDLE_VALUE;
    {
        std::lock_guard<std::mutex> lock(g_handle_table_mutex);
        auto it = g_guest_handles.find(guest_handle);
        if (it == g_guest_handles.end()) {
            SetLastError(ERROR_INVALID_HANDLE);
            return WIN32_FALSE;
        }
        host = it->second;
        g_guest_handles.erase(it);
    }
    return CloseHandle(host);
}

bool ApplyKeepDownloadedOnce(const std::vector<std::string>& folders, const std::string& marker_dir) {
    if (marker_dir.empty()) {
        return false;
    }
    std::error_code ec;
    const fs::path marker = fs::path(marker_dir) / "keep-downloaded-applied";
    if (fs::exists(marker, ec)) {
        return true;
    }
    bool all_ok = true;
#ifdef __APPLE__
    static constexpr const char* kPinAttribute = "com.apple.fileprovider.pinned#PX";
    for (const auto& folder : folders) {
        if (folder.empty()) {
            continue;
        }
        fs::create_directories(folder, ec);
        if (::setxattr(folder.c_str(), kPinAttribute, "1", 1, 0, 0) != 0) {
            std::fprintf(stderr, "[macky-core] no se pudo marcar \"%s\" como Mantener descargado (errno %d)\n",
                         folder.c_str(), errno);
            all_ok = false;
        }
    }
#else
    for (const auto& folder : folders) {
        if (!folder.empty()) {
            fs::create_directories(folder, ec);
        }
    }
#endif
    if (!all_ok) {
        return false;
    }
    fs::create_directories(marker_dir, ec);
    std::ofstream out(marker);
    if (out) {
        out << std::time(nullptr) << "\n";
    }
    return true;
}

GameSavePaths ConfigureGameSaveRoot(const std::string& game_name,
                                    const std::string& strip_prefix,
                                    const std::string& home_override) {
    std::string home = home_override;
    if (home.empty()) {
        if (const char* env_home = std::getenv("HOME")) {
            home = env_home;
        }
    }
    GameSavePaths paths;
    paths.docs_root = home + "/Documents/Games";
    paths.game_docs_dir = paths.docs_root + "/" + game_name;
    paths.app_support_dir = home + "/Library/Application Support/MackyGames/" + game_name;

    std::error_code ec;
    fs::create_directories(paths.app_support_dir, ec);
    ApplyKeepDownloadedOnce({paths.docs_root, paths.game_docs_dir}, paths.app_support_dir);

    auto& vfs = Win32Vfs::Instance();
    vfs.SetDocumentsRoot(paths.game_docs_dir);
    vfs.SetDocumentsStripPrefix(strip_prefix);
    return paths;
}

} // namespace macky
