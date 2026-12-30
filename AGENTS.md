# macky-core

First read the org's general rules in [`../AGENTS.md`](../AGENTS.md). This file only holds what is specific to `macky-core`.

@../AGENTS.md

## What it is

C++17 runtime the ports depend on: x86/x64 to ARM64 CPU translation (static recompilation with a hybrid fallback), Win32 shims (`kernel32`, `user32`, `advapi32`, `dsound`, `dinput`, `winmm`) and DirectX (DDraw, D3D8, D3D9, DXGI/D3D12) on Metal. Pure C++17 headers in `include/macky/`, implementation in Objective-C++/ARC where Metal or AppKit is involved.

**Translation engine** (*motor de traducción*) is the name for the native ARM64 module `macky_recomp` builds from a game's `.exe` and for how it is built. The static one here is the **base translation engine**: a template each game tunes with what we learn about it, not one engine for every game ([tools/README.md](tools/README.md#macky_recomp-the-whole-exe-to-arm64-in-one-run), *Per-game base*). Write the full term: a bare "engine" means the game's own engine.

| Folder | What is there |
|---|---|
| `src/x86_recomp`, `include/macky/x86_*.hpp` | 32-bit x86 interpreter, lifter and hybrid mode |
| `src/x64_recomp`, `include/macky/x64_recomp/` | x64 hybrid executor and 64-bit UCRT/kernel32 shims |
| `src/render_core`, `include/macky/gpu/` | D3D9 bridge, SM1–3 shader translator, DDraw, DXGI/D3D12 and Metal backend |
| `src/win32_shims` | Win32 shims, VFS and `ConfigureGameSaveRoot` (`win32_vfs.hpp`) |
| `src/steam_bridge` | Native Steam connector on top of `steamclient.dylib` |
| `src/formats`, `include/macky/formats/` | Reusable file format readers (`macky::formats`): `DbpfArchive` (EA `.package`), `Bar` (BAR v6 of the BANG engine), `ParseDxbc` / `ParseHlslc` (DXBC/DXIL container and `.hlslc`). Tests with synthetic data; debug CLI `macky_formats` |
| `src/boot_screen`, `include/macky/boot_screen.hpp` | Generic "Preparing the game" screen: the game passes a title, colors and an optional callback to draw its logo; the text comes already translated (`macky::L`). **Full customization:** `Style::render` (`ScreenRenderer`, receives a BGRA `RenderTarget` + `State`) replaces all the generic drawing (background, layout, fonts, bar); empty = generic drawing |
| `src/progress`, `include/macky/progress_plan.hpp`, `loading_overlay.hpp`, `stone_screen.hpp` | One loading bar for the whole start, split into stages as long as they really take on this Mac (`macky::progress::Plan`), and the stone wall of Age of Mythology over the game's window. Guide: [docs/preparacion-y-cache.md](docs/preparacion-y-cache.md#one-bar-for-the-whole-start-mackyprogress) |
| `src/game_host`, `include/macky/game_launch.hpp`, `game_guest.hpp`, `game_input.hpp`, `x86_game_host.hpp`, `close_flow.hpp`, `sdl_cursor.hpp`, `prepare_screen.hpp`, `boot_screen_d3d9.hpp` | What every game's `main()` repeated, taken from Sims 2: `launch.cfg`, per-exe names, SDL input to `WM_*`, close flow, test-script hooks, services, the "Preparing the game" screen and the boot screen over D3D9. Guide: [docs/game-recipe.md](docs/game-recipe.md) |
| `src/install`, `include/macky/step_list.hpp`, `step_lines.hpp`, `install.hpp`; `include/macky/prepare_x64.hpp`, `job_gate.hpp`, `x64_recomp/x64_code_capture.hpp` | What a game needs before it can be played, as one list of steps with pause and continue: copy, x64 modules, compile jobs limited by free memory, capture of protected code. Guide: [docs/launcher.md](docs/launcher.md#the-list-of-steps) |
| `src/shader_prep`, `include/macky/shader_prep.hpp` | Shared "Preparing the game" (`macky::prep`): parallel jobs, metadata manifest, negative cache, memory of compiler crashes with a 60 s cap, identity of the translator and of the converter; D3D9 (MSL) and DXIL paths. Guide: [docs/preparacion-y-cache.md](docs/preparacion-y-cache.md) |
| `tools/` | `macky_formats` (`bar list`, `bar extract`, `dxbc info`, `dbpf list`), `macky_recomp` (builds a game's translation engine, the native `.dylib`), `macky_audio_probe` (one beep per channel of a 5.1 setup), `macky_display_probe` (native full screen: `Direct` or `Composited`, [docs/modo-juego.md](docs/modo-juego.md)), `d3d9_bench`, `analyze_pe`, differential tests |

## Where to start here

| Task | Read first |
|---|---|
| What is missing or what comes next | The [macky-core](https://github.com/orgs/MackyGames/projects/2) Project (repo `MackyGames/macky-core`): each task is a sub-issue of an epic; rules in *The board is GitHub Projects* of the root `AGENTS.md` |
| Start the port of a new game (skeleton of `main()`, Sims 2 practices) | [docs/game-recipe.md](docs/game-recipe.md) |
| Sign an app, make its `.dmg` and leave a draft Release | [docs/release.md](docs/release.md) |
| The app of a game or the store updates itself | [docs/app-update.md](docs/app-update.md) |
| The launcher of a game (all of it is in core; the game declares its options and its skin), the list of steps, helper lines | [docs/launcher.md](docs/launcher.md) |
| Architecture, CPU translation and phases | [PLAN.md](PLAN.md) |
| Porting a new game: what exists and what is missing for its DirectX version | `knowledge/directx-versions/` (`ddraw-d3d7`, `d3d8`, `d3d9`, `d3d10-11`, `dxgi-d3d12`); `kb search "d3d9 gaps"` |
| Preparing a game's shaders and pipeline cache | [docs/preparacion-y-cache.md](docs/preparacion-y-cache.md) |
| Design of DirectX on Metal | [docs/directx-arquitectura.md](docs/directx-arquitectura.md) and [docs/dxmt-metal4-estudio.md](docs/dxmt-metal4-estudio.md) |
| Preparing a clone, analyzing an `.exe`, summarizing a log, reading a function or running tests with little output | [tools/README.md](tools/README.md): `tools/prepare.sh` and `tools/macky` |
| Measuring performance | [docs/medicion.md](docs/medicion.md) |
| Failure reports that players choose to send, and the issues they become | [docs/reports.md](docs/reports.md) |
| A symptom that may already have shown up in another game | [docs/sintomas.md](docs/sintomas.md) |
| Delegating to an expert | [agents/README.md](agents/README.md): 18 agents, one per folder (`agents/<name>/SKILL.md`). **Single source** for Claude Code (subagents, through `.claude/agents` → `agents/` and `~/.claude/agents/macky`) and Antigravity (skills, through `.agents/skills.json` and `~/.gemini/config/skills.json`) |
| Code from a reference project (Wine, vkd3d, vkd3d-proton, DXVK, DXMT, MoltenVK, Proton, NotProton, cnc-ddraw, DDrawCompat, x86recomp, MacBox, nativeps5, MetalHorizon, daisy, Longshot) | `referentes/<name>/`, read-only clones outside git. `tools/references.sh` clones or updates them (add a new repo to its list). Mechanisms are studied and cited; code from there is never compiled or copied |
| Study of daisy (ahead-of-time x86 → arm64, `.app` with everything inside) | [docs/daisy-estudio.md](docs/daisy-estudio.md) |
| GTA VI reference projects (VIvid, BareMetalVI, MetalVI, Mandy-MacOS, VIctory-macOS) | `../gta6-mac/referentes/<name>/`, same rules; study of VIvid in [docs/vivid-estudio.md](docs/vivid-estudio.md) |
| Curated knowledge (DirectX, Metal, reference projects, NX2Apple) | The MackyGames KB in [knowledge/](knowledge/): `kb search "<topic>"` from this folder, the same in Claude Code and in Antigravity. Without `kb`, read its `INDEX.md` |

## Rules for this repo

- **Metal 4 is the base** (macOS 26, Apple Silicon only). `MACKY_GPU_LEGACY=1` goes back to the Metal 3 path for comparison only; deleting it is confirmed with Esteban ([docs/dxmt-metal4-estudio.md](docs/dxmt-metal4-estudio.md)).
- **Verification before committing:** `ctest --test-dir build --output-on-failure` green. If you touched GPU, also run it with `MTL_DEBUG_LAYER=1` (zero validation errors) and with `MACKY_GPU_LEGACY=1`.
- **Several games use it at once.** Sessions from `sims2-mac`, `aomretold-mac` and others commit here in parallel: apply the rule for [several sessions on the same repo](../AGENTS.md#how-we-work-sessions-and-agents) with special care.
- **Tell the games.** When something a game asked for lands, leave the hash and the `ctest` result so that game recompiles.
- **Before reading a whole log or running tests by hand, use `tools/macky log` and `tools/macky test`.** New tools go in `tools/`, not in another repo; external ones are pinned in `tools/externas.lock`.
- **Every game made with macky-core prepares itself** (Esteban, 2026-12-26). The player never opens the Terminal, types a command or runs a script. The only thing the app may ask them to install is Apple's Command Line Tools, through Apple's own installer; we do not ship our own compiler. Anything else a game needs travels inside the app or is made by it from the player's copy. MackyStore downloads, updates (reference: ArtCraft Launcher) and prepares (reference: NX2Apple) the games it installs, and every game can also update and prepare itself, wherever it came from (reference: Longshot): it checks on its own launch, does what is missing with the shared wizard in its launcher ([#141](https://github.com/MackyGames/macky-core/issues/141)), and shows no wizard when nothing is missing. No game depends on the store to be ready or up to date. Preparation can be paused and continues from where it was, also after quitting or a power cut (reference: Longshot). The logic and the folder are the same for both. Plan: [#144](https://github.com/MackyGames/macky-core/issues/144).
- **Every game's `.dmg` is made by core and looks the same way** (Esteban, 2026-12-28). `tools/macky release` makes it from the built app and no game draws or configures anything: the window with the game's own skin, logo and arrow; the app with its agreed icon; and a volume icon that is the drive of macOS, untouched, with the app's icon on it and no shadow under that one. If one of them is missing, `--draft` stops. No other script makes a `.dmg`. Guide: [docs/release.md](docs/release.md).
- **What is reusable goes here, not in the game.** Format readers, shader preparation, status screens and tools are used by several games: they are written in macky-core and the game keeps only what is its own (which files it reads, its logo, its text). What is specific to a DirectX version goes to `knowledge/directx-versions/`.
- **`docs/sintomas.md` lives here but belongs to the whole org:** any repo adds rows.
- **The CPU translator is a base that each game adapts, on x86 and on x64.** `macky_recomp` (x86: static, coverage or the union; x64: `.pdata` and whatever the game contributes) is not imposed the same way on everyone: each game tests with its script, picks the mode that works for it, fixes the errors it reports and sends to core only what improves the translator for everyone (with a test and a row in `docs/sintomas.md`). Sims 2 stays on its coverage module (Esteban's decision, 2026-12-09).

## Versions and releases

Decided by Esteban on 2026-12-28. It applies the org convention (`kb get CONVENTIONS#releases-and-versioning`: SemVer, tags `vX.Y.Z`, release-please) to this repo.

- **One package, one version:** the whole source of `macky-core` (library, shared launcher, `macky_recomp` and tools). The parts change together, so they never get versions of their own. A release carries source code and notes: **never binaries, nor anything translated or taken from a game**. A game's app is released in that game's repo, with its own version. Signed seeds are separate (tags `seed-<sha12>` in each game's repo).
- **What each number means before 1.0.0:**

  | Number | Goes up when | Commit |
  |---|---|---|
  | `0.X.0` | A game has to change its code or translate its executable again (public headers, `ModuleAbiVersion`, launcher contract) | `feat!:`, `fix!:` or a `BREAKING CHANGE:` footer that says what the game must do |
  | `0.x.Y` | Anything else that is new, fixed or faster | `feat:`, `fix:`, `perf:` |
  | `1.0.0` | A game works for players. Esteban decides it | `Release-As: 1.0.0` footer |

  `docs`, `chore`, `test`, `refactor`, `ci` and `build` do not make a release on their own and do not show in the notes. A commit without a conventional type (`gpu: …`, `x64: …`) is lost from the notes: write `fix(gpu): …`.
- **How a release comes out:** `.github/workflows/release-please.yml` keeps one release PR open with the next version and `CHANGELOG.md`. Merging it publishes the tag and the Release, so it is merged **only when Esteban asks for it**. Nobody edits the version or `CHANGELOG.md` by hand.
- **Before merging the release PR:** `tools/macky test` green on the Mac (GitHub has no Metal 4). Then add to the PR's description, right under the version heading, what the notes cannot know: a summary of two or three sentences for anyone, **Tested with** (macOS, Mac, test result, commit of each game) and **Known problems**. That text becomes the Release. Do it last: a new push to `main` can rewrite the description.
- **Games:** each one records the `macky-core` version it works with, in its own repo.

## Shared cache and signed seeds (for all games)

The cycle that closes "Preparing the game" without reinstalling: testers send what they learned, and the signed seeds come back to everyone. Details, privacy, limits and the exact Cloudflare commands: [infra/cache-worker/README.md](infra/cache-worker/README.md).

- **Generic module** `macky/shared_cache.hpp` (+ `seed_update.hpp`, `ed25519.hpp`; code in `src/shared_cache/`). A game turns it on with a `shared_cache::Options` (`game_id` = its repo name, `exe_path`, `state_dir`, `shader_cache_dir`, `coverage_dir`, `endpoint_url`, `seed_base_url`, `seed_public_key_hex`) and two calls: `Install(options)` and `MarkCleanExit()` on normal exit. It asks for consent once (NSAlert "Share your build cache?", Yes/No, `cache_compartida.cfg`; `ask_consent = false` when the game's launcher asks instead, as in The Sims 2), adds a checkmarked *Help > Share build cache* item, computes the pipeline (P2 of Direct3D 9, D1 of Direct3D 12) and coverage delta, keeps a retry queue on disk and sends on exit (≤ 3 s, the exit never waits longer). Without `endpoint_url` it neither asks nor sends. Uploading requires consent; downloading signed seeds does not.
- **Single Worker** `infra/cache-worker/` (multi-game: `GAMES` in `wrangler.toml` is regenerated from each `data/exe_sha256.txt`). R2 bucket `macky-cache`. The Worker is live; every new `wrangler deploy` needs Esteban's authorization (commands in the README).
- **Import:** `tools/import_friend_data --from-r2 --game <repo> [--apply]` (same validation as the zips; R2's S3 API or wrangler; state kept outside the repo). It leaves the data in `<repo>/data/`. `tools/import_daily_cache.sh` does it on a `chore/cache-import-<date>` branch with `ctest` and opens a PR (it never touches `main`). The global daily run is `.github/workflows/cache-import.yml` (same script, `MACKY_MODO=ci`, one job per game in `GAMES`): it opens the PR in each game, merges it when its checks pass (the only auto-merge, Esteban's decision), clears the bucket and publishes the signed seed as a release `seed-<sha12>` per exe. Each line of `data/exe_sha256.txt`: `<sha256> [<edition> [<exe name>]]  # comment`.
- **Seeds:** `macky_seed keygen|public-key|publish` builds `version.json` + `.sig` (Ed25519) + `pso_manifest.tsv` and/or `pso_list_d3d12.tsv` + `exec.bin.gz` + `edges.txt.gz` from `<repo>/data/`. The private key lives outside the repo (0600) and the public one goes into the game. The games download it from the release `seed-<sha12>` of their own repo on GitHub (`seed::kGitHubSeedUrl`); another source only changes the base URL (`semilla_url`).
- **Rules:** IPs, paths and personal identifiers are never stored; no keys, tokens or R2 credentials in the repo; the data that reaches the repo is metadata only (hashes, offsets, edges), as the org's base rule requires.

## Audio: spatial audio is the rule (for all games)

Esteban's decision, 2026-12-21, extending what `sims2-mac` already has. It applies to every audio path in macky-core: DirectSound, WASAPI, XAudio2 and those to come.

- **Every audio path supports surround and spatial audio, on by default** (`MACKY_AUDIO_ESPACIAL=auto`). An audio path that only does stereo is not finished.
- **The game must be able to give us its channels:** if its engine asks the device for the layout, it is offered a multichannel one (5.1 or 7.1) even when the Mac's output is stereo, so its own surround or home-theater mix is used.
- **One shared output layer.** Multichannel device: channels go straight to their speakers. Stereo device: the channel bed goes through `AUSpatialMixer`. A new audio API plugs into that layer; it does not write its own.
- **Do not invent surround.** A game that only sends stereo keeps the flat, bit-for-bit path; there is no artificial upmix.
- **Always with a way out:** `MACKY_AUDIO_ESPACIAL=0` turns it off, and if the AU fails it falls back to the flat mix without cutting out.
- **No new permission prompts** for spatial audio. Head tracking or a personalized profile only if they need none.

## Audio: DirectSound on CoreAudio (for all games)

`src/win32_shims/dsound_coreaudio.cpp`. All of the game's buffers are mixed into 8 channels (FL FR C LFE Ls Rs Lb Rb; a multichannel buffer puts each channel on its speaker according to `dwChannelMask`) and go out through a 44.1 kHz `AudioQueue`. With an external clock (the x86 bridge) the mix goes through a FIFO that the callback drains.

- **6- or 8-channel device:** receives the channels directly.
- **1- or 2-channel device:** flat ITU downmix (`Downmix`) as long as the game only sends FL/FR, bit-for-bit identical to the previous one. If something outside FL/FR shows up (center, LFE, surround, 3D sources), the 8 channels go through Apple's `AUSpatialMixer` as an *ambience bed*, rendered in the callback with the device's output type (Mac speakers, headphones, external; it follows device and jack changes). It stays on for 10 s after the last surround frame. If the AU fails, it falls back to the flat mix without cutting out.
- **Switches:** `MACKY_AUDIO_ESPACIAL=0|1|auto` (`auto` by default; `1` also sends stereo through the AU), `MACKY_AUDIO_ESPACIAL_SALIDA=speakers|headphones|external`. When it turns on it leaves an `[audio] espacial:` line in stderr. `build/macky_audio_probe` plays one beep per channel of a 5.1 setup so you can hear it. Details in [docs/sintomas.md](docs/sintomas.md) (sound section).

## Network footprint of the x64 guest (iphlpapi)

`src/x64_recomp/x64_shims_iphlpapi.cpp` (`GetAdaptersInfo`, `GetAdaptersAddresses`, `GetIpForwardTable`, `SendARP`, `ws2_32!inet_addr`) builds the adapters from the **Mac's real ones** (Wi-Fi, Ethernet, Thunderbolt Bridge): MAC, IP, mask, gateway. The game receives the real MAC in `Address` (Esteban's decision); **everything else is private**:

- **Logs:** a single line with adapter types and masked values (MAC only the OUI, IP as `a.b.x.x`). No full MAC, IP or GUID goes to stderr, the developer console, `diag_export`, `shared_cache` or coverage (the `TestIpHelper` test checks it with known synthetic values).
- **GUID of `AdapterName` / `NetworkGuid`:** `SHA-256(salt ‖ MAC)` truncated to 16 bytes (not reversible to the MAC). The salt is 16 random bytes, created once, that live in `~/Library/Application Support/MackyGames/net_id.salt` (0600, hex). It is the user's local state: it is not uploaded and does not enter the repo or the bundle. Stable across runs; deleting the file changes the GUIDs.
- **No traffic:** `SendARP` answers with the Mac's own addresses or with the system's ARP cache; it never sends packets.

## "Preparing the game": a painless first run (for all games)

Module `macky/prepare.hpp` (`src/prepare/prepare.cpp`, test `ctest -R prepare`). It fulfills the "Performance rule" of `../AGENTS.md`: the game identifies the exe by SHA-256, uses the bundle's coverage merged with the local one, and recompiles the ARM64 module with `macky_recomp` (a helper inside the bundle) into `~/Library/Application Support/MackyGames/<Game>/`. Only metadata goes into the repo and the bundle; **never a `.dylib`**.

- **Flow:** `Preparer::Evaluate()` (fast: promotes a build finished in the background, computes the SHA-256, decides) -> if `plan.must_wait`, `Start()` + progress screen with `Poll()` + `Finish()`; if there is a valid old module, `Start()` in the background and it is activated **on the next launch, never hot**.
- **Decision (`Decide`, pure):** no module / another exe / another ABI (`ModuleAbiVersion`) -> the game waits (or the user picks "Play now (slower)": interpreter, the build continues and is promoted later). Different bundle coverage or `recompilar.flag` from the seeds -> it starts with the old one and rebuilds in the background. Local coverage grows with every session and on its own does **not** trigger a recompile (that would mean recompiling on every launch); it is merged into the next build. No coverage anywhere -> interpreter (the game records coverage while playing). Exception: `Options::whole_program` (set by `PrepareOptions` when there is a decrypted snapshot) builds the whole program with `--static`, needs no coverage and deletes its objects after a good build. A module without `.meta` (made by hand) is adopted if its ABI and its image hash match.
- **Files:** module in `<state>/<name>.dylib` + `<name>.dylib.meta` (exe, fingerprint of the bundle coverage, ABI); builds go to `<module>.pending` + `.pending.meta`; `ActivatePending` renames the module first and then the `.meta` (an interruption between the two only costs one more build; the other way round would bless an old module). A `.pending` without `.meta`, or from another exe/ABI, is discarded. `<state>/prepare/coverage` (union) and `<state>/prepare/work` (objects: an unchanged chunk is not recompiled).
- **Child process:** `macky_recomp --progress ...` with `nice 10`, its own process group (cancelling also kills clang), `--jobs` = cores. Progress through `MACKY_PROGRESS <analyze|compile|link> n N` lines and the `ProgressFn` callback. If the game closes or is killed while compiling in the background, the child ends with it (it watches its parent; two builds never share a work folder: the second one waits for the first): the next launch rebuilds reusing the finished objects. `--jobs` is a maximum: a job also waits until it fits in free memory (`macky/job_gate.hpp`).
- **Compiler:** `DetectToolchain` uses `xcode-select -p` + `<dir>/usr/bin/clang++` + SDK (it never runs the `/usr/bin/clang++` shim, which opens Apple's installer) and passes that path to the helper in `CXX`. Without Command Line Tools: interpreter (or the old module), the screen explains why they are needed and `RequestToolchainInstall()` launches `xcode-select --install` (the user approves it).
- **Pipelines:** the `MetalBackend::PreparePipelines` step runs inside `CreateDevice`, before the first frame and before a device to draw with exists. `macky::SetPipelinePrepareProgress(fn)` (in `d3d9.hpp`) reports `n/N`; sims2-mac shows it in the window title. Honest deviation: there is no pipeline bar on the boot screen.
- **Packaging:** `macky_bundle_recomp(<target> COVERAGE_DIR <dir>)` (CMake) copies `macky_recomp` to `Contents/Helpers/` (signs it ad-hoc there) and `COVERAGE_DIR` to `Resources/coverage/<sha256>/`. The generator needs no separate prelude or headers: they are inside the C++ the helper emits.
- New text keys: `macky.prepare.*` in `locale/*.strings` (marked to review in `locale/REVIEW.md`).

## Languages of our own interface (for all games)

The MackyGames interface (developer console, shared cache, diagnostic export, menus, language picker, each game's status screens) is translated with `macky/locale.hpp` (code in `src/locale/`). **It does not touch what the game draws or the `MessageBox`es the game passes to `host_dialog`**: that text belongs to EA.

- **Language:** `MACKY_LANG` variable (tests only, not saved) > choice saved in `~/Library/Application Support/MackyGames/<Game>/idioma.cfg` (`language=<BCP 47>`) > the **first** language in the macOS preferences mapped to the game's languages (`es-CO` → `es`, `zh-Hant-TW` → `zh-Hant`, `pt-PT` → `pt-PT`, `no` → `nb`; `MatchSupported`) > if nothing matches, a native picker **only once** that lists only the game's languages, each in its own name ("Español", "Deutsch", "日本語"), and saves the answer. Reversible in *Help > Language…* (applies on the next launch; deleting `idioma.cfg` goes back to following macOS). The game is configured with the same code (each repo maps it to what its game reads; see the game's `AGENTS.md`), so app and game end up in the same language.
- **API:** `macky::L("key")` and `macky::L("key", {a, b})` (positional `{0}`, `{1}`; `Arg::Fixed(x, n)` for decimals). The game calls `macky::locale::Init({game_id, state_dir, supported})` **after `SDL_Init`** (the picker needs `NSApp`) and before installing menus or dialogs, and `macky::locale::InstallMenu()` for the *Language…* item. Before `Init`, `L()` returns the key.
- **Tables:** `<code>.strings`, UTF-8, one per language, `key = value` lines (`#` comment; escapes `\n \t \\`). macky-core's are in `locale/` (keys prefixed `macky.`) and are copied into the `.app` at `Resources/locale/macky/` with `macky_bundle_locale(<app> GAME_DIR <game folder>)` (CMake); the game's go in `Resources/locale/` (own prefix, e.g. `sims2.`). If a key is missing in the current language it falls back to English and is logged once (`MissingKeys()`, line `[locale] ... missing key`); if it is also missing in English it returns the key.
- **Adding a text:** (1) use `macky::L("macky.<area>.<name>")` in the code, never a hard-coded string; (2) add the key to `locale/en.strings` and to **all** the other `<code>.strings` (a badly translated text is better than a missing one: it stays "to review"); (3) `ctest -R locale`. The test fails if a table does not have the same keys as `en`, if the `{n}` do not match, if a stray brace is left or if the code uses a key that `en.strings` does not have (`ValidateTables`, `MissingUsedKeys`; the games call them for their own tables). Long texts with sentences (consent, notices) use `{0}`, `{1}` so each language can put the data where it belongs.
- **Adding a language:** (1) add it to `Catalog()` in `locale.cpp` with its own name; (2) create `locale/<code>.strings` in macky-core and in the game that supports it, copying `en.strings` and translating; (3) add it to the game's mapping (in sims2-mac, `src/language.cpp`); (4) add the row to `locale/REVIEW.md` with status `to review`. Standard menu names (Help, View…) use the word macOS uses in that language.
- **Review:** `locale/REVIEW.md` lists who reviewed what; today every table is **to review** (Claude generated them, no native speaker has read any of them).
- **Guest language (Win32):** `macky::SetGuestLcid(lcid)` (`win32_system.hpp`) makes `GetUserDefaultLCID`, `GetSystemDefaultLCID`, `GetUserDefaultUILanguage`, `GetSystemDefaultUILanguage` and `GetThreadLocale` return the LCID of the chosen language (`0x0409` by default, same as before). `GetLocaleInfo*`, `GetACP` and the locale names stay en-US.
