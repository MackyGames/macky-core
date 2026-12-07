#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"

#include <algorithm>
#include <unistd.h>
#include <cassert>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#ifdef __APPLE__
#include <sys/xattr.h>
#endif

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
    "setb useSoftwareRasterizer false\r\n"
    "if (match(\"${cardVendor}\", \"ATI\"))\r\n"
    "   if (match(\"${cardName}\", \"*Rage*\"))\r\n"
    "      setb useSoftwareRasterizer true\r\n"
    "   endif\r\n"
    "else\r\n"
    "   # unsupported/unknown vendor\r\n"
    "   setb useSoftwareRasterizer true\r\n"
    "\r\n"
    "endif\r\n"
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
    // Unknown vendor (Apple, 0x106B): the last branch no longer forces software; the known-vendor
    // branch (ATI Rage) is untouched; the log names the vendor; Aspyr's antialiasingSupport 2.
    assert(Has(g, "   # unsupported/unknown vendor\n   setb useSoftwareRasterizer false   # MackyGames (Aspyr/Legacy: unknown vendor = hardware)\n"));
    assert(Has(g, "\"*Rage*\"))\n      setb useSoftwareRasterizer true\n   endif"));
    assert(Has(g, "if (not $isCardFound)\n   set cardVendor Apple\nendif\n"));
    assert(Has(g, "uintProp antialiasingSupport             2\n"));
    assert(g.find("include \"Video Cards.sgr\"") < g.find("set cardVendor Apple"));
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

    // Include present but the unknown-vendor branch missing (EA changed the text): refuse, so the
    // game does not fall to software without a warning.
    const std::string no_branch =
        "include \"Video Cards.sgr\"\nsetb useSoftwareRasterizer false\nif (match(\"${cardVendor}\", \"ATI\"))\n"
        "   setb useSoftwareRasterizer true\nendif\nsetb supportsDirtyRect true\noption DirtyRect\nend\n"
        "option ScreenModeResolution\n   uintProp maxResWidth 1600\nend\n";
    std::string refused = "keep";
    assert(!macky::BuildMacGraphicsRules(no_branch, 1552, 1008, refused));
    assert(refused == "keep");
    // The comment alone is not enough (the software line must follow it), and the match tolerates
    // tabs, extra spaces and a blank line between the two.
    const std::string loose =
        "include \"Video Cards.sgr\"\nelse\n\t#   unsupported/unknown vendor\n\n\t setb   useSoftwareRasterizer\ttrue \nendif\n"
        "setb supportsDirtyRect true\noption DirtyRect\nend\noption ScreenModeResolution\n   uintProp maxResWidth 1600\nend\n";
    std::string loose_out;
    assert(macky::BuildMacGraphicsRules(loose, 1552, 1008, loose_out));
    assert(Has(loose_out, "\t setb useSoftwareRasterizer false   # MackyGames") || Has(loose_out, "\tsetb useSoftwareRasterizer false   # MackyGames"));
    assert(!Has(loose_out, "useSoftwareRasterizer\ttrue"));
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

    // Copy-on-write (clonefile on APFS) or byte copy, the copy is independent: writing into the
    // copy in place never reaches the shipped template, and vice versa.
    {
        const fs::path tpl = shipped / "Neighborhoods" / "N001" / "N001_Neighborhood.package";
        const fs::path cpy = user / "Neighborhoods" / "N001" / "N001_Neighborhood.package";
        { std::ofstream out(tpl, std::ios::binary); out << std::string(64 * 1024, 'T'); }
        // A stale .tmp from an interrupted copy must not block the clone.
        { std::ofstream out(cpy.string() + ".tmp", std::ios::binary); out << "stale"; }
        assert(macky::CopyFileA(pkg_src.c_str(), pkg_dst.c_str(), macky::WIN32_FALSE) == macky::WIN32_TRUE);
        assert(!fs::exists(cpy.string() + ".tmp"));
        {
            std::fstream io(cpy, std::ios::binary | std::ios::in | std::ios::out);
            io.seekp(1000);
            io << "SAVED";
        }
        std::string expect_copy(64 * 1024, 'T');
        expect_copy.replace(1000, 5, "SAVED");
        assert(ReadAll(cpy) == expect_copy);
        assert(ReadAll(tpl) == std::string(64 * 1024, 'T'));
        {
            std::fstream io(tpl, std::ios::binary | std::ios::in | std::ios::out);
            io.seekp(0);
            io << "EDIT";
        }
        assert(ReadAll(cpy) == expect_copy);

        // A read-only template (disc copy, bundle) still yields a copy the game can save into.
        fs::permissions(tpl, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                        fs::perm_options::remove);
        assert(macky::CopyFileA(pkg_src.c_str(), pkg_dst.c_str(), macky::WIN32_FALSE) == macky::WIN32_TRUE);
        assert((fs::status(cpy).permissions() & fs::perms::owner_write) != fs::perms::none);
        fs::permissions(tpl, fs::perms::owner_write, fs::perm_options::add);
        { std::ofstream out(tpl, std::ios::binary); out << "v2"; }
        assert(macky::CopyFileA(pkg_src.c_str(), pkg_dst.c_str(), macky::WIN32_FALSE) == macky::WIN32_TRUE);
        assert(ReadAll(cpy) == "v2");
    }
    assert(macky::CopyFileA((src_dir + "Neighborhoods\\N009\\x.package").c_str(), pkg_dst.c_str(), macky::WIN32_FALSE) ==
           macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_FILE_NOT_FOUND);
    assert(macky::CopyFileA(pkg_src.c_str(), (dst_dir + "Neighborhoods\\N002\\N002_Neighborhood.package").c_str(),
                            macky::WIN32_FALSE) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_PATH_NOT_FOUND);
}

// Save flow of The Sims 2: TempDBSegmentPackedFile_*.tmp is renamed over the package or deleted.
void TestDeleteMoveRemove(const fs::path& docs_root) {
    const fs::path dir = docs_root / "EA Games" / "The Sims 2" / "Neighborhoods" / "N001";
    fs::create_directories(dir);
    const std::string win_dir = "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\Neighborhoods\\N001\\";
    auto write = [](const fs::path& p, const char* text) { std::ofstream out(p, std::ios::binary); out << text; };

    // DeleteFileA: case-insensitive, missing file, directory.
    write(dir / "TempDBSegmentPackedFile_1.tmp", "tmp");
    assert(macky::DeleteFileA((win_dir + "tempdbsegmentpackedfile_1.TMP").c_str()) == macky::WIN32_TRUE);
    assert(!fs::exists(dir / "TempDBSegmentPackedFile_1.tmp"));
    assert(macky::DeleteFileA((win_dir + "TempDBSegmentPackedFile_1.tmp").c_str()) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_FILE_NOT_FOUND);
    assert(macky::DeleteFileA((win_dir + "NoSuchDir\\x.tmp").c_str()) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_PATH_NOT_FOUND);
    assert(macky::DeleteFileA(win_dir.c_str()) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_ACCESS_DENIED);
    assert(fs::is_directory(dir));

    // MoveFileExA without MOVEFILE_REPLACE_EXISTING: existing target is untouched.
    write(dir / "N001_Neighborhood.package", "old");
    write(dir / "TempDBSegmentPackedFile_2.tmp", "new");
    const std::string tmp = win_dir + "TempDBSegmentPackedFile_2.tmp";
    const std::string pkg = win_dir + "n001_neighborhood.package";
    assert(macky::MoveFileExA(tmp.c_str(), pkg.c_str(), 0) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_ALREADY_EXISTS);
    assert(ReadAll(dir / "N001_Neighborhood.package") == "old");
    assert(ReadAll(dir / "TempDBSegmentPackedFile_2.tmp") == "new");
    assert(macky::MoveFileA(tmp.c_str(), pkg.c_str()) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_ALREADY_EXISTS);

    // With MOVEFILE_REPLACE_EXISTING: replaced in place, source gone.
    assert(macky::MoveFileExA(tmp.c_str(), pkg.c_str(), macky::MOVEFILE_REPLACE_EXISTING | macky::MOVEFILE_WRITE_THROUGH) ==
           macky::WIN32_TRUE);
    assert(ReadAll(dir / "N001_Neighborhood.package") == "new");
    assert(!fs::exists(dir / "TempDBSegmentPackedFile_2.tmp"));

    // Plain rename to a new name, missing source, missing target folder, target is a folder.
    assert(macky::MoveFileExA(pkg.c_str(), (win_dir + "Backup.package").c_str(), 0) == macky::WIN32_TRUE);
    assert(ReadAll(dir / "Backup.package") == "new");
    assert(!fs::exists(dir / "N001_Neighborhood.package"));
    assert(macky::MoveFileExA(pkg.c_str(), (win_dir + "x.package").c_str(), 0) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_FILE_NOT_FOUND);
    assert(macky::MoveFileExA((win_dir + "Backup.package").c_str(), (win_dir + "Nope\\x.package").c_str(),
                              macky::MOVEFILE_REPLACE_EXISTING) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_PATH_NOT_FOUND);
    fs::create_directories(dir / "Thumbnails");
    assert(macky::MoveFileExA((win_dir + "Backup.package").c_str(), (win_dir + "Thumbnails").c_str(),
                              macky::MOVEFILE_REPLACE_EXISTING) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_ACCESS_DENIED);
    assert(ReadAll(dir / "Backup.package") == "new");

    // RemoveDirectoryA: non-empty, file, empty, missing.
    write(dir / "Thumbnails" / "a.png", "png");
    assert(macky::RemoveDirectoryA((win_dir + "thumbnails").c_str()) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_DIR_NOT_EMPTY);
    assert(fs::exists(dir / "Thumbnails" / "a.png"));
    assert(macky::RemoveDirectoryA((win_dir + "Backup.package").c_str()) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_DIRECTORY);
    assert(macky::DeleteFileA((win_dir + "Thumbnails\\a.png").c_str()) == macky::WIN32_TRUE);
    assert(macky::RemoveDirectoryA((win_dir + "Thumbnails\\").c_str()) == macky::WIN32_TRUE);
    assert(!fs::exists(dir / "Thumbnails"));
    assert(macky::RemoveDirectoryA((win_dir + "Thumbnails").c_str()) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_FILE_NOT_FOUND);
}

// SetEndOfFile cuts at the pointer even with writes still in the stdio buffer.
void TestSetEndOfFile(const fs::path& docs_root) {
    const char* path = "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\trunc.bin";
    macky::HANDLE h = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr,
                                         macky::CREATE_ALWAYS, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(h != macky::INVALID_HANDLE_VALUE);
    macky::DWORD n = 0;
    assert(macky::WriteFile(h, "0123456789", 10, &n, nullptr) == macky::WIN32_TRUE && n == 10);
    assert(macky::SetFilePointer(h, 4, nullptr, macky::FILE_BEGIN) == 4);
    assert(macky::WriteFile(h, "AB", 2, &n, nullptr) == macky::WIN32_TRUE); // buffered, pointer at 6
    assert(macky::SetEndOfFile(h) == macky::WIN32_TRUE);
    assert(macky::GetFileSize(h, nullptr) == 6);
    assert(macky::SetFilePointer(h, 8, nullptr, macky::FILE_BEGIN) == 8); // grow: zero-filled
    assert(macky::SetEndOfFile(h) == macky::WIN32_TRUE);
    assert(macky::GetFileSize(h, nullptr) == 8);
    assert(macky::CloseHandle(h) == macky::WIN32_TRUE);
    assert(ReadAll(docs_root / "EA Games" / "The Sims 2" / "trunc.bin") == std::string("0123AB\0\0", 8));

    h = macky::CreateFileA(path, macky::GENERIC_READ, 0, nullptr, macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(h != macky::INVALID_HANDLE_VALUE);
    assert(macky::SetEndOfFile(h) == macky::WIN32_FALSE);
    assert(macky::GetLastError() == macky::ERROR_ACCESS_DENIED);
    assert(macky::CloseHandle(h) == macky::WIN32_TRUE);
}


// Read-only handles read from a lazy mapping with their own position. Windows semantics must hold
// when the file changes under them (grows, is cut) and they must not disturb read/write handles.
void TestReadOnlyHandlesAndOverlapped(const fs::path& docs_root) {
    const char* path = "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\ro.bin";
    const fs::path host = docs_root / "EA Games" / "The Sims 2" / "ro.bin";
    {
        std::ofstream out(host, std::ios::binary);
        out << "0123456789";
    }
    macky::HANDLE r = macky::CreateFileA(path, macky::GENERIC_READ, macky::FILE_SHARE_READ, nullptr,
                                         macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(r != macky::INVALID_HANDLE_VALUE);
    assert(!macky::IsOverlappedHandle(r));
    char buf[32]{};
    macky::DWORD n = 0;
    // Small reads alternated with seeks.
    assert(macky::ReadFile(r, buf, 3, &n, nullptr) == macky::WIN32_TRUE && n == 3 && std::string(buf, 3) == "012");
    assert(macky::SetFilePointer(r, 7, nullptr, macky::FILE_BEGIN) == 7);
    assert(macky::ReadFile(r, buf, 2, &n, nullptr) == macky::WIN32_TRUE && n == 2 && std::string(buf, 2) == "78");
    assert(macky::SetFilePointer(r, -4, nullptr, macky::FILE_END) == 6);
    assert(macky::SetFilePointer(r, 1, nullptr, macky::FILE_CURRENT) == 7);
    assert(macky::ReadFile(r, buf, 0, &n, nullptr) == macky::WIN32_TRUE && n == 0);
    // Past the end: short read, then 0 bytes and TRUE (EOF), with the position kept.
    assert(macky::ReadFile(r, buf, 50, &n, nullptr) == macky::WIN32_TRUE && n == 3 && std::string(buf, 3) == "789");
    assert(macky::ReadFile(r, buf, 5, &n, nullptr) == macky::WIN32_TRUE && n == 0);
    assert(macky::SetFilePointer(r, 100, nullptr, macky::FILE_BEGIN) == 100);
    assert(macky::ReadFile(r, buf, 5, &n, nullptr) == macky::WIN32_TRUE && n == 0);
    assert(macky::SetFilePointer(r, 0, nullptr, macky::FILE_CURRENT) == 100);
    assert(macky::SetFilePointer(r, -20, nullptr, macky::FILE_CURRENT) == 80);
    assert(macky::SetFilePointer(r, -200, nullptr, macky::FILE_CURRENT) == macky::INVALID_SET_FILE_POINTER);
    assert(macky::GetLastError() == 131);

    // Another handle makes the file grow: the reader sees up to the real size.
    macky::HANDLE w = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr,
                                         macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(w != macky::INVALID_HANDLE_VALUE);
    assert(macky::SetFilePointer(w, 0, nullptr, macky::FILE_END) == 10);
    assert(macky::WriteFile(w, "ABCDE", 5, &n, nullptr) == macky::WIN32_TRUE && n == 5);
    assert(macky::SetFilePointer(r, 8, nullptr, macky::FILE_BEGIN) == 8);
    assert(macky::ReadFile(r, buf, 20, &n, nullptr) == macky::WIN32_TRUE && n == 7 && std::string(buf, 7) == "89ABCDE");
    assert(macky::GetFileSize(r, nullptr) == 15);
    // Read/write handle: reads and writes keep their own position, independent of the reader.
    assert(macky::SetFilePointer(w, 2, nullptr, macky::FILE_BEGIN) == 2);
    assert(macky::ReadFile(w, buf, 2, &n, nullptr) == macky::WIN32_TRUE && n == 2 && std::string(buf, 2) == "23");
    assert(macky::WriteFile(w, "xy", 2, &n, nullptr) == macky::WIN32_TRUE); // lands at 4
    assert(macky::SetFilePointer(w, 0, nullptr, macky::FILE_CURRENT) == 6);
    assert(macky::SetFilePointer(r, 3, nullptr, macky::FILE_BEGIN) == 3);
    assert(macky::ReadFile(r, buf, 4, &n, nullptr) == macky::WIN32_TRUE && n == 4);
    assert(macky::CloseHandle(w) == macky::WIN32_TRUE);
    // The file is cut by a writer: the reader reads up to the new end, never past it.
    w = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr, macky::OPEN_EXISTING,
                           macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(macky::SetFilePointer(w, 4, nullptr, macky::FILE_BEGIN) == 4);
    assert(macky::SetEndOfFile(w) == macky::WIN32_TRUE);
    assert(macky::CloseHandle(w) == macky::WIN32_TRUE);
    assert(macky::SetFilePointer(r, 2, nullptr, macky::FILE_BEGIN) == 2);
    assert(macky::ReadFile(r, buf, 10, &n, nullptr) == macky::WIN32_TRUE && n == 2);
    assert(macky::ReadFile(r, buf, 10, &n, nullptr) == macky::WIN32_TRUE && n == 0);
    // And truncated to nothing by re-creating it, then rewritten bigger.
    w = macky::CreateFileA(path, macky::GENERIC_WRITE, 0, nullptr, macky::CREATE_ALWAYS, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(macky::WriteFile(w, "ZZZZZZZZZZZZ", 12, &n, nullptr) == macky::WIN32_TRUE);
    assert(macky::CloseHandle(w) == macky::WIN32_TRUE);
    assert(macky::SetFilePointer(r, 8, nullptr, macky::FILE_BEGIN) == 8);
    assert(macky::ReadFile(r, buf, 10, &n, nullptr) == macky::WIN32_TRUE && n == 4 && std::string(buf, 4) == "ZZZZ");
    assert(macky::CloseHandle(r) == macky::WIN32_TRUE);

    // Empty file, then it grows.
    const char* epath = "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\ro_empty.bin";
    w = macky::CreateFileA(epath, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr, macky::CREATE_ALWAYS,
                           macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    r = macky::CreateFileA(epath, macky::GENERIC_READ, 0, nullptr, macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(r != macky::INVALID_HANDLE_VALUE);
    assert(macky::ReadFile(r, buf, 4, &n, nullptr) == macky::WIN32_TRUE && n == 0);
    assert(macky::WriteFile(w, "hola", 4, &n, nullptr) == macky::WIN32_TRUE);
    assert(macky::ReadFile(r, buf, 4, &n, nullptr) == macky::WIN32_TRUE && n == 4 && std::string(buf, 4) == "hola");
    assert(macky::CloseHandle(r) == macky::WIN32_TRUE);
    assert(macky::CloseHandle(w) == macky::WIN32_TRUE);

    // OVERLAPPED flag is remembered; ReadFileAt reads at the offset and leaves the position alone.
    std::string big(5000, 'q');
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>('a' + i % 26);
    { std::ofstream out(host, std::ios::binary | std::ios::trunc); out << big; }
    macky::HANDLE o = macky::CreateFileA(path, macky::GENERIC_READ, 0, nullptr, macky::OPEN_EXISTING,
                                         macky::FILE_ATTRIBUTE_NORMAL | 0x40000000u, nullptr);
    assert(o != macky::INVALID_HANDLE_VALUE && macky::IsOverlappedHandle(o));
    assert(macky::SetFilePointer(o, 10, nullptr, macky::FILE_BEGIN) == 10);
    assert(macky::ReadFileAt(o, buf, 5, &n, 4096) == macky::WIN32_TRUE && n == 5 && std::string(buf, 5) == big.substr(4096, 5));
    assert(macky::SetFilePointer(o, 0, nullptr, macky::FILE_CURRENT) == 10);
    assert(macky::ReadFileAt(o, buf, 30, &n, 4990) == macky::WIN32_TRUE && n == 10);
    assert(macky::ReadFileAt(o, buf, 30, &n, 5000) == macky::WIN32_TRUE && n == 0);
    assert(macky::CloseHandle(o) == macky::WIN32_TRUE);
    // On a read/write overlapped handle the offset read also leaves the position and write path alone.
    macky::HANDLE ow = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr, macky::OPEN_EXISTING,
                                          0x40000000u, nullptr);
    assert(macky::IsOverlappedHandle(ow));
    assert(macky::WriteFile(ow, "WXYZ", 4, &n, nullptr) == macky::WIN32_TRUE);
    assert(macky::ReadFileAt(ow, buf, 3, &n, 26) == macky::WIN32_TRUE && n == 3 && std::string(buf, 3) == big.substr(26, 3));
    assert(macky::SetFilePointer(ow, 0, nullptr, macky::FILE_CURRENT) == 4);
    assert(macky::WriteFile(ow, "!!", 2, &n, nullptr) == macky::WIN32_TRUE);
    assert(macky::CloseHandle(ow) == macky::WIN32_TRUE);
    assert(ReadAll(host).substr(0, 8) == "WXYZ!!gh");
}


// The position and size the shim keeps (to skip fseek/fflush/ftruncate in the save loop) must stay
// right across reads, writes, seeks and truncations, including read<->write switches on one handle.
void TestPositionTrackingAndRedundantCalls(const fs::path& docs_root) {
    const char* path = "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\track.bin";
    macky::HANDLE h = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr,
                                         macky::CREATE_ALWAYS, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(h != macky::INVALID_HANDLE_VALUE);
    macky::DWORD n = 0;
    assert(macky::SetFilePointer(h, 0, nullptr, macky::FILE_CURRENT) == 0);
    assert(macky::WriteFile(h, "abcdefghij", 10, &n, nullptr) == macky::WIN32_TRUE);
    assert(macky::SetFilePointer(h, 0, nullptr, macky::FILE_CURRENT) == 10);
    assert(macky::SetEndOfFile(h) == macky::WIN32_TRUE); // already ends here: nothing to cut
    assert(macky::GetFileSize(h, nullptr) == 10);
    // Read then write on the same handle without an explicit seek in between.
    assert(macky::SetFilePointer(h, 2, nullptr, macky::FILE_BEGIN) == 2);
    char buf[8]{};
    assert(macky::ReadFile(h, buf, 3, &n, nullptr) == macky::WIN32_TRUE && n == 3 && std::string(buf, 3) == "cde");
    assert(macky::WriteFile(h, "XY", 2, &n, nullptr) == macky::WIN32_TRUE); // lands at 5
    assert(macky::SetFilePointer(h, 0, nullptr, macky::FILE_CURRENT) == 7);
    assert(macky::ReadFile(h, buf, 3, &n, nullptr) == macky::WIN32_TRUE && n == 3 && std::string(buf, 3) == "hij");
    // FILE_END and a negative target.
    assert(macky::SetFilePointer(h, -2, nullptr, macky::FILE_END) == 8);
    assert(macky::SetFilePointer(h, -20, nullptr, macky::FILE_CURRENT) == macky::INVALID_SET_FILE_POINTER);
    assert(macky::GetLastError() == 131); // ERROR_NEGATIVE_SEEK, position unchanged
    assert(macky::SetFilePointer(h, 0, nullptr, macky::FILE_CURRENT) == 8);
    // Cut in the middle, then at the end again (no-op), then grow.
    assert(macky::SetFilePointer(h, 4, nullptr, macky::FILE_BEGIN) == 4);
    assert(macky::SetEndOfFile(h) == macky::WIN32_TRUE);
    assert(macky::GetFileSize(h, nullptr) == 4);
    assert(macky::SetEndOfFile(h) == macky::WIN32_TRUE);
    assert(macky::SetFilePointer(h, 6, nullptr, macky::FILE_BEGIN) == 6);
    assert(macky::SetEndOfFile(h) == macky::WIN32_TRUE);
    assert(macky::GetFileSize(h, nullptr) == 6);
    assert(macky::CloseHandle(h) == macky::WIN32_TRUE);
    assert(ReadAll(docs_root / "EA Games" / "The Sims 2" / "track.bin") == std::string("abcd\0\0", 6));
}

// Reference model of a file: what Windows does for the calls of the save loop.
struct ModelFile {
    std::string data;
    int64_t pos = 0;
    void Write(const std::string& s) {
        if (static_cast<int64_t>(data.size()) < pos) data.resize(static_cast<size_t>(pos), '\0');
        if (static_cast<int64_t>(data.size()) < pos + static_cast<int64_t>(s.size())) data.resize(static_cast<size_t>(pos) + s.size());
        data.replace(static_cast<size_t>(pos), s.size(), s);
        pos += static_cast<int64_t>(s.size());
    }
    std::string Read(size_t n) {
        std::string out;
        if (pos < static_cast<int64_t>(data.size())) out = data.substr(static_cast<size_t>(pos), n);
        pos += static_cast<int64_t>(out.size());
        return out;
    }
    void SetEnd() { data.resize(static_cast<size_t>(pos), '\0'); }
};

// Differential: the game's save sequence (open, SetLength(0), 1 KB in chunks, SetLength(n),
// close) and a seeded random mix of every call, against the model. The file on disk must match
// byte for byte.
void TestSaveSequenceDifferential(const fs::path& docs_root) {
    const char* path = "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\diff.bin";
    const fs::path host = docs_root / "EA Games" / "The Sims 2" / "diff.bin";
    uint32_t seed = 0x1234ABCDu;
    auto rnd = [&](uint32_t m) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % m; };

    // 1) The game's sequence (cGZFile::SetLength + chunked writes), several files in a row.
    for (int round = 0; round < 3; ++round) {
        macky::HANDLE h = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr,
                                             macky::CREATE_ALWAYS, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
        assert(h != macky::INVALID_HANDLE_VALUE);
        ModelFile m;
        macky::DWORD n = 0;
        auto set_length = [&](int64_t len) {
            assert(macky::SetFilePointer(h, static_cast<macky::LONG>(len), nullptr, macky::FILE_BEGIN) == len);
            assert(macky::SetEndOfFile(h) == macky::WIN32_TRUE);
            assert(macky::SetFilePointer(h, 0, nullptr, macky::FILE_CURRENT) == len);
            m.pos = len; m.SetEnd();
        };
        set_length(0);
        std::string payload;
        for (int i = 0; i < 1024; ++i) payload.push_back(static_cast<char>('a' + (i * 7 + round) % 26));
        for (size_t off = 0; off < payload.size(); off += 256) {
            const std::string chunk = payload.substr(off, 256);
            assert(macky::WriteFile(h, chunk.data(), 256, &n, nullptr) == macky::WIN32_TRUE && n == 256);
            m.Write(chunk);
        }
        set_length(round == 0 ? 1024 : (round == 1 ? 700 : 1500)); // same size, shrink, grow
        assert(macky::CloseHandle(h) == macky::WIN32_TRUE);
        assert(ReadAll(host) == m.data);
    }

    // 2) Random mix of write / read / seek (all methods) / SetEndOfFile / GetFileSize.
    macky::HANDLE h = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr,
                                         macky::CREATE_ALWAYS, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(h != macky::INVALID_HANDLE_VALUE);
    ModelFile m;
    macky::DWORD n = 0;
    for (int step = 0; step < 4000; ++step) {
        switch (rnd(7)) {
        case 0: case 1: { // write
            std::string s(1 + rnd(40), static_cast<char>('A' + rnd(26)));
            assert(macky::WriteFile(h, s.data(), static_cast<macky::DWORD>(s.size()), &n, nullptr) == macky::WIN32_TRUE);
            m.Write(s);
            break;
        }
        case 2: { // read
            const size_t want = 1 + rnd(30);
            char b[64]{};
            assert(macky::ReadFile(h, b, static_cast<macky::DWORD>(want), &n, nullptr) == macky::WIN32_TRUE);
            assert(std::string(b, n) == m.Read(want));
            break;
        }
        case 3: { // seek from the start (sometimes past the end)
            const int64_t t = rnd(200);
            assert(macky::SetFilePointer(h, static_cast<macky::LONG>(t), nullptr, macky::FILE_BEGIN) == t);
            m.pos = t;
            break;
        }
        case 4: { // relative seek that stays >= 0 (0 included: the resync)
            const int64_t d = static_cast<int64_t>(rnd(21)) - 10;
            if (m.pos + d < 0) break;
            assert(macky::SetFilePointer(h, static_cast<macky::LONG>(d), nullptr, macky::FILE_CURRENT) == m.pos + d);
            m.pos += d;
            break;
        }
        case 5: { // seek from the end
            const int64_t d = -static_cast<int64_t>(rnd(10));
            if (static_cast<int64_t>(m.data.size()) + d < 0) break;
            assert(macky::SetFilePointer(h, static_cast<macky::LONG>(d), nullptr, macky::FILE_END) ==
                   static_cast<int64_t>(m.data.size()) + d);
            m.pos = static_cast<int64_t>(m.data.size()) + d;
            break;
        }
        default: // SetEndOfFile + GetFileSize
            assert(macky::SetEndOfFile(h) == macky::WIN32_TRUE);
            m.SetEnd();
            assert(macky::GetFileSize(h, nullptr) == m.data.size());
            break;
        }
    }
    assert(macky::CloseHandle(h) == macky::WIN32_TRUE);
    assert(ReadAll(host) == m.data);
}

// CreateFileMapping family at the host layer: contents, read-only vs write access, empty files,
// growing a writable mapping, anonymous mappings and CloseHandle releasing the object.
void TestFileMappingHost(const fs::path& docs_root) {
    const char* path = "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\map.bin";
    const fs::path host = docs_root / "EA Games" / "The Sims 2" / "map.bin";
    macky::HANDLE f = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr,
                                         macky::CREATE_ALWAYS, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(f != macky::INVALID_HANDLE_VALUE);
    macky::DWORD n = 0;

    // Empty file cannot be mapped whole.
    assert(macky::CreateFileMappingHost(f, macky::PAGE_READWRITE, 0) == nullptr);
    assert(macky::GetLastError() == macky::ERROR_INVALID_PARAMETER);

    assert(macky::WriteFile(f, "0123456789", 10, &n, nullptr) == macky::WIN32_TRUE); // still in the stdio buffer
    macky::HANDLE m = macky::CreateFileMappingHost(f, macky::PAGE_READWRITE, 0);
    assert(m != nullptr);
    macky::FileMappingInfo info;
    assert(macky::QueryFileMapping(m, &info) && info.size == 10 && !info.anonymous && info.protect == macky::PAGE_READWRITE);
    int fd = macky::DupFileMappingFd(m);
    assert(fd >= 0);
    char buf[16]{};
    assert(::pread(fd, buf, 10, 0) == 10 && std::string(buf, 10) == "0123456789"); // flushed at creation
    assert(::pwrite(fd, "AB", 2, 3) == 2);
    ::close(fd);
    assert(macky::CloseHandle(m) == macky::WIN32_TRUE);
    assert(macky::CloseHandle(f) == macky::WIN32_TRUE);
    assert(ReadAll(host) == "012AB56789");

    // Read-only handle: READWRITE mapping denied, READONLY fine, growing refused.
    f = macky::CreateFileA(path, macky::GENERIC_READ, 0, nullptr, macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(f != macky::INVALID_HANDLE_VALUE);
    assert(macky::CreateFileMappingHost(f, macky::PAGE_READWRITE, 0) == nullptr);
    assert(macky::GetLastError() == macky::ERROR_ACCESS_DENIED);
    assert(macky::CreateFileMappingHost(f, macky::PAGE_READONLY, 100) == nullptr);
    assert(macky::GetLastError() == macky::ERROR_INVALID_PARAMETER);
    m = macky::CreateFileMappingHost(f, macky::PAGE_READONLY, 4);
    assert(m != nullptr && macky::QueryFileMapping(m, &info) && info.size == 4);
    assert(macky::CloseHandle(m) == macky::WIN32_TRUE);
    assert(macky::CloseHandle(f) == macky::WIN32_TRUE);

    // A writable mapping larger than the file grows it (zero-filled), as Windows does.
    f = macky::CreateFileA(path, macky::GENERIC_READ | macky::GENERIC_WRITE, 0, nullptr, macky::OPEN_EXISTING,
                           macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    m = macky::CreateFileMappingHost(f, macky::PAGE_READWRITE, 16);
    assert(m != nullptr);
    assert(macky::GetFileSize(f, nullptr) == 16);
    assert(macky::CloseHandle(m) == macky::WIN32_TRUE);
    assert(macky::CloseHandle(f) == macky::WIN32_TRUE);
    assert(ReadAll(host) == std::string("012AB56789\0\0\0\0\0\0", 16));

    // Anonymous mapping: size required, no descriptor.
    assert(macky::CreateFileMappingHost(macky::INVALID_HANDLE_VALUE, macky::PAGE_READWRITE, 0) == nullptr);
    m = macky::CreateFileMappingHost(macky::INVALID_HANDLE_VALUE, macky::PAGE_READWRITE, 4096);
    assert(m != nullptr && macky::QueryFileMapping(m, &info) && info.anonymous && info.size == 4096);
    assert(macky::DupFileMappingFd(m) == -1);
    assert(macky::CloseHandle(m) == macky::WIN32_TRUE);
    // A file handle is not a mapping and vice versa.
    macky::HANDLE g = macky::CreateFileA(path, macky::GENERIC_READ, 0, nullptr, macky::OPEN_EXISTING, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(!macky::QueryFileMapping(g, &info));
    assert(macky::CloseHandle(g) == macky::WIN32_TRUE);
}

// Differential: the per-directory name index must resolve exactly like the plain directory scan
// through creations, renames, deletions, new folders and changes made behind the shim's back.
void TestDirIndexMatchesScan(const fs::path& game_root) {
    auto& vfs = macky::Win32Vfs::Instance();
    const fs::path base = game_root / "idx";
    fs::remove_all(base);
    fs::create_directories(base / "Sub" / "Deeper");
    std::ofstream(base / "ReadMe.TXT") << "a";
    std::ofstream(base / "Sub" / "Data.Bin") << "b";
    std::ofstream(base / "Sub" / "Deeper" / "Leaf.PKG") << "c";
    vfs.ClearCache();

    const std::vector<std::string> names = {
        "readme.txt", "README.TXT", "ReadMe.TXT", "sub\\data.bin", "SUB\\DATA.BIN", "sub\\deeper\\leaf.pkg",
        "SUB\\Deeper\\LEAF.pkg", "new1.tmp", "NEW1.TMP", "renamed.tmp", "RENAMED.TMP", "sub\\made.dat", "SUB\\MADE.DAT",
        "sub2\\x.bin", "sub2", "SUB2\\X.BIN", "ext.bin", "EXT.BIN", "missing\\file.x", "sub\\deeper\\..\\data.bin"};
    auto snapshot = [&](bool use_index) {
        vfs.SetDirIndexEnabled(use_index);
        std::vector<std::string> out;
        for (const auto& n : names) out.push_back(vfs.ResolvePath("C:\\idx\\" + n, true));
        return out;
    };
    auto same = [&](const char* what) {
        const auto with = snapshot(true);
        const auto without = snapshot(false);
        for (size_t i = 0; i < names.size(); ++i) {
            if (with[i] != without[i]) std::cerr << "dir index differs (" << what << ") for " << names[i] << ": " << with[i] << " vs " << without[i] << "\n";
            assert(with[i] == without[i]);
        }
        vfs.SetDirIndexEnabled(true);
    };
    auto ieq = [](std::string x, std::string y) {
        for (auto& c : x) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (auto& c : y) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return x == y;
    };
    auto create = [&](const char* p) {
        macky::HANDLE h = macky::CreateFileA(p, macky::GENERIC_WRITE, 0, nullptr, macky::CREATE_ALWAYS, macky::FILE_ATTRIBUTE_NORMAL, nullptr);
        assert(h != macky::INVALID_HANDLE_VALUE);
        macky::CloseHandle(h);
    };
    same("initial");
    vfs.SetDirIndexEnabled(true);
    create("C:\\idx\\New1.Tmp");                       // created in hot, spelled differently
    same("after create");
    assert(ieq(vfs.ResolvePath("C:\\idx\\NEW1.TMP", true), (base / "New1.Tmp").string()));
    assert(macky::MoveFileExA("C:\\idx\\new1.tmp", "C:\\idx\\Renamed.TMP", macky::MOVEFILE_REPLACE_EXISTING) == macky::WIN32_TRUE);
    same("after rename");
    assert(ieq(vfs.ResolvePath("C:\\idx\\renamed.tmp", true), (base / "Renamed.TMP").string()));
    assert(ieq(vfs.ResolvePath("C:\\idx\\new1.tmp", true), (base / "new1.tmp").string())); // old spelling gone
    assert(macky::CreateDirectoryA("C:\\idx\\SUB2", nullptr) == macky::WIN32_TRUE);
    create("C:\\idx\\sub2\\X.Bin");
    same("after mkdir");
    assert(ieq(vfs.ResolvePath("C:\\idx\\sub2\\x.bin", true), (base / "SUB2" / "X.Bin").string()));
    create("C:\\idx\\SUB\\Made.Dat");
    same("nested create");
    assert(macky::DeleteFileA("C:\\idx\\sub\\made.dat") == macky::WIN32_TRUE);
    same("after delete");
    // Behind the shim's back (another process): created, renamed and removed outside.
    std::ofstream(base / "Ext.Bin") << "e";
    same("external create");
    assert(ieq(vfs.ResolvePath("C:\\idx\\EXT.BIN", true), (base / "Ext.Bin").string()));
    fs::rename(base / "Ext.Bin", base / "EXT.bin");
    same("external rename");
    fs::remove(base / "EXT.bin");
    same("external delete");
    fs::remove_all(base);
    vfs.ClearCache();
}

void TestKeepDownloadedAndGameSaveRoot(const fs::path& temp_base) {
    const fs::path fake_home = temp_base / "home";
    const macky::GameSavePaths paths =
        macky::ConfigureGameSaveRoot("The Sims 2", "EA Games/The Sims 2", fake_home.string());

    assert(paths.docs_root == (fake_home / "Documents/Games").string());
    assert(paths.game_docs_dir == (fake_home / "Documents/Games/The Sims 2").string());
    assert(paths.app_support_dir == (fake_home / "Library/Application Support/MackyGames/The Sims 2").string());
    assert(fs::exists(fs::path(paths.app_support_dir) / "keep-downloaded-applied"));

#ifdef __APPLE__
    char val = 0;
    assert(::getxattr(paths.docs_root.c_str(), "com.apple.fileprovider.pinned#PX", &val, 1, 0, 0) == 1 && val == '1');
    assert(::getxattr(paths.game_docs_dir.c_str(), "com.apple.fileprovider.pinned#PX", &val, 1, 0, 0) == 1 && val == '1');
    // Removing the xattr must NOT be overwritten on subsequent launches (marker respects user choice).
    assert(::removexattr(paths.game_docs_dir.c_str(), "com.apple.fileprovider.pinned#PX", 0) == 0);
    assert(macky::ApplyKeepDownloadedOnce({paths.docs_root, paths.game_docs_dir}, paths.app_support_dir));
    assert(::getxattr(paths.game_docs_dir.c_str(), "com.apple.fileprovider.pinned#PX", &val, 1, 0, 0) == -1);
#endif

    // Saves routed via Documents must land directly inside ~/Documents/Games/The Sims 2/ without "EA Games".
    macky::HANDLE h = macky::CreateFileA(
        "C:\\Users\\Test\\Documents\\EA Games\\The Sims 2\\Neighborhoods\\N001.package",
        macky::GENERIC_READ | macky::GENERIC_WRITE,
        0,
        nullptr,
        macky::CREATE_ALWAYS,
        macky::FILE_ATTRIBUTE_NORMAL,
        nullptr);
    assert(h != macky::INVALID_HANDLE_VALUE);
    macky::DWORD written = 0;
    assert(macky::WriteFile(h, "ok", 2, &written, nullptr) == macky::WIN32_TRUE && written == 2);
    assert(macky::CloseHandle(h) == macky::WIN32_TRUE);
    assert(fs::exists(fs::path(paths.game_docs_dir) / "Neighborhoods" / "N001.package"));
    assert(!fs::exists(fs::path(paths.game_docs_dir) / "EA Games"));
}

} // namespace

int main() {
    const fs::path temp_base = fs::temp_directory_path() / ("macky_vfs_test_" + std::to_string(::getpid()));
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
    TestDeleteMoveRemove(docs_root);
    TestSetEndOfFile(docs_root);
    TestPositionTrackingAndRedundantCalls(docs_root);
    TestReadOnlyHandlesAndOverlapped(docs_root);
    TestSaveSequenceDifferential(docs_root);
    TestFileMappingHost(docs_root);
    TestDirIndexMatchesScan(game_root);
    TestKeepDownloadedAndGameSaveRoot(temp_base);

    fs::remove_all(temp_base);
    std::cout << "[test_win32_vfs] All tests passed.\n";
    return 0;
}
