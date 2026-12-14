#pragma once

// Windows version query / verification family for PE32+ guests: ntdll!RtlGetVersion, RtlGetNtVersionNumbers, RtlGetDeviceFamilyInfoEnum,
// RtlVerifyVersionInfo, VerSetConditionMask, and kernel32 GetVersion, GetVersionEx{A,W}, VerifyVersionInfo{A,W}.
// One Windows for all of them: DefaultWindowsOsVersion(X64) (10.0.19045, SP 0.0, VER_NT_WORKSTATION,
// VER_SUITE_SINGLEUSERTS), the same one KUSER_SHARED_DATA, the PEB and the registry report.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>

namespace macky {

namespace osver {

inline constexpr uint32_t kVerMinor = 0x1, kVerMajor = 0x2, kVerBuild = 0x4, kVerPlatform = 0x8, kVerSpMinor = 0x10,
                          kVerSpMajor = 0x20, kVerSuite = 0x40, kVerProductType = 0x80;
inline constexpr uint8_t kEqual = 1, kGreater = 2, kGreaterEqual = 3, kLess = 4, kLessEqual = 5, kAnd = 6, kOr = 7;
inline constexpr uint32_t kStatusSuccess = 0, kStatusInvalidParameter = 0xC000000Du, kStatusRevisionMismatch = 0xC0000059u;

// What the emulated Windows reports.
struct Info {
    uint32_t major = 10, minor = 0, build = 19045, platform = 2;
    uint16_t sp_major = 0, sp_minor = 0, suite = 0x100;
    uint8_t product_type = 1;
};
Info Current();

// VerSetConditionMask: 3 bits per field, indexed by the TypeMask bit (minor 0 ... product type 7).
uint64_t SetConditionMask(uint64_t mask, uint32_t type_mask, uint8_t condition);
// RtlVerifyVersionInfo against `have`: Success, RevisionMismatch or InvalidParameter.
uint32_t Verify(const Info& have, const Info& want, uint32_t type_mask, uint64_t condition_mask);

} // namespace osver

void RegisterX64OsVersionShims(X64HybridExecutor& ex);

} // namespace macky
