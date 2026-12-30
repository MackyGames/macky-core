// kernel32 / kernelbase console family for PE32+ guests without a console (see the header).

#include "macky/x64_recomp/x64_shims_console.hpp"

#include <string_view>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kErrorInvalidHandle = 6;

constexpr const char* kConsoleExports[] = {"GetConsoleWindow", "GetConsoleMode", "SetConsoleMode", "GetConsoleCP",
                                           "GetConsoleOutputCP", "SetConsoleCP", "SetConsoleOutputCP",
                                           "GetConsoleScreenBufferInfo", "GetConsoleTitleA", "GetConsoleTitleW",
                                           "SetConsoleTitleA", "SetConsoleTitleW", "GetConsoleProcessList", "AttachConsole",
                                           "WriteConsoleA", "WriteConsoleW", "ReadConsoleA", "ReadConsoleW"};

uint64_t Teb(const X64CpuState& cpu) { return cpu.gs_base ? cpu.gs_base : X64HybridExecutor::kTebVa; }

// Failure of a call that needs a console the process does not have: `ret` (0 / FALSE) and ERROR_INVALID_HANDLE.
X64HybridExecutor::ImportHandler NoConsole() {
    return [](X64CpuState& cpu, X64HybridExecutor& e) {
        e.WriteU32(Teb(cpu) + kTebLastError, kErrorInvalidHandle);
        cpu.gpr[R::RAX] = 0;
        return true;
    };
}

} // namespace

void RegisterX64ConsoleShims(X64HybridExecutor& ex) {
    // HWND GetConsoleWindow(void): NULL, and the last error is left alone (it is not a failure).
    ex.RegisterImport("GetConsoleWindow", [](X64CpuState& cpu, X64HybridExecutor&) {
        cpu.gpr[R::RAX] = 0;
        return true;
    });
    for (const char* fn : kConsoleExports) {
        if (std::string_view(fn) == "GetConsoleWindow") continue;
        ex.RegisterImport(fn, NoConsole());
    }
}

void PublishX64ConsoleExports(X64HybridExecutor& ex) {
    for (const char* fn : kConsoleExports) {
        ex.AddLoaderExport("kernel32.dll", fn);
        ex.AddLoaderExport("kernelbase.dll", fn);
    }
}

} // namespace macky
