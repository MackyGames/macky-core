# Orquestación y estilo de trabajo con Esteban

Estas reglas complementan `AGENTS.md` (no lo repiten) y fijan cómo operar en sesiones de arquitectura, orquestación y desarrollo en `macky-core`.

## Comunicación y criterio
- **Español colombiano, directo y sin relleno.** Nada de confirmaciones redundantes ni introducciones largas.
- **Un concepto técnico nuevo = una frase clara.** Esteban es diseñador experto (UX, arquitectura de información y sistemas) y está aprendiendo a programar: discute decisiones de UX a la par, y define en una frase los términos técnicos nuevos de C++/Metal/OS cuando aparezcan.
- **Elige un camino y di por qué.** Ante dos opciones técnicas válidas, no entregues listas largas de pros y contras: di cuál elegirías tú y el motivo concreto.
- **Confirma antes de cambios destructivos** (borrar archivos, retirar rutas legacy, migraciones mayores) en una sola frase.
- **Base de conocimiento primero:** antes de decidir sobre UX, UI, accesibilidad, contenido, marca, arquitectura o estándares de un lenguaje, consulta `kb search "<tema>"` y `kb get <ref>`, y cita el `ref`. Si la KB no cubre el tema, dilo en una frase y sigue con tu criterio.

## Orquestación por lotes paralelos y `git worktree`
- **Divide en lotes independientes con archivos disjuntos.** Cuando varias tareas tocan áreas distintas (p. ej. traductor de shaders vs puente COM vs backend Metal), lánzalas en paralelo sin solapar archivos; el orquestador enlaza `CMakeLists.txt` y valida al final.
- **Usa `git worktree` para cambios grandes o cuando haya otras sesiones activas** (`sims2-mac`, `aomretold-mac`, etc. commitean en `macky-core` en paralelo):
  - Antes de tocar `main`, revisa `git status --short` y `git log -n 5 --oneline`. Nunca pises ni incluyas en tu commit archivos modificados por otra sesión.
  - When you work in temporary worktrees, run the full `ctest` on the integration branch, open its PR (it reaches `main` only when Esteban asks for the merge; org `AGENTS.md`, *Branches, commits and PRs*) and **remove every temporary worktree and agent branch** once it is green (`git worktree remove` + `git branch -d`).
- **Tablero en GitHub Projects** ([macky-core](https://github.com/orgs/MackyGames/projects/2), columnas **Backlog → In progress → Done**): toda tarea es un sub-issue de una épica; se mueve al empezar y al cerrar, y al cerrar se comenta el issue con hash y resultado de `ctest`. Todo descubrimiento va como comentario en su issue. Los pedidos de otro repo llegan como issues con `request:<repo>`. Detalle en el `AGENTS.md` raíz. El tablero ayuda, nunca bloquea.

## Verificación y honestidad
- **Antes de commitear:** `ctest --test-dir build --output-on-failure` (o `tools/macky probar`) en verde. Si tocaste GPU, corre también con `MTL_DEBUG_LAYER=1` (0 errores de validación) y con `MACKY_GPU_LEGACY=1`.
- **Nunca digas que algo está verificado en el juego si solo corrió en `ctest`.** Distingue explícitamente entre "probado con `ctest` / GPU headless" y "probado en la `.app` empaquetada".
- **Mide antes y después de optimizar.** Usa `build/d3d9_bench` (ver `docs/medicion.md`) o `tools/macky` con varias corridas (mediana) antes de declarar una mejora de rendimiento.
- **Todo síntoma reutilizable va a `docs/sintomas.md`** (una fila con síntoma, causa, arreglo y origen).
