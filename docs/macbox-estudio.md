# MacBox study: what is useful for `macky-store` and `macky-core`

Study of `referentes/MacBox/` (aykhanium/MacBox, commit `35064f55dad52093df3dfcaa92418281a40f4526`) to decide how a game is installed, prepared and launched in our library app. The reference facts, without our recommendations, are curated in [`knowledge/macbox/`](../knowledge/macbox/) (`kb search "macbox"`). Every claim cites a file from the clone; what follows "Recommendation" is my own judgment.

## 0. Summary

- **What MacBox is:** a command-line launcher in Python (~600 lines in `scripts/`) to run **a single game** (`game_scarlett_master.exe`, profile `series-x`) with an external engine, the **Halfwave** project (Rust, `halfwave50/VIctory-macOS-halfwave50`, see `engine.lock.json`). It is not a general launcher or a store.
- **Which engine it uses:** the game runs as Windows x86-64 code under **patched CrossOver Wine 26.3 + Rosetta 2 + D3DMetal 4.0 beta 3** (Apple GPTK). Source: `README.md` "Requirements" and `THIRD_PARTY.md`. The README clarifies that the Python launcher "does not make the engine native ARM64". It is the opposite of our approach.
- **How it gets it:** only the engine is a `git fetch --depth=1` of a pinned commit. Patched Wine, LLVM-MinGW and DXC **are supplied by the user** (`--wine`, `--toolchain`, `--dxc`) and MacBox copies them; it neither downloads nor distributes them (`scripts/macbox.py`, `THIRD_PARTY.md`).
- **Other repos cited (not cloned):** `https://github.com/halfwave50/VIctory-macOS-halfwave50` (engine, commit `0351832a…`), `https://github.com/Marvisak/VIctory`, `https://github.com/pragyaangaur/VIctory-macOS` (Halfwave upstreams), `https://github.com/mstorsjo/llvm-mingw` (toolchain), `https://github.com/microsoft/DirectXShaderCompiler` (DXC), `https://www.codeweavers.com/crossover/source` (Wine). Historical MacBox commit with the XCL engine: `1c3082b56d1aa2199105dfe37ae50f520639d34c`.
- **The most valuable part for us is not the engine but the discipline:** a verifiable pin, atomic import, state outside the repo, a lock against concurrent operations, a `doctor` that lists every problem, a per-run log with a JSON manifest, and a validation report that separates what was measured from what was not tested.

## 1. Setup and first run

**What MacBox does**

| Topic | Mechanism | Evidence |
|---|---|---|
| Engine pinning | 40-hex commit + SHA-256 of `Cargo.lock` and of `play-main-mac.sh`; the lock is validated before use | `engine.lock.json`, `scripts/engine.py` (`_validate_lock`) |
| Fetching | Downloaded to a temporary directory, verified, and only then renamed to `sources/halfwave-<commit>`; if it fails, nothing is left installed | `scripts/engine.py` (`ensure_engine`) |
| Verification | HEAD == pin, clean `git status` including untracked files, hashes of two files; **it only reports, never does reset/clean** | `scripts/engine.py` (`verify_engine`) |
| Fetch safety | `core.hooksPath=/dev/null`, `fsmonitor=false`, no submodules | `scripts/engine.py` (`_git`) |
| Signatures | **None.** It trusts the commit hash and SHA-256 | same file |
| Runtime | Fixed list of files per component, `.victory-patches` stamp == `wine_patch_sha256`, D3DMetal `CFBundleVersion` == pin | `scripts/runtime.py` |
| Import | Copies with symlinks, rewrites dylibs (`otool -L`, `install_name_tool`, ad hoc `codesign` only on the changed copies), revalidates, renames atomically; if `runtime` already exists, it only validates | `scripts/runtime.py` |
| Environment checks | **Only `Darwin` + `arm64`.** macOS, Rosetta, Metal and disk space are in the README but **are not checked** | `scripts/macbox.py` (`main`) |
| Progress | None: a final `print` and the log path. No bar, no steps | `scripts/macbox.py` |
| Errors | One line `MacBox: <message>`, exit 1; `doctor` collects all problems | `scripts/macbox.py` |
| User steps | `setup` → `build` (Cargo) → `run`. Three commands and manual requirements (Rust 1.98.1 + target) | `README.md` "Set up" |

**Where we are today:** `macky-store/PLAN.md` defines the library, the importer (it checks "the presence of the required assets") and the launcher with `NSWorkspace`. "Preparing the game" (*Preparando el juego*) exists as a concept (`docs/nx2apple-estudio.md` §1.3, `docs/medicion.md`); there is no media version manifest and no pre-flight checks in the store plan.

**Does not apply:** Wine, prefix, Rosetta, D3DMetal, dylib relocation, a `build` step with Cargo, dependencies supplied by the user. Our `.app` carries `macky-core` inside, and the only local artifact is the `macky_recomp` `.dylib`.

**Gap and recommendation**

1. **Verify the media against a known-version manifest**, like `engine.lock.json` but on the player's side. `macky-store` computes SHA-256 of the key files of the imported game (the `.exe` and the data that determine addresses and formats) and compares them with a per-game table (`<juego>-mac/`, outside git if it contains hashes of proprietary data; hashes alone are not protected content, to be confirmed with Esteban). If they do not match, say which version it is and that it is not supported, before spending minutes in "Preparing". It is the most direct lesson from MacBox.
2. **Make the run atomic and resumable:** "Preparing the game" writes to `<destino>.partial` and renames at the end, like `ensure_engine` and `import_runtime`. A shutdown halfway through does not leave a half-done state that the check accepts as good.
3. **Add the checks MacBox leaves undone**, before starting: macOS ≥ 26 (Metal 4 is the baseline, `macky-core/AGENTS.md`), Apple Silicon, estimated free space for the `.dylib` and the shader files (plus margin), and that `~/Documents/Games` is available. One screen with all problems at once (the `doctor` pattern), each with its action.
4. **Real progress:** named steps (verifying media, generating native code, compiling shaders) with a percentage; it is what MacBox lacks and what `PipelinePrewarmer` can already report (`docs/dxmt-metal4-estudio.md`, `PrewarmAsync(..., done)`).
5. **Signing:** we sign the `.app` with Developer ID, which is a stronger guarantee than MacBox's unsigned hash. Do not copy its trust model; see the note on the locally generated `.dylib` in `docs/nx2apple-estudio.md` §3.2.

## 2. Where everything is stored

**What MacBox does**

- Everything in `~/Library/Application Support/MacBox` (or `MACBOX_HOME` / `--home`): `sources/halfwave-<commit>/`, `runtime/`, `cache/`, `data/` (saves), `wineprefix/`, `logs/`, `config.json`, separate test folders. The game stays wherever the user has it; only its path is stored. Source: `scripts/macbox.py`, `README.md` "Set up".
- **It refuses to write state inside the repo** (`main`: "Keep MacBox state outside the repository").
- `config.json` is written with a temporary file + `replace`; mutating operations take an exclusive `flock` and fail with a clear message if another one is in progress (`exclusive`).
- **Migration:** `setup --state-from` copies `cache`, `data`, `wineprefix` from an old installation; it refuses if state already exists, if Wine/the game is running, or if there are symlinks pointing outside; the README says to keep the original installation (`copy_state`). `docs/validation.md` compares SHA-256 of everything copied.
- **Uninstall:** does not exist. There is no command and no garbage collection: every pin leaves its `sources/halfwave-<commit>` folder behind.
- **iCloud:** does not appear in the repo. Saves live in Application Support, which is not synced.
- **Updating the engine without breaking saves:** changing the pin creates another engine folder and reuses `cache/`, `data/` and `wineprefix/` from the same state. There is no schema version and no cache invalidation between pins, and `import_runtime` does not replace an existing runtime: if the Wine pin changes, `validate_runtime` fails and there is no upgrade path.

**Where we are today:** `ConfigureGameSaveRoot` (`include/macky/win32_vfs.hpp`, `src/win32_shims/win32_vfs.cpp:1105`) already separates saves into `~/Documents/Games/<Juego>/` and caches into `~/Library/Application Support/MackyGames/<Juego>/`, and applies "Keep Downloaded" only once per Mac with a marker outside iCloud, without fighting the user if they untick it. **Here we are ahead of MacBox**: its most important data (the saves) sits in an unsynced folder with no uninstall plan.

**Gap and recommendation**

6. **State schema version:** a `state-version` file in `app_support_dir` (not in iCloud) to migrate or invalidate caches when `macky-core` changes. MacBox does not have it, and it is its clearest gap. It ties in with the pipeline archive key (`metal_pipelines_v<N>`, `docs/dxmt-metal4-estudio.md`).
7. **Uninstall and cleanup in `macky-store`:** "Remove game" deletes the `.app` and the `Application Support` cache, and **asks separately** about the saves in `~/Documents/Games/<Juego>/` (kept by default). A "Free up space" action deletes only the regenerable caches, because "Preparing the game" rebuilds them. With per-game `.app`s this is safe; MacBox leaves that task to the user.
8. **Per-game lock:** `flock` on a file in `app_support_dir` so that two "Preparing" runs, or a cleanup while playing, never run at once. Short, cheap, and it covers the double-click case in `macky-store`.
9. **Importing saves from elsewhere** (from a Windows installation or another Mac) with the `copy_state` pattern: copy to a temporary location, validate, rename, **never replace** existing saves. It fits the "Save and Mod Manager" in `macky-store/PLAN.md`. Our own fact: the backup must be a `.zip` in a folder the user chooses, not a second copy inside Documents.

## 3. Launch, profiles, diagnostics and updates

**What MacBox does**

- **Single fixed profile** (`series-x`, 1920×1080, scale 0.5, log `info`, empty `VICTORY_KEYS`) applied with `setdefault`: whatever the user already defined wins, even an empty value (`configured_environment`). There are no per-game profiles.
- **Isolated environment:** it removes inherited build variables (`CC`, `RUSTFLAGS`, `CARGO_TARGET_*`…) and sets `WINEPREFIX`, `WINEDEBUG=-all`, `ROSETTA_ADVERTISE_AVX=1`, `WINEDLLOVERRIDES`, `DYLD_FALLBACK_LIBRARY_PATH` (`scripts/runtime.py`, `environment`). Arguments are passed as argv, without a shell.
- **Diagnostics:** every run writes `logs/<UTC>-<pid>-<label>.log` and a `.json` with commit, command, filtered environment and exit code; the path is printed **before** starting (`run_logged`). Logs are never uploaded (`docs/validation.md`).
- **Process control:** its own session, `SIGTERM` to the group and `SIGKILL` after 15 s; it finishes even if a `wineserver` inherits the output.
- **`run --dry-run`** prints the command and environment without launching; `engine -- <args>` forwards to the engine.
- **Updates:** only when `engine.lock.json` changes, as an explicit change with its own validation (`CONTRIBUTING.md`).

**Where we are today:** `macky-core` environment variables (`MACKY_GPU_LEGACY`, `MTL_DEBUG_LAYER` in `macky-core/AGENTS.md`), measurement in `docs/medicion.md`; there is no common per-game log format in `macky-store`.

**Does not apply:** `WINEPREFIX`, `WINEDLLOVERRIDES`, `ROSETTA_ADVERTISE_AVX`, `Z:\` paths, staging `dxcompiler.dll`/`libunwind.dll`, a `build` before `run`.

**Gap and recommendation**

10. **Per-run log with a manifest**, like `run_logged`: `~/Library/Logs/MackyGames/<Juego>/<UTC>-<pid>.log` + `.json` with the `macky-core` version, verified media hash, active `MACKY_*` variables and exit code. A "Copy diagnostics" button in `macky-store` packages them **with personal paths replaced** (`$HOME`). Nothing is uploaded automatically; NX2Apple rejected telemetry by default and MacBox does not have it either (`docs/nx2apple-estudio.md` §5).
11. **Per-game profile in a `config.json` next to the state**, with the same `setdefault` rule: whatever the player already set is not overwritten. Only if the game has real options (resolution, scale); do not invent profiles that have nothing to decide.
12. **Updating `macky-core` in an already prepared game:** when the schema version changes (item 6), `macky-store` offers "Update", which repeats "Preparing the game" with the same screen, **leaving saves intact**. First the check (`doctor`), then the atomic change. An equivalent `--dry-run` (print which paths and which cache would be touched) is useful for tests and for support.

## 4. Launcher UX for a non-technical person

MacBox is not designed for that, and does not pretend otherwise: it asks for Rust, an already patched Wine and three commands in Terminal. The `README.md` calls it "Experimental software". What is worth reusing:

| What it does well | How to apply it in `macky-store` |
|---|---|
| `doctor` lists **everything** missing at once and ends with a "Ready" line | A "Check game" screen with a list of checks, each with its action (relink media, free up space, update macOS) |
| One-line error with a fixed prefix, no stack trace | One-sentence human message + what to do + "Copy diagnostics". No exit code on screen |
| `Play MacBox.command` waits for Enter if it failed, so the window does not disappear | An app has no terminal: if the game closes with an error, `macky-store` shows a notice with the log; it does not silently return to the library |
| An honest validation report: it separates what was measured, what was skipped and what was not tested (`docs/validation.md`) | Same discipline in the catalog's "Playable" status: do not promise FPS that were not measured (`docs/medicion.md`) |
| It does not promise what it does not know ("does not establish performance or compatibility") | Per-game status labels (Playable / With bugs / In testing) with the date and the Mac of the last verification |

What is **not** a model: the three-command flow with local compilation, the empty screen for minutes without progress, and the lack of uninstall.

## 5. Summary of recommendations

| # | For | Recommendation | Priority |
|---|---|---|---|
| 1 | `macky-store` | Verify the media SHA-256 against a per-game manifest before preparing | High |
| 2 | `macky-store` | Atomic (`.partial` + rename) and resumable "Preparing the game" | High |
| 3-4 | `macky-store` | Pre-flight checks (macOS ≥ 26, space, Documents) on a single screen, with step-by-step progress | High |
| 6 | `macky-core` | `state-version` in `app_support_dir`, tied to the cache key | Medium |
| 7-8 | `macky-store` | "Remove game" that asks about saves, "Free up space", per-game `flock` | Medium |
| 9 | `macky-store` | Import and back up saves with copy to temp + validation, never replace | Medium |
| 10 | `macky-core`/`macky-store` | Per-run log (`.log` + `.json`) and "Copy diagnostics" without personal paths | Medium |
| 11-12 | `macky-core`/`macky-store` | Per-game profile with `setdefault`; core update with the same screen | Low |

## 6. What NOT to copy, and licenses

- **MacBox code:** the new launcher is **GPL-3.0-or-later** (`LICENSE`, `THIRD_PARTY.md`); the historical version, **GPL-2.0-only**. No code is copied; mechanisms are only studied and cited. The patterns above (pin, `.partial`, `flock`, run log) are general ideas, reimplemented from scratch.
- **Halfwave:** declares GPL-3.0-or-later, **but excludes `bcpack-tables.bin`** from its license (`THIRD_PARTY.md`, "BCPack table exception"). It is neither vendored nor used; MacBox makes clear that fetching the project does not clarify that right.
- **D3DMetal 4.0 beta 3:** proprietary to Apple (GPTK), under separate terms, **supplied by the user and not redistributed**. We do not use it, and `docs/directx-arquitectura.md` already marks it as blocked by its license. CrossOver and its patches: CodeWeavers source, also not included.
- **The "user supplies the runtime" model:** exists in MacBox because of its licensing situation. We do not adopt it: our `.app` is self-contained and the player only supplies their media.
- **No trust through signatures:** MacBox verifies with hashes, not signatures; do not copy that as a guarantee. We sign with Developer ID.
- **Repo rules that do match ours:** no game assets in git, no credentials and no personal logs; MacBox's `.gitignore` blocks game containers, `*.exe`, `*.dll`, `*.dylib` (`.gitignore`, `AGENTS.md`).

## 7. Limits of this study

Only the repository was read (nothing was run and Halfwave was not cloned). MacBox's performance and compatibility comparison comes from its `docs/validation.md`, measured on an M5 Max with macOS 27.2, and is not extrapolated to other Macs. What Halfwave does internally was not studied; it is not part of the question.
