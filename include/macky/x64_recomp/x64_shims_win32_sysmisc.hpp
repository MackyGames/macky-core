#pragma once

// Small Win32 core APIs for PE32+ guests (x64_shims_win32_sysmisc.cpp), registered by bare name so they answer kernel32.dll,
// kernelbase.dll, psapi.dll and the api-ms-win-core-{kernel32-legacy,psapi,psapi-ansi,processthreads,string,datetime,
// localization,memory,console}-* sets alike:
//
//   power / process  GetSystemPowerStatus, GetProcessAffinityMask, GetPriorityClass, SetPriorityClass
//   psapi            [K32]GetProcessMemoryInfo, [K32]EnumProcessModules[Ex], [K32]GetModuleFileNameEx{A,W},
//                    [K32]GetModuleBaseName{A,W}
//   messages         FormatMessage{A,W} (FROM_SYSTEM / FROM_STRING, ALLOCATE_BUFFER, IGNORE_INSERTS, ARGUMENT_ARRAY)
//   date / time      GetDateFormat{A,W,Ex}, GetTimeFormat{A,W,Ex}
//   strings          GetStringType{A,W,ExA,ExW}, CompareString{A,W,Ex,Ordinal}, lstrlen{A,W}
//   environment      ExpandEnvironmentStrings{A,W}
//   memory / console FlushViewOfFile, GetStdHandle / SetStdHandle (a process without a console: NULL until set)
//
// The pure parts (power query, date patterns, character classes, collation, %VAR% expansion, message tables) live in
// namespace `sysmisc` so a test can check them without a guest.
//
// Deviations (honest): the locale is always en-US (names, default patterns, system messages); CompareString is a
// simplified linguistic order (case folded first, lower case before upper case on a tie; no accents / expansions);
// GetProcessMemoryInfo maps mach_task_basic_info (virtual_size, which is large on macOS, feeds PagefileUsage and
// PrivateUsage); SetPriorityClass only records the value (REALTIME is stored as HIGH, what Windows does without the
// privilege); FlushViewOfFile only validates the range (a MapViewOfFile view is written back at UnmapViewOfFile).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_time.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky {

namespace sysmisc {

// SYSTEM_POWER_STATUS (12 bytes).
struct PowerStatus {
    uint8_t ac_line = 1;          // 0 offline, 1 online, 255 unknown
    uint8_t battery_flag = 128;   // bit 0 high, 1 low, 2 critical, 3 charging, 128 no system battery, 255 unknown
    uint8_t battery_percent = 100; // 0..100, 255 unknown
    uint8_t system_flag = 0;      // bit 0: battery saver on
    uint32_t life_time = 0xFFFFFFFFu;      // seconds left, -1 unknown
    uint32_t full_life_time = 0xFFFFFFFFu; // seconds on a full charge, -1 unknown
};
// The Mac's real power source (IOKit); AC online / 100 % / unknown times when there is no battery or IOKit says nothing.
PowerStatus QueryPower();

// Bit mask of the processors the guest may use: (1 << min(hw.ncpu, 64)) - 1.
uint64_t SystemAffinityMask();

// GetDateFormat / GetTimeFormat patterns (en-US): yyyy yy y, MMMM MMM MM M, dddd ddd dd d, gg, HH H hh h mm m ss s tt t, 'literals'.
std::u16string FormatDatePattern(const std::u16string& pattern, const X64SystemTime& t);
std::u16string FormatTimePattern(const std::u16string& pattern, const X64SystemTime& t);
// Default patterns of the flags (DATE_SHORTDATE... / TIME_NOSECONDS...), "" when the flag combination is invalid.
std::u16string DefaultDatePattern(uint32_t flags);
std::u16string DefaultTimePattern(uint32_t flags);
// Fills the day of week of a calendar date; false when the date does not exist.
bool NormalizeDate(X64SystemTime& t);

// C1_* / C2_* / C3_* of one UTF-16 unit.
uint16_t CharType1(char16_t c);
uint16_t CharType2(char16_t c);
uint16_t CharType3(char16_t c);

// CSTR_LESS_THAN 1, CSTR_EQUAL 2, CSTR_GREATER_THAN 3; 0 for flags that are not valid (ERROR_INVALID_FLAGS).
int CompareStrings(const std::u16string& a, const std::u16string& b, uint32_t flags);

// %NAME% expansion over `lookup` (case-insensitive; returns false when unknown, the %NAME% stays as written).
std::u16string ExpandEnvironment(const std::u16string& src, const std::function<bool(const std::string& name, std::string& value)>& lookup);

// English text of a Win32 error (with the trailing "\r\n" the system adds); nullptr when there is none.
const char* SystemMessage(uint32_t code);

// Message expansion: %1..%99 [!fmt!], %% %n %r %t %. %! %0. `insert(index, fmt)` returns the text of one insert.
std::u16string ExpandMessage(const std::u16string& tmpl, const std::function<std::u16string(uint32_t index, const std::u16string& fmt)>& insert);

} // namespace sysmisc

struct X64Win32SysMiscOptions {
    std::string module_path = "C:\\Game\\game.exe";   // GetModuleFileNameEx of the main image
    std::vector<std::string> environment;             // "NAME=value" (ExpandEnvironmentStrings, FormatMessage not)
    // True for GetCurrentProcess() and for the handles that stand for this process (default: only (HANDLE)-1).
    std::function<bool(uint64_t handle)> is_current_process;
    // Power source override (tests); default sysmisc::QueryPower.
    std::function<sysmisc::PowerStatus()> power;
};

// Registers the imports by bare name. RegisterX64CrtAndKernelBaseShims calls it.
void RegisterX64Win32SysMiscShims(X64HybridExecutor& ex, X64Win32SysMiscOptions options);

} // namespace macky
