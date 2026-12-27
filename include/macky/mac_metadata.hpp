#pragma once

#include <cstdint>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace macky {

/**
 * True for the files macOS itself leaves in a folder, which are no part of the game and which no Windows program would find
 * there. A guest that lists a folder must not see them (x86 and x64 FindFirstFile):
 * - "._name": on a volume without extended attributes (exFAT, FAT, SMB) macOS keeps those of `name` in this file. A bulk
 *   copy leaves one per file, so "*.bank" matched twice as many files as the game ships. Hidden only when it really is an
 *   AppleDouble file (magic 0x00051607, version 2): a game's own file with such a name stays visible.
 * - ".DS_Store": Finder's view settings.
 */
inline bool IsMacMetadataFile(const std::string& dir, const std::string& name) {
    if (name == ".DS_Store") return true;
    if (name.size() < 3 || name[0] != '.' || name[1] != '_') return false;
    const int fd = ::open((dir + "/" + name).c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    uint8_t h[8] = {};
    const bool read = ::read(fd, h, sizeof h) == static_cast<ssize_t>(sizeof h);
    ::close(fd);
    return read && h[0] == 0x00 && h[1] == 0x05 && h[2] == 0x16 && h[3] == 0x07 && h[4] == 0x00 && h[5] == 0x02 && h[6] == 0x00 && h[7] == 0x00;
}

} // namespace macky
