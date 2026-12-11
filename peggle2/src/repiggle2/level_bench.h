// RePiGgle2: per-level benchmark. REPIGGLE2_BENCH=1 turns it on (with a
// replay that reaches a level, e.g. RP2_REPLAY). Once the replay has loaded a
// level, the benchmark stops the replay and, for each level entry the game
// knows (once per level file), has the gameplay screen set that entry up
// in place (background, music, level file),
// waits for it to load, then plays for REPIGGLE2_BENCH_SECONDS (default 15)
// with infinite balls, firing every few seconds. Log lines start
// "[RP2-BENCH]"; the renderer's own stats lines fall between them.
//
//   REPIGGLE2_BENCH_START   first level index (default 0)
//   REPIGGLE2_BENCH_COUNT   levels to run (default all)
//   REPIGGLE2_BENCH_FILTER  only level files containing this text, or a
//                           comma-separated list of exact names (a.lvl,b.lvl)
//   REPIGGLE2_BENCH_SWEEP   1: aim each shot at the next of a fixed list of
//                           angles (default: fire where the cannon points)
//   REPIGGLE2_BENCH_SHOTS   folder for one screenshot per level, taken when
//                           it is ready, a second before measuring starts
//                           (default bench-shots; empty: no screenshots)
#pragma once

#include <cstdint>

struct PPCContext;

namespace repiggle2::bench {

bool Enabled();
// Input thread, player 0, once per poll. now_ms: steady clock.
void Tick(uint64_t now_ms);
// Buttons to add this poll (XInput masks).
uint16_t PadButtons();
// While true, hold the cannon at this angle (radians, as the direct-aim
// lock takes it). REPIGGLE2_BENCH_SWEEP=1 aims each shot at the next of a
// fixed list of angles, so levels with nothing under the launcher still get
// hits.
bool AimAngle(float* radians);
// The replay should stop: the benchmark drives input from here on.
bool WantsReplayStopped();
// All levels done (or the run failed): exit with this code.
bool Finished(int* exit_code);

// From the hook on the game's level loader (sub_821CA298, this = GameRules):
// may swap the level entry at this+988 before the load. True when it did:
// the hook then stops and unloads the current level first.
bool OnLevelLoadBegin(uint32_t game_rules, uint8_t* base);
void OnLevelLoadEnd(uint32_t game_rules, uint8_t* base, uint32_t result);
// From the hook on the level's background/music setup (sub_821552C0,
// r4 = level entry): returns the entry to use (the benchmark's own, once
// per switch), and the end of that call.
uint32_t OnBackgroundBegin(uint32_t entry, uint8_t* base);
void OnBackgroundEnd();

// How to make a gameplay screen class load another level. Either a restart
// request (pending byte, request flags object with byte +17: restart, and
// the entry the restart loads), or, with state set, putting its state
// machine (a word at that offset) into load_state, which reloads
// GameRules+988 (the loader hook swaps it).
struct ScreenLayout {
  const char* name;
  uint32_t pending;
  uint32_t flags;
  uint32_t entry;
  uint32_t state;
  uint32_t load_state;
};
// From the hooks on the gameplay screens' updates (this = screen), before
// they run: may post a restart request with the next level.
void OnGameScreenUpdate(uint32_t screen, uint8_t* base, const ScreenLayout& layout);

}  // namespace repiggle2::bench
