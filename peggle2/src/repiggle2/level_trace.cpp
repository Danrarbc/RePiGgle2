// RePiGgle2: log the game's level-loading calls, to find a function that
// loads a level on request (for a per-level benchmark).
//
// REPIGGLE2_LEVEL_TRACE=1 turns it on. Each hook logs its arguments (r3-r6)
// and the link register, then calls the original. Candidates were found from
// the strings they use: sub_821AFF98 builds "levels/" + a level entry's
// filename and loads it; its callers decide which entry. Reverse engineering
// only: not used by the game otherwise.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "generated/default/peggle2_init.h"
#include "level_bench.h"

DECLARE_REX_FUNC(sub_821AFF98);  // load level file of a level entry
DECLARE_REX_FUNC(sub_821CA298);  // caller of sub_821AFF98
DECLARE_REX_FUNC(sub_8224A550);  // caller of sub_821AFF98
DECLARE_REX_FUNC(sub_8219F5A0);  // caller of sub_821CA298
DECLARE_REX_FUNC(sub_821A12E8);  // caller of sub_821CA298
DECLARE_REX_FUNC(sub_82249828);  // caller of sub_8224A550
DECLARE_REX_FUNC(sub_821AC918);  // LevelMgr::Load (level list JSON)
DECLARE_REX_FUNC(sub_821C61F8);  // "Beat level %d": next-level search
DECLARE_REX_FUNC(sub_822996E0);  // gameplay screen update (handles restart/quit requests)
DECLARE_REX_FUNC(sub_8228F120);  // the other gameplay screen class's update
DECLARE_REX_FUNC(sub_821552C0);  // scenery: set up the background and music of a level entry
DECLARE_REX_FUNC(sub_821CA730);  // GameRules: stop the level (clears +981)
DECLARE_REX_FUNC(sub_821CA238);  // GameRules: unload the level (if stopped; clears +980)

namespace {

bool Enabled() {
  static const bool on = [] {
    const char* e = std::getenv("REPIGGLE2_LEVEL_TRACE");
    return e && e[0] == '1';
  }();
  return on;
}

uint32_t Load32(uint8_t* base, uint32_t addr) {
  uint32_t v;
  std::memcpy(&v, base + addr, 4);
  return __builtin_bswap32(v);
}

bool GuestPtr(uint32_t a) { return a >= 0x30000000u && a < 0xA0000000u; }

// An MSVC std::string at addr: 16-byte buffer (or pointer when capacity is 16
// or more), size at +16, capacity at +20.
void ReadString(uint8_t* base, uint32_t addr, char* out, size_t n) {
  out[0] = 0;
  if (!GuestPtr(addr)) return;
  const uint32_t size = Load32(base, addr + 16), cap = Load32(base, addr + 20);
  if (size > 200 || cap < size || cap > 4096) return;
  uint32_t p = cap >= 16 ? Load32(base, addr) : addr;
  if (!GuestPtr(p)) return;
  const size_t len = size < n - 1 ? size : n - 1;
  std::memcpy(out, base + p, len);
  out[len] = 0;
}

// A NUL-terminated string if the value points at printable text.
void ReadCString(uint8_t* base, uint32_t addr, char* out, size_t n) {
  out[0] = 0;
  if (!GuestPtr(addr)) return;
  size_t i = 0;
  for (; i < n - 1; ++i) {
    const char c = char(base[addr + i]);
    if (!c) break;
    if (c < 32 || c > 126) { out[0] = 0; return; }
    out[i] = c;
  }
  out[i] = 0;
  if (i < 3) out[0] = 0;
}

std::atomic<int> g_depth{0};

void LogCall(const char* name, PPCContext& ctx, uint8_t* base, const char* extra = "") {
  const uint32_t r[4] = {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32};
  char strs[4][48];
  for (int i = 0; i < 4; ++i) {
    ReadCString(base, r[i], strs[i], sizeof strs[i]);
    if (!strs[i][0]) ReadString(base, r[i], strs[i], sizeof strs[i]);
  }
  std::fprintf(stderr,
               "[RP2-LEVEL] %*s%s r3=%08X r4=%08X r5=%08X r6=%08X lr=%08X%s%s%s%s%s%s%s%s %s\n",
               g_depth.load() * 2, "", name, r[0], r[1], r[2], r[3], uint32_t(ctx.lr),
               strs[0][0] ? " r3s=" : "", strs[0], strs[1][0] ? " r4s=" : "", strs[1],
               strs[2][0] ? " r5s=" : "", strs[2], strs[3][0] ? " r6s=" : "", strs[3], extra);
}

// Logs a call and its return value, nested by depth.
#define TRACE_HOOK(fn, label, extra_code)                       \
  extern "C" REX_FUNC(fn) {                                     \
    REX_FUNC_PROLOGUE();                                        \
    if (!Enabled()) {                                           \
      __imp__##fn(ctx, base);                                   \
      return;                                                   \
    }                                                           \
    char extra[96] = "";                                        \
    extra_code;                                                 \
    LogCall(label, ctx, base, extra);                           \
    g_depth.fetch_add(1);                                       \
    __imp__##fn(ctx, base);                                     \
    g_depth.fetch_sub(1);                                       \
    std::fprintf(stderr, "[RP2-LEVEL] %*s%s -> %08X\n", g_depth.load() * 2, "", label, \
                 ctx.r3.u32);                                   \
  }

}  // namespace

TRACE_HOOK(sub_821AFF98, "LoadLevelFile(sub_821AFF98)", {
  char file[64];
  ReadString(base, ctx.r3.u32 + 40, file, sizeof file);
  std::snprintf(extra, sizeof extra, "file=%s", file);
})
// GameRules::LoadLevel (this = GameRules; loads the entry at +988). The
// benchmark may swap the entry in first.
// Request byte S+504, flags object S+1028; restarts with sub_82298CF8(S),
// which loads the entry at S+476.
extern "C" REX_FUNC(sub_822996E0) {
  REX_FUNC_PROLOGUE();
  static const repiggle2::bench::ScreenLayout kLayout{"822996E0", 504, 1028, 476, 0, 0};
  repiggle2::bench::OnGameScreenUpdate(ctx.r3.u32, base, kLayout);
  __imp__sub_822996E0(ctx, base);
}

// Request byte S+60, flags object S+56; its restart (flag +17) only resets
// the board. Its state machine (S+36) sets a level up in state 1
// (sub_8228FA80: picks the entry, background and music through
// sub_821552C0) and loads it in state 2 (S+68's method 20, sub_8219F5A0,
// GameRules+988), so the benchmark sets state 1.
extern "C" REX_FUNC(sub_8228F120) {
  REX_FUNC_PROLOGUE();
  static const repiggle2::bench::ScreenLayout kLayout{"8228F120", 60, 56, 0, 36, 1};
  repiggle2::bench::OnGameScreenUpdate(ctx.r3.u32, base, kLayout);
  __imp__sub_8228F120(ctx, base);
}

extern "C" REX_FUNC(sub_821552C0) {
  REX_FUNC_PROLOGUE();
  ctx.r4.u32 = repiggle2::bench::OnBackgroundBegin(ctx.r4.u32, base);
  __imp__sub_821552C0(ctx, base);
  repiggle2::bench::OnBackgroundEnd();
}

extern "C" REX_FUNC(sub_821CA298) {
  REX_FUNC_PROLOGUE();
  const uint32_t game_rules = ctx.r3.u32;
  if (repiggle2::bench::OnLevelLoadBegin(game_rules, base)) {
    // A swapped-in level: LoadLevel does nothing while a level is loaded
    // (+980) or running (+981), so stop and unload the current one first,
    // as the game does, keeping this call's arguments.
    const PPCContext saved = ctx;
    ctx.r3.u32 = game_rules;
    sub_821CA730(ctx, base);
    ctx.r3.u32 = game_rules;
    sub_821CA238(ctx, base);
    std::fprintf(stderr, "[RP2-BENCH] stopped and unloaded the current level (+980 %u, +981 %u)\n",
                 base[game_rules + 980], base[game_rules + 981]);
    ctx = saved;
  }
  if (Enabled()) LogCall("GameRules::LoadLevel(sub_821CA298)", ctx, base);
  g_depth.fetch_add(1);
  __imp__sub_821CA298(ctx, base);
  g_depth.fetch_sub(1);
  if (Enabled()) std::fprintf(stderr, "[RP2-LEVEL] GameRules::LoadLevel -> %08X\n", ctx.r3.u32);
  repiggle2::bench::OnLevelLoadEnd(game_rules, base, ctx.r3.u32);
}
TRACE_HOOK(sub_8224A550, "sub_8224A550", {})
TRACE_HOOK(sub_8219F5A0, "sub_8219F5A0", {})
TRACE_HOOK(sub_821A12E8, "sub_821A12E8", {})
TRACE_HOOK(sub_82249828, "sub_82249828", {})
TRACE_HOOK(sub_821AC918, "LevelMgr::Load(sub_821AC918)", {})
TRACE_HOOK(sub_821C61F8, "NextLevelSearch(sub_821C61F8)", {})
