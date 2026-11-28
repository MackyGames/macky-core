#pragma once

#include "macky/win32_types.hpp"

#include <cstdint>

namespace macky {

using MMRESULT = uint32_t;
using FOURCC = uint32_t;
using HMMIO = void*;

inline constexpr MMRESULT TIMERR_NOERROR = 0;
inline constexpr MMRESULT MMSYSERR_NOERROR = 0;

// mmioOpen flags
inline constexpr DWORD MMIO_READ = 0x00000000u;
inline constexpr DWORD MMIO_WRITE = 0x00000001u;
inline constexpr DWORD MMIO_READWRITE = 0x00000002u;

// mmioDescend flags
inline constexpr DWORD MMIO_FINDCHUNK = 0x0010u;
inline constexpr DWORD MMIO_FINDRIFF = 0x0020u;
inline constexpr DWORD MMIO_FINDLIST = 0x0040u;

constexpr FOURCC MakeFourCC(char c0, char c1, char c2, char c3) {
    return static_cast<FOURCC>(static_cast<uint8_t>(c0)) |
           (static_cast<FOURCC>(static_cast<uint8_t>(c1)) << 8) |
           (static_cast<FOURCC>(static_cast<uint8_t>(c2)) << 16) |
           (static_cast<FOURCC>(static_cast<uint8_t>(c3)) << 24);
}

struct MMCKINFO {
    FOURCC ckid;
    DWORD cksize;
    FOURCC fccType;
    DWORD dwDataOffset;
    DWORD dwFlags;
};

struct MMIOINFO {
    DWORD dwFlags;
    FOURCC fccIOProc;
    void* pIOProc;
    uint32_t wErrorRet;
    HANDLE htask;
    LONG cchBuffer;
    char* pchBuffer;
    char* pchNext;
    char* pchEndRead;
    char* pchEndWrite;
    LONG lBufOffset;
    LONG lDiskOffset;
    DWORD adwInfo[3];
    DWORD dwReserved1;
    DWORD dwReserved2;
    HMMIO hmmio;
};

DWORD timeGetTime();
MMRESULT timeBeginPeriod(uint32_t period_ms);
MMRESULT timeEndPeriod(uint32_t period_ms);

HMMIO mmioOpenA(LPCSTR file_name, MMIOINFO* mmioinfo, DWORD open_flags);
MMRESULT mmioClose(HMMIO hmmio, uint32_t flags);
MMRESULT mmioDescend(HMMIO hmmio, MMCKINFO* ck, const MMCKINFO* ck_parent, uint32_t flags);
MMRESULT mmioAscend(HMMIO hmmio, MMCKINFO* ck, uint32_t flags);
LONG mmioRead(HMMIO hmmio, char* pch, LONG cch);
LONG mmioSeek(HMMIO hmmio, LONG offset, int origin);

} // namespace macky
