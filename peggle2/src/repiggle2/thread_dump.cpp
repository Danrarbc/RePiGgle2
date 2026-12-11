// RePiGgle2: native stack dump of every thread, for hang reports on Linux.
//
// Each thread is sent SIGUSR2 in turn; the handler records its stack with
// backtrace() into one shared slot, and the dumping thread waits for it.
// Recompiled guest functions call each other natively, so a native stack is
// also the guest call chain (sub_XXXXXXXX names the guest address).

#include "thread_dump.h"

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

}  // namespace repiggle2

#else  // !__linux__

namespace repiggle2 {
void InstallThreadDumpHandler() {}
void WriteAllThreadStacks(FILE*, unsigned) {}
unsigned CurrentKernelTid() { return 0; }
}  // namespace repiggle2

#endif
