// macky_seed: publishing tool for signed seed packages (include/macky/seed_update.hpp).
//   macky_seed keygen [<key-file>]                creates the private key (refuses to overwrite), prints the public key
//   macky_seed public-key [<key-file>]            prints the public key (64 hex) to paste into the game's Options
//   macky_seed publish --game <repo> --sha256 <exe> --out <dir> [--key <file>] [--version N]
//                                                 builds version.json(+.sig), pso_manifest.tsv, pso_list_d3d12.tsv, exec.bin.gz, edges.txt.gz from <repo>/data/
// The old Spanish names (clave-publica, publicar, --juego, --clave) are still accepted for one transition.
// The key file: --key, else $MACKY_SEED_KEY_FILE, else ~/Library/Application Support/MackyGames/keys/semilla.key.
// It lives OUTSIDE every repo (mode 0600) and is never committed.
#include "macky/ed25519.hpp"
#ifdef __APPLE__
#include "macky/app_update.hpp"
#endif
#include "macky/seed_update.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;
using namespace macky;

static bool Slurp(const fs::path& p, std::string* out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

static std::string DefaultKeyFile() {
    if (const char* e = std::getenv("MACKY_SEED_KEY_FILE"); e && *e) return e;
    const char* h = std::getenv("HOME");
    return std::string(h ? h : ".") + "/Library/Application Support/MackyGames/keys/semilla.key";
}

static bool LoadSeed(const std::string& path, ed25519::Seed* seed, std::string* hex) {
    std::string t;
    if (!Slurp(path, &t)) return false;
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
    *hex = t;
    return ed25519::FromHex(t, seed->data(), 32);
}

int main(int argc, char** argv) {
    if (argc < 2) { std::cerr << "usage: macky_seed keygen|public-key|publish|app ... (see the header of tools/seed.cpp)\n"; return 2; }
    std::string cmd = argv[1];
    if (cmd == "clave-publica") cmd = "public-key";  // old Spanish names, hidden aliases
    if (cmd == "publicar") cmd = "publish";
    auto opt = [&](const char* name, std::string def = "", const char* old_name = nullptr) {
        for (int i = 2; i + 1 < argc; ++i) {
            const std::string a = argv[i];
            if (a == name || (old_name && a == old_name)) return std::string(argv[i + 1]);
        }
        return def;
    };
    if (cmd == "keygen") {
        const std::string path = argc > 2 && argv[2][0] != '-' ? argv[2] : DefaultKeyFile();
        if (fs::exists(path)) { std::cerr << path << " already exists: not overwritten\n"; return 1; }
        ed25519::Seed seed;
        arc4random_buf(seed.data(), seed.size());
        fs::create_directories(fs::path(path).parent_path());
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) { std::perror("open"); return 1; }
        const std::string hex = ed25519::ToHex(seed.data(), 32) + "\n";
        if (::write(fd, hex.data(), hex.size()) != static_cast<ssize_t>(hex.size())) { ::close(fd); return 1; }
        ::close(fd);
        const auto pk = ed25519::PublicKeyFromSeed(seed);
        std::cout << "private key: " << path << " (0600, outside the repo; back it up)\npublic key: " << ed25519::ToHex(pk.data(), 32) << "\n";
        return 0;
    }
    if (cmd == "public-key") {
        const std::string path = argc > 2 && argv[2][0] != '-' ? argv[2] : DefaultKeyFile();
        ed25519::Seed seed;
        std::string hex;
        if (!LoadSeed(path, &seed, &hex)) { std::cerr << "could not read a valid key in " << path << "\n"; return 1; }
        const auto pk = ed25519::PublicKeyFromSeed(seed);
        std::cout << ed25519::ToHex(pk.data(), 32) << "\n";
        return 0;
    }
    if (cmd == "publish") {
        const std::string repo = opt("--game", "", "--juego"), sha = opt("--sha256"), out = opt("--out");
        if (repo.empty() || sha.empty() || out.empty()) { std::cerr << "missing --game, --sha256 or --out\n"; return 2; }
        ed25519::Seed seed;
        std::string hex;
        const std::string key = opt("--key", DefaultKeyFile(), "--clave");
        if (!LoadSeed(key, &seed, &hex)) { std::cerr << "could not read a valid key in " << key << "\n"; return 1; }
        std::string pso, pso_d3d12, bits, edges;
        Slurp(fs::path(repo) / "data" / seed::kPsoFile, &pso);
        Slurp(fs::path(repo) / "data" / seed::kPsoD3D12File, &pso_d3d12);
        Slurp(fs::path(repo) / "data/coverage" / sha / "exec.bin", &bits);
        Slurp(fs::path(repo) / "data/coverage" / sha / "edges.txt", &edges);
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        gmtime_r(&now, &tm);
        char stamp[16], date[16];
        std::strftime(stamp, sizeof(stamp), "%Y%m%d%H%M", &tm);
        std::strftime(date, sizeof(date), "%Y-%m-%d", &tm);
        const uint64_t version = std::strtoull(opt("--version", stamp).c_str(), nullptr, 10);
        std::string err;
        const auto files = seed::BuildPackage(fs::path(repo).filename().string(), sha, version, date, pso, bits, edges, hex, &err, pso_d3d12);
        if (files.empty()) { std::cerr << "error: " << err << "\n"; return 1; }
        fs::create_directories(out);
        for (const auto& [name, data] : files) {
            std::ofstream f(fs::path(out) / name, std::ios::binary | std::ios::trunc);
            f.write(data.data(), static_cast<std::streamsize>(data.size()));
            std::cout << name << " (" << data.size() << " bytes)\n";
        }
        std::cout << "version " << version << " ready in " << out << "\n";
        return 0;
    }
#ifdef __APPLE__ // an app is packed and signed on a Mac; the seed tools also build on Linux
    if (cmd == "app") {
        const std::string app = argc > 2 ? argv[2] : "", out = opt("--out"), key = opt("--key", DefaultKeyFile());
        ed25519::Seed seed;
        std::string hex;
        if (app.empty() || out.empty()) { std::cerr << "usage: macky_seed app <Name.app> --out <folder> [--key <file>]\n"; return 2; }
        if (!LoadSeed(key, &seed, &hex)) { std::cerr << "could not read a valid key in " << key << "\n"; return 1; }
        const std::string error = macky::update::Pack(app, hex, out);
        if (!error.empty()) { std::cerr << "error: " << error << "\n"; return 1; }
        std::cout << "update.json, its signature and the .zip are in " << out << "\n";
        return 0;
    }
#endif
    std::cerr << "unknown command: " << cmd << "\n";
    return 2;
}
