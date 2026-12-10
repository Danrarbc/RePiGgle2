# Native renderer: scoping report

**Question:** what would it take to replace the GPU emulator with a native renderer, Unleashed-style, so the game runs on a 2 GB Raspberry Pi 4?

**Short answer:** the renderer Peggle 2 needs is tiny. It uses 8 trivial shaders, 3 texture formats and 2 render-to-texture copies. A runtime call trace has since mapped the Direct3D functions it uses: about 10 per frame plus the render-state table. What's left is confirming each function's arguments, writing a small backend, and handling textures. The estimate is now **roughly 3–6 weeks for one experienced reverse engineer**, down from "several months", with the caveats at the end.

## What the game actually renders

Captured on CachyOS during one session of about 5 minutes: menus, several levels and Extreme Fever. The data came from the SDK's `dump_shaders`, `texture_upscale_mode = 2` and a temporary resolve log.

### Shaders: 4 vertex + 4 pixel, all trivial

| Shader | What it does |
|---|---|
| VS `847FA695` | float4 position × 4×4 matrix (c0–c3); passes through two colours (ubyte4) and one UV (float2). The main sprite shader. |
| VS `D5E12A97` | float3 position passed through, float2 UV. Screen-space quads. |
| VS `1E6883FC` | float3 position passed through, float4 colour. Untextured screen-space geometry. |
| VS `B6C9863F` | No vertex fetch; outputs constant position/colour. Probably a clear or dummy shader. |
| PS `E1C8EEFD` | One `tfetch2D` × vertex colour. Textured sprites. |
| PS `F6F47235` | Three single-channel `tfetch2D` + a 3×3 colour matrix. **YUV→RGB video playback.** |
| PS `20ECD7C5`, `A4A965C1` | Output an interpolated colour. Untextured. |

The disassembly shows no loops, no branches, no memory exports and no vertex texture fetch. No shader has more than 3 texture fetches or uses more than 5 constants. These are small enough to **write by hand in GLSL**, keyed by ucode hash. XenosRecomp isn't needed at all, which also sidesteps its bindless-texture dependency, a dependency the Pi can't meet.

### Textures: 25 distinct

| Xenos format | Count | Sizes | Role |
|---|---|---|---|
| `k_DXT4_5` (20) | 17 | 256×512 … **4096×4096** | Sprite atlases. About **127 MiB** in DXT5. |
| `k_8_8_8_8` (6) | 3 | 1280×720 ×2, 810×720 | Render-to-texture targets (see resolves). |
| `k_8` (2) | 6 | 1280×720 ×2, 640×360 ×4 | Video Y and U/V planes. |

### Render-to-texture: 2 shapes, about 2 per frame

| Source | Size | Destination |
|---|---|---|
| Colour RT, `k_8_8_8_8`, no MSAA | 1280×720 | `k_8_8_8_8` texture |
| Colour RT, `k_8_8_8_8`, no MSAA | 816×720 | `k_8_8_8_8` texture |

In total there were ~32,400 resolves, but only these 2 distinct shapes. There were no depth resolves and no MSAA. The 1280×720 copy is most likely the usual 360 "copy the frame out to memory before present"; the 816×720 one is likely the play board drawn to a texture and composited. Natively, both are plain render-to-texture passes with no EDRAM emulation.

## The Pi-specific problem: texture memory

The Pi 4's V3DV driver has no BC (DXT) texture support (`textureCompressionBC = false`). The SDK falls back to **decompressing DXT to RGBA8** (`vulkan/texture_cache.cpp`; its own TODO mentions "S3TC -> ETC2 / EAC").

- 127 MiB of DXT5 becomes about **508 MiB of RGBA8** if all of it is resident at once. The Batocera port's `peggle2.toml` caps the texture cache (`texture_cache_memory_limit_soft = 96`, `_hard = 192`), so on the Pi it doesn't all fit. The cache evicts atlases and decompresses them again when they come back, which costs GPU and CPU time instead of memory. I haven't measured how often that happens.
- ETC2 RGBA (EAC) and ASTC 4×4 are also 1 byte per pixel, and the Pi supports both. Transcoding DXT5→ETC2 keeps the atlases at about 127 MiB. Encoding ETC2 well is slow, so it has to happen offline or once, with the results cached on disk by texture hash. It can't happen at load time on the Pi.
- The largest atlases are 4096×4096, exactly the Pi's `maxImageDimension2D`. They fit, with no headroom.

**This applies to either route.** DXT→ETC2 with a disk cache, added to the existing GPU emulator, would let all the atlases fit in about 127 MiB, under the current 192 MiB cap. That would stop the evict-and-decompress churn without a renderer rewrite.

## Pi memory budget, before and after (estimates)

| | Current Pi build | Native renderer |
|---|---|---|
| Guest memory | 512 MiB | 512 MiB (game code needs it) |
| GPU mirror of guest memory | 512 MiB (no sparse binding) | **0** |
| Sprite atlases | up to 192 MiB (capped; RGBA8, with eviction churn) | **~127 MiB ETC2, all resident** |
| EDRAM emulation, resolve buffers, emulator caches | tens of MiB | a few MiB |
| **Total of the above** | **~1.2 GiB** | **~0.65 GiB** |

## The Direct3D side (static analysis of the generated code)

- **The Direct3D library** is at about `0x82610000–0x82640000`. All 20 callers of `Vd*` kernel functions are there, including the already-hooked swap wrapper `0x8261FE50`.
- **141 functions** in that range are called from outside it. About 40 calls come from game code (`0x8245–0x824D`). Most of the rest come from another library at `0x8264–0x8272`. Given the YUV shader, that's plausibly Microsoft's XMV video player, which renders through Direct3D. It needs confirming.
- **The game has a thin Direct3D wrapper** at `0x824A3000–0x824A6000`: dozens of one-to-one forwarding functions such as `824A4500→82616BE0`. This is the engine-level hook point. With only 4 pipeline types in use, hooking there may need fewer functions than hooking Direct3D itself.
- **Precedent:** Unleashed Recompiled hooks 42 Direct3D functions plus the device's render-state function table. Peggle 2 uses far less of the API, so expect fewer.

## Function map (runtime trace)

**How it was measured:** a local build overrode every recompiled function in `0x82610000–0x8263FFFF` (Direct3D) and `0x824A3000–0x824A6FFF` (the game's wrapper) with a counting wrapper that records the return address. This catches calls made through function pointers too. Two sessions on CachyOS: 190 s (about 11,300 frames, ended by the "Beat Level Instantly" cheat crash, see below), then 995 s (about 59,500 frames, several Masters, quit from the menu). The second, longer session added only 2 functions, both called during shutdown. Names are inferred from behaviour, packet types and call counts, not symbols.

**Per frame:**

| Function | Calls in 995 s | Inferred role | Called from |
|---|---|---|---|
| `826221A0` / `82622190` | 2.05M | **BeginVertices / EndVertices.** The engine writes vertices directly into the command buffer between them; every sprite batch draw goes through this pair. | wrapper `824A3EB0` (`824A3F74`/`824A3F88`) |
| `82618388`, `826182F8` (+ others via the table) | 720k, 96k | **Render-state functions,** called indirectly through the device's function table from `824CFC84`. All ~100 are called once by `82628C6C` at device creation to set defaults. | `824CFC84` |
| `8261D0A0` | 1.6M | SetTexture (refcounted, takes a critical section) | `824D11AC` |
| `826118F8` → `82616B00` | ~1.6M | Texture-fetch-constant setup that goes with SetTexture | `824D1148` |
| `8261AD10` | 453k | SetViewport (converts the D3DVIEWPORT9 ints to floats) | `824A5DFC`, `824A5DA4`, `824CFF88`, internal |
| `8261B1D0`, `8261AE40`, `8261B4A8` | 174k | SetRenderTarget for the board texture | wrapper `824A5480` |
| `8261EE00` | 113k | Clear | `824A5DC8`, `824A4088` |
| `82622140` → `82620FE8` | 108k | **Resolve:** 59,470 full-frame + 48,303 board copies, matching the 2 resolve shapes logged | `8247982C`, `824A5560` |
| `8261F990`, `8261FE48` → `8261FE50` (already hooked) | 59,470 each | Present | `82479834` |
| `8261D378` | 5.0 **billion** | A spin-wait inside `82623150` for the GPU to catch up. It disappears with a native renderer. | `826231E8` |

**Video player (`0x8248xxxx`):** 6 SetTexture calls per video frame (Y/U/V planes), its own draw through `82622660` → `826221A0`, and texture lock/unlock for frame uploads (`8261CE28`, 34 calls from `8248DB7C`). Matches the YUV shader and the `k_8` planes.

**Rare:**
- `8261DAB0`: CreateDevice, called once.
- `8261CE48` / `8261CF68`: resource creation (7–15 calls).
- `82457600` group (`82611B70`, `82611940`, `82611B10`, `82611B58`, `82617860`, `82619370`, `826181D8`): about 4,000 calls spread across the session. Probably resources created and released on screen and level transitions, so the native side needs cheap create and destroy.
- Texture lock/unlock (`8261C818`/`8261CE28`, `8261B5E8`/`82616898`): about 1,600 calls, for dynamic textures.
- `8261D230`, `826175B8`: shutdown only.
- The `0x8263xxxx` functions called from the `0x8265–0x8272` library run once at boot (about 430–436 ms), so that library isn't part of rendering.

**Crash during the first session:** a segfault in game code `sub_8245E890` (a texture-lock path, reached through a virtual call), following a null pointer at `this+40`. It happened after using the F1 "Beat Level Instantly" cheat. That cheat marks pegs as hit and forces the level-end functions without the game's normal hit processing. The second session didn't use the cheat and ran 16.5 minutes without a crash. That points at the cheat (labelled Beta upstream, platform-independent code) rather than at Linux, but it isn't confirmed on Windows.

## Work breakdown

| Piece | Effort | Notes |
|---|---|---|
| Confirm arguments and semantics of the ~10 per-frame functions, the render-state table entries in use, and resource creation | **1–2 weeks** | The functions are already located (see the function map). Unleashed's published hook list is a reference for what each 360 Direct3D call takes; don't copy its code (GPL-3.0). |
| Vulkan (or GLES 3.1) backend for 4 pipelines, 2 render targets, present | 1–2 weeks | Small, fixed state set; no bindless needed. |
| 8 hand-written shaders + vertex formats (endian swap, 3 layouts) | Days | |
| Textures: untile + DXT5→ETC2 transcode with a disk cache; video planes as per-frame `k_8` uploads | 1–2 weeks | Could land in the SDK path first, since it also helps the current build. |
| Long tail: modes and screens not covered by the capture (Duel, Trials, cutscenes, map) | Unknown | Each new shader or format is cheap given how simple these are. |

## Caveats

- Coverage is one ~5-minute session. Other modes may use more shaders. Given this engine, extra ones would probably be similar.
- One texture record predates this session; it belongs to the same game, so it's kept.
- The Pi memory numbers are calculated, not measured. Per-process RSS and GPU memory on the Pi would confirm them.
- Whether the CPU-side and V3D-side frame times on the Pi fit in 16.7 ms with a native renderer is still unmeasured.
- **Licensing:**
  - XenosRecomp is MIT, but probably isn't needed.
  - Unleashed Recompiled is GPL-3.0 and bans AI-generated contributions. Its contributing guide also tells AI agents to discourage users from analyzing it with AI. Only its list of hook names was looked at here. Don't copy its code into this MIT project.

## Raw data

Kept locally, not in this repo: `shaders/` (ucode + disassembly), `textures_dump/`, `peggle2_010.log` (`[ResolveScope]` lines).
