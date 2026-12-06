// D3D9 path of macky::prep: shaders a game extracted (asm text or bytecode) -> MSL files through
// the D3D9 translator, in parallel, with a manifest and a negative cache
// (see include/macky/shader_prep.hpp). It replaces the generic half of sims2-mac's
// ShaderPreparer (src/shader_prep.cpp): the game keeps only the extraction of its blocks.

#include "macky/shader_prep.hpp"

#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace macky::prep {

namespace fs = std::filesystem;

namespace {

constexpr const char* kMslMagic = "// macky-prep d3d9 ";

const char* StageName(ShaderStage s) {
    switch (s) {
        case ShaderStage::Vertex: return "vertex";
        case ShaderStage::Pixel: return "pixel";
        default: return "unknown";
    }
}

// First line of a cached MSL file: "// macky-prep d3d9 <hash> <stage> <profile> <entry>".
// False when the file is absent, empty or not ours (then it is produced again).
bool ReadMslHeader(const std::string& path, const std::string& hash, std::string* stage, std::string* profile) {
    std::ifstream f(path, std::ios::binary);
    std::string line;
    if (!f || !std::getline(f, line) || line.rfind(kMslMagic, 0) != 0) return false;
    std::istringstream in(line.substr(std::strlen(kMslMagic)));
    std::string h, st, prof, entry;
    in >> h >> st >> prof >> entry;
    if (!in || h != hash || entry != "macky_" + hash) return false;
    *stage = st;
    *profile = prof == "-" ? "" : prof;
    return true;
}

// Stage and profile read from the input itself (version token or first asm token), so a row
// says the same whether the shader was translated now, cached or skipped by a negative entry.
void ProfileOf(const D3D9Input& in, std::string* stage, std::string* profile) {
    uint32_t type = 0, major = 0, minor = 0;
    if (in.bytecode.size() >= 2) {
        type = in.bytecode[0] >> 16;
        major = (in.bytecode[0] >> 8) & 0xFFu;
        minor = in.bytecode[0] & 0xFFu;
    } else {
        std::istringstream text(in.asm_text);
        std::string tok;
        while (text >> tok) {
            if (tok.rfind("//", 0) == 0 || tok[0] == ';') { std::getline(text, tok); continue; }
            break;
        }
        for (char& c : tok) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (tok.size() == 6 && (tok.rfind("vs_", 0) == 0 || tok.rfind("ps_", 0) == 0) && tok[4] == '_') {
            type = tok[0] == 'v' ? 0xFFFEu : 0xFFFFu;
            major = static_cast<uint32_t>(tok[3] - '0');
            minor = tok[5] == 'x' ? 1u : static_cast<uint32_t>(tok[5] - '0');
        }
    }
    if (type != 0xFFFEu && type != 0xFFFFu) return;
    if (stage->empty()) *stage = type == 0xFFFEu ? "vertex" : "pixel";
    if (profile->empty()) *profile = std::string(type == 0xFFFEu ? "vs_" : "ps_") + std::to_string(major) + "_" + std::to_string(minor);
}

Status StatusOf(NegativeKind k) {
    switch (k) {
        case NegativeKind::Crash: return Status::Crash;
        case NegativeKind::Timeout: return Status::Timeout;
        default: return Status::Failed;
    }
}

} // namespace

std::string D3D9MslDir(const std::string& cache_dir) {
    return cache_dir + "/msl/" + D3D9TranslatorIdentity();
}

PrepStats PrepareD3D9(const std::vector<D3D9Input>& inputs, const D3D9Options& options, Manifest* manifest_out) {
    PrepStats st;
    st.inputs = inputs.size();
    if (options.cache_dir.empty()) return st;
    const std::string dir = D3D9MslDir(options.cache_dir);
    std::error_code ec;
    fs::create_directories(dir, ec);
    st.pruned_dirs = PruneVersionDirs(options.cache_dir + "/msl", dir);

    // Failures are keyed by (input hash, translator identity, tool identity): a new translator or,
    // with a compile check, another OS build (the Metal compiler ships with the OS) retries them.
    NegativeCache negative;
    negative.Open(dir + "/negative.tsv", D3D9TranslatorIdentity(), options.compile ? "metal-" + OsBuild() : "none");
    CompileGuard guard(dir + "/guard", &negative);
    st.crashed = guard.RecoverCrashes().size();

    struct Item {
        const D3D9Input* in = nullptr;
        std::string hash;
        ManifestRow row;
        bool done = false;
    };
    std::vector<Item> items;
    std::unordered_set<std::string> seen;
    Manifest local;
    Manifest& manifest = manifest_out ? *manifest_out : local;
    for (const D3D9Input& in : inputs) {
        const bool has_bc = in.bytecode.size() >= 2;
        if (!has_bc && in.asm_text.empty()) continue; // nothing to hash or translate
        const uint64_t h = has_bc ? D3D9ShaderTranslator::HashBytecode(in.bytecode.data(), in.bytecode.size())
                                  : D3D9ShaderTranslator::HashSource(in.asm_text);
        Item it;
        it.in = &in;
        it.hash = Hex64(h);
        if (!seen.insert(it.hash).second) continue; // identical shader fed twice
        it.row.hash = it.hash;
        it.row.name = in.name;
        it.row.stage = in.stage == ShaderStage::Unknown ? "" : StageName(in.stage);
        it.row.profile = in.profile;
        ProfileOf(in, &it.row.stage, &it.row.profile);
        it.row.size = has_bc ? in.bytecode.size() * 4 : in.asm_text.size();
        items.push_back(std::move(it));
    }
    st.unique = items.size();

    std::mutex mu; // guards the counters
    st.run = RunJobs(items.size(), [&](size_t i) {
        Item& it = items[i];
        const D3D9Input& in = *it.in;
        const std::string path = dir + "/" + it.hash + ".metal";
        const std::string entry = "macky_" + it.hash;
        ManifestRow& row = it.row;
        if (const std::optional<NegativeEntry> neg = negative.Find(it.hash)) {
            row.status = StatusOf(neg->kind);
            row.reason = neg->reason;
            it.done = true;
            std::lock_guard<std::mutex> lock(mu);
            ++st.negative;
            return;
        }
        std::string cached_stage, cached_profile;
        if (ReadMslHeader(path, it.hash, &cached_stage, &cached_profile)) { // warm: one line read
            if (row.stage.empty()) row.stage = cached_stage;
            if (row.profile.empty()) row.profile = cached_profile;
            row.status = Status::Ok;
            it.done = true;
            std::lock_guard<std::mutex> lock(mu);
            ++st.cached;
            return;
        }
        const D3D9ShaderTranslator translator;
        TranslatedShader t = in.bytecode.size() >= 2 ? translator.TranslateBytecode(in.bytecode.data(), in.bytecode.size(), entry)
                                                     : translator.TranslateAsm(in.asm_text, entry);
        if (row.stage.empty()) row.stage = StageName(t.stage);
        if (row.profile.empty()) row.profile = t.profile;
        if (!t.success) {
            row.status = Status::Failed;
            row.reason = t.error.empty() ? "translation failed" : t.error;
            negative.Add(it.hash, NegativeKind::Failed, row.reason);
            it.done = true;
            std::lock_guard<std::mutex> lock(mu);
            ++st.failed;
            return;
        }
        if (options.compile) {
            ConvertResult c;
            {
                CompileGuard::Scope scope = guard.Begin(it.hash, "d3d9 " + row.profile); // crash memory
                c = options.compile(t.msl_source, entry);
            }
            if (!c.ok) {
                const NegativeKind kind = c.timed_out ? NegativeKind::Timeout : NegativeKind::Failed;
                row.status = c.timed_out ? Status::Timeout : Status::Failed;
                row.reason = c.reason.empty() ? "metal compile failed" : "metal: " + c.reason;
                negative.Add(it.hash, kind, row.reason);
                it.done = true;
                std::lock_guard<std::mutex> lock(mu);
                ++(c.timed_out ? st.timed_out : st.failed);
                return;
            }
        }
        const std::string header = std::string(kMslMagic) + it.hash + " " + row.stage + " " +
                                   (row.profile.empty() ? "-" : row.profile) + " " + entry + "\n";
        const bool wrote = WriteFileAtomic(path, header + t.msl_source);
        row.status = Status::Ok;
        it.done = true;
        std::lock_guard<std::mutex> lock(mu);
        if (wrote) ++st.produced;
        else ++st.failed; // the disk refused: counted, not a negative verdict (nothing wrong with the shader)
    }, options.run);

    for (Item& it : items) {
        if (it.done) manifest.Add(std::move(it.row)); // a cancelled step leaves unfinished rows out
    }
    if (!options.manifest_path.empty()) manifest.Save(options.manifest_path);
    return st;
}

} // namespace macky::prep
