// X64Lifter root discovery and decrypted-code snapshots on a synthetic PE32+ (docs/x64-aot.md):
//  - DIR64 relocation targets as roots (accepted leaf; rejected: inside .pdata, zero bytes, int3, not code);
//  - X64LiftOptions::code_image (a snapshot laid over the file): the encrypted function is lifted while the
//    module keeps the file's image hash;
//  - ImageSnapshot with a 64-bit image base (MKSNAP02) round trip, and MKSNAP01 kept for 32-bit bases;
//  - X64HybridExecutor::ChangedCodeSnapshot (live bytes that differ from the file);
//  - `macky_recomp --explain` on a PE32+ (64-bit VAs, no compile), when the test gets its path as argv[1].

#include "macky/image_snapshot.hpp"
#include "macky/x64_recomp/x64_code_capture.hpp"
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_lifter.hpp"

#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr uint64_t kBase = 0x140000000ull;
constexpr uint32_t kTextRva = 0x1000, kTextRaw = 0x400;
constexpr uint32_t kRdataRva = 0x2000, kRdataRaw = 0x800;
constexpr uint32_t kPdataRva = 0x3000, kPdataRaw = 0xA00;
constexpr uint32_t kRelocRva = 0x4000, kRelocRaw = 0xC00;

// Code layout (RVAs).
constexpr uint32_t kEntry = 0x1000;      // ret                              (.pdata)
constexpr uint32_t kPdataFn = 0x1010;    // push rbx; lea r9,[rip->kLeaf2]; lea r8,[rip->kZeros]; pop rbx; ret (.pdata ..0x1040)
constexpr uint32_t kInsidePdata = 0x101F;// pop rbx inside kPdataFn
constexpr uint32_t kLeaf2 = 0x1140;      // xor eax,eax; ret: no .pdata, only a lea in kPdataFn
constexpr uint32_t kLeaf = 0x1100;       // mov eax,1; ret: no .pdata, only a pointer in .rdata
constexpr uint32_t kEncrypted = 0x1180;  // invalid bytes on disk (.pdata 0x1180..0x11a0)
constexpr uint32_t kZeros = 0x1200;      // zero bytes
constexpr uint32_t kPadding = 0x1240;    // int3 padding
// Functions for the stale-native-code cases (each with .pdata; all on the page 0x1000).
constexpr uint32_t kConst = 0x1300;      // mov eax,7; ret
constexpr uint32_t kSelfStore = 0x1340;  // if (rcx) mov dword [rip->imm of the mov below], 9 (native store); mov eax,7; ret
constexpr uint32_t kStepWrite = 0x1380;  // if (rcx) stosb 9 over that imm (step hook: the interpreter writes); mov eax,7; ret
constexpr uint32_t kCallHook = 0x13C0;   // call [rip->kHookSlot]; mov eax,7; ret
constexpr uint32_t kSwitch = 0x1060;     // switch (ecx): two-level MSVC table, cases return 11 / 22, default 33
constexpr uint32_t kSwitchMask = 0x1260; // switch (ecx & 3): no `ja`, the mask is the bound; cases return 1 / 2 / 3 / 4
constexpr uint32_t kSwitchFar = 0x12A0;  // switch whose bound and base are nowhere in the function (rdx = image base): 5 / 6
constexpr uint32_t kSwap = 0x13E0;       // mov eax,[rcx]; mov [rcx],edx; ret
constexpr uint32_t kHookSlot = 0x2190;   // .rdata slot the test fills with a trampoline
constexpr uint32_t kConstImm = kConst + 1, kSelfStoreImm = 0x1350, kStepWriteImm = 0x1396, kCallHookImm = 0x13CF;

const uint8_t kEncryptedDisk[] = {0xD5, 0x08, 0x5A, 0x2C, 0x9F, 0x06};
const uint8_t kDecrypted[] = {0x48, 0x8D, 0x41, 0x08, 0xC3}; // lea rax, [rcx+8]; ret

template <typename T>
void Put(std::vector<uint8_t>& buf, size_t off, T v) {
    std::memcpy(buf.data() + off, &v, sizeof(T));
}

size_t TextOff(uint32_t rva) { return kTextRaw + (rva - kTextRva); }

std::vector<uint8_t> BuildPe() {
    std::vector<uint8_t> f(0xE00, 0);
    Put<uint16_t>(f, 0, 0x5A4D);
    Put<uint32_t>(f, 0x3C, 0x80);
    Put<uint32_t>(f, 0x80, 0x00004550);
    const size_t fh = 0x84;
    Put<uint16_t>(f, fh + 0, 0x8664);
    Put<uint16_t>(f, fh + 2, 4);
    Put<uint16_t>(f, fh + 16, 240);
    Put<uint16_t>(f, fh + 18, 0x0022);
    const size_t opt = fh + 20;
    Put<uint16_t>(f, opt + 0, 0x020B);
    Put<uint32_t>(f, opt + 16, kEntry);
    Put<uint64_t>(f, opt + 24, kBase);
    Put<uint32_t>(f, opt + 32, 0x1000);
    Put<uint32_t>(f, opt + 36, 0x200);
    Put<uint32_t>(f, opt + 56, 0x5000);
    Put<uint32_t>(f, opt + 60, 0x400);
    Put<uint16_t>(f, opt + 68, 2);
    Put<uint16_t>(f, opt + 70, 0x8160);
    Put<uint64_t>(f, opt + 72, 0x100000);
    Put<uint64_t>(f, opt + 80, 0x1000);
    Put<uint32_t>(f, opt + 108, 16);
    auto dir = [&](int i, uint32_t rva, uint32_t size) {
        Put<uint32_t>(f, opt + 112 + i * 8, rva);
        Put<uint32_t>(f, opt + 116 + i * 8, size);
    };
    dir(3, kPdataRva, 132);
    dir(5, kRelocRva, 24);
    const size_t st = opt + 240;
    auto sec = [&](int i, const char* name, uint32_t va, uint32_t raw, uint32_t ch) {
        const size_t o = st + i * 40;
        const uint32_t size = va == kTextRva ? 0x400 : 0x200;
        std::memcpy(f.data() + o, name, std::strlen(name));
        Put<uint32_t>(f, o + 8, size);
        Put<uint32_t>(f, o + 12, va);
        Put<uint32_t>(f, o + 16, size);
        Put<uint32_t>(f, o + 20, raw);
        Put<uint32_t>(f, o + 36, ch);
    };
    sec(0, ".text", kTextRva, kTextRaw, 0x60000020);
    sec(1, ".rdata", kRdataRva, kRdataRaw, 0x40000040);
    sec(2, ".pdata", kPdataRva, kPdataRaw, 0x40000040);
    sec(3, ".reloc", kRelocRva, kRelocRaw, 0x42000040);

    std::memset(f.data() + kTextRaw, 0xCC, 0x400);
    f[TextOff(kEntry)] = 0xC3;
    const uint8_t pfn[] = {0x53, 0x4C, 0x8D, 0x0D, 0x28, 0x01, 0x00, 0x00, 0x4C, 0x8D, 0x05, 0xE1, 0x01, 0x00, 0x00, 0x5B, 0xC3};
    const uint8_t leaf2[] = {0x31, 0xC0, 0xC3};
    std::memcpy(f.data() + TextOff(kLeaf2), leaf2, sizeof leaf2);
    std::memcpy(f.data() + TextOff(kPdataFn), pfn, sizeof pfn);
    const uint8_t leaf[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};
    std::memcpy(f.data() + TextOff(kLeaf), leaf, sizeof leaf);
    std::memcpy(f.data() + TextOff(kEncrypted), kEncryptedDisk, sizeof kEncryptedDisk);
    std::memset(f.data() + TextOff(kZeros), 0, 0x20);
    const uint8_t konst[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
    std::memcpy(f.data() + TextOff(kConst), konst, sizeof konst);
    const uint8_t self_store[] = {0x48, 0x85, 0xC9,                                     // test rcx, rcx
                                  0x74, 0x0A,                                           // jz +10
                                  0xC7, 0x05, 0x01, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, // mov dword [rip+1], 9
                                  0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};                  // mov eax, 7; ret
    std::memcpy(f.data() + TextOff(kSelfStore), self_store, sizeof self_store);
    const uint8_t step_write[] = {0x48, 0x85, 0xC9,                         // test rcx, rcx
                                  0x74, 0x10,                               // jz +16
                                  0x48, 0x8D, 0x3D, 0x0A, 0x00, 0x00, 0x00, // lea rdi, [rip+10]
                                  0xB0, 0x09,                               // mov al, 9
                                  0xB9, 0x01, 0x00, 0x00, 0x00,             // mov ecx, 1
                                  0x90, 0xAA,                               // nop; stosb
                                  0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};      // mov eax, 7; ret
    std::memcpy(f.data() + TextOff(kStepWrite), step_write, sizeof step_write);
    const uint8_t call_hook[] = {0x48, 0x83, 0xEC, 0x28,                   // sub rsp, 0x28
                                 0xFF, 0x15, 0xC6, 0x0D, 0x00, 0x00,       // call [rip+0xdc6] (kHookSlot)
                                 0x48, 0x83, 0xC4, 0x28,                   // add rsp, 0x28
                                 0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};      // mov eax, 7; ret
    std::memcpy(f.data() + TextOff(kCallHook), call_hook, sizeof call_hook);

    const uint8_t swap[] = {0x8B, 0x01, 0x89, 0x11, 0xC3};
    std::memcpy(f.data() + TextOff(kSwap), swap, sizeof swap);

    const uint8_t sw[] = {0x83, 0xF9, 0x05, 0x77, 0x2A,                    // cmp ecx, 5; ja default
                          0x48, 0x63, 0xC1,                                // movsxd rax, ecx
                          0x48, 0x8D, 0x15, 0x91, 0xEF, 0xFF, 0xFF,        // lea rdx, [image base]
                          0x0F, 0xB6, 0x84, 0x02, 0xA4, 0x10, 0x00, 0x00,  // movzx eax, byte [rdx+rax+0x10a4]
                          0x8B, 0x8C, 0x82, 0x98, 0x10, 0x00, 0x00,        // mov ecx, [rdx+rax*4+0x1098]
                          0x48, 0x03, 0xCA, 0xFF, 0xE1,                    // add rcx, rdx; jmp rcx
                          0xB8, 11, 0, 0, 0, 0xC3, 0xB8, 22, 0, 0, 0, 0xC3, 0xB8, 33, 0, 0, 0, 0xC3};
    static_assert(sizeof sw == 0x35);
    std::memcpy(f.data() + TextOff(kSwitch), sw, sizeof sw);
    for (uint32_t i = 0; i < 3; ++i) Put<uint32_t>(f, TextOff(0x1098) + 4 * i, kSwitch + 0x23 + 6 * i);
    const uint8_t sw_bytes[] = {0, 1, 2, 1, 0, 2};
    std::memcpy(f.data() + TextOff(0x10A4), sw_bytes, sizeof sw_bytes);

    const uint8_t mask[] = {0x83, 0xE1, 0x03,                              // and ecx, 3
                            0x48, 0x8D, 0x15, 0x96, 0xED, 0xFF, 0xFF,      // lea rdx, [image base]
                            0x8B, 0x84, 0x8A, 0x90, 0x12, 0x00, 0x00,      // mov eax, [rdx+rcx*4+0x1290]
                            0x48, 0x03, 0xC2, 0xFF, 0xE0,                  // add rax, rdx; jmp rax
                            0xB8, 1, 0, 0, 0, 0xC3, 0xB8, 2, 0, 0, 0, 0xC3, 0xB8, 3, 0, 0, 0, 0xC3, 0xB8, 4, 0, 0, 0, 0xC3};
    std::memcpy(f.data() + TextOff(kSwitchMask), mask, sizeof mask);
    for (uint32_t i = 0; i < 4; ++i) Put<uint32_t>(f, TextOff(0x1290) + 4 * i, kSwitchMask + 0x16 + 6 * i);
    const uint8_t far[] = {0x8B, 0x84, 0x8A, 0xB8, 0x12, 0x00, 0x00,       // mov eax, [rdx+rcx*4+0x12b8]
                           0x48, 0x03, 0xC2, 0xFF, 0xE0,                   // add rax, rdx; jmp rax
                           0xB8, 5, 0, 0, 0, 0xC3, 0xB8, 6, 0, 0, 0, 0xC3};
    std::memcpy(f.data() + TextOff(kSwitchFar), far, sizeof far);
    for (uint32_t i = 0; i < 2; ++i) Put<uint32_t>(f, TextOff(0x12B8) + 4 * i, kSwitchFar + 0x0C + 6 * i);

    // .pdata: entry, kPdataFn, kEncrypted (unwind info: zeros in .rdata).
    const uint32_t pd[11][3] = {{kEntry, kEntry + 0x10, 0x2100},     {kSwitch, kSwitch + 0x35, 0x2100},     {kPdataFn, 0x1040, 0x2100},
                               {kEncrypted, 0x11A0, 0x2100},
                               {kSwitchMask, kSwitchMask + 0x2E, 0x2100}, {kSwitchFar, kSwitchFar + 0x18, 0x2100}, {kConst, kConst + 6, 0x2100},
                               {kSelfStore, kSelfStore + 0x15, 0x2100}, {kStepWrite, kStepWrite + 0x1B, 0x2100},
                               {kCallHook, kCallHook + 0x14, 0x2100},
                               {kSwap, kSwap + 5, 0x2100}};
    for (int i = 0; i < 11; ++i)
        for (int j = 0; j < 3; ++j) Put<uint32_t>(f, kPdataRaw + i * 12 + j * 4, pd[i][j]);

    // .rdata: absolute pointers, each with a DIR64 relocation.
    const uint32_t targets[] = {kLeaf, kInsidePdata, kZeros, kPadding, kPdataFn, 0x2180 /* .rdata, not code */, kLeaf};
    for (size_t i = 0; i < 7; ++i) Put<uint64_t>(f, kRdataRaw + i * 8, kBase + targets[i]);
    Put<uint32_t>(f, kRelocRaw + 0, kRdataRva);
    Put<uint32_t>(f, kRelocRaw + 4, 24);
    for (size_t i = 0; i < 7; ++i) Put<uint16_t>(f, kRelocRaw + 8 + i * 2, static_cast<uint16_t>((10u << 12) | (i * 8)));
    Put<uint16_t>(f, kRelocRaw + 22, 0); // IMAGE_REL_BASED_ABSOLUTE padding
    return f;
}

bool Contains(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }

void TestRelocRoots() {
    macky::Pe64Image pe;
    assert(pe.LoadFromBytes(BuildPe()));
    assert(pe.RuntimeFunctions().size() == 11);

    macky::X64ModuleSources mod = macky::X64Lifter::LiftModule(pe);
    assert(mod.success);
    const auto& st = mod.stats;
    // Distinct targets in code: leaf, inside-pdata, zeros, padding, pdata start (the .rdata one is not code).
    assert(st.reloc_targets == 5);
    assert(st.roots_from_relocs == 1);
    assert(st.relocs_inside_pdata == 1);
    assert(st.relocs_not_code == 2);
    assert(Contains(mod.dispatch_source, "F_140001100"));     // the leaf is translated
    assert(!Contains(mod.dispatch_source, "F_14000101f"));    // never a root inside a .pdata function
    assert(st.roots_from_lea == 1);                           // kLeaf2; the lea of kZeros is data
    assert(Contains(mod.dispatch_source, "F_140001140"));
    assert(!Contains(mod.dispatch_source, "F_140001200"));
    assert(!Contains(mod.dispatch_source, "F_140001240"));
    assert(st.empty == 1);                                    // the encrypted function

    macky::X64LiftOptions off;
    off.use_relocs = false;
    mod = macky::X64Lifter::LiftModule(pe, off);
    assert(mod.success && mod.stats.roots_from_relocs == 0 && mod.stats.reloc_targets == 5);
    assert(!Contains(mod.dispatch_source, "F_140001100"));
    off.follow_lea_targets = false;
    mod = macky::X64Lifter::LiftModule(pe, off);
    assert(mod.success && mod.stats.roots_from_lea == 0 && !Contains(mod.dispatch_source, "F_140001140"));

    const std::string ex = macky::X64Lifter::Explain(pe, {}, {kBase + kLeaf, kBase + kInsidePdata, kBase + kZeros, kBase + kEncrypted});
    assert(Contains(ex, "0x140001100:"));
    assert(Contains(ex, "root: yes (DIR64 relocation target)"));
    assert(Contains(ex, "function 0x140001100..0x140001106 (DIR64 relocation target): 2 instructions, native 2"));
    assert(Contains(ex, "rejected: inside a .pdata function"));
    assert(Contains(ex, "rejected: zero bytes"));
    assert(Contains(macky::X64Lifter::Explain(pe, {}, {kBase + kLeaf2}), "root: yes (RIP-relative lea target)"));
    assert(Contains(ex, "not decodable at the entry"));
    std::cout << "[x64_lifter_roots] DIR64 relocation roots OK" << std::endl;
}

void TestCodeImage() {
    macky::Pe64Image file;
    assert(file.LoadFromBytes(BuildPe()));
    macky::Pe64Image decrypted = file;
    macky::ImageSnapshot snap;
    snap.image_base = kBase;
    snap.ranges.push_back({kEncrypted, std::vector<uint8_t>(std::begin(kDecrypted), std::end(kDecrypted))});
    assert(macky::ApplyImageSnapshot(decrypted, snap));
    assert(std::memcmp(decrypted.DataAtVa(kBase + kEncrypted, 5), kDecrypted, 5) == 0);
    assert(std::memcmp(file.DataAtVa(kBase + kEncrypted, 5), kEncryptedDisk, 5) == 0);

    macky::X64LiftOptions opt;
    opt.code_image = &decrypted;
    const macky::X64ModuleSources mod = macky::X64Lifter::LiftModule(file, opt);
    assert(mod.success);
    assert(mod.stats.empty == 0);
    assert(Contains(mod.dispatch_source, "F_140001180"));
    // Identity stays the file's: the module loads for the exe on disk.
    char want[64];
    std::snprintf(want, sizeof want, "macky_x64_image_hash() { return 0x%llxull; }",
                  static_cast<unsigned long long>(macky::X64Lifter::ImageCodeHash(file)));
    assert(Contains(mod.dispatch_source, want));
    assert(macky::X64Lifter::ImageCodeHash(file) != macky::X64Lifter::ImageCodeHash(decrypted));
    // The function's own hash is of the decrypted bytes (what live memory holds once decrypted).
    char fn_hash[64];
    std::snprintf(fn_hash, sizeof fn_hash, "0x%llxull}", static_cast<unsigned long long>(macky::X64Lifter::HashBytes(kDecrypted, sizeof kDecrypted)));
    assert(Contains(mod.dispatch_source, "{F_140001180,0x140001180ull,0x140001185ull," + std::string(fn_hash)));

    // Another image base or layout is refused.
    snap.image_base = kBase + 0x10000;
    macky::Pe64Image other = file;
    assert(!macky::ApplyImageSnapshot(other, snap));
    snap.image_base = kBase;
    snap.ranges[0].rva = 0x13FE; // runs past .text's raw data
    assert(!macky::ApplyImageSnapshot(other, snap));
    std::cout << "[x64_lifter_roots] lifting a decrypted-code snapshot OK" << std::endl;
}

void TestSnapshotFile() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("x64_lifter_roots_" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    macky::ImageSnapshot snap;
    snap.image_base = kBase;
    snap.ranges.push_back({kEncrypted, std::vector<uint8_t>(std::begin(kDecrypted), std::end(kDecrypted))});
    snap.ranges.push_back({kLeaf, {0x90, 0xC3}});
    const std::string p64 = (dir / "x64.snap").string();
    assert(macky::WriteImageSnapshot(p64, snap));
    macky::ImageSnapshot back;
    assert(macky::ReadImageSnapshot(p64, &back));
    assert(back.image_base == kBase && back.ranges.size() == 2);
    assert(back.ranges[0].rva == kEncrypted && back.ranges[0].bytes == snap.ranges[0].bytes);
    assert(back.ranges[1].rva == kLeaf && back.ranges[1].bytes == snap.ranges[1].bytes);
    char magic[8]{};
    std::ifstream(p64, std::ios::binary).read(magic, 8);
    assert(std::memcmp(magic, "MKSNAP02", 8) == 0);
    // A 32-bit base keeps the original format (x86 SteamStub snapshots stay byte-identical).
    snap.image_base = 0x00400000;
    const std::string p32 = (dir / "x86.snap").string();
    assert(macky::WriteImageSnapshot(p32, snap) && macky::ReadImageSnapshot(p32, &back) && back.image_base == 0x00400000);
    std::ifstream(p32, std::ios::binary).read(magic, 8);
    assert(std::memcmp(magic, "MKSNAP01", 8) == 0);
    std::filesystem::remove_all(dir);
    std::cout << "[x64_lifter_roots] 64-bit snapshot file round trip OK" << std::endl;
}

void TestChangedCodeSnapshot() {
    macky::Pe64Image file;
    assert(file.LoadFromBytes(BuildPe()));
    macky::X64HybridExecutor ex;
    assert(ex.LoadPe(file));
    macky::ImageSnapshot snap;
    std::string err;
    assert(ex.ChangedCodeSnapshot(file, snap, err) && snap.ranges.empty() && snap.image_base == kBase);
    // The "protection" decrypts the function in place, and patches one byte 0x100 further on.
    for (size_t i = 0; i < sizeof kDecrypted; ++i) assert(ex.WriteMem(kBase + kEncrypted + i, &kDecrypted[i], 1));
    const uint8_t nop = 0x90;
    assert(ex.WriteMem(kBase + kEncrypted + 0x60, &nop, 1)); // int3 padding -> nop
    assert(ex.ChangedCodeSnapshot(file, snap, err));
    assert(snap.ranges.size() == 2);
    assert(snap.ranges[0].rva == kEncrypted && snap.ranges[0].bytes.size() == 5);  // 0xC3 vs 0x9F, ... all 5 differ
    assert(std::memcmp(snap.ranges[0].bytes.data(), kDecrypted, 5) == 0);
    assert(snap.ranges[1].rva == kEncrypted + 0x60 && snap.ranges[1].bytes == std::vector<uint8_t>{0x90});
    // A gap shorter than merge_gap joins the runs (the bytes between are the file's).
    assert(ex.ChangedCodeSnapshot(file, snap, err, 0x100) && snap.ranges.size() == 1 && snap.ranges[0].bytes.size() == 0x61);
    // Applied to the file, the snapshot gives the live code.
    macky::Pe64Image lifted = file;
    assert(macky::ApplyImageSnapshot(lifted, snap));
    assert(std::memcmp(lifted.DataAtVa(kBase + kEncrypted, 5), kDecrypted, 5) == 0);
    // Another exe is refused.
    macky::Pe64Image other;
    assert(!ex.ChangedCodeSnapshot(other, snap, err));
    std::cout << "[x64_lifter_roots] ChangedCodeSnapshot OK" << std::endl;
}

std::string Run(const std::string& cmd, int& code) {
    std::string out;
    FILE* p = popen((cmd + " 2>&1").c_str(), "r");
    assert(p);
    char buf[512];
    while (std::fgets(buf, sizeof buf, p)) out += buf;
    const int st = pclose(p);
    code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return out;
}

void TestExplainCli(const std::string& recomp_arg) {
    const std::string recomp = std::filesystem::absolute(recomp_arg).string();
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("x64_explain_" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    const std::filesystem::path exe = dir / "synth.exe";
    {
        const std::vector<uint8_t> bytes = BuildPe();
        std::ofstream(exe, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    const std::string base = "cd '" + dir.string() + "' && '" + recomp + "' '" + exe.string() + "'";
    int code = 0;
    std::string out = Run(base + " --explain 0x140001100 --explain 0x140001180", code);
    assert(code == 0);
    assert(Contains(out, "0x140001100:") && Contains(out, "root: yes (DIR64 relocation target)"));
    assert(Contains(out, "0x140001180:") && Contains(out, "not decodable at the entry"));
    assert(!Contains(out, "translation units")); // nothing compiled
    assert(!std::filesystem::exists(dir / "macky_recomp.work"));
    // With the snapshot the encrypted function is explained as lifted.
    macky::ImageSnapshot snap;
    snap.image_base = kBase;
    snap.ranges.push_back({kEncrypted, std::vector<uint8_t>(std::begin(kDecrypted), std::end(kDecrypted))});
    assert(macky::WriteImageSnapshot((dir / "s.snap").string(), snap));
    out = Run(base + " --image-snapshot '" + (dir / "s.snap").string() + "' --explain 0x140001180", code);
    assert(code == 0 && Contains(out, "function 0x140001180..0x140001185 (.pdata): 2 instructions"));
    // A module lifted from the snapshot: it loads for the exe on disk, and each function runs natively only
    // once live memory holds the snapshot's bytes (docs/x64-aot.md, section 4).
    if (std::system("xcrun --find clang++ > /dev/null 2>&1") != 0) {
        std::cout << "[x64_lifter_roots] no clang++: native snapshot module skipped" << std::endl;
    } else {
        snap.ranges.push_back({kLeaf, {0xB8, 0x02, 0x00, 0x00, 0x00, 0xC3}}); // the "decrypted" leaf returns 2
        assert(macky::WriteImageSnapshot((dir / "s.snap").string(), snap));
        const std::string mod = (dir / "m.dylib").string();
        out = Run(base + " --image-snapshot '" + (dir / "s.snap").string() + "' --jobs 2 --out '" + mod + "'", code);
        if (code != 0) std::cerr << out;
        assert(code == 0);
        macky::Pe64Image file;
        assert(file.LoadFromBytes(BuildPe()));
        const uint8_t decrypted_leaf[] = {0xB8, 0x02, 0x00, 0x00, 0x00, 0xC3};
        auto fresh = [&](macky::X64HybridExecutor& ex) {
            assert(ex.LoadPe(file));
            std::string err;
            const bool ok = ex.LoadNativeModule(mod, err);
            if (!ok) std::cerr << err << "\n";
            assert(ok); // identity is the file's
        };
        { // Bytes already decrypted: verified on the first entry, runs natively.
            macky::X64HybridExecutor ex;
            fresh(ex);
            assert(ex.WriteMem(kBase + kEncrypted, kDecrypted, sizeof kDecrypted));
            assert(ex.CallGuest(kBase + kEncrypted, {0x1000}) == 0x1008);
            const auto ns = ex.GetNativeStats();
            assert(ns.verified == 1 && ns.disabled == 0 && ns.enters >= 1);
        }
        { // Writable page, bytes not decrypted yet: interpreted but not disabled; native once they match.
            macky::X64HybridExecutor ex;
            fresh(ex);
            uint32_t old = 0;
            assert(ex.VirtualProtect(kBase + kLeaf, 1, 0x40 /* PAGE_EXECUTE_READWRITE */, &old));
            assert(ex.CallGuest(kBase + kLeaf, {}) == 1);
            auto ns = ex.GetNativeStats();
            assert(ns.writable_mismatches == 1 && ns.disabled == 0 && ns.enters == 0 && ex.NativeDisabledFunctions().empty());
            assert(ex.WriteMem(kBase + kLeaf, decrypted_leaf, sizeof decrypted_leaf));
            assert(ex.CallGuest(kBase + kLeaf, {}) == 2);
            ns = ex.GetNativeStats();
            assert(ns.writable_enters == 1 && ns.enters == 1);
        }
        { // Read-only page: disabled; making the page writable checks it again.
            macky::X64HybridExecutor ex;
            fresh(ex);
            assert(ex.CallGuest(kBase + kLeaf, {}) == 1);
            auto dis = ex.NativeDisabledFunctions();
            assert(ex.GetNativeStats().disabled == 1 && dis.size() == 1 && dis[0].first == kBase + kLeaf && dis[0].second == kBase + kLeaf + 6);
            uint32_t old = 0;
            assert(ex.VirtualProtect(kBase + kLeaf, 1, 0x04 /* PAGE_READWRITE */, &old));
            assert(ex.NativeDisabledFunctions().empty());
            assert(ex.WriteMem(kBase + kLeaf, decrypted_leaf, sizeof decrypted_leaf));
            assert(ex.VirtualProtect(kBase + kLeaf, 1, 0x20 /* PAGE_EXECUTE_READ */, &old));
            assert(ex.CallGuest(kBase + kLeaf, {}) == 2);
            const auto ns = ex.GetNativeStats();
            assert(ns.verified == 1 && ns.enters == 1);
        }
        std::cout << "[x64_lifter_roots] native module lifted from a snapshot OK" << std::endl;
    }
    // Not an address; no --out and nothing to explain.
    Run(base + " --explain 0x14000zz", code);
    assert(code != 0);
    Run(base, code);
    assert(code != 0);
    std::filesystem::remove_all(dir);
    std::cout << "[x64_lifter_roots] macky_recomp --explain on a PE32+ OK" << std::endl;
}


struct HostUnwind {};

// A translated, verified function whose bytes are rewritten must never run its stale native code: between
// entries, by its own native store while it runs, by an instruction the interpreter runs for it (step hook),
// and by a callee (call hook), on a page that was writable from the start or became writable after it was
// verified. Every case checks the result of the rewritten code (9 instead of 7) and the counters.
void TestStaleNativeCode(const std::string& recomp_arg) {
    if (std::system("xcrun --find clang++ > /dev/null 2>&1") != 0) {
        std::cout << "[x64_lifter_roots] no clang++: stale native code cases skipped" << std::endl;
        return;
    }
    const std::string recomp = std::filesystem::absolute(recomp_arg).string();
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("x64_stale_" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    const std::filesystem::path exe = dir / "synth.exe";
    const std::vector<uint8_t> bytes = BuildPe();
    std::ofstream(exe, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    const std::string mod = (dir / "m.dylib").string();
    int code = 0;
    const std::string out = Run("cd '" + dir.string() + "' && '" + recomp + "' '" + exe.string() + "' --jobs 2 --out '" + mod + "'", code);
    if (code != 0) std::cerr << out;
    assert(code == 0);
    // The cases need these forms translated natively / through the step hook as described above.
    macky::Pe64Image file;
    assert(file.LoadFromBytes(bytes));
    const std::string ex_text = macky::X64Lifter::Explain(file, {}, {kBase + kSelfStore, kBase + kStepWrite, kBase + kCallHook});
    assert(Contains(ex_text, "function 0x140001340..0x140001355 (.pdata): 5 instructions, native 5, step hook 0"));
    assert(Contains(ex_text, "function 0x140001380..0x14000139b (.pdata): 9 instructions, native 8, step hook 1"));

    constexpr uint32_t kRwx = 0x40, kRw = 0x04, kRx = 0x20;
    static const uint8_t nine = 9;
    struct Guest {
        macky::X64HybridExecutor ex;
        bool rewrite = false, unprotect = false, flush = false, throw_it = false; // what the hook at kHookSlot does
        uint32_t imm = 0;
        explicit Guest(const macky::Pe64Image& pe, const std::string& mod) {
            assert(ex.LoadPe(pe));
            std::string err;
            const bool ok = ex.LoadNativeModule(mod, err);
            if (!ok) std::cerr << err << "\n";
            assert(ok);
            const uint64_t tr = ex.AddImportTrampoline("test.dll", "RewriteCaller");
            assert(tr && ex.WriteU64(kBase + kHookSlot, tr));
            ex.RegisterImport("RewriteCaller", [this](macky::X64CpuState& cpu, macky::X64HybridExecutor& e) {
                uint32_t old = 0;
                if (throw_it) throw HostUnwind{};
                if (unprotect) assert(e.VirtualProtect(kBase + kCallHook, 1, kRwx, &old));
                if (rewrite) assert(e.WriteMem(kBase + imm, &nine, 1));
                if (flush) e.InvalidateNativeCode(kBase + imm, kBase + imm + 1); // what the NtFlushInstructionCache shim does
                cpu.gpr[macky::X64CpuState::RAX] = 0;
                return true;
            });
        }
        uint64_t Call(uint32_t fn, uint64_t arg = 0) { return ex.CallGuest(kBase + fn, {arg}); }
        uint32_t Swap(uint64_t va, uint32_t v) { return static_cast<uint32_t>(ex.CallGuest(kBase + kSwap, {va, v})); }
        void Protect(uint32_t prot) {
            uint32_t old = 0;
            assert(ex.VirtualProtect(kBase + kConst, 1, prot, &old));
        }
        macky::X64HybridExecutor::NativeStats Stats() const { return ex.GetNativeStats(); }
    };

    { // (a) Between entries, after VirtualProtect made the verified function's page writable.
        Guest g(file, mod);
        assert(g.Call(kConst) == 7 && g.Stats().verified == 1 && g.Stats().enters == 1);
        g.Protect(kRwx);
        assert(g.ex.WriteMem(kBase + kConstImm, &nine, 1));
        assert(g.Call(kConst) == 9);
        auto st = g.Stats();
        assert(st.enters == 1 && st.writable_mismatches == 1 && st.disabled == 0);
        g.Protect(kRx); // back to read-only: the changed function is disabled, still interpreted
        assert(g.Call(kConst) == 9);
        st = g.Stats();
        assert(st.enters == 1 && st.disabled == 1 && g.ex.NativeDisabledFunctions().size() == 1);
    }
    { // (a') Between entries on a page writable from the start (never verified, checked on every entry).
        Guest g(file, mod);
        g.Protect(kRw);
        assert(g.Call(kConst) == 7 && g.Stats().writable_enters == 1 && g.Stats().verified == 0);
        assert(g.ex.WriteMem(kBase + kConstImm, &nine, 1));
        assert(g.Call(kConst) == 9 && g.Stats().writable_mismatches == 1 && g.Stats().enters == 1);
    }
    for (const bool writable_first : {true, false}) {
        { // (b) Its own native store into its bytes while it runs.
            Guest g(file, mod);
            if (writable_first) g.Protect(kRwx);
            else {
                assert(g.Call(kSelfStore, 0) == 7 && g.Stats().verified == 1); // verified, then the page becomes writable
                g.Protect(kRwx);
            }
            assert(g.Call(kSelfStore, 1) == 9);
            const auto st = g.Stats();
            assert(st.own_writes == 1 && st.disabled == 0);
        }
        { // (c) An instruction the interpreter runs for it (rep stosb through the step hook) rewrites it.
            Guest g(file, mod);
            if (writable_first) g.Protect(kRwx);
            else {
                assert(g.Call(kStepWrite, 0) == 7 && g.Stats().verified == 1);
                g.Protect(kRwx);
            }
            assert(g.Call(kStepWrite, 1) == 9);
            const auto st = g.Stats();
            assert(st.stale_exits == 1 && st.step_hooks == 1);
        }
        { // (d) A callee (through the call hook) rewrites the caller's bytes after the call site.
            Guest g(file, mod);
            g.imm = kCallHookImm;
            if (writable_first) g.Protect(kRwx);
            else assert(g.Call(kCallHook) == 7 && g.Stats().verified == 1);
            g.rewrite = true;
            g.flush = !writable_first; // a read-only page is only rewritten behind VirtualProtect (case e) or flushed
            assert(g.Call(kCallHook) == 9);
            assert(g.Stats().stale_exits == 1);
        }
    }
    { // (e) A callee unprotects the verified caller's page (VirtualProtect) and rewrites it; the caller resumes.
        Guest g(file, mod);
        g.imm = kCallHookImm;
        assert(g.Call(kCallHook) == 7 && g.Stats().verified == 1);
        g.rewrite = g.unprotect = true;
        assert(g.Call(kCallHook) == 9);
        const auto st = g.Stats();
        assert(st.stale_exits == 1 && st.writable_mismatches >= 1);
    }
    { // A C++ exception from a hook (GuestResume / ThreadUnwind take this path) reaches the caller although the
      // module has no unwind table (macky_recomp links x64 modules with -no_compact_unwind): the hook holds it
      // until every native frame has returned and EnterNative rethrows it.
        Guest g(file, mod);
        assert(g.Call(kCallHook) == 7 && g.Stats().verified == 1);
        g.throw_it = true;
        bool caught = false;
        try {
            g.Call(kCallHook);
        } catch (const HostUnwind&) {
            caught = true;
        }
        assert(caught && g.Stats().enters == 2);
    }
    { // No false alarm: a hook that changes nothing leaves the native frame running.
        Guest g(file, mod);
        g.Protect(kRwx);
        assert(g.Call(kCallHook) == 7 && g.Call(kCallHook) == 7);
        assert(g.Stats().stale_exits == 0 && g.Stats().writable_enters == 2);
    }
    { // A thread parked inside a writable-page function: another thread's hooks compare only their own functions' bytes.
        Guest g(file, mod);
        g.Protect(kRwx);
        bool parked = false;
        uint64_t before = 0;
        g.ex.RegisterImport("RewriteCaller", [&](macky::X64CpuState& cpu, macky::X64HybridExecutor& e) {
            cpu.gpr[macky::X64CpuState::RAX] = 0;
            if (e.CurrentThread().index != 0) { // the worker never comes back
                parked = true;
                e.BlockCurrentThread([] { return false; }, true, 0, "parked");
                return true;
            }
            assert(e.CreateGuestThread(kBase + kCallHook, 0, {}));
            e.BlockCurrentThread([&] { return parked; }, true, 0, "worker");
            assert(parked);
            before = e.GetNativeStats().rehashes;
            return true;
        });
        const auto r = g.ex.Run(kBase + kCallHook, 100000);
        assert(r.reason == macky::X64StopReason::Returned && g.Stats().rehashes == before + 1);
    }
    { // A switch jumps to its cases inside the function: no executor call, same result and steps as the interpreter.
        Guest g(file, mod);
        macky::X64HybridExecutor plain;
        assert(plain.LoadPe(file));
        g.ex.CallGuest(kBase + kSwitch, {9});
        plain.CallGuest(kBase + kSwitch, {9});
        const uint64_t hooks = g.Stats().call_hooks;
        const int want[] = {11, 22, 33, 22, 11, 33, 33};
        for (uint64_t i = 0; i < 7; ++i) {
            assert(static_cast<int>(g.ex.CallGuest(kBase + kSwitch, {i})) == want[i]);
            assert(static_cast<int>(plain.CallGuest(kBase + kSwitch, {i})) == want[i]);
            assert(g.ex.StepsExecuted() == plain.StepsExecuted());
        }
        assert(g.Stats().call_hooks == hooks);
    }
    { // The same for a switch bounded by a mask and for one whose bound and base are out of sight.
        Guest g(file, mod);
        macky::X64HybridExecutor plain;
        assert(plain.LoadPe(file));
        g.ex.CallGuest(kBase + kSwitchMask, {0});
        g.ex.CallGuest(kBase + kSwitchFar, {0, kBase});
        const auto before = g.Stats();
        for (uint64_t i = 0; i < 8; ++i) assert(static_cast<uint64_t>(g.ex.CallGuest(kBase + kSwitchMask, {i})) == 1 + (i & 3));
        for (uint64_t i = 0; i < 2; ++i) assert(static_cast<uint64_t>(g.ex.CallGuest(kBase + kSwitchFar, {i, kBase})) == 5 + i);
        for (uint64_t i = 0; i < 2; ++i) assert(static_cast<uint64_t>(plain.CallGuest(kBase + kSwitchFar, {i, kBase})) == 5 + i);
        const auto after = g.Stats();
        assert(after.call_hooks == before.call_hooks && after.interp_steps == before.interp_steps);
    }
    { // An indirect call into verified code goes straight in: same result and steps as the interpreter, and a callee
      // whose bytes change afterwards is not called that way again.
        Guest g(file, mod);
        macky::X64HybridExecutor plain;
        assert(plain.LoadPe(file));
        for (auto* ex : {&g.ex, &plain}) assert(ex->WriteU64(kBase + kHookSlot, kBase + kSelfStore));
        for (int i = 0; i < 1000; ++i) { // past the 4096-step event several times
            assert(g.Call(kCallHook) == 7 && plain.CallGuest(kBase + kCallHook, {0}) == 7);
            assert(g.ex.StepsExecuted() == plain.StepsExecuted());
        }
        const uint64_t direct = g.Stats().direct_calls;
        assert(direct > 900 && g.ex.Cpu().gpr[macky::X64CpuState::RSP] == plain.Cpu().gpr[macky::X64CpuState::RSP]);
        assert(g.ex.WriteMem(kBase + kSelfStoreImm, &nine, 1));
        g.ex.InvalidateNativeCode(kBase + kSelfStore, kBase + kSelfStore + 0x15);
        assert(g.ex.CallGuest(kBase + kSelfStore, {0}) == 9 && g.Call(kCallHook) == 7 && g.Stats().direct_calls == direct);
    }
    using E = macky::X64HybridExecutor;
    { // Memory windows live across entries and hooks: after the first pass over 32 MiB apart, no more region walks.
        Guest g(file, mod);
        constexpr uint32_t kMiB = 1u << 20, kSpots = 32;
        const uint64_t mem = g.ex.VirtualAlloc(0, kSpots * uint64_t(kMiB), E::kMemReserve | E::kMemCommit, kRw);
        assert(mem);
        for (uint32_t i = 0; i < kSpots; ++i) assert(g.Swap(mem + i * uint64_t(kMiB) + 8, i + 1) == 0);
        const uint64_t walks = g.Stats().window_walks, hooks = g.Stats().translates;
        for (uint32_t pass = 1; pass < 50; ++pass)
            for (uint32_t i = 0; i < kSpots; ++i) assert(g.Swap(mem + i * uint64_t(kMiB) + 8, i + 1 + pass) == i + pass);
        assert(g.Stats().window_walks == walks);
        assert(g.Stats().translates == hooks); // nor does the translated code ask the executor: it has all of them at hand
        // The end of a window, where the inline check gives up, and an access across two of them.
        for (uint64_t at = kMiB - 40; at <= kMiB; ++at) {
            const uint32_t v = 0xA5000000u + static_cast<uint32_t>(at);
            uint32_t got = 0;
            assert(g.Swap(mem + at, v) == (at == kMiB - 40 ? 0u : (v - 1) >> 8) && g.ex.ReadU32(mem + at, got) && got == v);
        }
    }
    { // ... until a page is guarded: the next access raises (nobody handles it here), and its neighbours still work.
        Guest g(file, mod);
        const uint64_t mem = g.ex.VirtualAlloc(0, 0x10000, E::kMemReserve | E::kMemCommit, kRw);
        assert(g.Swap(mem + 0x3000, 1) == 0 && g.Swap(mem + 0x3000, 2) == 1);
        uint32_t old = 0;
        assert(g.ex.VirtualProtect(mem + 0x3000, 0x1000, kRw | E::kPageGuard, &old));
        assert(g.Swap(mem + 0x2FFC, 5) == 0 && g.Swap(mem + 0x4000, 6) == 0 && !g.ex.GuestCallFailed());
        g.Swap(mem + 0x3000, 3);
        assert(g.ex.GuestCallFailed());
        uint32_t kept = 0;
        assert(g.ex.ReadU32(mem + 0x3000, kept) && kept == 2);
    }
    { // ... until its segment goes away.
        Guest g(file, mod);
        constexpr uint64_t kFar = 0x300000000ull;
        assert(g.ex.MapRegion(kFar, 0x10000, "far") && g.Swap(kFar, 1) == 0 && g.Swap(kFar, 2) == 1);
        assert(g.Swap(kFar + 0xFFFC, 7) == 0 && g.Swap(kFar + 0xFFFC, 8) == 7 && !g.ex.GuestCallFailed());
        g.Swap(kFar + 0xFFFE, 9); // two of its bytes are past the segment
        assert(g.ex.GuestCallFailed());
        assert(g.ex.Memory().Unmap(kFar));
        g.Swap(kFar, 3);
        assert(g.ex.GuestCallFailed());
    }
    { // ... until watched pages are reset: every page's first write after a reset is recorded, next to plain memory too.
        Guest g(file, mod);
        const uint64_t plain = g.ex.VirtualAlloc(0, 0x10000, E::kMemReserve | E::kMemCommit, kRw);
        const uint64_t ww = g.ex.VirtualAlloc(0, 0x10000, E::kMemReserve | E::kMemCommit | E::kMemWriteWatch, kRw);
        const uint64_t after = g.ex.VirtualAlloc(0, 0x10000, E::kMemReserve | E::kMemCommit, kRw);
        assert(plain && ww == plain + 0x10000 && after == ww + 0x10000);
        auto dirty = [&](bool reset) { return g.ex.GetWriteWatch(ww, 0x10000, 16, reset); };
        assert(g.Swap(plain + 0xFFFC, 1) == 0 && g.Swap(after, 1) == 0 && dirty(false).empty());
        assert(g.Swap(ww + 0x2000, 1) == 0 && g.Swap(ww + 0x2000, 2) == 1 && g.Swap(ww + 0x3000, 1) == 0);
        assert((dirty(true) == std::vector<uint64_t>{ww + 0x2000, ww + 0x3000}));
        assert(g.Swap(plain + 0xFFFC, 2) == 1 && g.Swap(after, 2) == 1 && dirty(false).empty());
        assert(g.Swap(ww + 0x3000, 2) == 1 && (dirty(false) == std::vector<uint64_t>{ww + 0x3000}));
        g.ex.ResetWriteWatch(ww, 0x10000);
        assert(g.Swap(ww + 0x3000, 3) == 2 && dirty(false).size() == 1);
        const uint64_t walks = g.Stats().window_walks; // a page already recorded is plain memory
        for (uint32_t i = 3; i < 40; ++i) assert(g.Swap(ww + 0x3000, i + 1) == i);
        assert(g.Stats().window_walks == walks);
    }
    { // Two MiB that share a slot of the table stay at hand together, and both go when their memory does.
        Guest g(file, mod);
        constexpr uint64_t kA = 0x300000000ull, kB = 0x1501600000ull; // (va >> 20 ^ va >> 32) & 4095 is 3 for both
        assert(g.ex.VirtualAlloc(kA, 0x100000, E::kMemReserve | E::kMemCommit, kRw) == kA && g.ex.VirtualAlloc(kB, 0x100000, E::kMemReserve | E::kMemCommit, kRw) == kB);
        assert(g.Swap(kA, 1) == 0 && g.Swap(kB, 1) == 0 && g.Swap(kA, 2) == 1);
        const uint64_t walks = g.Stats().window_walks, hooks = g.Stats().translates;
        for (uint32_t i = 2; i < 40; ++i) assert(g.Swap(kB, i) == i - 1 && g.Swap(kA, i + 1) == i);
        assert(g.Stats().window_walks == walks && g.Stats().translates > hooks); // they do share it
        assert(g.ex.VirtualFree(kB, 0, E::kMemRelease)); // the one in second place
        assert(g.Swap(kA, 50) == 40);
        g.Swap(kB, 1);
        assert(g.ex.GuestCallFailed());
    }
    { // Taking memory away drops the windows over it and no others.
        Guest g(file, mod);
        constexpr uint64_t kFar = 0x300000000ull, kSize = 0x200000;
        const uint64_t keep = g.ex.VirtualAlloc(0, 0x10000, E::kMemReserve | E::kMemCommit, kRw);
        const uint64_t ww = g.ex.VirtualAlloc(0, 0x200000, E::kMemReserve | E::kMemCommit | E::kMemWriteWatch, kRw);
        const uint64_t far = g.ex.VirtualAlloc(kFar, kSize, E::kMemReserve | E::kMemCommit, kRw); // owns its segment
        assert(keep && ww && far == kFar);
        assert(g.Swap(keep, 1) == 0 && g.Swap(ww + 0x100000, 1) == 0 && g.Swap(far, 1) == 0 && g.Swap(far + 0x100000, 1) == 0);
        const uint64_t flushes = g.Stats().window_flushes, walks = g.Stats().window_walks;
        g.ex.ResetWriteWatch(ww, 0x200000);
        assert(g.ex.VirtualFree(far, 0, E::kMemRelease));
        assert(g.Swap(keep, 2) == 1 && g.Stats().window_walks == walks && g.Stats().window_flushes == flushes);
        assert(g.Swap(ww + 0x100000, 2) == 1 && g.ex.GetWriteWatch(ww, 0x200000, 16, false).size() == 1);
        g.Swap(far + 0x100000, 2);
        assert(g.ex.GuestCallFailed());
    }
    std::filesystem::remove_all(dir);
    std::cout << "[x64_lifter_roots] stale native code never runs after a rewrite OK" << std::endl;
}
} // namespace

// The capture ends by itself only after the milestone and once nothing new appears; cut short it leaves no file.
void TestCodeCapture() {
    using namespace std::chrono_literals;
    const auto t0 = std::chrono::steady_clock::time_point{} + 1h;
    macky::CaptureProgress rule({10s, 0.01, 100});
    assert(!rule.Look(t0, 5000, false) && !rule.Look(t0 + 60s, 5000, false));   // quiet, but the game is not there yet
    assert(!rule.Look(t0 + 61s, 5000, true) && !rule.Look(t0 + 70s, 5000, true));
    assert(!rule.Look(t0 + 72s, 9000, true));                                    // more code: it counts again
    assert(!rule.Look(t0 + 80s, 9050, true) && rule.Look(t0 + 82s, 9010, true)); // small changes are its normal life
    macky::CaptureProgress nothing({10s, 0.01, 100});
    assert(!nothing.Look(t0, 3, true) && !nothing.Look(t0 + 60s, 3, true));      // nothing was decrypted

    std::vector<uint8_t> bytes = BuildPe();
    bytes[TextOff(kEntry)] = 0xEB, bytes[TextOff(kEntry) + 1] = 0xFE;  // jmp self: a game that never ends
    macky::Pe64Image file;
    assert(file.LoadFromBytes(bytes));
    const std::string path = (std::filesystem::temp_directory_path() / ("x64_capture_" + std::to_string(getpid()) + ".snap")).string();
    const auto run = [&](bool milestone, bool stop, uint64_t steps, std::string* why) {
        macky::X64HybridExecutor ex;
        assert(ex.LoadPe(file));
        assert(ex.WriteMem(kBase + kEncrypted, kDecrypted, sizeof kDecrypted));
        assert(ex.ChangedCodeBytes(file) == sizeof kDecrypted);
        std::atomic<int> looks{0};
        macky::X64CodeCapture::Options o;
        o.path = path;
        o.rule = {100ms, 0.0, 1};
        o.every = 20ms;
        o.on_look = [&](uint64_t n, bool) { looks += n == sizeof kDecrypted; };
        o.stop = [&] { return stop && looks > 2; };
        macky::X64CodeCapture capture(ex, file, o);
        if (milestone) capture.Milestone();
        ex.RunFromEntry(steps);
        return capture.Finish(why);
    };
    std::string why;
    assert(!run(false, true, UINT64_MAX / 2, &why) && why == "stopped" && !std::filesystem::exists(path));
    assert(!run(true, false, 1000, &why) && why == "incomplete" && !std::filesystem::exists(path));  // the game ended first
    assert(run(true, false, UINT64_MAX / 2, &why));
    macky::ImageSnapshot snap;
    assert(macky::ReadImageSnapshot(path, &snap) && snap.ranges.size() == 1 && snap.ranges[0].bytes.size() == sizeof kDecrypted);
    std::filesystem::remove(path);

    // CaptureLogProgress: monotonic 0..98 from `[capture]` log lines and incremental file polling.
    {
        macky::CaptureLogProgress p({1000, 20.0});
        assert(p.percent() == 0);
        // Ignored lines (noise, written summary, 0 bytes).
        assert(!p.FeedLine("random log noise") && p.percent() == 0);
        assert(!p.FeedLine("[capture] /tmp/snapshot: written") && p.percent() == 0);
        assert(!p.FeedLine("[capture] 2 s: 0 bytes") && p.percent() == 0);
        // Monotonic 1..80 by bytes.
        assert(p.FeedLine("[capture] 4 s: 1 bytes") && p.percent() == 1);
        assert(p.FeedLine("[capture] 6 s: 500 bytes") && p.percent() == 40);
        assert(!p.FeedLine("[capture] 8 s: 250 bytes") && p.percent() == 40);  // never goes backwards
        // Jump to 80 on `, drawn` and advance 80..98 during settle.
        assert(p.FeedLine("[capture] 10 s: 600 bytes, drawn") && p.percent() == 80);
        assert(p.FeedLine("[capture] 20 s: 600 bytes, drawn") && p.percent() == 89);
        assert(p.FeedLine("[capture] 30 s: 600 bytes, drawn") && p.percent() == 98);
        assert(!p.FeedLine("[capture] 40 s: 600 bytes, drawn") && p.percent() == 98);
        assert(!p.FeedLine("[capture] 42 s: 100 bytes") && p.percent() == 98);

        // Incremental polling on a temp file, including partial lines without trailing newline.
        const std::string log_path = (std::filesystem::temp_directory_path() / ("x64_capture_log_" + std::to_string(getpid()) + ".log")).string();
        std::filesystem::remove(log_path);
        macky::CaptureLogProgress fp({1000, 20.0});
        assert(!fp.PollFile(log_path) && fp.percent() == 0);
        {
            std::ofstream out(log_path, std::ios::binary);
            out << "starting game...\n[capture] 2 s: 250 bytes";  // partial line
        }
        assert(!fp.PollFile(log_path) && fp.percent() == 0);
        {
            std::ofstream out(log_path, std::ios::binary | std::ios::app);
            out << "\n[capture] 4 s: 500 bytes\n";
        }
        assert(fp.PollFile(log_path) && fp.percent() == 40);
        assert(!fp.PollFile(log_path) && fp.percent() == 40);  // no new lines
        {
            std::ofstream out(log_path, std::ios::binary | std::ios::app);
            out << "[capture] 6 s: 500 bytes, drawn\n[capture] 16 s: 500 bytes, drawn\n[capture] /path: written\n";
        }
        assert(fp.PollFile(log_path) && fp.percent() == 89);
        std::filesystem::remove(log_path);
    }
    std::cout << "[x64_lifter_roots] code capture OK" << std::endl;
}

int main(int argc, char** argv) {
    TestRelocRoots();
    TestCodeCapture();
    TestCodeImage();
    TestSnapshotFile();
    TestChangedCodeSnapshot();
    if (argc > 1) TestExplainCli(argv[1]);
    if (argc > 1) TestStaleNativeCode(argv[1]);
    std::cout << "[x64_lifter_roots] all passed" << std::endl;
    return 0;
}
