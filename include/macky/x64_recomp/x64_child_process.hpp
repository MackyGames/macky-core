#pragma once

// A program the guest starts with CreateProcess, answered by a host program (X64CrtShimConfig::child_programs). It is a real
// host process: its standard streams are the guest's pipes and its exit is what the guest waits for.
//
// Windows games read a child's output in two ways, and both have to end:
//   - ReadFile until ERROR_BROKEN_PIPE (the guest closed its own copy of the write end), or
//   - a thread that reads for ever and is stopped with CancelSynchronousIo once WaitForSingleObject(hProcess) returns (Age of
//     Mythology: Retold's sign-in, 0x14280f930: it leaves its loop only on ERROR_OPERATION_ABORTED). On Windows the exit of a
//     process takes long enough for that reader to have taken the last bytes and be waiting again. Finished() keeps that order.

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace macky {

// Shared by both ends of a CreatePipe.
struct X64PipeState {
    std::atomic<uint64_t> last_empty_ns{0}; // when a ReadFile last looked and found nothing (X64HostNowNs)
};

uint64_t X64HostNowNs();

class X64ChildProcess {
public:
    struct Stdio {
        int in = -1, out = -1, err = -1; // -1: /dev/null. Duplicated into the child, never closed here
        std::vector<std::shared_ptr<X64PipeState>> output_pipes; // what the guest may be reading (out, err)
    };
    // Starts `program` with `args` (argv[0] is added). Null, with a Win32 error code, when it cannot start.
    static std::shared_ptr<X64ChildProcess> Start(const std::string& program, const std::vector<std::string>& args,
                                                  const Stdio& io, uint32_t* error);
    int Pid() const { return pid_; }
    // The process object is signaled: it ended and the guest's readers took what it wrote, or kReaderGraceNs passed.
    bool Finished() const;
    // Valid once Finished(). A child killed by a signal reports 1.
    uint32_t ExitCode() const { return code_.load(std::memory_order_acquire); }
    // TerminateProcess. False when it had already ended.
    bool Terminate(uint32_t exit_code);

    static constexpr uint64_t kReaderGraceNs = 1000000000;

private:
    int pid_ = -1;
    std::vector<std::shared_ptr<X64PipeState>> pipes_;
    std::atomic<uint64_t> exit_ns_{0}; // 0 while it runs
    std::atomic<uint32_t> code_{259};
    std::atomic<int64_t> forced_code_{-1};
};

} // namespace macky
