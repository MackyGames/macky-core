// NT registry system calls for PE32+ guests (see the header). Arguments move between guest memory
// and macky/win32_registry.hpp; structures follow the NT x64 layouts (winternl / wdm).

#include "macky/x64_recomp/x64_nt_registry.hpp"

#include "macky/win32_registry.hpp"
#include "macky/x64_recomp/x64_shims_user32_registry.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace macky {

namespace {

using E = X64HybridExecutor;

constexpr uint32_t kStatusSuccess = 0x00000000;
constexpr uint32_t kStatusBufferOverflow = 0x80000005;
constexpr uint32_t kStatusNoMoreEntries = 0x8000001A;
constexpr uint32_t kStatusUnsuccessful = 0xC0000001;
constexpr uint32_t kStatusAccessViolation = 0xC0000005;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008;
constexpr uint32_t kStatusInvalidParameter = 0xC000000D;
constexpr uint32_t kStatusBufferTooSmall = 0xC0000023;
constexpr uint32_t kStatusObjectNameInvalid = 0xC0000033;
constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034;
constexpr uint32_t kStatusObjectPathNotFound = 0xC000003A;
constexpr uint32_t kStatusObjectPathSyntaxBad = 0xC000003B;

// FILETIME of every key's last write: 2022-10-18 00:00:00 UTC (Windows 10 22H2's release).
constexpr uint64_t kLastWrite = 133105248000000000ull;
const char16_t kUserSid[] = u"S-1-5-21-0-0-0-1000";
const char kUserSidA[] = "S-1-5-21-0-0-0-1000";

uint32_t FromLstatus(LSTATUS s) {
    switch (static_cast<uint32_t>(s)) {
        case 0: return kStatusSuccess;
        case 2: return kStatusObjectNameNotFound;      // ERROR_FILE_NOT_FOUND
        case 6: return kStatusInvalidHandle;           // ERROR_INVALID_HANDLE
        case 87: return kStatusInvalidParameter;       // ERROR_INVALID_PARAMETER
        case 234: return kStatusBufferOverflow;        // ERROR_MORE_DATA
        case 259: return kStatusNoMoreEntries;         // ERROR_NO_MORE_ITEMS
        default: return kStatusUnsuccessful;
    }
}

std::u16string Lower(std::u16string s) {
    for (char16_t& c : s)
        if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
    return s;
}

// UNICODE_STRING { USHORT Length, MaximumLength; PWSTR Buffer at +8 }.
uint32_t ReadUnicodeString(E& e, uint64_t us, std::u16string& out) {
    uint16_t len = 0;
    uint64_t buf = 0;
    if (us == 0 || !e.ReadMem(us, &len, 2) || !e.ReadU64(us + 8, buf)) return kStatusAccessViolation;
    if (len & 1) return kStatusObjectNameInvalid;
    out.assign(len / 2, u'\0');
    if (len != 0 && (buf == 0 || !e.ReadMem(buf, out.data(), len))) return kStatusAccessViolation;
    return kStatusSuccess;
}

// A handle the guest passes: a key RegOpenKeyEx / NtOpenKey made. The predefined roots
// (HKEY_LOCAL_MACHINE & co.) are not NT handles.
bool KeyOf(uint64_t h, HKEY& out) {
    out = reinterpret_cast<HKEY>(static_cast<uintptr_t>(h));
    return RegIsKeyHandle(out);
}

struct Target {
    HKEY base = nullptr;
    std::u16string sub;
    bool hku = false;
};

// OBJECT_ATTRIBUTES { ULONG Length; HANDLE RootDirectory (+8); PUNICODE_STRING ObjectName (+0x10); ... }
uint32_t ResolveName(E& e, uint64_t oa, Target& t) {
    uint32_t len = 0;
    uint64_t root = 0, name_p = 0;
    if (oa == 0 || !e.ReadU32(oa, len) || !e.ReadU64(oa + 8, root) || !e.ReadU64(oa + 0x10, name_p))
        return kStatusAccessViolation;
    if (len != 0x30) return kStatusInvalidParameter;
    std::u16string name;
    if (name_p != 0) {
        const uint32_t s = ReadUnicodeString(e, name_p, name);
        if (s != kStatusSuccess) return s;
    }
    if (root != 0) { // relative to an open key
        if (!KeyOf(root, t.base)) return kStatusInvalidHandle;
        if (!name.empty() && name[0] == u'\\') return kStatusObjectPathSyntaxBad;
        t.sub = name;
        return kStatusSuccess;
    }
    if (name.empty() || name[0] != u'\\') return kStatusObjectPathSyntaxBad;
    std::vector<std::u16string> seg;
    size_t i = 1;
    while (i <= name.size()) {
        size_t j = name.find(u'\\', i);
        if (j == std::u16string::npos) j = name.size();
        if (j == i && j < name.size()) return kStatusObjectNameInvalid; // "\\" inside the name
        if (j > i) seg.push_back(name.substr(i, j - i));
        i = j + 1;
    }
    if (seg.empty() || Lower(seg[0]) != u"registry") return kStatusObjectPathNotFound;
    if (seg.size() < 2) return kStatusObjectNameNotFound;
    size_t from = 2;
    const std::u16string hive = Lower(seg[1]);
    if (hive == u"machine") {
        t.base = HKEY_LOCAL_MACHINE;
    } else if (hive == u"user") {
        t.base = HKEY_USERS;
        t.hku = true;
        if (seg.size() >= 3 && Lower(seg[2]) == Lower(kUserSid)) { // the one local user: HKCU
            t.base = HKEY_CURRENT_USER;
            t.hku = false;
        }
        if (seg.size() >= 3 && !t.hku) from = 3;
    } else {
        return kStatusObjectNameNotFound;
    }
    for (size_t k = from; k < seg.size(); ++k) {
        if (k > from) t.sub += u'\\';
        t.sub += seg[k];
    }
    return kStatusSuccess;
}

// \REGISTRY\... path of an open key, root names as the kernel prints them.
std::u16string NtPathOf(HKEY h) {
    std::string disp;
    if (RegGetKeyPath(h, &disp) != 0) return {};
    const size_t sep = disp.find('\\');
    const std::string root = disp.substr(0, sep), rest = sep == std::string::npos ? "" : disp.substr(sep);
    std::string out = "\\REGISTRY";
    if (root == "HKLM") out += "\\MACHINE";
    else if (root == "HKCU") out += std::string("\\USER\\") + kUserSidA;
    else if (root == "HKU") out += "\\USER";
    else out += "\\MACHINE\\SOFTWARE\\CLASSES"; // HKCR
    return RegistryWiden(out + rest);
}

std::u16string LeafOf(const std::u16string& path) {
    const size_t at = path.rfind(u'\\');
    return at == std::u16string::npos ? path : path.substr(at + 1);
}

// A little-endian image of a result structure.
struct Image {
    std::vector<uint8_t> v;
    void Size(size_t n) { if (v.size() < n) v.resize(n, 0); }
    void U32(size_t off, uint32_t x) { Size(off + 4); std::memcpy(&v[off], &x, 4); }
    void U64(size_t off, uint64_t x) { Size(off + 8); std::memcpy(&v[off], &x, 8); }
    void Bytes(size_t off, const void* p, size_t n) { if (n) { Size(off + n); std::memcpy(&v[off], p, n); } }
};

// The kernel's buffer rules: ResultLength is always the full size; a buffer smaller than the fixed
// part is STATUS_BUFFER_TOO_SMALL, one that holds it but not everything gets the prefix and
// STATUS_BUFFER_OVERFLOW.
uint32_t Deliver(E& e, const Image& img, size_t fixed, uint64_t info, uint32_t length, uint64_t result_p) {
    const size_t size = img.v.size();
    if (result_p != 0 && !e.WriteU32(result_p, static_cast<uint32_t>(size))) return kStatusAccessViolation;
    if (length < fixed) return kStatusBufferTooSmall;
    const size_t n = std::min<size_t>(length, size);
    if (n != 0 && (info == 0 || !e.WriteMem(info, img.v.data(), n))) return kStatusAccessViolation;
    return n < size ? kStatusBufferOverflow : kStatusSuccess;
}

// KEY_FULL_INFORMATION-style counts of an open key; the name lengths are in bytes.
uint32_t Stats(HKEY h, RegKeyInfo& ri) { return FromLstatus(RegQueryInfoKey(h, true, &ri)); }

void FillFull(Image& img, const RegKeyInfo& ri) {
    img.U64(0, kLastWrite);
    img.U32(8, 0);           // TitleIndex
    img.U32(12, 0x2C);       // ClassOffset: the Class array starts right after the header
    img.U32(16, 0);          // ClassLength
    img.U32(20, ri.subkeys);
    img.U32(24, ri.max_subkey_len * 2);
    img.U32(28, 0);          // MaxClassLen
    img.U32(32, ri.values);
    img.U32(36, ri.max_value_name_len * 2);
    img.U32(40, ri.max_value_len);
    img.Size(0x2C);
}

// ---- values ------------------------------------------------------------------------------------

struct Value {
    uint32_t type = 0;
    std::u16string name; // as stored (case of the creation)
    std::vector<uint8_t> data;
};

// Value classes (KEY_VALUE_INFORMATION_CLASS).
enum : uint32_t { kValBasic = 0, kValFull = 1, kValPartial = 2, kValFullAlign64 = 3, kValPartialAlign64 = 4 };

uint32_t BuildValue(uint32_t cls, const Value& v, Image& img, size_t& fixed) {
    const size_t nbytes = v.name.size() * 2;
    switch (cls) {
        case kValBasic: // TitleIndex, Type, NameLength, Name[]
            fixed = 12;
            img.U32(0, 0); img.U32(4, v.type); img.U32(8, static_cast<uint32_t>(nbytes));
            img.Bytes(12, v.name.data(), nbytes);
            img.Size(12 + nbytes);
            return kStatusSuccess;
        case kValFull:
        case kValFullAlign64: { // [TitleIndex,] Type, DataOffset, DataLength, NameLength, Name[], Data
            const bool a64 = cls == kValFullAlign64;
            const size_t hdr = a64 ? 16 : 20, align = a64 ? 8 : 4;
            fixed = hdr;
            const size_t doff = (hdr + nbytes + align - 1) & ~(align - 1);
            size_t o = 0;
            if (!a64) { img.U32(0, 0); o = 4; }
            img.U32(o, v.type); img.U32(o + 4, static_cast<uint32_t>(doff));
            img.U32(o + 8, static_cast<uint32_t>(v.data.size())); img.U32(o + 12, static_cast<uint32_t>(nbytes));
            img.Bytes(hdr, v.name.data(), nbytes);
            img.Bytes(doff, v.data.data(), v.data.size());
            img.Size(doff + v.data.size());
            return kStatusSuccess;
        }
        case kValPartial: // TitleIndex, Type, DataLength, Data[]
            fixed = 12;
            img.U32(0, 0); img.U32(4, v.type); img.U32(8, static_cast<uint32_t>(v.data.size()));
            img.Bytes(12, v.data.data(), v.data.size());
            img.Size(12 + v.data.size());
            return kStatusSuccess;
        case kValPartialAlign64: // Type, DataLength, Data[]
            fixed = 8;
            img.U32(0, v.type); img.U32(4, static_cast<uint32_t>(v.data.size()));
            img.Bytes(8, v.data.data(), v.data.size());
            img.Size(8 + v.data.size());
            return kStatusSuccess;
        default: return kStatusInvalidParameter;
    }
}

constexpr size_t kMaxName = 16384; // chars: a value name's limit

// The stored name of the value `name` names (the registry matches case-insensitively).
std::u16string StoredValueName(HKEY h, const std::u16string& name) {
    const std::string want = RegistryNarrow(Lower(name));
    std::vector<char16_t> buf(kMaxName + 1);
    for (DWORD i = 0;; ++i) {
        DWORD cch = static_cast<DWORD>(buf.size());
        if (RegEnumValueW(h, i, buf.data(), &cch, nullptr, nullptr, nullptr) != 0) break;
        std::u16string cand(buf.data(), cch);
        if (RegistryNarrow(Lower(cand)) == want) return cand;
    }
    return name;
}

} // namespace

bool X64CloseRegistryKeyHandle(uint64_t handle) {
    HKEY k = nullptr;
    return KeyOf(handle, k) && RegCloseKey(k) == 0;
}

void RegisterX64NtRegistrySyscalls(X64HybridExecutor& ex) {
    // NtOpenKey(PHANDLE KeyHandle, ACCESS_MASK, POBJECT_ATTRIBUTES) / NtOpenKeyEx(..., ULONG OpenOptions)
    auto open = [](E& e) -> uint32_t {
        const uint64_t out = e.SyscallArg(0);
        X64EnsureRegistrySeeded(e);
        Target t;
        if (uint32_t s = ResolveName(e, e.SyscallArg(2), t); s != kStatusSuccess) return s;
        if (t.hku) { // \Registry\User\.Default always exists
            HKEY d = nullptr;
            if (RegCreateKeyExW(HKEY_USERS, u".DEFAULT", 0, 0, &d, nullptr) == 0) RegCloseKey(d);
        }
        HKEY k = nullptr;
        if (uint32_t s = FromLstatus(RegOpenKeyExW(t.base, t.sub.empty() ? nullptr : t.sub.c_str(), 0, 0, &k));
            s != kStatusSuccess)
            return s;
        if (out == 0 || !e.WriteU64(out, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k)))) {
            RegCloseKey(k);
            return kStatusAccessViolation;
        }
        return kStatusSuccess;
    };
    ex.RegisterSyscall("NtOpenKey", open);
    ex.RegisterSyscall("NtOpenKeyEx", open);

    // NtCreateKey(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG TitleIndex, PUNICODE_STRING Class,
    //             ULONG CreateOptions, PULONG Disposition)
    ex.RegisterSyscall("NtCreateKey", [](E& e) -> uint32_t {
        const uint64_t out = e.SyscallArg(0), disp_p = e.SyscallArg(6);
        X64EnsureRegistrySeeded(e);
        Target t;
        if (uint32_t s = ResolveName(e, e.SyscallArg(2), t); s != kStatusSuccess) return s;
        if (t.hku) {
            HKEY d = nullptr;
            if (RegCreateKeyExW(HKEY_USERS, u".DEFAULT", 0, 0, &d, nullptr) == 0) RegCloseKey(d);
        }
        HKEY k = nullptr;
        DWORD disp = 0;
        if (uint32_t s = FromLstatus(RegCreateKeyExW(t.base, t.sub.empty() ? nullptr : t.sub.c_str(), 0, 0, &k, &disp));
            s != kStatusSuccess)
            return s;
        if (out == 0 || !e.WriteU64(out, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k))) ||
            (disp_p != 0 && !e.WriteU32(disp_p, disp))) {
            RegCloseKey(k);
            return kStatusAccessViolation;
        }
        return kStatusSuccess;
    });

    // NtQueryValueKey(KeyHandle, PUNICODE_STRING ValueName, KEY_VALUE_INFORMATION_CLASS, PVOID, ULONG Length,
    //                 PULONG ResultLength)
    ex.RegisterSyscall("NtQueryValueKey", [](E& e) -> uint32_t {
        HKEY h = nullptr;
        if (!KeyOf(e.SyscallArg(0), h)) return kStatusInvalidHandle;
        const uint32_t cls = static_cast<uint32_t>(e.SyscallArg(2)), length = static_cast<uint32_t>(e.SyscallArg(4));
        if (cls > kValPartialAlign64) return kStatusInvalidParameter;
        X64EnsureRegistrySeeded(e);
        Value v;
        if (e.SyscallArg(1) != 0) {
            if (uint32_t s = ReadUnicodeString(e, e.SyscallArg(1), v.name); s != kStatusSuccess) return s;
        }
        DWORD type = 0, cb = 0;
        if (uint32_t s = FromLstatus(RegQueryValueExW(h, v.name.c_str(), nullptr, &type, nullptr, &cb));
            s != kStatusSuccess)
            return s;
        v.type = type;
        v.data.resize(cb);
        if (cb != 0) {
            DWORD got = cb;
            if (uint32_t s = FromLstatus(RegQueryValueExW(h, v.name.c_str(), nullptr, &type, v.data.data(), &got));
                s != kStatusSuccess)
                return s;
            v.data.resize(got);
        }
        if (cls == kValBasic || cls == kValFull || cls == kValFullAlign64) v.name = StoredValueName(h, v.name);
        Image img;
        size_t fixed = 0;
        if (uint32_t s = BuildValue(cls, v, img, fixed); s != kStatusSuccess) return s;
        return Deliver(e, img, fixed, e.SyscallArg(3), length, e.SyscallArg(5));
    });

    // NtEnumerateValueKey(KeyHandle, ULONG Index, KEY_VALUE_INFORMATION_CLASS, PVOID, ULONG Length, PULONG ResultLength)
    ex.RegisterSyscall("NtEnumerateValueKey", [](E& e) -> uint32_t {
        HKEY h = nullptr;
        if (!KeyOf(e.SyscallArg(0), h)) return kStatusInvalidHandle;
        const uint32_t index = static_cast<uint32_t>(e.SyscallArg(1)), cls = static_cast<uint32_t>(e.SyscallArg(2)),
                       length = static_cast<uint32_t>(e.SyscallArg(4));
        if (cls > kValPartialAlign64) return kStatusInvalidParameter;
        X64EnsureRegistrySeeded(e);
        std::vector<char16_t> name(kMaxName + 1);
        DWORD cch = static_cast<DWORD>(name.size()), type = 0, cb = 0;
        if (uint32_t s = FromLstatus(RegEnumValueW(h, index, name.data(), &cch, &type, nullptr, &cb));
            s != kStatusSuccess)
            return s;
        Value v;
        v.type = type;
        v.name.assign(name.data(), cch);
        v.data.resize(cb);
        if (cb != 0) {
            DWORD cch2 = static_cast<DWORD>(name.size()), got = cb;
            if (uint32_t s = FromLstatus(RegEnumValueW(h, index, name.data(), &cch2, &type, v.data.data(), &got));
                s != kStatusSuccess)
                return s;
            v.data.resize(got);
        }
        Image img;
        size_t fixed = 0;
        if (uint32_t s = BuildValue(cls, v, img, fixed); s != kStatusSuccess) return s;
        return Deliver(e, img, fixed, e.SyscallArg(3), length, e.SyscallArg(5));
    });

    // NtEnumerateKey(KeyHandle, ULONG Index, KEY_INFORMATION_CLASS, PVOID, ULONG Length, PULONG ResultLength)
    // Basic (0), Node (1) and Full (2), each describing the Index-th subkey (name order).
    ex.RegisterSyscall("NtEnumerateKey", [](E& e) -> uint32_t {
        HKEY h = nullptr;
        if (!KeyOf(e.SyscallArg(0), h)) return kStatusInvalidHandle;
        const uint32_t index = static_cast<uint32_t>(e.SyscallArg(1)), cls = static_cast<uint32_t>(e.SyscallArg(2)),
                       length = static_cast<uint32_t>(e.SyscallArg(4));
        if (cls > 2) return kStatusInvalidParameter;
        X64EnsureRegistrySeeded(e);
        std::vector<char16_t> buf(257);
        DWORD cch = static_cast<DWORD>(buf.size());
        if (uint32_t s = FromLstatus(RegEnumKeyExW(h, index, buf.data(), &cch)); s != kStatusSuccess) return s;
        const std::u16string name(buf.data(), cch);
        const size_t nbytes = name.size() * 2;
        Image img;
        size_t fixed = 0;
        if (cls == 0) { // LastWriteTime, TitleIndex, NameLength, Name[]
            fixed = 16;
            img.U64(0, kLastWrite); img.U32(8, 0); img.U32(12, static_cast<uint32_t>(nbytes));
            img.Bytes(16, name.data(), nbytes);
            img.Size(16 + nbytes);
        } else if (cls == 1) { // LastWriteTime, TitleIndex, ClassOffset, ClassLength, NameLength, Name[]
            fixed = 24;
            img.U64(0, kLastWrite); img.U32(8, 0); img.U32(12, 0xFFFFFFFFu); img.U32(16, 0);
            img.U32(20, static_cast<uint32_t>(nbytes));
            img.Bytes(24, name.data(), nbytes);
            img.Size(24 + nbytes);
        } else { // the subkey's counts
            HKEY child = nullptr;
            if (uint32_t s = FromLstatus(RegOpenKeyExW(h, name.c_str(), 0, 0, &child)); s != kStatusSuccess) return s;
            RegKeyInfo ri;
            const uint32_t s = Stats(child, ri);
            RegCloseKey(child);
            if (s != kStatusSuccess) return s;
            fixed = 0x2C;
            FillFull(img, ri);
        }
        return Deliver(e, img, fixed, e.SyscallArg(3), length, e.SyscallArg(5));
    });

    // NtQueryKey(KeyHandle, KEY_INFORMATION_CLASS, PVOID, ULONG Length, PULONG ResultLength)
    // Basic (0), Full (2), Name (3), Cached (4).
    ex.RegisterSyscall("NtQueryKey", [](E& e) -> uint32_t {
        HKEY h = nullptr;
        if (!KeyOf(e.SyscallArg(0), h)) return kStatusInvalidHandle;
        const uint32_t cls = static_cast<uint32_t>(e.SyscallArg(1)), length = static_cast<uint32_t>(e.SyscallArg(3));
        if (cls != 0 && cls != 2 && cls != 3 && cls != 4) return kStatusInvalidParameter;
        X64EnsureRegistrySeeded(e);
        const std::u16string path = NtPathOf(h);
        Image img;
        size_t fixed = 0;
        if (cls == 0) { // the key's own name: the last path component
            const std::u16string leaf = LeafOf(path);
            fixed = 16;
            img.U64(0, kLastWrite); img.U32(8, 0); img.U32(12, static_cast<uint32_t>(leaf.size() * 2));
            img.Bytes(16, leaf.data(), leaf.size() * 2);
            img.Size(16 + leaf.size() * 2);
        } else if (cls == 3) { // NameLength, Name[]: the full path
            fixed = 4;
            img.U32(0, static_cast<uint32_t>(path.size() * 2));
            img.Bytes(4, path.data(), path.size() * 2);
            img.Size(4 + path.size() * 2);
        } else {
            RegKeyInfo ri;
            if (uint32_t s = Stats(h, ri); s != kStatusSuccess) return s;
            if (cls == 2) {
                fixed = 0x2C;
                FillFull(img, ri);
            } else { // KEY_CACHED_INFORMATION, fixed size
                fixed = 0x24;
                img.U64(0, kLastWrite); img.U32(8, 0); img.U32(12, ri.subkeys);
                img.U32(16, ri.max_subkey_len * 2); img.U32(20, ri.values);
                img.U32(24, ri.max_value_name_len * 2); img.U32(28, ri.max_value_len);
                img.U32(32, static_cast<uint32_t>(LeafOf(path).size() * 2));
                img.Size(0x24);
            }
        }
        return Deliver(e, img, fixed, e.SyscallArg(2), length, e.SyscallArg(4));
    });
}

} // namespace macky
