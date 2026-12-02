// Coverage recording (MACKY_COVERAGE) in the interpreter hot path:
//  - differential: exec.bin / edges.txt for a fixed program must stay byte-identical to what the
//    original std::set implementation wrote (hashes below were taken from that implementation);
//  - Load/merge: files left by an earlier run are kept and merged, a second identical run is a no-op;
//  - bench: `test_coverage_cheap bench K M` runs a jump-heavy loop (K blocks, M iterations) and
//    prints interpreted steps/s (run it with and without MACKY_COVERAGE=<dir> in the environment).
// The recorder is a function-local static read from the environment once per process, so every
// run happens in a child process (the files are written when it exits).
#include "macky/pe_loader.hpp"
#include "macky/x86_hybrid.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

void W16(std::vector<uint8_t>& b, size_t o, uint16_t v) { std::memcpy(b.data() + o, &v, 2); }
void W32(std::vector<uint8_t>& b, size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); }
void P32(std::vector<uint8_t>& b, uint32_t v) { uint8_t t[4]; std::memcpy(t, &v, 4); b.insert(b.end(), t, t + 4); }

constexpr uint32_t kBase = 0x00400000u, kText = 0x1000u;

// Jump-heavy program: K blocks [inc eax; jmp next; 16 x int3] (each jmp lands >15 bytes away: one
// "br" edge), then call F (call + ret edges), call edx (icall), jmp edx (ijmp) into
// [dec ecx; jnz first block (back edge)], then xor eax,eax; ret. Runs M iterations.
std::vector<uint8_t> BuildProgram(uint32_t K, uint32_t M) {
    std::vector<uint8_t> c;
    c.push_back(0xB9); P32(c, M);                       // mov ecx, M
    const uint32_t head = static_cast<uint32_t>(c.size());
    for (uint32_t i = 0; i < K; ++i) {
        const uint32_t at = static_cast<uint32_t>(c.size());
        c.push_back(0x40);                              // inc eax
        c.push_back(0xE9); P32(c, 16u);                 // jmp over the pad to the next block
        (void)at;
        c.insert(c.end(), 16, 0xCC);
    }
    const uint32_t call_f = static_cast<uint32_t>(c.size());
    c.push_back(0xE8); P32(c, 0);                       // call F (patched)
    const uint32_t mov_f = static_cast<uint32_t>(c.size());
    c.push_back(0xBA); P32(c, 0);                       // mov edx, F (patched)
    c.push_back(0xFF); c.push_back(0xD2);               // call edx
    const uint32_t mov_g = static_cast<uint32_t>(c.size());
    c.push_back(0xBA); P32(c, 0);                       // mov edx, G (patched)
    c.push_back(0xFF); c.push_back(0xE2);               // jmp edx
    c.insert(c.end(), 20, 0xCC);
    const uint32_t f = static_cast<uint32_t>(c.size());
    c.push_back(0xC3);                                  // F: ret
    c.insert(c.end(), 20, 0xCC);
    const uint32_t g = static_cast<uint32_t>(c.size());
    c.push_back(0x49);                                  // G: dec ecx
    c.push_back(0x0F); c.push_back(0x85);               // jnz head
    P32(c, head - (static_cast<uint32_t>(c.size()) + 4u));
    c.push_back(0x31); c.push_back(0xC0); c.push_back(0xC3); // xor eax, eax; ret
    W32(c, call_f + 1, f - (call_f + 5u));
    W32(c, mov_f + 1, kBase + kText + f);
    W32(c, mov_g + 1, kBase + kText + g);
    return c;
}

std::vector<uint8_t> BuildPe(const std::vector<uint8_t>& code) {
    const auto up = [](uint32_t v, uint32_t a) { return (v + a - 1u) / a * a; };
    const uint32_t text_raw = up(static_cast<uint32_t>(code.size()), 0x200u);
    const uint32_t text_v = up(text_raw, 0x1000u);
    std::vector<uint8_t> pe(0x400u + text_raw + 0x200u, 0);
    W16(pe, 0x00, 0x5A4Du);
    W32(pe, 0x3C, 0x80u);
    W32(pe, 0x80, 0x00004550u);
    W16(pe, 0x84, 0x014Cu);
    W16(pe, 0x86, 2u);
    W16(pe, 0x94, 0xE0u);
    W16(pe, 0x98, 0x010Bu);
    W32(pe, 0x98 + 16, kText);
    W32(pe, 0x98 + 28, kBase);
    W32(pe, 0x98 + 56, kText + text_v + 0x1000u);
    W32(pe, 0x98 + 92, 16u);
    auto sec = [&](size_t idx, const char* name, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t ch) {
        const size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        W32(pe, off + 8, vsize);
        W32(pe, off + 12, va);
        W32(pe, off + 16, rsize);
        W32(pe, off + 20, roff);
        W32(pe, off + 36, ch);
    };
    sec(0, ".text", text_raw, kText, text_raw, 0x400u, 0x60000020u);
    sec(1, ".data", 0x200u, kText + text_v, 0x200u, 0x400u + text_raw, 0xC0000040u);
    std::memcpy(pe.data() + 0x400, code.data(), code.size());
    return pe;
}

// Child: run the program once (coverage is on when MACKY_COVERAGE is in the environment).
int RunChild(uint32_t K, uint32_t M, bool print) {
    const auto bytes = BuildPe(BuildProgram(K, M));
    macky::PeImage pe;
    if (!pe.LoadFromBytes(bytes)) { std::cerr << "PE load failed\n"; return 2; }
    macky::X86HybridExecutor exec;
    if (!exec.LoadPe(pe)) { std::cerr << "LoadPe failed\n"; return 2; }
    const auto t0 = std::chrono::steady_clock::now();
    const auto res = exec.RunFromEntry(4000000000ull);
    const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!res.halted_cleanly) { std::cerr << "run failed: " << res.error << "\n"; return 3; }
    if (print) {
        std::printf("K=%u M=%u coverage=%s steps=%llu time=%.3fs  %.2f Msteps/s\n", K, M, std::getenv("MACKY_COVERAGE") ? "on" : "off",
                    static_cast<unsigned long long>(res.steps_executed), dt, static_cast<double>(res.steps_executed) / dt / 1e6);
    }
    return 0;
}

std::string Slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

uint64_t Fnv(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}

bool RunSelf(const char* self, const fs::path& dir, uint32_t K, uint32_t M) {
    const std::string cmd = "MACKY_COVERAGE='" + dir.string() + "' '" + self + "' child " + std::to_string(K) + " " + std::to_string(M) + " 2>/dev/null";
    return std::system(cmd.c_str()) == 0;
}

// Hashes of exec.bin / edges.txt written by the original std::set recorder for K=300, M=3.
constexpr uint64_t kGoldenBits = 0x3846f8367d906d24ull, kGoldenEdges = 0x46a0126873da1d05ull;
constexpr uint32_t kK = 300, kM = 3;

} // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && !std::strcmp(argv[1], "child")) return RunChild(std::atoi(argv[2]), std::atoi(argv[3]), false);
    if (argc >= 4 && !std::strcmp(argv[1], "bench")) return RunChild(std::atoi(argv[2]), std::atoi(argv[3]), true);

    const fs::path root = fs::temp_directory_path() / ("macky_cov_cheap_" + std::to_string(::getpid()));
    fs::remove_all(root);
    const fs::path d1 = root / "a";
    assert(RunSelf(argv[0], d1, kK, kM));
    const std::string bits = Slurp(d1 / "exec.bin"), edges = Slurp(d1 / "edges.txt");
    if (kGoldenBits == 0) std::printf("GOLDEN bits=0x%llxull edges=0x%llxull (%zu bytes, %zu lines)\n", static_cast<unsigned long long>(Fnv(bits)),
                                      static_cast<unsigned long long>(Fnv(edges)), bits.size(),
                                      static_cast<size_t>(std::count(edges.begin(), edges.end(), '\n')));
    else {
        assert(Fnv(bits) == kGoldenBits);
        assert(Fnv(edges) == kGoldenEdges);
    }
    // Every kind of edge is recorded, sorted by (kind, from, to) as the old std::set printed them.
    assert(edges.find("br ") != std::string::npos && edges.find("call ") != std::string::npos &&
           edges.find("icall ") != std::string::npos && edges.find("ijmp ") != std::string::npos && edges.find("ret ") != std::string::npos);

    // A second identical run over the same directory changes nothing.
    assert(RunSelf(argv[0], d1, kK, kM));
    assert(Slurp(d1 / "exec.bin") == bits && Slurp(d1 / "edges.txt") == edges);

    // Load/merge: older files (an unrelated edge, an unrelated instruction bit) survive a new run.
    const fs::path d2 = root / "b";
    fs::create_directories(d2);
    std::string old_bits = bits;
    std::fill(old_bits.begin(), old_bits.end(), '\0');
    old_bits.back() = static_cast<char>(0x80); // last image byte
    {
        std::ofstream(d2 / "exec.bin", std::ios::binary).write(old_bits.data(), static_cast<std::streamsize>(old_bits.size()));
        std::ofstream(d2 / "edges.txt") << "call 401234 405678\nret 405678 401239\n";
    }
    assert(RunSelf(argv[0], d2, kK, kM));
    const std::string e2 = Slurp(d2 / "edges.txt"), b2 = Slurp(d2 / "exec.bin");
    assert(e2.find("call 401234 405678\n") != std::string::npos && e2.find("ret 405678 401239\n") != std::string::npos);
    assert(static_cast<uint8_t>(b2.back()) & 0x80u);
    std::string expected_bits = bits;
    expected_bits.back() = static_cast<char>(static_cast<uint8_t>(expected_bits.back()) | 0x80u);
    assert(b2 == expected_bits);
    // Merged file = the fresh edges plus the two old ones, in sorted order, once each.
    size_t lines = static_cast<size_t>(std::count(e2.begin(), e2.end(), '\n'));
    assert(lines == static_cast<size_t>(std::count(edges.begin(), edges.end(), '\n')) + 2u);

    fs::remove_all(root);
    std::cout << "test_coverage_cheap: OK\n";
    return 0;
}
