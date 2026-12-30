// Failure reports the player chose to send (launcher: Settings > "Send failure reports", off by default). When the
// game ends on its own or a step of the preparation fails, what failed and which Mac it was goes to the Worker
// (infra/cache-worker, POST /v1/report), which keeps it 30 days. The daily import (tools/import_reports) turns equal
// failures into one issue. Guide: docs/reports.md.
//
// It has nothing to do with the shared build cache: its own yes, its own random id, its own folder. Never sent: names,
// e-mails, accounts, personal paths, IP or MAC addresses, saved games, game files.
//
// A game's helper turns it on with one Options and two lines (docs/launcher.md):
//     if (cmd == "failure" || cmd == "send_reports") return macky::reports::Command(out, ReportOptions(), a);
//     Settings():  .Flag("reports", reports::Enabled(State())).Text("last_report", reports::LastSent(State()))
#pragma once

#include "macky/shared_cache.hpp"
#include "macky/step_lines.hpp"

#include <chrono>
#include <string>
#include <vector>

namespace macky::reports {

constexpr int kFormatVersion = 1;
constexpr int kKeepDays = 30;          // the Worker's bucket and what waits on this Mac
constexpr size_t kMaxQueued = 5;       // a game that fails in a loop does not fill the disk
constexpr size_t kMaxLogLines = 200;
constexpr size_t kMaxBodyBytes = 96 * 1024;  // the Worker takes 128 KB

struct Options {
    std::string game_id;       // the game's repo name; must be in the Worker's list
    std::string app_version;   // empty: CFBundleShortVersionString
    std::string exe_path;      // "" or not there yet: the report goes without its hash
    std::string state_dir;     // ~/Library/Application Support/MackyGames/<Game>
    std::string endpoint_url;  // the Worker; "" = the game does not have this
    // For the cleaning; empty: this Mac's.
    std::string home_dir, user_name;
    std::vector<std::string> names;
};

struct Failure {
    std::string kind;   // "crash": the game; "step": the preparation
    std::string where;  // "play", or the step ("translate")
    std::string code;   // "signal_11", "exit_3", or the step's stable error ("build_failed")
    std::string log;    // file with what happened; "" or empty = the report goes without it
    std::string detail;  // the step's own technical detail, cleaned as the log is
};

// The player's choice, in <state>/reports/reports.cfg. No file = no. Turning it off also deletes what was waiting and
// the random id, so turning it on again starts as another Mac.
bool Enabled(const std::string& state_dir);
bool SetEnabled(const std::string& state_dir, bool on);

// What was sent last, as text the player can read ("" = nothing yet).
std::string LastSent(const std::string& state_dir);

// The body for the Worker, already clean. `readable` gets the same content as text.
std::string Build(const Options& options, const Failure& failure, const std::string& id, std::string* readable = nullptr);
// Where the game's own code failed, from the lines macky-core writes about it: hex without 0x, "" = not known.
std::string GuestAddress(const std::string& log);

// Leaves a report waiting. false: the player did not say yes, or it could not be written.
bool Queue(const Options& options, const Failure& failure);
struct Sent { unsigned sent = 0, refused = 0, waiting = 0; };
// Sends what waits, oldest first, and forgets what is older than kKeepDays. Nothing without a yes.
Sent Flush(const Options& options, const shared_cache::Sender& sender, std::chrono::seconds budget = std::chrono::seconds(20));

// The helper's commands: "failure <crash|step> <where> <code> [<log> [<detail>]]" and "send_reports". Without a log, a
// step's is <state>/prepare/<step>.log when there is one.
int Command(steps::Writer& out, const Options& options, const std::vector<std::string>& args, const shared_cache::Sender& sender = {});

} // namespace macky::reports
