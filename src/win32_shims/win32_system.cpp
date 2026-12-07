#include "macky/win32_system.hpp"

#include <sys/sysctl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {

namespace {

uint64_t QueryPhysicalMemoryBytes() {
    uint64_t memsize = 0;
    size_t len = sizeof(memsize);
    if (::sysctlbyname("hw.memsize", &memsize, &len, nullptr, 0) == 0 && memsize > 0) {
        return memsize;
    }
    return kMax32BitReportedRamBytes;
}

uint64_t CapMemoryFor32Bit(uint64_t bytes) {
    return std::min(bytes, kMax32BitReportedRamBytes);
}

// Width in the high half, height in the low half: one atomic word so readers never see a
// width from one Set call and a height from another.
std::atomic<uint64_t> g_host_display_size{
    (static_cast<uint64_t>(kDefaultDesktopWidth) << 32) | kDefaultDesktopHeight};

} // namespace

namespace {
std::atomic<uint32_t> g_guest_lcid{kDefaultGuestLcid};
}  // namespace

void SetGuestLcid(uint32_t lcid) { g_guest_lcid.store(lcid ? lcid : kDefaultGuestLcid, std::memory_order_relaxed); }
uint32_t GetGuestLcid() { return g_guest_lcid.load(std::memory_order_relaxed); }

void SetHostPrimaryDisplaySize(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) {
        width = kDefaultDesktopWidth;
        height = kDefaultDesktopHeight;
    }
    g_host_display_size.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_relaxed);
}

void GetHostPrimaryDisplaySize(uint32_t& width, uint32_t& height) {
    const uint64_t v = g_host_display_size.load(std::memory_order_relaxed);
    width = static_cast<uint32_t>(v >> 32);
    height = static_cast<uint32_t>(v);
}

void GlobalMemoryStatus(MEMORYSTATUS* lpBuffer) {
    if (lpBuffer == nullptr) {
        return;
    }
    const uint64_t total_phys = CapMemoryFor32Bit(QueryPhysicalMemoryBytes());
    const uint64_t avail_phys = total_phys > (256ull * 1024ull * 1024ull)
        ? total_phys - (256ull * 1024ull * 1024ull)
        : total_phys / 2;
    const uint64_t total_virtual = kMax32BitReportedRamBytes;
    const uint64_t avail_virtual = total_virtual - (128ull * 1024ull * 1024ull);

    lpBuffer->dwLength = sizeof(MEMORYSTATUS);
    lpBuffer->dwMemoryLoad = 25;
    lpBuffer->dwTotalPhys = static_cast<SIZE_T>(total_phys);
    lpBuffer->dwAvailPhys = static_cast<SIZE_T>(avail_phys);
    lpBuffer->dwTotalPageFile = static_cast<SIZE_T>(total_phys);
    lpBuffer->dwAvailPageFile = static_cast<SIZE_T>(avail_phys);
    lpBuffer->dwTotalVirtual = static_cast<SIZE_T>(total_virtual);
    lpBuffer->dwAvailVirtual = static_cast<SIZE_T>(avail_virtual);
}

BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX* lpBuffer) {
    if (lpBuffer == nullptr || lpBuffer->dwLength < sizeof(MEMORYSTATUSEX)) {
        return WIN32_FALSE;
    }
    const uint64_t total_phys = CapMemoryFor32Bit(QueryPhysicalMemoryBytes());
    const uint64_t avail_phys = total_phys > (256ull * 1024ull * 1024ull)
        ? total_phys - (256ull * 1024ull * 1024ull)
        : total_phys / 2;
    const uint64_t total_virtual = kMax32BitReportedRamBytes;
    const uint64_t avail_virtual = total_virtual - (128ull * 1024ull * 1024ull);

    lpBuffer->dwMemoryLoad = 25;
    lpBuffer->ullTotalPhys = total_phys;
    lpBuffer->ullAvailPhys = avail_phys;
    lpBuffer->ullTotalPageFile = total_phys;
    lpBuffer->ullAvailPageFile = avail_phys;
    lpBuffer->ullTotalVirtual = total_virtual;
    lpBuffer->ullAvailVirtual = avail_virtual;
    lpBuffer->ullAvailExtendedVirtual = 0;
    return WIN32_TRUE;
}

} // namespace macky
