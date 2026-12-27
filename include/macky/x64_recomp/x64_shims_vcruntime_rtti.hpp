#pragma once

#include <cstdint>
#include <functional>

namespace macky {

class X64HybridExecutor;

/**
 * vcruntime140.dll RTTI and exception-support runtime for PE32+ guests (x64_shims_vcruntime_rtti.cpp), exact MSVC x64 ABI
 * (all type records are 32-bit RVAs relative to the image base; the base is recovered as `locator - locator.pSelf`):
 *
 *   _RTTICompleteObjectLocator (vptr[-1])   +0 signature (1) +4 offset +8 cdOffset +0xC pTypeDescriptor +0x10 pClassDescriptor
 *                                           +0x14 pSelf
 *   _RTTIClassHierarchyDescriptor           +0 signature +4 attributes (1 multiple, 2 virtual, 4 ambiguous) +8 numBaseClasses
 *                                           +0xC pBaseClassArray (int32 RVAs of _RTTIBaseClassDescriptor, depth first)
 *   _RTTIBaseClassDescriptor                +0 pTypeDescriptor +4 numContainedBases +8 mdisp +0xC pdisp +0x10 vdisp
 *                                           +0x14 attributes (NOTVISIBLE 1, AMBIGUOUS 2, PRIVORPROTBASE 4, PRIVORPROTINCOMPOBJ 8,
 *                                           VBOFCONTOBJ 0x10, NONPOLYMORPHIC 0x20, HASPCHD 0x40)
 *   TypeDescriptor (std::type_info)         +0 vptr +8 _UndecoratedName (cache) +0x10 decorated name (".?AVFoo@@")
 *
 * __RTDynamicCast follows MSVC's FindSI/MI/VITargetTypeInstance: a down-cast needs the target to hold the source as a public
 * base at the source's offset; otherwise it is an up-/cross-cast and needs the source to be a public base of the complete
 * object and the target a unique public base. A failed cast returns 0 (a `dynamic_cast<T&>` that fails would throw bad_cast;
 * there is no C++ throw support yet, so it logs once and returns 0). __RTtypeid(nullptr) (bad_typeid) returns 0 likewise.
 * VfDelta (displacement of the vfptr) is 0 for every compiler output seen so far; non-zero is honored as `inptr + VfDelta`.
 *
 * Also here: __RTCastToVoid, __std_type_info_name/compare/hash, __std_exception_copy/destroy, __std_terminate, _purecall and
 * __current_exception / __current_exception_context (one slot per guest thread, heap cells).
 */
namespace vcruntime_rtti {

inline constexpr uint32_t kBcdNotVisible = 0x01, kBcdAmbiguous = 0x02, kBcdPrivOrProtBase = 0x04, kBcdPrivOrProtInCompObj = 0x08,
                          kBcdVbOfContObj = 0x10, kBcdNonPolymorphic = 0x20, kBcdHasPchd = 0x40;
inline constexpr uint32_t kChdMultiInh = 1, kChdVirtInh = 2, kChdAmbiguous = 4;

// Core algorithms, directly testable. Return 0 on null input / no match.
uint64_t DynamicCast(X64HybridExecutor& e, uint64_t inptr, int32_t vf_delta, uint64_t src_type, uint64_t target_type, bool* failed_ref = nullptr);
uint64_t CastToVoid(X64HybridExecutor& e, uint64_t inptr);
uint64_t TypeId(X64HybridExecutor& e, uint64_t inptr);

} // namespace vcruntime_rtti

struct X64VcruntimeHooks {
    std::function<uint64_t()> purecall_handler;  // _set_purecall_handler's current value (0 = none)
    std::function<uint64_t()> terminate_handler; // set_terminate's current value (0 = none)
};

// Registers the imports by bare name. RegisterX64CrtAndKernelBaseShims calls it.
void RegisterX64VcruntimeRttiShims(X64HybridExecutor& ex, X64VcruntimeHooks hooks = {});

} // namespace macky
