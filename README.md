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

## Relationship to upstream

RePiGgle2 started from Peggle 2 Recomp at its `linux-build-fixes` branch (Linux build fixes, mouse and keyboard input), with full history kept. Fixes that aren't Pi-specific are meant to go back upstream. Upstream's Windows and iOS CI workflows are kept but only run when started by hand, so this repo doesn't publish Peggle 2 Recomp releases.

## Credits and license

- [Peggle 2 Recomp](https://github.com/Goaisim/Peggle-2-Recomp) by Goaisim.
- [ReXGlue](https://github.com/rexglue/rexglue-sdk) by Tom Clay, and the [Xenia](https://xenia.jp) project by Ben Vanik and contributors.
- Released under the [MIT License](LICENSE). Code from GPL projects (for example Unleashed Recompiled) must not be copied in.
