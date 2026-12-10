#include "macky/close_flow.hpp"

#include "macky/host_dialog.hpp"
#include "macky/locale.hpp"
#include "macky/win32_registry.hpp"
#include "macky/x86_hybrid.hpp"

#include <SDL2/SDL.h>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>

namespace macky {
namespace {

uint64_t SteadyNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::function<int()> OpenNativeDialog(const std::string& game_title) {
    MsgBoxSpec spec;
    spec.buttons = {{kIdCancel, nullptr, false}, {kIdAbort, nullptr, true}};
    const std::string wait_label = L("macky.close.wait");
    const std::string force_label = L("macky.close.force");
    spec.buttons[0].label = wait_label.c_str();
    spec.buttons[1].label = force_label.c_str();
    spec.default_index = 0;      // the safe option
    spec.escape_id = kIdCancel;  // Esc = keep waiting
    spec.icon = MsgBoxIcon::Warning;
    auto session = std::make_shared<NativeAlertSession>(L("macky.close.body"), L("macky.close.title", {game_title}), spec);
    return [session]() { return session->Poll(); };
}

} // namespace

CloseFlow::CloseFlow(Options o) : o_(std::move(o)), policy_(o_.policy), t0_ns_(SteadyNs()) {
    if (o_.install_signal_handlers) InstallTerminationSignals();
}

CloseFlow::~CloseFlow() = default;

uint64_t CloseFlow::NowMs() const { return o_.now_ms ? o_.now_ms() : (SteadyNs() - t0_ns_) / 1000000u; }

void CloseFlow::Log(const std::string& line) const {
    if (o_.log) o_.log(line);
    else std::cerr << o_.log_tag << " " << line << "\n";
}

void CloseFlow::Flush() {
    if (o_.flush) o_.flush();
    else Win32Registry::Instance().FlushHkcu();
}

void CloseFlow::DiscardPendingQuits() {
    if (o_.discard_pending_quits) o_.discard_pending_quits();
    else SDL_FlushEvent(SDL_QUIT);
}

void CloseFlow::ForceQuit(const char* why) {
    Log(std::string("forced close: ") + why);
    Flush();
    dialog_poll_ = nullptr;
    user_quit_ = true;
    force_pending_ = true;
    force_deadline_ms_ = NowMs() + o_.force_deadline_ms;
}

void CloseFlow::CloseDialog() { dialog_poll_ = nullptr; }

void CloseFlow::OpenDialog() {
    Log("the game ignores the close request: asking the user");
    dialog_poll_ = o_.open_dialog ? o_.open_dialog() : OpenNativeDialog(o_.game_title);
}

void CloseFlow::Handle(CloseRequestPolicy::Action a, game::Guest* guest, const char* why) {
    using Act = CloseRequestPolicy::Action;
    if (a == Act::ForceQuit) {
        ForceQuit(why);
    } else if (a == Act::AskUser) {
        OpenDialog();
    } else if (a == Act::DismissAsk) {
        Log("the game reads messages again: closing the question without forcing");
        dialog_poll_ = nullptr;
        DiscardPendingQuits();
    } else if (a == Act::PostClose && guest) {
        Log("close requested: WM_CLOSE to the game");
        guest->PostWindowMessage(kWmClose, 0u, 0u);
    }
}

void CloseFlow::OnQuitEvent(game::Guest* guest) {
    // No guest yet (still loading): nothing for the game to decide, the stop is immediate.
    const auto act = guest ? policy_.OnCloseRequest(NowMs(), guest->MessagePumpCount()) : policy_.OnSignal();
    Handle(act, guest, "close while loading");
}

void CloseFlow::Tick(game::Guest* guest, bool game_done) {
    const uint64_t pump = guest ? guest->MessagePumpCount() : 0;
    if (TerminationRequested()) {
        Handle(policy_.OnSignal(), guest, "system signal");
    } else {
        Handle(policy_.Tick(NowMs(), pump), guest, "");
    }
    if (dialog_poll_) {
        const int answer = dialog_poll_();
        if (answer != 0) {
            dialog_poll_ = nullptr;
            DiscardPendingQuits(); // clicks made while the dialog was open are not new requests
            Handle(policy_.OnDialogAnswer(NowMs(), answer == kIdAbort, game_done), guest,
                   "the user chose to close without saving");
        }
    }
    if (force_pending_ && guest) {
        guest->RequestStop();
        force_pending_ = false;
    }
    if (force_deadline_ms_ != 0 && NowMs() > force_deadline_ms_ && !exited_) {
        Log("the emulator did not stop in " + std::to_string(o_.force_deadline_ms / 1000) + " s, exiting now");
        Flush();
        exited_ = true;
        if (o_.exit_now) o_.exit_now();
        else std::_Exit(0);
    }
}

void CloseFlow::OnQuitEvent(X86HybridExecutor* ex) {
    if (!ex) return OnQuitEvent(static_cast<game::Guest*>(nullptr));
    game::X86Guest guest(*ex);
    OnQuitEvent(&guest);
}

void CloseFlow::Tick(X86HybridExecutor* ex, bool game_done) {
    if (!ex) return Tick(static_cast<game::Guest*>(nullptr), game_done);
    game::X86Guest guest(*ex);
    Tick(&guest, game_done);
}

} // namespace macky
