#include "macky/win32_system.hpp"

#include <sys/sysctl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {

namespace {

uint64_t QueryPhysicalMemoryBytes() {
    uint64_t memsize = 0;
    size_t len = sizeof(memsize);
    if (::sysctlbyname("hw.memsize", &memsize, &len, nullptr, 0) == 0 && memsize > 0) {
        return memsize;
    }
    return kMax32BitReportedRamBytes;
}

uint64_t CapMemoryFor32Bit(uint64_t bytes) {
    return std::min(bytes, kMax32BitReportedRamBytes);
}

std::string ToLowerAscii(const std::string& input) {
    std::string out = input;
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string NormalizeSubKey(const std::string& raw) {
    std::string normalized;
    normalized.reserve(raw.size());
    bool prev_sep = true; // strips leading separators
    for (char ch : raw) {
        if (ch == '\\' || ch == '/') {
            if (!prev_sep) {
                normalized.push_back('\\');
                prev_sep = true;
            }
        } else {
            normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            prev_sep = false;
        }
    }
    if (!normalized.empty() && normalized.back() == '\\') {
        normalized.pop_back();
    }
    return normalized;
}

std::string JoinSubKey(const std::string& base, const std::string& sub) {
    std::string norm_sub = NormalizeSubKey(sub);
    if (base.empty()) {
        return norm_sub;
    }
    if (norm_sub.empty()) {
        return base;
    }
    return base + "\\" + norm_sub;
}

struct RegistryValue {
    DWORD type = REG_NONE;
    std::vector<BYTE> data;
};

struct RegistryKeyData {
    std::unordered_map<std::string, RegistryValue> values;
};

struct OpenKeyHandle {
    std::string full_path;
};

struct RegistryStore {
    std::mutex mutex;
    std::unordered_map<std::string, RegistryKeyData> keys;
    std::unordered_map<HKEY, std::unique_ptr<OpenKeyHandle>> open_handles;
    uintptr_t next_handle_id = 0x1000;
    std::string hkcu_path;   // empty = no persistence
    bool hkcu_dirty = false;

    RegistryStore() {
        EnsureRootKeys();
    }

    void EnsureRootKeys() {
        keys.try_emplace("hklm");
        keys.try_emplace("hkcu");
        keys.try_emplace("hkcr");
        keys.try_emplace("hku");
    }

    bool ResolveRootPrefix(HKEY hKey, std::string& out_prefix) const {
        if (hKey == HKEY_LOCAL_MACHINE) {
            out_prefix = "hklm";
            return true;
        }
        if (hKey == HKEY_CURRENT_USER) {
            out_prefix = "hkcu";
            return true;
        }
        if (hKey == HKEY_CLASSES_ROOT) {
            out_prefix = "hkcr";
            return true;
        }
        if (hKey == HKEY_USERS) {
            out_prefix = "hku";
            return true;
        }
        auto it = open_handles.find(hKey);
        if (it != open_handles.end()) {
            out_prefix = it->second->full_path;
            return true;
        }
        return false;
    }

    HKEY AllocateHandle(const std::string& full_path) {
        auto handle_obj = std::make_unique<OpenKeyHandle>();
        handle_obj->full_path = full_path;
        HKEY raw = reinterpret_cast<HKEY>(next_handle_id++);
        open_handles.emplace(raw, std::move(handle_obj));
        return raw;
    }

    static bool IsPredefinedKey(HKEY hKey) {
        return hKey == HKEY_LOCAL_MACHINE ||
               hKey == HKEY_CURRENT_USER ||
               hKey == HKEY_CLASSES_ROOT ||
               hKey == HKEY_USERS;
    }
};

RegistryStore& GetStore() {
    static RegistryStore store;
    return store;
}

std::string EscapeJsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char ch : s) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(ch); break;
        }
    }
    return out;
}

std::string EncodeHex(const std::vector<BYTE>& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (BYTE b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

bool DecodeHex(const std::string& hex, std::vector<BYTE>& out) {
    if (hex.size() % 2 != 0) {
        return false;
    }
    out.clear();
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nibble(hex[i]);
        int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out.push_back(static_cast<BYTE>((hi << 4) | lo));
    }
    return true;
}

bool ParseJsonStringField(const std::string& line, const std::string& field, std::string& out_value) {
    const std::string needle = "\"" + field + "\":\"";
    size_t pos = line.find(needle);
    if (pos == std::string::npos) {
        return false;
    }
    pos += needle.size();
    std::string result;
    while (pos < line.size()) {
        char ch = line[pos++];
        if (ch == '"') {
            out_value = std::move(result);
            return true;
        }
        if (ch == '\\' && pos < line.size()) {
            char esc = line[pos++];
            switch (esc) {
                case '"': result.push_back('"'); break;
                case '\\': result.push_back('\\'); break;
                case 'n': result.push_back('\n'); break;
                case 'r': result.push_back('\r'); break;
                case 't': result.push_back('\t'); break;
                default: result.push_back(esc); break;
            }
        } else {
            result.push_back(ch);
        }
    }
    return false;
}

bool ParseJsonDwordField(const std::string& line, const std::string& field, DWORD& out_value) {
    const std::string needle = "\"" + field + "\":";
    size_t pos = line.find(needle);
    if (pos == std::string::npos) {
        return false;
    }
    pos += needle.size();
    while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) {
        ++pos;
    }
    if (pos >= line.size() || !std::isdigit(static_cast<unsigned char>(line[pos]))) {
        return false;
    }
    uint64_t val = 0;
    while (pos < line.size() && std::isdigit(static_cast<unsigned char>(line[pos]))) {
        val = val * 10 + static_cast<uint64_t>(line[pos] - '0');
        ++pos;
    }
    out_value = static_cast<DWORD>(val);
    return true;
}

// Width in the high half, height in the low half: one atomic word so readers never see a
// width from one Set call and a height from another.
std::atomic<uint64_t> g_host_display_size{
    (static_cast<uint64_t>(kDefaultDesktopWidth) << 32) | kDefaultDesktopHeight};

} // namespace

namespace {
std::atomic<uint32_t> g_guest_lcid{kDefaultGuestLcid};
}  // namespace

void SetGuestLcid(uint32_t lcid) { g_guest_lcid.store(lcid ? lcid : kDefaultGuestLcid, std::memory_order_relaxed); }
uint32_t GetGuestLcid() { return g_guest_lcid.load(std::memory_order_relaxed); }

void SetHostPrimaryDisplaySize(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) {
        width = kDefaultDesktopWidth;
        height = kDefaultDesktopHeight;
    }
    g_host_display_size.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_relaxed);
}

void GetHostPrimaryDisplaySize(uint32_t& width, uint32_t& height) {
    const uint64_t v = g_host_display_size.load(std::memory_order_relaxed);
    width = static_cast<uint32_t>(v >> 32);
    height = static_cast<uint32_t>(v);
}

void GlobalMemoryStatus(MEMORYSTATUS* lpBuffer) {
    if (lpBuffer == nullptr) {
        return;
    }
    const uint64_t total_phys = CapMemoryFor32Bit(QueryPhysicalMemoryBytes());
    const uint64_t avail_phys = total_phys > (256ull * 1024ull * 1024ull)
        ? total_phys - (256ull * 1024ull * 1024ull)
        : total_phys / 2;
    const uint64_t total_virtual = kMax32BitReportedRamBytes;
    const uint64_t avail_virtual = total_virtual - (128ull * 1024ull * 1024ull);

    lpBuffer->dwLength = sizeof(MEMORYSTATUS);
    lpBuffer->dwMemoryLoad = 25;
    lpBuffer->dwTotalPhys = static_cast<SIZE_T>(total_phys);
    lpBuffer->dwAvailPhys = static_cast<SIZE_T>(avail_phys);
    lpBuffer->dwTotalPageFile = static_cast<SIZE_T>(total_phys);
    lpBuffer->dwAvailPageFile = static_cast<SIZE_T>(avail_phys);
    lpBuffer->dwTotalVirtual = static_cast<SIZE_T>(total_virtual);
    lpBuffer->dwAvailVirtual = static_cast<SIZE_T>(avail_virtual);
}

BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX* lpBuffer) {
    if (lpBuffer == nullptr || lpBuffer->dwLength < sizeof(MEMORYSTATUSEX)) {
        return WIN32_FALSE;
    }
    const uint64_t total_phys = CapMemoryFor32Bit(QueryPhysicalMemoryBytes());
    const uint64_t avail_phys = total_phys > (256ull * 1024ull * 1024ull)
        ? total_phys - (256ull * 1024ull * 1024ull)
        : total_phys / 2;
    const uint64_t total_virtual = kMax32BitReportedRamBytes;
    const uint64_t avail_virtual = total_virtual - (128ull * 1024ull * 1024ull);

    lpBuffer->dwMemoryLoad = 25;
    lpBuffer->ullTotalPhys = total_phys;
    lpBuffer->ullAvailPhys = avail_phys;
    lpBuffer->ullTotalPageFile = total_phys;
    lpBuffer->ullAvailPageFile = avail_phys;
    lpBuffer->ullTotalVirtual = total_virtual;
    lpBuffer->ullAvailVirtual = avail_virtual;
    lpBuffer->ullAvailExtendedVirtual = 0;
    return WIN32_TRUE;
}

Win32Registry& Win32Registry::Instance() {
    static Win32Registry instance;
    return instance;
}

void Win32Registry::Clear() {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    store.keys.clear();
    store.open_handles.clear();
    store.EnsureRootKeys();
}

namespace {
bool IsHkcuPath(const std::string& key_path) {
    return key_path == "hkcu" || key_path.rfind("hkcu\\", 0) == 0;
}

// Writes the keys (all, or only HKCU when hkcu_only) to posix_path via a temp file + rename.
// Caller holds store.mutex.
bool SaveLocked(RegistryStore& store, const std::string& posix_path, bool hkcu_only) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path target(posix_path);
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
        if (ec) {
            return false;
        }
    }

    const fs::path tmp_path(posix_path + ".tmp");
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }

        out << "[\n";
        bool first = true;
        for (const auto& [key_path, key_data] : store.keys) {
            if (hkcu_only && !IsHkcuPath(key_path)) {
                continue;
            }
            if (key_data.values.empty()) {
                if (!first) {
                    out << ",\n";
                }
                first = false;
                out << "  {\"key\":\"" << EscapeJsonString(key_path) << "\"}";
                continue;
            }
            for (const auto& [val_name, val] : key_data.values) {
                if (!first) {
                    out << ",\n";
                }
                first = false;
                out << "  {\"key\":\"" << EscapeJsonString(key_path)
                    << "\",\"name\":\"" << EscapeJsonString(val_name)
                    << "\",\"type\":" << val.type
                    << ",\"hex\":\"" << EncodeHex(val.data) << "\"}";
            }
        }
        out << "\n]\n";
        out.flush();
        if (!out.good()) {
            return false;
        }
    }

    fs::rename(tmp_path, target, ec);
    return !ec;
}

// Reads the file into the store. hkcu_only: keep only HKCU entries and do not clear the rest.
// Caller holds store.mutex.
bool LoadLocked(RegistryStore& store, const std::string& posix_path, bool hkcu_only) {
    std::ifstream in(posix_path, std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    if (!hkcu_only) {
        store.keys.clear();
        store.EnsureRootKeys();
    }

    std::string line;
    while (std::getline(in, line)) {
        std::string key_path;
        if (!ParseJsonStringField(line, "key", key_path)) {
            continue;
        }
        key_path = ToLowerAscii(key_path);
        if (hkcu_only && !IsHkcuPath(key_path)) {
            continue;
        }
        RegistryKeyData& key_data = store.keys[key_path];

        std::string val_name;
        DWORD val_type = REG_NONE;
        std::string hex;
        if (ParseJsonStringField(line, "name", val_name) &&
            ParseJsonDwordField(line, "type", val_type) &&
            ParseJsonStringField(line, "hex", hex)) {
            RegistryValue val;
            val.type = val_type;
            if (DecodeHex(hex, val.data)) {
                key_data.values[ToLowerAscii(val_name)] = std::move(val);
            }
        }
    }
    return true;
}

// Persists HKCU if something changed. Caller holds store.mutex.
void FlushHkcuLocked(RegistryStore& store) {
    if (store.hkcu_path.empty() || !store.hkcu_dirty) {
        return;
    }
    if (SaveLocked(store, store.hkcu_path, true)) {
        store.hkcu_dirty = false;
    }
}

// A guest write to HKCU is written through at once: the game may never close the key, quit
// through ExitProcess, or crash (SIGBUS) before any later flush point.
void MarkHkcuDirty(RegistryStore& store, const std::string& key_path, const char* value_name = nullptr) {
    if (!store.hkcu_path.empty() && IsHkcuPath(key_path)) {
        store.hkcu_dirty = true;
        std::fprintf(stderr, "[registry] HKCU write %s%s%s\n", key_path.c_str(), value_name ? "\\" : "",
                     value_name ? value_name : "");
        FlushHkcuLocked(store);
    }
}
} // namespace

bool Win32Registry::SaveToFile(const std::string& posix_path) const {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    return SaveLocked(store, posix_path, false);
}

bool Win32Registry::LoadFromFile(const std::string& posix_path) {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    return LoadLocked(store, posix_path, false);
}

bool Win32Registry::EnableHkcuPersistence(const std::string& posix_path) {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    store.hkcu_path = posix_path;
    store.hkcu_dirty = false;
    return posix_path.empty() ? false : LoadLocked(store, posix_path, true);
}

void Win32Registry::FlushHkcu() {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    FlushHkcuLocked(store);
}

LSTATUS RegOpenKeyExA(
    HKEY hKey,
    LPCSTR lpSubKey,
    DWORD ulOptions,
    REGSAM samDesired,
    PHKEY phkResult) {
    (void)ulOptions;
    (void)samDesired;

    if (phkResult == nullptr) {
        return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    }
    *phkResult = nullptr;

    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);

    std::string base_path;
    if (!store.ResolveRootPrefix(hKey, base_path)) {
        return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    }

    const std::string target_path = JoinSubKey(base_path, lpSubKey ? std::string(lpSubKey) : std::string());
    if (store.keys.find(target_path) == store.keys.end()) {
        return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    }

    *phkResult = store.AllocateHandle(target_path);
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS RegCreateKeyExA(
    HKEY hKey,
    LPCSTR lpSubKey,
    DWORD Reserved,
    LPCSTR lpClass,
    DWORD dwOptions,
    REGSAM samDesired,
    LPVOID lpSecurityAttributes,
    PHKEY phkResult,
    LPDWORD lpdwDisposition) {
    (void)Reserved;
    (void)lpClass;
    (void)dwOptions;
    (void)samDesired;
    (void)lpSecurityAttributes;

    if (phkResult == nullptr) {
        return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    }
    *phkResult = nullptr;

    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);

    std::string base_path;
    if (!store.ResolveRootPrefix(hKey, base_path)) {
        return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    }

    const std::string sub = lpSubKey ? NormalizeSubKey(lpSubKey) : std::string();
    const std::string target_path = JoinSubKey(base_path, sub);

    const bool existed = store.keys.find(target_path) != store.keys.end();

    // Ensure all intermediate subkeys exist
    if (!sub.empty()) {
        std::string current = base_path;
        size_t start = 0;
        while (start < sub.size()) {
            size_t sep = sub.find('\\', start);
            std::string segment = (sep == std::string::npos) ? sub.substr(start) : sub.substr(start, sep - start);
            current = JoinSubKey(current, segment);
            store.keys.try_emplace(current);
            if (sep == std::string::npos) {
                break;
            }
            start = sep + 1;
        }
    } else {
        store.keys.try_emplace(target_path);
    }

    if (!existed) {
        MarkHkcuDirty(store, target_path);
    }

    if (lpdwDisposition != nullptr) {
        *lpdwDisposition = existed ? REG_OPENED_EXISTING_KEY : REG_CREATED_NEW_KEY;
    }

    *phkResult = store.AllocateHandle(target_path);
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS RegQueryValueExA(
    HKEY hKey,
    LPCSTR lpValueName,
    LPDWORD lpReserved,
    LPDWORD lpType,
    LPBYTE lpData,
    LPDWORD lpcbData) {
    if (lpReserved != nullptr) {
        return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    }
    if (lpData != nullptr && lpcbData == nullptr) {
        return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    }

    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);

    std::string key_path;
    if (!store.ResolveRootPrefix(hKey, key_path)) {
        return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    }

    auto key_it = store.keys.find(key_path);
    if (key_it == store.keys.end()) {
        return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    }

    const std::string val_name = lpValueName ? ToLowerAscii(lpValueName) : std::string();
    auto val_it = key_it->second.values.find(val_name);
    if (val_it == key_it->second.values.end()) {
        return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    }

    const RegistryValue& val = val_it->second;
    if (lpType != nullptr) {
        *lpType = val.type;
    }

    const DWORD required_size = static_cast<DWORD>(val.data.size());
    if (lpcbData == nullptr) {
        return static_cast<LSTATUS>(ERROR_SUCCESS);
    }

    if (lpData == nullptr) {
        *lpcbData = required_size;
        return static_cast<LSTATUS>(ERROR_SUCCESS);
    }

    if (*lpcbData < required_size) {
        *lpcbData = required_size;
        return static_cast<LSTATUS>(ERROR_MORE_DATA);
    }

    if (required_size > 0) {
        std::memcpy(lpData, val.data.data(), required_size);
    }
    *lpcbData = required_size;
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS RegSetValueExA(
    HKEY hKey,
    LPCSTR lpValueName,
    DWORD Reserved,
    DWORD dwType,
    const BYTE* lpData,
    DWORD cbData) {
    (void)Reserved;

    if (cbData > 0 && lpData == nullptr) {
        return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    }

    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);

    std::string key_path;
    if (!store.ResolveRootPrefix(hKey, key_path)) {
        return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    }

    auto key_it = store.keys.find(key_path);
    if (key_it == store.keys.end()) {
        return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    }

    const std::string val_name = lpValueName ? ToLowerAscii(lpValueName) : std::string();
    RegistryValue val;
    val.type = dwType;
    if (cbData > 0) {
        val.data.assign(lpData, lpData + cbData);
    }
    key_it->second.values[val_name] = std::move(val);
    MarkHkcuDirty(store, key_path, val_name.c_str());
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS RegCloseKey(HKEY hKey) {
    if (hKey == nullptr) {
        return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    }
    if (RegistryStore::IsPredefinedKey(hKey)) {
        return static_cast<LSTATUS>(ERROR_SUCCESS);
    }

    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);

    auto it = store.open_handles.find(hKey);
    if (it == store.open_handles.end()) {
        return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    }
    store.open_handles.erase(it);
    FlushHkcuLocked(store);
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

} // namespace macky
