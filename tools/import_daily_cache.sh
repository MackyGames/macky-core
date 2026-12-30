#!/bin/bash
# Daily import of the friends' shared cache + publishing of the signed seed.
# The SAME script runs with launchd on the Mac (local mode) and in macky-core's cache-import.yml (ci mode).
#
#   tools/import_daily_cache.sh --game <path of the game repo>     # import (+ publish if it went well)
#   tools/import_daily_cache.sh --game <repo> publish              # only publish the seed of <repo>/data/
#   (the old --juego and publicar spellings still work as hidden aliases for one transition)
#
# Nothing reaches main without a PR that Esteban asks to merge (org AGENTS.md, "Branches, commits and PRs").
# Local mode (MACKY_MODO=local, default):
#   1. fresh worktrees (game + macky-core) on a chore/cache-import-<date> branch from main
#   2. import_friend_data --from-r2 --apply (with a temporary state file)
#   3. build and run ctest in that worktree
#   4. only if everything passes: commit on the branch; if the game repo has a remote, push that branch
#      and open a PR with `gh`, otherwise leave the branch for a local merge. Saves the import state and
#      removes the worktrees (the branch stays). Never touches main.
#   5. after the PR is merged: --delete-pending clears the bucket and `publish` signs the seed
#      (commands in infra/cache-worker/README.md).
#   If anything fails: keeps the branch and worktrees, writes the log, touches neither main nor the bucket.
# CI mode (MACKY_MODO=ci, inside a checkout of the game on an ubuntu runner; .github/workflows/cache-import.yml):
#   no worktrees, no CMake and no ctest here (the game PR runs its own checks). Tools come from
#   MACKY_PSO_SEED / MACKY_SEMILLA (tools/ci/build_seed_tools.sh; MACKY_SEMILLA points at macky_seed). Skips the day while an import PR of
#   the game is still open. Writes changed, coverage_changed, branch and pr to $GITHUB_OUTPUT; the
#   workflow waits for the PR checks, merges it, then runs --delete-pending and `publish`.
#
# R2 credentials (S3 API), never in the repo: variables R2_ACCOUNT_ID, R2_ACCESS_KEY_ID,
# R2_SECRET_ACCESS_KEY, or (launchd) in the keychain: items macky-r2-account-id, macky-r2-access-key-id,
# macky-r2-secret-access-key. Signing key: MACKY_SEED_KEY_FILE or ~/Library/Application Support/MackyGames/keys/semilla.key
# (in CI: MACKY_SEED_KEY with the contents; written to a temporary file).
# Publishing (MACKY_PUBLICAR): r2 (default: wrangler r2 object put to seeds/) | release (gh release, CI) | no.
# release: one release per exe in MACKY_RELEASE_REPO (owner/repo, default the game's origin) with the fixed
# tag seed-<sha12>, marked pre-release and never latest; assets are replaced, version.json and its .sig uploaded last so a
# reader never sees a new signature next to old files.
set -euo pipefail

CORE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(dirname "$CORE_DIR")"
MODE="${MACKY_MODO:-local}"
PUBLISH="${MACKY_PUBLICAR:-r2}"
BUCKET="${MACKY_BUCKET:-macky-cache}"
LOG_DIR="${MACKY_LOG_DIR:-$HOME/Library/Logs/MackyGames}"
# On-disk state path (unchanged by the English rename).
STATE="${MACKY_IMPORT_ESTADO:-$HOME/Library/Application Support/MackyGames/importar_datos_amigos/r2_importados.txt}"
GAME_REPO=""
CMD="import"

while [ $# -gt 0 ]; do
  case "$1" in
    --game|--juego) GAME_REPO="$(cd "$2" && pwd)"; shift 2 ;;   # --juego: old Spanish alias
    publish|publicar) CMD="publish"; shift ;;                    # publicar: old Spanish alias
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
[ -n "$GAME_REPO" ] || { echo "missing --game <game repo>" >&2; exit 2; }
GAME="$(basename "$GAME_REPO")"
STAMP="$(date +%Y%m%d-%H%M)"
mkdir -p "$LOG_DIR"
LOG="$LOG_DIR/cache-import-$GAME-$STAMP.log"
exec > >(tee -a "$LOG") 2>&1
echo "== $(date) mode=$MODE game=$GAME cmd=$CMD"

load_r2_env() {
  for pair in "R2_ACCOUNT_ID:macky-r2-account-id" "R2_ACCESS_KEY_ID:macky-r2-access-key-id" "R2_SECRET_ACCESS_KEY:macky-r2-secret-access-key"; do
    var="${pair%%:*}"; item="${pair##*:}"
    if [ -z "${!var:-}" ]; then
      val="$(security find-generic-password -s "$item" -w 2>/dev/null || true)"
      [ -n "$val" ] && export "$var=$val"
    fi
  done
  : "${R2_ACCOUNT_ID:?missing R2_ACCOUNT_ID (variable or keychain item macky-r2-account-id)}"
  : "${R2_ACCESS_KEY_ID:?missing R2_ACCESS_KEY_ID}"
  : "${R2_SECRET_ACCESS_KEY:?missing R2_SECRET_ACCESS_KEY}"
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
    local notes
    printf -v notes '%s\n\n%s' \
      "> [!NOTE] Internal app data — do not download manually. The app fetches this on its own." \
      "Signed performance seed for exe $sha (edition ${edition:--}, ${exe:--}). Metadata only: hashes, offsets and edges. Assets are replaced on every import; version.json and version.json.sig go last."
    gh release create "$tag" --repo "$slug" \
      --title "[Internal] Performance data — not an app download ($tag)" \
      --prerelease --latest=false --notes "$notes"
  fi
  local first=() last=()
  for f in "$dir"/*; do
    case "$(basename "$f")" in version.json|version.json.sig) last+=("$f") ;; *) first+=("$f") ;; esac
  done
  [ ${#first[@]} -eq 0 ] || gh release upload "$tag" --repo "$slug" --clobber "${first[@]}"
  [ ${#last[@]} -eq 0 ] || gh release upload "$tag" --repo "$slug" --clobber "${last[@]}"
  echo "seed published: $slug $tag"
}

# publish <repo with data/> <macky_seed>
publish() {
  local repo="$1" seed="$2" out sha kf
  out="$(mktemp -d)"
  key_file; kf="$KF"
  while read -r sha _; do
    case "$sha" in \#*|"") continue ;; esac
    case "$(basename "$seed")" in
      # A build tree from before the English rename still has macky_semilla with the Spanish syntax.
      macky_semilla) "$seed" publicar --juego "$repo" --sha256 "$sha" --out "$out/$sha" --clave "$kf" ;;
      *) "$seed" publish --game "$repo" --sha256 "$sha" --out "$out/$sha" --key "$kf" ;;
    esac
    case "$PUBLISH" in
      r2)
        for f in "$out/$sha"/*; do
          npx wrangler r2 object put "$BUCKET/seeds/$GAME/$sha/$(basename "$f")" --file "$f" --remote
        done ;;
      release) publish_release "$repo" "$sha" "$out/$sha" ;;
      no) echo "MACKY_PUBLICAR=no: package in $out/$sha" ;;
    esac
  done < "$repo/data/exe_sha256.txt"
}

# MACKY_SEMILLA keeps its (env var) name and overrides the lookup; old macky_semilla builds are the last fallback.
seed_bin() {
  [ -n "${MACKY_SEMILLA:-}" ] && { echo "$MACKY_SEMILLA"; return; }
  for c in "$1/build/macky_core/macky_seed" "$1/build/macky_seed" "$1/build/macky_core/macky_semilla" "$1/build/macky_semilla"; do
    [ -x "$c" ] && { echo "$c"; return; }
  done
  return 1
}

if [ "$CMD" = "publish" ]; then
  publish "$GAME_REPO" "$(seed_bin "$GAME_REPO" || seed_bin "$CORE_DIR")"
  exit 0
fi

load_r2_env
BRANCH="chore/cache-import-$STAMP"
LOCK="$LOG_DIR/.cache-import-$GAME.lock"
mkdir "$LOCK" 2>/dev/null || { echo "an import is already running ($LOCK)"; exit 0; }
trap 'rmdir "$LOCK" 2>/dev/null || true' EXIT

if [ "$MODE" = "local" ]; then
  [ "$(git -C "$GAME_REPO" rev-parse --abbrev-ref HEAD)" = "main" ] || { echo "$GAME is not on main: no import today"; exit 0; }
  # Never on a main with uncommitted changes: someone else's work is never overwritten.
  [ -z "$(git -C "$GAME_REPO" status --porcelain --untracked-files=no)" ] || { echo "the $GAME repo has uncommitted changes: no import today"; exit 0; }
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
if [ "$MODE" = "ci" ]; then
  SEED_TOOL="${MACKY_PSO_SEED:?ci mode needs MACKY_PSO_SEED (tools/ci/build_seed_tools.sh)}"
else
  cmake -S "$WT_GAME" -B "$WT_GAME/build" -G Ninja -DMACKY_BUILD_TOOLS=ON -DMACKY_BUILD_TESTS=ON >/dev/null
  cmake --build "$WT_GAME/build" -j 8
  SEED_TOOL="$WT_GAME/build/macky_core/macky_pso_seed"
fi

# 2) import with a temporary state: the real one only moves forward if everything goes well
TMP_STATE="$(mktemp)"; [ -f "$STATE" ] && cp "$STATE" "$TMP_STATE"
"$WT_CORE/tools/import_friend_data" --from-r2 --game "$WT_GAME" --data-dir "$WT_GAME/data" \
  --pso-seed "$SEED_TOOL" --state "$TMP_STATE" --apply || echo "(the importer reported rejections: review them in the log)"

if [ -z "$(git -C "$WT_GAME" status --porcelain data)" ]; then
  echo "nothing new to merge"
  [ -n "${GITHUB_OUTPUT:-}" ] && echo "changed=false" >> "$GITHUB_OUTPUT"
  cp "$TMP_STATE" "$STATE" 2>/dev/null || { mkdir -p "$(dirname "$STATE")"; cp "$TMP_STATE" "$STATE"; }
  [ "$MODE" = "local" ] && { git -C "$GAME_REPO" worktree remove --force "$WT_GAME"; git -C "$CORE_DIR" worktree remove --force "$WT_CORE"; git -C "$GAME_REPO" branch -D "$BRANCH"; git -C "$CORE_DIR" branch -D "$BRANCH"; rmdir "$WT_BASE" 2>/dev/null || true; }
  exit 0
fi

COVERAGE_CHANGED=false
[ -z "$(git -C "$WT_GAME" status --porcelain data/coverage)" ] || COVERAGE_CHANGED=true

# 3) pruebas (ci mode: the checks of the game PR)
[ "$MODE" = "ci" ] || ctest --test-dir "$WT_GAME/build" --output-on-failure

# 4) commit on the branch
git -C "$WT_GAME" add data
git -C "$WT_GAME" -c user.name="${GIT_AUTHOR_NAME:-macky-cache}" -c user.email="${GIT_AUTHOR_EMAIL:-cache@macky.invalid}" \
  commit -m "chore: import shared cache $STAMP

New pipelines and coverage imported from R2 with
import_friend_data --from-r2; $([ "$MODE" = ci ] && echo "checks run on this PR" || echo "ctest green")."

# 5) publish the branch for review; main only moves when Esteban merges the PR
mkdir -p "$(dirname "$STATE")"; cp "$TMP_STATE" "$STATE" 2>/dev/null || true
if git -C "$WT_GAME" remote get-url origin >/dev/null 2>&1; then
  git -C "$WT_GAME" push origin "$BRANCH"
  if [ "$MODE" = "ci" ]; then
    BODY="New pipelines and coverage imported from the shared-cache bucket by macky-core's cache-import workflow (coverage changed: $COVERAGE_CHANGED). It merges this PR itself once its checks pass (Esteban's decision: the only auto-merge in the org), then clears the bucket and publishes the signed seed."
  else
    BODY="New pipelines and coverage imported from the shared-cache bucket. ctest green. After merging: \`import_friend_data --from-r2 --delete-pending\` and \`import_daily_cache.sh --game <repo> publish\`."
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
if [ "$MODE" = "local" ]; then
  git -C "$GAME_REPO" worktree remove --force "$WT_GAME"; git -C "$CORE_DIR" worktree remove --force "$WT_CORE"
  git -C "$CORE_DIR" branch -D "$BRANCH"; rmdir "$WT_BASE" 2>/dev/null || true
fi
