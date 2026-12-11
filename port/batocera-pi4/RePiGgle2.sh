#!/bin/bash
# RePiGgle2 - Peggle 2 (ReXGlue static recomp) with a native Vulkan renderer,
# Batocera port launcher for Raspberry Pi 4 (aarch64).
# Put your own legally dumped Xbox 360 Peggle 2 (58411436) in ./RePiGgle2/game/
HERE="$(dirname "$(readlink -f "$0")")"
GAMEDIR="$HERE/RePiGgle2"
cd "$GAMEDIR" || exit 1

if ! pidof peggle2 >/dev/null 2>&1; then
  rm -f /dev/shm/xenia_memory_* 2>/dev/null
fi

# Saves, logs and settings stay in RePiGgle2/data, separate from any other
# Peggle 2 port.
export RECOMPLAUNCHER_DATA="$GAMEDIR/data"
mkdir -p "$RECOMPLAUNCHER_DATA"
for f in peggle2.toml peggle2_settings.ini repiggle2.env; do
  [ -f "$RECOMPLAUNCHER_DATA/$f" ] || cp "$GAMEDIR/defaults/$f" "$RECOMPLAUNCHER_DATA/$f"
done

# Renderer choice and test options (edit data/repiggle2.env).
REPIGGLE2_NATIVE_PRESENT=1
RP2_REPLAY=""
. "$RECOMPLAUNCHER_DATA/repiggle2.env"
export REPIGGLE2_NATIVE_PRESENT REPIGGLE2_NATIVE_OFF REPIGGLE2_NATIVE_CPU_DXT REPIGGLE2_NATIVE_DUMP_EVERY

export LD_LIBRARY_PATH="$GAMEDIR:$GAMEDIR/lib:$LD_LIBRARY_PATH"
export SDL_VIDEO_DRIVER="${SDL_VIDEO_DRIVER:-wayland,x11}"

XEX="$(find "$GAMEDIR/game" -type f -iname 'default.xex' -print -quit)"
if [ -n "$XEX" ]; then
  GAME="$(dirname "$XEX")"
else
  GAME="$(find "$GAMEDIR/game" -type f -iname '*.iso' -print -quit)"
  [ -z "$GAME" ] && GAME="$(find "$GAMEDIR/game" -type f ! -iname '*.txt' -printf '%s\t%p\n' | sort -nr | head -n1 | cut -f2-)"
fi
echo "Using game source: $GAME" > "$RECOMPLAUNCHER_DATA/launch_info.txt"
if [ -z "$GAME" ]; then
  echo "No game files found in $GAMEDIR/game" > "$RECOMPLAUNCHER_DATA/launch_error.txt"
  exit 1
fi

EXTRA=()
if [ -n "$RP2_REPLAY" ]; then
  # Replay test: start from the save in data/replay-save/ every time.
  if [ -d "$RECOMPLAUNCHER_DATA/replay-save" ]; then
    for d in "$RECOMPLAUNCHER_DATA/replay-save"/*; do
      rm -rf "$RECOMPLAUNCHER_DATA/$(basename "$d")"
      cp -a "$d" "$RECOMPLAUNCHER_DATA/"
    done
  fi
  EXTRA+=("--replay_input=$RECOMPLAUNCHER_DATA/$RP2_REPLAY")
fi

chmod +x ./peggle2
./peggle2 --gpu_backend=vulkan "${EXTRA[@]}" "$GAME" > "$RECOMPLAUNCHER_DATA/repiggle2_stdout.log" 2>&1
