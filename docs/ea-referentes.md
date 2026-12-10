# EA: what we learn from Maxima and Kyber, and whether EA support can go on

Read on 2026-12-02 in Maxima `cbde5f0` and Kyber `2fd075d`; extended on 2026-12-09 with a static study of the game's own `Activation.dll` and `ActivationUI.exe` (issue MackyGames/macky-core#71). Nothing was compiled from the referents, no session was started for the study, and no licence file was opened. Sourced facts: `kb search "EA licence"` (`knowledge/ea/maxima-and-kyber.md`).

## Recommendation (2026-12-09): pause EA support

Answer to #71 first; the evidence and the earlier study follow.

| Question | Answer | Evidence |
|---|---|---|
| Who checks the machine fingerprint at game start? | **`ActivationUI.exe`, not `Activation.dll`.** `Activation.dll` checks the Authenticode signature of `ActivationUI.exe`, starts it with a reduced token, waits and reads the shared block | [Who does what](#who-does-what-at-game-start) |
| Where does `ActivationUI.exe` get its EA session? | Three sources: an `-authCode` handed over by the EA launcher (exchanged with OAuth client `OOA`), a stored refresh token (subscription heartbeat), or its own sign-in form that sends **email and password in the licence URL query** | [Where the session comes from](#where-activationuiexe-gets-the-session) |
| Can it work without the EA App? | **Not within our rules.** Without the launcher its only own path is the email + password form, which puts the password in a URL. The OAuth path needs an auth code that only the launcher (or our own client, path 3) can produce. Whether EA's server still accepts the password path is unknown and was not tested (no network in this step) | Same section |
| What would honest, stable Mac data cost? | About **2–3 weeks** for the fingerprint (WMI, volume serial, computer name, CPU brand, GPU id); about **2–3 months** in all to run `ActivationUI.exe` (Qt 4 GUI, WinHTTP with TLS, Authenticode, child process with inherited section) | [Cost](#cost-of-running-activationuiexe-in-our-runtime) |

**Recommendation: pause.** The blocker is not engineering but the session: every path that gives `ActivationUI.exe` an EA session either needs the Windows EA App (and then the licence is bound to the bottle's fingerprint, path 1, stopped) or breaks a rule (password in a URL, or our own EA client, path 3). Spending 2–3 months on the runtime would not remove that blocker. Esteban decides.

**What would reopen it:** EA offering an official channel to request a licence for a given machine hash with a user's token (for instance the EA App for Mac launching Windows titles, or an LSX `RequestLicense` an external app may use), or Esteban accepting path 3.

## Who does what at game start

Static reading with Ghidra 12.1.4 (`tools/ghidra/importar.sh`, project outside the repo). Names of EA functions are Ghidra's (`FUN_<address>`). Only control flow, imports and plain strings were read; obfuscated strings were not decoded and the shared block was not decrypted.

| Step | `Activation.dll` 5.0.1.35 | `ActivationUI.exe` 5.00.01.35 |
|---|---|---|
| Hardware fingerprint | **None.** No WMI or COM imports, no `GetVolumeInformation`, no `GetComputerName`, no `cpuid` in the decompiled code; `GetProcAddress` names are only OpenSSL's `RAND_poll` and a Transgaming Cider probe (`IsTransgaming`, `TGGetOS` = `"MacOSX"`) | **Yes.** `FUN_00433d80` builds the hash by recipe 0–4: `CoCreateInstance(CLSID_WbemLocator, IID_IWbemLocator)` + `ConnectServer` + `CoSetProxyBlanket` (`FUN_004354f0`), `GetComputerNameW` (recipes 0–1), and `cpuid` leaves 0, 1 and the brand leaves `0x80000002–4` |
| Licence file | No `.dlf` access (its `fopen` calls are OpenSSL's) | Builds `%s/licenses?…&machineHash=` (`FUN_00437450`) and parses the answer (`FUN_004383d0`: `NOT_ENTITLED`, `ENTITLEMENT_EXPIRED`, `PRE_TRIAL`, …) |
| Trust between the two | `WinVerifyTrust` + `CryptQueryObject` on `ActivationUI.exe` (`FUN_10005b00`), then `SaferCreateLevel` + `CreateProcessAsUserW`, mutex `CoreXProcState`, 4096-byte section | Opens the section from `/SMOID=` |
| After the answer | Runs the game on success; `exit(0x186a1)` otherwise; a 60 s `CreateTimerQueueTimer` keeps watching | Subscriptions only: heartbeat loop with `LicenseTimeRemainingSeconds` and token refresh (`FUN_00415ea0`) |

Consequences:

- The fingerprint is computed only where `ActivationUI.exe` runs. If it ran in our runtime, request and check would both see our runtime's values, so they would agree as long as those values are stable. This is what made path 2 worth studying.
- It also means the bottle test of 2026-12-02 did **not** validate our block. `FUN_00414e00` reads a protocol registration under `HKEY_CLASSES_ROOT` and, when present, hands off to the launcher with `origin2://game/launch/?offerIds=…&authCode=…` and exits; when absent it shows `awc_missing_eadm`. That explains why `ActivationUI.exe` exited 0 in 551 ms and why the EA App then started `Sims2EP9.exe` itself (inferred from code; matches what was observed).

## Where `ActivationUI.exe` gets the session

| Source | Code | Needs |
|---|---|---|
| Auth code from the launcher | `-authCode ` on the command line (`FUN_00414e00`, `FUN_00446830`), exchanged at `/connect/token?grant_type=authorization_code&client_id=OOA` (`FUN_00420cc0`) | The EA App (or Origin) to start it. Our own launcher producing that code is path 3 |
| Refresh token | `?grant_type=refresh_token`, `&refresh_token=` (`FUN_004204c0`), called from the subscription heartbeat | A token obtained earlier by one of the other two |
| Own sign-in form | Qt page `PageSignIn` (`editUsername`, `editPassword`, `btnLogin`, `onLogin()`); `FUN_00418270` stores `UserName` / `UserPassword` or `UserEADMAuthToken` / `UserNucleusAuthToken`; `FUN_00437450` adds `&ea_email=` and `&ea_password=` to the licence URL | Nothing else, but the password travels in a URL query string |

- `QtWebKit4` is used for store, checkout and create-account pages (`https://secure.download.dm.origin.com/checkout/OOA/%1.html`), not for an OAuth sign-in page: no `/connect/auth` page is loaded in it, and the only `/connect/auth` use is in the token code (`FUN_00420cc0`). It overrides `acceptNavigationRequest`; that override was not read.
- The decision between handing off and requesting a licence itself is in `FUN_00414420` (reads the parameter file, version `5.00.01.35`). The exact condition was not fully followed; the hand-off is tried first.
- **Not tested:** whether EA's licence server in 2026 still accepts `ea_email` / `ea_password`. Since the EA App replaced Origin, accounts can require two-step verification, and no field or string for a verification code was found in this 2017 form. Testing it would need network and an account, and our rules already reject it (password in a URL; see "What not to repeat").

## Cost of running `ActivationUI.exe` in our runtime

Rough, one person, from today's code (`src/x86_recomp`).

| Piece | Today | Honest version | Estimate |
|---|---|---|---|
| WMI (board, BIOS, OS, GPU, volume) | `CoCreateInstance` → `E_NOINTERFACE` | Small `IWbemLocator` / `IWbemServices::ExecQuery` / `IEnumWbemClassObject` / `IWbemClassObject::Get` for the classes the recipe asks, with values from IOKit | 1–2 weeks |
| Volume serial | Fixed `0x5C1A2B3D` for every Mac (`x86_shims_kernel.cpp`; corrects the earlier "not written") | 32 bits derived from the root volume UUID with a local salt | 1 day |
| Computer name | Fixed `MACKY-MAC` | Real host name, NetBIOS form | Half a day, but every game sees it |
| CPUID | Fixed `GenuineIntel`, leaf 1 `0x6F2`, no brand leaves | A virtual x86 CPU on ARM has no real CPUID; honest means a documented, fixed virtual CPU with brand leaves added | 1 day + translator regression run |
| GPU id | No WMI | Apple vendor id with a stable device id (fits the GPU identity rule: Apple, no imitation) | Part of WMI |
| Qt 4 GUI | Not tried | `QtGui4` raster draws through GDI; needs the GDI and window pieces it uses | Unknown, likely weeks |
| WinHTTP + TLS | No WinHTTP shim | WinHTTP over `NSURLSession` | 1–2 weeks |
| Authenticode | Probe answers "not signed" | Real PKCS #7 check of `ActivationUI.exe` (SHA-256, Symantec chain, timestamp) through the Security framework; never a fixed "trusted" | About 1 week |
| Child process | Blocked in the probe | `CreateProcessAsUserW` + `SaferCreateLevel` starting a second guest process that inherits the section | 1–2 weeks |

Privacy, if it ever goes on: board and BIOS serials should be a salted, non-reversible derivation stored locally (same pattern as the network GUIDs in `x64_shims_iphlpapi.cpp`), never the Mac's serial itself. Esteban decides that, as he did for the MAC address.

Total: about 2–3 weeks for honest fingerprint data and about 2–3 months for everything, with the session blocker still open at the end.

## Short answer (2026-12-02)

- **Maxima is a good map.** It shows the whole path: session, licence, download and launch.
- **Kyber adds little.** It uses Maxima for session and launch. Its own parts are two calls to its server: checking the identity signature and asking whether the account is banned.
- **No code is copied.** Both are GPL-3.0. Their keys and client secret are not copied either.
- **It does not work as is on our Macs.** The CPU identification code only builds for x86, and every Unix launch goes through Wine.

## How EA is spoken to

1. **Session.** The browser opens EA's page. The user signs in there and EA returns a code that is exchanged for a *token* (temporary pass). The app never sees the password.
2. **Licence (OOA).** The game's entitlements are requested with three values: token, content id and machine fingerprint. EA answers with encrypted, signed XML.
3. **`.dlf` file.** That answer is saved to `ProgramData/Electronic Arts/EA Services/License/<content>.dlf`.
4. **Launch.** The game receives about 20 environment variables. `Activation.dll` reads the licence (corrected on 2026-12-09: in this version `ActivationUI.exe` does).
5. **LSX.** Games with the Origin SDK also talk to the launcher over local TCP, port 3216.

## What matches Sims 2 Ultimate Collection

| Item | Observed in this Mac's copy | What it shows |
|---|---|---|
| Content | `installerdata.xml` lists `1014457` | It is the name of the `.dlf` in the bottle |
| Licence | `1014457.dlf`, 577 bytes | 65 + 512: fits signature + encrypted block (only the size was looked at) |
| `Activation.dll` | Version 5.0.1.35 | Maxima would use its fingerprint recipe 4 |
| Origin SDK | `enableOriginInGameAPI="0"` | Probably no LSX |
| Network | `Activation.dll` imports no network library statically | Another process requests the licence (confirmed on 2026-12-09: `ActivationUI.exe`) |
| Manifest | `DiPManifest` 4.0 | The format Maxima can read; download not tested |

**Initial hypothesis (corrected by the probe below):** with a legitimate `.dlf` whose fingerprint matches, `Activation.dll` could validate without talking to anyone.

## The hard problem: the fingerprint

The licence is bound to a machine. The fingerprint is computed from what *our* simulated Windows answers (board, BIOS, C: drive, GPU, CPU), and the licence's fingerprint must be the same.

- This needs **fixed values specific to each Mac**, equal on every run.
- The bottle's `.dlf` carries the bottle's fingerprint. **We do not imitate another machine to reuse it:** a licence is requested for this one.
- Today's shim answers must be measured. Changing them later can invalidate the licence.

## Paths (2026-12-02)

| Path | For | Against |
|---|---|---|
| **A. Official EA App in a bottle requests the licence** | EA's own program validates it | Different fingerprint from ours; not proven they can be connected |
| **A2. EA app for Mac requests the licence** | Official, native, user's session, LSX channel | Does not download Sims 2 ("Available on Windows"); not confirmed it hands over a licence or writes a `.dlf` |
| **B. Our own connector (`ea-bridge`)** | Native, no bottle, serves every EA game | Presents itself as EA Desktop with EA's credentials: risk for the account and legal |
| **C. Maxima as a separate program** | Already written | Same risk as B; needs an ARM64 port |
| **D. Discs or Steam** | Does not touch EA | Does not cover people who only bought on EA |

**Recommendation then:** start with the local `Activation.dll` probe, which serves A, B and C and does not contact EA. Do not build B or C until Esteban decides on the risk under EA's terms.

## What to reuse (the idea, written by us)

- Browser session with PKCE (proof that whoever asks for the token is who opened the session).
- Detection: `Core` folder, `Activation.dll` version, `contentID` and `featureFlags` from `installerdata.xml`.
- Knowing whether a game needs OOA, LSX or both **before** starting the port.
- Ranged download of a remote ZIP and per-file resume.

## What not to repeat

| They do | We do |
|---|---|
| Store the token in `auth.toml` unencrypted | macOS Keychain |
| Write licence and token to the debug log | Never in logs or the diagnostics zip |
| Send token or password in the licence URL (EA's own `ActivationUI.exe` does too) | Never the password; token only if EA requires it there |
| Fingerprint with placeholder values on Unix | Real, stable values |
| Kyber answers "not banned" if the query fails | A failure is shown as a failure |

## EA's terms

According to the [user agreement](https://www.ea.com/legal/user-agreement) (read on 2026-12-02, almost complete; our reading, not legal advice):

- Third-party launchers are not named.
- Section 2 limits reverse engineering. Section 7.A ends the licence of anyone who tries to circumvent its protections.
- Section 8 allows suspending the account and removing games, without refund.
- B and C are a grey zone. We found no bans of Maxima or Kyber users, but that does not prove it is safe.

**Unconfirmed:** whether Ultimate Collection owners can still download and activate it. We found no reports of Maxima with Sims 2. [ARM64 support](https://github.com/ArmchairDevelopers/Maxima/issues/49) is still open.

## EA app for Mac (observed on 2026-12-02)

Version 13.841.0.6354, with Esteban signed in. Names, sizes, ports and program strings were looked at. No tokens, logs or licences were read.

| Item | Evidence |
|---|---|
| Runs natively on ARM64 | `vmmap`: `Code Type: ARM64` |
| Listens on 3216 and 3217 | `lsof`, only on 127.0.0.1 |
| Greets over LSX with no game open | Connecting to 3216 without sending anything: `Challenge` version `13,841,0,6354`, ending in a zero byte. No greeting on 3217 within 3 s |
| Has LSX code with `RequestLicense` | `EADesktop` strings |
| Knows the same launch variables | `EALsxPort`, `EALicenseToken`, `EAAccessTokenJWS` |
| Requests licences with a fingerprint | `machineHash`, `createLicenseRequest`, `License files valid` |
| Asks for PC and Mac builds | `availableBuilds(... platforms: [PC, MAC])` |
| No `.dlf` files in the folders checked | No game installed yet |
| The strings `.dlf` and `novafusion` do not appear | May be encrypted or built at run time |

**Library result (Esteban's screenshot, 2026-12-02):** *The Sims 2* Ultimate Collection is under "Unavailable games", marked "Available on Windows", and cannot be downloaded. The app knows the game is in the account but **is not a download source**. It shows the same for SimCity, SimCity 2000, The Sims 3, FIFA 10, NFS SHIFT and Plants vs. Zombies; "My Mac games" only lists The Sims 4.

The block is seen in the interface; we do not know whether EA's server also refuses the licence. Recommendation: do not patch the app (see below). Open question: whether an external app can ask it for something through a channel EA allows.

### A patch like NotProton?

Compared with NotProton `135d9ba` (read only; no app was modified):

| | Steam + NotProton | EA app for Mac 13.841 |
|---|---|---|
| Feature for Windows games | Steam Play already exists in Steam for Mac; NotProton turns it on (README) | No equivalent found in the program's strings |
| Loading our own code | The installed Steam has no `runtime` in its signature | Signed with `runtime` (hardened runtime) and no extra entitlements: macOS ignores `DYLD_INSERT_LIBRARIES`; the app would have to be re-signed |
| After download | The patch wires up Wine | The Sims 2 manifest names `touchup.exe`, a Windows program |

Possible in theory, not recommended: every app version can break it, it alters a program tied to the account, and downloading the files does not solve the licence. Note: "Available on Windows" is a platform limit; it is not proven to be a copy protection.

## Local `Activation.dll` probe (2026-12-02)

Branch `ea-activation` (macky-core and sims2-mac, both from `steam-cliente`), probe `ea_activation_probe`. Throwaway copy of the exe and `Core`, no licence, no account. Processes and sockets blocked; signature checks answer "not signed".

| Step | Observed |
|---|---|
| Load | `Activation.dll` at `0x10000000`; the real `msvcr120`/`msvcp120` run translated |
| Missing | `rep ret` (`F3 C3`) and several shims; the probe's shims are diagnostic only |
| Reads | Only `Sims2EP9.exe` was seen being opened; no `.dlf` before the next step |
| Memory | Mutex `CoreXProcState` and an unnamed shared memory block |
| Starts | `"C:\TSBin\\Core\ActivationUI.exe" /SMOID=768`, inheriting handles |
| On failure | `ExitProcess(0x186a1)` after 478,836 steps |

`ActivationUI.exe` (32-bit, EA, 2017) imports WinHTTP and contains `%s/licenses?`, `&machineHash=`, `&ea_eadmtoken=` and `origin2://game/launch/...`. **It is the one that requests the licence** (confirmed by code on 2026-12-09).

This corrected the initial hypothesis: with an unlicensed copy, `Activation.dll` goes through `ActivationUI.exe` first.

## Paths after the probe (2026-12-02)

| Path | What each part does | Status on 2026-12-09 |
|---|---|---|
| **1. `ActivationUI.exe` in the bottle** | The official EA App and `ActivationUI.exe` validate; the game runs natively and gets the result through a memory bridge | Stopped (fingerprints differ; see below) |
| **2. Translated `ActivationUI.exe`** | No bottle to play | Fingerprint would be consistent, but no session source within our rules. Recommend pause |
| **3. Our own client** | Replaces EA | EA's terms and credentials: not done for now |

The bridge only carries what EA's program produces; it never fabricates an answer.

**Esteban's decision (2026-12-02):** the bottle is allowed only to download and validate, never to run the game. He also approved trying `ActivationUI.exe` with the bottle's EA App and his account.

## Preparing path 1 (2026-12-02)

- The shared block is 4096 bytes, with about 368 bytes of encoded data. It is not decrypted: it is handed over as is. The probe saves it with `MACKY_EA_BLOCK=<file>` (outside git).
- `tools/ea_probe/puente.c` (sims2-mac, branch `ea-activation`) hands it to a helper inside the bottle. It reports only which offsets changed, never the values. Rehearsed with `hostname.exe`: opens, inherits and reports the exit.
- The EA App for Mac uses port 3216: close it before opening the bottle's.
- The bottle is in CrossOver Preview; `CX_BOTTLE_PATH` points to its folder.
- The block was created with `C:\TSBin` as the game path; it may not work with the bottle's path.

## `ActivationUI.exe` in the bottle (2026-12-02)

With the bottle's EA App open and Esteban signed in:

- **Observed:** `ActivationUI.exe` opened with our block, changed it in two rounds and exited with code `0` after 551 ms. Offsets were recorded, not values.
- **Observed:** at the same time `Sims2EP9.exe` appeared in the bottle, next to `compatibility32/EADesktop.exe`. The probe does not start it. Its parent process was not seen.
- **Observed:** no `.dlf` in the `License` folder changed in those 10 minutes (only the date was checked).
- **Inferred, confirmed by code on 2026-12-09:** `ActivationUI.exe` asked the EA App to start the game (`origin2://game/launch/...`). Exit code `0` means "handed off", not "licence valid".

**Do not repeat** without preventing the game from starting: the bottle exception is only for downloading and validating.

**Esteban's screenshot:** the game started in the bottle showed its own error "No DirectX 9.0c compatible graphics adapter found". It comes after launch and before drawing. The graphics failure belongs to the bottle, not the port, and does not need fixing.

## How the approval arrives (program strings only, 2026-12-02)

| Program | Strings found | Reading (inferred) |
|---|---|---|
| `ActivationUI.exe` | `/SMOID=`, `UserEADMToken`, `eadmToken`, `origin2://game/launch/...authCode=`, `%s/licenses?` | Can request the licence or ask the EA App to start the game |
| `EADesktop.exe` | `&machineHash=`, `Skip requesting license as there is no bundled OOA`, `EALsxPort`, `EALaunchUserAuthToken`, `EAAccessTokenJWS` | The EA App requests the licence when starting OOA games and hands session data over in environment variables |
| Maxima (`core/launch.rs`) | Checks or requests the licence, then starts the game with those variables | Same order |

**Main risk:** the licence is bound to the fingerprint the EA App sees in the bottle. Not imitating another machine still holds.

## Fingerprint comparison (2026-12-02)

Items chosen after Maxima (`core/auth/hardware.rs`). Bottle: read twice with our own 32-bit program, values neither stored nor shown. Our runtime: answers read in the code, not run.

| Item | Result |
|---|---|
| CPU vendor | Equal |
| Computer name; CPUID 1 (`EAX`, `ECX`, `EDX`) | Different |
| Volume serial | Different: ours is a fixed `0x5C1A2B3D` (the 2026-12-02 note said it was not written; corrected on 2026-12-09) |
| Board, BIOS, OS and GPU through WMI (7 items) | The bottle answers; we have no WMI (`CoCreateInstance` gives `E_NOINTERFACE`) |

The bottle's 13 values did not change between the two reads.

**Conclusion:** with today's runtime the fingerprints would not match. `MACKY-MAC` and the CPU are fixed generic values, not Mac data. Copying the bottle's values would be imitating another machine: not done. **Path 1 stopped.** Path 2 was studied on 2026-12-09; see the recommendation at the top.
