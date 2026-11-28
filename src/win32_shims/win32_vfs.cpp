#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace macky {

namespace {

thread_local DWORD g_last_error = ERROR_SUCCESS;

std::mutex g_vfs_mutex;
std::unordered_map<std::string, std::string> g_path_cache;

struct FileHandle {
    std::FILE* fp = nullptr;
    bool readable = false;
    bool writable = false;
};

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
            for (const auto& entry : fs::directory_iterator(current, ec)) {
                const std::string name = entry.path().filename().string();
                if (ToLowerAscii(name) == target_lower) {
                    current = entry.path();
                    matched = true;
                    break;
                }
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
    default:
        return ERROR_INVALID_PARAMETER;
    }
}

} // namespace

Win32Vfs& Win32Vfs::Instance() {
    static Win32Vfs instance;
    return instance;
}

void Win32Vfs::SetGameRoot(const std::string& posix_path) {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    game_root_ = posix_path;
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
            if (is_new_game_dir || has_icloud_stub) {
                const std::string cmd = "/usr/bin/brctl download \"" + games_root.string() + "\" >/dev/null 2>&1 &";
                (void)std::system(cmd.c_str());
            }
        }
    }
}

void Win32Vfs::ClearCache() {
    std::lock_guard<std::mutex> lock(g_vfs_mutex);
    g_path_cache.clear();
}

std::string Win32Vfs::ResolvePath(const std::string& win_path, bool create_mode) {
    if (win_path.empty()) {
        return {};
    }

    std::string norm = NormalizeSlashes(win_path);
    std::lock_guard<std::mutex> lock(g_vfs_mutex);

    const std::string cache_key = ToLowerAscii(norm);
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
            g_path_cache[cache_key] = norm;
            return norm;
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
        if (rel_lower.rfind(docs_prefix, 0) == 0) {
            base_root = documents_root_;
            rel = rel.substr(docs_prefix.size());
        } else if (pos != std::string::npos) {
            base_root = documents_root_;
            rel = rel.substr(pos + std::string("/documents/").size());
        }
    }

    auto segments = SplitSegments(rel);
    std::string resolved = ResolveCaseInsensitiveSegments(base_root, segments, create_mode);

    std::error_code ec;
    if (fs::exists(resolved, ec)) {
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
    DWORD /*flags_and_attributes*/,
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

    std::FILE* fp = std::fopen(resolved.c_str(), mode);
    if (!fp) {
        SetLastError(MapErrnoToWin32(errno));
        return INVALID_HANDLE_VALUE;
    }

    if (creation_disposition == OPEN_ALWAYS && exists) {
        SetLastError(ERROR_ALREADY_EXISTS);
    } else {
        SetLastError(ERROR_SUCCESS);
    }

    auto* handle = new FileHandle{fp, want_read, want_write};
    return static_cast<HANDLE>(handle);
}

BOOL ReadFile(
    HANDLE file,
    LPVOID buffer,
    DWORD bytes_to_read,
    LPDWORD bytes_read,
    LPVOID /*overlapped*/) {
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

    const size_t read_count = std::fread(buffer, 1, bytes_to_read, handle->fp);
    if (bytes_read) {
        *bytes_read = static_cast<DWORD>(read_count);
    }
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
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

    const size_t written = std::fwrite(buffer, 1, bytes_to_write, handle->fp);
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

    int origin = SEEK_SET;
    if (move_method == FILE_CURRENT) {
        origin = SEEK_CUR;
    } else if (move_method == FILE_END) {
        origin = SEEK_END;
    }

    int64_t offset = static_cast<int64_t>(distance_to_move);
    if (distance_to_move_high) {
        offset |= (static_cast<int64_t>(*distance_to_move_high) << 32);
    }

    if (std::fseek(handle->fp, static_cast<long>(offset), origin) != 0) {
        SetLastError(MapErrnoToWin32(errno));
        return INVALID_SET_FILE_POINTER;
    }

    const long pos = std::ftell(handle->fp);
    if (pos < 0) {
        SetLastError(MapErrnoToWin32(errno));
        return INVALID_SET_FILE_POINTER;
    }

    if (distance_to_move_high) {
        *distance_to_move_high = static_cast<LONG>(static_cast<uint64_t>(pos) >> 32);
    }
    SetLastError(ERROR_SUCCESS);
    return static_cast<DWORD>(pos & 0xFFFFFFFFu);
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

    const long current = std::ftell(handle->fp);
    std::fseek(handle->fp, 0, SEEK_END);
    const long size = std::ftell(handle->fp);
    std::fseek(handle->fp, current, SEEK_SET);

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

BOOL CloseHandle(HANDLE object) {
    if (object == INVALID_HANDLE_VALUE || !object) {
        SetLastError(ERROR_INVALID_HANDLE);
        return WIN32_FALSE;
    }
    auto* handle = static_cast<FileHandle*>(object);
    if (handle->fp) {
        std::fclose(handle->fp);
        handle->fp = nullptr;
    }
    delete handle;
    SetLastError(ERROR_SUCCESS);
    return WIN32_TRUE;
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

} // namespace macky
