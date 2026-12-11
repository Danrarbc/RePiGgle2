// RePiGgle2: ring buffer of the game's file system calls, for hang reports.
#pragma once

#include <cstdio>

namespace repiggle2 {

// Writes the most recent file system calls (oldest first) to f.
void WriteIoTrace(FILE* f);

}  // namespace repiggle2
