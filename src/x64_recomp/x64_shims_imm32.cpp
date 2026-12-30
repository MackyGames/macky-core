// imm32.dll for PE32+ guests (see the header). Layouts (x64 immdev / imm.h): COMPOSITIONFORM 28 (dwStyle 0, ptCurrentPos 4,
// rcArea 12); CANDIDATEFORM 32 (dwIndex 0, dwStyle 4, ptCurrentPos 8, rcArea 16).

#include "macky/x64_recomp/x64_shims_imm32.hpp"

#include "macky/x64_recomp/x64_shims_user32_windows.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kErrorInvalidWindowHandle = 1400, kErrorInvalidParameter = 87;
constexpr uint32_t kIaceChildren = 0x1, kIaceDefault = 0x10, kIaceIgnoreNoContext = 0x20;
constexpr uint32_t kVkProcessKey = 0xE5;
constexpr int32_t kImmErrorGeneral = -2;
constexpr uint64_t kFirstHimc = 0x00D50001ull;
constexpr uint64_t kImeWndBase = 0x00010100ull; // + thread id: below kFirstHwnd, apart from the desktop / shell windows

struct Imc {
    uint32_t tid = 0;       // owner thread
    bool is_default = false;
    bool open = false;
    uint32_t conversion = 0, sentence = 0; // IME_CMODE_ALPHANUMERIC / IME_SMODE_NONE
    std::array<uint8_t, 28> comp_form{};   // COMPOSITIONFORM as the guest set it (CFS_DEFAULT: all zero)
    std::array<std::array<uint8_t, 32>, 4> cand_form{};
    std::array<bool, 4> cand_set{};
};

struct Imm {
    std::mutex mu;
    std::shared_ptr<X64Windowing> win;
    std::map<uint64_t, Imc> imcs;
    std::map<uint32_t, uint64_t> default_of_thread;
    std::map<uint64_t, uint64_t> assoc; // hwnd -> HIMC (0: IME disabled for that window)
    uint64_t next = kFirstHimc;

    uint64_t NewImc(uint32_t tid, bool is_default) {
        const uint64_t h = next;
        next += 0x10;
        Imc& m = imcs[h];
        m.tid = tid;
        m.is_default = is_default;
        return h;
    }
    uint64_t DefaultOf(uint32_t tid) {
        auto it = default_of_thread.find(tid);
        if (it != default_of_thread.end()) return it->second;
        return default_of_thread[tid] = NewImc(tid, true);
    }
    // The HIMC a window has now (its association, else the default one of its thread). 0 for IME disabled.
    uint64_t Effective(uint64_t hwnd, uint32_t tid) {
        auto it = assoc.find(hwnd);
        return it != assoc.end() ? it->second : DefaultOf(tid);
    }
    Imc* Find(uint64_t h) {
        auto it = imcs.find(h);
        return it == imcs.end() ? nullptr : &it->second;
    }
};

struct Ctx {
    X64HybridExecutor& e;
    X64CpuState& cpu;
    Imm& m;
    uint64_t a[6] = {};
    uint32_t U(int i) const { return static_cast<uint32_t>(a[i]); }
};

uint64_t Teb(const X64CpuState& cpu) { return cpu.gs_base ? cpu.gs_base : X64HybridExecutor::kTebVa; }
void SetLastError(Ctx& c, uint32_t code) { c.e.WriteU32(Teb(c.cpu) + kTebLastError, code); }
void Ret(Ctx& c, uint64_t v) { c.cpu.gpr[R::RAX] = v; }
void Ret32(Ctx& c, uint32_t v) { c.cpu.gpr[R::RAX] = v; }
void Fail(Ctx& c, uint32_t err, uint64_t ret = 0) {
    SetLastError(c, err);
    Ret(c, ret);
}

} // namespace

void RegisterX64Imm32Shims(X64HybridExecutor& ex) {
    auto st = std::make_shared<Imm>();
    st->win = X64WindowingOf(ex);
    using H = std::function<void(Ctx&)>;
    auto reg = [&ex, st](const char* name, H body) {
        X64HybridExecutor::ImportHandler h = [st, body](X64CpuState& cpu, X64HybridExecutor& e) {
            Ctx c{e, cpu, *st};
            for (int i = 0; i < 6; ++i) c.a[i] = e.Arg(i);
            std::lock_guard<std::mutex> lock(st->mu);
            body(c);
            return true;
        };
        ex.RegisterImport(name, h);
        ex.RegisterImport(std::string("imm32.dll!") + name, h);
    };
    // Owner thread of an existing window, or 0.
    auto owner = [st](uint64_t hwnd) -> uint32_t {
        if (!st->win || !hwnd || !st->win->windows.Exists(hwnd)) return 0;
        return st->win->windows.OwnerThread(hwnd);
    };

    // ---- contexts ------------------------------------------------------------------------------------------------------
    // HIMC ImmGetContext(HWND): the window's input context; NULL for an unknown window or one whose IME was turned off.
    reg("ImmGetContext", [owner](Ctx& c) {
        const uint32_t tid = owner(c.a[0]);
        if (!tid) { Fail(c, kErrorInvalidWindowHandle); return; }
        Ret(c, c.m.Effective(c.a[0], tid));
    });
    // BOOL ImmReleaseContext(HWND, HIMC): contexts are not reference counted here.
    reg("ImmReleaseContext", [owner](Ctx& c) { Ret32(c, owner(c.a[0]) && c.m.Find(c.a[1]) ? 1 : 0); });
    reg("ImmCreateContext", [](Ctx& c) { Ret(c, c.m.NewImc(c.e.CurrentThreadId(), false)); });
    // BOOL ImmDestroyContext(HIMC): not the default one; windows still associated go back to the default context.
    reg("ImmDestroyContext", [](Ctx& c) {
        Imc* m = c.m.Find(c.a[0]);
        if (!m || m->is_default) { Fail(c, kErrorInvalidParameter); return; }
        for (auto it = c.m.assoc.begin(); it != c.m.assoc.end();) it = it->second == c.a[0] ? c.m.assoc.erase(it) : std::next(it);
        c.m.imcs.erase(c.a[0]);
        Ret32(c, 1);
    });
    // HIMC ImmAssociateContext(HWND, HIMC): returns the previous context; NULL turns the IME off for the window.
    reg("ImmAssociateContext", [owner](Ctx& c) {
        const uint32_t tid = owner(c.a[0]);
        if (!tid) { Fail(c, kErrorInvalidWindowHandle); return; }
        if (c.a[1] && !c.m.Find(c.a[1])) { Fail(c, kErrorInvalidParameter); return; }
        const uint64_t prev = c.m.Effective(c.a[0], tid);
        c.m.assoc[c.a[0]] = c.a[1];
        Ret(c, prev);
    });
    // BOOL ImmAssociateContextEx(HWND, HIMC, DWORD flags): IACE_DEFAULT = the thread's default context; IACE_CHILDREN = the
    // window's descendants too; IACE_IGNORENOCONTEXT = leave the windows that have no IME context alone.
    reg("ImmAssociateContextEx", [owner](Ctx& c) {
        const uint32_t flags = c.U(2);
        const uint32_t tid = owner(c.a[0]);
        if (!tid) { Fail(c, kErrorInvalidWindowHandle); return; }
        if (!(flags & kIaceDefault) && c.a[1] && !c.m.Find(c.a[1])) { Fail(c, kErrorInvalidParameter); return; }
        std::vector<uint64_t> todo{c.a[0]};
        if (flags & kIaceChildren)
            for (size_t i = 0; i < todo.size(); ++i)
                for (uint64_t ch : c.m.win->windows.Children(todo[i])) todo.push_back(ch);
        for (uint64_t w : todo) {
            const uint32_t t = owner(w);
            if (!t) continue;
            if ((flags & kIaceIgnoreNoContext) && c.m.Effective(w, t) == 0) continue;
            c.m.assoc[w] = (flags & kIaceDefault) ? c.m.DefaultOf(t) : c.a[1];
        }
        Ret32(c, 1);
    });
    // HWND ImmGetDefaultIMEWnd(HWND): the thread's default IME window; NULL for an unknown window.
    reg("ImmGetDefaultIMEWnd", [owner](Ctx& c) {
        const uint32_t tid = c.a[0] ? owner(c.a[0]) : c.e.CurrentThreadId();
        if (!tid) { Fail(c, kErrorInvalidWindowHandle); return; }
        Ret(c, kImeWndBase + tid);
    });
    // BOOL ImmIsIME(HKL): only an IME keyboard layout (0xExxxxxxx); the modelled US layout is not.
    reg("ImmIsIME", [](Ctx& c) { Ret32(c, (c.a[0] >> 28) == 0xE ? 1 : 0); });
    // BOOL ImmDisableIME(DWORD tid): accepted; the thread keeps answering as before (there is no IME to switch off).
    reg("ImmDisableIME", [](Ctx& c) { Ret32(c, 1); });

    // BOOL ImmDisableTextFrameService(DWORD tid): the thread opts out of the Text Services Framework (AoMRT_s.exe calls it by
    // name at start-up); accepted.
    reg("ImmDisableTextFrameService", [](Ctx& c) { Ret32(c, 1); });
    // ImmLockIMC / ImmLockIMCC (undocumented, resolved by name by some engines): the INPUTCONTEXT of a context that has no IME
    // behind it is not exposed, so the lock fails (NULL) and the unlocks report a count of 0.
    reg("ImmLockIMC", [](Ctx& c) { Ret(c, 0); });
    reg("ImmLockIMCC", [](Ctx& c) { Ret(c, 0); });
    reg("ImmUnlockIMC", [](Ctx& c) { Ret32(c, 0); });
    reg("ImmUnlockIMCC", [](Ctx& c) { Ret32(c, 0); });

    // ---- open / conversion status --------------------------------------------------------------------------------------
    reg("ImmGetOpenStatus", [](Ctx& c) {
        Imc* m = c.m.Find(c.a[0]);
        Ret32(c, m && m->open ? 1 : 0);
    });
    reg("ImmSetOpenStatus", [](Ctx& c) {
        Imc* m = c.m.Find(c.a[0]);
        if (m) m->open = c.U(1) != 0;
        Ret32(c, m ? 1 : 0);
    });
    reg("ImmGetConversionStatus", [](Ctx& c) {
        Imc* m = c.m.Find(c.a[0]);
        if (!m) { Ret32(c, 0); return; }
        if (c.a[1]) c.e.WriteU32(c.a[1], m->conversion);
        if (c.a[2]) c.e.WriteU32(c.a[2], m->sentence);
        Ret32(c, 1);
    });
    reg("ImmSetConversionStatus", [](Ctx& c) {
        Imc* m = c.m.Find(c.a[0]);
        if (m) { m->conversion = c.U(1); m->sentence = c.U(2); }
        Ret32(c, m ? 1 : 0);
    });
    // BOOL ImmNotifyIME(HIMC, NI_*, index, value): with no IME there is nothing to cancel, complete or close.
    reg("ImmNotifyIME", [](Ctx& c) { Ret32(c, 0); });

    // ---- composition and candidate windows -----------------------------------------------------------------------------
    reg("ImmSetCompositionWindow", [](Ctx& c) {
        Imc* m = c.m.Find(c.a[0]);
        if (!m || !c.a[1]) { Ret32(c, 0); return; }
        Ret32(c, c.e.ReadMem(c.a[1], m->comp_form.data(), m->comp_form.size()) ? 1 : 0);
    });
    reg("ImmGetCompositionWindow", [](Ctx& c) {
        Imc* m = c.m.Find(c.a[0]);
        if (!m || !c.a[1]) { Ret32(c, 0); return; }
        Ret32(c, c.e.WriteMem(c.a[1], m->comp_form.data(), m->comp_form.size()) ? 1 : 0);
    });
    reg("ImmSetCandidateWindow", [](Ctx& c) {
        Imc* m = c.m.Find(c.a[0]);
        std::array<uint8_t, 32> f{};
        if (!m || !c.a[1] || !c.e.ReadMem(c.a[1], f.data(), f.size())) { Ret32(c, 0); return; }
        uint32_t idx;
        std::memcpy(&idx, f.data(), 4);
        if (idx >= 4) { Ret32(c, 0); return; }
        m->cand_form[idx] = f;
        m->cand_set[idx] = true;
        Ret32(c, 1);
    });

    // ---- composition string, candidates, layout info (no IME: nothing to report) ---------------------------------------
    // LONG ImmGetCompositionString(HIMC, DWORD, LPVOID, DWORD): 0 bytes while there is no composition; an invalid HIMC gives
    // IMM_ERROR_GENERAL.
    auto comp = [](Ctx& c) { Ret32(c, c.m.Find(c.a[0]) ? 0u : static_cast<uint32_t>(kImmErrorGeneral)); };
    reg("ImmGetCompositionStringW", comp);
    reg("ImmGetCompositionStringA", comp);
    // DWORD ImmGetCandidateList(HIMC, DWORD index, LPCANDIDATELIST, DWORD len): 0, there is no candidate list.
    reg("ImmGetCandidateListW", [](Ctx& c) { Ret32(c, 0); });
    reg("ImmGetCandidateListA", [](Ctx& c) { Ret32(c, 0); });
    // UINT ImmGetIMEFileName(HKL, LPSTR, UINT) / ImmGetDescription: 0 chars (empty string written when there is room).
    auto empty_a = [](Ctx& c) {
        const uint8_t z = 0;
        if (c.a[1] && c.U(2)) c.e.WriteMem(c.a[1], &z, 1);
        Ret32(c, 0);
    };
    auto empty_w = [](Ctx& c) {
        const uint16_t z = 0;
        if (c.a[1] && c.U(2)) c.e.WriteMem(c.a[1], &z, 2);
        Ret32(c, 0);
    };
    reg("ImmGetIMEFileNameA", empty_a);
    reg("ImmGetIMEFileNameW", empty_w);
    reg("ImmGetDescriptionA", empty_a);
    reg("ImmGetDescriptionW", empty_w);
    // DWORD ImmGetProperty(HKL, DWORD): 0 for a layout without an IME.
    reg("ImmGetProperty", [](Ctx& c) { Ret32(c, 0); });
    // UINT ImmGetVirtualKey(HWND): VK_PROCESSKEY unless the last key message was translated by an IME (never here).
    reg("ImmGetVirtualKey", [](Ctx& c) { Ret32(c, kVkProcessKey); });
}

} // namespace macky
