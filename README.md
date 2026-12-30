# macky-core

The shared engine room of MackyGames: the code that lets a Windows game run on a Mac with Apple Silicon, without Wine or Rosetta.

> This repository is not a game and contains no game files. We are not affiliated with any game company, Microsoft, Valve or Apple. [Details](#not-affiliated-with-anyone).

## What Macky is and where it comes from

**Macky** (MackyGames) is an open source project to play classic PC games on Macs with Apple Silicon. Many of those games never came to the Mac, or came in versions that no longer work well.

MackyGames is made by Lovozeto (Esteban Loboguerrero), who wanted to play these games on a Mac. We are not engineers. We build it with the help of two AI tools, Claude and Antigravity, and we check the results by running the tests and the games. If you know more than we do about any of this, [we would love your help](#we-are-looking-for-help).

## What this repository does

A Windows game expects an Intel or AMD processor, Windows and DirectX. `macky-core` gives it the equivalent of each one on a Mac:

| The game expects | `macky-core` provides |
|---|---|
| An x86 or x64 processor | Translation of its code to ARM64, the language of Apple Silicon |
| Windows | Our own version of the Windows functions the game calls: files, windows, sound, keyboard and mouse |
| DirectX | Translation to Metal, Apple's graphics system. How much of each DirectX version is done varies |

It is a C++17 library. On its own it does not open any game: each game has its own repository that uses it.

## Games that use it

| Game | Rights holder | State |
|---|---|---|
| *The Sims 2* | Electronic Arts Inc. | In development, not ready for players |
| *Age of Mythology: Retold* | Microsoft | In development, not ready for players |

Their repositories are private for now. More games are planned.

## Status

In development. There is no version for players yet, and things can change without notice. The plan is in [PLAN.md](PLAN.md).

## What you need

- A Mac with Apple Silicon and macOS 26 or later.
- Apple's Command Line Tools: `xcode-select --install` (about 1.3 GB). Full Xcode is not needed.
- [Homebrew](https://brew.sh), and with it: `brew install cmake ninja sdl2 pkg-config`

## Build and test

```bash
git clone https://github.com/MackyGames/macky-core.git
cd macky-core
tools/prepare.sh
cmake -B build
cmake --build build
ctest --test-dir build --output-on-failure -E x64_hybrid_aom
```

- `tools/prepare.sh` changes nothing: it lists what is missing and the command to install it. Java and Ghidra are only for studying executables: if they are all that is missing, you can go on even though it ends with "something required is missing".
- `-E x64_hybrid_aom` leaves out one test that starts *Age of Mythology: Retold* and fails today.
- Without full Xcode there is no Metal compiler. `macky-core`'s own shaders are then compiled by macOS when the game opens, and three tests that need that compiler are left out.

The rest of the tools are in [tools/README.md](tools/README.md).

## We are looking for help

You do not need to be an expert. This is what helps most:

- **Programmers:** x86 and x64 translation, Windows functions, DirectX and Metal. Reviewing what we did is as useful as adding to it.
- **People with a Mac:** build it, run the tests and tell us what failed and on which Mac.
- **Translators:** our own texts exist in 22 languages and no native speaker has read them. The list is in [locale/REVIEW.md](locale/REVIEW.md).
- **Writers:** if these instructions did not work or were not clear, that is a bug too.

**How to start**

1. Look through the [open issues](https://github.com/MackyGames/macky-core/issues), or open a new one and tell us what you found or what you want to try.
2. For a change, make a branch named `type/short-description` (for example `fix/window-focus`), keep it to one thing and open a pull request. Say what you tested and on which Mac.
3. Write issues, code and pull requests in English. It does not have to be perfect.

**Never send** game files, cracks, serial numbers, modules translated from a game, or logs with personal data.

Before reporting a problem, search for it in [docs/sintomas.md](docs/sintomas.md), our list of known symptoms.

## Learn more

- [AGENTS.md](AGENTS.md): how the code is organized, rules and decisions.
- [docs/game-recipe.md](docs/game-recipe.md): how to start the port of a game.
- [docs/directx-arquitectura.md](docs/directx-arquitectura.md): how DirectX works on Metal.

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
