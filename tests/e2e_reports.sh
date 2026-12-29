#!/bin/bash
# The whole path of a failure report on this Mac: app -> local Worker (wrangler dev, simulated R2) -> import, dry run.
#   tests/e2e_reports.sh [<build folder>]     needs test_reports built and `npm ci` done in infra/cache-worker
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
build="${1:-$root/build}"
tmp="$(mktemp -d)"; port=8799
cd "$root/infra/cache-worker"
WRANGLER_SEND_METRICS=false npx --no-install wrangler dev --local --port $port --persist-to "$tmp/state" >"$tmp/worker.log" 2>&1 &
worker=$!
trap 'kill $worker 2>/dev/null || true; wait $worker 2>/dev/null || true; rm -rf "$tmp"' EXIT
for _ in $(seq 60); do curl -fsS "http://127.0.0.1:$port/v1/health" >/dev/null 2>&1 && break; sleep 0.5; done
curl -fsS "http://127.0.0.1:$port/v1/health" >/dev/null || { cat "$tmp/worker.log"; exit 1; }
# Twice: two Macs with the same failure.
for _ in 1 2; do MACKY_REPORTS_URL="http://127.0.0.1:$port" "$build/test_reports"; done
# The simulated bucket as a folder, which is what the import reads.
python3 -I - "$tmp" <<'PY'
import glob, os, shutil, sqlite3, sys
tmp = sys.argv[1]
for db in glob.glob(tmp + "/state/**/r2/**/*.sqlite", recursive=True):
    c = sqlite3.connect(db)
    if not c.execute("select 1 from sqlite_master where name = '_mf_objects'").fetchone():
        continue
    for key, blob in c.execute("select key, blob_id from _mf_objects"):
        found = glob.glob(tmp + "/state/**/blobs/" + glob.escape(blob), recursive=True)
        if found:
            os.makedirs(os.path.dirname(os.path.join(tmp, "bucket", key)), exist_ok=True)
            shutil.copy(found[0], os.path.join(tmp, "bucket", key))
PY
out="$("$root/tools/import_reports" --game sims2-mac --r2-dir "$tmp/bucket" --no-github --verbose)"
echo "$out"
grep -q "2 reports, 1 failures, 1 issues to open" <<<"$out"
grep -q "| Macs, last 30 days | 2 |" <<<"$out"
echo "e2e_reports: ok"
