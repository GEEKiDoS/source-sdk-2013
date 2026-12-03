# Renderer rewrite decisions

## Keep the native D3D12 backend

Do not introduce NVRHI for the parallel-recording cutover. On the i5-9400F / GTX 1050,
worker casters were neutral at four shadowed lights (40.50 vs 40.51 ms/Present) and improved
16-light recording-owner CPU (49.56 vs 51.76 ms/Present) and GPU time (65.80 vs 68.15 ms).
These are comparisons between two **native** paths, not an NVRHI benchmark. They show that
command-list granularity and draw ordering matter on this workload; an RHI would not decide
either for us. Keeping native barriers, descriptors and upload storage costs maintenance but
does not introduce another cache or ownership boundary in the measured path.

Reopen the decision only when **all three** conditions hold:

1. A second graphics backend is committed, not merely possible.
2. The integration demonstrably preserves native device, queue, swap-chain, PSO and root-signature
   ownership (including pipeline-library reuse and upscaler interop), without per-draw allocations or locks.
3. A warmed, paired four-light replay shows frame, owner CPU and GPU time within native repeat noise.

There is no committed second backend, validated integration, or matched NVRHI replay in this gate.

## Keep ordinary model draws ordered

The final retry compared minimum **24-draw** worker lists with ordered model draws; both arms used worker
casters. The collector already coalesced across CPU descriptor and constant writes, and submitted worker and
continuation lists together in one `ExecuteCommandLists`. Model segments declared no exit barriers. Crossing a
GPU command, attachment change or ordered draw to collect more work would have changed execution order.

Pinned demo, queue mode −1, one warm replay per arm; measured pair order reversed on repeat.
Times are ms per Present (GPU: interior native timestamp blocks). These are the model retry, not cutover timings.

| Shadowed lights | Ordered frame, A/B | Worker frame, A/B | Ordered GPU, A/B | Worker GPU, A/B |
|---|---:|---:|---:|---:|
| 4 | 40.90 / 46.88 | 44.69 / 54.27 | 39.10 / 43.24 | 43.62 / 52.74 |
| 16 | 113.24 / 113.52 | 82.86 / 91.59 | 106.67 / 118.63 | 84.56 / 92.68 |
| off | 37.63 / 36.56 | 37.05 / 35.80 | 35.96 / 37.06 | 35.74 / 32.87 |

At four lights the worker actually recorded 37,495 and 31,325 colour/depth draws across the timed windows.
Frame and GPU time increased in both paired comparisons. Although the other configurations improved in this
trial and absolute timings varied substantially, the requirement was no regression **at every setting**.
Remove the ordinary model collector, its switches and queue hooks; keep shadow caster recording. The data
do not isolate a GPU idle bubble or a particular barrier as the cause.

## Use caster workers only with multicore rendering

Shadow casters use ordered recording when `mat_queue_mode 0` disables multicore rendering.
They can use workers when the material system runs its queued render thread (`2`, or `-1` when
the engine chooses threaded rendering). The change applies at the same frame boundary as the
material queue switch.

The lane budget uses physical cores, reserving one each for the main, material replay and DX12
submission threads and one for the driver. Queued mode reserves at least one lane, up to the
segment capacity of the backend. The job pool can lower that limit, and each eligible segment
uses at most one lane.
On the six-core i5-9400F that gives a budget of two in queued mode and none in immediate mode.
`dx12_worker_stats` reports the active lane limit and cumulative segment count.

## Require the owned material system for DX12

DX12 always loads `materialsystem_mod.dll`; `-stockmaterialsystem` no longer selects another DLL.
Use `-stockstudiorender` to compare the SDK studio renderer in isolation, or `-dx9` to use the
complete legacy renderer. Dedicated servers continue to use the SDK server stack.

## Use a single DX12 shader library

DX12 loads only `stdshader_dx12.dll`. It owns the L4D2 material shader names and their
native programs; neither the L4D2 game shader DLL nor add-on shader DLLs can override them.
`-dx9` still uses the SDK material system and the unchanged `game_shader_generic_l4d2.dll`.

## Stage 7 view recording: parked

The final warmed four-light replay on the i5-9400F / GTX 1050 measured 17.71 vs 18.29 ms/Present
for mode 0 vs 1, with recording-owner CPU at 13.46 vs 14.70 ms/Present. Mode 1 moved about
36.5% of draws to workers, versus about 33% in mode 0; about 63% still ran in order on the
owner. Keep Stage 6 recording. The unmerged experiment is on `perf/S7Owner` (`63ee073f15`).

## Compare Stage 8 with motion blur off in both arms

Keep velocity motion blur enabled by default. In `457d6458`, the moving replay selected
the copy-only shader variant with a zero blur multiplier even when the quality setting
requested a gather. Stage 8 runs the gather. Do not restore the broken behavior or
lower the default quality to recover the old frame time.

For the Stage 8 throughput gate, set `mat_motion_blur_enabled 0` in both builds and
compare adjacent warmed A/B/B/A recordings at 4 lights, 16 lights, and shadows off.
Record the default-settings result separately. With the shipped defaults at `3b7b9d41`,
frame time changed by +3.44%, +4.15%, and −1.61% at those caps, respectively. A
four-light GPU scope trace measured about 1.75 ms per full-screen gather versus
0.17 ms for the old copy-only draw. Those default-setting results include the cost of
working motion blur; gather optimization belongs to the paused GPU rewrite.

## Judge the roof TAAU integer-row case against the exact model

Keep the mathematically correct source row in Stage 8. At 1920 × 1080 output and
1280 × 720 render size, Halton phase 2 places the three roof proof sites on
integer source rows 182, 156 and 158. In `457d6458`, floating-point reassociation
puts the coordinate one ULP below that integer. The variance clamp then uses
the previous row even though the bilinear colour is continuous across the
boundary. The resulting colour error remains in history at Halton phase 11.

The paired native capture matches the correct-floor model within `6.104e-5`
HDR at all three sites. The old renderer matches only the below-floor model
with its own inputs; the correct-floor model misses its output by up to
`0.2880` HDR. See `S8Upscale/raw_pair_patch/matched_roof_integer_tie.json` in
the Stage 8 gate artifacts. Do not reproduce the reference bug. Keep the
strict image bounds unchanged and apply them where neither current sampling
nor retained history depends on this row tie.
