// Opt-in shared build cache, generic for every MackyGames game (like dev_console / diag_export):
// on a clean exit, with the user's consent, the game sends the DELTA of what it learned since the
// last upload to the shared-cache Worker (infra/cache-worker): new pipeline lines (P2 of Direct3D 9 or
// D1 of Direct3D 12, hashes and state) and new code coverage (instruction offsets and arrival edges). Nothing else: no game
// files, no paths, no IP stored, only a random anonymous install id.
//
// A game turns it on with one Options struct and two calls:
//     macky::shared_cache::Options t; t.game_id = "sims2-mac"; t.exe_path = ...; ...
//     macky::shared_cache::Install(t);        // consent (asked once), Help menu item, exit hook
//     ... on a clean exit:  macky::shared_cache::MarkCleanExit();
//
// Everything except the AppKit pieces (consent alert, menu, NSURLSession) is plain C++ and unit
// tested: consent file, install id, delta, retry queue, flush with a sender function.
// Design for the pipeline list: NX2Apple's user list that only grows (pipeline_key.hpp); the delta
// is what the list gained since the previous upload.
#pragma once

#include "macky/seed_update.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky::shared_cache {

constexpr int kFormatVersion = 1;

struct Options {
    std::string game_id;          // the game's repo name; must be in the Worker's allowed list
    std::string app_name;         // shown in the consent alert
    std::string app_version;      // empty: CFBundleShortVersionString
    std::string exe_path;         // the game's executable: its SHA-256 selects the coverage map
    std::string state_dir;        // ~/Library/Application Support/MackyGames/<Game>: cache_compartida.cfg + cache_compartida/
    std::string shader_cache_dir; // folder with pso_user.tsv (Direct3D 9) or pso_user_d3d12.tsv (Direct3D 12)
    std::string known_pso_list;   // the list the app carries, in either format: its lines are never sent ("" = none)
    std::string coverage_dir;     // folder with exec.bin + edges.txt (empty: no coverage)
    std::string endpoint_url;     // Worker base URL ("" = sharing disabled: no prompt, no menu item, no sends)
    // Signed seed downloads (seed_update.hpp). Independent of consent: it only asks for files.
    std::string seed_base_url;        // "" = off; {game_id} and {exe_sha256} are expanded, e.g. <worker>/v1/seed/{game_id}/{exe_sha256}/
    std::string seed_public_key_hex;  // Ed25519 public key of the maintainers (64 hex)
    std::function<void(const seed::Result&)> on_seed; // hook: result.recompile -> rebuild the native module next start
    bool ask_consent = true;      // false: the game's launcher asks; with no answer yet nothing is asked or sent
    double budget_seconds = 3.0;  // wall time the exit upload may take; the rest goes out at the next start
    size_t max_body_bytes = 240 * 1024;   // Worker limit is 256 KB
    size_t max_pso_lines = 400;           // per upload
    size_t max_addrs = 100000;            // per upload (Worker limit 100000)
    size_t max_edges = 10000;             // per upload (Worker limit 20000)
    size_t max_queue_files = 8;           // no new chunks while this many wait on disk
    size_t max_chunks_per_exit = 6;
};

enum class Consent { Unknown, Yes, No };

// <state_dir>/cache_compartida.cfg, lines "consent=yes|no" and "install_id=<32 hex>".
Consent ReadConsent(const std::string& state_dir);
bool WriteConsent(const std::string& state_dir, bool yes);
// Random anonymous id (created on first use, kept in cache_compartida.cfg). "" if it cannot be stored.
std::string InstallId(const std::string& state_dir);

enum class SendResult {
    Sent,   // 2xx (ok or duplicate): remove from the queue
    Retry,  // network error, timeout, 5xx, 429, 507: keep for the next exit
    Drop    // the Worker said no (other 4xx): resending cannot help, remove
};
// Posts one JSON body; `timeout_seconds` is what is left of the budget. Implemented over NSURLSession
// in shared_cache.mm; tests pass a fake.
using Sender = std::function<SendResult(const std::string& body, double timeout_seconds)>;

struct RunStats {
    uint32_t chunks_built = 0;
    uint32_t sent = 0;
    uint32_t dropped = 0;
    uint32_t still_queued = 0;
    // Why FlushQueue stopped before emptying the queue: "" (it emptied), "presupuesto" (time ran out) or "reintento" (a send asked to retry).
    const char* stop_reason = "";
    uint32_t pso_lines = 0;
    uint64_t addrs = 0;
    uint64_t edges = 0;
};

// What `RunUpload` does at exit: builds the new delta chunks (committing the "already sent" state
// as each chunk is written to the queue, so nothing is sent twice), then sends the queue oldest
// first until the budget runs out. Does nothing without consent or endpoint. `sha256` is the exe's.
RunStats RunUpload(const Options& options, const std::string& sha256, const Sender& sender);

// ---- pieces (public for tests) ----
// Builds one chunk from what the pipeline lists / coverage hold beyond the "already sent" state and
// writes it to the queue. false: nothing new (or error).
bool BuildChunk(const Options& options, const std::string& sha256, RunStats* stats);
std::vector<std::string> QueuedFiles(const std::string& state_dir); // oldest first
void FlushQueue(const std::string& state_dir, const Sender& sender,
                std::chrono::steady_clock::time_point deadline, RunStats* stats);
// Forgets what was sent (state files only; the queue stays).
void ResetSentState(const std::string& state_dir);

// ---- AppKit side (shared_cache.mm) ----
// Main thread, after NSApplication exists. Starts the signed-seed download in the background when
// seed_base_url is set. With an endpoint: asks for consent once (native alert),
// adds the Help > "Share compilation cache" item (checkmark = on), and registers the exit hook.
bool Install(const Options& options);
// The game ended on its own or the user quit normally: allow the exit upload. A crash never does.
void MarkCleanExit();
// The real HTTP sender (NSURLSession, short timeout).
Sender HttpSender(const std::string& endpoint_url, const std::string& path = "/v1/upload");

}  // namespace macky::shared_cache
