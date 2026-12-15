// Windows version query / verification family for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_osversion.hpp"

#include "macky/win32_registry.hpp"

#include <cstring>

namespace macky {

namespace osver {

Info Current() {
    const WindowsOsVersion os = DefaultWindowsOsVersion(WindowsGuestArch::X64);
    Info i;
    i.major = os.major; i.minor = os.minor; i.build = os.build;
    return i;
}

uint64_t SetConditionMask(uint64_t mask, uint32_t type_mask, uint8_t condition) {
    if (!type_mask) return mask;
    for (uint32_t bit = 0; bit < 8; ++bit)
        if (type_mask & (1u << bit)) mask |= static_cast<uint64_t>(condition & 7u) << (3 * bit);
    return mask;
}

namespace {

// -1 = invalid condition, 0 = false, 1 = true.
int Cmp(uint32_t have, uint32_t want, uint8_t cond) {
    switch (cond) {
        case kEqual: return have == want;
        case kGreater: return have > want;
        case kGreaterEqual: return have >= want;
        case kLess: return have < want;
        case kLessEqual: return have <= want;
        default: return -1;
    }
}

} // namespace

uint32_t Verify(const Info& have, const Info& want, uint32_t type_mask, uint64_t cmask) {
    constexpr uint32_t kAll = kVerMinor | kVerMajor | kVerBuild | kVerPlatform | kVerSpMinor | kVerSpMajor | kVerSuite | kVerProductType;
    if (!type_mask || (type_mask & ~kAll)) return kStatusInvalidParameter;
    auto cond = [&](uint32_t bit) { uint32_t idx = 0; while (!((bit >> idx) & 1u)) ++idx; return static_cast<uint8_t>((cmask >> (3 * idx)) & 7u); };
    bool ok = true;
    auto apply = [&](int r) { if (r < 0) return false; if (!r) ok = false; return true; };

    if (type_mask & kVerSuite) {
        const uint8_t c = cond(kVerSuite);
        if (c == kAnd) { if ((have.suite & want.suite) != want.suite) ok = false; }
        else if (c == kOr) { if (!(have.suite & want.suite)) ok = false; }
        else return kStatusInvalidParameter;
    }
    if (type_mask & kVerProductType) {
        if (!apply(Cmp(have.product_type, want.product_type, cond(kVerProductType)))) return kStatusInvalidParameter;
    }
    if (type_mask & kVerPlatform) {
        if (!apply(Cmp(have.platform, want.platform, cond(kVerPlatform)))) return kStatusInvalidParameter;
    }
    if (type_mask & kVerBuild) {
        if (!apply(Cmp(have.build, want.build, cond(kVerBuild)))) return kStatusInvalidParameter;
    }
    // Major, minor, SP major, SP minor are lexicographic: a later field only matters when the earlier ones are equal.
    const struct { uint32_t bit, have, want; } chain[] = {
        {kVerMajor, have.major, want.major}, {kVerMinor, have.minor, want.minor},
        {kVerSpMajor, have.sp_major, want.sp_major}, {kVerSpMinor, have.sp_minor, want.sp_minor}};
    bool decided = false;
    for (const auto& f : chain) {
        if (!(type_mask & f.bit)) continue;
        const int r = Cmp(f.have, f.want, cond(f.bit));
        if (r < 0) return kStatusInvalidParameter;
        if (decided) continue;      // still validate the remaining conditions
        if (!r) ok = false;
        if (f.have != f.want) decided = true;
    }
    return ok ? kStatusSuccess : kStatusRevisionMismatch;
}

} // namespace osver

namespace {

using R = X64CpuState;
constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kErrorInvalidParameter = 87, kErrorInsufficientBuffer = 122, kErrorOldWinVersion = 1150;
constexpr uint32_t kOsviW = 276, kOsviExW = 284, kOsviA = 148, kOsviExA = 156; // sizeof OSVERSIONINFO[EX]{W,A}

void SetLastError(X64HybridExecutor& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

void Put16(X64HybridExecutor& e, uint64_t va, uint16_t v) { e.WriteMem(va, &v, 2); }

// Fills an OSVERSIONINFO[EX]{A,W} at `p`; `csd_bytes` is the szCSDVersion size (256 wide, 128 ansi). `ex` adds the EX tail.
void Fill(X64HybridExecutor& e, uint64_t p, const osver::Info& i, uint32_t csd_bytes, bool ex) {
    const std::vector<uint8_t> zero(csd_bytes, 0);
    e.WriteU32(p + 4, i.major);
    e.WriteU32(p + 8, i.minor);
    e.WriteU32(p + 12, i.build);
    e.WriteU32(p + 16, i.platform);
    e.WriteMem(p + 20, zero.data(), zero.size());
    if (!ex) return;
    const uint64_t t = p + 20 + csd_bytes;
    Put16(e, t, i.sp_major);
    Put16(e, t + 2, i.sp_minor);
    Put16(e, t + 4, i.suite);
    const uint8_t tail[2] = {i.product_type, 0};
    e.WriteMem(t + 6, tail, 2);
}

// Reads the requested OSVERSIONINFOEX fields of the guest (tail only when it fits in `size`).
osver::Info ReadWanted(X64HybridExecutor& e, uint64_t p, uint32_t size, bool wide) {
    osver::Info w;
    w.major = w.minor = w.build = w.platform = 0;
    w.sp_major = w.sp_minor = w.suite = 0; w.product_type = 0;
    e.ReadU32(p + 4, w.major); e.ReadU32(p + 8, w.minor); e.ReadU32(p + 12, w.build); e.ReadU32(p + 16, w.platform);
    const uint32_t csd = wide ? 256 : 128;
    if (size >= 20 + csd + 8) {
        const uint64_t t = p + 20 + csd;
        uint8_t b[8] = {};
        e.ReadMem(t, b, 8);
        w.sp_major = static_cast<uint16_t>(b[0] | b[1] << 8);
        w.sp_minor = static_cast<uint16_t>(b[2] | b[3] << 8);
        w.suite = static_cast<uint16_t>(b[4] | b[5] << 8);
        w.product_type = b[6];
    }
    return w;
}

} // namespace

void RegisterX64OsVersionShims(X64HybridExecutor& ex) {
    using H = X64HybridExecutor::ImportHandler;
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };

    // NTSTATUS RtlGetVersion(PRTL_OSVERSIONINFOW): 276 = OSVERSIONINFOW, >= 284 = OSVERSIONINFOEXW; smaller is invalid.
    reg("RtlGetVersion", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        uint32_t size = 0;
        if (!p || !e.ReadU32(p, size) || size < kOsviW) { Ret(cpu, osver::kStatusInvalidParameter); return true; }
        Fill(e, p, osver::Current(), 256, size >= kOsviExW);
        Ret(cpu, osver::kStatusSuccess);
        return true;
    });
    // void RtlGetNtVersionNumbers(PULONG major, PULONG minor, PULONG build): build carries the 0xF0000000 "free build" tag.
    reg("RtlGetNtVersionNumbers", [](X64CpuState&, X64HybridExecutor& e) {
        const osver::Info i = osver::Current();
        if (const uint64_t a = e.Arg(0)) e.WriteU32(a, i.major);
        if (const uint64_t a = e.Arg(1)) e.WriteU32(a, i.minor);
        if (const uint64_t a = e.Arg(2)) e.WriteU32(a, i.build | 0xF0000000u);
        return true;
    });
    // void RtlGetDeviceFamilyInfoEnum(PULONGLONG uap_info, PULONG device_family, PULONG device_form): the emulated Windows is
    // a desktop (DEVICEFAMILYINFOENUM_DESKTOP = 3, form unknown = 0); UAPInfo packs major.minor.build.revision (revision 0).
    reg("RtlGetDeviceFamilyInfoEnum", [](X64CpuState&, X64HybridExecutor& e) {
        const osver::Info i = osver::Current();
        if (const uint64_t a = e.Arg(0))
            e.WriteU64(a, (static_cast<uint64_t>(i.major) << 48) | (static_cast<uint64_t>(i.minor) << 32) | (static_cast<uint64_t>(i.build) << 16));
        if (const uint64_t a = e.Arg(1)) e.WriteU32(a, 3);
        if (const uint64_t a = e.Arg(2)) e.WriteU32(a, 0);
        return true;
    });
    // DWORD RtlConvertDeviceFamilyInfoToString(PDWORD fam_bytes, PDWORD form_bytes, PWSTR fam, PWSTR form):
    // sizes are in bytes (including NUL). Returns ERROR_SUCCESS (0), ERROR_INSUFFICIENT_BUFFER (122) or ERROR_INVALID_PARAMETER (87).
    reg("RtlConvertDeviceFamilyInfoToString", [](X64CpuState& cpu, X64HybridExecutor& e) {
        constexpr const char kFam[] = "Windows.Desktop";
        constexpr const char kForm[] = "Unknown";
        constexpr uint32_t kFamBytes = static_cast<uint32_t>(sizeof(kFam) * 2);
        constexpr uint32_t kFormBytes = static_cast<uint32_t>(sizeof(kForm) * 2);
        const uint64_t p_fam_sz = e.Arg(0), p_form_sz = e.Arg(1), p_fam = e.Arg(2), p_form = e.Arg(3);
        uint32_t fam_sz = 0, form_sz = 0;
        if (!p_fam_sz || !p_form_sz || !e.ReadU32(p_fam_sz, fam_sz) || !e.ReadU32(p_form_sz, form_sz)) {
            Ret(cpu, kErrorInvalidParameter);
            return true;
        }
        e.WriteU32(p_fam_sz, kFamBytes);
        e.WriteU32(p_form_sz, kFormBytes);
        if (!p_fam || !p_form || fam_sz < kFamBytes || form_sz < kFormBytes) {
            Ret(cpu, kErrorInsufficientBuffer);
            return true;
        }
        auto write_wide = [&](uint64_t dst, const char* s, size_t n) {
            uint16_t buf[32]{};
            for (size_t i = 0; i < n; ++i) buf[i] = static_cast<uint8_t>(s[i]);
            e.WriteMem(dst, buf, n * 2);
        };
        write_wide(p_fam, kFam, sizeof(kFam));
        write_wide(p_form, kForm, sizeof(kForm));
        Ret(cpu, 0);
        return true;
    });
    // ULONGLONG VerSetConditionMask(ULONGLONG mask, DWORD type_mask, BYTE condition) (kernel32 and ntdll share the name).
    reg("VerSetConditionMask", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, osver::SetConditionMask(e.Arg(0), static_cast<uint32_t>(e.Arg(1)), static_cast<uint8_t>(e.Arg(2))));
        return true;
    });
    // NTSTATUS RtlVerifyVersionInfo(PRTL_OSVERSIONINFOEXW, ULONG type_mask, ULONGLONG condition_mask).
    reg("RtlVerifyVersionInfo", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        uint32_t size = 0;
        if (!p || !e.ReadU32(p, size)) { Ret(cpu, osver::kStatusInvalidParameter); return true; }
        Ret(cpu, osver::Verify(osver::Current(), ReadWanted(e, p, size, true), static_cast<uint32_t>(e.Arg(1)), e.Arg(2)));
        return true;
    });
    // BOOL VerifyVersionInfo{A,W}(LPOSVERSIONINFOEX, DWORD type_mask, DWORDLONG condition_mask).
    auto verify = [](bool wide) {
        return [wide](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t p = e.Arg(0);
            uint32_t size = 0;
            if (!p || !e.ReadU32(p, size)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            // The EX tail is always read (the A and W structs are the EX ones by contract).
            const uint32_t eff = wide ? kOsviExW : kOsviExA;
            const uint32_t st = osver::Verify(osver::Current(), ReadWanted(e, p, eff, wide), static_cast<uint32_t>(e.Arg(1)), e.Arg(2));
            if (st == osver::kStatusSuccess) { Ret(cpu, 1); return true; }
            SetLastError(e, st == osver::kStatusRevisionMismatch ? kErrorOldWinVersion : kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        };
    };
    reg("VerifyVersionInfoW", verify(true));
    reg("VerifyVersionInfoA", verify(false));
    // DWORD GetVersion(): low word major | minor << 8, high word build (bit 31 clear: NT).
    reg("GetVersion", [](X64CpuState& cpu, X64HybridExecutor&) {
        const osver::Info i = osver::Current();
        Ret(cpu, ((i.build & 0x7FFFu) << 16) | ((i.minor & 0xFFu) << 8) | (i.major & 0xFFu));
        return true;
    });
    // BOOL GetVersionEx{A,W}: only the two documented sizes; anything else is ERROR_INSUFFICIENT_BUFFER (as Wine).
    auto get_ex = [](bool wide) {
        return [wide](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t p = e.Arg(0);
            uint32_t size = 0;
            if (!p || !e.ReadU32(p, size)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            const uint32_t base = wide ? kOsviW : kOsviA, full = wide ? kOsviExW : kOsviExA;
            if (size != base && size != full) { SetLastError(e, kErrorInsufficientBuffer); Ret(cpu, 0); return true; }
            Fill(e, p, osver::Current(), wide ? 256 : 128, size == full);
            Ret(cpu, 1);
            return true;
        };
    };
    reg("GetVersionExW", get_ex(true));
    reg("GetVersionExA", get_ex(false));
}

} // namespace macky
