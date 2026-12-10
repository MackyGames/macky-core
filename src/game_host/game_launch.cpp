#include "macky/game_launch.hpp"

#include "macky/dev_console.hpp"
#include "macky/window_layer.hpp"

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/syslimits.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

namespace macky::game {
namespace {

std::string Trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t\r");
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r") - b + 1);
}

} // namespace

std::string HomeDir() {
    const char* home = std::getenv("HOME");
    return home ? std::string(home) : "/tmp";
}

std::string StateDir(const std::string& home, const std::string& game_id) {
    return home + "/Library/Application Support/MackyGames/" + game_id;
}

LaunchConfig ReadLaunchConfig(const std::string& path, const std::string& home) {
    LaunchConfig cfg;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = Trim(line.substr(0, eq));
        std::string value = Trim(line.substr(eq + 1));
        if (value.rfind("~/", 0) == 0) value = home + value.substr(1);
        if (key == "exe") cfg.exe = value;
        else if (key == "native_module") cfg.native_module = value;
        else if (key == "dev_console") cfg.dev_console = macky::devconsole::ParseFlag(value);
        else if (key == "coverage") cfg.coverage = macky::devconsole::ParseFlag(value);
        else if (key == "cache_url") cfg.cache_url = value;
        else if (key == "semilla_url") cfg.semilla_url = value;
        else if (key == "pantalla_completa") cfg.pantalla_completa = macky::ParseOnOff(value);
        else cfg.extra[key] = value;
    }
    return cfg;
}

void ApplyLaunchArgs(LaunchConfig& cfg, int argc, const char* const* argv) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--exe") == 0 && has_value) {
            cfg.exe = argv[++i];
        } else if (std::strcmp(a, "--native-module") == 0 && has_value) {
            cfg.native_module = argv[++i];
            if (cfg.native_module == "none") cfg.no_native_module = true;
        } else if (std::strcmp(a, "--no-native-module") == 0) {
            cfg.no_native_module = true;
        } else if (std::strcmp(a, "--no-prepare") == 0) {
            cfg.no_prepare = true;
        } else if (std::strcmp(a, "--max-steps") == 0 && has_value) {
            cfg.max_steps = std::strtoull(argv[++i], nullptr, 10);
        } else {
            cfg.unknown_args.emplace_back(a);
        }
    }
    if (cfg.no_native_module) cfg.native_module.clear(); // control run: ignore native_module= too
}

LaunchConfig ReadLaunch(const std::string& path, const std::string& home, int argc, const char* const* argv) {
    LaunchConfig cfg = ReadLaunchConfig(path, home);
    ApplyLaunchArgs(cfg, argc, argv);
    return cfg;
}

std::string PerExeName(const std::string& base, const std::string& ext, const std::string& exe_sha256) {
    if (exe_sha256.size() < 16) return base + ext;
    return base + "-" + exe_sha256.substr(0, 16) + ext;
}

bool WriteFileAtomic(const std::string& path, const std::string& data) {
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        off += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0 || ::close(fd) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    std::error_code ec;
    if (fs::exists(path, ec)) {
        fs::copy_file(path, path + ".bak", fs::copy_options::overwrite_existing, ec);
        if (ec) {
            ::unlink(tmp.c_str());
            return false;
        }
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

void RaiseOpenFileLimit(const std::string& log_tag) {
    rlimit rl{};
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        std::cerr << log_tag << " getrlimit(RLIMIT_NOFILE) failed: " << std::strerror(errno) << "\n";
        return;
    }
    const rlim_t before = rl.rlim_cur;
    const rlim_t target = std::min<rlim_t>(rl.rlim_max, 10240);
    if (target <= before) {
        std::cout << log_tag << " file descriptors: " << before << " (unchanged)\n";
        return;
    }
    rl.rlim_cur = target;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        // The kernel refuses rlim_cur above OPEN_MAX even when rlim_max is RLIM_INFINITY.
        rl.rlim_cur = std::min<rlim_t>(rl.rlim_max, OPEN_MAX);
        if (rl.rlim_cur <= before || setrlimit(RLIMIT_NOFILE, &rl) != 0) {
            std::cerr << log_tag << " could not raise RLIMIT_NOFILE from " << before << ": " << std::strerror(errno) << "\n";
            return;
        }
    }
    std::cout << log_tag << " file descriptors: " << before << " -> " << rl.rlim_cur << "\n";
}

} // namespace macky::game
