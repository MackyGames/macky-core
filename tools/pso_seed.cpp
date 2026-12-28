// macky_pso_seed: turns pso_user.tsv files (and other seeds) into a seed list ready to commit
// in a game's repo (e.g. sims2-mac/data/pso_manifest.tsv): keys normalized, deduplicated, corrupt
// lines dropped. A line holds only hashes of the original shader bytecode and pipeline state
// (macky/pipeline_key.hpp), never game bytes; the output is checked for that before writing.
//
//   macky_pso_seed --out data/pso_manifest.tsv "$HOME/Library/Application Support/MackyGames/The Sims 2/shader_cache/pso_user.tsv" [more.tsv ...]
// With --d3d12 the lists are Direct3D 12 ones (pso_user_d3d12.tsv, macky/d3d12/d3d12_pso_key.hpp): same rules, and a line whose
// fields are out of range counts as corrupt.
#include "macky/d3d12/d3d12_pso_key.hpp"
#include "macky/pipeline_key.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_set>

static std::string ExportD3D12Seed(const std::vector<std::string>& paths, macky::PsoListStats* st) {
    using namespace macky::d3d12;
    std::string out = "# macky D3D12 pipeline list v1: DXIL content hashes + normalized state, append-only (no shader bytes)\n";
    std::unordered_set<std::string> seen;
    for (const std::string& p : paths) {
        std::ifstream f(p, std::ios::binary);
        for (std::string l; std::getline(f, l);) {
            if (l.empty() || l[0] == '#') continue;
            ++st->lines;
            D3D12PsoKey k;
            const bool ok = ParsePsoKey(l, &k);
            if (ok) NormalizePsoState(&k.state);
            if (!ok || !IsShareablePsoKey(k)) { ++st->corrupt; continue; }
            const std::string line = FormatPsoKey(k);
            if (!seen.insert(line).second) { ++st->duplicates; continue; }
            out += line + "\n";
        }
    }
    return out;
}

int main(int argc, char** argv) {
    std::string out_path;
    std::vector<std::string> in;
    bool d3d12 = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--out") && i + 1 < argc) out_path = argv[++i];
        else if (!std::strcmp(argv[i], "--d3d12")) d3d12 = true;
        else in.push_back(argv[i]);
    }
    if (in.empty()) {
        std::cerr << "usage: macky_pso_seed [--d3d12] [--out seed.tsv] pso_user.tsv [more.tsv ...]\n";
        return 2;
    }
    macky::PsoListStats st;
    const std::string text = d3d12 ? ExportD3D12Seed(in, &st) : macky::ExportPsoSeed(in, &st);
    // Verify: every non-comment line parses back to the same text (only our fixed fields).
    std::istringstream is(text);
    size_t lines = 0;
    for (std::string l; std::getline(is, l);) {
        if (l.empty() || l[0] == '#') continue;
        macky::PipelineKey k;
        macky::d3d12::D3D12PsoKey k12;
        if (d3d12 ? !macky::d3d12::ParseShareablePsoLine(l, &k12) : !macky::ParsePipelineKey(l, &k) || macky::FormatPipelineKey(k) != l) {
            std::cerr << "macky_pso_seed: line does not round-trip, refusing to write\n";
            return 1;
        }
        ++lines;
    }
    std::cerr << "macky_pso_seed: " << st.lines << " lines read, " << st.corrupt << " corrupt, " << st.duplicates
              << " duplicates -> " << lines << " keys\n";
    if (out_path.empty()) { std::cout << text; return 0; }
    std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
    f << text;
    return f ? 0 : 1;
}
