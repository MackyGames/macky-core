// Bench of the game's read pattern on the Win32 file shim (not a ctest: prints timings).
//
// Sims 2 reads its packages with ~200k tiny ReadFile calls (64 B to 4 KB) each preceded by a
// SetFilePointer, on one read-only handle. The cost is per call, not per byte. This runs N reads of
// random size at random offsets over a 100 MB file (SetFilePointer + ReadFile), warm cache, and
// prints ns per read plus a checksum of everything read (must match between builds).
//   cmake --build . --target bench_read_io && ./bench_read_io [reads] [size_mb] [dir]
#include "macky/win32_vfs.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    const int reads = argc > 1 ? std::atoi(argv[1]) : 200000;
    const uint64_t size = (argc > 2 ? static_cast<uint64_t>(std::atoll(argv[2])) : 100ull) << 20;
    const fs::path root = argc > 3 ? fs::path(argv[3]) : fs::temp_directory_path() / "macky_bench_read_io";
    fs::remove_all(root);
    fs::create_directories(root);
    {
        std::ofstream out(root / "big.package", std::ios::binary);
        std::vector<uint8_t> blk(1 << 20);
        for (uint64_t off = 0; off < size; off += blk.size()) {
            for (size_t i = 0; i < blk.size(); ++i) blk[i] = static_cast<uint8_t>((off + i) * 2654435761u >> 13);
            out.write(reinterpret_cast<const char*>(blk.data()), static_cast<std::streamsize>(blk.size()));
        }
    }
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();
    macky::HANDLE h = macky::CreateFileA("C:\\big.package", macky::GENERIC_READ, macky::FILE_SHARE_READ, nullptr,
                                         macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == macky::INVALID_HANDLE_VALUE) { std::fprintf(stderr, "no abre\n"); return 1; }

    std::vector<uint8_t> buf(4096);
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto rnd = [&] { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return state; };
    struct Op { uint32_t off; uint32_t len; };
    std::vector<Op> ops(reads);
    for (auto& o : ops) {
        o.len = 64 + static_cast<uint32_t>(rnd() % (4096 - 64 + 1));
        o.off = static_cast<uint32_t>(rnd() % (size - 4096));
    }
    auto run = [&](uint64_t* sum) {
        const auto t0 = std::chrono::steady_clock::now();
        for (const Op& o : ops) {
            macky::SetFilePointer(h, static_cast<macky::LONG>(o.off), nullptr, macky::FILE_BEGIN);
            macky::DWORD n = 0;
            macky::ReadFile(h, buf.data(), o.len, &n, nullptr);
            *sum += buf[0] + buf[n - 1] * 3ull + n;
        }
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / ops.size();
    };
    uint64_t sum = 0;
    run(&sum); // warm: the first pass pages the file in
    sum = 0;
    const double ns = run(&sum);
    std::printf("reads=%d size=%llu MB  %.1f ns/lectura (%.3f us)  checksum=%llu\n", reads,
                static_cast<unsigned long long>(size >> 20), ns, ns / 1000.0, static_cast<unsigned long long>(sum));
    macky::CloseHandle(h);
    fs::remove_all(root);
    return 0;
}
