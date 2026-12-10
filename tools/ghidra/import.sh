#!/bin/bash
# Imports an executable into a new Ghidra project (<re>/ghidra-proj) with auto-analysis.
# Usage: import.sh <exe> --re <game>/re [options]
#   --project NAME           project name (defaults to the exe name without extension)
#   --noexec-from 0xADDR     blocks from that address on stop being executable (SecuROM VM, etc.)
#   --noexec-sections A,B    the same, by section name
#   --cpus N                 analysis threads (8 by default)
#   --complete               runs complete.sh when done
#   --force                  replaces an existing ghidra-proj (the old one is deleted only if the import succeeds)
set -euo pipefail
source "$(dirname "$0")/common.sh"

usage() { sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
EXE=""; DIR=""; NAME=""; FROM=""; SECTIONS=""; CPUS=8; COMPLETE=0; FORCE=0
while [ $# -gt 0 ]; do
  case "$1" in
    # The Spanish spellings are hidden transition aliases.
    --re) need_value "$@"; DIR=$2; shift ;;
    --project|--proyecto) need_value "$@"; NAME=$2; shift ;;
    --noexec-from|--noexec-desde) need_value "$@"; FROM=$2; shift ;;
    --noexec-sections|--noexec-secciones) need_value "$@"; SECTIONS=$2; shift ;;
    --cpus) need_value "$@"; CPUS=$2; shift ;;
    --complete|--completar) COMPLETE=1 ;;
    --force|--forzar) FORCE=1 ;;
    -*) usage ;;
    *) [ -z "$EXE" ] || usage; EXE=$1 ;;
  esac
  shift
done
[ -n "$EXE" ] && [ -n "$DIR" ] || usage
[ -f "$EXE" ] || error "the executable $EXE does not exist"
[ -z "$FROM" ] || [[ "$FROM" =~ ^(0x)?[0-9a-fA-F]+$ ]] || error "--noexec-from expects a hex address: $FROM"
find_ghidra
prepare_java
prepare_re "$DIR" create
EXE=$(cd "$(dirname "$EXE")" && pwd)/$(basename "$EXE")
if [ -z "$NAME" ]; then NAME=$(basename "$EXE"); NAME=${NAME%.*}; fi
NAME=$(printf '%s' "$NAME" | LC_ALL=C tr -c 'A-Za-z0-9_-' '_')

PROJ="$RE/ghidra-proj"
if [ -e "$PROJ" ]; then
  [ $FORCE -eq 1 ] || error "$PROJ already exists. Use --force to replace it"
  ! locked "$PROJ" || error "$PROJ is open in another Ghidra (there is a .lock)"
fi
mkdir -p "$RE/logs"
NEW=$(mktemp -d "$RE/ghidra-proj-new.XXXXXX")
trap 'rm -rf "$NEW"' EXIT

ARGS=("$NEW" "$NAME" -import "$EXE" -scriptPath "$SCRIPTS" -max-cpu "$CPUS")
PRE=()
[ -z "$FROM" ] || PRE+=("from=$FROM")
[ -z "$SECTIONS" ] || PRE+=("sections=$SECTIONS")
[ ${#PRE[@]} -eq 0 ] || ARGS+=(-preScript SetNoExec.java "${PRE[@]}")

echo "importing $(basename "$EXE") (this can take several minutes)..."
headless "$RE/logs/import.log" "${ARGS[@]}" || error "the import failed"
grep -q 'REPORT: Import succeeded' "$RE/logs/import.log" || error "Ghidra did not confirm the import: $RE/logs/import.log"
script_output "$RE/logs/import.log" SetNoExec.java

if [ -e "$PROJ" ]; then
  OLD="$RE/ghidra-proj-old.$$"
  mv "$PROJ" "$OLD"
  mv "$NEW" "$PROJ"
  rm -rf "$OLD"
else
  mv "$NEW" "$PROJ"
fi
# proyecto.conf and its keys are an on-disk format read by run.sh and older checkouts: names unchanged.
printf 'proyecto=%s\nprograma=%s\nsha256=%s\n' "$NAME" "$(basename "$EXE")" "$(shasum -a 256 "$EXE" | cut -d' ' -f1)" > "$RE/proyecto.conf"
echo "done: $PROJ ($NAME)"
if [ $COMPLETE -eq 1 ]; then
  if [ $FORCE -eq 1 ]; then exec "$HERE/complete.sh" --re "$RE" --force; fi
  exec "$HERE/complete.sh" --re "$RE"
fi
