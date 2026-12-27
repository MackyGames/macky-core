#pragma once

// MSXML SAX reader for PE32+ guests: CLSID_SAXXMLReader60 / 40 / 30 served through com::Registry::RegisterFactory, answering
// IUnknown and ISAXXMLReader. AoMRT_s.exe asks for {88D96A0C-F192-11D4-A65F-0040963251E5} (SAXXMLReader60) with
// IID_ISAXXMLReader {A4F96ED0-F829-476E-81C0-CDC7BD2A0802}.
//
// Two layers:
//  * msxml_sax::Parse: a host-side, guest-independent SAX parser over UTF-16 text (declaration, comments, CDATA, PIs, DOCTYPE
//    skipped with its internal <!ENTITY> general entities, predefined and numeric entities, empty elements, namespaces,
//    single- or double-quoted attributes). It reports to a Sink; a Sink HRESULT < 0 stops the parse and is returned.
//  * RegisterX64MsxmlSaxShims: the real COM objects in guest memory. ISAXXMLReader (slots 3..20), ISAXAttributes (3..15) and
//    ISAXLocator (3..6) have vtables of import trampolines; the guest's ISAXContentHandler / ISAXErrorHandler are driven
//    through their own vtables with CallGuest (slots listed in the .cpp).
//
// HRESULTs the module chooses itself (MSXML's exact values for malformed input were not verified against a real MSXML):
// syntax errors are 0xC00CE556 (XML_E_INVALIDATROOTLEVEL) with a descriptive message sent to ISAXErrorHandler::fatalError;
// a missing file in parseURL is 0x800C0006 (INET_E_OBJECT_NOT_FOUND, what MSXML reports); lookups that find nothing in
// ISAXAttributes are E_INVALIDARG with the out index / pointer cleared.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_paths.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace macky {

namespace msxml_sax {

inline constexpr uint32_t kXmlEInvalid = 0xC00CE556u, kInetEObjectNotFound = 0x800C0006u;

struct Attribute {
    std::u16string uri, local_name, qname, value;
};

struct Position {
    int line = 1, column = 1; // 1-based, of the construct being reported
};

// Receives the events in document order. Every method returns an HRESULT; a negative one aborts the parse.
class Sink {
public:
    virtual ~Sink() = default;
    virtual int32_t StartDocument() { return 0; }
    virtual int32_t EndDocument() { return 0; }
    virtual int32_t StartPrefixMapping(const std::u16string& /*prefix*/, const std::u16string& /*uri*/) { return 0; }
    virtual int32_t EndPrefixMapping(const std::u16string& /*prefix*/) { return 0; }
    virtual int32_t StartElement(const std::u16string& /*uri*/, const std::u16string& /*local*/, const std::u16string& /*qname*/,
                                 const std::vector<Attribute>& /*attrs*/) { return 0; }
    virtual int32_t EndElement(const std::u16string& /*uri*/, const std::u16string& /*local*/, const std::u16string& /*qname*/) { return 0; }
    virtual int32_t Characters(const std::u16string& /*text*/) { return 0; }
    virtual int32_t ProcessingInstruction(const std::u16string& /*target*/, const std::u16string& /*data*/) { return 0; }
};

struct Options {
    bool namespaces = true;          // http://xml.org/sax/features/namespaces
    bool namespace_prefixes = false; // http://xml.org/sax/features/namespace-prefixes
    Position* position = nullptr;    // updated before every Sink call
    size_t max_depth = 4096;
};

struct Error {
    bool from_parser = false;        // false when the Sink aborted
    int32_t hr = 0;
    std::u16string message;
    Position position;
};

// 0 on success, otherwise the failing HRESULT (the Sink's, or kXmlEInvalid with `err` describing it).
int32_t Parse(const std::u16string& text, Sink& sink, const Options& opt, Error* err = nullptr);

// Bytes of an XML entity to text: BOM (UTF-8 / UTF-16 LE / BE), BOM-less UTF-16 by the "<\0" / "\0<" pattern, an XML
// declaration encoding of ISO-8859-1 / windows-1252 / us-ascii, else UTF-8.
std::u16string DecodeBytes(const uint8_t* p, size_t n);

} // namespace msxml_sax

// Registers the three SAXXMLReader CLSIDs on `reg`. `resolve` maps a Win32 path (or file: URL tail) to a host lookup, for
// parseURL.
void RegisterX64MsxmlSaxShims(X64HybridExecutor& ex, com::Registry& reg, std::function<GuestFileLookup(const std::string&)> resolve);

} // namespace macky
