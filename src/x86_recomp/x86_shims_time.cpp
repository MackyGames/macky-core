// KERNEL32 time and date imports: FILETIME <-> SYSTEMTIME, local time, time-zone information,
// process times and file times. Registered last (RegisterBuiltinShims), so it replaces the
// older stubs in x86_shims_kernel.cpp (a fixed 2026-01-01 date, a copy instead of a time-zone
// shift) and the SetFileTime stub of x86_shims_kernel_misc.cpp.
//
// Why it matters: the CRT's _stat / _utime build file dates from these calls (FindFirstFile ->
// FileTimeToLocalFileTime -> FileTimeToSystemTime), and The Sims 2 compares the date it saved for
// a package, thumbnail or snapshot with the file's current one; a constant date made every file
// look unchanged.

#include "x86_shims_time.hpp"

#include "macky/win32_vfs.hpp"

#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#include <ctime>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kErrorInvalidHandle = 6u;
constexpr uint32_t kErrorInvalidParameter = 87u;

constexpr uint64_t kTicksPerSecond = 10000000ull;
constexpr uint64_t kTicksPerDay = 86400ull * kTicksPerSecond;
constexpr int64_t kDaysFrom1601To1970 = 134774;          // 1601-01-01 .. 1970-01-01
constexpr uint64_t kMaxFileTime = 0x7FFFFFFFFFFFFFFFull; // FILETIME above this is not a valid time
constexpr uint32_t kMinYear = 1601u, kMaxYear = 30827u;  // what SYSTEMTIME / FILETIME can hold

bool IsLeap(uint32_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
uint32_t DaysInMonth(uint32_t y, uint32_t m) {
    static const uint8_t d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return (m == 2 && IsLeap(y)) ? 29u : d[m - 1];
}

// Days since 1970-01-01 -> civil date (Howard Hinnant's algorithm, valid for the whole FILETIME range).
void CivilFromDays(int64_t z, int64_t& y, uint32_t& m, uint32_t& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint32_t doe = static_cast<uint32_t>(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int64_t>(yoe) + era * 400;
    const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint32_t mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) ++y;
}
int64_t DaysFromCivil(int64_t y, uint32_t m, uint32_t d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = static_cast<uint32_t>(y - era * 400);
    const uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

struct SystemTime { // SYSTEMTIME
    uint16_t year = 0, month = 0, day_of_week = 0, day = 0, hour = 0, minute = 0, second = 0, millis = 0;
};

// FILETIME -> SYSTEMTIME (UTC fields). False above 0x7FFFFFFFFFFFFFFF, as Windows does.
bool FileTimeToSystemTime(uint64_t ft, SystemTime& st) {
    if (ft > kMaxFileTime) return false;
    const uint64_t days = ft / kTicksPerDay;
    const uint64_t in_day = ft % kTicksPerDay;
    int64_t y = 0;
    uint32_t m = 0, d = 0;
    CivilFromDays(static_cast<int64_t>(days) - kDaysFrom1601To1970, y, m, d);
    st.year = static_cast<uint16_t>(y);
    st.month = static_cast<uint16_t>(m);
    st.day = static_cast<uint16_t>(d);
    st.day_of_week = static_cast<uint16_t>((days + 1u) % 7u); // 1601-01-01 was a Monday
    const uint64_t secs = in_day / kTicksPerSecond;
    st.hour = static_cast<uint16_t>(secs / 3600u);
    st.minute = static_cast<uint16_t>(secs / 60u % 60u);
    st.second = static_cast<uint16_t>(secs % 60u);
    st.millis = static_cast<uint16_t>(in_day % kTicksPerSecond / 10000u);
    return true;
}

// SYSTEMTIME -> FILETIME. wDayOfWeek is ignored; any other out-of-range field fails.
bool SystemTimeToFileTime(const SystemTime& st, uint64_t& ft) {
    if (st.year < kMinYear || st.year > kMaxYear || st.month < 1 || st.month > 12 || st.day < 1 ||
        st.day > DaysInMonth(st.year, st.month) || st.hour > 23 || st.minute > 59 || st.second > 59 || st.millis > 999)
        return false;
    const int64_t days = DaysFromCivil(st.year, st.month, st.day) + kDaysFrom1601To1970;
    const uint64_t secs = static_cast<uint64_t>(days) * 86400ull + st.hour * 3600ull + st.minute * 60ull + st.second;
    ft = secs * kTicksPerSecond + st.millis * 10000ull;
    return true;
}

// ---- Time zone of the Mac ----------------------------------------------------------------------

struct ZoneRule { // TIME_ZONE_INFORMATION without the guest layout
    int32_t bias = 0;          // minutes: UTC = local + Bias (standard time)
    int32_t daylight_bias = 0; // minutes added to Bias in daylight time (-60 in most zones)
    SystemTime standard_date;  // when standard time starts (month 0 = no daylight saving)
    SystemTime daylight_date;  // when daylight time starts
    std::string standard_name, daylight_name;
    bool has_dst = false;
};

// SYSTEMTIME in the "day-in-month" form Windows uses: month, weekday, occurrence in wDay (1..4, 5 = last).
SystemTime TransitionDate(const tm& wall) {
    SystemTime s;
    s.month = static_cast<uint16_t>(wall.tm_mon + 1);
    s.day_of_week = static_cast<uint16_t>(wall.tm_wday);
    const uint32_t year = static_cast<uint32_t>(wall.tm_year + 1900);
    s.day = (wall.tm_mday + 7 > static_cast<int>(DaysInMonth(year, s.month))) ? 5 : static_cast<uint16_t>((wall.tm_mday - 1) / 7 + 1);
    s.hour = static_cast<uint16_t>(wall.tm_hour);
    s.minute = static_cast<uint16_t>(wall.tm_min);
    return s;
}

// Reads the zone of the current year from the C library: finds the two instants where tm_isdst flips
// (hourly scan, then a bisection to the second) and describes the wall clock at each one.
ZoneRule ComputeZoneRule(int year_since_1900) {
    ZoneRule z;
    tm jan{};
    jan.tm_year = year_since_1900;
    jan.tm_mon = 0;
    jan.tm_mday = 1;
    jan.tm_isdst = -1;
    const time_t start = mktime(&jan);
    const time_t end = start + 366 * 86400;
    auto local = [](time_t t) { tm r{}; localtime_r(&t, &r); return r; };
    bool std_seen = false, dst_seen = false;
    int std_off = 0, dst_off = 0; // seconds east of UTC
    std::string std_name, dst_name;
    struct Flip { time_t at; bool to_dst; tm wall_before; };
    std::vector<Flip> flips;
    tm prev = local(start);
    for (time_t t = start; t < end; t += 3600) {
        const tm cur = local(t + 3600);
        if (!!cur.tm_isdst != !!prev.tm_isdst) {
            time_t lo = t, hi = t + 3600; // lo has prev's state, hi the new one
            while (hi - lo > 1) {
                const time_t mid = lo + (hi - lo) / 2;
                if (!!local(mid).tm_isdst == !!prev.tm_isdst) lo = mid; else hi = mid;
            }
            // Wall clock at the transition instant, read with the offset that was in force before it.
            const time_t wall_secs = hi + prev.tm_gmtoff;
            tm w{};
            gmtime_r(&wall_secs, &w);
            flips.push_back({hi, cur.tm_isdst > 0, w});
        }
        (cur.tm_isdst > 0 ? dst_seen : std_seen) = true;
        if (cur.tm_isdst > 0) { dst_off = static_cast<int>(cur.tm_gmtoff); dst_name = cur.tm_zone ? cur.tm_zone : ""; }
        else { std_off = static_cast<int>(cur.tm_gmtoff); std_name = cur.tm_zone ? cur.tm_zone : ""; }
        prev = cur;
    }
    if (!std_seen) { // zone permanently in "daylight" per the database: treat it as standard
        std_off = dst_off;
        std_name = dst_name;
        dst_seen = false;
    }
    z.bias = -std_off / 60;
    z.standard_name = std_name;
    if (dst_seen && !flips.empty()) {
        for (const Flip& f : flips) {
            // Windows describes the transition by the wall clock at the moment it happens.
            if (f.to_dst) z.daylight_date = TransitionDate(f.wall_before);
            else z.standard_date = TransitionDate(f.wall_before);
        }
        if (z.daylight_date.month != 0 && z.standard_date.month != 0) {
            z.has_dst = true;
            z.daylight_bias = -(dst_off - std_off) / 60;
            z.daylight_name = dst_name;
        }
    }
    return z;
}

// The rule is recomputed only when the year or the TZ variable changes (a scan is ~9000 localtime calls).
const ZoneRule& CurrentZoneRule(const tm& now) {
    static ZoneRule rule;
    static int cached_year = -1;
    static std::string cached_tz;
    const char* tz = std::getenv("TZ");
    const std::string tz_now = tz ? tz : "";
    if (cached_year != now.tm_year || cached_tz != tz_now) {
        tzset();
        rule = ComputeZoneRule(now.tm_year);
        cached_year = now.tm_year;
        cached_tz = tz_now;
    }
    return rule;
}

// Seconds east of UTC in force right now (daylight saving included).
int64_t CurrentUtcOffsetSeconds() {
    tzset();
    const time_t t = time(nullptr);
    tm now{};
    localtime_r(&t, &now);
    return now.tm_gmtoff;
}

void WriteUtf16Name(X86HybridExecutor& exec, uint32_t va, const std::string& s) {
    uint16_t w[32] = {};
    for (size_t i = 0; i + 1 < 32 && i < s.size(); ++i) w[i] = static_cast<uint8_t>(s[i]);
    exec.WriteGuestBytes(va, w, sizeof(w));
}

bool ReadFileTime(X86HybridExecutor& exec, uint32_t va, uint64_t& ft) {
    return va && exec.ReadGuestBytes(va, &ft, 8);
}

bool ValidFileHandle(uint32_t h) { return h != 0u && h != 0xFFFFFFFFu; }

} // namespace

void RegisterTimeShims(X86HybridExecutor& exec) {
    // FileTimeToSystemTime(const FILETIME*, SYSTEMTIME*)
    exec.RegisterImportHandler("FileTimeToSystemTime", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t ft_va = 0, st_va = 0;
        if (!e.Pop32(cpu, ft_va) || !e.Pop32(cpu, st_va)) return false;
        uint64_t ft = 0;
        SystemTime st;
        if (!st_va || !ReadFileTime(e, ft_va, ft) || !FileTimeToSystemTime(ft, st)) {
            SetLastError(kErrorInvalidParameter);
            cpu.regs[0] = 0;
            return true;
        }
        e.WriteGuestBytes(st_va, &st, sizeof(st));
        cpu.regs[0] = 1;
        return true;
    });
    // SystemTimeToFileTime(const SYSTEMTIME*, FILETIME*)
    exec.RegisterImportHandler("SystemTimeToFileTime", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t st_va = 0, ft_va = 0;
        if (!e.Pop32(cpu, st_va) || !e.Pop32(cpu, ft_va)) return false;
        SystemTime st;
        uint64_t ft = 0;
        if (!st_va || !ft_va || !e.ReadGuestBytes(st_va, &st, sizeof(st)) || !SystemTimeToFileTime(st, ft)) {
            SetLastError(kErrorInvalidParameter);
            cpu.regs[0] = 0;
            return true;
        }
        e.WriteGuestBytes(ft_va, &ft, 8);
        cpu.regs[0] = 1;
        return true;
    });
    // SystemTimeToTzSpecificLocalTime / TzSpecificLocalTimeToSystemTime(tz, in, out): with the daylight saving of
    // the date converted. tz NULL = the Mac's zone (what the UCRT's stat passes); another zone is not supported.
    for (bool to_local : {true, false}) {
        exec.RegisterImportHandler(to_local ? "SystemTimeToTzSpecificLocalTime" : "TzSpecificLocalTimeToSystemTime",
                                   [to_local](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t tz = 0, in_va = 0, out_va = 0;
            if (!e.Pop32(cpu, tz) || !e.Pop32(cpu, in_va) || !e.Pop32(cpu, out_va)) return false;
            SystemTime st;
            uint64_t ft = 0;
            cpu.regs[0] = 0;
            if (tz || !in_va || !out_va || !e.ReadGuestBytes(in_va, &st, sizeof(st)) || !SystemTimeToFileTime(st, ft)) {
                SetLastError(kErrorInvalidParameter);
                return true;
            }
            const uint64_t ms = ft % kTicksPerSecond;
            const auto secs = static_cast<time_t>(static_cast<int64_t>(ft / kTicksPerSecond) - 11644473600ll);
            time_t shifted = secs;
            tm parts{};
            if (to_local) {
                localtime_r(&secs, &parts);
                shifted = secs + parts.tm_gmtoff;
            } else {
                gmtime_r(&secs, &parts); // the wall clock's fields
                parts.tm_isdst = -1;
                shifted = mktime(&parts);
            }
            ft = static_cast<uint64_t>(static_cast<int64_t>(shifted) + 11644473600ll) * kTicksPerSecond + ms;
            if (!FileTimeToSystemTime(ft, st)) {
                SetLastError(kErrorInvalidParameter);
                return true;
            }
            e.WriteGuestBytes(out_va, &st, sizeof(st));
            cpu.regs[0] = 1;
            return true;
        });
    }
    // FileTimeToLocalFileTime / LocalFileTimeToFileTime: shift by the offset in force NOW, daylight saving
    // included, whatever the date converted (documented behaviour of both calls).
    for (bool to_local : {true, false}) {
        exec.RegisterImportHandler(to_local ? "FileTimeToLocalFileTime" : "LocalFileTimeToFileTime",
                                   [to_local](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t src_va = 0, dst_va = 0;
            if (!e.Pop32(cpu, src_va) || !e.Pop32(cpu, dst_va)) return false;
            uint64_t in = 0;
            if (!dst_va || !ReadFileTime(e, src_va, in) || in > kMaxFileTime) {
                SetLastError(kErrorInvalidParameter);
                cpu.regs[0] = 0;
                return true;
            }
            const int64_t shift = CurrentUtcOffsetSeconds() * static_cast<int64_t>(kTicksPerSecond);
            const int64_t out = static_cast<int64_t>(in) + (to_local ? shift : -shift);
            if (out < 0) { // before 1601
                SetLastError(kErrorInvalidParameter);
                cpu.regs[0] = 0;
                return true;
            }
            const uint64_t result = static_cast<uint64_t>(out);
            e.WriteGuestBytes(dst_va, &result, 8);
            cpu.regs[0] = 1;
            return true;
        });
    }
    // GetTimeZoneInformation(TIME_ZONE_INFORMATION*): the Mac's zone with its real daylight-saving rule.
    // Layout (172 bytes): Bias@0, StandardName[32]@4, StandardDate@68, StandardBias@84, DaylightName@88,
    // DaylightDate@152, DaylightBias@168. Returns TIME_ZONE_ID_UNKNOWN (0) when the zone has no daylight
    // saving, else STANDARD (1) / DAYLIGHT (2) for the moment of the call.
    exec.RegisterImportHandler("GetTimeZoneInformation", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t tz_va = 0;
        if (!e.Pop32(cpu, tz_va)) return false;
        tzset();
        const time_t t = time(nullptr);
        tm now{};
        localtime_r(&t, &now);
        const ZoneRule& z = CurrentZoneRule(now);
        if (tz_va) {
            std::vector<uint8_t> buf(172, 0);
            auto put32 = [&](size_t off, int32_t v) { std::memcpy(buf.data() + off, &v, 4); };
            put32(0, z.bias);
            put32(84, 0);
            put32(168, z.has_dst ? z.daylight_bias : 0);
            if (z.has_dst) {
                std::memcpy(buf.data() + 68, &z.standard_date, sizeof(SystemTime));
                std::memcpy(buf.data() + 152, &z.daylight_date, sizeof(SystemTime));
            }
            e.WriteGuestBytes(tz_va, buf.data(), buf.size());
            WriteUtf16Name(e, tz_va + 4, z.standard_name);
            if (z.has_dst) WriteUtf16Name(e, tz_va + 88, z.daylight_name);
        }
        cpu.regs[0] = !z.has_dst ? 0u : (now.tm_isdst > 0 ? 2u : 1u);
        return true;
    });
    // GetProcessTimes(hProcess, &creation, &exit, &kernel, &user): real CPU time of the Mac process (the game
    // is its only content) and its start time. ExitTime is 0 for a running process.
    exec.RegisterImportHandler("GetProcessTimes", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0, creation_va = 0, exit_va = 0, kernel_va = 0, user_va = 0;
        if (!e.Pop32(cpu, h) || !e.Pop32(cpu, creation_va) || !e.Pop32(cpu, exit_va) || !e.Pop32(cpu, kernel_va) ||
            !e.Pop32(cpu, user_va))
            return false;
        if (h == 0u || !creation_va || !exit_va || !kernel_va || !user_va) {
            SetLastError(h == 0u ? kErrorInvalidHandle : kErrorInvalidParameter);
            cpu.regs[0] = 0;
            return true;
        }
        static const uint64_t start_ft = [] {
            struct kinfo_proc kp{};
            size_t len = sizeof(kp);
            int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(getpid())};
            timespec ts{};
            if (sysctl(mib, 4, &kp, &len, nullptr, 0) == 0 && kp.kp_proc.p_un.__p_starttime.tv_sec != 0) {
                ts.tv_sec = kp.kp_proc.p_un.__p_starttime.tv_sec;
                ts.tv_nsec = static_cast<long>(kp.kp_proc.p_un.__p_starttime.tv_usec) * 1000;
            } else {
                clock_gettime(CLOCK_REALTIME, &ts);
            }
            return 116444736000000000ull + static_cast<uint64_t>(ts.tv_sec) * kTicksPerSecond + static_cast<uint64_t>(ts.tv_nsec) / 100u;
        }();
        rusage ru{};
        getrusage(RUSAGE_SELF, &ru);
        auto ticks = [](const timeval& tv) {
            return static_cast<uint64_t>(tv.tv_sec) * kTicksPerSecond + static_cast<uint64_t>(tv.tv_usec) * 10u;
        };
        const uint64_t zero = 0, kernel = ticks(ru.ru_stime), user = ticks(ru.ru_utime);
        e.WriteGuestBytes(creation_va, &start_ft, 8);
        e.WriteGuestBytes(exit_va, &zero, 8);
        e.WriteGuestBytes(kernel_va, &kernel, 8);
        e.WriteGuestBytes(user_va, &user, 8);
        cpu.regs[0] = 1;
        return true;
    });
    // SetFileTime(hFile, const FILETIME* creation, const FILETIME* access, const FILETIME* write): applied to
    // the real file (futimens for access/write, fsetattrlist for the creation time). NULL pointers keep the time.
    exec.RegisterImportHandler("SetFileTime", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0, va[3] = {};
        if (!e.Pop32(cpu, h) || !e.Pop32(cpu, va[0]) || !e.Pop32(cpu, va[1]) || !e.Pop32(cpu, va[2])) return false;
        if (!ValidFileHandle(h)) { SetLastError(kErrorInvalidHandle); cpu.regs[0] = 0; return true; }
        uint64_t v[3] = {};
        bool have[3] = {};
        for (int i = 0; i < 3; ++i) have[i] = ReadFileTime(e, va[i], v[i]);
        cpu.regs[0] = static_cast<uint32_t>(SetFileTimeHost(LookupGuestHandle(h), have[0] ? &v[0] : nullptr,
                                                            have[1] ? &v[1] : nullptr, have[2] ? &v[2] : nullptr));
        return true;
    });
    // GetFileTime(hFile, creation*, access*, write*): any of the three pointers may be NULL.
    exec.RegisterImportHandler("GetFileTime", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0, va[3] = {};
        if (!e.Pop32(cpu, h) || !e.Pop32(cpu, va[0]) || !e.Pop32(cpu, va[1]) || !e.Pop32(cpu, va[2])) return false;
        HostFileInfo fi;
        if (!ValidFileHandle(h) || !QueryFileInfoHost(LookupGuestHandle(h), &fi)) {
            if (!ValidFileHandle(h)) SetLastError(kErrorInvalidHandle);
            cpu.regs[0] = 0;
            return true;
        }
        const uint64_t v[3] = {fi.creation_time, fi.access_time, fi.write_time};
        for (int i = 0; i < 3; ++i)
            if (va[i]) e.WriteGuestBytes(va[i], &v[i], 8);
        cpu.regs[0] = 1;
        return true;
    });
}

} // namespace macky
