// Windows Credential Manager shim (see include/macky/win32_shims/win32_cred.hpp).

#include "macky/win32_shims/win32_cred.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace macky::win32_cred {

namespace {

thread_local uint32_t g_last_error = ERROR_SUCCESS;

bool Fail(uint32_t err) {
    g_last_error = err;
    return false;
}

bool Ok() {
    g_last_error = ERROR_SUCCESS;
    return true;
}

// Simple uppercase fold (Windows compares TargetName with an ordinal ignore-case compare,
// which uppercases). Covers ASCII, Latin-1, Greek and Cyrillic basic ranges; enough for
// the ASCII target names XAL writes.
char16_t FoldChar(char16_t c) {
    if (c >= u'a' && c <= u'z') return static_cast<char16_t>(c - 0x20);
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return static_cast<char16_t>(c - 0x20);
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return static_cast<char16_t>(c - 0x20);
    if (c >= 0x430 && c <= 0x44F) return static_cast<char16_t>(c - 0x20);
    if (c >= 0x450 && c <= 0x45F) return static_cast<char16_t>(c - 0x50);
    return c;
}

std::u16string Fold(const std::u16string& s) {
    std::u16string out(s);
    for (auto& c : out) c = FoldChar(c);
    return out;
}

std::size_t Length16(const char16_t* s) {
    std::size_t n = 0;
    while (s[n] != 0) ++n;
    return n;
}

uint64_t NowFiletime() {
    using namespace std::chrono;
    // 11644473600 s between 1601-01-01 and 1970-01-01.
    const auto since_epoch = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
    return static_cast<uint64_t>(since_epoch) * 10u + 116444736000000000ull;
}

bool ValidType(uint32_t type) { return type >= CRED_TYPE_GENERIC && type < CRED_TYPE_MAXIMUM; }

// --- Serialization (little-endian, length-prefixed) -----------------------------------------
constexpr char kMagic[8] = {'M', 'K', 'C', 'R', 'E', 'D', '0', '1'};

void PutU32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void PutU64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void PutStr(std::vector<uint8_t>& b, const std::u16string& s) {
    PutU32(b, static_cast<uint32_t>(s.size()));
    for (char16_t c : s) {
        b.push_back(static_cast<uint8_t>(c & 0xFF));
        b.push_back(static_cast<uint8_t>(c >> 8));
    }
}
void PutBytes(std::vector<uint8_t>& b, const std::vector<uint8_t>& v) {
    PutU32(b, static_cast<uint32_t>(v.size()));
    b.insert(b.end(), v.begin(), v.end());
}

struct Reader {
    const std::vector<uint8_t>& b;
    std::size_t pos = 0;
    bool ok = true;

    bool Need(std::size_t n) {
        if (!ok || b.size() - pos < n) ok = false;
        return ok;
    }
    uint32_t U32() {
        if (!Need(4)) return 0;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(b[pos + i]) << (8 * i);
        pos += 4;
        return v;
    }
    uint64_t U64() {
        if (!Need(8)) return 0;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(b[pos + i]) << (8 * i);
        pos += 8;
        return v;
    }
    std::u16string Str() {
        const uint32_t n = U32();
        if (!Need(static_cast<std::size_t>(n) * 2)) return {};
        std::u16string s(n, u'\0');
        for (uint32_t i = 0; i < n; ++i) {
            s[i] = static_cast<char16_t>(b[pos] | (b[pos + 1] << 8));
            pos += 2;
        }
        return s;
    }
    std::vector<uint8_t> Bytes() {
        const uint32_t n = U32();
        if (!Need(n)) return {};
        std::vector<uint8_t> v(b.begin() + static_cast<std::ptrdiff_t>(pos),
                               b.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
        return v;
    }
};

bool WriteAll(int fd, const uint8_t* data, std::size_t size) {
    while (size > 0) {
        const ssize_t w = ::write(fd, data, size);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data += w;
        size -= static_cast<std::size_t>(w);
    }
    return true;
}

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    uint8_t buf[4096];
    for (;;) {
        const ssize_t r = ::read(fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (r == 0) break;
        out.insert(out.end(), buf, buf + r);
    }
    ::close(fd);
    return true;
}

void FsyncParentDir(const std::string& path) {
    const auto slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "." : (slash == 0 ? "/" : path.substr(0, slash));
    const int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

}  // namespace

// --- UTF helpers ----------------------------------------------------------------------------
std::u16string Utf8ToUtf16(const std::string& s) {
    std::u16string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0xFFFD;
        std::size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c >> 5) == 0x6) {
            len = 2;
        } else if ((c >> 4) == 0xE) {
            len = 3;
        } else if ((c >> 3) == 0x1E) {
            len = 4;
        }
        if (len > 1) {
            if (i + len > s.size()) {
                len = 1;
            } else {
                cp = c & (0xFF >> (len + 1));
                bool valid = true;
                for (std::size_t k = 1; k < len; ++k) {
                    const auto cc = static_cast<unsigned char>(s[i + k]);
                    if ((cc >> 6) != 0x2) { valid = false; break; }
                    cp = (cp << 6) | (cc & 0x3F);
                }
                const uint32_t min_cp[] = {0, 0, 0x80, 0x800, 0x10000};
                if (!valid || cp < min_cp[len] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                    cp = 0xFFFD;
                    len = 1;
                }
            }
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
        i += len;
    }
    return out;
}

std::string Utf16ToUtf8(const std::u16string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        uint32_t cp = s[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::string CredentialRecord::target_name_utf8() const { return Utf16ToUtf8(target_name); }
std::string CredentialRecord::user_name_utf8() const { return Utf16ToUtf8(user_name); }

uint32_t LastError() { return g_last_error; }

bool TargetMatchesFilter(const std::u16string& target, const char16_t* filter) {
    if (filter == nullptr || filter[0] == 0) return true;
    const std::size_t flen = Length16(filter);
    const bool prefix = filter[flen - 1] == u'*';
    const std::size_t cmp_len = prefix ? flen - 1 : flen;
    if (prefix ? target.size() < cmp_len : target.size() != cmp_len) return false;
    for (std::size_t i = 0; i < cmp_len; ++i) {
        if (FoldChar(target[i]) != FoldChar(filter[i])) return false;
    }
    return true;
}

// --- CredentialStore ------------------------------------------------------------------------
CredentialStore::CredentialStore(std::string storage_path) : storage_path_(std::move(storage_path)) {
    if (!storage_path_.empty()) LoadFromDisk();
}

CredentialStore::~CredentialStore() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [ptr, is_array] : buffers_) {
        if (is_array) {
            auto** arr = static_cast<CredentialRecord**>(ptr);
            for (std::size_t i = 0; arr[i] != nullptr; ++i) delete arr[i];
            delete[] arr;
        } else {
            delete static_cast<CredentialRecord*>(ptr);
        }
    }
}

bool CredentialStore::CredWriteW(const CredentialRecord& credential, uint32_t flags) {
    if ((flags & ~CRED_PRESERVE_CREDENTIAL_BLOB) != 0) return Fail(ERROR_INVALID_FLAGS);
    if (!ValidType(credential.type)) return Fail(ERROR_INVALID_PARAMETER);
    if (credential.target_name.empty() || credential.target_name.size() > CRED_MAX_GENERIC_TARGET_NAME_LENGTH)
        return Fail(ERROR_INVALID_PARAMETER);
    if (credential.persist < CRED_PERSIST_SESSION || credential.persist > CRED_PERSIST_ENTERPRISE)
        return Fail(ERROR_INVALID_PARAMETER);
    if (credential.credential_blob.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE) return Fail(ERROR_INVALID_PARAMETER);
    if (credential.comment.size() > CRED_MAX_STRING_LENGTH) return Fail(ERROR_INVALID_PARAMETER);
    if (credential.user_name.size() > CRED_MAX_USERNAME_LENGTH) return Fail(ERROR_BAD_USERNAME);

    std::lock_guard<std::mutex> lock(mutex_);
    Key key{Fold(credential.target_name), credential.type};
    CredentialRecord rec = credential;
    rec.last_written = NowFiletime();
    auto it = records_.find(key);
    if (flags & CRED_PRESERVE_CREDENTIAL_BLOB) {
        if (it == records_.end()) return Fail(ERROR_NOT_FOUND);
        rec.credential_blob = it->second.credential_blob;
    }
    const bool touches_disk = rec.persist != CRED_PERSIST_SESSION ||
                              (it != records_.end() && it->second.persist != CRED_PERSIST_SESSION);
    records_[key] = std::move(rec);
    if (touches_disk && !SaveToDiskLocked()) return Fail(ERROR_WRITE_FAULT);
    return Ok();
}

bool CredentialStore::CredReadW(const char16_t* target_name, uint32_t type, uint32_t flags,
                                CredentialRecord** out_credential) {
    if (out_credential == nullptr || target_name == nullptr || target_name[0] == 0) return Fail(ERROR_INVALID_PARAMETER);
    *out_credential = nullptr;
    if (flags != 0) return Fail(ERROR_INVALID_FLAGS);
    if (!ValidType(type)) return Fail(ERROR_INVALID_PARAMETER);

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(Key{Fold(std::u16string(target_name)), type});
    if (it == records_.end()) return Fail(ERROR_NOT_FOUND);
    auto* copy = new CredentialRecord(it->second);
    buffers_[copy] = false;
    *out_credential = copy;
    return Ok();
}

bool CredentialStore::CredEnumerateW(const char16_t* filter, uint32_t flags, uint32_t* out_count,
                                     CredentialRecord*** out_credentials) {
    if (out_count == nullptr || out_credentials == nullptr) return Fail(ERROR_INVALID_PARAMETER);
    *out_count = 0;
    *out_credentials = nullptr;
    if ((flags & ~CRED_ENUMERATE_ALL_CREDENTIALS) != 0) return Fail(ERROR_INVALID_FLAGS);
    if ((flags & CRED_ENUMERATE_ALL_CREDENTIALS) && filter != nullptr) return Fail(ERROR_INVALID_FLAGS);

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<const CredentialRecord*> matches;
    for (const auto& [key, rec] : records_) {
        if (TargetMatchesFilter(rec.target_name, filter)) matches.push_back(&rec);
    }
    if (matches.empty()) return Fail(ERROR_NOT_FOUND);

    // nullptr-terminated so CredFree can release it without knowing the count.
    auto** arr = new CredentialRecord*[matches.size() + 1];
    for (std::size_t i = 0; i < matches.size(); ++i) arr[i] = new CredentialRecord(*matches[i]);
    arr[matches.size()] = nullptr;
    buffers_[arr] = true;
    *out_count = static_cast<uint32_t>(matches.size());
    *out_credentials = arr;
    return Ok();
}

bool CredentialStore::CredDeleteW(const char16_t* target_name, uint32_t type, uint32_t flags) {
    if (target_name == nullptr || target_name[0] == 0) return Fail(ERROR_INVALID_PARAMETER);
    if (flags != 0) return Fail(ERROR_INVALID_FLAGS);
    if (!ValidType(type)) return Fail(ERROR_INVALID_PARAMETER);

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(Key{Fold(std::u16string(target_name)), type});
    if (it == records_.end()) return Fail(ERROR_NOT_FOUND);
    const bool touches_disk = it->second.persist != CRED_PERSIST_SESSION;
    records_.erase(it);
    if (touches_disk && !SaveToDiskLocked()) return Fail(ERROR_WRITE_FAULT);
    return Ok();
}

void CredentialStore::CredFree(void* buffer) {
    if (buffer == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = buffers_.find(buffer);
    if (it == buffers_.end()) return;
    if (it->second) {
        auto** arr = static_cast<CredentialRecord**>(buffer);
        for (std::size_t i = 0; arr[i] != nullptr; ++i) delete arr[i];
        delete[] arr;
    } else {
        delete static_cast<CredentialRecord*>(buffer);
    }
    buffers_.erase(it);
}

std::vector<CredentialRecord> CredentialStore::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<CredentialRecord> out;
    out.reserve(records_.size());
    for (const auto& [key, rec] : records_) out.push_back(rec);
    return out;
}

std::size_t CredentialStore::OutstandingBuffers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return buffers_.size();
}

// --- Persistence ----------------------------------------------------------------------------
bool CredentialStore::LoadFromDisk() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (LoadFile(storage_path_)) return true;
    records_.clear();
    if (LoadFile(storage_path_ + ".bak")) return true;
    records_.clear();
    return false;
}

bool CredentialStore::LoadFile(const std::string& path) {
    std::vector<uint8_t> data;
    if (!ReadWholeFile(path, data)) return false;
    if (data.size() < sizeof(kMagic) + 4 || std::memcmp(data.data(), kMagic, sizeof(kMagic)) != 0) return false;
    Reader r{data, sizeof(kMagic)};
    const uint32_t count = r.U32();
    std::map<Key, CredentialRecord> loaded;
    for (uint32_t i = 0; i < count && r.ok; ++i) {
        CredentialRecord rec;
        rec.flags = r.U32();
        rec.type = r.U32();
        rec.persist = r.U32();
        rec.last_written = r.U64();
        rec.target_name = r.Str();
        rec.comment = r.Str();
        rec.target_alias = r.Str();
        rec.user_name = r.Str();
        rec.credential_blob = r.Bytes();
        if (!r.ok || !ValidType(rec.type) || rec.target_name.empty()) return false;
        loaded[Key{Fold(rec.target_name), rec.type}] = std::move(rec);
    }
    if (!r.ok || r.pos != data.size()) return false;
    records_ = std::move(loaded);
    return true;
}

// Atomic save: write "<path>.tmp" (0600), fsync, hard-link the current file to "<path>.bak",
// rename tmp over path, fsync the directory. Session credentials are never written.
bool CredentialStore::SaveToDiskLocked() {
    if (storage_path_.empty()) return true;

    std::vector<uint8_t> buf(kMagic, kMagic + sizeof(kMagic));
    uint32_t count = 0;
    for (const auto& [key, rec] : records_)
        if (rec.persist != CRED_PERSIST_SESSION) ++count;
    PutU32(buf, count);
    for (const auto& [key, rec] : records_) {
        if (rec.persist == CRED_PERSIST_SESSION) continue;
        PutU32(buf, rec.flags);
        PutU32(buf, rec.type);
        PutU32(buf, rec.persist);
        PutU64(buf, rec.last_written);
        PutStr(buf, rec.target_name);
        PutStr(buf, rec.comment);
        PutStr(buf, rec.target_alias);
        PutStr(buf, rec.user_name);
        PutBytes(buf, rec.credential_blob);
    }

    const std::string tmp = storage_path_ + ".tmp";
    const std::string bak = storage_path_ + ".bak";
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    ::fchmod(fd, 0600);  // independent of umask
    bool ok = WriteAll(fd, buf.data(), buf.size());
#ifdef F_FULLFSYNC
    if (ok && ::fcntl(fd, F_FULLFSYNC) != 0) ok = ::fsync(fd) == 0;
#else
    if (ok) ok = ::fsync(fd) == 0;
#endif
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        ::unlink(tmp.c_str());
        return false;
    }

    struct stat st {};
    if (::stat(storage_path_.c_str(), &st) == 0) {
        ::unlink(bak.c_str());
        if (::link(storage_path_.c_str(), bak.c_str()) == 0) ::chmod(bak.c_str(), 0600);
    }
    if (::rename(tmp.c_str(), storage_path_.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    FsyncParentDir(storage_path_);
    return true;
}

}  // namespace macky::win32_cred
