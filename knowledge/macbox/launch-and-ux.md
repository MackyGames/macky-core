---
summary: MacBox launching and user experience: fixed launch profile and environment, environment sanitizing, per-run logs with JSON manifests, dry-run, engine passthrough, test tiers, CLI and double-click UX, validation report style
tier: advisory
last_verified: 2026-12-01
review_by: 2027-06-01
sources:
  - publisher: MacBox (scripts/macbox.py)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py
  - publisher: MacBox (scripts/runtime.py)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py
  - publisher: MacBox (scripts/engine.py)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/engine.py
  - publisher: MacBox (README.md)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md
  - publisher: MacBox (docs/validation.md)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/docs/validation.md
  - publisher: MacBox (Play MacBox.command)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/Play MacBox.command
  - publisher: MacBox (CONTRIBUTING.md)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/CONTRIBUTING.md
  - publisher: MacBox (AGENTS.md)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/AGENTS.md
  - publisher: MacBox (.github/workflows/ci.yml)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/.github/workflows/ci.yml
---

# Launching, diagnostics and UX in MacBox

> Facts only. See `setup-pinning-and-state.md` for engine, runtime and state.

## Launch profile and environment
<!-- tags: topic=development-process,binary-translation; platform=macos; concern=compatibility,quality; keywords=VICTORY_OUTPUT, VICTORY_RENDER_SCALE, WINEPREFIX, WINEDLLOVERRIDES, ROSETTA_ADVERTISE_AVX, perfil de lanzamiento -->
- The launcher has one hard-coded profile (console `series-x`, `VICTORY_OUTPUT=1920x1080`, `VICTORY_RENDER_SCALE=0.5`, `VICTORY_LOG=info`, empty `VICTORY_KEYS`); there are no per-game profiles. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- Profile values are applied with `setdefault`, so a user's own value, including an empty string, wins; the README calls out that empty values are honored. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- The environment builder first removes inherited compiler and Cargo variables (`CC`, `CFLAGS`, `RUSTFLAGS`, `CARGO_TARGET_*`, `HOST_*` and similar) so the build is isolated from the user's shell, then sets PATH, SDKROOT, a per-state `WINEPREFIX`, `WINEDEBUG=-all`, `ROSETTA_ADVERTISE_AVX=1`, `WINEDLLOVERRIDES` and `DYLD_FALLBACK_LIBRARY_PATH` pointing into the imported runtime. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py]
- Cache and data directories are passed to the engine as Windows paths (`Z:\...`) in `VICTORY_CACHE_DIR` and `VICTORY_DATA_DIR`, so Wine sees the state folder through the Z: drive. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- `run` first re-validates engine and runtime, stages the DXC and unwind DLLs next to the build outputs, then calls the engine's own `play-main-mac.sh`; user arguments are passed as separate argv items and no shell interprets them. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- `run --dry-run` prints the exact command and the `VICTORY_*`, `WINE` and `WINEPREFIX` environment as JSON without starting anything; `engine -- <args>` forwards arguments to the engine's `victory.sh`. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- A diagnostics build is selected by `VICTORY_DIAGNOSTICS=1` on both `build` and `run`, which adds the Cargo feature `diagnostics`. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md]

## Logs and process control
<!-- tags: topic=development-process; platform=macos; concern=quality,privacy; keywords=logs, manifest, exit code, killpg, SIGTERM, registro, diagnóstico -->
- Each build, run, engine and test command writes `<state>/logs/<UTC time>-<pid>-<label>.log` (stdout and stderr merged, also echoed live) and a `.json` manifest with the engine commit, command, cwd, a filtered environment and the exit code. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- The launcher prints the log path before the process starts, so the user sees where diagnostics go even if the run crashes. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- Logs stay local and contain personal paths; MacBox and CI never upload them, and the validation report says raw logs are not committed. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/docs/validation.md]
- The child process runs in its own session; on Ctrl-C the launcher sends SIGTERM to the process group, waits 15 s, then SIGKILL, and exits with 130. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- Output reading ends when the child exits even if Wine services that inherited stdout are still alive, so the launcher does not hang on a background wineserver. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]

## Updating the engine
<!-- tags: topic=development-process; platform=macos; concern=preservation,compatibility; keywords=engine update, new pin, engine.lock.json, actualización del motor -->
- The engine only changes when `engine.lock.json` changes; a new pin is a separate, explicit change with its own validation and attribution, and setup never follows a moving upstream branch. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/CONTRIBUTING.md]
- A new pin installs into a new `sources/halfwave-<commit>` folder while cache, data and wineprefix stay in the shared state folder; the code has no compatibility check or cache invalidation between pins. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/engine.py]
- Contributor rules require that setup never silently resets a modified checkout or replaces saves, and agent rules forbid `reset` or `clean` to make a checkout match its pin. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/AGENTS.md]

## Launcher UX and validation reporting
<!-- tags: topic=interaction,development-process; platform=macos; concern=usability,quality; keywords=cli, doctor, command file, double-click, validation report, experimental, interfaz de línea de comandos -->
- The whole interface is a command-line tool (`setup`, `doctor`, `build`, `run`, `engine`, `test`) started through a `macbox` shell wrapper around Python; there is no graphical app or progress bar. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- Errors are single lines prefixed `MacBox:` with exit status 1; `doctor` lists every missing file or mismatch at once and prints a single ready line when all checks pass. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- `Play MacBox.command` can be double-clicked in Finder after setup at the default location; on a non-zero exit it prints the status and waits for Enter so the Terminal window does not vanish. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/Play MacBox.command]
- A first run needs `setup`, then `build` (a Cargo build of the engine) and only then `run`; the README says `run` and `engine` also check or build the release executable before starting Wine. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md]
- The README labels the project experimental and states that a build or launch does not establish playable speed; it shows real `--help` and `doctor` output as screenshots and a maintainer-estimated progress figure. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md]
- The validation report separates wrapper tests (37 pass), native engine tests, Wine/GPU tests and a short launch check, and lists skipped and untested items, such as no gameplay, audio or controller coverage. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/docs/validation.md]
- `doctor` explicitly does not test gameplay; `test` runs wrapper tests by default, with `--engine` for native Cargo tests and `--wine` for the Wine suite using a separate prefix and cache. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md]
- CI runs only the Python wrapper tests and `bash -n` on the launchers, on Ubuntu and macOS runners; it runs no Wine, GPU test or game. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/.github/workflows/ci.yml]
