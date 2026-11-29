#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <iostream>
#include <sstream>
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

std::string ReadAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

bool Has(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }

// Synthetic script with the shape of a Sims 2 rules file (written for this test, not EA's text).
const char kRulesFixture[] =
    "seti Medium 2\r\n"
    "include \"Video Cards.sgr\"\r\n"
    "setb supportsDirtyRect true\r\n"
    "if (match(\"${cardVendor}\", \"NVIDIA\"))\r\n"
    "   boolProp createNVidiaWorkaroundTexture true\r\n"
    "   setb supportsDirtyRect false\r\n"
    "endif\r\n"
    "# option Commented out\r\n"
    "option DirtyRect\r\n"
    "   setting $High\r\n"
    "      intProp dynamicRenderStrategy 0\r\n"
    "   setting $Medium\r\n"
    "      intProp dynamicRenderStrategy 2\r\n"
    "end\r\n"
    "option ScreenModeResolution\r\n"
    "   setting $High\r\n"
    "      uintProp maxResWidth      1600\r\n"
    "      uintProp maxResHeight     1200\r\n"
    "      uintProp defaultResWidth  1024\r\n"
    "      uintProp defaultResHeight 768\r\n"
    "end\r\n"
    "uintProp maxResWidth 999\r\n"
    "if ($supportsDirtyRect)\r\n"
    "   setOption DirtyRect $Medium\r\n"
    "endif\r\n";

void TestGraphicsRulesOverride(const fs::path& game_root, const fs::path& override_root) {
    const fs::path original = game_root / "SP9" / "TSData" / "Res" / "Config" / "Graphics Rules.sgr";
    fs::create_directories(original.parent_path());
    { std::ofstream out(original, std::ios::binary); out << kRulesFixture; }
    macky::SetHostPrimaryDisplaySize(1552, 1008);
    unsetenv("MACKY_RAW_GRAPHICS_RULES");
    macky::Win32Vfs::Instance().ClearCache();

    const std::string served = macky::Win32Vfs::Instance().ResolvePath("C:\\SP9\\tsdata\\res\\config\\GRAPHICS RULES.SGR");
    assert(served.rfind(override_root.string(), 0) == 0);
    assert(fs::path(served).filename() == "Graphics Rules.sgr");
    std::string g = ReadAll(served);
    // CRLF in, CRLF out (EA's files are CRLF); the checks below work on the LF form.
    assert(Has(g, "\r\n") && g.find('\n') == g.find("\r\n") + 1);
    const std::string raw_g = g;
    g.erase(std::remove(g.begin(), g.end(), '\r'), g.end());
    // Dirty rects: the Mac block (before the first option) sets supportsDirtyRect back to true
    // after the NVIDIA branch, so the script picks DirtyRect $Medium = dynamicRenderStrategy 2.
    const size_t nv_off = g.find("setb supportsDirtyRect false");
    const size_t mac_on = g.find("setb supportsDirtyRect                   true");
    const size_t first_option = g.find("\noption DirtyRect");
    assert(nv_off != std::string::npos && mac_on != std::string::npos && first_option != std::string::npos);
    assert(nv_off < mac_on && mac_on < first_option);
    assert(Has(g, "intProp dynamicRenderStrategy 2"));
    assert(Has(g, "boolProp createNVidiaWorkaroundTexture   false"));
    assert(Has(g, "boolProp useShaders                      true"));
    assert(Has(g, "# option Commented out\n")); // comments do not count as the first option
    // Resolution: 2048 cap and the Mac primary display as the default, only inside the option.
    assert(Has(g, "uintProp maxResWidth 2048"));
    assert(Has(g, "uintProp maxResHeight 2048"));
    assert(Has(g, "uintProp defaultResWidth 1552"));
    assert(Has(g, "uintProp defaultResHeight 1008"));
    assert(!Has(g, "maxResWidth      1600\n"));
    assert(Has(g, "\nuintProp maxResWidth 999\n"));
    // Texture memory: never 0 / 32 MB, capped at 2048 MB, right after the card table include.
    assert(Has(g, "include \"Video Cards.sgr\"\n\n# MackyGames: textureMemory"));
    assert(Has(g, "seti textureMemory 2047"));
    assert(Has(g, "if ($textureMemory > 2048)"));
    // The user's file is untouched and the cache returns the same override.
    assert(ReadAll(original) == kRulesFixture);
    assert(macky::Win32Vfs::Instance().ResolvePath("SP9/TSData/Res/Config/Graphics Rules.sgr") == served);
    // Reading it through CreateFileA gives the generated text.
    macky::HANDLE h = macky::CreateFileA("C:\\SP9\\TSData\\Res\\Config\\Graphics Rules.sgr", macky::GENERIC_READ,
                                         macky::FILE_SHARE_READ, nullptr, macky::OPEN_EXISTING,
                                         macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(h != macky::INVALID_HANDLE_VALUE);
    assert(macky::GetFileSize(h, nullptr) == raw_g.size());
    assert(macky::CloseHandle(h) == macky::WIN32_TRUE);

    // MACKY_RAW_GRAPHICS_RULES=1 serves EA's file as is.
    setenv("MACKY_RAW_GRAPHICS_RULES", "1", 1);
    macky::Win32Vfs::Instance().ClearCache();
    assert(fs::equivalent(macky::Win32Vfs::Instance().ResolvePath("SP9\\TSData\\Res\\Config\\Graphics Rules.sgr"), original));
    unsetenv("MACKY_RAW_GRAPHICS_RULES");
    macky::Win32Vfs::Instance().ClearCache();

    // Displays larger than the cap keep their aspect: 2560x1600 -> 2048x1280.
    std::string big;
    assert(macky::BuildMacGraphicsRules(kRulesFixture, 2560, 1600, big));
    assert(Has(big, "uintProp defaultResWidth 2048") && Has(big, "uintProp defaultResHeight 1280"));
    // Anything that is not a rules script is left alone.
    std::string untouched = "keep";
    assert(!macky::BuildMacGraphicsRules("setb useShaders true\n", 1552, 1008, untouched));
    assert(untouched == "keep");
}

// UC layout (checked on the user's EA install): Install Dir "C:\Double Deluxe\Base\" holds
// TSData\Res\UserData\Neighborhoods\N001..N003 and SC4Terrains; the game copies them into
// Documents\EA Games\The Sims 2 with CreateDirectoryA + CopyFileA.
void TestShippedUserDataCopy(const fs::path& game_root, const fs::path& docs_root) {
    const fs::path shipped = game_root / "Double Deluxe" / "Base" / "TSData" / "Res" / "UserData";
    fs::create_directories(shipped / "Neighborhoods" / "N001");
    fs::create_directories(shipped / "SC4Terrains");
    { std::ofstream out(shipped / "Neighborhoods" / "N001" / "N001_Neighborhood.package", std::ios::binary); out << "DBPF-n001"; }
    { std::ofstream out(shipped / "SC4Terrains" / "Pleasantview.sc4", std::ios::binary); out << "SC4"; }

    const std::string src_dir = "C:\\Double Deluxe\\Base\\TSData\\Res\\UserData\\";
    const std::string dst_dir = "C:\\Users\\macky\\Documents\\EA Games\\The Sims 2\\";
    assert(fs::equivalent(macky::Win32Vfs::Instance().ResolvePath(src_dir + "neighborhoods\\n001"),
                          shipped / "Neighborhoods" / "N001"));

    // One level at a time, like Win32: a missing parent fails, an existing folder reports 183.
    assert(macky::CreateDirectoryA((dst_dir + "Neighborhoods\\N001").c_str(), nullptr) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_PATH_NOT_FOUND);
    assert(macky::CreateDirectoryA((dst_dir + "Neighborhoods").c_str(), nullptr) == macky::WIN32_TRUE);
    assert(macky::CreateDirectoryA((dst_dir + "Neighborhoods\\N001\\").c_str(), nullptr) == macky::WIN32_TRUE);
    assert(macky::CreateDirectoryA((dst_dir + "Neighborhoods\\N001").c_str(), nullptr) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_ALREADY_EXISTS);
    assert(macky::CreateDirectoryA((dst_dir + "SC4Terrains").c_str(), nullptr) == macky::WIN32_TRUE);
    const fs::path user = docs_root / "EA Games" / "The Sims 2";
    assert(fs::is_directory(user / "Neighborhoods" / "N001") && fs::is_directory(user / "SC4Terrains"));

    const std::string pkg_src = src_dir + "Neighborhoods\\N001\\N001_Neighborhood.package";
    const std::string pkg_dst = dst_dir + "Neighborhoods\\N001\\N001_Neighborhood.package";
    assert(macky::CopyFileA(pkg_src.c_str(), pkg_dst.c_str(), macky::WIN32_TRUE) == macky::WIN32_TRUE);
    assert(ReadAll(user / "Neighborhoods" / "N001" / "N001_Neighborhood.package") == "DBPF-n001");
    assert(!fs::exists(user / "Neighborhoods" / "N001" / "N001_Neighborhood.package.tmp"));
    assert(macky::CopyFileA((src_dir + "sc4terrains\\pleasantview.sc4").c_str(),
                            (dst_dir + "SC4Terrains\\Pleasantview.sc4").c_str(), macky::WIN32_FALSE) == macky::WIN32_TRUE);
    assert(ReadAll(user / "SC4Terrains" / "Pleasantview.sc4") == "SC4");

    // bFailIfExists, overwrite, missing source and missing target folder.
    assert(macky::CopyFileA(pkg_src.c_str(), pkg_dst.c_str(), macky::WIN32_TRUE) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_FILE_EXISTS);
    { std::ofstream out(shipped / "Neighborhoods" / "N001" / "N001_Neighborhood.package", std::ios::binary); out << "v2"; }
    assert(macky::CopyFileA(pkg_src.c_str(), pkg_dst.c_str(), macky::WIN32_FALSE) == macky::WIN32_TRUE);
    assert(ReadAll(user / "Neighborhoods" / "N001" / "N001_Neighborhood.package") == "v2");
    assert(macky::CopyFileA((src_dir + "Neighborhoods\\N009\\x.package").c_str(), pkg_dst.c_str(), macky::WIN32_FALSE) ==
           macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_FILE_NOT_FOUND);
    assert(macky::CopyFileA(pkg_src.c_str(), (dst_dir + "Neighborhoods\\N002\\N002_Neighborhood.package").c_str(),
                            macky::WIN32_FALSE) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_PATH_NOT_FOUND);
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
    const fs::path override_root = temp_base / "overrides";
    macky::Win32Vfs::Instance().SetOverrideRoot(override_root.string());

    TestCaseInsensitiveResolutionAndRead(game_root);
    TestDocumentsRoutingAndWrite(docs_root);
    TestMissingFileAndAttributes(game_root);
    TestGraphicsRulesOverride(game_root, override_root);
    TestShippedUserDataCopy(game_root, docs_root);

    fs::remove_all(temp_base);
    std::cout << "[test_win32_vfs] All tests passed.\n";
    return 0;
}
