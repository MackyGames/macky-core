# Failure reports from players who choose to help

A player turns on **Send failure reports** in the launcher's *Settings*. From then on, when the game ends on its own or a step of the preparation fails, we get what happened and which Mac it was. Design: [#164](https://github.com/MackyGames/macky-core/issues/164). Name, place and 30 days: decided by Esteban on 2026-12-28.

```
launcher → helper ("failure") → <state>/reports/queue → POST /v1/report → R2 reports/<game>/<day>/ → report-import (daily) → one issue per failure
```

## The player's yes

- Off by default, in *Settings*, and turned off in the same place. The notice "The game closed unexpectedly" has a button that leads there; no window ever asks (`ux/dark-patterns#preselection`, `#obstruction`, `#nagging`).
- It has nothing to do with *Share data to load faster*: another yes, another file (`<state>/reports/reports.cfg`), another random id. The two cannot be matched.
- Turning it off deletes what was waiting and the id.
- *See last report* opens exactly what was sent last (`<state>/reports/last-sent.txt`).

## What is in a report

| Field | Example |
|---|---|
| `game_id`, `app_version`, `core_version`, `exe_sha256` (empty when there is no copy yet) | `sims2-mac`, `1.0.0` |
| `mac_model`, `chip`, `memory_gb`, `macos` | `Mac16,1`, `Apple M4 Pro`, 24, `27.4` |
| `kind`, `where`, `code` | `crash play signal_11`, `step translate build_failed` |
| `at`: the address in the game's own code, when macky-core wrote it in the log | `1400abcde` |
| `report_id`: 32 random hex digits | |
| `log`: the last 200 lines, cleaned. Empty when *Failure log* is off | |

**Never:** names, e-mails, accounts, personal paths, IP or MAC addresses, Steam ids, saved games, game files. `diag::SanitizeLog` cleans on the Mac, before anything is written in the queue; the Worker refuses a log that still shows `/Users/` or an e-mail. The day is stored, not the time, and the IP is not stored. The cleaning only knows patterns and this Mac's own names: **a log line must never write a player name, an account or a sign-in in the first place**.

What the player has to solve (`tools_missing`, `converter_missing`, `converter_offline`, `store_closed`, `no_space`) is not a failure and is not sent.

## Where it lives

| Part | File |
|---|---|
| Choice, content, queue, commands of the helper | `include/macky/reports.hpp`, `src/reports/reports.cpp` |
| Option and notice | `launcher/` (`GameSetting.reports`) |
| Reception | `infra/cache-worker/src/reports.ts` |
| Daily import | `tools/import_reports`, `.github/workflows/report-import.yml` |

The queue keeps at most 5 reports and 30 days. Without a network it tries again on the next launch. The Worker takes 128 KB per report, 10 per Mac and day, and 100 MB in total, so a flood never stops the shared cache.

## Turn it on in a game

1. Helper: a `reports::Options` (`game_id`, `exe_path`, `state_dir`, `endpoint_url`) and

   ```cpp
   if (cmd == "failure" || cmd == "send_reports") return macky::reports::Command(out, ReportOptions(), a);
   // Settings():
   .Flag("reports", macky::reports::Enabled(State())).Text("last_report", macky::reports::LastSent(State()))
   // Set("reports", "0" | "1"):
   macky::reports::SetEnabled(State(), value == "1")
   ```
2. Launcher: `.reports` in `settings`.
3. The game is in `GAMES` (`infra/cache-worker/wrangler.toml`) and the Worker with `/v1/report` is **deployed first**: an older one answers 404 and the report is lost.

## Review

`report-import` runs every day after `cache-import`, on its own. It counts what is in the bucket and opens or updates one issue per failure in the game's repo (label `player-report`): same app version, same step or crash, same code and address. The issue says how many Macs, which models and which versions. It never has a log or an id. A closed issue stays closed; a new version that still fails opens another one. By hand it is a dry run unless `dry_run` is unchecked.

To read the logs of one failure, on your screen (with the `R2_*` variables):

```bash
tools/import_reports --game sims2-mac --show <id of the issue's text>
```

**30 days:** the import deletes older reports, and the bucket's own rule does it even if the import does not run (once, at the first deploy, with Esteban's authorization):

```bash
npx wrangler r2 bucket lifecycle add macky-cache expire-reports reports/ --expire-days 30
```

## Tests

`ctest -R 'reports|diag_export'`, `npm test` in `infra/cache-worker`, and the whole path against a local Worker with synthetic data (nothing leaves the Mac): `tests/e2e_reports.sh`.
