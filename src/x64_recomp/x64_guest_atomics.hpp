#pragma once

// x86 memory ordering for guest memory touched from C++ (interpreter and shims), the counterpart of the mx_ld / mx_st / mx_cas
// helpers of the native modules (x64_lifter.cpp): loads acquire, stores release, LOCK operations are full barriers. A naturally
// sized access inside 16 bytes is single-copy atomic (FEAT_LSE2, every Apple Silicon Mac); one that crosses is a plain access
// next to a barrier, which orders it but may tear, as x86 allows across a cache line.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace macky {

inline bool GuestAtomicFits(const void* p, size_t n) { return (reinterpret_cast<uintptr_t>(p) & 15) + n <= 16; }

inline void GuestLoad(const uint8_t* p, void* dst, size_t n) {
    if (GuestAtomicFits(p, n)) {
        switch (n) {
            case 1: { const uint8_t v = __atomic_load_n(p, __ATOMIC_ACQUIRE); std::memcpy(dst, &v, 1); return; }
            case 2: { const uint16_t v = __atomic_load_n(reinterpret_cast<const uint16_t*>(p), __ATOMIC_ACQUIRE); std::memcpy(dst, &v, 2); return; }
            case 4: { const uint32_t v = __atomic_load_n(reinterpret_cast<const uint32_t*>(p), __ATOMIC_ACQUIRE); std::memcpy(dst, &v, 4); return; }
            case 8: { const uint64_t v = __atomic_load_n(reinterpret_cast<const uint64_t*>(p), __ATOMIC_ACQUIRE); std::memcpy(dst, &v, 8); return; }
            default: break;
        }
    }
    if ((n == 16 || n == 32) && (reinterpret_cast<uintptr_t>(p) & 7) == 0) {
        for (size_t i = 0; i < n; i += 8) GuestLoad(p + i, static_cast<uint8_t*>(dst) + i, 8);
        return;
    }
    std::memcpy(dst, p, n);
    std::atomic_thread_fence(std::memory_order_acquire);
}

inline void GuestStore(uint8_t* p, const void* src, size_t n) {
    if (GuestAtomicFits(p, n)) {
        switch (n) {
            case 1: { uint8_t v; std::memcpy(&v, src, 1); __atomic_store_n(p, v, __ATOMIC_RELEASE); return; }
            case 2: { uint16_t v; std::memcpy(&v, src, 2); __atomic_store_n(reinterpret_cast<uint16_t*>(p), v, __ATOMIC_RELEASE); return; }
            case 4: { uint32_t v; std::memcpy(&v, src, 4); __atomic_store_n(reinterpret_cast<uint32_t*>(p), v, __ATOMIC_RELEASE); return; }
            case 8: { uint64_t v; std::memcpy(&v, src, 8); __atomic_store_n(reinterpret_cast<uint64_t*>(p), v, __ATOMIC_RELEASE); return; }
            default: break;
        }
    }
    if ((n == 16 || n == 32) && (reinterpret_cast<uintptr_t>(p) & 7) == 0) {
        for (size_t i = 0; i < n; i += 8) GuestStore(p + i, static_cast<const uint8_t*>(src) + i, 8);
        return;
    }
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(p, src, n);
}

// Full-barrier compare and swap of 1, 2, 4 or 8 bytes that fit in 16. False: the bytes were no longer `expected`.
inline bool GuestCas(uint8_t* p, uint64_t expected, uint64_t desired, size_t n) {
    auto cas = [&](auto* q) {
        using T = std::remove_reference_t<decltype(*q)>;
        T e = static_cast<T>(expected);
        return __atomic_compare_exchange_n(q, &e, static_cast<T>(desired), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    };
    switch (n) {
        case 1: return cas(p);
        case 2: return cas(reinterpret_cast<uint16_t*>(p));
        case 4: return cas(reinterpret_cast<uint32_t*>(p));
        default: return cas(reinterpret_cast<uint64_t*>(p));
    }
}

} // namespace macky
