#pragma once

// State shared by X64HybridExecutor and the native modules built by macky_recomp from a PE32+ exe
// (docs/x64-aot.md). One definition: the host compiles MACKY_X64_STATE_BODY, and the lifter emits
// the same tokens as text into every module (X64Lifter::RuntimePrelude), hashed into the module ABI.

#include <cstdint>

#define MACKY_X64_STATE_BODY                                                                          \
    struct X64State;                                                                                  \
    struct X64Window {                                                                                \
        uint64_t base;                                                                                \
        uint64_t lim;   /* off = va - base may be accessed inline when off < lim: size - 31, so any access of up to 32 bytes fits */\
        uint64_t delta; /* host address = va + delta (modulo 2^64) */                                 \
        uint64_t size;                                                                                \
    };                                                                                                \
    typedef uint8_t* (*X64TranslateFn)(X64State* s, uint64_t va, uint64_t size, int write);           \
    typedef int (*X64StepFn)(X64State* s, uint64_t next_rip);                                         \
    typedef int (*X64CallFn)(X64State* s, uint64_t target, uint64_t return_rip, uint64_t frame_rsp);  \
    typedef uint64_t (*X64TscFn)(X64State* s, uint64_t ran); /* rdtsc, `ran` instructions after the last hook */ \
    typedef int (*X64NativeFn)(X64State* s);                                                          \
    struct X64State {                                                                                 \
        uint64_t gpr[16];                                                                             \
        uint64_t rflags;                                                                              \
        uint64_t rip;                                                                                 \
        uint64_t gs_base;                                                                             \
        uint64_t fs_base;                                                                             \
        uint64_t icount;                                                                              \
        uint64_t budget;                                                                              \
        uintptr_t host_stack_guard;                                                                   \
        const uint8_t* fn_ok;                                                                         \
        uint8_t* ymm; /* the thread's X64CpuState::ymm (16 x 32 bytes): shared with the interpreter */ \
        uint32_t* mxcsr; /* and its X64CpuState::mxcsr */                                             \
        X64Window stk;  /* the window of the last access through rsp */                               \
        X64Window* win; /* the thread's windows: 4,096, direct-mapped by MiB of guest address (mx_slot) */\
        X64TranslateFn translate;                                                                     \
        X64StepFn step;                                                                               \
        X64CallFn call;                                                                               \
        X64TscFn tsc;                                                                                 \
        void* host;                                                                                   \
    };                                                                                                \
    struct X64ModuleEntry {                                                                           \
        uint64_t va;                                                                                  \
        uint32_t fn;                                                                                  \
        uint32_t pad;                                                                                 \
    };                                                                                                \
    struct X64ModuleFunction {                                                                        \
        X64NativeFn code;                                                                             \
        uint64_t begin;                                                                               \
        uint64_t end;                                                                                 \
        uint64_t hash;                                                                                \
    };                                                                                                \
    enum { kX64Ret = 0, kX64Exit = 1, kX64ExitInterp = 2, kX64Stop = 3 };

#define MACKY_X64_STR2(...) #__VA_ARGS__
#define MACKY_X64_STR(...) MACKY_X64_STR2(__VA_ARGS__)

namespace macky_x64 {
MACKY_X64_STATE_BODY
} // namespace macky_x64

// Module exports (extern "C", default visibility):
//   uint32_t macky_x64_abi_version();
//   uint64_t macky_x64_image_base();
//   uint64_t macky_x64_image_hash();
//   size_t macky_x64_entry_count();           const macky_x64::X64ModuleEntry* macky_x64_entries();     // sorted by va
//   size_t macky_x64_function_count();        const macky_x64::X64ModuleFunction* macky_x64_functions();
