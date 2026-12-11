# RePiGgle2

A Raspberry Pi 4 focused build of the [Peggle 2 static recompilation](https://github.com/Goaisim/Peggle-2-Recomp) (Xbox 360 → native, built on [ReXGlue](https://github.com/rexglue/rexglue-sdk)). The "2" is for Peggle 2; the name leaves room for a Peggle 1 counterpart.

The upstream recomp already runs on a 2 GB Pi 4 under Batocera, but it is GPU-bound and unplayable: the SDK emulates the Xenos GPU, keeps a 512 MiB GPU-side mirror of guest memory (the Pi's V3DV driver has no sparse binding), and decompresses every DXT texture to RGBA8 (V3DV has no BC support). RePiGgle2 replaces that emulation with a **small native renderer** written for exactly what Peggle 2 draws: 8 trivial shaders, 3 texture formats and 2 render-to-texture copies.

> **No game files are included.** You need your own legally dumped copy of *Peggle 2* (Xbox 360, title `58411436`).

## Status

Early work. Nothing here is faster than upstream yet. See [docs/PLAN.md](docs/PLAN.md) for the phases and [docs/SCOPING.md](docs/SCOPING.md) for the measurements behind them.

| Target | State |
|---|---|
| Linux x86-64 (development and testing) | Runs at 60 fps with the SDK GPU path |
| Raspberry Pi 4 (Batocera, ARM64) | Runs with the SDK GPU path; too slow to play |

## Building

Same as upstream on Linux for now; see the Linux notes in [docs/UPSTREAM-README.md](docs/UPSTREAM-README.md) and `peggle2/CMakePresets.json`. The native renderer will be a build option (the SDK GPU path stays available as a fallback).

ETC2 textures in present mode need one line in the SDK, so that its Vulkan device enables the feature: in `src/ui/vulkan/vulkan_device.cpp`, after `XE_UI_VULKAN_FEATURE(sparseResidencyBuffer)`, add `enabled_features.textureCompressionETC2 = supported_features.textureCompressionETC2;`. Without it the renderer would use ETC2 on a device that hasn't enabled it.

Games packaged as an STFS/SVOD container (`LIVE`/`CON`, e.g. Games on Demand) also need a fix in the SDK's `src/filesystem/devices/stfs_container_file.cpp`: `StfsContainerFile::ReadSync` seeks the container's shared `FILE*` and then calls `fread`, so two guest threads reading at once (the resource loader and an audio stream, say) can each read from the other's position and get another file's bytes with a success status. On the Pi's SD card this happens often enough to corrupt loads: the level-load hangs and the random SIGSEGV/SIGBUS crashes. RePiGgle2's builds read with `pread()` at the record's offset instead (a mutex around seek + read on other systems).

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

RePiGgle2 started from Peggle 2 Recomp at its `linux-build-fixes` branch (Linux build fixes, mouse and keyboard input), with full history kept. Fixes that aren't Pi-specific are meant to go back upstream. Upstream's Windows and iOS CI workflows are kept but only run when started by hand, so this repo doesn't publish Peggle 2 Recomp releases.

## Credits and license

- [Peggle 2 Recomp](https://github.com/Goaisim/Peggle-2-Recomp) by Goaisim.
- [ReXGlue](https://github.com/rexglue/rexglue-sdk) by Tom Clay, and the [Xenia](https://xenia.jp) project by Ben Vanik and contributors.
- [etcpak](https://github.com/wolfpld/etcpak) by Bartosz Taudul (BSD-3-Clause), for the ETC2 encoder in `peggle2/src/repiggle2/third_party/etcpak`.
- Released under the [MIT License](LICENSE). Code from GPL projects (for example Unleashed Recompiled) must not be copied in.
