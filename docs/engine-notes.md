# Engine notes

How reliberty runs GTA IV, and what was found along the way. These notes started as the change
log of the build kit that preceded this repository (when the project was a fork of
LibertyRecomp v1.1.0), so they are in chronological order. Names are updated to reliberty's
(`RELIBERTY_*` environment variables, `/tmp/reliberty_*` trigger files); paths such as
`LibertyRecompLib/` refer to what is now `recomp/`, and `kernel/`, `gpu/`, ... live under `src/`.

## Runtime fixes (Milestone 1: game logic runs, nothing rendered yet)

- **File I/O:** the `ReadFile` hook (`sub_829A1F00`) read at the wrong offset (`r6` is
  `lpNumberOfBytesRead`, not an offset) and the kernel decrypted RPF TOCs that the game decrypts
  itself. The hook now passes through to the original code, `NtReadFile` returns raw bytes and
  signals the completion event, and handle→RPF mapping no longer goes stale.
- **GPU command processor (`gpu/command_processor.cpp`, new):** consumes the ring buffer
  (32 KB, `CP_RB_WPTR` at 0x7FC80714) and indirect buffers. It executes the sync side of PM4
  (memory, fence and scratch writes, `WAIT_REG_MEM`, `COND_WRITE`, `INTERRUPT`) and 60 Hz vblank
  interrupts, and skips drawing. It honours PM4 predication (bin mask/select, type 3 bit 0), which D3D's predicated tiling uses to fire its per-tile CPU callback once; without it the callback ran on every tile, D3D's worker re-ran its command list endlessly and presentation stalled. It replaces the `KeWaitForSingleObject` GPU hacks.
  `VdSwap` fills its reserved 64 dwords, and `VdGetSystemCommandBuffer` initialises its outputs.
- **Memory map:** the physical heap overlapped the executable and the function table
  (0x80000000+). It is now 512 MB at 0xA0000000 with a first-fit allocator, so GPU physical
  addresses map back exactly. `MmGetPhysicalAddress` returns real physical addresses.
- **Kernel objects:** handles are validated against a registry of live objects.
- **TLS:** guest threads get the executable's full static TLS (0x6D0 bytes), initialised from the
  XEX template. The old 0x100 bytes overlapped the TEB.
- **Wrong (Sonic '06) hooks removed:**
  - `CreateDevice` on `sub_829D87E8`, which is really a fence wait.
  - The effect and GPU memory stubs.
  - The XMA hooks: `sub_8255C8D8` is a pool lookup in GTA IV.
  - A logo-skip patch.
- **Input:** `XamInputGetKeystrokeEx` now generates keystrokes from the gamepad (it used to
  report "no controller").
- On the device, `game/common` and `game/xbox360` are symlinks to the source game folder (the
  installer only copies the top-level files).

## XenonRecomp fixes (`xenonrecomp-fixes.patch`, applied to `tools/XenonRecomp` automatically)

- **Analysis hang:** a conditional branch to before a function's start is treated as leaving the
  function. A guard also stops any runaway analysis with a warning instead of exhausting memory.
- **Inline jump tables:** GTA IV keeps its switch tables in `.text` right after the `bctr`. The
  analysis ends functions at the `bctr`, so the table data and every case block became fake
  separate functions. Before this fix, 5,747 switch cases in 347 tables compiled to a bare `return`.
  A post-pass now merges these fragments back into their parent function: 2,483 jump-table
  fragments and 22 fall-through fragments. Only fragments found by the linear scan are merged;
  `.pdata`, config and call-target functions are left alone. Result: 0 broken switch cases.
- **Missing instructions:** added `frsqrte` (159 uses), `vpkuwus`/`vpkuwus128` (4) and `dcbst` (1).
- **D3D vector pack/unpack and `blrl`:** added `vupkd3d128` 2:10:10:10 (7 uses; the first one hit
  trapped in gameplay), `vpkd3d128` 2:10:10:10, float16x2 and float16x4 (6), following Xenia's
  semantics, and `blrl` as an indirect call (1). No `__builtin_debugtrap` remains in the output.
- **`bdnz`/`bdnzf`/`bdz` leaving the function:** these are now emitted as tail calls, like the other
  conditional branches. Before, they produced a `goto` to an undeclared label, which failed to compile.
- **Stale chunks:** chunk files left over from an earlier run that produced more chunks are deleted,
  so they don't get globbed into the build and cause duplicate symbols.
- **Time base on ARM (`ppc_context.h`):** `mftb` reads `cntvct_el0`, which ticks at 19.2 MHz on
  the RP6. The guest divides by `KeQueryPerformanceFrequency` (49.875 MHz), so the game ran at
  ~38% speed (slow motion at any framerate). The counter is now rescaled to 49.875 MHz using
  `cntfrq_el0`.
- **Missing vtable method (`GTA4.toml`):** `0x823A61F8` (`li r3,51; blr`, vtable `0x8200DEEC`
  slot 2) sits after `sub_823A5EA0`'s jump table inside its `.pdata` range, so it never became a
  function. Entering a car called it and aborted with `PPCUnresolvedIndirectCall`. A scan of all
  code-pointer tables in `.rdata`/`.data` found no other such target.
- **Jump-table index width:** switches were emitted as `switch (rX.u64)`, but the guest bounds
  check (`cmplwi`) only tests the low word. An index computed from a zero-extended negative value
  (`lwz` then `addi rX,rY,7` for -7) is `0x1_00000000`; it passes the check, matches no case, and
  lands in `__builtin_unreachable()`. Switches now use `.u32`. Symptom: Niko could not enter a car
  as driver (seat-mode matcher `0x8236F140` returned garbage for mode -7), only rear seats.
- **Debug tracing (`PPC_FUNC_TRACE`):** every function entry and branch label bumps a per-address
  counter when `RELIBERTY_FUNC_TRACE=1` (or a hex button mask) is set; otherwise it costs one load
  and branch. Each press of Y (or the mask) writes the counters for the following second, with the
  counts from the second before, to `/tmp/reliberty-ytrace.txt`. Comparing a failing press with a
  working one shows where the code paths split.
- What's left: about 30 unresolved branches, all inside six fake "functions" that are really the
  exception-handler data words (`0x82A0268C`, ptr) in front of C++ EH functions. Nothing calls them.

## Shaders (Milestone 2)

- Copy `common.rpf` from the game into `private/rpf/` and `RPF DUMP/aes_key.bin` (written by the
  installer) to `private/aes_key.bin` in this kit. Both are game data; don't share them.
- The build runs `xex_tool rpf-shaders` once (a C++ port of `rpf_extract.py --shaders`, which stays
  for extracting other files). It decrypts the RPF2 TOC (AES-256 ×16),
  inflates the entries (raw deflate) and cuts every shader container out of
  `shaders/fxl_final/*.fxc` (1,267 shaders). In those files the shaders sit at unaligned offsets,
  which XenosRecomp's scan would miss.
- The `xex_shaders` host tool writes the 103 shaders embedded in `default.xex` (built-in D3D and
  game shaders).
- Stage 1c compiles all of them with XenosRecomp into `LibertyRecompLib/shader/shader_cache.cpp`
  (SPIR-V, zstd-compressed).
- `xenosrecomp-fixes.patch`:
  - Vertex texture fetch uses `SampleLevel`.
  - Samplers that have no constant-table entry bind descriptor 0.
  - Extra vertex inputs: TEXCOORD4-7, COLOR1, BINORMAL1, BLEND*1. They are mirrored in `video.cpp`.
  - Failed shaders are skipped instead of crashing.
- At runtime, the game's own `CreatePixelShader`/`CreateVertexShader` (`sub_829D1758`/`sub_829D1868`)
  check every shader against the cache. On the device: 1,200+ shaders created, 0 missing.

## Rendering (Milestone 3)

`gpu/command_processor.cpp` executes the PM4 ring and `gpu/xenos_bridge.inl` (included by `video.cpp`)
translates draws, resolves and swaps into `video.cpp` render commands. Emulated Xenos behaviour:

- **Predicated tiling:** three 256-row tiles, each resolving only its own rectangle.
- **D3D's internal Clear:** a rect list drawn with built-in immediate shaders, turned into real clears.
- **Clears through a 4x MSAA view:** these clear the 2x-wider surface that shares the same EDRAM, moved to each tile's screen position.
- **EDRAM aliasing:**
  - Depth is restored from its resolve texture when the game draws it back as 8888 color. The
    stencil is then set as the game's restore pass leaves it (0xFF on geometry, 0x80 on sky), see
    "Stencil and material IDs" below.
  - Other 8888 writes over depth are decoded as 20e4 depth plus stencil.
- **Resolves:**
  - 4x MSAA averaging resolves become 2x2 downsamples, used for the HDR and luminance chains.
  - The exponent bias is applied.
  - Resolve textures are sized from the destination pitch and height.
  - Padded resolves are cropped to their fetch size.
  - Shadow cascades are composed into their 2048x2048 atlas.
- **Vertex buffers:** streams of 16 KB or more are cached on the GPU, hashed once per frame.
- **XenosRecomp:** declares `BLENDINDICES` as `float4` (GTA IV skins with normalized 8888 indices).

Debugging aids (environment variables / files on the device):

- **Automated input:**
  - `RELIBERTY_AUTOPRESS=<s>` taps START, then A.
  - `RELIBERTY_AUTOSTICK=start,end,lx,ly,rx,ry[;...]` holds the sticks.
- **Screenshots and resolve dumps:**
  - `touch /tmp/reliberty_screenshot` writes `/tmp/reliberty_screenshot.ppm`.
  - Writing a resolve address in hex to that file dumps that texture and logs its average/min/max.
  - An unknown address lists every resolve texture.
  - Write the request file atomically (write to a temp file, then `mv`).
- **Frame capture:** `touch /tmp/reliberty_capture` writes `/tmp/reliberty_frame.bin` for `tools/frame_dump.py`.
- **Tracing:** `RELIBERTY_XENOS_TRACE_FRAMES=a-b,c-d` logs aliasing, clear and resolve events.
- **Toggles:**
  - `RELIBERTY_XENOS_NO_EDRAM_ALIASING`
  - `RELIBERTY_XENOS_NO_DRAW_CLEARS`
  - `RELIBERTY_XENOS_NO_BUFFER_CACHE`
  - `RELIBERTY_XENOS_KEEP_DEPTH_ON_RESOLVE`
  - `RELIBERTY_SLEEP0_US` (default 50: Sleep(0) sleeps instead of yielding)
  - plus the older `RELIBERTY_XENOS_*` switches in the bridge.

## Outdoor rendering, saves and test tooling (2026-11-16)

- **Vertex fetch reordering:** the XDK binds a vertex shader to a declaration by rewriting its
  vertex fetches (`sub_829DA138`) and reorders them by stream. The bridge now pairs each shader
  element with the patched fetch that writes the same register (not the one at the same address),
  and resolves mini fetches in patched order. This fixed smeared/swirly characters (normals were
  fed as texture coordinates) and rainbow car paint.
- **Immediate shader matching:** reordered fetch slots are skipped entirely (the set of fetched
  registers must match), and ALU words that only have bits cleared (D3D prunes interpolator exports
  in depth-only passes) are accepted. This brought back ~1700 shadow-caster draws per frame
  (`shadowzdir`). Depth-only draws with D3D's stand-in pixel shader use a host stand-in shader.
- **Square 1280-pitch surfaces:** the shadow map is a 1280x1280 depth target at the screen's
  pitch; 720-row host surfaces cut off the lower cascades (black roads). The presented region now
  comes from the frontbuffer resolve size.
- **`k_2_10_10_10_FLOAT` targets:** 7e3 floats have no sign and max 31.875; host 16-bit float
  targets kept negative light, which turned into white blotches after tone mapping. Pixel shader
  outputs to such targets are clamped (specialization constant `SPEC_CONSTANT_UNSIGNED_FLOAT_RT0`).
- **2:10:10:10 vertex data** is fetched natively (`R10G10B10A2_SNORM`, added to plume).
- **Saves/profile:** overwritten saves keep the new display name; `NtWriteFile` handles NT special
  offsets and reports failures; `NtSetInformationFile` is implemented; profile settings persist in
  `~/.config/LibertyRecomp/profile_settings.bin`.
- **Startup (issue #19):** only user 0 is signed in (`XamUserGetSigninState`); with all four slots
  signed in the game stopped on "More than one gamer profile is signed in" until a button was
  pressed. User 0's pad always reports as connected (`hid::GetCapabilities`, the keyboard when no
  controller is attached), so the game boots into gameplay without any input or controller.
- **Test tooling:** `RELIBERTY_INPUT_RECORD=<file>` / `RELIBERTY_INPUT_REPLAY=<file>` record/replay
  the pad from gameplay start; `RELIBERTY_FUNC_TRACE=1` counts guest function/branch execution per
  button press; `RELIBERTY_XENOS_TRACE_FRAMES=a-b` logs every draw, resolve and render-target fetch.

## Audio, alpha test and performance (2026-11-16, evening)

Outdoor test spot (walk-out replay, Retroid Pocket 6, performance profile): ~31 fps -> ~50 fps.
GPU frame time ~25 ms -> ~17 ms.

- **Audio underruns:** the guest mixer callback submits one 5.3 ms frame per call; one call per tick
  could never catch up after a late tick, so the SDL queue sat at 1-4 frames and ran dry 20-250
  times per 10 s. The audio thread now tops the queue up to 8 frames
  (`RELIBERTY_AUDIO_TARGET_FRAMES`). Stats are logged every 10 s (`[Audio] stats`).
- **Alpha test / alpha-to-mask** (`RB_COLORCONTROL`, `RB_ALPHA_REF`) is applied: tree leaves lost
  their black boxes. Alpha-to-mask becomes a test at 0.5 (no MSAA). `RELIBERTY_XENOS_NO_ALPHA_TEST`.
- **CP thread (was the limit at ~90% of a core):**
  - the command processor tracks which constant blocks, fetch slots and booleans each packet
    writes; draws copy and upload only those (was 8 KB and 16 sampler commands per draw);
    constant loads are bulk copies (`RELIBERTY_XENOS_FULL_CONSTANTS` restores full uploads);
  - textures and cached vertex buffers get a sparse 64-sample check every frame and a full hash
    every 16th / 8th frame (`RELIBERTY_XENOS_FULL_TEXTURE_HASH`, `RELIBERTY_XENOS_FULL_BUFFER_HASH`);
  - index buffers >= 4 KB are cached on the GPU like vertex buffers (`RELIBERTY_XENOS_NO_INDEX_CACHE`).
- **GPU:**
  - Turnip renders in sysmem mode (`TU_DEBUG=sysmem` is set at startup unless `TU_DEBUG` or
    `RELIBERTY_GMEM` is set): binning thousands of shadow-caster draws cost ~4 ms per frame;
  - predicated tiling dedup: the 2x MSAA G-buffer pass is replayed for 3 screen tiles. The first
    tile's scene draws and D3D clears are translated with the tile clipping widened to all tiles;
    the other tiles skip them. Resolves and per-tile rect passes still run per tile, and so does
    anything after the first tile's first resolve (`RELIBERTY_XENOS_NO_TILE_DEDUP`);
  - draws without color output skip the pixel shader unless it can kill or writes depth
    (XenosRecomp records `SHADER_TRAIT_HAS_KILL` / `SHADER_TRAIT_WRITES_DEPTH` in the cache entry's
    spec constant mask; `RELIBERTY_XENOS_DEPTH_ONLY_PS` keeps them).
- **Diagnostics:** `[Video] frame stats` every 300 frames (GPU time from timestamps, waits);
  `touch /tmp/reliberty_trace` logs the next frame's draws and PM4 packet stream (addresses,
  predication, bin select/mask); `RELIBERTY_AUDIO_DUMP=<file>` writes the final stereo mix as raw
  float32; XMA contexts log their channel layout (GTA IV music: two mono streams).
- **XMA split frames:** when a frame continues in an input buffer that is not queued yet, the
  decoder waits (up to `RELIBERTY_XMA_SPLIT_WAIT_MS`, default 200) instead of dropping the buffer.
- **Radio/music echo (fixed):** GTA IV plays stereo music as two mono XMA streams (left, right).
  The Xenia-derived packet scan stopped when fewer than 15 bits (a frame header) were left in a
  packet, so a frame whose *header* straddles two packets was skipped. Each stream lost 512 samples
  at different moments and the channels drifted apart (an echo that grew until the station or car
  changed). `GetPacketInfo` now counts that frame and `Decode` reads its size across the packet
  boundary. Verified on the intro music: the two decoded streams stay aligned (was 512/1024
  samples apart within seconds). The audio thread also runs an XMA pass (`XmaHw::Pump`) right
  before each mixer callback.
- **XMA debugging:** `RELIBERTY_XMA_TRACE=<file>` (context register changes per run),
  `RELIBERTY_XMA_DUMP=<ctx>,<ctx>` (decoded PCM to `/tmp/reliberty-xma-<ctx>.s16` and a per-frame
  decode log to `/tmp/reliberty-xma-<ctx>.frames`).

- **Recompiled code registers (XenonRecomp options):** `ctr_as_local`, `xer_as_local`,
  `reserved_as_local` and `cr_as_local` are on: those registers live in C++ locals instead of the
  shared context (smaller binary, about -15% frame time at the test spot). `non_volatile_as_local`
  and `non_argument_as_local` stay off: GTA IV's MSVC exception funclets (e.g. `sub_829A78CC`) get
  the parent frame in r12 and read the parent's r14-r31 directly, which per-function locals break
  (loading hang / crash in CRT init); they would need funclet detection in XenonRecomp. r2 always
  stays in the context (some code reads it as a global base register).
- **Kernel waits:** `NtWaitForMultipleObjectsEx` and timed event/semaphore waits sleep on a futex
  that `Event::Set` / `Semaphore::Release` wake (was polling with yields and 500 us sleeps).
- **Profiling:** `[Video] frame stats` now has frame-time percentiles (p50/p95/p99/max) and
  per-frame render counters (framebuffer changes, pipeline binds, constant uploads, buffer binds).
  `RELIBERTY_GPU_PROFILE_FRAME=<n>` logs GPU time per render pass of render frame n (timestamps at
  every framebuffer change); `RELIBERTY_LOG_FB_FRAME=<n>` logs that frame's framebuffer changes.
  Outdoors at the test spot: ~118 passes, shadow casters 5.1 ms (~2000 draws, 1.85 M indices,
  60% of draws under 300 indices: per-draw cost), G-buffer 2.6 ms, the rest small.

- **Reflection map mips:** GTA IV's 256x256 reflection map (fmt 29, fetched with 3 mip levels at
  0x194F1000) has each level rendered and resolved separately; the bridge only sampled the base
  level, giving rough surfaces mirror-sharp reflections (reported as wet-looking pavement while the
  camera moves). Mip chains of resolves are composed into one mipmapped texture
  (`RELIBERTY_XENOS_NO_RESOLVE_MIPS` disables). Correct, but not the cause of the "shiny/flat"
  toggling (see "Stencil and material IDs").
- **Texture mips:** regular textures now get their mip levels above the packed tail (levels larger
  than 16 texels: stored one after another at the fetch constant's mip address, power-of-two
  sizes, padded to 32x32 blocks). GTA IV switches road/pavement reflections between the dynamic
  reflection map and a static 128x128 DXT1 environment texture (e.g. while the camera turns);
  sampled without mips the static one looked mirror-sharp.
  `RELIBERTY_XENOS_NO_TEXTURE_MIPS` disables. The packed tail (<=16 texels) is not uploaded.
- **Debug:** per-draw texture fetch fields in frame traces (mip min/max, mip address, LOD bias,
  filters); `PA_CL_CLIP_CNTL` is logged and clip-disable maps to depth clamp
  (`RELIBERTY_XENOS_NO_DEPTH_CLAMP`; GTA IV's shadow casters don't use it).

Known: an intermittent abort at startup inside SDL's udev device scan
(`Assertion 'close_nointr(fd) != -EBADF'`, before any game code; relaunch). A constant ~5 ms
left/right offset in music (one mixer frame; not growing), occasional
shadow/lighting flicker, possibly wrong exhaust smoke, strong exposure adaptation. At the test
spot the GPU (~17 ms, ~6 ms of it shadow casters) and the game's own threads now limit together.

## Stencil and material IDs (2026-11-17)

These fix the material IDs and the lighting stencil. They were meant to fix the road/pavement
switching between a glossy and a flat look, but the user still saw it afterwards (see "Exposure"
below for the part that turned out to be exposure). Three parts:

- **Material IDs:** the G-buffer pass writes a material ID into stencil, and the sun pass
  (`deferred_lighting/21`) reads it back from the G-buffer depth resolve (0x1AD7E000) fetched as
  k_8_8_8_8 (`GBufferStencilTextureSampler`, swizzle ZYXW, stencil = bits 0-7). ID 3 takes a
  different lighting path (`|stencil*255 - 3| < 0.5`). The bridge bound the depth texture itself, so
  the shader saw a depth byte: wherever it happened to equal 3, the pixel turned flat, changing
  with camera distance and angle. Depth resolves fetched as 8888/2_10_10_10 now get a derived RGBA8
  copy holding the EDRAM word bytes (`xenos_depth_to_color_ps`: 20e4 or unorm24 depth << 8 |
  stencil, the stencil read through a stencil-aspect view; plume `RenderTextureViewDesc::stencilAspect`).
  `RELIBERTY_XENOS_NO_DEPTH_AS_COLOR` disables.
- **Stencil reference registers:** 0x210D is RB_STENCILREFMASK (front faces), 0x210C
  RB_STENCILREFMASK_BF (back faces of two-sided stencil), as in Xenia. The bridge used 0x210C for
  everything, so the G-buffer IDs were all 0. Back-face ref/masks now go to Vulkan separately
  (plume `stencilSeparateBackMasks`). `RELIBERTY_XENOS_STENCIL_REF=back` restores the old behavior.
- **The stencil the lighting passes test:** after the G-buffer, GTA IV restores scene depth with
  `deferred_lighting/53`, drawn in EDRAM depth mode (RB_MODECONTROL 5): its color output becomes the
  raw depth/stencil word, copying the depth bytes and writing stencil 0xFF where depth != 0 and
  0x80 where it is 0 (sky). The sun pass tests `stencil & 1 == 1`; light volumes are marked with
  z-fail incr/decr from 0xFF and lit with `!= 0xFF` + replace 0xFF. The bridge's restore copied the
  G-buffer stencil instead (with the correct refs: no sun at all). It now clears stencil to 0x80 and
  sets 0xFF where depth != 0 (`RELIBERTY_XENOS_RESTORE_KEEP_STENCIL` keeps the copied stencil).

Cost: one full-screen RGBA8 copy and one stencil pass per frame, within run-to-run noise.

With correct material IDs, interior lights (`deferred_lighting/30`, applied only where
`stencil & 0x7F >= 8`) work for the first time. Before, interiors were lit by little more than ambient.

## Exposure, half-pixel offset and MRT blending (2026-11-17, night)

Symptom: in interiors (Niko's corridor) bright wall areas such as graffiti pulsed and blew out
whenever the camera moved. The whole image's brightness swung back and forth (mean luma 53 to 127
within a second).

- **Cause:** GTA IV's eye adaptation (`rage_postfx/6`) adapts smoothly only when `AdaptTime`
  (timecycle LumDelay x 10, c209) is >= 1. Below that it uses the current luminance directly, the
  same on PC. In this interior `AdaptTime` is 0.376 (outdoors ~1.04), so exposure follows the
  measured luminance frame by frame, which only works if that measurement is right.
- **What was wrong:** the luminance reduction (320x180 -> ... -> 5x5 -> 1x1) was correct down to
  5x5. The last pass (`rage_postfx/5`, 16 bilinear taps around the center) sampled the wrong
  texels: the bridge's D3D9 half-pixel offset was computed from the framebuffer size (here an
  80-wide EDRAM surface) instead of the viewport (1x1), so the game's half-texel-corrected UVs were
  off. The measured luminance was then anything from 1.3x to 3.5x the scene average, varying with the view.
- **Fix:** the half-pixel offset is half a pixel of the draw's viewport, applied while
  PA_SU_VTX_CNTL (0x2302).pix_center is 0 (D3D9 convention), as Xenia does
  (`RELIBERTY_XENOS_HALF_PIXEL=vtxcntl|viewport|framebuffer|none`, default vtxcntl). GTA IV
  uses pix_center 0 (PA_SU_VTX_CNTL = 0x4) for every draw. Note: 0x2301 is PA_SC_AA_CONFIG;
  `tools/frame_dump.py` had the two names swapped. The measured luminance now tracks the scene
  (constant ratio) and the corridor's brightness is steady. Outdoor images are slightly less
  blown out, since outdoor exposure was also measured off-center before.
- **MRT blending:** each extra render target now uses its own RB_BLENDCONTROL1-3 (0x2209-0x220B)
  instead of RT0's (`RELIBERTY_XENOS_SHARED_BLEND` restores the old behavior). GTA IV sets all four
  the same, so this changes nothing visible here.
- **Diagnostics:**
  - `RELIBERTY_XENOS_LUM_PROBE` logs per frame the scene mean luminance, the reduction stages, the
    measured and the adapted luminance.
  - `RELIBERTY_XENOS_FIXED_EXPOSURE=<lum>` pins the adapted luminance.
  - The frame summary (`RELIBERTY_XENOS_FRAME_SUMMARY`) includes the adaptation constants and `Exposure`.
  - Depth/float resolve dumps also write `/tmp/reliberty_screenshot.f32` (raw R32F).
  - The PM4 `EVENT_WRITE_ZPD` packet (occlusion queries) is handled and logged, though GTA IV doesn't use it.
- **Vertex textures (fetch constants 16-19):** vertex shader samplers (e.g. `DamageSampler` in
  every `gta_vehicle_*` shader, water, projected textures, particles) are vertex sampler register r =
  texture fetch constant 16 + r. XenosRecomp looked them up by register (0) and fell back to
  descriptor 0, so their shaders sampled a random texture. With any vehicle damage, the vehicle
  shaders' damage branch decoded that as packed offsets and the car body fell apart. Now
  XenosRecomp maps VS sampler r to constant 16 + r, with descriptor indices after the shared
  constants (offset 320: 2D, array, cube, sampler x4). The bridge binds fetch constants 16-19 and
  their sampler state into those slots. Seen in a trace: 128x128 R32F damage maps, the G-buffer
  depth and the 1280x1280 sun shadow map are now bound there.
- **Shadow map clear:** GTA IV clears its 1280x1280 1x shadow depth target through a 640x640 4x
  MSAA view (2x2 samples per pixel). The bridge's twin clear only doubled the columns (right for
  the 2x G-buffer), so rows 640-1279 were never cleared. The same host surface also holds the
  scene depth, so leftover scene/caster depth there acted as a huge invisible shadow caster ("big
  shadow where nothing drops it"). Twin clears that reach below row 720 now double the rows too
  (`RELIBERTY_XENOS_TWIN_CLEAR_ROWS=0` restores the old behavior). Verified with an R32F dump of
  0x1A733000: before, a solid block with Niko's silhouette in the lower half; after, only real casters.
- **Reflections:** the sun pass (`deferred_lighting/21`) adds the paraboloid reflection map
  (ParabSampler, slot 6) to every pixel. It is scaled by gloss (G-buffer RT2), Fresnel, RT2.z,
  dReflectionParams.x and globalScalars.w (c39.w). globalScalars.w is a game-side fade: 0 in
  interiors, ramping to ~0.40 over ~60 frames when stepping outside. Material ID 3 (trees) takes a
  separate path. The frame summary logs c39.
- **Stale vehicle damage:** textures over 16 KB get a sparse 64-sample check per frame and a full
  hash every 16th frame. Damage maps (128x128 R32F, rewritten a few texels at a time) slipped
  through, so a freshly hit car could draw with stale damage data for up to ~0.5 s. Vertex textures
  (fetch constants 16+) are now always fully hashed.
- **Road gloss:** a user capture driving fast showed constant reflection inputs (globalScalars.w
  ~0.40, dReflectionParams, slot 6 = live map with 4-5 resolves per frame). The reflection term is
  map x Fresnel x G-buffer RT2.x/RT2.z, with no shadow factor. It shows up at grazing view angles
  (low camera while driving fast), which looks like the game's intended behavior.
- **Still open:** the shiny/flat road toggling did not reproduce on the test replays. The
  reflection source stayed the dynamic reflection map, with 4-5 reflection resolves every frame.
  The "whole screen flickers when reflections disappear" part fits the exposure bug above.

## Light volumes, x86_64 build and capture combo (2026-11-17, afternoon)

- **Light volume discs** (kitchen lamp drawn as a flat disc with a wedge-shaped beam):
  - GTA IV draws each volumetric light twice with additive blending, `deferred_lighting` PS 37/39
    (back faces) and the identical PS 38/40 that output the *negative* value (front faces). Only
    the scattering inside the volume is left.
  - The host clamped every pixel-shader output written to a 7e3 target (`k_2_10_10_10_FLOAT`,
    formats 3/12) to [0, 31.875], so the subtract pass did nothing.
  - Like the EDRAM (and Xenia's ROV path), a blended 7e3 target now clamps only the fixed-point
    alpha before blending (`SPEC_CONSTANT_UNSIGNED_FLOAT_BLEND_RT0`, bits 12-15). Draws without
    blending still clamp RGB.
  - Resolves of 7e3 surfaces always go through `xenos_downsample_ps` and clamp each sample to
    [0, 31.875] / [0, 1] (push constant bit 23). That stands in for the clamp the EDRAM applies
    after blending, since the host target is RGBA16F.
  - The paraboloid reflection map (190 alpha-blended draws per frame) is also affected, so road
    reflections may look different.
  - A/B switches: `RELIBERTY_XENOS_CLAMP_BLEND_SOURCE=1` or `touch /tmp/reliberty_clamp_blend` (old
    behaviour while the file exists), and `RELIBERTY_XENOS_NO_7E3_RESOLVE_CLAMP`.
- **Native x86_64 build** (`TARGET=x64 ./build.sh`, `Containerfile.x64`, output
  `out/dist/LibertyRecomp-Linux-x64`), for comparing against desktop drivers (RADV):
  - Integer division: XenonRecomp emitted plain `/`, and x86 `div`/`idiv` raise SIGFPE on a zero
    divisor, which GTA IV's D3D code (`sub_829E1220`) hits right after the first frame. PowerPC
    doesn't trap there. `ppc_divw/divwu/divd/divdu` (ppc_context.h) now return what AArch64 does
    (0, and the wrapped quotient for INT_MIN / -1).
  - Time base: `mftb` returned the raw TSC (3.5 GHz here) while the guest divides by
    KeQueryPerformanceFrequency (49.875 MHz), so the game ran ~70x too fast. XenonRecomp now emits
    `PPC_MFTB()`. On x86 it scales the TSC by `g_ppcTimeBaseScale`, calibrated at startup (log
    line `[Timebase]`). On ARM it is the existing scaled counter read.
  - Headless runs on a desktop: `kwin_wayland --virtual --width 1280 --height 720 --socket
    liberty-test`, then the game with `WAYLAND_DISPLAY=liberty-test SDL_VIDEODRIVER=wayland
    SDL_AUDIODRIVER=dummy` and DISPLAY unset.
  - A `portable.txt` next to the binary keeps saves and config in that folder. Game data:
    `private/x64-run/game` (a copy of the device's `gta4-xbox360`).
  - Input replays recorded on the device work on the laptop once the time base is right.
- **Sun shadow map layout:** one 1280x1280 map with a radial (Chebyshev) warp centred on the
  camera, not four cascades:
  - `shadowsmartblit/10` stores (1 - depth) x 2 / (1 - max(|x|,|y|)), and `deferred_lighting/21`
    applies the matching warp to receivers.
  - Each of the four caster batches is preceded by a stencil-0x7F rect (`shadowsmartblit/0`,
    passthrough VS).
  - Frame traces now print the vertices of rect lists.
  - Viewer: scratchpad `smviz2.py` (undoes the warp).
- **Capture combo for bug reports:** `=` or L3 + R3 traces the next frame into the log and writes
  the frame, sun shadow map, stencil, reflection map and the log into
  `<debug dir>/captures/<date-time>/` (see docs/debugging.md). `RELIBERTY_CAPTURE_AT=<s>[,<s>...]`
  does the same at those seconds after gameplay start.

## Phantom shadows: constant vertex fetches (2026-11-17, evening)

- **Symptom:** big straight-edged shadows "from nothing" that appear and disappear with small camera
  turns.
- **How it was found:** bisected live on the device while the user held the view. `echo b3 >
  /tmp/reliberty_skip_casters` removed it; `c<first>-<last>` narrowed it to skinned shadow casters
  (`shadowzdir/1`).
- **Cause:**
  - Some rigid meshes are drawn with the skinned shadow shader, but their vertex format has no
    BLENDWEIGHT/BLENDINDICES. For such inputs the XDK patches the vertex fetch so every destination
    component selects a constant (swizzle 0xB24 = (0, 0, 0, 1)), and nothing is read from memory.
  - The bridge ignored the constant selects and fetched 4 bytes at offset 0, which are the position
    floats. That gave random bone indices and weights, so those meshes were skinned with stale
    registers and flung across the shadow map.
- **Fix:**
  - All-constant fetches become a per-layout stride-0 FLOAT4 stream (`kConstantFetch`). Its value is
    pre-swizzled so that the recompiled shader's baked-in original fetch swizzle yields the patched
    constants.
  - With (0, 0, 0, 1) the shader indexes bone 255, which is out of range and reads as zero (as in
    Xenia), so these meshes collapse instead of casting garbage.
  - `RELIBERTY_XENOS_NO_CONSTANT_FETCHES=1` restores the old behaviour.
- **Live debug switches** (re-read every 15 frames):
  - `/tmp/reliberty_skip_casters` with `b<n>[-<m>]` (caster batches), `c<first>-<last>` (caster
    indices) or `s` (all skinned casters).
  - Traced frames also log caster batch/index, vertex layouts, the sun pass PS constants, the
    skinned casters' VS constants and highest bone index, and (CP) constant loads/writes into c64+.
  - `RELIBERTY_XENOS_SHADOW_STENCIL=1` keeps the shadow-pass stencil dumpable as `1A733001`; the
    capture saves it too.

## Display gamma ramp and exposure (2026-11-17, night)

- **Display gamma ramp:** GTA IV programs the 360's scanout ramp (DC_LUT_RW_INDEX 0x1922 +
  DC_LUT_30_COLOR 0x1925, 256 entries of 10:10:10).
  - The command processor stores it; the present shader and frontbuffer screenshots apply it in
    place of the old fixed `pow(c, 1/0.85)`.
  - `VdGetCurrentDisplayGamma` now returns BT.709 (type 2, power 2.222) like Xenia; D3D builds the
    ramp from it. Override with `RELIBERTY_DISPLAY_GAMMA_TYPE`.
  - Equivalent to an sRGB decode followed by a Rec.709 encode (FusionShaders' "X360 gamma ramp").
    Darks get much darker; mid-grey 128 maps to 0.45. `RELIBERTY_NO_GAMMA_RAMP=1` restores the old
    curve.
- **Exposure:** against the user's 360 references (kit `real-xbox360-*.png`), our image is about
  2x too bright.
  - `RELIBERTY_XENOS_FIXED_EXPOSURE=24` (twice the measured adapted luminance of 12) matches the
    corridor reference.
  - The luminance chain is internally consistent: HDR mean 5.3 -> 5.17 at 320x180 -> 5x5 -> 1x1
    (16 taps x Exposure/9, as in the PC port).
  - The tone map is invariant to a global HDR scale, so the cause must be a mismatch somewhere in
    the chain. Not found yet.
  - **Compensation, default 2:** `RELIBERTY_XENOS_EXPOSURE_SCALE=<k>`, or a number in
    `/tmp/reliberty_exposure_scale` (read live), divides ToneMapParams.y of every final tone-map
    variant by k. The user confirmed 2 on the RP6 (corridor and outdoors).
    - Variants and their registers: rage_postfx/12, 14, 16, 18 use c212; 13, 15, 17, 19 use c217
      (the motion-blur variants, active while the camera turns fast); 22 uses c209.
    - Patching only /12 made the image jump back to the old brightness and "wet" look during fast
      camera turns.
    - Remove the compensation once the real cause is found.
- **Live A/B toggles:** `/tmp/reliberty_no_constant_fetches` (old vertex fetch behaviour) and
  `/tmp/reliberty_clamp_blend` (old 7e3 clamp).

## Car windows: fetches sharing a register

- **Symptom:** black "duct tape" or cage bars across car windows.
- **Cause:** `gta_vehicle_vehglass/1` fetches TEXCOORD0 into r7.xy and TEXCOORD1 (dirt UVs) into
  r7.zw. `GetVertexLayout` matched XDK-patched fetches to declaration elements by destination
  register only. Both elements got the last fetch writing r7, so the window UVs read the dirt UVs
  (byte 32 instead of 28) and sampled the glass atlas in the wrong place.
- **Fix:** match on register plus write mask (destination selects other than 7).
- **Debug tools added while chasing it:**
  - `/tmp/reliberty_skip_shader`: comma separated substrings of "vs|ps" shader names; matching
    draws are skipped. Read live.
  - `/tmp/reliberty_dump_mem`: lines of "<gpu addr hex> <size hex>"; each range is written to
    `/tmp/reliberty_mem_<addr>.bin`. Needed on the laptop, where Yama blocks /proc/pid/mem.
  - `RELIBERTY_XENOS_DUMP_FETCHES=<shader name part>`: original and patched vertex fetch words.

## Missing phone: twin clear rows

- **Symptom:** d-pad up raised the phone, but the phone model and screen never appeared at the
  bottom right.
- **How the phone draws:** the game clears the bottom-right depth quarter in two pieces before
  drawing the phone model there at 1x: x 768-800 on the 1280-pitch buffer, and the rest through
  a 640-wide 4x MSAA view, (400,184)-(640,360).
- **Cause:** our "twin" clear onto the 1280-wide host surface kept the rows, which is right only
  for the 2x G-buffer. So the depth clear landed at (800,184)-(1280,360) and the phone failed
  the depth test against the scene.
- **Fix:** twin clears are deferred until the surface is next bound. That draw's MSAA mode
  decides the rows: 1x doubles them, 2x keeps them.
  - Clears still pending at a resolve or swap use the old rule: only clears reaching below the
    screen (the shadow map) double.
  - The main depth buffer is shared by the 2x G-buffer and the 1x overlays, so "last drawn with"
    is not enough.

## Crashes on the RP6 (2026-11-18): GPU page faults, startup abort

- **Startup abort** ("Assertion 'close_nointr(fd) != -EBADF' failed", systemd safe_close, inside
  SDL_UDEV_Scan): the 6-hourly update check (curl in a thread) ran while HostStartup scanned
  udev devices. Fixed: on Linux the check is opt-in (`RELIBERTY_UPDATE_CHECK=1`) and starts after
  HostStartup.
- **GPU page faults (not fixed):** Turnip on the RP6 (Mesa 26.2.6, Adreno 740) logs ~2000 GPU
  faults per second in every session (`journalctl -k`: "gpu fault ... dir=READ type=TRANSLATION
  source=UCHE"). Eventually one becomes a hang ("hangcheck recover"), then VK_ERROR_DEVICE_LOST,
  and a crash in swapchain recreation (the user's 23:52 crash). The laptop (RADV) shows no faults.
  - Fault addresses: a fairly stable low 32 bits, garbage in bits 32-47 (e.g. 0x0000fe56f638d340).
  - Count tool: /tmp/faultcount.sh on the device (printed + rate-limited counts). Counts saturate
    at the kernel's handling rate, so only a result of 0 is conclusive.
  - **0 faults:** all game draws skipped; TU_DEBUG=flushall; TU_DEBUG=syncdraw; a global memory
    barrier before every draw (`echo '*' > /tmp/reliberty_barrier_shader`), which costs 49 -> 29 fps.
  - **Barriers everywhere except one group:** only deferred_lighting brings faults back. Barriers
    before deferred_lighting+shadow: -95% faults, -15% fps; +gta_default: -99.7%, -22% fps.
  - **No effect:** per-frame start barrier, barrier after every buffer upload, barrier after
    every internal pass (`/tmp/reliberty_pass_barrier` mask 127), render pass split alone
    (`/tmp/reliberty_barrier_split`), descriptor set rebind per draw (`/tmp/reliberty_barrier_rebind`),
    TU_DEBUG=sysmem / nolrz, RELIBERTY_XENOS_NO_TEXTURES / POSITION_ONLY / EXPAND_INDICES /
    NO_INDEX_CACHE / NO_BUFFER_CACHE / NO_DEPTH_AS_COLOR / NO_RESOLVE_MIPS.
  - **Partial:** TU_DEBUG=noubwc (-95%, but -25% fps); TU_DEBUG=push_consts_per_stage (maybe -50%).
  - plume gained `RenderCommandList::globalMemoryBarrier()` and `splitRenderPass()` (plume-fixes.patch).


## GPU page faults on Turnip: Mesa issue 15792 (2026-11-18)

Every session on the Retroid Pocket 6 (Adreno 740) logs thousands of GPU page faults per second
(`gpu fault ... dir=READ type=TRANSLATION source=UCHE`, addresses with garbage in bits 32-47);
occasionally one becomes a GPU hang, VK_ERROR_DEVICE_LOST and a crash. RADV is clean. Measured
with `test/device/faults.sh` / the A/B scripts, 15 s of the walk-rot4 replay outdoors:

| Driver, setting | faults / 15 s | fps |
|---|---|---|
| Mesa 26.2.6 (system), sysmem (our default) | ~15-30k | 50 |
| Mesa main d8cfbe8 (test/device/mesa), sysmem | ~14-32k | 50 |
| GMEM (`TU_DEBUG=startup`) | ~20k | 49 |
| `TU_DEBUG=flushall` (GMEM) | **0** | 28 |
| `TU_DEBUG=flushall,sysmem` | 2264 | 39 |
| Mesa main + `TU_FLUSH_MASK=200` (WAIT_FOR_ME per draw) | 27617 | 50 |
| `TU_FLUSH_MASK=202` (+ CCU_CLEAN_COLOR) | 1798 | 44 |
| `TU_FLUSH_MASK=383` (waits + CCU clean depth/color) | 525 | 39 |
| `TU_FLUSH_MASK=38F` (waits + CCU clean/invalidate depth/color) | 77 | 37 |
| `TU_FLUSH_MASK=2` (CCU_CLEAN_COLOR alone) | GPU hang | - |
| app side: global barrier before every draw (`barrier_shader *`) | 0 | 29 |
| `IR3_SHADER_DEBUG=nopreamble` / `nouboopt` | ~20-28k | 44-46 |

This matches [Mesa issue 15792](https://gitlab.freedesktop.org/mesa/mesa/-/issues/15792) (open,
no fix merged as of 2026-11-18): UnleashedRecomp, the same engine family (plume, XenosRecomp
shaders), shows per-draw transient corruption on a7xx ("objects briefly fall apart for a frame")
that only per-draw flushes fix: WAIT_FOR_ME on a725, CCU_CLEAN_COLOR on a750. On the a740 (between
the two) it takes waits plus CCU clean and invalidate. The occasional "car falls apart for a few
frames" glitch here is most likely the same thing.

`test/device/mesa/` builds Mesa main for the device with `TU_FLUSH_MASK=<hex>` (ORed into every
flush) for this bisection. The kernel's GPU crash dumps (`/sys/class/devcoredump`) would show the
faulting command stream with `crashdec`, but reading them needs root on the device.

## User capture review (2026-11-18)

Captures from the laptop (all glitches reproduce there; Turnip set aside).

- **Shadow shapes that change with the camera** (utility pole on the Firefly boardwalk, the
  crossarm part of the shadow looks different from each angle and "repaints" while turning):
  - The caster side is stable: in the four captures the pole and crossarm look the same in the
    shadow map, and the sector stencil is clean (only the last sector 0x7F).
  - Ruled out: constants read from memory changing before the frame ends (0 in every traced
    frame); the shadow map resolve order (depth resolve -> shadowsmartblit/10 -> colour resolve to
    the same address -> deferred_lighting/21 samples the latest); `rage_billboard_nobump/1`
    shadow imposters (CPU-built quads face the sun: quad normal == shadow view axis c14, the 8
    imposterDir constants are fixed).
  - In the shadow pass the game sets the view constants (c12-15) to the sun camera.
  - The receiver (deferred_lighting/21) takes 4 binary taps with a screen-space rotated kernel,
    so edges dither with screen position.
  - `walk-rot4` bursts (lattice shadows of the el-train) show no jumps. Still needs a repro at
    the user's spot.
- **Wall graffiti disappearing at a slightly different angle:** the graffiti is its own
  `gta_decal_dirt` draw (512x512 texture 0x10398000); in the "invisible" capture the game does not
  issue it at all. No occlusion queries are used, so it is the game's CPU-side visibility culling;
  a recompiled VMX/FPU difference in that math is the main suspect.
  - Reviewed against the PowerPC/VMX128 semantics (and Xenia), all correct: vmsum3fp128/vmsum4fp128
    (lane reversal), vcmp*fp and vcmpbfp with CR6, vrlimi128, vpermwi128, vmaddfp128 and
    vmaddcfp128 operand order (vA*vD+vB), vctsxs/vctuxs saturation and NaN, vcfsx scaling,
    vrfi*, fsel operand order, single-precision rounding of fadds/fmuls/fmadds/fdivs/fsqrts,
    fctiwz saturation. Differences left: vmaxfp/vminfp return the second operand for NaN and may
    give -0 for (+0, -0); vmaddfp is not fused (one extra rounding). vcmpgtub. has no CR6 update,
    but the game never uses the record form.
  - **The fade is the game's own:** `gta_decal_dirt/4` (VS) replaces the vertex alpha with
    `|N . camera forward|` (the normal's view-space z, `gWorldView` column z), and `/11` (PS)
    multiplies it into the alpha. A wall running along the view direction (close, filling one
    side of the screen) therefore fades the whole decal, whatever its screen position. Normals
    are fetched natively as R10G10B10A2_SNORM (same bit layout as the console). The draw that is
    not issued at all is probably the CPU-side equivalent (decals skipped below some facing).
  - **Fixed (2026-11-18): XenosRecomp ignored conditional exec clauses.** Xenia's disassembly of
    the same shader shows the fade under `cexec !b1`, and b1 is `globalDeferredAlphaEnable`, which
    the game sets (bools 00000002), so on the console the fade never runs and the graffiti stays
    opaque (confirmed against Xenia and console footage). XenosRecomp translated CondExec,
    CondExecPred and CondExecPredClean (and their End forms) as plain Exec, without the bool or
    predicate test; CondExecPredCleanEnd also did not end the shader. Clauses are now wrapped in
    `if ((g_Booleans & <bool>) ==/!= 0)` or `if ([!]p0)`. Up to 482 of 1370 shaders contain such
    clauses (deferred lighting, vehicles, peds, particles, post-processing), so any glitch tied to
    game boolean switches may have changed with it. More graffiti and road markings now show.
  - Checked on the way (matched the console): 2_10_10_10 normals against triangle geometry
    (`XENOS_TRACE_VERTICES`), gWorldView, VS/PS interpolator linkage, RB_COLORCONTROL, texture
    anisotropy. XenosRecomp also writes a vector result before the same instruction's scalar op
    reads its sources (68 overlaps, all harmless `-|x| > 0` zero idioms).
  - Xenia as a reference: Xenia Canary runs the original code; its `dump_shaders` output
    (disassembly with co-issued ops) and one-frame GPU traces (`trace_gpu_prefix`, GPU > Trace
    Frame) are set up in `~/.local/share/Xenia/xenia-canary.config.toml` to write to
    `~/.local/share/reliberty/debug/xenia/`.

- **Camera-movement "mode switch" at night (SGTA401, `pan-out` replay):** traced frames still,
  slow, medium and fast turning have the same pass structure (41 resolves, the same final pass
  rage_postfx/12, motion blur /13 only at the highest speed); only scene content differs. Nothing
  switches in the GPU work, so this waits for the user's retest after the ExposureScale fix.
  - The user's retest (moving, still, moving, still: 20261118-202401..202434): moving frames use
    rage_postfx/13, still ones /12. Every tone map input (Exposure c208, ToneMapParams c212 vs
    c217, deSatContrastGamma, ColorCorrect, ColorShift) is identical, and both shaders apply the
    same tone map (bloom scaled by Exposure, thresholded, x0.25). Mean brightness matches; only
    the highlights drop (p99 166-197 vs 193-212) from the blur. The remaining switch is the game's
    directional motion blur turning on and off (gDirectionalMotionBlurLength, c212 in /13).

## Pause menu exit and archive overlay (2026-11-18)

- **"Exit to <uname>" in Pause > Game.** `kernel/io/rpf_overlay.cpp` changes files inside
  `common.rpf` while the game reads it, without touching the player's copy:
  - `data/frontend_menus.xml`: adds an option to `SCR_GAME`.
  - `text/*.gxt`: adds the key `RL_EXIT` to each language's MAIN table. GXT v4 is 8-bit text;
    keys are RAGE's atStringHash (Jenkins one-at-a-time over the lower-cased key), stored in
    insertion order rather than sorted.
- **How the archive is patched.**
  - The game reads all of common.rpf into memory at startup (one 17 MB read), so the overlay
    grows it as little as possible. A changed file is written over its old data when it fits in
    its 2 KB-aligned slot (each .gxt has ~1 KB of padding); otherwise it is appended after the end
    (the 37 KB uncompressed XML).
  - The table of contents is re-encrypted (AES-256-ECB x16), and the reported file size includes
    the appended data. Appending all five .gxt files (+15 MB) made the game fail at startup.
  - One .gxt at a time relocates fine (2026-11-28, the AA row's texts): the menu keys had eaten
    every language's padding budget and `text/spanish.gxt` no longer fit its slot (needed 2877582,
    slot held 2877440 - already 76 bytes over before the AA row), which used to drop **all** menu
    texts for that language. The overlay now relocates a .gxt that does not fit (+2.8 MB, startup
    unaffected, measured headless) instead of skipping it, and logs the slot numbers; a relocation
    warning means the next rows' texts are what pushed it out, not a failure.
- **Why a menu jump and not a quit action.**
  - The action table (`0x820A8B28`, {name, value} pairs) has `MENUOPT_QUIT` = 20, but the
    console build ignores it.
  - So the option is `MENUOPT_JUMP_NEXT_MENU` to a screen single player never shows (first
    `SCR_NETWORK_GAME`, since 2026-11-19 `SCR_PLAYERSETTINGS_MALE_ZOMBIE`, see below).
    `XamInputGetState` watches the current screen (`0x82BEC844`, the SCR_* enum value, which is
    fixed by the executable's table of names at `0x820A84AC`: Game 0, network Game 1, Brief 2, Map 3,
    ..., the exit screen 27) and exits on the switch from Game to that screen.
  - Menu internals seen on the way: screens at `0x82142B00` (24 bytes, +16 options, +20 count);
    options are 22 bytes with the action as the first byte.
- **Clean exits.** `XamLoaderTerminateTitle`, `XamLoaderLaunchTitle` and `HalReturnToFirmware`
  call `App::RequestExit` too.
- **Tools.** `xex_tool image <default.xex> <out>` dumps the loaded image (base 0x82000000) for
  string and table searches. `RELIBERTY_FUNC_TRACE=0x1000` with a replay found the menu code
  (basic-block hits after A presses).

## Pause > Game > Graphics and live resolution scale (2026-11-19)

- **The rows.** `user/game_menu_settings.cpp`: display mode, render resolution (1280x720,
  1920x1080, 2560x1440, 3840x2160), aspect ratio (Keep 16:9 / Stretch), VSync, frame limit
  (30/60) and anisotropic filtering (off, 2x-16x). Applied at once, saved to config.toml.
  - Only render resolutions up to the desktop mode of the window's display in pixels are offered,
    plus 720p as a fallback and the one loaded from the configuration at launch even when the
    screen is smaller now (issue #45). The pixel size is `mode.w * mode.pixel_density`: SDL
    display modes are in DPI-scaled screen coordinates, so a 2880x1920 panel at 2x reports
    1440x960. The value list and the row's scaler are built from that filtered list in
    `BuildMenuData`, so the indices in `prefs[]` are positions in the offered list, not in the
    full table.
- **Window size (2026-11-27, issue #45).** Windowed mode is not resizable: the window is exactly
  the render resolution (`1280x720 * ResolutionScale`, `GameWindow::GetRenderSize`), on start, when
  the resolution row changes and when leaving fullscreen. The render size is in pixels while SDL
  window sizes are in screen coordinates, so the window's size is the render size divided by its
  pixel density (`SDL_GetWindowSizeInPixels` / `SDL_GetWindowSize`). Wayland applies the DPI scale
  only after the window is mapped: `SDL_SyncWindow` after `SDL_ShowWindow` and the
  `SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED` handler (`RequestRenderSize(false)`) correct the size
  without moving the window. A resolution change (the menu row, or the live `resolution_scale`
  switch) calls `GameWindow::RequestRenderSize()`, applied by `GameWindow::Update` on the main
  thread; the configuration's `WindowWidth`/`WindowHeight` no longer size the window. Fullscreen
  is unchanged: the swapchain is the desktop mode, `ComputeViewportDimensions` fits the 16:9
  viewport into it and the present pass scales the render into that viewport, so the selected
  render resolution is upscaled to the screen keeping its proportions.
- **How a row works.** `MENUOPT_ADJUST label=<GXT> value=PREF_<name> scaler=<count>
  displayValue=<value list>`: left/right steps `prefs[id]` (int32 BE `prefs[125]` at
  `0x82BEC638`) through 0..count-1. The setting name must exist in the game's table
  (`0x820A8740`); value lists in `<sMenuDisplayValue>`, our own under the spare names
  `MENU_DISPLAY_EXTRA_0..`. Each row borrows a slot single player never uses: outside the screen
  the host keeps the slot at the current setting, on the screen a changed slot is the player's
  choice.
  - Not every unreferenced slot is free. `PREF_MUSIC_VOLUME_IN_MP` (24) is written all the time
    (computed index), `PREF_HDR` (62) after loading; every slot is reset once when the profile
    loads. Used: 22, 26, 28, 39, 40, 65. Dev builds warn when the game writes one.
- **Why under Game and not Display.**
  - The Display list does not scroll: 14 rows fit and it has 12, so six more rows hid the last
    ones (and "Defaults") below the panel.
  - Display ignores jump options: A on any row of it opens the "reset Display Settings" dialog.
  - Jumps from Game work. `SCR_BASIC` (empty, 9) is also the value of the current screen outside
    the menu, and the game won't jump to it. The multiplayer player settings screens draw
    nothing in single player (black, B does nothing). The multiplayer Game screen
    (`SCR_NETWORK_GAME`, 1) draws like the Game tab, so it holds the rows (its rows and title
    replaced) and Exit moved to `SCR_PLAYERSETTINGS_MALE_ZOMBIE`, which is never drawn.
  - A jump keeps the cursor's row, so "Graphics" is the first Game row (the screen opens on its
    first row). B from the screen returns to the tab bar on Map, not Game (the game finds no
    single player tab for screen 1).
- **Live resolution scale.** `Video::RequestResolutionScale` (also `<debug dir>/resolution_scale`,
  which updates `Config::ResolutionScale` and resizes a windowed window like the menu row):
  after Present the command processor takes every scale-dependent object (EDRAM surfaces, resolve
  textures, cropped/atlas/mipped/depth-as-color copies) out of its caches and switches the scale;
  the render thread drops its references and the pointer-keyed framebuffer caches and hands the
  objects to the frame's temporary resources, released after the frame's fence.
  - `Video::WaitForGPU` must not be used there: it begins and ends command list 0, which may be
    the one being recorded (its commands lost, the pipeline layout reset: crash in
    `setGraphicsPushConstants` on about half of the switches).
- **Anisotropic filtering** applies when a sampler state is set; a change replays the last
  sampler state of every slot at the next command list.
- **Draw distance (2026-11-22; removed with issue #63, "Close pop-in while driving").** Another
  row, "Draw distance (needs restart)", on `PREF_NETWORK_GAME_PARAM_5` (41). `sub_82250378` ignores
  that id (switch case 37 falls through). Values 1x and 2x (4x and 8x until 2026-11-25, removed for
  issue #21), saved as `[Graphics] DrawDistance` (default 1; an old 4 or 8 is rounded to 2).
  Applied when IDE files load, to `procobj.ide` and `/maps/props/` only. The game copies the
  distance inside `sub_825B97D8`, so changing model info + 44 on a running game does nothing
  visible; the row says a restart is required. `RELIBERTY_DRAW_DIST_SCALE` still overrides the
  menu. Buildings are left alone: `8,all` and `8,/maps/` make Niko fall through the map. Raised
  prop distances leave deleted buildings (model index -1) in lists walked by `sub_824E1F48` and
  `sub_82221530`. The mid-function hooks take those loops' existing skip path. Unlinking the
  building at the moment it is deleted would be the cleaner fix and is a separate search through
  the entity lists; the skip is the same result.

## Phone screen mosaic while the camera turns (2026-11-20)

- **Symptom:** the HUD phone showed a green/magenta radial mosaic instead of its UI, reliably
  when the phone is out and the camera keeps turning (`test/replays/phone-turn.txt`: d-pad up,
  then hold the right stick).
- **Path:** the phone UI renders into EDRAM 0 at pitch 320 (8888), resolved to the 256x256
  texture `0x1BF95000` and drawn by `gta_emissive/10` on the HUD.
- **Cause:** the depth-restore detection (an 8888 draw into the depth buffer's EDRAM sampling a
  depth resolve texture) looked at all 16 fetch constants. While the camera moves, the motion
  blur pass `rage_postfx/13` binds the depth texture `0x1AD7E000` to slot 6, which stays set; the
  phone UI draws (8888 at EDRAM 0, the stale depth base is also 0) matched and were never drawn,
  so the resolve copied old surface contents (radial: the reflection paraboloid's data).
- **Fix:** only slots the pixel shader declares as samplers in its constant table count
  (`PixelShaderSamplerMask`; all 16 if a shader declares none). The real restore (EDRAM 0, pitch
  1280, depth texture in slot 0) is still detected.

## Texture fetch offsets at higher resolution scales (2026-11-20)

- **Symptom (4K):** a blurred, slightly misaligned layer over the image (most visible on Niko)
  and odd shadow patches on distant facades.
- **Cause:** Xenos `tfetch` instructions carry offsets in texels, which the game's blur and
  filter kernels use. XenosRecomp divided them by the host texture size, so on a resolve texture
  at scale 3 every kernel was a third as wide. The blurred scene copy `0x19651000` (320x180,
  depth of field / bloom) came out nearly sharp and was blended over the frame.
- **Fix:** `SharedConstants::fetchScale[20]` (offset 416, `g_FetchScale(slot)`) holds each fetch
  constant's texture scale (1 for textures from memory); fetches with an offset multiply it in.
- **How it was found:** walk-out2 at scale 1 and 3 on the HTPC, frame dumps of the post-processing
  inputs (`19651000`, `193F9000`, `18726000`) compared after a 3x3 box downsample.
- **Second cause, the actual ghost: the half-pixel offset.** The host shifts geometry by half a
  *host* pixel (half a guest pixel would leave the first host row/column of full-screen passes
  uncovered), but the image content needs half a *guest* pixel. Every pass reading a scaled
  texture with screen-mapped coordinates was off by (scale - 1) / 2 host pixels, and the chain
  `193F9000` -> `postfx/7` -> `195D9000` -> `postfx/8` -> `19651000` -> `postfx/9` drifted by one
  guest texel of the 320x180 blur (x and y) at 3x: the blurred copy blended around near objects
  as an offset ghost. Pixel shaders now add the rest to their interpolants,
  `ddx(in) * g_InterpolantShift.x + ddy(in) * g_InterpolantShift.y` (shared constants offset 496,
  -(scale - 1) / 2 when the offset applies, a uniform branch so scale 1 is unchanged).
  Measured by cross-correlating each stage's dump against the 2x2-downsampled half-res copy:
  0 drift at 1x, 2x and 3x afterwards.

## Glossy ground while moving (2026-11-18)

- **Reproduces headless:** `walk-spin` (full-stick camera spin): the sidewalk turns icy/glossy
  during the spin and is matte again once the camera stops.
- **Not the motion-blur tone map:**
  - While moving the final pass is `rage_postfx/13` (12 when still). Its c212 is
    `gDirectionalMotionBlurLength` (the exposure override uses c217 there, correctly).
  - With `ps_const` "rage_postfx/13 c212.x=0" (no blur) the gloss stays, so it is already in the
    lit HDR scene.
  - Variant 13 blurs only non-player pixels: StencilCopySampler (the depth/stencil resolve fetched
    as 8888, `.z` = stencil byte) >= PLAYER_MASK, with a 32x32 wrapped JitterSampler.
- **Not deferred_lighting/25 or /49:** skipping them (used more in the user's moving capture)
  keeps the gloss.
- **Cause: texture LOD controls were dropped by XenosRecomp.** The sun pass
  (`deferred_lighting/21`) picks the reflection level itself: `setTexLOD` from the G-buffer's
  roughness, then a fetch of the paraboloid reflection map (ParabSampler, a 4-level mipped resolve)
  with use-register-LOD and no computed LOD. The recompiler ignored `SetTextureLod`, the
  `useCompLod`/`useRegLod` bits, the instruction's LOD bias and the "base map" mip filter, so every
  pixel-shader fetch used implicit derivatives. Inside that per-pixel branch they are undefined
  (here mostly mip 0: a mirror on rough pavement) and change with the camera's motion.
- **Fix:** fetches now follow Xenia's rules: LOD = computed (pixel shaders, `useCompLod`) +
  register LOD (`useRegLod`, set by `setTexLOD` into `texLod`) + bias (signed 7 bits / 16); mip
  filter "base map" samples level 0; a fetch without the computed LOD samples an explicit level
  (`tfetch*Level` / `tfetch*Bias` in shader_common.h). `XENOS_RECOMP_LOD_STATS=1` (and `XENOS_RECOMP_FILTER_STATS=1` for the filter overrides) makes XenosRecomp
  print each fetch that uses them. The walk-spin burst shows matte pavement throughout.

## Shader name checks were dead since the import (2026-11-18)

The bridge identifies a few GTA IV shaders by their cache name, but compared against
`shader/<name>/<n>.xsh` (the old kit's folder) while reliberty's cache names are
`shaders/<name>/<n>.xsh`. Every such check failed silently, most visibly the `[Graphics]
ExposureScale` tone-map correction (ToneMapParams.y / k in `rage_postfx/12`, `/13`, ...), so
reliberty rendered about twice as bright as intended (blown-out sunlit streets, very bright neon).
Also affected: the skinned-caster detection and frame summary diagnostics. Fixed by using
`shaders/`. Night scenes are now much darker than in builds before this fix.

The tone-map switch while turning (`rage_postfx/12` still → `/13` with motion blur, only at high
camera speed) shows no brightness jump at the switch in a night pan (`screenshot.txt` per shot).

Sun shadow map: a camera-warped (perspective) 1280x1280 map, re-fitted to the view every frame, so
its texels move when the camera turns and shadow edges re-rasterise (the "repaint" while turning is
probably this, with 4 point-sampled taps per receiver). `deferred_lighting/21` fetches it with the
fetch constant's filters (no instruction overrides: mag/min/mip "use fetch constant"), point here.

## Light buffer twice too bright: RB_COLOR_INFO exponent bias (2026-11-19)

- **Symptom:** lamp-lit areas much brighter than the 360/Xenia at night, so turning the camera
  toward lamps brightened the whole image (the "mode switch" the user saw), and the whole game
  had needed `ExposureScale = 2` ("about 2x too bright, cause not found").
- **How it was found:** Xenia (original code) as the reference, with a trace-enabled build
  (`tools/xenia`). Stage by stage at the same view (Comrades Bar, night, SGTA401):
  - adapted luminance equal (17.25 vs 17.19, both at the timecycle minimum), tone-map constants
    c208-c221 equal, gamma ramp table equal;
  - HDR scene (resolve of EDRAM 0x2D0, 7e3, copy exp bias +1 in both) 2.1-2.4x Xenia's.
- **Cause:** RB_COLOR_INFO bits 20-25 hold a signed exponent bias that scales the pixel shader's
  color output by 2^bias before blending and the store. GTA IV draws its deferred lights into the
  7e3 light buffer with bias -1 (356 draws in the traced frame); the bridge ignored the field.
- **Fix:** `g_ColorExpBias(i)` (shared constants offset 384) multiplies `oC<i>` after the alpha
  test and before the 7e3 clamp, as Xenia does; `ExposureScale` now defaults to 1. Afterwards the
  HDR scene is within ~7% of Xenia's (R 1.03/B 1.17 vs 1.10/1.26) and the measured luminance
  4.14 vs 4.66 (slightly different camera). `RELIBERTY_XENOS_NO_COLOR_EXP_BIAS` restores the old
  behaviour.

## Internal resolution scale (2026-11-19)

`[Video] ResolutionScale` (1-4, read at startup) renders the emulated EDRAM at k times the
guest resolution, like Xenia's draw resolution scale.

- **Host images:** every surface, resolve texture and texture derived from resolves (cropped,
  atlas, mipped, depth-as-color) is k times larger; `GuestBaseTexture::width/height` stay in guest
  pixels for all guest-side logic, `scale` says how much larger the host image is. Textures from
  guest memory are not scaled.
- **Render thread:** draw viewports and scissors, resolve/clear rectangles, copy boxes and offsets,
  the depth restore and color-to-depth passes, the present's content region and the screenshot and
  luminance-probe readbacks all work in host pixels. The resolve shader needs no change: its 1:1
  copy keeps positions and its 2x2 downsample still averages the right host texels.
- **Pixel position:** shaders see `iPos * (1/k)` (`g_PixelPositionScale`, shared constants offset
  400), so screen-space lookups (deferred lights reading the G-buffer at their own pixel) land on
  the host texel of the same pixel. The first host row/column at k >= 2 folds through the face
  sign's `abs()` (1-pixel edge).
- **Half-pixel offset:** half a host pixel. Half a guest pixel shifted full-viewport passes by a
  whole host pixel at 2x and left the first column/row uncovered: the 1x1 luminance pass filled one
  of its 2x2 texels, the tone map divided by 0 and the scene went black.
- Checked at 2x (headless): night street (luminance chain equal to 1x: adapted 17.23), interiors,
  HUD; signs and wires are sharp. Memory: square 1280x1280 surfaces become 2560x2560.

## Reflections missing until the camera moves (fixed, 2026-11-19)

User report (SGTA401 and daytime too): car paint and road reflections are flat in reliberty and
appear only while the camera moves (or flicker on small motions, ~1.2 s period in
`test/game-footage/2026-11-19 03-21-31.mp4`); in Xenia cars and roads are always reflective
(`car-reflections-still-xenia.png`). Checked so far, all equal between moving and still frames
(user captures 20261118-2024xx/2207xx/2209xx):
- the reflection paraboloid (0x19471000) and its 3 mips are resolved every frame in both, and the
  dumped maps match (means 235/239, 208/208);
- the reflection pass `deferred_lighting/0`+`/23` (stencil ref 1 mask 1) and `/27`, their state and
  slot 6 binding (the paraboloid, mips 0-3) are identical; boolean constants are identical except
  the final pass (`rage_postfx/12` still, `/13` moving);
- `/12`'s depth of field is not it: zeroing dofBlur (c211.y/.z via `ps_const`, one override per
  line) changed 1.6% of pixels vs 1.3% screenshot noise;
- `/23` translates like Xenia's disassembly (dumped by Xenia, matched by microcode): predicated
  clauses, both paraboloid halves, register-LOD fetch; no vector/scalar ordering hazard.
- Car paint (`gta_vehicle_paint*/11`, G-buffer pass) samples only slots 0-2; the depth-as-8888
  texture seen in its slot 6 in moving frames is a leftover binding it does not use.

Same car, headless (`REPLAY=car-reflection`, ends at the parked car) against Xenia trace
`545407F2_6507.xtr` (dumped with `XENIA_TRACE_DUMP_COMMAND`, decoded with `tools/xenia/detile.py`;
Xenia's 8888 resolves come out as B,G,R,A bytes):
- reflection map and mips: same level ratios (Xenia 0.83/0.75/0.69, ours 0.85/0.76/0.70);
- G-buffer on car pixels (stencil 2): gb0, gb1 incl. packed alpha (72.5 vs 74.1) and gb2 RGB
  match; **gb2 alpha differed: Xenia ~1, ours 255** (see the MRT fix below);
- `/23` and `/27` are the base ambient/reflection passes for every surface, not car specific:
  skipping both drops road and walls as much as the car.

### Fixed: draws writing only MRT 1-3 were dropped

Per tile, the G-buffer's 2x MSAA RT0 is resolved twice without downsampling (0x1B116000 and
0x1B846000: the two samples), then `deferred_lighting/62` (`PS_AAMergeFragments`) compares them
plus 4 neighbour taps and writes an AA edge code (0-15/255) into **RT2 alpha only** (colormask
0x800), resolved with gb2. We dropped that draw twice over: the MRT binding stopped at the first
target with a zero mask (RT1), and video.cpp unbound RT0 (and with it all MRT attachments) when
RT0's own mask was 0. So cars and characters kept their G-buffer shader's gb2.w = 1. Both fixed:
extra targets bind up to the last one that writes, RT0 stays bound with mask 0 while an extra
target writes. gb2.w is now 0 everywhere (no host MSAA, so the two "samples" are equal and no
pixel is an edge; Xenia has a few edge codes). `XENOS_CONTIGUOUS_MRT` restores the old binding.
The visible effect on car reflections is small (HDR on the previously flagged pixels moved by
~2%); the flat paint is still open.

### Root cause: texture slots kept across frames were null

Emulating `/23` on numpy from a one-frame dump of all its inputs (`tools/shaderemu`) matched the
GPU's ambient to 0.04% but the GPU's reflection term was exactly 0. Instrumented copies of the
shader (shader override + `after deferred_lighting/23` dumps) showed depth, view ray, distance
fade, sat(5 R.z) and gb2.x all correct on the GPU, the paraboloid sample 0 at any UV and LOD, and
the slot 6 descriptor index read by the shader 0 (the null texture) while the bridge had bound the
assembled mip chain (descriptor 448). video.cpp's `BeginCommandList` resets every texture slot to
the null texture at the start of each frame (Unleashed's D3D model, where the game binds again);
the Xenos bridge skipped `SetTexture` for a slot already holding the same texture, with a cache
kept across frames. So every texture bound unchanged since an earlier frame read as black. The
paraboloid is the same texture every frame; it was only bound again (and reflections showed) in
frames where another pass used slot 6 before `/23`: the motion blur pass binds its depth texture
there, i.e. while the camera moved. The bridge now resets its binding cache at present, like it
already did for render targets (`XENOS_KEEP_BOUND_TEXTURES` restores the old behaviour). After the
fix the GPU's `/23` matches the emulation (reflection GPU/emulated median 1.009, p99 pixel error
1.2%, was 99%).

Any other pass sampling a texture that stays bound across frames was affected the same way.
Left: a dark doorway patch (stencil 128) that `/23` doesn't draw keeps older light buffer content.

## Lamp glows switching off with the camera angle (fixed, 2026-11-19)

User report: at night the soft halo around wall lamps (and its reflection on cars) switched off
and on with small camera turns; Xenia shows it all the time. Found with live dumps from the
user's game (framedump over the debug files while the user held the "on" and "off" views):
- the lamp's deferred light was submitted and drawn identically in both states; the halo is the
  lamp's **corona** (`deferred_lighting/11` + `/43`, `VS_corona` / `PS_corona`), drawn as one
  quad list of all coronas; skipping `/43` removed exactly the halo;
- emulating `VS_corona` (tools/shaderemu, VS support in hlslemu) on the frame's corona vertices
  (`XENOS_TRACE_VERTICES=deferred_lighting/11`) and depth said "visible" in both states; probe
  overrides of the shader showed that in "off" frames the GPU drew none of the coronas past a
  certain index.

Cause: the bridge called `PrimitiveIndexData::prepare(vertexCount / 4)` for quad lists, but
prepare() takes the vertex count and divides by 4 itself, so only the first quarter of every quad
list was drawn (triangle fans likewise lost two triangles, `vertexCount - 2`). The game orders its
corona list by what is around the camera, so turning moved the lamp's corona past the cut
(on: 120 coronas, 30 drawn, lamp #23; off: 66 coronas, 16 drawn, lamp #27). Every other quad-list
draw (sprites, particles, the reflection-map coronas `/13` + `/44`) had the same truncation.
`XENOS_QUAD_QUARTER` restores the old count.

Ruled out on the way: depth precision (20e4 truncation in VS_corona's depth samples), corona
depth-test translation, deferred light culling, stencil light volumes, scissor, post constants.

## Crash after ~20 minutes: texture descriptor table overflow (fixed, 2026-11-19)

User crash in a mission (leaving the clothing store): SIGSEGV in radv under
`plume::VulkanDescriptorSet::setTexture` called from `XenosBridge::Draw` (core dump via
`coredumpctl info`). The bridge's texture cache never released anything: every texture the game
ever fetched kept its host texture and a descriptor; the log's swap stats showed 32512 cached
textures at swap 64201, past the 32768-entry texture descriptor table (`TEXTURE_DESCRIPTOR_SIZE`,
`TextureDescriptorAllocator::allocate` has no bound). Now textures unused for 1800 frames (300
when more than 20000 are cached) are destroyed through `DestructResource` at the end of a frame;
a 3-minute walk keeps ~700 cached (1500 evicted). `XENOS_NO_TEXTURE_EVICTION` restores the old
behaviour.

## SDL3 migration (2026-11-21)

`thirdparty/SDL` is release-3.4.20; everything links `SDL3::SDL3-static` (`thirdparty/CMakeLists.txt`
sets `SDL_STATIC`/`SDL_SHARED`). Things that behave differently from SDL2:

- **Events**: one event type per window event (`SDL_EVENT_WINDOW_*`), `key.key`/`key.mod`, watches return
  `bool`. `SDL_EVENT_WINDOW_RESIZED` carries the logical size, as before.
- **Displays** are IDs, not indices. `GameWindow` maps `Config::Monitor` (an index into
  `SDL_GetDisplays()`) to IDs; `SDL_WINDOWPOS_CENTERED` is display 0 in the mask, so
  `IsPositionValid` tests `SDL_WINDOWPOS_ISCENTERED` instead of comparing with the per-display value.
- **Window** is created with `SDL_CreateWindowWithProperties` (position + `SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER`);
  fullscreen is `SDL_WINDOW_FULLSCREEN` (borderless desktop mode), `SDL_SetWindowFullscreen(w, bool)`.
  Native handles come from `SDL_GetWindowProperties`.
- **Audio** is an `SDL_AudioStream` (`SDL_OpenAudioDeviceStream`); `SDL_GetAudioStreamQueued` replaces the
  queue size. Surround is only requested when the default device reports >= 6 channels (SDL3 would
  otherwise down-mix for us, bypassing our own stereo mix).
- **Gamepads** open by joystick instance ID (the `which` of `SDL_EVENT_GAMEPAD_ADDED`). Buttons are
  positional (SOUTH/EAST/WEST/NORTH), which matches the old `USE_BUTTON_LABELS=0`. `HIDAPI_PS4/PS5_RUMBLE`
  became `SDL_HINT_JOYSTICK_ENHANCED_REPORTS`.
- **Config keys**: scancode names in `config.toml` are unchanged. SDL3 dropped the scancodes WWW, MAIL,
  CALCULATOR, COMPUTER, BRIGHTNESS DOWN/UP, DISPLAY SWITCH, KBD ILLUM TOGGLE/DOWN/UP, APP 1/2; those names
  were removed from the table (a binding to one of them falls back to the default).
- **Patches**: plume uses `SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)` and the
  window-less `SDL_Vulkan_GetInstanceExtensions`; imgui 1.91.0's SDL3 backend needs
  `SDL_CaptureMouse(bool)` (`tools/patches/imgui.patch`).

## 4K: shadow edge through the followed car (2026-11-21, issue #3)

- **Symptom:** at scale 3 only, a soft straight edge through the car the camera follows (roof and
  ground), up to ~35 % darker on one side; it moves with the camera and with the sun. 1x and 2x are
  clean.
- **How it was found** (laptop, game parked at the spot, `time_scale` 0.05 to hold the sun):
  - 3x/2x/1x sun pass outputs (`after deferred_lighting/21`) of the same view: the wedge is in the
    sun pass output at 3x only.
  - Caster A/B (`skip_casters` s, b1-b4): no change.
  - Inputs at 3x and 1x: G-buffer, depth/stencil (`1AD7E001`) and the shadow map `1A733000` equal
    within 0.01.
  - Shader emulation of `deferred_lighting/21` (scratch `emu_sun.py`, on `hlslemu.py`) on 3x inputs
    reproduces the wedge; swapping in the 1x shadow map alone removes it.
  - The 3x map differs from the 1x one by a relative ramp of +-0.1-0.4 % whose sign flips across
    the map's anti-diagonal. Fitted: the 3x depth sat one host pixel away from the position the
    conversion pass computes its warp factor at.
- **Cause:** `shadowsmartblit/10` stores `(1 - depth) * 2 / (1 - max(|x|, |y|))`, with x, y from its
  own texel position. The caster geometry was offset by half a host pixel (the scaled D3D9
  half-pixel rule), so its depth landed (scale - 1) / 2 host pixels away from where the guest
  rasterises it and from where the warp is evaluated. The sun pass compares without a depth bias,
  so receivers on one side of a sector diagonal (a straight line through the followed car, the map
  is centred on the camera) shadowed themselves. At 2x the error is half as large and stays under
  the normal-offset bias.
- **Fix:** the sun shadow map geometry (sector markings and casters, square viewport) is offset by
  half a guest pixel (`DrawArgs::guestHalfPixel`). The fitted content shift drops from 1/3 to
  ~0.03 guest pixels and the wedge is gone in the measured frames; `host` brings it back.
  `RELIBERTY_XENOS_SHADOW_HOST_HALF_PIXEL=1` or the live file `shadow_half_pixel` (host | guest |
  mirror) switch it for A/B. Not useful: removing `g_InterpolantShift` from the conversion pass
  (it moves the depth fetch and the warp position together).
- **Residual, and the final fix:** with the geometry aligned, a softer edge on the roof and a
  generally darker car remained at some poses. Per-tap emulation: on the roof the receiver is its
  own caster, and the four taps sit ~2e-4 above the receiver value at 1x but only +-1e-5 at 3x.
  Part of the game's self-shadow margin comes from the 1x texel size (the stored depth is sampled
  at the texel's sample point, away from where the tap lands), and the sun pass has no other bias.
  So the map the sun pass samples (`1A733000`, the 1280x1280 R32F resolve of `shadowsmartblit/10`)
  now stays at guest resolution at integer scales: the resolve point-samples the scaled surface at
  each guest texel's sample position (downsample shader selects 5-7, `k * p + k / 2`). Shadows are
  as sharp as on the console, not sharper. `RELIBERTY_XENOS_SHADOW_MAP_SCALED=1` kept it scaled (replaced in
  issue #48, see "Sun shadow map resolution").
- **Pitfall found on the way:** the resolve shader's sample select comes from the guest's
  RB_COPY_CONTROL too (GTA IV's 4x MSAA downsample resolves use a value >= 4, "average"). Giving
  5-7 a new meaning without clamping the guest's value turned those resolves into a 2/3-size ghost
  of the scene (outdoors, daylight); the guest's selects are now clamped to 4.
- **Tools added for this:** live `time_scale` (slow motion without a time jump) to hold the sun
  still, `shadow_half_pixel` (host | guest | mirror) for A/B, and scratch `emu_sun.py`.

## Draw distance: CPU frame time (2026-11-22)

Raised prop draw distance, standing still outdoors at native 4K. The frame is ~20.5 ms
(~49 fps) while the GPU finishes in ~13.1 ms; present does not wait on the render thread
(0.2 ms) or the GPU fence. The command processor sits on a full core and the render thread
is often waiting on it. One frame is ~9000 translated draws, ~10500 tiled replays skipped
(dedup fallbacks stay 0), ~15000 shader loads and ~3 MB of vertex-buffer hashing.

Two costs that grew with the draw count, both on the command processor:

- Every `IM_LOAD` hashed the whole microcode even when the address was already matched
  (the hash was only printed for the first few misses).
- `GetTexture` ran the full lookup for all 20 slots of every draw. The fetch words of a
  slot rarely change inside a frame, and a texture's contents are already rechecked only
  once per frame. The slot now remembers that lookup until the frame changes or a resolve
  replaces what an address fetches as (`g_resolveEpoch`). Traced frames and captures skip
  the memo.

That build (still the same spot's kind of view, ~8200 draws) went from ~20.5 ms to ~17.6 ms.
The GPU was at ~11.5 ms, so the frame still missed 16.7 ms and a 60 Hz display repeats
frames. The command processor was still full, inside `Draw`. Streams under 16 KB and index
buffers under 4 KB were copied and byte-swapped on every draw: that is the litter and props
draw distance adds.

Caching every stream from 64 bytes up (8ddf955) held the logged average on the 60 Hz cap
and put long frames on the graph. The cache sat around 30,000 Vulkan buffers, about 180 of
them rewritten and re-uploaded every frame. Slowing expiry (a7e83be) let streamed vertex
windows, each its own key, run away: after a few minutes the map held 2.3 million entries,
with hitches of 40–240 ms and stretches where the frame sat around 33 ms. The first minute
of that build, before the map blew up, was actually inside the cap (p95 ~16.8 ms). A small
stream now joins the cache only when the same bytes show up again on a later frame, so a
window used once never becomes an entry, and the map stops admitting new keys at 32768.

## Tree crown shadows (2026-11-23)

Outdoor tree shadows were missing. The solid blocks seen while chasing them were the full
crown cards with the cutout forced off. A crown is not the tree mesh drawn into the sun map.
The game renders `gta_trees` into an 80-wide color target, resolves a 64×64 rectangle of it,
and later draws a camera-facing `rage_billboard_nobump` card into the shadow map with that
texture as the mask.

The card is a real 0–1 quad, and the leaf image the impostor samples is a DXT texture with
data in it. The 80-wide pass clears depth to the far plane (0) and tests `GREATER_EQUAL`,
but every fragment is still rejected, so the resolved card stays black and the sun map gets
no crown. The cards are one layer of leaves. Skipping that depth test puts the crown into
the texture; the card's own alpha test then keeps the holes. Confirmed under the trees on
the laptop. The one-frame indoor darkening is a separate problem.

## Indoor light drops for one frame (issue #15, fixed 2026-11-25)

Symptom (user footage `test/game-footage/indoor-lightning-glitch.mp4`): in interiors (the South
Bohan safehouse's kitchen and corridor, the hospital, the dealer's crib) a lit wall goes dark for
exactly one frame while the camera pans, at the same camera angles every time, at 40-60 fps.
Headless: `REPLAY=indoor-light-pop` (save SGTA412, `VSync = false`) with `XENOS_LUM_PROBE`, where
one third of the scene luminance drops (1.45 -> 0.99) for one frame.

How those frames are built (the parts that mattered):

- The base ambient/reflection pass (`deferred_lighting/23`) is stencil-masked. Its marking draw
  (`deferred_lighting/2` VS, colour mask 0, an 8400-vertex volume per light) is a two-sided z-fail
  volume (front DECR_WRAP, back INCR_WRAP, `GREATER_EQUAL`); pixels it does not mark keep the
  cleared HDR value, so a wrong mark is dark before any light (`/33` in the kitchen) is added.
- `deferred_lighting/2` is the local lights' volume VS. Per vertex it maps the direction from the
  light into a dual paraboloid (light space through `dShadowMatrix` c211-c214; channel R or G by
  hemisphere), fetches the light's 256x256 tile of the 2048x2048 `k_16_16_FLOAT` shadow atlas
  (fetch constant 16; tile offset c210.xy = `dShadowOffsetScale`, size c210.w = 1/8) and pulls
  the vertex in to the occluder distance (fetched value times the radius, `-1/c208.w`); clipped
  vertices are refined with 12 neighbouring taps (`vol_offsets`, c223+) and a 0.2 margin. No
  camera constant is involved: the volume's world-space shape depends only on the light and its
  tile. (`r0.x == c253.x/y` in the recompiled HLSL is the tap counter, not a threshold.)
- The game assigns the atlas tiles per frame and swaps two lights' tiles when the view changes
  (the kitchen light between (2, 7) and (3, 7): c210.x 0.25 <-> 0.375), at some resting camera
  angles every few frames. On the swap frame the constants point at the new tile, and the game
  resolves that light's shadow map into it during the same frame's shadow pass
  (`shadowsmartblit` + `shadowz` per tile, resolves to `1A53B000`, `1A543000`, `1A54B000`, ...).

**Root cause:** the port composed the atlas (its resolve regions into one host texture,
`GetAtlas`) once per frame, at the first fetch. The bridge looks up all 20 fetch slots for every
draw, and the slots still hold last frame's fetch constants, so that first fetch was the
frame's first draw (`shadowsmartblit`), before the tiles are resolved: the light volumes sampled
last frame's tiles (6 tiles behind on every frame). Invisible while the tile assignment holds;
on a swap frame the kitchen light read the other light's shadow map, its volume collapsed (the
marking coverage went from a disc to a small jagged shape), the stencil missed the kitchen and
the base pass left it dark. `GetMippedResolve` had the same pattern: the reflection paraboloid
(`0x19471000` + mips) is looked up from the first draw, resolved mid-frame and sampled by `/23`
after that, so the base pass reflected the previous frame's paraboloid.

**Fix:** both composites follow the resolves within the frame, like guest memory: they
recompose when `g_resolveEpoch` moved since their last composition (still copying only the
regions whose generation changed). `XENOS_COMPOSE_PER_FRAME` restores the old behaviour.

- Evidence: in a logged slowpan6 run, all 37 dips were the first frame after a c210.x switch.
  Headless A/B on one binary: the old behaviour dipped on its 0.375 -> 0.25 swap; with the fix
  four runs passed that swap without a dip. On the HTPC the user saw no glitch left, in the
  kitchen or in the corridor of the same building.
- General lesson: a host-side cache of data the GPU writes during the frame (resolve-built
  composites, derived copies) has to be keyed by the resolve epoch or generations, not by frame.
  Fetch constants persist across frames, so the first lookup of a frame comes before that
  frame's resolves.

Ruled out on the way (the probes are on branch `archive/15-investigation`: HDR, depth and atlas
rings, marking depth targets, marking input and GPU constant readback logs):

- the light submission (same volumes, positions, constants, scissor and stream hashes at the dark
  frame), VS/PS constants against their GPU upload and readback, the vertex stream and buffer
  caches, raster state and dynamic viewport, barriers and render pass dependencies, predicated
  tile dedup, the synthesised lighting stencil, sun and time of day (day and night saves pop
  alike);
- float24 (20e4) depth precision: an emulation of the guest's depth quantisation (restore
  decoding the 20e4 word, pixel shader variants writing a truncated `SV_Depth`) was built and
  removed again. The dip counts that seemed to favour it varied with where a run's camera came
  to rest, and with the atlas fixed it makes no difference;
- Xenia as the reference: its Vulkan traces have no EDRAM snapshots (a jumped seek starts with
  an empty EDRAM; replay sequentially), and the indoor trace has no atlas content.

## Removed map entities at raised draw distance (2026-11-24, issue #21)

With `[Graphics] DrawDistance = 8` at 4K (ResolutionScale 2), after about two hours and two
missions the world opened a hole under a bridge: Niko and the peds fell forever, then the
loading screen hung while the render and audio threads kept running. Fresh boot at the same
spot did not reproduce; the session had accumulated something.

The main walker `sub_824E1F48` has a midasm skip (issue #7) for entities whose model index is
-1, but its skip target `0x824E21D8` only advances to the next node; the removed node stays in
the linked list and is skipped again every walk. The worker `sub_82221530` target `0x82221A64`
does `stw r27,0(r28)`, i.e. it compacts the entry away. At 8x far more props are created and
removed, so the stale entries are paid repeatedly and the dirty set can grow.

The 16-bit LOD chain scanner `sub_828DC5A0` walks `array +112` from the `u16` head at entry
`+26`; it has the same "next index until `0xFFFF`" shape as `sub_828DC650` (issue #17) but is
a different function. It was stopped in that loop at `0x828DC5F4` on the hung loading screen.
A removed entity left in the chain can give a repeated index and the scan never returns; the
missing collision for the same entity is the fall pit.

The patch now unlinks `model == -1` nodes before `sub_824E1F48` runs (switch
`DRAWDIST_NO_UNLINK` keeps the old behaviour), logs `removed skips N (M unique entities)` and
`removed entity ... still in a game list (skipped N times)`, and stops `sub_828DC5A0` on a
repeated index or unreadable node with `chain stop ...` (switch `DRAWDIST_NO_CHAIN_GUARD`).
`sub_828DC650` (the first hang, a slot whose next index was itself) has the same stop since
2026-11-25: a midasm hook at the loop top (`0x828DC730`, `lhz r28,0(r25)`) jumps to
`0x828DC914`, the instruction after the loop's `bne` on `0xFFFF`, and logs `link chain stop`.
The chain stop is a stopgap; the root is the stale entry, so the removed-entity path in the
chain needs the same unlink/clear treatment if the logs show the guard firing.

### Follow-up: the removed-entity chain is not the fall pit (2026-11-24)

The diagnostic build (PR #22) was installed and played at 8x. The capture taken 29 minutes into
that session (`20261124-022447`) contains **no** `removed`/`unlinked` lines, so no removed entity
had been skipped by then. The log from 02:24 to the fall at 03:03 was overwritten when the game
restarted, so this does not rule out the removed-entity accumulation; the first 8x report did
reach 262144 skips. The user's new observation fits a session-accumulation bug: the fall starts
after 1-2 h and a game restart clears it, while loading a save in the same process does not.

The 03:03 append-only crash log has the same shape as issue #20, now with a named class:

- two skipped frees at `lr=0x827DAA60`, stack `0x827D8BEC 0x8279A3FC 0x82643DD0 0x82643FA0`,
  `self=6`, `size=0xCDCDCDCD`, pointers `0xA4397050` and `0xA4397110` (0xC0 apart);
- `sub_82643DD0` is the virtual self-delete in `sub_82643D58`, reached from the bounds loop in
  `sub_82643F20`; `0x8279A3FC` is the deleting destructor that reaches `operator delete`;
- `sub_82643D58` destroys one 0xC0-byte child bound (vtable `0x82023104`) of one BoundsStore
  slot; `0x82643FA0` is the loop after it, so the same children were destroyed twice;
- the same minutes have `sub_828DBFD0` calling through `[manager+148]` with `r3=0x5CF82CE0`
  (target `0xCDCDCDCD`) and `sub_828E5A18` calling a data word as a function on the manager at
  `0xA44BB420`. The streaming manager memory is already corrupt, not just a chain index.

The BoundsStore pool is at `0x8302D63C`: 500 slots of 64 bytes, created with the name
`BoundsStore` in `sub_82644EE0(500, 64)`. A slot is `{resource, ..., child array}` with the
resource at +0 and the array at +48; the bounds module is `0x82A3D6FC` (id 7 in this build).
`sub_82644AE8` stores a loaded composite bound in slot+0 and calls `sub_826443E0`, which
allocates the child pointer array for slot+48 and builds one 0xC0 child per composite child with
`sub_82644278`. `sub_82643F20` destroys those children (`sub_82643D58`) and frees the array;
`sub_826441D0` then releases the resource and clears slot+0. **The array pointer at +48 is not
cleared**: a second destroy of the same slot still sees the old array, and it reads the child
count from the resource anyway. The user's log shows exactly such already-freed children being
destroyed again, which matches the crash: the second pass unregisters/frees stale bounds, the
streaming manager's lists and vtable get written through freed memory, and the missing collision
of the same bounds is the fall pit.

`sub_82643F20` has no lock. The suspect is a second unload of a slot that is still marked in use
(streaming runs unloads from more than one path: `sub_825BDC10` and `sub_82644800`, the latter
from the remove-all walk `sub_82645170`), or a reload of a slot while its old array is still
alive. A reload is visible: `sub_82644AE8` overwrites slot+0 without destroying a previous
resource, and `sub_826443E0` overwrites slot+48 without freeing the old array or its children.

The chain manager that spins is at `0x8312F1C4` (160 bytes, `sub_828D9758`): 6000 node slots
(+38 capacity, +42 is the used/free-stack top, +116 the free index stack) and 1500 group entries
(+128 capacity, +130 the used/free-stack top, +140 the free index stack). The chain walkers use
the 16-bit node indices (`sub_828DC5A0`, `sub_828DC650`). At 8x in the apartment about 950 of
6000 nodes are used; a fresh session is not near exhaustion. The chain hang is downstream: a
node or manager field points at memory that was already freed by the double destroy.

The new instrumentation in the same PR logs `[BoundsStore]` slot loads/destroys (resource,
array, caller and stack), a second destroy of the same child (`destroyed twice`), a child
destroyed while its slot is still loaded, a reload of a live slot, and `[ChainPools]`
node/entry high-water marks. A 60 s HTPC headless `walk-out2` at 8x (`7d19ea6`) ended with
nodes 1300/6000, entries 276/1500, 391/500 bounds slots used, 19 slot loads, 3 destroys and
16 child destroys, with no guard or chain stop: a fresh session is not near the pool limits. The guards
`BOUNDS_NO_SLOT_GUARD` / `BOUNDS_NO_CHILD_GUARD` keep the old behaviour; by default a repeat
slot destroy and a repeat child destroy are skipped so the next long session can survive long
enough to log the first one.

### Loading-screen hang after a mission retry: a LOD node released twice (2026-11-25)

At 2x, about 98 minutes in, a failed-mission retry hung the loading screen: the guest main thread
spun at 100% while rendering and audio went on. The log has two bounds-store bad frees
(`0x82643DD0` path), then the `sub_828DC5A0` guard's `chain stop obj=0xA4428290 entry=0
head=0x126 length=9 repeat=0x0`, then no more file reads. perf (user-only, `--user-callchains`,
resolved through a `--symfs` copy of the replaced binary) put the main thread in `sub_828D9DF0`
→ `sub_828CBED8` → `sub_828CBC60`: a third walker of the same chain, guarded by neither #17 nor
#22.

The node pool of that manager: 8-byte nodes `{ u16 next, u32 object|flags }` at `+112`, a stack
of free 16-bit indices at `+116`, capacity `+38`, stack top `+42` (`stack[top..capacity)` are
free). `sub_828DF0B8` pops (`stack[top++]`, the index goes to entity `+8`), `sub_828D99B8` pushes
one index, `sub_828DC350` a batch (after a call through manager `+148`); all three take the
critical section at `0x8312F198`. The dumped chain was `0x126 → 0x4CF → 0x9B2 → 0x274 → 0x751 →
0x885 → 0 → 0x260 → 0x31A → 0`: nodes `0`, `0x260`, `0x31A` have object 0 and loop, and `0x885`
still links to the freed node `0`. A node released twice sits twice on the stack, is handed to
two chains, and the walkers (about 18 functions read `+112` and stop only at `0xFFFF`) never
finish. #17's hang (node 0 pointing at itself, object `0xA4428250`) is the same corruption.

`src/patches/gta4_lod_nodes.cpp` wraps both release functions: under the pool lock it reads the
free part of the stack and drops an index that is already free, logging `node ... released while
already free` with the caller stack (`DRAWDIST_NO_NODE_GUARD` logs only). `sub_828D9DF0` gets the
seen-index stop of the other walkers (`entity chain stop`, returns -1 as at the end of the chain).
The first logged repeat names the caller that releases twice; that is the next thing to fix.

A second freeze (2026-11-25 15:14, main e825ee1 without the pool guard; radio and engine sound
kept going, no frame after swap 102898) had the main thread in `sub_828DC4F8` (81% of samples).
It unlinks node r5 from slot r4's chain (64-byte slots at manager `+132`, first index at `+26`,
count byte at `+25`; called from `sub_828DEBA0` and `sub_828DF390`) and walks until the next
index is r5, without stopping at `0xFFFF` or a repeat, so a node missing from the chain spins.
The wrapper walks the chain under the pool lock first and skips the unlink when r5 is not in it
(`unlink stop: node ... not in slot ...` with end/repeat/out of range and the caller stack).
The only skipped null call in that log came just before the freeze: `lr=0x828E4584` calls a
functor copied from `obj+576 +72`, the member earlier sessions logged as freed (`0xDDDDDDDD` at
`+576`); possibly the use-after-free that leaves the chains inconsistent.

The tracking behind those logs (frees in the `0xA4E00000`-`0xA5000000` pool with their caller,
the last 16 `0xDD` memsets, frees of the `0x82F9F230` singleton, appended to `crash-571f5a.ndjson`)
was removed on 2026-12-05 (issue #92): it ran in every build, prod included, and wrote to fixed
paths. f67fcf9, 9ca0617 and 978db84 have it, to bring back if the use-after-free returns. The fixes
from that work stay: the skipped calls outside the executable, the skipped free with a bad heap
header (`sub_827DA068`), the clamped list counts (`sub_828E29E8`) and the dropped index binding.

## Camera look input and 1:1 look (2026-11-25, issue #26)

- **Pad path.** `rage::ioPad::Update` (`0x828690C8`) keeps the top byte of each stick axis
  (`>>8, +128`) at `ioPad+12..15` (pads at `0x83127890`, 56 bytes). `rage::ioMapper::Update`
  (`0x82863E68`) maps pad, keyboard and RAGE mouse-delta sources to 8-bit `ioValue`s.
- **Look axes.** The cameras get the player's controls (`0x82ACC138`, 4220 bytes) through
  `0x82326678`; `0x821EECE0` / `0x821EED38` return the look X / Y `ioValue`. `0x821EE5C8` turns one
  into an int in -128..128 (`(v - 127.5) / 127.5`, clamp, 0.25 per-axis deadzone via `0x8285DBE8`,
  `x128`); `0x821EE678` applies invert look. 14 call sites in about 10 camera functions.
- **CCamFollowPed** (on foot; vtable `0x8202445C`, update `sub_824F7F40`, camera in r31):
  - `sub_824F13E0` writes the look axes as floats (X negated). Yaw rate = `x|x| * 3.06e-6`
    (`0x820244B0`), pitch rate = `y|y| * 1.84e-6`.
  - Pitch `+772`, heading `+776` (wrapped to +-pi by `sub_82326498`), heading / pitch velocity
    `+780` / `+784`. Velocity = lerp(velocity, target rate) clamped to +-`[tuning+36]`, then
    `angle += velocity * dt`. Pitch limits: f19 (max, `[tuning+52]`) / f24 (min, `-[tuning+56]`),
    -1.484..1.047 on foot.
  - Heading target rate `f29 = (desired - heading) / dt` (`0x824F857C`): desired is the heading
    from the camera's last position to the ped, swung behind a moving ped by `sub_824F41E8`
    (whenever the gap is under 2.97 rad). The stick's rate is added on top. This is a chase
    camera: while the ped walks it turns the camera after him, against the stick too.
  - The desired pitch for the next frame is f31 at `0x824F8928`; the direction at `+64` (and the
    position) is built from it and the heading right after.
- **1:1 look** (`patches/gta4_camera_look.cpp`, `hid::AddLookDelta`): at `0x824F8928` the look
  delta is added to `+776`, `+772` and f31 (clamped to f24..f19). For 2 s after look input f29 is
  zeroed, so the camera orbits the ped at the heading it was given. Measured headless:
  `AUTOLOOK` of exactly 2pi returns the heading to the same value (6 digits); +0.5 / -1.0 rad of
  pitch move it by exactly that; stick and look delta add up; a 1 rad turn while walking stays
  (0.02 rad of leftover velocity from the frame before). Without f31, pitch settled at a balance
  point (~+0.045 of +0.5); without the f29 hold, walking undid 0.95 of a 1 rad turn.
- **CCamAimWeapon** (aiming; look input `sub_82501D88`, camera in r31): pitch `+504`, heading `+508`,
  velocities `+512` / `+516` with an acceleration ramp `+520`. At `0x82502158` both are final; when
  locked on (r28) the camera aims at the target and the look delta is left out. 2pi while aiming
  returns the heading exactly, pitch +0.4 / -0.8 exact.
- **Not done yet:** sniper / first person (`CCamFpsWeapon`, `sub_824F8D60`), vehicles
  (`CCamFollowVehicle`, `sub_824EFC80`), the other cameras (they get the mouse as look-stick
  deflection, see below); native gyro (SDL sensor events into the same `hid::AddLookDelta`).

## Player actions and keyboard / mouse controls (2026-11-25, issue #6)

- **CControl** (player 0 at `0x82ACC138`, four of 4220 bytes each): one 12-byte `ioValue` per action at
  `+2328 + 12 * index`, the index being the `INPUT_*` order (names: 44-byte records from
  `0x82A233A0`; `src/patches/gta4_actions.inl` lists them). `+3412` is the pad index, `+4200` the
  time of the last input.
- **Setup** `sub_821ED1D0` reads `prefs[PREF_CONTROL_CONFIG]` (`0x82BEC664`; PREF_* ids are the
  name table's values minus one) and calls `rage::ioMapper::Map` (`0x82863C28`: mapper, type,
  pad<<24 | code, ioValue*) for four 776-byte mappers at `+0 / +776 / +1552 / +3416` (64 entries
  each, no bounds check). Types: 6 pad button (ioPad bits: A 64, B 32, X 128, Y 16, LB 4, RB 8,
  LT 1, RT 2, Back 256, Start 2048, LS 512, RS 1024, d-pad up 4096 / down 16384 / left 32768 /
  right 8192), 8 trigger (10 LT, 11 RT), 9 stick axis (0 LX, 1 LY, 2 RX, 3 RY). Each stick axis
  feeds both halves of its action pair (`MOVE_LEFT` and `MOVE_RIGHT`); the getters use the first
  while it points negative (left / up), else the second.
- **Update** `sub_821EEA40`: the four `ioMapper::Update` (`0x82863E68`), the first three skipped
  while the pause menu is open (byte `0x82BEC860`, what `IS_PAUSE_MENU_ACTIVE` returns), then a
  loop that stamps `+4200` when any action is active.
- **ioValue**: `+0` XOR mask, `+2` current, `+3` previous, `+4` / `+8` history slot / buffer. The
  game reads `current ^ mask` (`sub_821EE5C8`: buttons 0..255, axes 127.5 at rest); a mapper source
  replaces the current value when it is further from rest.
- **Keyboard and mouse** (`patches/gta4_controls.cpp`): a mid-asm hook at `0x821EEB20` (after the
  mappers) merges the `[KeyboardMouse]` bindings into the actions of the control on pad 0 the same
  way, so they work next to the pad and the controller layout does not change them (checked with
  Classic). In the pause menu only the frontend actions; the menu's X / Y / tab / trigger actions
  only in the pause menu. Mouse wheel notches are one-update presses. The mouse is captured in
  gameplay outside the pause menu; cameras without a 1:1 hook get it as look-stick deflection.
- **Phone**: raising `PHONE_TAKE_OUT` (21), alone or with `FRONTEND_UP` (65), does not bring the
  phone out (measured headless with `AUTOKEY`); the pad's d-pad up does. So the phone keys also
  hold d-pad up / down in the pad state `XamInputGetState` returns (`GTA4Controls::PadButtons`).
- **Menu**: mouse sensitivity and invert are rows of Pause > Game > PC settings (on the Controls
  tab they ran into the controller diagram).
- **Mouse pacing**: mouse motion only arrives when the main thread pumps SDL events. Pumped at most
  every 16 ms, 13 of 838 frames at 60 fps got no turn and the per-frame turn varied +-17 %
  (`MOUSE_SIM`), seen as steps next to the stick, which is sampled every frame (worse at higher frame
  limits). `XamInputGetState` (once per frame) now pumps on every call: 0 frames without a turn,
  +-2.6 %.

## Native gyro aim (2026-11-26, issue #26)

- **Sensors**: SDL 3.4.20 reports the gyro of the DualSense / DualShock 4 (HIDAPI) and the Steam
  Controller 2026 (`SDL_hidapi_steam_triton.c`) as `SDL_EVENT_GAMEPAD_SENSOR_UPDATE` (rad/s; x right,
  y up, z towards the player; sensor timestamp in ns). With Steam Input on for the game, Steam owns
  the controller and the game sees a virtual pad without one.
- **Path** (`hid/gyro.cpp`): only while `[Gyro] GyroAim`, only the active controller's samples,
  integrated by sensor timestamp; bias learned while the rate stays under 0.04 rad/s for 0.5 s;
  rates under 0.01 rad/s scaled down; "Player" space (turn around the world's vertical from the
  low-passed accelerometer, the controller's own yaw / roll counting up to 1.41x) or "Yaw". The
  result goes to `hid::AddGyroDelta`, which only the aiming cameras take (`CCamAimWeapon`,
  `CCamFpsWeapon`), so nothing else moves. Two sample sources at once (a connected controller and
  `GYRO_SIM`) mixed two sensor clocks and doubled the turn; the simulation now replaces them.
- **CCamFpsWeapon** (sniper scope / first-person aim; update `sub_824F8D60`, camera in r31): pitch
  `+324`, heading `+328` (wrapped), velocities `+332` / `+336`; r26 points at the limits, applied as
  `max(min(x, max), min)` with max / min at `+8` / `+12` (pitch) and `+16` / `+20` (heading). Both
  are final at `0x824F92E8`, before the heading is applied to the ped.
- **Scope zoom** (`CCamFpsWeapon`): the field of view is at `+96` (degrees). The scope opens at
  r26 `+24` (45); the zoom input multiplies or divides it, clamped to `+28` (5, sniper rifle) or
  `+32` (7.5, when `sub_826745D8`). The game scales the stick's turn rate by it linearly; the hook
  scales the mouse / gyro delta by `tan(fov / 2) / tan(45 / 2)`, so the same mouse motion moves the
  same distance on screen at every zoom (0.105 at 5 degrees). Measured headless with `AUTOLOOK`
  0.3 rad/s: 0.0050 rad per frame at 45 degrees, 0.00052 at 5 degrees, following the zoom both ways.
- **Stick speed while gyro aiming**: the aiming cameras' stick turn is slow (it is meant for whole
  aiming with the stick). With gyro aim on, the hooks scale the game's own turn since their last
  update by `[Gyro] GyroStickSpeed` (3): measured 0.544 rad without, 1.6 rad with, same stick replay.
- **Measured headless** (`GYRO_SIM=1,0`, sensitivity 5 = 1.5x): 8.977 rad over 5.98 s of aiming
  (1.50 rad/s); on foot no turn; PC settings shows all 11 rows.


## Mirrors: user clip plane (2026-11-26, issue #28)

- **Symptom:** the mirror in the left room of Playboy X's penthouse showed grey noise; Niko only
  appeared, blurred, past some edges.
- **Path:** at the start of the frame the game renders the reflection with a mirrored camera into a
  320x180 4x MSAA target (EDRAM 0xB8, 7e3, ~500 forward-shaded `gta_*/9` and `gta_ped/4` draws),
  resolved to `0x193F9000` (the same address the post-processing chain resolves its 640x360
  downsample to later in the frame). `mirror/1` draws the mirror quad and samples it in screen space
  (x flipped, 2x2 box).
- **Cause:** every reflection draw has `PA_CL_CLIP_CNTL` UCP_ENA_0 set: user clip plane 0
  (`PA_CL_UCP_0_X..W`, registers 0x2388-0x238B, clip space) is the mirror's plane. The bridge
  ignored it, so the mirrored camera, which sits behind the wall, drew the wall itself: the mirror
  showed the wall's brick texture, and the room only where the wall did not cover it.
- **Fix:** the bridge passes plane 0 to the shared constants the recompiled vertex shaders already
  use (`output.clipDistance = dot(oPos, g_ClipPlane)`, as Xenia does). Only plane 0 is emulated; a
  draw with other planes logs `user clip planes ... enabled` (none seen so far).
  `XENOS_NO_CLIP_PLANES` restores the old behaviour.
- **Streaks at higher scales:** `mirror/1` blurs the reflection with 4 taps one guest texel apart
  (`tfetch` offsets (0,0) (1,0) (0,1) (1,1), scaled by `g_FetchScale`). On the console that is a
  bilinear tent over a 320x180 image; on a k-times larger resolve it is 4 sharp copies of every
  edge k host texels apart (user report at 3x: lines crossing out of bright parts; Xenia's trace of
  the same view, `545407F2_7704.xtr`, resolve 0x06412000, is a plain soft blur). Surfaces whose last
  color draw had a user clip plane are now resolved into a guest-resolution texture, each texel the
  average of its k x k block (as the console's 4x MSAA resolve averages its samples), for integer
  scales 2-4; 1.5 keeps the scaled copy. `XENOS_REFLECTION_SCALED` keeps the scaled texture (A/B).
- **Test:** `test/replays/mirror.txt` with the penthouse save (Playboy X's penthouse after his
  mission, SGTA403), `CAPTURE_AT=12`: the mirror shows the room (red wall, window, floor) instead
  of grey bricks. `walk-out2` renders the same frame as before (no draw there enables a plane).

## Objects missing after camera turns: the streaming budget (2026-11-26, issue #32)

User report: close objects show up late or in stages after the camera turns; at the balcony at the
end of "Portrait of a Killer" (save SGTA403, `test/replays/balcony-box.txt`) the big green box is
missing for several frames after looking away and back, every time.

- `XENOS_DRAW_DIFF` on the replay: every swing back has one frame with ~2200 new indexed draws and
  ~1450 gone (the switch of the view), then batches the guest issues over ~50 frames (~0.75 s).
  The bridge drops none of them (no unknown shaders, layouts, streams). Many batches use vertex
  buffers never seen before in the run and ~150 textures are uploaded new per swing (3003 in
  ~75 s): the game freed the models and streamed them in again at new addresses. File reads are
  not the bottleneck (~440 reads/s, ~5-8 MB/s, 2.6 ms of reading per second), the same map
  archives (`manhat05.img`, `nj_01.img`, `manhat12.img`) are read again and again.
- The heaps: `sub_8218C088` (static init) creates a buddy allocator at `0x82AA18A8` over a 272 MB
  physical block (`0x11000000`, `MmAllocatePhysicalMemoryEx` from `0x8218C13C`), 8 KB blocks,
  34816 nodes of 6 bytes (`sub_827D9108`: +4 base, +8 node array, +12 size, +16 block size, +20
  the buddy tree with 16-bit node indices). Vtable `0x82074AB4`: Allocate `sub_827D9180`, Free
  `sub_827D9248`, used / available / largest free `sub_827D92E8` / `9320` / `9358`. The other big
  physical blocks: 96 MB from `sub_827DAB90` and ~80 MB of D3D allocations; 449 MB of the 512 MB
  are in use after loading.
- The budget: `sub_821A8060` reads `platform:/stream.ini` (keys `virtual`, `physical`,
  `virtual_optimised`, `physical_optimised` in KB; the `_optimised` ones win) and stores
  min(value, heap capacity) through `sub_824DF6F8` / `sub_824DF780` in the streaming engine
  `0x82A2EEB4` at +32 (virtual: 0, unlimited) and +44 (physical: 226832 KB = 221 MB). With it the
  heap levels off at 243 of 272 MB (221 MB streamed, ~22 MB other users) and never fails an
  allocation: the game evicts to stay under the budget, so out-of-view models go first.
- `[Graphics] StreamingMemory = 1` (default) grew the heap by 40 MB at creation (the block, the
  node array and the node count) and raised the budget by 56 MB (277 MB); physical use goes to
  489 of 512 MB. `2` grew it by 52 MB (324 MB heap, 289 MB budget, 501 of 512 MB physical); the
  balcony only needs ~270 MB, so 2 is for denser places. Since issue #63 the +52 MB sizes are
  always used and the setting (Pause > Game > PC settings, "Streaming memory") is gone: the limit
  is the guest's 512 MB of physical memory, not the host's, and nothing went wrong with it. On the balcony replay, swings after the first visit have ~75-105 draws one frame
  after the switch instead of ~600 over ~50 frames, no texture uploads (0 on 9 of 11 swings, was
  ~150), streaming 0.5 MB/s instead of 5.4; the heap peaks at 270 of 312 MB. A budget of 245 MB in
  the console's heap did nearly as well but left the heap's other users 5 MB.
- In the user's play test level 1 removed the pop-in on camera turns entirely. Buildings and road
  pieces drawn late while driving were not improved by the budget or the draw distance: that is
  a separate issue.
- Physical memory cannot simply grow past 512 MB: GPU addresses are 29 bits (fetch constants mask
  `0x1FFFF000`). More headroom would need the 96 MB block or the D3D allocations shrunk.
- `KeWaitForSingleObject` returned `STATUS_SUCCESS` for timed-out waits; it now returns the wait
  status (`KEWAIT_TIMEOUT_SUCCESS`: old). Only the GPU poll thread's 30 ms waits time out in these
  replays, so this was not the cause.

## Buildings drawn late while driving: alpha-to-mask fade (2026-11-26, issue #34)

User report: while driving, buildings show early but flat ("half shaded"), and turn into the detailed
facade piece by piece ("the shape grows") only when close. Xenia fades them in smoothly far away.
Neither `[Graphics] StreamingMemory` (since removed, issue #63) nor the draw distance setting helped; doubling the IDE distances
of the building files (`DRAW_DIST_SCALE=2,/maps/`) clearly did.

Streaming was not the cause (each step measured on drives with the switches in `docs/debugging.md`):
- `THREAD_LOG`: no game thread is CPU-bound; the reader thread (`sub_827DE858`) waits ~35 ms at a
  time for work.
- `STREAM_TRACE`: a request goes from queued to usable in ~17 ms (one frame). Pipeline:
  `sub_827DEAF8` builds a 1556-byte request (handle, up to 128 chunks, callback, argument) ->
  `sub_827DE7B0` puts it in the reader's ring of 16 at `0x83101BA0` -> `sub_827DE1C0` reads and runs
  the callback (`sub_82642308` signals the event at argument +12) -> the main thread's
  `sub_826430B0` takes finished entries off the engine's ring of 8 in order through `sub_82642F28`,
  within 8 ms per frame (timebase 49.875 MHz; `sub_82643000` drains the ring polling with Sleep(10)).
- The range test `sub_824E1F48` (through `0x820F8078`) requests an entity's model within entity +80
  plus 20 m of the camera; entity +80 is the model's IDE distance (model info +44, model infos at
  `0x82AAD8D0`). The entity worker `sub_82221530(first, last, scene)` scales it by scene +2340, set by
  `sub_8222AF80` to +2276 x `0x82A2BDA4` = 1.0. The IDE distances parse as authored (MANHAT05: p50
  110 m). Detailed entities exist at 2-3x their distance (their placement data is early).

The cause is the fade. GTA IV fades buildings in and out across a distance band through the pixel
shader's alpha: `globalScalars.x` (PS c39.x) times the texture alpha, with
`globalDeferredAlphaEnable` (b1) and RB_COLORCONTROL alpha-to-mask. Draws stay partly faded for
hundreds of frames while the camera is in the band. The 360 turns alpha into sample coverage with a
dither, so a building at fade 0.3 covers 30% of its pixels evenly: a smooth, complete fade. The
bridge emulated alpha-to-mask as an alpha test at 0.5, so a fading building was cut to the pixels
where fade x texture alpha >= 0.5 (patches over the low-detail model) for the whole band, and looked
complete only when the fade reached 1, i.e. close.

Fix: draws with alpha-to-mask whose PS c39.x is below 1 pass the threshold -1, and XenosRecomp's
alpha test turns a negative threshold into an ordered 4x4 dither on the guest pixel grid
(`input.iPos.xy * g_PixelPositionScale`). Opaque alpha-to-mask draws (foliage, fences) keep the 0.5
cut: without MSAA a dither shows as dots on their edges. `XENOS_A2M_THRESHOLD` restores the old test.
The 360's own per-quad offsets (RB_COLORCONTROL bits 24-31) are not used.


## Edge anti-aliasing: the game's own, fed from depth (2026-11-26)

- **How the console does it.** The G-buffer pass is drawn with 2x MSAA. Each tile's RT0 is resolved
  twice, one sample each, and `deferred_lighting/62` (`PS_AAMergeFragments`) compares sample 1 with
  sample 0 and with sample 0 averaged with four neighbour taps. A pixel whose samples differ is on
  a geometry edge; the neighbour sample 1 is closest to is across it. The code goes into G-buffer 2
  alpha as code/255: bit 0 up, 1 right, 2 down, 3 left. Only RT2 alpha is written (see "Fixed:
  draws writing only MRT 1-3 were dropped").
- **Who reads it.** The final composites `rage_postfx/12`-`19` (all variants alike) fetch gb2.w in
  slot 0 and decode it with thresholds 2, 4, 8 on code*256: the highest set bit picks one of the
  HDR taps (slot 2) at (-0.5,-1.5), (1.5,-0.5), (0.5,1.5), (-1.5,0.5) texels, blended 50/50 with
  the pixel. Slot 1 is the scene depth (DOF), slots 3 and 4 bloom and adapted luminance. The HDR
  fetch offsets in those shaders are only these four taps.
- **Why it was off.** Host surfaces have one sample: both "samples" are the same, no pixel is an
  edge, gb2.w is 0 everywhere and the composite never blends.
- **Now.** Before each composite draw the bridge runs `xenos_edge_codes_ps` into the slot 0 texture
  (alpha only), from the depth in slot 1. Depth is affine in 1/z on a plane, so its second
  difference across a pixel is ~0 inside a surface; above 0.05 of the pixel's 1/z it is an edge,
  flagged towards the neighbour that differs most. GTA IV's depth is reversed (far = 0): with the
  far = 1 assumption only 24 pixels were flagged in the corridor frame, reversed 0.4% (silhouettes,
  door frame, peds, foliage); outside (walk-rot4 end) ~2%, mostly silhouettes, wires and towers.
  0.02 flags about the same (2.1%). Creases with continuous depth are not flagged (MSAA would).
- **Taps in host texels.** The composite's taps were multiplied by the resolution scale
  (`g_FetchScale`, made for blur kernels), so at 3x the edge pixel blended with one 4.5 host pixels
  away. The draw marks slot 2 `hostTexelOffsetSlots`: `g_FetchScale(2)` is 1 for that draw.
- **Cost:** one fullscreen pass, five depth loads per pixel. `[Graphics] EdgeAntiAliasing`
  (default on), live file `edge_aa`, `RELIBERTY_XENOS_EDGE_THRESHOLD`,
  `RELIBERTY_XENOS_EDGE_STANDARD_DEPTH`.
- **What it does not fix.** It softens geometric edges like the console's 2x MSAA did; sub-pixel
  geometry, specular and alpha-tested shimmer while moving need temporal AA.

## Loading screen hang after a Bink movie: mutants (2026-11-26, issue #38)

- **Symptom.** After ~25 min of play the game sat on the loading screen (title animation running,
  39 draws a frame, 60 fps swaps) and never finished. The log shows the game opening
  `xbox360\movies\burgershot_nosound.bik` (a TV/screen video), an `ExCreateThread` with entry
  `0x82A074F0`, two `NtCreateMutant` stubs and one `NtWaitForSingleObjectEx` on handle 0 from
  `WaitForSingleObjectEx` (`sub_829A9738`, caller `0x829A9770`). `NtReleaseMutant` is never called.
- **The RAD/Bink thread pool** (`sub_82A07598` creates it on the first `.bik` of a session, so
  earlier loads never touched it). Pool object: +0 state (1 run, 3 quit, 4 "someone wants the
  lock"), +4 period ms, +8 quit event, +12 thread, +20 pool mutex, +24 work list; work items
  (`sub_82A076E8`) get their own mutex at +4. The worker (`sub_82A074F0`) waits for the quit event
  with the period as timeout, then locks the pool mutex, runs the work list while state is 1 and
  unlocks. The game side sets state 4, locks the pool mutex, sets state 1 and unlocks
  (`sub_82A07A78`, `sub_82A07B30`) to add or remove work.
- **Cause.** `NtCreateMutant(PHANDLE, POBJECT_ATTRIBUTES, BOOLEAN InitialOwner)` was a stub
  returning success without writing the handle, so `CreateMutexA` (`sub_829A2468`) returned
  whatever was in its stack slot. One mutex came out as 0 (the logged wait, which fails), the
  other as stack residue. Kernel handles are guest addresses of live objects, so residue can be a
  real, unrelated object; there is no "not a kernel object" log for it, the INFINITE wait just
  sleeps. Only one failed wait and no release in the whole session means the worker never finished
  its first loop, and the loader blocked locking the same pool mutex.
- **Fix.** `Mutant` kernel object (`src/kernel/imports.cpp`): owner guest thread id and recursion
  count; a wait acquires (recursively for the owner), `NtReleaseMutant` releases with the previous
  count, or returns `STATUS_MUTANT_NOT_OWNED` for other threads. Waits go through the same paths as
  events and semaphores (`Wait(0)` polling in `NtWaitForMultipleObjectsEx`, the kernel signal
  futex for finite timeouts). The old stub also had the Win32 argument list (an extra
  `DesiredAccess`), so the initial owner came from the wrong register.

## Sun shadow filtering (2026-11-26)

- **Symptom (4K):** pixelated, flickering sun shadows, worst on thin casters (tree crowns, wires,
  the el-train lattice).
- **Why:** the sun map stays 1280x1280 at every scale (issue #3), so one map texel covers many
  4K pixels. The sun passes (`deferred_lighting/21` dry, `/22` wet) take 4 point samples on a
  per-pixel rotated pattern and compare each against the receiver (`rA.xyzw >= rD.wwww`, 1 = lit),
  so a pixel gets one of five shades and edges are texel steps with dither grain. Thin casters
  cover a map texel or not, and switch on and off as the map follows the camera.
- **Fix:** XenosRecomp rewrites that pattern (`patchShadowCompares` in its `main.cpp`): the four
  `gShadowZSamplerDir` fetches only keep their coordinates, and the vector compare becomes four
  `SHADOW_PCF` calls (`shader_common.h`): each compares the four texels around the tap and blends
  the results bilinearly. The coordinates are overwritten before the compare in `/21` and the
  reference is computed after the fetches in `/22`, hence the deferred calls. The same pattern is in
  55 shaders: both sun passes and the forward-lit ones (glass, peds, hair, wires, water, ...),
  which all get it. Shaders that use the sampler differently are left alone.
- **Switches:** `g_ShadowFilter` / `g_ShadowBias` (shared constants 404 and 408) from
  `[Graphics] ShadowFiltering` (default on); live files `shadow_filter` and `shadow_bias`. Off is
  the game's point compare.
- **Checked** (laptop, headless): `walk-rot4` end at 2x, A/B in one run: the dithered sawtooth
  edges become smooth gradients, the lattice shadows are cleaner, no acne on lit surfaces with
  bias 0. `car-reflection` at 3x renders, but the parked car is in the el-train's shade there, so
  issue #3's roof check is still open. GPU time at 2x: 59.0 ms on, 59.2-59.3 ms off (laptop iGPU,
  within noise).
- **Not done: a larger map.** `RELIBERTY_XENOS_SHADOW_MAP_SCALED=1` at 3x draws the casters into a
  3840x3840 map: GPU time on the laptop went from 80 to 134 ms per frame (replays desync at that
  rate). A 2x map at 3x render scale would need the shadow surface at its own scale (the resolve's
  point downsample only handles integer ratios).
- **Crawl while moving: stabilization tried and removed** (commits d951027, 6f2f1ca; removed in
  the PR that added the filtering). Edges still crawl when the camera moves, as on the console.
  - Cause: the game centres the sun map exactly on the camera, unsnapped (traced
    `deferred_lighting/21`'s gShadowMatrix, c60-c63, `s = p.x * row0 + p.y * row1 + p.z * row2 +
    row3`: the camera is at light space (0, 0, -256) every frame), and turns it with the sun
    (~2.6e-5 every second frame; around the world origin ~1000 units away that alone moves the
    translation ~2 texels per frame). The rotation does not follow the camera. Map coordinate
    `0.5 + 0.5 * k * s.xy / (k * max(|s.x|, |s.y|) + 2)`, k = gShadowParam0123.z (0.125): a texel
    is 4 / (1280 k) = 2.5 cm at the centre, k / (k * |s| + 2)^2 further out (6.6 cm at 10 m).
  - Every shader using gShadowMatrix has it at c60 (127 vertex shaders: the casters, e.g.
    `shadowzdir` `VS_WarpDepth[Skin]`; 191 pixel shaders: the readers), so a host-side
    substitute is consistent. Tried: XenosRecomp tagged them (a shader trait), and the bridge
    replaced block 15 with a stabilized matrix: rotation held until it drifted by 0.005, translation
    snapped. One result per game matrix, cached, so casters and readers agreed; shadows stayed in
    place.
  - Snapping to whole centre texels barely helped: the warp makes far texels bigger, so a 2.5 cm
    move still shifts distant content by ~0.4 of its texels.
  - Moving the centre (and depth offset) in 2 m steps with hysteresis made the map bit-identical
    while walking (sun map dumped 0.3 s apart: 99.9 % vs 34 %; idle 98 % vs 42 %), but in game
    shadows then updated in visible steps, at a different rate than the rest of the frame, and some
    jumped at each step. The user preferred the crawl. A temporal filter of the shadow term would
    be the way to calm it without steps.

## Frame rate: locked to 60 (2026-11-27)

The game presents on vblank, and the emulated vblank (`VblankThread`, `gpu/command_processor.cpp`)
is 60 Hz, so 60 fps is the ceiling; the frame limit offers 30 and 60 only, and `[Video] FPS` is
clamped to 15-60. A test with the vblank at 120 Hz / 240 Hz ran menus at 120 / 240 but gameplay
at a steady ~70 fps with uneven pacing. `THREAD_LOG` showed why: the audio thread (update
`sub_82893308`) runs a fixed tick, timing its work and sleeping 15 ms minus that (`0x8208B52C` =
15.0f, truncated to whole ms: ~69 ticks a second). The game thread hands it its state through a
3-slot ring (`sub_828A7278`, called from `sub_8221D248` on the thread `sub_8221D858` loops on) and
polls with `Sleep(0)` while the ring is full, so the game cannot run faster than that tick.
Shortening the tick (a midasm hook on its `Sleep` at `0x82893438`, `f1` = elapsed ms) would be
the place to start if more than 60 is ever wanted; audio at a different tick is untested.

## Frame pacing against the display (2026-11-27)

The emulated vblank was a free 60.000 Hz timer and nothing tied it to the display. On a
119.88 Hz TV (KWin) or under gamescope without its limiter, frames slid against the refreshes:
every few seconds some stayed on screen one refresh shorter or longer, a stutter at a steady
60 fps (12-37 of 300 frames in a 5 s window on the HTPC). `gpu/display_sync.cpp` now:

- runs the vblank at the whole number of refreshes nearest 1/60 s (59.94 Hz on 119.88 Hz; a
  display that is not within 1% of a multiple of 60, e.g. 144 Hz, keeps 60.000 Hz). The rate
  comes from the display mode and then from the shown times: gamescope's X11 mode is not exact;
- times every present with `vkWaitForPresentKHR` (a watcher thread polls with timeout 0) and
  keeps the refresh phase; the vblank is locked just after the release point;
- presents from a present thread (`video.cpp`, `PresentThread`) once the frame's fence has
  signalled, at a release point (a refresh + 1 ms) a whole frame after the previous present.
  Releasing before the GPU was done made frames show a refresh late whenever the GPU took longer
  than the time left: at 4K (GPU 10.5 ms, up to 13) pairs of 1- and 3-refresh frames while
  driving. A late frame takes the next release point and the cadence continues from there (a
  refresh more latency). After 10 s in which every frame was ready more than a refresh before
  its release (the present thread stamps when the GPU finished the next queued frame while it
  holds one), the next vblank comes a refresh later: the game makes its frames a refresh later,
  a refresh less latency, one long frame. Releasing a refresh earlier instead, as at first, only
  queued the frame behind the previous one at 60 Hz, and the slack it measured (from when the
  present thread got to the frame) never showed a backlog;
- keeps the command processor off the releases: it waits only for the GPU (the frame slot's
  fence), as without the thread. Waiting for the previous frame's present before the next frame
  held it up to a refresh per frame, so heavy scenes lost frames main kept (GPU 13.6 ms: 21.3 ms
  frames against 17.3 on main). Render semaphores and the present thread's GPU-done fences are
  per present (3 slots, `NUM_PRESENT_SLOTS`), the fence signalled by an empty submit after the
  frame; at most 2 presents are queued when the next image is acquired, the swap chain gets 2
  images over the surface minimum and the acquire polls (timeout 0) so it never holds the swap
  chain lock while it waits for an image. Headless (60 Hz, GPU 15.5 ms of 16.7): 0-7 late
  frames per 5 s against 7-18, frames 16.7-17.0 ms against 17.1-17.7. `[Video] present thread`
  stats every 300 presents: queue depth, GPU wait, hold, present call.

Under gamescope the shown times are its composite times, spread over ~3 ms and moving when it
adapts its timing, so the phase follows slowly and ignores outliers. Result on the HTPC (4K,
gamescope without limiter): 0-3 of 300 frames off per 5 s, windows where the game itself ran slow
aside; the user found it smooth. The host frame limiter is no longer used at 60 (the vblank does
it). Live file `display_sync` (off | rate | full) and switch `DISPLAY_SYNC_LOG` in
`docs/debugging.md`.

### Windows without present wait: vblank events (2026-12-05, issue #86)

AMD's Windows driver (RX 9060 XT, 32.0.31044.16) has no `VK_KHR_present_wait`, so none of the
above ran on Windows: the vblank was the free 60.000 Hz timer and presents went straight to a
FIFO swap chain. At 4K 120 Hz at 60 fps (bookmark `2026-12-05 03:44`, in a car, GPU 13.9 ms) the
frames were p50 16.7, p95 ~19.4 ms against a flat 16.67 on Linux.

Without present wait the refreshes now come from the OS: a thread (time-critical priority) calls
`D3DKMTWaitForVerticalBlankEvent` (gdi32, resolved at run time; the adapter and vidpn source
opened with `D3DKMTOpenAdapterFromGdiDisplayName` from the window's monitor, reopened when the
window moves to another display or a wait fails) and feeds each vblank time to the refresh
measurement and the phase filter that the shown times feed with present wait. The present thread
then runs as with present wait (release points, slack, vblank delay). The phase is the vblank
itself rather than a shown time; with the release 1 ms after it, the frame flips (or DWM
composites it) at the next refresh. There are no shown times, so the 5 s summary counts the
refreshes between releases (`released for 0/1/2/3/4+ refreshes`, `phase ... (vblank events)`).
The release hold and the vblank thread sleep on a high resolution waitable timer on Windows:
`Sleep` and the standard library's sleeps wake on the 1 ms tick (`timeBeginPeriod(1)`) at best.

Result on the real Windows host at that bookmark: frames p50 16.7, p95 16.9-17.0, p99 17.1-17.3
(GPU 13.8-14.1 ms); 298-300 of 300 frames released 2 refreshes apart per 5 s, late ones only
on loads and streaming hitches. The vblank events measured 119.998 Hz; the phase drifts slowly
(~0.05 ms per 5 s) and the filter follows it.

## Script commands from the host (2026-11-28, issue #51)

Mission scripts drive the game through named commands, and the host can call them the same way
(`src/patches/gta4_script_commands.cpp`):

- **Registration.** At startup `sub_827D6C90(name, handler)` registers the game commands and
  `sub_827D76F8` the VM's own (`WAIT` and the like). Both hash the name with `sub_827D8498`
  (joaat over the lower-cased name, `\` as `/`, a leading `"` quotes up to the next one, results
  0 and 1 become 2 and 3) and insert `{ hash, handler }` into the table at `0x830F4FE0` with
  `sub_827D7F48(table, hash, handler)`. 2764 commands are registered. The names are strings in
  the image, so the table can also be read statically.
- **Calls.** A handler gets one argument, the call context: `+0` pointer to the return value,
  `+4` argument count, `+8` pointer to the arguments, 4 bytes each (ints, floats, handles;
  out parameters and strings are guest pointers). `GET_CHAR_COORDINATES(ped, &x, &y, &z)` and
  `GET_PLAYER_CHAR(index, &ped)` return through out parameters.
- **Where.** Commands change the world, so they run on the game thread while a script runs.
  `WAIT` (handler `0x827D4F00`) reads the running script thread from `0x830F4FBC`, and every
  script calls it once per update. Our commands run from that handler, before the wait itself.
  The call's guest memory comes from the guest stack.
- **Teleports and streaming.** `SET_CHAR_COORDINATES` moves the ped at once. A target whose
  collision isn't loaded drops it through the map: z = 0 outside Niko's apartment put him at
  z = -64 a few seconds later.
- Time and weather: `FORCE_TIME_OF_DAY h m` and `FORCE_WEATHER_NOW <n>` take effect on the next
  frame (`GET_TIME_OF_DAY` and `GET_CURRENT_WEATHER` read them back).

- **Teleports and streaming, measured.** Moving the player, then calling `LOAD_SCENE x y z`, works
  as the game's scripts do it: on islands far away the player stands on the street once it's
  loaded (named places in `test/locations.txt`). The models can still be loading a few seconds
  later (a dark view in some spots).
- **Ground height.** `GET_GROUND_Z_FOR_3D_COORD x y start &z` (returns 1 on a hit) finds nothing in
  the update right after `LOAD_SCENE`; the collision arrives a few updates later.
  Starting from 200 it found a roof at 165 (-100, 0) and the ground at 10 (2100, 500). At
  (0, 600) no start from 25-200 found anything within 15 s, yet the player landed at z 2.7-14.6
  there (a dark view, "Nickel St"); `FREEZE_CHAR_POSITION` didn't always hold the player up
  meanwhile. Not explained yet.
- **Clock and weather.** `FORCE_TIME_OF_DAY` holds the clock until `RELEASE_TIME_OF_DAY`;
  `SET_TIME_OF_DAY` lets it run on (a game minute is 2 s). `FORCE_WEATHER_NOW` holds the weather
  until `RELEASE_WEATHER`, which leaves the current weather in place. Weather values: 0
  extrasunny, 1 sunny, 2 sunny_windy, 3 cloudy, 4 rain, 5 drizzle, 6 foggy, 7 lightning.
- The test profile is early in the story: a player put on a locked island gets a wanted level
  (`SET_MAX_WANTED_LEVEL 0` through `script_cmd` prevents it).

- **Setups before replays.** `SETUP=<file>` runs at gameplay start, which is when the first 3D
  frames appear after a save is loaded. While it runs it holds `g_gameplayStartNs` at 0, so the
  input replay, `CAPTURE_AT` and auto-look count from its end. It also idles the pad:
  `AUTOPRESS` taps START until 30 s, the replay would normally overwrite those taps, and without
  this one opened the pause menu. `dukes-night-rain` takes 5 s: 1.5-2 s for the teleport and
  load, then a 3 s wait.

- **Spawning.** `REQUEST_MODEL` / `HAS_MODEL_LOADED` (a few updates), then
  `CREATE_CAR(model, x, y, z, &car, 1)` or `CREATE_CHAR(type, model, x, y, z, &ped, 1)`.
  Model hashes are the same joaat as the command names (`GET_HASH_KEY "taxi"` = `Hash("taxi")`
  = `0xC703DB5F`). Handles are pool index << 8 | generation byte; the vehicle pool is at
  `*0x82EF5FE0`, and `DOES_VEHICLE_EXIST` compares the byte. `MARK_CAR_AS_NO_LONGER_NEEDED` and
  `MARK_CHAR_AS_NO_LONGER_NEEDED` take a pointer to the handle. After them the game treats the
  entity like traffic: 10 taxis all still existed 5 s later, and none 15 s after the player
  teleported to another island. Cars created at the same point destroyed each other (fire), so
  spawns queued together go side by side. They're created inside whatever script reaches `WAIT`
  first. Releasing them at once means nothing depends on that script living on.

Live files `script_cmd`, `teleport`, `time`, `weather`, `position`, `spawn_car`, `spawn_ped`,
`setup` and switches `SETUP`, `LOCATIONS` in `docs/debugging.md`.

## Cheats menu (2026-12-01, issue #53)

The menu (`src/ui/cheats_menu.cpp`) is drawn with imgui; its actions (`src/patches/gta4_cheats.cpp`)
are script commands run on the game thread as in #51, posted there with `ScriptCommands::Post`
and run at the next `WAIT`. `WAIT` runs once per script per update, many times per frame, so the
menu's per-update work (toggles, ground search, spawns) is throttled to 100-250 ms.

- **imgui over the bridge's frames.** In gameplay the frame is presented from the Xenos
  bridge's surface: `ProcExecuteCommandList` copies `XenosBridge::g_presentSurface` straight to
  the swap chain image (gamma pass). imgui was drawn to `g_backBuffer`, which that path never
  shows, so no overlay (F1 profiler included) appeared in gameplay. With a bridge surface,
  `ProcDrawImGui` now leaves the draw data for `ProcExecuteCommandList`, which records it over
  the swap chain image after the copy, offset by the letterbox. `shot.sh` reads the bridge
  surface, so it doesn't show overlays; `test/desktop/screen.sh` (a compositor screenshot, from a
  `run-headless.sh` run) does.
- **God mode**: `SET_PLAYER_INVINCIBLE`, `SET_CHAR_PROOFS` (bullet, fire, explosion, collision,
  melee) and the health topped up to 200: `SET_CHAR_HEALTH @player 150` read 200 again 1 s
  later, and the player stayed at 200 next to the explosion below.
- **Ammo**: `GET_MAX_AMMO(ped, weapon, &n)` returns 600 for the assault rifle (14);
  `GET_MAX_AMMO_IN_CLIP` 30. Keeping the clip with `SET_AMMO_IN_CLIP` every 100 ms took a clip
  set to 3 back to 30 within 0.5 s. A weapon given in a car is only usable on foot
  (`GET_CURRENT_CHAR_WEAPON` reads 0 in the car).
- **Weapon types** (the scripts' enum; `data/weaponinfo.xml` names them): 1 bat, 2 pool cue,
  3 knife, 4 grenade, 5 molotov, 7 pistol, 9 Desert Eagle, 10 pump shotgun, 11 combat shotgun,
  12 Micro Uzi, 13 MP5, 14 AK-47, 15 M4, 16 sniper rifle, 17 M40A1, 18 rocket launcher.
- **Indestructible cars**: `SET_CAR_CAN_BE_DAMAGED 0`, `SET_CAR_CAN_BE_VISIBLY_DAMAGED 0`,
  `SET_CAN_BURST_CAR_TYRES 0`, `SET_CAR_PROOFS` and `FIX_CAR` below 1000 health: a grenade
  explosion (`ADD_EXPLOSION`, type 0) at the spawned Infernus left it at 1000.
- **Wanted level**: `STORE_WANTED_LEVEL(player, &n)` reads it; raising is `ALTER_WANTED_LEVEL` +
  `APPLY_WANTED_LEVEL_CHANGE_NOW`, lowering needs `CLEAR_WANTED_LEVEL` first. The game's scripts
  set `SET_MAX_WANTED_LEVEL` every update: `GET_MAX_WANTED_LEVEL` read 4 in the first mission,
  and 6 set from the host was 4 again a second later, with the level cut to 4 (so the menu
  offers levels up to that limit). Lock: the maximum set to the locked level and the level set
  again every 100 ms; a lock at 1 kept 1 against `ALTER_WANTED_LEVEL 5`, a lock at 4 kept 4
  through `CLEAR_WANTED_LEVEL`. Never wanted (maximum 0, cleared) kept 0 against
  `ALTER_WANTED_LEVEL 4`; turned off, the game's 2 stuck.
- **View angle.** The on-foot follow camera (CCamFollowPed, `gta4_camera_look.cpp`) keeps its
  heading at +776 and pitch at +772 (radians, world heading). A bookmark saves them; restoring
  writes them, and f31 (the pitch kept for the next frame), for 750 ms after the teleport (the
  camera is placed behind the ped over the next frames), then the existing follow hold keeps
  the ped from pulling the heading back: camera (1.2, -0.15) saved, moved to (-2.0, 0.1), read
  (1.2, -0.15) again 0.5 and 3.5 s after loading. In a car no angle is saved.
- **Missions.** In the test save (the first mission, "Get into Roman's car") a teleport 1.8 km
  away failed the mission: the save's position and time came back a few seconds later. Short
  teleports were kept.
- **Input.** While open, `XamInputGetState` hands the pad (after replays and `AUTOSTICK`) to the
  menu and returns it idle, `GTA4_InjectControls` skips the keyboard and mouse, and the mouse
  leaves relative mode. With the stick held forward the player walked 9 m in 2 s with the menu
  closed and stayed put for 3 s with it open. The closing key or button is still down when the
  menu closes, so input stays blocked for 400 ms after.

## Temporal anti-aliasing on the composite (2026-11-28, issue #47)

- **What the console had.** The G-buffer is drawn with 2x MSAA and `PS_AAMergeFragments` feeds the
  composite's edge blend (see "Edge anti-aliasing"); sub-pixel geometry, specular and alpha-tested
  shimmer while moving were never addressed on the console, and the notes there already concluded
  "need temporal AA".
- **The camera projection is a named constant.** The `.xsh` containers carry the game's own D3DX
  constant tables; XenosRecomp turns them into the translated shaders' constant names
  (`gViewInverse(1)` etc.). A scan of all 1370 `.xsh` (`ctab-scan.py` in the session notes) shows
  `gWorldViewProj` at float4 registers c8-c11 in 467 vertex shaders, and **no other constant is
  ever placed at c8-c11** in any shader (the families without it are exactly the non-camera passes:
  postfx, shadow maps, water). Other named finds: `gWorldView` at c4, `gShadowMatrix` c60-c63,
  `WorldViewProjInverse` (c67/c68, rain emitters), `motionBlurMatrix` at c213 in the motion blur
  composites `rage_postfx/13/15/17/19`, `gDepthViewProjMtx` c222. The rows are the row-vector
  convention: clip = p.x*c8 + p.y*c9 + p.z*c10 + c11 (the scene draw clip-bounds debug log uses the
  same formula).
- **Jitter.** XenosRecomp tags the shaders that have `gWorldViewProj` with the trait bit
  `SHADER_TRAIT_WORLD_VIEW_PROJ` (recorded in the cache entry's spec constant mask like
  HAS_KILL / WRITES_DEPTH, never set as a spec constant). At each draw of such a shader the bridge
  re-stages block 2 from the guest registers and adds the frame's Halton(2,3) offset to clip.xy
  as a multiple of clip.w: in the row-vector convention that is rows[r][0] += ndcJitterX *
  rows[r][3] and rows[r][1] += ndcJitterY * rows[r][3] for all four rows (one guest pixel is
  1/xScale in NDC), amplitude +-1/2 host texel, i.e. 1/(2*scale) guest pixels, so the jitter stays within one
  rendered pixel at every scale. **Two exclusions, both found the hard way** (the first build
  jittered every draw with the constant, and the loading art, menus and HUD danced wildly - the
  user's report, then measured: consecutive frames of the static loading art differ by 42/255 per
  pixel with TAA on, 2.6 with it off):
  - **The transposed formula (fixed 2026-11-28).** The first builds added j * rows[3] to rows[0]
    (the column-vector formula). In the row-vector convention that adds p.x * j * (translation
    row) to the clip position: an error sized by the mesh's object-space coordinates, not a
    sub-pixel shift. The user's 720p clip of the rooftop terrace (still camera) showed it plainly:
    the near floor slab swung by up to ~40 pixels, distant buildings by a few, repeating every 8
    frames (the Halton period), mean frame-to-frame change 10-13/255 with nothing moving. The
    camera-only headless checks missed it because the street scene's meshes are small.
  - Dense-matrix draws only. `gta_im` (the HUD, the phone, the loading spinner and
    art) **reuses the gWorldViewProj slot for a 2D blit**: c8-c10 are a diagonal pixel->NDC scale
    (c8 = (0.0015625, 0, 0, 0) for 1280 wide), c11 the offset (-1, 1, 0, 1) - and those draws
    z-write, so the depth gate alone does not exclude them. The row trick assumes a full matrix
    (the shift is j * w with w from row 3); on the diagonal layout it lands in the scale entries
    and changes the quad's width by +-50 %. A real world-view-projection is dense (the world and
    view parts mix the axes), so draws with all six cross terms zero are left alone - and skipped
    for the reprojection capture too (a blit's "matrix" must not overwrite the scene's).
  - Only what the composite accumulates: draws into the scene's depth surface (the one the last
    accumulated composite reprojected), before this frame's composite, while the composite is
    being accumulated (it was last frame). Anything after the composite (3D markers, HUD) or in a
    frame without one (menus, loading) would vibrate through the Halton pattern forever.
  - Mirror cameras (user clip plane 0) and the paraboloid reflection map (`gta_*/8`: gWorld,
    gWorldView and gViewInverse, no projection at all) draw into their own depth surfaces and
    stay unjittered.
  **Depth-writing or not (fixed 2026-11-28).** The first rule jittered only depth-writing draws;
  overlays that test depth without writing it - decals (`gta_decal_dirt`), emissive screens and
  lamps, glass, hair, sprites, light volumes - stayed put on top of jittered surfaces. A census of
  the unjittered draws (debug views on, see docs/debugging.md) found them; now nothing on the
  scene depth before the composite is left out.
  **The jitter reached each draw one draw late (fixed 2026-11-28).** The bridge flushes the
  device constants (`FlushRenderStateForMainThread`) before the draw's state is worked out, and the
  jitter was written into block 2 after that flush: it went out with the *next* draw, and only if
  the game did not rewrite c8-c11 in between. So the first draw after every matrix change was
  unjittered and the following draws with the same matrix were jittered. Surfaces and their
  overlays landed on different sides of that split and lost or won their depth tests through the
  Halton pattern: the TV in the Algonquin apartment (`gta_emissive` over the `gta_spec/4` set)
  showed its lit, reflective glass instead of the black screen in phases 3 and 7; seen from across
  the room, a dirt decal on the wall behind the two portraits (`gta_decal_dirt`) covered them in
  phases 2 and 6, half of one in phase 4 (the user's "pictures flicker"); the rug border thinned
  in phases 2 and 5. The draws are jittered on the same frame now: a second flush after the
  jitter uploads block 2 with its own draw, and a following draw that must not be jittered gets
  the guest's c8-c11 back. A dev knob found it: `taa_jitter_scale` 20 turns the half-pixel jitter
  into ~9 pixels, and the TV screen still failed where surface and overlay should have moved
  together. **The overlay depth bias it led to is gone.** Before the cause was known, overlays (no
  depth write, GEQUAL/GREATER) got a slope-scaled bias of 1/2 pixel while jittered, measured as a
  window between the TV (needs more than 1/4) and the portraits (break at 1). Across the room even
  1/2 pushed the dirt decal over the portraits; with the fix every phase is correct with no bias
  at all (TV, portraits, rug; `overlay_bias` stays as a dev knob).
  **Alpha-to-mask (2026-11-28).** Opaque alpha-to-mask draws (`RB_COLORCONTROL` bit 4: the
  apartment rug's fringe, foliage, fences, sheer curtains) keep the hard alpha test at 0.5 under
  TAA, as without it; only fading draws use the ordered 4x4 dither, rotated by the phase
  (threshold -1 - k, k = 2 x phase; XenosRecomp rotates the dither matrix by k), so over the 8
  phases a fade accumulates to its coverage. The first prototype dithered the opaque ones too,
  for a rug edge that flickered on 27.5 % of its pixels - but that was the late jitter above, not
  the test. The dither made the South Bohan apartment's curtains see-through (the window frame
  behind them showed) and the 8-phase cycle never averaged out at weight 0.97: with the clock
  frozen the curtains kept 5.5 % of their pixels changing by more than 2 levels (0.50 std), 0 %
  with edge AA only. With the hard test: 0.08 % (0.11 std), the curtains opaque as with edge AA,
  and the rug border of the user's replay 0.02 % (0.07 std). Live file `taa_a2m_dither` brings the
  old dither back for A/B.
  **History weight.** 0.97 where the reprojection moves less than a pixel and the history fits the
  box, down to 0.88 with one pixel of motion or a clipped history: the dither and other
  phase-dependent detail average out on a still screen without ghosting in motion (Laplacian while turning 1.6-1.8 vs 3.0-3.3 off,
  as with a fixed 0.9).
  **The current frame without its jitter.** Where the history is rejected or weighs little -
  anything that moves on its own (cars, characters: camera reprojection only), disocclusions -
  the output used to be the jittered frame itself, which shakes by up to half a pixel through the
  Halton pattern: the user's moving car. The pass rebuilds the current pixel at the unjittered
  centre from the 3x3 around p + jitter (weights exp(-2.29 d^2), Karis), and blends it in by the
  same "weak history" factor that lowers the history weight (one pixel of motion or a clipped
  history = all filtered). With the history off (`taa_tune` blend 0) the image moved with the jitter
  by up to ~0.2 px between phases (global estimate), now by ~0.03. Filtering everywhere softened
  the still image (Laplacian 1.99 -> 1.72, 2.88 off), so where the history holds the raw sample is
  blended (the phases average out there anyway).
  Shadow casters transform through `gShadowMatrix` and are untouched; the sun map is unjittered.
  **Sub-pixel detail against the sky (2026-11-28).** Fire escapes, beams and railings thinner than
  a pixel shimmered with TAA while the camera stood still (the user's alley at 2x on the HTPC; a
  beam under the water tower at the end of `balcony-box`, 1x): in some jitter phases no sample of
  the 3x3 hits the line, so the box holds only the background and the clip pulls the accumulated
  average down to it, and the next phases pull it back up. The output followed the phase cycle:
  the beam's raw value cycles 35-57 over the 8 phases (mean ~47), the output jumped between 36 and
  51. Pinning the phase stops it; no history resets were involved (`taa` = 2 counters). Neither a
  wider variance box (`taa_tune` gamma 3), a slower blend (0.985), more of the unjittered current
  nor not counting a clip as "weak" helped much: nothing in such a frame shows the line.
  First fix (5d3862d): the history's alpha learned a slow average (~128 frames) of how far the
  pixel gets clipped, and the box was widened by twice that. It held the stairs, but the user saw
  characters smear: a swaying arm or a gesturing NPC gets clipped again and again just like the
  jitter cycle, so their edges learned a widening too, and a later movement left a trail fading at
  the still-scene rate (~40 frames). Modelled offline (the shader's maths on the 8 pinned-phase
  frames; an "arm" swaying +-10 px for 5 s over the water tower, then walking off): 7.5 % of the
  area over 8 levels one frame after it left (0.3 % with the plain clip). Learning that grows
  slowly and shrinks fast does not help (0.3 % flicker came with 8.4 % trail): the sway clips as
  often as the jitter. Now: with the camera still, the box is the union of this frame's and the
  3x3 of the previous three frames' snapshots (the pass keeps a ring of four copies of the
  composite). A line this phase misses was hit by one of the last three, so its average stays; a
  character's old colours stay allowed for three frames at most. Model: flicker 0.03 % of pixels
  over 2 levels (11 % plain), trail 0.7 %. Luma alone is not enough (1.4 % flicker: the chroma
  clip still fires). In the game (rooftop, clock frozen, pixels > 2 levels): beam 4.67 % -> 0.00 %
  (0.00 % TAA off), water tower 0.77 % -> 0.01 %; a van driving past a still camera leaves no
  trail. Moving, the snapshots no longer line up and the plain clip applies. Cost: up to 27 extra
  loads per pixel while still. Live file `taa_union` `<frames>` (0-3; 0: the plain clip).
  (Reworked 2026-12-31: "Temporal anti-aliasing took the whole screen for a character".)
- **Capture.** Every dense-matrix draw that writes the bound depth (and does not use the mirror
  clip plane) records its matrix **before the jitter** and `PA_CL_VPORT_*` registers in `g_taaViews[depthSurface]`. The
  matrix is the camera's view-projection, gWorld^-1 * gWorldViewProj (gWorld is c0-c3, set with
  it; the inverse is taken in double): gWorldViewProj alone carried the world matrix of whatever
  the game drew last, so a moving car or character drawn last would have reprojected the whole
  frame with its motion. Across a frame's depth-writing draws the result agrees to 2e-7 (relative,
  `taa` = 2 log, apartment and `walk-out2`); a draw whose c0-c3 is not affine is not recorded. A
  depth resolve copies the record onto the resolve texture. The composite's slot 1 is that resolve,
  so at the composite the current and previous frame's matrices are one map lookup away. The maps
  rotate at the swap; a record miss (first frame, load, cut) or a frame gap resets the history.
- **The pass.** After the final composite (`rage_postfx/12-19`, `/22`) the bridge enqueues
  `ProcTaa`: a copy of the composite target (a bound target cannot be sampled; the snapshot uses
  the plain `copy_color_ps`), then `xenos_taa_ps` into [target, history], both in the target's
  format - **the composite target is R16G16B16A16_FLOAT on the host**, not R8G8B8A8. The
  composite's clip position is reconstructed from depth (`z/w = (d - zOffset)/zScale`; GTA IV's
  depth is reversed and the projection infinite: the z column of gWorldViewProj is (0, 0, 0,
  near), so d = near / view depth), unprojected with the inverse of this frame's matrix,
  reprojected with the previous frame's (both unjittered, so a still camera maps every pixel onto
  itself and the history converges to the centred image). The motion of the nearest depth in the
  3x3 neighbourhood is used (foreground edges keep their own history). The history is sampled
  Catmull-Rom at the reprojected pixel index, clipped (YCoCg, Playdead style) into the current
  3x3 variance box (mean +- 1.25 sigma within min/max), and blended at 0.97-0.88 (above) with luminance weights
  (Karis), rejected above 64 px of velocity; on a reset the frame passes through and seeds the
  history. The D3D9 half-pixel offset the translated shaders apply to oPos is subtracted in NDC
  on the way in and re-applied in NDC on the way out. The result goes back into the composite
  target, so the resolve and present are unchanged; what the game draws after the composite (HUD)
  stays unaccumulated. Cost: one copy + one fullscreen pass with 9 colour and 9 depth loads and a
  16-tap history.
- **Four bugs that kept it from ever working (fixed 2026-11-28; the user's clips found them).**
  Until then "TAA" was the jitter alone, which is exactly what the user saw: many flickering
  elements (a ceiling-line light strip showing as bright dashes in 2 of every 8 frames) and no
  smoother edges.
  1. The composite gate accepted only an R8G8B8A8 target; every composite was skipped ("bad
     inputs" in the health log - 120 of 120 frames).
  2. The snapshot "copy" pipeline was built with the TAA shader instead of a copy shader.
  3. `ApplyRows` ignored p.w: the unprojected point is homogeneous (w = 0.156 at a sample pixel),
     so clip.w came out around -1275 instead of 1 and every pixel was rejected (all red in the
     `taa` = 2 view).
  4. The history was read at the pixel index - 0.5 (between texels) and the half-pixel offset was
     re-applied in guest pixels instead of NDC: half a pixel of drift and a blur per frame (the
     image lost half its Laplacian energy, the portraits on the wall went soft).
  The earlier pixel statistics (pairs of shots, Laplacian energy) all measured the jitter on its
  own and are void; the debug views (`taa` = 2/3, docs/debugging.md) and the health log exist so
  this cannot pass unnoticed again.
- **Settings.** Pause > Game > Graphics has an "Anti-aliasing" row (Off / Game edges / TAA /
  TAA + edges; default Game edges, today's behaviour) driving `[Graphics] EdgeAntiAliasing` and
  `[Graphics] TemporalAA` - rows 1 and 2 are the pure pair for a live A/B. Dev builds: the live
  file `taa` overrides, like `edge_aa`. A resolution scale change drops the history (size-keyed)
  and the view records (the depth resolves are recreated), so the next composite resets.
- **Characters and vehicles (2026-11-28).** Niko's idle animation at the spawn point smeared: his
  arm and jacket left translucent copies that faded over a few frames, with the union on or off
  (headless bursts at the spawn view; TAA off is clean). The pass reprojects with the camera only,
  so a character's history is last frame's pose, and clipped into the 3x3 box it survives
  wherever the old and new colours are alike, fading at the still-scene weight. The game marks
  them itself: the G-buffer pass writes material flags into stencil (frame dump of the depth
  resolve's depth-as-color copy, `<address+1>`): bit 0 pedestrian, bit 1 vehicle, bit 7 the player
  (outside: world 0, taxi 2, its driver 1, Niko 129; the apartment: 8, Niko 137), and its own
  motion blur (`rage_postfx/13`, PLAYER_MASK) reads them. The pass gets a stencil-aspect view of
  its depth input; where the 3x3 holds a pedestrian or vehicle pixel now, or did last frame (the
  history's alpha, for the background a character just left), the union is off, the current
  frame is the unjittered reconstruction, and the history weight is capped at 0.5 (live file
  `taa_dynamic`, `< 0` off). Frozen-clock check: with the cap at 0 only Niko's figure changes.
  (Corrected 2026-12-31: bits 0-2 are a material number, not flags, and the depth input's stencil
  is not the G-buffer's; see "Temporal anti-aliasing took the whole screen for a character".)
- **Crashes on the render thread (2026-11-28).** Three SIGSEGVs in the user's game (two at 2160p,
  one at 1440p, 10-40 minutes apart): a queued command (`SetRenderTarget`, `UnlockTextureRect`)
  or an entry of the frame's temporary resources held garbage (float-like bytes) instead of a
  pointer. Cause: `LocalRenderCommandQueue` (video.cpp) holds 20 commands, checked only by an
  assert that the builds compile out. One bridge draw can queue more: the state flush alone is up
  to 19 (booleans, 16 samplers, vertex and pixel constants), then TAA's restore of c8-c11, the
  edge AA state, the draw and the TAA pass. The excess went past the array onto the stack and
  was submitted as commands. Already possible before TAA (19 + edge AA + draw = 21) but rare;
  TAA's extra commands made it frequent. Headless, a minute outdoors filled the queue several
  times (log line `local render command queue full`, first 5). A full queue now goes to the
  render queue first. Also fixed on the way: on a size change the TAA pass destroyed its
  framebuffers while the command list being recorded could still use them; they now go to the
  frame's temporary framebuffers, as `ProcRescale` does with its own.
- **Prototype limits.** Camera reprojection only: no per-object motion vectors, so on a moving car
  or ped the history is mostly clipped and the output is close to the (unjittered, filtered)
  current frame: stable, but no accumulation there and a little softer (Laplacian while turning
  2.73 vs 3.25 off; 2.92 before the filtered current). Not checked while driving (no driving
  replay yet). The game's own motion blur composites (`/13` etc.) read
  `motionBlurMatrix` and blur over the jittered frame; the accumulation softens that too.
- **Measuring flicker headless.** Freeze the game clock (live file `time_scale` 0.001): the
  frames keep coming and the jitter keeps cycling, but Niko's idle animation and the camera sway
  stop, so the spread of a few shots is the flicker alone (without it the sway inflated every
  edge). `AUTOLOOK` turns land on slightly different angles from run to run, so a borderline
  artifact can be present in one run and not the next: compare settings within one run.
- **Headless comparison pitfall.** After an `AUTOLOOK` turn the game camera re-centres on its own
  some 15-20 s later, so a fixed screen box looks at something else in late shots (the "TV" box
  turned into the wall). Compare shots taken within ~10 s of the turn, and pin the jitter phase
  (`taa_phase`) to tell phase effects from time effects: shuffle the phase order and see whether a
  value follows the phase or the slot.
- **Checked after the late-jitter fix** (2026-11-28, laptop, headless, 1x 720p, the user's replay
  `carpet-and-picture` - a few steps, then the camera across the room to the door wall - clock
  frozen, jitter cycling, 6 shots; std / share of pixels > 4 levels): portraits 2.86 / 24.1 % ->
  0.06 / 0 % (0 off); rug border visibly steady (its box still holds Niko's idle animation: 0.53 /
  3.4 %, was 0.76 / 4.9 %); TV 0 / 0 %. Pinned phases without any overlay bias: TV (both views),
  portraits and rug border correct in all 8.
- **Checked** (2026-11-28, laptop, headless, 1x 720p, the user's save in the Algonquin apartment;
  8 frontbuffer shots in a row, mean per-pixel change between consecutive shots):
  - History used on 99.7 % of the screen still and 99.4 % while turning at 0.5 rad/s (`taa` = 2;
    the rest is the HUD); reprojection offset 0 within the debug view's precision still.
  - Still camera, scene: TAA on changes 0.1-0.4/255 between shots, what remains is Niko's idle
    animation; looking at the loft ceiling (cables, lamps, beams) the share of pixels changing by
    more than 24/255 drops from 0.4-1.2 % (off) to 0.0-0.2 % (on).
  - Edges: the door frame's stair steps are gone; Laplacian energy 2.93 (off) vs 2.12 (on) still,
    texture detail (the portraits) close to off. Turning: no ghosting or smear visible.
  - The static loading art is pixel-stable with TAA on (the dense-matrix gate); the HUD is not
    tinted by the debug view (drawn after the composite).

## Far roads stippled by the alpha-to-mask fade (2026-11-28)

User report: far textures, usually roads, show a dotted pattern, and sometimes stay black until
the camera is close. It shimmers with temporal AA and is still there with anti-aliasing off or
set to Edges. Spot: on foot at `402.39 321.34 8.70`, heading 186.4, 14:50, extrasunny, looking
at the street corner (`test/setups/road-corner.txt`).

The fade is the same path as the building fade (issue #34). World shaders write
`oC0.w = texture.a * vertex.a * globalScalars.x` (`gta_normal_spec` and the other `gta_*`
G-buffer shaders; `globalScalars` is PS c39) and the draw sets `RB_COLORCONTROL` alpha-to-mask.
While `c39.x < 1` the bridge asked the shader for the ordered 4x4 dither. On a building drawn
over its low-detail model the holes read as a fade. On a road the same screen-space pattern is
a grid of dots, and while the fade is low most pixels are discarded, so the surface is black
until it fills in. Temporal AA rotates the matrix with the jitter phase, so the dots shimmer.
The other G-buffer targets (`oC1.w`, `oC2.w`) are not that coverage — in `gta_normal_spec` they
are the coverage times a predicate that compiles to 0 — so they cannot be blended or the normal
and specular writes disappear.

Fading alpha-to-mask draws now blend RT0 with `SrcAlpha` / `InvSrcAlpha` (the shader alpha is
already the coverage, and the exponent bias is applied before the blend) and clip only alpha
below 1/256. Normals and specular stay a replace. Opaque cut-outs (foliage, fences, curtains)
keep the hard test at 0.5. `XENOS_A2M_THRESHOLD` is the hard test for every draw;
`taa_a2m_dither` brings the dither back.

## Buildings late again: the RT0 blend of the fade (2026-11-29, issue #56)

User report after #54: while driving, buildings get their detail late, closer the faster you go
(the #34 symptom). Streaming and frame time were the same as before #54; the live file
`taa_a2m_dither` (the #34 dither) fixed it in game.

The fade is time-based: a building's `globalScalars.x` rises by about 1/128 per frame (roughly two
seconds from 0 to 1), so at speed it is still fading when close. #54 blended only RT0 (albedo) by the shader alpha and clipped only alpha
below 1/256, so everything else the draw writes stayed a full replace over every pixel of the model:
depth, stencil (material ID), normals (RT1) and specular (RT2). The sun pass reads RT0's colour
only; it lit each pixel with the new model's normal and position at full strength over an albedo
that was mostly what RT0 held before, often the cleared G-buffer, since the sky is drawn later
only where depth is still clear. The building looked complete in shape but dark and flat until the
fade reached 1. A G-buffer cannot be blended into a composite; only coverage composites, and the
360's lighting reads one resolved sample per pixel, so it covered pixels too. Forcing every `gta_`
draw to fade 0.4 (`ps_const`) shows it on foliage: blended weed cards become dark blobs of the whole
card, the dither leaves them see-through.

What separates the far roads of #54 from the buildings is not the draw but the scale of the
pattern: the #34 dither was on the guest pixel grid, 3x3 host pixels per cell at 3x, so a 12-pixel
dot pattern, and temporal AA's 3x3 neighbourhood fell inside one guest pixel, so its clip box
rejected the rotating pattern instead of averaging it. Fading draws now dither again, on the host
pixel grid, rotated with the TAA phase as before (threshold `-1 - k`; `-33 - k` is the guest grid,
the dev file `taa_a2m_dither`). Opaque cut-outs keep the hard test at 0.5.

## Sun shadow map resolution (2026-11-29, issue #48)

The map the sun pass samples stayed 1280x1280 at every integer scene scale (issue #3): a finer
map let surfaces shadow themselves, because the compare has no bias and part of the game's
margin is the guest texel. The casters were still rasterised at the scene scale and the resolve
point-sampled one texel per guest pixel. Far shadow edges stayed chunky at 4K.

- **Scale.** The map now follows the render resolution: the scene's scale, at most 2x (1x: 1280,
  1.5x: 1920, 2x and 3x: 2560). No setting: a menu row that switched it live was tried first and
  broke the map at every switch (the depth resolve the conversion pass reads kept its old scale,
  and half-done passes mixed both). `RELIBERTY_XENOS_SHADOW_MAP_SCALE=<scale>` overrides it for
  A/B (`1` the guest map, `0` the scene's scale).
- **Bias.** A map finer than the guest gets `g_ShadowBias` 0.0002 (about the guest texel's
  margin at 1x); the guest-size map keeps 0. It now applies to the unfiltered compare too
  (`shadow_filter` 0), which ignored it. `shadow_bias` replaces it, including with 0.
- **Stand-ins.** The shadow depth is the scene depth (one EDRAM surface, the G-buffer's), so at
  3x the 2x map is drawn into stand-in surfaces (the resolve only downsamples by an integer,
  which 3x to 2x is not). The pass is followed by its order, not by draw state:
  - the clear of the whole square depth (the 640x640 4x view, doubled by its twin) starts it;
  - every draw on the square 1280 viewport using that depth goes to the stand-in at the map's
    scale (viewport, scissor and half-pixel offsets at that scale, `DrawArgs::rasterScale`);
  - its depth resolve starts the conversion (`shadowsmartblit/10` into the R32F map), and the
    map's colour resolve ends the pass until the swap. Both resolves read the stand-ins.
- **Colour-mode casters.** About 160 casters per frame outdoors are not depth-only: tree crown
  cards (`rage_billboard_nobump`), alpha-tested `gta_default` cut-outs and every vehicle part
  (`gta_vehicle_*`) are drawn with `modecontrol 0x4` and a zero colour mask, stencil EQUAL 0x7F
  like the rest. Picking shadow draws by "depth-only + stencil" sent them to the scene surface,
  so with a stand-in the tree and car shadows were missing and changed with the view. In the pass
  they bind no colour target (its scene surface has the scene's size) and get the casters'
  guest half-pixel offset (issue #3) as well.
- **Checked** (HTPC, headless, `road-corner` 3x / 2x / 1x and the map forced to 1x and 3x at
  3x, `walk-rot4` at 3x): tree crown and car shadows in every case, no self-shadowing on Niko
  with the 2x map, 75 GPU passes in every 3x frame (the per-draw version split the caster pass
  into ~8 more).

## Draw-constant uploads (2026-11-29)

Foliage and the sun-shadow casters are one draw per tree or prop. The frame-time graph drops into
the 40s there while the GPU time stays well under the frame: on a 120 Hz display a frame that
misses 16.7 ms is released a refresh later (25 ms, 40 fps) and then waits, so neither processor
looks busy.

Each such draw rewrites its world matrix, and the render thread turned that into a scalar
byte-swap of the **whole** vertex-constant buffer (4 KB) and a fresh upload. A caster that also
rewrites `gShadowMatrix` at c60 uploaded the fourteen blocks between the two as well. With temporal
AA on, the jitter was applied after that upload and flushed again, so every scene draw paid it
twice. The camera view-projection the jitter records (`gWorld^-1 * gWorldViewProj`) was inverted
in double precision on every depth-writing draw, even though the draws of one depth surface agree.

- The host keeps a byte-swapped copy of the constant buffers. A draw swaps only the dwords that
  changed, and skips the upload when the bytes are the ones already uploaded (the shadow matrix
  is rewritten every caster and usually has not changed). The GPU buffer is still the whole
  constant block, copied from that host image.
- Dirty blocks go out as contiguous runs, not as the span from the first dirty block to the last.
- The jitter is written into c8-c11 before the draw's single flush. The view-projection inverse
  runs once per depth surface per frame; `taa` = 2 still checks every draw (the spread log).
  Frame stats log the kilobytes actually byte-swapped next to the upload counts.
- **Measured** (laptop, headless, 1x, `walk-out2`, TAA on; the same replay on the previous build).
  Once outside, both stay on the 16.7 ms cap (GPU ~11 ms, so the swap was not the limit at 720p).
  Per frame, ~3100 draws: vertex-constant uploads 1975 -> 1319. This build byte-swapped 396 KB
  of vertex constants and 297 KB of pixel constants; the previous one swapped the whole buffer
  on every upload (1975 x 4 KB of vertex constants, 1323 x 3.5 KB of pixel constants). Temporal
  AA still accumulated (the health log is silent once every composite succeeds; the first
  window, mostly loading, was 8 accumulated and the usual first-frame reset).

## Resolution switch crash: stencil view outlives its image (2026-11-29)

Switching 2160 -> 1440 -> 2160 crashed on the way back to 2160 (HTPC, SIGSEGV in
`vkDestroyImageView` on the render thread). The 14:00 core is `g_taaRetiredStencilViews.clear()`
inside ProcTaa, in a build that already locks Vulkan create and destroy. Those views are the
stencil aspect of the scene depth resolves. The first switch stashes the resolves and frees them
two frames later; the views stayed until the next switch, so the way back destroyed a view whose
image was already gone. A device lock does not make that destroy valid.

The views now join the same deferred batch as the images, and that batch drops framebuffers and
views before the images. The depth-as-color stencil views were destroyed on the command processor
at the moment of the switch (while frames in flight still sampled them); they take the same path.

## 4K at one street corner (2026-11-29)

Standing at about (448, 378, 9), camera turned off the default heading, 4K only. The same view at
1440p holds 16.7 ms with the GPU at ~9 ms. At 4K the frame average is 22.5 ms (p50 21, p95 30)
while the GPU is 15.9 ms average and 22.9 ms max, ~3100 draws, the same count as the 1440p
window. The present thread is waiting on that GPU time and then the next release point, so a
frame that misses 16.7 ms shows up around 40 fps. Draw count and the constant uploads are not
what moved. A pass split of that view (scene, shadows, temporal AA) is the next measurement.

## Close pop-in while driving: the request margin (2026-12-01, issue #63)

User report after #56: while driving, some objects still appear very close, often (a guess) in
parts of the map not visited yet in the session. In a mission a building was invisible, then a
grey blob, and fully detailed only when almost passing it. Beach weeds appear only very close;
street lights seem to switch on as you approach.

- Streaming is idle while driving (the #34 drive traces): at most ~60 requests a second, each
  usable about a frame after it is queued, none refused by the reader's ring, and the per-frame
  processor uses ~0.1 ms of its 8 ms.
- What decides when a model is asked for is the range test `sub_824E1F48`: an entity's model is
  requested once the focus point is within entity +80 (the model's IDE distance) plus 20 m. The
  20 m is f31, loaded from `0x82001480` at `0x824E1F80`; the constant has ~240 other loads. At
  25 m/s that is under a second of lead, and the fade-in (time-based, ~2 s at 60 fps, #56)
  starts only once the model is in, so in an area whose models are not resident it ends close.
  A mid-function hook at `0x824E1F84` after that load replaced f31 per call (an extra margin
  plus the focus speed times a lead time; switch `STREAM_AHEAD`, removed again).
- The draw distance setting (1x / 2x) scales `procobj.ide` and `/maps/props/` only; buildings
  keep their distances, so it cannot help building pop-in. It costs draws and streaming memory.
- Procedural ground objects: `procedural.dat` (common.rpf `data/materials/`) has, per tag, the
  object, spacing and a minimum distance only (the parser `sub_822C4CE0` stores spacing² at +20
  and the minimum distance² at +24); how far they show comes from their `procobj.ide` distances
  (weeds `sm_weed*` 20 m, all 5-60 m). The grass system (`PLANT_DATA` in procedural.dat,
  `plants.dat`) has its ranges compiled in; plants.dat's comments give 15-25 m for release builds.
- **The request margin was not it.** With `STREAM_AHEAD=30,3` the user saw no difference. The
  case they recorded (Alderney, running west from the bookmark -1419 835 towards the junction at
  about -1640 810) only happens with the 2x draw distance: a building at the end of the street is
  not drawn at all, not even as a low-detail model, so the sky and the overpass behind it show,
  then it appears complete in one frame at roughly 60-100 m.
- Headless, from the user's save with a scripted driver (`SETUP` with
  `CREATE_RANDOM_CHAR_AS_DRIVER`, `TASK_CAR_DRIVE_WANDER`, `NO_TRAFFIC`): the gap shows in every
  run with `DRAW_DIST_SCALE=2,/maps/props/` and never at 1x. Bisected by IDE file:
  `/maps/props/industrial/` alone, then `industrial/skips.ide` alone (skips and containers,
  29 models, 60-100 m). Nothing fails meanwhile: no heap failures, no list guards, few requests.
- Cause: LOD groups. Entity +76 is the LOD parent. With `STREAM_WATCH` the building is
  `SW12_Land_02` and `SW12_Land_02ALLEY` (nj_02.ide, 100 m) under `LODSW12_Land_02` (550 m), and
  the same parent has a third child, a skip (`BM_BoxSkip_02`, skips.ide, 100 m) at -1633 829.
  The low-detail model is hidden once a child is within its distance; at 2x the skip is in range
  from 200 m while the building draws only from 100 m, so for 100 m nothing stands there. Any
  scaled prop that is the LOD child of a building can do this.
- The visibility worker `sub_82221530` measures a LOD child from its parent's position (entity
  +76 position) against the child's own entity +80, and that is what hides the parent. Entity +80
  is copied from the model info when the entity is placed; the placement also decides which
  world sectors list the entity, so scaling +80 only after placement left most props at their 1x
  reach (draws per frame barely rose).
- A fix worked: props still scaled in their model infos at load, and a placed prop with a LOD
  parent got entity +80 set back to the authored distance, in the range test's walk and over
  the worker's candidates before each worker run (the walk alone missed entities whose model was
  already loaded). On the repro drive the building was there in every run (3 of 3; the old 2x
  missed it 5 of 5) and draws per frame stayed at the 2x level (~4450-4500 against ~4000 at 1x
  and ~4530 with every prop scaled).
- Procedural weeds at 2x still appeared suddenly, at about the 1x distance, where at 1x they fade
  in while approaching. Not traced; likely the procedural objects are created within a radius of
  their own and the doubled fade band starts beyond it, so they are created already opaque.
- **The draw distance setting is removed.** Every raised distance broke something the game's
  distances are tuned against: 8x fell through the map and hung loading screens (issue #21, whose
  list guards stay; they never triggered at 1x), 2x hid buildings in mixed LOD groups and lost the
  weeds' fade, and it cost ~13 % more draws. The row in Pause > Game > PC settings,
  `[Graphics] DrawDistance` (an old value is ignored), `RELIBERTY_DRAW_DIST_SCALE` and the live
  file `draw_dist_scale` are gone; `STREAM_TRACE` still records which IDE file each model comes
  from, for `STREAM_WATCH`. The menu's Anti-aliasing list moved from `MENU_DISPLAY_EXTRA_6` to
  `EXTRA_5`.

## Boot intro and `--skip-intro` (2026-12-03, issue #65)

A headless boot with the test save: the game's startup reads are done ~1 s after start, then
the legal screen (1-8 s), R* Games and R* North (10-15 s) and the GTA IV logo (16-18 s) play
with no disc reads at all; the save loads on its own at 18 s (no START press) and gameplay starts
at ~25.6 s. The sequence and its timing are data, `data/loadingscreens_360.dat` in `common.rpf`:
per aspect section (`[16:9]`, `[4:3]`) the screens LEGAL 6000 ms, START_INTRO (R* Games) 4000,
R* North 3200, END_INTRO (GTA IV logo) 3200 and a blank 900, 17.3 s together, then the loading
artwork from INITIAL_MAIN on (8000 each). `loadingscreens_ingame_360.dat` has only the artwork.

`--skip-intro` sets the durations of the screens before INITIAL_MAIN to 1 ms in the common.rpf
overlay (`kernel/io/rpf_overlay.cpp`); the screens and their flags stay, so the state machine runs
as before, only without waiting.

## Physical memory views on Windows (2026-12-05, issue #82)

The Xbox 360 sees its 512 MB of physical memory at `0xA0000000` (physical 0), `0xC0000000`
(physical 0) and `0xE0000000` (physical `0x1000`). Our kernel hands out only `0xA0000000`
addresses (`MmAllocatePhysicalMemoryEx`, `XAllocMem` with the physical flag) and the GPU reads
through the same view (`GpuToGuest`), so the other two views matter only where game code makes
pointers in them itself.

- **Measured** (linux-x64-dev, `walk-out2` replay from boot to gameplay, 80 s): `0xC0000000` and
  up mapped `PROT_NONE`, a SIGSEGV handler logging each first touch of a 64 KB granule and the
  view re-armed every 2 s. C: ~3200 touches, steadily, from code around
  `0x829DD678`/`0x829DCE38`/`0x829DD654` (guest LR). E: none.
  The `0xE0000000` constants in the recompiled code are top-3-bit masks and view-bit inserts
  (`rlwinm ..,0,0,2`, `rlwimi ..,29,0,2`); the bits they insert are never E at runtime.
- **AWE cannot alias.** `MapUserPhysicalPages` of pages already mapped elsewhere fails with
  error 487 on Windows 10/11 (a minimal test program does the same), so the old AWE layout fell
  back to one plain allocation, A and C stopped aliasing, and the game hung on the loading screen
  in an endless wait on `0x83137B80` (caller `0x82169458`).
- **Layout now:** one pagefile-backed section (`CreateFileMappingW`) mapped at A and C with
  `MapViewOfFile3` into a split placeholder; both start at section offset 0, which the 64 KB view
  granularity allows. E stays a placeholder (no access); a vectored exception handler logs any
  access to it before the crash. No "Lock pages in memory" privilege. Wine keeps the memfd path
  (all three views exact).

## Locked at 40 fps on Windows: two swap chain images (2026-12-05, issue #84)

Real Windows (RX 9060 XT, 4K, 120 Hz, VSync on) dropped from 60 to exactly 40.00 fps at heavier
spots and stayed there; Linux at the same spot (`1472.95 531.90 28.94 47.4`, in a car) holds 60
with the GPU at 12.9 ms. AMD's Windows driver has no `VK_KHR_present_wait`, so there is no present
thread and no display sync (no `[DisplaySync] mode` lines, and the `display_sync` live file does
nothing), and `TripleBuffering = Auto` gave the swap chain **2** images. With FIFO at 120 Hz, a frame
that misses two refreshes waits for the other image to leave the screen, and the frames settle at
three refreshes (25 ms). The wait is counted in the frame stats' GPU time: 14.0 ms at 60, 19-21 ms
at 40 with fewer draws (3714 -> 3336-3650). With `TripleBuffering = "On"` the same spot runs at
16.66 ms with the GPU at 13.9 ms. `Auto` now means 3 images on Vulkan with or without present wait.

## Pipeline compile stutter and the recorded pipeline list (2026-12-05, issue #88)

Vulkan pipelines are made on the render thread at the first draw that needs one (key: the hash
of `PipelineState`). A cold driver cache makes that a stutter on every new material. Measured on
the walk-out route: Linux (RADV, Mesa cache off) 246 pipelines, 1.2 s, longest 24 ms; Windows
(AMD's driver, RX 9060 XT, cold) 320 pipelines, 16.9 s on the render thread, longest 7.2 s for a
single pipeline, frames up to 7.2 s. AMD's own cache (`%LOCALAPPDATA%\AMD\VkCache`) makes a
second run fast, but only for what an earlier run already met, and a driver update drops it.

Each pipeline made on the render thread is appended to `pipelines.bin` in the user folder: the
vertex and pixel shader hashes (the shader cache keys), the vertex declaration's elements and the
`PipelineState` with its pointers cleared (about 270 bytes each, header `RLPS`, version, size of
`PipelineState`; a mismatch removes the file, a torn last record is cut off). At startup, before
the guest runs, the records are turned back into states (shaders by hash, the declaration through
the same deduplicating path as the guest's) and compiled on worker threads (half the hardware
threads, at most 8). A draw takes a finished pipeline; one a worker is compiling is waited for;
one no worker has started is compiled on the render thread as before. Results:

- Linux, Mesa cache off: 246 compiled in 339 ms on 6 threads during startup, 0 ms on the render
  thread, worst frame 185 ms -> 40 ms.
- Windows, second exe name: 322 queued and done in 12 ms (the AMD cache had them: it does not key on the
  executable name), 548 ms on the render thread for the pipelines the route had not met
  before, worst frame 7176 ms -> 90 ms. The 4.1 s freeze of the recording run without compiles
  around it did not come back either.

Pipelines the list has never seen still compile on the render thread; a list shipped with the
build would cover the first run too.

## Shader libraries before the guest (2026-12-10)

NVIDIA's compiler (Windows, and Linux with `nvidia-utils`) compiles a shader again for each
pipeline state, so the recorded list does not cover a first launch or a material it has never
drawn. `vkCreateShaderModule` does not compile anything. The compile is pipeline creation, and
plume was passing a null pipeline cache.

On every GPU since 2027-01-02 (NVIDIA only before, see "On every GPU" below), when the device advertises `graphicsPipelineLibraryFastLinking` together with dynamic rendering and
extended dynamic state, every shader in the cache is compiled before the guest
starts. A shader becomes one pre-rasterization or fragment library per spec-constant value the
game's draws use with it: alpha test on or off, times render target 0 plain, 7e3 float, or 7e3
float with blending. Vertex shaders are compiled with and without depth clamp, pixel shaders at
sample count 1, the only one the host surfaces have. The window shows the count while that runs, then links whatever
`pipelines.bin` already has, and only then starts the guest. Drivers without fast linking keep the
background replay from the section above and do not wait (NVIDIA waits, see below).

A library is not tied to blend, vertex format or stencil. Those are separate libraries, created
when a draw needs them, and the link is the remaining cost. Depth test, depth write, depth
compare, stencil test and stencil ops, cull mode and front face are dynamic, as are the core
stencil reference and masks, so they no longer split the pipeline hash. Topology stays in the
vertex-input library: primitive restart is tied to strips, and that library has no shader in it.
The linked pipeline is begun with dynamic rendering, because a render-pass library has to share
attachment formats with the fragment shader and would compile the shader once per format. UI,
copies and resolves stay on render passes.

The driver's pipeline cache is loaded from and saved to `pipeline_cache.bin` next to
`pipelines.bin`. A driver update ignores a blob from another driver (`pipelineCacheUUID`).

`NO_SHADER_PRECOMPILE` skips this path. If the device is NVIDIA but cannot
fast-link, the same screen waits until `pipelines.bin` has finished compiling, and materials the
file has never seen still compile on the render thread. The `pipelines:` line of the frame stats
is the measurement: time spent in `vkCreateGraphicsPipelines` on the render thread. A multi-millisecond
link means that driver is not actually fast-linking, and it should take the recorded-pipeline wait
instead.

### NVIDIA start-up crash (2027-01-01, GitHub issue #27)

v0.10.0 crashed in `nvoglv64.dll` (0xC0000005) on NVIDIA as soon as the shader compile was
done; reproduced on an RTX 3090 (driver 610.74). The pipeline libraries were not the cause. The
progress screen drew with `g_commandLists[0]`, which `CreateHostDevice` leaves open for the game's
first frame, so it was reset, submitted and closed, and the game's first barrier went into a closed
command buffer. RADV lets that pass, which is why forcing the path there did not show it. The
screen now draws with the swap chain blit list.

The same test showed the compile doing ten times the work it should:

- `specConstantsMask` also holds the `SHADER_TRAIT_*` bits, and every trait doubled a shader's
  variants. With those, the unused sample counts and the float bits of targets 1-3 (up to 256
  variants for one shader) it was 57277 libraries, 497 s on 3 threads with a cold driver cache.
  Now it is 5557 and 50 s; with the driver's cache warm, 0.2 s.
- The vertex library was looked up with the pixel shader's spec constants in its key, missed, and
  compiled again at the draw. Each stage's key now has only the bits that stage reads.
- The fragment output library was created without the multisample state the specification asks for.

Walking out of the first apartment on a first launch with a cold driver cache: 70 ms of pipeline
creation on the render thread in all (176 pipelines, at most 0.2 ms each once the save is loaded),
against 3.7 s with `NO_SHADER_PRECOMPILE` (single pipelines up to 142 ms, one frame of 1.4 s).

### No sun shadows on NVIDIA (2027-01-01, GitHub issue #27)

With the crash fixed, the game ran on NVIDIA without any sun shadows. Linked pipelines take their
stencil operations from `vkCmdSetStencilOpEXT`, and `setDynamicGraphicsState` (plume patch) passed
them as fail, depth fail, pass. Vulkan's order is fail, pass, depth fail. The rects that mark the
sectors of the sun shadow map (`shadowsmartblit/0`, stencil 0x7F, REPLACE on pass) then marked
nothing, every caster failed the stencil test and the map stayed empty.

It is not driver-specific: RADV shows it on this path too. Check the path with a picture of a sunny
street against a run with `NO_SHADER_PRECOMPILE`, not only for crashes.
`framedump.request` with `after shadowsmartblit/10` reads the map back: 65.5% of the texels have a
caster at the end of `walk-out2` on both paths, 0% before the fix.

### On every GPU (2027-01-02)

AMD's drivers also compile slowly at the first draw, so the path is no longer limited to NVIDIA.
Windows: measured on an RX 9060 XT and Ryzen 7 5700X (8 compile threads), GTA IV, 4K,
`walk-out2`, one run each, in this order, with the driver's own cache (`VkCache`) and the user folder
empty before each cold run:

| | normal, cold | normal, second start | libraries, cold | libraries, second start |
|---|---|---|---|---|
| compile before the guest | - | - | 12.9 s | 0.12 s |
| first 300 frames shown after | 7.4 s | 7.1 s | 20.7 s | 7.6 s |
| pipeline creation on the render thread | 6923 ms | 304 ms | 50 ms | 17 ms |
| longest single pipeline | 577 ms | 71 ms | 6.0 ms | 10.5 ms |
| GPU frame time, scene held still (median of 6) | 13.69 ms | 13.72 ms | 13.72 ms | 13.68 ms |
| private memory | 5768 MB | 5737 MB | 6264 MB | 6087 MB |
| `pipeline_cache.bin` | - | 2.0 MB | 19.1 MB | 19.1 MB |

- The wait comes once, and again after the driver's cache is lost (a driver update). Fewer cores wait
  longer.
- The second normal start still compiled 12 pipelines at the draw, because traffic and pedestrians
  differ from run to run. The recorded list only covers what was drawn before.
- Linked pipelines cost the GPU about 3% here. The equal times in the table hide it, because with
  vsync the card has time to spare and lowers its clock. Four more runs on one spot without traffic,
  reading the core clock through AMD's ADL (16 samples per run, 1.2-2.0 GHz, medians 1.74-1.80):
  GPU time times clock is 24.7 and 24.4 million cycles per frame with the libraries, 23.6 and 23.9
  without. The clock moves a lot within a run, so take the size as rough. The runs in the table hold 60 fps outdoors with and without the libraries. Optimized
  pipelines linked in the background should remove the cost (not tried).
- The libraries cost 350-500 MB of private memory.
- The sun shadows are there in all four runs (this needs the stencil fix above).
- The one frame of 584-595 ms in three of the runs is the `time_scale` and profiling at the end of
  the test, not a compile.

Linux: RADV on a laptop's integrated GPU, 720p at 1x, `walk-out2`, an empty Mesa cache of its own
(`MESA_SHADER_CACHE_DIR`) and an empty user folder before each cold run, one run each. "Normal" is
`NO_SHADER_PRECOMPILE`; "worst frame" leaves out the block with the save load. The rows with 4 threads
(`taskset`) and the first two with 12 were measured with the path forced on the build of the stencil fix:

| | before the guest | on the render thread | longest pipeline | worst frame |
|---|---|---|---|---|
| 12 threads, normal, cold | - | 1120 ms | 29.3 ms | 176 ms |
| 12 threads, libraries, cold | 2930 ms | 8 ms | 0.2 ms | 20 ms |
| 4 threads, normal, cold | - | 1438 ms | 44.2 ms | 218 ms |
| 4 threads, libraries, cold | 5252 ms | 10 ms | 1.0 ms | 28 ms |
| 12 threads, normal, cold (this build) | - | 1231 ms | 30.4 ms | 172 ms |
| 12 threads, libraries, cold (this build) | 2524 ms | 8 ms | 0.5 ms | 20 ms |
| 12 threads, normal, second start (this build) | - | 15 ms | 15.4 ms | 30 ms |
| 12 threads, libraries, second start (this build) | 61 ms | 3 ms | 0.2 ms | 19 ms |

- An earlier note here gave RADV 110 ms in all for this walk. That was with a Mesa cache that was
  already filled. Use an empty one when the first launch is the question.
- Anonymous memory at the second start: 348 MB with the libraries, 277 MB without. After the cold
  runs it was 346 MB and 691 MB: compiling during play left more behind than the libraries take.
- No GPU cost is given for RADV. The core clock read about 900 MHz normal and 1580 MHz with the
  libraries (not explained), so neither GPU time nor GPU time times clock compares the two. Package
  power was 28.2 and 28.3 W normal, 29.4 and 28.9 W with the libraries.
- The sun shadows on the street outside the first apartment are the same on both paths.

Episodes from Liberty City has 5927 libraries. On Linux the opening of The Lost and Damned looks the
same on both paths (a night scene, so no sun shadows).

Open: in two Windows runs of this path on the RX 9060 XT the picture had strips of noise and choppy
motion until another window appeared over the game. Three later runs did not show it. Cause unknown.

Not tested: Adreno (an arm64 handheld has a weaker CPU, so the first wait may be much longer), Intel,
the episodes in Windows.

## Minimap line at 1080p (2026-12-07, issue #5)

A one-pixel vertical line of the radar map sits just left of the minimap at 1920x1080, for the
whole height of the radar viewport. It is there from the first gameplay frame (the apartment
corner as well as the street). The radar draws are `gta_im` into the 154x151 viewport at guest
(61, 536), scissor (61, 536)-(215, 687).

The D3D9 half-pixel offset moves those quads half a host pixel to the right, so a quad on the
scissor has its left edge at `61 * scale + 0.5`. At 1.5x that is host x 92. The scissor was
rounded outward (`floor(61 * 1.5) = 91`), and map tiles clipped to it still paint pixel 91.
Integer scales land on integers, so 720p, 1440p and 4K do not show it. The scissor's left edge
is now the first pixel that shifted quad covers (`ceil(left * scale)`); the other edges stay
rounded outward, and draws without the half-pixel offset are unchanged.

## Map tile lines at 4K (2026-12-13, issue #12)

At 3x, one-pixel lines run along the radar map's tile edges, in the minimap (rotating with it)
and in Pause > Map zoomed in. They are lighter or darker than the map around them and change
along their length. In a 3x capture of Pause > Map two columns stand out, 1552 host pixels
apart: one tile width (517.3 guest pixels at that zoom).

The tiles are `gta_im/7` quads, 512x512 DXT textures with wrap addressing (fetch word 0
`84000002`). Their texture coordinates run from 1/1024 to 1 - 1/1024: inset by half a texel, so
at 1x a pixel never filters across the tile's edge into the wrapped opposite edge.
`g_InterpolantShift` moves every interpolant by -(scale - 1) / 2 host pixels, 0 at 1x and a full
host pixel at 3x, while the geometry is rasterised with the half-host-pixel offset. The first
column/row of each tile then sampled one host pixel before its edge, and the bilinear filter
blended in the tile's opposite edge.

The shift is meant for passes that read resolves with screen-mapped coordinates (the post-effect
chain drifted without it). It now applies only to draws whose pixel shader declares a fetch
constant that points at a resolve; other draws keep interpolants that match their rasterised
edges. At 3x the seams are gone (Pause > Map: the columns now equal their neighbours exactly;
minimap: a vertical and a dashed horizontal seam gone). `RELIBERTY_XENOS_INTERPOLANT_SHIFT_ALL=1`
restores the old behaviour.

## GPU cost at tree-heavy spots (2026-12-14)

Rare drops below 60 at 4K, only in parks and other places full of trees, worst on a sunny morning
(park fountain, bookmark `2026-12-05 03:44`, 09:00 extrasunny). Headless at 3x on an RX 9060 XT
the GPU took 13.7 ms there (15.2 ms in gamescope on the TV), with frames shown for 1 and 3
refreshes instead of 2 whenever it ran past the refresh. `RELIBERTY_GPU_PROFILE_DRAWS` (with
`RELIBERTY_GPU_PROFILE_FRAME`) times every draw:

- The foliage (`gta_trees/0` + `/5`) cost 2.5-3.9 ms for ~210-280 draws of only ~230K indices:
  pixel bound (0.7 ms at 1x). The pixel shader takes five taps of the leaf texture (the centre
  and +-1/64 in u and v), outputs the brightest of them to three targets, and takes its alpha
  (and so the alpha test) from the centre tap alone. Alpha tested with depth writes on, the depth
  test can only run after the shader, so every card of a canopy ran it. Anisotropic filtering is
  not the cost (4x and 16x take the same time).
- Temporal AA took 1.9 ms (accumulation) + 0.3 ms (snapshot copy). EDRAM surfaces are square
  (1280x1280 at the screen's pitch), and both passes covered all of it: 3840x3840 at 4K, 44 % of
  it below the screen. They now cover the composite's viewport within its scissor: 1.0 + 0.24 ms.
- Daylight adds little: the same view at 22:00 is 0.5 ms cheaper.

The foliage is now drawn twice per draw: depth and stencil only (RADV drops the four colour-only
taps from that pipeline), then colour with depth and stencil writes off, the comparison widened
to equal and biased 4 units towards the camera, alpha test kept. Without depth or stencil writes
the hardware tests depth before the shader, so leaves hidden behind nearer leaves of the same
draw are rejected early; fragments the first draw discarded are discarded again, and the bias
only keeps the second draw's depth from landing behind the first's. The foliage went from 3.9 to
0.85 + 0.82 ms, the frame from 13.7 to 12.2 ms. Live file `foliage_prepass` (0) draws it once, as
the game does.

### Evening 40 fps lock: the swap chain acquire

With the street lamps on in the evening (63-66 lamp lights, +3.2 ms at 4K) the same spot locked at
exactly 40 fps on the TV: frames shown for 2 and 4 refreshes in turn, the GPU at 17 ms but ~2400
MHz instead of ~3300 and a third of the time idle. The `frame_timeline` live file showed why it
could not recover. After its swap the game waited ~20 ms for space in the ring buffer
(`sub_829D7068`, polling the read pointer write-back), because the command processor was not
reading it: `Video::Present()` acquired the next frame's swap chain image at its end, and under
gamescope that acquire only returns once the frame just finished has been presented. The
command processor, and with it the game, waited for the previous frame's release before it
started the next one, so the GPU sat idle while that frame was built. One missed refresh made
the GPU downclock, the slower frames missed every other refresh, and it stayed at 40.

The image is now acquired by the render thread when the frame is submitted: the scene goes to the
GPU first, then the acquire, then a small command list with the blit into the image (and ImGui
over it) that waits on the acquire semaphore. The next frame's commands are read while the GPU
renders this one.

That was not all of it: with the limiter off (or at 120) the same spot ran at 60 but choppy, frames
shown for 1, 2 and 3 refreshes. gamescope's `vblank_debug` (`gamescopectl vblank_debug 1`) showed
its composite (HDR output) taking 7.7-9.5 ms instead of its usual 2.4 and missing about every
other vblank. The kernel runs GPU jobs whole, and the game's frame was one ~14 ms job, so the
compositor's work waited behind it. The frame is now sent in parts of 200 draws (live file
`submit_split`), so the compositor gets the GPU between parts.

## Striped halos at 4K: the post-processing chain at guest resolution (2026-12-14, issue #14)

At 3x, bright areas got halos made of stripes: the curb bled through a lamp post as bands, the
background around Niko was striped, and lamps and car lights got stacked copies of their edges.
Repro: bookmark `2026-12-05 03:44` (park fountain), 09:00 extrasunny, `cheat camera 1.1064 -0.0245`.

The bloom / depth-of-field layer (frame trace at 3x):

1. 2x2 averaging downsample resolve of the HDR frame -> `1C80B000` (640x360)
2. `rage_postfx/7`: 2x2 max downsample (taps at +-0.5 texel) -> 320x180, resolved to `1C9EB000`
3. `rage_postfx/8`, `/9`: separable blur, 7 taps -3..3 texels in x, then y, each adding
   `0.172 * w * max(tap - centre, 0)` (w 0.9, 0.8, 0.7): only brighter neighbours spread -> `1CA63000`
4. the composite (`rage_postfx/12`) blends `1CA63000` as bloom and depth of field

The luminance chain (`/3`, `/4`, `/5`, `/6`) reduces the same downsample.

The blur taps are scaled to guest texels (`g_FetchScale`), so they land k host texels apart, but
at scale k every image of the chain still had k times the console's detail. A bright edge came out
as 7 copies k host pixels apart, in x and then in y. The dump after `postfx/8` showed the lamp
post as several vertical copies.

Fix: the chain is kept at guest resolution at integer scales 2-4, as the console has it:

- Downsample resolves (the 4x MSAA view of a 1x surface) go to a guest-resolution texture, each
  texel the average of its 2k x 2k host block.
- A draw is a reduction pass when a fetch constant its pixel shader declares points at such a
  texture (or at the result of another reduction) that is no smaller than the draw's viewport.
  Its surface is resolved at guest resolution too. The composite magnifies the 320x180 bloom onto
  the 1280x720 scene and so is not one. Neither is the mirror quad.
- A reduction pass is still drawn at the internal scale from guest-resolution inputs. The host
  pixel at each guest texel's sample position (`k * p + k / 2`) holds exactly the console's value:
  `postfx/8` at 3x against the pass emulated in numpy at 320x180 differs by 0.03 % there, by
  1.9-4 % at the other 8 phases and by 1.8 % for the 3x3 average, which is a visibly softer bloom.
  So those resolves take that pixel (downsample shader, bit 27 clear, select 1-3).

At 3x the bloom layer's high-frequency content now matches 1x (mean |x - 3x3 blur| / mean 0.040,
1x 0.041; the box-averaged first attempt had 0.018). The chain's textures are guest-size and the
1x path is unchanged (the scale must be an integer >= 2). At 1.5x the chain stays scaled.
`RELIBERTY_XENOS_POSTFX_SCALED=1` restores the scaled chain for A/B.

## Boat spray blinking: a framebuffer without the draw's depth target (2026-12-17)

Driving a boat (bookmark `2026-12-17 02:27`, a `jetmax` from `spawn_car`), the spray behind it
showed for single frames and was missing otherwise. Dark patches came and went on the water, and
distant lamps faded at the same moments. v0.9.0 does the same, so it is not a recent regression.

The spray is `gta_rmptfx_litsprite` (quad lists, depth tested, no depth writes). Its draws were
issued and translated every frame with the same state, vertices and constants, and the vertex
shader emulated on the traced inputs (`tools/shaderemu`) put the quads on screen in every frame.
Still, a frame dump right after the first particle draw (`after gta_rmptfx_litsprite`, pixel shader
forced magenta) had them in only 2-4 of 16 frames. The draw was lost whatever it did: with depth
test, culling and clip planes off, and even with a vertex shader override that drew a fixed
rectangle from `SV_VertexID` alone. What followed it was the framebuffer bound for the draw: when
the spray showed, it was the one for (scene colour, scene depth); otherwise it was another one.

`FlushRenderStateForRenderThread` leaves the depth target out of the framebuffer when a draw has
depth and stencil off (and the colour target when it writes no colour), the same as
`SanitizePipelineState` does for the pipeline's formats. But `SetFramebufferImpl` only picks a
framebuffer when `renderTargetAndDepthStencil` is dirty, and that flag follows the bound surfaces,
not whether the draw uses them. A depth-tested draw after a depth-less one on the same surfaces
kept the colour-only framebuffer, so its pipeline (with a depth format) did not match the render
pass, and RADV drew nothing. The draw before the particles changes from frame to frame, hence the
blinking. The framebuffer is now picked again whenever the colour / depth pair the draw uses
changes: the spray shows in 16 of 16 screenshots and the dark patches next to the boat are gone
(13 of 16 dumps of the first particle draw have it, against 2-4 before), at 5-20 more framebuffer
changes per frame. Other depth-tested draws after depth-less ones were exposed the same way; the
fading distant lamps are probably among them (not checked separately). `RELIBERTY_XENOS_KEEP_FRAMEBUFFER=1` restores the old rule for A/B.

## Sun shadows after a live resolution switch (2026-12-19)

User report: starting at 4K, switching to 720p and back to 4K sometimes left the sun shadows
malformed and misplaced, most visible while driving, until the next switch.

- **Repro** (HTPC, headless, `road-corner`, 3x): `resolution_scale` 1 and then 3 while the world is
  drawn breaks every run; the same switch during the loading screen never does (the first sun
  shadow pass then already runs at the final scale). The sun map's R32F resolve texture was
  3840x3840 (the scene's 3x) instead of 2560x2560 (the map's 2x).
- **Cause:** the switch drops every surface, and they are created again at first use. The game
  clears the shadow map through a 640x640 4x MSAA view; that clear reaches the 1280x1280 surface
  only through its twin (`EmulateClear`), and the twin was only looked up at the clear. In the first
  frame after a switch in gameplay the shadow pass is the first thing drawn, so the 1280 depth
  surface did not exist yet: no twin clear, so the pass never started (`SunShadowClear`), and its
  depth and colour resolves read the 3x scene surface. Resolve textures are keyed by address, size
  and format, not scale, so the map's textures stayed at 3x, and from the next frame on the 2x
  stand-ins were resolved into them.
- **Fix:** a pending twin clear keeps the keys of twins that do not exist yet and looks them up
  when it is flushed (the next draw on the twin creates it first). Clears whose twin never appears
  are dropped at the next resolve or swap, as before.
- **Tree crowns.** After any switch, trees cast no sun shadow: the crown cards sample a 64x64
  impostor the game renders and resolves once per tree and keeps using, and the switch had dropped
  that resolve, so the cards sampled guest memory. Colour resolves still mapped by address at a
  switch are now kept at their old scale (`g_carriedResolves`) for fetches of the same size, and
  released at the next resolve to that address. A resolve fetched under several addresses (tiled)
  and depth resolves are made again every frame and are not kept.
- **Checked** (HTPC, 3x): the shadow-map dump after 1x -> 3x in gameplay matches an unswitched run
  except for small differences (0.4-0.5% of texels differ by more than 5%; 2.3% before the crown fix,
  with the crown missing); six 1x/3x cycles on foot and four while driving (`TASK_CAR_DRIVE_WANDER`)
  without misplaced shadows; a run left at 1x; no crash or validation messages.
  `RELIBERTY_XENOS_SHADOW_MAP_SCALE=0` (no stand-ins) also hid the misplaced shadows, which is how
  the stand-in path was found.

## Phone keys and drive-by aim on the keyboard (2026-12-18, issue #10)

- **Script pad.** The mission scripts, the phone among them, read pad buttons, not CControl
  actions: `IS_BUTTON_PRESSED` (`0x82593130`), `IS_BUTTON_JUST_PRESSED` (`0x82593178`) and
  `GET_PAD_STATE` (`0x82593630`) go through `sub_82592940` / `sub_82592AA0` (pad, button). Those
  read a CPad of 188 bytes per pad at `0x82ACBD60` (pads 0-3 all mean the player's pad, its index
  at `0x82A22D04`; 4 and up a pad at `0x82ACC050`): one int per button in the new state at +4 and
  the old one at +84. The button numbers are the PAD_BUTTON order (0-3 the sticks, 4 LB, 5 LT,
  6 RB, 7 RT, 8-11 d-pad up / down / left / right, 12 Start, 13 Back, 14 X, 15 Y, 16 A, 17 B,
  18 / 19 the stick clicks). So Enter and Backspace (MENU_ACCEPT / MENU_CANCEL) did nothing to
  the phone. The keys now press A, B and the d-pad in those two lookups only, so the actions the
  pad layout puts on them (sprint, reload, weapons) stay off. Measured in a car headless: Up takes
  the phone out, Enter opens its menu, Backspace goes back, Backspace again puts it away.
- **Drive-by.** `sub_82442D38(ped)` is the trigger held: in a vehicle VEH_ATTACK (VEH_ATTACK2 in
  vehicles of type 4), on foot ATTACK, ATTACK2, AIM and others. The player's in-vehicle control
  (`sub_8234AD58`) starts the drive-by on it. The drive-by task (type 1049, update
  `sub_82447DE8(task, ped)`) is a state machine at +68: 2 starts (`sub_82444C28`, "may shoot
  now", must say yes to go on), 4 aims and shoots (the other states not looked at). In state 4 the
  fire flag +73 is set when the aim is on target, then cleared again unless VEH_ATTACK itself is
  held (read directly, not through `sub_82442D38`). `sub_82442C60` (task 1049 in state 4 with +73)
  and `sub_824436D8` read it and shoot.
- **Aim without firing.** With `Key_VehAim` held and the player in a vehicle, `sub_82442D38` sees
  VEH_ATTACK held. The drive-by starts and stays in state 4 with +73 at 0: the arm and gun are out
  of the window and nothing is fired (task log: state 4, fire 0 for 9 s; ammo unchanged), until
  the fire key is held too (fire 1, shots). Forcing `sub_82444C28` to say no instead kept the task
  in state 2, where the gun never comes up.
- **Reticle.** The player's reticle and weapon HUD (`sub_8212C320`, no arguments, ped from
  `sub_822FDDA0(0)`) show in a vehicle with a drive-by task (1049, or 733) while VEH_ATTACK is held
  and VEH_CINEMATIC_CAMERA isn't, read directly. With `Key_VehAim` it sees VEH_ATTACK held as
  well: the circle and the ammo show while aiming (550 / 50 until the fire key, then 45 and 42).
  The HUD's draws themselves are `sub_82199E88` (components) and `sub_82198988` (quads).
- **Keypad 8 in vehicles.** Keypad 8 is lean forward / helicopter pitch (VEH_MOVE_UP) and, with
  the keypad acting as the d-pad, Up (take out phone, menu up). While the player drives (the ped
  from the player info at `0x82C51C10[*0x82A2CFC8]` +1384, ped+568 bit `0x20000000`, the vehicle at
  ped+2656, its driver at vehicle+3904), the keys of the steering and lean / pitch bindings don't
  press the phone and menu arrows, and a key held that way stays off until released, so leaving the
  vehicle with it held doesn't take out the phone.
- **Changed defaults.** `config.toml` is written with every binding (at startup's first save, on
  exit, on every settings change), so new defaults never reached existing configurations.
  `Config::Load` moves bindings still on their v0.9.0 default to the new one once
  (`KeyboardMouse.BindingsVersion` 0 -> 1); changed bindings stay.
- **Checks (2026-12-20, 720p and 4K, headless).** With `AUTOKEY` `key:<keys>` (through the
  bindings) on this branch and the pad on main at the same times, the same frames: weapons on foot
  (fist, pistol, fist, SMG), the phone in a car (home, menu, back, away), the pause menu (open, map
  mode, back, close). In the test save the player can't switch weapons or take out the phone until
  he has moved once after the setup, on the pad as well. The pad's LB drive-by fires the same
  (550 -> 536).

## Button prompts for PlayStation pads and the keyboard (2026-12-31)

`src/patches/gta4_button_prompts.cpp`, pictures in `src/ui/button_glyphs.cpp`. GTA IV's addresses; EFLC's
functions have the same instructions (`recomp/config/eflc-us/`).

- **Tokens.** Texts name buttons as `~PAD_A~` or by action, `~INPUT_PICKUP~`. `sub_821DC1E8` (the text
  after the first `~`) returns 256 + n for a button (n in the order of `[BUTTONS]` in
  `common/data/fonts.dat`: arrows, d-pad, left stick, right stick, A 28 .. BACK 37, accept, cancel),
  1000 + n for a radar blip, 296 and up for HUD colours, else the letter. `INPUT_*` goes through the name
  table at `0x82A233A0` (86 entries of 44 bytes, in the order of the actions in `gta4_actions.inl`) and the
  pad layout chosen in the game. `INPUT_PHONE_ACCEPT` / `_CANCEL` are not in the table: always A / B.
- **Drawing.** Measured in `sub_821DD718`, drawn in `sub_821DE770` (advance) and `sub_821DBDC0` (quad), with the
  text's state at `0x82A24268` (+12 / +16 scale, +20 colour, +32 the shadow pass, +44 the code: n + 1 for
  a button, 1000 + n for a blip). Buttons use the sprites at `0x82B8E500` (pointers to the textures of
  `buttons_360.xtd`, 64x64 DXT5, loaded by `sub_821DE390`) and the widths at `0x82B8E458` (`fonts.dat` / 512); every
  quad is 0.06558 of the screen times the scale, whatever the texture's size. Blips are not drawn
  in the shadow pass.
- **Ours.** The parser returns 2000 + n, which the game takes for a blip (same advance as a button);
  hooks widen the advance and the quad by the picture's aspect ratio and send it down the buttons'
  path with our sprite. The textures are linear `k_8_8_8_8` in guest memory with headers copied from the
  A button's, so the bridge draws them like any other. Texts are parsed again every frame: a change
  of device or binding shows at once.
- **Which device.** The last key that is bound to an action, or pad button or stick; not the mouse,
  which a pad's gyro may be driving. Without a pad, the keyboard. `[Input] ButtonPrompts` fixes one.
- **Looking at a text without playing to it** (dev builds): the live file `script_cmd` with
  `PRINT_STRING_WITH_LITERAL_STRING_NOW "STRING" "Press ~INPUT_PICKUP~ ~PAD_A~" 60000 1`. Keep it short: a text of
  119 characters crashes GTA IV, with its own prompts as well. The game's own, up to 257 long, are fine:
  `PRINT_HELP_FOREVER "WD_BODY"`.
- **The keys work where the scripts read the pad.** A key prompt for `~PAD_X~` or a stick would be a lie
  if only the pad moved it, and the scripts read far more than the d-pad, A and B (which keys pressed
  since issue #10): darts, pool, vendors, wardrobes, taxis, the strip club, vigilante and most friend
  activities use LB / LT / RB / RT / X / Y / Back / R3, and 32 scripts of GTA IV, 66 of TLAD and 53 of
  TBoGT read the sticks. `GTA4Controls::ScriptButtonAction` gives the action whose key stands for each
  button (pause menu, vehicle, on foot), for the prompts and for `sub_82592940` / `sub_82592AA0` alike.
  In a vehicle Pickup's key presses LB too. `IS_CONTROL_PRESSED` and `IS_CONTROL_JUST_PRESSED` read CControl
  and worked, but for the menu actions 79-84, which keys press in the pause menu only: the scripts now see
  those too (`sub_82592F40` / `sub_82592FB8`; the TV's volume is 83 / 84).
- **Sticks.** `GET_POSITION_OF_ANALOGUE_STICKS` (`sub_82593668`) and buttons 0-3 read -128..127, right and
  down positive, 0 inside the dead zone. The movement keys (in a vehicle steering and lean) are the left
  one, the look keys and the mouse the right one. The mouse counts only while the keyboard is the device
  in use: next to a pad it may be a gyro, which must not push the scripts' stick.
- **Two CControls a frame.** `sub_821EEA40` runs twice a frame for pad 0: the player's CControl
  (`0x82ACC138`), then the one at +4220. The scripts' pad moves on with the first only. It used to do so with
  both, which made `IS_BUTTON_JUST_PRESSED` false for every key (0 of 46 reads under quick taps, 9 of 46 now).
- **Reading what a script sees** (dev builds): `script_cmd` with `IS_BUTTON_PRESSED 0 14` or
  `GET_POSITION_OF_ANALOGUE_STICKS 0 &i &i &i &i`, with keys held by `AUTOKEY`.

## Temporal anti-aliasing took the whole screen for a character (2026-12-31)

Far wires, poles, railings and roof edges flickered with TAA + edges, worst at low resolutions.

- **Cause.** The pass tells characters and vehicles by stencil and caps their history weight at 0.5 with
  the clip-box union off. It read the stencil of the depth resolve the composite samples, and that is not
  the G-buffer's: the lighting restores the scene depth from the G-buffer's resolve (`deferred_lighting/53`,
  `ProcRestoreDepth`) and leaves 0xFF on geometry and 0x80 on sky. So 95-100 % of the screen counted as a
  character in every place tried (day, night, indoors): two frames of history, no sub-pixel protection.
- **Material numbers.** Bits 0-2 of the G-buffer's stencil are a number, not flags: 0 world, 1 pedestrian,
  2 vehicle, 3 foliage, 4 ground; bit 3 interiors, bit 7 the player. The old `& 3` took foliage too.
- **Fix.** `RestoreDepthArgs` knows both surfaces, so the G-buffer's resolve is remembered per depth surface
  (`g_taaMaterials`) and goes with the view to the composite (`TaaView.material`). Now 2-11 % is dynamic.
  Without a material the pass treats nothing as moving.
- **Union.** The box spans the last three frames' 3x3 with the camera moving as well, each found by its own
  reprojection, but only a 3x3 that holds a surface nearer than this pixel: that is what a line missed by
  this frame's jitter leaves there. A nearer surface that would not still be at this pixel (a pole that
  moved on) leaves the whole box out; rejecting only the nearer texels was not enough, the distance blur
  spreads colour past the depth edge.
- **Trails behind cars.** The first version took any 3x3. A passing taxi then trailed its shadow and the brake
  lights' glow in three steps, one per frame of the box: they move without any geometry of their own, so
  neither depth nor stencil gives them away. Leaving out only the boxes with a vehicle in them changed
  nothing; the depth condition above did. Boxes of characters and vehicles are stored without a depth, so
  they never count. Test with something that moves past a still camera, not only with a moving camera.
- **Sharpness.** The history kernel is a cardinal spline with tangent 0.75, and the current frame's filter is
  tighter from one pixel of motion on. What is shown (not the history) is sharpened by the history's detail
  against a B-spline of the same texels, inside the clip box: walking, 0.80 -> 0.99 of the reference's
  Laplacian energy. Live file `taa_sharpen`. (The limit and the amount changed since, see the next section.)
- **Matrices.** This frame's inverse times each previous matrix is composed in double precision on the CPU.
  Through the world position in the shader, a still camera's history was read up to 0.01 pixels off every
  frame. No difference in sharpness was measured; the shader has one matrix less to multiply.
- **Cost.** The previous frames are kept as 64-bit boxes (colour range, nearest depth and where it was), not as
  images. Accumulation on a laptop iGPU (Radeon, Phoenix): 1.2 -> 1.8 ms at 1x, 3.9 -> 6.4 ms at 2x. Each
  stencil read costs about as much as a colour read there; nine of them were 2.6 ms at 2x, so only two are left.
- **Measured** on recorded frames (`taa_record`) at 1x against a supersampled reference built from the +-10
  frames around each, old pass -> new pass with sharpening (the shader's maths offline): mean change between
  frames that the reference does not have, on the 4 % of pixels with the most contrast; the share of those over
  8 levels; Laplacian energy; how far just-uncovered ground beside a car is off, in levels.

  | scene | flicker | over 8 levels | sharpness | beside a car |
  |---|---|---|---|---|
  | road, walking | 3.65 -> 2.43 | 10.2 -> 4.2 % | 0.93 -> 0.99 | 0.95 -> 1.71 |
  | Broker, walking | 3.55 -> 2.33 | 9.6 -> 3.3 % | 0.96 -> 1.02 | 0.85 -> 1.55 |
  | alley, turning | 4.08 -> 2.80 | 13.4 -> 6.5 % | 0.96 -> 1.10 | 0.47 -> 0.89 |
  | road, still | 3.09 -> 1.06 | 8.7 -> 0.6 % | 0.91 -> 1.49 | 0.47 -> 0.93 |
  | taxi leaving, day | 3.08 -> 1.13 | 8.5 -> 0.7 % | 0.90 -> 1.37 | 0.64 -> 1.22 |
  | taxi leaving, night | 1.25 -> 0.43 | 1.8 -> 0.4 % | 0.90 -> 1.44 | 0.23 -> 0.47 |
- **What is worse than before.** The thin pixels are further from the reference, mostly by the sharpening (the
  reference is soft), ground uncovered by a car settles a little slower (last column), and
  the thinnest far wires are fainter while walking.
- **FSR.** FSR 4 has Vulkan only as prebuilt Windows DLLs (SDK 2.4). FSR 3.1 and Arm ASR are open, but want
  linear colour before the tonemap, object motion vectors and the HUD drawn at output size. FSR's luminance
  instability test, tried offline on the same frames, added almost nothing to the union. What they would add
  is temporal upscaling of a low internal resolution to the screen's.

## Distant facades flickered with the jitter's own cycle (2027-01-01)

At -51.21 -340.74 14.33, heading 1.4, looking up the street at noon, the distant towers flickered with the
camera still, by up to 70 levels and exactly every 8 frames: 213 160 162 229 216 166 208 171, and again.

- **Cause 1, the clip.** A window grid finer than a pixel gives each jitter phase another value, with no surface
  nearer than the facade. The union's depth condition (against trails behind cars) left those out, so the
  history was clipped to the current 3x3 every frame.
- **Cause 2, the sharpening.** Its limit was the clip box, which jumps with the jitter: the shown image flickered
  about twice as much as the history. `taa_record` saved the history, so the recordings did not show it;
  now it saves the image shown.
- **First fix, replaced in the next section: the range seen.** What only repeats is told from what changes by the 3x3's mean luma. An RGBA8 target
  keeps its range over the jitter's last cycle and over the current one, the history's alpha counts the
  frames. Within the range, and with two cycles in a row that agree, the history is not clipped. Outside it
  the range is learnt again. Parked cars count while the camera is still; people never do.
- **What did not work.** One cycle instead of two: a fading tail light's glow was learnt as the range and trailed
  at night (0.55 -> 1.75 levels beside the car). The raw pixel instead of the 3x3's mean: more trails.
  Comparing the history's local mean with the current one, without a range: no gain.
- **Union.** Beyond about 90 m (depth 0.0005) any older box counts, where a trail is a pixel or two long. A near
  pole that moved on still leaves its box out.
- **Sharpening.** Limited by the history's own texels and a quarter of their range, amount 0.6 (was 1): as sharp
  as before with the camera still (Laplacian 6.1, before 6.2).
- **Measured** in the game at 1x against the previous rule on the same frames (offline), as in the section above.
  Share of the changes over 8 levels: this street still 1.79 -> 1.03 % and walking 1.42 -> 1.11 %, in the
  afternoon 2.44 -> 2.26 %; road, walking 4.89 -> 4.69 %; Broker, walking 4.37 -> 3.89 %; alley, turning
  5.65 -> 5.39 %; taxi by day 0.90 -> 0.53 %, by night 0.24 -> 0.06 %. Only the surfaces beyond about 50 m
  of this street: still 0.88 -> 0.12 %, walking 1.39 -> 0.33 %. Traffic moves these by about 0.5 points between runs.
- **Cost.** None measurable: 1.78 ms at 1x and 6.7 ms at 2x before and after (the same iGPU); 8 bytes a pixel more.
- **Still there.** Near detail while walking or turning improves little: the phases there never repeat exactly.

## Temporal AA ghosts of what has no material of its own (2027-01-01)

With the two sections above in place, a taxi's lit roof ad left copies of itself behind, like smoke, and automatic
fire left a ghost of its flash, with a dark hole in the next flash. The pass before them did not show this, because it took
the whole screen for a character and kept little history anywhere.

- **What the stencil and the depth miss.** The roof ad and car windows are blended: their pixels have the depth and the
  material of the street behind them. The phone and the gun in a hand are drawn with the material of the scenery
  (0), not that of a pedestrian. Flashes, sparks and smoke have neither.
- **Cause 1, roof ad.** Beyond 90 m any older box counted in the union. The ad has the depth of the distant street,
  so three frames of it stayed allowed behind the taxi, and the street's colours in the ad itself.
- **Cause 2, phone and gun.** With the camera still, the union's test whether a nearer surface is still there
  always passes (it only sees parallax): three copies beside the hand.
- **Cause 3, flash.** A flash every 5-6 frames keeps the range seen open from black to white, two cycles agree,
  and the pixel counted as steady: the flash was averaged away and then stayed.
- **Fix, the repeat test.** Instead of a range, an RGBA16_UINT target keeps the 3x3's mean luma in each of the jitter's
  eight phases. The same value as one cycle ago (within 3 levels and a quarter of the cycle's swing, at most 8, more in motion)
  for two cycles: steady, the history is not clipped. Another value: something changed, and no older box
  counts for the next four frames. The 90 m rule is gone.
- **Fix, the average starts over.** A history clipped by more than 4 levels (fully from 20) loses its weight, which then
  grows as 1/2, 2/3, 3/4. Clipping alone left the nearest colour of the 3x3 there, fading at 0.88-0.97 a frame.
- **Measured** in the game at 1x. Pixels that changed lately and are over 40 levels off the current image's 3x3 mean:
  gunfire at night 4.01 -> 0.02 %, by day 0.96 -> 0.02 %, the taxi crossing the street 0.09 -> 0.01 %. Pixels
  over 25 levels outside the current 5x5, new pass against the old rule replayed on the same frames: driving 296 -> 2,
  shooting while turning 1031 -> 39. What is left is thin detail that one phase misses, and a few pixels for one frame after a flash.
- **Flicker**, same frames, share of the changes over 8 levels (in brackets half the history everywhere, as the original pass
  had it, but with the new sharpening, which makes it worse than that pass was): street still
  0.14 -> 0.14 % (22.6), walking 2.04 -> 2.44 % (14.4), driving 5.10 -> 5.50 % (13.0). The price of the 90 m rule.
- **Cost.** 1.80 ms at 1x and 6.3 ms at 2x, as before; 8 bytes a pixel more for the two targets.
- **A rifle fires every 8 frames at 60 fps** (134 ms), the jitter's own cycle. With the offsets in the same order
  every cycle, each flash met the same phase, passed the repeat test, and was averaged away again: up to
  72 800 pixels a frame over 40 levels off. The recordings above ran at 30 fps, where it is 5 frames. The
  order now changes every cycle (`TaaPhase`: index XOR 0, 5, 3, 6) and a pixel is steady after two cycles, not
  one. By simulation no steady rate from 2 to 30 frames passes; with one cycle, or other orders, some do. The
  swing's share of the tolerance is capped, or a flash let the glow around the next one pass.
- **Measured at 60 fps**, held fire, worst frame, pixels over 40 levels off: rifle at night 72805 -> 49, SMG 52,
  Micro SMG 22, carbine 22, rifle while turning 55, short bursts 35. This street, flicker: still 0.07 %, walking 1.47 %.
  **Test at the frame rate that is played:** run one game at a time (three at once ran at 20-30 fps).

## Anti-aliasing never ran in the episodes (2027-01-01)

Neither the edge blending nor temporal AA did anything in Episodes from Liberty City, whatever the settings said.

- **Cause.** Both look for the final composite by its shader's name, `rage_postfx/12`-`19`. The episodes draw with
  their own file, `loose/rage_postfx_e2` (both of them; `_e1` has the same numbers up to 29 and was not seen in use).
- **The shaders.** 0-25 have GTA IV's numbers and names. New are 26-29, the composites with film grain
  (`PS_GTACompositeNoise` ..., The Lost and Damned), and 30-31, without bloom (`PS_GTACompositeNoBloomE2`, `...MBNoBloomE2`,
  seen in The Ballad of Gay Tony). `GetFinalComposite` has their input slots.
- **30 takes no depth.** The fog pass just before it (21, slot 0) does, so its texture is remembered for the frame.
- **Film grain.** It is added before the tone map, new in every frame, so temporal AA averaged it away: on a flat wall
  the change from frame to frame dropped from 2.6 to 0.17 levels. Now the composite draws with `NoiseParams.z` = 0
  while temporal AA runs, and the pass puts the same noise on the image it shows, not on the history (`TaaGrain`,
  `AddGrain`): `(noise.z - 0.5) * 1.1 * NoiseParams.z * Exposure * ToneMapParams.y / adapted luminance` is a grey added to
  the tone-mapped colour, so the shown colour is taken back to its luma before the grading, and graded again with the
  grain. Against the composite's own formula at most 1 level off; on the wall 2.16 levels per frame, the composite's
  own grain 2.17, with the same grain size. About 0.3 ms at 1x on a laptop iGPU (Radeon, Phoenix).
- **Display > Noise Effect** (`PREF_EPISODIC_NOISE_FILTER`, The Lost and Damned only) decides: off, nothing is added.
  Checked both ways in the menu and after a restart. The game saves it in the profile settings when the menu closes.
- **Checked** in both episodes at 720p: the materials are GTA IV's, no frame without its inputs while moving and while
  switching the scale and temporal AA; held rifle fire at 60 fps in The Ballad of Gay Tony, 121 pixels over 40 levels
  off in the worst frame.
- **Still by GTA IV's names only:** debug switches (`XENOS_FIXED_EXPOSURE`, `XENOS_EXPOSURE_SCALE`, the frame summary's exposure).

## A freeze every 30 seconds: frame threads that touch a slow disk (2027-01-01)

Single frames of 130-230 ms on a Windows machine, otherwise at a steady 60 fps, in the same walk about every 1800 frames.

- **What stops.** The game's folder was on a btrfs volume, which Windows reaches through the WinBtrfs driver. It commits
  every 30 seconds (`FlushInterval`), and a write, an open or only asking whether a file exists waits for the commit. A
  probe without the game, one call of each kind every 5 ms: all three blocked together for 41, 56 and 51-67 ms, 30 s
  apart. Reads of an open file, and anything on an NTFS volume, did not. While the game runs a commit takes 115-214 ms.
- **Live files** (dev builds only): the command processor and game threads asked for the trigger files (`trace`,
  `screenshot`, `no_traffic`, ...), some of them in every frame. This alone is enough for a freeze at every commit.
  Now a thread lists the directory every 50 ms and `Debug::LiveExists` / `Debug::OpenLive` ask that list; only a
  file that is there is looked at on the disk.
- **The log**: every line was written by the thread that logged it, and the game thread logs in almost every frame. Release
  builds have this too when their output goes to a file. Now `src/os/file_writer.h` queues the lines, and the
  records of new pipelines from the render thread, for a thread of its own. A write held up for 50 ms or more leaves
  `[Disk] held up a write for N ms` in the log. The log of each run (`src/reports/run_log.cpp`) goes the same way. Exits
  and the crash handlers call `os::file_writer::Flush`; a game that is killed can lose the lines of its last moment.
- **Measured on Windows** (4K, `walk-out2`), slowest frame of the 300 around a commit in a quiet stretch: 130 ms before,
  143 ms with only the log change, 30 ms with both, with the disk held up for 115-138 ms in all three. The first commit
  of each run fell among the shader compiles of an empty driver cache (frames of 170-190 ms with or without a commit),
  so its maximum says nothing; with both changes it added no time to its 300 frames.
- **Measured on Linux** with every file access held up for 150 ms every 10 s (720p): 152 ms each time with only the log
  change, 24 ms at most outdoors with both, and only the writer thread held up.
- **How to find such calls:** an `LD_PRELOAD` library that holds up `open`, `stat`, `fopen`, ... in the game's folders for
  a moment and logs thread and path. Delaying only the output one suspects hides the others.
- **Still on the calling thread:** the few `fprintf(stderr, ...)` lines (at the start and on errors), a live file
  that stays there (`frame_timeline`, `taa`, ...), and the game's own files: opened when it loads, not seen in the walk.
- **Compare one run at a time:** two at once shared the GPU and made the fixed build look slower (31 against 21 ms).

## A comb on sun shadow edges with temporal AA (2027-01-02)

Every other pixel column differed along sun shadow edges, subtle at normal size, on every GPU. In v0.10.0 temporal AA hid it.

- **Cause.** The sun passes (and the 53 forward-lit shaders with the same code) turn their four taps by an angle taken from
  the pixel's position, `3 * x + 7.137 * y` radians. 3 is nearly pi, and opposite taps have different radii (4, 3,
  1, 2 parts at 90 degree steps), so neighbouring columns sample opposite sides. The jitter moves the scene and not the pattern,
  so accumulating raw frames keeps it, and sharpening makes it stronger.
- **Why v0.10.0 hid it.** It took the whole screen for a character (see "Temporal anti-aliasing took the whole screen for a
  character") and blended the 3x3-filtered frame everywhere. With `taa_dynamic -1` it shows the comb as well.
- **Fix.** While temporal AA accumulates, `SHADOW_ROTATE` (`shader_common.h`, put before the compares by `patchShadowCompares`)
  turns the taps further, by an angle for each of the jitter's eight phases (`ShadowRotation`, `g_ShadowRotation` at
  412). Their centre is `(x + 2w) / 3`. The same phase always has the same angle, so the test for what only repeats still holds.
  Odd phases are half a turn from even ones, so that two frames in a row already cancel most of it. `xenos_taa_ps` is unchanged.
  Draws that are not accumulated (temporal AA off, other depth surfaces, after the composite) keep the game's angle.
- **Measured** at 1x, strength of the column pattern on the road at `900.19 -503.89 15.09`, heading 283.7, 12:00 (mean, 95th percentile):
  v0.10.0 0.54 and 2.4, before 0.91 and 4.8, now 0.43 and 1.9; without temporal AA 1.0 and 5.0.
- **What temporal AA had to keep**, kernel turning against not, in the same build (live file), at 1x: distant facades up the street,
  camera still, 0.08-0.10 levels a frame either way; rifle held with a flash every 8 frames, pixels over 40 levels off in
  the worst frame 29 against 37 at night and 27 against 31 by day; the lit taxi crossing 14.9 against 15.0 such pixels a
  frame by day, 57 against 52 at night, with other traffic around it.
- **Price.** Walking in the el-train's shade flickers about 8 % more (three walks: 3.5, 3.0, 4.1 levels a frame on the
  4 % of pixels with the most contrast, against 3.2, 2.9, 3.8; raw frames 13-15). Turning there: 2.32 against 2.30.
- **Cost.** None: the sun pass takes 0.49 ms at 1x either way (laptop iGPU, Radeon, Phoenix).
- **Switch:** live file `shadow_rotate`, 0 for the game's angle.
