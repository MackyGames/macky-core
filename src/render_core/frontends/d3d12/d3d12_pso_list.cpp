#include "macky/d3d12/d3d12_pso_list.hpp"

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/shader_prep.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

namespace macky::d3d12 {

namespace {

bool WriteAtomic(const std::string& path, const void* data, size_t size) {
    char suffix[40];
    std::snprintf(suffix, sizeof(suffix), ".tmp.%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&suffix)));
    const std::string tmp = path + suffix;
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    bool ok = ::write(fd, data, size) == static_cast<ssize_t>(size);
    ok = ok && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool ReadAll(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return !out.empty();
}

std::string HexName(uint64_t h, const char* ext) {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "/%016llx%s", static_cast<unsigned long long>(h), ext);
    return buf;
}

} // namespace

DxilEmulation PsoEmulation(const D3D12PsoState& state) {
    DxilEmulation e;
    // IRInputTopology: 1 point, 2 line, 3 triangle, 4 patch (D3D12_PRIMITIVE_TOPOLOGY_TYPE 1..4).
    e.input_topology = state.topology_type <= 4 ? state.topology_type : 0u;
    for (uint32_t i = 0; i < state.num_elements && i < kPsoMaxInputElements; ++i) {
        const D3D12PsoElement& x = state.elements[i];
        e.input_layout.push_back({x.semantic_hash, x.semantic_index, x.format, x.slot, x.offset, x.per_instance,
                                  x.step_rate});
    }
    return e;
}

void D3D12PsoList::Open(const std::string& user_path, const std::string& seed_path) {
    std::lock_guard<std::mutex> lock(mu_);
    user_path_ = user_path;
    keys_.clear();
    set_.clear();
    stats_ = {};
    if (!seed_path.empty()) ReadLocked(seed_path);
    if (!user_path.empty()) ReadLocked(user_path);
}

bool D3D12PsoList::ReadLocked(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string line;
    const std::string mine = "D" + std::to_string(kPsoKeyFormatD3D12) + "\t";
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#' || line == "\r") continue;
        ++stats_.lines;
        D3D12PsoKey k;
        if (!ParsePsoKey(line, &k)) {
            const bool other = line.size() > 2 && line[0] == 'D' && line.compare(0, mine.size(), mine) != 0 &&
                               line.find_first_not_of("0123456789", 1) == line.find('\t');
            if (other) ++stats_.other_version;
            else ++stats_.corrupt;
            continue;
        }
        NormalizePsoState(&k.state);
        if (!set_.insert(k).second) {
            ++stats_.duplicates;
            continue;
        }
        keys_.push_back(k);
    }
    return true;
}

std::vector<D3D12PsoKey> D3D12PsoList::Keys() const {
    std::lock_guard<std::mutex> lock(mu_);
    return keys_;
}

size_t D3D12PsoList::Size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return keys_.size();
}

bool D3D12PsoList::Contains(const D3D12PsoKey& raw) const {
    D3D12PsoKey key = raw;
    NormalizePsoState(&key.state);
    std::lock_guard<std::mutex> lock(mu_);
    return set_.count(key) != 0;
}

D3D12PsoListStats D3D12PsoList::Stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stats_;
}

bool D3D12PsoList::Add(const D3D12PsoKey& raw) {
    D3D12PsoKey key = raw;
    NormalizePsoState(&key.state);
    std::lock_guard<std::mutex> lock(mu_);
    if (user_path_.empty() || set_.count(key)) return false;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(user_path_).parent_path(), ec);
    const int fd = ::open(user_path_.c_str(), O_RDWR | O_APPEND | O_CREAT, 0644);
    if (fd < 0) return false;
    std::string text;
    struct stat st {};
    if (::fstat(fd, &st) == 0) {
        if (st.st_size == 0) {
            text = "# macky D3D12 pipeline list v1: DXIL content hashes + normalized state, append-only "
                   "(no shader bytes)\n";
        } else {
            char lastc = '\n';
            if (::pread(fd, &lastc, 1, st.st_size - 1) == 1 && lastc != '\n') text = "\n";   // torn last line
        }
    }
    text += FormatPsoKey(key);
    text += '\n';
    const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());   // one write
    ::close(fd);
    if (!ok) return false;
    set_.insert(key);
    keys_.push_back(key);
    return true;
}

bool DxilSourceStore::PutShader(uint64_t hash, const uint8_t* data, size_t size) const {
    if (dir_.empty() || !data || !size) return false;
    const std::string path = dir_ + HexName(hash, ".dxil");
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0 && static_cast<size_t>(st.st_size) == size) return true;   // write once
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    return WriteAtomic(path, data, size);
}

bool DxilSourceStore::GetShader(uint64_t hash, std::vector<uint8_t>& out) const {
    if (dir_.empty() || !ReadAll(dir_ + HexName(hash, ".dxil"), out)) return false;
    return DxilContentHash(out.data(), out.size()) == hash;   // damaged or foreign: a miss
}

bool DxilSourceStore::PutRootSignature(uint64_t hash, const std::vector<uint8_t>& blob) const {
    if (dir_.empty() || blob.empty()) return false;
    const std::string path = dir_ + HexName(hash, ".rts0");
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0 && static_cast<size_t>(st.st_size) == blob.size()) return true;
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    return WriteAtomic(path, blob.data(), blob.size());
}

bool DxilSourceStore::GetRootSignature(uint64_t hash, std::vector<uint8_t>& out) const {
    if (dir_.empty() || !ReadAll(dir_ + HexName(hash, ".rts0"), out)) return false;
    return DxilContentHash(out.data(), out.size()) == hash;
}

std::shared_ptr<prep::CompileGuard> OpenD3D12CompileGuard(const std::string& cache_dir, const std::string& tool_identity,
                                                          size_t* recovered) {
    if (recovered) *recovered = 0;
    if (cache_dir.empty()) return nullptr;
    struct Holder {
        prep::NegativeCache negative;
        std::unique_ptr<prep::CompileGuard> guard;
    };
    auto h = std::make_shared<Holder>();
    const std::string dir = cache_dir + "/d3d12_guard";
    h->guard = std::make_unique<prep::CompileGuard>(dir, &h->negative);   // creates dir/inflight
    h->negative.Open(dir + "/negative.tsv", kD3D12GuardVersion, tool_identity);
    const size_t n = h->guard->RecoverCrashes().size();
    if (recovered) *recovered = n;
    if (h->negative.WasReset())
        std::fprintf(stderr, "[d3d12] compile guard: another converter, earlier verdicts discarded\n");
    prep::CompileGuard* g = h->guard.get();
    return std::shared_ptr<prep::CompileGuard>(std::move(h), g);   // keeps the negative cache alive
}

D3D12PrepareStats PrepareD3D12Pipelines(D3D12Device& device, DxilTranslator& translator, const D3D12PsoList& list,
                                        const DxilSourceStore& sources, unsigned threads,
                                        const std::function<void(uint32_t done, uint32_t total)>& progress,
                                        const std::function<bool()>& stop) {
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<D3D12PsoKey> keys = list.Keys();
    D3D12PrepareStats st;
    st.listed = static_cast<uint32_t>(keys.size());
    if (keys.empty()) return st;
    if (threads == 0) {
        const unsigned hw = std::max(2u, std::thread::hardware_concurrency());
        threads = std::min(8u, hw - 1);
    }
    threads = std::max(1u, std::min<unsigned>(threads, static_cast<unsigned>(keys.size())));
    gpu::GpuCompiler& compiler = device.Gpu().Compiler();

    std::atomic<size_t> next{0};
    size_t end = 0;  // of this batch
    std::atomic<bool> stopped{false};
    std::atomic<uint32_t> translated{0}, built{0}, from_archive{0}, missing{0}, rejected{0}, not_buildable{0},
        remembered{0};
    auto is_remembered = [](const std::string& why) { return why.find("(remembered") != std::string::npos; };
    auto work = [&]() {
        for (size_t i = next.fetch_add(1); i < end && !stopped; i = next.fetch_add(1)) {
            if (stop && stop()) {
                stopped = true;
                return;
            }
            if (progress) progress(static_cast<uint32_t>(i), static_cast<uint32_t>(keys.size())); // the ones before it are taken
            const D3D12PsoKey& k = keys[i];
            RootSignatureDesc rs;
            bool have_rs = false;
            if (k.root_signature) {
                std::vector<uint8_t> blob;
                std::string err;
                if (!sources.GetRootSignature(k.root_signature, blob) ||
                    !ParseRootSignature(blob.data(), blob.size(), rs, err)) {
                    ++missing;
                    continue;
                }
                have_rs = true;
            }
            static const ShaderStage kGraphics[5] = {ShaderStage::Vertex, ShaderStage::Pixel, ShaderStage::Domain,
                                                     ShaderStage::Hull, ShaderStage::Geometry};
            DxilTranslation t[5];
            const bool emulate = !k.state.compute && (k.shaders[2] || k.shaders[3] || k.shaders[4]);
            const DxilEmulation emu = emulate ? PsoEmulation(k.state) : DxilEmulation{};
            bool ok = true, miss = false;
            for (int s = 0; s < 5 && ok; ++s) {
                if (!k.shaders[s]) continue;
                std::vector<uint8_t> dxil;
                if (!sources.GetShader(k.shaders[s], dxil)) {
                    miss = true;
                    ok = false;
                    break;
                }
                const ShaderStage stage = k.state.compute ? ShaderStage::Compute : kGraphics[s];
                t[s] = emulate ? translator.TranslateEmulated(dxil.data(), dxil.size(), stage, have_rs ? &rs : nullptr, emu)
                               : translator.Translate(dxil.data(), dxil.size(), stage, have_rs ? &rs : nullptr);
                ok = t[s].ok;
                if (!ok && is_remembered(t[s].error)) ++remembered;
            }
            if (miss) {
                ++missing;
                continue;
            }
            if (!ok) {
                ++rejected;
                continue;
            }
            ++translated;
            if (k.state.compute) {
                // What D3D12Device::CreatePipelineStateFromMetallib does for a compute PSO (same
                // library hash, same [numthreads]), so the game's own call finds it ready.
                const DxilTranslation& cs = t[0];
                if (!compiler.LoadLibrary(cs.metallib.data(), cs.metallib.size(), cs.entry.c_str(), cs.hash)) {
                    ++not_buildable;
                    continue;
                }
                const bool archived = compiler.ArchiveHasComputePipeline(cs.hash, cs.threadgroup_size);
                std::string build_why;
                if (compiler.GetComputePipeline(cs.hash, cs.threadgroup_size, &build_why)) {
                    ++built;
                    if (archived) ++from_archive;
                } else if (is_remembered(build_why)) {
                    ++remembered;
                }
                continue;
            }
            D3D12MetallibPipelineDesc d;
            d.vs = &t[0];
            d.ps = k.shaders[1] ? &t[1] : nullptr;
            d.other_stages = emulate;
            d.ds = k.shaders[2] ? &t[2] : nullptr;
            d.hs = k.shaders[3] ? &t[3] : nullptr;
            d.gs = k.shaders[4] ? &t[4] : nullptr;
            d.state = k.state;
            if (emulate) {
                // Same build as CreatePipelineStateFromMetallib's emulation branch.
                gpu::GpuEmulationPipelineDesc ed;
                std::string why, build_why;
                if (!device.BuildEmulationPipelineDesc(d, &ed, &why)) {
                    ++not_buildable;
                    continue;
                }
                if (compiler.GetEmulationPipeline(ed, &build_why)) ++built;
                else if (is_remembered(build_why)) ++remembered;
                continue;
            }
            gpu::GpuPipelineDesc pd;
            std::string why;
            if (!device.BuildMetallibPipelineDesc(d, &pd, &why)) {
                ++not_buildable;
                continue;
            }
            const bool archived = compiler.ArchiveHasPipeline(pd);
            std::string build_why;
            if (compiler.GetPipeline(pd, &build_why)) {
                ++built;
                if (archived) ++from_archive;
            } else if (is_remembered(build_why)) {
                ++remembered;
            }
        }
    };
    for (size_t from = 0; from < keys.size() && !stopped; from = end) {
        end = std::min(keys.size(), from + kPrepareBatch);
        next = from;
        std::vector<std::thread> pool;
        for (unsigned i = 1; i < threads; ++i) pool.emplace_back(work);
        work();
        for (auto& th : pool) th.join();
        compiler.FlushArchiveStore();   // no compile runs now
    }
    st.stopped = stopped;
    if (progress && !st.stopped) progress(static_cast<uint32_t>(keys.size()), static_cast<uint32_t>(keys.size()));

    st.translated = translated;
    st.built = built;
    st.from_archive = from_archive;
    st.missing_source = missing;
    st.rejected = rejected;
    st.not_buildable = not_buildable;
    st.remembered = remembered;
    st.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr,
                 "[d3d12] prepare: %u listed, %u translated, %u built (%u from the archive), %u rejected, "
                 "%u not buildable yet, %u without source, %u skipped by a remembered verdict, %.2f s on %u threads\n",
                 st.listed, st.translated, st.built, st.from_archive, st.rejected, st.not_buildable,
                 st.missing_source, st.remembered, st.seconds, threads);
    return st;
}

} // namespace macky::d3d12
