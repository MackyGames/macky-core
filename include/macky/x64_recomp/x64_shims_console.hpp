#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

namespace macky {

/**
 * kernel32 / kernelbase console family for PE32+ guests, for what the guest is: a GUI-subsystem process started without a
 * console (no AllocConsole, no parent console to attach to). Registered by RegisterX64CrtAndKernelBaseShims.
 *
 * Covered: GetConsoleWindow (NULL, no error: the documented answer when the process has no console), GetConsoleMode,
 * SetConsoleMode, GetConsoleCP, GetConsoleOutputCP, SetConsoleCP, SetConsoleOutputCP, GetConsoleScreenBufferInfo,
 * GetConsoleTitleA/W, SetConsoleTitleA/W, GetConsoleProcessList and AttachConsole. Everything that needs a console fails the
 * way the console server does when the process has no connection to one: FALSE / 0 with ERROR_INVALID_HANDLE (6) (GetConsoleMode
 * on any handle, since no handle is a console handle). GetConsoleProcessList gives 0 and an untouched buffer (no console, no
 * attached processes). AttachConsole(ATTACH_PARENT_PROCESS or a pid) has no console to attach to: FALSE, ERROR_INVALID_HANDLE.
 * Not modelled: AllocConsole / FreeConsole (a console that really opens a window is outside what this runtime shows).
 *
 * AoMRT_s.exe's anti-tamper resolves GetConsoleWindow by name hash (FNV-1a 0xb7e62d30110fc1b0, wrapper 0x1438c4ed0, called
 * from 0x1437ec9c7) and tail-jumps to it: a miss is cached as 0 and the jump goes to rip 0. The names are published to the
 * loader's export tables by PublishX64ConsoleExports, called at the first EnumDisplayMonitors (like SetConsoleCtrlHandler),
 * not at registration, so the startup export tables the game walks do not change.
 */
void RegisterX64ConsoleShims(X64HybridExecutor& ex);

// Exports the console family from kernel32.dll and kernelbase.dll (idempotent).
void PublishX64ConsoleExports(X64HybridExecutor& ex);

} // namespace macky
