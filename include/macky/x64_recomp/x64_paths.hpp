#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <sys/stat.h>

namespace macky {

// Guest file names for the x64 shims: the one translation from a Windows name (Win32 or NT) to a
// host path. The Win32 file shims and the NT file syscalls both go through GuestPathMap, in the
// order Windows itself uses: kernel32 turns a Win32 name into an NT name
// (RtlDosPathNameToNtPathName_U), the object manager resolves the NT name to a volume and a path,
// and the volume path is what path_map maps to the host. Strings are UTF-8 (UTF-16 at the guest
// boundary, see Utf16ToUtf8 / Utf8ToUtf16); only ASCII letters fold case.

// NT object-manager name of drive C: (what QueryDosDeviceW("C:") answers). Environment, not game
// behaviour: a common volume number for C: on a single-disk GPT Windows 10 install. Every shim that
// turns a DOS path into an NT device path, or back, uses this one value.
constexpr const char* kNtDeviceForDriveC = "\\Device\\HarddiskVolume3";

std::string Utf16ToUtf8(const std::u16string& w); // unpaired surrogates become U+FFFD
std::u16string Utf8ToUtf16(const std::string& s);

// Absolute drive path for a Win32 path (drive-relative, rooted and relative forms resolved against
// cwd, "." and ".." collapsed, '/' accepted as a separator). cwd is an absolute drive path.
std::string AbsoluteDosPath(const std::string& cwd, const std::string& path);

// RtlDosPathNameToNtPathName_U's conversion (Windows rules):
//   C:\x, relative, rooted, drive-relative -> \??\<absolute, normalized>
//   \\.\X  -> \??\X (normalized)        \\?\X -> \??\X (verbatim)
//   \??\X  -> \??\X (verbatim)          \\server\share\x -> \??\UNC\server\share\x
// False for an empty name. file_part (optional) receives the offset, in UTF-16 code units of the
// result, of its last component, or npos when the result ends with a separator.
bool DosPathToNtPath(const std::string& cwd, const std::string& dos, std::string& nt, size_t* file_part = nullptr);

// Result of looking up a guest file name on the host.
struct GuestFileLookup {
    enum Status {
        Found,          // host exists (stat filled in)
        VolumeDevice,   // a drive volume device (\??\C: or \Device\HarddiskVolume3); dos is "C:"
        NameNotFound,   // the parent folder exists, the name does not
        PathNotFound,   // a folder on the way (or the drive) does not exist
        NameInvalid,    // "." / ".." / '/' in an NT name, a malformed name
        PathSyntaxBad,  // an NT name that is not absolute
        NotModelled,    // a namespace the emulation does not model (why says which)
    };
    Status status = NotModelled;
    std::string nt;    // the NT name that was resolved
    std::string dos;   // the drive path it names ("C:\...")
    std::string host;  // host path ("" when no path_map prefix covers dos)
    bool trailing_separator = false; // the name ended with '\' (only a directory may)
    // The name is a device that does not exist (VM / hypervisor / sandbox driver): the object manager
    // fails before any file system sees the open, so even a create disposition ends NAME_NOT_FOUND.
    bool absent_device = false;
    // The name carried an NTFS alternate data stream ("::$DATA" or ":name"); ads_stream is "" for the default stream.
    // host/dos name the base file.
    bool ads = false;
    std::string ads_stream;
    std::string why;
    struct stat st {};

    bool IsDirectory() const { return status == Found && S_ISDIR(st.st_mode); }
    // FILE_ATTRIBUTE_* as Windows reports them for this file (0 unless Found).
    uint32_t Attributes() const;
    // FILETIMEs (100 ns since 1601) of the host file: creation, last access, last write, change.
    void FileTimes(uint64_t out[4]) const;
};

class GuestPathMap {
public:
    // Windows path prefix -> host directory (case-insensitive prefix match, longest wins).
    std::vector<std::pair<std::string, std::string>> prefixes;

    // An NT object name (NtCreateFile's ObjectName with no RootDirectory): \??\, \DosDevices\,
    // \GLOBAL??\, GLOBALROOT and kNtDeviceForDriveC all lead to the same drive path.
    GuestFileLookup FromNt(const std::string& nt) const;
    // A Win32 name: DosPathToNtPath, then FromNt.
    GuestFileLookup FromWin32(const std::string& cwd, const std::string& win) const;
    // Host path for an absolute drive path, "" when no prefix covers it.
    std::string HostForDrivePath(const std::string& dos) const;
};

} // namespace macky
