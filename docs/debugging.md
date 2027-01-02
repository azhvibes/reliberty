# Debugging

Dev builds (`*-dev` presets) include the debugging tools; release builds compile them out. Logs and
crash reports are in every build.

## Logs and crash reports

Every run of a game makes a folder `<yyyymmdd-hhmmss>-<game>` in:

| | |
|---|---|
| Linux | `~/.local/share/reliberty/logs/` (`$XDG_DATA_HOME/reliberty/logs/` where that is set) |
| Windows | `%LOCALAPPDATA%\reliberty\logs\`, that is `C:\Users\<user>\AppData\Local\reliberty\logs\` |
| Portable mode | `logs` next to the executable |

It holds:

| File | Content |
|---|---|
| `log.txt` | the log, with seconds since the start: build, system, processor, memory, settings that are not the default, GPU and driver, then what the game and the engine log. What libraries print to stderr is in it too (Vulkan errors such as `vkQueueSubmit failed`) |
| `log-later-1.txt`, `log-later-2.txt` | only of long runs: `log.txt` stops at 8 MB, and what follows goes to these two in turn, so the start and the last 8-16 MB are kept |
| `crash.txt` | after a crash: signal or exception, the address, the thread, registers, the call stack and the guest's registers and stack |
| `crash.dmp` | Windows, after a crash: a minidump (stacks, registers, modules; no heap, no game data) for WinDbg or lldb |

- A log that ends with `Ended normally` is one of a run that was quit. Without that line and without
  `crash.txt` the game was killed, or hung and was ended by the user.
- **Keep logs** in PC settings > General (`KeepLogs` under `[System]`, default 10) is how many runs are
  kept. When there are that many, the oldest are removed before a new one is made. `-1` (All) removes
  none; `0` (Off) writes no logs and no crash reports, and on Windows leaves a crash to the system's own
  error reporting. What is there already stays when it is turned off.
- The home folder is written as `~` and the user's name in other paths as `<user>`. `crash.dmp` is not
  cleaned: it can contain paths.
- Windows: with stderr sent to a file or pipe, what libraries print goes there and not into the log.

**Reading `crash.txt`.** Addresses are `module+offset`, with the function for the executable's own code:
`reliberty-builder` and `tools/build` leave the symbol table in the executable, and the crash handler
looks the names up in it, so nothing of the player's build is needed. Names are mangled (`c++filt`);
`_Z12sub_82120000R10PPCContextPh` is the recompiled guest function at 0x82120000. Small functions
are inlined into their callers, and functions without a symbol show as the one before them with a large
offset.

**How it works** (`src/reports/`). `run_log.cpp` is the folder and the log, whose lines the file writer's
thread writes (`src/os/file_writer.h`); a crash waits for it, 2 s at most. `crash_report_*.cpp` are the
handlers. They run in a broken process: no allocation, no locks where it can be helped, and each part of
the report written before the next is tried. On Linux it is a signal handler on a stack of its own, with a
15 s limit; then the default action follows (a core dump where the system keeps them). On Windows the
crashed thread hands over to two threads made at the start, one for the text and one for the minidump;
then the game ends, without Windows' own error window. Afterwards the launcher shows where the report is
(`reliberty --crash-report <folder>`): on Linux the handler starts it, on Windows the launcher that waits
for the game does, so there is no window for a game started without it.

`test/desktop/crash-test.sh` crashes a dev build in several ways (live file `crash`) and checks the
reports.

## Switches

Set `RELIBERTY_<NAME>` in the environment, or `<NAME>` in a `[Debug]` table of `config.toml`
(the environment wins):

```toml
[Debug]
XENOS_FRAME_SUMMARY = true
```

| Switch | Effect |
|---|---|
| `XENOS_FRAME_SUMMARY` | one summary line per frame (sun draws, exposure, adaptation) |
| `XENOS_TRACE_FRAMES=<n,...>` | full draw trace of these frame numbers |
| `XENOS_TRACE_CONSTANTS=<name,...>` | traced frames (and captures) always log VS/PS float constants, by default for every draw as changes since the previous draw (`tools/trace_constants.py <log> <draw>` rebuilds a draw's full set); with names, only for draws whose shader file name contains one of these, each with all non-zero constants |
| `XENOS_TRACE_VERTICES=<name>` | in traced frames, log every vertex (stream 0, guest words) and the indices of draws whose vertex shader name contains this |
| `XENOS_SHADOW_MAP_SCALE=<scale>` | scale of the sun shadow map instead of the automatic one (the scene's resolution scale, at most 2): `1` the guest 1280 map, `0` the scene's scale (issue #48) |
| `XENOS_SHADOW_HOST_HALF_PIXEL` | offset the sun shadow map geometry by half a host pixel again (old behaviour: a shadow wedge through the followed car at 3x, issue #3); live: `shadow_half_pixel` |
| `XENOS_INTERPOLANT_SHIFT_ALL` | shift the pixel shader interpolants of every draw at scales above 1, not only of draws that sample a resolve (old behaviour: lines along the radar map's tile edges at 3x, issue #12) |
| `XENOS_NO_COLOR_EXP_BIAS` | ignore the RB_COLOR_INFO exponent bias (old behaviour, A/B) |
| `XENOS_CONTIGUOUS_MRT` | old MRT rule: stop binding extra targets at the first one with a zero write mask (A/B) |
| `XENOS_LIGHT_LOG` | one `lights f<n>:` line per frame: the camera (VS c12-c15 of the deferred base pass) and every deferred light volume draw, the stencil-marking draws (colour mask 0) included (pass: `25`, `26`, `27`, `30`, `33`, `35`, `49`; type, position, radius, direction, cone, colour, scissor, depth control, colour mask, vertex-stream and light-constant hashes), to follow the game's light selection over a replay |
| `XENOS_LUM_PROBE` | one `lum probe f<n>:` line per frame (`f<n>` as in the other logs): the scene mean luminance (320x180), the measured and adapted luminance, and the left/center/right thirds of the scene luminance. A light that drops out for one frame covers only part of the screen, so one third drops while the others stay put; such frames also get a `lum dip f<n>:` line (a third below 0.85x its median of the last 5 frames; loading screens show up too) |
| `XENOS_ALIAS_LOG` | one `alias f<n>` line per frame at the first main-scene depth use: the depth resolve's colour/depth write serials, whether a restore texture is pending, and the path taken (`restore`, `color2depth`, `unimplemented`) |
| `XENOS_PRED_LOG` | one `predskip` line per predicated packet skipped (bin select/mask, shader addresses) |
| `XENOS_TEXTURE_LOG` | one `texlog` line per texture upload (`new`: first use; `changed`: content changed in place, with its age in frames and what noticed) and per change the cache does not look at (`missed`: base level past 256 KB, mip levels); hashes every texture in view completely each frame, so the command processor thread gets slower. Live: `texture_log` |
| `XENOS_DRAW_WATCH=<hex address>[,...]` | one `watch f<n> t<ms>:` line per frame counting the draws that use one of these guest addresses (inside a vertex stream or the index buffer, or the base / mip address of a texture the pixel shader samples): `issued` by the guest, `drawn`, and dropped by path (`noshader`, `nolayout`, `restore`, `stream`, `rect`, `debug` for skip_shader / skip_casters, `dedup` for later tile replays). The watched textures also get `texlog` lines. Tells "the game did not issue it" from "the bridge drew it wrong" for an object that shows late (issue #32). Live: `draw_watch` (same list) |
| `XENOS_DRAW_DIFF[=<n>]` | one `drawdiff f<n> t<ms>:` line per frame: draws, unique draw signatures (first stream, index buffer, count, first texture; shader addresses are listed but not compared, immediate microcode moves every frame), how many came (`+`) and went (`-`) since the previous frame, the same for indexed draws (models; non-indexed sprites and particles move to a new dynamic buffer every frame), and the first 12 (`<n>`) indexed ones of each with their addresses. Hold the camera still and let an object pop in to find its draws, then watch their addresses |
| `TRACE_KEYBINDINGS` | enable the capture key (`=` or `CAPTURE_KEY`) and L3 + R3 (see Captures); off by default |
| `STREAM_TRACE[=all]` | the game's streaming requests (`src/patches/gta4_streaming_trace.cpp`): per second the requests queued / refused (the reader's ring of 16 is full) / read / processed by the main thread, and the time each step took (wait for the reader, the read with its callback, read -> processed, total), the per-frame processor (`sub_826430B0`, 8 ms budget) and the callbacks used; `=all` adds a line per request. Also once a second: the range test `sub_824E1F48` (`range`: entity radius against its model's IDE distance, the focus point against the render camera), the detail scale of the main scene (`lod`: `+2276` x `0x82A2BDA4` = `+2340`) and of each scene the entity worker `sub_82221530` runs for (`lod worker`), and per IDE file the distances as parsed (`[DrawDistance] ...: N models, distance ...`). Issue #34 |
| `THREAD_LOG` | once a second per guest thread that did anything: CPU time, file reads, and the time it spent blocked in sleeps, waits and contended critical sections, the top 4 call sites with two frames above each (`wait@<kernel call>< <caller> < <its caller>`). `entry` is the thread's start function and argument. Finds what paces a thread (issue #34). Live: `thread_log` |
| `STREAM_LOG` | one `[Stream]` line per second with file reads: count, size, time spent reading, longest pause between reads, the three files read most. Live: `stream_log` |
| `DRAWDIST_NO_UNLINK` | keep removed buildings (model index -1) in the main entity list instead of unlinking them before `sub_824E1F48` walks it (old behaviour; A/B for issue #21) |
| `DRAWDIST_NO_CHAIN_GUARD` | disable the repeated-index stops in the 16-bit LOD chains: `sub_828DC5A0` logs `chain stop` and returns distance 0, `sub_828DC650` logs `link chain stop` and leaves its loop on the end-marker path, instead of spinning (A/B for #17 and #21); also `sub_828D9DF0` (`entity chain stop`, returns -1) and `sub_828DC4F8` (`unlink stop`, skips unlinking a node missing from the slot's chain) |
| `DRAWDIST_NO_NODE_GUARD` | log a LOD node released while already free (`node ... released while already free`, with caller stack) but let it through; by default the repeated release is dropped so the free stack never holds an index twice (issue #21) |
| `BOUNDS_NO_SLOT_GUARD` | do not skip a second destroy of the same BoundsStore slot and child array (the `[BoundsStore] slot ... destroyed twice` path; A/B for issue #21) |
| `BOUNDS_NO_CHILD_GUARD` | do not skip a second destroy of the same 0xC0 collision bound (the `[BoundsStore] bound ... destroyed twice` path; A/B for issue #21) |
| `BOUNDS_NO_CLEAR_ARRAY` | keep the freed child array pointer in the BoundsStore slot (old behaviour; the patched path clears slot+48 after the destroy, so a repeated unload cannot walk the freed array; A/B for issue #21) |
| `NO_TRAFFIC[=all]` | no moving cars or pedestrians (the game's density multipliers forced to 0 every frame), so recorded drives replay the same way; parked cars stay unless `all`. Live: `no_traffic` (content `all` for parked cars too) |
| `NO_PIPELINE_PRECOMPILE` | do not compile the pipelines recorded in `pipelines.bin` (user folder) at startup: every pipeline is compiled on the render thread at its first draw (old behaviour, A/B for issue #88). New pipelines are still recorded. The `pipelines:` line of the frame stats shows how many were new, how many came precompiled, and the time compiling took on the render thread |
| `NO_SHADER_PRECOMPILE` | do not compile the shader cache up front, and do not hold the window open while `pipelines.bin` compiles. When the driver advertises fast pipeline-library linking, the game otherwise compiles every cached shader (and then links the recorded pipelines) before the guest starts; without it NVIDIA waits there for `pipelines.bin`, and other GPUs compile that in the background. After gameplay, the `pipelines:` frame-stats line is the check: render-thread compile time near zero means the link was cheap; several milliseconds per new pipeline means fast linking is not fast on that driver |
| `XENOS_NO_TEXTURE_EVICTION` | keep every fetched texture cached forever (old behaviour; overflows the 32768-entry descriptor table after ~20 minutes) |
| `XENOS_QUAD_QUARTER` | old quad-list / triangle-fan index count (only the first quarter of every quad list drawn), A/B |
| `XENOS_KEEP_BOUND_TEXTURES` | old texture binding cache: slots unchanged since an earlier frame stay null (reflections black while still), A/B |
| `XENOS_COMPOSE_PER_FRAME` | old composition of resolve atlases (the local-light shadow atlas) and mip chains (the reflection paraboloid): once per frame, at the first fetch, so they lag the resolves the game makes later in the frame (issue #15) |
| `XENOS_DEPTH_AS_COLOR_EVERY_FRAME` | rebuild the depth-as-colour copy of a depth resolve on every fetch, not once per resolve (A/B for a stale derived copy) |
| `XENOS_PASS_BARRIER=<mask>` | OR these bits into the live `pass_barrier` mask from the start (1 upload, 2 resolve, 4 clear, 8 colour->depth, 16 depth->colour, 32 depth restore, 64 copy region); the headless runner recreates the live directory, so a prepared file does not survive |
| `XENOS_DEPTH_BARRIER` | force a same-layout depth/stencil barrier for every draw (every draw is its own render pass without subpass dependencies, and barriers are only emitted on layout changes) |
| `XENOS_KEEP_FRAMEBUFFER` | pick the framebuffer again only when the bound surfaces change, not when a draw starts or stops using its depth or colour target (old behaviour: a depth-tested draw after a depth-less one on the same surfaces draws nothing; the boat spray and patches of water blink) |
| `XENOS_FORCE_VIEWPORT` | re-send the dynamic viewport and scissor for every draw (A/B for a stale dynamic state) |
| `XENOS_SHADER_OVERRIDE_DIR=<dir>` | replace game shaders that have `<dir>/<pass>_<n>.spv` (see Shader probes) |
| `XENOS_DEBUG_PS_SHADER=<name>` | draw magenta (alpha 1, every target) instead of pixel shaders whose file name contains this, to see where and whether a pass writes |
| `XENOS_DEBUG` | verbose Xenos bridge log |
| `RENDERDOC_FRAME=<n>[,<n>]` | dev builds: trigger a RenderDoc capture at the given render frame (the layer captures the next frame; captures go to `<debug dir>/renderdoc/`). Needs the RenderDoc Vulkan layer (`librenderdoc.so`); its Arch build has no Wayland support, so run the game through Xwayland (`SDL_VIDEODRIVER=x11`) |
| `GPU_PROFILE_FRAME=<n>`, `GPU_PROFILE_DRAWS` | GPU timestamps at every framebuffer change of render frame n, logged as `gpu pass <i>: <ms>` lines and a `gpu profile total`. With `GPU_PROFILE_DRAWS` also after every Xenos draw and the temporal AA snapshot / accumulation: passes above 0.05 ms with their draw counts, then `gpu shader` (the frame's time per vs\|ps pair: draws, indices, slowest draw) and `gpu pass shader` (the same per pass), slowest first. A draw's time runs from the end of the previous draw, so state changes and barriers count towards it |
| `INPUT_RECORD=<file>` / `INPUT_REPLAY=<file>` | record / replay the gamepad, timed from gameplay start (see `test/replays`) |
| `AUTOPAD=<start s>,<end s>,<button>[;...]` | hold a pad button (`A`, `B`, `X`, `Y`, `START`, `BACK`, `LT`, `RT`, `UP`, `DOWN`, `LEFT`, `RIGHT`) between those times, counted from the first input poll: for menus before gameplay, e.g. Episodes from Liberty City's episode selection (`9,9.2,RIGHT;10,10.2,A` starts The Ballad of Gay Tony) |
| `NEW_GAME=1` | count gameplay start (the time base of `AUTOKEY`, `AUTOLOOK`, replays and `CAPTURE_AT`) from the first 3D frames also when no save was loaded, for runs that start a new game |
| `AUTOPRESS=<frames>`, `AUTOSTICK` | press A through the start screens / hold a stick |
| `SETUP=<file>` | at every gameplay start, run the file's lines before anything else: the live-file shortcuts (`teleport dukes_expressway`, `time 22 30 freeze`, `weather rain`, `position`, `spawn_car taxi`, `spawn_ped M_Y_COP`), `script_cmd` lines, `wait <seconds>` and `#` comments. Gameplay start (input replays, `CAPTURE_AT`) moves to when it ends, and the pad reads idle meanwhile. Examples in `test/setups` |
| `LOCATIONS=<file>` | named places for `teleport` (default `locations.txt` in the debug directory; the test scripts pass `test/locations.txt`) |
| `BOOKMARKS=<file>` | the cheats menu's bookmarks file (default `bookmarks.txt` in the user directory, next to the saves) |
| `AUTOLOOK=<start s>,<end s>,<yaw rad/s>,<pitch rad/s>[;...]` | turn the camera 1:1 like the mouse (positive = right / up), timed from gameplay start; each segment adds exactly rate x duration (issue #26) |
| `AUTOKEY=<start s>,<end s>,<action>[;...]` | hold a keyboard / mouse action (names from `src/patches/gta4_actions.inl`, e.g. `MoveUp`, `Sprint`, `Pause`, `MenuRight`, or `VehAim` for the drive-by aim key) between those times after gameplay start, through the same injection as the real keys (issue #6); `key:<keys>` holds keys or mouse buttons instead, through the bindings (e.g. `2,4,key:Keypad 8`, `2,9,key:Mouse2`; issue #10) |
| `CAMERA_LOOK_LOG` | log heading / pitch for every camera update that took a look delta, and `pace d=<yaw> frame=<ms>` for every on-foot camera update (`[CameraLook]`) |
| `PAD_SIM=<ps3\|ps4\|ps5\|xbox>[,<s>...]` | connect a simulated pad of that kind; it only pushes its right stick a little (within the game's dead zone) at those seconds after the start, e.g. to see the button prompts change |
| `GYRO_SIM=<yaw rad/s>,<pitch rad/s>` | synthetic gyro samples at 1 kHz from a level controller turning at that rate (positive: right / up), through the gyro processing instead of the controllers' own; needs `[Gyro] GyroAim = true`; only the aiming cameras turn (`aim cam` / `fps cam` lines with `CAMERA_LOOK_LOG`) |
| `MOUSE_SIM=<yaw rad/s>` | a steady mouse turn, delivered when SDL events are pumped like real mouse motion; with `CAMERA_LOOK_LOG` every frame should get `rate x frame` (pacing check) |
| `CAPTURE_AT=<s,...>` | capture (trace + screenshot + shadow and reflection maps) at these seconds |
| `TIMEBASE_SCALE=<k>` | start with the guest clock at k times real time (0.001 <= k <= 1; `0.05` = 20x slow motion). The live file `time_scale` (below) does the same while the game runs |
| `XENOS_EXPOSURE_SCALE=<k>` | override `[Graphics] ExposureScale` |
| `XENOS_EDGE_THRESHOLD=<x>` | edge anti-aliasing: second difference of 1/z, relative to 1/z, that counts as an edge (default 0.05) |
| `XENOS_EDGE_STANDARD_DEPTH` | edge anti-aliasing: treat depth as far = 1 (GTA IV's is reversed, far = 0) |
| `XENOS_FIXED_EXPOSURE=<lum>` | force the adapted luminance |
| `DISPLAY_GAMMA_TYPE=<1-3>` | override `[Graphics] DisplayGammaType` |
| `XENOS_NO_CONSTANT_FETCHES` | old vertex fetch for inputs missing from the declaration |
| `XENOS_CLAMP_BLEND_SOURCE` | old 7e3 blend clamping |
| `XENOS_DUMP_FETCHES=<shader>` | log original and patched vertex fetches of matching shaders |
| `XENOS_A2M_THRESHOLD` | alpha-to-mask as a hard alpha test at 0.5 for every draw (old behaviour); by default a fading draw (pixel shader `globalScalars.x`, c39.x, below 1) gets an ordered 4x4 dither on the host pixel grid, rotated with temporal AA's phase. Opaque cut-outs stay a hard test at 0.5 (issues #34, #56) |
| `XENOS_NO_CLIP_PLANES` | ignore the user clip planes (`PA_CL_CLIP_CNTL` UCP_ENA): old behaviour, mirrors show the wall behind them (issue #28) |
| `XENOS_POSTFX_SCALED` | keep the post-processing reduction chain (the 2x2 downsample resolves and the passes that reduce them: bloom / depth-of-field downsample and blurs, luminance) at the internal scale instead of resolving it to guest resolution (old behaviour at 2-4x: striped halos and crosses around bright areas, issue #14) |
| `XENOS_REFLECTION_SCALED` | keep planar reflections (surfaces drawn with a user clip plane) at the internal scale instead of resolving them to guest resolution (old behaviour at 2-4x: streaks in mirrors, issue #28) |
| `XENOS_NO_TEXTURES`, `XENOS_NO_STENCIL`, `XENOS_NO_CULL`, `XENOS_NO_DEPTH_TEST`, `XENOS_NO_MRT`, `XENOS_NO_ALPHA_TEST`, ... | turn one emulated feature off (A/B tests) |
| `XENOS_NO_TEXTURE_MIPS`, `XENOS_NO_RESOLVE_MIPS`, `XENOS_NO_EDRAM_ALIASING`, `XENOS_NO_DEPTH_AS_COLOR`, `XENOS_NO_INDEX_CACHE`, `XENOS_NO_BUFFER_CACHE` | turn one optimisation or emulation path off |
| `HEAP_LOG` | the game's resource heap (the buddy allocator at `0x82AA18A8`, `src/patches/gta4_streaming_heap.cpp`): once a second `[Heap] buddy ... used / available / largest free`, allocations, frees and failures; the first failed allocations with size and caller; who reads its used / available sizes (issue #32) |
| `STREAMING_BUDGET_MB=<n>` | physical streaming budget in MB instead of the one used (`stream.ini`'s 221 MB + 68 MB = 289 MB, issue #63); the log's `streaming physical budget` line shows what was stored |
| `STREAM_WATCH=<x>,<y>,<radius>` | with `STREAM_TRACE`: once a second a `watch` line per placed entity the range test walks within the radius of that point (2D): its model as `<IDE file>#<position in the file> (IDE <distance>)`, entity +80, position, distance to the focus, and its LOD parent (entity +76) the same way. Which building belongs to which LOD, and what a draw distance scale changed (issue #63) |
| `KEWAIT_TIMEOUT_SUCCESS` | `KeWaitForSingleObject` reports a timed-out wait as `STATUS_SUCCESS` (old behaviour, A/B for issue #32); the first 20 timeouts are logged either way |
| `XMA_TRACE`, `XMA_DUMP`, `AUDIO_DUMP=<file>` | audio decoder tracing and dumps |
| `FUNC_TRACE` | guest function call counters (slow) |
| `DISPLAY_SYNC_LOG` | one `[DisplaySync] shown at <ms> of the refresh` line per frame that reached the screen (present wait), with the phase estimate; the 5 s `[DisplaySync] mode ...` summary (frames by refreshes on screen, hold, late) is always logged. With vblank events instead of present wait (Windows, `phase ... (vblank events)`) there are no shown times and the summary counts refreshes between releases (`released for`) |

`grep -rn 'Debug::Get("' src` lists them all.

## Debug directory

Dev builds keep their debug files in `~/.local/share/reliberty/debug/` (next to the binary in
portable mode), or in `$RELIBERTY_LIVE_DIR` when that is set. It is created when first used.

## Captures (`=` key)

In a dev build with `[Debug] TRACE_KEYBINDINGS = true` (off by default, so a stray key or both
sticks clicked in play don't start one), **`=`** (or L3 + R3 together) captures the current view
into `<debug dir>/captures/<date-time>/`:

| File | Content |
|---|---|
| `frame.ppm` (+ `frame.f32`) | the frame as presented |
| `frame-shadow.ppm/.f32` | the sun shadow map |
| `frame-stencil.ppm` | stencil after the shadow sector passes |
| `frame-reflection.ppm` | the reflection map |
| `reliberty.log` | the log up to that point, with a full draw trace of the captured frame (search for `capture N`) |

Dev builds always write the log to `<debug dir>/reliberty.log` as well. Lines are
written by a thread of their own, in order; `[Disk] held up a write for N ms` means a slow disk, not a
slow game. Another key can be set
with `[Debug] CAPTURE_KEY = "<SDL key name>"` (e.g. `"F10"`). On a handheld, map a spare button
(L4/R4) to the key, e.g. in Steam Input. `CAPTURE_AT=<s,...>` takes the same capture at
fixed times for scripted tests.

## Live files

While a dev build runs, files in its debug directory trigger actions; outputs are written there
too. New files are noticed within 50 ms. In code use `Debug::LiveExists` or `Debug::OpenLive`, not the
file system: it can hold up a frame (`docs/engine-notes.md`, "A freeze every 30 seconds").

| File | Action |
|---|---|
| `screenshot` (touch) | write the next frame to `screenshot.ppm` (`screenshot.f32` for R32F, `screenshot-rgba.f32` for half-float RGBA targets: header width, height, then float32 RGBA); `screenshot.txt` names the frame number and the final tone mapping pass (`rage_postfx/12` still, `/13` motion blur); 8-bit RGBA resolves (G-buffers) also write their alpha to `screenshot-alpha.pgm` |
| `trace` (touch) | trace the next frame into the log |
| `crash` (`segv`, `null-call`, `abort`, `throw` or `stack`) | crash on the GPU command thread (`throw`: on a new thread), to test the crash report |
| `gpu_profile` (touch, or `draws`) | profile the next frame's GPU time as `GPU_PROFILE_FRAME` does (`draws`: also per draw, as `GPU_PROFILE_DRAWS`), in a game that is already running; looked at every 30 frames |
| `framedump.request` (lines) | read back several things from one frame (see Frame dumps); `framedump.busy` exists until `framedump/` is written |
| `capture` (touch) | dump the next frame's PM4 command stream to `frame.bin` |
| `exposure_scale` (number) | live exposure override |
| `edge_aa` (0 or 1) | live override of `[Graphics] EdgeAntiAliasing`, for A/B screenshots of the same frame |
| `foliage_prepass` (0 or 1) | the foliage depth prepass (on by default): alpha-tested `gta_trees` draws are drawn depth-only first, then in colour with depth and stencil writes off, so leaves hidden behind nearer leaves skip the pixel shader. 0 draws them once, as the game does (A/B for cost and look) |
| `present_mode` (`fifo`, `mailbox` or `immediate`) | swap chain present mode instead of the one from the VSync setting (Vulkan; the swap chain is recreated). Under FIFO the Wayland WSI holds the image acquire until the compositor has shown the previous frame |
| `submit_split` (draws, default 200) | the frame goes to the GPU in parts of this many draws instead of as one job, so the compositor's GPU work (gamescope composites every refresh) can run between them; 0 = one job. `frame_timeline` logs `parts` per frame |
| `taa` (0-3) | live override of `[Graphics] TemporalAA` (issue #47): the composite is accumulated with a jittered camera projection; the next frame after a change rebuilds the history. 2: TAA with a tint, green where the history was used, red where it was rejected (all red = the reprojection is broken); 3: the reprojection offset as colour (red/green = x/y, 0.5 = none, 0/1 = -4/+4 pixels; blue = lands on screen). With 2 or 3 the log also prints, every 120 frames, the composites accumulated / reset / missed, the last pair of matrices, and the depth-tested draws before the composite that were not jittered (by shader, reason and whether they hit the scene depth); without them only a frame that was not accumulated is logged |
| `taa_phase` (0-7) | pin the temporal AA jitter to one Halton phase (absent or -1: cycle). The accumulation converges to that phase's raw frame, so phase-dependent artifacts can be shot one phase at a time |
| `taa_nojitter` (patterns) | never jitter draws whose vs/ps names contain one of the comma separated patterns (which family's jitter causes an artifact) |
| `taa_tune` (`<gamma> <blend>`) | temporal AA variance box half-width in sigmas (default 1.25) and the still-scene history weight (default 0.97; the pass lowers it to 0.88 with motion) |
| `taa_jitter_scale` (float) | multiplies temporal AA's jitter (20: ~9 pixels), to see which draws move together; 1 or no file: normal |
| `taa_dynamic` (`<weight>`) | temporal AA's history weight cap on pedestrians and vehicles (material 1 and 2 in the game's G-buffer stencil, and where they were last frame); default 0.5, 0 = no history there, negative = off |
| `taa_union` (`<still> [<moving>]`) | temporal AA's clip box also spans the previous 0-3 frames' 3x3 boxes (sub-pixel detail that some jitter phases miss), with the camera still and moving; default 3 3, 0 is the plain clip |
| `taa_sharpen` (`<amount>`, 0-2) | temporal AA's sharpening of the shown image (the history stays unsharpened); default 0.6, 0 = none |
| `taa_range` (0 / 1) | 0: no test whether a pixel only repeats the jitter's cycle: temporal AA clips its history everywhere (the distant facades flicker again) and lets older frames' colours in also where the image changed (copies beside a moving phone or gun); default 1 |
| `taa_record` (`<frames>`, up to 128) | writes temporal AA's inputs and the image it shows (with the sharpening) for that many frames to `taa_record_out/<n>.{color,depth,out,const,time}` in the debug directory (depth is two floats a pixel, depth and material stencil; `const` is the inverse and the previous view-projection, then `TaaConstants` without its matrices), then a file `done`. For trying a change of the pass offline on the same frames |
| `taa_a2m_dither` (exists) | alpha-to-mask uses the old dither on the guest pixel grid, opaque cut-outs included (dotted roads at a raised scale, see-through sheer curtains, shimmer), A/B |
| `overlay_bias` (`<constant> <slope>`) | depth bias (host units: constant ulps, slope in pixels) for every draw that tests depth GEQUAL/GREATER without writing it, jittered or not (temporal AA no longer biases them itself) |
| `shadow_filter` (0 or 1) | live override of `[Graphics] ShadowFiltering` (bilinear PCF of the sun shadow compares) |
| `shadow_bias` (number) | depth bias of the sun shadow compares, filtered or not (units of the stored shadow map value). Absent: 0 for the guest-size map, 0.0002 for a finer one (the guest texel margin, issue #3). A file replaces that, including 0 |
| `shadow_rotate` (0 or 1) | 0: the sun shadow kernel keeps the game's angle while temporal AA runs, instead of turning with the jitter (every other pixel column of shadow edges differs again), A/B |
| `resolution_scale` (number) | switch the internal resolution scale (1, 1.5, 2, 3) at the next frame, as Pause > Game > PC settings does |
| `shadow_half_pixel` (`host`, `guest`, `mirror`) | half-pixel offset of the sun shadow map geometry: `guest` (default, the fix for issue #3), `host` (old), `mirror` (the guest correction in the opposite direction, for sign checks) |
| `texture_log`, `stream_log` (exist) | the `XENOS_TEXTURE_LOG` / `STREAM_LOG` logs while the file exists (looked at every 32 frames / once a second), to switch them on in a game that is already running; both carry `t<ms>` (SDL ticks) to line them up |
| `time_scale` (number, 0.001-1) | run the guest clock at that fraction of real time from the next frame (`0.05` = 20x slow motion, `1` = normal). Holds the sun and every other game clock nearly still for frame comparisons and A/B toggles; the camera and controls slow down too. Time stays continuous, nothing jumps |
| `skip_shader` (patterns) | skip draws whose `vs\|ps` shader names contain one of the comma separated patterns |
| `barrier_shader` (patterns, `*` = all) | global memory barrier before matching draws |
| `pass_barrier` (bit mask) | global memory barrier after internal passes |
| `skip_casters` (`b<n>[-<m>]`, `c<a>-<b>`, `s`) | skip shadow caster batches / casters / skinned casters |
| `no_constant_fetches`, `clamp_blend`, `upload_barrier`, `barrier_split`, `barrier_rebind` (exist) | A/B switches |
| `display_sync` (`off`, `rate`, `full`) | frame pacing against the display (`gpu/display_sync.h`): `off` the old free 60.000 Hz vblank with presents at once, `rate` the vblank at whole display refreshes, `full` (default) also locked to the refreshes with presents released at a fixed point of the refresh cycle. Read once a second; stays until changed |
| `frame_timeline` (exists) | one `[Timeline] <ms> <event> <value>` line per pacing event while the file exists: `vblank` (the game's vblank interrupt), `vdswap` (the game hands over a frame), `present` (the command processor reaches its swap), `submit` (render thread, the scene sent to the GPU), `acquired` (the swap chain image for it), `gpudone` and `release` (present thread), and `gpuwait <return address> <ms>` for each run of a D3D GPU wait loop (`sub_829CFED0`) over 0.3 ms. Times are steady-clock milliseconds, comparable across threads |
| `script_cmd` (lines) | run the game's own script commands on the game thread, one per line, at the next script update: `FORCE_TIME_OF_DAY 0 0`, `FORCE_WEATHER_NOW 4`, `GET_CHAR_COORDINATES @player &f:x &f:y &f:z`, `SET_CHAR_COORDINATES @player $x $y 20.0`. Arguments: ints (`12`, `0x1F`, `true`), floats (with a `.` or exponent: `20.0`), `"strings"`, `#name` (the hash of a model name), `@player` / `@playerid`, out parameters `&i` / `&f` (reported; `&f:name` also keeps the value as `$name` for later lines). Results go to the log (`[Script]`) and `script_cmd.out`. Arguments are not checked against the command: a missing out parameter writes to guest address 0. `#` starts a comment line. How it works: `docs/engine-notes.md` "Script commands from the host" |
| `teleport` (`<x> <y> [z] [heading]`, a cheats menu bookmark name such as `2026-12-01 14:05 #2`, or a location name) | move the player (or the car the player is in) and load the scene there. With z the player is put exactly there: use ground-level positions from `position` or `test/locations.txt` (`<name> <x> <y> <z> [heading]`; the file of switch `LOCATIONS`, else `locations.txt` in the debug directory; `run-headless.sh` passes `test/locations.txt`). Without z the player is held up while the ground is searched, for up to 15 s: best effort, it found roofs and streets but at (0, 600) found nothing, and the player dropped |
| `time` (`<hh> <mm> [freeze]`, `release`) | set the clock; it runs on from there, or with `freeze` stays there until `release` |
| `weather` (`extrasunny`, `sunny`, `sunny_windy`, `cloudy`, `rain`, `drizzle`, `foggy`, `lightning`, `0`-`7`, `release`) | change the weather now and hold it until `release` |
| `spawn_car` (`<model> [drive]` lines) | a car 6 m in front of the player per line, by model name (`infernus`, `banshee`, `taxi`) or `0x` hash; `drive` puts the player in it. Cars queued together go side by side. The model is loaded first (up to 10 s), the car is then left to the game like traffic, which removes it once the player is gone. The handle is kept as `$car` for `script_cmd` |
| `spawn_ped` (`<model> [ped type]` lines) | a ped 2 m in front, facing the player (`M_Y_COP`, `F_Y_NURSE`, `M_M_FATCOP_01`; type 4, civilian male, by default), 1.5 m apart when queued together; as `spawn_car`, kept as `$ped` |
| `setup` (lines) | run the lines as a `SETUP` file does, at once, without holding gameplay start |
| `position` (touch) | write `position.txt`: `<x> <y> <z> <heading>` of the player (or the car), ready for `teleport` or a `test/locations.txt` line, and the time and weather as a comment (on foot also the follow camera's heading and pitch, as a bookmark keeps them) |
| `cheat` (lines) | the cheats menu's actions, as the menu does them (dev builds; the menu itself needs no config here): `open [teleport\|misc\|weapons\|vehicles]`, `close`, `god on\|off`, `ammo max`, `ammo infinite on\|off`, `weapon <name or id>` (`weapon Assault rifle`, `weapon 14`), `car <model> [drive]`, `indestructible on\|off`, `wanted <0-6>`, `wanted lock on\|off`, `wanted never on\|off`, `time <hh> <mm> [freeze]` / `time release`, `weather <name>` / `weather release`, `bookmark save [view]`, `bookmark load <name>`, `bookmark delete <name>`, `camera <heading> <pitch>` (the follow camera's angles in radians), `settings [graphics\|keymap\|mouse\|extras]` / `settings close` (the PC settings window alone, without the pause menu), `settings press <key>` (assigns a key name such as `Space` or `Mouse1` to the keymap slot waiting for one, as if pressed). Results go to the log (`[Cheats]`). The menu shows in `test/desktop/screen.sh` shots, not in `shot.sh` ones (those are the game's frame) |
| `dump_mem` (`<gpu address hex> <size hex>` lines) | write guest memory to `mem_<address>.bin` |
| `launcher` (lines) | input for the launcher (`docs/launcher.md`), one a frame: a menu key (`up`, `down`, `left`, `right`, `accept`, `back`, `default`, `scope`, `prev`, `next`), in PC settings also the key or button to assign (`F`, `Mouse2`), `pad <buttons in hex>`, `move <x> <y>` or `click <x> <y>` |
| `ps_const` (`<ps name substring> c<reg>.<xyzw>=<value>` lines) | override pixel shader constants of matching draws (A/B tests) |

The test scripts in `test/` drive these over ssh on a device, so captures never need button
presses (which change the game's camera).

`screenshot` reads the game's frontbuffer, before presentation: black bars (`AspectRatio = Fit`)
and the scaling to the window don't show in it.

The pause menu can be driven by an input replay too (`test/replays/menu-graphics.txt` opens Pause >
Game > PC settings, switches to Keyboard with RB, clears the first key
of Jump and leaves; it needs the save in `test/profile`). Dev builds log `menu screen
<a> -> <b>` on each screen change (Map 3, Display 8, Game 0, PC settings 1, outside the menu 9) and
`PC settings opened` / `closed`. Every screenshot stalls the game for a
moment, so short replay presses can be missed while screenshots are taken.

## Frame dumps

A moving scene can't be compared across frames, so `framedump.request` arms the next frame and
everything is read back from that one frame into `<debug dir>/framedump/<label>.raw` (host texels,
rows packed) plus `<label>.txt` (`<width> <height> <format> <bytes per texel> frame <n>`).
One request per line:

| Request | Item |
|---|---|
| `<hex address>` | the resolve texture at that address at the end of the frame (`<address>1`: the depth-as-color copy of a depth resolve, raw RGBA = stencil, depth bits 8-15, 16-23, 24-31) |
| `after <name>` | the render target right after the first draw whose pixel shader file name contains `<name>`, i.e. a pass's own output before later passes add to it |
| `light <x> <y> <z>` | the light buffer just before and after the lighting pass of the deferred light at that position (VS c209, see `XENOS_LIGHT_LOG`): `light_before`, `light_after`; the difference is that light's contribution |
| `mips <hex address>` | every level of a mip chain assembled from resolves (e.g. the reflection paraboloid 19471000), as shaders sample it |

Touch `trace` in the same moment to get that frame's draw trace and constants (the trace is
numbered one lower). `tools/shaderemu/fdload.py` reads the items.

## Shader probes and emulation

To check a pass against its own code:

- `tools/shaderemu/hlslemu.py` runs a recompiled pixel shader (HLSL from XenosRecomp) on numpy,
  one lane per pixel (`if (p0)` as masks, `set_gpu_nan()` for GPU NaN rules).
  `tools/shaderemu/emu_reflection.py` feeds `deferred_lighting/23` from a frame dump and the
  trace and compares with the GPU's output (`after deferred_lighting/23`); it matched to 0.04%
  median once the slot binding bug was fixed.
- `tools/shaderemu/probe.py <in.hlsl> <out.hlsl> 'x@<statement text>=><expr>' ...` writes a copy
  that outputs intermediate values (`dbg.xyz`) instead of its colour; `tools/shader_override.sh
  <out.hlsl> <dir>/<pass>_<n>.spv` compiles it, and `RELIBERTY_XENOS_SHADER_OVERRIDE_DIR=<dir>`
  makes the game use it. With `after <pass>` in a frame dump the GPU's values come back per pixel
  (half floats, signed, unclamped).

## Crashes

On aarch64 Linux a crash handler prints the registers, the guest context and a backtrace of image
offsets to the log; symbolize them with `llvm-symbolizer --obj=build/<preset>/src/reliberty`
(unstripped binary).
