#pragma once

// WinRT for PE32+ guests, registered by bare name so api-ms-win-core-winrt-string-l1-1-0.dll,
// api-ms-win-core-winrt-l1-1-0.dll and combase.dll share it.
//
// HSTRING (api-ms-win-core-winrt-string): WindowsCreateString, WindowsCreateStringReference, WindowsDeleteString,
// WindowsDuplicateString, WindowsGetStringRawBuffer, WindowsGetStringLen, WindowsIsStringEmpty,
// WindowsStringHasEmbeddedNull, WindowsCompareStringOrdinal, WindowsConcatString, WindowsSubstring,
// WindowsSubstringWithSpecifiedLength, WindowsPreallocateStringBuffer, WindowsPromoteStringBuffer,
// WindowsDeleteStringBuffer. The empty string is the NULL HSTRING; GetStringRawBuffer(NULL) still returns a non-null L"".
// Layout of a string object in guest memory (24 bytes, the size of HSTRING_HEADER on x64):
//   +0 u32 flags (bit 0 = HSTRING_REFERENCE_FLAG, fast-pass), +4 u32 length, +8 u32 refcount, +12 u32 reserved,
//   +16 u64 pointer to the NUL-terminated UTF-16 buffer. A heap string keeps its buffer right after the header.
//
// Activation (api-ms-win-core-winrt / combase): RoInitialize / RoUninitialize (per-thread, STA vs MTA, init count),
// RoGetActivationFactory and RoActivateInstance (class name -> factory registry; every request is logged to stderr as
// "[x64 winrt] ..." and an unregistered class is REGDB_E_CLASSNOTREG with the out pointer cleared, as on Windows),
// RoOriginateError / RoOriginateErrorW (logged, TRUE) and RoGetAgileReference (E_NOTIMPL: no agile object exists yet).
// AoMRT_s.exe imports 7 of these; the first one it reaches is WindowsCreateStringReference.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace macky {

namespace winrt {

inline constexpr uint32_t kEBounds = 0x8000000B, kEOutOfMemory = 0x8007000E, kENotImpl = 0x80004001;
inline constexpr uint32_t kHstringReferenceFlag = 1, kHeaderSize = 24;
inline constexpr uint32_t kRoInitSingleThreaded = 0, kRoInitMultiThreaded = 1;

// Builds the activation factory of a class for `iid`; on success `*obj` is the guest pointer written to *factory.
using Factory = std::function<uint32_t(X64HybridExecutor& e, const com::Guid& iid, uint64_t* obj)>;
// Builds a default instance (RoActivateInstance); on success `*obj` is the IInspectable* written to *instance.
using Activator = std::function<uint32_t(X64HybridExecutor& e, uint64_t* obj)>;

class Registry {
public:
    void RegisterActivationFactory(const std::u16string& class_name, Factory f);
    void RegisterInstanceActivator(const std::u16string& class_name, Activator a);
    // Distinct class names the guest asked for that nothing served (first kMaxRequests), UTF-8.
    std::vector<std::string> UnservedClasses() const;
    // Number of heap HSTRINGs (and unpromoted string buffers) still alive: 0 when the guest balanced every create.
    size_t LiveStrings() const;
    // Apartment model of guest thread `tid` (kRoInit*; -1 when it never called RoInitialize) and its init count.
    int RoApartmentOf(uint32_t tid, uint32_t* count = nullptr) const;

    static constexpr size_t kMaxRequests = 64;

private:
    friend void RegisterX64WinrtShimsImpl(X64HybridExecutor&, const std::shared_ptr<Registry>&);
    struct Thread { int mode = -1; uint32_t count = 0; };
    mutable std::mutex mu_;
    std::set<uint64_t> heap_;     // live heap strings (header addresses)
    std::set<uint64_t> prealloc_; // subset of heap_: preallocated buffers not yet promoted
    uint64_t empty_ = 0;          // guest L""
    std::map<uint32_t, Thread> threads_;
    std::map<std::u16string, Factory> factories_;
    std::map<std::u16string, Activator> activators_;
    std::vector<std::string> unserved_;
};

} // namespace winrt

std::shared_ptr<winrt::Registry> RegisterX64WinrtShims(X64HybridExecutor& ex);

} // namespace macky
