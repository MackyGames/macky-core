# daisy study: what is useful for `macky-core` and MackyStore

daisy (nullmoth/daisy) converts Windows programs (32 and 64 bit), Linux programs, Java programs and old 32-bit Mac apps into native Mac apps. It rewrites the x86 code into C **once, ahead of time**, compiles it with clang for arm64 and links it against its own Mac version of the APIs the program expects. It is the reference project closest to our CPU design (lift to C/C++ + clang) and the only one that builds a complete `.app` on the user's Mac, which is exactly what MackyStore wants to do at install time.

## Source and limits

| Alias | What it is |
|---|---|
| `D` | `referentes/daisy/`, commit `ad7f83d` (2026-12-09). Read-only: nothing was compiled or run. We read `README.md`, `docs/ARM64.md`, `docs/CODEGEN.md`, `docs/MAC64.md` and the code through targeted searches. |

- **PolyForm Noncommercial 1.0.0 licence.** It allows study and use for non-commercial purposes. **No code is copied**: the usual rule for reference projects, and all the more so here if MackyStore ever charges money. Ideas and mechanisms do not carry that restriction; they are reimplemented from scratch.
- It does not use Metal 4: it compiles shaders for Metal 3 / `air64-apple-macos13` and `IRGPUFamilyMetal3` (`D/tools/build_shaderlib.py:2`, `D/tools/msc12/conv12.c:38`). Our base remains Metal 4.
- Its rule is **"ahead of time only"**: there is no interpreter and no translation while the game runs (`D/docs/CODEGEN.md` §Rules). We do have a fallback interpreter and that does not change (SecuROM, code decrypted at run time, unresolved indirect jumps).

## 1. CPU: x86 → arm64

| Topic | daisy | macky-core | Decision |
|---|---|---|---|
| Code discovery | Static: recursive descent, targets of validated relocations, jump tables, prologue search and Delphi class tables (`D/pe2mac/rewrite.py:292-493`) | Through coverage: what the game executed during play (`x86_lifter.cpp` `ProgramBuilder::Build`, `Executed(va)`) | **Adopt as a seed:** static ∪ coverage. The first launch of a new game would have much more native code without having to play. The interpreter stays. |
| Blocks and dispatch | One C function per basic block, `musttail` between blocks, original guest addresses and a hash table of blocks (`D/runtime/arm64/glue.c:196`) | One C++ function per guest function, with the registers in local variables | Do not redesign. Our model keeps the registers in processor registers; daisy's spills them at every edge. Its hash table could be used for indirect jumps only. |
| Flags | Lazy: `(op, result, a, b)` is stored and only the condition that is read is computed (`D/runtime/arm64/x86cpu.h:188`); clang fuses `cmp; jl` into a single comparison | Always computed (`cf/zf/sf/of` as bool; only parity is lazy) | **Measure first.** It may win in code with many `cmp`/`jcc`, but it touches the correctness of the whole lifter. |
| Memory ordering | TSO policy with `ldapr`/`stlr` and litmus tests (`D/docs/ARM64.md` §2) | Does not apply today: guest threads are fibers on a single host thread | Note it for when there are real threads. |
| SIMD and cpuid | SSE up to 4.2, AVX/AVX2/FMA/BMI; cpuid advertises only what the image uses | SSE/SSE2/MMX; no AVX | No urgency for the current 32-bit games. |
| Tests | Certifier: 2,063 instruction forms × 16 states, compared against Rosetta on registers, flags, xmm, 512 B of memory, x87 stack and jump direction, with forced failures it must detect (`D/tests/arm64/certify.py`) | `tools/x86_difftest*.cpp`: manual list, one instruction per case, interpreter only | **The most valuable item.** Generate forms × states and also run the lifter's code, not just the interpreter. |
| Packers, DRM and anti-cheat | Byte-based detection before converting: section names, entry-point bytes, entropy; UPX is unpacked and the rest is stopped by name (`D/pe2mac/packers.py:91`) | Reactive: `--image-snapshot`, `--lift-section` | **Our goal is different:** that the game runs with its protection, not rejecting it (candidate: `planetzoo2-mac`). From daisy we only take the byte-based identification, to know which protection an `.exe` carries and choose how to handle it. |
| Code generators (JIT) | Table: LuaJIT, CEF, V8, Mono… and what each one gets; executable memory is denied and the program uses its own fallback (`D/tools/codegen.py:185`) | No equivalent | Useful if a game ships LuaJIT or an embedded browser. |
| Recompiling only what changed | Per whole module (`D/tools/build.py:38-51`) | Per chunks of 250 functions with `.meta` and ABI (`macky_recomp`, `prepare.cpp`) | Ours is already finer-grained; nothing to take. |

## 2. Graphics and shaders

- **D3D9:** translates SM1–3 to MSL and builds a `.metallib` ahead of time with `vs_/ps_<hash>` functions. Fixed function with a hash of the state (`D/runtime/d3d9_ff.c`). Fog, alpha test and sRGB go in a driver constant buffer, so changing those states does not recompile shaders (`D/runtime/d3d9_shader.c:7-11`). **To verify:** which states force us today into another shader variant in `d3d9_shader_translator.cpp` / `shader_ir_msl.cpp`.
- **DirectDraw and OpenGL:** DDraw 1/2/4/7 in software on IOSurface; its own OpenGL layer shared between 32 and 64 bit (`D/runtime/gl32.m`, `D/w64/glcore.h`). We have no OpenGL. Note it for when a game asks for it.
- **D3D11:** its own DXBC → MSL translator (`D/pe2mac/dxbc.py`). Geometry shaders and tessellation are merged into a vertex shader (`D/tools/gsmerge.py`, `stagemerge.py`) or passed through MSC with `IRCompilerEnableGeometryAndTessellationEmulation`.
- **D3D12:** DXIL → MSC, with files `<type>_<shader hash>_<root signature hash>.metallib` (`D/w64/d3d12.h:1-4`). It is the same path as ours.
- **Record and rebuild:** a missing shader is recorded in a `learn/` folder and goes into the next conversion. There is also a helper inside the `.app` (`Contents/Helpers/conv12`) that converts live with a 30 s cap (`D/w64/d3d12.h:288-302`). If it does not come out, the draw is skipped with `MISSING SHADER`.
  - **Our `macky::prep` already goes further:** manifest, negative cache, compiler-crash guard, pruning, preparation screen, in-process `IRCompiler` and Metal 4 archives ([preparacion-y-cache.md](preparacion-y-cache.md)). daisy has no negative cache and no guard. The only thing we take is the time cap per live conversion, which we already have with `CompileGuard`.

## 3. Packaging: the `.app` with everything inside (for MackyStore)

Steps of `D/app/convert.sh` (930 lines):

1. **Input check.** Opens a zip, dmg or installer and finds the main `.exe`. Detects Steam, packers, DRM and anti-cheat, and runs YARA rules against malware; if anything matches, it stops.
2. **Copying the data.** The game files end up in `~/Library/Application Support/DAISY/Games/<title>`, not inside the `.app`. The app knows where they are because `Resources/daisy-root` stores that path.
3. **Recompilation and linking** with clang, with progress by phase.
4. **Helpers by API.** Only the shader converters that game uses go into `Contents/Helpers/`, plus `libmetalirconverter` in `Frameworks/`.
5. **App identity.** The icon and the name come from the `.exe` resources; the `Info.plist` carries `LSAppNapIsDisabled`.
6. **Installation.**
   - Writes entitlements with App Sandbox: write access only to its folder, network only if the game uses it and microphone only if it uses it.
   - Ad hoc signature.
   - Copies the quarantine attribute of the source file, so that Gatekeeper judges the app the same way as the original.
   - Moves the app to `/Applications`.
7. **Logs.** They end up in `~/Library/Logs/DAISY/<app>.log`.
8. **Reconverting keeps saves.** It runs `rsync --update` from the old `data/` to the new one, so no saves or settings are lost.

What we take for MackyStore:

- **The two-part design.** The `.app` is the executable plus the kit, and the game data lives in Application Support. It fits with `prepare.hpp`, which already recompiles at launch with `macky_recomp` inside the bundle.
- **What we are missing:** an installation step that writes the `Info.plist` (name and icon from the `.exe`), the entitlements, the ad hoc signature and the quarantine, and that keeps saves when reinstalling.
- **The sandbox is not enabled by default** until it is tested with the Steam bridge and the shared cache.
- **From the input check we take** the malware scan and the identification of the protection. Unlike daisy, finding a protection does not stop the installation: it says which path to use.

## 4. Old 32-bit Mac apps (m32 path)

- Rewrites the i386 Mach-O to arm64. Reimplements in 64 bit what macOS no longer ships: SDL 1.2, Objective-C with the "fragile" runtime, Carbon on HIToolbox, CoreGraphics and CoreFoundation (`D/m32/`, `D/tools/build_m32.py`).
- **It does not cover OpenGL, OpenAL or QuickTime**: QuickTime and Sound Manager answer with stubs (`D/m32/carbon.m:639-656`). It takes only the i386 part of universal binaries; **PowerPC is not covered**.
- **For the Aspyr ports (The Sims 2, AoM for Mac): it is not useful today without a lot of work**, because those games depend on OpenGL, OpenAL and QuickTime. The reusable idea is rebuilding the Objective-C and Carbon runtime. The big job would be OpenGL → Metal, and it does not bring that.

## 5. Audio, input and Steam

- **Audio:** DirectSound as a software mixer on Core Audio, same as ours. It also has XAudio2 and OpenAL, which we do not have.
- **Input:** DirectInput with keyboard and mouse only; XInput is separate.
- **Steam:** it answers `steamclient.dll` with the real Mac Steam. It generates the interface tables from those in Proton's public repo (`D/tools/gen_steam.py`), not by disassembling each game. **Check** whether we can generate the ones in `src/steam_bridge` from the same source (Proton is already in `referentes/`).

## 6. What to do, in order

1. **Instruction certifier against Rosetta** that also runs the lifter's code (L). It is what saves the most tokens in the long run: CPU bugs are found in `ctest` and not by playing.
2. **Static discovery as a seed for coverage** (M). More native code from the first launch. **Done (2026-12-09):** `macky_recomp` without `--coverage`; see `tools/README.md` and the board.
3. **MackyStore installation step:** `Info.plist`, icon, entitlements, signature, quarantine and keeping saves (M).
4. **Identify the protection of each `.exe`** (packer, DRM, anti-cheat) to choose how to make it run (S). The goal is to support them; the first candidate is `planetzoo2-mac`.
5. **Driver constants in D3D9:** verify which states create shader variants for us and move them into a buffer (S–M).
6. Measure lazy flags (M) and Steam tables generated from Proton (S).

For later: OpenGL, XAudio2, OpenAL and GS/tessellation merging in D3D11. Each one is taken on when a game asks for it. The m32 path stays on the board to review again in daisy: today it does not cover OpenGL, OpenAL or QuickTime, but they may eventually add them.
