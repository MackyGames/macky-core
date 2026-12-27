#include "macky/x64_recomp/x64_guest_math.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "macky/x64_recomp/x64_hybrid.hpp"

namespace macky {

namespace {

// ucrtbase picks its FMA3 versions from CPUID, and those give other bits than its SSE2 ones in up to 2 % of the calls (tan,
// sin, cos, pow, exp). Every PC able to run a current game has FMA3, but our CPUID does not announce it (it goes with AVX2).
// The two flags, "the CPU has it" and "use it", are the operands of _set_FMA3_enable:
//   mov eax, [use]; cmp dword [has], 0; cmovne eax, ecx; mov [use], eax; ret
bool EnableFma3(X64HybridExecutor& ex, uint64_t set_enable) {
    uint8_t c[23];
    if (!set_enable || !ex.ReadMem(set_enable, c, sizeof c)) return false;
    static const uint8_t kShape[23] = {0x8B, 0x05, 0, 0, 0, 0, 0x83, 0x3D, 0, 0, 0, 0, 0, 0x0F, 0x45, 0xC1, 0x89, 0x05, 0, 0, 0, 0, 0xC3};
    for (size_t i = 0; i < sizeof c; ++i) {
        const bool operand = (i >= 2 && i < 6) || (i >= 8 && i < 12) || (i >= 18 && i < 22);
        if (!operand && c[i] != kShape[i]) return false;
    }
    const auto target = [&](size_t at, size_t end) {
        int32_t rel;
        std::memcpy(&rel, c + at, 4);
        return set_enable + end + static_cast<int64_t>(rel);
    };
    const uint64_t use = target(2, 6), has = target(8, 13);
    return use == target(18, 22) && ex.WriteU32(has, 1) && ex.WriteU32(use, 1);
}

} // namespace

int LoadX64GuestMath(X64HybridExecutor& ex, const std::string& ucrtbase_path, std::string& error) {
    const uint64_t base = ex.LoadPrivateGuestDll(ucrtbase_path, &error);
    if (!base) {
        if (error.empty()) error = "its DllMain stopped the guest";
        return 0;
    }
    if (!EnableFma3(ex, ex.GuestDllExportAt(base, "_set_FMA3_enable")))
        std::fprintf(stderr, "[x64 guest_math] no FMA3 switch in this ucrtbase.dll: its SSE2 versions run\n");
    static const char* const kNames[] = {
        "acos", "asin", "atan", "atan2", "cos", "cosh", "exp", "exp2", "expm1", "log", "log10", "log1p", "log2", "pow", "sin", "sinh", "tan", "tanh", "cbrt", "_hypot",
        "acosf", "asinf", "atanf", "atan2f", "cosf", "coshf", "expf", "exp2f", "expm1f", "logf", "log10f", "log1pf", "log2f", "powf", "sinf", "sinhf", "tanf", "tanhf", "cbrtf", "_hypotf"};
    int bound = 0;
    for (const char* name : kNames)
        if (const uint64_t va = ex.GuestDllExportAt(base, name); va && ex.PatchImportSlots(name, va)) ++bound;
    if (!bound) error = "the program imports none of its functions";
    else std::fprintf(stderr, "[x64 guest_math] %d maths functions run from the game's ucrtbase.dll\n", bound);
    return bound;
}

} // namespace macky
