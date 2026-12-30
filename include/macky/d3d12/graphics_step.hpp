#pragma once

// "graphics" as a step of a D3D12 game (macky/step_list.hpp): every pipeline the game is known to ask for, built
// before it is played, with a real count. It writes the same caches the game reads (x64_d3d12_bridge.cpp), so the
// launch finds them ready. Paused or killed, it goes on: what was converted and built stays on disk.
//
// The list of pipelines is metadata (hashes and state: d3d12_pso_list.hpp) and may travel inside the app. The
// shaders themselves come from the player's copy, through `sources`.

#include "macky/d3d12/d3d12_pso_list.hpp"
#include "macky/step_list.hpp"

namespace macky::d3d12 {

struct GraphicsStepOptions {
    std::string cache_dir;                      // the game's shader cache: X64D3d12BridgeConfig::shader_cache_dir
    std::string seed_list;                      // the app's list; "" = only what this player's runs recorded
    std::function<std::string()> sources_key;   // what the shaders are taken from: the hash of the copy's archive
    // Puts the copy's shaders into the store. Asked only when the step has to work. False: `error` says why.
    std::function<bool(const DxilSourceStore& store, std::string* error)> sources;
};
// Errors: converter_missing, source_missing (detail: what), graphics_unavailable. Pipelines this Mac refuses do not
// stop the player: they are counted in the "done" line ("failed=3") and the game says it again (on_prepared).
steps::Step GraphicsStep(GraphicsStepOptions options);

// "converter" as a step: Apple's Metal Shader Converter is there. It goes right after "tools", so the player is asked
// before the long part and not at the end of it. It never downloads anything: error converter_missing, and the launcher
// opens Apple's page when the player asks (launcher/LauncherConverter.swift).
steps::Step ConverterStep();

} // namespace macky::d3d12
