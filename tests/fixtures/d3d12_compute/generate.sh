#!/bin/sh
# Regenerates compute_rmw.dxil / compute_atomic.dxil from compute.hlsl with the DXC driver of
# ../d3d12_root_binding (dxc_compile.c). Needs a libdxcompiler.dylib (DXC): by default the x86_64
# one inside CrossOver's D3DMetal.framework (Apple GPTK), run under Rosetta; pass another with
# DXC_LIB=<path>. The tests only read the .dxil files: neither DXC nor this script runs at build
# or test time.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
lib=${DXC_LIB:-"$HOME/Library/Application Support/notproton/runners/crossover-27.0.0.40643/CrossOver/lib/apple_gptk/external/D3DMetal.framework/Versions/A/Resources/libdxcompiler.dylib"}
arch=$(lipo -archs "$lib" | awk '{print $1}')
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang -arch "$arch" -O1 -o "$tmp/dxc_compile" "$here/../d3d12_root_binding/dxc_compile.c"
run() { if [ "$arch" = x86_64 ]; then arch -x86_64 "$@"; else "$@"; fi; }
run "$tmp/dxc_compile" "$lib" "$here/compute.hlsl" cs_rmw cs_6_0 "$here/compute_rmw.dxil"
run "$tmp/dxc_compile" "$lib" "$here/compute.hlsl" cs_atomic cs_6_0 "$here/compute_atomic.dxil"
