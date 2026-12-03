# Peggle 2 Recompilation

[![Listed on PlayPorted](https://playported.com/badge.svg)](https://playported.com/ports/2465-peggle-2/)

Static Xbox 360 recompilation of *Peggle 2* powered by [ReXGlue](https://github.com/rexglue/rexglue-sdk) with native **Windows (x64 D3D12)** and **iOS (ARM64 Metal)** builds. Built with gemini 4 neon assistance

> **No retail game files are included or distributed.** Both releases ship asset-free; you must supply your own legally dumped copy of *Peggle 2* (Xbox 360).

## Downloads

Download the latest rolling prerelease packages from the [Releases](../../releases) page (will switch to version based release soon after native renderer is added:

- **Windows (`latest-windows`)**: `Peggle2-Windows-x64.zip`
- **iOS (`latest-ios`)**: `Peggle2-iOS.ipa` (unsigned; sideload with AltStore / SideStore / Sideloadly preserving `extended-virtual-addressing` and `increased-memory-limit` entitlements)
- Linux, Android, and macOS are coming soon (though i dont have a mac so i cant promise great performance without help in issues)

## Supplying Your Game Files

Supported formats on both platforms:
- **Extracted game folder** containing `Default.xex` and `main.rsb`
- **Xbox 360 `.iso`** image (GDFX)
- **Single-file XBLA STFS container** (`LIVE` / `PIRS` / `CON `)

### Windows x64
1. Extract `Peggle2-Windows-x64.zip` anywhere.
2. Launch `peggle2.exe`:
   - **First-launch picker**: Click **Browse Folder...** or **Browse ISO / XEX / XBLA...** when prompted. Your selection is saved to `peggle2.toml` (`game_path`) for future launches.
   - **Auto-detect**: Place your game folder, `.iso`, or XBLA container inside a `./game/` folder next to `peggle2.exe`.
   - **CLI / Drag-and-drop**: Run `peggle2.exe --game "<path>"` or drag a folder, `.iso`, XBLA container, or `Default.xex` onto `peggle2.exe`.
   - Press **F1** in-game and click **Change Game Source** anytime to switch copies.

### iOS (ARM64)
1. Sideload `Peggle2-iOS.ipa` onto your iPhone/iPad (iOS 16+).
2. Provide game files using either option:
   - **Native in-app picker**: Tap **Select Game Folder** or **Select .ISO / .XEX File** on first launch (saved via security-scoped bookmark; iOS App Sandbox requires choosing the containing folder or a single `.iso`/STFS file rather than an isolated `Default.xex`).
   - **Files app**: Copy your extracted files, `.iso`, or XBLA container into `Files -> On My iPhone -> Peggle 2 -> game`.
   - Open the in-game **Menu** overlay and tap **Change Game Source** anytime to switch copies.
### ROADMAP (In Order):
1. Native Renderer
2. All Platforms
3. Simplified and Stylized Menus
4. Cheats (Infinite Balls, Infinite Power Up Ball, All Purple, Green, Orange, or Blue Pegs, Beat Level Instantly, and more [Please Reccomend More])
5. Mods (Mainly Texture Based, and Possibly Character Based Editing)
6. Custom Levels (with an external level creator)
7. Browser Support???
8. Android Tv Support???
### ALSO
Make sure to report all bugs that you find in issues. i have tested the game on my iPhone 16 Pro, my Powerspec g910, my asus rog strix g 16, my friends legion go original, and a school provided windows laptop with minimal specs. all perform well as of now, and small graphical glitches appear on the iOS version. also make sure to give recommendations. im also making a blitz the league II recomp, and am willing to do more recomps, just not more then two actively maintained at once. so once i flesh out both peggle 2 and blitzII, i will work on another game, which might be the ps3 game PAIN. Thank you for viewing!
