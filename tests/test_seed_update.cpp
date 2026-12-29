// Signed seed packages without network: signature (valid / altered / wrong key), non-monotonic
// version, another exe, tampered files, idempotent union, and the publish -> download -> apply
// round trip with a fake HTTP getter.
#include "macky/ed25519.hpp"
#include "macky/pipeline_key.hpp"
#include "macky/seed_update.hpp"
#include "macky/shared_cache.hpp"

#include <unistd.h>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

namespace fs = std::filesystem;
using namespace macky;

static std::string Slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
static void Put(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc) << s;
}
static std::string KeyLine(uint32_t seed) {
    PipelineKey k;
    k.vertex_shader = 0x1000 + seed;
    k.pixel_shader = 0x2000 + seed;
    k.attr_count = 1;
    k.stream_mask = 1;
    k.strides[0] = 16;
    k.color_formats[0] = 80;
    k.write_mask = 0xF;
    k.sample_count = 1;
    NormalizePipelineKey(&k);
    return FormatPipelineKey(k);
}
static const char* kSeedHex = "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb"; // RFC 8032 test key, not a real one
static const char* kOtherHex = "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60";
static std::string PubOf(const char* seed_hex) {
    ed25519::Seed s;
    ed25519::FromHex(seed_hex, s.data(), 32);
    const auto pk = ed25519::PublicKeyFromSeed(s);
    return ed25519::ToHex(pk.data(), 32);
}

int main() {
    const fs::path root = fs::temp_directory_path() / ("macky_seed_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    const std::string sha(64, 'e');

    seed::Config cfg;
    cfg.game_id = "juego-x";
    cfg.exe_sha256 = sha;
    cfg.state_dir = (root / "state").string();
    cfg.shader_cache_dir = (root / "shaders").string();
    cfg.coverage_dir = (root / "cov").string();
    cfg.public_key_hex = PubOf(kSeedHex);

    const std::string pso = KeyLine(1) + "\n" + KeyLine(2) + "\n";
    std::string bits(32, '\0');
    bits[1] = char(0x05);
    const std::string edges = "call 401000 402000\nret 3 4\n";
    std::string err;
    auto pkg = seed::BuildPackage("juego-x", sha, 100, "2026-12-01", pso, bits, edges, kSeedHex, &err);
    assert(!pkg.empty() && pkg.size() == 5);

    // Disabled without a public key.
    {
        seed::Config off = cfg;
        off.public_key_hex.clear();
        assert(seed::ApplyPackage(off, pkg).status == seed::Status::Disabled);
    }
    // Wrong key / altered version.json / altered signature are rejected and write nothing.
    {
        seed::Config wrong = cfg;
        wrong.public_key_hex = PubOf(kOtherHex);
        assert(seed::ApplyPackage(wrong, pkg).status == seed::Status::Rejected);
        auto altered = pkg;
        altered["version.json"][altered["version.json"].find("100")] = '9';
        assert(seed::ApplyPackage(cfg, altered).status == seed::Status::Rejected);
        auto badsig = pkg;
        badsig["version.json.sig"][3] = badsig["version.json.sig"][3] == '0' ? '1' : '0';
        assert(seed::ApplyPackage(cfg, badsig).status == seed::Status::Rejected);
        assert(!fs::exists(root));
    }
    // Direct3D 12: its own file in the package and its own list on disk; an odd line rejects the whole package.
    {
        const std::string line = "D1\tc\t7f095635092c44f3,0,0,0,0\tc806c0987d674584\t1\te81ed61894bf2fd7";
        auto d12 = seed::BuildPackage("juego-x", sha, 100, "2026-12-01", "", "", "", kSeedHex, &err, line + "\nD1\tg\tjunk\n");
        assert(d12.size() == 3 && d12.count("pso_list_d3d12.tsv") && d12["pso_list_d3d12.tsv"].find("junk") == std::string::npos);
        seed::Config c12 = cfg;
        c12.state_dir = (root / "state12").string();
        c12.shader_cache_dir = (root / "shaders12").string();
        c12.coverage_dir.clear();
        const seed::Result r12 = seed::ApplyPackage(c12, d12);
        assert(r12.status == seed::Status::Applied && r12.pso_added == 1 && !r12.recompile);
        assert(Slurp(root / "shaders12/pso_user_d3d12.tsv").find(line + "\n") != std::string::npos && !fs::exists(root / "shaders12/pso_user.tsv"));
        // What came from a seed is never sent back.
        shared_cache::Options t;
        t.game_id = "juego-x";
        t.state_dir = c12.state_dir;
        t.shader_cache_dir = c12.shader_cache_dir;
        assert(!shared_cache::BuildChunk(t, sha, nullptr));
        fs::remove_all(root);
    }
    // Another exe is rejected; another game too.
    {
        seed::Config other = cfg;
        other.exe_sha256 = std::string(64, 'f');
        assert(seed::ApplyPackage(other, pkg).status == seed::Status::Rejected);
        other = cfg;
        other.game_id = "otro";
        assert(seed::ApplyPackage(other, pkg).status == seed::Status::Rejected);
    }
    // A file changed after signing (sha mismatch), a missing file, and an invalid P2 line signed by a valid key.
    {
        auto tampered = pkg;
        tampered["pso_manifest.tsv"] += KeyLine(9) + "\n";
        assert(seed::ApplyPackage(cfg, tampered).status == seed::Status::Rejected);
        auto missing = pkg;
        missing.erase("exec.bin.gz");
        assert(seed::ApplyPackage(cfg, missing).status == seed::Status::Rejected);
        auto bad_pso = seed::BuildPackage("juego-x", sha, 101, "2026-12-01", pso, bits, edges, kSeedHex, &err);
        // BuildPackage drops invalid lines, so forge the package by hand: signed version.json over a bad list.
        std::string bad_list = "P2\tbasura\n";
        auto forged = bad_pso;
        forged["pso_manifest.tsv"] = bad_list;
        assert(seed::ApplyPackage(cfg, forged).status == seed::Status::Rejected); // sha256 mismatch
        assert(!fs::exists(root));
    }

    // Valid: applied; PSO lines appended, coverage merged, recompile flag, version stored.
    seed::Result r = seed::ApplyPackage(cfg, pkg);
    assert(r.status == seed::Status::Applied && r.pso_added == 2 && r.addrs_added == 2 && r.edges_added == 2 && r.recompile);
    assert(seed::LocalVersion(cfg.state_dir) == 100 && seed::RecompileFlagSet(cfg.state_dir));
    const std::string list = Slurp(fs::path(cfg.shader_cache_dir) / "pso_user.tsv");
    assert(list.find(KeyLine(1)) != std::string::npos && list.find(KeyLine(2)) != std::string::npos);
    assert(Slurp(fs::path(cfg.coverage_dir) / "exec.bin")[1] == char(0x05));
    assert(Slurp(fs::path(cfg.coverage_dir) / "edges.txt") == edges);
    // Same version again: up to date. Lower version: rejected (rollback).
    assert(seed::ApplyPackage(cfg, pkg).status == seed::Status::UpToDate);
    auto older = seed::BuildPackage("juego-x", sha, 99, "2026-11-30", pso, bits, edges, kSeedHex, &err);
    r = seed::ApplyPackage(cfg, older);
    assert(r.status == seed::Status::Rejected && r.message.find("monoton") != std::string::npos);
    // Idempotent union: a newer version with the same content adds nothing and leaves files identical.
    const std::string list_before = list, cov_before = Slurp(fs::path(cfg.coverage_dir) / "exec.bin");
    seed::ClearRecompileFlag(cfg.state_dir);
    auto newer = seed::BuildPackage("juego-x", sha, 101, "2026-12-02", pso, bits, edges, kSeedHex, &err);
    r = seed::ApplyPackage(cfg, newer);
    assert(r.status == seed::Status::Applied && r.pso_added == 0 && r.addrs_added == 0 && r.edges_added == 0 && !r.recompile);
    assert(Slurp(fs::path(cfg.shader_cache_dir) / "pso_user.tsv") == list_before && Slurp(fs::path(cfg.coverage_dir) / "exec.bin") == cov_before);
    assert(!seed::RecompileFlagSet(cfg.state_dir));
    // A later version with more: only the new part is added, existing local progress is kept.
    Put(fs::path(cfg.coverage_dir) / "exec.bin", [&] { std::string b = cov_before; b[5] = char(0x40); return b; }());
    std::string bits2 = bits;
    bits2[2] = char(0x01);
    auto more = seed::BuildPackage("juego-x", sha, 102, "2026-12-03", pso + KeyLine(3) + "\n", bits2, edges + "br 7 8\n", kSeedHex, &err);
    r = seed::ApplyPackage(cfg, more);
    assert(r.status == seed::Status::Applied && r.pso_added == 1 && r.addrs_added == 1 && r.edges_added == 1 && r.recompile);
    assert(Slurp(fs::path(cfg.coverage_dir) / "exec.bin")[5] == char(0x40));

    // Seeded data is "already known": the shared cache uploads none of it.
    {
        shared_cache::Options t;
        t.game_id = "juego-x";
        t.state_dir = cfg.state_dir;
        t.shader_cache_dir = cfg.shader_cache_dir;
        t.coverage_dir = cfg.coverage_dir;
        t.endpoint_url = "https://t.example";
        shared_cache::WriteConsent(t.state_dir, true);
        std::string body;
        auto st = shared_cache::RunUpload(t, sha, [&](const std::string& b, double) { body = b; return shared_cache::SendResult::Sent; });
        // Only the locally recorded bit (byte 5) is new; every seed pipeline and edge is not.
        assert(st.pso_lines == 0 && st.edges == 0 && st.addrs == 1);
    }

    // The address: the release the daily import publishes (tag seed-<sha12>), and any other base URL.
    {
        const std::string exe = "94ca5098cc5d715d883304e6850d4ab043c47cc4c142dbfa85f82edb37d44cb0";
        assert(seed::ExpandSeedUrl(seed::kGitHubSeedUrl, "sims2-mac", exe) == "https://github.com/MackyGames/sims2-mac/releases/download/seed-94ca5098cc5d/");
        assert(seed::ExpandSeedUrl("http://localhost:8787/v1/seed/{game_id}/{exe_sha256}", "g", exe) == "http://localhost:8787/v1/seed/g/" + exe + "/");
        assert(seed::ExpandSeedUrl("https://s.example/fixed/", "g", exe) == "https://s.example/fixed/");
        assert(seed::ExpandSeedUrl("", "g", exe).empty());
    }

    // Round trip with a fake getter (no network): Update downloads, verifies and applies; errors are kept quiet.
    {
        seed::Config c2 = cfg;
        c2.state_dir = (root / "state2").string();
        c2.shader_cache_dir = (root / "shaders2").string();
        c2.coverage_dir = (root / "cov2").string();
        c2.base_url = "https://seed.example/v1/seed/juego-x/" + sha + "/";
        int gets = 0;
        auto getter = [&](const std::string& url, std::string* body) {
            ++gets;
            if (url.rfind(c2.base_url, 0) != 0) return false;
            const auto it = more.find(url.substr(c2.base_url.size()));
            if (it == more.end()) return false;
            *body = it->second;
            return true;
        };
        r = seed::Update(c2, getter);
        assert(r.status == seed::Status::Applied && r.version == 102 && r.pso_added == 3);
        gets = 0;
        r = seed::Update(c2, getter);
        assert(r.status == seed::Status::UpToDate && gets == 2); // only version.json and its signature
        r = seed::Update(c2, [](const std::string&, std::string*) { return false; });
        assert(r.status == seed::Status::NetworkError);
        // A getter that serves a tampered file is rejected and the local version does not move.
        seed::Config c3 = cfg;
        c3.state_dir = (root / "state3").string();
        c3.shader_cache_dir = (root / "shaders3").string();
        c3.coverage_dir = (root / "cov3").string();
        c3.base_url = c2.base_url;
        r = seed::Update(c3, [&](const std::string& url, std::string* body) {
            if (!getter(url, body)) return false;
            if (url.find("exec.bin.gz") != std::string::npos) (*body)[body->size() / 2] ^= 0x55;
            return true;
        });
        assert(r.status == seed::Status::Rejected && seed::LocalVersion(c3.state_dir) == 0 && !fs::exists(c3.shader_cache_dir));
    }

    fs::remove_all(root);
    std::cout << "seed_update ok\n";
    return 0;
}
