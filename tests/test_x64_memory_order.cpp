// Memory-order litmus tests of the x64 guest accesses: the native modules' prelude (X64Lifter::RuntimePrelude, compiled here exactly
// as macky_recomp does) against itself and against the C++ helpers of the interpreter and the shims (x64_guest_atomics.hpp).
//
// x86 (TSO) forbids the counted outcomes: message passing, load buffering, IRIW, and store buffering with a LOCK between.
// The same program built with plain accesses (MX_ORDER=0) is the control: it must show at least one forbidden outcome, or the
// test would prove nothing. Usage: test_x64_memory_order [rounds]
#include "macky/x64_recomp/x64_lifter.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

static const char* const kDriver = R"SRC(
#include "x64_guest_atomics.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <pthread/qos.h>
#include <thread>
#include <vector>
typedef uint64_t u64;
// Slot 0 / 1 are the two shared locations, far apart; `off` moves both inside their line (12 with 8 bytes crosses 16).
constexpr int kSlots = 4096, kStride = 256;
static uint8_t* g_a; static uint8_t* g_b;
static u64 r[4][kSlots];
static std::atomic<int> g_go{0};
static int P(int i) { return (int)((unsigned)i * 2654435761u % kSlots); } // scattered: the hardware reorders more
static bool run(int rounds, int threads, const std::function<void(int, int)>& body, const std::function<bool(int)>& bad, u64& hits) {
    hits = 0;
    for (int k = 0; k < rounds; ++k) {
        memset(g_a, 0, (size_t)kSlots * kStride); memset(g_b, 0, (size_t)kSlots * kStride);
        std::atomic<int> ready{0}; g_go = 0;
        std::vector<std::thread> t;
        for (int n = 0; n < threads; ++n) t.emplace_back([&, n] {
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            ++ready; while (!g_go.load(std::memory_order_acquire)) {}
            for (int i = 0; i < kSlots; ++i) body(n, P(i));
        });
        while (ready != threads) {}
        g_go.store(1, std::memory_order_release);
        for (auto& x : t) x.join();
        for (int i = 0; i < kSlots; ++i) hits += bad(i);
    }
    return hits == 0;
}
// Lockstep before each store buffering pair: free-running threads almost never overlap closely enough to show that outcome.
alignas(256) static std::atomic<u64> g_step[2][32];
// The load must hit while the store waits for its line, which the other core has just read.
static void warm(const uint8_t* y) { static thread_local volatile u64 sink; sink = *(const volatile u64*)y; }
static void meet(int t) {
    const u64 k = g_step[t][0].load(std::memory_order_relaxed) + 1;
    g_step[t][0].store(k, std::memory_order_release);
    while (g_step[!t][0].load(std::memory_order_acquire) < k) {}
}
static int failures = 0; static u64 control = 0;
static void test(const char* name, int rounds, int threads, std::function<void(int, int)> body, std::function<bool(int)> bad) {
    u64 h; run(rounds, threads, body, bad, h);
    control += h;
    printf("  %-44s %llu forbidden of %llu\n", name, (unsigned long long)h, (unsigned long long)rounds * kSlots);
    if (h) ++failures;
}
int main(int argc, char** argv) {
    const int R = argc > 1 ? atoi(argv[1]) : 300;
    g_a = (uint8_t*)aligned_alloc(16384, (size_t)kSlots * kStride); g_b = (uint8_t*)aligned_alloc(16384, (size_t)kSlots * kStride);
    for (int off : {0, 4, 12}) {
        auto A = [off](int i) { return g_a + (size_t)i * kStride + off; };
        auto B = [off](int i) { return g_b + (size_t)i * kStride + off; };
        char nm[96];
        snprintf(nm, sizeof nm, "message passing, 8 bytes at +%d", off);
        test(nm, R, 2, [=](int t, int i) { if (!t) { mx_st64(0, A(i), 1); mx_st64(0, B(i), 1); } else { r[0][i] = mx_ld64(0, B(i)); r[1][i] = mx_ld64(0, A(i)); } },
             [](int i) { return r[0][i] == 1 && r[1][i] == 0; });
        snprintf(nm, sizeof nm, "load buffering, 8 bytes at +%d", off);
        test(nm, R, 2, [=](int t, int i) { if (!t) { r[0][i] = mx_ld64(0, A(i)); mx_st64(0, B(i), 1); } else { r[1][i] = mx_ld64(0, B(i)); mx_st64(0, A(i), 1); } },
             [](int i) { return r[0][i] == 1 && r[1][i] == 1; });
    }
    auto A = [](int i) { return g_a + (size_t)i * kStride; };
    auto B = [](int i) { return g_b + (size_t)i * kStride; };
    for (int off : {0, 4}) {
        char nm[96];
        snprintf(nm, sizeof nm, "message passing, vector data at +%d", off);
        test(nm, R, 2, [=](int t, int i) { if (!t) { mx_vs(0, A(i) + off, (mxq){1, 1}); mx_st32(0, B(i), 1); } else { r[0][i] = mx_ld32(0, B(i)); const mxq v = mx_vl(0, A(i) + off); r[1][i] = v[0] & v[1]; } },
             [](int i) { return r[0][i] == 1 && r[1][i] == 0; });
        snprintf(nm, sizeof nm, "message passing, vector flag at +%d", off);
        test(nm, R, 2, [=](int t, int i) { if (!t) { mx_st32(0, A(i), 1); mx_vs(0, B(i) + off, (mxq){1, 1}); } else { const mxq v = mx_vl(0, B(i) + off); r[0][i] = v[0] | v[1]; r[1][i] = mx_ld32(0, A(i)); } },
             [](int i) { return r[0][i] == 1 && r[1][i] == 0; });
    }
    test("message passing, module writes, C++ reads", R, 2, [=](int t, int i) { if (!t) { mx_st32(0, A(i), 1); mx_st8(0, B(i), 1); } else { uint8_t f = 0; uint32_t v = 0; macky::GuestLoad(B(i), &f, 1); macky::GuestLoad(A(i), &v, 4); r[0][i] = f; r[1][i] = v; } },
         [](int i) { return r[0][i] == 1 && r[1][i] == 0; });
    test("message passing, C++ writes, module reads", R, 2, [=](int t, int i) { if (!t) { const uint8_t d[24] = {1}; const uint32_t one = 1; macky::GuestStore(A(i), d, sizeof d); macky::GuestStore(B(i), &one, 4); } else { r[0][i] = mx_ld32(0, B(i)); r[1][i] = mx_ld8(0, A(i)); } },
         [](int i) { return r[0][i] == 1 && r[1][i] == 0; });
    test("independent readers (IRIW)", R, 4, [=](int t, int i) {
             if (t == 0) mx_st64(0, A(i), 1); else if (t == 1) mx_st64(0, B(i), 1);
             else if (t == 2) { r[0][i] = mx_ld64(0, A(i)); r[1][i] = mx_ld64(0, B(i)); } else { r[2][i] = mx_ld64(0, B(i)); r[3][i] = mx_ld64(0, A(i)); } },
         [](int i) { return r[0][i] == 1 && r[1][i] == 0 && r[2][i] == 1 && r[3][i] == 0; });
#if MX_ORDER
    // Store -> load is the one order x86 leaves free; a LOCK (or MFENCE) between them closes it. At +12 the accesses
    // are the plain ones next to a barrier: this Mac almost never lets an LDAPR pass an STLR, so +0 would prove nothing.
    { u64 h; run(R, 2, [=](int t, int i) { uint8_t *x = (t ? B(i) : A(i)) + 12, *y = (t ? A(i) : B(i)) + 12; warm(y); meet(t); mx_st64(0, x, 1); r[t][i] = mx_ld64(0, y); }, [](int i) { return !r[0][i] && !r[1][i]; }, h);
      printf("  %-44s %llu seen (allowed)\n", "store buffering, nothing between", (unsigned long long)h);
      if (!h) { printf("  the store buffering tests below cannot see a missing barrier\n"); ++failures; } }
    test("store buffering, xchg", R, 2, [=](int t, int i) { uint8_t *x = (t ? B(i) : A(i)) + 12, *y = (t ? A(i) : B(i)) + 12; warm(y); meet(t); (void)mx_xchg<32>(x + 4, 1); r[t][i] = mx_ld64(0, y); }, [](int i) { return !r[0][i] && !r[1][i]; });
    test("store buffering, lock or [stack]", R, 2, [=](int t, int i) { uint64_t s = 0; uint8_t *x = (t ? B(i) : A(i)) + 12, *y = (t ? A(i) : B(i)) + 12; warm(y); meet(t); mx_st64(0, x, 1); (void)mx_xor_<32>((uint8_t*)&s, 0); r[t][i] = mx_ld64(0, y); }, [](int i) { return !r[0][i] && !r[1][i]; });
    test("store buffering, cmpxchg that fails", R, 2, [=](int t, int i) { uint64_t s = 0, e = 5; uint8_t *x = (t ? B(i) : A(i)) + 12, *y = (t ? A(i) : B(i)) + 12; warm(y); meet(t); mx_st64(0, x, 1); (void)mx_cas<64>((uint8_t*)&s, e, 9); r[t][i] = mx_ld64(0, y); }, [](int i) { return !r[0][i] && !r[1][i]; });
    // Eight threads on the same words: every kind of atomic operation loses nothing.
    { constexpr int kT = 8, kN = 200000; alignas(16) static uint8_t w[64]; memset(w, 0, 64); std::vector<std::thread> t; std::atomic<u64> won{0};
      for (int n = 0; n < kT; ++n) t.emplace_back([&, n] { for (int i = 0; i < kN; ++i) {
          mx_xadd<64>(w, 1); mx_xsub<32>(w + 8, 1);
          uint64_t e = mx_ld16(0, w + 12); while (!mx_cas<16>(w + 12, e, e + 1)) {}
          for (;;) { uint32_t v; macky::GuestLoad(w + 16, &v, 4); if (macky::GuestCas(w + 16, v, v + 1, 4)) break; }
          mx_xadd<32>(w + 16, 1);
          if (!(mx_xor_<32>(w + 20, 1u << n) >> n & 1)) ++won; mx_xand<32>(w + 20, ~(1ull << n)); } });
      for (auto& x : t) x.join();
      const bool ok = mx_ld64(0, w) == (u64)kT * kN && mx_ld32(0, w + 8) == (uint32_t)-(kT * kN) && mx_ld16(0, w + 12) == (uint16_t)(kT * kN) && mx_ld32(0, w + 16) == 2u * kT * kN && won == (u64)kT * kN;
      printf("  8-thread counters: %s\n", ok ? "exact" : "LOST UPDATES"); if (!ok) ++failures; }
    return failures ? 1 : 0;
#else
    return control ? 0 : 1; // the control: plain accesses do show forbidden outcomes on this Mac
#endif
}
)SRC";

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("macky_x64_order_" + std::to_string(getpid()));
    fs::create_directories(dir);
    { std::ofstream(dir / "order.cpp") << macky::X64Lifter::RuntimePrelude() << kDriver; }
    int rc = 0;
    for (int order : {0, 1}) {
        const std::string bin = (dir / ("order" + std::to_string(order))).string();
        const std::string cc = "clang++ -std=c++17 -O2 -arch arm64 -DMX_ORDER=" + std::to_string(order) + " -I'" MACKY_X64_RECOMP_SRC "' '" +
                               (dir / "order.cpp").string() + "' -o '" + bin + "'";
        if (std::system(cc.c_str()) != 0) { std::printf("compile failed\n"); rc = 2; break; }
        std::printf("%s:\n", order ? "ordered accesses" : "plain accesses (control: at least one forbidden outcome expected)");
        std::fflush(stdout);
        if (std::system(("'" + bin + "' " + (argc > 1 ? argv[1] : "300")).c_str()) != 0) { std::printf("FAILED\n"); rc = 1; }
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (!rc) std::printf("x64 memory order: all tests passed\n");
    return rc;
}
