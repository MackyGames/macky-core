# The launcher of a game

Every game opens on its own launcher: the first time it installs the player's copy (a wizard), after that it plays it. The layout is the same in every game; only the skin, the packs and the texts are the game's. The Sims 2 is the first one: `sims2-mac/launcher/` and `sims2-mac/docs/launcher.md`.

| Piece | Where | What it does |
|---|---|---|
| Layout and controls | `launcher/LauncherLayout.swift` | The launcher, the wizard, the welcome, the confirmation, buttons, switches and lists. Every color, font and corner comes from `LauncherSkin` |
| Reading the helper | `launcher/LauncherHelper.swift` | Runs the game's helper and reads its lines (`HelperRun`, `HelperLine`, `HelperEnd`) |
| Copying the game | `macky/install.hpp` | Copies the original, resumes after a quit, a full disk or an unplugged one, and uninstalls. The original is only read; only a folder marked as ours is ever deleted |
| Lines | `macky/step_lines.hpp` | One JSON object per line: `{"step","state","done","total",...}`. States: `running`, `done`, `failed` (with `error`), `cancelled`. SIGTERM stops a step and keeps what is finished |
| Preparing | `macky/prepare.hpp` | The same "Preparing the game" the game itself uses ([preparacion-y-cache.md](preparacion-y-cache.md)) |

## The road every game follows

1. **Welcome**, without steps: logo, language (follows macOS by default) and one button.
2. **Your copy**: what is on this Mac is found first; the player only chooses. What cannot be used yet is shown disabled.
3. **Location**, only when more than one disk has room.
4. **Copy**: Pause, Cancel and Continue in view. Closing the app keeps what was copied.
5. **Mods**: a stop that only the player ends, because mods must be in place before preparing.
6. **Prepare**, then **Play**. From then on the app opens on the launcher with its menu: home, packs, your copy and settings.

## One window

The launcher and the game are two programs, and macOS cannot share a window between them, so the game takes the launcher's place: its window appears exactly over the launcher's once it has something drawn, the launcher hides, and the window grows to its size or goes to full screen. On closing, the launcher comes back. `GameWindow` in `LauncherHelper.swift` is the launcher's half; `HideUntilTakeOver`, `TakeOverLauncherWindow` and `ReturnToLauncherWindow` in `macky/window_layer.hpp` are the game's.

## A launcher for another game

1. A helper, `tools/launcher_helper.*`, that answers with step lines. Reuse the command names of The Sims 2 (`scan`, `check`, `copy`, `remove`, `prepare`, `settings`, `set`, `texts`, `before_play`, `report`) so MackyStore can drive any game the same way.
2. A `LauncherSkin` with pictures read from the player's copy at run time. Never a picture of the game in the repo: without a copy the title is written as text.
3. Its own texts, `<game>.launcher.*`, in every language of the game. `macky::locale::MissingUsedKeys` also reads `L("...")` in `.swift` files.
4. In CMake, compile the shared files together with the game's, and make the launcher the `CFBundleExecutable`. The game stays next to it in `Contents/MacOS`.

## Rules

- The game is installed in `<disk>/Library/Application Support/MackyGames/<Game>/Game` (the player's own Library on this Mac's disk): `GamePlace` in `LauncherHelper.swift`. A launcher never makes up another place. A Steam copy stays in Steam's folder.
- Offer only what works. A setting that the game does not read is not shown.
- The original copy is never changed and uninstalling never touches it, nor the saved games. It asks first.
- Nothing is sent alone. The failure report is a `.zip` on the Desktop, without the user name or paths.
- Motion stops with Reduce Motion, every control has a name for VoiceOver, and focus is drawn on the control that has the keyboard.
