#pragma once

// Decrypted-code snapshots of a protected exe, kept only on the user's Mac.
//
// Some exes ship their code encrypted and only the protection decrypts it, in memory, after the store
// validated the license (SteamStub 3.1 of The Sims 2 Legacy: .text is encrypted on disk). The lifter
// ("translated as it runs", like .securom) needs those bytes, so the executor saves the code as the
// protection left it the first time the game's own code runs (X86HybridExecutor::SetDecryptedImageSnapshot),
// and macky_recomp --image-snapshot lays it over the file before lifting.
// x64 (PE32+): X64HybridExecutor::ChangedCodeSnapshot keeps only the executable runs whose live bytes differ
// from the file (AoMRT's anti-tamper decrypts ~42 MB of .text in place); macky_recomp lifts them while the
// module keeps the file's identity, and each function goes native once live memory holds its lifted bytes.
//
// Rules (sims2-mac/docs/fuentes-del-juego.md, decisions of 2026-12-01):
//  - The file lives under the user's Application Support (DecryptedSnapshotPath), mode 0600, never in a
//    repo, a bundle, the shared cache or a diagnostics zip; neither does the module built from it.
//  - It never replaces the protection: the executor maps the exe as it is on disk every launch, the
//    protection validates with the store and decrypts as always, and a module lifted from a snapshot is
//    only switched on after the live code, decrypted in this run, hashes the same as the snapshot.

#include "macky/pe_loader.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace macky {

class Pe64Image;

// File format: "MKSNAP01" + u32 image base (PE32), or "MKSNAP02" + u64 image base (PE32+, written when the
// base does not fit in 32 bits); then u32 count and per range u32 rva, u32 size, u32 FNV-1a hash, bytes.
struct ImageSnapshot {
    uint64_t image_base = 0;
    struct Range {
        uint32_t rva = 0;
        std::vector<uint8_t> bytes;
    };
    std::vector<Range> ranges;
};

// <state_dir>/decrypted/<exe_sha256>.snap
std::string DecryptedSnapshotPath(const std::string& state_dir, const std::string& exe_sha256);
// Atomic (temp + rename); the file is 0600 and its folder 0700.
bool WriteImageSnapshot(const std::string& path, const ImageSnapshot& snap, std::string* error = nullptr);
bool ReadImageSnapshot(const std::string& path, ImageSnapshot* snap, std::string* error = nullptr);
// Lays the ranges over the file bytes of `pe` (same image base, every range inside a section's raw data).
bool ApplyImageSnapshot(PeImage& pe, const ImageSnapshot& snap, std::string* error = nullptr);
// The same for a PE32+ (x64): macky_recomp lifts the result while the module keeps the file's identity.
bool ApplyImageSnapshot(Pe64Image& pe, const ImageSnapshot& snap, std::string* error = nullptr);
// FNV-1a 32 over a byte range (what the executor compares before switching a deferred module on).
uint32_t SnapshotBytesHash(const uint8_t* data, size_t size);

} // namespace macky
