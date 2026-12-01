# Renderer rewrite baseline

The reference is `renderer_rewrite` at `6fda186fadb2a244b739250b3048de7a7e953854`, before replacing either
renderer DLL. The launcher uses the Source SDK Base 2013 Multiplayer `materialsystem.dll` and `studiorender.dll`
with the mod's DX12 shader API and shaders.

Machine: Intel Core i5-9400F (6 cores / 6 threads), NVIDIA GeForce GTX 1050 (2 GiB, driver 580.97), Windows
10.0.20348. The old Ryzen 7 7700 / RTX 4070 SUPER results are not comparable. Both lanes use windowed
1280×720, native render scale, `mat_queue_mode -1`, VSync and frame generation off.

The initial shared binaries predated the reference commit, so the captures deploy a fresh worktree build.
`gpurun.py --deploy` serializes the sessions and restores the shared installation after each run.
`reference_build.txt` records the built hashes, the run manifests record the loaded binaries, and each
`events.log` records the full launcher command line and ordered console commands.

## Reproduce

Requires Python 3.12 with `Pillow`, `numpy` and `psutil`, the installed campaign content, and the existing
`C:/l4d2_work/acceptance` smoke harness and `C:/l4d2_work/tools/gpurun.py`. `L4D2_WORK_ROOT` can point the
scripts at another installation of those tools. Build the branch's shader pack and DLLs in its own worktree.
On the reference worktree, `wt_setup.sh` built `all` with the pinned toolchain and `wt_build.bat` built
`launcher_main_win64_l4d2`. Run from the worktree root in Bash:

```bash
export L4D2_JOB_ROOT=C:/l4d2_scratch/Rewrite/Stage2Baseline
runner=C:/l4d2_work/tools/gpurun.py
deploy=C:/l4d2_wt/Stage2Baseline
py -3.12 -B "$runner" --deploy "$deploy" -- bash -c '
  set -e
  py -3.12 -B scripts/rewrite/capture_poses.py capture poses_a9
  py -3.12 -B scripts/rewrite/capture_poses.py capture poses_b9
  py -3.12 -B scripts/rewrite/capture_poses.py compare \
    "$L4D2_JOB_ROOT/poses_a9" "$L4D2_JOB_ROOT/poses_b9" "$L4D2_JOB_ROOT/pose_diff.json"
'
```

```bash
py -3.12 -B "$runner" --quiet-cpu --deploy "$deploy" -- \
  py -3.12 -B scripts/rewrite/profile_demo.py c5loaded_4_a 4
py -3.12 -B "$runner" --quiet-cpu --deploy "$deploy" -- bash -c '
  set -e
  for spec in 16_a:16 off_a:off off_b:off 16_b:16 4_b:4; do
    py -3.12 -B scripts/rewrite/profile_demo.py "c5final_${spec%:*}" "${spec#*:}"
  done
'
```

Use a new label for each capture. Both capture commands accept launcher arguments after `--`, for example
`capture poses_stockstudio -- -stockstudiorender` or `demo_stockstudio_4 4 -- -stockstudiorender`.
DX12 always uses the owned material system on current builds. Reproduce historical stock material
results only with the recorded reference revision, and compare with the same commands and content.

## Image poses

`capture_poses.py` loads each map in local co-op. It stops the director and survivor/NextBot AI, uses `noclip`
so physics does not move the camera, turns off precipitation, wind and particle draws, and keeps the map's
baked time of day. Temporal AA is off for the image lane; exposure is held at `mat_force_tonemap_scale 1`.
The hotel intro cameras are released and the flashlight is disabled before capture. `setpos_exact` specifies
the player origin, `setang_exact` sets the eye angles, and `getpos` checks the actual rendered orientation.
It captures engine `screenshot` TGAs, then converts their RGB pixels to PNG without JPEG compression. The
console is hidden, the HUD is off, and only the viewmodel pose shows the weapon.

| Pose | Map | `setpos_exact` | `setang_exact` |
|---|---|---|---|
| Roof | `c1m1_hotel` | `653.46 5522.71 2852` | `28.94 -106.03 0` |
| Hallway | `c1m1_hotel` | `227.1 5622.44 2656.03125` | `3 0 0` |
| Viewmodel | `c1m1_hotel` | `2168 5630 2464.03125` | `12 90 0` |
| Infected | `c1m1_hotel` | `232 5634 2656.03125` | `2 0 0` |
| Street | `c1m2_streets` | `1960 3200 615` | `8 -137 0` |
| Glass | `c1m3_mall` | `1650 -2900 280` | `4 151 0` |
| Spotlight | `c1m3_mall` | `850 -2150 280.03125` | `-8 55 0` |
| Mall floor | `c1m3_mall` | `4500 -2800 0.03125` | `8 180 0` |

The viewmodel is `weapon_rifle` at viewmodel FOV 44. The infected fixture is a native Witch at
`307 5634 2656.03125` facing `0 180 0`. It holds the `Idle_Standing` sequence at cycle `0.25`; one pistol
shot from the same camera at pitch `13` adds the impact, then the script reapplies the idle cycle and
sets `jaw_drop` to `0.85`. The harness checks the hit via the Witch's health and logs the flex readback.
It also saves a control after removing decals and another with `jaw_drop` reset to zero.

The comparator uses unaligned RGB8 pixels: max and mean absolute channel error in levels from 0 to 255,
and the percentage of pixels whose largest channel error exceeds 0, 8, or 32. Use the unrounded per-pose
values from `pose_diff.json` as upper limits on reference/candidate differences, not one global threshold.

`poses_a9` versus `poses_b9`, two independent game launches:

| Pose | Max abs | Mean abs | Pixels > 0 (%) | Pixels > 8 (%) | Pixels > 32 (%) |
|---|---:|---:|---:|---:|---:|
| Roof | 129 | 1.98821 | 89.55610 | 1.30512 | 0.20822 |
| Hallway | 243 | 2.82612 | 93.57530 | 3.73611 | 0.05328 |
| Viewmodel | 39 | 3.05020 | 92.75911 | 5.70269 | 0.00022 |
| Infected | 243 | 2.66936 | 93.22222 | 3.03613 | 0.05425 |
| Street | 137 | 2.77290 | 92.77398 | 4.26009 | 0.03559 |
| Glass | 63 | 6.20655 | 89.08594 | 33.16753 | 0.01183 |
| Spotlight | 118 | 4.36928 | 95.26074 | 14.34332 | 0.02865 |
| Mall floor | 37 | 6.72458 | 89.96094 | 35.72342 | 0.00901 |

The hit lowered the Witch's health from 800 to 766 on both runs; both logs confirm the fixed origin and
facing and the change from neutral to `jaw_drop 0.85`. The dark mall floor and glass poses have the widest
low-amplitude variation. Inspect these images alongside the metrics; a single pair is a noise observation,
not a confidence interval.

## Timed demo window

The original `game/mod_l4d2/test.dem` (553,394 bytes, SHA-256
`7b7e0383b645445c81ff6d9c34d0c1372fcc9972745e425b8235ca5304107a56`) does not qualify on this build.
It loads `c1m1_hotel`, but reports missing string tables and a missing end tag. Direct playback returns
to the menu after 12 render frames. With `demo_debug 1`, it reads the first tick-0 gameplay packet
and stops without reaching demo tick 169; the trace is in `demo_debug_4/console.log`.

The approved substitute is `C:/Users/Administrator/Downloads/test_3_2.dem` (`c5m4_quarter`, 6,528,405 bytes,
SHA-256 `c0f4a72feca7a2a32a832d32548fb6f9754f6980fefc6cd1524a459ebb27c2b1`), the demo used in the earlier CPU
hot-path work. The window spans **demo ticks 15004–15543** (server ticks 14888–15427), about 9 s at 60 Hz.
The sampler leaves the source file intact, adds two pause/echo commands after the pinned packets in a
temporary playback copy, and seeks to tick 14980 before the start marker. The copy is removed from the
game after the run. The sampler warms the paused view, plays the whole window once at `demo_timescale 1`,
then seeks back and waits at the start marker before timing the second pass in the same process. Use
`profile_demo.py --no-warmup LABEL 4` to measure the first pass for startup diagnostics.
The demo lane uses native SMAA T2x (`r_upscaler 5`).

The sampler uses Windows user+kernel thread time via `psutil.Process.threads()` just before resume and when
the end marker is logged. The game window owns the main thread. The render candidate is the busiest measured
non-main worker whose CPU use drops by at least 75% when `mat_queue_mode` is set to `0` after the sample.
That identifies queue-dependent work, but does not distinguish the renderer from its dependent workers.
CPU numbers are busy milliseconds per Present, not elapsed frame times, and the threads overlap rather than add.

`-dx12psotrace` writes true DXGI Present QPC timestamps to `present-qpc.bin`; the mean gap is the frame time.
`-dx12stats -dx12statsframes 30` reports D3D12 GPU timestamp blocks. GPU ms is weighted by the samples in the
complete interior blocks, excluding the first and last reports at the boundaries. The pause telemetry and
sampler boundaries are in `window.log` and `profile.json`. `r_shadowmap_stats` runs after the sample.

The 4- and 16-light settings are caps (`r_shadowmap_max_realtime_lights`), not guarantees for a particular
frame. `off` is `r_shadowmap_enable 0`: no realtime local shadow maps, but static sun visibility and baked
lighting stay enabled. It does not mean every shadow feature is disabled.

### Driver warm-up

Loading the pipeline library and warming a paused view are not enough to measure steady-state CPU use.
In the archived 4-light traces, the four NVIDIA worker threads still spent seconds in `nvgpucomp64.dll`
on the first moving pass, then went idle. The table counts samples whose instruction pointer was inside
the compiler DLL, split by elapsed time since trace start:

| Trace | 0–3 s | 3–6 s | 6 s–end | Graphics cache-miss creates / Present |
|---|---:|---:|---:|---:|
| `Stage3Flex/simd_stock` (stock providers, all game threads) | 6,636 | 3,590 | 0 | 0 / 220 |
| `Stage6Light/trace_1796088240546723300/trace_base4a` (four NVIDIA workers) | 6,293 | 2,039 | 0 | 0 / 222 |
| `Stage6Light/trace_1796088240546723300/trace_new4a` (four NVIDIA workers) | 4,341 | 1,207 | 0 | 0 / 225 |

`-dx12psotrace` logs timestamped graphics cache-miss creates; `psoCreates` in `-dx12stats` reports the
same path per frame. Both Stage 6 traces also logged 1,219 pipeline-library loads and no recipe compiles
during loading. The burst isn't evidence of per-frame PSO key churn or of `--deploy` discarding the
library: the renderer stores it under `%LOCALAPPDATA%/SourceDX12` (or `SOURCE_DX12_CACHE_HOME/SourceDX12`
for an isolated capture), outside the game files that `gpurun.py` restores. The untimed playback lets
the driver finish its first-use work without changing the renderer or disabling driver optimizations.

## Timing results

These historical timings used `--quiet-cpu` and the first replay (now `--no-warmup`).
Resident lights are the number reported by `r_shadowmap_stats` directly after the window, not the
number of baked lights. Frame, CPU, and GPU columns are milliseconds per frame.

| Capture | Light cap | Resident | Window (s) | Presents | GPU samples | Frame | Main CPU | Render candidate | GPU |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `c5loaded_4_a` | 4 | 4 | 9.07 | 215 | 150 | 42.32 | 18.75 | 37.94 | 39.51 |
| `c5final_4_b` | 4 | 4 | 9.07 | 218 | 180 | 41.73 | 15.48 | 13.76 | 39.37 |
| `c5final_16_a` | 16 | 16 | 9.44 | 139 | 90 | 68.00 | 24.84 | 50.92 | 65.88 |
| `c5final_16_b` | 16 | 16 | 9.38 | 135 | 90 | 69.64 | 25.58 | 19.91 | 67.75 |
| `c5final_off_a` | off | 0 | 9.01 | 316 | 270 | 28.53 | 13.15 | 24.87 | 27.23 |
| `c5final_off_b` | off | 0 | 8.98 | 317 | 240 | 28.38 | 12.32 | 11.88 | 27.62 |

Frame and GPU time repeated within 3% at each setting. Render-candidate CPU did not: the repeat can select
a different queue-dependent worker. Keep those values as diagnostic data; do not use them as a render-thread
regression threshold without identifying the thread by stack. All measured thread IDs and times are in
each run's `profile.json`. Both image manifests and all six timing manifests agree on the loaded binary hashes.

## Recording-thread allocation counter

With `sv_cheats 1` on a local replay, set `mat_dx12_alloc_count 1` to count SDK tier0 `Alloc`/`Realloc`
requests from shader API `BeginFrame` to device `Present` on the DX12 recording owner. That is the
material-queue worker when queued, or the main thread in immediate mode. If recording ownership is
transferred mid-frame, the same tally continues on the new owner and the report names the Present
owner. A nested allocator call is not a second request. The counter excludes allocations that bypass
tier0 (including direct CRT/Win32 heap calls) and work on non-owner threads. It counts frame-wide
requests, not just requests made during draws.

The native allocator keeps its state and all other vtable entries. Only the opt-in counter interposes
the four allocation entries of the recognized SDK 2013 MP x64 ABI. Changes apply at the next recording
frame boundary. When disabled (the default), the native vtable is used, with no per-allocation interception.
The first opt-in holds an extra loader reference until renderer shutdown so restoring the vtable
does not invalidate an in-flight wrapper call.

`mat_dx12_alloc_stats [frames]` requests min/average/max over the last 120 recorded frames by default
(up to 1024). It reports on the recording owner at the next Present and lists the top five modules by
sampled immediate return address (every 64 requests, up to 32 samples per frame). A module is not a full
allocation stack. With `-dx12stats`, each periodic report also includes a `render alloc/frame` line.
`profile_demo.py --alloc-count` aggregates the interior reports and uses their Present owner thread ID
instead of the queue-toggle estimate for CPU timing. Use `--queue-mode 2` to force threaded queuing;
the default is `-1`.

```bash
export L4D2_JOB_ROOT=C:/l4d2_scratch/Rewrite/AllocCounter
py -3.12 -B C:/l4d2_work/tools/gpurun.py --quiet-cpu --deploy C:/l4d2_wt/Integ -- \
  py -3.12 -B scripts/rewrite/profile_demo.py --alloc-count alloc4_owned 4
```

The historical measurement below used the Stage 0 stock material and studio DLLs, not the owned
stack in the current recipe. At four resident lights with `mat_queue_mode -1`, the timed window
recorded **343.45 requests/frame** (131 min, 1,045 max; 51,517 requests over 150 interior frames).
The recording owner was TID 15128, distinct from main TID 16680. The explicit recent-frame report
sampled 685 requests in `shaderapidx12.dll` and 3 in `studiorender.dll`.

The `mat_queue_mode 0` check counted on main TID 17284 (1,351.94 requests/frame). It includes
main-thread work that the queued run excludes, so it is not a like-for-like allocation target.
Both runs confirmed the disabled report and exited cleanly, including a quit after re-enabling
the counter in immediate mode. Raw results: `alloc4_baseline/` and `alloc4_mode0_lifetime/`.

## Stage 6 cutover gate

**Not accepted for visual parity.** All eight fixed poses were captured with verified camera coordinates.
None met every archived Stage 4 owned repeat limit against the archived Stage 4/5 references. The candidate
used the ambient cube on all three maps. Comparing instead with a fresh Stage 5 `7acdecdf` capture with the
same probe fallback, and **without changing the limits**, viewmodel, infected, glass and spotlight passed.
Roof and hallway exceeded at least one pixel threshold, street exceeded the mean and three pixel fractions,
and mall floor exceeded the mean and nonzero fraction. Thus matching probe residency explains part, not all,
of the difference. The fixed-tick owner draw/triangle census also differed; only relight matched exactly.

Queue mode 2 completed c1m1–c1m4, the c1m1→c1m2 map change and `valve.bik` playback on `-dx12debug`
with no reported device errors or assertions. Alt+Tab is not a fresh Stage 6 pass: the switch away reached
a different window from the test witness, so return was not verified. The [renderer decisions](renderer_rewrite_decisions.md)
record the worker experiment and the NVRHI decision. Raw image witnesses: `Rewrite/Stage6Final/{poses.json,matched_s5.json}`.

Warmed `test_3_2.dem`, ticks 15004–15543, i5-9400F / GTX 1050. Times are **A/B repeats**, not switch-off/on.
Owner is the observed recording thread, distinct from the window thread. GPU uses interior native timestamp
blocks; frame uses DXGI Present intervals. Counted frames are separate from both timing windows.

| Lights / queue | Frame ms | Main CPU ms | Owner CPU ms | GPU ms | Owner tier0 requests / counted frames |
|---|---:|---:|---:|---:|---:|
| 4 / −1 | 72.98 / 73.47 | 13.63 / 15.29 | 15.74 / 16.74 | 68.12 / 55.77 | 5 / 30 |
| 16 / −1 | 114.00 / 124.06 | 24.20 / 24.97 | 26.96 / 28.83 | 95.50 / 119.33 | 18 / 60 |
| off / −1 | 36.61 / 35.89 | 8.94 / 9.42 | 9.31 / 9.67 | 33.47 / 31.12 | 57 / 150 |
| 4 / 2 | 92.96 / 93.33 | 15.76 / 14.73 | 17.80 / 16.67 | 63.61 / 90.09 | 9 / 60 |

At four lights both CPU threads were below GPU time in both queue modes. The counted caster scopes saw zero
tier0 requests across 75,085, 207,447 and 90,461 worker draws in the three shadow-enabled lanes, respectively.
There were no worker draws with shadows off. This is not a claim of zero whole-frame or driver allocations.
The final frame times exceed the historical Stage 4/5 references. Adapter budgets varied enough that some
replays admitted no probe streaming pool; these runs do not establish a like-for-like historical speedup.

A contemporaneous Stage 5 replay with the same frame-only timer and queue −1 also ran much slower
than the archive. Mean of the two runs, Stage 5 → Stage 6 (frame / GPU ms): four lights **73.57 / 58.64 →
73.23 / 61.95**; sixteen **121.29 / 110.05 → 119.03 / 107.41**; shadows off **31.99 / 30.67 →
36.25 / 32.29**. Four-light GPU and shadows-off frame/GPU did not show neutrality. With shadows off
there were no caster-worker draws, so the shadows-off delta cannot be attributed to executing caster lists.
The no-regression gate remains open; the two samples do not establish the cause of the difference.
