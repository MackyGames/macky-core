#pragma once

// game_sources: finds the user's own copy of a Windows game on this Mac, for every MackyGames port.
//
// Three kinds of source, all read-only (nothing here writes, copies or launches anything):
//   - Steam: the Mac Steam client's libraryfolders.vdf lists every library (also the ones on external
//     disks) and each library's steamapps/appmanifest_<appid>.acf gives the install folder.
//   - Wine bottles (EA App, Origin, a disc install): CrossOver, Whisky, Sikarugir/Wineskin and bare
//     "Bottles" folders hold a Windows drive_c; the game passes the relative install paths it knows.
//   - Discs and disc images: mounted volumes under /Volumes that carry the game's marker files.
// Plus InspectExe, which says what wraps an exe (SteamStub, Origin OOA, SecuROM, SafeDisc) from its
// PE section table and entry point, and its SHA-256: the key the shared cache, the coverage map and
// the seeds already use. No DRM is decrypted, removed or bypassed here: identification only.
//
// Each game supplies its own data (app id, relative paths, markers, known hashes); this module
// carries no game data.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace macky::sources {

// ---- Valve KeyValues text (libraryfolders.vdf, appmanifest_*.acf) ----

struct KvNode {
    std::string value;                    // leaf value ("" for a block)
    std::map<std::string, KvNode> children; // block entries; keys compared as written
    bool is_block = false;
    const KvNode* Child(const std::string& key) const; // case-insensitive, nullptr if missing
    std::string Get(const std::string& key) const;     // leaf value of a child, "" if missing
};

// Parses quoted/unquoted tokens, nested { } blocks, // comments and \" \\ escapes. The result is a
// root block. false on unbalanced braces or a key without a value.
bool ParseKeyValues(const std::string& text, KvNode& root);

// ---- Steam ----

// ~/Library/Application Support/Steam (macOS client), or $MACKY_STEAM_ROOT when set (tests).
std::string DefaultSteamRoot();

// Library folders listed in <steam_root>/steamapps/libraryfolders.vdf (its "path" entries), the
// root itself first. Missing file: just the root if it exists.
std::vector<std::string> SteamLibraries(const std::string& steam_root);

struct SteamApp {
    uint32_t app_id = 0;
    std::string name;        // "name" of the manifest
    std::string library;     // library folder holding it
    std::string install_dir; // <library>/steamapps/common/<installdir>
    std::string build_id;
    bool fully_installed = false; // StateFlags has bit 4 (k_EAppStateFullyInstalled)
};

// Reads <library>/steamapps/appmanifest_<app_id>.acf in each library; first hit wins.
bool FindSteamApp(const std::vector<std::string>& libraries, uint32_t app_id, SteamApp& out);

// ---- Wine bottles ----

// drive_c folders of the bottles found on this Mac: CrossOver
// (~/Library/Application Support/CrossOver/Bottles/*), Whisky
// (~/Library/Containers/com.isaacmarovitz.Whisky/Bottles/*), Sikarugir/Wineskin wrappers in
// ~/Applications and /Applications (*.app/Contents/SharedSupport/prefix), ~/.wine, and any
// /Volumes/*/Bottles/* (bottles kept on an external disk). `extra_roots`: more bottle parents.
std::vector<std::string> FindBottleDriveCs(const std::vector<std::string>& extra_roots = {});

// For each drive_c and each relative path ("Program Files/EA Games/X" or "Program Files (x86)/..."),
// the existing folders.
std::vector<std::string> FindInBottles(const std::vector<std::string>& drive_cs, const std::vector<std::string>& relative_paths);

// ---- Discs / mounted images ----

// Mounted volumes (/Volumes/*, or $MACKY_VOLUMES_ROOT) whose root holds every marker
// (case-insensitive file names, e.g. {"autorun.inf", "Setup.exe"}).
std::vector<std::string> FindMountedVolumesWith(const std::vector<std::string>& markers);

// ---- Executables ----

enum class Protection {
    None,
    SteamStub,  // .bind section with the entry point inside it (Steam DRM wrapper)
    OriginOoa,  // .ooa section (Origin/EA App online activation, imports Core/Activation.dll)
    SecuRom,    // .securom section (SecuROM 7.x keeps its VM there)
    SafeDisc,   // stxt371 / stxt774 sections (SafeDisc 2-4)
    Unknown,    // entry point outside every code section the PE declares
};
const char* ProtectionName(Protection p);

struct ExeInfo {
    bool ok = false;           // a readable PE32/PE32+ file
    std::string error;
    std::string sha256;        // lower-case hex of the whole file
    uint64_t file_size = 0;
    uint16_t machine = 0;      // 0x14c i386, 0x8664 x64
    uint64_t image_base = 0;
    uint32_t entry_rva = 0;
    uint32_t size_of_image = 0;
    uint32_t timestamp = 0;    // COFF TimeDateStamp
    bool large_address_aware = false;
    bool dynamic_base = false;
    bool has_relocations = false;
    std::string entry_section; // name of the section holding the entry point
    std::vector<std::string> sections;
    std::vector<std::string> import_dlls; // as written in the import directory
    Protection protection = Protection::None;
};

// Reads only headers, section table and import directory (plus the whole file once for SHA-256).
ExeInfo InspectExe(const std::string& path);

} // namespace macky::sources
