// "Preparing the game": see macky/prepare.hpp.
#include "macky/prepare.hpp"

#include "macky/pe_loader.hpp"
#include "macky/seed_update.hpp"
#include "macky/x86_lifter.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>

extern char** environ;

namespace fs = std::filesystem;

namespace macky::prepare {

namespace {

bool ReadAll(const fs::path& p, std::string* out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

bool WriteAtomic(const fs::path& p, const std::string& data) {
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << data;
        f.flush();
        if (!f) return false;
    }
    fs::rename(tmp, p, ec);
    return !ec;
}

std::string Hex(const unsigned char* d, size_t n) {
    std::string s;
    char b[3];
    for (size_t i = 0; i < n; ++i) { std::snprintf(b, sizeof(b), "%02x", d[i]); s += b; }
    return s;
}

}  // namespace

// ---- hashing ----
std::string Sha256Hex(const std::string& data) {
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.data(), static_cast<CC_LONG>(data.size()), d);
    return Hex(d, sizeof(d));
}

std::string Sha256FileHex(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "";
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize n = in.gcount();
        if (n > 0) CC_SHA256_Update(&ctx, buf.data(), static_cast<CC_LONG>(n));
    }
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(d, &ctx);
    return Hex(d, sizeof(d));
}

// ---- coverage ----
std::string BundleCoverageDir(const std::string& root, const std::string& sha) {
    if (root.empty() || sha.empty()) return "";
    const fs::path d = fs::path(root) / sha;
    std::error_code ec;
    return fs::exists(d / "exec.bin", ec) ? d.string() : "";
}

std::string CoverageFingerprint(const std::string& dir) {
    std::string bits, edges;
    if (!ReadAll(fs::path(dir) / "exec.bin", &bits)) return "";
    ReadAll(fs::path(dir) / "edges.txt", &edges);
    return Sha256Hex(Sha256Hex(bits) + Sha256Hex(edges));
}

MergedCoverage MergeCoverage(const std::vector<std::string>& dirs, const std::string& out_dir) {
    MergedCoverage r;
    r.dir = out_dir;
    std::string merged;
    std::vector<std::string> edge_lines;
    std::set<std::string> seen;
    for (const auto& d : dirs) {
        if (d.empty()) continue;
        std::string bits;
        if (!ReadAll(fs::path(d) / "exec.bin", &bits) || bits.empty()) continue;
        if (merged.empty()) merged = bits;
        else if (bits.size() != merged.size()) continue;  // another image size: not this exe's map
        else for (size_t i = 0; i < bits.size(); ++i) merged[i] = static_cast<char>(merged[i] | bits[i]);
        ++r.sources_used;
        std::ifstream ef(fs::path(d) / "edges.txt");
        std::string line;
        while (std::getline(ef, line)) {
            if (line.empty()) continue;
            if (line[0] == '#' || seen.insert(line).second) edge_lines.push_back(line);
        }
    }
    if (merged.empty()) { r.error = "no coverage (exec.bin) to merge"; return r; }
    for (unsigned char c : merged) r.instructions += static_cast<uint64_t>(__builtin_popcount(c));
    std::string edges;
    for (const auto& l : edge_lines) edges += l + "\n";
    if (!WriteAtomic(fs::path(out_dir) / "exec.bin", merged) || !WriteAtomic(fs::path(out_dir) / "edges.txt", edges)) {
        r.error = "cannot write " + out_dir;
        return r;
    }
    r.ok = true;
    return r;
}

// ---- meta ----
std::string MetaPath(const std::string& module_path) { return module_path + ".meta"; }

bool ReadMeta(const std::string& path, ModuleMeta* out) {
    std::ifstream f(path);
    if (!f) return false;
    ModuleMeta m;
    bool any = false;
    std::string line;
    while (std::getline(f, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "exe_sha256") { m.exe_sha256 = v; any = true; }
        else if (k == "bundle_coverage") m.bundle_coverage = v;
        else if (k == "abi") m.abi = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 16));
        else if (k == "instructions") m.instructions = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "built_unix") m.built_unix = std::strtoull(v.c_str(), nullptr, 10);
    }
    if (!any) return false;
    *out = m;
    return true;
}

bool WriteMeta(const std::string& path, const ModuleMeta& m) {
    char abi[16];
    std::snprintf(abi, sizeof(abi), "%08x", m.abi);
    std::ostringstream s;
    s << "exe_sha256=" << m.exe_sha256 << "\nbundle_coverage=" << m.bundle_coverage << "\nabi=" << abi
      << "\ninstructions=" << m.instructions << "\nbuilt_unix=" << m.built_unix << "\n";
    return WriteAtomic(path, s.str());
}

ModuleProbe ProbeModule(const std::string& path) {
    ModuleProbe p;
    void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) { const char* e = dlerror(); p.error = e ? e : "dlopen failed"; return p; }
    auto abi = reinterpret_cast<uint32_t (*)()>(dlsym(h, "macky_module_abi_version"));
    auto hash = reinterpret_cast<uint32_t (*)()>(dlsym(h, "macky_module_image_hash"));
    if (!abi || !hash) p.error = "missing macky_module_* exports";
    else { p.ok = true; p.abi = abi(); p.image_hash = hash(); }
    dlclose(h);
    return p;
}

// ---- decision ----
const char* ReasonName(Reason r) {
    switch (r) {
        case Reason::UpToDate: return "up-to-date";
        case Reason::AdoptedLegacy: return "adopted-legacy";
        case Reason::NoModule: return "no-module";
        case Reason::ExeChanged: return "exe-changed";
        case Reason::AbiChanged: return "abi-changed";
        case Reason::CoverageChanged: return "coverage-changed";
        case Reason::SeedFlag: return "seed-flag";
        case Reason::NoCoverage: return "no-coverage";
        case Reason::UnreadableModule: return "unreadable-module";
    }
    return "?";
}

Decision Decide(const DecisionInput& in) {
    Decision d;
    auto unusable = [&](Reason r) {
        d.reason = in.has_coverage ? r : Reason::NoCoverage;
        d.recompile = in.has_coverage;
        d.module_usable = false;
        return d;
    };
    if (!in.module_exists) return unusable(Reason::NoModule);
    if (in.meta_present) {
        if (in.meta.exe_sha256 != in.exe_sha256) return unusable(Reason::ExeChanged);
        if (in.meta.abi != in.abi) return unusable(Reason::AbiChanged);
        d.module_usable = true;
        if (in.seed_flag) { d.reason = Reason::SeedFlag; d.recompile = in.has_coverage; }
        else if (in.meta.bundle_coverage != in.bundle_coverage) { d.reason = Reason::CoverageChanged; d.recompile = in.has_coverage; }
        else d.reason = Reason::UpToDate;
        return d;
    }
    // Built by hand: trust it only if it says it matches this runtime and exe.
    if (!in.probe.ok) return unusable(Reason::UnreadableModule);
    if (in.probe.abi != in.abi) return unusable(Reason::AbiChanged);
    if (in.probe.image_hash != in.image_hash) return unusable(Reason::ExeChanged);
    d.module_usable = true;
    if (in.seed_flag) { d.reason = Reason::SeedFlag; d.recompile = in.has_coverage; }
    else d.reason = Reason::AdoptedLegacy;
    return d;
}

// ---- toolchain ----
ToolchainInfo DetectToolchain(const ToolchainProbe* probe) {
    ToolchainInfo t;
    std::string dir;
    bool ok;
    if (probe && probe->developer_dir) ok = probe->developer_dir(&dir);
    else {
        ok = false;
        // `xcode-select -p` exits 0 only when a developer dir is selected and exists. Never run clang++
        // from /usr/bin to test: without the tools that shim opens Apple's installer.
        if (FILE* p = ::popen("/usr/bin/xcode-select -p 2>/dev/null", "r")) {
            char buf[1024] = {0};
            if (std::fgets(buf, sizeof(buf), p)) dir = buf;
            ok = ::pclose(p) == 0;
            while (!dir.empty() && (dir.back() == '\n' || dir.back() == '\r')) dir.pop_back();
        }
    }
    auto exists = [&](const std::string& path) {
        if (probe && probe->exists) return probe->exists(path);
        std::error_code ec;
        return fs::exists(path, ec);
    };
    // Command Line Tools: <dir>/usr/bin/clang++ + <dir>/SDKs. Full Xcode: the compiler is in its default toolchain
    // and the SDK in Platforms/MacOSX.platform. When the selected folder has neither (or none is selected), the
    // Command Line Tools in their usual place still work.
    constexpr const char* kCommandLineTools = "/Library/Developer/CommandLineTools";
    auto layout = [&](const std::string& d, std::string* why) {
        if (exists(d + "/usr/bin/clang++")) {
            if (exists(d + "/SDKs/MacOSX.sdk")) {
                t.developer_dir = d; t.cxx = d + "/usr/bin/clang++"; t.sdkroot = d + "/SDKs/MacOSX.sdk";
                return true;
            }
            *why = "no macOS SDK in " + d;
            return false;
        }
        const std::string xc = d + "/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++";
        if (exists(xc)) {
            const std::string sdk = d + "/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk";
            if (exists(sdk)) {
                t.developer_dir = d; t.cxx = xc; t.sdkroot = sdk;
                return true;
            }
            *why = "no macOS SDK in " + d;
            return false;
        }
        *why = "clang++ not found in " + d;
        return false;
    };
    std::string why;
    if (!ok || dir.empty()) why = "no developer directory selected (xcode-select -p)";
    else if (layout(dir, &why)) { t.available = true; return t; }
    std::string why_clt;
    if (dir != kCommandLineTools && layout(kCommandLineTools, &why_clt)) { t.available = true; return t; }
    t.why_not = why;
    return t;
}

bool RequestToolchainInstall() {
    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        const int null = ::open("/dev/null", O_RDWR);
        if (null >= 0) { ::dup2(null, 1); ::dup2(null, 2); }
        ::execl("/usr/bin/xcode-select", "xcode-select", "--install", static_cast<char*>(nullptr));
        ::_exit(127);
    }
    return true;  // Apple's installer asks the user; the exit code (1 = already installed/running) is not an error here
}

// ---- progress ----
bool ParseProgressLine(const std::string& line, Stage* stage, uint32_t* done, uint32_t* total) {
    char kind[16] = {0};
    unsigned d = 0, t = 0;
    if (std::sscanf(line.c_str(), "MACKY_PROGRESS %15s %u %u", kind, &d, &t) != 3) return false;
    const std::string k = kind;
    if (k == "analyze") *stage = Stage::Analyzing;
    else if (k == "compile") *stage = Stage::Compiling;
    else if (k == "link") *stage = Stage::Linking;
    else return false;
    *done = d;
    *total = t;
    return true;
}

float ProgressFraction(Stage stage, uint32_t done, uint32_t total) {
    const float f = total ? std::min(1.0f, static_cast<float>(done) / static_cast<float>(total)) : 0.0f;
    switch (stage) {
        case Stage::Idle: return 0.0f;
        case Stage::Analyzing: return 0.08f * f;
        case Stage::Compiling: return 0.08f + 0.87f * f;
        case Stage::Linking: return 0.95f + 0.05f * f;
        case Stage::Done: return 1.0f;
    }
    return 0.0f;
}

// ---- job ----
struct RecompJob::Impl {
    pid_t pid = -1;
    int fd = -1;
    std::thread reader;
    mutable std::mutex mu;
    Progress prog;
    std::chrono::steady_clock::time_point t0;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> running{false};
};

RecompJob::RecompJob() = default;
RecompJob::~RecompJob() { Cancel(); }

bool RecompJob::Start(const JobSpec& s, ProgressFn on_progress, std::function<void(bool)> on_exit) {
    if (impl_ && impl_->running.load()) return false;
    impl_ = std::make_unique<Impl>();
    Impl* im = impl_.get();
    std::vector<std::string> args = {s.helper, s.exe, "--out", s.out, "--work-dir", s.work_dir, "--progress"};
    if (!s.coverage_dir.empty()) args.insert(args.end(), {"--coverage", s.coverage_dir}); // without it: static
    const unsigned jobs = s.jobs ? s.jobs : std::max(1u, std::thread::hardware_concurrency());
    args.push_back("--jobs");
    args.push_back(std::to_string(jobs));
    for (const auto& a : s.extra_args) args.push_back(a);
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    std::error_code ec;
    fs::create_directories(s.work_dir, ec);
    int pipefd[2];
    if (::pipe(pipefd) != 0) return false;
    const std::string cxx = s.cxx;
    const std::string sdkroot = s.sdkroot;
    const int nice = s.nice;
    const pid_t pid = ::fork();
    if (pid < 0) { ::close(pipefd[0]); ::close(pipefd[1]); return false; }
    if (pid == 0) {  // child: async-signal-safe calls only
        ::setpgid(0, 0);
        ::setpriority(PRIO_PROCESS, 0, nice);
        ::dup2(pipefd[1], 1);
        ::dup2(pipefd[1], 2);
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        if (!cxx.empty()) ::setenv("CXX", cxx.c_str(), 1);
        if (!sdkroot.empty()) ::setenv("SDKROOT", sdkroot.c_str(), 1);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    ::close(pipefd[1]);
    im->pid = pid;
    im->fd = pipefd[0];
    im->t0 = std::chrono::steady_clock::now();
    im->prog.stage = Stage::Analyzing;
    im->running = true;
    im->reader = std::thread([im, on_progress, on_exit]() {
        std::string buf, tail;
        double compile_start_s = -1.0, compile_start_fraction = 0.0;  // a build that goes on does not start from zero
        char chunk[4096];
        auto publish = [&](const std::string& line) {
            Stage st;
            uint32_t d, t;
            if (!ParseProgressLine(line, &st, &d, &t)) {
                if (!line.empty()) { tail += line + "\n"; if (tail.size() > 2000) tail.erase(0, tail.size() - 2000); }
                return;
            }
            Progress p;
            {
                std::lock_guard<std::mutex> lock(im->mu);
                im->prog.stage = st;
                im->prog.done = d;
                im->prog.total = t;
                im->prog.fraction = ProgressFraction(st, d, t);
                im->prog.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - im->t0).count();
                if (st == Stage::Compiling && compile_start_s < 0) compile_start_s = im->prog.elapsed_s, compile_start_fraction = im->prog.fraction;
                const double built = compile_start_s < 0 ? 0.0 : im->prog.fraction - compile_start_fraction;
                im->prog.eta_s = built > 0.04 ? (im->prog.elapsed_s - compile_start_s) * (1.0 - im->prog.fraction) / built : -1.0;
                p = im->prog;
            }
            if (on_progress) on_progress(p);
        };
        for (ssize_t n; (n = ::read(im->fd, chunk, sizeof(chunk))) > 0;) {
            buf.append(chunk, static_cast<size_t>(n));
            size_t nl;
            while ((nl = buf.find_first_of("\r\n")) != std::string::npos) {
                publish(buf.substr(0, nl));
                buf.erase(0, nl + 1);
            }
        }
        if (!buf.empty()) publish(buf);
        int status = 0;
        ::waitpid(im->pid, &status, 0);
        const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && !im->cancelled.load();
        if (on_exit) on_exit(ok);
        Progress p;
        {
            std::lock_guard<std::mutex> lock(im->mu);
            im->prog.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - im->t0).count();
            im->prog.finished = true;
            im->prog.success = ok;
            if (ok) { im->prog.stage = Stage::Done; im->prog.fraction = 1.0f; im->prog.eta_s = 0; }
            else im->prog.error = im->cancelled.load() ? "cancelled"
                                  : WIFEXITED(status) ? "macky_recomp exited with code " + std::to_string(WEXITSTATUS(status)) + (tail.empty() ? "" : ": " + tail)
                                                      : "macky_recomp was killed";
            p = im->prog;
        }
        im->running = false;
        if (on_progress) on_progress(p);
    });
    return true;
}

Progress RecompJob::Poll() const {
    if (!impl_) return Progress{};
    std::lock_guard<std::mutex> lock(impl_->mu);
    Progress p = impl_->prog;
    if (!p.finished) p.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - impl_->t0).count();
    return p;
}

bool RecompJob::Running() const { return impl_ && impl_->running.load(); }

void RecompJob::Wait() {
    if (impl_ && impl_->reader.joinable()) impl_->reader.join();
}

void RecompJob::Cancel() {
    if (!impl_) return;
    if (impl_->running.load()) {
        impl_->cancelled = true;
        ::killpg(impl_->pid, SIGTERM);
    }
    Wait();
    if (impl_->fd >= 0) { ::close(impl_->fd); impl_->fd = -1; }
}

// ---- a module the guest maps in memory ----
std::string TranslateMemoryModule(const MemoryModuleBuild& b, const std::vector<uint8_t>& pe_file, uint32_t code_hash) {
    char key[32];
    std::snprintf(key, sizeof(key), "mem-%08x-%08x", code_hash, X86StaticLifter::ModuleAbiVersion());
    const fs::path dir = fs::path(b.state_dir) / "decrypted";
    const fs::path out = dir / (std::string(key) + ".dylib");
    std::error_code ec;
    if (fs::exists(out, ec)) {
        const ModuleProbe probe = ProbeModule(out.string());
        if (probe.ok && probe.image_hash == code_hash && probe.abi == X86StaticLifter::ModuleAbiVersion()) return out.string();
        fs::remove(out, ec);
    }
    auto fail = [&](const std::string& why) {
        std::fprintf(stderr, "[prepare] protection module not translated, it runs in the interpreter: %s\n", why.c_str());
        return std::string();
    };
    if (b.helper_path.empty() || !fs::exists(b.helper_path, ec)) return fail("no macky_recomp");
    const ToolchainInfo tools = b.detect_toolchain ? b.detect_toolchain() : DetectToolchain();
    if (!tools.available) return fail(tools.why_not.empty() ? "no Command Line Tools" : tools.why_not);
    fs::create_directories(dir, ec);
    ::chmod(dir.c_str(), 0700);
    // The decrypted code and the C++ made from it live only while the build runs.
    const fs::path work = dir / (std::string(key) + "." + std::to_string(::getpid()) + ".work");
    struct Cleaner {
        fs::path p;
        ~Cleaner() { std::error_code e; fs::remove_all(p, e); }
    } cleaner{work};
    fs::create_directories(work, ec);
    ::chmod(work.c_str(), 0700);
    const fs::path pe = work / "module.bin", built = work / "module.dylib";
    {
        std::ofstream f(pe, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(pe_file.data()), static_cast<std::streamsize>(pe_file.size()));
        if (!f) return fail("cannot write " + pe.string());
    }
    JobSpec js;
    js.helper = b.helper_path;
    js.exe = pe.string();
    js.out = built.string();
    js.work_dir = (work / "obj").string();
    js.nice = 0; // the game waits for it
    js.cxx = tools.cxx;
    js.sdkroot = tools.sdkroot;
    RecompJob job;
    if (!job.Start(js)) return fail("cannot start macky_recomp");
    job.Wait();
    const Progress p = job.Poll();
    if (!p.success) return fail(p.error);
    fs::rename(built, out, ec);
    if (ec) return fail("cannot move the module: " + ec.message());
    ::chmod(out.c_str(), 0700);
    std::fprintf(stderr, "[prepare] protection module translated in %.1f s (this Mac only)\n", p.elapsed_s);
    return out.string();
}

// ---- orchestration ----
Preparer::Preparer(Options options) : o_(std::move(options)) {}
Preparer::~Preparer() { job_.Cancel(); }

bool Preparer::ActivatePending(const std::string& module_path, const std::string& sha, uint32_t abi) {
    const std::string pend = module_path + ".pending", pend_meta = MetaPath(pend);
    std::error_code ec;
    if (!fs::exists(pend, ec) && !fs::exists(pend_meta, ec)) return false;
    ModuleMeta m;
    if (!fs::exists(pend, ec) || !ReadMeta(pend_meta, &m) || m.exe_sha256 != sha || m.abi != abi) {
        fs::remove(pend, ec);  // unfinished, or built for another exe / ABI
        fs::remove(pend_meta, ec);
        return false;
    }
    // The module first, then its .meta: a crash in between leaves the new module with the old .meta,
    // which at worst asks for one more build. The other order could bless an old module.
    fs::rename(pend, module_path, ec);
    if (ec) return false;
    fs::rename(pend_meta, MetaPath(module_path), ec);
    return !ec;
}

Plan Preparer::Evaluate() {
    Plan plan;
    plan.exe_sha256 = Sha256FileHex(o_.exe_path);
    abi_ = o_.abi ? o_.abi() : X86StaticLifter::ModuleAbiVersion();
    const bool promoted = ActivatePending(o_.module_path, plan.exe_sha256, abi_);
    if (promoted) {
        if (o_.clear_seed_flag) o_.clear_seed_flag(); else seed::ClearRecompileFlag(o_.state_dir);
    }
    const std::string bundle_dir = BundleCoverageDir(o_.bundle_coverage_root, plan.exe_sha256);
    bundle_cov_fp_ = bundle_dir.empty() ? "" : CoverageFingerprint(bundle_dir);
    std::error_code ec;
    DecisionInput in;
    in.exe_sha256 = plan.exe_sha256;
    in.bundle_coverage = bundle_cov_fp_;
    in.has_coverage = o_.whole_program || !bundle_dir.empty() || (!o_.local_coverage_dir.empty() && fs::exists(fs::path(o_.local_coverage_dir) / "exec.bin", ec));
    in.abi = abi_;
    in.seed_flag = o_.seed_flag ? o_.seed_flag() : seed::RecompileFlagSet(o_.state_dir);
    in.module_exists = !o_.module_path.empty() && fs::exists(o_.module_path, ec);
    in.meta_present = in.module_exists && ReadMeta(MetaPath(o_.module_path), &in.meta);
    if (in.module_exists && !in.meta_present) {
        in.probe = o_.probe ? o_.probe(o_.module_path) : ProbeModule(o_.module_path);
        if (in.probe.ok) {
            if (o_.image_hash) in.image_hash = o_.image_hash();
            else { PeImage pe; in.image_hash = pe.LoadFromFile(o_.exe_path) ? X86StaticLifter::ImageCodeHash(pe) : 0; }
        }
    }
    plan.decision = Decide(in);
    plan.toolchain = o_.detect_toolchain ? o_.detect_toolchain() : DetectToolchain();
    const bool helper_ok = !o_.helper_path.empty() && fs::exists(o_.helper_path, ec);
    plan.build_possible = plan.decision.recompile && plan.toolchain.available && helper_ok;
    plan.tools_missing = plan.decision.recompile && !plan.toolchain.available && helper_ok;
    if (plan.decision.module_usable) plan.module_to_load = o_.module_path;
    plan.must_wait = plan.build_possible && !plan.decision.module_usable;
    plan.interpreter_only = !plan.decision.module_usable && !plan.build_possible;
    plan.note = std::string("reason=") + ReasonName(plan.decision.reason) + (promoted ? " (background build promoted)" : "") +
                (plan.decision.recompile ? (plan.build_possible ? " build=yes" : " build=impossible(" + (helper_ok ? plan.toolchain.why_not : std::string("no helper")) + ")") : " build=no");
    plan_ = plan;
    module_to_load_ = plan.module_to_load;
    return plan_;
}

bool Preparer::Start(ProgressFn on_progress) {
    if (!plan_.build_possible || job_.Running()) return false;
    const fs::path prep = fs::path(o_.state_dir) / "prepare";
    const std::string bundle_dir = BundleCoverageDir(o_.bundle_coverage_root, plan_.exe_sha256);
    merged_ = MergeCoverage({bundle_dir, o_.local_coverage_dir}, (prep / "coverage").string());
    if (!merged_.ok && !o_.whole_program) return false;
    foreground_ = plan_.must_wait;
    JobSpec js;
    js.helper = o_.helper_path;
    js.exe = o_.exe_path;
    if (merged_.ok) js.coverage_dir = merged_.dir;
    js.out = o_.module_path + ".pending";
    js.work_dir = (prep / (o_.whole_program ? "work-" + plan_.exe_sha256.substr(0, 12) : std::string("work"))).string();
    js.extra_args = o_.recomp_args;
    js.jobs = o_.jobs;
    js.nice = o_.nice;
    js.cxx = plan_.toolchain.cxx;
    js.sdkroot = plan_.toolchain.sdkroot;
    ModuleMeta meta;
    meta.exe_sha256 = plan_.exe_sha256;
    meta.bundle_coverage = bundle_cov_fp_;
    meta.abi = abi_;
    meta.instructions = merged_.instructions;
    const std::string meta_path = MetaPath(js.out), pending = js.out;
    std::error_code ec;
    fs::remove(pending, ec);
    fs::remove(meta_path, ec);
    std::string drop_work; // set: private while building, deleted after a good build
    if (o_.whole_program) {
        drop_work = js.work_dir;
        fs::create_directories(drop_work, ec);
        ::chmod(drop_work.c_str(), 0700);
    }
    return job_.Start(js, std::move(on_progress), [meta, meta_path, pending, drop_work](bool ok) {
        // Reader thread, before `finished` shows: the meta exists only for a complete module.
        std::error_code e;
        if (!ok || !fs::exists(pending, e)) return;
        if (!drop_work.empty()) {
            fs::remove_all(drop_work, e);
            ::chmod(pending.c_str(), 0700);
        }
        ModuleMeta m = meta;
        m.built_unix = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        WriteMeta(meta_path, m);
    });
}

Progress Preparer::Poll() const { return job_.Poll(); }

bool Preparer::Finish() {
    job_.Wait();
    const Progress p = job_.Poll();
    if (!p.finished || !p.success || !foreground_) return false;
    if (!ActivatePending(o_.module_path, plan_.exe_sha256, abi_)) return false;
    if (o_.clear_seed_flag) o_.clear_seed_flag(); else seed::ClearRecompileFlag(o_.state_dir);
    module_to_load_ = o_.module_path;
    return true;
}

void Preparer::Cancel() { job_.Cancel(); }
bool Preparer::Building() const { return job_.Running(); }

}  // namespace macky::prepare
