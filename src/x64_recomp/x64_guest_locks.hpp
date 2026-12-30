#pragma once

// The words of the guest's user-mode locks (CRITICAL_SECTION, SRWLOCK, std::mutex), changed only through these functions: with
// MACKY_THREADS=concurrent a free lock is taken and given back from translated code without the executor lock
// (x64_shims_inline.cpp) while another thread's shim or wait predicate works on the same words. One atomic operation decides
// who owns the lock; the other fields belong to the owner. `p` is the host address of the lock, 8-byte aligned (GuestLockFits).

#include <cstdint>

namespace macky {

inline bool GuestLockFits(const void* p) { return p && (reinterpret_cast<uintptr_t>(p) & 7) == 0; }

namespace guest_lock {
inline uint64_t* W64(uint8_t* p, size_t o) { return reinterpret_cast<uint64_t*>(p + o); }
inline uint32_t* W32(uint8_t* p, size_t o) { return reinterpret_cast<uint32_t*>(p + o); }
inline bool Cas(uint64_t* w, uint64_t from, uint64_t to) {
    return __atomic_compare_exchange_n(w, &from, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
} // namespace guest_lock

// ---- CRITICAL_SECTION x64: DebugInfo(8) LockCount(4) RecursionCount(4) OwningThread(8) LockSemaphore(8) SpinCount(8)
constexpr size_t kCsBytes = 40;
inline bool GuestCsTry(uint8_t* p, uint32_t tid, uint32_t recursion = 1) {
    using namespace guest_lock;
    uint32_t have = 0;
    if (__atomic_load_n(W64(p, 16), __ATOMIC_ACQUIRE) == tid) have = __atomic_load_n(W32(p, 12), __ATOMIC_RELAXED);
    else if (!Cas(W64(p, 16), 0, tid)) return false;
    __atomic_store_n(W32(p, 12), have + recursion, __ATOMIC_RELAXED);
    __atomic_fetch_add(W32(p, 8), recursion, __ATOMIC_RELAXED);
    return true;
}
// True: the section is free now (whoever waits for it has to be woken).
inline bool GuestCsLeave(uint8_t* p, uint32_t levels = 1) {
    using namespace guest_lock;
    const uint32_t have = __atomic_load_n(W32(p, 12), __ATOMIC_RELAXED);
    if (have == 0 || levels == 0) return false;
    const uint32_t left = have > levels ? have - levels : 0;
    __atomic_store_n(W32(p, 12), left, __ATOMIC_RELAXED);
    __atomic_fetch_sub(W32(p, 8), have - left, __ATOMIC_RELAXED);
    if (left == 0) __atomic_store_n(W64(p, 16), uint64_t{0}, __ATOMIC_SEQ_CST);
    return left == 0;
}
inline uint32_t GuestCsRecursion(uint8_t* p) { return __atomic_load_n(guest_lock::W32(p, 12), __ATOMIC_RELAXED); }

// ---- SRWLOCK: one pointer. Exclusive owner = 1; shared owners counted in steps of 0x10.
inline bool GuestSrwTryExclusive(uint8_t* p) { return guest_lock::Cas(guest_lock::W64(p, 0), 0, 1); }
inline bool GuestSrwTryShared(uint8_t* p) {
    uint64_t v = __atomic_load_n(guest_lock::W64(p, 0), __ATOMIC_ACQUIRE);
    while (!(v & 1))
        if (__atomic_compare_exchange_n(guest_lock::W64(p, 0), &v, v + 0x10, false, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) return true;
    return false;
}
inline void GuestSrwReleaseExclusive(uint8_t* p) { __atomic_store_n(guest_lock::W64(p, 0), uint64_t{0}, __ATOMIC_SEQ_CST); }
inline void GuestSrwReleaseShared(uint8_t* p) {
    uint64_t v = __atomic_load_n(guest_lock::W64(p, 0), __ATOMIC_ACQUIRE);
    while (!__atomic_compare_exchange_n(guest_lock::W64(p, 0), &v, v >= 0x10 ? v - 0x10 : 0, false, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {}
}

// ---- std::mutex (_Mtx_internal_imp_t): int type at +0 (0x100 = recursive), long thread_id at +0x48 (-1 when free), int count at
// +0x4C: free or owned is decided by those last eight bytes together.
constexpr size_t kMtxBytes = 0x50;
inline bool GuestMtxTry(uint8_t* p, uint32_t tid, bool lock_call, uint32_t count = 1) {
    using namespace guest_lock;
    uint64_t v = __atomic_load_n(W64(p, 0x48), __ATOMIC_ACQUIRE);
    for (;;) {
        const uint32_t owner = static_cast<uint32_t>(v), have = static_cast<uint32_t>(v >> 32);
        if (have != 0 && owner != tid) return false;
        if (have != 0 && !(__atomic_load_n(W32(p, 0), __ATOMIC_RELAXED) & 0x100) && !lock_call) return false; // try_lock of a plain mutex it already owns
        if (__atomic_compare_exchange_n(W64(p, 0x48), &v, uint64_t{have + count} << 32 | tid, false, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) return true;
    }
}
inline uint32_t GuestMtxCount(uint8_t* p) { return static_cast<uint32_t>(__atomic_load_n(guest_lock::W64(p, 0x48), __ATOMIC_ACQUIRE) >> 32); }
// True: the mutex is free now.
inline bool GuestMtxUnlock(uint8_t* p, uint32_t levels = 1) {
    using namespace guest_lock;
    const uint64_t v = __atomic_load_n(W64(p, 0x48), __ATOMIC_ACQUIRE); // the owner's: nobody else changes it
    const uint32_t have = static_cast<uint32_t>(v >> 32);
    if (have == 0) return false;
    const uint32_t left = have > levels ? have - levels : 0;
    __atomic_store_n(W64(p, 0x48), left ? uint64_t{left} << 32 | static_cast<uint32_t>(v) : uint64_t{0xFFFFFFFFu}, __ATOMIC_SEQ_CST);
    return left == 0;
}

} // namespace macky
