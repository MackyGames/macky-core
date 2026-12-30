#pragma once

// Native modules of a game's own DLLs (docs/x64-aot.md, section 7), built on the user's Mac from their copy and kept in a
// cache: never in a repo, a bundle or an upload. The name carries the DLL's SHA-256 and the module ABI, so another version
// of either simply has no module. Translated code holds absolute addresses, and a DLL can load anywhere: each DLL gets a
// fixed base of its own from its hash, the module is built for the DLL relocated there, and the loader maps it there.

#include <cstdint>
#include <string>

namespace macky {

uint64_t X64GuestDllModuleBase(const std::string& dll_sha256);
std::string X64GuestDllModulePath(const std::string& dir, const std::string& dll_path, const std::string& dll_sha256);

} // namespace macky
