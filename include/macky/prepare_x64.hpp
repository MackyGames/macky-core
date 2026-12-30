// "Preparing the game" for x64 games: the exe and the DLLs of the player's copy, translated with macky_recomp on
// this Mac as one step of the list (step_list.hpp). prepare.hpp is the 32-bit one: there a coverage map says what to
// translate and an old module still works; here `.pdata` names every function, there are several modules, and a game
// may have nothing to fall back to.
//
// Modules live in <modules_dir>/<name>-<sha256>-<abi>.dylib (x64_guest_dll_cache.hpp) with a small .meta next to
// each one. A module is current when its file, its translator and the decrypted code it was lifted from are the same,
// so after a store update only the files that changed are translated again.
#pragma once

#include "macky/prepare.hpp"
#include "macky/step_list.hpp"

#include <functional>
#include <string>
#include <vector>

namespace macky::prepare {

// Raise it when X64Lifter writes better code for the same prelude and it is worth translating every game again
// (a change of the prelude already changes ModuleAbiVersion).
constexpr uint32_t kX64TranslationVersion = 1;

struct X64Source {
    std::string path;            // in the player's copy
    bool dll = false;            // relocated to a base of its own, as LoadGuestDll expects it
    std::string image_snapshot;  // decrypted code of a protected exe ("" = the file's own bytes)
};

struct X64Options {
    std::string helper_path;     // macky_recomp inside the app
    std::string modules_dir;     // <state>/modules
    std::string work_dir;        // <state>/prepare/work: parts, kept until their module is done
    std::vector<X64Source> sources;  // DLLs first: they take minutes and the exe can take an hour
    std::vector<std::string> recomp_args;
    unsigned jobs = 0;           // 0 = cores; memory limits them too (job_gate.hpp)
    int nice = 10;
    std::function<ToolchainInfo()> detect_toolchain;  // for tests
};

// Where the module of `source` goes ("" = the file cannot be read).
std::string X64ModulePath(const X64Options& options, const X64Source& source);
bool X64ModuleCurrent(const X64Options& options, const X64Source& source);
// The sources whose module is missing or old, in order.
std::vector<X64Source> X64Stale(const X64Options& options);

// Translates what is missing. `done`/`total` are KB of code; `detail` is the file. Errors: tools_missing,
// source_missing, no_space, build_failed.
steps::StepEnd TranslateX64(const X64Options& options, const steps::Report& report);
steps::Step X64TranslateStep(X64Options options);

} // namespace macky::prepare
