#!/bin/bash
# Runs a Ghidra script on a game's project.
# Usage: run.sh --re <game>/re [--rw] [--project-dir DIR] <Script.java> [args...]
# By default it works with -readOnly on a temporary clone: it neither locks nor touches the project, and
# it works even if another session has it open. --rw works on the real project and saves it.
# The project is <re>/ghidra-full if it exists; otherwise <re>/ghidra-proj.
# <Script.java> is looked up in tools/ghidra/scripts or given with a path.
set -euo pipefail
source "$(dirname "$0")/common.sh"

usage() { sed -n '2,7p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
DIR=""; RW=0; PROJ=""
while [ $# -gt 0 ]; do
  case "$1" in
    --re) need_value "$@"; DIR=$2; shift ;;
    --rw) RW=1 ;;
    --project-dir|--proyecto-dir) need_value "$@"; PROJ=$2; shift ;;  # --proyecto-dir: old alias
    -*) usage ;;
    *) break ;;
  esac
  shift
done
[ -n "$DIR" ] && [ $# -ge 1 ] || usage
SCRIPT=$1; shift
find_ghidra
prepare_java
# Read-only writes nothing into re/, not even the .gitignore.
if [ $RW -eq 1 ]; then prepare_re "$DIR"
else [ -d "$DIR" ] || error "$DIR does not exist"; RE=$(cd "$DIR" && pwd); fi

if [ -z "$PROJ" ]; then
  if [ -d "$RE/ghidra-full" ]; then PROJ="$RE/ghidra-full"
  elif [ -d "$RE/ghidra-proj" ]; then PROJ="$RE/ghidra-proj"
  else error "neither ghidra-full nor ghidra-proj in $RE: run import.sh"; fi
fi
[ -d "$PROJ" ] || error "$PROJ does not exist"
NAME=$(project_name "$PROJ")
PROGRAM=$(sed -n 's/^programa=//p' "$RE/proyecto.conf" 2>/dev/null || true)

SEARCH="$SCRIPTS"
case "$SCRIPT" in */*) SEARCH="$(cd "$(dirname "$SCRIPT")" && pwd);$SCRIPTS"; SCRIPT=$(basename "$SCRIPT") ;; esac

TMP=$(mktemp -d "${TMPDIR:-/tmp}/macky-ghidra.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
ARGS=("$NAME" -process)
[ -z "$PROGRAM" ] || ARGS+=("$PROGRAM")
ARGS+=(-noanalysis -scriptPath "$SEARCH")
if [ $RW -eq 1 ]; then
  ! locked "$PROJ" || error "$PROJ is open in another Ghidra (there is a .lock)"
  mkdir -p "$RE/logs"
  LOG="$RE/logs/${SCRIPT%.java}.log"
else
  # Changes are lost with the clone; -readOnly also prevents saving.
  clone "$PROJ" "$TMP/project"
  PROJ="$TMP/project"
  ARGS+=(-readOnly)
  LOG="$TMP/log"
fi
if ! headless "$LOG" "$PROJ" "${ARGS[@]}" -postScript "$SCRIPT" "$@"; then
  # The temporary log goes away with the clone: leave its end visible.
  [ $RW -eq 1 ] || tail -15 "$LOG" | cut -c1-300 >&2
  exit 1
fi
grep -q "$SCRIPT" "$LOG" || error "Ghidra never ran $SCRIPT (project without a program?)"
script_output "$LOG" "$SCRIPT"
