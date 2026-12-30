#include "macky/launcher_helper.hpp"

#include "macky/game_launch.hpp"
#include "macky/locale.hpp"
#include "macky/prepare.hpp"
#include "macky/steam_bridge/steamclient_fetch.hpp"
#include "macky/steam_bridge/steamclient_x86.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <thread>

extern char** environ;

namespace macky::helper {

int Texts(steps::Writer& out, const TextsOptions& o) {
    std::map<std::string, std::string> texts;
    // "es-MX" is read over "es": a variant only has to bring what it says differently.
    for (const std::string& code : {std::string("en"), o.language.substr(0, o.language.find('-')), o.language})
        for (const auto& folder : o.folders) {
            std::ifstream in(folder + "/" + code + ".strings", std::ios::binary);
            for (auto& [key, value] : locale::ParseStrings(std::string((std::istreambuf_iterator<char>(in)), {}))) texts[key] = value;
        }
    for (const auto& [key, value] : texts)
        for (const auto& prefix : o.prefixes)
            if (key.rfind(prefix, 0) == 0) out.Line(steps::Object().Text("result", "text").Text("key", key).Text("value", value));
    // Each language says "follow the system" by what macOS has today, so its name goes along.
    const std::string system = locale::Resolve(locale::SystemPreferredLanguages(), o.supported, "").code;
    out.Line(steps::Object().Text("result", "system_language").Text("name", locale::NativeName(system.empty() ? "en" : system)));
    for (const auto& code : o.supported)
        out.Line(steps::Object().Text("result", "language").Text("code", code).Text("name", locale::NativeName(code)));
    return out.Done("texts"), 0;
}

steps::Step ToolsStep() {
    steps::Step step;
    step.name = "tools";
    step.present = [] { return prepare::DetectToolchain().available; };
    step.run = [](const steps::Report&) {
        const auto tools = prepare::DetectToolchain();
        return tools.available ? steps::StepEnd::Ok() : steps::StepEnd::Fail("tools_missing", tools.why_not);
    };
    return step;
}

int InstallTools(steps::Writer& out) {
    if (!prepare::DetectToolchain().available && !prepare::RequestToolchainInstall()) return out.Failed("install_tools", "cannot_start"), 1;
    return out.Done("install_tools"), 0;
}

steps::Step SteamClientStep(bool require_64bit) {
    steps::Step step;
    step.name = "steam_client";
    step.present = [require_64bit] {
        if (steam_bridge::FindWindowsSteamClientDll().empty()) return false;
        if (require_64bit && steam_bridge::FindWindowsSteamClient64Dll().empty()) return false;
        return true;
    };
    step.run = [require_64bit](const steps::Report& report) {
        if (!steam_bridge::FindWindowsSteamClientDll().empty() &&
            (!require_64bit || !steam_bridge::FindWindowsSteamClient64Dll().empty())) {
            return steps::StepEnd::Ok();
        }
        steam_bridge::FetchSteamClientOptions opt;
        opt.require_64bit = require_64bit;
        opt.progress = [&](uint64_t done, uint64_t total) {
            if (steps::StopRequested()) return false;
            if (report && total > 0) report(done, total, "");
            return true;
        };
        const auto res = steam_bridge::FetchWindowsSteamClientDlls(opt);
        if (res.cancelled || steps::StopRequested()) return steps::StepEnd::Stop();
        if (!res.ok) return steps::StepEnd::Fail(res.error_code.empty() ? "steam_client_offline" : res.error_code, res.detail);
        return steps::StepEnd::Ok();
    };
    return step;
}

int RunProgram(const std::vector<std::string>& argv, const std::vector<std::string>& extra_env, const std::string& log,
               const std::function<void()>& tick) {
    std::vector<std::string> env;
    for (char** e = environ; *e; ++e) {
        const std::string name = std::string(*e).substr(0, std::string(*e).find('=') + 1);
        bool replaced = false;
        for (const auto& x : extra_env) replaced |= x.rfind(name, 0) == 0;
        if (!replaced) env.emplace_back(*e);
    }
    env.insert(env.end(), extra_env.begin(), extra_env.end());
    std::vector<char*> args, envp;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    for (const auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
    args.push_back(nullptr), envp.push_back(nullptr);

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&files, 1, log.empty() ? "/dev/null" : log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&files, 1, 2);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGTERM), sigaddset(&defaults, SIGINT);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_CLOEXEC_DEFAULT);
    pid_t pid = 0;
    const int failed = ::posix_spawn(&pid, args[0], &files, &attr, args.data(), envp.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&files);
    if (failed) return -1;

    using clock = std::chrono::steady_clock;
    clock::time_point asked{};
    for (;;) {
        int status = 0;
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (got < 0 && errno != EINTR) return -1;
        if (steps::StopRequested()) {
            if (asked == clock::time_point{}) asked = clock::now(), ::kill(-pid, SIGTERM);
            else if (clock::now() - asked > std::chrono::seconds(10)) ::kill(-pid, SIGKILL);
        }
        if (tick) tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

namespace {
std::map<std::string, std::string> Values(const std::string& state_dir) {
    std::map<std::string, std::string> all;
    std::ifstream in(state_dir + "/launcher.cfg");
    for (std::string line; std::getline(in, line);) {
        const size_t eq = line.find('=');
        if (!line.empty() && line[0] != '#' && eq != std::string::npos) all[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return all;
}
} // namespace

std::string Value(const std::string& state_dir, const std::string& key) {
    const auto all = Values(state_dir);
    const auto it = all.find(key);
    return it == all.end() ? "" : it->second;
}

bool SetValue(const std::string& state_dir, const std::string& key, const std::string& value) {
    std::error_code ec;
    std::filesystem::create_directories(state_dir, ec);
    auto all = Values(state_dir);
    all[key] = value.substr(0, value.find('\n'));
    std::string text = "# What the launcher remembers (MackyGames).\n";
    for (const auto& [k, v] : all) text += k + "=" + v + "\n";
    return game::WriteFileAtomic(state_dir + "/launcher.cfg", text);
}

int Report(steps::Writer& out, const diag::Options& o, const std::string& zip) {
    namespace fs = std::filesystem;
    if (!o.exe_path.empty() && diag::BuildZip(o, zip).ok) return out.Done("report"), 0;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / ("macky-report-" + std::to_string(::getpid()));
    fs::create_directories(dir, ec);
    std::ifstream in(o.log_path, std::ios::binary);
    const char* user = std::getenv("USER");
    std::ofstream(dir / "log.txt") << diag::SanitizeLog(std::string((std::istreambuf_iterator<char>(in)), {}), game::HomeDir(), user ? user : "", o.log_max_lines, diag::PrivateNames());
    std::ofstream info(dir / "info.txt");
    info << "app=" << o.app_name << "\ngpu=" << diag::DefaultGpuName() << "\n";
    for (const auto& [k, v] : o.extra_info) info << k << "=" << v << "\n";
    info.close();
    const int status = RunProgram({"/usr/bin/ditto", "-c", "-k", dir.string(), zip}, {}, "");
    fs::remove_all(dir, ec);
    if (status != 0) return out.Failed("report", "write_error"), 1;
    return out.Done("report"), 0;
}

} // namespace macky::helper
