---
summary: nativeps5 (PS5 x86-64 to arm64 macOS, ahead of time) on CPU translation and its runtime: static discovery, jump tables, the tier-1 lazy translator instead of an interpreter, flags and vector liveness, AVX, memory ordering (TSO) lowering, guest/host memory bias, fault emulation, HLE of system libraries, threads, differential testing
tier: advisory
last_verified: 2026-12-01
review_by: 2027-06-01
sources:
  - publisher: nativeps5 (docs/reference/architecture.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md
  - publisher: nativeps5 (docs/playbook.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md
  - publisher: nativeps5 (docs/learnings.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/learnings.md
  - publisher: nativeps5 (CHANGELOG.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/CHANGELOG.md
  - publisher: nativeps5 (README.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md
  - publisher: nativeps5 (docs/reference/frame-rate.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/frame-rate.md
---

# CPU translation and runtime in nativeps5

> Facts only, from the umbrella repository at commit 1c99ed5 (GPL-2.0-only). The translator itself
> lives in the component nativeps5-recomp (a fork of PS4Recomp), which was not cloned: file names
> inside it (pkg/disasm, pkg/lifter, nps5_tier1.c) are quoted from the umbrella docs. What
> macky-core should do with this is in `docs/nativeps5-estudio.md`.

## Translation model and the tier-1 lazy translator
<!-- tags: topic=binary-translation; platform=macos; concern=performance,compatibility; keywords=aot, ahead of time, static recompilation, no jit, no interpreter, tier-1, lazy translation, translation miss, translator_spawn_failed, unresolved indirect jump, recompilación estática, traducción perezosa, sin intérprete -->
- The game's x86-64 code is translated once before the run into a native arm64 program; there is no interpreter and no JIT, and the project rules forbid growing one. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#1-static-recompilation-ps5recomp]
- A function the static analysis missed is translated on first use by the same offline translator, spawned from the running program, and the result is cached on disk (the "tier-1" path). [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#1-static-recompilation-ps5recomp]
- A tier-1 miss compiled in 4.1 s in a gameplay run; misses are logged with a `detail` field in `tier1_misses.jsonl`, the first thing to read when a miss fails. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- When the translator cannot be spawned the game ends with `Unresolved indirect jump` / `translator_spawn_failed`; the build now copies the translator into `<out>/tier1_bin/` so a cleaned scratch folder cannot break it. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- The translated program stores absolute paths of its lazy translator, lifter manifest, address map and tier-1 cache, so moving the folders after `nps5 build` breaks the first miss (open known issue). [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/CHANGELOG.md]
- A translated binary is tied to the translator version and to the game build; patches addressed by host address need a per-binary shift. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#1-static-recompilation-ps5recomp]
- The input is a decrypted dump the player provides, so the translator never sees encrypted or runtime-decrypted code; the docs describe no self-modifying-code handling. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#requirements]

## Static discovery and indirect jumps
<!-- tags: topic=binary-translation,reverse-engineering; platform=macos; concern=compatibility; keywords=cfg, control flow graph, jump table, switch table, indirect jump, threaded dispatch, packed layout, ud2 seeding, function discovery, tabla de saltos, descubrimiento de funciones -->
- A jump table whose base register is set by a caller (a threaded-interpreter dispatch block with no LEA of the base in its own CFG) is found at translate time by noting the tail base and re-decoding after the callers are known. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- Static discovery is order sensitive: that fix added 975 functions, 50k instructions and 128 handlers, and turned a FATAL unresolved jump at 113.9 s into a clean 150 s run. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- Titles whose functions are packed without alignment translate with `-packed-layout` and a seed after each UD2 (`NPS5_SEED_AFTER_UD2`); unsupported forms such as MMX pass with `-allow-unsupported` in that title's profile. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/CHANGELOG.md]
- One Unreal Engine 5.5 title translated to 681,043 functions with 2,411 imports, 146 linked modules and 53 unresolved; `nps5 build` took 369 s for ASTRO BOT and 427 s for that title. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/CHANGELOG.md]

## Code generation: flags, vectors, cold paths
<!-- tags: topic=binary-translation; platform=macos; concern=performance,quality; keywords=flags liveness, eflags, carry liveness, vector liveness, avx2, vpgatherqd, fma, vfmaddsub, cold outlining, object emission, chunks, incremental retranslation, liveness de flags, banderas -->
- Flag liveness is already in the translator: CALL kills CF/OF/ZF/SF/PF/AF, RET/UD2/HLT have an empty live-out, and flags are dead across tail calls (`disasm/carry_liveness.go`). [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- Vector lane liveness cut host instructions from 5.05 to 1.84 per x86 instruction in a microbenchmark, but missed a gather's index register and crashed a cutscene 50-60 s in; translator changes are gated on a long title run. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/learnings.md#2-what-did-not-work]
- AVX2 and FMA forms (VPERMD, VPGATHERQD, VFMADDSUB/VFMSUBADD) are lowered; a differential fuzzer of lifted instructions against Rosetta found wrong VPHMINPOSUW, VPERMILPD and VRCPSS lowerings. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/CHANGELOG.md]
- A FEX-Emu oracle corpus (built with nasm) and title regression gates run on every translator flag change. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- Cold-section outlining (`-cold-outline`, on by default) cut hot host instructions 15.7-19.6 % for +4 % text, with no measurable time change. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- The translator emits object files in about 2,016 chunk sections, with `_fnj_` alternate entries inside function bodies; an incremental retranslation rebuilds only the chunks whose analysis changed. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]

## Memory ordering (x86 TSO on arm64)
<!-- tags: topic=binary-translation; platform=macos; concern=quality,performance; keywords=tso, total store order, memory ordering, ldapr, ldapur, stlur, casal, ldaddal, lse atomics, litmus test, thread-private, relax list, orden de memoria, barreras -->
- The translator emits TSO-preserving accesses (`LDAPR`/`LDAPUR`/`STLUR` forms) unless it can prove an access is thread-private; the docs describe no use of a hardware TSO mode. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#1-static-recompilation-ps5recomp]
- The sound lowering costs +18 % host instructions on a large title and +9.7 % CPU on a small one; it replaced a faster stack lowering that produced 13.6 million forbidden outcomes in a litmus test. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#1-static-recompilation-ps5recomp]
- Treating every rsp/rbp access as private was unsound: 91.5 % of plain stack accesses are in frames whose address escapes. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- Per-function TSO relaxation comes from a reviewable list file (`NPS5_TSO_RELAX_FILE`, lines `[module;]0xENTRY # why`, FEX EVMD style), empty by default, functions only, physics kept strict. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- LOCK RMW, XCHG and CMPXCHG(8B/16B) lower to LSE atomics (casal, ldaddal, swpal, caspal) or ldaxr/stlxr loops; a LOCK operand crossing 16 bytes raises SIGBUS, while plain ordered accesses crossing 16 bytes fall back to a fenced access. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]

## Guest/host memory seam and faults
<!-- tags: topic=binary-translation; platform=macos; concern=performance,compatibility; keywords=guest address, host address, constant bias, identity mapping, pagezero, dyld shared cache, 16k pages, 4k pages, write watch, alias mapping, fault handler, sigbus, footprint, sesgo constante, páginas de 16 KB -->
- Identity mapping of guest addresses is impossible on arm64 macOS: low guest bases fall in the 4 GiB `__PAGEZERO`, 0x2_0000_0000 is the dyld shared cache and 0x10_0000_0000 a GPU carve-out. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#2-the-guesthost-memory-seam]
- The rule is host = guest + one constant bias (2^40) over one contiguous view of the whole guest space: translation is an add, never a lookup, and null stays null. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#2-the-guesthost-memory-seam]
- Host pages are 16 KiB and the guest tracks 4 KiB pages, so a trapped access to an unwatched neighbour is carried out on an alias mapping (about 3 us), with 86 instruction forms tested against the CPU. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#2-the-guesthost-memory-seam]
- The fault emulator had to cover the translator's own ordered load/store forms; before that each such fault cost 10-17 ms. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#2-the-guesthost-memory-seam]
- macOS counts a page in the footprint once per mapping, so trimming alias views dropped a level's peak from 19.7-20.6 to 16.2 GiB. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/learnings.md#1-what-worked]
- Alternate signal stacks are guard-paged mappings (256 KiB per thread, 512 KiB on main) so a crash on top of a running fault handler does not overflow them. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/CHANGELOG.md]

## Runtime: HLE, threads and where CPU time goes
<!-- tags: topic=binary-translation; platform=macos; concern=performance; keywords=hle, high level emulation, system libraries, shims, malloc, clock, pthread, scePthreadYield, yield back-off, spin wait, qos, real-time priority, umtx, thread-local storage, reimplementar el sistema, hilos -->
- System libraries are reimplemented at the call boundary (HLE): about 1,300 exports (kernel, libc, pad, audio and others) from the AnyPS5 fork, built as arm64 macOS images the translated program links. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#how-it-fits-together]
- Lean shims at the boundary matter: malloc+free went from 13.4 to 6.8 ns and the process clock from 16.1 to 2.9 ns. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/learnings.md#1-what-worked]
- In a measured ASTRO BOT level, guest code was 7.4 % of process CPU and 70 % was wait/wake/yield churn in libsystem_kernel; another sample put guest code at 0.8 %. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- Spin-wait yields reached 60-95k `scePthreadYield` per frame; a yield back-off (`NPS5_YIELD_BACKOFF_US=50`) lowered guest CPU in 2 of 2 runs, while spinning instead of yielding cost +10 % CPU for no gain. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/playbook.md]
- Guest threads are host pthreads; the threads that feed the GPU can run at a real-time QoS class (about -6 % frame time in an A/B/A). [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#options-on-by-default-v112---v124]
- A lean thread-local storage and rwlock won a microbenchmark but caused a use-after-free and was not merged. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/learnings.md#2-what-did-not-work]
- Game-side function replacements (physics substeps) are named by guest address and sha256 in a per-title JSON, and `nps5 build` refuses another build of the game. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#options-on-by-default-v112---v124]
- In 5,000-draw levels the bottleneck was a reader-writer lock plus two map lookups on each recorded guest read (87-146 us per draw); a lock-free read path brought it to 9-12 us. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/frame-rate.md#cpu-bound-levels]
