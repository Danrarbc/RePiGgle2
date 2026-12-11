// RePiGgle2: dump the game's resource loader state in hang reports.
#pragma once

#include <cstdint>
#include <cstdio>

namespace repiggle2 {

// Writes the loader whose critical section is cs_address, and the status of
// resource_id (a group if bit 28 is set), to f. Linux only; reads guest
// memory without faulting on bad pointers.
void WriteLoaderState(FILE* f, uint32_t cs_address, uint32_t resource_id);

}  // namespace repiggle2
