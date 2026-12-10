# Study: integrating MackyGames games with the macOS games system

What it takes for one of our games (`TheSims2.app` and the ones that follow) to fit in with the Games app, Game Center, Game Mode, controllers and the rest of the macOS 26/27 pieces, and what each one implies. **It is a study for making decisions; it does not change engine code.** The curated facts, without recommendations, are in [`knowledge/macos-games/system-integration.md`](../knowledge/macos-games/system-integration.md) (`kb search "game center developer id"`).

Date: 2026-12-09. Machine: macOS 27.3, Xcode 27.2, SDK `MacOSX27.2.sdk`. No game was opened for this study.

**Tags:**

- **[doc]** verified in official Apple documentation (URL and date in §9).
- **[SDK]** verified in the `MacOSX27.2.sdk` headers or in Xcode 27.2 files on this machine (path in §9).
- **[code]** verified in our code (file:line).
- **[inferred]** my own deduction, without proof; I say where it comes from.

The KB does not cover Game Center, Game Mode or the Games app (`kb search "game center"` and `"game mode"` with no useful results). It does cover how MetalHorizon reads controllers with GameController (`metalhorizon/xbox-store-licence-and-download#package-identity-gameinput-and-the-gdk-surface`). Our own precedent: in `sims1-engine-arm/docs/plan-launcher-instalador.md` §5.2.3 Esteban already decided "only Game Mode, no GameKit" for The Sims 1.

## 0. Summary

- **Game Center is out for us:** Apple's official table of macOS capabilities grants it only to Apple Developer Program apps through the App Store (or development/ad hoc profiles), **not to Developer ID** [doc: F6]; Xcode 27.2 says the same [SDK]. Without Game Center there are no achievements, leaderboards, challenges, activities or friends in the Games app. Mapping EA's/Valve's achievements would, in addition, publish their content under Esteban's account (§7.4). **I do not recommend doing it.**
- **What does help, for free and without an account:**
  1. **Game Mode:** `LSSupportsGameMode = true` (macOS 26+) in the `Info.plist`; it turns on in full screen and gives CPU/GPU priority and double-rate Bluetooth for controllers and AirPods [doc: F7, F9]. `GCSupportsGameMode` is for iOS, not for the Mac [doc: F8].
  2. **Controllers through GameController.framework:** today we read through SDL2 (which underneath is SDL3 and already links GameController) [code]. Reading directly gives the customization in System Settings > Game Controllers and the macOS 27 Home button [SDK].
  3. **Metal Performance HUD** (`MTL_HUD_ENABLED=1`) for measuring and for seeing whether Game Mode is active [doc: F10].
- **The Games app:** Apple only documents entry through App Store Connect, but **an ad hoc `.app` does show up**: on 2026-12-09 Esteban saw `TheSims2.app` (ad hoc signature, game `LSApplicationCategoryType`) in "Continue Playing" in the Games app (§1.2). What decides it is still unknown (the category or just having opened it).
- **To distribute the games to other people** the developer account (USD 99/year), Developer ID and notarization are needed. The delicate point is that the ARM64 module produced by "Preparing the game…" ("Preparando el juego") is signed on the user's Mac and needs `disable-library-validation` (§6.2, §7.2).
- **iCloud saves:** the current model (`~/Documents/Games`) still works. GameSave (macOS 26) is better at conflicts, but it needs an account, Developer ID and a provisioning profile (§5.4).
- **The biggest risk is not technical:** the `.app` is called "The Sims 2". Before distributing it signed, switch to a MackyGames name of our own (§7.4).
- **Order:** §6.5.

## 1. Games app (Games.app, macOS 26)

### 1.1 What it is and what it shows

- Tabs: **Home, Play Together, Library and Search**; Apple Arcade appears in Home [doc: F1, F2].
- **Library:** "games they've already installed", filterable by controller support; the "supports controller" badge comes from the Game Controller capability in Xcode [doc: F2].
- **Play Together and friends' activity** come from Game Center friends and groups; "Top Played Games" and "Friends Are Playing" too [doc: F2, F5].
- **Challenges:** they are built on Game Center leaderboards [doc: F2]. In the SDK, `GKChallenge` is deprecated in 26.0 and replaced by `GKChallengeDefinition` [SDK: `GKChallenge.h:19-21`, `GKChallengeDefinition.h:17`].
- App settings: only "combine game activity" (App Store, Arcade, Game Center) and resetting the identifier [doc: F27].
- Each Game Center piece that is integrated gives the system more data to show the game in more places [doc: F5].

### 1.2 How a game that does not come from the App Store gets in

- **What is documented is the App Store path:** the game appears if its primary category in App Store Connect is Games; name, subtitle, category and age rating come from App Store Connect [doc: F2]. The developer page says games are shown "automatically" in the Games app, without mentioning other distribution channels [doc: F3].
- **For a Developer ID or ad hoc game, Apple says nothing** [not found]. No page links `LSApplicationCategoryType` with the Library [not found].
- Secondary sources contradict each other: MacStories' macOS 26 review says the Mac Library lists games that are not from the Mac App Store, like Steam ones [secondary: S1]; a MacRumors thread reports that Steam, Epic and GOG games did not appear [secondary: S2].
- **Hypothesis to test** [inferred]: if the Library lists local apps, it most likely uses the `Info.plist` category (`LSApplicationCategoryType`), which `TheSims2.app` already declares. It can be checked without opening the game: with `TheSims2.app` in `/Applications`, open the Games app and look at the Library. This needs Esteban's yes only to open the Games app, not the game.
- **Seen live (2026-12-09, Esteban's screenshot):** `TheSims2.app`, signed ad hoc and with a game category in the `Info.plist`, shows up in "Continue Playing" in the Games app, next to App Store and Apple Arcade games. It remains to test without the category to know whether it is the category or just usage that puts it there [verified live].

### 1.3 What each thing needs

| What the Games app shows | What it needs | For us |
|---|---|---|
| Game in the Library | Documented: registration in App Store Connect. Undocumented: maybe the `Info.plist` category | Test (§1.2). If the category is enough, it is done |
| "Supports controller" badge | Game Controller capability (`GCSupportedGameControllers` in `Info.plist`, macOS 10.9+) [doc: F2, F13] | Cheap; it is an `Info.plist` key [inferred: the Xcode capability writes that key] |
| Activity, friends, Play Together | Game Center | Not available for Developer ID (§2) |
| Challenges | Game Center + leaderboards | Same |
| Game Overlay (Command-Esc) | Full screen; works with any game in full screen [doc: F9] | We already have it if the user goes full screen [inferred] |

## 2. Game Center and GameKit

### 2.1 The short answer: Game Center is not available for Developer ID

- **Official table of macOS capabilities:** columns "Apple Developer Program", "Developer ID" and "Apple Developer" (free account). The **Game Center row only has a mark under Apple Developer Program**; Developer ID and the free account are blank [doc: F6].
- **The same in Xcode 27.2 on this machine:** the portal capabilities cache gives Game Center the distribution types `AD_HOC`, `DEVELOPMENT` and `STORE` (App Store Connect), **without `DEVELOPER_ID`**; iCloud does have `DEVELOPER_ID` [SDK: `DVTPortalCachedPortalCapabilities.json`, ids `GAME_CENTER` and `ICLOUD`, file dated Oct 19].
- In practice: a game with Game Center **is distributed through the Mac App Store**, or tested with development/ad hoc profiles on registered Macs (up to the account's device quota) [inferred from F6 and the cache].
- The page for the `com.apple.developer.game-center` entitlement only says "enable Game Center in Xcode" (macOS 10.8+) and does not talk about distribution [doc: F26].

### 2.2 What it needs, even through the App Store

- **Paid account:** USD 99/year [doc: F21]; capabilities marked only for the program require the paid account [doc: F6].
- **Entitlement + provisioning profile:** restricted entitlements are authorized by a profile embedded in `Contents/embedded.provisionprofile` [doc: F20].
- **Configuration of achievements, leaderboards, challenges and activities:** in App Store Connect, through its API, or in an Xcode 26 **`.gamekit` bundle** that syncs with App Store Connect and allows local testing with the Game Progress Manager [doc: F5]. That implies an app record with the same bundle id [inferred from F5]. The SDK confirms that achievements and leaderboards are "App Store Connect resources" with state `Released`/`Prerelease` (`GKReleaseState`, macOS 15.4) [SDK: `GKReleaseState.h`].
- **Initializing GameKit:** authenticate the local player (`GKLocalPlayer.local.authenticateHandler`) before using any other API, or everything fails [doc: F5, GameKit documentation] [SDK: `GKLocalPlayer.h:48`].
- **Achievements:** names, descriptions and images localized per language; an achievement that has been used cannot be deleted [doc: F5, F25].

### 2.3 Game layer in macOS 26/27 (SDK 27.2)

- **Access point (`GKAccessPoint`):** Game Center's floating button; on macOS it opens the Game Overlay [doc: F4]. It can open an achievement, a leaderboard or a player directly (macOS 15) and "Play Together" (macOS 26) [SDK: `GKAccessPoint.h:68-83`]. `showHighlights` was deprecated in 26 [SDK: `GKAccessPoint.h:46`].
- **Activities (`GKGameActivity`, macOS 26):** sessions with start, pause and end, *party codes* and shareable invitations; they record the session's achievements and scores [SDK: `GKGameActivity.h:21-124`] [doc: F5, F28].
- **Developer-defined challenges (`GKChallengeDefinition`, macOS 26)** on top of a leaderboard [SDK: `GKChallengeDefinition.h:17-45`].
- **Achievement notifications:** `GKAchievement.showsCompletionBanner` shows the system notice on completion [SDK: `GKAchievement.h:46`]. `GKNotificationBanner` is deprecated since macOS 14 [SDK: `GKNotificationBanner.h:11`].
- **Friends list:** needs `NSGKFriendListUsageDescription` in `Info.plist` [SDK: `GKLocalPlayer.h:183-212`].

### 2.4 Can the original game's achievements be mapped to Game Center?

Technically yes; in practice it is not a good idea. Details and legal risk in §7.4. Summary:

1. **It requires leaving Developer ID** for the App Store or staying ad hoc (registered Macs), per §2.1.
2. **It requires publishing someone else's content:** the text and image of each achievement are uploaded by whoever registers the app; if they are EA's or Valve's, their content is published under Esteban's account. App Review Guideline 5.2/5.2.1 asks to use only your own or licensed content and not to use trademarks without permission [doc: F24].
3. **The Sims 2 has no in-game achievements** [inferred: the original is from 2004, before PC achievements; I did not verify it in the exe]. For AoM Retold the achievements live in Steam, and `steam_bridge` talks to the real `steamclient.dylib`, so they should reach Steam without doing anything [inferred: `steamclient_x86.cpp:184` resolves `GetISteamUserStats`; I did not test an achievement].
4. **Abusing Game Center** is prohibited by Guideline 2.5.3 [doc: F24]; replicating achievements from another platform is not explicitly mentioned there [not found].

<a id="3-modo-juego"></a>

## 3. Game Mode

### 3.1 Facts

- **Both keys exist in the system:** the macOS 27.3 dyld cache contains the strings `LSSupportsGameMode` and `GCSupportsGameMode` (`/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e.01`, `.05`, `.30`) [SDK: local system, it only proves the system reads them].
- **Xcode only exposes `GCSupportsGameMode`** as a build setting (`INFOPLIST_KEY_GCSupportsGameMode`, "Supports Game Mode", boolean) [SDK: `CoreBuildSystem.xcspec:4729-4733`].
- **`LSSupportsGameMode`** (boolean, macOS 26.0+): `true` makes Game Mode available, `false` turns it off for games that do not need it; without the key, Game Mode "might not turn on" [doc: F7].
- **`GCSupportsGameMode` is for iOS/iPadOS 18.0, deprecated in 18.6, with no entry for macOS** [doc: F8]. Putting it in a Mac `.app` does no harm, but it is useless; the Mac key is `LSSupportsGameMode`.
- **When it turns on:** when the game enters full screen, and it turns off on exit; it needs Apple Silicon and macOS 14+. In macOS 26 it is turned on or off from the game icon in the menu bar or with **Command-Esc** (Game Overlay > Settings > Game Mode) [doc: F9]. Apple does not say on that page that the game category is needed; the `sims1-engine-arm` plan and common practice set it anyway [inferred].
- **The Metal Performance HUD shows whether Game Mode is active** [doc: F10]. It is the cheap way to check without instrumenting anything.

### 3.2 Where we are today

- `sims2-mac/resources/Info.plist` already declares `LSApplicationCategoryType = public.app-category.simulation-games` and does **not** declare `LSSupportsGameMode` or `GCSupportsGameMode` [code].
- `LSMinimumSystemVersion` says 14.0, but macky-core requires macOS 26 (Metal 4 is the base) [code: `sims2-mac/resources/Info.plist`, `AGENTS.md`]. It does not block anything in this study, but it is an inconsistency worth fixing in the same change.
- The window is an SDL one; full screen is the one from the macOS green button (its own Space), which is the one that activates Game Mode [inferred: `sims2-mac/src/main.cpp` does not call `SDL_SetWindowFullscreen`].

### 3.3 What one of our games gains

- **Higher CPU and GPU priority** for the game [doc: F9]. For us it weighs more than usual: the interpreter/recompiler and pipeline compilation compete for CPU with everything else, and "Preparing the game…" already runs `macky_recomp` with `nice 10` (`AGENTS.md`, section "Preparando el juego"). How many frames are gained **is not measured**: it has to be measured with `docs/medicion.md` (median of several runs, with and without Game Mode) before saying it improves anything.
- **Double Bluetooth sampling rate** for controllers and AirPods [doc: F9]: less latency on the controller and on `dsound_coreaudio` audio when the player uses Bluetooth headphones.
- **Cost:** one key in `Info.plist`. It needs no account, no Developer ID signature and no entitlement [doc: F7 mentions none] [inferred that the ad hoc signature is enough: I did not test it].
- **Recommendation:** `LSSupportsGameMode = true` in every game, `LSMinimumSystemVersion = 26.0`, and verify it with the HUD in full screen. It is the first thing I would do.
- **Done (2026-12-09, branch `claude/modo-juego-7ffc61`):** `macky_game_info_plist(<app> CATEGORY ...)` writes the three `Info.plist` keys (the game no longer repeats them) and `macky::EnableNativeFullscreen(window)` makes the green button and Ctrl+Cmd+F go to native full screen, with the image at its aspect ratio and black bars; sims2-mac is the first to use it. Live verification: [`docs/modo-juego.md`](modo-juego.md).

## 4. Controllers

### 4.1 What macky-core has today

- **There is no direct `GameController.framework`.** `grep -ri "GameController\|GCController"` only finds `src/x86_recomp/x86_dinput8.cpp` and its header, and there it is SDL2's `SDL_GameController` [code].
- **DirectInput 8 (32 bits):** `src/x86_recomp/x86_dinput8.cpp` presents **every controller as "Controller (XBOX 360 For Windows)"** with the layout Windows gives it under DirectInput: X/Y left stick, Rx/Ry right stick, Z = both triggers on one axis, 10 buttons and a D-pad (`x86_dinput8.cpp:17-20`, `:154-162`). It reads the first SDL2 controller (`:248-256`) or, if the game asks for it, a state set by the host (`include/macky/dinput8_types.hpp:340-352`, `joystick_connected`). Command is mapped to the Windows key and Option to Alt (`:21`, `:1109`) [code].
- **Pending items marked in that file:** action mapping (`EnumDevicesBySemantics`, `ConfigureDevices`) and force feedback answer `DIERR_UNSUPPORTED`; `SetEventNotification` stores the event but never signals it (`x86_dinput8.cpp:23-25`) [code].
- **XInput: does not exist.** No shim for `xinput1_3.dll` / `xinput1_4.dll` / `xinput9_1_0.dll` in 32 or 64 bits (the `grep xinput` matches in `src/` are `D3D12_INPUT_ELEMENT`, not XInput) [code].
- **64-bit DInput: does not exist.** `x64_shims_user32_windows.cpp` only has `SendInput` for keyboard and mouse [code].
- **AoM Retold needs neither of them:** its controller goes through **Steam Input** (`SteamInput006`) and it does not import `dinput8` or `xinput` (`aomretold-mac/docs/analisis.md:56`, `:76`) [code].
- **SDL underneath already uses GameController.framework:** Homebrew's SDL2 is `sdl2-compat 2.32.74` on top of `SDL3 3.4.20`, and `libSDL3.dylib` links `GameController.framework`, `IOKit`, `ForceFeedback` and `CoreHaptics` (`otool -L`). SDL3 has two paths on the Mac: its HIDAPI driver (reads the raw USB/Bluetooth of Xbox, DualSense and Switch Pro) and the MFi driver (GameController.framework), with the hint `SDL_HINT_JOYSTICK_MFI` [local SDL3 SDK]. **Which one wins for each controller I did not verify** [inferred: according to the SDL documentation, HIDAPI usually has priority for the controllers it knows, and then the system customization would not apply].

### 4.2 What GameController.framework provides (SDK 27.2)

- Specific profiles: `GCXboxGamepad` (macOS 11, Share button since 12), `GCDualSenseGamepad` (macOS 11.3, adaptive triggers `GCDualSenseAdaptiveTrigger`), `GCDualShockGamepad`; categories `GCProductCategoryXboxOne`, `DualSense`, `DualShock4`, `MFi`, `HID` (macOS 13), `ArcadeStick` (macOS 14) [SDK: `GCXboxGamepad.h:15`, `GCDualSenseGamepad.h:19`, `GCProductCategories.h:21-32`].
- **System customization:** when the user changes the button mapping in Settings, GameController posts `GCControllerUserCustomizationsDidChangeNotification` and the game receives the buttons **already remapped** (macOS 13) [SDK: `GCController.h:74-95`]. It only reaches whoever reads through GameController; whoever reads raw HID does not see it [inferred].
- **Home button (new in macOS 27):** `GCControllerHomeButtonSettingsManager` lets you read what the system does with the controller's Home button (open the current app, another action or nothing) and request an action inside the app [SDK: `GCControllerHomeButtonSettingsManager.h:15-33`, `API_AVAILABLE(macos(27.0))`].
- **Background:** since macOS 11.3 an app does not receive the controller if it is not in front, unless `GCController.shouldMonitorBackgroundEvents = YES` [SDK: `GCController.h:161-169`].
- Battery, light, haptics (`GCDeviceBattery`, `GCDeviceLight`, `GCDeviceHaptics`) and the new `GCController.input` API (macOS 14) [SDK].

### 4.3 Mapping to our shims

| What the game asks for | Source on the Mac | What is missing |
|---|---|---|
| DirectInput 8, 32 bits (NFSU2, games from 2000-2008) | Today SDL2 → virtual Xbox 360 | Nothing to work. For system customization: read through GameController (see recommendation) |
| XInput (games from 2006+, most 64-bit ones) | No shim | A minimal `xinput1_4` / `1_3` / `9_1_0`: `XInputGetState`, `XInputSetState` (vibration), `XInputGetCapabilities`, `XInputEnable`. The state comes from the same source as DInput8. It is done when a game imports it (`CheckImportCoverage` says so in the `[imports]` line) |
| Steam Input (AoM Retold) | `steam_bridge` over `steamclient.dylib` | Steam solves it: its layer reads the Mac's controller |
| GameInput (GDK, recent Xbox PC games) | None | Out of scope today; MetalHorizon serves it from XInput (`metalhorizon/xbox-store-licence-and-download#package-identity-gameinput-and-the-gdk-surface`) |

**Recommendation:** a single controller source in macky-core, `macky/gamepad.hpp`, that reads **GameController.framework** (a small `.mm`) and delivers an XInput-like state (`XINPUT_GAMEPAD`: buttons, 2 sticks, 2 separate triggers). DInput8 and the future XInput read from there. Why GameController and not SDL: it is the only thing that respects the customization in System Settings > Game Controllers and the Home button, and it does not depend on which driver SDL picks. SDL stays as a fallback if GameController does not see the controller. Cost: zero money, no account; GameController needs no entitlement [SDK: no entitlement key in the headers] [inferred for the cost].

## 5. Other pieces

### 5.1 Metal Performance HUD

- It is turned on with `MTL_HUD_ENABLED=1`; `MTL_HUD_LOG_ENABLED=1` and `MTL_HUD_LOG_SHADER_ENABLED=1` depend on it; in Xcode, scheme > Diagnostics > Show Graphics Overview [doc: F10]. On macOS it has a menu and a configuration panel (triple click on the HUD) [doc: F14]. `MTL_HUD_INSIGHTS_ENABLED=1` gives performance recommendations [doc: F10].
- It shows whether Game Mode is active [doc: F10]. The doc says "your Metal app" without restrictions; it works with our backend [inferred]. `docs/metalhorizon-estudio.md:62` and `docs/nx2apple-estudio.md:237` already cite it.
- **For us:** free. Document it in `docs/medicion.md` and, if wanted, an item in the developer console that relaunches with the variable. It needs nothing from Apple.

### 5.2 Achievement notifications

- The system ones are Game Center's (`showsCompletionBanner`) and they are tied to §2. The alternative without Game Center is `UNUserNotificationCenter` (local notification), which is what Apple recommends instead of `GKNotificationBanner` [SDK: `GKNotificationBanner.h:11`]. It asks the user for notification permission [inferred].
- **Recommendation:** do not do it. Without our own achievements there is nothing to notify, and notifying EA achievements is the same problem as §7.4.

### 5.3 Capture and recording

- **Game Overlay:** Command-Esc in full screen or the game icon in the menu bar [doc: F9]; according to MacStories, also the controller's Xbox or PS button [secondary: S1].
- **Controller buttons** can be assigned to taking a screenshot or recording a short clip, if the controller supports it (System Settings > Game Controllers) [doc: F12].
- **General recording:** Command-Shift-5 [doc: F29, read in a search summary, not the page].
- **For us:** the system gives it for free to any app with a window; our job is not to get in the way. Concrete risk: if the game captures Command-Esc or Command-Shift-5 as guest keys, the system shortcut might not get through [inferred: `x86_dinput8.cpp:1109` maps Command to the Windows key and `sims2-mac/src/main.cpp:1250-1262` intercepts Command+A]. We have to test that those two shortcuts still work in full screen.

### 5.4 iCloud saves

- **Today:** `ConfigureGameSaveRoot` puts saved games in `~/Documents/Games/<Juego>/`, which iCloud Drive syncs if the user has "Desktop & Documents" turned on, and marks "Keep Downloaded" once per Mac without fighting if the user unchecks it; caches go to `~/Library/Application Support/MackyGames/<Juego>/`, outside iCloud (`include/macky/win32_vfs.hpp:189-209`, `src/win32_shims/win32_vfs.cpp:1659`) [code]. It needs no account or entitlement, but it depends on a user setting and does not handle conflicts between two Macs.
- **GameSave (macOS 26):** saves to iCloud Drive with conflict handling and offline play; if iCloud Drive is off it saves locally [doc: F18]. It needs the iCloud capability with iCloud Documents and a container [doc: F18]. In the SDK: `GSSyncedDirectory openDirectoryForContainerIdentifier:` starts the sync; `finishSyncing:completionHandler:` shows the progress in a game window and **a system screen to choose a version if there is a conflict**; states `Ready`, `Offline`, `Local`, `Syncing`, `Conflicted`, `Error`, `Closed` [SDK: `GSSyncedDirectory.h`].
- **Does it work with Developer ID?** The capabilities table marks iCloud Documents for Developer ID [doc: F6] and the Xcode cache gives iCloud the "MAC Direct Distribution" environment with `CloudDocuments` [SDK]. That GameSave in particular works this way is not written anywhere [not found; inferred that it does].
- **Fit with our model:** GameSave gives its own container URL, not `~/Documents`. The change would be to pass that URL to `ConfigureGameSaveRoot` as the root. Games already saved in `~/Documents/Games` would need a one-time migration [inferred].
- **Recommendation:** stay with `~/Documents/Games` for now. GameSave needs a paid account, Developer ID, a provisioning profile and a migration; it is only worth it if real conflicts between Macs show up.

### 5.5 System keyboard shortcuts

- Command-Esc opens the Game Overlay and toggles Game Mode in macOS 26 [doc: F9]; Command-Control-Esc stops recording [doc: F29, search summary].
- The shortcuts the game must not swallow: Command-Tab, Command-Q, Command-H, Command-Esc, Command-Shift-3/4/5, Control-Command-F (full screen) [inferred: standard macOS shortcuts]. Sims 2 already treats Command-Q as quit (`sims2-mac/src/main.cpp:1098`) [code]. A common test in macky-core that the guest keyboard does not consume system shortcuts is still missing.

### 5.6 Game Porting Toolkit

- **Current version: Game Porting Toolkit 4** (WWDC26, session 357): skills for agents, an evaluation environment for Windows games (full Metal 4), Metal Shader Converter, metal-cpp and samples [doc: F15, F16].
- The skills cover windows, the full-screen cycle, frame pacing, controllers and MetalFX; macOS 27 brings HUD debugging layers [doc: F16].
- **HIG "Designing for games":** design for full screen, accept each platform's default input (on the Mac, keyboard and mouse or trackpad), recognize paired controllers automatically and integrate Game Center [doc: F17].
- **For us:** from the toolkit we already use Metal Shader Converter; the evaluation environment is D3DMetal on Wine and is excluded by rule (`.claude/rules/directx-metal4.md`). What does help is the **system-fit checklist** from the HIG and the skills: clean full screen, frame pacing, controllers recognized automatically. Reading the GPTK 4 skills is a separate study I did not do [not verified].

## 6. What it implies for us

### 6.1 Cost and requirements per piece

| Piece | Developer account (USD 99/year) | Signature | Notarization | Entitlement | Provisioning profile | App Store Connect |
|---|---|---|---|---|---|---|
| Game category + Game Mode | No | Ad hoc works | No | No | No | No |
| Controllers through GameController | No | Ad hoc works | No | No | No | No |
| Open without Gatekeeper warnings | **Yes** | Developer ID | **Yes** | No (hardened runtime yes) | No | No |
| iCloud saves with GameSave | **Yes** | Developer ID | Yes | `com.apple.developer.icloud-container-identifiers` + `icloud-services` | **Yes** (Developer ID) | No |
| Game Center (achievements, leaderboards, challenges, activities) | **Yes** | **Only App Store or development/ad hoc**, not Developer ID | — | `com.apple.developer.game-center` | Yes | **Yes** (registration of the app and the achievements) |

Sources for the table: portal capabilities in Xcode 27.2 (`DVTPortalCachedPortalCapabilities.json`: Game Center with distribution `AD_HOC`, `DEVELOPMENT`, `STORE`; iCloud with `DEVELOPER_ID` and the "MAC Direct Distribution" environment) [SDK]; `GSSyncedDirectory.h` (uses the first container of `com.apple.developer.icloud-container-identifiers`) [SDK]; official table of macOS capabilities (Game Center only in the Apple Developer Program; iCloud and hardened runtime also in Developer ID) [doc: F6]; cost USD 99/year [doc: F21]; automatic notarization, "not App Review" [doc: F19]; Developer ID profiles for restricted entitlements, hardened runtime without a profile [doc: F20]. That Game Mode and GameController work with an ad hoc signature is [inferred]: no page asks for anything else.

### 6.2 What goes in macky-core (generic)

- **`macky/gamepad.hpp`** (§4.3): common controller state from GameController, with an SDL fallback. DInput8 uses it right away; XInput when a game imports it.
- **CMake `macky_bundle_game(<app> ...)`** or extend `macky_bundle_locale`/`macky_bundle_recomp`: writes the common keys into the `Info.plist` (`LSSupportsGameMode`, `GCSupportedGameControllers`, `LSMinimumSystemVersion` 26.0) so that no game forgets them. The game sets its category.
- **Signing and notarization** as a script in `tools/` (`tools/firmar_y_notarizar.sh`): signs from the inside out (`Contents/Helpers/macky_recomp`, dylibs, app) with hardened runtime and entitlements, `notarytool submit --wait`, `stapler staple`. Credentials in the keychain, never in the repo.
- **Engine entitlements with hardened runtime:** there is no JIT (`grep MAP_JIT` with no results) [code], but the ARM64 module that "Preparing the game…" produces is signed ad hoc on the user's Mac and loaded with `dlopen` (`src/prepare/prepare.cpp:173`, `src/x86_recomp/x86_hybrid.cpp:1690`), just like Valve's `steamclient.dylib` (`src/steam_bridge/steam_bridge.cpp:237`) [code]. With hardened runtime that needs `com.apple.security.cs.disable-library-validation`, as `docs/nx2apple-estudio.md:204` already noted [inferred from that note; not tested with a notarized app]. **It is the item with the highest technical risk in the study** (§7.2).
- **GameSave** (if chosen): a `macky/game_save_sync.hpp` that opens the `GSSyncedDirectory` before `ConfigureGameSaveRoot` and passes its URL as `docs_root`.

### 6.3 What goes in each game (`*-mac`)

- `resources/Info.plist`: its `LSApplicationCategoryType` (Sims 2: `simulation-games`; NFSU2: `racing-games`; Zoo Tycoon 2: `simulation-games`), name, icon.
- `CMakeLists.txt`: one line to call the common bundle function and another for the signing script.
- The game's `*.entitlements` only if it uses iCloud (its container `iCloud.com.mackygames.<juego>`).
- If there were ever Game Center: its own achievements, its texts and its images, and the registration in App Store Connect. None of that is generic.

### 6.4 What changes in `macky-store`

- `macky-store/PLAN.md` launches each `.app` with `NSWorkspace.openApplication` (step 2). That keeps the game's identity as its own app, which is what the system uses for the Games app, Game Mode and Game Center [inferred: the `sims1-engine-arm` §5.2.3 precedent reports that Game Mode did not turn on in a window opened from another process; with `openApplication` the game is its own process and bundle].
- The store itself must **not** declare itself a game (it is not a game; Game Mode and the Games app would treat it badly).
- If it is distributed outside the App Store, the store is also signed with Developer ID and notarized, and every `.app` it installs must arrive signed and notarized (or stapled with `stapler`) so that Gatekeeper does not block it after downloading.

### 6.5 Recommended order (from cheapest and safest to most expensive)

1. **Complete Info.plist in every game** (category + `LSSupportsGameMode` + `GCSupportedGameControllers` + `LSMinimumSystemVersion` 26.0), through a common CMake function. Zero money, zero accounts, tested in an afternoon with the HUD. It gives Game Mode in full screen and, if the Games app lists local apps with the game category, the entry in its Library (§1.2, to be tested).
2. **Controller through GameController in macky-core** (`macky/gamepad.hpp`) with DInput8 on top. Zero money. It gives system customization, Home, properly named DualSense/Switch Pro and vibration later on. **Esteban's decision (2026-12-09): on hold until we work on a game that needs it, such as Prince of Persia (`pop-trilogy-mac`).**
3. **Document the Metal Performance HUD** (`MTL_HUD_ENABLED=1`) in `docs/medicion.md` and, if wanted, a developer console menu item. Free.
4. **Developer account + Developer ID + notarization.** USD 99/year. It is what is needed to distribute the games to other people without "Open Anyway", and it is a requirement for everything that follows. Before that: work out which entitlements the locally generated ARM64 module needs (§7.2).
5. **GameSave for saved games in iCloud** only if the current model (`~/Documents/Games` + "Keep Downloaded") causes real problems. It requires step 4 and a provisioning profile.
6. **Game Center: no, for now.** It is not available for Developer ID (§2) and the App Store route does not apply to games that require the user's EA files (§7). If it is ever done, only with MackyGames' own achievements, never copying the original's.

## 7. Licenses and risks

### 7.1 Licenses

- **Apple frameworks** (GameController, GameKit, GameSave, MetalFX): they are linked from the system, not redistributed. Their use is governed by the Apple Developer Program agreement, which is accepted when paying for the account [inferred].
- **SDL2/SDL3:** zlib; we already use it [inferred: SDL's known license].
- **Game Porting Toolkit:** D3DMetal is proprietary and not redistributable, and our rules exclude it (`.claude/rules/directx-metal4.md`). The only part of GPTK we use is Metal Shader Converter.
- **Reference projects:** none was copied for this study.

### 7.2 Technical risks

- **Notarizing with hardened runtime and a module generated on the user's Mac.** Notarization checks what is inside the `.app`; the "Preparing the game…" `.dylib` is born later, signed ad hoc, and is loaded with `disable-library-validation`. Apple allows that entitlement in Developer ID, but a `.dylib` that the user or an attacker replaced in `~/Library/Application Support/MackyGames/<Juego>/` would also be loaded [inferred]. Mitigation already planned in `prepare.hpp`: the `.meta` with the exe and ABI fingerprint; a hash of the `.dylib` itself, verified before `dlopen`, would have to be added.
- **Game Mode is the system's decision:** even with the keys present, macOS decides at run time; with the green button it turns on, in a window it does not [inferred + `sims1-engine-arm` §5.2.3 precedent].
- **The Games app and Game Center change every year** (macOS 26 replaced GameKit challenges with `GKChallengeDefinition` and deprecated `GKChallenge` [SDK: `GKChallenge.h:19-21`]; macOS 27 added `GCControllerHomeButtonSettingsManager`). Whatever does not depend on accounts (category, Game Mode, GameController) ages better.

### 7.3 Risk of Apple rejecting or revoking

- **Developer ID can be revoked** if malware is signed or the agreement is breached; a revocation invalidates every app signed with that certificate [doc: F23, from a search summary: revoking a Developer ID prevents installing the apps signed with it; only Apple revokes it, on request]. Notarization keeps a trail per signing key and Apple can revoke tickets for unauthorized versions [doc: F19]. I did not read the exact grounds in the program agreement [not found].
- **What exposes us most is not technical but intellectual property:** distributing, signed with our identity, a `.app` called "The Sims 2", with EA's icon and texts, puts that risk under Esteban's account. Today the bundle is literally named that (`CFBundleName`/`CFBundleDisplayName` = "The Sims 2" in `sims2-mac/resources/Info.plist`) [code].
- **Game Center through the App Store route**, the only one available (§2), requires App Review: an app that only works with EA files supplied by the user, with EA's name and brand, is a clear candidate for rejection on intellectual-property grounds (Guideline 5.2) [doc: F24, Guidelines 5.2 and 5.2.1].

### 7.4 EA, Valve and Microsoft trademarks

- **Product names:** using "The Sims 2" to say *what it works with* ("for The Sims 2", "compatible with") is the usual descriptive use; using it **as the name of our app** is what goes beyond that use [inferred; this is not legal advice]. Recommendation: give the `.app` a MackyGames name of its own and mention the game in the description, before distributing it signed.
- **The original's achievements in Game Center (the key question):**
  - **Technically** it could be done: the game calls `ISteamUserStats::SetAchievement` (Steam) or EA's API, our bridge intercepts it and reports a `GKAchievement` with the same identifier [inferred: `steam_bridge` already resolves `GetISteamUserStats` in `src/steam_bridge/steamclient_x86.cpp:184`]. The Sims 2 (2004) has no achievements of its own; the Ultimate Collection ones, if they exist, come from Origin/EA App, not from the game [inferred, not verified].
  - **But** it requires: an app in App Store Connect, the Game Center entitlement (not available with Developer ID), a provisioning profile, and the texts and images of each achievement uploaded by us. The names, descriptions and icons of EA's/Valve's achievements are content under their copyright and trademark; uploading them to App Store Connect under Esteban's account is publishing someone else's content [doc: F5 and F25 for who uploads texts and images; F24 for the intellectual-property rule; that it counts as "publishing someone else's content" is inferred, not legal advice].
  - **It also confuses the player:** the achievements would sit in Game Center separately from the Steam/EA ones, not synced.
  - **Verdict:** do not map the original's achievements. If Game Center is ever wanted, let it be with MackyGames' own achievements ("First game on Mac", "Preparation complete") and through a distribution route that allows it.
- **Valve (Steam):** `steam_bridge` talks to the user's `steamclient.dylib`; nothing from Valve is redistributed. Mentioning "Steam" to describe compatibility is descriptive [inferred].
- **Microsoft (Xbox, DirectX, XInput):** they are API and hardware names; using them in technical documentation is descriptive. The name our DInput8 reports to the game ("Controller (XBOX 360 For Windows)") is internal, only the game sees it, and it exists for compatibility [code: `x86_dinput8.cpp:162`].

## 8. What was left unverified

| Question | How to resolve it |
|---|---|
| Does an ad hoc or Developer ID `.app` appear in the Games app Library? What decides it? | With `TheSims2.app` in `/Applications`, open the Games app (ask Esteban for a yes). Test with and without `LSApplicationCategoryType` |
| Does Game Mode turn on with an ad hoc signature and without the category? | Full screen + HUD. Requires opening the game (Esteban's yes) |
| How much extra performance with Game Mode? | `docs/medicion.md`, several runs with and without |
| Which SDL3 driver takes each controller (HIDAPI or MFi)? Does it respect the system customization? | SDL log with a controller connected, or read `SDL_hidapijoystick.c` from SDL3 3.4.20 |
| Do Command-Esc and Command-Shift-5 reach the system with the game in full screen? | Manual test in the `.app` |
| Does one of our `.app`s notarize with hardened runtime and `disable-library-validation`, and does it load the generated module? | Requires a paid account; first test once we have it |
| Does GameSave work in a Developer ID app? | The capabilities table suggests so; there is no doc. Test once we have an account |
| Revocation grounds in the program agreement | Read the current Apple Developer Program License Agreement |
| Do The Sims 2 / NFSU2 have achievements in any edition? | Check the exe and the EA App edition; it does not affect the recommendation |
| Game Porting Toolkit 4 skills | Separate study |
| Exact image and text requirements for achievements in App Store Connect | The page did not load; it only matters if Game Center is ever done |

None of these tests was run: neither any game nor the Games app was opened.

## 9. Sources

Consulted on 2026-12-09. "No date" = the page shows no date.

**Apple (official)**

| Id | Source | Date |
|---|---|---|
| F1 | Apple Newsroom, "Introducing the Apple Games app": https://www.apple.com/newsroom/2025/06/introducing-the-apple-games-app-a-personalized-home-for-games/ | 2025-06-10 |
| F2 | WWDC25 session 215 (Games app): https://developer.apple.com/videos/play/wwdc2025/215/ | 2025 |
| F3 | Apple Developer, Games: https://developer.apple.com/games/ | no date |
| F4 | HIG, Game Center: https://developer.apple.com/design/human-interface-guidelines/game-center | no date |
| F5 | WWDC25 session 214 (GameKit): https://developer.apple.com/videos/play/wwdc2025/214 | 2025 |
| F6 | Supported capabilities (macOS): https://developer.apple.com/help/account/reference/supported-capabilities-macos | no date |
| F7 | `LSSupportsGameMode`: https://developer.apple.com/documentation/bundleresources/information-property-list/lssupportsgamemode | no date |
| F8 | `GCSupportsGameMode`: https://developer.apple.com/documentation/bundleresources/information-property-list/gcsupportsgamemode | no date |
| F9 | Support, "Use Game Mode on Mac": https://support.apple.com/en-us/105118 | 2026-09-14 |
| F10 | Monitoring your Metal app's graphics performance: https://developer.apple.com/documentation/xcode/monitoring-your-metal-apps-graphics-performance | no date |
| F11 | Support, connecting a wireless game controller: https://support.apple.com/en-us/111099 | 2026-09-14 |
| F12 | Games User Guide for Mac, controllers: https://support.apple.com/guide/games/devf8cec167c/mac | no date |
| F13 | `GCSupportedGameControllers`: https://developer.apple.com/documentation/bundleresources/information-property-list/gcsupportedgamecontrollers | no date |
| F14 | Customizing Metal Performance HUD: https://developer.apple.com/documentation/xcode/customizing-metal-performance-hud | no date |
| F15 | Game Porting Toolkit: https://developer.apple.com/games/game-porting-toolkit/ | current |
| F16 | WWDC26 session 357 (Game Porting Toolkit 4): https://developer.apple.com/videos/play/wwdc2026/357/ | 2026 |
| F17 | HIG, Designing for games: https://developer.apple.com/design/human-interface-guidelines/designing-for-games | no date |
| F18 | GameSave: https://developer.apple.com/documentation/gamesave | no date |
| F19 | Notarizing macOS software before distribution: https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution | no date |
| F20 | TN3125, Inside code signing: provisioning profiles: https://developer.apple.com/documentation/technotes/tn3125-inside-code-signing-provisioning-profiles | no date |
| F21 | Apple Developer Program: https://developer.apple.com/programs/ | no date |
| F22 | Create Developer ID certificates: https://developer.apple.com/help/account/certificates/create-developer-id-certificates | no date |
| F23 | Revoking privileges: https://developer.apple.com/help/account/reference/revoking-privileges (partly from a search summary) | no date |
| F24 | App Review Guidelines (2.5.3, 5.2, 5.2.1): https://developer.apple.com/app-store/review/guidelines/ | current |
| F25 | App Store Connect, Game Center properties: https://developer.apple.com/help/app-store-connect/reference/game-center/game-center-properties | no date |
| F26 | Entitlement `com.apple.developer.game-center`: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.developer.game-center | no date |
| F27 | Games User Guide for Mac, settings: https://support.apple.com/guide/games/devb95767049/mac | no date |
| F28 | `GKGameActivity`: https://developer.apple.com/documentation/gamekit/gkgameactivity | no date |
| F29 | Support, record the Mac screen: https://support.apple.com/102618 (search summary only) | no date |

**Secondary (unofficial)**

| Id | Source |
|---|---|
| S1 | MacStories, macOS 26 Tahoe review, p. 5: https://www.macstories.net/stories/macos-26-tahoe-the-macstories-review/5 |
| S2 | MacRumors forum on Steam games in the Games app: https://forums.macrumors.com/threads/is-there-any-way-to-force-steam-games-into-the-games-app.2469109 |

**Local (SDK, Xcode and system on this machine)**

- `MacOSX27.2.sdk/System/Library/Frameworks/GameKit.framework/Headers/` (`GKAccessPoint.h`, `GKGameActivity.h`, `GKChallenge.h`, `GKChallengeDefinition.h`, `GKAchievement.h`, `GKNotificationBanner.h`, `GKLocalPlayer.h`, `GKReleaseState.h`).
- `MacOSX27.2.sdk/System/Library/Frameworks/GameController.framework/Headers/` (`GCController.h`, `GCXboxGamepad.h`, `GCDualSenseGamepad.h`, `GCProductCategories.h`, `GCControllerHomeButtonSettingsManager.h`).
- `MacOSX27.2.sdk/System/Library/Frameworks/GameSave.framework/Versions/A/Headers/GSSyncedDirectory.h`.
- `Xcode.app/Contents/SharedFrameworks/DVTPortal.framework/Versions/A/Resources/DVTPortalCachedPortalCapabilities.json` (portal cache, Oct 19, 2026).
- `Xcode.app/.../SWBCore.framework/Versions/A/Resources/CoreBuildSystem.xcspec` (lines 3891-3910 game categories, 4729-4733 `GCSupportsGameMode`).
- macOS 27.3 dyld cache (`/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/`), string search.
- `/opt/homebrew/Cellar/sdl3/3.4.20`, `sdl2-compat/2.32.74` (`otool -L`, `SDL_hints.h`).
