#pragma once

#include "macky/clock_policy.hpp"
#include "macky/pe_loader.hpp"
#include "macky/win32_keyboard.hpp"
#include "macky/win32_window.hpp"

#include <array>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky_lifted {
struct X86State; // X86StaticLifter::RuntimePrelude()
}

namespace macky {

/**
 * Flat 32-bit guest address space: one 4 GB host reservation (PROT_NONE + MAP_NORESERVE, no
 * host RAM) where guest VA v lives at data() + v, so lifted code can use guest_mem + va for
 * any VA. Only committed ranges are read/write; their pages are zero and take host RAM once
 * touched. Host pages are 16 KB on Apple Silicon, so Commit rounds out to them (the executor
 * keeps the exact 4 KB guest bounds) and Release only drops whole host pages.
 * [0, kNullGuardEnd) is never committed: a NULL access faults, as on Windows.
 */
class GuestMemory {
public:
    static constexpr uint64_t kSpan = 0x100000000ull;
    static constexpr uint32_t kNullGuardEnd = 0x00010000u;

    GuestMemory() = default;
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    bool Reset();                              // fresh reservation, nothing committed
    bool Commit(uint32_t va, uint64_t size);   // read/write; already committed bytes are kept
    bool Release(uint32_t va, uint64_t size);  // whole host pages inside the range: zero + PROT_NONE
    static size_t HostPageSize();
    uint8_t* data() { return data_; }
    const uint8_t* data() const { return data_; }

private:
    uint8_t* data_ = nullptr;
};

struct HybridCpuState {
    uint32_t regs[8]{}; // eax, ecx, edx, ebx, esp, ebp, esi, edi
    uint32_t eip = 0;
    bool zf = false;
    bool sf = false;
    bool cf = false;
    bool of = false;
    bool pf = false; // parity of the low result byte (JP/JNP after FNSTSW+TEST, UCOMISS)
    bool df = false;
    bool af = false; // auxiliary carry (bit 3 -> 4); only visible through PUSHF/LAHF, but VMs round-trip it
    uint32_t eflags_extra = 0; // AC (0x40000) / ID (0x200000): CPU detection toggles them
    double st[8]{};
    int top = 0;
    uint16_t fpu_cw = 0x037Fu;
    uint16_t fpu_sw = 0;
    uint8_t xmm[8][16]{};
    uint64_t mm[8]{}; // MMX registers (kept apart from the x87 stack; EMMS is a no-op)
};

struct HybridRunResult {
    bool halted_cleanly = false;
    uint32_t exit_eax = 0;
    uint64_t steps_executed = 0;
    bool decrypted_code_detected = false;
    bool cache_written = false;
    std::string cache_file_path;
    std::string error;
    HybridCpuState final_cpu{}; // registers of the running thread when the run ended
};

/**
 * Hybrid x86 executor (100% native ARM64 C++, zero Rosetta/Wine):
 * - Maps a PE32 into 32-bit virtual guest memory with wrapped IAT trampolines.
 * - Executes startup/decryption stubs (.bind, .ooa, etc.) in native C++.
 * - Detects writes to executable sections, captures decrypted .text in RAM,
 *   lifts it via X86StaticLifter, and caches the static output to disk.
 */
class X86HybridExecutor {
public:
    using ImportHandler = std::function<bool(HybridCpuState& cpu, X86HybridExecutor& exec)>;

    X86HybridExecutor() = default;
    ~X86HybridExecutor(); // closes modules opened by LoadLiftedModule, frees leftover fiber stacks
    X86HybridExecutor(const X86HybridExecutor&) = delete;
    X86HybridExecutor& operator=(const X86HybridExecutor&) = delete;

    bool LoadPe(const PeImage& pe, uint32_t memory_size = 0x02000000u);
    void SetCacheDirectory(const std::string& dir_path);
    void SetGuestModulePath(const std::string& win_path);
    const std::string& GuestModulePath() const { return guest_module_path_; }
    void RegisterImportHandler(const std::string& function_name, ImportHandler handler);
    uint32_t RegisterSyntheticTrampoline(const std::string& name, ImportHandler handler);
    // Imports of the loaded exe without a handler: they fail ("Unsupported wrapped import") only when
    // called. RunFromEntry logs one "[imports]" line with this at start, so a log shows the gap up front.
    struct ImportCoverage {
        size_t total = 0, dlls = 0;
        std::vector<std::string> missing; // "DLL!function", in import order
    };
    ImportCoverage CheckImportCoverage() const;

    // max_steps == 0 (or UINT64_MAX): unlimited, the run ends only on a clean halt, RequestStop()
    // or an error. Any other value is an exact step budget ("Exceeded max hybrid execution steps").
    HybridRunResult RunFromEntry(uint64_t max_steps = 1000000);

    // Guest memory helpers
    bool ReadGuestBytes(uint32_t va, void* dst, size_t size) const;
    bool WriteGuestBytes(uint32_t va, const void* src, size_t size);
    // Inline for the main window (image, heap, main stack: nearly every access of the shims and the
    // interpreter); anything else takes the full IsGuestRangeMapped walk.
    bool ReadGuestU32(uint32_t va, uint32_t& out) const {
        if (InMainWindow(va, 4)) { std::memcpy(&out, memory_.data() + va, 4); return true; }
        return ReadGuestBytes(va, &out, 4);
    }
    bool WriteGuestU32(uint32_t va, uint32_t val) {
        if (InMainWindow(va, 4) && !watch_write_va_) { std::memcpy(memory_.data() + va, &val, 4); return true; }
        return WriteGuestBytes(va, &val, 4);
    }
    std::string ReadGuestCString(uint32_t va, size_t max_len = 512) const;
    // True when [va, va + size) is committed guest memory (main window, TEB/PEB or a VirtualAlloc
    // region): exactly what lifted code may touch through guest_mem + va.
    bool IsGuestRangeMapped(uint32_t va, size_t size) const;
    // Host pointer for a committed guest range, nullptr otherwise. Valid until the next LoadPe.
    uint8_t* TranslateGuestPtr(uint32_t va, size_t size = 1);
    // Host pointer to write [va, va + size) directly (a ReadFile target without a bounce buffer):
    // the same validity rule as WriteGuestBytes, nullptr if the range is not committed or if
    // MACKY_WATCH_WRITE is on (the caller then falls back to WriteGuestBytes, which reports the hit).
    uint8_t* GuestSpan(uint32_t va, size_t size) {
        if (watch_write_va_ || (!InMainWindow(va, size) && !IsGuestRangeMapped(va, size))) return nullptr;
        return memory_.data() + va;
    }

    bool Push32(HybridCpuState& cpu, uint32_t val) {
        cpu.regs[4] -= 4;
        return WriteGuestU32(cpu.regs[4], val);
    }
    bool Pop32(HybridCpuState& cpu, uint32_t& out) {
        if (!ReadGuestU32(cpu.regs[4], out)) return false;
        cpu.regs[4] += 4;
        return true;
    }
    uint32_t GuestAlloc(uint32_t size_bytes);
    bool FillGuest(uint32_t va, uint8_t value, size_t size);
    // stderr: who holds the guest address space (VirtualAlloc reservations, heap live/free, bump
    // cursor, free gaps). Printed when VirtualAlloc(NULL) runs out, to tell a leak from real demand.
    void PrintAddressSpaceStats() const;

    // Guest heap (HeapAlloc/malloc/GlobalAlloc/LocalAlloc): reusable blocks with exact sizes.
    // HeapBlockSize returns the requested size, or 0xFFFFFFFF for a pointer it did not hand out.
    uint32_t HeapAllocBlock(uint32_t size, bool zero);
    bool HeapFreeBlock(uint32_t va);
    uint32_t HeapBlockSize(uint32_t va) const;
    uint32_t HeapReAllocBlock(uint32_t va, uint32_t size, bool in_place_only, bool zero_growth);

    // Cooperative guest threading
    uint32_t SpawnThread(uint32_t start_va, uint32_t param, uint32_t creation_flags, uint32_t& out_tid);
    // Suspend/Resume return the previous suspend count, or 0xFFFFFFFF for an unknown handle.
    uint32_t ResumeGuestThread(uint32_t handle);
    uint32_t SuspendGuestThread(uint32_t handle);
    // Ends another guest thread (TerminateThread). The calling thread ends itself by
    // returning to kReturnSentinel instead. False for an unknown handle.
    bool TerminateGuestThread(uint32_t handle, uint32_t exit_code);
    uint32_t CurrentThreadHandle() const;
    // Exit code of a finished thread (ExitThread/TerminateThread/return value of its start routine).
    uint32_t ThreadExitCode(uint32_t handle) const;
    // User APCs (QueueUserAPC): queued per thread, run only inside that thread's alertable waits.
    // QueueGuestApc is false for an unknown or finished thread.
    bool QueueGuestApc(uint32_t thread_handle, uint32_t pfn, uint32_t data);
    // Same with several stdcall arguments (a ReadFileEx completion routine takes three).
    bool QueueGuestApc(uint32_t thread_handle, uint32_t pfn, std::vector<uint32_t> args);
    bool HasPendingApc() const; // for the current thread
    // From an alertable wait handler that has already popped its arguments: instead of
    // returning to the caller, the guest runs every pending APC of this thread (pfn(data),
    // stdcall) and then returns to the caller with EAX = WAIT_IO_COMPLETION (0xC0).
    void DeliverPendingApcs();

    // Synchronous call into guest code from an import handler (window procedures, timer and
    // APC callbacks). The handler pops its own arguments, calls CallGuest and returns; the
    // guest then runs fn(args...) (stdcall or cdecl: the stack is restored either way) and,
    // when fn returns, `done` runs with EAX = fn's result. `done` sets the import's final EAX
    // or chains another CallGuest; only after the last one does the import return to its caller.
    using GuestCallDone = std::function<void(HybridCpuState& cpu, X86HybridExecutor& exec)>;
    void CallGuest(uint32_t fn, std::vector<uint32_t> args, GuestCallDone done = {});
    void RequestYield();
    // Lifted code switches threads only at hooks; the interpreter does it every 4096 steps. A thread
    // running native code gets kNativeSliceSteps (1 ms of the 1000 steps/us virtual CPU) before an
    // import, a hand-off or a loop back-edge gives the next runnable thread (a woken Sleep) its turn.
    static constexpr uint64_t kNativeSliceSteps = 1000000;
    // Where the import being dispatched returns to (the guest call site): diagnostics.
    uint32_t ImportReturnAddress() const { return import_return_va_; }
    // Virtual step of the current thread when the import was dispatched: diagnostics.
    uint64_t CurrentStep() const { return current_step_; }
    // Progress numbers for a monitor on another thread (dev console). Plain relaxed loads of
    // fields the emulation thread keeps writing: values may be a few thousand steps stale (the step
    // count is published at yields and imports) but never torn on ARM64. Costs nothing on the
    // emulation thread.
    struct LiveProbe {
        uint64_t steps = 0;
        uint32_t last_eip = 0;         // last interpreted instruction (native code does not update it)
        uint64_t native_calls = 0;     // lifted functions entered so far
    };
    LiveProbe ProbeLive() const;
    // Called from an import handler that must wait (e.g. a critical section owned by another
    // thread): the call is undone (stack restored, EIP back on the call) and retried after
    // the other threads run. The handler must not have side effects when it blocks.
    // deadline_us is when the wait times out on the virtual clock (UINT64_MAX: never); when
    // every live thread is asleep or blocked the clock jumps to the earliest such event.
    void BlockAndRetryImport(uint64_t deadline_us = UINT64_MAX) {
        import_retry_requested_ = true;
        yield_requested_ = true;
        slice_blocked_ = true;
        if (current_thread_idx_ < threads_.size()) {
            GuestThread& t = threads_[current_thread_idx_];
            t.block_deadline_us = deadline_us;
            t.blocked_import = dispatching_import_;
            if (t.blocked_since_us == 0) t.blocked_since_us = PeekVirtualMicros() + 1u;
        }
    }
    // Sleep(): only the calling thread stops until the virtual clock reaches now + micros; the
    // others keep running. The clock itself never jumps here (see BlockAndRetryImport), except
    // the catch-up to the host clock under ClockPolicy::kWallSync (after the wake time is set).
    void SleepCurrentThread(uint64_t micros);
    uint32_t CurrentThreadId() const;
    // -1: not a guest thread handle, 0: running (or suspended), 1: finished.
    int ThreadHandleState(uint32_t handle) const;

    // ---- Guest modules: real DLLs of the game and host-implemented DLLs (x86_guest_modules.cpp) ----
    // A module the guest sees as loaded: a real PE32 DLL mapped from disk (LoadGuestDll) or a DLL whose
    // exports are host handlers (RegisterHostModule, e.g. steamclient.dll over steam_bridge). Both get a
    // real HMODULE (their image base, with a PE header there) that GetModuleHandle, GetProcAddress,
    // GetModuleFileName and GetModuleHandleEx(FROM_ADDRESS) answer like Windows.
    struct GuestModule {
        std::string name;        // normalized file name: lower case, no path, no ".dll" ("steam_api")
        std::string guest_path;  // Windows path (GetModuleFileName)
        uint32_t base = 0;
        uint32_t size = 0;       // SizeOfImage
        uint32_t entry = 0;      // DllMain VA (0: none)
        bool host = false;       // exports are host handlers
        uint32_t refs = 0;       // LoadLibrary count (FreeLibrary never unmaps: see sintomas.md)
        std::unordered_map<std::string, uint32_t> exports; // name -> VA
        std::unordered_map<uint32_t, uint32_t> ordinals;   // ordinal -> VA
        std::unordered_map<std::string, std::string> forwarders; // name -> "DLL.Function"
        std::vector<uint32_t> tls_callbacks;
    };
    // Lower-case file name without directory or ".dll" (Windows' module-name comparison).
    static std::string NormalizeModuleName(std::string name);
    // Opt-in: LoadLibrary / static imports of a DLL that is not a shimmed system DLL map the real PE
    // when the file exists (next to the exe, in the current directory, or at an absolute guest path).
    // Off (default): those names keep today's behaviour (synthetic handle for the exe's own imports,
    // NULL for the rest), so games that never asked for it see no change.
    void SetGameDllLoading(bool on) { game_dll_loading_ = on; }
    bool GameDllLoading() const { return game_dll_loading_; }
    // Maps a PE32 DLL from a guest path (Win32Vfs resolves it), applies base relocations when its
    // preferred base is taken, binds its imports (shims by name, other guest DLLs by export), and
    // queues its TLS callbacks and DllMain(DLL_PROCESS_ATTACH). Returns the base; already loaded:
    // the same base (refs + 1). 0 and `error` on failure. The queued initializers run through
    // RunPendingDllInits (LoadLibrary does it) or, for the exe's static imports, before its entry point.
    // initialize = false maps and binds the image without queueing them (an image whose code must not run,
    // e.g. Valve's steamclient.dll whose exports a host module takes over).
    uint32_t LoadGuestDll(const std::string& guest_path, std::string* error = nullptr, bool initialize = true);
    // After LoadPe, with SetGameDllLoading(true): loads each non-system DLL the exe imports and that
    // exists on disk, and points those IAT slots at its exports (Windows' loader does it before the
    // entry point). Names that are not found keep their trampolines.
    bool BindStaticGameDlls(std::string* error = nullptr);
    // A DLL implemented by the host: a small guest image with a PE header and an export table whose
    // entries are stubs that jump to `exports` handlers (stdcall/thiscall/cdecl: the handler pops
    // what the callee would). Registered at once; LoadLibrary(name or path) returns its base.
    uint32_t RegisterHostModule(const std::string& guest_path, const std::vector<std::pair<std::string, ImportHandler>>& exports);
    const GuestModule* FindGuestModule(const std::string& name_or_path) const;
    const GuestModule* GuestModuleAt(uint32_t va) const; // module whose image contains va
    // Export VA of a loaded guest module (by name, or by ordinal when name is empty), 0 if absent.
    uint32_t GuestModuleExport(uint32_t base, const std::string& name, uint16_t ordinal = 0);
    // From an import handler: runs every queued DLL initializer (TLS callbacks, then DllMain) as guest
    // code, dependencies first, then calls done(ok). ok is false when a DllMain returned FALSE.
    using DllInitDone = std::function<void(bool ok, HybridCpuState& cpu, X86HybridExecutor& exec)>;
    void RunPendingDllInits(HybridCpuState& cpu, DllInitDone done);
    bool HasPendingDllInits() const { return !pending_dll_inits_.empty(); }
    void CancelPendingDllInits() { pending_dll_inits_.clear(); }
    // Current handler for an import name (to wrap it), or an empty function.
    ImportHandler ImportHandlerFor(const std::string& function_name) const {
        auto it = import_handlers_.find(function_name);
        return it == import_handlers_.end() ? ImportHandler() : it->second;
    }

    // Virtual clock: guest time advances with executed instructions (1000 per microsecond, a
    // 2008-era CPU) plus explicit Sleep()s. Deterministic, so runs are reproducible, and
    // every timer API (timeGetTime, GetTickCount, QueryPerformanceCounter) agrees with the others.
    // Under ClockPolicy::kWallSync a time query first catches the clock up to the host's.
    uint64_t VirtualMicros();
    // How the virtual clock relates to the host's (docs/sintomas.md, row on intro videos in slow motion).
    // kDeterministic (default; tests, MACKY_CLOCK=det): steps / 1000 plus jumps to the next event
    // when every thread idles. Never reads the host clock, so a run is reproducible, but a host
    // slower than 1000 steps/us plays everything (video, audio, timers) in slow motion, and an
    // idle guest runs ahead of real time (only the audio backpressure paces it).
    // kWallSync (live play, MACKY_CLOCK=wall): same clock, two rules on top. (1) Behind: at every
    // time query, every wait (Sleep, SleepEx, WaitFor* with a timeout, the D3D9 vsync) and every
    // scheduler switch the clock catches up to the host's monotonic clock, as on a real PC whose CPU is slower than
    // the virtual one: time is the wall's, the CPU just gets fewer instructions per second. A
    // single catch-up is at most kMaxCatchUpUs; a longer host hitch is forgiven (a frame clamp).
    // (2) Ahead: when every thread idles, the jump to the next event waits on the host until the
    // wall reaches it, so the guest never runs ahead of real time while it has nothing to do (and
    // the host CPU sleeps instead of spinning the audio thread at 770x). (3) Busy ahead: at the
    // same points as (1), a lead built by a host faster than 1000 steps/us (native code) is taken
    // back, past kMaxBusyLeadUs (1 ms): a faster host is a faster CPU, not a faster clock. Without
    // it the guest ran at 1.3-1.9x while loading and the never-waiting audio pump dropped the lead
    // (docs/sintomas.md, row on music that crackles). What is left at idle is paid back, at most kMaxLeadUs.
    // Shared with the x64 executor (macky/clock_policy.hpp); the nested names stay for callers.
    using ClockPolicy = ::macky::ClockPolicy;
    void SetClockPolicy(ClockPolicy policy) { clock_policy_ = policy; }
    ClockPolicy GetClockPolicy() const { return clock_policy_; }
    using ClockSyncStats = ::macky::ClockSyncStats;
    const ClockSyncStats& GetClockSyncStats() const { return clock_sync_stats_; }
    // Current virtual time without the strictly-increasing bump VirtualMicros() applies.
    uint64_t PeekVirtualMicros() const;
    void AdvanceVirtualClock(uint64_t micros) { clock_offset_us_ += micros; }

    uint32_t ImageBase() const { return image_base_; }
    uint32_t ImageSize() const { return pe_ ? pe_->SizeOfImage() : 0u; }
    uint32_t GuestBase() const { return guest_base_; }

    // Live presentation & host input bridge (thread-safe across SDL main thread <-> guest worker)
    using PresentFrameCallback = std::function<void(uint32_t width, uint32_t height, const uint32_t* bgra_pixels)>;
    void SetPresentFrameCallback(PresentFrameCallback cb) { present_cb_ = std::move(cb); }
    bool HasPresentFrameCallback() const { return static_cast<bool>(present_cb_); }
    // One-shot capture (test scripts, macky/guion.hpp): the next Present that drew something reads its back
    // buffer back and hands it to `cb` on the guest thread, then the request is gone. No cost while none is
    // pending. A new request replaces one still pending. D3D9 bridge only for now.
    void RequestFrameCapture(PresentFrameCallback cb) {
        std::lock_guard<std::mutex> lk(capture_once_mu_);
        capture_once_ = std::move(cb);
        capture_once_pending_.store(static_cast<bool>(capture_once_), std::memory_order_release);
    }
    bool FrameCapturePending() const { return capture_once_pending_.load(std::memory_order_acquire); }
    void DeliverFrameCapture(uint32_t width, uint32_t height, const uint32_t* bgra_pixels) {
        PresentFrameCallback cb;
        {
            std::lock_guard<std::mutex> lk(capture_once_mu_);
            cb = std::move(capture_once_);
            capture_once_ = nullptr;
            capture_once_pending_.store(false, std::memory_order_release);
        }
        if (cb) cb(width, height, bgra_pixels);
    }
    void NotifyPresentFrame(uint32_t width, uint32_t height, const uint32_t* bgra_pixels) {
        if (present_cb_ && bgra_pixels && width > 0 && height > 0) {
            present_cb_(width, height, bgra_pixels);
        }
    }
    // CAMetalLayer (void*) of the game window. When set, the D3D9 bridge presents the back buffer
    // straight to it on the GPU (no readback); the frame callback is then only for captures.
    void SetPresentMetalLayer(void* ca_metal_layer) { present_layer_ = ca_metal_layer; }
    void* PresentMetalLayer() const { return present_layer_; }
    // Direct presentation hand-off: with `hold`, the layer shows nothing until a frame with at
    // least one draw has been presented (an empty first frame would flash black over whatever the
    // host is still showing). Default off.
    void SetPresentHoldUntilDrawn(bool hold) { present_hold_until_drawn_.store(hold, std::memory_order_relaxed); }
    bool PresentHoldUntilDrawn() const { return present_hold_until_drawn_.load(std::memory_order_relaxed); }
    // Present counters, readable from any thread and independent of the frame callback (so they
    // cost no readback): every Present, the Presents that had at least one draw, and the size of
    // the back buffer of the last one (0 before the first). Written by the D3D9 bridge.
    struct PresentCounters {
        uint64_t presents = 0;
        uint64_t drawn_presents = 0;
        uint64_t last_draws = 0;   // draw calls of the last Present
        uint32_t width = 0, height = 0;
    };
    PresentCounters PresentCountersNow() const {
        PresentCounters c;
        c.presents = present_count_.load(std::memory_order_acquire);
        c.drawn_presents = drawn_present_count_.load(std::memory_order_acquire);
        c.last_draws = last_present_draws_.load(std::memory_order_relaxed);
        const uint64_t sz = present_size_.load(std::memory_order_relaxed);
        c.width = static_cast<uint32_t>(sz >> 32);
        c.height = static_cast<uint32_t>(sz);
        return c;
    }
    // Called by the D3D9 bridge after each Present has reached the layer (or not, headless).
    void NotePresent(uint32_t width, uint32_t height, bool had_draws, uint64_t draws = 0) {
        present_size_.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_relaxed);
        last_present_draws_.store(had_draws ? std::max<uint64_t>(draws, 1) : 0, std::memory_order_relaxed);
        if (had_draws) drawn_present_count_.fetch_add(1, std::memory_order_release);
        present_count_.fetch_add(1, std::memory_order_release);
    }
    // Shown area of the back buffer (pixels): the host window is smaller than the back buffer
    // (e.g. Sims 2 shrinks it by 10 px), so only x, y, w, h reach the screen. Clear = all of it.
    // Applied by the bridge on every present (MetalBackend::SetPresentSourceRect).
    void SetPresentSourceRect(int32_t x, int32_t y, int32_t w, int32_t h) {
        present_src_ = {x, y, w, h};
        present_src_set_ = w > 0 && h > 0;
    }
    void ClearPresentSourceRect() { present_src_set_ = false; }
    bool PresentSourceRect(int32_t out[4]) const {
        if (!present_src_set_) return false;
        for (int i = 0; i < 4; ++i) out[i] = present_src_[i];
        return true;
    }

    struct HostWindowEvent {
        uint32_t message = 0;
        uint32_t wparam = 0;
        uint32_t lparam = 0;
    };
    // Host input lives in the USER32 model shared with the x64 executor (macky/win32_window.hpp).
    void PostHostWindowEvent(uint32_t message, uint32_t wparam, uint32_t lparam) {
        host_input_.Post(message, wparam, lparam); // also updates the real-time (GetAsyncKeyState) table
    }
    // Keyboard state as the guest sees it. GetAsyncKeyState reads the real-time table (updated when
    // the host posts); GetKeyState/GetKeyboardState read the synchronized one, which the window
    // manager advances as the guest retrieves each key message, like Windows' input-synchronized state.
    int16_t AsyncKeyState(uint32_t vk) { return host_input_.AsyncKeyState(vk); }
    int16_t SyncKeyState(uint32_t vk) { return host_input_.SyncKeyState(vk); }
    void SyncKeyboardState(uint8_t out[256]) { host_input_.SyncKeyboardState(out); }
    void AdvanceSyncKeys(uint32_t message, uint32_t wparam, uint32_t lparam) { host_input_.AdvanceSync(message, wparam, lparam); }
    // Lets a game adjust a host input message right before the guest gets it, on the guest thread and
    // once per message: the guest state it reads (which control has the focus...) is the one the
    // message will find. Set it before RunFromEntry. The window shims apply it through the shared
    // model (WindowManager::NextMessage's input filter), so it must not call back into USER32.
    using HostInputFilter = std::function<void(X86HybridExecutor&, HostWindowEvent&)>;
    void SetHostInputFilter(HostInputFilter f) { host_input_filter_ = std::move(f); }
    bool HasHostInputFilter() const { return static_cast<bool>(host_input_filter_); }
    void FilterHostInput(HostWindowEvent& ev) { if (host_input_filter_) host_input_filter_(*this, ev); }
    // Caps/Num/Scroll lock as the host reports it (SDL_GetModState), in both tables.
    void SetHostKeyToggle(uint32_t vk, bool on) { host_input_.SetToggle(vk, on); }
    void DrainHostWindowEvents(std::vector<HostWindowEvent>& out) {
        std::vector<win32wnd::HostInput::Event> ev;
        host_input_.Drain(ev);
        for (const auto& e : ev)
            out.push_back(HostWindowEvent{e.message, static_cast<uint32_t>(e.wparam), static_cast<uint32_t>(e.lparam)});
    }
    win32wnd::HostInput& HostInput() { return host_input_; }
    // USER32 model of this executor (macky/win32_window.hpp, shared with the x64 executor): the window
    // table, per-thread queues, activation / focus / capture, TrackMouseEvent, and the process
    // clipboard. The window shims (x86_shims_win32_wnd.cpp) and the clipboard shims
    // (x86_shims_ui_system.cpp) run on it; the host registers its window hooks here (create / move /
    // show / destroy / activate / title, cursor warp and clip, clipboard text). Without hooks the
    // windows live only in the table (headless, tests).
    win32wnd::WindowManager& Windows() { return *windows_; }
    std::shared_ptr<win32wnd::WindowManager> WindowsShared() { return windows_; }
    win32wnd::Clipboard& GuestClipboard() { return clipboard_; }
    void SetHostWindowHooks(win32wnd::HostWindowHooks hooks) { windows_->SetHooks(std::move(hooks)); }

    // Grows each time a thread that owns a visible window looks for its next message (Peek/GetMessage):
    // the host reads it to tell a guest that still pumps messages from one that is hung or loading.
    uint64_t MessagePumpCount() const { return msg_pump_count_.load(std::memory_order_relaxed); }
    void NoteMessagePump() { msg_pump_count_.fetch_add(1, std::memory_order_relaxed); }

    void RequestStop() { stop_requested_.store(true, std::memory_order_relaxed); }
    bool StopRequested() const { return stop_requested_.load(std::memory_order_relaxed); }

    // ---- Lifted ARM64 modules (X86StaticLifter output compiled ahead of time) ----
    // `NAME_call` exported by a lifted module: runs the lifted function at va as if CALLed
    // (return address already on the guest stack); false if the module does not have it.
    using LiftedCallFn = bool (*)(macky_lifted::X86State* state, uint32_t va);
    // From now on, whenever execution reaches one of `entries` (CALL, JMP, entry point, a guest
    // callback) the lifted function runs natively instead of being interpreted. Code it cannot
    // run comes back to the interpreter through s.interp, and imports through s.import_call.
    // A VA registered again keeps the newest module. With nothing registered the interpreter
    // pays one branch per instruction. Lift with LiftOptions::native_import_bindings = false.
    void RegisterLiftedFunctions(LiftedCallFn call, const std::vector<uint32_t>& entries);
    // dlopens a module built by macky_recomp (X86StaticLifter::LiftModule) and registers its
    // entries. Call after LoadPe: the module must match this ABI and the loaded exe's code.
    // The module stays loaded until the executor is destroyed.
    // A complement (macky_recomp --complement-of) loads after its base module, is refused without that exact one,
    // and calls the base's functions directly. The base module is not changed.
    bool LoadLiftedModule(const std::string& dylib_path, std::string& error_out);
    // Protected exes whose code exists only after the protection decrypts it in memory (macky/image_snapshot.hpp).
    // With a path set: the first time an import is called from .text after .text was rewritten (the game's own
    // code is running, decrypted by the protection in this run), the live .text is saved there (only when it
    // changed), and every module LoadLiftedModule deferred is switched on if that live code hashes the same
    // as the snapshot it was lifted from. LoadLiftedModule defers a module whose image hash matches the exe
    // only with the snapshot laid over it: before that point, the lifted code does not exist in memory.
    void SetDecryptedImageSnapshot(const std::string& path) { decrypted_snapshot_path_ = path; }
    bool DecryptedCodeReached() const { return __atomic_load_n(&decrypted_reached_, __ATOMIC_ACQUIRE); } // any thread
    size_t DeferredLiftedModules() const { return deferred_lifted_.size(); }
    // A PE32 module the guest maps by hand (VirtualAlloc, copy, own relocations and imports) and runs, such as
    // SteamStub's steamdrmp.dll: interpreting it takes minutes and its own time limit (10 s) refuses the game.
    // The first time such a module calls an import, `translate` gets it as a PE file rebuilt from memory (same
    // base, raw data = memory) and its ImageCodeHash, and returns the macky_recomp module to run it with, or ""
    // to stay in the interpreter. The same instructions run, natively; nothing in the guest's memory changes.
    // Registered only if the module's hash matches the live code, and dropped when the guest releases that memory
    // or the exe's own decrypted code starts. Only while no other lifted function is registered (one entry
    // bitmap spans them all), so before the exe's deferred module.
    using MemoryModuleTranslator = std::function<std::string(const std::vector<uint8_t>& pe_file, uint32_t code_hash)>;
    void SetMemoryModuleTranslator(MemoryModuleTranslator translate) { memory_module_translator_ = std::move(translate); }
    size_t MemoryModulesTranslated() const { return memory_modules_translated_; } // in this run
    void ClearLiftedFunctions() { lifted_fns_.clear(); lifted_bits_.clear(); }
    size_t LiftedFunctionCount() const { return lifted_fns_.size(); }
    struct LiftedStats {
        uint64_t native_calls = 0;    // lifted functions entered from the interpreter
        uint64_t interp_handoffs = 0; // s.interp: lifted code handed a frame to the interpreter
        uint64_t import_calls = 0;    // s.import_call: imports dispatched to the shims
        uint64_t abandoned_frames = 0; // nested runs ended by an outer sentinel (frames left without RET)
        uint64_t interp_steps = 0;     // steps the interpreter loop ran (the rest of the steps ran natively)
        // Lifted frames the guest left without RET (SecuROM's stubs, longjmp, an SEH catch above
        // them). *_returns: carried back by plain returns through the lifted frames (PendingUnwind);
        // *_throws: by a host C++ exception, which walks every host frame in between through
        // libunwind + dyld (findImageMappedAt per frame, twice, plus every rethrow): ~90 µs each in
        // a test process, more beside a big lifted module.
        uint64_t abandon_returns = 0; // LiftedAbandon: the guest left the innermost native frame
        uint64_t abandon_throws = 0;  //   ... from under an import (s.import_call), or unwind-by-return off
        uint64_t outer_returns = 0;   // OuterSentinelReturn: a nested run reached an outer run's sentinel
        uint64_t outer_throws = 0;    //   ... from under an import, or unwind-by-return off
        uint64_t unwind_throws = 0;   // LiftedUnwind: error, step budget or thread/process exit under lifted code
        uint64_t slice_switches = 0;  // native slices ended by kNativeSliceSteps (import, hand-off or loop back-edge)
    };
    // true (default): frames the guest leaves are dropped by plain returns through the lifted
    // code, without a host C++ exception, wherever the lifted-code contract allows it (see
    // PendingUnwind). false: always throw, as before (A/B checks, benches). MACKY_UNWIND_RETURNS=0
    // also turns it off.
    void SetUnwindByReturn(bool on) { unwind_by_return_ = on; }
    const LiftedStats& GetLiftedStats() const { return lifted_stats_; } // since the last RunFromEntry
    // Registers, flags, x87, MMX and SSE between the interpreter and lifted code. MXCSR is not
    // modelled by the interpreter.
    static void SyncToLifted(const HybridCpuState& cpu, macky_lifted::X86State& s);
    static void SyncFromLifted(const macky_lifted::X86State& s, HybridCpuState& cpu);
    // Points s at this executor: flat guest memory, fs: base and the interp / import_call hooks.
    // The hooks only work while RunFromEntry is executing a lifted function.
    void BindLiftedState(macky_lifted::X86State& s);

private:
    HybridRunResult RunFromEntryImpl(uint64_t max_steps);
    // The interpreter loop. stop_eip != 0: nested run for lifted code (s.interp / s.import_call);
    // returns with *stopped = true when EIP reaches stop_eip. Threads switch while nested too:
    // the other threads run on their own host stacks (ScheduleNext).
    HybridRunResult RunLoop(HybridCpuState& cpu, uint64_t first_step, uint32_t stop_eip, bool* stopped);
    // Runs the lifted function at cpu.eip; false (cpu untouched) if the module does not have it.
    bool CallLifted(HybridCpuState& cpu, uint64_t& step, LiftedCallFn fn);
    // Interprets from cpu.eip until EIP == stop (a fresh return sentinel); returns the steps run.
    // stop_above_esp != 0: the run also ends as soon as ESP rises above that address (the frame
    // whose slot it is was popped or left), with EIP wherever the guest went.
    uint64_t RunNested(HybridCpuState& cpu, uint64_t first_step, uint32_t stop, uint32_t stop_above_esp = 0);
    uint32_t NextNativeReturnSentinel() const;
    // v could be a return address (code in the image, a trampoline, a sentinel): s.interp only
    // plants its sentinel over such a slot.
    bool IsReturnAddressSlotValue(uint32_t v) const;
    bool FollowsCall(uint32_t va) const; // the bytes before va are a call instruction
    bool IsInGuestStack(uint32_t va); // inside the running guest thread's stack (TEB limits)
    // Hot path of every import / COM call: trampoline VA -> (name, handler) by direct index
    // ((va - kTrampolineBase) / 4), no hashing and no std::string on the way. `name` points into
    // trampoline_to_func_ and `entry` into import_handlers_ (unordered_map nodes: stable across
    // rehash; neither map erases entries while running). `entry` stays null when the handler is
    // registered after the trampoline; DispatchWrappedImport then falls back to the name lookup
    // once and caches it.
    struct TrampSlot {
        const std::string* name = nullptr;
        std::pair<const std::string, ImportHandler>* entry = nullptr;
        // Leaf import (IsLeafImport): its handler only reads the integer registers and the stack,
        // never yields, never calls guest code and never ends the thread, so lifted code calls it
        // without copying the x87 / MMX / SSE state back and forth (CallTrampolineFromLifted).
        bool leaf = false;
    };
    static bool IsLeafImport(const std::string& name);
    // s.import_call body: runs the trampoline's import for lifted code (return address on the
    // guest stack). as_interp_step: reached through s.interp, so count the step the nested
    // interpreter would have spent on the trampoline (and on each blocked retry).
    // can_return: the lifted call site returns right after (an s.interp call site), so a pending
    // unwind can go back by plain return; otherwise (s.import_call) it is thrown.
    void CallTrampolineFromLifted(macky_lifted::X86State& s, uint32_t target, TrampSlot import,
                                  const char* name, bool as_interp_step, bool can_return);
    // Cooperative scheduler on the virtual clock: picks the next runnable thread (round robin,
    // sleepers skipped, the clock jumps when every live thread is idle) and switches to it. Each
    // guest thread runs on its own host stack (fiber), so a thread can be switched out anywhere,
    // even with lifted native frames in progress; the call returns when this thread runs again,
    // with `step` refreshed to the global step count. Strictly one guest thread runs at a time.
    void ScheduleNext(HybridCpuState& cpu, uint64_t& step);
    // ScheduleNext from lifted code (blocked import, Sleep): first ends the run if the step budget
    // is spent or a stop was requested, since lifted frames have no loop condition of their own.
    void ScheduleUnderLifted(HybridCpuState& cpu, uint64_t& step);
    // MACKY_PERF_LOG=<s>: every <s> wall seconds one "[perf]" line with host rates (steps/s,
    // Present/s, share of interpreted steps, native calls, imports, handoffs). Called from ScheduleNext.
    void MaybeReportPerf(uint64_t step);
    // x86.unwind.* counters for the developer console (see LiftedStats), at most once a second.
    void PublishUnwindCounters();
    // Host stack switch to thread `to` (its fiber is created on first use). Per-stack executor
    // state (lifted frames, nesting depth, active registers) is saved and restored around it.
    void SwitchHostStack(size_t from, size_t to);
    static void FiberEntry(void* exec); // body of every fiber: RunLoop for that thread
    // Unwinds every parked fiber (FiberShutdown through its frames) and frees the stacks.
    void ShutdownFibers();
    static void LiftedInterpHook(macky_lifted::X86State& s, uint32_t eip, uint32_t frame_esp);
    static void LiftedImportHook(macky_lifted::X86State& s, uint32_t iat_va, const char* name);
    // s.preempt (a lifted loop's back-edge once icount reached s.preempt_at): ends the slice of a
    // thread that ran kNativeSliceSteps natively, then moves s.preempt_at to the next slice.
    static void LiftedPreemptHook(macky_lifted::X86State& s);
    void PreemptFromLifted(macky_lifted::X86State& s);
    bool NativeSliceExpired(uint64_t step) const {
        return step >= slice_start_step_ && step - slice_start_step_ >= kNativeSliceSteps;
    }
    // s.preempt_at for a lifted state whose icount counts from step_base: the end of this slice.
    uint64_t PreemptAt(uint64_t step_base) const {
        const uint64_t end = slice_start_step_ + kNativeSliceSteps;
        return end > step_base ? end - step_base : 0u;
    }
    // Body of s.interp. can_return: called from a lifted s.interp call site (see PendingUnwind);
    // false when an import hook runs guest code (a patched IAT slot) for s.import_call.
    void InterpFromLifted(macky_lifted::X86State& s, uint32_t eip, uint32_t frame_esp, bool can_return);
    // Lifted frames the guest left without RET, carried back without a host C++ exception.
    //
    // Contract of the generated code (X86StaticLifter, since the first hybrid module; checked by
    // test_x86_recomp): after every s.interp, lifted call or lifted_dispatch call a lifted body
    // either returns at once, or reloads its registers and compares s.eip with the return address
    // it pushed (RetCheck); on a mismatch it calls s.interp(s, s.eip, frame_esp) and returns. So a
    // hook that returns with s.eip = kUnwindEip makes every lifted frame above it return, one by
    // one, to the CallLifted that started them, as long as each hook it meets returns at once too.
    // s.import_call call sites do not check (the body goes on after the import): an unwind that
    // starts under one is thrown as before (ThrowPendingUnwind).
    //
    // Set by a nested RunLoop instead of throwing; RunNested and the hooks pass it up by returning;
    // consumed by the innermost CallLifted (kAbandon, as `catch (LiftedAbandon&)` did) or by the
    // RunNested that planted the sentinel (kOuterSentinel). Nothing schedules on the way, so it
    // never crosses a thread switch (SwitchHostStack aborts if it would).
    struct PendingUnwind {
        enum Kind : uint8_t { kNone, kAbandon, kOuterSentinel };
        Kind kind = kNone;
        uint32_t sentinel = 0; // kOuterSentinel: the outer run's stop EIP
        uint64_t step = 0;
        HybridCpuState cpu{};
    };
    PendingUnwind pending_unwind_;
    bool unwind_by_return_ = true;
    // Turns the pending unwind into the C++ exception it replaces (LiftedAbandon /
    // OuterSentinelReturn), for a hook whose lifted call site would not return.
    [[noreturn]] void ThrowPendingUnwind();
    void RegisterBuiltinShims();
    void RegisterModuleShims(); // LoadLibrary / GetModuleHandle / GetProcAddress family (x86_guest_modules.cpp)
    std::string decrypted_snapshot_path_;
    bool decrypted_reached_ = false;
    struct DeferredLifted {
        LiftedCallFn call = nullptr;
        std::vector<uint32_t> entries;
        uint32_t text_rva = 0;
        uint32_t text_size = 0;
        uint32_t text_hash = 0; // SnapshotBytesHash of the snapshot's .text
    };
    std::vector<DeferredLifted> deferred_lifted_;
    void OnDecryptedCodeReached();
    MemoryModuleTranslator memory_module_translator_;
    std::set<uint32_t> memory_module_pages_; // 64 KB blocks whose imports were already looked at
    struct MemoryModule {
        uint32_t base = 0, size = 0;
        std::vector<uint32_t> entries;
    };
    std::vector<MemoryModule> memory_modules_;
    size_t memory_modules_translated_ = 0;
    void MaybeTranslateMemoryModule(uint32_t caller_va);
    void DropMemoryModules(uint32_t base); // 0 = all
    void RebuildLiftedBitmap();
    // Guest modules (see GuestModule). Keyed by normalized name.
    std::map<std::string, GuestModule> guest_modules_;
    std::vector<uint32_t> pending_dll_inits_; // bases whose initializers have not run, in run order
    bool game_dll_loading_ = false;
    uint32_t process_init_tramp_ = 0;         // RunFromEntry: runs pending DLL initializers, then the entry
    uint32_t next_dll_tls_index_ = 1;         // implicit TLS of DLLs: index 0 is the exe's
    struct DllTls { uint32_t index = 0; std::vector<uint8_t> init; uint32_t size = 0; };
    std::vector<DllTls> dll_tls_;
    // Guest range for an image of `size` bytes: `preferred` if wholly free, else any free gap (0: none).
    uint32_t MapImageRange(uint32_t preferred, uint32_t size);
    uint32_t TrampolineForName(const std::string& name); // existing trampoline of that import, or a new one
    std::string FindGameDllFile(const std::string& name_or_path) const; // host path, empty if none
    uint32_t LoadGuestDllInternal(const std::string& guest_path, const std::string& host_path, std::string* error, int depth, bool initialize = true);
    void RegisterKernelShims();
    void RegisterWin32UiShims();
    void RegisterDirectXShims();

    // Win32 x86 SEH (x86_shims_kernel.cpp). RaiseException (search pass) and RtlUnwind (unwind
    // pass) walk the fs:[0] chain and run each EXCEPTION_REGISTRATION_RECORD handler as guest code
    // through CallGuest, one node per step; EXCEPTION_RECORD, CONTEXT and the dispatcher context
    // live on the guest stack below the caller, as in ntdll. Registered after the misc shims.
    struct SehWalk {
        bool unwind = false;       // RtlUnwind: handlers get EXCEPTION_UNWINDING, nodes are unlinked
        uint32_t record = 0;       // EXCEPTION_RECORD (guest VA)
        uint32_t context = 0;      // CONTEXT captured at the call: NtContinue restores it
        uint32_t dispatcher = 0;   // DispatcherContext dword
        uint32_t target_frame = 0; // RtlUnwind's TargetFrame (0: exit unwind)
        uint32_t ret_va = 0;       // the import's return address (== CONTEXT.Eip as captured)
    };
    void RegisterSehShims();
    // RemoveDirectory{A,W} over the VFS. Registered after RegisterKernelMiscShims, which still
    // carries the old always-TRUE RemoveDirectoryA stub.
    void RegisterFileMutationShims();
    void RegisterChangeNotificationShims(); // after RegisterSyncShims: replaces the misc stubs
    void SehStep(HybridCpuState& cpu, const SehWalk& w, uint32_t node);
    void SehAfterHandler(HybridCpuState& cpu, const SehWalk& w, uint32_t node, uint32_t disposition);
    void SehResume(HybridCpuState& cpu, const SehWalk& w); // NtContinue(CONTEXT)
    void SehFail(const std::string& why);                  // ends the run with `why`
    uint32_t seh_fail_tramp_ = 0;
    std::string seh_fail_msg_;
    // Set when an SEH resume or unwind ran under lifted frames: the nested interpreter then
    // checks whether the guest left the innermost native frame (catch block above it) and, if
    // so, drops that host frame (LiftedAbandon) instead of returning into stale native code.
    // Per host stack, like nested_depth_.
    bool seh_watch_lifted_ = false;

    bool DispatchWrappedImport(const std::string& func_name, HybridCpuState& cpu);
    // O(1) hot path. A handler may grow tramp_slots_: callers keep slot->name (stable), not the
    // TrampSlot pointer, for anything after the call.
    bool DispatchWrappedImport(TrampSlot& slot, HybridCpuState& cpu);
    bool RunImportHandler(std::pair<const std::string, ImportHandler>& entry, const std::string& func_name, HybridCpuState& cpu);
    bool WriteStaticCacheIfDecrypted(const PeImage& pe, HybridRunResult& result);

    // [main_lo_, main_hi_): the main window above the NULL guard, always committed (the first test
    // of IsGuestRangeMapped); empty until LoadPe commits it.
    bool InMainWindow(uint32_t va, size_t size) const {
        return va >= main_lo_ && static_cast<uint64_t>(va) + size <= main_hi_;
    }
    uint32_t main_lo_ = 0xFFFFFFFFu;
    uint64_t main_hi_ = 0;

    const PeImage* pe_ = nullptr;
    uint32_t guest_base_ = 0;   // start of the main window (image, heap, main stack)
    uint32_t main_size_ = 0;    // its size; committed as [max(guest_base_, 64 KB), guest_base_ + main_size_)
    uint32_t image_base_ = 0;
    GuestMemory memory_;
    std::string cache_dir_;
    std::string guest_module_path_ = "C:\\Program Files\\The Sims 2\\EP9\\TSBin\\Sims2EP9.exe";

    uint32_t text_va_start_ = 0;
    uint32_t text_va_end_ = 0;
    bool text_modified_ = false;
    uint32_t heap_cursor_ = 0;
    uint32_t heap_limit_ = 0;
    struct HeapBlock {
        uint32_t requested = 0;
        uint32_t capacity = 0;
    };
    std::unordered_map<uint32_t, HeapBlock> heap_live_;
    std::unordered_map<uint32_t, std::vector<uint32_t>> heap_free_small_; // capacity <= 64 KB -> blocks
    std::multimap<uint32_t, uint32_t> heap_free_large_;                   // capacity -> block

    // VirtualAlloc(NULL) address space, as Windows hands out the user space: 64 KB-aligned
    // reservations, lowest free gap first, and MEM_RELEASE gives the range back. The free list
    // starts as the main window between the image and the bump heap (GuestAlloc) plus the arenas
    // (VallocArena); once those are full, reservations fall back to the bump heap.
    std::map<uint32_t, uint32_t> valloc_live_; // base -> size (64 KB multiple)
    // Last valloc_live_ entry IsGuestRangeMapped hit (size<<32 | base; 0 = none): the interpreter asks
    // per access and the std::map walk was ~22 % of a slow phase. Cleared where a live entry goes away.
    mutable std::atomic<uint64_t> live_hit_{0};
    std::map<uint32_t, uint32_t> valloc_free_; // base -> size, coalesced
    uint32_t VirtualReserve(uint32_t size);    // 0 when no gap fits (ERROR_NOT_ENOUGH_MEMORY)
    bool VirtualReleaseRegion(uint32_t base);  // MEM_RELEASE: pages read as zero if handed out again
    // Explicit-address VirtualAlloc: the range leaves the free list; a MEM_RESERVE of a wholly
    // free range is also recorded so MEM_RELEASE gives it back.
    void VirtualClaim(uint32_t va, uint32_t size, bool reserve);
    void VirtualFreeInsert(uint32_t base, uint32_t size);

    // Arenas: VirtualAlloc address space outside the main window, in the free list from LoadPe
    // but committed (host PROT_READ|PROT_WRITE) only while a reservation holds it, and PROT_NONE
    // again on MEM_RELEASE. IsGuestRangeMapped finds those reservations in valloc_live_.
    //  - low:   [main window end, 0x7D000000): the rest of the 2 GB Windows user space, always.
    //           Stops below PEB.ProcessHeap (0x7D000000), the synthetic HMODULEs (0x7E000000)
    //           and the trampolines (0x7F000000).
    //  - upper: [0x81000000, 0xD0000000), 1.25 GB, only for a Large Address Aware process
    //           (IMAGE_FILE_LARGE_ADDRESS_AWARE in the exe, or SetLargeAddressAware(true) /
    //           MACKY_LARGE_ADDRESS_AWARE=1, the equivalent of the "4GB patch"). Well clear of
    //           the TEB/PEB (0x7FFDE000) and the return sentinels (0xDEAD0000, 0xDEAE0000+).
    struct VallocArena {
        uint32_t lo = 0;
        uint32_t hi = 0;
    };
    std::vector<VallocArena> valloc_arenas_;
    int large_address_aware_ = -1; // -1: from the exe header (or the env var), 0/1: forced
    bool large_address_aware_active_ = false;
    bool InVallocArena(uint64_t lo, uint64_t hi) const;
    // Explicit-address VirtualAlloc inside an arena: the 64 KB-rounded range must be wholly free;
    // it becomes a committed reservation. False if any of it is already taken.
    bool VirtualClaimArena(uint32_t va, uint32_t size);

public:
    static constexpr uint32_t kLowArenaEnd = 0x7D000000u;
    static constexpr uint32_t kUpperArenaBase = 0x81000000u;
    static constexpr uint32_t kUpperArenaEnd = 0xD0000000u;
    // Before LoadPe: give the guest the upper arena even if the exe is not Large Address Aware.
    void SetLargeAddressAware(bool on) { large_address_aware_ = on ? 1 : 0; }
    bool LargeAddressAware() const { return large_address_aware_active_; } // as decided by LoadPe

private:

    static constexpr uint32_t kNullGuardEnd = GuestMemory::kNullGuardEnd; // unmapped NULL page range, as on Windows
    static constexpr uint32_t kTebBase = 0x7FFDE000u;
    static constexpr uint32_t kTebSize = 0x4000u;
    static constexpr uint32_t kTebPageSize = 0x1000u; // the TEB proper; PEB and loader data follow
    static constexpr uint32_t kTebTlsSlots = 0xE10u;  // TEB.TlsSlots[64]
    static constexpr uint32_t kTebFlsData = 0xFB4u;   // TEB.FlsData: this thread's array of kFlsSlots values (0 = none yet)
    static constexpr uint32_t kFlsSlots = 128u;       // FLS_MAXIMUM_AVAILABLE
    // FLS (FlsAlloc family): the slot table is process-wide, the values are per thread (FlsData).
    struct FlsTable {
        bool used[kFlsSlots] = {};
        uint32_t callback[kFlsSlots] = {};            // PFLS_CALLBACK_FUNCTION, 0 = none
    } fls_;
    uint64_t tls_used_ = 0;                           // TlsAlloc bitmap (64 TEB.TlsSlots)
    // ExitProcess from any thread ends the whole run: the sentinel then stops RunLoop whichever thread hit it.
    bool process_exit_requested_ = false;
    uint32_t process_exit_code_ = 0;
    // TEB page bytes of thread `idx` (the live page for the running one); nullptr when it has none.
    uint8_t* ThreadTebBytes(size_t idx);
    // Writes `value` to slot `index` of every thread's FLS array / TEB TLS slots (alloc and free reset it).
    void ClearFlsSlotInAllThreads(uint32_t index);
    void ClearTlsSlotInAllThreads(uint32_t index);
    // A thread that ends (ExitThread or return from its start routine) runs the FlsAlloc callbacks for its
    // non-null values first. True when it started the first callback: the caller resumes the run loop and
    // the thread reaches the sentinel again, with EAX kept, once the last one returned.
    bool StartFlsThreadExitCallbacks(HybridCpuState& cpu);
    // The live TEB/PEB pages inside the flat space (fs: base); nullptr before LoadPe.
    uint8_t* TebHost() { return teb_committed_ ? memory_.data() + kTebBase : nullptr; }
    bool teb_committed_ = false;

    // VirtualAlloc at an explicit address outside the main window: committed in the flat space.
    struct DynamicRegion {
        uint32_t base = 0;
        uint32_t size = 0;
    };
    std::vector<DynamicRegion> dynamic_regions_;
    // MEM_RELEASE of dynamic_regions_[idx]: its bytes no other range covers read as zero again,
    // and host pages nothing else covers go back to PROT_NONE.
    void ReleaseDynamicRegion(size_t idx);

    static constexpr uint32_t kTrampolineBase = 0x7F000000u;
    // Committed host-side only (zero bytes) so a lifted read of an import "address" does not
    // fault the host; the interpreter still treats it as unmapped (it dispatches by EIP).
    static constexpr uint32_t kTrampolineSpan = 0x00100000u;
    uint32_t next_synth_tramp_ = kTrampolineBase + 0x10000u;
    std::unordered_map<uint32_t, std::string> trampoline_to_func_;
    std::unordered_map<std::string, ImportHandler> import_handlers_;
    static constexpr uint32_t kTrampolineStride = 4u;
    std::vector<TrampSlot> tramp_slots_;
    void MapTrampoline(uint32_t va, const std::string& name);
    TrampSlot* FindTrampoline(uint32_t va) {
        const uint32_t off = va - kTrampolineBase;
        if (off >= kTrampolineSpan) return nullptr;
        if ((off & (kTrampolineStride - 1u)) != 0) return AdoptTrampoline(va, UINT32_MAX);
        const uint32_t idx = off / kTrampolineStride;
        if (idx < tramp_slots_.size() && tramp_slots_[idx].name) {
            TrampSlot& t = tramp_slots_[idx];
            if (!t.entry) ResolveTrampolineEntry(t);
            return &t;
        }
        return AdoptTrampoline(va, idx); // written straight into trampoline_to_func_ (GetProcAddress)
    }
    // A slot mapped before its handler was registered (LoadPe maps the IAT first): looked up by name
    // once and cached in the slot itself. Lifted code passes slots by value, so resolving the copy in
    // DispatchWrappedImport hashed the import name on every lifted call (~15 % of an import).
    void ResolveTrampolineEntry(TrampSlot& t);
    TrampSlot* AdoptTrampoline(uint32_t va, uint32_t idx); // cold: map lookup, then cached in the slot

    struct GuestThread {
        uint32_t tid = 1001u;
        uint32_t handle = 0x31Fu;
        HybridCpuState cpu{};
        bool finished = false;
        bool suspended = false;   // suspend_count > 0
        uint32_t suspend_count = 0;
        uint32_t exit_code = 0;
        std::deque<std::pair<uint32_t, std::vector<uint32_t>>> apcs; // pending user APCs: (pfn, stdcall args)
        struct GuestCallFrame {
            uint32_t return_va = 0;  // where the interrupted import returns
            uint32_t esp = 0;        // the caller's ESP after that import
            GuestCallDone done;
        };
        std::vector<GuestCallFrame> guest_calls; // nested CallGuest frames (LIFO)
        uint64_t wake_us = 0;                 // Sleep(): not runnable before this virtual time
        uint64_t block_deadline_us = UINT64_MAX; // timeout of its latest blocked wait
        // MACKY_TRACE_STALL diagnostics: the import it keeps retrying and since when (0 = not blocked).
        const char* blocked_import = nullptr;
        uint64_t blocked_since_us = 0;
        bool stall_reported = false;
        // Per-thread TEB page (SEH chain, stack bounds, ClientId, TLS slots, TLS pointer),
        // swapped into kTebBase when the thread runs; empty = the live page is already its own.
        std::vector<uint8_t> teb_page;
        uint32_t last_error = 0;
    };
    std::vector<GuestThread> threads_;
    size_t current_thread_idx_ = 0;
    bool yield_requested_ = false;
    bool import_retry_requested_ = false;
    const char* dispatching_import_ = nullptr; // import whose handler is running (diagnostics)
    void ReportStalledThreads(uint64_t now);    // MACKY_TRACE_STALL
    struct PendingGuestCall {
        bool requested = false;
        uint32_t fn = 0;
        std::vector<uint32_t> args;
        GuestCallDone done;
    } pending_call_;
    uint32_t guest_call_tramp_ = 0;      // where a CallGuest target returns
    uint32_t import_return_va_ = 0;
    uint32_t override_return_va_ = 0;    // set by that trampoline: the import's real return address
    // Idle detection for the virtual clock: a slice that only retried a blocked wait did no work.
    bool slice_blocked_ = false;
    uint64_t slice_start_step_ = 0;
    size_t idle_slices_ = 0;
    // After an import handler: resolve where it returns (return_va, or the address the guest
    // call trampoline restored) and start a requested CallGuest. Sets cpu.eip either way.
    void FinishImportReturn(HybridCpuState& cpu, uint32_t return_va);
    uint32_t recent_eips_[16]{}; // ring of the last executed instruction addresses (diagnostics)
    uint32_t recent_eax_[16]{};  // EAX when each of those instructions started
    size_t recent_idx_ = 0;
    uint64_t current_step_ = 0;
    uint64_t clock_offset_us_ = 0;
    uint64_t last_clock_us_ = 0;
    ClockPolicy clock_policy_ = ClockPolicy::kDeterministic;
    int64_t wall_anchor_us_ = 0; // host monotonic us at virtual time 0 (moves when a cap forgives)
    int64_t last_query_host_us_ = 0; // host us of the last VirtualMicros() under kWallSync
    ClockSyncStats clock_sync_stats_;
    static int64_t HostMicros(); // monotonic, mach_absolute_time
    int64_t WallVirtualMicros() const { return HostMicros() - wall_anchor_us_; }
    void SyncToWall();                                                // kWallSync rules (1) and (3)
    void HoldLeadToWall(int64_t wall);                                // kWallSync rule (3)
    uint64_t PaceIdleToWall(uint64_t now, uint64_t target, bool all_asleep); // rule (2)
    uint32_t watch_write_va_ = 0; // MACKY_WATCH_WRITE: report writes that touch this guest address
    uint32_t watch_write_hits_ = 0;
    const HybridCpuState* active_cpu_ = nullptr; // running thread's registers (diagnostics)
    uint32_t next_tid_ = 1002u;
    std::vector<uint8_t> tls_template_; // implicit TLS (__declspec(thread)) initial data
    uint32_t tls_block_size_ = 4096u;
    PresentFrameCallback present_cb_;
    void* present_layer_ = nullptr;
    std::atomic<bool> present_hold_until_drawn_{false};
    std::atomic<uint64_t> present_count_{0}, drawn_present_count_{0};
    std::atomic<uint64_t> last_present_draws_{0};
    std::mutex capture_once_mu_;
    PresentFrameCallback capture_once_;
    std::atomic<bool> capture_once_pending_{false};
    std::atomic<uint64_t> present_size_{0}; // width << 32 | height of the last Present's back buffer
    std::array<int32_t, 4> present_src_{};
    bool present_src_set_ = false;
    HostInputFilter host_input_filter_;
    win32wnd::HostInput host_input_;
    // First hwnd 0x00010010, then +0x10: the hwnd the old window shims returned for the first window.
    std::shared_ptr<win32wnd::WindowManager> windows_ = std::make_shared<win32wnd::WindowManager>(0x00010010u, 0x10u);
    win32wnd::Clipboard clipboard_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<uint64_t> msg_pump_count_{0};

    std::unordered_map<uint32_t, LiftedCallFn> lifted_fns_;
    // One bit per VA from lifted_lo_, set where lifted_fns_ has an entry (RegisterLiftedFunctions).
    uint32_t lifted_lo_ = 0;
    std::vector<uint64_t> lifted_bits_;
    bool MaybeLiftedEntry(uint32_t va) const {
        const uint32_t off = va - lifted_lo_;
        const size_t word = off >> 6;
        return word < lifted_bits_.size() && ((lifted_bits_[word] >> (off & 63u)) & 1u) != 0;
    }
    std::vector<void*> lifted_modules_; // dlopen handles
    struct LoadedModule { // active modules, for the complements that call them
        uint32_t entries_hash = 0;
        LiftedCallFn call = nullptr;
    };
    std::vector<LoadedModule> loaded_modules_;
    struct LiftedFrame {
        HybridCpuState* cpu = nullptr; // interpreter registers, scratch while native code runs
        uint64_t step_base = 0;        // virtual step when the native call started
        LiftedCallFn fn = nullptr;     // module running it
        uint32_t handoff_va = 0;       // where its latest s.interp started (0: none / an import)
        uint32_t entry_esp = 0;        // guest ESP at the call (its return address slot)
        uint32_t entry_va = 0;         // native entry the interpreter called
    };
    // Native calls in progress on the running host stack, innermost last. Like nested_depth_ and
    // active_cpu_ it belongs to the running fiber: SwitchHostStack swaps it per thread.
    std::vector<LiftedFrame> lifted_frames_;
    // Latest return sentinels planted by InterpFromLifted, for the crash report: a fault near
    // 0xDEAExxxx means one overwrote a word that was not a return address.
    struct PlantedSentinel {
        uint32_t stop = 0, slot = 0, old_value = 0, eip = 0, esp = 0, entry_va = 0;
    };
    std::array<PlantedSentinel, 64> planted_{};
    uint32_t planted_idx_ = 0;
    std::string DescribePlantedSentinels(const std::string& error) const;
    uint32_t nested_depth_ = 0;              // nested interpreter loops in progress
    uint32_t nested_stop_esp_ = 0;           // innermost nested run: RunNested's stop_above_esp
    uintptr_t host_stack_low_ = 0;           // lowest usable address of the host stack running now (0: unknown)
    uint64_t run_max_steps_ = 0;

    // One host stack per guest thread (same OS thread, user-mode stack switch, so there is no
    // concurrency at all). fibers_[i] belongs to threads_[i]; [0] is the caller's own stack.
    struct HostFiber {
        void* stack = nullptr;  // mmap: guard page at the bottom, then the stack
        size_t stack_size = 0;
        void* sp = nullptr;     // saved stack pointer while switched out
        bool started = false;   // has a stack and an initial frame
        bool done = false;      // FiberEntry finished: never switched to again
    };
    std::vector<HostFiber> fibers_;
    bool run_ended_ = false;      // a fiber ended the run: the main stack returns ended_result_
    bool fiber_shutdown_ = false; // ShutdownFibers: a resumed fiber unwinds instead of running
    HybridRunResult ended_result_;
    HybridCpuState ended_cpu_{};
    std::exception_ptr run_exception_; // escaped a fiber's RunLoop: rethrown by RunFromEntry
    LiftedStats lifted_stats_;
};

} // namespace macky
