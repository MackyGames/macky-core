# Direct3D 9 gaps in `macky-core`

Inventory of what is missing in our D3D9 implementation (bridge `x86_d3d9_bridge.cpp` + `MetalBackend` + shader translator) for the fidelity of *The Sims 2* (first), *NFS Underground 2*, *Zoo Tycoon 2* and *Prince of Persia*. It is used to move the batches onto the [KANBAN.md](../KANBAN.md) board; this document does not change code.

## Audit 2026-12-02 (Ghidra on Sims 2)

**In short**

- No large visual gap proven in the logs remains. The two `retratos2` runs end with 0 untranslated shaders and 0 draws outside Metal. That does not prove that every pixel is correct.
- What is missing is mostly **speed** (`ProcessVertices`, textures, buffers) and **confirming two fixes in the app**.
- Our bench does not measure any of that yet. That is why batch 1 is measuring.

Tags: **[V]** verified in the exe, a log or the code. **[H]** hypothesis. **[App]** can only be confirmed by playing.
Code read at `e8ea132`. Addresses from the `Sims2EP9.exe` decompilation. Paths: `bridge` = `src/x86_recomp/x86_d3d9_bridge.cpp`, `shims` = `src/x86_recomp/x86_shims_dx.cpp`, `mb` = `src/render_core/metal_backend.mm`.

### 1. What the game really uses

From `/tmp/sims2_retratos2_ref.log` (4,342 frames, the longest sample with `MACKY_TRACE_STATES`) unless stated otherwise.

| Topic | What was seen | Do we do it? |
|---|---|---|
| Draw mix (sample of 17,458) | 43 % fixed function without shaders; 24 % vs_2_0 + ps_1_1; 15 % vs_2_0 + ps_2_0; 11 % vs_1_1 + ps_1_1; 6 % vs_1_1 without PS | Yes, all five pairs |
| Lighting | `LIGHTING` changes 161,113 times; `SPECULARENABLE`, `LOCALVIEWER` and `NORMALIZENORMALS` at 0 and 1. Fixed material sources: ambient 0, diffuse 1, specular 2, emissive 0 | Yes |
| Texgen | `TCI` 0x20000 (camera-space position) and 0x30000 (reflection) | Yes; cube in fixed function since `fb712c9` |
| Texture matrix | `TEXTURETRANSFORMFLAGS` 0, 2, 3, 0x104 (4 + projected); 0x100 in `retratos2_gpu` | Yes; projected since `28bed9a`, [App] |
| Per-stage operations | stages 0–2: 1, 2, 4, 5, 7, 13, 25; `RESULTARG` = TEMP; TFACTOR and TEMP arguments | Yes. `MULTIPLYADD` (25) = a1·a2 + a0 (`basic.metal:497`) |
| Fog, bump, wrap, clip planes, points, MRT, sRGB, MSAA | Only set to the default value, once | Not needed in these scenes. ST-02 and ST-05 drop in priority |
| Filters | linear, anisotropic 16, `MIPMAPLODBIAS` = -0.2 | Yes |
| Formats in stage 0 | A8 5,117, DXT3 5,047, A8R8G8B8 4,624, no texture 1,396, DXT1 1,103, A4R4G4B4 99, R8G8B8 63, X8R8G8B8 9 | They look right; A8, A4R4G4B4 and R8G8B8 are converted on the CPU (N-06) |
| State calls | 3.96 M `SetRenderState` + 4.16 M `SetTextureStageState` + 1.96 M `SetSamplerState` = 10.07 M in 4,342 frames, about 2,300 per frame | We discard the ones that repeat a value (`bridge:4926`, `5002`, `5017`) |
| Buffers | pool 1 (MANAGED), usage 0x10 (SOFTWAREPROCESSING) | See N-04 |
| Device | `behavior=0x180` (MIXED + DISABLE_DRIVER_MANAGEMENT), depth 75, 1 back buffer, no MSAA | Yes |
| Format queries | 65 different formats refused; in `retratos_ref`, R32F with filtering requested 15 times | See N-07 |

The engine **already filters** repeated states before calling the device (`0x6b8570`, `0x6b7780` compare against their copy). Removing redundancy on our side would gain little [V].

The class with vtable `0x1208a88` (125 methods) imitates `IDirect3DDevice9` internally and draws in software [V: constructors `0x6a79e0`, `0x6aaf20`]. Its `ProcessVertices` (`0x6a98f0`, `0x6a9b40`) is not evidence of what the normal path does [H: it is only used with `forceSoftwareDevice`].

### 2. Our answers that change the game's path

| Answer | What the game does | Status |
|---|---|---|
| `DevCaps` HWTRANSFORMANDLIGHT, directional and point lights, `MaxVertexIndex` ≥ 0xFFFF, `MaxStreamStride` ≥ 0xFC | If one fails, it forces software vertices (`0x6b25ba`) | We comply: stride 255 [V] |
| VS and PS version | Sets its own limits: PS 8, 32 or 224 constants (`0x6b25ba`) | vs_3_0 / ps_3_0 [V] |
| `ValidateDevice` and test draw | Any result other than 0 discards the shader (`0x6b730a`) | Answers OK except for an untranslatable shader [V] |
| Test `ProcessVertices` | 1 vertex into a VB of 0x400 bytes. If it fails, the material is discarded (`0x6b8370` → `0xf57c90`) | Case (b) |
| Real `ProcessVertices` | If it fails, it **throws an exception** (`0x6a48b0`) | Today it only answers with an error in rare cases [V] |
| `GetAvailableTextureMem` and creating until exhausted | At startup it creates 4,096+ textures and 4,096+ RTs until `OUTOFVIDEOMEMORY` | Cap of 2,047 MB; `Graphics Rules.sgr` ends up at 2,048 [V] |

#### Case (a): why did advertising 8192 constants lower the speed?

**Short answer:** the game does read the value, but it reads it with software turned off. There we always answered 256. We found no game path that changes between 256 and 8192. The cause of the drop remains unproven.

Checked in the disassembly of the `dev-copy` `Sims2EP9.exe`, counting the `push` instructions. That is the exe of the Ghidra project; the `retail_sp9` one is a different file.

**What the game does with the MIXED device (`behavior=0x180`)**

| Step | Address | Where it ends up | With `4989807` | Now |
|---|---|---|---|---|
| Software on, asks for the caps | `0x6b2b1b`, `0x6b2b50` | object + 0x598; the value at 0x660 | 8192, clipped to 1024 | 256 |
| Software off, asks for the caps | `0x6b2b98`, `0x6b2bce` | stack `esp+0xd8`, copy at object + 0x468 | 256 | 256 |
| Reads the value from the stack | `0x6b2e01` (`esp+0x1a0` = 0xd8 + 200) | field 0x748 = index 0x10 | 256 | 256 |
| Software limit | `0x6b2e92` | field 0x74c = index 0x11 | fixed 1024 | fixed 1024 |

- [V] The two conflicting claims were each half true: index 0x10 comes from our caps (hardware); index 0x11 is the fixed 1024 (software). The "there is no reader" claim is corrected.
- [V] `0x6b2bd1` is the return address of the caps call with software **off**. The copy with software on does not go through the stack on this path.
- [V] `0x6b0b40` only lowers whatever exceeds 1024; it does not raise the 256.
- [V] If the device were software only (`0x20`, `0x6b2a60`), the stack copy would be the software one, but 0x6fe stays at 0 and 0x748 is not written (`0x6b2dd4`). That is not the case for this game.

**Who uses the indices.** Only `0xf38750` asks for them with a number written in the code; it is slot +0x20 of the table `0x12c44a0`. Indices computed in registers cannot be ruled out by searching. It is called by `0xf59890`:

| Call | What it validates | `param_4` | Index | Limit |
|---|---|---|---|---|
| `0xf5a258` | preprocessing program | fixed 0 (`0xf5a24c`) | 0x11 | 1024 |
| `0xf5a350` | vertex program | byte +6 of the pass | 0x10 if 1, 0x11 if 0 | 256 or 1024 |
| `0xf5a6cd` | pixel program | byte +6 of the pass | 0x10 or 0x11 | 256 or 1024 |

- [V] Byte +6 says "this pass uses hardware": device flag 0 (`0xf59a8a`), or byte +7 of the program description if there is one (`0xf59a7d`).
- [V] Decision: if the program asks for more constants than the limit, validation fails (`0xf387a9`) and the pass is discarded. The other two pairs (0x12/0x13 and 0x14/0x15) are integer and boolean constants.
- [V] Preprocessing only requires flag 3 (0x6ff), which is 1 with a MIXED or software device (`0x6b2c55`). It does not depend on our 256.
- [V] 0x660 (the only place the 8192 reaches): no direct access. The stored caps come out through `0x6afe00` and `0x6afe30`; I searched by bytes for reads of +200 less than 160 bytes from a call to those slots (+0x60, +0x5c) and there is none that looks like caps. I also searched for +200 reads after `GetDeviceCaps` with a stack buffer: in the graphics layer, only `0x6b2e01`.
- [H] One gap remains: that someone stores the pointer and reads it far away. That reader would see 1024 instead of 256.

**Build history (corrected)**

- [H] The fast build was `7c26942` (according to the session that measured; I could not check it). It did not have `a8631f2`.
- [H] `/tmp/sims2_live.log` (22:40) is from that build, **not** later than the revert (same source; the log carries no hash). [V] It has 38 `slot85` failures. If it is that build, it advertised 256 and already reached `ProcessVertices`.
- [V] `d6a089f` = `7c26942` + main (`b054fa8`): it adds 4 code commits without isolating them, `fb712c9`, `28bed9a`, `a6e5bc5` and `4989807` (`git log 7c26942..d6a089f`). The 8192 bank is only part of `4989807`.
- [V] `92f5452` removed only the cap answer. The rest of `4989807` remains: it accepts registers c256–c8191 (previously `INVALIDCALL`), a growing bank, 8192-bit masks and `ProcessVertices` with those constants.
- [H] The cap alone does not explain the drop, unless the reader in the gap exists. Suspects: the other three commits, the rest of `4989807`, or a different scene. `a8631f2` does not explain why the fast build was fast.

**How to close it [App]:** first bisect the 4 commits on top of `7c26942`, one by one. Same saved game and camera, 5 runs of 60 s, alternating. Compare `steps/s`, `present/s` and, per frame, calls and milliseconds of `ProcessVertices` and `Lock`. The cap switch (256 / 1024 / 8192) comes afterwards and serves to confirm the gap [H]. Do not change the cap again before that.

#### Case (b): red Sims and silo/barn

**Red Sims: almost certain cause, fix unconfirmed.**

- [V] In the run with failures, right after the `slot85 -> 0x8876086c` lines a red `TEXTUREFACTOR` appears (`0x7eff0000`, `0xf1ff0000`, `0xebff0000`; `retratos2_ref.log:12474` onwards). In `retratos_ref.log` there are 5,001 distinct values, many `..ff0000`. It fits a pulsing red fallback material.
- [V] The chain exists in the exe: preprocessing fails → `0xf57c90` discards the pass.
- [V] `retratos2_gpu.log` has no `slot85` failures and no red, **but it also has no** `ProcessVertices:` lines or `CLIPPING` changes. That run never went through there: it confirms nothing.
- **[App]** Open Pleasantview (Vista Gentil), Goth family (familia Lápida), with `MACKY_TRACE_STATES=1`. It is fine if `ProcessVertices: vs_X_Y -> output decl` appears, `slot85 -> hr=0x8876086c` does not appear and there is no `TEXTUREFACTOR` `..ff0000`.

**Silo and barn: consistent fix, unconfirmed.** [V] Draws without vertex color exist (43 % fixed function, almost all POSITION + NORMAL + TEXCOORD). [App] Look at Riverblossom Hills (Colinas del Río Flor) with the build that includes `2f2a6d2`. The white sign may be a different cause.

### 3. Where the CPU goes

**Baseline.** M4 Pro, `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release`, 7 repetitions, median (min–max). System load ≈ 3, so it is not an idle Mac.

| Metric | `build/d3d9_bench` (5,000 draws) | `build/d3d9_bench --draws 1500 --frames 300 --warmup 2` |
|---|---|---|
| `ms_per_frame` | 11.698 (11.550–11.929) | 3.078 (3.052–3.134) |
| `us_per_draw` | 2.340 (2.310–2.386) | 2.052 (2.035–2.089) |
| `us_draw_call` | 1.395 (1.372–1.446) | 1.132 (1.116–1.155) |
| `thread_cpu_ms_per_frame` | 11.688 (11.544–11.910) | 3.076 (3.050–3.123) |
| `cpu_ms_per_frame` | 13.181 | 3.134 |
| `rss_mb` / `footprint_mb` | 65.9 / 187.0 | 43.6 / 165.9 |

`gpu=1` in all of them. Per call: `Set*ShaderConstantF` 0.315 µs, `SetTexture` 0.314, `SetStreamSource` 0.395, states 0.305.

**Bench profile** (`sample` 6 s, game thread): full draw 38.7 %, of which `MetalBackend::Draw` 31.5 %. The rest is mostly the bench's own x86 interpreter and its stopwatch (~5 %). `RefreshDrawCache` only 0.5 %: the draw cache is **not** the problem in this load [V].

**`ProcessVertices` interpreter** (standalone test, synthetic vs_1_1 of 33 instructions, 7 repetitions): **372 ns per vertex** (369–377), without counting reading or writing the vertex. Estimate [H]: 10,000 vertices per frame would be about 3.7 ms of the 16.6 ms of a frame at 60 FPS. `cbf0feb` may activate that cost for the first time.

**What the bench does not measure:** `Lock`/`Unlock`, `ProcessVertices`, fixed function with lights, changing textures, render to texture and readbacks. There is no baseline number for those; batch 1 adds them. There is no evidence in the logs of how many readbacks the game does per frame.

### 4. Current gaps

| ID | What is missing | Evidence from the game | Our code | Impact | Size | Confidence |
|---|---|---|---|---|---|---|
| N-01 | The bench does not cover the expensive parts of Sims 2 | Section 3 | `tools/d3d9_bench.cpp` | Measurement | M | High [V] |
| N-02 | The error log stops at 40 for **all** of D3D9: it hides what fails later | 38 of the 40 were used up by `slot85` | `bridge:898-901` | Diagnostics | S | High [V] |
| N-03 | `ProcessVertices` interprets vertex by vertex and builds log strings on every call | `0x6a48b0`, `0x6b8370`; 372 ns per vertex | `bridge:3121-3225` (strings at `3145`, `3183`); `shader_ir_interp.cpp`, `IrVertexRunner::Run` | CPU | M | High on the cost [V]; medium on how much the game uses it [App] |
| N-04 | `DISCARD` and `NOOVERWRITE` are accepted on MANAGED buffers; DXVK ignores them outside DEFAULT (`d3d9_device.cpp:5463-5467`). After `a8631f2`, a partial `DISCARD` leaves bytes from another buffer | Buffers pool 1, usage 0x10. We did not see which flags it passes | `bridge:777-812`, `818-846` | Visual | S | Medium [H] |
| N-05 | Every `Lock` copies from `host` to game memory and every `Unlock` copies back and then to the GPU | 29 % of the thread was in `Lock` before `a8631f2`; it needs to be measured again | `LockSub:758`, `LockBuffer:777`, `UnlockBuffer:818`, `UnlockSub:850`, `GpuBufferFor:~2637` | CPU | M | Medium |
| N-06 | A8, A4R4G4B4, R8G8B8 and others are converted to 32 bits on the CPU; a change re-uploads **all** levels; `UpdateTexture` does not use the dirty rectangle (RES-04, RES-07) | A8 is the most used format in stage 0 | `GpuTextureFor:2566-2620`, `UpdateTexture:4578` | CPU and memory (A8 takes 4×) | M | High on the code; low on how often they change |
| N-07 | R32F answers "no" to filtering and blending. **Reviewed: left as is**; the A/B in the app is missing (note below) | `22/0x20001/3/114` ×15 in `retratos_ref` and in `live`. The engine asks (`0xecf730`), not D3DX. The "no" makes it sample R32F without smoothing (`0xecfa30`) | `D3d9FormatSupported` in `shims` | Look of the R32F textures (shadows?) | S | High on the mechanism [V]; low on what would be seen [App] |
| N-08 | Fixed cost of `MetalBackend::Draw`: ~81 % of the bench's draw | 800–3,400 draws per frame in the logs | `mb:3723`, `RingBytes mb:1217`, `EncShaderConstants mb:3214` | CPU | M | High in the bench; medium in the game |
| N-09 | Fixed-function `ProcessVertices` to a destination without POSITIONT answers with an error | Not seen | `bridge:2950` (`PvOutputLayout`) | Visual | S | Low [H] |
| N-10 | GPU draw with more than 256 constants: reads only c0–c255 | The engine allows 1024 in software (index 0x11) and 256 in hardware (0x10). We did not see the `constants past c255` line | `bridge:3686` | Visual | M | Low [H] |
| N-11 | A switch to test `MaxVertexShaderConst` is missing | Case (a) | `bridge:4283` | Decision | S | High |
| N-12 | The game does not ask for `FPU_PRESERVE` (0x2). On Windows, D3D9 would put the processor's floating-point math (x87) at 24 bits | `behavior=0x180` in the logs [V] | `bridge` does not mention it; I did not review the CPU | Game calculations | M | Low [H]. It is a CPU matter: outside the batches |

#### Note on N-07: what the game asks and what we decided

**Short answer:** we did not change any format or cap. Our GPU does filter and blend R32F (test `TestBackendR32fFilterAndBlend`, Metal 4 and Metal 3). But answering "yes" changes how the game draws, and that can only be seen by playing.

**How the engine asks** [V, disassembly of `dev-copy`]

- It walks through all formats with a list of 11 usage types (`0x13fe898`): `0x6b1040` asks about one; `0x6b0ea0` collects the ones that answered "yes".
- From that list, `0x678100` picks the one with the **fewest** color bits that are still enough. That is why a new format can beat the one used today.
- `0xf489a0` creates the texture render targets. With the flag `+0x28 & 4` it asks for 32 bits in a single channel, i.e. R32F, and only requires the "render target" usage (class 8, `0xf48a23`). We already answer "yes" to that.
- `0xecf730` asks whether a texture can be filtered. If "no", `0xecfa30` sets POINT filtering, with no mips and no anisotropy. The validations `0x6bed00` and `0x6befc0` also use it.

| Query (usage/type/format) | Who asks | With "yes" | With "no" | 2004-2008 cards [general knowledge, not measured] | DXVK / Wine | Decision |
|---|---|---|---|---|---|---|
| `0x20001/3` R32F, filter | `0xecf730` from `0xecfa30` | Keeps linear | POINT | GeForce 6/7 no; GeForce 8 and Radeon HD 2000 yes | DXVK does not look at the filter bit: "yes" if it is a target and is sampled. Wine: depends on the driver | No change, **to be tested in the app** |
| `0x80001/3` R32F, blending | `0x6b1040`, class 7; lists used at `0x9ecb27` and `0xf48a5d` | Enters the list | Does not enter | Same as filter | DXVK asks the GPU (`CheckDeviceVkFormat`). Wine: depends on the driver | No change: we did not see who needs it; flag 4 goes through class 8 |
| `0x80001/3` and `0x1/3` R5G6B5, X1R5G5B5, A1R5G5B5 | same lists | Could beat another format if 16 bits are requested | Today a different one is picked | R5G6B5 yes in general | DXVK yes if the GPU can | No change: `ToMtlTargetFormat` does not create them as targets |
| Other targets: L8, A8L8, A8, A4R4G4B4, R3G3B2, 115, 116, DXT, YUV | sweep of the lists | Enters the list | Does not enter | 116 and L8 vary; DXT and YUV no | DXVK depending on the GPU | No change: the backend does not create them |
| `0x0/3` 35 and 111–116 (normal texture) | sweep, once | Enters the list | Does not enter | Varies | DXVK yes if the GPU can | No change: the bridge does not upload those formats |
| `0x2/1` 73, 79, 83 (D15S1, D24X4S4, D24FS8) | `0x6b02d0`, with `CheckDepthStencilMatch` | Enters the list | Uses another one (D24S8, 75) | Almost none | DXVK according to its table | No change: D24S8 is already used |
| Anisotropy cap on cubes (`CubeTextureFilterCaps` 0x400 / 0x4000000) | `0xed12b0` | Keeps anisotropy on cubes | Drops to linear | Many yes | Depending on the GPU | No change: it may cost speed; **to be tested in the app** |

**To be tested in the app (R32F with filtering).** Two identical builds, except that the test one removes `kUsageQueryFilter` from the R32F condition in `D3d9FormatSupported`:

1. Run both with the same saved game, same camera and same graphics level, in the `retratos_ref` scene (that is where the 15 queries came from). Keep one log per run.
2. Check that `22/0x20001/3/114` shows up in `CheckDeviceFormat NOTAVAILABLE` without the change and no longer shows up with it. If it does not show up in the run without the change, the scene is no good.
3. Compare screenshots (shadow edges), `MACKY_D3D9_STATS`, and that the level chosen by `Graphics Rules.sgr` does not change.
4. Only if it looks the same or better and speed does not drop, it gets advertised.

The cube test is the same: turn on 0x400 and 0x4000000 in `CubeTextureFilterCaps` (`w[17]`) and look at water and reflections. Before that, we have to test in Metal that the backend applies anisotropy to cubes.

### 5. Batches (ordered by impact on Sims 2)

**Collisions:** all six touch `bridge` except 1 (mostly) and 5 (mostly in `mb`). The functions, however, are separate. Each batch works in its own worktree and they are merged one at a time.

| Batch | Gaps | Functions it touches | New tests | Measurement before and after |
|---|---|---|---|---|
| **1. Measure** (goes first) | N-01, N-02, N-11 | `tools/d3d9_bench.cpp` (modes `--lock`, `--pv`, `--ffp`, `--tex`); `BuildTable` (limit per method); `GetDeviceCaps` (slot 7) | The log limit is per method; the cap without the variable stays at 256 | `build/d3d9_bench`: 2.340 µs/draw must not rise 3 %. Publishes the baseline of the new modes |
| **2. Fast `ProcessVertices`** | N-03, N-09 | `ProcessVerticesVs`, `ProcessVerticesImpl`, `PvOutputLayout`, `Pv*`; `shader_ir_interp.cpp` | Exactly the same result as the current interpreter on vs_1_1, vs_2_0 and vs_3_0 with a bone palette | `d3d9_bench --pv` (batch 1). Standalone baseline: 372 ns/vertex. No invented target: report the improvement |
| **3. Buffers** | N-04, N-05 | `LockBuffer`, `UnlockBuffer`, `LockSub`, `UnlockSub`, `AllocMem`, `GpuBufferFor` | `DISCARD` on MANAGED keeps data; nested locks; NOOVERWRITE; READONLY | `d3d9_bench --lock` (batch 1 provides the baseline); 2.340 µs/draw without regression |
| **4. Textures** | N-06 | `GpuTextureFor`, `UpdateTexture`, `AddDirtyRect`, `UnlockSub` (only the change mark); formats in `mb` | A8, A4R4G4B4 and R8G8B8 identical to the reference; a dirty level uploads only that level | `d3d9_bench --tex`; `footprint_mb` baseline 187.0 and 165.9 |
| **5. Cost per draw** | N-08, N-10 | `MetalBackend::Draw`, `RingBytes`, `EncShaderConstants`; `BuildGpuDraw` and `GpuDraw` | Golden images identical in Metal 4, Metal 3 and reference; validation at 0 errors | `us_draw_call` baseline 1.132 and 1.395; `us_per_draw` baseline 2.052 and 2.340 |
| **6. Caps** | N-07 and closing case (a) | `D3d9FormatSupported` and `WriteWin32D3dCaps9` (`shims`) | R32F according to what the GPU says, with a test of real filtering and blending | Bench without regression; plus the bisection and the A/B of case (a) [App] |

**They can run at the same time without touching the same functions:**

1. First batch 1, alone.
2. Then, in parallel: **2, 3, 5 and 6**.
3. Batch **4** collides with 3 in `UnlockSub`, and with 5 if both touch formats in `mb`. It goes after 3, or in parallel if 3 sticks to buffers only (`LockBuffer`, `UnlockBuffer`).

Watch out: batch 2 calls `SubData` and marks changes with the same `dirty_*` fields as batch 3. They do not edit the same function, but whichever merges second must rerun the other's tests.

**Pending runs in the app:** Pleasantview (red Sims), Riverblossom Hills (silo), CAS (mirror), the bisection of the 4 commits on top of `7c26942` and, afterwards, the 8192 A/B.

### 6. Which old rows are already resolved

Each row below carries the mark in its ID. It was checked against `KANBAN.md` (Done), the git history and parts of the code; I did not retest each one. "Partial" = the rest remains open.

- **Resolved:** DEV-01, DEV-02, DEV-03, DEV-06, DEV-07, RES-02, RES-05, FMT-01, FMT-05, FMT-06, FMT-08, ST-01, ST-04, ST-07, SH-01, SH-02, SH-05, SH-08, SH-09, PRES-01, PRES-03, Q-03.
- **Partial:** DEV-08 (patches now return an error), DEV-09, DEV-10, DEV-11 (x87 precision missing), RES-03, FMT-04, FFP-01 (volume missing), PRES-05.
- **Unused in these runs, lower priority:** ST-02, ST-05.

---

## How to read it

- **Sources:** code read on this branch (without running anything), `KANBAN.md` (Batches 1–13, remaining FFP, IR) and [sintomas.md](sintomas.md) to avoid repeating what is already resolved; reference behavior: MSDN's D3D9 documentation and, for comparison, Wine (`wined3d`) and DXVK (`d3d9`), from memory. Nothing was cloned.
- **Real usage in Sims 2 (2026-11-30):** the **Sims 2 uses it** column cross-checks each gap against what `Sims2EP9.exe` really calls (Ghidra: `sims2-mac/re/d3d9_calls.tsv`, `d3d9_queries.tsv`, `xrefs.sqlite`, decompilation and disassembly; see [Usage findings](#sims-2-usage-findings)). Labels: **Yes** (found, with address and confidence), **Catalog** (the engine can set it: it is in its state tables, but the real value depends on the run), **Not found**, **To be confirmed**. The TSV counts are bounds with a lot of noise (the game wraps the device and several offsets coincide with methods of its own COM classes): I only count as "yes" what I verified by reading the function.
- **Priority (reordered by real usage):** **P1** = breaks or degrades *The Sims 2* with evidence of use. **P2** = *Sims 2* uses it or exposes it to the player (menu option) but the effect is limited, or it is likely in NFSU2/ZT2/PoP. **P3** = not found in *Sims 2*, already resolved, or only for completeness / COM contract. The earlier priorities (based on the `analisis.md` without data from the exe) are in the git history.
- **Effort:** S (hours, one file), M (1–2 days, backend + bridge + test), L (several days or it touches the design).
- **Game:** the one that would need it, if known. "general" = part of the D3D9 contract without an identified game. The `nfsu2-mac`, `zootycoon2-mac` and `pop-trilogy-mac` plans do not have an `analisis.md` yet, so for them almost everything is "to be confirmed".
- **"To be confirmed"** = the gap exists in the code, but I do not know whether the game reaches that path. No gap was invented: every row has `file:line`.
- **How it shows up:** *discard* = the draw is not drawn (outside capture frames, a draw that falls to a fallback is discarded: `x86_d3d9_bridge.cpp:3145`, only the `dropped=` count in the `[x86 D3D9 fallbacks]` log remains); *silent* = returns `S_OK` without doing the work; *error* = returns `D3DERR_*`; *cap* = the reported value does not match what is implemented.

Abbreviated paths: `bridge` = `src/x86_recomp/x86_d3d9_bridge.cpp`, `shims` = `src/x86_recomp/x86_shims_dx.cpp`, `rc` = `include/macky/render_core.hpp`, `mb` = `src/render_core/metal_backend.mm`, `tr` = `src/render_core/d3d9_shader_translator.cpp`, `dev9` = `src/render_core/d3d9_device.cpp`.

## What is already resolved (not repeated below)

Complete FFP (8 lights, fog, clip planes, texgen, indexed blending, tweening, `D3DFILL_POINT`/wireframe), 8 texture stages, MRT of 4 RTs + float RTs + `A2R10G10B10`, two-sided stencil, depth bias, instancing (`SetStreamSourceFreq`), cube/volume/autogen mipmaps on the GPU, sampler states (lod bias, border, sRGB), real state blocks, real `EVENT`/`OCCLUSION` queries, FFP `ProcessVertices`, `GetRasterStatus`, complete `Reset`, VRAM budget, SM1–3 shader translator over `macky::ir`, `SetGammaRamp`, `SetCursorProperties`. Pending items that are already on the board and are not duplicated: expose `macky::ir` to the AOT manifest / migrate `TranslateAsm`, white hover only in Metal 4, measurement against CrossOver/Sikarugir, D3D8 over the bridge.

---

## 1. Device (`IDirect3DDevice9`)

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| DEV-01 (**resolved**) | `StretchRect`, `ColorFill`, `UpdateSurface`, `GetRenderTargetData` go through the CPU mirror (`SubHost` -> `SyncToCpu` -> `ReadRenderTarget` waits for the GPU) instead of a GPU blit | Every copy between render targets or into a surface is a **GPU wait**; in per-frame post-processing (bloom, blur, copying the back buffer to a texture) it lowers FPS. With a float or 16-bit RT, `SubHost` does not have the real bytes (the read converts to `0xAARRGGBB`) and the copy comes out wrong or empty | Sims 2 (to be confirmed), NFSU2 and PoP (post-processing), general | L | **Partial.** StretchRect and UpdateSurface only inside static D3DX (`0xdd44d6`, `0xdd425b`; 1 site each, medium-high, read in the decompilation). GetRenderTargetData and ColorFill: **not found** (the 25 and 33 in the TSV are the game's own objects: `0x52777d`, `0x6fae95`). Done in Batch B | P3 | `bridge:1670-1696` (`SubHost`/`SubCommit`), `bridge:1698` (`CopyRect`), `bridge:3365`, `3396`, `3406`, `3434` |
| DEV-02 (**resolved**) | `StretchRect` only does nearest neighbor and only scales 32 bits; `D3DTEXF_LINEAR` is ignored; formats other than A8R8G8B8/X8R8G8B8 are not converted | Downscaling/upscaling with jagged edges where D3D9 filters linearly; with a non-32-bit format it returns `S_OK` and **does not copy** (silent). Mirroring through an inverted rect is not done either | general | M | Yes, only filter `NONE` (0), same format and size as the source (`0xdd44d6`, 1 site, medium-high). Linear is not used | P3 | `bridge:3406-3432` (`if (!c32) return kOk` at `3421`), `shims:1041-1050` (what `CheckDeviceFormatConversion` declares) |
| DEV-03 (**resolved**) | Copies with a different format do not return an error: `CopyRect` exits without doing anything and the method answers `S_OK`; `UpdateSurface` does not validate pools (`SYSTEMMEM` -> `DEFAULT`), `StretchRect` does not validate forbidden combinations (depth, same surface with overlapping rects, `Lockable`) | A game that relies on `D3DERR_INVALIDCALL` to choose another path never gets it; the failure looks like an empty image | general | S | Yes: D3DX decides by the return code; if UpdateSurface fails it copies on the CPU (`0xdd425b` -> `0xdd4136`, 1 site, medium-high). Done in Batch B | P3 | `bridge:1698-1701`, `3365-3375`, `3406-3412` |
| DEV-04 | `Clear` clips to the viewport but ignores `D3DRS_SCISSORTESTENABLE` | With scissor active, `Clear` paints outside the rectangle (Wine intersects with the scissor). **To be confirmed** whether native D3D9 does it on hardware of the time | general | S | Scissor yes (`SetScissorRect` `0x6b5756`, `D3DRS_SCISSORTESTENABLE` literal 0xAE at `0x6b5bc3`); `Clear` without rects (`0x6a6c06`). Clear with scissor active: to be confirmed | P3 | `bridge:3054-3081` (`ClearRects`, viewport only) |
| DEV-05 | `TestCooperativeLevel` always `D3D_OK`: never `D3DERR_DEVICELOST` / `D3DERR_DEVICENOTRESET`; `Reset` does not check for live `D3DPOOL_DEFAULT` objects | Games that would lose the device on Cmd-Tab / display sleep do not exercise their recovery path (by design: Metal does not lose resources). A `Reset` with live DEFAULT objects does not give `INVALIDCALL` | general | S | To be confirmed. There is a `TestCooperativeLevel` wrapper (`0x6bb590`) and a recreation path after `Reset` (`0x6a6739`); with Metal it never triggers | P3 | `bridge:3170`, `3233-3278` |
| DEV-06 (**resolved**) | The device's `GetDisplayMode` returns the back buffer size and always `X8R8G8B8`, not the desktop's; `IDirect3D9::GetAdapterDisplayMode` does use the desktop | Inconsistency between the two calls; in windowed mode a game that computes the maximum resolution with `GetDisplayMode` sees the size of its own window | Sims 2 (to be confirmed) | S | Yes: `GetDisplayMode` wrapper (`0x6aa170`); enumerates modes of 5 formats (`0x6b25ba`: `GetAdapterModeCount` x1, `EnumAdapterModes` x4, `CheckDeviceType` x17). Effect of the inconsistency: to be confirmed | P2 | `bridge:3191`, `1450-1453` (`WriteDisplayMode`); `shims:1264-1280` |
| DEV-07 (**resolved**) | `ProcessVertices` with a bound vertex shader returns `D3DERR_INVALIDCALL`; it does not compute lighting of the copied colors or texcoord transformations/generation | Incomplete `ProcessVertices` output for anyone who uses it with lights or `D3DTSS_TEXCOORDINDEX`. **To be confirmed** that some game calls it | general | M | **Yes, 2 sites in the DX layer (medium-high):** `0x6b8506` ("Shader validation" test: 1 vertex, VB destination, declaration, `Flags=0x800`) and `0x6a4929`. With a bound VS we return `INVALIDCALL` and the engine reads it as an invalid shader | P2 | `bridge:2228`, comment `2113-2115` |
| DEV-08 (**partial**) | `DrawRectPatch`, `DrawTriPatch` and `DeletePatch` return `S_OK` without drawing; `SetNPatchMode` stores the value without tessellating; `GetNPatchMode` returns an integer in `EAX` (an x87 caller reads `ST(0)`) | Patch surfaces disappear. The caps do not advertise them (`NPATCHES`/`RTPATCHES` off), so a well-written game does not use them | general | L | Not found (no `DrawRectPatch`/`DrawTriPatch` in the TSV). `SetNPatchMode` 6 TSV sites, unverified | P3 | `bridge:3895-3897`, `3699-3701` |
| DEV-09 (**partial**) | Vertex samplers (`D3DVERTEXTEXTURESAMPLER0..3` = 257..260) are mapped onto pixel stages 0..3 (`SetTexture`) and onto samplers 12..15 (`SetSamplerState`) | If a game binds a vertex texture it **overwrites** the texture of stage 0..3. Latent: caps and `CheckDeviceFormat` say there is no vertex texture fetch | general | S | Not found: sampler table of 13 entries, stage loops 0..7 (`0x6b5820`), no indices 257+ | P3 | `bridge:3643-3645`, `3666`, `3671` |
| DEV-10 (**partial**) | `SetClipStatus`/`GetClipStatus` only store the value; `SetPaletteEntries`/`GetPaletteEntries` do nothing; `SetSoftwareVertexProcessing` only stores | Consistent with the caps (no palettes or `D3DCLIPSTATUS`), but a game that reads `ClipUnion` after a draw always sees 0 | general | S | To be confirmed: `SetClipStatus` 5 and `SetPaletteEntries` 20 TSV sites, unverified (noisy bound) | P3 | `bridge:3633-3634` (`s[62]`,`s[63]`), `3680-3697` |
| DEV-11 (**partial**) | `CreateDevice` ignores `BehaviorFlags` (`D3DCREATE_FPU_PRESERVE`, `MULTITHREADED`, `PUREDEVICE`, `SOFTWARE_VERTEXPROCESSING`) | Native D3D9 puts the x87 in 24-bit precision if `FPU_PRESERVE` is **not** passed; I do not know whether the executor models it. Relevant because of Sims 2's heavy use of x87. **To be confirmed** (it touches `x86_hybrid`, not only the bridge) | Sims 2 | M | **Yes:** `SetSoftwareVertexProcessing` in 9 functions of the DX layer (`0x6b25ba` x3, `0x6b6020`, `0x6b6929`, `0x6b6ad0`, `0x6b78ba`, `0x6b8570`, `0x6b91e0`); reads caps after setting it to TRUE; validates `D3DUSAGE_SOFTWAREPROCESSING` on VB/IB (`0x6b730a`); keys `forceSoftwareVP`, `fixedFunctionHWVertexProcessingOK`. `FPU_PRESERVE`: to be confirmed (no raw `CreateDevice` was found) | P2 | `shims:1392-1397` (stored in `init.behavior_flags`, unused); `sims2-mac/docs/analisis.md` section 2 |

## 2. Resources (surfaces, textures, volumes, cubes, buffers)

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| RES-01 | `IDirect3DSurface9::GetDC` returns `D3DERR_INVALIDCALL` (and `ReleaseDC` does nothing) | All GDI text/drawing on a surface fails. D3DX `ID3DXFont` and some *splash/loading* screens use it. **To be confirmed**: Sims 2 imports `CreateDIBSection` but we do not know whether it combines it with `GetDC` | Sims 2 (to be confirmed) | M | Not found: the static D3DX does not include `ID3DXFont` (no strings) and the imported `GetDC` is the Win32 one for the window (6 sites). The TSV does not cover `IDirect3DSurface9` | P3 | `bridge:913-914` |
| RES-02 (**resolved**) | `SetPrivateData`/`FreePrivateData` store nothing and `GetPrivateData` always returns `D3DERR_NOTFOUND` | Anyone who stores a pointer or GUID in a resource (D3DX does it on some objects) does not get it back | general | S | To be confirmed (the TSV does not cover `SetPrivateData`) | P3 | `bridge:789-791`, `922-925` |
| RES-03 (**partial**) | `GenerateMipSubLevels` and `SetAutoGenFilterType` do nothing; `GetAutoGenFilterType` always `D3DTEXF_LINEAR` (the real filter of `GenerateMipmaps` is fixed) | **Non**-`AUTOGENMIPMAP` textures whose game calls `GenerateMipSubLevels` (RTs with mips) end up without lower levels; the requested filter is ignored | general | M | To be confirmed | P3 | `bridge:970-972` |
| RES-04 | `AddDirtyRect` does nothing and `UpdateTexture` copies all levels in full (ignores the dirty rect) | Only cost: uploads more bytes than needed on each update of a large texture (lightmaps, atlases) | general | S | Yes, cost only: `UpdateTexture` 9 TSV sites (`0x56e380`, `0x56e46f`, `0x85acf2`, medium) | P3 | `bridge:1003`, `1034`, `3376-3395` |
| RES-05 (**resolved**) | `LockBox` ignores `pBox` (returns the start of the level and not the box offset) | A partial lock of a volume writes in the wrong place | general | S | Not found: among its caps keys the engine only queries `hasCubeMapSupport` (`0x12cf830`), none for volumes | P3 | `bridge:1081-1092`, `938-950` |
| RES-06 | Render target with a mip chain (`CreateTexture` with `RENDERTARGET` and `Levels > 1`): only level 0 is sampled in place; the other levels do not follow the GPU. There are no cube or volume RTs either | Reflections/shadows that draw into levels > 0 or into cube faces come out empty. **To be confirmed** that some game does it (`CheckDeviceFormat` already refuses cube/volume RTs) | general | L | Render to texture yes (strings `OceanReflection`, `PoolReflection`, `ScreenReflection`, `ShadowMap`, `enablePostProcessing`; "Too many render target surfaces" in `GZGraphic4RenderTargetsStateDX`). Levels > 0 and cube RTs: to be confirmed | P3 | `bridge:1901-1910` (`GpuTextureFor`, only `children[0]`), `shims:1002-1007` |
| RES-07 | 16-bit, luminance, `A8`, bump and R8G8B8 formats are **decoded on the CPU** to BGRA8 on every texture change (there is no native Metal format) | CPU and bandwidth cost on dynamic 16-bit textures (UI, lightmaps). It works | general | M | Yes (DXT1-5 and YUY2/UYVY/GRGB/RGBG in the D3DX lock routine `0xdd42f7`, 1 site for each creation) | P3 | `bridge:1930-1965` (`decode`), `src/render_core/d3d9_softraster.cpp:87-133` |
| RES-08 | Dynamic buffers without `D3DLOCK_NOOVERWRITE`/`DISCARD` depend on the `Preserve` heuristic; the `host` mirror duplicates every buffer on the CPU | Extra memory and copies for large vertex data; no known correctness gap | general | M | To be confirmed (`CreateVertexBuffer` 1 site, `CreateIndexBuffer` 1 TSV site: very few; the engine uses its own layer) | P3 | `bridge:534-620` (`LockSub`/`LockBuffer`) |

## 3. Formats (`D3DFMT_*`) and `CheckDevice*`

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| FMT-01 (**resolved**) | **No MSAA**: `CheckDeviceMultiSampleType` only accepts `D3DMULTISAMPLE_NONE`; `CreateRenderTarget`/`CreateDevice`/`Reset` store `MultiSampleType` but rendering is single-sample, without a resolve | The game does not offer edge smoothing (Sims 2 has the option) or, if it asks for it without querying, it is not applied. `StretchRect` MSAA->non-MSAA does not resolve | Sims 2 (to be confirmed), NFSU2, ZT2 | L | **Yes:** Antialiasing option and keys `AllowAntialiasing`, `antialiasingQuality`, `antialiasingSupport` (7 sites), `enumerateMultisampleLevels` (`0x6b324e`). `CheckDeviceMultiSampleType` 37 TSV sites (noise). Without MSAA the game simply does not offer it | P2 | `shims:1314-1330`, `bridge:3250` (`multisample` is only copied), `3353-3363`, `rc:405` (`CreateRenderTarget` without a sample-count parameter) |
| FMT-02 | **Sampleable float textures loaded from the CPU** (`R16F`, `G16R16F`, `A16B16G16R16F`, `R32F`, `G32R32F`, `A32B32G32R32F`) with `usage` 0: `CheckDeviceFormat` refuses them and `DecodeTexture` does not decode them | An HDR path through a data table (LUT, gradients) comes out white or that path is not chosen. As RTs they do exist (except `G32R32F`/`A32B32G32R32F`) | general (to be confirmed) | M | Not found: no HDR or float-format keys. `ShadowMap` as a float RT is already covered (RT yes) | P3 | `shims:980-988` (`kD3d9TextureFormats`), `src/render_core/d3d9_softraster.cpp:99-133` |
| FMT-03 | **Depth textures** (`INTZ`, `RAWZ`, `DF16`, `DF24`, `D24X8`/`D16` as a texture): `CheckDeviceFormat` refuses them ("until P1.3") | Depth-map shadows and depth effects (SSAO, soft fog) cannot be used. In 2004–2006 it was rare; more likely in NFSU2/PoP | NFSU2, PoP (to be confirmed) | L | Not found: the engine does not query depth as a texture; `ShadowMap` looks like a color one (to be confirmed with a run) | P3 | `shims:975-976`, `1004-1007` |
| FMT-04 (**partial**) | Unlisted display and surface formats: `R8G8B8` (20), `A8R3G3B2` (29), `R3G3B2` (27), `A4L4` (52), `L16` (81), `G16R16` (34), `A16B16G16R16` (36), `A2B10G10R10` (31), `Q8W8V8U8` (63), `V16U16` (64), `A2W10V10U10`, `UYVY`/`YUY2`, `R8G8_B8G8`, `G8R8_G8B8`, `MULTI2_ARGB8`, `A1` | `CheckDeviceFormat` -> `D3DERR_NOTAVAILABLE`; the game picks another format or fails. `GetFormatInfo` already knows some sizes, but without a decoder/upload | general | M | To be confirmed (only the FourCCs D3DX handles in `0xdd42f7`) | P3 | `shims:980-988`, `bridge:66-82` |
| FMT-05 (**resolved**) | **Bump maps** (`V8U8` 60, `L6V5U5` 61, `X8L8V8U8` 62) have a decoder and `D3DTOP_BUMPENVMAP` is in the FFP, but `CheckDeviceFormat` does not accept them | A game that queries before creating does not use bump; one that does not query does use it. Caps inconsistency | general | S | Not found | P3 | `shims:980-988` vs `src/render_core/d3d9_softraster.cpp:117-132` |
| FMT-06 (**resolved**) | `D3DUSAGE_QUERY_SRGBREAD` and `QUERY_SRGBWRITE` are refused, but the backend **does** implement `D3DSAMP_SRGBTEXTURE` and `D3DRS_SRGBWRITEENABLE` | A game that queries before enabling sRGB falls to the linear path (colors different from a real GPU); one that does not query uses it and it works | NFSU2, ZT2, PoP (to be confirmed) | S | Done in Batch A. In the engine's catalogs: `D3DRS_SRGBWRITEENABLE` (194) and `D3DSAMP_SRGBTEXTURE` (11); real use to be confirmed | P3 | `shims:1017-1019` (`kUnsupportedUsage`), `bridge:1987`, `2536` |
| FMT-07 | Unlisted depth formats: `D16_LOCKABLE` (70), `D15S1` (73), `D24X4S4` (79), `D32F_LOCKABLE` (82), `D24FS8` (83). All the accepted ones are stored as `Depth32Float_Stencil8`; **there is no lockable depth** | A game that locks the depth buffer (Z picking, depth readback) cannot. 32-bit precision differs from D16/D24 (different z-fighting) | general | M | To be confirmed: `CheckDepthStencilMatch` 31 TSV sites, formats `?` (noise) | P3 | `shims:988`, `rc:411` (`CreateDepthStencil` only D32F_S8) |
| FMT-08 (**resolved**) | `CheckDeviceType` ignores formats (always `OK` if adapter 0 and HAL); `GetAdapterModeCount`/`EnumAdapterModes` only for `X8R8G8B8`/`A8R8G8B8` (0 modes for `R5G6B5`, `X1R5G5B5`, `A2R10G10B10`) | Games that enumerate 16-bit modes see none | general | S | Yes: enumerates modes of 5 display formats (`0x6b25ba`). On the Mac only the 32-bit ones matter | P3 | `shims:1238-1295` |
| FMT-09 | `Direct3DCreate9Ex` / `IDirect3D9Ex` / `IDirect3DDevice9Ex` do not exist; `RegisterSoftwareDevice` returns `INVALIDCALL` | Does not apply to the 4 target games (they are from the pure D3D9 era). Only for completeness | general | L | Does not apply: `Direct3DCreate9` through `GetProcAddress` (strings `0x13b9ae2`, `0x1bd6c50`); no `Ex` | P3 | `shims:1196-1201`; there is no `Direct3DCreate9Ex` registration in `src/x86_recomp` |

## 4. States (render, sampler and texture stage)

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| ST-01 (**resolved**) | `D3DRS_SHADEMODE = D3DSHADE_FLAT` is not applied (the backend always interpolates) | Flat faces (debugging, some UI or geometry with per-face normals) come out with Gouraud | general | S | Catalog: `SHADEMODE` (9) in the engine's table; the reset sets it to GOURAUD (`0x6bdcbe`). FLAT value: to be confirmed | P3 | `bridge:1432` (only the `GOURAUD` default); no `RsOr(d, 9, ...)`; `src/render_core/shaders/basic.metal` without `flat` |
| ST-02 | `D3DRS_WRAP0..7` (128..135) and `WRAP8..15` (198..205) are not read: there is no cylindrical texcoord wrapping | Textures that cross the edge (spheres, skies, cylindrical water) show a seam. Few games use it | general | M | Catalog: `WRAP0..7` and `WRAP8..15` (16 entries, table `0x13feba8`). Real use to be confirmed | P3 | `bridge:2530-2600` (`RefreshDrawCache` does not read 128..135 or 198..205); `rc:176` (`GpuTexCoordGen` without a wrap field) |
| ST-03 | `D3DRS_ZENABLE = D3DZB_USEW` (2) is treated as `TRUE`: there is no W-buffer | For most it only changes precision; with very distant projections it can change the depth order | general | S | Catalog: `ZENABLE` (7). `D3DZB_USEW` to be confirmed | P3 | `bridge:2554` |
| ST-04 (**resolved**) | `D3DTA_CONSTANT` (6) and `D3DTSS_CONSTANT` (32) are not used: the `CONSTANT` argument comes out **white** (`default` of `ff_arg`) | Blends by per-stage constant color come out wrong. **The caps advertise `D3DPMISCCAPS_PERSTAGECONSTANT`**, so a game may use it | general (to be confirmed) | S | Catalog: `D3DTSS_CONSTANT` (32), `COLORARG0`, `ALPHAARG0`, `RESULTARG` in the TSS table (`0x13fefd8`); real use to be confirmed. Batch A removed `PERSTAGECONSTANT` from the caps | P3 | `shims:1064` (`0x000FCEF2` includes `0x8000`), `src/render_core/shaders/basic.metal:424-435` (`ff_arg` without case 6), `rc:162` (`GpuTextureStage` without `constant`), `bridge:2500-2510` |
| ST-05 | Render states with no effect: `D3DRS_MULTISAMPLEANTIALIAS`/`MULTISAMPLEMASK` (161/162), `ANTIALIASEDLINEENABLE` (176), `DITHERENABLE` (26), `LASTPIXEL` (16), `POSITIONDEGREE`/`NORMALDEGREE` (172/173), `PATCHEDGESTYLE` (163), `ADAPTIVETESS_*` (181–184), `ENABLEADAPTIVETESSELLATION`, `DEBUGMONITORTOKEN` (165), `CLIPPING` (136) only governs the clip planes | They are stored and returned by `GetRenderState`, but they do not change the drawing. `CLIPPING = FALSE` does not turn off frustum clipping | general | S | `D3DRS_CLIPPING` (136) **is set by the game** with a literal (`0x6b54b6`, `0x6b587e`). The catalog also has `MULTISAMPLEANTIALIAS`/`MASK`, `PATCHEDGESTYLE`, `POSITIONDEGREE`/`NORMALDEGREE`, tessellation; the effect of each one is to be confirmed | P3 | `bridge:3594-3601` (stores without interpreting); list of `RsOr(d, N, ...)` in `bridge:2500-2600`; `2599` |
| ST-06 | `D3DSAMP_ELEMENTINDEX` (12) and `D3DSAMP_DMAPOFFSET` (13) are stored but not used | No effect; DMAP/N-patches are not in the caps | general | S | Catalog: `ELEMENTINDEX` and `DMAPOFFSET` (sampler table of 13 entries, `0x13ff0b0`); no effect with our caps | P3 | `bridge:1503-1510`, `FillSamplerState` in `bridge:1976-1990` |
| ST-07 (**resolved**) | `D3DRS_DEPTHBIAS` is always scaled by 2^24, without looking at the depth buffer format | With a 16-bit depth buffer the real bias ends up 256 times smaller than requested. **To be confirmed** against DXVK, which scales according to the format | general | S | Catalog: `DEPTHBIAS` (195) and `SLOPESCALEDEPTHBIAS` (175); depth format requested by `CreateDevice`/`CheckDepthStencilMatch`: to be confirmed | P3 | `rc:255` (`depth_bias` comment: "scales it by 2^24"), `bridge:2534-2535` |
| ST-08 | Every texture stage > 7 and `D3DTSS_TEXCOORDINDEX` with index >= 8 leaves the draw as `stage_err` ("texcoord index > 7") | Draw **discarded** (D3D9 also considers it invalid, but native does not discard) | general | S | Not found: the engine walks 8 stages (`0x6b5820`, loop `< 8`) | P3 | `bridge:2504`, `2714` |

## 5. Shaders (SM1–3 translator over `macky::ir`)

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| SH-01 (**resolved**) | A shader that does not translate leaves the **draw discarded** (no retry or fallback). The log counts it as `shader_fail` and `dropped`, but the per-frame summary does not say which instruction failed | Objects not drawn. Sims 2 links `vs_1_1`..`vs_3_0` / `ps_2_0`..`ps_3_0` fragments at run time (`ID3DXFragmentLinker`), so the set of combinations is broad and unknown. We need to measure how many fail | Sims 2 (the biggest uncertainty), all | M | **Yes, critical.** The engine assembles and links shaders at run time with static D3DX (assembler `0x127254c`, linker `0x126c9f4`; `CreateVertexShader` 11 and `CreatePixelShader` 3 sites, medium) and **validates** them with `ValidateDevice` + a triangle (`0x6b730a`) or a 1-vertex `ProcessVertices` (`0x6b8506`); key `skipValidateDevice`. Our `ValidateDevice` always says OK and `DrawPrimitive` never fails: the engine never discards a shader we cannot translate | P1 | `bridge:2458-2470`, `3139-3146`, `2812-2819` (`ClassifyFallback`), `tr:632-634` (`Fail`) |
| SH-02 (**resolved**) | Relative addressing only on constant registers: `v[a0.x+n]` on **inputs** (vs_3_0) and relative on the destination fail | A vs_3_0 with an indexed input (animation with input arrays) does not translate | general (to be confirmed) | M | To be confirmed. Batch A resolved relative inputs; relative destination remains | P3 | `tr:642`, `742` |
| SH-03 | **Vertex texture fetch**: `texld`/`texldl` in a vertex shader fails ("vertex texture fetch") and the caps/`CheckDeviceFormat` say there is no VTF | Texture-driven vertex displacement (water, terrain) does not work; today the game avoids it if it queries the caps (`VertexTextureFilterCaps = 0`) | general (to be confirmed) | L | Not found: no VTF keys; the engine decides by `maxVertexProgramVersion*HW` | P3 | `tr:879`, `shims:1131`, `1017-1019` |
| SH-04 | vs_3_0 output restrictions: more than 12 output registers, a semantic declared twice or an unsupported usage (`oTexcoord` > 7 without a map, etc.) cause `Fail`; inputs >= 16 | A shader valid in D3D9 that does not translate: it is discarded | general (to be confirmed) | M | To be confirmed (depends on the fragments D3DX links; the Batch A discard log will say) | P3 | `tr:1195-1220` |
| SH-05 (**resolved**) | Points with a vertex shader (`D3DPT_POINTLIST` or `D3DFILL_POINT` + VS) and point sprites with a pixel shader stay on the fallback = **discard** ("the translated VS only writes `[[point_size]]` if it uses `oPts`; the PS does not read the sprite coordinate") | Particles (sparks, smoke, dust) with their own shader disappear. The FFP with point sprites does work | NFSU2 (particles), ZT2, general (to be confirmed) | M | Catalog: `POINTSIZE_MIN` (155), `POINTSIZE_MAX` (166), `POINTSPRITEENABLE` (156). `PSIZE` only appears in the D3DX assembler. Particles with a shader: to be confirmed | P2 | `bridge:2696-2712`, `3128-3141` |
| SH-06 | `D3DPT_TRIANGLEFAN` with `DrawIndexedPrimitiveUP`/`DrawPrimitiveUP` is expanded on the CPU on every draw (there is no Metal primitive) | Cost only; it works | general | S | To be confirmed: `DrawPrimitiveUP` 2 TSV sites (`0x543a41`, `0x61dfa7`, medium) | P3 | `bridge:2791-2810` |
| SH-07 | Draws through `DrawPrimitiveUP`/`DrawIndexedPrimitiveUP` with elements in `stream > 0` stay on the fallback ("UP draw on stream > 0") | Draw discarded. D3D9 only uses stream 0 in the UP variants, so the case is an invalid declaration; unlikely | general (to be confirmed) | S | Not found (the UP variants are 2 sites) | P3 | `bridge:2766`, `2774` |
| SH-08 (**resolved**) | `D3DDECLTYPE_UDEC3` (13) and `D3DDECLTYPE_DEC3N` (14) have no Metal format (`GpuFormatFromDecl` returns them as `Invalid`) and the `DeclTypes = 0x3FF` cap **advertises** them | Geometry with compressed 10-10-10 normals/tangents is **discarded** ("vertex element type"); inflated caps | general | S | Not found: no trace of UDEC3/DEC3N; only `hasUByte4VertexType` (`0x12cf844`). Batch A already trimmed `DeclTypes` to 0x33F | P3 | `bridge:2027-2046`, `2426`, `2444`; `shims:1119` (`0x3FF` includes `0x40`+`0x80`) |
| SH-09 (**resolved**) | Shaders whose size/type is not covered by the version model: only `vs_1_1`, `vs_2_0`, `vs_2_x`, `vs_3_0`, `ps_1_1`..`ps_1_4`, `ps_2_0`, `ps_2_x`, `ps_3_0`; the rest (`ps_2_a`/`ps_2_b` are mapped to `2_x`; `vs_1_0`) returns "unsupported shader model" | A `ps_2_b` is accepted as `2_x`; only `vs_1_0` or odd tokens fail. **To be confirmed** `ps_2_a`/`ps_2_b` with instruction limits | general | S | **Yes:** from vs_1_1 to vs_3_0 and from ps_1_1 to ps_3_0 through the D3DX assembler (`vs_1_0`/`ps_1_0` are raised to 1_1: `0xd9d214`). The engine also carries two shaders of its own: a vs_1_1 (`0x681844`) and a ps_1_1 with `tex t0..t3` + `dp3` + `mad` (`0xb31911`) | P2 | `tr:1029-1035` |

## 6. Fixed pipeline (FFP)

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| FFP-01 (**partial**) | ~~**Cubemap and volume in a fixed stage**~~ **Cube done (2026-12-01):** a cube in an FFP stage is sampled as a cube with the texcoord's `.xyz` (texgen `TCI_CAMERASPACEREFLECTIONVECTOR`/`NORMAL`/`POSITION` or a 3-component set; `basic.metal` binds the cube of stage n at `texture(8+n)`). Remaining: volume in a fixed stage (still white and counted as `non2d_tex`) | Cubemap environment reflections without a shader came out white | Sims 2 (the Riverblossom Hills run counts `non2d_tex` 3–15 draws per frame in the neighborhood; the material has `fixedFunction` passes with `fromReflectionVector`, string `0x12d01b0`) | M | Yes: `envcube` (`0x12428a0`), `skymap-generic-day-highres-envcube` (`0x123ba7c`, `0xaa5490`) | P1 | `bridge` `GpuDraw` (stages), `metal_backend.mm` (`kFfCubeTextureBase`), `basic.metal` `ff_fragment_impl`; `texfmt` test in `test_d3d9_bridge.cpp` |
| FFP-02 | `D3DTOP_PREMODULATE` returns `Arg1` (not the exact reading of "modulate with the next stage") and the bump modes depend on the bump texture of 3 formats | Rarely used effect, falls under `PREMODULATE`; the other `D3DTOP_*` are covered | general | S | To be confirmed | P3 | `src/render_core/shaders/basic.metal:439-444` |
| FFP-03 | `MaxActiveLights = 8` and `MaxUserClipPlanes = 6` are met, but active lights 9+ are clipped by index (`kGpuMaxLights`) without warning | A scene with more than 8 active lights shows only the 8 with the lowest index (same as D3D9 on real hardware; no log) | general | S | Yes: the engine validates "require %d lights of type %s" (`0xf3be90`) | P3 | `bridge:2579-2588` |

## 7. Queries

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| Q-01 | Only one `OCCLUSION` is counted at a time (a `BeginQuery` ends the active one); draws that fall to the CPU or are discarded do not add up | Several interleaved occlusion queries (lens flares, query-based culling) return incomplete counts or 0 | general (to be confirmed) | M | Event query yes (`CreateQuery(8)` `0x6a68d8`, tolerates `NOTAVAILABLE`). Occlusion: not found | P3 | `rc:445-447` (comment on `MetalBackend` Queries), `bridge:1153-1162` |
| Q-02 | `D3DQUERYTYPE_TIMESTAMP`, `TIMESTAMPDISJOINT`, `TIMESTAMPFREQ` return made-up values (`frames * 16666667`, fixed 1 GHz frequency); there is no real measurement | Internal profilers or dynamic scaling by GPU time receive fake data; without breaking anything | general | M | Not found (no `TIMESTAMP*`) | P3 | `bridge:1124-1131`, `1178-1189` |
| Q-03 (**resolved**) | `VCACHE` (4), `RESOURCEMANAGER` (5), `VERTEXSTATS` (6), `BANDWIDTHTIMINGS`, `PIXELTIMINGS`, etc. return `D3DERR_NOTAVAILABLE` | Matches most real drivers; Wine answers `VCACHE`. **To be confirmed** whether D3DX (`OptimizeMesh`) needs it | general | S | **Yes (high):** D3DX asks for `CreateQuery(D3DQUERYTYPE_VCACHE=4)`, `Issue(END)`, `GetData(16 bytes, FLUSH)` at `0xd78028` and `0xd78c75`; if it fails (`jl`) it goes on without it, so `NOTAVAILABLE` is tolerated | P3 | `bridge:3899-3905` |

## 8. Presentation and swap chain

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| PRES-01 (**resolved**) | `Reset` and `CreateDevice` do not read `Windowed` (pp[8]), `BackBufferCount` (pp[3]), `SwapEffect` (pp[6]), `hDeviceWindow` (pp[7]), `Flags` (pp[11]: `LOCKABLE_BACKBUFFER`, `DISCARD_DEPTHSTENCIL`) or `FullScreen_RefreshRateInHz`; only `windowed=` is printed | Switching window <-> full screen from the game's options changes nothing in the bridge (if another module manages the host window, **to be confirmed** which); `BackBufferCount > 1` does not create more buffers | Sims 2 (display options), all | M | **Yes, partial.** Loop over `BackBufferCount` (`GetBackBuffer` x N at `0x6a6788`; `Clear` `0xff404080` + `Present` N+1 times after `Reset`, `0x6a6c06`/`0x6a6c1e`), `substituteFlipForDiscardSwapEffect` (`0x6b316f`), `vsync`/`deviceVsynch`. No raw `CreateDevice`/`Reset` was found (the 15 and 72 in the TSV are game objects): `D3DPRESENT_PARAMETERS` fields **to be confirmed** with the `Reset` log | P1 | `bridge:3233-3278` (log at `3277`), `shims:1392-1405` |
| PRES-02 | `Present` ignores `pSourceRect`, `pDestRect`, `hDestWindowOverride`, `pDirtyRegion` and `dwFlags` (`D3DPRESENT_DONOTWAIT` -> `D3DERR_WASSTILLDRAWING`); it always presents the whole back buffer | Partial presentation (window with rects, preview in another window) comes out complete and scaled | general | S | `Present(NULL,NULL,NULL,NULL)` at `0x6a6c1e`; the wrapper `0x6aa0d0` forwards 4 arguments (callers with rects: to be confirmed) | P3 | `bridge:3279`, swap chain `1458` |
| PRES-03 (**resolved**) | `CreateAdditionalSwapChain` returns the existing swap chain 0 (without its own back buffer); `GetBackBuffer(iBackBuffer, ...)` returns the same one for any index; `GetNumberOfSwapChains` fixed at 1 | Several render windows (internal editors) share a single buffer | general | L | Yes: `GetBackBuffer(0, i)` in a loop (`0x6a6788`) and `GetSwapChain` wrapper (`0x6a8170`); it receives the same surface N times (harmless). `CreateAdditionalSwapChain`: to be confirmed | P3 | `bridge:3226`, `3234`, `3281-3283`, `1455-1470` |
| PRES-04 | `GetFrontBufferData` is a copy of the current back buffer (documented deviation), there is no real front buffer | Screenshots taken before `Present` see the frame in progress instead of the last one shown | general | S | Yes: `GetFrontBufferData(0, surf)` wrapper (`0x6aa100`) | P3 | `bridge:1339-1395` (`FrontBufferData`, deviation comment) |
| PRES-05 (**partial**) | `SetCursorPosition` does not move the cursor (the macOS pointer follows the mouse); `SetDialogBoxMode` only answers `OK` | Games that reposition the cursor in code (crosshair-style modes) cannot. **To be confirmed** | general | S | Yes: `SetCursorPosition` wrapper (`0x6baeb0`); 51 TSV sites (noise) | P3 | `bridge:3219`, `3288` |

## 9. Caps and `IDirect3D9`

| ID | What is missing | How it shows up | Game | Eff. | Sims 2 uses it | Pri. | Evidence |
|---|---|---|---|---|---|---|---|
| CAP-01 | `D3DCAPS9.DeclTypes = 0x3FF` advertises `UDEC3` and `DEC3N`, which are not drawn (see SH-08), and `PrimitiveMiscCaps` advertises `PERSTAGECONSTANT`, which is not honored (see ST-04) | Inflated caps: the game picks a path that later fails | general | S | Done in Batch A (`DeclTypes` 0x33F, without `PERSTAGECONSTANT`) | P3 | `shims:1064`, `1119` |
| CAP-02 | `MaxTextureWidth/Height = 4096` is fixed in the base `IDirect3D9` (Metal accepts 16384); `MaxVertexBlendMatrices = 4`, `MaxPixelShaderValue = 65504` | A game that asks for 8192 textures clips them. In 2004–2008 almost none goes past 4096; fidelity to a card of the time | general | S | To be confirmed (`GetDeviceCaps` 126 + 44 TSV sites, arguments `?`) | P3 | `dev9:39-46` |
| CAP-03 | `GetAdapterIdentifier` always returns "NVIDIA GeForce 8800 GT (MackyCore Metal)" (`VendorId 0x10DE`) | The game sees a 2007 GPU; Sims 2's `Video Cards.sgr` maps by `VendorId`/`DeviceId` (already accounted for). If a game picks a path by driver/date, **to be confirmed** | Sims 2 | S | Yes: the engine reads `GetAdapterIdentifier` (TSV 164, noise) and decides by caps keys (`hasProgrammableVPHW`, `numSimultaneousRTs`, `maxPixelProgramVersion*`) | P3 | `dev9:329-345` |

---

## Count by priority

Listed gaps: **59** (P1: **2**, P2: **6**, P3: **51**). **13** changed priority: one P1 -> P3, ten P2 -> P3 and two P3 -> P2.

- **P1:** SH-01 (the engine validates shaders with `ValidateDevice` + a test draw and we always answer OK), PRES-01 (`Reset`/`CreateDevice`: window, `SwapEffect`, `BackBufferCount`; the engine does handle them, what values it passes is still to be confirmed).
- **P2:** DEV-06, DEV-07 (up from P3: validation `ProcessVertices`), DEV-11 (the engine toggles `SetSoftwareVertexProcessing`), FMT-01 (MSAA, menu option), SH-05, SH-09 (up from P3: the engine's own ps_1_1 and vs_1_1).
- **Down to P3 because they are already done:** DEV-01, DEV-02, DEV-03 (Batch B), FMT-06 and CAP-01 (Batch A), SH-02 (Batch A resolved the inputs).
- **Down to P3 because they were not found in the exe:** RES-01 (no `ID3DXFont`), FMT-02 (no HDR), SH-08 (no UDEC3/DEC3N), ST-04 (`D3DTA_CONSTANT` only in the catalog, and honest caps), FFP-01 (cubemaps with a shader, not in a fixed stage), PRES-02 (`Present` without rects).
- **P3:** the rest.
- With "to be confirmed" in the *Sims 2 uses it* column: DEV-04 (partial), DEV-05, DEV-10, RES-02, RES-03, RES-08, FMT-03, FMT-04, FMT-07, ST-01, ST-02, ST-03, ST-04, ST-05, ST-07, SH-02, SH-04, SH-05, SH-06, FFP-01, FFP-02, PRES-01 (partial), PRES-02, PRES-03 (partial), CAP-02. The way to close them is a run with `MACKY_TRACE_DRAWS` and the state dump (the engine's table of 89 render states, see below).

## Proposed batches

A and B are already on `main` (board: Batch A discards and honest caps; Batch B surface copies on the GPU, `18dcb30`). For *The Sims 2* surface copies are only used by static D3DX (`0xdd44d6`, `0xdd425b`), so B was not the bottleneck it was thought to be. What Sims 2 needs first is for **the engine to be able to choose its paths correctly**: it validates each shader and queries caps and the presentation chain before drawing.

1. **Batch C, engine validation and device (SH-01 follow-up, DEV-07, DEV-11, PRES-01, DEV-06). P1/P2, effort M.**
   - SH-01: make `ValidateDevice` and the test draw (`DrawPrimitive` 4,0,1 and `DrawIndexedPrimitive` 4,0,0,1,0,1 at `0x6b730a`) return an error when the bound shader was not translated, as a GPU that does not support it would. Today `s[70]` always answers OK (`bridge:4172`) and the discarded draw returns `S_OK`. **Decision for Esteban:** it is a deviation from the original (real D3D9 answers whatever the driver says) but it is the one that lets the engine use its fallback path; it has to be decided before implementing it.
   - DEV-07: `ProcessVertices` with a bound VS (test at `0x6b8506`, 1 vertex, `Flags=0x800`) stops returning `INVALIDCALL` or fails consistently with SH-01.
   - PRES-01: dump `D3DPRESENT_PARAMETERS` in `CreateDevice` and `Reset` (the `Reset` log already prints `windowed=`) and do a run to see `Windowed`, `SwapEffect`, `BackBufferCount`, `PresentationInterval`; then honor them. Sims 2 walks through `BackBufferCount` buffers and does `Present` N+1 times after a `Reset` (`0x6a6c06`).
   - DEV-11: `SetSoftwareVertexProcessing` and the `BehaviorFlags` (MIXED, `FPU_PRESERVE`) consistent with what the engine tests (`0x6b25ba`); `GetDeviceCaps` after `SetSoftwareVertexProcessing(TRUE)`.
   - DEV-06: the device's `GetDisplayMode` consistent with the desktop.
2. **Batch D, leftovers from A that Sims 2 uses (SH-09, FMT-01, SH-05). P2, effort M-L.** First SH-09: a test that translates the engine's two embedded shaders (vs_1_1 `0x681844`, ps_1_1 with `tex t0..t3` `0xb31911`); then FMT-01 (MSAA with resolve: Sims 2 offers the option and queries `enumerateMultisampleLevels`); SH-05 (points with a VS) goes last because in Sims 2 there is only a catalog entry, no confirmed use. SH-08 is deferred to P3 (nobody asks for it).
3. **Batch E, catalog states to be confirmed with a run, and odd cases (ST-02, ST-05, ST-07, ST-01, ST-04, RES-06, FFP-01 and the remaining P3s).** They are not implemented blindly: first dump which render states and TSS Sims 2 sets in a session (`WRAP`, `CLIPPING`, `DEPTHBIAS`/`SLOPESCALEDEPTHBIAS`, `SHADEMODE`, `D3DTSS_CONSTANT`) and act only on the ones that come out with non-trivial values. `D3DRS_CLIPPING` (136) is the only one the game sets with a literal (`0x6b54b6`), so it goes first.
   After that, and only when a game's `analisis.md` asks for it, the COM contract and the odd cases (P3: RES-02, RES-03, RES-05, DEV-08..10, FMT-03..05, FMT-07..09, ST-03, ST-06, ST-08, SH-03, SH-04, SH-06..08, Q-01..Q-03, PRES-02..05, CAP-02, CAP-03). For Sims 2 none of them has evidence of use.

The batches for the other three games (NFSU2, ZT2, PoP) do not change because of this cross-check: there is no `analisis.md` for them.

## Sims 2 usage findings

Source: `Sims2EP9.exe` (`dev-copy`), virtual addresses; everything was read in the decompilation/disassembly, with no code copied.

- **The game's own layer over D3D9.** The engine wraps the device in `GZGraphic4*DX` (strings `.\Win32\source\GZGraphic4DeviceStateDX.cpp` etc.) in `0x6a1000`..`0x6c2000`. One wrapper per method (`Present` `0x6aa0d0`, `GetFrontBufferData` `0x6aa100`, `GetBackBuffer` `0x6aa120`, `GetRasterStatus` `0x6aa150`, `GetDisplayMode` `0x6aa170`, `GetSwapChain` `0x6a8170`, `TestCooperativeLevel` `0x6bb590`, `SetCursorPosition` `0x6baeb0`). That is why the TSV shows few sites for `SetTexture`, `SetRenderState`, etc.
- **The engine's state catalog, complete and recoverable.** Tables in `.data` read from the exe: **89 render states** (`0x13feba8`: 7, 8, 9, 14, 15, 16, 19, 20, 22..25, 27..29, 34..38, 48, 52..60, 128..135, 137, 140..143, 145..148, 152, 155, 156, 161..163, 166, 168, 171..173, 175, 178..195, 198..209), **18 texture stage states** (`0x13fefd8`: 1..11, 22, 23, 24, 26, 27, 28 and 32 = `D3DTSS_CONSTANT`) and **13 sampler states** (`0x13ff0b0`: 1..13). It is what the engine *can* set, not what it sets. It does not include `D3DRS_SCISSORTESTENABLE` (174) or `CLIPPING` (136), which the game sets separately with literals (`0x6b5bc3`, `0x6b54b6`). Loop over 8 stages (`0x6b5820`).
- **Shader validation by drawing.** `0x6b730a`: `ValidateDevice` and then `DrawPrimitive(TRIANGLELIST,0,1)` or `DrawIndexedPrimitive(4,0,0,1,0,1)`, with the message "Shader validation"; before that it checks `D3DUSAGE_SOFTWAREPROCESSING` (bit 0x10) of the VB/IB with `GetDesc`. `0x6b8370`: the variant with a one-vertex `ProcessVertices`. The `skipValidateDevice` key (`0x6b2f9d`) turns it off.
- **Shaders and static D3DX.** D3DX 5.04.00.2904 (assembler `0x127254c`, linker `0x126c9f4`, disassembler `0x126bf58`); the engine links fragments and builds shaders at run time. Two embedded shaders of its own: vs_1_1 (`0x681844`) and ps_1_1 (`0xb31911`).
- **Caps the engine queries (keys, `0x12cf830`..`0x12cf928`):** `hasCubeMapSupport`, `hasUByte4VertexType`, `hasProgrammableVPHW`, `hasFixedFunctionVPHW`, `maxSimultaneousTextures`, `numSimultaneousRTs`, `maxPixelProgramVersion{Major,Minor}`, `maxVertexProgramVersion{Major,Minor}HW`. In other words, the caps we advertise decide which shader path it uses.
- **Presentation.** After `Reset` (`0x6a6739`) the game recreates resources, does `CreateQuery(EVENT=8)` tolerating `D3DERR_NOTAVAILABLE` (`0x6a68d8`), a 16x16 `CreateRenderTarget` and an 8x8 DXT1 `CreateTexture` (`createNVidiaWorkaroundTexture`, `0x6a69b8`), and clears with `0xff404080` and presents N+1 times. Keys: `substituteFlipForDiscardSwapEffect` (`0x6b316f`), `windowedModeFormatConversionOK` (`0x6b31d2`), `enumerateMultisampleLevels` (`0x6b324e`), `disableVSyncSupport`, `deviceVsynch`, `forceSoftwareVP`.
- **What the exe does not have.** No `ID3DXFont`, no float formats or HDR (only RTs for shadows), no `UDEC3`/`DEC3N`, no patches, no `D3DQUERYTYPE_TIMESTAMP`, no `GetRenderTargetData` or `ColorFill` of its own (the ones in the TSV are game objects). `Direct3DCreate9` is loaded through `GetProcAddress` (`0x13b9ae2`).
- **Still unanswered.** I did not find a raw `CreateDevice` or `Reset` (the 15 and 72 in the TSV are false positives or go through a class the analysis did not type): the `D3DPRESENT_PARAMETERS` fields (PRES-01) and the `CreateDevice` flags (DEV-11) have to be obtained from a run.

## Methods Sims 2 calls that we do not have or that are stubs

Only high/medium-confidence TSV rows, cross-checked with `bridge` (`src/x86_recomp/x86_d3d9_bridge.cpp`). "Sites" is the TSV bound (noisy); "Verified" marks what I read in the function.

| Method | TSV sites | Verified in the exe | Status in `bridge` | Consequence |
|---|---|---|---|---|
| `ValidateDevice` | 12 (medium) | Yes, `0x6b730a` (with a test draw) | **Stub**: `passes=1`, always `OK` (`bridge:4172`) | The engine never rejects an untranslatable shader (SH-01) |
| `ProcessVertices` | 2 (medium) | Yes, `0x6b8506`, `0x6a4929` | Implemented without VS; with VS `INVALIDCALL` (`bridge:2228`) | The validation test fails (DEV-07) |
| `SetSoftwareVertexProcessing` | 8 (medium) | Yes, 9 functions of the DX layer | Only stores the value (`bridge:4190`); `GetDeviceCaps` does not change | The caps do not distinguish HW/SW VP (DEV-11) |
| `TestCooperativeLevel` | 318 (medium, noise) | Wrapper `0x6bb590` | **Stub**: always `D3D_OK` (`bridge:3556`) | Device-loss path unreachable (DEV-05, by design) |
| `GetBackBuffer` with `iBackBuffer > 0` | 4 (medium) | Yes, loop `0x6a6788` | Always returns the same surface (`bridge:3666`) | Harmless with 1 buffer; with `BackBufferCount > 1` there are no distinct buffers (PRES-01/03) |
| `GetSwapChain` / `CreateAdditionalSwapChain` | 27 / 27 (medium) | `GetSwapChain` wrapper `0x6a8170` | Both return chain 0 (`bridge:3612`) | Additional chains without their own buffer (PRES-03) |
| `GetFrontBufferData` | 9 (medium) | Wrapper `0x6aa100` | Copy of the back buffer (documented deviation) | A screenshot sees the frame in progress (PRES-04) |
| `SetCursorPosition` | 51 (medium, noise) | Wrapper `0x6baeb0` | **No-op** (`bridge:3605`), by design: the macOS pointer follows the mouse | Games that reposition the cursor (PRES-05) |
| `CreateQuery(VCACHE)` | 4 (medium) + `Issue`/`GetData` (high) | Yes, D3DX `0xd78028`, `0xd78c75` | `NOTAVAILABLE` (`bridge:3899`) | D3DX tolerates it and goes on (Q-03) |
| `SetDialogBoxMode` | 92 (medium, noise) | Not verified | **Stub** `OK` (`bridge:3674`) | None known |
| `SetPaletteEntries` / `GetPaletteEntries` / `SetCurrentTexturePalette` | 20 / 7 / 3 (medium) | Not verified | **Stub** / stores the index (`bridge:4173`..`4181`) | No `A8P8` in the caps; no known effect (DEV-10) |
| `SetNPatchMode` / `GetNPatchMode` | 6 / 6 (medium) | Not verified | Only stores (`bridge:4192`) | No tessellation; the caps declare it off (DEV-08) |
| `SetClipStatus` | 5 (medium) | Not verified | Only stores (`bridge:4126`) | `ClipUnion` always 0 (DEV-10) |
| `EvictManagedResources` | 331 (medium, noise) | Not verified | **Stub** `OK` (`bridge:3565`) | None (Metal does not lose resources) |

Already covered, and Sims 2 does call them: `UpdateSurface` and `StretchRect` (D3DX, `0xdd425b`, `0xdd44d6`; Batch B), `CreateQuery(EVENT)` (`0x6a68d8`), `GetRasterStatus` (wrapper `0x6aa150`), `SetScissorRect` (`0x6b5756`) and `SetIndices`/`SetPixelShader`/`SetVertexShader`/`SetTextureStageState`/`SetSamplerState` from the DX layer.

---

## Method notes and limits

- Nothing was run: everything comes from reading the code. The rows marked "to be confirmed" need a game run with `MACKY_TRACE_DRAWS` and the `[x86 D3D9 fallbacks]` log to find out.
- Wine's and DXVK's behaviors are cited from memory; where there was doubt, "to be confirmed" was written.
- The rules in [AGENTS.md](../AGENTS.md) prevail: for doubtful behavior, the authority is the original executable (Sims 2 in `analisis.md`), then the game data, the manual and lastly Wine/DXVK. No row in this document justifies a made-up value on its own.
- Cross-check with `Sims2EP9.exe` (2026-11-30): the D3D9 call TSV types pointers by field offset, so many "sites" are methods of the game's own COM classes with the same offset. Only what was verified in the function counts as "Yes"; the rest stays as a bound or "to be confirmed". The `0x…` addresses are evidence for reopening the case in Ghidra, not game code.
