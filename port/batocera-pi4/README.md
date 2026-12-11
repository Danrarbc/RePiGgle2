# Batocera port files (Raspberry Pi 4, aarch64)

The non-binary parts of the RePiGgle2 Batocera package.
`tools/build-batocera-pi4.sh` builds the binaries and assembles the zip; by hand,
copy this folder's contents into `/userdata/roms/ports/` and add the build
outputs next to the launcher:

```
ports/
  RePiGgle2.sh            launcher (this folder)
  RePiGgle2.sh.keys       Batocera hotkeys: Hotkey + Start quits
  RePiGgle2/
    peggle2               built binary (aarch64, stripped)
    librexruntime.so      SDK libraries from the same build
    librexgpu-xenos.so
    VERSION.txt           build SHA line (optional)
    README-Batocera.txt   user instructions
    defaults/             copied to RePiGgle2/data/ on first run only
    game/                 your own game files
```

No game files or game-derived data belong in this repository; binaries go in
releases, not commits.

## Build host

Ubuntu 24.04 x86-64 with arm64 multiarch enabled (`dpkg --add-architecture arm64`
and an `ubuntu-ports` source for arm64), then:

```sh
sudo apt install clang-20 lld-20 llvm-20 cmake ninja-build git zip pkgconf \
  glslang-tools python3 \
  libc6-dev:arm64 libstdc++-14-dev:arm64 linux-libc-dev:arm64 \
  libvulkan-dev libvulkan1:arm64 libwayland-dev:arm64 libxkbcommon-dev:arm64 \
  libdecor-0-dev:arm64 libegl-dev:arm64 libgl-dev:arm64 libgbm-dev:arm64 \
  libdrm-dev:arm64 libx11-dev:arm64 libxext-dev:arm64 libxcursor-dev:arm64 \
  libxi-dev:arm64 libxrandr-dev:arm64 libxss-dev:arm64 libxfixes-dev:arm64 \
  libxrender-dev:arm64 libasound2-dev:arm64 libpulse-dev:arm64 \
  libpipewire-0.3-dev:arm64 libdbus-1-dev:arm64 libudev-dev:arm64 \
  uuid-dev:arm64 zlib1g-dev:arm64
```

`aarch64-pi4.cmake` is the toolchain file (clang 20 targeting
`aarch64-linux-gnu`, tuned for the Cortex-A72). The package needs Batocera's
`libstdc++.so.6` (GCC 13+) and Mesa V3DV Vulkan 1.3 on the Pi.

Defaults worth knowing:

- `defaults/repiggle2.env` sets `SDL_JOYSTICK_HIDAPI=0`. Bluetooth pads that
  pose as an Xbox 360 controller (8BitDo in X-input mode) were claimed by SDL's
  HIDAPI driver, which read no buttons from them; the kernel driver works.
- `defaults/peggle2_settings.ini` sets `hud=2` (0 full, 1 minimal, 2 hidden).
- The `.keys` file kills the process by exact name (`pkill -x peggle2`); the
  game runs as `./peggle2`, so a path pattern does not match it.
- Select on the controller opens and closes the F1 menu.
