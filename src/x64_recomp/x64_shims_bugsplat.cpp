// bugsplat64.dll MiniDmpSender shims for PE32+ guests (see the header). Inert: in-memory state only.

#include "macky/x64_recomp/x64_shims_bugsplat.hpp"

namespace macky {

void BugsplatRegistry::Create(uint64_t self, BugsplatSenderState s) {
    std::lock_guard<std::mutex> lk(mu_);
    map_[self] = std::move(s);
}
bool BugsplatRegistry::Destroy(uint64_t self) {
    std::lock_guard<std::mutex> lk(mu_);
    return map_.erase(self) != 0;
}
bool BugsplatRegistry::Get(uint64_t self, BugsplatSenderState& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = map_.find(self);
    if (it == map_.end()) return false;
    out = it->second;
    return true;
}
size_t BugsplatRegistry::Count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return map_.size();
}

namespace {

// NUL-terminated UTF-16 at `va` (capped); a null or unreadable pointer gives an empty string.
std::u16string ReadW(X64HybridExecutor& e, uint64_t va, size_t max_chars = 2048) {
    std::u16string s;
    if (!va) return s;
    for (size_t i = 0; i < max_chars; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
        s.push_back(static_cast<char16_t>(c));
    }
    return s;
}

} // namespace

std::shared_ptr<BugsplatRegistry> RegisterX64BugsplatShims(X64HybridExecutor& ex) {
    using H = X64HybridExecutor::ImportHandler;
    auto R = std::make_shared<BugsplatRegistry>();
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    auto ret = [](X64CpuState& cpu, uint64_t v) { cpu.gpr[X64CpuState::RAX] = v; };

    // MiniDmpSender(this, database, app, version, appendix, DWORD flags): the 5th and 6th arguments are on the stack.
    reg("??0MiniDmpSender@@QEAA@PEB_W000K@Z", [R, ret](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t self = e.Arg(0);
        BugsplatSenderState s;
        s.database = ReadW(e, e.Arg(1));
        s.app = ReadW(e, e.Arg(2));
        s.version = ReadW(e, e.Arg(3));
        s.appendix = ReadW(e, e.Arg(4));
        s.flags = static_cast<uint32_t>(e.Arg(5));
        R->Create(self, std::move(s));
        ret(cpu, self);
        return true;
    });
    // virtual ~MiniDmpSender(): void.
    reg("??1MiniDmpSender@@UEAA@XZ", [R](X64CpuState&, X64HybridExecutor& e) {
        R->Destroy(e.Arg(0));
        return true;
    });
    // bool setFlags(DWORD)
    reg("?setFlags@MiniDmpSender@@QEAA_NK@Z", [R, ret](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t f = static_cast<uint32_t>(e.Arg(1));
        ret(cpu, R->With(e.Arg(0), [&](BugsplatSenderState& s) { s.flags = f; }) ? 1 : 0);
        return true;
    });
    // int setGuardByteBufferSize(int): returns the previous size.
    reg("?setGuardByteBufferSize@MiniDmpSender@@QEAAHH@Z", [R, ret](X64CpuState& cpu, X64HybridExecutor& e) {
        const int n = static_cast<int>(static_cast<uint32_t>(e.Arg(1)));
        int prev = 0;
        R->With(e.Arg(0), [&](BugsplatSenderState& s) { prev = s.guard_byte_buffer_size; s.guard_byte_buffer_size = n; });
        ret(cpu, static_cast<uint32_t>(prev));
        return true;
    });
    // void setDefaultUser{Name,Email,Description}(const wchar_t*)
    auto setter = [&](const char* name, std::u16string BugsplatSenderState::*field) {
        reg(name, [R, field](X64CpuState&, X64HybridExecutor& e) {
            std::u16string v = ReadW(e, e.Arg(1));
            R->With(e.Arg(0), [&](BugsplatSenderState& s) { s.*field = std::move(v); });
            return true;
        });
    };
    setter("?setDefaultUserName@MiniDmpSender@@QEAAXPEB_W@Z", &BugsplatSenderState::user_name);
    setter("?setDefaultUserEmail@MiniDmpSender@@QEAAXPEB_W@Z", &BugsplatSenderState::user_email);
    setter("?setDefaultUserDescription@MiniDmpSender@@QEAAXPEB_W@Z", &BugsplatSenderState::user_description);
    // void sendAdditionalFile(const wchar_t*): remembered only; the file is never read or uploaded.
    reg("?sendAdditionalFile@MiniDmpSender@@QEAAXPEB_W@Z", [R](X64CpuState&, X64HybridExecutor& e) {
        std::u16string v = ReadW(e, e.Arg(1));
        R->With(e.Arg(0), [&](BugsplatSenderState& s) {
            for (const auto& f : s.additional_files) if (f == v) return;
            s.additional_files.push_back(std::move(v));
        });
        return true;
    });
    // bool removeAdditionalFile(const wchar_t*)
    reg("?removeAdditionalFile@MiniDmpSender@@QEAA_NPEB_W@Z", [R, ret](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::u16string v = ReadW(e, e.Arg(1));
        bool removed = false;
        R->With(e.Arg(0), [&](BugsplatSenderState& s) {
            for (auto it = s.additional_files.begin(); it != s.additional_files.end(); ++it)
                if (*it == v) { s.additional_files.erase(it); removed = true; break; }
        });
        ret(cpu, removed ? 1 : 0);
        return true;
    });
    return R;
}

} // namespace macky
