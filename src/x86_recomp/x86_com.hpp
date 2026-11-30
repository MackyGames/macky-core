#pragma once

// Shared scaffolding for 32-bit guest COM objects (DirectDraw today; DirectSound, DirectInput and
// the D3D bridges can move onto it). A guest COM object is 16 bytes of guest memory whose first
// dword is the vtable pointer, as every COM client expects; the rest is ours. Each vtable slot is
// a synthetic trampoline whose handler pops `this` plus the declared arguments (__stdcall), so the
// argument count of every slot must match the SDK header exactly or the guest stack unbalances.

#include "macky/x86_hybrid.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky::com {

using Handler = X86HybridExecutor::ImportHandler;
// a[0] is `this`, a[1..] the method arguments in declaration order. Returns the new EAX.
using Body = std::function<uint32_t(X86HybridExecutor&, const uint32_t* a)>;

constexpr size_t kMaxArgs = 16; // incl. `this`; no DirectX method takes more

constexpr uint32_t kS_OK = 0u;
constexpr uint32_t kE_NOINTERFACE = 0x80004002u;
constexpr uint32_t kE_POINTER = 0x80004003u;
constexpr uint32_t kCLASS_E_NOAGGREGATION = 0x80040110u;

// Guest layout of every object built with AllocComObject.
struct GuestComObject {
    uint32_t vtbl;     // guest VA of the slot table
    uint32_t refcount; // this interface pointer's reference count
    uint32_t host_id;  // key of the host-side object
    uint32_t iface;    // which interface/version this pointer is (owner-defined)
};
static_assert(sizeof(GuestComObject) == 16, "GuestComObject is 16 guest bytes");

struct Guid {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t d4[8];
};
static_assert(sizeof(Guid) == 16, "GUID is 16 bytes");

// Slot handler: pops nargs_incl_this dwords (stdcall), runs body, EAX = its result.
Handler Method(size_t nargs_incl_this, Body body);

// Body that only answers `hresult`: Method(3, Ret(DD_OK)). The count stays at the slot.
Body Ret(uint32_t hresult);

// Writes one trampoline per slot into a fresh guest table and returns its VA (0 if out of guest
// memory). Slot i is registered as "<prefix>::slotN"; an empty slot stops the run with that name,
// so a missing method is reported instead of jumping to garbage. Failing HRESULTs are logged once
// each (first 40 per table prefix) because a failure the game does not expect leaves it
// half-initialized. Build tables after LoadPe: LoadPe resets the trampoline space.
uint32_t BuildTable(X86HybridExecutor& exec, const std::string& prefix, const std::vector<Handler>& slots);

// New guest object {vtbl, refcount = 1, host_id, iface} on the guest heap; 0 if out of memory.
uint32_t AllocComObject(X86HybridExecutor& exec, uint32_t vtbl, uint32_t host_id, uint32_t iface);
bool ReadComObject(const X86HybridExecutor& exec, uint32_t obj_va, GuestComObject& out);
// Frees what AllocComObject returned.
void FreeComObject(X86HybridExecutor& exec, uint32_t obj_va);

// Compares the 16-byte GUID at riid_va with guid; false when riid_va is unreadable.
bool GuidEquals(const X86HybridExecutor& exec, uint32_t riid_va, const Guid& guid);

// Guest enumeration callbacks (EnumDisplayModes, EnumAttachedSurfaces, DirectDrawEnumerate...):
// from inside a method body, calls cb(args_for(i)...) for i = 0..n-1 as guest code, stopping
// early when one returns 0 (DDENUMRET_CANCEL / FALSE). Afterwards `finish` runs and the method
// returns final_eax. Use as the body's return value: `return GuestEnum(e, cb, n, ...);`.
uint32_t GuestEnum(X86HybridExecutor& exec, uint32_t cb, size_t n,
                   std::function<std::vector<uint32_t>(X86HybridExecutor&, size_t)> args_for,
                   std::function<void(X86HybridExecutor&)> finish, uint32_t final_eax);

// *out_va = value when out_va != 0. Returns false for a NULL out pointer (callers map to E_POINTER
// or DDERR_INVALIDPARAMS).
bool WriteOut(X86HybridExecutor& exec, uint32_t out_va, uint32_t value);

} // namespace macky::com
