// Bench of the game's save sequence on the Win32 file shim (not a ctest: prints timings).
//
// Per resource file, as Sims2EP9 does it (cGZFile::SetLength at 0x41ecd9 + the chunked record
// writer at 0x7a1840): CreateFile(CREATE_ALWAYS), SetLength(0) = SetFilePointer(0, FILE_BEGIN) +
// SetEndOfFile + SetFilePointer(0, FILE_CURRENT), 1 KB written in 256-byte chunks, SetLength(1 KB)
// (same trio), CloseHandle. Build it against the vfs you want to measure:
//   clang++ -std=c++17 -O2 -Iinclude tests/bench_save_io.cpp src/win32_shims/win32_vfs.cpp \
//       src/win32_shims/win32_system.cpp -o bench_save_io
// and run `bench_save_io [files] [dir]`; it prints a content hash of every file for comparison.
#include "macky/win32_vfs.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    const int files = argc > 1 ? std::atoi(argv[1]) : 20000;
    const fs::path root = argc > 2 ? fs::path(argv[2]) : fs::temp_directory_path() / "macky_bench_save_io";
    fs::remove_all(root);
    fs::create_directories(root / "S");
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    macky::Win32Vfs::Instance().ClearCache();

    std::string payload(1024, 'x');
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>('a' + (i * 7) % 26);
    uint64_t calls = 0;
    using Clock = std::chrono::steady_clock;
    double t_create = 0, t_setlen = 0, t_write = 0, t_close = 0;
    auto lap = [](Clock::time_point& t) {
        const auto now = Clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - t).count();
        t = now;
        return ms;
    };
    Clock::time_point lt = Clock::now();
    auto set_length = [&](macky::HANDLE h, int64_t len) {
        macky::SetFilePointer(h, static_cast<macky::LONG>(len), nullptr, macky::FILE_BEGIN);
        macky::SetEndOfFile(h);
        macky::SetFilePointer(h, 0, nullptr, macky::FILE_CURRENT);
        calls += 3;
        t_setlen += lap(lt);
    };
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < files; ++i) {
        const std::string name = "C:\\S\\res_" + std::to_string(i) + ".tmp";
        lap(lt);
        macky::HANDLE h = macky::CreateFileA(name.c_str(), macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr,
                                             macky::CREATE_ALWAYS, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
        t_create += lap(lt);
        set_length(h, 0);
        for (size_t off = 0; off < payload.size(); off += 256) {
            macky::DWORD n = 0;
            macky::WriteFile(h, payload.data() + off, 256, &n, nullptr);
            ++calls;
        }
        t_write += lap(lt);
        set_length(h, 1024);
        macky::CloseHandle(h);
        t_close += lap(lt);
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("phases: CreateFile %.1f ms, SetLength x2 %.1f ms, WriteFile x4 %.1f ms, CloseHandle %.1f ms\n", t_create,
                t_setlen, t_write, t_close);
    uint64_t hash = 1469598103934665603ull, bytes = 0;
    for (int i = 0; i < files; ++i) {
        std::FILE* f = std::fopen((root / "S" / ("res_" + std::to_string(i) + ".tmp")).c_str(), "rb");
        if (!f) { std::cerr << "missing file " << i << "\n"; return 1; }
        int c;
        while ((c = std::fgetc(f)) != EOF) { hash = (hash ^ static_cast<uint8_t>(c)) * 1099511628211ull; ++bytes; }
        std::fclose(f);
    }
    std::printf("files=%d calls=%llu total=%.1f ms (%.2f us/file) bytes=%llu fnv=%016llx\n", files,
                static_cast<unsigned long long>(calls), ms, ms * 1000.0 / files, static_cast<unsigned long long>(bytes),
                static_cast<unsigned long long>(hash));
    fs::remove_all(root);
    return 0;
}
