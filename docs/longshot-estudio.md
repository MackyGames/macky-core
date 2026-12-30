# Longshot study: what is useful for preparation screens and for a translated x64 game

Read-only study of `referentes/Longshot/` (commit `d44ed8e`, 2026-12-26). It recompiles a console game (AArch64) on the player's PC from their own copy and runs it on Vulkan. Paths without a prefix are Longshot's; `ours:` paths are macky-core's. **[code]** = read in its source; **[docs]** = its documentation claims it and I did not check the code. Nothing was built or run.

**Licence:** GPL v3 (`LICENSE:1`), "or later", a fork of Hookshot with GPL parts from Eden/suyu (`README.md:110-122`) [docs for provenance]. We may study it and reimplement ideas. Copying code would put the GPL on what we distribute, so we copy none.

## 0. Summary

- **What is worth copying as design:** one plan for the whole preparation with named stages shown from the start, real counts beside the bar, no time estimate until there is evidence, a percent capped at 99 until done, Cancel that keeps the finished work, and a preparation failure that never blocks playing.
- **Its progress protocol** (versioned JSON Lines) is a good model: a stage, its own fraction, real counts, stable error codes, warnings apart from errors.
- **AoM today shows nothing** while it prepares: the window is created only when the game asks for one (`ours: tests/test_x64_hybrid.cpp:5717-5723`) and `boot_screen` is used only for the Dock icon (`:5865`).
- **The pieces exist in part:** `boot_screen`, `macky_recomp --progress` (x64 too), a real initializer count, a pipeline count without a callback. The preparation driver is x86-only.
- **The largest gap is not a screen:** on a user's Mac the AoM module needs a snapshot of decrypted code taken from an earlier run (`ours: tests/test_x64_hybrid.cpp:6112-6121`), and nothing does that automatically.
- **Performance:** the best candidate to measure is profile-guided optimisation and code layout of our translated module, which we do not do (`ours: tools/macky_recomp.cpp:196`).

## 1. What it is

- A Rust builder that reads the player's game file, lifts the AArch64 code to LLVM IR and compiles it with clang, then prepares shaders; a C host that replaces the console's OS at the SDK boundary; a Vulkan 1.3 renderer that replays the game's command stream. Windows and Linux on x86-64 (`README.md:28-57`; `docs/dev/reference/architecture.md:20-60`) [docs].
- The release ships no game code or files (`README.md:37-40`). Needs: the supported game version, Vulkan 1.3 with 6 GB VRAM, 12 GB RAM, 10 GB free (`README.md:54-57`) [docs].
- **The launcher's source is not in the repo.** It is described by `docs/user/`, `recomplauncher.json` (the launcher manifest), the builder's events and the builder's own Slint windows (`builder/crates/ui/`).

## 2. Preparation states

### 2.1 State machine

| State | Trigger | What the user sees | What they can do | Source |
|---|---|---|---|---|
| Welcome / install | first launcher open | Install or run portable, create profile | choose | `docs/user/getting-started.md` [docs] |
| Pick game file | no file yet | "Your copy of the game.", found copies, Search again, Choose file / folder, "No copies found." | pick | `builder/crates/ui/ui/windows.slint:545-620`, `:1087-1180` [code] |
| Check file and machine | a file chosen | "Checking your copy…", "Check failed" or "Checked when the build starts"; panel "Your build": version, disk space (green or warning), file, folder | change file, cancel | `windows.slint:566`, `:1154-1169` [code] |
| Unsupported version | build id mismatch | "This version isn't supported" | pick another | `recomplauncher.json:5-42`, `docs/user/common-issues.md` [docs] |
| Optional modules | before building | module cards; a licence dialog "Accept and enable" / "Disable" | accept or not | `windows.slint:1117`, `:1265`; `recomplauncher.json:605-641` [code] |
| Building | Build Longshot | "Building <version>", 5 stage rings, big percent or "…", "Estimating time remaining…", stage list, "You can keep using your PC…" | Cancel build | `windows.slint:819-881` [code] |
| Updating (rebuild at play) | something changed | small window "Updating Longshot", percent, bar, step | Cancel | `windows.slint:895-970`, `:922` [code] |
| Preparing shaders | last build stage, or first start after an update | "STEP 1 OF 2", title, "N / M shaders", time left, "This happens once after an update. Closing the window keeps what is done." | close | `gpu/vk/vk_progress.h:173-177`, `:335-351` [code] |
| Ready | build done | "✓ Built and installed", "Your game is ready." | Play | `windows.slint:819` [code] |
| Starting | Play | game window appears on its first frame (`game_ready`) | — | `docs/dev/reference/build-events.md:67-69` [docs] |
| Update available | launcher start | a new version is offered | Update; choose channel (Stable, Nightly, older, branch, PR) | `docs/user/updates-and-saves.md:11-45` [docs] |
| Failed | any stage | an `error` code and text; Open logs; "Send report" after "Preview report" | retry, report | `build-events.md:119-145`; `docs/user/privacy.md` [docs] |
| Cancelled | Cancel / close | process ends like Ctrl-C (exit 130) | start again, reuses work | `builder/crates/ui/src/lib.rs:255-257` [code] |
| Already running | second launch | exit 123 | — | `recomplauncher.json:644-648` |
| Crashed | game dies | crash window: what happened, what was turned off, Report automatically / manually, Open log folder, Save diagnostics | choose; nothing sent unless asked | `docs/dev/reference/crash-window.md:22-60` [docs] |

Stages: `tools`, `read`, `lift`, `compile`, `finish`, `shaders` (`build-events.md:91`). Shown names: "Read your game files", "Translate the game to PC code", "Compile", "Put the game together", "Prepare the shaders" (`builder/crates/longshot-builder/src/progress.rs:25-29`) [code].

### 2.2 Progress data, ETA, cancel, resume, failures

- **Events** (`--output json`): one JSON object per line with a version: `stage`, `progress{stage,fraction,overall}`, `build_plan{stages,eta_deferred,shaders_cached}`, `build_progress{fraction,seconds}`, `startup_progress{stage,permille,seconds}`, `check`, `warning`, `error{code,text}`, `done`, and more (`build-events.md:57-90`) [docs].
- **Weights:** overall 0-0.15 read, to 0.26 lift, to 0.87 compile, to 1 finish. Shaders keep `overall` at 1 and have their own fraction (`build-events.md:101-105`) [docs].
- **Build ETA:** local build history, then object-cache checks and the compiler's live estimate (`build-events.md:97-98`); shown only after 10 s and with evidence; `seconds` 0 means unavailable (`:64`; `progress.rs:32-34`, `:160` [code]). The fraction does not go back when the estimate grows.
- **Shader ETA** [code]: rate over a 15 s window, nothing before 3 s and 1/20 done, smoothed over about 8 s (`gpu/vk/vk_progress.h:24-62`); "a few seconds left", "about N s", "about N min" (`:118-120`); percent capped at 99 (`:156-168`). Work is weighted (a compute program counts as 15 graphics ones) so the bar does not stall, while the text counts real programs (`:258-264`). The first second shows only the wordmark (`:335`).
- **Cancel:** exits at once; child compilers die with the builder (`docs/dev/reference/builder.md:617`) [docs].
- **Resume and power cut:** content-keyed caches per stage. Output is copied as `.new` and swapped with `.old` kept; the next build restores a missing file from `.old` and removes leftovers (`builder.md:92`, `:163-164`) [docs].
- **Before building:** one-build lock, keeps the PC awake, warns about a hard drive or little disk (`builder.md:70-73`) [docs]. Compile jobs pass a memory gate: a job starts only if free memory minus running growth keeps its need plus 1.5 GB (`builder/crates/build-core/src/memory.rs:1-19`) [code].
- **Failure messages:** stable codes (`disk_full`, `drive_error`, `compile_failed`, `link_failed`, `tools_damaged`, `game_folder_busy`…), warnings separate, exit 0/1/2 (`build-events.md:119-145`) [docs].

### 2.3 Shaders and pipelines

- **Blocking, before play:** the build runs the game with `--prepare-shaders`: programs, then predicted pipelines (only with "all"), then pipelines noted earlier, then the driver cache is written (`docs/dev/reference/shader-preparation.md:51-55`) [docs]. A failure never fails the build; the game prepares at first start (`:57-58`).
- **Driver cache lost:** the first start samples 48 noted pipelines and rebuilds all if more than half are gone (`:37-40`).
- **Driver crash or hang:** a journal around each driver call, a supervisor that restarts and skips the culprit (240 s per entry, 8 culprits, 20 starts), remembered per driver version (`:148-256`).
- **Shipped lists:** releases carry pipeline state lists (hashes and state) from an automated tour of the game (`docs/dev/reference/pipeline-states.md:11-35`) [docs].
- **In game:** draws that may be skipped get a time budget for a quick pipeline build (8 ms suggested; off unless set) instead of freezing (`gpu/vk/quick_pipe.h:1-40`) [code].

## 3. Ours against it

| State | Longshot | macky-core today | Gap |
|---|---|---|---|
| Game file missing | picker with search | AoM app: one alert (`ours: ../aomretold-mac/tools/make_app.py:25-27`) | no choose, no retry |
| Missing build tools | ships its own | x86 screen: explain, I to install, Space to play, rechecks every 2 s (`ours: src/game_host/prepare_screen.cpp:102-134`) | not wired for x64 |
| Translating | 5 named stages | x86 screen: one status line, detail, bar (`:145-149`) | no stage list; x64 not driven (`ours: src/prepare/prepare.cpp:481`, `:501` use the x86 lifter) |
| ETA | after evidence | minutes, or "first time" text (`prepare_screen.cpp:147`; `include/macky/prepare.hpp:142`) | keep the same rule |
| Cancel | button, keeps work | close cancels (SIGTERM group, `prepare.hpp:174`); Space = play now | no visible button |
| Failed | code, logs, report | message for 2.5 s, then interpreter (`prepare_screen.cpp:171-178`) | no "open log", no retry; for AoM the interpreter is not a playable fallback |
| Pipelines | own screen, counts | window title "Pipelines n of N" (`prepare_screen.cpp:185`); D3D12 synchronous and silent (`ours: src/x64_recomp/x64_d3d12_bridge.cpp:3847`) | callback and screen |
| Compile crash memory | journal + supervisor | `CompileGuard` + negative cache (`ours: docs/preparacion-y-cache.md:80-89`) | comparable |
| Screen flicker rule | wordmark first second | only after 0.5 s and ≥ 0.3 s left (`preparacion-y-cache.md:71`) | comparable |
| Screen primitives | Slint window with stage rings | `boot_screen` State: status, detail, progress, pulse (`ours: include/macky/boot_screen.hpp:76-81`) | no stage list, buttons or indeterminate bar |
| Update / rebuild | "Updating" window | stale ABI is an error string (`ours: src/x64_recomp/x64_native.cpp:218-219`); DLLs run interpreted with a log line (`x64_guest_modules.cpp:202`) | silent to the user |
| Crash | crash window | log file only (`make_app.py:35`) | none |

Copy we already have: `ours: locale/en.strings:76-88` (`macky.prepare.*`), in every locale.

## 4. Proposed states for AoM

Rule: a bar only when there is a real `done / total`; otherwise a moving indicator plus elapsed time. No invented percentage. All stages of this launch are listed from the start, with ✓ ● ○.

| # | State | User sees | Actions | Signal today | Missing |
|---|---|---|---|---|---|
| A0 | Game not found | what is missing, which disk | Retry, Choose folder, Quit | alert, `make_app.py:25-27` | chooser, retry |
| A1 | Checking your copy | indeterminate | Quit | module loads or ABI differs, `ours: x64_native.cpp:190-224`; DLL match by SHA-256, `x64_guest_modules.cpp:187-202` | a result object instead of log lines; disk space check |
| A2 | Needs Apple's tools | existing text | Install, Quit | x86 flow, `prepare_screen.cpp:102-134` | x64 plan in `Preparer` |
| A3 | First start: learning the game | indeterminate, "happens once" | Quit | snapshot written only on request, `test_x64_hybrid.cpp:6112-6121` | automatic capture and a "complete enough" signal; restart |
| A4 | Translating the game's libraries | "2 of 4" + bar | Cancel | `macky_recomp --progress`, `ours: tools/macky_recomp.cpp:401-403`, `:238` | a driver that runs it per DLL |
| A5 | Translating the game | Analyzing (indeterminate) → "Native code n of N" → Linking; ETA once known | Cancel | same; x64 analyze is only 0/1 → 1/1 (`:404`, `:335`); weights 8/87/5 (`prepare.hpp:148`) | x64 wiring in `Preparer`; weights measured for AoM; memory gate |
| A6 | Starting the game | "Starting: n of 7112 steps", elapsed | Quit | `initterm_done/total`, `ours: include/macky/x64_recomp/x64_shims_crt.hpp:19-20` | live thread-safe read. The count is real but steps are very uneven: show it as a count, not as time |
| A7 | Preparing graphics | "Pipelines n of N" | Skip (compile in play) | list and counters, `ours: src/render_core/frontends/d3d12/d3d12_pso_list.cpp:350` | `on_progress` callback; skip flag |
| A8 | Waiting for first picture | indeterminate | Quit | first `Present`, `ours: x64_d3d12_bridge.cpp:1629` | a hook the host can read (the log line needs a trace switch, `:1637`) |
| A9 | Playing | the game; the screen goes away with a short fade | — | A8 | — |
| E1 | Failed | one plain sentence, the step, a code | Retry, Open log, Quit | `Progress.error`, `prepare.hpp:144` | codes; crash and early-exit handling |
| E2 | Not enough space | needed and free | Retry, Quit | none | check |
| E3 | Updated, rebuilding | "The game or the app changed" then A4/A5 | Cancel | `prepare::Reason` (`prepare.hpp:86-`) | x64 keys |

Notes:
- The screen needs its own host window before `RunFromEntry` (`ours: tests/test_x64_hybrid.cpp:5921-5925`), handed to the game or closed at A8. The main thread already serves SDL while the guest runs on another, so it can draw.
- Module builds took up to 29 min and 1.62 GB for an early snapshot module on an M4 Pro (`ours: docs/x64-aot.md:91`); time today must be measured. A3 to A5 is a one-time flow and needs "you can keep using your Mac", keep-awake and resume (our build already reuses unchanged chunks, `macky_recomp.cpp:170-178`).
- A3 (run once, capture, build, restart) is a product decision: that first run is interpreted and slow. It needs an owner before the screen is designed.
- Fidelity: these screens are ours and end before the game draws; the game's own splash and loading stay as they are.
- **Applied (2026-12-26):** A6 to A9 for Age of Mythology: Retold, in its test host, and the whole start of The Sims 2, on one bar (`macky::progress`, [preparacion-y-cache.md](preparacion-y-cache.md#one-bar-for-the-whole-start-mackyprogress)). A3 to A5 (building the x64 module on the player's Mac) and E1 to E3 are still pending.

## 5. Technical notes

### 5.1 Recompilation

- Decode to a typed instruction, build a typed mid IR (registers are SSA values, flags are values), emit LLVM IR piped to clang (`builder.md:13-25`, `:365-395`; `architecture.md:116`) [docs].
- Guest memory orders map to LLVM's, volatile for guest accesses (`builder/crates/llvm/src/lib.rs:899-902`, `:2038-2063`) [code]. ARM-on-x86 gets order for free; our x64-on-ARM does not.
- Indirect calls: a function table and per-site caches (`builder.md:552`, `:480`); jump tables and discovery in a `cfg` stage with further rounds for missed targets (`:285`, `:524-525`) [docs].
- Unmarked-register and dead-state passes shrink the code; big functions are split; units are cut by compile cost, hot and cold apart (`builder.md:397-500`) [docs].
- **Guest profile** (PGO of the translated game): counts per function, block and branch keyed by entry and code hash, so changed code takes none; hottest (95 % of counts, ≤ 4,000) at `-O2`, never-run at `-O1`, branch weights; only addresses, hashes and counts are committed (`assets/profiles/README.md`; `builder.md:799-830`) [docs].
- Link order by profile with lld's hfsort (`builder.md:619-622`); renderer with PGO, ThinLTO on Linux (`:576`) [docs].
- Tests: a small synthetic game built end to end (`builder.md:921-923`) [docs].

### 5.2 Runtime and GPU

- Waits spin before sleeping: 20 µs on the two frame-critical threads, 5 µs on the rest (`host/hos_thread.c`, `:1151-1165`); its comment reports −3.3 % CPU per frame at equal fps [code; numbers are its claim].
- Short sleeps yield or use a timer by core count, with a cap on how many threads may poll at once (`:1661-1690`) [code].
- Threads: game → render → recorder (makes the API calls) → presenter, plus a helper that prepares pipeline and descriptors up to 510 draws ahead (`docs/dev/reference/threads.md:22-25`) [docs]. Parallel recording of segments was removed: it lost 3-35 % (`:53-59`). Short sleeps let the CPU clock drop on one PC (`:43-48`).
- One present ahead; present pacing on the game's clock; acquire ahead (`architecture.md:314-316`; `gpu/vk/present_pace.h`; `threads.md:260-283`).
- Upscalers DLSS, FSR 3.1/4, XeSS, SGSR2 (`docs/dev/reference/upscalers.md:35-38`); GPU timestamps feed the game's own dynamic resolution (`architecture.md:613-617`) [docs].
- Its own warning: the CPU saturates first and extra helper threads have lowered fps (`architecture.md:623-625`).

### 5.3 Performance method, distribution

- Built-in benchmark over fixed places; a profile mode with a sampler and a per-frame wait breakdown; A/B inside one run (`docs/user/performance-report.md`; `docs/dev/reference/profiling.md`) [docs]. Its figures are on x86 PCs and say nothing about ours.
- Signed `SHA256SUMS`, delta updates, channels (`docs/dev/reference/releases.md:25-36`, `:493-520`); `verify --repair` against a per-file hash record (`build.md:88-102`); opt-in reports with user names removed (`docs/user/privacy.md`); mods patch the image before lifting (`builder.md:508-541`) [docs].

## 6. Mechanisms, ordered by value for 60 fps on an M4 Pro

Already done or ruled out here (`ours: docs/hilos-invitados-estudio.md` §12.2b-f) is not repeated.

| Mechanism | Longshot | Ours | Adopt | Expected effect | Effort |
|---|---|---|---|---|---|
| PGO of translated code + hot/cold units | `builder.md:799-830` | none; flat `-O2` (`tools/macky_recomp.cpp:196`) | measure | fewer instructions per frame | M |
| Link order by profile | `builder.md:619-622` | objects in chunk order (`macky_recomp.cpp:255`) | measure | fewer i-cache / TLB misses in a 1.94 GB module | S |
| Bounded spin and capped pollers in waits and short sleeps | `host/hos_thread.c` as above | sleeps block in the executor (`src/x64_recomp/x64_shims_crt.cpp:5124-5136`), `sched_yield` in locks (`x64_concurrent.cpp:184`, `:271`) | measure | CPU per frame, wake latency, heat | M |
| Separate recording thread | `threads.md:22-25` | recording is inline on the guest's thread, outside the lock (§12.2f) | measure | unloads the busiest thread | L |
| Frame pacing / cap with one present ahead | `present_pace.h`, `architecture.md:316` | `presentAfterMinimumDuration` (`src/render_core/metal_backend.mm:2002`) | measure | less power when hot, even frames | S |
| Per-thread pipeline and binding caches | `gpu/vk/pipe_fast.h:1-30` | executor and bridge are 28 % of CPU (§12) | measure | CPU per draw | M |
| GPU-time-driven resolution | `architecture.md:613-617` | only if the game offers it | measure | holds fps when hot | S |
| Draw-ahead helper | `threads.md:24` | none | no, for now | CPU is already short | L |
| Parallel command recording | removed, `threads.md:53-59` | none | no | it lost | — |
| Memory gate for compile jobs | `memory.rs:1-19` | job count only (`macky_recomp.cpp:200`) | yes | safe build on small Macs | S |
| Shipped pipeline lists + tour | `pipeline-states.md` | local list only | yes, later | fewer first-time hitches | M |
| Stable error codes and event protocol | `build-events.md` | one text line (`prepare.hpp:144`, `:147`) | yes | testable screen, clear failures | S |
| Driver-cache sample check | `shader-preparation.md:37-40` | archive keyed by translator identity | measure | no surprise hitches after an OS update | S |
| Keep code pages resident | `host/code_warm.c` (Linux) | none; 7.5 GB peak | measure | fewer pauses under memory pressure | S |

## 7. Five things to do first

1. **Profile the translated module and build it with the profile** (hot/cold split, branch weights). It attacks the 57 % of CPU time in translated code and the instruction gap with NotProton (§12.2f). Start with clang's PGO on a skirmish; measure instructions per frame.
2. **Order the module's functions by that profile** at link time. Cheap once the profile exists; measure separately from 1.
3. **Measure how guest threads sleep and wait** (wake-ups per second, CPU spent polling, P/E placement), then try a bounded spin and a cap on pollers. Spinning costs power, so judge it on a hot Mac.
4. **Measure the busiest guest thread's time inside D3D12/Metal calls.** If it is large, try a recording thread; if not, drop the idea. Longshot's parallel attempts lost.
5. **Try a frame cap with the game's own settings** on a hot Mac and compare sustained fps and watts. It does not raise the cold rate, which is GPU-bound at 58-60.

Not verified here: the launcher itself, DLSS/FSR internals, the audio runtime, `vk_startup.cpp` drawing, pipeline cache internals (`vk_progcache.cpp`), and every performance figure of theirs.
