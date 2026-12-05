#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace peggle2::cheats {

enum PegColorMode : int {
  kPegColorOff = 0,
  kPegColorPurple = 1,
  kPegColorGreen = 2,
  kPegColorOrange = 3,
  kPegColorBlue = 4,
  kPegColorCount = 5,
};

// All cheats strictly default to OFF on boot and are never persisted to INI/TOML.
extern std::atomic<bool> g_cheat_infinite_balls;
extern std::atomic<bool> g_cheat_all_powerups;
extern std::atomic<int> g_cheat_peg_color;
extern std::atomic<bool> g_cheats_suppressed;

bool AnyCheatActive();
void ResetAllCheats();
void RequestBeatLevelInstantly();
const char* PegColorModeName(int mode);

// Transient UI status message ("Enter a level first", "Level Cleared!", etc.).
void SetStatusMessage(const char* msg, int duration_ms = 2600);
bool GetStatusMessage(char* out_buf, size_t out_buf_size);

// Extra safe board tick callback invoked from main.cpp's sub_8223BD10 hook.
void NotifyBoardTick(uint32_t board_obj);

struct LiveCheatSnapshot {
  bool valid = false;
  bool in_gameplay = false;
  uint32_t game_rules = 0;
  uint32_t board = 0;
  int32_t game_state = -1;
  int32_t balls_remaining = -1;
  int32_t orange_pegs_remaining = -1;
  int32_t total_pegs = 0;
  int32_t unhit_pegs = 0;
  int32_t unhit_orange_pegs = 0;
  int32_t unhit_purple_pegs = 0;
  int32_t unhit_green_pegs = 0;
  int32_t unhit_blue_pegs = 0;
  bool has_master_power = false;
  uint8_t master_power_enabled = 0;
  int32_t master_power_state = -1;
  int32_t master_power_turns = -1;
  uint32_t master_power_vtable = 0;
};

LiveCheatSnapshot CaptureLiveSnapshot();

// Automated live verification (--test_cheats CLI flag).
void ArmAutomatedTestSuite();
bool IsAutomatedTestArmed();
bool ConsumeTestSuitePadOverride(uint16_t* out_buttons);
void TickAutomatedTestSuite(uint64_t now_ms);

}  // namespace peggle2::cheats
