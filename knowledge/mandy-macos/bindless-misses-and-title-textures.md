---
summary: How Mandy-MacOS (VIa) finds texture descriptors (T#) it never saw - a GPU-side miss ring patched into pixel shaders that records missed bindless T# words, a CPU scan of title memory for T# tables, a diagnostic record locator - and how it keeps those textures filled - DirectStorage writes reported through title write hooks, a 500 ms retry of unfilled textures, and protection of GPU-fed textures from retirement and eviction
tier: advisory
last_verified: 2026-12-15
review_by: 2027-06-15
sources:
  - publisher: Mandy-MacOS (shaderc_msl/tools/missring.py)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaderc_msl/tools/missring.py
  - publisher: Mandy-MacOS (d3d12_metal/shims/tsharp_scan.h)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/tsharp_scan.h
  - publisher: Mandy-MacOS (d3d12_metal/shims/record_locate.h)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/record_locate.h
  - publisher: Mandy-MacOS (d3d12_metal/shims/title_write_hooks.h)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/title_write_hooks.h
  - publisher: Mandy-MacOS (shims_gdk/src/dstorage.cpp)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shims_gdk/src/dstorage.cpp
  - publisher: Mandy-MacOS (d3d12_metal/shims/d3d12_metal_device.cpp)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/d3d12_metal_device.cpp
  - publisher: Mandy-MacOS (d3d12_metal_device.cpp, branch r119-evict)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/7e35af099642cba35115cbbfa52a97413946710a/d3d12_metal/shims/d3d12_metal_device.cpp
  - publisher: Mandy-MacOS (README.md)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/README.md
---

# Bindless misses and title textures in Mandy-MacOS (VIa)

> Facts only, from ProjectLeonida/Mandy-MacOS `main` at 2949752 (2026-12-13, GPL-3.0) and branch
> `r119-evict` at 7e35af0. The project calls itself VIa: a native macOS host for an Xbox Series build
> that runs the game's x86-64 code under Rosetta 2 and draws through Metal, at about 2 fps in the world.
> Nothing was built or run here. A T# is an RDNA image descriptor (8 dwords).

## Context
<!-- tags: topic=graphics; platform=macos; concern=compatibility; keywords=VIa, Mandy, rosetta 2, xbox series, d3d12 to metal, T#, image descriptor, contexto -->
- VIa runs the game's own x86-64 executable unchanged under Rosetta 2 and supplies the console around it; on its one test Mac it reaches the world at about 2 fps, and runs end 1-3 minutes in on memory guards. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/README.md#L1-L25]

## GPU-side miss ring
<!-- tags: topic=graphics; platform=macos; concern=quality,compatibility; keywords=bindless, miss ring, _mring, atomic_uint, T# words, descriptor feedback, GPU to CPU feedback, MSL patch, anillo de fallos -->
- Some pixel shaders read T# words from constant data the GPU wrote, which the CPU never sees; `missring.py` rebuilds those shaders' MSL so every 8-word bindless image lookup that misses (falls back to the default RGBA8 image) records the 8 T# words into a ring buffer. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaderc_msl/tools/missring.py#L2-L8]
- Only the first active lane of a SIMD group writes, only on the miss path, and a hash dedupe table makes one record per distinct word set until the reader clears it. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaderc_msl/tools/missring.py#L22-L27]
- In production mode the patched `main0` takes `device atomic_uint* _mring [[buffer(N)]]`; the layer recognises the name by reflection and binds its own 16 KiB `MissRing` (a pipeline with the binding but no ring gets a scratch buffer): words 0-4 are counters and magic, 16-2063 the dedupe table (cleared at most once a second), then 225 records of 9 words. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaderc_msl/tools/missring.py#L29-L37]
- `GTA6RT_METAL_MISS_FEED=1` turns the production chain on: the ring, feeding missed T#s to the orphan-texture path, protection of fed textures, and a 16 GB T# fill budget instead of 3 GB. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/d3d12_metal_device.cpp#L1605-L1609]
- The debug variant writes buffer index 30, which is bound only with `GTA6RT_METAL_GPU_DEBUG=1`, and its rows are kept out of the default overlays so a normal run never writes through a null buffer. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaderc_msl/tools/missring.py#L39-L43]

## CPU scan of title memory for T# tables
<!-- tags: topic=graphics; platform=macos; concern=quality,performance; keywords=tsharp scan, title memory, T# table, discovery thread, fault-guarded read, record locate, escaneo de memoria -->
- `GTA6RT_METAL_TSHARP_SCAN` (on by default since dbd8a4e) finds the same T#s without shader rows by reading title memory on two threads of its own, never the present thread. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/tsharp_scan.h#L21-L28] [Mandy-MacOS dbd8a4e: https://github.com/ProjectLeonida/Mandy-MacOS/commit/dbd8a4eb948a6e054da15afbfa982b9228b452c9]
- Discovery runs at world entry and every 10 s, walking title ranges (alias windows left out) in 32-byte steps for runs of 8+ consecutive T#s that decode, capped at 1 GB and 2 s a pass and resuming where it stopped; the runs are kept as merged regions up to 64 MB. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/tsharp_scan.h#L23-L26]
- Maintenance rereads only those regions every 500 ms and feeds each T# for which the layer holds no image entry. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/tsharp_scan.h#L27-L28]
- `GTA6RT_METAL_RECORD_LOCATE=1` is diagnostic only: it scans title memory through fault-guarded copies for the word sets the ring collected and logs which allocation holds each hit, whether it is a T# array and whether a GPU command wrote it. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/record_locate.h#L19-L25]

## Keeping fed textures filled
<!-- tags: topic=graphics; platform=macos; concern=quality; keywords=DirectStorage, page destination, title write hook, stale texture, retry timer, eviction, overlap retirement, texturas sin llenar -->
- With `GTA6RT_METAL_TITLE_WRITE_HOOKS=1` the GDK shims report the title memory they write (DirectStorage completions, pages written by physical page number); the texture refresh marks textures over those ranges stale and rechecks the ones waiting for readable memory. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/title_write_hooks.h#L14-L17]
- Reports only append to a coalesced range list under a short lock; the refresh pass takes the whole list. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/title_write_hooks.h#L16-L17]
- When a hook is installed, a DirectStorage read into title memory goes through a private chunk of up to 1 MiB and the hook, so pages the layer keeps read-only are opened and pinned first. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shims_gdk/src/dstorage.cpp#L665-L691]
- A kernel `pread` into title pages that wait for their first touch fails, so a failed read is retried once after committing the range. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shims_gdk/src/dstorage.cpp#L665-L667]
- A title texture that is stale, never filled and not mapped is probed again at most every 500 ms (`GTA6RT_METAL_TITLE_WANTED_RETRY_MS`, default 500 since c66bf89; 0 off) instead of waiting for the next retry of all textures. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/d3d12_metal_device.cpp#L15902-L15903] [Mandy-MacOS c66bf89: https://github.com/ProjectLeonida/Mandy-MacOS/commit/c66bf8937166059ef8c71c61479de1f4d3abbfbc]
- A texture made or bound for a GPU-reported T# is kept when a newer overlapping texture would retire it (on under the miss feed; `GTA6RT_METAL_MISS_RING_PROTECT=0` turns it off). [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/d3d12_metal/shims/d3d12_metal_device.cpp#L1624-L1625]
- On `r119-evict`, fed copies are also kept out of memory eviction (`GTA6RT_METAL_TITLE_EVICT_FED=1` evicts them): no console heap names them, so only a stamp would bring one back and its surface would show the fallback until then. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/7e35af099642cba35115cbbfa52a97413946710a/d3d12_metal/shims/d3d12_metal_device.cpp#L14957-L14965]
