#pragma once

#include "macky/win32_types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace macky {

/**
 * Virtual File System configuring Windows-to-POSIX root mappings and case-insensitive path resolution.
 */
class Win32Vfs {
public:
    static Win32Vfs& Instance();

    /**
     * Sets the POSIX root directory for game assets (e.g. mapped from C:\ or relative game paths).
     */
    void SetGameRoot(const std::string& posix_path);

    /// Files the guest has opened so far (CreateFileA; the x64 file shims report theirs with NoteFileOpened): how far a game that announces nothing has got while
    /// it starts (progress::Plan::CountLikeLastRun). Any thread.
    static uint64_t FilesOpened();
    static void NoteFileOpened();

    /**
     * Sets the POSIX root directory for user saves/documents (e.g. ~/Documents/Games/<Game>)
     * and ensures the directory exists locally (triggering iCloud download/pinning if available).
     */
    void SetDocumentsRoot(const std::string& posix_path);

    /**
     * Optional relative subpath (e.g. "EA Games/The Sims 2") stripped when routing Windows
     * Documents paths into documents_root_, so saves live directly inside documents_root_
     * without redundant publisher/game nesting.
     */
    void SetDocumentsStripPrefix(const std::string& rel_prefix);

    /**
     * Clears the case-insensitive path resolution cache.
     */
    void ClearCache();
    // Per-directory name index behind the case-insensitive lookup (on by default); tests turn it
    // off to compare with the plain directory scan.
    void SetDirIndexEnabled(bool enabled);

    /**
     * Resolves a Windows path (with '\', optional drive letter, and arbitrary casing) to a POSIX path.
     * For existing files, resolves each segment case-insensitively with caching.
     * For new files (create_mode = true), resolves the parent directory and preserves the final filename.
     */
    std::string ResolvePath(const std::string& win_path, bool create_mode = false);

    /**
     * Folder where generated overrides are written (today only "Graphics Rules.sgr").
     * Default: ~/Library/Application Support/MackyGames/The Sims 2/vfs_overrides. Empty disables
     * the overrides. Reading a file whose name is "Graphics Rules.sgr" resolves to a copy built
     * from the user's own file by BuildMacGraphicsRules; the original on disk is never modified.
     * MACKY_RAW_GRAPHICS_RULES=1 serves the original.
     */
    void SetOverrideRoot(const std::string& posix_path);

    /**
     * Serves one guest file from a host file, read only (the original is never written): a later read
     * resolution of win_path (case-insensitive, either slash) returns posix_path. Writes resolve as if
     * the mapping did not exist. Empty posix_path removes the mapping. Used for files a protection reads
     * from a fixed Windows location (steamclient.dll under Program Files (x86)\Steam).
     */
    void MapFile(const std::string& win_path, const std::string& posix_path);

private:
    Win32Vfs();
    std::string MaybeOverride(const std::string& resolved);
    std::string game_root_;
    std::string documents_root_;
    std::string documents_strip_prefix_;
    std::string override_root_;
};

/**
 * macOS/Metal version of The Sims 2 "Graphics Rules.sgr", built from the user's original text
 * (EA's script is kept; only these decisions change, the same ones Aspyr's macOS port makes):
 *  - textureMemory 0 (unknown) becomes the VRAM our D3D9 device reports, and is capped at 2048 MB,
 *    so the script never falls back to 32 MB or the software rasterizer.
 *  - supportsDirtyRect true -> "setOption DirtyRect $Medium" -> dynamicRenderStrategy 2.
 *  - No NVIDIA driver workarounds (createNVidiaWorkaroundTexture, disableTexMemEstimateAdjustment,
 *    NV3x useShaders false): the device is Metal, the NVIDIA vendor id is only for the card table.
 *  - ScreenModeResolution: maxRes 2048x2048 and defaultRes = host primary display (scaled to fit 2048).
 * Returns false (out untouched) when the text lacks the anchors this expects (not a Sims 2 rules file).
 */
bool BuildMacGraphicsRules(const std::string& original, uint32_t display_width, uint32_t display_height,
                           std::string& out);

// Win32 File API shims
DWORD GetLastError();
void SetLastError(DWORD error);

HANDLE CreateFileA(
    LPCSTR file_name,
    DWORD desired_access,
    DWORD share_mode,
    LPVOID security_attributes,
    DWORD creation_disposition,
    DWORD flags_and_attributes,
    HANDLE template_file);

BOOL ReadFile(
    HANDLE file,
    LPVOID buffer,
    DWORD bytes_to_read,
    LPDWORD bytes_read,
    LPVOID overlapped);

// Read at an absolute offset, as ReadFile does with an OVERLAPPED on a FILE_FLAG_OVERLAPPED handle:
// the handle's position does not move. TRUE with 0 bytes at or past the end (the caller maps that
// to ERROR_HANDLE_EOF when it wants Windows' overlapped behaviour).
BOOL ReadFileAt(HANDLE file, LPVOID buffer, DWORD bytes_to_read, LPDWORD bytes_read, uint64_t offset);

// True when the handle was opened with FILE_FLAG_OVERLAPPED (CreateFileA's flags_and_attributes).
bool IsOverlappedHandle(HANDLE file);

BOOL WriteFile(
    HANDLE file,
    LPCVOID buffer,
    DWORD bytes_to_write,
    LPDWORD bytes_written,
    LPVOID overlapped);

DWORD SetFilePointer(
    HANDLE file,
    LONG distance_to_move,
    PLONG distance_to_move_high,
    DWORD move_method);

DWORD GetFileSize(HANDLE file, LPDWORD file_size_high);
DWORD GetFileAttributesA(LPCSTR file_name);

/**
 * Win32 semantics: creates one directory (not its parents). FALSE + ERROR_ALREADY_EXISTS when it
 * exists, FALSE + ERROR_PATH_NOT_FOUND when the parent is missing.
 */
BOOL CreateDirectoryA(LPCSTR path_name, LPVOID security_attributes);

/**
 * Win32 semantics: copies one file. FALSE + ERROR_FILE_NOT_FOUND when the source is missing,
 * ERROR_FILE_EXISTS when fail_if_exists and the target exists, ERROR_PATH_NOT_FOUND when the
 * target folder is missing. The target is written atomically (.tmp, fsync, rename).
 */
BOOL CopyFileA(LPCSTR existing_file_name, LPCSTR new_file_name, BOOL fail_if_exists);

inline constexpr DWORD ERROR_DIR_NOT_EMPTY = 145;
inline constexpr DWORD ERROR_DIRECTORY = 267;
inline constexpr DWORD MOVEFILE_REPLACE_EXISTING = 0x1;
inline constexpr DWORD MOVEFILE_COPY_ALLOWED = 0x2;
inline constexpr DWORD MOVEFILE_DELAY_UNTIL_REBOOT = 0x4;
inline constexpr DWORD MOVEFILE_WRITE_THROUGH = 0x8;

/**
 * Win32 semantics: deletes one file. FALSE + ERROR_FILE_NOT_FOUND when missing,
 * ERROR_ACCESS_DENIED when the path is a directory.
 */
BOOL DeleteFileA(LPCSTR file_name);

/**
 * Win32 semantics: renames a file or directory. Without MOVEFILE_REPLACE_EXISTING an existing
 * target fails with ERROR_ALREADY_EXISTS; with it the target is replaced atomically (rename(2)).
 * Across volumes (EXDEV) a file is copied (.tmp, fsync, rename) and the source unlinked; Windows
 * only does that with MOVEFILE_COPY_ALLOWED, but Mac volumes do not map to Windows drive letters,
 * so the copy is always allowed (Mac adaptation). MOVEFILE_DELAY_UNTIL_REBOOT is not supported:
 * FALSE + ERROR_ACCESS_DENIED (what Windows returns to a non-administrator).
 */
BOOL MoveFileExA(LPCSTR existing_file_name, LPCSTR new_file_name, DWORD flags);
inline BOOL MoveFileA(LPCSTR existing_file_name, LPCSTR new_file_name) {
    return MoveFileExA(existing_file_name, new_file_name, 0);
}

/**
 * Win32 semantics: removes an empty directory. FALSE + ERROR_DIR_NOT_EMPTY, ERROR_FILE_NOT_FOUND
 * when missing, ERROR_DIRECTORY when the path is a file.
 */
BOOL RemoveDirectoryA(LPCSTR path_name);

/**
 * Win32 semantics: the file ends at the current file pointer (shrinks or zero-extends). Buffered
 * writes are flushed first so the cut lands exactly at the pointer. ERROR_ACCESS_DENIED when the
 * handle was not opened for writing.
 */
BOOL SetEndOfFile(HANDLE file);

BOOL CloseHandle(HANDLE object);

// Standard MackyGames user-data layout:
//   saves:       ~/Documents/Games/<Game>/ (pinned "Keep Downloaded" once per Mac on iCloud Drive)
//   app support: ~/Library/Application Support/MackyGames/<Game>/
struct GameSavePaths {
    std::string docs_root;       // <home>/Documents/Games
    std::string game_docs_dir;   // <home>/Documents/Games/<game_name>
    std::string app_support_dir; // <home>/Library/Application Support/MackyGames/<game_name>
};

// Marks each folder as iCloud Drive "Keep Downloaded" (com.apple.fileprovider.pinned#PX = "1")
// once per Mac, storing the marker outside iCloud in marker_dir/keep-downloaded-applied.
// Non-blocking: if the user later unticks Keep Downloaded in Finder, their choice stands;
// if setxattr fails, no marker is written so the next launch retries.
bool ApplyKeepDownloadedOnce(const std::vector<std::string>& folders, const std::string& marker_dir);

// Creates the standard MackyGames folders, applies Keep Downloaded once, and configures
// Win32Vfs::Instance() with SetDocumentsRoot(game_docs_dir) and SetDocumentsStripPrefix(strip_prefix).
// Pass home_override only in tests; empty uses $HOME.
GameSavePaths ConfigureGameSaveRoot(const std::string& game_name,
                                    const std::string& strip_prefix = {},
                                    const std::string& home_override = {});

// File-mapping objects (CreateFileMapping family). The object is a HANDLE like a file's, so
// CloseHandle / CloseGuestHandle release it. `file` = INVALID_HANDLE_VALUE makes an anonymous
// (page-file) mapping that reads as zeros. `protect` is a PAGE_* value (2 READONLY, 4 READWRITE,
// 8 WRITECOPY); a size of 0 means "the file's size". Fails with GetLastError set (ERROR_ACCESS_DENIED
// for READWRITE on a read-only handle, ERROR_INVALID_PARAMETER for an empty mapping of an empty file).
constexpr DWORD PAGE_READONLY = 0x02, PAGE_READWRITE = 0x04, PAGE_WRITECOPY = 0x08;
constexpr DWORD FILE_MAP_COPY = 0x01, FILE_MAP_WRITE = 0x02, FILE_MAP_READ = 0x04;
HANDLE CreateFileMappingHost(HANDLE file, DWORD protect, uint64_t max_size);
struct FileMappingInfo {
    uint64_t size = 0;
    DWORD protect = 0;
    bool anonymous = true;
};
bool QueryFileMapping(HANDLE mapping, FileMappingInfo* out);
// A private dup of the mapped file's descriptor (the view keeps it after the mapping handle is
// closed); -1 for an anonymous mapping or a bad handle. The caller close()s it.
int DupFileMappingFd(HANDLE mapping);

// Handle-level queries over an open VFS file (the HANDLE behind a guest handle). All fail with
// ERROR_INVALID_HANDLE for anything that is not an open disk file (mapping objects included).
// GetFileTypeHost: FILE_TYPE_DISK (1) for a disk file, FILE_TYPE_UNKNOWN (0) otherwise (no last error).
DWORD GetFileTypeHost(HANDLE file);
// FlushFileBuffers: fflush + fsync of the file. ERROR_ACCESS_DENIED on a handle not opened for writing.
BOOL FlushFileBuffersHost(HANDLE file);
// What GetFileInformationByHandle needs, from fstat (buffered writes are flushed first). Times are FILETIME.
struct HostFileInfo {
    bool is_directory = false;
    bool read_only = false;
    uint64_t creation_time = 0;
    uint64_t access_time = 0;
    uint64_t write_time = 0;
    uint64_t size = 0;
    uint32_t links = 1;
    uint32_t volume_serial = 0;
    uint64_t file_index = 0;
};
bool QueryFileInfoHost(HANDLE file, HostFileInfo* out);
// SetFileTime: null pointer or 0xFFFFFFFFFFFFFFFF leaves that time alone. Needs a handle opened for writing
// (ERROR_ACCESS_DENIED otherwise). Pending buffered writes are flushed first so the mtime sticks.
BOOL SetFileTimeHost(HANDLE file, const uint64_t* creation, const uint64_t* access, const uint64_t* write);

// 32-bit guest handle table for x86 static recompilation (avoids 64-bit pointer truncation)
uint32_t RegisterGuestHandle(HANDLE host_handle);
HANDLE LookupGuestHandle(uint32_t guest_handle);
BOOL CloseGuestHandle(uint32_t guest_handle);

} // namespace macky
