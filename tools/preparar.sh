#!/usr/bin/env bash
# tools/preparar.sh: el único comando tras clonar macky-core.
#
#   tools/preparar.sh                 revisa (por defecto, no cambia nada)
#   tools/preparar.sh --revisar       igual: tabla ok/falta/versión y los comandos de brew que faltan
#   tools/preparar.sh --instalar      instala Ghidra (versión y SHA-256 fijos en tools/externas.lock)
#   tools/preparar.sh --instalar --ghidra-desde <dir>
#                                     copia una instalación existente de la MISMA versión en vez de bajarla
#
# Las externas van a ${MACKY_EXTERNAS:-<checkout principal>/.externas} (ignorada por git). El checkout
# principal se resuelve con `git rev-parse --git-common-dir`, así todos los worktrees comparten la carpeta.
# Nunca ejecuta brew: solo imprime los comandos. Sale con 1 si falta algo obligatorio.
#
# Variables solo para pruebas: MACKY_LOCK (otro externas.lock), MACKY_EXTERNAS.
set -u

AQUI="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
RAIZ="$(cd "$AQUI/.." && pwd -P)"
LOCK="${MACKY_LOCK:-$AQUI/externas.lock}"

MODO="revisar"
GHIDRA_DESDE=""
while [ $# -gt 0 ]; do
  case "$1" in
    --revisar) MODO="revisar" ;;
    --instalar) MODO="instalar" ;;
    --ghidra-desde)
      [ $# -ge 2 ] || { echo "error: --ghidra-desde pide una carpeta" >&2; exit 2; }
      GHIDRA_DESDE="$2"; shift ;;
    -h|--help) sed -n '2,15p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "error: argumento desconocido: $1 (usa --revisar o --instalar)" >&2; exit 2 ;;
  esac
  shift
done

if [ -n "$GHIDRA_DESDE" ] && [ "$MODO" != "instalar" ]; then
  echo "error: --ghidra-desde solo vale con --instalar" >&2; exit 2
fi
[ -f "$LOCK" ] || { echo "error: no existe $LOCK" >&2; exit 2; }

# Lee una clave del lock sin ejecutarlo.
lock() { sed -n "s/^$1=//p" "$LOCK" | head -n 1; }

GHIDRA_VERSION="$(lock ghidra_version)"
GHIDRA_URL="$(lock ghidra_url)"
GHIDRA_SHA256="$(lock ghidra_sha256)"
JAVA_MINIMO="$(lock java_minimo)"
OBL_XCODE="$(lock obligatorias_xcode)"
OBL_BREW="$(lock obligatorias_brew)"
OPC_BREW="$(lock opcionales_brew)"
for v in GHIDRA_VERSION GHIDRA_URL GHIDRA_SHA256 JAVA_MINIMO; do
  [ -n "${!v}" ] || { echo "error: falta ${v} en $LOCK" >&2; exit 2; }
done

# Checkout principal: el padre del directorio común de git (igual para todos los worktrees).
checkout_principal() {
  local gcd
  gcd="$(git -C "$RAIZ" rev-parse --git-common-dir 2>/dev/null)" || { echo "$RAIZ"; return; }
  case "$gcd" in /*) ;; *) gcd="$RAIZ/$gcd" ;; esac
  gcd="$(cd "$gcd" 2>/dev/null && pwd -P)" || { echo "$RAIZ"; return; }
  dirname "$gcd"
}
EXT="${MACKY_EXTERNAS:-$(checkout_principal)/.externas}"
GHIDRA_DIR="$EXT/ghidra-$GHIDRA_VERSION"

# ---------------------------------------------------------------------------------------------
# Revisión
# ---------------------------------------------------------------------------------------------
FALTA_OBL=0
BREW_FALTA=""
OTROS_PASOS=""

fila() { printf '  %-12s %-7s %s\n' "$1" "$2" "$3"; }

tiene() { command -v "$1" >/dev/null 2>&1; }

version_de() {  # primera línea que parezca versión
  "$@" 2>&1 | head -n 1 | sed 's/^[^0-9]*//' | cut -c1-40
}

# Versión mayor de Java (21 de "21.0.5", 8 de "1.8.0_x"); vacío si no hay JDK real.
java_bin() {
  local j
  if tiene java && java -version >/dev/null 2>&1; then command -v java; return; fi
  if [ -x /usr/libexec/java_home ]; then
    j="$(/usr/libexec/java_home -v "$JAVA_MINIMO" 2>/dev/null)" && [ -x "$j/bin/java" ] && { echo "$j/bin/java"; return; }
  fi
  for j in /opt/homebrew/opt/openjdk@"$JAVA_MINIMO"/bin/java /opt/homebrew/opt/openjdk/bin/java; do
    [ -x "$j" ] && "$j" -version >/dev/null 2>&1 && { echo "$j"; return; }
  done
}
java_mayor() {
  local v
  v="$("$1" -version 2>&1 | sed -n 's/.*version "\([0-9]*\)\(\.\([0-9]*\)\)\{0,1\}.*/\1 \3/p' | head -n 1)"
  set -- $v
  if [ "${1:-}" = "1" ]; then echo "${2:-0}"; else echo "${1:-0}"; fi
}

ghidra_instalada() {
  local d="$1"
  [ -f "$d/Ghidra/application.properties" ] || return 1
  [ "$(sed -n 's/^application.version=//p' "$d/Ghidra/application.properties" | head -n 1)" = "$GHIDRA_VERSION" ]
}

revisar() {
  local c j mayor sdl dec archs
  echo "macky-core: revisión de herramientas (externas en $EXT)"

  for c in $OBL_XCODE; do
    if tiene "$c"; then fila "$c" ok "$(version_de "$c" --version)"
    else fila "$c" FALTA "xcode-select --install"; FALTA_OBL=1; fi
  done
  for c in $OBL_BREW; do
    if [ "$c" = "sdl2" ]; then
      if tiene pkg-config && pkg-config --exists sdl2 2>/dev/null; then fila sdl2 ok "$(pkg-config --modversion sdl2)"
      else fila sdl2 FALTA "brew install sdl2"; FALTA_OBL=1; BREW_FALTA="$BREW_FALTA sdl2"; fi
    elif tiene "$c"; then fila "$c" ok "$(version_de "$c" --version)"
    else fila "$c" FALTA "brew install $c"; FALTA_OBL=1; BREW_FALTA="$BREW_FALTA $c"; fi
  done

  j="$(java_bin)"
  if [ -n "$j" ]; then
    mayor="$(java_mayor "$j")"
    if [ "$mayor" -ge "$JAVA_MINIMO" ] 2>/dev/null; then fila java ok "$mayor ($j)"
    else fila java FALTA "es $mayor, se pide >= $JAVA_MINIMO"; FALTA_OBL=1; BREW_FALTA="$BREW_FALTA openjdk@$JAVA_MINIMO"; fi
  else
    fila java FALTA "brew install openjdk@$JAVA_MINIMO"; FALTA_OBL=1; BREW_FALTA="$BREW_FALTA openjdk@$JAVA_MINIMO"
  fi

  if ghidra_instalada "$GHIDRA_DIR"; then
    fila ghidra ok "$GHIDRA_VERSION ($GHIDRA_DIR)"
    dec="$GHIDRA_DIR/Ghidra/Features/Decompiler/os/mac_arm_64/decompile"
    if [ -f "$dec" ]; then
      archs="$(lipo -archs "$dec" 2>/dev/null)"
      if printf '%s\n' "$archs" | tr ' ' '\n' | grep -qx arm64; then fila decompilador ok "arm64"
      else
        fila decompilador AVISO "no es arm64 (${archs:-ilegible}); corre tools/ghidra/build_decompiler.sh"
        OTROS_PASOS="$OTROS_PASOS
  tools/ghidra/build_decompiler.sh \"$GHIDRA_DIR\""
      fi
    else
      fila decompilador AVISO "no existe $dec"
    fi
  else
    fila ghidra FALTA "tools/preparar.sh --instalar"; FALTA_OBL=1
    OTROS_PASOS="$OTROS_PASOS
  tools/preparar.sh --instalar   (o --instalar --ghidra-desde <carpeta con Ghidra $GHIDRA_VERSION>)"
  fi

  for c in $OPC_BREW; do
    if tiene "$c"; then fila "$c" ok "opcional"
    else fila "$c" opcional "brew install $c"; fi
  done

  if [ -n "$BREW_FALTA" ]; then
    echo
    echo "Comando de brew que falta (no se ejecuta solo):"
    echo "  brew install${BREW_FALTA}"
  fi
  if [ -n "$OTROS_PASOS" ]; then
    echo
    echo "Pasos pendientes:$OTROS_PASOS"
  fi
  echo
  if [ "$FALTA_OBL" -ne 0 ]; then echo "Resultado: falta algo obligatorio."; return 1; fi
  echo "Resultado: todo lo obligatorio está."
}

# ---------------------------------------------------------------------------------------------
# Instalación de Ghidra
# ---------------------------------------------------------------------------------------------
TMP=""
limpiar() { [ -n "$TMP" ] && rm -rf "$TMP"; }

sha256_de() { shasum -a 256 "$1" | awk '{print $1}'; }

instalar_ghidra() {
  local origen zip real
  if ghidra_instalada "$GHIDRA_DIR"; then
    echo "Ghidra $GHIDRA_VERSION ya está en $GHIDRA_DIR; no se toca nada."
    ln -sfn "ghidra-$GHIDRA_VERSION" "$EXT/ghidra"
    return 0
  fi
  if [ -e "$GHIDRA_DIR" ]; then
    echo "error: $GHIDRA_DIR existe pero no es Ghidra $GHIDRA_VERSION; bórralo a mano si es basura." >&2
    return 1
  fi

  mkdir -p "$EXT" || return 1
  TMP="$(mktemp -d "$EXT/.tmp.XXXXXX")" || return 1
  trap limpiar EXIT

  if [ -n "$GHIDRA_DESDE" ]; then
    origen="$GHIDRA_DESDE"
    ghidra_instalada "$origen" || {
      echo "error: $origen no es una instalación de Ghidra $GHIDRA_VERSION (revisa Ghidra/application.properties)." >&2
      return 1
    }
    echo "Copiando Ghidra $GHIDRA_VERSION desde $origen ..."
    cp -R "$origen" "$TMP/ghidra" || return 1
    real="$TMP/ghidra"
  else
    zip="$TMP/ghidra.zip"
    echo "Bajando Ghidra $GHIDRA_VERSION de $GHIDRA_URL ..."
    curl -fL --retry 2 -o "$zip" "$GHIDRA_URL" || { echo "error: la descarga falló." >&2; return 1; }
    local got
    got="$(sha256_de "$zip")"
    if [ "$got" != "$GHIDRA_SHA256" ]; then
      echo "error: SHA-256 no coincide; no se descomprime nada." >&2
      echo "  esperado: $GHIDRA_SHA256" >&2
      echo "  obtenido: $got" >&2
      return 1
    fi
    echo "SHA-256 verificado. Descomprimiendo ..."
    mkdir "$TMP/x" && unzip -q "$zip" -d "$TMP/x" || { echo "error: no se pudo descomprimir." >&2; return 1; }
    real="$(find "$TMP/x" -maxdepth 1 -mindepth 1 -type d | head -n 1)"
    [ -n "$real" ] || { echo "error: el zip no trae carpeta." >&2; return 1; }
    ghidra_instalada "$real" || { echo "error: el zip no es Ghidra $GHIDRA_VERSION." >&2; return 1; }
  fi

  mv "$real" "$GHIDRA_DIR" || return 1       # atómico: mismo volumen que $TMP
  ln -sfn "ghidra-$GHIDRA_VERSION" "$EXT/ghidra"
  echo "Ghidra $GHIDRA_VERSION instalada en $GHIDRA_DIR (enlace $EXT/ghidra)."
}

if [ "$MODO" = "revisar" ]; then
  revisar
  exit $?
fi

instalar_ghidra || exit 1
CONSTRUIR="$AQUI/ghidra/build_decompiler.sh"
if [ -f "$CONSTRUIR" ]; then
  echo "Construyendo el decompilador nativo (arm64) ..."
  bash "$CONSTRUIR" "$GHIDRA_DIR" || { echo "error: build_decompiler.sh falló." >&2; exit 1; }
else
  echo "(tools/ghidra/build_decompiler.sh aún no existe; se omite la construcción del decompilador.)"
fi
echo
revisar
exit $?
