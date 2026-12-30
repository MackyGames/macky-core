# The app updates itself

`macky/app_update.hpp`. Every game replaces its own app, and MackyStore the apps it finds, by running the helper that is inside each one (`update_check`, `update`). The launcher says it in one line (`UpdateRow` in `launcher/LauncherUpdate.swift`) and the player decides when.

## Why not Sparkle

Sparkle was evaluated first (2026-12-27, from its documentation). It signs with Ed25519 and is a good standard, but its documentation covers neither of the two things this needs: going back when the new version does not open, and continuing an interrupted download. Its documented path is Developer ID, which our apps do not have yet. We would add a framework per app and still write the hard half. macky-core already had the signature (`macky/ed25519.hpp`) and the lines the launcher reads.

## Order

1. `update.json` and its signature. Another app's, an older one or a bad signature: nothing is downloaded.
2. The `.zip`, into `<state>/update/<sha256>.zip`. A cut, a pause or a quit leaves what arrived, and the next time only the rest is asked for.
3. Size and SHA-256, then the app inside: identifier, build, whole code signature, and the same developer if the current one has one.
4. The new app starts on its own with `--opens`: no window, and it ends well only if its helper, its texts and its steps answer.
5. One atomic swap (`renamex_np`), so there is always a whole app, a power cut included.
6. `--opens` again in its place. If it fails, the swap is undone.

It does not start while the game is open or being prepared. The player's state is outside the app, so afterwards the step list repeats only what changed.

## The version and the address

Each game keeps two files, and `cmake/app_version.cmake` writes them into the app's `Info.plist`:

| File | What |
|---|---|
| `version.txt` | `0.1.0`. `CFBundleVersion`, the number that is compared, comes from it: `(major*1000000 + minor*1000 + patch) * 1000 + pre` (`pre = 999` for stable, `1..998` for `beta.N` stamped by `macky release --prerelease N`) |
| `resources/update.cfg` | `url=` (ends in `/`), optional `beta_url=` (ends in `/`) and `key=` (public key, `macky_seed public-key`). **While `key` is empty the app has none and looks for nothing** |

`url` is `https://github.com/MackyGames/<repo>/releases/latest/download/` (the newest stable Release) and `beta_url` is `https://github.com/MackyGames/<repo>/releases/download/beta/` (the rolling pre-release tag for players who opt into **Beta** in Settings). Therefore:

- The newest stable Release must always be an app's, with its three files. Seeds go out with `--latest=false`, and a pre-release is never `releases/latest`.
- Players who install a stable release stay on **Stable** by default (`update_channel=stable` in `<state>/launcher.cfg`). Players who install a pre-release (`CFBundleShortVersionString` containing `-`, e.g. `0.2.0-beta.1`) start on **Beta** by default until they switch in Settings. Opting into **Beta** checks both `url` and `beta_url` and picks whichever verified release has the higher build number, so Beta players move onto the next stable release automatically. Switching back to **Stable** takes effect on the next stable release (no downgrade).
- The Release is a draft until its files are up. A Release without them leaves players without updates until the next one.
- An app that was installed without the two keys never updates by itself: it is replaced by hand once.
- **The private key signs every update there will be.** It is not the seeds' key, it stays outside the repos, and it needs a copy somewhere else: without it, installed apps accept nothing more.

## Publishing

`macky_seed app "<Name>.app" --out <folder> --key <file>` writes the three files from a signed app. Without `--key` it takes the seeds' key, which is the wrong one here.

## Signing with Apple's hardened runtime

Notarization needs it, and with it macOS refuses what the player's Mac makes. The program that loads the translated module and Steam's library needs `com.apple.security.cs.disable-library-validation`. Tried on 2026-12-28 with ad hoc signatures (macOS 27.4): without it, The Sims 2's module and `steamclient.dylib` are refused; with it both load, and Age of Mythology's launcher, helper and `macky_recomp` start. **Not tried:** a game running that way, and a Developer ID.

An app signed ad hoc can be updated to one signed by a developer; from then on only the same developer's is accepted.

Tests: `ctest -R 'app_update|app_version'` (real bundles, pretend network). Tried on 2026-12-28 with copies of the Age of Mythology app and a local server: 0.1.0 to 0.2.0 with the download cut at half and continued; a 0.3.0 that does not open and a changed `update.json` were refused and 0.2.0 stayed.
