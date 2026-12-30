#!/bin/bash
# SDL for the apps that players download: Homebrew's is built for the macOS of the Mac that has it, so it does not open
# on an older one. This builds the same two libraries (sdl2-compat, and the SDL 3 it opens) for macOS 26.
# `macky release` puts them inside every app. Versions and checksums: tools/externas.lock.
#
#   tools/build_sdl.sh [folder with the .tar.gz files, if they are already here]
set -euo pipefail
cd "$(dirname "$0")"
value() { sed -n "s/^$1=//p" externas.lock; }
OUT="${MACKY_SDL_DIR:-$(cd "$(git rev-parse --path-format=absolute --git-common-dir)/../.." && pwd)/.deps/sdl-macos26}"
HAVE="${1:-}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

fetch() { # name, version, address
  local file="$WORK/$1.tar.gz"
  if [ -n "$HAVE" ]; then cp "$(find "$HAVE" -name "$1-$2.tar.gz" | head -1)" "$file"; else curl -sSfL -o "$file" "$3"; fi
  echo "$(value "$1_sha256")  $file" | shasum -a 256 -c - >/dev/null || { echo "error: the checksum of $1 is not the one in externas.lock" >&2; exit 1; }
  mkdir "$WORK/$1" && tar -xzf "$file" -C "$WORK/$1" --strip-components 1
}
build() { # name, more options
  local name="$1"; shift
  cmake -S "$WORK/$name" -B "$WORK/$name-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 -DCMAKE_INSTALL_PREFIX="$WORK/out" "$@" >"$WORK/$name.log" 2>&1 &&
    nice cmake --build "$WORK/$name-build" -j 8 --target install >>"$WORK/$name.log" 2>&1 || { tail -30 "$WORK/$name.log" >&2; exit 1; }
}

SDL3="$(value SDL3)"; COMPAT="$(value sdl2-compat)"
fetch SDL3 "$SDL3" "https://github.com/libsdl-org/SDL/releases/download/release-$SDL3/SDL3-$SDL3.tar.gz"
fetch sdl2-compat "$COMPAT" "https://github.com/libsdl-org/sdl2-compat/releases/download/release-$COMPAT/sdl2-compat-$COMPAT.tar.gz"
build SDL3 -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF
build sdl2-compat -DCMAKE_PREFIX_PATH="$WORK/out" -DSDL2COMPAT_TESTS=OFF -DSDL2COMPAT_STATIC=OFF
mkdir -p "$OUT"
cp -L "$WORK/out/lib/libSDL2-2.0.0.dylib" "$WORK/out/lib/libSDL3.0.dylib" "$OUT/"
cp "$WORK/SDL3/LICENSE.txt" "$OUT/LICENSE-SDL3.txt"
cp "$WORK/sdl2-compat/LICENSE.txt" "$OUT/LICENSE-sdl2-compat.txt"
for lib in "$OUT"/*.dylib; do echo "$(basename "$lib") macOS $(vtool -show-build "$lib" | awk '/minos/{print $2}')"; done
