#!/bin/bash
# Importacion diaria de la caché compartida de los amigos + publicacion de la semilla firmada.
# El MISMO script corre hoy con launchd en la Mac (modo local) y manana como GitHub Action (modo pr).
#
#   tools/importar_cache_diaria.sh --juego <ruta del repo del juego>      # importar (+ publicar si salio bien)
#   tools/importar_cache_diaria.sh --juego <repo> publicar                # solo publicar la semilla de <repo>/data/
#
# Modo local (MACKY_MODO=local, por defecto) - NUNCA hace push:
#   1. worktrees nuevos (juego + macky-core) en una rama cache-import-<fecha> a partir de main
#   2. importar_datos_amigos --desde-r2 --apply (con un estado temporal)
#   3. compila y corre ctest en ese worktree
#   4. solo si todo pasa: commit, fast-forward de main (local), guarda el estado, borra del bucket
#      lo importado, publica la semilla firmada y limpia los worktrees
#   Si algo falla: deja la rama y los worktrees, escribe el log y NO toca main ni el bucket.
# Modo pr (MACKY_MODO=pr, dentro de un checkout de CI): importa, corre ctest, crea la rama, hace push de
#   ESA rama y abre un PR con `gh` (lo que se fusiona a mano); nunca empuja a main. Ver
#   infra/cache-worker/github-actions-import.yml.example.
#
# Credenciales de R2 (API S3), nunca en el repo: variables R2_ACCOUNT_ID, R2_ACCESS_KEY_ID,
# R2_SECRET_ACCESS_KEY, o (launchd) en el llavero: items macky-r2-account-id, macky-r2-access-key-id,
# macky-r2-secret-access-key. Clave de firma: MACKY_SEED_KEY_FILE o ~/Library/Application Support/MackyGames/keys/semilla.key
# (en CI: MACKY_SEED_KEY con el contenido; se escribe a un archivo temporal).
# Publicacion (MACKY_PUBLICAR): r2 (por defecto: wrangler r2 object put a seeds/) | release (gh release, CI) | no.
set -euo pipefail

CORE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(dirname "$CORE_DIR")"
MODO="${MACKY_MODO:-local}"
PUBLICAR="${MACKY_PUBLICAR:-r2}"
BUCKET="${MACKY_BUCKET:-macky-cache}"
LOG_DIR="${MACKY_LOG_DIR:-$HOME/Library/Logs/MackyGames}"
STATE="${MACKY_IMPORT_ESTADO:-$HOME/Library/Application Support/MackyGames/importar_datos_amigos/r2_importados.txt}"
GAME_REPO=""
CMD="importar"

while [ $# -gt 0 ]; do
  case "$1" in
    --juego) GAME_REPO="$(cd "$2" && pwd)"; shift 2 ;;
    publicar) CMD="publicar"; shift ;;
    *) echo "argumento desconocido: $1" >&2; exit 2 ;;
  esac
done
[ -n "$GAME_REPO" ] || { echo "falta --juego <repo del juego>" >&2; exit 2; }
GAME="$(basename "$GAME_REPO")"
STAMP="$(date +%Y%m%d-%H%M)"
mkdir -p "$LOG_DIR"
LOG="$LOG_DIR/cache-import-$GAME-$STAMP.log"
exec > >(tee -a "$LOG") 2>&1
echo "== $(date) modo=$MODO juego=$GAME cmd=$CMD"

load_r2_env() {
  for pair in "R2_ACCOUNT_ID:macky-r2-account-id" "R2_ACCESS_KEY_ID:macky-r2-access-key-id" "R2_SECRET_ACCESS_KEY:macky-r2-secret-access-key"; do
    var="${pair%%:*}"; item="${pair##*:}"
    if [ -z "${!var:-}" ]; then
      val="$(security find-generic-password -s "$item" -w 2>/dev/null || true)"
      [ -n "$val" ] && export "$var=$val"
    fi
  done
  : "${R2_ACCOUNT_ID:?falta R2_ACCOUNT_ID (variable o llavero macky-r2-account-id)}"
  : "${R2_ACCESS_KEY_ID:?falta R2_ACCESS_KEY_ID}"
  : "${R2_SECRET_ACCESS_KEY:?falta R2_SECRET_ACCESS_KEY}"
}

key_file() {
  if [ -n "${MACKY_SEED_KEY:-}" ]; then
    KF="$(mktemp)"; chmod 600 "$KF"; printf '%s\n' "$MACKY_SEED_KEY" > "$KF"; trap 'rm -f "$KF"' EXIT
    echo "$KF"
  else
    echo "${MACKY_SEED_KEY_FILE:-$HOME/Library/Application Support/MackyGames/keys/semilla.key}"
  fi
}

# publicar <repo con data/> <macky_semilla>
publicar() {
  local repo="$1" semilla="$2" out sha kf
  out="$(mktemp -d)"
  kf="$(key_file)"
  while read -r sha _; do
    case "$sha" in \#*|"") continue ;; esac
    "$semilla" publicar --juego "$repo" --sha256 "$sha" --out "$out/$sha" --clave "$kf"
    case "$PUBLICAR" in
      r2)
        for f in "$out/$sha"/*; do
          npx wrangler r2 object put "$BUCKET/seeds/$GAME/$sha/$(basename "$f")" --file "$f" --remote
        done ;;
      release)
        # GitHub Releases: nombres planos en .../releases/latest/download/<archivo>
        gh release create "semilla-$(date +%Y%m%d%H%M)" "$out/$sha"/* --title "Semilla $(date +%F)" --notes "Semilla firmada de rendimiento" --latest ;;
      no) echo "MACKY_PUBLICAR=no: paquete en $out/$sha" ;;
    esac
  done < "$repo/data/exe_sha256.txt"
}

SEMILLA_BIN() { for c in "$1/build/macky_core/macky_semilla" "$1/build/macky_semilla"; do [ -x "$c" ] && { echo "$c"; return; }; done; return 1; }

if [ "$CMD" = "publicar" ]; then
  publicar "$GAME_REPO" "$(SEMILLA_BIN "$GAME_REPO" || SEMILLA_BIN "$CORE_DIR")"
  exit 0
fi

load_r2_env
BRANCH="cache-import-$STAMP"
LOCK="$LOG_DIR/.cache-import-$GAME.lock"
mkdir "$LOCK" 2>/dev/null || { echo "ya hay una importacion en curso ($LOCK)"; exit 0; }
trap 'rmdir "$LOCK" 2>/dev/null || true' EXIT

if [ "$MODO" = "local" ]; then
  [ "$(git -C "$GAME_REPO" rev-parse --abbrev-ref HEAD)" = "main" ] || { echo "$GAME no esta en main: no se importa hoy"; exit 0; }
  # Nunca sobre un main con cambios sin commit: no se pisa trabajo ajeno.
  [ -z "$(git -C "$GAME_REPO" status --porcelain --untracked-files=no)" ] || { echo "el repo $GAME tiene cambios sin commit: no se importa hoy"; exit 0; }
  WT_BASE="$ROOT/.worktrees/cache-import-$STAMP"
  mkdir -p "$WT_BASE"
  git -C "$GAME_REPO" worktree add -b "$BRANCH" "$WT_BASE/$GAME" main
  git -C "$CORE_DIR" worktree add -b "$BRANCH" "$WT_BASE/macky-core" main
  WT_GAME="$WT_BASE/$GAME"; WT_CORE="$WT_BASE/macky-core"
  [ -f "$GAME_REPO/resources/AppIcon.icns" ] && cp -n "$GAME_REPO/resources/AppIcon.icns" "$WT_GAME/resources/AppIcon.icns" 2>/dev/null || true
else
  WT_GAME="$GAME_REPO"; WT_CORE="$CORE_DIR"
  git -C "$WT_GAME" checkout -b "$BRANCH"
fi

# 1) construir lo que hace falta (macky_pso_seed, macky_semilla, tests) en el worktree
cmake -S "$WT_GAME" -B "$WT_GAME/build" -G Ninja -DMACKY_BUILD_TOOLS=ON -DMACKY_BUILD_TESTS=ON >/dev/null
cmake --build "$WT_GAME/build" -j 8
SEED_TOOL="$WT_GAME/build/macky_core/macky_pso_seed"

# 2) importar con un estado temporal: el real solo avanza si todo sale bien
TMP_STATE="$(mktemp)"; [ -f "$STATE" ] && cp "$STATE" "$TMP_STATE"
"$WT_CORE/tools/importar_datos_amigos" --desde-r2 --juego "$WT_GAME" --data-dir "$WT_GAME/data" \
  --pso-seed "$SEED_TOOL" --estado "$TMP_STATE" --apply || echo "(el importador reporto rechazos: se revisan en el log)"

if [ -z "$(git -C "$WT_GAME" status --porcelain data)" ]; then
  echo "nada nuevo que fusionar"
  cp "$TMP_STATE" "$STATE" 2>/dev/null || { mkdir -p "$(dirname "$STATE")"; cp "$TMP_STATE" "$STATE"; }
  [ "$MODO" = "local" ] && { git -C "$GAME_REPO" worktree remove --force "$WT_GAME"; git -C "$CORE_DIR" worktree remove --force "$WT_CORE"; git -C "$GAME_REPO" branch -D "$BRANCH"; git -C "$CORE_DIR" branch -D "$BRANCH"; rmdir "$WT_BASE" 2>/dev/null || true; }
  exit 0
fi

# 3) pruebas
ctest --test-dir "$WT_GAME/build" --output-on-failure

# 4) commit en la rama
git -C "$WT_GAME" add data
git -C "$WT_GAME" -c user.name="macky-cache" -c user.email="cache@macky.invalid" commit -m "data: caché compartida de amigos $STAMP (pipelines y cobertura nuevos)

Importado de R2 con importar_datos_amigos --desde-r2; ctest en verde."

if [ "$MODO" = "pr" ]; then
  git -C "$WT_GAME" push origin "$BRANCH"
  gh pr create --title "data: cache compartida $STAMP" --body "Pipelines y cobertura nuevos importados del bucket de la caché compartida. ctest en verde." --base main --head "$BRANCH"
  mkdir -p "$(dirname "$STATE")"; cp "$TMP_STATE" "$STATE" 2>/dev/null || true
  exit 0
fi

# Modo local: fast-forward de main y solo despues el estado, el borrado en R2 y la publicacion.
git -C "$GAME_REPO" merge --ff-only "$BRANCH"
mkdir -p "$(dirname "$STATE")"; cp "$TMP_STATE" "$STATE"
"$WT_CORE/tools/importar_datos_amigos" --desde-r2 --borrar-pendientes --juego "$WT_GAME" --data-dir "$WT_GAME/data" --pso-seed "$SEED_TOOL" --estado "$STATE"
if [ "$PUBLICAR" != "no" ]; then
  publicar "$GAME_REPO" "$WT_GAME/build/macky_core/macky_semilla" || echo "AVISO: la publicacion fallo; main ya tiene los datos, repite con: $0 --juego $GAME_REPO publicar"
fi
git -C "$GAME_REPO" worktree remove --force "$WT_GAME"; git -C "$CORE_DIR" worktree remove --force "$WT_CORE"
git -C "$GAME_REPO" branch -d "$BRANCH"; git -C "$CORE_DIR" branch -D "$BRANCH"; rmdir "$WT_BASE" 2>/dev/null || true
echo "listo: main de $GAME avanzo a $(git -C "$GAME_REPO" rev-parse --short HEAD)"
