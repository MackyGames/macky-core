---
summary: Ghidra 12.1.4 on Apple Silicon: missing native decompiler, x86_64 Makefile trap, arm64 build, heap variable and project path limits
tier: proven
last_verified: 2026-12-02
review_by: 2027-06-02
sources:
  - publisher: Ghidra 12.1.4 decompiler Makefile
    url: https://github.com/NationalSecurityAgency/ghidra
  - publisher: macky-core tools/ghidra measurements
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tools/README.md
---

# Ghidra on Apple Silicon

## Native decompiler
<!-- tags: topic=reverse-engineering; platform=macos; concern=performance,compatibility; keywords=ghidra, apple silicon, arm64, rosetta, decompile, ghidra_opt, makefile -->
- **The 12.1.4 release ships no macOS decompiler**; without it every function fails to decompile. 2026-11-12
- **Plain `make ghidra_opt` builds x86_64 on any Mac:** the Makefile sets `ARCH_TYPE=-arch x86_64` on Darwin, so a binary placed in `os/mac_arm_64` runs under Rosetta. Check with `lipo -archs`, not the folder name. 2026-12-02
- **Build it with `tools/ghidra/build_decompiler.sh <ghidra_dir>`**: it overrides `ARCH_TYPE` and `ADDITIONAL_FLAGS` on the make command line and edits no source. 2026-12-02
- **Measured (M4 Pro, 3000 functions of Sims2EP9, 3 alternating runs):** median 53.7 s x86_64, 33.1 s arm64; output byte-identical. 2026-12-02

## Headless limits
<!-- tags: topic=reverse-engineering; platform=macos; concern=compatibility; keywords=ghidra headless, GHIDRA_HEADLESS_MAXMEM, MAXMEM, project path -->
- **`MAXMEM` is ignored by the Ghidra 12 headless script; use `GHIDRA_HEADLESS_MAXMEM`** (default 2G). 2026-12-02
- **Projects under a folder whose name starts with a dot are rejected.** 2026-12-02
