#pragma once

#include "macky/win32_types.hpp"

#include <string>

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

    /**
     * Sets the POSIX root directory for user saves/documents (e.g. ~/Documents/Games/<Game>)
     * and ensures the directory exists locally (triggering iCloud download/pinning if available).
     */
    void SetDocumentsRoot(const std::string& posix_path);

    /**
     * Clears the case-insensitive path resolution cache.
     */
    void ClearCache();

    /**
     * Resolves a Windows path (with '\', optional drive letter, and arbitrary casing) to a POSIX path.
     * For existing files, resolves each segment case-insensitively with caching.
     * For new files (create_mode = true), resolves the parent directory and preserves the final filename.
     */
    std::string ResolvePath(const std::string& win_path, bool create_mode = false);

private:
    Win32Vfs() = default;
    std::string game_root_;
    std::string documents_root_;
};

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
BOOL CloseHandle(HANDLE object);

// 32-bit guest handle table for x86 static recompilation (avoids 64-bit pointer truncation)
uint32_t RegisterGuestHandle(HANDLE host_handle);
HANDLE LookupGuestHandle(uint32_t guest_handle);
BOOL CloseGuestHandle(uint32_t guest_handle);

} // namespace macky
