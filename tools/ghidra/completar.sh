#!/bin/bash
# Completa el análisis y exporta: decompilado, cobertura y xrefs.sqlite.
# Uso: completar.sh --re <juego>/re [--solo-exportar] [--d3d9] [--forzar]
#   --solo-exportar  no toca el proyecto; regenera las salidas desde ghidra-full
#   --d3d9           además genera d3d9_calls.tsv y d3d9_queries.tsv
#   --forzar         reemplaza un ghidra-full que ya exista (el viejo se borra al final)
# ghidra-proj queda intacto: se trabaja sobre una copia que pasa a ser ghidra-full al terminar.
set -euo pipefail
source "$(dirname "$0")/comun.sh"

uso() { sed -n '2,7p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
DIR=""; SOLO=0; D3D9=0; FORZAR=0
while [ $# -gt 0 ]; do
  case "$1" in
    --re) valor "$@"; DIR=$2; shift ;;
    --solo-exportar) SOLO=1 ;;
    --d3d9) D3D9=1 ;;
    --forzar) FORZAR=1 ;;
    *) uso ;;
  esac
  shift
done
[ -n "$DIR" ] || uso
buscar_ghidra
preparar_java
preparar_re "$DIR"
FULL="$RE/ghidra-full"
NUEVO=""; SALIDA=$(mktemp -d "$RE/salida-nueva.XXXXXX")
limpiar() { rm -rf "$SALIDA"; [ -z "$NUEVO" ] || rm -rf "$NUEVO"; }
trap limpiar EXIT

paso() {
  echo "== $*"
  "$AQUI/ejecutar.sh" --re "$RE" --proyecto-dir "$TRABAJO" "$@" | tee -a "$SALIDA/completar.log" | tail -3
}

if [ $SOLO -eq 1 ]; then
  [ -d "$FULL" ] || error "no existe $FULL"
  TRABAJO=$FULL
else
  [ -d "$RE/ghidra-proj" ] || error "no existe $RE/ghidra-proj: corre importar.sh"
  if [ -e "$FULL" ]; then
    [ $FORZAR -eq 1 ] || error "ya existe $FULL. Usa --forzar o --solo-exportar"
    ! bloqueado "$FULL" || error "$FULL está abierto en otro Ghidra (hay un .lock)"
  fi
  ! bloqueado "$RE/ghidra-proj" || error "$RE/ghidra-proj está abierto en otro Ghidra (hay un .lock)"
  NUEVO="$RE/ghidra-full-nuevo.$$"
  clonar "$RE/ghidra-proj" "$NUEVO"
  TRABAJO=$NUEVO
  paso --rw CreateAll.java
  paso --rw CreateAll.java lenient
  paso --rw FixJT.java all
fi

BASE=$(nombre_proyecto "$TRABAJO" | LC_ALL=C tr 'A-Z' 'a-z')-decomp-full
paso ExportFull.java "$SALIDA/$BASE.c"
paso Coverage.java "$SALIDA/$BASE-fuera.txt"
mkdir "$SALIDA/xrefs-tsv"
paso ExportXrefs.java "$SALIDA/xrefs-tsv"
python3 -I "$AQUI/build_xrefs.py" "$SALIDA/xrefs-tsv" "$SALIDA/xrefs.sqlite"
rm -rf "$SALIDA/xrefs-tsv"
[ $D3D9 -eq 0 ] || paso D3D9Calls.java "$SALIDA"
[ -s "$SALIDA/$BASE.c" ] || error "el export salió vacío"

if [ -n "$NUEVO" ]; then
  if [ -e "$FULL" ]; then
    VIEJO="$RE/ghidra-full-viejo.$$"
    mv "$FULL" "$VIEJO"
    mv "$NUEVO" "$FULL"
    rm -rf "$VIEJO"
  else
    mv "$NUEVO" "$FULL"
  fi
  NUEVO=""
fi
mkdir -p "$RE/logs"
mv -f "$SALIDA/completar.log" "$RE/logs/"
for f in "$SALIDA"/*; do mv -f "$f" "$RE/"; done
echo "listo: $RE"
