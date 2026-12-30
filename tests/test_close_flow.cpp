// Guest adapters (game_guest.hpp), GuestInput over a fake guest (game_input.hpp) and the close flow
// (close_flow.hpp) with every side effect injected: the stall -> ask -> force -> exit deadline path without a
// window or a game.
#include "macky/close_flow.hpp"
#include "macky/game_guest.hpp"
#include "macky/game_input.hpp"
#include "macky/host_dialog.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_user32_windows.hpp"

#include <SDL2/SDL.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using macky::CloseFlow;
using macky::game::Guest;

namespace {

struct Posted {
    uint32_t message, wparam, lparam;
};

struct FakeGuest : Guest {
    std::vector<Posted> posted;
    std::vector<std::pair<uint32_t, bool>> toggles;
    uint64_t pump = 0;
    int stops = 0;
    void PostWindowMessage(uint32_t m, uint32_t w, uint32_t l) override { posted.push_back({m, w, l}); }
    uint64_t MessagePumpCount() const override { return pump; }
    void RequestStop() override { ++stops; }
    void SetKeyToggle(uint32_t vk, bool on) override { toggles.emplace_back(vk, on); }
};

// Every CloseFlow hook, counted.
struct CloseHarness {
    uint64_t now = 0;
    int flushes = 0, exits = 0, discards = 0, dialogs = 0;
    int answer = 0; // what the open dialog's poll returns
    std::vector<std::string> lines;

    CloseFlow::Options Options() {
        CloseFlow::Options o;
        o.game_title = "Test";
        o.install_signal_handlers = false;
        o.now_ms = [this] { return now; };
        o.flush = [this] { ++flushes; };
        o.exit_now = [this] { ++exits; };
        o.discard_pending_quits = [this] { ++discards; };
        o.log = [this](const std::string& l) { lines.push_back(l); };
        o.open_dialog = [this]() -> std::function<int()> {
            ++dialogs;
            return [this] { return answer; };
        };
        return o;
    }
};

// Ticks every 500 ms with the pump frozen until the question opens (pending_ms = 10 s by default).
void StallUntilAsked(CloseFlow& flow, CloseHarness& h, FakeGuest& g) {
    for (int i = 0; i < 40 && !flow.DialogOpen(); ++i) {
        h.now += 500;
        flow.Tick(&g, false);
    }
    assert(flow.DialogOpen() && h.dialogs == 1);
}

void TestAliveGameDecides() {
    CloseHarness h;
    CloseFlow flow(h.Options());
    FakeGuest g;
    flow.OnQuitEvent(&g);
    assert(g.posted.size() == 1 && g.posted[0].message == macky::kWmClose);
    // The game keeps reading messages (its own "quit?" dialog is up): never asked, never forced.
    for (int i = 0; i < 100; ++i) {
        h.now += 500;
        ++g.pump;
        flow.Tick(&g, false);
    }
    assert(h.dialogs == 0 && g.stops == 0 && h.flushes == 0 && !flow.UserQuit());
    std::puts("alive game decides OK");
}

void TestStalledGameForcedThenDeadline() {
    CloseHarness h;
    CloseFlow flow(h.Options());
    FakeGuest g;
    flow.Tick(&g, false);
    flow.OnQuitEvent(&g);
    StallUntilAsked(flow, h, g);
    h.answer = macky::kIdAbort; // "close without saving"
    h.now += 100;
    flow.Tick(&g, false);
    assert(!flow.DialogOpen() && flow.UserQuit());
    assert(h.flushes == 1 && g.stops == 1 && h.discards >= 1 && h.exits == 0);
    h.now += 14000; // still inside the 15 s deadline
    flow.Tick(&g, false);
    assert(h.exits == 0);
    h.now += 2000; // the executor never stopped
    flow.Tick(&g, false);
    assert(h.exits == 1 && h.flushes == 2);
    h.now += 1000; // a returning exit hook is not called twice
    flow.Tick(&g, false);
    assert(h.exits == 1);
    std::puts("stall -> ask -> force -> exit deadline OK");
}

void TestKeepWaiting() {
    CloseHarness h;
    CloseFlow flow(h.Options());
    FakeGuest g;
    flow.OnQuitEvent(&g);
    StallUntilAsked(flow, h, g);
    h.answer = macky::kIdCancel; // "keep waiting"
    h.now += 100;
    flow.Tick(&g, false);
    assert(!flow.DialogOpen() && !flow.UserQuit() && g.stops == 0 && h.flushes == 0 && h.discards == 1);
    std::puts("keep waiting OK");
}

void TestGameRecoversWhileAsking() {
    CloseHarness h;
    CloseFlow flow(h.Options());
    FakeGuest g;
    flow.OnQuitEvent(&g);
    StallUntilAsked(flow, h, g);
    h.now += 500;
    ++g.pump; // reads messages again: the question closes by itself
    flow.Tick(&g, false);
    assert(!flow.DialogOpen() && !flow.UserQuit() && g.stops == 0 && h.discards == 1);
    std::puts("question dismissed when the game recovers OK");
}

void TestCloseWhileLoading() {
    CloseHarness h;
    CloseFlow flow(h.Options());
    flow.OnQuitEvent(static_cast<Guest*>(nullptr));
    assert(flow.UserQuit() && h.flushes == 1);
    flow.Tick(static_cast<Guest*>(nullptr), false);
    FakeGuest g; // the executor appears later: the pending stop reaches it once
    flow.Tick(&g, false);
    flow.Tick(&g, false);
    assert(g.stops == 1);
    std::puts("close while loading OK");
}

void TestForceQuitFromScript() {
    CloseHarness h;
    CloseFlow flow(h.Options());
    FakeGuest g;
    flow.ForceQuit("script");
    flow.Tick(&g, false);
    assert(g.stops == 1 && flow.UserQuit() && h.flushes == 1);
    assert(!h.lines.empty() && h.lines[0] == "forced close: script");
    std::puts("forced close from a script OK");
}

void TestGuestInputFocus() {
    macky::game::GuestInput input;
    FakeGuest g;
    SDL_Event e{};
    e.type = SDL_WINDOWEVENT;
    e.window.event = SDL_WINDOWEVENT_FOCUS_GAINED;
    assert(input.OnEvent(e, g, {}));
    assert(g.posted.size() == 1 && g.posted[0].message == 0x001Cu && g.posted[0].wparam == 1u); // WM_ACTIVATEAPP
    assert(g.toggles.size() == 2); // Caps and Num Lock synced
    e.window.event = SDL_WINDOWEVENT_LEAVE;
    assert(input.OnEvent(e, g, {}));
    assert(g.posted.back().message == 0x02A3u); // WM_MOUSELEAVE

    macky::game::PostClick(g, 10, 20, 1);
    const size_t n = g.posted.size();
    assert(g.posted[n - 3].message == 0x0200u && g.posted[n - 2].message == 0x0204u && g.posted[n - 1].message == 0x0205u);
    assert(g.posted[n - 2].lparam == ((20u << 16) | 10u));
    std::puts("guest input OK");
}

void TestX64Guest() {
    macky::X64HybridExecutor ex;
    assert(ex.Reset());
    {
        macky::game::X64Guest early(ex); // no window shims yet: dropped, counter 0
        early.PostWindowMessage(0x0100u, 0x41u, 0u);
        assert(early.MessagePumpCount() == 0);
    }
    auto w = macky::RegisterX64User32WindowShims(ex);
    macky::game::X64Guest guest(ex);
    assert(!w->input.Pending());
    guest.PostWindowMessage(macky::kWmClose, 0u, 0u);
    assert(w->input.Pending());
    std::vector<macky::win32wnd::HostInput::Event> ev;
    w->input.Drain(ev);
    assert(ev.size() == 1 && ev[0].message == macky::kWmClose);
    w->NoteMessagePump();
    assert(guest.MessagePumpCount() == 1);

    // RequestStop from another thread ends a guest that spins forever (jmp $), cleanly.
    constexpr uint64_t kCode = 0x140001000ull;
    assert(ex.MapRegion(kCode, 0x1000, "code"));
    const uint8_t spin[] = {0xEB, 0xFE};
    assert(ex.WriteMem(kCode, spin, sizeof(spin)));
    std::thread stopper([&guest] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        guest.RequestStop();
    });
    const macky::X64RunResult r = ex.Run(kCode, 0);
    stopper.join();
    assert(r.reason == macky::X64StopReason::HostStop);
    assert(std::string(macky::X64StopReasonName(r.reason)) == "HostStop");
    assert(ex.StopRequested());
    assert(ex.Reset() && !ex.StopRequested()); // Reset clears it
    std::puts("x64 guest OK");
}

} // namespace

int main() {
    TestAliveGameDecides();
    TestStalledGameForcedThenDeadline();
    TestKeepWaiting();
    TestGameRecoversWhileAsking();
    TestCloseWhileLoading();
    TestForceQuitFromScript();
    TestGuestInputFocus();
    TestX64Guest();
    std::puts("test_close_flow: ok");
    return 0;
}
