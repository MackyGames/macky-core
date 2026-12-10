# macky-core tools

They are internal: the games link only the `macky_core` library. None of this goes into the `.app`.

## After cloning

Git does not run anything when cloning, so there is a single command:

```bash
tools/preparar.sh --instalar
```

`tools/preparar.sh` (or `--revisar`) only shows what is missing. External tools end up in `.externas/` of the main checkout, outside git and shared by the worktrees. `externas.lock` pins version, official URL and SHA-256. With `--ghidra-desde <folder>` it copies an already installed Ghidra instead of downloading it. It never runs `brew`: it prints the command.

## `tools/macky`

| Command | What for |
|---|---|
| `macky analizar <exe>` | Summary of the Windows executable; `--salida` fills in the analysis template |
| `macky brechas <exe>` | Imports against the real shims. "Implemented" = there is a handler, not that it is faithful; it does not see COM or `GetProcAddress` |
| `macky log <archivo>` | Groups a log and suggests rows for `docs/sintomas.md` (candidates) |
| `macky funcion 0x… --re <juego>/re` | Function, who calls it, what it calls, strings |
| `macky barrido correr\|resumen\|comparar` | Sweep of D3D9 or DXIL shaders from a folder and comparison of two sweeps (see below) |
| `macky probar` | Builds and runs `ctest` in the three modes; takes `/tmp/macky_bench.lock` |
| `macky correr <.app\|exe> [--hasta REGEX] [--fallo REGEX] [--max SEG] [--quieto SEG] [--env K=V]` | Runs the game and waits **in a single call** until the log shows `--hasta`, for a crash (summarizes the `.ips`), a hang or the cap; closes it with SIGTERM and returns the already summarized log. Replaces the launch, `pgrep`, `sleep` and `tail` cycle. Takes the shared turn while it runs (`--sin-candado` to not take it). If the game ran a script (`--env MACKY_GUION=…`, see `docs/guion.md`) the summary includes its `MACKY_GUION` lines |
| `macky medir NOMBRE="CMD" [NOMBRE="CMD"…] [--veces 5] [--lineas REGEX] [--igual REGEX] [--umbral 3]` | Runs each variant N times, alternating, and gives the median [min–max] of each `key=number` field of the output and of the wall time (`pared_s`); flags **CAMBIO** if the median differs by ≥ `--umbral` % from the first variant. `--igual REGEX` requires those lines to come out identical in every run. A variant can start with `VAR=value` (e.g. `MACKY_GPU_LEGACY=1`). Takes the shared turn. Replaces the `for i in 1 2 3 4 5` loop of [docs/medicion.md](../docs/medicion.md). E.g.: `macky medir metal4="build/d3d9_bench --pv" legacy="MACKY_GPU_LEGACY=1 build/d3d9_bench --pv" --lineas ^BENCH` |
| `macky tokens [--proyecto REPO] [--corte FECHA]` | Cost of each chat in its local transcripts (`~/.claude/projects`): responses, context each response rereads and total input, before and after a cutoff (by default, when the `tools/macky` hint came in), with the manual round trips per 100 responses (watching the game, reading logs, building, `ctest`, `objdump`, messages between chats) and how much `tools/macky` is used. That shows whether a tool really saves anything. Sends nothing off the Mac |
| `macky nuevo <juego>` | A game's base folder, without `git init`: plan, rules, `README.md`, `LICENSE` (MIT) and `.gitignore` from `tools/plantillas/`, `docs/analisis.md` and `guiones/` (README + `arranque.txt` ready to fill in; see [docs/guion.md](../docs/guion.md)), and the repo kit in `.github/` |
| `macky repos sync [--apply] [--repo X] [--into CHECKOUT]` | Repo kit. Labels from `tools/plantillas/labels.tsv` (create/update; dry run by default; lists labels not in the TSV). `--into` copies `tools/plantillas/github/` into a checkout of that repo as `.github/` (issue forms, PR template, `CODEOWNERS`, `dependabot.yml`, `labeler.yml`, callers pinned to a macky-core SHA with `--core-ref`). `--prune` deletes the extra labels after moving type labels to issue types: **only with Esteban's OK**. `macky repos list` shows the 18 repos and their kind |

A new command is a file in `macky_cli/` with `AYUDA`, `configurar(parser)` and `ejecutar(args)`.

### Hook that suggests `tools/macky`

`tools/hooks/sugerir_macky.py` is a Claude Code `PreToolUse` hook. When a chat inside MackyGames is about to run bare `ctest`, `pgrep`/`ps`, `tail`/`grep` on a `.log` or `objdump -d`, it adds a line to the context with the `tools/macky` command that does the same in a single call. It never blocks and each suggestion appears once per session. It is registered in Esteban's `~/.claude/settings.json` (`hooks.PreToolUse`, matcher `Bash`); to turn it off, delete that entry.

`tools/hooks/aviso_contexto.py` is a `PostToolUse` hook (matcher `*`). It reads from the transcript how many tokens the last response reread and, once past 200k, warns once per step (200k, 300k, 400k…): the user with one line and the model with the instruction to close the current milestone and propose continuing in a new session with a short summary. A chat's cost is responses × context (see `macky tokens`), so cutting off in time is the biggest saving. It only reads the last MiB of the transcript; it never blocks. `MACKY_CONTEXTO_UMBRAL` and `MACKY_CONTEXTO_PASO` change the steps. Registered in `~/.claude/settings.json` (`hooks.PostToolUse`).

**Both hooks also work in Antigravity.** `tools/hooks/agentes.py` recognizes the caller: Claude Code sends `session_id`/`transcript_path` and accepts `additionalContext`; Antigravity sends `conversationId`/`transcriptPath`/`hookEventName` (camelCase) and only allows injecting context from `PreInvocation` with `injectSteps`, because its `PreToolUse` only decides to allow or block and its output is strictly validated (that is why, in Antigravity, the hooks always return valid JSON, `{}` if there is nothing to say). In Antigravity, `sugerir_macky.py` looks at the `run_command`s of the last response in the transcript and `aviso_contexto.py` reads `input_tokens + cache_read_tokens` from the last `PLANNER_RESPONSE`. Registration: `hooks.json` with a `macky` hook (`PreInvocation`) in `~/.gemini/antigravity/` (Antigravity 2.0), `~/.gemini/antigravity-ide/` and `~/.gemini/antigravity-cli/`; turn it off with `"enabled": false` or from Antigravity's *Manage Hooks*. The format came from the `hooks.json` documentation that ships with its `language_server`.

`tools/hooks/kb_pendientes.py` collects the `KB-PENDIENTE:` blocks returned by the agents in [agents/](../agents/README.md) into `~/Library/Application Support/MackyGames/kb-pendientes.md` (outside git), with date, tool, agent and folder; the same block is not noted twice and `KB-PENDIENTE: none` (or the older `KB-PENDIENTE: ninguno`) notes nothing. Claude Code: `SubagentStop` in `~/.claude/settings.json` (reads `last_assistant_message` or the subagent's transcript). Antigravity: `Stop` event of the `macky` hook in `hooks.json` (reads the last `PLANNER_RESPONSE`). It never blocks. The `curador-kb` agent curates and deletes those entries. `MACKY_KB_PENDIENTES` changes the file (tests).

### `macky barrido`: what changed and what broke between two versions of macky-core

It translates a folder of shaders a game has already seen and saves one TSV per sweep (metadata only: SHA-256 of the input, name, stage, profile, status `ok|failed|skipped`, reason, SHA-256 of the MSL or metallib, ms). Sweeps go **outside the repo**: by default in `~/Library/Application Support/MackyGames/barridos/<juego>/<etiqueta>.tsv`, and the tool refuses to write inside the checkout. The game's bytes are only read.

```bash
cmake --build build --target macky_formatos          # the sweep engine: macky_formatos shaders d3d9|dxil <folder>
# D3D9 (SM1-3 bytecode or asm): the bridge cache stores the bytecode in <cache>/bytecode/<hash>.bin
tools/macky barrido correr d3d9 "$HOME/Library/Application Support/MackyGames/The Sims 2/shader_cache/bytecode" --juego sims2 --etiqueta antes
#   ...change macky-core, rebuild macky_formatos...
tools/macky barrido correr d3d9 <the same folder> --juego sims2 --etiqueta despues [--metal]
tools/macky barrido comparar antes despues --juego sims2      # without arguments: the two most recent for --juego
tools/macky barrido resumen antes --juego sims2               # by status and reason
# DXIL / DXBC / .hlslc (AoM): converts with metal-shaderconverter (no CLI: stays "skipped")
tools/macky barrido correr dxil <folder> --juego aom --etiqueta antes [--msc <path>]
```

- **`comparar`** groups by input hash: regressions (it used to translate and now fails), fixed, new failures (were not there before), changed output (different MSL or metallib), changed reason, skipped, only in one of the two, and equal. **It exits with 1 if there are regressions**, 2 if the files are unusable (another type, another format). `--completo`, `--json`, `--salida` as in the other commands.
- `--metal` (D3D9) also compiles each MSL with Metal in the same process: a failure there counts as `failed` with the reason `metal: ...`. `--msl-dir <folder>` saves each MSL or metallib (outside the repo).
- Same translator (identical `# tool` in both sweeps) and different MSL means something is not deterministic: look into it. The metallib hash depends on the converter version.
- The binary is looked up in `--bin`, `$MACKY_FORMATOS_BIN` and `build/macky_formatos`.

## x86 CPU certifier (`x86_certify`)

`build/x86_certify` generates integer instruction forms (ALU, groups `80/81/83`, `F6/F7`, `inc`/`dec`, shifts and rotates by 1, immediate and `cl`, `imul`, `bt*`, `bsf`/`bsr`, `shld`/`shrd`, `cmovcc`, `setcc`, `movzx`/`movsx`, `xadd`, `cmpxchg`, `xchg`, `lea`…) in 8, 16 and 32 bits, on registers and on memory, each with 16 random states. `build/x86_certify_native` runs the same under Rosetta as x86_64 and gives the expected result; then the **interpreter** and the **lifter's ARM64 code** (`LiftModule` compiled with clang) run it, and registers, defined flags and 16 bytes of memory are compared. A self-test forces failures (changed instruction, one bit in a register, flag and memory) and requires seeing them.

```bash
build/x86_certify --conocidas tools/x86_certify_conocidas.txt          # the same as ctest -R x86_certify (~13 s)
build/x86_certify --formas '^(shld|shrd)' --solo-interp --estados 64    # one family, more states
```

`tools/x86_certify_conocidas.txt` lists the already known failures (`interp <form>` / `lifter <form>`); ctest fails only on a new one, and when a known one starts passing it says so ("YA PASA") so it can be deleted. A form the engine does not support is skipped on its own and shows up as a failure with the error. Out for now: xmm, x87 and jumps (that stays in `x86_difftest_fp` and `x86_difftest`). Mechanism taken from daisy's certifier ([docs/daisy-estudio.md](../docs/daisy-estudio.md)); the code is our own.

## `macky_recomp`: the whole `.exe` to ARM64 in one run

```bash
build/macky_recomp <game.exe> --out <module.dylib>                       # static, no coverage
build/macky_recomp <game.exe> --static --coverage <dir> --out <module.dylib>  # static ∪ coverage
build/macky_recomp <game.exe> --coverage <dir> --out <module.dylib>      # only what the game executed (previous behavior)
```

Without `--coverage` (or with `--static`) it translates all of `.text` like daisy: `macky/x86_static_discovery.hpp` finds the functions (entry point, exports, `call` targets, relocations or, if the exe has none, code pointers in the data sections, `push offset fn`, prologues, `jmp/call [abs32]` slots that are not imports, undecoded gaps and the points where the SecuROM VM resumes after a `jmp [slot]`) and each candidate goes through a speculative decode with the lifter's decoder (no invalid bytes, no starting in the middle of a known instruction, no jumping outside the code). `switch` tables yield their cases (length from MSVC's `cmp idx, N; ja`) and are never roots. With `--coverage` as well, the coverage adds what the static pass did not see (thunks into SecuROM, obfuscated code) and its edges name indirect targets, but what the game did not execute is no longer left untranslated. The output says how many functions each source found, how many from the coverage it missed and what share of `.text` ends up native (`native code: … %`). For a new game it is the first step: a module that works without having played. The interpreter remains for whatever is missing. `--lift-section .securom` also works without coverage (roots from calls and slots).

**Per-game base:** the static module is the starting point, not the goal. Each game tests it with its script, decides whether it uses static, coverage or the union, fixes what fails and sends to macky-core what serves everyone (Sims 2 stays on coverage).

## Ghidra

- `ghidra/importar.sh <exe> --re <juego>/re [--completar]` creates the project; `completar.sh` exports C and `xrefs.sqlite`. What is extracted from the game never goes into git, and `--re` cannot be under a folder whose name starts with a dot (Ghidra rejects it).
- `ghidra/build_decompiler.sh` builds the arm64 decompiler without editing sources. Ghidra 12.1.4 does not ship it for Mac and its Makefile hard-codes x86_64.

## From a game

`MACKY_BUILD_TOOLS` and `MACKY_BUILD_TESTS` are OFF when coming in through `add_subdirectory`. `macky_recomp`, `macky_semilla` and `macky_pso_seed` are requested by name: `cmake --build build --target macky_recomp`.

## CI (`tools/ci/`, `.github/workflows/`)

GitHub's macOS runners have no Metal 4, so `ctest` never runs in Actions; the checks run on ubuntu.

| Workflow | What it does |
|---|---|
| `checks.yml` (reusable) | gitleaks on the new commits, forbidden files (tracked-but-ignored, > 2 MB, `.dylib`, game data, keys; `allow-paths` for fixtures), conventional PR title, actionlint + zizmor. Every repo calls it from its own `checks.yml`, pinned by SHA |
| `full-build.yml` (reusable) | macOS compile-only job, only on PRs with the `full-build` label. Game repos need `MACKY_BOT_APP_ID` / `MACKY_BOT_PRIVATE_KEY` to check out macky-core; without them it says so and skips |
| `ci.yml` | macky-core: `checks.yml` + locale parity (`tools/ci/check_locale.py`) + seed tools built on Linux (`tools/ci/build_seed_tools.sh`) with the importer and repo-kit tests + cache-worker tests + osv-scanner |
| `pr-labeler.yml` | area labels from changed paths (`.github/labeler.yml`), `pull_request_target`, no PR code checked out |
| `cache-import.yml` | global daily shared-cache import (see `infra/cache-worker/README.md`) |
| `daily-health.yml` | read-only look at the 18 repos (kit present, main green, stuck import PRs, old PRs); keeps one issue "Daily health check" open while something is wrong |
| `weekly-security.yml` | gitleaks over the whole history and osv-scanner over the lockfiles of the 18 repos; keeps one issue "Weekly security review" |

Tools in the workflows are pinned: actions by commit SHA (tag in a comment), binaries by version and SHA-256. Dependabot (`.github/dependabot.yml`) proposes the bumps weekly with a 7-day cooldown.
