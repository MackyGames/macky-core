#!/usr/bin/env bash
# tools/prepare.sh: the only command to run after cloning macky-core.
#
#   tools/prepare.sh                  checks (the default; changes nothing)
#   tools/prepare.sh --check          same: ok/missing/version table and the missing brew commands
#   tools/prepare.sh --install        installs Ghidra (version and SHA-256 pinned in tools/externas.lock)
#   tools/prepare.sh --install --ghidra-from <dir>
#                                     copies an existing install of the SAME version instead of downloading it
#
# The external tools go to ${MACKY_EXTERNAS:-<main checkout>/.externas} (ignored by git). The main checkout
# is resolved with `git rev-parse --git-common-dir`, so every worktree shares the folder.
# Never runs brew: it only prints the commands. Exits with 1 if something required is missing.
#
# Variables for tests only: MACKY_LOCK (another externas.lock), MACKY_EXTERNAS.
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
ROOT="$(cd "$HERE/.." && pwd -P)"
LOCK="${MACKY_LOCK:-$HERE/externas.lock}"

MODE="check"
GHIDRA_FROM=""
while [ $# -gt 0 ]; do
  case "$1" in
    --check|--revisar) MODE="check" ;;        # --revisar: old Spanish alias
    --install|--instalar) MODE="install" ;;   # --instalar: old Spanish alias
    --ghidra-from|--ghidra-desde)              # --ghidra-desde: old Spanish alias
      [ $# -ge 2 ] || { echo "error: --ghidra-from needs a folder" >&2; exit 2; }
      GHIDRA_FROM="$2"; shift ;;
    -h|--help) sed -n '2,15p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "error: unknown argument: $1 (use --check or --install)" >&2; exit 2 ;;
  esac
  shift
done

if [ -n "$GHIDRA_FROM" ] && [ "$MODE" != "install" ]; then
  echo "error: --ghidra-from only works with --install" >&2; exit 2
fi
[ -f "$LOCK" ] || { echo "error: $LOCK does not exist" >&2; exit 2; }

# Reads a key from the lock without executing it.
lock() { sed -n "s/^$1=//p" "$LOCK" | head -n 1; }

GHIDRA_VERSION="$(lock ghidra_version)"
GHIDRA_URL="$(lock ghidra_url)"
GHIDRA_SHA256="$(lock ghidra_sha256)"
JAVA_MIN="$(lock java_minimo)"
REQ_XCODE="$(lock obligatorias_xcode)"
REQ_BREW="$(lock obligatorias_brew)"
OPT_BREW="$(lock opcionales_brew)"
for v in GHIDRA_VERSION GHIDRA_URL GHIDRA_SHA256 JAVA_MIN; do
  [ -n "${!v}" ] || { echo "error: ${v} missing in $LOCK" >&2; exit 2; }
done

# Main checkout: the parent of git's common directory (the same for every worktree).
main_checkout() {
  local gcd
  gcd="$(git -C "$ROOT" rev-parse --git-common-dir 2>/dev/null)" || { echo "$ROOT"; return; }
  case "$gcd" in /*) ;; *) gcd="$ROOT/$gcd" ;; esac
  gcd="$(cd "$gcd" 2>/dev/null && pwd -P)" || { echo "$ROOT"; return; }
  dirname "$gcd"
}
EXT="${MACKY_EXTERNAS:-$(main_checkout)/.externas}"
GHIDRA_DIR="$EXT/ghidra-$GHIDRA_VERSION"

# ---------------------------------------------------------------------------------------------
# Check
# ---------------------------------------------------------------------------------------------
MISSING_REQ=0
BREW_MISSING=""
OTHER_STEPS=""

row() { printf '  %-12s %-8s %s\n' "$1" "$2" "$3"; }

has() { command -v "$1" >/dev/null 2>&1; }

version_of() {  # first line that looks like a version
  "$@" 2>&1 | head -n 1 | sed 's/^[^0-9]*//' | cut -c1-40
}

# Java major version (21 from "21.0.5", 8 from "1.8.0_x"); empty if there is no real JDK.
java_bin() {
  local j
  if has java && java -version >/dev/null 2>&1; then command -v java; return; fi
  if [ -x /usr/libexec/java_home ]; then
    j="$(/usr/libexec/java_home -v "$JAVA_MIN" 2>/dev/null)" && [ -x "$j/bin/java" ] && { echo "$j/bin/java"; return; }
  fi
  for j in /opt/homebrew/opt/openjdk@"$JAVA_MIN"/bin/java /opt/homebrew/opt/openjdk/bin/java; do
    [ -x "$j" ] && "$j" -version >/dev/null 2>&1 && { echo "$j"; return; }
  done
}
java_major() {
  local v
  v="$("$1" -version 2>&1 | sed -n 's/.*version "\([0-9]*\)\(\.\([0-9]*\)\)\{0,1\}.*/\1 \3/p' | head -n 1)"
  set -- $v
  if [ "${1:-}" = "1" ]; then echo "${2:-0}"; else echo "${1:-0}"; fi
}

ghidra_installed() {
  local d="$1"
  [ -f "$d/Ghidra/application.properties" ] || return 1
  [ "$(sed -n 's/^application.version=//p' "$d/Ghidra/application.properties" | head -n 1)" = "$GHIDRA_VERSION" ]
}

check() {
  local c j major dec archs
  echo "macky-core: tool check (external tools in $EXT)"

  for c in $REQ_XCODE; do
    if has "$c"; then row "$c" ok "$(version_of "$c" --version)"
    else row "$c" MISSING "xcode-select --install"; MISSING_REQ=1; fi
  done
  for c in $REQ_BREW; do
    if [ "$c" = "sdl2" ]; then
      if has pkg-config && pkg-config --exists sdl2 2>/dev/null; then row sdl2 ok "$(pkg-config --modversion sdl2)"
      else row sdl2 MISSING "brew install sdl2"; MISSING_REQ=1; BREW_MISSING="$BREW_MISSING sdl2"; fi
    elif has "$c"; then row "$c" ok "$(version_of "$c" --version)"
    else row "$c" MISSING "brew install $c"; MISSING_REQ=1; BREW_MISSING="$BREW_MISSING $c"; fi
  done

  j="$(java_bin)"
  if [ -n "$j" ]; then
    major="$(java_major "$j")"
    if [ "$major" -ge "$JAVA_MIN" ] 2>/dev/null; then row java ok "$major ($j)"
    else row java MISSING "it is $major, >= $JAVA_MIN required"; MISSING_REQ=1; BREW_MISSING="$BREW_MISSING openjdk@$JAVA_MIN"; fi
  else
    row java MISSING "brew install openjdk@$JAVA_MIN"; MISSING_REQ=1; BREW_MISSING="$BREW_MISSING openjdk@$JAVA_MIN"
  fi

  if ghidra_installed "$GHIDRA_DIR"; then
    row ghidra ok "$GHIDRA_VERSION ($GHIDRA_DIR)"
    dec="$GHIDRA_DIR/Ghidra/Features/Decompiler/os/mac_arm_64/decompile"
    if [ -f "$dec" ]; then
      archs="$(lipo -archs "$dec" 2>/dev/null)"
      if printf '%s\n' "$archs" | tr ' ' '\n' | grep -qx arm64; then row decompiler ok "arm64"
      else
        row decompiler WARNING "not arm64 (${archs:-unreadable}); run tools/ghidra/build_decompiler.sh"
        OTHER_STEPS="$OTHER_STEPS
  tools/ghidra/build_decompiler.sh \"$GHIDRA_DIR\""
      fi
    else
      row decompiler WARNING "$dec does not exist"
    fi
  else
    row ghidra MISSING "tools/prepare.sh --install"; MISSING_REQ=1
    OTHER_STEPS="$OTHER_STEPS
  tools/prepare.sh --install   (or --install --ghidra-from <folder with Ghidra $GHIDRA_VERSION>)"
  fi

  for c in $OPT_BREW; do
    if has "$c"; then row "$c" ok "optional"
    else row "$c" optional "brew install $c"; fi
  done

  if [ -n "$BREW_MISSING" ]; then
    echo
    echo "Missing brew command (not run automatically):"
    echo "  brew install${BREW_MISSING}"
  fi
  if [ -n "$OTHER_STEPS" ]; then
    echo
    echo "Pending steps:$OTHER_STEPS"
  fi
  echo
  if [ "$MISSING_REQ" -ne 0 ]; then echo "Result: something required is missing."; return 1; fi
  echo "Result: everything required is there."
}

# ---------------------------------------------------------------------------------------------
# Ghidra install
# ---------------------------------------------------------------------------------------------
TMP=""
cleanup() { [ -n "$TMP" ] && rm -rf "$TMP"; }

sha256_of() { shasum -a 256 "$1" | awk '{print $1}'; }

install_ghidra() {
  local src zip real
  if ghidra_installed "$GHIDRA_DIR"; then
    echo "Ghidra $GHIDRA_VERSION is already in $GHIDRA_DIR; nothing touched."
    ln -sfn "ghidra-$GHIDRA_VERSION" "$EXT/ghidra"
    return 0
  fi
  if [ -e "$GHIDRA_DIR" ]; then
    echo "error: $GHIDRA_DIR exists but is not Ghidra $GHIDRA_VERSION; delete it by hand if it is junk." >&2
    return 1
  fi

  mkdir -p "$EXT" || return 1
  TMP="$(mktemp -d "$EXT/.tmp.XXXXXX")" || return 1
  trap cleanup EXIT

  if [ -n "$GHIDRA_FROM" ]; then
    src="$GHIDRA_FROM"
    ghidra_installed "$src" || {
      echo "error: $src is not an install of Ghidra $GHIDRA_VERSION (check Ghidra/application.properties)." >&2
      return 1
    }
    echo "Copying Ghidra $GHIDRA_VERSION from $src ..."
    cp -R "$src" "$TMP/ghidra" || return 1
    real="$TMP/ghidra"
  else
    zip="$TMP/ghidra.zip"
    echo "Downloading Ghidra $GHIDRA_VERSION from $GHIDRA_URL ..."
    curl -fL --retry 2 -o "$zip" "$GHIDRA_URL" || { echo "error: the download failed." >&2; return 1; }
    local got
    got="$(sha256_of "$zip")"
    if [ "$got" != "$GHIDRA_SHA256" ]; then
      echo "error: SHA-256 mismatch; nothing is unpacked." >&2
      echo "  expected: $GHIDRA_SHA256" >&2
      echo "  got:      $got" >&2
      return 1
    fi
    echo "SHA-256 verified. Unpacking ..."
    mkdir "$TMP/x" && unzip -q "$zip" -d "$TMP/x" || { echo "error: could not unpack." >&2; return 1; }
    real="$(find "$TMP/x" -maxdepth 1 -mindepth 1 -type d | head -n 1)"
    [ -n "$real" ] || { echo "error: the zip has no folder." >&2; return 1; }
    ghidra_installed "$real" || { echo "error: the zip is not Ghidra $GHIDRA_VERSION." >&2; return 1; }
  fi

  mv "$real" "$GHIDRA_DIR" || return 1       # atomic: same volume as $TMP
  ln -sfn "ghidra-$GHIDRA_VERSION" "$EXT/ghidra"
  echo "Ghidra $GHIDRA_VERSION installed in $GHIDRA_DIR (link $EXT/ghidra)."
}

if [ "$MODE" = "check" ]; then
  check
  exit $?
fi

install_ghidra || exit 1
BUILD="$HERE/ghidra/build_decompiler.sh"
if [ -f "$BUILD" ]; then
  echo "Building the native decompiler (arm64) ..."
  bash "$BUILD" "$GHIDRA_DIR" || { echo "error: build_decompiler.sh failed." >&2; exit 1; }
else
  echo "(tools/ghidra/build_decompiler.sh does not exist yet; skipping the decompiler build.)"
fi
echo
check
exit $?
