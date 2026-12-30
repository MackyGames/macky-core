# In-game test scripts (`macky/guion.hpp`)

A **script** (*guion*) is a text file that the game itself reads and runs step by step, hands-free: it waits, clicks, presses keys, captures the frame as a PNG and quits. Every step leaves a line in the log, so an agent tests a path through the game in **a single call**:

```bash
tools/macky run <juego>.app --env MACKY_GUION=/ruta/guion.txt \
  --until "MACKY_GUION end" --fail "MACKY_GUION .* fail" --max 300
```

Instead of manual clicks + screenshots + `pgrep` + `tail`, the chat receives the `run` summary with the `MACKY_GUION` lines and the path of each PNG.

- **Off by default:** without `MACKY_GUION` nothing is created (no thread, no pipe, no copy of the log).
- **Reference project for the mechanism:** daisy's `M64_TEST` driver (`referentes/daisy/runtime/m64/m64test.m`, see [daisy-estudio.md](daisy-estudio.md)): drive the app from inside its own process and print one line per step. PolyForm NC license: it was studied, no code was copied.
- **Code:** `include/macky/guion.hpp`, `src/guion/guion.cpp` (format and step machine), `src/guion/guion_sdl.cpp` (keys and text through the SDL queue), single-frame capture in `X86HybridExecutor::RequestFrameCapture` + the D3D9 bridge. Test: `ctest -R guion` (`tests/test_guion.cpp`, fake clocks and hooks).

## Format

One step per line; `#` starts a comment; arguments are separated by spaces and `"in quotes"` keeps spaces (`\"` inside).

| Step | What it does |
|---|---|
| `wait 5s` / `wait 500ms` | Waits on the **game clock** (virtual in macky games: deterministic, does not depend on the Mac's speed) |
| `wait 120 frames` | Waits for N `Present` calls that drew something (`frame` is also accepted) |
| `wait_log "text" [60s]` | Waits for a stdout/stderr line containing the text, written **after** the step started |
| `wait_draws 1000 [60s]` | Waits for a frame with at least N draw calls (a heavy scene already on screen) |
| `wait_state <name> [60s]` | Waits for a game-specific state (`Hooks::state`). Built-in states: `game` (executor running) and `drawing` (first drawn frame) |
| `click <x> <y>` / `right_click <x> <y>` | Click at **game** coordinates (the guest client area, back-buffer coordinates), not Mac window coordinates |
| `key <name>` | Presses and releases a key or `+`-separated modifier chord by SDL name: `Escape`, `Return`, `Space`, `F1`, `A`, `Left`, `Ctrl+Shift+C`, `Cmd+A`… Modifiers `Ctrl`/`Shift`/`Alt`/`Cmd`/`Gui` map to `Left Ctrl`/`Left Shift`/`Left Alt`/`Left GUI` (pressed in order, released in reverse); single key names containing `+` such as `"Keypad +"` are matched directly first |
| `type "text"` | Text as if typed (UTF-8) |
| `capture <file.png> [10s]` | The next drawn frame as a PNG. Relative paths go under `MACKY_GUION_SALIDA` (default `/tmp/macky_guion`) |
| `limit <N>s` | Default timeout for `wait_*`, inputs and game commands from that point on (120 s at the start) |
| `quit` | Ends the script (`end ok`) and asks the game to close (`Hooks::quit`) |
| `<game command> args…` | `Hooks::commands` |

**Spanish aliases (transition).** The old words are still accepted so existing scripts keep working:
`esperar` (`wait`), `esperar_log` (`wait_log`), `esperar_draws` (`wait_draws`), `esperar_estado` (`wait_state`),
`clic` (`click`), `clic_derecho` (`right_click`), `tecla` (`key`), `escribir` (`type`), `captura` (`capture`),
`tope` (`limit`), `salir` (`quit`), `cuadros`/`cuadro` (`frames`/`frame`), and the states `juego` (`game`) and
`dibujando` (`drawing`). Write new scripts in English.

- The `[N s]` timeouts are **wall-clock** seconds: if the virtual clock freezes, the step still fails.
- A click or key the game cannot receive yet (the emulator has not started) is retried every tick until the timeout.
- A failure stops the script and calls `Hooks::quit`: a hands-free run always ends. A script that finishes without `quit` leaves the game open (so you can look at it).

## Log lines

```text
MACKY_GUION start 9 steps (/path/guion.txt)
MACKY_GUION step 3 running wait_draws 1000 120s
MACKY_GUION step 3 ok 1412 draws in the last frame (14.2 s)
MACKY_GUION step 4 ok /tmp/macky_guion/barrio.png 1552x1008 non-black 97% (0.1 s)
MACKY_GUION step 5 fail not seen "Lot loaded" in 60 s (60.0 s)
MACKY_GUION end fail step 5            |   MACKY_GUION end ok 9 steps in 152.3 s
```

- `running` is printed when each step starts: if the run hangs, the last `running` line says where.
- `non-black N%` is the fraction of pixels that are not black: 0 % is almost always an empty capture.
- `wait_log` ignores lines that start with `MACKY_GUION` (the `running` line of its own step would match itself). Do not put the word `fail` in a `wait_log` text: the `running` line would match `--fail "MACKY_GUION .* fail"`.
- An unreadable or malformed file gives `MACKY_GUION fail <file> line N: <reason>` + `MACKY_GUION end fail step 0` and closes the game.
- `tools/macky run` still accepts the old Spanish log words (`inicio`, `paso`, `va`, `fallo`, `fin`) for one transition, but the runtime only emits the English ones above.

## The capture

`capture` asks the executor for **one** frame (`RequestFrameCapture`). The D3D9 bridge marks the next `Present` as a capture, reads the back buffer from the GPU to the CPU only on that frame and hands it over; if the frame drew nothing, it waits for the next one. While there is no request it costs nothing (it is an atomic). It is the game's back buffer at the resolution the game asked for (Sims 2: 1552×1008, even though the Metal layer is 3104×2016; it includes the margin the engine does not show), not the window's drawable: the `CAMetalLayer` drawable is `framebufferOnly`, and reading it would force a change to presentation.

Pending: capture only exists in the x86 D3D9 bridge. DirectDraw (`x86_ddraw.cpp`), D3D12/DXGI and the x64 executor do not implement it yet; a game on those paths returns `false` from `request_frame` and the step fails with a clear reason.

**x64 games (`macky/x64_game_host.hpp`, AoM's harness `test_x64_hybrid aom` with `MACKY_X64_AOM_WINDOW=1`).** `X64GuionHooks` gives the virtual clock, `click` (pushed into SDL's queue at the window point of the guest client pixel, so it takes the physical mouse's path: SDL → `GuestInput` → `HostInput` → `WM_*`), `key`, `type`, the state `game` (alias `juego`) and `quit`. There is no drawn-frame counter or capture on the D3D12 path yet: wait with `wait_log "present dump #1500 "` (with `MACKY_DUMP_PRESENT_DIR/EVERY/LIST`) or `wait_log "Present #1500 "` (`MACKY_AT_TRACE=1`, every 60th Present) and take pictures with the present dump. Click coordinates are guest client pixels (AoM full screen on a 3024 × 1964 panel: the back buffer's pixels).

AoM's harness also takes `orden <file>`: the step waits until `<file>` exists, runs its single line (`clic X Y`, `clic_derecho X Y`, `tecla NAME` or `nada`) through the same hooks and deletes it. A long run can then be driven screen by screen: look at the latest present dump, write the next input, without restarting a game that takes ~14 minutes to reach its menus.

`MACKY_X64_AOM_PROFILE=<dir>` keeps the guest's `C:\Users\macky` (and the isolated Steam folder) in `<dir>` between runs; without it every run is a first start in a scratch folder. Never point it at the player's real saves.

AoM's harness signs in with the real Steam account, so account writes are isolated (always on, `x64_steam_isolation.hpp`): Steam Cloud files, stats and achievements stay in `<profile>/steam_isolated`, and Workshop, inventory, leaderboard, screenshot and favorites writes are refused with a `[steam isolated]` line. This is test isolation, not product behavior. It covers Steam only: what the game sends to its own servers (PlayFab, RelicLink) still goes out.

## Template for another game

What a new game (AoM, NFSU2…) does to get scripts. Everything generic is already in macky-core; the game only wires hooks into its host loop. Full reference: `sims2-mac/src/main.cpp` (search for `MACKY_GUION`) and `sims2-mac/guiones/`.

### 1. Minimum hooks (`macky::guion::Hooks`)

| Hook | Required | How Sims 2 does it |
|---|---|---|
| `game_seconds` | Yes (if missing, `wait Ns` uses the wall clock) | `exec->PeekVirtualMicros() / 1e6`, 0 while the executor does not exist |
| `drawn_frames` | Yes | `exec->PresentCountersNow().drawn_presents` |
| `last_frame_draws` | Recommended | `exec->PresentCountersNow().last_draws` |
| `click(x, y, boton)` | Yes | `WM_MOUSEMOVE` + `WM_xBUTTONDOWN/UP` with `lParam = y << 16 \| x` through `PostHostWindowEvent` (the same `post_click` as `MACKY_AUTOCLICK`); `false` without an executor |
| `key` / `text` | Yes if the game uses the keyboard | `macky::guion::SdlKeyHook()` for keys (single keys and `+`-separated chords through SDL's queue); `macky::game::PostText` for text (posts `WM_CHAR` directly via `HostKeyboard::OnText` to avoid `sdl2-compat` 2.32.76's crash on synthetic `SDL_PushEvent(SDL_TEXTINPUT)`). Both wrapped in "there is an executor" (`X86GuionHooks` / `X64GuionHooks`) |
| `request_frame(cb)` | Yes | `exec->RequestFrameCapture(cb)`; `false` without an executor |
| `quit` | Yes | The same path as SIGTERM (`force_quit`: saves HKCU, `RequestStop`, writes coverage). **Not** `WM_CLOSE`: the game may open its own "quit?" dialog and sit waiting |
| `state(name)` | Optional | `game` (executor running; alias `juego`), `drawing` (first frame that draws; alias `dibujando`); `-1` for an unknown name |
| `commands` | Optional | None yet |
| `wall_seconds`, `log` | No (tests only) | Left untouched |

Hook rule: **they never block**. If it is not possible yet (no window, loading), they return `false`/`0` and the step retries on the next tick.

### 2. Exact steps

1. `#include "macky/guion.hpp"` in the game's `main`.
2. Before the host's main loop, build the `Hooks` from the table and create the runner:
   `std::unique_ptr<macky::guion::Runner> guion = macky::guion::FromEnv(std::move(hooks));`
   (returns `nullptr` without `MACKY_GUION`; it already copies stdout/stderr for `wait_log`).
3. On **every tick** of the main loop (the SDL thread, not the guest thread): `if (guion) guion->Tick();`. It does not block; several instant steps can run in the same tick.
4. If the game goes through a bridge that does not capture (DirectDraw, D3D12, x64), `request_frame` returns `false` until that bridge calls `exec->DeliverFrameCapture(w, h, bgra)` in its `Present` when `exec->FrameCapturePending()`; copy the pattern from `PresentFrame` in `x86_d3d9_bridge.cpp` (`once_capturing`).
5. Write an example script in `<juego>/guiones/` (startup → key screen → `capture` → `quit`) with the coordinates for **its** window size noted at the top, and a short `guiones/README.md` with the `run` command.
6. If the game has a moment the log does not mark and virtual time is not enough (menu ready, save loaded), add a state in `Hooks::state` that reads something game-specific (a guest variable, an executor counter) instead of waiting blind for seconds.
7. Verify: `ctest -R guion` in macky-core, build and sign the `.app`, and run the example script with `tools/macky run … --until "MACKY_GUION end" --fail "MACKY_GUION .* fail"`.

### 3. How to choose the waits

- **Most robust:** `wait_log` with a line the game or the runtime already prints, or `wait_state` with a game-specific state.
- **Heavy scenes:** `wait_draws N` (a menu draws dozens of draws; a world, hundreds or thousands).
- **Virtual time** (`wait Ns`): deterministic across runs on the same Mac, but fragile if load times change; use it for screens with no other signal.
- `wait N frames` is useful to let a scene settle before `capture`.
