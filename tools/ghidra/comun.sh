# Funciones compartidas de tools/ghidra. Se carga con `source`; no se ejecuta.
# Ghidra se busca así: GHIDRA_HOME > $MACKY_EXTERNAS/ghidra > <checkout principal>/.externas/ghidra.

AQUI=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
SCRIPTS="$AQUI/scripts"

error() { echo "${0##*/}: $*" >&2; exit 1; }
# Con set -u, `--opcion` sin valor daría un error ilegible.
valor() { [ "$#" -ge 2 ] || error "$1 necesita un valor"; }

buscar_ghidra() {
  local base comun d
  if [ -n "${GHIDRA_HOME:-}" ]; then
    base=$GHIDRA_HOME
  elif [ -n "${MACKY_EXTERNAS:-}" ]; then
    base=$MACKY_EXTERNAS/ghidra
  else
    # git-common-dir apunta al .git del checkout principal aunque estemos en un worktree.
    comun=$(git -C "$AQUI" rev-parse --path-format=absolute --git-common-dir 2>/dev/null) \
      || error "no estoy en un checkout de git: define GHIDRA_HOME o MACKY_EXTERNAS"
    base=$(dirname "$comun")/.externas/ghidra
  fi
  # La carpeta puede ser el Ghidra mismo o contener un ghidra_X.Y_PUBLIC.
  for d in "$base" "$base"/ghidra_*; do
    if [ -x "$d/support/analyzeHeadless" ]; then GHIDRA=$(cd "$d" && pwd); return 0; fi
  done
  error "no hay Ghidra en $base. Corre tools/preparar.sh o define GHIDRA_HOME"
}

preparar_java() {
  if [ -z "${JAVA_HOME:-}" ]; then
    if [ -x /opt/homebrew/opt/openjdk/bin/java ]; then JAVA_HOME=/opt/homebrew/opt/openjdk
    else JAVA_HOME=$(/usr/libexec/java_home 2>/dev/null) || error "no hay Java: brew install openjdk"; fi
  fi
  export JAVA_HOME
  # Desde Ghidra 12 analyzeHeadless ignora MAXMEM; la variable que lee es esta (por defecto 2G).
  export GHIDRA_HEADLESS_MAXMEM=${GHIDRA_HEADLESS_MAXMEM:-${MAXMEM:-8G}}
}

# preparar_re <dir> [crear]: deja RE absoluto y garantiza que git nunca vea lo que va adentro.
preparar_re() {
  [ -n "${1:-}" ] || error "falta --re <juego>/re"
  if [ ! -d "$1" ]; then
    [ "${2:-}" = crear ] || error "no existe $1"
    mkdir -p "$1"
  fi
  RE=$(cd "$1" && pwd)
  case "$RE/" in
    */.*/*) error "Ghidra no abre proyectos bajo una carpeta que empieza con punto: $RE" ;;
  esac
  if ! grep -qx '\*' "$RE/.gitignore" 2>/dev/null; then
    # Salto antes del asterisco por si el archivo no terminaba en nueva línea.
    if [ -s "$RE/.gitignore" ]; then printf '\n*\n' >> "$RE/.gitignore"; else printf '*\n' > "$RE/.gitignore"; fi
  fi
}

# nombre_proyecto <dir>: nombre del único .gpr que hay adentro.
nombre_proyecto() {
  local g n=0 r=""
  for g in "$1"/*.gpr; do [ -e "$g" ] && { n=$((n + 1)); r=${g##*/}; }; done
  [ $n -eq 1 ] || error "esperaba un solo .gpr en $1 y hay $n"
  echo "${r%.gpr}"
}

# clonar <origen> <destino>: copia APFS instantánea, sin los archivos de bloqueo.
clonar() {
  cp -cR "$1" "$2" 2>/dev/null || { rm -rf "$2"; cp -R "$1" "$2"; }
  find "$2" -maxdepth 1 \( -name '*.lock' -o -name '*.lock~' \) -delete
}

# bloqueado <dir>: cierto si una sesión de Ghidra tiene abierto el proyecto.
bloqueado() {
  local l
  for l in "$1"/*.lock; do [ -e "$l" ] && return 0; done
  return 1
}

# headless <log> <args de analyzeHeadless...>: Ghidra devuelve 0 aunque el script falle, así que
# se revisa el log.
headless() {
  local log=$1 rc=0; shift
  "$GHIDRA/support/analyzeHeadless" "$@" > "$log" 2>&1 || rc=$?
  if [ $rc -ne 0 ] || grep -qE 'REPORT SCRIPT ERROR|ERROR Abort|LockException|Unable to lock project|REPORT: (Import|Analysis) failed|Script not found|No import opinions' "$log"; then
    grep -E 'ERROR|Exception' "$log" | head -5 | cut -c1-300 >&2 || true
    echo "log completo: $log" >&2
    return 1
  fi
}

# salida_script <log> <Script.java>: solo lo que imprimió el script.
salida_script() {
  sed -n "s/^INFO  $2> //p" "$1" | sed 's/ (GhidraScript) *$//'
}
