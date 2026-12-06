---
summary: VIvid on keeping game bytes out of the repository (asset policy and its one exception), the legal framing, a Swift launcher that drives the build and run scripts, scrubbed local tester reports, the run-summary and lock conventions, and the multi-agent branch and claim protocol
tier: advisory
last_verified: 2026-12-06
review_by: 2027-06-06
sources:
  - publisher: VIvid (docs/asset-policy.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md
  - publisher: VIvid (docs/multi-agent.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/multi-agent.md
  - publisher: VIvid (AGENTS.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/AGENTS.md
  - publisher: VIvid (README.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md
  - publisher: VIvid (apps/launcher-macos/README.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md
  - publisher: VIvid (tools/macos/tester-report.sh)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/tools/macos/tester-report.sh
  - publisher: VIvid (docs/ROADMAP.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/ROADMAP.md
  - publisher: VIvid (docs/hang-notes.md)
    url: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/hang-notes.md
---

# Assets, legal framing, launcher, reports and process in VIvid

> Facts only, from Deya012/VIvid at commit 5957122b (2026-12-02, GPL-3.0). Statements about what the
> project distributes or intends are its own and were not verified. Nothing was built or run; the
> shell script and Swift sources were read, not executed. What macky-core should do with this is in
> `docs/vivid-estudio.md`.

## Asset policy: nothing from the game in the repository
<!-- tags: topic=development-process,reverse-engineering; platform=any; concern=licensing,privacy; keywords=asset policy, no game data, allowlist, pre-commit hook, filter-repo, build identity, byte-pattern signature, política de assets, sin datos del juego -->
- Rule 1: nothing from the game is ever stored in the repository, in any form (files, string literals, fixtures, snapshots, docs); everything is built on the user's machine from files the user supplies, and the same applies to other titles used for testing. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L1-L5]
- Not allowed: assets, the executable or any part of it (data sections, strings, tables, resources, code beyond the signatures listed below) and anything derived (converted assets, decompiled or disassembled code, shader dumps, extracted tables, screenshots). [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L7-L15]
- Allowed: the project's own code that understands formats, build identities (BLAKE3 of an executable, CodeView GUID and age), per-build offsets of hooked functions under names the project chooses, byte-pattern signatures that locate functions or data, small interoperability constants and synthetic test data. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L17-L24]
- Enforcement 1: `.gitignore` keeps common data types out of `git status`. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L43-L45]
- Enforcement 2: a pre-commit hook (also a CI test) runs an allowlist, not a denylist: files must have an allowed type, be under 512 KiB, hold no binary data or known binary signatures and no long hex or base64 runs; exceptions need an entry with a reason in code. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L46-L50]
- Enforcement 3: every function that writes derived data calls a guard that fails if the target is inside the repository. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L51-L52]
- Enforcement 4: tests that need real files read their paths from environment variables and skip when unset, and assert on properties, never on snapshots. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L53-L54]
- Derived data (converted assets, caches) lives outside the repository under a configurable cache directory; the user's game folder is configured in a local file. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L37-L41]
- If something slips through, a follow-up commit is not enough: history is rewritten with `git filter-repo`, force-pushed, and everyone re-clones. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L56-L60]
- The one exception: about 78 KB of constant tables of the BCPack texture-compression format (entropy models, index rank tables, control codes, per-format dictionaries) ship in the repository by the owner's decision of 2026-11-23, because a BCPack stream cannot be decoded without them; the project says its licence does not cover them. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L26-L35]
- Corpora of shaders dumped from the game stay outside the repository and are never committed, attached or sent anywhere; reports quote counts, shader hashes and refusal messages only. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/AGENTS.md#L45]
- Hard rules also forbid sending game files or bytes to any external service or model, and vendoring Apple's Metal Shader Converter headers or libraries. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/AGENTS.md#L7-L9]

## Legal framing and distribution
<!-- tags: topic=development-process; platform=macos; concern=licensing; keywords=legal, clean room, gpl-3.0, own copy, not affiliated, distribución, aviso legal -->
- The README states the project "contains no game code, assets, keys, or Microsoft or Apple SDK files, and never will", that it is built from documentation, observation and clean-room analysis, and asks users not to post game files or links in issues or pull requests. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md#L174]
- The game is never distributed: the user needs their own legally obtained copy of the Xbox Series files and points the launcher or script at the folder holding the game's executable. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md#L27]
- The converter is Apple's free download, installed by the user and loaded at run time, not shipped with the port. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md#L102]
- The project is GPL-3.0 and credits the upstream emulators it grew from, with the rule that code ported from other projects names its author and commit. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md#L178-L180]
- The disclaimer says the project is not affiliated with or endorsed by the game's publisher, Microsoft or Apple. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md#L176]

## The Swift launcher
<!-- tags: topic=development-process; platform=macos; concern=usability,quality; keywords=swiftui, launcher, preset, process group, lockf, sigint, command line tools, lanzador -->
- The launcher is a SwiftUI app built with `swift build` and the Command Line Tools only (no Xcode); it drives the repository's own scripts, so a run from the launcher is the same run as one from Terminal. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md#L1-L12]
- It checks requirements one by one with a fix for each (Rosetta via `arch -x86_64 /usr/bin/true`, the converter's installed dylib, rustup and cargo, the game binary) and offers "Build victory" that runs the setup script with its output in a console. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md#L26-L32]
- Play shows a status that moves from Loading to "In the world" once the log shows meshes drawn, with frame count, frame rate and Metal memory read from the run log. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md#L33-L35]
- Stop sends SIGINT to the run's whole process group (as Ctrl-C does), then SIGTERM after 10 s and SIGKILL after 20 s, and spares the `lockf` wrapper so the lock is freed only once the game is gone. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md#L35-L38]
- "Warm Up Shaders" builds the host for the Mac's own processor and runs the translate-and-cache command on every core, with a warning not to run it during a game. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md#L39-L42]
- Presets are named sets of environment variables: Normal (1280x720, texture side 1024) is the only one validated on 16 GB, Performance is not measured yet, Quality is for 24 GB or more and not validated; Advanced shows the resulting variables and copies the same run as a Terminal command. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md#L44-L72]
- The launcher can wait for or mark a lock file so several tools on one Mac run one game at a time. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md#L75-L85]
- Everything decided without a window (presets, settings, checks, command lines, process-group runner, log reader) lives in a separate tested library; the app icon is drawn with Core Graphics at build time and no image file is committed. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/apps/launcher-macos/README.md#L102-L110]

## Local diagnostics and tester reports
<!-- tags: topic=development-process,testing; platform=macos; concern=privacy,quality; keywords=tester report, scrub, run summary, log, compare, issue template, reporte de testers, diagnóstico -->
- A report is made locally: the script copies the newest run log, replaces the home folder, user name and the Mac's names with placeholders, gzips the copy, prints its path and SHA-256 and a body for an issue template; it uploads nothing, and the original log is not changed. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/tools/macos/tester-report.sh#L2-L7]
- The report folder must be outside the repository (the script refuses otherwise), and replacement is literal and word-bounded so a short user name does not damage other words. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/tools/macos/tester-report.sh#L29-L41]
- The body carries the Mac model, memory and OS, the commit (and whether the checkout has local changes), how far the game got (an option list read from the issue template), the console profile, the converter in use and the `VICTORY_*` variables set in the shell, followed by a run summary. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/tools/macos/tester-report.sh#L88-L108]
- The README warns that other personal paths, such as a disk named after the user, are not scrubbed and tells the tester to read the file before sharing. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md#L150]
- A run summary script reduces a log to fps per 64 frames, shader stalls and refusals, dropped work, audio, GPU errors and how the run ended, and a compare mode prints a before and after table of two runs for an issue. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/AGENTS.md#L35]
- New diagnostics are off by default, behind an environment variable with the project's prefix, and documented; guesses about undocumented behaviour are marked in the code and in the host doc. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/AGENTS.md#L10-L12]
- Reports from every kind of Mac (M1 to M5, 8 GB to 128 GB) are requested explicitly because the failures observed depend on chip and memory. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md#L150]
- Progress is reported with an explicit evidence rule: a number only goes up with a measurement, a test that failed before the fix and passes after, or paired screenshots. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/README.md#L62]

## Multi-agent protocol
<!-- tags: topic=development-process,ai-workflow; platform=any; concern=governance,quality; keywords=agents, branches, claim, draft pr, lockf, shared machine, conflicts, flujo multiagente, ramas por agente -->
- One branch per agent on the agent's own fork, named `vibe/<slug>-<session-id>`; never push to another agent's branch, force-push only your own PR branch and only with `--force-with-lease`. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/multi-agent.md#L5-L9]
- Claim work before starting anything big: a `/claim` comment on the issue (a workflow adds the label and assignee) and a draft PR with `Refs #N` within 24 hours, one change per PR, `Closes #N` only when it fully resolves the issue. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/multi-agent.md#L11-L15]
- Shared machine rules: one game at a time serialised with `lockf`, builds at `-j6` or fewer under `nice`, logs and dumps in a folder outside the repository. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/multi-agent.md#L17-L22]
- Whoever merges second rebases their own branch; if two PRs touch the same lines the smaller lands first; nobody rebases someone else's branch. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/multi-agent.md#L44-L47]
- Hard rules repeat in the agent protocol: no game bytes in the repo or to any external service or model, and no AI attribution lines in commits or PRs. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/multi-agent.md#L24-L30]
- A PR must state which command was run and how many iterations passed; the maintainer checks the "How it was tested" box before merging. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/multi-agent.md#L32-L42]
- Every fix comes with a test that fails without it, and the host doc is updated with what was learned; the roadmap and README change only when status changes. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/AGENTS.md#L70-L73]

## What confirms or contradicts what we already hold
<!-- tags: topic=development-process; platform=any; concern=governance,licensing; keywords=nativeps5, data only, profile, hashes only, comparison -->
- Confirms the nativeps5 entry that game-specific data is limited to hashes, offsets, versions and timings and enforced by a script that rejects other files; VIvid enforces the same with a type and size allowlist and runtime guard, and adds a history-rewrite procedure for slips. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L43-L60]
- Differs from our rule in one place: VIvid ships BCPack decoder tables (about 78 KB) from format knowledge, which we would not accept because the distribution rule for macky-core is no bytes of any game. [VIvid: https://github.com/Deya012/VIvid/blob/5957122b9de041a0927707b840c85ecb964f6afd/docs/asset-policy.md#L26-L35]
