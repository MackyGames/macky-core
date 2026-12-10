# nativeps5 study: what to take for the `macky-core` CPU

nativeps5 translates the x86-64 code of PS5 games ahead of time into a macOS arm64 program, with no JIT and no interpreter. It is the closest peer to what we do (x86-64 → ARM64 on Apple Silicon, Metal 4, games the user brings). This document is for making decisions: each point says what they do, what we do today, the gap, and what I would do. Priority: whatever unblocks *AoM Retold* (x64) and whatever speeds up *The Sims 2* (x86, 4.5–5.6 FPS today, [KANBAN.md](../KANBAN.md), "In progress").

The reference facts, with their exact source, are in the KB: `knowledge/nativeps5/cpu-translation-and-runtime.md` and `knowledge/nativeps5/game-data-gpu-and-components.md` (`kb search "tier-1"`, `kb search "tso"`). The global KB does not cover binary translation; everything comes from the source below and from the `macky-core` code.

## Source

| Alias | What it is |
|---|---|
| `NPS5` | `referentes/nativeps5/` (computerguy526/nativeps5, commit `1c99ed5`, GPL-2.0-only). Umbrella repo: docs, per-game profiles, scripts, Mesa patches. **The translator is not here**: it lives in the `nativeps5-recomp` component, which was not cloned. What I say about the translator comes from the umbrella repo's docs, which cite its files (`pkg/disasm/cfg.go`, `carry_liveness.go`, `pkg/lifter/arm64_lifter_tso.go`, `nps5_tier1.c`) |

Most useful files: `docs/reference/architecture.md` (sections 1–2), `docs/playbook.md` (rows 44, 45, 86, 87, 127–131, 145), `docs/learnings.md`, `CHANGELOG.md` (v1.4.1, v1.4.2, v1.1), `games/README.md`, `README.md`, `NOTICE`, `components.lock`.

## 0. Summary: the five recommendations, in order

1. **AoM: deliver exceptions to the guest in `X64HybridExecutor`** (current blocker at `0x143778d44`). nativeps5 does not solve it: it requires an already decrypted dump and does not document self-modifying code. It is our own work, but it is the only thing that unblocks AoM. Details in [§1.6](#16-exceptions-encrypted-and-self-modifying-code).
2. **Persistent lazy translation ("tier-1") instead of interpreting** what the static pass did not see, for Sims 2 and AoM. It is their core mechanism and matches our hybrid rule in [PLAN.md](../PLAN.md#2-híbrida-solo-si-la-estática-falla-y-no-hay-solución) word for word. Today the interpreter eats ~72 % of the Sims 2 main thread. [§1.2](#12-unseen-code-without-an-interpreter-tier-1).
3. **Sims 2: measure by buckets before optimizing the lifter.** In nativeps5 the game's code was 0.8–7.4 % of the CPU and 70 % was waits and `yield`. Our dylib halved the hand-offs to the interpreter without raising FPS: the bottleneck may not be in the translated CPU code. [§1.8](#18-where-the-cpu-goes).
4. **x86 lifter: flags as locals + flag liveness + move cold paths out.** Today every arithmetic instruction writes `cf/zf/sf/of/af/pf` into `X86State`, and clang cannot remove those writes because the game's memory may point at `s`. Guard every change with a differential test and a long game run. [§1.4](#14-flags-simd-and-code-quality).
5. **AoM: x64 memory as `host = guest + bias` and an x64 lifter seeded from `.pdata`.** `X64GuestMemory` looks up the segment on every access; an x64 lifter needs translating an address to be an addition. nativeps5 translated 681,043 functions in 427 s. [§1.5](#15-guesthost-memory).

Outside the five, but already decided for when there are real threads: **software TSO with a per-function relaxation list** ([§1.3](#13-memory-ordering-tso)).

---

## 1. CPU: x86-64 → arm64 translation

### 1.1 Code discovery and indirect jumps

**nativeps5.** Static control-flow graph over the whole ELF (`pkg/disasm/cfg.go`). Findings that were expensive to get:
- Jump tables whose base register is loaded by **the caller** (a *threaded* interpreter dispatcher with no `LEA` in its own CFG): they are resolved by recording the tail base and **re-decoding once the callers are known**. Discovery depends on order. That fix added 975 functions and removed a `FATAL unresolved jump` (playbook, row 86).
- Packed, unaligned functions: `-packed-layout` and a seed after every `UD2` (`NPS5_SEED_AFTER_UD2`). MMX or other rare forms only with `-allow-unsupported` in the game profile (CHANGELOG v1.4.1).

**macky-core today.** `X86StaticLifter::BuildCfg` (`include/macky/x86_lifter.hpp`) starts from coverage roots (`MACKY_COVERAGE`) and `extra_roots`. `macky_recomp` (`tools/macky_recomp.cpp`) only translates what the game **executed** (calls and `icall`s seen); since `93546de` also `switch` cases and vtable entries seen. An indirect `jmp` with no known target falls back to the interpreter (`X86BlockEnd::IndirectJump`). On x64 there is no lifter: `X64HybridExecutor` (`src/x64_recomp/x64_hybrid.cpp`) interprets everything.

**Gap and recommendation.** We are still tied to what was played. Take two things: (a) recover jump tables statically, with re-decoding after the callers are known, in `BuildCfg`; (b) the static list of functions per `.exe` SHA-256 already proposed in [nx2apple-estudio.md §2.4](nx2apple-estudio.md#24-brechas-y-recomendación), item 1. For AoM, `.pdata` gives 217,816 functions for free: it is the natural seed for the x64 lifter.

### 1.2 Unseen code without an interpreter (tier-1)

**nativeps5.** There is no interpreter. If a function the static pass did not see shows up at runtime, the program **launches the same offline translator**, compiles that function, saves it to disk ("tier-1") and continues. One miss compiled in 4.1 s. Every miss is recorded in `tier1_misses.jsonl` with a `detail` field. Lessons (playbook rows 86–87, CHANGELOG v1.4.2):
- If the translator is missing, the game dies (`translator_spawn_failed`). Now the build copies the translator into its output folder (`<out>/tier1_bin/`).
- The program stores absolute paths to the translator and its cache: moving the folder breaks the first miss (open problem).

**macky-core today.** Whatever is not translated is run by the `X86HybridExecutor` interpreter (`src/x86_recomp/x86_hybrid.cpp`), every time. To learn what is missing you have to play again with `MACKY_COVERAGE` and run `macky_recomp` by hand. `WriteStaticCacheIfDecrypted` (`x86_hybrid.cpp`, ~line 1307) saves the decrypted `.text`, but nothing re-translates it automatically. According to the KANBAN, after ~45 G steps thread 1001 spends ~72 % in `RunLoop` and ~22 % in `IsGuestRangeMapped`, both in the interpreter.

**Gap and recommendation (summary item 2).** Implement tier-1 without changing the production rule:
1. The interpreter counts entries into functions with no native code. Past a threshold, it queues the VA.
2. A background thread lifts that function with `X86StaticLifter`, compiles a small dylib (the chunks and `WriteIfChanged` from `macky_recomp` already exist), loads it with `dlopen` and registers its entries. Meanwhile, the interpreter keeps going.
3. Every miss goes to `tier1_misses.tsv` in the user's cache folder (VA, reason, hash of the bytes). The next `macky_recomp` merges it into the main dylib. That way the second session no longer interprets.
4. Paths relative to the cache folder, not absolute. The lifter lives inside the runtime (not an external binary that could be deleted).
5. For AoM, the key is the **hash of the decrypted bytes**, and the natural trigger is `NtFlushInstructionCache` (the anti-tamper calls it right before jumping into the decrypted code).

The interpreter stays as a safety net while compiling. Do not copy nativeps5's fatal behavior.

### 1.3 Memory ordering (TSO)

**nativeps5.** Accesses preserve TSO by default (`LDAPR`/`LDAPUR`/`STLUR`), unless the analysis proves the access is thread-private. They do not mention the chip's hardware TSO mode: they do it in software. It costs +18 % instructions and +9.7 % CPU. A faster version that treated the whole stack as private gave 13.6 million forbidden results in a *litmus test* (a test that looks for orderings impossible on x86); 91.5 % of stack accesses are in frames whose address escapes. `LOCK`/`XCHG`/`CMPXCHG` map to LSE atomics (`casal`, `ldaddal`, `swpal`, `caspal`). It can be relaxed per function with a reviewable file (`NPS5_TSO_RELAX_FILE`), empty by default, with physics always strict (playbook rows 44, 129, 130).

**macky-core today.** x86 uses **cooperative** threads on a single host thread (`x86_hybrid.hpp`, "Cooperative guest threading"); x64 has a single guest thread (`x64_hybrid.cpp`: "LOCK: one guest thread, already atomic"). No race is possible today. [PLAN.md](../PLAN.md#reglas-que-aplican-a-las-dos) says "barriers only where analysis shows shared access", and [nx2apple-estudio.md](nx2apple-estudio.md#24-brechas-y-recomendación) proposed `GuestSyncPoint`.

**Gap and recommendation.** Not urgent while we stay single-threaded. When we move to real threads (we will need them for performance), nativeps5's evidence contradicts "only where needed": the safe approach is **ordered by default and relaxed by proof**, not the other way around. I would choose their policy: ordered accesses except proven-private ones, a per-function relaxation list in the game profile, `LOCK` to LSE, and a *litmus test* in `tests/`. `GuestSyncPoint` works as a complement, not a replacement. Before that, check on macOS 26 whether the chip's TSO bit is available outside Rosetta (still open in PLAN).

### 1.4 Flags, SIMD and code quality

**nativeps5.**
- **Flag liveness** already included: `CALL` kills CF/OF/ZF/SF/PF/AF; `RET`/`UD2`/`HLT` leave no live flags; neither does a tail call (playbook row 128).
- **Vector lane liveness:** from 5.05 to 1.84 host instructions per x86 instruction in a microbenchmark, but it forgot the index register of a `gather` and the game crashed after 50–60 s. The rule they took from it: every translator change goes through a long game run.
- AVX2 and FMA (`VPERMD`, `VPGATHERQD`, `VFMADDSUB`). A differential *fuzzer* against Rosetta found `VPHMINPOSUW`, `VPERMILPD` and `VRCPSS` mistranslated. FEX-Emu oracle corpus on every change.
- Moving cold paths into another section (`-cold-outline`): −15.7 to −19.6 % of hot instructions.
- x87: not documented (PS5 compiles with SSE).

**macky-core today.** `X86State` (prelude of `src/x86_recomp/x86_lifter.cpp`) stores `cf, zf, sf, of, af, df` and `pf_byte` as fields of `s`; `alu_add/alu_sub/alu_logic` write them on every instruction. GPRs are already locals (`MACKY_LX_ENTER`, line ~1029) precisely because the game's memory may point at `s`; flags are not. x87 in `double`. Differential testing in `tools/x86_difftest.cpp` and `x86_difftest_fp.cpp`. On x64, SSE..SSE4.2 + AVX 128/256 in the interpreter.

**Gap and recommendation (item 4).** Move flags to locals inside each body (store into `s` only at the boundaries, like the GPRs) and compute only the live ones, with the `CALL`/`RET` rule above. It is the biggest cheap saving I see in the generated code. Then, cold paths out of the hot function. Guard every change with `x86_difftest` and a long Sims 2 session (their `gather` lesson). Exact x87 as an oracle stays as in [nx2apple-estudio.md](nx2apple-estudio.md#24-brechas-y-recomendación), item 3.

### 1.5 Guest/host memory

**nativeps5.** Identity mapping is impossible on macOS arm64: low bases fall into the 4 GiB `__PAGEZERO`, `0x2_0000_0000` is the dyld shared cache and `0x10_0000_0000` a GPU reservation. Rule: **host = guest + a constant bias (2^40)**, a single contiguous view. Translating is an addition, never a lookup, and null stays null. 16 KiB host pages versus 4 KiB guest pages: a trapped access is executed over an alias mapping (~3 µs, 86 instruction forms tested). macOS counts a page once per mapping: aliases inflate the *footprint* (architecture.md §2, memory.md).

**macky-core today.** x86 already does it: `GuestMemory` reserves a flat 4 GiB (`kSpan`) and lifted code uses `guest_mem + a` without checks. x64 does not: `X64GuestMemory` (`include/macky/x64_recomp/x64_hybrid.hpp`) is a list of segments, and every `Read`/`Write` looks up its own.

**Gap and recommendation (item 5).** Before the x64 lifter, replace `X64GuestMemory` with a large reservation with a constant bias (`host = guest + base`), nativeps5-style, with `PROT_NONE` where nothing is mapped and the fault turned into a guest exception (which item 1 requires). Watch the *footprint* if aliases are added.

### 1.6 Exceptions, encrypted and self-modifying code

**nativeps5.** It starts from a decrypted dump: it never sees encrypted code and does not document self-modifying code. On the host it does have a fault handler for the GPU's write watches, with protected alternate signal stacks (256 KiB per thread) so that a fault inside the handler does not overflow them (CHANGELOG v1.1). There is nothing about delivering exceptions to the game's code.

**macky-core today.** `X64HybridExecutor` sets up `KiUserExceptionDispatcher` and the `Wow64PrepareForException` pointer as on Windows, but **does not deliver exceptions to the guest** (`x64_hybrid.hpp`, lines ~222–234). AoM stops at `0x143778d44` with an invalid opcode right after `NtProtectVirtualMemory` + `NtFlushInstructionCache` ([aomretold-mac/AGENTS.md](../../aomretold-mac/AGENTS.md), "Open").

**Gap and recommendation (item 1).** Our own work, with no reference project here: on `#UD` (and later on memory faults), build `EXCEPTION_RECORD` + `CONTEXT` on the guest stack, call the `Wow64PrepareForException` hook if it is set, and then `RtlDispatchException` over `.pdata`. Confirm first by disassembling the hook at `0x143896b99`, as the AoM board already says. For our x86, the `verify_ranges` mechanism in `LiftOptions` (compare bytes on entry) already covers code that rewrites itself; for x64, tier-1 keyed by the hash of decrypted bytes (§1.2) is the equivalent.

### 1.7 Runtime: OS, threads, GPU, audio and input

| Area | nativeps5 | macky-core | What I would do |
|---|---|---|---|
| OS | HLE at the call boundary: ~1,300 exports (kernel, libc, pad, audio) from the AnyPS5 fork, compiled to arm64 and linked | Same in spirit: native shims (`win32_shims`, `x64_shims_crt.cpp`, `x86_shims_*`) | Nothing new. Their useful data point: slimming hot shims (malloc+free 13.4 → 6.8 ns, clock 16.1 → 2.9 ns). Review `HeapAlloc` and the virtual clock in Sims 2 against that yardstick |
| Threads | Real, named pthreads; threads that feed the GPU with real-time QoS (−6 % frame time); `_umtx_op` WAIT/WAKE | Cooperative on one thread (x86), one thread (x64) | When moving to real threads: name them, QoS per role, and *back-off* on `yield`s (see §1.8). Their "fast" TLS caused a *use-after-free*: do not reinvent TLS without tests |
| Memory | Constant bias, own memory limit (exit 86 at 37/48 of RAM) | Flat x86; segmented x64 | §1.5. The own limit is a good idea for AoM (36 GB of data) |
| GPU | AGC → Kyty or AnyPS5 → Vulkan → KosmicKrisp (Mesa) → Metal 4 | D3D9/D3D12 directly to Metal 4, a single layer | **Do not copy the Vulkan stack.** They accept it because Kyty already existed; our single-layer rule stands |
| Audio / input | Audio through the AnyPS5 libraries; controllers through SDL (DualSense with haptics) | `dsound`/`winmm`, `dinput8` over SDL | Nothing to change |

### 1.8 Where the CPU goes

**nativeps5.** In one ASTRO BOT level, the game's code was **7.4 %** of the process's CPU (another sample: 0.8 %), and **70 %** was kernel waits, wake-ups and `yield`. There were 60–95 thousand `scePthreadYield` calls per frame; a 50 µs *back-off* lowered CPU. Optimizing the game's code "cannot move the frame" (playbook rows 127, 145; learnings "Game-side CPU patches"). In 5,000-draw levels the bottleneck was a reader-writer *lock* plus two map lookups for every guest memory read in the graphics back end: from 87–146 µs to 9–12 µs per draw (frame-rate.md, "CPU-bound levels").

**macky-core today.** The KANBAN says the `93546de` dylib lowered the hand-offs to the interpreter from 42 M to 22 M without visibly improving FPS. `docs/medicion.md` defines the metrics but there is no breakdown by buckets.

**Recommendation (item 3).** Before more lifter work, one Sims 2 run in the neighborhood with Time Profiler and fixed buckets: interpreter, lifted code, shims, `x86_d3d9_bridge`, waits and `yield` in the cooperative scheduler, and GPU time. If waits or the D3D9 bridge dominate, item 4 waits. It is cheap and avoids what nativeps5 documents several times: optimizing what does not limit the frame.

---

## 2. Generic engine, per-game data and "preparing the game"

**nativeps5.**
- Everything for a game lives in `games/<title id>/`; the code reads the profile and never mentions a game. A `scripts/check.sh` accepts only the allowed files (games/README.md).
- `game.tsv` typed by `schema.tsv`. `patches.py` is **data only** (`ast.literal_eval`); it patches the **translated** binary, never the dump: function entry + offset + **checked** original word + new word, tied to the *build ID*; it re-signs.
- Replacements of game functions by address + sha256 in a per-title JSON; with a different build, `nps5 build` refuses.
- Pipeline lists with only positions and hashes, verified against the player's copy ("no 64-byte chunk of the game inside") and a committed `.verified`.
- Player flow: clone a repo → components pinned in `components.lock` (~40 min build) → `nps5 build` (translates and links; ~11 min for ASTRO BOT) → `nps5 cache prepare` (shaders: 16–18 min the first time) → `nps5 run`. The dump stays read-only; APFS compression optional.

**macky-core today.** Same rule (nothing from the game in git; the dylib comes from the user's `.exe`, `tools/macky_recomp.cpp`). `ImageCodeHash` ties a module to its `.exe`. Missing: a typed per-game data profile for the runtime, patches checked against the original word, and the seal on derived output.

**Recommendation.** It matches [nx2apple-estudio.md](nx2apple-estudio.md#24-brechas-y-recomendación), items 4 and 5; nativeps5 adds two details worth copying in design: **check the original word before patching** (never write blind) and a **profile folder validator** that rejects any unexpected file. For users: "prepare" must store relative paths (their moved-folder bug).

## 3. Measured performance (to calibrate expectations)

- Translation: 681,043 functions in 427 s (SAROS); ASTRO BOT 369 s. One tier-1 miss: 4.1 s.
- Software TSO: +18 % instructions, +9.7 % CPU.
- Gameplay: ASTRO BOT ~30 FPS on the map and 15–17 FPS in its heaviest level (M4 Pro, MetalFX from 720p), below the console; Unity ~88–115 FPS. No scene is limited by the translated code: the limits are the GPU, the back end's draw preparation, or memory (architecture.md §5).

Reading: a complete and safe AOT translation is viable and its cost does not dominate. What dominates for them is the graphics back end and synchronization; for us, today, the interpreter.

## 4. License and what not to copy

- **License:** GPL-2.0-only in the umbrella repo and in the three *forks*; only `kosmickrisp/` is MIT. `macky-core` is not GPL: **not a single line is copied** from the translator, the runtime or the scripts. Mechanisms are studied and cited (the `referentes/` rule in [AGENTS.md](../AGENTS.md)).
- AstroHybrid (`imnotsharingmyname/pcportastrobot`) has no license: do not even read it as a source of code.
- **Do not copy the design:** the AGC → Vulkan → KosmicKrisp → Metal stack (two hops); the fatal behavior without a translator (`translator_spawn_failed`); absolute paths in the translated program; the absolute "no interpreter" (we keep it as a net while tier-1 compiles).

## 5. External components (not cloned)

`components.lock` points to these repos. For Esteban to decide whether to add them to `tools/referentes.sh`:

| Repo | What it is | License | Add it? |
|---|---|---|---|
| https://github.com/computerguy526/nativeps5-recomp | x86-64 → arm64 translator, runtime and packager (tag `v1.4.5`, `696d0db`) | GPL-2.0 | **Yes, the most valuable**: that is where `cfg.go`, `carry_liveness.go`, `arm64_lifter_tso.go`, `nps5_tier1.c` and their docs `rewriter.md`, `threads.md` live |
| https://github.com/wie-project/PS4Recomp | Upstream of the above | GPL-2.0 | Optional, only if the fork is not enough |
| https://github.com/computerguy526/nativeps5-kyty | GPU back end (KytyPS5 + AstroHybrid) | GPL-2.0 | No: Vulkan stack |
| https://github.com/Jetsku/KytyPS5 | Kyty upstream | GPL-2.0 (original InoriRus code MIT) | No |
| https://github.com/computerguy526/nativeps5-anyps5 | PS5 system libraries and AGC driver for arm64 macOS | GPL-2.0 | No (PS5 HLE, not Windows) |
| https://github.com/boykopovar/AnyPS5 | AnyPS5 upstream | GPL-2.0 | No |
| https://gitlab.freedesktop.org/mesa/mesa | KosmicKrisp (Vulkan over Metal 4) | MIT | Only if some day we study Metal 4 from Vulkan |
| https://github.com/imnotsharingmyname/pcportastrobot | AstroHybrid | No license | No |
