#pragma once

// COM family for PE32+ guests, registered by bare name so ole32.dll, combase.dll and api-ms-win-core-com-l1-1-0/1.dll
// share it: CoInitialize(Ex) / CoUninitialize (apartment per thread, STA vs MTA, init count), CoGetApartmentType,
// CoInitializeSecurity (once per process), CoSetProxyBlanket, CoCreateGuid (UUID v4 from the random family),
// StringFromGUID2, StringFromCLSID / StringFromIID, CLSIDFromString, IIDFromString, CoCreateInstance (factories
// registered per CLSID; an unknown CLSID is REGDB_E_CLASSNOT_REG and is recorded) and, from x64_shims_crt.cpp where the
// wait machinery lives, CoWaitForMultipleHandles. CoTaskMemAlloc / Realloc / Free are in x64_shims_shell32.cpp.
// AoMRT_s.exe imports: CoInitializeEx, CoUninitialize, CoCreateInstance, CoInitializeSecurity, CoSetProxyBlanket,
// CoTaskMemFree, CoCreateGuid, StringFromGUID2, CoGetApartmentType, CoWaitForMultipleHandles (api-ms-win-core-com-l1-1-0)
// and CoInitialize (ole32).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_random.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace macky {

namespace com {

inline constexpr uint32_t kSOk = 0, kSFalse = 1;
inline constexpr uint32_t kEPointer = 0x80004003, kEInvalidArg = 0x80070057, kEFail = 0x80004005;
inline constexpr uint32_t kRpcEChangedMode = 0x80010106, kRpcETooLate = 0x80010119, kRpcETimeout = 0x8001011F;
inline constexpr uint32_t kCoENotInitialized = 0x800401F0, kCoEClassString = 0x800401F3, kRegdbEClassNotReg = 0x80040154;
inline constexpr uint32_t kCoinitMultithreaded = 0, kCoinitApartmentThreaded = 2;
inline constexpr int32_t kApttypeCurrent = -1, kApttypeSta = 0, kApttypeMta = 1, kApttypeMainSta = 3;
inline constexpr size_t kGuidStringChars = 39; // "{8-4-4-4-12}" + NUL

// A GUID as it sits in guest memory: Data1 (LE32), Data2 (LE16), Data3 (LE16), Data4[8].
using Guid = std::array<uint8_t, 16>;

std::u16string FormatGuid(const Guid& g); // "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}", upper case
bool ParseGuid(const std::u16string& s, Guid& out); // braces and dashes required; hex of either case

// Builds a factory's object for `iid` and returns an HRESULT; on success `*obj` is the guest pointer written to *ppv.
using Factory = std::function<uint32_t(X64HybridExecutor& e, uint64_t outer, const Guid& iid, uint64_t* obj)>;

struct Request {
    Guid clsid, iid;
    uint32_t context = 0;
    bool operator==(const Request& o) const { return clsid == o.clsid && iid == o.iid; }
};

enum class Apartment { None, Sta, Mta };

class Registry {
public:
    void RegisterFactory(const Guid& clsid, Factory f);
    // Distinct (CLSID, IID) pairs the guest asked CoCreateInstance for that no factory served (first kMaxRequests).
    std::vector<Request> UnservedRequests() const;
    // Apartment of guest thread `tid` and its outstanding init count (0 / None when it never initialized).
    Apartment ApartmentOf(uint32_t tid, uint32_t* count = nullptr) const;
    bool SecurityInitialized() const;

    static constexpr size_t kMaxRequests = 64;

private:
    friend void RegisterX64ComShimsImpl(X64HybridExecutor&, const std::shared_ptr<Registry>&, X64RandomFill);
    struct Thread { Apartment apt = Apartment::None; uint32_t count = 0; };
    mutable std::mutex mu_;
    std::map<uint32_t, Thread> threads_;
    uint32_t first_sta_ = 0;
    bool security_ = false;
    std::map<Guid, Factory> factories_;
    std::vector<Request> unserved_;
};

} // namespace com

// `fill` is the random family's byte source (RegisterX64RandomShims); without it CoCreateGuid uses arc4random_buf.
std::shared_ptr<com::Registry> RegisterX64ComShims(X64HybridExecutor& ex, X64RandomFill fill = {});

} // namespace macky
