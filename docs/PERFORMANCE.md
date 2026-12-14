# Performance on macOS

[← Documentation](README.md)

What a frame costs, what helped, what did not, and where more could be gained. Measured on an
Apple M3 Pro (18-core GPU, 18 GB) with copied saves and alternating runs
([how](BUILDING.md#measuring)), 1080p output. Every figure names its renderer, upscaler and place.
The default is the **Metal renderer with the upscaler off**. The game is limited by the
GPU; CPU time matters for heat and battery, and on weaker CPUs.

## Where it stands

The default (Metal, upscaler off, native 1080p):

| Place | FPS |
|---|---|
| Iosefka's Clinic, standing (the test save; about 1,660 draws a frame) | 48.0–49.2 (36.3–36.7 without lossless texture compression, adapted from [MojahedAbushawish](https://github.com/MojahedAbushawish)'s work for [bloodborne_mac_port](https://github.com/Wooloomooloo2/bloodborne_mac_port)) |
| A new game, 3 h 26 min of play by the maintainer | median 42.2; 37.2 or more 90% of the time |
| Hunter's Dream | not measured |

For comparison:

| Place | Renderer, upscaler | FPS |
|---|---|---|
| Iosefka's Clinic | MoltenVK, none | 30.6 |
| Iosefka's Clinic | MoltenVK, FSR 3.1 Balanced | 27.6 |
| Iosefka's Clinic | Metal, MetalFX Balanced / Quality | 33.5 / 31.7 |
| Hunter's Dream | MoltenVK, FSR 3.1 Balanced | 58–68 |
| Hunter's Dream | Metal's first version (before the render adapter), FSR 3.1 Balanced | 62–66 |
| Central Yharnam | MoltenVK, FSR 3.1 Balanced | 44–49 |
| The clinic at the start | MoltenVK, none | about 31 |
| The clinic at the start | MoltenVK, FSR 3.1 Balanced (renders 1130×636) | about 44 |

The Metal renderer is about 25–30% faster than MoltenVK at native 1080p. FSR is not offered on Metal
(MetalFX only, [decision 5](RENDER_ADAPTER.md#decisions)); FSR 3.1 and FSR 4.1.1 run only with
the MoltenVK fallback.

**Why the upscaler is off by default.** On Metal at 1080p the frame is not bound by pixel work:
in Iosefka's Clinic MetalFX Balanced renders 44% of the pixels and runs at 33.5 FPS against native
39.0, and FSR 3.1 Balanced (when the Metal renderer still offered it) ran at 36.2. The
upscalers are for outputs above 1080p, where native resolution needs too much memory.

## CPU

- **The game's code** takes about 3–5 cores through the translator, and about 14% less with the
  recompiled library at the same frame rate: 344% of one core against 402% at the 1st Floor
  Sickroom lamp, 357% against 392% in Iosefka's Clinic. The recompiler's milestone the speed work (its speed)
  is done; its CPU work continues (bloodborne-recomp's RECOMPILATION.md, "Where the CPU time
  goes"). Six more C library calls on the host (`strncmp`, `strchr`, `strstr`, `exp2f`, `wcschr`,
  `wcscmp`) and recomp's jump tables across blocks: calls into the translator 69,600 a second to
  40,300, the library's CPU time 342% to 339% in Iosefka's Clinic. Then 99 more jump tables, the C
  library's character tables (`_Getpctype` and the two case tables, read from libc.prx's own
  `lea rax, [rip + table]; ret`), `fmodf`, `wcsrchr` and `atanf` on the host: 9,400 a second,
  nearly all the game's operator new and delete (its own heap); CPU time measured with the
  host-call path change that follows.
- **The renderer's GPU thread** records a draw in about 4.0–4.4 µs on Metal.
- **The renderer's threads on Metal** (Iosefka's Clinic, translated, 39 FPS; a 5-second
  macOS sample, `SAMPLE=1`, read with `tools/sample_split.py`): recording into Metal (`DrawRec`
  and the three `VkRecorder` threads) about 1.8 cores; preparing draws ahead (six `DrawPrep`
  workers and `DrawScan`) about 0.9 core; decoding the command buffers (`GpuCommandProcessor`)
  about 0.6 core. In the preparing workers the user-data walk (`RunSrtProgram`) is about a quarter
  of their time and selecting and specializing the pipeline about a fifth.
- On MoltenVK (Hunter's Dream, about 48 FPS): the game's code about 3.8 cores, the renderer
  about 1.2, MoltenVK and Metal about 0.6.

## Where a frame's time goes

- **The clinic, the Metal renderer, native 1080p** (one 7.1 s trace on 2026-11-04, a view with
  about 940 draws a frame, 69 FPS): in steady play the GPU was idle 6.9% of the time, about
  1.0 ms of a 14.45 ms frame, against 6–8 ms on MoltenVK. Gaps between encoders are a few
  microseconds; the GPU is busy almost the whole frame, so frame rate comes from less GPU work,
  not from fewer pass breaks. Of the encoders' GPU time, render passes took 78% (fragment work
  about twice the vertex work), compute 11%, copies 8% and presenting 3%. The first 2 s of a
  trace hold gaps of up to 270 ms that the game's frame log does not have (the recorder
  attaching); leave them out. The busier views (about 1,500 draws, about 48 FPS) have no Metal
  trace yet.

  By target pass (a trace with every draw in a pass of its own, about 800 draws a frame; shares
  of the draws' GPU time):

  | Pass | Share | Draws a frame |
  |---|---|---|
  | G-buffer (six 1080p targets) | 38% (fragment 56%, vertex 44%) | about 520 |
  | One 1080p RGBA16F target | 16% (almost all fragment) | about 105 |
  | Two 1080p R11G11B10 targets | 14% | about 345 |
  | 32×32 RG16F targets | 12% (vertex 70%) | about 230 |
  | 4096×4096 depth (shadows) | 5% | about 55 |
  | The rest | 15% | |

  The two most expensive shader pairs share one G-buffer pixel shader: together 20% of the
  draws' time.

The two MoltenVK traces on record:

- **The clinic, MoltenVK, native 1080p:** about 25 ms of GPU work and 6–8 ms of GPU idle a frame
  in about 630 Metal encoders.

  | GPU work | ms per frame |
  |---|---|
  | G-buffer pass (vertex about 2.6) | about 7.2 |
  | Lighting | about 4.1 |
  | Post-processing | about 5 |
  | Compute dispatches | about 2.7 |
  | Copies | about 2 |
  | Separate clear passes | about 1.2 |
  | Idle between Metal encoders | 6–8 |

- **Hunter's Dream, MoltenVK, about 48 FPS:** 14.9 ms of GPU work and 5.9 ms of idle (28% of the
  frame) in about 420 Metal encoders.

At 720p about 10 ms did not shrink with resolution: vertex work, shadow maps, small passes,
copies and idle. Every clear, tessellated draw and copy between draws ended a Metal render pass,
and on Apple's tile-based GPUs each new pass reloads its attachments.

## Long frames

At a 30 FPS limit the average holds at 30 while single frames take 60–250 ms. `BB_LONG_FRAMES`
(Building) records what every thread did in each of them. Two kinds, measured on the M3 Pro in
Iosefka's Clinic (Metal, native 1080p, recompiled, uncapped mode with a 30 FPS limit, standing
still, 140 s after the first 20 s in the level):

- **The GPU driver accepting a submission late** (most of them in steady play): Metal's
  submission queue (`com.Metal.CommandQueueDispatch`) spends 20–70 ms of CPU in the kernel call
  that submits command buffers (`IOGPUCommandQueueSubmitCommandBuffers`, 1,457 of its 1,889
  samples in a 25 s sample); the game's render thread waits that long for the previous frame and
  its main thread for the render thread. Our completion handlers are not slow and completions are
  not late, and the residency set is not committed in those frames. How often it happens follows
  the memory Metal keeps resident:

  | Low memory mode | Metal memory | Frames of 49 ms or more | p99 |
  |---|---|---|---|
  | Off (4 runs) | about 9 GB | 29–37 | 42–45 ms |
  | On (2 runs) | 3.4 GB | 3 and 5 | 35.4–35.9 ms |

  Without the residency set (`BB_RESIDENCY_SET=0`) one run had 9 such frames and the next fell to
  4.2 FPS, Metal making memory resident at every submission: not an option.
- **The game's main thread** running 60–210 ms of its own code, mostly in the first seconds after
  a load.

## What helped

| Change | Renderer, upscaler, place | Effect |
|---|---|---|
| The colour exports' channel order (`PushData::mrt_order`, the order of each target's swizzle) as Metal function constants per pipeline instead of read per draw: each fragment shader writes every component to a fixed channel instead of indexing its outputs at run time; targets in order keep the library's own function, swizzled ones get a specialization of it, made once per library and order (`BB_MRT_CONSTANTS=0`: read per draw) | Metal, M3 Pro, none, Iosefka's Clinic (two headless pairs, in both orders) | 46.7 FPS against 40.1, p90 24.8 against 30.0 ms; 42.1 FPS against 38.2, p90 29.7 against 39.8 ms. The first start after the change compiles the fragment shaders again (Metal caches specializations after that) |
| The copy hoist (`BB_HOIST_COPIES`) checks a copy against the open pass's earlier copies in merged interval sets instead of a scan of every earlier range (`BB_HOIST_INTERVAL_SETS=0`: the scan) | Metal, M1 Max, macOS 27.2, Central Yharnam walking (two rounds of four separate boots, the game launched as an interactive process) | The command processor waits for the draw record thread ~10 points less of its time (about 14-24% against 23-32%) and the record thread is ~8 points less busy; FPS unchanged on this Mac, where the walk is then held by the command processor's WriteData drains |
| Read ranges tracked exactly instead of rounded to 4 KiB (`CoarseReadTracking` toggle bit: the old rounding): the copy shader's copies are hoisted before the render pass again instead of splitting the G-buffer pass (~8 splits a frame in the clinic) | Metal, M1 Max, none (four on and four off phases in one game each) | Iosefka's Clinic 49.0 FPS against 45.4; Hunter's Dream 81.1 against 75.3; the GPU thread's time per draw unchanged. M3 Pro, one alternating pair in the clinic: 49.4 FPS against 45.3, median frame 19.6 against 20.8 ms (classicrob, runtime PR #11) |
| Lossless texture compression: textures made without the ShaderWrite and PixelFormatView usages until a view needs one (`BB_LAZY_TEXTURE_USAGE`, from MojahedAbushawish's work for bloodborne_mac_port) | Metal, Iosefka's Clinic, none (three pairs) | 48.0–49.2 FPS against 36.3–36.7 (+33%); 4 upgrades a run |
| Fewer waits between Metal encoders: barriers inside a render pass leave it open when they can (`BB_BARRIERS_IN_PASS`), render encoders ordered by fences instead of declaring the whole guest memory (`BB_METAL_FENCED_ORDERING`), small buffer copies run as compute in an open compute encoder (`BB_COPIES_AS_COMPUTE`); each `=0` turns it off | Metal, M1 Max, macOS 27.2, none (four separate boots each, A B B A, the game launched as an interactive process) | The three together against all three off: Iosefka's Clinic standing 55.5 and 55.9 FPS against 54.2 and 54.0 (median frame 17.8 against 18.3 ms); Central Yharnam walking 63.2 and 64.3 against 62.5 and 62.7, p90 unchanged. M3 Pro, the clinic, two alternating pairs in opposite orders: 51.7 FPS on against 51.0 off on average (52.5/50.4 and 50.8/51.5); Metal API validation reports nothing the same run on main does not (classicrob, runtime PR #12) |
| The GPU command processor and the recorders at the user-interactive QoS class (`BB_THREAD_QOS`), and the waits' call sites collected only on request (`BB_WAIT_STATS`) | iPhone 17 Pro Max, capped at 30, 2-minute runs (two pairs); Mac, Iosefka's Clinic (three pairs) | iPhone: 29.8–30.0 FPS held through the throttled second minute (lowest 29.0) against 26.9–27.8 (lowest 23.3); Mac: the same FPS (49.2–49.4 against 49.0–49.3), 5–10 CPU points less |
| The native Metal renderer | Iosefka's Clinic, none | 38.2–39.6 FPS against 30.6 on MoltenVK |
| The Metal renderer's first version (`BB_METAL_FRAME=1`) | Hunter's Dream, FSR 3.1 Balanced | 65.5 and 61.7 FPS against 58.0 and 58.1 on MoltenVK; p90 16–18 ms against 19–20 |
| MetalFX encoded on the native frame's command buffer instead of the export bridge | Metal, MetalFX, copied save (one pair) | 34.5 against 30.8 mean FPS |
| No SPIR-V `NoContraction` (SPIRV-Cross made unoptimizable helpers of it in every shader) | MoltenVK | 16.7 → 30.4 FPS |
| GPU memory kept in a Metal residency set | MoltenVK and Metal | Steady frames instead of 400–650 ms hitches |
| Upscaler presets render the whole game smaller from the start | MoltenVK, FSR 3.1, the clinic | about 31 → 37–44 FPS |
| Character motion vectors off by default | MoltenVK, FSR 3.1, the clinic | 36 → 42 FPS |
| Colour clears deferred to the next pass's load action (`BB_DEFER_CLEARS`) | MoltenVK | +1–2 FPS in three pairs |
| Copies recorded before a render pass instead of splitting it (`BB_HOIST_COPIES`) | MoltenVK | about 1–2 ms |
| Larger direct memory only for outputs above 1080p, sized from the scene | MoltenVK, the clinic | A 9 GB pool had run the clinic at 7 FPS on 18 GB |
| The recompiled library | Metal, Iosefka's Clinic | 14% less CPU time, same frame rate |
| A diagnostic switch read once instead of on every draw (`BB_FIXED_QUAD_PROBE`) | Metal, Iosefka's Clinic (one pair) | The draw-preparation workers 10% less busy (482 against 538 samples); getenv's lock no longer contended; FPS and game CPU unchanged |
| Frame rate through hooks instead of patches | Not recorded | No cost: 66.6–68.0 against 65.0–67.3 FPS |

The MetalFX upscaler came from [bmy/bbport-mac](https://github.com/bmy/bbport-mac) (commit
`0333d60`, [credits](CREDITS.md)).

## Measured without gain

- Fast transcendental math; MoltenVK fast math, prefilled command buffers, more command buffers,
  Metal heaps, two frames ahead, anisotropic filtering off.
- MoltenVK without Metal argument buffers: about 85% slower here (the Wooloomooloo2 fork measured
  a gain on its build).
- Skipping draws that render nothing; grouping hoisted copies by buffer pair.
- Rect lists as triangles, and fixed-quad tessellation as triangles (`BB_FIXED_QUAD_TRIANGLES=1`,
  MoltenVK): fewer compute encoders but 30–38 points more CPU and a worse p90. The Metal renderer
  uses Metal's tessellator instead.
- Cheaper motion vectors (smaller target, no history stores): the cost is the extra vertex
  outputs.
- Holding plain draws inside tessellation runs (MojahedAbushawish's change for Wooloomooloo2's
  port: 86 runs a frame at the clinic lamp down to 11, +14% there): not taken, nothing to gain
  here. This renderer already has about 10 runs a frame in the clinic (3,079 tessellated draws a
  second, 2,618 of them right after another; the "tessellated draws" line of `BB_FRAME_STATS`).
- Texture upload baselines (`BB_IMAGE_UPLOAD_BASELINE=1`, from the Supermedo fork): slightly
  slower uncapped, equal capped; stays opt-in.
- KosmicKrisp (Mesa's Vulkan on Metal 4): correct, about 3× slower than MoltenVK.
- An upscaler at 1080p on Metal (above).

## Made things worse

- Images that allow views in other formats where none are needed (Metal may then leave them
  uncompressed): the upscaler's images made so cost MetalFX about 2.5% (30.9 against 30.1 ms
  median).
- Driver queries on every submission (`ReportMemory` per guest submission: 5% of the GPU thread's
  time per draw); copying binding writes before recording them (about 4%); recording a whole
  80-byte draw command (4.2 → 5.8 µs per draw). Details in [Render adapter](RENDER_ADAPTER.md#what-was-learnt).
- A CPU fence on swapchain acquire.
- Waiting on the CPU for each frame before presenting it: crashes while a save loaded.

## Where more could be gained

The order, by what each would gain in frame rate, CPU and memory: the app's
[priorities](https://github.com/bloodborne-native/bloodborne-mac/blob/main/docs/ROADMAP.md#priorities). What it rests on is the
figures above. On Metal the GPU is idle about 1 ms a frame (one light view), so
the gain left is in the GPU's own work: fragment work first, then vertex work. On MoltenVK the largest GPU items were idle between encoders (6–8 ms in the clinic, from pass breaks) and vertex work
(shaders read constants one value at a time from storage buffers; constant buffers might let Metal
preload them).

Measuring tips: MoltenVK's GPU timestamps do not work and `ioreg`'s utilization overstates how
busy the GPU is; use Metal System Traces.
