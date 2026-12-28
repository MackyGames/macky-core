// Diagnostic export without UI: the zip's content built from a temporary folder, the zip itself,
// the log sanitizer and the exe hash. Never touches the user's real caches.
#include "macky/diag_export.hpp"
#include "macky/pipeline_key.hpp"

#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>

namespace fs = std::filesystem;
using namespace macky::diag;

static std::string Slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
static void Put(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
static macky::PipelineKey Key(uint32_t seed) {
    macky::PipelineKey k;
    k.vertex_shader = 0x1000 + seed;
    k.pixel_shader = 0x2000 + seed;
    k.attr_count = 1;
    k.attrs[0] = 0;
    k.stream_mask = 1;
    k.strides[0] = 16;
    k.color_formats[0] = 80;
    k.write_mask = 0xF;
    k.sample_count = 1;
    macky::NormalizePipelineKey(&k);
    return k;
}

int main() {
    // SHA-256 of "abc" (FIPS 180-2 test vector).
    const fs::path root = fs::temp_directory_path() / ("macky_diag_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    Put(root / "game/exe.bin", "abc");
    assert(Sha256File((root / "game/exe.bin").string()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(Sha256File((root / "game/nope").string()).empty());

    // Log sanitizer: paths with the user name, volumes, user name alone, e-mail; keeps the last lines.
    {
        const std::string log =
            "old line 1\nold line 2\n"
            "loading /Users/maria.perez/Library/Application Support/MackyGames/x.cfg ok\n"
            "root=/Users/maria.perez\n"
            "vol /Volumes/Disco de Maria/Games/exe at /Users/Shared/foo\n"
            "hello maria.perez from maria@example.com.\n"
            "native at /Users/maria.perez/Documents\n";
        const std::string out = SanitizeLog(log, "/Users/maria.perez", "maria.perez", 5);
        assert(out.find("maria") == std::string::npos);
        assert(out.find("old line") == std::string::npos);       // trimmed to the last 5 lines
        assert(out.find("~/Library/Application Support/MackyGames/x.cfg ok") != std::string::npos);
        assert(out.find("root=~\n") != std::string::npos);
        assert(out.find("/Volumes/<volume>/Games/exe at ~/foo") != std::string::npos);
        assert(out.find("<email>.") != std::string::npos);
        assert(out.find("Users/") == std::string::npos);
    }

    {   // An address keeps its place and loses what may be a sign-in.
        const std::string out = SanitizeLog("open https://login.example.com/auth?code=SECRET&state=1 now\nsee https://a.b/c#token=SECRET\nplain https://a.b/c ok\n", "/Users/x", "xyz", 10);
        assert(out == "open https://login.example.com/auth?<removed> now\nsee https://a.b/c?<removed>\nplain https://a.b/c ok\n");
    }

    // Content of the zip.
    {
        const macky::PsoListStats unused{};
        (void)unused;
        std::string pso = macky::FormatPipelineKey(Key(1)) + "\n" + macky::FormatPipelineKey(Key(2)) + "\n" +
                          macky::FormatPipelineKey(Key(1)) + "\n" + "P2\tdamaged line\n" + "# comment\n";
        Put(root / "cache/pso_user.tsv", pso);
        Put(root / "cov/exec.bin", std::string("\xff\x01\x00\x80", 4)); // 8 + 1 + 0 + 1 = 10 bits
        Put(root / "cov/edges.txt", "call 401000 402000\nret 402010 401005\n");
        Put(root / "game.log", "start /Users/pepe/Library/x\n");
        Options o;
        o.app_name = "Test Game";
        o.app_version = "9.9";
        o.core_version = "abc1234";
        o.exe_path = (root / "game/exe.bin").string();
        o.shader_cache_dir = (root / "cache").string();
        o.coverage_dir = (root / "cov").string();
        o.log_path = (root / "game.log").string();
        o.home_dir = "/Users/pepe";
        o.user_name = "pepe";
        o.gpu_name = "Test GPU";
        o.extra_info = {{"game", "test"}};

        const fs::path dir = root / "bundle";
        const BundleResult r = BuildBundle(o, dir.string());
        assert(r.ok);
        assert(r.pso_keys == 2 && r.pso_corrupt == 1);
        assert(r.coverage_instructions == 10 && r.coverage_edges == 2 && r.has_log);
        assert(r.files.front() == "info.txt");
        const std::string info = Slurp(dir / "info.txt");
        assert(info.find("format=macky-diag-1\n") != std::string::npos);
        assert(info.find("exe_sha256=ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\n") != std::string::npos);
        assert(info.find("app_version=9.9\n") != std::string::npos && info.find("core_version=abc1234\n") != std::string::npos);
        assert(info.find("gpu=Test GPU\n") != std::string::npos && info.find("mac_model=") != std::string::npos);
        assert(info.find("macos=") != std::string::npos && info.find("game=test\n") != std::string::npos);
        // pso_user.tsv: only the two valid keys, normalized, no damaged line, no comment.
        const std::string out_pso = Slurp(dir / "pso_user.tsv");
        assert(out_pso.rfind("# macky pipeline seed list", 0) == 0 && out_pso.find("damaged") == std::string::npos);
        assert(out_pso.size() > out_pso.find('\n') &&
               out_pso.substr(out_pso.find('\n') + 1) == macky::FormatPipelineKey(Key(1)) + "\n" + macky::FormatPipelineKey(Key(2)) + "\n");
        assert(Slurp(dir / "coverage/exec.bin") == std::string("\xff\x01\x00\x80", 4));
        assert(Slurp(dir / "coverage/edges.txt") == "call 401000 402000\nret 402010 401005\n");
        assert(Slurp(dir / "log.txt") == "start ~/Library/x\n");

        // The zip: structure checked with the system unzip (only if present).
        const fs::path zip = root / "out.zip";
        const BundleResult rz = BuildZip(o, zip.string());
        assert(rz.ok && fs::exists(zip));
        if (std::system("command -v unzip >/dev/null 2>&1") == 0) {
            const std::string cmd = "unzip -t '" + zip.string() + "' >/dev/null 2>&1";
            assert(std::system(cmd.c_str()) == 0);
            const std::string list = "unzip -Z1 '" + zip.string() + "' > '" + (root / "list.txt").string() + "'";
            assert(std::system(list.c_str()) == 0);
            assert(Slurp(root / "list.txt") == "info.txt\npso_user.tsv\ncoverage/exec.bin\ncoverage/edges.txt\nlog.txt\n");
            const std::string cat = "unzip -p '" + zip.string() + "' coverage/exec.bin > '" + (root / "exec.out").string() + "'";
            assert(std::system(cat.c_str()) == 0);
            assert(Slurp(root / "exec.out") == std::string("\xff\x01\x00\x80", 4));
        }
    }

    // Nothing to send, or no exe: refused with a reason, no zip.
    {
        Options o;
        o.exe_path = (root / "game/exe.bin").string();
        o.shader_cache_dir = (root / "empty").string();
        o.coverage_dir = (root / "empty").string();
        const BundleResult r = BuildZip(o, (root / "none.zip").string());
        assert(!r.ok && !r.error.empty() && !fs::exists(root / "none.zip"));
        o.exe_path = (root / "game/missing.exe").string();
        assert(!BuildBundle(o, (root / "b2").string()).ok);
    }

    // A bundle with only coverage (no pipelines yet) is fine.
    {
        Options o;
        o.exe_path = (root / "game/exe.bin").string();
        o.coverage_dir = (root / "cov").string();
        const BundleResult r = BuildBundle(o, (root / "b3").string());
        assert(r.ok && r.pso_keys == 0 && !fs::exists(root / "b3/pso_user.tsv") && !r.has_log);
    }

    fs::remove_all(root);
    std::cout << "diag_export: ok\n";
    return 0;
}
