---
summary: Signing, notarizing and publishing a macOS app outside the App Store from one Mac: Developer ID certificate and fee, inside-out signing, hardened runtime exceptions for code built on the player's Mac, notarytool and stapler order, Gatekeeper, quarantine, translocation, self-updaters, GitHub Releases, what can be automated
tier: advisory
last_verified: 2026-12-28
review_by: 2027-06-28
sources:
  - publisher: Apple Developer Account Help (Developer ID certificates)
    url: https://developer.apple.com/help/account/certificates/create-developer-id-certificates
  - publisher: Apple Developer Support (Developer ID)
    url: https://developer.apple.com/support/developer-id/
  - publisher: Apple Developer Program (enrollment fee, fee waivers)
    url: https://developer.apple.com/programs/enroll/
  - publisher: Apple Developer (Creating distribution-signed code for the Mac)
    url: https://developer.apple.com/documentation/xcode/creating-distribution-signed-code-for-the-mac
  - publisher: Apple Developer (Packaging Mac software for distribution)
    url: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution
  - publisher: Apple Developer (Hardened Runtime and its entitlements)
    url: https://developer.apple.com/documentation/security/hardened-runtime
  - publisher: Apple Developer (Notarizing macOS software, customizing the workflow, common issues)
    url: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow
  - publisher: Apple man pages codesign(1), notarytool(1), stapler(1), spctl(8), syspolicy_check(1), macOS 27.4 with Xcode
    url: file:///usr/share/man/man1/codesign.1
  - publisher: Apple Developer (TN3127 requirements, TN3161 certificates)
    url: https://developer.apple.com/documentation/technotes/tn3127-inside-code-signing-requirements
  - publisher: Apple Developer (Updating Mac software, NSUpdateSecurityPolicy)
    url: https://developer.apple.com/documentation/security/updating-mac-software
  - publisher: Apple Support (Open apps safely on your Mac, Mac User Guide)
    url: https://support.apple.com/en-us/102445
  - publisher: GitHub Docs (releases, linking, immutable releases, REST API)
    url: https://docs.github.com/en/repositories/releasing-projects-on-github/about-releases
  - publisher: GitHub CLI 'gh release' help
    url: https://cli.github.com/manual/gh_release_create
---

# Signing, notarizing and publishing a Mac app from one Mac

> Facts only; a rule marked "Inference" is our reading of the cited page. What notarization is, see [system-integration](system-integration.md#notarization-and-game-porting-toolkit). The disk image's window and format live in `disk-image-installer.md`.

## Developer ID certificate and membership
<!-- tags: topic=development-process; platform=macos; concern=security,licensing; keywords=Developer ID Application, certificate, certificado, Account Holder, 99 USD, fee waiver, revocation, p12, backup -->
- Creating Developer ID certificates requires the Account Holder role; up to five Developer ID Application and five Developer ID Installer certificates can be created, and admins with the cloud-managed access role can use cloud-managed ones. [Source: https://developer.apple.com/help/account/certificates/create-developer-id-certificates]
- The Apple Developer Program costs 99 USD per membership year, with local prices varying by region. [Source: https://developer.apple.com/programs/enroll/]
- Fee waivers are only for eligible nonprofits, accredited educational institutions and government entities; individuals are excluded. [Source: https://developer.apple.com/help/account/membership/fee-waivers/]
- No open-source discount appears on the fee waiver page or the enrollment page (absence of evidence, not a stated refusal). [Source: https://developer.apple.com/help/account/membership/fee-waivers/]
- A Developer ID app without a provisioning profile keeps installing and running after the certificate expires, if the certificate was valid when the app was signed; new builds need a new certificate. [Source: https://developer.apple.com/support/developer-id/]
- If the membership expires, users can still download, install and run apps already signed; a new certificate after expiry needs an active membership. [Source: https://developer.apple.com/support/developer-id/]
- An app signed with a revoked certificate can no longer be installed, nor launched if already installed. [Source: https://developer.apple.com/support/developer-id/]
- An app that uses a Developer ID provisioning profile stops launching when the profile expires; profiles generated after 2017-02-22 last 18 years. [Source: https://developer.apple.com/support/developer-id/]
- A suspected compromise of a Developer ID private key is reported to product-security@apple.com to request revocation. [Source: https://developer.apple.com/help/account/certificates/certificates-overview]
- A signing identity (certificate plus private key) moves between Macs as a password-protected PKCS#12 `.p12` file. [Source: https://developer.apple.com/documentation/xcode/sharing-your-teams-signing-certificates]
- Inference: the sample Developer ID Application certificate in TN3161 is valid for five years (2017 to 2022). [Source: https://developer.apple.com/documentation/technotes/tn3161-inside-code-signing-certificates]

## Signing order and options
<!-- tags: topic=development-process; platform=macos; concern=security; keywords=codesign, --deep, --timestamp, --options runtime, inside out, firmar, helpers, dylib, entitlements -->
- Sign from the inside out: if A depends on B, sign B first (dylibs and frameworks, then helpers, then the app). [Source: https://developer.apple.com/documentation/xcode/creating-distribution-signed-code-for-the-mac]
- Do not sign with `--deep`: it applies the same options and entitlements to every nested item and only signs code in the locations it expects; `man codesign` marks it deprecated for signing since macOS 13. [Source: https://developer.apple.com/documentation/xcode/creating-distribution-signed-code-for-the-mac]
- Developer ID signing needs `--timestamp` on every item and `-o runtime` on every main executable; non-bundled code also takes `-i <identifier>`. [Source: https://developer.apple.com/documentation/xcode/creating-distribution-signed-code-for-the-mac]
- The secure timestamp needs network access to `timestamp.apple.com`; signing fails if the server cannot be reached. [Source: file:///usr/share/man/man1/codesign.1]
- Entitlements go only on main executables; on library code they do nothing and can prevent the code from running. [Source: https://developer.apple.com/documentation/xcode/creating-distribution-signed-code-for-the-mac]
- A process gets the entitlements claimed by its main executable's signature; libraries and in-process plug-ins inherit the host's. [Source: https://developer.apple.com/documentation/security/hardened-runtime]
- Inference: each helper that runs as its own process needs its own signature, runtime flag and, if it needs them, its own entitlements; the parent's do not carry over. [Source: https://developer.apple.com/documentation/xcode/creating-distribution-signed-code-for-the-mac]
- Sharing executables goes in the bundle's code locations and data in `Contents/Resources`; non-code in a code location needs a signature and slows notarization. [Source: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow]
- A tool that edits a binary after linking (`strip`, `install_name_tool`) breaks its signature, which must then be redone. [Source: https://developer.apple.com/documentation/macos-release-notes/macos-big-sur-11_0_1-universal-apps-release-notes]
- Do not run `codesign` with `sudo`. [Source: https://developer.apple.com/documentation/xcode/creating-distribution-signed-code-for-the-mac]

## Hardened runtime and code built on the player's Mac
<!-- tags: topic=development-process; platform=macos; concern=security,compatibility; keywords=disable-library-validation, allow-jit, allow-unsigned-executable-memory, disable-executable-page-protection, allow-dyld-environment-variables, dlopen, ad hoc, clang, Team ID -->
- Library validation, on by default with the hardened runtime, loads only libraries signed by Apple or with the main executable's Team ID. [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.disable-library-validation]
- Inference: an ad hoc signed dylib built on the player's Mac has no Team ID, so the process that calls `dlopen` on it needs `com.apple.security.cs.disable-library-validation`; the same holds for a third party's library with another Team ID. [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.disable-library-validation]
- Gatekeeper runs extra security checks on programs with library validation disabled, so disable it only where needed. [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.disable-library-validation]
- On Apple silicon every executable must be signed to run; an ad hoc signature is enough, and the toolchain's linker adds one by itself. [Source: https://developer.apple.com/documentation/macos-release-notes/macos-big-sur-11_0_1-universal-apps-release-notes]
- Measured here on macOS 27.4 with ad hoc signatures: a hardened program is refused an ad hoc `.dylib`, and loads it with `disable-library-validation`. [macky-core docs/release.md: https://github.com/MackyGames/macky-core/blob/main/docs/release.md]
- Measured here: `libmetalirconverter.dylib` 4.0.4 carries no Team ID, so a hardened program that loads it also needs `disable-library-validation`. [macky-core docs/release.md: https://github.com/MackyGames/macky-core/blob/main/docs/release.md]
- Ad hoc signatures carry no identity, so that code cannot pass Gatekeeper. [Source: https://developer.apple.com/documentation/macos-release-notes/macos-big-sur-11_0_1-universal-apps-release-notes]
- Quarantined plug-ins load only if notarized, so a locally built dylib must not carry the quarantine attribute. [Source: https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution]
- `LSFileQuarantineEnabled` decides whether files an app creates are quarantined by default; inference: the app that builds the dylib should not set it to true. [Source: https://developer.apple.com/documentation/bundleresources/information-property-list/lsfilequarantineenabled]
- `com.apple.security.cs.allow-jit` allows writable and executable memory through `mmap` with `MAP_JIT`; loading a signed dylib is not that. [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.allow-jit]
- `allow-unsigned-executable-memory` allows writable and executable memory without `MAP_JIT` (patching C code, `NSCreateObjectFileImageFromMemory`, DVDPlayback). [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.allow-unsigned-executable-memory]
- `disable-executable-page-protection` turns off code signing protections at launch and while running; it covers unsigned executable memory, not library validation, and Apple calls it extreme. [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.disable-executable-page-protection]
- `allow-dyld-environment-variables` lets `dyld` read `DYLD_*` variables; injecting a library of another team with them also needs library validation disabled. [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.allow-dyld-environment-variables]
- Hardened runtime entitlements default to false and need no provisioning profile; leave out the ones that are false. [Source: https://developer.apple.com/documentation/security/hardened-runtime]
- A distributed executable must not claim `com.apple.security.get-task-allow`, or notarization fails. [Source: https://developer.apple.com/documentation/security/resolving-common-notarization-issues]

## Notarization with notarytool
<!-- tags: topic=development-process; platform=macos; concern=security; keywords=notarytool, store-credentials, app-specific password, App Store Connect API key, --wait, log, notarizar -->
- Notarization requires valid signatures on all executables, a Developer ID certificate (not ad hoc or development), hardened runtime, a secure timestamp, no `get-task-allow`, a 10.9 or later SDK and XML entitlements. [Source: https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution]
- `notarytool submit` accepts only UDIF disk images, signed flat installer packages and zip files. [Source: file:///Applications/Xcode.app/Contents/Developer/usr/share/man/man1/notarytool.1]
- `notarytool store-credentials <profile>` saves an app-specific password (with Apple ID and Team ID) or an API key in the keychain; later calls use `-p <profile>`. [Source: file:///Applications/Xcode.app/Contents/Developer/usr/share/man/man1/notarytool.1]
- Once an API key is stored this way, its private key file can be deleted; Apple lets it be downloaded only once. [Source: file:///Applications/Xcode.app/Contents/Developer/usr/share/man/man1/notarytool.1]
- A Team API key needs `--issuer`; `man notarytool` says Individual keys must omit it, but Apple's API key page says Individual keys cannot use notaryTool: use a Team key. [Source: https://developer.apple.com/documentation/appstoreconnectapi/creating-api-keys-for-app-store-connect-api]
- `submit --wait` returns when the status is Accepted, Invalid or Rejected; `--timeout` stops the waiting, not the submission. [Source: file:///Applications/Xcode.app/Contents/Developer/usr/share/man/man1/notarytool.1]
- `notarytool log <id>` returns a JSON log with each issue and path; read it even on success because it may carry warnings. [Source: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow]
- Common failures: invalid signature (bundle changed after signing), wrong certificate type, no secure timestamp, `get-task-allow`, hardened runtime off, malformed or binary entitlements, old SDK. [Source: https://developer.apple.com/documentation/security/resolving-common-notarization-issues]
- Most notarizations finish within 5 minutes and 98% within 15; limit them to 75 per day. [Source: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow]
- Many files, huge non-executable data and heavily compressed disk images make notarization slower. [Source: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow]

## Stapling, container order and checks
<!-- tags: topic=development-process; platform=macos; concern=security,compatibility; keywords=stapler, staple, ticket, zip, dmg, spctl, syspolicy_check, codesign verify -->
- A zip cannot be signed or stapled: staple each item first and then make the zip with `ditto -c -k --keepParent`. [Source: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow]
- `stapler` works on `.app` bundles, UDIF disk images and signed flat packages; tickets for bare binaries cannot be stapled. [Source: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow]
- Without a stapled ticket Gatekeeper looks it up online, and may block the software on an offline Mac. [Source: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- Signing a file again invalidates its stapled ticket, so staple last and staple again after any re-signing. [Source: file:///Applications/Xcode.app/Contents/Developer/usr/share/man/man1/stapler.1]
- A disk image is signed with the Developer ID Application identity, `--timestamp` and its own `-i` identifier. [Source: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- For nested containers Apple says to sign each level and notarize only the outermost; the service issues tickets for the nested items too. [Source: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- Inference: to ship a zip and a dmg of one app with a stapled app in both, use two rounds: sign, notarize (zipped) and staple the app; then make the zip and the dmg from it; then sign, notarize and staple the dmg. [Source: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow]
- Check signatures with `codesign -vvv --deep --strict` (`--deep` is fine for verifying). [Source: https://developer.apple.com/documentation/security/resolving-common-notarization-issues]
- `spctl -vvv --assess --type exec <app>` reports whether the current system policy lets the app run; `stapler validate` checks the ticket and needs network. [Source: https://developer.apple.com/documentation/security/resolving-common-notarization-issues]
- `syspolicy_check notary-submission <app>` runs the notary checks before uploading, and `syspolicy_check distribution <app>` runs the launch checks (Gatekeeper, XProtect, profiles). [Source: file:///usr/share/man/man1/syspolicy_check.1]
- Test on another Mac, both for a fresh install and for an upgrade over an older version. [Source: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]

## Gatekeeper, quarantine and App Translocation
<!-- tags: topic=development-process; platform=macos; concern=security,usability; keywords=Gatekeeper, Open Anyway, Abrir de todos modos, quarantine, cuarentena, App Translocation, unnotarized, ad hoc, macOS 15 -->
- Since macOS 15, Control-click no longer overrides Gatekeeper for software that is not correctly signed or notarized; the user must go to System Settings > Privacy & Security. [Source: https://developer.apple.com/news/?id=saqachfa]
- To open a blocked app the user tries to open it, clicks Open Anyway in Privacy & Security (offered for about an hour) and enters the login password. [Source: https://support.apple.com/guide/mac-help/mh40617/mac]
- Software that macOS finds modified or damaged is reported as impossible to open. [Source: https://support.apple.com/en-us/102445]
- An app opened from where it was unzipped or from the disk image can be run from a randomized path (App Translocation), so relative paths to things outside the bundle fail; moving the app first avoids it. [Source: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]
- Test the first launch and a later one, moved and not moved. [Source: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]

## Self-updater
<!-- tags: topic=development-process; platform=macos; concern=security,compatibility; keywords=updater, actualizador, App Management, NSUpdateSecurityPolicy, Team ID, designated requirement, atomic replace, Code Signature Invalid -->
- Never overwrite signed code in place: the kernel caches the signature per file and the app can crash with "Code Signature Invalid"; write a new file and `rename` it over, or use `ditto`. [Source: https://developer.apple.com/documentation/security/updating-mac-software]
- macOS lets apps with the same Team ID modify a signed app's bundle; other writers are declared in the target's `NSUpdateSecurityPolicy`. [Source: https://developer.apple.com/documentation/bundleresources/information-property-list/nsupdatesecuritypolicy]
- Inference: keep the same Team ID across versions, and expect App Management to stop an ad hoc updater, which has none. [Source: https://developer.apple.com/documentation/bundleresources/information-property-list/nsupdatesecuritypolicy]
- The default designated requirement of Developer ID code checks the identifier and the Team ID (leaf `subject.OU`), so it survives new versions and certificates of that team; an ad hoc one is tied to one version. [Source: https://developer.apple.com/documentation/technotes/tn3127-inside-code-signing-requirements]
- Inference: an updater can require the new bundle to satisfy the installed one's designated requirement (`codesign --verify -R`), besides its own download signature. [Source: https://developer.apple.com/documentation/technotes/tn3127-inside-code-signing-requirements]

## GitHub Releases
<!-- tags: topic=development-process; platform=macos; concern=security,compatibility; keywords=GitHub Releases, gh release, draft, latest/download, make_latest, immutable releases, attestation, seed -->
- A release holds up to 1000 assets, each under 2 GiB, with no limit on total size or bandwidth. [Source: https://docs.github.com/en/repositories/releasing-projects-on-github/about-releases]
- `gh release create --draft` leaves it unpublished; with assets, `gh` creates a draft, uploads and publishes in separate, non-atomic requests. [Source: https://cli.github.com/manual/gh_release_create]
- `gh release edit <tag> --draft=false` publishes a draft. [Source: https://cli.github.com/manual/gh_release_edit]
- `/releases/latest/download/<asset>` downloads a manually uploaded asset of the latest release, so the asset name must be the same in every version. [Source: https://docs.github.com/en/repositories/releasing-projects-on-github/linking-to-releases]
- `make_latest` defaults to true for a newly published release; drafts and prereleases cannot be latest; `legacy` chooses by date and semantic version. [Source: https://docs.github.com/en/rest/releases/releases]
- The API's latest release is the newest non-draft, non-prerelease one by `created_at`, which is the commit date. [Source: https://docs.github.com/en/rest/releases/releases]
- Inference: another kind of release in the same repo (for example `seed-<sha>`) takes over `latest/download` if published without `--latest=false`; `tools/import_daily_cache.sh` passes it, and publishing the app with `--latest` states the intent. [Source: https://cli.github.com/manual/gh_release_create]
- Immutable releases lock the tag and the assets after publishing (title, notes, prerelease and latest stay editable) and generate a release attestation. [Source: https://docs.github.com/en/code-security/concepts/supply-chain-security/immutable-releases]
- With immutability, create a draft, attach all assets and then publish. [Source: https://docs.github.com/en/code-security/concepts/supply-chain-security/immutable-releases]
- Inference: enabling immutability on a repo whose seed releases replace assets with `gh release upload --clobber` would break that publishing step. [Source: https://docs.github.com/en/code-security/concepts/supply-chain-security/immutable-releases]
- `gh release verify <tag>` and `gh release verify-asset <tag> <file>` check an immutable release and a downloaded file against the attestation. [Source: https://docs.github.com/en/code-security/how-tos/secure-your-supply-chain/secure-your-dependencies/verify-release-integrity]

## One local command and the human steps
<!-- tags: topic=development-process; platform=macos; concern=security; keywords=automation, automatizar, release script, pipeline -->
- `codesign`, `notarytool`, `stapler`, `hdiutil`, `ditto` and `gh release` are command-line tools and can run from one build script. [Source: https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution]
- Human once: join the program, accept its agreements, create the certificate (Account Holder), create the API key or app-specific password and run `store-credentials`. [Source: https://developer.apple.com/help/account/certificates/create-developer-id-certificates]
- Scriptable per release (inference): build, sign inside out, verify, submit and wait, staple, make zip and dmg, sign, notarize and staple the dmg, checksum, create the draft with its assets. [Source: https://developer.apple.com/documentation/security/customizing-the-notarization-workflow]
- Left to a person (our judgment): reading the notary log warnings, trying the download on another Mac and publishing the draft. [Source: https://developer.apple.com/documentation/xcode/packaging-mac-software-for-distribution]

## Not confirmed
<!-- tags: topic=development-process; platform=macos; concern=compatibility; keywords=not confirmed, pendiente, gaps -->
- Whether the hardened runtime restricts a hardened process from running Apple's `clang` as a child, or the child from writing the dylib, was not found in a source; test it with a notarized build. [Source: https://developer.apple.com/documentation/security/hardened-runtime]
- Whether `dlopen` of the locally built dylib works in the notarized app with only `disable-library-validation` has not been tested. [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.disable-library-validation]
- Which extra Gatekeeper checks a disabled library validation triggers is not described. [Source: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.disable-library-validation]
- No Gatekeeper change specific to macOS 26 or 27 was found beyond the macOS 15 one; release notes were not read. [Source: https://developer.apple.com/news/?id=saqachfa]
- Whether a non-sandboxed updater's downloads get quarantined by default, and how a user-granted App Management permission behaves, was not confirmed. [Source: https://developer.apple.com/documentation/bundleresources/information-property-list/lsfilequarantineenabled]
- Whether `codesign` or the keychain prompts during an unattended run, and what API key role `notarytool` requires, was not confirmed. [Source: file:///Applications/Xcode.app/Contents/Developer/usr/share/man/man1/notarytool.1]
- Apple Developer Forums posts by Apple staff (threads 706442 and 724969) refused automated fetching and were not read. [Source: https://developer.apple.com/forums/thread/724969]
- Which release becomes latest if the one marked latest is deleted was not confirmed. [Source: https://docs.github.com/en/rest/releases/releases]
