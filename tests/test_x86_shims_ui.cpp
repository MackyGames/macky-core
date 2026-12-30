// shims-u1: SystemParametersInfo, GetSystemMetrics, clipboard, GUID strings, special folders and
// IMalloc, driven through real guest code (call [IAT]) so the stdcall stack handling is covered too.
// The clipboard tests use a private pasteboard: the user's real clipboard is never touched.

#include "macky/d3d9.hpp"
#include "macky/dxgi/dxgi_device.hpp"
#include "macky/pe_loader.hpp"
#include "macky/win32_registry.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_ui_system.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/win32_window.hpp"
#include "macky/x86_hybrid.hpp"
#include "x86_recomp/x86_ddraw.hpp"
#include "x86_recomp/x86_shims_dxdiag.hpp"
#include "x86_recomp/x86_shims_ui_system.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kResults = 0x00402000u; // dword per step
constexpr uint32_t kArgs = 0x00402200u;    // argument table, filled by the host after LoadPe
constexpr uint32_t kIat = 0x00403200u;

void W16(std::vector<uint8_t>& b, size_t o, uint16_t v) { std::memcpy(b.data() + o, &v, 2); }
void W32(std::vector<uint8_t>& b, size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); }

// A guest program that is a list of imported calls. Every argument is a slot of the argument table
// (pushed from memory), every result lands in the result table; the host fills both around the run.
class Harness {
public:
    struct Step { std::string name; std::vector<int> args; std::vector<uint8_t> raw; };

    int Call(const std::string& name, std::vector<int> args = {}) {
        steps_.push_back(Step{name, std::move(args), {}});
        Import(name);
        return static_cast<int>(steps_.size()) - 1;
    }
    // Raw machine code that must leave its result in EAX (stored in the result slot).
    int Raw(std::vector<uint8_t> code) {
        steps_.push_back(Step{"", {}, std::move(code)});
        return static_cast<int>(steps_.size()) - 1;
    }

    // Loads the program; the caller then fills the argument table and calls Run().
    void Load() {
        std::vector<uint8_t> code;
        for (size_t k = 0; k < steps_.size(); ++k) {
            const Step& s = steps_[k];
            if (!s.raw.empty()) {
                code.insert(code.end(), s.raw.begin(), s.raw.end());
            } else {
                for (size_t i = s.args.size(); i-- > 0;) { // stdcall: last argument first
                    code.push_back(0xFF); code.push_back(0x35); // push dword ptr [abs]
                    Push32(code, kArgs + 4u * static_cast<uint32_t>(s.args[i]));
                }
                code.push_back(0xFF); code.push_back(0x15); // call dword ptr [IAT slot]
                Push32(code, kIat + 4u * static_cast<uint32_t>(import_idx_[s.name]));
            }
            code.push_back(0xA3); // mov [abs], eax
            Push32(code, kResults + 4u * static_cast<uint32_t>(k));
        }
        code.push_back(0xC3);
        assert(code.size() < 0x800);
        bytes_ = BuildPe(code);
        assert(pe_.LoadFromBytes(bytes_)); // the executor keeps a pointer to it: it must outlive Run()
        assert(exec.LoadPe(pe_));
    }
    void SetArg(int i, uint32_t v) { assert(exec.WriteGuestU32(kArgs + 4u * static_cast<uint32_t>(i), v)); }
    void Run() {
        const auto res = exec.RunFromEntry();
        if (!res.halted_cleanly) std::fprintf(stderr, "run failed: %s\n", res.error.c_str());
        assert(res.halted_cleanly);
    }
    uint32_t Result(int step) {
        uint32_t v = 0;
        assert(exec.ReadGuestU32(kResults + 4u * static_cast<uint32_t>(step), v));
        return v;
    }

    uint32_t Alloc(uint32_t n) { return exec.HeapAllocBlock(n, true); }
    uint32_t AllocStr(const std::string& s) {
        const uint32_t h = Alloc(static_cast<uint32_t>(s.size()) + 1u);
        exec.WriteGuestBytes(h, s.c_str(), s.size() + 1);
        return h;
    }
    uint32_t AllocWide(const std::u16string& s) {
        const uint32_t h = Alloc(static_cast<uint32_t>(s.size() + 1) * 2u);
        exec.WriteGuestBytes(h, s.c_str(), (s.size() + 1) * 2);
        return h;
    }
    uint32_t Rd(uint32_t va) { uint32_t v = 0; assert(exec.ReadGuestU32(va, v)); return v; }
    std::string RdStr(uint32_t va) { return exec.ReadGuestCString(va, 512); }
    std::u16string RdWide(uint32_t va) {
        std::u16string s;
        for (int i = 0; i < 256; ++i) {
            uint16_t c = 0;
            assert(exec.ReadGuestBytes(va + static_cast<uint32_t>(i) * 2u, &c, 2));
            if (!c) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }

    macky::X86HybridExecutor exec;

private:
    static void Push32(std::vector<uint8_t>& c, uint32_t v) {
        for (int i = 0; i < 4; ++i) c.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    void Import(const std::string& n) {
        if (!import_idx_.count(n)) { import_idx_[n] = static_cast<int>(names_.size()); names_.push_back(n); }
    }
    std::vector<uint8_t> BuildPe(const std::vector<uint8_t>& code) const {
        std::vector<uint8_t> pe(0x1C00, 0);
        W16(pe, 0x00, 0x5A4Du);
        W32(pe, 0x3C, 0x80u);
        W32(pe, 0x80, 0x00004550u);
        W16(pe, 0x84, 0x014Cu);
        W16(pe, 0x86, 3u);
        W16(pe, 0x94, 0xE0u);
        W16(pe, 0x98, 0x010Bu);
        W32(pe, 0x98 + 16, 0x1000u);
        W32(pe, 0x98 + 28, 0x00400000u);
        W32(pe, 0x98 + 56, 0x4000u);
        W32(pe, 0x98 + 92, 16u);
        W32(pe, 0x98 + 104, 0x3000u); // import directory
        W32(pe, 0x98 + 108, 40u);
        auto sec = [&](size_t idx, const char* name, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t chars) {
            const size_t off = 0x178 + idx * 40;
            std::memcpy(pe.data() + off, name, std::strlen(name));
            W32(pe, off + 8, vsize); W32(pe, off + 12, va); W32(pe, off + 16, rsize);
            W32(pe, off + 20, roff); W32(pe, off + 36, chars);
        };
        sec(0, ".text", 0x800, 0x1000, 0x800, 0x400, 0x60000020u);
        sec(1, ".data", 0x400, 0x2000, 0x400, 0xC00, 0xC0000040u);
        sec(2, ".idata", 0xC00, 0x3000, 0xC00, 0x1000, 0xC0000040u);
        std::memcpy(pe.data() + 0x400, code.data(), code.size());
        const size_t id = 0x1000; // .idata in the file
        W32(pe, id + 0, 0x3100u);  // OriginalFirstThunk
        W32(pe, id + 12, 0x3300u); // DLL name
        W32(pe, id + 16, 0x3200u); // FirstThunk (IAT = kIat)
        std::memcpy(pe.data() + id + 0x300, "KERNEL32.dll", 13);
        uint32_t hint = 0x3400u;
        for (size_t i = 0; i < names_.size(); ++i) {
            W32(pe, id + 0x100 + i * 4, hint);
            W32(pe, id + 0x200 + i * 4, hint);
            std::memcpy(pe.data() + id + (hint - 0x3000u) + 2, names_[i].c_str(), names_[i].size() + 1);
            hint += static_cast<uint32_t>((2 + names_[i].size() + 1 + 1) & ~size_t{1});
        }
        assert(hint < 0x3C00u);
        return pe;
    }

    std::vector<Step> steps_;
    std::vector<std::string> names_;
    std::map<std::string, int> import_idx_;
    std::vector<uint8_t> bytes_;
    macky::PeImage pe_;
};

constexpr uint32_t kEInvalidArg = 0x80070057u;

void TestPureHelpers() {
    // Metrics: screen-dependent values follow the desktop, the rest are Windows 10 at 96 dpi.
    assert(macky::GuestSystemMetric(0, 1512, 982) == 1512u);
    assert(macky::GuestSystemMetric(1, 1512, 982) == 982u);
    assert(macky::GuestSystemMetric(78, 1512, 982) == 1512u);
    assert(macky::GuestSystemMetric(79, 1512, 982) == 982u);
    assert(macky::GuestSystemMetric(80, 1512, 982) == 1u);
    assert(macky::GuestSystemMetric(75, 1512, 982) == 1u);   // SM_MOUSEWHEELPRESENT
    assert(macky::GuestSystemMetric(23, 1512, 982) == 0u);   // SM_SWAPBUTTON
    assert(macky::GuestSystemMetric(36, 1512, 982) == 4u);   // SM_CXDOUBLECLK
    assert(macky::GuestSystemMetric(68, 1512, 982) == 4u);   // SM_CXDRAG
    assert(macky::GuestSystemMetric(4, 1512, 982) == 23u);   // SM_CYCAPTION
    assert(macky::GuestSystemMetric(17, 1512, 982) == 982u - 23u); // SM_CYFULLSCREEN
    assert(macky::GuestSystemMetric(5, 1512, 982) == 1u);    // SM_CXBORDER
    assert(macky::GuestSystemMetric(32, 1512, 982) == 4u);   // SM_CXSIZEFRAME
    assert(macky::GuestSystemMetric(9999, 1512, 982) == 0u); // unknown

    // GUID strings: braces, upper case out, any case in, strict length and separators.
    uint8_t g[16];
    assert(macky::ParseGuidString(u"{D7B71E3E-4251-11CF-6A6C-2A3200C2CB35}", g));
    const uint8_t want[16] = {0x3E, 0x1E, 0xB7, 0xD7, 0x51, 0x42, 0xCF, 0x11, 0x6A, 0x6C, 0x2A, 0x32, 0x00, 0xC2, 0xCB, 0x35};
    assert(std::memcmp(g, want, 16) == 0);
    assert(macky::FormatGuid(g) == u"{D7B71E3E-4251-11CF-6A6C-2A3200C2CB35}");
    assert(macky::ParseGuidString(u"{d7b71e3e-4251-11cf-6a6c-2a3200c2cb35}", g));
    assert(std::memcmp(g, want, 16) == 0);
    assert(!macky::ParseGuidString(u"D7B71E3E-4251-11CF-6A6C-2A3200C2CB35", g));     // no braces
    assert(!macky::ParseGuidString(u"{D7B71E3E-4251-11CF-6A6C-2A3200C2CB3}", g));    // short
    assert(!macky::ParseGuidString(u"{D7B71E3E-4251-11CF-6A6C-2A3200C2CB3G}", g));   // not hex
    assert(!macky::ParseGuidString(u"{D7B71E3E_4251-11CF-6A6C-2A3200C2CB35}", g));   // separator

    // The D3D9 adapter identifier must equal the GUID DxDiag reports as szDeviceIdentifier: the game
    // parses that string with IIDFromString and compares it with this field.
    macky::IDirect3D9 d3d;
    macky::D3DADAPTER_IDENTIFIER9 ident{};
    assert(d3d.GetAdapterIdentifier(0, 0, &ident) == macky::D3D_OK);
    assert(std::memcmp(ident.DeviceIdentifier, want, 16) == 0);

    std::string p;
    assert(macky::GuestSpecialFolderPath(0x05, p) && p == "C:\\Users\\macky\\Documents");
    assert(macky::GuestSpecialFolderPath(0x8005, p) && p == "C:\\Users\\macky\\Documents"); // CSIDL_FLAG_CREATE ignored
    assert(macky::GuestSpecialFolderPath(0x1C, p) && p == "C:\\Users\\macky\\AppData\\Local");
    assert(macky::GuestSpecialFolderPath(0x24, p) && p == "C:\\Windows");
    assert(!macky::GuestSpecialFolderPath(0x77, p));
    std::cout << "[test_x86_shims_ui] metrics, GUID and folder tables OK.\n";
}

void TestSpiAndMetrics() {
    macky::ResetUiSystemStateForTests();
    macky::SetHostPrimaryDisplaySize(1512, 982);
    Harness h;
    const int a_action = 0, a_param = 1, a_pv = 2, a_flags = 3, a_idx = 4;
    const int s_wheel = h.Call("SystemParametersInfoA", {a_action, a_param, a_pv, a_flags});
    const int s_wheel_err = h.Call("GetLastError");
    // Work area, sticky keys get/set/get, screensaver, unknown action, bad cbSize.
    const int b_action = 5, b_param = 6, b_pv = 7, b_flags = 8;
    const int s_area = h.Call("SystemParametersInfoA", {b_action, b_param, b_pv, b_flags});
    const int c_action = 9, c_param = 10, c_pv = 11;
    const int s_sticky_get = h.Call("SystemParametersInfoA", {c_action, c_param, c_pv, a_flags});
    const int d_action = 12;
    const int s_sticky_set = h.Call("SystemParametersInfoA", {d_action, c_param, c_pv, a_flags});
    const int s_sticky_get2 = h.Call("SystemParametersInfoA", {c_action, c_param, c_pv, a_flags});
    const int e_action = 13, e_param = 14;
    const int s_unknown = h.Call("SystemParametersInfoA", {e_action, e_param, a_pv, a_flags});
    const int s_unknown_err = h.Call("GetLastError");
    const int f_param = 15; // wrong cbSize
    const int s_badsize = h.Call("SystemParametersInfoA", {c_action, f_param, c_pv, a_flags});
    const int s_screensave = h.Call("SystemParametersInfoA", {16, a_param, 19, a_flags}); // slot 16 holds action 0x10
    const int m_cx = h.Call("GetSystemMetrics", {a_idx});
    const int m_wheel = h.Call("GetSystemMetrics", {17});
    const int m_vs = h.Call("GetSystemMetrics", {18});
    h.Load();

    const uint32_t buf = h.Alloc(64), area = h.Alloc(16), sticky = h.Alloc(8), bad = h.Alloc(8);
    h.SetArg(a_action, 0x68); h.SetArg(a_param, 0); h.SetArg(a_pv, buf); h.SetArg(a_flags, 0);
    h.SetArg(b_action, 0x30); h.SetArg(b_param, 0); h.SetArg(b_pv, area); h.SetArg(b_flags, 0);
    h.SetArg(c_action, 0x3A); h.SetArg(c_param, 8); h.SetArg(c_pv, sticky);
    h.SetArg(d_action, 0x3B);
    h.SetArg(e_action, 0x9999); h.SetArg(e_param, 0);
    h.SetArg(f_param, 12);
    h.SetArg(16, 0x10); h.SetArg(19, h.Alloc(4));
    h.SetArg(a_idx, 0); h.SetArg(17, 75); h.SetArg(18, 78);
    h.exec.WriteGuestU32(sticky, 8u); // STICKYKEYS.cbSize
    h.exec.WriteGuestU32(buf, 0xDEADBEEFu);
    (void)bad;
    // The sticky-keys round trip: the game clears HOTKEYACTIVE (bit 1) and expects to read it back.
    h.Run();

    assert(h.Result(s_wheel) == 1u);
    assert(h.Rd(buf) == 3u);                   // wheel: 3 lines per notch
    (void)s_wheel_err;
    assert(h.Result(s_area) == 1u);
    assert(h.Rd(area + 0) == 0u && h.Rd(area + 4) == 0u && h.Rd(area + 8) == 1512u && h.Rd(area + 12) == 982u);
    assert(h.Result(s_sticky_get) == 1u);
    assert(h.Result(s_sticky_set) == 1u);      // writes back the same flags we just read
    assert(h.Result(s_sticky_get2) == 1u);
    assert(h.Rd(sticky + 4) == 0x1FEu);
    assert(h.Result(s_unknown) == 0u && h.Result(s_unknown_err) == 87u);
    assert(h.Result(s_badsize) == 0u);
    assert(h.Result(s_screensave) == 1u);
    assert(h.Result(m_cx) == 1512u);
    assert(h.Result(m_wheel) == 1u);
    assert(h.Result(m_vs) == 1512u);
    macky::SetHostPrimaryDisplaySize(0, 0);
    std::cout << "[test_x86_shims_ui] SystemParametersInfoA / GetSystemMetrics through guest calls OK.\n";
}

void TestSpiStoresWhatTheGameWrites() {
    macky::ResetUiSystemStateForTests();
    Harness h;
    // set filter keys, read back; set wheel to 7, read back.
    const int set_fk = h.Call("SystemParametersInfoA", {0, 1, 2, 3});
    const int get_fk = h.Call("SystemParametersInfoA", {4, 1, 5, 3});
    const int set_wh = h.Call("SystemParametersInfoA", {6, 7, 8, 3});
    const int get_wh = h.Call("SystemParametersInfoA", {9, 3, 10, 3});
    h.Load();
    const uint32_t w = h.Alloc(24), r = h.Alloc(24), out = h.Alloc(4);
    const uint32_t fk[6] = {24, 0x7Fu, 100, 200, 300, 400};
    h.exec.WriteGuestBytes(w, fk, sizeof(fk));
    const uint32_t blank[6] = {24, 0, 0, 0, 0, 0};
    h.exec.WriteGuestBytes(r, blank, sizeof(blank));
    h.SetArg(0, 0x33); h.SetArg(1, 24); h.SetArg(2, w); h.SetArg(3, 0);
    h.SetArg(4, 0x32); h.SetArg(5, r);
    h.SetArg(6, 0x69); h.SetArg(7, 7); h.SetArg(8, 0);
    h.SetArg(9, 0x68); h.SetArg(10, out);
    h.Run();
    assert(h.Result(set_fk) == 1u && h.Result(get_fk) == 1u);
    for (int i = 1; i < 6; ++i) assert(h.Rd(r + 4u * static_cast<uint32_t>(i)) == fk[i]);
    assert(h.Result(set_wh) == 1u && h.Result(get_wh) == 1u && h.Rd(out) == 7u);
    macky::ResetUiSystemStateForTests();
    std::cout << "[test_x86_shims_ui] SPI set/get keeps what the game writes OK.\n";
}

void TestGuidStrings() {
    macky::ResetUiSystemStateForTests();
    Harness h;
    const int iid_ok = h.Call("IIDFromString", {0, 1});
    const int iid_lower = h.Call("IIDFromString", {2, 3});
    const int iid_bad = h.Call("IIDFromString", {4, 5});
    const int iid_null = h.Call("IIDFromString", {6, 7});
    const int clsid_bad = h.Call("CLSIDFromString", {8, 9});
    const int clsid_ok = h.Call("CLSIDFromString", {0, 10});
    const int fmt_ok = h.Call("StringFromGUID2", {1, 11, 12});
    const int fmt_small = h.Call("StringFromGUID2", {1, 13, 14});
    h.Load();
    const uint32_t s_ok = h.AllocWide(u"{D7B71E3E-4251-11CF-6A6C-2A3200C2CB35}");
    const uint32_t s_lower = h.AllocWide(u"{d7b71e3e-4251-11cf-6a6c-2a3200c2cb35}");
    const uint32_t s_bad = h.AllocWide(u"not a guid");
    const uint32_t g_ok = h.Alloc(16), g_lower = h.Alloc(16), g_bad = h.Alloc(16), g_null = h.Alloc(16), g_cbad = h.Alloc(16),
                   g_cok = h.Alloc(16), text = h.Alloc(128), text_small = h.Alloc(128);
    std::vector<uint8_t> ff(16, 0xFF);
    h.exec.WriteGuestBytes(g_bad, ff.data(), 16);
    h.exec.WriteGuestBytes(g_null, ff.data(), 16);
    h.exec.WriteGuestBytes(g_cbad, ff.data(), 16);
    h.SetArg(0, s_ok); h.SetArg(1, g_ok);
    h.SetArg(2, s_lower); h.SetArg(3, g_lower);
    h.SetArg(4, s_bad); h.SetArg(5, g_bad);
    h.SetArg(6, 0); h.SetArg(7, g_null);
    h.SetArg(8, s_bad); h.SetArg(9, g_cbad);
    h.SetArg(10, g_cok);
    h.SetArg(11, text); h.SetArg(12, 39);
    h.SetArg(13, text_small); h.SetArg(14, 38);
    h.Run();
    const uint8_t want[16] = {0x3E, 0x1E, 0xB7, 0xD7, 0x51, 0x42, 0xCF, 0x11, 0x6A, 0x6C, 0x2A, 0x32, 0x00, 0xC2, 0xCB, 0x35};
    uint8_t got[16];
    assert(h.Result(iid_ok) == 0u);
    h.exec.ReadGuestBytes(g_ok, got, 16); assert(std::memcmp(got, want, 16) == 0);
    assert(h.Result(iid_lower) == 0u);
    h.exec.ReadGuestBytes(g_lower, got, 16); assert(std::memcmp(got, want, 16) == 0);
    assert(h.Result(iid_bad) == 0x80040151u); // CO_E_IIDSTRING, output zeroed
    h.exec.ReadGuestBytes(g_bad, got, 16); for (uint8_t b : got) assert(b == 0);
    assert(h.Result(iid_null) == 0u);          // NULL string: GUID_NULL
    h.exec.ReadGuestBytes(g_null, got, 16); for (uint8_t b : got) assert(b == 0);
    assert(h.Result(clsid_bad) == 0x800401F3u); // CO_E_CLASSSTRING
    assert(h.Result(clsid_ok) == 0u);
    h.exec.ReadGuestBytes(g_cok, got, 16); assert(std::memcmp(got, want, 16) == 0);
    assert(h.Result(fmt_ok) == 39u);
    assert(h.RdWide(text) == u"{D7B71E3E-4251-11CF-6A6C-2A3200C2CB35}");
    assert(h.Result(fmt_small) == 0u);          // buffer too small: nothing written
    assert(h.RdWide(text_small).empty());
    (void)kEInvalidArg;
    std::cout << "[test_x86_shims_ui] IIDFromString / CLSIDFromString / StringFromGUID2 OK.\n";
}

void TestFoldersAndMalloc() {
    macky::ResetUiSystemStateForTests();
    Harness h;
    const int docs = h.Call("SHGetFolderPathA", {0, 1, 2, 3, 4});
    const int local = h.Call("SHGetFolderPathW", {0, 5, 2, 3, 6});
    const int bad = h.Call("SHGetFolderPathA", {0, 7, 2, 3, 4});
    const int special = h.Call("SHGetSpecialFolderPathA", {0, 8, 9, 3});
    const int special_bad = h.Call("SHGetSpecialFolderPathA", {0, 8, 7, 3});
    const int loc = h.Call("SHGetSpecialFolderLocation", {0, 1, 10});
    const int sh_malloc = h.Call("SHGetMalloc", {13});
    // pMalloc->Alloc(0x100) through the vtable: eax = [slot13] (= &pMalloc); eax = [eax]; ecx = [eax];
    // push 0x100; push eax; call [ecx + 0xC].
    std::vector<uint8_t> alloc = {0xA1};
    for (int i = 0; i < 4; ++i) alloc.push_back(static_cast<uint8_t>((kArgs + 4u * 13u) >> (8 * i)));
    for (uint8_t c : {0x8B, 0x00, 0x8B, 0x08, 0x68, 0x00, 0x01, 0x00, 0x00, 0x50, 0xFF, 0x51, 0x0C}) alloc.push_back(c);
    const int m_alloc = h.Raw(alloc);
    h.Load();
    const uint32_t dst = h.Alloc(260), dst2 = h.Alloc(260), dstw = h.Alloc(520), pidl_out = h.Alloc(4), mal_out = h.Alloc(4);
    h.SetArg(0, 0); h.SetArg(1, 5); h.SetArg(2, 0); h.SetArg(3, 0); h.SetArg(4, dst);
    h.SetArg(5, 0x1C); h.SetArg(6, dstw);
    h.SetArg(7, 0x99); h.SetArg(8, dst2); h.SetArg(9, 0x24);
    h.SetArg(10, pidl_out); h.SetArg(13, mal_out);
    h.Run();

    assert(h.Result(docs) == 0u && h.RdStr(dst) == "C:\\Users\\macky\\Documents");
    assert(h.Result(local) == 0u && h.RdWide(dstw) == u"C:\\Users\\macky\\AppData\\Local");
    assert(h.Result(bad) == kEInvalidArg);
    assert(h.Result(special) == 1u);
    assert(h.RdStr(dst2) == "C:\\Windows");
    assert(h.Result(special_bad) == 0u);
    assert(h.Result(loc) == 0u && h.Rd(pidl_out) != 0u);
    assert(h.Rd(h.Rd(pidl_out)) == 5u);
    assert(h.Result(sh_malloc) == 0u && h.Rd(mal_out) != 0u);
    const uint32_t block = h.Result(m_alloc);
    assert(block != 0u && h.exec.HeapBlockSize(block) == 0x100u);
    std::cout << "[test_x86_shims_ui] SHGetFolderPath*, SHGetSpecialFolder*, SHGetMalloc/IMalloc::Alloc OK.\n";
}

void TestClipboardCopyFromGame() {
    macky::ResetUiSystemStateForTests();
    macky::win32wnd::UsePrivateHostPasteboard(true); // never the user's clipboard
    Harness h;
    const int empty_closed = h.Call("EmptyClipboard");
    const int empty_err = h.Call("GetLastError");
    const int close_closed = h.Call("CloseClipboard");
    const int open = h.Call("OpenClipboard", {0});
    const int empty = h.Call("EmptyClipboard");
    const int set_a = h.Call("SetClipboardData", {1, 2});
    const int set_w = h.Call("SetClipboardData", {3, 4});
    const int avail_text = h.Call("IsClipboardFormatAvailable", {1});
    const int avail_other = h.Call("IsClipboardFormatAvailable", {5});
    const int close = h.Call("CloseClipboard");
    h.Load();
    // cp1252 bytes: "Hola\r\nmundo \xF1 \x80" (n tilde, euro sign)
    const uint32_t ansi = h.AllocStr("Hola\r\nmundo \xF1 \x80");
    const uint32_t wide = h.AllocWide(u"Hola\r\nmundo \u00F1 \u20AC");
    h.SetArg(0, 0); h.SetArg(1, 1); h.SetArg(2, ansi); h.SetArg(3, 13); h.SetArg(4, wide); h.SetArg(5, 49161); // custom format id
    const int64_t before = macky::win32wnd::HostPasteboardChangeCount();
    h.Run();
    assert(h.Result(empty_closed) == 0u && h.Result(empty_err) == 1418u);
    assert(h.Result(close_closed) == 0u);
    assert(h.Result(open) == 1u && h.Result(empty) == 1u);
    assert(h.Result(set_a) == ansi && h.Result(set_w) == wide);
    assert(h.Result(avail_text) == 1u && h.Result(avail_other) == 0u);
    assert(h.Result(close) == 1u);
    std::u16string got;
    assert(macky::win32wnd::HostPasteboardGetText(&got));
    assert(macky::win32wnd::Utf16ToUtf8(got) == "Hola\nmundo \xC3\xB1 \xE2\x82\xAC"); // LF on the Mac side
    assert(macky::win32wnd::HostPasteboardChangeCount() > before);
    macky::win32wnd::UsePrivateHostPasteboard(false);
    std::cout << "[test_x86_shims_ui] clipboard: the game copies text (CF_TEXT + CF_UNICODETEXT) OK.\n";
}

void TestClipboardPasteIntoGame() {
    macky::ResetUiSystemStateForTests();
    macky::win32wnd::UsePrivateHostPasteboard(true); // never the user's clipboard
    macky::win32wnd::HostPasteboardSetText(macky::win32wnd::Utf8ToUtf16("Pega \xC3\xA9 \xE2\x82\xAC\nlinea"));
    Harness h;
    const int avail_a = h.Call("IsClipboardFormatAvailable", {0});
    const int avail_w = h.Call("IsClipboardFormatAvailable", {1});
    const int avail_bmp = h.Call("IsClipboardFormatAvailable", {2});
    const int get_closed = h.Call("GetClipboardData", {1});
    const int get_closed_err = h.Call("GetLastError");
    const int open = h.Call("OpenClipboard", {3});
    const int get_w = h.Call("GetClipboardData", {1});
    const int get_a = h.Call("GetClipboardData", {0});
    const int get_bmp = h.Call("GetClipboardData", {2});
    const int close = h.Call("CloseClipboard");
    const int viewer1 = h.Call("SetClipboardViewer", {4});
    const int viewer2 = h.Call("SetClipboardViewer", {5});
    const int chain = h.Call("ChangeClipboardChain", {5, 4});
    const int chain_missing = h.Call("ChangeClipboardChain", {6, 4});
    h.Load();
    // The first viewer is a real window (WM_DRAWCLIPBOARD is posted to its thread's queue).
    constexpr uint32_t kViewerTid = 0x77u;
    macky::win32wnd::Window vw;
    vw.owner_tid = kViewerTid;
    const uint32_t viewer_hwnd = static_cast<uint32_t>(h.exec.Windows().CreateWindow(vw));
    h.SetArg(0, 1); h.SetArg(1, 13); h.SetArg(2, 2); h.SetArg(3, 0); h.SetArg(4, viewer_hwnd); h.SetArg(5, 0x2222); h.SetArg(6, 0x3333);
    h.Run();
    assert(h.Result(avail_a) == 1u && h.Result(avail_w) == 1u && h.Result(avail_bmp) == 0u);
    assert(h.Result(get_closed) == 0u && h.Result(get_closed_err) == 1418u);
    assert(h.Result(open) == 1u);
    const uint32_t hw = h.Result(get_w), ha = h.Result(get_a);
    assert(hw != 0u && ha != 0u && h.Result(get_bmp) == 0u);
    assert(h.RdWide(hw) == u"Pega \u00E9 \u20AC\r\nlinea");     // CRLF for Windows
    assert(h.RdStr(ha) == "Pega \xE9 \x80\r\nlinea");           // cp1252
    assert(h.Result(close) == 1u);
    assert(h.Result(viewer1) == 0u && h.Result(viewer2) == viewer_hwnd); // returns the next viewer in the chain
    assert(h.Result(chain) == 1u && h.Result(chain_missing) == 0u);
    // SetClipboardViewer posted WM_DRAWCLIPBOARD to the new viewer (Windows does too, on registration).
    macky::win32wnd::Message m;
    assert(h.exec.Windows().NextMessage(kViewerTid, 0, 0, 0, true, 0, nullptr, m));
    assert(m.hwnd == viewer_hwnd && m.message == macky::win32wnd::WM_DRAWCLIPBOARD);
    macky::win32wnd::UsePrivateHostPasteboard(false);
    std::cout << "[test_x86_shims_ui] clipboard: the game pastes text (conversion, formats, viewer chain) OK.\n";
}

void TestClipboardHandleFromPasteboard() {
    macky::ResetUiSystemStateForTests();
    macky::win32wnd::UsePrivateHostPasteboard(true); // never the user's clipboard
    macky::win32wnd::HostPasteboardSetText(u"uno");
    Harness h;
    h.Call("OpenClipboard", {0});
    const int first = h.Call("GetClipboardData", {1});
    h.Call("CloseClipboard");
    h.Load();
    h.SetArg(0, 0); h.SetArg(1, 13);
    h.Run();
    assert(h.RdWide(h.Result(first)) == u"uno");
    macky::win32wnd::UsePrivateHostPasteboard(false);
    std::cout << "[test_x86_shims_ui] clipboard: handles built from the pasteboard OK.\n";
}

// Another Mac app copies while the game runs. Sims 2 pastes from the copy it caches on WM_DRAWCLIPBOARD
// (its clipboard window 0x10bf887 reads CF_UNICODETEXT only then), so the viewer chain must hear of
// outside copies, not only of the game's own (sims2-mac#20).
void TestClipboardHostChangeModel() {
    using macky::win32wnd::Clipboard;
    int64_t count = 7;
    std::u16string board;
    macky::win32wnd::HostWindowHooks hooks;
    hooks.get_clipboard_text = [&](std::u16string* out) { if (out) *out = board; return !board.empty(); };
    hooks.set_clipboard_text = [&](const std::u16string& t) { board = t; ++count; return true; };
    hooks.clipboard_change_count = [&] { return count; };
    Clipboard cb;
    assert(cb.HostPollDue(1000));
    assert(!cb.TakeHostChange(hooks));       // first look: baseline only
    ++count;                                 // another app copies
    assert(!cb.HostPollDue(1100));           // within kHostPollMs: the pump does not read the counter
    assert(cb.HostPollDue(1000 + Clipboard::kHostPollMs));
    assert(cb.TakeHostChange(hooks));        // heard once...
    assert(!cb.TakeHostChange(hooks));       // ...not twice
    assert(cb.Open(1, 2) && cb.Empty(2));
    assert(cb.SetText(u"del juego", hooks)); // the guest's own copy moves the counter too
    assert(cb.Close(2));
    assert(!cb.TakeHostChange(hooks));       // CloseClipboard already told the viewers
    ++count;
    cb.NoteHostChange(hooks);                // e.g. SetClipboardViewer, which sends its own WM_DRAWCLIPBOARD
    assert(!cb.TakeHostChange(hooks));
    // Custom text hooks without a counter: no outside copies to hear of.
    macky::win32wnd::HostWindowHooks no_counter = hooks;
    no_counter.clipboard_change_count = nullptr;
    Clipboard cb2;
    assert(!cb2.TakeHostChange(no_counter));
    ++count;
    assert(!cb2.TakeHostChange(no_counter));
    std::cout << "[test_x86_shims_ui] clipboard: outside copies seen once per change, own copies ignored OK.\n";
}

void TestClipboardCopyFromMacReachesGame() {
    macky::ResetUiSystemStateForTests();
    macky::win32wnd::UsePrivateHostPasteboard(true); // never the user's clipboard
    macky::win32wnd::HostPasteboardSetText(u"antes");
    Harness h;
    h.exec.GuestClipboard().SetHostPollIntervalMs(0);
    const int viewer = h.Call("SetClipboardViewer", {0});
    const int open = h.Call("OpenClipboard", {1});
    h.Call("EmptyClipboard");
    h.Call("SetClipboardData", {2, 3});
    const int close = h.Call("CloseClipboard");
    const int peek = h.Call("PeekMessageA", {4, 1, 1, 1, 1}); // the pump polls the pasteboard
    h.Load();
    constexpr uint32_t kViewerTid = 0x78u;
    macky::win32wnd::Window vw;
    vw.owner_tid = kViewerTid;
    const uint32_t viewer_hwnd = static_cast<uint32_t>(h.exec.Windows().CreateWindow(vw));
    const uint32_t wide = h.AllocWide(u"Jos\u00E9 del juego");
    const uint32_t msg = h.Alloc(28);
    h.SetArg(0, viewer_hwnd); h.SetArg(1, 0); h.SetArg(2, 13); h.SetArg(3, wide); h.SetArg(4, msg);
    h.Run();
    assert(h.Result(viewer) == 0u && h.Result(open) == 1u && h.Result(close) == 1u && h.Result(peek) == 0u);
    auto drawclipboards = [&] {
        int n = 0;
        macky::win32wnd::Message m;
        while (h.exec.Windows().NextMessage(kViewerTid, 0, 0, 0, true, 0, nullptr, m)) {
            assert(m.hwnd == viewer_hwnd && m.message == macky::win32wnd::WM_DRAWCLIPBOARD);
            ++n;
        }
        return n;
    };
    // Registration + the game's own copy; the pump's poll adds nothing for the game's own text.
    assert(drawclipboards() == 2);
    std::u16string got;
    assert(macky::win32wnd::HostPasteboardGetText(&got) && got == u"Jos\u00E9 del juego"); // game -> Mac
    macky::PollHostClipboard(h.exec);
    assert(drawclipboards() == 0);
    // Mac -> game: another app copies; the next pump tells the chain once.
    macky::win32wnd::HostPasteboardSetText(u"Jos\u00E9 desde el Mac");
    macky::PollHostClipboard(h.exec);
    assert(drawclipboards() == 1);
    macky::PollHostClipboard(h.exec);
    assert(drawclipboards() == 0);
    macky::win32wnd::UsePrivateHostPasteboard(false);
    std::cout << "[test_x86_shims_ui] clipboard: a Mac copy reaches the viewer chain, the game's copy reaches the Mac OK.\n";
}

} // namespace

// The Windows / hardware seed reaches a 32-bit guest: its first registry call seeds
// (macky::WindowsRegistrySeed), CentralProcessor\0 matches the CPUID this executor answers, the
// keys Sims 2 asked for exist at their plain paths (one view, no Wow6432Node), the game's own HKLM
// keys are still found and the game's saved HKCU value wins over the seed.
void TestRegistrySeedX86() {
    namespace fs = std::filesystem;
    macky::Win32Registry& reg = macky::Win32Registry::Instance();
    reg.Clear();
    const fs::path hkcu_file = fs::temp_directory_path() / "macky_test_x86_registry_seed_hkcu.json";
    fs::remove(hkcu_file);
    reg.EnableHkcuPersistence(hkcu_file.string());
    // What the game repo writes before running the guest (sims2-mac SeedSims2Registry) and what a
    // previous session saved in HKCU.
    macky::HKEY k = nullptr;
    assert(macky::RegCreateKeyExA(macky::HKEY_LOCAL_MACHINE, "SOFTWARE\\EA GAMES\\The Sims 2", 0, nullptr, 0,
                                  macky::KEY_ALL_ACCESS, nullptr, &k, nullptr) == 0);
    const char dir[] = "C:\\Base\\";
    assert(macky::RegSetValueExA(k, "Install Dir", 0, macky::REG_SZ, reinterpret_cast<const macky::BYTE*>(dir), sizeof(dir)) == 0);
    macky::RegCloseKey(k);
    assert(macky::RegCreateKeyExA(macky::HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings",
                                  0, nullptr, 0, macky::KEY_ALL_ACCESS, nullptr, &k, nullptr) == 0);
    const macky::DWORD saved_proxy = 1;
    assert(macky::RegSetValueExA(k, "ProxyEnable", 0, macky::REG_DWORD, reinterpret_cast<const macky::BYTE*>(&saved_proxy), 4) == 0);
    macky::RegCloseKey(k);
    auto read_file = [&] {
        std::ifstream in(hkcu_file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const std::string hkcu_before = read_file();
    assert(!hkcu_before.empty());

    Harness h;
    const int cpuid = h.Raw({0xB8, 0x01, 0x00, 0x00, 0x00, 0x0F, 0xA2}); // mov eax, 1; cpuid
    const int open_cpu = h.Call("RegOpenKeyExA", {0, 1, 2, 3, 4});
    const int q_id = h.Call("RegQueryValueExA", {20, 5, 2, 6, 7, 8});
    const int q_vendor = h.Call("RegQueryValueExA", {20, 9, 2, 6, 10, 11});
    const int q_mhz = h.Call("RegQueryValueExA", {20, 12, 2, 6, 13, 14});
    const int q_id_w = h.Call("RegQueryValueExW", {20, 15, 2, 6, 16, 17});
    const int q_name = h.Call("RegQueryValueExA", {20, 35, 2, 6, 36, 37});
    const int open_d3d = h.Call("RegOpenKeyExW", {0, 18, 2, 3, 19});
    const int open_game = h.Call("RegOpenKeyExA", {0, 22, 2, 3, 23});
    const int q_dir = h.Call("RegQueryValueExA", {24, 25, 2, 6, 26, 27});
    const int open_inet = h.Call("RegOpenKeyExA", {28, 29, 2, 3, 30});
    const int q_proxy = h.Call("RegQueryValueExA", {31, 32, 2, 6, 33, 34});
    h.Load();
    auto out_slot = [](int i) { return kArgs + 4u * static_cast<uint32_t>(i); };
    auto buf = [&](int buf_arg, int cb_arg, uint32_t n) {
        h.SetArg(buf_arg, h.Alloc(n));
        const uint32_t cb = h.Alloc(4);
        h.exec.WriteGuestU32(cb, n);
        h.SetArg(cb_arg, cb);
    };
    h.SetArg(0, 0x80000002u); // HKEY_LOCAL_MACHINE
    h.SetArg(1, h.AllocStr("HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0"));
    h.SetArg(2, 0);
    h.SetArg(3, 0x20019u); // KEY_READ
    h.SetArg(4, out_slot(20));
    h.SetArg(5, h.AllocStr("Identifier"));
    h.SetArg(6, h.Alloc(4));
    buf(7, 8, 128);
    h.SetArg(9, h.AllocStr("VendorIdentifier"));
    buf(10, 11, 64);
    h.SetArg(12, h.AllocStr("~MHz"));
    buf(13, 14, 4);
    h.SetArg(15, h.AllocWide(u"Identifier"));
    buf(16, 17, 256);
    h.SetArg(18, h.AllocWide(u"SOFTWARE\\Microsoft\\Direct3D"));
    h.SetArg(19, out_slot(21));
    h.SetArg(22, h.AllocStr("SOFTWARE\\EA GAMES\\The Sims 2"));
    h.SetArg(23, out_slot(24));
    h.SetArg(25, h.AllocStr("Install Dir"));
    buf(26, 27, 64);
    h.SetArg(28, 0x80000001u); // HKEY_CURRENT_USER
    h.SetArg(29, h.AllocStr("Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings"));
    h.SetArg(30, out_slot(31));
    h.SetArg(32, h.AllocStr("ProxyEnable"));
    buf(33, 34, 4);
    h.SetArg(35, h.AllocStr("ProcessorNameString"));
    buf(36, 37, 128);
    h.Run();
    auto arg = [&](int i) { return h.Rd(out_slot(i)); };

    // CPUID of this executor and the registry say the same CPU.
    const uint32_t sig = h.Result(cpuid);
    assert(sig == macky::kX86CpuidSignature);
    assert(h.Result(open_cpu) == 0u);
    assert(h.Result(q_id) == 0u && h.RdStr(arg(7)) == macky::WindowsCpuIdentifier(sig));
    assert(h.RdStr(arg(7)) == "Intel64 Family 6 Model 15 Stepping 2");
    assert(h.Result(q_id_w) == 0u && h.RdWide(arg(16)) == u"Intel64 Family 6 Model 15 Stepping 2");
    assert(h.Result(q_vendor) == 0u && h.RdStr(arg(10)) == "GenuineIntel");
    assert(h.Result(q_mhz) == 0u && h.Rd(arg(13)) == 3200u);
    assert(h.Result(q_name) == 0u && !h.RdStr(arg(36)).empty());
    // Direct3D at its plain path (W API), the game's key still where the game wrote it.
    assert(h.Result(open_d3d) == 0u);
    assert(h.Result(open_game) == 0u && h.Result(q_dir) == 0u && h.RdStr(arg(26)) == "C:\\Base\\");
    // HKCU: the saved ProxyEnable = 1 is kept, and the seed did not rewrite the file.
    assert(h.Result(open_inet) == 0u && h.Result(q_proxy) == 0u && h.Rd(arg(33)) == 1u);
    assert(read_file() == hkcu_before);
    for (const std::string& m : reg.MissingReads()) {
        assert(m.find("CentralProcessor") == std::string::npos && m.find("Direct3D") == std::string::npos &&
               m.find("Internet Settings") == std::string::npos);
    }

    reg.EnableHkcuPersistence("");
    fs::remove(hkcu_file);
    reg.Clear();
    std::cout << "[test_x86_shims_ui] registry seed for an x86 guest OK.\n";
}

// One GPU identity in every place an x86 guest can read it: D3D9 GetAdapterIdentifier, DirectDraw
// GetDeviceIdentifier (v1 and v2), DxDiag_DisplayDevices.0, the registry's display class key and
// DXGI adapter 0. Apple as it is (policy "identidad de GPU"): no NVIDIA name or vendor anywhere.
void TestGpuIdentityCoherence() {
    const macky::GpuAdapterIdentity& gpu = macky::HostGpuAdapterIdentity();
    assert(!gpu.name.empty() && gpu.name.find("NVIDIA") == std::string::npos);
    assert(gpu.vendor_id == 0x106Bu || std::getenv("MACKY_DXGI_VENDOR"));
    const std::string driver = macky::UmdFileName(macky::kUmdPathWow);
    assert(driver == "macky_metal_umd32.dll");
    assert(macky::AdapterDriverVersionString() == "27.20.100.2700");
    assert(macky::AdapterDriverVersionQuad() == 0x001B001400640A8Cull);
    assert(macky::AdapterDeviceIdentifierString() == "{D7B71E3E-4251-11CF-6A6C-2A3200C2CB35}");
    char hex[16];

    // DXGI adapter 0: the source.
    {
        macky::dxgi::DxgiFactory f;
        std::unique_ptr<macky::dxgi::DxgiAdapter> a;
        if (f.EnumAdapters(0, &a) == macky::dxgi::S_OK && a) {
            macky::dxgi::DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            assert(a->Name() == gpu.name && d.DeviceId == gpu.device_id && d.SubSysId == gpu.subsys_id);
            assert(d.VendorId == 0x106Bu);   // DXGI itself; the override is applied by the bridges
        }
    }

    // D3D9.
    macky::IDirect3D9 d3d;
    macky::D3DADAPTER_IDENTIFIER9 ident{};
    assert(d3d.GetAdapterIdentifier(0, 0, &ident) == macky::D3D_OK);
    assert(ident.Driver == driver && ident.Description == gpu.name);
    assert(std::string(ident.DeviceName) == "\\\\.\\DISPLAY1");
    assert(ident.VendorId == gpu.vendor_id && ident.DeviceId == gpu.device_id);
    assert(ident.SubSysId == gpu.subsys_id && ident.Revision == gpu.revision);
    assert(ident.DriverVersion == macky::AdapterDriverVersionQuad());
    assert(std::memcmp(ident.DeviceIdentifier, macky::kAdapterDeviceIdentifier, 16) == 0);

    // DirectDraw (DDDEVICEIDENTIFIER / DDDEVICEIDENTIFIER2): the same adapter field by field.
    for (bool v2 : {false, true}) {
        const std::vector<uint8_t> b = macky::DDrawDeviceIdentifierBytes(v2);
        assert(b.size() == (v2 ? 1068u : 1064u));
        assert(std::string(reinterpret_cast<const char*>(b.data())) == driver);
        assert(std::string(reinterpret_cast<const char*>(b.data() + 512)) == gpu.name);
        uint64_t ver = 0;
        uint32_t vendor = 0, device = 0, subsys = 0, rev = 0;
        std::memcpy(&ver, b.data() + 1024, 8);
        std::memcpy(&vendor, b.data() + 1032, 4);
        std::memcpy(&device, b.data() + 1036, 4);
        std::memcpy(&subsys, b.data() + 1040, 4);
        std::memcpy(&rev, b.data() + 1044, 4);
        assert(ver == ident.DriverVersion && vendor == ident.VendorId && device == ident.DeviceId);
        assert(subsys == ident.SubSysId && rev == ident.Revision);
        assert(std::memcmp(b.data() + 1048, ident.DeviceIdentifier, 16) == 0);
    }

    // DxDiag: the strings the game reads, and the GUID it parses back with IIDFromString.
    auto dev = macky::DxDiagStringProps("DxDiag_DisplayDevices.0");
    assert(dev["szDescription"] == gpu.name && dev["szChipType"] == gpu.name);
    assert(dev["szManufacturer"] == "Apple" && dev["szDACType"] == "Integrated RAMDAC");
    std::snprintf(hex, sizeof(hex), "0x%04X", ident.VendorId);
    assert(dev["szVendorId"] == hex);
    std::snprintf(hex, sizeof(hex), "0x%04X", ident.DeviceId);
    assert(dev["szDeviceId"] == hex);
    assert(dev["szDriverName"] == driver && dev["szDriverVersion"] == "27.20.100.2700");
    uint8_t g[16];
    assert(macky::ParseGuidString(macky::RegistryWiden(dev["szDeviceIdentifier"]), g));
    assert(std::memcmp(g, ident.DeviceIdentifier, 16) == 0);
    // Video memory is unchanged: the 32-bit cap.
    assert(dev["szDisplayMemoryEnglish"] == std::to_string(macky::kMax32BitReportedVramMB) + ".0 MB");
    assert(macky::kMax32BitReportedVramMB == 2047u);

    // Registry: display class key and CentralProcessor\0, as an x86 executor seeds them.
    macky::Win32Registry::Instance().Clear();
    macky::SeedWindowsRegistry(macky::DefaultWindowsRegistryIdentity(macky::WindowsGuestArch::X86));
    auto query = [](const char* path, const char* name) {
        macky::HKEY k = nullptr;
        assert(macky::RegOpenKeyExA(macky::HKEY_LOCAL_MACHINE, path, 0, macky::KEY_READ, &k) == 0);
        char buf[512] = {};
        macky::DWORD cb = sizeof(buf) - 2, type = 0;
        assert(macky::RegQueryValueExA(k, name, nullptr, &type, reinterpret_cast<macky::BYTE*>(buf), &cb) == 0);
        macky::RegCloseKey(k);
        return std::string(buf);   // REG_MULTI_SZ: its first string
    };
    assert(query(macky::kDisplayClassKey, "DriverDesc") == gpu.name);
    std::snprintf(hex, sizeof(hex), "0x%04X", ident.VendorId);
    assert(query(macky::kDisplayClassKey, "VendorId") == hex);
    assert(query(macky::kDisplayClassKey, "DriverVersion") == dev["szDriverVersion"]);
    assert(query(macky::kDisplayClassKey, "ProviderName") == dev["szManufacturer"]);
    assert(macky::UmdFileName(query(macky::kDisplayClassKey, "UserModeDriverNameWow").c_str()) == driver);
    const std::string cpu = query("HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString");
    assert(cpu == macky::HostCpuName());
    assert(macky::DxDiagStringProps("DxDiag_SystemInfo")["szProcessorEnglish"] == cpu);
    macky::Win32Registry::Instance().Clear();
    std::cout << "[test_x86_shims_ui] GPU identity: \"" << gpu.name << "\" vendor " << dev["szVendorId"] << " device "
              << dev["szDeviceId"] << ", " << driver << " " << dev["szDriverVersion"] << ", CPU \"" << cpu
              << "\", same in D3D9, DirectDraw, DxDiag, DXGI and the registry OK.\n";
}

// One Windows for the x86 guest: GetVersionExA / GetVersion (the executor's own answer, read through
// real guest code), the registry CurrentVersion key and DxDiag all say Windows 7 SP1, 6.1.7601.
void TestWindowsVersionX86() {
    const macky::WindowsOsVersion os = macky::DefaultWindowsOsVersion(macky::WindowsGuestArch::X86);
    assert(os.major == 6 && os.minor == 1 && os.build == 7601 && os.csd_version == "Service Pack 1");
    assert(os.current_version == "6.1" && !os.nt10_values);

    Harness h;
    const int gv = h.Call("GetVersionExA", {0});
    const int gv_short = h.Call("GetVersion");
    h.Load();
    const uint32_t info = h.Alloc(148);
    h.SetArg(0, info);
    h.exec.WriteGuestU32(info, 148u); // OSVERSIONINFOA::dwOSVersionInfoSize
    h.Run();
    assert(h.Result(gv) == 1u);
    assert(h.Rd(info + 4) == os.major && h.Rd(info + 8) == os.minor && h.Rd(info + 12) == os.build);
    assert(h.Rd(info + 16) == 2u); // VER_PLATFORM_WIN32_NT
    const uint32_t v = h.Result(gv_short); // low word: major | minor << 8, high word: build
    assert((v & 0xFFu) == os.major && ((v >> 8) & 0xFFu) == os.minor && (v >> 16) == os.build);

    macky::Win32Registry::Instance().Clear();
    macky::SeedWindowsRegistry(macky::DefaultWindowsRegistryIdentity(macky::WindowsGuestArch::X86));
    auto query = [](const char* name, bool* present = nullptr) {
        macky::HKEY k = nullptr;
        assert(macky::RegOpenKeyExA(macky::HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0,
                                    macky::KEY_READ, &k) == 0);
        char buf[256] = {};
        macky::DWORD cb = sizeof(buf) - 2, type = 0;
        const long rc = macky::RegQueryValueExA(k, name, nullptr, &type, reinterpret_cast<macky::BYTE*>(buf), &cb);
        macky::RegCloseKey(k);
        if (present) *present = rc == 0;
        return std::string(buf);
    };
    assert(query("CurrentBuild") == std::to_string(v >> 16) && query("CurrentBuildNumber") == query("CurrentBuild"));
    assert(query("CurrentVersion") == std::to_string(v & 0xFFu) + "." + std::to_string((v >> 8) & 0xFFu));
    assert(query("ProductName") == "Windows 7 Professional" && query("CSDVersion") == "Service Pack 1");
    bool present = true;
    query("CurrentMajorVersionNumber", &present);
    assert(!present); // Windows 7 has no such value

    // DxDiag: same numbers, and szOSEnglish is written (it used to be swallowed by a comment).
    auto sys = macky::DxDiagStringProps("DxDiag_SystemInfo");
    assert(sys.count("szOSEnglish") && sys.count("szOSExEnglish"));
    assert(sys["szOSEnglish"] == "Windows 7 Professional 64-bit (6.1, Build 7601)");
    assert(sys["szOSExEnglish"] == sys["szOSEnglish"] + " Service Pack 1");
    assert(sys["szOSEnglish"].find("Build " + std::to_string(v >> 16) + ")") != std::string::npos);
    assert(sys["szOSEnglish"].find(query("ProductName")) == 0 && sys["szCSDVersion"] == query("CSDVersion"));
    macky::Win32Registry::Instance().Clear();
    std::cout << "[test_x86_shims_ui] Windows version: GetVersionEx, registry and DxDiag all 6.1.7601 SP1 OK.\n";
}

int main() {
    TestPureHelpers();
    TestSpiAndMetrics();
    TestSpiStoresWhatTheGameWrites();
    TestGuidStrings();
    TestFoldersAndMalloc();
    TestClipboardCopyFromGame();
    TestClipboardPasteIntoGame();
    TestClipboardHandleFromPasteboard();
    TestClipboardHostChangeModel();
    TestClipboardCopyFromMacReachesGame();
    TestRegistrySeedX86();
    TestGpuIdentityCoherence();
    TestWindowsVersionX86();
    std::cout << "[test_x86_shims_ui] all OK.\n";
    return 0;
}
