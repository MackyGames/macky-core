#!/bin/bash
# Completes the analysis and exports: decompiled code, coverage and xrefs.sqlite.
# Usage: complete.sh --re <game>/re [--export-only] [--d3d9] [--force]
#   --export-only  leaves the project alone; regenerates the outputs from ghidra-full
#   --d3d9         also writes d3d9_calls.tsv and d3d9_queries.tsv
#   --force        replaces an existing ghidra-full (the old one is deleted at the end)
# ghidra-proj stays intact: the work happens on a copy that becomes ghidra-full when done.
set -euo pipefail
source "$(dirname "$0")/common.sh"

usage() { sed -n '2,7p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
DIR=""; EXPORT_ONLY=0; D3D9=0; FORCE=0
while [ $# -gt 0 ]; do
  case "$1" in
    # The Spanish spellings are hidden transition aliases.
    --re) need_value "$@"; DIR=$2; shift ;;
    --export-only|--solo-exportar) EXPORT_ONLY=1 ;;
    --d3d9) D3D9=1 ;;
    --force|--forzar) FORCE=1 ;;
    *) usage ;;
  esac
  shift
done
[ -n "$DIR" ] || usage
find_ghidra
prepare_java
prepare_re "$DIR"
FULL="$RE/ghidra-full"
NEW=""; OUT=$(mktemp -d "$RE/output-new.XXXXXX")
cleanup() { rm -rf "$OUT"; [ -z "$NEW" ] || rm -rf "$NEW"; }
trap cleanup EXIT

step() {
  echo "== $*"
  "$HERE/run.sh" --re "$RE" --project-dir "$WORK" "$@" | tee -a "$OUT/complete.log" | tail -3
}

if [ $EXPORT_ONLY -eq 1 ]; then
  [ -d "$FULL" ] || error "$FULL does not exist"
  WORK=$FULL
else
  [ -d "$RE/ghidra-proj" ] || error "$RE/ghidra-proj does not exist: run import.sh"
  if [ -e "$FULL" ]; then
    [ $FORCE -eq 1 ] || error "$FULL already exists. Use --force or --export-only"
    ! locked "$FULL" || error "$FULL is open in another Ghidra (there is a .lock)"
  fi
  ! locked "$RE/ghidra-proj" || error "$RE/ghidra-proj is open in another Ghidra (there is a .lock)"
  NEW="$RE/ghidra-full-new.$$"
  clone "$RE/ghidra-proj" "$NEW"
  WORK=$NEW
  step --rw CreateAll.java
  step --rw CreateAll.java lenient
  step --rw FixJT.java all
fi

BASE=$(project_name "$WORK" | LC_ALL=C tr 'A-Z' 'a-z')-decomp-full
step ExportFull.java "$OUT/$BASE.c"
# <base>-fuera.txt (functions outside coverage) is an on-disk name other tools read: unchanged.
step Coverage.java "$OUT/$BASE-fuera.txt"
mkdir "$OUT/xrefs-tsv"
step ExportXrefs.java "$OUT/xrefs-tsv"
python3 -I "$HERE/build_xrefs.py" "$OUT/xrefs-tsv" "$OUT/xrefs.sqlite"
rm -rf "$OUT/xrefs-tsv"
[ $D3D9 -eq 0 ] || step D3D9Calls.java "$OUT"
[ -s "$OUT/$BASE.c" ] || error "the export came out empty"

if [ -n "$NEW" ]; then
  if [ -e "$FULL" ]; then
    OLD="$RE/ghidra-full-old.$$"
    mv "$FULL" "$OLD"
    mv "$NEW" "$FULL"
    rm -rf "$OLD"
  else
    mv "$NEW" "$FULL"
  fi
  NEW=""
fi
mkdir -p "$RE/logs"
mv -f "$OUT/complete.log" "$RE/logs/"
for f in "$OUT"/*; do mv -f "$f" "$RE/"; done
echo "done: $RE"
