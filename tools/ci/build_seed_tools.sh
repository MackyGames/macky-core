#!/bin/bash
# Builds only macky_pso_seed and macky_seed, without CMake or the rest of macky_core, so the
# shared-cache import and the seed release run on ubuntu runners (.github/workflows/cache-import.yml).
# Linux needs a C++17 compiler, zlib and OpenSSL headers (preinstalled on ubuntu-24.04 runners).
#
#   tools/ci/build_seed_tools.sh <out dir>      -> <out>/macky_pso_seed, <out>/macky_seed
set -euo pipefail
CORE="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="${1:?usage: build_seed_tools.sh <out dir>}"
mkdir -p "$OUT"
CXX="${CXX:-c++}"
FLAGS=(-std=c++17 -O2 -I"$CORE/include" -I"$CORE/src/shared_cache")
LIBS=(-lz)
[ "$(uname)" = Darwin ] || LIBS+=(-lcrypto)
"$CXX" "${FLAGS[@]}" "$CORE/tools/pso_seed.cpp" "$CORE/src/render_core/pso_list.cpp" \
  "$CORE/src/render_core/frontends/d3d12/d3d12_pso_key.cpp" -o "$OUT/macky_pso_seed"
"$CXX" "${FLAGS[@]}" "$CORE/tools/seed.cpp" "$CORE/src/shared_cache/seed_update.cpp" "$CORE/src/shared_cache/ed25519.cpp" \
  "$CORE/src/shared_cache/state.cpp" "$CORE/src/render_core/pso_list.cpp" \
  "$CORE/src/render_core/frontends/d3d12/d3d12_pso_key.cpp" "${LIBS[@]}" -o "$OUT/macky_seed"
echo "built $OUT/macky_pso_seed $OUT/macky_seed"
