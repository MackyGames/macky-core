---
summary: Drag-to-Applications disk images (.dmg) for macOS: container choice (dmg, zip, pkg), UDIF formats and filesystem, hdiutil vs diskutil image, the .DS_Store records that hold the Finder window, background alias and Retina TIFF, icon labels in light and dark mode, Applications link, App Translocation, moving to /Applications and ejecting
tier: advisory
last_verified: 2026-12-28
review_by: 2027-06-28
sources:
  - publisher: Apple Developer (Packaging Mac software for distribution)
    url: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution
  - publisher: Apple macOS 27.4 man pages (hdiutil, diskutil, tiffutil, SetFile)
    url: file:///usr/share/man/man1/hdiutil.1
  - publisher: dmgbuild (core.py and changelog)
    url: https://github.com/dmgbuild/dmgbuild
  - publisher: ds_store and mac_alias libraries
    url: https://github.com/dmgbuild/ds_store
  - publisher: create-dmg/create-dmg
    url: https://github.com/create-dmg/create-dmg
  - publisher: sindresorhus/create-dmg
    url: https://github.com/sindresorhus/create-dmg
  - publisher: electron-builder (dmg-builder)
    url: https://github.com/electron-userland/electron-builder/tree/master/packages/dmg-builder
  - publisher: The Eclectic Light Company
    url: https://eclecticlight.co/2024/05/14/lost-in-translocation/
  - publisher: LetsMove
    url: https://github.com/potionfactory/LetsMove
---

# Drag-to-Applications disk images

> Facts only. Bullets marked "Inference" are our own reading; "Reported" means a third-party project says so and nobody here has reproduced it. What was measured here says so.

> **Not confirmed** (not rules):
> - Which label color Finder really uses over a picture background, per macOS version (black on 27.2.1 and 27.4 in Dark, against several reports).
> - Whether APFS images show the background reliably today; two tools ship APFS by default.
> - The minimum window-to-picture offset on macOS 26 (32 pt is from one project on 27.2.1).
> - Whether `/Applications` shows a localized name under a symlink called `Applications`.
> - Any Apple Human Interface Guidelines page on disk image layout, arrows or wording (none found by search).
> - What VoiceOver reads in a styled window, and whether Increase Contrast or Reduce Transparency changes it.
> - Recommended color space for the background.
> - Quinn's App Translocation notes (forum thread 724969) and thread 811215 on Tahoe: not read, the forum answered HTTP 429.
> - Load-time and size figures for each format on a macky-core game; measure before choosing over `UDZO`.

## Container: disk image, zip or installer package
<!-- tags: topic=development-process; platform=macos; concern=compatibility,usability; keywords=dmg, zip, pkg, direct distribution, Developer ID, drag install, instalador -->
- Apple names zip archive, disk image and installer package as the common containers for direct distribution, and states no overall preference among them. [Apple Developer: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- A zip archive cannot be signed, so files in it that the code signature does not cover can be tampered with; a disk image can be signed. [Apple Developer: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- Apple says the disk image experience is easiest when the product is a single file or bundle. [Apple Developer: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- An installer package is the best choice for multiple components, specific install locations or custom code at install time. [Apple Developer: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- Apple says a third-party tool may add a background, arrange icons and add an Applications symlink, and that the result must be a signed, UDIF read-only zip-compressed image (`UDZO`). [Apple Developer: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- Apple asks to populate the source folder with `ditto` rather than `cp`, because `ditto` preserves symlinks. [Apple Developer: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]

## Formats, compression and filesystem
<!-- tags: topic=development-process; platform=macos; concern=compatibility,performance; keywords=UDZO, ULFO, ULMO, UDBZ, UDRW, APFS, HFS+, hdiutil, diskutil image, tamaño, reproducible -->
- Read-only compressed UDIF formats are `UDZO` (zlib), `ULFO` (lzfse, OS X 10.11 and later) and `ULMO` (lzma, macOS 10.15 and later); `UDBZ` (bzip2) is deprecated. [Apple man hdiutil, macOS 27.4: file:///usr/share/man/man1/hdiutil.1]
- Inference: with a minimum of macOS 26 all three formats open on every supported Mac, so the choice rests on Apple's `UDZO` instruction, size and speed. [Apple man hdiutil, macOS 27.4: file:///usr/share/man/man1/hdiutil.1]
- `hdiutil` compresses `UDZO` at zlib level 1 (fastest) unless `-imagekey zlib-level=` says otherwise; create-dmg offers level 9. [Apple man hdiutil, macOS 27.4: file:///usr/share/man/man1/hdiutil.1] [create-dmg: https://github.com/create-dmg/create-dmg/blob/master/create-dmg]
- Reported: `ULMO` images are smaller than `ULFO`, which are smaller than `UDZO`, and building them can take about three times longer. [autopkg pull 905: https://github.com/autopkg/autopkg/pull/905]
- `hdiutil create` defaults to APFS; an image built from `-srcfolder` defaults to `UDZO`. [Apple man hdiutil, macOS 27.4: file:///usr/share/man/man1/hdiutil.1]
- Current tools disagree on the filesystem: dmgbuild and create-dmg default to HFS+, while electron-builder and sindresorhus/create-dmg default to APFS. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py] [create-dmg: https://github.com/create-dmg/create-dmg] [electron-builder dmgUtil.ts: https://github.com/electron-userland/electron-builder/blob/master/packages/dmg-builder/src/dmgUtil.ts] [sindresorhus/create-dmg cli.js: https://github.com/sindresorhus/create-dmg/blob/main/cli.js]
- Reported: a background set through a classic alias does not show on an APFS image and does on HFS+. [klangche/USB-helper 494: https://github.com/klangche/USB-helper/issues/494]
- The `mac_alias` library records the volume as HFS+ (`H+`) when it creates an alias for a file. [mac_alias alias.py: https://github.com/dmgbuild/mac_alias/blob/master/src/mac_alias/alias.py]
- On macOS 27.4 the `hdiutil` man page says `diskutil image` is the preferred interface for attach, create, convert and detach. [Apple man hdiutil, macOS 27.4: file:///usr/share/man/man1/hdiutil.1]
- `diskutil image create blank` lists APFS, ExFAT, MS-DOS and None as filesystems, without HFS+. [Apple man diskutil, macOS 27.4: file:///usr/share/man/man8/diskutil.8]
- dmgbuild 2.0.0 (2026-11-11) makes an HFS+ image without `hdiutil`: a raw blank image from `diskutil image create`, attached without mounting, formatted with `newfs_hfs`, then converted with `diskutil image create from`. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py]
- dmgbuild 2.0.0 requires macOS 14, defaults to `ULFO` and no longer supports a zlib compression level. [dmgbuild changelog: https://github.com/dmgbuild/dmgbuild/blob/main/CHANGELOG.md]
- Reported: HFS+ images are not byte-reproducible as built, because of the volume UUID and timestamps; the Tor Project patches `newfs_hfs` for this. [Tor Browser build 40744: https://gitlab.torproject.org/tpo/applications/tor-browser-build/-/issues/40744]

## Window layout in .DS_Store
<!-- tags: topic=layout; platform=macos; concern=consistency,compatibility; keywords=DS_Store, bwsp, icvp, Iloc, vSrn, icvl, WindowBounds, iconSize, textSize, VolumeIcon, ventana Finder -->
- The layout is stored in the volume root's `.DS_Store`: `bwsp` (window), `icvp` (icon view), `icvl` (default view), `vSrn` (version) and one `Iloc` (x, y) per item. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py]
- `bwsp` holds `WindowBounds`, `ShowSidebar`, `ContainerShowSidebar`, `ShowToolbar`, `ShowStatusBar`, `ShowTabView`, `ShowPathbar`, `PreviewPaneVisibility` and `SidebarWidth`. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py]
- `icvp` holds `iconSize`, `textSize`, `labelOnBottom`, `arrangeBy`, grid and scroll values, `backgroundType` (0 default, 1 color, 2 picture), the color components and `backgroundImageAlias`. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py]
- The `ds_store` library reads and writes these records directly, so no Finder, GUI session or Apple events permission is needed. [ds_store store.py: https://github.com/dmgbuild/ds_store/blob/master/src/ds_store/store.py]
- Reported: Finder discards a whole `.DS_Store` icon-view record that is missing keys. [dhyegocalota/todz pull 87: https://github.com/dhyegocalota/todz/pull/87]
- create-dmg writes the layout by scripting Finder with AppleScript, with fixed delays, a close and reopen, a resize trick and polling until `.DS_Store` exists. [create-dmg template.applescript: https://github.com/create-dmg/create-dmg/blob/master/support/template.applescript]
- create-dmg defaults to a 5 second AppleScript sleep to work around intermittent "Can't get disk" (-1728) errors, and can skip the Finder step on headless or sandboxed builds, which leaves the window unstyled. [create-dmg README: https://github.com/create-dmg/create-dmg]
- Sending Apple events to Finder needs the user's Automation permission and fails with -1743 without it. [Apple Developer Forums: https://developer.apple.com/forums/thread/709877]
- Measured by one project on macOS 27.2.1: the window had to be 432 pt tall for a 400 pt background to show in full, so the window bounds include about 32 pt of title bar. [penmail pull 23: https://github.com/pentelic-ai/penmail/pull/23]
- Defaults differ per tool: create-dmg 500x350 with 128 pt icons and 16 pt text; sindresorhus/create-dmg 660x400 with 160 pt icons at (180,170) and (480,170); electron-builder 540x300. [create-dmg: https://github.com/create-dmg/create-dmg/blob/master/create-dmg] [sindresorhus cli.js: https://github.com/sindresorhus/create-dmg/blob/main/cli.js] [electron-builder dmgUtil.ts: https://github.com/electron-userland/electron-builder/blob/master/packages/dmg-builder/src/dmgUtil.ts]
- Measured here on macOS 27.4: an HFS+ `UDZO` image with a hand-written `.DS_Store` (`bwsp`, `icvp` with a classic alias, `icvl`, `vSrn`, `Iloc`) shows its background, positions and Applications icon; the window is the picture plus 32 pt. [macky-core docs/release.md: https://github.com/MackyGames/macky-core/blob/main/docs/release.md]
- Measured here on macOS 27.4 with 128 pt icons and 13 pt text: the middle of a label is about 83 pt under the middle of its icon. [macky-core docs/release.md: https://github.com/MackyGames/macky-core/blob/main/docs/release.md]
- A volume icon is `.VolumeIcon.icns` at the root plus the custom-icon attribute on the volume (`SetFile -a C`). [create-dmg: https://github.com/create-dmg/create-dmg/blob/master/create-dmg]
- `SetFile` is marked deprecated since Xcode 6. [Apple man SetFile: file:///Applications/Xcode.app/Contents/Developer/usr/share/man/man1/SetFile.1]
- A classic alias stores the volume name in a 28-byte Pascal string (27 characters), and sindresorhus/create-dmg rejects longer titles for that reason. [mac_alias alias.py: https://github.com/dmgbuild/mac_alias/blob/master/src/mac_alias/alias.py] [sindresorhus cli.js: https://github.com/sindresorhus/create-dmg/blob/main/cli.js]

## Background picture
<!-- tags: topic=imagery,image-formats; platform=macos; concern=compatibility,quality; keywords=background, fondo, Retina, @2x, tiffutil, cathidpicheck, TIFF, alias, pBBk -->
- The picture is a file inside the image (dmgbuild: `.background.tiff` or `.background.<ext>` at the root; create-dmg: `.background/<name>`), referenced by the alias in `icvp`. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py] [create-dmg: https://github.com/create-dmg/create-dmg/blob/master/create-dmg]
- From macOS 26.2 Finder showed no background when `.DS_Store` held a `pBBk` bookmark record; dmgbuild 1.6.7 fixed it by no longer writing it. [dmgbuild issue 273: https://github.com/dmgbuild/dmgbuild/issues/273] [dmgbuild changelog: https://github.com/dmgbuild/dmgbuild/blob/main/CHANGELOG.md]
- Reported: one user still saw no background on 26.2 with dmgbuild 1.6.7. [dmgbuild issue 273: https://github.com/dmgbuild/dmgbuild/issues/273]
- `tiffutil -cathidpicheck` joins the 1x and @2x pictures into one TIFF that follows Apple's resolution-independent bitmap guidelines, and warns when the sizes do not match. [Apple man tiffutil: file:///usr/share/man/man1/tiffutil.1]
- dmgbuild and electron-builder run `tiffutil -cathidpicheck` when an `@2x` file sits next to the background. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py] [electron-builder dmgUtil.ts: https://github.com/electron-userland/electron-builder/blob/master/packages/dmg-builder/src/dmgUtil.ts]
- Inference: the 1x picture should be the window's content size in points and the @2x twice that in pixels, since electron-builder sizes the window from the picture. [electron-builder dmgUtil.ts: https://github.com/electron-userland/electron-builder/blob/master/packages/dmg-builder/src/dmgUtil.ts]

## Icon labels in light and dark mode
<!-- tags: topic=theming; platform=macos; concern=legibility,a11y; keywords=dark mode, modo oscuro, icon label, etiquetas, contraste, plate, background picture -->
- Measured by one project with screenshots on macOS 27.2.1: over a background picture Finder draws icon labels black in both Light and Dark. [penmail pull 23: https://github.com/pentelic-ai/penmail/pull/23]
- Reported, and contradicting the measurement above: other projects say labels are black in Light and white in Dark, and design a mid-tone plate that reads with either. [margin pull 28: https://github.com/Nkr1shna/margin/pull/28]
- Measured here on macOS 27.4 in Dark mode, over a background picture: Finder draws the labels black. Light mode and macOS 26 were not measured. [macky-core docs/release.md: https://github.com/MackyGames/macky-core/blob/main/docs/release.md]
- Inference: a plate with relative luminance near 0.18 under each label gives about 4.5:1 against both black and white text, so it holds whichever report is right. [W3C WAI: https://www.w3.org/WAI/WCAG22/Understanding/contrast-minimum.html]

## Applications link and layout content
<!-- tags: topic=ux-writing,assistive-technology; platform=macos; concern=usability,localization,a11y; keywords=Applications, symlink, alias, arrow, flecha, texto, idiomas, VoiceOver, Aplicaciones -->
- dmgbuild and create-dmg make the Applications drop target as a symlink to `/Applications`. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py] [create-dmg: https://github.com/create-dmg/create-dmg/blob/master/create-dmg]
- Reported: on macOS 26 Finder can draw that symlink as a blank icon, especially in Dark; one project switched to a Finder alias with the folder icon set on it, not yet confirmed in Finder. [opaline pull 541: https://github.com/evrendom/opaline/pull/541] [C-Command forum: https://forum.c-command.com/t/application-folder-icon-not-visible-in-dmg-on-macos-26/17498]
- WCAG 1.4.5 asks for real text instead of images of text; Inference: with one picture for 27 languages, the background should carry no words and let an arrow plus the localized app and folder icons explain the action. [W3C WAI: https://www.w3.org/WAI/WCAG22/Understanding/images-of-text.html]
- Inference: a background picture has no text alternative in `icvp`, so nothing needed to complete the install may exist only in the picture. [dmgbuild core.py: https://github.com/dmgbuild/dmgbuild/blob/main/src/dmgbuild/core.py]

## Running from the image, moving and ejecting
<!-- tags: topic=interaction; platform=macos; concern=usability,compatibility,security; keywords=App Translocation, Gatekeeper path randomization, quarantine, move to Applications, mover a Aplicaciones, LetsMove, eject, expulsar -->
- A person may run the app straight from the disk image; Gatekeeper then randomizes its path on first launch, and Apple asks to test a later launch too. [Apple Developer: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- Apple says an app the person moves to another location before launching is not translocated. [Apple Developer: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- Translocation needs a quarantined app, opened through Launch Services, that Finder has not moved individually since it arrived. [Eclectic Light: https://eclecticlight.co/2024/05/14/lost-in-translocation/]
- The Security framework headers of the public macOS SDK declare no `SecTranslocate` function. [Apple macOS SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk/System/Library/Frameworks/Security.framework/Headers/]
- LetsMove (public domain) detects a disk image with `statfs` plus `hdiutil info -plist`, copies the app to Applications, removes the quarantine attribute, relaunches and runs `hdiutil detach` five seconds later. [LetsMove PFMoveApplication.m: https://github.com/potionfactory/LetsMove/blob/master/PFMoveApplication.m]
- LetsMove does not support sandboxed applications. [LetsMove README: https://github.com/potionfactory/LetsMove]
