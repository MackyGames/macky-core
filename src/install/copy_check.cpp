#include "macky/copy_check.hpp"

#include "macky/install.hpp"
#include "macky/prepare.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <sstream>

namespace fs = std::filesystem;

namespace macky::copies {

std::vector<Version> ParseVersions(const std::string& text) {
    std::vector<Version> all;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        const size_t end = line.find_first_of(" \t#\r");
        const std::string sha = line.substr(0, end);
        if (sha.size() != 64 || sha.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
        const size_t build = line.find("build=");
        all.push_back({sha, build == std::string::npos ? 0 : std::strtoull(line.c_str() + build + 6, nullptr, 10)});
    }
    return all;
}

const char* StateName(State s) {
    switch (s) {
        case State::Ok: return "ok";
        case State::Missing: return "copy_missing";
        case State::Incomplete: return "copy_incomplete";
        case State::Updating: return "copy_updating";
        case State::TooOld: return "copy_too_old";
        case State::TooNew: return "copy_too_new";
        case State::Unsupported: return "copy_unsupported";
    }
    return "?";
}

Report Check(const std::string& root, const Rules& rules, const sources::SteamApp* steam) {
    Report r;
    r.root = root;
    if (steam) r.store_build = std::strtoull(steam->build_id.c_str(), nullptr, 10);
    std::error_code ec;
    if (steam && !steam->fully_installed) return r.state = State::Updating, r;
    if (root.empty() || !fs::is_regular_file(root + "/" + rules.exe, ec)) return r;
    for (const auto& file : rules.needed)
        if (!fs::exists(root + "/" + file, ec)) return r.state = State::Incomplete, r.detail = file, r;
    r.exe_sha256 = prepare::Sha256FileHex(root + "/" + rules.exe);
    if (r.exe_sha256.empty()) return r;  // it cannot be read
    uint64_t newest = 0;
    for (const auto& v : rules.versions) {
        if (v.exe_sha256 == r.exe_sha256) return r.state = State::Ok, r;
        newest = std::max(newest, v.store_build);
    }
    r.state = rules.versions.empty()                                ? State::Ok
              : r.store_build && newest && r.store_build > newest   ? State::TooNew
              : r.store_build && newest && r.store_build < newest   ? State::TooOld
                                                                    : State::Unsupported;
    return r;
}

Report FindInSteam(const Rules& rules, const std::string& steam_root) {
    sources::SteamApp app;
    if (!sources::FindSteamApp(sources::SteamLibraries(steam_root), rules.steam_app, app)) return {};
    return Check(app.install_dir, rules, &app);
}

Shortage CheckSpace(const std::vector<Need>& needs, const std::function<uint64_t(const std::string&)>& free) {
    struct Volume {
        std::string path;
        uint64_t need = 0;
    };
    std::map<dev_t, Volume> volumes;
    for (const auto& n : needs) {
        fs::path p = n.path;
        struct stat st {};
        while (::stat(p.c_str(), &st) != 0 && p.has_relative_path()) p = p.parent_path();
        Volume& v = volumes[st.st_dev];
        if (v.path.empty()) v.path = p.string();
        v.need += n.bytes;
    }
    for (const auto& [dev, v] : volumes) {
        const uint64_t have = free ? free(v.path) : install::FreeSpace(v.path);
        if (have < v.need) return {v.path, v.need - have};
    }
    return {};
}

steps::Step InPlaceStep(std::function<Report()> find, std::function<std::vector<Need>()> space) {
    steps::Step step;
    step.name = "copy";
    step.present = [find] { return find().state == State::Ok; };
    step.key = [find] { return find().exe_sha256; };
    step.run = [find, space](const steps::Report&) {
        const Report r = find();
        if (r.state != State::Ok) return steps::StepEnd::Fail(StateName(r.state), r.detail);
        if (space)
            if (const Shortage s = CheckSpace(space()); s.missing) return steps::StepEnd::Fail("no_space", std::to_string(s.missing / 1'000'000 + 1));
        return steps::StepEnd::Ok();
    };
    return step;
}

} // namespace macky::copies
