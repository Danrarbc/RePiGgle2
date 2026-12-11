// RePiGgle2: per-level benchmark (see level_bench.h).
//
// The game keeps every level it knows as an entry (built from
// levels\levels.json at startup); entries hold their .lvl file name in an
// MSVC std::string at +40. GameRules::LoadLevel (sub_821CA298) loads the
// entry at GameRules+988. The benchmark finds all entries once a level has
// loaded normally (from the array of entry pointers that holds the known
// one), then has the game restart in place with each entry in turn: the
// gameplay screen's update (sub_822996E0, this = screen S) handles a
// restart request (S+504 set and flag +17 of the object at S+1028) by
// tearing the session down and calling sub_82298CF8(S), which loads the
// entry at S+476. The pause menu isn't used.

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

constexpr uint16_t kBtnA = 0x1000;
constexpr uint32_t kLevelOffset = 988;  // GameRules: level entry
constexpr uint32_t kLoadedFlag = 980;   // GameRules: a level is loaded (byte; +981: running)
constexpr uint32_t kNameOffset = 40;    // level entry: file name (std::string)
constexpr uint32_t kBackgroundOffset = 412;  // level entry: background record
constexpr uint32_t kFlagRestart = 17;    // request flags object: restart (16 is quit)

enum class Stage {
  kWaitFirstLoad,  // the replay is still driving
  kSettle,         // a level is loading: wait for aiming
  kShot,           // ready: screenshot taken, wait a second before measuring
  kMeasure,        // play for the measured window
  kRequest,        // waiting for the gameplay screen's update to take the restart
  kAwaitReload,    // restart requested: wait for the loader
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
std::atomic<uint16_t> g_pad{0};
std::atomic<int> g_pad_polls{0};
uint32_t g_screen = 0;        // gameplay screen the last load was asked of
uint32_t g_state_offset = 0;  // its state word (0: none), logged while waiting
uint64_t g_last_state_log_ms = 0;
bool g_sweep = false;         // REPIGGLE2_BENCH_SWEEP=1: aim each shot at the next angle
std::atomic<bool> g_aim_on{false};
std::atomic<float> g_aim{0.0f};
int g_shot = 0;               // shots fired in the current level
bool g_fire_pending = false;  // aim set, fire once it has settled
int g_pegs_start = -1;        // unhit pegs when measuring began
// Radians from straight down; 4 shots fit a 15 s window.
constexpr float kSweep[] = {-0.6f, 0.6f, -0.2f, 0.2f, -1.0f, 1.0f};
bool g_bg_pending = false;    // the next background setup gets the benchmark's entry
uint64_t g_bg_begin_ms = 0;
double g_bg_ms = 0;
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
uint64_t g_ready_ms = 0;  // switch to ready to aim, for the level being measured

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

// REPIGGLE2_BENCH_FILTER: either text the file name must contain, or a
// comma-separated list of exact file names ("a.lvl,b.lvl").
bool MatchesFilter(const std::string& file) {
  if (g_filter.find(',') == std::string::npos && g_filter.find(".lvl") == std::string::npos) {
    return file.find(g_filter) != std::string::npos;
  }
  size_t pos = 0;
  while (pos <= g_filter.size()) {
    size_t comma = g_filter.find(',', pos);
    if (comma == std::string::npos) comma = g_filter.size();
    if (g_filter.compare(pos, comma - pos, file) == 0) return true;
    pos = comma + 1;
  }
  return false;
}

// Any printable MSVC std::string (for log lines).
std::string ReadText(uint8_t* base, uint32_t s) {
  const uint32_t size = Load32(base, s + 16), cap = Load32(base, s + 20);
  if (size == 0 || size > 120 || cap < size || cap > 4096) return "?";
  const uint32_t p = cap >= 16 ? Load32(base, s) : s;
  if (p < 0x30000000u || p >= 0x80000000u) return "?";
  std::string out(reinterpret_cast<const char*>(base + p), size);
  for (char c : out) {
    if (c < 32 || c > 126) return "?";
  }
  return out;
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
  size_t repeats = 0;
  for (const Level& l : found) {
    if (!g_filter.empty() && !MatchesFilter(l.file)) continue;
    bool seen = false;
    for (const Level& k : g_levels) seen = seen || k.file == l.file;
    if (seen) {
      ++repeats;  // challenge entries reuse the main levels' files
      continue;
    }
    g_levels.push_back(l);
  }
  std::fprintf(stderr, "[RP2-BENCH] skipping %zu entries that repeat a level file\n", repeats);
  g_end = std::min(g_levels.size(), g_count > g_levels.size() ? g_levels.size() : g_next + g_count);
  std::fprintf(stderr, "[RP2-BENCH] %zu level entries found (%zu to run after the filter), running %zu-%zu:\n",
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
    if (const char* s = std::getenv("REPIGGLE2_BENCH_SWEEP")) g_sweep = s[0] == '1';
    if (!g_shot_dir.empty()) ::mkdir(g_shot_dir.c_str(), 0755);
    std::fprintf(stderr, "[RP2-BENCH] on: %d s per level, start %zu, aim %s\n", g_seconds, g_next,
                 g_sweep ? "swept per shot" : "where the cannon is");
    return true;
  }();
  return on;
}

uint16_t PadButtons() {
  if (g_pad_polls.load() <= 0) return 0;
  g_pad_polls.fetch_sub(1);
  return g_pad.load();
}

bool AimAngle(float* radians) {
  if (!g_aim_on.load()) return false;
  *radians = g_aim.load();
  return true;
}

bool WantsReplayStopped() { return g_stop_replay.load(); }

bool Finished(int* exit_code) {
  const int c = g_exit_code.load();
  if (c < 0) return false;
  *exit_code = c;
  return true;
}

bool OnLevelLoadBegin(uint32_t game_rules, uint8_t* base) {
  if (!Enabled()) return false;
  bool swapped = false;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_base = base;
  const uint32_t entry = Load32(base, game_rules + kLevelOffset);
  if (g_stage == Stage::kWaitFirstLoad && g_levels.empty()) {
    FindLevels(base, entry);
    g_stop_replay.store(true);
    std::fprintf(stderr, "[RP2-BENCH] the replay's level loads; taking over input after it\n");
  } else if (g_stage == Stage::kAwaitReload && g_current >= 0) {
    const Level& l = g_levels[g_current];
    if (entry != l.entry) {
      std::fprintf(stderr, "[RP2-BENCH] the restart is loading %08X, not %08X: swapping it\n", entry,
                   l.entry);
      Store32(base, game_rules + kLevelOffset, l.entry);
    }
    std::fprintf(stderr, "[RP2-BENCH] level %d/%zu %s: loading (+980 %u, +981 %u)\n", g_current,
                 g_levels.size(), l.file.c_str(), base[game_rules + kLoadedFlag],
                 base[game_rules + kLoadedFlag + 1]);
    swapped = true;
  } else {
    std::fprintf(stderr, "[RP2-BENCH] level load at stage %d, entry %08X (not swapped)\n",
                 int(g_stage), entry);
  }
  g_load_begin_ms = NowMs();
  std::fflush(stderr);
  return swapped;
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

uint32_t OnBackgroundBegin(uint32_t entry, uint8_t* base) {
  if (!Enabled()) return entry;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_bg_begin_ms = NowMs();
  if (!g_bg_pending || g_current < 0) return entry;
  g_bg_pending = false;
  const uint32_t mine = g_levels[g_current].entry;
  const uint32_t bg = Load32(base, mine + kBackgroundOffset);
  std::fprintf(stderr, "[RP2-BENCH] level %d %s: background %s (record %08X; the game asked for entry %08X)\n",
               g_current, g_levels[g_current].file.c_str(),
               bg >= 0x40000000u && bg < 0x50000000u ? ReadText(base, bg + 28).c_str() : "none", bg, entry);
  return mine;
}

void OnBackgroundEnd() {
  if (!Enabled()) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_bg_ms = double(NowMs() - g_bg_begin_ms);
  std::fprintf(stderr, "[RP2-BENCH] background set up in %.0f ms\n", g_bg_ms);
}

void OnGameScreenUpdate(uint32_t screen, uint8_t* base, const ScreenLayout& layout) {
  if (!Enabled()) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_stage != Stage::kRequest || g_next >= g_end) return;
  const Level& l = g_levels[g_next];
  char how[64];
  if (layout.state) {
    const uint32_t was = Load32(base, screen + layout.state);
    if (base[screen + layout.pending]) return;  // the game has a request of its own pending
    Store32(base, screen + layout.state, layout.load_state);
    std::snprintf(how, sizeof how, "state %u -> %u", was, layout.load_state);
  } else {
    const uint32_t flags = Load32(base, screen + layout.flags);
    if (flags < 0x40000000u || flags >= 0x50000000u) {
      std::fprintf(stderr, "[RP2-BENCH] gameplay screen %08X: no request object (%08X)\n", screen, flags);
      return;
    }
    if (base[screen + layout.pending]) return;
    if (layout.entry) Store32(base, screen + layout.entry, l.entry);
    base[flags + kFlagRestart] = 1;
    base[screen + layout.pending] = 1;
    std::snprintf(how, sizeof how, "restart request");
  }
  g_current = int(g_next);
  ++g_next;
  g_bg_pending = true;
  g_bg_ms = 0;
  g_load_seen.store(false);
  g_restart_ms = NowMs();
  g_last_state_log_ms = g_restart_ms;
  g_base = base;
  Enter(Stage::kAwaitReload, g_restart_ms);
  g_screen = screen;
  g_state_offset = layout.state;
  std::fprintf(stderr, "[RP2-BENCH] level %d/%zu %s: %s (%s screen %08X)\n", g_current,
               g_levels.size(), l.file.c_str(), how, layout.name, screen);
  std::fflush(stderr);
}

void Tick(uint64_t now) {
  if (!Enabled()) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_stage == Stage::kDone) return;
  const uint64_t in_stage = now - g_stage_ms;
  const auto snap = peggle2::cheats::CaptureLiveSnapshot();
  const bool aiming = snap.valid && snap.in_gameplay && snap.game_state == 1;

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
        if (g_current >= 0) {
          // The screenshot (a readback and a file write on the game's thread,
          // ~140 ms on the Pi) is taken now, and measuring starts a second
          // later, so it isn't counted as a hitch.
          g_ready_ms = g_restart_ms ? now - g_restart_ms : 0;
          char num[16];
          std::snprintf(num, sizeof num, "%03d-", g_current);
          Shot(num + g_levels[g_current].file);
          Enter(Stage::kShot, now);
        } else {
          std::fprintf(stderr, "[RP2-BENCH] the replay's level is ready: starting the run\n");
          Enter(Stage::kRequest, now);
        }
      } else if (in_stage > 60000) {
        Finish(2, "a level never became ready to aim");
      }
      break;

    case Stage::kShot:
      if (in_stage >= 1000) {
        std::fprintf(stderr,
                     "[RP2-BENCH] level %d %s: ready to aim %llu ms after the switch (background "
                     "%.0f ms, file load %.0f ms); measuring %d s\n",
                     g_current, g_levels[g_current].file.c_str(),
                     static_cast<unsigned long long>(g_ready_ms), g_bg_ms, g_load_ms, g_seconds);
        char line[200];
        std::snprintf(line, sizeof line, "%d %s ready %llu ms, background %.0f ms, file %.0f ms",
                      g_current, g_levels[g_current].file.c_str(),
                      static_cast<unsigned long long>(g_ready_ms), g_bg_ms, g_load_ms);
        g_summary.push_back(line);
        Enter(Stage::kMeasure, now);
        g_last_fire_ms = now;
        g_shot = 0;
        g_fire_pending = false;
        g_pegs_start = snap.valid ? snap.unhit_pegs : -1;
      }
      break;

    case Stage::kMeasure:
      if (in_stage >= uint64_t(g_seconds) * 1000) {
        g_aim_on.store(false);
        const int hit = (g_pegs_start >= 0 && snap.valid) ? g_pegs_start - snap.unhit_pegs : -1;
        std::fprintf(stderr, "[RP2-BENCH] level %d: measure end (%d shots, %d of %d pegs hit)\n",
                     g_current, g_shot, hit, snap.valid ? snap.total_pegs : -1);
        if (g_current >= 0 && !g_summary.empty()) {
          char tail[64];
          std::snprintf(tail, sizeof tail, ", %d shots, %d pegs hit", g_shot, hit);
          g_summary.back() += tail;
        }
        if (g_next >= g_end) {
          Finish(0, "all levels done");
          break;
        }
        Enter(Stage::kRequest, now);
      } else if (g_fire_pending && now - g_last_fire_ms >= 500) {
        Press(kBtnA, 4);  // fire once the aim has settled
        g_fire_pending = false;
        g_last_fire_ms = now;
        ++g_shot;
      } else if (aiming && !g_fire_pending && now - g_last_fire_ms > 4000) {
        if (g_sweep) {
          g_aim.store(kSweep[g_shot % int(sizeof kSweep / sizeof kSweep[0])]);
          g_aim_on.store(true);
          g_fire_pending = true;  // fires 500 ms from now
        } else {
          Press(kBtnA, 4);
          ++g_shot;
        }
        g_last_fire_ms = now;
      }
      break;

    case Stage::kRequest:
      if (in_stage > 5000) Finish(6, "the gameplay screen's update never took the restart request");
      break;

    case Stage::kAwaitReload:
      if (g_load_seen.exchange(false)) {
        Enter(Stage::kSettle, now);
      } else if (in_stage > 20000) {
        Finish(4, "the restart request didn't reach the level loader");
      } else if (now - g_last_state_log_ms >= 2000) {
        g_last_state_log_ms = now;
        if (g_state_offset && g_base) {
          std::fprintf(stderr, "[RP2-BENCH] waiting for the load: screen state %u\n",
                       Load32(g_base, g_screen + g_state_offset));
        }
        if (in_stage >= 4000 && in_stage < 6000) {
          char name[32];
          std::snprintf(name, sizeof name, "wait-%03d", g_current);
          Shot(name);
        }
      }
      break;

    case Stage::kDone:
      break;
  }
}

}  // namespace repiggle2::bench
