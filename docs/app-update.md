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

## Publishing

`macky_seed app "<Name>.app" --out <folder>` writes the three files; the folder goes to a public `https` address. The app looks there only if its `Info.plist` has `MackyUpdateURL` (ends in `/`) and `MackyUpdateKey` (public key, `macky_seed public-key`). `CFBundleVersion` must grow. The private key stays with the maintainers.

**Not decided:** where releases live. The repositories are private, so GitHub Releases would not reach a player. Until there is an address, no app has the two keys and nothing is looked for.

Test: `ctest -R app_update` (real bundles, pretend network).
