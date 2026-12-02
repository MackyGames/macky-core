// Shared cache without UI or network: consent file, install id, pipeline and coverage deltas,
// the retry queue (fake sender) and the body limits. Uses a temporary folder only.
#include "macky/pipeline_key.hpp"
#include "macky/shared_cache.hpp"

#include <unistd.h>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <sstream>

namespace fs = std::filesystem;
using namespace macky::shared_cache;

static std::string Slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
static void Put(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc) << s;
}
static std::string KeyLine(uint32_t seed) {
    macky::PipelineKey k;
    k.vertex_shader = 0x1000 + seed;
    k.pixel_shader = 0x2000 + seed;
    k.attr_count = 1;
    k.stream_mask = 1;
    k.strides[0] = 16;
    k.color_formats[0] = 80;
    k.write_mask = 0xF;
    k.sample_count = 1;
    macky::NormalizePipelineKey(&k);
    return macky::FormatPipelineKey(k);
}
static size_t Count(const std::string& hay, const std::string& needle) {
    size_t n = 0;
    for (size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + 1)) ++n;
    return n;
}

int main() {
    const fs::path root = fs::temp_directory_path() / ("macky_shared_cache_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    const std::string sha(64, 'c');

    Options o;
    o.game_id = "juego-x";
    o.app_version = "1.2.3";
    o.state_dir = (root / "state").string();
    o.shader_cache_dir = (root / "shaders").string();
    o.coverage_dir = (root / "cov").string();
    o.endpoint_url = "https://t.example";

    // ---- consent (no UI): unknown -> yes -> no, install id stable and anonymous ----
    assert(ReadConsent(o.state_dir) == Consent::Unknown);
    assert(WriteConsent(o.state_dir, true));
    assert(ReadConsent(o.state_dir) == Consent::Yes);
    const std::string id = InstallId(o.state_dir);
    assert(std::regex_match(id, std::regex("^[0-9a-f]{32}$")));
    assert(WriteConsent(o.state_dir, false));
    assert(ReadConsent(o.state_dir) == Consent::No);
    assert(InstallId(o.state_dir) == id); // consent changes keep the id
    assert(Slurp(fs::path(o.state_dir) / "cache_compartida.cfg").find("/Users") == std::string::npos);

    int sends = 0;
    Sender never = [&](const std::string&, double) { ++sends; return SendResult::Sent; };
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", "# header\n" + KeyLine(1) + "\n" + KeyLine(2) + "\n");
    // Without consent nothing is built nor sent.
    assert(RunUpload(o, sha, never).chunks_built == 0 && sends == 0);
    assert(QueuedFiles(o.state_dir).empty());
    // Without an endpoint neither, even with consent.
    WriteConsent(o.state_dir, true);
    Options off = o;
    off.endpoint_url.clear();
    assert(RunUpload(off, sha, never).chunks_built == 0 && sends == 0);

    // ---- pso delta: only lines never sent; corrupt lines never leave ----
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", "# header\n" + KeyLine(1) + "\n" + KeyLine(2) + "\nP2\tcorrupta\n" + KeyLine(2) + "\n");
    std::string body;
    Sender capture = [&](const std::string& b, double) { body = b; ++sends; return SendResult::Sent; };
    RunStats st = RunUpload(o, sha, capture);
    assert(st.chunks_built == 1 && st.sent == 1 && st.still_queued == 0 && st.pso_lines == 2);
    assert(Count(body, "P2\\t") == 2);
    assert(body.find("corrupta") == std::string::npos);
    assert(body.find("\"game_id\":\"juego-x\"") != std::string::npos);
    assert(body.find("\"install_id\":\"" + id + "\"") != std::string::npos);
    assert(body.find("\"cov\"") == std::string::npos);
    assert(body.find("/Users") == std::string::npos && body.find(root.string()) == std::string::npos); // no paths
    // Nothing new -> nothing sent.
    sends = 0;
    assert(RunUpload(o, sha, capture).chunks_built == 0 && sends == 0);
    // One new line -> exactly that one.
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", Slurp(fs::path(o.shader_cache_dir) / "pso_user.tsv") + KeyLine(3) + "\n");
    st = RunUpload(o, sha, capture);
    assert(st.pso_lines == 1 && Count(body, "P2\\t") == 1 && body.find("\\t") != std::string::npos);

    // ---- coverage delta: new addresses and edges only, compressed ----
    std::string bits(64, '\0'); // 512 addresses
    bits[0] = char(0x03);
    bits[10] = char(0x80);
    Put(fs::path(o.coverage_dir) / "exec.bin", bits);
    Put(fs::path(o.coverage_dir) / "edges.txt", "call 401000 402000\nbr 1 2\nmalo\n");
    st = RunUpload(o, sha, capture);
    assert(st.chunks_built == 1 && st.addrs == 3 && st.edges == 2);
    assert(body.find("\"image_size\":512") != std::string::npos && body.find("\"pso\"") == std::string::npos);
    // Same coverage again: nothing. One more bit and edge: only those.
    sends = 0;
    assert(RunUpload(o, sha, capture).chunks_built == 0);
    bits[0] = char(0x07);
    Put(fs::path(o.coverage_dir) / "exec.bin", bits);
    Put(fs::path(o.coverage_dir) / "edges.txt", "call 401000 402000\nbr 1 2\nret 5 6\n");
    st = RunUpload(o, sha, capture);
    assert(st.addrs == 1 && st.edges == 1);
    // Another exe hash starts its coverage baseline from zero.
    st = RunUpload(o, std::string(64, 'd'), capture);
    assert(st.addrs == 4 && st.edges == 3);

    // ---- retry queue: failures stay on disk and go out (oldest first) at the next exit ----
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", Slurp(fs::path(o.shader_cache_dir) / "pso_user.tsv") + KeyLine(4) + "\n");
    Sender fail = [&](const std::string&, double) { return SendResult::Retry; };
    st = RunUpload(o, sha, fail);
    assert(st.chunks_built == 1 && st.sent == 0 && st.still_queued == 1);
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", Slurp(fs::path(o.shader_cache_dir) / "pso_user.tsv") + KeyLine(5) + "\n");
    std::vector<std::string> order;
    Sender ok = [&](const std::string& b, double) { order.push_back(b); return SendResult::Sent; };
    st = RunUpload(o, sha, ok);
    assert(st.sent == 2 && st.still_queued == 0 && order.size() == 2);
    assert(order[0].find(KeyLine(4).substr(0, 20)) != std::string::npos || Count(order[0], "P2\\t") == 1);
    assert(Count(order[0], "\"v\"") == 1 && order[0] != order[1]);
    // A permanent rejection (Drop) is not resent.
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", Slurp(fs::path(o.shader_cache_dir) / "pso_user.tsv") + KeyLine(6) + "\n");
    Sender drop = [&](const std::string&, double) { return SendResult::Drop; };
    st = RunUpload(o, sha, drop);
    assert(st.dropped == 1 && st.still_queued == 0);
    // No new chunks pile up while the queue is full.
    Options small = o;
    small.max_queue_files = 1;
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", Slurp(fs::path(o.shader_cache_dir) / "pso_user.tsv") + KeyLine(7) + "\n");
    RunUpload(small, sha, fail);
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", Slurp(fs::path(o.shader_cache_dir) / "pso_user.tsv") + KeyLine(8) + "\n");
    st = RunUpload(small, sha, fail);
    assert(st.chunks_built == 0 && st.still_queued == 1);
    // An expired budget sends nothing and keeps the queue.
    Options none = small;
    none.budget_seconds = 0.0;
    sends = 0;
    st = RunUpload(none, sha, never);
    assert(sends == 0 && st.still_queued == 1);
    assert(std::string(st.stop_reason) == "presupuesto");
    st = RunUpload(small, sha, fail);
    assert(std::string(st.stop_reason) == "reintento");

    // ---- body limit: many lines are split into several chunks, each under the limit ----
    fs::remove_all(root / "state");
    WriteConsent(o.state_dir, true);
    fs::remove_all(root / "cov");
    std::string many = "";
    for (uint32_t i = 0; i < 1000; ++i) many += KeyLine(100 + i) + "\n";
    Put(fs::path(o.shader_cache_dir) / "pso_user.tsv", many);
    Options lim = o;
    lim.max_body_bytes = 20 * 1024;
    lim.max_chunks_per_exit = 100;
    lim.max_queue_files = 1000;
    size_t biggest = 0, total_lines = 0;
    Sender sizes = [&](const std::string& b, double) { biggest = std::max(biggest, b.size()); total_lines += Count(b, "P2\\t"); return SendResult::Sent; };
    st = RunUpload(lim, sha, sizes);
    assert(biggest <= lim.max_body_bytes && total_lines == 1000 && st.chunks_built > 3);
    assert(RunUpload(lim, sha, sizes).chunks_built == 0);

    fs::remove_all(root);
    std::cout << "shared_cache ok\n";
    return 0;
}
