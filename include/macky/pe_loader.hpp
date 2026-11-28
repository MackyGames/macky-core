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
};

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
    std::vector<PeSection> sections_;
    std::vector<PeImport> imports_;
    std::unordered_map<uint32_t, size_t> iat_va_to_import_;
};

} // namespace macky
