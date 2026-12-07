// DXIL path of macky::prep: DXIL containers -> metallib in parallel through a DxilConverter
// (see include/macky/shader_prep.hpp). The default converter runs the metal-shaderconverter CLI
// the way aomretold-mac's tools/prepare_shaders.py does (same search paths, same
// --minimum-os-build-version default, last useful output line as the reason).

#include "macky/shader_prep.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <thread>
#include <unordered_set>

extern char** environ;

namespace macky::prep {

namespace fs = std::filesystem;

namespace {

bool Executable(const std::string& p) {
    struct stat st {};
    return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(p.c_str(), X_OK) == 0;
}

// The converter's last useful line ("Compilation failed" is always the final one).
std::string FailureReason(const std::string& output, int code) {
    std::istringstream in(output);
    std::string line, last;
    while (std::getline(in, line)) {
        const size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        const size_t b = line.find_last_not_of(" \t\r");
        const std::string t = line.substr(a, b - a + 1);
        if (t != "Compilation failed") last = t;
    }
    return last.empty() ? "exit code " + std::to_string(code) : last;
}

Status StatusOf(NegativeKind k) {
    switch (k) {
        case NegativeKind::Crash: return Status::Crash;
        case NegativeKind::Timeout: return Status::Timeout;
        default: return Status::Failed;
    }
}

std::string DirSafe(std::string s) {
    for (char& c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        if (!ok) c = '_';
    }
    return s.empty() ? "none" : s;
}

} // namespace

// ---- MscCliConverter --------------------------------------------------------------------------

MscCliConverter::MscCliConverter(std::string cli_path, std::string min_os, double timeout_seconds)
    : tool_(IdentifyTool(cli_path.empty() ? Find() : cli_path)), min_os_(std::move(min_os)), timeout_(timeout_seconds) {
    if (tool_.found && !Executable(tool_.path)) tool_.found = false;
}

std::string MscCliConverter::Find(const std::string& explicit_path) {
    if (!explicit_path.empty()) return Executable(explicit_path) ? explicit_path : "";
    if (const char* env = std::getenv("MACKY_MSC_BIN"); env && *env) return Executable(env) ? env : "";
    if (const char* path = std::getenv("PATH")) {
        std::istringstream in(path);
        for (std::string d; std::getline(in, d, ':');) {
            if (d.empty()) continue;
            const std::string p = d + "/metal-shaderconverter";
            if (Executable(p)) return p;
        }
    }
    for (const char* p : {"/usr/local/bin/metal-shaderconverter", "/opt/metal-shaderconverter/bin/metal-shaderconverter",
                          "/opt/homebrew/bin/metal-shaderconverter"}) {
        if (Executable(p)) return p;
    }
    return "";
}

std::string MscCliConverter::Identity() const {
    return DirSafe("msc-" + tool_.Key() + "-os" + min_os_);
}

ConvertResult MscCliConverter::Convert(const DxilInput& input, const std::string& output_path) {
    ConvertResult r;
    if (!tool_.found) { r.reason = "metal-shaderconverter not found"; return r; }
    // The CLI reads a file: the container goes next to the output, under the cache dir, and is
    // removed afterwards (game bytes never stay on disk outside the outputs).
    const std::string in_path = output_path + ".in.dxil";
    if (!WriteFileAtomic(in_path, std::string(input.container.begin(), input.container.end()))) {
        r.reason = "cannot write the converter input";
        return r;
    }
    std::vector<std::string> args = {tool_.path, in_path, "-o", output_path, "--minimum-os-build-version=" + min_os_};
    if (!input.root_signature.empty()) args.push_back("--root-signature=" + input.root_signature);
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0) { ::unlink(in_path.c_str()); r.reason = "pipe failed"; return r; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pipe_fds[1], 1);
    posix_spawn_file_actions_adddup2(&fa, pipe_fds[1], 2);
    posix_spawn_file_actions_addclose(&fa, pipe_fds[0]);
    posix_spawn_file_actions_addclose(&fa, pipe_fds[1]);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    pid_t pid = -1;
    const int sp = ::posix_spawn(&pid, tool_.path.c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(pipe_fds[1]);
    if (sp != 0) {
        ::close(pipe_fds[0]);
        ::unlink(in_path.c_str());
        r.reason = std::string("cannot start the converter: ") + std::strerror(sp);
        return r;
    }

    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(timeout_));
    std::string out;
    bool eof = false, timed_out = false;
    int status = 0;
    for (;;) {
        if (!eof) {
            pollfd p{pipe_fds[0], POLLIN, 0};
            if (::poll(&p, 1, 50) > 0) {
                char buf[4096];
                const ssize_t n = ::read(pipe_fds[0], buf, sizeof(buf));
                if (n > 0) {
                    out.append(buf, static_cast<size_t>(n));
                    if (out.size() > (64u << 10)) out.erase(0, out.size() - (32u << 10)); // keep the tail
                } else if (n == 0) {
                    eof = true;
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (Clock::now() > deadline) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            timed_out = true;
            break;
        }
    }
    // Drain what is left after the exit.
    for (;;) {
        char buf[4096];
        pollfd p{pipe_fds[0], POLLIN, 0};
        if (::poll(&p, 1, 0) <= 0) break;
        const ssize_t n = ::read(pipe_fds[0], buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(pipe_fds[0]);
    ::unlink(in_path.c_str());

    std::error_code ec;
    if (timed_out) {
        r.timed_out = true;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "converter ran past %.0f s", timeout_);
        r.reason = buf;
    } else if (WIFSIGNALED(status)) {
        r.reason = "converter crashed (signal " + std::to_string(WTERMSIG(status)) + ")";
    } else if (WEXITSTATUS(status) != 0) {
        r.reason = FailureReason(out, WEXITSTATUS(status));
    } else if (!fs::exists(output_path, ec) || fs::file_size(output_path, ec) == 0) {
        r.reason = "converter wrote no output";
    } else {
        r.ok = true;
    }
    if (!r.ok) fs::remove(output_path, ec);
    return r;
}

// ---- PrepareDxil ------------------------------------------------------------------------------

std::string DxilConverter::Key(const DxilInput& input) const {
    return Sha256Hex(input.container.data(), input.container.size());
}

std::string DxilMetallibDir(const std::string& cache_dir, const DxilConverter& converter) {
    const std::string id = converter.Identity();
    const std::string safe = DirSafe(id);
    if (safe == id && id.size() <= 64) return cache_dir + "/metallib/" + id;
    return cache_dir + "/metallib/id-" + Sha256Hex(id.data(), id.size()).substr(0, 16);
}

PrepStats PrepareDxil(const std::vector<DxilInput>& inputs, DxilConverter& converter, const DxilOptions& options,
                      Manifest* manifest_out) {
    PrepStats st;
    st.inputs = inputs.size();
    if (options.cache_dir.empty()) return st;
    Manifest local;
    Manifest& manifest = manifest_out ? *manifest_out : local;

    struct Item {
        const DxilInput* in = nullptr;
        std::string key; // converter.Key(): output name, negative entry, crash marker
        ManifestRow row;
        bool done = false;
    };
    std::vector<Item> items;
    std::unordered_set<std::string> seen;
    for (const DxilInput& in : inputs) {
        if (in.container.empty()) continue;
        Item it;
        it.in = &in;
        it.row.hash = Sha256Hex(in.container.data(), in.container.size()); // aomretold's manifest hash
        it.key = converter.Available() ? converter.Key(in) : it.row.hash;
        if (!seen.insert(it.key.empty() ? "?" + it.row.hash : it.key).second) continue;
        it.row.name = in.name;
        it.row.stage = in.stage;
        it.row.profile = in.profile;
        it.row.size = in.container.size();
        items.push_back(std::move(it));
    }
    st.unique = items.size();

    if (!converter.Available()) {
        // Nothing converts without the tool: rows say so, no verdict is cached.
        for (Item& it : items) {
            it.row.status = Status::Skipped;
            it.row.reason = "converter unavailable";
            manifest.Add(std::move(it.row));
        }
        if (!options.manifest_path.empty()) manifest.Save(options.manifest_path);
        return st;
    }

    const std::string dir = DxilMetallibDir(options.cache_dir, converter);
    std::error_code ec;
    fs::create_directories(dir, ec);
    st.pruned_dirs = PruneVersionDirs(options.cache_dir + "/metallib", dir);
    NegativeCache negative;
    negative.Open(dir + "/negative.tsv", "dxil-prep 1", converter.Identity());
    CompileGuard guard(dir + "/guard", &negative);
    st.crashed = guard.RecoverCrashes().size();

    std::mutex mu;
    const bool owns = converter.OwnsOutput();
    st.run = RunJobs(items.size(), [&](size_t i) {
        Item& it = items[i];
        ManifestRow& row = it.row;
        if (it.key.empty()) { // the converter cannot name it (unknown stage, damaged root signature)
            row.status = Status::Skipped;
            row.reason = "converter cannot key this input";
            it.done = true;
            return;
        }
        const std::string path = dir + "/" + it.key + ".metallib";
        if (const std::optional<NegativeEntry> neg = negative.Find(it.key)) {
            row.status = StatusOf(neg->kind);
            row.reason = neg->reason;
            it.done = true;
            std::lock_guard<std::mutex> lock(mu);
            ++st.negative;
            return;
        }
        std::error_code fe;
        if (owns ? converter.Cached(*it.in) : (fs::exists(path, fe) && fs::file_size(path, fe) > 0)) { // warm: one stat
            row.status = Status::Ok;
            it.done = true;
            std::lock_guard<std::mutex> lock(mu);
            ++st.cached;
            return;
        }
        const std::string tmp = path + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(i);
        ConvertResult c;
        if (converter.InProcess()) {
            CompileGuard::Scope scope = guard.Begin(it.key, "dxil " + row.stage); // a crash here kills the game
            c = converter.Convert(*it.in, tmp);
        } else {
            c = converter.Convert(*it.in, tmp);
        }
        if (c.ok && (owns || ::rename(tmp.c_str(), path.c_str()) == 0)) {
            row.status = Status::Ok;
            it.done = true;
            std::lock_guard<std::mutex> lock(mu);
            ++st.produced;
            return;
        }
        ::unlink(tmp.c_str());
        if (c.ok) c.reason = "cannot store the output";
        const NegativeKind kind = c.timed_out ? NegativeKind::Timeout : NegativeKind::Failed;
        row.status = c.timed_out ? Status::Timeout : Status::Failed;
        row.reason = c.reason.empty() ? "conversion failed" : c.reason;
        if (!(c.ok)) negative.Add(it.key, kind, row.reason);
        it.done = true;
        std::lock_guard<std::mutex> lock(mu);
        ++(c.timed_out ? st.timed_out : st.failed);
    }, options.run);

    for (Item& it : items) {
        if (it.done) manifest.Add(std::move(it.row));
    }
    if (!options.manifest_path.empty()) manifest.Save(options.manifest_path);
    return st;
}

} // namespace macky::prep
