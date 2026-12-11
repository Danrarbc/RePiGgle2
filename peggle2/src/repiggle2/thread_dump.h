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

// If REPIGGLE2_STALL_MS=N is set, starts a watcher that samples the game's
// threads every 10 ms and, when no frame is presented for more than N ms,
// logs "[RP2-STALL]" lines: the gap, each thread's commonest stacks during
// it and the file system calls made in it. Linux only.
void StartStallWatcherFromEnv();

// A frame was presented (for the stall watcher).
void NotePresent();

// The calling thread's kernel thread id (0 outside Linux).
unsigned CurrentKernelTid();

}  // namespace repiggle2
