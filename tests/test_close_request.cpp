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
    {   // slow game (was the bug): first request posts, nothing is forced by time
        CloseRequestPolicy p;
        CHECK(p.OnCloseRequest(60000) == A::PostClose);
        CHECK(p.Tick(61000) == A::None);
        CHECK(!p.Forced());
    }
    {   // quick second click: asks, never forces
        CloseRequestPolicy p;
        CHECK(p.OnCloseRequest(0) == A::PostClose);
        CHECK(p.OnCloseRequest(500) == A::AskUser);
        CHECK(!p.Forced() && p.Asking());
        CHECK(p.OnCloseRequest(700) == A::None);   // dialog already open: no second dialog
        CHECK(p.Tick(20000) == A::None);
    }
    {   // game does not take the close in 10 s: asks once; "wait" does not loop
        CloseRequestPolicy p;
        CHECK(p.OnCloseRequest(0) == A::PostClose);
        CHECK(p.Tick(10000) == A::None);
        CHECK(p.Tick(10001) == A::AskUser);
        CHECK(p.Tick(10100) == A::None);           // dialog open
        CHECK(p.OnDialogAnswer(false, false) == A::None);
        for (uint64_t t = 11000; t < 200000; t += 1000) CHECK(p.Tick(t) == A::None);  // no loop
        CHECK(p.OnCloseRequest(200000) == A::AskUser);  // asks again only when the user asks again
        CHECK(p.OnDialogAnswer(false, false) == A::None);
        CHECK(!p.Forced());
    }
    {   // the user chooses to quit without saving
        CloseRequestPolicy p;
        CHECK(p.OnCloseRequest(0) == A::PostClose);
        CHECK(p.OnCloseRequest(100) == A::AskUser);
        CHECK(p.OnDialogAnswer(true, false) == A::ForceQuit);
        CHECK(p.Forced());
        CHECK(p.OnCloseRequest(200) == A::None);
        CHECK(p.OnSignal() == A::None);
    }
    {   // late answer: the game took the close while the dialog was open, nothing is forced
        CloseRequestPolicy p;
        CHECK(p.OnCloseRequest(0) == A::PostClose);
        CHECK(p.Tick(10001) == A::AskUser);
        CHECK(p.OnDialogAnswer(true, true) == A::None);
        CHECK(!p.Forced());
    }
    {   // custom pending time
        CloseRequestPolicy::Config c;
        c.pending_ms = 100;
        CloseRequestPolicy p(c);
        CHECK(p.OnCloseRequest(0) == A::PostClose);
        CHECK(p.Tick(101) == A::AskUser);
    }
    {   // signal: forces once, even with a dialog open or before any request
        CloseRequestPolicy p;
        CHECK(p.OnSignal() == A::ForceQuit);
        CHECK(p.OnSignal() == A::None);
        CloseRequestPolicy q;
        CHECK(q.OnCloseRequest(0) == A::PostClose);
        CHECK(q.OnCloseRequest(10) == A::AskUser);
        CHECK(q.OnSignal() == A::ForceQuit);
        CHECK(q.OnDialogAnswer(false, false) == A::None);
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
