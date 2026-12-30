# From a built app to a player's Mac

`tools/macky release` makes what a player downloads, the same way for every game: a `.dmg` for who installs it for the first time and a `.zip` for the app that updates itself ([app-update.md](app-update.md)). It runs on one Mac. **It never publishes**: `--draft` leaves a draft Release that only the maintainers see.

```bash
tools/macky release "../aomretold-mac/build/Age of Mythology Retold.app" --out /tmp/release
```

Like that it is a test: signed ad hoc, only for this Mac. For a real one:

```bash
tools/macky release "<Name>.app" --out <folder> --identity "Developer ID Application: …" --notary macky --key <update key> --draft MackyGames/<repo>
```

Before there is a signature, an unsigned test version for players:

```bash
tools/macky release "<Name>.app" --out <folder> --prerelease 1 --draft MackyGames/<repo>
```

It leaves the draft of a pre-release `vX.Y.Z-beta.1` whose notes open with the notice that it is not signed and how to open it (`UNSIGNED` in `release.py`). It still stops if the app would not open on another Mac. `vX.Y.Z` stays free for the first stable release.

For a signed and notarized pre-release on the opt-in **Beta** update channel:

```bash
tools/macky release "<Name>.app" --out <folder> --prerelease 1 --identity "Developer ID Application: …" --notary macky --key <update key> --draft MackyGames/<repo>
```

It stamps `X.Y.Z-beta.1` and a build number strictly below `X.Y.Z` stable onto the copy before signing, notarizing and packing `update.json`, and creates the draft pre-release `vX.Y.Z-beta.1` without touching `releases/latest`. When published, the repo's `beta-channel.yml` workflow mirrors its three updater files to the rolling `beta` pre-release tag (`releases/download/beta/`).

## What it does, in order

1. Works on a copy. The app that was built does not change.
2. Puts SDL inside (`tools/build_sdl.sh` builds it once, for macOS 26, in `MackyGames/.deps/sdl-macos26`). The build uses Homebrew's, which only opens on this Mac or a newer macOS.
3. Checks what a player's copy cannot be missing: nothing inside asks for a newer macOS than the app says or opens a library that is only on this Mac, an icon for the app and one for the volume, an update address and the key that matches it. In a test it warns; with `--draft` it stops.
4. Asks the launcher to draw the window of the `.dmg`.
5. Erases the paths of this Mac that compilers leave inside, because they carry the name of its user. If the name is still somewhere, it stops.
6. Signs from the inside out with Apple's hardened runtime. Only the programs in `MackyLocalCode` (`Info.plist`) get `disable-library-validation`: the ones that load the module made on the player's Mac, or Metal Shader Converter, which is not signed by any developer. An ad hoc signature gives it to all, because without a developer not even the app's own libraries would load.
7. Notarizes the app and staples Apple's answer to it, so it opens without internet.
8. Makes the `.zip`, `update.json` and its signature (`macky_seed app`), and the `.dmg`. The `.dmg` is signed, notarized and stapled too.
9. With `--draft`, uploads them to a draft Release `vX.Y.Z`. A person reads it, tries the download on another Mac and publishes it.

Why this order: `kb get macos-games/app-signing-and-release#stapling-container-order-and-checks`.

## The window of the .dmg

`launcher/LauncherDiskImage.swift` draws it with the game's own `LauncherSkin`: its material, its logo, two places and an arrow. **It is the rule for every game and it is automatic: no game makes a picture by hand**, and the positions of the icons come from the same file.

- **No words.** It is one picture for every language; Finder writes the names of the app and of Applications.
- **A plate under each name.** Finder chooses black or white and nobody can change it, so the plate has 4.5:1 against both (a luminance of 0.18).
- **The icon is the game's.** An app without one gets a warning, never a made-up icon.
- **The game's name, with its spaces.** The app in the `.dmg` is called like `CFBundleName`, whatever the build calls it (`TheSims2.app` becomes `The Sims 2.app`).
- **Its own colors when it needs them.** `LauncherSkin.diskImage` is for a launcher that counts on pictures of the player's copy: here there is none, and its plain colors can be too dark.
- **The volume has its own icon:** the drive macOS shows for any disk image, untouched, with the app's icon on it and no shadow under that one. It shows on the desktop, in the sidebar and in the window's title. The downloaded `.dmg` file keeps the plain icon of macOS: one set on the file is lost when it is downloaded.
- The window is written straight into `.DS_Store` (`tools/macky_cli/ds_store.py`), without asking Finder: no permission, no screen, no waiting. The alias to the picture is written by hand because the system's would carry the path of the `.dmg` on the Mac that made it.

To see only the picture: `"<Name>.app/Contents/MacOS/<launcher>" --disk-image <folder>`.

## Once per person and Mac

These stay by hand, and no key or password is ever in a repo or a chat:

1. Join the Apple Developer Program and create the *Developer ID Application* certificate (only the account holder can).
2. `xcrun notarytool store-credentials macky`: it asks for the account and an app-specific password and keeps them in the keychain.
3. The update key ([app-update.md](app-update.md)), with a copy somewhere else.

## Tried and not tried

On 2026-12-28, macOS 27.4, with Age of Mythology: the `.dmg` (34 MB) and its window in Finder in Dark mode, and the launcher, the helper and `macky_recomp` starting from it with the hardened runtime, signed ad hoc. **Not tried:** a Developer ID, notarization, `--draft`, macOS 26, Light mode, another Mac, and a game being played with the hardened runtime.

Test: `ctest -R '^release$'` (makes a whole `.dmg` of a pretend app on a Mac; the rest also runs on Linux).
