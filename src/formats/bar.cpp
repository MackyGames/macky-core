#include "macky/formats/bar.hpp"

#include <cstdio>
#include <cstring>

namespace macky::formats {

namespace {

constexpr char kMagic[4] = {'E', 'S', 'P', 'N'};
constexpr uint32_t kVersion = 6;
constexpr uint32_t kEndianMark = 0x44332211;
constexpr uint64_t kHeaderSize = 0x130;
constexpr uint64_t kMaxTable = 256ull * 1024 * 1024; // sanity cap for the table read from disk

void SetError(std::string* error, const std::string& msg) {
    if (error) *error = msg;
}

class Reader {
public:
    Reader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
    bool ok() const { return ok_; }
    const uint8_t* Take(size_t n) {
        if (!ok_ || n > size_ || pos_ > size_ - n) {
            ok_ = false;
            return nullptr;
        }
        const uint8_t* p = data_ + pos_;
        pos_ += n;
        return p;
    }
    uint32_t U32() {
        const uint8_t* p = Take(4);
        uint32_t v = 0;
        if (p) std::memcpy(&v, p, 4);
        return v;
    }
    uint64_t U64() {
        const uint8_t* p = Take(8);
        uint64_t v = 0;
        if (p) std::memcpy(&v, p, 8);
        return v;
    }
    std::string WStr() {
        const uint32_t n = U32();
        if (n > size_) {
            ok_ = false;
            return {};
        }
        const uint8_t* p = Take(static_cast<size_t>(n) * 2);
        std::string out;
        if (!p) return out;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t c = p[2 * i] | (p[2 * i + 1] << 8);
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) {
                const uint32_t lo = p[2 * i + 2] | (p[2 * i + 3] << 8);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                    ++i;
                }
            }
            if (c < 0x80) {
                out.push_back(static_cast<char>(c));
            } else if (c < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (c >> 6)));
                out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            } else if (c < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (c >> 12)));
                out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xF0 | (c >> 18)));
                out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            }
        }
        return out;
    }

private:
    const uint8_t* data_;
    size_t size_;
    size_t pos_ = 0;
    bool ok_ = true;
};

void PutU32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void PutU64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
// UTF-8 -> wstr. Encodes BMP and supplementary code points.
void PutWStr(std::vector<uint8_t>& b, const std::string& s) {
    std::vector<uint16_t> units;
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp = c;
        size_t len = 1;
        if (c >= 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07u) << 18) | ((s[i + 1] & 0x3Fu) << 12) | ((s[i + 2] & 0x3Fu) << 6) | (s[i + 3] & 0x3Fu);
            len = 4;
        } else if (c >= 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) | ((s[i + 1] & 0x3Fu) << 6) | (s[i + 2] & 0x3Fu);
            len = 3;
        } else if (c >= 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (s[i + 1] & 0x3Fu);
            len = 2;
        }
        i += len;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            units.push_back(static_cast<uint16_t>(0xD800 + (cp >> 10)));
            units.push_back(static_cast<uint16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            units.push_back(static_cast<uint16_t>(cp));
        }
    }
    PutU32(b, static_cast<uint32_t>(units.size()));
    for (uint16_t u : units) {
        b.push_back(static_cast<uint8_t>(u & 0xFF));
        b.push_back(static_cast<uint8_t>(u >> 8));
    }
}

} // namespace

std::string BarEntry::NormalizedName() const {
    std::string s = name;
    for (char& c : s) {
        if (c == '\\') c = '/';
    }
    return s;
}

bool Bar::ReadAt(uint64_t offset, void* dst, size_t n) const {
    if (n == 0) return mode_ != Mode::None;
    if (mode_ == Mode::Memory) {
        if (offset > memory_.size() || n > memory_.size() - offset) return false;
        std::memcpy(dst, memory_.data() + offset, n);
        return true;
    }
    if (mode_ == Mode::Host) {
        auto* f = static_cast<std::FILE*>(file_);
        if (fseeko(f, static_cast<off_t>(offset), SEEK_SET) != 0) return false;
        return std::fread(dst, 1, n, f) == n;
    }
    return false;
}

bool Bar::ParseHeaderAndTable(uint64_t total_size, std::string* error) {
    if (total_size < kHeaderSize) {
        SetError(error, "file too short for a BAR header");
        return false;
    }
    uint8_t hdr[kHeaderSize];
    if (!ReadAt(0, hdr, sizeof(hdr))) {
        SetError(error, "cannot read the BAR header");
        return false;
    }
    uint32_t version = 0, mark = 0;
    std::memcpy(&version, hdr + 4, 4);
    std::memcpy(&mark, hdr + 8, 4);
    if (std::memcmp(hdr, kMagic, 4) != 0) {
        SetError(error, "invalid BAR magic (expected ESPN)");
        return false;
    }
    if (version != kVersion) {
        SetError(error, "BAR version " + std::to_string(version) + " not supported (expected 6)");
        return false;
    }
    if (mark != kEndianMark) {
        SetError(error, "byte-order mark 0x44332211 missing");
        return false;
    }
    uint32_t file_count = 0;
    uint64_t table_offset = 0;
    std::memcpy(&checksum_, hdr + 0x114, 4);
    std::memcpy(&file_count, hdr + 0x118, 4);
    std::memcpy(&table_offset, hdr + 0x120, 8);
    if (table_offset < kHeaderSize || table_offset > total_size) {
        SetError(error, "table offset out of range");
        return false;
    }
    const uint64_t table_size = total_size - table_offset;
    if (table_size > kMaxTable) {
        SetError(error, "file table too large");
        return false;
    }
    std::vector<uint8_t> table(static_cast<size_t>(table_size));
    if (!ReadAt(table_offset, table.data(), table.size())) {
        SetError(error, "cannot read the file table");
        return false;
    }

    Reader r(table.data(), table.size());
    root_ = r.WStr();
    const uint32_t count = r.U32();
    if (!r.ok()) {
        SetError(error, "file table truncated");
        return false;
    }
    if (count != file_count) {
        SetError(error, "inconsistent count: header " + std::to_string(file_count) + ", table " + std::to_string(count));
        return false;
    }
    if (count > table.size()) { // every entry takes far more than one byte
        SetError(error, "file table truncated");
        return false;
    }
    entries_.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        BarEntry e;
        e.offset = r.U64();
        e.size = r.U32();
        e.size_uncompressed = r.U32();
        e.size_in_memory = r.U32();
        e.name = r.WStr();
        e.compression = r.U32();
        if (!r.ok()) {
            SetError(error, "file table truncated at entry " + std::to_string(i));
            return false;
        }
        if (e.offset < kHeaderSize || e.offset > table_offset || e.size > table_offset - e.offset) {
            SetError(error, "entry out of range: " + e.name);
            return false;
        }
        entries_.push_back(std::move(e));
    }
    return true;
}

bool Bar::Open(const std::string& host_path, std::string* error) {
    Close();
    std::FILE* f = std::fopen(host_path.c_str(), "rb");
    if (!f) {
        SetError(error, "cannot open " + host_path);
        return false;
    }
    if (fseeko(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        SetError(error, "cannot size " + host_path);
        return false;
    }
    const off_t end = ftello(f);
    file_ = f;
    mode_ = Mode::Host;
    if (end < 0 || !ParseHeaderAndTable(static_cast<uint64_t>(end), error)) {
        Close();
        if (end < 0) SetError(error, "cannot size " + host_path);
        return false;
    }
    return true;
}

bool Bar::OpenMemory(std::vector<uint8_t> bytes, std::string* error) {
    Close();
    memory_ = std::move(bytes);
    mode_ = Mode::Memory;
    if (!ParseHeaderAndTable(memory_.size(), error)) {
        Close();
        return false;
    }
    return true;
}

void Bar::Close() {
    if (mode_ == Mode::Host && file_) std::fclose(static_cast<std::FILE*>(file_));
    file_ = nullptr;
    mode_ = Mode::None;
    memory_.clear();
    memory_.shrink_to_fit();
    entries_.clear();
    root_.clear();
    checksum_ = 0;
}

int Bar::Find(const std::string& name) const {
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].NormalizedName() == name) return static_cast<int>(i);
    }
    return -1;
}

bool Bar::Read(const BarEntry& entry, std::vector<uint8_t>& out, std::string* error) const {
    if (mode_ == Mode::None) {
        SetError(error, "archive not open");
        return false;
    }
    if (entry.compression != 0 || entry.size != entry.size_uncompressed) {
        SetError(error, "compressed entry not supported: " + entry.name);
        return false;
    }
    out.resize(entry.size);
    if (!ReadAt(entry.offset, out.data(), entry.size)) {
        SetError(error, "cannot read entry: " + entry.name);
        return false;
    }
    return true;
}

std::vector<uint8_t> BuildBar(const std::string& root,
                              const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
    std::vector<uint8_t> body;
    std::vector<uint8_t> table;
    PutWStr(table, root);
    PutU32(table, static_cast<uint32_t>(files.size()));
    for (const auto& [name, payload] : files) {
        const uint64_t offset = kHeaderSize + body.size();
        body.insert(body.end(), payload.begin(), payload.end());
        const uint32_t n = static_cast<uint32_t>(payload.size());
        PutU64(table, offset);
        PutU32(table, n);
        PutU32(table, n);
        PutU32(table, n);
        PutWStr(table, name);
        PutU32(table, 0);
    }
    std::vector<uint8_t> out(kHeaderSize, 0);
    std::memcpy(out.data(), kMagic, 4);
    std::memcpy(out.data() + 4, &kVersion, 4);
    std::memcpy(out.data() + 8, &kEndianMark, 4);
    const uint32_t count = static_cast<uint32_t>(files.size());
    const uint64_t table_offset = kHeaderSize + body.size();
    std::memcpy(out.data() + 0x118, &count, 4);
    std::memcpy(out.data() + 0x120, &table_offset, 8);
    out.insert(out.end(), body.begin(), body.end());
    out.insert(out.end(), table.begin(), table.end());
    return out;
}

} // namespace macky::formats
