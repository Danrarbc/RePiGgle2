// RePiGgle2: native stack dump of every thread, for hang reports on Linux.
#pragma once

#include <cstdio>

namespace repiggle2 {

// Installs the SIGUSR2 handler that records a thread's stack. Safe to call
// more than once. Does nothing outside Linux.
void InstallThreadDumpHandler();

// Writes every thread's name, scheduler state, CPU use over a short window
// and native stack to f. Addresses in the executable are written as
// "exe+0x..." so they can be named offline with the matching unstripped
// build. main_tid (0 if unknown) is sampled a few more times to show a loop.
// Takes up to a few seconds. Does nothing outside Linux.
void WriteAllThreadStacks(FILE* f, unsigned main_tid);

// If REPIGGLE2_PROFILE="start_s,duration_s" is set, starts a background
// sampling profiler that writes out_dir/repiggle2_profile.txt. Linux only.
void StartProfilerFromEnv(const char* out_dir);

// The calling thread's kernel thread id (0 outside Linux).
unsigned CurrentKernelTid();

}  // namespace repiggle2
