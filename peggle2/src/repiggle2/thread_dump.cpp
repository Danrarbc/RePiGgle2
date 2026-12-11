// RePiGgle2: native stack dump of every thread, for hang reports on Linux.
//
// Each thread is sent SIGUSR2 in turn; the handler records its stack with
// backtrace() into one shared slot, and the dumping thread waits for it.
// Recompiled guest functions call each other natively, so a native stack is
// also the guest call chain (sub_XXXXXXXX names the guest address).

#include "thread_dump.h"

#include "io_trace.h"

#if defined(__linux__)

#include <dirent.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace repiggle2 {
namespace {

constexpr int kMaxFrames = 64;

struct Slot {
  std::atomic<int> state{0};  // 0 idle, 1 waiting for the handler, 2 done
  int frames = 0;
  void* pcs[kMaxFrames]{};
};

Slot g_slot;
std::mutex g_dump_mutex;
std::atomic<bool> g_installed{false};

void Handler(int, siginfo_t*, void*) {
  if (g_slot.state.load(std::memory_order_acquire) != 1) return;
  const int saved_errno = errno;
  g_slot.frames = backtrace(g_slot.pcs, kMaxFrames);
  g_slot.state.store(2, std::memory_order_release);
  errno = saved_errno;
}

std::string ReadSmallFile(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "r");
  if (!f) return {};
  char buf[512];
  size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  buf[n] = '\0';
  std::string s(buf);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
  return s;
}

std::vector<unsigned> ListThreads() {
  std::vector<unsigned> tids;
  DIR* d = opendir("/proc/self/task");
  if (!d) return tids;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    tids.push_back(static_cast<unsigned>(std::strtoul(e->d_name, nullptr, 10)));
  }
  closedir(d);
  std::sort(tids.begin(), tids.end());
  return tids;
}

struct TaskStat {
  char state = '?';
  unsigned long long cpu_ticks = 0;  // utime + stime
  int priority = 0;
  unsigned policy = 0;
};

bool ReadTaskStat(unsigned tid, TaskStat* out) {
  std::string s = ReadSmallFile("/proc/self/task/" + std::to_string(tid) + "/stat");
  // The name (field 2) is in parentheses and may contain spaces.
  size_t close = s.rfind(')');
  if (close == std::string::npos || close + 2 >= s.size()) return false;
  std::vector<std::string> fields;  // fields[0] is field 3 (state)
  size_t pos = close + 2;
  while (pos < s.size()) {
    size_t sp = s.find(' ', pos);
    if (sp == std::string::npos) sp = s.size();
    fields.push_back(s.substr(pos, sp - pos));
    pos = sp + 1;
  }
  if (fields.size() < 39) return false;
  out->state = fields[0].empty() ? '?' : fields[0][0];
  out->cpu_ticks = std::strtoull(fields[11].c_str(), nullptr, 10) +   // utime (14)
                   std::strtoull(fields[12].c_str(), nullptr, 10);    // stime (15)
  out->priority = std::atoi(fields[15].c_str());                      // priority (18)
  out->policy = static_cast<unsigned>(std::strtoul(fields[38].c_str(), nullptr, 10));  // (41)
  return true;
}

// Returns the number of frames captured, or -1 if the thread did not answer.
int CaptureThread(unsigned tid, void** pcs) {
  g_slot.frames = 0;
  g_slot.state.store(1, std::memory_order_release);
  if (syscall(SYS_tgkill, getpid(), tid, SIGUSR2) != 0) {
    g_slot.state.store(0, std::memory_order_release);
    return -1;
  }
  for (int i = 0; i < 200; ++i) {  // up to ~200 ms
    if (g_slot.state.load(std::memory_order_acquire) == 2) {
      int n = g_slot.frames;
      std::memcpy(pcs, g_slot.pcs, sizeof(void*) * static_cast<size_t>(n));
      g_slot.state.store(0, std::memory_order_release);
      return n;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  // No answer in time: reset, so a late handler sees state 0 and does nothing.
  g_slot.state.store(0, std::memory_order_release);
  return -1;
}

void WriteFrames(FILE* f, void** pcs, int n, int skip) {
  for (int i = skip; i < n; ++i) {
    Dl_info info{};
    const uintptr_t pc = reinterpret_cast<uintptr_t>(pcs[i]);
    if (dladdr(pcs[i], &info) && info.dli_fname) {
      const char* base = std::strrchr(info.dli_fname, '/');
      base = base ? base + 1 : info.dli_fname;
      const uintptr_t off = pc - reinterpret_cast<uintptr_t>(info.dli_fbase);
      if (info.dli_sname) {
        std::fprintf(f, "    #%-2d %s+0x%zx  %s+0x%zx\n", i - skip, base, static_cast<size_t>(off),
                     info.dli_sname,
                     static_cast<size_t>(pc - reinterpret_cast<uintptr_t>(info.dli_saddr)));
      } else {
        std::fprintf(f, "    #%-2d %s+0x%zx\n", i - skip, base, static_cast<size_t>(off));
      }
    } else {
      std::fprintf(f, "    #%-2d 0x%zx\n", i - skip, static_cast<size_t>(pc));
    }
  }
}

}  // namespace

unsigned CurrentKernelTid() { return static_cast<unsigned>(syscall(SYS_gettid)); }

void InstallThreadDumpHandler() {
  if (g_installed.exchange(true)) return;
  // backtrace() loads libgcc on first use; do that now, not in the handler.
  void* warm[2];
  backtrace(warm, 2);
  struct sigaction sa{};
  sa.sa_sigaction = Handler;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGUSR2, &sa, nullptr);
}

void WriteAllThreadStacks(FILE* f, unsigned main_tid) {
  if (!f) return;
  InstallThreadDumpHandler();
  std::lock_guard<std::mutex> lock(g_dump_mutex);
  const unsigned self = CurrentKernelTid();

  // CPU use per thread over half a second: shows who is spinning.
  std::map<unsigned, TaskStat> before;
  for (unsigned tid : ListThreads()) {
    TaskStat st;
    if (ReadTaskStat(tid, &st)) before[tid] = st;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  const long hz = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;

  const std::vector<unsigned> tids = ListThreads();
  std::fprintf(f, "\nThreads (%zu; cpu%% over 0.5 s; state R=running S=sleeping D=disk):\n",
               tids.size());
  void* pcs[kMaxFrames];
  for (unsigned tid : tids) {
    TaskStat st;
    ReadTaskStat(tid, &st);
    double cpu = -1.0;
    auto it = before.find(tid);
    if (it != before.end()) {
      cpu = 100.0 * static_cast<double>(st.cpu_ticks - it->second.cpu_ticks) /
            (0.5 * static_cast<double>(hz));
    }
    const std::string base = "/proc/self/task/" + std::to_string(tid);
    const std::string comm = ReadSmallFile(base + "/comm");
    const std::string wchan = ReadSmallFile(base + "/wchan");
    std::fprintf(f, "  tid %u \"%s\"%s%s state=%c cpu=%.0f%% prio=%d policy=%u wchan=%s\n", tid,
                 comm.c_str(), tid == main_tid ? " [main XThread]" : "",
                 tid == self ? " [this thread]" : "", st.state, cpu, st.priority, st.policy,
                 wchan.empty() ? "?" : wchan.c_str());
    if (tid == self) continue;
    int n = CaptureThread(tid, pcs);
    if (n < 0) {
      std::fprintf(f, "    (no answer)\n");
      continue;
    }
    // Frames 0-1 are the handler and the signal trampoline.
    WriteFrames(f, pcs, n, 1);
  }

  if (main_tid != 0 && main_tid != self) {
    for (int sample = 1; sample <= 4; ++sample) {
      std::this_thread::sleep_for(std::chrono::milliseconds(37));
      int n = CaptureThread(main_tid, pcs);
      std::fprintf(f, "\nMain XThread tid %u, extra sample %d:\n", main_tid, sample);
      if (n < 0) {
        std::fprintf(f, "    (no answer)\n");
        continue;
      }
      WriteFrames(f, pcs, n, 1);
    }
  }
  std::fflush(f);
}

// ---------------------------------------------------------------------------
// Sampling profiler, REPIGGLE2_PROFILE="start_s,duration_s" (e.g. "90,20").
// Samples the native stacks of the main guest thread, the GPU command thread,
// the Wwise threads and the host main thread about 100 times a second. The
// samples are wall-clock: a thread that is waiting shows where it waits.
// Writes every distinct stack with its count to <dir>/repiggle2_profile.txt;
// addresses are module+offset, named offline with the unstripped build.
// ---------------------------------------------------------------------------
namespace {

struct ProfTarget {
  unsigned tid = 0;
  std::string name;
  std::map<std::vector<uintptr_t>, unsigned> stacks;
  unsigned samples = 0;
  unsigned missed = 0;
};

void RunProfiler(std::string out_path, int start_s, int dur_s) {
  std::this_thread::sleep_for(std::chrono::seconds(start_s));
  const unsigned self = CurrentKernelTid();
  const unsigned pid = static_cast<unsigned>(getpid());
  std::vector<ProfTarget> targets;
  for (unsigned tid : ListThreads()) {
    if (tid == self) continue;
    const std::string comm =
        ReadSmallFile("/proc/self/task/" + std::to_string(tid) + "/comm");
    const bool want = tid == pid || comm.rfind("Main XThread", 0) == 0 ||
                      comm.rfind("GPU Commands", 0) == 0 || comm.rfind("AK::", 0) == 0 ||
                      comm.rfind("Audio Worker", 0) == 0 || comm.rfind("XThread", 0) == 0;
    if (want) {
      ProfTarget t;
      t.tid = tid;
      t.name = comm;
      targets.push_back(std::move(t));
    }
  }
  std::printf("[RP2-PROFILE] sampling %zu threads\n", targets.size());
  std::fflush(stdout);
  void* pcs[kMaxFrames];
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(dur_s);
  auto next = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() < end) {
    for (auto& t : targets) {
      int n;
      {
        std::lock_guard<std::mutex> lock(g_dump_mutex);
        n = CaptureThread(t.tid, pcs);
      }
      if (n < 0) {
        ++t.missed;
        continue;
      }
      // Frame 0 is the handler and frame 1 the signal trampoline.
      std::vector<uintptr_t> key;
      for (int i = 2; i < n; ++i) key.push_back(reinterpret_cast<uintptr_t>(pcs[i]));
      ++t.stacks[key];
      ++t.samples;
    }
    next += std::chrono::milliseconds(10);
    std::this_thread::sleep_until(next);
  }
  FILE* f = std::fopen(out_path.c_str(), "w");
  if (!f) return;
  std::fprintf(f, "RePiGgle2 profile: %d s starting at %d s, wall-clock samples every 10 ms\n",
               dur_s, start_s);
  for (auto& t : targets) {
    std::fprintf(f, "\n=== thread %u \"%s\": %u samples, %u missed, %zu distinct stacks\n",
                 t.tid, t.name.c_str(), t.samples, t.missed, t.stacks.size());
    std::vector<std::pair<unsigned, const std::vector<uintptr_t>*>> order;
    for (auto& kv : t.stacks) order.push_back({kv.second, &kv.first});
    std::sort(order.begin(), order.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    for (auto& [count, stack] : order) {
      std::fprintf(f, "-- %u\n", count);
      void* frames[kMaxFrames];
      for (size_t i = 0; i < stack->size(); ++i) frames[i] = reinterpret_cast<void*>((*stack)[i]);
      WriteFrames(f, frames, static_cast<int>(stack->size()), 0);
    }
  }
  std::fclose(f);
  std::printf("[RP2-PROFILE] wrote %s\n", out_path.c_str());
  std::fflush(stdout);
}

}  // namespace

// ---------------------------------------------------------------------------
// Stall watcher, REPIGGLE2_STALL_MS=N (e.g. 100). Samples the same threads as
// the profiler every 10 ms and keeps the last two seconds. When no frame has
// been presented for more than N ms, it writes a report once frames resume:
// how long the gap was, each thread's commonest stacks during it, and the
// file system calls made in it. Lines start "[RP2-STALL]"; addresses are
// module+offset, named offline with the unstripped build.
// ---------------------------------------------------------------------------
namespace {

std::atomic<int64_t> g_last_present_ms{0};

int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct StallSample {
  int64_t ms;
  std::vector<uintptr_t> stack;
};

struct StallTarget {
  unsigned tid = 0;
  std::string name;
  std::vector<StallSample> ring;  // oldest first, last ~2 s
};

bool WantThread(unsigned tid, unsigned pid, const std::string& comm) {
  return tid == pid || comm.rfind("Main XThread", 0) == 0 || comm.rfind("GPU Commands", 0) == 0 ||
         comm.rfind("AK::", 0) == 0 || comm.rfind("Audio Worker", 0) == 0 ||
         comm.rfind("XThread", 0) == 0;
}

void ReportStall(std::vector<StallTarget>& targets, int64_t from, int64_t to) {
  std::printf("[RP2-STALL] %lld ms without a frame\n", static_cast<long long>(to - from));
  for (auto& t : targets) {
    std::map<std::vector<uintptr_t>, unsigned> counts;
    unsigned n = 0;
    for (const auto& smp : t.ring) {
      if (smp.ms <= from || smp.ms > to) continue;
      ++counts[smp.stack];
      ++n;
    }
    if (!n) continue;
    std::vector<std::pair<unsigned, const std::vector<uintptr_t>*>> order;
    for (auto& kv : counts) order.push_back({kv.second, &kv.first});
    std::sort(order.begin(), order.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    std::printf("[RP2-STALL]  thread %u \"%s\": %u samples, %zu distinct stacks\n", t.tid,
                t.name.c_str(), n, counts.size());
    for (size_t k = 0; k < order.size() && k < 2; ++k) {
      std::printf("[RP2-STALL]   -- %u of %u\n", order[k].first, n);
      void* frames[kMaxFrames];
      const auto& st = *order[k].second;
      const int depth = static_cast<int>(std::min<size_t>(st.size(), 28));
      for (int i = 0; i < depth; ++i) frames[i] = reinterpret_cast<void*>(st[size_t(i)]);
      WriteFrames(stdout, frames, depth, 0);
    }
  }
  WriteIoTraceWindow(stdout, from - 50, to);
  std::printf("[RP2-STALL] end of report\n");
  std::fflush(stdout);
}

void RunStallWatcher(int threshold_ms) {
  const unsigned self = CurrentKernelTid();
  const unsigned pid = static_cast<unsigned>(getpid());
  std::vector<StallTarget> targets;
  int64_t next_scan = 0;
  int64_t stall_from = 0;  // last present before the current gap (0: none)
  int reports = 0;
  void* pcs[kMaxFrames];
  auto next = std::chrono::steady_clock::now();
  for (;;) {
    const int64_t now = SteadyMs();
    if (now >= next_scan) {  // threads come and go: look again every 2 s
      next_scan = now + 2000;
      for (unsigned tid : ListThreads()) {
        if (tid == self) continue;
        bool known = false;
        for (auto& t : targets) known = known || t.tid == tid;
        if (known) continue;
        const std::string comm =
            ReadSmallFile("/proc/self/task/" + std::to_string(tid) + "/comm");
        if (!WantThread(tid, pid, comm)) continue;
        StallTarget t;
        t.tid = tid;
        t.name = comm;
        targets.push_back(std::move(t));
      }
    }
    for (auto& t : targets) {
      int n;
      {
        std::lock_guard<std::mutex> lock(g_dump_mutex);
        n = CaptureThread(t.tid, pcs);
      }
      if (n < 0) continue;
      StallSample smp;
      smp.ms = SteadyMs();
      for (int i = 2; i < n; ++i) smp.stack.push_back(reinterpret_cast<uintptr_t>(pcs[i]));
      t.ring.push_back(std::move(smp));
      size_t drop = 0;
      while (drop < t.ring.size() && t.ring[drop].ms < now - 2000) ++drop;
      if (drop) t.ring.erase(t.ring.begin(), t.ring.begin() + static_cast<long>(drop));
    }
    const int64_t last = g_last_present_ms.load(std::memory_order_relaxed);
    if (last) {
      if (!stall_from && now - last > threshold_ms) {
        stall_from = last;
      } else if (stall_from && last > stall_from) {
        if (reports < 200) {
          ++reports;
          ReportStall(targets, stall_from, last);
        }
        stall_from = 0;
      }
    }
    next += std::chrono::milliseconds(10);
    const auto wake = std::chrono::steady_clock::now();
    if (next < wake) next = wake;  // sampling fell behind: don't burst
    std::this_thread::sleep_until(next);
  }
}

}  // namespace

void NotePresent() { g_last_present_ms.store(SteadyMs(), std::memory_order_relaxed); }

void StartStallWatcherFromEnv() {
  const char* v = std::getenv("REPIGGLE2_STALL_MS");
  const int ms = v ? std::atoi(v) : 0;
  if (ms <= 0) return;
  InstallThreadDumpHandler();
  std::printf("[RP2-STALL] reporting gaps of more than %d ms between frames\n", ms);
  std::fflush(stdout);
  std::thread(RunStallWatcher, ms).detach();
}

void StartProfilerFromEnv(const char* out_dir) {
  const char* v = std::getenv("REPIGGLE2_PROFILE");
  if (!v || !*v) return;
  int start_s = 90;
  int dur_s = 20;
  std::sscanf(v, "%d,%d", &start_s, &dur_s);
  InstallThreadDumpHandler();
  std::string path = std::string(out_dir && *out_dir ? out_dir : ".") + "/repiggle2_profile.txt";
  std::printf("[RP2-PROFILE] will sample for %d s starting at %d s -> %s\n", dur_s, start_s,
              path.c_str());
  std::fflush(stdout);
  std::thread(RunProfiler, std::move(path), start_s, dur_s).detach();
}

}  // namespace repiggle2

#else  // !__linux__

namespace repiggle2 {
void InstallThreadDumpHandler() {}
void WriteAllThreadStacks(FILE*, unsigned) {}
unsigned CurrentKernelTid() { return 0; }
void StartProfilerFromEnv(const char*) {}
void NotePresent() {}
void StartStallWatcherFromEnv() {}
}  // namespace repiggle2

#endif
