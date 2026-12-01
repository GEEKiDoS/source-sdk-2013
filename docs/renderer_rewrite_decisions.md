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
