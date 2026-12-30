# The launcher of a game

Every game opens on its own launcher: the first time it finds or installs the player's copy and prepares it, after that it plays it. **Everything is macky-core's**: the window, the first run, the screens, the states, the settings and the texts. It was written for The Sims 2 and moved here. A game only declares which copies it takes, what it supports, and how it looks. The Sims 2 (`sims2-mac/launcher/`) and Age of Mythology: Retold (`aomretold-mac/launcher/`) are the two examples.

| Piece | Where | What it does |
|---|---|---|
| Layout and controls | `launcher/LauncherLayout.swift` | The launcher, the wizard, the welcome, the confirmation, buttons, switches and lists. Every color, font and corner comes from `LauncherSkin` |
| Reading the helper | `launcher/LauncherHelper.swift` | Runs the game's helper and reads its lines (`HelperRun`, `HelperLine`, `HelperEnd`) |
| Copying the game | `macky/install.hpp` | Copies the original, resumes after a quit, a full disk or an unplugged one, and uninstalls. The original is only read; only a folder marked as ours is ever deleted |
| Lines | `macky/step_lines.hpp` | One JSON object per line: `{"step","state","done","total",...}`. States: `running`, `done`, `failed` (with `error`), `cancelled`. SIGTERM stops a step and keeps what is finished |
| Wizard | `launcher/LauncherPrepare.swift` | `PrepareRun` (state of the step list) and `PrepareSteps`, the four steps the player sees: *Your copy*, *Apple's tools*, *Prepare the game*, *Play*. A state of the launcher, never another window |
| What a game declares | `launcher/LauncherGame.swift` | `GameLauncher`: name, helper, sources of the copy (ready or coming soon), packs, mods, settings, skin and pictures. `run()` opens it |
| What it knows and does | `launcher/LauncherModel.swift` | `GameModel`: copies, disks, copying, preparing, playing, settings, report |
| The first run | `launcher/LauncherWizard.swift` | Every screen, from the welcome to Play |
| After it | `launcher/LauncherHome.swift` | Home, packs, your copy with the *Installation* steps, settings and legal notice |
| Updating the app | `launcher/LauncherUpdate.swift`, `macky/app_update.hpp` | [app-update.md](app-update.md) |
| Common commands of a helper | `macky/launcher_helper.hpp` | `texts`, `install_tools`, the *tools* step and running a program of the app that can be stopped |
| Checking the copy | `macky/copy_check.hpp` | Finds it in Steam's libraries; missing, incomplete, updating, older, newer; disk space added up per volume |
| Preparing | `macky/prepare.hpp` | The same "Preparing the game" the game itself uses ([preparacion-y-cache.md](preparacion-y-cache.md)) |

## The road every game follows

1. **Welcome**, without steps: logo, language (follows macOS by default) and one button.
2. **Your copy**: what is on this Mac is found first; the player only chooses. What cannot be used yet is shown disabled.
3. **Location**, only when more than one disk has room.
4. **Copy**: Pause, Cancel and Continue in view. Closing the app keeps what was copied.
5. **Mods**, only in a game that has them: a stop that only the player ends, because mods must be in place before preparing.
6. **Prepare**, then **Play**. From then on the app opens on the launcher with its menu: home, packs, your copy and settings.

## The list of steps

`macky/step_list.hpp`. A game declares its steps in order; the helper runs the ones that are pending and everybody else only reads lines. A step says three things: `key` (what its result depends on: hashes and versions, never dates), `present` (what it makes is there) and `run`.

```cpp
macky::steps::StepList list(state + "/prepare");
list.Add(copy);  list.Add(tools);  list.Add(capture);
list.Add(macky::prepare::X64TranslateStep(options));
list.Add(graphics);
return static_cast<int>(list.Run(out));   // 0 ready, 1 failed, 2 stopped
```

| Line | Means |
|---|---|
| `{"result":"steps","names":[...],"pending":[...],"run":"working"}` | first line of every run. `run`: `working` = another launcher (or MackyStore) is preparing it now, so this one starts `prepare` to watch it; `stopped` = it was paused or cut short, so the button says *Continue* |
| `{"step":...,"state":"running",...}`, `done`, `failed`, `cancelled` | as always, for each pending step |
| `{"result":"ready"}` | nothing is missing: Play |

- **Continue is just running it again.** Finished steps are in `prepare/steps.cfg`, written after their result reached the disk; a step keeps its own finished parts (copied files, compiled chunks, converted shaders). A capture cannot be cut in the middle: it starts again.
- **After an update** only the steps whose `key` changed run, and inside the translation only the files that changed.
- **Two at once** (the game's launcher and MackyStore): one works, the other passes on its lines. Pause in either one stops the work; if the one that works dies, the other goes on.
- **Translating x64** (`macky/prepare_x64.hpp`): one module per DLL and one for the exe in `<state>/modules`. No coverage.
- **Memory** (`macky/job_gate.hpp`): a compile job starts only if it fits in what macOS has free. It learns what a job costs from the ones that ended.
- **Protected code** (`macky/x64_recomp/x64_code_capture.hpp`): the capture is complete when the game reached its first picture and no new code appears. Cut short, it writes nothing.
- **Order for a protected game:** copy, tools, the DLLs (so the capture runs on translated code), capture, the exe with that capture, graphics. The game asks its store for its licence: with the store closed the step ends in `store_closed`, and nothing is written.
- **Pictures** (`macky/d3d12/graphics_step.hpp`): converts the shaders and builds the pipelines of the bundled list. Without Apple's Metal Shader Converter it ends in `converter_missing`; the app never carries it.
- **Apple's converter** (`d3d12::ConverterStep()`, right after *tools*): only for D3D12 games. The launcher reads the address from `config/metal-shader-converter.txt` on macky-core's `main` and opens it in the player's browser. **To change the version, change that one line and merge it**: no app needs an update (GitHub may take about five minutes). It must be an `https://developer.apple.com/` address, and one that signs the player in and goes on to the file: `services-account/download?path=...`, not `download.developer.apple.com`. Before the button, the launcher tells the player the three things that will happen (`converter_guide1` to `3`); if Apple's page changes, those texts change too.
- Test: `ctest -R step_list` stops and kills the helper in every step.

## One window

The launcher and the game are two programs, and macOS cannot share a window between them, so the game takes the launcher's place: its window appears exactly over the launcher's once it has something drawn, the launcher hides, and the window grows to its size or goes to full screen. On closing, the launcher comes back. `GameWindow` in `LauncherHelper.swift` is the launcher's half; `HideUntilTakeOver`, `TakeOverLauncherWindow` and `ReturnToLauncherWindow` in `macky/window_layer.hpp` are the game's.

## A launcher for another game

1. **`launcher/Main.swift`** with a `GameLauncher`. A feature that is not declared is not shown: no `mods`, no mods step; no `packs`, no packs section; with `packsAtHome` home shows them on tablets, lit or only carved, in place of the picture and of that section; a source with `ready: false` is listed as *Coming soon…*; without `playsUnprepared` there is no *Play slower*.
2. **A skin** (`LauncherSkin`): colors, fonts and shapes. With `stone` everything is carved in the rock of the loading wall instead (`LauncherStone.swift`: each piece is a list of cuts that one Metal shader carves; nothing is taken from the game's pictures but its logo). Pictures and fonts are read from the player's copy at run time and stay in memory. Never one of them in the repo or in the app: without a copy, the same screens are drawn with shapes and the title is written.
3. **A helper**, `tools/launcher_helper.*`, that answers with step lines:

| Command | Answers |
|---|---|
| `scan`, `check <folder>` | `{"result":"copy","state","source","root","exe","bytes","packs","in_place","installed","unfinished","origin"}`; `packs_unknown` when the store has not said which ones the player has (`steam_bridge::OwnedApps`); `scan` also `{"result":"steam","has_library","downloaded"}`. `state`: `ok`, `not_the_game`, `incomplete`, `updating`, `too_old`, `too_new`, `unsupported`, `not_for_players` |
| `steps`, `prepare`, `install_tools` | the list of steps, above |
| `play [slower]` | becomes the game. Exit 75 or 76 (`helper::PlayRefused`): it did not start |
| `settings`, `set <key> <value>` | `{"result":"settings","root","state_dir","setup","language","language_choice","log","surround","fullscreen","share","share_asked","reports","last_report"}`; only what the game supports |
| `art <root> [language]` | `{"result":"picture","name","png"}`, `{"result":"font","name","data"}` |
| `texts <folder>` | `helper::Texts` |
| `report <log> <zip>` | `helper::Report`: the log without names, paths or the query of any address |
| `failure <crash\|step> <where> <code> [<log> [<detail>]]`, `send_reports` | `reports::Command` (`macky/reports.hpp`), only for a game with `.reports`: `{"result":"reports","sent","refused","waiting","last_report"}` |
| `update_check`, `update` | [app-update.md](app-update.md) |
| `copy <root> <dest> <source>`, `remove <dest>`, `unpack <zip> <folder>` | only when the copy is installed by us |

4. **Texts:** the shared ones are `macky.launcher.*` in `locale/`. A game says it its own way with the same end of the key and its prefix: `sims2.launcher.welcome_text` wins over `macky.launcher.welcome_text`. Its own are the name (when it changes with the language), packs, mods and its legal line.
5. **CMake:** compile `macky-core/launcher/*.swift` with the game's, and make the launcher the `CFBundleExecutable`. The game stays next to it in `Contents/MacOS`. Name the helper in `Info.plist` (`MackyHelper`): that is how MackyStore finds the game.
6. **Check it:** `<launcher> --shots <folder>` writes every screen and state, and fails when a text is missing. `--opens` starts without a window and ends well if it could.

## Rules

- The game is installed in `<disk>/Library/Application Support/MackyGames/<Game>/Game` (the player's own Library on this Mac's disk): `GamePlace` in `LauncherHelper.swift`. A launcher never makes up another place. A Steam copy stays in Steam's folder.
- Offer only what works. A setting that the game does not read is not shown.
- The original copy is never changed and uninstalling never touches it, nor the saved games. It asks first.
- Nothing is sent without the player's yes. *Make report* leaves a `.zip` on the Desktop, without the user name or paths. *Send failure reports* is off until the player turns it on in *Settings*, and it is never tied to *Share data to load faster*.
- Motion stops with Reduce Motion, every control has a name for VoiceOver, and focus is drawn on the control that has the keyboard.
