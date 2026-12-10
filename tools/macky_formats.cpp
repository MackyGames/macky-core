// macky_formats: debugging CLI over macky::formats (BAR v6, DXBC/hlslc, DBPF). Read-only on the inputs.
//
//   macky_formats bar list <file.bar> [--filter text]
//   macky_formats bar extract <file.bar> <folder> [--filter text]   (folder outside the repo)
//   macky_formats dxbc info <file.dxil|.hlslc>
//   macky_formats dbpf list <file.package> [--type 0xHEX]
//   macky_formats shaders d3d9|dxil <folder> [--tsv FILE] [--msl-dir DIR] [--metal] [--msc CLI]
//       sweep: translates each shader in <folder> (read-only) and writes one TSV row per shader (see the sweep below)
// The old Spanish flags (--filtro, --tipo) are still accepted for one transition.
#include "macky/formats/bar.hpp"
#include "macky/formats/dbpf.hpp"
#include "macky/formats/dxbc.hpp"
#include "macky/shader_prep.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace macky::formats;

namespace {

int Usage() {
    std::fputs(
        "usage:\n"
        "  macky_formats bar list <file.bar> [--filter text]\n"
        "  macky_formats bar extract <file.bar> <folder> [--filter text]\n"
        "  macky_formats dxbc info <file.dxil|file.hlslc>\n"
        "  macky_formats dbpf list <file.package> [--type 0xHEX]\n"
        "  macky_formats shaders d3d9|dxil <folder> [--tsv FILE] [--msl-dir DIR] [--metal] [--msc CLI]\n"
        "Read-only on the inputs. 'bar extract' writes into <folder>: keep it outside the repo.\n",
        stderr);
    return 2;
}

const char* FlagValue(int argc, char** argv, const char* flag, const char* old_flag = nullptr) {
    for (int i = 0; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], flag) == 0) return argv[i + 1];
        if (old_flag && std::strcmp(argv[i], old_flag) == 0) return argv[i + 1];  // old Spanish name
    }
    return nullptr;
}

bool ReadFile(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

int BarList(int argc, char** argv) {
    if (argc < 4) return Usage();
    const char* filter = FlagValue(argc, argv, "--filter", "--filtro");
    Bar bar;
    std::string err;
    if (!bar.Open(argv[3], &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    size_t shown = 0;
    for (const auto& e : bar.Entries()) {
        if (filter && e.name.find(filter) == std::string::npos) continue;
        std::printf("%10u  c%u  %s\n", e.size, e.compression, e.NormalizedName().c_str());
        ++shown;
    }
    std::printf("%zu of %zu entries (root: %s)\n", shown, bar.Entries().size(), bar.Root().c_str());
    return 0;
}

int BarExtract(int argc, char** argv) {
    if (argc < 5) return Usage();
    const char* filter = FlagValue(argc, argv, "--filter", "--filtro");
    Bar bar;
    std::string err;
    if (!bar.Open(argv[3], &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    const fs::path out_dir = argv[4];
    size_t done = 0, failed = 0;
    for (const auto& e : bar.Entries()) {
        if (filter && e.name.find(filter) == std::string::npos) continue;
        const fs::path rel = fs::path(e.NormalizedName()).lexically_normal();
        if (rel.is_absolute() || *rel.begin() == "..") { // never write outside the output folder
            std::fprintf(stderr, "skipped (unsafe path): %s\n", e.name.c_str());
            ++failed;
            continue;
        }
        std::vector<uint8_t> data;
        if (!bar.Read(e, data, &err)) {
            std::fprintf(stderr, "failed: %s\n", err.c_str());
            ++failed;
            continue;
        }
        const fs::path dest = out_dir / rel;
        fs::create_directories(dest.parent_path());
        std::ofstream f(dest, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        ++done;
    }
    std::printf("%zu extracted, %zu failed\n", done, failed);
    return failed ? 1 : 0;
}

void PrintInfo(const DxilInfo& info, size_t dxbc_size) {
    std::printf("stage:   %s\nsm:      %s\nbytes:   %zu\nflags:   %s (0x%" PRIx64 ")\nhash:    %s\nchunks: ",
                info.stage.c_str(), info.sm.c_str(), dxbc_size, info.FlagsString().c_str(), info.feature_flags,
                info.module_hash.empty() ? "-" : info.module_hash.c_str());
    for (const auto& c : info.chunks) std::printf(" %s(%zu)", c.fourcc.c_str(), c.size);
    std::printf("\n");
}

int DxbcInfo(int argc, char** argv) {
    if (argc < 4) return Usage();
    std::vector<uint8_t> blob;
    if (!ReadFile(argv[3], blob)) {
        std::fprintf(stderr, "error: could not read %s\n", argv[3]);
        return 1;
    }
    std::string err;
    if (LooksLikeDxbc(blob.data(), blob.size())) {
        DxilInfo info;
        if (!ParseDxbc(blob, info, &err)) {
            std::fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        PrintInfo(info, blob.size());
        return 0;
    }
    Hlslc h;
    if (!ParseHlslc(blob, h, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    std::printf("source:  %s\nentry:   %s\nengine stage: %u (%s)\n", h.source.c_str(), h.entry_point.c_str(),
                h.header_stage, HlslcStageName(h.header_stage));
    for (const auto& d : h.defines) std::printf("define:  %s=%s\n", d.first.c_str(), d.second.c_str());
    for (const auto& i : h.includes) std::printf("include: %s\n", i.c_str());
    std::printf("numthreads: %u %u %u\n", h.numthreads[0], h.numthreads[1], h.numthreads[2]);
    PrintInfo(h.info, h.dxbc.size());
    return 0;
}

int DbpfList(int argc, char** argv) {
    if (argc < 4) return Usage();
    const char* type = FlagValue(argc, argv, "--type", "--tipo");
    const uint32_t want = type ? static_cast<uint32_t>(std::strtoul(type, nullptr, 0)) : 0;
    DbpfArchive pkg;
    if (!pkg.OpenHostFile(argv[3])) {
        std::fprintf(stderr, "error: not a readable DBPF .package: %s\n", argv[3]);
        return 1;
    }
    size_t shown = 0;
    for (const auto& e : pkg.Entries()) {
        if (type && e.type_id != want) continue;
        std::printf("type %08X group %08X instance %08X:%08X  offset %10u  size %9u\n", e.type_id, e.group_id,
                    e.instance_id2, e.instance_id, e.offset, e.size);
        ++shown;
    }
    std::printf("%zu of %zu entries\n", shown, pkg.Entries().size());
    return 0;
}

// ---- Shader sweep (macky_formats shaders ... ; used by tools/macky sweep) ------------------------------
//
// d3d9: every file in <folder> (recursive) is SM1-3 bytecode (like <cache>/bytecode/<hash>.bin of the
//       D3D9 bridge) or asm (.asm/.txt); it is translated to MSL with D3D9ShaderTranslator, like the bridge does.
// dxil: every file is a DXBC/DXIL container or a .hlslc of the BANG engine; it is validated with ParseDxbc and
//       converted to a metallib with metal-shaderconverter (MscCliConverter). Without the CLI it is "skipped".
// TSV output (metadata only, no game bytes): hash (SHA-256 of the input), relative name, stage,
// profile, status (ok|failed|skipped), reason, output hash (SHA-256 of the MSL or metallib), ms.
// --msl-dir saves the outputs (MSL / metallib) in that folder: keep it outside the repo.
struct SweepRow {
    std::string hash, name, stage, profile, status = "failed", reason, out_hash;
    double ms = 0.0;
};

std::string OneLine(std::string_view s) { return macky::prep::Manifest::CleanText(s, 200); }

bool IsHiddenPath(const fs::path& rel) {
    for (const auto& part : rel)
        if (!part.empty() && part.string()[0] == '.') return true;
    return false;
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

int ShadersSweep(int argc, char** argv) {
    if (argc < 4) return Usage();
    const std::string kind = argv[2];
    if (kind != "d3d9" && kind != "dxil") return Usage();
    const fs::path dir = argv[3];
    const char* tsv = FlagValue(argc, argv, "--tsv");
    const char* msl_dir = FlagValue(argc, argv, "--msl-dir");
    const char* msc_path = FlagValue(argc, argv, "--msc");
    bool metal = false;
    for (int i = 4; i < argc; ++i) if (std::strcmp(argv[i], "--metal") == 0) metal = true;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        std::fprintf(stderr, "error: not a folder: %s\n", dir.string().c_str());
        return 1;
    }
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path rel = fs::relative(it->path(), dir, ec);
        if (IsHiddenPath(rel)) continue;
        files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    if (msl_dir) fs::create_directories(msl_dir, ec);

    macky::prep::MscCliConverter msc(msc_path ? msc_path : "");
    const bool msc_ok = kind == "dxil" && msc.Available();
    std::string tool_id = "-";
    if (kind == "d3d9") tool_id = macky::prep::D3D9TranslatorIdentity();
    else if (msc_ok) tool_id = msc.Identity();

    std::vector<SweepRow> rows(files.size());
    std::atomic<size_t> crashes{0};
    macky::prep::RunJobs(files.size(), [&](size_t i) {
        SweepRow& r = rows[i];
        std::error_code e2;
        r.name = fs::relative(files[i], dir, e2).generic_string();
        std::vector<uint8_t> bytes;
        if (!ReadFile(files[i].string(), bytes)) { r.reason = "could not read"; return; }
        r.hash = macky::prep::Sha256Hex(bytes.data(), bytes.size());
        const auto t0 = std::chrono::steady_clock::now();
        auto finish = [&] {
            r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        };
        auto keep = [&](const std::string& data, const char* ext) {
            if (!msl_dir) return;
            std::ofstream f(fs::path(msl_dir) / (r.hash + ext), std::ios::binary);
            f.write(data.data(), static_cast<std::streamsize>(data.size()));
        };
        if (kind == "d3d9") {
            const std::string ext = Lower(files[i].extension().string());
            macky::TranslatedShader t;
            macky::D3D9ShaderTranslator tr;
            const bool is_asm = ext == ".asm" || ext == ".txt" || ext == ".vsa" || ext == ".psa";
            if (is_asm) {
                t = tr.TranslateAsm(std::string(bytes.begin(), bytes.end()), "macky_main");
            } else {
                uint32_t w0 = 0;
                if (bytes.size() >= 8 && bytes.size() % 4 == 0) std::memcpy(&w0, bytes.data(), 4);
                const uint32_t hi = w0 >> 16;
                if (hi != 0xFFFE && hi != 0xFFFF) { r.reason = "neither D3D9 bytecode nor asm"; return; }
                std::vector<uint32_t> tokens(bytes.size() / 4);
                std::memcpy(tokens.data(), bytes.data(), tokens.size() * 4);
                t = tr.TranslateBytecode(tokens.data(), tokens.size(), "macky_main");
            }
            r.stage = t.stage == macky::ShaderStage::Vertex ? "vs" : t.stage == macky::ShaderStage::Pixel ? "ps" : "-";
            r.profile = t.profile.empty() ? "-" : t.profile;
            if (!t.success) { r.reason = OneLine(t.error.empty() ? "translation rejected" : t.error); finish(); return; }
            if (metal) {
                const macky::prep::ConvertResult c = macky::prep::CompileMslWithMetal(t.msl_source, t.entry_name);
                if (!c.ok) {
                    r.reason = OneLine(std::string("metal: ") + (c.timed_out ? "timeout " : "") + c.reason);
                    finish();
                    return;
                }
            }
            r.status = "ok";
            r.out_hash = macky::prep::Sha256Hex(t.msl_source.data(), t.msl_source.size());
            keep(t.msl_source, ".metal");
            finish();
            return;
        }
        // dxil
        std::vector<uint8_t> dxbc = bytes;
        macky::formats::DxilInfo info;
        std::string err;
        if (macky::formats::LooksLikeDxbc(bytes.data(), bytes.size())) {
            if (!macky::formats::ParseDxbc(bytes, info, &err)) { r.reason = OneLine(err); return; }
        } else {
            macky::formats::Hlslc h;
            if (!macky::formats::ParseHlslc(bytes, h, &err)) { r.reason = "neither DXBC nor hlslc: " + OneLine(err); return; }
            dxbc = h.dxbc;
            info = h.info;
        }
        r.stage = info.stage.empty() ? "-" : info.stage;
        r.profile = info.sm.empty() ? "-" : info.sm;
        if (!msc_ok) { r.status = "skipped"; r.reason = "no metal-shaderconverter"; finish(); return; }
        macky::prep::DxilInput in;
        in.name = r.name; in.stage = r.stage; in.profile = r.profile; in.container = std::move(dxbc);
        const fs::path out = (msl_dir ? fs::path(msl_dir) : fs::temp_directory_path()) / (r.hash + ".metallib");
        const macky::prep::ConvertResult c = msc.Convert(in, out.string());
        if (!c.ok) { r.reason = OneLine(std::string(c.timed_out ? "timeout " : "") + c.reason); finish(); return; }
        std::string lib;
        if (!macky::prep::ReadFile(out.string(), &lib)) { r.reason = "metallib could not be read"; finish(); return; }
        if (!msl_dir) fs::remove(out, e2);
        r.status = "ok";
        r.out_hash = macky::prep::Sha256Hex(lib.data(), lib.size());
        finish();
    });

    std::sort(rows.begin(), rows.end(), [](const SweepRow& a, const SweepRow& b) {
        return a.name != b.name ? a.name < b.name : a.hash < b.hash;
    });
    std::string out = "# macky-barrido 1\n# kind " + kind + "\n# tool " + tool_id + "\n# os " + macky::prep::OsBuild() +
                      "\nhash\tname\tstage\tprofile\tstatus\treason\tout_hash\tms\n";
    size_t n_ok = 0, n_fail = 0, n_skip = 0;
    for (const SweepRow& r : rows) {
        char ms[32];
        std::snprintf(ms, sizeof(ms), "%.2f", r.ms);
        out += (r.hash.empty() ? "-" : r.hash) + '\t' + OneLine(r.name) + '\t' + (r.stage.empty() ? "-" : r.stage) + '\t' +
               (r.profile.empty() ? "-" : r.profile) + '\t' + r.status + '\t' + (r.reason.empty() ? "-" : r.reason) + '\t' +
               (r.out_hash.empty() ? "-" : r.out_hash) + '\t' + ms + '\n';
        (r.status == "ok" ? n_ok : r.status == "skipped" ? n_skip : n_fail)++;
    }
    if (tsv) {
        if (!macky::prep::WriteFileAtomic(tsv, out)) {
            std::fprintf(stderr, "error: could not write %s\n", tsv);
            return 1;
        }
    } else {
        std::fputs(out.c_str(), stdout);
    }
    std::fprintf(stderr, "sweep %s: %zu shaders, %zu ok, %zu failed, %zu skipped\n", kind.c_str(), rows.size(), n_ok, n_fail, n_skip);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return Usage();
    const std::string group = argv[1], cmd = argv[2];
    if (group == "bar" && cmd == "list") return BarList(argc, argv);
    if (group == "bar" && cmd == "extract") return BarExtract(argc, argv);
    if (group == "dxbc" && cmd == "info") return DxbcInfo(argc, argv);
    if (group == "dbpf" && cmd == "list") return DbpfList(argc, argv);
    if (group == "shaders" && cmd == "d3d9") return ShadersSweep(argc, argv);
    if (group == "shaders" && cmd == "dxil") return ShadersSweep(argc, argv);
    return Usage();
}
