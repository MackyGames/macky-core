# Herramientas de macky-core

Son internas: los juegos enlazan solo la biblioteca `macky_core`. Nada de esto entra en el `.app`.

## Después de clonar

Git no ejecuta nada al clonar, así que hay un comando único:

```bash
tools/preparar.sh --instalar
```

`tools/preparar.sh` (o `--revisar`) solo muestra qué falta. Las externas quedan en `.externas/` del checkout principal, fuera de git y compartidas por los worktrees. `externas.lock` fija versión, URL oficial y SHA-256. Con `--ghidra-desde <carpeta>` copia un Ghidra ya instalado en vez de descargarlo. Nunca ejecuta `brew`: imprime el comando.

## `tools/macky`

| Comando | Para qué |
|---|---|
| `macky analizar <exe>` | Resumen del ejecutable de Windows; `--salida` llena la plantilla de análisis |
| `macky brechas <exe>` | Imports contra los shims reales. "Implementado" = hay manejador, no que sea fiel; no ve COM ni `GetProcAddress` |
| `macky log <archivo>` | Agrupa un log y sugiere filas de `docs/sintomas.md` (candidatas) |
| `macky funcion 0x… --re <juego>/re` | Función, quién la llama, a quién llama, textos |
| `macky barrido correr\|resumen\|comparar` | Barrido de shaders D3D9 o DXIL de una carpeta y comparación de dos barridos (ver abajo) |
| `macky probar` | Compila y corre `ctest` en los tres modos; toma `/tmp/macky_bench.lock` |
| `macky correr <.app\|exe> [--hasta REGEX] [--fallo REGEX] [--max SEG] [--quieto SEG] [--env K=V]` | Corre el juego y espera **en una sola llamada** a que el log muestre `--hasta`, a una caída (resume el `.ips`), a un cuelgue o al tope; cierra con SIGTERM y devuelve el log ya resumido. Reemplaza el ciclo de lanzar, `pgrep`, `sleep` y `tail`. Toma el turno compartido mientras corre (`--sin-candado` para no tomarlo). Si el juego corrió un guion (`--env MACKY_GUION=…`, ver `docs/guion.md`) el resumen trae sus líneas `MACKY_GUION` |
| `macky medir NOMBRE="CMD" [NOMBRE="CMD"…] [--veces 5] [--lineas REGEX] [--igual REGEX] [--umbral 3]` | Corre cada variante N veces, alternadas, y da mediana [mín–máx] de cada campo `clave=número` de la salida y del tiempo de pared (`pared_s`); marca **CAMBIO** si la mediana difiere ≥ `--umbral` % de la primera variante. `--igual REGEX` exige que esas líneas salgan idénticas en todas las corridas. Una variante puede empezar con `VAR=valor` (p. ej. `MACKY_GPU_LEGACY=1`). Toma el turno compartido. Reemplaza el bucle `for i in 1 2 3 4 5` de [docs/medicion.md](../docs/medicion.md). Ej.: `macky medir metal4="build/d3d9_bench --pv" legacy="MACKY_GPU_LEGACY=1 build/d3d9_bench --pv" --lineas ^BENCH` |
| `macky tokens [--proyecto REPO] [--corte FECHA]` | Costo de cada chat en sus transcripciones locales (`~/.claude/projects`): respuestas, contexto que relee cada respuesta y entrada total, antes y después de un corte (por defecto, cuando entró el aviso de `tools/macky`), con las idas y vueltas manuales por cada 100 respuestas (vigilar el juego, leer logs, compilar, `ctest`, `objdump`, mensajes entre chats) y cuánto se usa `tools/macky`. Así se ve si una herramienta ahorra de verdad. No envía nada fuera del Mac |
| `macky nuevo <juego>` | Base folder for a game, no `git init`: plan, rules, `README.md`, `LICENSE` (MIT) and `.gitignore` from `tools/plantillas/`, `docs/analisis.md` and `guiones/` (README + `arranque.txt` ready to complete; see [docs/guion.md](../docs/guion.md)), and the repo kit in `.github/` |
| `macky repos sync [--apply] [--repo X] [--into CHECKOUT]` | Repo kit. Labels from `tools/plantillas/labels.tsv` (create/update; dry run by default; lists labels not in the TSV). `--into` copies `tools/plantillas/github/` into a checkout of that repo as `.github/` (issue forms, PR template, `CODEOWNERS`, `dependabot.yml`, `labeler.yml`, callers pinned to a macky-core SHA with `--core-ref`). `--prune` deletes the extra labels after moving type labels to issue types: **only with Esteban's OK**. `macky repos list` shows the 18 repos and their kind |

Un comando nuevo es un archivo en `macky_cli/` con `AYUDA`, `configurar(parser)` y `ejecutar(args)`.

### Hook que sugiere `tools/macky`

`tools/hooks/sugerir_macky.py` es un hook `PreToolUse` de Claude Code. Cuando un chat dentro de MackyGames va a correr `ctest`, `pgrep`/`ps`, `tail`/`grep` de un `.log` u `objdump -d` sueltos, le agrega una línea al contexto con el comando de `tools/macky` que hace lo mismo en una sola llamada. Nunca bloquea y cada sugerencia sale una vez por sesión. Está registrado en `~/.claude/settings.json` de Esteban (`hooks.PreToolUse`, matcher `Bash`); para apagarlo, se borra esa entrada.

`tools/hooks/aviso_contexto.py` es un hook `PostToolUse` (matcher `*`). Lee en la transcripción cuántos tokens releyó la última respuesta y, al pasar de 200k, avisa una vez por escalón (200k, 300k, 400k…): al usuario con una línea y al modelo con la instrucción de cerrar el hito actual y proponer seguir en una sesión nueva con un resumen corto. El costo de un chat es respuestas × contexto (ver `macky tokens`), así que cortar a tiempo es el ahorro más grande. Solo lee el último MiB de la transcripción; nunca bloquea. `MACKY_CONTEXTO_UMBRAL` y `MACKY_CONTEXTO_PASO` cambian los escalones. Registrado en `~/.claude/settings.json` (`hooks.PostToolUse`).

**Los dos hooks sirven también en Antigravity.** `tools/hooks/agentes.py` reconoce quién llama: Claude Code manda `session_id`/`transcript_path` y acepta `additionalContext`; Antigravity manda `conversationId`/`transcriptPath`/`hookEventName` (camelCase) y solo deja inyectar contexto desde `PreInvocation` con `injectSteps`, porque su `PreToolUse` solo decide permitir o bloquear y su salida se valida estricta (por eso, en Antigravity, los hooks siempre devuelven JSON válido, `{}` si no hay nada que decir). En Antigravity, `sugerir_macky.py` mira los `run_command` de la última respuesta en la transcripción y `aviso_contexto.py` lee `input_tokens + cache_read_tokens` del último `PLANNER_RESPONSE`. Registro: `hooks.json` con un hook `macky` (`PreInvocation`) en `~/.gemini/antigravity/` (Antigravity 2.0), `~/.gemini/antigravity-ide/` y `~/.gemini/antigravity-cli/`; se apaga con `"enabled": false` o desde *Manage Hooks* de Antigravity. El formato salió de la documentación de `hooks.json` que trae su `language_server`.

`tools/hooks/kb_pendientes.py` junta los bloques `KB-PENDIENTE:` que devuelven los agentes de [agents/](../agents/README.md) en `~/Library/Application Support/MackyGames/kb-pendientes.md` (fuera de git), con fecha, herramienta, agente y carpeta; un mismo bloque no se anota dos veces y `KB-PENDIENTE: ninguno` no anota nada. Claude Code: `SubagentStop` en `~/.claude/settings.json` (lee `last_assistant_message` o la transcripción del subagente). Antigravity: evento `Stop` del hook `macky` en `hooks.json` (lee el último `PLANNER_RESPONSE`). Nunca bloquea. El agente `curador-kb` cura y borra esas entradas. `MACKY_KB_PENDIENTES` cambia el archivo (pruebas).

### `macky barrido`: qué cambió y qué se rompió entre dos versiones de macky-core

Traduce una carpeta de shaders ya vistos por un juego y guarda un TSV por barrido (solo metadatos: SHA-256 de la entrada, nombre, etapa, perfil, estado `ok|failed|skipped`, motivo, SHA-256 del MSL o metallib, ms). Los barridos van **fuera del repo**: por defecto en `~/Library/Application Support/MackyGames/barridos/<juego>/<etiqueta>.tsv`, y la herramienta se niega a escribir dentro del checkout. Los bytes del juego solo se leen.

```bash
cmake --build build --target macky_formatos          # el motor del barrido: macky_formatos shaders d3d9|dxil <carpeta>
# D3D9 (bytecode SM1-3 o asm): la caché del puente guarda el bytecode en <caché>/bytecode/<hash>.bin
tools/macky barrido correr d3d9 "$HOME/Library/Application Support/MackyGames/The Sims 2/shader_cache/bytecode" --juego sims2 --etiqueta antes
#   ...cambia macky-core, recompila macky_formatos...
tools/macky barrido correr d3d9 <la misma carpeta> --juego sims2 --etiqueta despues [--metal]
tools/macky barrido comparar antes despues --juego sims2      # sin argumentos: los dos más recientes de --juego
tools/macky barrido resumen antes --juego sims2               # por estado y motivo
# DXIL / DXBC / .hlslc (AoM): convierte con metal-shaderconverter (no hay CLI: queda "skipped")
tools/macky barrido correr dxil <carpeta> --juego aom --etiqueta antes [--msc <ruta>]
```

- **`comparar`** agrupa por hash de entrada: regresiones (traducía y ahora falla), arreglados, fallos nuevos (no estaban antes), salida cambiada (MSL o metallib distinto), motivo cambiado, omitidos, solo en uno de los dos e iguales. **Sale con 1 si hay regresiones**, 2 si los archivos no sirven (otro tipo, otro formato). `--completo`, `--json`, `--salida` como en los demás comandos.
- `--metal` (D3D9) además compila cada MSL con Metal en el mismo proceso: un fallo ahí cuenta como `failed` con el motivo `metal: ...`. `--msl-dir <carpeta>` guarda cada MSL o metallib (fuera del repo).
- Mismo traductor (`# tool` igual en los dos barridos) y MSL distinto significa que algo no es determinista: míralo. El hash del metallib depende de la versión del convertidor.
- El binario se busca en `--bin`, `$MACKY_FORMATOS_BIN` y `build/macky_formatos`.

## Certificador de la CPU x86 (`x86_certify`)

`build/x86_certify` genera formas de instrucciones enteras (ALU, grupos `80/81/83`, `F6/F7`, `inc`/`dec`, corrimientos y rotaciones por 1, inmediato y `cl`, `imul`, `bt*`, `bsf`/`bsr`, `shld`/`shrd`, `cmovcc`, `setcc`, `movzx`/`movsx`, `xadd`, `cmpxchg`, `xchg`, `lea`…) en 8, 16 y 32 bits, en registro y en memoria, cada una con 16 estados al azar. `build/x86_certify_native` corre lo mismo bajo Rosetta como x86_64 y da lo esperado; luego lo corren el **intérprete** y el **código ARM64 del lifter** (`LiftModule` compilado con clang) y se comparan registros, flags definidos y 16 bytes de memoria. Una autoprueba fuerza fallas (instrucción cambiada, un bit en registro, flag y memoria) y exige verlas.

```bash
build/x86_certify --conocidas tools/x86_certify_conocidas.txt          # lo mismo que ctest -R x86_certify (~13 s)
build/x86_certify --formas '^(shld|shrd)' --solo-interp --estados 64    # una familia, más estados
```

`tools/x86_certify_conocidas.txt` lista las fallas ya sabidas (`interp <forma>` / `lifter <forma>`); ctest falla solo por una nueva, y cuando una conocida empieza a pasar lo dice ("YA PASA") para borrarla. Una forma que el motor no soporta se salta sola y aparece como falla con el error. Fuera por ahora: xmm, x87 y saltos (eso sigue en `x86_difftest_fp` y `x86_difftest`). Mecanismo tomado del certificador de daisy ([docs/daisy-estudio.md](../docs/daisy-estudio.md)); el código es propio.

## `macky_recomp`: el `.exe` entero a ARM64 en una corrida

```bash
build/macky_recomp <juego.exe> --out <módulo.dylib>                       # estático, sin cobertura
build/macky_recomp <juego.exe> --static --coverage <dir> --out <módulo.dylib>  # estático ∪ cobertura
build/macky_recomp <juego.exe> --coverage <dir> --out <módulo.dylib>      # solo lo que el juego ejecutó (antes)
```

Sin `--coverage` (o con `--static`) traduce todo `.text` como daisy: `macky/x86_static_discovery.hpp` busca las funciones (punto de entrada, exports, destinos de `call`, relocaciones o, si el exe no trae, punteros a código en las secciones de datos, `push offset fn`, prólogos, casillas `jmp/call [abs32]` que no son imports, huecos sin decodificar y los puntos donde la VM de SecuROM reanuda tras un `jmp [casilla]`) y cada candidata pasa una decodificación especulativa con el decodificador del lifter (sin bytes inválidos, sin empezar a mitad de una instrucción conocida, sin saltar fuera del código). Las tablas de `switch` dan sus casos (largo según el `cmp idx, N; ja` de MSVC) y nunca son raíces. Con `--coverage` además, la cobertura suma lo que el estático no vio (thunks a SecuROM, código ofuscado) y sus aristas nombran destinos indirectos, pero ya no deja sin traducir lo que el juego no ejecutó. La salida dice cuántas funciones halló cada fuente, cuántas de la cobertura se le escaparon y qué parte de `.text` queda nativa (`native code: … %`). Para un juego nuevo es el primer paso: un módulo que funciona sin haber jugado. El intérprete se queda para lo que falte. `--lift-section .securom` funciona también sin cobertura (raíces por llamadas y casillas).

**Base por juego:** el módulo estático es el punto de partida, no la meta. Cada juego lo prueba con su guion, decide si usa estático, cobertura o la unión, corrige lo que falle y manda a macky-core lo que sirva a todos (Sims 2 sigue con cobertura).

## Ghidra

- `ghidra/importar.sh <exe> --re <juego>/re [--completar]` crea el proyecto; `completar.sh` exporta C y `xrefs.sqlite`. Lo extraído del juego nunca va a git, y `--re` no puede estar bajo una carpeta que empiece con punto (Ghidra la rechaza).
- `ghidra/build_decompiler.sh` compila el decompilador arm64 sin editar fuentes. Ghidra 12.1.4 no lo trae para Mac y su Makefile fija x86_64.

## Desde un juego

`MACKY_BUILD_TOOLS` y `MACKY_BUILD_TESTS` son OFF al entrar por `add_subdirectory`. `macky_recomp`, `macky_semilla` y `macky_pso_seed` se piden por nombre: `cmake --build build --target macky_recomp`.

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
