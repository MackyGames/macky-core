// The app of a game (or MackyStore) updates itself, and MackyStore the ones it installed: it runs the helper that is
// inside each app. Nothing here is of one game. Guide: docs/app-update.md.
//
// A release is three files at the same address (Options::feed_url):
//   update.json       {"format":1,"bundle_id","version":"0.2.0","build":2,"zip":"Name.zip","size":N,"sha256":"..."}
//   update.json.sig   Ed25519 signature (128 hex) over the exact bytes of update.json (macky_seed app)
//   <zip>             the .app, packed with ditto
//
// Order: signature, that it is this app and a newer build, download (goes on from where it was cut), size and SHA-256,
// unpack next to the app, bundle identifier, build and code signature, and a start of the new one (`<app> --opens`)
// before it takes the place of the old one, in a single atomic swap. It starts again in its place; if it does not, the
// previous one comes back. The player's state is outside the app, so afterwards the step list repeats only what changed.
#pragma once

#include "macky/step_list.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace macky::update {

struct Release {
    std::string bundle_id, version, zip, sha256;
    uint64_t build = 0, size = 0;
};
// Strict: false with any field missing, of another type or out of range. `zip` is a plain file name.
bool ParseRelease(const std::string& json, Release* out);
std::string WriteRelease(const Release& r);

// Gives the bytes of `url` from `offset` on. `restarted`: the server sent the whole file, `offset` does not count.
// sink returns false to stop. False: the network failed or the server said no; what arrived stays.
using Sink = std::function<bool(const char* data, size_t size)>;
using Get = std::function<bool(const std::string& url, uint64_t offset, const std::function<void()>& restarted, const Sink& sink)>;
Get HttpGet();  // https only (http for this Mac's own address, for tests), nothing about the player is sent

enum class Channel { Stable, Beta };
Channel ChannelFromText(const std::string& text);
const char* ChannelName(Channel channel);
bool IsPrerelease(const std::string& app);
Channel DefaultChannel(const std::string& app);
Channel ReadChannel(const std::string& state_dir, Channel fallback = Channel::Stable);
bool WriteChannel(const std::string& state_dir, Channel channel);
bool Configured(const std::string& app);

struct Options {
    std::string app;             // the .app that is replaced
    std::string feed_url;        // ends in '/'; "" = no updates
    std::string beta_feed_url;   // ends in '/'; checked alongside feed_url when channel == Channel::Beta
    std::string public_key_hex;  // of the maintainers; "" = no updates
    std::string work_dir;        // <state>/update: the download in progress
    Channel channel = Channel::Stable;
    Get get = HttpGet();
    double start_timeout = 60;   // seconds the new app has for `--opens`
};
// The app's own MackyUpdateURL, MackyUpdateBetaURL and MackyUpdateKey (Info.plist), plus the saved channel in <state>.
Options OptionsOf(const std::string& app, const std::string& work_dir);

enum class Found { Newer, UpToDate, Off, Failed };  // Off: no address or key; Failed: no network or a bad signature
Found Look(const Options& o, Release* out, std::string* error = nullptr);

// Everything, as the one step "update". Errors: update_network, update_signature, no_space, not_writable,
// update_damaged, game_running, update_does_not_open (the previous version is back or never left).
steps::StepEnd Install(const Options& o, const steps::Report& report);

// The helper's commands: "update_check" says {"result":"update","version":"0.2.0","size":N} when there is a newer one;
// "update" installs it.
int CheckCommand(steps::Writer& out, const Options& o);
int InstallCommand(steps::Writer& out, const Options& o);

// The maintainers' side (macky_seed app): packs a signed .app into the three files of a release. "" = ok.
std::string Pack(const std::string& app, const std::string& private_seed_hex, const std::string& out_folder);

}  // namespace macky::update
