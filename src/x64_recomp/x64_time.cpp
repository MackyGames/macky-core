#include "macky/x64_recomp/x64_time.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

namespace macky {

namespace {

constexpr uint64_t kTicksPerSecond = 10000000ull;
constexpr uint64_t kTicksPerMinute = 60ull * kTicksPerSecond;
constexpr uint64_t kTicksPerDay = 86400ull * kTicksPerSecond;
constexpr int64_t kDaysFrom1601To1970 = 134774;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorPrivilegeNotHeld = 1314;
constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kStatusSuccess = 0;
constexpr uint32_t kStatusAccessViolation = 0xC0000005u;

constexpr int64_t kMinutes = static_cast<int64_t>(kTicksPerMinute);

bool IsLeap(int64_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

int DaysInMonth(int64_t y, int m) {
    static constexpr int d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && IsLeap(y) ? 29 : d[m - 1];
}

// Days since 1970-01-01 of a proleptic Gregorian date (Hinnant's algorithm).
int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

void CivilFromDays(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}

// Weekday (0 = Sunday) of a day count since 1601-01-01, which was a Monday.
unsigned WeekdayOf1601Days(uint64_t days) { return static_cast<unsigned>((days + 1) % 7); }

struct Fields {
    int64_t year = 0;
    unsigned month = 0, day = 0, hour = 0, minute = 0, second = 0, ms = 0, weekday = 0;
};

// Any 64-bit tick count (unsigned) -> calendar fields.
Fields FieldsFromTicks(uint64_t ft) {
    Fields f;
    const uint64_t days = ft / kTicksPerDay;
    uint64_t rem = ft % kTicksPerDay;
    unsigned m = 0, d = 0;
    CivilFromDays(static_cast<int64_t>(days) - kDaysFrom1601To1970, f.year, m, d);
    f.month = m;
    f.day = d;
    f.weekday = WeekdayOf1601Days(days);
    f.hour = static_cast<unsigned>(rem / (3600 * kTicksPerSecond));
    rem %= 3600 * kTicksPerSecond;
    f.minute = static_cast<unsigned>(rem / kTicksPerMinute);
    rem %= kTicksPerMinute;
    f.second = static_cast<unsigned>(rem / kTicksPerSecond);
    f.ms = static_cast<unsigned>(rem % kTicksPerSecond / 10000);
    return f;
}

// RtlTimeFieldsToTime validation + conversion; result must fit a signed 64-bit tick count.
bool TicksFromFields(int64_t year, unsigned month, unsigned day, unsigned hour, unsigned minute, unsigned second,
                     unsigned ms, uint64_t& out) {
    if (year < 1601 || year > 30828 || month < 1 || month > 12 || day < 1 || day > static_cast<unsigned>(DaysInMonth(year, static_cast<int>(month))) ||
        hour > 23 || minute > 59 || second > 59 || ms > 999) {
        return false;
    }
    const int64_t days = DaysFromCivil(year, month, day) + kDaysFrom1601To1970;
    const unsigned __int128 t = static_cast<unsigned __int128>(days) * kTicksPerDay +
                                (static_cast<uint64_t>(hour) * 3600 + minute * 60ull + second) * kTicksPerSecond + ms * 10000ull;
    if (t > 0x7FFFFFFFFFFFFFFFull) return false;
    out = static_cast<uint64_t>(t);
    return true;
}

X64SystemTime ToSystemTime(const Fields& f) {
    X64SystemTime s;
    s.year = static_cast<uint16_t>(f.year);
    s.month = static_cast<uint16_t>(f.month);
    s.day_of_week = static_cast<uint16_t>(f.weekday);
    s.day = static_cast<uint16_t>(f.day);
    s.hour = static_cast<uint16_t>(f.hour);
    s.minute = static_cast<uint16_t>(f.minute);
    s.second = static_cast<uint16_t>(f.second);
    s.milliseconds = static_cast<uint16_t>(f.ms);
    return s;
}

// Local tick count (as the rule's clock reads) at which `rule` fires in `year`; false if malformed.
bool RuleToTicks(const X64SystemTime& rule, int64_t year, int64_t& out) {
    if (rule.month < 1 || rule.month > 12) return false;
    int64_t y = rule.year ? rule.year : year;
    unsigned day = rule.day;
    if (!rule.year) {
        const uint64_t first = static_cast<uint64_t>(DaysFromCivil(y, rule.month, 1) + kDaysFrom1601To1970);
        const unsigned first_dow = WeekdayOf1601Days(first);
        const int dim = DaysInMonth(y, rule.month);
        int d = 1 + static_cast<int>((rule.day_of_week + 7 - first_dow) % 7) + 7 * (std::max<int>(rule.day, 1) - 1);
        while (d > dim) d -= 7;
        day = static_cast<unsigned>(d);
    }
    uint64_t t = 0;
    if (!TicksFromFields(y, rule.month, day, rule.hour, rule.minute, rule.second, rule.milliseconds, t)) return false;
    out = static_cast<int64_t>(t);
    return true;
}

// Daylight saving time in force at a UTC instant (see X64TimeZoneIdAt).
bool InDaylight(const X64TimeZone& tz, uint64_t utc, bool* has_rules = nullptr) {
    const bool rules = tz.daylight_date.month != 0 && tz.standard_date.month != 0 && !tz.dynamic_daylight_time_disabled;
    if (has_rules) *has_rules = rules;
    if (!rules) return false;
    const int64_t std_local = static_cast<int64_t>(utc) - static_cast<int64_t>(tz.bias + tz.standard_bias) * kMinutes;
    if (std_local < 0) return false;
    const int64_t year = FieldsFromTicks(static_cast<uint64_t>(std_local)).year;
    int64_t dst_start = 0, std_start = 0;
    if (!RuleToTicks(tz.daylight_date, year, dst_start) || !RuleToTicks(tz.standard_date, year, std_start)) return false;
    // Rules are local clock readings: daylight begins on the standard clock, standard on the daylight clock.
    const int64_t dst_start_utc = dst_start + static_cast<int64_t>(tz.bias + tz.standard_bias) * kMinutes;
    const int64_t std_start_utc = std_start + static_cast<int64_t>(tz.bias + tz.daylight_bias) * kMinutes;
    const int64_t u = static_cast<int64_t>(utc);
    if (dst_start_utc < std_start_utc) return u >= dst_start_utc && u < std_start_utc; // northern
    return !(u >= std_start_utc && u < dst_start_utc);                                  // southern
}

// Same decision starting from a local clock reading (TzSpecificLocalTimeToSystemTime). A reading in
// the repeated hour counts as its first occurrence (daylight); one in the skipped hour is daylight.
bool InDaylightLocal(const X64TimeZone& tz, uint64_t local) {
    const bool rules = tz.daylight_date.month != 0 && tz.standard_date.month != 0 && !tz.dynamic_daylight_time_disabled;
    if (!rules) return false;
    const int64_t year = FieldsFromTicks(local).year;
    int64_t dst_start = 0, std_start = 0;
    if (!RuleToTicks(tz.daylight_date, year, dst_start) || !RuleToTicks(tz.standard_date, year, std_start)) return false;
    const int64_t l = static_cast<int64_t>(local);
    if (dst_start < std_start) return l >= dst_start && l < std_start;
    return !(l >= std_start && l < dst_start);
}

// ---- host time zone ----

struct HostState {
    long off = 0;
    bool dst = false;
    std::string abbr;
    bool operator==(const HostState& o) const { return off == o.off && dst == o.dst; }
};

HostState Probe(int64_t t) {
    time_t tt = static_cast<time_t>(t);
    struct tm tmv {};
    localtime_r(&tt, &tmv);
    HostState s;
    s.off = tmv.tm_gmtoff;
    s.dst = tmv.tm_isdst > 0;
    if (tmv.tm_zone) s.abbr = tmv.tm_zone;
    return s;
}

// Yearly rule for a transition: the local clock reading just before it.
X64SystemTime RuleFromTransition(int64_t t_utc, long off_before) {
    const int64_t local = t_utc + off_before; // seconds since 1970 on the local clock
    const int64_t days = local >= 0 ? local / 86400 : -((-local + 86399) / 86400);
    const int64_t secs = local - days * 86400;
    int64_t y = 0;
    unsigned m = 0, d = 0;
    CivilFromDays(days, y, m, d);
    X64SystemTime r;
    r.year = 0;
    r.month = static_cast<uint16_t>(m);
    r.day_of_week = static_cast<uint16_t>(WeekdayOf1601Days(static_cast<uint64_t>(days + kDaysFrom1601To1970)));
    r.day = static_cast<uint16_t>(static_cast<int>(d) + 7 > DaysInMonth(y, static_cast<int>(m)) ? 5 : (d - 1) / 7 + 1);
    r.hour = static_cast<uint16_t>(secs / 3600);
    r.minute = static_cast<uint16_t>(secs % 3600 / 60);
    r.second = static_cast<uint16_t>(secs % 60);
    return r;
}

std::u16string Widen(const std::string& s) {
    std::u16string w;
    for (unsigned char c : s) w.push_back(static_cast<char16_t>(c));
    return w;
}

std::string HostZoneKey() {
    if (const char* tz = std::getenv("TZ")) {
        std::string s = tz;
        if (!s.empty() && s[0] == ':') s.erase(0, 1);
        const size_t z = s.find("zoneinfo/");
        if (z != std::string::npos) s = s.substr(z + 9);
        if (!s.empty()) return s;
    }
    char buf[512];
    const ssize_t n = ::readlink("/etc/localtime", buf, sizeof(buf) - 1);
    if (n > 0) {
        std::string s(buf, static_cast<size_t>(n));
        const size_t z = s.find("zoneinfo/");
        if (z != std::string::npos) return s.substr(z + 9);
    }
    return "";
}

// ---- guest structures ----

// TIME_ZONE_INFORMATION (172 bytes): Bias, StandardName[32], StandardDate, StandardBias,
// DaylightName[32], DaylightDate, DaylightBias. DYNAMIC_ (432): + TimeZoneKeyName[128] at 172,
// DynamicDaylightTimeDisabled (BOOLEAN) at 428.
constexpr size_t kTziSize = 172, kDynTziSize = 432;

void PutSystemTime(uint8_t* b, const X64SystemTime& s) {
    const uint16_t v[8] = {s.year, s.month, s.day_of_week, s.day, s.hour, s.minute, s.second, s.milliseconds};
    std::memcpy(b, v, 16);
}

X64SystemTime GetSystemTimeFrom(const uint8_t* b) {
    uint16_t v[8];
    std::memcpy(v, b, 16);
    X64SystemTime s;
    s.year = v[0]; s.month = v[1]; s.day_of_week = v[2]; s.day = v[3];
    s.hour = v[4]; s.minute = v[5]; s.second = v[6]; s.milliseconds = v[7];
    return s;
}

void PutName(uint8_t* b, const std::u16string& name, size_t capacity) {
    std::memset(b, 0, capacity * 2);
    const size_t n = std::min(name.size(), capacity - 1);
    std::memcpy(b, name.data(), n * 2);
}

void PutTzi(uint8_t* b, const X64TimeZone& tz) {
    std::memset(b, 0, kTziSize);
    std::memcpy(b + 0, &tz.bias, 4);
    PutName(b + 4, tz.standard_name, 32);
    PutSystemTime(b + 68, tz.standard_date);
    std::memcpy(b + 84, &tz.standard_bias, 4);
    PutName(b + 88, tz.daylight_name, 32);
    PutSystemTime(b + 152, tz.daylight_date);
    std::memcpy(b + 168, &tz.daylight_bias, 4);
}

X64TimeZone ParseTzi(const uint8_t* b) {
    X64TimeZone tz;
    std::memcpy(&tz.bias, b + 0, 4);
    tz.standard_date = GetSystemTimeFrom(b + 68);
    std::memcpy(&tz.standard_bias, b + 84, 4);
    tz.daylight_date = GetSystemTimeFrom(b + 152);
    std::memcpy(&tz.daylight_bias, b + 168, 4);
    return tz;
}

struct TimeState {
    X64TimeZone zone;
};

} // namespace

bool X64FileTimeToSystemTime(uint64_t filetime, X64SystemTime& out) {
    if (filetime >> 63) return false;
    out = ToSystemTime(FieldsFromTicks(filetime));
    return true;
}

bool X64SystemTimeToFileTime(const X64SystemTime& st, uint64_t& out) {
    return TicksFromFields(st.year, st.month, st.day, st.hour, st.minute, st.second, st.milliseconds, out);
}

uint32_t X64TimeZoneIdAt(const X64TimeZone& tz, uint64_t utc_filetime, int32_t* total_bias) {
    bool rules = false;
    const bool dst = InDaylight(tz, utc_filetime, &rules);
    if (total_bias) *total_bias = tz.bias + (dst ? tz.daylight_bias : tz.standard_bias);
    return !rules ? 0 : (dst ? 2 : 1);
}

X64TimeZone X64TimeZoneFromHost(uint64_t year) {
    tzset();
    struct Transition {
        int64_t t = 0;
        HostState before, after;
    };
    const int64_t t0 = (DaysFromCivil(static_cast<int64_t>(year), 1, 1)) * 86400;
    const int64_t t1 = (DaysFromCivil(static_cast<int64_t>(year) + 1, 1, 1)) * 86400;
    std::vector<Transition> trans;
    const HostState first = Probe(t0);
    HostState prev = first;
    for (int64_t t = t0 + 3600; t <= t1; t += 3600) {
        const HostState cur = Probe(t);
        if (!(cur == prev)) {
            int64_t lo = t - 3600, hi = t; // lo is in `prev`, hi in `cur`
            while (hi - lo > 1) {
                const int64_t mid = lo + (hi - lo) / 2;
                if (Probe(mid) == cur) hi = mid; else lo = mid;
            }
            trans.push_back({hi, prev, cur});
        }
        prev = cur;
    }
    X64TimeZone tz;
    const Transition* start = nullptr;
    const Transition* end = nullptr;
    if (trans.size() == 2) {
        for (const Transition& t : trans) (t.after.dst ? start : end) = &t;
        if (!start || !end) start = end = nullptr;
    }
    HostState std_state = first, dst_state = first;
    if (start && end) {
        std_state = start->before;
        dst_state = start->after;
    } else if (!first.dst) {
        std_state = first;
    } else {
        // Single state flagged as DST (or an unmodelled pattern): keep it as the standard offset.
        std_state.dst = false;
    }
    tz.bias = static_cast<int32_t>(-(std_state.off / 60));
    tz.standard_name = Widen(std_state.abbr);
    tz.standard_bias = 0;
    if (start && end) {
        tz.daylight_name = Widen(dst_state.abbr);
        tz.daylight_bias = static_cast<int32_t>(-((dst_state.off - std_state.off) / 60));
        tz.daylight_date = RuleFromTransition(start->t, static_cast<long>(start->before.off));
        tz.standard_date = RuleFromTransition(end->t, static_cast<long>(end->before.off));
    } else {
        tz.daylight_name = tz.standard_name;
        tz.daylight_bias = 0;
    }
    std::string key = HostZoneKey();
    if (key.empty()) key = std_state.off == 0 ? "UTC" : std_state.abbr;
    tz.key_name = Widen(key);
    return tz;
}

void RegisterX64TimeShims(X64HybridExecutor& ex, std::optional<X64TimeZone> zone) {
    using E = X64HybridExecutor;
    auto st = std::make_shared<TimeState>();
    if (zone) {
        st->zone = *zone;
    } else {
        st->zone = X64TimeZoneFromHost(static_cast<uint64_t>(FieldsFromTicks(ex.FileTimeOrigin()).year));
    }
    {
        int32_t bias = 0;
        const uint32_t id = X64TimeZoneIdAt(st->zone, ex.FileTimeOrigin(), &bias);
        ex.SetSharedTimeZone(static_cast<int64_t>(bias) * kMinutes, id);
    }

    auto ret = [](X64CpuState& cpu, uint64_t v) { cpu.gpr[X64CpuState::RAX] = v; };
    auto fail = [ret](X64CpuState& cpu, E& e, uint32_t err) {
        ret(cpu, 0);
        return e.WriteU32(E::kTebVa + kTebLastError, err);
    };
    auto read_st = [](E& e, uint64_t va, X64SystemTime& out) {
        uint8_t b[16];
        if (!e.ReadMem(va, b, 16)) return false;
        out = GetSystemTimeFrom(b);
        return true;
    };
    auto write_st = [](E& e, uint64_t va, const X64SystemTime& s) {
        uint8_t b[16];
        PutSystemTime(b, s);
        return e.WriteMem(va, b, 16);
    };
    // Bias (minutes) in force now: UTC = local + bias. Reads the clock, so it advances it.
    auto bias_at = [st](uint64_t utc) {
        int32_t b = 0;
        X64TimeZoneIdAt(st->zone, utc, &b);
        return static_cast<int64_t>(b) * kMinutes;
    };

    // ---- clock ----
    auto as_filetime = [](X64CpuState&, E& e) { return e.WriteU64(e.Arg(0), e.SystemFileTime()); };
    ex.RegisterImport("GetSystemTimeAsFileTime", as_filetime);
    ex.RegisterImport("GetSystemTimePreciseAsFileTime", as_filetime);
    ex.RegisterImport("GetSystemTime", [write_st](X64CpuState&, E& e) {
        X64SystemTime s;
        return X64FileTimeToSystemTime(e.SystemFileTime(), s) && write_st(e, e.Arg(0), s);
    });
    ex.RegisterImport("GetLocalTime", [write_st, bias_at](X64CpuState&, E& e) {
        const uint64_t now = e.SystemFileTime();
        X64SystemTime s;
        return X64FileTimeToSystemTime(static_cast<uint64_t>(static_cast<int64_t>(now) - bias_at(now)), s) && write_st(e, e.Arg(0), s);
    });
    // Validated like the real call, then refused: this process never holds SeSystemtimePrivilege.
    auto set_time = [read_st, fail](X64CpuState& cpu, E& e) {
        X64SystemTime s;
        uint64_t ft = 0;
        if (!read_st(e, e.Arg(0), s)) return false;
        return fail(cpu, e, X64SystemTimeToFileTime(s, ft) ? kErrorPrivilegeNotHeld : kErrorInvalidParameter);
    };
    ex.RegisterImport("SetSystemTime", set_time);
    ex.RegisterImport("SetLocalTime", set_time);

    // ---- conversions ----
    ex.RegisterImport("SystemTimeToFileTime", [read_st, fail, ret](X64CpuState& cpu, E& e) {
        X64SystemTime s;
        uint64_t ft = 0;
        if (!read_st(e, e.Arg(0), s)) return false;
        if (!X64SystemTimeToFileTime(s, ft)) return fail(cpu, e, kErrorInvalidParameter);
        ret(cpu, 1);
        return e.WriteU64(e.Arg(1), ft);
    });
    ex.RegisterImport("FileTimeToSystemTime", [write_st, fail, ret](X64CpuState& cpu, E& e) {
        uint64_t ft = 0;
        X64SystemTime s;
        if (!e.ReadU64(e.Arg(0), ft)) return false;
        if (!X64FileTimeToSystemTime(ft, s)) return fail(cpu, e, kErrorInvalidParameter);
        ret(cpu, 1);
        return write_st(e, e.Arg(1), s);
    });
    // Both use the bias in force NOW (not at the converted instant), as the real functions do.
    ex.RegisterImport("FileTimeToLocalFileTime", [bias_at, ret](X64CpuState& cpu, E& e) {
        uint64_t ft = 0;
        if (!e.ReadU64(e.Arg(0), ft)) return false;
        ret(cpu, 1);
        return e.WriteU64(e.Arg(1), ft - static_cast<uint64_t>(bias_at(e.SystemFileTime())));
    });
    ex.RegisterImport("LocalFileTimeToFileTime", [bias_at, ret](X64CpuState& cpu, E& e) {
        uint64_t ft = 0;
        if (!e.ReadU64(e.Arg(0), ft)) return false;
        ret(cpu, 1);
        return e.WriteU64(e.Arg(1), ft + static_cast<uint64_t>(bias_at(e.SystemFileTime())));
    });
    ex.RegisterImport("CompareFileTime", [ret](X64CpuState& cpu, E& e) {
        uint64_t a = 0, b = 0;
        if (!e.ReadU64(e.Arg(0), a) || !e.ReadU64(e.Arg(1), b)) return false;
        ret(cpu, static_cast<uint64_t>(static_cast<int64_t>(a < b ? -1 : (a > b ? 1 : 0))));
        return true;
    });

    // ---- time zones ----
    auto zone_id_now = [st](E& e, int32_t* bias) { return X64TimeZoneIdAt(st->zone, e.SystemFileTime(), bias); };
    ex.RegisterImport("GetTimeZoneInformation", [st, zone_id_now, ret](X64CpuState& cpu, E& e) {
        uint8_t b[kTziSize];
        PutTzi(b, st->zone);
        ret(cpu, zone_id_now(e, nullptr));
        return e.WriteMem(e.Arg(0), b, kTziSize);
    });
    ex.RegisterImport("GetDynamicTimeZoneInformation", [st, zone_id_now, ret](X64CpuState& cpu, E& e) {
        uint8_t b[kDynTziSize];
        std::memset(b, 0, sizeof(b));
        PutTzi(b, st->zone);
        PutName(b + 172, st->zone.key_name, 128);
        b[428] = st->zone.dynamic_daylight_time_disabled ? 1 : 0;
        ret(cpu, zone_id_now(e, nullptr));
        return e.WriteMem(e.Arg(0), b, kDynTziSize);
    });
    // (TZI*, universal SYSTEMTIME*, local SYSTEMTIME*); a NULL zone means the current one.
    auto zone_arg = [st](E& e, uint64_t va, X64TimeZone& tz) {
        if (va == 0) { tz = st->zone; return true; }
        uint8_t b[kTziSize];
        if (!e.ReadMem(va, b, kTziSize)) return false;
        tz = ParseTzi(b);
        return true;
    };
    ex.RegisterImport("SystemTimeToTzSpecificLocalTime", [zone_arg, read_st, write_st, fail, ret](X64CpuState& cpu, E& e) {
        X64TimeZone tz;
        X64SystemTime s, out;
        uint64_t ft = 0;
        if (!zone_arg(e, e.Arg(0), tz) || !read_st(e, e.Arg(1), s)) return false;
        if (!X64SystemTimeToFileTime(s, ft)) return fail(cpu, e, kErrorInvalidParameter);
        int32_t bias = 0;
        X64TimeZoneIdAt(tz, ft, &bias);
        const int64_t local = static_cast<int64_t>(ft) - static_cast<int64_t>(bias) * kMinutes;
        if (local < 0 || !X64FileTimeToSystemTime(static_cast<uint64_t>(local), out)) return fail(cpu, e, kErrorInvalidParameter);
        ret(cpu, 1);
        return write_st(e, e.Arg(2), out);
    });
    ex.RegisterImport("TzSpecificLocalTimeToSystemTime", [zone_arg, read_st, write_st, fail, ret](X64CpuState& cpu, E& e) {
        X64TimeZone tz;
        X64SystemTime s, out;
        uint64_t ft = 0;
        if (!zone_arg(e, e.Arg(0), tz) || !read_st(e, e.Arg(1), s)) return false;
        if (!X64SystemTimeToFileTime(s, ft)) return fail(cpu, e, kErrorInvalidParameter);
        const int32_t bias = tz.bias + (InDaylightLocal(tz, ft) ? tz.daylight_bias : tz.standard_bias);
        const int64_t utc = static_cast<int64_t>(ft) + static_cast<int64_t>(bias) * kMinutes;
        if (utc < 0 || !X64FileTimeToSystemTime(static_cast<uint64_t>(utc), out)) return fail(cpu, e, kErrorInvalidParameter);
        ret(cpu, 1);
        return write_st(e, e.Arg(2), out);
    });

    // ---- ntdll ----
    // TIME_FIELDS: Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday (CSHORT each).
    ex.RegisterImport("RtlTimeToTimeFields", [](X64CpuState&, E& e) {
        uint64_t t = 0;
        if (!e.ReadU64(e.Arg(0), t)) return false;
        const Fields f = FieldsFromTicks(t);
        const uint16_t v[8] = {static_cast<uint16_t>(f.year), static_cast<uint16_t>(f.month), static_cast<uint16_t>(f.day),
                               static_cast<uint16_t>(f.hour), static_cast<uint16_t>(f.minute), static_cast<uint16_t>(f.second),
                               static_cast<uint16_t>(f.ms), static_cast<uint16_t>(f.weekday)};
        return e.WriteMem(e.Arg(1), v, 16);
    });
    ex.RegisterImport("RtlTimeFieldsToTime", [ret](X64CpuState& cpu, E& e) {
        uint16_t v[8];
        if (!e.ReadMem(e.Arg(0), v, 16)) return false;
        uint64_t t = 0;
        if (!TicksFromFields(static_cast<int16_t>(v[0]), v[1], v[2], v[3], v[4], v[5], v[6], t) || static_cast<int16_t>(v[0]) < 0) {
            ret(cpu, 0);
            return true;
        }
        ret(cpu, 1);
        return e.WriteU64(e.Arg(1), t);
    });
    ex.RegisterImport("RtlLocalTimeToSystemTime", [bias_at, ret](X64CpuState& cpu, E& e) {
        uint64_t t = 0;
        if (!e.ReadU64(e.Arg(0), t)) return false;
        ret(cpu, kStatusSuccess);
        return e.WriteU64(e.Arg(1), t + static_cast<uint64_t>(bias_at(e.SystemFileTime())));
    });
    ex.RegisterImport("RtlSystemTimeToLocalTime", [bias_at, ret](X64CpuState& cpu, E& e) {
        uint64_t t = 0;
        if (!e.ReadU64(e.Arg(0), t)) return false;
        ret(cpu, kStatusSuccess);
        return e.WriteU64(e.Arg(1), t - static_cast<uint64_t>(bias_at(e.SystemFileTime())));
    });
    // NtQuerySystemTime(PLARGE_INTEGER SystemTime)
    ex.RegisterSyscall("NtQuerySystemTime", [](E& e) -> uint32_t {
        return e.WriteU64(e.SyscallArg(0), e.SystemFileTime()) ? kStatusSuccess : kStatusAccessViolation;
    });
}

} // namespace macky
