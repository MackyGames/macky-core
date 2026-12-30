#include "macky/x64_recomp/pe64_loader.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace macky {

namespace {

// Hard caps so a malformed table cannot make the parser walk forever.
constexpr size_t kMaxImportDescriptors = 1u << 16;
constexpr size_t kMaxThunksPerDll = 1u << 20;
constexpr size_t kMaxTlsCallbacks = 1u << 12;

template <typename T>
bool ReadValue(const std::vector<uint8_t>& buf, size_t offset, T& out) {
    if (offset > buf.size() || sizeof(T) > buf.size() - offset) {
        return false;
    }
    std::memcpy(&out, buf.data() + offset, sizeof(T));
    return true;
}

} // namespace

bool Pe64Image::Fail(const char* msg) {
    error_ = msg;
    return false;
}

bool Pe64Image::LoadFromFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return Fail("cannot open file");
    }
    const auto size = file.tellg();
    if (size <= 0) {
        return Fail("empty file");
    }
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(data.data()), size)) {
        return Fail("short read");
    }
    return LoadFromBytes(std::move(data));
}

bool Pe64Image::LoadFromBytes(std::vector<uint8_t> data) {
    *this = Pe64Image{};
    raw_ = std::move(data);

    uint16_t mz = 0;
    uint32_t e_lfanew = 0;
    if (!ReadValue(raw_, 0, mz) || mz != 0x5A4Du || !ReadValue(raw_, 0x3C, e_lfanew)) {
        return Fail("missing MZ header");
    }
    uint32_t pe_sig = 0;
    if (!ReadValue(raw_, e_lfanew, pe_sig) || pe_sig != 0x00004550u) {
        return Fail("missing PE signature");
    }

    // IMAGE_FILE_HEADER
    const size_t file_hdr = static_cast<size_t>(e_lfanew) + 4;
    uint16_t num_sections = 0;
    uint16_t opt_hdr_size = 0;
    if (!ReadValue(raw_, file_hdr, machine_) || !ReadValue(raw_, file_hdr + 2, num_sections) ||
        !ReadValue(raw_, file_hdr + 16, opt_hdr_size) || !ReadValue(raw_, file_hdr + 18, file_characteristics_)) {
        return Fail("truncated file header");
    }
    if (machine_ != 0x8664u) { // IMAGE_FILE_MACHINE_AMD64
        return Fail("machine is not AMD64");
    }

    // IMAGE_OPTIONAL_HEADER64
    const size_t opt = file_hdr + 20;
    uint16_t magic = 0;
    if (!ReadValue(raw_, opt, magic) || magic != 0x020Bu) {
        return Fail("optional header is not PE32+");
    }
    if (opt_hdr_size < 112) {
        return Fail("optional header too small");
    }
    uint32_t num_rva_and_sizes = 0;
    if (!ReadValue(raw_, opt + 16, entry_point_rva_) || !ReadValue(raw_, opt + 24, image_base_) ||
        !ReadValue(raw_, opt + 32, section_alignment_) || !ReadValue(raw_, opt + 36, file_alignment_) ||
        !ReadValue(raw_, opt + 56, size_of_image_) || !ReadValue(raw_, opt + 60, size_of_headers_) ||
        !ReadValue(raw_, opt + 68, subsystem_) || !ReadValue(raw_, opt + 70, dll_characteristics_) ||
        !ReadValue(raw_, opt + 72, stack_reserve_) || !ReadValue(raw_, opt + 80, stack_commit_) ||
        !ReadValue(raw_, opt + 108, num_rva_and_sizes)) {
        return Fail("truncated optional header");
    }
    const uint32_t dirs_in_header = (opt_hdr_size - 112u) / 8u;
    const uint32_t num_dirs = std::min({num_rva_and_sizes, dirs_in_header, kPe64NumDataDirectories});
    for (uint32_t i = 0; i < num_dirs; ++i) {
        ReadValue(raw_, opt + 112 + i * 8, data_dirs_[i].rva);
        ReadValue(raw_, opt + 112 + i * 8 + 4, data_dirs_[i].size);
    }

    const size_t section_table = opt + opt_hdr_size;
    sections_.reserve(num_sections);
    for (uint16_t i = 0; i < num_sections; ++i) {
        const size_t off = section_table + static_cast<size_t>(i) * 40;
        if (off + 40 > raw_.size()) {
            return Fail("truncated section table");
        }
        Pe64Section sec;
        char name_buf[9]{};
        std::memcpy(name_buf, raw_.data() + off, 8);
        sec.name = name_buf;
        ReadValue(raw_, off + 8, sec.virtual_size);
        ReadValue(raw_, off + 12, sec.virtual_address);
        ReadValue(raw_, off + 16, sec.raw_size);
        ReadValue(raw_, off + 20, sec.raw_offset);
        ReadValue(raw_, off + 36, sec.characteristics);
        sections_.push_back(std::move(sec));
    }

    // Every table is optional, but one whose directory points out of the file
    // fails the load (Error() says which) instead of yielding half a table.
    if (!ParseImports() || !ParseDelayImports() || !ParseExports() || !ParseExceptions() || !ParseTls()) {
        return false;
    }
    return true;
}

Pe64DataDirectory Pe64Image::DataDirectory(Pe64Dir dir) const {
    const auto idx = static_cast<uint32_t>(dir);
    return idx < kPe64NumDataDirectories ? data_dirs_[idx] : Pe64DataDirectory{};
}

// ---------------------------------------------------------------------------
// Address mapping and safe reads
// ---------------------------------------------------------------------------

const Pe64Section* Pe64Image::FindSectionByName(const std::string& name) const {
    for (const auto& sec : sections_) {
        if (sec.name == name) {
            return &sec;
        }
    }
    return nullptr;
}

const Pe64Section* Pe64Image::FindSectionByRva(uint32_t rva) const {
    for (const auto& sec : sections_) {
        const uint64_t span = std::max(sec.virtual_size, sec.raw_size);
        if (rva >= sec.virtual_address && static_cast<uint64_t>(rva) < sec.virtual_address + span) {
            return &sec;
        }
    }
    return nullptr;
}

bool Pe64Image::MapRva(uint32_t rva, uint32_t& out_offset, size_t& out_avail) const {
    if (rva < size_of_headers_ && rva < raw_.size()) {
        out_offset = rva;
        out_avail = std::min<size_t>(size_of_headers_, raw_.size()) - rva;
        return true;
    }
    const Pe64Section* sec = FindSectionByRva(rva);
    if (sec == nullptr) {
        return false;
    }
    const uint32_t delta = rva - sec->virtual_address;
    if (delta >= sec->raw_size) {
        return false; // zero-fill tail: no bytes on disk
    }
    const uint64_t off = static_cast<uint64_t>(sec->raw_offset) + delta;
    if (off >= raw_.size()) {
        return false;
    }
    out_offset = static_cast<uint32_t>(off);
    out_avail = std::min<uint64_t>(sec->raw_size - delta, raw_.size() - off);
    return true;
}

bool Pe64Image::Rebase(uint64_t new_base) {
    if (new_base == image_base_) return true;
    const Pe64DataDirectory dir = DataDirectory(Pe64Dir::BaseReloc);
    if (dir.rva == 0 || dir.size == 0) return Fail("no relocations: the image only loads at its base");
    const uint64_t delta = new_base - image_base_;
    std::vector<uint8_t> raw = raw_;
    for (uint32_t pos = 0; pos + 8 <= dir.size;) {
        uint32_t page = 0, block = 0;
        if (!ReadU32AtRva(dir.rva + pos, page) || !ReadU32AtRva(dir.rva + pos + 4, block)) break;
        if (block < 8 || block > dir.size - pos) break;
        for (uint32_t i = 0; i < (block - 8) / 2; ++i) {
            uint16_t ent = 0;
            if (!ReadU16AtRva(dir.rva + pos + 8 + i * 2, ent) || (ent >> 12) == 0) continue;
            if ((ent >> 12) != 10) return Fail("relocation type other than DIR64");
            uint32_t off = 0;
            if (!RvaToOffset(page + (ent & 0xFFFu), off) || off + 8ull > raw.size()) return Fail("relocation outside the file data");
            uint64_t v = 0;
            std::memcpy(&v, &raw[off], 8);
            v += delta;
            std::memcpy(&raw[off], &v, 8);
        }
        pos += block;
    }
    uint32_t pe = 0;
    std::memcpy(&pe, &raw[0x3C], 4);
    std::memcpy(&raw[pe + 24 + 24], &new_base, 8); // OptionalHeader.ImageBase
    return LoadFromBytes(std::move(raw));
}

bool Pe64Image::OverlayRva(uint32_t rva, const uint8_t* data, size_t size) {
    if (size == 0) return true;
    for (const auto& sec : sections_) {
        if (rva < sec.virtual_address || static_cast<uint64_t>(rva) + size > static_cast<uint64_t>(sec.virtual_address) + sec.raw_size) continue;
        const uint64_t off = static_cast<uint64_t>(sec.raw_offset) + (rva - sec.virtual_address);
        if (off + size > raw_.size()) return false;
        std::memcpy(raw_.data() + off, data, size);
        return true;
    }
    return false;
}

bool Pe64Image::RvaToOffset(uint32_t rva, uint32_t& out_offset) const {
    size_t avail = 0;
    return MapRva(rva, out_offset, avail);
}

bool Pe64Image::OffsetToRva(uint32_t offset, uint32_t& out_rva) const {
    if (offset < size_of_headers_) {
        out_rva = offset;
        return true;
    }
    for (const auto& sec : sections_) {
        if (offset >= sec.raw_offset && static_cast<uint64_t>(offset) < static_cast<uint64_t>(sec.raw_offset) + sec.raw_size) {
            out_rva = sec.virtual_address + (offset - sec.raw_offset);
            return true;
        }
    }
    return false;
}

bool Pe64Image::VaToRva(uint64_t va, uint32_t& out_rva) const {
    if (va < image_base_ || va - image_base_ >= size_of_image_) {
        return false;
    }
    out_rva = static_cast<uint32_t>(va - image_base_);
    return true;
}

bool Pe64Image::VaToOffset(uint64_t va, uint32_t& out_offset) const {
    uint32_t rva = 0;
    return VaToRva(va, rva) && RvaToOffset(rva, out_offset);
}

const uint8_t* Pe64Image::DataAtRva(uint32_t rva, size_t min_bytes) const {
    uint32_t off = 0;
    size_t avail = 0;
    if (!MapRva(rva, off, avail) || min_bytes > avail) {
        return nullptr; // never reads past the raw data of the section
    }
    return raw_.data() + off;
}

const uint8_t* Pe64Image::DataAtVa(uint64_t va, size_t min_bytes) const {
    uint32_t rva = 0;
    return VaToRva(va, rva) ? DataAtRva(rva, min_bytes) : nullptr;
}

bool Pe64Image::ReadU16AtRva(uint32_t rva, uint16_t& out) const {
    const uint8_t* p = DataAtRva(rva, sizeof(out));
    if (p == nullptr) {
        return false;
    }
    std::memcpy(&out, p, sizeof(out));
    return true;
}

bool Pe64Image::ReadU32AtRva(uint32_t rva, uint32_t& out) const {
    const uint8_t* p = DataAtRva(rva, sizeof(out));
    if (p == nullptr) {
        return false;
    }
    std::memcpy(&out, p, sizeof(out));
    return true;
}

bool Pe64Image::ReadU64AtRva(uint32_t rva, uint64_t& out) const {
    const uint8_t* p = DataAtRva(rva, sizeof(out));
    if (p == nullptr) {
        return false;
    }
    std::memcpy(&out, p, sizeof(out));
    return true;
}

std::string Pe64Image::ReadCStringAtRva(uint32_t rva, size_t max_len) const {
    uint32_t off = 0;
    size_t avail = 0;
    if (!MapRva(rva, off, avail)) {
        return {};
    }
    const size_t len = std::min(avail, max_len);
    const auto* begin = raw_.data() + off;
    const auto* end = static_cast<const uint8_t*>(std::memchr(begin, 0, len));
    return std::string(reinterpret_cast<const char*>(begin), end != nullptr ? static_cast<size_t>(end - begin) : len);
}

std::string Pe64Image::ReadCStringAtVa(uint64_t va, size_t max_len) const {
    uint32_t rva = 0;
    return VaToRva(va, rva) ? ReadCStringAtRva(rva, max_len) : std::string{};
}

// ---------------------------------------------------------------------------
// Imports (DataDirectory[1]) and delay-load imports (DataDirectory[13])
// ---------------------------------------------------------------------------

void Pe64Image::ReadThunks(const std::string& dll, uint32_t lookup_rva, uint32_t iat_rva, bool delay,
                           std::vector<Pe64Import>& out) {
    for (size_t t = 0; t < kMaxThunksPerDll; ++t) {
        uint64_t thunk = 0;
        if (!ReadU64AtRva(static_cast<uint32_t>(lookup_rva + t * 8), thunk) || thunk == 0) {
            break;
        }
        Pe64Import imp;
        imp.dll_name = dll;
        imp.delay_load = delay;
        imp.iat_rva = static_cast<uint32_t>(iat_rva + t * 8);
        imp.iat_va = image_base_ + imp.iat_rva;
        if ((thunk & 0x8000000000000000ull) != 0) { // IMAGE_ORDINAL_FLAG64
            imp.by_ordinal = true;
            imp.ordinal = static_cast<uint16_t>(thunk & 0xFFFFu);
        } else {
            // IMAGE_IMPORT_BY_NAME: WORD Hint; CHAR Name[]
            const auto hint_name_rva = static_cast<uint32_t>(thunk & 0x7FFFFFFFu);
            ReadU16AtRva(hint_name_rva, imp.hint);
            imp.function_name = ReadCStringAtRva(hint_name_rva + 2, 512);
        }
        out.push_back(std::move(imp));
    }
}

bool Pe64Image::ParseImports() {
    const Pe64DataDirectory dir = data_dirs_[static_cast<uint32_t>(Pe64Dir::Import)];
    if (dir.rva == 0 || dir.size == 0) {
        return true;
    }
    for (size_t i = 0; i < kMaxImportDescriptors; ++i) {
        // IMAGE_IMPORT_DESCRIPTOR (20 bytes)
        const auto desc = static_cast<uint32_t>(dir.rva + i * 20);
        uint32_t orig_first_thunk = 0;
        uint32_t name_rva = 0;
        uint32_t first_thunk = 0;
        if (!ReadU32AtRva(desc, orig_first_thunk) || !ReadU32AtRva(desc + 12, name_rva) ||
            !ReadU32AtRva(desc + 16, first_thunk)) {
            return Fail("import descriptor out of bounds");
        }
        if (orig_first_thunk == 0 && name_rva == 0 && first_thunk == 0) {
            break;
        }
        const std::string dll = ReadCStringAtRva(name_rva, 256);
        const uint32_t lookup = orig_first_thunk != 0 ? orig_first_thunk : first_thunk;
        ReadThunks(dll, lookup, first_thunk, false, imports_);
    }
    for (size_t i = 0; i < imports_.size(); ++i) {
        iat_va_to_import_.emplace(imports_[i].iat_va, i);
    }
    return true;
}

bool Pe64Image::ParseDelayImports() {
    const Pe64DataDirectory dir = data_dirs_[static_cast<uint32_t>(Pe64Dir::DelayImport)];
    if (dir.rva == 0 || dir.size == 0) {
        return true;
    }
    for (size_t i = 0; i < kMaxImportDescriptors; ++i) {
        // IMAGE_DELAYLOAD_DESCRIPTOR (32 bytes)
        const auto desc = static_cast<uint32_t>(dir.rva + i * 32);
        uint32_t attributes = 0;
        uint32_t name = 0;
        uint32_t iat = 0;
        uint32_t int_table = 0;
        if (!ReadU32AtRva(desc, attributes) || !ReadU32AtRva(desc + 4, name) ||
            !ReadU32AtRva(desc + 12, iat) || !ReadU32AtRva(desc + 16, int_table)) {
            return Fail("delay-import descriptor out of bounds");
        }
        if (name == 0 && iat == 0 && int_table == 0) {
            break;
        }
        // Attributes bit 0 = RvaBased. Old (VC6) descriptors store VAs; convert them.
        if ((attributes & 1u) == 0) {
            const auto to_rva = [this](uint32_t v) {
                return v >= image_base_ ? static_cast<uint32_t>(v - image_base_) : v;
            };
            name = to_rva(name);
            iat = to_rva(iat);
            int_table = to_rva(int_table);
        }
        const std::string dll = ReadCStringAtRva(name, 256);
        ReadThunks(dll, int_table, iat, true, delay_imports_);
    }
    for (size_t i = 0; i < delay_imports_.size(); ++i) {
        iat_va_to_delay_import_.emplace(delay_imports_[i].iat_va, i);
    }
    return true;
}

const Pe64Import* Pe64Image::FindImportByIatVa(uint64_t va) const {
    if (auto it = iat_va_to_import_.find(va); it != iat_va_to_import_.end()) {
        return &imports_[it->second];
    }
    if (auto it = iat_va_to_delay_import_.find(va); it != iat_va_to_delay_import_.end()) {
        return &delay_imports_[it->second];
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Exports (DataDirectory[0])
// ---------------------------------------------------------------------------

bool Pe64Image::ParseExports() {
    const Pe64DataDirectory dir = data_dirs_[static_cast<uint32_t>(Pe64Dir::Export)];
    if (dir.rva == 0 || dir.size == 0) {
        return true;
    }
    // IMAGE_EXPORT_DIRECTORY (40 bytes)
    uint32_t name_rva = 0, base = 0, num_functions = 0, num_names = 0;
    uint32_t functions_rva = 0, names_rva = 0, ordinals_rva = 0;
    if (!ReadU32AtRva(dir.rva + 12, name_rva) || !ReadU32AtRva(dir.rva + 16, base) ||
        !ReadU32AtRva(dir.rva + 20, num_functions) || !ReadU32AtRva(dir.rva + 24, num_names) ||
        !ReadU32AtRva(dir.rva + 28, functions_rva) || !ReadU32AtRva(dir.rva + 32, names_rva) ||
        !ReadU32AtRva(dir.rva + 36, ordinals_rva)) {
        return Fail("export directory out of bounds");
    }
    if (DataAtRva(functions_rva, static_cast<size_t>(num_functions) * 4) == nullptr ||
        DataAtRva(names_rva, static_cast<size_t>(num_names) * 4) == nullptr ||
        DataAtRva(ordinals_rva, static_cast<size_t>(num_names) * 2) == nullptr) {
        if (num_functions != 0 || num_names != 0) {
            return Fail("export arrays out of bounds");
        }
    }
    export_dll_name_ = ReadCStringAtRva(name_rva, 256);

    std::vector<std::string> names(num_functions);
    for (uint32_t i = 0; i < num_names; ++i) {
        uint32_t fn_name_rva = 0;
        uint16_t index = 0;
        ReadU32AtRva(names_rva + i * 4, fn_name_rva);
        ReadU16AtRva(ordinals_rva + i * 2, index);
        if (index < num_functions) {
            names[index] = ReadCStringAtRva(fn_name_rva, 512);
        }
    }
    for (uint32_t i = 0; i < num_functions; ++i) {
        uint32_t rva = 0;
        ReadU32AtRva(functions_rva + i * 4, rva);
        if (rva == 0) {
            continue; // hole in the ordinal range
        }
        Pe64Export exp;
        exp.name = std::move(names[i]);
        exp.ordinal = base + i;
        exp.rva = rva;
        if (rva >= dir.rva && static_cast<uint64_t>(rva) < static_cast<uint64_t>(dir.rva) + dir.size) {
            exp.forwarder = ReadCStringAtRva(rva, 256);
        }
        exports_.push_back(std::move(exp));
    }
    return true;
}

const Pe64Export* Pe64Image::FindExportByName(const std::string& name) const {
    for (const auto& exp : exports_) {
        if (exp.name == name) {
            return &exp;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Exceptions / .pdata (DataDirectory[3])
// ---------------------------------------------------------------------------

bool Pe64Image::ParseExceptions() {
    const Pe64DataDirectory dir = data_dirs_[static_cast<uint32_t>(Pe64Dir::Exception)];
    if (dir.rva == 0 || dir.size == 0) {
        return true;
    }
    const size_t count = dir.size / 12;
    const uint8_t* p = DataAtRva(dir.rva, count * 12);
    if (p == nullptr) {
        return Fail(".pdata out of bounds");
    }
    runtime_functions_.resize(count);
    for (size_t i = 0; i < count; ++i) {
        std::memcpy(&runtime_functions_[i].begin_rva, p + i * 12, 4);
        std::memcpy(&runtime_functions_[i].end_rva, p + i * 12 + 4, 4);
        std::memcpy(&runtime_functions_[i].unwind_info_rva, p + i * 12 + 8, 4);
    }
    // The x64 ABI requires .pdata sorted by begin_rva; keep the invariant even
    // for sloppy linkers so FindRuntimeFunction can binary-search.
    if (!std::is_sorted(runtime_functions_.begin(), runtime_functions_.end(),
                        [](const auto& a, const auto& b) { return a.begin_rva < b.begin_rva; })) {
        std::sort(runtime_functions_.begin(), runtime_functions_.end(),
                  [](const auto& a, const auto& b) { return a.begin_rva < b.begin_rva; });
    }
    return true;
}

const Pe64RuntimeFunction* Pe64Image::FindRuntimeFunction(uint32_t rva) const {
    auto it = std::upper_bound(runtime_functions_.begin(), runtime_functions_.end(), rva,
                               [](uint32_t value, const Pe64RuntimeFunction& rf) { return value < rf.begin_rva; });
    if (it == runtime_functions_.begin()) {
        return nullptr;
    }
    --it;
    return rva < it->end_rva ? &*it : nullptr;
}

// ---------------------------------------------------------------------------
// TLS (DataDirectory[9])
// ---------------------------------------------------------------------------

bool Pe64Image::ParseTls() {
    const Pe64DataDirectory dir = data_dirs_[static_cast<uint32_t>(Pe64Dir::Tls)];
    if (dir.rva == 0 || dir.size == 0) {
        return true;
    }
    // IMAGE_TLS_DIRECTORY64 (40 bytes); its pointers are VAs.
    if (!ReadU64AtRva(dir.rva, tls_.start_raw_data_va) || !ReadU64AtRva(dir.rva + 8, tls_.end_raw_data_va) ||
        !ReadU64AtRva(dir.rva + 16, tls_.index_va) || !ReadU64AtRva(dir.rva + 24, tls_.callbacks_va) ||
        !ReadU32AtRva(dir.rva + 32, tls_.size_of_zero_fill) || !ReadU32AtRva(dir.rva + 36, tls_.characteristics)) {
        return Fail("TLS directory out of bounds");
    }
    tls_.present = true;
    uint32_t cb_rva = 0;
    if (tls_.callbacks_va == 0 || !VaToRva(tls_.callbacks_va, cb_rva)) {
        return true;
    }
    for (size_t i = 0; i < kMaxTlsCallbacks; ++i) {
        uint64_t cb = 0;
        if (!ReadU64AtRva(static_cast<uint32_t>(cb_rva + i * 8), cb) || cb == 0) {
            break;
        }
        tls_.callbacks.push_back(cb);
    }
    return true;
}

} // namespace macky
