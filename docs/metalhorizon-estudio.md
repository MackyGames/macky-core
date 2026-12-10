# MetalHorizon study: what is useful for `macky-core`, `xbox-bridge`, `macky-store` and `aomretold-mac`

Study of `referentes/MetalHorizon/` (alexandreunitypro/MetalHorizon-FH6-Mac-Launcher, commit `e21b54bee36bc55d797b945e4c18ee5ed2d31842`, 2026-12-06, GPL-3.0). The reference facts, without our recommendations and with their exact line, are curated in [`knowledge/metalhorizon/`](../knowledge/metalhorizon/): `kb search "metalhorizon"` from this folder. Everything the README says about itself is marked as "claimed by the project"; we did not run any of its code.

## 0. Summary

- **What it is:** a launcher in Swift (SwiftUI, ~14,000 lines with tests) for **a single game**, Forza Horizon 6, on Apple Silicon. It solves four things: (1) getting the game (Xbox/Microsoft Store, Game Pass or Steam copy), with its own download of the encrypted package using the user's licence; (2) running it with a patched Wine (arm64 + FEX + vkd3d-proton on KosmicKrisp over Metal 4, or x86-64 under Rosetta with D3DMetal); (3) hiding the problems with a Doctor and an Autopilot; (4) collecting diagnostics from the player.
- **It is not our path.** It uses Wine, FEX and Rosetta; we do not (`../AGENTS.md`, "Performance rule": never pure JIT nor Rosetta 2). Almost all of its engine comes from **Highball** (GPL-3.0) and from Ferestre/xodus; its own contribution is the launcher, the Xbox patches, the Pacer and the UX.
- **What is valuable for us is not the engine but three things:** (a) how licence and ownership of a Microsoft game are verified with the user's real account (input for `xbox-bridge`); (b) the **mechanical explanation of the hitch** caused by a protection that rewrites its own code under CPU translation (input for understanding the risk of our hybrid path); (c) the **Doctor + Autopilot + queued reports** pattern (input for `macky-store` and the shared cache).
- **Licence:** GPL-3.0. No code is copied; mechanisms are studied and reimplemented (section 6).
- **Be careful with its figures.** The same repo says "60 fps on M5 Pro" (README) and "a stable 30 fps versus 50 with hitches" (code comment, a Highball measurement on a base M4). Neither shares a method or compares against another tool on the same Mac; they are not useful as a reference for beating CrossOver.

## 1. Xbox / Microsoft Store / Game Pass (destination: `xbox-bridge`)

**What the project does** (facts in `knowledge/metalhorizon/xbox-store-licence-and-download.md`):

| Topic | Mechanism |
|---|---|
| Ownership | The account must own the game; Xbox's "package not found" is translated to `not-owned`. For add-ons, the service queries the Store collections and resolves them against the catalogue (editions and bundles count with what they contain). |
| Licence | `xodus-cli run` requests the licence **on every launch**, not only when downloading. The service (`xodus-service`) answers the game's licence questions with a `licenseToken` signed with the title's XSTS. |
| Tokens | XSTS **authenticated as the title** (device + title + user) with the game's own endpoint list (NSAL); with only a user token the game's server says "not available". Delegation ticket in compact JWE format. |
| Download | Encrypted MSIXVC package over HTTP with retries and backoff, CDN mirrors, a log of completed files (resume), space checked beforehand, clean pause with SIGINT, a supervisor that keeps the Mac awake, resumes up to 5 times and restarts after 10 min without progress. |
| Executable | Decrypted only in memory; on macOS, onto a private `nobrowse` RAM disk that is unmounted on exit. |
| `xgameruntime` | Wine DLL with tokens, XStore, XUser, XGameSave and cloud saves (PlayFab). Package identity (`GetCurrentPackage*`) and `MicrosoftGame.config`. |
| GameInput | On top of XInput + SDL + GameController.framework; `IGameInputDispatcher`. |
| Session | Device code on Microsoft's page, account in the macOS Keychain, clock monitoring (>5 min skew triggers a warning), the password never passes through the app. |

**What is reusable for `xbox-bridge`** (reimplemented, not copied):

1. **The map of the problem**: what `xgameruntime` requests in a GDK game (tokens, licence, catalogue, roles, profile picture, saves) and in what order they fail. `xbox-bridge/PLAN.md` already names Xodus and `xgameruntime`; this adds which concrete questions arrive and what happens when the service does not answer (the game gets the usual answer, "never an error").
2. **The downloader's error contract**: `status <phase>` and `error <type>` lines (no-space, not-owned, signed-out, keychain, network, disk, package, clock). It is a good contract for any long-running process that `macky-store` supervises.
3. **The 50 robustness checks** (the reference project's `docs/XODUS-ROBUSTNESS.md`) as a list of test cases: clock, expired token, Keychain denied, 429/503 with `Retry-After`, full disk, network drop.
4. **Package identity without packaging**: in an unpackaged process, `GetCurrentPackage*` returns the error without touching `*length`; touching it made the game's runtime believe there was a package. This is pure Win32 and applies to our `kernel32` shims.

**What the real login demands** (rule of `xbox-bridge/PLAN.md`: "The login is real"): all of the above. There is no path without the user's account or without a valid licence. What we **cannot** take from the idea is any shortcut: no passwords are stored, no token is forged, and the Keychain must end up with a single entry signed by our app (in MetalHorizon, a second copy signed separately made macOS ask after every launch).

**Method warning:** the org's **main rule** says behaviour is checked against the original executable. MetalHorizon's facts are valid as a hint of what to look for; whatever we implement for *Age of Mythology: Retold* or any Microsoft title is confirmed in its real `.exe`/`xgameruntime`. And "only what an analysed game uses is implemented": we do not build the full Store catalogue because Forza uses it.

**Open question for Esteban:** *Age of Mythology: Retold* currently goes through Steam. Do we want the Microsoft Store/Game Pass edition as a second destination? If so, `xbox-bridge` Step 4 goes from "watch" to "design", and MSIXVC plus decryption on a RAM disk would have to fit our model without Wine (there is no file descriptor for Wine to reopen; it would be a VFS of our own, see 2).

## 2. Hitches, DRM and CPU translation (destination: `macky-core`)

**What the project documents** (`knowledge/metalhorizon/rosetta-drm-hitch-and-performance.md`):

- The game's protection **rewrites its own code nonstop**. Under Rosetta every rewritten piece is translated again, the translation table fills up and Rosetta flushes it all at once while every thread waits: freezes of 100 to 300 ms every 10-18 s.
- Separately, the protection executes about 2000 instructions that **trap on purpose** every ~1 s, which its own handler emulates; under Rosetta each one costs tens of µs, so it feels like a short periodic hitch.
- The remedies are Rosetta-specific: the **Pacer** (a thread that manufactures new functions so that Rosetta flushes the table more often and in short pauses, with a self-adjusting duty cycle) and the **Trap Boost** (raising the priority of the thread of Rosetta's exception server). The path without Rosetta (FEX keeps the translations) does not need them.
- On the integrity check: the game reads itself three times through a `\??\GlobalRoot\...` name; if the system does not give each *handle* **its own read position**, the second read returns 0 bytes and the game closes itself. macOS has no `/proc`, and that was the root defect.

**What this tells us** (inferences, not measured by the reference project on our architecture):

1. **The risk is not Rosetta but "code generated or rewritten at run time".** Our hybrid path (static with fallback translation saved to disk, `PLAN.md`) performs well while the code is stable. A game with a protection that rewrites itself or that executes traps forces the fallback to translate again and again, the same pattern the Pacer hides. Such a game is a poor port candidate; if one shows up, the symptom is measurable (see point 3).
2. **The file shims must behave like Windows on integrity reads.** Every `CreateFile`/`NtCreateFile` on the same file must have its own position, `GetMappedFileName`/`NtQueryVirtualMemory` must give a coherent name for the image, and reading one's own `.exe` (several times, with and without an offset) must give the same bytes. This applies to `win32_vfs` in `macky-core`. We have not checked it; it is a cheap test and entirely ours.
3. **"Hot translation" counters.** To decide whether a title is viable, `macky-core` should report how many fallback translations happen per second in steady state, and the pause peak (p99 and maximum frame). The reference project only counts "stalls ≥ 20 ms" in a synthetic bench; we want the data inside the real game.
4. **Lesson on hitch accounting:** its 25 s trace (median 25 ms, p99 142 ms, 6 freezes of 175-300 ms) ruled out shader compilation (16.5 ms in total) as the cause. Before blaming shaders, measure. `docs/medicion.md` already covers this; add "long tail of frames" as a fixed metric.
5. **Memory:** its native path requires 24 GB (according to one author, the game's footprint was measured against 32 GB) and below that falls back to Rosetta; at ≤16 GB the Autopilot caps it at 30 fps. It is a reminder that "16 GB Mac" is a profile we have to measure in our ports, not a detail.

## 3. Performance and measurement

| Topic | What the reference project has | For us |
|---|---|---|
| How it measures | Metal HUD on by default (`MTL_HUD_ENABLED=1`), a 35 min reading; 25 s Metal System Trace traces with median/p99/maximum; its own benches for the Pacer. | `docs/medicion.md` already asks to compare against CrossOver/Sikarugir. Add the p99, maximum frame and freeze count metrics to the format. |
| Figures | "60 fps on M5 Pro (48 GB, macOS 27.2.1, 1080p, GPU 90 %)" claimed by the project; "a stable 30 vs 50 with hitches" on a base M4, a Highball measurement. | Neither is a yardstick: not the same Mac nor the same scene. Do not cite them as our own facts. |
| Frame generation | ScreenCaptureKit captures the window, Apple's interpolation model (VideoToolbox, macOS 26) generates 1-3 intermediate frames and they are drawn on a layer that does not receive clicks; ~1 frame of latency; requires the screen recording permission. | Idea for a **switch-off mod** (fidelity rule: mods are separate and only once the port is finished and Esteban asks for it). Not a priority. |
| Model sizes | Some sizes load and others do not, with no rule; the app tries candidates before showing anything. | If we ever use it, test live, do not assume. |
| Audio | 7.1/7.1.4 through `AUSpatialMixer`; a third-party patch reduces Core Audio dropouts by bounding each request to half the period. | Input for the `dsound`/`winmm` shim in `macky-core`: never ask the HAL for more than half a period per call. |
| 16 GB memory | The README promises a "world-first" RAM/VRAM tool; there is no code. | Nothing to take. |

## 4. Launcher UX and operation (destination: `macky-store`, shared cache)

| MetalHorizon idea | What MackyGames has today | Decision |
|---|---|---|
| **One button that always does the next step** (engine, account, game, Play). | `macky-store/PLAN.md`: library, importer, launcher. | **Take the pattern** for the first launch and "Preparing the game…" ("Preparando el juego"). It is pure UX, no third-party code. |
| **Doctor:** catalogue of problems, each with ordered treatments (automatic, one click, explain only) and an **attempt budget** per treatment so it does not loop. | Shared cache and diagnostic export. | **Take the model** for `macky-store`. The most reusable part: the attempt budget, and never touching saves or the session. |
| **Autopilot:** decides after each run (relaunch once, set an engine aside for 3 days after 2 failures, turn off an option that brought the run down) and **shows it** under "Fixed by MetalHorizon". | Nothing like it. | Adapt: we do not have two engines, but we do have options (`MACKY_GPU_LEGACY`, cache) and preparation failures. Full transparency: every action is written down. |
| **Detect the game's failure from the log, not the exit code** (a game that crashes inside Wine exits with 0). | To review in `tools/macky log`. | Take it: check whether our runs read signals/findings and not only the exit code. |
| **Reports with an on-disk queue:** one folder per report, retry according to 429/503/507, discard after 30 days, idempotent UUID ID, key ≥32 characters, HTTPS except localhost, nothing is sent while the game is running. | On-disk retry queue and sending on exit (≤ 3 s) in `shared_cache`. | **We already do the essentials.** Compare: UUID idempotency in the Worker, discard after 30 days, and "do not send while the game runs" (we send on exit, which is fine). |
| **Three-state consent** (Ask, Automatic, Never) and an anonymous ID the user can renew. | One-time consent (Yes/No) in `cache_compartida.cfg`. | Consider a third state and "renew ID"; check that our seed download does not depend on consent (it no longer does). |
| **Single redaction** shared by export, reports and MCP; in addition, the macOS user name is removed from paths. | Org privacy rule: never IPs, paths or identifiers. | **Take the design:** a single redaction function, tested, used by everything that leaves the machine. Verify that ours is like that. |
| **Updater** with `SHA256SUMS`, bundle verification, signature and a helper that **restores the previous version** if the new one does not start. | `macky-store` signs with Developer ID (stronger than its "ad-hoc"). | Take the rollback and "only install when nothing is running". Use Sparkle or another standard before writing our own (Esteban's decision). |
| **Localization:** one `.lproj` per language, `tr()`, a generator that fails if the `%@`/`%lld` change. Claims 34 languages; detail: diagnostics and repairs remain in English. | `macky/locale.hpp` + `ValidateTables`, `REVIEW.md`. | **Ours is already better:** it validates keys and `{n}`, and marks "to review". Nothing to take; lesson: do not leave diagnostic screens untranslated. |
| **MCP server** (30 tools) so an assistant can diagnose with the user; it does not launch the game, does not read secrets, everything redacted. | Nothing. | **Low priority, propose to Esteban.** Useful for support, but it opens up a privacy surface; only if the single redaction exists first. |

## 5. What we do not take

- **Wine, FEX, KosmicKrisp, vkd3d-proton, D3DMetal and the Pacer/Trap Boost:** they are the path we ruled out. The Pacer only exists because there is Rosetta.
- **Faking the GPU (presenting an NVIDIA RTX 4070) to pass the game's check:** it is a compatibility patch of theirs. On our path, the game asks our DXGI and the answer must come from the original executable, not from a third party's convention.
- **"Preparing" the game under Wine with prefixes, DLL overrides and `D3DM_*` variables:** it does not exist in a native `.app`.
- **Decrypting MSIXVC on a RAM disk:** it would only make sense if one day we support Store/Game Pass (section 1, open question). It would be our VFS, not their Wine patch.
- **The code itself:** see licences.

## 6. Licences

- The repo is **GPL-3.0** because it includes GPL-3.0 code from Highball and patches to xodus (GPL-3.0). Frame generation adapts MetalDuck (GPL-3.0). The Wine patches follow LGPL-2.1+.
- **We do not copy code from here, nor from xodus, MetalDuck or Highball.** Our repo is not GPL; mixing forces a relicence. What we can use: the observed **protocol facts** of Microsoft (endpoint names, message format, call order) written again from scratch and confirmed against the game's executable, and the UX and architecture ideas.
- **What they redistribute that is not theirs:** D3DMetal (Apple; the user downloads it after accepting Apple's licence, unmodified), Highball's signed and notarized Wine loader (with the cross-architecture entitlement), FEX, GStreamer, KosmicKrisp/Mesa, Vulkan loader, vkd3d-proton and DXVK. None of that is useful on our path.
- **Trademarks:** the project states that it is not affiliated with Microsoft, Xbox, Valve, Apple, CodeWeavers or NVIDIA. It is a reminder for `macky-store`: no third-party logos without permission.

## 7. Summary of decisions

| # | What | Priority | Destination | How |
|---|---|---|---|---|
| 1 | List of `xgameruntime`/XStore/licence questions per title and downloader errors (`status`/`error`) | High | `xbox-bridge` | Add to the PLAN as input for Step 4; confirm against the AoM Retold `.exe` |
| 2 | Integrity-read test of one's own `.exe` (position per handle, `GetMappedFileName`, repeated reads) | High | `macky-core` (`win32_vfs`) | New test in `ctest` (differential against Windows behaviour) |
| 3 | Metric of "fallback translations in steady state" and long tail of frames in `tools/macky` | High | `macky-core` | Extend `docs/medicion.md` and `tools/macky probar` |
| 4 | Doctor + Autopilot (treatments with an attempt budget, visible log) | Medium | `macky-store` | Our own design; no third-party code |
| 5 | A single button / next step on first launch | Medium | `macky-store` | UX pattern |
| 6 | Single redaction and 3-state consent with renewable ID | Medium | `macky-core` (`shared_cache`) | Review `shared_cache` and add if missing |
| 7 | Updater with rollback and SHA256 verification | Medium | `macky-store` | Evaluate Sparkle first |
| 8 | Detect failure from log signals, not from the exit code | Medium | `macky-core` (`tools/macky log`) | Review |
| 9 | Support MCP server | Low | `macky-store` | Propose to Esteban |
| 10 | Frame generation with Apple's interpolation | Low | separate mod | Only if the faithful port is finished and Esteban asks for it |
| 11 | Support the Microsoft Store/Game Pass edition of AoM Retold | Pending | `xbox-bridge` + `aomretold-mac` | Open question for Esteban |

## 8. How it differs from our path

| | MetalHorizon | MackyGames |
|---|---|---|
| CPU | Wine + FEX (ARM64EC) or x86-64 under Rosetta | Static recompilation to ARM64, hybrid fallback; never pure JIT nor Rosetta |
| Graphics | vkd3d-proton on KosmicKrisp (Vulkan→Metal 4) or D3DMetal | DirectX straight to Metal 4 in a single layer |
| One game or several | One title (FH6) | Many, with a common `macky-core` |
| Account | Microsoft via xodus (Rust, GPL-3.0) | Microsoft via `xbox-bridge` (real login in `WKWebView`) |
| Fidelity | Compatibility patches (fake GPU, Rosetta tricks) | Everything is verified against the original executable |
| What it distributes | Third-party engines, Highball's signed loader | Only metadata (coverage maps, hashes); `.dylib` and shaders are generated on the user's Mac |
| Measurement | HUD and one-off traces | Comparison against CrossOver/Sikarugir on the same Mac (`docs/medicion.md`) |

## 9. What we could not verify

- Nothing was executed; everything is a reading of the repo. We do not know whether it builds or whether its figures reproduce.
- The commit date (2026-12-06) and the README promise future things (FSR4, its own frame generation on 20/12/26, RAM/VRAM tool); there is no code for them.
- The analysis `ANALYSE-FH6-STORE-MACOS.md` was written in a cloud session without a Mac and its own text says that part of what it claims about FH6 is Ferestre's inference for FH5; section 7 of that file brings results on its author's Mac, with no logs in the repo.
- The number of languages: the README says 34; we did not count strings or review translations.
- That the licence and store protocol used by xodus stays the same: it depends on Microsoft services that change.
- `PASSATION-IA.md` (1014 lines, in French) was read only by sections: the October 22 measurement and the closing note; the rest of the history was not reviewed.
