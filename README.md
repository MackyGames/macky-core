# macky-core

Runtime C++17 del que dependen los ports de MackyGames: traducción de CPU x86/x64 a ARM64, shims de Win32 (kernel32, user32, dsound, dinput, winmm) y DirectX (DDraw, D3D8, D3D9, DXGI/D3D12) sobre Metal 4.

Parte de MackyGames: juegos clásicos de PC nativos en Mac con Apple Silicon, sin Wine ni Rosetta.

## Estado

En desarrollo. Arquitectura y fases en [PLAN.md](PLAN.md).

## Compilar y probar

```bash
tools/preparar.sh
cmake -B build && cmake --build build
ctest --test-dir build --output-on-failure
```

Herramientas en [tools/README.md](tools/README.md).

## Cómo está hecho

Reglas y decisiones en [AGENTS.md](AGENTS.md).

## Licencia

El código de este repositorio se publica bajo la [licencia MIT](LICENSE), © Lovozeto - Esteban Loboguerrero.

- Los juegos, sus archivos y sus marcas son de sus dueños y no se incluyen aquí.
- MackyGames es una marca de Lovozeto - Esteban Loboguerrero. La licencia MIT cubre el código, no el nombre ni la marca.
