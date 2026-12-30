// MACKY_THREADS=concurrent (docs/hilos-invitados-estudio.md, section 12): guest threads in parallel, translated and interpreted.
// The guest program is assembled here with clang and translated with macky_recomp (argv[1]). argv[2] = repetitions.

#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_d3d12_bridge.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_ws2_32.hpp"

#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;
using macky::X64Thread;
using macky::X64ThreadMode;

namespace {

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)

#if __has_feature(thread_sanitizer)
constexpr uint64_t kSlow = 10; // less work in each test
#else
constexpr uint64_t kSlow = 1;
#endif
constexpr uint64_t kBase = 0x140000000ull;
constexpr uint32_t kText = 0x1000, kPdata = 0x3000, kData = 0x4000, kDataSize = 0x10000;

// Every function gets RCX = the shared block below, except `spin` (its own {stop flag pointer, counter}).
enum Fn { Entry, HostMain, Atomics, Section, Spin, Memory, Producer, Consumer, Ping, Victim, Caller, Ticker, Stepper, Locks, Table, Wide, Clocks, Split, SplitCold, Cases, CasesJump, Repeat, SbTranslated, SbInterpreted, kFns };
constexpr int kListed = SbInterpreted; // the rest is not in .pdata, so macky_recomp does not know it: always interpreted
const char* const kAsm = R"(
.intel_syntax noprefix
.text
base:
.macro fn name
  .p2align 4
  \name:
.endm
.long entry-base, entry_e-base, host_main-base, host_main_e-base, atomics-base, atomics_e-base, section-base, section_e-base
.long spin-base, spin_e-base, memory-base, memory_e-base, producer-base, producer_e-base, consumer-base, consumer_e-base
.long ping-base, ping_e-base, victim-base, victim_e-base, caller-base, caller_e-base, ticker-base, ticker_e-base
.long stepper-base, stepper_e-base, locks-base, locks_e-base, table-base, table_e-base, wide-base, wide_e-base, clocks-base, clocks_e-base
.long split-base, split_e-base, split_cold-base, split_cold_e-base, cases-base, cases_e-base, cases_jump-base, cases_jump_e-base, repeat-base, repeat_e-base
.long sb_translated-base, sb_translated_e-base, sb_interpreted-base, sb_interpreted_e-base
fn entry
  ret
entry_e:
fn host_main
  sub rsp, 0x28
  call qword ptr [rcx+0x200]
  add rsp, 0x28
  ret
host_main_e:
fn atomics                    # every kind of locked counter, and a plain one under an xchg spin lock
  mov r8, [rcx]
1: lock inc dword ptr [rcx+0x40]
  mov eax, 1
  lock xadd [rcx+0x80], rax
  mov rax, [rcx+0xC0]
2: lea rdx, [rax+1]
  lock cmpxchg [rcx+0xC0], rdx
  jne 2b
3: mov eax, 1
  xchg [rcx+0x100], eax
  test eax, eax
  jz 5f
4: pause
  cmp dword ptr [rcx+0x100], 0
  jne 4b
  jmp 3b
5: inc qword ptr [rcx+0x108]
  mov dword ptr [rcx+0x100], 0
  dec r8
  jnz 1b
  xor eax, eax
  ret
atomics_e:
fn section                    # a plain counter under a CRITICAL_SECTION
  push rbx
  push rsi
  sub rsp, 0x28
  mov rbx, rcx
  mov rsi, [rbx]
1: lea rcx, [rbx+0x300]
  call qword ptr [rbx+0x208]
  inc qword ptr [rbx+0x140]
  lea rcx, [rbx+0x300]
  call qword ptr [rbx+0x210]
  dec rsi
  jnz 1b
  add rsp, 0x28
  pop rsi
  pop rbx
  ret
section_e:
fn spin
  mov rdx, [rcx]
1: inc qword ptr [rcx+8]
  cmp dword ptr [rdx], 0
  je 1b
  mov eax, 0x77
  ret
spin_e:
fn memory                     # allocates, fills, checks and frees
  push rbx
  push rsi
  push rdi
  sub rsp, 0x20
  mov rbx, rcx
  mov rsi, [rbx]
1: xor ecx, ecx
  mov edx, 0x20000
  mov r8d, 0x3000
  mov r9d, 4
  call qword ptr [rbx+0x218]
  mov rdi, rax
  xor ecx, ecx
2: lea rdx, [rdi+rcx]
  cmp qword ptr [rdx], 0      # fresh pages are zero
  jne 9f
  mov [rdx], rdx
  add ecx, 0x800
  cmp ecx, 0x20000
  jb 2b
  xor ecx, ecx
3: lea rdx, [rdi+rcx]
  cmp [rdx], rdx
  jne 9f
  add ecx, 0x800
  cmp ecx, 0x20000
  jb 3b
  mov rcx, rdi
  xor edx, edx
  mov r8d, 0x8000
  call qword ptr [rbx+0x220]
  dec rsi
  jnz 1b
  jmp 8f
9: lock inc qword ptr [rbx+0x180]
8: add rsp, 0x20
  pop rdi
  pop rsi
  pop rbx
  ret
memory_e:
fn producer                   # message passing: data, then flag, both plain stores
  mov r8, [rcx]
  mov eax, 1
1: mov rdx, [rcx+0x480]
  inc rdx
  cmp rdx, rax
  jne 1b
  mov [rcx+0x400], rax
  mov [rcx+0x440], rax
  inc rax
  dec r8
  jnz 1b
  ret
producer_e:
fn consumer
  mov r8, [rcx]
  mov eax, 1
1: cmp [rcx+0x440], rax
  jne 1b
  cmp [rcx+0x400], rax
  je 2f
  lock inc qword ptr [rcx+0x180]
2: mov [rcx+0x480], rax
  inc rax
  dec r8
  jnz 1b
  ret
consumer_e:
fn ping                       # waits [rcx+8], signals [rcx+16], n = [rcx+24] times; [rcx] = shared block
  push rbx
  push rsi
  push rdi
  sub rsp, 0x20
  mov rbx, rcx
  mov rdi, [rcx]
  mov rsi, [rbx+24]
1: mov rcx, [rbx+8]
  mov edx, -1
  call qword ptr [rdi+0x228]
  inc qword ptr [rdi+0x1C0]
  mov rcx, [rbx+16]
  call qword ptr [rdi+0x230]
  dec rsi
  jnz 1b
  add rsp, 0x20
  pop rdi
  pop rsi
  pop rbx
  ret
ping_e:
fn victim                     # its immediate is rewritten while the others call it
  mov eax, 7
  ret
victim_e:
fn caller                     # the value victim returns never goes back once the writer has published it
  push rbx
  push rsi
  sub rsp, 0x28
  mov rbx, rcx
1: mov esi, [rbx+0x4C0]
  call victim
  inc qword ptr [rbx+0x500]
  cmp eax, esi
  jae 2f
  lock inc qword ptr [rbx+0x180]
2: call stepper
  cmp eax, edx
  jae 3f
  lock inc qword ptr [rbx+0x180]
3: cmp dword ptr [rbx+0x540], 0
  je 1b
  add rsp, 0x28
  pop rsi
  pop rbx
  ret
caller_e:
fn ticker                     # calls an import in every turn until told to stop
  push rbx
  sub rsp, 0x20
  mov rbx, rcx
1: call qword ptr [rbx+0x238]
  cmp dword ptr [rbx+0x540], 0
  je 1b
  add rsp, 0x20
  pop rbx
  ret
ticker_e:
fn stepper                    # as victim, after an instruction the interpreter runs: it may wait there for the executor lock
  push rdi
  sub rsp, 16
  mov rdi, rsp
  xor eax, eax
  mov ecx, 1
  rep stosb
  mov edx, [rbx+0x4C0]
  mov eax, 7
  add rsp, 16
  pop rdi
  ret
stepper_e:
fn locks                      # an SRW lock (exclusive, then shared) and a std::mutex, each around plain counters
  push rbx
  push rsi
  push rdi
  sub rsp, 0x20
  mov rbx, rcx
  mov rsi, [rbx]
1: lea rcx, [rbx+0x600]
  call qword ptr [rbx+0x240]
  inc qword ptr [rbx+0x608]
  inc qword ptr [rbx+0x610]
  lea rcx, [rbx+0x600]
  call qword ptr [rbx+0x248]
  lea rcx, [rbx+0x640]
  call qword ptr [rbx+0x250]
  inc qword ptr [rbx+0x6C0]
  lea rcx, [rbx+0x640]
  call qword ptr [rbx+0x258]
  lea rcx, [rbx+0x600]
  call qword ptr [rbx+0x260]
  mov rdi, [rbx+0x610]
  cmp rdi, [rbx+0x608]        # nobody writes while it is held shared
  je 2f
  lock inc qword ptr [rbx+0x180]
2: lea rcx, [rbx+0x600]
  call qword ptr [rbx+0x268]
  mov ecx, 200                # outside every lock: often there is nobody waiting
3: dec ecx
  jnz 3b
  dec rsi
  jnz 1b
  add rsp, 0x20
  pop rdi
  pop rsi
  pop rbx
  ret
locks_e:
fn table                      # calls a list of imports: {function, 3 arguments, xmm0, xmm1, result, xmm0 after}
  push rbx
  push rsi
  sub rsp, 0x28
  mov rbx, [rcx]
  mov rsi, [rcx+8]
1: mov rcx, [rbx+8]
  mov rdx, [rbx+16]
  mov r8, [rbx+24]
  movsd xmm0, qword ptr [rbx+32]
  movsd xmm1, qword ptr [rbx+40]
  call qword ptr [rbx]
  mov [rbx+48], rax
  movups [rbx+56], xmm0
  add rbx, 72
  dec rsi
  jnz 1b
  add rsp, 0x28
  pop rsi
  pop rbx
  ret
table_e:
fn wide                       # the list at [rcx], [rcx+8] entries: {function, 8 arguments, result}, all of it [rcx+0x10] times
  push rbx
  push rsi
  push rdi
  push r12
  sub rsp, 0x48
  mov r12, rcx
  mov rdi, [rcx+0x10]
1: mov rbx, [r12]
  mov rsi, [r12+8]
2: mov rax, [rbx+40]
  mov [rsp+0x20], rax
  mov rax, [rbx+48]
  mov [rsp+0x28], rax
  mov rax, [rbx+56]
  mov [rsp+0x30], rax
  mov rax, [rbx+64]
  mov [rsp+0x38], rax
  mov rcx, [rbx+8]
  mov rdx, [rbx+16]
  mov r8, [rbx+24]
  mov r9, [rbx+32]
  call qword ptr [rbx]
  mov [rbx+72], rax
  add rbx, 80
  dec rsi
  jnz 2b
  dec rdi
  jnz 1b
  add rsp, 0x48
  pop r12
  pop rdi
  pop rsi
  pop rbx
  ret
wide_e:
fn clocks                     # reads its two counters and rdtsc in turn: none goes back, and each fits between the others
  push rbx
  push rsi
  push rdi
  sub rsp, 0x30
  mov rbx, rcx
  mov rsi, [rbx]
  xor edi, edi                # the last reading, 10 MHz
1: lea rcx, [rsp+0x28]
  call qword ptr [rbx+0x270]
  mov rax, [rsp+0x28]
  cmp rax, rdi
  jae 2f
  lock inc qword ptr [rbx+0x180]
2: mov rdi, rax
  call qword ptr [rbx+0x278]
  cmp rax, rdi
  jae 3f
  lock inc qword ptr [rbx+0x180]
3: mov rdi, rax
  rdtsc
  shl rdx, 32
  or rax, rdx
  xor edx, edx
  mov ecx, 300                # 3 GHz
  div rcx
  cmp rax, rdi
  jae 4f
  lock inc qword ptr [rbx+0x180]
4: mov rdi, rax
  dec rsi
  jnz 1b
  add rsp, 0x30
  pop rdi
  pop rsi
  pop rbx
  ret
clocks_e:
fn split                      # one function in two .pdata chunks that jump into the middle of each other, with a frame on the stack
  push rbx
  sub rsp, 0x20
  mov rbx, rcx
  mov r8, [rcx]
  xor eax, eax
1: test r8b, 1
  jnz split_odd
  add rax, 3
split_back:
  dec r8
  jnz 1b
  mov [rbx+0x700], rax
  add rsp, 0x20
  pop rbx
  ret
split_e:
fn split_cold
  add rax, 1000000
  jmp split_back
split_odd:
  add rax, 5
  jmp split_back
split_cold_e:
fn cases                      # a switch cut in two chunks: its bounds and its table's address in this one, the jump and most cases in the next
  push rbx
  sub rsp, 0x20
  mov rbx, rcx
  mov r8, [rcx]
  xor eax, eax
cases_next:
  mov ecx, r8d
  and ecx, 3
  lea rdx, [rip + cases_table]
  cmp ecx, 3
  ja cases_done
  jmp cases_jump
cases_3: add rax, 1000
  jmp cases_done
cases_e:
cases_jump:
  mov ecx, [rdx + rcx*4]
  movsxd rcx, ecx
  add rcx, rdx
  jmp rcx
cases_0: add rax, 1
  jmp cases_done
cases_1: add rax, 10
  jmp cases_done
cases_2: add rax, 100
cases_done:
  dec r8
  jnz cases_next
  mov [rbx+0x700], rax
  add rsp, 0x20
  pop rbx
  ret
cases_jump_e:
  .p2align 2
cases_table: .long cases_0-cases_table, cases_1-cases_table, cases_2-cases_table, cases_3-cases_table
fn repeat                     # calls the import at [rcx] until it answers something else than 0
  push rbx
  sub rsp, 0x20
  mov rbx, rcx
1: call qword ptr [rbx]
  test eax, eax
  jz 1b
  add rsp, 0x20
  pop rbx
  ret
repeat_e:
.macro litmus mine, other, turn, theirs, saw, check  # store buffering: store one word, LOCK CMPXCHG (never equal) the other
  mov r8, [rcx]
  xor r9d, r9d
1: inc r9
  mov [rcx+\turn], r9
2: pause
  cmp [rcx+\theirs], r9
  jb 2b
  mov eax, 5
  mov edx, 7
  mov dword ptr [rcx+\mine], 1
  lock cmpxchg [rcx+\other], edx
  mov [rcx+\saw], eax
  inc r9
  mov [rcx+\turn], r9
3: pause
  cmp [rcx+\theirs], r9
  jb 3b
  .if \check
  mov eax, [rcx+0x2200]
  or eax, [rcx+0x2280]
  jnz 4f
  lock inc qword ptr [rcx+0x180]  # both saw 0: some store became visible after its thread's locked load
4: mov dword ptr [rcx+\mine], 0
  mov dword ptr [rcx+\other], 0
  .endif
  inc r9
  mov [rcx+\turn], r9
5: pause
  cmp [rcx+\theirs], r9
  jb 5b
  dec r8
  jnz 1b
  ret
.endm
fn sb_translated
  litmus 0x2000, 0x2080, 0x2100, 0x2180, 0x2200, 1
sb_translated_e:
fn sb_interpreted
  litmus 0x2080, 0x2000, 0x2180, 0x2100, 0x2280, 0
sb_interpreted_e:
)";

struct Image {
    std::vector<uint8_t> pe;
    uint32_t at[kFns][2]{}; // RVAs
};

std::string Quote(const std::filesystem::path& p) { return "'" + p.string() + "'"; }

Image BuildImage(const std::filesystem::path& dir) {
    std::ofstream(dir / "g.s") << kAsm;
    CHECK(std::system(("xcrun clang -target x86_64-pc-windows-msvc -c " + Quote(dir / "g.s") + " -o " + Quote(dir / "g.obj")).c_str()) == 0);
    std::ifstream in(dir / "g.obj", std::ios::binary);
    const std::vector<char> o((std::istreambuf_iterator<char>(in)), {});
    auto r32 = [&](size_t off) { uint32_t v; std::memcpy(&v, o.data() + off, 4); return v; };
    CHECK(o.size() > 60 && std::memcmp(o.data() + 20, ".text", 5) == 0);
    const uint32_t size = r32(20 + 16), raw = r32(20 + 20);
    CHECK(size && size < 0x1000);

    Image im;
    std::vector<uint8_t>& f = im.pe;
    f.assign(0x400 + 0x1000 + 0x200, 0);
    auto put = [&](size_t off, auto v) { std::memcpy(f.data() + off, &v, sizeof v); };
    put(0, uint16_t{0x5A4D}); put(0x3C, 0x80u); put(0x80, 0x4550u);
    put(0x84, uint16_t{0x8664}); put(0x86, uint16_t{3}); put(0x94, uint16_t{240}); put(0x96, uint16_t{0x22});
    const size_t opt = 0x98;
    put(opt, uint16_t{0x20B}); put(opt + 24, kBase); put(opt + 32, 0x1000u); put(opt + 36, 0x200u);
    put(opt + 56, kData + kDataSize); put(opt + 60, 0x400u); put(opt + 68, uint16_t{3});
    put(opt + 72, uint64_t{0x100000}); put(opt + 80, uint64_t{0x1000}); put(opt + 108, 16u);
    put(opt + 112 + 3 * 8, kPdata); put(opt + 116 + 3 * 8, uint32_t{kListed * 12});
    auto sec = [&](int i, const char* n, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t ch) {
        const size_t s = opt + 240 + static_cast<size_t>(i) * 40;
        std::memcpy(f.data() + s, n, std::strlen(n));
        put(s + 8, vsize); put(s + 12, va); put(s + 16, rsize); put(s + 20, roff); put(s + 36, ch);
    };
    sec(0, ".text", 0x1000, kText, 0x1000, 0x400, 0x60000020u);
    sec(1, ".pdata", 0x200, kPdata, 0x200, 0x1400, 0x40000040u);
    sec(2, ".data", kDataSize, kData, 0, 0, 0xC0000040u);
    std::memset(f.data() + 0x400, 0xCC, 0x1000);
    std::memcpy(f.data() + 0x400, o.data() + raw, size);
    for (int i = 0; i < kFns; ++i) {
        for (int j = 0; j < 2; ++j) {
            im.at[i][j] = kText + r32(raw + static_cast<size_t>(i) * 8 + static_cast<size_t>(j) * 4);
            if (i < kListed) put(0x1400 + static_cast<size_t>(i) * 12 + static_cast<size_t>(j) * 4, im.at[i][j]);
        }
        if (i < kListed) put(0x1400 + static_cast<size_t>(i) * 12 + 8, kPdata + 0x1F0);
    }
    f[0x1400 + 0x1F0] = 1; // UNWIND_INFO version 1, no codes
    put(opt + 16, im.at[Entry][0]);
    return im;
}

struct Guest {
    X64HybridExecutor ex;
    const Image& im;
    std::function<void(Guest&)> script;
    static constexpr uint64_t kShared = kBase + kData;

    Guest(const Image& image, const std::string& module, X64ThreadMode mode) : im(image) {
        ex.SetThreadMode(mode);
        macky::Pe64Image pe;
        CHECK(pe.LoadFromBytes(im.pe) && ex.LoadPe(pe));
        if (!module.empty()) {
            std::string err;
            const bool ok = ex.LoadNativeModule(module, err);
            if (!ok) std::fprintf(stderr, "%s\n", err.c_str());
            CHECK(ok);
        }
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        ex.RegisterImport("ConcurrentTestScript", [this](X64CpuState&, X64HybridExecutor&) { script(*this); return true; });
        const char* const imports[] = {"ConcurrentTestScript", "EnterCriticalSection", "LeaveCriticalSection", "VirtualAlloc", "VirtualFree",
                                       "WaitForSingleObject", "SetEvent", "GetCurrentThreadId", "AcquireSRWLockExclusive", "ReleaseSRWLockExclusive",
                                       "_Mtx_lock", "_Mtx_unlock", "AcquireSRWLockShared", "ReleaseSRWLockShared", "QueryPerformanceCounter",
                                       "_Query_perf_counter"};
        for (size_t i = 0; i < std::size(imports); ++i) Set(0x200 + 8 * i, ex.AddImportTrampoline("kernel32.dll", imports[i]));
    }
    uint64_t Address(Fn f) const { return kBase + im.at[f][0]; }
    void Set(uint64_t off, uint64_t v) { CHECK(ex.WriteU64(kShared + off, v)); }
    uint64_t Get(uint64_t off) { uint64_t v = 0; CHECK(ex.ReadU64(kShared + off, v)); return v; }
    X64Thread& Start(Fn f, uint64_t param = kShared) {
        CHECK(ex.CreateGuestThread(Address(f), param, {}));
        return *const_cast<X64Thread*>(ex.Threads().back());
    }
    void Pause(uint64_t us) { ex.BlockCurrentThread([] { return false; }, false, us, "test pause"); }
    void Progress(uint64_t off, uint64_t past) { // it moves again, however busy the lock is; a lost wake never would
        for (int i = 0; i < 2000 && Get(off) <= past; ++i) Pause(1000);
        CHECK(Get(off) > past);
    }
    void Join(const std::vector<X64Thread*>& ts) {
        const auto r = ex.BlockCurrentThread([&] { for (auto* t : ts) if (t->state != X64Thread::State::Finished) return false; return true; }, false, 60000000 * kSlow, "test join");
        CHECK(r == X64HybridExecutor::WaitResult::Ready);
    }
    void Run(std::function<void(Guest&)> s) {
        script = std::move(s);
        ex.Cpu().gpr[X64CpuState::RCX] = kShared;
        const auto r = ex.Run(Address(HostMain), 0);
        if (r.reason != X64StopReason::Returned) std::fprintf(stderr, "stopped: %s (rip 0x%llx)\n", r.error.c_str(), static_cast<unsigned long long>(r.rip));
        CHECK(r.reason == X64StopReason::Returned);
    }
};

struct Config { const char* name; std::string module; X64ThreadMode mode; uint64_t scale; };

void Counters(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    constexpr uint64_t kThreads = 8;
    const uint64_t n = 20000 / c.scale / kSlow;
    g.Set(0, n);
    g.ex.CallGuest(g.ex.AddImportTrampoline("kernel32.dll", "InitializeCriticalSection"), {Guest::kShared + 0x300});
    g.Run([&](Guest& s) {
        std::vector<X64Thread*> ts;
        for (uint64_t i = 0; i < kThreads; ++i) ts.push_back(&s.Start(Atomics));
        s.Join(ts);
        ts.clear();
        for (uint64_t i = 0; i < kThreads; ++i) ts.push_back(&s.Start(Section));
        s.Join(ts);
    });
    for (uint64_t off : {0x40, 0x80, 0xC0, 0x108, 0x140}) {
        if (g.Get(off) != kThreads * n) std::fprintf(stderr, "[%s] counter 0x%llx: %llu of %llu\n", c.name, (unsigned long long)off, (unsigned long long)g.Get(off), (unsigned long long)(kThreads * n));
        CHECK(g.Get(off) == kThreads * n);
    }
}

// Many more threads than cores, all after the executor lock: it must not get slower with the length of its queue.
void Crowd(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    constexpr uint64_t kThreads = 48;
    const uint64_t n = 2000 / (c.scale > 1 ? 4 : 1) / kSlow;
    g.Set(0, n);
    g.ex.CallGuest(g.ex.AddImportTrampoline("kernel32.dll", "InitializeCriticalSection"), {Guest::kShared + 0x300});
    const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    g.Run([&](Guest& s) {
        std::vector<X64Thread*> ts;
        for (uint64_t i = 0; i < kThreads; ++i) ts.push_back(&s.Start(Section));
        s.Join(ts);
    });
    const double took = static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1e9;
    if (std::getenv("VERBOSE")) std::fprintf(stderr, "  %.2f s, %.0fk locks/s, longest wait %.1f ms\n", took, static_cast<double>(g.ex.GetLockStats().acquires) / took / 1e3, static_cast<double>(g.ex.GetLockStats().longest_wait_ns) / 1e6);
    CHECK(g.Get(0x140) == kThreads * n);
    CHECK(took < 4 * static_cast<double>(kSlow));
}

// An audio mixer has a block every 10 ms and takes the executor lock hundreds of times in each: at TIME_CRITICAL it goes before
// the threads that already wait.
void TimeCritical(const Image& im, const Config& c) {
    if (c.mode == X64ThreadMode::Serial || c.module.empty()) return; // no lock; or kept from one import to the next, in the interpreter
    constexpr uint64_t kBusy = 8, kProbes = 300, kHoldNs = 50000;
    uint64_t wait = ~0ull;
    for (int attempt = 0; attempt < 5 && wait > 3 * kHoldNs; ++attempt) { // other programs may take its core
        Guest g(im, c.module, c.mode);
        std::vector<uint64_t> at; // when each probe got the lock
        bool done = false;
        g.ex.RegisterImport("TestHold", [&](X64CpuState& cpu, X64HybridExecutor&) {
            const uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (done ? 0 : kHoldNs);
            while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until) {}
            cpu.gpr[X64CpuState::RAX] = done;
            return true;
        });
        g.ex.RegisterImport("TestProbe", [&](X64CpuState& cpu, X64HybridExecutor&) {
            at.push_back(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
            done = at.size() == kProbes;
            cpu.gpr[X64CpuState::RAX] = done;
            return true;
        });
        const uint64_t hold = g.ex.AddImportTrampoline("kernel32.dll", "TestHold"), probe = g.ex.AddImportTrampoline("kernel32.dll", "TestProbe");
        g.Set(0x1000, probe);
        g.Set(0x1040, hold);
        g.Run([&](Guest& s) {
            std::vector<X64Thread*> ts;
            for (uint64_t i = 0; i < kBusy; ++i) ts.push_back(&s.Start(Repeat, Guest::kShared + 0x1040));
            ts.push_back(&s.Start(Repeat, Guest::kShared + 0x1000));
            __atomic_store_n(&ts.back()->priority, 15, __ATOMIC_RELAXED);
            s.Join(ts);
        });
        for (size_t i = at.size() - 1; i; --i) at[i] -= at[i - 1];
        std::sort(at.begin() + 1, at.end());
        wait = at[kProbes * 9 / 10];
    }
    if (std::getenv("VERBOSE")) std::fprintf(stderr, "  9 of 10 waits under %.0f us\n", static_cast<double>(wait) / 1e3);
    CHECK(wait <= 3 * kHoldNs * kSlow); // about one hold; over 1 ms in the queue of the others
}

// Locks taken and given back without the executor lock while other threads wait for them in their shims: nobody gets in twice
// and no wake is lost (one costs 100 ms, and is counted).
void InlineLocks(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    constexpr uint64_t kThreads = 6;
    const uint64_t n = 20000 / c.scale / kSlow;
    g.Set(0, n);
    g.ex.CallGuest(g.ex.AddImportTrampoline("msvcp140.dll", "_Mtx_init_in_situ"), {Guest::kShared + 0x640, 1});
    g.Run([&](Guest& s) {
        std::vector<X64Thread*> ts;
        for (uint64_t i = 0; i < kThreads; ++i) ts.push_back(&s.Start(Locks));
        s.Join(ts);
    });
    if (std::getenv("VERBOSE"))
        std::fprintf(stderr, "  %llu of %llu imports without the lock, %llu late wakes\n", static_cast<unsigned long long>(g.ex.GetNativeStats().inline_imports),
                     static_cast<unsigned long long>(kThreads * n * 6), static_cast<unsigned long long>(g.ex.GetLockStats().late_wakes));
    CHECK(g.Get(0x608) == kThreads * n && g.Get(0x610) == kThreads * n && g.Get(0x6C0) == kThreads * n);
    CHECK(g.Get(0x180) == 0 && g.Get(0x600) == 0 && g.Get(0x688) == 0xFFFFFFFFull);
    CHECK(g.ex.GetLockStats().late_wakes == 0);
}

// A jump between the chunks of a split function stays in its frame: no executor run waits for a return that is none.
void SplitFunction(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    const uint64_t n = 200000 / c.scale;
    g.Set(0, n);
    for (int i = 0; i < 3; ++i) { // the first call verifies the chunks
        g.ex.CallGuest(g.Address(Split), {Guest::kShared});
        CHECK(!g.ex.GuestCallFailed() && g.Get(0x700) == n / 2 * 8);
    }
    CHECK(g.ex.GetNativeStats().abandoned == 0 && g.ex.GetNativeStats().call_hooks < 10);
    for (int i = 0; i < 3; ++i) {
        g.ex.CallGuest(g.Address(Cases), {Guest::kShared});
        CHECK(!g.ex.GuestCallFailed() && g.Get(0x700) == n / 4 * 1111);
    }
    CHECK(g.ex.GetNativeStats().abandoned <= 1 && g.ex.GetNativeStats().call_hooks < 10); // 1: the jump that verifies the second chunk
}

// A locked instruction is a full barrier even when it writes nothing: a store before it is visible before what it reads.
void StoreBuffering(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    g.Set(0, c.mode == X64ThreadMode::Serial ? 20 : 20000 / c.scale / kSlow);
    g.Run([](Guest& s) { s.Join({&s.Start(SbTranslated), &s.Start(SbInterpreted)}); });
    CHECK(g.Get(0x180) == 0);
}

// An inline version belongs to the handler it was written for: not to one that replaces it for one DLL, nor to what a trampoline
// means after Reset.
void ReplacedImports(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    auto call = [&](uint64_t import) {
        const uint64_t w[9] = {import, 'A'};
        CHECK(g.ex.WriteMem(Guest::kShared + 0x2000, w, sizeof w));
        g.Set(0, Guest::kShared + 0x2000);
        g.Set(8, 1);
        g.ex.CallGuest(g.Address(Table), {Guest::kShared});
        CHECK(!g.ex.GuestCallFailed());
        return static_cast<uint32_t>(g.Get(0x2000 + 48));
    };
    auto answer = [](uint64_t v) { return [v](X64CpuState& cpu, X64HybridExecutor&) { cpu.gpr[X64CpuState::RAX] = v; return true; }; };
    const uint64_t lower = g.ex.AddImportTrampoline("ucrtbase.dll", "tolower");
    for (int i = 0; i < 3; ++i) CHECK(call(lower) == 'a');
    g.ex.RegisterImport("ucrtbase.dll!tolower", answer(1234));
    for (int i = 0; i < 3; ++i) CHECK(call(lower) == 1234);

    macky::Pe64Image pe;
    CHECK(pe.LoadFromBytes(im.pe) && g.ex.LoadPe(pe)); // Reset: the trampolines start again
    std::string err;
    if (!c.module.empty()) CHECK(g.ex.LoadNativeModule(c.module, err));
    g.ex.RegisterImport("TestOther", answer(99));
    uint64_t other = 0;
    for (int i = 0; other != lower; ++i) {
        CHECK(i < 1000);
        other = g.ex.AddImportTrampoline("test.dll", i ? "TestOther" + std::to_string(i) : "TestOther");
        if (other != lower) g.ex.RegisterImport("TestOther" + std::to_string(i + 1), answer(99));
    }
    for (int i = 0; i < 3; ++i) CHECK(call(other) == 99);
}

// QueryPerformanceCounter, _Query_perf_counter and rdtsc are one clock, whether each is read inline, by its shim or by the interpreter.
void OneClock(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    g.Set(0, 20000 / c.scale / kSlow);
    g.Run([&](Guest& s) {
        std::vector<X64Thread*> ts;
        for (int i = 0; i < 4; ++i) ts.push_back(&s.Start(Clocks));
        for (int i = 0; i < 20; ++i) { s.ex.AdvanceVirtualClock(50); s.Pause(100); }
        s.Join(ts);
    });
    CHECK(g.Get(0x180) == 0);
}

// Every import with an inline version gives what its shim gives.
void InlineAnswers(const Image& im, const Config& c) {
    constexpr uint64_t kText8 = Guest::kShared + 0x8000, kList = Guest::kShared + 0x2000;
    struct Call { const char* name; uint64_t a, b, c; double x, y; bool one_float; };
    std::vector<Call> calls;
    for (const char* f : {"sin", "cos", "tan", "asin", "acos", "atan", "exp", "log", "log10", "log2", "sqrt", "ceil", "floor", "round", "atan2", "pow", "fmod"})
        for (double x : {0.75, -2.5, 0.0}) calls.push_back({f, 0, 0, 0, x, 1.5, false});
    for (const char* f : {"sinf", "cosf", "tanf", "asinf", "acosf", "atanf", "expf", "exp2f", "logf", "log2f", "sqrtf", "ceilf", "floorf", "roundf", "atan2f", "powf", "fmodf"})
        for (double x : {0.75, -2.5, 0.0}) calls.push_back({f, 0, 0, 0, x, 1.5, true});
    for (const char* f : {"towlower", "tolower"})
        for (uint64_t ch : {'A', 'Z', '[', 'z', '@'}) calls.push_back({f, ch, 0, 0, 0, 0, false});
    calls.push_back({"GetCurrentThreadId", 0, 0, 0, 0, 0, false});
    // Strings at +0, +0x40... of each block; the last pair lies across a page.
    const std::vector<std::string> text = {"Hello World", "hello world", "Hello", "", "hellp", "HELLO WORLD!", "Z[", "z{"};
    const uint64_t narrow = kText8, wide = kText8 + 0x800, across = kText8 + 0x1000 - 6, scratch = kText8 + 0x2000;
    for (size_t i = 0; i < text.size(); ++i)
        for (size_t j = 0; j < text.size(); ++j) {
            for (const char* f : {"_stricmp", "_strnicmp"}) calls.push_back({f, narrow + 64 * i, narrow + 64 * j, 5, 0, 0, false});
            for (const char* f : {"wcscmp", "wcsncmp", "_wcsicmp", "_wcsnicmp"}) calls.push_back({f, wide + 64 * i, wide + 64 * j, 5, 0, 0, false});
            calls.push_back({"memcmp", narrow + 64 * i, narrow + 64 * j, 7, 0, 0, false});
        }
    for (uint64_t n : {0ull, 3ull, 9ull}) {
        calls.push_back({"_wcsnicmp", wide, across, n, 0, 0, false});
        calls.push_back({"wcsncmp", across, wide, n, 0, 0, false});
        calls.push_back({"memcmp", wide, across, n, 0, 0, false});
        calls.push_back({"memcpy", scratch + 0x100 * n, across, 2 * n, 0, 0, false});
        calls.push_back({"memset", scratch + 0x1000 - 4, 0x5A + n, 3 * n, 0, 0, false});
        calls.push_back({"memmove", scratch + 0x103, scratch + 0x100, n, 0, 0, false});
    }
    // Numbers: end pointer, bases, limits (ERANGE is the shim's), nothing to read, and one across a page.
    const std::vector<std::string> number = {"42", "  -17px", "0x1fz", "077", "99999999999999999999", "2147483648", "-2147483648", "px", "+7"};
    const uint64_t narrow_n = kText8 + 0x400, wide_n = kText8 + 0x1100, across_n = kText8 + 0x7000 - 4, end = scratch + 0x1800;
    for (size_t i = 0; i < number.size(); ++i)
        for (uint64_t base : {0ull, 10ull, 16ull, 1ull}) {
            calls.push_back({"wcstol", wide_n + 64 * i, end + 8 * i, base, 0, 0, false});
            calls.push_back({"wcstoul", wide_n + 64 * i, 0, base, 0, 0, false});
            calls.push_back({"strtol", narrow_n + 64 * i, end + 0x100 + 8 * i, base, 0, 0, false});
            calls.push_back({"_wtoi", wide_n + 64 * i, 0, 0, 0, 0, false});
            calls.push_back({"atoi", narrow_n + 64 * i, 0, 0, 0, 0, false});
        }
    calls.push_back({"wcstol", across_n, end + 0x200, 10, 0, 0, false});
    calls.push_back({"TlsSetValue", 5, 0x123456789ABCull, 0, 0, 0, false});
    for (uint64_t slot : {5ull, 6ull, 0xF00000005ull, 5000ull, 5ull}) { calls.push_back({"TlsGetValue", slot, 0, 0, 0, 0, false}); calls.push_back({"GetLastError", 0, 0, 0, 0, 0, false}); }
    CHECK(calls.size() * 72 < 0x6000 + 0x20000);
    const size_t per = 0x5F00 / 72; // the list goes in pieces
    auto run = [&](X64ThreadMode mode, uint64_t& inlined) {
        Guest g(im, c.module, mode);
        std::vector<uint8_t> out;
        auto str = [&](uint64_t at, const std::string& t, size_t w) {
            for (size_t i = 0; i <= t.size(); ++i) { const uint16_t ch = i < t.size() ? static_cast<uint8_t>(t[i]) : 0; CHECK(g.ex.WriteMem(at + i * w, &ch, w)); }
        };
        for (size_t i = 0; i < text.size(); ++i) { str(narrow + 64 * i, text[i], 1); str(wide + 64 * i, text[i], 2); }
        str(across, text[0], 2);
        for (size_t i = 0; i < number.size(); ++i) { str(narrow_n + 64 * i, number[i], 1); str(wide_n + 64 * i, number[i], 2); }
        str(across_n, "12345", 2);
        for (size_t from = 0; from < calls.size(); from += per) {
            const size_t n = std::min(per, calls.size() - from);
            for (size_t i = 0; i < n; ++i) {
                const Call& k = calls[from + i];
                uint64_t w[9] = {g.ex.AddImportTrampoline("ucrtbase.dll", k.name), k.a, k.b, k.c};
                const float fx = static_cast<float>(k.x), fy = static_cast<float>(k.y);
                std::memcpy(&w[4], k.one_float ? static_cast<const void*>(&fx) : &k.x, k.one_float ? 4 : 8);
                std::memcpy(&w[5], k.one_float ? static_cast<const void*>(&fy) : &k.y, k.one_float ? 4 : 8);
                CHECK(g.ex.WriteMem(kList + 72 * i, w, sizeof w));
            }
            g.Set(0, kList);
            g.Set(8, n);
            for (int twice = 0; twice < 2; ++twice) { // the first call of a name always goes through its shim
                g.ex.CallGuest(g.Address(Table), {Guest::kShared});
                CHECK(!g.ex.GuestCallFailed());
                const size_t at = out.size();
                out.resize(at + 72 * n);
                CHECK(g.ex.ReadMem(kList, out.data() + at, 72 * n));
            }
        }
        const size_t at = out.size();
        out.resize(at + 0x2000);
        CHECK(g.ex.ReadMem(scratch, out.data() + at, 0x2000));
        inlined = g.ex.GetNativeStats().inline_imports;
        return out;
    };
    uint64_t got = 0, none = 0;
    const std::vector<uint8_t> a = run(c.mode, got), b = run(X64ThreadMode::Serial, none);
    CHECK(a.size() == b.size());
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i] != b[i]) { std::fprintf(stderr, "difference at %zu (record %zu, byte %zu)\n", i, i / 72, i % 72); CHECK(false); }
    if (std::getenv("VERBOSE")) std::fprintf(stderr, "  %llu of %zu calls inline\n", static_cast<unsigned long long>(got), calls.size() * 2);
    CHECK(none == 0);
    if (c.mode == X64ThreadMode::Concurrent && !c.module.empty()) CHECK(got > calls.size());
}

struct WideCall { uint64_t import; uint64_t a[8]; uint64_t result; };

// Writes `calls` at `at`, with the block Wide reads just before them.
uint64_t PutWide(Guest& g, uint64_t at, const std::vector<WideCall>& calls, uint64_t times) {
    const uint64_t head[4] = {at + 0x20, calls.size(), times, 0};
    CHECK(g.ex.WriteMem(at, head, sizeof head) && g.ex.WriteMem(at + 0x20, calls.data(), calls.size() * sizeof(WideCall)));
    return at;
}

// WideCharToMultiByte and __RTDynamicCast: the same results and bytes with and without the lock, also for what only the shim
// knows how to answer (accents, a buffer that is too short, a lone surrogate, an unreadable object).
void WideAnswers(const Image& im, const Config& c) {
    constexpr uint64_t kText = Guest::kShared + 0x8000, kOut = Guest::kShared + 0x9000, kTypes = Guest::kShared + 0xA000, kList = Guest::kShared + 0x2000;
    auto run = [&](X64ThreadMode mode, uint64_t& inlined) {
        Guest g(im, c.module, mode);
        const std::vector<std::u16string> text = {u"Ajax", u"", u"\u00c1yax", std::u16string(1500, u'x'), u"a\xd800z"};
        for (size_t i = 0; i < text.size(); ++i) CHECK(g.ex.WriteMem(kText + (i < 3 ? 64 * i : i == 3 ? 0x100 : 0xE00), text[i].c_str(), 2 * text[i].size() + 2));
        // A : B (B holds a public A at 0), one object of each. TypeDescriptor {vtable, spare, name}, as MSVC x64 lays them out.
        const uint64_t base = Guest::kShared; // the image base the RVAs are from
        auto rva = [&](uint64_t va) { return static_cast<uint32_t>(va - base); };
        const uint64_t tdA = kTypes, tdB = kTypes + 0x40, bcdA = kTypes + 0x80, bcdB = kTypes + 0xA0, arrA = kTypes + 0xC0, arrB = kTypes + 0xD0,
                       chdA = kTypes + 0xE0, chdB = kTypes + 0xF0, colA = kTypes + 0x100, colB = kTypes + 0x120, vA = kTypes + 0x140, vB = kTypes + 0x150,
                       oA = kTypes + 0x160, oB = kTypes + 0x170;
        auto put = [&](uint64_t at, std::vector<uint32_t> w) { CHECK(g.ex.WriteMem(at, w.data(), 4 * w.size())); };
        CHECK(g.ex.WriteMem(tdA + 16, ".?AVA@@", 8) && g.ex.WriteMem(tdB + 16, ".?AVB@@", 8));
        put(bcdA, {rva(tdA), 0, 0, ~0u, 0, 0, rva(chdA)});
        put(bcdB, {rva(tdB), 1, 0, ~0u, 0, 0, rva(chdB)});
        put(arrA, {rva(bcdA)});
        put(arrB, {rva(bcdB), rva(bcdA)});
        put(chdA, {0, 0, 1, rva(arrA)});
        put(chdB, {0, 0, 2, rva(arrB)});
        put(colA, {1, 0, 0, rva(tdA), rva(chdA), rva(colA)});
        put(colB, {1, 0, 0, rva(tdB), rva(chdB), rva(colB)});
        for (const auto& [at, v] : {std::pair{vA, colA}, {vB, colB}, {oA, vA + 8}, {oB, vB + 8}}) CHECK(g.ex.WriteU64(at, v));
        const uint64_t cast = g.ex.AddImportTrampoline("vcruntime140.dll", "__RTDynamicCast"), wc = g.ex.AddImportTrampoline("kernel32.dll", "WideCharToMultiByte");
        std::vector<WideCall> calls;
        for (const auto& [o, src, dst] : {std::tuple{oB, tdA, tdB}, {oA, tdA, tdB}, {oB, tdB, tdA}, {oA, tdA, tdA}, {uint64_t{0}, tdA, tdB}, {kText + 0x800, tdA, tdB}})
            calls.push_back({cast, {o, 0, src, dst, 0}, 1});
        uint64_t out = kOut;
        for (uint64_t cp : {0ull, 65001ull, 1252ull, 12345ull})
            for (uint64_t at : {0ull, 64ull, 128ull, 0xE00ull})
                for (const auto& [n, cap] : {std::pair{~0ull, 32ull}, {~0ull, 0ull}, {3ull, 32ull}, {4ull, 2ull}}) {
                    calls.push_back({wc, {cp, 0, kText + at, n & 0xFFFFFFFF, cap ? out : 0, cap, 0, 0}, 1});
                    out += 32;
                }
        calls.push_back({wc, {65001, 0, kText + 0x100, 0xFFFFFFFF, out, 1600, 0, 0}, 1});
        CHECK(calls.size() * sizeof(WideCall) < 0x5F00 && out + 1600 < kTypes + 0x4000);
        CHECK(out <= kTypes); // the long text goes after everything the casts read
        std::vector<uint8_t> bytes(calls.size() * sizeof(WideCall) + 0x1000);
        g.ex.CallGuest(g.Address(Wide), {PutWide(g, kList, calls, 3)});
        CHECK(!g.ex.GuestCallFailed());
        CHECK(g.ex.ReadMem(kList + 0x20, bytes.data(), calls.size() * sizeof(WideCall)) && g.ex.ReadMem(kOut, bytes.data() + calls.size() * sizeof(WideCall), 0x1000));
        auto result = [&](size_t i) { uint64_t v; std::memcpy(&v, bytes.data() + i * sizeof(WideCall) + 72, 8); return v; };
        CHECK(result(0) == oB && result(1) == 0 && result(2) == oB && result(3) == oA && result(4) == 0);
        CHECK(result(6) == 5 && std::memcmp(bytes.data() + calls.size() * sizeof(WideCall), "Ajax", 5) == 0);
        inlined = g.ex.GetNativeStats().inline_imports;
        return bytes;
    };
    uint64_t got = 0, none = 0;
    CHECK(run(c.mode, got) == run(X64ThreadMode::Serial, none));
    CHECK(none == 0);
    if (std::getenv("VERBOSE")) std::fprintf(stderr, "  %llu calls inline\n", static_cast<unsigned long long>(got));
    if (c.mode == X64ThreadMode::Concurrent && !c.module.empty()) CHECK(got >= 2 * 4 + 2 * 8); // two of the three rounds, casts and ASCII text
}

// A renderer registers the event of a frame right after its Signal and only waits a frame later: the registration must not wait
// for the GPU, and the event must come by itself, once the value is there.
void FenceEvents(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    const auto bridge = macky::RegisterX64D3d12Bridge(g.ex, {});
    const uint64_t kIids = Guest::kShared + 0xA000, kOut = Guest::kShared + 0xA200, kDesc = Guest::kShared + 0xA300;
    const uint32_t iids[][4] = {{0x1bc6ea02, 0x464fef36, 0xca210cbf, 0x8a16e539},  // IDXGIFactory4
                                {0x189819f1, 0x4b571db6, 0x211854be, 0xf7859b33}}; // ID3D12Device
    const uint64_t i_unknown = kIids + 0x100; // every object answers IUnknown
    const uint32_t unknown[4] = {0, 0, 0xc0, 0x46000000};
    CHECK(g.ex.WriteMem(kIids, iids, sizeof iids) && g.ex.WriteMem(i_unknown, unknown, 16));
    auto out = [&] { uint64_t v = 0; CHECK(g.ex.ReadU64(kOut, v)); return v; };
    auto fn = [&](const char* name) { return g.ex.TrampolineFor("macky.d3d12", name); };
    auto k32 = [&](const char* name) { return g.ex.AddImportTrampoline("kernel32.dll", name); };
    CHECK(g.ex.CallGuest(g.ex.AddImportTrampoline("dxgi.dll", "CreateDXGIFactory1"), {kIids, kOut}) == 0);
    const uint64_t factory = out();
    if (g.ex.CallGuest(fn("IDXGIFactory6::EnumAdapters1"), {factory, 0, kOut}) != 0) return; // no GPU
    if (g.ex.CallGuest(g.ex.AddImportTrampoline("d3d12.dll", "D3D12CreateDevice"), {out(), 0xb000, kIids + 16, kOut}) != 0) return;
    const uint64_t dev = out();
    auto make = [&](const char* name, uint64_t a = 0, uint64_t b = 0, uint64_t d = 0, uint64_t f = 0, uint64_t h = 0, int n = 1) {
        const uint64_t v[] = {a, b, d, f, h, i_unknown, kOut};
        const auto at = [&](int k) { return k < n ? v[k] : k < n + 2 ? v[5 + k - n] : 0; };
        CHECK(g.ex.CallGuest(fn(name), {dev, at(0), at(1), at(2), at(3), at(4), at(5), at(6)}) == 0);
        return out();
    };
    const uint32_t queue_desc[4] = {}, heap[5] = {1, 0, 0, 1, 1}; // DEFAULT
    uint32_t buffer[14] = {1};
    constexpr uint64_t kBytes = 256ull << 20;
    std::memcpy(buffer + 4, &kBytes, 8);
    buffer[6] = 1, buffer[7] = 0x00010001, buffer[9] = 1, buffer[11] = 1;
    CHECK(g.ex.WriteMem(kDesc, queue_desc, 16) && g.ex.WriteMem(kDesc + 0x20, heap, 20) && g.ex.WriteMem(kDesc + 0x40, buffer, 56));
    const uint64_t queue = make("ID3D12Device10::CreateCommandQueue", kDesc), alloc = make("ID3D12Device10::CreateCommandAllocator"),
                   list = make("ID3D12Device10::CreateCommandList", 0, 0, alloc, 0, 0, 4), fence = make("ID3D12Device10::CreateFence", 0, 0, 0, 0, 0, 2);
    uint64_t buf[2];
    for (uint64_t& b : buf) b = make("ID3D12Device10::CreateCommittedResource", kDesc + 0x20, 0, kDesc + 0x40, 0, 0, 5);
    CHECK(g.ex.WriteU64(kDesc + 0x80, list));
    const uint64_t copy = fn("ID3D12GraphicsCommandList4::CopyBufferRegion"), done = fn("ID3D12Fence1::GetCompletedValue"),
                   wait = k32("WaitForSingleObject"), ev = g.ex.CallGuest(k32("CreateEventW"), {0, 0, 0, 0});
    CHECK(ev != 0);
    int early = 0;
    g.Run([&](Guest& s) {
        for (uint64_t v = 1; v <= 4; ++v) {
            if (v > 1) CHECK(s.ex.CallGuest(fn("ID3D12CommandAllocator::Reset"), {alloc}) == 0 &&
                             s.ex.CallGuest(fn("ID3D12GraphicsCommandList4::Reset"), {list, alloc, 0}) == 0);
            for (uint64_t k = 0; k < 24; ++k) s.ex.CallGuest(copy, {list, buf[k & 1], 0, buf[~k & 1], 0, kBytes}); // tens of ms
            CHECK(s.ex.CallGuest(fn("ID3D12GraphicsCommandList4::Close"), {list}) == 0);
            const bool before = v == 4; // registered before anything signals the value
            if (before) CHECK(s.ex.CallGuest(fn("ID3D12Fence1::SetEventOnCompletion"), {fence, v, ev}) == 0);
            s.ex.CallGuest(fn("ID3D12CommandQueue::ExecuteCommandLists"), {queue, 1, kDesc + 0x80});
            CHECK(s.ex.CallGuest(fn("ID3D12CommandQueue::Signal"), {queue, fence, v}) == 0);
            if (!before) CHECK(s.ex.CallGuest(fn("ID3D12Fence1::SetEventOnCompletion"), {fence, v, ev}) == 0);
            early += s.ex.CallGuest(done, {fence}) < v; // the GPU is still at it
            const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            CHECK(s.ex.CallGuest(wait, {ev, 0xFFFFFFFF}) == 0);
            CHECK(s.ex.CallGuest(done, {fence}) >= v);
            CHECK(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from < 5000000000ull);
            CHECK(s.ex.CallGuest(wait, {ev, 0}) == 0x102); // auto-reset, set once
        }
    });
    if (std::getenv("VERBOSE")) std::fprintf(stderr, "  %d of 4 registered while the GPU worked\n", early);
    CHECK(early == (c.mode == X64ThreadMode::Concurrent ? 4 : 0));
    CHECK(bridge->PendingCalls().empty());
}

// Direct3D 12 methods that do not take the executor lock: threads that fill descriptors and record at once, each in its own heap
// and list, get what one thread gets; a handle outside every heap still ends in the pending list.
void Direct3D(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    const auto bridge = macky::RegisterX64D3d12Bridge(g.ex, {});
    const uint64_t kIids = Guest::kShared + 0xA000, kOut = Guest::kShared + 0xA200;
    auto iid = [&](int i, uint32_t a, uint16_t b, uint16_t d, std::array<uint8_t, 8> e) {
        uint8_t raw[16];
        std::memcpy(raw, &a, 4); std::memcpy(raw + 4, &b, 2); std::memcpy(raw + 6, &d, 2); std::memcpy(raw + 8, e.data(), 8);
        CHECK(g.ex.WriteMem(kIids + 16 * i, raw, 16));
        return kIids + 16 * i;
    };
    const uint64_t i_factory = iid(0, 0x1bc6ea02, 0xef36, 0x464f, {0xbf, 0x0c, 0x21, 0xca, 0x39, 0xe5, 0x16, 0x8a});
    const uint64_t i_device = iid(1, 0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7});
    const uint64_t i_heap = iid(2, 0x8efb471d, 0x616c, 0x4f49, {0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51});
    const uint64_t i_alloc = iid(3, 0x6102dee4, 0xaf59, 0x4b09, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24});
    const uint64_t i_list = iid(4, 0x5b160d0f, 0xac1b, 0x4185, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55});
    auto out = [&] { uint64_t v = 0; CHECK(g.ex.ReadU64(kOut, v)); return v; };
    auto fn = [&](const char* name) { return g.ex.TrampolineFor("macky.d3d12", name); }; // the ones in the vtables
    CHECK(g.ex.CallGuest(g.ex.AddImportTrampoline("dxgi.dll", "CreateDXGIFactory1"), {i_factory, kOut}) == 0);
    const uint64_t factory = out();
    uint64_t vt = 0, enum1 = 0;
    CHECK(g.ex.ReadU64(factory, vt) && g.ex.ReadU64(vt + 8 * 12, enum1));
    if (g.ex.CallGuest(enum1, {factory, 0, kOut}) != 0) return; // no GPU
    if (g.ex.CallGuest(g.ex.AddImportTrampoline("d3d12.dll", "D3D12CreateDevice"), {out(), 0xb000, i_device, kOut}) != 0) return;
    const uint64_t dev = out();
    const uint32_t hd[4] = {0, 64, 1, 0}; // CBV_SRV_UAV, shader visible
    CHECK(g.ex.WriteMem(kOut + 0x20, hd, sizeof hd));
    constexpr int kThreads = 4;
    const uint64_t rounds = 400 / c.scale / kSlow + 2;
    uint64_t heap[kThreads], list[kThreads], cpu[kThreads], block[kThreads];
    std::vector<WideCall> calls[kThreads];
    const uint64_t cbv = fn("ID3D12Device10::CreateConstantBufferView"), copy = fn("ID3D12Device10::CopyDescriptorsSimple"),
                   start = fn("ID3D12DescriptorHeap::GetCPUDescriptorHandleForHeapStart"), gstart = fn("ID3D12DescriptorHeap::GetGPUDescriptorHandleForHeapStart");
    for (int i = 0; i < kThreads; ++i) {
        CHECK(g.ex.CallGuest(fn("ID3D12Device10::CreateDescriptorHeap"), {dev, kOut + 0x20, i_heap, kOut}) == 0);
        heap[i] = out();
        CHECK(g.ex.CallGuest(fn("ID3D12Device10::CreateCommandAllocator"), {dev, 0, i_alloc, kOut}) == 0);
        const uint64_t alloc = out();
        CHECK(g.ex.CallGuest(fn("ID3D12Device10::CreateCommandList"), {dev, 0, 0, alloc, 0, i_list, kOut}) == 0);
        list[i] = out();
        g.ex.CallGuest(start, {heap[i], kOut});
        cpu[i] = out();
        block[i] = Guest::kShared + 0x2000 + 0x1800 * static_cast<uint64_t>(i);
        const uint64_t data = block[i] + 0x1400;
        for (uint64_t k = 0; k < 16; ++k) {
            const uint64_t desc[2] = {0x100000ull * (static_cast<uint64_t>(i) + 1) + 256 * k, 256 * (k + 1)};
            CHECK(g.ex.WriteMem(data + 16 * k, desc, 16));
            calls[i].push_back({cbv, {dev, data + 16 * k, cpu[i] + 24 * k}, 1});
            calls[i].push_back({copy, {dev, 1, cpu[i] + 24 * (32 + k), cpu[i] + 24 * k, 0}, 1});
        }
        const float vp[6] = {0, 0, 8, 8, 0, 1};
        CHECK(g.ex.WriteMem(data + 0x100, vp, sizeof vp));
        calls[i].push_back({start, {heap[i], data + 0x140}, 0});
        calls[i].push_back({gstart, {heap[i], data + 0x148}, 0});
        calls[i].push_back({fn("ID3D12GraphicsCommandList4::RSSetViewports"), {list[i], 1, data + 0x100}, 1});
        calls[i].push_back({fn("ID3D12GraphicsCommandList4::IASetPrimitiveTopology"), {list[i], 4}, 1});
        calls[i].push_back({fn("ID3D12GraphicsCommandList4::DrawInstanced"), {list[i], 3, 1, 0, 0}, 1}); // dropped: no pipeline
        calls[i].push_back({fn("ID3D12Resource::GetGPUVirtualAddress"), {heap[i]}, 1});                 // not a resource: 0
        CHECK(calls[i].size() * sizeof(WideCall) + 0x20 <= 0x1400);
        PutWide(g, block[i], calls[i], rounds);
    }
    const uint64_t before = g.ex.GetNativeStats().inline_imports;
    g.Run([&](Guest& s) {
        std::vector<X64Thread*> ts;
        for (int i = 0; i < kThreads; ++i) ts.push_back(&s.Start(Wide, block[i]));
        for (int i = 0; i < 300 / kSlow; ++i) { // objects come and go meanwhile
            CHECK(s.ex.CallGuest(fn("ID3D12Device10::CreateDescriptorHeap"), {dev, kOut + 0x20, i_heap, kOut}) == 0);
            CHECK(s.ex.CallGuest(fn("ID3D12DescriptorHeap::Release"), {out()}) == 0);
        }
        s.Join(ts);
    });
    const uint64_t inlined = g.ex.GetNativeStats().inline_imports - before;
    for (int i = 0; i < kThreads; ++i) {
        const auto* e = reinterpret_cast<const uint64_t*>(cpu[i]); // a CPU handle is a host address
        for (uint64_t k = 0; k < 16; ++k)
            for (uint64_t at : {k, 32 + k}) {
                CHECK(e[3 * at] == 0x100000ull * (static_cast<uint64_t>(i) + 1) + 256 * k);
                CHECK(e[3 * at + 2] == 256 * (k + 1));
            }
        uint64_t handle = 0, gpu = 0;
        CHECK(g.ex.ReadU64(block[i] + 0x1400 + 0x140, handle) && handle == cpu[i]);
        CHECK(g.ex.ReadU64(block[i] + 0x1400 + 0x148, gpu) && gpu != 0);
        std::vector<WideCall> got(calls[i].size());
        CHECK(g.ex.ReadMem(block[i] + 0x20, got.data(), got.size() * sizeof(WideCall)));
        for (size_t k = 0; k + 6 < got.size(); ++k) CHECK(got[k].result == 0);
        CHECK(got.back().result == 0);
    }
    CHECK(bridge->DroppedDraws() == kThreads * rounds);
    CHECK(bridge->PendingCalls().empty());
    if (std::getenv("VERBOSE")) std::fprintf(stderr, "  %llu calls inline\n", static_cast<unsigned long long>(inlined));
    if (c.mode == X64ThreadMode::Concurrent && !c.module.empty()) CHECK(inlined * 10 >= kThreads * (rounds - 1) * calls[0].size() * 9);
    if (c.mode == X64ThreadMode::Serial) CHECK(inlined == 0);

    std::vector<WideCall> bad = {{copy, {dev, 1, 0x1234, cpu[0], 0}, 1}, {cbv, {dev, block[0] + 0x1400, 0x1234}, 1}};
    g.ex.CallGuest(g.Address(Wide), {PutWide(g, block[0], bad, 5)});
    uint64_t pending = 0;
    for (const auto& [name, n] : bridge->PendingCalls()) pending += n;
    CHECK(pending == 10);
}

void Messages(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    g.Set(0, c.mode == X64ThreadMode::Serial ? 20 : 100000 / c.scale / kSlow);
    g.Run([](Guest& s) { s.Join({&s.Start(Producer), &s.Start(Consumer)}); });
    CHECK(g.Get(0x180) == 0 && g.Get(0x480) == g.Get(0));
}

void Events(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    constexpr uint64_t kPairs = 4, kTurns = 500 / kSlow;
    const uint64_t create = g.ex.AddImportTrampoline("kernel32.dll", "CreateEventW");
    for (uint64_t p = 0; p < kPairs; ++p) {
        const uint64_t a = g.ex.CallGuest(create, {0, 0, 1, 0}), b = g.ex.CallGuest(create, {0, 0, 0, 0});
        CHECK(a && b);
        for (uint64_t side = 0; side < 2; ++side) {
            const uint64_t at = 0x1000 + (2 * p + side) * 0x40;
            g.Set(at, Guest::kShared + 0x2000 + p * 0x1000); // a block per pair: the turns alternate, so a plain counter is exact
            g.Set(at + 8, side ? b : a);
            g.Set(at + 16, side ? a : b);
            g.Set(at + 24, kTurns);
        }
        for (uint64_t off = 0x200; off < 0x240; off += 8) g.Set(0x2000 + p * 0x1000 + off, g.Get(off));
    }
    g.Run([&](Guest& s) {
        std::vector<X64Thread*> ts;
        for (uint64_t i = 0; i < 2 * kPairs; ++i) ts.push_back(&s.Start(Ping, Guest::kShared + 0x1000 + i * 0x40));
        s.Join(ts);
    });
    for (uint64_t p = 0; p < kPairs; ++p) CHECK(g.Get(0x2000 + p * 0x1000 + 0x1C0) == 2 * kTurns);
    const auto l = g.ex.GetLockStats();
    if (l.late_wakes) std::fprintf(stderr, "[%s] %llu late wakes\n", c.name, (unsigned long long)l.late_wakes);
    CHECK(l.late_wakes == 0); // nobody had to find out on its own
}

// Overlapped receives: a datagram ends a wait while every guest thread is blocked, for ever and on other things (no deadlock, no
// self check 100 ms later), a second receive on the same socket stays armed, and threads that run do not ask the socket.
void Sockets(const Image& im, const Config& c) {
    if (c.mode == X64ThreadMode::Serial) return; // it polls: test_x64_ws2_32
    Guest g(im, c.module, c.mode);
    macky::RegisterX64Ws2_32Shims(g.ex);
    const auto call = [&](const char* dll, const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = g.ex.CallGuest(g.ex.AddImportTrampoline(dll, fn), a);
        CHECK(!g.ex.GuestCallFailed());
        return r;
    };
    const auto at = [](uint64_t off) { return Guest::kShared + off; };
    constexpr uint64_t kTurns = 200 / kSlow, kSa = 0x1700, kLen = 0x1720, kFlags = 0x1728;
    CHECK(call("ws2_32.dll", "WSAStartup", {0x0202, at(0x4000)}) == 0);
    const uint64_t s = call("ws2_32.dll", "socket", {2, 2, 17});
    g.Set(kSa, 0x0100007F00000002ull); // AF_INET, any port, 127.0.0.1
    g.Set(kSa + 8, 0);
    CHECK(call("ws2_32.dll", "bind", {s, at(kSa), 16}) == 0);
    g.Set(kLen, 16);
    CHECK(call("ws2_32.dll", "getsockname", {s, at(kSa), at(kLen)}) == 0);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = static_cast<in_port_t>(g.Get(kSa) >> 16);
    const int out = ::socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(out >= 0);
    const uint64_t never = call("kernel32.dll", "CreateEventW", {0, 0, 0, 0}), done = call("kernel32.dll", "CreateEventW", {0, 0, 0, 0});
    const uint64_t got[2] = {call("kernel32.dll", "CreateEventW", {0, 0, 0, 0}), call("kernel32.dll", "CreateEventW", {0, 0, 0, 0})};
    const auto receive = [&](uint64_t i) { // OVERLAPPED, WSABUF and data of receive i
        const uint64_t ov = 0x1800 + i * 0x80;
        for (uint64_t off = 0; off < 0x20; off += 8) g.Set(ov + off, 0);
        g.Set(ov + 24, got[i]);
        g.Set(ov + 0x20, 16);
        g.Set(ov + 0x28, at(ov + 0x40));
        g.Set(kFlags, 0);
        CHECK(static_cast<int32_t>(call("ws2_32.dll", "WSARecv", {s, at(ov + 0x20), 1, 0, at(kFlags), at(ov), 0})) == -1); // pending
    };
    const auto block = [&](uint64_t off, uint64_t wait, uint64_t signal, uint64_t turns) { // of a Ping
        g.Set(off, at(0x2000));
        g.Set(off + 8, wait);
        g.Set(off + 16, signal);
        g.Set(off + 24, turns);
        return at(off);
    };
    for (uint64_t off = 0x200; off < 0x240; off += 8) g.Set(0x2000 + off, g.Get(off));
    uint64_t slowest = 0, total = 0;
    g.Run([&](Guest& r) {
        for (int i = 0; i < 3; ++i) r.Start(Ping, block(0x1400, never, never, 1));
        r.Start(Ping, block(0x1440, got[0], done, kTurns)); // each datagram: got, done
        receive(1);
        for (uint64_t i = 0; i < kTurns; ++i) {
            receive(0);
            std::atomic<uint64_t> sent{0};
            std::thread peer([&] {
                usleep(i % 4 * 500); // before and after everybody blocks
                sent = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                CHECK(::sendto(out, &i, sizeof(i), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == sizeof(i));
            });
            // The older receive (1) takes it; the next datagram is for the other.
            CHECK(call("kernel32.dll", "WaitForSingleObject", {got[1], 0xFFFFFFFF}) == 0);
            peer.join();
            CHECK(r.Get(0x1800 + 0x80 + 0x40) == i && r.Get(0x1800) == 0x103);
            const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            CHECK(::sendto(out, &i, sizeof(i), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == sizeof(i));
            CHECK(call("kernel32.dll", "WaitForSingleObject", {done, 0xFFFFFFFF}) == 0);
            const uint64_t took = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from;
            total += took;
            slowest = std::max(slowest, took);
            CHECK(r.Get(0x1800 + 0x40) == i);
            receive(1);
        }
        // Nothing arrives while two threads wake each other up: nobody asks the socket.
        const uint64_t asked = r.ex.GetWakeStats().socket_calls;
        const uint64_t a = call("kernel32.dll", "CreateEventW", {0, 0, 1, 0}), b = call("kernel32.dll", "CreateEventW", {0, 0, 0, 0});
        r.Join({&r.Start(Ping, block(0x1480, a, b, 200)), &r.Start(Ping, block(0x14C0, b, a, 200))});
        CHECK(r.ex.GetWakeStats().socket_calls - asked <= 2);
        CHECK(call("ws2_32.dll", "closesocket", {s}) == 0); // ends the pending receive
        CHECK(call("kernel32.dll", "WaitForSingleObject", {got[1], 0xFFFFFFFF}) == 0);
        CHECK(r.Get(0x1880) == 0xC0000120);
    });
    ::close(out);
    if (std::getenv("VERBOSE")) std::fprintf(stderr, "  datagram to a woken thread: mean %.0f us, longest %.1f ms\n", static_cast<double>(total) / 1e3 / kTurns, static_cast<double>(slowest) / 1e6);
    CHECK(total / kTurns < 10000000 * kSlow);
    CHECK(g.ex.GetLockStats().late_wakes <= 1); // one may find it on its own just before it is told
}

// The last pending host event completes while a thread looks at its own wait, and it is another thread's: not a deadlock.
void LastHostEvent(const Image& im, const Config& c) {
    if (c.mode == X64ThreadMode::Serial) return;
    Guest g(im, c.module, c.mode);
    const uint64_t create = g.ex.AddImportTrampoline("kernel32.dll", "CreateEventW"), wait = g.ex.AddImportTrampoline("kernel32.dll", "WaitForSingleObject");
    const uint64_t got = g.ex.CallGuest(create, {0, 0, 0, 0}), done = g.ex.CallGuest(create, {0, 0, 0, 0});
    uint64_t armed = 0; // the poller runs with the executor lock held
    uint32_t main = 0;
    int fired = 0;
    CHECK(macky::X64AddWaitPoller(g.ex, [&](X64HybridExecutor& ex) {
        // Past the looks a wait begins with: the main thread's own check, 100 ms later, with everybody blocked.
        if (!armed || ex.CurrentThreadId() != main || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - armed < 30000000) return;
        armed = 0;
        ++fired;
        ex.SetHostEventsPending(&fired, 0);
        macky::X64SetEventHandleState(ex, got, true);
    }));
    g.Set(0x1400, Guest::kShared);
    g.Set(0x1408, got);
    g.Set(0x1410, done);
    g.Set(0x1418, 1);
    g.Run([&](Guest& s) {
        X64Thread& t = s.Start(Ping, Guest::kShared + 0x1400);
        s.Pause(20000);
        main = s.ex.CurrentThreadId();
        s.ex.SetHostEventsPending(&fired, 1);
        armed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        CHECK(s.ex.CallGuest(wait, {done, 0xFFFFFFFF}) == 0);
        s.Join({&t});
    });
    CHECK(fired == 1);
}

// Mappings come and go while the others run translated code with windows onto them.
void MemoryChurn(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    g.Set(0, 200 / (c.scale > 1 || kSlow > 1 ? 20 : 1));
    g.Run([](Guest& s) {
        std::vector<X64Thread*> ts;
        for (int i = 0; i < 6; ++i) ts.push_back(&s.Start(Memory));
        s.Join(ts);
    });
    CHECK(g.Get(0x180) == 0);
}

// Code rewritten under callers: they never run bytes older than the ones already published.
void RewrittenCode(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    g.Set(0x4C0, 7);
    g.Run([&](Guest& s) {
        std::vector<X64Thread*> ts;
        for (int i = 0; i < 4; ++i) ts.push_back(&s.Start(Caller));
        std::vector<uint64_t> imms;
        for (Fn f : {Victim, Stepper}) {
            const uint8_t mov[] = {0xB8, 7, 0, 0, 0}; // mov eax, 7
            const uint8_t* code = im.pe.data() + 0x400 - kText;
            const uint8_t* at = std::search(code + im.at[f][0], code + im.at[f][1], mov, mov + sizeof mov);
            CHECK(at != code + im.at[f][1]);
            imms.push_back(kBase + static_cast<uint64_t>(at - code) + 1);
        }
        s.Pause(3000); // they run translated code until the first change, which the module does not match: that one is the test
        const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (uint32_t v = 8; v < 40; ++v) {
            for (uint64_t imm : imms) {
                CHECK(s.ex.WriteMem(imm, &v, 4));
                s.ex.InvalidateNativeCode(imm, imm + 4); // what NtFlushInstructionCache does
            }
            s.Set(0x4C0, v);
            s.Pause(200);
        }
        // 32 pauses of 200 us among four threads that never sleep: the lock has to be fair (it took 50 s without that).
        CHECK(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from < 3000000000ull * kSlow);
        s.Set(0x540, 1);
        s.Join(ts);
    });
    CHECK(g.Get(0x180) == 0 && g.Get(0x500) > 0);
}

// SuspendThread stops a thread that never leaves translated code by itself, ResumeThread continues it, TerminateThread ends it.
void SuspendAndTerminate(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    const uint64_t a = 0x1000, b = 0x1100, stop = 0x1200;
    for (uint64_t p : {a, b}) g.Set(p, Guest::kShared + stop);
    g.Run([&](Guest& s) {
        X64Thread& ta = s.Start(Spin, Guest::kShared + a);
        X64Thread& tb = s.Start(Spin, Guest::kShared + b);
        for (int i = 0; i < 20; ++i) {
            s.Pause(500);
            s.ex.SuspendGuestThread(ta);
            const uint64_t at = s.Get(a + 8);
            const uint64_t rip = ta.cpu.rip;
            CHECK(rip >= s.Address(Spin) && rip < kBase + im.at[Spin][1]);
            s.Pause(500);
            CHECK(s.Get(a + 8) == at && ta.cpu.rip == rip);
            s.ex.ResumeGuestThread(ta);
            s.Progress(a + 8, at);
        }
        s.ex.TerminateGuestThread(tb, 0x99);
        const uint64_t at = s.Get(b + 8);
        s.Pause(1000);
        CHECK(s.Get(b + 8) == at && tb.exit_code == 0x99);
        s.Set(stop, 1);
        s.Join({&ta});
        CHECK(ta.exit_code == 0x77);
    });
}

// The run ends, or the executor goes away, with every thread busy: in translated code, in imports, blocked, suspended.
void Shutdown(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    const uint64_t stop = 0x1800, never = g.ex.CallGuest(g.ex.AddImportTrampoline("kernel32.dll", "CreateEventW"), {0, 0, 0, 0});
    for (uint64_t i = 0; i < 4; ++i) g.Set(0x1000 + i * 0x40, Guest::kShared + stop);
    g.Set(0x1400, Guest::kShared);
    g.Set(0x1408, never);
    g.Set(0x1418, 1);
    g.Run([&](Guest& s) {
        for (uint64_t i = 0; i < 4; ++i) s.Start(Spin, Guest::kShared + 0x1000 + i * 0x40);
        for (int i = 0; i < 3; ++i) s.Start(Ticker);
        s.Start(Ping, Guest::kShared + 0x1400);
        s.ex.SuspendGuestThread(s.Start(Spin, Guest::kShared + 0x1000));
        s.Pause(2000);
    });
    const uint64_t at = g.Get(0x1008);
    usleep(2000);
    CHECK(g.Get(0x1008) == at); // between runs nobody runs
    g.Run([&](Guest& s) { for (uint64_t i = 0; i < 4; ++i) s.Progress(0x1008 + i * 0x40, i ? s.Get(0x1008 + i * 0x40) : at); }); // the next one goes on
}

void Deadlock(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    const uint64_t never = g.ex.CallGuest(g.ex.AddImportTrampoline("kernel32.dll", "CreateEventW"), {0, 0, 0, 0});
    g.Set(0x1400, Guest::kShared);
    g.Set(0x1408, never);
    g.Set(0x1418, 1);
    // Whoever blocks last reports it: main as the result of its wait, another thread as the end of the run.
    g.script = [](Guest& s) {
        X64Thread& t = s.Start(Ping, Guest::kShared + 0x1400);
        const auto r = s.ex.BlockCurrentThread([&] { return t.state == X64Thread::State::Finished; }, true, 0, "test: for ever");
        CHECK(r == X64HybridExecutor::WaitResult::Deadlock);
        s.Set(0x1500, 1);
    };
    g.ex.Cpu().gpr[X64CpuState::RCX] = Guest::kShared;
    const auto r = g.ex.Run(g.Address(HostMain), 0);
    CHECK(r.reason == X64StopReason::Deadlock || (r.reason == X64StopReason::Returned && g.Get(0x1500) == 1));
}

// A thread fails and, before the main thread has woken up, the last one that ran begins to wait for ever: the failure is reported.
void FirstStop(const Image& im, const Config& c) {
    for (int i = 0; i < 10; ++i) {
        Guest g(im, c.module, c.mode);
        X64Thread* broken = nullptr;
        g.ex.RegisterImport("ConcurrentTestLast", [&](X64CpuState&, X64HybridExecutor& ex) {
            if (broken && broken->state == X64Thread::State::Halted) ex.BlockCurrentThread([] { return false; }, true, 0, "test: last one");
            return true;
        });
        g.Set(0x238, g.ex.AddImportTrampoline("test.dll", "ConcurrentTestLast"));
        const uint64_t missing = g.ex.AddImportTrampoline("test.dll", "ConcurrentTestMissing");
        g.script = [&](Guest& s) {
            s.Start(Ticker);
            CHECK(s.ex.CreateGuestThread(missing, 0, {}));
            broken = const_cast<X64Thread*>(s.ex.Threads().back());
            s.ex.BlockCurrentThread([] { return false; }, true, 0, "test: for ever");
        };
        g.ex.Cpu().gpr[X64CpuState::RCX] = Guest::kShared;
        const auto r = g.ex.Run(g.Address(HostMain), 0);
        if (r.error.find("ConcurrentTestMissing") == std::string::npos) std::fprintf(stderr, "[%s] try %d: %s\n", c.name, i, r.error.c_str());
        CHECK(r.reason != X64StopReason::Deadlock && r.error.find("ConcurrentTestMissing") != std::string::npos);
    }
}

// Four threads of translated code take the time of about one.
double Parallelism(const Image& im, const Config& c) {
    Guest g(im, c.module, c.mode);
    const uint64_t stop = 0x1800;
    for (uint64_t i = 0; i < 4; ++i) g.Set(0x1000 + i * 0x80, Guest::kShared + stop);
    uint64_t wall = 0;
    g.Run([&](Guest& s) {
        std::vector<X64Thread*> ts;
        const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (uint64_t i = 0; i < 4; ++i) ts.push_back(&s.Start(Spin, Guest::kShared + 0x1000 + i * 0x80));
        s.Pause(200000);
        s.Set(stop, 1);
        s.Join(ts);
        wall = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from;
    });
    return static_cast<double>(g.ex.GetLockStats().native_ns) / static_cast<double>(wall);
}

} // namespace

int main(int argc, char** argv) {
    CHECK(argc > 1);
    const int rounds = argc > 2 ? std::atoi(argv[2]) : 3;
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("x64_concurrent_" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    const Image im = BuildImage(dir);
    std::ofstream(dir / "g.exe", std::ios::binary).write(reinterpret_cast<const char*>(im.pe.data()), static_cast<std::streamsize>(im.pe.size()));
    const std::string module = (dir / "g.dylib").string();
    CHECK(std::system((Quote(std::filesystem::absolute(argv[1])) + " " + Quote(dir / "g.exe") + " --jobs 2 --out " + Quote(module) + " > " + Quote(dir / "log") + " 2>&1").c_str()) == 0);
    // macky_recomp's compiler flags: no code moved out to OUTLINED_FUNCTION_n (in AoM's module those calls were 75 % of the time).
    CHECK(std::system(("test $(nm " + Quote(module) + " | grep -c OUTLINED_FUNCTION) -eq 0").c_str()) == 0);

    const Config configs[] = {{"concurrent, translated", module, X64ThreadMode::Concurrent, 1},
                              {"concurrent, interpreted", "", X64ThreadMode::Concurrent, 20},
                              {"serial, translated", module, X64ThreadMode::Serial, 1}};
    struct { const char* name; void (*run)(const Image&, const Config&); } const tests[] = {
        {"counters", Counters}, {"crowd", Crowd}, {"time critical", TimeCritical}, {"inline locks", InlineLocks}, {"one clock", OneClock}, {"inline answers", InlineAnswers}, {"wide answers", WideAnswers}, {"direct3d", Direct3D}, {"fence events", FenceEvents}, {"messages", Messages}, {"events", Events}, {"sockets", Sockets}, {"last host event", LastHostEvent}, {"memory", MemoryChurn}, {"rewritten code", RewrittenCode},
        {"suspend and terminate", SuspendAndTerminate}, {"shutdown", Shutdown}, {"deadlock", Deadlock}, {"first stop", FirstStop},
        {"split function", SplitFunction}, {"store buffering", StoreBuffering}, {"replaced imports", ReplacedImports}};
    const char* const only = std::getenv("ONLY"); // one test by name
    for (int r = 0; r < rounds; ++r)
        for (const Config& c : configs)
            for (const auto& t : tests) {
                if (only && std::strcmp(only, t.name)) continue;
                if (std::getenv("VERBOSE")) std::fprintf(stderr, "round %d [%s] %s\n", r, c.name, t.name);
                t.run(im, c);
            }
    const double p = Parallelism(im, configs[0]);
    std::printf("[x64_concurrent] %d rounds of %zu tests in %zu modes OK; 4 busy threads: %.2f at once\n", rounds, std::size(tests), std::size(configs), p);
CHECK(kSlow > 1 || p > 2.0);
    std::filesystem::remove_all(dir);
    return 0;
}
