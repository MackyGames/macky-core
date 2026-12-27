// x64 shims: bugsplat64.dll MiniDmpSender (constructor returns this, state per object, setters, dtor).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_bugsplat.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

using macky::BugsplatSenderState;
using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr const char* kDll = "bugsplat64.dll";
constexpr const char* kCtor = "??0MiniDmpSender@@QEAA@PEB_W000K@Z";
constexpr const char* kDtor = "??1MiniDmpSender@@UEAA@XZ";
constexpr const char* kSetFlags = "?setFlags@MiniDmpSender@@QEAA_NK@Z";
constexpr const char* kGuard = "?setGuardByteBufferSize@MiniDmpSender@@QEAAHH@Z";
constexpr const char* kName = "?setDefaultUserName@MiniDmpSender@@QEAAXPEB_W@Z";
constexpr const char* kEmail = "?setDefaultUserEmail@MiniDmpSender@@QEAAXPEB_W@Z";
constexpr const char* kDesc = "?setDefaultUserDescription@MiniDmpSender@@QEAAXPEB_W@Z";
constexpr const char* kSend = "?sendAdditionalFile@MiniDmpSender@@QEAAXPEB_W@Z";
constexpr const char* kRemove = "?removeAdditionalFile@MiniDmpSender@@QEAA_NPEB_W@Z";

struct Guest {
    X64HybridExecutor ex;
    std::shared_ptr<macky::BugsplatRegistry> reg;
    uint64_t next_str = kData + 0x1000;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        reg = macky::RegisterX64BugsplatShims(ex);  // the registry the CRT registration made is separate; this one is ours
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(kDll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t Str(const std::u16string& s) {
        const uint64_t va = next_str;
        ex.WriteMem(va, s.c_str(), (s.size() + 1) * 2);
        next_str += (s.size() + 1) * 2 + 8;
        return va;
    }
    BugsplatSenderState State(uint64_t self) { BugsplatSenderState s; assert(reg->Get(self, s)); return s; }
};

} // namespace

int main() {
    Guest g;
    const uint64_t a = kData + 0x100, b = kData + 0x200;

    // constructor: returns this, keeps the strings and the flags passed on the stack.
    assert(g.Call(kCtor, {a, g.Str(u"db"), g.Str(u"AoMRT"), g.Str(u"1.2.3"), g.Str(u"appx"), 0x1234}) == a);
    assert(g.reg->Count() == 1);
    {
        const BugsplatSenderState s = g.State(a);
        assert(s.database == u"db" && s.app == u"AoMRT" && s.version == u"1.2.3" && s.appendix == u"appx");
        assert(s.flags == 0x1234);
    }
    // a second object has its own state and `this`.
    assert(g.Call(kCtor, {b, g.Str(u"db2"), g.Str(u"x"), g.Str(u"y"), 0, 7}) == b);
    assert(g.reg->Count() == 2 && g.State(b).flags == 7 && g.State(b).appendix.empty() && g.State(a).flags == 0x1234);

    // setFlags round trip: true, stored, per object.
    assert(g.Call(kSetFlags, {a, 0xABCD}) == 1);
    assert(g.State(a).flags == 0xABCD && g.State(b).flags == 7);

    // setGuardByteBufferSize returns the previous size.
    assert(static_cast<uint32_t>(g.Call(kGuard, {a, 4096})) == 0);
    assert(static_cast<uint32_t>(g.Call(kGuard, {a, 8192})) == 4096);
    assert(g.State(a).guard_byte_buffer_size == 8192 && g.State(b).guard_byte_buffer_size == 0);

    // user strings; a null pointer clears.
    g.Call(kName, {a, g.Str(u"Player")});
    g.Call(kEmail, {a, g.Str(u"p@example.invalid")});
    g.Call(kDesc, {a, g.Str(u"it crashed")});
    {
        const BugsplatSenderState s = g.State(a);
        assert(s.user_name == u"Player" && s.user_email == u"p@example.invalid" && s.user_description == u"it crashed");
        assert(g.State(b).user_name.empty());
    }
    g.Call(kName, {a, 0});
    assert(g.State(a).user_name.empty());

    // additional files: remembered once, removable once.
    g.Call(kSend, {a, g.Str(u"C:\\log.txt")});
    g.Call(kSend, {a, g.Str(u"C:\\log.txt")});
    g.Call(kSend, {a, g.Str(u"C:\\cfg.ini")});
    assert(g.State(a).additional_files.size() == 2);
    assert(g.Call(kRemove, {a, g.Str(u"C:\\log.txt")}) == 1);
    assert(g.Call(kRemove, {a, g.Str(u"C:\\log.txt")}) == 0);
    assert(g.State(a).additional_files.size() == 1 && g.State(a).additional_files[0] == u"C:\\cfg.ini");

    // calls on an unknown object are harmless and report false.
    assert(g.Call(kSetFlags, {0xDEAD0000, 1}) == 0);
    assert(g.Call(kRemove, {0xDEAD0000, g.Str(u"x")}) == 0);

    // destructor clears only its object; a later call on it fails like on any unknown object.
    g.Call(kDtor, {a});
    assert(g.reg->Count() == 1);
    BugsplatSenderState tmp;
    assert(!g.reg->Get(a, tmp) && g.reg->Get(b, tmp));
    assert(g.Call(kSetFlags, {a, 1}) == 0);
    // double destroy is harmless.
    g.Call(kDtor, {a});
    g.Call(kDtor, {b});
    assert(g.reg->Count() == 0);

    std::puts("x64_bugsplat: ok");
    return 0;
}
