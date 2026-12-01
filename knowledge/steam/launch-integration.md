---
summary: How Proton's steam_helper and NotProton's steam-shim and launcher connect a Windows game to the Steam client - SteamAppId and SteamGameId, registry keys steam_api reads, steam.exe forwarding and app restart, libraryfolders.vdf, SteamStub DRM handshake, anti-cheat runtimes
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: Valve (Proton steam_helper/steam.c)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/steam_helper/steam.c
  - publisher: Valve (Proton proton launcher script)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/proton
  - publisher: Valve (Proton lsteamclient/unixlib.cpp)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp
  - publisher: NotProton (steam-shim/steam.cpp)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/steam-shim/steam.cpp
  - publisher: NotProton (dylib/feats/compat_run.sh)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/dylib/feats/compat_run.sh
---

# Launching a Windows game against the Steam client

> Facts only. What macky-core should do with them is in `docs/steam-referentes.md`.
> Read at Proton `e78e123` (branch proton_11.0) and NotProton `135d9ba`.

## Environment variables
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility; keywords=SteamAppId, SteamGameId, STEAM_COMPAT_CLIENT_INSTALL_PATH, STEAM_COMPAT_APP_ID, AppError_16, variables de entorno, id de la app -->
- `steam_helper` treats a process as the game only when `SteamGameId` is set, and runs the Steam setup (events, registry, files) only then. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/steam_helper/steam.c]
- lsteamclient copies the Windows-side `SteamAppId` into the native environment, or unsets it there, before loading the native client. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- NotProton derives the app id from `STEAM_COMPAT_APP_ID`, then `SteamAppId`, then the compat-data folder name, and exports `SteamAppId`/`SteamGameId` only for the real game launch. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/dylib/feats/compat_run.sh]
- If `SteamAppId` or `SteamGameId` is set in a helper process, `SteamAPI_Init` registers the helper as the running game and the real launch then fails with `AppError_16`. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/dylib/feats/compat_run.sh]
- For non-Steam shortcuts NotProton unsets `SteamAppId`, because some games treat a shortcut's id as a Steam app id and fail the ownership check. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/dylib/feats/compat_run.sh]

## Registry and files the Windows Steam API expects
<!-- tags: topic=api-design; platform=windows; concern=compatibility; keywords=ActiveProcess, SteamClientDll64, SteamPath, InstallPath, libraryfolders.vdf, ValvePlatformMutex, registro de windows, claves de registro -->
- `steam_helper` writes the game's pid to `HKCU\Software\Valve\Steam\ActiveProcess\pid` and sets `SteamPath` to `C:\Program Files (x86)\Steam` in the environment. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/steam_helper/steam.c]
- steam-shim also writes `ActiveProcess\SteamClientDll64` and `SteamClientDll` (paths to `steamclient64.dll`/`steamclient.dll` under that folder), `Universe=Public`, and `SteamPath`. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/steam-shim/steam.cpp]
- steam-shim writes `InstallPath` under `HKLM\Software\Valve\Steam` and `Wow6432Node`, plus `SteamExe`, because Ubisoft Connect needs them to see Steam. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/steam-shim/steam.cpp]
- With the client connected, lsteamclient writes the UI language and `Apps\<appid>\{Installed=1, Running=1, Updating=0}` under `HKCU\Software\Valve\Steam`. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- The same step maps the game language to `LC_CTYPE`/`LC_MESSAGES` and carries per-AppID locale exceptions (Guild Wars 2, Granado Espada, Worms Armageddon). [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- `steam_helper` creates the events `Steam3Master_SharedMemLock` and `Global\Valve_SteamIPC_Class` (for the 2K launcher), a hidden `vguiPopupWindow` named "Steam", and sets `ValvePlatformMutex` to the executable path. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/steam_helper/steam.c]
- It writes `steamapps\libraryfolders.vdf` from `STEAM_COMPAT_CLIENT_INSTALL_PATH` and `STEAM_COMPAT_LIBRARY_PATHS`. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/steam_helper/steam.c]
- The Proton launcher copies Valve's `steamclient.dll`, `steamclient64.dll`, overlay DLLs and `SteamService.exe` (as `steam.exe`) from the client's `legacycompat` folder into the prefix. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/proton]

## steam.exe and app restart
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility; keywords=steam.exe, steam:// url, rungameid, RestartAppIfNecessary, PROTON_STEAM_EXE_RESTART_APP, relanzar, reinicio -->
- The fake `steam.exe` forwards `steam://` URLs and `-` options to the native client; NotProton forwards only `steam://` links and drops other options. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/steam_helper/steam.c]
- When the URL is `steam://launch/<SteamGameId>` or `steam://rungameid/<SteamGameId>` for the running game, it signals `PROTON_STEAM_EXE_RESTART_APP` instead, and the helper relaunches the game once the previous one has exited. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/steam_helper/steam.c]
- lsteamclient's registry step connects through `SteamClient017` `CreateSteamPipe` and `ConnectToGlobalUser`; if either fails it logs an error and skips the registry setup. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]

## SteamStub DRM and anti-cheat
<!-- tags: topic=api-design,reverse-engineering; platform=windows; concern=compatibility,security; keywords=SteamStub, STEAM_DIPC_CONSUME, SREAM_DIPC_PRODUCE, STEAM_START_ACK_EVENT, VAC, BattlEye, EasyAntiCheat, drm de steam, antitrampas -->
- For the SteamStub handshake the helper creates semaphores `STEAM_DIPC_CONSUME` and `SREAM_DIPC_PRODUCE` (misspelling as in the original), and on each consume signals the `STEAM_START_ACK_EVENT*` event it finds in the session object directory. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/steam_helper/steam.c]
- steam-shim keeps the same SteamStub handshake. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/steam-shim/steam.cpp]
- If the BattlEye (1161040) or EasyAntiCheat (1826330) runtime apps are installed, lsteamclient exports their paths as `PROTON_BATTLEYE_RUNTIME` and `PROTON_EAC_RUNTIME`. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
