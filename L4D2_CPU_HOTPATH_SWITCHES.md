# CPU hot-path work: what was done and how to switch it

Branch `perf/CpuHotPath`, commits `c98d1c97` .. `97428d0b` (2026-11-27 and 28). This is the list of optimizations
from that work, the cvar that switches each one, what it measured and what it risks, for deciding the defaults.
Method, profiles and findings are in `L4D2_CPU_HOTPATH_PLAN.md`, section 7.

With the DX12 studio renderer replacement, the experimental prop replay and retained-caster switches below are
historical. Set `-stockstudiorender` to compare SDK studio rendering; it does not restore the old client
renderer bypasses. Generated prop LOD and small-prop culling remain separate opt-in controls.

## Where the numbers come from

- Dev PC: i5-9400F + GTX 1050 2 GB. **Nothing here was measured on the Ryzen 7 7700 + 4070 SUPER.**
- View: map `zc1_m1`, `setpos -4509.85 2976.80 471.71; setang 24.95 -116.72 0` (about 3,500 draws per frame,
  1,050 static props).
- CPU: ETW thread time per frame at 640x480, Ultra settings. Two runs of one build differ by about 0.4 ms.
- GPU: per-pass timers. "Low preset" rows are the Low preset at 1920x1080 output, started clean.
- Target: under 8.33 ms CPU per frame on the 7700. On the i5-9400F the busiest thread is now 15.0 ms with Multicore
  on and 22.3 ms with it off, with everything below switched on.

## Switches

### On by default

| Cvar | Saved in `config.cfg` | What it does | Costs and risks |
|---|---|---|---|
| `r_dx12_merge_prim_lists 1` | no | Displacements of one material are drawn together | None found |
| `r_pbr_light_passes_distance 1024` | yes | Two-pass lighting only for rigid models within 1024 units | Far props use the single-pass shader |
| `r_dx12_prop_lighting_origin 1` | no | Props with baked lighting are lit at their own origin | **Changes the look**; not a speed-up |
| `r_dx12_prop_replay_grouped 1` | no | Replay draws material by material | Acts only with a replay on |
| `r_dx12_prop_replay_fast 1` | no | A replayed prop reuses the previous prop's resolved state | Acts only with a replay on |
| `r_dx12_prop_replay_instanced 1` | no | Replayed props sharing a mesh are one prepass draw | Acts only with the prepass replay on; needs the rebuilt shader pack |

### Off by default

| Cvar | Saved in `config.cfg` | What it does | Costs and risks |
|---|---|---|---|
| `r_dx12_prop_prepass_replay 0` | no | Renderer replays static props' depth prepass | See "Replay limits" |
| `r_dx12_prop_color_replay 0` | no | Renderer replays static props' colour draws | See "Replay limits" |
| `r_dx12_prop_autolod 0` | yes | Generated levels of detail for replayed props; value = allowed error in pixels | Needs both replays; visible at 4 px |
| `r_dx12_prop_autolod_alphatest 0` | yes | Generated levels for foliage cards too | Crowns thin out |
| `r_dx12_prop_cull_pixels 0` | yes | Props smaller than N pixels are not drawn | Pop-in; a culled prop still casts its shadow |

The cvars not saved in `config.cfg` reset on every launch: set them from `autoexec.cfg` or the command line.

### No switch (always on)

| Change | Effect |
|---|---|
| Per-draw lighting state: no locks or map lookups per draw, prop and cubemap memos, one-row bone upload, view-table reuse | Main thread 32.3 -> 28.9 ms, render thread 23.4 -> 20.8 ms |
| The depth prepass no longer computes leaf lighting per vertex (low lighting tier) | Low preset prepass 5.1 -> 3.65 ms, see the caveat below |
| Idle SSR targets are released after 120 frames without a reflection pass | Frees 138 MiB; matters on 2 GB cards |
| Model vertex positions are `precise` (needed by instancing) | Every model draw, including skinned and infected |

## What each switch measured

CPU per frame at the test view, ms. Each row adds one switch to the row above it.

| Configuration | Main thread, Multicore off | Render thread, Multicore on | Submission thread, Multicore on |
|---|---:|---:|---:|
| Before the work (`992b6e92`) | 32.3 | 23.4 | 13.5 |
| Always-on changes | 28.91 | 20.84 | 13.26 |
| + `r_dx12_prop_prepass_replay 1; r_dx12_prop_color_replay 1`, grouped off | 26.03 | 18.00 | 13.22 |
| + `r_dx12_prop_replay_grouped 1` | 25.58 | 17.63 | 11.26 |
| + `r_pbr_light_passes_distance 1024` | 24.01 | 16.47 | 9.42 |
| + `r_dx12_merge_prim_lists 1` | 23.45 | 16.00 | 8.05 |
| + `r_dx12_prop_replay_fast 1; r_dx12_prop_replay_instanced 1` | 22.27 | 15.01 | 7.80 |

- The merge row was measured against `r_dx12_merge_prim_lists 0` on the same build (24.46 / 16.86 / 9.19).
- The last row was measured against both off on the same build (23.19 / 15.92 / 7.80). The two were not profiled
  apart.
- There is no ETW figure for the current build with the replays off. A same-run comparison by OS thread time
  (less exact) gave, for the main thread with Multicore off: replays off 26.24, prepass replay 23.50, prepass and
  colour replay 23.63 ms. In that run the colour replay added no CPU gain over the prepass replay.
- `test_3_2.dem` (retail c5m3, 240-540 replayed draws of about 2,000): the replays moved the busiest thread by
  0.2-0.8 ms; the fast path and instancing show no measurable change there.

GPU, Low preset at 1080p, ms:

| Configuration | Frame | Models | Prepass | Draws |
|---|---:|---:|---:|---:|
| Replays off, before the leaf-lighting change | 30.3 | 9.4 | 5.1 | 3,506 |
| Replays off, now | 28.5 | 9.7 | 3.65 | 3,506 |
| Replays on, `fast 0; instanced 0` | 27.7 | 8.7 | 3.6 | 3,506 |
| Replays on, defaults | 27.0 | 8.7 | 3.0 | 3,114 |
| + `r_dx12_prop_autolod 4; r_dx12_prop_autolod_alphatest 1` | 25.6 | 7.9 | 2.7 | 3,132 |
| + `r_dx12_prop_cull_pixels 32` (no autolod) | 27.2 | 8.8 | 3.05 | 3,102 |
| + `r_dx12_prop_cull_pixels 64` | 26.75 | 8.55 | 2.8 | 2,995 |
| + `r_dx12_prop_cull_pixels 128` | 24.7 | 7.5 | 2.3 | 2,634 |

The first row is from an earlier run on the previous build, so the 1.8 ms between the first two rows is not a
same-run comparison.

## Notes per switch

### `r_dx12_prop_prepass_replay`, `r_dx12_prop_color_replay` (0, 1, 2 = verify)

The renderer captures a static prop's draws the first time the engine submits them and re-issues them itself in
later frames. These two are the master switches: grouped, fast, instanced and autolod do nothing without them.

- Replayed: static props drawn by the PBR model shader. About 1,265 draws per frame at the view.
- Not replayed (counts at the view): props with engine local lights 65, props lit by the engine's ambient cube 22,
  non-PBR materials 9, props near a dynamic light. Shadow-map passes, physics props and characters stay on the
  engine path.
- Verified with value 2 (a rotating sample is re-submitted through the engine and compared): 0 differences on a
  1,700-unit camera path on zc1_m1 and over `test_3_2.dem` in both queue modes, 0 missed replays. Map smokes on
  c1m1_hotel and c5m3_cemetery with replays on are clean; c2m1_highway was not re-run on the last build.

Replay limits:

- A decal the engine places without going through the client appears on a replayed prop up to 256 frames late.
- When the shadow receivers are rebuilt, all captures are dropped at once and the props replayed in that frame are
  not drawn in it.
- Not tested: water views, split-screen, the c1m1 roof view, the 7700 + 4070 SUPER.

### `r_dx12_prop_replay_grouped` (default 1)

Replay draws each pass of each material for all props, instead of prop by prop. Pipeline binds at the view
2,962 -> 1,799 per frame; GPU 2.8 ms lower at 640x480 and 4.8 ms at 1080p (Ultra, opaque model pass). Instancing
needs it.

### `r_dx12_prop_replay_fast` (0, 1 default, 2 = verify)

A replayed prop that follows another of the same pass, material and shader variant skips shader, pipeline, target
and texture resolution and redoes only its own constants and geometry: 1.3-1.45 us instead of 2.1 us per draw.
About 400 draws per frame at the view take it. Value 2 prepares each such draw both ways and compares: 0
differences at the view and over the demo in both queue modes.

### `r_dx12_prop_replay_instanced` (default 1)

Depth prepass only. Props that share mesh, level of detail, material and vertex constants are one instanced draw:
77 draws cover 489 props at the view, prepass draws 1,117 -> 705. Pipeline binds rise slightly (1,203 -> 1,222).
With an old shader pack it does nothing.

### `r_dx12_prop_autolod <pixels>`, `r_dx12_prop_autolod_alphatest`

Levels of detail generated on a worker thread at first capture and cached under
`%LOCALAPPDATA%\SourceDX12\proplod` (482 meshes = 3.9 MB). Needs both replays.

- Ultra at 1080p: 40% fewer main-view triangles saves 0.9 of 78 ms. Low preset: 1.4-1.6 ms. CPU unchanged.
- Scene pixels off by more than 12 of 255 against full detail (640x480): 0.15% at 1 px, 1.1% at 4 px, 3.0% at
  4 px with foliage.
- Not tested: a map transition with it on.

### `r_dx12_prop_cull_pixels <pixels>`

Removes 12 draws at 32 px, 119 at 64 px and 480 at 128 px at the view: most props that cost there are larger.
Works with or without the replays. The pop-in was not judged; the screenshot comparison cannot separate it from
frame-to-frame noise at the Low preset.

### `r_pbr_light_passes_distance <units>` (default 1024, 0 = split at any distance)

Two-pass lighting saves pixel cost and costs one more draw of the geometry. GPU ms, split everywhere / within
1024 units / single pass:

| Scene | Ultra, 1080p | Low tier |
|---|---|---|
| zc1_m1 view | 88.4 / 79.9 / 90.2 | 39.0 / 37.4 / 34.0 |
| `test_3_2.dem` tick 15000 | 54.2 / 53.6 / 60.9 | 22.9 / 21.2 / 20.5 |
| `test_3_2.dem` tick 21500 | 61.1-66.9 / 65.9 / 73.6 | 22.4 / 21.6 / 24.1 |

The low-tier column was measured with the card over its memory budget, so read its differences, not its totals.

### `r_dx12_merge_prim_lists` (default 1)

At the view 274 displacements were drawn through the whole material each; now 98 draws per pass, 530 fewer draws
and 370 fewer pipeline binds per frame. GPU 77.2 -> 75.4 ms (Ultra, 1080p), 25.1 -> 24.4 ms at 640x480.

### `r_dx12_prop_lighting_origin` (default 1)

A fix found by the replay verify: the engine sets no lighting origin for props with baked vertex lighting, so they
took local lights and cubemaps from wherever the previously drawn model was (1,900-2,300 units away on zc1_m1).
At three of six points on the camera path props are lit visibly differently (a truss walkway is clearly darker).
0 gives the old look. Which look is intended has not been judged.

## Diagnostics

| Switch | Use |
|---|---|
| `-dx12stats` (launch) | Prints per-frame replay, fast-path, instancing and level-of-detail counts and verify differences |
| `r_dx12_prop_prepass_replay 2`, `r_dx12_prop_color_replay 2` | Capture verify |
| `r_dx12_prop_replay_fast 2` | Fast-path verify |
| `r_dx12_prop_lod_report` | Lists the next frame's static props by model, triangles and level; needs the colour replay |
| `r_shadowmap_prop_details 1` | Restores per-prop rows in `r_shadowmap_stats`; takes the slow lookup per prop draw |

## Required with this build

Rebuild the shader pack: `src\devtools\bin\buildshaders_dx12.bat -game <path to game\mod_l4d2>` (about 100 s). The
published shader files are not in git. With an old pack, instancing and the prepass leaf-lighting saving stay off.

## Shadow-map CPU work (2026-11-29, Ryzen 7 7700 + RTX 4070 SUPER)

Measured with `test.dem` (c1m1_hotel, 16 s), the user's settings (Ultra, 1920x1080, `mat_queue_mode -1`, SMAA T2x).
Per-thread CPU comes from OS thread times, divided by the frames presented in the same window (9 s, `fps_max 0`).
The other runs interleave the old and new builds, two runs each. Profiles are from a user-mode stack sampler
(`C:/l4d2_scratch/cpuprof/sampler.cpp`; ETW needs an elevated session).

Before the change, realtime shadow maps were half the CPU frame: `r_shadowmap_enable 0` took the frame from 7.8 to
4.0 ms. The largest single item was viewmodel self-shadowing, at 1.9 ms with 4 lights and 6.8 ms with 16. For every
light face the viewmodel touched, it copied the shared chart and redrew every nearby moving caster into the copy.

| ms per frame | Frame, old | Frame, new | Render thread, old -> new | Main thread, old -> new | GPU, old -> new |
|---|---:|---:|---:|---:|---:|
| 4 shadowed lights | 8.04 | 6.70 | 7.30 -> 6.02 | 5.01 -> 4.50 | 3.81 -> 3.72 |
| 16 shadowed lights | 16.33 | 10.70 | 15.28 -> 9.67 | 9.27 -> 7.26 | 7.00 -> 4.98 |
| `r_shadowmap_enable 0` | 4.05 | 4.25 | 3.45 -> 3.70 | 2.28 -> 2.83 | 2.79 -> 2.81 |

| Cvar | Saved in `config.cfg` | What it does |
|---|---|---|
| `r_shadowmap_viewmodel_lights 4` | yes | The brightest shadowed local lights at the viewmodel each get a chart fitted to it, CS:GO's viewmodel cascade applied per light: a frustum from the emitter around a sphere about the eye that holds the viewmodel. The chart holds the world, static props, moving casters and the viewmodel. Its clean layer is redrawn only when the eye leaves the sphere's margin. The viewmodel samples the shared charts of the other lights. |
| `r_shadowmap_viewmodel_resolution 1024` | yes | Side of each of those charts (256-1024) |
| `r_shadowmap_caster_reuse 1` | no | A moving caster is drawn into the first chart of the frame. Later charts add its recorded batched draws instead. Applies only to models whose every shadow draw was batched: with retained casters (below) that is every model they take; on the engine path, not alpha-tested and no flex. Worth 0.1-0.3 ms before retained casters; with them, on and off measure the same. |

`r_shadowmap_enable 0` now keeps the sun's static map, which holds the world and static props and is redrawn only
when they change. Models and props in a building's shadow no longer take full sun, at 0.2 ms per frame (caster
collection on the main thread). Lights without a shadow map, including editor lights past their budget, take the
model-origin trace on models, so they no longer light a model through a wall.

### Retained shadow casters (2026-11-30)

Every chart used to draw each moving model and each static prop through studiorender and the material system. With
16 lights that was 4.3-4.8 ms of the render thread, against 2.2 ms with no shadows at all. Now the client lists the
strips studiorender would draw for a model under the depth-write override, once per model, LOD, body and skin
(`shadowmaps_dx12.cpp` `BuildRetainedCaster`, after `R_StudioDrawPoints` / `R_StudioDrawGroupHWSkin`). It registers
them with the backend (`IShaderAPIDX12Lighting::RegisterRetainedCaster`), and per chart sends only the pose-to-world
bones (`DrawRetainedCaster`). The backend puts the strips straight into the open caster batch
(`shaderapidx12/retained_casters_dx12.cpp`). Hooks: `C_BaseAnimating::DoInternalDrawModel` for moving models, and the
static batch of `CFeatureShadowDepthView::Draw` for static props, which picks the LOD as `DrawStaticPropArrayFast`
does. The viewmodel's own charts are now batched as well. Render-thread studiorender with 16 lights:
4.3-4.8 -> 1.5-2.3 ms.

Interleaved, two runs each, `r_shadowmap_retained_casters` 0 -> 1 (ms per frame):

| ms per frame | Frame | Render thread | Main thread | GPU |
|---|---:|---:|---:|---:|
| 4 shadowed lights | 7.47 -> 6.29 | 6.14 -> 5.19 | 4.73 -> 4.32 | 3.72 -> 3.73 |
| 16 shadowed lights | 11.47 -> 7.88 | 9.76 -> 6.53 | 7.44 -> 5.97 | 5.99 -> 4.93 |

Shadow triangles per frame are the same both ways at 16 lights (5.9-6.4 million, caster reuse off). The GPU time drops
because of fewer, instanced draws, not coarser LODs.

| Cvar | Saved in `config.cfg` | What it does |
|---|---|---|
| `r_shadowmap_retained_casters 1` | no | Moving models and static props go into the shadow charts from their retained strip lists. 0 draws them through the engine. |

What stays on the engine path: materials with `$treesway`, software-skinned mesh groups, triangle strips, and a
multi-bone static prop. Also a model whose depth-write variant the backend has not yet seen drawn: it learns the
snapshot, pixel shader and alpha-threshold block of `__DepthWrite<alpha><nocull>[treesway]` from engine draws.
Differences from the engine: flexes are not applied (faces cast their neutral pose), eyeballs cast nothing, and a
material translucent only through its alpha modulation is rebuilt on its next draw instead. Alpha-tested casters
(foliage, hair) sample their base texture by name at their `$AlphaTestReference`. This needs the rebuilt
`depthwrite_instanced_vs51` (it now passes `TEXCOORD0`). In c1m1, on/off screenshots of the sun, local lights, an
alpha-tested `flower_barrel` and the viewmodel differ no more than two shots with the same setting.

### Thread overlap and the shadow submission path (2026-11-30)

What already runs in parallel: the backend records into its own command stream. A submission worker and two record
lanes replay that stream into D3D12 lists, so D3D12 calls are off the render thread. The render thread runs the
material-system queue in order: studiorender, the material shaders and `DrawBuffers` (pipeline, bindings and
constants per draw). That order is the engine's and cannot be split across threads without replacing studiorender
and the material system for the main view. The main and render threads overlap one frame apart. Classifying stack
samples by which thread waits (4 lights): both run 4.2 ms, each runs alone about 1 ms while the other waits. The
frame is their sum, set by frame-to-frame load differences (charts rebuild on some frames only).

Changes, each removing serial work from one of the two threads:

| Change | Where | Effect |
|---|---|---|
| Caster runs (`r_dx12_caster_runs`, default 1, not saved) | `FlushShadowCasterBatch`: groups are sorted by snapshot, VS variant, vertex format, sky-clip exemption and alpha texture/reference. The first of each run goes through `DrawBuffers`; the rest reuse its pipeline and bindings, moving only the instance-transform root SRV and the geometry (`ContinueCasterRun`, `CPipelineCacheDX12::RebindInstanceTransforms`). | 98% of instanced caster draws continued; render thread flush at 16 lights 1.46 -> 0.20-0.40 ms |
| Coalesced retained draws | `CLightingDX12::DrawRetainedCaster`: consecutive draws of the main thread share one queued packet; any other lighting packet of that thread sends it first, so queue order is kept | One packet and queue flush per run of casters instead of per caster |
| Compute dispatches replay on any lane | `ExternalCommand(..., submitThread=false)` for `ComputeReplayThunk`, which only records list commands. Upscaler and frame-generation callbacks still drain both sides. | No render-thread drain of the replay workers per chunk holding a compute dispatch |
| Face caster keys sorted with `std::sort` | `CollectFaceJob` (was `qsort` through a function pointer, per spot light face) | Main thread 0.42 -> 0.18-0.24 ms at 16 lights |

`test.dem`, ms per frame (two runs each; before = end of the retained casters section above):

| | Frame | Render thread | Main thread |
|---|---:|---:|---:|
| 4 shadowed lights | 6.29 -> 5.63-5.84 | 5.19 -> 4.60-4.77 | 4.32 -> 4.09-4.14 |
| 16 shadowed lights | 7.88 -> 6.85-6.88 | 6.53 -> 5.60-5.62 | 5.97 -> 5.30-5.34 |

GPU time is unchanged (3.72 and 4.93 ms). The A/B screenshots of `r_dx12_caster_runs` 0/1 differ no more than two
shots with the same setting. They cover sun, the 16-light hallway with the viewmodel, and the alpha-tested barrel.
