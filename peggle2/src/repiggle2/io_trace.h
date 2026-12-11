// RePiGgle2: ring buffer of the game's file system calls, for hang reports.
#pragma once

#include <cstdint>
#include <cstdio>

namespace repiggle2 {

// Writes the most recent file system calls (oldest first) to f.
void WriteIoTrace(FILE* f);

// Writes the recorded calls that overlap [from_ms, to_ms] (steady clock ms),
// with their start (relative to from_ms) and duration, as "[RP2-STALL]" lines.
void WriteIoTraceWindow(FILE* f, int64_t from_ms, int64_t to_ms);

}  // namespace repiggle2
