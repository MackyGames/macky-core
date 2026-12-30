# Real guest threads in `X64HybridExecutor` (and later `X86HybridExecutor`)

Design study, not implementation. Date: 2026-12-06. Base: `main` `01da661`.

Minimal glossary (one sentence each):

- **Guest thread:** a thread of the Windows game (what `CreateThread` or `NtCreateThreadEx` creates).
- **Native / host thread:** a real macOS thread (`pthread`), which the system distributes across the cores.
- **Green (cooperative) thread:** several guest threads that take turns inside a single host thread; two of them never run at the same time.
- **Data race:** two threads touch the same data at the same time and at least one writes; the result depends on who gets there first.
- **Lock (mutex):** an object that lets only one thread at a time through a section of code.
- **Condition variable (condvar):** the way to put a thread to sleep until another one signals it, without spending CPU.
- **TSO (Total Store Order):** x86's memory ordering: every core sees the others' writes in the order they were made. ARM64 is weaker: it can reorder loads and stores relative to each other.
- **LSE atomic:** ARM64 instructions (`casal`, `ldaddal`, `swpal`) that read, modify and write memory in a single indivisible step, the equivalent of `lock cmpxchg` / `lock xadd` / `xchg`.
- **Safe point:** a place between two guest instructions where the guest CPU state is complete and saved; a thread can be paused there without leaving it half-done.
- **TEB:** Windows' per-thread block (stack, thread id, TLS, exception chain); on x64 it is read through `gs:`.
- **TLS:** thread-local storage: variables that have a different value in each thread.

---

## 1. Recommendation

**Native threads: each guest thread runs on its own `pthread`.** Esteban's inclination is confirmed. Every reference project that runs Windows games at real speed does it this way (Wine, CrossOver, Rosetta 2, FEX-Emu, Box64, nativeps5, VIvid; §3), and AoM is an RTS with D3D12 rendering, FMOD and PlayFab on threads: with green threads all of that ends up on a single core and we do not beat CrossOver, which is the org's yardstick (`../AGENTS.md`, "Performance rule").

But **we do not go from one thread to full concurrency in a single jump.** The chosen path:

1. **First, native threads with a run lock**: each guest thread already has its `pthread`, its stack, its TEB and its real condvar waits, but only one executes guest code at a time. The lock is released on every wait, `Sleep`, blocking syscall and every N steps. This **unblocks AoM now** without first having to fix every race in the executor.
2. **That same lock, with turns in a fixed order, is the deterministic mode** for tests and debugging (`MACKY_THREADS=serial`). It replaces the x86's cooperative fiber scheduler: the same code serves both modes, with no fibers, because each thread already has its own host stack.
3. **Then the lock is released piece by piece** (fine-grained locks per structure, LSE atomics for `LOCK`, loads/stores with TSO ordering) until the threads truly run in parallel (`MACKY_THREADS=concurrent`, the production mode).

It is the same path QEMU took: years with single-threaded TCG and a global lock, and then MTTCG (2.9, 2017) releasing the lock per structure. I choose it over "green threads first, native later" because green threads force us to build fibers and a scheduler that are later thrown away; the run lock is code that stays (deterministic mode), and each step toward concurrency is measured separately.

**`X86HybridExecutor` is not touched now.** Its cooperative fiber model works for Sims 2 and its bottleneck has not been measured (nativeps5-estudio §1.8 asks to measure first). The new core (thread table, waits, APC) is designed without depending on x64 so that x86 can migrate when a measurement justifies it (§7).

---

## 2. What exists today (confirmed in the code)

| Piece | Status | Source |
|---|---|---|
| x64 threads | `NewGuestThread` creates a `KObject::Thread` with a handle and an id and records it in `State::threads`; **it never runs**. `NtCreateThreadEx` validates flags and the attribute list (only `PsAttributeClientId`) and calls the same thing | `src/x64_recomp/x64_shims_crt.cpp:138-151`, `:1539-1600` |
| x64 waits | A wait that cannot be satisfied: with a timeout, `AdvanceVirtualClock(timeout)` and `STATUS_TIMEOUT`; without a timeout, `StopSyscall` ("it would block forever"). `NtYieldExecution` returns `STATUS_NO_YIELD_PERFORMED`. An infinite `NtDelayExecution` stops the run | `x64_shims_crt.cpp:1067-1076`, `:1440-1537` |
| Handle table | A single one for NT and Win32: `std::unordered_map<uint64_t, shared_ptr<KObject>>`, `next_handle` without a lock | `x64_shims_crt.cpp:92-125` |
| Guest mutex | Fixed owner `kGuestThreadId` (`kTid`) in every wait | `x64_shims_crt.cpp:1188` |
| x64 CPU | A single `X64CpuState cpu_` in the executor; `Interp` is built with `exec.cpu_`; `Arg()` and `SyscallArg()` read `cpu_` | `include/macky/x64_recomp/x64_hybrid.hpp:461`, `x64_hybrid.cpp:169`, `:2752`, `:2829` |
| `gs` base | `gs_base` field inside `X64CpuState` (already per CPU state) | `x64_hybrid.hpp:40` |
| TEB/PEB | One fixed TEB at `kTebVa = 0x7FFD0000`, `ClientId.UniqueThread = kGuestThreadId (0x1004)` | `x64_hybrid.hpp:152,180`, `x64_hybrid.cpp:2215-2225` |
| Static TLS | `LoadPe` copies the `.tls` template into a block and sets `TEB.ThreadLocalStoragePointer[0]`; `RunTlsCallbacks(reason)` exists and accepts `reason` | `x64_hybrid.hpp:285-293` |
| Clock | `VirtualMicros() = steps_/100 + (++clock_bump_)`; `KUSER_SHARED_DATA` is refreshed every 4096 steps | `x64_hybrid.cpp:2236-2251`, `:3006` |
| `LOCK` | The `F0` prefix is ignored: "one guest thread, already atomic" | `x64_hybrid.cpp:1879` |
| Memory | `X64GuestMemory`: a vector of segments with a `mutable size_t last_` as a lookup cache; `Map` adds segments | `x64_hybrid.hpp:93-128`, `x64_hybrid.cpp:78-100` |
| Interpreter memory access | Centralized in `Interp::Load/Store/LoadBytes/StoreBytes` | `x64_hybrid.cpp:302-319` |
| x64 translation cache | **None.** The interpreter decodes from guest memory on every step; that is why `NtFlushInstructionCache` does nothing | `x64_shims_crt.cpp:507-511` |
| Exceptions | Per-process `X64ExceptionState`: VEH/VCH lists, function tables, and `dispatches`/`active` (nesting of deliveries in progress) | `x64_exceptions.cpp:144-175` |
| Windows | Message queues per guest thread (id = `gs:[0x48]`), `std::mutex mu_` and `SetThreadsRunConcurrently(true)` so that cross-thread `SendMessage` waits | `include/macky/x64_recomp/x64_shims_user32_windows.hpp:39-80` |
| D3D12 bridge | Assumes a single guest thread | `x64_d3d12_bridge.cpp:1358-1360` (cited in `docs/vivid-estudio.md`) |
| x86 | Cooperative: one `GuestThread` per thread, one host stack per thread (fibers, `macky_fiber_switch`), round robin over a virtual clock, **a single TEB page at `kTebBase` that is swapped** when switching threads, a per-thread APC queue, real `SuspendThread` | `include/macky/x86_hybrid.hpp:153-216`, `:540-646`; `docs/sintomas.md` (rows for `TerminateThread`, `QueueUserAPC`, fibers) |

AoM (confirmed in `aomretold-mac/AGENTS.md` and `KANBAN.md`): the anti-tamper in initializer #15 creates 2 threads with `NtCreateThreadEx` (starts `0x1437afe08` and `0x1437abd74`, parameter `0x2710`), decrypts functions by trapping `#UD` from its hook in `Wow64PrepareForException`, and handles the debug-register path. Today the run stops earlier (`PBLENDVB` at `0x1436f7455`, 277,831,813 steps), so it has not yet waited on those threads.

**Assumption:** `0x2710` = 10,000; probably an interval in ms for a watchdog thread (periodic integrity or debugger checks). Not disassembled.

---

## 3. How the reference projects solve it

| Reference project | Thread model | Memory ordering | Code that changes | Source |
|---|---|---|---|---|
| **nativeps5** | Real, named `pthread`s; threads that feed the GPU with high QoS (−6 % frame time); `_umtx_op` WAIT/WAKE | Software TSO: `LDAPR`/`STLUR` by default unless an access is proven private (+18 % instructions, +9.7 % CPU); treating the whole stack as private gave 13.6 M forbidden results in a *litmus test*. `LOCK` → LSE. Per-function relaxation list | Does not see encrypted code | `docs/nativeps5-estudio.md` §1.3, §1.7, §1.8 |
| **x86recomp (nx2apple-estudio)** | — | No per-instruction barrier; `lock`/`xchg` seq_cst; a `GuestSyncPoint` with a seq_cst barrier on entering and leaving each Win32 synchronization primitive | — | `docs/nx2apple-estudio.md` §2.2, §2.4 |
| **VIvid** | One host thread per title thread; two GS bases per thread (the host's and the TEB's) swapped on every crossing (~370 ns); a single host lock, with memory hashing outside the lock | Rosetta (does not apply) | — | `docs/vivid-estudio.md` §1, performance table |
| **Metal Horizon (Forza)** | — | — | The protection rewrites its code non-stop; Rosetta flushes the **whole** translation table and freezes all threads for 100-300 ms. FEX keeps translations and does not suffer from it | `docs/metalhorizon-estudio.md` §2 |
| **Wine / CrossOver** | One Unix thread per Windows thread, its own TEB per thread. Synchronization through `wineserver`, then esync/fsync on Linux, `ntsync` in the Linux kernel; on macOS CrossOver uses Mach semaphores (msync) | Runs native x86 or under Rosetta: does not emulate ordering | Native | Public knowledge, **not verified in this session** (`gitlab.winehq.org/wine/wine`, `dlls/ntdll/unix/thread.c`) |
| **Rosetta 2** | One native thread per x86 thread | The chip's **hardware TSO mode** (bit `ACTLR.TSOEN`), which the kernel enables only for Rosetta processes | AOT translation + JIT with a shared cache | Linux `[PATCH 0/4] arm64: Support the TSO memory model` (lists.infradead.org, 2024-05); TSOEnabler (saagarjha) |
| **FEX-Emu** | One host thread per guest thread; shared code cache | `LDAPR`/`STLR` (LRCPC 1-4) for normal loads and stores; unaligned accesses are hot-patched (*backpatching*) into a sequence with barriers; uses the chip's TSO where the kernel exposes it (Asahi) | Detects writes to protected code pages and invalidates per page | LKML thread "Implement unaligned atomic emulation" (2025-11/2026-01, replies from R. Houdek and W. Deacon) |
| **Box64** | Native threads; shared dynarec blocks, created under a lock | `BOX64_DYNAREC_STRONGMEM` option (off by default, for performance) | Code pages write-protected; a "dirty" block is retranslated | Box64 documentation, **from memory, not verified in this session** |
| **QEMU** | First single-threaded TCG with round robin; MTTCG (2.9) released the global lock per structure | Barriers in the generated code according to the guest's model | `tb_invalidate_phys_page` per page | Public knowledge, **not verified in this session** |

**What they say together:**

1. Everyone who runs at real speed uses one host thread per guest thread. No serious project uses green threads in production.
2. Without the hardware TSO bit, the standard is `LDAPR`/`STLR` + LSE atomics (FEX, nativeps5), not barriers "only where needed". This corrects `PLAN.md` ("barriers only where analysis shows shared access"), as nativeps5-estudio §1.3 already said.
3. The translation cache is shared across threads and invalidated **per page**, never as a whole (Metal Horizon's lesson).
4. macOS does **not** offer TSO mode to non-Rosetta processes. The options are a third-party kext (TSOEnabler, M1 only, unacceptable for an `.app`) or an unanswered question on Apple's forums about `thread_set_x86_64_compat` with a Rosetta *entitlement*. We keep designing without hardware TSO; if Apple opens it, it is enabled per thread and the barriers are turned off.

---

## 4. Proposed architecture

### 4.1 What becomes per-thread

One `X64Thread` object per guest thread (in the executor, not in the shims):

| Field | Today | Why it is per-thread |
|---|---|---|
| `X64CpuState cpu` (includes `gs_base`) | the executor's `cpu_` | Registers |
| Guest stack (reservation from the PE's `SizeOfStackReserve` or from `NtCreateThreadEx`'s `StackSize`/`MaximumStackSize`) + guard page | one fixed stack | Windows gives each thread a stack |
| Its own TEB (0x2000) at distinct addresses, `gs_base` = that TEB | one at `kTebVa` | `gs:[0x30]` Self, `0x08/0x10` stack limits, `0x48` id, `0x58` TLS, `0x68` LastError, `0x1480` TlsSlots, `0x1780` TlsExpansionSlots |
| Static TLS block (a fresh copy of the `.tls` template) | one | `__declspec(thread)` |
| Local `steps` + `step_end` | `steps_`, `step_end_` | Per-thread budget and diagnostics; the global total is an atomic that is added in batches |
| `call_depth`, `guest_call_rsp[]`, `guest_call_slot[]`, `guest_call_failed`, `guest_call_result` | the executor's | Nested `CallGuest` is a call stack of **that** thread |
| `context_replaced`, `pending_stop*`, `syscall_stop`, `prev_rip`, `rip_history` | the executor's | State of the instruction/syscall in progress |
| Exception deliveries in progress (`dispatches`, `active`) | inside `X64ExceptionState` | Each thread has its own exception nesting |
| User APC queue + *alerted* flag | does not exist | `NtQueueApcThread`, alertable waits |
| `suspend_count`, pause request (atomic), published context | `KObject::suspend_count` | `NtSuspendThread`/`NtGetContextThread` |
| `exit_code`, terminated | does not exist | `GetExitCodeThread`, waiting on the thread handle |
| Its own condvar for sleeping | does not exist | Real waits |

**How to get there without touching the thousands of lines of shims:** a `thread_local X64Thread* t_cur` inside the executor. `Cpu()`, `Arg()`, `SyscallArg()`, `CallGuest()`, `StopRun()`, `ResumeGuest()` and `DeliverException()` read `t_cur`. The shims already receive `X64CpuState& cpu` as a parameter and call `e.Arg(i)`: they stay the same. `Interp` is built with `t_cur->cpu`.

### 4.2 What stays shared, and with which lock

| Structure | Use | Proposed lock |
|---|---|---|
| Guest memory | Every instruction | **None on the hot path.** Before concurrent mode, replace `X64GuestMemory` with the `host = guest + bias` reservation (already in `KANBAN.md`, "x64: memoria host = guest + sesgo"). With segments, `Map` reallocates the vector and `last_` is a race; with a bias there is nothing to look up |
| Guest heap (`heap_live_`, `heap_free_`, `heap_class_`, `heap_next_`) | `HeapAlloc`/`malloc` | One heap `std::mutex` (Windows also serializes the process heap unless `HEAP_NO_SERIALIZE`). Measure; if it weighs, per-thread free lists |
| `vregions_`, `guard_pages_`, `image_sections_` | `VirtualAlloc/Protect/Query` | A virtual memory lock (reader-writer). `guard_pages_` is checked on every `Load`: move it to one bit per page in the biased reservation so it can be read without a lock |
| Handle table and `KObject` (`State`) | All waits and handles | An objects lock (like `wineserver`, but in-process). Every blocking wait sleeps on a condvar without holding it |
| `trampolines_`, `trampoline_by_key_` | `GetProcAddress`, import dispatch | Fixed-size array (64 Ki slots already reserved) with an atomic counter: dispatch reads without a lock; creating one takes a mutex |
| `handlers_`, `syscalls_` | Dispatch | Read-only after startup. Rule: register before `Run`; a `RegisterImport` during the run takes the lock and bumps an atomic `handlers_gen_` |
| `loader_modules_` (PEB->Ldr) | `LoadLibrary`, anti-tamper walks | Loader lock (Windows' *loader lock*: `PEB.LoaderLock`) |
| VEH/VCH, `top_filter`, function tables | Exception delivery | Reader-writer (Windows uses an SRW lock) |
| `import_log_` | Diagnostics | Per-thread buffer, merged at the end |
| Clock (`clock_bump_`, `KUSER_SHARED_DATA` refresh) | Time | §4.6 |
| Windows | Messages | Already has `mu_`; turn on `SetThreadsRunConcurrently(true)` |
| D3D12 bridge | Rendering | D3D12 is *free-threaded* by contract: command lists per thread, the queue is safe across threads. One lock per `Device`/queue at first; later per object |
| `exit_requested_` | `ExitProcess` | Atomic; every thread sees it at its next safe point |

Fixed lock order to avoid *deadlock* (two threads waiting on each other): loader → objects → virtual memory → heap → trampolines. No lock is held while guest code runs (not even inside `CallGuest`).

### 4.3 The run lock and the two modes

- **`serial` (deterministic):** a run *token*. Only the thread holding it interprets. It hands it over on every blocking wait, `Sleep`, `NtYieldExecution` and every N steps (a fixed quantum, e.g. 100,000). The next one is picked round robin by creation order among the runnable ones. Clock = global steps (as today). Same inputs → same run, step by step.
- **`concurrent` (production):** no token. Each thread runs freely; synchronization is that of the objects and memory (§4.4, §4.5). Real clock.

The mode is chosen when the executor is created (`MACKY_THREADS=serial|concurrent`). Tests always in `serial`. During the transition (plan steps 1-5) `concurrent` does not exist yet: `serial` with a quantum runs, and it already uses real `pthread`s and condvars.

### 4.4 Memory ordering and atomics

- **`LOCK` + `ADD/SUB/AND/OR/XOR/INC/DEC/NEG/NOT/ADC/SBB/BTS/BTR/BTC/XADD/CMPXCHG/CMPXCHG8B/CMPXCHG16B` and `XCHG` with memory (implicit lock):** `__atomic_*` with `__ATOMIC_SEQ_CST` on the host pointer; clang lowers them to LSE (`ldaddal`, `ldclral`, `ldsetal`, `ldeoral`, `swpal`, `casal`, `caspal`). Those without a direct instruction (`ADC`, `NEG`, `BTx`) use a `casal` loop. Flags are computed from the old value the atomic returns.
- **Unaligned atomic that crosses 16 bytes (*split lock*):** rare, and the Linux kernel itself refuses to emulate it (W. Deacon, LKML thread). Fallback: a global striped lock (hash of the address), logged once with the address. If AoM uses it, it shows up in the log.
- **Normal loads and stores in `concurrent` mode:** `Load` = `__atomic_load_n(…, __ATOMIC_ACQUIRE)` (→ `LDAPR` with LRCPC, `LDAR` without it) and `Store` = `__atomic_store_n(…, __ATOMIC_RELEASE)` (→ `STLR`). That gives TSO except for store→load reordering, which x86 also allows. Unaligned: a normal load + `DMB ISHLD` after it; a store with `DMB ISH` before it. `MFENCE` → `DMB ISH`; `LFENCE`/`SFENCE` → load/store barriers.
- **Policy:** ordered by default, relaxed by proof (a per-function list in the game profile), with a *litmus test* in `tests/` (already decided in nativeps5-estudio §1.3). x86recomp's `GuestSyncPoint` (a seq_cst barrier on entering and leaving each synchronization primitive) is added too: it is cheap and covers the shims written in C++.
- In `serial` mode none of this is needed (only one thread touches memory at a time, and handing over the token is already a full barrier), so `Load/Store` keep using `memcpy`. A template per mode avoids paying the cost when it is not used.

**Assumption to measure:** in the interpreter, the cost of `LDAPR/STLR` compared with per-step decoding is small (nativeps5 measured +9.7 % CPU in *translated* code, where it weighs much more). It must be confirmed with the benchmark in §6.

### 4.5 Real waits, APC and alertable

- Every synchronizable `KObject` carries a list of waiters. `NtWaitForSingleObject/MultipleObjects`: it is checked under the objects lock; if not satisfied, the thread registers as a waiter and sleeps on **its own** condvar with the timeout converted to the host clock (or to the virtual clock in `serial`). `NtSetEvent`, `NtReleaseSemaphore`, `NtReleaseMutant`, the end of a thread and the closing of a process wake the appropriate waiters (manual event: all; auto event and semaphore: as many as fit; `WaitAll`: only if all objects are satisfied at once, checked under the lock).
- Abandoned mutex: if a thread exits while owning it, the next one to take it receives `STATUS_ABANDONED_WAIT_0 + i` (`0x80`), as on Windows.
- `RtlEnterCriticalSection` and `SRWLock`/`WaitOnAddress`/`RtlWaitOnAddress`: a table of addresses → list of waiters (which is what `ntdll` does on top of *keyed events*). The fast path is done by the guest code itself with `lock cmpxchg`, which is now actually atomic.
- **APC:** per-thread queue. `NtQueueApcThread` enqueues and, if the target is in an alertable wait, wakes it; the wait returns `STATUS_USER_APC` (`0xC0`) after running the APCs on that thread with `CallGuest` (the same scheme that already works on x86, `docs/sintomas.md`, `QueueUserAPC` row). `NtTestAlert` drains them. `NtAlertThread` wakes without an APC.
- `Sleep`/`NtDelayExecution`: really sleep in `concurrent`; advance the virtual clock only for that thread in `serial` (like x86 today: "`Sleep` only puts the calling thread to sleep").

### 4.6 Virtual clock versus real clock

- `serial`: the clock keeps coming from steps (global, deterministic). When **all** live threads are sleeping or waiting, it jumps to the nearest deadline (a rule the x86 already tests).
- `concurrent`: the host's real clock (`mach_continuous_time` converted to 100 ns for QPC, `GetTickCount`, `InterruptTime`). With real threads, one thread's steps no longer say anything about time. AoM's anti-tamper already compares against the host's real time (`c74f5ba`), so nothing changes for it.
- `KUSER_SHARED_DATA` in `concurrent`: a host thread refreshes it every 1 ms (Windows does it every 15.6 ms, or 1 ms with `timeBeginPeriod`), writing `High1Time` → `LowPart` → `High2Time` with *release*, the protocol readers already respect.
- **Known risk:** Sims 2 taught us that an audio thread with a clock tied to the interpreter eats the CPU (`docs/sintomas.md`). With a real clock the opposite happens: if the interpreter cannot mix FMOD in time, the audio cuts out. Threads do not fix that; tier-1 translation does. Meanwhile, it is measured.

### 4.7 Creating and terminating a thread

1. `NtCreateThreadEx`/`CreateThread`: under the objects lock, reserve stack and TEB, copy the `.tls` template, fill the TEB, create the `KObject::Thread`, write `CLIENT_ID`. With `CREATE_SUSPENDED` (flag `1`) the `pthread` is born asleep on its condvar.
2. The `pthread` starts in a host function that sets `t_cur`, and unless `THREAD_CREATE_FLAGS_SKIP_THREAD_ATTACH` (`2`) is given it calls the TLS callbacks with `DLL_THREAD_ATTACH` (`2`) (`RunTlsCallbacks(2)` already exists) and the `DllMain` of any guest modules, under the *loader lock*.
3. It enters the start routine with `RCX = parameter`, `RSP` aligned to 16 with the return address on an "end of thread" sentinel. **To verify:** on Windows the thread starts at `ntdll!RtlUserThreadStart(start, param)`; if the anti-tamper looks at the initial RIP or the stack frame, it has to start there (the synthetic ntdll can export a stub with that name).
4. On returning to the sentinel, or on `NtTerminateThread`/`RtlExitUserThread`: `DLL_THREAD_DETACH` (`3`), exit code, object signaled, waiters woken, mutexes abandoned, stack and TEB freed when the last handle is closed.
5. `NtTerminateThread` on **another** thread: requested through an atomic flag, and the target terminates at its next safe point (§4.8).
6. `NtSetInformationThread(ThreadHideFromDebugger)`, priority and affinity: accepted; priority is translated to host QoS (nativeps5: GPU threads with high QoS, −6 % frame time). Thread name (`SetThreadDescription`) → `pthread_setname_np`, useful in Instruments.

### 4.8 `SuspendThread`, `GetThreadContext`, `SetThreadContext`

Do not use Mach's `thread_suspend`: it would freeze the host thread in the middle of a shim with a lock held. Instead, **safe points**: the interpreter checks a per-thread atomic flag every time it leaves a jumping instruction (or every N steps) and on every entry into a shim. `NtSuspendThread` increments the counter and waits for the target to park at its safe point and publish its `X64CpuState`; `NtGetContextThread` reads that copy (debug registers `Dr0-Dr7` at zero: there is no debugger, which is what the anti-tamper wants to see); `NtSetContextThread` replaces it and the thread continues with it when resumed. A thread blocked in a wait is already at a safe point. For when there is translated ARM64 code: safe points at function entries and backward jumps, plus a host PC → guest RIP table (VIvid's contract, `docs/vivid-estudio.md` item 8).

### 4.9 Per-thread exceptions

`DeliverException` builds `CONTEXT` + `EXCEPTION_RECORD` on the stack of the thread that faulted and continues in its `KiUserExceptionDispatcher`. VEH shared under a reader-writer lock; nesting (`dispatches`, `active`) moves to `X64Thread`. Two threads hitting the same encrypted function at the same time: both receive `#UD` and the anti-tamper's handler deals with it, as on Windows. Today there is no cache to invalidate: the interpreter reads the new bytes on the next step. Intel does not guarantee either that another core sees modified code without a serializing instruction (SDM vol. 3, §8.1.3, cross-modifying code), so reading fresh bytes on every step is at least as strong as the hardware.

### 4.10 Translation cache (for when the x64 tier-1 arrives)

It does not exist today, but the thread design must leave room for it:

- **Shared across threads**, not per thread (FEX, Box64, QEMU and Rosetta share it: the code is the same, and translating twice costs memory and CPU). Lock-free lookup (a table with atomic pointers), insertion under a mutex. Each thread can have a small L1 cache of the most recent addresses.
- **Per-page invalidation, never total** (Metal Horizon). Triggers: `NtProtectVirtualMemory` making a page with translations writable, `NtFlushInstructionCache` (AoM calls it right before jumping into the decrypted code) and a write fault on a protected code page. The entries of that page are marked invalid with an atomic; their memory is freed only once every thread has passed through a safe point (epoch-based reclamation: each thread announces "I no longer use anything old", and the old stuff is deleted once all of them have announced it).
- Keyed by the hash of the decrypted bytes (already in `KANBAN.md`, tier-1).

---

## 5. Step-by-step plan

Each step ends with `cmake --build build -j && ctest --test-dir build --output-on-failure` green and the AoM run reaching the same number of steps or more.

| # | Step | What it unblocks | Done when |
|---|---|---|---|
| 1 | **Per-thread context without threads:** `X64Thread` + `thread_local t_cur`; move `cpu_`, local `steps_`, `CallGuest`, syscall state and exception nesting into the thread. `Interp` takes `t_cur->cpu` | Nothing visible; prepares everything | `ctest` unchanged; AoM reaches the same 277,831,813 steps |
| 2 | **Per-thread TEB, stack and TLS**, still without running them: `NewGuestThread` builds the TEB, the stack and the `.tls` copy of the new thread | Correct data for step 3 | Test: the new thread's TEB has Self, limits, id and `ThreadLocalStoragePointer[0]` different from the main one |
| 3 | **One `pthread` per thread + run token (`serial`)**, condvar waits, per-thread `Sleep`, clock jump when all sleep, thread exit with an exit code, waiting on a thread handle, `DLL_THREAD_ATTACH/DETACH` | **AoM stops halting at the first infinite wait** on one of its threads | Tests: producer/consumer with an event, `WaitAll`, recursive and abandoned mutex, semaphore, timeout; two identical runs give the same log step by step. AoM gets past initializer #15 with the anti-tamper's 2 threads alive |
| 4 | **Suspend, context and APC:** safe points, `NtSuspend/ResumeThread`, `NtGet/SetContextThread`, `NtQueueApcThread`, alertable, `NtTestAlert`, `NtTerminateThread` on another thread | Whatever of this the anti-tamper or PlayFab use | Tests for each syscall; a suspended thread does not advance a single step |
| 5 | **Fine-grained locks** from §4.2 (heap, virtual memory, objects, loader, trampolines, VEH, log). Still in `serial` | Making it safe to release the token | Review: no shared data without a lock; TSan over the step 3 tests in a test mode that releases the token |
| 6 | **Biased memory** (`host = guest + base`, already on the board) | Memory access with no lookup and no races | Same steps in AoM; measure steps/s before and after |
| 7 | **LSE atomics for `LOCK`/`XCHG` + acquire/release `Load`/`Store` + `GuestSyncPoint`** (template per mode) | Correctness under concurrency | *Litmus tests* (message passing, store buffering, IRIW) in `tests/`: zero TSO-forbidden results in 10⁶ iterations; a counter with `lock xadd` from 8 threads gives the exact total |
| 8 | **`concurrent` mode:** no token, real clock, `KUSER_SHARED_DATA` refreshed by a host thread, `SetThreadsRunConcurrently(true)` | Performance: AoM threads on several cores | AoM reaches the same point as in `serial`; Time Profiler shows several interpreter threads on different cores; `docs/medicion.md` metrics |
| 9 | **Multithreaded D3D12 bridge** (lock per device/queue first) | AoM rendering on its threads | Test: two threads record lists and one queue executes them, with TSan |
| 10 | (With tier-1) **shared cache with per-page invalidation and epochs** | Translation without the interpreter | Test: one thread rewrites a function while another calls it; the second sees the new code after `NtFlushInstructionCache` |

The minimum that unblocks AoM is steps **1 to 3**. Step 4 depends on what the game asks for (it can be moved earlier if the anti-tamper suspends threads). From 5 onward it is performance.

---

## 6. How to test it

- **Synthetic unit tests** (hand-assembled x64, like today's) in `serial`: each primitive from §4.5, thread creation and exit, per-thread TLS (`__declspec(thread)` different on two threads), TLS callbacks with `reason = 2/3`, APC, suspend, context.
- **Determinism:** the same run twice in `serial` produces the same `ImportLog` and the same number of steps per thread. A test compares them.
- **ThreadSanitizer (TSan, a clang tool that detects races at runtime):** a CMake preset with `-fsanitize=thread` for the multithreaded tests in `concurrent`. It detects races in the **executor** (C++), not in guest memory (which is raw memory and must also allow legal x86 races).
- **Memory-ordering litmus tests** (step 7): x86 in the guest, counting TSO-forbidden results. The nativeps5 and FEX pattern.
- **Stress:** 64 threads with `CRITICAL_SECTION`, `SRWLock`, `WaitOnAddress` and `InterlockedIncrement` for 10⁸ steps; the total must add up.
- **Real AoM:** each step of the plan records in `aomretold-mac/KANBAN.md` how far it gets and with how many live threads (`MACKY_TRACE_THREADS=1`, the same name as on x86).
- **Performance** (step 8): `docs/medicion.md`, plus steps/s per thread and total CPU. Without a measurement, nobody claims it performs.

---

## 7. Risks

| Risk | Likelihood | Mitigation |
|---|---|---|
| **Hidden races in the executor** (the code assumes one thread in many places: memory's `last_`, `handlers_gen_`, `next_handle`, the D3D12 bridge, `static`s in shims) | High | Steps 1, 5 and 6 before releasing the token; TSan; review rule "no mutable `static` in shims" |
| **Loss of determinism** in production: a bug that only shows up sometimes | High (unavoidable in `concurrent`) | `serial` mode reproduces the logic; if a bug only shows up in `concurrent`, it is a memory-ordering or locking bug: litmus + TSan. Record the mode in every report |
| **Harder debugging:** `MACKY_TRACE_*` interleaves threads | Medium | A `[tid]` prefix on every line; per-thread buffers |
| **Thread-sensitive anti-tamper:** expects its watchdog thread to run at a certain cadence, looks at `RtlUserThreadStart`, lists threads with `NtQuerySystemInformation` or suspends them | Medium | Disassemble `0x1437afe08` and `0x1437abd74` before step 3 (a small task); make `SystemProcessInformation` list the real threads (today `procs[2].threads` only has the main one, `x64_shims_crt.cpp:355`) |
| **Cost of software TSO** in the interpreter and later in translated code | Medium | Template per mode; per-function relaxation list; if Apple opens the TSO bit, use it |
| **Audio with a real clock and a slow interpreter** (FMOD not keeping up with real time) | Medium | It is a CPU performance issue, not a threading one: tier-1. Meanwhile, `serial` keeps the virtual clock |
| **Many engine threads spinning** (`yield`, *spin-wait*): nativeps5 saw 70 % of the CPU in waits and `yield` | Medium | `NtYieldExecution` → `sched_yield` with *back-off*; `pause` → host `yield`/`wfe`; measure with Instruments |
| **Unaligned atomics crossing 16 bytes** | Low | Striped lock + a warning in the log |
| **Deadlock between host locks** | Low | Fixed order from §4.2; never a lock held while guest code runs |

---

## 8. Confirmed and assumed

**Confirmed (read in the code or in the repo's docs, or in a cited public source):**

- x64 today registers threads and does not run them; waits advance the clock or stop (`x64_shims_crt.cpp`).
- `LOCK` is ignored (`x64_hybrid.cpp:1879`); the interpreter's memory access is centralized in `Load/Store` (`:302-319`); `Arg`/`SyscallArg` read the single `cpu_`.
- There is no x64 translation cache; the interpreter decodes from memory on every step.
- AoM creates 2 threads with `NtCreateThreadEx` in the anti-tamper (`aomretold-mac/KANBAN.md`).
- x86 uses cooperative threads with fibers and a TEB page swapped at `kTebBase` (`x86_hybrid.hpp`).
- x64 windows already have per-thread queues and the concurrency switch.
- nativeps5: software TSO with `LDAPR/STLUR` and its measured costs (`docs/nativeps5-estudio.md`).
- macOS does not expose the chip's TSO mode to non-Rosetta processes: there is no public API; only a third-party kext (TSOEnabler) and an unanswered question on Apple's forums.
- FEX uses LRCPC (`LDAPR`/`STLR`) for normal loads and stores and patches unaligned accesses (LKML thread from 2025-2026).

**Assumed or to be verified:**

- ~~`0x2710` is a 10 s interval for a watchdog thread.~~ Ruled out, see §10.1 [C].
- ~~AoM's anti-tamper does not depend on `RtlUserThreadStart` or on suspending threads.~~ Confirmed in §10.1 [C].
- The cost of acquire/release in the interpreter is small compared with decoding (not measured).
- That the test Mac has LRCPC/LSE2 (the M line has them according to ARM's documentation and what FEX assumes; confirm with `sysctl hw.optional.arm.FEAT_LRCPC` and `FEAT_LSE2`).
- The details about Wine/CrossOver (msync), Box64 (`STRONGMEM`) and QEMU (MTTCG) come from public knowledge and were not re-read in this session.
- How many threads AoM uses in game and which primitives (to be known in step 3 with `MACKY_TRACE_THREADS`).

---

## 9. For x86 (`X86HybridExecutor`)

Do not migrate yet. When a Sims 2 measurement shows that a saturated core limits the frame:

1. The TEB swapped at `kTebBase` does not work with concurrency: each thread needs its TEB at its own address and a per-thread `fs` base (the lifter already lowers `fs:[off]`; we need to check whether it assumes a fixed `kTebBase`).
2. Fibers go away: each guest thread already has its `pthread` and its host stack.
3. Reuse the step 3 core (thread table, condvar waits, APC, `serial` token), which already replicates what x86 learned in `docs/sintomas.md`.
4. The `macky_recomp` ARM64 module needs `lock`/`xchg` as LSE and the `GuestSyncPoint` model (nx2apple-estudio §2.4), plus acquire/release on accesses not proven private.

---

## 10. Implemented: steps 0 to 3 (2026-12-06, branch `x64-guest-threads`)

### 10.1 Step 0: the anti-tamper's two threads [C]

Disassembled by running them (their code is encrypted on disk) with an instruction trace:

- **Neither goes through `RtlUserThreadStart`.** The first instruction of each one is already encrypted: the thread starts with a `#UD` that the `Wow64PrepareForException` hook (`0x143896b99`) decrypts instruction by instruction into 0x20-byte slots of the RWX page `0x147140300+`. That is why **exceptions have to be per-thread from the very first step** (nesting and counting in `X64ExceptionState::PerThread`).
- In 3 M steps: **no `SuspendThread`, no `GetThreadContext`, no `NtQueryInformationThread`, no debug registers.** Step 4 is not a requirement of the anti-tamper.
- **Thread A, `0x1437afe08` (param 0):** a loop that waits on event `0x124` with a 2 s timeout, works under SRW `0x1453d6790` (with an xorshift at `0x1437ade78`), creates its own event (`0x138`) and waits on it for 125 ms, polls events `0x12c` and `0x130` (timeout 0) and resets them. Later it asks for `NtQueryPerformanceCounter` (syscall 0x18, not yet implemented, from the gadget at `0x4000106f0`).
- **Thread B, `0x1437abd74` (param `0x2710`):** heartbeat. It waits on event `0x120` for 1.5 s: if signaled, it exits; with `STATUS_INVALID_HANDLE`, it exits; on timeout it calls `0x1437b0b08(0x2710)`, which walks check records (interval `+0x28` = 60,000 ms, deadline `+0x30`, event `+0x38`) and does two `NtSetEvent` per heartbeat (measured; on `0x12c`, `0x124` and `0x130`). **`0x2710` (10,000) is not the loop period** (that is 1.5 s): it is stored in `-0x19(%rbp)` and loaded into `r12d` at `0x1437b2794`, with no use on the observed path.
- The two *workers* from `0x1425d19f0` (ids `0x1008`, `0x100c`) also run now; they use `std::mutex` (`msvcp140!_Mtx_lock`).
- **Verified in a second session [C]** (integrated branch under test with the CPU topology from `main`, `09b533e`, and the main thread put to sleep for N virtual seconds in `_create_locale`): at 30 virtual seconds thread B has done 20 heartbeats (`NtWaitForSingleObject` x21, `NtSetEvent` x40: two per heartbeat) and A is still in its loop; at ~64 virtual seconds B has done 41 heartbeats and **thread A stops the run with syscall `0x18` (`NtQueryPerformanceCounter`, not implemented) at the gadget `0x4002106f0`**, after 10.85 M of its own steps and right after its first `__stdio_common_vswprintf_s` + `RtlAllocateHeap`: it is the 60,000 ms check. That is the next wall for the threads, once the main thread advances ~60 s of virtual clock (≈ 6·10⁹ steps at 100 steps/µs, or fewer if it sleeps).

### 10.2 Final design

- **Per thread (`struct X64Thread`):** CPU, steps, `CallGuest` nesting, pending syscall/stop state, TEB (`kTebVa - 0x2000 * index`, `ClientId.UniqueThread` = `gs:[0x48]` = `GetCurrentThreadId`), stack with a guard page (`VirtualAlloc`, the PE's reservation), a copy of `.tls` at `TEB+0x1000` with `ThreadLocalStoragePointer` pointing to it, `TlsAlloc` slots in each TEB, last error in the TEB, suspend count, exit code, wait predicate. `thread_local X64Thread* t_cur` behind `Cpu()`, `Arg()`, `SyscallArg()` and `Teb()`; the shims' signatures do not change.
- **One host `std::thread` per guest thread, with a serial token:** only one thread interprets at a time (`sched_mu_` guards `running_`; each thread sleeps on its own condvar). *Round robin* turns in creation order; the token is released on every wait, `Sleep`/`NtDelayExecution`/`NtYieldExecution`/`SwitchToThread` and every `kThreadQuantum` = 100,000 steps.
- **Waits = predicates** evaluated by whoever holds the token (`BlockCurrentThread(ready, infinite, micros)`); they consume the object when satisfied. The `KObject`s, `NewHandle`, `CloseHandle` and the three `X64HandleOps` lambdas stay as they were.
- **Virtual clock in `serial`:** global steps / 100 = µs; if all are sleeping, it jumps to the nearest deadline. If nobody can wake anybody: `X64StopReason::Deadlock` (the main thread reports it; previously it was the "would block forever" stop).
- **Thread exit** (`return`, `ExitThread`, `_endthreadex`, `RtlExitUserThread`, `NtTerminateThread` on itself): `DLL_THREAD_DETACH` to the TLS callbacks, signals the thread object with its exit code and abandons its mutexes. On creation: `DLL_THREAD_ATTACH`. `CREATE_SUSPENDED` and `NtResumeThread`/`ResumeThread`.
- **Primitives that now really block:** `CRITICAL_SECTION`, SRW, `InitOnce`, `WaitFor*`/`NtWaitFor*`, Win32 condvars (`SleepConditionVariableSRW/CS`, `Wake*`) and msvcp140's (`_Mtx_*`, `_Cnd_*`, `_Thrd_sleep_for`, `_Thrd_yield`), with a ticket-based condvar model (`State::condvars`).
- **`MACKY_THREADS=serial`** by default; `concurrent`: section 12. The AoM runner with a window (`test_x64_hybrid aom`, `MACKY_X64_AOM_WINDOW`) picks `concurrent` when the variable is not set (12.2b).
- **Counters readable from another thread (relaxed atomics):** `StepsExecuted()` / `TotalSteps()`, `LastRip()`, `LastThreadId()` and `ProbeLive()` → `ProbeSnapshot{total_steps, last_rip, last_thread_id, live_threads}`.
- **ThreadSanitizer:** `cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS=-fsanitize=thread` and `build-tsan/test_x64_hybrid threads` (only the thread tests, including a host probe that reads `ProbeLive()` while they run). It needs `libSDL3.dylib` next to the executable (`docs/sintomas.md`, the TSan and `sdl2-compat` row).
- **Memory under TSan (2026-12-24):** each `test_x64_concurrent` process reached about 70 GB (TSan shadows the guest address space and frees it slowly). Six at once on a 24 GB Mac filled the compressor and macOS panicked (`watchdog timeout`). Run **one process at a time**, one test per process (`ONLY=<name>`, 1 round), with a watchdog that kills it past a few GB; never in parallel, and never beside a game run.
- **`SetThreadsRunConcurrently(true)` stays off in `serial`:** the cross-thread `SendMessage` loop (`sm->Wait(5)`) and user32's `GetMessage` wait on host condvars *while holding the token*. It is turned on in step 8 (`concurrent`) or when those waits go through `BlockCurrentThread`.

### 10.3 AoM

Before: 369,303,088 steps, stopping at `GetLogicalProcessorInformation`. Now: **369,545,890 steps** in total, same stop (`kernel32!GetLogicalProcessorInformation` from `0x1430580b5`, initializer #28, unrelated to threads). The main thread does exactly the same 369,303,088 (+21 from the TLS callbacks); the four secondary threads run and end up blocked: the two *workers* on their events (`0x100`, `0x104`), thread A on event `0x124` (2 s) and B on `0x120` (1.5 s). 82 `#UD`s are delivered (26 from the main thread, the rest from the threads as they get decrypted). Speed does not change (≈ 15 M steps/s).

**Rebased onto `main` `dd4aaae`** (CPU topology, UCRT locales, `LdrLoadDll`...): **388,674,719 steps** in total; the main thread does **388,431,938** (the 388,431,917 from `main` + 21 from the TLS callbacks) and stops first, as in `main`, at `iphlpapi!GetAdaptersInfo` (2028/7,109 of `_initterm`, initializer `0x140113d84`), at **3.89 s** of virtual clock (100 steps = 1 µs). 92 `#UD`s (36 from the main thread), 72 distinct addresses. The four secondary threads stay blocked as above: the anti-tamper's started at ~2.74 virtual seconds (step 274 M), so their first deadlines (B at ~4.24 s, A at ~4.74 s) have not arrived yet; thread A does not reach `NtQueryPerformanceCounter` before the main thread stops (that happens around 60 virtual seconds).

**`NtQueryPerformanceCounter` (syscall 0x18) implemented** on the virtual clock (10 MHz, like `QueryPerformanceCounter`). Experiment with the main thread asleep for 300 virtual seconds in `GetAdaptersInfo` [C]: thread A passes its 60 s check (7 `NtQueryPerformanceCounter`, `SystemFunction036`, `malloc`/`memcmp`) and the anti-tamper creates more threads (`0x14378dc1c`, which exits; `0x1437a5c98`, and others that wait on event `0x138`). The run stops at **`kernelbase!TerminateThread`** (import without a shim, 441,331,712 steps): terminating another thread is step 4 of the plan, and that is the next wall for the threads once the main thread advances.

## 11. Audit for `concurrent` (2026-12-22, lote 124, branch `feat/x64-concurrent-threads`)

Sections 4 to 7 predate the native translator (lotes 100+). This is the same question asked of today's code: what do guest threads share, what protects it, and what breaks once two of them run at the same time. [C] = read in the code, [M] = measured.

### 11.1 What is shared

Today one rule protects everything: only the token holder runs guest code, interpreter, hooks or shims (`sched_mu_` only guards who holds it).

| Structure | Where | What breaks without the token |
|---|---|---|
| Memory map `segs_`, its `last_` cache | `X64GuestMemory` | Readers during `Map` / `Unmap`; `last_` is written by every read. Freed host memory under a reader |
| Windows: 8 per thread (`X64State::win`), 4,096 shared (`NativeModules::windows`) | `x64_native.cpp` | The shared table tears. Worse: translated code keeps using a window after `Unmap`, a new guard page, `ResetWriteWatch` or a page made writable. The epoch is only looked at on the next hook |
| Guest accesses | `mx_ld*` / `mx_st*`, interpreter | No x86 order on ARM64; `LOCK` and `XCHG` were a plain load and store |
| Heap `heap_free_`, `VirtualAlloc` regions, guard pages, dirty pages | `x64_hybrid.cpp` | Plain containers |
| `KObject`s, handle table, critical sections, SRW, condvars, `_Mtx_*`, `InitOnce` | `x64_shims_crt.cpp` | Their state is read, tested and written in separate steps. Predicates consume objects |
| Trampolines (`trampolines_`, a vector) | `x64_hybrid.cpp` | `DispatchImport` holds an element while the shim runs; `GetProcAddress` on another thread can move it |
| Loader lists, export views, guest DLLs, TLS templates | `x64_hybrid.cpp`, `pe64_loader.cpp` | Plain containers and guest lists relinked in several steps |
| Exceptions, self-decrypting code | `x64_exceptions.cpp` | State is already per thread. The code pages are not: another thread may be running the function being decrypted |
| Verification: `NativeModule::state`, `code_epoch`, `page_writable` | `x64_native.cpp` | Translated code reads `state` (`fn_ok`) without a hook |
| Hook results: `native_->pending`, `native_stop_`, `nested_abandoned_`, `stats` | `x64_native.cpp` | One slot for all threads: one thread would rethrow another's exception |
| D3D12 bridge | `x64_d3d12_bridge.cpp` (owner: `dx-dxgi-d3d12`) | No lock on the guest side: command lists, descriptor heaps, live-heap list. Completion handlers already use atomics |
| WASAPI | `x64_shims_wasapi.cpp` | The ring has one producer (guest) and one consumer (device), with atomics: correct as it is. Stream objects are plain |
| Winsock, WinHTTP, thread pool, user32 | their shims | Several have a mutex of their own against *host* threads, none covers all their state |
| Clock | steps / rate, jumps when all sleep | Steps of several threads add up faster than time, and "all asleep" is no longer a moment anybody owns |
| Shutdown, stops, termination, suspension | `StopThreads`, `ReportThreadStop` | All assume that every other thread is parked at a safe point |

About 45 places outside the scheduler block, yield or run host work. They already tolerate another thread running meanwhile, and any `CallGuest` can already lose the token at a quantum.

### 11.2 Order: one executor lock first, not the lock per structure of section 4

Locks per structure (loader, objects, memory, heap, trampolines) mean auditing ~40,000 lines of shims before the first run, for 3.5 % of the time. Where the time goes at the menu [M, lote 123 `s7.txt`]: translated code 68.6 %, windows 9.2 %, interpreter and loop 7.1 %, AppKit 5.1 % (host main thread), imports 3.5 %, hooks 3.2 %.

So `concurrent` is staged:

1. **Translated code runs without any lock**, with the two paths it uses most: window hits and calls into verified functions. **Everything else (interpreter, shims, syscalls, scheduler) runs under one lock**, which takes the place of the token. The shims keep today's guarantee unchanged.
2. Later, by measurement, take hot functions out of that lock.

Rules that make it sound:

- **Restricting memory is a shoot-down.** Whoever unmaps, guards, re-arms a write watch or makes an image page writable holds the lock, sets the budget of every thread in translated code to 0 and waits until each one has left it. Every loop and every function entry checks the budget, so the wait is short. A thread that needs the lock inside a memory hook does not sleep on it: it backs out to a safe point.
- **Out of translated code = safe point:** registers are in `X64Thread::cpu`. Suspend, terminate, end of run and shutdown use the same mechanism.
- **The lock is a full barrier**, like the interlocked operation inside the Windows primitives.
- **Waits** keep their predicates, evaluated under the lock by whoever may have changed them. Each thread sleeps on its own address.
- **The clock is the wall clock**, and nothing jumps.

### 11.3 Realistic gain

With ~18 % of guest time under the lock, Amdahl's bound is ~5.5x. The longest thread also limits: the main thread uses ~20 ms per frame and the busiest of the six workers ~25 ms of the ~190 ms. Lock contention, memory-hook misses and dependencies between main thread and workers take their part. **Estimate: 2x to 4x (10 to 20 frames/s).** Not measured yet.

The other lever is the speed of one thread: ~163 M x86 instructions/s, ~25 cycles each, mostly address translation. It multiplies with this one and does not replace it: 59 % of the time is in six workers that take turns. Order kept: threads first, then address translation.

### 11.4 Memory order (stage B, done)

- **Emission:** acquire loads (`LDAPR`) and release stores (`STLR`), as in KB `nativeps5/cpu-translation-and-runtime#memory-ordering-x86-tso-on-arm64`. They fault across 16 bytes, so those accesses are plain plus a barrier. 16-byte vectors are two ordered halves when 8-byte aligned.
- **No stack exemption.** That same KB section measured that treating `rsp` / `rbp` accesses as private is unsound.
- **`LOCK` and `XCHG`** are LSE atomics in translated code (`cmpxchg` no longer goes through the step hook) and a compare and swap in the interpreter, which repeats the instruction if it loses. A `CASAL` that fails is not a barrier on ARM64, so a `DMB` follows it.
- **Cost [M]:** in the FMOD mixer (probe, 64 instances, 5 runs each) about +4 % host instructions per guest instruction and between +1 % and +7 % cycles, inside the noise of the runs. In a copy loop, a barrier per vector was ~14 times slower than two ordered halves (17-18 ms against 1.25 ms), which decided the vector form. One module serves both modes.
- **Known gap:** a locked operand that crosses 16 bytes (split lock) is not atomic. The interpreter runs it as a plain load and store.
- **Tests:** `x64_memory_order` runs litmus tests over the module prelude, with the unordered build as a control that must fail. `x64_certify` compares every `LOCK` form with Rosetta.

## 12. `MACKY_THREADS=concurrent` (stage C, lote 124)

Code: `src/x64_recomp/x64_concurrent.cpp`, the hooks in `x64_native.cpp`. `serial` stays the default and takes none of these paths.

### 12.1 How it works

- **Executor lock** (`exec_lock_`, a word plus a queue of sleepers, with a short spin): held by whoever runs anything but translated code. The host holds it outside `Run`, so tests and the loader need no change.
- **It is fair past 1 ms.** A sleeper takes microseconds to wake up and loses the lock again and again to threads that are awake: a 200 us sleep took over a second among four interpreted threads. A release therefore wakes only the oldest sleeper, and gives it the lock directly once it has waited 1 ms. (A first version made everybody else stand back instead and woke them all at each release: with 40 threads it fell to 3,000 locks per second and the game stood still.)
- **Time-critical threads go first.** A thread at `THREAD_PRIORITY_TIME_CRITICAL` (an audio mixer) stays awake for up to 200 us while the others do not try, and enters the queue at its front; a release then gives it the lock. The others still get it after 10 ms.
- **`in_native`** is set only with the lock held (`EnterGuestCode`) and cleared at a safe point (`LeaveGuestCode`). **`StopNative`** sets `poke` and a zero budget and waits for every `in_native` to clear. Translated code re-reads the budget at every check (`MX_BUDGET`).
- **Without the lock:** the code itself, its memory windows (a table of 4,096 per thread since lote 129, 12.2e; before, 8 with a second level behind a call) and direct calls into verified functions. **With it:** a window miss (walks the memory map), a stepped instruction, any other call. Writable pages of the image have a small cache of their own (1,024 pages per thread), because each write there is also compared with the functions the thread is running.
- **Inline imports** (`x64_shims_inline.cpp`, `X64InlineCall`): pure functions (libm, `towlower`, string and memory primitives, `GetCurrentThreadId`), `QueryPerformanceCounter` and `_Query_perf_counter` (the real clock at 10 MHz, the one `rdtsc` and the shims read) and the uncontended path of `CRITICAL_SECTION`, `SRWLOCK` and `_Mtx` run from the call hook without the lock, reaching guest memory under the rules of translated code. One that cannot be sure of the shim's answer returns false before any side effect and the shim makes the call. `MACKY_X64_INLINE_IMPORTS=0` turns them off. An inline version belongs to its handler: replacing the handler, or `Reset`, empties the table.
- **Guest lock words** change only through `x64_guest_locks.hpp`, in shims and inline alike: one atomic operation decides the owner.
- **Waits for a guest lock carry its address** (`BlockCurrentThread(..., key)`); who frees it calls `WakeKey`, and nothing else looks at them. A waiter counts itself in `key_waiters_` before its last look, and who frees looks there afterwards, both sequentially consistent, so no wake is lost. Before this, every `LeaveCriticalSection` evaluated some 40 waits (475 ms of lock per second in AoM after its splash).
- **A memory hook never sleeps on the lock**: it tries for a moment and otherwise gives the access to the step hook, which waits at a safe point.
- **The code epoch is sampled before asking for the lock.** Another thread can rewrite the code while this one waits for it, and the frame below must then be abandoned. (`x64_concurrent` "rewritten code" fails without this.)
- **Waits** (`BlockConcurrent`): the predicate runs under the lock. `WakeReady` looks at the waits after each syscall and import, except those that cannot satisfy one (`X64NeverWakes`), and wakes the threads whose wait is over. Each also looks again on its own every 100 ms; if that finds it ready, the counter `late_wakes` goes up: it means a missing wake, and it must stay at 0. Waits that the host ends are polled every 500 us, as in `serial`.
- **No system calls in that scan.** A pending overlapped receive arms a one-shot `kevent`; a host thread (`RecvWatch`, `x64_shims_ws2_32.cpp`) sets a flag when there is something to read, and the next look at the waits collects it. Since every guest thread may be blocked, it also calls `HostEvent`, which unparks one of them to do that look. It only unparks: predicates and pollers touch guest memory and belong to guest threads. While a receive is pending, threads that all wait are not a deadlock. `serial` asks the sockets each time, as before.
- **Long stretches in the interpreter** give the lock away every ~1,000 instructions if somebody wants it, and wait until the other has it. Otherwise the same core wins it again.
- **Clock:** real time. `Sleep` really sleeps, and nothing jumps.
- **Suspend, terminate, end of run, shutdown** use `StopNative`. Threads still unwind one at a time.
- **Diagnostics:** `MACKY_X64_WAIT_TRACE=<s>` prints each thread, what it waits for and return addresses on its stack (both modes). `MACKY_X64_LOCK_TRACE=<s>` prints the imports that take the lock, by calls and by time (the time includes waits inside the import). `MACKY_X64_WAKE_TRACE=1` adds `[perf] x64 wake scan` to `MACKY_PERF_LOG`: time the lock is held, scans, waits asked, and the socket calls inside them.
- **`[perf] x64 threads`** (with `MACKY_PERF_LOG`): threads at once in translated code, threads waiting for the lock, locks and shoot-downs per second. **`[perf] x64 lock users`**: who takes it (imports, entries to translated code, single steps, window misses, abandoned frames) and what ran without it.

### 12.2 Known gaps

- Split locks (11.4).
- A function on a writable page that another thread rewrites with plain stores keeps running its old bytes until its next entry. On x86 that needs a serializing instruction too.

### 12.2b Measured in AoM Retold (2026-12-23, lote 125)

Menu, online and complete. Same module, profile copy, 3024x1964 window and built-in display, no traces, `MACKY_PERF_LOG` and one capture every 200 frames. Menu frames only.

| Run | Mode | Power | Frames/s | Seconds | Median of p50 | Worst frame | Underruns after first sound |
|---|---|---|---|---|---|---|---|
| 7 (a) | `serial` | mains | 4.63 | 263 | 208 ms | 958 ms | 0 |
| 8 (a) | `concurrent` | mains | 7.95 | 272 | 119 ms | 367 ms | 1 |
| 9 (a) | `concurrent` | mains | 7.72 | 171 | 122 ms | 384 ms | 3 |
| 10 | `concurrent` | mains | 7.72 | 262 | 116 ms | 386 ms | **0** |
| 11 | `concurrent` | mains | 7.91 | 151 | 122 ms | 391 ms | **0** |
| 12 | `serial` | battery | 4.23 | 131 | 234 ms | 424 ms | 0 |
| 13 | `concurrent` | battery | 7.28 | 201 | 121 ms | 584 ms | **0** |

(a) Before time-critical threads went first for the lock; nothing else differs. The clock follows the mode (`serial` deterministic, `concurrent` real time), so the same second of the camera tour is not the same frame. The scene turns violet and back on its own cycle: `serial` gets there too, about 5 minutes after the menu appears.

- **`concurrent` is about 70 % faster than `serial`** on either power source. `serial` stays the default of the executor; only the AoM runner with a window picks `concurrent`. No match has been tried in it yet.
- What turned it around, against lote 124 (3.2-3.4 frames/s, without a display): the instructions still stepped (each one a lock), the jumps between the chunks of a split function (each one abandoned every native frame), and the clock read under the lock.
- Audio: one `VADDSUBPS ymm` in an FMOD filter was stepped 350,000 times per second in bursts of 40 s (458 underruns in a run). Translated, 1 to 3 underruns were left, because the mixer queued like any thread: p99 9.5 ms of its 10.7 ms. At the front of the queue: p99 1 ms, 4.4 ms in those bursts.
- **What limits it now:** 2.0 threads in translated code and 2.9 waiting for the lock; 215,000 locks per second, 23 % contended: 85,000 imports, 75,000 entries to translated code, 32,000 abandoned frames, 25,000 window misses, 2,000 single steps.
- Half of those entries and most of the abandoned frames are the anti-tamper: in a profile of the menu it raised 2.3 M exceptions, each 33 interpreted instructions, 3 entries and 2 abandoned frames, all with the lock held or asked for. The rest of the abandoned frames are switches whose bounds are not in the chunk before (`0x141b980fb`, `0x141b73518`).
- **Next step** (for the menu; the benchmark says otherwise, 12.2c)**:** the exception path of the anti-tamper (deliver and resume without unwinding the native frames), then the descriptor handle getters, `GetGPUVirtualAddress`, `__RTDynamicCast` and `WideCharToMultiByte` as inline imports. Splitting the executor lock only after that.

### 12.2c The benchmark (2026-12-23, lote 126)

**The freeze was the GPU, not the threads.** The game's benchmark stopped with the main thread in `SetEventOnCompletion`. 56 submissions had never signaled: macOS had recovered the GPU again and again and then revoked the process's access. Same tree, cached shaders, menu:

| Build | GPU failures |
|---|---|
| Before (run 4) | hundreds in 131 s |
| With lote 126 but without `b27fa30` (run 8) | 4 in the first seconds, stopped there |
| Complete (run 7) | **0** in 46 minutes, the benchmark included; `recoveryCount` unchanged |

`b27fa30` binds the static sampler table. Until then the converted shaders read its address from the 8 bytes after the root arguments, which belong to the next ring allocation. Without the shader cache there were no failures in 141 s (run 5), which fits a read whose result depends on what follows.

**It now finishes**, twice, with a score of 10.00 (1000 is the minimum for ranked matches), exit 0 on close, no GPU failure:

| Run | Scene frames | Frames/s | Median of p50 | Worst frame | Translated / waiting for the lock | Locks/s |
|---|---|---|---|---|---|---|
| 7 (no `sample`) | 2889 in 1988 s | **1.45** | 685 ms | 2.3 s | 2.04 / 3.03 | 223,000 (23 % contended) |
| 9 (final code, one 10 s `sample`) | 2853 in 2035 s | 1.40 | 716 ms | 2.2 s | 2.02 / 3.05 | 218,000 (24 %) |

**What limits the scene** (one `sample` of 10 s, 6.5 minutes into run 9; threads at once, of 72):

| | Threads |
|---|---|
| Waiting for the executor lock | 3.89 |
| Translated code | 1.94 |
| **With the lock: polling sockets in the wake scan** | **0.46** |
| With the lock: rest of the executor and imports | 0.25 |
| Interpreter | 0.04 |
| Waiting for a GPU fence | 0.02 |
| Exceptions and NT syscalls (anti-tamper) | 0.01 |

- The main thread waits 60 % of its time for other guest threads, 15 % polls sockets, 11 % runs translated code, 9 % waits for the lock and 2 % for the GPU. One other thread never rests: 49 % translated, 34 % waiting for the lock, 13 % polling sockets. The GPU averages 35 % (p95 52 %).
- **The socket poll:** `WakeReady` runs after nearly every import and asks every blocked thread whether it can go on. Each of those questions (`WaitObjects`, `x64_shims_crt.cpp:2229`) first runs every wait poller, and the one of `ws2_32` (`x64_shims_ws2_32.cpp:1091`) calls `recvmsg` on each socket with an overlapped receive pending. The same system call is repeated once per waiting thread, per wake, with the lock held: about 60 % of the time the lock is held for host work. `sample` may favor system calls; confirm with a counter before and after.
- **The exception path of the anti-tamper is not the next step for this scene:** 0.01 threads, against its weight in the menu (12.2b).
- **Next steps, by weight** (1 done in lote 127, 12.2d)**:** (1) no system calls in `WakeReady`: at most one poll per scan and per few hundred microseconds, or a host thread in `poll`/`kqueue` that marks the operation ready; (2) wake by key instead of asking every thread; (3) entries to translated code and window misses without the lock; (4) splitting the lock.

### 12.2d No system calls in the wake scan (2026-12-23, lote 127)

**Confirmed with a counter** (`MACKY_X64_WAKE_TRACE=1`). In the benchmark scene the wake scan called `recvmsg` 1.25 million times per second for one pending receive where nothing arrived: 446 of the 660 ms per second that guest threads held the executor lock. In the menu, 1.12 million and 398 of 589 ms. The `sample` of 12.2c had the proportion right.

| Run | Build | Output | Scene frames | Frames/s | Median of p50 | Translated / waiting for the lock | Lock held | Scans/s, time | `recvmsg`/s, time |
|---|---|---|---|---|---|---|---|---|---|
| 2 | before | 3024x1964, sound | 2809 in 2003 s | 1.40 | 715 ms | 1.85 / 2.91 | 660 ms/s | 31,200, 523 ms | 1,253,000, 446 ms |
| 7 | before | 1920x1080 (a) | 2758 in 2004 s | **1.38** | 727 ms | 1.83 / 2.88 | 657 ms/s | 30,900, 521 ms | 1,241,000, 449 ms |
| 4 (one 10 s `sample`) | watcher | 1920x1080 (a) | 3152 in 965 s | 3.27 | 301 ms | 3.83 / 0.80 | 300 ms/s | 65,700, 77 ms | under 50, 0 ms |
| 6 | watcher and exclusions | 1920x1080 (a) | 3643 in 1005 s | **3.63** | 276 ms | 4.00 / 0.71 | 255 ms/s | 21,300, 31 ms | under 50, 0 ms |
| 8 (one 10 s `sample`) | the same | 1920x1080 (a) | 3556 in 994 s | **3.58** | 278 ms | 4.02 / 0.70 | 253 ms/s | 21,500, 31 ms | under 50, 0 ms |

(a) The laptop's lid was closed: no display, so the game took the synthetic 1920x1080 output, and the audio device made no callbacks. The builds are compared under the same conditions (7 against 6 and 8). The old build ran the scene at the same rate either way (2 against 7); **the new one has not been measured at 3024x1964 nor with sound**, and there the GPU may begin to count.

- **The scene goes from 1.38 to 3.6 frames/s (2.6 times).** The menu before the benchmark, at 1920x1080, goes from 7.5 to 16.8. Score still 10.00. No late wakes, no GPU failure, exit 0.
- **Watcher** (12.1): a datagram reaches the thread that waits for it in 0.1 ms on average (test `sockets`), also when every guest thread is blocked. Before, that took until the 100 ms self check, or ended the run as a deadlock if all the waits were infinite.
- **Exclusions:** `ID3D12Resource::GetGPUVirtualAddress`, `__RTDynamicCast` and `CopyDescriptors(Simple)` cannot end a wait and were 60 % of the scans in the menu: 11 % more frames in the scene (4 against 6; 4 has a `sample`). With 31 ms per second left in the scan, waking by key is not worth its complexity.

**What limits the scene now** (`sample` of 10 s in run 8, threads at once, of 75): translated code 3.88, waiting for the lock 1.30, entries, frames and window misses 0.25, imports 0.12, interpreter 0.09, D3D12 0.05, wake scan 0.04. One guest thread never rests: 85 % translated code and 9 % waiting for the lock, under `0x141bbe160` (half of it in `0x141bdd9d0` > `0x141caa260`), with 6 % in `mx_tr_slow`, the second level of windows. The other thread that matters, main, waits for guest threads 64 % of its time.

**Tests:** ctest 114/114 (without `x64_hybrid_aom`), `test_x64_concurrent` 100 rounds. ThreadSanitizer only on the socket tests (`ONLY=sockets`, 3 rounds, and `test_x64_ws2_32` in `concurrent`), 0 reports, before the exclusions were added.

**Pending, in this order:** (1) with the lid open, one run at 3024x1964 with sound: scene, menu and underruns; (2) the whole `test_x64_concurrent` under ThreadSanitizer. A run started with the lid closed, or just after the Mac wakes, is not valid: Steam was logged off 5 s after a wake and the game exited at once (run 3).

**Next steps:** the translated code of that thread (what it computes, and why its accesses miss the 8 windows), before entries without the lock or splitting it: those can give back at most the 9 % it waits and the 3 % it spends in entries and misses.

**In a skirmish (2026-12-24, lote 128, `sample` of 8 s with shadows on, about 10 frames/s):** the render thread (`0x141bbe160`) is 93 % busy and waits 7 %. Its cost is flat: no translated function holds more than 0.5 % by itself, `mx_tr_slow` 6 %, `NativeTranslate` 1 %. So there is no single function to fix: what is left is cheaper translated code in general and fewer misses of the first level of windows. The next thread is 50 % busy.

### 12.2e The module without the outliner, and its windows at hand (2026-12-24, lote 129)

The flat profile of 12.2d hid its cause because `sample` names the function, not the instruction. By address, 75 % of the render thread was not in the translated functions themselves: 54.5 % in **branch islands** (the linker's relay jumps, needed when a call spans more than the 128 MB an ARM64 `bl` reaches), 20.3 % in `OUTLINED_FUNCTION_n`, 14.8 % in the `F_` functions and 6.2 % in `mx_tr_slow`. On ARM64, clang's **machine outliner** moves every repeated sequence of instructions to a shared function to save size. Translated code repeats itself everywhere (window check, flags), so almost each guest instruction became one or more calls, and in a module of more than 128 MB many of them took two jumps.

- **`-mno-outline`** in `macky_recomp` and `x64_certify`. The module got smaller, not larger, together with the next change: 2.34 → 1.94 GB.
- **Windows at hand.** `X64State` had 8 windows searched in order, then a call. Now an access computes its slot in the thread's table of 4,096 and compares once; accesses through `rsp` have a window of their own (`X64State::stk`). The slow path keeps the caller's registers (`preserve_most`). A window still dies with the memory map's epoch.
- A function entered at its start skips the resume `switch`.
- **The native module ABI changes** (its hash covers the prelude): modules of lote 125 do not load any more.

| Same scripted skirmish, 3024x1964, sound, shadows on | Before (run 1) | After (run 2) |
|---|---|---|
| Frames/s over the script | 12.01 (845 in 70.4 s) | **38.69** (2,324 in 60.1 s) |
| Median frame, worst frame | ~76 ms, 427 ms | 24.5 ms, 62 ms |
| Opening Options in the match, with a 6 s `sample` running | 11.1 s | 4.1 s |

One run per side; the difference is far above the spread between intervals (24.4 to 24.7 ms). No audio underrun, exit 0.

**The pause when Options opens** (7.7 s in run 10 of lote 127) is computation, not a wait: inside the click handler the game builds the whole page at once, walking its tree of interface elements recursively (`0x1412e09f0` > `0x1412e0170` > `0x1412e25a0` > `0x1412deba0` > `0x1412df6c0`), without disk, GPU or lock. It shrinks with the cost of translated code: 1.5 s without `sample`, with every graphics setting on High (run 17). The original does the same work in the same click.

**Graphics settings, one more per run** (same script, 3024x1964, one run each, each map random, so differences under about 3 frames/s mean nothing):

| Added setting (profile name `optiongrfx…`) | Frames/s |
|---|---|
| All low, shadows High, resolution scale 0.5 | 38.7 |
| `resolutionscale` 1.0 | 30.3 |
| `texturequality`, `modeltexquality` 2 | 32.8 |
| `texfilterquality` 2 | 31.4 |
| `shaderquality` 2 | 31.4 |
| `terrainquality` 2 (tessellation; needs `54aff72`) | 28.9 |
| `waterquality` 2 | 30.1 |
| `foliagequality`, `clutterquality`, `terrainembellishmentquality` 2 | 24.7 |
| `ambientocclusionquality` 2 | 25.9 |
| `globalilluminationquality` 2 | 25.0 |
| `dynamicreflections` 2 | 27.6 |
| `dynamiclights` on, `particlequality` 2 | 26.9 |
| `optionenableblooms` on, `optionantialiasing` 2 | **23.4** (21.6 on a map with water in view, run 19) |

At full resolution with High textures the GPU was at 48 %: the processor is still the limit.

**What limits it now:** the render thread waits 59 % of the time (it was 93 % busy). In the game's benchmark (profile of lote 127) the battle goes from 3.77 to about 8.0 frames/s, and there 3.4 threads at once wait for the executor lock against 2.3 in translated code (713,000 locks per second, 38 % contended). The lock is the next wall; its cheapest users to remove are the 144,000 window misses and 26,000 single steps per second of that scene.

**Tests:** `x64_lifter_roots` (32 windows used in turn do not ask the executor again; fails with a table of 8; an access across the end of a window; the end of a segment) and `x64_concurrent` (the compiled module has no `OUTLINED_FUNCTION`; fails without the flag).

### 12.2f Out of the lock, out of the GPU's way, and the heat (2026-12-24, lote 130)

Everything on High, 3024x1964, 14-inch M4 Pro on its charger, energy mode Automatic.

- `6f1d48e`: command list recording, descriptor writes and copies, `__RTDynamicCast` and `WideCharToMultiByte` are inline imports. Calls that take the executor lock: 261k → 59k per second.
- `165403b`: `SetEventOnCompletion` no longer waits in the guest thread. The GPU was idle 10 of every 22 ms.
- `4327908`: lists go to Metal in groups. No measurable gain (46.1 and 42.3 against 41.1 frames/s).
- `fea2712`: typeless render targets keep lossless compression. GPU memory traffic 2329 and 2247 → 1387 and 1476 MB per frame, GPU time 20.2 and 19.2 → 16.2 and 16.6 ms, still match 49.0 and 51.6 → 58.9 and 58.5 frames/s (cooled Mac, 30 s, random map).

**What limits it now is heat.** A still match starts at 58-60 frames/s, begins to fall about 30 s after the measurement starts and is near 25 after two minutes (run 27), with the whole Mac going from 76 to 35 W, thermal pressure level 2 and the GPU busy only 55-70 %: the processor and the GPU have both been slowed down. Not tried: energy mode High Power.

**Ruled out:** merging full-screen clears and letting vertex work overlap the previous pass (alternated every 12 s inside one match, run 19: no step in frames/s or watts between phases). Moving the anti-tamper's threads to the efficiency cores is **open**: its measurement was void.

**A void measurement to learn from:** the still matches of runs 12, 13, 14, 17 and 18 (11, 15 and 16 kept no captures) had the camera off the map, on a black screen, because the resting cursor scrolled it. Any figure of a scene needs a capture of that scene; the scripts now refuse to start, and void the run, when it is black.

**Lote 130, run 37 (2026-12-24, High, 3024x1964, High Power mode, charger).** One still match, four variants switched every 5 s, 0 GPU failures. Median GPU time per frame: base 17.89 ms; empty lists not sent 17.69; vertex work overlapping the pass before 17.96; grouped clears 17.07 (two samples only: 15.85 and 18.29). Samples of one variant spread by 1 ms or more, so none of these gains is proven. Empty lists stay skipped because the micro-test shows a cost (0.73 ms for 48); the other two were left out (`ab-variantes.patch` in the run folder).

- **Cold, the GPU is the limit:** 97-98 % busy, 53-58 frames/s. 60 needs less than 16.7 ms.
- **Hot, the limit moves to the CPU:** at thermal level 2 the P cores fall from about 3.5 to 1.9 GHz and the match to 33-37 frames/s with the GPU 72-77 % busy. High Power mode does not prevent it.
- **CPU profile (run 30, waits excluded):** 57 % translated game code, 28 % the executor, spread over many small functions. The thread that interprets the anti-tamper's code is about 12 %.

**Internal resolution at 67 % (runs 39-41, everything else on High, window 3024x1964, High Power mode, charger, each from thermal level 0).** The game's own `optiongrfxresolutionscale`, its upscaler on. Idle village, a random map per run, 0 GPU failures.

| Run | Scale | Frames/s | Thermal level | GPU busy |
|---|---|---|---|---|
| 40 | 1.0 | 56 at the start, 38-41 from about 100 s | 0, then 2 | 91 % (average) |
| 39 | 0.67 | 58.8 for about 2 min; 43 once, then 55-57, after the camera moved | 0 | 72 % |
| 41 | 0.67 | 57.0-57.5 for the last 17 min (p95 20-21 ms, lowest 3 s interval 45.7) | 0 throughout | 66 % |

The lower GPU power leaves the CPU its clock (3.86 GHz in run 39), so the match no longer falls. Not covered: combat, large armies, a match really played. Run 41 counted 50 audio underruns, not looked into; it was so long because `sk-quieto.sh` waits for music that never sounded. `GraphicalProfile.xml` is UTF-16: `sed` changes nothing in it and says nothing (run 38, void).

**The same scene under NotProton (2026-12-25; CrossOver 27.0.0.40643, Apple's D3DMetal, Rosetta).** Same `GraphicalProfile.xml` (High, internal resolution 100 %, limit 60), window 3024x1964, still village, charger, High Power mode, from thermal level 0. Frames come from the Metal HUD log (`MTL_HUD_LOG_ENABLED=1`), which stops after a second window resize; maps are random. Not a like-for-like of every instruction: `energia` counts only the game's process, not `wineserver`.

| | frames/s | max thermal level | GPU busy | system W | G instructions per frame |
| --- | --- | --- | --- | --- | --- |
| NotProton, first run (178 s) | 32.6 (26 rising to 34.8 while the GPU clock ramped) | 0 | 100 % | 46.0 | 0.25 |
| NotProton, second run (175 s) | 35.7 (33-38) | 2 | 99 % | 71.4 | 0.31 |
| Ours, run 40 | 55 cold, 38-41 hot | 2 | 91 % | 60.4 | 0.51 |

NotProton does not hold 60 at 100 % either: it is limited by the GPU, below our cold and hot figures, and it also reaches level 2. What it does better is the CPU: about 40 % fewer instructions per frame. That is the part of our cost worth attacking to hold the frame rate at 100 %. By default NotProton gives games a non-Retina screen, so they draw far fewer pixels; that, with low settings, is the likely reason it feels cool in normal use (not measured).

**Repeated after the CPU work (2026-12-26, runs 66-67, binary `ebc8d1d`, modules `r4`).** Same settings and window size, charger, screen unlocked, no other build or test, from thermal level 0; still village, random maps:

| Run | Frames/s over 169 s | Thermal level at the end | GPU busy | System W | G instr/frame |
|---|---|---|---|---|---|
| 66, window (3024x1964) | 54.4 (55 falling to 53.5) | 2 | 98 % | 63 | 0.34 |
| 67, native full screen (3024x1898) | 58.4 (58-59 throughout) | 2 | 95 % | 61 | 0.33 |

It now holds in a still match, above both NotProton runs (32.6 and 35.7). The heat drop of run 61 (59.8 to 29) did not come back; that run had the screen locked. The difference between 66 and 67 cannot be put down to full screen: the maps differ and 67 draws 3 % fewer pixels. The GPU is the limit. Not covered: combat, large armies, late game.

**CPU cost per frame (2026-12-25, `5eb2abd`, `7de5611`, `dc38248`).** Same scene and settings, internal resolution 100 %. Figures come only from the still phase; earlier averages in this section that mixed menu windows are a little off.

- What changed: registers as C++ locals and grouped window checks in translated code (`docs/x64-aot.md`, section 2); the seven first instructions of `KiUserExceptionDispatcher` run by the executor; code on writable pages called without the lock; `ExecuteIndirect` recorded without the lock (13k calls/s); the lock's clock read straight from the counter; graphics loops behind two unrecognised `switch` forms, `rep stos`, packs and `ptest` translated.
- Instructions per frame: same day, old binary 0.63 G (run 51, hot) against 0.42 G (run 50). In later runs 0.29-0.36 G. The figure depends on the random map and on heat, so only the direction is firm. NotProton: 0.25 and 0.31 G.
- **Runs 53 to 59 had the screen locked** (since 15:26). Their frames/s and watts are not comparable with anything; two runs of the same binary gave 43.9 and 53.7. `frio.sh` now prints whether the screen is locked.
- **Screenshots cost.** Dumping one frame in 100 takes about 8 % of the CPU; measure with one in 600.
- **Full screen without the compositor:** not measured. The menu click made during the locked screen did not take the window to full screen.

**The protection's code cannot be translated ahead in full.** 104 functions (0.6 MB from `0x1437xxxxx` on) stay encrypted while they run, one instruction per exception, and their bytes differ from one run to the next (snapshots of 2026-12-19 and of run 59), so no module can match them. It is about 6 % of the active CPU samples (run 48), and it stays as the original has it. A trap when reading a profile: the game's main thread starts under a function of the protection, so counting by "has a `F_1437…` frame above" gives a false 23 %.

### 12.2g The benchmark battle: who holds a frame back (2026-12-26, lote 131)

The game's own benchmark (Options > Benchmark), High, 3024x1964, modules `r4`, thermal level 0 at the start. The old binary has one run, the last state three. The battle lasts a fixed stretch of *game* time, so a slow simulation shows twice: fewer frames/s and a longer battle.

| Run | Binary | Frames/s | Battle, s | Threads waiting for the lock | Locks/s | Window misses/s |
|---|---|---|---|---|---|---|
| 71 | `ec39968` | 12.4 | 123 | 1.33 | 774k | 371k |
| 83 | `5f4ee28` | 14.1 | 114 | 1.04 | 409k | 2k |
| 86 | `b18da28` | 14.3 | 90 | 0.74 | 313k | 2k |
| 96 | + `9a15698` | 14.5 | 90 | 0.74 | 315k | 1k |
| 98 | + `2bf98df` | 14.1 | 93 | 0.74 | 310k | 1k |

- **Score.** `max(10, 1000 + 1000 * log2((100 - L) / 50))`, L = `simUpdateLength` in ms at `[[0x145449c80]+0x440]+0x4c` (formula at `0x1409007a3`). 1000 needs L = 50 ms; from about 75 ms it is 10. All these runs score 10, so the score cannot show an improvement here: use the frames and the length of the battle.
- **Window misses.** Over 90 % were two MiB (the exe's globals and the arena) in the same slot of the thread's direct-mapped table. The slot is part of the module ABI, so the second place is behind the hook.
- **The busiest thread** is the game's main one (95 %: 78 % running, 17 % waiting for the lock). 24 % of it was `0x141e239d0`, which reads interface labels with `wcstol` at every frame; each call took the lock and then looked at every waiting thread (`WakeReady`).
- **A click the menu ignores.** Scripted clicks sometimes reach the game and do nothing, so a run can measure the menu. `combate.sh` now needs `benchmark_tes` in `MythLog.txt`, tries again, and voids the run otherwise.
- **The limit now is the translated code itself.** In runs 96 and 98 the busiest thread spends about 3/4 of its time in translated code, spread over many functions (the largest, `0x141caa260` and what it calls, is half of the frame), and under 10 % waiting for the lock. Removing the lock altogether would give 1-2 frames/s here. 60 in this battle needs about 4 times less work per frame on that thread. There is no NotProton figure for this battle, so how much of the gap is ours is unknown.
- **Rare failed start (open).** Runs 72 and 87 died right after `partywin.dll` loads, about 2 in 20 starts that got that far: once a host `std::length_error`, once a guest access violation. Not seen before these changes, but the earlier sample is too small to clear or blame them. A review found two older races in DLL loading: the loader tables were rewritten under readers (`2bf98df`, fixed) and a guest DLL is visible to other threads before its `DllMain` ends (not fixed; Windows holds the loader lock). Both failures now log where they happen: look for `threw` and `access violation`.
- **What is left.** About 30 % of the locks come from one thread of the protection: ~40,000 `#UD` a second, each ending in `NtContinue`. `MACKY_X64_LOCK_TRACE=1` lists the imports that take the lock; `donde.py` and `hilo.py` (lote 130's run folder) read a `sample` by thread.

### 12.3 Tests

`x64_concurrent` assembles a guest program, translates it with `macky_recomp` and runs it translated and interpreted in `concurrent`, and translated in `serial`: locked counters and a `CRITICAL_SECTION` with 8 threads, message passing with plain stores, event ping-pong, `VirtualAlloc`/`VirtualFree` under running code, rewritten code, suspend / resume / terminate of loops that never leave translated code, shutdown with every kind of busy thread, deadlock, the first stop kept over the deadlock it causes, one clock for all threads, store buffering between interpreted and translated code, jumps and switches between the chunks of a split function, a time-critical thread against eight busy ones, datagrams that end a wait while every guest thread is blocked (and a second receive on the same socket, and no `recvmsg` while nothing arrives), replaced imports, 48 threads on one lock, inline locks against waiting threads, every inline import against its shim, and that four busy threads really run at once. The second argument is the number of rounds.

## Sources

- Code: `include/macky/x64_recomp/x64_hybrid.hpp`, `src/x64_recomp/x64_hybrid.cpp`, `src/x64_recomp/x64_shims_crt.cpp`, `src/x64_recomp/x64_exceptions.cpp`, `include/macky/x64_recomp/x64_shims_user32_windows.hpp`, `include/macky/x86_hybrid.hpp`.
- Repo docs: `docs/nativeps5-estudio.md` (§1.3, §1.6-1.8), `docs/nx2apple-estudio.md` (§2.2-2.4), `docs/vivid-estudio.md` (§1 and performance table), `docs/metalhorizon-estudio.md` (§2), `docs/sintomas.md` (rows on x86 threads and x64 NT), `PLAN.md` ("Memory ordering"), `KANBAN.md` (tier-1, biased memory), `../AGENTS.md` (performance rule), `../aomretold-mac/AGENTS.md` and `KANBAN.md`.
- Public: [Linux `arm64: Support the TSO memory model`](https://lists.infradead.org/pipermail/linux-arm-kernel/2024-May/927080.html) and [replies](https://lkml.iu.edu/hypermail/linux/kernel/2405.1/01830.html); [TSOEnabler](https://uithub.com/saagarjha/TSOEnabler); [Apple forum thread on `thread_set_x86_64_compat`](https://developer.apple.com/forums/thread/861018); [RFC "arm64: Implement unaligned atomic emulation"](https://patchew.org/linux/20251117160841.334224-1-andrealmeid@igalia.com) and [discussion with FEX](https://lkml.iu.edu/hypermail/linux/kernel/2601.2/05692.html); Intel SDM vol. 3, §8.1.3. Wine (`gitlab.winehq.org/wine/wine`), Box64 and QEMU: from memory, not re-read in this session.

**Native size, with sound (run 9, 2026-12-24, 3024x1964):** scene **3.77 frames/s** (3741 frames in 993 s, median 272 ms, worst 944 ms) against 1.40 in run 2; menu 15.1 against 6.5; 0 GPU errors, exit 0, 4 audio underruns after first sound (0 in run 2). ctest 114/114 without `x64_hybrid_aom`. TSan: `test_x64_hybrid threads` passes with 0 reports; the full `test_x64_concurrent` pass did **not** finish (it was stopped, and the retry took the Mac down, see the TSan memory note above); `test_x64_ws2_32` stops under TSan at a throughput assert (`others > 10000`), not at a race.
