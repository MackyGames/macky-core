# Game recipe: what Sims 2 taught us

`sims2-mac` is the port that works end to end: it starts fast, plays at 60 Hz, saves, quits cleanly and tests itself. This page collects **how it was built** and **which parts of its `main()` now live in macky-core**, so the next game starts with all of that on day one (2026-12-09).

## Host pieces in macky-core

They used to be copied in `sims2-mac/src/main.cpp`. The game now supplies only what is its own.

| Piece | Header | What it does | What the game supplies |
|---|---|---|---|
| Launch | `macky/game_launch.hpp` | `launch.cfg` (exe, module, console, coverage, cache, full screen, the game's own keys in `extra`), the common flags (`ReadLaunch`: `--exe`, `--native-module`, `--no-native-module`, `--no-prepare`, `--max-steps`; the game's own in `unknown_args`), state folder, per-exe names (`PerExeName`), atomic write with `.bak`, open-file limit | Its `game_id` and log tag |
| Cursor | `macky/sdl_cursor.hpp` | The guest's `SetCursor`/`ShowCursor` as the native cursor, animated `.ani` included | Nothing |
| Guest | `macky/game_guest.hpp` | What the host needs from the running game, for any executor: post a window message, message-pump counter, stop, lock keys. `X86Guest` (32-bit), `X64Guest` (64-bit, through the USER32 window shims) | Nothing |
| Input | `macky/game_input.hpp` (`GuestInput`; `X86HostInput` in `x86_game_host.hpp` for the x86 executor) | Keyboard, text, focus (`WM_ACTIVATEAPP`, keys released on focus loss), Caps/Num Lock, `WM_MOUSELEAVE`, Ctrl+click as right click, accumulated trackpad scroll, clicks on the bars dropped | A `PointMapper` (where its picture is in the window) and, when needed, a `key_filter` |
| Close | `macky/close_flow.hpp` | `WM_CLOSE` to the game, native dialog when it stops reading messages, signals, forced exit after 15 s; works on a `Guest`, every side effect is a hook in `Options` (clock, dialog, flush, discard quits, exit, log), tested headless in `test_close_flow` | Title and log tag |
| Test script | `X86GuionHooks` | `macky/guion.hpp` hooks over the executor: clock, frames, click, keys, states `game`/`drawing` (aliases `juego`/`dibujando`), capture, `quit` | Its own states, if any |
| Services | `InstallX86Services` | Dev console, *Send performance data…*, shared cache | Ids, paths, seed public key |
| Summary | `X86RunSummary` | The `x86: N steps in S s` line with the lifted-code counters | Nothing |
| Prepare | `macky/prepare_screen.hpp` | "Preparing the game" over `macky::prepare`: no Command Line Tools, "play now", pipelines in the title | `recomp_args` (e.g. `--lift-section .securom`) or the decrypted snapshot |
| Boot screen | `macky/boot_screen_d3d9.hpp` | `boot_screen` over the host's own D3D9 device, redrawn only on change | Its `Style` (logo, colors) |
| Loading bar | `macky/progress_plan.hpp`, `macky/loading_overlay.hpp` | One bar for the whole start, each stage as long as it really takes on this Mac; VoiceOver; the stone wall over an x64 game's window ([details](preparacion-y-cache.md#one-bar-for-the-whole-start-mackyprogress)) | Its stages with measured defaults, and its look |
| Registry | `macky/win32_registry.hpp` | `RegSetSz`, `RegSetDword`, `EnableHkcuPersistenceIn(state_dir)` | The keys its real installer writes |

What stays in Sims 2 because it is its own: EA's registry seeding, the engine's 10 px margin (`GameContentSize`, 0x696235), `userProps.xml`, skipping the intro, the Delete key, Cmd+A as its select sequence, the language mapping, preparing its shaders from `Materials.package`, and its CPU translator (the coverage module).

## Skeleton of an x86 game's `main()`

A 64-bit game follows the same steps with an `X64Guest` over its `X64HybridExecutor` (after `RegisterX64User32WindowShims`) for input and close.

1. `HomeDir`, `StateDir`, `ReadLaunch` (launch.cfg + argv); `diag::StartLogCapture`; `RaiseOpenFileLimit`.
2. `ConfigureGameSaveRoot`; `SDL_Init`; `locale::Init` (after SDL, before menus).
3. A window the shape of the display (`PickWindowSizeForDisplay`), native full screen (`EnableNativeFullscreen`, `StartInNativeFullscreenIfWanted`).
4. `SetPipelinePrepareProgress` with `SDL_PumpEvents`, so the app keeps answering (the title of the window is the name of the game and nothing else), `CreateDevice`, `BootScreenD3D9` with the game's style.
5. Game root, `EnableHkcuPersistenceIn`, registry seeding.
6. The exe by SHA-256 (`macky::sources::InspectExe`), coverage and module named with `PerExeName`, `RunPrepareScreen`.
7. `InstallX86Services`, `locale::InstallMenu`, the executor thread (`ClockPolicy::kWallSync`, `LoadLiftedModule`, `RunFromEntry`, `X86RunSummary`).
8. Host loop: `SdlCursorPresenter::Update`, `guion->Tick`, `CloseFlow::Tick`, events (`SDL_QUIT` to `CloseFlow::OnQuitEvent`, the rest to `GuestInput::OnEvent`), direct presentation (`DirectPresent`).
9. Exit: `RememberFullscreen`, `FlushHkcu`, `shared_cache::MarkCleanExit` on a clean exit.

## How the work was done

- **DRM last.** First the game runs from an unprotected copy (for Sims 2, the one these docs call `dev-copy`); SecuROM and Steam came later, with their own snapshot of the decrypted code.
- **Fixes by family, with a test.** A symptom is fixed for its whole family of calls (all of `Reg*`, the whole window message) and lands with its `ctest`. The row goes to `docs/sintomas.md`.
- **Disassemble before changing.** No assumption about the exe without reading the function (`tools/macky`, `analyze_pe`); the address is quoted in the comment (e.g. 0x696235).
- **Coverage, then recompile.** The game records coverage while playing; `data: coverage…` commits bring it to `data/` (metadata only) and `macky_recomp` builds the module on the player's Mac. Never a `.dylib` in git or in the bundle.
- **Everything inside the `.app`.** Helper, coverage, texts and seeds ship in the bundle; the player installs nothing else (except the Command Line Tools, which the screen explains).
- **Release by default and wall clock** (`kWallSync`); `MACKY_CLOCK=det` only for debugging.
- **A faithful registry.** Seed what a real install leaves, `ExpectAbsent` for what is missing there too, the player's HKCU kept as JSON. Honest D3D caps.
- **Test scripts and A/B switches.** Every scene that matters has a script (`guiones/`), and every behavior change an environment switch to compare. Script clicks are in game coordinates for one window size: when the size changes, measure them again (Sims 2's UI is centered, so a wider window shifts x by half the difference).
- **Nothing on `main` without a PR**, and only after `ctest` and the script pass.
- **Knowledge about the exe in `knowledge/exe/`**; decompiled output and dumps in `re/`, outside git.

## Folders of a game repo

`tools/macky new <game>` creates the repo with `README.md`, `LICENSE` and `.gitignore` from `tools/templates/`.

```
<game>-mac/
  AGENTS.md            own context; general rules in ../AGENTS.md
  src/main.cpp         the skeleton above
  src/<own>.cpp        registry, languages, key filters, shaders
  locale/              <code>.strings with the game's own prefix
  data/                coverage and seeds (metadata only)
  guiones/             in-game test scripts
  knowledge/exe/       findings about the exe, with addresses
  re/                  outside git
```
