// x64 imm32 (x64_shims_imm32): input contexts per window, ImmAssociateContext(hwnd, NULL) turning the IME off and giving the
// previous HIMC back, open / conversion status, composition / candidate windows, and the "no IME installed" answers.
// Calls go through import trampolines with CallGuest, as a guest CALL reaches them.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_user32_windows.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kDataSize = 0x20000, kWndProc = kCode + 0x100;
constexpr uint32_t kTidMain = X64HybridExecutor::kGuestThreadId, kTidOther = 0x2008;

struct Guest {
    X64HybridExecutor ex;
    uint64_t next = kData;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, kDataSize, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        const uint8_t proc[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3}; // mov eax, 1; ret (NCCREATE / CREATE succeed)
        assert(ex.WriteMem(kWndProc, proc, sizeof proc));
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t I(const char* fn, std::initializer_list<uint64_t> args) { return Call("imm32.dll", fn, args); }
    uint64_t U(const char* fn, std::initializer_list<uint64_t> args) { return Call("user32.dll", fn, args); }
    uint64_t Alloc(size_t n) {
        const uint64_t va = next;
        next += (n + 15) & ~size_t(15);
        assert(next <= kData + kDataSize);
        std::vector<uint8_t> z(n, 0);
        ex.WriteMem(va, z.data(), n);
        return va;
    }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadMem(va, &v, 4); return v; }
    void AsThread(uint32_t tid) { assert(ex.WriteU64(X64HybridExecutor::kTebVa + 0x48, tid)); }
    uint64_t Window(const char16_t* cls, uint64_t parent = 0, uint32_t style = 0) {
        const uint64_t wc = Alloc(80);
        ex.WriteU32(wc, 80);
        ex.WriteU64(wc + 8, kWndProc);
        const uint64_t name = Alloc(2 * 16);
        for (size_t i = 0; cls[i]; ++i) ex.WriteMem(name + 2 * i, &cls[i], 2);
        ex.WriteU64(wc + 64, name);
        U("RegisterClassExW", {wc});
        const uint64_t h = U("CreateWindowExW", {0, name, name, style, 0, 0, 10, 10, parent, 1, 0, 0});
        assert(h);
        return h;
    }
};

void TestContexts() {
    Guest g;
    const uint64_t hwnd = g.Window(u"ImmA");
    const uint64_t other = g.Window(u"ImmB");

    // A window gets its thread's default context; every window of the thread shares it.
    const uint64_t def = g.I("ImmGetContext", {hwnd});
    assert(def && g.I("ImmGetContext", {other}) == def);
    assert(g.I("ImmReleaseContext", {hwnd, def}) == 1);
    // Unknown windows have no context.
    assert(g.I("ImmGetContext", {0x777770}) == 0 && g.R32(X64HybridExecutor::kTebVa + 0x68) == 1400);
    assert(g.I("ImmGetContext", {0}) == 0);

    // ImmAssociateContext(hwnd, NULL): IME off, previous HIMC returned; ImmGetContext now NULL; restoring gives NULL back.
    assert(g.I("ImmAssociateContext", {hwnd, 0}) == def);
    assert(g.I("ImmGetContext", {hwnd}) == 0);
    assert(g.I("ImmGetContext", {other}) == def); // the other window is untouched
    assert(g.I("ImmAssociateContext", {hwnd, def}) == 0);
    assert(g.I("ImmGetContext", {hwnd}) == def);
    assert(g.I("ImmAssociateContext", {0x777770, def}) == 0);
    assert(g.I("ImmAssociateContext", {hwnd, 0xBAD0}) == 0 && g.I("ImmGetContext", {hwnd}) == def); // invalid HIMC: no change

    // Own contexts.
    const uint64_t mine = g.I("ImmCreateContext", {});
    assert(mine && mine != def);
    assert(g.I("ImmAssociateContext", {hwnd, mine}) == def && g.I("ImmGetContext", {hwnd}) == mine);
    assert(g.I("ImmDestroyContext", {def}) == 0); // the default one cannot be destroyed
    assert(g.I("ImmDestroyContext", {mine}) == 1 && g.I("ImmGetContext", {hwnd}) == def); // windows revert to the default
    assert(g.I("ImmDestroyContext", {mine}) == 0);

    // ImmAssociateContextEx: IACE_DEFAULT, IACE_CHILDREN, IACE_IGNORENOCONTEXT.
    const uint64_t child = g.Window(u"ImmC", hwnd, 0x40000000u /*WS_CHILD*/);
    assert(g.I("ImmAssociateContext", {hwnd, 0}) == def);
    assert(g.I("ImmAssociateContextEx", {hwnd, 0, 0x10}) == 1 && g.I("ImmGetContext", {hwnd}) == def); // IACE_DEFAULT
    assert(g.I("ImmAssociateContextEx", {hwnd, 0, 0x1}) == 1);                                        // IACE_CHILDREN
    assert(g.I("ImmGetContext", {hwnd}) == 0 && g.I("ImmGetContext", {child}) == 0);
    assert(g.I("ImmAssociateContextEx", {hwnd, 0, 0x10 | 0x20}) == 1 && g.I("ImmGetContext", {hwnd}) == 0); // had none: ignored
    assert(g.I("ImmAssociateContextEx", {0x777770, 0, 0x10}) == 0);

    // The default context is per thread.
    g.AsThread(kTidOther);
    const uint64_t w2 = g.Window(u"ImmD");
    const uint64_t def2 = g.I("ImmGetContext", {w2});
    assert(def2 && def2 != def);
    g.AsThread(kTidMain);
    std::puts("[test_x64_imm32] contexts, ImmAssociateContext(hwnd, NULL) / restore, Ex flags OK");
}

void TestStatusAndWindows() {
    Guest g;
    const uint64_t hwnd = g.Window(u"ImmS");
    const uint64_t im = g.I("ImmGetContext", {hwnd});
    // Open status.
    assert(g.I("ImmGetOpenStatus", {im}) == 0);
    assert(g.I("ImmSetOpenStatus", {im, 1}) == 1 && g.I("ImmGetOpenStatus", {im}) == 1);
    assert(g.I("ImmSetOpenStatus", {im, 0}) == 1 && g.I("ImmGetOpenStatus", {im}) == 0);
    assert(g.I("ImmGetOpenStatus", {0}) == 0 && g.I("ImmSetOpenStatus", {0, 1}) == 0);
    // Conversion status.
    const uint64_t cv = g.Alloc(8);
    g.ex.WriteU32(cv, 0xFF);
    g.ex.WriteU32(cv + 4, 0xFF);
    assert(g.I("ImmGetConversionStatus", {im, cv, cv + 4}) == 1 && g.R32(cv) == 0 && g.R32(cv + 4) == 0);
    assert(g.I("ImmSetConversionStatus", {im, 9, 1}) == 1);
    assert(g.I("ImmGetConversionStatus", {im, cv, cv + 4}) == 1 && g.R32(cv) == 9 && g.R32(cv + 4) == 1);
    assert(g.I("ImmGetConversionStatus", {0, cv, cv + 4}) == 0 && g.I("ImmSetConversionStatus", {0, 1, 1}) == 0);
    // Composition and candidate windows are stored.
    const uint64_t cf = g.Alloc(28), back = g.Alloc(28);
    g.ex.WriteU32(cf, 2);      // CFS_POINT
    g.ex.WriteU32(cf + 4, 10); // x
    g.ex.WriteU32(cf + 8, 20); // y
    assert(g.I("ImmSetCompositionWindow", {im, cf}) == 1 && g.I("ImmGetCompositionWindow", {im, back}) == 1);
    assert(g.R32(back) == 2 && g.R32(back + 4) == 10 && g.R32(back + 8) == 20);
    assert(g.I("ImmSetCompositionWindow", {0, cf}) == 0 && g.I("ImmSetCompositionWindow", {im, 0}) == 0);
    const uint64_t cd = g.Alloc(32);
    g.ex.WriteU32(cd, 1); // index
    g.ex.WriteU32(cd + 4, 0x20);
    assert(g.I("ImmSetCandidateWindow", {im, cd}) == 1);
    g.ex.WriteU32(cd, 4); // index out of range
    assert(g.I("ImmSetCandidateWindow", {im, cd}) == 0 && g.I("ImmSetCandidateWindow", {0, cd}) == 0);
    std::puts("[test_x64_imm32] open / conversion status, composition and candidate windows OK");
}

void TestNoIme() {
    Guest g;
    const uint64_t hwnd = g.Window(u"ImmN");
    const uint64_t im = g.I("ImmGetContext", {hwnd});
    // No composition, no candidates, nothing to notify.
    const uint64_t buf = g.Alloc(64);
    assert(g.I("ImmGetCompositionStringW", {im, 8 /*GCS_RESULTSTR*/, buf, 64}) == 0);
    assert(g.I("ImmGetCompositionStringW", {im, 0, 0, 0}) == 0 && g.I("ImmGetCompositionStringA", {im, 8, buf, 64}) == 0);
    assert(static_cast<int32_t>(g.I("ImmGetCompositionStringW", {0, 8, buf, 64})) == -2); // IMM_ERROR_GENERAL
    assert(g.I("ImmGetCandidateListW", {im, 0, buf, 64}) == 0);
    assert(g.I("ImmNotifyIME", {im, 0x15 /*NI_COMPOSITIONSTR*/, 4 /*CPS_CANCEL*/, 0}) == 0);
    // The modelled US layout is not an IME; an IME HKL is.
    assert(g.I("ImmIsIME", {0x04090409}) == 0 && g.I("ImmIsIME", {0xE0010411}) == 1);
    g.ex.WriteU32(buf, 0x55555555);
    assert(g.I("ImmGetDescriptionW", {0x04090409, buf, 32}) == 0 && g.R32(buf) == 0x55550000);
    assert(g.I("ImmGetIMEFileNameA", {0x04090409, buf, 32}) == 0 && (g.R32(buf) & 0xFF) == 0);
    assert(g.I("ImmGetVirtualKey", {hwnd}) == 0xE5);
    assert(g.I("ImmDisableTextFrameService", {0}) == 1);
    assert(g.I("ImmLockIMC", {im}) == 0 && g.I("ImmLockIMCC", {im}) == 0 && g.I("ImmUnlockIMC", {im}) == 0);
    // The default IME window: deterministic, per thread, NULL for an unknown window.
    const uint64_t ime = g.I("ImmGetDefaultIMEWnd", {hwnd});
    assert(ime && g.I("ImmGetDefaultIMEWnd", {hwnd}) == ime && g.I("ImmGetDefaultIMEWnd", {0}) == ime);
    assert(g.I("ImmGetDefaultIMEWnd", {0x777770}) == 0);
    g.AsThread(kTidOther);
    const uint64_t w2 = g.Window(u"ImmO");
    assert(g.I("ImmGetDefaultIMEWnd", {w2}) != ime);
    g.AsThread(kTidMain);
    // The bare name resolves too (what an IAT entry without a DLL prefix looks up).
    assert(g.Call("", "ImmGetDefaultIMEWnd", {hwnd}) == ime);
    std::puts("[test_x64_imm32] no-IME answers, ImmGetDefaultIMEWnd OK");
}

} // namespace

int main() {
    TestContexts();
    TestStatusAndWindows();
    TestNoIme();
    std::puts("[test_x64_imm32] OK");
    return 0;
}
