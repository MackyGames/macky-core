# macky-core

The shared runtime of MackyGames: a C++17 library that lets Windows games run **natively on Apple Silicon Macs, without Wine or Rosetta**.

> This repository is not a game and contains no game files. Every game needs your own legal copy. We are not affiliated with any game company, Microsoft, Valve or Apple. [Details](#not-affiliated-with-anyone).

## What Macky is and where it comes from

**Macky** (MackyGames) is an open source project to play classic PC games on Macs with Apple Silicon. Many of those games never came to the Mac, or came in versions that no longer work well.

MackyGames is made by Lovozeto (Esteban Loboguerrero), who wanted to play these games on a Mac. We are not engineers. We build it with the help of two AI tools, Claude and Antigravity, and we check the results by running the tests and the games. If you know more than we do about any of this, [we would love your help](#contributing).

## What this repository does

A Windows game expects an Intel or AMD processor, Windows and DirectX. `macky-core` gives it the equivalent of each one on a Mac:

| The game expects | `macky-core` provides |
|---|---|
| An x86 or x64 processor | CPU translation of its code to ARM64 (static recompilation with a hybrid fallback) |
| Windows | Our own Win32 shims (`kernel32`, `user32`, `advapi32`, `dsound`, `dinput`, `winmm`, and 64-bit UCRT), with a virtual file system |
| DirectX | DDraw, D3D8, D3D9 and DXGI/D3D12 translated to **Metal 4** (macOS 26+, Apple Silicon only). How much of each DirectX version is done varies: see [docs/directx-arquitectura.md](docs/directx-arquitectura.md) |

Pure C++17 headers live in `include/macky/`; the implementation is C++ and Objective-C++ (ARC) where Metal or AppKit is involved. On its own `macky-core` does not open any game: each game has its own repository that uses it.

## Status

**Pre-release.** The latest version is **v0.1.1** (released 2026-12-29). Before 1.0.0, a `0.X.0` bump means a game has to change its code or translate its executable again; things can still change without notice. The plan is in [PLAN.md](PLAN.md).

It powers the first beta pre-releases of these games:

| Game | Rights holder | Release |
|---|---|---|
| *The Sims 2* (`sims2-mac`) | Electronic Arts Inc. | v0.1.0-beta.1 |
| *Age of Mythology: Retold* (`aomretold-mac`) | Microsoft | v0.1.0-beta.1 |

More games are planned.

**You need your own legal copy of every game.** No game files, and nothing translated or taken from a game, are ever included in this repository, in a release or in a game's app.

### Tested hardware

Tested on a **MacBook Pro with Apple M4 Pro (24 GB RAM) running macOS 27.4**.

It has **not yet been verified on other Apple Silicon Macs, or on macOS 26** (the minimum target). If you try it on another Mac, [tell us what happened](#contributing), working or not.

## What you need

- A Mac with Apple Silicon and macOS 26 or later.
- Apple's Command Line Tools: `xcode-select --install` (about 1.3 GB). Full Xcode is not needed.
- [Homebrew](https://brew.sh), and with it: `brew install cmake ninja sdl2 pkg-config`

## Build and test

```bash
git clone https://github.com/MackyGames/macky-core.git
cd macky-core
tools/prepare.sh                                   # lists what is missing; changes nothing
cmake -B build
cmake --build build
ctest --test-dir build --output-on-failure -E x64_hybrid_aom
```

Or, with little output: `tools/macky test`.

- `tools/prepare.sh` only lists what is missing and the command to install it. Java and Ghidra are only for studying executables: if they are all that is missing, you can go on even though it ends with "something required is missing".
- `-E x64_hybrid_aom` leaves out one test that starts *Age of Mythology: Retold* and fails today.
- Without full Xcode there is no Metal compiler. `macky-core`'s own shaders are then compiled by macOS when the game opens, and three tests that need that compiler are left out.

The rest of the tools (`macky_recomp`, `macky_formats`, benchmarks and more) are in [tools/README.md](tools/README.md).

## Documentation

| Read | For |
|---|---|
| [AGENTS.md](AGENTS.md) | How the code is organized, rules and decisions |
| [PLAN.md](PLAN.md) | Architecture, CPU translation and phases |
| [docs/game-recipe.md](docs/game-recipe.md) | How to start the port of a game |
| [docs/directx-arquitectura.md](docs/directx-arquitectura.md) | How DirectX works on Metal |
| [docs/preparacion-y-cache.md](docs/preparacion-y-cache.md) | "Preparing the game": shaders, pipelines and caches |
| [docs/sintomas.md](docs/sintomas.md) | Known symptoms, causes and fixes: search here before reporting a problem |
| [tools/README.md](tools/README.md) | Tools and how to use them |
| [CONTRIBUTING.md](CONTRIBUTING.md) | How to contribute |

## Contributing

You do not need to be an expert. This is what helps most:

- **Programmers:** x86 and x64 translation, Windows functions, DirectX and Metal. Reviewing what we did is as useful as adding to it.
- **People with a Mac:** build it, run the tests and tell us what failed and on which Mac. Reports from other Apple Silicon chips and from macOS 26 are especially valuable.
- **Translators:** our own texts exist in 22 languages and no native speaker has read them. The list is in [locale/REVIEW.md](locale/REVIEW.md).
- **Writers:** if these instructions did not work or were not clear, that is a bug too.

Start with the [open issues](https://github.com/MackyGames/macky-core/issues) and read [CONTRIBUTING.md](CONTRIBUTING.md). Write issues, code and pull requests in English; it does not have to be perfect.

**Never send** game files, cracks, serial numbers, modules translated from a game, or logs with personal data.

## Acknowledgments

MackyGames would not exist without the open-source projects we study as technical references. We never copy or compile code from them — we learn from how they solve DirectX, Win32, CPU translation and macOS packaging, reimplement everything cleanly in `macky-core`, and cite them in our studies and commits. Thank you to the authors and contributors of:

- **DirectX, Metal & Vulkan:** [Wine](https://gitlab.winehq.org/wine/wine), [vkd3d](https://gitlab.winehq.org/wine/vkd3d), [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton), [DXVK](https://github.com/doitsujin/dxvk), [DXMT](https://github.com/3Shain/dxmt), [MoltenVK](https://github.com/KhronosGroup/MoltenVK), [cnc-ddraw](https://github.com/FunkyFr3sh/cnc-ddraw), and [DDrawCompat](https://github.com/narzoul/DDrawCompat).
- **CPU translation & native macOS porting:** [x86recomp](https://github.com/JTM-rootstorm/x86recomp), [daisy](https://github.com/nullmoth/daisy), [MacBox](https://github.com/aykhanium/MacBox), [nativeps5](https://github.com/computerguy526/nativeps5), [MetalHorizon](https://github.com/alexandreunitypro/MetalHorizon-FH6-Mac-Launcher), [Proton](https://github.com/ValveSoftware/Proton), and [NotProton](https://github.com/NotProtonNot/NotProton).
- **Pipeline archives, prewarming & launcher flows:** NX2Apple (pipeline archive design, prewarm lists and "Preparing the game"), ArtCraft Launcher, and Longshot.

## Not affiliated with anyone

This is an independent, open source project. It is **not affiliated with, endorsed by or sponsored by** any of the companies named here.

- *The Sims 2* is a trademark of Electronic Arts Inc.
- *Age of Mythology* is a trademark of the Microsoft group of companies.
- Windows, DirectX, Direct3D and Xbox are trademarks of Microsoft. Steam is a trademark of Valve Corporation. Apple, Mac, macOS and Metal are trademarks of Apple Inc.
- Any other name belongs to its owner. We use names only to say what the project works with.

## License

The code in this repository is released under the [MIT license](LICENSE), © Lovozeto - Esteban Loboguerrero. The license covers our code only.

- Games, their files and their trademarks belong to their owners.
- MackyGames is a trademark of Lovozeto - Esteban Loboguerrero. The MIT license does not cover the name or the mark.
