// macky_pso_seed: turns pso_user.tsv files (and other seeds) into a seed list ready to commit
// in a game's repo (e.g. sims2-mac/data/pso_manifest.tsv): keys normalized, deduplicated, corrupt
// lines dropped. A line holds only hashes of the original shader bytecode and pipeline state
// (macky/pipeline_key.hpp), never game bytes; the output is checked for that before writing.
//
//   macky_pso_seed --out data/pso_manifest.tsv "$HOME/Library/Application Support/MackyGames/The Sims 2/shader_cache/pso_user.tsv" [more.tsv ...]
#include "macky/pipeline_key.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>

int main(int argc, char** argv) {
    std::string out_path;
    std::vector<std::string> in;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--out") && i + 1 < argc) out_path = argv[++i];
        else in.push_back(argv[i]);
    }
    if (in.empty()) {
        std::cerr << "usage: macky_pso_seed [--out seed.tsv] pso_user.tsv [more.tsv ...]\n";
        return 2;
    }
    macky::PsoListStats st;
    const std::string text = macky::ExportPsoSeed(in, &st);
    // Verify: every non-comment line parses back to the same text (only our fixed fields).
    std::istringstream is(text);
    size_t lines = 0;
    for (std::string l; std::getline(is, l);) {
        if (l.empty() || l[0] == '#') continue;
        macky::PipelineKey k;
        if (!macky::ParsePipelineKey(l, &k) || macky::FormatPipelineKey(k) != l) {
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
