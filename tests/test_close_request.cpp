// Close-request policy: first request posts WM_CLOSE, double request / stalled pump / signal force. No UI.
#include "macky/close_request.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                            \
        }                                                                            \
    } while (0)

using namespace macky;
using A = CloseRequestPolicy::Action;

int main() {
    CHECK(kWmClose == 0x10u);
    {   // healthy guest: first request posts, a second one within 3 s forces
        CloseRequestPolicy p;
        uint64_t pump = 0;
        for (uint64_t t = 0; t <= 5000; t += 100) CHECK(p.Tick(t, ++pump) == A::None);
        CHECK(p.OnCloseRequest(5000, ++pump) == A::PostClose);
        CHECK(p.Tick(6000, ++pump) == A::None);
        CHECK(p.OnCloseRequest(7900, ++pump) == A::ForceQuit);
        CHECK(p.Forced());
        CHECK(p.OnCloseRequest(8000, ++pump) == A::None); // already forcing
    }
    {   // second request after the window (3 s): posts again (the game's dialog may have been cancelled)
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        CHECK(p.OnCloseRequest(3001, ++pump) == A::PostClose);
        CHECK(!p.Forced());
    }
    {   // guest not pumping when the user asks: force at once
        CloseRequestPolicy p;
        CHECK(p.Tick(0, 10) == A::None);
        CHECK(p.Tick(2000, 10) == A::None);
        CHECK(p.OnCloseRequest(3000, 10) == A::ForceQuit);
    }
    {   // pump stops after the close was posted: Tick forces
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        CHECK(p.Tick(1000, pump) == A::None);
        CHECK(p.Tick(2600, pump) == A::ForceQuit);
        CHECK(p.Tick(2700, pump) == A::None);
    }
    {   // the posted close expired (user cancelled the game's dialog): a later stall is not our business
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        for (uint64_t t = 100; t <= 12000; t += 100) CHECK(p.Tick(t, ++pump) == A::None);
        CHECK(p.Tick(16000, pump) == A::None);
        CHECK(!p.Forced());
    }
    {   // signal: forces once
        CloseRequestPolicy p;
        CHECK(p.OnSignal() == A::ForceQuit);
        CHECK(p.OnSignal() == A::None);
    }
    {   // SIGTERM sets the flag
        CHECK(!TerminationRequested());
        InstallTerminationSignals();
        std::raise(SIGTERM);
        CHECK(TerminationRequested());
    }
    return 0;
}
