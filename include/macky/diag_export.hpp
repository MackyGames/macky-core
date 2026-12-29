// Diagnostic export: Help > "Enviar datos de rendimiento..." builds one .zip on the Desktop that a
// tester sends to the maintainers, who merge it into the game's repo as seeds (the pipeline list
// and the coverage map), the way NX2Apple collects pso_user.tsv from its users.
//
// Nothing in here knows about a particular game: the game passes where its files are (Options).
// No network: the user sends the zip himself. The zip holds only metadata:
//   info.txt               key=value lines (format, app, versions, exe_sha256, Mac / GPU / macOS)
//   pso_user.tsv           pipeline keys, normalized through PsoList (hashes and state, no game bytes)
//   coverage/exec.bin      bitmap of executed instruction addresses (MACKY_COVERAGE)
//   coverage/edges.txt     "kind from to" arrival edges
//   log.txt                last lines of the log, personal paths removed
//
// BuildBundle / BuildZip / SanitizeLog are plain C++ and unit tested; Install is the AppKit menu.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace macky::diag {

constexpr const char* kBundleFormat = "macky-diag-1";

struct Options {
    std::string app_name = "macky";          // shown in info.txt and in the zip name
    std::string app_version;                 // empty: CFBundleShortVersionString of the .app
    std::string core_version;                // empty: the macky-core build id (git hash at configure time)
    std::string exe_path;                    // the game's executable: its SHA-256 identifies the version
    std::string shader_cache_dir;            // folder that holds pso_user.tsv
    std::string coverage_dir;                // folder with exec.bin + edges.txt
    std::string log_path;                    // optional log file (used when no log was captured)
    std::string gpu_name;                    // empty: the default Metal device
    std::string home_dir;                    // for the log sanitizer; empty: $HOME
    std::string user_name;                   // for the log sanitizer; empty: $USER
    size_t log_max_lines = 2000;
    std::vector<std::pair<std::string, std::string>> extra_info; // more key=value lines for info.txt
};

struct BundleResult {
    bool ok = false;
    std::string error;
    std::string exe_sha256;       // empty when the exe could not be read
    uint32_t pso_keys = 0;
    uint32_t pso_corrupt = 0;
    uint64_t coverage_instructions = 0; // bits set in exec.bin
    uint64_t coverage_edges = 0;
    bool has_log = false;
    std::vector<std::string> files; // relative names written, in zip order
};

// Writes the zip's content into `dir` (created if needed). ok needs at least an exe hash and
// something to send (pipelines or coverage).
BundleResult BuildBundle(const Options& options, const std::string& dir);
// BuildBundle into a temporary folder, then a deflate-compressed zip at `zip_path` (replaced).
BundleResult BuildZip(const Options& options, const std::string& zip_path);

// Removes what identifies the person from log text: /Users/<name> -> ~, the home folder and the
// user name, /Volumes/<name> -> /Volumes/<volume>, e-mail addresses, the query of every address, IP and MAC addresses,
// Steam ids, this Mac's folder in /var/folders and each of `names` as a whole word. Keeps the last `max_lines`.
std::string SanitizeLog(const std::string& text, const std::string& home_dir, const std::string& user_name,
                        size_t max_lines, const std::vector<std::string>& names = {});
// The person's full name, each of its words, and the names of this Mac, for `names`. Defined in diag_export.mm.
std::vector<std::string> PrivateNames();

struct MacInfo { std::string model, chip, macos; unsigned memory_gb = 0; };  // "Mac16,1", "Apple M4 Pro", "27.4", 24
MacInfo ThisMac();
std::string CoreVersion();  // the macky-core build id

// Lowercase hex SHA-256 of a file ("" if it cannot be read).
std::string Sha256File(const std::string& path);

// Keeps the last `max_lines` of stdout and stderr in memory (still forwarding them), so the export
// has a log even when the app was opened by double click. Call once, early. Idempotent.
bool StartLogCapture(size_t max_lines = 2000);

// Name of the default Metal device ("" if none). Defined in diag_export.mm.
std::string DefaultGpuName();
// CFBundleShortVersionString of the main bundle ("" outside an .app). Defined in diag_export.mm.
std::string BundleVersion();

// Adds Help > "Enviar datos de rendimiento..." (main thread, after the NSApplication exists).
// The command builds the zip on the Desktop and shows a native alert with its path. Defined in
// diag_export.mm.
bool Install(const Options& options);

}  // namespace macky::diag
