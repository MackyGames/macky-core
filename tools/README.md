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
| `macky probar` | Compila y corre `ctest` en los tres modos; toma `/tmp/macky_bench.lock` |
| `macky nuevo <juego>` | Carpeta base de un juego, sin `git init` |

Un comando nuevo es un archivo en `macky_cli/` con `AYUDA`, `configurar(parser)` y `ejecutar(args)`.

## Ghidra

- `ghidra/importar.sh <exe> --re <juego>/re [--completar]` crea el proyecto; `completar.sh` exporta C y `xrefs.sqlite`. Lo extraído del juego nunca va a git, y `--re` no puede estar bajo una carpeta que empiece con punto (Ghidra la rechaza).
- `ghidra/build_decompiler.sh` compila el decompilador arm64 sin editar fuentes. Ghidra 12.1.4 no lo trae para Mac y su Makefile fija x86_64.

## Desde un juego

`MACKY_BUILD_TOOLS` y `MACKY_BUILD_TESTS` son OFF al entrar por `add_subdirectory`. `macky_recomp`, `macky_semilla` y `macky_pso_seed` se piden por nombre: `cmake --build build --target macky_recomp`.
