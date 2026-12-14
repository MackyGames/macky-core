#pragma once

// bugsplat64.dll (BugSplat's MiniDmpSender crash reporter) for PE32+ guests. Every import AoMRT_s.exe uses is
// covered. The reporter is inert: it keeps what the game configures in memory, per `this` pointer, and never
// sends, shows a dialog, installs an exception filter or touches the disk.
//
// MSVC x64 ABI: `this` in rcx; the constructor returns `this` in rax; the virtual destructor (UEAA) returns void.
//   ??0MiniDmpSender@@QEAA@PEB_W000K@Z   MiniDmpSender(database, app, version, appendix, flags) -> this
//   ??1MiniDmpSender@@UEAA@XZ            ~MiniDmpSender()
//   ?setFlags@...QEAA_NK@Z               bool setFlags(DWORD)            -> true
//   ?setGuardByteBufferSize@...QEAAHH@Z  int  setGuardByteBufferSize(int) -> previous size (the setting is a no-op here)
//   ?setDefaultUserName/Email/Description  void (const wchar_t*)
//   ?sendAdditionalFile@...QEAAXPEB_W@Z  void (const wchar_t*): the path is remembered, nothing is read or sent
//   ?removeAdditionalFile@...QEAA_NPEB_W@Z bool (const wchar_t*): true if it had been added

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace macky {

struct BugsplatSenderState {
    std::u16string database, app, version, appendix;
    uint32_t flags = 0;               // constructor flags, then whatever setFlags stored
    int guard_byte_buffer_size = 0;
    std::u16string user_name, user_email, user_description;
    std::vector<std::u16string> additional_files;
};

// Per-executor registry of live senders, keyed by guest `this`. Shared with the handlers; tests inspect it.
class BugsplatRegistry {
public:
    void Create(uint64_t self, BugsplatSenderState s);
    bool Destroy(uint64_t self);
    bool Get(uint64_t self, BugsplatSenderState& out) const;
    size_t Count() const;
    // Mutates a live sender; false when `self` is unknown (a call on a destroyed or never-built object).
    template <class F> bool With(uint64_t self, F&& f) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = map_.find(self);
        if (it == map_.end()) return false;
        f(it->second);
        return true;
    }
private:
    mutable std::mutex mu_;
    std::map<uint64_t, BugsplatSenderState> map_;
};

// Registers every bugsplat64.dll import AoMRT_s.exe uses. Returns the registry (also kept alive by the handlers).
std::shared_ptr<BugsplatRegistry> RegisterX64BugsplatShims(X64HybridExecutor& ex);

} // namespace macky
