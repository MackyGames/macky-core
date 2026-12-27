// Checking the player's copy (macky/copy_check.hpp) over a synthetic Steam library: a missing copy, a version we do not
// support, a disk without room, an update of the store.
#include "macky/copy_check.hpp"
#include "macky/prepare.hpp"

#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
using namespace macky;
using copies::State;

namespace {

void Write(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
void Manifest(const fs::path& steam, const std::string& build, int flags) {
    Write(steam / "steamapps/appmanifest_77.acf", "\"AppState\"\n{\n\"appid\" \"77\"\n\"name\" \"Game\"\n\"StateFlags\" \"" + std::to_string(flags) +
                                                      "\"\n\"installdir\" \"Game\"\n\"buildid\" \"" + build + "\"\n}\n");
}

}  // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / ("macky_copy_" + std::to_string(::getpid())), steam = tmp / "steam", game = steam / "steamapps/common/Game";
    copies::Rules rules;
    rules.exe = "game.exe";
    rules.needed = {"sound.dll"};
    rules.steam_app = 77;
    const auto look = [&] { return copies::FindInSteam(rules, steam.string()); };
    fs::create_directories(steam / "steamapps");
    assert(look().state == State::Missing);

    Manifest(steam, "200", 4);
    Write(game / "game.exe", "version 200");
    auto r = look();
    assert(r.state == State::Incomplete && r.detail == "sound.dll");
    Write(game / "sound.dll", "s");
    assert(look().state == State::Ok);  // no list of versions: any
    const std::string sha = prepare::Sha256Hex("version 200");
    rules.versions = copies::ParseVersions("# tested\n" + sha + " steam game.exe  # build=200\nnot a line\n");
    assert(rules.versions.size() == 1 && rules.versions[0].store_build == 200);
    r = look();
    assert(r.state == State::Ok && r.exe_sha256 == sha && r.store_build == 200 && fs::equivalent(r.root, game));

    Write(game / "game.exe", "version 150");
    Manifest(steam, "150", 4);
    assert(look().state == State::TooOld);
    Manifest(steam, "300", 4);
    assert(look().state == State::TooNew);
    Manifest(steam, "300", 1026);
    assert(look().state == State::Updating);
    assert(copies::Check(game.string(), rules).state == State::Unsupported);  // brought by hand: nothing says which is newer

    // Room is added up per disk.
    const auto free = [](const std::string&) { return uint64_t{100}; };
    assert(copies::CheckSpace({{tmp.string(), 60}}, free).missing == 0);
    const auto s = copies::CheckSpace({{tmp.string(), 60}, {(tmp / "not/there/yet").string(), 70}}, free);
    assert(s.missing == 30 && !s.path.empty());

    // As a step: it fails with its code, passes when the copy is right, and a store update makes it pending again.
    Write(game / "game.exe", "version 200");
    Manifest(steam, "200", 4);
    uint64_t bytes = UINT64_MAX / 4;
    int later = 0;
    std::FILE* null = std::fopen("/dev/null", "w");
    steps::Writer out(null);
    steps::StepList list((tmp / "prepare").string());
    list.Add(copies::InPlaceStep(look, [&] { return std::vector<copies::Need>{{tmp.string(), bytes}}; }));
    list.Add({"later", [&] { return look().exe_sha256; }, {}, [&](const steps::Report&) { return ++later, steps::StepEnd::Ok(); }});
    assert(list.Run(out) == steps::RunEnd::Failed && later == 0);  // no room
    bytes = 1;
    assert(list.Run(out) == steps::RunEnd::Ready && later == 1 && list.Pending().empty());
    bytes = UINT64_MAX / 4;
    assert(list.Run(out) == steps::RunEnd::Ready && later == 1);   // ready: room is not asked for again
    Write(game / "game.exe", "version 300");
    Manifest(steam, "300", 4);
    assert(list.Run(out) == steps::RunEnd::Failed && later == 1);
    std::fclose(null);
    fs::remove_all(tmp);
    std::puts("[test_copy_check] OK");
    return 0;
}
