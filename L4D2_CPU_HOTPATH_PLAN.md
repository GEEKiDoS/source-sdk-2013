# CPU hot-path rewrite plan (DX12 renderer, lighting and draw submission)

Status: Step 1 implemented on branch `perf/CpuHotPath` (section 7). Steps 2-6 are not started; section 8 lists what
reading the draw path added to their design. Written 2026-11-27 from a CPU profile at the reported slow view.

Scope: rewrite the functions that are measurably slow, not the whole renderer. Speed first; memory may be spent
freely (64-bit). `.hlight` / `.hprobe` format changes and structural changes are allowed (early alpha).

## 1. Evidence

Test view: `zc1_m1` (`C:/l4d2_work/testmap_zc`: `zc806.vpk` + `zc1_m1.light`), `setpos -4509.85 2976.80 471.71`,
`setang 24.95 -116.72 0`, director stopped. On the Ryzen 7 7700 + RTX 4070 SUPER it shows 7.10 ms GPU against a
15.60 ms frame, so about 8.5 ms of CPU limit.

Reproduced on the dev PC (i5-9400F, GTX 1050) at 640x480 with the registered default cvars the 4070 SUPER's
Ultra preset uses. Sampled at 1 kHz with stacks, normalized per real Present. Map state at the view: 36 baked
lights (13 relevant to the view, 4 realtime), 2,199 registered static props, about 2,060 shadow-caster candidates.

Main thread, `mat_queue_mode 0`: **32.3 ms CPU per frame** (30.2-30.5 in the toggle run). The 7700 is about
twice as fast per core, which matches its 15.6 ms frame.

| Phase (main thread, ms/frame) | Total | Our DX12 backend | Our shader DLL | Our client | Valve closed DLLs |
|---|---:|---:|---:|---:|---:|
| Static props | 10.87 | 6.92 | 0.90 | 0.15 | 2.38 |
| World brushes | 3.55 | 2.00 | 0.34 | 0.00 | 0.91 |
| Other opaque entities | 3.29 | 1.69 | 0.29 | 0.27 | 0.92 |
| Shadow and light view setup (`ShadowMapsDX12_BeginReceiverView`) | 3.19 | 0.63 | 0.09 | 1.50 | 0.62 |
| Rest of `CViewRender::Render` | 3.18 | 1.20 | 0.25 | 0.22 | 1.10 |
| Outside rendering (engine, server, sound, physics) | 2.89 | 0.05 | 0.00 | 0.33 | 2.44 |
| Translucents | 1.85 | 0.94 | 0.17 | 0.12 | 0.55 |
| `OnRenderStart` (animation, simulation) | 1.04 | 0.00 | 0.00 | 0.55 | 0.48 |
| Build render lists | 0.82 | 0.00 | 0.00 | 0.38 | 0.43 |
| Flashlight depth (`CShadowDepthView`) | 0.75 | 0.16 | 0.01 | 0.07 | 0.48 |
| Motion vectors, skybox, viewmodels | 0.87 | 0.27 | 0.09 | 0.11 | 0.38 |
| **Total** | **32.29** | **13.85** | **2.15** | **3.70** | **10.71** |

Driver, D3D12 runtime and ntdll (locks, heap) make up the remaining 1.9 ms.

Findings:

1. **Half the main thread is our own per-draw code.** 16.7 ms is self time inside `shaderapidx12.dll` and
   `stdshader_dx12.dll` (including the locks they take). No single function dominates:

   | Self time inside our DX12 backend and shader DLL | ms/frame |
   |---|---:|
   | `DrawBuffers` / `DrawMesh` / command recorder | 3.00 |
   | Unnamed lambdas and misc | 2.77 |
   | `memcmp`, `memcpy`, `strcmp`, `V_stricmp` | 2.43 |
   | Lighting preparation per draw | 2.14 |
   | Bindings, descriptors, samplers, cubemap selection | 1.99 |
   | Constant block writes and uploads | 1.44 |
   | `DrawPBR` and shader dynamic state | 1.28 |
   | Locks (SRW, `std::mutex`) | 0.82 |
   | Shader and pipeline resolve | 0.78 |

2. **4,764 draws per frame at about 5.5 us each.** Toggle run (main-thread CPU, same view):

   | Variant | Main CPU ms | Draws/frame | Constant uploads/frame |
   |---|---:|---:|---:|
   | Base (Ultra defaults) | 30.2 / 30.5 | 4,764 | 9,893 |
   | `r_pbr_light_passes 0` (single pass) | 29.2 | 3,484 | 5,211 |
   | `r_shadowmap_enable 0` | 27.4 | 4,200 | 9,888 |
   | `r_shadowmap_max_realtime_lights 1` | 29.3 | 4,452 | 9,883 |
   | `r_ssr 0; r_volumetric 0` | 29.8 | 4,760 | 9,891 |
   | `r_depth_prepass 0` (measurement only, not an option) | 25.2 | 3,573 | 7,671 |
   | Light passes, shadows, SSR, volumetrics all off | 25.8 | 2,924 | 5,205 |

   Turning every realtime lighting feature off saves only 4.5 ms. The depth prepass costs 5 ms because the client
   submits all opaque geometry through the engine a second time. The cost is draw throughput, not light count.

3. **Lighting-specific code is about 8.7 ms (27%)**, split as follows:

   | Lighting / shadow cost | ms/frame | Where |
   |---|---:|---|
   | Static-prop receiver lookup per draw | 1.54 | `CLightingDX12::PrepareStaticPropDraw`, `RecordPropDraw` |
   | Highres lightmap / probe binding per draw | 1.00 | `CHighresLightmapsDX12::PrepareDraw`, `PrepareProbeDraw`, `EnhancedMap`, `GetStatus` |
   | View tables per draw | 0.72 | `PrepareReceiverDraw`, `PrepareViewTables` (0.50 in `CopyDescriptorsSimple`), `Impl::Failed` |
   | Model light selection per draw | 0.42 | `CaptureModelRows`, `ModelJob::Compute`, plus 0.38 in `DX12StageModelRows` |
   | Other `CLightingDX12` | 0.20 | `Execute`, sky clip, projected lights |
   | Shadow-caster draw submission | 1.94 | `RenderChart` -> `CFeatureShadowDepthView::Draw` (sun 0.88, local 1.06) |
   | Shadow-caster query | 0.58 | `CollectReceiverCasters`, `EnumerateDynamicShadowCasters`, `IsEligibleShadowCaster` |
   | View packet, chart bookkeeping, relevance | 0.68 | `BuildSun`, `BuildLocal`, `BuildTiles` (0.04), `BeginView` |
   | Static-prop receiver registration per prop per frame | 0.52 | `ShadowMapsDX12_PrepareStaticPropReceiver` |
   | Flashlight depth | 1.00 | `CClientShadowMgr::ComputeShadowDepthTextures` |

   Light culling itself (`BuildTiles`) is 0.04 ms and is not a CPU problem.

4. With `mat_queue_mode -1` the same work moves: render thread 23.4 ms, main thread 11.6 ms, GPU submit thread
   15.3 ms (13.2 of it inside the NVIDIA driver). The per-draw costs above appear unchanged on the render thread,
   so every item below helps both modes.

5. **What the engine does per draw** (from the reference engine source in `C:/ref_source_engine/src`, a 2013-branch
   tree that is not the exact shipped build):
   - Static props go `CStaticPropMgr::DrawStaticProps` -> `CModelRender::DrawStaticPropArrayFast` (sorts by model and
     LOD, fetches each prop's light cache, cubemap and colour meshes) -> `CStudioRender::DrawModelStaticProp` ->
     per mesh `Bind(material)` -> per strip `IMesh::Draw`.
   - Every `IMesh::Draw` re-enters `CShaderSystem::DrawElements`: `SetDefaultState`, `BeginPass`, then the shader's
     whole `DrawElements`. So a prop with three strips runs our full dynamic-state path three times per pass.
   - Static-prop LOD is `GetLODForMetric( LODMetric( ComputePixelWidthOfSphere( origin, 0.5 ) ) )` clamped to
     `m_RootLOD`, unless `r_lod` or `r_staticprop_lod` forces one. All three functions are public.
   - The engine passes the material's change counter (`IMaterialInternal::GetChangeID`) to the shader on every
     draw, which is the signal a retained draw needs for material-var changes.
   - The depth prepass is a second full submission from the client (`viewrender.cpp`: viewmodels,
     `render->DrawWorldLists`, `DrawOpaqueRenderables`) between `BeginDepthPrepass` and `EndDepthPrepass`.

Earlier c1m1 fight profiles (2026-11-24) agree: no single hot function, the time is per-draw work.

Raw data and scripts: `C:/l4d2_scratch/LightPlan` (`job2/ZcView` stacks, `job4/ZcAB/ab.json`).

## 2. How current engines avoid this cost

| Engine / source | Technique | What it replaces here |
|---|---|---|
| Unreal Engine, Mesh Drawing Pipeline | Retained mode: static meshes build `FMeshDrawCommand`s once when added to the scene; each frame only selects visible cached commands. Identical commands merge into instanced draws. Per-primitive data lives in a scene-wide buffer indexed by primitive id; per-pass data in pass uniform buffers. Loose per-draw parameters prevent merging. | Per-draw state rebuild for static props |
| id Tech 7, "Rendering the Hellscape of Doom Eternal" (SIGGRAPH 2020) | Geometry sets of up to 256 meshes sharing a PSO drawn by one indirect call; instance id resolves all instance properties from buffers; the same merged buffer is reused for depth prepass and opaque. Reported result: opaque and pre-Z draw calls almost disappear, with CPU savings similar to the 5 ms GPU saving. | Prepass re-submission, draw count |
| Unreal Engine, Virtual Shadow Maps | Shadow pages cached across frames; static and dynamic geometry cached separately so a moving object never re-renders static depth; invalidation by caster bounds. | Per-frame caster query and chart work |
| Source 2 (shader structure as mirrored by ValveResourceFormat's renderer) | Lightmaps and light probe volumes store up to four light indices and strengths per texel (`g_tDirectLightIndices` / `g_tDirectLightStrengths`, `g_tLPV_Indices` / `g_tLPV_Scalars`); the shader loops those four and multiplies a stationary light's baked strength by its realtime shadow. No CPU light selection per object. | `ModelJob` light selection and BSP rays |
| Call of Duty: IW (Drobot, SIGGRAPH 2017), Unity URP Forward+, Source 2 | Light lists as flat bitmasks: one word per 32 lights per screen tile ANDed with a depth-bin mask (z-binning). CPU cost is a few range fills per light. | Tile CSR lists (GPU quality only) |

References: dev.epicgames.com/documentation/en-us/unreal-engine/mesh-drawing-pipeline-in-unreal-engine,
dev.epicgames.com/documentation/en-us/unreal-engine/virtual-shadow-maps-in-unreal-engine,
advances.realtimerendering.com/s2020/RenderingDoomEternal.pdf,
advances.realtimerendering.com/s2017/2017_Sig_Improved_Culling_final.pdf,
github.com/Unity-Technologies/Graphics (`ForwardLights.cs`),
github.com/ValveResourceFormat/ValveResourceFormat (`Renderer/Shaders/common/lighting.slang`, `light_cull.slang`).

The common rule: anything that does not change per frame is resolved once and stored in buffers the shader indexes;
a draw carries an index, not state.

## 3. Constraints

- `engine.dll`, `materialsystem.dll` and `studiorender.dll` are closed binaries. We own `client.dll`,
  `shaderapidx12.dll`, `stdshader_dx12.dll` and the baker.
- The reference engine source is used for logic only. Anything that depends on an address, a vtable slot or a
  struct offset is pinned by byte signature and checked by a startup self-test, with the unhooked path as fallback.
- Hacks are acceptable. The project already detours the closed DLLs with MinHook: `hlight_engine_bridge.cpp`, and
  `game/server/l4d2/bsp21/adapter.cpp`, which hooks `CStaticProp::DrawModel` and `CStaticPropMgr::DrawStaticProps`
  and reads the prop index from the renderable for per-prop tint.
- The depth prepass stays on in every case.
- No visible rendering change unless a step says so. Each step ships behind a cvar until its A/B passes, then the
  old path is deleted.
- No final-quality bakes on the GTX 1050 PC: format changes come with a converter for existing `.light` files.

## 4. Work items, in order

Estimates are for the dev PC, `mat_queue_mode 0`, this view, and are inferred from the measured buckets; they are
not measurements. Halve them for the 7700.

### Step 1. Per-draw lighting state resolved once (about -4 ms)

Rewrite `PrepareStaticPropDraw`, `PrepareReceiverDraw`, `PrepareViewTables`, `CaptureModelRows`,
`DX12ShadowmapSnapshot::Select`, `ShadowMapsDX12_PrepareStaticPropReceiver` and the highres/probe per-draw entry
points so a draw does no lookup, takes no lock and uploads nothing for lighting.

- **View state published once.** When a view packet is replayed, the recording thread builds one plain struct:
  descriptor table handle, view constant address, flags, failed bit. A draw copies it. `Impl::Failed` (two map
  finds under a mutex per draw), `CHighresLightmapsDX12::Rejected`, `GetStatus`, `EnhancedMap` and
  `ReceiverFeatureGeneration` become reads of atomics set at the state change.
- **Persistent descriptor table.** Shadow atlases, probe textures, visibility buffers and the static light table
  are written once per map into a persistent range. The per-view buffers (lights, tile ranges, tile indices) bind
  as root SRVs. This removes the 1,036-descriptor copy per fence.
- **Static-prop receiver table built at load.** After static-prop registration, build one GPU buffer of rows
  (visibility entry range, triangle range, baked-direct offset, style ids, model-to-world) for every
  prop x LOD x mesh, and all triangle topology buffers (1,054 are built lazily at draw time today) in a load job.
  Retained draws (Step 2) carry the row index directly. Draws that still come through the engine map to their row
  by an immutable open-addressing hash on (mesh token, pose bits). Either way: no mutex, no
  `shared_ptr`, no `std::map` with 160-byte keys. The per-draw 96-byte constant upload is replaced by one row
  index; styles are read in the shader from the view's style table. `RecordPropDraw` diagnostics run only under a
  launch flag.
- **Client registration once.** `ShadowMapsDX12_PrepareStaticPropReceiver` currently runs per prop per frame
  (model cache lock, two hash finds). Registration completes at level init; the per-frame call is removed.
- **Model light rows.** Until Step 6 replaces it: hot light fields in a 32-byte SoA instead of walking 608-byte
  records, a direct-mapped result cache without `make_shared` / `once_flag` / mutex, and removal of the per-draw
  duplicate-light scan if the manifest's removed worldlights already make it dead (verify first).

Files: `materialsystem/shaderapidx12/lighting_dx12.cpp`, `highres_lightmaps_dx12.cpp`, `shaderapi_dx12.cpp`
(`DrawBuffers` call sites), `stdshaders_dx12/cpp/lightmappedgeneric_dx9_helper.cpp`, `pbr_helper.cpp`,
`native_src/shadowmap_lighting.hlsli`, `pbr_lighting.hlsli`, `game/client/shadowmaps_dx12.cpp`.

Acceptance: buckets C1-C4 and B1 of `zc_report.py` sum to at most 0.5 ms (from 4.4); screenshot pair identical
within repeat noise; `r_shadowmap_stats` prop counters unchanged.

### Step 2. Retained static-prop draws (about -9 ms)

Static props are the largest cost: 10.9 ms across the main pass and the prepass, plus a share of shadow charts.
They are immutable, so the client draws them itself from data resolved once and the engine is skipped.

- **Geometry from public data.** The client walks `studiohwdata_t` the way `R_StudioRenderModel` and
  `R_StudioDrawGroupHWSkin` do (body parts, meshes, mesh groups, strips, material through the skin table) and
  stores, per prop x LOD, the list of (mesh, index range, primitive type, material). No engine call.
- **LOD from the engine's own formula** (finding 5), including the `r_lod` / `r_staticprop_lod` overrides.
- **State captured once per prop x LOD x pass kind.** The first time a prop is needed at a LOD it is drawn alone
  through `staticpropmgr->DrawStaticProps` (so the tint hook still applies) inside a backend capture scope. The
  scope records what the draw resolved to: PSO, material tables, the engine-supplied per-prop constants (ambient
  cube, engine lights, cubemap) and the receiver row from Step 1. Constants are copied into a persistent buffer,
  about 20 MB for a map this size. A miss costs what a draw costs today, so there is no hitch.
- **Per-view values out of per-draw blocks.** Anything view-dependent that today sits in a material or engine
  block (eye position, fog, view-projection products) moves to the view block, because a retained block is not
  rewritten per frame. The verify mode below finds these fields by comparing bytes.
- **Replay.** Each pass (prepass depth, main A or B, light C, sun and local shadow depth) gets one backend call
  with the visible prop ids and their LODs. The backend binds the stored tables and addresses and draws. No
  `studiorender`, no material system, no shader `DrawElements`.
- **Instancing second.** Identical (PSO, material, mesh) neighbours can later merge into instanced draws reading
  per-prop rows by instance id. That mainly cuts driver time on the submit thread (13 ms in the driver with
  Multicore on) and needs instanced variants of the model shaders, so it follows once replay is proven.
- **Engine path for a frame** when a prop is fading, has decals, or is inside a live dynamic light
  (`effects->CL_GetActiveDLights`, public). Decals on props are only visible inside the engine, so the engine's
  static-prop decal entry point gets a hook that flags the prop.
- **Never retained:** materials with proxies (`IMaterial::HasProxy`), non-enhanced maps, legacy shaders.
- **Invalidation:** map unload, device reset, PBR override transaction, receiver feature generation, a change of
  the material's `GetChangeID` (read once per visible material per frame), and an epoch bumped by change callbacks
  on every cvar the shader DLL reads in dynamic state.

Risks:
- `GetChangeID` is an internal virtual. Its slot comes from the reference headers and is confirmed at startup by
  changing a var on a scratch material and expecting the value to move; on failure the retained path stays off.
- A missed invalidation shows stale state. Verify mode (`r_dx12_retained_props 2`) draws a rotating sample of
  props through both paths each frame and compares LOD, meshes and constant bytes. A model that ever mismatches
  is excluded.

Files: new `materialsystem/shaderapidx12/retained_draws_dx12.{h,cpp}`, `shaderapi_dx12.cpp`, `pipeline_dx12.cpp`,
`game/client/viewrender.cpp` (`DrawOpaqueRenderables_DrawStaticProps`, prepass and shadow scene callers), new
`game/client/staticprop_draws_dx12.{h,cpp}`, `game/server/l4d2/bsp21/adapter.cpp` (decal hook), the generated
model cbuffers and `native_src/pbr_model_*.fxc` for the view-block move.

Acceptance: static-prop phase at most 2 ms (from 10.9); verify mode reports zero mismatches over the full
`test_3_2.dem`; screenshot pairs identical within repeat noise.

### Step 3. Depth prepass from one submission (about -2 ms after Step 2, more in entity-heavy scenes)

The prepass costs 5 ms here because world, entities and viewmodels are submitted through the engine twice. Step 2
removes the static-prop half. For the rest, the backend records two command lists while the client submits the
opaque scene once: a depth-only draw into the prepass list and the colour draw into the main list, sharing the
same uploaded constants and tables. Lists execute as prepass, then the screen-space passes that read prepass
depth, then colour.

- The client replaces the `BeginDepthPrepass` ... `EndDepthPrepass` re-submission with one bracket around the
  normal opaque submission.
- Depth-only state per draw comes from the snapshot the backend already classifies (`prepassNullPS`, coverage
  twins for alpha-tested materials).
- Resource states: the prepass list keeps scene depth writable throughout, the screen-space list is fully
  recorded before the first colour draw, so each list's entry state is known when it is recorded.

Risk: this changes the recording order the backend's scene boundaries and worker lanes assume. Do it after Step 2
and only if the re-profile still shows the prepass above 1.5 ms.

Acceptance: draws issued by the client per frame drop by the prepass count with GPU pass timings unchanged within
noise; prepass depth identical (compare the depth target at a fixed camera).

### Step 4. Shadow setup (about -2 ms)

Rewrite `CollectReceiverCasters` / `CollectSpatialCasters` / `DistributeCasters` and the dynamic-caster part of
`RenderChart`.

- **Caster registry.** One SoA array (bounds, flags, revision, sky region) updated by the existing move and
  registration events. Eligibility (`IsEligibleShadowCaster`, which queries materials) is cached per renderable and
  invalidated by those events, not recomputed per query.
- **Static casters never touched per frame.** Each light keeps its static caster list from the last static rebuild.
  Today about 2,000 static entries are copied and re-keyed every frame.
- **Dynamic casters by SIMD.** A few hundred boxes against each chart frustum in AVX2, producing the per-chart list
  and a revision hash in one pass. A chart whose hash is unchanged skips its dynamic layer without building keys.
- **Dynamic caster depth without the engine draw path.** Rigid dynamic props reuse Step 2 packets. Skinned casters
  upload their bone palette once per frame and every cascade and cube face draws instanced from it, instead of
  re-entering `C_BaseAnimating::DrawModel` per shadow view.
- The flashlight depth view uses the same registry and packets.

Acceptance: `ShadowMapsDX12_BeginReceiverView` at most 1.2 ms (from 3.2), flashlight depth at most 0.4 ms;
`r_shadowmap_validate_casters` clean; shadow screenshots identical within repeat noise.

### Step 5. Per-draw fast path for what still goes through the engine (about -2 ms)

After Steps 1-3 re-profile, because they bypass much of this code. Then rewrite what remains hot for world
brushes, entities and translucents (about 2,500 draws):

- Name the 2.8 ms of unnamed lambdas with Tracy zones first; `DrawBuffers` is about 2,100 lines and has not been
  read line by line for this plan.
- Repeat-draw fast path. The engine re-runs `SetDefaultState`, `BeginPass` and the shader's `DrawElements` for
  every strip (finding 5). When the material context, its var-change id and the backend's state epoch match the
  previous draw, the shader DLL skips staging and the backend re-emits the previous draw's bindings with the new
  index range and object constants.
- String work per draw (`V_stricmp` in `SelectMapCubemaps`, semantic `strcmp` in layout matching, shader name
  resolve in `ResolveActiveNamedShader`): intern at creation, compare ids.
- `memcmp` of whole constant blocks: version stamp written when the block is staged.
- Locks per draw (`AllocateUploadLocked`, highres mutex): thread-owned upload chunks taken under the lock once per
  64 KiB.

Acceptance: self time in our two DLLs on the main thread at most 6 ms (from 16.7) with Steps 1-4 in.

### Step 6. Baked model light lists (format change, about -0.8 ms here, more in light-dense maps)

Replaces `ModelJob`, the BSP ray tests, `ModelLightCellsDX12` and the seven staged model rows.

- `.hprobe` v4 adds, per probe, up to four light ids and R8 visibilities (8 bytes on top of 33). Lights beyond the
  four are folded into the probe's SH at bake time; only style-0 lights are folded.
- The model shader reads the list of the pixel's nearest probe and loops it. A listed light that is resident uses
  its shadow map capped by the baked visibility, as world surfaces do. Lights not in the list come only from the
  fold, so nothing is counted twice.
- Editor and other unbaked lights keep a small per-view list.
- A converter upgrades existing `.light` files using the same structural BSP test the runtime uses today, so
  nothing needs rebaking on the 1050. Real bakes later trace full geometry.

Risk: per-pixel lists can show a seam where neighbouring probes list different lights. The baker ranks with
hysteresis toward neighbours' lists; compare against the current look on c1m1 and c1m3 before deleting the old path.

Files: `public/hprobe_bsp.h`, `utils/vrad_restir`, converter script, `highres_lightmaps_dx12.cpp`,
`native_src/pbr_probe.hlsli`, `pbr_lighting.hlsli`, `pbr_model_ps51.fxc`, `lighting_dx12.cpp` (deletions).

### Not planned

- Tile and z-bin bitmask light lists: `BuildTiles` costs 0.04 ms. The current lists cull poorly (12.8 of 13 lights
  per tile here, 56 of 64 in c1m1), which is a GPU cost for unbaked receivers only. Revisit if GPU profiles ask.
- Disabling the depth prepass.

## 5. Targets

| Main thread CPU at the test view, `mat_queue_mode 0` | i5-9400F | Ryzen 7 7700 (estimated) |
|---|---:|---:|
| Today | 30.3 ms | about 15.6 ms |
| After Steps 1-2 | at most 18 ms | about 9 ms |
| After Steps 1-6 | at most 13 ms | about 6.5 ms |

About 10.7 ms of today's 32.3 is Valve's closed code; Step 2 removes the part of it spent on static props
(2.4 ms), the rest is the floor.

**Target set by the user on 2026-11-27: CPU under 8.33 ms per frame (120 fps) on the Ryzen 7 7700.** With the 2.07x
per-core ratio measured at this view (32.3 ms here against the 15.6 ms frame there; it is not known which queue mode
that frame was taken in), 8.33 ms there is about 17 ms on the i5-9400F for whichever thread limits the frame.

ETW at the test view after the changes of section 7 (ms of CPU per frame, i5-9400F; two profiles of one build differ
by about 0.4 ms). "Needed" is 8.33 ms x 2.07 = about 17.2 ms for every thread.

| Configuration | Main, `mat_queue_mode 0` | Render, `-1` | Submission, `-1` | Main, `-1` |
|---|---:|---:|---:|---:|
| Replays off | 28.91 | 20.84 | 13.26 | 10.32 |
| Prepass + colour replay, engine draw order | 26.03 | 18.00 | 13.22 | 9.33 |
| Prepass + colour replay, grouped (the default order) | 25.58 | 17.63 | 11.26 | 9.07 |
| Replays (engine order) + `r_pbr_light_passes 0` | 22.93 | 14.91 | 4.52 | 9.11 |
| Replays, grouped, two-pass within 1024 units (`r_pbr_light_passes_distance`, now the default) | 24.01 | 16.47 | 9.42 | 9.18 |

- Multicore Rendering on: with the last row the render thread is under the target (16.47 against 17.2) with two-pass
  lighting kept where it pays.
- Multicore Rendering off: 22.9 ms at best, 5.7 ms short. Not reachable with the work done so far.
- Retail L4D2 at this view costs 8.1-8.5 ms of CPU on one thread on the same PC (section 7): a third of the port's.
- `test_3_2.dem` is already inside the target with Multicore on (busiest thread 8.7-10.3 ms over the three heavy
  clips with replays on) and borderline with it off (16.5-19.2 ms).
- The 2.07 ratio rests on one frame time reported from the 7700 whose queue mode is not known.

## 6. Measurement

All runs go through `C:/l4d2_work/tools/gpurun.py` with `L4D2_JOB_ROOT` set.

- `C:/l4d2_scratch/LightPlan/zc_profile.py <label>`: installs the test map, goes to the view, records a 12 s ETW
  profile for `mat_queue_mode 0` and `-1`.
- `zc_rank.py <capture>` then `zc_report.py <capture> <mode> [--under REGEX]`: ms per Present per function, plus
  the lighting buckets used in this document.
- `zc_ab.py <label>`: main-thread CPU, draws and uploads per frame for each feature toggle.
- Regression guards: the c1m1 roof view and the three heavy clips of `test_3_2.dem` from the 2026-11-24 work,
  both queue modes, plus paired screenshots at a fixed camera.

Quick check worth doing on the 4070 SUPER now: `r_pbr_light_passes 0` at this view removes 1,280 draws and about
1.2 ms of main-thread CPU on the dev PC. The two-pass split was tuned for GPU cost on the GTX 1050.

## 7. Progress (2026-11-27, branch `perf/CpuHotPath`)

Same view and settings as section 1, i5-9400F, ms of CPU per frame. Two runs of one build differ by about 0.4 ms.

| Build | Main thread, `mat_queue_mode 0` | Submission thread | Render thread, `mat_queue_mode -1` | Lighting buckets |
|---|---:|---:|---:|---:|
| Before (`992b6e92`) | 32.3 | 13.5 | 23.4 | 8.7 |
| Lock-free map flags, prop draw memo, cubemap memo, per-frame model check | 29.8 / 30.2 | 13.4 | 21.2 / 21.8 | 6.6 |
| Plus one-row bone upload, negative prop memos, view-table reuse | 29.3 | 12.8 | 20.9 | 6.0 |

What changed:

- `CHighresLightmapsDX12::EnhancedMap()` / `Rejected()` took a `std::recursive_mutex` two to three times per draw
  (0.6 ms of pure lock time). They now read flags published on unlock.
- `PrepareStaticPropDraw` missed its 512-entry lookup cache on most of 2,199 props and fell into three `std::map`
  lookups under the lighting mutex plus a diagnostic map insert. A recording-thread memo (8,192 entries, keyed by
  mesh range and exact pose) now answers mapped draws, moved props and non-prop meshes. Per-draw detail rows for
  `r_shadowmap_stats` are recorded only with `r_shadowmap_prop_details 1`; the totals are unchanged.
- `SelectMapCubemaps` kept one result; every prop draw rescanned all map cubemaps with a string compare. It now
  memoizes per (cubemap, position).
- A rigid draw uploaded the whole 2,544-byte bone block twice (recorder, then upload page). It uploads one row.
- The lighting view table (1,036 descriptors) was rebuilt for the volumetric draw and again for the next receiver.
- The client revalidated each prop's model against the model cache per prop and pass; now once per model per frame.

Checked with `zc_check.py` (memo on/off screenshot pairs differ by less than two repeats of the same setting,
skinned infected next to rigid props, both queue modes) and a c1m1 load.

Step 1 leftovers, all small: the remaining 0.4 ms in `PrepareViewTables` is the 1,036-descriptor copy once per
recording fence (a tier-3 partial copy would leave stale descriptors in unused slots, so it was not done);
`CaptureModelRows` 0.3 ms; `PrepareDraw` / `PrepareProbeDraw` still take the highres mutex once per draw.

### Replay of static-prop draws (experimental, off by default)

`r_dx12_prop_prepass_replay 1` (depth prepass) and `r_dx12_prop_color_replay 1` (colour pass of the main view) are
Step 2 for static props drawn by the PBR model shader. The first time a prop is needed at a LOD in a pass the client
brackets its ordinary engine draw (`PrepassPropCapture`); `DrawBuffers` stores what the engine and the shader left
in the shader API for each draw (mesh streams, snapshot, shader indices, textures, the two material blocks, model
matrix). In later frames the client sends ready slots to `PrepassPropReplay`; the backend restores that state and
calls `DrawBuffers`, so pipelines, coverage twins and bindings are resolved by the same code as an engine draw.

- Client: `ShadowMapsDX12_PropPrepassRoute` (`shadowmaps_dx12.cpp`) and `DrawOpaqueRenderables_DrawStaticProps`
  (`viewrender.cpp`). Backend: `prop_prepass_dx12.cpp`. A slot is `( ( ordinal * 8 + LOD ) << 1 ) | pass`.
- LOD is the reference engine's formula (`GetLODForMetric( LODMetric( ComputePixelWidthOfSphere( origin, 0.5 ) ) )`,
  root LOD clamp, `r_lod` / `r_staticprop_lod`).
- Live inputs refreshed at replay: tree sway (time and wind, vertex register 217); in the colour pass the eye
  position (pixel register 56) and the prop's model light rows (`CaptureModelRows` at its lighting origin).
- Captures restart when an `r_` / `mat_` cvar changes (one that changes in eight consecutive frames, such as
  `mat_hdr_tonemapscale`, is ignored), on a fog mode change, a receiver generation change, mesh destruction, level
  shutdown, and for a prop when a decal is placed near it (the client's `IVEfx` is wrapped to see decal positions).
  Every prop is also re-captured through the engine once per 256 frames.
- Not replayed, with the count at the zc1_m1 view (of about 1,050 slots) and in `test_3_2.dem` (of about 3,400):
  props the engine gives local lights (65 / 48), props lit by the engine's ambient cube instead of baked vertex
  lighting (23 / 75; that cube follows lightstyles and dynamic lights), non-PBR materials (9 / 15), material proxies
  (0 / 26), dynamic meshes (0 / 13), and props within `radius + 512` of a dynamic light (up to 55 per frame during
  gunfire). `-dx12stats` prints these counts; mode 2 prints where the client routed each pass's props.
- Nearly every static prop is replayed: per frame near the test view 212 of 216 in the depth pass and 188 of 215
  in the colour pass. The model draws left on the engine path are shadow-map passes, physics props and characters.
- With queued rendering the client reads the status words a frame late. A capture that stops being replayable
  stays drawable for replays already queued; before that fix a prop could lose its draw for one frame.
- Draw order (`r_dx12_prop_replay_grouped`, default 1): each pass of each material for all props, additive relight
  passes last, instead of prop by prop. Pipeline binds at the test view 2,962 -> 1,799 per frame.
- Verification (`2` instead of `1`): every prop is re-submitted through the engine once per 64 frames and the fresh
  capture is compared with the stored one (geometry, shader state, model matrix, vertex and pixel constants,
  lighting inputs). 0 differences on a 1,700-unit camera path on zc1_m1 and over the three clips of
  `test_3_2.dem` in both queue modes, 0 missed replays. Scene screenshots replay on / off differ by no more than
  two engine-path frames differ from each other, at the view and at six points on the path.
- `test_3_2.dem`, busiest thread, replays off -> prepass + colour (single runs, frame count exact to 2%):
  `mat_queue_mode 0` 19.43 -> 19.20, 16.86 -> 16.51, 17.36 -> 16.70 ms; `-1` 11.04 -> 10.28, 10.46 -> 10.21,
  9.20 -> 8.67 ms. 240-540 of about 2,000 draws per frame are replayed there.
- Limits: a decal the engine places without going through the client's `IVEfx` appears on a replayed prop only at
  its next re-capture (up to 256 frames). A receiver generation change drops all captures at once; props replayed
  in that frame are not drawn in it. Water views and split-screen are not tested.

### Lighting origin of static props with baked lighting (fix, on by default)

The verify mode showed that the engine sets no lighting origin for static props with baked vertex lighting: their
model light rows and cubemap selection used the origin of whichever lit model was drawn before them (measured
1,900-2,300 units from the prop on zc1_m1). The client now registers each prop's origin (authored, or the model's
`illumposition` at the prop's pose) and `DrawMaterialMesh` applies it for colour-mesh draws
(`CLightingDX12::StaticPropLightingOrigin`). `r_dx12_prop_lighting_origin 0` restores the old behaviour. The change
is visible: at three of six points on the camera path props are lit differently (a truss walkway is clearly
darker). Which look is intended has not been judged.

The lookup is keyed on mesh and prop position. The existing receiver lookup (`propInstances`) compares all twelve
matrix floats and misses some rotated props (with that key, 669 of the 3,432 verify differences remained); those
props take the receiver fallback path. That predates this branch and is not changed here.

### What the profiles say about the remaining cost

- The cost left is per draw, not per prop: about 2 us in `DrawBuffers` on the render thread (8.7 ms for 4,300
  draws; a replayed draw costs the same there as an engine draw) and the NVIDIA driver on the submission thread.
- The driver's cost follows pipeline switches more than draws: `r_pbr_light_passes 0` removes about 1,280 draws and
  8.7 ms of submission-thread time (6.8 us each), the remaining draws cost 1.3 us each. Its time for an identical
  command stream also varies between 7.4 and 11.5 ms with the queue mode and the producer's pace; the cause is not
  known.
- Next candidates, in order of expected return: group the two lighting passes of the world and of non-replayed
  models the same way (the engine order still alternates them); a replay that records the output of `DrawBuffers`
  (pipeline, root bindings, upload addresses) and skips the function; replay of static props in the shadow-map
  passes.

### Measurement notes

- `zc_replay.py` and `zc_demo.py` read per-thread CPU from the OS thread times. Those figures differed from ETW by
  up to 2 ms (render thread with grouped replay: 15.5 against 17.6 ms), so they are used for A/B within one run
  only. Thread costs quoted in this document are from ETW (`zc_profile.py`, `zc_profile_replay.py`).
- The GTX 1050 (2 GB) is at its OS video-memory budget at this view even at 640x480 on the Ultra settings (about
  1,598 of 1,599 MiB) and 330 MiB over it at 1080p, where `r_shadowmap_resolution` is also clamped. GPU times there
  move with that pressure: the same settings gave 6.2 or 11.8 ms for the opaque world pass in different runs
  (once after toggling `r_shadowmap_viewmodel_self`, not reproduced), and an earlier 13.7 against 5.8 ms that was
  first put down to a reboot.
- Whole-frame screenshot comparison cannot judge prop changes (the viewmodel sways); the scripts' comparisons use
  the scene region, with a second engine-path frame as the baseline.

### Two-pass lighting, geometry and the GPU (2026-11-28)

`zc_gpu.py <label> <w> <h> <zc|demoTICK> [stages]` measures GPU time per pass, triangles per pass kind and video
memory for one setting change at a time. GTX 1050, GPU ms, two-pass everywhere / two-pass within 1024 units /
single pass:

| Scene | Ultra settings, 1080p | Low tier (1600x900 internal) | Triangles per pass |
|---|---|---|---|
| zc1_m1 test view | 88.4 / 79.9 / 90.2 | 39.0 / 37.4 / 34.0 | about 1,000,000 |
| `test_3_2.dem` tick 15000 (c5m3) | 54.2 / 53.6 / 60.9 | 22.9 / 21.2 / 20.5 | about 500,000 |
| `test_3_2.dem` tick 21500 (c5m3) | 61.1-66.9 / 65.9 / 73.6 | 22.4 / 21.6 / 24.1 | about 330,000 |

- The split is a pixel-cost saving bought with one more draw of the geometry. On retail content with the full
  lighting it wins by 10-20 ms; at the low tier it is about neutral; at the zc1_m1 view, with two to three times the
  geometry, it loses. At 640x480 the pixel saving nearly disappears (28.2 against 24.4 ms on Ultra), which is where
  the earlier "single pass is faster" figure came from.
- `r_pbr_light_passes_distance` (default 1024) keeps the split for rigid models near the eye only. It was never
  slower than the split everywhere in these eight cases and keeps the retail win over the single pass.
- zc1_m1 view, 640x480, Ultra: the frame draws about 3.5 M triangles (prepass 947 k, colour 1,093 k, relight 978 k
  before the distance rule and 192 k after, shadows 319 k, motion and contact 154 k). About 18 ms of its GPU time does
  not depend on resolution.
- Static props are 82% of the main view's triangles there (prepass 947 k, 173 k with `r_drawstaticprops 0`), and
  they have no levels of detail: `r_dx12_prop_lod_report` lists 519 props of 126 models, 764 k triangles, of which
  494 props and 754 k triangles use models with a single level. `r_lod 7` changes nothing. The retail `.vtx` files
  confirm it for the stock models (`scaffolding_320`, `urban_tree_giant01`, `urban_bush02`, ... have `numLODs` 1).
- Grouped prop replay lowers GPU time as well as driver time: 2.8 ms at 640x480 and 4.8 ms at 1080p, in the opaque
  model pass.
- Largest single settings at the view on Ultra at 1080p (88 ms): full instead of lean lighting 23 ms, shadow maps
  19.5 ms, SSR and volumetrics 12 ms, shadow filtering 4.6 ms, four instead of one realtime light 3.4 ms.

### Generated levels of detail for props (2026-11-28, experimental, off by default)

`r_dx12_prop_autolod <pixels>` (0 = off) gives replayed static props levels of detail the models do not ship.
It needs both replays on (`r_dx12_prop_prepass_replay 1; r_dx12_prop_color_replay 1`).

- A level is a shorter index list over the prop's own vertices (`prop_lod_dx12.cpp`, meshoptimizer 0.22 in
  `src/thirdparty/meshoptimizer`), so baked vertex lighting and the receiver's triangle records stay valid. Three
  levels per mesh, at 0.5%, 1.5% and 4% of the mesh's extent; the simplifier reports each level's real error and
  replay draws the coarsest one whose error stays under the cvar's pixel count at the prop.
- Generation starts when a prop is first captured, not at map load (the renderer only learns which meshes are props
  when they are drawn), runs on a worker thread and is cached under `%LOCALAPPDATA%\SourceDX12\proplod` by the hash
  of the geometry. The prop is drawn in full until its levels arrive. zc1_m1 generates about 150 meshes; 482
  cached meshes take 3.9 MB.
- The client decides both passes of a prop together and asks for a level only when the prepass and the colour pass
  are both replayed that frame: the colour pass tests depth-equal against the prepass.
- Alpha-tested materials (foliage cards) are left alone unless `r_dx12_prop_autolod_alphatest 1`.
- Shadow-map passes and the engine's own draws still use the full mesh.
- The generation thread must end at device shutdown (`ShutdownDeviceResources`): the CRT pins the module while a
  thread of it runs, the engine's unload then does nothing, and the statics die at process exit after
  `dxcompiler.dll` is gone (abort in `IDxcUtils::Release`).

| zc1_m1 view, Ultra, GTX 1050 | Prepass triangles | Colour triangles | GPU ms at 1080p | GPU ms at 640x480 |
|---|---:|---:|---:|---:|
| Off | 1,042 k | 1,208 k | 78.4 / 78.1 | 25.3 / 25.3 |
| 1 px, solid props | 966 k | 1,131 k | 78.1 | 25.1 |
| 4 px, solid props | 803 k | 969 k | 78.0 | 24.9 |
| 1 px, foliage too | 897 k | 1,063 k | 78.3 | 24.8 |
| 4 px, foliage too | 626 k | 791 k | 77.5 | 24.7 |
| `r_drawstaticprops 0` | 178 k | 251 k | 60.1 | |

(Triangle columns are the 1080p run; at 640x480 the same settings reach 749 k / 895 k at 1 px and 501 k / 647 k at
4 px with foliage.)

- **Triangle count is not what the props cost.** Dropping 40% of the main view's triangles saves 0.9 ms of 78;
  removing the props saves 18 ms. The depth prepass stays at 3.5-3.7 ms throughout. The cost is in the pixels the
  props cover (opaque model pass 22 ms; without props the world pass grows by 8 ms to shade the same pixels).
  The "no levels of detail" finding above explains the triangle count, not the GPU time.
- CPU is unchanged: the draw count is the same.
- `test_3_2.dem`, both queue modes, 4 px with foliage and verify on: 218 draws per frame use a level
  (104 k -> 38 k triangles), 0 verify differences, 0 misses.
- Screenshots at 640x480, scene crop against full detail, pixels off by more than 12 of 255: 0.15% at 1 px (0.12%
  at 0.5 px, so mostly frame-to-frame change: viewmodel sway, fog), 1.1% at 4 px, 3.0% at 4 px with foliage, where
  the difference follows the tree crowns and the truss.

### Why the zc1_m1 view is heavy (2026-11-28)

Measured on the GTX 1050 (2 GB) + i5-9400F at 1920x1080. `zc_gpu.py` gained stages for each test below;
`zc_probe.py <label> <w> <h> <ultra|low> [console commands...]` starts the game in one tier from the command line
(nothing is created under other settings first), runs commands and prints GPU time per pass and video memory.

What it is not:

- **Overdraw.** With `-dx12shadowstats`, the lit draws of the main view run 2.54 M pixel-shader invocations on
  2.07 M pixels (7.2 M with `r_depth_prepass 0`). The statistics queries themselves add about 38 ms of GPU time:
  read counts from such a run, not times.
- **Triangles** (generated levels of detail, above), **light lists** (22 lights are relevant, 12-21 per screen tile,
  16.7 on average; emptying every tile's list changes the world pass by nothing), normal-map shadows, decals and
  overlays, fog, GTAO, detail props (each under 0.7 ms).

What it is:

1. **Video memory, on this card.** zc1_m1 holds 617 MiB of textures and 325 MiB of high-resolution lightmaps. The
   low tier at 1080p uses 1,580 of a 1,590 MiB budget. Over the budget Windows moves the lightmap pages to system
   memory and the opaque world pass doubles:

   | Low tier, 1080p, same view and settings | Video memory | World pass | GPU frame |
   |---|---:|---:|---:|
   | Started in the low tier | 1,578 MiB | 7.6 ms | 30.7 ms |
   | After `r_ssr 1; r_volumetric 1` for 6 s and off again (before the fix) | 1,721 MiB | 13.9 ms | 36.6 ms |
   | The same with the fix below | 1,585 MiB | 7.5 ms | 30.6 ms |

   The SSR scratch targets (88 MiB) and the G-buffer's SSR payload (50 MiB) stayed allocated after reflections were
   turned off. `zc_gpu.py` applies every stage on top of Ultra, so **every earlier "low tier" figure at 1080p in
   this document (37-39 ms) carries about 7 ms of this**, as does the "world pass flips between two values" note.
   Fix: `ReleaseIdleSSRResources` gives both back after 120 frames without a reflection pass.
   Ultra itself needs 2,150 MiB on this card (81 ms).
   Raising the lightmap pages' residency priority was tried and is not kept: 6 ms faster 130 MiB over the budget,
   60 ms slower 540 MiB over it (140 ms: the material textures and vertex buffers leave instead; with the vertex
   buffers raised too, 154-170 ms).
2. **Terrain drawn one displacement at a time.** 47% of the screen is displacement surface. The engine hands
   `IMesh::Draw( CPrimList *, n )` one list per visible displacement of a material; `CMeshDX12` ran the whole material
   (every pass) for each: 274 displacements, 870 draws and 583 pipeline switches per frame for 19 k triangles.
   The DX9 backend binds once per pass and issues n draw calls. Fix (`r_dx12_merge_prim_lists`, default 1): lists
   that touch in the index buffer become one range, an opaque material's lists in index order first, and the ranges
   are drawn pass by pass. 274 -> 98 draws per pass at 16:9 (the 98 are about as many material and lightmap-page
   groups: drawing pass by pass removed only 19 more pipeline switches), 140 -> 10 at 4:3; 530 fewer draws and 370
   fewer pipeline switches per frame at 1080p. GPU 77.2 -> 75.4 ms on Ultra and 36.1 -> 34.6 ms in the low tier as
   `zc_gpu.py` sets it (1080p), 25.1 -> 24.4 ms at 640x480. Screenshots differ by frame-to-frame noise only.
3. **Static props are the rest.** Low tier, started clean, prop replays on:

   | | GPU frame | World | Models | Prepass | Draws |
   |---|---:|---:|---:|---:|---:|
   | Replays off | 30.3 | 7.7 | 9.4 | 5.1 | 3,506 |
   | Replays on (grouped) | 28.8 | 7.6 | 8.5 | 4.9 | 3,506 |
   | + `r_dx12_prop_autolod 4`, foliage included | 27.2 | 7.7 | 7.4 | 4.3 | 3,506 |
   | `r_pbr_leaf_lighting 0` | 29.7 | 7.7 | 10.4 | 3.8 | 3,557 |
   | `r_pbr_light_passes 0` | 28.6 | 7.5 | 8.7 | 4.6 | 3,027 |
   | `r_drawstaticprops 0` | 17.1 | 9.4 | 0.9 | 0.7 | 1,739 |

   - The 519 props cost 11.7 of 28.8 ms and 1,767 of 3,506 draws; without them the frame is at 17.1 ms on this card.
   - Generated levels of detail are worth 1.6 ms here, against 0.9 ms on Ultra: leaf lighting (low tier) lights
     foliage in the vertex shader, so vertices cost more.
   - The depth prepass runs that same vertex shader, lighting included, and throws the result away: 1.1 ms
     (prepass 4.9 -> 3.8 ms without leaf lighting). A prepass variant without it needs `precise` positions in
     `studio_model_vertex.hlsli` and a shader pack rebuild; not done.
4. **A draw whose state differs from the one before it costs the GPU 2-3 us, whatever it draws.** Replaying the
   prop depth list (647 draws, 755 k triangles) again within the prepass, at 640x480: each draw repeated back to
   back +0.9 to +1.4 ms, the whole list a second time +2.1 to +2.4 ms; triangles cost 0.86 ns each
   (levels of detail: -465 k triangles, -0.4 ms). Uploading the vertex constants again for the repeated draw adds
   nothing, so it is not the constant upload or its descriptor table; pipeline switches cost about 2.4 us each
   (grouped replay). At 3,500-5,000 draws that rate gives 7-10 ms per frame on this card at any resolution
   (extrapolated, not measured as a whole).

CPU per frame with the displacement merge (ETW, 640x480, where 140 displacements per pass are in view instead of
the 274 of a 16:9 window; prop replays on):

| | Main, mode 0 | Render, -1 | Submission, -1 | Main, -1 |
|---|---:|---:|---:|---:|
| `r_dx12_merge_prim_lists 0` | 24.46 | 16.86 | 9.19 | 9.40 |
| `r_dx12_merge_prim_lists 1` | 23.45 | 16.00 | 8.05 | 9.39 |

### Prop replay: continued draws, instanced prepass, screen-size cull (2026-11-28)

Three additions, each with its own cvar; the first two only act while the replays are on.

- **Continued draws** (`r_dx12_prop_replay_fast`, default 1; 2 verifies). Grouped replay draws one pass of one
  material for many props back to back. `DrawBuffers` leaves what it resolved for a replayed draw in `m_ReplayRun`
  (shader records, pipeline, sampled texture set, per-view tables); `ReplayRunDraw` issues the next prop of the same
  pass, material and shader indices from it and repeats only the per-prop steps: transforms, native constant
  blocks, map cubemap weights, prop receiver constants, bindings, geometry. It gives up, and the draw goes through
  `DrawBuffers`, when the fence, descriptor heap generation, pipeline or texture epochs changed, when a sampled
  texture differs, or when the prop's map cubemaps are not the bound ones. `DrawBuffers` lost its tail to `EmitDraw`
  and its native-block assignment to `AssignNativeBlocks`, shared with the continuation.
  - A full replayed draw costs 2.1 us in `DrawBuffers`, a continued one 1.3 to 1.45 us in `ReplayRunDraw`.
  - Value 2 prepares each continued draw both ways and compares the binding input by group and the pipeline: 0
    differences over the zc1_m1 view and `test_3_2.dem` (both queue modes). The one case it found on the way: view-table
    preparation can move on to the next descriptor heap, which leaves the run's other tables in the old one; the
    continuation now ends there.
  - Captured draws carry whatever sat in texture slots their material does not sample, so replay rebinds all sixteen
    and the continuation compares the sampled ones.
- **Instanced depth prepass** (`r_dx12_prop_replay_instanced`, default 1). Props that share mesh, index range, level
  of detail, material and vertex constants are one draw: `pbr_model_vs51` gained a last dynamic combo `INSTANCED`
  (index weight 128, `dx12native::kPbrModelVsInstanced`, set by the backend alone) that reads `cModel[0]` per
  instance from the root SRV the shadow caster batches already use. The position is `precise` and the instanced
  variant evaluates the very expression of the ordinary one, so the colour pass's depth-EQUAL tests hold: in two
  runs the scene crop with and without differed no more than two frames of one setting do (0 and 106 of 99,000
  pixels off by more than 12 of 255, against 114 and 103 between two settings that draw the same). Without the
  rebuilt shader pack the variant does not resolve and the props draw one by one. The instanced draws are issued
  before the single ones, so the two variants of a material do not alternate (pipeline binds 1,203 -> 1,222).
- **Leaf lighting in the prepass.** The `LEAFPROBE` variant (low tier) computed probe and local lighting per vertex
  in the depth prepass too. The backend flags prepass draws in `cClipMask.y` of the vertex engine block and the
  shader branches over the lighting. Applies to engine-path draws as well; needs the rebuilt shader pack.
- **Screen-size cull** (`r_dx12_prop_cull_pixels`, default 0 = off, client). A static prop whose bounding sphere is
  fewer pixels across than the value is skipped in the scene passes of a view; it still casts its shadow and pops in.

zc1_m1 view, 640x480 Ultra, replays on, ETW on the i5-9400F (ms per frame):

| | Main, mode 0 | Render, -1 | Submission, -1 | Under replay, -1 | Draws | GPU |
|---|---:|---:|---:|---:|---:|---:|
| `r_dx12_prop_replay_fast 0; r_dx12_prop_replay_instanced 0` | 23.19 | 15.92 | 7.80 | 3.87 | 3,709 | 23.4 |
| Defaults | 22.27 | 15.01 | 7.80 | 2.95 | 3,297 | 22.5 |

Of 1,266 replayed draws per frame (both passes), 77 instanced draws cover 489 props (prepass draws 1,117 -> 705)
and about 400 of the rest are continued.

Low preset at 1080p, started clean (GPU ms):

| | Frame | Models | Prepass | Draws |
|---|---:|---:|---:|---:|
| Replays off, before | 30.3 | 9.4 | 5.1 | 3,506 |
| Replays off, now (leaf lighting skipped in the prepass) | 28.5 | 9.7 | 3.65 | 3,506 |
| Replays on, `fast 0; instanced 0` | 27.7 | 8.7 | 3.6 | 3,506 |
| Replays on, defaults | 27.0 | 8.7 | 3.0 | 3,114 |
| + `r_dx12_prop_cull_pixels 32` | 27.2 | 8.8 | 3.05 | 3,102 |
| + `r_dx12_prop_cull_pixels 64` | 26.75 | 8.55 | 2.8 | 2,995 |
| + `r_dx12_prop_cull_pixels 128` | 24.7 | 7.5 | 2.3 | 2,634 |

- At this view the cull removes 12 draws at 32 px, 119 at 64 px and 480 at 128 px: most of the props that cost are
  larger than that.
- Seen while reading `DrawBuffers`, not changed: on a pipeline-memo hit `raster` is left zeroed, so the native pixel
  engine block gets `cRasterFogColor.w` 0 where the memo-miss draw of the same state computes `raster.fog`. It only
  differs under raster (non-pixel) fog.

### Retail baseline (2026-11-28)

`zc_retail.py <label> <retail|port> <w> <h>` runs the Steam install or the port to the same camera position and
measures PresentMon frame times and per-thread CPU. Retail runs at the install's own video settings (1080p
borderless, 4x MSAA, 16x anisotropic) with vsync off; its cfg folder, addon list and addons are restored afterwards.
Retail needs the game UI dismissed (`gameui_hide`: the `-insecure` warning pauses a single-player session), a LAN
server (`sv_lan 1`) and the map's intro left to finish before `director_stop`.

| zc1_m1 test view, GTX 1050 + i5-9400F | 1920x1080 | 640x480 | Busiest thread, CPU per frame |
|---|---:|---:|---:|
| Retail, `mat_queue_mode -1` | 101 fps | 152 fps | 4.5 ms |
| Retail, `mat_queue_mode 0` | 102 fps | 119 fps | 8.1-8.5 ms |
| Port, this PC's saved settings, `-1` | 21 fps | 53 fps | 17.6-20.8 ms |
| Port, saved settings, prop replays on, `-1` | 21 fps | 47 fps | 14.4-18.8 ms |
| Port, saved settings, prop replays on, `0` | 21 fps | 43 fps | 22.1-24.7 ms |

- The port rows are this PC's `config.cfg`: the low tier's lighting settings but `r_upscaler 5` (SMAA T2x, native
  1920x1080), not the low preset's 1600x900 (`r_upscaler 6`, scale 0.8334). The low preset itself, started clean,
  measures 30.3 ms of GPU time at this view (28.8 ms with prop replays; its frame rate was not measured); see
  "Why the zc1_m1 view is heavy".
- Retail is GPU-limited at 9.9 ms at 1080p and CPU-limited at 8.4 ms at 640x480 with one thread. The port is
  GPU-limited on this card at both sizes (about 47 ms and 19-21 ms).
- Per frame the port spends about three times retail's CPU on one thread. The port draws the scene's geometry in
  several passes where retail draws it once (depth prepass, colour, second lighting pass, shadow maps: 4,100-4,760
  draws); retail's draw count was not measured, so "same cost per draw, three times the draws" is an inference.
  If it holds, fewer draws is the lever: instancing props of one mesh and material, first in the depth prepass,
  where only the model matrix differs between instances (the shadow passes already instance their casters).

## 8. Findings that change Steps 2-5

Line-level sampling (`zc_lines.py <capture> <mode>`) shows no hot line left in our DLLs: `DrawBuffers` has 2.0 ms
of self time spread over the whole function, nothing above 0.1 ms. The cost is per new prop, not per draw: the
second lighting pass of the same prop costs about 0.8 us, a new prop about 3.4 us (engine 0.6, shader DLL and state
setters 0.7, `DrawBuffers` 1.9), and a prepass draw 4.2 us because it repeats the whole engine path. A new prop means
five constant uploads (880-byte vertex engine block, bones, pixel material block, pixel engine block, prop
receiver constants) and two 8-descriptor tables. Micro-optimizing `DrawBuffers` further is worth well under 1 ms;
the remaining gains need the engine path skipped (Steps 2 and 3).

Constraints found for retained static-prop draws (Step 2), in the order they bite:

- The model shader's dynamic combos depend on per-frame data: `LOCAL_LIGHTS` is the engine light count after
  `CaptureModelRows` blacks out lights that duplicate the view's runtime light table, fog mode selects
  `PIXELFOGTYPE` / `DOWATERFOG`. A retained draw is valid only for props with no engine lights (decided on the
  client with `CL_GetActiveDLights`, conservatively) and is keyed by fog mode.
- `pbr_model_vs51` does not mark its position `precise`, so two dynamic variants are not guaranteed to produce the
  same depth. A prepass replay must use the variant the colour pass uses, or the position must become `precise`
  (shader pack rebuild).
- Live values inside otherwise static blocks: eye position (pixel material block, register 56), tree sway time
  and wind (vertex register 13), model light rows (resolved on the submission thread per lighting origin), fog
  colour per snapshot fog mode, tone-map scale, jittered viewport scale, lightstyle values in the prop receiver
  constants. `DrawPBR` has to tag the live registers; the backend finds their offsets through the block's legacy map.
- Everything else `DrawBuffers` reads is pass state (targets, G-buffer and SSR attachment, prepass and read-only
  depth flags, stencil, cull, overrides, pipeline epochs). Capture one key per pass kind and compare it per batch.
- In queued mode the client cannot ask the backend whether a packet is valid. The backend publishes a per-slot
  status word and its current pass key; the client reads them and falls back to the engine path on mismatch.
- LOD must match the engine exactly or the prepass and colour geometry differ. Check the meshes of each captured
  draw against the LOD the client computed and disable the prop on mismatch.
- The cheapest correct replay is "restore the captured API state, then call `DrawBuffers`" (what
  `FlushShadowCasterBatch` already does); memoizing the resolved pipeline and bindings per packet comes after.
- Verify at capture: when a prop goes through the engine again, build the replay's blocks for the same frame and
  compare bytes with what the engine path produced.

Other observations:

- On the GTX 1050 this view is GPU-limited even at 640x480 (37.8 ms GPU). `r_pbr_light_passes 0` lowers both CPU
  (1,280 fewer draws) and GPU (28.5 ms) here, and `r_depth_prepass 0` raises GPU to 49 ms.
- The submission thread spends 11 of 13 ms inside the NVIDIA driver, about 2.4 us per draw. One loop in the
  driver accounts for 2.6 ms; the 1,036-descriptor lighting table bound with every root-signature switch is the
  likely cause and is worth a test with a smaller local-atlas array.
