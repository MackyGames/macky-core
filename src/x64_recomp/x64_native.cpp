// Native modules for X64HybridExecutor: loading, entry, hooks and code checks (docs/x64-aot.md).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/image_snapshot.hpp"
#include "macky/x64_recomp/x64_guest_dll_cache.hpp"
#include "macky/x64_recomp/x64_lifter.hpp"

#include <dlfcn.h>
#include <pthread.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <map>
#include <unordered_map>

namespace macky {

using macky_x64::X64ModuleEntry;
using macky_x64::X64ModuleFunction;
using macky_x64::X64State;
using macky_x64::X64Window;

struct X64HybridExecutor::NativeModule {
    void* handle = nullptr;
    const X64ModuleEntry* entries = nullptr;
    size_t nentries = 0;
    const X64ModuleFunction* fns = nullptr;
    size_t nfns = 0;
    std::vector<uint8_t> state;              // per function: 0 unchecked, 1 same bytes as the exe, 2 changed
    std::vector<uint64_t> entry_bits;        // one bit per image byte
    std::vector<uint32_t> entry_rank;        // entries before each word of entry_bits: the entry's index without a search
    uint64_t base = 0, size = 0, code_hash = 0;
    std::vector<std::vector<uint32_t>> page_fns; // image page -> functions with bytes in it
    std::vector<uint8_t> page_writable;
    // Writable image pages take no cached window (every access comes back to NativeTranslate); chunk_nocache
    // counts them per kWindow-sized chunk of the image, so the common case (no such page in the chunk) is
    // answered without a page scan.
    std::vector<uint8_t> page_nocache;
    std::vector<uint16_t> chunk_nocache;
    // Where the bytes of a function on writable pages are (set by EnterNative with the lock, only for the exe, whose
    // image never moves): NativeCall compares them and calls it without the lock.
    std::unique_ptr<std::atomic<const uint8_t*>[]> bytes;
    void SetPageWritable(size_t p, bool w) {
        page_writable[p] = w ? 1 : 0;
        const uint8_t nc = w ? 1 : 0;
        if (nc == page_nocache[p]) return;
        page_nocache[p] = nc;
        uint16_t& c = chunk_nocache[p * 4096 / kChunk];
        c = nc ? c + 1 : c - 1;
    }
    bool NoCache(uint64_t page_va) const {
        if (page_va < base || page_va >= base + size) return false;
        return page_nocache[static_cast<size_t>((page_va - base) / 4096)] != 0;
    }
    // Any no-cache page in [first, last), both page aligned.
    bool AnyNoCache(uint64_t first, uint64_t last) const {
        if (last <= base || first >= base + size) return false;
        first = std::max(first, base);
        last = std::min(last, base + size + 4095 & ~4095ull);
        for (uint64_t p = first; p < last;) {
            const uint64_t off = p - base;
            const uint64_t chunk_end = std::min(last, base + (off / kChunk + 1) * kChunk);
            if (off % kChunk == 0 && chunk_end - p == kChunk) { // a whole chunk: its count
                if (chunk_nocache[static_cast<size_t>(off / kChunk)]) return true;
            } else {
                for (uint64_t q = p; q < chunk_end; q += 4096)
                    if (page_nocache[static_cast<size_t>((q - base) / 4096)]) return true;
            }
            p = chunk_end;
        }
        return false;
    }
    static constexpr uint64_t kChunk = 1ull << 20; // the size of a cached window (kWindow)
    bool AnyWritable(uint64_t first, uint64_t last) const { // pages of [first, last) inside the image
        if (last <= base || first >= base + size) return false;
        const uint64_t a = (std::max(first, base) - base) / 4096, b = (std::min(last, base + size) - 1 - base) / 4096;
        for (uint64_t p = a; p <= b && p < page_writable.size(); ++p) if (page_writable[static_cast<size_t>(p)]) return true;
        return false;
    }
    ~NativeModule() {
        if (handle) dlclose(handle);
    }
    int Lookup(uint64_t va) const {
        const uint64_t off = va - base;
        if (off >= size) return -1;
        const uint64_t word = entry_bits[off / 64], bit = 1ull << (off % 64);
        if (!(word & bit)) return -1;
        return static_cast<int>(entries[entry_rank[off / 64] + static_cast<uint32_t>(__builtin_popcountll(word & (bit - 1)))].fn);
    }
};

// The modules of a process: the exe's and one per guest DLL that has one. A call from one to another leaves through the
// call hook, like any call out of a module, so each only knows its own functions (X64State::fn_ok is set at every entry).
struct X64HybridExecutor::NativeModules {
    static constexpr size_t kPageSlots = 1024;
    std::vector<std::shared_ptr<NativeModule>> mods; // stable addresses: a DLL can load with native frames below
    // Bumped when a verified function (one translated code may be running through a direct call) loses its
    // verification because its page became writable: native frames below a hook must not resume after that.
    uint64_t code_epoch = 0; // changes only with every thread out of translated code (StopNative)
    // A C++ exception (GuestResume, ThreadUnwind, ...) thrown under a hook never unwinds through the module's frames: the
    // hook stores it (X64Thread::native_pending) and returns kX64Exit, every native frame returns, and EnterNative
    // rethrows it. So modules need no unwind info (macky_recomp links x64 modules with -no_compact_unwind).
    NativeStats stats; // functions, entries, verified, disabled: the rest is counted per thread
    // X64State::win: each thread's direct-mapped table of the windows NativeTranslate built, by MiB of guest address. The
    // translated code looks it up inline (mx_slot, the same function). Behind it, kPageSlots single pages that no window may
    // cover (writable image pages), looked up only by the hook.
    static constexpr size_t kWindowSlots = 4096;
    // Behind the pages, the window each slot held before: two MiB in use at once that share a slot (a game's globals and its
    // arena) would push each other out at every access, and each time cost a lookup under the executor lock.
    static constexpr size_t kWindowTable = 2 * kWindowSlots + kPageSlots;
    static X64Window Window(uint64_t base, uint64_t size, uint8_t* host) {
        return X64Window{base, size > 31 ? size - 31 : 0, reinterpret_cast<uint64_t>(host) - base, size};
    }
    static size_t WindowSlot(uint64_t va) { return static_cast<size_t>((va >> 20) ^ (va >> 32)) & 4095; }
    bool profile = false;
    uint64_t profile_from = 0; // MACKY_X64_NATIVE_PROFILE_FROM: count only from this global step on
    std::unordered_map<uint64_t, uint64_t> step_rips, interp_rips;
    std::unordered_map<uint64_t, uint64_t> enter_rips, abandon_rips; // where the executor enters; calls and jumps whose frame never returned

    NativeModule* At(uint64_t va) const {
        for (const auto& m : mods)
            if (va - m->base < m->size) return m.get();
        return nullptr;
    }
    bool NoCache(uint64_t page_va) const {
        const NativeModule* m = At(page_va);
        return m && m->NoCache(page_va);
    }
    bool AnyNoCache(uint64_t first, uint64_t last) const {
        for (const auto& m : mods)
            if (m->AnyNoCache(first, last)) return true;
        return false;
    }
    bool AnyWritable(uint64_t first, uint64_t last) const {
        for (const auto& m : mods)
            if (m->AnyWritable(first, last)) return true;
        return false;
    }
};

struct NativeHooks {
    static uint8_t* Translate(X64State* s, uint64_t va, uint64_t size, int write) {
        return static_cast<X64HybridExecutor*>(s->host)->NativeTranslate(*s, va, size, write != 0);
    }
    // The part of a hook that needs the executor. It is entered from module code, so no exception may leave it, and with
    // concurrent threads it is a safe point: the registers go to t.cpu, then the lock is taken, and given back at the end.
    template <class F> static int Locked(X64HybridExecutor& ex, X64Thread& t, F&& body) {
        X64State& s = *t.native;
        for (int i = 0; i < 16; ++i) t.cpu.gpr[i] = s.gpr[i];
        t.cpu.rflags = s.rflags;
        t.cpu.rip = s.rip;
        if (ex.concurrent_) ex.LeaveGuestCode(t);
        int code = macky_x64::kX64Exit;
        try {
            if (ex.concurrent_) ex.CheckUnwind(t);
            code = body();
        } catch (...) {
            t.native_pending = std::current_exception();
        }
        if (ex.concurrent_) ex.EnterGuestCode(t);
        return code;
    }
    static int Step(X64State* s, uint64_t next) {
        auto& ex = *static_cast<X64HybridExecutor*>(s->host);
        const uint64_t epoch = ex.NativeCodeEpoch(); // before the lock: another thread may change code while this one waits for it
        return Locked(ex, ex.T(), [&] { return ex.NativeStep(next, epoch); });
    }
    static uint64_t Tsc(X64State* s, uint64_t ran) { return static_cast<X64HybridExecutor*>(s->host)->Tsc(ran); } // no lock
    static int Call(X64State* s, uint64_t target, uint64_t ret, uint64_t frame_rsp) {
        return static_cast<X64HybridExecutor*>(s->host)->NativeCall(target, ret, frame_rsp);
    }
};

namespace {
constexpr uint64_t kWindow = 1ull << 20;
constexpr uint64_t kConcurrentBudget = 200000; // instructions between two looks at the executor: about 1 ms

uintptr_t HostStackGuard() {
    pthread_t self = pthread_self();
    const uintptr_t top = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self));
    const size_t size = pthread_get_stacksize_np(self);
    const size_t margin = std::max<size_t>(64 * 1024, size / 4);
    return top - size + std::min(margin, size / 2);
}

bool Writable(uint32_t protect) { return (protect & (0x04 | 0x08 | 0x40 | 0x80)) != 0; }
} // namespace

bool X64HybridExecutor::LoadNativeModule(const std::string& path, std::string& error_out) {
    if (image_base_ == 0 || image_size_ == 0) {
        error_out = "LoadNativeModule: load the PE first";
        return false;
    }
    auto m = OpenNativeModule(path, error_out);
    return m && AttachNativeModule(std::move(m), image_base_, image_size_, image_sections_, error_out);
}

std::shared_ptr<X64HybridExecutor::NativeModule> X64HybridExecutor::OpenNativeModule(const std::string& path, std::string& error_out) const {
    auto m = std::make_shared<NativeModule>();
    m->handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m->handle) {
        error_out = std::string("dlopen: ") + dlerror();
        return nullptr;
    }
    auto sym = [&](const char* n) { return dlsym(m->handle, n); };
    auto abi = reinterpret_cast<uint32_t (*)()>(sym("macky_x64_abi_version"));
    auto base = reinterpret_cast<uint64_t (*)()>(sym("macky_x64_image_base"));
    auto hash = reinterpret_cast<uint64_t (*)()>(sym("macky_x64_image_hash"));
    auto ecount = reinterpret_cast<size_t (*)()>(sym("macky_x64_entry_count"));
    auto ents = reinterpret_cast<const X64ModuleEntry* (*)()>(sym("macky_x64_entries"));
    auto fcount = reinterpret_cast<size_t (*)()>(sym("macky_x64_function_count"));
    auto fns = reinterpret_cast<const X64ModuleFunction* (*)()>(sym("macky_x64_functions"));
    if (!abi || !base || !hash || !ecount || !ents || !fcount || !fns) {
        error_out = "not an x64 native module (missing macky_x64_* symbols)";
        return nullptr;
    }
    if (abi() != X64Lifter::ModuleAbiVersion()) {
        error_out = "module ABI differs from this build (rebuild it with macky_recomp)";
        return nullptr;
    }
    m->base = base();
    m->code_hash = hash();
    m->entries = ents();
    m->nentries = ecount();
    m->fns = fns();
    m->nfns = fcount();
    return m;
}

bool X64HybridExecutor::AttachNativeModule(std::shared_ptr<NativeModule> m, uint64_t image_base, uint64_t image_size,
                                           const std::vector<Pe64Section>& sections, std::string& error_out) {
    if (m->base != image_base) {
        error_out = "module was built for another image base";
        return false;
    }
    // Same rule as X64Lifter::ImageCodeHash, over the image as loaded (before anything ran).
    uint64_t h = X64Lifter::HashBytes(nullptr, 0, image_base);
    for (const auto& s : sections) {
        if (!s.IsExecutable() && !s.ContainsCode()) continue;
        if (s.raw_size == 0) continue;
        uint64_t n = s.raw_size;
        if (s.virtual_size) n = std::min<uint64_t>(n, s.virtual_size);
        const uint64_t va = image_base + s.virtual_address;
        const uint8_t* p = mem_.Translate(va, static_cast<size_t>(n));
        if (!p) {
            error_out = "image section not mapped";
            return false;
        }
        h = X64Lifter::HashBytes(p, static_cast<size_t>(n), h ^ va);
    }
    if (h != m->code_hash) {
        error_out = "module was built from another exe (code hash differs)";
        return false;
    }
    m->size = image_size;
    m->state.assign(m->nfns, 0);
    if (image_base == image_base_) m->bytes = std::make_unique<std::atomic<const uint8_t*>[]>(m->nfns);
    m->entry_bits.assign((m->size + 63) / 64, 0);
    for (size_t i = 0; i < m->nentries; ++i) {
        const uint64_t off = m->entries[i].va - m->base;
        if (off >= m->size || (i && m->entries[i].va <= m->entries[i - 1].va)) {
            error_out = "module entries are not sorted addresses of the image";
            return false;
        }
        m->entry_bits[off / 64] |= 1ull << (off % 64);
    }
    m->entry_rank.resize(m->entry_bits.size());
    uint32_t rank = 0;
    for (size_t w = 0; w < m->entry_bits.size(); ++w) {
        m->entry_rank[w] = rank;
        rank += static_cast<uint32_t>(__builtin_popcountll(m->entry_bits[w]));
    }
    const size_t pages = static_cast<size_t>((m->size + kPageSize - 1) / kPageSize);
    m->page_fns.assign(pages, {});
    m->page_writable.assign(pages, 0);
    m->page_nocache.assign(pages, 0);
    m->chunk_nocache.assign(static_cast<size_t>((m->size + NativeModule::kChunk - 1) / NativeModule::kChunk), 0);
    for (size_t i = 0; i < m->nfns; ++i) {
        const auto& f = m->fns[i];
        if (f.end <= f.begin || f.begin < m->base) continue;
        for (uint64_t p = (f.begin - m->base) / kPageSize; p <= (f.end - 1 - m->base) / kPageSize && p < pages; ++p) {
            m->page_fns[static_cast<size_t>(p)].push_back(static_cast<uint32_t>(i));
        }
    }
    if (!native_) {
        native_ = std::make_shared<NativeModules>();
        native_->profile = std::getenv("MACKY_X64_NATIVE_PROFILE") != nullptr;
        if (const char* from = std::getenv("MACKY_X64_NATIVE_PROFILE_FROM")) native_->profile_from = std::strtoull(from, nullptr, 0);
    }
    if (concurrent_) StopNative(); // calls between modules look at `mods` without the lock
    native_->stats.functions += m->nfns;
    native_->stats.entries += m->nentries;
    auto& mods = native_->mods; // loaded again: the new one counts
    mods.erase(std::remove_if(mods.begin(), mods.end(), [&](const auto& old) { return old->base == m->base; }), mods.end());
    mods.push_back(std::move(m));
    DropWindows();
    return true;
}

uint64_t X64HybridExecutor::NativeModuleBase(const NativeModule& m) { return m.base; }

uint64_t X64GuestDllModuleBase(const std::string& dll_sha256) {
    // Below the CRT's fixed regions, far from the heap: 1024 slots of 16 MiB.
    const uint64_t slot = std::strtoull(dll_sha256.substr(0, 8).c_str(), nullptr, 16) % 1024;
    return 0x00007FF8'00000000ull + slot * 0x01000000ull;
}

std::string X64GuestDllModulePath(const std::string& dir, const std::string& dll_path, const std::string& dll_sha256) {
    char abi[16];
    std::snprintf(abi, sizeof abi, "%08x", X64Lifter::ModuleAbiVersion());
    std::string stem = std::filesystem::path(dll_path).stem().string();
    for (char& c : stem) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return (std::filesystem::path(dir) / (stem + "-" + dll_sha256.substr(0, 32) + "-" + abi + ".dylib")).string();
}

X64HybridExecutor::NativeStats X64HybridExecutor::GetNativeStats() const {
    NativeStats s = native_ ? native_->stats : NativeStats{};
    for (const auto& t : threads_) {
        const auto& c = t->counts;
        s.enters += c.enters; s.native_steps += c.native_steps; s.step_hooks += c.step_hooks; s.call_hooks += c.call_hooks; s.inline_imports += c.inline_imports;
        s.direct_calls += c.direct_calls; s.abandoned += c.abandoned; s.writable_enters += c.writable_enters;
        s.own_writes += c.own_writes; s.stale_exits += c.stale_exits; s.writable_mismatches += c.writable_mismatches;
        s.rehashes += c.rehashes; s.translates += c.translates; s.window_walks += c.window_walks;
        s.uncached_watch += c.uncached_watch; s.uncached_image += c.uncached_image; s.window_flushes += c.window_flushes;
    }
    s.interp_steps = interp_steps_;
    return s;
}

bool X64HybridExecutor::NativeEntryBit(uint64_t rip) const {
    for (const auto& m : native_->mods) {
        const uint64_t off = rip - m->base;
        if (off < m->size) return (m->entry_bits[off / 64] >> (off % 64)) & 1;
    }
    return false;
}

X64State& X64HybridExecutor::NativeState(X64Thread& t) {
    if (!t.native) {
        t.native = std::make_unique<X64State>();
        X64State& s = *t.native;
        s = X64State{};
        s.translate = &NativeHooks::Translate;
        s.step = &NativeHooks::Step;
        s.call = &NativeHooks::Call;
        s.tsc = &NativeHooks::Tsc;
        s.host = this;
        DropThreadWindows(t, WindowEpoch());
    }
    if (const pthread_t self = pthread_self(); t.native_host != self) { // Run may be called from another host thread
        t.native_host = self;
        t.native->host_stack_guard = HostStackGuard();
    }
    return *t.native;
}

void X64HybridExecutor::NativeFlush(X64State& s) {
    if (s.icount) {
        steps_.store(steps_.load(std::memory_order_relaxed) + s.icount, std::memory_order_relaxed);
        T().counts.native_steps += s.icount;
        if (concurrent_) T().steps += s.icount;
        s.icount = 0;
    }
}

void X64HybridExecutor::NoteNativeStep(uint64_t rip) {
    ++T().counts.step_hooks;
    if (native_->profile && StepsExecuted() >= native_->profile_from) ++native_->step_rips[rip];
}

void X64HybridExecutor::NoteInterpStep(uint64_t rip) {
    if (native_ && native_->profile && StepsExecuted() >= native_->profile_from) ++native_->interp_rips[rip];
}

void X64HybridExecutor::PrintNativeProfile(std::FILE* out, size_t n) const {
    if (!native_ || !native_->profile) return;
    auto dump = [&](const char* what, const std::unordered_map<uint64_t, uint64_t>& m) {
        std::vector<std::pair<uint64_t, uint64_t>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        uint64_t total = 0;
        for (const auto& [rip, c] : v) total += c;
        std::fprintf(out, "[x64_native] %s: %llu at %zu rips\n", what, static_cast<unsigned long long>(total), v.size());
        for (size_t i = 0; i < v.size() && i < n; ++i) {
            uint8_t b[12] = {};
            const bool ok = mem_.Read(v[i].first, b, sizeof b);
            std::fprintf(out, "  %#llx %12llu  %s", static_cast<unsigned long long>(v[i].first),
                         static_cast<unsigned long long>(v[i].second), ok ? "" : "?");
            if (ok) for (uint8_t x : b) std::fprintf(out, "%02x ", x);
            std::fprintf(out, "%s\n", (native_->At(v[i].first) && native_->At(v[i].first)->Lookup(v[i].first) >= 0) ? " [entry]" : "");
        }
    };
    dump("step hooks", native_->step_rips);
    dump("interpreted", native_->interp_rips);
    dump("enters", native_->enter_rips);
    dump("abandoned call hooks", native_->abandon_rips);
    // Why each interpreted step was not native: where its address falls in the module.
    using Fn = std::pair<const NativeModule*, int>;
    auto fn_of = [&](uint64_t va) -> int {
        if (!native_->At(va)) return -2;
        const NativeModule& m = *native_->At(va);
        const size_t p = static_cast<size_t>((va - m.base) / kPageSize);
        if (p >= m.page_fns.size()) return -2;
        for (uint32_t fi : m.page_fns[p])
            if (va >= m.fns[fi].begin && va < m.fns[fi].end) return static_cast<int>(fi);
        return -1;
    };
    uint64_t outside = 0, no_fn = 0, by_state[3] = {}, writable = 0;
    std::map<Fn, uint64_t> per_fn;
    for (const auto& [rip, c] : native_->interp_rips) {
        const int fi = fn_of(rip);
        if (fi == -2) outside += c;
        else if (fi == -1) no_fn += c;
        else {
            const NativeModule& m = *native_->At(rip);
            by_state[std::min<uint8_t>(m.state[static_cast<size_t>(fi)], 2)] += c;
            if (m.AnyWritable(m.fns[fi].begin, m.fns[fi].end)) writable += c;
            per_fn[{&m, fi}] += c;
        }
    }
    std::fprintf(out, "[x64_native] interpreted by cause: outside image %llu, in image but in no module function %llu, "
                      "in unverified functions %llu (on writable pages %llu), in verified functions %llu, in disabled "
                      "functions %llu\n",
                 static_cast<unsigned long long>(outside), static_cast<unsigned long long>(no_fn),
                 static_cast<unsigned long long>(by_state[0]), static_cast<unsigned long long>(writable),
                 static_cast<unsigned long long>(by_state[1]), static_cast<unsigned long long>(by_state[2]));
    std::vector<std::pair<Fn, uint64_t>> fv(per_fn.begin(), per_fn.end());
    std::sort(fv.begin(), fv.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (size_t i = 0; i < fv.size() && i < n; ++i) {
        const NativeModule& m = *fv[i].first.first;
        const X64ModuleFunction& f = m.fns[static_cast<size_t>(fv[i].first.second)];
        std::fprintf(out, "  fn %#llx..%#llx %12llu interpreted, state %u%s\n", static_cast<unsigned long long>(f.begin),
                     static_cast<unsigned long long>(f.end), static_cast<unsigned long long>(fv[i].second),
                     static_cast<unsigned>(m.state[static_cast<size_t>(fv[i].first.second)]),
                     m.AnyWritable(f.begin, f.end) ? ", writable page" : "");
    }
}

std::vector<std::pair<uint64_t, uint64_t>> X64HybridExecutor::NativeDisabledFunctions() const {
    std::vector<std::pair<uint64_t, uint64_t>> out;
    if (!native_) return out;
    for (const auto& m : native_->mods) {
        for (size_t i = 0; i < m->nfns; ++i)
            if (m->state[i] == 2) out.emplace_back(m->fns[i].begin, m->fns[i].end);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool X64HybridExecutor::ChangedCodeSnapshot(const Pe64Image& file, ImageSnapshot& out, std::string& error, uint32_t merge_gap) const {
    out = ImageSnapshot{};
    if (image_base_ == 0 || file.ImageBase() != image_base_ || file.Sections().size() != image_sections_.size()) {
        error = "not the exe this executor loaded";
        return false;
    }
    out.image_base = image_base_;
    const std::vector<uint8_t>& raw = file.RawBytes();
    for (const Pe64Section& s : file.Sections()) {
        // Same bytes as X64Lifter's Image: executable sections, min(raw, virtual) bytes from the file.
        if (!s.IsExecutable() && !s.ContainsCode()) continue;
        if (s.raw_size == 0 || s.raw_offset >= raw.size()) continue;
        uint64_t n = std::min<uint64_t>(s.raw_size, raw.size() - s.raw_offset);
        if (s.virtual_size) n = std::min<uint64_t>(n, s.virtual_size);
        const uint8_t* disk = raw.data() + s.raw_offset;
        const uint8_t* live = mem_.Translate(image_base_ + s.virtual_address, static_cast<size_t>(n));
        if (!live) {
            error = "section " + s.name + " not mapped";
            return false;
        }
        uint64_t i = 0;
        while (i < n) {
            if (live[i] == disk[i]) {
                ++i;
                continue;
            }
            const uint64_t b = i;
            uint64_t e = i + 1, same = 0;
            for (uint64_t j = e; j < n; ++j) { // run end: the last differing byte before a gap of merge_gap equal ones
                if (live[j] != disk[j]) {
                    e = j + 1;
                    same = 0;
                } else if (++same >= merge_gap) {
                    break;
                }
            }
            out.ranges.push_back({s.virtual_address + static_cast<uint32_t>(b), std::vector<uint8_t>(live + b, live + e)});
            i = e;
        }
    }
    if (out.ranges.size() > 65536) return ChangedCodeSnapshot(file, out, error, merge_gap * 4); // the reader's cap
    return true;
}

uint64_t X64HybridExecutor::ChangedCodeBytes(const Pe64Image& file) const {
    uint64_t changed = 0;
    if (image_base_ == 0 || file.ImageBase() != image_base_) return 0;
    const std::vector<uint8_t>& raw = file.RawBytes();
    for (const Pe64Section& s : file.Sections()) {
        if ((!s.IsExecutable() && !s.ContainsCode()) || s.raw_size == 0 || s.raw_offset >= raw.size()) continue;
        uint64_t n = std::min<uint64_t>(s.raw_size, raw.size() - s.raw_offset);
        if (s.virtual_size) n = std::min<uint64_t>(n, s.virtual_size);
        const uint8_t* live = mem_.Translate(image_base_ + s.virtual_address, static_cast<size_t>(n));
        if (!live) continue;
        for (uint64_t i = 0; i < n; ++i) changed += live[i] != raw[s.raw_offset + i];
    }
    return changed;
}

void X64HybridExecutor::InvalidateNativeCode(uint64_t first, uint64_t last) {
    if (!native_ || last <= first) return;
    if (concurrent_) StopNative();
    for (const auto& mod : native_->mods) {
        NativeModule& m = *mod;
        if (last <= m.base || first >= m.base + m.size) continue;
        const uint64_t a = (std::max(first, m.base) - m.base) / kPageSize, b = (std::min(last, m.base + m.size) - 1 - m.base) / kPageSize;
        for (uint64_t p = a; p <= b && p < m.page_fns.size(); ++p) {
            for (uint32_t fi : m.page_fns[static_cast<size_t>(p)]) {
                const X64ModuleFunction& f = m.fns[fi];
                if (f.end <= first || f.begin >= last) continue;
                if (m.state[fi] == 1) ++native_->code_epoch;
                m.state[fi] = 0;
            }
        }
    }
}

uint64_t X64HybridExecutor::NativeCodeEpoch() const { return native_->code_epoch; }
void X64HybridExecutor::NoteStaleNativeExit() { ++T().counts.stale_exits; }

bool X64HybridExecutor::NativeFramesStale(uint64_t epoch_before) const {
    if (native_->code_epoch != epoch_before) return true;
    for (const X64ModuleFunction* fn : T().native_running) {
        ++T().counts.rehashes;
        const X64ModuleFunction& f = *fn;
        const uint8_t* bytes = mem_.Translate(f.begin, static_cast<size_t>(f.end - f.begin));
        if (!bytes || X64Lifter::HashBytes(bytes, static_cast<size_t>(f.end - f.begin)) != f.hash) return true;
    }
    return false;
}

void X64HybridExecutor::NativeResume(X64Thread& t) {
    X64State& s = *t.native;
    const X64CpuState& cpu = t.cpu;
    s.ymm = const_cast<uint8_t*>(&cpu.ymm[0][0]);
    s.mxcsr = const_cast<uint32_t*>(&cpu.mxcsr);
    for (int i = 0; i < 16; ++i) s.gpr[i] = cpu.gpr[i];
    s.rflags = cpu.rflags;
    s.rip = cpu.rip;
    s.gs_base = cpu.gs_base;
    s.fs_base = cpu.fs_base;
    if (const uint64_t epoch = WindowEpoch(); t.native_window_epoch != epoch) {
        DropThreadWindows(t, epoch);
    }
    t.windows_cut = false;
    s.icount = 0;
    // Exactly where RunLoop has work to do: the KUSER_SHARED_DATA refresh, the end of the quantum, the step
    // limit. Translated blocks check it before running, so every one of those happens at the same step as
    // in the interpreter (same thread switches, same virtual clock).
    const uint64_t now = StepsExecuted();
    if (concurrent_) { // nothing happens at an exact step: only far enough apart for the refresh and a requested stop
        const uint64_t left = step_end_ == 0 ? kConcurrentBudget : step_end_ > now ? std::min(kConcurrentBudget, step_end_ - now) : 0;
        __atomic_store_n(&s.budget, left, __ATOMIC_RELAXED);
        return;
    }
    uint64_t lim = last_refresh_step_ + 4096;
    if (step_end_ != 0) lim = std::min(lim, step_end_);
    lim = std::min(lim, quantum_end_);
    s.budget = lim > now ? lim - now : 0;
}

int X64HybridExecutor::EnterNative(X64Thread& t) {
    NativeModules& all = *native_;
    X64CpuState& cpu = t.cpu;
    NativeModule* const mod = all.At(cpu.rip);
    if (!mod) return -1;
    NativeModule& m = *mod;
    const int fi = m.Lookup(cpu.rip);
    if (fi < 0) return -1;
    uint8_t& state = m.state[static_cast<size_t>(fi)];
    const uint8_t st = state;
    if (st == 2) return -1;
    const X64ModuleFunction& f = m.fns[fi];
    // On writable pages (the anti-tamper decrypting code) the function runs only if its bytes still match,
    // checked on every entry; it stays unverified (0), so translated code never calls it directly, and
    // NativeTranslate leaves writes into its bytes to the interpreter while it runs.
    const bool writable = st == 0 && m.AnyWritable(f.begin, f.end);
    const uint8_t* late_check = nullptr; // concurrent: compared below, without the lock (it is most of the anti-tamper's time)
    if (writable && concurrent_ && (late_check = mem_.Translate(f.begin, static_cast<size_t>(f.end - f.begin)))) {
        if (m.bytes) m.bytes[static_cast<size_t>(fi)].store(late_check, std::memory_order_relaxed);
    } else if (st == 0) {
        const uint8_t* bytes = mem_.Translate(f.begin, static_cast<size_t>(f.end - f.begin));
        if (bytes && X64Lifter::HashBytes(bytes, static_cast<size_t>(f.end - f.begin)) == f.hash) {
            if (writable) {
                ++t.counts.writable_enters;
            } else {
                __atomic_store_n(&state, uint8_t{1}, __ATOMIC_RELAXED); // translated code reads it without the lock
                ++all.stats.verified;
            }
        } else if (writable) {
            // Code on a writable page that does not match yet (still encrypted, about to be decrypted in place):
            // interpreted this time, checked again on the next entry. A module lifted from a decrypted snapshot
            // (macky_recomp --image-snapshot) matches once the protection has decrypted it.
            ++t.counts.writable_mismatches;
            return -1;
        } else {
            __atomic_store_n(&state, uint8_t{2}, __ATOMIC_RELAXED);
            ++all.stats.disabled;
            return -1;
        }
    }
    X64State& s = NativeState(t);
    NativeResume(t);
    ++t.counts.enters;
    if (all.profile && StepsExecuted() >= all.profile_from) ++all.enter_rips[cpu.rip];
    if (writable) {
        t.native_running.push_back(&f);
    }
    const uint8_t* const caller_ok = s.fn_ok; // the native frame below may be another module's
    s.fn_ok = m.state.data();
    if (concurrent_) {
        ConcurrentTick(t);
        EnterGuestCode(t);
        if (late_check && X64Lifter::HashBytes(late_check, static_cast<size_t>(f.end - f.begin)) != f.hash) {
            LeaveGuestCode(t);
            s.fn_ok = caller_ok;
            t.native_running.pop_back();
            ++t.counts.writable_mismatches;
            CheckUnwind(t);
            return -1;
        }
        if (late_check) ++t.counts.writable_enters;
    }
    const int code = f.code(&s);
    s.fn_ok = caller_ok;
    if (writable) {
        t.native_running.pop_back();
    }
    // Before the lock: whoever suspended this thread reads (or replaces) its context while it waits there.
    if (!t.native_pending) {
        for (int i = 0; i < 16; ++i) cpu.gpr[i] = s.gpr[i];
        cpu.rflags = s.rflags;
        cpu.rip = s.rip;
    }
    if (concurrent_) LeaveGuestCode(t);
    if (t.native_pending) {
        // Thrown under a hook (the guest CPU state is whatever the thrower left in cpu): every native frame has
        // returned, so it continues from here as it would from the interpreter.
        std::exception_ptr e = std::move(t.native_pending);
        t.native_pending = nullptr;
        std::rethrow_exception(e);
    }
    NativeFlush(s);
    if (concurrent_) CheckUnwind(t);
    return code;
}

int X64HybridExecutor::NativeCall(uint64_t target, uint64_t return_rip, uint64_t frame_rsp) {
    X64Thread& t = T();
    X64State& s = *t.native;
    NativeModules& all = *native_;
    t.prev_rip = s.rip; // the call/jmp that left native code (the emitter sets s.rip to it): import_caller_rip
    const uint64_t from_rip = s.rip;
    ++t.counts.call_hooks;
    const uint64_t epoch = all.code_epoch;
    s.rip = target;
    // Straight into verified translated code: its state is already in s and it checks the budget itself, so every
    // event still happens at the same step. Whatever does not end in a plain return goes on in the executor below.
    // With concurrent threads this part runs without the lock: what it reads only changes under StopNative.
    if (NativeModule* const mod = all.At(target); mod && target != return_rip && !(s.rflags & x64flags::TF)) {
        const int fi = mod->Lookup(target);
        const uint8_t st = fi >= 0 ? __atomic_load_n(&mod->state[static_cast<size_t>(fi)], __ATOMIC_RELAXED) : 2;
        const X64ModuleFunction* writable = nullptr; // code on a writable page: its bytes are compared at every call, as EnterNative does
        if (st == 0 && concurrent_ && mod->bytes) {
            const X64ModuleFunction& f = mod->fns[fi];
            const uint8_t* const bytes = mod->bytes[static_cast<size_t>(fi)].load(std::memory_order_relaxed);
            if (bytes && mod->AnyWritable(f.begin, f.end) && X64Lifter::HashBytes(bytes, static_cast<size_t>(f.end - f.begin)) == f.hash) writable = &f;
        }
        if (st == 1 || writable) {
            ++t.counts.direct_calls;
            const uint8_t* const caller_ok = s.fn_ok;
            s.fn_ok = mod->state.data();
            if (writable) {
                t.native_running.push_back(writable);
                ++t.counts.writable_enters;
            }
            const int code = mod->fns[fi].code(&s);
            if (writable) t.native_running.pop_back();
            s.fn_ok = caller_ok;
            if (code == macky_x64::kX64Stop || t.native_pending) return code; // native_stop / the exception wait for EnterNative
            if (code == macky_x64::kX64Ret && s.rip == return_rip && s.gpr[X64CpuState::RSP] == frame_rsp) {
                // Every hook below has already compared the bytes of the frames that run on writable pages, and translated
                // code cannot write into them (NativeTranslate): only the epoch can have moved.
                if (all.code_epoch == epoch) return 0;
                NoteStaleNativeExit();
                return macky_x64::kX64Exit;
            }
        }
    }
    if (int code = 0; concurrent_ && target >= kTrampolineBase && RunInlineImport(t, target, return_rip, frame_rsp, epoch, code)) return code;
    return NativeHooks::Locked(*this, t, [&]() -> int {
        NativeFlush(s);
        X64RunResult r;
        const bool saved = t.nested_abandoned;
        t.nested_abandoned = false;
        RunLoop(return_rip, r, frame_rsp);
        const bool abandoned = t.nested_abandoned;
        t.nested_abandoned = saved;
        NativeResume(t);
        if (r.reason == X64StopReason::Returned) {
            if (!NativeFramesStale(epoch)) return 0;
            // The callee rewrote (or unprotected) code a native frame below is running: leave every native frame and
            // continue in the executor at the return address, where the entry check sees the new bytes.
            NoteStaleNativeExit();
            return macky_x64::kX64Exit;
        }
        if (abandoned) {
            ++t.counts.abandoned;
            if (all.profile && StepsExecuted() >= all.profile_from) ++all.abandon_rips[from_rip];
            return macky_x64::kX64Exit;
        }
        t.native_stop = r;
        return macky_x64::kX64Stop;
    });
}

uint64_t X64InlineCall::Arg(int i) const {
    static constexpr uint8_t kReg[4] = {1, 2, 8, 9};
    return s.gpr[kReg[i]];
}
void X64InlineCall::Ret(uint64_t v) { s.gpr[X64CpuState::RAX] = v; }
uint8_t* X64InlineCall::At(uint64_t va, uint64_t size, bool write) { return ex.NativeTranslate(s, va, size, write); }
bool X64InlineCall::Waited(uint64_t lock) const { return ex.key_waiters_[X64HybridExecutor::KeySlot(lock)].load(std::memory_order_seq_cst) != 0; }

uint64_t X64InlineArgs::Arg(int i) const {
    if (i < 4) return c.Arg(i);
    uint64_t v = 0;
    ReadMem(c.s.gpr[X64CpuState::RSP] + 8 + 8 * static_cast<uint64_t>(i), &v, 8);
    return v;
}
bool X64InlineArgs::ReadMem(uint64_t va, void* out, uint64_t n) const {
    if (!n) return true;
    const uint8_t* const p = c.At(va, n, false);
    if (!p) throw X64InlineMiss{};
    std::atomic_thread_fence(std::memory_order_acq_rel); // plain accesses between the guest's ordered ones
    std::memcpy(out, p, n);
    std::atomic_thread_fence(std::memory_order_acquire);
    return true;
}
bool X64InlineArgs::WriteMem(uint64_t va, const void* in, uint64_t n) const {
    if (!n) return true;
    uint8_t* const p = c.At(va, n, true);
    if (!p) throw X64InlineMiss{};
    std::atomic_thread_fence(std::memory_order_acq_rel);
    std::memcpy(p, in, n);
    std::atomic_thread_fence(std::memory_order_acq_rel);
    return true;
}
std::string X64InlineArgs::ReadCString(uint64_t va, size_t max) const {
    std::string s;
    while (s.size() < max) {
        char b[64];
        const uint64_t at = va + s.size();
        const size_t n = std::min({sizeof b, max - s.size(), static_cast<size_t>(4096 - (at & 4095))});
        ReadMem(at, b, n);
        const size_t len = strnlen(b, n);
        s.append(b, len);
        if (len < n) break;
    }
    return s;
}

// From NativeCall, in translated code: true when the import has been made (its frame is popped and `code` is NativeCall's answer).
bool X64HybridExecutor::RunInlineImport(X64Thread& t, uint64_t target, uint64_t return_rip, uint64_t frame_rsp, uint64_t epoch, int& code) {
    X64State& s = *t.native;
    const uint64_t off = target - kTrampolineBase, idx = off / kTrampolineStride;
    if (!inline_table_ || idx >= kInlineSlots || off % kTrampolineStride || (s.rflags & x64flags::TF)) return false;
    const InlineImport* const fn = inline_table_[idx].load(std::memory_order_acquire);
    if (!fn || s.gpr[X64CpuState::RSP] + 8 != frame_rsp) return false;
    X64InlineCall call{*this, s, t.id};
    if (!(*fn)(call)) return false;
    ++t.counts.inline_imports;
    s.rip = return_rip;
    s.gpr[X64CpuState::RSP] = frame_rsp;
    code = 0;
    if (!call.freed) return true;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!call.Waited(call.freed)) return true;
    code = NativeHooks::Locked(*this, t, [&]() -> int { // a thread began to wait for it just now
        NativeFlush(s);
        WakeKey(call.freed);
        NativeResume(t);
        if (s.rip != return_rip || s.gpr[X64CpuState::RSP] != frame_rsp) return macky_x64::kX64Exit; // its context was replaced
        if (!NativeFramesStale(epoch)) return 0;
        NoteStaleNativeExit();
        return macky_x64::kX64Exit;
    });
    return true;
}

void X64HybridExecutor::DropThreadWindows(X64Thread& t, uint64_t epoch) {
    constexpr size_t n = NativeModules::kWindowTable;
    if (!t.windows) {
        t.windows = std::make_unique<X64Window[]>(n);
        t.native->win = t.windows.get();
    } else {
        std::memset(static_cast<void*>(t.windows.get()), 0, n * sizeof(X64Window)); // lim and size 0: nothing matches
        ++t.counts.window_flushes;
    }
    t.native->stk = X64Window{};
    t.native_window_epoch = epoch;
}

void X64HybridExecutor::DropWindows(uint64_t first, uint64_t last) {
    if (concurrent_) StopNative();
    const auto over = [&](X64Window& w) {
        if (!w.size || w.base >= last || w.base + w.size <= first) return false;
        w = X64Window{};
        return true;
    };
    constexpr size_t kSlots = NativeModules::kWindowSlots, kPages = NativeModules::kPageSlots;
    const uint64_t mib = first & ~(kWindow - 1), page = first & ~(kPageSize - 1);
    for (const auto& t : threads_) {
        if (!t->windows || t->native_window_epoch != WindowEpoch()) continue; // it drops them all on its way back
        X64Window* const win = t->windows.get();
        bool cut = over(t->native->stk);
        // A window lies in one MiB and in the slot of that MiB; a longer range than there are slots goes through them all.
        if ((last - mib) / kWindow >= kSlots) {
            for (size_t i = 0; i < kSlots; ++i) cut |= over(win[i]) | over(win[kSlots + kPages + i]);
        } else {
            for (uint64_t a = mib; a < last; a += kWindow) {
                const size_t i = NativeModules::WindowSlot(a);
                cut |= over(win[i]) | over(win[kSlots + kPages + i]);
            }
        }
        if ((last - page) / kPageSize >= kPages) {
            for (size_t i = 0; i < kPages; ++i) cut |= over(win[kSlots + i]);
        } else {
            for (uint64_t a = page; a < last; a += kPageSize) cut |= over(win[kSlots + ((a >> 12) & (kPages - 1))]);
        }
        if (cut) t->windows_cut = true;
    }
}

void X64HybridExecutor::UnmapSegment(uint64_t base) {
    uint64_t b = 0, size = 0;
    uint8_t* host = nullptr;
    if (!mem_.SegmentOf(base, b, size, host)) return;
    DropWindows(b, b + size); // the memory behind them is about to go
    mem_.Unmap(base, true);
}

uint8_t* X64HybridExecutor::NativeTranslate(X64State& s, uint64_t va, uint64_t size, bool write) {
    NativeModules& m = *native_;
    X64Thread& t = T();
    ++t.counts.translates;
    // The thread's own table, looked up without the lock (the epoch only changes under StopNative).
    // The code that called keeps windows it already checked (X64Lifter's groups): if they are gone, it leaves.
    if (const uint64_t epoch = WindowEpoch(); t.native_window_epoch != epoch) {
        DropThreadWindows(t, epoch);
        return nullptr;
    }
    if (t.windows_cut) {
        t.windows_cut = false;
        return nullptr;
    }
    X64Window* const pages = s.win + m.kWindowSlots;
    X64Window& slot = s.win[NativeModules::WindowSlot(va)];
    if (const uint64_t off = va - slot.base; off < slot.size && size <= slot.size - off) return reinterpret_cast<uint8_t*>(va + slot.delta);
    // No translated write into the bytes of a function that this thread is running: the interpreter makes it.
    auto own_write = [&] {
        if (!write || t.native_running.empty() || !m.AnyWritable(va, va + size)) return false;
        for (const X64ModuleFunction* f : t.native_running) {
            if (va < f->end && va + size > f->begin) {
                ++t.counts.own_writes;
                return true;
            }
        }
        return false;
    };
    X64Window& page = pages[(va >> 12) & (m.kPageSlots - 1)];
    if (const uint64_t off = va - page.base; off < page.size && size <= page.size - off) return own_write() ? nullptr : reinterpret_cast<uint8_t*>(va + page.delta);
    X64Window& second = pages[m.kPageSlots + NativeModules::WindowSlot(va)];
    if (const uint64_t off = va - second.base; off < second.size && size <= second.size - off) {
        std::swap(slot, second);
        return reinterpret_cast<uint8_t*>(va + slot.delta);
    }
    ++t.counts.window_walks;
    struct Unlock {
        X64HybridExecutor* ex;
        ~Unlock() { if (ex) ex->UnlockExec(); }
    } unlock{nullptr};
    if (concurrent_) {
        if (!LockInHook(t)) return nullptr; // to a safe point: the interpreter makes the access
        unlock.ex = this;
    }
    uint64_t sb = 0, ssz = 0;
    uint8_t* host = nullptr;
    if (!mem_.SegmentOf(va, sb, ssz, host)) return nullptr;
    const uint64_t end = va + size;
    if (end < va || end > sb + ssz) return nullptr;
    const uint64_t first_page = va & ~(kPageSize - 1), last_page = (end - 1) & ~(kPageSize - 1);
    if (!guard_pages_.empty()) {
        for (uint64_t p = first_page; p <= last_page; p += kPageSize) {
            if (guard_pages_.count(p)) return nullptr; // the interpreter raises STATUS_GUARD_PAGE_VIOLATION
        }
    }
    // The window: the part of va's MiB, inside its segment, that translated code may read and write on its own. A guard
    // page, a watched page not written yet and a writable image page (it has a cache of its own, `pages`) stay out: it ends at the nearest one on each side.
    uint64_t wb = std::max(sb, va & ~(kWindow - 1));
    uint64_t we = std::min(sb + ssz, (va & ~(kWindow - 1)) + kWindow);
    bool cache = true;
    if (has_write_watch_) {
        if (write) MarkWriteWatch(va, static_cast<size_t>(size)); // from here on its pages are dirty: plain memory
        if (wb < ww_high_ && we > ww_low_) {
            // Regions do not overlap and are keyed by base: outwards from va while they still meet the window.
            auto after = vregions_.upper_bound(va);
            auto at = after;
            bool watched = false;
            if (at != vregions_.begin()) {
                --at;
                watched = at->second.write_watch && va < at->first + at->second.size;
            } else {
                at = vregions_.end();
            }
            if (watched) {
                for (uint64_t p = first_page; p <= last_page; p += kPageSize) cache = cache && ww_dirty_.count(p);
                if (cache) {
                    uint64_t lo = first_page, hi = last_page + kPageSize;
                    for (auto d = ww_dirty_.find(first_page); d != ww_dirty_.begin() && lo > wb && *std::prev(d) == lo - kPageSize; --d) lo -= kPageSize;
                    for (auto d = std::next(ww_dirty_.find(last_page)); d != ww_dirty_.end() && hi < we && *d == hi; ++d) hi += kPageSize;
                    wb = std::max({wb, lo, at->first});
                    we = std::min({we, hi, at->first + at->second.size});
                    cache = end <= we;
                } else {
                    ++t.counts.uncached_watch;
                }
            } else {
                for (auto it = at; it != vregions_.end() && it->first + it->second.size > wb;) {
                    if (it->second.write_watch) { wb = it->first + it->second.size; break; }
                    if (it == vregions_.begin()) break;
                    --it;
                }
                for (auto it = after; it != vregions_.end() && it->first < we; ++it) {
                    if (it->second.write_watch) { we = it->first; break; }
                }
                cache = end <= we;
            }
        }
    }
    if (cache && !guard_pages_.empty()) { // none in [first_page, last_page]
        auto it = guard_pages_.lower_bound(first_page);
        if (it != guard_pages_.end()) we = std::min(we, *it);
        if (it != guard_pages_.begin()) wb = std::max(wb, *std::prev(it) + kPageSize);
    }
    // Writable image pages: no cached window over them (every access comes back here), and no native write
    // into the bytes of a function that is running natively.
    if (cache && m.AnyNoCache(wb & ~(kPageSize - 1), (we + kPageSize - 1) & ~(kPageSize - 1))) {
        bool own = false;
        for (uint64_t p = first_page; p <= last_page; p += kPageSize) own = own || m.NoCache(p);
        if (own) {
            cache = false;
            ++t.counts.uncached_image;
            if (first_page == last_page && first_page >= sb && first_page + kPageSize <= sb + ssz) page = m.Window(first_page, kPageSize, host + (first_page - sb));
        } else {
            uint64_t lo = first_page, hi = last_page + kPageSize;
            while (lo > wb && lo - kPageSize >= wb && !m.NoCache(lo - kPageSize)) lo -= kPageSize;
            while (hi < we && !m.NoCache(hi)) hi += kPageSize;
            wb = std::max(wb, lo);
            we = std::min(we, hi);
        }
    }
    if (own_write()) return nullptr;
    if (cache) {
        if (slot.size) second = slot;
        slot = m.Window(wb, we - wb, host + (wb - sb));
    }
    return host + (va - sb);
}

void X64HybridExecutor::NativeProtectChanged(uint64_t first, uint64_t last, uint32_t protect) {
    const bool w = Writable(protect);
    if (concurrent_) StopNative();
    for (const auto& mod : native_->mods) {
        NativeModule& m = *mod;
        if (last <= m.base || first >= m.base + m.size) continue;
        for (uint64_t p = (std::max(first, m.base) - m.base) / kPageSize; p < (std::min(last, m.base + m.size) - m.base + kPageSize - 1) / kPageSize &&
                                                                         p < m.page_writable.size();
             ++p) {
            if (w && !m.page_writable[static_cast<size_t>(p)]) DropWindows(m.base + p * kPageSize, m.base + (p + 1) * kPageSize);
            m.SetPageWritable(static_cast<size_t>(p), w);
            if (!w) continue;
            for (uint32_t fi : m.page_fns[static_cast<size_t>(p)]) {
                // Check its bytes again before the next native entry: a verified function may be rewritten, and a
                // disabled one may be about to be decrypted into the bytes it was lifted from (a snapshot module).
                if (m.state[fi] == 1) ++native_->code_epoch; // native frames of it may be live under a hook
                if (m.state[fi] == 1 || m.state[fi] == 2) m.state[fi] = 0;
            }
        }
    }
}

} // namespace macky
