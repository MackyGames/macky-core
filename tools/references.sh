#!/usr/bin/env bash
# Clones or updates, read-only, the projects we study as references. They live in
# macky-core/referentes/ (ignored by git): code from there is never compiled or
# copied; we study mechanisms and cite them.
# Usage: tools/references.sh [name ...]   (no arguments: all of them)
set -euo pipefail
# Always in the main checkout (git-common-dir), even when run from a worktree.
REPO="$(cd "$(dirname "$0")/.." && pwd)"
ROOT="$(cd "$(git -C "$REPO" rev-parse --git-common-dir)/.." && pwd)/referentes"
mkdir -p "$ROOT"

# name | url | sparse (empty = full repo)
REPOS=(
  "wine|https://gitlab.winehq.org/wine/wine.git|include dlls/ddraw dlls/d3d8 dlls/d3d9 dlls/d3d10 dlls/d3d10core dlls/d3d11 dlls/dxgi dlls/wined3d dlls/d3d12"
  "vkd3d|https://gitlab.winehq.org/wine/vkd3d.git|"
  "vkd3d-proton|https://github.com/HansKristian-Work/vkd3d-proton.git|"
  "dxvk|https://github.com/doitsujin/dxvk.git|"
  "dxmt|https://github.com/3Shain/dxmt.git|"
  "MoltenVK|https://github.com/KhronosGroup/MoltenVK.git|"
  "Proton|https://github.com/ValveSoftware/Proton.git|"
  "NotProton|https://github.com/NotProtonNot/NotProton.git|"
  "cnc-ddraw|https://github.com/FunkyFr3sh/cnc-ddraw.git|"
  "DDrawCompat|https://github.com/narzoul/DDrawCompat.git|"
  "x86recomp|https://github.com/JTM-rootstorm/x86recomp.git|"
  "MacBox|https://github.com/aykhanium/MacBox.git|"
  "nativeps5|https://github.com/computerguy526/nativeps5.git|"
  "MetalHorizon|https://github.com/alexandreunitypro/MetalHorizon-FH6-Mac-Launcher.git|"
  "daisy|https://github.com/nullmoth/daisy.git|"
  "Longshot|https://git.magicbean.dev/MagicBeanDev/Longshot.git|"
)

want() { local n=$1; for w in "${SEL[@]}"; do [ "$w" = "$n" ] && return 0; done; return 1; }
SEL=("$@")
for entry in "${REPOS[@]}"; do
  IFS='|' read -r name url sparse <<<"$entry"
  if [ ${#SEL[@]} -gt 0 ] && ! want "$name"; then continue; fi
  dir="$ROOT/$name"
  if [ -d "$dir/.git" ]; then
    # Read-only: it follows the remote even if the remote rewrote its history (force-push).
    echo "== updating $name"
    if git -C "$dir" fetch -q --depth 1 origin HEAD; then
      git -C "$dir" reset -q --hard FETCH_HEAD
    else
      echo "   (could not update $name)"
    fi
  else
    echo "== cloning $name"
    if [ -n "$sparse" ]; then
      git clone -q --depth 1 --filter=blob:none --sparse "$url" "$dir"
      git -C "$dir" sparse-checkout set $sparse
    else
      git clone -q --depth 1 --filter=blob:none "$url" "$dir"
    fi
  fi
  echo "   $(git -C "$dir" log -1 --format='%h %cs')"
done
