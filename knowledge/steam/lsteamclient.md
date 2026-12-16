---
summary: How Proton's lsteamclient (and NotProton's macOS port) stands in for steamclient.dll and forwards Windows Steam API calls to the native steamclient library - exports, versioned interface wrapping, libclang thunk generation, Win/native ABI and struct packing, callback and call-result conversion, calls back into game code, Steam Input (including NotProton's multi-controller patch), overlay, ARM64EC reserved registers in the ARM64 ntdll detour, licenses
tier: advisory
last_verified: 2026-12-15
review_by: 2027-06-15
sources:
  - publisher: Valve (Proton lsteamclient/steamclient_main.c)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c
  - publisher: Valve (Proton lsteamclient/unixlib.cpp)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp
  - publisher: Valve (Proton lsteamclient/gen_wrapper.py)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/gen_wrapper.py
  - publisher: Valve (Proton lsteamclient/lsteamclient.spec)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/lsteamclient.spec
  - publisher: Valve (Proton lsteamclient/unix_steam_input_manual.cpp)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unix_steam_input_manual.cpp
  - publisher: Valve (Proton lsteamclient/winISteamUser.c, generated)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/winISteamUser.c
  - publisher: Valve (Steamworks SDK 165 steamclientpublic.h, in Proton)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamworks_sdk_165/steamclientpublic.h
  - publisher: Valve (Proton lsteamclient/LICENSE)
    url: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/LICENSE
  - publisher: NotProton (README.md)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/README.md
  - publisher: NotProton (NOTICE)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/NOTICE
  - publisher: NotProton (lsteamclient/fetch.sh)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/lsteamclient/fetch.sh
  - publisher: NotProton (lsteamclient/unixlib.cpp)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/lsteamclient/unixlib.cpp
  - publisher: NotProton (lsteamclient/steamclient_main.c)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/lsteamclient/steamclient_main.c
  - publisher: NotProton (ntdll-patch/detour.c)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/ntdll-patch/detour.c
  - publisher: NotProton (overlay-shim/overlay_shim.m)
    url: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/overlay-shim/overlay_shim.m
  - publisher: NotProton (ntdll-patch/build64.sh)
    url: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/ntdll-patch/build64.sh
  - publisher: NotProton (commit 4c1f277, ARM64 Steam bridge crash fix)
    url: https://github.com/NotProtonNot/NotProton/commit/4c1f2770c05313c70ab22e234d9523318b683d6f
  - publisher: NotProton (dylib/hooks/hook_inputgen.c)
    url: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/dylib/hooks/hook_inputgen.c
  - publisher: NotProton (commit 51482d1, merged in 27c954c, multi-controller Steam Input fix)
    url: https://github.com/NotProtonNot/NotProton/commit/51482d12d6a8e96c325165eb5bba408209a55b1e
---

# lsteamclient in Proton and NotProton

> Facts only. What macky-core should do with them is in `docs/steam-referentes.md`.
> Read at Proton `e78e123` (branch proton_11.0) and NotProton `135d9ba`; the December 2026
> NotProton fixes were read at `4c1f277` (2026-12-15).

## Boundary: steamclient, not steam_api
<!-- tags: topic=api-design,binary-translation; platform=windows,macos; concern=compatibility; keywords=steamclient.dll, steamclient64.dll, steam_api.dll, CreateInterface, Steam_BGetCallback, exports, frontera, exportaciones, cliente de steam -->
- lsteamclient replaces `steamclient.dll`, not `steam_api.dll`; the game's own `steam_api.dll` runs unchanged and calls into it. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/lsteamclient.spec]
- Its real exports are `CreateInterface`, `Steam_BGetCallback`, `Steam_FreeLastCallback`, `Steam_GetAPICallResult`, `Steam_ReleaseThreadLocalMemory`, `Steam_IsKnownInterface` and `Steam_NotifyMissingInterface`; `Breakpad_*` are no-ops and the rest (old logon calls, `hid_*`, overlay renderer entry points) are stubs. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/lsteamclient.spec]
- The Windows half calls the native half through one parameter struct per method plus a function number, with a separate `wow64_*` family that carries 32-bit pointers for 32-bit games on a 64-bit host. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/winISteamUser.c]
- Each Windows-side export loads the native client first and syncs `SteamAppId` and `IgnoreChildProcesses` from the Windows environment into the native one. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- On macOS the native client is `$STEAM_COMPAT_CLIENT_INSTALL_PATH/steamclient.dylib`, falling back to the dyld search path for old clients. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- Proton requires all seven native exports; NotProton makes `Steam_IsKnownInterface` and `Steam_NotifyMissingInterface` optional, treating every interface as known and skipping the notification when missing. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/lsteamclient/unixlib.cpp]
- NotProton patches CrossOver's ntdll so that when Valve's real `steamclient64.dll` loads, every export that `lsteamclient.dll` also exports is overwritten with an absolute jump to it, and its entry point returns 1. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/ntdll-patch/detour.c]
- NotProton builds its lsteamclient by downloading Proton at a pinned commit, checking a SHA-256 of the extracted files, and overlaying three of its own files. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/lsteamclient/fetch.sh]

## Versioned interfaces
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility; keywords=interface version, SteamUser023, SteamClient021, w_iface, vtable, alias, versión de interfaz, envoltorio -->
- `CreateInterface` and every method that returns an interface wrap the native pointer in a Windows object holding a generated vtable and the native pointer, chosen by the exact version string the game asked for. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- Wrappers are cached by (native pointer, version name), so asking twice returns the same Windows object. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- An unknown version string logs an error and returns NULL; no substitute interface is made up. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- Undocumented binary-compatible versions are mapped by a hand-written alias table (e.g. `SteamUtils003` to `SteamUtils004`, `SteamApps001` to `STEAMAPPS_INTERFACE_VERSION001`). [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/gen_wrapper.py]
- Because Mafia II expects the `SteamClient0xx` pointer inside `steamclient.dll`, Proton carves those objects (and some vtables) out of the real 32-bit `steamclient.dll` `.data` section; NotProton also looks for `steamclient64.dll`. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- Interface objects handed to the game carry MSVC RTTI on 64-bit builds. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]

## Thunk generation
<!-- tags: topic=binary-translation,api-design; platform=windows,macos; concern=compatibility; keywords=gen_wrapper.py, libclang, code generation, Steamworks SDK versions, thunks, generador, generación de código, envoltorios -->
- `gen_wrapper.py` parses every Steamworks SDK header set from 0.99u to 1.65 with libclang, once per ABI: `w32` and `w64` with `-D_WIN32 -fms-extensions -mms-bitfields`, `u32` and `u64` with `-DGNUC`. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/gen_wrapper.py]
- It compares each struct's layout across the four ABIs and emits a converter only where they differ; structs confirmed equivalent by hand (e.g. `CSteamID`, `CGameID`) are exempt. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/gen_wrapper.py]
- Things too complex to generate are listed by name and written by hand: some structs, `CallbackMsg_t` and HTML callbacks for WoW64, function-pointer types, the `nNativeKeyCode` parameter, and methods selected per version and side. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/gen_wrapper.py]
- Paths are converted DOS to Unix (and back) in a declared list of about 25 methods and HTML callback structs, such as `GetAppInstallDir`, `GetUserDataFolder`, `SetInputActionManifestFilePath` and `ActivateGameOverlayToWebPage`. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/gen_wrapper.py]
- The generator outputs per-interface Windows thunks and vtables, per-version native callers, per-ABI struct definitions with explicit `#pragma pack`, and the callback conversion table. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/gen_wrapper.py]

## ABI and struct packing
<!-- tags: topic=binary-translation; platform=windows,macos; concern=compatibility; keywords=pragma pack, VALVE_CALLBACK_PACK_SMALL, thiscall, hidden return pointer, CSteamID, 32-bit pointers, empaquetado, alineación, convención de llamada -->
- Steam callback structs use `pack(4)` on Linux, macOS and FreeBSD (`VALVE_CALLBACK_PACK_SMALL`) and `pack(8)` on Windows, so 64-bit fields move and sizes differ. [Valve SDK: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamworks_sdk_165/steamclientpublic.h]
- Example from the generated table: `MicroTxnAuthorizationResponse_t` (id 152, SDK 1.23+) is 24 bytes on Win64 and 16 on 64-bit Unix. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- 32-bit games call interface methods with `__thiscall` (`this` in ECX), which Proton adapts with per-method thiscall wrappers. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- Methods returning `CSteamID` take a hidden return pointer on the Windows side (`CSteamID *GetSteamID(this, CSteamID *_ret)`) while the native side returns by value. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/winISteamUser.c]
- When a native pointer returned to a 32-bit game does not fit in 32 bits, the data is copied to a low-address buffer and cached by the native pointer. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- `ISteamHTMLSurface` key events translate Windows virtual keys to X11 keysyms; NotProton passes them through unchanged on macOS because there is no X11. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/lsteamclient/unix_steam_input_manual.cpp]

## Callbacks and call results
<!-- tags: topic=api-design,binary-translation; platform=windows,macos; concern=compatibility; keywords=Steam_BGetCallback, Steam_GetAPICallResult, SteamAPICallCompleted_t, 703, RunCallbacks, callback table, retrollamadas, resultados asíncronos, bombeo -->
- `Steam_BGetCallback` fetches the native message, looks up the Windows size by callback id and native size, allocates the buffer on the Windows heap and converts the payload into it; `Steam_FreeLastCallback` frees that buffer, then the native one. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- For `SteamAPICallCompleted_t` (703) it also rewrites `m_cubParam` to the Windows size of the completed result. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- `Steam_GetAPICallResult` maps the size the game asks for to the matching native size, calls the client with a native buffer and converts the result back. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- The conversion table rows are `{id, sdk version, windows length, native length, converter}` and the row is picked by length, because one id has different layouts across SDK versions. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- Calls the native client would make into game code (warning hook, socket debug output, Steam Input action events, server-browser responses) are queued and run on the Windows side before and after each `Steam_BGetCallback`. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- `Set_SteamAPI_CCheckCallbackRegisteredInProcess` is answered with a native function that always returns 1, and `Set_SteamAPI_CPostAPIResultInProcess` is ignored; both are marked FIXME. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unixlib.cpp]
- `SteamAPI_RunCallbacks` is not in lsteamclient; the game's own `steam_api.dll` implements it on top of `Steam_BGetCallback`. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/lsteamclient.spec]

## Steam Input and overlay
<!-- tags: topic=api-design,interaction; platform=windows,macos; concern=compatibility; keywords=ISteamInput, ISteamController, glyphs, EnableActionEventCallbacks, GameOverlayActivated_t, gameoverlayrenderer.dylib, STEAM_DYLD_INSERT_LIBRARIES, Metal 4, mando, glifos, overlay de steam -->
- `ISteamInput` and `ISteamController` go through the generated wrappers; only glyph-path methods (converted to DOS paths and cached by origin, size and flags) and `EnableActionEventCallbacks` (via the queue) are hand-written. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/unix_steam_input_manual.cpp]
- On `GameOverlayActivated_t` (id 0x14b) Proton signals the `__wine_steamclient_GameOverlayActivated` event, releases Shift and Tab with synthetic key-ups, and drops deactivations that had no matching activation. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/steamclient_main.c]
- On macOS, Steam passes `gameoverlayrenderer.dylib` in `STEAM_DYLD_INSERT_LIBRARIES`; because the hardened FEX Wine loader drops `DYLD_INSERT_LIBRARIES`, NotProton's lsteamclient `dlopen`s that list itself. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/lsteamclient/unixlib.cpp]
- NotProton's overlay shim notes that Valve's macOS overlay hooks only the Metal 3 present path, so it bridges Metal 4 presents to a Metal 3 present for the overlay to see the frame. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/overlay-shim/overlay_shim.m]
- With several controllers, Steam Input's virtual Xbox pads (GamePad-N) cleared each other's input: when input arrives from a controller other than the last one used, the native `steamclient.dylib` runs a loop that clears every controller's report. [NotProton: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/dylib/hooks/hook_inputgen.c#L1] [NotProton: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/dylib/hooks/hook_inputgen.c#L97]
- NotProton's fix finds the `CInputGenerator` vtable through RTTI in `steamclient.dylib`, matches the owner check in each setter by ARM64 instruction patterns, and rewrites its `b.eq` to `cbnz` so switching controllers no longer clears the table. [NotProton: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/dylib/hooks/hook_inputgen.c#L277] [NotProton: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/dylib/hooks/hook_inputgen.c#L367-L369]
- The patch refuses itself, leaving the pads as Steam makes them, when the vtable is missing or the setters disagree on where the owner, the reports or a pad's slot are; the app can switch it off with an `inputgen-off` marker file. [NotProton: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/dylib/hooks/hook_inputgen.c#L290] [NotProton: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/dylib/core/loader.c#L183]

## ARM64EC reserved registers in the ARM64 detour
<!-- tags: topic=binary-translation; platform=macos,windows; concern=compatibility,quality; keywords=ARM64EC, x13, x14, x23, x24, x28, x18, ffixed, reserved registers, FEX, aarch64 ntdll, detour, llvm-objdump, registros reservados -->
- On CrossOver's aarch64 ntdll (FEX, ARM64EC), x64 code called from NotProton's ARM64 detour clobbers registers ARM64EC reserves, which crashed some games at start-up; the fix builds the detour C code with `-ffixed-x13 -ffixed-x14 -ffixed-x23 -ffixed-x24 -ffixed-x28` (plus `-ffixed-x18`). [NotProton: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/ntdll-patch/build64.sh#L29-L32] [NotProton: https://github.com/NotProtonNot/NotProton/commit/4c1f2770c05313c70ab22e234d9523318b683d6f]
- The build then disassembles the objects with `llvm-objdump` and fails if `detour64_c.o` touches x13, x14, x23, x24 or x28, or the hand-written `shim64.o` touches x23, x24 or x28. [NotProton: https://github.com/NotProtonNot/NotProton/blob/4c1f2770c05313c70ab22e234d9523318b683d6f/ntdll-patch/build64.sh#L37-L46]
- Rebuilt detours change the payload hashes, so the per-runner hash pins in `build-ntdll.sh`, `resolve.py` and the app's patcher moved in the same commit. [NotProton: https://github.com/NotProtonNot/NotProton/commit/4c1f2770c05313c70ab22e234d9523318b683d6f]

## Licenses
<!-- tags: topic=development-process; platform=any; concern=licensing; keywords=Steamworks SDK License, GPLv3, BSD-3-Clause, lsteamclient license, licencias, derechos -->
- Proton's `lsteamclient/` is under the Steamworks SDK License, which grants use of the SDK source only to develop software using Steamworks and reserves all other rights. [Proton: https://github.com/ValveSoftware/Proton/blob/e78e12322b45bb31e95420a98d41e9aa13c2c07f/lsteamclient/LICENSE]
- NotProton is GPLv3 overall; its lsteamclient keeps the Steamworks SDK License and its steam-shim keeps Valve's BSD-3-Clause. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/NOTICE]
- NotProton does not support Valve Anti-Cheat: VAC titles start in insecure mode without matchmaking. [NotProton: https://github.com/NotProtonNot/NotProton/blob/135d9babd6b67f32403e1677f11c28accb04f742/README.md]
