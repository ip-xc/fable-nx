#pragma once
#include <mutex>

#include "gpu/state.h"

namespace d3d {

gpu::State& State();
std::recursive_mutex& Lock();
// a vertex program was loaded into the instruction slots starting at slot (inlined LoadVertexShaderProgram)
void NoteProgramLoad(uint32_t slot, uint32_t handle);

}  // namespace d3d
