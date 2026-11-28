#include "macky/win32_vfs.hpp"

#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

namespace {

void TestCaseInsensitiveResolutionAndRead(const fs::path& game_root) {
    fs::create_directories(game_root / "TSData" / "Res" / "CSConfig");
    {
        std::ofstream out(game_root / "TSData" / "Res" / "CSConfig" / "Graphics Rules.sgr", std::ios::binary);
        out << "setb useShaders true\n";
    }

    macky::HANDLE h = macky::CreateFileA(
        "C:\\tsdata\\res\\csconfig\\graphics rules.sgr",
        macky::GENERIC_READ,
        macky::FILE_SHARE_READ,
        nullptr,
        macky::OPEN_EXISTING,
        macky::FILE_ATTRIBUTE_NORMAL,
        nullptr);

    assert(h != macky::INVALID_HANDLE_VALUE);
    assert(macky::GetFileSize(h, nullptr) == 21);

    char buf[64]{};
    macky::DWORD read = 0;
    assert(macky::ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr) == macky::WIN32_TRUE);
    assert(read == 21);
    assert(std::string(buf) == "setb useShaders true\n");

    // Seek back and re-read partial
    assert(macky::SetFilePointer(h, 5, nullptr, macky::FILE_BEGIN) == 5);
    std::memset(buf, 0, sizeof(buf));
    assert(macky::ReadFile(h, buf, 10, &read, nullptr) == macky::WIN32_TRUE);
    assert(read == 10);
    assert(std::string(buf) == "useShaders");

    assert(macky::CloseHandle(h) == macky::WIN32_TRUE);
}

void TestDocumentsRoutingAndWrite(const fs::path& docs_root) {
    macky::HANDLE h = macky::CreateFileA(
        "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\Config\\userProps.xml",
        macky::GENERIC_READ | macky::GENERIC_WRITE,
        0,
        nullptr,
        macky::CREATE_ALWAYS,
        macky::FILE_ATTRIBUTE_NORMAL,
        nullptr);

    assert(h != macky::INVALID_HANDLE_VALUE);
    const char payload[] = "<props>ok</props>";
    macky::DWORD written = 0;
    assert(macky::WriteFile(h, payload, sizeof(payload) - 1, &written, nullptr) == macky::WIN32_TRUE);
    assert(written == sizeof(payload) - 1);
    assert(macky::CloseHandle(h) == macky::WIN32_TRUE);

    assert(fs::exists(docs_root / "EA Games" / "The Sims 2" / "Config" / "userProps.xml"));
}

void TestMissingFileAndAttributes(const fs::path& game_root) {
    (void)game_root;
    macky::HANDLE missing = macky::CreateFileA(
        "C:\\does\\not\\exist.package",
        macky::GENERIC_READ,
        macky::FILE_SHARE_READ,
        nullptr,
        macky::OPEN_EXISTING,
        macky::FILE_ATTRIBUTE_NORMAL,
        nullptr);
    assert(missing == macky::INVALID_HANDLE_VALUE);
    assert(macky::GetLastError() == macky::ERROR_FILE_NOT_FOUND);

    assert(macky::GetFileAttributesA("TSData\\Res\\CSConfig") == macky::FILE_ATTRIBUTE_DIRECTORY);
    assert(macky::GetFileAttributesA("tsdata\\res\\csconfig\\GRAPHICS RULES.SGR") == macky::FILE_ATTRIBUTE_NORMAL);
    assert(macky::GetFileAttributesA("missing.txt") == macky::INVALID_FILE_ATTRIBUTES);
}

} // namespace

int main() {
    const fs::path temp_base = fs::temp_directory_path() / "macky_vfs_test";
    fs::remove_all(temp_base);

    const fs::path game_root = temp_base / "game";
    const fs::path docs_root = temp_base / "docs";
    fs::create_directories(game_root);
    fs::create_directories(docs_root);

    macky::Win32Vfs::Instance().SetGameRoot(game_root.string());
    macky::Win32Vfs::Instance().SetDocumentsRoot(docs_root.string());

    TestCaseInsensitiveResolutionAndRead(game_root);
    TestDocumentsRoutingAndWrite(docs_root);
    TestMissingFileAndAttributes(game_root);

    fs::remove_all(temp_base);
    std::cout << "[test_win32_vfs] All tests passed.\n";
    return 0;
}
