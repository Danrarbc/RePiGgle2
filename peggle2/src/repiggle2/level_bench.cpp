// RePiGgle2: per-level benchmark (see level_bench.h).
//
// The game keeps every level it knows as an entry (built from
// levels\levels.json at startup); entries hold their .lvl file name in an
// MSVC std::string at +40. GameRules::LoadLevel (sub_821CA298) loads the
// entry at GameRules+988. The benchmark finds all entries once a level has
// loaded normally (from the array of entry pointers that holds the known
// one), then restarts the level from the pause menu and swaps the
// next entry in as the reload starts.

#include "level_bench.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <sys/stat.h>

#include "../cheats.h"
#if REPIGGLE2_NATIVE
#include "native/native_renderer.h"
#endif
#include "../rex_engine_monitor.h"

namespace repiggle2::bench {
namespace {

constexpr uint16_t kBtnUp = 0x0001, kBtnDown = 0x0002, kBtnStart = 0x0010, kBtnA = 0x1000;
constexpr uint32_t kLevelOffset = 988;  // GameRules: level entry
constexpr uint32_t kNameOffset = 40;    // level entry: file name (std::string)

enum class Stage {
  kWaitFirstLoad,  // the replay is still driving
  kSettle,         // a level is loading: wait for aiming
  kMeasure,        // play for the measured window
  kPause,          // pressed Start: wait for the pause menu
  kRestartSelect,  // on the pause menu: down to Restart, A
  kAwaitReload,    // restart chosen: wait for the loader
  kDone,
};

struct Level {
  uint32_t entry;
  std::string file;
};

std::mutex g_mutex;
Stage g_stage = Stage::kWaitFirstLoad;
uint64_t g_stage_ms = 0;
std::vector<Level> g_levels;
size_t g_next = 0;          // index of the level the next reload should load
int g_current = -1;         // level being measured (-1: the replay's own)
uint64_t g_restart_ms = 0;  // when Restart was chosen
uint64_t g_last_fire_ms = 0;
int g_attempt = 0;
int g_confirms = 0;
std::atomic<uint16_t> g_pad{0};
std::atomic<int> g_pad_polls{0};
std::atomic<bool> g_stop_replay{false};
std::atomic<int> g_exit_code{-1};
std::atomic<bool> g_load_seen{false};
uint64_t g_load_begin_ms = 0;
double g_load_ms = 0;
uint8_t* g_base = nullptr;
int g_seconds = 15;
size_t g_count = ~size_t(0);
size_t g_end = 0;  // one past the last level index to run
std::string g_filter;
std::vector<std::string> g_summary;
std::string g_shot_dir = "bench-shots";
bool g_shot_taken = false;

uint64_t NowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

uint32_t Load32(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}
void Store32(uint8_t* base, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(base + a, &v, 4);
}

bool ReadName(uint8_t* base, uint32_t s, std::string* out) {
  const uint32_t size = Load32(base, s + 16), cap = Load32(base, s + 20);
  if (size < 5 || size > 120 || cap < size || cap > 4096) return false;
  const uint32_t p = cap >= 16 ? Load32(base, s) : s;
  if (p < 0x30000000u || p >= 0x80000000u) return false;
  const char* c = reinterpret_cast<const char*>(base + p);
  for (uint32_t i = 0; i < size; ++i) {
    if (c[i] < 32 || c[i] > 126) return false;
  }
  out->assign(c, size);
  return out->size() > 4 && out->compare(out->size() - 4, 4, ".lvl") == 0;
}

bool IsEntry(uint8_t* base, uint32_t p, std::string* name) {
  if (p < 0x40000000u || p >= 0x50000000u || (p & 3)) return false;
  return ReadName(base, p + kNameOffset, name);
}

// The level manager keeps its entries in an array of pointers: find every
// word that points at the known entry and take the longest run of
// neighbouring words that all point at entries (objects with a ".lvl" name
// at +40). Guest heap only.
void FindLevels(uint8_t* base, uint32_t known) {
  std::vector<Level> found;
  uint32_t best_first = 0;
  size_t refs = 0;
  std::string name;
  for (uint32_t a = 0x40000000u; a < 0x50000000u; a += 4) {
    if (Load32(base, a) != known) continue;
    ++refs;
    uint32_t first = a, last = a;
    while (first > 0x40000000u && IsEntry(base, Load32(base, first - 4), &name)) first -= 4;
    while (last + 4 < 0x50000000u && IsEntry(base, Load32(base, last + 4), &name)) last += 4;
    const size_t n = (last - first) / 4 + 1;
    if (n > found.size()) {
      found.clear();
      for (uint32_t r = first; r <= last; r += 4) {
        const uint32_t e = Load32(base, r);
        IsEntry(base, e, &name);
        found.push_back({e, name});
      }
      best_first = first;
    }
  }
  std::fprintf(stderr, "[RP2-BENCH] known entry %08X: %zu pointers to it; longest entry array at %08X\n",
               known, refs, best_first);
  for (const Level& l : found) {
    if (!g_filter.empty() && l.file.find(g_filter) == std::string::npos) continue;
    g_levels.push_back(l);
  }
  g_end = std::min(g_levels.size(), g_count > g_levels.size() ? g_levels.size() : g_next + g_count);
  std::fprintf(stderr, "[RP2-BENCH] %zu level entries found (%zu after the filter), running %zu-%zu:\n",
               found.size(), g_levels.size(), g_next, g_end ? g_end - 1 : 0);
  for (size_t i = 0; i < g_levels.size(); ++i) {
    std::fprintf(stderr, "[RP2-BENCH]   %zu: %08X %s\n", i, g_levels[i].entry, g_levels[i].file.c_str());
  }
}

// A screenshot of the next frame, as <dir>/<name>.ppm (no-op without the
// native renderer or with REPIGGLE2_BENCH_SHOTS empty).
void Shot(const std::string& name) {
#if REPIGGLE2_NATIVE
  if (g_shot_dir.empty()) return;
  if (auto* r = repiggle2::native::Renderer::Get()) {
    std::string n = name;
    for (char& c : n) {
      if (c == '/' || c == '\\') c = '_';
    }
    r->RequestScreenshot(g_shot_dir + "/" + n + ".ppm");
  }
#else
  (void)name;
#endif
}

// Menu-step screenshots, numbered in order, to see what the pause menu did.
void StepShot(const char* what) {
  static int n = 0;
  char buf[96];
  std::snprintf(buf, sizeof buf, "step-%02d-%s", n++, what);
  Shot(buf);
}

void Press(uint16_t buttons, int polls = 6) {
  g_pad.store(buttons);
  g_pad_polls.store(polls);
}

void Enter(Stage s, uint64_t now) {
  g_stage = s;
  g_stage_ms = now;
}

void Finish(int code, const char* why) {
  std::fprintf(stderr, "[RP2-BENCH] finished: %s\n", why);
  for (const std::string& line : g_summary) std::fprintf(stderr, "[RP2-BENCH] summary %s\n", line.c_str());
  std::fflush(stderr);
  g_stage = Stage::kDone;
  g_exit_code.store(code);
}

}  // namespace

bool Enabled() {
  static const bool on = [] {
    const char* e = std::getenv("REPIGGLE2_BENCH");
    if (!(e && e[0] == '1')) return false;
    if (const char* s = std::getenv("REPIGGLE2_BENCH_SECONDS")) g_seconds = std::max(3, atoi(s));
    if (const char* s = std::getenv("REPIGGLE2_BENCH_START")) g_next = size_t(std::max(0, atoi(s)));
    if (const char* s = std::getenv("REPIGGLE2_BENCH_COUNT")) g_count = size_t(std::max(1, atoi(s)));
    if (const char* s = std::getenv("REPIGGLE2_BENCH_FILTER")) g_filter = s;
    if (const char* s = std::getenv("REPIGGLE2_BENCH_SHOTS")) g_shot_dir = s;
    if (!g_shot_dir.empty()) ::mkdir(g_shot_dir.c_str(), 0755);
    std::fprintf(stderr, "[RP2-BENCH] on: %d s per level, start %zu\n", g_seconds, g_next);
    return true;
  }();
  return on;
}

uint16_t PadButtons() {
  if (g_pad_polls.load() <= 0) return 0;
  g_pad_polls.fetch_sub(1);
  return g_pad.load();
}

bool WantsReplayStopped() { return g_stop_replay.load(); }

bool Finished(int* exit_code) {
  const int c = g_exit_code.load();
  if (c < 0) return false;
  *exit_code = c;
  return true;
}

void OnLevelLoadBegin(uint32_t game_rules, uint8_t* base) {
  if (!Enabled()) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_base = base;
  const uint32_t entry = Load32(base, game_rules + kLevelOffset);
  if (g_stage == Stage::kWaitFirstLoad && g_levels.empty()) {
    FindLevels(base, entry);
    g_stop_replay.store(true);
    std::fprintf(stderr, "[RP2-BENCH] the replay's level loads; taking over input after it\n");
  } else if (g_stage == Stage::kAwaitReload && g_next < g_end) {
    const Level& l = g_levels[g_next];
    Store32(base, game_rules + kLevelOffset, l.entry);
    g_current = int(g_next);
    ++g_next;
    std::fprintf(stderr, "[RP2-BENCH] level %d/%zu %s: loading (swapped in for %08X)\n", g_current,
                 g_levels.size(), l.file.c_str(), entry);
  } else {
    std::fprintf(stderr, "[RP2-BENCH] level load at stage %d, entry %08X (not swapped)\n",
                 int(g_stage), entry);
  }
  g_load_begin_ms = NowMs();
  std::fflush(stderr);
}

void OnLevelLoadEnd(uint32_t game_rules, uint8_t* base, uint32_t result) {
  (void)game_rules;
  (void)base;
  if (!Enabled()) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_load_ms = double(NowMs() - g_load_begin_ms);
  std::fprintf(stderr, "[RP2-BENCH] level file loaded in %.0f ms (result %u)\n", g_load_ms, result);
  g_load_seen.store(true);
}

void Tick(uint64_t now) {
  if (!Enabled()) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_stage == Stage::kDone) return;
  const uint64_t in_stage = now - g_stage_ms;
  const auto snap = peggle2::cheats::CaptureLiveSnapshot();
  const RexScreenId screen = rex_monitor::GetCurrentScreenId();
  const bool aiming = snap.valid && snap.in_gameplay && snap.game_state == 1;
  const bool ticking = rex_monitor::IsInGameplay();  // the cannon updated in the last 100 ms

  switch (g_stage) {
    case Stage::kWaitFirstLoad:
      if (g_load_seen.exchange(false)) {
        peggle2::cheats::g_cheat_infinite_balls.store(true);
        if (g_next >= g_end) {
          Finish(1, "no level entries to run");
          break;
        }
        Enter(Stage::kSettle, now);
      }
      break;

    case Stage::kSettle:
      if (aiming && in_stage > 1000) {
        const uint64_t ready_ms = g_restart_ms ? now - g_restart_ms : 0;
        if (g_current >= 0) {
          std::fprintf(stderr,
                       "[RP2-BENCH] level %d %s: ready to aim %llu ms after Restart (file load "
                       "%.0f ms); measuring %d s\n",
                       g_current, g_levels[g_current].file.c_str(),
                       static_cast<unsigned long long>(ready_ms), g_load_ms, g_seconds);
          char line[200];
          std::snprintf(line, sizeof line, "%d %s ready %llu ms, file %.0f ms", g_current,
                        g_levels[g_current].file.c_str(), static_cast<unsigned long long>(ready_ms),
                        g_load_ms);
          g_summary.push_back(line);
          Enter(Stage::kMeasure, now);
          g_last_fire_ms = now;
          g_shot_taken = false;
        } else {
          std::fprintf(stderr, "[RP2-BENCH] the replay's level is ready: starting the run\n");
          g_attempt = 0;
          Enter(Stage::kPause, now);
          Press(kBtnStart);
        }
      } else if (in_stage > 60000) {
        Finish(2, "a level never became ready to aim");
      }
      break;

    case Stage::kMeasure:
      // One screenshot per level, to check the level shown is the one asked
      // for (REPIGGLE2_BENCH_SHOTS: folder, default bench-shots; empty: none).
      if (!g_shot_taken && in_stage >= 5000) {
        g_shot_taken = true;
        char num[16];
        std::snprintf(num, sizeof num, "%03d-", g_current);
        Shot(num + g_levels[g_current].file);
      }
      if (in_stage >= uint64_t(g_seconds) * 1000) {
        std::fprintf(stderr, "[RP2-BENCH] level %d: measure end\n", g_current);
        if (g_next >= g_end) {
          Finish(0, "all levels done");
          break;
        }
        g_attempt = 0;
        Enter(Stage::kPause, now);
        Press(kBtnStart);
      } else if (aiming && now - g_last_fire_ms > 4000) {
        Press(kBtnA, 4);  // fire
        g_last_fire_ms = now;
      }
      break;

    case Stage::kPause:
      // Paused = the cannon stopped updating (the pause menu is found by
      // reading pixels, which the native renderer doesn't feed).
      if (!ticking && in_stage > 800) {
        std::fprintf(stderr, "[RP2-BENCH] paused (screen %d): Down to Restart\n", int(screen));
        StepShot("paused");
        Enter(Stage::kRestartSelect, now);
        Press(kBtnDown, 4);
      } else if (in_stage > 4000) {
        if (++g_attempt > 3) {
          Finish(3, "Start never paused the game");
          break;
        }
        std::fprintf(stderr, "[RP2-BENCH] not paused yet (screen %d, cannon updating): Start again\n",
                     int(screen));
        Enter(Stage::kPause, now);
        Press(kBtnStart);
      }
      break;

    case Stage::kRestartSelect:
      if (in_stage > 600) {
        std::fprintf(stderr, "[RP2-BENCH] choosing Restart\n");
        StepShot("after-down");
        Press(kBtnA, 4);
        g_restart_ms = now;
        g_load_seen.store(false);
        g_confirms = 0;
        Enter(Stage::kAwaitReload, now);
      }
      break;

    case Stage::kAwaitReload:
      if (g_load_seen.exchange(false)) {
        Enter(Stage::kSettle, now);
      } else if (ticking && in_stage > 1500) {
        // Playing again without a reload: that was Resume, not Restart.
        if (++g_attempt > 3) {
          Finish(5, "couldn't choose Restart (the game resumed instead)");
          break;
        }
        std::fprintf(stderr, "[RP2-BENCH] the game resumed instead of restarting: pausing again\n");
        Enter(Stage::kPause, now);
        Press(kBtnStart);
      } else if (!ticking && in_stage > 2000 + 1500 * uint64_t(g_confirms) && g_confirms < 3) {
        // Still paused with no reload: maybe a confirmation. Take the default.
        ++g_confirms;
        std::fprintf(stderr, "[RP2-BENCH] no reload yet (screen %d): A (%d)\n", int(screen), g_confirms);
        StepShot("no-reload");
        Press(kBtnA, 4);
      } else if (in_stage > 20000) {
        Finish(4, "Restart did not reload the level (no call to the level loader)");
      }
      break;

    case Stage::kDone:
      break;
  }
}

}  // namespace repiggle2::bench
