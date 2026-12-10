# Receta de un juego: lo que aprendimos de Sims 2

`sims2-mac` es el port que funciona de punta a punta: arranca rápido, juega a 60 Hz, guarda, cierra bien y se prueba solo. Este documento junta **cómo se trabajó** y **qué piezas de su `main()` ya están en macky-core**, para que el siguiente juego empiece con todo eso desde el primer día (2026-12-09).

## Piezas de anfitrión en macky-core

Antes vivían copiadas en `sims2-mac/src/main.cpp`. Ahora el juego solo pone lo propio.

| Pieza | Encabezado | Qué hace | Lo que pone el juego |
|---|---|---|---|
| Lanzamiento | `macky/game_launch.hpp` | `launch.cfg` (exe, módulo, consola, cobertura, caché, pantalla completa y claves propias en `extra`), carpeta de estado, nombres por exe (`PerExeName`), escritura atómica con `.bak`, límite de archivos abiertos | Su `game_id` y la etiqueta de log |
| Cursor | `macky/sdl_cursor.hpp` | `SetCursor`/`ShowCursor` del invitado como cursor nativo, `.ani` animado incluido | Nada |
| Entrada x86 | `macky/x86_game_host.hpp` (`X86HostInput`) | Teclado, texto, foco (`WM_ACTIVATEAPP`, teclas soltadas al perder foco), Caps/Num Lock, `WM_MOUSELEAVE`, Ctrl+clic = clic derecho, rueda del trackpad acumulada, clics en las barras descartados | `PointMapper` (dónde está su imagen en la ventana) y, si hace falta, `key_filter` |
| Cierre | `macky/close_flow.hpp` | `WM_CLOSE` al juego, diálogo nativo si deja de leer mensajes, señales, salida forzada a los 15 s | Título y etiqueta |
| Guion | `X86GuionHooks` | Ganchos de `macky/guion.hpp` sobre el ejecutor: reloj, cuadros, clic, teclas, estados `juego`/`dibujando`, captura, `salir` | Estados propios, si los tiene |
| Servicios | `InstallX86Services` | Consola de desarrollo, *Enviar datos de rendimiento…*, caché compartida | Ids, rutas, clave pública de semillas |
| Resumen | `X86RunSummary` | Línea `x86: N pasos en S s` con los contadores del código traducido | Nada |
| Preparar | `macky/prepare_screen.hpp` | Pantalla "Preparando el juego" sobre `macky::prepare`, sin Command Line Tools, "jugar ya", título con pipelines | `recomp_args` (p. ej. `--lift-section .securom`) o la instantánea descifrada |
| Pantalla de carga | `macky/boot_screen_d3d9.hpp` | `boot_screen` sobre un dispositivo D3D9 propio, redibujo solo cuando cambia | Su `Style` (logo, colores) |
| Registro | `macky/win32_registry.hpp` | `RegSetSz`, `RegSetDword`, `EnableHkcuPersistenceIn(state_dir)` | Las claves que deja su instalador real |

Lo que **no** sube porque es de Sims 2: el sembrado del registro de EA, el margen de 10 px del motor (`GameContentSize`, 0x696235), `userProps.xml`, saltar la intro, la tecla Suprimir, Cmd+A como su secuencia de selección, el mapeo de idiomas y la preparación de sus shaders desde `Materials.package`.

## Esqueleto del `main()` de un juego x86

1. `HomeDir`, `StateDir`, `ReadLaunchConfig`; `diag::StartLogCapture`; `RaiseOpenFileLimit`.
2. `ConfigureGameSaveRoot`; `SDL_Init`; `locale::Init` (después de SDL, antes de menús).
3. Ventana del tamaño de la pantalla (`PickWindowSizeForDisplay`), pantalla completa nativa (`EnableNativeFullscreen`, `StartInNativeFullscreenIfWanted`).
4. `InstallPipelineProgressTitle`, `CreateDevice`, `BootScreenD3D9` con el estilo del juego.
5. Raíz del juego, `EnableHkcuPersistenceIn`, sembrado del registro.
6. Exe por SHA-256 (`macky::sources::InspectExe`), cobertura y módulo con `PerExeName`, `RunPrepareScreen`.
7. `InstallX86Services`, `locale::InstallMenu`, hilo del ejecutor (`ClockPolicy::kWallSync`, `LoadLiftedModule`, `RunFromEntry`, `X86RunSummary`).
8. Bucle del anfitrión: `SdlCursorPresenter::Update`, `guion->Tick`, `CloseFlow::Tick`, eventos (`SDL_QUIT` a `CloseFlow::OnQuitEvent`, el resto a `X86HostInput::OnEvent`), presentación directa (`DirectPresent`).
9. Salida: `RememberFullscreen`, `FlushHkcu`, `shared_cache::MarkCleanExit` si salió limpio.

## Cómo se trabajó

- **El DRM va de último.** Primero el juego corre desde una copia sin protección (en Sims 2, `rld-s2mg`); SecuROM y Steam vinieron después, con su propia instantánea del código descifrado.
- **Arreglos por familias, con prueba.** Un síntoma se corrige para toda la familia de llamadas (todos los `Reg*`, todo el mensaje de ventana) y entra con su prueba en `ctest`. La fila va a `docs/sintomas.md`.
- **Desensamblar antes de tocar.** Ninguna suposición sobre el exe sin mirar la función (`tools/macky`, `analyze_pe`); la dirección queda citada en el comentario (p. ej. 0x696235).
- **Cobertura → recompilación.** El juego graba cobertura al jugar; los commits `datos: cobertura…` la suben a `data/` (solo metadata) y `macky_recomp` construye el módulo en el Mac del jugador. Nunca un `.dylib` en git ni en el bundle.
- **Todo dentro del `.app`.** Helper, cobertura, textos y semillas van en el bundle; el jugador no instala nada aparte (salvo las Command Line Tools, que la pantalla explica).
- **Release por defecto y reloj de pared** (`kWallSync`); `MACKY_CLOCK=det` solo para depurar.
- **Registro fiel.** Se siembra lo que deja una instalación real, `ExpectAbsent` para lo que tampoco existe allá, HKCU del jugador persistido en JSON. Capacidades honestas de D3D.
- **Guiones y interruptores A/B.** Cada escena que importa tiene un guion (`guiones/`), y cada cambio de conducta un interruptor de entorno para comparar.
- **Ramas `integ-*` y nada en `main`** hasta que `ctest` y el guion pasan.
- **Conocimiento del exe en `knowledge/exe/`**; lo decompilado y los volcados en `re/`, fuera de git.

## Carpetas de un repo de juego

```
<juego>-mac/
  AGENTS.md            contexto propio; reglas generales en ../AGENTS.md
  KANBAN.md
  src/main.cpp         el esqueleto de arriba
  src/<propio>.cpp     registro, idiomas, filtros de teclas, shaders
  locale/              <código>.strings con prefijo propio
  data/                cobertura y semillas (solo metadata)
  guiones/             pruebas dentro del juego
  knowledge/exe/       hallazgos del exe, con direcciones
  re/                  fuera de git
```
