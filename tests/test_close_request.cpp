// Close-request policy: the first request always posts WM_CLOSE; nothing is forced without the user's
// answer in the dialog (or a signal); every close text exists in every language.
#include "macky/close_request.hpp"
#include "macky/locale.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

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
    {   // slow game (the original bug): pumps rarely but is alive; first request posts, nothing is forced
        CloseRequestPolicy p;
        uint64_t pump = 0;
        for (uint64_t t = 0; t < 60000; t += 1600) CHECK(p.Tick(t, ++pump) == A::None);  // ~0.6 fps
        CHECK(p.OnCloseRequest(60000, ++pump) == A::PostClose);
        CHECK(!p.Forced());
    }
    {   // game stalled >2.5 s before the first request: still posts (first request always posts)
        CloseRequestPolicy p;
        CHECK(p.Tick(0, 10) == A::None);
        CHECK(p.OnCloseRequest(9000, 10) == A::PostClose);
    }
    {   // the game's own save prompt stays open 60 s with pumping: our dialog never appears
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        for (uint64_t t = 16; t <= 60000; t += 16) CHECK(p.Tick(t, ++pump) == A::None);
        CHECK(!p.Forced() && !p.Asking());
    }
    {   // cancel the game's prompt, ask again later: WM_CLOSE again (not our dialog)
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        for (uint64_t t = 16; t <= 40000; t += 16) CHECK(p.Tick(t, ++pump) == A::None);
        CHECK(p.OnCloseRequest(40000, ++pump) == A::PostClose);
        for (uint64_t t = 40016; t <= 90000; t += 16) CHECK(p.Tick(t, ++pump) == A::None);
        CHECK(p.OnCloseRequest(90000, ++pump) == A::PostClose);
    }
    {   // click burst under 500 ms is one request; clicks while the game is alive never force
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(1000, ++pump) == A::PostClose);
        CHECK(p.OnCloseRequest(1100, ++pump) == A::None);
        CHECK(p.OnCloseRequest(1300, ++pump) == A::None);
        CHECK(p.OnCloseRequest(1450, ++pump) == A::None);  // 450 ms after the last one: same burst
        CHECK(p.OnCloseRequest(2200, ++pump) == A::PostClose);  // separate request, 2 of 3
        CHECK(!p.Forced() && !p.Asking());
    }
    {   // emergency exit: alive game ignoring WM_CLOSE, 3 separate requests in 10 s
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        CHECK(p.OnCloseRequest(1000, ++pump) == A::PostClose);
        CHECK(p.OnCloseRequest(2000, ++pump) == A::AskUser);
        CHECK(p.OnCloseRequest(2100, ++pump) == A::None);       // dialog open
        CHECK(p.Tick(3000, ++pump) == A::None);                  // alive: not dismissed (not a stall dialog)
        CHECK(p.OnDialogAnswer(3500, false, false) == A::None);
        CHECK(!p.Forced());
        // three requests spread over more than 10 s do not ask
        CloseRequestPolicy q;
        CHECK(q.OnCloseRequest(0, ++pump) == A::PostClose);
        CHECK(q.OnCloseRequest(6000, ++pump) == A::PostClose);
        CHECK(q.OnCloseRequest(12000, ++pump) == A::PostClose);
    }
    {   // game stops reading messages after the close: after 10 s without progress asks once; wait restarts
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        CHECK(p.Tick(10000, pump) == A::None);
        CHECK(p.Tick(10001, pump) == A::AskUser);
        CHECK(p.Tick(10100, pump) == A::None);  // dialog open
        CHECK(p.OnDialogAnswer(12000, false, false) == A::None);
        CHECK(p.Tick(21000, pump) == A::None);  // count restarted at 12000
        CHECK(p.Tick(22001, pump) == A::AskUser);
        CHECK(!p.Forced());
    }
    {   // a game that kept reading messages took the close: a later stall (saving, a long load) never asks by itself
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        for (uint64_t t = 2000; t <= 8000; t += 2000) CHECK(p.Tick(t, ++pump) == A::None);  // slow but alive
        CHECK(p.Tick(18001, pump) == A::None);
        CHECK(p.Tick(90000, pump) == A::None);
        CHECK(p.OnCloseRequest(90500, pump) == A::PostClose);  // a new request does count again
        CHECK(p.Tick(100501, pump) == A::AskUser);
    }
    {   // fast game, close cancelled in its own dialog, long load half an hour later
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        for (uint64_t t = 16; t <= 5000; t += 16) CHECK(p.Tick(t, ++pump) == A::None);
        CHECK(p.Tick(1800000, pump) == A::None);
    }
    {   // user asks again with the pump stopped >2.5 s and a WM_CLOSE unpicked: asks, never forces
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        CHECK(p.Tick(1000, pump) == A::None);
        CHECK(p.OnCloseRequest(2000, pump) == A::PostClose);   // stopped only 2 s: posts again
        CHECK(p.OnCloseRequest(3000, pump) == A::AskUser);     // stopped 3 s with a close unpicked
        CHECK(!p.Forced());
    }
    {   // stalled before any close was posted never asks by itself
        CloseRequestPolicy p;
        CHECK(p.Tick(0, 5) == A::None);
        CHECK(p.Tick(120000, 5) == A::None);
    }
    {   // the game revives while a stall dialog is open: dismissed, nothing forced, and a later answer is moot
        CloseRequestPolicy p;
        uint64_t pump = 0;
        CHECK(p.OnCloseRequest(0, ++pump) == A::PostClose);
        CHECK(p.Tick(10001, pump) == A::AskUser);
        CHECK(p.Tick(11000, pump) == A::None);
        CHECK(p.Tick(12000, ++pump) == A::DismissAsk);
        CHECK(!p.Asking() && !p.Forced());
        CHECK(p.OnDialogAnswer(12100, true, false) == A::None);  // stale answer
        CHECK(!p.Forced());
        CHECK(p.Tick(40000, ++pump) == A::None);
    }
    {   // the user chooses to quit without saving
        CloseRequestPolicy p;
        CHECK(p.OnCloseRequest(0, 1) == A::PostClose);
        CHECK(p.Tick(10001, 1) == A::AskUser);
        CHECK(p.OnDialogAnswer(11000, true, false) == A::ForceQuit);
        CHECK(p.Forced());
        CHECK(p.OnCloseRequest(12000, 1) == A::None);
        CHECK(p.OnSignal() == A::None);
    }
    {   // late answer: the game took the close while the dialog was open (it exited), nothing is forced
        CloseRequestPolicy p;
        CHECK(p.OnCloseRequest(0, 1) == A::PostClose);
        CHECK(p.Tick(10001, 1) == A::AskUser);
        CHECK(p.OnDialogAnswer(10500, true, true) == A::None);
        CHECK(!p.Forced());
    }
    {   // custom pending time
        CloseRequestPolicy::Config c;
        c.pending_ms = 100;
        CloseRequestPolicy p(c);
        CHECK(p.OnCloseRequest(0, 1) == A::PostClose);
        CHECK(p.Tick(101, 1) == A::AskUser);
    }
    {   // signal: forces once, even with a dialog open or before any request
        CloseRequestPolicy p;
        CHECK(p.OnSignal() == A::ForceQuit);
        CHECK(p.OnSignal() == A::None);
        CloseRequestPolicy q;
        CHECK(q.OnCloseRequest(0, 1) == A::PostClose);
        CHECK(q.Tick(10001, 1) == A::AskUser);
        CHECK(q.OnSignal() == A::ForceQuit);
        CHECK(q.OnDialogAnswer(10500, false, false) == A::None);
        CHECK(q.Forced());
    }
    {   // SIGTERM sets the flag
        CHECK(!TerminationRequested());
        InstallTerminationSignals();
        std::raise(SIGTERM);
        CHECK(TerminationRequested());
    }
    {   // the four dialog texts exist in all 22 languages, are not empty, and the title takes the game name
        namespace fs = std::filesystem;
        const char* langs[] = {"en", "en-GB", "es", "fr", "de", "it", "nl", "pt-BR", "pt-PT", "pl", "ru", "sv",
                               "nb", "da", "fi", "cs", "hu", "ja", "ko", "zh-Hans", "zh-Hant", "th"};
        const char* keys[] = {"macky.close.title", "macky.close.body", "macky.close.wait", "macky.close.force"};
        const fs::path dir = fs::path(MACKY_CORE_SOURCE_DIR) / "locale";
        for (const char* lang : langs) {
            std::ifstream in(dir / (std::string(lang) + ".strings"));
            CHECK(in.good());
            std::string content((std::istreambuf_iterator<char>(in)), {});
            for (const char* key : keys) {
                const std::string needle = std::string("\n") + key + " = ";
                const size_t at = content.find(needle);
                CHECK(at != std::string::npos);
                const size_t end = content.find('\n', at + 1);
                const std::string value = content.substr(at + needle.size(), end - at - needle.size());
                CHECK(!value.empty());
                if (std::string(key) == "macky.close.title") CHECK(value.find("{0}") != std::string::npos);
            }
        }
    }
    return 0;
}
