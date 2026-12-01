---
summary: MacBox setup and state: pinned engine checkout and its verification, user-supplied Wine/toolchain/DXC runtime import and relocation, platform checks, state folder layout, state import, locking, no uninstall or update path for the runtime
tier: advisory
last_verified: 2026-12-01
review_by: 2027-06-01
sources:
  - publisher: MacBox (engine.lock.json)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/engine.lock.json
  - publisher: MacBox (scripts/engine.py)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/engine.py
  - publisher: MacBox (scripts/runtime.py)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py
  - publisher: MacBox (scripts/macbox.py)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py
  - publisher: MacBox (README.md)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md
  - publisher: MacBox (THIRD_PARTY.md)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/THIRD_PARTY.md
  - publisher: MacBox (AGENTS.md)
    url: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/AGENTS.md
---

# Setup, pinning and state in MacBox

> Facts only. MacBox (aykhanium/MacBox, GPL-3.0-or-later) is a Python launcher around an external Rust engine (Halfwave) that runs under patched CrossOver Wine 26.3 on Rosetta with D3DMetal 4.0 beta 3. What macky-core should do with this is in `docs/macbox-estudio.md`.

## Engine pin and verification
<!-- tags: topic=development-process; platform=macos; concern=security,quality; keywords=engine.lock.json, pinned commit, sha256, shallow fetch, verify_engine, hooks disabled, pin del motor, verificación -->
- The engine is a git repository pinned in `engine.lock.json` by a 40-hex commit, the SHA-256 of `Cargo.lock` and of `tools/macos/play-main-mac.sh`, plus Rust, target, LLVM-MinGW, CrossOver, Wine patch SHA-256 and D3DMetal versions. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/engine.lock.json]
- The lock is validated before use: repository must be a non-empty string and the three digests must be lowercase hex of the exact length, otherwise setup stops. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/engine.py]
- Setup fetches only the pinned commit into a scratch directory (`git init`, `fetch --depth=1 --no-tags --no-recurse-submodules origin <commit>`, detached checkout), verifies it, and renames it into `sources/halfwave-<commit>` so a failed fetch or verification leaves no installed engine. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/engine.py]
- Every git call runs with `core.hooksPath=/dev/null`, `core.fsmonitor=false` and submodule recursion off, so a fetched repository cannot run hooks during setup. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/engine.py]
- Verification checks HEAD equals the pin, that `git status --porcelain --untracked-files=all` is empty, that the directory is a real checkout root (not a symlink) and that the two hashed files match; it only reports problems and never resets or cleans the checkout. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/engine.py]
- Integrity rests on a git commit hash plus file SHA-256 values in the lock; the code contains no signature check. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/engine.py]

## Runtime import and checks
<!-- tags: topic=development-process,binary-translation; platform=macos; concern=compatibility,quality; keywords=wine, crossover, d3dmetal, rosetta, otool, install_name_tool, codesign, runtime import, importar runtime -->
- Setup does not download Wine, the toolchain or DXC; the user passes `--wine`, `--toolchain`, `--dxc` (all three together) and `--game`, and MacBox copies them into `<home>/runtime/{wine,toolchain,dxc}`. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- The README states that an arbitrary Wine or CrossOver installation is not an equivalent replacement for the prepared, patched build. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md]
- The runtime check looks for a fixed list of files per component (for example `bin/wine`, `lib/wine/x86_64-unix/ntdll.so`, the D3DMetal framework binary and `libdxcompiler.dylib`, `dxc.exe`, `dxil.dll`) and that tools are executable. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py]
- The Wine build is identified by a `.victory-patches` stamp file that must equal `wine_patch_sha256`, and D3DMetal by `CFBundleVersion` in its `Info.plist` that must equal the locked version. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py]
- Import copies each source with symlinks preserved into a hidden temporary folder inside the state folder, rewrites the copied dylibs, re-validates, then renames the whole `runtime` folder into place atomically. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py]
- Import refuses a runtime containing absolute symlinks or symlinks that leave their source tree, and refuses a state folder located inside a source runtime. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py]
- Relocation reads each copied dylib's links with `otool -L`, plans all edits first, rewrites install names to `@rpath/<name>` and dependencies to `@loader_path/<name>` with `install_name_tool`, then re-signs only the changed copies ad hoc with `codesign --sign -`; a link to anything not bundled aborts before any edit. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py]
- If `runtime` already exists, import only validates it and returns; there is no code path that replaces or upgrades an installed runtime. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/runtime.py]
- The only platform check in code is Darwin plus arm64 for setup, build and run (`doctor` skips it); macOS version, Rosetta presence, Metal support and free disk space are listed as requirements in the README but are not checked. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- The README lists Python 3.9+, Git, Rust 1.98.1 with the `x86_64-pc-windows-gnullvm` target and Apple command-line tools as prerequisites and states that setup does not install Rust or its target. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md]

## State layout and persistence
<!-- tags: topic=development-process; platform=macos; concern=preservation,privacy; keywords=Application Support, MACBOX_HOME, --home, config.json, wineprefix, state import, ubicación del estado -->
- All state lives under `~/Library/Application Support/MacBox` by default, overridable with `MACBOX_HOME` or `--home`; the launcher raises an error if the state folder is the repository or inside it. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- The state folder holds `sources/halfwave-<commit>`, `runtime/`, `cache/`, `data/` (saves), `wineprefix/`, `logs/`, `test-cache`, `test-data`, `wineprefix-tests`, `config.json`, and lock files; the game folder stays wherever the user keeps it and only its path is stored in `config.json`. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- `config.json` is written to a temporary file and renamed over the old one; it stores only the game path. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- Every mutating command (setup, build, run, test, engine) holds an exclusive non-blocking `flock` on `<home>/.lock` and fails with a clear message if another MacBox operation is running; `doctor` and `run --dry-run` do not take it. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- `setup --state-from` copies `cache`, `data` and `wineprefix` from an existing install into a temporary folder and renames them in; it refuses if any of them already exists, if the source and destination overlap, if Wine or the game is running, or if cache/data hold symlinks pointing outside their folder. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]
- The README tells the user to close all Wine and game sessions before importing and to keep the original install until the imported state is checked; the validation notes compare SHA-256 of every copied file and confirm no shared inodes. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/README.md]
- There is no uninstall, cleanup or migration command, and nothing in the repository mentions iCloud or Documents; the saves are in Application Support. Engine checkouts are per commit, so older ones stay on disk after a pin change. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/scripts/macbox.py]

## Provenance rules of the repository
<!-- tags: topic=development-process; platform=any; concern=licensing,governance; keywords=gitignore, game assets, THIRD_PARTY, GPL, BCPack, AGENTS.md -->
- The repository never contains game assets, extracted tables, proprietary runtimes, credentials, personal logs or prebuilt engine binaries; `.gitignore` blocks game container formats, `*.exe`, `*.dll`, `*.dylib` and `bcpack-tables.bin`. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/AGENTS.md]
- New launcher code is GPL-3.0-or-later; the earlier XCL-based implementation stays in history under GPL-2.0-only and is not copied into the successor. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/THIRD_PARTY.md]
- The engine's license excludes its `bcpack-tables.bin`; MacBox neither vendors it nor publishes engine binaries, and states that fetching the upstream project is not a claim that this rights question is resolved. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/THIRD_PARTY.md]
- D3DMetal comes from Apple's Game Porting Toolkit under separate terms, is user-supplied and is not included in releases. [MacBox: https://github.com/aykhanium/MacBox/blob/35064f55dad52093df3dfcaa92418281a40f4526/THIRD_PARTY.md]
