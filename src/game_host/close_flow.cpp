#include "macky/close_flow.hpp"

#include "macky/host_dialog.hpp"
#include "macky/locale.hpp"
#include "macky/win32_registry.hpp"
#include "macky/x86_hybrid.hpp"

#include <SDL2/SDL.h>

#include <chrono>
#include <cstdlib>
#include <iostream>

namespace macky {
namespace {

uint64_t SteadyNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

} // namespace

CloseFlow::CloseFlow(Options o) : o_(std::move(o)), policy_(o_.policy), t0_ns_(SteadyNs()) {
    InstallTerminationSignals();
}

CloseFlow::~CloseFlow() = default;

uint64_t CloseFlow::NowMs() const { return (SteadyNs() - t0_ns_) / 1000000u; }

void CloseFlow::Flush() {
    if (o_.flush) o_.flush();
    else Win32Registry::Instance().FlushHkcu();
}

void CloseFlow::ForceQuit(const char* why) {
    std::cerr << o_.log_tag << " forced close: " << why << "\n";
    Flush();
    dialog_.reset();
    user_quit_ = true;
    force_pending_ = true;
    force_deadline_ms_ = NowMs() + o_.force_deadline_ms;
}

void CloseFlow::CloseDialog() { dialog_.reset(); }

void CloseFlow::OpenDialog() {
    std::cerr << o_.log_tag << " the game ignores the close request: asking the user\n";
    MsgBoxSpec spec;
    spec.buttons = {{kIdCancel, nullptr, false}, {kIdAbort, nullptr, true}};
    const std::string wait_label = L("macky.close.wait");
    const std::string force_label = L("macky.close.force");
    spec.buttons[0].label = wait_label.c_str();
    spec.buttons[1].label = force_label.c_str();
    spec.default_index = 0;      // the safe option
    spec.escape_id = kIdCancel;  // Esc = keep waiting
    spec.icon = MsgBoxIcon::Warning;
    dialog_ = std::make_unique<NativeAlertSession>(L("macky.close.body"), L("macky.close.title", {o_.game_title}), spec);
}

void CloseFlow::Handle(CloseRequestPolicy::Action a, X86HybridExecutor* ex, const char* why) {
    using Act = CloseRequestPolicy::Action;
    if (a == Act::ForceQuit) {
        ForceQuit(why);
    } else if (a == Act::AskUser) {
        OpenDialog();
    } else if (a == Act::DismissAsk) {
        std::cerr << o_.log_tag << " the game reads messages again: closing the question without forcing\n";
        dialog_.reset();
        SDL_FlushEvent(SDL_QUIT);
    } else if (a == Act::PostClose && ex) {
        std::cerr << o_.log_tag << " close requested: WM_CLOSE to the game\n";
        ex->PostHostWindowEvent(kWmClose, 0u, 0u);
    }
}

void CloseFlow::OnQuitEvent(X86HybridExecutor* ex) {
    // No executor yet (still loading): nothing for the game to decide, the stop is immediate.
    const auto act = ex ? policy_.OnCloseRequest(NowMs(), ex->MessagePumpCount()) : policy_.OnSignal();
    Handle(act, ex, "close while loading");
}

void CloseFlow::Tick(X86HybridExecutor* ex, bool game_done) {
    const uint64_t pump = ex ? ex->MessagePumpCount() : 0;
    if (TerminationRequested()) {
        Handle(policy_.OnSignal(), ex, "system signal");
    } else {
        Handle(policy_.Tick(NowMs(), pump), ex, "");
    }
    if (dialog_) {
        const int answer = dialog_->Poll();
        if (answer != 0) {
            dialog_.reset();
            SDL_FlushEvent(SDL_QUIT); // clicks made while the dialog was open are not new requests
            Handle(policy_.OnDialogAnswer(NowMs(), answer == kIdAbort, game_done), ex, "the user chose to close without saving");
        }
    }
    if (force_pending_ && ex) {
        ex->RequestStop();
        force_pending_ = false;
    }
    if (force_deadline_ms_ != 0 && NowMs() > force_deadline_ms_) {
        std::cerr << o_.log_tag << " the emulator did not stop in " << o_.force_deadline_ms / 1000 << " s, exiting now\n";
        Flush();
        std::_Exit(0);
    }
}

} // namespace macky
