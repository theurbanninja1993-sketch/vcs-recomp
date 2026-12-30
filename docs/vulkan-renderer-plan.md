# Renderer APIs: OpenGL, Vulkan, DirectX

Owner's goal (2026-12-05): let the player choose the graphics API -
OpenGL, Vulkan, and DirectX on Windows - for performance on more machines
and because more options are better. Vulkan first, DirectX after.

Expectations: on Linux with a good driver, OpenGL is already fast enough
(the game holds 60 fps on the owner's desktop), so Vulkan there is choice
and future-proofing. The likely gains are on Windows with AMD / Intel
drivers and on low-end hardware, where OpenGL drivers are weakest. Every
new backend is measured against OpenGL before it is called faster.

## Where a renderer plugs in

The GS frontend (`src/lib/gs/gs_frontend.cpp`) decodes the game's graphics
commands and hands drawing to a `GSRasterBackend`
(`include/runtime/gs/gs_backend.h`): batches of primitives, CLUT loads,
image transfers, VRAM reads and writes, flushes, and `Present`, which
returns a `PresentationFrame` for the host window. Backends today:

| Backend | File | Notes |
| --- | --- | --- |
| CPU | `gs_cpu_backend.cpp` (+ threaded banding) | bit-exact reference, slow, no upscale or texture replacement |
| OpenGL | `gs/gpu/gs_gpu_renderer.cpp` (~8.5k lines) | GL 4.5+, own render thread, shares the window's GL context |

Vulkan and DirectX are new backends in the same slot. They reuse the
frontend, the PS2 local-memory model and the GS rules the OpenGL renderer
already implements (blend `(A-B)*C>>7`, swizzled formats, DATE, FBMSK,
texture replacement, upscaling).

**The interface leaks OpenGL** in frame interpolation: `SynthesizeFrame`
and `LatestSynthesis` return GL texture names that the host draws. Before a
second GPU API can plug in, that becomes an API-neutral handle (or the
host-side interpolation moves behind the backend). `LatestSynthesisPixels`
already exists as the fallback route.

## Step 1 - renderer setting (done, 2026-12-05)

F2 > Display > Renderer, settings key `renderer` (`opengl` | `cpu`),
applied at the next start (the backend is made once). The choice is read
straight from the settings file (`ps2HostSettingsRendererChoice`) because
the GS backend is created before the settings are loaded.
`PS2X_GS_GPU=0/1` still overrides for test runs. Each new backend adds one
value (`vulkan`, `d3d11`) and one combo entry; an entry is only offered
where the backend exists (DirectX only on Windows), and an unavailable
choice falls back to OpenGL with a log line, as the OpenGL backend already
falls back to the CPU.

## Step 2 - Vulkan renders the game, the OpenGL window shows it

**Progress:** 2.1 scaffolding done 2026-12-05 - `gsvk::Context`
(`include/runtime/gs/vk/vk_context.h`, `src/lib/gs/vk/vk_context.cpp`):
volk-loaded instance (validation with `PS2X_VK_VALIDATION=1`), device choice
(discrete > integrated > CPU, `PS2X_VK_DEVICE=<n>` overrides; needs 1.2 +
timeline semaphores + synchronization2), one graphics+compute queue,
command pool, timeline-semaphore one-shot submits, memory-type lookup, and
`gsvk::selfTest()` (off-screen clear + readback, pixel check) run by
`PS2X_VK_PROBE=1`. Build: CMake option `PS2X_VULKAN` (ON), Vulkan-Headers
and volk 1.4.304 fetched pinned; defines `PS2X_HAS_VULKAN`. Next: 2.2 the
GLSL uber shader to SPIR-V at build time.

2.2 shaders done 2026-12-05 - `tools/gen_vk_shaders.py` reads the GL
renderer's shader strings from `gs_gpu_renderer.cpp`, assembles the same 13
programs as `Renderer::initGpuObjects` (22 stages) and compiles them with
`glslangValidator -V -R` (relaxed Vulkan rules), validated by `spirv-val`,
into the committed `src/lib/gs/vk/vk_shaders.inc` (`--check` fails when it
is stale; regenerate after any GL shader change). The GL source is not
changed. Vulkan binding layout (set 0): uniform blocks 0-7 (`DrawParams` 0,
the gathered loose uniforms `LooseUniforms` 7), storage buffers 8 + GL
binding (VRAM 8, swizzle 9, CLUT 10), textures 16 + GL unit; binding-less GL
samplers get unit 0. The self-test creates a module for every stage
(22/22 on RADV, no validation messages). Notes for the next steps:
`loadDepth` and `resolve` use doubles (`shaderFloat64`, enabled when the
device has it; devices without need a float path), and the draw program's
dual-source blending (`index = 1` output) needs the `dualSrcBlend` feature.
Next: 2.3 VRAM, swizzle and CLUT buffers plus the compute programs
(hostToLocal, localToLocal, clutLoad), checked against the CPU backend.

The host window, F2 menu, wheels, retry screen and host-side interpolation
are raylib / rlgl / OpenGL. Step 2 keeps all of that and replaces only the
GS rendering:

1. **Scaffolding:** Vulkan instance and device without a surface
   (off-screen), one queue, command buffers per frame, a staging ring for
   uploads, timeline semaphores. Loader via volk (no link-time Vulkan
   dependency, so a missing driver falls back cleanly).
2. **Shaders:** the GL renderer's GLSL uber shader is compiled to SPIR-V at
   build time (glslang). One source of truth; GLSL-only constructs get
   `#ifdef VULKAN` paths.
3. **Local memory and targets:** the same model as the GL renderer - PS2
   VRAM as a storage buffer / images, render targets per frame buffer,
   upscaled by the internal scale.
4. **Present, first version:** read the DISPLAY back into the existing
   `PresentationFrame` (the path the GL backend uses at native scale).
   Works everywhere, costs a copy.
5. **Present, final version:** share the image with the GL window without a
   copy - `VK_KHR_external_memory` + `GL_EXT_memory_object` (fd on Linux,
   Win32 handle on Windows) with shared semaphores. Fallback: step 4.
6. **Interpolation:** after the interface change above.

Verification at each stage: `PS2X_GS_CAPTURE` records a game's GS stream
and `tools/gs_replay` replays it; Vulkan frames are compared with OpenGL's
(and the CPU's for exactness) before any game run. Then bounded boot runs
in both games, then performance against OpenGL on the owner's desktop and
the Windows laptop.

Old estimate (VCS handoff item 7): 3-6 weeks of focused work for this
step; the GL renderer has grown since, so expect the upper end.

## Step 3 - DirectX (Windows)

D3D11 first (widest support, simplest; also good under Wine via DXVK),
D3D12 only if measurements call for it. Same structure as step 2: the
SPIR-V is translated to HLSL with SPIRV-Cross, present by DXGI shared
handle into GL (`WGL_NV_DX_interop2`) or by readback. Build-gated to
Windows.

## Step 4 (optional) - a Vulkan / DirectX window

Only if steps 2-3 show the GL window itself costs time: moving the window,
ImGui (F2), the wheels, the retry screen and interpolation to the chosen
API. raylib is GL-only, so this means its own window layer. Not planned
until measured.

## Coordination

Shared runtime code for both games: claim files in
`docs/lcs-windows-perf-handoff.md` before editing; OpenCode (project
lead) runs the tests. Generated code and game data are untouched by this
work.

### Progress: 2.3 (2026-12-05)

- `gsswizzle::buildSwizzleTables()` moved to `gs_swizzle_tables.{h,cpp}` (shared by GL and Vulkan). `GSMem::EnsureLookupTables()` makes sure GSMem's tables exist before it reads them (the CPU backend used a private `call_once` for this).
- `gen_vk_shaders.py` also writes `kLooseUniforms[]`: each loose uniform's offset in the binding-7 block, taken from glslang's reflection.
- `gsvk::GsMemory` (`vk_memory.{h,cpp}`) holds the 4 MB VRAM, the swizzle tables, a 64-slot CLUT pool, staging and uniforms as buffers. It runs `hostToLocal`, `localToLocal` and `clutLoad` as compute pipelines.
- `memoryTest` (runs with `PS2X_VK_PROBE=1`) does the same work on Vulkan and on `GSCpuBackend`, then compares the bytes:
  - 13 uploads, one per pixel format, each split into two parts;
  - 5 copies: plain, mirrored, format and overlapping;
  - 5 CLUT loads: CT32/CT16/CT16S, CSM1/CSM2, 4- and 8-bit.
- Result on the RX 9070 XT (RADV), with validation on: `[vk] memory: 23 transfers and CLUT loads match the CPU renderer`. The OpenGL renderer's run was unaffected.

### Progress: 2.4 (2026-12-05)

- `gsvk::GsDraw` (`vk_draw.{h,cpp}`) adds the draw path on Vulkan:
  - render targets: RGBA8 colour and D32F depth images at the internal scale, kept in `GENERAL` layout;
  - `loadColor` / `loadDepth`, which copy local memory into a target;
  - the `resolve` compute pass, which writes a target back to local memory;
  - the draw program, using the GL vertex layout, dual-source blending (`ONE`, `SRC1_COLOR`; add, subtract or reverse subtract) and depth NEVER / ALWAYS / GEQUAL / GREATER;
  - one pipeline per fixed-function state, rendered with dynamic rendering.
- A draw that reads its own target (DATE, or blending with the destination alpha) samples a copy taken just before the draw. GL instead samples the target after a texture barrier; both read the same values.
- `describeDraw` and `appendPrimitive` mirror the GL renderer's `applyDrawState` and `appendPrimitiveTo`, minus the target bookkeeping. Keep them in step until the backend shares one copy.
- The device now also needs `dynamicRendering`, `dualSrcBlend` and `fragmentStoresAndAtomics`.
- Generator fix: glslang's `--shift-texture-binding` does not move combined samplers that already have an explicit binding. `to_vulkan` now renumbers them to 16 + the GL unit (the draw program's `u_target` 17, `u_rtTex` 19, `u_replTex` 20; resolve's `u_source` 16).
- `drawTest` (runs with `PS2X_VK_PROBE=1`) draws 15 GS states with Vulkan, with the headless OpenGL renderer (`GSGpuBackend`) and with the CPU renderer, all from the same memory, then compares the frame, the Z buffer and the rest of memory. The states:
  - flat and Gouraud triangles, sprites;
  - alpha blending, subtract with FIX, blending with the destination alpha;
  - a T8 texture through the CLUT, a perspective bilinear CT32 texture;
  - depth test and write, interpolated Z;
  - alpha test, fog, frame mask, DATE, XY offset and FBA.
- Result on the RX 9070 XT (RADV), with validation on: **15/15 identical to OpenGL** (every byte of memory). 4/15 are also identical to the CPU renderer. The rest differ from the CPU in the same places for both GPU renderers, so they come from the GL renderer's existing design, not from the port:
  - off by 1–2 in places, from float interpolation of colour, Z and fog;
  - pixels that flip at the alpha-test edge;
  - destination-alpha blending when Ad > 128 (the shader takes |1 - Ad/128| and clamps the destination factor at 1);
  - a few texel edges on a scaled sprite.
- Next, 2.5: the Vulkan backend proper (`GSRasterBackend`):
  - target tracking as in the GL renderer: dirty and stale rows, aliasing, render-target textures;
  - batching work into a per-frame command buffer instead of a wait per pass;
  - readback presentation (plan item 4);
  - `renderer=vulkan` in the settings;
  - then GS-capture replays and game runs compared with OpenGL.

### Progress: 2.5 (2026-12-05) — `renderer=vulkan`, experimental

- What is in:
  - `gsvk::GsGpu` (`vk_gs.{h,cpp}`) records every pass into one command buffer, with a barrier between passes. It submits once per frame, or earlier when a ring fills. This replaces `vk_memory`/`vk_draw`, and their self-tests moved to `vk_tests.cpp`.
  - `vk_backend.cpp` ports the GL renderer's core: state batching, the target rows logic (dirty/stale rows and aliasing, unchanged), CLUT slots, transfers and the motion-blur skip.
  - Presentation reads local memory back and composes the picture on the CPU (the GL renderer's reference path). Internal scale is 1, and texture packs are not supported.
  - Settings: `renderer=vulkan`, F2 shows "Vulkan (experimental)", and `PS2X_GS_RENDERER=opengl|vulkan|cpu` overrides for tests. If Vulkan cannot start, the game logs it and uses OpenGL.
- Evidence (RX 9070 XT, RADV, LCS scratch build):
  - LCS boot plus save load: gameplay frames match OpenGL (runs `lcs-save-mouse/g2vulkan`, `g3vulkan`, `g4v1`, `g4v2`).
  - VCS GS-capture replays (`gs_replay`, `PS2X_GS_RENDERER`):
    - capture 1282: the final VRAM hash is identical to OpenGL.
    - captures 1102 and 1869: the hashes differ. Where frames differ noticeably, the Vulkan frame matches the CPU renderer and the OpenGL dump shows an earlier camera position, for example 1869 frame 8: 164 pixels off the CPU renderer vs 244k for OpenGL.
- Open issues:
  - **Performance:** in gameplay, GPU work plus readback takes 15–20 ms per frame (around 2000 passes per frame, each followed by a full barrier), against about 1 ms in the intro. Next steps: drop barriers between independent draws to the same target, merge passes, and present without the readback (item 4b).
  - **One garbage frame:** in one of four gameplay runs, `g2vulkan` frame 2400 showed a garbled full-screen picture with a correct HUD. It did not reproduce in three denser runs. Suspect a stale-row or ordering case around the area-name banner; not yet found.

### Progress: 2.5 follow-up (2026-12-05) — speed, and the scrambled frame

**Speed.** LCS gameplay right after a save load, measured as the wait at presentation (`PS2X_VK_STATS`): **about 16 ms down to about 4 ms per frame** (under 1 ms when the CPU is busier, for example with validation on). Changes, each measured on its own:
- **Narrower barriers:** only the stages and accesses the passes use, with no `ALL_COMMANDS` or `MEMORY_*`. The readback copy gets its own host barrier. 16 → 11.5 ms.
- **Upload packets collected:** packets of one host→local transfer collect in the backend and go to the GPU as one pass. In LCS each transfer is already a single packet, so this changed nothing here.
- **Dependency tracking (`GsGpu::beginPass`):** each pass names what it reads and writes:
  - local memory as exact 256-byte blocks, from `GSMem::PixelByteAddress`, falling back to page rows for large rectangles;
  - CLUT slots;
  - target images.

  A barrier goes in only on a real conflict. Consecutive draws to the same targets share one render pass, so primitive order keeps blending and depth in sequence. Barriers per frame roughly halved (1,060k passes per 300 frames: 865k → 470k barriers), but the time only went from 11.2 to 10.3 ms.
- **Asynchronous submission:** every 256 passes the command buffer is submitted without waiting, so the GPU works while the game records the rest of the frame. The rings are linear per frame and reset only at the waiting flush. This was the big one: 10.3 → about 4 ms.
- The uniform ring went from 4 to 16 MB.
- **Checks:**
  - Self-tests are unchanged.
  - Validation is clean in gameplay.
  - The final VRAM hashes of the three VCS GS-capture replays are identical to the full-barrier build, so the tracker misses no dependency there.
  - Game frame rate (`PS2X_PERF_LOG`): 60 game fps on both renderers. Vulkan still repeats a frame on two vsyncs more often than OpenGL (66–79 vs 8–17 per window).
  - Next for speed: present on the GPU instead of reading back 4 MB and composing on the CPU (item 4b).

**The scrambled frame (`g2vulkan` frame 2400): not reproduced, cause not found.**
- What it showed: a 4-bit HUD/font texture magnified with bilinear filtering over the whole scene, under the game's brown colour grade, with a correct HUD on top. It looks like the game's full-screen colour-correction pass (which reads the frame back as an indexed texture) sampled memory that did not yet hold the frame.
- Ruled out:
  - **Stream-dependent bug:** a 600-frame LCS capture of the same scene (`PS2X_GS_CAPTURE`, presented frames 1500–2100, through the banner) replays with Vulkan without it.
  - **Row-tracking errors:** a new debug check, `PS2X_VK_CHECK=<every N presents>`, resolves every clean, non-stale colour target into memory and reports any byte that changes. It found 0 differences in 4,856 target checks over the LCS capture and the three VCS captures, and none in a gameplay run.
  - **GPU ordering:** the replay hashes are unchanged, and the bad frame was produced by the earlier full-barrier build anyway.
  - **Batching:** `GSDrawState` compares member-wise.
- Reproduction attempts:
  - 3 dense runs on the old build;
  - 4 parallel runs on the new build, screenshots every 10 vsyncs;
  - 8 runs with an artificial 11–20 ms presentation delay, 4 of them alongside an OpenGL run.

  None showed it.
- The failing run differed: one 300-frame window had twice the usual draws, transfers and CLUT loads (203k draws vs about 86k), next to the bad screenshot. It also ran alongside an OpenGL run on the same GPU.
- If it shows up again: run with `PS2X_VK_CHECK=1` and `PS2X_GS_CAPTURE` around it, and keep both logs.

### Progress: internal resolution on Vulkan (2026-12-05)

The user played LCS on Vulkan: everything renders correctly, close to a locked 60 fps. Added in this step:
- **Internal resolution** (F2 > Display > Internal resolution, the same setting as OpenGL, including Auto): render targets are `scale` times their GS size. Loads and resolves pass `u_scale`; draws scale the render area, scissor, viewport and feedback copy, and vertices use the GL half-pixel rule (`0.5/scale`).
- **Changing the scale while the game runs** works between frames, as in OpenGL: every target is resolved to local memory, the targets are dropped (`GsGpu::resetTargets`, which frees their descriptor sets), and they are rebuilt at the new size as the game draws.
- **GPU presentation** (plan item 4b, readback form): the display is composed on the GPU from the targets with the GL renderer's compose program, under the same conditions as `upscalePresentation` (each enabled circuit reads a drawn target, no preferred-source substitution, no field bob). It is scaled down to the window with a linear blit and only that picture is read back. Otherwise (movies, some cutscenes) the old CPU composition from local memory runs.
- At presentation the wait is under 1 ms per frame at 1×, 2× and 3×; there is no per-frame 4 MB readback or CPU compose any more.
- Vulkan reports its device in `g_gsGpuInfo` ("Vulkan on ..."), so Auto's mobile-GPU cap applies.
- **Still OpenGL-only:** texture packs, frame interpolation, the modern blur and the tree-transparency fix (greyed out in F2 under Vulkan).
- **Evidence:**
  - Self-tests pass with validation clean.
  - LCS save-load runs at 1×, 2× and 3×: validation clean, and 3× matches OpenGL 3× by eye.
  - Switching 1× → 3× → 2× → 4× mid-game: clean, all frames correct.
  - VCS capture 1869 at 2× against OpenGL 2×: frames match within about 0.4% of pixels, apart from the frames where OpenGL's dump is a moment behind.
  - Replay frame numbering differs between backends: the CPU and GL backends hand pictures over asynchronously, so compare against neighbouring frames.

### Fix: internal resolution had no visible effect in LCS (2026-12-06)

- **User report:** the resolution setting did nothing on Vulkan; 4× and native screenshots showed the same stair-stepped edges.
- **Cause:** LCS draws the scene into one buffer, then copies it to the display buffer with a full-screen textured pass (its colour filter). Vulkan read every texture from 1× local memory, so that pass reduced the scaled scene back to native resolution. Textures looked smoothed, but geometry edges stepped in `scale`-pixel blocks.
- **Fix:** ported the GL renderer's `textureSourceTarget`.
  - A 16- or 32-bit texture at a colour target's address, width and format is sampled from that target (binding 19, `u_rtScale = params.flags3[3]`), after `growTarget`/`loadStaleRows` for the rows the batch samples.
  - The draw's own target is sampled through its feedback copy, of the whole target.
  - A draw that both blends with its own target and samples it falls back to memory.
  - The dependency tracker counts the source target as read.
  - Descriptor sets are cached per (feedback view, source view) and freed on `resetTargets`.
  - `PS2X_GS_GPU_NO_RT_TEXTURE=1` turns it off, as in GL.
- **Evidence:**
  - Self-tests pass with validation clean.
  - LCS at 3×: validation clean, all frames correct; 3–8% of draws read a target.
  - The LCS capture at 3× now has smooth 3× edges (crop compared).
  - VCS captures at 1× with CPU presentation forced (`PS2X_GS_GPU_COMPOSE=0`) give the old hashes fc75083cd1e0d274 / 0c99a14d293175e5 / 34273eb1794be4f4, so 1× output is bit-identical.
- **Testing note:** with GPU presentation, the replay's end-of-run VRAM hash differs (2a42a4a3…, b9dd4699…, b1a7e494…). Presentation no longer resolves every target to memory each frame, so the hash sees memory without the last frame's unresolved buffers. Compare hashes with `PS2X_GS_GPU_COMPOSE=0`.
- **New log line:** `[gs:vk] present: ...` reports which presentation path runs and why, whenever it changes.

### Progress: Fix tree transparency on Vulkan (2026-12-06)

- **What it does:** a port of the GL renderer's `drawAlphaBatch`. With the setting on, a batch qualifies when it has the alpha test on, AFAIL FB_ONLY, the depth test on and depth writes on (the GS writes depth for alpha-failing fragments too).
- **How it draws:** the batch is drawn twice. The first pass draws alpha-passing fragments with depth writes (`u_alphaPass` 1). The second draws failing fragments blended without depth writes (`u_alphaPass` 2), using the pipeline variant with depth writes off.
  - The Stories foliage state (source-alpha blend, GEQUAL, ATST GEQUAL 120, no DATE, not sampling its own target) does this for the whole batch.
  - Other qualifying batches do it per group of non-overlapping triangles.
  - ATST NEVER just drops depth writes.
  - `PS2X_GS_ORDERED_ALPHA_FAIL` keeps the grouped path for foliage too, as in GL.
- **F2:** the checkbox is enabled under Vulkan.
- **Stats:** `PS2X_VK_STATS` counts tree-fix batches.
- **Evidence:**
  - In LCS gameplay with the setting on, about 15% of draws use the two-pass path.
  - Validation is clean and all frames are correct.
  - With the setting off, output is unchanged: the code path is skipped.
- **Not verified on screen:** the test save's scene has no foliage near the camera, and the replay tool does not apply this setting. The user's play check is the visual test.

### Progress: texture packs on Vulkan (2026-12-06)

- **Matcher:** `gsrepl::Matcher` (`gs_texture_matcher.{h,cpp}`) is the GL renderer's replacement matching without its GL calls. It covers hashing (PCSX2 key format), the per-texture hash cache by page generation, the pack index, the loader thread, the 6 MB/frame upload budget, the inline prompt-art load and the prompt-art font-sheet capture (`gsTextureCaptureRequest`, now reachable through additive accessors in `gs_gpu_renderer.cpp`). The renderer supplies an image upload and release callback and a CPU copy of local memory.
- **Vulkan backend:**
  - **CPU copy:** while a pack is active, uploads (`m_cpu.BeginTransfer/UploadImage`) and palette loads (`m_cpu.LoadClut`, after flushing the batch) are mirrored into the CPU copy.
  - **Stale pages:** resolves and local→local copies mark pages stale; mirrored uploads, `uploadFromMirror` and full downloads mark them current.
  - **Lookup:** happens only when no render target serves the texture, as in GL.
- **GsGpu:**
  - Replacement images (RGBA8, BC1/2/3/7) are uploaded through their own staging buffers, freed at the next waiting flush.
  - Eight samplers (filter × clamp per axis, mipmapped, 4× anisotropic when linear, `PS2X_TEXREPL_ANISO`).
  - Draw sets sampling a replacement come from their own pool, emptied when full or on a target reset.
  - Device features `textureCompressionBC` and `samplerAnisotropy` are enabled where supported; without BC, compressed images are skipped and the originals show.
- **F2:** the Mods tab and renderer tooltip no longer call packs OpenGL-only.
- **Bug found while porting:** the matcher's page range first copied Vulkan's `vramRange` (one page row of slack). The VCS HD pack textures at block 13592 sit right before a motion-blur buffer, so the slack page was always stale and only 5% of lookups got through. It now uses GL's `bufferRange` exactly.
- **Evidence:**
  - VCS HD pack (6279 textures), captures 1102/1282/1869: 97.5% of lookups hit, as in GL. Images loaded per capture are 82/82/86, identical to GL. Validation is clean.
  - At 3×, Vulkan with the pack shows the HD location text and floor; it matches GL with the pack within 1438 px at 1920×1338, against 19027 px changed from Vulkan without the pack.
  - 94 resolution changes during a pack replay: validation clean, hit rate unchanged.
  - LCS with Xbox prompts: prompt textures are replaced and both font sheets are captured to `prompts_rt/_base`. GL also hashes nearly every LCS draw while prompts are on, so this is the existing cost, not a regression.
  - No pack: VCS capture hashes are unchanged (fc75083…/0c99a14…/34273eb…) and all self-tests pass.
- **Not ported:** `PS2X_TEXREPL_DUMP`/`DUMP_ALL` (pack-authoring dumps) and GL's repeat-upload skip (an optimisation).
- **Differs from GL:** GL settles a palettized texture's answer once per address. A texture drawn with a second palette keeps the first palette's answer there; the matcher looks palettized textures up per draw (work request in the handoff).

### Progress: speed (2026-12-29)

- **Thread:** Vulkan runs behind `GSGpuBackend`'s render thread and queue, as OpenGL does (`PS2X_VK_THREAD=0`: on the caller's thread). Three frames in flight, buffers split per frame.
- **Fewer passes and barriers:** repeated uploads are recognised by content, decoded textures and palettes are kept by content, local memory is tracked per 256-byte block in both copies.
- **Presenting:** `GlShare` (`vk_share.{h,cpp}`) gives finished pictures to the window's OpenGL context through external memory, only on the same card; the first three non-uniform pictures are compared with a readback before it is trusted. Otherwise it reads back as before (`PS2X_GS_PRESENT_SHARE=0` forces that).
- **Drawing:** shared corners, tests and blending dropped where the texture's alpha allows it (`PS2X_VK_SIMPLIFY=0`: off), targets resolved only where drawn rows overlap.
- **Texture packs:** the matcher takes a name for a texture's bytes from the renderer, so bytes seen before are not hashed again.
- **Tools:** `PS2X_VK_TIMERS=1`, `PS2X_VK_STATS=1`, `PS2X_VK_CHECK=60`, `PS2X_VK_VALIDATION=1`, `PS2X_VK_PROBE=1`.
- **Results and what is not tested:** see the entries of 2026-12-29 in `lcs-windows-perf-handoff.md`.
- **Still missing next to OpenGL:** smooth motion, the newer motion blur and the switches for the games' own blur, glow and colour grading, haze correction for longer view distances, loading packs ahead, the one scrambled frame.
- **Decision:** the renderer stays experimental until it matches OpenGL on the RX 580 Windows PC (rounds 9 and 10). If it does not, the missing features are not ported.
