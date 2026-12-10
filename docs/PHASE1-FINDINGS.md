# Phase 1 findings: what the game asks Direct3D for

Source: the shadow-hook build (`-DREPIGGLE2_SHADOW_HOOKS=ON`) on Linux x86-64. The first logged session is 150 s (8,899 frames) of Duel, Trials and several Masters, with intro videos. Earlier sessions that day were overwritten, a bug now fixed: logs are kept per run. The earlier scoping run (995 s; menus, levels, Extreme Fever) gives the same picture; see [SCOPING.md](SCOPING.md).

## The whole renderer, as the game uses it

**Draws.** Every draw goes through BeginVertices / EndVertices (`826221A0` / `82622190`) with vertices copied from guest memory. There are no vertex or index buffers to track.

| Pixel shader object | Vertex shader object | Primitive | Stride | Used by |
|---|---|---|---|---|
| `400AB530` (ucode 60 bytes) | `400AB060` | triangle list, occasionally a strip | 32 | Almost everything: sprites, text, the board |
| `400AB690` (ucode 36 bytes) | `400AB060` | triangle list | 32 | Untextured geometry (rare) |
| `40F2F1E0` (ucode 120 bytes) | `40F2F540` | triangle strip, 4 vertices | 20 | Video (YUV planes on stages 0–2) |

The first Phase 1 logs had the two columns swapped: `dev+13068` is the pixel shader and `dev+13072` the vertex shader, which the shader disassembly confirmed. Object addresses move a little between runs (`400AB510` / `400AB670` / `40F2F380` in a later one); the ucode sizes don't, so the native renderer tells the pixel shaders apart by size.

- **Vertex layout, stride 32:** float4 position, ubyte4 colour (dword 4), an unused dword, float2 UV. The first logged vertex is position (-0.5, -0.5, 0.5, 1), colour FFFFFFFF.
- **Vertex layout, stride 20 (video):** float3 position, float2 UV.
- **Transform:** c0–c3 hold a plain 1280×720 orthographic projection: x × 2/1280 − 1, y × −2/720 + 1. The position is otherwise passed straight through.
- **Pixel shaders:** three. The textured one samples stage 0 and multiplies by the vertex colour; untextured geometry uses a separate colour-only shader (36 bytes of ucode) rather than a white texture. The video one converts three single-channel planes from YUV to RGB.
- **Video draws** go through DrawPrimitiveUP (`82622660`), which calls BeginVertices but finishes inline instead of calling EndVertices. That's why BeginVertices counts exceed EndVertices by exactly the number of video draws.

**Blending.** Three blend states, read from the device's blend word (`dev+12280`):

| Word | Source | Destination | Meaning |
|---|---|---|---|
| `00010706` | SRCALPHA | INVSRCALPHA | Normal alpha blending (most draws) |
| `00010106` | SRCALPHA | ONE | Additive (glows, Fever effects) |
| `00010001` | ONE | ZERO | Opaque |

**Textures.** Every engine texture is bound on stage 0, by `824D11AC`.

| Format | Sizes seen | Tiled | Role |
|---|---|---|---|
| `k_DXT4_5` (20) | 4096², 2048×4096, 2048², 1024×2048, 1024², 256×512 | **No (linear)** | Sprite atlases |
| `k_8_8_8_8` (6) | 810×720 | Yes | The board render target, sampled after a resolve |
| `k_8` (2) | 1280×720, 640×360 | No | Video Y / U / V planes (stages 0, 1, 2) |

- **The atlases aren't tiled,** so uploading one is a straight copy, plus whatever byte order the endian field needs. No untiling code is needed for them.
- **Memory:** this session created 40 distinct texture objects, including 9 at 4096² and 6 at 2048×4096. That's about 216 MiB as DXT5/ETC2 if all were resident at once. Objects are created and released on level and screen changes, so the number actually resident at any moment is lower. The next build should log releases so it can be measured.

**Render targets and resolves.**

- **Viewports seen:** 1280×720 (the frame), 810×720 (the board), 140×128 (a small target, still to identify) and the default 65535×65535.
- **Resolves come from two places:**
  - `8247982C`: once per frame, the full frame, before present.
  - `824A5560`: a render-to-texture target (the board, the 140×128 one) copied into its texture.

  Decoded below. r6 is the destination texture.
- **Clear** (`8261EE00`): r6 = flags (`0x0F`, plus `0x31` once at boot), r7 = ARGB colour (black or transparent), f1 = Z (1.0). r8 looks like stale data rather than a parameter.
- **SetRenderTarget family** (`8261AE40` / `8261B4A8` / `8261B1D0`): decoded below.

**Render-state setters.** All of them write the device's register shadow and nothing else. Values seen after start-up:

| Function | Values | Role (inferred) |
|---|---|---|
| `826182F8` | 1, 6 | SRCBLEND |
| `82618388` | 0, 1, 7 | DESTBLEND |
| `82618868`, `826188A8` | 0, 1 | Probably alpha-blend / alpha-test enables |
| `82618140` | 0, 6 | Probably the cull mode or the comparison function |
| `826181D8` | 0, 1 | Probably the Z enable |
| `82618660` | 4, 7 | Probably the colour write mask or a comparison function |
| `826199E0`, `82619B88` | 0–25 | Called with every stage index at start-up, then from the video player; sampler state per stage |

Since BeginVertices flushes this state, a native renderer can read it all from the device at draw time. Only the values above need supporting.

## Render targets and resolves, decoded from the code

**The frame is drawn into a texture, then presented as a texture:**

1. The engine draws each frame into a render-to-texture target: the app object's `+3256`, a 1280×720 surface paired with a texture.
2. Render-to-texture targets the engine switches to and from, the 810×720 board and the 140×128 one, are resolved into their own textures when it switches away. The game's wrapper `824A5480(renderer, {colourSurface, depthSurface})` does this:
   - If the colour surface is unchanged, it does nothing.
   - Otherwise it flushes the pending sprite batch.
   - If the current target is a render-to-texture target (`renderer+124`, whose `+28 → +4 → [0]` is the D3D texture) that has been drawn to, it calls `Resolve(dev, 0, NULL, thatTexture, …)` and marks it resolved (`+196`).
   - Then `SetRenderTarget(dev, 0, colourSurface)` (`8261B4A8`, a tail branch to `8261AE40`) and `SetDepthStencilSurface(dev, depthSurface)` (`8261B1D0`).
3. At frame end (`824797BC`), if the frame target is current, it's resolved into the front-buffer texture. Then `8261FE48(dev)` and `8261FE50(dev, frontBufferTexture, 0)`, the swap main.cpp already hooks.

**Signatures:**

- `SetRenderTarget(dev, index, surface)` (`8261AE40`). It stores the surface at `dev+12816+4×index`, copies its RB_COLOR_INFO into the register shadow, and resets the viewport through `8261ADB0`.
- `SetDepthStencilSurface(dev, surface)` (`8261B1D0`).
- `Resolve(dev, flags, srcRect, destTexture, destPoint, destLevel, destSliceOrFace, clearColor, f1 = clearZ, stack: clearStencil, params)` (`82622140`). The game always passes flags 0, a NULL rectangle (the whole surface) and no clear, so it's a plain full copy of render target 0 into `destTexture`.
- **Surface object:** `+24` RB_SURFACE_INFO (pitch, MSAA), `+28` RB_COLOR_INFO (EDRAM base, colour format). The width and height are elsewhere in the header; the shadow hooks now dump the header once per surface to find them.

**For a native renderer:** each surface becomes an image, and each resolve records "this surface's contents belong to this texture". The board and the frame are then sampled straight from the images they were drawn into, with no copy. Present shows the front-buffer texture's image. Resolve only needs a real copy if the game ever resolves one surface into two different textures; the next log will show whether that happens.

## Surfaces and resolves, measured

From a 300 s session (17,839 frames: menus, a level, a video) with the decoded hooks.

**Surfaces.** All colour surfaces are 32-bit (format 0), with no MSAA. Each colour surface comes with a depth surface placed after it in EDRAM.

| Padded size | Pitch (`+24`) | Used as | Resolved into |
|---|---|---|---|
| 1280×736 | 1280 | The frame (one surface, `40E2CFA0`) | Two 1280×720 `k_8_8_8_8` front-buffer textures, alternately (double buffering) |
| 896×736 | 960 | The board (a new surface per level or screen) | An 810×720 `k_8_8_8_8` texture |
| 160×128 | 160 | Five created at start-up, with a 140×128 viewport | Never resolved in this session |

- **Size field:** `+36` holds the padded size: bits 3–15 are height − 1 (`0x16F8 >> 3` = 735), and bits 16–31 are the row size in bytes − 4. The real drawn size comes from the viewport and the destination texture (810×720, 1280×720).
- **Board textures share memory.** They're separate texture objects, but all point at the same guest memory (`F60D4000`).
- **Pairings aren't one-to-one.** The same surface was resolved into two different texture objects at different times, and two different surfaces were resolved into the same texture object. So a native renderer can't treat "surface X is texture Y" as fixed.

**What that means for Phase 2:**

- **Key images by texture memory address,** not by surface or texture object. Resolve is then "copy the current render target into the image for that address": a GPU-side copy of at most 810×720 plus 1280×720 per frame.
- **Frame resolve can be skipped.** Present can show the frame target directly instead of copying it into the front-buffer texture first. That saves one 3.7 MB copy per frame, which matters on the Pi.
- **The 160×128 targets** never reach the screen in the sessions logged so far. Handle them through the same general path, and look again if they ever appear.

## What's still open

1. Log texture releases, to measure how many atlases are resident at once. This can go into the Phase 2 bring-up build.
2. Confirm whether untextured draws use a white texture or a different shader path.
3. Check the atlas byte order (endian field 0) against a known texel.

## Consequence for Phase 2

The SDK has no "null" GPU backend. Replacing only the drawing would leave the Direct3D library writing PM4 commands to a ring that nothing consumes, and waiting on GPU fences. That's the 5-billion-call spin-wait `8261D378` in the scoping trace. There are two ways round it:

- **Take over the Direct3D entry points completely.** BeginVertices/EndVertices, Clear, Resolve, SetRenderTarget and Present would never call the original, so no PM4 is written. The fence waits (`82623150`, reached from present) would also be hooked to return at once. No GPU emulation at all, so this is the most memory and CPU saved. The risk is a missed entry point, which would hang.
- **Keep the Direct3D library intact, with a minimal command processor** that only consumes the ring: advance the read pointer, perform fence and memory writes, raise the swap interrupt, and ignore draws. Safer to bring up, but it keeps some per-command CPU cost.

Recommendation: start with the takeover, since the shadow logs show a small, closed set of entry points. Keep the minimal command processor as the fallback if a hang can't be traced.
