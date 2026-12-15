// x64 shims: MSXML SAX reader (SAXXMLReader60 / 40 / 30 through CoCreateInstance, ISAXXMLReader, ISAXAttributes, ISAXLocator)
// driving a guest-style ISAXContentHandler / ISAXErrorHandler whose vtables are import trampolines, plus the host-side
// parser (msxml_sax::Parse) on its own.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_paths.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_msxml_sax.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <string>
#include <unistd.h>
#include <vector>

using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace com = macky::com;
namespace sax = macky::msxml_sax;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kBuf = kData + 0x100, kBuf2 = kData + 0x200, kOut = kData + 0x300,
                   kScr = kData + 0x800, kVar = kData + 0x1000, kBstr = kData + 0x2000, kArr = kData + 0x6000;
constexpr uint32_t S_OK = 0, E_ABORT = 0x80004004, E_INVALIDARG = 0x80070057;

std::string U8(const std::u16string& s) { return macky::Utf16ToUtf8(s); }

// ---- host-side parser ------------------------------------------------------------------------------------------------------
struct Rec : sax::Sink {
    std::vector<std::string> ev;
    int32_t StartDocument() override { ev.push_back("SD"); return 0; }
    int32_t EndDocument() override { ev.push_back("ED"); return 0; }
    int32_t StartPrefixMapping(const std::u16string& p, const std::u16string& u) override { ev.push_back("PM:" + U8(p) + "=" + U8(u)); return 0; }
    int32_t EndPrefixMapping(const std::u16string& p) override { ev.push_back("EPM:" + U8(p)); return 0; }
    int32_t StartElement(const std::u16string& u, const std::u16string& l, const std::u16string& q, const std::vector<sax::Attribute>& a) override {
        std::string s = "SE:" + U8(u) + "|" + U8(l) + "|" + U8(q);
        for (auto& x : a) s += "," + U8(x.uri) + "|" + U8(x.local_name) + "|" + U8(x.qname) + "=" + U8(x.value);
        ev.push_back(s);
        return 0;
    }
    int32_t EndElement(const std::u16string& u, const std::u16string& l, const std::u16string& q) override { ev.push_back("EE:" + U8(u) + "|" + U8(l) + "|" + U8(q)); return 0; }
    int32_t Characters(const std::u16string& t) override { ev.push_back("CH:" + U8(t)); return 0; }
    int32_t ProcessingInstruction(const std::u16string& t, const std::u16string& d) override { ev.push_back("PI:" + U8(t) + "|" + U8(d)); return 0; }
};

std::vector<std::string> P(const std::u16string& xml, int32_t expect = 0, sax::Options o = {}) {
    Rec r;
    sax::Error err;
    const int32_t hr = sax::Parse(xml, r, o, &err);
    assert(hr == expect);
    return r.ev;
}

void TestParser() {
    using V = std::vector<std::string>;
    assert(P(u"<?xml version=\"1.0\"?><a/>") == (V{"SD", "SE:|a|a", "EE:|a|a", "ED"}));
    assert(P(u"\xFEFF<a x='1' y=\"2\"></a>") == (V{"SD", "SE:|a|a,|x|x=1,|y|y=2", "EE:|a|a", "ED"}));
    assert(P(u"<a>t &lt;&gt;&amp;&quot;&apos; &#65;&#x42;&#x1F600;</a>") ==
           (V{"SD", "SE:|a|a", "CH:t <>&\"' AB\xF0\x9F\x98\x80", "EE:|a|a", "ED"}));
    assert(P(u"<a><!-- x --><![CDATA[<b>&]]>z<?pi some data?></a>") ==
           (V{"SD", "SE:|a|a", "CH:<b>&z", "PI:pi|some data", "EE:|a|a", "ED"}));
    assert(P(u"<a>\r\nx\ry</a>") == (V{"SD", "SE:|a|a", "CH:\nx\ny", "EE:|a|a", "ED"}));
    assert(P(u"<a v=' a\tb\n'/>") == (V{"SD", "SE:|a|a,|v|v= a b ", "EE:|a|a", "ED"}));
    // DOCTYPE with internal subset and general entities
    assert(P(u"<!DOCTYPE a [<!ENTITY e \"EE\"><!-- c --><!ELEMENT a ANY>]><a>&e;</a>") == (V{"SD", "SE:|a|a", "CH:EE", "EE:|a|a", "ED"}));
    // namespaces
    assert(P(u"<r xmlns=\"u:d\" xmlns:p=\"u:p\"><p:x p:a=\"1\" b=\"2\"/></r>") ==
           (V{"SD", "PM:=u:d", "PM:p=u:p", "SE:u:d|r|r", "SE:u:p|x|p:x,u:p|a|p:a=1,|b|b=2", "EE:u:p|x|p:x", "EE:u:d|r|r", "EPM:", "EPM:p", "ED"}));
    sax::Options pre;
    pre.namespace_prefixes = true;
    assert(P(u"<r xmlns:p=\"u\"/>", 0, pre) == (V{"SD", "PM:p=u", "SE:|r|r,http://www.w3.org/2000/xmlns/|p|xmlns:p=u", "EE:|r|r", "EPM:p", "ED"}));
    sax::Options nons;
    nons.namespaces = false;
    assert(P(u"<p:r xmlns:p=\"u\"/>", 0, nons) == (V{"SD", "SE:||p:r,||xmlns:p=u", "EE:||p:r", "ED"}));
    // malformed input
    const int32_t bad = static_cast<int32_t>(sax::kXmlEInvalid);
    for (const char16_t* x : {u"", u"<a>", u"<a></b>", u"<a/><b/>", u"text<a/>", u"<a b=1/>", u"<a b='1' b='2'/>", u"<a>&nope;</a>",
                              u"<a><!-- x </a>", u"<a><![CDATA[x</a>", u"<p:a/>", u"<a b='<'/>", u"<a>&#0;</a>", u"<a/>junk"})
        P(x, bad);
    // an aborting sink stops the parse and its HRESULT comes back; EndDocument is not delivered
    struct Abort : Rec {
        int32_t StartElement(const std::u16string& u, const std::u16string& l, const std::u16string& q, const std::vector<sax::Attribute>& a) override {
            Rec::StartElement(u, l, q, a);
            return l == u"b" ? static_cast<int32_t>(E_ABORT) : 0;
        }
    } ab;
    sax::Error err;
    assert(sax::Parse(u"<a><b/><c/></a>", ab, {}, &err) == static_cast<int32_t>(E_ABORT) && !err.from_parser);
    assert((ab.ev == V{"SD", "SE:|a|a", "SE:|b|b"}));
    // positions
    sax::Position pos;
    sax::Options po;
    po.position = &pos;
    Rec pr;
    assert(sax::Parse(u"<a>\n  <b/>\n</a>", pr, po, nullptr) == 0);
    // byte decoding
    const uint8_t u8[] = {0xEF, 0xBB, 0xBF, '<', 'a', '>', 0xC3, 0xA9, '<', '/', 'a', '>'};
    assert(sax::DecodeBytes(u8, sizeof u8) == u"<a>\u00E9</a>");
    const uint8_t l1[] = {'<', '?', 'x', 'm', 'l', ' ', 'e', 'n', 'c', 'o', 'd', 'i', 'n', 'g', '=', '"', 'i', 's', 'o', '-', '8', '8', '5', '9', '-', '1', '"', '?', '>', 0xE9};
    assert(sax::DecodeBytes(l1, sizeof l1).back() == 0xE9);
    const uint8_t le[] = {0xFF, 0xFE, '<', 0, 'a', 0, '/', 0, '>', 0};
    assert(sax::DecodeBytes(le, sizeof le) == u"<a/>");
    const uint8_t be[] = {0, '<', 0, 'a', 0, '/', 0, '>'};
    assert(sax::DecodeBytes(be, sizeof be) == u"<a/>");
}

// ---- guest side ------------------------------------------------------------------------------------------------------------
struct Guest {
    X64HybridExecutor ex;
    explicit Guest(const std::string& dir) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        cfg.path_map = {{"C:\\Data", dir}};
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("combase.dll", fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t R64(uint64_t va) { uint64_t v = ~0ull; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = ~0u; ex.ReadU32(va, v); return v; }
    void PutWide(uint64_t va, const std::u16string& s) {
        std::u16string z = s;
        z.push_back(u'\0');
        ex.WriteMem(va, z.data(), z.size() * 2);
    }
    std::string GetW(uint64_t va, size_t cch) {
        std::u16string s(cch, u'\0');
        if (cch) ex.ReadMem(va, s.data(), cch * 2);
        return U8(s);
    }
    template <class... A> uint32_t V(uint64_t obj, int slot, A... a) { // call slot `slot` of the COM object `obj`
        const uint64_t fn = R64(R64(obj) + 8u * slot);
        const uint64_t r = ex.CallGuest(fn, {obj, static_cast<uint64_t>(a)...});
        assert(!ex.GuestCallFailed());
        return static_cast<uint32_t>(r);
    }
    // A guest COM object whose methods are host lambdas: slot i -> fns[i].
    using Fn = std::function<uint32_t(X64HybridExecutor&)>;
    uint64_t MakeObject(const char* tag, const std::vector<Fn>& fns) {
        const uint64_t vt = ex.HeapAlloc(8 * fns.size(), true), obj = ex.HeapAlloc(16, true);
        for (size_t i = 0; i < fns.size(); ++i) {
            const std::string name = std::string(tag) + "#" + std::to_string(i);
            const uint64_t tr = ex.AddImportTrampoline("test.dll", name);
            Fn f = fns[i];
            ex.RegisterImport("test.dll!" + name, [f](X64CpuState& cpu, X64HybridExecutor& e) {
                cpu.gpr[X64CpuState::RAX] = f(e);
                return true;
            });
            ex.WriteU64(vt + 8 * i, tr);
        }
        ex.WriteU64(obj, vt);
        return obj;
    }
};

struct Handler {
    std::vector<std::string> ev;
    int refs = 1;
    std::string fail_prefix;
    uint64_t locator = 0;
    uint64_t obj = 0;
    uint32_t Rec(const std::string& s) {
        ev.push_back(s);
        return !fail_prefix.empty() && s.compare(0, fail_prefix.size(), fail_prefix) == 0 ? E_ABORT : S_OK;
    }
};

uint64_t MakeContent(Guest& G, Handler& h) {
    auto str = [&G](X64HybridExecutor& e, int ptr_arg) { return G.GetW(e.Arg(ptr_arg), static_cast<size_t>(e.Arg(ptr_arg + 1) & 0xFFFFFFFF)); };
    std::vector<Guest::Fn> f(14);
    f[0] = [](X64HybridExecutor&) -> uint32_t { return 0x80004002; };
    f[1] = [&h](X64HybridExecutor&) -> uint32_t { return ++h.refs; };
    f[2] = [&h](X64HybridExecutor&) -> uint32_t { return --h.refs; };
    f[3] = [&h](X64HybridExecutor& e) -> uint32_t { h.locator = e.Arg(1); return h.Rec("LOC"); };
    f[4] = [&h](X64HybridExecutor&) -> uint32_t { return h.Rec("SD"); };
    f[5] = [&h](X64HybridExecutor&) -> uint32_t { return h.Rec("ED"); };
    f[6] = [&h, str](X64HybridExecutor& e) -> uint32_t { return h.Rec("PM:" + str(e, 1) + "=" + str(e, 3)); };
    f[7] = [&h, str](X64HybridExecutor& e) -> uint32_t { return h.Rec("EPM:" + str(e, 1)); };
    f[8] = [&h, &G, str](X64HybridExecutor& e) -> uint32_t { // startElement(uri, cch, local, cch, qname, cch, attrs)
        std::string s = "SE:" + str(e, 1) + "|" + str(e, 3) + "|" + str(e, 5);
        const uint64_t attrs = e.Arg(7);
        assert(G.V(attrs, 3, kScr) == S_OK);
        const uint32_t n = G.R32(kScr);
        s += "#" + std::to_string(n);
        for (uint32_t i = 0; i < n; ++i) {
            assert(G.V(attrs, 5, i, kScr + 8, kScr + 16) == S_OK); // getLocalName
            const std::string name = G.GetW(G.R64(kScr + 8), G.R32(kScr + 16));
            assert(G.V(attrs, 13, i, kScr + 24, kScr + 32) == S_OK); // getValue
            s += "," + name + "=" + G.GetW(G.R64(kScr + 24), G.R32(kScr + 32));
        }
        return h.Rec(s);
    };
    f[9] = [&h, str](X64HybridExecutor& e) -> uint32_t { return h.Rec("EE:" + str(e, 1) + "|" + str(e, 3) + "|" + str(e, 5)); };
    f[10] = [&h, str](X64HybridExecutor& e) -> uint32_t { return h.Rec("CH:" + str(e, 1)); };
    f[11] = [](X64HybridExecutor&) -> uint32_t { return 0; };
    f[12] = [&h, str](X64HybridExecutor& e) -> uint32_t { return h.Rec("PI:" + str(e, 1) + "|" + str(e, 3)); };
    f[13] = [](X64HybridExecutor&) -> uint32_t { return 0; };
    return h.obj = G.MakeObject("CH", f);
}

struct ErrHandler {
    std::vector<std::string> ev;
    int refs = 1;
    uint64_t obj = 0;
};

uint64_t MakeError(Guest& G, ErrHandler& h) {
    std::vector<Guest::Fn> f(6);
    f[0] = [](X64HybridExecutor&) -> uint32_t { return 0x80004002; };
    f[1] = [&h](X64HybridExecutor&) -> uint32_t { return ++h.refs; };
    f[2] = [&h](X64HybridExecutor&) -> uint32_t { return --h.refs; };
    f[3] = [](X64HybridExecutor&) -> uint32_t { return 0; };
    f[4] = [&h, &G](X64HybridExecutor& e) -> uint32_t { // fatalError(locator, message, hr)
        const uint64_t loc = e.Arg(1);
        assert(G.V(loc, 4, kScr + 0x100) == S_OK); // getLineNumber
        const uint32_t line = G.R32(kScr + 0x100);
        std::u16string m;
        for (uint64_t p = e.Arg(2);; p += 2) {
            uint16_t c = 0;
            if (!G.ex.ReadMem(p, &c, 2) || !c) break;
            m.push_back(static_cast<char16_t>(c));
        }
        char b[32];
        std::snprintf(b, sizeof b, "%08X@%u:", static_cast<uint32_t>(e.Arg(3)), line);
        h.ev.push_back(b + U8(m));
        return 0;
    };
    f[5] = [](X64HybridExecutor&) -> uint32_t { return 0; };
    return h.obj = G.MakeObject("EH", f);
}

void SetBstrVariant(Guest& G, const std::u16string& xml) {
    const uint32_t bytes = static_cast<uint32_t>(xml.size() * 2);
    G.ex.WriteMem(kBstr, &bytes, 4);
    G.PutWide(kBstr + 4, xml);
    const uint8_t zero[24] = {};
    G.ex.WriteMem(kVar, zero, 24);
    const uint16_t vt = 8;
    G.ex.WriteMem(kVar, &vt, 2);
    G.ex.WriteU64(kVar + 8, kBstr + 4);
}

void WriteFile(const std::string& path, const std::string& bytes) {
    std::ofstream f(path, std::ios::binary);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}
std::string Utf16File(const std::u16string& s, bool bom, bool be) {
    std::string out;
    if (bom) out += be ? "\xFE\xFF" : "\xFF\xFE";
    for (char16_t c : s) {
        const char hi = static_cast<char>(c >> 8), lo = static_cast<char>(c & 0xFF);
        out += be ? std::string{hi, lo} : std::string{lo, hi};
    }
    return out;
}

using Ev = std::vector<std::string>;

} // namespace

int main() {
    TestParser();

    char tmpl[] = "/tmp/macky_sax_XXXXXX";
    const std::string dir = mkdtemp(tmpl);
    Guest G(dir);

    com::Guid c60{}, c40{}, c30{}, iid_reader{}, iid_unk{}, iid_attrs{}, iid_other{};
    assert(com::ParseGuid(u"{88D96A0C-F192-11D4-A65F-0040963251E5}", c60));
    assert(com::ParseGuid(u"{7C6E29BC-8B8B-4C3D-859E-AF6CD158BE0F}", c40));
    assert(com::ParseGuid(u"{3124C396-FB13-4836-A6AD-1317F1713688}", c30));
    assert(com::ParseGuid(u"{A4F96ED0-F829-476E-81C0-CDC7BD2A0802}", iid_reader));
    assert(com::ParseGuid(u"{00000000-0000-0000-C000-000000000046}", iid_unk));
    assert(com::ParseGuid(u"{F078ABE1-45D2-4832-91EA-4466CE2F25C9}", iid_attrs));
    assert(com::ParseGuid(u"{12345678-1234-1234-1234-123456789ABC}", iid_other));
    auto put = [&](uint64_t va, const com::Guid& g) { G.ex.WriteMem(va, g.data(), 16); };
    auto create = [&](const com::Guid& clsid, const com::Guid& iid, uint64_t* obj) {
        put(kBuf, clsid);
        put(kBuf2, iid);
        G.ex.WriteU64(kOut, 0);
        const uint32_t hr = static_cast<uint32_t>(G.Call("CoCreateInstance", {kBuf, 0, 1, kBuf2, kOut}));
        *obj = G.R64(kOut);
        return hr;
    };

    assert(static_cast<uint32_t>(G.Call("CoInitializeEx", {0, 0})) == S_OK);
    uint64_t rd = 0;
    assert(create(c60, iid_reader, &rd) == S_OK && rd);
    // the other two CLSIDs and IUnknown work too; an unrelated IID is E_NOINTERFACE and leaves the out pointer NULL
    uint64_t other = 0;
    assert(create(c40, iid_unk, &other) == S_OK && other);
    assert(G.V(other, 2) == 0);
    assert(create(c30, iid_reader, &other) == S_OK && other);
    assert(G.V(other, 2) == 0);
    assert(create(c60, iid_other, &other) == 0x80004002 && other == 0);
    {   // aggregation is refused
        put(kBuf, c60);
        put(kBuf2, iid_reader);
        assert(static_cast<uint32_t>(G.Call("CoCreateInstance", {kBuf, 0x5000, 1, kBuf2, kOut})) == 0x80040110);
    }
    // IUnknown on the reader
    assert(G.V(rd, 1) == 2); // AddRef
    assert(G.V(rd, 2) == 1); // Release
    put(kBuf2, iid_other);
    assert(G.V(rd, 0, kBuf2, kOut) == 0x80004002 && G.R64(kOut) == 0);
    put(kBuf2, iid_unk);
    assert(G.V(rd, 0, kBuf2, kOut) == S_OK && G.R64(kOut) == rd);
    assert(G.V(rd, 2) == 1);

    // ---- features ------------------------------------------------------------------------------------------------------
    G.PutWide(kBuf, u"http://xml.org/sax/features/namespaces");
    assert(G.V(rd, 3, kBuf, kOut) == S_OK && (G.R32(kOut) & 0xFFFF) == 0xFFFF);
    assert(G.V(rd, 4, kBuf, 0) == S_OK);
    assert(G.V(rd, 3, kBuf, kOut) == S_OK && (G.R32(kOut) & 0xFFFF) == 0);
    assert(G.V(rd, 4, kBuf, 0xFFFF) == S_OK);
    G.PutWide(kBuf, u"no-such-feature");
    assert(G.V(rd, 3, kBuf, kOut) == E_INVALIDARG);
    assert(G.V(rd, 4, kBuf, 0xFFFF) == E_INVALIDARG);
    // properties: scalar round trip, unknown name is E_INVALIDARG
    G.PutWide(kBuf, u"max-xml-size");
    assert(G.V(rd, 5, kBuf, kVar) == E_INVALIDARG);
    {
        const uint8_t zero[24] = {};
        G.ex.WriteMem(kVar, zero, 24);
        const uint16_t vt = 3; // VT_I4
        G.ex.WriteMem(kVar, &vt, 2);
        G.ex.WriteU32(kVar + 8, 777);
        assert(G.V(rd, 6, kBuf, kVar) == S_OK);
        G.ex.WriteMem(kVar, zero, 24);
        assert(G.V(rd, 5, kBuf, kVar) == S_OK && G.R32(kVar + 8) == 777);
    }
    // base URLs
    G.PutWide(kBuf, u"file:///C:/Data/");
    assert(G.V(rd, 16, kBuf) == S_OK && G.V(rd, 15, kOut) == S_OK && G.GetW(G.R64(kOut), 16) == "file:///C:/Data/");
    assert(G.V(rd, 18, kBuf) == S_OK && G.V(rd, 17, kOut) == S_OK && G.GetW(G.R64(kOut), 16) == "file:///C:/Data/");

    // ---- content handler reference counting -----------------------------------------------------------------------------
    Handler h;
    ErrHandler eh;
    const uint64_t ch = MakeContent(G, h), er = MakeError(G, eh);
    assert(G.V(rd, 10, ch) == S_OK && h.refs == 2);
    assert(G.V(rd, 9, kOut) == S_OK && G.R64(kOut) == ch && h.refs == 3);
    assert(G.V(ch, 2) == 2);
    assert(G.V(rd, 10, ch) == S_OK && h.refs == 2); // same pointer again: net no change
    assert(G.V(rd, 14, er) == S_OK && eh.refs == 2);

    // ---- parse(VT_BSTR) -------------------------------------------------------------------------------------------------
    SetBstrVariant(G, u"<?xml version=\"1.0\"?>\n<!-- c -->\n<root id=\"1\" name='x&amp;y'>\n  <a k=\"v\">hi &lt;t&gt; &#65;&#x42;<![CDATA[<raw&>]]></a>\n  <b/>\n</root>");
    assert(G.V(rd, 19, kVar) == S_OK);
    assert((h.ev == Ev{"LOC", "SD", "SE:|root|root#2,id=1,name=x&y", "CH:\n  ", "SE:|a|a#1,k=v", "CH:hi <t> AB<raw&>", "EE:|a|a", "CH:\n  ",
                       "SE:|b|b#0", "EE:|b|b", "CH:\n", "EE:|root|root", "ED"}));
    // Handlers see the locator while parsing: line of the last event
    assert(G.V(h.locator, 4, kOut) == S_OK && G.R32(kOut) == 6);

    // namespaces + prefix mappings + ISAXAttributes lookups by name / qname / index
    h.ev.clear();
    SetBstrVariant(G, u"<r xmlns=\"u:d\" xmlns:p=\"u:p\"><p:x p:a=\"1\" b=\"2\"/></r>");
    G.PutWide(kBuf, u"http://xml.org/sax/features/namespaces");
    assert(G.V(rd, 4, kBuf, 0xFFFF) == S_OK);
    assert(G.V(rd, 19, kVar) == S_OK);
    assert((h.ev == Ev{"LOC", "SD", "PM:=u:d", "PM:p=u:p", "SE:u:d|r|r#0", "SE:u:p|x|p:x#2,a=1,b=2", "EE:u:p|x|p:x", "EE:u:d|r|r", "EPM:", "EPM:p", "ED"}));

    {   // ISAXAttributes in depth, from inside a handler: a bespoke content handler that probes every method
        Handler h2;
        std::vector<Guest::Fn> f(14);
        for (auto& x : f) x = [](X64HybridExecutor&) -> uint32_t { return 0; };
        f[1] = [&h2](X64HybridExecutor&) -> uint32_t { return ++h2.refs; };
        f[2] = [&h2](X64HybridExecutor&) -> uint32_t { return --h2.refs; };
        bool probed = false;
        f[8] = [&](X64HybridExecutor& e) -> uint32_t {
            const uint64_t a = e.Arg(7);
            if (G.GetW(e.Arg(3), static_cast<size_t>(e.Arg(4))) != "x") return 0;
            probed = true;
            const uint64_t U = kScr + 0x400, L = kScr + 0x440, Q = kScr + 0x480, O1 = kScr + 0x500, O2 = kScr + 0x510;
            G.PutWide(U, u"u:p");
            G.PutWide(L, u"a");
            G.PutWide(Q, u"b");
            assert(G.V(a, 3, O1) == S_OK && G.R32(O1) == 2);
            assert(G.V(a, 4, 0, O1, O2) == S_OK && G.GetW(G.R64(O1), G.R32(O2)) == "u:p"); // getURI
            assert(G.V(a, 5, 1, O1, O2) == S_OK && G.GetW(G.R64(O1), G.R32(O2)) == "b");   // getLocalName
            assert(G.V(a, 6, 0, O1, O2) == S_OK && G.GetW(G.R64(O1), G.R32(O2)) == "p:a"); // getQName
            assert(G.V(a, 7, 0, kScr + 0x600, kScr + 0x608, kScr + 0x610, kScr + 0x618, kScr + 0x620, kScr + 0x628) == S_OK); // getName
            assert(G.GetW(G.R64(kScr + 0x600), G.R32(kScr + 0x608)) == "u:p" && G.GetW(G.R64(kScr + 0x610), G.R32(kScr + 0x618)) == "a" &&
                   G.GetW(G.R64(kScr + 0x620), G.R32(kScr + 0x628)) == "p:a");
            assert(G.V(a, 8, U, 3, L, 1, O1) == S_OK && G.R32(O1) == 0);                    // getIndexFromName
            assert(G.V(a, 9, Q, 1, O1) == S_OK && G.R32(O1) == 1);                          // getIndexFromQName
            G.PutWide(Q, u"p:a");
            assert(G.V(a, 9, Q, 3, O1) == S_OK && G.R32(O1) == 0);
            G.PutWide(Q, u"zz");
            assert(G.V(a, 9, Q, 2, O1) == E_INVALIDARG && G.R32(O1) == 0xFFFFFFFF);
            assert(G.V(a, 10, 0, O1, O2) == S_OK && G.GetW(G.R64(O1), G.R32(O2)) == "CDATA"); // getType
            assert(G.V(a, 11, U, 3, L, 1, O1, O2) == S_OK && G.R32(O2) == 5);              // getTypeFromName
            G.PutWide(Q, u"b");
            assert(G.V(a, 12, Q, 1, O1, O2) == S_OK && G.R32(O2) == 5);                     // getTypeFromQName
            assert(G.V(a, 13, 1, O1, O2) == S_OK && G.GetW(G.R64(O1), G.R32(O2)) == "2");  // getValue
            assert(G.V(a, 14, U, 3, L, 1, O1, O2) == S_OK && G.GetW(G.R64(O1), G.R32(O2)) == "1"); // getValueFromName
            assert(G.V(a, 15, Q, 1, O1, O2) == S_OK && G.GetW(G.R64(O1), G.R32(O2)) == "2"); // getValueFromQName
            assert(G.V(a, 14, kScr + 0x700, 0, L, 1, O1, O2) == E_INVALIDARG && G.R64(O1) == 0 && G.R32(O2) == 0);
            assert(G.V(a, 13, 2, O1, O2) == E_INVALIDARG);
            assert(G.V(a, 13, 0xFFFFFFFF, O1, O2) == E_INVALIDARG);
            // QueryInterface / AddRef / Release of the attributes object
            put(kScr + 0x300, iid_attrs);
            assert(G.V(a, 0, kScr + 0x300, O1) == S_OK && G.R64(O1) == a);
            assert(G.V(a, 2) >= 1);
            put(kScr + 0x300, iid_other);
            assert(G.V(a, 0, kScr + 0x300, O1) == 0x80004002 && G.R64(O1) == 0);
            return 0;
        };
        const uint64_t ch2 = G.MakeObject("CH2", f);
        assert(G.V(rd, 10, ch2) == S_OK);
        assert(G.V(rd, 19, kVar) == S_OK && probed);
        assert(G.V(rd, 10, ch) == S_OK); // back to the recording handler (drops ch2)
        assert(h2.refs == 1);
    }

    // handler failure stops the parse and its HRESULT is parse()'s
    h.ev.clear();
    h.fail_prefix = "SE:|b|b";
    SetBstrVariant(G, u"<root><a/><b/><c/></root>");
    assert(G.V(rd, 19, kVar) == E_ABORT);
    assert((h.ev == Ev{"LOC", "SD", "SE:|root|root#0", "SE:|a|a#0", "EE:|a|a", "SE:|b|b#0"}));
    h.fail_prefix.clear();

    // malformed XML: HRESULT, fatalError with message and line, no endDocument
    h.ev.clear();
    SetBstrVariant(G, u"<a>\n<b>\n</a>");
    assert(G.V(rd, 19, kVar) == sax::kXmlEInvalid);
    assert(eh.ev.size() == 1 && eh.ev[0].compare(0, 12, "C00CE556@3:e") == 0);
    assert(!h.ev.empty() && h.ev.back() != "ED");

    // unsupported VARIANT types
    {
        const uint8_t zero[24] = {};
        G.ex.WriteMem(kVar, zero, 24);
        assert(G.V(rd, 19, kVar) == E_INVALIDARG); // VT_EMPTY
    }

    // ---- parse(VT_ARRAY | VT_UI1), UTF-8 and UTF-16 payloads ------------------------------------------------------------------
    auto set_array = [&](const std::string& bytes) {
        const uint8_t zero[24] = {};
        G.ex.WriteMem(kVar, zero, 24);
        const uint16_t vt = 0x2011;
        G.ex.WriteMem(kVar, &vt, 2);
        G.ex.WriteU64(kVar + 8, kArr);
        const uint8_t sa[40] = {};
        G.ex.WriteMem(kArr, sa, sizeof sa);
        const uint16_t dims = 1;
        G.ex.WriteMem(kArr, &dims, 2);
        G.ex.WriteU32(kArr + 4, 1);               // cbElements
        G.ex.WriteU64(kArr + 16, kArr + 0x100);   // pvData
        G.ex.WriteU32(kArr + 24, static_cast<uint32_t>(bytes.size()));
        G.ex.WriteMem(kArr + 0x100, bytes.data(), bytes.size());
    };
    h.ev.clear();
    set_array("\xEF\xBB\xBF<t v=\"\xC3\xA9\">\xC3\xA9</t>");
    assert(G.V(rd, 19, kVar) == S_OK);
    assert((h.ev == Ev{"LOC", "SD", "SE:|t|t#1,v=\xC3\xA9", "CH:\xC3\xA9", "EE:|t|t", "ED"}));
    h.ev.clear();
    set_array(Utf16File(u"<t>w</t>", true, true));
    assert(G.V(rd, 19, kVar) == S_OK);
    assert((h.ev == Ev{"LOC", "SD", "SE:|t|t#0", "CH:w", "EE:|t|t", "ED"}));

    // ---- parse(VT_UNKNOWN IStream) ------------------------------------------------------------------------------------------
    {
        std::string payload = "<s>";
        for (int i = 0; i < 3000; ++i) payload += "0123456789";
        payload += "</s>";
        size_t pos = 0;
        std::vector<Guest::Fn> f(4);
        f[0] = [](X64HybridExecutor&) -> uint32_t { return 0x80004002; };
        f[1] = [](X64HybridExecutor&) -> uint32_t { return 2; };
        f[2] = [](X64HybridExecutor&) -> uint32_t { return 1; };
        f[3] = [&](X64HybridExecutor& e) -> uint32_t { // Read(pv, cb, pcbRead): hands out at most 20000 bytes at a time
            const size_t n = std::min<size_t>({static_cast<size_t>(e.Arg(2)), 20000, payload.size() - pos});
            if (n) e.WriteMem(e.Arg(1), payload.data() + pos, n);
            pos += n;
            if (e.Arg(3)) e.WriteU32(e.Arg(3), static_cast<uint32_t>(n));
            return n ? 0 : 1; // S_FALSE at the end
        };
        const uint64_t stream = G.MakeObject("IS", f);
        const uint8_t zero[24] = {};
        G.ex.WriteMem(kVar, zero, 24);
        const uint16_t vt = 13;
        G.ex.WriteMem(kVar, &vt, 2);
        G.ex.WriteU64(kVar + 8, stream);
        h.ev.clear();
        assert(G.V(rd, 19, kVar) == S_OK);
        assert(h.ev.size() == 6 && h.ev[3].size() == 3 + 30000 && pos == payload.size());
    }

    // ---- parseURL: UTF-8, UTF-16 LE with BOM, UTF-16 BE without BOM, file: URL, missing file --------------------------------
    WriteFile(dir + "/u8.xml", "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"utf-8\"?><f n=\"\xC3\xB1\">\xC3\xA9</f>");
    WriteFile(dir + "/le.xml", Utf16File(u"<?xml version=\"1.0\" encoding=\"utf-16\"?><f n=\"x\">y</f>", true, false));
    WriteFile(dir + "/be.xml", Utf16File(u"<f n=\"b\">e</f>", false, true));
    auto parse_url = [&](const std::u16string& url) { G.PutWide(kBuf, url); return G.V(rd, 20, kBuf); };
    h.ev.clear();
    assert(parse_url(u"C:\\Data\\u8.xml") == S_OK);
    assert((h.ev == Ev{"LOC", "SD", "SE:|f|f#1,n=\xC3\xB1", "CH:\xC3\xA9", "EE:|f|f", "ED"}));
    h.ev.clear();
    assert(parse_url(u"C:\\Data\\le.xml") == S_OK);
    assert((h.ev == Ev{"LOC", "SD", "SE:|f|f#1,n=x", "CH:y", "EE:|f|f", "ED"}));
    h.ev.clear();
    assert(parse_url(u"c:/data/be.xml") == S_OK); // case-insensitive prefix, '/' separators
    assert((h.ev == Ev{"LOC", "SD", "SE:|f|f#1,n=b", "CH:e", "EE:|f|f", "ED"}));
    h.ev.clear();
    assert(parse_url(u"file:///C:/Data/u8.xml") == S_OK && h.ev.back() == "ED");
    h.ev.clear();
    assert(parse_url(u"file:\\\\C:\\Data\\u8.xml") == S_OK && h.ev.back() == "ED"); // the "file:\\\\C:\\..." form AoMRT_s.exe builds
    h.ev.clear();
    assert(parse_url(u"FILE://C:/Data/u8%2Exml") == S_OK && h.ev.back() == "ED");
    // (the locator check below follows the last parse)
    assert(parse_url(u"file:///C:/Data/u8.xml") == S_OK);
    // the locator reports the URL as system id
    assert(G.V(h.locator, 6, kOut) == S_OK && G.GetW(G.R64(kOut), 22) == "file:///C:/Data/u8.xml");
    assert(G.V(h.locator, 5, kOut) == S_OK && G.R32(G.R64(kOut)) % 65536 == 0);
    eh.ev.clear();
    h.ev.clear();
    assert(parse_url(u"C:\\Data\\missing.xml") == sax::kInetEObjectNotFound);
    // like real MSXML6: the HRESULT comes back directly, with no fatalError, startDocument or endDocument
    assert(eh.ev.empty() && h.ev.empty());
    assert(parse_url(u"http://example.com/a.xml") == sax::kInetEObjectNotFound);
    assert(eh.ev.empty() && h.ev.empty());
    assert(G.V(rd, 20, 0) == E_INVALIDARG);

    // ---- teardown: the last Release lets go of every handler ---------------------------------------------------------------
    assert(h.refs == 2 && eh.refs == 2);
    assert(G.V(rd, 2) == 0);
    assert(h.refs == 1 && eh.refs == 1);

    unlink((dir + "/u8.xml").c_str());
    unlink((dir + "/le.xml").c_str());
    unlink((dir + "/be.xml").c_str());
    rmdir(dir.c_str());
    std::puts("test_x64_msxml_sax OK");
    return 0;
}
