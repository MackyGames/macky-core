# Ahead-of-time x64 translator (x86-64 → ARM64)

Same flow as the 32-bit one: `macky_recomp juego.exe --out modulo.dylib` translates the whole `.exe` in one run, without coverage, and `X64HybridExecutor::LoadNativeModule` loads it. The interpreter stays as the fallback for everything the module does not do. Code: `include/macky/x64_recomp/x64_lifter.hpp`, `x64_native_abi.hpp`, `src/x64_recomp/x64_lifter.cpp`, `x64_native.cpp`; certifier `tools/x64_certify.cpp`.

Mechanisms studied in daisy (`docs/daisy-estudio.md`): translate everything ahead of time and certify against Rosetta. The code is ours.

## 1. Discovering the code

- **`.pdata` gives every function with a frame** (`RUNTIME_FUNCTION` begin/end). AoMRT_s.exe has 217,816. Each entry, chained fragments included, is a root with its exact range.
- Added to that are the entry point, the exports, the TLS callbacks and the targets of `call rel32` that land in code without `.pdata` (leaf functions). The range of a root without `.pdata` extends to the next root.
- Inside a function, recursive descent is followed: `jcc`/`jmp` inside the range are blocks; outside the range they are tail jumps.
- Cap of 6,000 instructions per function (`X64LiftOptions::max_instructions_per_function`): clang's time grows faster than the size, and two AoM functions of ~17,000 instructions took minutes. The largest ones are left to the interpreter (`too big` in the report).
- No coverage: the 32-bit static discovery (`x86_static_discovery`) does not work as is because its decoder is 32-bit; in x64 `.pdata` does that job. What is reused is the `macky_recomp` pipeline (chunks, `--jobs`, `posix_spawn`, atomic linking, progress).

## 2. State between the executor and the native code

- `macky_x64::X64State` (`x64_native_abi.hpp`): 16 GPRs, `rflags`, `rip`, `gs`/`fs` bases, a `ymm` pointer to the thread's 16 XMM/YMM registers (`X64CpuState::ymm`, shared by native code and interpreter without copies), instruction counter and budget, memory window cache and the executor's hooks. The same definition is compiled in the host and emitted in the module (one macro, a single source); its hash is the module's ABI.
- Inside a function the registers are read and written directly in `X64State` (references `r0`…`r15` over a `__restrict` pointer: clang keeps them in host registers and stores only where needed) and the arithmetic flags live in six local `bool`s (clang deletes the ones nobody reads), which are packed into `rflags` at the boundaries: hook calls, exits and returns. Each exit spills and returns at its own site. The first version had the 16 registers as locals and a single `X_` exit block that every memory access jumped to; with thousands of edges merging 22 values, clang took 13 min on one AoM chunk (a 1,900-instruction function: 23 s; with this model, 2.2 s).
- **Memory:** the x64 guest is not flat (`X64GuestMemory` segments). Each access tests the most recent window inline; if it fails, an out-of-line routine tests the other 7 (and moves the one that hits to first place) and if that fails too, it calls `translate`, which fills a window (aligned to 1 MiB, inside a segment, without guard pages). If there is no memory, the code spills the state and exits with `rip` at that instruction: the interpreter repeats it and delivers the exception with its usual logic (access violation, guard page).
- **Exit codes of a native function:** `RET` (returned, `rip` = address popped from the stack), `EXIT` (continue in the executor from `rip`), `EXIT_INTERP` (the interpreter executes the instruction at `rip` first), `STOP` (a nested run stopped the program). The native frames of the callers only propagate the code: the complete state is already in `X64State` and on the guest stack, so abandoning native frames is always correct.
- **Entries:** the start of the function, the returns of `call`, the targets of backward jumps and, for the budget, one entry every 24–40 instructions in address order (a leader is reused if there is one; otherwise the block is split). The executor marks one bit per byte of the image; when the interpreter reaches an entry, it jumps to native code. This way, after an exit, the next block is native again.

## 3. Windows x64 ABI and calls

- The translated code does not use the calling convention: the arguments are already in RCX, RDX, R8, R9 and the guest stack (with its shadow space), just as in the `.exe`. `call` pushes the real return address onto the guest stack.
- `call rel32` to a translated and verified function is a direct C++ call; on return it checks that `rip` is the expected return address.
- Indirect call, call to an untranslated or unverified function, or import (`call [rip+IAT]` leads to the trampoline): `call` hook, which runs the nested executor until `rip` returns to the return address with `RSP` in place. If `RSP` rises above the frame (longjmp, SEH unwind to a caller), the native frame is abandoned.
- Instruction with a known length but no translation (SSE, `div`, `cpuid`, `syscall`, strings…): `step` hook, which runs only that instruction in the interpreter and continues natively. Unknown length: `EXIT`.
- Indirect `jmp` (`switch` tables included): always a tail jump through the `call` hook with the return address that is at `[rsp]`; if the target is a resume point it goes back to native code through the entry `switch`; if not, the interpreter runs until the next resume point. An internal dispatch over all leaders produced 25,000-line C++ functions that clang took minutes to compile; the entry `switch` covers only the resume points (start, returns of `call` and targets of backward jumps). Registering the cases of the `switch` tables as resume points is left for the next version.

## 4. Exceptions and code that changes

- Guest exceptions do not go through native code: every fault exits to the interpreter at the exact instruction, and `KiUserExceptionDispatcher`, VEH and SEH via `.pdata` run as they do today. The unwinder reads the `.exe`'s `.pdata`, which describes the guest stack, and that stack is identical with native or interpreted code.
- **Anti-tamper that decrypts `.text`:** each function carries the hash of its bytes from the file. The first time it is entered, it is compared with live memory; if it differs, the function is disabled forever (interpreted). Functions with any writable page of the image (code that decrypts itself) run natively, but their bytes are compared on **every** entry and they are never marked as verified: the translated code does not call them directly and the memory window of those pages is not cached. If a write lands on the bytes of one of these functions while it is running, the write exits to the interpreter (`own_writes`).
- The module is only loaded if the ABI, the image base and the hash of the `.exe`'s code match.

## 5. First version: what is translated

General-purpose integers in 8/16/32/64 bits with REX and r8–r15: `mov` (all forms), `movzx`/`movsx`/`movsxd`, `lea`, `add or adc sbb and sub xor cmp`, `test`, `inc dec neg not`, `mul`/`imul` (1, 2 and 3 operands), `shl shr sar rol ror`, `push pop`, `xchg`, `cmovcc`, `setcc`, `cbw/cwde/cdqe`, `cwd/cdq/cqo`, `leave`, `bswap`, `nop`, `jcc jmp call ret`, `gs:`/`fs:` prefixes. Everything else with a known length goes through the `step` hook.

Integer SSE2/SSSE3 and moves (with 0/66/F3/F2 prefixes, register or memory): `movdqa movdqu movaps movups movapd movupd` (load and store), `movss movsd movq movd`, `andps andnps orps xorps` (and `pd`), `shufps shufpd`, `pxor pand pandn por`, `padd/psub` b/w/d/q, `pmuludq`, `pcmpeq` b/w/d, `punpck*`, `pshufd`, `pmovmskb`, `psll/psrl/psra` shifts by immediate and `psrldq pslldq`, `pshufb`, `palignr`, `pblendw blendps blendpd`. They are emitted with clang vectors (`__attribute__((vector_size(16)))`), which become NEON instructions. They are the loop of AoM's anti-tamper hash: before translating them, 53 % of the steps inside translated functions went to the `step` hook.

Budget steps, exact: the budget reaches exactly up to the executor's next event (refresh of `KUSER_SHARED_DATA` every 4,096 steps, end of the thread's quantum, step cap). Each block, before running, checks that its instructions fit; if not, it exits to the interpreter at its own address, which runs up to the event and returns to the next entry. Exits in the middle of a block add only what already ran, and the instructions of the `step` hook are counted by the interpreter. This way every thread switch and every read of the virtual clock happen at the same step as with the interpreter alone: `x64_hybrid_aom` gives the same steps per thread with and without the module. The first version checked the budget only on backward jumps, with a cap of 64 Ki steps: it overshot the event by up to a whole block and AoM's background threads ended with different steps (122,389 versus 122,337).

Diagnostics of the executor (stderr, no effect on the steps): `MACKY_X64_IMPORT_TRACE_FROM=<step>` prints every dispatched import from that global step on (step, thread, `dll!function`, return address, RCX, RDX); `MACKY_X64_WATCH_U32=<va>` prints, at the next dispatched import, each change of the guest u32 at `<va>` (how AoM's tamper status `0x14540345c` was traced back to the `steamclient64.dll` check). With the import trace on, the value each shim returns in RAX is printed too. `MACKY_X64_PRINTF_TRACE=1` prints every `__stdio_common_v*printf*` call that fails or fills its buffer (format, options, count, length). `MACKY_X64_HTTP_TRACE=1` prints one line per WinHTTP / WinINet call: function, handle, verb, `scheme://host/path`, option or info level, sizes, HTTP status, return value, last error and return address. It never prints header text, bodies, buffers or query strings, and path segments that look like identifiers become `*` (`x64_http_trace.hpp`). It also prints the Winsock calls that connect, close, look up a name, move data, fail or take 5 ms or more, with byte counts, the thread's own steps and its accumulated wait for the execution token.

Profile: `MACKY_X64_NATIVE_PROFILE=N` counts the addresses that go to the `step` hook and those the interpreter runs, and the test prints the N most frequent with their bytes. `MACKY_X64_NATIVE_PROFILE_FROM=<step>` counts only from that global step on (e.g. after a game's first `Present`), so a long load does not drown the stretch being studied.

Compile time. What makes clang expensive is not the size of the code but its shape:

- **Statement expressions** (`({ ...; v; })`): clang gives each result its own temporary and, with the entry `switch`, each one turned into *phi* nodes in hundreds of blocks (300,000 in a single AoM function: 16.7 s → 3.1 s after removing them). Memory accesses use `MX_PD(v, ea, n, w, rip)`, which declares the pointer as a statement.
- **Cases of the entry `switch`:** each one is an edge to a label in the body. Making every leader an entry multiplied the largest function by 4.5; that is why the budget entries are spaced out (entries: 1.14 M → 549 K).
- **Exits:** every memory access and every budget check has an exit; packing the flags inline in each one was about 10 % of the IR. Now they call a cold out-of-line routine, `mx_xc`.
- **Order:** `macky_recomp` compiles the largest units first, so that the slow ones do not run alone at the end.

## 6. Verification

- `tools/x64_certify.cpp`: generated x64 forms (REX.W, r8–r15, `[r15+disp32]`) × random states, run on x86_64 under Rosetta, in the interpreter and in the native module, comparing registers, defined flags and memory. In `ctest` (`x64_certify`).
- Certifier (2026-12-09): 2,142 forms (656 SSE, with 4 random XMM registers per case), 34,272 cases, **0 failures** in interpreter and native against Rosetta; 3 min 2 s. First version: 1,491 forms, 23,856 cases. It found two differences between the interpreter and Rosetta, already fixed: 32-bit `cmpxchg` always writes EAX with zero extension (and the destination register on a failure), and 32-bit `shld`/`shrd` with count 0 clears the upper half.
- Measurement on AoMRT_s.exe (2026-12-09, `macky_recomp AoMRT_s.exe --out aom.dylib`, 12 cores): 217,816 `.pdata` entries, 220,608 roots; **204,219 functions translated (201,484 from `.pdata` = 92.5 %)**, 3 too big, 16,386 undecodable at the entry (encrypted by the anti-tamper until they are decrypted via `#UD`: the interpreter runs them). 4,625,530 instructions: **88.9 % native**, 9.0 % through the `step` hook (almost all AVX with VEX and `xadd`), 95,808 exits. 818 units, compilation 6 min 40 s, 354 MB module with 530,064 entries. Module compilation (CPU summed over the 12 cores, the stable figure; wall clock depends on what else is running on the machine):

  | Version | Entries | Module | CPU | Wall clock |
  |---|---|---|---|---|
  | SSE, every leader is an entry (`5f65f23`) | 1,141,450 | 514 MB | 6,737 s | 11 min 22 s |
  | Spaced-out entries, no statement expressions, cold exits, largest first | 548,977 | 411 MB | 5,205 s (−23 %) | 9 min 43 s (shared machine, load 22) |
- Execution on AoMRT_s.exe (`x64_hybrid_aom` with `MACKY_X64_NATIVE=<dylib>`, 396,445,088 steps up to the first import without a shim):

  | | First version (4ddbc2b) | SSE and exact budget (5f65f23) | `pblendw`, spaced-out entries |
  |---|---|---|---|
  | Pure native steps | 151.5 M (38.2 %) | 390.4 M (98.5 %) | 390.6 M (98.5 %) |
  | `step` hook | 210.7 M (53.1 %) | 0.49 M (0.12 %) | 1,078 steps |
  | Interpreted | 34.2 M (8.6 %) | 4.95 M (1.25 %) | 5.76 M (1.45 %) |
  | Steps per thread equal to the interpreter | no (the test fails) | yes | yes |
  | Time (interpreter alone: 25.8 s) | 20.1 s | 2.75 s | 2.75 s |

  What remains interpreted: a 4-instruction comparator and a 65,536-iteration loop in functions that are not decrypted in time, plus the rest of the segment at each executor event (it rises a little with more spaced-out entries).
- Measurement with relocation/lea roots and a decrypted snapshot (2026-12-12, AoMRT build 26901076, M4 Pro 12 cores, same host for every column: 2 network cards, 372,274,816 steps to `_wcsupr_s`; see `docs/sintomas.md` for why the card count changes the steps). Roots also come from `DIR64` relocation targets and `lea [rip+x]` targets outside `.pdata` that decode cleanly; `--image-snapshot` lifts the bytes the anti-tamper decrypted in place (14,896 ranges, 42.9 MB of `.text` at the stop), while the module keeps the file's identity. A function on a writable page whose bytes do not match is interpreted for that entry but not disabled, and protection changes / `NtFlushInstructionCache` re-check functions on their next entry; after every hook, a native frame whose code changed is abandoned (`stale_exits`). The module links with `-Wl,-no_compact_unwind` (ld asserts on the 1.6 GB module otherwise).

  | | `main` (`.pdata` + calls) | + reloc/lea roots | + snapshot |
  |---|---|---|---|
  | Roots | 220,857 | 254,153 | 261,347 |
  | Translated (of `.pdata`) | 204,474 (92.5 %) | 237,769 (92.5 %) | 261,184 (99.9 %) |
  | Not decodable / too big | 16,380 / 3 | 16,381 / 3 | 150 / 13 |
  | Static native instructions | 89.6 % | 89.6 % | 93.9 % (13.8 M instructions) |
  | Units, compile wall, module | 819, 8 min 30 s, 413 MB | 953, 6 min 56 s, 433 MB | 1,046, 29 min, 1.62 GB (627 MB local symbols) |
  | Boot: native / interpreted steps | 366.66 M / 5.53 M (1.48 %) | 367.78 M / 4.41 M (1.18 %) | 368.86 M / 3.33 M (0.89 %) |
  | Disabled by the hash check | 37 | 34 | 0 |
  | Boot wall, warm (interpreter alone 22.4 s) | 1.51 s | 1.13 s | 1.81 s (first run 15.3 s: loading 1.6 GB) |

  Steps per thread are identical to the interpreter in every column. The comparator at `0x1437a38f4` (73,295 calls) and the `_initterm` initializer at `0x1400f93c0` go native. The snapshot module is slower than the smaller ones despite interpreting fewer steps; the cause (module size, or re-hashing writable-page functions) is not measured yet.
- Native VEX/AVX, float SSE and `xadd` (2026-12-12). VEX moves and logic at 128 and 256 bits (`vmovups/upd/aps/apd/dqu/dqa`, `vandps`…`vxorps`, `vpxor/vpand/vpandn/vpor`, `vadd/vsub/vmul/vdiv/vmin/vmax ps/pd`, `vshufps/vshufpd`), the 128-bit scalar and integer forms (`ss/sd`, `vpadd/vpsub/vpcmpeq/vpunpck`, `vpshufd`, `vpshufb`, blends, `vpalignr`, shifts, `vmovd/vmovq`, `vpmovmskb`, `vcvtsi2ss/sd`), `vmovss/vmovsd`, `vzeroupper/vzeroall`; a 128-bit VEX write zeroes bits 255:128. Legacy `add/sub/mul/div/min/max ps/pd/ss/sd`, `comis*`/`ucomis*`, `cvtsi2ss/sd`; `xadd` 8–64 bits with or without `lock`. Float results match `Interp::Simd` bit for bit (host IEEE op, first NaN source quieted or the negative default NaN, x86 min/max operand order; MXCSR rounding and FTZ/DAZ ignored by both engines). Step-hook keys now carry the implied prefix and `L` (`[66 vex3 18 L]`). Certifier: 3,368 forms (full YMM state, special float values in the float forms), 53,888 cases, 0 failures, 49 s. Left on the step hook: `vcomiss`/`vucomiss` (the interpreter read `vvvv` instead of ModRM.reg; fixed in PR #125, the native form follows), the 256-bit AVX2 integer forms, `vcmpps`, `vblendvps`, `vcvttss2si`, `vdpps`, `vinsertf128`/`vextractf128`, `vinsertps`, `vmovhps/lps`, `vcvtdq2ps`, `vsqrtps`, `cmpxchg`.

  AoMRT build 26901076 (same host as the roots measurement above: 372,274,816 steps): static native instructions 89.6 % → **93.6 %**, step hook 8.3 % → 4.3 % (the top step-hook opcodes are now single bytes ~3,500 each, encrypted regions decoded as code). Compile 6 min 33 s, 422 MB. Boot: same steps per thread; step hooks 1,113 → 946 and the same 5.53 M interpreted steps, because the boot up to `_wcsupr_s` barely runs VEX; warm wall 1.51 s → 1.19 s.
- Next: `vcomis*` native after #125; `cmpxchg`, `vcmpps`, `vblendvps`, `vinsertf128`; cases of the `switch` tables as resume points.

## 7. The game's own DLLs

- `macky_recomp <dll> --dll-cache <dir>` builds a module for a PE32+ DLL of the user's copy, and `SetGuestDllModuleDirectory(<dir>)` (or `MACKY_X64_DLL_MODULES=<dir>`) makes `LoadGuestDll` use it. The cache is on the user's Mac (`~/Library/Caches/macky/x64-dlls`): never in a repo, a bundle or an upload.
- **Name:** `<dll>-<SHA-256, 32 digits>-<module ABI>.dylib`. An updated DLL or translator has no module and runs interpreted until one is built.
- **Relocation:** translated code holds absolute addresses, and several DLLs prefer 0x180000000. Each DLL gets a base from its hash (`X64GuestDllModuleBase`: 0x7FF800000000 + slot x 16 MiB). `macky_recomp` relocates the image there before lifting, and the loader maps it there. If that range is taken, the DLL loads where it always did, interpreted, and says so on stderr. `--image-base` picks another base.
- **At load** the loader compares the hash of the relocated code with the module's; each function is still checked on its first entry (section 4).
- **Between modules** calls leave through the call hook. `X64State::fn_ok` is set on every entry to a module and restored after it, so the module ABI did not change.
- AoM's FMOD 2.03.07 on an M-series Mac: `fmod.dll` 98.7 % and `fmodstudio.dll` 99.5 % of the instructions native, 51 s to build both. Mixing one 512-frame block (deadline 10667 us), interpreted to native, p50 / p99: one event 3883/3997 to 1228/1302 us, 16 instances 8281/9322 to 2112/2221 us (`x64_fmod_probe`).
