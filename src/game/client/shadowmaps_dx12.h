//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Client runtime shadow-map manager (plan steps 5, 6, 8): map
//          admission, retained private depth targets (local pages, cascade
//          atlas, static sun map), per-receiver-view scheduling of caster views
//          (sun cascades, narrow spots, cube faces), static/dynamic depth
//          caches, CPU 16x16 tile light lists and the nested lighting packets
//          handed to IShaderAPIDX12Lighting.
//
//          Implementation: game/client/shadowmaps_dx12.cpp + viewrender
//          integration (ShadowViews). Lifecycle calls below are made by the
//          main-owned glue in cdll_client_int.cpp; receiver-view calls by
//          viewrender.cpp.
//
//=============================================================================//
#ifndef SHADOWMAPS_DX12_H
#define SHADOWMAPS_DX12_H
#ifdef _WIN32
#pragma once
#endif

#include "tier1/convar.h"
#include "tier1/utlvector.h"
#include "mathlib/vector.h"
#include "view_shared.h"
#include "hlight_bsp.h"
#include "hspot_bsp.h"
#include "shaderapi/ishaderapidx12lighting.h"

class IClientRenderable;
class ICollideable;
struct StaticPropLump_t;

// ConVars (defined in shadowmaps_dx12.cpp)
extern ConVar r_shadowmap_enable;		// archived, default 1; 0 retains all baked visibility and selected direct/highres lighting
extern ConVar r_shadowmap_max_realtime_lights; // archived, default 4; 0 = no budget limit among eligible lights; invalid = 4
										// positive fractions truncate with minimum 1; values >= INT_MAX saturate
										// eligible = influence reaches the main camera frustum padded 15 deg per side, then
										// main player PVS; emitters inside that frustum outrank all others; each tier ranks styled
										// lights by 1/max(emitter distance,1), stable lightId ties, >25% hysteresis
extern ConVar r_shadowmap_realtime_fade_seconds; // archived, default .5 real seconds; negative/nonfinite/nonnumeric = .5; 0 = immediate
										// full handoff: all outgoing locals fade together over half, then incoming over half;
										// free slots ramp in over half (.25s by default); detach/COW preserves the resident cap
										// first admission and >=256u positional cuts use current top-N at weight 1 immediately
										// normal reversals ramp from current weight; weights/membership frozen across receivers
										// live cap reduction/enable0 forces excess weakest weights to zero immediately;
										// old physical replay/GPU targets retire without blocking logical slot admission
extern ConVar r_csm_distance;			// archived, default 4096, clamped [128, 32768]
extern ConVar r_shadowmap_resolution;	// archived, default 1, clamped [0,3]: 0 low, 1 medium, 2 high, 3 ultra
										// high is the original 2048 cascade / 512 local / 4096 static sun
										// applied live at the next main view; recreates atlases and drops cached depth
extern ConVar r_shadowmap_filter;		// archived, default 1, clamped [0,1]: 0 PCF, 1 PCSS; snapshotted per view packet
extern ConVar r_shadowmap_local_near;	// archived, default 16 Source units, clamped [.1,64]; snapshotted per receiver view
										// spot and point shadow cameras only, never influence/attenuation; effective
										// near = min(setting,max(.1,far/2)); changes rebuild projection and static depth
extern ConVar r_shadowmap_debug;		// cheat, default 0: 0 normal, 1 cascade, 2 visibility, 3 local page/face, 4 caster bounds, 5/6 PCSS diagnostics
extern ConVar r_shadowmap_autoexec;	// cheat, default "": acceptance automation; ';'-separated cfg list, item i exec'd on the
										// (i+1)*60th playable main view of each map (no loading plaques/menu backgrounds; independent of `wait`)
// ConCommand r_shadowmap_stats: one-shot last-completed-view counters (selected/relevant lights, pages, casters,
// static/dynamic redraws, CSR entries, residency failures, depthRenders, deferredCharts, initializingCharts, reusedCharts, pageCopies)
// plus depthWork for the most recently prepared engine frame and current-generation GetSunVisibilityStats fields
// (receiverFaces, mappedFaces, pages, unresolvedDraws; pages here means actual R8 companion pages).
// ConCommand r_shadowmap_report <path>: writes JSON for the fixture runner (--runtime-report) from actual renderer
// data of the last completed main view: {"schema":1,"counters":{...view-counter keys printed by r_shadowmap_stats...},
// counters.realtimeLights/transitioningLocals count frame-global resident locals; positiveWeightLocals/bakedOnlyLocals
// count radiance-relevant packet locals. promotions/demotions count frame-global changes. Sun is always excluded.
// realtimeLightIds contains {"lightId":id,"score":n,"weight":n,"departing":bool}, frozen at that completed view.
// score is inverse main-camera emitter distance (0 when PVS/style/radiance-ineligible), not receiver contribution.
// "sunVisibility":{"receiverFaces":n,"mappedFaces":n,"pages":n,"unresolvedDraws":n} (actual current-generation backend
// snapshot when the report is requested), "casterValidation":[{"light":id,"testedCount":n,"reportedCount":n,
// "exhaustiveCount":n,"mismatchCount":n,"exceeds4096":bool}]
// (EnumerateShadowCasters vs EnumerateShadowCastersExhaustive per relevant light/cascade/static sun),
// "detailCases":[{"name":"fast"|"ordinary","fast":bool,"matched":bool,"count":n}] (from IDetailObjectSystem::GetShadowReport),
// "mapState":{"featureMap":bool,"runtimeActive":bool,"mode":n,"selectedLights":n,"sun":id,"error":"..."}}.
// "receiver":{"kind":n,"frame":n,"generation":n,"origin":[x,y,z],"angles":[p,y,r],"fov":n,"aspect":n,
// "near":n,"far":n,"viewport":[x,y,width,height],"orthographic":bool} records the completed camera, not command input.
// "depthWork":{"frame":n,"renders":n} counts actual depth scene calls across all receiver views of that frame.
// counters.pageCopies counts LOCAL full-page COW in that view; depthWork.pageCopies
// counts it across all receiver views of that engine frame (sun restores excluded).
// counters.crossFrameReusedCharts/crossFrameReusedSunCharts count committed LOCAL faces/shared physical sun cascades
// retained from an earlier frame. counters.uncertifiedCasters counts collected dynamic casters whose depth content
// cannot be proven rigid; these remain on the required overlay redraw path. Report schema stays 1.
// counters.rigidLayerRebuilds counts clean+certified-rigid intermediate rebuilds; counters.overlayCasterDraws
// counts actual dynamic caster submissions to per-frame work overlays (not rigid rebuilds or oriented details).
// counters.footprintRestorePixels counts restored work pixels (full + partial); fullRestores counts full work charts.
// counters.depthCopyPixels includes ALL depth restores (work, rigid initialization, local growth and local/sun COW);
// depthCopyBytes is read+write traffic at 8 bytes per D32 pixel, before GPU cache/compression effects.
// Only footprintRestorePixels excludes rigid initialization, local growth and local/sun COW. Unchanged charts erase the previous overlay's
// projected render-bounds union (+2 texels), then draw every current overlay caster/card; no overlay is throttled.
// Clean/rigid rebuilds, projection/depth/slot/source/work-target changes (including exact COW) and unknown
// geometry force full restoration. Caster bounds, detail cards and rope triangles are clipped to the chart
// near plane, so a vertex with w<=0 expands only the visible fragment. Detail cards and beam rope meshes report
// actual emitted vertices; L4D2 SplineRope ribbons, which the vertex shader expands, report the Bezier hull of each
// Catmull-Rom span padded by the rope width (the footprint's pixel margin covers the minimum-width expansion for
// rope_min_pixel_diameter <= 8; larger values restore the full chart). Rope replay owns a pooled, refcounted record and clip matrix; callback-local
// feedback ends when emission ends. Completed rope bounds merge with CPU caster/card bounds. A still-pending
// rope restores the conservative centerline bound published on the main thread before the queue. No caller
// stack pointer or cache-matrix pointer survives into the material queue.
// counters.fullRestoreReasons is a nonexclusive object of full-restored chart counts: unknownPrev, rebuild, matrix,
// depth, slot, target, source, cow, rope, customDraw, nonfinite, wNonPositive, invalidBounds, unknownGeometry,
// queuedRope, boundsCoverChart. Matrix/depth counts distinguish exact cascade refits from footprint rejection.
// depthWork.rigidLayerRebuilds and depthWork.views count CPU-submitted work across ALL receiver kinds in
// depthWork.frame (not just the completed main view). views are aggregated by receiver kind.
// depthWork.depthCopyPixels/depthCopyBytes aggregate restores across every receiver kind in that engine frame.
// depthWork.rigidEvents identifies each intermediate rebuild/proof rejection by kind, light and face;
// action 0=rebuild, 1=direct-overlay bypass, 2=draw-proof rejection. reasonBits/keyFieldBits decode its masks.
// Sun and every relevant resident local complete required clean/overlay updates before receiver draws; baked-only
// locals keep radiance/CSR but acquire no slots, chart matrices, depth work or receiver target leases.
// Baked-direct world receivers additionally use the positive-weight local list: ascending packet-local GPU
// indices appended after the complete CSR prefix in t1028; cSunIdentity.zw hold tail offset/count. The view's
// canonical light map follows it (packet canonicalMapCount entries: manifest light ordinal -> packet-local GPU
// index + 1, 0 when the view did not select the light), so the PBR kernel resolves style-overflow and receiver
// entry IDs with one load. tileIndexCount includes all three spans. Models/detail/moved/non-highres receivers
// retain the full CSR unchanged.
// There is no update-rate budget. Whole-influence rejection may skip invisible lights, never off-screen emitters
// whose influence reaches visible receivers. Cubes publish matching depth and all face cameras atomically.
// Existing same-frame LOCAL reuse retains its once-per-frame state boundary: identical projection/generations,
// pointer-set/classification, per-face notifications and oriented-detail tuple. Across frames LOCAL faces and
// physical sun cascades additionally require exact certified rigid content bytes and physical work identity.
// Standard unscaled, single-root STUDIOHDR_FLAGS_STATIC_PROP entities and standard brush entities
// with opaque proxy-free nondeforming materials are eligible, including plain move-parented ones (the key records
// the composed transform) and awake C_PhysicsProp while r_PhysPropStaticLighting cannot reject its draw;
// unknown/custom draws, animation, flex, ragdolls, ropes/particles, clip planes, attachment parents and bone
// merges, cutout textures and oriented detail overlays redraw on every new frame.
// Registration/removal/classification generations cannot be acknowledged by equal content keys.
// Notification/key snapshots preceding collection/draw must still be valid at commit; no update throttling.
// Depth-draw notifications remain dirty. Main CPU packet pooling no longer duplicates physical sun resources:
// one shared static sun retains exact projection/sky-region/oriented-detail keys, and one cascade set per
// shadowed receiver kind tracks the most recently written pixels. Main and viewmodel fits remain private
// and unchanged; unshadowed receiver kinds allocate no sun targets. Active parent sampling uses work-only
// COW when a nested update differs; queue ordering and copy/draw leases protect older frame packets.
// LOCAL pages retain their original logical 4096-square slot capacity but allocate only the power-of-two
// rectangle containing assigned slots (work, clean, optional rigid and COW), growing by exact depth copies.
// Static sun allocates clean depth only when orientation-dependent detail needs an overlay. Other static
// charts render directly to the one work target. Optional D32 rigid intermediates match their atlas dimensions;
// warm mixed charts restore rigid->work once and draw uncertain/changing casters/details.
// The rigid subset uses exact membership/content equality, clean/slot identity, each certified entity's
// globally unique registration stamp, and handle-resolved per-entity notification revision proof.
// Sequence/cycle/playback/pose/controller/hitbox clocks are excluded: the certified STATIC_PROP SetupBones
// path copies only the single render-root transform. Animated nonstatic skeletons remain uncertifiable.
// Changes to uncertain casters alone do not rebuild a valid rigid layer.
// During the existing chart snapshot copy, exact keys are merged with the last committed full caster set.
// New/changed certified casters, including moving brushes, stay in the per-frame overlay; a key changed at the
// previous commit is not admitted on a single coincident sample. Stable peers retain the rigid intermediate.
// Missing/changed certified proof before splitting uses the original complete overlay path; changes observed
// during a depth draw prevent retaining the rigid layer for the next update.
// Unstable clean/projection/depth or rejected rigid draw proof uses direct clean+all-dynamic overlays instead
// of rebuilding an intermediate every frame. Eligible stable subsets admit it again immediately; visible
// overlays are never deferred or throttled. Empty rigid subsets use clean directly.
// counters.rigidLayerBypasses/invalidRigidLayers distinguish this admission decision from draw-proof rejection.
// Rigids are not receiver-sampled: work-only COW preserves parent pixels; copy/draw leases protect all sources.
// ConCommand r_shadowmap_spawn_renderables <count> [model] [ox oy oz] [gridX gridY] [sx sy sz] (cheat):
// replaces the fixture with client-only, opaque C_BaseAnimating renderables (no network edicts). Defaults:
// models/props_junk/garbage_carboard001a.mdl, origin (-448,-448,8), grid (17,241), spacing (2,2,0).
// Positions are origin + ((i % gridX) * sx, (i / gridX) * sy, sz); rows continue until count is reached.
// Count 0 destroys the fixture; level/client shutdown also releases all surviving fixture handles.

//-----------------------------------------------------------------------------
// Map state (owned by the manager; read by detailobjectsystem/viewrender/report)
//-----------------------------------------------------------------------------
struct ShadowMapClientMapState
{
	uint32						mapGeneration;			// increments per admitted feature map; 0 = none
	uint64						nativeMapGeneration;	// exact backend bridge generation; 0 = ordinary
	bool						featureMap;				// validated rshd-v5 manifest (any runtimeModeMask bit)
	bool						runtimeActive;			// engine-selected highres mode admitted
	bool						failed;					// feature map rejected with an explicit error
	int							selectedMode;			// SHADOWMAP_MODE_* actually rendered (engine HDR selection)
	char						error[256];
	CUtlVector<uint8>			rshdBytes;				// owned copy of the manifest read from maps/<name>.light
	hlight::ManifestView			manifest;				// selected-light metadata borrowing rshdBytes; no receiver geometry
	const ShadowMapLightDisk	*lights;				// selected mode's records (sun first when present)
	uint32						lightCount;
	int							sunLightIndex;			// -1 none
	Vector						worldMins, worldMaxs;	// world model bounds (modelinfo->GetModelBounds)
};

//-----------------------------------------------------------------------------
// Lifecycle (main-owned glue)
//-----------------------------------------------------------------------------
// Early client init: resolves SHADERAPIDX12_LIGHTING_INTERFACE_VERSION (NULL on non-DX12 renderers; feature maps
// then fail admission with SHADOWMAP_ERR_REQUIRES_DX12). Material release/restore callbacks are appended only
// after native feature-map admission, so they follow the engine and certified bridge's forward dispatch.
void ShadowMapsDX12_Init();
void ShadowMapsDX12_Shutdown();

// Admission before client game systems initialize. Ordinary maps stay untouched.
// Feature maps require a validated rshd-v5 manifest matching native level flags;
// old enhanced maps and orphan flags are rejected with a rebake error. The exact
// captured native lighting lump selects HDR/LDR; face selection is independent.
// RequireMap validates the pak asset and effective native identities in the
// backend, and supplies the native generation for ABI6 route 1. An established
// PENDING restore can initialize selected-light state; actual views require READY.
// PrepareMap copies selected lights with every inverse receiver span empty.
// Camera PVS is loaded from standard BSP planes/nodes, leaf v0/v1 and visibility;
// absent visibility is all-visible, malformed available PVS/tree rejects admission.
// Selected-light maps also require server transmission readiness before drawing.
// Failure latches an explicit error; admission glue/runtime rejection disconnects.
bool ShadowMapsDX12_LevelInitPreEntity( const char *pMapName, char *error, int errorBytes );
// Current map state (mapGeneration 0 / featureMap false on ordinary maps).
const ShadowMapClientMapState &ShadowMapsDX12_MapState();
// Pair around the COMPLETE CHLClient level shutdown, not device reset helpers.
// Begin disables receiver admission, closes scopes and drains native/client work
// before entity/leaf teardown. Late LevelShutdown still retires GPU resources.
void ShadowMapsDX12_BeginClientLevelShutdown();
void ShadowMapsDX12_EndClientLevelShutdown();
void ShadowMapsDX12_LevelShutdown();
// Resource callbacks only latch release/restore state. FRAME_START performs complete readmission
// after restore dispatch, draining old work before changing generations and refreshing snapshots.
// PENDING suspends geometry without reading/admitting; READY must retain the exact native generation/pair.
// This is not native map retirement or a mode callback, and provider-only transitions do not invoke it.
// Server readiness, fixture renderables and playable-view autoexec count survive a resource-only reset.
// Device/resource loss: rebuild complete state or latch the explicit error before another scene.
void ShadowMapsDX12_OnDeviceReset();

// FRAME_START, after ShadowMapsDX12_OnDeviceReset: applies a pending mat_pbr_override request (stdshader_dx12 cvar callback ->
// IShaderAPIDX12Lighting::RequestPbrOverride). Inside a native material transaction it commits the mode and re-snapshots every
// precached material; without the transaction the request stays pending and is retried next frame. Map loads commit the
// request in shaderapidx12 at R_LevelInit entry, right before the receiver-state material refresh.
void ShadowMapsDX12_CommitPbrOverride();

// Projected-light (flashlight / env_projectedtexture) publication for the PBR shaders, used by CClientShadowMgr::PublishProjectedLights.
// Available only on the DX12 renderer. The packet is queued like a receiver view, after the dx12/pbr_lights material bound the
// cookie/depth textures; it stays current until the next packet (an empty packet clears it).
bool ShadowMapsDX12_ProjectedLightsAvailable();
void ShadowMapsDX12_PublishProjectedLights( const DX12ProjectedLightPacket &packet );

// True while the engine-selected high-resolution mode is admitted.
bool ShadowMapsDX12_Active();
// Active enhanced runtime with runtime shadowing enabled; false during shutdown/reset/failure.
// Legacy entity projections use this, not Active (flashlights remain independent).
bool ShadowMapsDX12_ShadowsEnabled();
// True while CFeatureShadowDepthView draws native sun/local-light casters. Projected-light (flashlight) depth views
// share VIEW_SHADOW_DEPTH_TEXTURE and STUDIO_SHADOWDEPTHTEXTURE, so draws that differ between the two test this.
bool ShadowMapsDX12_InFeatureDepthView();
void ShadowMapsDX12_SetInFeatureDepthView( bool inView );
// True while a native depth view draws one of the first-person viewmodel's private charts (sun or local light). The
// first-person shadow body draws its arm-less copy there and its weapon copy not at all; the viewmodel stands in.
bool ShadowMapsDX12_InViewModelDepthView();
// Retained shadow casters: while a native depth view's caster batch is open (SetRetainedCasterScope), a moving studio
// model is drawn from a strip list the client builds once per model, LOD, body and skin and registers with the
// backend (IShaderAPIDX12Lighting::RegisterRetainedCaster), instead of through studiorender and the material system.
// DrawRetainedCaster is C_BaseAnimating::DoInternalDrawModel's hook: true when it drew the model (or the model draws
// nothing there), false when the engine must draw it.
struct ModelRenderInfo_t;
struct DrawModelState_t;
void ShadowMapsDX12_SetRetainedCasterScope( bool open );
bool ShadowMapsDX12_DrawRetainedCaster( const ModelRenderInfo_t &info, const DrawModelState_t &state, const matrix3x4_t *boneToWorld );
// A static prop caster of the open scope's view, at the LOD the engine's static prop path picks in it.
class IClientRenderable;
class IMatRenderContext;
bool ShadowMapsDX12_DrawRetainedStaticProp( IClientRenderable *prop, IMatRenderContext *context );
// Latched admission/runtime error (empty when none).
const char *ShadowMapsDX12_LastError();
// Client-system validation after shadow admission (CHLClient admits before LevelInitPreEntityAllSystems).
// Latches the existing map failure, rejects receiver drawing and requests disconnect.
void ShadowMapsDX12_RejectMap( const char *reason );
// False during the shutdown bracket, an incomplete resource restore, or after a runtime error; ordinary
// views otherwise remain drawable even though they do not create lighting packets.
bool ShadowMapsDX12_CanDrawReceiverViews();
// Server sign-on readiness (C_World::m_bShadowMapTransmitReady) observed by the manager.
void ShadowMapsDX12_SetServerTransmitReady( bool ready );

//-----------------------------------------------------------------------------
// Receiver views (viewrender.cpp). Every actual receiver view (main, monitor, reflection/refraction, intro,
// 3D sky, viewmodel) brackets its geometry with one nested packet. Depth/HUD/loading/postprocess never call.
//-----------------------------------------------------------------------------
enum ShadowMapReceiverViewKind_t
{
	SHADOWMAP_VIEW_MAIN = 0,
	SHADOWMAP_VIEW_MONITOR,
	SHADOWMAP_VIEW_REFLECTION,
	SHADOWMAP_VIEW_REFRACTION,
	SHADOWMAP_VIEW_INTRO,
	SHADOWMAP_VIEW_SKY3D,
	SHADOWMAP_VIEW_VIEWMODEL,
};

// RenderView calls once before monitors/sky/child receivers. Main player position drives cached BSP PVS
// eligibility and nearest-emitter priority; angles/FOV/projection changes never reset local residency.
// Absolute (nonpaused) frame time advances ramps once; main/overlay/stereo repeats cannot alter this frame.
void ShadowMapsDX12_PrepareMainView( const CViewSetup &viewSetup );
struct DeferredLight_t;
// Replaces the editor-light set consumed by later receiver views this frame. Count 0 clears it.
void ShadowMapsDX12_SetDynamicLights( const DeferredLight_t *lights, int count );

//-----------------------------------------------------------------------------
// Volumetric lighting (screenspace_dx12.cpp owns the CVARs and the backend scope; this file owns light opt-in).
//-----------------------------------------------------------------------------
// Map light_environment `_volumetric 1` (parsed once from the BSP entity string at admission through
// ShadowMapLightDisk::sourceEntity); false on ordinary maps or when the key is absent/0. CVAR overrides live in ClientView.
bool ShadowMapsDX12_VolumetricSunEnabled();
// Bracket the enabled main-volume scope (ScreenSpaceDX12_BeginVolumetrics/DrawVolumetrics). Begin applies the map's
// baked .hspot records (vrad_restir pairs fake beams with light_spots at compile time): each live registered beam at
// its authored pose (start within 1 unit, axis within 2 degrees) pairs with its record's light, once per outer main
// view before residency filtering; receiver views inside the scope publish the light's opt-in flags and the stock
// beams replaced by the independent beam medium. Outside the scope, or without .hspot, every beam draws normally.
bool ShadowMapsDX12_BeginVolumetrics(); // returns whether any live pairs were found
void ShadowMapsDX12_EndVolumetrics();
// Live fake-beam registry: networked point_spotlight beams from C_Beam::OnDataChanged (insert when marked, remove when
// the marker clears) and UpdateOnRemove; beam_spotlight's client beams from C_BeamSpotLight::CreateBeam.
class C_Beam;
void ShadowMapsDX12_UpdateSpotlightBeam( C_Beam *beam, hspot::BeamClass classname );
void ShadowMapsDX12_RemoveSpotlightBeam( C_Beam *beam );
// CViewRenderBeams::DrawBeam skips the stock beam only while the current receiver bracket is a suppressing main view
// that listed this beam and the beam is still at its record's authored pose.
bool ShadowMapsDX12_ReplaceSpotlightBeam( C_Beam *beam );

// Builds/refreshes caster depth BEFORE receiver world/decal-list construction, uploads the immutable lighting
// packet and begins its scope. At r_shadowmap_enable 0 the scope still supplies selected direct/highres lighting.
// Monitor, reflection, refraction, intro and 3D-sky receivers do the same with runtime depth forced off:
// highres lightmaps and baked visibility, no sun cascades, local charts or depth copies. The main view and the
// viewmodel keep runtime shadows. `viewSetup` is the receiver's actual CViewSetup (sky views pass the transformed
// sky camera; viewmodels their own projection). Returns false for ordinary/shutdown views or an explicit failure;
// CanDrawReceiverViews distinguishes ordinary rendering from rejected rendering. `maxReceiverDepth` bounds the
// camera-forward distance of every receiver pixel the view will draw (viewmodels pass their renderables' bounds);
// sun cascades starting beyond it are never sampled and are not rendered. A viewmodel view passes `viewModel`: its opaque
// studio renderables are drawn only into a private copy of the sun cascades this view samples (r_shadowmap_viewmodel_self),
// so the viewmodel shadows itself and never the world. Only the receivers' footprint (plus the filter reach) is copied.
class IClientRenderable;
struct ShadowMapViewModelCasters_t
{
	IClientRenderable *const *casters;	// opaque studio viewmodels (weapon, arms)
	int casterCount;
	Vector receiverMins, receiverMaxs;	// world bounds of every viewmodel the view draws
};
bool ShadowMapsDX12_BeginReceiverView( const CViewSetup &viewSetup, ShadowMapReceiverViewKind_t kind, float maxReceiverDepth = FLT_MAX,
	const ShadowMapViewModelCasters_t *viewModel = NULL );
void ShadowMapsDX12_EndReceiverView();

// Exact sprp ordinal/public renderable registration; no name or proximity lookup.
// Prepare publishes immutable hardware-mesh identity + authored pose once per
// cache generation. Backend resolves the actual draw without splitting batches.
void ShadowMapsDX12_RegisterStaticPropReceiver( uint32 ordinal, ICollideable *prop, const StaticPropLump_t &authored );
void ShadowMapsDX12_PrepareStaticPropReceiver( IClientRenderable *renderable );
void ShadowMapsDX12_PrepareStaticPropReceivers();
// Replay of static-prop draws (experimental): the main view's opaque prepass (r_dx12_prop_prepass_replay) and the
// colour pass after it (r_dx12_prop_color_replay). For one registered prop in that pass: ENGINE submits it through
// the engine as before, REPLAY adds `slot` to the list for IShaderAPIDX12ScreenSpace::PrepassPropReplay, CAPTURE and
// VERIFY bracket a single-prop engine draw with PrepassPropCapture( slot.slot, epoch, ..., verify ). Both passes of
// a prop are decided together once per frame; slot.pixelsPerUnit is non-zero only when both are replayed.
class IMatRenderContext;
class IVEfx;
struct DX12PropReplaySlot;
enum PropPrepassRoute_t { PROP_PREPASS_ENGINE, PROP_PREPASS_REPLAY, PROP_PREPASS_CAPTURE, PROP_PREPASS_VERIFY };
PropPrepassRoute_t ShadowMapsDX12_PropPrepassRoute( IClientRenderable *renderable, IMatRenderContext *context, bool colour, DX12PropReplaySlot &slot, uint32 &epoch );
// r_dx12_prop_cull_pixels: whether a static prop is too small on screen to be drawn in this view (every pass of it).
bool ShadowMapsDX12_PropCulled( IClientRenderable *renderable, IMatRenderContext *context );
// Returns the interface the client places decals through; it notes decal positions for the colour replay.
IVEfx *ShadowMapsDX12_WrapEffects( IVEfx *engine );

// Dynamic caster bookkeeping (clientleafsystem/renderable movement feeds this through RenderableChanged glue):
// invalidates every light/cascade overlapped by the previous or current bounds.
void ShadowMapsDX12_OnCasterMoved( IClientRenderable *renderable, const Vector &oldMins, const Vector &oldMaxs, const Vector &newMins, const Vector &newMaxs );
// Registration/removal/classification cannot be acknowledged by an equal rigid content key.
void ShadowMapsDX12_InvalidateCasterRegistration( IClientRenderable *renderable = NULL );
// Cached playable-region classification for model/detail casters. The first lookup is admission/draw-time
// initialization; movement updates it, so ordinary shadow draws never walk the BSP.
int ShadowMapsDX12_CasterSkyRegion( IClientRenderable *renderable );
bool ShadowMapsDX12_IsSkyClipExempt( IClientRenderable *renderable, int receiverRegion );
// Queued draw-state marker consumed by the DX12 caster path; only valid inside a depth pass.
bool ShadowMapsDX12_IsSkyClipExemptAtPoint( int leaf, const Vector &point, int receiverRegion );
void ShadowMapsDX12_SetShadowCasterSkyClipExempt( bool exempt );
// Static geometry/material generation bump (model/material reload, static-prop changes): rebuilds static caches.
void ShadowMapsDX12_InvalidateStatic();

#endif // SHADOWMAPS_DX12_H
