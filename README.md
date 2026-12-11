# RePiGgle2

A Raspberry Pi 4 focused build of the [Peggle 2 static recompilation](https://github.com/Goaisim/Peggle-2-Recomp) (Xbox 360 → native, built on [ReXGlue](https://github.com/rexglue/rexglue-sdk)). The "2" is for Peggle 2; the name leaves room for a Peggle 1 counterpart.

The upstream recomp already runs on a 2 GB Pi 4 under Batocera, but it is GPU-bound and unplayable: the SDK emulates the Xenos GPU, keeps a 512 MiB GPU-side mirror of guest memory (the Pi's V3DV driver has no sparse binding), and decompresses every DXT texture to RGBA8 (V3DV has no BC support). RePiGgle2 replaces that emulation with a **small native renderer** written for exactly what Peggle 2 draws: 8 trivial shaders, 3 texture formats and 2 render-to-texture copies.

> **No game files are included.** You need your own legally dumped copy of *Peggle 2* (Xbox 360, title `58411436`).

## Status

**Playable on a 2 GB Raspberry Pi 4 under Batocera**, with the native renderer drawing every frame.

| Target | State |
|---|---|
| Raspberry Pi 4, 2 GB (Batocera, ARM64) | Playable. A benchmark of all 96 levels averaged 36 fps; level loads take 1.1–1.8 s; about 500 MB of RAM stays free, no swap. Controller, Duel with two controllers, and the F1 menu on the controller all work. |
| Linux x86-64 (development and testing) | Runs at 60 fps; not packaged |

Known limits: some heavy levels drop below 40 fps, and occasional single-frame hitches of 100–250 ms remain (on the presentation side, not the game thread). See [docs/PLAN.md](docs/PLAN.md) and [docs/SCOPING.md](docs/SCOPING.md) for the background.

## Installing on Batocera (Raspberry Pi 4)

1. Download `RePiGgle2-Batocera-Pi4-aarch64-<version>.zip` from [Releases](https://github.com/Danrarbc/RePiGgle2/releases), or build it (below).
2. Copy `RePiGgle2.sh`, `RePiGgle2.sh.keys` and the `RePiGgle2/` folder to `/userdata/roms/ports/`.
3. Put your own Xbox 360 *Peggle 2* (title `58411436`) in `/userdata/roms/ports/RePiGgle2/game/`: an extracted folder with `default.xex`, a `.iso`, or the XBLA STFS file.
4. Update the games list in EmulationStation and start **RePiGgle2** from Ports.

Settings, saves and logs go to `RePiGgle2/data/`, created on first run from `RePiGgle2/defaults/`. Updating means replacing everything except `data/` and `game/`. More detail is in [port/batocera-pi4/RePiGgle2/README-Batocera.txt](port/batocera-pi4/RePiGgle2/README-Batocera.txt), which ships in the zip.

### Controls

| Input | Action |
|---|---|
| Controller | Plays as on the Xbox 360 |
| Select (press and release) | Opens and closes the settings menu: D-pad moves, A or Left/Right changes, B goes back. Select held with another button does nothing, so Batocera hotkey chords don't open it |
| Hotkey + Start | Quits to EmulationStation |
| Second controller | Joins Duel as Player 2 (controllers 2–4 are named Player 2–4) |
| F1 (keyboard) | Settings menu |

Bluetooth controllers that pose as an Xbox 360 pad (8BitDo in X-input mode) need `SDL_JOYSTICK_HIDAPI=0`, which the default `repiggle2.env` sets: SDL's own HID driver claims them but reads no buttons.

## Building

The Batocera package is cross-built on an x86-64 **Ubuntu 24.04** host:

```sh
tools/build-batocera-pi4.sh            # work files go to ./build-pi4
```

It fetches the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) at the pinned commit `f5337cdc`, applies [sdk-patches/rexglue-sdk-f5337cdc.patch](sdk-patches/rexglue-sdk-f5337cdc.patch), builds and installs the SDK, builds the game with the native renderer (`-DREPIGGLE2_NATIVE=ON`), and zips the package into the work folder. The toolchain file is [port/batocera-pi4/aarch64-pi4.cmake](port/batocera-pi4/aarch64-pi4.cmake); the packages it needs are listed in [port/batocera-pi4/README.md](port/batocera-pi4/README.md).

The SDK patch carries every SDK change the Pi build depends on, including:

- reading STFS/SVOD containers with `pread()`, so two guest threads reading at once no longer get each other's bytes (this caused the level-load hangs and random crashes on the Pi's SD card);
- enabling the Vulkan device's ETC2 feature, which the native renderer's textures use;
- a placeholder for the SDK's 512 MiB GPU-side shared memory buffer, which the native renderer doesn't need;
- creating XMA audio codec contexts on first use, plus threading, presenter and app fixes.

For Linux x86-64, build as upstream does (see the Linux notes in [docs/UPSTREAM-README.md](docs/UPSTREAM-README.md) and `peggle2/CMakePresets.json`), with the patched SDK and `-DREPIGGLE2_NATIVE=ON`.

## Save data

RePiGgle2 keeps its saves, achievements and shader cache in `~/.local/share/repiggle2` (or `$XDG_DATA_HOME/repiggle2`), separate from the main recomp's `peggle2` folder, so the two don't overwrite each other's progress. To carry progress over, copy the contents of `~/.local/share/peggle2` into `~/.local/share/repiggle2` while neither game is running. `--user_data_root=<path>` points it somewhere else, which is handy for input-replay tests that need a fixed starting save.

## Input recording for repeatable tests

`--record_input=<file>` records controller input per input poll; `--replay_input=<file>` plays it back (F6/F7 toggle these in game). RePiGgle2 also records the F1 cheat menu's actions (such as Beat Level Instantly) as `# cheat <tick> <item> <dir>` lines, so a replay repeats them. Replays are open-loop: start them from the same save and settings as the recording, or later inputs land on the wrong screen.

A slower machine (the Pi) spends more input polls on loading screens than the recording did, so later inputs arrive early. A `# hold <tick> <polls>` line, added by hand, makes every event from that tick on come that many polls later, with the controller left as it was (normally released); put holds just before inputs that follow a load or a long animation. Extra waiting on a screen that is waiting for input is harmless, so the same file still replays on a fast machine. Each hold is logged as it is reached.

## Options

Set as environment variables when starting the game:

| Variable | Effect |
|---|---|
| `REPIGGLE2_KEYBOARD_AS_PAD2=1` | The keyboard becomes controller 2 (player 2 is named "Player 2"), so Duel works with one physical controller. Keys: WASD/arrows move and aim, Space/Enter = A, Backspace/Tab = B, E/Q = X, F = Y, Esc = Start, Shift = left trigger. The mouse stays on controller 1. |
| `REPIGGLE2_INPUT_TRACE=1` | Prints `[RP2-INPUT]` lines about controller polling, player profiles and sign-in checks. |
| `REPIGGLE2_NATIVE_PRESENT=1` | Native-renderer builds only: the window shows the native renderer's frames, and the SDK skips its own GPU work (forces the SDK's adaptive frameskip setting on). The graphics API must be Vulkan. |
| `REPIGGLE2_NATIVE_OFF=1` | Native-renderer builds only: don't start the native renderer at all, so only the SDK draws (for comparing the two). Without this or `REPIGGLE2_NATIVE_PRESENT=1`, the native renderer runs in mirror mode alongside the SDK on its own GPU device. |
| `REPIGGLE2_NATIVE_DUMP_EVERY=N` | Native-renderer builds only: write the native renderer's frame as `repiggle2_native-fNNNNNN.ppm` every N frames (default 0 = off; at most 40 files per run). Each dump stalls the frame it is taken on, so leave it off when measuring. |
| `REPIGGLE2_NATIVE_CPU_DXT=1` | Native-renderer builds only: decode DXT5 textures on the CPU instead of with the GPU compute shader (the default whenever DXT5 has to become RGBA8, as in present mode). For comparison and debugging. |
| `REPIGGLE2_NATIVE_ETC2=0` | Native-renderer builds only: don't transcode DXT5 textures to ETC2. ETC2 is the default where the GPU samples ETC2 but not BC3 (the Pi's V3D): a quarter of the memory of RGBA8. Each texture is transcoded when first drawn (a 4096x4096 atlas takes about 0.2 s on a Pi 4). |
| `REPIGGLE2_NATIVE_TEXCACHE=on` or `<folder>` | Native-renderer builds only: keep transcoded ETC2 textures on disk and read them back instead of transcoding again. Off by default, because on the Pi's SD card reading a texture back takes about twice as long as transcoding it. `on` uses `$RECOMPLAUNCHER_DATA/cache/etc2` (on the Pi, `RePiGgle2/data/cache/etc2`), else `~/.cache/repiggle2/etc2`. Safe to delete. |
| `REPIGGLE2_NATIVE_TEX_BUDGET_MB=N` | Native-renderer builds only: texture memory to keep (default 1/8 of RAM: about 230 MB on a 2 GB Pi). Past it, textures not drawn recently are freed; while textures fill more than 3/4 of it, ones unused for 1800 frames are freed too, oldest first; an old texture is always freed when the game loads another into its memory. Freed textures are uploaded again if drawn again (from the ETC2 cache where that's in use). |
| `REPIGGLE2_NATIVE_HALF_BG=0` | Native-renderer builds only: draw render targets from 640 up to 1279 pixels wide (the level backgrounds, 896x736) at full resolution. By default they're drawn at half width and height, which saves about 7 ms of GPU time per frame on a Pi 4 at the cost of a softer background; the pegs, ball and interface stay at full resolution. A target of that size that turns out to hold the visible frame goes back to full resolution. |
| `REPIGGLE2_NATIVE_HALF_BG_TEXTURES=0` | Native-renderer builds only: with half-resolution backgrounds, keep sampling their textures at full size. By default large ETC2 textures drawn into a half-resolution target are transcoded at half size (a 4096x4096 atlas: 4 MB instead of 16 MB). |
| `REPIGGLE2_NATIVE_MAIN_SCALE=1.25` | Native-renderer builds only: draw the frame at this multiple of the game's 1280x720 (1.0 to 2.0; default 1.0). 1.25 draws it at 1600x900, for cleaner edges on pegs and the ball when scaled to a 1080p screen; the main pass's GPU time grows with the pixel count (about 1.56x at 1.25). |
| `REPIGGLE2_NATIVE_PRESENT_FILTER=1` | Native-renderer builds only: scale the frame to the window with a Catmull-Rom (bicubic) filter instead of bilinear. Sharper, but on a Pi 4 it costs about 6 ms more per frame at 1080p. |
| `REPIGGLE2_NATIVE_HALF_PIXEL=0` | Native-renderer builds only: turn off the half-pixel shift. |
| `REPIGGLE2_NATIVE_NO_BC=1` | Native-renderer builds only: decode DXT5 textures on the CPU even where the GPU could use them directly (present mode always decodes). |
| `REPIGGLE2_NATIVE_DXT_SWAP=1` or `2` | Native-renderer builds only: byteswap DXT5 texture data in 16-bit or 32-bit units, in case colours come out scrambled. |
| `REPIGGLE2_SHADOW_DETAIL_EVERY=N` | Shadow-hook builds only: log every Direct3D call for one frame every N frames (default 1800, 0 = off). |

## Relationship to upstream

RePiGgle2 started from Peggle 2 Recomp at its `linux-build-fixes` branch (Linux build fixes, mouse and keyboard input), with full history kept. Fixes that aren't Pi-specific are meant to go back upstream. Upstream's Windows and iOS CI workflows are kept but only run when started by hand; this repo's releases are the Batocera Pi 4 packages.

## Credits and license

- [Peggle 2 Recomp](https://github.com/Goaisim/Peggle-2-Recomp) by Goaisim.
- [ReXGlue](https://github.com/rexglue/rexglue-sdk) by Tom Clay, and the [Xenia](https://xenia.jp) project by Ben Vanik and contributors.
- [etcpak](https://github.com/wolfpld/etcpak) by Bartosz Taudul (BSD-3-Clause), for the ETC2 encoder in `peggle2/src/repiggle2/third_party/etcpak`.
- The ReXGlue SDK changes in `sdk-patches/` are under the SDK's BSD-3-Clause license.
- Released under the [MIT License](LICENSE). Code from GPL projects (for example Unleashed Recompiled) must not be copied in.
