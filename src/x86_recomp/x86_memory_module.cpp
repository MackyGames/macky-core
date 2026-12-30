// PE32 modules the guest maps by hand in its own memory (X86HybridExecutor::SetMemoryModuleTranslator).
#include "macky/pe_loader.hpp"
#include "macky/x86_hybrid.hpp"
#include "macky/x86_lifter.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace macky {
namespace {

constexpr uint32_t kGranularity = 0x10000u;       // VirtualAlloc hands out 64 KB-aligned bases
constexpr uint32_t kMaxModuleBytes = 16u << 20;   // a protection's module, not a second game

uint16_t R16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
uint32_t R32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
void W32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

// SizeOfImage of the PE32 whose headers start at `h` (0x1000 bytes), 0 if there is none.
uint32_t ImageSizeAt(const std::vector<uint8_t>& h) {
    if (h.size() < 0x1000u || h[0] != 'M' || h[1] != 'Z') return 0;
    const uint32_t nt = R32(&h[0x3C]);
    if (nt < 0x40u || nt > 0x800u || R32(&h[nt]) != 0x00004550u || R16(&h[nt + 24]) != 0x10Bu) return 0;
    const uint32_t size = R32(&h[nt + 80]);
    return size >= 0x1000u && size <= kMaxModuleBytes ? size : 0;
}

// Memory image -> file: every section's raw data is its memory. False when the headers do not hold together.
bool MemoryImageToFile(std::vector<uint8_t>& m, uint32_t base) {
    const uint32_t nt = R32(&m[0x3C]);
    const uint32_t sections = R16(&m[nt + 6]), table = nt + 24u + R16(&m[nt + 20]);
    if (sections == 0 || table + sections * 40u > 0x1000u) return false;
    W32(&m[nt + 52], base); // ImageBase: where it runs, its relocations are applied
    for (uint32_t i = 0; i < sections; ++i) {
        uint8_t* s = &m[table + 40u * i];
        const uint32_t va = R32(s + 12), size = std::max(R32(s + 8), 1u);
        if (va >= m.size() || size > m.size() - va) return false;
        W32(s + 16, std::min<uint32_t>((size + 0xFFFu) & ~0xFFFu, static_cast<uint32_t>(m.size()) - va));
        W32(s + 20, va);
    }
    return true;
}

} // namespace

void X86HybridExecutor::MaybeTranslateMemoryModule(uint32_t caller_va) {
    if (pe_ && caller_va - image_base_ < pe_->SizeOfImage()) return;
    if (!memory_module_pages_.insert(caller_va / kGranularity).second) return;
    if (!lifted_fns_.empty()) return;
    for (const auto& [name, mod] : guest_modules_) {
        if (caller_va - mod.base < mod.size) return;
    }
    std::vector<uint8_t> image(0x1000u);
    uint32_t base = caller_va & ~(kGranularity - 1u), size = 0;
    for (;; base -= kGranularity) {
        if (caller_va - base >= kMaxModuleBytes || !ReadGuestBytes(base, image.data(), image.size())) return;
        size = ImageSizeAt(image);
        if (size) break;
        if (base < 2u * kGranularity) return;
    }
    if (caller_va - base >= size) return;
    image.resize(size);
    if (!ReadGuestBytes(base, image.data(), size) || !MemoryImageToFile(image, base)) return;
    PeImage pe;
    if (!pe.LoadFromBytes(image)) return;
    const uint32_t hash = X86StaticLifter::ImageCodeHash(pe);

    const std::string path = memory_module_translator_(image, hash);
    if (path.empty()) return;
    auto refuse = [&](const char* why) {
        std::fprintf(stderr, "[x86] module mapped at 0x%08x stays in the interpreter: %s\n", base, why);
    };
    void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) return refuse(dlerror());
    lifted_modules_.push_back(h); // closed with the executor: its code may be on the host stack when dropped
    auto abi = reinterpret_cast<uint32_t (*)()>(dlsym(h, "macky_module_abi_version"));
    auto image_hash = reinterpret_cast<uint32_t (*)()>(dlsym(h, "macky_module_image_hash"));
    auto count = reinterpret_cast<size_t (*)()>(dlsym(h, "macky_module_entry_count"));
    auto entries = reinterpret_cast<const uint32_t* (*)()>(dlsym(h, "macky_module_entries"));
    auto call = reinterpret_cast<LiftedCallFn>(dlsym(h, "macky_module_call"));
    if (!abi || !image_hash || !count || !entries || !call) return refuse("not a macky_recomp module");
    if (abi() != X86StaticLifter::ModuleAbiVersion()) return refuse("built for another ABI");
    if (image_hash() != hash) return refuse("built from other code");
    MemoryModule m;
    m.base = base;
    m.size = size;
    m.entries.assign(entries(), entries() + count());
    RegisterLiftedFunctions(call, m.entries);
    std::fprintf(stderr, "[x86] module mapped at 0x%08x (0x%x bytes) runs natively: %zu functions\n", base, size, m.entries.size());
    memory_modules_.push_back(std::move(m));
    ++memory_modules_translated_;
}

void X86HybridExecutor::DropMemoryModules(uint32_t base) {
    bool changed = false;
    for (auto it = memory_modules_.begin(); it != memory_modules_.end();) {
        if (base != 0 && it->base != base) { ++it; continue; }
        for (uint32_t va : it->entries) lifted_fns_.erase(va);
        // Other code may be mapped there next.
        for (uint32_t off = 0; off < it->size; off += kGranularity) memory_module_pages_.erase((it->base + off) / kGranularity);
        it = memory_modules_.erase(it);
        changed = true;
    }
    if (changed) RebuildLiftedBitmap();
}

} // namespace macky
