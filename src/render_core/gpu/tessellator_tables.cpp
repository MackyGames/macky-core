// Lookup tables of Metal Shader Converter's emulated tessellator. Its mesh function
// ("irconverter_tessellator") reads from buffer 7 which triangles join the outer edge of a patch
// to its interior; without them each patch loses its outer ring. The data ships with the converter
// (metal_irconverter_runtime/ir_tessellator_tables.h, Apache 2.0) and is used from there: a build
// without the converter has no tessellation pipelines either.
#include "tessellator_tables.hpp"

#include <cstring>

#if __has_include(<metal_irconverter_runtime/ir_tessellator_tables.h>)
namespace {
struct TablesBuffer {
    void* contents;   // the only member IRRuntimeLoadTessellatorTables uses
};
}
using buffer_t = TablesBuffer;
#define IR_INLINE inline
#define IR_PRIVATE_IMPLEMENTATION
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"
#include <metal_irconverter_runtime/ir_tessellator_tables.h>
#pragma clang diagnostic pop

namespace macky::gpu {
size_t TessellatorTablesSize() { return IRRuntimeTessellatorTablesSize(); }
void LoadTessellatorTables(void* dst) { IRRuntimeLoadTessellatorTables(TablesBuffer{dst}); }
static_assert(kTessellatorTablesSlot == 7);
}
#else
namespace macky::gpu {
size_t TessellatorTablesSize() { return 0; }
void LoadTessellatorTables(void*) {}
}
#endif
