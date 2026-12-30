# cache-worker (shared cache)

MackyGames' **single, multi-game** Cloudflare Worker: it receives the **opt-in** **shared cache** (the pipelines your Mac already compiled and the coverage of the code that runs natively), stores it in R2 and serves the signed seed back. It serves every game in the org: the only things that change per game are the allow list (`GAMES` in `wrangler.toml`) and the data in its repo.

**Status: deployed** at `https://macky-cache.mackygames.workers.dev` (`/v1/health` answered on 2026-12-28). A change here, a new game in `GAMES` included, reaches players only after another `wrangler deploy`, which Esteban authorizes; until then everything runs locally (miniflare). **Deploy before the app that needs it goes out:** an upload the Worker rejects with 400 or 403 is not sent again.

## What is sent (and what is not)

When **the game closes normally**, and only if the person chose "Share" once (native dialog "Share your build cache?", with no default button and never asking again after a "Don't share"; reversible in *Help > Share build cache*), the app sends what it learned since the last upload:

| Sent | Example |
|---|---|
| `game_id`, `exe_sha256`, app version | `sims2-mac`, hash of the `.exe` |
| `install_id`: 32 random hex digits, created on the Mac, unrelated to any person or machine | `cbf47a13…` |
| **New** `P2` pipeline lines: hashes of the D3D9 bytecode and fixed state (blend, formats) | `P2\tfc97a041…` |
| **New** `D1` pipeline lines, the same for a Direct3D 12 game (Age of Mythology: Retold): hashes of the DXIL and of the root signature, and fixed state. What the app already carries (`known_pso_list`) is not sent | `D1\tg\t2c772227…` |
| **New** coverage: offsets of executed instructions and `call/br/ret from to` edges, compressed | varint + gzip + base64 |

**Not sent:** game files or bytes, paths, user name, logs, Mac model, GPU, macOS version, IP (the Worker uses it for an instant in memory for rate limiting and does not store it), or anything that identifies the person. Each upload weighs at most 256 KB. Lines and coverage already sent are not repeated (the app keeps count in `~/Library/Application Support/MackyGames/<Game>/cache_compartida/`).

It is stored in R2 under the key `<game_id>/<exe_sha256>/<YYYY-MM-DD>/<install_id>-<hash>.json.gz` and deleted from the bucket when the daily import merges it into the game's repo (see [Import](#import)). Total bucket cap: 1 GB (configurable); once reached it answers 507 and the app retries on another close.

**How to turn it off:** *Help > Share build cache* (uncheck it), or `consent=no` in `cache_compartida.cfg`. Without a network or without the Worker URL (`cache_url=` in `launch.cfg`) nothing is asked or sent.

**Downloading signed seeds** does not depend on consent: it only requests public files and sends no data.

## API

| Route | What it does |
|---|---|
| `GET /v1/health` | `{"ok":true}` |
| `POST /v1/upload` | Strict JSON (`v`, `game_id`, `exe_sha256`, `app_version`, `install_id`, `pso[]`, `cov{image_size,addrs,edges}`); unknown fields → 400 |
| `POST /v1/report` | A failure report, only from players who turned that on (another choice, another id): [docs/reports.md](../../docs/reports.md) |
| `GET /v1/seed/<game_id>/<exe_sha256>/<file>` | serves `seeds/…` from R2: `version.json`, `version.json.sig`, `pso_manifest.tsv`, `pso_list_d3d12.tsv`, `exec.bin.gz`, `edges.txt.gz` |

`/v1/upload` responses: 200 `ok` or `duplicate`; 400 invalid; 403 game or exe not on the list; 413 too large; 429 rate limit; 507 bucket full.

### Limits and validation

- Size: 256 KB per upload (`MAX_UPLOAD_BYTES`); ≤ 800 pipeline lines (`P2` ≤ 600 bytes each, `D1` ≤ 2,400), ≤ 100,000 addresses and ≤ 20,000 edges; decompression limited to 1 MB per stream (gzip bomb protection).
- Each `P2` line: same validation as `macky::ParsePipelineKey` (version, 20 fields, ranges, 32-bit FNV-1a). Each `D1` line: same validation as `macky::d3d12::ParseShareablePsoLine` (exact text of a normalized key, every enum, flag and count in range, 64-bit FNV-1a); change both together. Addresses must be increasing and fall within `image_size`; each edge must match `^(br|call|icall|ijmp|ret) hex hex$`.
- `game_id` → list of valid `exe_sha256` values in `GAMES`. `scripts/sync_games.py` regenerates it from each game repo's `data/exe_sha256.txt` (game_id = name of the repo folder).
- Rate: **Rate Limiting binding** (`RL_IP` 30/min, `RL_INSTALL` 6/min). It was chosen because it is available on every plan and requires creating nothing (free KV only has 1000 writes a day and is eventually consistent). It counts per location, so it stops bursts but is not exact; the exact cap is `DAILY_UPLOADS_PER_INSTALL` (20 a day per `install_id`, counted with R2's `list`). The IP is only passed to the binding.
- Dedupe: same install and same content on the same day → same key → `duplicate`.
- Storage: `MAX_TOTAL_BYTES` (1 GB). The total is kept in `_control/total.json` and **recounted with `list` every 10 min**, so whatever the importer deletes frees the cap on its own.

### R2 lifecycle (optional, safety net)

The importer already deletes what has been merged (`--delete-pending`). As a backup, have what was not imported expire after 30 days (only the game prefixes; `seeds/` and `_control/` do not expire):

```bash
npx wrangler r2 bucket lifecycle add macky-cache caducar-sims2-mac sims2-mac/ --expire-days 30
```
(one rule per game).

Failure reports do need theirs, because 30 days is what the player is told:

```bash
npx wrangler r2 bucket lifecycle add macky-cache expire-reports reports/ --expire-days 30
```

## Local development (does not touch the account)

```bash
cd macky-core/infra/cache-worker
npm ci
npm test            # vitest + @cloudflare/vitest-plugin: local workerd/miniflare, simulated R2 and rate limit
npm run typecheck
npx wrangler dev --local   # local Worker with simulated R2 in .wrangler/
```

Versions pinned in `package.json` (`package-lock.json` included). There are no secrets in the repo.

## Deploy

The bucket and the Worker exist already: an update is steps 0, 2 and 3. Each command needs explicit permission from the account owner (with `npx wrangler login` already done):

```bash
cd macky-core/infra/cache-worker
# 0. Allow list from the game repos (only edits wrangler.toml, locally)
python3 -I scripts/sync_games.py ../../../sims2-mac     # + one argument per game
# 1. Create the R2 bucket (single, multi-game)
npx wrangler r2 bucket create macky-cache
# 2. Upload the Worker: creates macky-cache on workers.dev, binds the bucket and the two Rate Limiting bindings
npx wrangler deploy
# 3. Check (read only)
curl https://macky-cache.<tu-subdominio>.workers.dev/v1/health
```

There is no KV and there are no secrets. Afterwards, in the `launch.cfg` of each test Mac: `cache_url=https://macky-cache.<tu-subdominio>.workers.dev` (or set the URL as the game's default constant).

R2 token for the importer (Cloudflare dashboard > R2 > *Manage API tokens* > Object Read & Write, limited to the `macky-cache` bucket):

```bash
security add-generic-password -s macky-r2-account-id -a "$USER" -w '<account id>'
security add-generic-password -s macky-r2-access-key-id -a "$USER" -w '<access key id>'
security add-generic-password -s macky-r2-secret-access-key -a "$USER" -w '<secret>'
```
(or the variables `R2_ACCOUNT_ID`, `R2_ACCESS_KEY_ID`, `R2_SECRET_ACCESS_KEY`; on GitHub, *secrets* with those names).

## Import

```bash
# Preview (writes nothing); with R2_* in the environment or in the keychain
macky-core/tools/import_friend_data --from-r2 --game sims2-mac
# Apply to the game's repo (data/pso_manifest.tsv, data/pso_list_d3d12.tsv and data/coverage/<sha256>/)
macky-core/tools/import_friend_data --from-r2 --game sims2-mac --apply
# Delete from the bucket what has already been merged (frees the cap)
macky-core/tools/import_friend_data --from-r2 --game sims2-mac --delete-pending
```

Bucket source: **R2's S3 API** (variables above; Python stdlib, SigV4 signing, nothing to install) or **wrangler** (`--keys file`, one key per line, because `wrangler r2 object` only has `get/put/delete`, not `list`); `--r2-dir folder` uses a local copy. What has already been imported or rejected is noted in `~/Library/Application Support/MackyGames/importar_datos_amigos/r2_importados.txt` (outside the repo) and is not downloaded again. The validation is the same as for the zips (`macky_pso_seed`, allowed exe, coverage of the same size).

### Daily task and signed seed

`tools/import_daily_cache.sh --game <repo>` imports on a `chore/cache-import-<date>` branch in fresh worktrees, builds and runs `ctest`. **Only if it passes** it commits, pushes that branch and opens a PR (or, for a repo without a remote, leaves the branch for a local merge). It never touches `main`: the PR is merged when Esteban asks for it (org `AGENTS.md`, *Branches, commits and PRs*). After the merge, clear the bucket with `--delete-pending` and publish the signed seed with `publicar` (commands below). If anything fails it keeps the branch and a log in `~/Library/Logs/MackyGames/`, touching neither `main` nor the bucket.

launchd (not installed):

```bash
sed "s#__MACKYGAMES__#$HOME/GitHub/MackyGames#g; s#__HOME__#$HOME#g" \
  macky-core/infra/cache-worker/launchd/com.mackygames.cache-import.plist \
  > ~/Library/LaunchAgents/com.mackygames.cache-import.plist
launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/com.mackygames.cache-import.plist   # load
launchctl bootout gui/$(id -u)/com.mackygames.cache-import                                   # unload
```

### Global daily import in GitHub Actions (`.github/workflows/cache-import.yml`)

The same script runs every day in macky-core's Actions, on ubuntu, for every game in `GAMES` (the matrix comes from `scripts/sync_games.py --matrix`), and by hand with *Run workflow* (optional `game`):

1. **import**: builds `macky_pso_seed` and `macky_seed` without CMake (`tools/ci/build_seed_tools.sh`; on Linux the hashes come from OpenSSL), downloads the import state from `_control/import-state/<game>.txt` in the bucket (`import_friend_data --r2-state download`; runners keep nothing between days) and runs `import_daily_cache.sh` in `MACKY_MODO=ci`: import, commit and a `chore/cache-import-<date>` PR in the game. No CMake and no `ctest` there: the PR runs the game's own checks. A day with an import PR of that game still open imports nothing.
2. **merge**: waits for the PR's checks and merges it. This is the **only auto-merge** in the org (Esteban, 2026-12-10). A PR without checks after 10 minutes is left for Esteban with a comment. Then it saves the state and runs `--delete-pending`.
3. **publish**: signs the seed and publishes one release per exe in the game repo, fixed tag `seed-<sha12>`, never *latest*; assets are replaced, `version.json` and `version.json.sig` last. Only this job reads `MACKY_SEED_KEY`.

No job uses a macOS runner (Esteban's decision). The x86 certifier checks the translator, not the imported data: `ctest` runs it on Esteban's Mac before the translator changes. The module itself is built on each player's Mac (`macky::prepare`) from the new coverage.

Secrets live only in macky-core: `R2_ACCOUNT_ID`, `R2_ACCESS_KEY_ID`, `R2_SECRET_ACCESS_KEY`, `MACKY_SEED_KEY`, `MACKY_BOT_PRIVATE_KEY`, and the variable `MACKY_BOT_APP_ID` (GitHub App `mackygames-bot`; its token opens and merges the PRs and publishes the releases). The games download their seed from that release.

`data/exe_sha256.txt` takes one exe per line: `<sha256> [<edition> [<exe name>]]  # comment` (for example `94ca…cb0 dev-copy Sims2EP9.exe`). Edition and exe name are optional, without spaces; the old one-column lines still parse. `GAMES` only carries the hashes; `scripts/sync_games.py --list <repo>` shows the three columns.

## Signed seeds

Format per game and exe (the same from every source): `version.json` (`format`, `game_id`, `exe_sha256`, monotonic `version`, `date`, `files{name: sha256}`), `version.json.sig` (Ed25519 over the exact bytes of `version.json`), `pso_manifest.tsv` (Direct3D 9), `pso_list_d3d12.tsv` (Direct3D 12), `exec.bin.gz`, `edges.txt.gz`; a package has only the files its game needs. The app (module `macky/seed_update.hpp`) downloads them at startup, in the background and with a short timeout, and applies them only if the signature verifies, the game and the exe match, the version is higher than the local one (a lower one is rejected as a rollback) and every sha256 matches; it idempotently merges the pipeline lines into `pso_user.tsv` or `pso_user_d3d12.tsv` and the coverage into the local map, and leaves `recompilar.flag` if there was new coverage (`on_seed` hook: the `.dylib` is recompiled to a new file and activated on the next launch, never hot). Without a network or on error it carries on with what it has.

Source (one base URL per game; changing source = changing the URL, same format and signature):

- The games use `https://github.com/MackyGames/<repo>/releases/download/seed-<sha12>/<file>` (`seed::kGitHubSeedUrl`): one release per exe with a fixed tag, no API rate limit. The `cache-import` workflow publishes there.
- For tests, with `semilla_url`: `<worker>/v1/seed/<game_id>/<exe_sha256>/<file>` (R2, prefix `seeds/`).

Signing key (**the real one has not been generated**):

```bash
# Generates the private key outside any repo (0600, does not overwrite) and shows the public one
cmake --build build --target macky_seed       # the games do not build it by default
build/macky_core/macky_seed keygen          # by default ~/Library/Application Support/MackyGames/keys/semilla.key
# Paste the public key (64 hex) into kSeedPublicKeyHex in the game's src/main.cpp (or into its Options)
build/macky_core/macky_seed public-key
# By hand: builds and signs from <repo>/data/ and publishes the release the games read
MACKY_PUBLICAR=release tools/import_daily_cache.sh --game sims2-mac publish
# Without MACKY_PUBLICAR it uploads to seeds/ in R2, where only the Worker reads it
#   equivalent to, for each exe in data/exe_sha256.txt:
build/macky_core/macky_seed publish --game sims2-mac --sha256 <exe_sha256> --out /tmp/semilla
for f in /tmp/semilla/*; do npx wrangler r2 object put macky-cache/seeds/sims2-mac/<exe_sha256>/$(basename $f) --file $f --remote; done
```
Back up the private key: if it is lost, a new app has to ship with a different public key.
