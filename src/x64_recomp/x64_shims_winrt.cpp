// WinRT HSTRING + activation shims for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_winrt.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace macky {

namespace winrt {

void Registry::RegisterActivationFactory(const std::u16string& class_name, Factory f) {
    std::lock_guard<std::mutex> lk(mu_);
    factories_[class_name] = std::move(f);
}

void Registry::RegisterInstanceActivator(const std::u16string& class_name, Activator a) {
    std::lock_guard<std::mutex> lk(mu_);
    activators_[class_name] = std::move(a);
}

std::vector<std::string> Registry::UnservedClasses() const {
    std::lock_guard<std::mutex> lk(mu_);
    return unserved_;
}

size_t Registry::LiveStrings() const {
    std::lock_guard<std::mutex> lk(mu_);
    return heap_.size();
}

int Registry::RoApartmentOf(uint32_t tid, uint32_t* count) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = threads_.find(tid);
    if (count) *count = it == threads_.end() ? 0 : it->second.count;
    return it == threads_.end() ? -1 : it->second.mode;
}

namespace {

using R = X64CpuState;
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }
void Hr(X64CpuState& cpu, uint32_t hr) { cpu.gpr[R::RAX] = hr; }

constexpr uint64_t kMaxChars = 16u * 1024 * 1024; // sanity cap on one string (32 MB of UTF-16)

std::string Utf8(const std::u16string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        }
        if (c < 0x80) o.push_back(static_cast<char>(c));
        else if (c < 0x800) { o.push_back(static_cast<char>(0xC0 | c >> 6)); o.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
        else if (c < 0x10000) {
            o.push_back(static_cast<char>(0xE0 | c >> 12)); o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            o.push_back(static_cast<char>(0xF0 | c >> 18)); o.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F))); o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return o;
}

struct Header { uint32_t flags = 0, length = 0, refcount = 0, reserved = 0; uint64_t ptr = 0; };

bool ReadHeader(X64HybridExecutor& e, uint64_t h, Header& out) {
    uint8_t b[kHeaderSize];
    if (!h || !e.ReadMem(h, b, sizeof b)) return false;
    std::memcpy(&out.flags, b, 4); std::memcpy(&out.length, b + 4, 4); std::memcpy(&out.refcount, b + 8, 4);
    std::memcpy(&out.reserved, b + 12, 4); std::memcpy(&out.ptr, b + 16, 8);
    return true;
}

bool WriteHeader(X64HybridExecutor& e, uint64_t h, const Header& in) {
    uint8_t b[kHeaderSize];
    std::memcpy(b, &in.flags, 4); std::memcpy(b + 4, &in.length, 4); std::memcpy(b + 8, &in.refcount, 4);
    std::memcpy(b + 12, &in.reserved, 4); std::memcpy(b + 16, &in.ptr, 8);
    return e.WriteMem(h, b, sizeof b);
}

// HSTRING -> text (NULL is empty). False when the handle or its buffer cannot be read.
bool ReadString(X64HybridExecutor& e, uint64_t h, std::u16string& out) {
    out.clear();
    if (!h) return true;
    Header hd;
    if (!ReadHeader(e, h, hd)) return false;
    if (hd.length == 0) return true;
    if (hd.length > kMaxChars) return false;
    out.resize(hd.length);
    return e.ReadMem(hd.ptr, out.data(), size_t{hd.length} * 2);
}

uint64_t EmptyBuffer(Registry& r, X64HybridExecutor& e, std::mutex& mu, uint64_t& slot) {
    std::lock_guard<std::mutex> lk(mu);
    if (!slot) slot = e.HeapAlloc(2, true);
    (void)r;
    return slot;
}

} // namespace

void RegisterX64WinrtShimsImpl(X64HybridExecutor& ex, const std::shared_ptr<Registry>& reg_) {
    using H = X64HybridExecutor::ImportHandler;
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    const std::shared_ptr<Registry> rg = reg_;
    Registry* const R_ = rg.get();

    // Allocates a heap HSTRING holding `s` (non-empty) with refcount 1.
    auto make = [R_](X64HybridExecutor& e, const char16_t* data, size_t len, uint64_t* out, bool prealloc) -> uint32_t {
        if (len > kMaxChars) return kEOutOfMemory;
        const uint64_t blk = e.HeapAlloc(kHeaderSize + (len + 1) * 2, true);
        if (!blk) return kEOutOfMemory;
        Header hd;
        hd.flags = 0; hd.length = static_cast<uint32_t>(len); hd.refcount = 1; hd.ptr = blk + kHeaderSize;
        if (!WriteHeader(e, blk, hd) || (len && data && !e.WriteMem(hd.ptr, data, len * 2))) { e.HeapFree(blk); return com::kEPointer; }
        {
            std::lock_guard<std::mutex> lk(R_->mu_);
            R_->heap_.insert(blk);
            if (prealloc) R_->prealloc_.insert(blk);
        }
        *out = blk;
        return com::kSOk;
    };
    // Same, from text; empty text is the NULL handle.
    auto make_text = [make](X64HybridExecutor& e, const std::u16string& s, uint64_t* out) -> uint32_t {
        if (s.empty()) { *out = 0; return com::kSOk; }
        return make(e, s.data(), s.size(), out, false);
    };
    // refcount++ of a live heap string; false when `h` is not one.
    auto addref = [R_](X64HybridExecutor& e, uint64_t h) -> bool {
        std::lock_guard<std::mutex> lk(R_->mu_);
        if (!R_->heap_.count(h) || R_->prealloc_.count(h)) return false;
        Header hd;
        if (!ReadHeader(e, h, hd)) return false;
        ++hd.refcount;
        return e.WriteU32(h + 8, hd.refcount);
    };
    auto is_heap = [R_](uint64_t h) {
        std::lock_guard<std::mutex> lk(R_->mu_);
        return R_->heap_.count(h) != 0 && R_->prealloc_.count(h) == 0;
    };
    // refcount-- and free at zero; NULL, fast-pass and unknown handles are ignored.
    auto release = [R_](X64HybridExecutor& e, uint64_t h) {
        if (!h) return;
        std::lock_guard<std::mutex> lk(R_->mu_);
        if (!R_->heap_.count(h) || R_->prealloc_.count(h)) return;
        Header hd;
        if (!ReadHeader(e, h, hd)) return;
        if (hd.refcount > 1) { e.WriteU32(h + 8, hd.refcount - 1); return; }
        R_->heap_.erase(h);
        e.HeapFree(h);
    };

    // ---- HSTRING -------------------------------------------------------------------------------------------------
    // HRESULT WindowsCreateString(PCNZWCH sourceString, UINT32 length, HSTRING* string)
    reg("WindowsCreateString", [make](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t src = e.Arg(0), out_p = e.Arg(2);
        const uint32_t len = static_cast<uint32_t>(e.Arg(1));
        if (!out_p) { Hr(cpu, com::kEInvalidArg); return true; }
        if (len == 0) { Hr(cpu, e.WriteU64(out_p, 0) ? com::kSOk : com::kEInvalidArg); return true; }
        if (!src) { Hr(cpu, com::kEPointer); return true; }
        if (len > kMaxChars) { Hr(cpu, kEOutOfMemory); return true; }
        std::u16string s(len, u'\0');
        if (!e.ReadMem(src, s.data(), size_t{len} * 2)) { Hr(cpu, com::kEPointer); return true; }
        uint64_t h = 0;
        uint32_t hr = make(e, s.data(), s.size(), &h, false);
        if (hr == com::kSOk && !e.WriteU64(out_p, h)) hr = com::kEInvalidArg;
        Hr(cpu, hr);
        return true;
    });
    // HRESULT WindowsCreateStringReference(PCWSTR, UINT32 length, HSTRING_HEADER*, HSTRING*): fast-pass, no copy.
    reg("WindowsCreateStringReference", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t src = e.Arg(0), hdr = e.Arg(2), out_p = e.Arg(3);
        const uint32_t len = static_cast<uint32_t>(e.Arg(1));
        if (!hdr || !out_p) { Hr(cpu, com::kEInvalidArg); return true; }
        if (len == 0) { Hr(cpu, e.WriteU64(out_p, 0) ? com::kSOk : com::kEInvalidArg); return true; }
        if (!src) { Hr(cpu, com::kEPointer); return true; }
        uint16_t term = 0xFFFF;
        if (!e.ReadMem(src + uint64_t{len} * 2, &term, 2) || term != 0) { Hr(cpu, com::kEInvalidArg); return true; } // must be NUL-terminated
        Header hd;
        hd.flags = kHstringReferenceFlag; hd.length = len; hd.refcount = 1; hd.ptr = src;
        if (!WriteHeader(e, hdr, hd) || !e.WriteU64(out_p, hdr)) { Hr(cpu, com::kEInvalidArg); return true; }
        Hr(cpu, com::kSOk);
        return true;
    });
    // HRESULT WindowsDeleteString(HSTRING)
    reg("WindowsDeleteString", [release](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0);
        Header hd;
        if (h && ReadHeader(e, h, hd) && !(hd.flags & kHstringReferenceFlag)) release(e, h);
        Hr(cpu, com::kSOk);
        return true;
    });
    // HRESULT WindowsDuplicateString(HSTRING, HSTRING* newString): fast-pass becomes a heap copy, heap gets refcount++.
    reg("WindowsDuplicateString", [make_text, addref](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0), out_p = e.Arg(1);
        if (!out_p) { Hr(cpu, com::kEInvalidArg); return true; }
        uint64_t res = 0;
        if (h) {
            Header hd;
            if (!ReadHeader(e, h, hd)) { Hr(cpu, com::kEInvalidArg); return true; }
            if (!(hd.flags & kHstringReferenceFlag) && addref(e, h)) res = h;
            else {
                std::u16string s;
                if (!ReadString(e, h, s)) { Hr(cpu, com::kEInvalidArg); return true; }
                const uint32_t hr = make_text(e, s, &res);
                if (hr != com::kSOk) { Hr(cpu, hr); return true; }
            }
        }
        Hr(cpu, e.WriteU64(out_p, res) ? com::kSOk : com::kEInvalidArg);
        return true;
    });
    // PCWSTR WindowsGetStringRawBuffer(HSTRING, UINT32* length): never NULL (NULL string gives a guest L"").
    reg("WindowsGetStringRawBuffer", [rg](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0), len_p = e.Arg(1);
        Header hd;
        if (!h || !ReadHeader(e, h, hd)) {
            if (len_p) e.WriteU32(len_p, 0);
            Ret(cpu, EmptyBuffer(*rg, e, rg->mu_, rg->empty_));
            return true;
        }
        if (len_p) e.WriteU32(len_p, hd.length);
        Ret(cpu, hd.length ? hd.ptr : EmptyBuffer(*rg, e, rg->mu_, rg->empty_));
        return true;
    });
    // UINT32 WindowsGetStringLen(HSTRING)
    reg("WindowsGetStringLen", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Header hd;
        Ret(cpu, e.Arg(0) && ReadHeader(e, e.Arg(0), hd) ? hd.length : 0);
        return true;
    });
    // BOOL WindowsIsStringEmpty(HSTRING)
    reg("WindowsIsStringEmpty", [](X64CpuState& cpu, X64HybridExecutor& e) {
        Header hd;
        Ret(cpu, !e.Arg(0) || (ReadHeader(e, e.Arg(0), hd) && hd.length == 0) ? 1 : 0);
        return true;
    });
    // HRESULT WindowsStringHasEmbeddedNull(HSTRING, BOOL*)
    reg("WindowsStringHasEmbeddedNull", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t out_p = e.Arg(1);
        if (!out_p) { Hr(cpu, com::kEInvalidArg); return true; }
        std::u16string s;
        if (!ReadString(e, e.Arg(0), s)) { Hr(cpu, com::kEInvalidArg); return true; }
        Hr(cpu, e.WriteU32(out_p, s.find(u'\0') != std::u16string::npos ? 1 : 0) ? com::kSOk : com::kEInvalidArg);
        return true;
    });
    // HRESULT WindowsCompareStringOrdinal(HSTRING, HSTRING, INT32* result): UTF-16 code unit order, -1 / 0 / 1.
    reg("WindowsCompareStringOrdinal", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t out_p = e.Arg(2);
        if (!out_p) { Hr(cpu, com::kEInvalidArg); return true; }
        std::u16string a, b;
        if (!ReadString(e, e.Arg(0), a) || !ReadString(e, e.Arg(1), b)) { Hr(cpu, com::kEInvalidArg); return true; }
        const int c = a.compare(b);
        Hr(cpu, e.WriteU32(out_p, static_cast<uint32_t>(c < 0 ? -1 : (c > 0 ? 1 : 0))) ? com::kSOk : com::kEInvalidArg);
        return true;
    });
    // HRESULT WindowsConcatString(HSTRING, HSTRING, HSTRING*)
    reg("WindowsConcatString", [make_text, addref, is_heap](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h1 = e.Arg(0), h2 = e.Arg(1), out_p = e.Arg(2);
        if (!out_p) { Hr(cpu, com::kEInvalidArg); return true; }
        std::u16string a, b;
        if (!ReadString(e, h1, a) || !ReadString(e, h2, b)) { Hr(cpu, com::kEInvalidArg); return true; }
        uint64_t res = 0;
        if (a.empty() && b.empty()) res = 0;
        else if (a.empty() && is_heap(h2) && addref(e, h2)) res = h2;
        else if (b.empty() && is_heap(h1) && addref(e, h1)) res = h1;
        else {
            if (a.size() + b.size() > kMaxChars) { Hr(cpu, kEOutOfMemory); return true; }
            const uint32_t hr = make_text(e, a + b, &res);
            if (hr != com::kSOk) { Hr(cpu, hr); return true; }
        }
        Hr(cpu, e.WriteU64(out_p, res) ? com::kSOk : com::kEInvalidArg);
        return true;
    });
    // Shared body of WindowsSubstring (length = rest) and WindowsSubstringWithSpecifiedLength.
    auto substring = [make_text, addref, is_heap](X64CpuState& cpu, X64HybridExecutor& e, uint64_t h, uint64_t start, uint64_t want,
                                                  bool to_end, uint64_t out_p) {
        if (!out_p) { Hr(cpu, com::kEInvalidArg); return; }
        std::u16string s;
        if (!ReadString(e, h, s)) { Hr(cpu, com::kEInvalidArg); return; }
        const uint64_t len = s.size();
        if (start > len || (!to_end && want > len - start)) { Hr(cpu, kEBounds); return; }
        const uint64_t n = to_end ? len - start : want;
        uint64_t res = 0;
        if (n == 0) res = 0;
        else if (start == 0 && n == len && is_heap(h) && addref(e, h)) res = h;
        else {
            const uint32_t hr = make_text(e, s.substr(start, n), &res);
            if (hr != com::kSOk) { Hr(cpu, hr); return; }
        }
        Hr(cpu, e.WriteU64(out_p, res) ? com::kSOk : com::kEInvalidArg);
    };
    // HRESULT WindowsSubstring(HSTRING, UINT32 startIndex, HSTRING*)
    reg("WindowsSubstring", [substring](X64CpuState& cpu, X64HybridExecutor& e) {
        substring(cpu, e, e.Arg(0), static_cast<uint32_t>(e.Arg(1)), 0, true, e.Arg(2));
        return true;
    });
    // HRESULT WindowsSubstringWithSpecifiedLength(HSTRING, UINT32 startIndex, UINT32 length, HSTRING*)
    reg("WindowsSubstringWithSpecifiedLength", [substring](X64CpuState& cpu, X64HybridExecutor& e) {
        substring(cpu, e, e.Arg(0), static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)), false, e.Arg(3));
        return true;
    });
    // HRESULT WindowsPreallocateStringBuffer(UINT32 length, WCHAR** charBuffer, HSTRING_BUFFER* bufferHandle)
    reg("WindowsPreallocateStringBuffer", [make, rg](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t len = static_cast<uint32_t>(e.Arg(0));
        const uint64_t buf_p = e.Arg(1), handle_p = e.Arg(2);
        if (!buf_p || !handle_p) { Hr(cpu, com::kEPointer); return true; }
        if (len == 0) { // nothing to fill in: the empty buffer and a NULL handle
            const bool ok = e.WriteU64(buf_p, EmptyBuffer(*rg, e, rg->mu_, rg->empty_)) && e.WriteU64(handle_p, 0);
            Hr(cpu, ok ? com::kSOk : com::kEPointer);
            return true;
        }
        uint64_t h = 0;
        const uint32_t hr = make(e, nullptr, len, &h, true);
        if (hr != com::kSOk) { Hr(cpu, hr); return true; }
        Hr(cpu, e.WriteU64(buf_p, h + kHeaderSize) && e.WriteU64(handle_p, h) ? com::kSOk : com::kEPointer);
        return true;
    });
    // HRESULT WindowsPromoteStringBuffer(HSTRING_BUFFER, UINT32 length, HSTRING*): the buffer becomes a normal string
    // (length <= the preallocated length; length 0 frees it and gives the NULL string).
    reg("WindowsPromoteStringBuffer", [rg](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0), out_p = e.Arg(2);
        const uint32_t len = static_cast<uint32_t>(e.Arg(1));
        if (!out_p) { Hr(cpu, com::kEPointer); return true; }
        if (!h) { Hr(cpu, len == 0 ? (e.WriteU64(out_p, 0) ? com::kSOk : com::kEPointer) : com::kEInvalidArg); return true; }
        std::lock_guard<std::mutex> lk(rg->mu_);
        Header hd;
        if (!rg->prealloc_.count(h) || !ReadHeader(e, h, hd) || len > hd.length) { Hr(cpu, com::kEInvalidArg); return true; }
        rg->prealloc_.erase(h);
        if (len == 0) {
            rg->heap_.erase(h);
            e.HeapFree(h);
            Hr(cpu, e.WriteU64(out_p, 0) ? com::kSOk : com::kEPointer);
            return true;
        }
        hd.length = len;
        const uint16_t z = 0;
        e.WriteMem(hd.ptr + uint64_t{len} * 2, &z, 2); // terminate where the caller stopped writing
        WriteHeader(e, h, hd);
        Hr(cpu, e.WriteU64(out_p, h) ? com::kSOk : com::kEPointer);
        return true;
    });
    // HRESULT WindowsDeleteStringBuffer(HSTRING_BUFFER)
    reg("WindowsDeleteStringBuffer", [rg](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t h = e.Arg(0);
        if (!h) { Hr(cpu, com::kSOk); return true; }
        std::lock_guard<std::mutex> lk(rg->mu_);
        if (!rg->prealloc_.count(h)) { Hr(cpu, com::kEInvalidArg); return true; }
        rg->prealloc_.erase(h);
        rg->heap_.erase(h);
        e.HeapFree(h);
        Hr(cpu, com::kSOk);
        return true;
    });

    // ---- Activation ----------------------------------------------------------------------------------------------
    // HRESULT RoInitialize(RO_INIT_TYPE): 0 = single-threaded (STA), 1 = multithreaded (MTA); per thread, counted.
    reg("RoInitialize", [rg](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t type = static_cast<uint32_t>(e.Arg(0));
        if (type > kRoInitMultiThreaded) { Hr(cpu, com::kEInvalidArg); return true; }
        const uint32_t tid = e.CurrentThreadId();
        std::lock_guard<std::mutex> lk(rg->mu_);
        auto& t = rg->threads_[tid];
        if (t.mode < 0) { t.mode = static_cast<int>(type); t.count = 1; Hr(cpu, com::kSOk); return true; }
        if (t.mode != static_cast<int>(type)) { Hr(cpu, com::kRpcEChangedMode); return true; } // count untouched
        ++t.count;
        Hr(cpu, com::kSFalse);
        return true;
    });
    // void RoUninitialize(void): balances one successful RoInitialize of this thread; extra calls are no-ops.
    reg("RoUninitialize", [rg](X64CpuState&, X64HybridExecutor& e) {
        std::lock_guard<std::mutex> lk(rg->mu_);
        auto it = rg->threads_.find(e.CurrentThreadId());
        if (it != rg->threads_.end() && --it->second.count == 0) rg->threads_.erase(it);
        return true;
    });

    // Records an unserved class once (first kMaxRequests).
    auto note_unserved = [R_](const std::string& name) {
        std::lock_guard<std::mutex> lk(R_->mu_);
        if (R_->unserved_.size() < Registry::kMaxRequests &&
            std::find(R_->unserved_.begin(), R_->unserved_.end(), name) == R_->unserved_.end()) R_->unserved_.push_back(name);
    };
    // HRESULT RoGetActivationFactory(HSTRING activatableClassId, REFIID iid, void** factory)
    reg("RoGetActivationFactory", [rg, note_unserved](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t cls_h = e.Arg(0), iid_p = e.Arg(1), out_p = e.Arg(2);
        std::u16string cls;
        const bool read_ok = ReadString(e, cls_h, cls);
        com::Guid iid{};
        const bool iid_ok = iid_p && e.ReadMem(iid_p, iid.data(), 16);
        const std::string name = Utf8(cls), gs = Utf8(com::FormatGuid(iid));
        std::fprintf(stderr, "[x64 winrt] RoGetActivationFactory(\"%s\", %s)\n", name.c_str(), gs.c_str());
        if (!out_p) { Hr(cpu, com::kEPointer); return true; }
        if (!e.WriteU64(out_p, 0)) { Hr(cpu, com::kEPointer); return true; }
        if (!read_ok || cls.empty() || !iid_ok) { Hr(cpu, com::kEInvalidArg); return true; }
        Factory f;
        {
            std::lock_guard<std::mutex> lk(rg->mu_);
            auto it = rg->factories_.find(cls);
            if (it != rg->factories_.end()) f = it->second;
        }
        if (!f) { note_unserved(name); Hr(cpu, com::kRegdbEClassNotReg); return true; }
        uint64_t obj = 0;
        const uint32_t hr = f(e, iid, &obj);
        if ((hr & 0x80000000u) == 0) e.WriteU64(out_p, obj);
        Hr(cpu, hr);
        return true;
    });
    // HRESULT RoActivateInstance(HSTRING activatableClassId, IInspectable** instance)
    reg("RoActivateInstance", [rg, note_unserved](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t cls_h = e.Arg(0), out_p = e.Arg(1);
        std::u16string cls;
        const bool read_ok = ReadString(e, cls_h, cls);
        const std::string name = Utf8(cls);
        std::fprintf(stderr, "[x64 winrt] RoActivateInstance(\"%s\")\n", name.c_str());
        if (!out_p) { Hr(cpu, com::kEPointer); return true; }
        if (!e.WriteU64(out_p, 0)) { Hr(cpu, com::kEPointer); return true; }
        if (!read_ok || cls.empty()) { Hr(cpu, com::kEInvalidArg); return true; }
        Activator a;
        {
            std::lock_guard<std::mutex> lk(rg->mu_);
            auto it = rg->activators_.find(cls);
            if (it != rg->activators_.end()) a = it->second;
        }
        if (!a) { note_unserved(name); Hr(cpu, com::kRegdbEClassNotReg); return true; }
        uint64_t obj = 0;
        const uint32_t hr = a(e, &obj);
        if ((hr & 0x80000000u) == 0) e.WriteU64(out_p, obj);
        Hr(cpu, hr);
        return true;
    });
    // HRESULT RoGetAgileReference(AgileReferenceOptions, REFIID, IUnknown*, IAgileReference**): no agile object exists yet.
    reg("RoGetAgileReference", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t out_p = e.Arg(3);
        std::fprintf(stderr, "[x64 winrt] RoGetAgileReference(options=%u, unk=0x%llX): not implemented\n",
                     static_cast<uint32_t>(e.Arg(0)), static_cast<unsigned long long>(e.Arg(2)));
        if (!out_p) { Hr(cpu, com::kEPointer); return true; }
        e.WriteU64(out_p, 0);
        Hr(cpu, kENotImpl);
        return true;
    });
    // BOOL RoOriginateError(HRESULT error, HSTRING message): logged; TRUE (nothing is stored for GetRestrictedErrorInfo).
    reg("RoOriginateError", [](X64CpuState& cpu, X64HybridExecutor& e) {
        std::u16string m;
        ReadString(e, e.Arg(1), m);
        std::fprintf(stderr, "[x64 winrt] RoOriginateError(0x%08X, \"%s\")\n", static_cast<uint32_t>(e.Arg(0)), Utf8(m).c_str());
        Ret(cpu, 1);
        return true;
    });
    // BOOL RoOriginateErrorW(HRESULT error, UINT cchMax, PCWSTR message)
    reg("RoOriginateErrorW", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint32_t cch = std::min<uint32_t>(static_cast<uint32_t>(e.Arg(1)), 512);
        const uint64_t p = e.Arg(2);
        std::u16string m;
        for (uint32_t i = 0; p && i < cch; ++i) {
            uint16_t c;
            if (!e.ReadMem(p + 2ull * i, &c, 2) || c == 0) break;
            m.push_back(static_cast<char16_t>(c));
        }
        std::fprintf(stderr, "[x64 winrt] RoOriginateErrorW(0x%08X, \"%s\")\n", static_cast<uint32_t>(e.Arg(0)), Utf8(m).c_str());
        Ret(cpu, 1);
        return true;
    });
}

} // namespace winrt

std::shared_ptr<winrt::Registry> RegisterX64WinrtShims(X64HybridExecutor& ex) {
    auto rg = std::make_shared<winrt::Registry>();
    winrt::RegisterX64WinrtShimsImpl(ex, rg);
    return rg;
}

} // namespace macky
