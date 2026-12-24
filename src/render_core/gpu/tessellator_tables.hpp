#pragma once

#include <cstddef>
#include <cstdint>

namespace macky::gpu {

constexpr uint32_t kTessellatorTablesSlot = 7;   // kIRRuntimeTessellatorTablesBindPoint

size_t TessellatorTablesSize();   // 0: built without Metal Shader Converter's runtime headers
void LoadTessellatorTables(void* dst);

} // namespace macky::gpu
