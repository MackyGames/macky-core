#pragma once

// Downloads Valve's official signed Windows steamclient.dll (and steamclient64.dll for x64 games)
// directly from Valve's public Linux Steam client CDN on the player's Mac during game preparation.
//
// Reference project: NotProtonNot/NotProton (app/Sources/NotProtonApp/Resources/valve-packages.manifest).
// Valve binaries are never redistributed in any MackyGames repository or .app bundle: this fetches the
// public `steam_client_ubuntu12` manifest, downloads `bins_misc_ubuntu12.zip.<hash>`, verifies its
// SHA-256 against the manifest, extracts only `legacycompat/steamclient.dll` (and `steamclient64.dll`
// when present), verifies the PE exports, and atomically caches the DLL(s) under
// `~/Library/Application Support/MackyGames/steam/`.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky::steam_bridge {

// One package block from Valve's VDF manifest (`steam_client_ubuntu12`).
struct SteamClientPackage {
    std::string file;   // e.g. "bins_misc_ubuntu12.zip.f8ced8ce..."
    uint64_t size = 0;  // expected byte length
    std::string sha256; // 64 lowercase hex characters ("sha2" field)
};

// Default shared cache folder: ~/Library/Application Support/MackyGames/steam
// Can be overridden via MACKY_STEAM_CACHE_DIR (primarily for tests).
std::string DefaultSteamClientCacheDir();

// Full path to the cached steamclient.dll (is_64bit = false) or steamclient64.dll (is_64bit = true).
std::string CachedSteamClientDllPath(bool is_64bit = false, const std::string& cache_dir = {});

// Default ordered CDN base URLs for Valve's public Steam client update servers.
std::vector<std::string> DefaultSteamClientCdnUrls();

// Parses Valve's VDF manifest text (`steam_client_ubuntu12`) and extracts `package_name`
// (default "bins_misc_ubuntu12"). Pure function, no network.
bool ParseSteamClientManifest(const std::string& vdf_text, SteamClientPackage& out,
                              const std::string& package_name = "bins_misc_ubuntu12");

// Checks whether `path` is a valid Windows PE32 (expect_64bit = false) or PE32+ (expect_64bit = true)
// DLL exporting CreateInterface and Steam_BGetCallback.
bool IsValidWindowsSteamClientDll(const std::string& path, bool expect_64bit = false);

struct FetchSteamClientOptions {
    // Ordered CDN base URLs; empty uses DefaultSteamClientCdnUrls().
    std::vector<std::string> base_urls;
    std::string manifest_name = "steam_client_ubuntu12";
    std::string package_name = "bins_misc_ubuntu12";
    // Target cache folder; empty uses DefaultSteamClientCacheDir().
    std::string cache_dir;
    // When true, fails if legacycompat/steamclient64.dll is missing or invalid in the archive.
    bool require_64bit = false;
    // Progress callback: (bytes_done, bytes_total). Return false to cancel.
    std::function<bool(uint64_t done, uint64_t total)> progress;
};

struct FetchSteamClientResult {
    bool ok = false;
    bool cancelled = false;
    std::string dll32_path;
    std::string dll64_path;
    // Stable error code: "steam_client_offline", "bad_manifest", "bad_sha256",
    // "bad_zip", "invalid_dll", "write_error".
    std::string error_code;
    std::string detail;
};

// Downloads, verifies (SHA-256 + PE exports), and atomically installs steamclient.dll (and
// steamclient64.dll if present) into the cache folder.
FetchSteamClientResult FetchWindowsSteamClientDlls(const FetchSteamClientOptions& options = {});

} // namespace macky::steam_bridge
