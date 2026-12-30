#include "macky/x64_recomp/x64_paths.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <strings.h>

namespace macky {

namespace {

char LowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

std::string LowerAscii(std::string s) {
    for (char& c : s) c = LowerAscii(c);
    return s;
}

bool StartsWithNoCase(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (LowerAscii(s[i]) != LowerAscii(prefix[i])) return false;
    }
    return true;
}

// `prefix` followed by a separator or the end of `s`; rest receives what follows the prefix.
bool StartsWithComponent(const std::string& s, const std::string& prefix, std::string& rest) {
    if (!StartsWithNoCase(s, prefix) || (s.size() > prefix.size() && s[prefix.size()] != '\\')) return false;
    rest = s.substr(prefix.size());
    return true;
}

// Device/link names a real bare-metal Windows does not have: hypervisor, VM-guest-tools and sandbox
// drivers. Games and anti-tamper probe them (\\.\VBoxMiniRdrDN, \??\GLOBALROOT\device\vmsmb ...) to
// detect a VM; on the machine we present they are simply absent. Exact names plus the driver families
// that publish several devices (vbox*, vmware*, qemu*). Anything else stays "not modelled".
bool IsAbsentVirtualizationDevice(const std::string& name) {
    static const char* const kExact[] = {"vmsmb", "vmbus", "vmci", "vmmouse", "vmhgfs", "vmx86", "hgfs", "sbiedrv",
                                         "sbiedll", "hvsocket", "vmgenerationcounter", "prl_tg", "prl_pv"};
    static const char* const kPrefix[] = {"vbox", "vmware", "qemu"};
    // Filter / debugger / cheat drivers a clean Windows does not have (Interception input filter, SoftICE and
    // its relatives, Syser, Regmon/Filemon, Cheat Engine's DBK driver, ...): anti-tamper probes them as DOS devices.
    static const char* const kDebuggerExact[] = {"sice", "ntice", "siwvid", "trw", "iceext", "syser", "syserdbgmsg",
                                                 "syserboot", "regmonex", "filemon", "procmondebuglogger", "dbgv",
                                                 "extremeinjector", "driver"};
    static const char* const kDebuggerPrefix[] = {"dbk", "cedriver"};
    const std::string n = LowerAscii(name);
    for (const char* e : kExact) if (n == e) return true;
    for (const char* p : kPrefix) if (n.rfind(p, 0) == 0) return true;
    for (const char* e : kDebuggerExact) if (n == e) return true;
    for (const char* p : kDebuggerPrefix) if (n.rfind(p, 0) == 0) return true;
    // "interception" + digits (the guest enumerates interception00, 01 ... past 99, "%02d" widening to interception100); "interception_foo" stays unmodelled.
    static const char kIcp[] = "interception";
    if (n.rfind(kIcp, 0) == 0) {
        const std::string d = n.substr(sizeof(kIcp) - 1);
        if (!d.empty() && std::all_of(d.begin(), d.end(), [](char c) { return c >= '0' && c <= '9'; })) return true;
    }
    return false;
}

// First component of "\name[\more]" ("" when it is not of that shape); *deeper = there is a "\more".
std::string FirstComponent(const std::string& s, bool* deeper) {
    if (s.size() < 2 || s[0] != '\\') return std::string();
    const size_t j = s.find('\\', 1);
    if (deeper) *deeper = j != std::string::npos && j + 1 < s.size();
    return s.substr(1, j == std::string::npos ? std::string::npos : j - 1);
}

bool IsDriveLetter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

// Collapses "." / ".." / empty components of a backslash-separated tail (no root), keeping a
// trailing separator (Win32 normalization of \\.\ and UNC tails).
std::string CollapseTail(const std::string& tail) {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= tail.size()) {
        size_t j = tail.find('\\', i);
        if (j == std::string::npos) j = tail.size();
        const std::string part = tail.substr(i, j - i);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        i = j + 1;
    }
    std::string out;
    for (size_t k = 0; k < parts.size(); ++k) out += (k ? "\\" : "") + parts[k];
    if (!tail.empty() && tail.back() == '\\' && !out.empty()) out += '\\';
    return out;
}

uint64_t FileTimeFrom(const struct timespec& ts) {
    constexpr int64_t kEpochDelta = 11644473600ll; // seconds from 1601-01-01 to 1970-01-01
    const int64_t secs = static_cast<int64_t>(ts.tv_sec) + kEpochDelta;
    return secs < 0 ? 0 : static_cast<uint64_t>(secs) * 10000000ull + static_cast<uint64_t>(ts.tv_nsec) / 100;
}

} // namespace

std::string Utf16ToUtf8(const std::u16string& w) {
    std::string out;
    for (size_t i = 0; i < w.size(); ++i) {
        uint32_t c = w[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (static_cast<uint32_t>(w[i + 1]) - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

std::u16string Utf8ToUtf16(const std::string& s) {
    std::u16string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        uint32_t c = 0xFFFD;
        size_t n = 1;
        if (b < 0x80) { c = b; }
        else if ((b & 0xE0) == 0xC0) { c = b & 0x1F; n = 2; }
        else if ((b & 0xF0) == 0xE0) { c = b & 0x0F; n = 3; }
        else if ((b & 0xF8) == 0xF0) { c = b & 0x07; n = 4; }
        if (n > 1) {
            if (i + n > s.size()) { c = 0xFFFD; n = 1; }
            else {
                for (size_t k = 1; k < n; ++k) {
                    const unsigned char t = static_cast<unsigned char>(s[i + k]);
                    if ((t & 0xC0) != 0x80) { c = 0xFFFD; n = k; break; }
                    c = (c << 6) | (t & 0x3F);
                }
            }
        }
        i += n;
        if (c >= 0x10000) {
            c -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (c >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(c));
        }
    }
    return out;
}

std::string AbsoluteDosPath(const std::string& cwd, const std::string& path) {
    std::string p = path;
    for (char& c : p) if (c == '/') c = '\\';
    std::string full;
    if (p.size() >= 2 && p[1] == ':') {
        if (p.size() >= 3 && p[2] == '\\') {
            full = p;
        } else if (LowerAscii(p[0]) == LowerAscii(cwd.empty() ? 'C' : cwd[0])) {
            full = cwd + "\\" + p.substr(2); // drive-relative on the current drive
        } else {
            full = p.substr(0, 2) + "\\" + p.substr(2); // another drive: its root (no per-drive cwd)
        }
    } else if (!p.empty() && p[0] == '\\') {
        full = cwd.substr(0, 2) + p;
    } else {
        full = cwd + "\\" + p;
    }
    std::string out = full.substr(0, 2) + "\\";
    const std::string tail = CollapseTail(full.size() > 3 ? full.substr(3) : std::string());
    out += tail;
    if (!out.empty() && out.back() == '\\' && out.size() > 3) out.pop_back();
    return out;
}

bool DosPathToNtPath(const std::string& cwd, const std::string& dos, std::string& nt, size_t* file_part) {
    if (dos.empty()) return false;
    if (dos.rfind("\\??\\", 0) == 0) {
        nt = dos; // already an NT name: passed through untouched
    } else if (dos.rfind("\\\\?\\", 0) == 0) {
        nt = "\\??\\" + dos.substr(4); // Win32 file namespace: verbatim
    } else {
        std::string p = dos;
        for (char& c : p) if (c == '/') c = '\\';
        if (p.rfind("\\\\.\\", 0) == 0) {
            nt = "\\??\\" + CollapseTail(p.substr(4)); // Win32 device namespace
        } else if (p.rfind("\\\\", 0) == 0) {
            nt = "\\??\\UNC\\" + CollapseTail(p.substr(2));
        } else {
            std::string abs = AbsoluteDosPath(cwd, p);
            if (p.back() == '\\' && abs.size() > 3) abs += '\\'; // GetFullPathName keeps it
            nt = "\\??\\" + abs;
        }
    }
    if (file_part) {
        const size_t slash = nt.find_last_of('\\');
        *file_part = slash + 1 >= nt.size() ? std::string::npos : Utf8ToUtf16(nt.substr(0, slash + 1)).size();
    }
    return true;
}

uint32_t GuestFileLookup::Attributes() const {
    if (status != Found) return 0;
    uint32_t attr = S_ISDIR(st.st_mode) ? 0x10 : 0x20; // FILE_ATTRIBUTE_DIRECTORY / _ARCHIVE
    if (!(st.st_mode & S_IWUSR)) attr |= 0x1;            // FILE_ATTRIBUTE_READONLY
    return attr;
}

void GuestFileLookup::FileTimes(uint64_t out[4]) const {
#if defined(__APPLE__)
    out[0] = FileTimeFrom(st.st_birthtimespec);
    out[1] = FileTimeFrom(st.st_atimespec);
    out[2] = FileTimeFrom(st.st_mtimespec);
    out[3] = FileTimeFrom(st.st_ctimespec);
#else
    out[0] = FileTimeFrom(st.st_mtim);
    out[1] = FileTimeFrom(st.st_atim);
    out[2] = FileTimeFrom(st.st_mtim);
    out[3] = FileTimeFrom(st.st_ctim);
#endif
}

std::string GuestPathMap::HostForDrivePath(const std::string& dos) const {
    const std::string low = LowerAscii(dos);
    size_t best = 0;
    std::string host;
    for (const auto& [prefix, dir] : prefixes) {
        std::string pl = LowerAscii(prefix);
        while (pl.size() > 3 && pl.back() == '\\') pl.pop_back();
        if (pl.empty()) continue;
        const bool match = low == pl || (low.rfind(pl, 0) == 0 && (pl.back() == '\\' || low[pl.size()] == '\\'));
        if (match && pl.size() >= best) {
            best = pl.size();
            std::string rest = dos.substr(pl.size());
            for (char& c : rest) if (c == '\\') c = '/';
            host = dir + rest;
        }
    }
    return host;
}

GuestFileLookup GuestPathMap::FromNt(const std::string& nt_name) const {
    GuestFileLookup r;
    r.nt = nt_name;
    if (nt_name.empty() || nt_name[0] != '\\') {
        r.status = GuestFileLookup::PathSyntaxBad;
        return r;
    }
    auto not_modelled = [&](const std::string& why) {
        r.status = GuestFileLookup::NotModelled;
        r.why = why;
        return r;
    };
    // Object-manager walk down to a volume path: the DOS-device directories (\??, its alias
    // \DosDevices and the global \GLOBAL??), the GLOBALROOT link back to the root, and the volume
    // device of drive C:.
    std::string s = nt_name, dos;
    for (int hop = 0; dos.empty(); ++hop) {
        if (hop == 4) return not_modelled("symbolic link chain in " + nt_name);
        std::string rest;
        const bool dos_dir = StartsWithComponent(s, "\\??", rest) || StartsWithComponent(s, "\\DosDevices", rest) ||
                             StartsWithComponent(s, "\\GLOBAL??", rest);
        if (dos_dir) {
            if (rest.empty()) return not_modelled("opening the object directory " + s);
            rest = rest.substr(1);
            if (rest.size() >= 2 && IsDriveLetter(rest[0]) && rest[1] == ':') {
                if (rest.size() == 2) {
                    const char drive = static_cast<char>(std::toupper(static_cast<unsigned char>(rest[0])));
                    bool exists = drive == 'C';
                    for (const auto& kv : prefixes) {
                        if (!kv.first.empty() && std::toupper(static_cast<unsigned char>(kv.first[0])) == drive) exists = true;
                    }
                    if (!exists) { r.status = GuestFileLookup::NameNotFound; return r; }
                    r.status = GuestFileLookup::VolumeDevice;
                    r.dos = std::string(1, drive) + ":";
                    return r;
                }
                if (rest[2] != '\\') { // "C:x" is not a name in \??
                    r.status = GuestFileLookup::NameNotFound;
                    return r;
                }
                dos = rest;
                break;
            }
            std::string after;
            if (StartsWithComponent(rest, "GLOBALROOT", after)) {
                if (after.empty()) return not_modelled("opening the object-manager root");
                s = after; // GLOBALROOT -> "" : the rest is an absolute object name
                continue;
            }
            if (StartsWithComponent(rest, "UNC", after)) return not_modelled("UNC path " + nt_name);
            {
                bool deeper = false;
                if (IsAbsentVirtualizationDevice(FirstComponent("\\" + rest, &deeper))) {
                    r.status = deeper ? GuestFileLookup::PathNotFound : GuestFileLookup::NameNotFound;
                    r.absent_device = true;
                    return r;
                }
            }
            return not_modelled("DOS device " + rest.substr(0, rest.find('\\')));
        }
        if (StartsWithComponent(s, kNtDeviceForDriveC, rest)) {
            if (rest.empty()) {
                r.status = GuestFileLookup::VolumeDevice;
                r.dos = "C:";
                return r;
            }
            dos = "C:" + rest;
            break;
        }
        {
            // \Device\<name>: an absent VM/hypervisor/sandbox device. \Device exists, so the last
            // component missing is NAME_NOT_FOUND; a path through the missing device is PATH_NOT_FOUND.
            std::string dev_rest;
            if (StartsWithComponent(s, "\\Device", dev_rest) && !dev_rest.empty()) {
                bool deeper = false;
                if (IsAbsentVirtualizationDevice(FirstComponent(dev_rest, &deeper))) {
                    r.status = deeper ? GuestFileLookup::PathNotFound : GuestFileLookup::NameNotFound;
                    r.absent_device = true;
                    return r;
                }
            }
        }
        return not_modelled("NT namespace of " + s);
    }

    // The drive: C: always exists; another letter only when path_map maps something on it.
    const char drive = static_cast<char>(std::toupper(static_cast<unsigned char>(dos[0])));
    bool drive_exists = drive == 'C';
    for (const auto& kv : prefixes) {
        if (!kv.first.empty() && std::toupper(static_cast<unsigned char>(kv.first[0])) == drive) drive_exists = true;
    }
    if (!drive_exists) {
        r.status = GuestFileLookup::PathNotFound;
        return r;
    }
    // Components: the object name is used as given (no "." / ".." processing, '\' only).
    if (dos.size() > 3 && dos.back() == '\\') {
        r.trailing_separator = true;
        dos.pop_back();
    }
    const std::string tail = dos.substr(3);
    // NTFS alternate data streams: "file::$DATA" (the unnamed default stream, the file itself) and
    // "file:<name>[:$DATA]" (a named stream). Only the last component may carry one; the host view has
    // no streams, so a named stream never exists.
    std::string stream_name;
    size_t i = 0;
    while (!tail.empty() && i <= tail.size()) {
        size_t j = tail.find('\\', i);
        if (j == std::string::npos) j = tail.size();
        const std::string part = tail.substr(i, j - i);
        if (part.empty() || part == "." || part == "..") { r.status = GuestFileLookup::NameInvalid; return r; }
        for (char c : part) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20 || std::strchr("/<>\"|?*", c) != nullptr) { r.status = GuestFileLookup::NameInvalid; return r; }
        }
        const size_t colon = part.find(':');
        if (colon != std::string::npos) {
            // NTFS forbids ':' in any non-final directory component (e.g. a double-prefixed "C:\a\C:\b").
            // Windows returns STATUS_OBJECT_NAME_INVALID / ERROR_INVALID_NAME (123).
            if (j != tail.size()) { r.status = GuestFileLookup::NameInvalid; return r; }
            if (colon == 0) { r.status = GuestFileLookup::NameInvalid; return r; } // ":stream" with no file name
            const std::string spec = part.substr(colon + 1);
            const size_t colon2 = spec.find(':');
            if (colon2 != std::string::npos) {
                const std::string type = spec.substr(colon2 + 1);
                if (type.find(':') != std::string::npos) { r.status = GuestFileLookup::NameInvalid; return r; }
                if (type.size() != 5 || ::strncasecmp(type.c_str(), "$DATA", 5) != 0)
                    return not_modelled("alternate data stream type in " + nt_name);
                stream_name = spec.substr(0, colon2);
            } else {
                if (spec.empty()) return not_modelled("empty alternate data stream name in " + nt_name);
                stream_name = spec;
            }
            r.ads = true;
            r.ads_stream = stream_name;
            dos.resize(dos.size() - (part.size() - colon)); // the base file name only
        }
        i = j + 1;
    }
    r.dos = dos;
    r.host = HostForDrivePath(dos);
    if (!r.host.empty() && ::stat(r.host.c_str(), &r.st) == 0) {
        if (!stream_name.empty()) { // the base file exists, the named stream does not (the host has none)
            r.status = GuestFileLookup::NameNotFound;
            return r;
        }
        if (r.ads && S_ISDIR(r.st.st_mode)) return not_modelled("default data stream of a directory in " + nt_name);
        r.status = GuestFileLookup::Found;
        return r;
    }
    if (dos.size() <= 3) return not_modelled("drive root " + dos + " is not mapped to the host");
    // Missing: NAME_NOT_FOUND when the folder holding it exists, PATH_NOT_FOUND otherwise.
    const std::string parent = dos.substr(0, dos.find_last_of('\\'));
    bool parent_exists = parent.size() <= 2; // the drive root
    if (!parent_exists) {
        const std::string ph = HostForDrivePath(parent);
        struct stat pb {};
        parent_exists = !ph.empty() && ::stat(ph.c_str(), &pb) == 0 && S_ISDIR(pb.st_mode);
    }
    r.status = parent_exists ? GuestFileLookup::NameNotFound : GuestFileLookup::PathNotFound;
    return r;
}

GuestFileLookup GuestPathMap::FromWin32(const std::string& cwd, const std::string& win) const {
    std::string nt;
    if (!DosPathToNtPath(cwd, win, nt)) {
        GuestFileLookup r;
        r.status = GuestFileLookup::NameInvalid;
        return r;
    }
    return FromNt(nt);
}

} // namespace macky
