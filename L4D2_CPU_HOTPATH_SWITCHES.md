# CPU hot-path work: what was done and how to switch it

Branch `perf/CpuHotPath`, commits `c98d1c97` .. `97428d0b` (2026-11-27 and 28). This is the list of optimizations
from that work, the cvar that switches each one, what it measured and what it risks, for deciding the defaults.
Method, profiles and findings are in `L4D2_CPU_HOTPATH_PLAN.md`, section 7.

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
