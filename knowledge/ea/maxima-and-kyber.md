---
summary: How Maxima (EA launcher replacement) and Kyber (Battlefront II launcher built on it) talk to EA: login, OOA licence and .dlf file, machine hash, launch environment, LSX, library and downloads, platform limits, licence
tier: advisory
last_verified: 2026-12-02
review_by: 2027-06-01
sources:
  - publisher: Maxima (README)
    url: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/README.md
  - publisher: Maxima (ooa/mod.rs)
    url: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs
  - publisher: Maxima (core/auth/mod.rs)
    url: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/mod.rs
  - publisher: Maxima (core/auth/hardware.rs)
    url: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/hardware.rs
  - publisher: Maxima (core/launch.rs)
    url: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/launch.rs
  - publisher: Maxima (lsx/connection.rs)
    url: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/lsx/connection.rs
  - publisher: Maxima (content/downloader.rs)
    url: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/content/downloader.rs
  - publisher: Kyber (API/pkg/ea)
    url: https://github.com/ArmchairDevelopers/Kyber/blob/2fd075d9889cd4d6173554c9c17c89431b59e62f/API/pkg/ea/api.go
  - publisher: Kyber (Launcher/rust)
    url: https://github.com/ArmchairDevelopers/Kyber/blob/2fd075d9889cd4d6173554c9c17c89431b59e62f/Launcher/rust/src/api/maxima.rs
---

# Maxima and Kyber: talking to EA

> Facts only, read in the source at Maxima `cbde5f0` and Kyber `2fd075d`; nothing was compiled or run.
> Key and secret values are not repeated here. Decisions are in `docs/ea-referentes.md`.

## Login and session
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility,security; keywords=EA login, OAuth, PKCE, Nucleus, JUNO_PC_CLIENT, qrc, refresh token, pc_sign, inicio de sesión EA -->
- Login opens the system browser at `accounts.ea.com/connect/auth`; Maxima never asks for the password in this flow. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/login.rs#L15-L17]
- It is OAuth authorization code with PKCE (S256), using the EA Desktop client id and an embedded client secret. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/mod.rs#L105-L113]
- EA redirects to `qrc:///html/login_successful.html`; Maxima registers itself as handler of the `qrc` scheme and forwards the code to a local listener on 127.0.0.1:31033. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/login.rs#L15-L50]
- Each auth URL carries `pc_sign`: JSON with serial numbers, MAC and a machine id, signed with HMAC-SHA256 using a key embedded in the client. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/context.rs#L53-L61]
- Access tokens are renewed with the refresh token from 10 seconds before they expire. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/storage.rs#L131-L139]
- Tokens, including the refresh token, are written to a plain `auth.toml` file. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/storage.rs#L250-L254]
- Login with name and password through the activation service is marked as patched by EA. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/login.rs#L53-L57]

## OOA licence and the dlf file
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility,security; keywords=OOA, Origin Online Activation, activation.dll, dlf, license, novafusion, contentId, machineHash, licencia EA -->
- The licence is a GET to `proxy.novafusion.ea.com/licenses` with `contentId`, `machineHash`, a random nonce and the access token as `ea_eadmtoken` in the query string. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs#L230-L275]
- The answer is AES-128-CBC encrypted XML with content id, user id, machine hash, cipher key, grant and start times; the signature arrives in the `x-signature` header. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs#L45-L60]
- A `.dlf` file is the signature padded with zeros to 65 bytes, followed by the encrypted XML. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs#L311-L338]
- It is saved as `<contentId>.dlf` and `<contentId>_cached.dlf` in `ProgramData/Electronic Arts/EA Services/License`. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs#L340-L359]
- If `Core/activation.exe` exists the signature stays in base64; with a `Core` folder but no such file it is decoded to bytes. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs#L101-L115]
- No `Core` folder next to the executable means no OOA licence is requested. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs#L101-L105]
- Maxima renews after two weeks; its comment says the real lifetime is unknown. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs#L194-L196]
- Denuvo reuses the same endpoint: the game sends a ticket over LSX and the answer holds a `GameToken`. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/lsx/request/license.rs#L42-L63]

## Machine hash
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility,security; keywords=machine hash, hardware hash, WMI, SMBIOS, GPU PNP id, volume serial, activation.dll version, huella de la máquina -->
- The hash recipe depends on the product version of `Core/activation.dll` (or `awc.dll`): 5.0 and later use recipe 4. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/ooa/mod.rs#L152-L166]
- Recipe 4 is SHA-1 over board and BIOS maker and serial, C: volume serial, GPU PNP id, CPU vendor, CPUID leaf 1 EDX+EAX and CPU brand, joined with semicolons. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/hardware.rs#L402-L458]
- Recipes below 4 print digest bytes without zero padding, reproducing an EA formatting bug. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/hardware.rs#L460-L469]
- Licence answers to LSX always use recipe 2, with a TODO to find the version. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/lsx/request/license.rs#L42-L43]
- On macOS the values come from SMBIOS, `system_profiler` and the root volume UUID; the volume serial is a fixed value. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/hardware.rs#L248-L332]
- The GPU id on Unix fills part of recipe 4 with placeholder values and a TODO to compare with Windows. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/hardware.rs#L500-L525]

## Starting the game
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility,security; keywords=launch, EALaunch, EALsxPort, EAAccessTokenJWS, EARtPLaunchCode, ContentId, environment, variables de entorno, arranque -->
- Order: find the owned offer, renew the licence if needed, sync cloud saves, then start the process with about 20 `EA*` variables. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/launch.rs#L191-L366]
- Variables include `ContentId`, `EALsxPort`, `EALaunchUserAuthToken`, `EAAccessTokenJWS`, `EALicenseToken`, `OriginSessionKey` and `EARtPLaunchCode`. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/launch.rs#L314-L358]
- `EARtPLaunchCode` is a number derived only from the UTC date, so it changes every day. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/util/simple_crypto.rs#L97-L105]
- Offline launch is not implemented. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/launch.rs#L213-L215]

## LSX: game to launcher channel
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility,security; keywords=LSX, port 3216, Origin SDK, challenge, XML, TCP local, puerto 3216, canal del juego -->
- LSX is XML messages ending in a zero byte over TCP on localhost; the default port is 3216. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/mod.rs#L148-L151]
- The launcher sends a challenge; protocol version 2 or 3 selects the AES-128-ECB session key derivation. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/lsx/request/challenge.rs#L22-L43]
- Requests cover profile, settings, licence, game info, auth code, friends, presence, offers, entitlements and overlay. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/lsx/connection.rs#L410-L440]
- `GetAuthCode` exchanges the session for a code for the client id the game names; this is how a game logs in to its online servers. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/lsx/request/auth.rs#L13-L38]

## Library and downloads
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility,security; keywords=owned games, GraphQL, juno, download, zip, range, installerdata.xml, biblioteca, descargas -->
- Owned games come from a GraphQL query to `service-aggregation-layer.juno.ea.com/graphql`. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/endpoints.rs]
- A build is a remote ZIP: the index is read first and each entry is fetched with HTTP `Range`, so downloads resume per file. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/content/downloader.rs#L365]
- Deflate decoder state is saved to disk to resume inside a file. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/content/downloader.rs#L70-L84]
- `__Installer/installerdata.xml` gives the executable, content ids and the touch-up installer. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/manifest/mod.rs]
- The README says games older than Download-In-Place manifests (Dead Space 2, BFBC2) do not work. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/README.md]

## Kyber
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility,security; keywords=Kyber, Battlefront II, JWT, JWKS, entitlements, inyección -->
- The launcher links Maxima as a Rust library and calls its launch function in process. [Kyber: https://github.com/ArmchairDevelopers/Kyber/blob/2fd075d9889cd4d6173554c9c17c89431b59e62f/Launcher/rust/src/api/maxima.rs#L327-L360]
- Its server verifies the EA token signature with public RSA keys fetched from a JWKS address set by configuration. [Kyber: https://github.com/ArmchairDevelopers/Kyber/blob/2fd075d9889cd4d6173554c9c17c89431b59e62f/API/pkg/ea/jwt.go]
- It asks `gateway.ea.com/proxy/identity/pids/me/entitlements` whether the account is banned from the game. [Kyber: https://github.com/ArmchairDevelopers/Kyber/blob/2fd075d9889cd4d6173554c9c17c89431b59e62f/API/pkg/ea/api.go]
- That ban check returns "not banned" on an empty token or on a network or parse error. [Kyber: https://github.com/ArmchairDevelopers/Kyber/blob/2fd075d9889cd4d6173554c9c17c89431b59e62f/API/pkg/ea/api.go]

## Platform limits and licence
<!-- tags: topic=api-design; platform=windows,macos; concern=compatibility,security; keywords=macOS, arm64, Wine, GPL-3.0, cpuid, licencia GPL, Apple Silicon -->
- macOS is listed as in development; on Unix every game starts through Wine. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/README.md]
- CPU identification imports `std::arch::x86_64` with no guard, so this file cannot build for arm64. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/core/auth/hardware.rs#L6]
- Process lookup is defined for Windows and Linux only. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/maxima-lib/src/lsx/connection.rs#L186-L197]
- Both projects are GPL-3.0. [Maxima: https://github.com/ArmchairDevelopers/Maxima/blob/cbde5f0002d6f16fb67dfa79ad96b705e1c591bf/LICENSE]
