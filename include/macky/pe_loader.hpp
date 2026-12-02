#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {

struct PeSection {
    std::string name;
    uint32_t virtual_address = 0;
    uint32_t virtual_size = 0;
    uint32_t raw_offset = 0;
    uint32_t raw_size = 0;
    uint32_t characteristics = 0;
};

struct PeImport {
    std::string dll_name;
    std::string function_name;
    uint32_t iat_rva = 0;
    uint32_t iat_va = 0;
    uint16_t ordinal = 0;     // import by ordinal: the ordinal (function_name is "dll#N" or a known name)
    bool by_ordinal = false;
};

// One entry of the export directory. rva points into the image, except for a forwarder
// ("NTDLL.RtlAllocateHeap"), whose target is in `forwarder`.
struct PeExport {
    std::string name; // empty: exported by ordinal only
    uint16_t ordinal = 0;
    uint32_t rva = 0;
    std::string forwarder;
};

struct PeDataDirectory {
    uint32_t rva = 0;
    uint32_t size = 0;
};

// IMAGE_DIRECTORY_ENTRY_* indices used by the loaders.
enum class PeDir : uint32_t { Export = 0, Import = 1, Resource = 2, BaseReloc = 5, Tls = 9 };

/**
 * Read-only PE32 (x86 32-bit) parser for static recompilation.
 */
class PeImage {
public:
    bool LoadFromBytes(std::vector<uint8_t> data);
    bool LoadFromFile(const std::string& path);

    uint32_t ImageBase() const { return image_base_; }
    uint32_t EntryPointRva() const { return entry_point_rva_; }
    uint32_t EntryPointVa() const { return image_base_ + entry_point_rva_; }
    uint32_t SizeOfImage() const { return size_of_image_; }

    const std::vector<PeSection>& Sections() const { return sections_; }
    const std::vector<PeImport>& Imports() const { return imports_; }
    const std::vector<uint8_t>& RawBytes() const { return raw_; }
    const PeImport* FindImportByIatVa(uint32_t va) const;

    // Loader data (guest DLLs, X86HybridExecutor::LoadGuestDll).
    bool IsDll() const { return (characteristics_ & 0x2000u) != 0; } // IMAGE_FILE_DLL
    uint16_t Characteristics() const { return characteristics_; }
    uint32_t SizeOfHeaders() const { return size_of_headers_; }
    PeDataDirectory DataDirectory(PeDir dir) const;
    const std::vector<PeExport>& Exports() const { return exports_; }
    const PeExport* FindExport(const std::string& name) const;
    const PeExport* FindExportByOrdinal(uint16_t ordinal) const;
    // RVAs of every IMAGE_REL_BASED_HIGHLOW fixup (type 3) in .reloc; ABSOLUTE padding is skipped.
    // false when the directory is malformed or has a type a PE32 loader cannot apply.
    bool RelocationRvas(std::vector<uint32_t>& out) const;
    // Replaces file bytes at an RVA (they must lie inside one section's raw data). For an image whose
    // code exists decrypted only in memory: macky/image_snapshot.hpp puts those bytes back for the lifter.
    bool OverlayRva(uint32_t rva, const uint8_t* data, size_t size);

    const PeSection* FindSectionByName(const std::string& name) const;
    bool RvaToOffset(uint32_t rva, uint32_t& out_offset) const;
    bool VaToOffset(uint32_t va, uint32_t& out_offset) const;
    const uint8_t* DataAtVa(uint32_t va, size_t min_bytes = 1) const;
    std::string ReadCStringAtVa(uint32_t va, size_t max_len = 512) const;

private:
    std::vector<uint8_t> raw_;
    uint32_t image_base_ = 0;
    uint32_t entry_point_rva_ = 0;
    uint32_t size_of_image_ = 0;
    uint32_t size_of_headers_ = 0;
    uint16_t characteristics_ = 0;
    PeDataDirectory dirs_[16]{};
    std::vector<PeExport> exports_;
    std::vector<PeSection> sections_;
    std::vector<PeImport> imports_;
    std::unordered_map<uint32_t, size_t> iat_va_to_import_;
};

} // namespace macky
