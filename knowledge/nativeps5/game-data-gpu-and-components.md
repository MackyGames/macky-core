---
summary: nativeps5 on keeping the engine generic and game data out of the repository (per-game profiles, data-only patches, hash-only shader lists with a no-game-code proof), the player's prepare flow and its times, the GPU stack (AGC/Kyty to Vulkan to KosmicKrisp on Metal 4), measured performance, component repositories and licences
tier: advisory
last_verified: 2026-12-01
review_by: 2027-06-01
sources:
  - publisher: nativeps5 (README.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md
  - publisher: nativeps5 (games/README.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/games/README.md
  - publisher: nativeps5 (BUILDING.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/BUILDING.md
  - publisher: nativeps5 (docs/reference/architecture.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md
  - publisher: nativeps5 (docs/reference/memory.md)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/memory.md
  - publisher: nativeps5 (components.lock)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/components.lock
  - publisher: nativeps5 (NOTICE)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/NOTICE
  - publisher: nativeps5 (host/machine_guard.sh)
    url: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/host/machine_guard.sh
---

# Game data, GPU stack and components in nativeps5

> Facts only, from the umbrella repository at commit 1c99ed5. What macky-core should do with this
> is in `docs/nativeps5-estudio.md`.

## Generic engine, per-game profiles without game data
<!-- tags: topic=binary-translation,development-process; platform=macos; concern=licensing,privacy; keywords=game profile, game.tsv, schema.tsv, patches.py, data only, no game data, build id, lineage, privacy check, perfil por juego, sin datos del juego -->
- Everything game-specific lives in `games/<title id>/`; code reads the profile and never hard-codes a game, and a general fix is preferred over a profile row. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/games/README.md]
- A profile holds title IDs, versions, addresses, hashes, keys, counts and timings only; `scripts/check.sh` allows exactly the listed file names in a profile folder and rejects the rest. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/games/README.md]
- `game.tsv` is `key<TAB>value` rows typed by `games/schema.tsv` (identity, back end, environment deltas, forbidden values, lineage of each translated binary with its host address shift). [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/games/README.md]
- `patches.py` is data only (read with `ast.literal_eval`, never executed) and patches the translated binary, never the dump: each cut names a guest function entry, an offset, the asserted original word and the new word. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/games/README.md]
- The patch tool checks the embedded build ID, refuses any mismatch, patches a copy, re-signs it and writes a `.patches.json` sidecar. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/games/README.md]
- Per-title translate flags and runtime switches live in translator profiles (`profiles/<id>.json`) that can inherit an engine profile such as `profiles/engines/unity-ps5.json`. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/CHANGELOG.md]

## Shader lists and verified overrides
<!-- tags: topic=graphics; platform=macos; concern=performance,licensing; keywords=pipeline list, kyplst, shader cache, prepare, no game code proof, verified, sha256, metal overrides, gpu class, community list, lista de pipelines, lista comunitaria -->
- The shipped pipeline list (`pipelines.kyplst`) holds where each shader sits in the player's own executable (offset, size) plus strong hashes and pipeline state; no bytecode, SPIR-V, MSL, AIR or Metal binary. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/games/README.md#pipeline-lists]
- Every list is checked against the player's own copy of the game to prove no 64-byte piece of its code is inside, and committed with a `.verified` record. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#share-your-shader-list]
- `nps5 cache share` diffs the player's pipeline journals against the shipped list for their game version and writes only the new references as a contribution file. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#share-your-shader-list]
- Hand-made Metal shader replacements ship as keys and sha256 only; `nps5 cache prepare` regenerates the text on the player's Mac and keeps it only when it hashes to the listed value, per GPU class. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/games/README.md]

## Player flow and its cost
<!-- tags: topic=binary-translation,development-process; platform=macos; concern=performance,usability; keywords=prepare the game, nps5 build, cache prepare, fetch components, translation time, shader cache time, apfs compression, segment files, preparar el juego, tiempo de traducción -->
- The player clones one repository; a script clones the three component repositories at tags and commits pinned in `components.lock` and refuses a tag that points elsewhere. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/BUILDING.md#1-lay-out-the-workspace]
- Building the components takes about 40 minutes; translating ASTRO BOT with `nps5 build -j 4` about 11 minutes and several GB of scratch. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#how-to-play]
- The first start after an install or update rebuilds the shader cache behind a loading card: 16-18 minutes for ASTRO BOT and about 10 minutes for SAROS from an empty cache. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#performance]
- The dump stays read-only; big files can be stored with APFS transparent compression, and files over 2 GiB become `<name>.nps5seg/` folders of 1 GiB pieces that the runtime serves as the original file. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#save-disk-space-pack-a-title]
- The process ends itself with exit code 86 above a memory limit of 37/48 of physical RAM, which is never raised to make a scene pass, because swapping a 9-20 GB title takes the window server down. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/memory.md#the-self-limit]
- A background guard deprioritises builds under memory pressure, kills with SIGKILL (never SIGSTOP, which can stall WindowServer) and holds new runs while load or swap is high. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/host/machine_guard.sh]

## GPU stack and measured performance
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=agc, gnm, rdna, spir-v, kyty, anyps5, vulkan, kosmickrisp, mesa, metal 4, metalfx, frame rate, back end comparison, pila gráfica, rendimiento medido -->
- Two GPU back ends exist, chosen per title: AnyPS5's AGC driver with an RDNA to SPIR-V recompiler, or Kyty's command processor and renderer as `kyty_gpu.dylib`; both draw through Vulkan on KosmicKrisp (Mesa) on Metal 4. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md]
- Measured on the same title and session, Kyty ran the title screen at 28.8 fps against 8.0 fps and 11.5 against 16.5 GiB, which decided the back end. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#3-gpu-back-ends]
- KosmicKrisp turns SPIR-V into NIR and then MSL text for Apple's compiler; a segmented Metal 4 pipeline archive cut warm compile time of one scene from 25.0 to 0.42 s. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#4-kosmickrisp-vulkan-on-metal-4]
- ASTRO BOT runs about 30 fps on the world map and 15-17 fps in its heaviest level on an M4 Pro with MetalFX from 720p, below the console; a Unity title runs about 88-115 fps. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/README.md#performance]
- Scenes are bound by the GPU (resolution or shaders), by CPU draw preparation in the back end, or by memory; the translated guest code is not the bound in any listed scene. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/docs/reference/architecture.md#5-what-bounds-a-frame]

## Components and licences
<!-- tags: topic=binary-translation; platform=macos; concern=licensing; keywords=gpl-2.0-only, mit, ps4recomp, kytyps5, anyps5, kosmickrisp, nativeps5-recomp, nativeps5-kyty, nativeps5-anyps5, astrohybrid, licencias, componentes -->
- The umbrella repository and its three forks are GPL-2.0-only; only the KosmicKrisp patch folder is MIT, like Mesa. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/NOTICE]
- nativeps5-recomp (translator, runtime, packager) forks PS4Recomp; nativeps5-kyty forks KytyPS5 with the AstroHybrid patch series; nativeps5-anyps5 forks AnyPS5 (system libraries, AGC driver). [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/components.lock]
- The AstroHybrid source repository carries no licence, so only its GPL-derived Kyty patches were reused and the rest was read for ideas only. [nativeps5: https://github.com/computerguy526/nativeps5/blob/1c99ed5cca1bc5448ff9339868ad1564e7dd5f5c/NOTICE]
