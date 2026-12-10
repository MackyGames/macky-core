#!/bin/bash
# Builds Ghidra's native arm64 decompiler and installs it into <ghidra_dir>.
# Usage: build_decompiler.sh [--force] <ghidra_dir>
#
# Why it exists: on Darwin Ghidra's Makefile pins ARCH_TYPE=-arch x86_64 and
# -mmacosx-version-min=10.6, so a plain `make ghidra_opt` leaves a binary that runs under
# Rosetta inside os/mac_arm_64. Here those variables are passed on the command line (make gives them
# priority) and no source is edited. There is no need to build `sleigh`: the distribution already ships
# the .sla files, and Java compiles any missing one.
set -euo pipefail

usage() { echo "Usage: build_decompiler.sh [--force] <ghidra_dir>" >&2; exit 2; }
error() { echo "build_decompiler: $*" >&2; exit 1; }

FORCE=0; GHIDRA=""
while [ $# -gt 0 ]; do
  case "$1" in
    --force|--forzar) FORCE=1 ;;  # --forzar: old Spanish alias
    -*) usage ;;
    *) [ -z "$GHIDRA" ] || usage; GHIDRA=$1 ;;
  esac
  shift
done
[ -n "$GHIDRA" ] || usage
[ "$(uname -s)" = Darwin ] || error "only works on macOS"
[ -d "$GHIDRA" ] || error "the directory $GHIDRA does not exist"
GHIDRA=$(cd "$GHIDRA" && pwd)
MODULE="$GHIDRA/Ghidra/Features/Decompiler"
SOURCES="$MODULE/src/decompile/cpp"
DEST="$MODULE/os/mac_arm_64"
[ -f "$SOURCES/Makefile" ] || error "cannot find $SOURCES/Makefile: is it a full Ghidra?"
xcrun --find clang++ >/dev/null 2>&1 || error "the Xcode tools are missing: run xcode-select --install"

FLAGS="-mmacosx-version-min=11.0 -w"
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
# Fingerprint of the sources and the flags: if the Ghidra version changes, it is rebuilt.
fingerprint() {
  cd "$SOURCES"
  { echo "$FLAGS"
    find . -maxdepth 1 -type f \( -name '*.cc' -o -name '*.hh' -o -name '*.h' -o -name '*.y' -o -name '*.l' -o -name Makefile \) \
      | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256
  } | shasum -a 256 | cut -d' ' -f1
}
MARK="$DEST/decompile.macky"
FINGERPRINT=$(fingerprint)

if [ $FORCE -eq 0 ] && [ -x "$DEST/decompile" ] && [ -f "$MARK" ] \
   && [ "$(lipo -archs "$DEST/decompile" 2>/dev/null)" = arm64 ] \
   && [ "$(cat "$MARK")" = "$FINGERPRINT $(sha "$DEST/decompile")" ]; then
  echo "decompile arm64 is already up to date in $DEST"
  exit 0
fi
[ -w "$MODULE" ] || error "cannot write to $MODULE"

# make does not support spaces in paths: if TMPDIR has any, /tmp is used.
BASE=${TMPDIR:-/tmp}
case "$BASE" in *" "*) BASE=/tmp ;; esac
TMP=$(mktemp -d "${BASE%/}/macky-decompile.XXXXXX")
NEW=""; NEW_MARK=""
cleanup() {
  rm -rf "$TMP"
  [ -z "$NEW" ] || rm -f "$NEW"
  [ -z "$NEW_MARK" ] || rm -f "$NEW_MARK"
}
trap cleanup EXIT
cp -pR "$SOURCES"/. "$TMP/"

THREADS=$(sysctl -n hw.ncpu)
echo "building decompile arm64 ($THREADS threads)..."
if ! make -C "$TMP" -j"$THREADS" ghidra_opt ARCH_TYPE="-arch arm64" ADDITIONAL_FLAGS="$FLAGS" > "$TMP/make.log" 2>&1; then
  tail -20 "$TMP/make.log" >&2
  error "the build failed"
fi
ARCHS=$(lipo -archs "$TMP/ghidra_opt")
[ "$ARCHS" = arm64 ] || error "the binary came out '$ARCHS' and arm64 was expected"
codesign --verify "$TMP/ghidra_opt" 2>/dev/null || codesign -s - -f "$TMP/ghidra_opt"
# Minimal start: with empty input it must load and exit without a signal (exit code below 126).
RC=0
"$TMP/ghidra_opt" < /dev/null > /dev/null 2>&1 || RC=$?
[ $RC -lt 126 ] || error "the binary does not start (exit code $RC)"

# Atomic install: copy to the same volume and rename.
mkdir -p "$DEST"
NEW=$(mktemp "$DEST/.decompile.XXXXXX")
cp "$TMP/ghidra_opt" "$NEW"
chmod 755 "$NEW"
NEW_MARK=$(mktemp "$DEST/.mark.XXXXXX")
echo "$FINGERPRINT $(sha "$NEW")" > "$NEW_MARK"
chmod 644 "$NEW_MARK"
mv -f "$NEW" "$DEST/decompile"; NEW=""
mv -f "$NEW_MARK" "$MARK"; NEW_MARK=""
echo "installed $DEST/decompile ($(lipo -archs "$DEST/decompile"))"
