// WINMM multimedia file I/O (mmio*) for guest code: RIFF/WAV parsing over a file opened
// through the VFS or over a memory block (FOURCC_MEM). Read-only: the whole file is loaded at
// mmioOpen, then reads, seeks, chunk descend/ascend and direct buffer access (mmioGetInfo /
// mmioAdvance / mmioSetInfo) work on that copy.

#include "x86_shims_winmm_mmio.hpp"

#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kFourccMem = 0x204D454Du;  // 'MEM '
constexpr uint32_t kFourccRiff = 0x46464952u; // 'RIFF'
constexpr uint32_t kFourccList = 0x5453494Cu; // 'LIST'
constexpr uint32_t kMmioFindChunk = 0x10u, kMmioFindRiff = 0x20u, kMmioFindList = 0x40u;
constexpr uint32_t kMmioErrChunkNotFound = 265u, kMmioErrCannotRead = 260u, kMmioErrFileNotFound = 257u;
constexpr uint32_t kMmioWriteMask = 0x3u; // MMIO_WRITE | MMIO_READWRITE
constexpr uint32_t kBufferSize = 0x4000u;

struct MmioFile {
    std::vector<uint8_t> data;
    uint32_t pos = 0;
    uint32_t guest_buffer = 0; // for mmioGetInfo/mmioAdvance
    uint32_t buffer_offset = 0; // file offset of guest_buffer[0]
    uint32_t buffer_len = 0;
};

struct MmioTable {
    std::map<uint32_t, MmioFile> files;
    uint32_t next = 0x00710000u;
};

bool PopN(HybridCpuState& cpu, X86HybridExecutor& e, uint32_t* out, int n) {
    for (int i = 0; i < n; ++i) {
        if (!e.Pop32(cpu, out[i])) return false;
    }
    return true;
}

bool LoadHostFile(const std::string& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileA(path.c_str(), 0x80000000u /*GENERIC_READ*/, 1u, nullptr, 3u /*OPEN_EXISTING*/, 0x80u, nullptr);
    if (h == nullptr || h == reinterpret_cast<HANDLE>(static_cast<intptr_t>(-1))) return false;
    const DWORD size = GetFileSize(h, nullptr);
    if (size == 0xFFFFFFFFu) { CloseHandle(h); return false; }
    out.resize(size);
    DWORD got = 0;
    const BOOL ok = size ? ReadFile(h, out.data(), size, &got, nullptr) : 1;
    CloseHandle(h);
    out.resize(got);
    return ok != 0;
}

uint32_t ReadU32(const MmioFile& f, uint32_t off) {
    uint32_t v = 0;
    if (off + 4u <= f.data.size()) std::memcpy(&v, f.data.data() + off, 4);
    return v;
}

// Fills the guest MMIOINFO with the direct-access buffer state (pchBuffer..pchEndRead).
void WriteInfo(X86HybridExecutor& e, const MmioFile& f, uint32_t info, uint32_t handle) {
    e.WriteGuestU32(info + 20u, kBufferSize);                                   // cchBuffer
    e.WriteGuestU32(info + 24u, f.guest_buffer);                                // pchBuffer
    e.WriteGuestU32(info + 28u, f.guest_buffer + (f.pos - f.buffer_offset));    // pchNext
    e.WriteGuestU32(info + 32u, f.guest_buffer + f.buffer_len);                 // pchEndRead
    e.WriteGuestU32(info + 36u, f.guest_buffer + f.buffer_len);                 // pchEndWrite
    e.WriteGuestU32(info + 40u, f.buffer_offset);                               // lBufOffset
    e.WriteGuestU32(info + 44u, f.buffer_offset + f.buffer_len);                // lDiskOffset
    e.WriteGuestU32(info + 68u, handle);                                        // hmmio
}

void FillBuffer(X86HybridExecutor& e, MmioFile& f) {
    if (!f.guest_buffer) f.guest_buffer = e.HeapAllocBlock(kBufferSize, true);
    f.buffer_offset = std::min<uint32_t>(f.pos, static_cast<uint32_t>(f.data.size()));
    f.buffer_len = std::min<uint32_t>(kBufferSize, static_cast<uint32_t>(f.data.size()) - f.buffer_offset);
    if (f.buffer_len) e.WriteGuestBytes(f.guest_buffer, f.data.data() + f.buffer_offset, f.buffer_len);
}

// The guest may have consumed buffered bytes: its pchNext is the real position.
void SyncFromInfo(X86HybridExecutor& e, MmioFile& f, uint32_t info) {
    uint32_t next = 0;
    if (info && f.guest_buffer && e.ReadGuestU32(info + 28u, next) && next >= f.guest_buffer &&
        next <= f.guest_buffer + f.buffer_len) {
        f.pos = f.buffer_offset + (next - f.guest_buffer);
    }
}

} // namespace

void RegisterMmioShims(X86HybridExecutor& exec) {
    auto t = std::make_shared<MmioTable>();

    // mmioOpenA(szFilename, LPMMIOINFO, dwOpenFlags)
    exec.RegisterImportHandler("mmioOpenA", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        MmioFile f;
        uint32_t fcc = 0, cch = 0, pch = 0;
        if (a[1]) { e.ReadGuestU32(a[1] + 4u, fcc); e.ReadGuestU32(a[1] + 20u, cch); e.ReadGuestU32(a[1] + 24u, pch); }
        bool ok = false;
        if (fcc == kFourccMem && pch) {
            f.data.resize(cch);
            ok = e.ReadGuestBytes(pch, f.data.data(), cch);
        } else if (a[0] && !(a[2] & kMmioWriteMask)) {
            ok = LoadHostFile(e.ReadGuestCString(a[0]), f.data);
        }
        if (!ok) {
            if (a[1]) e.WriteGuestU32(a[1] + 12u, kMmioErrFileNotFound); // wErrorRet
            cpu.regs[0] = 0u;
            return true;
        }
        const uint32_t h = t->next += 4u;
        t->files[h] = std::move(f);
        if (a[1]) { e.WriteGuestU32(a[1] + 12u, 0u); e.WriteGuestU32(a[1] + 68u, h); }
        cpu.regs[0] = h;
        return true;
    });
    exec.RegisterImportHandler("mmioClose", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        auto it = t->files.find(a[0]);
        if (it != t->files.end()) {
            if (it->second.guest_buffer) e.HeapFreeBlock(it->second.guest_buffer);
            t->files.erase(it);
        }
        cpu.regs[0] = 0u;
        return true;
    });
    // mmioRead(hmmio, pch, cch): bytes read, 0 at the end, -1 on error.
    exec.RegisterImportHandler("mmioRead", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = t->files.find(a[0]);
        if (it == t->files.end() || static_cast<int32_t>(a[2]) < 0) { cpu.regs[0] = 0xFFFFFFFFu; return true; }
        MmioFile& f = it->second;
        const uint32_t n = std::min<uint32_t>(a[2], static_cast<uint32_t>(f.data.size()) - std::min<uint32_t>(f.pos, static_cast<uint32_t>(f.data.size())));
        if (n) e.WriteGuestBytes(a[1], f.data.data() + f.pos, n);
        f.pos += n;
        cpu.regs[0] = n;
        return true;
    });
    // mmioSeek(hmmio, lOffset, iOrigin): SEEK_SET / SEEK_CUR / SEEK_END.
    exec.RegisterImportHandler("mmioSeek", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = t->files.find(a[0]);
        if (it == t->files.end()) { cpu.regs[0] = 0xFFFFFFFFu; return true; }
        MmioFile& f = it->second;
        const int64_t base = (a[2] == 1u) ? f.pos : (a[2] == 2u) ? static_cast<int64_t>(f.data.size()) : 0;
        const int64_t np = base + static_cast<int32_t>(a[1]);
        if (np < 0) { cpu.regs[0] = 0xFFFFFFFFu; return true; }
        f.pos = static_cast<uint32_t>(np);
        cpu.regs[0] = f.pos;
        return true;
    });
    // mmioDescend(hmmio, LPMMCKINFO lpck, const MMCKINFO* lpckParent, wFlags)
    // MMCKINFO: ckid, cksize, fccType, dwDataOffset, dwFlags.
    exec.RegisterImportHandler("mmioDescend", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        auto it = t->files.find(a[0]);
        if (it == t->files.end() || !a[1]) { cpu.regs[0] = kMmioErrCannotRead; return true; }
        MmioFile& f = it->second;
        uint32_t end = static_cast<uint32_t>(f.data.size());
        if (a[2]) {
            uint32_t psize = 0, poff = 0;
            e.ReadGuestU32(a[2] + 4u, psize);
            e.ReadGuestU32(a[2] + 12u, poff);
            end = std::min<uint32_t>(end, poff + psize);
        }
        uint32_t want_id = 0, want_type = 0;
        e.ReadGuestU32(a[1], want_id);
        e.ReadGuestU32(a[1] + 8u, want_type);
        const uint32_t mode = a[3] & (kMmioFindChunk | kMmioFindRiff | kMmioFindList);
        while (f.pos + 8u <= end) {
            const uint32_t id = ReadU32(f, f.pos), size = ReadU32(f, f.pos + 4u);
            const uint32_t data_off = f.pos + 8u;
            const bool is_list = id == kFourccRiff || id == kFourccList;
            const uint32_t type = is_list ? ReadU32(f, data_off) : 0u;
            bool match = true;
            if (mode == kMmioFindChunk) match = id == want_id;
            else if (mode == kMmioFindRiff) match = id == kFourccRiff && type == want_type;
            else if (mode == kMmioFindList) match = id == kFourccList && type == want_type;
            if (match) {
                const uint32_t ck[5] = {id, size, type, data_off, 0u};
                e.WriteGuestBytes(a[1], ck, sizeof(ck));
                f.pos = data_off + (is_list ? 4u : 0u);
                cpu.regs[0] = 0u;
                return true;
            }
            if (!mode) break;
            f.pos = data_off + size + (size & 1u); // chunks are word-aligned
        }
        cpu.regs[0] = kMmioErrChunkNotFound;
        return true;
    });
    // mmioAscend(hmmio, LPMMCKINFO, wFlags): to the end of the chunk (word-aligned).
    exec.RegisterImportHandler("mmioAscend", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = t->files.find(a[0]);
        if (it == t->files.end() || !a[1]) { cpu.regs[0] = kMmioErrCannotRead; return true; }
        uint32_t size = 0, off = 0;
        e.ReadGuestU32(a[1] + 4u, size);
        e.ReadGuestU32(a[1] + 12u, off);
        it->second.pos = off + size + (size & 1u);
        cpu.regs[0] = 0u;
        return true;
    });
    // Direct buffer access: mmioGetInfo / mmioAdvance / mmioSetInfo (hmmio, LPMMIOINFO, wFlags).
    exec.RegisterImportHandler("mmioGetInfo", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = t->files.find(a[0]);
        if (it == t->files.end() || !a[1]) { cpu.regs[0] = kMmioErrCannotRead; return true; }
        std::vector<uint8_t> z(72, 0);
        e.WriteGuestBytes(a[1], z.data(), z.size());
        FillBuffer(e, it->second);
        WriteInfo(e, it->second, a[1], a[0]);
        cpu.regs[0] = 0u;
        return true;
    });
    exec.RegisterImportHandler("mmioAdvance", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = t->files.find(a[0]);
        if (it == t->files.end() || !a[1]) { cpu.regs[0] = kMmioErrCannotRead; return true; }
        SyncFromInfo(e, it->second, a[1]);
        FillBuffer(e, it->second);
        WriteInfo(e, it->second, a[1], a[0]);
        cpu.regs[0] = 0u;
        return true;
    });
    exec.RegisterImportHandler("mmioSetInfo", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = t->files.find(a[0]);
        if (it != t->files.end()) SyncFromInfo(e, it->second, a[1]);
        cpu.regs[0] = 0u;
        return true;
    });
}

} // namespace macky
