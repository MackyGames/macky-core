# macky-core tools

They are internal: the games link only the `macky_core` library. None of this goes into the `.app`.

## After cloning

Git does not run anything when cloning, so there is a single command:

```bash
tools/prepare.sh --install
```

`tools/prepare.sh` (or `--check`) only shows what is missing. External tools end up in `.externas/` of the main checkout, outside git and shared by the worktrees. `externas.lock` pins version, official URL and SHA-256. With `--ghidra-from <folder>` it copies an already installed Ghidra instead of downloading it. It never runs `brew`: it prints the command.

## `tools/macky`

| Command | What for |
|---|---|
| `macky analyze <exe>` | Summary of the Windows executable; `--output` fills in the analysis template |
| `macky gaps <exe> [--root DIR]` | Imports against the real shims. "Implemented" = there is a handler, not that it is faithful; it does not see COM or `GetProcAddress` |
| `macky log <file> [--symptoms MD] [--errors N] [--frequent N]` | Groups a log and suggests rows for `docs/sintomas.md` (candidates) |
| `macky function 0x… --re <game>/re [--ghidra\|--no-ghidra]` | Function, who calls it, what it calls, strings |
| `macky sweep run\|summary\|compare` | Sweep of D3D9 or DXIL shaders from a folder and comparison of two sweeps (see below) |
| `macky test [--mode normal\|mtl\|legacy\|all] [-R REGEX] [--no-build] [--wait SEC]` | Builds and runs `ctest` in the three modes and shows only the failures; takes `/tmp/macky_bench.lock` |
| `macky run <.app\|exe> [--until REGEX] [--fail REGEX] [--max SEC] [--idle SEC] [--env K=V]` | Runs the game and waits **in a single call** until the log shows `--until`, for a crash (summarizes the `.ips`), a hang or the cap; closes it with SIGTERM and returns the already summarized log. Replaces the launch, `pgrep`, `sleep` and `tail` cycle. Takes the shared turn while it runs (`--no-lock` to not take it, `--keep-running` to leave the game open after `--until`). If the game ran a script (`--env MACKY_GUION=…`, see `docs/guion.md`) the summary includes its `MACKY_GUION` lines |
| `macky measure NAME="CMD" [NAME="CMD"…] [--runs 5] [--warmup N] [--field REGEX] [--lines REGEX] [--same REGEX] [--threshold 3]` | Runs each variant N times, alternating, and gives the median [min–max] of each `key=number` field of the output and of the wall time; flags a **change** if the median differs by ≥ `--threshold` % from the first variant. `--same REGEX` requires those lines to come out identical in every run. A variant can start with `VAR=value` (e.g. `MACKY_GPU_LEGACY=1`). Takes the shared turn. Replaces the `for i in 1 2 3 4 5` loop of [docs/medicion.md](../docs/medicion.md). E.g.: `macky measure metal4="build/d3d9_bench --pv" legacy="MACKY_GPU_LEGACY=1 build/d3d9_bench --pv" --lines ^BENCH` |
| `macky tokens [--project REPO] [--cutoff DATE]` | Cost of each chat in its local transcripts (`~/.claude/projects`): responses, context each response rereads and total input, before and after a cutoff (by default, when the `tools/macky` hint came in), with the manual round trips per 100 responses (watching the game, reading logs, building, `ctest`, `objdump`, messages between chats) and how much `tools/macky` is used. That shows whether a tool really saves anything. Sends nothing off the Mac |
| `macky new <game> [--dest DIR] [--title TEXT]` | A game's base folder, without `git init`: plan, rules, `README.md`, `LICENSE` (MIT) and `.gitignore` from `tools/templates/`, `docs/analisis.md` and `guiones/` (README + `arranque.txt` ready to fill in; see [docs/guion.md](../docs/guion.md)), and the repo kit in `.github/` |
| `macky release <App.app> --out DIR [--identity … --notary PROFILE --key FILE] [--draft OWNER/REPO]` | What a player downloads, from a built app: signs it, makes the `.dmg` with the game's own window and the `.zip` of the updates, and can leave them in a draft Release. Never publishes. Guide: [docs/release.md](../docs/release.md) |
| `build_sdl.sh` | SDL for players' Macs (macOS 26), once per Mac; `macky release` puts it in every app |
| `macky repos sync [--apply] [--repo X] [--into CHECKOUT]` | Repo kit. Labels from `tools/templates/labels.tsv` (create/update; dry run by default; lists labels not in the TSV). `--into` copies `tools/templates/github/` into a checkout of that repo as `.github/` (issue forms, PR template, `CODEOWNERS`, `dependabot.yml`, `labeler.yml`, callers pinned to a macky-core SHA with `--core-ref`). `--prune` deletes the extra labels after moving type labels to issue types: **only with Esteban's OK**. `macky repos list` shows the 18 repos and their kind |

Every command takes `--full` (no trimming), `--json` (all the data) and `--output FILE` (full output to a file, summary on screen) where it prints a report.

A new command is a file in `macky_cli/` with `HELP`, `configure(parser)` and `run(args)`; it is discovered on its own.

**Old Spanish names (transition).** The commands were renamed to English in [#90](https://github.com/MackyGames/macky-core/issues/90). The old names still work for one transition but no longer show in `--help`: `probar`→`test`, `correr`→`run`, `medir`→`measure`, `nuevo`→`new`, `analizar`→`analyze`, `funcion`→`function`, `barrido`→`sweep` (`correr`/`resumen`/`comparar` → `run`/`summary`/`compare`), `brechas`→`gaps`, and their flags (`--completo`→`--full`, `--salida`→`--output`, `--hasta`→`--until`, `--fallo`→`--fail`, `--quieto`→`--idle`, `--sin-candado`→`--no-lock`, `--espera`→`--wait`, `--veces`→`--runs`, `--juego`→`--game`, `--etiqueta`→`--label`, `--modo`→`--mode`, `--sin-build`→`--no-build`, …). Each module lists them in `ALIASES`, `FLAG_ALIASES` and `SUBCOMMAND_ALIASES`; `tools/macky` rewrites them before parsing. Write the English names in new docs and scripts.

### Other scripts

| Script | What for |
|---|---|
| `tools/prepare.sh [--check\|--install] [--ghidra-from DIR]` | Checks or installs the external tools pinned in `externas.lock` (see *After cloning*) |
| `tools/references.sh` | Clones or updates the read-only reference repos into `referentes/` (the folder keeps its name) |
| `tools/import_friend_data --game <repo> [--from-r2] [--apply]` | Imports friends' cache zips or the shared-cache bucket into `<repo>/data/` (`--state`, `--r2-state download\|upload`, `--delete-pending`, `--delete-imported`, `--keys FILE`); see [infra/cache-worker/README.md](../infra/cache-worker/README.md) |
| `tools/import_daily_cache.sh --game <repo> [publish]` | Daily import on a `chore/cache-import-<date>` branch with `ctest` and a PR; `publish` signs and publishes the seeds |
| `macky_seed keygen\|public-key\|publish` | Ed25519 seed keys and signed seeds (`--game`, `--key`); the old `clave-publica` / `publicar` still work |
| `macky_formats bar list\|bar extract\|dxbc info\|dbpf list\|shaders d3d9\|dxil` | File format debug CLI and sweep engine (`--filter`, `--type`) |
| `macky_audio_probe`, `macky_display_probe` | One beep per channel of a 5.1 setup; native full screen `Direct` or `Composited` ([docs/modo-juego.md](../docs/modo-juego.md)) |

Old script and binary names (`preparar.sh`, `importar_datos_amigos`, `importar_cache_diaria.sh`, `referentes.sh`, `macky_formatos`, `macky_semilla`, `macky_sonda_*`, `tools/plantillas/`) were renamed in [#90](https://github.com/MackyGames/macky-core/issues/90); their old Spanish flags are still accepted for one transition.

### Hook that suggests `tools/macky`

`tools/hooks/suggest_macky.py` is a Claude Code `PreToolUse` hook. When a chat inside MackyGames is about to run bare `ctest`, `pgrep`/`ps`, `tail`/`grep` on a `.log` or `objdump -d`, it adds a line to the context with the `tools/macky` command that does the same in a single call. It never blocks and each suggestion appears once per session. It is registered in Esteban's `~/.claude/settings.json` (`hooks.PreToolUse`, matcher `Bash`); to turn it off, delete that entry.

`tools/hooks/context_warning.py` is a `PostToolUse` hook (matcher `*`). It reads from the transcript how many tokens the last response reread and, once past 200k, warns once per step (200k, 300k, 400k…): the user with one line and the model with the instruction to close the current milestone and propose continuing in a new session with a short summary. A chat's cost is responses × context (see `macky tokens`), so cutting off in time is the biggest saving. It only reads the last MiB of the transcript; it never blocks. `MACKY_CONTEXTO_UMBRAL` and `MACKY_CONTEXTO_PASO` change the steps. Registered in `~/.claude/settings.json` (`hooks.PostToolUse`).

**Both hooks also work in Antigravity.** `tools/hooks/agents.py` recognizes the caller: Claude Code sends `session_id`/`transcript_path` and accepts `additionalContext`; Antigravity sends `conversationId`/`transcriptPath`/`hookEventName` (camelCase) and only allows injecting context from `PreInvocation` with `injectSteps`, because its `PreToolUse` only decides to allow or block and its output is strictly validated (that is why, in Antigravity, the hooks always return valid JSON, `{}` if there is nothing to say). In Antigravity, `suggest_macky.py` looks at the `run_command`s of the last response in the transcript and `context_warning.py` reads `input_tokens + cache_read_tokens` from the last `PLANNER_RESPONSE`. Registration: `hooks.json` with a `macky` hook (`PreInvocation`) in `~/.gemini/antigravity/` (Antigravity 2.0), `~/.gemini/antigravity-ide/` and `~/.gemini/antigravity-cli/`; turn it off with `"enabled": false` or from Antigravity's *Manage Hooks*. The format came from the `hooks.json` documentation that ships with its `language_server`.

`tools/hooks/kb_pending.py` collects the `KB-PENDIENTE:` blocks returned by the agents in [agents/](../agents/README.md) into `~/Library/Application Support/MackyGames/kb-pendientes.md` (outside git), with date, tool, agent and folder; the same block is not noted twice and `KB-PENDIENTE: none` (or the older `KB-PENDIENTE: ninguno`) notes nothing. Claude Code: `SubagentStop` in `~/.claude/settings.json` (reads `last_assistant_message` or the subagent's transcript). Antigravity: `Stop` event of the `macky` hook in `hooks.json` (reads the last `PLANNER_RESPONSE`). It never blocks. The `curador-kb` agent curates and deletes those entries. `MACKY_KB_PENDIENTES` changes the file (tests).

**Hook paths (transition).** The hooks were renamed to English: `suggest_macky.py` (was `sugerir_macky.py`), `context_warning.py` (was `aviso_contexto.py`), `kb_pending.py` (was `kb_pendientes.py`) and the shared `agents.py` (was `agentes.py`). The old file names are temporary stubs that run the new ones, so the registrations in `~/.claude/settings.json` and in Antigravity's `hooks.json` keep working; point them at the new paths (`python3 <MackyGames>/macky-core/tools/hooks/<new name>.py`) and then the stubs can be deleted. A missing hook file would make `PreToolUse` fail, so do not delete a stub before its registration is updated.

### `macky sweep`: what changed and what broke between two versions of macky-core

It translates a folder of shaders a game has already seen and saves one TSV per sweep (metadata only: SHA-256 of the input, name, stage, profile, status `ok|failed|skipped`, reason, SHA-256 of the MSL or metallib, ms). Sweeps go **outside the repo**: by default in `~/Library/Application Support/MackyGames/barridos/<game>/<label>.tsv` (the on-disk folder keeps its name), and the tool refuses to write inside the checkout. The game's bytes are only read.

```bash
cmake --build build --target macky_formats          # the sweep engine: macky_formats shaders d3d9|dxil <folder>
# D3D9 (SM1-3 bytecode or asm): the bridge cache stores the bytecode in <cache>/bytecode/<hash>.bin
tools/macky sweep run d3d9 "$HOME/Library/Application Support/MackyGames/The Sims 2/shader_cache/bytecode" --game sims2 --label before
#   ...change macky-core, rebuild macky_formats...
tools/macky sweep run d3d9 <the same folder> --game sims2 --label after [--metal]
tools/macky sweep compare before after --game sims2      # without arguments: the two most recent for --game
tools/macky sweep summary before --game sims2               # by status and reason
# DXIL / DXBC / .hlslc (AoM): converts with metal-shaderconverter (no CLI: stays "skipped")
tools/macky sweep run dxil <folder> --game aom --label before [--msc <path>]
```

- **`compare`** groups by input hash: regressions (it used to translate and now fails), fixed, new failures (were not there before), changed output (different MSL or metallib), changed reason, skipped, only in one of the two, and equal. **It exits with 1 if there are regressions**, 2 if the files are unusable (another type, another format). `--full`, `--json`, `--output` as in the other commands.
- `--metal` (D3D9) also compiles each MSL with Metal in the same process: a failure there counts as `failed` with the reason `metal: ...`. `--msl-dir <folder>` saves each MSL or metallib (outside the repo).
- Same translator (identical `# tool` in both sweeps) and different MSL means something is not deterministic: look into it. The metallib hash depends on the converter version.
- The binary is looked up in `--bin`, `$MACKY_FORMATOS_BIN` and `build/macky_formats`.

## x86 CPU certifier (`x86_certify`)

`build/x86_certify` generates integer instruction forms (ALU, groups `80/81/83`, `F6/F7`, `inc`/`dec`, shifts and rotates by 1, immediate and `cl`, `imul`, `bt*`, `bsf`/`bsr`, `shld`/`shrd`, `cmovcc`, `setcc`, `movzx`/`movsx`, `xadd`, `cmpxchg`, `xchg`, `lea`…) in 8, 16 and 32 bits, on registers and on memory, each with 16 random states. `build/x86_certify_native` runs the same under Rosetta as x86_64 and gives the expected result; then the **interpreter** and the **lifter's ARM64 code** (`LiftModule` compiled with clang) run it, and registers, defined flags and 16 bytes of memory are compared. A self-test forces failures (changed instruction, one bit in a register, flag and memory) and requires seeing them.

```bash
build/x86_certify --known tools/x86_certify_known.txt          # the same as ctest -R x86_certify (~13 s)
build/x86_certify --forms '^(shld|shrd)' --interp-only --states 64    # one family, more states
```

`tools/x86_certify_known.txt` lists the already known failures (`interp <form>` / `lifter <form>`); ctest fails only on a new one, and when a known one starts passing it says so, so it can be deleted. A form the engine does not support is skipped on its own and shows up as a failure with the error. Out for now: xmm, x87 and jumps (that stays in `x86_difftest_fp` and `x86_difftest`). Mechanism taken from daisy's certifier ([docs/daisy-estudio.md](../docs/daisy-estudio.md)); the code is our own.

## `macky_recomp`: the whole `.exe` to ARM64 in one run

```bash
build/macky_recomp <game.exe> --out <module.dylib>                       # static, no coverage
build/macky_recomp <game.exe> --static --coverage <dir> --out <module.dylib>  # static ∪ coverage
build/macky_recomp <game.exe> --coverage <dir> --out <module.dylib>      # only what the game executed (previous behavior)
```

Without `--coverage` (or with `--static`) it translates all of `.text` like daisy: `macky/x86_static_discovery.hpp` finds the functions (entry point, exports, `call` targets, relocations or, if the exe has none, code pointers in the data sections, `push offset fn`, prologues, `jmp/call [abs32]` slots that are not imports, undecoded gaps and the points where the SecuROM VM resumes after a `jmp [slot]`) and each candidate goes through a speculative decode with the lifter's decoder (no invalid bytes, no starting in the middle of a known instruction, no jumping outside the code). `switch` tables yield their cases (length from MSVC's `cmp idx, N; ja`) and are never roots. With `--coverage` as well, the coverage adds what the static pass did not see (thunks into SecuROM, obfuscated code) and its edges name indirect targets, but what the game did not execute is no longer left untranslated. The output says how many functions each source found, how many from the coverage it missed and what share of `.text` ends up native (`native code: … %`). For a new game it is the first step: a module that works without having played. The interpreter remains for whatever is missing. `--lift-section .securom` also works without coverage (roots from calls and slots).

**Per-game base:** the static module is the starting point, not the goal. Each game tests it with its script, decides whether it uses static, coverage or the union, fixes what fails and sends to macky-core what serves everyone (Sims 2 stays on coverage).

## Ghidra

- `ghidra/import.sh <exe> --re <game>/re [--complete] [--force]` creates the project; `complete.sh` exports C and `xrefs.sqlite` (`--export-only`, `--force`); `run.sh` runs one script (e.g. `DumpFunction.java`, used by `macky function`) against the project. `common.sh` holds the shared functions. What is extracted from the game never goes into git, and `--re` cannot be under a folder whose name starts with a dot (Ghidra rejects it).
- `ghidra/build_decompiler.sh [--force]` builds the arm64 decompiler without editing sources. Ghidra 12.1.4 does not ship it for Mac and its Makefile hard-codes x86_64.

## From a game

`MACKY_BUILD_TOOLS` and `MACKY_BUILD_TESTS` are OFF when coming in through `add_subdirectory`. `macky_recomp`, `macky_seed` and `macky_pso_seed` are requested by name: `cmake --build build --target macky_recomp`.

## CI (`tools/ci/`, `.github/workflows/`)

GitHub's macOS runners have no Metal 4, so `ctest` never runs in Actions; the checks run on ubuntu.

| Workflow | What it does |
|---|---|
| `checks.yml` (reusable) | gitleaks on the new commits, forbidden files (tracked-but-ignored, > 2 MB, `.dylib`, game data, keys; `allow-paths` for fixtures), conventional PR title, actionlint + zizmor. Every repo calls it from its own `checks.yml`, pinned by SHA |
| `full-build.yml` (reusable) | macOS compile-only job, only on PRs with the `full-build` label. Game repos need `MACKY_BOT_APP_ID` / `MACKY_BOT_PRIVATE_KEY` to check out macky-core; without them it says so and skips |
| `ci.yml` | macky-core: `checks.yml` + locale parity (`tools/ci/check_locale.py`) + seed tools built on Linux (`tools/ci/build_seed_tools.sh`) with the importer and repo-kit tests + cache-worker tests + osv-scanner |
| `pr-labeler.yml` | area labels from changed paths (`.github/labeler.yml`), `pull_request`, no PR code checked out |
| `cache-import.yml` | global daily shared-cache import (see `infra/cache-worker/README.md`) |
| `daily-health.yml` | read-only look at the 18 repos (kit present, main green, stuck import PRs, old PRs); keeps one issue "Daily health check" open while something is wrong |
| `weekly-security.yml` | gitleaks over the whole history and osv-scanner over the lockfiles of the 18 repos; keeps one issue "Weekly security review" |

Tools in the workflows are pinned: actions by commit SHA (tag in a comment), binaries by version and SHA-256. Dependabot (`.github/dependabot.yml`) proposes the bumps weekly with a 7-day cooldown.
