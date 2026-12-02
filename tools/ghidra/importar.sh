#!/bin/bash
# Importa un ejecutable a un proyecto nuevo de Ghidra (<re>/ghidra-proj) con autoanálisis.
# Uso: importar.sh <exe> --re <juego>/re [opciones]
#   --proyecto NOMBRE        nombre del proyecto (por defecto, el del exe sin extensión)
#   --noexec-desde 0xDIR     bloques desde esa dirección dejan de ser ejecutables (VM de SecuROM, etc.)
#   --noexec-secciones A,B   lo mismo, por nombre de sección
#   --cpus N                 hilos del análisis (por defecto 8)
#   --completar              al terminar corre completar.sh
#   --forzar                 reemplaza un ghidra-proj que ya exista (el viejo se borra solo si el import sale bien)
set -euo pipefail
source "$(dirname "$0")/comun.sh"

uso() { sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
EXE=""; DIR=""; NOMBRE=""; DESDE=""; SECCIONES=""; CPUS=8; COMPLETAR=0; FORZAR=0
while [ $# -gt 0 ]; do
  case "$1" in
    --re) valor "$@"; DIR=$2; shift ;;
    --proyecto) valor "$@"; NOMBRE=$2; shift ;;
    --noexec-desde) valor "$@"; DESDE=$2; shift ;;
    --noexec-secciones) valor "$@"; SECCIONES=$2; shift ;;
    --cpus) valor "$@"; CPUS=$2; shift ;;
    --completar) COMPLETAR=1 ;;
    --forzar) FORZAR=1 ;;
    -*) uso ;;
    *) [ -z "$EXE" ] || uso; EXE=$1 ;;
  esac
  shift
done
[ -n "$EXE" ] && [ -n "$DIR" ] || uso
[ -f "$EXE" ] || error "no existe el ejecutable $EXE"
[ -z "$DESDE" ] || [[ "$DESDE" =~ ^(0x)?[0-9a-fA-F]+$ ]] || error "--noexec-desde espera una dirección hex: $DESDE"
buscar_ghidra
preparar_java
preparar_re "$DIR" crear
EXE=$(cd "$(dirname "$EXE")" && pwd)/$(basename "$EXE")
if [ -z "$NOMBRE" ]; then NOMBRE=$(basename "$EXE"); NOMBRE=${NOMBRE%.*}; fi
NOMBRE=$(printf '%s' "$NOMBRE" | LC_ALL=C tr -c 'A-Za-z0-9_-' '_')

PROY="$RE/ghidra-proj"
if [ -e "$PROY" ]; then
  [ $FORZAR -eq 1 ] || error "ya existe $PROY. Usa --forzar para reemplazarlo"
  ! bloqueado "$PROY" || error "$PROY está abierto en otro Ghidra (hay un .lock)"
fi
mkdir -p "$RE/logs"
NUEVO=$(mktemp -d "$RE/ghidra-proj-nuevo.XXXXXX")
trap 'rm -rf "$NUEVO"' EXIT

ARGS=("$NUEVO" "$NOMBRE" -import "$EXE" -scriptPath "$SCRIPTS" -max-cpu "$CPUS")
PRE=()
[ -z "$DESDE" ] || PRE+=("desde=$DESDE")
[ -z "$SECCIONES" ] || PRE+=("secciones=$SECCIONES")
[ ${#PRE[@]} -eq 0 ] || ARGS+=(-preScript SetNoExec.java "${PRE[@]}")

echo "importando $(basename "$EXE") (puede tardar varios minutos)..."
headless "$RE/logs/importar.log" "${ARGS[@]}" || error "falló el import"
grep -q 'REPORT: Import succeeded' "$RE/logs/importar.log" || error "Ghidra no confirmó el import: $RE/logs/importar.log"
salida_script "$RE/logs/importar.log" SetNoExec.java

if [ -e "$PROY" ]; then
  VIEJO="$RE/ghidra-proj-viejo.$$"
  mv "$PROY" "$VIEJO"
  mv "$NUEVO" "$PROY"
  rm -rf "$VIEJO"
else
  mv "$NUEVO" "$PROY"
fi
printf 'proyecto=%s\nprograma=%s\nsha256=%s\n' "$NOMBRE" "$(basename "$EXE")" "$(shasum -a 256 "$EXE" | cut -d' ' -f1)" > "$RE/proyecto.conf"
echo "listo: $PROY ($NOMBRE)"
if [ $COMPLETAR -eq 1 ]; then
  if [ $FORZAR -eq 1 ]; then exec "$AQUI/completar.sh" --re "$RE" --forzar; fi
  exec "$AQUI/completar.sh" --re "$RE"
fi
