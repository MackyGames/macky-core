#!/bin/bash
# Corre un script de Ghidra sobre el proyecto de un juego.
# Uso: ejecutar.sh --re <juego>/re [--rw] [--proyecto-dir DIR] <Script.java> [args...]
# Por defecto trabaja con -readOnly sobre un clon temporal: no bloquea el proyecto ni lo toca, y
# funciona aunque otra sesión lo tenga abierto. --rw trabaja sobre el proyecto real y lo guarda.
# El proyecto es <re>/ghidra-full si existe; si no, <re>/ghidra-proj.
# <Script.java> se busca en tools/ghidra/scripts o se da con ruta.
set -euo pipefail
source "$(dirname "$0")/comun.sh"

uso() { sed -n '2,7p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
DIR=""; RW=0; PROY=""
while [ $# -gt 0 ]; do
  case "$1" in
    --re) valor "$@"; DIR=$2; shift ;;
    --rw) RW=1 ;;
    --proyecto-dir) valor "$@"; PROY=$2; shift ;;
    -*) uso ;;
    *) break ;;
  esac
  shift
done
[ -n "$DIR" ] && [ $# -ge 1 ] || uso
SCRIPT=$1; shift
buscar_ghidra
preparar_java
# En solo lectura no se escribe nada en re/, ni siquiera el .gitignore.
if [ $RW -eq 1 ]; then preparar_re "$DIR"
else [ -d "$DIR" ] || error "no existe $DIR"; RE=$(cd "$DIR" && pwd); fi

if [ -z "$PROY" ]; then
  if [ -d "$RE/ghidra-full" ]; then PROY="$RE/ghidra-full"
  elif [ -d "$RE/ghidra-proj" ]; then PROY="$RE/ghidra-proj"
  else error "no hay ghidra-full ni ghidra-proj en $RE: corre importar.sh"; fi
fi
[ -d "$PROY" ] || error "no existe $PROY"
NOMBRE=$(nombre_proyecto "$PROY")
PROGRAMA=$(sed -n 's/^programa=//p' "$RE/proyecto.conf" 2>/dev/null || true)

RUTA="$SCRIPTS"
case "$SCRIPT" in */*) RUTA="$(cd "$(dirname "$SCRIPT")" && pwd);$SCRIPTS"; SCRIPT=$(basename "$SCRIPT") ;; esac

TMP=$(mktemp -d "${TMPDIR:-/tmp}/macky-ghidra.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
ARGS=("$NOMBRE" -process)
[ -z "$PROGRAMA" ] || ARGS+=("$PROGRAMA")
ARGS+=(-noanalysis -scriptPath "$RUTA")
if [ $RW -eq 1 ]; then
  ! bloqueado "$PROY" || error "$PROY está abierto en otro Ghidra (hay un .lock)"
  mkdir -p "$RE/logs"
  LOG="$RE/logs/${SCRIPT%.java}.log"
else
  # Los cambios se pierden con el clon; -readOnly además evita el guardado.
  clonar "$PROY" "$TMP/proyecto"
  PROY="$TMP/proyecto"
  ARGS+=(-readOnly)
  LOG="$TMP/log"
fi
if ! headless "$LOG" "$PROY" "${ARGS[@]}" -postScript "$SCRIPT" "$@"; then
  # El log temporal se borra con el clon: se deja el final a la vista.
  [ $RW -eq 1 ] || tail -15 "$LOG" | cut -c1-300 >&2
  exit 1
fi
grep -q "$SCRIPT" "$LOG" || error "Ghidra no llegó a correr $SCRIPT (¿proyecto sin programa?)"
salida_script "$LOG" "$SCRIPT"
