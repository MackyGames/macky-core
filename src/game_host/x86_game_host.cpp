#include "macky/x86_game_host.hpp"

#include "macky/dev_console.hpp"
#include "macky/diag_export.hpp"
#include "macky/seed_update.hpp"
#include "macky/shared_cache.hpp"
#include "macky/x86_hybrid.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cstdlib>
#include <sstream>

namespace macky::game {

bool X86HostInput::OnEvent(const SDL_Event& e, X86HybridExecutor& ex, const PointMapper& map) {
    X86Guest guest(ex);
    return GuestInput::OnEvent(e, guest, map);
}

void PostClick(X86HybridExecutor& ex, uint32_t x, uint32_t y, int button) {
    X86Guest guest(ex);
    PostClick(guest, x, y, button);
}

void PostText(X86HybridExecutor& ex, const std::string& utf8) {
    X86Guest guest(ex);
    PostText(guest, utf8);
}

guion::Hooks X86GuionHooks(std::function<X86HybridExecutor*()> exec_now, std::function<void()> quit) {
    guion::Hooks gh;
    gh.game_seconds = [exec_now]() {
        auto* ex = exec_now();
        return ex ? static_cast<double>(ex->PeekVirtualMicros()) / 1e6 : 0.0;
    };
    gh.drawn_frames = [exec_now]() -> uint64_t {
        auto* ex = exec_now();
        return ex ? ex->PresentCountersNow().drawn_presents : 0;
    };
    gh.last_frame_draws = [exec_now]() -> uint64_t {
        auto* ex = exec_now();
        return ex ? ex->PresentCountersNow().last_draws : 0;
    };
    gh.click = [exec_now](int x, int y, int button) {
        auto* ex = exec_now();
        if (!ex) return false;
        PostClick(*ex, static_cast<uint32_t>(x), static_cast<uint32_t>(y), button);
        return true;
    };
    // Keys go through SDL's queue (real keyboard path). Text posts WM_CHAR directly via HostKeyboard::OnText
    // because Homebrew's sdl2-compat 2.32.76 segfaults on synthetic SDL_PushEvent(SDL_TEXTINPUT).
    gh.key = [exec_now, k = guion::SdlKeyHook()](const std::string& name) { return exec_now() && k(name); };
    gh.text = [exec_now](const std::string& text) {
        auto* ex = exec_now();
        if (!ex) return false;
        PostText(*ex, text);
        return true;
    };
    gh.state = [exec_now](const std::string& name) -> int {
        auto* ex = exec_now();
        if (name == "game" || name == "juego") return ex ? 1 : 0;
        if (name == "drawing" || name == "dibujando") return ex && ex->PresentCountersNow().drawn_presents > 0 ? 1 : 0;
        return -1;
    };
    gh.request_frame = [exec_now](guion::FrameCallback cb) {
        auto* ex = exec_now();
        if (!ex) return false;
        ex->RequestFrameCapture(std::move(cb));
        return true;
    };
    gh.quit = std::move(quit);
    return gh;
}

std::string X86RunSummary(const X86HybridExecutor& ex, const HybridRunResult& r, double secs) {
    std::ostringstream os;
    os << "x86: " << r.steps_executed << " steps in " << secs << " s";
    if (ex.LiftedFunctionCount() > 0) {
        const auto& ls = ex.GetLiftedStats();
        os << " | native_calls=" << ls.native_calls << " interp_fallbacks=" << ls.interp_handoffs
           << " import_calls=" << ls.import_calls << " interp_steps=" << ls.interp_steps
           // Lifted frames the guest left without RET: by return (cheap) / by host C++ throw.
           << " abandon_ret=" << ls.abandon_returns << " abandon_throw=" << ls.abandon_throws
           << " outer_ret=" << ls.outer_returns << " outer_throw=" << ls.outer_throws
           << " lifted_unwind_throw=" << ls.unwind_throws;
    }
    return os.str();
}

void InstallSharedCache(const ServicesOptions& o, const std::string& coverage_dir) {
    shared_cache::Options t;
    t.game_id = o.game_id;
    t.app_name = o.app_name;
    t.exe_path = o.exe_path;
    t.state_dir = o.state_dir;
    t.shader_cache_dir = o.shader_cache_dir;
    t.coverage_dir = coverage_dir;
    t.known_pso_list = o.known_pso_list;
    t.endpoint_url = o.cache_url;
    t.ask_consent = o.ask_consent;
    t.seed_public_key_hex = o.seed_public_key_hex;
    // The placeholders are filled in by Install once the exe hash is known.
    t.seed_base_url = !o.semilla_url.empty() ? o.semilla_url : o.cache_url.empty() ? "" : seed::kGitHubSeedUrl;
    shared_cache::Install(t);
}

void InstallX86Services(const ServicesOptions& o, const std::atomic<X86HybridExecutor*>* active) {
    const char* cov_env = std::getenv("MACKY_COVERAGE");
    const std::string coverage = (cov_env && *cov_env) ? cov_env : o.coverage_dir;
    {
        devconsole::Options dc;
        dc.app_name = o.app_name;
        dc.enabled_by_config = o.dev_console;
        dc.frame_budget_ms = o.frame_budget_ms;
        dc.probe = [active]() {
            devconsole::ProbeSample p;
            if (auto* e = active ? active->load(std::memory_order_acquire) : nullptr) {
                const auto lp = e->ProbeLive();
                p.active = true;
                p.steps = lp.steps;
                p.last_pc = lp.last_eip;
                p.has_pc = lp.last_eip != 0;
                p.arch = devconsole::Arch::kX86;
                p.native_calls = lp.native_calls;
            }
            return p;
        };
        devconsole::Install(dc);
    }
    {
        diag::Options dg;
        dg.app_name = o.app_name;
        dg.exe_path = o.exe_path;
        dg.shader_cache_dir = o.shader_cache_dir;
        dg.coverage_dir = coverage;
        dg.extra_info = {{"game", o.game_id}};
        diag::Install(dg);
    }
    InstallSharedCache(o, coverage);
}

} // namespace macky::game
