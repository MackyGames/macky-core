// CompileGuard: crash memory around risky compiles and the cap for async ones
// (see include/macky/shader_prep.hpp). Mechanism from VIvid (empty crash-<hash> marker keyed by
// the stages and kern.osversion, crates/victory-metal/src/disk.rs L71-88, gfx.rs L1912-1923; a
// pipeline past 60 s is refused, archive.rs L783-840) and NX2Apple (prebuild_failed.tsv, retried
// on another system build), reimplemented.

#include "macky/shader_prep.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <condition_variable>
#include <cstdio>
#include <filesystem>

namespace macky::prep {

namespace fs = std::filesystem;

namespace {

uint64_t Fnv1a64(std::string_view s) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (unsigned char c : s) { h ^= c; h *= 0x100000001B3ull; }
    return h;
}

std::string OneLine(std::string s) {
    for (char& c : s) if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    return s;
}

} // namespace

CompileGuard::CompileGuard(std::string dir, NegativeCache* negative) : dir_(std::move(dir)), negative_(negative) {
    std::error_code ec;
    fs::create_directories(fs::path(dir_) / "inflight", ec);
    // Every live user of `dir` holds a shared lock; recovering markers needs the exclusive one.
    lock_fd_ = ::open((dir_ + "/.lock").c_str(), O_RDWR | O_CREAT, 0644);
    if (lock_fd_ >= 0) ::flock(lock_fd_, LOCK_SH);
}

CompileGuard::~CompileGuard() {
    if (lock_fd_ >= 0) ::close(lock_fd_); // releases the lock
}

std::vector<std::string> CompileGuard::RecoverCrashes() {
    std::vector<std::string> keys;
    if (lock_fd_ < 0) return keys;
    if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) { // another process is alive: its markers are live
        ::flock(lock_fd_, LOCK_SH);
        return keys;
    }
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fs::path(dir_) / "inflight", ec)) {
        const std::string path = e.path().string();
        if (e.path().extension() != ".inflight") { fs::remove(e.path(), ec); continue; } // .tmp leftovers
        std::string text;
        ReadFile(path, &text);
        // "<key>\t<os build>\t<stages>\n"
        const size_t t1 = text.find('\t');
        const size_t t2 = t1 == std::string::npos ? std::string::npos : text.find('\t', t1 + 1);
        if (t1 != std::string::npos && t1 > 0) {
            const std::string key = text.substr(0, t1);
            const std::string os = t2 == std::string::npos ? "" : text.substr(t1 + 1, t2 - t1 - 1);
            std::string stages = t2 == std::string::npos ? "" : text.substr(t2 + 1);
            while (!stages.empty() && (stages.back() == '\n' || stages.back() == '\r')) stages.pop_back();
            if (negative_) {
                negative_->Add(key, NegativeKind::Crash, "the compile took the process down (" + stages + ")", os);
            }
            std::fprintf(stderr, "[macky-core] compile guard: %s crashed the process on %s (%s); skipped on this OS build\n",
                         key.c_str(), os.c_str(), stages.c_str());
            keys.push_back(key);
        }
        fs::remove(e.path(), ec);
    }
    ::flock(lock_fd_, LOCK_SH);
    return keys;
}

std::string RememberedReason(const NegativeEntry& e) {
    switch (e.kind) {
        case NegativeKind::Crash: return "crashed compiler (remembered)";
        case NegativeKind::Timeout: return "compile timed out (remembered)";
        case NegativeKind::Failed: break;
    }
    return e.reason.empty() ? std::string("refused (remembered)") : e.reason;
}

bool CompileGuard::ShouldSkip(const std::string& key, std::string* reason) const {
    if (!negative_) return false;
    const std::optional<NegativeEntry> e = negative_->Find(key);
    if (!e) return false;
    if (reason) *reason = std::string(NegativeKindName(e->kind)) + ": " + e->reason;
    return true;
}

CompileGuard::Scope& CompileGuard::Scope::operator=(Scope&& o) noexcept {
    if (this != &o) {
        Release();
        path_ = std::move(o.path_);
        o.path_.clear();
    }
    return *this;
}

void CompileGuard::Scope::Release() {
    if (path_.empty()) return;
    ::unlink(path_.c_str());
    path_.clear();
}

CompileGuard::Scope CompileGuard::Begin(const std::string& key, const std::string& stages) {
    Scope s;
    const std::string name = Hex64(Fnv1a64(key)) + "-" + std::to_string(::getpid()) + "-" + std::to_string(seq_.fetch_add(1)) + ".inflight";
    const std::string path = dir_ + "/inflight/" + name;
    const std::string text = OneLine(key) + '\t' + OsBuild() + '\t' + OneLine(stages) + '\n';
    // No fsync: the marker must survive the process, not the machine (a kernel panic is not a
    // compiler crash). One write of a small file.
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return s;
    const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    ::close(fd);
    if (!ok) { ::unlink(path.c_str()); return s; }
    s.path_ = path;
    return s;
}

void CompileGuard::RecordTimeout(const std::string& key, double seconds) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "the compile ran past %g s", seconds);
    if (negative_) negative_->Add(key, NegativeKind::Timeout, buf);
    std::fprintf(stderr, "[macky-core] compile guard: %s %s; skipped on this OS build\n", key.c_str(), buf);
}

CompileGuard::Outcome CompileGuard::Run(const std::string& key, const std::string& stages, const std::function<void(Done)>& start,
                                        std::string* reason, double cap_seconds) {
    if (ShouldSkip(key, reason)) return Outcome::Skipped;
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        bool fired = false, ok = false;
        std::string reason;
    };
    auto state = std::make_shared<State>(); // outlives Run: a late completion writes here harmlessly
    Scope scope = Begin(key, stages);
    start([state](bool ok, const std::string& why) {
        {
            std::lock_guard<std::mutex> lock(state->mu);
            if (state->fired) return;
            state->fired = true;
            state->ok = ok;
            state->reason = why;
        }
        state->cv.notify_all();
    });
    std::unique_lock<std::mutex> lock(state->mu);
    const bool fired = state->cv.wait_for(lock, std::chrono::duration<double>(cap_seconds), [&] { return state->fired; });
    if (!fired) {
        lock.unlock();
        RecordTimeout(key, cap_seconds);
        scope.Release(); // the verdict is recorded: a later crash of this compile needs no marker
        if (reason) *reason = "timeout";
        return Outcome::Timeout;
    }
    if (reason) *reason = state->reason;
    return state->ok ? Outcome::Ok : Outcome::Failed;
}

} // namespace macky::prep
