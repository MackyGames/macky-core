// Shared cache without UI or network: consent file, install id, pipeline and coverage deltas,
// the retry queue (fake sender) and the body limits. Uses a temporary folder only.
#include "macky/d3d12/d3d12_pso_key.hpp"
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

// Real lines of Age of Mythology: Retold; the Worker's test validates the same two (infra/cache-worker/test/upload.test.ts).
static const char* const kD3D12Graphics =
    "D1\tg\t3e7351d949fb8d9c,1573ea3e96afa102,84d056afb804df0f,d8887d47ea804fea,0\tc806c0987d674584\t0.4.0.0.0.0.0.0.0.0.0.37.1.0.ffffffff.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.3.3.0.fffffffa.0.c0000000.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.6.7808e88a.0.6.0.0.0.0.3c329992.0.6.0.c.0.0.e7c308f8.0.1c.0.18.0.0.e7c308f8.1.1c.0.1c.0.0.bc45413.0.10.0.20.0.0.bc45413.1.10.0.28\tba9d311443e56486";
static const char* const kD3D12Compute = "D1\tc\t7f095635092c44f3,0,0,0,0\tc806c0987d674584\t1\te81ed61894bf2fd7";

static void TestShareableD3D12Lines() {
    using namespace macky::d3d12;
    D3D12PsoKey real, k;
    assert(ParseShareablePsoLine(kD3D12Compute, &k) && k.state.compute);
    assert(ParseShareablePsoLine(kD3D12Graphics, &real) && real.state.num_elements == 6);
    const auto shareable = [&](auto&& change) {
        D3D12PsoKey c = real;
        change(c);
        return ParseShareablePsoLine(FormatPsoKey(c), &k);
    };
    assert(shareable([](D3D12PsoKey& c) { c.state.depth_bias = 5; }));
    assert(!shareable([](D3D12PsoKey& c) { c.state.topology_type = 9; }));
    assert(!shareable([](D3D12PsoKey& c) { c.state.num_render_targets = 9; }));
    assert(!shareable([](D3D12PsoKey& c) { c.state.front_ccw = 2; }));
    assert(!shareable([](D3D12PsoKey& c) { c.state.num_elements = 17; }));
    assert(!shareable([](D3D12PsoKey& c) { c.state.elements[0].slot = 32; }));
    assert(!shareable([](D3D12PsoKey& c) { c.state.stencil_read_mask = 0xFF; }));   // stencil is off: not normalized
    assert(!shareable([](D3D12PsoKey& c) { c.shaders[0] = 0; }));
    assert(!ParseShareablePsoLine(std::string(kD3D12Compute) + "\r", &k));   // ParsePsoKey takes it; it does not travel
}

// A Direct3D 12 game: its own list goes out, except what the app already carries.
static void TestD3D12Upload(const fs::path& root) {
    const std::string sha(64, 'c');
    Options o;
    o.game_id = "juego-12";
    o.state_dir = (root / "state12").string();
    o.shader_cache_dir = (root / "shaders12").string();
    o.endpoint_url = "https://t.example";
    WriteConsent(o.state_dir, true);
    macky::d3d12::D3D12PsoKey odd;
    macky::d3d12::ParsePsoKey(kD3D12Graphics, &odd);
    odd.state.fill_mode = 0x12345678;   // a good checksum, a value no pipeline has
    Put(fs::path(o.shader_cache_dir) / "pso_user_d3d12.tsv", std::string("# header\n") + kD3D12Graphics + "\n" + kD3D12Compute + "\nD1\tg\t/Users/x\n" +
                                                                 macky::d3d12::FormatPsoKey(odd) + "\n");
    // Targets that blend differently: NormalizePsoState would turn it into another pipeline, so it does not travel at all.
    macky::d3d12::D3D12PsoKey blends;
    macky::d3d12::ParsePsoKey(kD3D12Graphics, &blends);
    blends.shaders[1] = 0xb1e4d;
    blends.state.num_render_targets = 2;
    blends.state.blend[0].write_mask = 0xF;
    blends.state.blend[1].write_mask = 0x3;
    std::ofstream(fs::path(o.shader_cache_dir) / "pso_user_d3d12.tsv", std::ios::app) << macky::d3d12::FormatPsoKey(blends) << "\n";
    o.known_pso_list = (root / "carried.tsv").string();
    Put(o.known_pso_list, std::string(kD3D12Compute) + "\n");
    std::string body;
    int sends = 0;
    const Sender capture = [&](const std::string& b, double) { body = b; ++sends; return SendResult::Sent; };
    RunStats st = RunUpload(o, sha, capture);
    assert(st.chunks_built == 1 && st.pso_lines == 1 && st.sent == 1);
    assert(Count(body, "D1\\t") == 1 && body.find("3e7351d949fb8d9c") != std::string::npos);
    assert(body.find("/Users") == std::string::npos && body.find("12345678") == std::string::npos && body.find("b1e4d") == std::string::npos && body.find("\"cov\"") == std::string::npos);
    assert(RunUpload(o, sha, capture).chunks_built == 0 && sends == 1);
    // A launcher that has not asked yet, or a "no": nothing leaves.
    WriteConsent(o.state_dir, false);
    o.known_pso_list.clear();
    assert(RunUpload(o, sha, capture).chunks_built == 0 && sends == 1);
}

// The upload runs from an atexit hook registered at start. Whatever it uses must outlive every static made
// after that: a seed applied while playing used the edge checker first, and closing the game crashed.
fs::path g_exit_root;
void UploadAtExit() {
    Options o;
    o.game_id = "juego-x";
    o.state_dir = (g_exit_root / "state").string();
    o.shader_cache_dir = (g_exit_root / "shaders").string();
    o.coverage_dir = (g_exit_root / "cov").string();
    o.endpoint_url = "https://t.example";
    const RunStats st = RunUpload(o, std::string(64, 'e'), [](const std::string&, double) { return SendResult::Sent; });
    std::error_code ec;
    fs::remove_all(g_exit_root, ec);
    if (st.edges != 1 || st.sent != 1) { std::cerr << "shared_cache: upload at exit sent " << st.edges << " edges\n"; std::_Exit(1); }
}

void PrepareUploadAtExit() {
    g_exit_root = fs::temp_directory_path() / ("macky_shared_cache_exit_" + std::to_string(::getpid()));
    std::atexit(UploadAtExit);
    WriteConsent((g_exit_root / "state").string(), true);
    std::string bits(64, '\0'), edges;
    bits[0] = char(1);
    for (int i = 1; i <= 2000; ++i) edges += "call 401000 " + std::to_string(i) + "\n";
    Put(g_exit_root / "cov" / "exec.bin", bits);
    Put(g_exit_root / "cov" / "edges.txt", edges);
    Options o;
    o.game_id = "juego-x";
    o.state_dir = (g_exit_root / "state").string();
    o.shader_cache_dir = (g_exit_root / "shaders").string();
    o.coverage_dir = (g_exit_root / "cov").string();
    o.endpoint_url = "https://t.example";
    assert(RunUpload(o, std::string(64, 'e'), [](const std::string&, double) { return SendResult::Sent; }).edges == 2000);
    // Lines that only look like edges stay out; one good one is left for the upload at exit.
    Put(g_exit_root / "cov" / "edges.txt", edges + "jmp 1 2\nbr 1\nbr 1 2 3\nbr 123456789 1\nbr 1 G\nbr  1 2\nbr 1 2 \nret 5 6\n");
}

int main() {
    PrepareUploadAtExit();
    TestShareableD3D12Lines();
    const fs::path root = fs::temp_directory_path() / ("macky_shared_cache_test_" + std::to_string(::getpid()));
    fs::remove_all(root);
    TestD3D12Upload(root);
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
