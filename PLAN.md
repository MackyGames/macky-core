# macky-core — Architecture Plan

Static library and framework in C++17 that implements the native runtime for Apple Silicon. It translates the games' x86/x64 code to ARM64, and Windows and DirectX calls directly to POSIX and Metal.

---

## 🎯 Goal
Provide a common, clean base so the game projects (NFSU2, Prince of Persia, Sims 2, Zoo Tycoon 2, Tarzan, AoM Retold) link against it without reinventing the compatibility layer in each repository.

Two design conditions:
1. **No Rosetta 2 and no Wine.** macOS 27 is the last version with full Rosetta 2, and what Apple leaves afterwards for old games is not documented. All of the game's code ends up in ARM64 on our own.
2. **Translation must not cost extra resources.** In old games there is hardware to spare. In new games, every millisecond per frame the translation layer spends takes fidelity away from the experience.

---

## 🧱 Core components

1. **`x86_recomp` (x86/x64 → ARM64 CPU translation):** see [CPU strategy](#-cpu-strategy).
2. **`win32_shims` (Operating system layer):**
   * **Files and VFS:** redirection of Windows paths (`C:\...`, `\` separators) to relative POSIX paths and case-insensitive APFS.
   * **Memory:** emulation of `VirtualAlloc` / `VirtualProtect` adapted to Apple Silicon's 16 KB page size.
   * **Input and Audio:** minimal `dinput8` and `dsound` shims redirected to SDL2 / CoreAudio.
   * **COM:** the minimum so the modules that need it (for example `xbox-bridge` with WebView2) can register without the core depending on them.
3. **`render_core` (native Metal: pure C++17 headers, Objective-C++/ARC implementation):**
   * Unified Metal backend that implements the `IDirect3DDevice9` interface, and later the D3D11 / D3D12 ones the analyzed games ask for.
   * See [Graphics strategy](#-graphics-strategy) and [Shaders](#-shaders-everything-is-translated-at-install-time).
4. **`d3d8to9` (DirectX 8 adapter):**
   * Direct integration of the proven code of `crosire/d3d8to9` (BSD-2-Clause license) for games that require Direct3D 8. It is a thin, single-layer adapter, acceptable because D3D8 only shows up in old games.
5. **`ddraw_metal` (DirectDraw / DirectX 6-7):**
   * Implementation of 2D surfaces, 16-bit palettes and rectangular blits into Metal textures.

---

## 🧠 CPU strategy

PC games are x86 / x64 and Apple Silicon does not run them. The priority order is fixed:

### 1. Static recompilation (always first)
The whole executable is translated to ARM64 **once, at install time**, and what runs is native code.
* Code is discovered from the entry points, the exports, the relocation tables, the exception tables (`.pdata` on x64) and the vtables, and recompiled function by function.
* The result is stored on the user's machine, never in the repo, because it comes from the game's executable.
* It is the performance reference: no translation while playing.

### 2. Hybrid (only if static fails and there is no solution)
Used only when, after investigating, there is code left that static recompilation cannot reach: indirect jumps that cannot be resolved, code generated at run time, or protections that decrypt themselves at startup.
* Everything discovered stays static. What is missing is translated the first time it runs, **saved to disk** and added to the static result. That way the second time it is no longer translated.
* The fallback translator can be based on FEX-Emu or Box64 (MIT license; it has to be confirmed before importing code).
* Each game that uses hybrid justifies it in its `docs/analisis.md`: what failed in the static approach, what was tried and why it could not be done.

### 3. Pure JIT: never
Translating everything while playing spends CPU and battery in every session, which is exactly what this project wants to avoid.

### Rules that apply to both
* **Wrapped libraries.** Only the game's own code is translated. When the game calls Windows, DirectX or the C runtime, it jumps straight to the native ARM64 implementation in `win32_shims` / `render_core`, without going through x86 code.
* **Memory ordering (TSO).** x86 guarantees a stricter memory ordering than ARM. Rosetta uses a chip mode for that; **it has to be confirmed whether macOS allows using it outside Rosetta.** If not, the translator inserts barriers only where the analysis shows memory shared between threads, never on every instruction. Single-threaded games do not need it.
* **x87 and SIMD.** x87 floating point (old games) and SSE/AVX (new games) are translated to NEON with the original's precision. If a result changes the game's physics or AI, it is a fidelity bug.

---

## 🎨 Graphics strategy

What we learned from [nxnative](https://github.com/seedds/nxnative), applied to DirectX:

1. **Straight to Metal, a single layer.** D3D9 → Metal, never D3D9 → Vulkan → MoltenVK → Metal. Each hop costs CPU on every frame.
2. **Record and replay.** The game's calls are recorded in our own format and converted to Metal when the frame is submitted, not call by call.
3. **State cached by hash.** Pipelines, depth states and samplers are looked up by hash. Metal is only touched when something changed.
4. **Zero copies.** Apple Silicon has unified memory: the game's buffers are the same `MTLBuffer`s the GPU reads, without copying.
5. **D3D12 before D3D11 when the game ships both.** D3D12 and Metal are explicit (heaps, *argument buffers*, bindless) and map almost one to one. D3D11 forces tracking implicit state and spends more CPU.
6. **The original's frame pacing.** The game's frame limit is respected, without busy waiting, and frames are presented at the display's rate (ProMotion included).

---

## 🧩 Shaders: everything is translated at install time

Like on the Steam Deck: at install time (or after an update of the game, the port or macOS) a **"Preparing shaders"** ("Preparando shaders") screen appears with progress, and afterwards there are no hitches during play.

### At install time
1. **All** shaders are extracted from the user's copy.
2. They are translated to Metal's intermediate format (`.metallib`): DXIL with Apple's Metal Shader Converter, and DXBC / D3D9 bytecode with our own translator (for example via SPIR-V, like nxnative).
3. The pipelines listed in the manifest are precompiled and stored in a local `MTLBinaryArchive`.

### While playing
* A pipeline that was not in the manifest is compiled in the background and noted in the user's manifest. The goal is for this not to happen.

### Community manifest
* Each game repo keeps `shaders/manifest.tsv`: **only hashes of shaders and pipeline states**, no code or game data.
* The player can send their local manifest (with a button or in a PR). It is merged with the repo's and the next player no longer gets that hitch.
* **Translated shaders and compiled pipeline files are never uploaded.** They come from the game's code (legal problem) and also depend on the GPU and the macOS version (they are no use to another Mac).

---

## 📏 How it is measured

Without measurement, everything above is a hypothesis.

### The bar: beat Sikarugir and CrossOver
A MackyGames port has to **run better and use less** than the same game on Sikarugir and on CrossOver, on the same Mac and with the same graphics settings. If it does not beat them, the port is not finished.

Why it is possible to win:
* **CPU.** Both tools run Wine. Wine is x86, so under Rosetta 2 the game **and** all its Windows DLLs get translated. With wrapped libraries, MackyGames only translates the game's code, and everything from Windows and DirectX runs natively on ARM64.
* **Graphics.** They go through DXVK + MoltenVK (D3D → Vulkan → Metal, two hops) or through Apple's D3DMetal, which is generic for every game. Here there is a single layer and it can be tuned to what each game does.
* **Shaders.** They compile during play (hitches). Here everything is translated at install time.
* **Future.** Both depend on Rosetta 2. When it ends, their x86 games are left without a CPU, and the MackyGames ones keep working.

Note: D3DMetal is Apple's and the GPU may perform very similarly. Where we win most is CPU, memory and hitches, so everything is measured, not only frames per second.

### Per-game budget
Each game defines a budget in its `AGENTS.md`, measured on the same Mac against Sikarugir and CrossOver (and, as a reference, against Windows on similar hardware):
* Frames per second, average and 1 % low.
* CPU time per frame spent by the translation layer.
* Resident memory.
* Hitches during play after "Preparing shaders": the goal is zero.
* Power draw and temperature over a fixed session (what the player notices in battery and fans).
* Startup time to the menu.

Each measurement records the Mac, the macOS version, the Sikarugir / CrossOver version and its graphics backend (DXVK or D3DMetal), so it can be repeated.

Tools: Instruments (Metal System Trace, Time Profiler) and Xcode's frame capture.

---

## 🚀 Implementation plan (MVP)

* **Step 1 (Metal device):** create a C++ test executable in Objective-C++ (pure C++17 headers, ARC implementation) with `clang++` that initializes a Metal device, opens a native window with SDL2/Cocoa and draws a triangle with basic MSL shaders.
* **Step 2 (Win32 and file shims):** implement `CreateFileA`, `ReadFile`, `CloseHandle` with POSIX path normalization and unit tests.
* **Step 3 (minimal static recompilation):** recompile to ARM64 our own x86 test `.exe` (no game), which calls the shims from Step 2 as wrapped libraries.
* **Step 4 (static library):** package everything as `libmacky_core.a` with clean headers in `include/` ready to be consumed by the game repositories.
* **Step 5 (shader pipeline):** install-time translation, "Preparing shaders" screen and manifest, tested first with the pilot game (`nfsu2-mac`).

---

## 🎮 Components requested by analyzed games
Filled in by step 4 of *New game* (root `AGENTS.md`). One row per component, with the game that requests it and its analysis.

| Component | Game | Analysis |
|---|---|---|
| `x86_recomp` (32-bit x86 + x87) | `sims2-mac` | [sims2-mac/docs/analisis.md](../sims2-mac/docs/analisis.md) |
| `render_core` (`d3d9.dll` / `IDirect3DDevice9` + `ID3DXFragmentLinker` / D3D9 bytecode) | `sims2-mac` | [sims2-mac/docs/analisis.md](../sims2-mac/docs/analisis.md) |
| `win32_shims` (`kernel32`, `user32`, `advapi32`, `shell32`, `gdi32`, `imm32`, `ole32`, `version`, `bcrypt`, `crypt32`, `ws2_32`, `iphlpapi`) | `sims2-mac` | [sims2-mac/docs/analisis.md](../sims2-mac/docs/analisis.md) |
| `win32_shims` Audio and Video (`dsound`, `winmm`, `avifil32`, `msvfw32`, `vp6vfw`) | `sims2-mac` | [sims2-mac/docs/analisis.md](../sims2-mac/docs/analisis.md) |
| `x86_recomp` x64 (PE32+ AMD64, VEX/AVX, `.pdata`/unwind, Windows Fibers, hybrid because of encrypted `.text`, direct NT syscalls + `KiUserExceptionDispatcher`/`Wow64PrepareForException`) | `aomretold-mac` | [aomretold-mac/docs/analisis.md](../aomretold-mac/docs/analisis.md) |
| `render_core` (`d3d12.dll` + `dxgi.dll` on Metal 4 + DXIL SM 6.2/6.5 pipeline → Metal Shader Converter) | `aomretold-mac` | [aomretold-mac/docs/analisis.md](../aomretold-mac/docs/analisis.md) |
| `steam_bridge` inside `macky-core` (`steam_api64.dll` 12 functions + Steam Input, and `steam_api.dll` for x86 games) | `aomretold-mac`, `sims2-mac` | [aomretold-mac/docs/analisis.md](../aomretold-mac/docs/analisis.md) |
| `win32_shims` x64 (`api-ms-win-core-*`, UCRT/MSVC/ConcRT, `advapi32` `CredEnumerateW` with a `prefix*` filter / `CredWriteW` / `CredDeleteW` / `CredFree`, `winhttp`, `wininet`, `mfplat`) | `aomretold-mac` | [aomretold-mac/docs/analisis.md](../aomretold-mac/docs/analisis.md) |
