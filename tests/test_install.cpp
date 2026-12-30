// macky::install over synthetic folders: copy, resume, cancel, what is refused, and uninstall.
#include "macky/install.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;
using namespace macky::install;

static void Put(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}
static std::string Get(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

int main() {
    const fs::path t = fs::temp_directory_path() / ("macky_install_" + std::to_string(::getpid()));
    fs::remove_all(t);
    const fs::path src = t / "original", dst = t / "The Game";
    Put(src / "Base/TSData/a.package", std::string(3'000'000, 'a'));
    Put(src / "EP1/b.package", "bb");
    Put(src / "EP1/empty", "");
    Put(src / ".DS_Store", "x");
    Put(src / "EP1/._b.package", "x");
    Put(t / "secret", "outside");
    fs::create_symlink(t / "secret", src / "link");

    Tree tree;
    assert(ListTree(src.string(), &tree) && tree.files.size() == 3 && tree.bytes == 3'000'002);
    assert(tree.files[0].path == "Base/TSData/a.package");
    assert(!ListTree((t / "nothing").string(), &tree));

    Marker m{"game-a", "steam", src.string(), false};
    // Stopped by the player before the first file, then resumed.
    assert(CopyGame(src.string(), dst.string(), m, [](const Progress&) { return false; }) == Result::Cancelled);
    Marker read;
    assert(ReadMarker(dst.string(), &read) && !read.complete && read.source == "steam" && read.origin == src.string());
    Put(dst / "Base/TSData/a.package", "half");              // wrong size: copied again
    Put(dst / "EP1/b.package", "bb");                         // done in the earlier attempt
    Put(dst / "EP1/b.package.macky-part", "leftover");
    uint64_t first = 0, last = 0, calls = 0;
    assert(CopyGame(src.string(), dst.string(), m, [&](const Progress& p) {
        if (!calls++) first = p.done;
        assert(p.done >= last && p.total == 3'000'002);
        last = p.done;
        return true;
    }) == Result::Ok);
    assert(first == 2 && last == 3'000'002);
    assert(Get(dst / "Base/TSData/a.package") == std::string(3'000'000, 'a') && fs::exists(dst / "EP1/empty"));
    assert(!fs::exists(dst / "link") && !fs::exists(dst / ".DS_Store"));
    assert(ReadMarker(dst.string(), &read) && read.complete);
    // Changing the copy never reaches the original (mods replace files in it).
    Put(dst / "EP1/b.package", "mod");
    assert(Get(src / "EP1/b.package") == "bb");

    // What is refused.
    Put(t / "photos/one.jpg", "x");
    assert(CopyGame(src.string(), (t / "photos").string(), m) == Result::NotOurs);
    assert(CheckDestination(dst.string(), "game-b") == Result::NotOurs);
    assert(CopyGame(src.string(), (src / "inside").string(), m) == Result::NotOurs);
    assert(CopyGame(src.string(), src.string(), m) == Result::NotOurs);
    assert(CopyGame((t / "nothing").string(), dst.string(), m) == Result::SourceMissing);
    assert(CopyGame(src.string(), (t / "no disk/x").string(), m) == Result::DestMissing);
    fs::create_directory(t / "locked");
    fs::permissions(t / "locked", fs::perms::owner_read | fs::perms::owner_exec);
    if (::geteuid() != 0) assert(CopyGame(src.string(), (t / "locked/x").string(), m) == Result::NotWritable);
    fs::permissions(t / "locked", fs::perms::owner_all);
    if (::geteuid() != 0) {
        fs::permissions(src / "EP1/b.package", fs::perms::none);
        std::string which;
        assert(CopyGame(src.string(), (t / "partial").string(), m, [&](const Progress& p) { which = p.current; return true; }) == Result::ReadError);
        assert(which == "EP1/b.package");
        fs::permissions(src / "EP1/b.package", fs::perms::owner_all);
    }
    assert(FreeSpace((t / "not yet/there").string()) > 0);

    // Uninstall: only ours.
    assert(RemoveGame((t / "photos").string(), "game-a") == Result::NotOurs && fs::exists(t / "photos/one.jpg"));
    assert(RemoveGame(dst.string(), "game-b") == Result::NotOurs);
    fs::create_symlink(dst, t / "alias");
    assert(RemoveGame((t / "alias").string(), "game-a") == Result::NotOurs);
    assert(RemoveGame(dst.string(), "game-a") == Result::Ok && !fs::exists(dst) && fs::exists(src / "EP1/b.package"));

    // Move, same volume: one rename, the same file (same inode), nothing left behind.
    {
        const fs::path un = t / "unpacked", to = t / "Moved";
        Put(un / "Base/a.package", std::string(1000, 'm'));
        Put(un / "EP1/b.package", "bb");
        fs::create_directory(to);
        Put(to / ".DS_Store", "x");  // an empty folder Finder already looked at
        struct stat before{}, after{};
        assert(::stat((un / "Base/a.package").c_str(), &before) == 0);
        uint64_t done = 0, total = 0;
        assert(MoveGame(un.string(), to.string(), {"game-a", "pc", un.string(), false}, [&](const Progress& p) {
            done = p.done; total = p.total; return true;
        }) == Result::Ok);
        assert(::stat((to / "Base/a.package").c_str(), &after) == 0 && after.st_ino == before.st_ino);
        assert(!fs::exists(un) && Get(to / "EP1/b.package") == "bb" && done == 1002 && total == 1002);
        assert(ReadMarker(to.string(), &read) && read.complete && read.game_id == "game-a" && read.origin == un.string());
    }
    // A half copy already there: resumed by copying, the source stays.
    {
        const fs::path un = t / "unpacked2", to = t / "Half";
        Put(un / "Base/a.package", "aaaa");
        Put(un / "EP1/b.package", "bb");
        Put(to / "EP1/b.package", "bb");
        WriteMarker(to.string(), {"game-a", "pc", un.string(), false});
        assert(MoveGame(un.string(), to.string(), {"game-a", "pc", un.string(), false}) == Result::Ok);
        assert(fs::exists(un / "Base/a.package") && Get(to / "Base/a.package") == "aaaa");
        assert(ReadMarker(to.string(), &read) && read.complete);
        assert(!fs::exists(un / kMarkerName));
    }
    // A link inside: copied (links are never followed nor carried), the source stays.
    {
        const fs::path un = t / "unpacked3", to = t / "Linked";
        Put(un / "Base/a.package", "aaaa");
        fs::create_symlink(t / "secret", un / "link");
        assert(MoveGame(un.string(), to.string(), {"game-a", "pc", un.string(), false}) == Result::Ok);
        assert(fs::exists(un / "Base/a.package") && Get(to / "Base/a.package") == "aaaa" && !fs::exists(to / "link"));
        assert(ReadMarker(to.string(), &read) && read.complete);
    }
    // What is refused stays refused.
    assert(MoveGame(src.string(), (t / "photos").string(), m) == Result::NotOurs && fs::exists(src / "EP1/b.package"));
    assert(MoveGame(src.string(), (src / "inside").string(), m) == Result::NotOurs);
    fs::remove_all(t);
    std::cout << "install OK\n";
}
