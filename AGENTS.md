# MackyGames: reglas para agentes

Este archivo es la fuente única de reglas de MackyGames. Vive en `macky-core` porque todos los juegos dependen de este repo. Cada carpeta (la raíz del org, cada juego y cada módulo) tiene un `AGENTS.md` corto que apunta aquí y agrega solo lo suyo. Lo leen Claude Code (por medio de `CLAUDE.md`, que lo importa) y Antigravity (directo).

## Qué es MackyGames

Ports nativos de juegos clásicos de PC para Apple Silicon (macOS ARM64), sin Wine y sin Rosetta. Siempre se entrega un `.app` autónomo que respeta la experiencia original.

| Carpeta | Qué es |
|---|---|
| `macky-core` | Runtime C++17: shims de Win32 (`kernel32`, `user32`, `dsound`, `dinput`) y DirectX (DDraw, D3D8, D3D9) sobre Metal (headers C++17 puros, implementación Objective-C++/ARC) |
| `macky-store` | App Swift/SwiftUI: biblioteca, importación de medios y resoluciones |
| `steam-bridge` | Puente con el cliente Steam de macOS para validar propiedad |
| `xbox-bridge` | Cuenta de Microsoft y servicios de Xbox para los juegos de Microsoft, incluido el reemplazo de Edge WebView2 sobre WKWebView |
| `<juego>-mac` | Un repo por juego. Cada uno decide su stack. `sims1-engine-arm` (pausado) es la excepción: reimplementa el motor de *The Sims 1* en C#/MonoGame y no usa `macky-core` |

## Por dónde empezar

| Tarea | Lee primero |
|---|---|
| Un crash, cuelgue, excepción o imagen mal dibujada | [docs/sintomas.md](docs/sintomas.md): busca el texto del log o lo que ves |
| Trabajo en un juego | el `AGENTS.md` del juego (estado, cómo correrlo, qué está abierto) y su `PLAN.md` |
| Qué falta o qué sigue | el `KANBAN.md` del juego |
| Implementar o cambiar cualquier comportamiento del juego | [Regla principal: fidelidad al original](#regla-principal-fidelidad-al-original) |
| Un juego nuevo | este archivo, luego [Juego nuevo](#juego-nuevo) |
| Analizar el ejecutable de un juego | [docs/plantilla-analisis.md](docs/plantilla-analisis.md), y al terminar el paso 4 de [Juego nuevo](#juego-nuevo) |
| La capa Win32 / DirectX, la traducción de CPU o los shaders | [PLAN.md](PLAN.md) de `macky-core` |
| Rendimiento | [Regla de rendimiento](#regla-de-rendimiento-la-traducción-no-cuesta-de-más) |

## Regla principal: fidelidad al original

Queremos la experiencia de juego más fiel posible. Cuando reescribimos o reimplementamos el engine, **todo comportamiento se revisa contra el ejecutable original. No se inventa nada.**

- **Antes de implementar un comportamiento, búscalo en el original:** el ejecutable desensamblado (solo lectura), sus datos o la app original corriendo. Eso incluye valores, tiempos, coordenadas, textos, sonidos, teclas, orden de eventos y casos de error.
- **Una reimplementación abierta (Simitone, FreeSO, etc.) puede ser la base de código** sobre la que construimos el comportamiento original. Se parte de ella y se corrige donde se aparta del ejecutable.
- **Para decidir cómo se comporta algo, el orden de autoridad es:** ejecutable original, luego sus archivos de datos, luego el manual, luego la reimplementación y por último una suposición. Si chocan, gana el de más arriba.
- **Deja la prueba.** Anota la dirección (`0x…`), el archivo o la captura que respalda el comportamiento, en el comentario del código o en el commit.
- **Si no encuentras cómo lo hace el original, no lo rellenes.** Márcalo como pendiente o desconectado y pregúntale a Esteban. Un valor razonable sin respaldo cuenta como invento.
- **Las únicas adaptaciones permitidas son las que exige el Mac:** rutas, firma del bundle, Retina, atajos que macOS reserva. Cada una se documenta como desviación, con su porqué, en el `AGENTS.md` del juego o en su `docs/`.
- **Excepción: los mods.** Mejoras, contenido nuevo o cambios de diseño solo se hacen cuando el port fiel ya está terminado y Esteban lo pide explícitamente. Van separados y apagables, nunca mezclados con el comportamiento original.

## Regla de rendimiento: la traducción no cuesta de más

El detalle está en [PLAN.md](PLAN.md). Lo que no se negocia:

- **CPU:** recompilación estática a ARM64 primero. Si falla y no se encuentra solución, híbrida (estática con traducción de respaldo que se guarda en disco). **Nunca JIT pura. Nunca Rosetta 2.**
- **Gráficos:** directo a Metal en una sola capa, estado en caché y cero copias.
- **Primera corrida sin dolor ("Preparando el juego"):** el usuario nunca debe sufrir el intérprete lento ni compilación de shaders en caliente al jugar por primera vez. Al instalar o abrir por primera vez una copia legal, la app identifica el ejecutable por su hash SHA-256, usa el **mapa de cobertura** y el **manifiesto de shaders** incluidos en el bundle para: (1) recompilar localmente el módulo nativo ARM64 (`.dylib`) con `macky_recomp` en `~/Library/Application Support/MackyGames/<Juego>/`, y (2) precompilar los shaders/pipelines a `MTLBinaryArchive`, todo en una sola pantalla con barra de progreso (como en Steam Deck). Desde la primera jugada real, el juego arranca ya en nativo ARM64 y sin tirones.
- **Al repo solo va metadata sin copyright:** mapas de cobertura (solo direcciones y aristas numéricas por hash de `.exe`) y manifiestos (hashes de shaders y estados). **Nunca** `.dylib` recompilados, shaders traducidos ni bytes del juego: siempre se generan localmente en el Mac del usuario a partir de su copia legal.
- **La vara es ganarle a Sikarugir y a CrossOver** en el mismo Mac: más frames, menos CPU, memoria y energía, cero tirones. Si no les gana, el port no está terminado. Sin medición no se dice que algo rinde ([Cómo se mide](PLAN.md#-cómo-se-mide)).

## Reglas de base

- **Archivos del juego, nunca en git.** Assets, ejecutables originales, discos, instaladores y cualquier cosa extraída de ellos se quedan fuera del repo y de los commits. Vienen de la copia del usuario. El repo solo lleva código, scripts y documentación.
- **Mide, después cambia.** Cada arreglo sale de una observación concreta: un stack, un log, una captura, un archivo que se corrompe. La evidencia queda en el comentario del código o en el commit.
- **Causa raíz, no parche.** Un crash queda resuelto cuando se arregla donde nace, no cuando deja de verse. Un `try/catch`, un `null` check o un reintento que solo esconde el síntoma se deja únicamente si la causa no se puede arreglar, y se anota como abierto.
- **Las partidas del usuario son sagradas.** Todo guardado es atómico (escribir en `.tmp`, forzar a disco, reemplazar y dejar `.bak`). Un cambio que toque guardados necesita una prueba que lo reproduzca.
- **No escribas dentro del `.app`.** Escribir en el bundle rompe la firma. Todas las partidas guardadas y datos de usuario van directo en `~/Documents/Games/<Juego>/` (sin subcarpetas redundantes del editor, marcando la carpeta como **"Keep Downloaded"** en iCloud Drive una sola vez por Mac con `macky::ConfigureGameSaveRoot("<Juego>", "<prefijo_strip>")` / `macky::ApplyKeepDownloadedOnce` en `macky/win32_vfs.hpp` para evitar stubs `.icloud`). Configuraciones internas/cachés van en `~/Library/Application Support/MackyGames/<Juego>/`.
- **Prueba donde corre.** No digas que algo funciona sin correrlo en la app empaquetada. Si solo se probó por script o simulación, dilo.
- **Idioma.** Documentación, commits y mensajes al usuario en español. Comentarios de código en el idioma que ya use ese archivo.

## Cómo trabajamos (sesiones y agentes)

Acordado con Esteban en los chats de Antigravity del 30-nov-2026 (`macky-core`, `sims2-mac`, `aomretold-mac`). Vale igual en Claude Code y en Antigravity.

- **Orquestador y agentes.** La sesión principal orquesta: decide, revisa y verifica. El trabajo pesado (un lote de código, una investigación, una revisión) va a subagentes con una tarea concreta y acotada, para ahorrar tokens sin perder calidad. Se pueden lanzar rondas de 3 a 4 agentes en paralelo si no tocan los mismos archivos. Desde Antigravity los agentes son de Claude Code por el CLI `claude`.
- **Kanban local.** Cada repo tiene su `KANBAN.md` (Backlog, In progress, Done). Se actualiza al cerrar cada tarea, así una sesión nueva retoma leyendo `AGENTS.md` y `KANBAN.md` sin releer chats.
- **Commit local por cada cosa confirmada.** Cuando algo queda confirmado (tests en verde o Esteban lo aprueba), se hace el commit local en el momento. Nada queda fuera de commits. Por ahora no se hace push.
- **Varias sesiones sobre el mismo repo.** `macky-core` lo tocan a la vez las sesiones de varios juegos. Cada una commitea solo sus archivos (`git add <rutas>`, nunca `git add -A`) y no pisa cambios sin commit de otra; si hay un cambio ajeno pendiente en un archivo que necesitas, espera a que se commitee.
- **Lotes grandes en árboles aparte.** Un lote grande se parte en ramas con `git worktree`, una por agente. Al terminar se fusionan en una rama de integración, se corre todo `ctest` (Metal 4, `MTL_DEBUG_LAYER=1` y `MACKY_GPU_LEGACY=1`), se hace fast-forward a `main` y se borran los worktrees y ramas temporales.
- **Arreglos por familia.** Si falta un opcode, un método COM o un shim, se barre toda la familia (todo x87, todas las interfaces D3D9) con sus pruebas, en vez de arreglar uno por uno.
- **Comunicación entre repos.** Cuando `macky-core` aterriza algo que pidió un juego, se avisa con el hash del commit y el resultado de `ctest`, para que el juego recompile. Un juego que necesita algo de `macky-core` lo deja como tarea en el `KANBAN.md` de `macky-core`, con la dirección o el log que lo prueba.
- **Prioridad actual.** Primero sale *The Sims 2*. Metal 4 es la base (macOS 26); Metal 3 queda solo como respaldo de comparación (`MACKY_GPU_LEGACY=1`) hasta que haya feedback de usuarios ([docs/directx-arquitectura.md](docs/directx-arquitectura.md)).
- **Referentes externos.** Wine, DXVK, DXMT, cnc-ddraw y similares se estudian para aprender cómo resuelven algo; lo que se toma se reimplementa en `macky-core` y se cita el referente en el commit.

## Dónde va cada hallazgo (una sola vez)

1. **Un mecanismo que le puede pasar a otro juego** (rutas de Windows, codificaciones viejas, firma del bundle, teclado de Mac, formatos de archivo): una fila en [docs/sintomas.md](docs/sintomas.md) con síntoma, causa, arreglo y dónde salió.
2. **Un dato de un solo juego** (una dirección, un formato propio, una medida): la sección **Hallazgos** del `AGENTS.md` de ese juego.
3. **Lo que falta hacer**: el `KANBAN.md` del juego. El Kanban dice qué sigue; los síntomas dicen qué aprendimos.

Enlaza a un hallazgo en vez de repetirlo.

## Juego nuevo

1. Crea `<juego>-mac/` con `PLAN.md` (objetivo y fases), `KANBAN.md` y `.gitignore` (que deje fuera los archivos del juego).
2. Copia el `AGENTS.md` de un juego existente y deja solo sus secciones vacías. Agrega un `CLAUDE.md` con la línea `@AGENTS.md`.
3. **Fase 0, análisis del original.** Antes de escribir código o escoger stack, llena `<juego>-mac/docs/analisis.md` a partir de [docs/plantilla-analisis.md](docs/plantilla-analisis.md). Cada dato lleva su evidencia.
4. **Actualiza el pipeline con lo que salió del análisis.** El análisis no termina hasta que cada dependencia que encontró tiene dueño:
   - Lo que traduce Windows o DirectX (una DLL, una API gráfica, COM) se agrega a [PLAN.md](PLAN.md) de `macky-core` como componente, con el juego que lo pide.
   - Lo que es de una plataforma (Steam, cuenta de Microsoft, Xbox) se agrega al `PLAN.md` de `steam-bridge` o `xbox-bridge`, en "Juegos que lo usan" y en el paso que lo cubre.
   - Lo que no encaja en ningún módulo se anota como decisión abierta en el `AGENTS.md` del juego.
   - Lo que ya existe en un módulo se marca como reutilizado, sin duplicarlo.
5. Revisa [docs/sintomas.md](docs/sintomas.md) antes de escribir código: muchos problemas de un port ya salieron en otro.
6. Agrega el juego al `README.md` del org.

## Archivos de agentes en cada carpeta

- `AGENTS.md`: las reglas. Lo lee Antigravity.
- `CLAUDE.md`: una sola línea, `@AGENTS.md`. Claude Code no lee `AGENTS.md` por su cuenta y esta línea lo importa.
- No uses `GEMINI.md`: Antigravity le da prioridad sobre `AGENTS.md` y tendrías dos fuentes.
- Las rutas a `macky-core` asumen que todos los repos están lado a lado dentro de `MackyGames/`.
