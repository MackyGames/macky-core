#include "macky/prepare_screen.hpp"

#include "macky/d3d9.hpp"
#include "macky/image_snapshot.hpp"
#include "macky/locale.hpp"
#include "macky/pe_loader.hpp"
#include "macky/prepare.hpp"
#include "macky/x86_lifter.hpp"

#include <SDL2/SDL.h>
#include <mach-o/dyld.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>

namespace fs = std::filesystem;

namespace macky::prepare {
namespace {

std::string Minutes(double eta_s) {
    return eta_s < 60.0 ? L("macky.prepare.eta_short") : L("macky.prepare.eta", {static_cast<int>(std::ceil(eta_s / 60.0))});
}

} // namespace

std::string BundleContentsDir() {
    char buf[4096];
    uint32_t n = sizeof(buf);
    if (_NSGetExecutablePath(buf, &n) != 0) return "";
    std::error_code ec;
    const fs::path exe = fs::weakly_canonical(buf, ec);
    return exe.parent_path().parent_path().string(); // <app>/Contents/MacOS/<exe> -> <app>/Contents
}

namespace {

// The plan is the game's; without one the screen shows the build's own fraction.
void Report(progress::Plan* plan, const std::string& stage, const Progress& p, boot_screen::State& ui) {
    if (!plan) {
        ui.progress = p.fraction;
        return;
    }
    plan->Begin(stage);
    if (p.stage == Stage::Compiling && p.total) plan->Count(p.done, p.total);
    boot_screen::ApplySnapshot(plan->Take(), ui);
}

} // namespace

bool PrepareOptions(const ScreenParams& params, Options& o, std::string& summary) {
    const char* off = std::getenv("MACKY_PREPARE");
    if (off && std::string(off) == "0") {
        summary = "prepare: off (MACKY_PREPARE=0)";
        return false;
    }

    const std::string contents = BundleContentsDir();
    o.game_id = params.game_id;
    o.state_dir = params.state_dir;
    o.exe_path = params.exe_path;
    const char* helper_env = std::getenv("MACKY_RECOMP"); // development: a macky_recomp outside the bundle
    o.helper_path = helper_env && *helper_env ? helper_env : (contents.empty() ? "" : contents + "/Helpers/macky_recomp");
    o.bundle_coverage_root = contents.empty() ? "" : contents + "/Resources/coverage";
    o.local_coverage_dir = params.local_coverage_dir;
    o.module_path = params.module_path.empty() ? params.state_dir + "/" + params.game_id + "_native.dylib" : params.module_path;
    if (params.image_snapshot.empty()) {
        o.recomp_args = params.recomp_args;
        o.whole_program = params.whole_program;
    } else {
        // The code exists only as the DRM decrypts it in memory. Without that snapshot (first launch, before the
        // license was validated) there is nothing to lift yet.
        std::error_code snap_ec;
        if (!fs::exists(params.image_snapshot, snap_ec)) {
            summary = "prepare: no decrypted code yet (saved at the first validated launch)";
            return false;
        }
        o.recomp_args = {"--image-snapshot", params.image_snapshot, "--static"};
        o.whole_program = true;
        const std::string exe = params.exe_path, snap_path = params.image_snapshot;
        o.image_hash = [exe, snap_path]() -> uint32_t {
            PeImage pe;
            ImageSnapshot snap;
            if (!pe.LoadFromFile(exe) || !ReadImageSnapshot(snap_path, &snap) || !ApplyImageSnapshot(pe, snap)) return 0u;
            return X86StaticLifter::ImageCodeHash(pe);
        };
    }
    return true;
}

bool PrepareWillWait(const ScreenParams& params) {
    Options o;
    std::string why;
    return PrepareOptions(params, o, why) && Preparer(o).Evaluate().must_wait;
}

ScreenOutcome RunPrepareScreen(const ScreenParams& params) {
    ScreenOutcome out;
    Options o;
    if (!PrepareOptions(params, o, out.summary)) return out;

    auto prep_owner = std::make_unique<Preparer>(o);
    Preparer& prep = *prep_owner;
    const Plan plan = prep.Evaluate();
    out.native_module = plan.module_to_load;
    out.summary = "prepare: " + plan.note;
    std::cout << params.log_tag << " " << out.summary << "\n";

    if (plan.build_possible && !plan.must_wait) { // an older module works: build for the next start
        if (prep.Start()) {
            std::cout << params.log_tag << " prepare: building the native module in the background (active from the next launch)\n";
            prep_owner.release(); // lives until the process ends (the build keeps going while the game runs)
        }
        return out;
    }

    boot_screen::State ui;
    bool tools_prompted = false;
    if (plan.tools_missing) {
        // Without the Command Line Tools the game still runs (interpreter, slower): explain once, wait for a key.
        ui.status = L("macky.prepare.title");
        ui.detail = L("macky.prepare.tools_why");
        ui.progress = 0.0f;
        bool waiting = true;
        auto last = std::chrono::steady_clock::now();
        while (waiting) {
            ui.pulse = 0.5f + 0.5f * std::sin(SDL_GetTicks() / 250.0f);
            if (params.draw) params.draw(ui);
            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                if (e.type == SDL_QUIT) {
                    out.quit = true;
                    return out;
                }
                if (e.type != SDL_KEYDOWN) continue;
                if (e.key.keysym.sym == SDLK_SPACE) waiting = false;
                else if (e.key.keysym.sym == SDLK_i && !tools_prompted) {
                    tools_prompted = RequestToolchainInstall();
                    ui.detail = L("macky.prepare.tools_waiting") + " " + L("macky.prepare.tools_missing");
                }
            }
            if (tools_prompted && std::chrono::steady_clock::now() - last > std::chrono::seconds(2)) {
                last = std::chrono::steady_clock::now(); // re-check: once installed, build right away
                if (prep.Evaluate().must_wait) return RunPrepareScreen(params);
            }
            SDL_Delay(30);
        }
        out.summary += " | no Command Line Tools: interpreter";
        return out;
    }
    if (!plan.must_wait) return out; // nothing to build or nothing buildable (no coverage yet)

    // First run: progress until the module exists, or the user picks "play now (slower)".
    if (!prep.Start()) {
        out.summary += " | could not start the build: interpreter";
        return out;
    }
    bool play_now = false;
    Progress p;
    do {
        p = prep.Poll();
        ui.status = L("macky.loading.native");
        const std::string count = p.stage == Stage::Compiling && p.total ? L("macky.loading.native_n", {p.done, p.total}) : std::string();
        if (params.brief) {
            ui.count = count;
        } else {
            ui.detail = count.empty() ? L("macky.loading.first_time") : count;
            if (p.eta_s >= 0.0) ui.detail += " · " + Minutes(p.eta_s);
            ui.hint = L("macky.prepare.play_now");
        }
        Report(params.plan, params.plan_stage, p, ui);
        ui.pulse = 0.5f + 0.5f * std::sin(SDL_GetTicks() / 250.0f);
        if (params.draw) params.draw(ui);
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                prep.Cancel();
                if (params.plan) params.plan->Cancel();
                out.quit = true;
                return out;
            }
            if (!params.brief && e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_SPACE) play_now = true;
        }
        if (!p.finished) SDL_Delay(50);
    } while (!p.finished && !play_now);

    if (play_now && !p.finished) {
        if (params.plan) params.plan->Skip(params.plan_stage); // not measured: it did not end here
        prep_owner.release(); // the helper keeps running (low priority); its module is promoted at the next start
        out.summary += " | play now: interpreter, the module is active from the next launch";
        return out;
    }
    if (prep.Finish()) {
        out.native_module = prep.ModuleToLoad();
        out.summary += " | native module ready";
        if (params.plan) params.plan->End();
    } else {
        const Progress end = prep.Poll();
        if (params.plan) {
            params.plan->Fail(); // the game goes on without it
            boot_screen::ApplySnapshot(params.plan->Take(), ui);
        }
        out.summary += " | failed: " + end.error;
        std::cerr << params.log_tag << " prepare: " << end.error << "\n";
        ui.status = L("macky.loading.native"); // the error itself is in the log
        ui.detail = L("macky.loading.native_failed");
        ui.hint.clear();
        ui.count.clear();
        for (int i = 0; i < 100; ++i) { // 5 s: time to read it
            if (params.draw) params.draw(ui);
            SDL_PumpEvents();
            SDL_Delay(50);
        }
    }
    return out;
}

void InstallPipelineProgressTitle(SDL_Window* window, const std::string& game_title, const std::string& idle_title) {
    SetPipelinePrepareProgress([window, game_title, idle_title](uint32_t done, uint32_t total) {
        const std::string title = game_title + " — " + L("macky.prepare.stage_pipelines", {done, total});
        SDL_SetWindowTitle(window, done >= total ? idle_title.c_str() : title.c_str());
        SDL_PumpEvents();
    });
}

} // namespace macky::prepare
