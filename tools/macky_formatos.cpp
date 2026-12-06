// macky_formatos: debugging CLI over macky::formats (BAR v6, DXBC/hlslc, DBPF). Read-only on the inputs.
//
//   macky_formatos bar list <archivo.bar> [--filtro texto]
//   macky_formatos bar extract <archivo.bar> <carpeta> [--filtro texto]   (carpeta fuera del repo)
//   macky_formatos dxbc info <archivo.dxil|.hlslc>
//   macky_formatos dbpf list <archivo.package> [--tipo 0xHEX]
#include "macky/formats/bar.hpp"
#include "macky/formats/dbpf.hpp"
#include "macky/formats/dxbc.hpp"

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
        "uso:\n"
        "  macky_formatos bar list <archivo.bar> [--filtro texto]\n"
        "  macky_formatos bar extract <archivo.bar> <carpeta> [--filtro texto]\n"
        "  macky_formatos dxbc info <archivo.dxil|archivo.hlslc>\n"
        "  macky_formatos dbpf list <archivo.package> [--tipo 0xHEX]\n"
        "Solo lectura sobre las entradas. 'bar extract' escribe en <carpeta>: que quede fuera del repo.\n",
        stderr);
    return 2;
}

const char* FlagValue(int argc, char** argv, const char* flag) {
    for (int i = 0; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], flag) == 0) return argv[i + 1];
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
    const char* filter = FlagValue(argc, argv, "--filtro");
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
    std::printf("%zu de %zu entradas (raiz: %s)\n", shown, bar.Entries().size(), bar.Root().c_str());
    return 0;
}

int BarExtract(int argc, char** argv) {
    if (argc < 5) return Usage();
    const char* filter = FlagValue(argc, argv, "--filtro");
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
            std::fprintf(stderr, "omitida (ruta insegura): %s\n", e.name.c_str());
            ++failed;
            continue;
        }
        std::vector<uint8_t> data;
        if (!bar.Read(e, data, &err)) {
            std::fprintf(stderr, "fallo: %s\n", err.c_str());
            ++failed;
            continue;
        }
        const fs::path dest = out_dir / rel;
        fs::create_directories(dest.parent_path());
        std::ofstream f(dest, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        ++done;
    }
    std::printf("%zu extraidas, %zu con fallo\n", done, failed);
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
        std::fprintf(stderr, "error: no se pudo leer %s\n", argv[3]);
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
    std::printf("fuente:  %s\nentrada: %s\netapa motor: %u (%s)\n", h.source.c_str(), h.entry_point.c_str(),
                h.header_stage, HlslcStageName(h.header_stage));
    for (const auto& d : h.defines) std::printf("define:  %s=%s\n", d.first.c_str(), d.second.c_str());
    for (const auto& i : h.includes) std::printf("include: %s\n", i.c_str());
    std::printf("numthreads: %u %u %u\n", h.numthreads[0], h.numthreads[1], h.numthreads[2]);
    PrintInfo(h.info, h.dxbc.size());
    return 0;
}

int DbpfList(int argc, char** argv) {
    if (argc < 4) return Usage();
    const char* type = FlagValue(argc, argv, "--tipo");
    const uint32_t want = type ? static_cast<uint32_t>(std::strtoul(type, nullptr, 0)) : 0;
    DbpfArchive pkg;
    if (!pkg.OpenHostFile(argv[3])) {
        std::fprintf(stderr, "error: no es un .package DBPF legible: %s\n", argv[3]);
        return 1;
    }
    size_t shown = 0;
    for (const auto& e : pkg.Entries()) {
        if (type && e.type_id != want) continue;
        std::printf("tipo %08X grupo %08X instancia %08X:%08X  offset %10u  tamano %9u\n", e.type_id, e.group_id,
                    e.instance_id2, e.instance_id, e.offset, e.size);
        ++shown;
    }
    std::printf("%zu de %zu entradas\n", shown, pkg.Entries().size());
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
    return Usage();
}
