#include "macky/prepare_x64.hpp"

#include "macky/install.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_guest_dll_cache.hpp"
#include "macky/x64_recomp/x64_lifter.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace macky::prepare {
namespace {

// The hash of a big file is asked for several times in one run: once per size and time of the file is enough here.
std::string FileHash(const std::string& path) {
    static std::mutex mu;
    static std::map<std::string, std::string> known;
    struct stat st {};
    if (path.empty() || ::stat(path.c_str(), &st) != 0) return "";
    const std::string id = path + "|" + std::to_string(st.st_size) + "|" + std::to_string(st.st_mtimespec.tv_sec) + "." +
                           std::to_string(st.st_mtimespec.tv_nsec);
    {
        std::lock_guard<std::mutex> hold(mu);
        if (const auto it = known.find(id); it != known.end()) return it->second;
    }
    const std::string sha = Sha256FileHex(path);
    std::lock_guard<std::mutex> hold(mu);
    return known[id] = sha;
}

// What the module was made with, besides the file and the ABI that its name already says.
std::string Recipe(const X64Options& o, const X64Source& s) {
    std::string text = "translation=" + std::to_string(kX64TranslationVersion) + "\n";
    if (!s.image_snapshot.empty()) text += "snapshot=" + FileHash(s.image_snapshot) + "\n";
    for (const auto& a : o.recomp_args) text += "arg=" + a + "\n";
    return text;
}

std::string ReadText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream all;
    all << in.rdbuf();
    return all.str();
}

uint64_t CodeBytes(const std::string& path) {
    Pe64Image pe;
    uint64_t bytes = 0;
    if (pe.LoadFromFile(path))
        for (const auto& s : pe.Sections())
            if (s.IsExecutable()) bytes += s.raw_size;
    return std::max<uint64_t>(bytes, 1024);
}

} // namespace

std::string X64ModulePath(const X64Options& o, const X64Source& s) {
    const std::string sha = FileHash(s.path);
    return sha.empty() ? "" : X64GuestDllModulePath(o.modules_dir, s.path, sha);
}

bool X64ModuleCurrent(const X64Options& o, const X64Source& s) {
    if (!s.image_snapshot.empty() && FileHash(s.image_snapshot).empty()) return false;
    const std::string module = X64ModulePath(o, s);
    std::error_code ec;
    return !module.empty() && fs::is_regular_file(module, ec) && fs::file_size(module, ec) > 0 && ReadText(MetaPath(module)) == Recipe(o, s);
}

std::vector<X64Source> X64Stale(const X64Options& o) {
    std::vector<X64Source> stale;
    for (const auto& s : o.sources)
        if (!X64ModuleCurrent(o, s)) stale.push_back(s);
    return stale;
}

steps::StepEnd TranslateX64(const X64Options& o, const steps::Report& report) {
    const std::vector<X64Source> stale = X64Stale(o);
    if (stale.empty()) return steps::StepEnd::Ok();
    const ToolchainInfo tools = o.detect_toolchain ? o.detect_toolchain() : DetectToolchain();
    if (!tools.available) return steps::StepEnd::Fail("tools_missing", tools.why_not);
    std::error_code ec;
    fs::create_directories(o.modules_dir, ec);

    std::map<std::string, uint64_t> weight;
    uint64_t total = 0, done = 0;
    for (const auto& s : o.sources) {
        weight[s.path] = CodeBytes(s.path) / 1024;
        total += weight[s.path];
        done += weight[s.path];
    }
    for (const auto& s : stale) done -= weight[s.path];

    for (const auto& s : stale) {
        const std::string name = fs::path(s.path).filename().string(), module = X64ModulePath(o, s);
        if (module.empty()) return steps::StepEnd::Fail("source_missing", name);
        const std::string stem = fs::path(module).stem().string(), work = o.work_dir + "/" + stem;
        report(done, total, name);
        JobSpec job;
        job.helper = o.helper_path;
        job.exe = s.path;
        job.out = module;
        job.work_dir = work;
        job.extra_args = o.recomp_args;
        if (s.dll) job.extra_args.insert(job.extra_args.end(), {"--dll-cache", o.modules_dir});
        if (!s.image_snapshot.empty()) job.extra_args.insert(job.extra_args.end(), {"--image-snapshot", s.image_snapshot});
        job.jobs = o.jobs;
        job.nice = o.nice;
        job.cxx = tools.cxx;
        job.sdkroot = tools.sdkroot;
        const std::string recipe = Recipe(o, s);  // read now: what changes while it works must be done again
        RecompJob recomp;
        if (!recomp.Start(job)) return steps::StepEnd::Fail("build_failed", "cannot start " + o.helper_path);
        Progress now;
        for (now = recomp.Poll(); !now.finished; now = recomp.Poll()) {
            if (steps::StopRequested()) {
                recomp.Cancel();  // compilers too; the finished parts stay in `work`
                return steps::StepEnd::Stop();
            }
            report(done + static_cast<uint64_t>(now.fraction * static_cast<float>(weight[s.path])), total, name);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        recomp.Wait();
        if (!now.success) {
            if (steps::StopRequested()) return steps::StepEnd::Stop();
            return steps::StepEnd::Fail(install::FreeSpace(o.work_dir) < 200'000'000 ? "no_space" : "build_failed", name + ": " + now.error);
        }
        std::ofstream(MetaPath(module), std::ios::binary | std::ios::trunc) << recipe;
        if (!X64ModuleCurrent(o, s)) return steps::StepEnd::Fail("build_failed", name + ": the module is not the expected one");
        // Its parts take three times what the module does. The module of an older version of this file goes too.
        fs::remove_all(work, ec);
        const std::string old = stem.substr(0, stem.size() - 32 - 8 - 1);  // "<name>-"
        std::vector<fs::path> older;
        for (const auto& entry : fs::directory_iterator(o.modules_dir, ec)) {
            const std::string file = entry.path().filename().string();
            if (file.rfind(old, 0) == 0 && file.size() >= stem.size() && file.rfind(stem, 0) != 0) older.push_back(entry.path());
        }
        for (const auto& p : older) fs::remove(p, ec);
        done += weight[s.path];
        report(done, total, name);
    }
    return steps::StepEnd::Ok();
}

steps::Step X64TranslateStep(X64Options options) {
    steps::Step step;
    step.name = "translate";
    step.present = [options] { return X64Stale(options).empty(); };  // the modules say it themselves
    step.run = [options](const steps::Report& report) { return TranslateX64(options, report); };
    return step;
}

} // namespace macky::prepare
