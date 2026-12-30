#include "macky/x64_recomp/x64_child_process.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace macky {

uint64_t X64HostNowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::shared_ptr<X64ChildProcess> X64ChildProcess::Start(const std::string& program, const std::vector<std::string>& args,
                                                        const Stdio& io, uint32_t* error) {
    if (::access(program.c_str(), X_OK) != 0) {
        *error = errno == EACCES ? 5 : 2; // ERROR_ACCESS_DENIED / ERROR_FILE_NOT_FOUND
        return nullptr;
    }
    posix_spawn_file_actions_t files;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&files);
    posix_spawnattr_init(&attr);
    const int fds[3] = {io.in, io.out, io.err};
    for (int i = 0; i < 3; ++i) {
        if (fds[i] >= 0) posix_spawn_file_actions_adddup2(&files, fds[i], i);
        else posix_spawn_file_actions_addopen(&files, i, "/dev/null", i == 0 ? O_RDONLY : O_WRONLY, 0);
    }
    short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT; // only the three streams: nothing else of the game leaks into it
#endif
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setsigdefault(&attr, &all);
    posix_spawnattr_setflags(&attr, flags);

    std::vector<char*> argv{const_cast<char*>(program.c_str())};
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, program.c_str(), &files, &attr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        *error = rc == ENOEXEC ? 193 : rc == EACCES ? 5 : 8; // ERROR_BAD_EXE_FORMAT / _ACCESS_DENIED / _NOT_ENOUGH_MEMORY
        return nullptr;
    }
    auto child = std::make_shared<X64ChildProcess>();
    child->pid_ = pid;
    child->pipes_ = io.output_pipes;
    std::thread([child] {
        int status = 0;
        pid_t r;
        do r = ::waitpid(child->pid_, &status, 0);
        while (r < 0 && errno == EINTR);
        const int64_t forced = child->forced_code_.load();
        const uint32_t code = forced >= 0 ? static_cast<uint32_t>(forced)
                              : r == child->pid_ && WIFEXITED(status) ? static_cast<uint32_t>(WEXITSTATUS(status)) : 1u;
        child->code_.store(code, std::memory_order_release);
        child->exit_ns_.store(X64HostNowNs(), std::memory_order_release);
    }).detach();
    return child;
}

bool X64ChildProcess::Finished() const {
    const uint64_t ended = exit_ns_.load(std::memory_order_acquire);
    if (ended == 0) return false;
    if (X64HostNowNs() - ended >= kReaderGraceNs) return true;
    for (const auto& p : pipes_)
        if (p && p->last_empty_ns.load(std::memory_order_acquire) <= ended) return false;
    return true;
}

bool X64ChildProcess::Terminate(uint32_t exit_code) {
    if (exit_ns_.load(std::memory_order_acquire) != 0) return false;
    forced_code_.store(exit_code);
    return ::kill(pid_, SIGKILL) == 0;
}

} // namespace macky
