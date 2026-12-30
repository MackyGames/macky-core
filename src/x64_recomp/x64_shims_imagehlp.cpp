// dbghelp / imagehlp image helpers and their ntdll Rtl* twins (see the header).

#include "macky/x64_recomp/x64_shims_imagehlp.hpp"

#include <cstdint>
#include <cstring>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint32_t kStatusSuccess = 0;
constexpr uint32_t kStatusInvalidParameter = 0xC000000D;
constexpr uint32_t kStatusInvalidImageFormat = 0xC000007B;
constexpr uint32_t kStatusAccessViolation = 0xC0000005;
constexpr uint16_t kDosMagic = 0x5A4D;
constexpr uint32_t kNtSignature = 0x00004550;
constexpr uint32_t kMaxELfanew = 0x10000000; // RtlImageNtHeaderEx: larger offsets are not an image
constexpr uint32_t kNtHeadersSize64 = 0x108;
constexpr uint32_t kSectionHeaderSize = 40;

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

uint16_t R16(X64HybridExecutor& e, uint64_t va) { uint16_t v = 0; e.ReadMem(va, &v, 2); return v; }
uint32_t R32(X64HybridExecutor& e, uint64_t va) { uint32_t v = 0; e.ReadU32(va, v); return v; }

// RtlImageNtHeader: base + e_lfanew when "MZ" ... "PE\0\0"; 0 otherwise. The low bit of a data-file mapping is ignored.
uint64_t NtHeader(X64HybridExecutor& e, uint64_t base) {
    base &= ~1ull;
    if (!base || base == ~1ull) return 0;
    uint16_t magic = 0;
    uint32_t lfanew = 0, sig = 0;
    if (!e.ReadMem(base, &magic, 2) || magic != kDosMagic) return 0;
    if (!e.ReadU32(base + 0x3C, lfanew) || lfanew >= kMaxELfanew) return 0;
    if (!e.ReadU32(base + lfanew, sig) || sig != kNtSignature) return 0;
    return base + lfanew;
}

// RtlImageRvaToSection(nt, base, rva): the section whose raw data range holds `rva` (Windows' own test), else 0.
uint64_t RvaToSection(X64HybridExecutor& e, uint64_t nt, uint32_t rva) {
    if (!nt) return 0;
    const uint16_t count = R16(e, nt + 6), opt = R16(e, nt + 20);
    uint64_t sec = nt + 24 + opt;
    for (uint16_t i = 0; i < count; ++i, sec += kSectionHeaderSize) {
        const uint32_t va = R32(e, sec + 12), raw = R32(e, sec + 16);
        if (rva >= va && rva - va < raw) return sec;
    }
    return 0;
}

// RtlImageRvaToVa(nt, base, rva, PIMAGE_SECTION_HEADER* last): offset of the rva inside the section's raw data.
uint64_t RvaToVa(X64HybridExecutor& e, uint64_t nt, uint64_t base, uint32_t rva, uint64_t last_ptr) {
    if (!nt) return 0;
    uint64_t sec = 0;
    if (last_ptr) {
        e.ReadU64(last_ptr, sec);
        if (sec) {
            const uint32_t va = R32(e, sec + 12), raw = R32(e, sec + 16);
            if (!(rva >= va && rva - va < raw)) sec = 0;
        }
    }
    if (!sec) {
        sec = RvaToSection(e, nt, rva);
        if (!sec) return 0;
        if (last_ptr) e.WriteU64(last_ptr, sec);
    }
    return (base & ~1ull) + rva - R32(e, sec + 12) + R32(e, sec + 20);
}

// ImageDirectoryEntryToDataEx. The data directories sit at +0x78 (PE32+: +0x88 from the signature) / +0x68 (PE32).
uint64_t DirectoryEntryToData(X64HybridExecutor& e, uint64_t base, bool mapped_as_image, uint16_t entry, uint64_t size_out,
                              uint64_t section_out) {
    if (section_out) e.WriteU64(section_out, 0);
    const uint64_t nt = NtHeader(e, base);
    if (!nt) return 0;
    const uint16_t magic = R16(e, nt + 24);
    uint64_t dirs;
    if (magic == 0x20B) dirs = nt + 0x88;
    else if (magic == 0x10B) dirs = nt + 0x78;
    else return 0;
    if (entry >= R32(e, dirs - 4)) return 0;
    const uint32_t rva = R32(e, dirs + 8ull * entry), size = R32(e, dirs + 8ull * entry + 4);
    if (!rva) return 0;
    if (size_out) e.WriteU32(size_out, size);
    const uint32_t headers = R32(e, nt + 24 + 60); // OptionalHeader.SizeOfHeaders
    if (mapped_as_image || rva < headers) return (base & ~1ull) + rva;
    return RvaToVa(e, nt, base, rva, section_out);
}

} // namespace

void RegisterX64ImageHlpShims(X64HybridExecutor& ex) {
    using H = X64HybridExecutor::ImportHandler;
    auto reg2 = [&](const char* fn, const H& h) {
        ex.RegisterImport(fn, h);
        ex.RegisterImport(std::string("dbghelp.dll!") + fn, h);
        ex.RegisterImport(std::string("imagehlp.dll!") + fn, h);
        ex.RegisterImport(std::string("ntdll.dll!") + fn, h);
    };
    const H nt_header = [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, NtHeader(e, e.Arg(0))); return true; };
    const H to_data_ex = [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, DirectoryEntryToData(e, e.Arg(0), (e.Arg(1) & 0xFF) != 0, static_cast<uint16_t>(e.Arg(2)), e.Arg(3), e.Arg(4)));
        return true;
    };
    const H to_data = [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, DirectoryEntryToData(e, e.Arg(0), (e.Arg(1) & 0xFF) != 0, static_cast<uint16_t>(e.Arg(2)), e.Arg(3), 0));
        return true;
    };
    const H to_section = [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, RvaToSection(e, e.Arg(0), static_cast<uint32_t>(e.Arg(2))));
        return true;
    };
    const H to_va = [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, RvaToVa(e, e.Arg(0), e.Arg(1), static_cast<uint32_t>(e.Arg(2)), e.Arg(3)));
        return true;
    };
    reg2("ImageNtHeader", nt_header);
    reg2("RtlImageNtHeader", nt_header);
    reg2("ImageDirectoryEntryToData", to_data);
    reg2("RtlImageDirectoryEntryToData", to_data);
    reg2("ImageDirectoryEntryToDataEx", to_data_ex);
    reg2("ImageRvaToSection", to_section);
    reg2("RtlImageRvaToSection", to_section);
    reg2("ImageRvaToVa", to_va);
    reg2("RtlImageRvaToVa", to_va);

    // NTSTATUS RtlImageNtHeaderEx(ULONG Flags, PVOID Base, ULONG64 Size, PIMAGE_NT_HEADERS* Out). Flag 1 skips the range check.
    reg2("RtlImageNtHeaderEx", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t flags = static_cast<uint32_t>(e.Arg(0));
        const uint64_t base = e.Arg(1), size = e.Arg(2), out = e.Arg(3);
        if (!out) { Ret(cpu, kStatusInvalidParameter); return true; }
        if (!e.WriteU64(out, 0)) { Ret(cpu, kStatusAccessViolation); return true; }
        if ((flags & ~1u) != 0 || !base || base == ~0ull) { Ret(cpu, kStatusInvalidParameter); return true; }
        const bool range = (flags & 1) == 0;
        if (range && size < 0x40) { Ret(cpu, kStatusInvalidImageFormat); return true; }
        uint16_t magic = 0;
        uint32_t lfanew = 0, sig = 0;
        if (!e.ReadMem(base, &magic, 2) || magic != kDosMagic || !e.ReadU32(base + 0x3C, lfanew) || lfanew >= kMaxELfanew ||
            (range && (lfanew >= size || lfanew + kNtHeadersSize64 > size)) || !e.ReadU32(base + lfanew, sig) ||
            sig != kNtSignature) {
            Ret(cpu, kStatusInvalidImageFormat);
            return true;
        }
        e.WriteU64(out, base + lfanew);
        Ret(cpu, kStatusSuccess);
        return true;
    });
}

void PublishX64ImageHlpExports(X64HybridExecutor& ex) {
    for (const char* fn : {"ImageNtHeader", "ImageDirectoryEntryToData", "ImageDirectoryEntryToDataEx", "ImageRvaToSection",
                           "ImageRvaToVa"}) {
        ex.AddLoaderExport("dbghelp.dll", fn);
        ex.AddLoaderExport("imagehlp.dll", fn);
    }
    for (const char* fn : {"RtlImageNtHeader", "RtlImageNtHeaderEx", "RtlImageDirectoryEntryToData", "RtlImageRvaToSection",
                           "RtlImageRvaToVa"}) {
        ex.AddLoaderExport("ntdll.dll", fn);
    }
}

} // namespace macky
