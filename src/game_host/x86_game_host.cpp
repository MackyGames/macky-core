#include "macky/x86_game_host.hpp"

#include "macky/dev_console.hpp"
#include "macky/diag_export.hpp"
#include "macky/shared_cache.hpp"
#include "macky/x86_hybrid.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cstdlib>
#include <sstream>

namespace macky::game {
namespace {

constexpr uint32_t kWmMouseMove = 0x0200u, kWmLButtonDown = 0x0201u, kWmLButtonUp = 0x0202u, kWmRButtonDown = 0x0204u,
                   kWmRButtonUp = 0x0205u, kWmMButtonDown = 0x0207u, kWmMButtonUp = 0x0208u, kWmMouseWheel = 0x020Au,
                   kWmActivateApp = 0x001Cu, kWmMouseLeave = 0x02A3u;

} // namespace

uint32_t MouseKeyFlags(uint32_t sdl_buttons, bool left_is_right) {
    uint32_t mk = 0;
    if (sdl_buttons & SDL_BUTTON_LMASK) mk |= left_is_right ? 0x0002u : 0x0001u; // MK_LBUTTON / MK_RBUTTON
    if (sdl_buttons & SDL_BUTTON_RMASK) mk |= 0x0002u;                           // MK_RBUTTON
    if (sdl_buttons & SDL_BUTTON_MMASK) mk |= 0x0010u;                           // MK_MBUTTON
    const SDL_Keymod mod = SDL_GetModState();
    if (mod & KMOD_SHIFT) mk |= 0x0004u;                    // MK_SHIFT
    if ((mod & KMOD_CTRL) && !left_is_right) mk |= 0x0008u; // MK_CONTROL (not while Ctrl stands in for the right button)
    return mk;
}

X86HostInput::X86HostInput(const win32kbd::KeyboardProfile& profile) { kbd_.SetProfile(profile); }

void X86HostInput::SyncLockToggles(X86HybridExecutor& ex) {
    const SDL_Keymod mods = SDL_GetModState();
    ex.SetHostKeyToggle(win32kbd::VK_CAPITAL, (mods & KMOD_CAPS) != 0);
    ex.SetHostKeyToggle(win32kbd::VK_NUMLOCK, (mods & KMOD_NUM) != 0);
}

void X86HostInput::Post(X86HybridExecutor& ex) {
    for (const auto& m : out_) ex.PostHostWindowEvent(m.message, m.wparam, m.lparam);
}

bool X86HostInput::OnEvent(const SDL_Event& e, X86HybridExecutor& ex, const PointMapper& map) {
    if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
        out_.clear();
        kbd_.OnKey(static_cast<unsigned>(e.key.keysym.scancode), e.type == SDL_KEYDOWN, e.key.repeat != 0, out_);
        if (key_filter) key_filter(e, out_);
        Post(ex);
        SyncLockToggles(ex);
        return true;
    }
    if (e.type == SDL_TEXTINPUT) {
        out_.clear();
        kbd_.OnText(e.text.text, out_);
        Post(ex);
        return true;
    }
    if (const uint32_t tt = guion::SdlTextEventType(); tt != 0 && e.type == tt) { // the script's escribir
        out_.clear();
        kbd_.OnText(guion::TakeSdlText(e.user.data1), out_);
        Post(ex);
        return true;
    }
    if (e.type == SDL_WINDOWEVENT &&
        (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || e.window.event == SDL_WINDOWEVENT_FOCUS_LOST)) {
        // WM_ACTIVATEAPP: wParam 1 = this app is now active, 0 = another app took focus.
        const bool gained = e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED;
        if (!gained) { // keys released while in the background would stay down for the game
            out_.clear();
            kbd_.OnFocusLost(out_);
            Post(ex);
        } else {
            SyncLockToggles(ex);
        }
        ex.PostHostWindowEvent(kWmActivateApp, gained ? 1u : 0u, 0u);
        return true;
    }
    if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_LEAVE) {
        // The TrackMouseEvent shim turns this into the WM_MOUSELEAVE the game asked for, once per request.
        ex.PostHostWindowEvent(kWmMouseLeave, 0u, 0u);
        return true;
    }
    if (e.type != SDL_MOUSEMOTION && e.type != SDL_MOUSEBUTTONDOWN && e.type != SDL_MOUSEBUTTONUP &&
        e.type != SDL_MOUSEWHEEL)
        return false;

    float mx = 0.0f, my = 0.0f;
    if (e.type == SDL_MOUSEMOTION) {
        mx = static_cast<float>(e.motion.x);
        my = static_cast<float>(e.motion.y);
    } else if (e.type == SDL_MOUSEWHEEL) {
        mx = static_cast<float>(e.wheel.mouseX);
        my = static_cast<float>(e.wheel.mouseY);
    } else {
        mx = static_cast<float>(e.button.x);
        my = static_cast<float>(e.button.y);
    }
    const GamePoint p = map ? map(mx, my) : GamePoint{true, static_cast<uint32_t>(std::max(0.0f, mx)), static_cast<uint32_t>(std::max(0.0f, my))};
    if (!p.inside && (e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEWHEEL)) return true; // clicks on the bars
    const uint32_t lp = (p.y << 16) | (p.x & 0xFFFFu);
    const uint32_t held = SDL_GetMouseState(nullptr, nullptr);
    if (e.type == SDL_MOUSEMOTION) {
        ex.PostHostWindowEvent(kWmMouseMove, MouseKeyFlags(e.motion.state, left_is_right_), lp);
    } else if (e.type == SDL_MOUSEWHEEL) {
        // WM_MOUSEWHEEL: HIWORD(wParam) = signed delta in WHEEL_DELTA (120) units, positive = away from the user.
        // Trackpads send fractional steps: accumulate them so slow pinches and scrolls still count.
        const float dir = (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) ? -1.0f : 1.0f;
        wheel_accum_ += e.wheel.preciseY * dir * 120.0f;
        const int delta = static_cast<int>(wheel_accum_);
        if (delta != 0) {
            wheel_accum_ -= static_cast<float>(delta);
            const int16_t d16 = static_cast<int16_t>(std::clamp(delta, -32768, 32767));
            const uint32_t wp = (static_cast<uint32_t>(static_cast<uint16_t>(d16)) << 16) |
                                (MouseKeyFlags(held, left_is_right_) & 0xFFFFu);
            ex.PostHostWindowEvent(kWmMouseWheel, wp, lp);
        }
    } else {
        const bool down = e.type == SDL_MOUSEBUTTONDOWN;
        uint8_t button = e.button.button;
        // Mac trackpads: Ctrl + click is a right click. The release follows the press even if Ctrl is let go
        // first, so the game never sees a stuck button.
        if (button == SDL_BUTTON_LEFT) {
            if (down) left_is_right_ = (SDL_GetModState() & KMOD_CTRL) != 0;
            if (left_is_right_) button = SDL_BUTTON_RIGHT;
            if (!down) left_is_right_ = false;
        }
        uint32_t mk = MouseKeyFlags(held, left_is_right_ && down);
        if (down) mk |= (button == SDL_BUTTON_LEFT) ? 0x0001u : (button == SDL_BUTTON_RIGHT) ? 0x0002u
                      : (button == SDL_BUTTON_MIDDLE) ? 0x0010u : 0u; // the pressed button is held
        if (button == SDL_BUTTON_LEFT) ex.PostHostWindowEvent(down ? kWmLButtonDown : kWmLButtonUp, mk, lp);
        else if (button == SDL_BUTTON_RIGHT) ex.PostHostWindowEvent(down ? kWmRButtonDown : kWmRButtonUp, mk, lp);
        else if (button == SDL_BUTTON_MIDDLE) ex.PostHostWindowEvent(down ? kWmMButtonDown : kWmMButtonUp, mk, lp);
    }
    return true;
}

void PostClick(X86HybridExecutor& ex, uint32_t x, uint32_t y, int button) {
    const uint32_t lp = (y << 16) | (x & 0xFFFFu);
    const bool right = button == 1;
    ex.PostHostWindowEvent(kWmMouseMove, 0u, lp);
    ex.PostHostWindowEvent(right ? kWmRButtonDown : kWmLButtonDown, right ? 0x0002u : 0x0001u, lp);
    ex.PostHostWindowEvent(right ? kWmRButtonUp : kWmLButtonUp, 0u, lp);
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
    // Keys and text go through SDL's queue, so they take the same path as the real keyboard (OnEvent).
    gh.key = [exec_now, k = guion::SdlKeyHook()](const std::string& name) { return exec_now() && k(name); };
    gh.text = [exec_now, t = guion::SdlTextHook()](const std::string& text) { return exec_now() && t(text); };
    gh.state = [exec_now](const std::string& name) -> int {
        auto* ex = exec_now();
        if (name == "juego") return ex ? 1 : 0;
        if (name == "dibujando") return ex && ex->PresentCountersNow().drawn_presents > 0 ? 1 : 0;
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
    {
        shared_cache::Options t;
        t.game_id = o.game_id;
        t.app_name = o.app_name;
        t.exe_path = o.exe_path;
        t.state_dir = o.state_dir;
        t.shader_cache_dir = o.shader_cache_dir;
        t.coverage_dir = coverage;
        t.endpoint_url = o.cache_url;
        t.seed_public_key_hex = o.seed_public_key_hex;
        // {game_id} and {exe_sha256} are filled in by Install once the exe hash is known.
        t.seed_base_url = !o.semilla_url.empty() ? o.semilla_url
                          : o.cache_url.empty()  ? ""
                                                 : o.cache_url + "/v1/seed/{game_id}/{exe_sha256}/";
        shared_cache::Install(t);
    }
}

} // namespace macky::game
