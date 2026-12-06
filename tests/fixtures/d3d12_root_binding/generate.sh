#!/bin/sh
# Regenerates root_binding_vs.dxil / root_binding_ps.dxil from root_binding.hlsl.
# Needs a libdxcompiler.dylib (DXC). These were made with the x86_64 one inside CrossOver's
# D3DMetal.framework (Apple GPTK), run under Rosetta; pass another with DXC_LIB=<path>.
# The tests only read the .dxil files: neither DXC nor this script runs at build or test time.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
lib=${DXC_LIB:-"$HOME/Library/Application Support/notproton/runners/crossover-27.0.0.40643/CrossOver/lib/apple_gptk/external/D3DMetal.framework/Versions/A/Resources/libdxcompiler.dylib"}
arch=$(lipo -archs "$lib" | awk '{print $1}')
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang -arch "$arch" -O1 -o "$tmp/dxc_compile" "$here/dxc_compile.c"
run() { if [ "$arch" = x86_64 ]; then arch -x86_64 "$@"; else "$@"; fi; }
run "$tmp/dxc_compile" "$lib" "$here/root_binding.hlsl" vs_main vs_6_0 "$here/root_binding_vs.dxil"
run "$tmp/dxc_compile" "$lib" "$here/root_binding.hlsl" ps_main ps_6_0 "$here/root_binding_ps.dxil"
