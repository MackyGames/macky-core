#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace macky {

class X64HybridExecutor;

// SYSTEMTIME (16 bytes in guest memory, same field order).
struct X64SystemTime {
    uint16_t year = 0, month = 0, day_of_week = 0, day = 0, hour = 0, minute = 0, second = 0, milliseconds = 0;
};

// Time zone as TIME_ZONE_INFORMATION / DYNAMIC_TIME_ZONE_INFORMATION carry it.
//  - bias, standard_bias, daylight_bias: minutes, UTC = local + (bias + current_bias).
//  - standard_date / daylight_date: SYSTEMTIME rules, local time at which standard / daylight time
//    BEGINS (standard_date is expressed in daylight time, daylight_date in standard time). With
//    year == 0 it is a yearly rule: month, day_of_week and `day` = 1..4 (nth) or 5 (last) of that
//    weekday, at hour:minute:second. With year != 0 it is that absolute local date. month == 0 means
//    "no daylight saving time" (both dates zero, daylight_bias 0).
struct X64TimeZone {
    int32_t bias = 0;
    std::u16string standard_name = u"UTC", daylight_name = u"UTC", key_name = u"UTC";
    X64SystemTime standard_date, daylight_date;
    int32_t standard_bias = 0, daylight_bias = 0;
    bool dynamic_daylight_time_disabled = false;
};

// Windows semantics of the conversions, over host values (FILETIME = 100 ns since 1601-01-01 UTC).
// FileTimeToSystemTime fails for values >= 0x8000000000000000. SystemTimeToFileTime validates
// year >= 1601, month, day (leap years), hour, minute, second, milliseconds and that the result
// fits in a signed 64-bit FILETIME (last valid: 30828-09-14 02:48:05.477); wDayOfWeek is ignored.
bool X64FileTimeToSystemTime(uint64_t filetime, X64SystemTime& out);
bool X64SystemTimeToFileTime(const X64SystemTime& st, uint64_t& out);

// The host's current time zone, with the DST rules of `year` (e.g. 2026): the offsets and
// abbreviations come from localtime_r, transitions are found by scanning that year and expressed
// as yearly "nth weekday" rules. Zones whose transitions are not one DST start plus one DST end
// per year are modelled without DST. Names are the host's abbreviations ("EST"), not Windows'
// localized names ("Eastern Standard Time"); key_name is the IANA name from TZ or /etc/localtime.
X64TimeZone X64TimeZoneFromHost(uint64_t year);

// TIME_ZONE_ID_* of `tz` at the UTC instant `filetime` (0 unknown/no DST, 1 standard, 2 daylight),
// and the total bias in minutes in force then (UTC = local + bias).
uint32_t X64TimeZoneIdAt(const X64TimeZone& tz, uint64_t utc_filetime, int32_t* total_bias = nullptr);

/**
 * kernel32/kernelbase time family (also through api-ms-win-core-sysinfo / -timezone / -datetime):
 * GetSystemTimeAsFileTime, GetSystemTimePreciseAsFileTime, GetSystemTime, GetLocalTime,
 * SetSystemTime / SetLocalTime (FALSE + ERROR_PRIVILEGE_NOT_HELD, host time is never changed),
 * SystemTimeToFileTime, FileTimeToSystemTime, FileTimeToLocalFileTime, LocalFileTimeToFileTime,
 * CompareFileTime, GetTimeZoneInformation, GetDynamicTimeZoneInformation,
 * SystemTimeToTzSpecificLocalTime, TzSpecificLocalTimeToSystemTime; ntdll RtlTimeToTimeFields,
 * RtlTimeFieldsToTime, RtlLocalTimeToSystemTime, RtlSystemTimeToLocalTime and the NtQuerySystemTime
 * syscall. All read the executor's one clock (X64HybridExecutor::SystemFileTime), the same one
 * KUSER_SHARED_DATA.SystemTime follows. `zone` defaults to X64TimeZoneFromHost for the year of the
 * clock's origin; it is also published to KUSER_SHARED_DATA (TimeZoneBias, TimeZoneId).
 */
void RegisterX64TimeShims(X64HybridExecutor& ex, std::optional<X64TimeZone> zone = std::nullopt);

} // namespace macky
