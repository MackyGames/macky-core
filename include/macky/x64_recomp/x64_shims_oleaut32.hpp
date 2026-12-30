#pragma once

// oleaut32.dll BSTR / VARIANT family for PE32+ guests. AoMRT_s.exe imports five entries, all by ordinal: #2 SysAllocString,
// #6 SysFreeString, #7 SysStringLen, #8 VariantInit and #9 VariantClear. The rest of the family around them is registered too
// (SysAllocStringLen / ByteLen, SysReAllocString[Len], SysStringByteLen, VariantCopy, VariantChangeType), each by name and as
// "oleaut32.dll!#<ordinal>". SAFEARRAY, CY, DATE and DECIMAL arithmetic are not implemented.
//
// A BSTR lives in the guest heap exactly as on Windows: a uint32 byte length at (bstr - 4), the UTF-16 data at bstr, and a
// 2-byte NUL after the data (not counted in the length). The VARIANT is the x64 layout: 24 bytes, vt (u16) at +0, the union at +8.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>

namespace macky {

namespace oleaut32 {

// Ordinals of oleaut32.dll (the ones this module registers).
inline constexpr int kOrdSysAllocString = 2, kOrdSysReAllocString = 3, kOrdSysAllocStringLen = 4, kOrdSysReAllocStringLen = 5,
                     kOrdSysFreeString = 6, kOrdSysStringLen = 7, kOrdVariantInit = 8, kOrdVariantClear = 9, kOrdVariantCopy = 10,
                     kOrdVariantChangeType = 12, kOrdSysStringByteLen = 149, kOrdSysAllocStringByteLen = 150;

// VARTYPE values and flags (wtypes.h).
inline constexpr uint16_t kVtEmpty = 0, kVtNull = 1, kVtI2 = 2, kVtI4 = 3, kVtR4 = 4, kVtR8 = 5, kVtCy = 6, kVtDate = 7, kVtBstr = 8,
                          kVtDispatch = 9, kVtError = 10, kVtBool = 11, kVtVariant = 12, kVtUnknown = 13, kVtDecimal = 14,
                          kVtI1 = 16, kVtUi1 = 17, kVtUi2 = 18, kVtUi4 = 19, kVtI8 = 20, kVtUi8 = 21, kVtInt = 22, kVtUint = 23,
                          kVtRecord = 36, kVtVector = 0x1000, kVtArray = 0x2000, kVtByref = 0x4000;
inline constexpr uint32_t kSizeofVariant = 24;
inline constexpr uint32_t kVariantDataOffset = 8;

// HRESULTs.
inline constexpr uint32_t kSOk = 0, kEInvalidArg = 0x80070057u, kEOutOfMemory = 0x8007000Eu, kDispETypeMismatch = 0x80020005u,
                          kDispEBadVarType = 0x80020008u, kDispEOverflow = 0x8002000Au;

} // namespace oleaut32

void RegisterX64Oleaut32Shims(X64HybridExecutor& ex);

} // namespace macky
