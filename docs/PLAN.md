# RePiGgle2 plan

Goal: Peggle 2 playable at 60 fps (or a steady 30) on a 2 GB Raspberry Pi 4, by replacing the SDK's Xenos GPU emulation with a native renderer.

Testing: everything is built and checked on Linux x86-64 first, then cross-compiled for ARM64 and tried on a Pi 4 running Batocera.

## Phase 0: repo setup (done)

- Import Peggle 2 Recomp with history, at the `linux-build-fixes` head.
- Upstream CI made manual-only.
- Scoping report: [SCOPING.md](SCOPING.md).

## Phase 1: shadow hooks (done)

Strong overrides of the Direct3D functions found by the runtime trace (see the function map in SCOPING.md). Each one decodes and logs its arguments, then calls the original recompiled function, so the game still renders through the SDK. This confirms what every function takes before anything depends on it.

- BeginVertices / EndVertices `826221A0` / `82622190`
- Render-state table entries (`82618388`, `826182F8`, others found through the table built by `82628C6C`)
- SetTexture `8261D0A0`, fetch-constant setup `826118F8` / `82616B00`
- Stream / shader binding `8261AD10`
- SetRenderTarget `8261B1D0` / `8261AE40` / `8261B4A8`
- Clear `8261EE00`
- Resolve `82622140` / `82620FE8`
- Present `8261F990` / `8261FE48` (`8261FE50` is already hooked)
- CreateDevice `8261DAB0`, resource create `8261CE48` / `8261CF68`, the `82457600` group, lock / unlock `8261C818` / `8261CE28`, `8261B5E8` / `82616898`
- Video draw `82622660`

Built behind a CMake option (`REPIGGLE2_SHADOW_HOOKS`), off by default. Code: `peggle2/src/repiggle2/shadow_hooks.cpp`.

Found so far, from reading the recompiled code:

- **Draws are DrawPrimitiveUP-style.** The engine's wrapper `824A3EB0(this, primType, primCount, vertices, stride, …)` calls BeginVertices(device, prim, vertexCount, stride), memcpys the vertices from guest memory into the returned pointer, then calls EndVertices. Engine primitive types are the PC D3D ones (4 list, 5 strip, 6 fan, 3 line strip), mapped to 360 values. So a native renderer gets plain vertex arrays, with no vertex buffers to track.
- **The device keeps a shadow of the GPU state,** and BeginVertices flushes the dirty parts to PM4. At draw time the state can be read straight from the device: fetch constants at `dev+1152`, VS constants at `dev+1920`, PS constants at `dev+6016`, blend control at `dev+12280`, the texture per stage at `dev+12920`, and the current pixel/vertex shader objects at `dev+13068` / `dev+13072`. That means far fewer setters need hooking.
- `8261AD10` is SetViewport, not a stream setter as the first trace guessed. `826182F8` / `82618388` set SRCBLEND / DESTBLEND.

**Status: done.** Results: [PHASE1-FINDINGS.md](PHASE1-FINDINGS.md). Three small items carry over into Phase 2.

Done when: a full session's log explains every per-frame call (vertex format, shader hashes, texture addresses and formats, render targets) with nothing unaccounted for.

## Phase 2: native backend on x86-64

Code: `peggle2/src/repiggle2/native/`, built with `-DREPIGGLE2_NATIVE=ON`.

- Vulkan 1.1-level backend plus dynamic rendering: no bindless, no descriptor indexing, 160 bytes of push constants, so it fits the Pi's V3DV limits from the start. BC3 textures are used on desktop only; Phase 3 replaces them with ETC2.
- 3 hand-written pixel shaders (textured, colour, video) and 2 vertex shaders, chosen by ucode size; vertices byteswapped from guest memory.
- Render targets keyed by guest surface, resolve destinations by texture address; Resolve is a GPU copy.

**2a, mirror mode (default).** The SDK GPU path still renders and presents the game. The native renderer draws the same frames offscreen in its own Vulkan device and writes some as PPM files, to compare against the game.

**2a status: done.** On an RX 6600 XT (RADV), the dumped frames match the game for the intro videos, menus, world map, a full level with Extreme Fever, the victory screen and a cutscene. DXT5 atlases are right with no byteswap. Video quads arrive in screen-space pixels (-0.5 .. 1279.5).

**2b, cut-over.** `REPIGGLE2_NATIVE_PRESENT=1`: the native renderer runs on the SDK's Vulkan device and draws each frame into the SDK presenter's guest output (`Presenter::RefreshGuestOutput`), so the SDK window, overlay and scaling options stay. Every VdSwap packet is marked "skip", the flag the SDK's adaptive frameskip already uses: the command processor keeps parsing the command stream (fences, interrupts and pacing unchanged) but skips draws, resolves and its own present. No fence faking needed.

The SDK's device doesn't enable BC textures, so DXT5 atlases are decoded to RGBA8 on the CPU in this mode (pixel-identical to BC3 in the smoke test). On the Pi this is replaced by ETC2 in Phase 3, which needs the SDK device to enable `textureCompressionETC2`, a one-line change in RePiGgle2's own SDK copy.

Done when: menus, a level, Fever and a video look right and run at 60 on x86-64.

**2b status: done.** On the RX 6600 XT: menus, a level, Extreme Fever and a character video look right with no flicker, at 60 fps (host frame time p50 16.6 ms). The SDK's counters read `GpuSwap=0 Draws=0 Res=0` for the whole run. Two fixes were needed along the way: the SDK UI library is built with `REX_HAS_FIDELITYFX_SDK=1`, which changes the presenter layout, so it must be defined before including those headers; and `VdSwap` calls `set_skip_gpu_draw(false)` every frame, which cleared the skip flag, so that vtable slot is redirected (`native_present.cpp`).

GPU load, same input replay (menus, a level with Beat Level Instantly, Fever, a video; 155 s, 1 s samples of the driver's busy %): native present mode averaged 9.9% (p90 17%, max 24%), the SDK path alone (`REPIGGLE2_NATIVE_OFF=1`) 17.8% (p90 28%, max 35%), about 45% less, and lower in every 20 s window. Both held 60 fps. Busy % is measured at whatever clock the GPU picked, so it is a rough guide, not a work count.

Carried into Phase 3:
- Hitches of 34 ms (up to ~130 ms guest time) when large DXT5 atlases (up to 4096x4096) first load: CPU decode plus a blocking upload. **In progress:** DXT5 is now decoded by a compute shader (`dxt5_decode.comp`, byte-identical to the CPU decoder on lavapipe), so the CPU only copies the compressed blocks, a quarter of the RGBA8 size. Each first upload logs its CPU time. Result on the same replay: a 4096x4096 atlas now costs 1-2 ms of CPU (was the whole 34 ms hitch), and frames over 33 ms fell from 90 to 30. Of the rest, one every 10 s was the debug frame dump (now off by default); the others come with the game's own loading and also appear on the SDK path.
- The empty texture slot (format 0) seen once per run; it falls back to white.
- The command processor still parses PM4; measure its cost on the Pi before deciding whether to replace it.

## Phase 3: textures and Pi packaging

- Untile Xenos textures; transcode DXT5 → ETC2 (EAC) once, cached on disk by texture hash, since the Pi has no BC support.
- Video `k_8` planes as per-frame uploads.
- Drop the 512 MiB GPU memory mirror.
- ARM64 cross-compile and a Batocera ports package. **Done** (clang-20 cross build, `RePiGgle2.sh` launcher, own `data/` folder). Present mode needed an ARM fix: AArch64 flags a virtual member-function pointer in the low bit of the adjustment, not the pointer.

First Pi 4 (2 GB) results, Batocera 44, same input replay as on x86 (156 s):
- Present mode engaged and DXT5 was decoded on the GPU (4 atlases, 139 MB of RGBA8; a 4096x4096 atlas took 90-180 ms on the Pi).
- 30 fps presented (p10 28, p90 32), and the game ran two 60 Hz steps per frame, so game time kept pace with real time (1.00x). The old port on the SDK renderer ran at 0.03x.
- V3D render queue averaged 62% busy (max 87%); compute (DXT5 decode) 0.4%. The SDK path alone kept it at 78-80% while running at 0.03x.
- Memory: peggle2 RSS up to 558 MB; MemAvailable fell to 87 MB, with about 220 MB of swap in use.
- **Open bug:** one of two runs hung during the level load, right after the large textures were uploaded. The main guest thread spun inside the sim step (`sub_8242F2C8`), polling one critical section (TryEnter/Leave) forever, with no I/O and the GPU command queue empty. Switching every thread from SCHED_FIFO to SCHED_OTHER did not free it, so it is not starvation. The rerun of the same replay passed, so the hang depends on timing. Not seen on x86. Next: find what the loop waits on (log the guest thread states and the kernel waits of the other threads when the watchdog fires).

## Phase 4: Pi tuning

- Measure frame time (CPU and V3D) and memory on the Pi. First numbers are under Phase 3.
- The level-load hang above.
- Memory headroom: **ETC2 done** (`fdc4ead`): DXT5 is transcoded with etcpak when first drawn. First Pi run: 15 atlases took 1.9 s to transcode in total (largest 4096x4096 170-280 ms each). The disk cache turned out slower than transcoding on the Pi (a 4096x4096 file read back in about 390 ms from the SD card, against about 220 ms to transcode), so it is off by default.
- That run also showed the replay uses 30 atlases (as the x86 log does), not 4: on the Pi the RGBA8 runs had quietly failed to allocate the other 26, which drew blank. Even as ETC2 the 30 come to about 270 MB, and the renderer never freed a texture. **Eviction added:** textures past a budget (1/16 of RAM) are freed least recently drawn first, as are textures unused for 1800 frames and any whose memory the game has loaded another texture into; a failed image allocation evicts and retries.
- Pi run with ETC2 and eviction (`d11ed55`): all 29 atlases the replay reached were drawn; texture memory held at the 115 MB budget (27 frees: 22 over budget, 3 reused memory, 2 idle); 23 fps median (p10 20); GPU render queue 55% busy; MemAvailable low point 74 MB, RSS up to 612 MB. 25 of the uploads were disk-cache reads, which stall the game thread.
- Three runs before that died about 30 s in (SIGSEGV twice, SIGBUS once), re-raised by the SDK's SEH emulation with no record; the run with crash reports added (`d11ed55`) did not crash. Crash reports now go to `data/peggle2_crash.log`, SIGBUS included.
- The replay drifts on the Pi: slower loads mean more controller polls on loading screens, so after Extreme Fever the inputs land early and the second level (with its video) isn't reached. Next: sync replays to screens rather than poll counts.
- Fix what the measurements show.

## Rules for this repo

- Commits that touch shared code should be easy to send upstream.
- Don't copy code from GPL projects (Unleashed Recompiled is GPL-3.0). XenosRecomp is MIT but isn't expected to be needed.
- Nothing is submitted to rexglue-sdk from here.

### Level-load hangs and random crashes on the Pi: STFS read race (found)

Hang dumps (thread stacks, loader state, timed snapshots, file-call trace)
showed the resource loader livelocked with an item stuck at "loading", and
crash reports showed freed request objects and garbage pointers near the
loader: memory corruption, Pi only, during loads. Cause: the SDK's
`StfsContainerFile::ReadSync` seeks the container's shared `FILE*` and then
`fread`s, so concurrent guest readers (the loader and an audio stream) can
read at each other's position and get the wrong file's bytes with a success
status. A test with two threads on one `FILE*` got the other region's bytes
in 2.5% of reads on x86; `pread` got none. The SDK build now reads with
`pread()` (README has the change). The slow SD card only widens the window.
