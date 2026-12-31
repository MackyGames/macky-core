// Tests for macky::steam_bridge::FetchWindowsSteamClientDlls, ParseSteamClientManifest,
// FindWindowsSteamClientDll / FindWindowsSteamClient64Dll, and macky::helper::SteamClientStep.
// Uses a local loopback HTTP server with synthetic minimal PE32/PE32+ DLLs (never touches Valve's CDN).

#include "macky/launcher_helper.hpp"
#include "macky/steam_bridge/steamclient_fetch.hpp"
#include "macky/steam_bridge/steamclient_x86.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace fs = std::filesystem;
namespace sb = macky::steam_bridge;

namespace {

void WriteU16(std::vector<uint8_t>& b, size_t off, uint16_t v) {
    b[off] = static_cast<uint8_t>(v & 0xFF);
    b[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}
void WriteU32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    b[off] = static_cast<uint8_t>(v & 0xFF);
    b[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    b[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    b[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}
void WriteU64(std::vector<uint8_t>& b, size_t off, uint64_t v) {
    WriteU32(b, off, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    WriteU32(b, off + 4, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
}

// Builds a minimal valid PE32 (is64=false) or PE32+ (is64=true) DLL exporting
// CreateInterface and Steam_BGetCallback.
std::vector<uint8_t> BuildMinimalSteamClientDll(bool is64) {
    constexpr uint32_t kSecRva = 0x1000;
    constexpr uint32_t kSecRaw = 0x200;
    constexpr uint32_t kSecSize = 0x400;
    std::vector<uint8_t> b(kSecRaw + kSecSize, 0);

    // DOS header
    b[0] = 'M';
    b[1] = 'Z';
    WriteU32(b, 0x3C, 0x80); // e_lfanew

    // PE signature
    const size_t pe = 0x80;
    b[pe] = 'P';
    b[pe + 1] = 'E';
    // COFF FileHeader
    WriteU16(b, pe + 4, is64 ? 0x8664u : 0x014Cu); // Machine: AMD64 / i386
    WriteU16(b, pe + 6, 1);                        // NumberOfSections
    const uint16_t opt_size = is64 ? 240u : 224u;
    WriteU16(b, pe + 20, opt_size);                // SizeOfOptionalHeader
    WriteU16(b, pe + 22, 0x2002u);                 // Characteristics: DLL | EXECUTABLE_IMAGE

    // Optional header
    const size_t opt = pe + 24;
    WriteU16(b, opt + 0, is64 ? 0x20Bu : 0x10Bu);  // Magic: PE32+ / PE32
    WriteU32(b, opt + 16, kSecRva);                // AddressOfEntryPoint
    if (is64) {
        WriteU64(b, opt + 24, 0x180000000ull);     // ImageBase
    } else {
        WriteU32(b, opt + 28, 0x38000000u);        // ImageBase
    }
    WriteU32(b, opt + 32, 0x1000);                 // SectionAlignment
    WriteU32(b, opt + 36, 0x200);                  // FileAlignment
    WriteU32(b, opt + 56, 0x2000);                 // SizeOfImage
    WriteU32(b, opt + 60, kSecRaw);                // SizeOfHeaders
    const size_t dd_off = is64 ? (opt + 112) : (opt + 96);
    WriteU32(b, dd_off - 4, 16);                   // NumberOfRvaAndSizes
    // DataDirectory[0] = Export Directory
    WriteU32(b, dd_off + 0, kSecRva);
    WriteU32(b, dd_off + 4, 0x200);

    // Section header (.rdata)
    const size_t sh = opt + opt_size;
    std::memcpy(&b[sh], ".rdata", 6);
    WriteU32(b, sh + 8, kSecSize);                 // VirtualSize
    WriteU32(b, sh + 12, kSecRva);                 // VirtualAddress
    WriteU32(b, sh + 16, kSecSize);                // SizeOfRawData
    WriteU32(b, sh + 20, kSecRaw);                 // PointerToRawData
    WriteU32(b, sh + 36, 0x40000040u);             // INITIALIZED_DATA | MEM_READ

    // Export directory at kSecRaw (RVA kSecRva)
    const size_t ed = kSecRaw;
    const uint32_t dll_name_rva = kSecRva + 0x40;
    const uint32_t eat_rva = kSecRva + 0x60;
    const uint32_t enpt_rva = kSecRva + 0x80;
    const uint32_t eot_rva = kSecRva + 0xA0;
    const uint32_t name0_rva = kSecRva + 0xC0;
    const uint32_t name1_rva = kSecRva + 0xE0;

    WriteU32(b, ed + 12, dll_name_rva);            // Name
    WriteU32(b, ed + 16, 1);                       // Base
    WriteU32(b, ed + 20, 2);                       // NumberOfFunctions
    WriteU32(b, ed + 24, 2);                       // NumberOfNames
    WriteU32(b, ed + 28, eat_rva);                 // AddressOfFunctions
    WriteU32(b, ed + 32, enpt_rva);                // AddressOfNames
    WriteU32(b, ed + 36, eot_rva);                 // AddressOfNameOrdinals

    const char* dll_name = is64 ? "steamclient64.dll" : "steamclient.dll";
    std::memcpy(&b[ed + 0x40], dll_name, std::strlen(dll_name));
    WriteU32(b, ed + 0x60, kSecRva + 0x300);       // func 0 RVA (outside export dir so not a forwarder)
    WriteU32(b, ed + 0x64, kSecRva + 0x310);       // func 1 RVA
    WriteU32(b, ed + 0x80, name0_rva);
    WriteU32(b, ed + 0x84, name1_rva);
    WriteU16(b, ed + 0xA0, 0);
    WriteU16(b, ed + 0xA2, 1);
    std::memcpy(&b[ed + 0xC0], "CreateInterface", 15);
    std::memcpy(&b[ed + 0xE0], "Steam_BGetCallback", 18);

    return b;
}

std::string Sha256Hex(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    assert(in);
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    std::vector<char> buf(65536);
    while (in.read(buf.data(), static_cast<std::streamsize>(buf.size())) || in.gcount() > 0) {
        CC_SHA256_Update(&ctx, buf.data(), static_cast<CC_LONG>(in.gcount()));
    }
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    static const char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (int i = 0; i < 32; ++i) {
        out[2 * i] = kHex[digest[i] >> 4];
        out[2 * i + 1] = kHex[digest[i] & 0xF];
    }
    return out;
}

void WriteBytes(const fs::path& p, const std::vector<uint8_t>& data) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    assert(out);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    assert(out);
}

void RunCmd(const std::vector<std::string>& argv) {
    std::vector<char*> args;
    for (auto& s : argv) args.push_back(const_cast<char*>(s.c_str()));
    args.push_back(nullptr);
    pid_t pid = 0;
    const int rc = ::posix_spawn(&pid, args[0], nullptr, nullptr, args.data(), environ);
    assert(rc == 0);
    int status = 0;
    const pid_t w = ::waitpid(pid, &status, 0);
    assert(w == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void TestManifestParsing() {
    const std::string vdf = R"(
"ubuntu12"
{
	"version"		"1792618285"
	"bins_misc_ubuntu12"
	{
		"file"		"bins_misc_ubuntu12.zip.f8ced8ce928c1195f7176b442c2a8f8a731d3a2a"
		"size"		"29388966"
		"sha2"		"81CEAD844FBD7BC88AD089D26503FD6871C298D89E26A38BF90CACF855FF66E4"
	}
}
)";
    sb::SteamClientPackage pkg;
    assert(sb::ParseSteamClientManifest(vdf, pkg));
    assert(pkg.file == "bins_misc_ubuntu12.zip.f8ced8ce928c1195f7176b442c2a8f8a731d3a2a");
    assert(pkg.size == 29388966ull);
    assert(pkg.sha256 == "81cead844fbd7bc88ad089d26503fd6871c298d89e26a38bf90cacf855ff66e4");

    // Reject path traversal in archive name.
    const std::string bad_path = R"(
"ubuntu12" { "bins_misc_ubuntu12" {
    "file" "../evil.zip"
    "size" "123"
    "sha2" "81cead844fbd7bc88ad089d26503fd6871c298d89e26a38bf90cacf855ff66e4"
} }
)";
    assert(!sb::ParseSteamClientManifest(bad_path, pkg));

    // Reject bad sha2 length.
    const std::string bad_sha = R"(
"ubuntu12" { "bins_misc_ubuntu12" {
    "file" "bins_misc_ubuntu12.zip.abc"
    "size" "123"
    "sha2" "deadbeef"
} }
)";
    assert(!sb::ParseSteamClientManifest(bad_sha, pkg));
    std::cout << "[test_steamclient_fetch] TestManifestParsing OK\n";
}

void TestEndToEndFetchAndCache() {
    const fs::path root = fs::temp_directory_path() / ("macky-steamclient-fetch-" + std::to_string(::getpid()));
    fs::remove_all(root);
    const fs::path stage = root / "stage";
    const fs::path www = root / "www";
    const fs::path cache = root / "cache";
    fs::create_directories(stage / "legacycompat");
    fs::create_directories(www);

    // Build minimal PE32 + PE32+ steamclient DLLs at the archive root (matching Valve's bins_misc_ubuntu12.zip).
    const fs::path dll32_src = stage / "steamclient.dll";
    const fs::path dll64_src = stage / "steamclient64.dll";
    WriteBytes(dll32_src, BuildMinimalSteamClientDll(false));
    WriteBytes(dll64_src, BuildMinimalSteamClientDll(true));
    assert(sb::IsValidWindowsSteamClientDll(dll32_src.string(), false));
    assert(!sb::IsValidWindowsSteamClientDll(dll32_src.string(), true));
    assert(sb::IsValidWindowsSteamClientDll(dll64_src.string(), true));
    assert(!sb::IsValidWindowsSteamClientDll(dll64_src.string(), false));

    // Create zip archive matching Valve's bins_misc_ubuntu12 layout (legacycompat/steamclient*.dll).
    const std::string archive_name = "bins_misc_ubuntu12.zip.test1234";
    const fs::path zip_path = www / archive_name;
    RunCmd({"/usr/bin/ditto", "-c", "-k", stage.string(), zip_path.string()});
    const uint64_t zip_size = fs::file_size(zip_path);
    const std::string zip_sha = Sha256Hex(zip_path.string());

    // Write valid manifest and corrupted-hash manifest.
    const auto write_manifest = [&](const std::string& filename, const std::string& sha) {
        std::ofstream m(www / filename);
        m << "\"ubuntu12\"\n{\n\t\"bins_misc_ubuntu12\"\n\t{\n"
          << "\t\t\"file\"\t\"" << archive_name << "\"\n"
          << "\t\t\"size\"\t\"" << zip_size << "\"\n"
          << "\t\t\"sha2\"\t\"" << sha << "\"\n"
          << "\t}\n}\n";
    };
    write_manifest("steam_client_ubuntu12", zip_sha);
    write_manifest("steam_client_bad_sha", std::string(64, '0'));

    // Start local Python HTTP server on an ephemeral port.
    const fs::path port_file = root / "port.txt";
    const std::string py =
        "import http.server, socketserver, sys\n"
        "os = __import__('os'); os.chdir(sys.argv[1])\n"
        "class Q(http.server.SimpleHTTPRequestHandler):\n"
        "    def log_message(self, *a): pass\n"
        "httpd = socketserver.TCPServer(('127.0.0.1', 0), Q)\n"
        "open(sys.argv[2], 'w').write(str(httpd.server_address[1]))\n"
        "httpd.serve_forever()\n";
    std::vector<std::string> py_argv = {"/usr/bin/python3", "-c", py, www.string(), port_file.string()};
    std::vector<char*> py_args;
    for (auto& s : py_argv) py_args.push_back(const_cast<char*>(s.c_str()));
    py_args.push_back(nullptr);
    pid_t srv_pid = 0;
    const int srv_rc = ::posix_spawn(&srv_pid, py_args[0], nullptr, nullptr, py_args.data(), environ);
    assert(srv_rc == 0);

    auto stop_server = [&] {
        if (srv_pid > 0) {
            ::kill(srv_pid, SIGTERM);
            int st = 0;
            ::waitpid(srv_pid, &st, 0);
            srv_pid = 0;
        }
    };

    int port = 0;
    for (int i = 0; i < 100 && port == 0; ++i) {
        if (fs::exists(port_file)) {
            std::ifstream pf(port_file);
            pf >> port;
        }
        if (port == 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    assert(port > 0);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(port);

    // 1. SHA-256 mismatch must be rejected and leave cache empty.
    {
        sb::FetchSteamClientOptions opt;
        opt.base_urls = {base_url};
        opt.manifest_name = "steam_client_bad_sha";
        opt.cache_dir = cache.string();
        const auto res = sb::FetchWindowsSteamClientDlls(opt);
        assert(!res.ok && res.error_code == "bad_sha256");
        assert(!fs::exists(cache / "steamclient.dll"));
    }

    // 2. Cancellation via progress callback must abort cleanly.
    {
        sb::FetchSteamClientOptions opt;
        opt.base_urls = {base_url};
        opt.cache_dir = cache.string();
        opt.progress = [](uint64_t, uint64_t) { return false; };
        const auto res = sb::FetchWindowsSteamClientDlls(opt);
        assert(!res.ok && res.cancelled);
        assert(!fs::exists(cache / "steamclient.dll"));
    }

    // 3. Fallback from dead URL to working local server succeeds and installs both 32-bit and 64-bit DLLs.
    {
        sb::FetchSteamClientOptions opt;
        opt.base_urls = {"http://127.0.0.1:1", base_url};
        opt.cache_dir = cache.string();
        opt.require_64bit = true;
        uint64_t last_done = 0;
        opt.progress = [&](uint64_t done, uint64_t) {
            last_done = done;
            return true;
        };
        const auto res = sb::FetchWindowsSteamClientDlls(opt);
        assert(res.ok && !res.cancelled);
        assert(res.dll32_path == (cache / "steamclient.dll").string());
        assert(res.dll64_path == (cache / "steamclient64.dll").string());
        assert(last_done == zip_size);
        assert(sb::IsValidWindowsSteamClientDll(res.dll32_path, false));
        assert(sb::IsValidWindowsSteamClientDll(res.dll64_path, true));
    }

    // 4. FindWindowsSteamClientDll / FindWindowsSteamClient64Dll & SteamClientStep find the cache without bottles.
    {
        ::setenv("MACKY_STEAM_CACHE_DIR", cache.c_str(), 1);
        ::setenv("MACKY_STEAM_NO_BOTTLES", "1", 1);
        assert(sb::FindWindowsSteamClientDll() == (cache / "steamclient.dll").string());
        assert(sb::FindWindowsSteamClient64Dll() == (cache / "steamclient64.dll").string());

        const auto step32 = macky::helper::SteamClientStep(false);
        const auto step64 = macky::helper::SteamClientStep(true);
        assert(step32.name == "steam_client");
        assert(step32.present());
        assert(step64.present());

        fs::remove(cache / "steamclient64.dll");
        assert(step32.present());
        assert(!step64.present());

        fs::remove(cache / "steamclient.dll");
        assert(!step32.present());

        ::unsetenv("MACKY_STEAM_NO_BOTTLES");
        ::unsetenv("MACKY_STEAM_CACHE_DIR");
    }

    stop_server();
    fs::remove_all(root);
    std::cout << "[test_steamclient_fetch] TestEndToEndFetchAndCache OK\n";
}

} // namespace

int main() {
    TestManifestParsing();
    TestEndToEndFetchAndCache();
    std::cout << "[test_steamclient_fetch] ALL PASSED\n";
    return 0;
}
