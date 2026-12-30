# Performance measurement

How the [How it is measured](../PLAN.md#-how-it-is-measured) section of `PLAN.md` is applied in practice. There are two levels:

1. **`d3d9_bench`**, a synthetic test in `macky-core`. It is for comparing two commits in minutes, without a game. It detects regressions in `render_core`, in the D3D9 bridge and in the migration to Metal 4.
2. **The packaged game against CrossOver and Sikarugir**, on the same Mac. It is the only thing that says whether a port is finished ([performance rule](../../AGENTS.md#performance-rule-translation-must-not-cost-extra)).

A `d3d9_bench` result never replaces measuring the game.

## Conditions (both measurements)

- Mac plugged into power, without **Low Power Mode**, with the lid open and the same external display in both runs.
- Close Xcode, browsers and anything that uses the GPU. No Time Machine or Spotlight indexing.
- The same resolution, graphics quality and vsync on all three sides. They are written down in the log.
- Each measurement is run **5 times** and the **median** is reported. A single run does not count.

## 1. `d3d9_bench`: before and after a change

`tools/d3d9_bench.cpp` creates an `IDirect3DDevice9` through the guest bridge (an `X86HybridExecutor` with a minimal x86 program that calls each method through the COM vtable, just like a game) and draws on the real Metal GPU, without a window. Each frame does `BeginScene`, `Clear`, N draws and `EndScene` + `Present`. Between draws it alternates:

| Every | What changes |
|---|---|
| draw | `SetVertexShaderConstantF` (4 registers) and `SetPixelShaderConstantF` (1) |
| 4 draws | `SetTexture` (4 textures of 64×64) |
| 8 draws | `SetStreamSource` (4 vertex buffers) |
| 16 draws | `ALPHABLENDENABLE`, `DESTBLEND`, `ZENABLE` and `MINFILTER` |
| 32 draws | shaders: `vs_2_0` + `ps_2_0` A, `vs_2_0` + `ps_2_0` B or fixed function |

The warm-up frames (`--warmup`) compile shaders and pipelines and are not measured. With `--warmup 0` the first frame comes out much slower (262 ms against about 10 ms for the following ones, with 500 draws on an M4 Pro): that is compilation, not drawing.

### Flags

| Flag | Default | What it does |
|---|---|---|
| `--draws N` | 5000 | draws per frame |
| `--frames F` | 3 | measured frames. With 100 or more it also reports the p99 |
| `--warmup W` | 1 | unmeasured frames at the start |
| `--verbose` | off | leaves the bridge log in the terminal instead of capturing it |

Exit code: `0` fine, `1` the run failed, `2` there were draws outside the GPU (the numbers are useless), `64` bad flag.

| `--runs N` | 1 | repeats in N new processes and gives the median, minimum and maximum of each field (table and `BENCHSTAT` line) |
| `--against BIN` | none | with `--runs`: alternates each run with another `d3d9_bench` binary and gives the difference in % |

### Modes that imitate Sims 2

Each mode changes the draw loop. It uses the game's device (`behavior=0x180`) and MANAGED buffers with usage 0x10. By default it measures 60 frames after 5 of warm-up. The default sizes are assumptions: the logs do not say how many vertices or bytes the game uses.

| Mode | What it repeats in each frame | Its own fields |
|---|---|---|
| `--pv` | 20 times: a 60-bone palette, `ProcessVertices` of 500 vertices with 33 instructions, and a draw of the result. `--pv-vs 11\|20\|30`, `--pv-verts`, `--pv-bones`, `--pv-post` (POSITIONT), `--pv-probe` (the 1-vertex probe at 0x400 bytes), `--pv-nodraw` | `us_pv`, `ns_per_vertex` |
| `--lock` | 200 times: `Lock`, write, `Unlock` and draw. `--lock-size`, `--lock-range`, `--lock-flags` (16 READONLY, 4096 NOOVERWRITE, 8192 DISCARD), `--lock-buffers` | `us_lock`, `us_unlock`, `us_draw` (includes the upload to the GPU) |
| `--tex` | 20 times: `LockRect` of level 0, write, `UnlockRect` and draw. `--tex-format`, `--tex-size`, `--tex-levels`, `--tex-count`, `--tex-dirty`, `--tex-update` (`UpdateTexture`) | `us_lock`, `us_unlock`, `us_updatetexture`, `us_draw` (includes the upload) |
| `--ffp` | 2,000 fixed-function draws with two lights and changing states. `--ffp-stages`, `--ffp-ps11`, `--ffp-projected` | `us_draw` |
| `--rtsync` | 200 draws of the default mode and, every `--sync-every` (50), Sims 2's wait for the GPU without a query (`0x6a50c0`): `SetRenderTarget` to a 16×16 one, `Clear`, `LockRect` (checks the color), `UnlockRect`. `--sync-draw` draws instead of clearing (the read does have to wait) | `us_lock` |

In the modes, `--draws` are operations and `us_per_draw` is the cost of one complete operation. The writes the game would do count in the frame, but not in `us_lock`.

```sh
build/d3d9_bench --pv --runs 9
build/d3d9_bench --lock --lock-range 4096 --lock-flags 4096 --runs 9
build/d3d9_bench --tex --tex-format a8 --tex-dirty 32 --runs 9
build/d3d9_bench --ffp --runs 9 --against ../otro/build/d3d9_bench   # another commit
```

Two measurements at the same time get in each other's way. Run only one and write down the load, which appears on the first line.

### Bridge diagnostic switches

| Variable | What it does |
|---|---|
| `MACKY_D3D9_STATS=N` | every N `Present`, one line per frame with calls, draws, `ProcessVertices` vertices, KB of `Lock` and uploads to the GPU; then the 16 most expensive methods. The `Lock` and `ProcessVertices` times are the ones case (a) of the audit asks for |
| `MACKY_D3D9_SWVP_CONSTS=256..8192` | `MaxVertexShaderConst` advertised with `SetSoftwareVertexProcessing(TRUE)`. Without the variable: 256. Diagnostic only |

The error log (`hr=0x8…`) is cut off at 40 per method, not at 40 for all of D3D9. The last line warns about it.

### What it reports

| TSV field | What it is |
|---|---|
| `ms_per_frame`, `fps` | wall time per frame on the game thread and its equivalent in FPS |
| `max_frame_ms` | the slowest of the measured frames |
| `us_per_draw` | total frame time divided by the draws: the real cost of a draw with its state changes |
| `us_draw_call` | only the `DrawPrimitive` call, from when the guest makes it until it returns |
| `thread_cpu_ms_per_frame` | CPU of the game thread per frame (`CLOCK_THREAD_CPUTIME_ID`) |
| `cpu_ms_per_frame` | CPU of the whole process per frame, user + system (`getrusage`). Includes the Metal driver threads |
| `rss_mb` | peak RSS of the process (`ru_maxrss`) |
| `footprint_mb` | `phys_footprint` at the end: what Activity Monitor calls "Memory" |
| `gpu` | `1` if the bridge log says `renderer: Metal GPU` and the logged `Present` calls have `cpu=0 fallbacks=0` |

The per-category table (`DrawPrimitive`, `Set*ShaderConstantF`, `SetTexture`…) shows how much each type of call costs. The cost of a trivial `Set*` is almost entirely the guest → host → guest round trip, so it serves as a floor for knowing how much the real work of each method adds.

What it does not measure: GPU time (Metal executes in parallel and `Present` does not wait for it to finish) or presentation on screen. Metal System Trace is for that (section 2).

### Procedure

`d3d9_bench` is a CMake executable linked against `macky_core`. It ends up in `build/d3d9_bench`.

```sh
# 1. Baseline, on the "before" commit
cmake --build build --target d3d9_bench
for i in 1 2 3 4 5; do build/d3d9_bench | grep '^BENCH'; done > /tmp/bench-antes.tsv

# 2. Apply the change (or switch commit), rebuild and repeat
cmake --build build --target d3d9_bench
for i in 1 2 3 4 5; do build/d3d9_bench | grep '^BENCH'; done > /tmp/bench-despues.tsv

# 3. Median of each field (replace us_per_draw with the one you care about)
med() { grep -o "$2=[0-9.]*" "$1" | cut -d= -f2 | sort -n | sed -n 3p; }
for f in us_per_draw us_draw_call thread_cpu_ms_per_frame rss_mb; do
  echo "$f  antes=$(med /tmp/bench-antes.tsv $f)  despues=$(med /tmp/bench-despues.tsv $f)"
done
```

Shortcut: `tools/macky measure antes="<viejo>/build/d3d9_bench" despues="build/d3d9_bench" --lines ^BENCH` does steps 1–3 in one call, with alternating runs and a noise/CHANGE verdict at 3 %.

To compare two commits without touching the working tree, use a `git worktree` with its own `build/`.

Proposed criterion (it does not come from `PLAN.md`; adjust it with data): a difference smaller than 3 % in the median is noise. If `us_per_draw` or `thread_cpu_ms_per_frame` go up 3 % or more, it is a regression and it is explained in the commit before moving on.

Before accepting a change, also run a game-like load, with many short frames:

```sh
build/d3d9_bench --draws 1500 --frames 300 --warmup 2
```

**Migration to Metal 4** ([docs/dxmt-metal4-estudio.md](dxmt-metal4-estudio.md)): since step 6 there is `MACKY_GPU_LEGACY=1`, which goes back to the Metal 3 path. With it, before and after are measured with the same binary:

```sh
MACKY_GPU_LEGACY=1 build/d3d9_bench | grep '^BENCH'   # Metal 3
build/d3d9_bench | grep '^BENCH'                      # Metal 4
```

`d3d9_bench` measures time, not images. The visual safety net of each step is the reference images of `test_d3d9_bridge` (step 0 of the study).

## 2. The game against CrossOver and Sikarugir

The same scene is measured in all three: the MackyGames `.app`, the game in CrossOver and the game in Sikarugir. The scene has to be repeatable: a fixed saved game, the same camera and 60 seconds without touching anything. When possible, also Windows on similar hardware, as a reference.

In CrossOver and Sikarugir **each graphics backend is measured separately** (DXVK and D3DMetal). Each one counts as a row in the log.

### Finding the process

```sh
pgrep -fl "Sims2EP9"          # the .exe inside Wine (CrossOver / Sikarugir)
pgrep -fl "Sims 2"            # the binary of the MackyGames .app
```

With Wine the process may be called `wine64-preloader` or like the `.exe`. Always use the PID, not the name.

### Metal System Trace: FPS, 1 % low and stutters

```sh
xcrun xctrace record --template 'Metal System Trace' --attach <PID> \
  --time-limit 60s --output ~/Desktop/<juego>-<capa>-mst.trace
```

- **Average FPS**: presentations per second of the process. In Instruments, the process's *Display* track. In the export, the `ca-client-present-request` and `displayed-surfaces-per-second` tables.
- **1 % low**: sort the times between consecutive presentations. With the 99th percentile (p99), 1 % low = 1000 / p99 in ms.
- **Stutters**: frames above 2× the median and compiler activity during play (table `graphics-compiler-activity-intervals`). In MackyGames, after "Preparing shaders" ("Preparando shaders"), that table must be empty: if not, it is a manifest bug ([PLAN.md](../PLAN.md#-shaders-everything-is-translated-at-install-time)).
- **GPU time per frame**: table `metal-gpu-intervals`.

To export a table to XML and process it:

```sh
xcrun xctrace export --input <archivo>.trace --toc            # lists the tables (schema=…)
xcrun xctrace export --input <archivo>.trace \
  --xpath '/trace-toc/run[@number="1"]/data/table[@schema="ca-client-present-request"]' \
  > presentaciones.xml
```

The table names were checked with `xctrace` 27.2 on `d3d9_bench`. Since the bench does not present to a window, `ca-client-present-request` comes out empty there. Check the `--toc` of your version before automating. There is no script yet that computes FPS and 1 % low from the XML: for now they are read in Instruments.

### Time Profiler: translation CPU per frame

```sh
xcrun xctrace record --template 'Time Profiler' --attach <PID> \
  --time-limit 60s --output ~/Desktop/<juego>-<capa>-tp.trace
```

In Instruments: *Call Tree* with *Invert Call Tree* turned on and the library column visible. Add up the samples of the translation layer and divide by the frames of the same window (they come from the Metal System Trace):

| Layer | What counts as translation |
|---|---|
| MackyGames | `macky_core` (D3D9 bridge, `MetalBackend`, Win32 shims) and the `x86_recomp` dispatcher. The game's recompiled code does **not** count |
| CrossOver / Sikarugir | Wine (`ntdll.so`, `wined3d`, `user32`…), DXVK + MoltenVK or D3DMetal, and Rosetta 2 (`oahd`/`libRosettaRuntime`) |

The export table is `time-profile`.

### Resident memory

Every second during the same 60 s. The peak and the average are reported:

```sh
while kill -0 <PID> 2>/dev/null; do ps -o rss= -p <PID>; sleep 1; done > rss.txt
sort -n rss.txt | tail -1                                     # peak (KB)
footprint <PID> | tail -3                                     # phys_footprint, same as Activity Monitor
```

In CrossOver and Sikarugir, also add `wineserver` and Wine's helper processes for that bottle. They are part of the cost.

### Energy and temperature

The `xctrace` *Power Profiler* instrument does not work on macOS (only iOS and iPadOS). `powermetrics` is used instead:

```sh
sudo powermetrics --samplers cpu_power,gpu_power,thermal -i 1000 -n 60 > energia.txt
grep -E "Combined Power|CPU Power|GPU Power" energia.txt      # mW, one line per second
grep -i "pressure level" energia.txt                          # Nominal / Fair / Serious / Critical
```

The average *Combined Power* in mW and the worst thermal level are reported. It measures the whole Mac, so it is only valid if nothing else is running.

### Launch to the menu

Stopwatch from the double click until the interactive main menu, 5 times, median. In MackyGames it does not include the first run with "Preparing shaders": that one is measured separately and written down.

## Log

One row per run (median of 5). It goes in the game's `AGENTS.md`, next to its budget, or in its `docs/`. For `d3d9_bench`, in the commit that changes performance.

| Date | Mac (chip, RAM) | macOS | Layer | Version | Backend | Scene / resolution | Avg FPS | 1 % low | Translation CPU (ms/frame) | Peak RSS (MB) | Stutters | Energy (mW) | Launch (s) | Result |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| YYYY-MM-DD | M_ Pro, __ GB | 26.x | MackyGames | commit `abc1234` | Metal | | | | | | | | | |
| | | | CrossOver | 25.x | DXVK | | | | | | | | | |
| | | | CrossOver | 25.x | D3DMetal | | | | | | | | | |
| | | | Sikarugir | x.y | DXVK | | | | | | | | | |
| | | | Sikarugir | x.y | D3DMetal | | | | | | | | | |

**Result**: `wins` only if MackyGames beats the best CrossOver and Sikarugir row in average FPS, 1 % low, CPU, RSS and energy, and has zero stutters. Otherwise, `loses on <metric>`, and the port is not finished.

### `d3d9_bench` reference

| Date | Mac | macOS | Commit | Command | ms/frame | us/draw | us DrawPrimitive | Thread CPU (ms/frame) | Peak RSS (MB) | gpu |
|---|---|---|---|---|---|---|---|---|---|---|
| 2026-11-30 | M4 Pro, 24 GB | 27.2 | `533b58d` + uncommitted local changes | `d3d9_bench` (5000 × 3, warmup 1), single run | 77.7 | 15.5 | 8.1 | 77.5 | 41.3 | 1 |

In that run, a trivial `Set*` cost 2.1–3.0 µs: that is today's floor for the guest → host round trip.

### Batch 1 baselines (2026-12-02)

M4 Pro, Release, median (minimum–maximum) of 9 runs. Load between 5 and 7, with other sessions compiling: it is not an idle Mac. All with `gpu=1`. Times in µs unless stated otherwise.

| Command | Complete operation | Detail |
|---|---|---|
| `--pv` (vs_1_1) | 240.6 (236.2–246.2) | **462.1 ns per vertex** (452.6–472.0) |
| `--pv --pv-vs 20` | 239.0 (237.0–242.1) | 457.9 ns per vertex (453.1–464.2) |
| `--pv --pv-vs 30` | 238.8 (237.2–242.8) | 458.0 ns per vertex (454.7–465.1) |
| `--pv --pv-post` | 242.8 (241.1–245.2) | 451.0 ns per vertex (446.6–454.9) |
| `--pv --pv-nodraw` | 229.2 (226.3–232.3) | 455.3 ns per vertex (449.7–461.4) |
| `--pv --pv-probe` | 3.72 (3.53–3.76) | `us_pv` 2.270 (2.176–2.341) |
| `--lock` | 20.97 (20.73–21.77) | lock 1.315; unlock 1.922; draw 13.05 |
| `--lock --lock-flags 8192` (DISCARD) | 18.74 (18.54–19.03) | lock 0.465; unlock 1.171; draw 12.17 |
| `--lock --lock-range 4096` | 17.19 (16.99–17.59) | lock 0.600; unlock 0.363; draw 12.26 |
| `--lock --lock-range 4096 --lock-flags 4096` | 3.34 (3.05–3.70) | lock 0.470; unlock 0.287; draw 2.02 |
| `--lock --lock-flags 16` (READONLY) | 3.61 (3.58–3.69) | lock 1.207; unlock 0.215; draw 1.66 |
| `--tex` (mix) | 62.3 (60.9–64.8) | lock 2.24; unlock 2.80; draw 51.6 |
| `--tex --tex-format a8` | 82.3 (80.2–83.3) | draw 73.3 |
| `--tex --tex-format a4r4g4b4` | 104.9 (102.2–105.6) | draw 94.1 |
| `--tex --tex-format r8g8b8` | 95.0 (93.6–96.7) | draw 81.4 |
| `--tex --tex-format a8r8g8b8` | 76.0 (74.6–76.4) | draw 59.7 |
| `--tex --tex-format dxt3` | 24.6 (23.5–25.2) | draw 16.1 |
| `--tex --tex-dirty 32` | 59.4 (58.5–61.2) | draw 50.7: changing one corner costs almost the same as changing everything |
| `--tex --tex-update` | 63.6 (62.8–65.3) | `UpdateTexture` 2.88; draw 50.4 |
| `--tex --tex-update --tex-dirty 32` | 63.7 (61.5–64.4) | `UpdateTexture` 2.78; draw 51.6 |
| `--ffp` | 2.224 (2.161–2.281) | draw 1.836 |
| `--ffp --ffp-stages 4` | 3.116 (2.947–3.131) | draw 2.577 |
| `--ffp --ffp-ps11 1` | 1.765 (1.732–1.796) | draw 1.382 |

**Cost of batch 1 in the default mode** (`us_per_draw`, alternating):

| Comparison | 5,000 × 3 | 1,500 × 300 |
|---|---|---|
| Branch against `main` (75d8fe3), each with its own bench, 11 runs, two passes | +0.98 % and +0.93 % | +1.94 % and +1.07 % |
| Only the bridge, switched off: the same new bench in both, 21 runs | +0.21 % | +0.48 % |
| `MACKY_D3D9_STATS` on against `main`, 11 runs | not measured | +3.30 % |

Everything is below 3 %. The second row compares only the bridge; the difference from the first points to the bench, without further tests.

### The four suspect commits (case (a))

The same `d3d9_bench` built at each commit, 9 rounds alternating the binaries and which one goes first. `us_per_draw`, median and change against 7c26942:

| Test | 7c26942 | fb712c9 | 28bed9a | a6e5bc5 | 4989807 |
|---|---|---|---|---|---|
| `--ffp` | 1.894 (1.856–1.926) | 2.175 (+14.8 %) | 2.145 (+13.3 %) | 2.132 (+12.6 %) | 2.152 (+13.6 %) |
| `--ffp --ffp-stages 1` | 1.690 (1.678–1.718) | 1.947 (+15.2 %) | 1.950 (+15.4 %) | 1.953 (+15.6 %) | 1.953 (+15.6 %) |
| `--ffp --ffp-stages 4` | 2.769 (2.708–2.949) | 2.912 (+5.2 %) | 2.975 (+7.4 %) | 3.003 (+8.5 %) | 3.006 (+8.6 %) |
| `--ffp --ffp-ps11 1` | 1.587 (1.567–1.661) | 1.738 (+9.5 %) | 1.709 (+7.7 %) | 1.719 (+8.3 %) | 1.717 (+8.2 %) |
| `--ffp --ffp-ps11 1 --ffp-projected 1` | 1.599 (1.588–1.657) | 1.748 (+9.3 %) | 1.732 (+8.3 %) | 1.740 (+8.8 %) | 1.751 (+9.5 %) |
| `--ffp` with `MACKY_GPU_LEGACY=1` | 1.907 (1.789–1.924) | 2.066 (+8.3 %) | 2.109 (+10.6 %) | 2.133 (+11.9 %) | 2.116 (+11.0 %) |
| default | 2.267 (2.233–2.352) | 2.343 (+3.4 %) | 2.333 (+2.9 %) | 2.359 (+4.1 %) | 2.349 (+3.6 %) |
| `--lock` | 21.655 (21.168–22.290) | +1.8 % | +2.5 % | +0.2 % | +1.5 % |
| `--tex` | 63.426 (61.125–65.590) | −0.3 % | +0.7 % | 0.0 % | +0.4 % |
| `--pv --pv-post` (ns per vertex) | 457.7 (451.2–461.8) | +1.7 % | −0.8 % | −0.1 % | 0.0 % |
| `--pv --pv-probe --pv-post` (`us_pv`) | 1.155 (1.127–1.204) | −0.3 % | −0.6 % | +0.3 % | −0.8 % |

Load: 4 to 22 during the fixed-function rows and 10 to 19 in the others (`default`: 4). The first fixed-function pass, with a load of 2.5 to 3.5, gave the same result on `--ffp`: +14.3 % at fb712c9.

What this shows:

- **fb712c9 raises the CPU cost of a fixed-function draw** by between 0.14 and 0.28 µs (5 to 15 %). The range does not overlap with 7c26942's on `--ffp` with 1 or 2 stages.
- 28bed9a, a6e5bc5 and 4989807 do not add a cost above the noise in these tests.
- **It does not explain the game's drop.** With 3,400 draws, all fixed-function, 0.28 µs is about 0.95 ms per frame. The bench measures neither the GPU nor the path the game takes when it sees 8192.

Other changes between 4989807 and the branch, without isolating the commit: `us_lock` of `--lock` drops 52 % (2.725 to 1.310) and `us_pv` of `--pv-probe` almost doubles (1.146 to 2.242).
