// DxDiag COM provider for guest code (CLSID_DxDiagProvider): a fixed tree of containers and
// properties describing the emulated machine. Games read the video memory size from
// DxDiag_DisplayDevices.0 (The Sims 2 falls back to 32 MB of texture memory without it,
// which makes it load every UI image at 1/64 of its size).

#include "x86_shims_dxdiag.hpp"

#include "macky/win32_registry.hpp"
#include "macky/win32_system.hpp"

#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kOk = 0, kInvalidArg = 0x80070057u, kNoInterface = 0x80004002u, kPointer = 0x80004003u;

struct Prop {
    enum Type { kStr, kU4, kBool } type = kStr;
    std::string str;
    uint32_t u4 = 0;
};

struct Node {
    std::vector<std::pair<std::string, int>> children; // name -> node index
    std::vector<std::pair<std::string, Prop>> props;
};

struct DxDiag {
    std::vector<Node> nodes;
    uint32_t provider_vtbl = 0, container_vtbl = 0;

    int Add(int parent, const std::string& name) {
        nodes.push_back({});
        const int id = static_cast<int>(nodes.size()) - 1;
        if (parent >= 0) nodes[parent].children.push_back({name, id});
        return id;
    }
    void Str(int n, const std::string& k, const std::string& v) { Prop p; p.type = Prop::kStr; p.str = v; nodes[n].props.push_back({k, p}); }
    void U4(int n, const std::string& k, uint32_t v) { Prop p; p.type = Prop::kU4; p.u4 = v; nodes[n].props.push_back({k, p}); }
    void Bool(int n, const std::string& k, bool v) { Prop p; p.type = Prop::kBool; p.u4 = v; nodes[n].props.push_back({k, p}); }
};

std::string ReadWide(X86HybridExecutor& e, uint32_t va) {
    std::string s;
    for (uint32_t i = 0; va && i < 512; ++i) {
        uint16_t c = 0;
        if (!e.ReadGuestBytes(va + i * 2, &c, 2) || !c) break;
        s.push_back(static_cast<char>(c < 0x80 ? c : '?'));
    }
    return s;
}

void WriteWide(X86HybridExecutor& e, uint32_t va, uint32_t cch, const std::string& s) {
    if (!va || !cch) return;
    const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(s.size()), cch - 1);
    for (uint32_t i = 0; i < n; ++i) { const uint16_t c = static_cast<uint8_t>(s[i]); e.WriteGuestBytes(va + i * 2, &c, 2); }
    const uint16_t z = 0;
    e.WriteGuestBytes(va + n * 2, &z, 2);
}

uint32_t NewObject(X86HybridExecutor& e, uint32_t vtbl, int node) {
    const uint32_t obj = e.GuestAlloc(16);
    if (!obj) return 0;
    e.WriteGuestU32(obj, vtbl);
    e.WriteGuestU32(obj + 4, 1);
    e.WriteGuestU32(obj + 8, static_cast<uint32_t>(node));
    return obj;
}

int NodeOf(X86HybridExecutor& e, uint32_t obj) {
    uint32_t n = 0;
    e.ReadGuestU32(obj + 8, n);
    return static_cast<int>(n);
}

bool PopN(HybridCpuState& cpu, X86HybridExecutor& e, uint32_t* out, int n) {
    for (int i = 0; i < n; ++i) if (!e.Pop32(cpu, out[i])) return false;
    return true;
}

std::shared_ptr<DxDiag> BuildTree() {
    auto d = std::make_shared<DxDiag>();
    const int root = d->Add(-1, "");
    const int sys = d->Add(root, "DxDiag_SystemInfo");
    // The Windows the x86 executor reports (GetVersionEx, registry): one source, DefaultWindowsOsVersion.
    const WindowsOsVersion os = DefaultWindowsOsVersion(WindowsGuestArch::X86);
    d->U4(sys, "dwOSMajorVersion", os.major); d->U4(sys, "dwOSMinorVersion", os.minor); d->U4(sys, "dwOSBuildNumber", os.build);
    d->Str(sys, "szOSEnglish", WindowsOsEnglish(os)); d->Str(sys, "szOSExEnglish", WindowsOsExEnglish(os));
    d->Str(sys, "szCSDVersion", os.csd_version);
    d->U4(sys, "dwDirectXVersionMajor", 9); d->U4(sys, "dwDirectXVersionMinor", 0); d->Str(sys, "szDirectXVersionLetter", "c");
    d->Str(sys, "szDirectXVersionEnglish", "DirectX 9.0c"); d->Str(sys, "szProcessorEnglish", HostCpuName()); // = registry ProcessorNameString
    d->Str(sys, "szPhysicalMemoryEnglish", "4096MB RAM"); // matches GlobalMemoryStatus (4095 MB)
    const int disp = d->Add(root, "DxDiag_DisplayDevices");
    const int dev = d->Add(disp, "0");
    const std::string vram_text = std::to_string(macky::kMax32BitReportedVramMB) + ".0 MB";
    // The Mac's GPU as D3D9 GetAdapterIdentifier, DirectDraw, DXGI and the registry report it
    // (HostGpuAdapterIdentity, win32_registry.hpp). Only the memory is capped for 32-bit games.
    const GpuAdapterIdentity& gpu = HostGpuAdapterIdentity();
    char vendor[16], device[16], subsys[16], revision[16];
    std::snprintf(vendor, sizeof(vendor), "0x%04X", gpu.vendor_id);
    std::snprintf(device, sizeof(device), "0x%04X", gpu.device_id);
    std::snprintf(subsys, sizeof(subsys), "0x%08X", gpu.subsys_id);
    std::snprintf(revision, sizeof(revision), "0x%04X", gpu.revision);
    d->Str(dev, "szDescription", gpu.name); d->Str(dev, "szManufacturer", kAdapterManufacturer);
    d->Str(dev, "szChipType", gpu.name); d->Str(dev, "szDACType", kAdapterDacType);
    d->Str(dev, "szDisplayMemoryEnglish", vram_text.c_str()); d->Str(dev, "szDisplayMemoryLocalized", vram_text.c_str());
    d->U4(dev, "dwDisplayMemory", static_cast<uint32_t>(macky::kMax32BitReportedVramBytes));
    d->Str(dev, "szDedicatedMemoryEnglish", vram_text.c_str()); d->Str(dev, "szDedicatedMemoryLocalized", vram_text.c_str());
    d->Str(dev, "szVendorId", vendor); d->Str(dev, "szDeviceId", device); d->Str(dev, "szSubSysId", subsys);
    d->Str(dev, "szDeviceIdentifier", AdapterDeviceIdentifierString());
    d->Str(dev, "szRevisionId", revision); d->Str(dev, "szDriverName", UmdFileName(kUmdPathWow));
    d->Str(dev, "szDriverVersion", AdapterDriverVersionString());
    d->Str(dev, "szDisplayModeEnglish", "800 x 600 (32 bit) (60Hz)"); d->U4(dev, "dwWidth", 800); d->U4(dev, "dwHeight", 600);
    d->U4(dev, "dwBpp", 32); d->U4(dev, "dwRefreshRate", 60); d->Str(dev, "szMonitorName", "Generic PnP Monitor");
    d->Bool(dev, "bDDAccelerationEnabled", true); d->Bool(dev, "b3DAccelerationExists", true); d->Bool(dev, "b3DAccelerationEnabled", true);
    d->Bool(dev, "bAGPEnabled", true); d->Bool(dev, "bAGPExistenceValid", true); d->Bool(dev, "bAGPExists", true);
    const int snd = d->Add(root, "DxDiag_DirectSound");
    const int sdevs = d->Add(snd, "DxDiag_SoundDevices");
    const int sdev = d->Add(sdevs, "0");
    d->Str(sdev, "szDescription", "Speakers (High Definition Audio Device)"); d->Str(sdev, "szDriverName", "HdAudio.sys");
    return d;
}

} // namespace

std::map<std::string, std::string> DxDiagStringProps(const std::string& path) {
    const auto d = BuildTree();
    int node = 0;
    size_t pos = 0;
    while (pos < path.size()) {
        const size_t dot = path.find('.', pos);
        const std::string name = path.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
        int next = -1;
        for (const auto& c : d->nodes[node].children) if (c.first == name) next = c.second;
        if (next < 0) return {};
        node = next;
        pos = dot == std::string::npos ? path.size() : dot + 1;
    }
    std::map<std::string, std::string> out;
    for (const auto& p : d->nodes[node].props) if (p.second.type == Prop::kStr) out[p.first] = p.second.str;
    return out;
}

void RegisterDxDiagShims(X86HybridExecutor& exec) {
    auto d = BuildTree();
    auto method = [&exec](const std::string& name, int nargs, std::function<uint32_t(X86HybridExecutor&, const uint32_t*)> body) {
        return exec.RegisterSyntheticTrampoline(name, [nargs, body](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[8]{};
            if (!PopN(cpu, e, a, nargs)) return false;
            cpu.regs[0] = body(e, a);
            return true;
        });
    };
    auto add_ref = [](X86HybridExecutor& e, const uint32_t* a) { uint32_t rc = 0; e.ReadGuestU32(a[0] + 4, rc); e.WriteGuestU32(a[0] + 4, ++rc); return rc; };
    auto release = [](X86HybridExecutor& e, const uint32_t* a) { uint32_t rc = 0; e.ReadGuestU32(a[0] + 4, rc); rc = rc ? rc - 1 : 0; e.WriteGuestU32(a[0] + 4, rc); return rc; };
    auto qi = [](X86HybridExecutor& e, const uint32_t* a) { if (!a[2]) return kPointer; e.WriteGuestU32(a[2], a[0]); return kOk; };

    // IDxDiagContainer
    std::vector<uint32_t> cv;
    cv.push_back(method("IDxDiagContainer::QueryInterface", 3, qi));
    cv.push_back(method("IDxDiagContainer::AddRef", 1, add_ref));
    cv.push_back(method("IDxDiagContainer::Release", 1, release));
    cv.push_back(method("IDxDiagContainer::GetNumberOfChildContainers", 2, [d](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kPointer;
        e.WriteGuestU32(a[1], static_cast<uint32_t>(d->nodes[NodeOf(e, a[0])].children.size()));
        return kOk;
    }));
    cv.push_back(method("IDxDiagContainer::EnumChildContainerNames", 4, [d](X86HybridExecutor& e, const uint32_t* a) {
        const Node& n = d->nodes[NodeOf(e, a[0])];
        if (a[1] >= n.children.size()) return kInvalidArg;
        WriteWide(e, a[2], a[3], n.children[a[1]].first);
        return kOk;
    }));
    cv.push_back(method("IDxDiagContainer::GetChildContainer", 3, [d](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[2]) return kPointer;
        std::string path = ReadWide(e, a[1]);
        int node = NodeOf(e, a[0]);
        size_t pos = 0;
        while (pos <= path.size()) { // dotted paths: "DxDiag_DisplayDevices.0"
            const size_t dot = path.find('.', pos);
            const std::string part = path.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
            int next = -1;
            for (const auto& [name, id] : d->nodes[node].children) if (name == part) next = id;
            if (next < 0) { std::fprintf(stderr, "[x86 DxDiag] no container '%s'\n", path.c_str()); e.WriteGuestU32(a[2], 0); return kInvalidArg; }
            node = next;
            if (dot == std::string::npos) break;
            pos = dot + 1;
        }
        e.WriteGuestU32(a[2], NewObject(e, d->container_vtbl, node));
        return kOk;
    }));
    cv.push_back(method("IDxDiagContainer::GetNumberOfProps", 2, [d](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kPointer;
        e.WriteGuestU32(a[1], static_cast<uint32_t>(d->nodes[NodeOf(e, a[0])].props.size()));
        return kOk;
    }));
    cv.push_back(method("IDxDiagContainer::EnumPropNames", 4, [d](X86HybridExecutor& e, const uint32_t* a) {
        const Node& n = d->nodes[NodeOf(e, a[0])];
        if (a[1] >= n.props.size()) return kInvalidArg;
        WriteWide(e, a[2], a[3], n.props[a[1]].first);
        return kOk;
    }));
    // GetProp(name, VARIANT*): VT_BSTR (8), VT_UI4 (19), VT_BOOL (11).
    cv.push_back(method("IDxDiagContainer::GetProp", 3, [d](X86HybridExecutor& e, const uint32_t* a) {
        const std::string name = ReadWide(e, a[1]);
        if (!a[2]) return kPointer;
        for (const auto& [k, p] : d->nodes[NodeOf(e, a[0])].props) {
            if (k != name) continue;
            uint8_t var[16]{};
            if (p.type == Prop::kStr) {
                const uint32_t bytes = static_cast<uint32_t>(p.str.size()) * 2;
                const uint32_t blk = e.HeapAllocBlock(bytes + 6, true);
                e.WriteGuestU32(blk, bytes);
                WriteWide(e, blk + 4, static_cast<uint32_t>(p.str.size()) + 1, p.str);
                const uint16_t vt = 8; const uint32_t bstr = blk + 4;
                std::memcpy(var, &vt, 2); std::memcpy(var + 8, &bstr, 4);
            } else if (p.type == Prop::kU4) {
                const uint16_t vt = 19; std::memcpy(var, &vt, 2); std::memcpy(var + 8, &p.u4, 4);
            } else {
                const uint16_t vt = 11; const int16_t b = p.u4 ? -1 : 0; std::memcpy(var, &vt, 2); std::memcpy(var + 8, &b, 2);
            }
            e.WriteGuestBytes(a[2], var, sizeof(var));
            return kOk;
        }
        std::fprintf(stderr, "[x86 DxDiag] unknown property '%s'\n", name.c_str());
        return kInvalidArg;
    }));
    d->container_vtbl = exec.GuestAlloc(static_cast<uint32_t>(cv.size()) * 4);
    for (size_t i = 0; i < cv.size(); ++i) exec.WriteGuestU32(d->container_vtbl + static_cast<uint32_t>(i) * 4, cv[i]);

    // IDxDiagProvider
    std::vector<uint32_t> pv;
    pv.push_back(method("IDxDiagProvider::QueryInterface", 3, qi));
    pv.push_back(method("IDxDiagProvider::AddRef", 1, add_ref));
    pv.push_back(method("IDxDiagProvider::Release", 1, release));
    pv.push_back(method("IDxDiagProvider::Initialize", 2, [](X86HybridExecutor&, const uint32_t*) { return kOk; }));
    pv.push_back(method("IDxDiagProvider::GetRootContainer", 2, [d](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kPointer;
        e.WriteGuestU32(a[1], NewObject(e, d->container_vtbl, 0));
        return kOk;
    }));
    d->provider_vtbl = exec.GuestAlloc(static_cast<uint32_t>(pv.size()) * 4);
    for (size_t i = 0; i < pv.size(); ++i) exec.WriteGuestU32(d->provider_vtbl + static_cast<uint32_t>(i) * 4, pv[i]);

    // CoCreateInstance(rclsid, pUnkOuter, dwClsContext, riid, ppv): DxDiag only; other classes are
    // logged and refused (callers fall back as on a machine without them).
    exec.RegisterImportHandler("CoCreateInstance", [d](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        static const uint8_t kDxDiagProvider[16] = {0x71, 0x80, 0x5B, 0xA6, 0xFE, 0x3B, 0x13, 0x42, 0x9A, 0x5B, 0x49, 0x1D, 0xA4, 0x46, 0x1C, 0xA7};
        uint8_t g[16]{};
        if (a[0]) e.ReadGuestBytes(a[0], g, 16);
        if (std::memcmp(g, kDxDiagProvider, 16) == 0 && a[4]) {
            e.WriteGuestU32(a[4], NewObject(e, d->provider_vtbl, 0));
            cpu.regs[0] = kOk;
            return true;
        }
        uint32_t d1 = 0; uint16_t d2 = 0, d3 = 0;
        std::memcpy(&d1, g, 4); std::memcpy(&d2, g + 4, 2); std::memcpy(&d3, g + 6, 2);
        std::fprintf(stderr, "[x86 CoCreateInstance] CLSID {%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X} -> E_NOINTERFACE\n",
                     d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
        if (a[4]) e.WriteGuestU32(a[4], 0u);
        cpu.regs[0] = kNoInterface;
        return true;
    });
}

} // namespace macky
