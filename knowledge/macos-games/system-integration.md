---
summary: macOS game system integration for apps outside the App Store: Game Center capability not offered to Developer ID, GameKit 26 APIs (activities, developer challenges, access point), Games app library and what it needs, Game Mode keys (LSSupportsGameMode vs iOS-only GCSupportsGameMode), GameController (customization, Home button), GameSave iCloud directory, Metal Performance HUD, notarization and provisioning profiles
tier: advisory
last_verified: 2026-12-09
review_by: 2027-06-09
sources:
  - publisher: Apple Developer (Supported capabilities, macOS)
    url: https://developer.apple.com/help/account/reference/supported-capabilities-macos
  - publisher: Apple Developer (LSSupportsGameMode)
    url: https://developer.apple.com/documentation/bundleresources/information-property-list/lssupportsgamemode
  - publisher: Apple Developer (GCSupportsGameMode)
    url: https://developer.apple.com/documentation/bundleresources/information-property-list/gcsupportsgamemode
  - publisher: Apple Support (Use Game Mode on Mac)
    url: https://support.apple.com/en-us/105118
  - publisher: Apple WWDC25 session 214 (GameKit)
    url: https://developer.apple.com/videos/play/wwdc2025/214
  - publisher: Apple WWDC25 session 215 (Games app)
    url: https://developer.apple.com/videos/play/wwdc2025/215/
  - publisher: Apple Developer (GameSave)
    url: https://developer.apple.com/documentation/gamesave
  - publisher: Apple Developer (Monitoring your Metal app's graphics performance)
    url: https://developer.apple.com/documentation/xcode/monitoring-your-metal-apps-graphics-performance
  - publisher: Apple Developer (TN3125 provisioning profiles)
    url: https://developer.apple.com/documentation/technotes/tn3125-inside-code-signing-provisioning-profiles
  - publisher: Apple Developer (Notarizing macOS software)
    url: https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution
  - publisher: Apple Developer (Game Porting Toolkit)
    url: https://developer.apple.com/games/game-porting-toolkit/
  - publisher: Apple App Review Guidelines
    url: https://developer.apple.com/app-store/review/guidelines/
  - publisher: Apple Xcode 27.2 (DVTPortalCachedPortalCapabilities.json)
    url: file:///Applications/Xcode.app/Contents/SharedFrameworks/DVTPortal.framework/Versions/A/Resources/DVTPortalCachedPortalCapabilities.json
  - publisher: Apple macOS 27.2 SDK (GameKit headers)
    url: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameKit.framework/Headers/
  - publisher: Apple macOS 27.2 SDK (GameController headers)
    url: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameController.framework/Headers/
  - publisher: Apple macOS 27.2 SDK (GameSave headers)
    url: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameSave.framework/Versions/A/Headers/GSSyncedDirectory.h
---

# Integrating a Mac game with the macOS game system

> Facts only. What MackyGames decides from them is in `docs/juegos-mac-estudio.md`.

## Game Center capability and distribution
<!-- tags: topic=development-process; platform=macos; concern=compatibility,licensing; keywords=Game Center, GameKit, Developer ID, provisioning profile, com.apple.developer.game-center, capability, entitlement, distribución fuera de la App Store, logros -->
- The macOS supported-capabilities table checks Game Center for the Apple Developer Program column only; the Developer ID and free Apple Developer columns are blank. [Apple Developer: https://developer.apple.com/help/account/reference/supported-capabilities-macos]
- The same table offers iCloud (CloudKit, iCloud Documents, key-value storage) and hardened runtime to Developer ID apps. [Apple Developer: https://developer.apple.com/help/account/reference/supported-capabilities-macos]
- Xcode 27.2's cached portal capabilities list Game Center distribution types as ad hoc, development and App Store Connect, with no Developer ID; iCloud includes Developer ID with a "MAC Direct Distribution" container environment. [Apple Xcode 27.2: file:///Applications/Xcode.app/Contents/SharedFrameworks/DVTPortal.framework/Versions/A/Resources/DVTPortalCachedPortalCapabilities.json]
- Restricted entitlements must be authorized by a provisioning profile embedded at `Contents/embedded.provisionprofile`; macOS has Developer ID profiles, but some entitlements are not supported there, and hardened runtime needs no profile. [Apple Developer: https://developer.apple.com/documentation/technotes/tn3125-inside-code-signing-provisioning-profiles]
- Game Center setup is adding the entitlement and initializing GameKit; achievements, leaderboards and challenges are configured in App Store Connect, its API, or an Xcode 26 `.gamekit` bundle that syncs with App Store Connect and supports local testing. [Apple WWDC25 214: https://developer.apple.com/videos/play/wwdc2025/214]
- Achievements need localized names, descriptions and images per language, supplied by the developer. [Apple WWDC25 214: https://developer.apple.com/videos/play/wwdc2025/214]
- App Review Guideline 5.2 asks for content you created or have licensed, and 5.2.1 forbids using others' trademarks or copyrighted works without permission. [Apple App Review Guidelines: https://developer.apple.com/app-store/review/guidelines/]

## GameKit APIs in the macOS 26/27 SDK
<!-- tags: topic=development-process; platform=macos; concern=compatibility; keywords=GKGameActivity, GKChallengeDefinition, GKAccessPoint, GKAchievement, showsCompletionBanner, GKNotificationBanner, GKReleaseState, party code -->
- `GKGameActivity` (macOS 26) models a play session with start, pause, resume and end, party codes and URLs, and the achievements and leaderboard scores reported during it. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameKit.framework/Headers/GKGameActivity.h]
- `GKChallenge` is deprecated in macOS 26 and replaced by developer-defined challenges (`GKChallengeDefinition`), each built on a leaderboard. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameKit.framework/Headers/GKChallengeDefinition.h]
- `GKAccessPoint` can open Game Center at an achievement, leaderboard or player (macOS 15) and for Play Together (macOS 26); `showHighlights` is deprecated in 26. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameKit.framework/Headers/GKAccessPoint.h]
- The system achievement banner is `GKAchievement.showsCompletionBanner`; `GKNotificationBanner` is deprecated since macOS 14 in favour of local notifications or custom UI. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameKit.framework/Headers/GKNotificationBanner.h]
- `GKReleaseState` (macOS 15.4) describes achievements and leaderboards as App Store Connect resources, released or pre-released. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameKit.framework/Headers/GKReleaseState.h]

## Games app
<!-- tags: topic=development-process; platform=macos; concern=compatibility; keywords=Games app, app Juegos, Games.app, Library, Biblioteca, Play Together, LSApplicationCategoryType -->
- The Games app has Home, Play Together, Library and Search; the Library lists installed games and can be filtered by controller support, which comes from the Game Controller capability. [Apple WWDC25 215: https://developer.apple.com/videos/play/wwdc2025/215/]
- A game appears in the Games app by setting its primary category to Games in App Store Connect, which also supplies its name, subtitle and age rating; Apple documents no route for games distributed outside the App Store. [Apple WWDC25 215: https://developer.apple.com/videos/play/wwdc2025/215/]
- Play Together, friends' activity and challenges come from Game Center friends and leaderboards. [Apple WWDC25 215: https://developer.apple.com/videos/play/wwdc2025/215/]

## Game Mode
<!-- tags: topic=development-process; platform=macos; concern=performance; keywords=Game Mode, Modo Juego, LSSupportsGameMode, GCSupportsGameMode, pantalla completa, Bluetooth, Command-Esc, Game Overlay -->
- `LSSupportsGameMode` is a Boolean for macOS 26.0+: true makes Game Mode available, false turns it off; without the key Game Mode might not turn on. [Apple Developer: https://developer.apple.com/documentation/bundleresources/information-property-list/lssupportsgamemode]
- `GCSupportsGameMode` is an iOS/iPadOS 18.0 key, deprecated at 18.6, with no macOS entry. [Apple Developer: https://developer.apple.com/documentation/bundleresources/information-property-list/gcsupportsgamemode]
- Game Mode turns on when a game enters full screen and off when it quits; it gives the game top CPU and GPU priority and doubles the Bluetooth sampling rate for controllers and AirPods, on Apple silicon with macOS 14 or later. [Apple Support: https://support.apple.com/en-us/105118]
- On macOS 26 the player toggles Game Mode from the menu-bar game icon or with Command-Esc, which opens the Game Overlay. [Apple Support: https://support.apple.com/en-us/105118]
- The Metal Performance HUD shows whether Game Mode is active; it is enabled with `MTL_HUD_ENABLED=1`. [Apple Developer: https://developer.apple.com/documentation/xcode/monitoring-your-metal-apps-graphics-performance]

## Game controllers
<!-- tags: topic=interaction; platform=macos; concern=compatibility,usability; keywords=GameController, GCController, DualSense, Xbox, Switch Pro, GCControllerUserCustomizationsDidChangeNotification, Home button, Controles de juego -->
- When the user remaps a controller in System Settings, GameController posts `GCControllerUserCustomizationsDidChangeNotification` (macOS 13) and delivers the remapped inputs. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameController.framework/Headers/GCController.h]
- `GCControllerHomeButtonSettingsManager` (macOS 27) reads what the system does with the controller Home button and lets the app state an in-app action. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameController.framework/Headers/GCControllerHomeButtonSettingsManager.h]
- Since macOS 11.3 an app gets no controller input while in the background unless it sets `GCController.shouldMonitorBackgroundEvents`. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameController.framework/Headers/GCController.h]

## Saves in iCloud with GameSave
<!-- tags: topic=development-process; platform=macos; concern=compatibility,preservation; keywords=GameSave, GSSyncedDirectory, iCloud Documents, icloud-container-identifiers, conflictos, partidas -->
- GameSave (macOS 26) keeps game saves in iCloud Drive with conflict handling and offline play, falls back to local saving when iCloud Drive is off, and requires the iCloud capability with iCloud Documents and a container. [Apple Developer: https://developer.apple.com/documentation/gamesave]
- `GSSyncedDirectory` opens the container named in `com.apple.developer.icloud-container-identifiers`; `finishSyncing:completionHandler:` shows progress in the game's window and a system UI to pick a version on conflict. [Apple macOS 27.2 SDK: file:///Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/GameSave.framework/Versions/A/Headers/GSSyncedDirectory.h]

## Notarization and Game Porting Toolkit
<!-- tags: topic=development-process; platform=macos; concern=security,compatibility; keywords=notarization, notarización, Developer ID, Gatekeeper, revocation, Game Porting Toolkit 4, GPTK -->
- Notarization is an automated scan for malicious content and signing problems, not App Review; Apple keeps an audit trail per signing key and can revoke tickets. [Apple Developer: https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution]
- The current toolkit is Game Porting Toolkit 4: agent skills, the Windows evaluation environment, Metal Shader Converter, metal-cpp and samples. [Apple Developer: https://developer.apple.com/games/game-porting-toolkit/]
