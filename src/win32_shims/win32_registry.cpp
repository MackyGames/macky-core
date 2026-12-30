// Emulated Windows registry shared by the x86 and x64 shims (see win32_registry.hpp).
//
// Moved here from win32_system.cpp (store, JSON persistence, RegOpen/Create/Query/Set/Close A) and
// extended with what x86_shims_win32_ui.cpp used to fake on its own: W conversion, RegEnumKeyEx,
// RegEnumValue, RegQueryInfoKey (stubs that answered ERROR_NO_MORE_ITEMS / zero), plus RegGetValue,
// the log of missing reads and the Windows 10 seed.

#include "macky/win32_registry.hpp"

#include "macky/dxgi/dxgi_device.hpp"

#include <sys/sysctl.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace macky {

namespace {

std::string ToLowerAscii(const std::string& input) {
    std::string out = input;
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

// Path segments of a subkey, case kept; empty segments ("\\a\\\\b\\") dropped.
std::vector<std::string> SplitSubKey(const std::string& raw) {
    std::vector<std::string> segs;
    std::string cur;
    for (char ch : raw) {
        if (ch == '\\' || ch == '/') {
            if (!cur.empty()) segs.push_back(std::move(cur));
            cur.clear();
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) segs.push_back(std::move(cur));
    return segs;
}

std::string Join(const std::string& base, const std::vector<std::string>& segs) {
    std::string out = base;
    for (const std::string& s : segs) {
        if (!out.empty()) out.push_back('\\');
        out += s;
    }
    return out;
}

struct RegistryValue {
    DWORD type = REG_NONE;
    std::vector<BYTE> data;
    std::string name; // as created
};

struct RegistryKeyData {
    std::unordered_map<std::string, RegistryValue> values; // lower-case name -> value
    std::string display;                                   // full path as created ("hklm\\SOFTWARE\\...")
};

struct OpenKeyHandle {
    std::string full_path;
};

struct RegistryStore {
    std::mutex mutex;
    std::unordered_map<std::string, RegistryKeyData> keys; // lower-case full path
    std::unordered_map<HKEY, std::unique_ptr<OpenKeyHandle>> open_handles;
    // Key handles are 0x1002, 0x1006, ... (2 mod 4): the x64 executor's kernel-object handles are
    // multiples of 4, so NtClose / CloseHandle tell a key handle from an object handle by value.
    uintptr_t next_handle_id = 0x1002;
    std::set<std::string> missing_seen;
    std::vector<std::string> missing;
    // Entries a clean Windows also lacks (lower-case, MissingReads format). A read of one is logged
    // once as "[registro] absent as on Windows: ..." and kept out of MissingReads(), so the dev
    // console's pending list shows only what the emulation really lacks. Survives Clear().
    std::set<std::string> expected_absent = {
        // D3DX9 debug switch (d3dx9_*.dll reads it to unmute its debug output); absent on a clean
        // Windows install, where the default (muted) applies.
        "hklm\\software\\microsoft\\direct3d [d3dxdonotmute]",
    };
    std::string hkcu_path;   // EnableHkcuPersistence; empty = no persistence
    bool hkcu_dirty = false;

    RegistryStore() { EnsureRootKeys(); }

    void EnsureRootKeys() {
        for (const char* r : {"hklm", "hkcu", "hkcr", "hku"}) keys[r].display = r;
    }

    bool ResolveRootPrefix(HKEY hKey, std::string& out_prefix) const {
        if (hKey == HKEY_LOCAL_MACHINE) { out_prefix = "hklm"; return true; }
        if (hKey == HKEY_CURRENT_USER) { out_prefix = "hkcu"; return true; }
        if (hKey == HKEY_CLASSES_ROOT) { out_prefix = "hkcr"; return true; }
        if (hKey == HKEY_USERS) { out_prefix = "hku"; return true; }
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
        HKEY raw = reinterpret_cast<HKEY>(next_handle_id);
        next_handle_id += 4;
        open_handles.emplace(raw, std::move(handle_obj));
        return raw;
    }

    static bool IsPredefinedKey(HKEY hKey) {
        return hKey == HKEY_LOCAL_MACHINE || hKey == HKEY_CURRENT_USER || hKey == HKEY_CLASSES_ROOT ||
               hKey == HKEY_USERS;
    }

    std::string DisplayOf(const std::string& path) const {
        auto it = keys.find(path);
        return it != keys.end() && !it->second.display.empty() ? it->second.display : path;
    }

    // "hklm\\SOFTWARE\\X" -> "HKLM\\SOFTWARE\\X" for the log.
    static std::string Pretty(const std::string& display) {
        const size_t sep = display.find('\\');
        std::string root = display.substr(0, sep);
        for (char& c : root) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return sep == std::string::npos ? root : root + display.substr(sep);
    }

    void LogMissing(const std::string& what, const std::string& entry) {
        const std::string low = ToLowerAscii(entry);
        if (!missing_seen.insert(low).second) return;
        if (expected_absent.count(low)) {
            std::fprintf(stderr, "[registro] absent as on Windows: %s %s\n", what.c_str(), entry.c_str());
            return;
        }
        missing.push_back(entry);
        std::fprintf(stderr, "[registro] missing %s %s\n", what.c_str(), entry.c_str());
    }

    // Creates every missing key along base\segs; returns the full (lower-case) path.
    std::string CreatePath(const std::string& base, const std::vector<std::string>& segs) {
        std::string path = base, display = DisplayOf(base);
        for (const std::string& s : segs) {
            path += "\\" + ToLowerAscii(s);
            display += "\\" + s;
            auto [it, inserted] = keys.try_emplace(path);
            if (inserted) it->second.display = display;
            else display = it->second.display.empty() ? display : it->second.display;
        }
        return path;
    }

    // Subkeys of `path` as (lower-case name, name as created), sorted.
    std::vector<std::pair<std::string, std::string>> Children(const std::string& path) const {
        std::vector<std::pair<std::string, std::string>> out;
        const std::string prefix = path + "\\";
        for (const auto& [k, data] : keys) {
            if (k.size() <= prefix.size() || k.compare(0, prefix.size(), prefix) != 0) continue;
            if (k.find('\\', prefix.size()) != std::string::npos) continue;
            const std::string& d = data.display.empty() ? k : data.display;
            const size_t sep = d.rfind('\\');
            out.emplace_back(k.substr(prefix.size()), sep == std::string::npos ? d : d.substr(sep + 1));
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    static std::vector<const RegistryValue*> SortedValues(const RegistryKeyData& kd) {
        std::vector<std::pair<std::string, const RegistryValue*>> v;
        for (const auto& [n, val] : kd.values) v.emplace_back(n, &val);
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<const RegistryValue*> out;
        for (const auto& p : v) out.push_back(p.second);
        return out;
    }
};

RegistryStore& GetStore() {
    static RegistryStore store;
    return store;
}

bool IsStringType(DWORD t) { return t == REG_SZ || t == REG_EXPAND_SZ || t == REG_MULTI_SZ; }

// Stored narrow string data -> UTF-16 bytes (every byte, NULs included, converted).
std::vector<BYTE> WidenData(const std::vector<BYTE>& narrow) {
    const std::u16string w = RegistryWiden(std::string(narrow.begin(), narrow.end()));
    std::vector<BYTE> out(w.size() * 2);
    if (!w.empty()) std::memcpy(out.data(), w.data(), out.size());
    return out;
}

std::vector<BYTE> NarrowData(const BYTE* data, DWORD cb) {
    std::u16string w(cb / 2, u'\0');
    if (!w.empty()) std::memcpy(w.data(), data, w.size() * 2);
    const std::string n = RegistryNarrow(w);
    return std::vector<BYTE>(n.begin(), n.end());
}

// RegQueryValueEx output rules: lpcbData NULL -> only the type; lpData NULL -> the size; short
// buffer -> ERROR_MORE_DATA with the size.
LSTATUS CopyOut(const std::vector<BYTE>& bytes, LPBYTE lpData, LPDWORD lpcbData) {
    const DWORD need = static_cast<DWORD>(bytes.size());
    if (lpcbData == nullptr) return static_cast<LSTATUS>(ERROR_SUCCESS);
    if (lpData == nullptr) {
        *lpcbData = need;
        return static_cast<LSTATUS>(ERROR_SUCCESS);
    }
    if (*lpcbData < need) {
        *lpcbData = need;
        return static_cast<LSTATUS>(ERROR_MORE_DATA);
    }
    if (need) std::memcpy(lpData, bytes.data(), need);
    *lpcbData = need;
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

// Name copy for RegEnumKeyEx / RegEnumValue: *cch in = buffer chars with NUL, out = length.
template <class C>
LSTATUS CopyName(const std::basic_string<C>& name, C* buf, LPDWORD cch) {
    if (cch == nullptr || buf == nullptr) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    if (*cch < name.size() + 1) {
        *cch = static_cast<DWORD>(name.size() + 1);
        return static_cast<LSTATUS>(ERROR_MORE_DATA);
    }
    std::memcpy(buf, name.c_str(), (name.size() + 1) * sizeof(C));
    *cch = static_cast<DWORD>(name.size());
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

// HKCU persistence (EnableHkcuPersistence): a guest write to HKCU is written through at once.
// Defined with the JSON helpers below. Caller holds store.mutex.
void MarkHkcuDirty(RegistryStore& store, const std::string& key_path, const char* value_name = nullptr);

// ---- core operations (UTF-8 names) -------------------------------------------------------------

LSTATUS OpenKey(HKEY hKey, const std::string* sub, PHKEY out) {
    if (out == nullptr) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    *out = nullptr;
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::string base;
    if (!s.ResolveRootPrefix(hKey, base)) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    const std::vector<std::string> segs = sub ? SplitSubKey(*sub) : std::vector<std::string>{};
    const std::string path = ToLowerAscii(Join(base, segs));
    if (s.keys.find(path) == s.keys.end()) {
        s.LogMissing("key", RegistryStore::Pretty(Join(s.DisplayOf(base), segs)));
        return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    }
    *out = s.AllocateHandle(path);
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS CreateKey(HKEY hKey, const std::string* sub, PHKEY out, LPDWORD disposition) {
    if (out == nullptr) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    *out = nullptr;
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::string base;
    if (!s.ResolveRootPrefix(hKey, base)) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    const std::vector<std::string> segs = sub ? SplitSubKey(*sub) : std::vector<std::string>{};
    const bool existed = s.keys.count(ToLowerAscii(Join(base, segs))) != 0;
    const std::string path = s.CreatePath(base, segs);
    if (!existed) MarkHkcuDirty(s, path);
    if (disposition) *disposition = existed ? REG_OPENED_EXISTING_KEY : REG_CREATED_NEW_KEY;
    *out = s.AllocateHandle(path);
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

// Copy of the value (type + stored bytes). Logs a missing value once.
LSTATUS GetValue(HKEY hKey, const std::string& name, DWORD* type, std::vector<BYTE>* data) {
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::string path;
    if (!s.ResolveRootPrefix(hKey, path)) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    auto kit = s.keys.find(path);
    if (kit == s.keys.end()) return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    auto vit = kit->second.values.find(ToLowerAscii(name));
    if (vit == kit->second.values.end()) {
        s.LogMissing("value", RegistryStore::Pretty(s.DisplayOf(path)) + " [" + name + "]");
        return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    }
    *type = vit->second.type;
    *data = vit->second.data;
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS SetValue(HKEY hKey, const std::string& name, DWORD type, std::vector<BYTE> data) {
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::string path;
    if (!s.ResolveRootPrefix(hKey, path)) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    auto kit = s.keys.find(path);
    if (kit == s.keys.end()) return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    RegistryValue& v = kit->second.values[ToLowerAscii(name)];
    v.type = type;
    v.data = std::move(data);
    v.name = name;
    MarkHkcuDirty(s, path, name.c_str());
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS EnumKey(HKEY hKey, DWORD index, std::string* name) {
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::string path;
    if (!s.ResolveRootPrefix(hKey, path)) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    const auto kids = s.Children(path);
    if (index >= kids.size()) return static_cast<LSTATUS>(ERROR_NO_MORE_ITEMS);
    *name = kids[index].second;
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS EnumValue(HKEY hKey, DWORD index, std::string* name, DWORD* type, std::vector<BYTE>* data) {
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::string path;
    if (!s.ResolveRootPrefix(hKey, path)) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    auto kit = s.keys.find(path);
    if (kit == s.keys.end()) return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    const auto vals = RegistryStore::SortedValues(kit->second);
    if (index >= vals.size()) return static_cast<LSTATUS>(ERROR_NO_MORE_ITEMS);
    *name = vals[index]->name;
    *type = vals[index]->type;
    *data = vals[index]->data;
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

DWORD RrfBit(DWORD type) {
    switch (type) {
        case REG_NONE: return RRF_RT_REG_NONE;
        case REG_SZ: return RRF_RT_REG_SZ;
        case REG_EXPAND_SZ: return RRF_RT_REG_EXPAND_SZ;
        case REG_BINARY: return RRF_RT_REG_BINARY;
        case REG_DWORD: return RRF_RT_REG_DWORD;
        case REG_MULTI_SZ: return RRF_RT_REG_MULTI_SZ;
        case REG_QWORD: return RRF_RT_REG_QWORD;
        default: return 0;
    }
}

// RegGetValue on narrow names; `wide` picks the output encoding of string data.
LSTATUS GetValueFlags(HKEY hKey, const std::string* sub, const std::string& value, DWORD flags, LPDWORD pdwType,
                      LPVOID pvData, LPDWORD pcbData, bool wide) {
    if ((flags & RRF_RT_ANY) == 0 || (pvData && !pcbData)) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    const DWORD in_cb = pcbData ? *pcbData : 0;
    auto fail = [&](LSTATUS st) {
        if ((flags & RRF_ZEROONFAILURE) && pvData && in_cb) std::memset(pvData, 0, in_cb);
        return st;
    };
    HKEY key = hKey;
    bool close = false;
    if (sub && !sub->empty()) {
        const LSTATUS st = OpenKey(hKey, sub, &key);
        if (st != ERROR_SUCCESS) return fail(st);
        close = true;
    }
    DWORD type = REG_NONE;
    std::vector<BYTE> data;
    LSTATUS st = GetValue(key, value, &type, &data);
    if (close) RegCloseKey(key);
    if (st != ERROR_SUCCESS) return fail(st);
    if (type == REG_EXPAND_SZ && !(flags & RRF_NOEXPAND)) type = REG_SZ; // nothing to expand here
    if ((flags & RrfBit(type)) == 0) return fail(static_cast<LSTATUS>(ERROR_UNSUPPORTED_TYPE));
    if (IsStringType(type)) {
        const size_t nuls = type == REG_MULTI_SZ ? 2 : 1;
        size_t have = 0;
        for (auto it = data.rbegin(); it != data.rend() && *it == 0 && have < nuls; ++it) ++have;
        data.insert(data.end(), nuls - have, 0);
        if (wide) data = WidenData(data);
    }
    if (pdwType) *pdwType = type;
    st = CopyOut(data, static_cast<LPBYTE>(pvData), pcbData);
    return st == ERROR_SUCCESS ? st : fail(st);
}

// Writes into the open key `k` under the lock-free public API (seed helpers).
void SeedSz(HKEY k, const char* name, const std::string& v, DWORD type = REG_SZ) {
    SetValue(k, name, type, std::vector<BYTE>(v.c_str(), v.c_str() + v.size() + 1));
}
void SeedDword(HKEY k, const char* name, uint32_t v) {
    std::vector<BYTE> b(4);
    std::memcpy(b.data(), &v, 4);
    SetValue(k, name, REG_DWORD, std::move(b));
}
void SeedMultiSz(HKEY k, const char* name, const std::vector<std::string>& items) {
    std::vector<BYTE> b;
    for (const std::string& s : items) {
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    }
    b.push_back(0);
    SetValue(k, name, REG_MULTI_SZ, std::move(b));
}
HKEY SeedKey(const char* path) {
    HKEY k = nullptr;
    const std::string p = path;
    CreateKey(HKEY_LOCAL_MACHINE, &p, &k, nullptr);
    return k;
}

// HKCU\<path>[name] = data only if the value is missing. Not marked dirty: a seed alone does not
// rewrite the HKCU file (EnableHkcuPersistence); the next guest write saves it with the rest.
void SeedUserValueIfMissing(const char* path, const char* name, DWORD type, std::vector<BYTE> data) {
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    const std::string key = s.CreatePath("hkcu", SplitSubKey(path));
    auto [it, inserted] = s.keys[key].values.try_emplace(ToLowerAscii(name));
    if (!inserted) return;
    it->second.type = type;
    it->second.data = std::move(data);
    it->second.name = name;
}

std::string Sysctl(const char* name) {
    char buf[256] = {};
    size_t len = sizeof(buf) - 1;
    if (::sysctlbyname(name, buf, &len, nullptr, 0) != 0) return {};
    return std::string(buf, strnlen(buf, len));
}

} // namespace

// ---- UTF conversion --------------------------------------------------------------------------

std::u16string RegistryWiden(const std::string& s) {
    std::u16string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xC0 && c < 0xE0) n = 2, cp = c & 0x1F;
        else if (c >= 0xE0 && c < 0xF0) n = 3, cp = c & 0x0F;
        else if (c >= 0xF0 && c < 0xF8) n = 4, cp = c & 0x07;
        bool ok = c < 0x80 || (n > 1 && i + n <= s.size());
        for (size_t j = 1; ok && j < n; ++j) {
            const auto cc = static_cast<unsigned char>(s[i + j]);
            if ((cc & 0xC0) != 0x80) ok = false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { // not UTF-8: the byte as Latin-1
            out.push_back(c);
            ++i;
            continue;
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
        i += n;
    }
    return out;
}

std::string RegistryNarrow(const std::u16string& w) {
    std::string out;
    out.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i) {
        uint32_t cp = w[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (w[i + 1] - 0xDC00);
            ++i;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

// ---- Win32Registry -----------------------------------------------------------------------------

namespace {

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
    if (hex.size() % 2 != 0) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<BYTE>((hi << 4) | lo));
    }
    return true;
}

bool ParseJsonStringField(const std::string& line, const std::string& field, std::string& out_value) {
    const std::string needle = "\"" + field + "\":\"";
    size_t pos = line.find(needle);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    std::string result;
    while (pos < line.size()) {
        const char ch = line[pos++];
        if (ch == '"') {
            out_value = std::move(result);
            return true;
        }
        if (ch == '\\' && pos < line.size()) {
            const char esc = line[pos++];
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
    if (pos == std::string::npos) return false;
    pos += needle.size();
    while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) ++pos;
    if (pos >= line.size() || !std::isdigit(static_cast<unsigned char>(line[pos]))) return false;
    uint64_t val = 0;
    while (pos < line.size() && std::isdigit(static_cast<unsigned char>(line[pos]))) {
        val = val * 10 + static_cast<uint64_t>(line[pos] - '0');
        ++pos;
    }
    out_value = static_cast<DWORD>(val);
    return true;
}

} // namespace

Win32Registry& Win32Registry::Instance() {
    static Win32Registry instance;
    return instance;
}

void Win32Registry::Clear() {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    store.keys.clear();
    store.open_handles.clear();
    store.missing.clear();
    store.missing_seen.clear();
    store.EnsureRootKeys();
}

void Win32Registry::ExpectAbsent(const std::string& entry) {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    store.expected_absent.insert(ToLowerAscii(entry));
}

std::vector<std::string> Win32Registry::MissingReads() const {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.missing;
}

namespace {

bool IsHkcuPath(const std::string& key_path) { return key_path == "hkcu" || key_path.rfind("hkcu\\", 0) == 0; }

// One JSON object per line. "key" and "name" are written as created (LoadFromFile lower-cases the
// lookup key and keeps the original for enumeration), so files from before stay readable.
// All keys, or only HKCU when hkcu_only; temp file + rename. Caller holds store.mutex.
bool SaveLocked(RegistryStore& store, const std::string& posix_path, bool hkcu_only) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path target(posix_path);
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
        if (ec) return false;
    }

    const fs::path tmp_path(posix_path + ".tmp");
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        out << "[\n";
        bool first = true;
        for (const auto& [key_path, key_data] : store.keys) {
            if (hkcu_only && !IsHkcuPath(key_path)) continue;
            const std::string& shown = key_data.display.empty() ? key_path : key_data.display;
            if (key_data.values.empty()) {
                if (!first) out << ",\n";
                first = false;
                out << "  {\"key\":\"" << EscapeJsonString(shown) << "\"}";
                continue;
            }
            for (const auto& [val_name, val] : key_data.values) {
                if (!first) out << ",\n";
                first = false;
                out << "  {\"key\":\"" << EscapeJsonString(shown) << "\",\"name\":\""
                    << EscapeJsonString(val.name.empty() ? val_name : val.name) << "\",\"type\":" << val.type
                    << ",\"hex\":\"" << EncodeHex(val.data) << "\"}";
            }
        }
        out << "\n]\n";
        out.flush();
        if (!out.good()) return false;
    }

    fs::rename(tmp_path, target, ec);
    return !ec;
}

// Reads the file into the store. hkcu_only: keeps only the HKCU entries and leaves the rest of the
// store alone. Caller holds store.mutex.
bool LoadLocked(RegistryStore& store, const std::string& posix_path, bool hkcu_only) {
    std::ifstream in(posix_path, std::ios::binary);
    if (!in.is_open()) return false;
    if (!hkcu_only) {
        store.keys.clear();
        store.EnsureRootKeys();
    }

    std::string line;
    while (std::getline(in, line)) {
        std::string shown;
        if (!ParseJsonStringField(line, "key", shown)) continue;
        const std::string key_path = ToLowerAscii(shown);
        if (hkcu_only && !IsHkcuPath(key_path)) continue;
        RegistryKeyData& key_data = store.keys[key_path];
        key_data.display = shown;

        std::string val_name;
        DWORD val_type = REG_NONE;
        std::string hex;
        if (ParseJsonStringField(line, "name", val_name) && ParseJsonDwordField(line, "type", val_type) &&
            ParseJsonStringField(line, "hex", hex)) {
            RegistryValue val;
            val.type = val_type;
            val.name = val_name;
            if (DecodeHex(hex, val.data)) key_data.values[ToLowerAscii(val_name)] = std::move(val);
        }
    }
    return true;
}

// Writes HKCU if something changed since the last write. Caller holds store.mutex.
void FlushHkcuLocked(RegistryStore& store) {
    if (store.hkcu_path.empty() || !store.hkcu_dirty) return;
    if (SaveLocked(store, store.hkcu_path, true)) store.hkcu_dirty = false;
}

} // namespace

namespace {
// The game may never close the key, quit through ExitProcess or crash before a later flush point,
// so an HKCU write reaches the file at once.
void MarkHkcuDirty(RegistryStore& store, const std::string& key_path, const char* value_name) {
    if (store.hkcu_path.empty() || !IsHkcuPath(key_path)) return;
    store.hkcu_dirty = true;
    std::fprintf(stderr, "[registry] HKCU write %s%s%s\n", key_path.c_str(), value_name ? "\\" : "",
                 value_name ? value_name : "");
    FlushHkcuLocked(store);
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

// ---- seed --------------------------------------------------------------------------------------

void SeedWindowsRegistry(const WindowsRegistryIdentity& id) {
    // DirectX 9.0c: Version "4.09.00.0904"; InstalledVersion is the REG_BINARY 00 00 00 09 00 00 00 00.
    if (HKEY k = SeedKey("SOFTWARE\\Microsoft\\DirectX")) {
        SeedSz(k, "Version", "4.09.00.0904");
        SetValue(k, "InstalledVersion", REG_BINARY, {0, 0, 0, 9, 0, 0, 0, 0});
        RegCloseKey(k);
    }
    // The adapter's own subkey, as Windows 10 writes one per GPU (and Wine's win32u since MR 9432:
    // AdapterLuid, DriverVersion, Description, DeviceId, VendorId). Same identity as DXGI and
    // D3DKMT: the LUID a game matches against IDXGIAdapter::GetDesc, the Apple vendor and DeviceId,
    // and the display class key's driver version packed like D3D9's LARGE_INTEGER.
    if (HKEY k = SeedKey(DirectXAdapterKey().c_str())) {
        auto seed_qword = [k](const char* name, uint64_t v) {
            std::vector<BYTE> b(8);
            std::memcpy(b.data(), &v, 8);
            SetValue(k, name, REG_QWORD, std::move(b));
        };
        seed_qword("AdapterLuid", id.gpu_luid);
        seed_qword("DriverVersion", AdapterDriverVersionQuad());
        SeedSz(k, "Description", id.gpu_name);
        SeedDword(k, "VendorId", id.gpu_vendor_id);
        SeedDword(k, "DeviceId", id.gpu_device_id);
        RegCloseKey(k);
    }
    // Direct3D: on a clean Windows 10 22H2 the key exists. The values the D3D runtime reads there
    // (LoadDebugRuntime, DisableMMX, FlipNoVsync, ...) are absent unless a developer tool sets them,
    // and absent means the runtime default, so the key stays empty.
    if (HKEY k = SeedKey("SOFTWARE\\Microsoft\\Direct3D")) RegCloseKey(k);
    // The Windows the executor reports (DefaultWindowsOsVersion: x86 Windows 7 SP1 6.1.7601, x64
    // Windows 10 22H2 10.0.19045 = KUSER_SHARED_DATA NtBuildNumber). AoMRT_s.exe needs ReleaseId
    // >= 1803 / build >= 17134 ("Windows 10 Version Out of Date" string).
    if (HKEY k = SeedKey("SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion")) {
        const WindowsOsVersion os = id.os.build ? id.os : DefaultWindowsOsVersion(id.arch);
        const std::string build = std::to_string(os.build);
        SeedSz(k, "CurrentBuildNumber", build);
        SeedSz(k, "CurrentBuild", build);
        SeedSz(k, "CurrentVersion", os.current_version);
        SeedSz(k, "ProductName", os.product_name);
        SeedSz(k, "EditionID", os.edition_id);
        SeedSz(k, "InstallationType", "Client");
        if (!os.csd_version.empty()) SeedSz(k, "CSDVersion", os.csd_version);
        if (os.nt10_values) {
            SeedDword(k, "CurrentMajorVersionNumber", os.major);
            SeedDword(k, "CurrentMinorVersionNumber", os.minor);
            SeedSz(k, "DisplayVersion", os.display_version);
            SeedSz(k, "ReleaseId", os.release_id);
        }
        RegCloseKey(k);
    }
    // Display adapter 0000: the same GPU and UMD as DXGI and D3DKMT. UserModeDriverName lists one
    // UMD per DDI slot (four on Windows 10), all the same DLL here. DriverVersion: first field 27 =
    // WDDM 2.7, the D3DKMT DRIVERVERSION.
    if (HKEY k = SeedKey(kDisplayClassKey)) {
        char vendor[16];
        std::snprintf(vendor, sizeof(vendor), "0x%04X", id.gpu_vendor_id);
        const std::vector<std::string> umd(4, kUmdPath64), umd_wow(4, kUmdPathWow);
        SeedMultiSz(k, "UserModeDriverName", umd);
        SeedMultiSz(k, "UserModeDriverNameWow", umd_wow);
        SeedMultiSz(k, "UserModeDListDriverName", {kUmdPath64});
        SeedMultiSz(k, "UserModeDListDriverNameWow", {kUmdPathWow});
        SeedMultiSz(k, "DriverSupportModules", {kUmdPath64});
        SeedMultiSz(k, "DriverSupportModulesWow", {kUmdPathWow});
        SeedSz(k, "DriverVersion", AdapterDriverVersionString());
        SeedSz(k, "VendorId", vendor);
        SeedSz(k, "DriverDesc", id.gpu_name);
        SeedSz(k, "ProviderName", kAdapterManufacturer);
        RegCloseKey(k);
    }
    // The CPU the running executor's CPUID describes: GenuineIntel (leaf 0 of both) and the leaf 1
    // signature (kX86CpuidSignature / kX64CpuidSignature). Neither CPUID has brand-string leaves,
    // so ProcessorNameString is the host's brand; ~MHz has no CPUID source either (no leaf 0x16).
    if (HKEY k = SeedKey("HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0")) {
        const uint32_t sig = id.arch == WindowsGuestArch::X86 ? kX86CpuidSignature : kX64CpuidSignature;
        SeedSz(k, "ProcessorNameString", id.cpu_name.empty() ? HostCpuName() : id.cpu_name);
        SeedSz(k, "VendorIdentifier", "GenuineIntel");
        SeedSz(k, "Identifier", WindowsCpuIdentifier(sig));
        SeedDword(k, "~MHz", 3200); // PROVISIONAL: Apple Silicon does not publish a clock
        RegCloseKey(k);
    }
    if (HKEY k = SeedKey("SYSTEM\\CurrentControlSet\\Control\\SystemInformation")) {
        const std::string model = id.machine_model.empty() ? Sysctl("hw.model") : id.machine_model;
        SeedSz(k, "SystemManufacturer", "Apple Inc.");
        SeedSz(k, "SystemProductName", model.empty() ? "Mac" : model);
        RegCloseKey(k);
    }
    // No OpenCL or Vulkan ICD: the keys exist and are empty.
    for (const char* p : {"SOFTWARE\\Khronos\\OpenCL\\Vendors", "SOFTWARE\\Khronos\\Vulkan\\Drivers"}) {
        if (HKEY k = SeedKey(p)) RegCloseKey(k);
    }
    // WinINet's per-user settings: no proxy. ProxyEnable = 0 is what WinINet itself writes when
    // the value is missing and no proxy is configured (Wine dlls/wininet/internet.c
    // INTERNET_LoadProxySettings). ProxyServer, ProxyOverride and AutoConfigURL stay absent: no
    // proxy server, no bypass list, no PAC script. Only added if missing (the game's HKCU wins).
    {
        const uint32_t zero = 0;
        std::vector<BYTE> b(4);
        std::memcpy(b.data(), &zero, 4);
        SeedUserValueIfMissing("Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings", "ProxyEnable",
                               REG_DWORD, std::move(b));
    }
}

// WOW64: on 64-bit Windows a 32-bit process opening HKLM\SOFTWARE\X is sent to
// SOFTWARE\Wow6432Node\X. Wine redirects only through a key that has a Wow6432Node child
// (server/registry.c key_lookup_name l. 606: `found->wow6432node && !is_wow6432node(...)`, the
// child linked in key_link_name l. 644-646; dlls/kernelbase/registry.c open_subkey l. 241-247,
// where open_wow6432node l. 154-162 returns the key itself when there is no child). Without a
// Wow6432Node child the 32-bit process reads the plain path. This store has no Wow6432Node and
// ignores KEY_WOW64_32KEY / KEY_WOW64_64KEY, so both architectures read one view, the Wine case
// with no Wow6432Node: the host seeds every key once at its plain path (SeedWindowsRegistry here,
// the game's own keys in its repo) and an x86 guest finds HKLM\SOFTWARE\Microsoft\Direct3D and
// HKLM\SOFTWARE\EA GAMES\... where they were written. A Wow6432Node copy would only matter if the
// store redirected, and then it would hide the game's keys seeded at the plain path.

std::string WindowsCpuIdentifier(uint32_t sig) {
    // CPUID leaf 1 EAX: stepping [3:0], model [7:4], family [11:8], extended model [19:16],
    // extended family [27:20]. Displayed family / model as the Intel SDM defines them.
    const uint32_t base_family = (sig >> 8) & 0xFu;
    const uint32_t family = base_family == 0xFu ? base_family + ((sig >> 20) & 0xFFu) : base_family;
    uint32_t model = (sig >> 4) & 0xFu;
    if (base_family == 0x6u || base_family == 0xFu) model |= ((sig >> 16) & 0xFu) << 4;
    return "Intel64 Family " + std::to_string(family) + " Model " + std::to_string(model) + " Stepping " +
           std::to_string(sig & 0xFu);
}

WindowsOsVersion DefaultWindowsOsVersion(WindowsGuestArch arch) {
    WindowsOsVersion os;
    if (arch == WindowsGuestArch::X86) {
        os.major = 6; os.minor = 1; os.build = kX86WindowsBuildNumber;
        os.csd_version = "Service Pack 1";
        os.product_name = "Windows 7 Professional";
        os.edition_id = "Professional";
        os.current_version = "6.1";
    } else {
        os.major = 10; os.minor = 0; os.build = kX64WindowsBuildNumber;
        os.product_name = "Windows 10 Pro";
        os.edition_id = "Professional";
        os.current_version = "6.3";
        os.nt10_values = true;
        os.display_version = "22H2";
        os.release_id = "2009";
    }
    return os;
}

std::string WindowsOsEnglish(const WindowsOsVersion& os) {
    return os.product_name + " 64-bit (" + std::to_string(os.major) + "." + std::to_string(os.minor) + ", Build " +
           std::to_string(os.build) + ")";
}

std::string WindowsOsExEnglish(const WindowsOsVersion& os) {
    const std::string s = WindowsOsEnglish(os);
    return os.csd_version.empty() ? s : s + " " + os.csd_version;
}

WindowsRegistryIdentity DefaultWindowsRegistryIdentity(WindowsGuestArch arch) {
    WindowsRegistryIdentity id;
    id.arch = arch;
    id.os = DefaultWindowsOsVersion(arch);
    const GpuAdapterIdentity& gpu = HostGpuAdapterIdentity();
    id.gpu_name = gpu.name;
    id.gpu_vendor_id = gpu.vendor_id;
    id.gpu_device_id = gpu.device_id;
    id.gpu_luid = (static_cast<uint64_t>(static_cast<uint32_t>(dxgi::kAdapterLuid.HighPart)) << 32) |
                  dxgi::kAdapterLuid.LowPart;
    return id;
}

// ---- GPU identity ------------------------------------------------------------------------------

std::string AdapterDriverVersionString() {
    const uint16_t* v = kDriverVersionParts;
    return std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]) + "." +
           std::to_string(v[3]);
}

uint64_t AdapterDriverVersionQuad() {
    const uint16_t* v = kDriverVersionParts;
    return (uint64_t{v[0]} << 48) | (uint64_t{v[1]} << 32) | (uint64_t{v[2]} << 16) | uint64_t{v[3]};
}

std::string AdapterDeviceIdentifierString() {
    // GUID text: Data1 (LE u32), Data2, Data3 (LE u16), then Data4 bytes in order.
    const uint8_t* g = kAdapterDeviceIdentifier;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g[3],
                  g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return buf;
}

std::string DirectXAdapterKey() { return "SOFTWARE\\Microsoft\\DirectX\\" + AdapterDeviceIdentifierString(); }

long GpuVendorOverride() {
    static const long vendor = [] {
        const char* v = std::getenv("MACKY_DXGI_VENDOR");
        if (!v || !*v) return -1L;
        char* end = nullptr;
        const long id = std::strtol(v, &end, 0);
        if (id < 0 || id > 0xFFFF || (end && *end)) {
            std::fprintf(stderr, "[gpu] MACKY_DXGI_VENDOR=%s ignored (expected 0x0000..0xFFFF)\n", v);
            return -1L;
        }
        std::fprintf(stderr, "[gpu] MACKY_DXGI_VENDOR: VendorId 0x%04lX (diagnostic; default 0x106B)\n", id);
        return id;
    }();
    return vendor;
}

const GpuAdapterIdentity& HostGpuAdapterIdentity() {
    static const GpuAdapterIdentity identity = [] {
        GpuAdapterIdentity id;
        dxgi::DxgiFactory f;
        std::unique_ptr<dxgi::DxgiAdapter> a;
        if (f.EnumAdapters(0, &a) == dxgi::S_OK && a) {
            dxgi::DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            id.name = a->Name();
            id.vendor_id = d.VendorId;
            id.device_id = d.DeviceId;
            id.subsys_id = d.SubSysId;
            id.revision = d.Revision;
        }
        if (const long v = GpuVendorOverride(); v >= 0) id.vendor_id = static_cast<uint32_t>(v);
        return id;
    }();
    return identity;
}

std::string UmdFileName(const char* umd_path) {
    const std::string p = umd_path ? umd_path : "";
    const size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

std::string HostCpuName() {
    const std::string brand = Sysctl("machdep.cpu.brand_string");
    return brand.empty() ? "Apple Silicon" : brand;
}

// ---- A API -------------------------------------------------------------------------------------

LSTATUS RegOpenKeyExA(HKEY hKey, LPCSTR lpSubKey, DWORD, REGSAM, PHKEY phkResult) {
    const std::string sub = lpSubKey ? lpSubKey : "";
    return OpenKey(hKey, lpSubKey ? &sub : nullptr, phkResult);
}

LSTATUS RegCreateKeyExA(HKEY hKey, LPCSTR lpSubKey, DWORD, LPCSTR, DWORD, REGSAM, LPVOID, PHKEY phkResult,
                        LPDWORD lpdwDisposition) {
    const std::string sub = lpSubKey ? lpSubKey : "";
    return CreateKey(hKey, lpSubKey ? &sub : nullptr, phkResult, lpdwDisposition);
}

LSTATUS RegQueryValueExA(HKEY hKey, LPCSTR lpValueName, LPDWORD lpReserved, LPDWORD lpType, LPBYTE lpData,
                         LPDWORD lpcbData) {
    if (lpReserved != nullptr || (lpData != nullptr && lpcbData == nullptr))
        return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    DWORD type = REG_NONE;
    std::vector<BYTE> data;
    const LSTATUS st = GetValue(hKey, lpValueName ? lpValueName : "", &type, &data);
    if (st != ERROR_SUCCESS) return st;
    if (lpType) *lpType = type;
    return CopyOut(data, lpData, lpcbData);
}

LSTATUS RegSetValueExA(HKEY hKey, LPCSTR lpValueName, DWORD, DWORD dwType, const BYTE* lpData, DWORD cbData) {
    if (cbData > 0 && lpData == nullptr) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    return SetValue(hKey, lpValueName ? lpValueName : "", dwType,
                    cbData ? std::vector<BYTE>(lpData, lpData + cbData) : std::vector<BYTE>{});
}

LSTATUS RegCloseKey(HKEY hKey) {
    if (hKey == nullptr) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    if (RegistryStore::IsPredefinedKey(hKey)) return static_cast<LSTATUS>(ERROR_SUCCESS);
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    auto it = store.open_handles.find(hKey);
    if (it == store.open_handles.end()) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    store.open_handles.erase(it);
    FlushHkcuLocked(store);
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

bool RegIsKeyHandle(HKEY hKey) {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.open_handles.count(hKey) != 0;
}

std::vector<uint64_t> RegListOpenKeyHandles() {
    RegistryStore& store = GetStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    std::vector<uint64_t> out;
    out.reserve(store.open_handles.size());
    for (const auto& kv : store.open_handles) out.push_back(reinterpret_cast<uint64_t>(kv.first));
    std::sort(out.begin(), out.end());
    return out;
}

LSTATUS RegGetKeyPath(HKEY hKey, std::string* path) {
    if (path == nullptr) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::string full;
    if (!s.ResolveRootPrefix(hKey, full)) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    *path = RegistryStore::Pretty(s.DisplayOf(full));
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS RegEnumKeyExA(HKEY hKey, DWORD dwIndex, char* lpName, LPDWORD lpcchName) {
    std::string name;
    const LSTATUS st = EnumKey(hKey, dwIndex, &name);
    return st != ERROR_SUCCESS ? st : CopyName(name, lpName, lpcchName);
}

LSTATUS RegEnumValueA(HKEY hKey, DWORD dwIndex, char* lpValueName, LPDWORD lpcchValueName, LPDWORD lpType,
                      LPBYTE lpData, LPDWORD lpcbData) {
    std::string name;
    DWORD type = REG_NONE;
    std::vector<BYTE> data;
    LSTATUS st = EnumValue(hKey, dwIndex, &name, &type, &data);
    if (st != ERROR_SUCCESS) return st;
    if ((st = CopyName(name, lpValueName, lpcchValueName)) != ERROR_SUCCESS) return st;
    if (lpType) *lpType = type;
    return CopyOut(data, lpData, lpcbData);
}

LSTATUS RegQueryInfoKey(HKEY hKey, bool wide, RegKeyInfo* out) {
    if (out == nullptr) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    *out = RegKeyInfo{};
    RegistryStore& s = GetStore();
    std::lock_guard<std::mutex> lock(s.mutex);
    std::string path;
    if (!s.ResolveRootPrefix(hKey, path)) return static_cast<LSTATUS>(ERROR_INVALID_HANDLE);
    auto kit = s.keys.find(path);
    if (kit == s.keys.end()) return static_cast<LSTATUS>(ERROR_FILE_NOT_FOUND);
    auto len = [wide](const std::string& n) {
        return static_cast<DWORD>(wide ? RegistryWiden(n).size() : n.size());
    };
    for (const auto& kid : s.Children(path)) {
        ++out->subkeys;
        out->max_subkey_len = std::max(out->max_subkey_len, len(kid.second));
    }
    for (const auto& [n, v] : kit->second.values) {
        ++out->values;
        out->max_value_name_len = std::max(out->max_value_name_len, len(v.name.empty() ? n : v.name));
        const size_t cb = wide && IsStringType(v.type) ? WidenData(v.data).size() : v.data.size();
        out->max_value_len = std::max(out->max_value_len, static_cast<DWORD>(cb));
    }
    return static_cast<LSTATUS>(ERROR_SUCCESS);
}

LSTATUS RegGetValueA(HKEY hKey, LPCSTR lpSubKey, LPCSTR lpValue, DWORD dwFlags, LPDWORD pdwType, LPVOID pvData,
                     LPDWORD pcbData) {
    const std::string sub = lpSubKey ? lpSubKey : "";
    return GetValueFlags(hKey, lpSubKey ? &sub : nullptr, lpValue ? lpValue : "", dwFlags, pdwType, pvData, pcbData,
                         false);
}

// ---- W API -------------------------------------------------------------------------------------

namespace {
std::string N(const char16_t* w) { return w ? RegistryNarrow(std::u16string(w)) : std::string(); }
} // namespace

LSTATUS RegOpenKeyExW(HKEY hKey, const char16_t* lpSubKey, DWORD, REGSAM, PHKEY phkResult) {
    const std::string sub = N(lpSubKey);
    return OpenKey(hKey, lpSubKey ? &sub : nullptr, phkResult);
}

LSTATUS RegCreateKeyExW(HKEY hKey, const char16_t* lpSubKey, DWORD, REGSAM, PHKEY phkResult,
                        LPDWORD lpdwDisposition) {
    const std::string sub = N(lpSubKey);
    return CreateKey(hKey, lpSubKey ? &sub : nullptr, phkResult, lpdwDisposition);
}

LSTATUS RegQueryValueExW(HKEY hKey, const char16_t* lpValueName, LPDWORD lpReserved, LPDWORD lpType, LPBYTE lpData,
                         LPDWORD lpcbData) {
    if (lpReserved != nullptr || (lpData != nullptr && lpcbData == nullptr))
        return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    DWORD type = REG_NONE;
    std::vector<BYTE> data;
    const LSTATUS st = GetValue(hKey, N(lpValueName), &type, &data);
    if (st != ERROR_SUCCESS) return st;
    if (lpType) *lpType = type;
    return CopyOut(IsStringType(type) ? WidenData(data) : data, lpData, lpcbData);
}

LSTATUS RegSetValueExW(HKEY hKey, const char16_t* lpValueName, DWORD, DWORD dwType, const BYTE* lpData,
                       DWORD cbData) {
    if (cbData > 0 && lpData == nullptr) return static_cast<LSTATUS>(ERROR_INVALID_PARAMETER);
    std::vector<BYTE> data;
    if (cbData) data = IsStringType(dwType) ? NarrowData(lpData, cbData) : std::vector<BYTE>(lpData, lpData + cbData);
    return SetValue(hKey, N(lpValueName), dwType, std::move(data));
}

LSTATUS RegEnumKeyExW(HKEY hKey, DWORD dwIndex, char16_t* lpName, LPDWORD lpcchName) {
    std::string name;
    const LSTATUS st = EnumKey(hKey, dwIndex, &name);
    return st != ERROR_SUCCESS ? st : CopyName(RegistryWiden(name), lpName, lpcchName);
}

LSTATUS RegEnumValueW(HKEY hKey, DWORD dwIndex, char16_t* lpValueName, LPDWORD lpcchValueName, LPDWORD lpType,
                      LPBYTE lpData, LPDWORD lpcbData) {
    std::string name;
    DWORD type = REG_NONE;
    std::vector<BYTE> data;
    LSTATUS st = EnumValue(hKey, dwIndex, &name, &type, &data);
    if (st != ERROR_SUCCESS) return st;
    if ((st = CopyName(RegistryWiden(name), lpValueName, lpcchValueName)) != ERROR_SUCCESS) return st;
    if (lpType) *lpType = type;
    return CopyOut(IsStringType(type) ? WidenData(data) : data, lpData, lpcbData);
}

LSTATUS RegGetValueW(HKEY hKey, const char16_t* lpSubKey, const char16_t* lpValue, DWORD dwFlags, LPDWORD pdwType,
                     LPVOID pvData, LPDWORD pcbData) {
    const std::string sub = N(lpSubKey);
    return GetValueFlags(hKey, lpSubKey ? &sub : nullptr, N(lpValue), dwFlags, pdwType, pvData, pcbData, true);
}

} // namespace macky

namespace macky {

void EnableHkcuPersistenceIn(const std::string& state_dir) {
    Win32Registry::Instance().EnableHkcuPersistence(state_dir + "/registry_hkcu.json");
    // Guest writes are written through already; this covers any exit path that runs atexit.
    std::atexit([] { Win32Registry::Instance().FlushHkcu(); });
}

} // namespace macky
