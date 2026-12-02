#include "macky/pe_loader.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>

namespace macky {

namespace {

template <typename T>
bool ReadValue(const std::vector<uint8_t>& buf, size_t offset, T& out) {
    if (offset + sizeof(T) > buf.size()) {
        return false;
    }
    std::memcpy(&out, buf.data() + offset, sizeof(T));
    return true;
}

std::string ReadBoundedCString(const std::vector<uint8_t>& buf, size_t offset, size_t max_len) {
    if (offset >= buf.size()) {
        return {};
    }
    std::string result;
    const size_t limit = std::min(buf.size(), offset + max_len);
    for (size_t i = offset; i < limit; ++i) {
        if (buf[i] == 0) {
            break;
        }
        result.push_back(static_cast<char>(buf[i]));
    }
    return result;
}

} // namespace

bool PeImage::LoadFromFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return false;
    }
    const auto size = file.tellg();
    if (size <= 0) {
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(data.data()), size)) {
        return false;
    }
    return LoadFromBytes(std::move(data));
}

bool PeImage::LoadFromBytes(std::vector<uint8_t> data) {
    raw_ = std::move(data);
    sections_.clear();
    imports_.clear();
    exports_.clear();
    iat_va_to_import_.clear();
    for (auto& d : dirs_) d = PeDataDirectory{};
    size_of_headers_ = 0;
    characteristics_ = 0;

    uint16_t mz = 0;
    uint32_t e_lfanew = 0;
    if (!ReadValue(raw_, 0, mz) || mz != 0x5A4Du || !ReadValue(raw_, 0x3C, e_lfanew)) {
        return false;
    }

    uint32_t pe_sig = 0;
    if (!ReadValue(raw_, e_lfanew, pe_sig) || pe_sig != 0x00004550u) {
        return false;
    }

    const size_t file_hdr = e_lfanew + 4;
    uint16_t machine = 0;
    uint16_t num_sections = 0;
    uint16_t opt_hdr_size = 0;
    if (!ReadValue(raw_, file_hdr, machine) || machine != 0x014Cu) { // IMAGE_FILE_MACHINE_I386
        return false;
    }
    if (!ReadValue(raw_, file_hdr + 2, num_sections) || !ReadValue(raw_, file_hdr + 16, opt_hdr_size)) {
        return false;
    }
    ReadValue(raw_, file_hdr + 18, characteristics_);

    const size_t opt_hdr = file_hdr + 20;
    uint16_t magic = 0;
    if (!ReadValue(raw_, opt_hdr, magic) || magic != 0x010Bu) { // PE32
        return false;
    }

    if (!ReadValue(raw_, opt_hdr + 16, entry_point_rva_) ||
        !ReadValue(raw_, opt_hdr + 28, image_base_) ||
        !ReadValue(raw_, opt_hdr + 56, size_of_image_)) {
        return false;
    }

    ReadValue(raw_, opt_hdr + 60, size_of_headers_);
    uint32_t num_rva_and_sizes = 0;
    ReadValue(raw_, opt_hdr + 92, num_rva_and_sizes);
    for (uint32_t d = 0; d < std::min<uint32_t>(num_rva_and_sizes, 16u); ++d) {
        if (96u + d * 8u + 8u > opt_hdr_size) break;
        ReadValue(raw_, opt_hdr + 96 + d * 8, dirs_[d].rva);
        ReadValue(raw_, opt_hdr + 96 + d * 8 + 4, dirs_[d].size);
    }
    uint32_t import_dir_rva = 0;
    uint32_t import_dir_size = 0;
    if (num_rva_and_sizes >= 2 && opt_hdr_size >= 112) {
        ReadValue(raw_, opt_hdr + 96 + 8, import_dir_rva);
        ReadValue(raw_, opt_hdr + 96 + 12, import_dir_size);
    }

    const size_t section_table = opt_hdr + opt_hdr_size;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const size_t off = section_table + static_cast<size_t>(i) * 40;
        if (off + 40 > raw_.size()) {
            return false;
        }
        PeSection sec;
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

    if (import_dir_rva != 0 && import_dir_size > 0) {
        uint32_t desc_off = 0;
        if (RvaToOffset(import_dir_rva, desc_off)) {
            for (size_t idx = 0;; ++idx) {
                const size_t entry_off = desc_off + idx * 20;
                uint32_t orig_first_thunk = 0;
                uint32_t name_rva = 0;
                uint32_t first_thunk = 0;
                if (!ReadValue(raw_, entry_off, orig_first_thunk) ||
                    !ReadValue(raw_, entry_off + 12, name_rva) ||
                    !ReadValue(raw_, entry_off + 16, first_thunk)) {
                    break;
                }
                if (orig_first_thunk == 0 && name_rva == 0 && first_thunk == 0) {
                    break;
                }

                uint32_t dll_off = 0;
                if (!RvaToOffset(name_rva, dll_off)) {
                    continue;
                }
                const std::string dll_name = ReadBoundedCString(raw_, dll_off, 256);

                const uint32_t lookup_rva = (orig_first_thunk != 0) ? orig_first_thunk : first_thunk;
                uint32_t lookup_off = 0;
                if (!RvaToOffset(lookup_rva, lookup_off)) {
                    continue;
                }

                for (uint32_t t = 0;; ++t) {
                    uint32_t thunk_val = 0;
                    if (!ReadValue(raw_, lookup_off + t * 4, thunk_val) || thunk_val == 0) {
                        break;
                    }
                    if ((thunk_val & 0x80000000u) != 0) {
                        const uint16_t ord = static_cast<uint16_t>(thunk_val & 0xFFFFu);
                        std::string lower_dll = dll_name;
                        for (char& ch : lower_dll) {
                            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                        }
                        const char* ord_name = nullptr;
                        if (lower_dll == "ws2_32.dll" || lower_dll == "wsock32.dll") {
                            switch (ord) {
                                case 1: ord_name = "accept"; break;
                                case 2: ord_name = "bind"; break;
                                case 3: ord_name = "closesocket"; break;
                                case 4: ord_name = "connect"; break;
                                case 5: ord_name = "getpeername"; break;
                                case 6: ord_name = "getsockname"; break;
                                case 7: ord_name = "getsockopt"; break;
                                case 8: ord_name = "htonl"; break;
                                case 9: ord_name = "htons"; break;
                                case 10: ord_name = "ioctlsocket"; break;
                                case 11: ord_name = "inet_addr"; break;
                                case 12: ord_name = "inet_ntoa"; break;
                                case 13: ord_name = "listen"; break;
                                case 14: ord_name = "ntohl"; break;
                                case 15: ord_name = "ntohs"; break;
                                case 16: ord_name = "recv"; break;
                                case 17: ord_name = "recvfrom"; break;
                                case 18: ord_name = "select"; break;
                                case 19: ord_name = "send"; break;
                                case 20: ord_name = "sendto"; break;
                                case 21: ord_name = "setsockopt"; break;
                                case 22: ord_name = "shutdown"; break;
                                case 23: ord_name = "socket"; break;
                                case 52: ord_name = "gethostbyname"; break;
                                case 57: ord_name = "gethostname"; break;
                                case 101: ord_name = "WSAAsyncSelect"; break;
                                case 111: ord_name = "WSAGetLastError"; break;
                                case 112: ord_name = "WSASetLastError"; break;
                                case 115: ord_name = "WSAStartup"; break;
                                case 116: ord_name = "WSACleanup"; break;
                                case 151: ord_name = "__WSAFDIsSet"; break;
                                default: break;
                            }
                        } else if (lower_dll == "oleaut32.dll") {
                            switch (ord) {
                                case 2: ord_name = "SysAllocString"; break;
                                case 4: ord_name = "SysAllocStringLen"; break;
                                case 6: ord_name = "SysFreeString"; break;
                                case 7: ord_name = "SysStringLen"; break;
                                case 8: ord_name = "VariantInit"; break;
                                case 9: ord_name = "VariantClear"; break;
                                case 10: ord_name = "VariantCopy"; break;
                                case 150: ord_name = "SysAllocStringByteLen"; break;
                                default: break;
                            }
                        } else if (lower_dll == "dsound.dll") {
                            if (ord == 1) ord_name = "DirectSoundCreate";
                        }
                        PeImport imp;
                        imp.dll_name = dll_name;
                        imp.function_name = ord_name ? std::string(ord_name) : (dll_name + "#" + std::to_string(ord));
                        imp.iat_rva = first_thunk + t * 4;
                        imp.iat_va = image_base_ + imp.iat_rva;
                        imp.ordinal = ord;
                        imp.by_ordinal = true;
                        iat_va_to_import_[imp.iat_va] = imports_.size();
                        imports_.push_back(std::move(imp));
                        continue;
                    }
                    uint32_t hint_name_off = 0;
                    if (!RvaToOffset(thunk_val, hint_name_off)) {
                        continue;
                    }
                    PeImport imp;
                    imp.dll_name = dll_name;
                    imp.function_name = ReadBoundedCString(raw_, hint_name_off + 2, 256);
                    imp.iat_rva = first_thunk + t * 4;
                    imp.iat_va = image_base_ + imp.iat_rva;
                    iat_va_to_import_[imp.iat_va] = imports_.size();
                    imports_.push_back(std::move(imp));
                }
            }
        }
    }

    // Export directory (IMAGE_EXPORT_DIRECTORY): what GetProcAddress resolves in a guest DLL.
    const PeDataDirectory exp = dirs_[static_cast<uint32_t>(PeDir::Export)];
    uint32_t exp_off = 0;
    if (exp.rva != 0 && exp.size >= 40 && RvaToOffset(exp.rva, exp_off)) {
        uint32_t ord_base = 0, n_funcs = 0, n_names = 0, funcs_rva = 0, names_rva = 0, ords_rva = 0;
        ReadValue(raw_, exp_off + 16, ord_base);
        ReadValue(raw_, exp_off + 20, n_funcs);
        ReadValue(raw_, exp_off + 24, n_names);
        ReadValue(raw_, exp_off + 28, funcs_rva);
        ReadValue(raw_, exp_off + 32, names_rva);
        ReadValue(raw_, exp_off + 36, ords_rva);
        uint32_t funcs_off = 0, names_off = 0, ords_off = 0;
        if (n_funcs <= 0x10000u && n_names <= n_funcs && RvaToOffset(funcs_rva, funcs_off) &&
            (n_names == 0 || (RvaToOffset(names_rva, names_off) && RvaToOffset(ords_rva, ords_off)))) {
            std::vector<std::string> names(n_funcs);
            for (uint32_t i = 0; i < n_names; ++i) {
                uint32_t name_rva = 0, name_off = 0;
                uint16_t idx = 0;
                if (!ReadValue(raw_, names_off + i * 4, name_rva) || !ReadValue(raw_, ords_off + i * 2, idx)) break;
                if (idx < n_funcs && RvaToOffset(name_rva, name_off)) names[idx] = ReadBoundedCString(raw_, name_off, 256);
            }
            for (uint32_t i = 0; i < n_funcs; ++i) {
                uint32_t rva = 0;
                if (!ReadValue(raw_, funcs_off + i * 4, rva) || rva == 0) continue;
                PeExport e;
                e.name = names[i];
                e.ordinal = static_cast<uint16_t>(ord_base + i);
                e.rva = rva;
                uint32_t fwd_off = 0;
                if (rva >= exp.rva && rva < exp.rva + exp.size && RvaToOffset(rva, fwd_off)) {
                    e.forwarder = ReadBoundedCString(raw_, fwd_off, 256);
                }
                exports_.push_back(std::move(e));
            }
        }
    }

    return true;
}

PeDataDirectory PeImage::DataDirectory(PeDir dir) const {
    const uint32_t i = static_cast<uint32_t>(dir);
    return i < 16 ? dirs_[i] : PeDataDirectory{};
}

const PeExport* PeImage::FindExport(const std::string& name) const {
    for (const auto& e : exports_) {
        if (!e.name.empty() && e.name == name) return &e;
    }
    return nullptr;
}

const PeExport* PeImage::FindExportByOrdinal(uint16_t ordinal) const {
    for (const auto& e : exports_) {
        if (e.ordinal == ordinal) return &e;
    }
    return nullptr;
}

bool PeImage::RelocationRvas(std::vector<uint32_t>& out) const {
    out.clear();
    const PeDataDirectory rel = dirs_[static_cast<uint32_t>(PeDir::BaseReloc)];
    if (rel.rva == 0 || rel.size == 0) return true;
    uint32_t off = 0;
    if (!RvaToOffset(rel.rva, off)) return false;
    size_t pos = off;
    const size_t end = std::min<size_t>(raw_.size(), static_cast<size_t>(off) + rel.size);
    while (pos + 8 <= end) {
        uint32_t page_rva = 0, block_size = 0;
        ReadValue(raw_, pos, page_rva);
        ReadValue(raw_, pos + 4, block_size);
        if (block_size < 8 || pos + block_size > end) return block_size == 0; // trailing zero padding is fine
        for (size_t e = pos + 8; e + 2 <= pos + block_size; e += 2) {
            uint16_t entry = 0;
            ReadValue(raw_, e, entry);
            const uint16_t type = entry >> 12;
            if (type == 0) continue;           // IMAGE_REL_BASED_ABSOLUTE: padding
            if (type != 3) return false;       // only HIGHLOW exists in a PE32 for x86
            out.push_back(page_rva + (entry & 0x0FFFu));
        }
        pos += block_size;
    }
    return true;
}

bool PeImage::OverlayRva(uint32_t rva, const uint8_t* data, size_t size) {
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

const PeImport* PeImage::FindImportByIatVa(uint32_t va) const {
    auto it = iat_va_to_import_.find(va);
    if (it == iat_va_to_import_.end()) {
        return nullptr;
    }
    return &imports_[it->second];
}

const PeSection* PeImage::FindSectionByName(const std::string& name) const {
    for (const auto& s : sections_) {
        if (s.name == name) {
            return &s;
        }
    }
    return nullptr;
}

bool PeImage::RvaToOffset(uint32_t rva, uint32_t& out_offset) const {
    for (const auto& s : sections_) {
        const uint32_t span = std::max(s.virtual_size, s.raw_size);
        if (rva >= s.virtual_address && rva < s.virtual_address + span) {
            const uint32_t delta = rva - s.virtual_address;
            if (delta < s.raw_size && s.raw_offset + delta <= raw_.size()) {
                out_offset = s.raw_offset + delta;
                return true;
            }
        }
    }
    return false;
}

bool PeImage::VaToOffset(uint32_t va, uint32_t& out_offset) const {
    if (va < image_base_) {
        return false;
    }
    return RvaToOffset(va - image_base_, out_offset);
}

const uint8_t* PeImage::DataAtVa(uint32_t va, size_t min_bytes) const {
    uint32_t off = 0;
    if (!VaToOffset(va, off)) {
        return nullptr;
    }
    if (off + min_bytes > raw_.size()) {
        return nullptr;
    }
    return raw_.data() + off;
}

std::string PeImage::ReadCStringAtVa(uint32_t va, size_t max_len) const {
    uint32_t off = 0;
    if (!VaToOffset(va, off)) {
        return {};
    }
    return ReadBoundedCString(raw_, off, max_len);
}

} // namespace macky
