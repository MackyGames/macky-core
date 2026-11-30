#pragma once

// Shim of the Windows Credential Manager (advapi32 / api-ms-win-security-credentials-l1-1-0.dll).
//
// Needed by AoM Retold: XAL (Xbox Authentication Library, statically linked in RelicLink)
// stores the device key with CredWriteW and looks it up at startup with
// CredEnumerateW(L"<prefix>*", 0, &count, &creds). If the prefix filter is not honoured
// (case-insensitive, like Windows), XAL gets ERROR_NOT_FOUND, generates a new key and the
// Xbox session is lost on every launch.
// Evidence: aomretold-mac/docs/analisis.md §3 and §6, aomretold-mac/docs/xbox-login-referencia.md §3.
//
// Pure C++17 header. Strings use char16_t (Windows WCHAR is 16-bit UTF-16).

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky::win32_cred {

// --- Win32 constants (wincred.h / winerror.h) ---------------------------------------------
constexpr uint32_t CRED_TYPE_GENERIC = 1;
constexpr uint32_t CRED_TYPE_DOMAIN_PASSWORD = 2;
constexpr uint32_t CRED_TYPE_DOMAIN_CERTIFICATE = 3;
constexpr uint32_t CRED_TYPE_DOMAIN_VISIBLE_PASSWORD = 4;
constexpr uint32_t CRED_TYPE_GENERIC_CERTIFICATE = 5;
constexpr uint32_t CRED_TYPE_DOMAIN_EXTENDED = 6;
constexpr uint32_t CRED_TYPE_MAXIMUM = 7;

constexpr uint32_t CRED_PERSIST_NONE = 0;
constexpr uint32_t CRED_PERSIST_SESSION = 1;        // lives only while the process (logon session) lives
constexpr uint32_t CRED_PERSIST_LOCAL_MACHINE = 2;
constexpr uint32_t CRED_PERSIST_ENTERPRISE = 3;

constexpr uint32_t CRED_FLAGS_PROMPT_NOW = 0x2;
constexpr uint32_t CRED_FLAGS_USERNAME_TARGET = 0x4;

constexpr uint32_t CRED_PRESERVE_CREDENTIAL_BLOB = 0x1;  // CredWriteW flag
constexpr uint32_t CRED_ENUMERATE_ALL_CREDENTIALS = 0x1;  // CredEnumerateW flag (filter must be null)

constexpr uint32_t CRED_MAX_CREDENTIAL_BLOB_SIZE = 5 * 512;
constexpr uint32_t CRED_MAX_GENERIC_TARGET_NAME_LENGTH = 32767;
constexpr uint32_t CRED_MAX_USERNAME_LENGTH = 256 + 1 + 256;
constexpr uint32_t CRED_MAX_STRING_LENGTH = 256;  // Comment

constexpr uint32_t ERROR_SUCCESS = 0;
constexpr uint32_t ERROR_INVALID_PARAMETER = 87;
constexpr uint32_t ERROR_INVALID_FLAGS = 1004;
constexpr uint32_t ERROR_NOT_FOUND = 1168;
constexpr uint32_t ERROR_NO_SUCH_LOGON_SESSION = 1312;
constexpr uint32_t ERROR_BAD_USERNAME = 2202;
constexpr uint32_t ERROR_WRITE_FAULT = 29;
constexpr uint32_t ERROR_NOT_ENOUGH_MEMORY = 8;

// --- Record ---------------------------------------------------------------------------------
// Owning equivalent of CREDENTIALW. Attributes are not modelled (XAL does not use them).
struct CredentialRecord {
    uint32_t flags = 0;
    uint32_t type = CRED_TYPE_GENERIC;
    std::u16string target_name;
    std::u16string comment;
    uint64_t last_written = 0;  // FILETIME: 100 ns intervals since 1601-01-01 UTC
    std::vector<uint8_t> credential_blob;
    uint32_t persist = CRED_PERSIST_LOCAL_MACHINE;
    std::u16string target_alias;
    std::u16string user_name;

    std::string target_name_utf8() const;
    std::string user_name_utf8() const;
};

// UTF conversion helpers (invalid sequences become U+FFFD).
std::u16string Utf8ToUtf16(const std::string& s);
std::string Utf16ToUtf8(const std::u16string& s);

// Thread-local last error, set by every CredentialStore Cred* call (GetLastError semantics).
uint32_t LastError();

// Case-insensitive TargetName match used by CredEnumerateW.
//   filter null/empty         -> matches everything
//   filter ends with '*'      -> case-insensitive prefix match on the part before '*'
//   otherwise                 -> case-insensitive exact match
bool TargetMatchesFilter(const std::u16string& target, const char16_t* filter);

// --- Store ----------------------------------------------------------------------------------
// Win32-shaped API: functions return bool and set LastError(). Buffers returned through
// out-pointers are owned by the store until released with CredFree (like Windows).
class CredentialStore {
public:
    // storage_path empty -> memory only. Otherwise the file is loaded now (falling back to
    // "<path>.bak" if the main file is missing or corrupt) and rewritten atomically on change.
    explicit CredentialStore(std::string storage_path = {});
    ~CredentialStore();

    CredentialStore(const CredentialStore&) = delete;
    CredentialStore& operator=(const CredentialStore&) = delete;

    bool CredWriteW(const CredentialRecord& credential, uint32_t flags);
    bool CredReadW(const char16_t* target_name, uint32_t type, uint32_t flags,
                   CredentialRecord** out_credential);
    // out_credentials receives an array of `count` pointers (PCREDENTIALW* semantics).
    bool CredEnumerateW(const char16_t* filter, uint32_t flags, uint32_t* out_count,
                        CredentialRecord*** out_credentials);
    bool CredDeleteW(const char16_t* target_name, uint32_t type, uint32_t flags);
    // Releases a buffer returned by CredReadW / CredEnumerateW. nullptr and unknown pointers
    // are ignored.
    void CredFree(void* buffer);

    // Copy-based helpers for C++ callers (no CredFree needed).
    std::vector<CredentialRecord> Snapshot() const;
    std::size_t OutstandingBuffers() const;
    const std::string& storage_path() const { return storage_path_; }

private:
    struct Key {
        std::u16string folded_target;
        uint32_t type;
        bool operator<(const Key& o) const {
            return type != o.type ? type < o.type : folded_target < o.folded_target;
        }
    };

    bool LoadFromDisk();
    bool LoadFile(const std::string& path);
    bool SaveToDiskLocked();

    std::string storage_path_;
    mutable std::mutex mutex_;
    std::map<Key, CredentialRecord> records_;
    // Outstanding buffers: pointer -> true if array (CredEnumerateW), false if single record.
    std::unordered_map<void*, bool> buffers_;
};

}  // namespace macky::win32_cred
