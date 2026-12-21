#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {

// Indices of IMAGE_OPTIONAL_HEADER64::DataDirectory used by the loader.
enum class Pe64Dir : uint32_t {
    Export = 0,
    Import = 1,
    Resource = 2,
    Exception = 3,
    Security = 4,
    BaseReloc = 5,
    Debug = 6,
    Tls = 9,
    LoadConfig = 10,
    Iat = 12,
    DelayImport = 13,
    ClrRuntime = 14,
};

constexpr uint32_t kPe64NumDataDirectories = 16;

struct Pe64DataDirectory {
    uint32_t rva = 0;
    uint32_t size = 0;
};

struct Pe64Section {
    std::string name;
    uint32_t virtual_address = 0;
    uint32_t virtual_size = 0;
    uint32_t raw_offset = 0;
    uint32_t raw_size = 0;
    uint32_t characteristics = 0;

    bool IsReadable() const { return (characteristics & 0x40000000u) != 0; }   // IMAGE_SCN_MEM_READ
    bool IsWritable() const { return (characteristics & 0x80000000u) != 0; }   // IMAGE_SCN_MEM_WRITE
    bool IsExecutable() const { return (characteristics & 0x20000000u) != 0; } // IMAGE_SCN_MEM_EXECUTE
    bool ContainsCode() const { return (characteristics & 0x00000020u) != 0; } // IMAGE_SCN_CNT_CODE
};

// One imported function (regular import table or delay-load table).
struct Pe64Import {
    std::string dll_name;
    std::string function_name; // empty when imported by ordinal
    uint16_t ordinal = 0;      // valid when by_ordinal
    uint16_t hint = 0;         // valid when !by_ordinal
    bool by_ordinal = false;
    bool delay_load = false;
    uint32_t iat_rva = 0;      // slot the loader (or the delay helper) patches
    uint64_t iat_va = 0;
};

struct Pe64Export {
    std::string name;          // empty for ordinal-only exports
    uint32_t ordinal = 0;      // biased (Base + index)
    uint32_t rva = 0;
    std::string forwarder;     // "DLL.Func" when the RVA points inside the export directory
};

// IMAGE_RUNTIME_FUNCTION_ENTRY (.pdata on x64).
struct Pe64RuntimeFunction {
    uint32_t begin_rva = 0;
    uint32_t end_rva = 0;      // exclusive
    uint32_t unwind_info_rva = 0;
};

struct Pe64Tls {
    bool present = false;
    uint64_t start_raw_data_va = 0;
    uint64_t end_raw_data_va = 0;
    uint64_t index_va = 0;
    uint64_t callbacks_va = 0;
    uint32_t size_of_zero_fill = 0;
    uint32_t characteristics = 0;
    std::vector<uint64_t> callbacks; // callback VAs, in call order
};

/**
 * Read-only PE32+ (x86-64, machine 0x8664, magic 0x20B) parser for static
 * recompilation. Counterpart of PeImage (PE32 x86); it never touches the file
 * on disk after loading it into memory.
 */
class Pe64Image {
public:
    bool LoadFromBytes(std::vector<uint8_t> data);
    bool LoadFromFile(const std::string& path);
    const std::string& Error() const { return error_; }

    // Headers.
    uint16_t Machine() const { return machine_; }
    uint16_t FileCharacteristics() const { return file_characteristics_; }
    uint64_t ImageBase() const { return image_base_; }
    uint32_t EntryPointRva() const { return entry_point_rva_; }
    uint64_t EntryPointVa() const { return image_base_ + entry_point_rva_; }
    uint32_t SizeOfImage() const { return size_of_image_; }
    uint32_t SizeOfHeaders() const { return size_of_headers_; }
    uint32_t SectionAlignment() const { return section_alignment_; }
    uint32_t FileAlignment() const { return file_alignment_; }
    uint16_t Subsystem() const { return subsystem_; }
    uint16_t DllCharacteristics() const { return dll_characteristics_; }
    uint64_t StackReserve() const { return stack_reserve_; }
    uint64_t StackCommit() const { return stack_commit_; }
    Pe64DataDirectory DataDirectory(Pe64Dir dir) const;
    const std::array<Pe64DataDirectory, kPe64NumDataDirectories>& DataDirectories() const { return data_dirs_; }

    // Tables.
    const std::vector<Pe64Section>& Sections() const { return sections_; }
    const std::vector<Pe64Import>& Imports() const { return imports_; }
    const std::vector<Pe64Import>& DelayImports() const { return delay_imports_; }
    const std::vector<Pe64Export>& Exports() const { return exports_; }
    const std::string& ExportDllName() const { return export_dll_name_; }
    const std::vector<Pe64RuntimeFunction>& RuntimeFunctions() const { return runtime_functions_; }
    const Pe64Tls& Tls() const { return tls_; }
    const std::vector<uint8_t>& RawBytes() const { return raw_; }

    // Lookups.
    const Pe64Section* FindSectionByName(const std::string& name) const;
    const Pe64Section* FindSectionByRva(uint32_t rva) const;
    const Pe64Import* FindImportByIatVa(uint64_t va) const;   // regular and delay-load
    const Pe64Export* FindExportByName(const std::string& name) const;
    // Binary search over .pdata: the entry with begin_rva <= rva < end_rva, or nullptr.
    const Pe64RuntimeFunction* FindRuntimeFunction(uint32_t rva) const;

    // Address mapping. Fails for RVAs past the raw data of their section
    // (zero-filled at load time, no bytes in the file).
    bool RvaToOffset(uint32_t rva, uint32_t& out_offset) const;
    bool OffsetToRva(uint32_t offset, uint32_t& out_rva) const;
    bool VaToRva(uint64_t va, uint32_t& out_rva) const;
    bool VaToOffset(uint64_t va, uint32_t& out_offset) const;

    // Bounds-checked reads; nullptr / false / empty when out of range.
    const uint8_t* DataAtRva(uint32_t rva, size_t min_bytes = 1) const;
    const uint8_t* DataAtVa(uint64_t va, size_t min_bytes = 1) const;
    bool ReadU16AtRva(uint32_t rva, uint16_t& out) const;
    bool ReadU32AtRva(uint32_t rva, uint32_t& out) const;
    bool ReadU64AtRva(uint32_t rva, uint64_t& out) const;
    std::string ReadCStringAtRva(uint32_t rva, size_t max_len = 512) const;
    std::string ReadCStringAtVa(uint64_t va, size_t max_len = 512) const;

    // Replaces file bytes inside one section's raw data (decrypted-code snapshots, macky/image_snapshot.hpp).
    // The headers and tables parsed at load are not re-read. False if the range leaves the section's raw data.
    bool OverlayRva(uint32_t rva, const uint8_t* data, size_t size);

    // The image as the Windows loader leaves it at `new_base`: relocations applied to the file bytes, ImageBase changed and
    // everything parsed again. False (Error()) without relocations, or on a type x64 does not use.
    bool Rebase(uint64_t new_base);

private:
    bool Fail(const char* msg);
    // RVA -> file offset plus the bytes left in that section's raw data.
    bool MapRva(uint32_t rva, uint32_t& out_offset, size_t& out_avail) const;
    bool ParseImports();
    bool ParseDelayImports();
    bool ParseExports();
    bool ParseExceptions();
    bool ParseTls();
    // Walks an IMAGE_THUNK_DATA64 lookup table and appends one entry per thunk.
    void ReadThunks(const std::string& dll, uint32_t lookup_rva, uint32_t iat_rva, bool delay,
                    std::vector<Pe64Import>& out);

    std::vector<uint8_t> raw_;
    std::string error_;
    uint16_t machine_ = 0;
    uint16_t file_characteristics_ = 0;
    uint64_t image_base_ = 0;
    uint32_t entry_point_rva_ = 0;
    uint32_t size_of_image_ = 0;
    uint32_t size_of_headers_ = 0;
    uint32_t section_alignment_ = 0;
    uint32_t file_alignment_ = 0;
    uint16_t subsystem_ = 0;
    uint16_t dll_characteristics_ = 0;
    uint64_t stack_reserve_ = 0;
    uint64_t stack_commit_ = 0;
    std::array<Pe64DataDirectory, kPe64NumDataDirectories> data_dirs_{};
    std::vector<Pe64Section> sections_;
    std::vector<Pe64Import> imports_;
    std::vector<Pe64Import> delay_imports_;
    std::vector<Pe64Export> exports_;
    std::string export_dll_name_;
    std::vector<Pe64RuntimeFunction> runtime_functions_;
    Pe64Tls tls_;
    std::unordered_map<uint64_t, size_t> iat_va_to_import_;       // index into imports_
    std::unordered_map<uint64_t, size_t> iat_va_to_delay_import_; // index into delay_imports_
};

} // namespace macky
