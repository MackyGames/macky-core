# Template: analysis of the original

Copy this file to `<juego>-mac/docs/analisis.md` and fill it in **before writing code or choosing a stack**. Every data point carries its evidence: the command that showed it, the `0x…` address, the file or the screenshot. If something could not be found out, write "unconfirmed" and why. Do not fill it in with a guess.

The analysis is read-only over the user's copy. Nothing extracted goes into the repo.

---

## 1. Identity

| Field | Value | Evidence |
|---|---|---|
| Game and edition | | |
| Store and version (Steam AppID / build, GOG, disc) | | |
| Main executable(s) | | |
| Architecture (x86 / x64) | | |
| Engine | | |

## 2. CPU (for static recompilation)

This decides whether the game goes static or needs hybrid ([CPU strategy](../PLAN.md#-estrategia-de-cpu)).

| Field | Value | Evidence |
|---|---|---|
| Architecture and instruction set (x87, SSE, AVX, …) | | |
| Tables that help discover the code (`.pdata`, relocations, exports, vtables) | | |
| Hard indirect jumps (jump tables, computed function pointers) | | |
| Code generated at run time (own JIT, compiled scripts) | | |
| Executable protection or packing (packers, DRM, anti-cheat) | | |
| Threads and shared memory (how many threads, what they share: decides whether TSO barriers are needed) | | |
| Result of the first static test: % of code discovered | | |
| Chosen path (static / hybrid) and why | | |

## 3. Imported DLLs

One row per DLL, including the ones the game ships. System DLLs say what must be translated; the game's own say what comes with the game.

| DLL | Whose (Windows, game, third party) | What for | Functions or interfaces it uses |
|---|---|---|---|
| | | | |

## 4. Graphics

| Field | Value | Evidence |
|---|---|---|
| API (DirectDraw, D3D8, D3D9, D3D11, D3D12, OpenGL, Vulkan) | | |
| Shader format and version (DXBC, DXIL, D3D9 bytecode) | | |
| Where the shaders are and how many | | |
| Resolutions and window modes | | |

## 5. Audio, input and video

| Field | Value | Evidence |
|---|---|---|
| Audio (DirectSound, XAudio2, Wwise, FMOD, …) | | |
| Input (DirectInput, XInput, Raw Input, …) | | |
| Video (Bink, AVI, …) | | |

## 6. Platform and account

| Field | Value | Evidence |
|---|---|---|
| Steam (`steam_api*.dll`, functions it uses) | | |
| Microsoft / Xbox account (WebView2, XAL, GDK, …) | | |
| Anti-cheat or DRM | | |
| Network and multiplayer | | |

## 7. Data and paths

| Field | Value | Evidence |
|---|---|---|
| Own file formats | | |
| Where it stores saves | | |
| Where it stores configuration (files, Registry) | | |

## 8. Dependencies and owner (step 4 of *New game*)

Every dependency above ends up here with its owner. The analysis is not complete while any row lacks an owner or a decision.

| Dependency | Owner (`macky-core`, `steam-bridge`, `xbox-bridge`, this repo, open) | Status (exists, added to the PLAN, open) |
|---|---|---|
| | | |

## 9. Risks

What can block the port: anti-cheat, mandatory online services, an API with no known translation.
