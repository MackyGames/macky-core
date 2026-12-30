// version.dll / kernelbase.dll file-version family for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_version.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint32_t kErrorFileNotFound = 2;
constexpr uint32_t kErrorPathNotFound = 3;
constexpr uint32_t kErrorAccessDenied = 5;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorBadExeFormat = 193;
constexpr uint32_t kErrorResourceTypeNotFound = 1813;
constexpr uint64_t kTebLastError = 0x68;

// The Windows build the process reports in KUSER_SHARED_DATA / the PEB (x64_hybrid.cpp): 10.0.19045.
constexpr uint32_t kOsMajor = 10, kOsMinor = 0, kOsBuild = 19045, kOsRevision = 5371;

void SetLastError(X64HybridExecutor& ex, uint32_t code) { ex.WriteU32(ex.Teb() + kTebLastError, code); }
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
char16_t Fold(char16_t c) { return (c >= u'A' && c <= u'Z') ? static_cast<char16_t>(c + 32) : c; }
bool EqualNoCase(const std::u16string& a, const std::u16string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (Fold(a[i]) != Fold(b[i])) return false;
    return true;
}
std::u16string Widen(const std::string& s) {
    std::u16string w;
    for (unsigned char c : s) w.push_back(c);
    return w;
}
std::string BaseName(const std::string& path) {
    const size_t p = path.find_last_of("\\/");
    return p == std::string::npos ? path : path.substr(p + 1);
}

uint16_t U16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
uint32_t U32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
size_t Align4(size_t v) { return (v + 3) & ~size_t{3}; }

// ---- PE resource reader (pread on demand: the game's exe can be hundreds of MB) --------------------------------

struct FileReader {
    int fd = -1;
    explicit FileReader(const std::string& path) { fd = ::open(path.c_str(), O_RDONLY); }
    ~FileReader() { if (fd >= 0) ::close(fd); }
    bool Read(uint64_t off, void* dst, size_t n) const {
        if (fd < 0) return false;
        uint8_t* d = static_cast<uint8_t*>(dst);
        while (n) {
            const ssize_t r = ::pread(fd, d, n, static_cast<off_t>(off));
            if (r <= 0) return false;
            d += r; off += static_cast<uint64_t>(r); n -= static_cast<size_t>(r);
        }
        return true;
    }
};

struct Section { uint32_t va, vsize, raw, rawsize; };

bool RvaToOffset(const std::vector<Section>& secs, uint32_t rva, uint32_t& off) {
    for (const Section& s : secs) {
        const uint32_t span = std::max(s.vsize, s.rawsize);
        if (rva >= s.va && rva < s.va + span) { off = s.raw + (rva - s.va); return true; }
    }
    return false;
}

// ---- VS_VERSIONINFO node walking -------------------------------------------------------------------------------

struct Node {
    size_t start = 0, end = 0;       // whole node
    std::u16string key;
    size_t value_off = 0;
    uint32_t value_len = 0;          // as stored (wValueLength)
    uint16_t type = 0;
    size_t children = 0;             // offset of the first child
};

bool ParseNode(const uint8_t* b, size_t size, size_t start, size_t limit, Node& n) {
    if (start + 6 > limit || limit > size) return false;
    const size_t len = U16(b + start);
    if (len < 6 || start + len > limit) return false;
    n.start = start;
    n.end = start + len;
    n.value_len = U16(b + start + 2);
    n.type = U16(b + start + 4);
    size_t p = start + 6;
    n.key.clear();
    while (true) {
        if (p + 2 > n.end) return false;
        const char16_t c = static_cast<char16_t>(U16(b + p));
        p += 2;
        if (c == 0) break;
        n.key.push_back(c);
    }
    n.value_off = Align4(p);
    size_t vbytes = n.type == 1 ? size_t{n.value_len} * 2 : size_t{n.value_len};
    if (n.value_off > n.end) n.value_off = n.end;
    if (n.value_off + vbytes > n.end) vbytes = n.end - n.value_off; // clamp a sloppy wValueLength
    n.children = Align4(n.value_off + vbytes);
    return true;
}

// ---- block builder -------------------------------------------------------------------------------------------

struct Builder {
    std::vector<uint8_t> out;
    void P16(uint16_t v) { out.push_back(v & 0xFF); out.push_back(v >> 8); }
    void P32(uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void Pad() { while (out.size() % 4) out.push_back(0); }
    // Opens a node; returns its start so Close can patch wLength.
    size_t Open(const std::u16string& key, uint16_t value_len, uint16_t type) {
        Pad();
        const size_t s = out.size();
        P16(0); P16(value_len); P16(type);
        for (char16_t c : key) P16(c);
        P16(0);
        Pad();
        return s;
    }
    void Close(size_t s) {
        const uint16_t len = static_cast<uint16_t>(out.size() - s);
        out[s] = len & 0xFF; out[s + 1] = len >> 8;
    }
    void StringEntry(const std::string& key, const std::string& value) {
        const std::u16string v = Widen(value);
        const size_t s = Open(Widen(key), static_cast<uint16_t>(v.size() + 1), 1);
        for (char16_t c : v) P16(c);
        P16(0);
        Close(s);
    }
};

bool IsSystemDir(const std::string& dir_lower) {
    return dir_lower.empty() || dir_lower == "c:\\windows" || dir_lower == "c:\\windows\\system32" ||
           dir_lower == "c:\\windows\\syswow64";
}

} // namespace

namespace verinfo {

LoadStatus ReadPeVersionResource(const std::string& host_path, std::vector<uint8_t>& block) {
    FileReader f(host_path);
    if (f.fd < 0) return LoadStatus::IoError;
    uint8_t dos[0x40];
    if (!f.Read(0, dos, sizeof(dos)) || dos[0] != 'M' || dos[1] != 'Z') return LoadStatus::NotPe;
    const uint32_t pe = U32(dos + 0x3C);
    uint8_t hdr[24];
    if (!f.Read(pe, hdr, sizeof(hdr)) || std::memcmp(hdr, "PE\0\0", 4) != 0) return LoadStatus::NotPe;
    const uint16_t nsec = U16(hdr + 6), opt_size = U16(hdr + 20);
    uint8_t opt[0x100];
    if (opt_size < 0x70 || !f.Read(pe + 24, opt, std::min<size_t>(sizeof(opt), opt_size))) return LoadStatus::NotPe;
    const uint16_t magic = U16(opt);
    size_t dd;
    if (magic == 0x10B) dd = 0x60; else if (magic == 0x20B) dd = 0x70; else return LoadStatus::NotPe;
    if (dd + 24 > sizeof(opt) || dd + 24 > opt_size) return LoadStatus::NoVersionResource;
    const uint32_t res_rva = U32(opt + dd + 16), res_size = U32(opt + dd + 20);
    std::vector<Section> secs;
    for (uint16_t i = 0; i < nsec && i < 96; ++i) {
        uint8_t sh[40];
        if (!f.Read(pe + 24 + opt_size + 40ull * i, sh, 40)) return LoadStatus::NotPe;
        secs.push_back({U32(sh + 12), U32(sh + 8), U32(sh + 20), U32(sh + 16)});
    }
    if (res_rva == 0 || res_size == 0) return LoadStatus::NoVersionResource;
    uint32_t res_off = 0;
    if (!RvaToOffset(secs, res_rva, res_off)) return LoadStatus::NoVersionResource;

    struct Entry { uint32_t id; uint32_t off; bool dir; };
    auto list = [&](uint32_t dir_off, std::vector<Entry>& es) {
        uint8_t d[16];
        if (!f.Read(res_off + dir_off, d, 16)) return false;
        const uint32_t n = U16(d + 12) + U16(d + 14);
        if (n > 4096) return false;
        for (uint32_t i = 0; i < n; ++i) {
            uint8_t e[8];
            if (!f.Read(res_off + dir_off + 16 + 8ull * i, e, 8)) return false;
            const uint32_t name = U32(e), off = U32(e + 4);
            if (name & 0x80000000u) continue; // named entries are never RT_VERSION / ids we want
            es.push_back({name, off & 0x7FFFFFFFu, (off & 0x80000000u) != 0});
        }
        return true;
    };
    std::vector<Entry> types;
    if (!list(0, types)) return LoadStatus::NoVersionResource;
    const Entry* ver = nullptr;
    for (const Entry& e : types) if (e.id == 16 && e.dir) ver = &e;
    if (!ver) return LoadStatus::NoVersionResource;
    std::vector<Entry> names;
    if (!list(ver->off, names) || names.empty()) return LoadStatus::NoVersionResource;
    const Entry* name = &names[0];
    for (const Entry& e : names) if (e.id == 1) { name = &e; break; }
    if (!name->dir) return LoadStatus::NoVersionResource;
    std::vector<Entry> langs;
    if (!list(name->off, langs) || langs.empty()) return LoadStatus::NoVersionResource;
    const Entry* lang = &langs[0];
    for (const Entry& e : langs) if (e.id == 0x0409) { lang = &e; break; }
    if (lang == &langs[0]) for (const Entry& e : langs) if (e.id == 0) { lang = &e; break; }
    if (lang->dir) return LoadStatus::NoVersionResource;
    uint8_t de[16];
    if (!f.Read(res_off + lang->off, de, 16)) return LoadStatus::NoVersionResource;
    const uint32_t data_rva = U32(de), data_size = U32(de + 4);
    uint32_t data_off = 0;
    if (data_size < 6 || data_size > (64u << 20) || !RvaToOffset(secs, data_rva, data_off)) return LoadStatus::NoVersionResource;
    block.assign(data_size, 0);
    if (!f.Read(data_off, block.data(), data_size)) { block.clear(); return LoadStatus::NoVersionResource; }
    return LoadStatus::Ok;
}

bool IsSyntheticSystemFile(const std::string& win_path) {
    static const char* const kNames[] = {
        "ntdll", "kernel32", "kernelbase", "user32", "gdi32", "advapi32", "shell32", "ole32", "oleaut32", "combase",
        "ws2_32", "winmm", "version", "msvcrt", "ucrtbase", "msvcp_win", "d3d9", "d3d11", "d3d12", "dxgi", "dinput8",
        "dsound", "iphlpapi", "shlwapi", "comctl32", "comdlg32", "crypt32", "setupapi", "wininet", "winhttp",
        "secur32", "bcrypt", "rpcrt4", "sechost", "imm32", "ntmarta", "win32u", "wintrust", "powrprof", "psapi",
        "dwmapi", "user32", "xinput1_4", "mmdevapi", "avrt", "cfgmgr32", "devobj", "wldap32", "netapi32", "userenv"};
    const std::string lower = Lower(win_path);
    const size_t slash = lower.find_last_of("\\/");
    std::string dir = slash == std::string::npos ? std::string() : lower.substr(0, slash);
    std::replace(dir.begin(), dir.end(), '/', '\\');
    if (!IsSystemDir(dir)) return false;
    const std::string base = slash == std::string::npos ? lower : lower.substr(slash + 1);
    const size_t dot = base.rfind('.');
    if (dot == std::string::npos) return false;
    const std::string ext = base.substr(dot);
    if (ext != ".dll" && ext != ".exe" && ext != ".sys") return false;
    const std::string stem = base.substr(0, dot);
    for (const char* n : kNames) if (stem == n) return true;
    return false;
}

std::vector<uint8_t> BuildSyntheticBlock(const std::string& file_name) {
    const std::string name = BaseName(file_name);
    const std::string lower = Lower(name);
    const bool is_exe = lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".exe") == 0;
    char ver[64];
    std::snprintf(ver, sizeof(ver), "%u.%u.%u.%u", kOsMajor, kOsMinor, kOsBuild, kOsRevision);
    const std::string file_ver = std::string(ver) + " (WinBuild.160101.0800)";
    std::string stem = lower.substr(0, lower.rfind('.'));

    Builder b;
    const size_t root = b.Open(u"VS_VERSION_INFO", 52, 0);
    b.P32(0xFEEF04BD); b.P32(0x00010000);
    b.P32((kOsMajor << 16) | kOsMinor); b.P32((kOsBuild << 16) | kOsRevision); // FileVersion
    b.P32((kOsMajor << 16) | kOsMinor); b.P32((kOsBuild << 16) | kOsRevision); // ProductVersion
    b.P32(0x3F); b.P32(0);                                                       // flags mask, flags
    b.P32(0x00040004);                                                           // VOS_NT_WINDOWS32
    b.P32(is_exe ? 1 : 2); b.P32(0);                                             // VFT_APP / VFT_DLL, subtype
    b.P32(0); b.P32(0);                                                          // date
    {
        const size_t sfi = b.Open(u"StringFileInfo", 0, 1);
        const size_t tbl = b.Open(u"040904b0", 0, 1);
        b.StringEntry("CompanyName", "Microsoft Corporation");
        b.StringEntry("FileDescription", "Windows NT " + stem);
        b.StringEntry("FileVersion", file_ver);
        b.StringEntry("InternalName", stem);
        b.StringEntry("LegalCopyright", "\xA9 Microsoft Corporation. All rights reserved.");
        b.StringEntry("OriginalFilename", name);
        b.StringEntry("ProductName", "Microsoft\xAE Windows\xAE Operating System");
        b.StringEntry("ProductVersion", ver);
        b.Close(tbl);
        b.Close(sfi);
    }
    {
        const size_t vfi = b.Open(u"VarFileInfo", 0, 1);
        const size_t tr = b.Open(u"Translation", 4, 0);
        b.P32(0x04B00409);
        b.Close(tr);
        b.Close(vfi);
    }
    b.Close(root);
    return b.out;
}

bool QueryBlock(const uint8_t* block, size_t size, const std::u16string& sub_block, QueryResult& out) {
    Node root;
    if (!ParseNode(block, size, 0, size, root)) return false;
    std::vector<std::u16string> parts;
    for (size_t i = 0; i < sub_block.size();) {
        size_t j = sub_block.find(u'\\', i);
        if (j == std::u16string::npos) j = sub_block.size();
        if (j > i) parts.push_back(sub_block.substr(i, j - i));
        i = j + 1;
    }
    Node cur = root;
    for (const std::u16string& part : parts) {
        Node found;
        bool ok = false;
        size_t p = cur.children;
        while (p + 6 <= cur.end) {
            Node c;
            if (!ParseNode(block, size, p, cur.end, c)) break;
            if (EqualNoCase(c.key, part)) { found = c; ok = true; break; }
            p = Align4(c.end);
        }
        if (!ok) return false;
        cur = found;
    }
    if (parts.empty() && (cur.value_len == 0 || U32(block + cur.value_off) != 0xFEEF04BD)) return false;
    out.offset = cur.value_off;
    out.length = cur.value_len;
    out.is_string = cur.type == 1;
    return true;
}

} // namespace verinfo

namespace {

struct State {
    std::function<GuestFileLookup(const std::string&)> resolve;
    // VerQueryValueA hands out ANSI copies of string values: one guest allocation per value address.
    std::map<uint64_t, std::pair<std::string, uint64_t>> ansi;
};

std::u16string ReadWide(X64HybridExecutor& e, uint64_t va, size_t max = 1024) {
    std::u16string s;
    for (size_t i = 0; i < max; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
        s.push_back(static_cast<char16_t>(c));
    }
    return s;
}

std::string NarrowLossy(const std::u16string& w) {
    std::string s;
    for (char16_t c : w) s.push_back(c < 0x100 ? static_cast<char>(c) : '?');
    return s;
}

// Finds the block for a Win32 path. Returns 0 and the last error on failure.
uint32_t LoadBlock(State& st, const std::string& win, std::vector<uint8_t>& block) {
    if (win.empty()) return kErrorInvalidParameter;
    const GuestFileLookup f = st.resolve(win);
    if (f.status == GuestFileLookup::Found) {
        if (f.IsDirectory()) return kErrorAccessDenied;
        switch (verinfo::ReadPeVersionResource(f.host, block)) {
            case verinfo::LoadStatus::Ok: return 0;
            case verinfo::LoadStatus::NotPe: return kErrorBadExeFormat;
            case verinfo::LoadStatus::NoVersionResource:
                if (verinfo::IsSyntheticSystemFile(win)) break;
                return kErrorResourceTypeNotFound;
            case verinfo::LoadStatus::IoError: return kErrorAccessDenied;
        }
    }
    if (verinfo::IsSyntheticSystemFile(win)) {
        block = verinfo::BuildSyntheticBlock(win);
        return 0;
    }
    return f.status == GuestFileLookup::PathNotFound ? kErrorPathNotFound : kErrorFileNotFound;
}

} // namespace

void RegisterX64VersionShims(X64HybridExecutor& ex, std::function<GuestFileLookup(const std::string&)> resolve) {
    using H = X64HybridExecutor::ImportHandler;
    auto st = std::make_shared<State>();
    st->resolve = std::move(resolve);
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };

    auto path_arg = [](X64HybridExecutor& e, uint64_t va, bool wide) {
        return wide ? NarrowLossy(ReadWide(e, va, 1024)) : e.ReadCString(va, 1024);
    };

    // DWORD GetFileVersionInfoSize[Ex](filename, LPDWORD handle): the size of the whole version resource.
    auto size_fn = [st, path_arg](bool wide, bool ex_variant) {
        return [=](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t name_p = e.Arg(ex_variant ? 1 : 0), handle_p = e.Arg(ex_variant ? 2 : 1);
            if (handle_p) e.WriteU32(handle_p, 0);
            if (!name_p) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            std::vector<uint8_t> block;
            const uint32_t err = LoadBlock(*st, path_arg(e, name_p, wide), block);
            if (err) { SetLastError(e, err); Ret(cpu, 0); return true; }
            SetLastError(e, 0);
            Ret(cpu, block.size());
            return true;
        };
    };
    reg("GetFileVersionInfoSizeW", size_fn(true, false));
    reg("GetFileVersionInfoSizeA", size_fn(false, false));
    reg("GetFileVersionInfoSizeExW", size_fn(true, true));
    reg("GetFileVersionInfoSizeExA", size_fn(false, true));

    // BOOL GetFileVersionInfo(filename, handle, len, data) / GetFileVersionInfoEx(flags, filename, handle, len, data).
    // A buffer smaller than the resource gets the first `len` bytes (Wine's behavior); a NULL buffer is an invalid parameter.
    auto info_fn = [st, path_arg](bool wide, bool ex_variant) {
        return [=](X64CpuState& cpu, X64HybridExecutor& e) {
            const size_t k = ex_variant ? 1 : 0;
            const uint64_t name_p = e.Arg(k), len = e.Arg(k + 2) & 0xFFFFFFFFull, data_p = e.Arg(k + 3);
            if (!name_p || !data_p) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            std::vector<uint8_t> block;
            const uint32_t err = LoadBlock(*st, path_arg(e, name_p, wide), block);
            if (err) { SetLastError(e, err); Ret(cpu, 0); return true; }
            const size_t n = std::min<size_t>(block.size(), len);
            if (n && !e.WriteMem(data_p, block.data(), n)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            SetLastError(e, 0);
            Ret(cpu, 1);
            return true;
        };
    };
    reg("GetFileVersionInfoW", info_fn(true, false));
    reg("GetFileVersionInfoA", info_fn(false, false));
    reg("GetFileVersionInfoExW", info_fn(true, true));
    reg("GetFileVersionInfoExA", info_fn(false, true));

    // BOOL VerQueryValue(pBlock, lpSubBlock, LPVOID* lplpBuffer, PUINT puLen).
    auto query_fn = [st](bool wide) {
        return [=](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t blk = e.Arg(0), sub_p = e.Arg(1), out_p = e.Arg(2), len_p = e.Arg(3);
            auto fail = [&](uint32_t err) {
                if (out_p) e.WriteU64(out_p, 0);
                if (len_p) e.WriteU32(len_p, 0);
                SetLastError(e, err);
                Ret(cpu, 0);
                return true;
            };
            if (!blk || !sub_p || !out_p) return fail(kErrorInvalidParameter);
            uint16_t total = 0;
            if (!e.ReadMem(blk, &total, 2) || total < 6) return fail(kErrorInvalidParameter);
            std::vector<uint8_t> block(total);
            if (!e.ReadMem(blk, block.data(), total)) return fail(kErrorInvalidParameter);
            const std::u16string sub = wide ? ReadWide(e, sub_p) : Widen(e.ReadCString(sub_p, 1024));
            verinfo::QueryResult q;
            if (!verinfo::QueryBlock(block.data(), block.size(), sub, q)) return fail(kErrorResourceTypeNotFound);
            uint64_t va = blk + q.offset;
            if (!wide && q.is_string) {
                // ANSI callers get a narrowed copy of the string value (the block itself stays UTF-16).
                std::u16string w;
                for (uint32_t i = 0; i < q.length; ++i) w.push_back(static_cast<char16_t>(U16(block.data() + q.offset + 2 * i)));
                while (!w.empty() && w.back() == 0) w.pop_back();
                const std::string a = NarrowLossy(w);
                auto& slot = st->ansi[va];
                if (slot.second == 0 || slot.first != a) {
                    if (slot.second) e.HeapFree(slot.second);
                    slot.second = e.HeapAlloc(a.size() + 1, true);
                    slot.first = a;
                    if (!slot.second) { st->ansi.erase(va); return fail(8); }
                    e.WriteMem(slot.second, a.c_str(), a.size() + 1);
                }
                va = slot.second;
                q.length = static_cast<uint32_t>(a.size() + 1);
            }
            e.WriteU64(out_p, va);
            if (len_p) e.WriteU32(len_p, q.length);
            SetLastError(e, 0);
            Ret(cpu, 1);
            return true;
        };
    };
    reg("VerQueryValueW", query_fn(true));
    reg("VerQueryValueA", query_fn(false));
}

} // namespace macky
