#include "macky/winmm.hpp"
#include "macky/win32_vfs.hpp"

#include <chrono>
#include <cstring>

namespace macky {

namespace {

const auto g_start_time = std::chrono::steady_clock::now();

struct MmioFile {
    HANDLE file = INVALID_HANDLE_VALUE;
};

uint32_t ReadU32LE(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

} // namespace

DWORD timeGetTime() {
    const auto now = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_start_time).count();
    return static_cast<DWORD>(ms);
}

MMRESULT timeBeginPeriod(uint32_t /*period_ms*/) {
    return TIMERR_NOERROR;
}

MMRESULT timeEndPeriod(uint32_t /*period_ms*/) {
    return TIMERR_NOERROR;
}

HMMIO mmioOpenA(LPCSTR file_name, MMIOINFO* /*mmioinfo*/, DWORD open_flags) {
    if (!file_name) {
        return nullptr;
    }
    DWORD access = GENERIC_READ;
    DWORD disp = OPEN_EXISTING;
    if ((open_flags & MMIO_WRITE) || (open_flags & MMIO_READWRITE)) {
        access = GENERIC_READ | GENERIC_WRITE;
        disp = OPEN_ALWAYS;
    }
    HANDLE h = CreateFileA(file_name, access, FILE_SHARE_READ, nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    return static_cast<HMMIO>(new MmioFile{h});
}

MMRESULT mmioClose(HMMIO hmmio, uint32_t /*flags*/) {
    if (!hmmio) {
        return 1;
    }
    auto* mf = static_cast<MmioFile*>(hmmio);
    if (mf->file != INVALID_HANDLE_VALUE) {
        CloseHandle(mf->file);
    }
    delete mf;
    return MMSYSERR_NOERROR;
}

LONG mmioRead(HMMIO hmmio, char* pch, LONG cch) {
    if (!hmmio || !pch || cch < 0) {
        return -1;
    }
    auto* mf = static_cast<MmioFile*>(hmmio);
    DWORD br = 0;
    if (ReadFile(mf->file, pch, static_cast<DWORD>(cch), &br, nullptr) != WIN32_TRUE) {
        return -1;
    }
    return static_cast<LONG>(br);
}

LONG mmioSeek(HMMIO hmmio, LONG offset, int origin) {
    if (!hmmio) {
        return -1;
    }
    auto* mf = static_cast<MmioFile*>(hmmio);
    DWORD method = FILE_BEGIN;
    if (origin == 1) method = FILE_CURRENT;
    else if (origin == 2) method = FILE_END;
    const DWORD res = SetFilePointer(mf->file, offset, nullptr, method);
    return (res == INVALID_SET_FILE_POINTER) ? -1 : static_cast<LONG>(res);
}

MMRESULT mmioDescend(HMMIO hmmio, MMCKINFO* ck, const MMCKINFO* ck_parent, uint32_t flags) {
    if (!hmmio || !ck) {
        return 1;
    }
    const DWORD end_limit = ck_parent ? (ck_parent->dwDataOffset + ck_parent->cksize) : 0xFFFFFFFFu;
    const bool find_chunk = (flags & MMIO_FINDCHUNK) != 0;
    const bool find_riff = (flags & MMIO_FINDRIFF) != 0;
    const bool find_list = (flags & MMIO_FINDLIST) != 0;
    const FOURCC target_id = find_riff ? MakeFourCC('R', 'I', 'F', 'F')
                           : (find_list ? MakeFourCC('L', 'I', 'S', 'T') : ck->ckid);
    const FOURCC target_type = ck->fccType;

    while (true) {
        const LONG cur = mmioSeek(hmmio, 0, 1);
        if (cur < 0 || static_cast<DWORD>(cur) >= end_limit) {
            return 1;
        }

        uint8_t hdr[8]{};
        if (mmioRead(hmmio, reinterpret_cast<char*>(hdr), 8) != 8) {
            return 1;
        }
        const FOURCC ckid = ReadU32LE(hdr);
        const DWORD cksize = ReadU32LE(hdr + 4);
        FOURCC fcc_type = 0;
        DWORD data_offset = static_cast<DWORD>(cur) + 8;

        if (ckid == MakeFourCC('R', 'I', 'F', 'F') || ckid == MakeFourCC('L', 'I', 'S', 'T')) {
            uint8_t form[4]{};
            if (mmioRead(hmmio, reinterpret_cast<char*>(form), 4) != 4) {
                return 1;
            }
            fcc_type = ReadU32LE(form);
            data_offset += 4;
        }

        const bool id_match = (!find_chunk && !find_riff && !find_list) || (ckid == target_id);
        const bool type_match = (!find_riff && !find_list) || (target_type == 0 || fcc_type == target_type);

        if (id_match && type_match) {
            ck->ckid = ckid;
            ck->cksize = (ckid == MakeFourCC('R', 'I', 'F', 'F') || ckid == MakeFourCC('L', 'I', 'S', 'T')) ? (cksize - 4) : cksize;
            ck->fccType = fcc_type;
            ck->dwDataOffset = data_offset;
            ck->dwFlags = 0;
            return MMSYSERR_NOERROR;
        }

        // Advance to next chunk (word-aligned)
        const DWORD padded = (cksize + 1u) & ~1u;
        const LONG next = static_cast<LONG>(static_cast<DWORD>(cur) + 8u + padded);
        if (mmioSeek(hmmio, next, 0) < 0) {
            return 1;
        }
    }
}

MMRESULT mmioAscend(HMMIO hmmio, MMCKINFO* ck, uint32_t /*flags*/) {
    if (!hmmio || !ck) {
        return 1;
    }
    const DWORD padded = (ck->cksize + 1u) & ~1u;
    const LONG target = static_cast<LONG>(ck->dwDataOffset + padded);
    return (mmioSeek(hmmio, target, 0) >= 0) ? MMSYSERR_NOERROR : 1;
}

} // namespace macky
