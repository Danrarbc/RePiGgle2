RePiGgle2 - Peggle 2 with a native Vulkan renderer, Batocera build for Raspberry Pi 4 (aarch64)
==============================================================================================
Unofficial build of RePiGgle2 (https://github.com/Danrarbc/RePiGgle2), a fork of
https://github.com/Goaisim/Peggle-2-Recomp. No game data included.

RePiGgle2 draws the game with its own small Vulkan renderer instead of the SDK's
emulated Xbox 360 GPU, which is what made the plain Pi port GPU-bound.

INSTALL
 1. Copy RePiGgle2.sh, RePiGgle2.sh.keys and the RePiGgle2/ folder to /userdata/roms/ports/
    (it can sit next to an existing Peggle2 port; nothing is shared).
 2. Put YOUR Xbox 360 Peggle 2 (58411436) in /userdata/roms/ports/RePiGgle2/game/
    - extracted folder with Default.xex (any subfolder), or a .iso, or an XBLA STFS file
 3. Update the games list in EmulationStation and launch "RePiGgle2" from Ports.
 Quit: Hotkey + Start.  In-game settings: F1, or press and release Select on the
 controller (D-pad moves, A changes, B goes back; Select again closes it).
 Select is held back from the game; Select with any other button does nothing.

FILES (in RePiGgle2/data/, created on first run)
 repiggle2_stdout.log   <- send this after a run: frame timing (CADENCE lines),
                           texture uploads and memory, renderer messages
 repiggle2.env          renderer choice and test options (see below)
 peggle2.toml           SDK config        peggle2_settings.ini   F1 menu settings
 Your saves are in data/ too (folders B13EBABEBABEBABE, 58411436, achievements).

RENDERER OPTIONS (data/repiggle2.env)
 REPIGGLE2_NATIVE_PRESENT=1                 native renderer (default)
 REPIGGLE2_NATIVE_PRESENT=0 + NATIVE_OFF=1  SDK renderer only, as in the plain port
 REPIGGLE2_NATIVE_ETC2=0                    don't convert textures to ETC2 (uses 4x the memory)
 REPIGGLE2_NATIVE_CPU_DXT=1                 with ETC2 off: decode textures on the CPU (comparison)
 REPIGGLE2_NATIVE_TEX_BUDGET_MB=N           texture memory to keep (default 1/8 of RAM, ~230 MB)

TEXTURE CACHE
 Textures are converted to ETC2 (which the Pi's GPU reads directly) when they are
 first drawn: about 0.2 s for the largest. REPIGGLE2_NATIVE_TEXCACHE=on keeps them in
 data/cache/etc2/ instead, but reading them back from an SD card is slower than
 converting again, so it is off. data/cache/etc2/ from earlier builds can be deleted.

REPLAY TEST (repeatable runs)
 Set RP2_REPLAY="<file>.rec" in data/repiggle2.env to replay a recorded input
 file from data/ instead of playing; before each replay the launcher copies
 data/replay-save/* over the live save, so every run starts the same. Set
 RP2_REPLAY="" to play normally. See the project README for recording.

UPSCALING: bilinear (present_effect in peggle2.toml). For no scaling at all, set
Batocera's video output to 1280x720.

REQUIRES libstdc++.so.6 (GCC 13+) and libgcc_s.so.1 from the system (Batocera 44
has both), and Mesa V3DV Vulkan 1.3.
