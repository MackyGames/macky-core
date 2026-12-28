// macky_recomp: ahead-of-time x86 -> ARM64 module for X86HybridExecutor::LoadLiftedModule.
//
//   macky_recomp <pe32.exe> --out <module.dylib> [--coverage <dir>] [--static]
//                [--work-dir <dir>] [--max-funcs N] [--jobs J] [--chunk-funcs N]
//                [--lift-section NAME]... [--explain 0xVA]... [--progress] [--image-snapshot FILE]
//
// A PE32+ (x86-64) takes the x64 path (docs/x64-aot.md): .pdata, entry, exports, TLS callbacks, call rel32
// targets, RIP-relative lea targets and DIR64 relocation targets as roots; --image-snapshot and --explain (64-bit VAs) work there too.
//
// --image-snapshot FILE: code the protection decrypted in memory (X86HybridExecutor::SetDecryptedImageSnapshot,
// a file under the user's Application Support), laid over the exe's bytes before lifting. The module's image
// hash is then the decrypted one, and the executor switches it on only once this run's live code matches.
//
// --complement-of BASE.dylib: only the functions BASE does not have. Calls to BASE's functions go straight to
// it, so nothing is translated twice; the executor loads BASE first, unchanged, and then this module.
//
// Without --coverage (or with --static) the whole .text is translated in one run, like daisy: the
// functions come from a static discovery (macky/x86_static_discovery.hpp: entry point, exports, call
// targets, relocations or code pointers in data, `push offset fn`, prologues; switch tables give
// their cases), each candidate checked by a speculative decode. --static with --coverage joins both:
// the coverage adds the functions the static pass missed and its edges name indirect targets, but
// code it never saw is lifted too. Reports how many functions each source found, how many coverage
// functions the static pass missed, and how much of .text ends up native.
//
// --explain 0xVA (repeatable): after lifting, print for each VA the functions whose blocks
// contain it (block kind, interpreter-stub reason) and whether it is a native entry; then exit
// without compiling. Answers "why does s.interp hand off at this address?".
//
// Lifts the functions the game really entered (MACKY_COVERAGE call/icall targets) that start in
// .text, and only code inside .text: sections decrypted or virtualized at run time (.securom,
// Stext...) stay in the interpreter. --lift-section adds an executable section whose code the
// exe ships in clear (SecuROM's relocated functions in .securom): the functions the game entered
// there (call targets, and indirect-jump targets reached from outside it) are lifted too, and
// every one of them checks on entry that guest memory still holds the bytes it was lifted from;
// if not, that call is interpreted. Functions that look like SecuROM's VM stay interpreted. Every import goes through s.import_call, so the module
// shares the executor's shims and handles. The lifted C++ is split into chunks compiled in
// parallel (clang++ -O2) and linked into one .dylib. Generated sources and objects live in the
// work dir (default <out>.work); an unchanged chunk is not recompiled. Nothing here is a game
// file to commit: the module comes from the user's own exe.

#include "macky/image_snapshot.hpp"
#include "macky/pe_loader.hpp"
#include "macky/job_gate.hpp"
#include "macky/prepare.hpp"
#include "macky/x86_lifter.hpp"
#include "macky/x86_static_discovery.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_guest_dll_cache.hpp"
#include "macky/x64_recomp/x64_lifter.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

void Usage() {
    std::cerr << "Usage: macky_recomp <pe32.exe> --out <output.dylib> [--coverage <coverage_dir>] [--static]\n"
                 "                    [--work-dir <dir>] [--max-funcs N] [--jobs J] [--chunk-funcs N]\n"
                 "                    [--lift-section NAME]... [--image-snapshot FILE] [--complement-of <base.dylib>]\n"
                 "       macky_recomp <game's pe32+.dll> --dll-cache <dir> [--image-base 0xVA] [--jobs J]\n";
}

std::string Quote(const std::string& s) { // POSIX shell single quotes
    std::string q = "'";
    for (char c : s) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return q + "'";
}

bool ReadFile(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// Writes only when the content changed, so make-like reuse of the .o keeps working. The objects made from the old
// content go first: killed between the two, the next run must not take them for objects of the new one.
bool WriteIfChanged(const fs::path& p, const std::string& content, bool& changed, const std::function<void()>& drop_objects) {
    std::string old;
    changed = !ReadFile(p, old) || old != content;
    if (!changed) return true;
    drop_objects();
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << content;
    return static_cast<bool>(f);
}

extern "C" char** environ;

// `sh -c cmd`, waited for. Not std::system: Apple's libc serializes it behind a global mutex, so
// the --jobs workers compiled one chunk at a time (Sims2EP9 --static: 28 min at 99 % CPU).
int RunShell(const std::string& cmd, uint64_t* peak_memory = nullptr) {
    const char* argv[] = {"/bin/sh", "-c", cmd.c_str(), nullptr};
    pid_t pid = 0;
    if (posix_spawn(&pid, "/bin/sh", nullptr, nullptr, const_cast<char* const*>(argv), environ) != 0) return -1;
    int status = 0;
    struct rusage used {};
    while (wait4(pid, &status, 0, &used) < 0) {
        if (errno != EINTR) return -1;
    }
    if (peak_memory) *peak_memory = static_cast<uint64_t>(used.ru_maxrss);  // the biggest of the shell and its compiler
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// A file is whole on disk before it gets its final name: after a power cut the name alone must be enough to trust it.
void FlushFile(const fs::path& p) {
    const int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    fsync(fd);
    close(fd);
}

// With --progress somebody waits for this build. If they die (killed, crash) it ends too, compilers included: left
// alone, it would work next to the one that continues it. RecompJob gives it a process group of its own.
bool g_somebody_waits = false;
void EndWithParent() {
    g_somebody_waits = true;
    const pid_t parent = getppid();
    std::thread([parent] {
        const int kq = kqueue();
        struct kevent watch, event;
        EV_SET(&watch, static_cast<uintptr_t>(parent), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
        const bool gone = parent == 1 || kq < 0 || kevent(kq, &watch, 1, nullptr, 0, nullptr) != 0;
        while (!gone && kevent(kq, nullptr, 0, &event, 1, nullptr) < 0 && errno == EINTR) {}
        if (getpgrp() == getpid()) killpg(getpid(), SIGTERM);
        else raise(SIGTERM);
    }).detach();
}

// One build per work folder. A build that is ending (its parent was killed) is given a moment to let go. With --progress
// it waits for the other one: the game opened from Steam while its launcher or MackyStore prepares it.
bool LockWorkDir(const fs::path& dir) {
    const int fd = open((dir / ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    for (int i = 0; i < 100 || g_somebody_waits; ++i) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return true;  // held until this process ends
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    close(fd);
    return false;
}

double Seconds(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
}

std::string Hex(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08x", v);
    return buf;
}

// The sorted native entries of a module built by this tool, which must be for the same exe and ABI.
bool ReadBaseEntries(const std::string& path, uint32_t image_hash, std::vector<uint32_t>* out, std::string* why) {
    void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) { const char* e = dlerror(); *why = e ? e : "dlopen failed"; return false; }
    const auto abi = reinterpret_cast<uint32_t (*)()>(dlsym(h, "macky_module_abi_version"));
    const auto hash = reinterpret_cast<uint32_t (*)()>(dlsym(h, "macky_module_image_hash"));
    const auto count = reinterpret_cast<size_t (*)()>(dlsym(h, "macky_module_entry_count"));
    const auto entries = reinterpret_cast<const uint32_t* (*)()>(dlsym(h, "macky_module_entries"));
    if (!abi || !hash || !count || !entries) *why = "not a macky_recomp module";
    else if (abi() != macky::X86StaticLifter::ModuleAbiVersion()) *why = "its ABI is " + Hex(abi()) + ", this tool's is " + Hex(macky::X86StaticLifter::ModuleAbiVersion());
    else if (hash() != image_hash) *why = "it was built for another executable";
    else if (count() == 0) *why = "it has no native functions";
    else out->assign(entries(), entries() + count());
    dlclose(h);
    return !out->empty();
}

} // namespace

// Writes the sources to work_dir, compiles the chunks that changed in parallel and links out.
// Shared by the PE32 and PE32+ paths. 0 on success.
//
// no_unwind_table (the PE32+ path): link without the compact unwind table (__unwind_info). ld (ld-prime,
// Xcode 26) asserts "compact unwind compressed function offset doesn't fit in 24 bits" once a module is big
// enough that 1021 coalesced entries of one page span more than 16 MiB of __text (AoMRT with a decrypted
// snapshot: 261,184 functions, 1.6 GB of objects). x64 modules need no unwind info: no C++ exception crosses
// their frames (X64HybridExecutor's hooks catch it and EnterNative rethrows it after the native frames return),
// and host backtraces walk the frame pointers.
int BuildModule(const std::string& work_dir, const std::string& out, const std::string& common_header,
                const std::vector<std::string>& chunks, const std::string& dispatch_source, size_t chunk_funcs, unsigned jobs,
                const std::function<void(const char*, size_t, size_t)>& report, bool no_unwind_table = false) {
    struct ModSrc {
        const std::string& common_header;
        const std::vector<std::string>& chunks;
        const std::string& dispatch_source;
    } mod{common_header, chunks, dispatch_source};
    // Sources -> work dir.
    std::error_code ec;
    fs::create_directories(work_dir, ec);
    if (ec) {
        std::cerr << "[macky_recomp] cannot create " << work_dir << ": " << ec.message() << "\n";
        return 1;
    }
    const fs::path wd(work_dir);
    if (!LockWorkDir(wd)) {
        std::cerr << "[macky_recomp] another build is using " << work_dir << "\n";
        return 75;
    }
    // -mno-outline: at -O2 clang moves repeated sequences to OUTLINED_FUNCTION_n (its size saving for arm64). Translated code
    // is nothing but repeated sequences, and in a module past the 128 MB reach of a branch each of those calls goes through a
    // chain of linker islands: 75 % of the time of AoM Retold's render thread (docs/hilos-invitados-estudio.md 12.2e).
    const std::string flags = "-std=c++17 -O2 -mno-outline -fPIC -fvisibility=hidden -arch arm64";
    const auto drop_all = [&] {
        std::error_code e;
        for (const auto& entry : fs::directory_iterator(wd, e))
            if (entry.path().extension() == ".o") fs::remove(entry.path(), e);
    };
    bool header_changed = false, changed = false;
    // Objects from before flags.txt existed were made with these flags: only a different file throws them away.
    const bool had_flags = fs::exists(wd / "flags.txt", ec);
    if (!WriteIfChanged(wd / "module_common.hpp", mod.common_header, header_changed, drop_all) ||
        !WriteIfChanged(wd / "flags.txt", flags, changed, [&] { if (had_flags) drop_all(); })) {
        std::cerr << "[macky_recomp] cannot write to " << work_dir << "\n";
        return 1;
    }
    struct Unit {
        fs::path src, obj;
        bool dirty = false;
        size_t bytes = 0;
    };
    std::vector<Unit> units;
    auto add_unit = [&](const std::string& name, const std::string& content) {
        Unit u{wd / (name + ".cpp"), wd / (name + ".o")};
        u.bytes = content.size();
        if (!WriteIfChanged(u.src, content, changed, [&] { std::error_code e; fs::remove(u.obj, e); })) return false;
        u.dirty = !fs::exists(u.obj, ec);
        units.push_back(u);
        return true;
    };
    for (size_t i = 0; i < mod.chunks.size(); ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "chunk_%04zu", i);
        if (!add_unit(name, mod.chunks[i])) return 1;
    }
    if (!add_unit("dispatch", mod.dispatch_source)) return 1;
    for (const auto& entry : fs::directory_iterator(wd, ec)) { // chunks left over from a bigger build
        const std::string n = entry.path().filename().string();
        if (n.rfind("chunk_", 0) != 0) continue;
        const fs::path stem = wd / entry.path().stem();
        bool live = false;
        for (const auto& u : units) live = live || (u.src.parent_path() / u.src.stem()) == stem;
        if (!live) fs::remove(entry.path(), ec);
    }

    const char* cxx_env = std::getenv("CXX");
    const std::string cxx = cxx_env && *cxx_env ? cxx_env : "clang++";
    const std::string cflags = flags + " -I" + Quote(work_dir);

    size_t dirty = 0;
    for (const auto& u : units) dirty += u.dirty;
    const unsigned workers = static_cast<unsigned>(std::min<size_t>(jobs, std::max<size_t>(dirty, 1)));
    std::cout << "  " << units.size() << " translation units (" << mod.chunks.size() << " chunks of <= " << chunk_funcs
              << " functions + dispatch), " << dirty << " to compile with " << workers << " jobs\n" << std::flush;

    // Biggest sources first (their compile time grows faster than their size): the long ones start right
    // away instead of running alone at the end.
    std::vector<size_t> order(units.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return units[a].bytes > units[b].bytes; });

    const auto t_cc = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> failed{false};
    std::mutex log_mu;
    const size_t reused = units.size() - dirty;
    report("compile", reused, units.size());  // what an earlier run finished counts: the bar goes on from there
    macky::JobGate::Options gate_options;
    gate_options.max_jobs = workers;
    macky::JobGate gate(gate_options);
    std::vector<std::thread> pool;
    for (unsigned w = 0; w < workers; ++w) {
        pool.emplace_back([&]() {
            for (size_t i; (i = next.fetch_add(1)) < units.size() && !failed.load();) {
                const Unit& u = units[order[i]];
                if (!u.dirty) continue;
                const fs::path log = fs::path(u.obj).replace_extension(".log");
                const fs::path tmp_obj = fs::path(u.obj).replace_extension(".o.tmp");
                const std::string cmd = cxx + " " + cflags + " -c " + Quote(u.src.string()) + " -o " +
                                        Quote(tmp_obj.string()) + " > " + Quote(log.string()) + " 2>&1";
                uint64_t peak = 0;
                const uint64_t reserved = gate.Enter(u.bytes);
                const int code = failed.load() ? -1 : RunShell(cmd, &peak);
                gate.Leave(reserved, u.bytes, peak);
                if (code != 0) {
                    if (failed.exchange(true)) continue;
                    std::string text;
                    ReadFile(log, text);
                    std::lock_guard<std::mutex> lock(log_mu);
                    std::cerr << "[macky_recomp] compile failed: " << u.src << "\n" << text.substr(0, 4000) << "\n";
                    continue;
                }
                std::error_code e;
                FlushFile(tmp_obj);
                fs::rename(tmp_obj, u.obj, e);
                fs::remove(log, e);
                const size_t n = done.fetch_add(1) + 1;
                std::lock_guard<std::mutex> lock(log_mu);
                std::cout << "\r  compiled " << n << "/" << dirty << std::flush;
                report("compile", reused + n, units.size());
            }
        });
    }
    for (auto& t : pool) t.join();
    if (dirty) std::cout << "\n";
    if (failed) return 1;
    if (gate.Waits()) std::cout << "  " << gate.Waits() << " jobs waited for memory, " << gate.Peak() << " at once at most\n";
    const double cc_s = Seconds(t_cc);

    // Link to a temporary name and rename: a half-written module is never loadable.
    const auto t_link = std::chrono::steady_clock::now();
    report("link", 0, 1);
    fs::path out_path(out);
    if (out_path.has_parent_path()) fs::create_directories(out_path.parent_path(), ec);
    const std::string tmp_out = out + ".tmp";
    std::string link = cxx + " -shared -fPIC -arch arm64" + std::string(no_unwind_table ? " -Wl,-no_compact_unwind" : "") + " -o " +
                       Quote(tmp_out);
    for (const auto& u : units) link += " " + Quote(u.obj.string());
    if (RunShell(link) != 0) {
        std::cerr << "[macky_recomp] link failed\n";
        return 1;
    }
    FlushFile(tmp_out);
    fs::rename(tmp_out, out, ec);
    if (ec) {
        std::cerr << "[macky_recomp] cannot move module to " << out << ": " << ec.message() << "\n";
        return 1;
    }
    const double link_s = Seconds(t_link);
    std::cout << "  compile " << cc_s << " s, link " << Seconds(t_link) << " s\n";
    report("link", 1, 1);
    return 0;
}

// PE32+ (x86-64): every .pdata function plus call targets, translated in one run (docs/x64-aot.md).
// --image-snapshot: the decrypted code is lifted (per-function hashes of those bytes) while the module keeps
// the file's image hash, so it loads for this exe and each function goes native once live memory matches.
// --explain: root and translation info for each VA, then exit without compiling.
int RunX64(const macky::Pe64Image& pe, const std::string& exe, const std::string& work_dir, const std::string& out, size_t max_funcs,
           size_t chunk_funcs, unsigned jobs, const std::function<void(const char*, size_t, size_t)>& report,
           std::chrono::steady_clock::time_point t_start, const std::string& image_snapshot, const std::vector<uint64_t>& explain_vas) {
    macky::X64LiftOptions opt;
    opt.max_functions = max_funcs;
    opt.functions_per_chunk = chunk_funcs;
    macky::Pe64Image decrypted;
    if (!image_snapshot.empty()) {
        macky::ImageSnapshot snap;
        std::string snap_err;
        decrypted = pe;
        if (!macky::ReadImageSnapshot(image_snapshot, &snap, &snap_err) || !macky::ApplyImageSnapshot(decrypted, snap, &snap_err)) {
            std::cerr << "[macky_recomp] --image-snapshot: " << snap_err << "\n";
            return 1;
        }
        size_t bytes = 0;
        for (const auto& r : snap.ranges) bytes += r.bytes.size();
        std::cout << "  --image-snapshot: " << snap.ranges.size() << " range(s), " << bytes
                  << " bytes of decrypted code laid over the file (module identity stays the file's)\n";
        opt.code_image = &decrypted;
    }
    if (!explain_vas.empty()) {
        std::cout << macky::X64Lifter::Explain(pe, opt, explain_vas) << std::flush;
        return 0;
    }
    if (out.empty()) {
        std::cerr << "[macky_recomp] --out is required (or --explain 0xVA)\n";
        return 1;
    }
    const auto t_lift = std::chrono::steady_clock::now();
    const macky::X64ModuleSources mod = macky::X64Lifter::LiftModule(pe, opt);
    if (!mod.success) {
        std::cerr << "[macky_recomp] x64 lift failed: " << mod.error << "\n";
        return 1;
    }
    const auto& st = mod.stats;
    auto pct = [](uint64_t a, uint64_t b) {
        char t[32];
        std::snprintf(t, sizeof(t), "%.1f %%", b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0);
        return std::string(t);
    };
    std::cout << "[macky_recomp] " << exe << " (PE32+, x86-64)\n"
              << "  .pdata: " << st.pdata_entries << " RUNTIME_FUNCTION | roots " << st.roots << " (" << st.roots_from_calls
              << " call targets without .pdata, " << st.roots_from_lea << " lea targets, " << st.roots_from_relocs
              << " DIR64 relocation targets)\n"
              << "  relocations: " << st.reloc_targets << " DIR64 targets in code, " << st.roots_from_relocs << " new roots, "
              << st.relocs_inside_pdata << " inside .pdata functions, " << st.relocs_not_code << " not code\n"
              << "  translated " << st.functions << " functions (" << st.pdata_translated << " from .pdata = "
              << pct(st.pdata_translated, st.pdata_entries) << " of .pdata), " << st.inner_entries << " jumped into by other chunks, " << st.too_big << " too big, " << st.empty
              << " not decodable at the entry, in " << Seconds(t_lift) << " s\n"
              << "  instructions " << st.instructions << ": native " << st.native << " (" << pct(st.native, st.instructions)
              << "), step hook " << st.stepped << " (" << pct(st.stepped, st.instructions) << "), exits " << st.exits << "\n"
              << "  decoded " << st.decoded_bytes / 1024 << " of " << st.code_bytes / 1024 << " KB of code ("
              << pct(st.decoded_bytes, st.code_bytes) << ") | native entries " << st.leaders << "\n";
    std::vector<std::pair<uint64_t, std::string>> ranked;
    for (const auto& [k, v] : st.stepped_opcodes) ranked.emplace_back(v, k);
    std::sort(ranked.rbegin(), ranked.rend());
    std::cout << "  top step-hook opcodes:";
    for (size_t i = 0; i < std::min<size_t>(14, ranked.size()); ++i) std::cout << " [" << ranked[i].second << "]x" << ranked[i].first;
    std::cout << "\n" << std::flush;
    report("analyze", 1, 1);
    if (const int rc = BuildModule(work_dir, out, mod.common_header, mod.chunks, mod.dispatch_source, chunk_funcs, jobs, report,
                                   /*no_unwind_table=*/true))
        return rc;
    std::error_code ec;
    const auto size = fs::file_size(out, ec);
    char h[40];
    std::snprintf(h, sizeof(h), "%016llx", static_cast<unsigned long long>(macky::X64Lifter::ImageCodeHash(pe)));
    std::cout << "  total " << Seconds(t_start) << " s\n  module " << out << ": " << (size / 1024) << " KB, " << st.leaders
              << " native entries, ABI " << Hex(macky::X64Lifter::ModuleAbiVersion()) << ", image hash " << h << "\n";
    return 0;
}

int main(int argc, char** argv) {
    std::string exe, coverage_dir, out, work_dir, image_snapshot, dll_cache;
    uint64_t image_base = 0; // --image-base: a PE32+ relocated there first
    std::string complement_of;
    std::vector<std::string> extra_sections;
    std::vector<uint64_t> explain_vas; // 64-bit: PE32+ code lives at 0x14xxxxxxx
    bool static_mode = false; // --static, or no --coverage: discover every function of .text
    bool progress = false; // --progress: "MACKY_PROGRESS <analyze|compile|link> <done> <total>" lines for macky/prepare.hpp
    size_t max_funcs = 0, chunk_funcs = 250;
    unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&](std::string& dst) {
            if (i + 1 >= argc) return false;
            dst = argv[++i];
            return true;
        };
        std::string v;
        if (a == "--coverage") { if (!value(coverage_dir)) return Usage(), 1; }
        else if (a == "--out") { if (!value(out)) return Usage(), 1; }
        else if (a == "--work-dir") { if (!value(work_dir)) return Usage(), 1; }
        else if (a == "--image-snapshot") { if (!value(image_snapshot)) return Usage(), 1; }
        else if (a == "--dll-cache") { if (!value(dll_cache)) return Usage(), 1; }
        else if (a == "--image-base") { if (!value(v)) return Usage(), 1; image_base = std::strtoull(v.c_str(), nullptr, 0); }
        else if (a == "--complement-of") { if (!value(complement_of)) return Usage(), 1; }
        else if (a == "--progress") progress = true;
        else if (a == "--static") static_mode = true;
        else if (a == "--lift-section") { if (!value(v)) return Usage(), 1; extra_sections.push_back(v); }
        else if (a == "--explain") { if (!value(v)) return Usage(), 1; {
            char* end = nullptr;
            const uint64_t va = std::strtoull(v.c_str(), &end, 0);
            if (!end || *end || v.empty()) { std::cerr << "[macky_recomp] --explain: not an address: " << v << "\n"; return 1; }
            explain_vas.push_back(va);
        } }
        else if (a == "--max-funcs") { if (!value(v)) return Usage(), 1; max_funcs = std::strtoull(v.c_str(), nullptr, 10); }
        else if (a == "--jobs") { if (!value(v)) return Usage(), 1; jobs = std::max(1u, static_cast<unsigned>(std::strtoul(v.c_str(), nullptr, 10))); }
        else if (a == "--chunk-funcs") { if (!value(v)) return Usage(), 1; chunk_funcs = std::max<size_t>(1, std::strtoull(v.c_str(), nullptr, 10)); }
        else if (!a.empty() && a[0] != '-' && exe.empty()) exe = a;
        else { Usage(); return 1; }
    }
    if (!dll_cache.empty() && !exe.empty()) { // a game DLL: its place in the cache and its base come from its hash
        const std::string sha = macky::prepare::Sha256FileHex(exe);
        if (out.empty()) out = macky::X64GuestDllModulePath(dll_cache, exe, sha);
        if (!image_base) image_base = macky::X64GuestDllModuleBase(sha);
    }
    if (exe.empty() || (out.empty() && explain_vas.empty())) {
        Usage();
        return 1;
    }
    if (coverage_dir.empty()) static_mode = true;
    const bool out_given = !out.empty();
    if (work_dir.empty() && out_given) work_dir = out + ".work";
    if (work_dir.empty()) work_dir = "macky_recomp.work"; // explaining only: nothing is written
    if (out.empty()) out = work_dir + "/unused.dylib";
    const auto t_start = std::chrono::steady_clock::now();
    auto report = [&](const char* stage, size_t done, size_t total) {
        // On a line of its own: the "\r  compiled n/N" counter leaves its line open, and the reader matches from the start.
        if (progress) std::cout << "\nMACKY_PROGRESS " << stage << " " << done << " " << total << "\n" << std::flush;
    };
    if (progress) EndWithParent();
    report("analyze", 0, 1);

    {
        macky::Pe64Image pe64;
        if (pe64.LoadFromFile(exe)) {
            if (image_base && !pe64.Rebase(image_base)) {
                std::cerr << "[macky_recomp] --image-base: " << pe64.Error() << "\n";
                return 1;
            }
            if (static_mode && !coverage_dir.empty()) std::cerr << "[macky_recomp] PE32+: --coverage is ignored (.pdata names every function)\n";
            return RunX64(pe64, exe, work_dir, out_given ? out : std::string(), max_funcs, chunk_funcs, jobs, report, t_start, image_snapshot, explain_vas);
        }
    }
    macky::PeImage pe;
    if (!pe.LoadFromFile(exe)) {
        std::cerr << "[macky_recomp] cannot load PE32: " << exe << "\n";
        return 1;
    }
    if (!image_snapshot.empty()) {
        // Code a protection decrypts in memory (SteamStub): lift it as it runs (macky/image_snapshot.hpp).
        macky::ImageSnapshot snap;
        std::string snap_err;
        if (!macky::ReadImageSnapshot(image_snapshot, &snap, &snap_err) || !macky::ApplyImageSnapshot(pe, snap, &snap_err)) {
            std::cerr << "[macky_recomp] --image-snapshot: " << snap_err << "\n";
            return 1;
        }
        std::cout << "  --image-snapshot: " << snap.ranges.size() << " range(s) of decrypted code laid over the file\n";
    }
    const macky::PeSection* text = pe.FindSectionByName(".text");
    if (!text || text->raw_size == 0) {
        std::cerr << "[macky_recomp] no .text section in " << exe << "\n";
        return 1;
    }
    const uint32_t text_begin = pe.ImageBase() + text->virtual_address;
    const uint32_t text_end = text_begin + text->raw_size; // lifted bytes come from the file
    macky::CoverageMap coverage;
    std::string err;
    const bool have_coverage = !coverage_dir.empty();
    if (have_coverage && !coverage.LoadFromDirectory(coverage_dir, pe, &err)) {
        std::cerr << "[macky_recomp] coverage: " << err << "\n";
        return 1;
    }

    // Roots: functions the game entered that start in .text (sorted by VA), or, in static mode,
    // every function the static discovery found (joined with those).
    std::vector<uint32_t> roots;
    size_t called_total = 0;
    for (uint32_t f : coverage.CalledFunctions()) {
        ++called_total;
        if (f >= text_begin && f < text_end && coverage.IsExecuted(f)) roots.push_back(f);
    }
    const size_t covered_in_text = roots.size();

    // Extra sections (--lift-section): lifted, and verified on every entry.
    std::vector<std::pair<uint32_t, uint32_t>> extra_ranges;
    for (const std::string& name : extra_sections) {
        const macky::PeSection* sec = pe.FindSectionByName(name);
        if (!sec || sec->raw_size == 0 || !(sec->characteristics & 0x20000020u)) {
            std::cerr << "[macky_recomp] --lift-section " << name << ": no executable section with file data\n";
            return 1;
        }
        const uint32_t b = pe.ImageBase() + sec->virtual_address;
        extra_ranges.push_back({b, b + std::min(sec->raw_size, sec->virtual_size ? sec->virtual_size : sec->raw_size)});
    }
    std::set<uint32_t> static_extra; // functions the static discovery found in them
    if (static_mode) {
        const auto t_disc = std::chrono::steady_clock::now();
        macky::StaticDiscoveryOptions dopt;
        dopt.code_ranges = {{text_begin, text_end}};
        dopt.coverage = have_coverage ? &coverage : nullptr;
        dopt.extra_ranges = extra_ranges; // entered only from known code: calls, jumps, `jmp [slot]`
        const macky::StaticDiscoveryResult disc = macky::DiscoverFunctions(pe, dopt);
        if (!disc.success) {
            std::cerr << "[macky_recomp] static discovery: " << disc.error << "\n";
            return 1;
        }
        roots = disc.Roots();
        for (uint32_t f : roots) {
            if (f < text_begin || f >= text_end) static_extra.insert(f);
        }
        std::cout << "  static discovery in " << Seconds(t_disc) << " s: " << disc.functions.size() << " functions (";
        for (size_t i = 0; i < disc.by_source.size(); ++i) {
            std::cout << (i ? ", " : "") << macky::FunctionSourceName(static_cast<macky::FunctionSource>(i)) << " " << disc.by_source[i];
        }
        char pct[32];
        std::snprintf(pct, sizeof(pct), "%.1f", disc.code_bytes ? 100.0 * disc.decoded_bytes / disc.code_bytes : 0.0);
        std::cout << ")\n  candidates " << disc.candidates_tried << " tried, " << disc.candidates_rejected << " rejected | switch tables "
                  << disc.switch_tables << " (" << disc.switch_cases << " cases) | decoded " << disc.instructions << " instructions, "
                  << disc.decoded_bytes / 1024 << " of " << disc.code_bytes / 1024 << " KB of .text (" << pct << " %)\n";
        if (have_coverage) {
            std::cout << "  coverage join: " << disc.coverage_functions << " coverage functions in .text, " << disc.coverage_missed
                      << " missed by the static pass";
            for (size_t i = 0; i < disc.coverage_missed_sample.size() && i < 8; ++i) std::cout << (i ? " " : " (e.g. ") << Hex(disc.coverage_missed_sample[i]);
            std::cout << (disc.coverage_missed_sample.empty() ? "" : ")") << "\n";
        }
    }
    std::vector<uint32_t> base_entries;
    if (!complement_of.empty()) {
        std::string why;
        if (!ReadBaseEntries(complement_of, macky::X86StaticLifter::ImageCodeHash(pe), &base_entries, &why)) {
            std::cerr << "[macky_recomp] --complement-of " << complement_of << ": " << why << "\n";
            return 1;
        }
        const size_t before = roots.size();
        const auto in_base = [&](uint32_t va) { return std::binary_search(base_entries.begin(), base_entries.end(), va); };
        roots.erase(std::remove_if(roots.begin(), roots.end(), in_base), roots.end());
        std::cout << "  complement: the base module has " << base_entries.size() << " functions; " << before - roots.size()
                  << " roots are already there, " << roots.size() << " are not\n";
    }
    if (max_funcs > 0 && roots.size() > max_funcs) roots.resize(max_funcs);

    // Roots in the extra sections: functions entered by call, icall or ijmp (coverage), and in static
    // mode those the discovery reached from .text (already in roots).
    size_t extra_roots = 0;
    for (size_t si = 0; si < extra_sections.size(); ++si) {
        const std::string& name = extra_sections[si];
        const uint32_t b = extra_ranges[si].first, e = extra_ranges[si].second;
        // Only entries with a return address on top of the stack: CALL targets, and indirect-jump
        // targets reached from outside the section (.text thunks `jmp [ptr]`). Jumps inside it
        // chain SecuROM's VM handlers, which are not functions.
        std::set<uint32_t> entered;
        for (const auto& edge : coverage.Edges()) {
            const bool from_outside = edge.from_va < b || edge.from_va >= e;
            if (edge.kind == macky::CoverageEdgeKind::Call || edge.kind == macky::CoverageEdgeKind::IndirectCall ||
                (edge.kind == macky::CoverageEdgeKind::IndirectJump && from_outside)) {
                if (edge.to_va >= b && edge.to_va < e && coverage.IsExecuted(edge.to_va)) entered.insert(edge.to_va);
            }
        }
        roots.insert(roots.end(), entered.begin(), entered.end());
        size_t found_static = 0, both = 0;
        std::set<uint32_t> all(entered.begin(), entered.end());
        for (uint32_t f : static_extra) {
            if (f < b || f >= e) continue;
            ++found_static;
            both += entered.count(f);
            all.insert(f);
        }
        extra_roots += all.size();
        std::cout << "  --lift-section " << name << " " << Hex(b) << ".." << Hex(e) << ": " << all.size() << " roots";
        if (static_mode) {
            std::cout << " (static " << found_static;
            if (have_coverage) {
                std::cout << ", coverage " << entered.size() << ", static found " << both << " of the coverage's";
                size_t shown = 0;
                for (uint32_t f : entered) {
                    if (static_extra.count(f) || shown == 8) continue;
                    std::cout << (shown++ ? " " : "; missed e.g. ") << Hex(f);
                }
            }
            std::cout << ")";
        }
        std::cout << "\n";
    }
    if (roots.empty()) {
        std::cerr << "[macky_recomp] no covered function starts in .text (" << Hex(text_begin) << ".." << Hex(text_end) << ")\n";
        return 1;
    }
    std::cout << "[macky_recomp] " << exe << (static_mode ? (have_coverage ? " (static + coverage)" : " (static)") : "") << "\n"
              << "  .text " << Hex(text_begin) << ".." << Hex(text_end);
    if (have_coverage) {
        std::cout << " | coverage: " << called_total << " called functions (" << coverage.SkippedEdgeLines()
                  << " impossible edges dropped), " << covered_in_text << " in .text";
    }
    std::cout << ", lifting " << roots.size() << " roots\n";

    // Static + coverage: lift every reachable byte (exec.bin would stub what the game never ran);
    // the edges still name indirect targets. After the --lift-section roots, which need exec.bin.
    if (static_mode && have_coverage) coverage.ClearExecBits();
    macky::LiftOptions opts;
    opts.coverage = have_coverage ? &coverage : nullptr;
    opts.seed_from_coverage = false; // roots chosen above
    opts.native_import_bindings = false;
    opts.lift_ranges = {{text_begin, text_end}};
    opts.lift_ranges.insert(opts.lift_ranges.end(), extra_ranges.begin(), extra_ranges.end());
    opts.verify_ranges = extra_ranges;
    opts.base_entries = base_entries;
    macky::X86StaticLifter lifter;
    const auto t_lift = std::chrono::steady_clock::now();
    macky::LiftedModuleSources mod = lifter.LiftModule(pe, roots, opts, chunk_funcs);
    if (!mod.success) {
        std::cerr << "[macky_recomp] lift failed: " << mod.error << "\n";
        return 1;
    }
    const double lift_s = Seconds(t_lift);
    report("analyze", 1, 1);

    size_t fully_native = 0, partial = 0, interp_only = 0;
    std::map<macky::X86FallbackReason, size_t> stubs;
    for (const auto& [va, fn] : mod.cfg.functions) {
        for (const auto& [bva, b] : fn.blocks) {
            if (b.end == macky::X86BlockEnd::Fallback) ++stubs[b.fallback_reason];
        }
        const auto entry = fn.blocks.find(va);
        if (entry == fn.blocks.end() || entry->second.end == macky::X86BlockEnd::Fallback) ++interp_only;
        else if (fn.fallback_blocks == 0) ++fully_native;
        else ++partial;
    }
    // Native share of .text: bytes inside lifted (non-stub) blocks, each byte counted once.
    {
        std::vector<uint8_t> native(text_end - text_begin, 0);
        for (const auto& [va, fn] : mod.cfg.functions) {
            for (const auto& [bva, b] : fn.blocks) {
                if (b.end == macky::X86BlockEnd::Fallback) continue;
                for (uint32_t a = std::max(b.start_va, text_begin); a < std::min(b.end_va, text_end); ++a) native[a - text_begin] = 1;
            }
        }
        size_t n = 0;
        for (uint8_t v : native) n += v;
        char pct[32];
        std::snprintf(pct, sizeof(pct), "%.1f", native.empty() ? 0.0 : 100.0 * n / native.size());
        std::cout << "  native code: " << n / 1024 << " of " << native.size() / 1024 << " KB of .text (" << pct << " %)\n";
    }
    std::cout << "  lifted in " << lift_s << " s: " << mod.cfg.functions.size() << " functions ("
              << fully_native << " fully native, " << partial << " native + interpreter stubs, " << interp_only
              << " interpreter only), " << mod.stats.instructions_lifted << " instructions, "
              << mod.stats.basic_blocks_discovered << " blocks\n"
              << "  interpreter stubs: uncovered " << stubs[macky::X86FallbackReason::Uncovered] << ", unsupported "
              << stubs[macky::X86FallbackReason::Unsupported] << ", interpreter-only "
              << stubs[macky::X86FallbackReason::InterpreterOnly] << ", outside .text "
              << stubs[macky::X86FallbackReason::OutsideImage] << " | imports via s.import_call: "
              << mod.stats.wrapped_calls_resolved << " | indirect dispatch sites: " << mod.stats.indirect_dispatch_sites << "\n"
              << "  push/ret + push/jmp transfers: " << mod.stats.push_transfers << " | call-like RETs: "
              << mod.stats.call_like_returns << " | loop preemption points: " << mod.stats.preempt_points
              << " | verified functions: " << mod.stats.verified_functions
              << " (" << extra_roots << " roots outside .text)\n";
    if (!mod.stats.unsupported_opcodes.empty()) {
        std::vector<std::pair<uint32_t, std::string>> ranked;
        for (const auto& [op, n] : mod.stats.unsupported_opcodes) ranked.emplace_back(n, op);
        std::sort(ranked.rbegin(), ranked.rend());
        std::cout << "  top unsupported opcodes:";
        for (size_t i = 0; i < std::min<size_t>(8, ranked.size()); ++i) std::cout << " [" << ranked[i].second << "]x" << ranked[i].first;
        std::cout << "\n";
    }

    if (!explain_vas.empty()) {
        static const char* kEnd[] = {"fallthrough", "jmp", "jcc", "indirect-jmp", "ret", "import-jmp", "tail-call", "STUB"};
        static const char* kWhy[] = {"", "uncovered", "unsupported", "outside", "interpreter-only"};
        for (uint64_t va64 : explain_vas) {
            if (va64 > 0xFFFFFFFFull) {
                std::cout << "[explain] 0x" << std::hex << va64 << std::dec << ": not a 32-bit address\n";
                continue;
            }
            const uint32_t va = static_cast<uint32_t>(va64);
            std::cout << "[explain] " << Hex(va) << " covered=" << coverage.IsExecuted(va) << "\n";
            bool found = false;
            for (const auto& [fva, fn] : mod.cfg.functions) {
                for (const auto& [bva, b] : fn.blocks) {
                    const bool stub = b.end == macky::X86BlockEnd::Fallback;
                    if (va < b.start_va || (va >= b.end_va && !(stub && va == b.start_va))) continue;
                    found = true;
                    std::cout << "  in function " << Hex(fva) << " block " << Hex(b.start_va) << ".." << Hex(b.end_va) << " "
                              << kEnd[static_cast<int>(b.end)] << (stub ? std::string(" (") + kWhy[static_cast<int>(b.fallback_reason)] + ")" : "")
                              << " | fn blocks " << fn.blocks.size() << ", stubs " << fn.fallback_blocks << "\n";
                }
            }
            if (!found) std::cout << "  in no lifted block\n";
            if (mod.cfg.functions.count(va)) std::cout << "  is a function entry\n";
        }
        return 0;
    }

    if (const int rc = BuildModule(work_dir, out, mod.common_header, mod.chunks, mod.dispatch_source, chunk_funcs, jobs, report)) return rc;
    std::error_code ec;
    const auto size = fs::file_size(out, ec);
    std::cout << "  total " << Seconds(t_start) << " s\n"
              << "  module " << out << ": " << (size / 1024) << " KB, " << mod.entries.size()
              << " native entries, ABI " << Hex(macky::X86StaticLifter::ModuleAbiVersion()) << ", image hash "
              << Hex(macky::X86StaticLifter::ImageCodeHash(pe)) << "\n";
    return 0;
}
