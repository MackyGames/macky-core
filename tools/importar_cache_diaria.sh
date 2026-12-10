#!/bin/bash
# Importacion diaria de la caché compartida de los amigos + publicacion de la semilla firmada.
# The SAME script runs with launchd on the Mac (local mode) and in macky-core's cache-import.yml (ci mode).
#
#   tools/importar_cache_diaria.sh --juego <ruta del repo del juego>      # importar (+ publicar si salio bien)
#   tools/importar_cache_diaria.sh --juego <repo> publicar                # solo publicar la semilla de <repo>/data/
#
# Nothing reaches main without a PR that Esteban asks to merge (org AGENTS.md, "Branches, commits and PRs").
# Local mode (MACKY_MODO=local, default):
#   1. fresh worktrees (game + macky-core) on a chore/cache-import-<date> branch from main
#   2. importar_datos_amigos --desde-r2 --apply (with a temporary state file)
#   3. build and run ctest in that worktree
#   4. only if everything passes: commit on the branch; if the game repo has a remote, push that branch
#      and open a PR with `gh`, otherwise leave the branch for a local merge. Saves the import state and
#      removes the worktrees (the branch stays). Never touches main.
#   5. after the PR is merged: --borrar-pendientes clears the bucket and `publicar` signs the seed
#      (commands in infra/cache-worker/README.md).
#   If anything fails: keeps the branch and worktrees, writes the log, touches neither main nor the bucket.
# CI mode (MACKY_MODO=ci, inside a checkout of the game on an ubuntu runner; .github/workflows/cache-import.yml):
#   no worktrees, no CMake and no ctest here (the game PR runs its own checks). Tools come from
#   MACKY_PSO_SEED / MACKY_SEMILLA (tools/ci/build_seed_tools.sh). Skips the day while an import PR of
#   the game is still open. Writes changed, coverage_changed, branch and pr to $GITHUB_OUTPUT; the
#   workflow waits for the PR checks, merges it, then runs --borrar-pendientes and `publicar`.
#
# Credenciales de R2 (API S3), nunca en el repo: variables R2_ACCOUNT_ID, R2_ACCESS_KEY_ID,
# R2_SECRET_ACCESS_KEY, o (launchd) en el llavero: items macky-r2-account-id, macky-r2-access-key-id,
# macky-r2-secret-access-key. Clave de firma: MACKY_SEED_KEY_FILE o ~/Library/Application Support/MackyGames/keys/semilla.key
# (en CI: MACKY_SEED_KEY con el contenido; se escribe a un archivo temporal).
# Publicacion (MACKY_PUBLICAR): r2 (por defecto: wrangler r2 object put a seeds/) | release (gh release, CI) | no.
# release: one release per exe in MACKY_RELEASE_REPO (owner/repo, default the game's origin) with the fixed
# tag seed-<sha12>, never marked latest; assets are replaced, version.json and its .sig uploaded last so a
# reader never sees a new signature next to old files.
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

# Sets KF to the signing key file. Runs in this shell (not in $(...)): a trap set inside a command
# substitution fires when that subshell ends and would delete the key before it is used.
KF=""
key_file() {
  if [ -n "${MACKY_SEED_KEY:-}" ]; then
    KF="$(mktemp)"; chmod 600 "$KF"; printf '%s\n' "$MACKY_SEED_KEY" > "$KF"; trap 'rm -f "$KF"' EXIT
  else
    KF="${MACKY_SEED_KEY_FILE:-$HOME/Library/Application Support/MackyGames/keys/semilla.key}"
  fi
}

# publish_release <repo> <sha> <dir with the package>
publish_release() {
  local repo="$1" sha="$2" dir="$3" slug tag edition exe
  slug="${MACKY_RELEASE_REPO:-$(git -C "$repo" remote get-url origin | sed -E 's#(git@github.com:|https://github.com/)##; s#\.git$##')}"
  tag="seed-${sha:0:12}"
  read -r edition exe < <(awk -v s="$sha" '{ sub(/#.*/, "") } tolower($1) == s { print ($2 == "" ? "-" : $2), ($3 == "" ? "-" : $3); exit }' "$repo/data/exe_sha256.txt")
  if ! gh release view "$tag" --repo "$slug" >/dev/null 2>&1; then
    gh release create "$tag" --repo "$slug" --title "Seed ${sha:0:12} (${edition:--} ${exe:--})" --latest=false \
      --notes "Signed performance seed for exe $sha (edition ${edition:--}, ${exe:--}). Metadata only: hashes, offsets and edges. Assets are replaced on every import; version.json and version.json.sig go last."
  fi
  local first=() last=()
  for f in "$dir"/*; do
    case "$(basename "$f")" in version.json|version.json.sig) last+=("$f") ;; *) first+=("$f") ;; esac
  done
  [ ${#first[@]} -eq 0 ] || gh release upload "$tag" --repo "$slug" --clobber "${first[@]}"
  [ ${#last[@]} -eq 0 ] || gh release upload "$tag" --repo "$slug" --clobber "${last[@]}"
  echo "seed published: $slug $tag"
}

# publicar <repo con data/> <macky_semilla>
publicar() {
  local repo="$1" semilla="$2" out sha kf
  out="$(mktemp -d)"
  key_file; kf="$KF"
  while read -r sha _; do
    case "$sha" in \#*|"") continue ;; esac
    "$semilla" publicar --juego "$repo" --sha256 "$sha" --out "$out/$sha" --clave "$kf"
    case "$PUBLICAR" in
      r2)
        for f in "$out/$sha"/*; do
          npx wrangler r2 object put "$BUCKET/seeds/$GAME/$sha/$(basename "$f")" --file "$f" --remote
        done ;;
      release) publish_release "$repo" "$sha" "$out/$sha" ;;
      no) echo "MACKY_PUBLICAR=no: paquete en $out/$sha" ;;
    esac
  done < "$repo/data/exe_sha256.txt"
}

SEMILLA_BIN() { [ -n "${MACKY_SEMILLA:-}" ] && { echo "$MACKY_SEMILLA"; return; }; for c in "$1/build/macky_core/macky_semilla" "$1/build/macky_semilla"; do [ -x "$c" ] && { echo "$c"; return; }; done; return 1; }

if [ "$CMD" = "publicar" ]; then
  publicar "$GAME_REPO" "$(SEMILLA_BIN "$GAME_REPO" || SEMILLA_BIN "$CORE_DIR")"
  exit 0
fi

load_r2_env
BRANCH="chore/cache-import-$STAMP"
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
  SLUG="$(git -C "$WT_GAME" remote get-url origin | sed -E 's#(git@github.com:|https://github.com/)##; s#\.git$##')"
  OPEN="$(gh pr list --repo "$SLUG" --state open --json headRefName --jq '[.[] | select(.headRefName | startswith("chore/cache-import-"))] | length')"
  if [ "$OPEN" != "0" ]; then
    echo "an import PR of $GAME is still open: nothing imported today"
    [ -n "${GITHUB_OUTPUT:-}" ] && echo "changed=false" >> "$GITHUB_OUTPUT"
    exit 0
  fi
  git -C "$WT_GAME" checkout -b "$BRANCH"
fi

# 1) tools: local mode builds the game (and its tests) in the worktree; ci mode gets them prebuilt
if [ "$MODO" = "ci" ]; then
  SEED_TOOL="${MACKY_PSO_SEED:?ci mode needs MACKY_PSO_SEED (tools/ci/build_seed_tools.sh)}"
else
  cmake -S "$WT_GAME" -B "$WT_GAME/build" -G Ninja -DMACKY_BUILD_TOOLS=ON -DMACKY_BUILD_TESTS=ON >/dev/null
  cmake --build "$WT_GAME/build" -j 8
  SEED_TOOL="$WT_GAME/build/macky_core/macky_pso_seed"
fi

# 2) importar con un estado temporal: el real solo avanza si todo sale bien
TMP_STATE="$(mktemp)"; [ -f "$STATE" ] && cp "$STATE" "$TMP_STATE"
"$WT_CORE/tools/importar_datos_amigos" --desde-r2 --juego "$WT_GAME" --data-dir "$WT_GAME/data" \
  --pso-seed "$SEED_TOOL" --estado "$TMP_STATE" --apply || echo "(el importador reporto rechazos: se revisan en el log)"

if [ -z "$(git -C "$WT_GAME" status --porcelain data)" ]; then
  echo "nada nuevo que fusionar"
  [ -n "${GITHUB_OUTPUT:-}" ] && echo "changed=false" >> "$GITHUB_OUTPUT"
  cp "$TMP_STATE" "$STATE" 2>/dev/null || { mkdir -p "$(dirname "$STATE")"; cp "$TMP_STATE" "$STATE"; }
  [ "$MODO" = "local" ] && { git -C "$GAME_REPO" worktree remove --force "$WT_GAME"; git -C "$CORE_DIR" worktree remove --force "$WT_CORE"; git -C "$GAME_REPO" branch -D "$BRANCH"; git -C "$CORE_DIR" branch -D "$BRANCH"; rmdir "$WT_BASE" 2>/dev/null || true; }
  exit 0
fi

COVERAGE_CHANGED=false
[ -z "$(git -C "$WT_GAME" status --porcelain data/coverage)" ] || COVERAGE_CHANGED=true

# 3) pruebas (ci mode: the checks of the game PR)
[ "$MODO" = "ci" ] || ctest --test-dir "$WT_GAME/build" --output-on-failure

# 4) commit en la rama
git -C "$WT_GAME" add data
git -C "$WT_GAME" -c user.name="${GIT_AUTHOR_NAME:-macky-cache}" -c user.email="${GIT_AUTHOR_EMAIL:-cache@macky.invalid}" \
  commit -m "chore: import shared cache $STAMP

New pipelines and coverage imported from R2 with
importar_datos_amigos --desde-r2; $([ "$MODO" = ci ] && echo "checks run on this PR" || echo "ctest green")."

# 5) publish the branch for review; main only moves when Esteban merges the PR
mkdir -p "$(dirname "$STATE")"; cp "$TMP_STATE" "$STATE" 2>/dev/null || true
if git -C "$WT_GAME" remote get-url origin >/dev/null 2>&1; then
  git -C "$WT_GAME" push origin "$BRANCH"
  if [ "$MODO" = "ci" ]; then
    BODY="New pipelines and coverage imported from the shared-cache bucket by macky-core's cache-import workflow (coverage changed: $COVERAGE_CHANGED). It merges this PR itself once its checks pass (Esteban's decision: the only auto-merge in the org), then clears the bucket and publishes the signed seed."
  else
    BODY="New pipelines and coverage imported from the shared-cache bucket. ctest green. After merging: \`importar_datos_amigos --desde-r2 --borrar-pendientes\` and \`importar_cache_diaria.sh --juego <repo> publicar\`."
  fi
  PR_URL="$(gh pr create --repo "$(git -C "$WT_GAME" remote get-url origin | sed -E 's#(git@github.com:|https://github.com/)##; s#\.git$##')" \
    --title "chore: import shared cache $STAMP" --body "$BODY" --base main --head "$BRANCH")"
  echo "done: PR opened for $BRANCH: $PR_URL"
  if [ -n "${GITHUB_OUTPUT:-}" ]; then
    { echo "changed=true"; echo "coverage_changed=$COVERAGE_CHANGED"; echo "branch=$BRANCH"; echo "pr=$PR_URL"; } >> "$GITHUB_OUTPUT"
  fi
else
  echo "done: $GAME has no remote; branch $BRANCH is ready for a local merge when Esteban asks for it"
fi
if [ "$MODO" = "local" ]; then
  git -C "$GAME_REPO" worktree remove --force "$WT_GAME"; git -C "$CORE_DIR" worktree remove --force "$WT_CORE"
  git -C "$CORE_DIR" branch -D "$BRANCH"; rmdir "$WT_BASE" 2>/dev/null || true
fi
