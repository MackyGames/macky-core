#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "macky/x64_recomp/x64_paths.hpp"

namespace macky {

// Mutating Win32 file operations of the x64 shims (DeleteFile, RemoveDirectory, CreateDirectory, MoveFile[Ex],
// CopyFile), on top of GuestPathMap. Each returns 0 on success, otherwise the Win32 error code GetLastError() reports,
// or kFileOpNotModelled when the name is in a namespace the emulation does not model (the shim stops the run).
//
// Safety: the host view is read-only unless a Windows path prefix is listed in `writable` (and covered by the
// GuestPathMap prefixes). Only paths inside a writable prefix, whose host parent directory really resolves inside
// that prefix's host directory (symlinks cannot escape), are ever created, changed or removed on the host. Anything
// else that exists answers ERROR_ACCESS_DENIED without touching the disk; the game's install directory is never
// writable. Existence errors (2 / 3) are answered first, as Windows does, so a missing name never reports 5.
//
// Known limit: share modes are not tracked (the NT file shims record no FILE_SHARE_* and every open is a read-only
// host descriptor), so a file open without FILE_SHARE_DELETE can still be deleted or moved (POSIX unlink semantics)
// instead of failing with ERROR_SHARING_VIOLATION (32).
constexpr uint32_t kFileOpNotModelled = 0xFFFFFFFFu;

constexpr uint32_t kMoveReplaceExisting = 0x1;
constexpr uint32_t kMoveCopyAllowed = 0x2;
constexpr uint32_t kMoveDelayUntilReboot = 0x4;
constexpr uint32_t kMoveWriteThrough = 0x8;
constexpr uint32_t kMoveFailIfNotTrackable = 0x20;

// True when the host path of `f` may be mutated: its DOS path is inside one of `writable` (component-wise,
// case-insensitive) and the parent directory resolves inside that prefix's host directory.
bool IsGuestWritable(const GuestPathMap& map, const std::vector<std::string>& writable, const GuestFileLookup& f);

uint32_t GuestDeleteFile(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                         const std::string& name);
uint32_t GuestRemoveDirectory(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                              const std::string& name);
uint32_t GuestCreateDirectory(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                              const std::string& name);
// new_name empty with kMoveDelayUntilReboot = "delete at reboot" (needs elevation: ERROR_ACCESS_DENIED).
uint32_t GuestMoveFile(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                       const std::string& existing, const std::string& new_name, bool has_new_name, uint32_t flags);
uint32_t GuestCopyFile(const GuestPathMap& map, const std::vector<std::string>& writable, const std::string& cwd,
                       const std::string& existing, const std::string& new_name, bool fail_if_exists);

// ---- read-only queries: GetFileAttributesEx and FindFirstFile / FindNextFile ----

// What GetFileAttributesEx(GetFileExInfoStandard) reports (WIN32_FILE_ATTRIBUTE_DATA) and a directory entry carries.
// Times are FILETIMEs (100 ns since 1601).
struct GuestFileData {
    uint32_t attributes = 0;
    uint64_t creation = 0, access = 0, write = 0;
    uint64_t size = 0; // 0 for a directory
};
// The data of a found host file (attributes, times, size).
GuestFileData GuestFileDataOf(const GuestFileLookup& f);
// GetFileAttributesEx on a Win32 name: 0 and `out` filled, otherwise the Win32 error (2 missing file, 3 missing folder,
// 123 bad name) or kFileOpNotModelled.
uint32_t GuestQueryFileData(const GuestPathMap& map, const std::string& cwd, const std::string& name, GuestFileData& out);

struct GuestFindEntry {
    std::string name; // UTF-8
    GuestFileData data;
};
// Windows wildcard match of one name: '*' (any run), '?' (one character), ASCII case-insensitive. A trailing ".*" also
// matches a name without a dot ("*.*" matches every name), as FindFirstFile's DOS rules do.
bool GuestWildcardMatch(const std::string& pattern, const std::string& name);
// The entries FindFirstFile("<folder>\<pattern>") returns, in the order NTFS lists them (case-insensitive by name; "."
// and ".." first, except in a drive root). 0 on success; otherwise ERROR_FILE_NOT_FOUND (2: nothing matches),
// ERROR_PATH_NOT_FOUND (3: the folder is missing or is a file), ERROR_INVALID_NAME (123) or kFileOpNotModelled.
uint32_t GuestListDirectory(const GuestPathMap& map, const std::string& cwd, const std::string& pattern_path,
                            std::vector<GuestFindEntry>& out);

} // namespace macky
