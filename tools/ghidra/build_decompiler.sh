#!/bin/bash
# Compila el decompilador nativo arm64 de Ghidra y lo instala en <ghidra_dir>.
# Uso: build_decompiler.sh [--forzar] <ghidra_dir>
#
# Por qué existe: el Makefile de Ghidra fija en Darwin ARCH_TYPE=-arch x86_64 y
# -mmacosx-version-min=10.6, así que `make ghidra_opt` a secas deja un binario que corre por
# Rosetta dentro de os/mac_arm_64. Aquí se pasan esas variables por línea de comandos (make les da
# prioridad) y no se edita ninguna fuente. No hace falta compilar `sleigh`: la distribución ya trae
# los .sla, y si faltara uno lo compila Java.
set -euo pipefail

uso() { echo "Uso: build_decompiler.sh [--forzar] <ghidra_dir>" >&2; exit 2; }
error() { echo "build_decompiler: $*" >&2; exit 1; }

FORZAR=0; GHIDRA=""
while [ $# -gt 0 ]; do
  case "$1" in
    --forzar) FORZAR=1 ;;
    -*) uso ;;
    *) [ -z "$GHIDRA" ] || uso; GHIDRA=$1 ;;
  esac
  shift
done
[ -n "$GHIDRA" ] || uso
[ "$(uname -s)" = Darwin ] || error "solo funciona en macOS"
[ -d "$GHIDRA" ] || error "no existe el directorio $GHIDRA"
GHIDRA=$(cd "$GHIDRA" && pwd)
MODULO="$GHIDRA/Ghidra/Features/Decompiler"
FUENTES="$MODULO/src/decompile/cpp"
DESTINO="$MODULO/os/mac_arm_64"
[ -f "$FUENTES/Makefile" ] || error "no encuentro $FUENTES/Makefile: ¿es un Ghidra completo?"
xcrun --find clang++ >/dev/null 2>&1 || error "faltan las herramientas de Xcode: corre xcode-select --install"

BANDERAS="-mmacosx-version-min=11.0 -w"
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
# Huella de las fuentes y de las banderas: si cambia la versión de Ghidra, se recompila.
huella() {
  cd "$FUENTES"
  { echo "$BANDERAS"
    find . -maxdepth 1 -type f \( -name '*.cc' -o -name '*.hh' -o -name '*.h' -o -name '*.y' -o -name '*.l' -o -name Makefile \) \
      | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256
  } | shasum -a 256 | cut -d' ' -f1
}
MARCA="$DESTINO/decompile.macky"
HUELLA=$(huella)

if [ $FORZAR -eq 0 ] && [ -x "$DESTINO/decompile" ] && [ -f "$MARCA" ] \
   && [ "$(lipo -archs "$DESTINO/decompile" 2>/dev/null)" = arm64 ] \
   && [ "$(cat "$MARCA")" = "$HUELLA $(sha "$DESTINO/decompile")" ]; then
  echo "decompile arm64 ya está al día en $DESTINO"
  exit 0
fi
[ -w "$MODULO" ] || error "no puedo escribir en $MODULO"

# make no soporta espacios en las rutas: si TMPDIR los tiene, se usa /tmp.
BASE=${TMPDIR:-/tmp}
case "$BASE" in *" "*) BASE=/tmp ;; esac
TMP=$(mktemp -d "${BASE%/}/macky-decompile.XXXXXX")
NUEVO=""; NUEVA_MARCA=""
limpiar() {
  rm -rf "$TMP"
  [ -z "$NUEVO" ] || rm -f "$NUEVO"
  [ -z "$NUEVA_MARCA" ] || rm -f "$NUEVA_MARCA"
}
trap limpiar EXIT
cp -pR "$FUENTES"/. "$TMP/"

HILOS=$(sysctl -n hw.ncpu)
echo "compilando decompile arm64 ($HILOS hilos)..."
if ! make -C "$TMP" -j"$HILOS" ghidra_opt ARCH_TYPE="-arch arm64" ADDITIONAL_FLAGS="$BANDERAS" > "$TMP/make.log" 2>&1; then
  tail -20 "$TMP/make.log" >&2
  error "falló la compilación"
fi
ARCOS=$(lipo -archs "$TMP/ghidra_opt")
[ "$ARCOS" = arm64 ] || error "el binario salió '$ARCOS' y se esperaba arm64"
codesign --verify "$TMP/ghidra_opt" 2>/dev/null || codesign -s - -f "$TMP/ghidra_opt"
# Arranque mínimo: con la entrada vacía debe cargar y salir sin señal (código menor que 126).
RC=0
"$TMP/ghidra_opt" < /dev/null > /dev/null 2>&1 || RC=$?
[ $RC -lt 126 ] || error "el binario no arranca (código $RC)"

# Instalación atómica: copia al mismo volumen y rename.
mkdir -p "$DESTINO"
NUEVO=$(mktemp "$DESTINO/.decompile.XXXXXX")
cp "$TMP/ghidra_opt" "$NUEVO"
chmod 755 "$NUEVO"
NUEVA_MARCA=$(mktemp "$DESTINO/.marca.XXXXXX")
echo "$HUELLA $(sha "$NUEVO")" > "$NUEVA_MARCA"
chmod 644 "$NUEVA_MARCA"
mv -f "$NUEVO" "$DESTINO/decompile"; NUEVO=""
mv -f "$NUEVA_MARCA" "$MARCA"; NUEVA_MARCA=""
echo "instalado $DESTINO/decompile ($(lipo -archs "$DESTINO/decompile"))"
