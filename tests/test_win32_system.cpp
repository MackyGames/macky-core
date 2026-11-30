#include "macky/win32_system.hpp"

#include <cassert>
#include <unistd.h>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

namespace {

void TestGlobalMemoryStatusCap() {
    constexpr uint64_t kMax4095MB = 4095ull * 1024ull * 1024ull;

    macky::MEMORYSTATUS ms{};
    macky::GlobalMemoryStatus(&ms);
    assert(ms.dwLength == sizeof(macky::MEMORYSTATUS));
    assert(ms.dwTotalPhys > 0);
    assert(ms.dwTotalPhys <= kMax4095MB);
    assert(ms.dwAvailPhys > 0);
    assert(ms.dwAvailPhys <= ms.dwTotalPhys);
    assert(ms.dwTotalVirtual > 0);
    assert(ms.dwTotalVirtual <= kMax4095MB);

    macky::MEMORYSTATUSEX msex{};
    msex.dwLength = sizeof(macky::MEMORYSTATUSEX);
    assert(macky::GlobalMemoryStatusEx(&msex) == macky::WIN32_TRUE);
    assert(msex.ullTotalPhys > 0);
    assert(msex.ullTotalPhys <= kMax4095MB);
    assert(msex.ullAvailPhys > 0);
    assert(msex.ullAvailPhys <= msex.ullTotalPhys);
}

void TestRegistryCreateSetOpenQueryClose() {
    macky::Win32Registry::Instance().Clear();

    macky::HKEY hKey = nullptr;
    macky::DWORD disposition = 0;
    assert(macky::RegCreateKeyExA(
        macky::HKEY_LOCAL_MACHINE,
        "SOFTWARE\\EA GAMES\\The Sims 2",
        0,
        nullptr,
        macky::REG_OPTION_NON_VOLATILE,
        macky::KEY_ALL_ACCESS,
        nullptr,
        &hKey,
        &disposition) == macky::ERROR_SUCCESS);
    assert(hKey != nullptr);
    assert(disposition == macky::REG_CREATED_NEW_KEY);

    const char install_dir[] = "C:\\Program Files\\EA GAMES\\The Sims 2";
    assert(macky::RegSetValueExA(
        hKey,
        "Install Dir",
        0,
        macky::REG_SZ,
        reinterpret_cast<const macky::BYTE*>(install_dir),
        static_cast<macky::DWORD>(sizeof(install_dir))) == macky::ERROR_SUCCESS);

    const macky::DWORD language_id = 1;
    assert(macky::RegSetValueExA(
        hKey,
        "Language",
        0,
        macky::REG_DWORD,
        reinterpret_cast<const macky::BYTE*>(&language_id),
        sizeof(language_id)) == macky::ERROR_SUCCESS);

    assert(macky::RegCloseKey(hKey) == macky::ERROR_SUCCESS);

    // Re-open with different casing
    macky::HKEY hOpened = nullptr;
    assert(macky::RegOpenKeyExA(
        macky::HKEY_LOCAL_MACHINE,
        "software\\ea games\\the sims 2",
        0,
        macky::KEY_READ,
        &hOpened) == macky::ERROR_SUCCESS);
    assert(hOpened != nullptr);

    // Query string value with different casing
    char buffer[128]{};
    macky::DWORD type = 0;
    macky::DWORD size = sizeof(buffer);
    assert(macky::RegQueryValueExA(
        hOpened,
        "install dir",
        nullptr,
        &type,
        reinterpret_cast<macky::LPBYTE>(buffer),
        &size) == macky::ERROR_SUCCESS);
    assert(type == macky::REG_SZ);
    assert(size == sizeof(install_dir));
    assert(std::string(buffer) == install_dir);

    // Query DWORD value
    macky::DWORD out_lang = 0;
    macky::DWORD out_lang_size = sizeof(out_lang);
    assert(macky::RegQueryValueExA(
        hOpened,
        "LANGUAGE",
        nullptr,
        &type,
        reinterpret_cast<macky::LPBYTE>(&out_lang),
        &out_lang_size) == macky::ERROR_SUCCESS);
    assert(type == macky::REG_DWORD);
    assert(out_lang_size == sizeof(out_lang));
    assert(out_lang == 1);

    assert(macky::RegCloseKey(hOpened) == macky::ERROR_SUCCESS);

    // Closing an already-closed handle must fail with ERROR_INVALID_HANDLE
    assert(macky::RegCloseKey(hOpened) == macky::ERROR_INVALID_HANDLE);
}

void TestRegistryPersistence() {
    const fs::path temp_file = fs::temp_directory_path() / ("macky_reg_test_" + std::to_string(::getpid()) + ".json");
    fs::remove(temp_file);

    assert(macky::Win32Registry::Instance().SaveToFile(temp_file.string()));
    macky::Win32Registry::Instance().Clear();

    macky::HKEY hMissing = nullptr;
    assert(macky::RegOpenKeyExA(
        macky::HKEY_LOCAL_MACHINE,
        "SOFTWARE\\EA GAMES\\The Sims 2",
        0,
        macky::KEY_READ,
        &hMissing) == macky::ERROR_FILE_NOT_FOUND);

    assert(macky::Win32Registry::Instance().LoadFromFile(temp_file.string()));

    macky::HKEY hLoaded = nullptr;
    assert(macky::RegOpenKeyExA(
        macky::HKEY_LOCAL_MACHINE,
        "SOFTWARE\\EA GAMES\\The Sims 2",
        0,
        macky::KEY_READ,
        &hLoaded) == macky::ERROR_SUCCESS);

    char buffer[128]{};
    macky::DWORD type = 0;
    macky::DWORD size = sizeof(buffer);
    assert(macky::RegQueryValueExA(
        hLoaded,
        "Install Dir",
        nullptr,
        &type,
        reinterpret_cast<macky::LPBYTE>(buffer),
        &size) == macky::ERROR_SUCCESS);
    assert(std::string(buffer) == "C:\\Program Files\\EA GAMES\\The Sims 2");
    assert(macky::RegCloseKey(hLoaded) == macky::ERROR_SUCCESS);

    fs::remove(temp_file);
}

} // namespace

int main() {
    TestGlobalMemoryStatusCap();
    TestRegistryCreateSetOpenQueryClose();
    TestRegistryPersistence();

    std::cout << "[test_win32_system] All tests passed.\n";
    return 0;
}
