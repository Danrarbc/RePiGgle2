# Batocera port files (Raspberry Pi 4, aarch64)

The non-binary parts of the RePiGgle2 Batocera package. To assemble a package,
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

No game files, game-derived data or binaries belong in this repository.

Defaults worth knowing:

- `defaults/repiggle2.env` sets `SDL_JOYSTICK_HIDAPI=0`. Bluetooth pads that
  pose as an Xbox 360 controller (8BitDo in X-input mode) were claimed by SDL's
  HIDAPI driver, which read no buttons from them; the kernel driver works.
- `defaults/peggle2_settings.ini` sets `hud=2` (0 full, 1 minimal, 2 hidden).
- The `.keys` file kills the process by exact name (`pkill -x peggle2`); the
  game runs as `./peggle2`, so a path pattern does not match it.
- Select on the controller opens and closes the F1 menu.
