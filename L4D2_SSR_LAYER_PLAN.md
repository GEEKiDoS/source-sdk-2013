# SSR parity for translucent PBR surfaces and viewmodels: implementation plan

Status: plan, not implemented. Decisions are made (section 6); stages are in section 7. Grounded in branch
`l4d2-d3d12` at `51246dd8` (2026-11-30; the filtered forward-SSR lookup in `pbr_forward_screenspace.hlsli` is
committed there and stays as the fallback march) and the public SDK headers (`public/engine/ivmodelinfo.h`,
`public/ivrenderview.h`, `public/model_types.h`, `public/materialsystem/imaterial.h`). No Valve engine source was
consulted, and none may be. Paths are relative to `src/`. Line numbers are from `51246dd8`; re-locate them before
editing. `[VERIFY]` marks what the source could not confirm; `[INFERENCE]` marks estimates that were not measured.

Short names used below:

| Name | File |
|---|---|
| `ssr.cpp` | `materialsystem/shaderapidx12/screenspace_ssr_dx12.cpp` |
| `ss.cpp` | `materialsystem/shaderapidx12/screenspace_dx12.cpp` |
| `api.cpp` / `api.h` | `materialsystem/shaderapidx12/shaderapi_dx12.cpp` / `.h` |
| `gbuffer.cpp` | `materialsystem/shaderapidx12/gbuffer_dx12.cpp` |
| `compute.cpp` | `materialsystem/shaderapidx12/compute_dx12.cpp` |
| `pipeline.cpp` / `pipeline.h` | `materialsystem/shaderapidx12/pipeline_dx12.cpp` / `.h` |
| `native_src/` | `materialsystem/stdshaders_dx12/native_src/` |
| `README` | `materialsystem/stdshaders_dx12/README.md` |
| `client ss.cpp` | `game/client/screenspace_dx12.cpp` |
| `viewrender.cpp` | `game/client/viewrender.cpp` |
| `PLAN` | `L4D2_CPU_HOTPATH_PLAN.md` (repo root) |

---

## 0. Recommendation

**Front-layer SSR.** Capture the normal, roughness and depth of the frontmost reflective translucent surface and of
the opaque viewmodel into one extra "front layer" payload *before* `DispatchSSR`. Run the same trace, resolve and
temporal shaders a second time over those pixels (a `LAYER` static combo that only changes where the receiver is
loaded from). Keep the result as a reflection texture with its own history. The translucent and viewmodel pixel
shaders read that texture at their own pixel when their view depth matches the layer, and apply their own `K`, `E`
and `S`. Every other fragment keeps today's forward march.

- Viewmodels cost **no extra CPU draws**: their payload rides the existing viewmodel depth prepass.
- Translucents cost **one extra draw of reflective glass only** (models and brushes with a translucent `$envmap`
  material, plus the translucent world surfaces). Particles, sprites and ropes are not submitted again; anything
  else the engine submits in that pass (for example decals on world glass) is dropped by the backend before any
  GPU work.
- The opaque SSR path is not modified: its shaders compile to the same code at `LAYER=0`.

Tradeoff in one line: exact, same-frame, same-shader reflections for the frontmost layer, paid with about 91-99 MiB
at 1080p, a second (smaller) compute chain, and a glass-only CPU pass.

Main rejected alternative: **latent MRT capture** (write the payload as extra render targets during the normal
translucent colour pass, resolve after it, consume it next frame through reprojection). It needs zero extra draws,
but the reflection is one frame old. Every glass edge the camera uncovers and every moving pane then has no data
and shows the old forward march beside the new look; "last drawn" is not "frontmost"; and it cannot serve the
viewmodel. Section 2.3 lists the other rejected options.

---

## 1. The current opaque SSR pipeline

### 1.1 Frame order (client)

| Step | Where | What |
|---|---|---|
| Depth prepass | `viewrender.cpp:7489-7504` | `BeginDepthPrepass`; **viewmodels first** (`DrawViewModelDepthPrepass`, `:7491`, body `:1514-1565`, `DepthRange( 0, 0.1 )`); world; opaque renderables; `EndDepthPrepass` |
| Bracket begin | `viewrender.cpp:7519` | `ScreenSpaceDX12_BeginView` (`client ss.cpp:121-171`): eye, forward, viewport, SSR settings |
| G-buffer pass | `viewrender.cpp:7538-7574` | `INT_RENDERPARM_DX12_PBR_GBUFFER_PASS` BEGIN, `DrawWorld`, `DrawOpaqueRenderables`, END |
| Motion, sky, GTAO compute | `viewrender.cpp:7577, 7594, 7606` | |
| SSR | `viewrender.cpp:7611-7614` | `DrawBounce`, **`DispatchSSR`**, `EndView` |
| GTAO apply, debug | `viewrender.cpp:7622, 7626` | |
| Translucents | `viewrender.cpp:7640` | `DrawTranslucentRenderables` (forward SSR consumers) |
| Viewmodels | `viewrender.cpp:1574`, passes at `:1755-1776` | opaque colour (inside a `DX12_GBUFFER_PASS_VIEWMODEL` bracket only for RR/bounce), velocity, transparency |

### 1.2 Backend passes (`RunSSRPasses`, `ssr.cpp:167-413`)

| # | Pass | Size | Reads | Writes |
|---|---|---|---|---|
| 1 | capture (`ssr.cpp:271-291`) | viewport | scene colour, scene depth | `DX12_SSRScene` mip 0 (RGBA16F); `DX12_SSRDepth[cur]` (R32F positive view depth; sky and **viewmodel depth read as 1e30**, `native_src/ssr_depth_cs51.fxc:15`) |
| 2 | colour mips (`ssr.cpp:293-311`) | mip chain | scene copy | mean-colour mips |
| 3 | trace `ssr_trace_cs51` (`ssr.cpp:314-339`) | profile (half / half / full) x `r_ssr_resolution` | view depth, scene mips, G-buffer, AO term | `DX12_SSRTrace` (radiance, confidence), `DX12_SSRRay` (hit or direction, pdf) |
| 4 | resolve `ssr_resolve_cs51` (`ssr.cpp:341-364`) | viewport x `r_ssr_resolution` | trace, ray, G-buffer | `DX12_SSRResolve` (C), `DX12_SSRResolveAux` (O, mean hit distance) |
| 5 | composite `ssr_composite_cs51` (`ssr.cpp:365-391`) | viewport | resolve, G-buffer, history, previous view depth, motion | signed delta into scene-copy **mip 0**; next history C and (O, n) |
| 6 | blit (`ssr.cpp:393-398`) | viewport | delta | scene colour += delta |

RR (`raw`, `ssr.cpp:173`) replaces 4-5. The trace writes the signed correction plus hit distance directly
(`RAY_RECONSTRUCTION 1`), or a sparse trace is expanded by `ssr_rr_expand_cs51` **into scene-copy mip 0**
(`ssr.cpp:346, 358`). `m_SSR.rawDelta` (`ssr.cpp:404`) is read again at the upscaler dispatch for the hit-distance
guide (`materialsystem/shaderapidx12/upscaler_dx12.cpp:2678, 2718`), so the raw trace texture must survive the frame.

### 1.3 Per-pixel inputs

The receiver of a pixel is loaded in one place, `SSR_LoadReceiver` (`native_src/ssr_common.hlsli:266-292`):

| Input | Source | Trace | Resolve | Composite |
|---|---|---|---|---|
| device depth -> world `P`, view depth | scene D24 at the absolute pixel, `gSSRClipToWorld` | ray origin | plane test of the tracing neighbour (`ssr_resolve_cs51.fxc:57`), lobe | reprojection, reduced-resolution upsample |
| validity | stencil bit `0x80`, `response.a > 0`, `K != 0`, depth not clear, depth >= `DX12_VIEWMODEL_DEPTH_MAX` (`ssr_common.hlsli:274`) | yes | yes | yes |
| normal `N` | G-buffer target 1, R16G16 octahedral | VNDF sample | lobe weight; neighbour test (`:59`) | reduced-resolution upsample |
| roughness | G-buffer target 2 alpha | VNDF sample | lobe weight, disk radius (`:38`) | glossy/rough reprojection share (`ssr_composite_cs51.fxc:187`), clip width (`:220`), history cap (`:224`) |
| `K` response | target 4 rgb | validity only | validity only | `delta = C.rgb * K - C.a * E - O * S` (`:231`) |
| `E` environment | target 3 rgb | raw RR only | no | delta |
| `D` light distance | target 3 alpha (target 6 at `r_color_precision 1`) | raw RR only | soft `[hitDistance < D - margin]` (`ssr_resolve_cs51.fxc:84`) | no |
| `S` direct specular | target 5 rgb | raw RR only | no | delta |

Inputs that are not per receiver:

- **Hit side of the trace**: opaque view depth for the march (`ssr_trace_cs51.fxc:51, 135`); stencil, response and
  normal of the *hit* pixel for the backface test (`:172-174`); scene mips with the filtered-importance mip (`:183`);
  the frame's AO term at the hit (`:187`).
- **History**: previous C and (O, n), previous view depth (`ssr_composite_cs51.fxc:177`), motion vectors (`:171`),
  previous world-to-clip.
- **Constants**: `DX12SSRConstants`, 368 bytes (`ssr.cpp:40-58`, `ssr_common.hlsli:21-37`).

**Conclusion that drives the design:** trace, resolve and the temporal filter need only depth, `N`, roughness and a
validity flag per receiver. `K`, `E`, `S` enter only the final delta, and `D` only one occlusion term.

### 1.4 The forward path today

`PrepareForwardScreenSpaceBinding` (`ss.cpp:844-956`) binds t5 (scene copy from mip 1), t6 (opaque view depth) and
t7 (AO) to scene draws after the bracket that are blended or drawn through the viewmodel depth range
(`api.cpp:2925-2927`). `PBR_ForwardSSR` (`native_src/pbr_forward_screenspace.hlsli:63-136`) marches one mirror ray.
Callers: `pbr_model_ps51.fxc:558-564` (LIGHTPASS 0/1) and `pbr_world_ps51.fxc:436-442` (LIGHTPASS 0).

Why it cannot look like the opaque result:

- one mirror ray instead of a GGX lobe sample; roughness only selects a mip of a half-resolution copy (mip 0 holds
  the delta by then);
- no reuse of neighbouring rays, no history;
- no AO on the reflected hit, no occlusion of the direct specular.

What such a draw already has in its pixel shader, exactly: `P`, `N`, roughness, `K` (`environmentResponse`), `E`
(`environment`), `S` (`specularSum.radiance`) and `D` (`PBR_SpecularDistance`, `native_src/pbr_brdf.hlsli:80`).

---

## 2. Decision

### 2.1 Recommended design: front-layer SSR

```
depth prepass     viewmodel draws also write layer N / roughness                  (0 extra draws)
opaque pass       unchanged
[SSR layer pass]  reflective translucents -> private depth + layer N / roughness  (extra glass-only draws)
DispatchSSR       capture, mips, MAIN trace                                       (unchanged)
                  LAYER trace          -> own trace / ray
                  MAIN resolve, composite, blit (or RR raw / expand)              (unchanged)
                  LAYER resolve        -> shared resolve / resolveAux
                  LAYER temporal       -> layer history C, aux (no delta, nothing blitted)
translucents      PBR shader reads layer C at its pixel if its view depth matches, else forward march
viewmodels        same read
```

The layer trace must run before the main composite and before `ssr_rr_expand`, because both overwrite scene-copy
mip 0, which the trace samples for glossy lobes.

### 2.2 The expected candidate, validated

Kept: a separate payload layer written before the opaque dispatch, the same trace and resolve over those pixels, a
reflection texture, and the forward shader reading it on a depth match and falling back to the march.

Changed, with the reason:

| Change | Reason | Tradeoff |
|---|---|---|
| The layer stores **no response** (`K`), no `E`, `S`, `D` | Section 1.3: the passes do not need them, and the reading shader has them exactly, fog included | Saves three RGBA16F targets (about 47 MiB at 1080p) and all lighting in the prepass; the specular occlusion is approximated (3.8, item 3) |
| The **viewmodel payload rides the existing depth prepass** | Its depth is already in the scene before SSR (`viewrender.cpp:7491`) | No new draws; without that prepass the viewmodel keeps the march |
| **One layer** for viewmodel and translucents | An opaque viewmodel is always in front of both | One chain, one history |
| **Own trace/ray, shared resolve/resolveAux** | Under RR the main trace texture is the hit-distance guide and must survive | About 12 MiB more than full sharing; one code path for RR and non-RR |
| Applied **in the consumer's shader**, not as a blitted delta | Alpha blending, fog and later particles then composite correctly | The consumer shaders gain two texture loads |

### 2.3 Rejected alternatives

| Alternative | Why rejected |
|---|---|
| **Latent MRT capture** (main rejected option, see section 0) | One frame old: fallback seam at every uncovered edge while the camera moves, permanent fallback on moving glass, "last drawn" is not frontmost, changes the PSO of every translucent PBR draw, cannot serve the viewmodel. Saves only the glass-only draw pass. |
| Second full opaque-style dispatch after the translucent / viewmodel colour passes, added as a delta | The delta is added after all translucents, so the reflection shows through smoke and particles drawn in front; needs `K/E/S/D` targets for the layer; scene-copy mip 0 is already consumed by then. |
| Viewmodel receivers merged into the main dispatch | Touches the opaque shaders and their history; has no non-raw path under RR. |
| Stronger in-shader march (several rays, blur) | No ray reuse between pixels and no history in a forward shader; the cost grows per pixel and it still is not the same filter. |

---

## 3. Specification

### 3.1 Client

**New cvar and helper** (`client ss.cpp`, next to `r_ssr_forward_steps` at `:28`; declared in `screenspace_dx12.h`):

```cpp
static ConVar r_ssr_layer( "r_ssr_layer", "2", FCVAR_ARCHIVE,
	"SSR of viewmodels and translucents with the opaque world's trace, resolve and history: 0 off (forward march only), "
	"1 viewmodels (no extra draws), 2 viewmodels and the frontmost reflective translucent surface (one extra draw of reflective glass)",
	true, 0, true, 2 );

// 0 while reflections are off or the scene is multisampled: then no layer draw is submitted at all.
int ScreenSpaceDX12_SSRLayer()
{
	return s_pScreenSpace && r_ssr.GetBool() && !ScreenSpaceDX12_ContactDebug() &&
		g_pMaterialSystem->GetCurrentConfigForVideoCard().m_nAASamples <= 1 ? r_ssr_layer.GetInt() : 0;
}
```

The MSAA test is the one `game/client/view.cpp:1324` uses. The default value is a user decision (section 6).
`r_ssr_forward_steps` keeps its meaning: steps of the fallback march, 0 = no fallback.

**Call positions in `viewrender.cpp`:**

1. `:7489` becomes `pDepthPrepass->BeginDepthPrepass( ScreenSpaceDX12_SSRLayer() != 0 );`
   Nothing else changes for viewmodels.
2. `:7612-7613` becomes:

```cpp
if ( bSSR )
{
	if ( ScreenSpaceDX12_SSRLayer() == 2 )
	{
		CMatRenderContextPtr pLayerContext( materials );
		PIXEVENT( pLayerContext, "SSR front layer" );
		pScreenSpace->BeginSSRLayer();
		DrawSSRLayer();
		pScreenSpace->EndSSRLayer();
	}
	pScreenSpace->DispatchSSR();
}
```

   This is after the opaque depth is final (opaque pass, water, deferred sky) and after `DrawBounce`. The layer pass
   never touches scene colour or scene depth.

**New `CRendering3dView::DrawSSRLayer()`** (declared in `viewrender.h` beside `DrawTranslucentWorldInLeaves`, `:346`):

```cpp
// Any order: the layer pass depth-tests against, and writes, its private depth, so the frontmost admitted fragment wins.
void CRendering3dView::DrawSSRLayer()
{
	if ( m_pMainView->ShouldDrawEntities() && r_drawtranslucentrenderables.GetBool() )
	{
		MDLCACHE_CRITICAL_SECTION();
		CClientRenderablesList::CEntry *pEntities = m_pRenderablesList->m_RenderGroups[RENDER_GROUP_TRANSLUCENT_ENTITY];
		for ( int i = m_pRenderablesList->m_RenderGroupCounts[RENDER_GROUP_TRANSLUCENT_ENTITY]; --i >= 0; )
		{
			IClientRenderable *pRenderable = pEntities[i].m_pRenderable;
			if ( pRenderable->UsesPowerOfTwoFrameBufferTexture() || pRenderable->UsesFullFrameBufferTexture() ||
			     !SSRLayerCandidate( pRenderable->GetModel() ) )
				continue;
			DrawTranslucentRenderable( pEntities[i], false, false, true );
		}
		render->SetBlend( 1 );
	}
	if ( r_drawtranslucentworld.GetBool() )
		DrawTranslucentWorldInLeaves( false );
}
```

- `DrawTranslucentRenderable` (`viewrender.cpp:5527-5594`) gains a trailing `bool bSSRLayer = false` that only skips
  `ShadowMapsDX12_PrepareStaticPropReceiver` (the layer shader has no lighting; the receiver registration must stay
  once per frame). Blend, colour modulation, clip planes and `DrawModel( STUDIO_RENDER | STUDIO_TRANSPARENCY )` stay.
- `SSRLayerCandidate( const model_t * )`: file-static, cached per model in a `CUtlMap< const model_t *, bool >`
  cleared in `CViewRender::LevelShutdown` (`viewrender.cpp:1303`). True for a `mod_studio` or `mod_brush` model with
  at least one material where `IsTranslucent()` and `$envmap` is defined (`modelinfo->GetModelMaterialCount` /
  `GetModelMaterials`, `public/engine/ivmodelinfo.h:126-127`). Renderables without a model (particles, sprites,
  beams, ropes) are never drawn.
- It is only a CPU filter. The backend decides what is rendered (3.4.2); a false positive costs a dropped draw.

### 3.2 Interface and packets

`public/shaderapi/ishaderapidx12screenspace.h`, version `ShaderAPIDX12ScreenSpace_013`:

```cpp
// ssrLayer: the viewmodel draws of this prepass also write the SSR front-layer payload (normal, roughness).
virtual void BeginDepthPrepass( bool ssrLayer ) = 0;
// Between the opaque pass and DispatchSSR: only blended, envmapped PBR draws are rendered, into the front-layer
// payload and a private copy of the scene depth; every other draw submitted in between is dropped.
virtual void BeginSSRLayer() = 0;
virtual void EndSSRLayer() = 0;
```

Bracket order comment (`:13-15`): `... GTAO compute -> [BeginSSRLayer -> reflective translucents -> EndSSRLayer] ->
DispatchSSR -> EndView`.

`ss.cpp`:

- `ScreenSpaceOpDX12` (`:31`) gains `ScreenSpaceBeginSSRLayer, ScreenSpaceEndSSRLayer`.
- `BeginDepthPrepass( bool )` (`:252`) stores the flag in `packet->flag`.
- `ExecuteScreenSpacePacket` (`:151`) calls `ReplayDepthPrepass( true, pPacket->flag )` and `ReplaySSRLayer( true / false )`.

`DX12ScreenSpaceViewConstants` and `DX12SSRSettings` do not change.

### 3.3 Backend resources

All single-sample, created only while the layer is used.

| Resource | Format | Size | 1080p | Created by | Purpose |
|---|---|---|---|---|---|
| G-buffer target 7, layer normal | `R16G16_UNORM` | scene | 7.9 MiB | `EnsureSSRLayerTargets()` (new, `gbuffer.cpp`, uses `CreateGBufferTarget`, `:40`) | `PBR_PackNormal( N )`, same encoding as target 0 |
| G-buffer target 8, layer spec | `R8G8B8A8_UNORM` | scene | 7.9 MiB | same | `( 1, 0, 0, roughness )`; red = receiver flag, alpha matches target 1 so `gSSRSpec.Load( p ).a` is unchanged. **Cleared to 0 each capture** |
| `m_SSR.layer.depth` | `R24G8_TYPELESS`, D24S8 DSV | scene | 7.9 MiB (mode 2 only) | `EnsureSSRLayerDepth()` (new) | scene depth copy plus the frontmost translucent |
| `m_SSR.layer.trace` | RGBA16F | trace size | 4.0 MiB | `EnsureSSRTexture` (`ssr.cpp:140`) | layer trace |
| `m_SSR.layer.ray` | RGBA32F | trace size | 7.9 MiB | same | layer rays |
| `m_SSR.layer.history[2]` | RGBA16F | viewport | 31.6 MiB | same | C = ( confidence x radiance, confidence ) |
| `m_SSR.layer.historyAux[2]` | RGBA16F | viewport | 31.6 MiB | same | ( mean hit distance, history length n, receiver view depth, kind: 1 translucent, 2 viewmodel, 0 none ) |
| `m_SSR.resolve`, `resolveAux` | existing | existing | shared | existing; the layer chain ensures them itself when the main path is raw | layer resolve |

Trace size is the non-raw formula of `ssr.cpp:175-179` (profile x `r_ssr_resolution`), also under RR.

Details:

- `api.h:1750`: `kGBufferLayerNormalTarget = 7, kGBufferLayerSpecTarget = 8, kGBufferTargets = 9`; new members
  `m_pGBufferLayerNormal`, `m_pGBufferLayerSpec`; `GBufferTarget` / `GBufferFormat` (`gbuffer.cpp:70-99`) extended.
  `ComputeReplayPayloadDX12::kGBufferTargets` (`compute.cpp:45`, asserted at `:657`) follows to 9.
- **The null RTV must move.** `gbuffer.cpp:142` places it one descriptor after the albedo slot, which is heap index 7,
  the new layer normal's RTV. Place it at heap index `kGBufferTargets` (the heap already has `kGBufferTargets + 1`
  descriptors, `:131`).
- `TransitionGBuffer` (`gbuffer.cpp:230`) takes a target range. The bracket uses targets 0-6 as today; the layer
  capture uses 7-8. State stays in `m_GBufferState[]`, so the compute path's own transitions (`compute.cpp:683-691`)
  work unchanged. `EnsureGBufferResources` (`:101`) and `ReleaseGBufferResources` (`:302`) reset the two new members
  with the others.
- `EnsureSSRLayerDepth()` must not copy `EnsureContactDepthResources` (`ss.cpp:417-480`). Move that function's body
  into one helper that fills a small `{ resource, dsvHeap, dsv, state, width, height, samples, quality }` record,
  used by both.
- Compute access: three new kinds appended to `ShaderAPIDX12ComputeResourceKind_t` (`public/shaderapi/ishaderapidx12.h:66-94`):
  `..._SSR_LAYER_NORMALS`, `..._SSR_LAYER_SPECULAR` (the G-buffer branch, `compute.cpp:652-693`, targets 7/8) and
  `..._SSR_LAYER_DEPTH`. The last binds `m_SSR.layer.depth` like the contact depth (`compute.cpp:606-620`) when
  `layer.depthFrame == m_nFrameCounter`; otherwise it is the scene depth branch (`:621-651`). In mode 1 the layer
  depth is therefore simply the scene depth and no private depth exists.

New state (`api.h`, inside `SSRResourcesDX12`, `:1281-1299`):

```cpp
struct SSRLayerDX12
{
	SSRTextureDX12 trace, ray, history[2], historyAux[2];
	int current = 0;
	float prevWorldToClip[16]{};
	Rect_t prevRect{};
	uint64_t prevFrame = ~0ull, usedFrame = 0;
	uint64_t captureFrame = ~0ull; // the layer spec target was cleared for this frame's bracket
	uint64_t depthFrame = ~0ull;   // the private depth holds this frame's scene depth + translucent layer
	uint64_t resultFrame = ~0ull;  // history[current ^ 1] is this bracket's result; forward draws may read it
	uint32 draws = 0;              // draws rendered into the payload since the capture began
	bool pass = false;             // between BeginSSRLayer / EndSSRLayer: every draw is admitted or dropped
	bool capture = false;          // ... and admitted draws have targets to go to
	VMatrix viewModelProjection;   // latched at the first viewmodel payload draw of the capture
	bool viewModelCamera = false;
	// private depth record (shared helper above)
} layer;
```

`ReplayScreenSpaceBeginView` (`ss.cpp:350`) additionally stores the scene projection `m_Matrices[MATERIAL_PROJECTION]`
in `m_ScreenSpace` (it already reads it at `:379`); the layer chain needs it for the viewmodel reconstruction (3.5).

### 3.4 Backend capture

#### 3.4.1 Markers

`ReplayDepthPrepass( bool bBegin, bool bSSRLayer )` (`ss.cpp:262`), on begin with `bSSRLayer` and a single-sample
scene: `EnsureGBufferResources() && EnsureSSRLayerTargets()`, transition targets 7/8 to render target, clear
target 8, then `layer.captureFrame = m_nFrameCounter; layer.draws = 0; layer.viewModelCamera = false`.

`ReplaySSRLayer( bool bBegin )` (new, `ssr.cpp`):

```cpp
FlushBufferedPrimitives();                       // earlier draws keep their pass
SSRLayerDX12 &layer = m_SSR.layer;
if ( !bBegin )
{
	if ( layer.capture )
		TransitionSSRLayerDepth( D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
	layer.pass = layer.capture = false;
	m_bNamedPixelShaderDirty = !m_ActiveSnapshot.pixelShaderName.empty();   // as ReplayDepthPrepass, ss.cpp:271
	return;
}
layer.pass = true;                               // entered even when ineligible: draws are dropped, never duplicated into the scene
layer.capture = m_ScreenSpace.active && m_ScreenSpace.ssrCapture && m_pDevice->SceneSampleCount() == 1 &&
	EnsureGBufferResources() && EnsureSSRLayerTargets() && EnsureSSRLayerDepth();
if ( !layer.capture )
	return;
if ( layer.captureFrame != m_nFrameCounter )     // no prepass capture this frame: start one here
	{ /* transition 7/8 to render target, clear target 8, captureFrame = frame, draws = 0, viewModelCamera = false */ }
// Scene depth -> private depth: the copy sequence of ReplayBeginContactDepth, ss.cpp:652-657.
layer.depthFrame = m_nFrameCounter;
```

"Entered even when ineligible" is the rule `ReplayBeginContactDepth` documents at `ss.cpp:628-630`.

#### 3.4.2 `DrawBuffers` (`api.cpp:1428`)

Hoist `viewModelDraw` from `:2925` to the top. After the contact-replay filter (`:1601`):

```cpp
// SSR front layer: its own pass, and the viewmodel draws of a capturing depth prepass.
const bool layerPass = !shadowPass && m_SSR.layer.pass;
const char *layerTwin = nullptr;
if ( ( layerPass && m_SSR.layer.capture && m_ActiveSnapshot.translucent ) ||
     ( depthPrepass && viewModelDraw && m_SSR.layer.captureFrame == m_nFrameCounter ) )
{
	const char *logical = m_ActiveSnapshot.pixelShaderName.c_str();
	const char *twin = !V_strcmp( logical, "pbr_model_ps51" ) ? "pbr_model_ssrlayer_ps51" :
		( !V_strcmp( logical, "pbr_world_ps51" ) || !V_strcmp( logical, "pbr_world_highres_ps51" ) ) ? "pbr_world_ssrlayer_ps51" : nullptr;
	// PBR c4.x (g_Flags1.x) is nonzero for an envmapped material: the test nonEnvmapSsrPayload uses at :2222.
	if ( twin && m_PsFloat[4][0] != 0.0f && !AdditiveRelightSnapshot() )
		layerTwin = twin;
}
if ( layerPass && !layerTwin )
	return;
```

Then, each next to the code it mirrors:

| Where | Change |
|---|---|
| `:1699-1717` (coverage twin) | If `layerTwin`: `psRecord = ResolveNamedShader( layerTwin, true, m_ActiveSnapshot.staticPixelIndex, m_nPixelShaderIndex )`. It takes precedence over the depth-prepass twin (it keeps the same alpha test). If it does not resolve: `return` in the layer pass; in the prepass clear `layerTwin` and continue as the ordinary prepass draw, so the viewmodel never loses its depth. |
| `:1728` | `prepassNullPS` also requires `!layerTwin`. |
| `:2088-2112` (targets) | If `layerTwin`: targets 7 and 8 at colour slots 1 and 2, `target.colorCount = 3`, `gbufferTargets = true`, `++m_SSR.layer.draws`. In the layer pass the depth is `m_SSR.layer.depth` with the scene depth format (the substitution the contact replay does at `:2070-2078`). At the first viewmodel payload draw latch `layer.viewModelProjection = m_Matrices[MATERIAL_PROJECTION]`, `viewModelCamera = true`. Slot 0 stays the scene colour, unwritten. |
| `:3284-3291` (after the `depthPrepass` key block) | If `layerTwin`: `key.gbuffer = true; key.gbufferPass = false; key.colorWrites = key.alphaWrites = false; key.stencilWriteMask = 0;`. In the layer pass also `key.blend = 0; key.separateAlpha = false; key.alphaToCoverage = false; key.depthTest = key.depthWrite = true; key.depthState = 1; key.depthFunction =` nearer-or-equal (reverse-depth aware, as `:3248`). |
| `:2249` | One more `signature.motionPass` bit for `layerTwin`. |
| `:1480`, `:6552`, `api.h:708` | `passDraws` / `passTriangles` get a sixth entry "layer", printed with the others under `-dx12stats`. This is the CPU-draw measurement of section 4. |

`DescribePipeline` (`pipeline.cpp:1517`) needs no change: with `key.gbuffer`, slots above 0 are written unblended
(`:1546-1557`).

`api.cpp:870-877` (precache) requests the two layer twins beside the depth-prepass twins.

The RR/bounce viewmodel G-buffer bracket (`viewrender.cpp:1755-1763`) is independent: it writes the main targets
during the viewmodel's colour pass; the layer is captured in the prepass.

### 3.5 Backend dispatch (`RunSSRPasses`)

Layer preconditions: `layer.captureFrame == m_nFrameCounter && layer.draws > 0`. Otherwise nothing below runs and the
forward draws use the march. A failure in a layer step ends only the layer chain; it never returns `false` from
`RunSSRPasses`.

Changes, in order:

1. `ssr.cpp:294`: build the colour mips when `!raw || forwardSteps || layer`.
2. **After the main trace block (`:314-339`)**: GPU event `SSR layer trace`. Ensure `layer.trace`, `layer.ray`, both
   histories and both aux targets. Constants are a copy of the main ones with:
   - `sizes[2..3]` = layer trace size;
   - `resolve[1] = 0` (no motion vectors: that target describes the opaque surface behind the glass);
   - `temporal[0]` = layer history valid; `prevWorldToClip` = `layer.prevWorldToClip` when valid;
   - the two new viewmodel lanes below.

   Dispatch `ssr_trace_cs51` with the static index of `LAYER=1` (3 if the generated index is
   `RAY_RECONSTRUCTION + 3 * LAYER`; `[VERIFY]` against the regenerated
   `stdshaders_dx12/generated/inc/ssr_trace_cs51.inc`). SRVs as the main trace (`:319-327`) plus t8 layer normal,
   t9 layer spec, t10 layer depth. UAVs `layer.trace`, `layer.ray`.
3. Main resolve/expand, composite and blit: unchanged.
4. **After the blit, before the `if ( raw )` bookkeeping block (`:400-408`)**: `SSR layer resolve`, then
   `SSR layer composite`.
   - Resolve: `ssr_resolve_cs51` `LAYER=1`. SRVs as `:348-357` with t2 = layer normal, t3 = layer spec, t6 = layer
     depth, t0/t1 = `layer.trace` / `layer.ray`. UAVs `m_SSR.resolve`, `m_SSR.resolveAux` (ensured here when raw).
   - Composite: `ssr_composite_cs51` `LAYER=1`. SRVs as `:370-382` with t2/t3 = layer normal/spec, t7 = layer depth,
     t9/t10 = `layer.history[prev]` / `layer.historyAux[prev]`. UAVs: next history C and aux only.
5. On success: copy `view.worldToClip` to `layer.prevWorldToClip`; `layer.prevRect = sceneRect`;
   `layer.prevFrame = layer.usedFrame = layer.resultFrame = m_nFrameCounter`; `layer.current ^= 1`.

**`DX12SSRConstants` grows 368 -> 400 bytes** (`ssr.cpp:40-58`, `ssr_common.hlsli:21-37`; the limit is 512,
`ishaderapidx12.h:106`). Every SSR compute shader shares the cbuffer, so the size check at `compute.cpp:437-442`
stays consistent. Both lanes are zero in main dispatches.

```cpp
float viewModel[4];      // gSSRViewModel       scene / viewmodel projection scale x, y; raster epilogue NDC offset x, y
float viewModelDepth[4]; // gSSRViewModelDepth  viewmodel device depth = x + y / w; scene device depth = z + w / w
```

Filled when `layer.viewModelCamera`:

- `viewModel.xy = fabs( sceneP[0][0] / vmP[0][0] ), fabs( sceneP[1][1] / vmP[1][1] )` (GTAO's ratio,
  `game/client/gtao_dx12.cpp:356`).
- `viewModel.zw = ( +scaleX, -scaleY )`, the epilogue terms of `ss.cpp:388-389`. The same jitter applies to viewmodel
  draws (`api.cpp:2844`).
- `viewModelDepth.xy` from `ContactDepthProjection( vmP, 0.1, ... )`, `.zw` from `ContactDepthProjection( sceneP, 1, ... )`
  (`ss.cpp:39-49`).
- `viewModelDepth.y == 0` means "no viewmodel receivers".

**History.** The layer has its own history. It is valid for a frame when all hold (the main rule, `ssr.cpp:210-213`):
`layer.prevFrame + 1 == m_nFrameCounter`, `layer.prevRect == sceneRect`, and none of `layer.trace`,
`layer.history[prev]`, `layer.historyAux[prev]` was recreated by this frame's `EnsureSSRTexture` calls. It is
therefore dropped after a frame without a layer result, a toggle of `r_ssr` / `r_ssr_layer`, a viewport or resolution
change, and a change of `r_ssr_quality` / `r_ssr_resolution`. Per pixel it restarts (n = 1) when the reprojected
previous texel holds no layer receiver, another kind, or another depth (3.7.3).

**`ReplayDispatchSSR`** (`ssr.cpp:437-484`):

- At entry, with the existing reset at `:439`: `layer.resultFrame = ~0ull`.
- After `RunSSRPasses`: `layer.captureFrame = ~0ull; layer.draws = 0` (a second bracket of the same frame must
  capture again).
- `:468-476`: `const bool layerResult = layer.resultFrame == m_nFrameCounter;` return early only when
  `!nForwardSteps && !layerResult`. Set `DX12_SCREENSPACE_FORWARD_SSR` only with `nForwardSteps`; set the new
  `DX12_SCREENSPACE_FORWARD_SSR_LAYER = 0x100000u` (`pipeline.h:48`) with `layerResult`.
- `forward.depth[0] = 2.f * m_pDevice->Lighting().GetLocalShadowNear();` This is the fixture margin of `ssr.cpp:234`.
  In the forward block `cScreenDepth.x` is otherwise unread (its only readers use their own blocks:
  `flashlight_bounce_ps51.fxc:51`, `volumetric_*`), like the reserved `.w` lanes at `ssr.cpp:478-479`.

**Lifetime.** `ReleaseSSRResources` (`ssr.cpp:490`) also deletes the layer textures and resets `m_SSR.layer`.
`ReleaseIdleSSRResources` (`:514`) also releases layer textures, layer G-buffer targets and private depth when
`m_nFrameCounter - layer.usedFrame > kIdleFrames`, so `r_ssr_layer 0` gives the memory back after 120 frames.

### 3.6 Backend forward binding

`pipeline.h:40-48`: `DX12_SCREENSPACE_TABLE_COUNT = 14`, `DX12_SCREENSPACE_T_SSR_LAYER = 12`,
`DX12_SCREENSPACE_T_SSR_LAYER_AUX = 13`. Followers:

- `ScreenSpaceNullSrvDesc` (`pipeline.h:205`): slots 12 and 13 are `R16G16B16A16_FLOAT`, `Texture2D`.
- `ValidateScreenSpaceBinding` (`shader_precache_dx12.cpp:239-251`): two entries, `g_ScreenSSRLayer` and
  `g_ScreenSSRLayerAux`, float4.
- The root range (`pipeline.cpp:167-169`) and every reservation use the constant already.

`PrepareForwardScreenSpaceBinding` (`ss.cpp:844-956`):

```cpp
const bool layer = ssr && m_SSR.layer.resultFrame == m_nFrameCounter;
```

- `ssr` (`:849`) must also be true when only the layer flag is set.
- When `layer`, prepare `layer.history[layer.current ^ 1]` and `layer.historyAux[layer.current ^ 1]` with
  `PrepareSampledTexture` and put them in slots 12/13. Add `forwardTableLayer` to the cache key at `:866-867`.
- The constants come from `state.forwardConstants`, which already carries the flag and the margin.

### 3.7 Shaders

#### 3.7.1 Payload twins (new files, three lines each, like `native_src/pbr_model_depthprepass_ps51.fxc`)

`pbr_model_ssrlayer_ps51.fxc`, `pbr_world_ssrlayer_ps51.fxc`: `#define PBR_SSR_LAYER 1` and include the original.
Registered like the depth-prepass twins: `stdshaders_dx12/tools/pairs.py:194-195` (`native_only`),
`stdshaders_dx12/manifests/pbr.txt:18-21`, regenerated `stdshaders_dx12/generated/`. Same combo ABI, so the twin
resolves with the original static and dynamic index.

In `pbr_model_ps51.fxc` and `pbr_world_ps51.fxc`:

- Every `PBR_DEPTH_PREPASS` guard that removes lighting work (for example the probe decode,
  `pbr_model_ps51.fxc:420`) also tests `PBR_SSR_LAYER`.
- After `DX12AlphaTest( alpha )`, between the `PBR_DEPTH_PREPASS` return and `#elif LIGHTPASS == 2`
  (`pbr_model_ps51.fxc:457-462`, `pbr_world_ps51.fxc:380-386`):

```hlsl
#elif PBR_SSR_LAYER
	// SSR front-layer payload (gbuffer_dx12.cpp targets 7/8): the surface the reflection is traced for.
	PBR_PSOut layer = (PBR_PSOut)0;
	layer.normal = PBR_PackNormal( s.N );               // world: sBump.N
	layer.spec = float4( 1.0, 0.0, 0.0, s.roughness );  // world: sBump.roughness
	return layer;
```

`s` / `sBump` are complete before that point in both files. Dead-code elimination removes all lighting, as it does
for the coverage twin. No alpha clip beyond the material's alpha test: a fully transparent texel still occupies the
layer. Tradeoff: a farther pane behind such a texel uses the march.

#### 3.7.2 `ssr_common.hlsli`

- The two new cbuffer members.
- `SSR_LAYER` (set by the including pass from its `LAYER` combo). At `LAYER=0` nothing below changes the code.
- Receiver sources:

```hlsl
#if SSR_LAYER && defined( SSR_LAYER_NORMAL_REGISTER )   // trace: the hit side keeps the opaque G-buffer in t2 / t4 / t5
Texture2D<float2> gSSRLayerNormal : register( SSR_LAYER_NORMAL_REGISTER, space0 );
Texture2D<float4> gSSRLayerSpec : register( SSR_LAYER_SPEC_REGISTER, space0 );
Texture2D<float> gSSRLayerDepth : register( SSR_LAYER_DEPTH_REGISTER, space0 );
#define SSR_RECEIVER_NORMAL gSSRLayerNormal
#define SSR_RECEIVER_SPEC gSSRLayerSpec
#define SSR_RECEIVER_DEPTH gSSRLayerDepth
#else                                                   // resolve / composite: the backend binds the layer targets in the usual slots
#define SSR_RECEIVER_NORMAL gSSRNormal
#define SSR_RECEIVER_SPEC gSSRSpec
#define SSR_RECEIVER_DEPTH gSSRSceneDepth
#endif
```

- Viewmodel camera. The scene camera sees the same view-space point at a scaled NDC and at its own depth encoding:

```hlsl
#if SSR_LAYER
float3 SSR_ViewModelToWorld( float2 localPixel, float depth )
{
	float w = gSSRViewModelDepth.y / ( depth - gSSRViewModelDepth.x );
	float2 uv = localPixel / gSSRViewport.zw;
	float2 ndc = ( float2( uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0 ) - gSSRViewModel.zw ) * gSSRViewModel.xy + gSSRViewModel.zw;
	float4 world = mul( gSSRClipToWorld, float4( ndc, gSSRViewModelDepth.z + gSSRViewModelDepth.w / w, 1.0 ) );
	return world.xyz / world.w;
}
// Viewport-local pixel at which the viewmodel camera sees a world position.
float2 SSR_WorldToViewModelLocal( float3 P )
{
	float4 clip = mul( gSSRWorldToClip, float4( P, 1.0 ) );
	float2 ndc = ( clip.xy / clip.w - gSSRViewModel.zw ) / gSSRViewModel.xy + gSSRViewModel.zw;
	return float2( ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5 ) * gSSRViewport.zw;
}
#endif
```

- `SSR_LocalToWorld` (`:60`) starts, under `SSR_LAYER`, with
  `if ( depth < DX12_VIEWMODEL_DEPTH_MAX ) return SSR_ViewModelToWorld( localPixel, depth );`. This one place serves
  the receiver, the resolve's neighbour test (`ssr_resolve_cs51.fxc:57`) and the reduced-resolution upsample
  (`ssr_composite_cs51.fxc:83, 107`).
- `SSRReceiver` gains `bool viewModel`. `SSR_LoadReceiver` (`:266`) under `SSR_LAYER`:

```hlsl
float depth = SSR_RECEIVER_DEPTH.Load( scenePixel );
float4 spec = SSR_RECEIVER_SPEC.Load( scenePixel );
r.viewModel = depth < DX12_VIEWMODEL_DEPTH_MAX;
[branch] if ( spec.r > 0.0 && depth != gSSRLimits.x && ( !r.viewModel || gSSRViewModelDepth.y != 0.0 ) )
{
	r.P = SSR_LocalToWorld( float2( localPixel ) + 0.5, depth );
	r.viewDepth = SSR_ViewDepth( r.P );
	r.N = PBR_UnpackNormal( SSR_RECEIVER_NORMAL.Load( scenePixel ) );
	r.roughness = spec.a;
	r.valid = r.viewDepth > 0.0;          // K, E, S, D stay 0: the consumer applies them
}
```

#### 3.7.3 Compute passes

| Shader | Change |
|---|---|
| `ssr_trace_cs51.fxc` | `// STATIC: "LAYER" "0..1"`, `// SKIP: $LAYER && $RAY_RECONSTRUCTION`. Under `LAYER`: `SSR_LAYER 1`, layer registers t8/t9/t10 (the raw variant's E/S/D slots, never both). No other line changes: the march, the hit-side backface test on the opaque G-buffer, the mip and the AO at the hit are shared. |
| `ssr_resolve_cs51.fxc` | `// STATIC: "LAYER" "0..1"`, `SSR_LAYER` from it. No other line changes (`r.D = 0` makes its occlusion term 0, as the comment at `:80` states). |
| `ssr_composite_cs51.fxc` | `// STATIC: "LAYER" "0..1"`. Under `LAYER`, as below. |
| `ssr_depth`, `ssr_reduce_color`, `ssr_rr_expand` | Only the shared cbuffer size. |

Composite under `LAYER`:

- No delta output. The UAVs are the history C and aux.
- Surface reprojection (`:164-179`):
  - Translucent receiver: `SSR_PrevLocal( r.P, ... )` through the previous camera (static-surface assumption).
  - Viewmodel receiver: `prevSurface = local + 0.5`, `expectedDepth = r.viewDepth` (the surface is attached to the camera).
  - Validation for both: `prev = gHistoryAux.Load( int2( prevSurface ) )`; require `prev.w` equal to this receiver's
    kind and `min( abs( prev.z - expectedDepth ), abs( prev.z - r.viewDepth ) ) <= max( gSSRTrace.y, 0.05 * r.viewDepth )`.
    This replaces the previous-view-depth read at `:177`.
- Virtual (glossy) reprojection (`:190-197`): translucent receivers use the existing formula. Viewmodel receivers:

```hlsl
float3 W = r.P + reflect( normalize( r.P - gSSREye.xyz ), r.N ) * currentAux.y;            // reflected world point
float4 x = mul( gSSRClipToWorld, mul( gSSRPrevWorldToClip, float4( W, 1.0 ) ) );
float3 X = x.xyz / x.w;                    // where W stood relative to the previous camera, in today's frame
X -= 2.0 * dot( X - r.P, r.N ) * r.N;      // its mirror image in the camera-attached surface
prevVirtual = SSR_WorldToViewModelLocal( X );   // valid when in front of the camera and inside the viewport
```

  With an unmoved camera `X` is `r.P + viewDirection * distance`, which projects to the receiver's own pixel: the
  formula reduces to the existing one.
- Neighbourhood clip of C, history lengths and the blend weight are unchanged. The `O` clamp (`:223`) does not apply.
- Aux is written as `( hit, historyLength, r.viewDepth, r.viewModel ? 2 : 1 )`, zero for an invalid receiver.
  `hit` is the filtered mean hit distance. Its history is `prev.x`, taken by `Load` from the validated previous
  texel, not bilinearly, so layer edges do not blend toward zero:
  `hit = currentAux.y > 0 ? ( prev.x > 0 ? lerp( prev.x, currentAux.y, blend ) : currentAux.y ) : prev.x`
  (`currentAux.y` alone without valid history).

#### 3.7.4 Forward shaders

`pbr_forward_screenspace.hlsli`:

```hlsl
Texture2D<float4> g_ScreenSSRLayer : register( t12, space6 );     // front-layer C: confidence * radiance (final scene units), confidence
Texture2D<float4> g_ScreenSSRLayerAux : register( t13, space6 );  // mean hit distance, history length, receiver view depth, kind (0 none)
static const uint PBR_FORWARD_SSR_LAYER = 0x100000u;

bool PBR_ForwardSSREnabled()
{
	return cScreenControl.x == 0u && ( cScreenControl.z & ( PBR_FORWARD_SSR | PBR_FORWARD_SSR_LAYER ) ) != 0u;
}

// The compute-resolved reflection of this fragment, when it is the frame's front-layer receiver at its pixel.
bool PBR_ForwardSSRLayer( float3 P, float2 svPos, out float4 reflection, out float hitDistance )
{
	reflection = 0.0;
	hitDistance = 0.0;
	[branch] if ( ( cScreenControl.z & PBR_FORWARD_SSR_LAYER ) == 0u )
		return false;
	const int3 texel = int3( svPos - cScreenViewport.xy, 0 );
	const float4 aux = g_ScreenSSRLayerAux.Load( texel );
	const float viewDepth = Screen_ViewDepth( P );
	[branch] if ( aux.w == 0.0 || abs( aux.z - viewDepth ) > max( 0.02, 0.003 * viewDepth ) )
		return false;
	reflection = g_ScreenSSRLayer.Load( texel );
	hitDistance = aux.x;
	return true;
}

// ssr_resolve_cs51's soft [hitDistance < D - margin], from the filtered mean hit distance. cScreenDepth.x is the fixture margin here.
float PBR_ForwardSpecularOcclusion( float confidence, float hitDistance, float lightDistance )
{
	const float end = lightDistance - cScreenDepth.x;
	return hitDistance > 0.0 && hitDistance < end ? confidence * ( 1.0 - smoothstep( 0.9 * end, end, hitDistance ) ) : 0.0;
}
```

The view-depth match replaces a device-depth compare, so no third SRV is needed and no bit-exact depth between
passes is assumed. The tolerance covers the half-float aux lane (relative step 2^-11).

`pbr_model_ps51.fxc:558-564` and `pbr_world_ps51.fxc:436-442` (`float forwardHit = 0.0;` is declared beside
`forwardConfidence`):

```hlsl
[branch] if ( PBR_ForwardSSREnabled() && any( environmentResponse > 0.0 ) )
{
	float4 reflection;   // confidence-premultiplied
	float hitDistance;
	[branch] if ( !PBR_ForwardSSRLayer( P, i.svPos.xy, reflection, hitDistance ) && ( cScreenControl.z & PBR_FORWARD_SSR ) != 0u )
	{
		reflection = PBR_ForwardSSR( P, s.N, normalize( i.toEye ), s.roughness, i.svPos.xy );
		reflection.rgb *= reflection.a;
	}
	result += reflection.rgb * environmentResponse / LINEAR_LIGHT_SCALE - reflection.a * environment;
	forwardConfidence = reflection.a;
	forwardHit = hitDistance;
}
```

This is the composite's `C.rgb * K - C.a * E` in the units the march uses today.

Then, where `specularSum` is complete:

| Shader, pass | Position | Line |
|---|---|---|
| model, LIGHTPASS 0 | directly after the block above | `result -= PBR_ForwardSpecularOcclusion( forwardConfidence, forwardHit, PBR_SpecularDistance( specularSum ) ) * specularSum.radiance;` |
| world, LIGHTPASS 0 | after `PBR_ProjectedSpots` (`pbr_world_ps51.fxc:445`) | same |
| model, LIGHTPASS 2 (the viewmodel's additive realtime pass, which owns `S`) | before `PBR_ForwardAO` (`pbr_model_ps51.fxc:475`), only when `PBR_ForwardSSREnabled() && g_Flags1.x != 0.0` | `PBR_ForwardSSRLayer( P, ... )`, then the same subtraction |

No new combos in `pbr_model_ps51` / `pbr_world_ps51`: both paths are runtime branches on a constant, like today.
`PBR_ForwardSSRDebug` (`r_ssr_debug`) works unchanged from `forwardConfidence`.

### 3.8 What is and is not identical to the opaque result

Identical by construction (shared shader code and constants): the GGX sample, the march and refinement, thickness
and edge fades, the backface test, the filtered-importance mip, AO on the hit, the resolve's reuse and weights, the
neighbourhood clip and history lengths, `C * K - c * E`.

Different, each stated once:

1. **Motion vectors are not used.** Translucent receivers reproject as static surfaces; glass that moves more than
   the depth tolerance per frame restarts its history each frame (the multi-ray resolve still applies, noisier
   while it moves).
2. **Viewmodel reprojection** is camera-attached (3.7.3) instead of motion-vector based. Weapon animation relies on
   the neighbourhood clip.
3. **Specular occlusion** uses the filtered mean hit distance instead of the per-ray sum. Exact for the sun
   (`PBR_SUN_DISTANCE` 60000: every hit is nearer) and for glossy lobes; approximate for rough lobes under local lights.
4. **Only the frontmost** reflective translucent fragment per pixel gets it. Farther panes, translucent viewmodel
   parts (scope glass) and viewmodels without the depth prepass keep the march.
5. As today, reflections contain the opaque scene only (the scene copy precedes translucents and the viewmodel).

### 3.9 RR (`r_upscaler 7`)

- The opaque raw path is untouched: same trace, same `rawDelta`, same guides.
- The layer chain **always runs the engine resolve and temporal filter**, also when the main path is raw. RR has no
  guides for a transparent layer: its normal, roughness and albedo guides describe the opaque surface behind it
  (`README:1719` lists the transparency inputs that are not supplied), and the viewmodel's depth guide is the
  compressed viewmodel depth. RR therefore receives an already clean signal on those pixels. Tradeoff: glass and
  weapon reflections are filtered twice under RR (slightly softer than RR-denoised world reflections) instead of noisy.
- The hit-distance guide stays 65504 on viewmodel pixels (`native_src/rr_guides_cs51.fxc:41`): unchanged.
- Ordering: the layer trace runs right after the main trace, before `ssr_rr_expand` overwrites scene-copy mip 0.
  It writes its own trace texture, so `m_SSR.rawDelta` survives to the upscaler dispatch.
- Under raw the layer needs the colour mips (3.5 step 1) and allocates `resolve` / `resolveAux`, which the raw main
  path does not: +31.6 MiB at 1080p render size and `r_ssr_resolution 1`.

### 3.10 MSAA

Unchanged: SSR does not run on a multisampled scene (`ssr.cpp:443-452`), so no reflection texture exists and, as
today, translucents and viewmodels show their cubemap. New: `ScreenSpaceDX12_SSRLayer()` returns 0 under MSAA, so no
layer draw is submitted; if a marker still arrives, `layer.capture` is false and its draws are dropped. Layer targets
are never created multisampled.

### 3.11 Files touched

| Area | Files |
|---|---|
| Public interfaces | `public/shaderapi/ishaderapidx12screenspace.h` (version 013, three methods), `public/shaderapi/ishaderapidx12.h` (three compute resource kinds) |
| Client | `game/client/screenspace_dx12.cpp` / `.h` (cvar, helper), `game/client/viewrender.cpp` / `.h` (prepass flag, layer pass, `DrawSSRLayer`, candidate cache), `game/client/pbr_debug_dx12.cpp` (debug modes, stage 2) |
| Backend | `ss.cpp` (packets, prepass flag, scene projection, forward binding, shared private-depth helper), `ssr.cpp` (constants, `ReplaySSRLayer`, layer chain, forward flags, release), `gbuffer.cpp` (targets 7/8, null RTV, transition range), `api.cpp` / `api.h` (`DrawBuffers`, precache, stats, state), `compute.cpp` (payload slots, three kinds), `pipeline.h` (table count, slots, flag), `shader_precache_dx12.cpp` (validator) |
| Shaders | `native_src/ssr_common.hlsli`, `ssr_trace_cs51.fxc`, `ssr_resolve_cs51.fxc`, `ssr_composite_cs51.fxc`, `pbr_forward_screenspace.hlsli`, `pbr_model_ps51.fxc`, `pbr_world_ps51.fxc`; new `pbr_model_ssrlayer_ps51.fxc`, `pbr_world_ssrlayer_ps51.fxc`; `pbr_gbuffer_debug_cs51.fxc` and `stdshaders_dx12/cpp/dx12_pbrlights.cpp` (debug modes) |
| Shader build | `stdshaders_dx12/tools/pairs.py`, `stdshaders_dx12/manifests/pbr.txt`, regenerated `stdshaders_dx12/generated/` |
| Docs | `README` |

---

## 4. Cost

### 4.1 CPU

| Mode | Extra draws | Other |
|---|---|---|
| `r_ssr_layer 1` | **0** | The viewmodel's envmapped prepass draws (about 10-30 `[INFERENCE]`) change from a null pixel shader to the twin: a texture table and the material block per draw. |
| `r_ssr_layer 2` | one per reflective translucent mesh / brush batch, plus the translucent world batches of the visible leaves (non-reflective ones are dropped at the top of `DrawBuffers`) | two markers, one depth copy |

Per-draw cost, from `PLAN` (i5-9400F, zc1_m1):

- The depth prepass costs 5.0-5.3 ms for 1,191 draws (`PLAN:56-69`): **about 4.3 us per prepass-class draw** on the
  main thread. A layer draw is of that class (no lighting preparation).
- With the queued renderer, add about 2 us in `DrawBuffers` on the render thread (`PLAN:452`) and about 2.4 us of
  driver time on the submission thread (`PLAN:755`).

Estimate `[INFERENCE]`, main thread, `mat_queue_mode 0`:

| Layer draws | i5-9400F | Ryzen 7 7700 (about 2x per core, `PLAN:19-20`) |
|---|---|---|
| 20 | 0.09 ms | 0.04 ms |
| 60 | 0.26 ms | 0.13 ms |
| 150 | 0.65 ms | 0.32 ms |

Upper bound: the whole translucent phase of that profile, particles included, is 1.85 ms (`PLAN:30`). Measure with
`-dx12stats` (new "layer" column, 3.4.2) and the main-thread time at `r_ssr_layer 1` against `2`.

### 4.2 GPU at 1080p `[INFERENCE]`

Assumptions: `r_ssr_quality 1` (half-resolution trace, 48 steps, 6 neighbour taps), `r_ssr_resolution 1`, viewmodel
15 % of the screen, frontmost reflective glass 5 %, opaque receivers 80 %. Unit: texture loads, the dominant cost.

| Item | Loads per frame |
|---|---|
| Layer trace: receiver test on 0.52 M texels, up to 60 loads on 0.10 M receivers | 1.0 M + up to 6 M |
| Layer resolve: receiver test on 2.07 M pixels, 28 loads on 0.41 M receivers | 4.1 M + 11.6 M |
| Layer temporal: receiver test on 2.07 M, about 30 loads on 0.41 M | 4.1 M + 12.4 M |
| Capture: twin pixel shader (3 samples) on about 0.5 M fragments, one RGBA8 clear, one D24S8 copy (mode 2) | about 1.5 M + copy |
| **Added** | **about 35-41 M** |
| Removed: forward march on the same 0.41 M pixels (16 steps + 7 refinements + 8 colour loads) | about -13 M |
| For scale: main chain on 80 % of the screen | about 120 M |

So the layer chain is about **30 % of the opaque SSR's trace + resolve + composite cost**, about 20 % net of the
removed march, and zero when the frame has no viewmodel and no reflective glass in view. The repo has no per-pass SSR
timing to convert this to milliseconds: the only figure is "SSR and volumetrics 12 ms" for the GTX 1050 at 1080p
Ultra (`PLAN:504`). If SSR is about half of that, the layer adds on the order of 1-2 ms there and on the order of
0.1-0.2 ms on an RTX 4070 SUPER. Measure with `cl_showfps 3` (GPU events `SSR layer trace / resolve / composite`,
`game/client/vgui_fpspanel.cpp:148-156`).

Shader build: two more pixel-shader twins with the combo sets of the depth-prepass twins (4,008 + 600 present
variants, `stdshaders_dx12/generated/meta/pbr_model_depthprepass_ps51.txt`, `pbr_world_depthprepass_ps51.txt`).
Build time and pack size `[VERIFY]`.

### 4.3 Memory at 1080p

| Configuration | Added |
|---|---|
| `r_ssr_layer 1`, quality 0/1 | 90.9 MiB |
| `r_ssr_layer 2`, quality 0/1 | 98.8 MiB |
| `r_ssr_layer 2`, quality 2 (full-resolution trace and ray) | 134 MiB |
| under RR, additionally | 31.6 MiB (`resolve`, `resolveAux`) |

For scale, the existing SSR targets are "about 140 MiB at 1080p" (`ssr.cpp:511`). Two thirds of the addition is the
layer history (four viewport RGBA16F targets). It is not halved here because a half-resolution history would not
give the same look; that is a user decision (section 6).

---

## 5. Risks

| # | Risk | Consequence | Handling |
|---|---|---|---|
| 1 | `[VERIFY]` The engine may not tolerate `render->DrawTranslucentSurfaces` a second time in one view (`public/ivrenderview.h:241`; the only other caller, `viewrender.cpp:6830`, uses its own world list). | Doubled or missing translucent world surfaces or decals. | Checked in stage 4. If it fails, world-brush windows cannot use the layer with this pass and keep the march (user decision 5). |
| 2 | Viewmodel reconstruction (projection ratio, epilogue offset, depth unpack) is new math. | Reflections on the weapon shifted or swimming. | Stage 3 compares against the march, which is positionally correct. `[VERIFY]` symmetric projections. |
| 3 | Viewmodel history during reload or inspect animations. | Short trails on glossy parts. | Neighbourhood clip as in the world path; checked in stage 3. |
| 4 | The view-depth match accepts a second pane within 0.3 % of depth (double glazing). | It reuses the front pane's reflection; correct for parallel panes. | Accepted. |
| 5 | The viewmodel depth prepass is skipped (depth of field, refracting viewmodel, water fog, tools, `r_viewmodel_depth_prepass 0`: `viewrender.cpp:1517-1548`). | The viewmodel switches to the march for those frames. | Accepted; it is today's look. |
| 6 | Memory on cards near their budget (`ssr.cpp:509-512` describes that failure). | Textures pushed to system memory. | `r_ssr_layer 0` releases after 120 frames; default per tier is user decision 2. |
| 7 | New PSOs for the twins compile on first use. | A draw can use the fallback pipeline for a few frames; its writes to slots above 0 are masked (`pipeline.cpp:1506-1507`), so the layer stays empty there and the consumer uses the march. | None needed. |
| 8 | Frames with several main brackets (water). | The layer history resets like the main history does there (`ssr.cpp:210`). | Same behaviour as the opaque path. |
| 9 | A late opaque envmapped model's additive pass (drawn after the bracket) meets a layer pixel at the same view depth. | A wrong specular subtraction on that pixel. | Needs equal depth within 0.3 %; accepted. |
| 10 | Admission reads PBR constant c4.x from `m_PsFloat[4][0]`. | Wrong admission if that register changes meaning. | Same dependency as `api.cpp:2222`. |
| 11 | The G-buffer RTV heap layout changes (null RTV index, `gbuffer.cpp:142`). | A missed update would bind the layer normal where a null target is expected. | Named in 3.3; stage 2 checks the bounce/RR viewmodel pass still renders (`mat_pbr_showgbuffer 4`). |

---

## 6. Decisions (made 2026-11-30)

1. **`r_ssr_layer` default 2**: viewmodels plus the frontmost reflective glass. Measure the glass-only pass at stage 4;
   if it costs more than the 0.1-0.3 ms estimate in glass-heavy views, report before keeping 2.
2. **Memory: off on the low adapter tier.** Add `{ "r_ssr_layer", { "0", NULL, NULL } }` to `s_Settings` in
   `game/client/gpu_optimized_settings.cpp` (Low column 0; Medium/High keep the registered default). All other tiers
   pay the +91-99 MiB at 1080p (134 MiB at `r_ssr_quality 2`). No half-resolution layer history.
3. **RR: engine-denoised layer.** Under `r_upscaler 7` the layer keeps the engine resolve and temporal filter (section
   3.9), +32 MiB; the opaque raw RR path is unchanged.
4. **Shader pack: accepted.** The two PBR pixel-shader twins (about 4,600 variants) are added; record the measured
   build time and pack size in this file at stage 2.
5. **World-brush windows: fall back to the march.** If stage 4 shows that a second `DrawTranslucentSurfaces` per view
   is not side-effect free (risk 1), `DrawSSRLayer` skips `DrawTranslucentWorldInLeaves` and world windows keep the
   forward march; translucent models still use the layer. No other capture route is designed.

---

## 7. Implementation plan

Each stage builds and runs on its own. A/B views: fixed `setpos` / `setang`, director stopped, `sv_cheats 1`.

| # | Change | Verification (live) |
|---|---|---|
| 1 | Compute plumbing without behaviour change: `DX12SSRConstants` 368 -> 400, `LAYER` combos and macros (3.7.2, 3.7.3), main dispatches still `LAYER=0`. | `r_ssr 1`, `r_ssr_debug 0/1`: screenshots at a fixed view match the previous build; no "constant buffer size" or "shader combo unavailable" warning in the console. |
| 2 | Layer targets 7/8 (with the null RTV move), the two twins, `BeginDepthPrepass( bool )`, viewmodel capture in `DrawBuffers`. Extend `mat_pbr_showgbuffer` with 5 = layer normals, 6 = layer roughness (`game/client/pbr_debug_dx12.cpp:18, 99`; `stdshaders_dx12/cpp/dx12_pbrlights.cpp:92-142`; `native_src/pbr_gbuffer_debug_cs51.fxc`: bind targets 7/8 in t0/t1, valid when `spec.r > 0`). | `mat_pbr_showgbuffer 5/6`: the weapon and arms show normals and roughness that follow their normal maps; everything else black. `mat_pbr_showgbuffer 1-4` unchanged. `-dx12stats`: total draws unchanged, "prepassShaded" up by the viewmodel draw count. Scene image unchanged. |
| 3 | Layer chain in `RunSSRPasses`; forward binding t12/t13 and flag; forward read in `pbr_model_ps51` (LIGHTPASS 0/1) and `pbr_world_ps51`. Set `r_ssr_layer 1`. | Glossy weapon in a lit street: toggle `r_ssr_layer 0 / 1`. Reflected features stay at the same place as with the march; blur now widens with roughness (compare parts using `mat_pbr_showgbuffer 6`). `r_ssr_debug 1` shows red/green on the weapon. Hold still: noise settles within about 8-32 frames. Turn and strafe: the reflection slides without trails. Reload: no lasting ghost. |
| 4 | `BeginSSRLayer` / `EndSSRLayer`, private depth, layer-pass admission, `DrawSSRLayer`. Set `r_ssr_layer 2`. | **World-versus-glass A/B.** On c1m2: police-car glass (`police_cab_city_glass`, opaque, a G-buffer receiver) against sedan glass (`4carz1024_glass`, translucent), both named in `README:1807-1810`. Controlled version: override one glass VMT with an opaque base texture and a fixed `$roughness` (0.1, 0.3, 0.6), switch only `$translucent 0 / 1`, with `r_gtao 0` (translucents are drawn after the AO apply). The reflection's sharpness, the noise after 32 still frames and the `r_ssr_debug` confidence must match between the two. Also: smoke or fire in front of glass dims the reflection (no glow through particles); a window behind a window shows the march; decals and world windows are drawn once (risk 1). CPU: `-dx12stats` layer draws and main-thread ms at `r_ssr_layer 1` against `2`. |
| 5 | Specular occlusion in the three shader positions of 3.7.4. | A sun glint on translucent car glass disappears where a reflected building covers it, as on the opaque police glass; a flashlight highlight on the weapon with nothing reflected stays. |
| 6 | RR: mips under raw, `resolve` / `resolveAux` ensured by the layer, order before `ssr_rr_expand`. | `r_upscaler 7`, `r_upscaler_status` still reports RR at `r_ssr_resolution 1` and `0.5`; world reflections unchanged against the previous build; glass and weapon reflections present and stable; compare with `r_upscaler 2` at the same scale. |
| 7 | Lifetime, presets and documentation: idle release, device reset, `ReleaseGBufferResources`; the low-tier `r_ssr_layer 0` row in `gpu_optimized_settings.cpp` (decision 2); `README` sections "PBR G-buffer contract", "Screen-space reflections", "Forward screen-space effects" (`README:1658-1865`); interface header comment. | Toggle `r_ssr_layer` and `r_ssr`, change resolution and `r_ssr_quality` in game: no warning, reflections return within a frame and re-converge. `mat_antialias 4`: `-dx12stats` shows zero layer draws and no new warning. GPU cost: `cl_showfps 3` with `r_ssr_layer 0 / 1 / 2`. Low preset applied: `r_ssr_layer` reads 0. |

---

## 8. Open `[VERIFY]` items

1. A second `DrawTranslucentSurfaces` per view is side-effect free (risk 1, stage 4).
2. `DrawModel( STUDIO_RENDER | STUDIO_TRANSPARENCY )` submits only the translucent meshes of a model. Affects CPU
   cost only: opaque draws are dropped by the backend.
3. Static index of `LAYER=1` in the regenerated `ssr_trace_cs51.inc` (3.5 step 2).
4. Viewmodel and scene projections are symmetric (no off-centre terms) (3.5).
5. Build time and pack size of the two new twins (4.2).
6. The glass material paths for the stage-4 override.
7. All GPU and CPU figures in section 4 are estimates until stages 4 and 7 measure them.
