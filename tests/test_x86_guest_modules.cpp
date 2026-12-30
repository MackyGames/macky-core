// Guest modules of the x86 executor, on synthetic PE32 images built here (no game file):
//  1. Real DLLs from disk: relocation when the preferred base is taken, imports from the shims and from
//     another guest DLL (by name and by ordinal), exports by name and ordinal, implicit TLS + callback,
//     DllMain order (dependencies first), static imports of the exe bound before its entry point.
//  2. GetModuleHandle fidelity: NULL + ERROR_MOD_NOT_FOUND for a module nobody loaded; the exe, shimmed
//     system DLLs and loaded guest DLLs keep their handles; GetModuleFileName / GetModuleHandleEx.
//  3. Host modules (RegisterHostModule) and steamclient.dll over a simulated Steam client: cdecl exports,
//     __thiscall interface thunks, CSteamID through MSVC's hidden pointer, 64-bit arguments, callbacks,
//     an untranslated method stopping the run, Valve-image mode with detoured exports, registry + pid probe.
//  4. Decrypted-code snapshots: written at the first import from rewritten .text, read back, laid over a PE.
//  5. A module the exe maps by hand in VirtualAlloc memory (what SteamStub does with its DRM): translated with
//     macky_recomp in the same run, checked against the live code, dropped at MEM_RELEASE, reused next time.
#include "macky/image_snapshot.hpp"
#include "macky/pe_loader.hpp"
#include "macky/prepare.hpp"
#include "macky/steam_bridge/steamclient_x86.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_hybrid.hpp"
#include "macky/x86_lifter.hpp"

#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// ---- A tiny PE32 image builder: file layout == memory layout (alignment 0x1000), one RWX section. ----
struct Image {
    uint32_t base = 0;
    bool dll = false;
    uint32_t entry_rva = 0;
    std::vector<uint8_t> m;
    std::vector<uint32_t> relocs; // RVAs of absolute VAs inside the image
    uint32_t dirs[16][2]{};
    explicit Image(uint32_t b, bool is_dll, uint32_t size = 0x6000) : base(b), dll(is_dll), m(size, 0) {}

    uint32_t va(uint32_t rva) const { return base + rva; }
    void u8(uint32_t rva, uint8_t v) { m[rva] = v; }
    void u16(uint32_t rva, uint16_t v) { std::memcpy(&m[rva], &v, 2); }
    void u32(uint32_t rva, uint32_t v) { std::memcpy(&m[rva], &v, 4); }
    void str(uint32_t rva, const std::string& s) { std::memcpy(&m[rva], s.c_str(), s.size() + 1); }
    void abs32(uint32_t rva, uint32_t target_rva) { u32(rva, va(target_rva)); relocs.push_back(rva); }

    // Code emitter at a cursor.
    struct Code {
        Image& img;
        uint32_t at;
        void b(std::initializer_list<uint8_t> bytes) { for (uint8_t x : bytes) img.m[at++] = x; }
        void d(uint32_t v) { img.u32(at, v); at += 4; }
        void abs(uint32_t target_rva) { img.abs32(at, target_rva); at += 4; } // relocated absolute address
        void absva(uint32_t target_va) { img.u32(at, target_va); at += 4; }  // fixed VA (exe at its base)
    };
    Code code(uint32_t rva) { return Code{*this, rva}; }

    // Imports: {dll -> [(name, ordinal)]}; returns IAT RVA per "dll!name" or "dll#ord".
    std::map<std::string, uint32_t> imports(uint32_t rva, const std::vector<std::pair<std::string, std::vector<std::pair<std::string, uint16_t>>>>& list) {
        std::map<std::string, uint32_t> iat;
        const uint32_t desc = rva;
        uint32_t cur = desc + 20u * static_cast<uint32_t>(list.size() + 1);
        std::vector<uint32_t> ilt_rva(list.size()), iat_rva(list.size()), name_rva(list.size());
        for (size_t i = 0; i < list.size(); ++i) {
            const size_t n = list[i].second.size() + 1;
            ilt_rva[i] = cur; cur += static_cast<uint32_t>(n * 4);
            iat_rva[i] = cur; cur += static_cast<uint32_t>(n * 4);
        }
        for (size_t i = 0; i < list.size(); ++i) {
            name_rva[i] = cur; str(cur, list[i].first); cur += static_cast<uint32_t>(list[i].first.size() + 2) & ~1u;
            for (size_t k = 0; k < list[i].second.size(); ++k) {
                const auto& [fn, ord] = list[i].second[k];
                uint32_t thunk = 0;
                if (fn.empty()) {
                    thunk = 0x80000000u | ord;
                    iat[list[i].first + "#" + std::to_string(ord)] = iat_rva[i] + 4u * static_cast<uint32_t>(k);
                } else {
                    thunk = cur;
                    str(cur + 2, fn);
                    cur += static_cast<uint32_t>(2 + fn.size() + 2) & ~1u;
                    iat[list[i].first + "!" + fn] = iat_rva[i] + 4u * static_cast<uint32_t>(k);
                }
                u32(ilt_rva[i] + 4u * static_cast<uint32_t>(k), thunk);
                u32(iat_rva[i] + 4u * static_cast<uint32_t>(k), thunk);
            }
            u32(desc + 20u * static_cast<uint32_t>(i) + 0, ilt_rva[i]);
            u32(desc + 20u * static_cast<uint32_t>(i) + 12, name_rva[i]);
            u32(desc + 20u * static_cast<uint32_t>(i) + 16, iat_rva[i]);
        }
        dirs[1][0] = desc;
        dirs[1][1] = 20u * static_cast<uint32_t>(list.size() + 1);
        return iat;
    }

    // Exports: (name or "" for ordinal-only, ordinal, rva); ordinal base 1.
    void exports(uint32_t rva, const std::string& dll_name, const std::vector<std::tuple<std::string, uint16_t, uint32_t>>& list) {
        uint16_t max_ord = 0;
        for (const auto& e : list) max_ord = std::max(max_ord, std::get<1>(e));
        std::vector<std::pair<std::string, uint16_t>> named;
        for (const auto& e : list) if (!std::get<0>(e).empty()) named.push_back({std::get<0>(e), std::get<1>(e)});
        std::sort(named.begin(), named.end());
        const uint32_t funcs = rva + 40, names = funcs + 4u * max_ord, ords = names + 4u * static_cast<uint32_t>(named.size());
        uint32_t s = ords + 2u * static_cast<uint32_t>(named.size()) + 2;
        const uint32_t dll_str = s; str(s, dll_name); s += static_cast<uint32_t>(dll_name.size()) + 1;
        for (const auto& e : list) u32(funcs + 4u * (std::get<1>(e) - 1u), std::get<2>(e));
        for (size_t i = 0; i < named.size(); ++i) {
            u32(names + 4u * static_cast<uint32_t>(i), s);
            str(s, named[i].first);
            s += static_cast<uint32_t>(named[i].first.size()) + 1;
            u16(ords + 2u * static_cast<uint32_t>(i), static_cast<uint16_t>(named[i].second - 1u));
        }
        u32(rva + 12, dll_str);
        u32(rva + 16, 1);
        u32(rva + 20, max_ord);
        u32(rva + 24, static_cast<uint32_t>(named.size()));
        u32(rva + 28, funcs);
        u32(rva + 32, names);
        u32(rva + 36, ords);
        dirs[0][0] = rva;
        dirs[0][1] = s - rva;
    }

    void reloc_dir(uint32_t rva) { // one block per page
        std::map<uint32_t, std::vector<uint16_t>> pages;
        for (uint32_t r : relocs) pages[r & ~0xFFFu].push_back(static_cast<uint16_t>(0x3000u | (r & 0xFFFu)));
        uint32_t cur = rva;
        for (auto& [page, entries] : pages) {
            if (entries.size() % 2) entries.push_back(0);
            const uint32_t size = 8u + 2u * static_cast<uint32_t>(entries.size());
            u32(cur, page);
            u32(cur + 4, size);
            for (size_t i = 0; i < entries.size(); ++i) u16(cur + 8 + 2u * static_cast<uint32_t>(i), entries[i]);
            cur += size;
        }
        dirs[5][0] = rva;
        dirs[5][1] = cur - rva;
    }

    std::vector<uint8_t> file() const {
        std::vector<uint8_t> f = m;
        auto w16 = [&](uint32_t o, uint16_t v) { std::memcpy(&f[o], &v, 2); };
        auto w32 = [&](uint32_t o, uint32_t v) { std::memcpy(&f[o], &v, 4); };
        std::memset(f.data(), 0, 0x400);
        w16(0, 0x5A4D);
        w32(0x3C, 0x80);
        w32(0x80, 0x00004550);
        w16(0x84, 0x014C);
        w16(0x86, 1);
        w16(0x94, 0xE0);
        w16(0x96, dll ? 0x2102 : 0x0102);
        const uint32_t o = 0x98;
        w16(o, 0x010B);
        w32(o + 16, entry_rva);
        w32(o + 28, base);
        w32(o + 32, 0x1000);
        w32(o + 36, 0x1000);
        w32(o + 56, static_cast<uint32_t>(m.size()));
        w32(o + 60, 0x1000);
        w32(o + 92, 16);
        for (int i = 0; i < 16; ++i) { w32(o + 96 + 8 * i, dirs[i][0]); w32(o + 100 + 8 * i, dirs[i][1]); }
        const uint32_t sh = o + 0xE0;
        std::memcpy(&f[sh], ".text", 5);
        w32(sh + 8, static_cast<uint32_t>(m.size()) - 0x1000);
        w32(sh + 12, 0x1000);
        w32(sh + 16, static_cast<uint32_t>(m.size()) - 0x1000);
        w32(sh + 20, 0x1000);
        w32(sh + 36, 0xE0000060u);
        return f;
    }
};

void WriteFile(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// depdll.dll: preferred base 0x20000000 (free). Exports Mul3 (stdcall x*3) and ordinal 2 (x*2, no name).
// DllMain stores reason+1 at its data 0x3000 and bumps the init counter at 0x3004.
Image BuildDepDll() {
    Image d(0x20000000u, true);
    auto mul3 = d.code(0x1000);               // mov eax,[esp+4]; lea eax,[eax+eax*2]; ret 4
    mul3.b({0x8B, 0x44, 0x24, 0x04, 0x8D, 0x04, 0x40, 0xC2, 0x04, 0x00});
    auto twice = d.code(0x1020);              // mov eax,[esp+4]; add eax,eax; ret 4
    twice.b({0x8B, 0x44, 0x24, 0x04, 0x01, 0xC0, 0xC2, 0x04, 0x00});
    auto main = d.code(0x1040);               // DllMain
    main.b({0x8B, 0x44, 0x24, 0x08, 0x40, 0xA3}); main.abs(0x3000);       // mov eax,[esp+8]; inc eax; mov [g_reason],eax
    main.b({0xFF, 0x05}); main.abs(0x3004);                              // inc dword [g_inits]
    main.b({0xB8, 0x01, 0x00, 0x00, 0x00, 0xC2, 0x0C, 0x00});           // mov eax,1; ret 12
    d.entry_rva = 0x1040;
    d.exports(0x2000, "depdll.dll", {{"Mul3", 1, 0x1000}, {"", 2, 0x1020}});
    d.reloc_dir(0x5000);
    return d;
}

// relocdll.dll: preferred base 0x00400000 (the exe's: must relocate). Imports GetTickCount (shim), depdll!Mul3
// and depdll#2. Exports AddOne (x + 1 + g_bias), ordinal 7 "Seven" (no name), CallDep (Mul3(5) + Twice(4)).
// TLS: template 0xCAFEBABE, callback stores its reason at 0x3008. DllMain stores reason (0x3000), hinst
// (0x3004), and the TLS index it was given (0x300C), and checks the callback ran first (0x3010 = 1).
Image BuildRelocDll() {
    Image d(0x00400000u, true);
    const auto iat = d.imports(0x4000, {{"KERNEL32.dll", {{"GetTickCount", 0}}}, {"depdll.dll", {{"Mul3", 0}, {"", 2}}}});
    d.u32(0x3100, 100);                                                   // g_bias
    auto add1 = d.code(0x1000);                                           // AddOne
    add1.b({0x8B, 0x44, 0x24, 0x04, 0x40, 0x03, 0x05}); add1.abs(0x3100); // mov eax,[esp+4]; inc eax; add eax,[g_bias]
    add1.b({0xC2, 0x04, 0x00});
    auto seven = d.code(0x1020);
    seven.b({0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
    auto call_dep = d.code(0x1040);                                       // CallDep
    call_dep.b({0x6A, 0x05, 0xFF, 0x15}); call_dep.abs(iat.at("depdll.dll!Mul3"));       // push 5; call [Mul3]
    call_dep.b({0x50, 0x6A, 0x04, 0xFF, 0x15}); call_dep.abs(iat.at("depdll.dll#2"));    // push eax; push 4; call [#2]
    call_dep.b({0x59, 0x01, 0xC8, 0xC3});                                 // pop ecx; add eax,ecx; ret
    auto tls_cb = d.code(0x1080);                                         // TLS callback
    tls_cb.b({0x8B, 0x44, 0x24, 0x08, 0xA3}); tls_cb.abs(0x3008);         // mov eax,[esp+8]; mov [g_tls_reason],eax
    tls_cb.b({0xC7, 0x05}); tls_cb.abs(0x3010); tls_cb.d(1);              // mov dword [g_cb_first],1
    tls_cb.b({0xC2, 0x0C, 0x00});
    auto main = d.code(0x10C0);                                           // DllMain
    main.b({0x8B, 0x44, 0x24, 0x08, 0xA3}); main.abs(0x3000);             // reason
    main.b({0x8B, 0x44, 0x24, 0x04, 0xA3}); main.abs(0x3004);             // hinst
    main.b({0xA1}); main.abs(0x3020);                                     // mov eax,[_tls_index]
    main.b({0xA3}); main.abs(0x300C);
    main.b({0xFF, 0x15}); main.abs(iat.at("KERNEL32.dll!GetTickCount")); // call [GetTickCount]
    main.b({0xA3}); main.abs(0x3014);
    main.b({0xB8, 0x01, 0x00, 0x00, 0x00, 0xC2, 0x0C, 0x00});
    d.entry_rva = 0x10C0;
    // TLS directory at 0x3200: StartRaw, EndRaw, AddressOfIndex, AddressOfCallBacks, SizeOfZeroFill, Characteristics
    d.u32(0x3300, 0xCAFEBABEu);
    d.abs32(0x3200, 0x3300);
    d.abs32(0x3204, 0x3304);
    d.abs32(0x3208, 0x3020);
    d.abs32(0x320C, 0x3280);
    d.u32(0x3210, 12);
    d.abs32(0x3280, 0x1080); // callbacks: {cb, 0}
    d.dirs[9][0] = 0x3200;
    d.dirs[9][1] = 24;
    d.exports(0x2000, "relocdll.dll", {{"AddOne", 1, 0x1000}, {"", 7, 0x1020}, {"CallDep", 2, 0x1040}});
    d.reloc_dir(0x5000);
    return d;
}

uint32_t ReadU32(macky::X86HybridExecutor& ex, uint32_t va) {
    uint32_t v = 0;
    assert(ex.ReadGuestU32(va, v));
    return v;
}

struct Sandbox {
    fs::path root;
    Sandbox() {
        root = fs::temp_directory_path() / ("macky_guest_modules_" + std::to_string(getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "game");
        macky::Win32Vfs::Instance().SetGameRoot(root.string());
        macky::Win32Vfs::Instance().ClearCache();
    }
    ~Sandbox() { std::error_code ec; fs::remove_all(root, ec); }
};

// ---- 1 + 2: LoadLibrary of real DLLs, GetModuleHandle -------------------------------------------------
void TestRuntimeLoad() {
    Sandbox sb;
    WriteFile(sb.root / "game" / "relocdll.dll", BuildRelocDll().file());
    WriteFile(sb.root / "game" / "depdll.dll", BuildDepDll().file());

    Image exe(0x00400000u, false);
    const auto iat = exe.imports(0x4000, {{"KERNEL32.dll", {{"LoadLibraryA", 0}, {"GetProcAddress", 0}, {"GetModuleHandleA", 0}, {"GetLastError", 0}, {"GetModuleFileNameA", 0}, {"GetModuleHandleExA", 0}}}});
    auto I = [&](const char* fn) { return exe.va(iat.at(std::string("KERNEL32.dll!") + fn)); };
    exe.str(0x3000, "RELOCDLL.DLL");
    exe.str(0x3020, "AddOne");
    exe.str(0x3030, "CallDep");
    exe.str(0x3040, "nothere.dll");
    exe.str(0x3050, "depdll");
    exe.str(0x3060, "kernel32.dll");
    exe.str(0x3070, "Missing");
    const uint32_t out = 0x00403800u;
    auto c = exe.code(0x1000);
    c.b({0x56});                                                           // push esi
    c.b({0x68}); c.absva(exe.va(0x3000)); c.b({0xFF, 0x15}); c.absva(I("LoadLibraryA"));
    c.b({0x8B, 0xF0, 0x89, 0x35}); c.absva(out + 0x00);                     // mov esi,eax; mov [out],esi
    c.b({0x68}); c.absva(exe.va(0x3020)); c.b({0x56, 0xFF, 0x15}); c.absva(I("GetProcAddress"));
    c.b({0x6A, 0x29, 0xFF, 0xD0, 0xA3}); c.absva(out + 0x04);               // AddOne(41)
    c.b({0x6A, 0x07, 0x56, 0xFF, 0x15}); c.absva(I("GetProcAddress"));      // GetProcAddress(h, 7)
    c.b({0xFF, 0xD0, 0xA3}); c.absva(out + 0x08);
    c.b({0x68}); c.absva(exe.va(0x3030)); c.b({0x56, 0xFF, 0x15}); c.absva(I("GetProcAddress"));
    c.b({0xFF, 0xD0, 0xA3}); c.absva(out + 0x0C);                           // CallDep()
    c.b({0x68}); c.absva(exe.va(0x3040)); c.b({0xFF, 0x15}); c.absva(I("GetModuleHandleA"));
    c.b({0xA3}); c.absva(out + 0x10);
    c.b({0xFF, 0x15}); c.absva(I("GetLastError")); c.b({0xA3}); c.absva(out + 0x14);
    c.b({0x68}); c.absva(exe.va(0x3050)); c.b({0xFF, 0x15}); c.absva(I("GetModuleHandleA"));
    c.b({0xA3}); c.absva(out + 0x18);
    c.b({0x68}); c.absva(exe.va(0x3060)); c.b({0xFF, 0x15}); c.absva(I("GetModuleHandleA"));
    c.b({0xA3}); c.absva(out + 0x1C);
    c.b({0x6A, 0x00, 0xFF, 0x15}); c.absva(I("GetModuleHandleA")); c.b({0xA3}); c.absva(out + 0x20);
    c.b({0x68}); c.absva(exe.va(0x3070)); c.b({0x56, 0xFF, 0x15}); c.absva(I("GetProcAddress"));
    c.b({0xA3}); c.absva(out + 0x24);                                      // GetProcAddress(h, "Missing")
    c.b({0x68, 0x00, 0x01, 0x00, 0x00, 0x68}); c.absva(out + 0x100); c.b({0x56, 0xFF, 0x15}); c.absva(I("GetModuleFileNameA"));
    c.b({0x68}); c.absva(out + 0x28); c.b({0xA1}); c.absva(out + 0x00); c.b({0x83, 0xC0, 0x10, 0x50, 0x6A, 0x04, 0xFF, 0x15});
    c.absva(I("GetModuleHandleExA"));                                       // GetModuleHandleExA(FROM_ADDRESS, h+0x10, &out)
    c.b({0x8B, 0xC6, 0x5E, 0xC3});                                         // mov eax,esi; pop esi; ret
    exe.entry_rva = 0x1000;

    macky::PeImage pe;
    assert(pe.LoadFromBytes(exe.file()));
    macky::X86HybridExecutor ex;
    ex.SetGuestModulePath("C:\\game\\test.exe");
    assert(ex.LoadPe(pe));
    ex.SetGameDllLoading(true);
    const auto r = ex.RunFromEntry(2000000);
    if (!r.halted_cleanly) std::printf("run: %s\n", r.error.c_str());
    assert(r.halted_cleanly);

    const auto* a = ex.FindGuestModule("relocdll");
    const auto* b = ex.FindGuestModule("DEPDLL.dll");
    assert(a && b);
    assert(a->base != 0x00400000u && r.exit_eax == a->base);        // relocated away from the exe
    assert(b->base == 0x20000000u);                                 // its home was free
    const uint32_t out_va = 0x00403800u;
    assert(ReadU32(ex, out_va + 0x00) == a->base);
    assert(ReadU32(ex, out_va + 0x04) == 142u);                     // AddOne(41) = 41 + 1 + g_bias (relocated data)
    assert(ReadU32(ex, out_va + 0x08) == 7u);                       // ordinal-only export
    assert(ReadU32(ex, out_va + 0x0C) == 15u + 8u);                 // Mul3(5) by name + ordinal 2 (Twice(4))
    assert(ReadU32(ex, out_va + 0x10) == 0u && ReadU32(ex, out_va + 0x14) == 126u); // nobody loaded it
    assert(ReadU32(ex, out_va + 0x18) == b->base);                  // dependency loaded through the import
    assert(ReadU32(ex, out_va + 0x1C) == 0x7E000000u);              // shimmed system DLLs keep their handle
    assert(ReadU32(ex, out_va + 0x20) == 0x00400000u);              // NULL: the exe
    assert(ReadU32(ex, out_va + 0x24) == 0u);                       // not exported
    assert(ex.ReadGuestCString(out_va + 0x100) == "C:\\game\\RELOCDLL.DLL");
    assert(ReadU32(ex, out_va + 0x28) == a->base);                  // FROM_ADDRESS inside the image
    // Initializers: dependency first, TLS callback before DllMain, implicit TLS index 1, template in the slot.
    assert(ReadU32(ex, b->base + 0x3000) == 2u && ReadU32(ex, b->base + 0x3004) == 1u);
    assert(ReadU32(ex, a->base + 0x3000) == 1u && ReadU32(ex, a->base + 0x3004) == a->base);
    assert(ReadU32(ex, a->base + 0x3008) == 1u && ReadU32(ex, a->base + 0x3010) == 1u);
    assert(ReadU32(ex, a->base + 0x300C) == 1u);
    uint32_t tls_array = 0;
    assert(ex.ReadGuestU32(0x7FFDE000u + 0x2Cu, tls_array));
    assert(ReadU32(ex, ReadU32(ex, tls_array + 4u)) == 0xCAFEBABEu);
    assert(!ex.HasPendingDllInits());
    std::puts("[guest_modules] LoadLibrary: relocation, imports by name/ordinal, TLS, DllMain order, GetModuleHandle NULL OK");
}

// Without SetGameDllLoading nothing changes: a non-system DLL is not mapped from disk.
void TestOptIn() {
    Sandbox sb;
    WriteFile(sb.root / "game" / "depdll.dll", BuildDepDll().file());
    Image exe(0x00400000u, false);
    const auto iat = exe.imports(0x4000, {{"KERNEL32.dll", {{"LoadLibraryA", 0}}}});
    exe.str(0x3000, "depdll.dll");
    auto c = exe.code(0x1000);
    c.b({0x68}); c.absva(exe.va(0x3000)); c.b({0xFF, 0x15}); c.absva(exe.va(iat.at("KERNEL32.dll!LoadLibraryA"))); c.b({0xC3});
    exe.entry_rva = 0x1000;
    macky::PeImage pe;
    assert(pe.LoadFromBytes(exe.file()));
    macky::X86HybridExecutor ex;
    ex.SetGuestModulePath("C:\\game\\test.exe");
    assert(ex.LoadPe(pe));
    const auto r = ex.RunFromEntry(100000);
    assert(r.halted_cleanly && r.exit_eax == 0u && !ex.FindGuestModule("depdll"));
    std::puts("[guest_modules] game DLL loading is opt-in OK");
}

// Static import of a game DLL: bound before the entry, its DllMain runs first.
void TestStaticImport() {
    Sandbox sb;
    WriteFile(sb.root / "game" / "depdll.dll", BuildDepDll().file());
    Image exe(0x00400000u, false);
    const auto iat = exe.imports(0x4000, {{"depdll.dll", {{"Mul3", 0}}}});
    auto c = exe.code(0x1000);
    c.b({0x6A, 0x0E, 0xFF, 0x15}); c.absva(exe.va(iat.at("depdll.dll!Mul3"))); // Mul3(14)
    c.b({0x03, 0x05}); c.absva(0x20003004u);                                   // + init count of depdll
    c.b({0xC3});
    exe.entry_rva = 0x1000;
    macky::PeImage pe;
    assert(pe.LoadFromBytes(exe.file()));
    macky::X86HybridExecutor ex;
    ex.SetGuestModulePath("C:\\game\\test.exe");
    assert(ex.LoadPe(pe));
    ex.SetGameDllLoading(true);
    std::string err;
    assert(ex.BindStaticGameDlls(&err));
    assert(ex.HasPendingDllInits());
    const auto r = ex.RunFromEntry(100000);
    assert(r.halted_cleanly && r.exit_eax == 42u + 1u); // DllMain ran once before the exe's first instruction
    std::puts("[guest_modules] static game DLL bound and initialized before the entry point OK");
}

// ---- 3: host modules and steamclient.dll over a simulated client -------------------------------------
struct FakeNative { void** vt; };
void* g_client_vt[64];
void* g_user_vt[64];
FakeNative g_client{g_client_vt}, g_user{g_user_vt};
int g_freed = 0;
uint8_t g_cb_param[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
uint64_t g_last_call = 0;
// What SteamAPI_RunCallbacks pumps every frame: the slot of RunFrame in each interface.
void* g_utils_vt[64];
void* g_controller_vt[64];
void* g_input_vt[64];
FakeNative g_utils{g_utils_vt}, g_controller{g_controller_vt}, g_input{g_input_vt};
int g_run_frames = 0; // utils 1, controller 10, input(true) 100

macky::steam_bridge::ClientLibrary FakeClient() {
    g_client_vt[0] = reinterpret_cast<void*>(+[](void*) -> int32_t { return 7; });
    g_client_vt[2] = reinterpret_cast<void*>(+[](void*, int32_t pipe) -> int32_t { return pipe == 7 ? 3 : 0; });
    g_client_vt[5] = reinterpret_cast<void*>(+[](void*, int32_t u, int32_t p, const char* v) -> void* {
        if (u != 3 || p != 7) return nullptr;
        if (std::strcmp(v, "SteamUtils010") == 0) return &g_utils;
        if (std::strcmp(v, "SteamController008") == 0) return &g_controller;
        if (std::strcmp(v, "SteamInput006") == 0) return &g_input;
        return std::strcmp(v, "SteamUser023") == 0 ? &g_user : nullptr;
    });
    g_run_frames = 0;
    g_utils_vt[14] = reinterpret_cast<void*>(+[](void*) { g_run_frames += 1; });
    g_controller_vt[2] = reinterpret_cast<void*>(+[](void*) { g_run_frames += 10; });
    g_input_vt[3] = reinterpret_cast<void*>(+[](void*, bool reserved) { g_run_frames += reserved ? 100 : 1000; });
    g_user_vt[1] = reinterpret_cast<void*>(+[](void*) -> bool { return true; });
    g_user_vt[2] = reinterpret_cast<void*>(+[](void*) -> uint64_t { return 0x0110000100ABCDEFull; });
    g_user_vt[18] = reinterpret_cast<void*>(+[](void*, uint64_t id, uint32_t app) -> int32_t {
        return (id == 0x0110000100ABCDEFull && app == 220u) ? 0 : 1;
    });
    macky::steam_bridge::ClientLibrary lib{};
    lib.create_interface = [](const char* v, int32_t* rc) -> void* {
        void* p = std::strcmp(v, "SteamClient021") == 0 ? &g_client : nullptr;
        if (rc) *rc = p ? 0 : 1;
        return p;
    };
    lib.get_callback = [](int32_t pipe, macky::steam_bridge::CallbackMsg* m) -> bool {
        if (pipe != 7 || g_freed) return false;
        m->user = 3;
        m->callback_id = 304;
        m->param = g_cb_param;
        m->param_size = sizeof(g_cb_param);
        return true;
    };
    lib.free_last_callback = [](int32_t) { ++g_freed; };
    lib.get_api_call_result = [](int32_t, uint64_t call, void* out, int32_t size, int32_t, bool* failed) -> bool {
        g_last_call = call;
        if (out && size >= 4) std::memcpy(out, "\x11\x22\x33\x44", 4);
        if (failed) *failed = false;
        return true;
    };
    return lib;
}

// Guest program for steamclient.dll: LoadLibrary by full path, CreateInterface (cdecl), thiscall methods,
// CSteamID by hidden pointer, a 64-bit argument, callbacks, then an untranslated method (slot 3).
Image BuildSteamClientUser(bool call_untranslated) {
    Image exe(0x00400000u, false);
    const auto iat = exe.imports(0x4000, {{"KERNEL32.dll", {{"LoadLibraryA", 0}, {"GetProcAddress", 0}, {"GetModuleHandleExA", 0}}}});
    auto I = [&](const char* fn) { return exe.va(iat.at(std::string("KERNEL32.dll!") + fn)); };
    exe.str(0x3000, "C:\\Program Files (x86)\\Steam\\steamclient.dll");
    exe.str(0x3040, "CreateInterface");
    exe.str(0x3050, "SteamClient021");
    exe.str(0x3060, "SteamUser023");
    exe.str(0x3070, "Steam_BGetCallback");
    exe.str(0x3090, "Steam_FreeLastCallback");
    exe.str(0x30B0, "Steam_GetAPICallResult");
    exe.str(0x30E0, "SteamUtils010");
    exe.str(0x3100, "SteamController008");
    exe.str(0x3120, "SteamInput006");
    const uint32_t o = 0x00403800u;
    auto c = exe.code(0x1000);
    c.b({0x56, 0x57, 0x53});                                                   // push esi, edi, ebx
    c.b({0x68}); c.absva(exe.va(0x3000)); c.b({0xFF, 0x15}); c.absva(I("LoadLibraryA"));
    c.b({0x8B, 0xD8, 0x89, 0x1D}); c.absva(o + 0x00);                           // ebx = hmodule
    c.b({0x68}); c.absva(exe.va(0x3040)); c.b({0x53, 0xFF, 0x15}); c.absva(I("GetProcAddress"));
    c.b({0xA3}); c.absva(o + 0x04);                                            // CreateInterface VA
    c.b({0x68}); c.absva(o + 0x08); c.b({0x68}); c.absva(exe.va(0x3050));     // CreateInterface("SteamClient021", &rc)
    c.b({0xFF, 0xD0, 0x83, 0xC4, 0x08, 0x8B, 0xF0, 0x89, 0x35}); c.absva(o + 0x0C); // esi = client
    c.b({0x8B, 0x06, 0x8B, 0xCE, 0xFF, 0x10, 0x8B, 0xF8, 0x89, 0x3D}); c.absva(o + 0x10); // edi = CreateSteamPipe()
    c.b({0x57, 0x8B, 0x06, 0x8B, 0xCE, 0xFF, 0x50, 0x08, 0xA3}); c.absva(o + 0x14);  // user = ConnectToGlobalUser(pipe)
    c.b({0x68}); c.absva(exe.va(0x3060)); c.b({0x57, 0xFF, 0x35}); c.absva(o + 0x14);  // GetISteamUser(user, pipe, ver)
    c.b({0x8B, 0x06, 0x8B, 0xCE, 0xFF, 0x50, 0x14, 0xA3}); c.absva(o + 0x18);
    c.b({0x8B, 0xF0});                                                         // esi = user iface
    c.b({0x8B, 0x06, 0x8B, 0xCE, 0xFF, 0x50, 0x04, 0xA3}); c.absva(o + 0x1C);   // BLoggedOn
    c.b({0x68}); c.absva(o + 0x20); c.b({0x8B, 0x06, 0x8B, 0xCE, 0xFF, 0x50, 0x08, 0xA3}); c.absva(o + 0x28); // GetSteamID(&out) -> eax
    c.b({0x68, 0xDC, 0x00, 0x00, 0x00, 0xFF, 0x35}); c.absva(o + 0x24); c.b({0xFF, 0x35}); c.absva(o + 0x20); // UserHasLicenseForApp(id, 220)
    c.b({0x8B, 0x06, 0x8B, 0xCE, 0xFF, 0x50, 0x48, 0xA3}); c.absva(o + 0x2C);
    // RunFrame of the three interfaces SteamAPI_RunCallbacks pumps: client->slot 5(user, pipe, version), then the slot
    for (const auto& [version, slot] : {std::pair<uint32_t, uint8_t>{0x30E0, 14}, {0x3100, 2}, {0x3120, 3}}) {
        c.b({0x68}); c.absva(exe.va(version)); c.b({0x57, 0xFF, 0x35}); c.absva(o + 0x14);
        c.b({0x8B, 0x0D}); c.absva(o + 0x0C); c.b({0x8B, 0x01, 0xFF, 0x50, 0x14, 0x8B, 0xC8});
        if (version == 0x3120) c.b({0x6A, 0x01});
        c.b({0x8B, 0x01, 0xFF, 0x50, static_cast<uint8_t>(slot * 4)});
    }
    // Steam_BGetCallback(pipe, &msg) cdecl, then Steam_FreeLastCallback(pipe)
    c.b({0x68}); c.absva(exe.va(0x3070)); c.b({0x53, 0xFF, 0x15}); c.absva(I("GetProcAddress"));
    c.b({0x68}); c.absva(o + 0x40); c.b({0x57, 0xFF, 0xD0, 0x83, 0xC4, 0x08, 0xA3}); c.absva(o + 0x30);
    c.b({0x68}); c.absva(exe.va(0x3090)); c.b({0x53, 0xFF, 0x15}); c.absva(I("GetProcAddress"));
    c.b({0x57, 0xFF, 0xD0, 0x83, 0xC4, 0x04});
    // Steam_GetAPICallResult(pipe, call lo, call hi, &buf, 4, 0, &failed)
    c.b({0x68}); c.absva(exe.va(0x30B0)); c.b({0x53, 0xFF, 0x15}); c.absva(I("GetProcAddress"));
    c.b({0x68}); c.absva(o + 0x60); c.b({0x6A, 0x00, 0x6A, 0x04, 0x68}); c.absva(o + 0x64);
    c.b({0x68, 0x44, 0x33, 0x22, 0x11, 0x68, 0x88, 0x77, 0x66, 0x55, 0x57, 0xFF, 0xD0, 0x83, 0xC4, 0x1C, 0xA3}); c.absva(o + 0x34);
    // GetModuleHandleExA(FROM_ADDRESS, CreateInterface, &out)
    c.b({0x68}); c.absva(o + 0x38); c.b({0xFF, 0x35}); c.absva(o + 0x04); c.b({0x6A, 0x04, 0xFF, 0x15}); c.absva(I("GetModuleHandleExA"));
    if (call_untranslated) c.b({0x6A, 0x00, 0x8B, 0x06, 0x8B, 0xCE, 0xFF, 0x50, 0x0C}); // SteamUser023 slot 3: not translated
    c.b({0x5B, 0x5F, 0x5E, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3});
    exe.entry_rva = 0x1000;
    return exe;
}

void CheckSteamClientRun(macky::X86HybridExecutor& ex, uint32_t hmodule) {
    const uint32_t o = 0x00403800u;
    assert(ReadU32(ex, o + 0x00) == hmodule);
    assert(ReadU32(ex, o + 0x08) == 0u);                         // rc = k_EIfaceOK
    assert(ReadU32(ex, o + 0x0C) != 0u);
    assert(ReadU32(ex, o + 0x10) == 7u && ReadU32(ex, o + 0x14) == 3u);
    assert(ReadU32(ex, o + 0x18) != 0u && ReadU32(ex, o + 0x1C) == 1u);
    assert(ReadU32(ex, o + 0x20) == 0x00ABCDEFu && ReadU32(ex, o + 0x24) == 0x01100001u); // CSteamID through the hidden pointer
    assert(ReadU32(ex, o + 0x28) == o + 0x20u);                  // ... echoed in EAX
    assert(ReadU32(ex, o + 0x2C) == 0u);                         // license for app 220: k_EUserHasLicenseResultHasLicense
    assert(ReadU32(ex, o + 0x30) == 1u);                         // a callback came
    assert(ReadU32(ex, o + 0x40) == 3u && ReadU32(ex, o + 0x44) == 304u && ReadU32(ex, o + 0x4C) == 12u);
    const uint32_t param = ReadU32(ex, o + 0x48);
    assert(param != 0u && ReadU32(ex, param + 8u) == 0x0C0B0A09u); // copied into guest memory
    assert(g_freed == 1);
    assert(g_last_call == 0x1122334455667788ull && ReadU32(ex, o + 0x64) == 0x44332211u && ReadU32(ex, o + 0x34) == 1u);
    assert(ReadU32(ex, o + 0x38) == hmodule);                    // CreateInterface lives in steamclient.dll
    assert(g_run_frames == 111);         // each RunFrame reached its own native method
}

void TestSteamClientHostModule() {
    Sandbox sb;
    g_freed = 0;
    auto lib = FakeClient();
    for (bool untranslated : {false, true}) {
        macky::PeImage pe;
        assert(pe.LoadFromBytes(BuildSteamClientUser(untranslated).file()));
        macky::X86HybridExecutor ex;
        ex.SetGuestModulePath("C:\\game\\test.exe");
        assert(ex.LoadPe(pe));
        macky::steam_bridge::GuestSteamClientOptions opt;
        opt.injected_library = &lib;
        g_freed = 0;
        g_run_frames = 0;
        const uint32_t h = macky::steam_bridge::InstallGuestSteamClient(ex, opt);
        assert(h != 0 && ex.FindGuestModule("steamclient.dll")->host);
        const auto r = ex.RunFromEntry(1000000);
        CheckSteamClientRun(ex, h);
        const auto& log = macky::steam_bridge::GuestSteamClientTrace();
        if (!untranslated) {
            assert(r.halted_cleanly && r.exit_eax == 1u && log.untranslated.empty() && log.client_dll == "host");
        } else {
            assert(!r.halted_cleanly && r.error.find("steamclient!SteamUser023#3") != std::string::npos);
            assert(log.untranslated == "SteamUser023#3");
        }
    }
    std::puts("[guest_modules] steamclient.dll (host image) over a simulated client: thunks, CSteamID, callbacks, 64-bit args, untranslated stop OK");
}

// Valve-image mode: a synthetic "steamclient.dll" whose exports are int3 (they must never run) is mapped
// at its base with its own headers, and its exports are detoured to the bridge.
void TestSteamClientValveImage() {
    Sandbox sb;
    Image v(0x38000000u, true);
    std::vector<std::tuple<std::string, uint16_t, uint32_t>> ex_list;
    const char* names[] = {"CreateInterface", "Steam_BGetCallback", "Steam_FreeLastCallback", "Steam_GetAPICallResult", "Steam_LogOn"};
    for (uint16_t i = 0; i < 5; ++i) {
        for (uint32_t k = 0; k < 16; ++k) v.u8(0x1000 + 0x10u * i + k, 0xCC);
        ex_list.emplace_back(names[i], static_cast<uint16_t>(i + 1), 0x1000 + 0x10u * i);
    }
    v.exports(0x2000, "steamclient.dll", ex_list);
    const fs::path valve = sb.root / "valve" / "steamclient.dll";
    WriteFile(valve, v.file());
    auto lib = FakeClient();
    macky::PeImage pe;
    assert(pe.LoadFromBytes(BuildSteamClientUser(false).file()));
    macky::X86HybridExecutor ex;
    ex.SetGuestModulePath("C:\\game\\test.exe");
    assert(ex.LoadPe(pe));
    macky::steam_bridge::GuestSteamClientOptions opt;
    opt.injected_library = &lib;
    opt.client_dll_host_file = valve.string();
    g_freed = 0;
    const uint32_t h = macky::steam_bridge::InstallGuestSteamClient(ex, opt);
    assert(h == 0x38000000u && !ex.FindGuestModule("steamclient")->host);
    uint8_t hdr[2]{};
    assert(ex.ReadGuestBytes(h, hdr, 2) && hdr[0] == 'M' && hdr[1] == 'Z'); // Valve's own headers in memory
    uint8_t first = 0;
    assert(ex.ReadGuestBytes(h + 0x1040, &first, 1) && first == 0xE9);      // even Steam_LogOn is detoured
    const auto r = ex.RunFromEntry(1000000);
    assert(r.halted_cleanly);
    CheckSteamClientRun(ex, h);
    assert(macky::steam_bridge::GuestSteamClientTrace().client_dll == "valve");
    // The guest reads the Valve file at the module's path (read only).
    const std::string resolved = macky::Win32Vfs::Instance().ResolvePath("C:\\PROGRAM FILES (X86)\\Steam\\steamclient.dll");
    assert(resolved == valve.string());
    macky::Win32Vfs::Instance().MapFile("C:\\Program Files (x86)\\Steam\\steamclient.dll", "");
    std::puts("[guest_modules] steamclient.dll (Valve image, detoured exports, own headers) OK");
}

// Registry the DRM reads, and the pid probe.
void TestSteamRegistryAndProbe() {
    using macky::steam_bridge::SteamLanguageName;
    assert(SteamLanguageName("es") == "spanish" && SteamLanguageName("pt-BR") == "brazilian" && SteamLanguageName("ko") == "koreana");
    assert(SteamLanguageName("zh-Hant") == "tchinese" && SteamLanguageName("en-GB") == "english" && SteamLanguageName("xx").empty());
    macky::Win32Registry::Instance().Clear();
    const uint32_t me = static_cast<uint32_t>(getpid());
    macky::steam_bridge::SeedGuestSteamRegistry(me, "C:\\Program Files (x86)\\Steam\\steamclient.dll");
    macky::HKEY key = nullptr;
    assert(macky::RegOpenKeyExA(macky::HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", 0, macky::KEY_READ, &key) == macky::ERROR_SUCCESS);
    macky::DWORD pid = 0, type = 0, size = 4;
    assert(macky::RegQueryValueExA(key, "pid", nullptr, &type, reinterpret_cast<macky::BYTE*>(&pid), &size) == macky::ERROR_SUCCESS && pid == me);
    char dll[260]{};
    macky::DWORD dsize = sizeof(dll);
    assert(macky::RegQueryValueExA(key, "SteamClientDll", nullptr, &type, reinterpret_cast<macky::BYTE*>(dll), &dsize) == macky::ERROR_SUCCESS);
    assert(std::string(dll) == "C:\\Program Files (x86)\\Steam\\steamclient.dll");
    macky::RegCloseKey(key);
    macky::steam_bridge::SeedGuestSteamRegistry(0, "C:\\x");  // Steam closed: pid 0 (a saved pid must not look alive)
    assert(macky::RegOpenKeyExA(macky::HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", 0, macky::KEY_READ, &key) == macky::ERROR_SUCCESS);
    size = 4;
    assert(macky::RegQueryValueExA(key, "pid", nullptr, &type, reinterpret_cast<macky::BYTE*>(&pid), &size) == macky::ERROR_SUCCESS && pid == 0);
    macky::RegCloseKey(key);
    macky::Win32Registry::Instance().Clear();

    Image exe(0x00400000u, false);
    const auto iat = exe.imports(0x4000, {{"KERNEL32.dll", {{"OpenProcess", 0}, {"GetExitCodeProcess", 0}}}});
    auto c = exe.code(0x1000);
    c.b({0x68}); c.d(me); c.b({0x6A, 0x00, 0x68, 0x00, 0x04, 0x00, 0x00, 0xFF, 0x15}); c.absva(exe.va(iat.at("KERNEL32.dll!OpenProcess")));
    c.b({0xA3}); c.absva(0x00403800u);
    c.b({0x68}); c.absva(0x00403804u); c.b({0x50, 0xFF, 0x15}); c.absva(exe.va(iat.at("KERNEL32.dll!GetExitCodeProcess")));
    c.b({0x6A, 0x00, 0x6A, 0x00, 0x68, 0x00, 0x04, 0x00, 0x00, 0xFF, 0x15}); c.absva(exe.va(iat.at("KERNEL32.dll!OpenProcess"))); // OpenProcess(pid 0)
    c.b({0xC3});
    exe.entry_rva = 0x1000;
    macky::PeImage pe;
    assert(pe.LoadFromBytes(exe.file()));
    macky::X86HybridExecutor ex;
    assert(ex.LoadPe(pe));
    macky::steam_bridge::InstallSteamProcessProbe(ex, me);
    const auto r = ex.RunFromEntry(100000);
    assert(r.halted_cleanly && r.exit_eax == 0u);                  // pid 0 is refused, as on Windows
    assert(ReadU32(ex, 0x00403800u) == 0x5E00u && ReadU32(ex, 0x00403804u) == 259u); // STILL_ACTIVE: the process lives
    std::puts("[guest_modules] Steam registry (ActiveProcess) and pid probe OK");
}

// ---- 4: decrypted-code snapshot ---------------------------------------------------------------------
void TestSnapshot() {
    Sandbox sb;
    // .text (0x1000..) XOR-encrypted on disk; the entry (0x3000) decrypts it and jumps in; .text calls an import.
    Image exe(0x00400000u, false, 0x6000);
    const auto iat = exe.imports(0x4000, {{"KERNEL32.dll", {{"GetTickCount", 0}}}});
    std::vector<uint8_t> plain = {0xFF, 0x15};
    const uint32_t tick = exe.va(iat.at("KERNEL32.dll!GetTickCount"));
    for (int i = 0; i < 4; ++i) plain.push_back(static_cast<uint8_t>(tick >> (8 * i)));
    plain.insert(plain.end(), {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3});
    for (size_t i = 0; i < plain.size(); ++i) exe.u8(0x1000 + static_cast<uint32_t>(i), plain[i] ^ 0x5Au);
    auto stub = exe.code(0x3000);
    stub.b({0xBE}); stub.absva(exe.va(0x1000)); stub.b({0xB9}); stub.d(static_cast<uint32_t>(plain.size()));
    stub.b({0x80, 0x36, 0x5A, 0x46, 0x49, 0x75, 0xF9});
    stub.b({0xB8}); stub.absva(exe.va(0x1000)); stub.b({0xFF, 0xE0});
    exe.entry_rva = 0x3000;
    std::vector<uint8_t> file = exe.file();
    // Two sections so that .text is its own: rewrite the section table (.text 0x1000-0x2000, .rest after).
    auto w32 = [&](uint32_t off, uint32_t v) { std::memcpy(&file[off], &v, 4); };
    file[0x86] = 2;
    const uint32_t sh = 0x98 + 0xE0;
    w32(sh + 8, 0x1000); w32(sh + 16, 0x1000);
    std::memcpy(&file[sh + 40], ".rest", 5);
    w32(sh + 40 + 8, 0x4000); w32(sh + 40 + 12, 0x2000); w32(sh + 40 + 16, 0x4000); w32(sh + 40 + 20, 0x2000); w32(sh + 40 + 36, 0xE0000060u);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(file));
    const fs::path snap_path = sb.root / "state" / "decrypted" / "abc.snap";
    macky::X86HybridExecutor ex;
    assert(ex.LoadPe(pe));
    ex.SetDecryptedImageSnapshot(snap_path.string());
    const auto r = ex.RunFromEntry(100000);
    assert(r.halted_cleanly && r.exit_eax == 42u && ex.DecryptedCodeReached());
    assert(fs::exists(snap_path));
    assert((fs::status(snap_path).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    macky::ImageSnapshot snap;
    assert(macky::ReadImageSnapshot(snap_path.string(), &snap));
    assert(snap.image_base == 0x00400000u && snap.ranges.size() == 1 && snap.ranges[0].rva == 0x1000u && snap.ranges[0].bytes.size() == 0x1000u);
    assert(std::memcmp(snap.ranges[0].bytes.data(), plain.data(), plain.size()) == 0);
    macky::PeImage lifted = pe;
    const uint32_t h_disk = macky::X86StaticLifter::ImageCodeHash(lifted);
    assert(macky::ApplyImageSnapshot(lifted, snap));
    assert(std::memcmp(lifted.DataAtVa(0x00401000u, plain.size()), plain.data(), plain.size()) == 0);
    assert(macky::X86StaticLifter::ImageCodeHash(lifted) != h_disk);
    // A damaged file is refused.
    {
        std::fstream f(snap_path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(28); // first byte of the saved code (0xFF of `call [GetTickCount]`)
        f.put('\x00');
    }
    assert(!macky::ReadImageSnapshot(snap_path.string(), &snap));
    assert(macky::DecryptedSnapshotPath("/s", "ff") == "/s/decrypted/ff.snap");
    std::puts("[guest_modules] decrypted .text snapshot at the first import from rewritten code (0600, checked, laid over the PE) OK");
}

// ---- 5: a module mapped by hand -----------------------------------------------------------------------
void TestMemoryModule(const std::string& recomp) {
    Sandbox sb;
    constexpr uint32_t kMod = 0x10000000u;
    Image exe(0x00400000u, false, 0xA000);
    const auto iat = exe.imports(0x4000, {{"KERNEL32.dll", {{"GetTickCount", 0}, {"VirtualAlloc", 0}, {"VirtualFree", 0}}}});
    const uint32_t tick = exe.va(iat.at("KERNEL32.dll!GetTickCount"));
    // .text, XOR-encrypted on disk: call [GetTickCount]; mov eax,42; ret
    std::vector<uint8_t> plain = {0xFF, 0x15};
    for (int i = 0; i < 4; ++i) plain.push_back(static_cast<uint8_t>(tick >> (8 * i)));
    plain.insert(plain.end(), {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3});
    for (size_t i = 0; i < plain.size(); ++i) exe.u8(0x1000 + static_cast<uint32_t>(i), plain[i] ^ 0x5Au);
    // The module: its entry calls an import, then a function of its own that decrypts the exe's .text.
    Image mod(kMod, true, 0x3000);
    auto f = mod.code(0x1000);
    f.b({0xFF, 0x15}); f.absva(tick); f.b({0xE8}); f.d(0x1040u - (f.at + 4u)); f.b({0xC3});
    auto g = mod.code(0x1040); // push esi; mov esi,text; mov ecx,n; L: xor [esi],5A; inc esi; dec ecx; jnz L; pop esi; ret
    g.b({0x56, 0xBE}); g.absva(exe.va(0x1000)); g.b({0xB9}); g.d(static_cast<uint32_t>(plain.size()));
    g.b({0x80, 0x36, 0x5A, 0x46, 0x49, 0x75, 0xF9, 0x5E, 0xC3});
    mod.entry_rva = 0x1000;
    const std::vector<uint8_t> blob = mod.file();
    std::memcpy(&exe.m[0x6000], blob.data(), blob.size());
    // Entry: VirtualAlloc(kMod, 0x3000, COMMIT|RESERVE, RWX), copy, call, VirtualFree(RELEASE), jump to .text.
    auto stub = exe.code(0x3000);
    stub.b({0x6A, 0x40, 0x68}); stub.d(0x3000); stub.b({0x68}); stub.d(0x3000); stub.b({0x68}); stub.d(kMod);
    stub.b({0xFF, 0x15}); stub.absva(exe.va(iat.at("KERNEL32.dll!VirtualAlloc")));
    stub.b({0xBE}); stub.absva(exe.va(0x6000)); stub.b({0xBF}); stub.d(kMod); stub.b({0xB9}); stub.d(0x3000); stub.b({0xF3, 0xA4});
    stub.b({0xB8}); stub.d(kMod + 0x1000); stub.b({0xFF, 0xD0});
    stub.b({0x68}); stub.d(0x8000); stub.b({0x6A, 0x00, 0x68}); stub.d(kMod);
    stub.b({0xFF, 0x15}); stub.absva(exe.va(iat.at("KERNEL32.dll!VirtualFree")));
    stub.b({0xB8}); stub.absva(exe.va(0x1000)); stub.b({0xFF, 0xE0});
    exe.entry_rva = 0x3000;
    std::vector<uint8_t> file = exe.file();
    auto w32 = [&](uint32_t off, uint32_t v) { std::memcpy(&file[off], &v, 4); };
    file[0x86] = 2; // .text 0x1000-0x2000, .rest after
    const uint32_t sh = 0x98 + 0xE0;
    w32(sh + 8, 0x1000); w32(sh + 16, 0x1000);
    std::memcpy(&file[sh + 40], ".rest", 5);
    w32(sh + 40 + 8, 0x8000); w32(sh + 40 + 12, 0x2000); w32(sh + 40 + 16, 0x8000); w32(sh + 40 + 20, 0x2000); w32(sh + 40 + 36, 0xE0000060u);
    macky::PeImage pe;
    assert(pe.LoadFromBytes(file));

    const fs::path state = sb.root / "state";
    const std::string snap = macky::DecryptedSnapshotPath(state.string(), "abc");
    size_t asked = 0;
    auto run = [&](macky::X86HybridExecutor::MemoryModuleTranslator translate, size_t translated) {
        fs::remove(snap);
        asked = 0;
        macky::X86HybridExecutor ex;
        assert(ex.LoadPe(pe));
        ex.SetDecryptedImageSnapshot(snap);
        ex.SetMemoryModuleTranslator(std::move(translate));
        const auto r = ex.RunFromEntry(100000);
        assert(r.halted_cleanly && r.exit_eax == 42u && ex.DecryptedCodeReached() && fs::exists(snap));
        assert(ex.MemoryModulesTranslated() == translated && ex.LiftedFunctionCount() == 0); // dropped with its memory
        assert((ex.GetLiftedStats().native_calls > 0) == (translated > 0));
    };
    run(nullptr, 0);
    std::string module_path;
    macky::prepare::MemoryModuleBuild build;
    build.state_dir = state.string();
    build.helper_path = recomp;
    auto translate = [&](const std::vector<uint8_t>& pe_file, uint32_t hash) {
        ++asked;
        return module_path = macky::prepare::TranslateMemoryModule(build, pe_file, hash);
    };
    // Without a compiler, or without the recompiler, the interpreter runs the same code.
    build.detect_toolchain = [] { return macky::prepare::ToolchainInfo{}; };
    run(translate, 0);
    assert(asked == 1 && module_path.empty());
    build.detect_toolchain = nullptr;
    if (!macky::prepare::DetectToolchain().available) {
        std::puts("[guest_modules] module mapped by hand: no compiler here, native part skipped");
        return;
    }
    run(translate, 1);
    assert(asked == 1 && fs::path(module_path).parent_path() == state / "decrypted");
    // Next launch: the same module, not built again (the recompiler is not even there).
    const auto built = fs::last_write_time(module_path);
    build.helper_path.clear();
    run(translate, 1);
    assert(fs::last_write_time(module_path) == built);
    // Nothing of the build is left: only the module (and the snapshot), for this user only.
    size_t files = 0;
    for (const auto& e : fs::directory_iterator(state / "decrypted")) {
        ++files;
        assert((e.status().permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    }
    assert(files == 2);
    // A module built from other code is refused: the live code decides.
    const std::string good = module_path;
    exe.u8(0x7080, 0x90); // one more byte of code in the mapped module, never run
    file[0x7080] = 0x90;
    assert(pe.LoadFromBytes(file));
    run([&](const std::vector<uint8_t>&, uint32_t) { return good; }, 0);
    std::puts("[guest_modules] module mapped by hand: translated in the run, reused, refused for other code, dropped at MEM_RELEASE OK");
}

// ---- 6: imports only the Steam copy of The Sims 2 has -------------------------------------------------
void TestSteamCopyImports() {
    Image exe(0x00400000u, false);
    const auto iat = exe.imports(0x4000, {{"WININET.dll", {{"InternetOpenA", 0}}}, {"USER32.dll", {{"EnumDisplaySettingsA", 0}}}});
    // push 0 x5; call InternetOpenA; mov [2000],eax; EnumDisplaySettingsA(0,-1,2100) -> [2004];
    // EnumDisplaySettingsA(0,1000,2100); ret (stack balanced: the return address is where it was)
    auto c = exe.code(0x1000);
    c.b({0x6A, 0, 0x6A, 0, 0x6A, 0, 0x6A, 0, 0x6A, 0, 0xFF, 0x15}); c.absva(exe.va(iat.at("WININET.dll!InternetOpenA")));
    c.b({0xA3}); c.absva(exe.va(0x2000));
    for (uint32_t mode : {0xFFFFFFFFu, 1000u}) {
        c.b({0x68}); c.absva(exe.va(0x2100)); c.b({0x68}); c.d(mode); c.b({0x6A, 0, 0xFF, 0x15});
        c.absva(exe.va(iat.at("USER32.dll!EnumDisplaySettingsA")));
        if (mode == 0xFFFFFFFFu) { c.b({0xA3}); c.absva(exe.va(0x2004)); }
    }
    c.b({0xC3});
    exe.u32(0x2000, 0x55u);
    exe.entry_rva = 0x1000;
    macky::PeImage pe;
    assert(pe.LoadFromBytes(exe.file()));
    macky::X86HybridExecutor ex;
    assert(ex.LoadPe(pe));
    const auto r = ex.RunFromEntry(10000);
    assert(r.halted_cleanly && r.exit_eax == 0u); // mode 1000 is past the end
    auto u32 = [&](uint32_t rva) { uint32_t v = 0; assert(ex.ReadGuestU32(exe.va(rva), v)); return v; };
    assert(u32(0x2000) == 0u && u32(0x2004) == 1u);
    assert((u32(0x2100 + 36) & 0xFFFFu) == 156u && u32(0x2100 + 104) == 32u && u32(0x2100 + 108) >= 640u && u32(0x2100 + 112) >= 480u);
    std::puts("[guest_modules] no internet session, display modes OK");
}

} // namespace

int main(int argc, char** argv) {
    setenv("MACKY_MSGBOX", "ok", 1);
    TestRuntimeLoad();
    TestOptIn();
    TestStaticImport();
    TestSteamClientHostModule();
    TestSteamClientValveImage();
    TestSteamRegistryAndProbe();
    TestSnapshot();
    TestSteamCopyImports();
    if (argc > 1) TestMemoryModule(argv[1]);
    std::puts("[guest_modules] OK");
    return 0;
}
