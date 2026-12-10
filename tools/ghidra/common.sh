# Functions shared by tools/ghidra. Loaded with `source`; never executed.
# Ghidra is looked up like this: GHIDRA_HOME > $MACKY_EXTERNAS/ghidra > <main checkout>/.externas/ghidra.

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
SCRIPTS="$HERE/scripts"

error() { echo "${0##*/}: $*" >&2; exit 1; }
# With set -u, an `--option` without a value would give an unreadable error.
need_value() { [ "$#" -ge 2 ] || error "$1 needs a value"; }

find_ghidra() {
  local base common d
  if [ -n "${GHIDRA_HOME:-}" ]; then
    base=$GHIDRA_HOME
  elif [ -n "${MACKY_EXTERNAS:-}" ]; then
    base=$MACKY_EXTERNAS/ghidra
  else
    # git-common-dir points at the main checkout's .git even inside a worktree.
    common=$(git -C "$HERE" rev-parse --path-format=absolute --git-common-dir 2>/dev/null) \
      || error "not in a git checkout: set GHIDRA_HOME or MACKY_EXTERNAS"
    base=$(dirname "$common")/.externas/ghidra
  fi
  # The folder can be Ghidra itself or contain a ghidra_X.Y_PUBLIC.
  for d in "$base" "$base"/ghidra_*; do
    if [ -x "$d/support/analyzeHeadless" ]; then GHIDRA=$(cd "$d" && pwd); return 0; fi
  done
  error "no Ghidra in $base. Run tools/prepare.sh or set GHIDRA_HOME"
}

prepare_java() {
  if [ -z "${JAVA_HOME:-}" ]; then
    if [ -x /opt/homebrew/opt/openjdk/bin/java ]; then JAVA_HOME=/opt/homebrew/opt/openjdk
    else JAVA_HOME=$(/usr/libexec/java_home 2>/dev/null) || error "no Java: brew install openjdk"; fi
  fi
  export JAVA_HOME
  # Since Ghidra 12 analyzeHeadless ignores MAXMEM; this is the variable it reads (2G by default).
  export GHIDRA_HEADLESS_MAXMEM=${GHIDRA_HEADLESS_MAXMEM:-${MAXMEM:-8G}}
}

# prepare_re <dir> [create]: makes RE absolute and makes sure git never sees what goes inside.
prepare_re() {
  [ -n "${1:-}" ] || error "missing --re <game>/re"
  if [ ! -d "$1" ]; then
    [ "${2:-}" = create ] || error "$1 does not exist"
    mkdir -p "$1"
  fi
  RE=$(cd "$1" && pwd)
  case "$RE/" in
    */.*/*) error "Ghidra does not open projects under a folder that starts with a dot: $RE" ;;
  esac
  if ! grep -qx '\*' "$RE/.gitignore" 2>/dev/null; then
    # Newline before the asterisk in case the file did not end with one.
    if [ -s "$RE/.gitignore" ]; then printf '\n*\n' >> "$RE/.gitignore"; else printf '*\n' > "$RE/.gitignore"; fi
  fi
}

# project_name <dir>: name of the only .gpr inside.
project_name() {
  local g n=0 r=""
  for g in "$1"/*.gpr; do [ -e "$g" ] && { n=$((n + 1)); r=${g##*/}; }; done
  [ $n -eq 1 ] || error "expected a single .gpr in $1 and there are $n"
  echo "${r%.gpr}"
}

# clone <source> <dest>: instant APFS copy, without the lock files.
clone() {
  cp -cR "$1" "$2" 2>/dev/null || { rm -rf "$2"; cp -R "$1" "$2"; }
  find "$2" -maxdepth 1 \( -name '*.lock' -o -name '*.lock~' \) -delete
}

# locked <dir>: true if a Ghidra session has the project open.
locked() {
  local l
  for l in "$1"/*.lock; do [ -e "$l" ] && return 0; done
  return 1
}

# headless <log> <analyzeHeadless args...>: Ghidra returns 0 even when the script fails, so the log
# is checked.
headless() {
  local log=$1 rc=0; shift
  "$GHIDRA/support/analyzeHeadless" "$@" > "$log" 2>&1 || rc=$?
  if [ $rc -ne 0 ] || grep -qE 'REPORT SCRIPT ERROR|ERROR Abort|LockException|Unable to lock project|REPORT: (Import|Analysis) failed|Script not found|No import opinions' "$log"; then
    grep -E 'ERROR|Exception' "$log" | head -5 | cut -c1-300 >&2 || true
    echo "full log: $log" >&2
    return 1
  fi
}

# script_output <log> <Script.java>: only what the script printed.
script_output() {
  sed -n "s/^INFO  $2> //p" "$1" | sed 's/ (GhidraScript) *$//'
}
