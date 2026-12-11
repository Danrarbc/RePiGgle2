// RePiGgle2: ring buffer of the game's file system calls, for hang reports.
//
// Each wrapper defines the kernel import the recompiled game calls, records
// its arguments and result, and calls the SDK's own import through
// RTLD_NEXT (the same way native_present.cpp wraps VdSwap). The last
// kEntries calls are written into the hang report, to see what the resource
// loader keeps doing during the level-load livelock on the Pi.

#include "io_trace.h"

#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>

#include "generated/default/peggle2_init.h"

namespace repiggle2 {
namespace {

constexpr size_t kEntries = 96;

struct Entry {
  int64_t ms;
  int64_t start_ms;  // when the call began
  const char* op;
  uint32_t lr;
  uint32_t a[6];
  uint32_t result;
  uint32_t extra;  // bytes read, handle out, ...
  uint64_t offset;
  char name[72];
};

std::mutex g_mutex;
Entry g_ring[kEntries];
uint64_t g_count = 0;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void ReadAnsiName(uint8_t* base, uint32_t object_attributes, char* out, size_t out_size) {
  out[0] = '\0';
  if (!object_attributes) return;
  const uint32_t name_ptr = REX_LOAD_U32(object_attributes + 4);
  if (!name_ptr) return;
  const uint32_t len = REX_LOAD_U16(name_ptr + 0);
  const uint32_t buf = REX_LOAD_U32(name_ptr + 4);
  if (!buf) return;
  size_t n = len < out_size - 1 ? len : out_size - 1;
  for (size_t i = 0; i < n; ++i) {
    char c = static_cast<char>(REX_LOAD_U8(buf + static_cast<uint32_t>(i)));
    out[i] = (c >= 32 && c < 127) ? c : '.';
  }
  out[n] = '\0';
}

void Record(const char* op, const PPCContext& before, uint32_t result, uint32_t extra,
            uint64_t offset, const char* name, int64_t start_ms = -1) {
  std::lock_guard<std::mutex> lock(g_mutex);
  Entry& e = g_ring[g_count % kEntries];
  e.ms = NowMs();
  e.start_ms = start_ms < 0 ? e.ms : start_ms;
  e.op = op;
  e.lr = static_cast<uint32_t>(before.lr);
  e.a[0] = before.r3.u32;
  e.a[1] = before.r4.u32;
  e.a[2] = before.r5.u32;
  e.a[3] = before.r6.u32;
  e.a[4] = before.r7.u32;
  e.a[5] = before.r8.u32;
  e.result = result;
  e.extra = extra;
  e.offset = offset;
  std::snprintf(e.name, sizeof(e.name), "%s", name ? name : "");
  ++g_count;
}

using ImportFn = void (*)(PPCContext&, uint8_t*);

// REPIGGLE2_IO_DELAY_MS=N: sleep a random 0..N ms before each read, to make
// a fast disk behave like the Pi's SD card (testing only).
void MaybeDelayRead() {
  static const int max_ms = [] {
    const char* v = std::getenv("REPIGGLE2_IO_DELAY_MS");
    int n = v ? std::atoi(v) : 0;
    if (n > 0) {
      std::printf("[RP2-IO] adding a random 0..%d ms delay to every file read\n", n);
      std::fflush(stdout);
    }
    return n > 0 ? n : 0;
  }();
  if (max_ms <= 0) return;
  thread_local std::minstd_rand rng(std::random_device{}());
  std::this_thread::sleep_for(std::chrono::milliseconds(rng() % (max_ms + 1)));
}

ImportFn Next(const char* symbol) {
  return reinterpret_cast<ImportFn>(dlsym(RTLD_NEXT, symbol));
}

}  // namespace

void WriteIoTrace(FILE* f) {
  if (!f) return;
  Entry copy[kEntries];
  uint64_t count;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::memcpy(copy, g_ring, sizeof(copy));
    count = g_count;
  }
  const int64_t now = NowMs();
  const uint64_t first = count > kEntries ? count - kEntries : 0;
  std::fprintf(f, "\nFile system calls (last %llu of %llu; ms before this report):\n",
               static_cast<unsigned long long>(count - first),
               static_cast<unsigned long long>(count));
  for (uint64_t i = first; i < count; ++i) {
    const Entry& e = copy[i % kEntries];
    std::fprintf(f,
                 "  %6lld ms %-24s lr=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X"
                 " -> %08X extra=%08X off=%llX %s\n",
                 static_cast<long long>(now - e.ms), e.op, e.lr, e.a[0], e.a[1], e.a[2], e.a[3],
                 e.a[4], e.a[5], e.result, e.extra, static_cast<unsigned long long>(e.offset),
                 e.name);
  }
  std::fflush(f);
}

void WriteIoTraceWindow(FILE* f, int64_t from_ms, int64_t to_ms) {
  if (!f) return;
  Entry copy[kEntries];
  uint64_t count;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::memcpy(copy, g_ring, sizeof(copy));
    count = g_count;
  }
  const uint64_t first = count > kEntries ? count - kEntries : 0;
  int shown = 0;
  for (uint64_t i = first; i < count; ++i) {
    const Entry& e = copy[i % kEntries];
    if (e.ms < from_ms || e.start_ms > to_ms) continue;
    std::fprintf(f, "[RP2-STALL]  io +%lld ms, %lld ms long: %s lr=%08X -> %08X extra=%08X off=%llX %s\n",
                 static_cast<long long>(e.start_ms - from_ms),
                 static_cast<long long>(e.ms - e.start_ms), e.op, e.lr, e.result, e.extra,
                 static_cast<unsigned long long>(e.offset), e.name);
    ++shown;
  }
  if (!shown) std::fprintf(f, "[RP2-STALL]  no file system calls\n");
}

}  // namespace repiggle2

using repiggle2::Next;
using repiggle2::NowMs;
using repiggle2::Record;
using repiggle2::ReadAnsiName;
using repiggle2::MaybeDelayRead;

// NtCreateFile(handle_out, access, object_attributes, iosb, alloc, attrs,
//              share, disposition, options)
extern "C" void __imp__NtCreateFile(PPCContext& __restrict ctx, uint8_t* base) {
  static const auto original = Next("__imp__NtCreateFile");
  const PPCContext before = ctx;
  char name[72];
  ReadAnsiName(base, before.r5.u32, name, sizeof(name));
  const int64_t t0 = NowMs();
  original(ctx, base);
  const uint32_t handle = before.r3.u32 ? REX_LOAD_U32(before.r3.u32) : 0;
  Record("NtCreateFile", before, ctx.r3.u32, handle, 0, name, t0);
}

// NtOpenFile(handle_out, access, object_attributes, iosb, share, options)
extern "C" void __imp__NtOpenFile(PPCContext& __restrict ctx, uint8_t* base) {
  static const auto original = Next("__imp__NtOpenFile");
  const PPCContext before = ctx;
  char name[72];
  ReadAnsiName(base, before.r5.u32, name, sizeof(name));
  const int64_t t0 = NowMs();
  original(ctx, base);
  const uint32_t handle = before.r3.u32 ? REX_LOAD_U32(before.r3.u32) : 0;
  Record("NtOpenFile", before, ctx.r3.u32, handle, 0, name, t0);
}

// NtReadFile(handle, event, apc, apc_ctx, iosb, buffer, length, offset_ptr)
extern "C" void __imp__NtReadFile(PPCContext& __restrict ctx, uint8_t* base) {
  static const auto original = Next("__imp__NtReadFile");
  const PPCContext before = ctx;
  const uint64_t offset = before.r10.u32 ? REX_LOAD_U64(before.r10.u32) : ~0ull;
  const int64_t t0 = NowMs();
  MaybeDelayRead();
  original(ctx, base);
  const uint32_t bytes = before.r7.u32 ? REX_LOAD_U32(before.r7.u32 + 4) : 0;
  char len[24];
  std::snprintf(len, sizeof(len), "len=%X", before.r9.u32);
  Record("NtReadFile", before, ctx.r3.u32, bytes, offset, len, t0);
}

extern "C" void __imp__NtReadFileScatter(PPCContext& __restrict ctx, uint8_t* base) {
  static const auto original = Next("__imp__NtReadFileScatter");
  const PPCContext before = ctx;
  const uint64_t offset = before.r10.u32 ? REX_LOAD_U64(before.r10.u32) : ~0ull;
  const int64_t t0 = NowMs();
  MaybeDelayRead();
  original(ctx, base);
  const uint32_t bytes = before.r7.u32 ? REX_LOAD_U32(before.r7.u32 + 4) : 0;
  char len[24];
  std::snprintf(len, sizeof(len), "len=%X", before.r9.u32);
  Record("NtReadFileScatter", before, ctx.r3.u32, bytes, offset, len, t0);
}

#define RP2_TRACE_SIMPLE(import, label)                                    \
  extern "C" void import(PPCContext& __restrict ctx, uint8_t* base) {      \
    static const auto original = Next(#import);                            \
    const PPCContext before = ctx;                                         \
    original(ctx, base);                                                   \
    Record(label, before, ctx.r3.u32, 0, 0, nullptr);                      \
  }

RP2_TRACE_SIMPLE(__imp__NtClose, "NtClose")
RP2_TRACE_SIMPLE(__imp__NtQueryInformationFile, "NtQueryInformationFile")
RP2_TRACE_SIMPLE(__imp__NtSetInformationFile, "NtSetInformationFile")
RP2_TRACE_SIMPLE(__imp__NtQueryDirectoryFile, "NtQueryDirectoryFile")

// NtQueryFullAttributesFile(object_attributes, info)
extern "C" void __imp__NtQueryFullAttributesFile(PPCContext& __restrict ctx, uint8_t* base) {
  static const auto original = Next("__imp__NtQueryFullAttributesFile");
  const PPCContext before = ctx;
  char name[72];
  ReadAnsiName(base, before.r3.u32, name, sizeof(name));
  original(ctx, base);
  Record("NtQueryFullAttributes", before, ctx.r3.u32, 0, 0, name);
}
