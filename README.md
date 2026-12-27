# macky-core

C++17 runtime the MackyGames ports depend on: x86/x64 to ARM64 CPU translation, Win32 shims (kernel32, user32, dsound, dinput, winmm) and DirectX (DDraw, D3D8, D3D9, DXGI/D3D12) on Metal 4.

Part of MackyGames: classic PC games running natively on Macs with Apple Silicon, without Wine or Rosetta.

## Status

In development. Architecture and phases in [PLAN.md](PLAN.md).

## Build and test

```bash
tools/prepare.sh
cmake -B build && cmake --build build
ctest --test-dir build --output-on-failure
```

Tools in [tools/README.md](tools/README.md).

## How it is built

Rules and decisions in [AGENTS.md](AGENTS.md).

## License

The code in this repository is released under the [MIT license](LICENSE), © Lovozeto - Esteban Loboguerrero.

- Games, their files and their trademarks belong to their owners and are not included here.
- MackyGames is a trademark of Lovozeto - Esteban Loboguerrero. The MIT license covers the code, not the name or the mark.

## Building without Xcode

Apple's Command Line Tools are enough (`xcode-select --install`, about 1.3 GB). Only the Metal compiler comes with full Xcode: without it, macky-core's own shaders are compiled by macOS when the game opens, and three tests that need that compiler are not registered. A bundle for other people is built with the compiler, so nothing is compiled when they open it (`MACKY_METAL_COMPILER`).
