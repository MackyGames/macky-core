// Static function discovery for 32-bit PE images (see macky/x86_static_discovery.hpp).

#include "macky/x86_static_discovery.hpp"

#include "macky/x86_lifter.hpp"

#include <algorithm>
#include <unordered_set>
#include <cstring>
#include <deque>
#include <set>
#include <unordered_map>

namespace macky {

const char* FunctionSourceName(FunctionSource s) {
    switch (s) {
        case FunctionSource::Entry: return "entry";
        case FunctionSource::Export: return "export";
        case FunctionSource::Call: return "call";
        case FunctionSource::Relocation: return "reloc";
        case FunctionSource::DataPointer: return "data";
        case FunctionSource::Immediate: return "immediate";
        case FunctionSource::Slot: return "slot";
        case FunctionSource::Prologue: return "prologue";
        case FunctionSource::Resume: return "resume";
        case FunctionSource::Gap: return "gap";
        case FunctionSource::Coverage: return "coverage";
        case FunctionSource::Count: break;
    }
    return "?";
}

std::vector<uint32_t> StaticDiscoveryResult::Roots() const {
    std::vector<uint32_t> out;
    out.reserve(functions.size());
    for (const auto& [va, src] : functions) out.push_back(va);
    return out;
}

namespace {

constexpr uint8_t kUnknown = 0, kStart = 1, kInside = 2, kData = 3;
constexpr uint32_t kExecMask = 0x20000020u; // MEM_EXECUTE | CNT_CODE

class Discovery {
public:
    Discovery(const PeImage& pe, const StaticDiscoveryOptions& opt, StaticDiscoveryResult& r) : pe_(pe), opt_(opt), r_(r) {}

    bool Run() {
        ranges_ = opt_.code_ranges;
        if (ranges_.empty()) {
            const PeSection* text = pe_.FindSectionByName(".text");
            if (!text || text->raw_size == 0) {
                r_.error = "no .text section";
                return false;
            }
            const uint32_t b = pe_.ImageBase() + text->virtual_address;
            ranges_.push_back({b, b + std::min(text->raw_size, text->virtual_size ? text->virtual_size : text->raw_size)});
        }
        extra_ = opt_.extra_ranges;
        lo_ = UINT32_MAX;
        hi_ = 0;
        for (auto* list : {&ranges_, &extra_}) {
            for (auto& [b, e] : *list) {
                // Only bytes the file really holds.
                while (e > b && !pe_.DataAtVa(e - 1, 1)) --e;
                lo_ = std::min(lo_, b);
                hi_ = std::max(hi_, e);
                (list == &ranges_ ? r_.code_bytes : r_.extra_code_bytes) += e > b ? e - b : 0;
            }
        }
        if (hi_ <= lo_) {
            r_.error = "empty code range";
            return false;
        }
        marks_.assign(hi_ - lo_, kUnknown);

        // Trusted roots: entry point and exports.
        if (InPrimary(pe_.EntryPointVa())) Queue(pe_.EntryPointVa(), FunctionSource::Entry, true);
        for (const PeExport& ex : pe_.Exports()) {
            if (ex.forwarder.empty() && InPrimary(pe_.ImageBase() + ex.rva)) Queue(pe_.ImageBase() + ex.rva, FunctionSource::Export, true);
        }
        Drain();

        // Candidates from data: relocation targets, or every aligned code pointer of a data section.
        std::vector<std::pair<uint32_t, FunctionSource>> data_cands;
        std::vector<uint32_t> relocs;
        if (opt_.use_data_pointers) {
            if (pe_.RelocationRvas(relocs) && !relocs.empty()) {
                for (uint32_t rva : relocs) {
                    const uint32_t site = pe_.ImageBase() + rva;
                    if (InCode(site)) continue; // switch tables and `push offset` live in code: other passes
                    const uint8_t* p = pe_.DataAtVa(site, 4);
                    if (!p) continue;
                    uint32_t v = 0;
                    std::memcpy(&v, p, 4);
                    if (InPrimary(v)) data_cands.push_back({v, FunctionSource::Relocation});
                }
            } else {
                for (const PeSection& sec : pe_.Sections()) {
                    if ((sec.characteristics & kExecMask) || sec.raw_size == 0) continue;
                    const uint32_t base = pe_.ImageBase() + sec.virtual_address;
                    const uint32_t size = std::min(sec.raw_size, sec.virtual_size ? sec.virtual_size : sec.raw_size);
                    const uint8_t* d = pe_.DataAtVa(base, size);
                    if (!d) continue;
                    for (uint32_t off = 0; off + 4 <= size; off += 4) {
                        uint32_t v = 0;
                        std::memcpy(&v, d + off, 4);
                        if (InPrimary(v)) data_cands.push_back({v, FunctionSource::DataPointer});
                    }
                }
            }
            std::sort(data_cands.begin(), data_cands.end());
            data_cands.erase(std::unique(data_cands.begin(), data_cands.end(),
                                         [](const auto& a, const auto& b) { return a.first == b.first; }),
                             data_cands.end());
        }

        // A candidate's acceptance can depend on what is already decoded (its path merges into known
        // code instead of running on into data): passes repeat until nothing new is accepted.
        // Prologues last: by then most functions are decoded and a prologue-shaped byte inside one is
        // no longer a candidate.
        bool prologues_done = !opt_.use_prologues;
        bool gaps_done = !opt_.use_gaps;
        for (int round = 0; round < 32; ++round) {
            const size_t before = r_.functions.size();
            for (const auto& [v, src] : data_cands) Try(v, src, false);
            Drain();
            if (opt_.use_immediates) {
                for (uint32_t t : ImmediateCandidates()) Try(t, FunctionSource::Immediate, false);
                Drain();
            }
            if (opt_.use_slots) {
                for (uint32_t t : SlotCandidates()) Try(t, FunctionSource::Slot, false);
                Drain();
                ResumePoints();
                Drain();
            }
            if (r_.functions.size() != before) continue;
            if (prologues_done) {
                if (gaps_done) break;
                gaps_done = true;
                FillGaps();
                Drain();
                continue;
            }
            prologues_done = true;
            for (uint32_t t : PrologueCandidates()) Try(t, FunctionSource::Prologue, false);
            Drain();
        }

        // Join the recorded coverage: functions the game entered that the static pass missed.
        if (opt_.coverage) {
            for (uint32_t f : opt_.coverage->CalledFunctions()) {
                if (!InPrimary(f) || (opt_.coverage->HasExecBits() && !opt_.coverage->IsExecuted(f))) continue;
                ++r_.coverage_functions;
                if (r_.functions.count(f)) continue;
                ++r_.coverage_missed;
                if (r_.coverage_missed_sample.size() < 16) r_.coverage_missed_sample.push_back(f);
                Queue(f, FunctionSource::Coverage, true);
            }
            Drain();
        }

        for (uint32_t i = 0; i < marks_.size(); ++i) {
            const uint8_t m = marks_[i];
            if (m != kStart && m != kInside) continue;
            (InPrimary(lo_ + i) ? r_.decoded_bytes : r_.extra_decoded_bytes) += 1;
            if (m == kStart) ++r_.instructions;
        }
        for (const auto& [va, src] : r_.functions) ++r_.by_source[static_cast<size_t>(src)];
        r_.success = true;
        return true;
    }

private:
    std::unordered_set<uint32_t> resume_done_;
    bool ignore_marks_ = false; // Explore decodes from its start alone (an entry inside code decoded from elsewhere)

    struct Pending {
        std::vector<std::pair<uint32_t, uint32_t>> insns; // va, len
        std::vector<uint32_t> calls;
        std::vector<uint32_t> far; // targets in the other kind of range: candidates of their own
        std::vector<std::pair<uint32_t, uint32_t>> tables; // va, bytes
        std::vector<uint32_t> cases;
        bool stop_seen = false; // int3, hlt, out, ...
        bool end_seen = false;  // ret or jmp
    };
    struct Root {
        uint32_t va;
        FunctionSource src;
        bool trusted;
    };

    bool InPrimary(uint32_t va) const {
        for (const auto& [b, e] : ranges_) {
            if (va >= b && va < e) return true;
        }
        return false;
    }
    bool InCode(uint32_t va) const {
        if (InPrimary(va)) return true;
        for (const auto& [b, e] : extra_) {
            if (va >= b && va < e) return true;
        }
        return false;
    }
    // Any executable section with file data: a call or jump there leaves this pass (the lifter hands
    // it to the interpreter), but it is still a place code can go.
    bool InAnyExec(uint32_t va) const {
        const uint32_t rva = va - pe_.ImageBase();
        for (const PeSection& sec : pe_.Sections()) {
            if (!(sec.characteristics & kExecMask)) continue;
            if (rva >= sec.virtual_address && rva - sec.virtual_address < sec.raw_size) return pe_.DataAtVa(va, 1) != nullptr;
        }
        return false;
    }
    uint8_t Mark(uint32_t va) const { return va >= lo_ && va < hi_ ? marks_[va - lo_] : kData; }
    uint8_t Byte(uint32_t va) const {
        const uint8_t* p = pe_.DataAtVa(va, 1);
        return p ? *p : 0;
    }

    // Where a compiler puts a function: right after int3/nop padding or a ret, or 16-aligned.
    bool StartLike(uint32_t va) const {
        const uint8_t prev = Byte(va - 1);
        if (prev == 0xCC || prev == 0x90 || prev == 0xC3) return true;
        if (Byte(va - 3) == 0xC2 && Mark(va - 3) == kStart) return true;
        return (va & 15u) == 0;
    }

    void Queue(uint32_t va, FunctionSource src, bool trusted) { queue_.push_back({va, src, trusted}); }

    void Drain() {
        while (!queue_.empty()) {
            const Root r = queue_.front();
            queue_.pop_front();
            Try(r.va, r.src, r.trusted);
        }
    }

    // va becomes a function if it is one already decoded at a function-like start, or if decoding
    // from it holds (trusted roots skip the checks).
    void Try(uint32_t va, FunctionSource src, bool trusted) {
        if (r_.functions.count(va) || !InCode(va)) return;
        if (labels_.count(va) && !trusted) return; // a switch case: a block of its function
        const uint8_t m = Mark(va);
        if (m == kStart) {
            if (trusted || src == FunctionSource::Call || StartLike(va)) r_.functions.emplace(va, src);
            return;
        }
        if (m != kUnknown) {
            if (trusted) r_.functions.emplace(va, src); // overlapping code the game really runs
            return;
        }
        Pending p;
        if (!trusted) ++r_.candidates_tried;
        if (!Explore(va, !trusted, p)) {
            ++r_.candidates_rejected;
            return;
        }
        r_.functions.emplace(va, src);
        Commit(p, trusted);
    }

    // Cases of the `jmp [4*idx + table]` at va: the bounds check's count, else entries while they
    // point into code near the jump (the same rule the lifter uses).
    bool SwitchCases(uint32_t va, std::vector<uint32_t>& cases, uint32_t& table, uint32_t& bytes) const {
        const uint8_t* p = pe_.DataAtVa(va, 7);
        if (!p || p[0] != 0xFF || p[1] != 0x24 || (p[2] & 0xC7u) != 0x85u || ((p[2] >> 3) & 7u) == 4u) return false;
        std::memcpy(&table, p + 3, 4);
        const uint32_t bound = X86JumpTableBound(pe_, va);
        const uint32_t n = bound ? bound : 1024;
        uint32_t i = 0;
        for (; i < n; ++i) {
            const uint8_t* q = pe_.DataAtVa(table + 4u * i, 4);
            if (!q) break;
            uint32_t t = 0;
            std::memcpy(&t, q, 4);
            const uint32_t d = t > va ? t - va : va - t;
            if (!InCode(t) || d > 0x20000u) {
                if (bound) continue; // an entry the bounds check rules out can hold anything
                break;
            }
            cases.push_back(t);
        }
        bytes = 4u * i;
        return true;
    }

    bool Explore(uint32_t start, bool speculative, Pending& p) {
        using K = X86InsnShape::Kind;
        std::vector<uint32_t> work{start};
        std::unordered_map<uint32_t, uint32_t> local;
        const bool start_primary = InPrimary(start);
        auto keep_going = [&]() { return !speculative; }; // speculative: reject; trusted: drop this path only
        while (!work.empty()) {
            const uint32_t va = work.back();
            work.pop_back();
            if (local.count(va)) continue;
            if (!InCode(va)) {
                if (speculative && !InAnyExec(va)) return false;
                continue;
            }
            if (InPrimary(va) != start_primary) { // never decode across: .securom junk must not mark .text
                p.far.push_back(va);
                continue;
            }
            const uint8_t m = ignore_marks_ ? kUnknown : Mark(va);
            if (m == kStart) continue; // merges into known code
            if (m != kUnknown) {
                if (!keep_going()) return false;
                continue;
            }
            if (local.size() >= opt_.max_candidate_instructions) break;
            const X86InsnShape sh = X86DecodeShape(pe_, va);
            if (sh.kind == K::Invalid || sh.len == 0 || !InCode(va + sh.len - 1)) {
                if (!keep_going()) return false;
                continue;
            }
            bool overlap = false;
            for (uint32_t k = 1; k < sh.len && !ignore_marks_; ++k) overlap = overlap || Mark(va + k) != kUnknown;
            if (overlap) {
                if (!keep_going()) return false;
                continue;
            }
            local.emplace(va, sh.len);
            const uint32_t next = va + sh.len;
            switch (sh.kind) {
                case K::Next:
                case K::IndirectCall:
                case K::ImportCall:
                    work.push_back(next);
                    break;
                case K::Call:
                    if (!InAnyExec(sh.target)) {
                        if (!keep_going()) return false;
                    } else if (InCode(sh.target)) {
                        p.calls.push_back(sh.target);
                    }
                    work.push_back(next);
                    break;
                case K::Jump:
                case K::CondJump:
                    if (sh.kind == K::Jump) p.end_seen = true;
                    if (!InAnyExec(sh.target)) {
                        if (!keep_going()) return false;
                    } else {
                        work.push_back(sh.target);
                    }
                    if (sh.kind == K::CondJump) work.push_back(next);
                    break;
                case K::IndirectJump: {
                    p.end_seen = true;
                    std::vector<uint32_t> cases;
                    uint32_t table = 0, bytes = 0;
                    if (SwitchCases(va, cases, table, bytes)) {
                        p.tables.push_back({table, bytes});
                        for (uint32_t c : cases) {
                            p.cases.push_back(c);
                            work.push_back(c);
                        }
                    }
                    break;
                }
                case K::ImportJump:
                case K::Return:
                    p.end_seen = true;
                    break;
                case K::Stop:
                    p.stop_seen = true;
                    break;
                case K::Invalid:
                    break;
            }
        }
        // Two paths of this decode that disagree on where instructions start: not code.
        std::vector<std::pair<uint32_t, uint32_t>> sorted(local.begin(), local.end());
        std::sort(sorted.begin(), sorted.end());
        for (size_t i = 0; i < sorted.size(); ++i) {
            if (i + 1 < sorted.size() && sorted[i].first + sorted[i].second > sorted[i + 1].first) {
                if (speculative) return false;
                continue; // trusted: keep the first, Commit skips the overlapping one
            }
            p.insns.push_back(sorted[i]);
        }
        if (speculative) { // a table that would overlap decoded code is no table
            for (const auto& [t, n] : p.tables) {
                for (uint32_t k = 0; k < n; ++k) {
                    if (local.count(t + k)) return false;
                }
            }
        }
        return true;
    }

    void Commit(const Pending& p, bool trusted) {
        for (const auto& [va, len] : p.insns) {
            bool free = true;
            for (uint32_t k = 0; k < len; ++k) free = free && Mark(va + k) == kUnknown;
            if (!free) continue;
            marks_[va - lo_] = kStart;
            for (uint32_t k = 1; k < len; ++k) marks_[va + k - lo_] = kInside;
        }
        for (const auto& [t, n] : p.tables) {
            ++r_.switch_tables;
            for (uint32_t k = 0; k < n; ++k) {
                if (InCode(t + k) && Mark(t + k) == kUnknown) marks_[t + k - lo_] = kData;
            }
        }
        for (uint32_t c : p.cases) {
            if (labels_.insert(c).second) ++r_.switch_cases;
        }
        // Callees of trusted code are trusted; callees of a candidate are judged on their own body,
        // so a callee that runs into data after a no-return call cannot reject the caller.
        for (uint32_t c : p.calls) Queue(c, FunctionSource::Call, trusted && InPrimary(c));
        for (uint32_t c : p.far) Queue(c, FunctionSource::Call, false);
    }

    // `push offset fn` (68 imm32) / `mov reg, offset fn` (B8+r imm32) in decoded code, pointing at a
    // function-like start: callbacks handed to the CRT, threads, window procedures.
    std::vector<uint32_t> ImmediateCandidates() const {
        std::vector<uint32_t> out;
        for (uint32_t i = 0; i + 5 <= marks_.size(); ++i) {
            if (marks_[i] != kStart) continue;
            const uint32_t va = lo_ + i;
            const uint8_t op = Byte(va);
            if (op != 0x68 && (op < 0xB8 || op > 0xBF)) continue;
            if (marks_[i + 4] != kInside || (i + 5 < marks_.size() && marks_[i + 5] == kInside)) continue; // 5 bytes long
            const uint8_t* q = pe_.DataAtVa(va + 1, 4);
            if (!q) continue;
            uint32_t t = 0;
            std::memcpy(&t, q, 4);
            if (InPrimary(t) && !r_.functions.count(t) && StartLike(t)) out.push_back(t);
        }
        return out;
    }

    // `call [abs32]` (FF 15) / `jmp [abs32]` (FF 25) in decoded code that is no import: the dword the
    // file holds there, when it points into code. SecuROM's .text thunks reach .securom this way.
    std::vector<uint32_t> SlotCandidates() const {
        std::vector<uint32_t> out;
        for (uint32_t i = 0; i + 6 <= marks_.size(); ++i) {
            if (marks_[i] != kStart) continue;
            const uint32_t va = lo_ + i;
            const uint8_t* p = pe_.DataAtVa(va, 6);
            if (!p || p[0] != 0xFF || (p[1] != 0x15 && p[1] != 0x25)) continue;
            uint32_t slot = 0;
            std::memcpy(&slot, p + 2, 4);
            if (pe_.FindImportByIatVa(slot)) continue;
            const uint8_t* q = pe_.DataAtVa(slot, 4);
            if (!q) continue;
            uint32_t t = 0;
            std::memcpy(&t, q, 4);
            if (InCode(t) && !r_.functions.count(t)) out.push_back(t);
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    // SecuROM steals instructions: it overwrites them with `jmp [slot]` (no import) and a few junk
    // bytes, and its VM runs the stolen code and jumps back right after the junk (Sims2EP9 0x44ace0,
    // 0x54c9e5, 0x472389). Which byte is not in the file, so every offset of the next kResumeWindow
    // whose decode is a plausible body becomes an entry: an entry nothing reaches costs only size.
    static constexpr uint32_t kResumeWindow = 20;

    void ResumePoints() {
        std::vector<std::pair<uint32_t, uint32_t>> thunks; // jump va, its length (6: jmp [slot])
        for (uint32_t i = 0; i + 6 <= marks_.size(); ++i) {
            if (marks_[i] != kStart) continue;
            const uint32_t va = lo_ + i;
            if (!InPrimary(va) || resume_done_.count(va)) continue;
            const uint8_t* p = pe_.DataAtVa(va, 6);
            if (!p) continue;
            if (p[0] == 0xFF && p[1] == 0x25) {
                uint32_t slot = 0;
                std::memcpy(&slot, p + 2, 4);
                if (pe_.FindImportByIatVa(slot) || !pe_.DataAtVa(slot, 4)) continue;
                thunks.push_back({va, 6u});
            }
        }
        for (const auto& [va, len] : thunks) {
            resume_done_.insert(va);
            for (uint32_t k = 0; k < kResumeWindow; ++k) {
                const uint32_t r = va + len + k;
                if (!InCode(r) || InPrimary(r) != InPrimary(va) || r_.functions.count(r) || labels_.count(r)) continue;
                const uint8_t b = Byte(r);
                if (b == 0xCC || b == 0x00) continue;
                Pending p;
                ++r_.candidates_tried;
                ignore_marks_ = Mark(r) != kUnknown; // inside code decoded from a junk byte (0x44acde)
                const bool ok = Explore(r, true, p);
                const bool alone = ignore_marks_;
                ignore_marks_ = false;
                if (!ok || p.stop_seen || !p.end_seen || p.insns.size() < 2) {
                    ++r_.candidates_rejected;
                    continue;
                }
                r_.functions.emplace(r, FunctionSource::Resume);
                if (alone) continue; // the lifter decodes its own copy; the marks stay as they are
                p.far.clear();
                Commit(p, false);
            }
        }
    }

    // Every run of undecoded .text bytes, from its start: the first offset whose speculative decode is
    // a plausible body becomes a function, then the search goes on after what it decoded.
    void FillGaps() {
        for (uint32_t i = 0; i < marks_.size(); ++i) {
            if (marks_[i] != kUnknown) continue;
            const uint32_t va = lo_ + i;
            if (!InPrimary(va)) continue;
            const uint8_t b = Byte(va);
            if (b == 0xCC || b == 0x90 || b == 0x00) continue; // padding
            if (labels_.count(va) || r_.functions.count(va)) continue;
            Pending p;
            ++r_.candidates_tried;
            if (!Explore(va, true, p) || p.stop_seen || !p.end_seen || p.insns.size() < 3) {
                ++r_.candidates_rejected;
                continue;
            }
            r_.functions.emplace(va, FunctionSource::Gap);
            // A guessed body seeds nothing in the extra ranges: there a wrong root reaches SecuROM's
            // VM, which may later return to a native frame long gone (Sims2EP9, 522 such roots).
            p.far.clear();
            Commit(p, false);
        }
    }

    // Compiler prologues right after padding or a ret, and the first byte after int3 padding at a
    // 16-byte boundary (MSVC's function alignment).
    std::vector<uint32_t> PrologueCandidates() const {
        static const std::vector<std::vector<uint8_t>> kHeads = {
            {0x55, 0x8B, 0xEC},             // push ebp; mov ebp, esp
            {0x8B, 0xFF, 0x55, 0x8B, 0xEC}, // mov edi, edi (hot-patch) + the above
            {0x55, 0x89, 0xE5},             // gcc / mingw
            {0x6A, 0xFF, 0x68},             // push -1; push handler (MSVC SEH frame)
            {0x64, 0xA1, 0x00, 0x00, 0x00, 0x00}, // mov eax, fs:[0]
        };
        std::vector<uint32_t> out;
        for (uint32_t i = 1; i < marks_.size(); ++i) {
            if (marks_[i] != kUnknown) continue;
            const uint32_t va = lo_ + i;
            if (!InPrimary(va)) continue;
            const uint8_t prev = Byte(va - 1);
            const bool after_end = prev == 0xCC || prev == 0x90 || prev == 0xC3 || (Byte(va - 3) == 0xC2 && Mark(va - 3) == kStart);
            if (!after_end) continue;
            bool head = false;
            for (const auto& h : kHeads) {
                const uint8_t* p = pe_.DataAtVa(va, h.size());
                head = head || (p && std::memcmp(p, h.data(), h.size()) == 0);
            }
            const bool aligned_after_pad = (va & 15u) == 0 && prev == 0xCC && Byte(va) != 0xCC;
            if (head || aligned_after_pad) out.push_back(va);
        }
        return out;
    }

    const PeImage& pe_;
    const StaticDiscoveryOptions& opt_;
    StaticDiscoveryResult& r_;
    std::vector<std::pair<uint32_t, uint32_t>> ranges_, extra_;
    uint32_t lo_ = 0, hi_ = 0;
    std::vector<uint8_t> marks_;
    std::set<uint32_t> labels_;
    std::deque<Root> queue_;
};

} // namespace

StaticDiscoveryResult DiscoverFunctions(const PeImage& pe, const StaticDiscoveryOptions& options) {
    StaticDiscoveryResult r;
    Discovery(pe, options, r).Run();
    return r;
}

} // namespace macky
