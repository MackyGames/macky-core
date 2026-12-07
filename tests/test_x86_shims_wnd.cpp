// USER32 window shims (x86_shims_win32_wnd.cpp): message sequences of SetWindowPos/MoveWindow,
// DestroyWindow, DefWindowProc, ShowWindow (minimize/maximize/restore), SetActiveWindow,
// TrackMouseEvent + WM_MOUSELEAVE from the host, MSG.pt, capture, RegisterWindowMessage, GetClassInfo,
// GetAncestor, GetWindowPlacement.
//
// Every test runs a tiny x86 guest program through the real import dispatcher. The guest window
// procedure logs (hwnd, message, wParam, lParam) of every call and, for WM_WINDOWPOSCHANGING/CHANGED,
// the WINDOWPOS; with PASS set it forwards each message to DefWindowProcA like a typical game.
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_hybrid.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while (0)

namespace {

// Guest memory map (the .data section starts at 0x402000).
constexpr uint32_t kLogCount = 0x402000, kPass = 0x402004, kMod = 0x402008, kRes = 0x402010;
constexpr uint32_t kWndClass = 0x402100, kClassName = 0x402200, kTitle = 0x402240;
constexpr uint32_t kMsg = 0x402300, kTrack = 0x402600, kPlacement = 0x402380, kRect = 0x4023C0, kBuf = 0x402400,
                   kClassOut = 0x402440, kStr = 0x402500;
constexpr uint32_t kLog = 0x402800;
constexpr uint32_t kMainBase = 0x401000, kProcBase = 0x401C00, kIat = 0x403200;

constexpr uint32_t kH1 = 0x10010, kH2 = 0x10020, kH3 = 0x10030, kDesktop = 0x10004;
constexpr uint32_t kWsVisible = 0x10000000u, kWsChild = 0x40000000u;

enum : uint32_t {
    WM_DESTROY = 0x02, WM_MOVE = 0x03, WM_SIZE = 0x05, WM_ACTIVATE = 0x06, WM_SETFOCUS = 0x07, WM_KILLFOCUS = 0x08,
    WM_GETTEXT = 0x0D, WM_CLOSE = 0x10, WM_SHOWWINDOW = 0x18, WM_ACTIVATEAPP = 0x1C, WM_WINDOWPOSCHANGING = 0x46,
    WM_WINDOWPOSCHANGED = 0x47, WM_NCDESTROY = 0x82, WM_NCHITTEST = 0x84, WM_NCACTIVATE = 0x86,
    WM_SYSCOMMAND = 0x112, WM_MOUSEMOVE = 0x200, WM_CAPTURECHANGED = 0x215, WM_MOUSELEAVE = 0x2A3,
};
enum : uint32_t { SWP_NOSIZE = 1, SWP_NOMOVE = 2, SWP_NOZORDER = 4, SWP_NOACTIVATE = 0x10, SWP_NOSENDCHANGING = 0x400,
                  SWP_STATECHANGED = 0x8000, SWP_NOCLIENTSIZE = 0x800, SWP_NOCLIENTMOVE = 0x1000 };

void W32(std::vector<uint8_t>& b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); }
void W16(std::vector<uint8_t>& b, size_t off, uint16_t v) { std::memcpy(b.data() + off, &v, 2); }

// Tiny x86 emitter with 8-bit jumps to labels.
struct Emit {
    std::vector<uint8_t> c;
    std::map<std::string, size_t> labels;
    std::vector<std::pair<size_t, std::string>> fixups;
    void b(uint8_t x) { c.push_back(x); }
    void w(uint32_t v) { for (int i = 0; i < 4; ++i) c.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void bytes(std::initializer_list<uint8_t> l) { for (uint8_t x : l) c.push_back(x); }
    void label(const std::string& n) { labels[n] = c.size(); }
    void jcc(uint8_t op, const std::string& n) { b(op); fixups.push_back({c.size(), n}); b(0); }
    void Finish() {
        for (auto& [pos, name] : fixups) {
            CHECK(labels.count(name));
            const long rel = static_cast<long>(labels[name]) - static_cast<long>(pos + 1);
            CHECK(rel >= -128 && rel <= 127);
            c[pos] = static_cast<uint8_t>(rel);
        }
        fixups.clear();
    }
};

struct Entry {
    uint32_t hwnd, msg, wp, lp;
    int32_t x, y, cx, cy;
    uint32_t flags;
};

// A guest program: a list of API calls (results land in the result slots) plus the window procedure.
struct Guest {
    Emit main;
    std::vector<std::string> names;
    std::vector<uint8_t> data = std::vector<uint8_t>(0x1000, 0);
    uint32_t nres = 0, pumps = 0;

    Guest() {
        W32(data, kWndClass - 0x402000 + 4, kProcBase); // WNDCLASSA.lpfnWndProc
        W32(data, kWndClass - 0x402000 + 36, kClassName);
        std::memcpy(data.data() + kClassName - 0x402000, "TestWnd", 8);
        std::memcpy(data.data() + kTitle - 0x402000, "Title", 6);
    }
    uint32_t Iat(const std::string& n) {
        for (size_t i = 0; i < names.size(); ++i) if (names[i] == n) return kIat + 4u * static_cast<uint32_t>(i);
        names.push_back(n);
        return kIat + 4u * static_cast<uint32_t>(names.size() - 1);
    }
    void Poke(uint32_t va, uint32_t v) { W32(data, va - 0x402000, v); }
    void PokeStr(uint32_t va, const char* s) { std::memcpy(data.data() + va - 0x402000, s, std::strlen(s) + 1); }
    // stdcall: the arguments are pushed right to left; EAX goes to the next result slot.
    uint32_t Call(const char* fn, std::initializer_list<uint32_t> args) {
        std::vector<uint32_t> a(args);
        for (size_t i = a.size(); i-- > 0;) { main.b(0x68); main.w(a[i]); }
        main.bytes({0xFF, 0x15}); main.w(Iat(fn));
        const uint32_t slot = nres++;
        main.b(0xA3); main.w(kRes + 4u * slot);
        return slot;
    }
    uint32_t Error() { return Call("GetLastError", {}); }
    uint32_t Register() { return Call("RegisterClassA", {kWndClass}); }
    uint32_t Create(uint32_t style, int x, int y, int w, int h, uint32_t parent = 0) {
        return Call("CreateWindowExA", {0, kClassName, kTitle, style, static_cast<uint32_t>(x), static_cast<uint32_t>(y),
                                        static_cast<uint32_t>(w), static_cast<uint32_t>(h), parent, 0, 0, 0});
    }
    // PeekMessage(PM_REMOVE) + DispatchMessage, n times.
    void Pump(int n) {
        for (int i = 0; i < n; ++i) {
            const std::string lbl = "pump" + std::to_string(pumps++);
            for (uint32_t v : {1u, 0u, 0u, 0u, kMsg}) { main.b(0x68); main.w(v); }
            main.bytes({0xFF, 0x15}); main.w(Iat("PeekMessageA"));
            main.bytes({0x85, 0xC0});
            main.jcc(0x74, lbl);
            main.b(0x68); main.w(kMsg);
            main.bytes({0xFF, 0x15}); main.w(Iat("DispatchMessageA"));
            main.label(lbl);
        }
    }

    std::vector<uint8_t> BuildProc() {
        Emit p;
        p.b(0xA1); p.w(kLogCount);                 // mov eax,[count]
        p.bytes({0xC1, 0xE0, 0x06});               // shl eax,6
        p.b(0x05); p.w(kLog);                      // add eax,LOG
        p.bytes({0x8B, 0x4C, 0x24, 0x04, 0x89, 0x08});
        p.bytes({0x8B, 0x4C, 0x24, 0x08, 0x89, 0x48, 0x04});
        p.bytes({0x8B, 0x4C, 0x24, 0x0C, 0x89, 0x48, 0x08});
        p.bytes({0x8B, 0x4C, 0x24, 0x10, 0x89, 0x48, 0x0C});
        p.bytes({0xFF, 0x05}); p.w(kLogCount);     // inc dword [count]
        p.bytes({0x8B, 0x54, 0x24, 0x08});         // mov edx,[esp+8] (message)
        p.bytes({0x83, 0xFA, 0x46}); p.jcc(0x74, "snap");
        p.bytes({0x83, 0xFA, 0x47}); p.jcc(0x75, "nosnap");
        p.label("snap");
        p.bytes({0x8B, 0x4C, 0x24, 0x10});         // mov ecx,[esp+16] (WINDOWPOS*)
        p.bytes({0x8B, 0x51, 0x08, 0x89, 0x50, 0x10});
        p.bytes({0x8B, 0x51, 0x0C, 0x89, 0x50, 0x14});
        p.bytes({0x8B, 0x51, 0x10, 0x89, 0x50, 0x18});
        p.bytes({0x8B, 0x51, 0x14, 0x89, 0x50, 0x1C});
        p.bytes({0x8B, 0x51, 0x18, 0x89, 0x50, 0x20});
        p.bytes({0x83, 0x7C, 0x24, 0x08, 0x46}); p.jcc(0x75, "nosnap"); // only CHANGING may be edited
        p.bytes({0x8B, 0x15}); p.w(kMod);          // mov edx,[mod]
        p.bytes({0x85, 0xD2}); p.jcc(0x74, "nosnap");
        p.bytes({0x89, 0x51, 0x10});               // WINDOWPOS.cx = mod
        p.label("nosnap");
        p.bytes({0x83, 0x3D}); p.w(kPass); p.b(0x00); p.jcc(0x74, "ret0");
        for (int i = 0; i < 4; ++i) p.bytes({0xFF, 0x74, 0x24, 0x10});
        p.bytes({0xFF, 0x15}); p.w(Iat("DefWindowProcA"));
        p.bytes({0xC2, 0x10, 0x00});
        p.label("ret0");
        p.bytes({0x31, 0xC0, 0xC2, 0x10, 0x00});
        p.Finish();
        return p.c;
    }

    std::vector<uint8_t> BuildPe() {
        main.b(0xC3);
        main.Finish();
        const std::vector<uint8_t> proc = BuildProc(); // may add DefWindowProcA to the imports
        CHECK(main.c.size() < kProcBase - kMainBase && proc.size() < 0x400);
        std::vector<uint8_t> pe(0x2C00, 0);
        W16(pe, 0x00, 0x5A4Du);
        W32(pe, 0x3C, 0x80u);
        W32(pe, 0x80, 0x00004550u);
        W16(pe, 0x84, 0x014Cu);
        W16(pe, 0x86, 3u);
        W16(pe, 0x94, 0xE0u);
        W16(pe, 0x98, 0x010Bu);
        W32(pe, 0x98 + 16, 0x1000u);
        W32(pe, 0x98 + 28, 0x00400000u);
        W32(pe, 0x98 + 56, 0x4000u);
        W32(pe, 0x98 + 92, 16u);
        W32(pe, 0x98 + 104, 0x3000u);
        W32(pe, 0x98 + 108, 40u);
        auto sec = [&](size_t idx, const char* name, uint32_t va, uint32_t vsize, uint32_t roff, uint32_t chars) {
            const size_t off = 0x178 + idx * 40;
            std::memcpy(pe.data() + off, name, std::strlen(name));
            W32(pe, off + 8, vsize);
            W32(pe, off + 12, va);
            W32(pe, off + 16, vsize);
            W32(pe, off + 20, roff);
            W32(pe, off + 36, chars);
        };
        sec(0, ".text", 0x1000, 0x1000, 0x400, 0x60000020u);
        sec(1, ".data", 0x2000, 0x1000, 0x1400, 0xC0000040u);
        sec(2, ".idata", 0x3000, 0x800, 0x2400, 0xC0000040u);
        std::memcpy(pe.data() + 0x400, main.c.data(), main.c.size());
        std::memcpy(pe.data() + 0x400 + (kProcBase - kMainBase), proc.data(), proc.size());
        std::memcpy(pe.data() + 0x1400, data.data(), data.size());
        const size_t id = 0x2400;
        W32(pe, id + 0, 0x3100u);  // OriginalFirstThunk
        W32(pe, id + 12, 0x3300u); // Name
        W32(pe, id + 16, 0x3200u); // FirstThunk
        std::memcpy(pe.data() + id + 0x300, "USER32.dll", 11);
        uint32_t hint = 0x3320u;
        for (size_t i = 0; i < names.size(); ++i) {
            W32(pe, id + 0x100 + i * 4, hint);
            W32(pe, id + 0x200 + i * 4, hint);
            std::memcpy(pe.data() + id + (hint - 0x3000u) + 2, names[i].c_str(), names[i].size() + 1);
            hint += static_cast<uint32_t>((2 + names[i].size() + 1 + 1) & ~size_t{1});
        }
        CHECK(hint < 0x3800u);
        return pe;
    }
};

struct Run {
    macky::PeImage pe;
    macky::X86HybridExecutor exec;
    explicit Run(Guest& g, const std::function<void(macky::X86HybridExecutor&)>& before = {}) {
        CHECK(pe.LoadFromBytes(g.BuildPe()));
        CHECK(exec.LoadPe(pe));
        if (before) before(exec);
        const auto res = exec.RunFromEntry(2000000);
        if (!res.halted_cleanly) std::fprintf(stderr, "guest error: %s\n", res.error.c_str());
        CHECK(res.halted_cleanly);
    }
    uint32_t U32(uint32_t va) {
        uint32_t v = 0;
        CHECK(exec.ReadGuestU32(va, v));
        return v;
    }
    uint32_t Res(uint32_t slot) { return U32(kRes + 4u * slot); }
    uint32_t LogCount() { return U32(kLogCount); }
    Entry Log(uint32_t i) {
        const uint32_t base = kLog + 64u * i;
        Entry e{};
        e.hwnd = U32(base); e.msg = U32(base + 4); e.wp = U32(base + 8); e.lp = U32(base + 12);
        e.x = static_cast<int32_t>(U32(base + 16)); e.y = static_cast<int32_t>(U32(base + 20));
        e.cx = static_cast<int32_t>(U32(base + 24)); e.cy = static_cast<int32_t>(U32(base + 28));
        e.flags = U32(base + 32);
        return e;
    }
    std::vector<uint32_t> Msgs() {
        std::vector<uint32_t> v;
        // WM_PAINT is left out: a visible, invalid window is painted whenever the guest pumps messages.
        for (uint32_t i = 0; i < LogCount(); ++i) if (Log(i).msg != 0x0F) v.push_back(Log(i).msg);
        return v;
    }
    void ExpectMsgs(const std::vector<uint32_t>& want, const char* what) {
        const auto got = Msgs();
        if (got != want) {
            std::fprintf(stderr, "%s: got:", what);
            for (uint32_t m : got) std::fprintf(stderr, " 0x%x", m);
            std::fprintf(stderr, "\n  want:");
            for (uint32_t m : want) std::fprintf(stderr, " 0x%x", m);
            std::fprintf(stderr, "\n");
            std::exit(1);
        }
    }
};

uint32_t Pack(int lo, int hi) { return (static_cast<uint32_t>(hi & 0xFFFF) << 16) | static_cast<uint32_t>(lo & 0xFFFF); }

// ---- MoveWindow / SetWindowPos ----------------------------------------------------------------
void TestMoveAndSetWindowPos() {
    Guest g;
    g.Poke(kPass, 1);
    g.Register();
    g.Create(kWsVisible, 100, 50, 800, 600);
    const uint32_t mv_size = g.Call("MoveWindow", {kH1, 10, 20, 1024, 768, 1});          // moves and resizes
    const uint32_t mv_pos = g.Call("MoveWindow", {kH1, 30, 40, 1024, 768, 1});           // only moves
    const uint32_t mv_same = g.Call("MoveWindow", {kH1, 30, 40, 1024, 768, 0});          // nothing changes
    const uint32_t rect = g.Call("GetWindowRect", {kH1, kRect});
    const uint32_t bad = g.Call("MoveWindow", {0x999990, 0, 0, 1, 1, 1});
    const uint32_t bad_err = g.Error();
    Run r(g);
    CHECK(r.Res(mv_size) == 1 && r.Res(mv_pos) == 1 && r.Res(mv_same) == 1 && r.Res(rect) == 1);
    CHECK(r.Res(bad) == 0 && r.Res(bad_err) == 1400u);
    // 1st call: CHANGING, CHANGED, then DefWindowProc sends WM_SIZE and WM_MOVE.
    // 2nd call: CHANGING, CHANGED, WM_MOVE. 3rd call: CHANGING only (nothing changed, no CHANGED).
    r.ExpectMsgs({WM_WINDOWPOSCHANGING, WM_WINDOWPOSCHANGED, WM_SIZE, WM_MOVE,
                  WM_WINDOWPOSCHANGING, WM_WINDOWPOSCHANGED, WM_MOVE,
                  WM_WINDOWPOSCHANGING}, "MoveWindow");
    const Entry changing = r.Log(0), changed = r.Log(1), size = r.Log(2), move = r.Log(3);
    CHECK(changing.hwnd == kH1 && changing.lp != 0);
    CHECK(changing.x == 10 && changing.y == 20 && changing.cx == 1024 && changing.cy == 768);
    CHECK((changing.flags & (SWP_NOZORDER | SWP_NOACTIVATE)) == (SWP_NOZORDER | SWP_NOACTIVATE));
    CHECK(!(changing.flags & (SWP_NOSIZE | SWP_NOMOVE)));
    CHECK(changed.x == 10 && changed.y == 20 && changed.cx == 1024 && changed.cy == 768);
    CHECK(!(changed.flags & (SWP_NOSIZE | SWP_NOMOVE | SWP_NOCLIENTSIZE | SWP_NOCLIENTMOVE)));
    CHECK(size.wp == 0 && size.lp == Pack(1024, 768));  // SIZE_RESTORED, client size
    CHECK(move.wp == 0 && move.lp == Pack(10, 20));
    const Entry changed2 = r.Log(5);
    CHECK((changed2.flags & SWP_NOSIZE) && (changed2.flags & SWP_NOCLIENTSIZE) && !(changed2.flags & SWP_NOMOVE));
    CHECK(r.Log(6).lp == Pack(30, 40));
    CHECK(r.Log(7).flags & 0x8u); // the third call asked for SWP_NOREDRAW
    CHECK(r.U32(kRect) == 30u && r.U32(kRect + 4) == 40u && r.U32(kRect + 8) == 30u + 1024u && r.U32(kRect + 12) == 40u + 768u);
}

void TestSetWindowPosFlags() {
    Guest g;
    g.Poke(kPass, 1);
    g.Register();
    g.Create(kWsVisible, 100, 50, 800, 600);
    // NOSENDCHANGING: no CHANGING. NOSIZE: the size passed is ignored. NOMOVE|NOSIZE|NOZORDER: nothing sent.
    const uint32_t a = g.Call("SetWindowPos", {kH1, 0, 5, 6, 700, 500, SWP_NOSENDCHANGING | SWP_NOZORDER});
    const uint32_t b = g.Call("SetWindowPos", {kH1, 0, 9, 9, 123, 456, SWP_NOSIZE | SWP_NOZORDER | SWP_NOSENDCHANGING});
    const uint32_t c = g.Call("SetWindowPos", {kH1, 0, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOSENDCHANGING});
    const uint32_t rect = g.Call("GetClientRect", {kH1, kRect});
    const uint32_t bad = g.Call("SetWindowPos", {0x999990, 0, 0, 0, 1, 1, 0});
    const uint32_t bad_err = g.Error();
    Run r(g);
    CHECK(r.Res(a) == 1 && r.Res(b) == 1 && r.Res(c) == 1 && r.Res(rect) == 1);
    CHECK(r.Res(bad) == 0 && r.Res(bad_err) == 1400u);
    r.ExpectMsgs({WM_WINDOWPOSCHANGED, WM_SIZE, WM_MOVE, WM_WINDOWPOSCHANGED, WM_MOVE}, "SetWindowPos flags");
    CHECK(r.Log(3).cx == 700 && r.Log(3).cy == 500); // WM_SIZE untouched by the NOSIZE call
    CHECK(r.U32(kRect + 8) == 700u && r.U32(kRect + 12) == 500u);
}

// The window procedure may change the WINDOWPOS in WM_WINDOWPOSCHANGING (here: width 640).
void TestChangingCanEdit() {
    Guest g;
    g.Poke(kPass, 1);
    g.Poke(kMod, 640);
    g.Register();
    g.Create(kWsVisible, 0, 0, 800, 600);
    g.Call("MoveWindow", {kH1, 0, 0, 1024, 768, 1});
    g.Call("GetClientRect", {kH1, kRect});
    Run r(g);
    CHECK(r.Log(1).cx == 640 && r.Log(2).lp == Pack(640, 768));
    CHECK(r.U32(kRect + 8) == 640u && r.U32(kRect + 12) == 768u);
}

// ---- TrackMouseEvent / WM_MOUSELEAVE / MSG.pt -------------------------------------------------
void TestMouseLeave() {
    {   // One request, one WM_MOUSELEAVE; later leaves are dropped until the game asks again.
        Guest g;
        g.Register();
        g.Create(kWsVisible, 100, 50, 800, 600);
        for (uint32_t i = 0; i < 5; ++i) g.Poke(kTrack + 16 * i, 16);
        g.Poke(kTrack + 4, 2);                     // TME_LEAVE
        g.Poke(kTrack + 8, kH1);
        g.Poke(kTrack + 16 + 4, 0x40000000u);      // TME_QUERY
        g.Poke(kTrack + 16 + 8, kH1);
        g.Poke(kTrack + 32 + 4, 0x80000000u | 2u); // TME_CANCEL | TME_LEAVE
        g.Poke(kTrack + 32 + 8, kH1);
        g.Poke(kTrack + 48, 12);                   // bad cbSize
        g.Poke(kTrack + 48 + 4, 2);
        g.Poke(kTrack + 48 + 8, kH1);
        g.Poke(kTrack + 64 + 4, 0x40000000u);      // second TME_QUERY, fresh structure
        g.Poke(kTrack + 64 + 8, kH1);
        const uint32_t armed = g.Call("TrackMouseEvent", {kTrack});
        const uint32_t query = g.Call("TrackMouseEvent", {kTrack + 16});
        g.Pump(8);
        const uint32_t query_after = g.Call("TrackMouseEvent", {kTrack + 64});
        const uint32_t bad = g.Call("TrackMouseEvent", {kTrack + 48});
        const uint32_t bad_err = g.Error();
        Run r(g, [](macky::X86HybridExecutor& e) {
            e.PostHostWindowEvent(WM_MOUSEMOVE, 0, Pack(30, 40));
            e.PostHostWindowEvent(WM_MOUSELEAVE, 0, 0);
            e.PostHostWindowEvent(WM_MOUSELEAVE, 0, 0); // second leave: not tracked any more
            e.PostHostWindowEvent(WM_MOUSEMOVE, 0, Pack(31, 41));
            e.PostHostWindowEvent(WM_MOUSELEAVE, 0, 0);
        });
        CHECK(r.Res(armed) == 1 && r.Res(query) == 1 && r.Res(query_after) == 1);
        CHECK(r.Res(bad) == 0 && r.Res(bad_err) == 87u);
        r.ExpectMsgs({WM_MOUSEMOVE, WM_MOUSELEAVE, WM_MOUSEMOVE}, "mouse leave once");
        CHECK(r.Log(1).hwnd == kH1);
        CHECK(r.U32(kTrack + 16 + 4) == 2u && r.U32(kTrack + 16 + 8) == kH1);   // tracked while the pointer is inside
        CHECK(r.U32(kTrack + 64 + 4) == 0u && r.U32(kTrack + 64 + 8) == 0u); // nothing tracked after the leave
    }
    {   // Without a request the host's leave is dropped.
        Guest g;
        g.Register();
        g.Create(kWsVisible, 0, 0, 800, 600);
        g.Pump(4);
        Run r(g, [](macky::X86HybridExecutor& e) {
            e.PostHostWindowEvent(WM_MOUSEMOVE, 0, Pack(1, 1));
            e.PostHostWindowEvent(WM_MOUSELEAVE, 0, 0);
        });
        r.ExpectMsgs({WM_MOUSEMOVE}, "untracked leave");
    }
    {   // Asking while the pointer is already outside posts WM_MOUSELEAVE at once.
        Guest g;
        g.Register();
        g.Create(kWsVisible, 0, 0, 800, 600);
        g.Poke(kTrack, 16); g.Poke(kTrack + 4, 2); g.Poke(kTrack + 8, kH1);
        g.Pump(1);                                       // the host's leave is read (nobody tracks it)
        g.Call("TrackMouseEvent", {kTrack});
        g.Pump(3);
        Run r(g, [](macky::X86HybridExecutor& e) { e.PostHostWindowEvent(WM_MOUSELEAVE, 0, 0); });
        r.ExpectMsgs({WM_MOUSELEAVE}, "leave when already outside");
    }
    {   // TME_CANCEL removes the request: the host's leave produces nothing.
        Guest g;
        g.Register();
        g.Create(kWsVisible, 0, 0, 800, 600);
        g.Poke(kTrack, 16); g.Poke(kTrack + 4, 2); g.Poke(kTrack + 8, kH1);
        g.Poke(kTrack + 16, 16); g.Poke(kTrack + 16 + 4, 0x80000000u | 2u); g.Poke(kTrack + 16 + 8, kH1);
        g.Call("TrackMouseEvent", {kTrack});
        g.Call("TrackMouseEvent", {kTrack + 16});
        g.Pump(4);
        Run r(g, [](macky::X86HybridExecutor& e) {
            e.PostHostWindowEvent(WM_MOUSEMOVE, 0, Pack(1, 1));
            e.PostHostWindowEvent(WM_MOUSELEAVE, 0, 0);
        });
        r.ExpectMsgs({WM_MOUSEMOVE}, "cancelled leave");
    }
}

void TestMsgPointAndTime() {
    Guest g;
    g.Register();
    g.Create(kWsVisible, 100, 50, 800, 600);
    g.Pump(1);
    Run r(g, [](macky::X86HybridExecutor& e) { e.PostHostWindowEvent(WM_MOUSEMOVE, 0, Pack(30, 40)); });
    CHECK(r.U32(kMsg) == kH1 && r.U32(kMsg + 4) == WM_MOUSEMOVE && r.U32(kMsg + 12) == Pack(30, 40));
    CHECK(r.U32(kMsg + 20) == 130u && r.U32(kMsg + 24) == 90u); // MSG.pt in screen coordinates
}

// ---- DestroyWindow / WM_CLOSE -----------------------------------------------------------------
void TestDestroy() {
    Guest g;
    g.Poke(kPass, 1);
    g.Register();
    g.Create(kWsVisible, 0, 0, 800, 600);                        // H1
    g.Create(kWsChild | kWsVisible, 5, 5, 100, 100, kH1);        // H2, child of H1
    const uint32_t ok = g.Call("DestroyWindow", {kH1});
    const uint32_t is1 = g.Call("IsWindow", {kH1});
    const uint32_t is2 = g.Call("IsWindow", {kH2});
    const uint32_t again = g.Call("DestroyWindow", {kH1});
    const uint32_t again_err = g.Error();
    Run r(g);
    CHECK(r.Res(ok) == 1 && r.Res(is1) == 0 && r.Res(is2) == 0);
    CHECK(r.Res(again) == 0 && r.Res(again_err) == 1400u);
    // Hidden first, then it loses the activation and the focus (a visible top-level window is the active one,
    // as after CreateWindowEx(WS_VISIBLE) in Windows), then WM_DESTROY parent -> child, WM_NCDESTROY child -> parent.
    r.ExpectMsgs({WM_WINDOWPOSCHANGING, WM_WINDOWPOSCHANGED, WM_NCACTIVATE, WM_ACTIVATE, WM_KILLFOCUS, WM_DESTROY,
                  WM_DESTROY, WM_NCDESTROY, WM_NCDESTROY}, "DestroyWindow");
    CHECK(r.Log(0).hwnd == kH1 && (r.Log(1).flags & 0x80u)); // SWP_HIDEWINDOW
    CHECK(r.Log(2).wp == 0 && r.Log(3).wp == 0);             // WM_NCACTIVATE(FALSE), WA_INACTIVE
    CHECK(r.Log(5).hwnd == kH1 && r.Log(6).hwnd == kH2 && r.Log(7).hwnd == kH2 && r.Log(8).hwnd == kH1);
}

void TestCloseThroughDefWindowProc() {
    Guest g;
    g.Poke(kPass, 1);
    g.Register();
    g.Create(kWsVisible, 0, 0, 800, 600);
    const uint32_t r0 = g.Call("SendMessageA", {kH1, WM_CLOSE, 0, 0});
    const uint32_t gone = g.Call("IsWindow", {kH1});
    Run r(g);
    CHECK(r.Res(r0) == 0 && r.Res(gone) == 0);
    r.ExpectMsgs({WM_CLOSE, WM_WINDOWPOSCHANGING, WM_WINDOWPOSCHANGED, WM_NCACTIVATE, WM_ACTIVATE, WM_KILLFOCUS, WM_DESTROY,
                  WM_NCDESTROY}, "WM_CLOSE -> DefWindowProc");
}

// A window procedure that does not forward WM_CLOSE (the game's own exit dialog) keeps the window.
void TestCloseHandledByGame() {
    Guest g;
    g.Register();
    g.Create(kWsVisible, 0, 0, 800, 600);
    const uint32_t r0 = g.Call("SendMessageA", {kH1, WM_CLOSE, 0, 0});
    const uint32_t alive = g.Call("IsWindow", {kH1});
    Run r(g);
    CHECK(r.Res(r0) == 0 && r.Res(alive) == 1);
    r.ExpectMsgs({WM_CLOSE}, "WM_CLOSE not forwarded");
}

// ---- DefWindowProc ----------------------------------------------------------------------------
void TestDefWindowProc() {
    Guest g;
    g.Poke(kPass, 1);
    g.Register();
    g.Create(kWsVisible, 100, 50, 200, 100);
    const uint32_t in = g.Call("SendMessageA", {kH1, WM_NCHITTEST, 0, Pack(110, 60)});
    const uint32_t out = g.Call("SendMessageA", {kH1, WM_NCHITTEST, 0, Pack(5, 5)});
    const uint32_t len = g.Call("SendMessageA", {kH1, 0x0E, 0, 0});                      // WM_GETTEXTLENGTH
    const uint32_t txt = g.Call("SendMessageA", {kH1, WM_GETTEXT, 4, kBuf});             // truncated to 3 chars
    g.PokeStr(kStr, "Nuevo");
    g.Call("SendMessageA", {kH1, 0x0C, 0, kStr});                                        // WM_SETTEXT
    const uint32_t len2 = g.Call("SendMessageA", {kH1, 0x0E, 0, 0});
    const uint32_t create = g.Call("SendMessageA", {kH1, 0x01, 0, 0});                   // WM_CREATE
    const uint32_t nccreate = g.Call("SendMessageA", {kH1, 0x81, 0, 0});                 // WM_NCCREATE
    const uint32_t query = g.Call("SendMessageA", {kH1, 0x13, 0, 0});                    // WM_QUERYOPEN
    Run r(g);
    CHECK(r.Res(in) == 1 && r.Res(out) == 0);       // HTCLIENT / HTNOWHERE
    CHECK(r.Res(len) == 5u && r.Res(txt) == 3u && r.Res(len2) == 5u);
    char s[8] = {};
    CHECK(r.exec.ReadGuestBytes(kBuf, s, 4) && std::strcmp(s, "Tit") == 0);
    CHECK(r.Res(create) == 0 && r.Res(nccreate) == 1 && r.Res(query) == 1);
}

// WM_SYSCOMMAND defaults: SC_CLOSE sends WM_CLOSE; SC_MINIMIZE and SC_RESTORE change the state.
void TestSysCommand() {
    Guest g;
    g.Poke(kPass, 1);
    g.Register();
    g.Create(kWsVisible, 0, 0, 800, 600);
    g.Call("SendMessageA", {kH1, WM_SYSCOMMAND, 0xF020, 0}); // SC_MINIMIZE
    const uint32_t icon = g.Call("IsIconic", {kH1});
    g.Call("SendMessageA", {kH1, WM_SYSCOMMAND, 0xF120, 0}); // SC_RESTORE
    const uint32_t icon2 = g.Call("IsIconic", {kH1});
    g.Call("SendMessageA", {kH1, WM_SYSCOMMAND, 0xF060, 0}); // SC_CLOSE -> WM_CLOSE -> destroy
    const uint32_t gone = g.Call("IsWindow", {kH1});
    Run r(g);
    CHECK(r.Res(icon) == 1 && r.Res(icon2) == 0 && r.Res(gone) == 0);
    bool saw_close = false;
    for (uint32_t m : r.Msgs()) saw_close |= m == WM_CLOSE;
    CHECK(saw_close);
}

// ---- ShowWindow: minimize, maximize, restore ---------------------------------------------------
void TestMinimizeRestore() {
    macky::SetHostPrimaryDisplaySize(800, 600);
    Guest g;
    g.Poke(kPass, 1);
    g.Poke(kPlacement, 44); // WINDOWPLACEMENT.length: GetWindowPlacement fails without it
    g.Register();
    g.Create(kWsVisible, 100, 50, 640, 480);
    const uint32_t shown = g.Call("ShowWindow", {kH1, 6});                 // SW_MINIMIZE
    const uint32_t iconic = g.Call("IsIconic", {kH1});
    const uint32_t zoomed = g.Call("IsZoomed", {kH1});
    g.Call("GetWindowPlacement", {kH1, kPlacement});
    g.Call("GetWindowRect", {kH1, kRect});
    g.Call("GetClientRect", {kH1, kRect + 0x20});
    const uint32_t active = g.Call("GetActiveWindow", {});
    Run r(g);
    // CHANGING, CHANGED, WM_SIZE(SIZE_MINIMIZED, 0x0), WM_MOVE(-32000, -32000), then the deactivation.
    r.ExpectMsgs({WM_WINDOWPOSCHANGING, WM_WINDOWPOSCHANGED, WM_SIZE, WM_MOVE, WM_NCACTIVATE, WM_ACTIVATE, WM_ACTIVATEAPP, WM_KILLFOCUS},
                 "minimize");
    CHECK(r.Res(shown) == 1 && r.Res(iconic) == 1 && r.Res(zoomed) == 0 && r.Res(active) == 0);
    CHECK(r.Log(0).x == -32000 && r.Log(0).cx == 160 && r.Log(0).cy == 28);
    CHECK(r.Log(1).flags & SWP_STATECHANGED);
    CHECK(r.Log(2).wp == 1 && r.Log(2).lp == 0);
    CHECK(r.Log(3).lp == Pack(-32000, -32000));
    CHECK(r.Log(4).wp == 0 && r.Log(5).wp == 0x00010000u);                 // WA_INACTIVE with the minimized flag
    CHECK(r.Log(6).wp == 0);
    CHECK(r.U32(kPlacement) == 44u && r.U32(kPlacement + 8) == 2u);        // SW_SHOWMINIMIZED
    CHECK(r.U32(kPlacement + 12) == 0xFFFFFFFFu && r.U32(kPlacement + 28) == 100u && r.U32(kPlacement + 32) == 50u);
    CHECK(r.U32(kPlacement + 36) == 740u && r.U32(kPlacement + 40) == 530u); // the restored rectangle
    CHECK(static_cast<int32_t>(r.U32(kRect)) == -32000 && r.U32(kRect + 8) == static_cast<uint32_t>(-32000 + 160));
    CHECK(r.U32(kRect + 0x28) == 0u && r.U32(kRect + 0x2C) == 0u);          // empty client area
}

void TestRestoreAndMaximize() {
    macky::SetHostPrimaryDisplaySize(800, 600);
    Guest g;
    g.Poke(kPass, 1);
    g.Poke(kPlacement, 44); // WINDOWPLACEMENT.length: GetWindowPlacement fails without it
    g.Register();
    g.Create(kWsVisible, 100, 50, 640, 480);
    g.Call("ShowWindow", {kH1, 6});                                        // minimize ...
    const uint32_t restored = g.Call("ShowWindow", {kH1, 9});              // ... SW_RESTORE
    const uint32_t iconic = g.Call("IsIconic", {kH1});
    g.Call("GetWindowRect", {kH1, kRect});
    const uint32_t active = g.Call("GetActiveWindow", {});
    const uint32_t maxed = g.Call("ShowWindow", {kH1, 3});                 // SW_MAXIMIZE
    const uint32_t zoomed = g.Call("IsZoomed", {kH1});
    g.Call("GetWindowRect", {kH1, kRect + 0x10});
    g.Call("GetWindowPlacement", {kH1, kPlacement});
    g.Call("ShowWindow", {kH1, 9});                                        // back to normal
    g.Call("GetWindowRect", {kH1, kRect + 0x20});
    Run r(g);
    CHECK(r.Res(restored) == 1 && r.Res(iconic) == 0 && r.Res(active) == kH1 && r.Res(maxed) == 1 && r.Res(zoomed) == 1);
    CHECK(r.U32(kRect) == 100u && r.U32(kRect + 8) == 740u);
    // Restore: CHANGING, CHANGED, SIZE(SIZE_RESTORED, 640x480), MOVE(100, 50), ACTIVATEAPP(1), NCACTIVATE(1), ACTIVATE(1), SETFOCUS.
    const uint32_t base = 8;
    CHECK(r.Log(base + 0).msg == WM_WINDOWPOSCHANGING && r.Log(base + 1).msg == WM_WINDOWPOSCHANGED);
    CHECK(r.Log(base + 2).msg == WM_SIZE && r.Log(base + 2).wp == 0 && r.Log(base + 2).lp == Pack(640, 480));
    CHECK(r.Log(base + 3).msg == WM_MOVE && r.Log(base + 3).lp == Pack(100, 50));
    CHECK(r.Log(base + 4).msg == WM_ACTIVATEAPP && r.Log(base + 4).wp == 1);
    CHECK(r.Log(base + 5).msg == WM_NCACTIVATE && r.Log(base + 5).wp == 1);
    CHECK(r.Log(base + 6).msg == WM_ACTIVATE && r.Log(base + 6).wp == 1);
    CHECK(r.Log(base + 7).msg == WM_SETFOCUS);
    // Maximize: the window takes the desktop and WM_SIZE says SIZE_MAXIMIZED.
    CHECK(r.Log(base + 10).msg == WM_SIZE && r.Log(base + 10).wp == 2 && r.Log(base + 10).lp == Pack(800, 600));
    CHECK(r.U32(kRect + 0x10) == 0u && r.U32(kRect + 0x18) == 800u && r.U32(kRect + 0x1C) == 600u);
    CHECK(r.U32(kPlacement + 8) == 3u && r.U32(kPlacement + 28) == 100u && r.U32(kPlacement + 36) == 740u);
    CHECK(r.U32(kRect + 0x20) == 100u && r.U32(kRect + 0x28) == 740u && r.U32(kRect + 0x2C) == 530u);
}

// A hidden window shown with SW_SHOW keeps the messages it always got.
void TestShowHide() {
    Guest g;
    g.Poke(kPass, 0);
    g.Register();
    g.Create(0, 0, 0, 320, 200);                       // hidden
    const uint32_t was_hidden = g.Call("ShowWindow", {kH1, 5});
    const uint32_t vis = g.Call("IsWindowVisible", {kH1});
    const uint32_t was_visible = g.Call("ShowWindow", {kH1, 0});
    const uint32_t vis2 = g.Call("IsWindowVisible", {kH1});
    const uint32_t bad = g.Call("ShowWindow", {0x999990, 5});
    Run r(g);
    CHECK(r.Res(was_hidden) == 0 && r.Res(vis) == 1 && r.Res(was_visible) == 1 && r.Res(vis2) == 0 && r.Res(bad) == 0);
    r.ExpectMsgs({WM_SHOWWINDOW, WM_ACTIVATEAPP, WM_NCACTIVATE, WM_ACTIVATE, WM_SETFOCUS, WM_SIZE, WM_MOVE, WM_SHOWWINDOW}, "show/hide");
    CHECK(r.Log(0).wp == 1 && r.Log(7).wp == 0);
    CHECK(r.Log(5).wp == 0 && r.Log(5).lp == Pack(320, 200));
}

// ---- SetActiveWindow ---------------------------------------------------------------------------
void TestSetActiveWindow() {
    Guest g;
    g.Register();
    g.Create(kWsVisible, 0, 0, 320, 200);   // H1
    g.Create(kWsVisible, 0, 0, 320, 200);   // H2
    const uint32_t prev = g.Call("SetActiveWindow", {kH2});
    const uint32_t cur = g.Call("GetActiveWindow", {});
    const uint32_t again = g.Call("SetActiveWindow", {kH2});
    const uint32_t bad = g.Call("SetActiveWindow", {0x999990});
    const uint32_t bad_err = g.Error();
    Run r(g);
    CHECK(r.Res(prev) == kH1 && r.Res(cur) == kH2 && r.Res(again) == kH2);
    CHECK(r.Res(bad) == 0 && r.Res(bad_err) == 1400u);
    r.ExpectMsgs({WM_NCACTIVATE, WM_ACTIVATE, WM_KILLFOCUS, WM_NCACTIVATE, WM_ACTIVATE, WM_SETFOCUS}, "SetActiveWindow");
    CHECK(r.Log(0).hwnd == kH1 && r.Log(0).wp == 0);
    CHECK(r.Log(1).hwnd == kH1 && r.Log(1).wp == 0 && r.Log(1).lp == kH2);          // WA_INACTIVE, other = new
    CHECK(r.Log(2).hwnd == kH1 && r.Log(2).wp == kH2);
    CHECK(r.Log(3).hwnd == kH2 && r.Log(3).wp == 1);
    CHECK(r.Log(4).hwnd == kH2 && r.Log(4).wp == 1 && r.Log(4).lp == kH1);          // WA_ACTIVE, other = old
    CHECK(r.Log(5).hwnd == kH2 && r.Log(5).wp == kH1);
}

// ---- the rest -----------------------------------------------------------------------------------
void TestRegisterWindowMessage() {
    Guest g;
    g.PokeStr(kStr, "Foo");
    g.PokeStr(kStr + 16, "fOO");
    g.PokeStr(kStr + 32, "Bar");
    g.PokeStr(kStr + 48, "");
    const uint32_t a = g.Call("RegisterWindowMessageA", {kStr});
    const uint32_t b = g.Call("RegisterWindowMessageA", {kStr + 16});
    const uint32_t c = g.Call("RegisterWindowMessageA", {kStr + 32});
    const uint32_t d = g.Call("RegisterWindowMessageA", {kStr + 32});
    const uint32_t e = g.Call("RegisterWindowMessageA", {kStr + 48});
    const uint32_t e_err = g.Error();
    Run r(g);
    CHECK(r.Res(a) >= 0xC000u && r.Res(a) <= 0xFFFFu);
    CHECK(r.Res(b) == r.Res(a));                       // names compare ignoring case
    CHECK(r.Res(c) == r.Res(a) + 1 && r.Res(d) == r.Res(c));
    CHECK(r.Res(e) == 0 && r.Res(e_err) == 87u);
}

void TestGetClassInfo() {
    Guest g;
    g.Poke(kWndClass, 0x8);              // CS_DBLCLKS
    g.Poke(kWndClass + 8, 3);            // cbClsExtra
    g.Poke(kWndClass + 12, 12);          // cbWndExtra
    g.Poke(kWndClass + 16, 0x400000);    // hInstance
    g.Poke(kWndClass + 20, 0x1111);      // hIcon
    g.Poke(kWndClass + 24, 0x2222);      // hCursor
    g.Poke(kWndClass + 28, 0x3333);      // hbrBackground
    g.PokeStr(kStr, "NoSuchClass");
    const uint32_t atom = g.Call("RegisterClassA", {kWndClass});
    const uint32_t ok = g.Call("GetClassInfoA", {0x400000, kClassName, kClassOut});
    const uint32_t wrong_inst = g.Call("GetClassInfoA", {0x500000, kClassName, kClassOut + 0x40});
    const uint32_t wrong_err = g.Error();
    const uint32_t unknown = g.Call("GetClassInfoA", {0x400000, kStr, kClassOut + 0x40});
    const uint32_t unknown_err = g.Error();
    Run r(g);
    CHECK(r.Res(ok) == r.Res(atom) && r.Res(ok) != 0);
    CHECK(r.U32(kClassOut) == 0x8u && r.U32(kClassOut + 4) == kProcBase && r.U32(kClassOut + 8) == 3u && r.U32(kClassOut + 12) == 12u);
    CHECK(r.U32(kClassOut + 16) == 0x400000u && r.U32(kClassOut + 20) == 0x1111u && r.U32(kClassOut + 24) == 0x2222u &&
          r.U32(kClassOut + 28) == 0x3333u);
    CHECK(r.U32(kClassOut + 36) == 0u); // lpszClassName is left alone
    CHECK(r.Res(wrong_inst) == 0 && r.Res(wrong_err) == 1411u);
    CHECK(r.Res(unknown) == 0 && r.Res(unknown_err) == 1411u);
}

void TestAncestorsAndDesktop() {
    macky::SetHostPrimaryDisplaySize(800, 600);
    Guest g;
    g.Register();
    g.Create(kWsVisible, 10, 20, 320, 200);                      // H1
    g.Create(kWsChild | kWsVisible, 5, 5, 50, 50, kH1);          // H2
    g.Create(kWsChild | kWsVisible, 1, 1, 10, 10, kH2);          // H3
    const uint32_t desk = g.Call("GetDesktopWindow", {});
    const uint32_t p1 = g.Call("GetAncestor", {kH1, 1});
    const uint32_t r1 = g.Call("GetAncestor", {kH1, 2});
    const uint32_t p3 = g.Call("GetAncestor", {kH3, 1});
    const uint32_t r3 = g.Call("GetAncestor", {kH3, 2});
    const uint32_t o3 = g.Call("GetAncestor", {kH3, 3});
    const uint32_t pd = g.Call("GetAncestor", {kDesktop, 1});
    const uint32_t bad = g.Call("GetAncestor", {0x999990, 1});
    const uint32_t isw = g.Call("IsWindow", {kDesktop});
    g.Call("GetWindowRect", {kDesktop, kRect});
    Run r(g);
    CHECK(r.Res(desk) == kDesktop && r.Res(p1) == kDesktop && r.Res(r1) == kH1);
    CHECK(r.Res(p3) == kH2 && r.Res(r3) == kH1 && r.Res(o3) == kH1);
    CHECK(r.Res(pd) == 0 && r.Res(bad) == 0 && r.Res(isw) == 1);
    CHECK(r.U32(kRect) == 0u && r.U32(kRect + 4) == 0u && r.U32(kRect + 8) == 800u && r.U32(kRect + 12) == 600u);
}

void TestWindowPlacementErrors() {
    Guest g;
    g.Register();
    g.Create(kWsVisible, 10, 20, 320, 200);
    g.Poke(kPlacement, 40);                                       // wrong length
    g.Poke(kPlacement + 0x40, 44);
    const uint32_t bad = g.Call("GetWindowPlacement", {kH1, kPlacement});
    const uint32_t bad_err = g.Error();
    const uint32_t ok = g.Call("GetWindowPlacement", {kH1, kPlacement + 0x40});
    Run r(g);
    CHECK(r.Res(bad) == 0 && r.Res(bad_err) == 87u);
    CHECK(r.Res(ok) == 1 && r.U32(kPlacement + 0x40 + 8) == 1u);   // SW_SHOWNORMAL
    CHECK(r.U32(kPlacement + 0x40 + 28) == 10u && r.U32(kPlacement + 0x40 + 36) == 330u && r.U32(kPlacement + 0x40 + 40) == 220u);
}

void TestCapture() {
    Guest g;
    g.Poke(kPass, 0);
    g.Register();
    g.Create(kWsVisible, 0, 0, 320, 200);   // H1
    g.Create(kWsVisible, 0, 0, 320, 200);   // H2
    const uint32_t none = g.Call("GetCapture", {});
    const uint32_t first = g.Call("SetCapture", {kH1});
    const uint32_t second = g.Call("SetCapture", {kH2});
    const uint32_t cur = g.Call("GetCapture", {});
    const uint32_t rel = g.Call("ReleaseCapture", {});
    const uint32_t after = g.Call("GetCapture", {});
    const uint32_t bad = g.Call("SetCapture", {0x999990});
    Run r(g);
    CHECK(r.Res(none) == 0 && r.Res(first) == 0 && r.Res(second) == kH1 && r.Res(cur) == kH2);
    CHECK(r.Res(rel) == 1 && r.Res(after) == 0 && r.Res(bad) == 0);
    r.ExpectMsgs({WM_CAPTURECHANGED, WM_CAPTURECHANGED}, "capture");
    CHECK(r.Log(0).hwnd == kH1 && r.Log(0).wp == 0 && r.Log(0).lp == kH2);   // H1 loses it to H2
    CHECK(r.Log(1).hwnd == kH2 && r.Log(1).lp == 0);                          // released
}

// While a window has the capture the host's mouse messages go to it.
void TestCaptureRoutesMouse() {
    Guest g;
    g.Register();
    g.Create(kWsVisible, 0, 0, 320, 200);   // H1
    g.Create(kWsVisible, 0, 0, 320, 200);   // H2
    g.Call("SetCapture", {kH2});
    g.Pump(2);
    Run r(g, [](macky::X86HybridExecutor& e) { e.PostHostWindowEvent(WM_MOUSEMOVE, 0, Pack(3, 4)); });
    r.ExpectMsgs({WM_MOUSEMOVE}, "captured mouse");
    CHECK(r.Log(0).hwnd == kH2);
}

} // namespace

int main() {
    TestMoveAndSetWindowPos();
    TestSetWindowPosFlags();
    TestChangingCanEdit();
    TestMouseLeave();
    TestMsgPointAndTime();
    TestDestroy();
    TestCloseThroughDefWindowProc();
    TestCloseHandledByGame();
    TestDefWindowProc();
    TestSysCommand();
    TestMinimizeRestore();
    TestRestoreAndMaximize();
    TestShowHide();
    TestSetActiveWindow();
    TestRegisterWindowMessage();
    TestGetClassInfo();
    TestAncestorsAndDesktop();
    TestWindowPlacementErrors();
    TestCapture();
    TestCaptureRoutesMouse();
    std::puts("[test_x86_shims_wnd] OK");
    return 0;
}
