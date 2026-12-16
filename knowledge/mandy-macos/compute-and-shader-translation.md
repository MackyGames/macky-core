---
summary: Mandy-MacOS (VIa) December 2026 compute and shader-translation changes - hoisting the clamp kernels of indirect dispatches in a barrier-free compute stretch behind one memory barrier, the segment census that measures it, and the RDNA to SPIR-V translator fork flags --exec-elide, --exec-structured and --legacy-mul-lite for wave64 emulation
tier: advisory
last_verified: 2026-12-15
review_by: 2027-06-15
sources:
  - publisher: Mandy-MacOS (metal/src/mtl_queue.mm)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/metal/src/mtl_queue.mm
  - publisher: Mandy-MacOS (shaders_vk/translator-fork/ORIGIN.md)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaders_vk/translator-fork/ORIGIN.md
  - publisher: Mandy-MacOS (shaders_vk/translator-fork/tools/rdna2spirv.py)
    url: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaders_vk/translator-fork/tools/rdna2spirv.py
---

# Compute prepass hoisting and translator flags in Mandy-MacOS (VIa)

> Facts only, from ProjectLeonida/Mandy-MacOS `main` at 2949752 (2026-12-13, GPL-3.0). Nothing was
> built or run here; no speed figures are published for these changes. Project context is in
> `bindless-misses-and-title-textures.md`.

## Clamp prepasses hoisted out of a compute stretch
<!-- tags: topic=graphics; platform=macos; concern=performance; keywords=indirect dispatch, dispatchThreadgroupsWithIndirectBuffer, clamp kernel, memory barrier, compute encoder, prepass hoist, ExecuteIndirect, despacho indirecto -->
- Each indirect dispatch is preceded by a clamp kernel and a memory barrier; with `GTA6RT_METAL_PREPASS_HOIST` (on by default since 2949752; `=0` off) the clamps of all indirect dispatches in one barrier-free compute stretch run together before a single barrier. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/metal/src/mtl_queue.mm#L1940-L1941] [Mandy-MacOS 2949752: https://github.com/ProjectLeonida/Mandy-MacOS/commit/294975295ea3c9968d079a01f6ac1bc280157a2b]
- Stretches with a single indirect dispatch are left alone, and the hoist falls back on an unknown command or while timing is active; it logs stretches hoisted, clamps hoisted and barriers saved every 10 s. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/metal/src/mtl_queue.mm#L1962-L1963]
- It landed behind an off switch first, with a test that checks hoist on and off give the same results and that a runaway count is still clamped, before it was turned on. [Mandy-MacOS 0d925c7: https://github.com/ProjectLeonida/Mandy-MacOS/commit/0d925c79251e8108dbadc6692df229f543a63d54] [Mandy-MacOS 05ddaab: https://github.com/ProjectLeonida/Mandy-MacOS/commit/05ddaab6ee4fc47b3583386c550cd59c876649ca]
- `GTA6RT_METAL_SEGMENT_CENSUS=1` (log only) reports every 10 s the barrier-free compute stretches (dispatches and indirect dispatches per stretch, what ended each one) and the title barriers per command list, to size the win before changing anything. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/metal/src/mtl_queue.mm#L1832-L1834]

## RDNA to SPIR-V translator fork flags
<!-- tags: topic=graphics; platform=any; concern=performance,quality; keywords=rdna2, gfx10, spir-v, wave64 emulation, EXEC mask, v_mul_legacy_f32, denormal, translator flags, traductor de sombreadores -->
- The translator fork is byte-identical to the corpus translator without its new flags; every flag is off by default and acts only under `--wave64-emulate`. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaders_vk/translator-fork/ORIGIN.md#L13-L17]
- `--exec-elide`: in compute and mesh shaders with whole-wave workgroups, an instruction proven to run with EXEC full (from entry until the first narrowing write, or after EXEC is set back to all ones) writes its VGPRs directly and reads EXEC as all ones; an EXEC write the dataflow does not model leaves the shader as it was. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaders_vk/translator-fork/ORIGIN.md#L31]
- `--exec-structured`: runs of lane-local VALU instructions are emitted as direct stores behind one `if (active)` branch instead of one `exec ? new : old` select per write; runs break at readlane, DPP, mbcnt, permlane, compares, carry-out ops, m0-indexed moves and any EXEC write. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaders_vk/translator-fork/ORIGIN.md#L32]
- `--legacy-mul-lite`: `v_mul/mad/mac_legacy_f32` become `select(x * y, 0, x == 0 || y == 0)`, because the exact path's denormal flushes turn into several branches in the Metal compiler; it is exact for non-denormal operands, keeps `0 * inf` and `0 * NaN` at 0, and leaves denormals to the device. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaders_vk/translator-fork/ORIGIN.md#L33] [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaders_vk/translator-fork/tools/rdna2spirv.py#L6961]
- Each flag leaves an entry in the translation index (`exec_elided`, `exec_structured`, `legacy_mul_lite`), so a cache can tell which shaders it changed. [Mandy-MacOS: https://github.com/ProjectLeonida/Mandy-MacOS/blob/294975295ea3c9968d079a01f6ac1bc280157a2b/shaders_vk/translator-fork/ORIGIN.md#L31-L33]
