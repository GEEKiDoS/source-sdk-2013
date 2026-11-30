//========= Copyright Valve Corporation, All rights reserved. ============//
#include "cbase.h"
#include "c_baseanimating.h"
#include "c_breakableprop.h"
#include "c_physicsprop.h"
#include "c_props.h"
#include "c_basedoor.h"
#if defined( L4D2 )
#include "l4d2/entities/c_terror_func_brush.h"
#endif
#include <typeinfo>
#include <algorithm>
#include "shadowmaps_dx12.h"
#include "deferred/deferred_lights.h"
#include "shaderapi/ishaderapidx12highres.h"
#include "shaderapi/ishaderapidx12.h"
#include "shadowmap_scene.h"
#include "viewrender.h"
#include "view.h"
#include "detailobjectsystem.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "tier1/utlbuffer.h"
#include "tier1/smartptr.h"
#include "engine/ivdebugoverlay.h"
#include "filesystem.h"
#include "networkstringtable_clientdll.h"
#include "igamesystem.h"
#include "tier1/utldict.h"
#include "studio.h"
#include "model_types.h"
#include "worldsize.h"
#include "tier0/threadtools.h"
#include "vstdlib/jobthread.h"
#include "datacache/imdlcache.h"
#include "engine/ICollideable.h"
#include "gamebspfile.h"
#include "optimize.h"
#include "tier1/checksum_crc.h"
#include "tier1/utlmap.h"
#include "tier1/utlhashtable.h"
#include "tier1/generichash.h"
#include "shaderapi/dx12staticpropvisibility.h"
#include "tier0/vprof.h"
#include "shadowmaps_dx12_selection.h"
#include "screenspace_dx12.h"
#include "iefx.h"
#include "dlight.h"
#include "shaderapi/ishaderapidx12screenspace.h"
#include "upscaler_dx12.h"
#include "mapentities_shared.h"
#include "beam_shared.h"
#include "tier0/memdbgon.h"


static void OnPbrNmsChanged( IConVar *, const char *, float )
{
	CreateInterfaceFn factory = Sys_GetFactory( "shaderapidx12" );
	IShaderAPIDX12Lighting *lighting = factory ?
		static_cast< IShaderAPIDX12Lighting * >( factory( SHADERAPIDX12_LIGHTING_INTERFACE_VERSION, NULL ) ) : NULL;
	if ( lighting )
		lighting->RequestPbrOverride( lighting->PbrOverride() );
}
ConVar r_shadowmap_enable( "r_shadowmap_enable", "1", FCVAR_ARCHIVE, "Enable runtime shadow maps; 0 retains selected direct lighting and all baked visibility", true, 0, true, 1 );
ConVar r_shadowmap_max_realtime_lights( "r_shadowmap_max_realtime_lights", "4", FCVAR_ARCHIVE, "Chart-resident local-light cap: lights whose emitter or traced spot aim is in front of the main camera first, then PVS-eligible lights behind it, nearest anchor first within each; 0 has no budget limit; invalid values use 4; sun excluded" );
ConVar r_shadowmap_realtime_fade_seconds( "r_shadowmap_realtime_fade_seconds", "0.5", FCVAR_ARCHIVE, "Real-time seconds for a full hybrid handoff: parallel fade-out then fade-in, half each; 0 switches immediately; invalid values use 0.5" );
ConVar r_csm_distance( "r_csm_distance", "4096", FCVAR_ARCHIVE, "Sun cascade receiver distance", true, 128, true, 32768 );
ConVar r_csm_cascades( "r_csm_cascades", "2", FCVAR_ARCHIVE, "Dynamic sun cascades (1-4). Fewer cascades keep the nearest splits of r_csm_distance; receivers beyond them use the static sun map, which has no dynamic casters", true, 1, true, 4 );
ConVar r_csm_split_log( "r_csm_split_log", "0.6", FCVAR_ARCHIVE, "Logarithmic share of the sun cascade split scheme (0 uniform, 1 logarithmic); higher packs the near cascades tighter around the camera (sharper near shadows) and shortens the reach of a given cascade count", true, 0, true, 1 );
ConVar r_pbr_nms( "r_pbr_nms", "1", FCVAR_ARCHIVE,
	"Normal Mapping Shadows on bumped PBR materials for the sun and the local lights each pixel evaluates (realtime, unbaked and baked-specular terms); 0 off, 1 on", true, 0, true, 1, OnPbrNmsChanged );
ConVar r_pbr_nms_length( "r_pbr_nms_length", "4", FCVAR_ARCHIVE,
	"Normal Mapping Shadows world-space trace length", true, 0, true, 32 );
ConVar r_pbr_nms_steps( "r_pbr_nms_steps", "8", FCVAR_ARCHIVE,
	"Normal Mapping Shadows maximum normal-map trace samples", true, 1, true, 16 );
ConVar r_csm_eye_centered( "r_csm_eye_centered", "1", FCVAR_ARCHIVE, "Fit each dynamic sun cascade around the camera position instead of around its view slice: about a fifth coarser shadow texels, but turning the camera no longer re-renders the cascades", true, 0, true, 1 );
ConVar r_shadowmap_resolution( "r_shadowmap_resolution", "1", FCVAR_ARCHIVE, "Shadow map resolution: 0 low, 1 medium, 2 high, 3 ultra. High matches the original 2048 cascade slot, 512 local slot and 4096 static sun", true, 0, true, 3 );
ConVar r_shadowmap_filter( "r_shadowmap_filter", "1", FCVAR_ARCHIVE, "Sun shadows: 0 four-tap PCF, 1 bounded contact-hardening PCSS (local lights: r_shadowmap_local_filter)", true, 0, true, 1 );
ConVar r_shadowmap_local_filter( "r_shadowmap_local_filter", "1", FCVAR_ARCHIVE, "Local light shadows: 0 four bilinear taps (dithered), 1 hard edge along a smooth contour (sharpened cubic 4x4 PCF, same 16 texels, no texel staircase)", true, 0, true, 1 );
ConVar r_shadowmap_vram_limit( "r_shadowmap_vram_limit", "0.9", FCVAR_ARCHIVE, "Share of the adapter's dedicated video memory the game may need with its shadow maps. While the requested r_shadowmap_resolution would exceed it, a lower level is used (the setting is kept and retried when it changes or a map loads). Over the smaller OS budget, Windows moves textures and buffers to system memory before render targets. 0 disables the check", true, 0.0f, true, 1.0f );
ConVar r_shadowmap_sun_angle( "r_shadowmap_sun_angle", "0.27", FCVAR_ARCHIVE, "Minimum sun angular radius in degrees for the PCSS sun filter (r_shadowmap_filter 1) when the map's light_environment authors a smaller SunSpreadAngle (0 makes PCSS behave like PCF); the bake is unchanged", true, 0.0f, true, 5.0f );
ConVar r_shadowmap_skip_radiance( "r_shadowmap_skip_radiance", "0.0009765625", FCVAR_ARCHIVE, "Skip charted local shadows below this unshadowed direct RGB contribution by fading out the light between twice the cutoff and the cutoff; 0 samples exactly", true, 0.0f, false, 0.0f );
ConVar r_shadowmap_local_near( "r_shadowmap_local_near", "16", FCVAR_ARCHIVE, "Local-light (spot and point) shadow-camera near distance in Source units: geometry closer to the emitter (lamp housings, bulb sockets) casts no shadow from it, and receivers that close are unshadowed; does not change illumination", true, 0.1f, true, 64.0f );
ConVar r_shadowmap_autoexec( "r_shadowmap_autoexec", "", FCVAR_CHEAT, "Acceptance automation: cfg exec'd once per map after the first completed main receiver view" );
ConVar r_shadowmap_debug( "r_shadowmap_debug", "0", FCVAR_CHEAT, "0 normal, 1 cascades, 2 visibility, 3 pages/faces, 4 caster bounds, 5 sun PCSS blockers, 6 sun PCSS radius; debug builds also check projection math", true, DX12_SHADOW_DEBUG_NONE, true, DX12_SHADOW_DEBUG_PCSS_RADIUS );
ConVar r_shadowmap_instancing( "r_shadowmap_instancing", "1", FCVAR_ARCHIVE, "Batch rigid opaque static-prop shadow casters into instanced draws (identical depth); 0 draws every caster separately for A/B comparison", true, 0, true, 1 );
ConVar r_shadowmap_sky_clip( "r_shadowmap_sky_clip", "1", FCVAR_ARCHIVE, "Clip world and model casters on the sun side of the nearest sky entry; static props, detail props and model casters whose origin is in the receiver's playable sealed region are exempt, 0 keeps every caster for A/B comparison", true, 0, true, 1 );
ConVar r_shadowmap_dither( "r_shadowmap_dither", "1", FCVAR_ARCHIVE, "Rotate the sun PCF/PCSS, local PCF and projected-light PCF tap patterns per pixel (the local cubic filter is offset half a texel instead): 0 fixed patterns, 1 dithered (animated in the main view under a temporal upscaler)", true, 0, true, 1 );
ConVar r_shadowmap_viewmodel_cascade( "r_shadowmap_viewmodel_cascade", "0", FCVAR_ARCHIVE, "First-person viewmodel sun shadows with r_shadowmap_viewmodel_self 0: 0 samples the main view's sun cascades, 1 renders one more cascade fitted to the viewmodel every frame (sharper sun shadows on the weapon)", true, 0, true, 1 );
ConVar r_shadowmap_viewmodel_self( "r_shadowmap_viewmodel_self", "1", FCVAR_ARCHIVE, "First-person viewmodel self-shadowing: the sun gets one cascade fitted to the viewmodel's depth range and every shadowed local light one chart fitted to the viewmodel (r_shadowmap_viewmodel_resolution), drawn with the world, props, characters and the viewmodel; only the viewmodel samples them (overrides r_shadowmap_viewmodel_cascade)", true, 0, true, 1 );
ConVar r_shadowmap_viewmodel_resolution( "r_shadowmap_viewmodel_resolution", "1024", FCVAR_ARCHIVE, "Side in texels of each local light's viewmodel chart (r_shadowmap_viewmodel_self); rounded down to a power of two", true, 256, true, 1024 );
ConVar r_shadowmap_viewmodel_lights( "r_shadowmap_viewmodel_lights", "4", FCVAR_ARCHIVE, "Shadowed local lights, brightest at the viewmodel first, that get a viewmodel chart (r_shadowmap_viewmodel_self); the viewmodel samples the others' shared charts", true, 1, true, 16 );
ConVar r_editor_lights_max_shadowed( "r_editor_lights_max_shadowed", "8", FCVAR_ARCHIVE, "Nearest editor lights that receive shadow maps; the rest are unshadowed" );
extern ConVar building_cubemaps;
static void ResetRetainedCasters();	// retained shadow casters (below ShadowMapsDX12_SetInFeatureDepthView)

namespace
{
struct ShadowMapResolution_t
{
	int csm, csmUseful, atlas;
	int local, localUseful, page, slots;
	int sun, sunUseful;
};
// Logical pages stay 4096; physical targets contain only occupied slots and grow without moving charts.
enum { kShadowPageSlots = 256 };
static const ShadowMapResolution_t kShadowResolution[4] = {
	{ 1024, 988, 2048, 256, 220, 4096, 16, 2048, 2012 },
	{ 1536, 1500, 3072, 256, 220, 4096, 16, 4096, 4060 },
	{ 2048, 2012, 4096, 512, 476, 4096, 8, 4096, 4060 },
	{ 4096, 4060, 8192, 1024, 988, 4096, 4, 4096, 4060 },
};
ShadowMapResolution_t g_ShadowRes = kShadowResolution[2];
int PageSlotCount() { return g_ShadowRes.slots * g_ShadowRes.slots; }
int g_ShadowResLevel = 2;
// The r_shadowmap_resolution value last evaluated against video memory, and the level it allows (-1: not yet).
int g_RequestedResLevel = -1, g_AllowedResLevel = 2;
IShaderAPIDX12 *g_ShaderAPIDX12 = NULL;
void ApplyShadowResolution();
struct ShadowFullRestoreReasons_t
{
	uint32 unknownPrev, rebuild, matrix, depth, slot, target, source, cow;
	uint32 rope, customDraw, nonfinite, wNonPositive, invalidBounds, unknownGeometry, queuedRope, boundsCoverChart;
};
struct ShadowStats_t
{
	uint32 selectedLights, relevantLights, pages, casters, staticRedraws, dynamicRedraws, depthCopies, csrEntries, residencyFailures;
	uint32 depthRenders, deferredCharts, initializingCharts, reusedCharts, pageCopies;
	uint32 crossFrameReusedCharts, crossFrameReusedSunCharts, uncertifiedCasters;
	uint32 rigidLayerRebuilds, overlayCasterDraws;
	uint32 rigidLayerBypasses, invalidRigidLayers;
	uint32 realtimeLights, positiveWeightLocals, bakedOnlyLocals, transitioningLocals, promotions, demotions;
	uint64 footprintRestorePixels; // Actual work restores, including full charts; excludes rigid builds/COW.
	uint64 depthCopyPixels; // All depth restores, including rigid builds and page COW/growth; D32 read+write is 8 bytes/pixel.
	uint32 fullRestores;
	ShadowFullRestoreReasons_t fullRestoreReasons;
};
struct ShadowVolumeReport_t
{
	int light;
	ShadowCasterVolume_t volume;
};
struct ShadowTileRect_t { int x0, y0, x1, y1; };
struct ShadowLightRank_t
{
	int relevantIndex;
	uint32 lightId;
	float score, weight;
	bool resident, desired;
};
struct ShadowChartCaster_t
{
	IClientRenderable *renderable;
	EHANDLE entity;
	bool immutable, staticProp;
	bool certified, stableAtCommit, layerRigid;
	int casterIndex, contentFirst, contentBytes;
	uint64 notificationRevision, registrationRevision;
};
struct ShadowFaceCandidates_t
{
	CUtlVector<ShadowChartCaster_t> keys; // Identity order for exact cache comparison.
	CUtlVector<int> drawOrder;            // Enumeration order for rasterization.
};
enum ShadowRigidChangeFlags_t
{
	RIGID_NO_LAYER=1, RIGID_CLEAN_CHANGED=2, RIGID_PROJECTION_CHANGED=4, RIGID_DEPTH_CHANGED=8,
	RIGID_SLOT_CHANGED=16, RIGID_TARGET_CHANGED=32, RIGID_MEMBERSHIP_CHANGED=64,
	RIGID_REGISTRATION_CHANGED=128, RIGID_ENTITY_CHANGED=256, RIGID_MATERIAL_CHANGED=512,
	RIGID_DRAW_NOTIFICATION=1024, RIGID_PROOF_INVALIDATED=2048, RIGID_NO_CASTERS=4096
};
struct ShadowRigidChange_t
{
	ShadowRigidChange_t() : flags(0), keyFields(0) {}
	uint32 flags, keyFields;
	EHANDLE entity;
};
struct ShadowRigidEvent_t
{
	ShadowRigidChange_t change;
	int kind, light, face, action; // 0 rebuild, 1 direct-overlay bypass, 2 draw-proof rejection.
};
struct ShadowFrameViewStats_t
{
	uint32 views, depthRenders, rigidLayerRebuilds, overlayCasterDraws, rigidLayerBypasses, invalidRigidLayers;
};
struct ShadowCache_t
{
	ShadowCache_t() : staticGeneration(0), detailGeneration(0), slotGeneration(0), hadDynamic(false), dirty(true),
		valid(false), pending(false), pendingClean(false), pendingReady(false), pendingDynamic(false), pendingBillboards(false),
		pendingStaticGeneration(0), pendingDetailGeneration(0), pendingSlotGeneration(0), skyRegion(-1), pendingSkyRegion(-1),
		notifications(0), pendingNotifications(0), committedNotifications(0), committedFrame(-1),
		workTarget(0), pendingWorkTarget(0), hadBillboards(false),
		registrationGeneration(0), pendingRegistrationGeneration(0), pendingContentGeneration(0), reusableContent(false),
		rigidValid(false), pendingRigidReady(false), pendingRigidInputsInvalidated(false), rigidInvalidReason(0), rigidTarget(0), pendingRigidTarget(0),
		pendingRigidCasters(false), pendingOverlayCasters(false), footprintKnown(false), footprintCowInvalidated(false),
		footprintReasons(0), pendingFootprintReasons(0),
		footprintWorkTarget(0), footprintSource(0), pendingFootprintWorkTarget(0), pendingFootprintSource(0)
	{
		memset(matrix,0,sizeof(matrix)); memset(depth,0,sizeof(depth));
		memset(pendingMatrix,0,sizeof(pendingMatrix)); memset(pendingDepth,0,sizeof(pendingDepth));
	}
	uint32 staticGeneration, detailGeneration, slotGeneration;
	float matrix[16], depth[4];
	bool hadDynamic, dirty, valid, pending, pendingClean, pendingReady, pendingDynamic, pendingBillboards;
	uint32 pendingStaticGeneration, pendingDetailGeneration, pendingSlotGeneration;
	int skyRegion, pendingSkyRegion;
	float pendingMatrix[16], pendingDepth[4];
	CViewSetup view, pendingView;
	ShadowCasterVolume_t pendingVolume;
	// Reuse names the last committed chart in this physical target, not a CPU packet's age.
	// Sun content is shared across pooled main frames; a viewmodel cascade (r_shadowmap_viewmodel_cascade) stays separate.
	uint64 notifications, pendingNotifications, committedNotifications;
	int committedFrame;
	DX12ShadowTarget_t workTarget, pendingWorkTarget;
	bool hadBillboards;
	ShadowMapDetailOrientation_t detail, pendingDetail;
	CUtlVector<ShadowChartCaster_t> dynamicCasters, pendingDynamicCasters;
	CUtlVector<unsigned char> content, pendingContent;
	uint64 registrationGeneration, pendingRegistrationGeneration;
	uint64 pendingContentGeneration;
	bool reusableContent;
	bool rigidValid, pendingRigidReady, pendingRigidInputsInvalidated;
	uint32 rigidInvalidReason;
	DX12ShadowTarget_t rigidTarget, pendingRigidTarget;
	bool pendingRigidCasters, pendingOverlayCasters;
	bool footprintKnown, footprintCowInvalidated;
	uint32 footprintReasons, pendingFootprintReasons;
	ShadowTileRect_t footprint, pendingFootprint, footprintChart, pendingFootprintChart;
	// Deliberately NOT migrated by exact atlas COW: its next overlay must restore fully.
	DX12ShadowTarget_t footprintWorkTarget, footprintSource, pendingFootprintWorkTarget, pendingFootprintSource;
	CUtlVector<CSmartPtr<CShadowMapRopeFootprint> > ropeFootprintPool;
	CSmartPtr<CShadowMapRopeFootprint> ropeFootprint, pendingRopeFootprint;
};
struct LocalLight_t
{
	LocalLight_t() : projectionNear(0), projectionFar(0), faceCount(0), relevant(false), shadowRelevant(false),
		bakedLightIndex(0), realtimeWeight(0), score(0), resident(false), desired(false), dynamic(false), castShadow(false), volumetric(false),
		selectionAimValid(false), spotlightPaired(false)
	{
		memset(faceVolumes,0,sizeof(faceVolumes));
		selectionAim.Init();
		for ( int i=0;i<6;++i ) { page[i]=-1; slot[i]=-1; }
	}
	dworldlight_t world;
	DX12LightingSelectedLight selected;
	ShadowMapInfluenceVolume_t influence;
	ShadowCasterVolume_t faceVolumes[6];
	float projectionNear, projectionFar; // Shadow-camera cache key, independent of the conservative influence near.
	int faceCount, page[6], slot[6];
	ShadowCache_t cache[6];
	bool relevant, shadowRelevant;
	uint32 bakedLightIndex;
	float realtimeWeight, score;
	bool resident, desired; // Frame-global; weight-zero retirement may still own leased slots.
	bool dynamic, castShadow;
	bool volumetric;				// Editor-light opt-in (DeferredLight_t::volumetric); map lights use g_LightEntities.
	Vector selectionAim;			// Static spot: first world surface on its axis (else the emitter); see BuildStaticSelectionAim.
	bool selectionAimValid;
	bool spotlightPaired;			// At least one overlapping point_spotlight beam this main-volume scope (§9); map light_spot only.
	CUtlVector<unsigned char> pvsClusters; // Precomputed influence/emitter clusters, never receiver-view dependent.
};
struct LocalPage_t
{
	LocalPage_t() : work(0), clean(0), rigid(0), width(0), height(0), requiredWidth(0), requiredHeight(0), generation(1), ownershipChanged(false) { for ( int i=0;i<kShadowPageSlots;++i ) owners[i]=-1; }
	DX12ShadowTarget_t work, clean, rigid;
	int width, height, requiredWidth, requiredHeight;
	int owners[kShadowPageSlots];
	uint32 generation;
	bool ownershipChanged; // Detached rects need work COW before reuse if an old packet still leases the page.
};
struct SparePage_t { int page; DX12ShadowTarget_t target; };
struct SunCascadeFit_t
{
	bool valid = false;
	Vector center;
	float radius = 0;
	Vector depthMins, depthMaxs;
};
struct SunCascadeTargets_t
{
	SunCascadeTargets_t() : clean(0), work(0), rigid(0), size(0) {}
	DX12ShadowTarget_t clean, work, rigid;
	int size; // Side of clean/work/rigid (and their spares); 0 until created.
	ShadowCache_t caches[4];
	ShadowCasterVolume_t volumes[4];
	SunCascadeFit_t fits[4];
};
// CPU view packets stay pooled/immutable. Physical sun depth and its LAST-WRITE
// content proof are shared by main frames; the second set is the viewmodel's own
// projection: one cascade (one csm square, not the four-cascade atlas) for r_shadowmap_viewmodel_self, four with
// r_shadowmap_viewmodel_cascade 1 and self-shadowing off.
SunCascadeTargets_t g_CascadeTargets[2];
const char *const kCascadeTargetNames[2][3]={
	{"shadow_cascade_static_main","shadow_cascade_work_main","shadow_cascade_rigid_main"},
	{"shadow_cascade_static_viewmodel","shadow_cascade_work_viewmodel","shadow_cascade_rigid_viewmodel"}
};
DX12ShadowTarget_t g_StaticSunClean=0, g_StaticSunWork=0;
// Per-frame private copy of the viewmodel's one self-shadow cascade, with the viewmodel drawn over it
// (r_shadowmap_viewmodel_self); one csm square.
DX12ShadowTarget_t g_ViewModelSelfSun=0;
// Viewmodel charts of the local lights (r_shadowmap_viewmodel_self, AddViewModelSelfLocals), one square slot each in two
// grids kViewModelLocalColumns wide: clean holds the world, static props and fixed detail and is kept across frames
// while the viewmodel stays inside the slot's fitted sphere; work is clean plus this frame's moving casters and the
// viewmodel, and is what the packet samples. The backend accepts only power-of-two local pages.
struct ViewModelLocalChart_t
{
	bool valid = false;
	int usedFrame = -1;
	uint32 lightId = 0, mapGeneration = 0, staticGeneration = 0;
	Vector origin, center;
	float radius = 0, zNear = 0, zFar = 0, lightFar = 0, nominalTan = 0;
	VMatrix clip;
	CViewSetup view;
	ShadowCasterVolume_t volume;
};
struct ViewModelLocalTargets_t { DX12ShadowTarget_t clean = 0, work = 0; int size = 0, rows = 0; };
ViewModelLocalTargets_t g_ViewModelLocal;
CUtlVector<ViewModelLocalChart_t> g_ViewModelLocalCharts;
const int kViewModelLocalColumns=4;
// What the main view published for its dynamic sun cascades this frame. The viewmodel receiver view that follows
// it has the same eye and forward and a projection inside the main one, so its receivers lie inside these charts.
struct MainSunCascades_t
{
	int frame;
	DX12ShadowTarget_t target;	// 0: no valid cascade
	float farDepth, splits[4], blend[4];
	float depth[DX12_SHADOW_CSM_CASCADES][4], worldToClip[DX12_SHADOW_CSM_CASCADES][16];
	uint32 rects[DX12_SHADOW_CSM_CASCADES][4];
};
MainSunCascades_t g_MainSunCascades={-1};
ShadowCache_t g_StaticSunCache;
struct SpareSunTarget_t { int size; DX12ShadowTarget_t target; };
CUtlVector<SpareSunTarget_t> g_SunSpares;

IShaderAPIDX12Lighting *g_Lighting = NULL;
IShaderAPIDX12HighresLightmaps *g_Highres = NULL;

struct StaticPropReceiverPose
{
	uint32 ordinal, publishedGeneration;
	StaticPropLump_t authored;
	uint32 decalSeen, decals; // colour replay: g_PropDecalSerial at this prop's last check, decals that landed near it
	// Replay routing of the frame's two passes (0 depth prepass, 1 colour), decided together on first use: a generated
	// level of detail is only requested when both are replayed, since they must draw the same triangles.
	int routeFrame;
	uint8 routes[2];
	uint32 routeSlots[2], routeEpochs[2];
	float pixelsPerUnit;
};
struct StaticPropModelVisibility
{
	const studiohwdata_t *hardware;
	const studiohdr_t *header;
	const studioloddata_t *hardwareLODs;
	int rootLOD, lodCount, studioMeshCount, validatedFrame;
	uint32 checksum, generation;
	bool valid;
	CUtlVector<DX12StaticPropMeshIdentity> meshes;
};
CUtlHashtable<IClientRenderable *, StaticPropReceiverPose, PointerHashFunctor> g_StaticPropReceivers;
CUtlHashtable<const model_t *, StaticPropModelVisibility *, PointerHashFunctor> g_StaticPropModels;
struct CasterSkyRegion_t
{
	Vector origin;
	int region;
	uint32 mapCounter;
	CasterSkyRegion_t() : region(-1), mapCounter(0) {}
};
CUtlMap<IClientRenderable *, CasterSkyRegion_t, int> g_CasterSkyRegions( DefLessFunc(IClientRenderable *) );
// Unregistered props still use the pointer map. Its indices survive rotations;
// validate the key on every hit since both handles and nodes recycle.
struct SkyRegionSlot_t { SkyRegionSlot_t() : index(-1) {} int index; };
CUtlVector<SkyRegionSlot_t> g_SkyRegionSlots;
CUtlMap<int, int, int> g_DetailLeafSkyRegions( DefLessFunc(int) );
uint32 g_StaticPropModelGeneration = 1;
bool g_StaticPropRegistrationComplete = false;
int g_StaticPropRegistrationRootLOD = -2147483647;

void ClearStaticPropModelVisibility()
{
	FOR_EACH_HASHTABLE( g_StaticPropModels, i ) delete g_StaticPropModels[i];
	g_StaticPropModels.Purge();
	g_StaticPropRegistrationComplete = false;
	FOR_EACH_HASHTABLE( g_StaticPropReceivers, prop ) g_StaticPropReceivers[prop].publishedGeneration = 0;
	if ( g_Lighting ) { DX12ModelMeshMetadata empty = {}; g_Lighting->RegisterModelMeshMetadata(empty); }
	if ( !++g_StaticPropModelGeneration ) ++g_StaticPropModelGeneration;
}

// VTX is only the exact referenced model's serialized topology, never a receiver
// identity key. Checking it against live hardware preserves canonical ordinals
// when the engine omits LODs above r_rootlod and repacks original vertex offsets.
template<class T>
const T *StaticPropVtxArray( const CUtlBuffer &bytes, const void *owner, int offset, int count )
{
	if ( offset < 0 || count < 0 ) return NULL;
	const uint8 *base = static_cast<const uint8 *>(bytes.Base());
	const uint64 start = static_cast<const uint8 *>(owner) - base;
	const uint64 at = start + uint32(offset), length = uint64(count) * sizeof(T);
	if ( at > uint64(bytes.TellPut()) || length > uint64(bytes.TellPut()) - at ) return NULL;
	return reinterpret_cast<const T *>(base + at);
}

void PublishModelMeshMetadata( const model_t *model, const studiohdr_t *hdr, const studiohwdata_t *hw )
{
	bool authoredStatic = false;
	FOR_EACH_HASHTABLE( g_StaticPropReceivers, prop )
		if ( g_StaticPropReceivers.Key(prop)->GetModel() == model ) { authoredStatic = true; break; }
	if ( !hw->m_pLODs ) return;
	for ( int body = 0; body < hdr->numbodyparts; ++body )
	{
		const mstudiobodyparts_t *bp = hdr->pBodypart(body);
		for ( int subModel = 0; subModel < bp->nummodels; ++subModel )
		{
			const mstudiomodel_t *sm = bp->pModel(subModel);
			for ( int lod = hw->m_RootLOD; lod < hw->m_NumLODs; ++lod )
			{
				if ( !hw->m_pLODs[lod].m_pMeshData ) continue;
				for ( int mesh = 0; mesh < sm->nummeshes; ++mesh )
				{
					const int meshID = sm->pMesh(mesh)->meshid;
					if ( meshID < 0 || meshID >= hw->m_NumStudioMeshes ) continue;
					const studiomeshdata_t &live = hw->m_pLODs[lod].m_pMeshData[meshID];
					for ( int group = 0; group < live.m_NumGroup; ++group )
					{
						if ( !live.m_pMeshGroup[group].m_pMesh ) continue;
						DX12ModelMeshMetadata metadata = {};
						metadata.meshToken = uint64(reinterpret_cast<uintptr_t>(live.m_pMeshGroup[group].m_pMesh));
						metadata.modelName = modelinfo->GetModelName(model); metadata.modelChecksum = hdr->checksum;
						metadata.bodyPart = body; metadata.subModel = subModel; metadata.lod = lod;
						metadata.studioMesh = mesh; metadata.stripGroup = group; metadata.staticPropModel = authoredStatic;
						g_Lighting->RegisterModelMeshMetadata(metadata);
					}
				}
			}
		}
	}
}

// The draw-time visibility builder needs authored strip groups even for
// switchable physics props not registered as BSP static receivers. Cache only
// VTX metadata from this map's modelprecache; don't force models onto the GPU.
class CPropStripPrecache : public CAutoGameSystem
{
public:
	void LevelInitPostEntity() override
	{
		if ( !ShadowMapsDX12_Active() )
			return;
		INetworkStringTable *models = networkstringtable->FindTable( "modelprecache" );
		const unsigned budget = 16 * 1024 * 1024;
		unsigned used = 0;
		for ( int i = 0; models && i < models->GetNumStrings(); ++i )
		{
			const char *name = models->GetString( i );
			if ( V_strnicmp( name, "models/props_", 13 ) || V_stristr( name, ".." ) || V_strchr( name, ':' ) )
				continue;
			char path[MAX_PATH];
			V_StripExtension( name, path, sizeof( path ) );
			V_strncat( path, ".dx90.vtx", sizeof( path ) );
			if ( Find( path ) )
				continue;
			const unsigned size = filesystem->Size( path, "GAME" );
			if ( !size || size > budget - used )
				continue;
			CUtlBuffer *data = new CUtlBuffer;
			if ( filesystem->ReadFile( path, "GAME", *data, size ) && data->TellPut() == int( size ) )
			{
				m_Files.Insert( path, data );
				used += size;
			}
			else
				delete data;
		}
	}
	void LevelShutdownPostEntity() override { m_Files.PurgeAndDeleteElements(); }
	CUtlBuffer *Find( const char *path ) const
	{
		const int i = m_Files.Find( path );
		return i == m_Files.InvalidIndex() ? nullptr : m_Files[i];
	}
private:
	CUtlDict<CUtlBuffer *, int> m_Files;
};
static CPropStripPrecache g_PropStrips;

bool BuildStaticPropModelVisibility( const model_t *model, const studiohdr_t *hdr,
	const studiohwdata_t *hw, StaticPropModelVisibility &out )
{
	if ( !hdr || !hw || !(hdr->flags & STUDIOHDR_FLAGS_STATIC_PROP) ||
		hdr->numbones != 1 || hdr->numflexdesc || hw->m_NumLODs <= 0 ||
		hw->m_NumLODs > MAX_NUM_LODS || !hw->m_pLODs ) return false;
	char path[MAX_PATH];
	V_StripExtension( modelinfo->GetModelName(model), path, sizeof(path) );
	V_strncat( path, ".dx90.vtx", sizeof(path) );
	CUtlBuffer local;
	CUtlBuffer *cached = g_PropStrips.Find( path );
	CUtlBuffer &bytes = cached ? *cached : local;
	if ( ( !cached && !filesystem->ReadFile( path, "GAME", bytes ) ) || bytes.TellPut() < int(sizeof(OptimizedModel::FileHeader_t)) ) return false;
	const OptimizedModel::FileHeader_t *vtx = static_cast<const OptimizedModel::FileHeader_t *>(bytes.Base());
	if ( vtx->version != OPTIMIZED_MODEL_FILE_VERSION || vtx->checkSum != hdr->checksum ||
		vtx->numLODs != hw->m_NumLODs || vtx->numBodyParts != hdr->numbodyparts ) return false;
	const OptimizedModel::BodyPartHeader_t *bodies =
		StaticPropVtxArray<OptimizedModel::BodyPartHeader_t>(bytes, vtx, vtx->bodyPartOffset, vtx->numBodyParts);
	if ( !bodies ) return false;
	uint32 ordinal = 0;
	uint64 originalBase = 0;
	for ( int body = 0; body < hdr->numbodyparts; ++body )
	{
		const mstudiobodyparts_t *bp = hdr->pBodypart(body);
		if ( bodies[body].numModels != bp->nummodels ) return false;
		const OptimizedModel::ModelHeader_t *models =
			StaticPropVtxArray<OptimizedModel::ModelHeader_t>(bytes, &bodies[body], bodies[body].modelOffset, bodies[body].numModels);
		if ( !models ) return false;
		for ( int mid = 0; mid < bp->nummodels; ++mid )
		{
			const mstudiomodel_t *sm = bp->pModel(mid);
			if ( models[mid].numLODs != vtx->numLODs ) return false;
			const OptimizedModel::ModelLODHeader_t *lods =
				StaticPropVtxArray<OptimizedModel::ModelLODHeader_t>(bytes, &models[mid], models[mid].lodOffset, models[mid].numLODs);
			if ( !lods ) return false;
			uint64 originalModelCount = 0;
			for ( int mesh = 0; mesh < sm->nummeshes; ++mesh )
			{
				const int count = sm->pMesh(mesh)->vertexdata.numLODVertexes[0];
				if ( count < 0 ) return false;
				originalModelCount += uint32(count);
			}
			for ( int lod = 0; lod < vtx->numLODs; ++lod )
			{
				if ( lods[lod].numMeshes != sm->nummeshes ) return false;
				const OptimizedModel::MeshHeader_t *meshes =
					StaticPropVtxArray<OptimizedModel::MeshHeader_t>(bytes, &lods[lod], lods[lod].meshOffset, lods[lod].numMeshes);
				if ( !meshes ) return false;
				uint64 originalMeshOffset = 0;
				for ( int mesh = 0; mesh < sm->nummeshes; ++mesh )
				{
					const mstudiomesh_t *mdlMesh = sm->pMesh(mesh);
					const OptimizedModel::StripGroupHeader_t *groups =
						StaticPropVtxArray<OptimizedModel::StripGroupHeader_t>(bytes, &meshes[mesh],
							meshes[mesh].stripGroupHeaderOffset, meshes[mesh].numStripGroups);
					if ( !groups || mdlMesh->meshid < 0 || mdlMesh->meshid >= hw->m_NumStudioMeshes ) return false;
					const studiomeshdata_t *live = hw->m_pLODs[lod].m_pMeshData ?
						&hw->m_pLODs[lod].m_pMeshData[mdlMesh->meshid] : NULL;
					if ( live && live->m_NumGroup != meshes[mesh].numStripGroups ) return false;
					for ( int group = 0; group < meshes[mesh].numStripGroups; ++group, ++ordinal )
					{
						const OptimizedModel::Vertex_t *vertices =
							StaticPropVtxArray<OptimizedModel::Vertex_t>(bytes, &groups[group], groups[group].vertOffset, groups[group].numVerts);
						if ( !vertices || ordinal == 0xffffffffu ) return false;
						if ( !live ) continue;
						const studiomeshgroup_t &actual = live->m_pMeshGroup[group];
						if ( actual.m_NumVertices != groups[group].numVerts ||
							(actual.m_NumVertices && !actual.m_pGroupIndexToMeshIndex) ) return false;
						if ( !actual.m_pMesh || !actual.m_NumVertices ) continue;
						CRC32_t crc; CRC32_Init(&crc);
						for ( int vi = 0; vi < actual.m_NumVertices; ++vi )
						{
							const uint32 sourceVertex = actual.m_pGroupIndexToMeshIndex[vi];
							const uint64 source = originalBase + originalMeshOffset + sourceVertex;
							if ( sourceVertex != vertices[vi].origMeshVertID ||
								sourceVertex >= uint32(mdlMesh->vertexdata.numLODVertexes[0]) || source > 0xffffffffu ) return false;
							const uint32 index = uint32(source);
							CRC32_ProcessBuffer(&crc, &index, sizeof(index));
						}
						CRC32_Final(&crc);
						DX12StaticPropMeshIdentity identity = {};
						identity.meshToken = uint64(reinterpret_cast<uintptr_t>(actual.m_pMesh));
						identity.meshOrdinal = ordinal; identity.lod = lod;
						identity.vertexCount = actual.m_NumVertices; identity.vertexOrderCRC32 = crc;
						out.meshes.AddToTail(identity);
					}
					originalMeshOffset += uint32(mdlMesh->vertexdata.numLODVertexes[0]);
				}
			}
			originalBase += originalModelCount;
			if ( originalBase > 0xffffffffu ) return false;
		}
	}
	return true;
}
uint32 g_MapGeneration = 0, g_ViewGeneration = 0, g_StaticGeneration = 1;
uint64 g_CasterRegistrationGeneration = 1;
uint64 g_CasterContentGeneration = 1;
bool g_Admitted = false, g_TransmitReady = false;
bool g_ClientLevelShutdown = false;
bool g_DeviceCallbacksRegistered = false;
bool g_DeviceResetPending = false, g_DeviceRestoreComplete = false;
bool g_ResourceResetInProgress = false;
bool g_RuntimeShadowsWereEnabled = true;
char g_Error[256] = "";
CUtlVector<DX12LightingSelectedLight> g_Selected;
CUtlVector<LocalLight_t> g_Locals;
CUtlVector<LocalLight_t> g_Dynamic;
// Page owners below this bit index g_Locals. Editor lights use the bit plus a g_Dynamic index.
static const int kDynamicOwnerBit=0x40000000;
LocalLight_t &LightByOwner( int owner )
{
	if ( owner & kDynamicOwnerBit ) return g_Dynamic[owner & ~kDynamicOwnerBit];
	return g_Locals[owner];
}

// §8: BSP entity provenance per g_State.lights record, parsed once at admission from engine->GetMapEntitiesString()
// through ShadowMapLightDisk::sourceEntity (BSP block index, worldspawn 0; never a network entindex).
enum MapLightClass_t { MAPLIGHT_UNKNOWN=0, MAPLIGHT_LIGHT, MAPLIGHT_SPOT, MAPLIGHT_ENVIRONMENT };
struct MapLightEntity_t { MapLightClass_t classname; int volumetric; }; // volumetric: -1 absent, 0 explicit off, 1 explicit on
CUtlVector<MapLightEntity_t> g_LightEntities;
// §9: live fake spotlight beams: networked point_spotlight beams (C_Beam::OnDataChanged) and the client beams that
// beam_spotlight creates (C_BeamSpotLight::CreateBeam); classname is the owner's hspot::BeamClass.
struct SpotlightBeam_t { CHandle<C_Beam> beam; uint32 classname; };
CUtlVector<SpotlightBeam_t> g_SpotlightBeams;
// §9: the map's baked .hspot records (vrad_restir pairs beams with light_spots at compile time); empty without the
// member. g_BakedLightToLocal maps a manifest selected-light index to its g_Locals index (-1 for the sun).
CUtlVector<uint8> g_SpotlightBeamBytes;
const hspot::Beam *g_BakedBeams=NULL;
uint32 g_BakedBeamCount=0;
CUtlVector<int> g_BakedLightToLocal;
// §9: beam -> g_Locals index and baked record for the current main-volume scope; many beams may share one light.
struct SpotlightPair_t { CHandle<C_Beam> beam; int light, record; };
CUtlVector<SpotlightPair_t> g_SpotlightPairs;
// True between ShadowMapsDX12_BeginVolumetrics/EndVolumetrics (the client's enabled main-volume scope).
bool g_VolumeScope=false;

CUtlVector<LocalPage_t> g_Pages;
CUtlVector<SparePage_t> g_PageSpares;
int g_Sun = -1;
uint32 g_SelectionFrame=0xffffffffu, g_FramePromotions=0, g_FrameDemotions=0;
bool g_FrameShadowsEnabled=true;
// Failure resolution. A failed receiver view (its CPU build, or the backend's check of its packet) only costs that view
// its realtime lights: its draws take the backend's neutral packet. Main views failing kViewFailureLimit frames in a row
// suspend realtime shadows for the map (views stay unshadowed, lit by the selected lights). A map-level failure keeps
// the map on its own lighting; only a REJECTED native bridge disconnects.
static const int kViewFailureLimit=3;
bool g_BuildingView=false, g_ViewFailed=false, g_ShadowsSuspended=false, g_TransmitWarned=false;
int g_FailedMainViews=0;
char g_ViewError[256]="";
CShadowCameraPvs g_CameraPvs;
// Sun sky clip (shadow_sky_clip.hlsli): the map's sky faces, read once at admission, keyed by sealed region
// (areas joined through their area portals) so a 3D-skybox room's sky never clips the main map. The entry
// subset (faces the sun ray crosses INTO playable space) is selected for the admitted sun travel.
struct SunSkyLeaf_t { short area; unsigned short firstFace, faceCount; bool solid; };
struct SunSkyFace_t { Vector normal; int firstVertex, vertexCount, region; };
struct SunSkyMesh_t
{
	SunSkyMesh_t() : travelValid(false) {}
	CUtlVector<SunSkyLeaf_t> leaves;
	CUtlVector<int> areaRegions;		// union-find root per area; area 0 is void
	CUtlVector<SunSkyFace_t> faces;		// model-0 SURF_SKY faces, polygon order
	CUtlVector<Vector> vertices;
	CUtlVector<int> entryFaces;			// faces with dot(normal, travel) > 0
	Vector travel;
	bool travelValid;
	void Clear() { leaves.Purge(); areaRegions.Purge(); faces.Purge(); vertices.Purge(); entryFaces.Purge(); travelValid=false; }
	int Region( int area ) const
	{
		if ( area<=0 || area>=areaRegions.Count() ) return -1;
		while ( areaRegions[area]!=area ) area=areaRegions[area];
		return area;
	}
};
SunSkyMesh_t g_SunSky;
DX12ShadowTarget_t g_SunSkyTarget = 0;
const float kSunSkyClipBiasUnits = 2.0f; // world units a caster may sit on the sun side of its sky entry before it is clipped
const int kSunSkyClipOff = -2;			// sunSkyRegion while r_shadowmap_sky_clip is 0 (-1 = unknown region, every entry face)
CUtlVector<float> g_FreeSlotSeconds;
bool g_HaveSelectionView=false;
Vector g_LastSelectionOrigin;
CUtlVector<ShadowLightRank_t> g_LightRanks;
ShadowMapClientMapState g_State;
uint32 g_MapCounter = 0;
char g_MapName[MAX_PATH] = "";

uint32 g_DepthFrame = 0xffffffffu, g_FrameDepthRenders = 0;
uint64 g_FrameDepthCopyPixels = 0;
// LOCAL atlas COW only, not the four 2048-square sun cascade restores.
uint32 g_PageCopyFrame = 0xffffffffu, g_FramePageCopies = 0;
uint32 FramePageCopies() { return g_PageCopyFrame==g_DepthFrame ? g_FramePageCopies : 0; }
uint32 g_FrameRigidLayerRebuilds=0;
ShadowFrameViewStats_t g_FrameViewStats[SHADOWMAP_VIEW_VIEWMODEL+1]={};
CUtlVector<ShadowRigidEvent_t> g_FrameRigidEvents;
CUtlVector<EHANDLE> g_SpawnedRenderables;

class CShadowMapFixtureRenderable : public C_BaseAnimating
{
public:
	CShadowMapFixtureRenderable()
	{
		EnableDynamicModels();
		SetPlaybackRate( 0 );
	}
};

void DestroySpawnedRenderables()
{
	if ( !g_SpawnedRenderables.Count() )
		return;

	int destroyed = 0;
	for ( int i = 0; i < g_SpawnedRenderables.Count(); ++i )
	{
		C_BaseEntity *entity = g_SpawnedRenderables[i].Get();
		if ( entity )
		{
			entity->Release();
			++destroyed;
		}
	}
	g_SpawnedRenderables.Purge();
	Msg( "ShadowMapSpawnRenderables: destroyed=%d\n", destroyed );
}

void ResetMapState()
{
	g_State.mapGeneration=0; g_State.featureMap=false; g_State.runtimeActive=false; g_State.failed=false;
	g_State.nativeMapGeneration=0;
	g_State.selectedMode=SHADOWMAP_MODE_LDR; g_State.error[0]='\0';
	// Invalidate every borrowed sidecar view before reusing its backing bytes.
	g_State.lights=NULL; g_State.lightCount=0; g_State.sunLightIndex=-1; g_LightEntities.RemoveAll();
	memset(&g_State.manifest,0,sizeof(g_State.manifest)); g_State.rshdBytes.RemoveAll();
	g_BakedBeams=NULL; g_BakedBeamCount=0; g_SpotlightBeamBytes.RemoveAll(); g_BakedLightToLocal.RemoveAll();
	g_CameraPvs.Clear(); g_SunSky.Clear(); g_CasterSkyRegions.Purge(); g_DetailLeafSkyRegions.Purge(); g_FreeSlotSeconds.Purge();
	g_SkyRegionSlots.Purge();
	g_State.worldMins.Init(); g_State.worldMaxs.Init();
	g_RequestedResLevel=-1;
	g_ViewFailed=false; g_ShadowsSuspended=false; g_TransmitWarned=false; g_FailedMainViews=0; g_ViewError[0]='\0';
}

class CShadowViewData;
CUtlVector<CShadowViewData *> g_ViewPool, g_ViewStack, g_PendingViews;
int g_OrdinaryAutoexecFrames = 0;
CShadowViewData *g_LastMain = NULL;
ShadowStats_t g_LastStats = {};

bool HighresRejected()
{
	if ( !g_Highres ) return false;
	DX12HighresMapStatus native={};
	g_Highres->GetStatus(native,NULL,0);
	return native.state==DX12_HIGHRES_REJECTED;
}

// The map continues on its own lighting: enhanced lighting off in the backend, the lighting map unloaded (its failed
// status would otherwise block presentation), and no client runtime. g_State.error keeps the reason for r_shadowmap_stats.
void FallBackToNativeLighting()
{
	Warning( "Shadowmaps: %s continues with its own lighting\n", g_MapName[0] ? g_MapName : "the map" );
	if ( g_Highres ) g_Highres->DisableMap( g_Error );
	if ( g_Lighting )
	{
		g_Lighting->SetReceiverFeatureGeneration(0);
		if ( g_MapGeneration ) g_Lighting->UnloadMap(g_MapGeneration);
	}
	g_MapGeneration=0; g_State.mapGeneration=0;
	g_Admitted=false; g_State.runtimeActive=false;
	g_Error[0]='\0';
}

bool FailView( const char *error )
{
	if ( !g_ViewFailed ) V_strncpy( g_ViewError, error && *error ? error : SHADOWMAP_ERR_RESIDENCY, sizeof(g_ViewError) );
	g_ViewFailed=true;
	return false;
}
// Shadow work of the current receiver view stops on a map-level error or on this view's own failure.
bool ShadowWorkFailed()
{
	return g_Error[0] || g_ViewFailed;
}

// A failed view resolves itself (the next frame rebuilds it); repeated main-view failures suspend realtime shadows.
void NoteViewFailure( const char *error, bool mainView )
{
	static double lastWarning=-1.0;
	const double now=Plat_FloatTime();
	if ( lastWarning<0.0 || now-lastWarning>5.0 )
	{
		Warning( "Shadowmaps: view skipped its realtime lights this frame: %s\n", error );
		lastWarning=now;
	}
	if ( !mainView || g_ShadowsSuspended ) return;
	if ( ++g_FailedMainViews>=kViewFailureLimit )
	{
		g_ShadowsSuspended=true;
		Warning( "Shadowmaps: realtime shadows suspended on %s after %d failed frames (%s); enhanced lighting stays\n",
			g_MapName, g_FailedMainViews, error );
	}
}

bool Fail( const char *error, char *dst = NULL, int bytes = 0 )
{
	if ( !dst && g_BuildingView ) return FailView( error );
	V_strncpy( g_Error, error && *error ? error : SHADOWMAP_ERR_RESIDENCY, sizeof(g_Error) );
	g_Admitted = false;
	g_State.failed=g_State.featureMap; g_State.runtimeActive=false;
	V_strncpy(g_State.error,g_Error,sizeof(g_State.error));
	if ( dst && bytes > 0 ) V_strncpy( dst, g_Error, bytes );
	Warning( "%s\n", g_Error );
	// Admission failures are resolved by ShadowMapsDX12_LevelInitPreEntity. A runtime failure keeps the map on its own
	// lighting; only a rejected native bridge (the engine is not what the hooks expect) disconnects.
	if ( !dst && !g_ClientLevelShutdown )
	{
		if ( HighresRejected() ) engine->ClientCmd_Unrestricted("disconnect\n");
		else FallBackToNativeLighting();
	}
	return false;
}

void ResolveLightingInterface()
{
	CreateInterfaceFn factory=Sys_GetFactory("shaderapidx12");
	g_Lighting=factory?static_cast<IShaderAPIDX12Lighting *>(factory(SHADERAPIDX12_LIGHTING_INTERFACE_VERSION,NULL)):NULL;
	g_Highres=factory?static_cast<IShaderAPIDX12HighresLightmaps *>(factory(SHADERAPIDX12_HIGHRES_INTERFACE_VERSION,NULL)):NULL;
	g_ShaderAPIDX12=factory?static_cast<IShaderAPIDX12 *>(factory(SHADERAPIDX12_INTERFACE_VERSION,NULL)):NULL;
}

// Re-snapshots every loaded material without touching VMT variables or native geometry (ReloadMaterials would release/restore).
void RefreshAllPrecachedMaterials()
{
	for ( MaterialHandle_t h=materials->FirstMaterial(); h!=materials->InvalidMaterial(); h=materials->NextMaterial(h) )
	{
		IMaterial *material=materials->GetMaterial(h);
		if ( material && material->IsPrecached() ) material->RefreshPreservingMaterialVars();
	}
}

void ShadowMapReleaseFunc()
{
	if ( !ThreadInMainThread() ) Error("Shadowmaps: material release callback left the main thread\n");
	if ( g_ClientLevelShutdown || !g_State.runtimeActive || g_Error[0] ) return;
	// Do not touch targets or enqueue scopes while the material system owns its
	// release transaction. Its native callback has already invalidated the atlas.
	g_DeviceResetPending=true; g_DeviceRestoreComplete=false;
}

void ShadowMapRestoreFunc( int )
{
	if ( !ThreadInMainThread() ) Error("Shadowmaps: material restore callback left the main thread\n");
	if ( g_ClientLevelShutdown || !g_State.runtimeActive || g_Error[0] ) return;
	// Registration follows native domain admission, hence the certified forward
	// dispatcher reaches us after both engine and native bridge restoration.
	// Only latch here: ReloadMaterials/readmission must not reenter that lock.
	g_DeviceResetPending=true; g_DeviceRestoreComplete=true;
}

void RegisterDeviceCallbacks()
{
	if ( g_DeviceCallbacksRegistered ) return;
	materials->AddReleaseFunc(ShadowMapReleaseFunc);
	materials->AddRestoreFunc(ShadowMapRestoreFunc);
	g_DeviceCallbacksRegistered=true;
}


struct CShadowBspFile
{
	CShadowBspFile( const char *path ) : handle(g_pFullFileSystem->Open(path,"rb","GAME")), bytes(0)
	{ if ( handle!=FILESYSTEM_INVALID_HANDLE ) bytes=g_pFullFileSystem->Size(handle); }
	~CShadowBspFile() { if ( handle!=FILESYSTEM_INVALID_HANDLE ) g_pFullFileSystem->Close(handle); }
	FileHandle_t handle;
	uint32 bytes;
};

bool ReadBspBytes( void *context, uint32 offset, uint32 bytes, void *out )
{
	CShadowBspFile &file=*static_cast<CShadowBspFile *>(context);
	if ( file.handle==FILESYSTEM_INVALID_HANDLE || offset>INT_MAX || bytes>INT_MAX || (uint64)offset+bytes>file.bytes ) return false;
	g_pFullFileSystem->Seek(file.handle,(int)offset,FILESYSTEM_SEEK_HEAD);
	return g_pFullFileSystem->Read(out,(int)bytes,file.handle)==(int)bytes;
}

template<class T>
bool ReadShadowPvsLump( CShadowBspFile &file, const ShadowMapBspLumpInfo &lump, int maximum, CUtlVector<T> &out )
{
	if ( lump.uncompressedSize || lump.filelen%sizeof(T) || lump.filelen/sizeof(T)>(uint32)maximum ) return false;
	out.SetCount(lump.filelen/sizeof(T));
	return !lump.filelen || ReadBspBytes(&file,lump.fileofs,lump.filelen,out.Base());
}

template<class T>
void UnpackLeaves( const CUtlVector<T> &records )
{
	g_CameraPvs.leafClusters.SetCount(records.Count()); g_SunSky.leaves.SetCount(records.Count());
	for ( int i=0;i<records.Count();++i )
	{
		g_CameraPvs.leafClusters[i]=records[i].cluster;
		SunSkyLeaf_t &leaf=g_SunSky.leaves[i];
		leaf.area=records[i].area; leaf.firstFace=records[i].firstleafface; leaf.faceCount=records[i].numleaffaces;
		leaf.solid=(records[i].contents&CONTENTS_SOLID)!=0;
	}
}
bool ReadCameraPvs( CShadowBspFile &file, const ShadowMapBspLumpInfo *lumps )
{
	if ( lumps[LUMP_PLANES].version || lumps[LUMP_NODES].version || lumps[LUMP_VISIBILITY].version ||
		!ReadShadowPvsLump(file,lumps[LUMP_PLANES],MAX_MAP_PLANES,g_CameraPvs.planes) ||
		!ReadShadowPvsLump(file,lumps[LUMP_NODES],MAX_MAP_NODES,g_CameraPvs.nodes) ||
		!ReadShadowPvsLump(file,lumps[LUMP_VISIBILITY],MAX_MAP_VISIBILITY,g_CameraPvs.visibility) ) return false;
	const ShadowMapBspLumpInfo &leaves=lumps[LUMP_LEAFS];
	if ( leaves.version==0 )
	{
		CUtlVector<dleaf_version_0_t> records;
		if ( !ReadShadowPvsLump(file,leaves,MAX_MAP_LEAFS,records) ) return false;
		UnpackLeaves(records);
	}
	else if ( leaves.version==LUMP_LEAFS_VERSION )
	{
		CUtlVector<dleaf_t> records;
		if ( !ReadShadowPvsLump(file,leaves,MAX_MAP_LEAFS,records) ) return false;
		UnpackLeaves(records);
	}
	else return false;
	return g_CameraPvs.Validate();
}

// After ReadCameraPvs. Every model-0 SURF_SKY face as a polygon with its front normal (vbsp stores the face's own
// plane, already oriented toward the empty side; dface_t::side only records the node side) and the sealed region of
// the non-solid leaves that reference it (-1: none). Malformed references fail admission like the PVS.
bool ReadSunSkyFaces( CShadowBspFile &file, const ShadowMapBspLumpInfo *lumps )
{
	CUtlVector<dmodel_t> models; CUtlVector<dface_t> faces; CUtlVector<texinfo_t> texinfos;
	CUtlVector<int> surfedges; CUtlVector<dedge_t> edges; CUtlVector<dvertex_t> vertexes;
	CUtlVector<unsigned short> leafFaces; CUtlVector<darea_t> areas; CUtlVector<dareaportal_t> portals;
	if ( lumps[LUMP_MODELS].version || lumps[LUMP_FACES].version>1 || lumps[LUMP_TEXINFO].version || lumps[LUMP_SURFEDGES].version ||
		lumps[LUMP_EDGES].version || lumps[LUMP_VERTEXES].version || lumps[LUMP_LEAFFACES].version || lumps[LUMP_AREAS].version || lumps[LUMP_AREAPORTALS].version ||
		!ReadShadowPvsLump(file,lumps[LUMP_MODELS],MAX_MAP_MODELS,models) || !models.Count() ||
		!ReadShadowPvsLump(file,lumps[LUMP_FACES],MAX_MAP_FACES,faces) || !ReadShadowPvsLump(file,lumps[LUMP_TEXINFO],MAX_MAP_TEXINFO,texinfos) ||
		!ReadShadowPvsLump(file,lumps[LUMP_SURFEDGES],MAX_MAP_SURFEDGES,surfedges) || !ReadShadowPvsLump(file,lumps[LUMP_EDGES],MAX_MAP_EDGES,edges) ||
		!ReadShadowPvsLump(file,lumps[LUMP_VERTEXES],MAX_MAP_VERTS,vertexes) || !ReadShadowPvsLump(file,lumps[LUMP_LEAFFACES],MAX_MAP_LEAFFACES,leafFaces) ||
		!ReadShadowPvsLump(file,lumps[LUMP_AREAS],MAX_MAP_AREAS,areas) || !ReadShadowPvsLump(file,lumps[LUMP_AREAPORTALS],MAX_MAP_AREAPORTALS,portals) ) return false;
	const dmodel_t &world=models[0];
	if ( world.firstface<0 || world.numfaces<0 || world.firstface>faces.Count()-world.numfaces ) return false;
	CUtlVector<int> skyIndex; skyIndex.SetCount(faces.Count());
	for ( int i=0;i<faces.Count();++i ) skyIndex[i]=-1;
	for ( int f=world.firstface;f<world.firstface+world.numfaces;++f )
	{
		const dface_t &face=faces[f];
		if ( face.texinfo<0 || face.texinfo>=texinfos.Count() || !(texinfos[face.texinfo].flags&SURF_SKY) ) continue;
		if ( face.planenum>=g_CameraPvs.planes.Count() || face.numedges<3 || face.firstedge<0 || face.firstedge>surfedges.Count()-face.numedges ) return false;
		SunSkyFace_t sky;
		sky.normal=g_CameraPvs.planes[face.planenum].normal;
		sky.firstVertex=g_SunSky.vertices.Count(); sky.vertexCount=face.numedges; sky.region=-1;
		for ( int e=0;e<face.numedges;++e )
		{
			const int surfedge=surfedges[face.firstedge+e];
			if ( surfedge==INT_MIN ) return false;
			const int edgeIndex=surfedge<0?-surfedge:surfedge;
			if ( edgeIndex>=edges.Count() ) return false;
			const unsigned short v=edges[edgeIndex].v[surfedge<0?1:0];
			if ( v>=vertexes.Count() ) return false;
			g_SunSky.vertices.AddToTail(vertexes[v].point);
		}
		skyIndex[f]=g_SunSky.faces.AddToTail(sky);
	}
	g_SunSky.areaRegions.SetCount(areas.Count());
	for ( int a=0;a<areas.Count();++a ) g_SunSky.areaRegions[a]=a;
	for ( int a=1;a<areas.Count();++a )
	{
		const darea_t &area=areas[a];
		if ( area.numareaportals<0 || area.firstareaportal<0 || area.firstareaportal>portals.Count()-area.numareaportals ) return false;
		for ( int p=area.firstareaportal;p<area.firstareaportal+area.numareaportals;++p )
		{
			const int other=portals[p].otherarea;
			if ( other<=0 || other>=areas.Count() ) continue;
			const int rootA=g_SunSky.Region(a), rootB=g_SunSky.Region(other);
			if ( rootA!=rootB ) g_SunSky.areaRegions[rootB]=rootA;
		}
	}
	for ( int l=0;l<g_SunSky.leaves.Count();++l )
	{
		const SunSkyLeaf_t &leaf=g_SunSky.leaves[l];
		if ( leaf.solid || leaf.area<=0 ) continue;
		if ( leaf.firstFace>leafFaces.Count()-leaf.faceCount ) return false;
		for ( int k=leaf.firstFace;k<leaf.firstFace+leaf.faceCount;++k )
		{
			if ( leafFaces[k]>=faces.Count() ) return false;
			const int sky=skyIndex[leafFaces[k]];
			if ( sky>=0 && g_SunSky.faces[sky].region<0 ) g_SunSky.faces[sky].region=g_SunSky.Region(leaf.area);
		}
	}
	return true;
}

void SelectSunSkyEntryFaces( const Vector &travel )
{
	if ( g_SunSky.travelValid && g_SunSky.travel==travel ) return;
	g_SunSky.travel=travel; g_SunSky.travelValid=true; g_SunSky.entryFaces.RemoveAll();
	for ( int f=0;f<g_SunSky.faces.Count();++f )
		if ( DotProduct(g_SunSky.faces[f].normal,travel)>0 ) g_SunSky.entryFaces.AddToTail(f);
}

// Sealed region of the leaf containing a point through the camera PVS tree; -1 in solid, void or without areas.
int SunSkyRegionForPoint( const Vector &point )
{
	if ( !g_CameraPvs.nodes.Count() || !point.IsValid() ) return -1;
	int node=0;
	while ( node>=0 )
	{
		const dplane_t &plane=g_CameraPvs.planes[g_CameraPvs.nodes[node].planenum];
		node=g_CameraPvs.nodes[node].children[DotProduct(point,plane.normal)-plane.dist>=0 ? 0 : 1];
	}
	const SunSkyLeaf_t &leaf=g_SunSky.leaves[-1-node];
	return leaf.solid ? -1 : g_SunSky.Region(leaf.area);
}
int CasterSkyIndex( IClientRenderable *renderable, bool create )
{
	const ClientRenderHandle_t handle=renderable->RenderHandle();
	const bool registered=handle!=INVALID_CLIENT_RENDER_HANDLE && handle!=DETAIL_PROP_RENDER_HANDLE;
	if ( registered && handle<g_SkyRegionSlots.Count() )
	{
		int i=g_SkyRegionSlots[handle].index;
		if ( i>=0 && g_CasterSkyRegions.IsValidIndex(i) && g_CasterSkyRegions.Key(i)==renderable ) return i;
	}
	int i=g_CasterSkyRegions.Find(renderable);
	if ( create && i==g_CasterSkyRegions.InvalidIndex() ) i=g_CasterSkyRegions.Insert(renderable);
	if ( registered && i!=g_CasterSkyRegions.InvalidIndex() )
	{
		if ( handle>=g_SkyRegionSlots.Count() ) g_SkyRegionSlots.SetCountNonDestructively(handle+1);
		g_SkyRegionSlots[handle].index=i;
	}
	return i;
}

int CacheCasterSkyRegion( IClientRenderable *renderable, const Vector &origin )
{
	if ( !renderable || !origin.IsValid() ) return -1;
	int index = CasterSkyIndex(renderable,true);
	CasterSkyRegion_t &cached = g_CasterSkyRegions[index];
	if ( cached.mapCounter != g_MapCounter || cached.origin != origin )
	{
		cached.origin = origin;
		cached.mapCounter = g_MapCounter;
		cached.region = SunSkyRegionForPoint( origin );
	}
	return cached.region;
}

// §9: reads the optional stored maps/<map>.hspot member of the .light pak (named after the manifest's .hlight) into
// g_SpotlightBeamBytes; admission validates it against the selected lights. Absent: no baked beam replacement.
bool ReadSpotlightBeamMember( CShadowBspFile &light, const ShadowMapBspLumpInfo &pak )
{
	g_SpotlightBeamBytes.RemoveAll();
	if ( !pak.filelen ) return true;
	char name[sizeof(g_State.manifest.header->assetPath)];
	V_strncpy(name,g_State.manifest.header->assetPath,sizeof(name));
	V_StripExtension(name,name,sizeof(name)); V_strncat(name,".hspot",sizeof(name),COPY_ALL_CHARACTERS);
	const uint32 nameBytes=(uint32)V_strlen(name);
	ZIP_EndOfCentralDirRecord end={}; bool compatible=true;
	if ( !hlight::LocatePakDirectory(ReadBspBytes,&light,pak,end,compatible) ) return false;
	CUtlVector<uint8> directory; directory.SetCount((int)end.centralDirectorySize);
	if ( directory.Count() && !ReadBspBytes(&light,pak.fileofs+end.startOfCentralDirOffset,end.centralDirectorySize,directory.Base()) ) return false;
	uint32 cursor=0;
	for ( uint32 i=0;i<end.nCentralDirectoryEntries_Total;++i )
	{
		ZIP_FileHeader entry;
		if ( sizeof(entry)>end.centralDirectorySize-cursor ) return false;
		memcpy(&entry,directory.Base()+cursor,sizeof(entry)); cursor+=sizeof(entry);
		if ( entry.signature!=PKID(1,2) || entry.diskNumberStart ) return false;
		const uint32 span=entry.fileNameLength+(compatible ? uint32(entry.extraFieldLength)+entry.fileCommentLength : 0);
		if ( span>end.centralDirectorySize-cursor ) return false;
		if ( entry.fileNameLength==nameBytes && !V_strnicmp((const char *)directory.Base()+cursor,name,(int)nameBytes) )
		{
			// Stored only, never repeated, small.
			if ( g_SpotlightBeamBytes.Count() || entry.compressionMethod!=0 || entry.compressedSize!=entry.uncompressedSize ||
				!entry.uncompressedSize || entry.uncompressedSize>(1u<<20) ) return false;
			const uint64 data=uint64(entry.relativeOffsetOfLocalHeader)+sizeof(ZIP_LocalFileHeader)+entry.fileNameLength+entry.extraFieldLength;
			if ( data+entry.compressedSize>pak.filelen ) return false;
			g_SpotlightBeamBytes.SetCount((int)entry.uncompressedSize);
			if ( !ReadBspBytes(&light,uint32(pak.fileofs+data),entry.uncompressedSize,g_SpotlightBeamBytes.Base()) ) return false;
		}
		cursor+=span;
	}
	return true;
}

bool ReadMapMetadata( const char *mapName, char *error, int errorBytes )
{
	char name[MAX_PATH],path[MAX_PATH],lightPath[MAX_PATH];
	V_strncpy(name,mapName && *mapName ? mapName : engine->GetLevelName(),sizeof(name));
	V_FixSlashes(name,'/'); V_StripExtension(name,name,sizeof(name));
	if ( !V_strnicmp(name,"maps/",5) ) V_snprintf(path,sizeof(path),"%s.bsp",name);
	else V_snprintf(path,sizeof(path),"maps/%s.bsp",name);
	if ( !g_pFullFileSystem || !hlight::SidecarPath(name,lightPath,sizeof(lightPath)) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA,error,errorBytes);
	// The enhanced lighting of a map is its maps/<name>.light; without one the map runs on its own lighting.
	g_State.featureMap=g_pFullFileSystem->FileExists(lightPath,"GAME");
	if ( !g_State.featureMap ) return true;
	CShadowBspFile light(lightPath);
	ShadowMapBspLumpInfo lightLumps[HEADER_LUMPS];
	uint32 offset,bytes,version,flags; bool compressed;
	if ( !ShadowMap_ReadBspDirectory(ReadBspBytes,&light,lightLumps,offset,bytes,version,compressed,flags) || compressed || !bytes ||
		bytes>hlight::kMaxFileBytes || (uint64)offset+bytes>light.bytes ) return Fail(SHADOWMAP_ERR_INVALID_METADATA ": unreadable .light manifest",error,errorBytes);
	if ( version!=hlight::kManifestVersion )
		return Fail(SHADOWMAP_ERR_INVALID_METADATA ": outdated .light; rebake with -restir_shadowmaps",error,errorBytes);
	g_State.rshdBytes.SetCount(int(bytes));
	if ( !ReadBspBytes(&light,offset,bytes,g_State.rshdBytes.Base()) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA,error,errorBytes);
	char reason[256]={0};
	if ( !hlight::ValidateManifest(g_State.rshdBytes.Base(),bytes,flags,g_State.manifest,reason,sizeof(reason)) )
		return Fail(reason,error,errorBytes);
	if ( !ReadSpotlightBeamMember(light,lightLumps[LUMP_PAKFILE]) )
		return Fail(SHADOWMAP_ERR_INVALID_METADATA ": unreadable .hspot member; rebake with -restir_shadowmaps",error,errorBytes);
	CShadowBspFile file(path);
	ShadowMapBspLumpInfo lumps[HEADER_LUMPS];
	uint32 mapOffset,mapBytes,mapVersion,mapFlags; bool mapCompressed;
	if ( !ShadowMap_ReadBspDirectory(ReadBspBytes,&file,lumps,mapOffset,mapBytes,mapVersion,mapCompressed,mapFlags) )
		return Fail(SHADOWMAP_ERR_INVALID_METADATA ": unreadable BSP directory",error,errorBytes);
	int modelIndex=modelinfo->GetModelIndex(path);
	const model_t *world=modelIndex>=0 ? modelinfo->GetModel(modelIndex) : NULL;
	if ( !world || modelinfo->GetModelType(world)!=mod_brush ) return Fail(SHADOWMAP_ERR_INVALID_METADATA,error,errorBytes);
	modelinfo->GetModelBounds(world,g_State.worldMins,g_State.worldMaxs);
	if ( !ReadCameraPvs(file,lumps) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA ": malformed camera PVS/tree",error,errorBytes);
	if ( !ReadSunSkyFaces(file,lumps) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA ": malformed sky faces/areas",error,errorBytes);
	return true;
}
void DestroyTarget( DX12ShadowTarget_t &target )
{
	if ( target && g_Lighting ) g_Lighting->DestroyShadowDepthTarget( target );
	target = 0;
}
void CopyMatrix( const VMatrix &matrix, float out[16] ) { memcpy( out, &matrix[0][0], 16*sizeof(float) ); }
inline void CopyVector3( const Vector &source, float *destination )
{
	destination[0]=source.x; destination[1]=source.y; destination[2]=source.z;
}
Vector BoxCorner( const Vector &mins, const Vector &maxs, int index )
{
	return Vector( index&1 ? maxs.x : mins.x, index&2 ? maxs.y : mins.y, index&4 ? maxs.z : mins.z );
}
void AddBounds( Vector &mins, Vector &maxs, const Vector &lo, const Vector &hi )
{
	VectorMin( mins,lo,mins ); VectorMax( maxs,hi,maxs );
}
Vector Unproject( const VMatrix &inverse, float x, float y, float z )
{
	float w = inverse[3][0]*x+inverse[3][1]*y+inverse[3][2]*z+inverse[3][3];
	return Vector( (inverse[0][0]*x+inverse[0][1]*y+inverse[0][2]*z+inverse[0][3])/w,
		(inverse[1][0]*x+inverse[1][1]*y+inverse[1][2]*z+inverse[1][3])/w,
		(inverse[2][0]*x+inverse[2][1]*y+inverse[2][2]*z+inverse[2][3])/w );
}
bool ExtractVolume( const VMatrix &clip, ShadowCasterVolume_t &volume, const VMatrix *clipToWorld = NULL, Vector *corners = NULL )
{
	volume.m_nPlaneCount = 6;
	for ( int p=0;p<6;++p )
	{
		int axis=p/2; float sign=(p&1)?-1.0f:1.0f;
		float row[4];
		for ( int j=0;j<4;++j )
		{
			row[j] = p==4 ? clip[2][j] : clip[3][j]+sign*clip[axis][j];
			if ( !ShadowMap_IsFiniteFloat(row[j]) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA);
		}
		Vector n(row[0],row[1],row[2]); float length=VectorNormalize(n);
		if ( !(length>0) || !ShadowMap_IsFiniteFloat(length) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA);
		volume.m_Planes[p].m_Normal=n; volume.m_Planes[p].m_Dist=-row[3]/length;
		if ( !volume.m_Planes[p].m_Normal.IsValid() || !ShadowMap_IsFiniteFloat(volume.m_Planes[p].m_Dist) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA);
	}
	VMatrix inverse;
	if ( !clipToWorld )
	{
		if ( !MatrixInverseGeneral(clip,inverse) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA);
		clipToWorld = &inverse;
	}
	volume.m_vecMins.Init(FLT_MAX,FLT_MAX,FLT_MAX); volume.m_vecMaxs.Init(-FLT_MAX,-FLT_MAX,-FLT_MAX);
	for ( int i=0;i<8;++i )
	{
		Vector v=Unproject(*clipToWorld,i&1?1:-1,i&2?1:-1,i&4?1:0);
		if ( !v.IsValid() ) return Fail(SHADOWMAP_ERR_INVALID_METADATA);
		if ( corners ) corners[i]=v;
		AddBounds(volume.m_vecMins,volume.m_vecMaxs,v,v);
	}
	return true;
}
ShadowCasterVolume_t CasterVolume( const ShadowMapInfluenceVolume_t &v )
{
	ShadowCasterVolume_t out;
	out.m_vecMins=v.mins; out.m_vecMaxs=v.maxs; out.m_nPlaneCount=v.planeCount;
	memcpy(out.m_Planes,v.planes,sizeof(out.m_Planes)); return out;
}
bool BoxInVolume( const ShadowCasterVolume_t &volume, const Vector &mins, const Vector &maxs )
{
	for ( int a=0;a<3;++a ) if ( mins[a]>volume.m_vecMaxs[a] || maxs[a]<volume.m_vecMins[a] ) return false;
	for ( int p=0;p<volume.m_nPlaneCount;++p )
	{
		const Vector &n=volume.m_Planes[p].m_Normal;
		Vector support(n.x>=0?maxs.x:mins.x,n.y>=0?maxs.y:mins.y,n.z>=0?maxs.z:mins.z);
		if ( DotProduct(n,support)<volume.m_Planes[p].m_Dist ) return false;
	}
	return true;
}

struct ProjectedSkyMesh_t
{
	uint32 map = 0;
	int region = -1;
	Vector travel;
	float matrix[16];
	CUtlVector<float> positions;
};

// Backend calls copy arrays/acquire replay and GPU leases immediately. CPU pool
// entries remain immutable until GetStatus says their EndView replay completed.
// Poll only on the main thread: NEVER enqueue a client-DLL callback/functor.
class CShadowViewData : public CRefCounted<>
{
public:
	CShadowViewData() : active(false), lastUsedFrame(0xffffffffu), hasDetails(false), shadowsEnabled(true), receiverMaxDepth(FLT_MAX), drawCandidateFirst(-1), drawCandidateCount(0), sunSkyRegion(-1)
	{ memset(&packet,0,sizeof(packet)); }
	~CShadowViewData()
	{
		ReleaseLeases();
	}
	bool Idle() const { return !active && GetRefCount()==1; }
	bool Lease( DX12ShadowTarget_t target )
	{
		VPROF_BUDGET( "ShadowMapsDX12::LeaseTarget", "Shadowmaps" );
		if ( !target ) return true;
		for ( int i=0;i<leasedTargets.Count();++i ) if ( leasedTargets[i]==target ) return true;
		IRefCounted *lease=g_Lighting->RetainShadowDepthTarget(target);
		if ( !lease ) return false;
		leasedTargets.AddToTail(target); leases.AddToTail(lease); return true;
	}
	void ReleaseLeases()
	{
		VPROF_BUDGET( "ShadowMapsDX12::ReleaseTargetLeases", "Shadowmaps" );
		for ( int i=0;i<leases.Count();++i ) leases[i]->Release();
		leases.RemoveAll(); leasedTargets.RemoveAll();
	}
	void Prepare()
	{
		active=true; ReleaseLeases();
		memset(&packet,0,sizeof(packet)); memset(&stats,0,sizeof(stats));
		// Freeze one finite setting for every local-light face in this receiver packet.
		casterKeys.RemoveAll(); casterContent.RemoveAll();
		localShadowNear=r_shadowmap_local_near.GetFloat();
		localShadowNear=ShadowMap_IsFiniteFloat(localShadowNear) ? clamp(localShadowNear,0.1f,64.0f) : 16.0f;
		realtimeLocals.RemoveAll(); lightRanks.RemoveAll();
		lights.RemoveAll(); targets.RemoveAll(); ranges.RemoveAll(); indices.RemoveAll(); tileSpecular.RemoveAll(); rects.RemoveAll(); casters.RemoveAll(); volumes.RemoveAll(); relevant.RemoveAll();
		casterRanges.RemoveAll(); casterIndices.RemoveAll(); drawCandidateFirst=-1; drawCandidateCount=0;
		suppressedBeams.RemoveAll();
	}
	bool active;
	ShadowMapReceiverViewKind_t kind;
	uint32 lastUsedFrame;
	CViewSetup receiver;
	ShadowMapDetailOrientation_t detail;
	bool hasDetails;
	bool shadowsEnabled;
	bool staticSunOnly = false;	// Realtime shadows off: the sun samples only its static map (BuildSun).
	Vector detailMins,detailMaxs;
	float localShadowNear;
	float receiverMaxDepth; // Camera-forward distance bound of every receiver pixel (FLT_MAX: unbounded).
	DX12LightingViewPacket packet;
	ShadowStats_t stats;
	CUtlVector<RuntimeShadowLightGpu> lights;
	CUtlVector<DX12ShadowTarget_t> targets, leasedTargets;
	CUtlVector<IRefCounted *> leases;
	CUtlVector<uint32> ranges, indices, tileRunIndices, tileSpecular;
	CUtlVector<ShadowTileRect_t> rects;
	CUtlVector<ShadowMapSceneCaster_t> casters;
	CUtlVector<ShadowMapSceneCaster_t> selfCasters; // Viewmodel renderables; drawn only into its private charts (DrawViewModelChart).
	Vector selfReceiverMins, selfReceiverMaxs;		// World bounds of the viewmodel receivers (with selfCasters).
	CUtlVector<ShadowChartCaster_t> localFaceCasters;
	CUtlVector<int> dynamicFaceDrawOrder;
	ShadowFaceCandidates_t cubeFaces[6];
	CUtlVector<ShadowChartCaster_t> casterKeys;
	CUtlVector<unsigned char> casterContent;
	uint64 casterContentGeneration;
	CUtlVector<ShadowVolumeReport_t> volumes;
	CUtlVector<int> relevant;
	CUtlVector<unsigned char> realtimeLocals; // Indexed exactly like relevant/lights; frozen before depth work.
	CUtlVector<ShadowLightRank_t> lightRanks;
	CUtlVector<uint32> casterRanges;
	CUtlVector<int> casterIndices;
	CUtlVector<int> dynamicIndices, immutableIndices, lightImmutableIndices;
	const ShadowMapInfluenceVolume_t *cleanLight = NULL;
	Vector cleanLightOrigin;	// cleanLight's emitter: its housing fixture stays out of its clean depth (ShadowCasterHousesLight).
	bool cleanLightCollected = false;
	CUtlVector<int> sunDepthOutliers;
	int drawCandidateFirst, drawCandidateCount;
	CUtlVector<CHandle<C_Beam>> suppressedBeams; // §9 paired beams this main bracket replaces with the volume (empty for other kinds)
	SunCascadeFit_t cascadeFits[4];
	IDetailObjectSystem::ShadowReport_t detailReport;
	int sunSkyRegion;				// Receiver's sealed region for the sun sky clip (BuildSun).
	ProjectedSkyMesh_t skyMesh[5]; // Four cascades and the static sun.
	CUtlVector<int> viewModelCasters;	// Dynamic casters a viewmodel private chart redraws (DrawViewModelChart scratch).
};

float HybridNonnegativeSetting( const char *text, float fallback )
{
	char *end=NULL;
	const float value=(float)strtod(text,&end);
	return end!=text && end && !*end && ShadowMap_IsFiniteFloat(value) && value>=0 ? value : fallback;
}

int LightRankCompare( const ShadowLightRank_t *a, const ShadowLightRank_t *b )
{
	if ( a->score!=b->score ) return a->score>b->score ? -1 : 1;
	return a->lightId<b->lightId ? -1 : a->lightId>b->lightId ? 1 : 0;
}

void ReleaseBakedSlots();
bool LocalHasSlots( const LocalLight_t &local )
{
	for ( int f=0;f<local.faceCount;++f ) if ( local.page[f]>=0 ) return true;
	return false;
}

bool HybridCameraCut( const Vector &previous, const Vector &current )
{
	// Cuts are positional: rotation, FOV and projection mode must not clear hysteresis or restart an in-progress
	// handoff, even though a turn changes which lights the camera faces (those fade like any other exchange).
	return (current-previous).LengthSqr()>=256.0f*256.0f;
}

// Horizontal degrees added on each side of the main camera's FOV for residency: a light about to enter view is
// promoted (and its shadow faded in) before it reaches the screen edge during an ordinary turn.
static const float kSelectionFrustumPadDegrees=15.0f;
// A light whose influence reaches the padded view is faced when either its emitter or its one-time static spot
// aim point is inside that view. The aim point prevents a wall-mounted spotlight whose source is just outside the
// camera frustum from losing every chart slot to unrelated emitters that happen to be in front of the camera.
static const float kSelectionFacedPriority=1.0e6f;

bool SelectionFrustumVolume( const CViewSetup &setup, ShadowCasterVolume_t &volume )
{
	if ( setup.m_bOrtho || !(setup.fov>0) || setup.fov>=179.0f || !(setup.m_flAspectRatio>0) ) return false;
	CViewSetup padded=setup;
	padded.fov=MIN(setup.fov+2.0f*kSelectionFrustumPadDegrees,179.0f);
	VMatrix worldToView,projection,clip,worldToPixels;
	render->GetMatricesForView(padded,&worldToView,&projection,&clip,&worldToPixels);
	return ExtractVolume(clip,volume);
}
// A light whose finite influence never reaches the padded view frustum cannot shade a visible pixel: never resident.
bool LocalReachesView( const LocalLight_t &local, const ShadowCasterVolume_t *frustum )
{
	if ( !frustum || local.world.radius<=0 ) return true;
	return BoxInVolume(*frustum,local.influence.mins,local.influence.maxs) &&
		ShadowMapScene_VolumeIntersectsBox(local.influence,frustum->m_vecMins,frustum->m_vecMaxs);
}
// Static selected spotlights trace their axis once at map admission. A point spot can be outside the view while
// its first world blocker (the surface it actually illuminates) is inside it. Dynamic editor lights intentionally
// leave this invalid and retain emitter-only selection.
void BuildStaticSelectionAim( LocalLight_t &local )
{
	local.selectionAim=local.world.origin;
	local.selectionAimValid=false;
	if ( local.dynamic ) return;
	local.selectionAimValid=true;
	if ( local.world.type!=emit_spotlight ) return;
	Vector direction=local.world.normal;
	if ( !direction.IsValid() || VectorNormalize(direction)<=0 )
	{
		local.selectionAimValid=false;
		return;
	}
	float distance=local.world.radius;
	if ( !(distance>0) || !ShadowMap_IsFiniteFloat(distance) ) distance=4096.0f;
	Vector end=local.world.origin+direction*distance;
	trace_t trace;
	CTraceFilterWorldOnly filter;
	UTIL_TraceLine(local.world.origin,end,MASK_OPAQUE,&filter,&trace);
	local.selectionAim=trace.fraction<1.0f ? trace.endpos : end;
}
// The camera faces the emitter or the first static world surface on a spotlight's axis. This preserves the existing
// emitter tier for points and spots whose useful surface is not in the padded view.
bool LocalEmitterFaced( const LocalLight_t &local, const ShadowCasterVolume_t *frustum )
{
	return !frustum || BoxInVolume(*frustum,local.world.origin,local.world.origin) ||
		(local.selectionAimValid && BoxInVolume(*frustum,local.selectionAim,local.selectionAim));
}

void UpdateRealtimeSelection( const CViewSetup &setup )
{
	if ( g_SelectionFrame==(uint32)gpGlobals->framecount ) return;
	g_CameraPvs.UpdateCamera(setup.origin);
	g_SelectionFrame=(uint32)gpGlobals->framecount;
	g_FramePromotions=g_FrameDemotions=0;
	// Realtime shadows need the server's caster transmission and stay off once repeated view failures suspended them.
	g_FrameShadowsEnabled=ShadowMapsDX12_ShadowsEnabled() && g_TransmitReady && !g_ShadowsSuspended;
	const float setting=HybridNonnegativeSetting(r_shadowmap_max_realtime_lights.GetString(),4.0f);
	const int cap=setting==0 ? 0 : setting>=INT_MAX ? INT_MAX : MAX((int)setting,1);
	const int limit=g_FrameShadowsEnabled ? (cap ? MIN(cap,g_Locals.Count()) : g_Locals.Count()) : 0;
	const float fadeSeconds=HybridNonnegativeSetting(r_shadowmap_realtime_fade_seconds.GetString(),0.5f);
	const float realDelta=gpGlobals->absoluteframetime;
	const float delta=ShadowMap_IsFiniteFloat(realDelta) ? MAX(realDelta,0.0f) : 0;
	ShadowCasterVolume_t frustumVolume;
	const ShadowCasterVolume_t *frustum=SelectionFrustumVolume(setup,frustumVolume) ? &frustumVolume : NULL;
	g_LightRanks.SetCount(g_Locals.Count());
	for ( int i=0;i<g_Locals.Count();++i )
	{
		LocalLight_t &local=g_Locals[i];
		// Lights whose influence misses the view are culled outright; of the rest, the ones behind the camera rank
		// below every faced light. PVS eligibility gates; the nearer of emitter and static aim orders each tier.
		const float styledRadiance=MAX(local.selected.radiance[0],MAX(local.selected.radiance[1],local.selected.radiance[2]))*
			engine->LightStyleValue(local.selected.style);
		const bool eligible=LocalReachesView(local,frustum) && g_CameraPvs.Eligible(local.pvsClusters);
		local.score=local.selectionAimValid ?
			ShadowLocalProximityScore(setup.origin,local.world.origin,local.selectionAim,eligible,styledRadiance) :
			ShadowLocalProximityScore(setup.origin,local.world.origin,eligible,styledRadiance);
		if ( LocalEmitterFaced(local,frustum) ) local.score*=kSelectionFacedPriority;
		ShadowLightRank_t &rank=g_LightRanks[i];
		rank.relevantIndex=i; rank.lightId=local.selected.lightId; rank.score=local.score;
		rank.weight=local.realtimeWeight; rank.resident=local.resident; rank.desired=false;
	}
	g_LightRanks.Sort(LightRankCompare);
	const bool instantSelection=!g_HaveSelectionView || HybridCameraCut(g_LastSelectionOrigin,setup.origin);
	const int selected=ShadowHybridChoose(g_Locals,g_LightRanks,limit,instantSelection);
	ShadowHybridRetire(g_Locals,g_LightRanks,limit,instantSelection,fadeSeconds*0.5f,delta,g_FreeSlotSeconds,g_FrameDemotions);
	// Detach logical charts before replacement admission; old replay pixels
	// retain the existing lease/COW lifetime independent of the four-light cap.
	ReleaseBakedSlots();
	ShadowHybridPromote(g_Locals,g_LightRanks,instantSelection,fadeSeconds*0.5f,g_FreeSlotSeconds,g_FramePromotions);
	for ( int i=0;i<g_Locals.Count();++i ) g_Locals[i].shadowRelevant=g_Locals[i].resident;
	if ( g_HaveSelectionView || (g_FrameShadowsEnabled && selected>0) )
	{
		g_LastSelectionOrigin=setup.origin; g_HaveSelectionView=true;
	}
}

void SelectRealtimeLocals( CShadowViewData &data )
{
	data.realtimeLocals.SetCount(data.relevant.Count());
	data.lightRanks.SetCount(g_LightRanks.Count());
	data.stats.promotions=g_FramePromotions; data.stats.demotions=g_FrameDemotions;
	for ( int r=0;r<g_LightRanks.Count();++r )
	{
		data.lightRanks[r]=g_LightRanks[r];
		const LocalLight_t &local=g_Locals[g_LightRanks[r].relevantIndex];
		data.lightRanks[r].weight=local.realtimeWeight;
		data.lightRanks[r].resident=local.resident; data.lightRanks[r].desired=local.desired;
		if ( local.resident ) ++data.stats.realtimeLights;
		if ( local.resident && (local.realtimeWeight<1 || !local.desired) ) ++data.stats.transitioningLocals;
	}
	for ( int i=0;i<data.relevant.Count();++i )
	{
		const LocalLight_t &local=g_Locals[data.relevant[i]];
		data.realtimeLocals[i]=local.resident;
		if ( local.realtimeWeight>0 ) ++data.stats.positiveWeightLocals;
		else ++data.stats.bakedOnlyLocals;
	}
}

bool SameReceiverGeometry( const CViewSetup &a, const CViewSetup &b )
{
	if ( a.origin!=b.origin || a.angles!=b.angles || a.fov!=b.fov || a.zNear!=b.zNear || a.zFar!=b.zFar ||
		a.width!=b.width || a.height!=b.height || a.m_flAspectRatio!=b.m_flAspectRatio || a.m_eStereoEye!=b.m_eStereoEye ||
		a.m_bOrtho!=b.m_bOrtho || a.m_bOffCenter!=b.m_bOffCenter || a.m_bViewToProjectionOverride!=b.m_bViewToProjectionOverride ) return false;
	if ( a.m_bOrtho && (a.m_OrthoLeft!=b.m_OrthoLeft || a.m_OrthoRight!=b.m_OrthoRight || a.m_OrthoTop!=b.m_OrthoTop || a.m_OrthoBottom!=b.m_OrthoBottom) ) return false;
	if ( a.m_bOffCenter && (a.m_flOffCenterLeft!=b.m_flOffCenterLeft || a.m_flOffCenterRight!=b.m_flOffCenterRight || a.m_flOffCenterTop!=b.m_flOffCenterTop || a.m_flOffCenterBottom!=b.m_flOffCenterBottom) ) return false;
	return !a.m_bViewToProjectionOverride || !memcmp(&a.m_ViewToProjection[0][0],&b.m_ViewToProjection[0][0],16*sizeof(float));
}

CShadowViewData *AcquireView( const CViewSetup &setup, ShadowMapReceiverViewKind_t kind )
{
	VPROF_BUDGET( "ShadowMapsDX12::AcquireView", "Shadowmaps" );
	CShadowViewData *candidate=NULL;
	uint32 frame=(uint32)gpGlobals->framecount;
	// Preserve per-camera caches even when several monitor/water views execute
	// sequentially. Moving cameras reuse a same-kind entry unused in this frame.
	// buildcubemaps renders every face of every sample inside one client frame and
	// reads each face back before the next; reuse completed CPU views while the
	// shared sun targets prevent physical resources growing per face.
	const bool capture=building_cubemaps.GetBool();
	for ( int i=0;i<g_ViewPool.Count();++i )
	{
		CShadowViewData *data=g_ViewPool[i];
		if ( !data->Idle() || data->kind!=kind ) continue;
		if ( SameReceiverGeometry(data->receiver,setup) ) { candidate=data; break; }
		if ( !candidate && (capture || data->lastUsedFrame!=frame) ) candidate=data;
	}
	if ( !candidate ) { candidate=new CShadowViewData; g_ViewPool.AddToTail(candidate); }
	candidate->lastUsedFrame=frame; candidate->Prepare(); return candidate;
}

bool PollCompletedViews()
{
	VPROF_BUDGET( "ShadowMapsDX12::PollCompletedViews", "Shadowmaps" );
	// Device recreation erased old lighting statuses. Do not interpret them as
	// failed views, release their CPU leases, or readmit before native restoration.
	if ( g_DeviceResetPending ) return !g_Error[0];
	if ( !g_Lighting ) return !g_Error[0];
	char error[256]={0};
	if ( g_Admitted && g_Highres && !g_ClientLevelShutdown && !g_Error[0] )
	{
		VPROF_BUDGET( "ShadowMapsDX12::PollCompletedViews.HighresStatus", "Shadowmaps" );
		DX12HighresMapStatus native={};
		g_Highres->GetStatus(native,error,sizeof(error));
		if ( native.state==DX12_HIGHRES_REJECTED || native.nativeMapGeneration!=g_State.nativeMapGeneration )
			Fail(error[0]?error:"Highres lightmaps: active native generation changed");
		else if ( native.state==DX12_HIGHRES_ORDINARY )
		{
			if ( error[0] )
				Warning("Highres lightmaps: enhanced sidecar disabled; continuing map with native lighting (%s)\n",error);
			else
				Warning("Highres lightmaps: enhanced sidecar disabled; continuing map with native lighting\n");
			g_Lighting->SetReceiverFeatureGeneration(0);
			g_State.runtimeActive=false;
			g_Admitted=false;
		}
	}
	{
		VPROF_BUDGET( "ShadowMapsDX12::PollCompletedViews.MapStatus", "Shadowmaps" );
		if ( g_MapGeneration && !g_Error[0] && g_Lighting->GetStatus(g_MapGeneration,0,error,sizeof(error))==DX12_LIGHTING_STATUS_FAILED ) Fail(error);
	}
	int pending=0;
	{
		VPROF_BUDGET( "ShadowMapsDX12::PollCompletedViews.PendingViews", "Shadowmaps" );
		for ( int i=0;i<g_PendingViews.Count();++i )
		{
			CShadowViewData *data=g_PendingViews[i];
			DX12LightingStatus status=g_Lighting->GetStatus(data->packet.mapGeneration,data->packet.viewGeneration,error,sizeof(error));
			if ( status==DX12_LIGHTING_STATUS_PENDING )
			{
				if ( pending!=i ) g_PendingViews[pending]=data;
				++pending; continue;
			}
			if ( data->packet.mapGeneration==g_MapGeneration )
			{
				if ( status==DX12_LIGHTING_STATUS_FAILED && !g_Error[0] ) NoteViewFailure(error,data->kind==SHADOWMAP_VIEW_MAIN);
				else if ( status==DX12_LIGHTING_STATUS_READY && data->kind==SHADOWMAP_VIEW_MAIN ) g_FailedMainViews=0;
				if ( status==DX12_LIGHTING_STATUS_READY )
				{
					g_LastStats=data->stats;
					if ( data->kind==SHADOWMAP_VIEW_MAIN )
					{
						data->AddRef();
						if ( g_LastMain ) g_LastMain->Release();
						g_LastMain=data;
					}
				}
			}
			data->ReleaseLeases(); data->Release();
		}
		g_PendingViews.SetCount(pending);
	}
	return !g_Error[0];
}

void CloseReceiverScopes()
{
	// Close in stack order before draining. Do not restore parent detail/leaf
	// orientation: no new receiver work may enter once teardown starts.
	while ( g_ViewStack.Count() )
	{
		CShadowViewData *data=g_ViewStack.Tail();
		g_ViewStack.Remove(g_ViewStack.Count()-1);
		g_Lighting->EndView(); data->active=false;
		data->AddRef(); g_PendingViews.AddToTail(data);
	}
}

bool AbortView( CShadowViewData &data )
{
	// Backend packets already own every target they recorded; no delayed client
	// callback is needed to unwind a failed CPU view.
	data.ReleaseLeases();
	data.active=false;
	return false;
}
void CopyDepthRectTo( CShadowViewData &data, DX12ShadowTarget_t dst, int dstX, int dstY, DX12ShadowTarget_t src, int srcX, int srcY, int width, int height )
{
	VPROF_BUDGET( "ShadowMapsDX12::CopyDepthRect", "Shadowmaps" );
	if ( !data.Lease(dst) || !data.Lease(src) ) { Fail(SHADOWMAP_ERR_RESIDENCY); return; }
	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "Depth restore" );
	g_Lighting->CopyShadowDepthRect(dst,src,dstX,dstY,srcX,srcY,width,height);
	++data.stats.depthCopies;
	data.stats.depthCopyPixels+=uint64(width)*height;
	g_FrameDepthCopyPixels+=uint64(width)*height;
}
void CopyDepthRect( CShadowViewData &data, DX12ShadowTarget_t dst, DX12ShadowTarget_t src, int x, int y, int width, int height = 0 )
{
	CopyDepthRectTo(data,dst,x,y,src,x,y,width,height ? height : width);
}

// Exact bytes, not a hash: no collision can retain an obsolete silhouette.
// Scratch and committed byte arrays retain capacity; collection is the only
// model/material visit, irrespective of the number of intersecting charts.
struct ShadowRigidEntityKey_t
{
	const model_t *model;
	matrix3x4_t renderToWorld;
	Vector renderOrigin, absOrigin;
	QAngle renderAngles, absAngles;
	float modulation[3];
	int entitySerial, renderHandle, skin, body, mode, fx, blend, effects, ready;
	int drawEntities, drawOtherModels, drawBrushModels, lod, rootLod, physicsLighting;
	color32 color;
};
struct ShadowRigidMaterialKey_t
{
	IMaterial *material;
	ITexture *texture;
	int alphaTest, translucent, noCull, noDraw, frame, shader;
	float alphaReference;
};
// Model-level half of clean-depth admission: rigid static-prop studio geometry with no flex, material proxy or
// $treesway. Rereading every material each frame cost ~20 ms on c1m1, so it is cached per model across frames.
// ShadowMapsDX12_InvalidateStatic advances g_StaticGeneration (revalidating every entry); level shutdown, which a
// device restore also runs, purges the map.
struct ShadowModelImmutability_t
{
	uint32 staticGeneration;
	bool immutable;
};
CUtlHashtable<const model_t *, ShadowModelImmutability_t, PointerHashFunctor> g_ShadowModelImmutability;
bool ShadowModelImmutable( const model_t *model )
{
	if ( !model ) return false;
	auto index=g_ShadowModelImmutability.Find(model);
	if ( index!=g_ShadowModelImmutability.InvalidHandle() && g_ShadowModelImmutability[index].staticGeneration==g_StaticGeneration )
		return g_ShadowModelImmutability[index].immutable;
	studiohdr_t *studio=modelinfo->GetModelType(model)==mod_studio ? modelinfo->GetStudiomodel(model) : NULL;
	bool immutable=studio && (studio->flags&STUDIOHDR_FLAGS_STATIC_PROP) && studio->numflexdesc==0 && !modelinfo->ModelHasMaterialProxy(model);
	if ( immutable )
	{
		static CUtlVector<IMaterial *> materials;
		int count=modelinfo->GetModelMaterialCount(model);
		materials.SetCount(count); modelinfo->GetModelMaterials(model,count,materials.Base());
		for ( int i=0;i<count;++i )
		{
			IMaterial *material=materials[i];
			bool found=false;
			IMaterialVar *sway=material->FindVar("$treesway",&found,false);
			if ( material->HasProxy() || (found && sway->GetIntValue()!=0) ) { immutable=false; break; }
		}
	}
	if ( index==g_ShadowModelImmutability.InvalidHandle() ) index=g_ShadowModelImmutability.Insert(model);
	g_ShadowModelImmutability[index].staticGeneration=g_StaticGeneration; g_ShadowModelImmutability[index].immutable=immutable;
	return immutable;
}
template<class T> void AppendRigidKey( CUtlVector<unsigned char> &bytes, const T &key )
{
	int first=bytes.AddMultipleToTail(sizeof(key));
	memcpy(bytes.Base()+first,&key,sizeof(key));
}
enum RigidDrawClass_t { RIGID_OTHER, RIGID_STUDIO, RIGID_PHYSICS, RIGID_BRUSH };

RigidDrawClass_t RigidDrawClass( const std::type_info &type )
{
	// MSVC compares RTTI names for equality. Class identity, unlike draw
	// state, is constant for the lifetime of a type descriptor in client.dll.
	struct Entry { const std::type_info *type; RigidDrawClass_t result; };
	static Entry entries[128];
	Entry &entry=entries[(reinterpret_cast<uintp>(&type)>>4)%ARRAYSIZE(entries)];
	if ( entry.type!=&type )
	{
		entry.type=&type;
		if ( type==typeid(C_BaseAnimating) || type==typeid(C_BreakableProp) ||
			type==typeid(C_DynamicProp) || type==typeid(CShadowMapFixtureRenderable) ) entry.result=RIGID_STUDIO;
		else if ( type==typeid(C_PhysicsProp) ) entry.result=RIGID_PHYSICS;
		else if ( type==typeid(C_BaseEntity) || type==typeid(C_BaseDoor)
#if defined( L4D2 )
			|| type==typeid(C_FuncBrush)
#endif
			) entry.result=RIGID_BRUSH;
		else entry.result=RIGID_OTHER;
	}
	return entry.result;
}

bool BuildRigidCasterContent( CUtlVector<unsigned char> &content, const ShadowMapSceneCaster_t &caster )
{
	IClientRenderable *renderable=caster.renderable;
	IClientUnknown *unknown=renderable->GetIClientUnknown();
	C_BaseEntity *entity=unknown ? unknown->GetBaseEntity() : NULL;
	const model_t *model=renderable->GetModel();
	// Engine static props not admitted to clean depth, custom renderables,
	// ropes, particles and details have no certified standard entity draw.
	// A plain move parent only composes the entity's own transform, which the key records (and whose change
	// reaches this entity through the hierarchy's invalidation like its own movement). An attachment parent or a
	// bone merge takes the pose from the parent's bones, which no key field covers.
	if ( caster.staticProp || !entity || !model || renderable!=entity->GetClientRenderable() ||
		renderable->GetRenderClipPlane() || entity->IsFollowingEntity() ||
		( entity->GetMoveParent() && ( entity->GetParentAttachment() || entity->IsEffectActive(EF_BONEMERGE) ) ) ||
		entity->m_nRenderFX!=kRenderFxNone || entity->GetRenderMode()!=kRenderNormal || entity->HasBBoxVisualization() ) return false;
	// Handle resolution makes post-draw proof safe across arbitrary removal.
	EHANDLE entityHandle(entity);
	if ( entityHandle.Get()!=entity ) return false;
	static ConVarRef collisionWireframe("vcollide_wireframe"), materialWireframe("mat_wireframe"), renderBoxes("r_drawrenderboxes");
	if ( collisionWireframe.GetBool() || materialWireframe.GetInt() || renderBoxes.GetInt() ) return false;
	const RigidDrawClass_t drawClass=RigidDrawClass(typeid(*entity));
	if ( drawClass==RIGID_OTHER ) return false;
	int modelType=modelinfo->GetModelType(model);
	C_BaseAnimating *animating=NULL;
	if ( modelType==mod_studio )
	{
		// Exact runtime types, never an inherited opt-in: derived flex/ragdoll,
		// custom DrawModel/SetupBones/OnInternalDrawModel implementations fail.
		if ( drawClass!=RIGID_STUDIO && drawClass!=RIGID_PHYSICS ) return false;
		animating=static_cast<C_BaseAnimating *>(entity);
		CStudioHdr *drawStudio=animating->GetModelPtr();
		if ( !drawStudio || !drawStudio->SequencesAvailable() || animating->IsDynamicModelLoading() ) return false;
		studiohdr_t *studio=modelinfo->GetStudiomodel(model);
		// The static-prop SetupBones branch writes only the rigid root transform;
		// frozen cycles alone do NOT prove IK/transitions/layers/jiggle immutable.
		if ( !studio || !(studio->flags&STUDIOHDR_FLAGS_STATIC_PROP) || studio->numbones!=1 ||
			studio->numflexdesc || studio->numflexcontrollers || studio->numflexrules ||
			animating->IsRagdoll() || animating->IsAboutToRagdoll() || animating->GetModelScale()!=1.0f ) return false;
		// This one audited OnInternalDrawModel override changes lighting only,
		// except its sleep transition can reject the draw; never certify it then.
		if ( drawClass==RIGID_PHYSICS && !static_cast<C_PhysicsProp *>(entity)->CanReuseRigidShadowDepth() ) return false;
	}
	// C_FuncBrush (L4D2) adds only physics-shadow updates to C_BaseEntity; its brush draw is the base draw.
	else if ( modelType!=mod_brush || drawClass!=RIGID_BRUSH )
		return false;

	ShadowRigidEntityKey_t key;
	memset(&key,0,sizeof(key));
	key.model=model; memcpy(&key.renderToWorld,&renderable->RenderableToWorldTransform(),sizeof(key.renderToWorld));
	key.renderOrigin=renderable->GetRenderOrigin(); key.renderAngles=renderable->GetRenderAngles();
	key.absOrigin=entity->GetAbsOrigin(); key.absAngles=entity->GetAbsAngles();
	renderable->GetColorModulation(key.modulation);
	key.entitySerial=entity->GetRefEHandle().ToInt(); key.renderHandle=renderable->RenderHandle();
	key.skin=renderable->GetSkin(); key.body=renderable->GetBody();
	key.mode=entity->GetRenderMode(); key.fx=entity->m_nRenderFX; key.blend=renderable->GetFxBlend();
	key.color=entity->GetRenderColor(); key.effects=entity->GetEffects(); key.ready=entity->m_bReadyToDraw;
	static ConVarRef drawEntities("r_drawentities"), drawOtherModels("r_drawothermodels"), drawBrushModels("r_drawbrushmodels");
	static ConVarRef lod("r_lod"), rootLod("r_rootlod"), physicsLighting("r_PhysPropStaticLighting");
	key.drawEntities=drawEntities.GetInt(); key.drawOtherModels=drawOtherModels.GetInt(); key.drawBrushModels=drawBrushModels.GetInt();
	key.lod=lod.GetInt(); key.rootLod=rootLod.GetInt(); key.physicsLighting=physicsLighting.GetInt();
	// STATIC_PROP SetupBones copies only the render root (c_baseanimating.cpp).
	// Sequence/cycle/pose/controllers/hitbox state cannot deform this geometry.
	// Including those unrelated clocks would spuriously invalidate rigid depth.
	AppendRigidKey(content,key);
	static CUtlVector<IMaterial *> modelMaterials;
	int count=modelinfo->GetModelMaterialCount(model);
	modelMaterials.SetCount(count);
	if ( count ) modelinfo->GetModelMaterials(model,count,modelMaterials.Base());
	for ( int i=0;i<count;++i )
	{
		IMaterial *material=modelMaterials[i];
		if ( !material || material->HasProxy() ) return false;
		bool found=false;
		IMaterialVar *sway=material->FindVar("$treesway",&found,false);
		if ( found && sway->GetIntValue()!=0 ) return false;
		ShadowRigidMaterialKey_t m;
		memset(&m,0,sizeof(m)); m.material=material;
		const char *shader=material->GetShaderName();
		if ( !V_stricmp(shader,"VertexLitGeneric") ) m.shader=1;
		else if ( !V_stricmp(shader,"LightmappedGeneric") ) m.shader=2;
		else if ( !V_stricmp(shader,"UnlitGeneric") ) m.shader=3;
		// DX12 routes these through the PBR shaders with the original parameters and geometry (l4d2_pbr_route.h).
		// A distinct id keeps a route change from reusing depth certified under the other shader.
		else if ( !V_stricmp(shader,"PBR_VertexLitGeneric") ) m.shader=4;
		else if ( !V_stricmp(shader,"PBR_LightmappedGeneric") ) m.shader=5;
		else if ( !V_stricmp(shader,"Black") ) m.shader=6; // Opaque flat black (tools/toolsblack); no deformation.
		else return false; // Unversioned custom/deforming shader geometry.
		m.alphaTest=material->IsAlphaTested(); m.translucent=material->IsTranslucent();
		m.noCull=material->IsTwoSided(); m.noDraw=material->GetMaterialVarFlag(MATERIAL_VAR_NO_DRAW);
		if ( m.alphaTest )
		{
			IMaterialVar *texture=material->FindVar("$basetexture",&found,false);
			if ( found && texture->IsTexture() ) m.texture=texture->GetTextureValue();
			IMaterialVar *frame=material->FindVar("$frame",&found,false);
			if ( found ) m.frame=frame->GetIntValue();
			IMaterialVar *reference=material->FindVar("$AlphaTestReference",&found,false);
			if ( found ) m.alphaReference=reference->GetFloatValue();
		}
		AppendRigidKey(content,m);
		// Texture pixels have no public mutation revision (Download/SwapContents).
		// Even equal texture/frame/reference cannot certify a cutout silhouette.
		if ( m.alphaTest || m.translucent ) return false;
	}
	return true;
}
void CollectRigidCasterContent( CShadowViewData &data, ShadowMapSceneCaster_t &caster )
{
	ShadowChartCaster_t key;
	key.renderable=caster.renderable; key.immutable=caster.immutable; key.staticProp=caster.staticProp;
	key.casterIndex=data.casters.Count();
	key.contentFirst=data.casterContent.Count(); key.contentBytes=0;
	key.certified=!caster.immutable && BuildRigidCasterContent(data.casterContent,caster);
	key.stableAtCommit=false; key.layerRigid=false; caster.rigid=false;
	C_BaseEntity *entity=key.certified ? caster.renderable->GetIClientUnknown()->GetBaseEntity() : NULL;
	key.entity=entity;
	key.notificationRevision=entity ? entity->GetShadowDepthRevision() : 0;
	key.registrationRevision=entity ? entity->GetShadowDepthRegistrationRevision() : 0;
	if ( key.certified ) key.contentBytes=data.casterContent.Count()-key.contentFirst;
	else
	{
		data.casterContent.SetCount(key.contentFirst);
		if ( !caster.immutable ) ++data.stats.uncertifiedCasters;
	}
	data.casterKeys.AddToTail(key);
}

class CCollectCasters : public IShadowCasterSink
{
public:
	CCollectCasters( CShadowViewData &data ) : m_Data(data)
	{ m_Data.casterContentGeneration=g_CasterContentGeneration; }
	virtual void Add( IClientRenderable *renderable, bool isStaticProp )
	{
		ShadowMapSceneCaster_t caster;
		caster.renderable=renderable; caster.staticProp=isStaticProp;
		caster.skyRegion=ShadowMapsDX12_CasterSkyRegion(renderable);
		renderable->GetRenderBoundsWorldspace(caster.mins,caster.maxs);
		// Only engine static props with immutable geometry AND opacity can enter
		// clean depth. Brush entities, skinned/morphed models and proxies always move.
		caster.immutable=isStaticProp && ShadowModelImmutable(renderable->GetModel());
		CollectRigidCasterContent(m_Data,caster);
		m_Data.casters.AddToTail(caster);
	}
private:
	CShadowViewData &m_Data;
};

struct ShadowCasterSnapshot_t
{
	ShadowCasterSnapshot_t() : frame(-1), mapGeneration(0), staticGeneration(0), uncertifiedCasters(0), registrationGeneration(0), contentGeneration(0) {}
	int frame;
	uint32 mapGeneration, staticGeneration, uncertifiedCasters;
	uint64 registrationGeneration, contentGeneration;
	ShadowCasterVolume_t query;
	CUtlVector<ShadowMapSceneCaster_t> casters;
	CUtlVector<ShadowChartCaster_t> keys;
	CUtlVector<unsigned char> content;
};
ShadowCasterSnapshot_t g_CasterSnapshot;

// World-volume sun queries all share one static input stream. Keep engine
// props with mutable geometry, and initially rejected registrations, live.
// Their handles retain the cold walk's order independently of moving actors.
struct StaticCasterStream_t
{
	uint32 map=0, generation=0;
	uint64 revision=0;
	CUtlVector<ShadowMapSceneCaster_t> geometry;
	CUtlVector<ClientRenderHandle_t> exceptions;
};
StaticCasterStream_t g_StaticCasterStream;

void CollectSpatialCasters( CShadowViewData &data, const ShadowCasterVolume_t &query, bool validate )
{
	IClientLeafSystem *leaf=ClientLeafSystem();
	const Vector worldMin(MIN_COORD_FLOAT,MIN_COORD_FLOAT,MIN_COORD_FLOAT);
	const Vector worldMax(MAX_COORD_FLOAT,MAX_COORD_FLOAT,MAX_COORD_FLOAT);
	const bool whole=!validate && !query.m_nPlaneCount && query.m_vecMins==worldMin && query.m_vecMaxs==worldMax;
	const uint64 revision=leaf->StaticCasterRevision();
	const uint32 generation=g_StaticGeneration;
	StaticCasterStream_t &stream=g_StaticCasterStream;
	CCollectCasters sink(data);
	if ( whole && stream.map==g_MapGeneration && stream.generation==generation && stream.revision==revision )
	{
		leaf->EnumerateDynamicShadowCasters(query,sink,stream.exceptions);
		// A callback can remove or reclassify a prop. Don't consume even a
		// single retained pointer if the generation moved during collection.
		bool valid=revision==leaf->StaticCasterRevision() && generation==g_StaticGeneration;
		for ( int i=0;valid && i<data.casters.Count();++i ) valid=!data.casters[i].immutable;
		if ( valid )
		{
			for ( int i=0;i<stream.geometry.Count();++i )
			{
				ShadowMapSceneCaster_t caster=stream.geometry[i];
				CollectRigidCasterContent(data,caster);
				data.casters.AddToTail(caster);
			}
			return;
		}
		data.casters.RemoveAll(); data.casterKeys.RemoveAll(); data.casterContent.RemoveAll();
		data.stats.uncertifiedCasters=0; data.casterContentGeneration=g_CasterContentGeneration;
	}
	leaf->EnumerateShadowCasters(query,sink);
	if ( !whole || generation!=g_StaticGeneration || revision!=leaf->StaticCasterRevision() ) return;
	stream.geometry.RemoveAll();
	CLargeVarBitVec retained;
	retained.Resize(INVALID_CLIENT_RENDER_HANDLE+1,true);
	for ( int i=0;i<data.casters.Count();++i )
	{
		const ShadowMapSceneCaster_t &caster=data.casters[i];
		if ( !caster.immutable ) continue;
		retained.Set(caster.renderable->RenderHandle());
		stream.geometry.AddToTail(caster);
	}
	leaf->GetShadowPropCandidates(stream.exceptions);
	int n=0;
	for ( int i=0;i<stream.exceptions.Count();++i )
		if ( !retained.Get(stream.exceptions[i]) ) stream.exceptions[n++]=stream.exceptions[i];
	stream.exceptions.SetCount(n);
	stream.map=g_MapGeneration; stream.generation=generation; stream.revision=revision;
}

void CollectReceiverCasters( CShadowViewData &data, const ShadowCasterVolume_t &query )
{
	ShadowCasterSnapshot_t &snapshot=g_CasterSnapshot;
	static ConVarRef validateCasters("r_shadowmap_validate_casters");
	bool reuse=snapshot.frame==gpGlobals->framecount && snapshot.mapGeneration==g_MapGeneration &&
		snapshot.staticGeneration==g_StaticGeneration && snapshot.registrationGeneration==g_CasterRegistrationGeneration &&
		snapshot.contentGeneration==g_CasterContentGeneration &&
		snapshot.query.m_vecMins==query.m_vecMins && snapshot.query.m_vecMaxs==query.m_vecMaxs &&
		snapshot.query.m_nPlaneCount==query.m_nPlaneCount && !validateCasters.GetBool();
	for ( int p=0;reuse && p<query.m_nPlaneCount;++p )
		reuse=snapshot.query.m_Planes[p].m_Normal==query.m_Planes[p].m_Normal &&
			snapshot.query.m_Planes[p].m_Dist==query.m_Planes[p].m_Dist;
	if ( reuse )
	{
		VPROF_BUDGET( "ShadowMapsDX12::ReuseFrameCasters", "Shadowmaps" );
		data.casters.CopyArray(snapshot.casters.Base(),snapshot.casters.Count());
		data.casterKeys.CopyArray(snapshot.keys.Base(),snapshot.keys.Count());
		data.casterContent.CopyArray(snapshot.content.Base(),snapshot.content.Count());
		data.casterContentGeneration=snapshot.contentGeneration;
		data.stats.uncertifiedCasters=snapshot.uncertifiedCasters;
		return;
	}
	snapshot.frame=-1;
	const uint64 registrationGeneration=g_CasterRegistrationGeneration;
	const uint32 staticGeneration=g_StaticGeneration;
	CollectSpatialCasters(data,query,validateCasters.GetBool());
	// Bounds callbacks can invalidate the proof during enumeration. Never
	// publish a partial snapshot under the newer generation.
	if ( data.casterContentGeneration!=g_CasterContentGeneration ||
		registrationGeneration!=g_CasterRegistrationGeneration || staticGeneration!=g_StaticGeneration ) return;
	// Source's chart state is already shared within one frame. Freeze this
	// same-frame input tuple too, but always reread eligibility/materials on
	// the next frame. Copy before any chart assigns receiver-specific rigid flags.
	snapshot.query=query; snapshot.mapGeneration=g_MapGeneration; snapshot.staticGeneration=staticGeneration;
	snapshot.registrationGeneration=registrationGeneration; snapshot.contentGeneration=g_CasterContentGeneration;
	snapshot.uncertifiedCasters=data.stats.uncertifiedCasters;
	snapshot.casters.CopyArray(data.casters.Base(),data.casters.Count());
	snapshot.keys.CopyArray(data.casterKeys.Base(),data.casterKeys.Count());
	snapshot.content.CopyArray(data.casterContent.Base(),data.casterContent.Count());
	snapshot.frame=gpGlobals->framecount;
}

// Native depth ignores authored disableshadows on props (clientleafsystem.cpp IsEligibleShadowCaster). A prop authored
// that way whose bounds enclose the emitter is the light's own fixture (lamp housing, bulb cage): retail and the bake
// let that light through it, so it never occludes the light it houses. It still shadows every other light. Props over
// 64 units on an axis (facades, skybox geometry) are never fixtures; the bake uses the same limits (RESTIR_FIXTURE_*).
const float kShadowFixtureMargin=8.0f, kShadowFixtureMaxExtent=64.0f;
bool ShadowCasterHousesLight( const ShadowMapSceneCaster_t &caster, const Vector &origin )
{
	for ( int a=0;a<3;++a )
		if ( caster.maxs[a]-caster.mins[a]>kShadowFixtureMaxExtent ||
			origin[a]<caster.mins[a]-kShadowFixtureMargin || origin[a]>caster.maxs[a]+kShadowFixtureMargin ) return false;
	if ( caster.staticProp )
	{
		const auto found=g_StaticPropReceivers.Find(caster.renderable);
		return found!=g_StaticPropReceivers.InvalidHandle() && (g_StaticPropReceivers[found].authored.m_Flags&STATIC_PROP_NO_SHADOW);
	}
	IClientUnknown *unknown=caster.renderable->GetIClientUnknown();
	C_BaseEntity *entity=unknown ? unknown->GetBaseEntity() : NULL;
	return entity && entity->IsEffectActive(EF_NOSHADOW);
}

bool DistributeCasters( CShadowViewData &data )
{
	VPROF_BUDGET( "ShadowMapsDX12::DistributeCasters", "Shadowmaps" );
	data.casterRanges.SetCount(data.relevant.Count()*2);
	data.dynamicIndices.RemoveAll();
	data.immutableIndices.RemoveAll();
	// A plane-free influence containing the aggregate caster AABB accepts
	// every caster using exactly the original per-axis intersection predicate.
	Vector casterMins(FLT_MAX,FLT_MAX,FLT_MAX), casterMaxs(-FLT_MAX,-FLT_MAX,-FLT_MAX);
	bool validBounds=true;
	for ( int c=0;c<data.casters.Count();++c )
	{
		const ShadowMapSceneCaster_t &caster=data.casters[c];
		if ( caster.immutable )
		{
			data.immutableIndices.AddToTail(c);
			continue;
		}
		data.dynamicIndices.AddToTail(c);
		validBounds=validBounds && caster.mins.IsValid() && caster.maxs.IsValid();
		for ( int a=0;a<3 && validBounds;++a ) validBounds=caster.mins[a]<=caster.maxs[a];
		AddBounds(casterMins,casterMaxs,caster.mins,caster.maxs);
	}
	int completeFirst=-1;
	for ( int l=0;l<data.relevant.Count();++l )
	{
		if ( !data.realtimeLocals[l] )
		{
			data.casterRanges[2*l]=data.casterIndices.Count(); data.casterRanges[2*l+1]=0;
			continue;
		}
		const LocalLight_t &local=LightByOwner(data.relevant[l]);
		const ShadowMapInfluenceVolume_t &volume=local.influence;
		const Vector origin(local.selected.origin[0],local.selected.origin[1],local.selected.origin[2]);
		bool housed=false;
		for ( int c=0;c<data.casters.Count() && !housed;++c ) housed=ShadowCasterHousesLight(data.casters[c],origin);
		bool complete=!housed && validBounds && volume.planeCount==0;
		for ( int a=0;a<3 && complete;++a )
			complete=casterMins[a]>=volume.mins[a] && casterMaxs[a]<=volume.maxs[a];
		if ( complete )
		{
			int count=data.dynamicIndices.Count(), first=completeFirst;
			if ( first<0 )
			{
				first=completeFirst=data.casterIndices.Count();
				if ( count>INT_MAX-first ) return Fail(SHADOWMAP_ERR_RESIDENCY);
				data.casterIndices.AddMultipleToTail(count);
				if ( count ) memcpy(data.casterIndices.Base()+first,data.dynamicIndices.Base(),count*sizeof(int));
			}
			data.casterRanges[2*l]=first; data.casterRanges[2*l+1]=count;
			continue;
		}
		uint32 first=data.casterIndices.Count();
		// Cube candidates are gathered once here, then classified into expanded
		// face frusta by HasDynamic and the scene draw, not re-enumerated six times.
		for ( int i=0;i<data.dynamicIndices.Count();++i )
		{
			int c=data.dynamicIndices[i];
			const ShadowMapSceneCaster_t &caster=data.casters[c];
			if ( !ShadowMapScene_VolumeIntersectsBox(volume,caster.mins,caster.maxs) ) continue;
			if ( housed && ShadowCasterHousesLight(caster,origin) ) continue;
			if ( data.casterIndices.Count()==INT_MAX ) return Fail(SHADOWMAP_ERR_RESIDENCY);
			data.casterIndices.AddToTail(c);
		}
		data.casterRanges[2*l]=first;
		data.casterRanges[2*l+1]=data.casterIndices.Count()-first;
	}
	return true;
}

// Target shared-reference counts are a conservative idle test: registry + this
// temporary lease is two; packet, parent-view and GPU leases make it larger.
bool TargetIdle( DX12ShadowTarget_t target )
{
	if ( !target ) return true;
	IRefCounted *lease=g_Lighting->RetainShadowDepthTarget(target);
	if ( !lease ) return false;
	int references=lease->AddRef(); lease->Release(); lease->Release();
	return references==3;
}
bool PageTargetsIdle( int index )
{
	if ( !TargetIdle(g_Pages[index].work) || !TargetIdle(g_Pages[index].clean) || !TargetIdle(g_Pages[index].rigid) ) return false;
	for ( int i=0;i<g_PageSpares.Count();++i ) if ( g_PageSpares[i].page==index && !TargetIdle(g_PageSpares[i].target) ) return false;
	return true;
}
bool PageInactive( const LocalPage_t &page )
{
	for ( int s=0;s<PageSlotCount();++s ) if ( page.owners[s]>=0 && LightByOwner(page.owners[s]).shadowRelevant ) return false;
	return true;
}
void EvictPage( int index )
{
	LocalPage_t &page=g_Pages[index];
	for ( int s=0;s<PageSlotCount();++s )
	{
		int owner=page.owners[s];
		if ( owner>=0 )
		{
			LocalLight_t &light=LightByOwner(owner);
			// A cube transaction can span pages. Discard every pending step,
			// retaining completed work on the surviving pages but invalidating
			// clean keys that an abandoned replacement may have overwritten.
			for ( int f=0;f<light.faceCount;++f )
			{
				light.cache[f].pending=false; light.cache[f].staticGeneration=0; light.cache[f].dirty=true;
				light.cache[f].rigidValid=false;
			}
			for ( int f=0;f<light.faceCount;++f ) if ( light.page[f]==index )
			{
				light.page[f]=-1; light.slot[f]=-1;
				// Eviction invalidates pixels, not the immutable light projection.
				ShadowCache_t &cache=light.cache[f];
				cache.valid=false;
				cache.rigidValid=false;
				cache.staticGeneration=0; cache.detailGeneration=0; cache.slotGeneration=0;
				cache.hadDynamic=false; cache.dirty=true;
			}
		}
		page.owners[s]=-1;
	}
	DestroyTarget(page.work); DestroyTarget(page.clean); DestroyTarget(page.rigid); ++page.generation;
	page.width=page.height=page.requiredWidth=page.requiredHeight=0;
	for ( int i=g_PageSpares.Count()-1;i>=0;--i ) if ( g_PageSpares[i].page==index )
	{
		DestroyTarget(g_PageSpares[i].target); g_PageSpares.FastRemove(i);
	}
}
bool ShadowResolutionTargetsIdle()
{
	for ( int p=0;p<g_Pages.Count();++p ) if ( !PageTargetsIdle(p) ) return false;
	if ( g_ViewStack.Count() ) return false;
	for ( int v=0;v<ARRAYSIZE(g_CascadeTargets);++v )
	{
		const SunCascadeTargets_t &sun=g_CascadeTargets[v];
		if ( !TargetIdle(sun.clean) || !TargetIdle(sun.work) || !TargetIdle(sun.rigid) ) return false;
	}
	if ( !TargetIdle(g_StaticSunWork) || !TargetIdle(g_StaticSunClean) || !TargetIdle(g_ViewModelSelfSun) ) return false;
	if ( !TargetIdle(g_ViewModelLocal.clean) || !TargetIdle(g_ViewModelLocal.work) ) return false;
	for ( int s=0;s<g_SunSpares.Count();++s ) if ( !TargetIdle(g_SunSpares[s].target) ) return false;
	if ( !TargetIdle(g_SunSkyTarget) ) return false;
	return true;
}
void ResetCascadeTargets( SunCascadeTargets_t &sun )
{
	DestroyTarget(sun.clean); DestroyTarget(sun.work); DestroyTarget(sun.rigid); sun.size=0;
	for ( int c=0;c<4;++c ) { sun.caches[c]=ShadowCache_t(); sun.fits[c]=SunCascadeFit_t(); sun.volumes[c]=ShadowCasterVolume_t(); }
}
void ResetSunTargets()
{
	for ( int v=0;v<ARRAYSIZE(g_CascadeTargets);++v ) ResetCascadeTargets(g_CascadeTargets[v]);
	DestroyTarget(g_StaticSunClean); DestroyTarget(g_StaticSunWork); DestroyTarget(g_ViewModelSelfSun);
	DestroyTarget(g_ViewModelLocal.clean); DestroyTarget(g_ViewModelLocal.work);
	g_ViewModelLocal=ViewModelLocalTargets_t(); g_ViewModelLocalCharts.RemoveAll();
	g_StaticSunCache=ShadowCache_t();
	for ( int s=0;s<g_SunSpares.Count();++s ) DestroyTarget(g_SunSpares[s].target);
	g_SunSpares.RemoveAll();
}
// D32 bytes of the shadow targets a resolution level keeps: the main cascade atlas (clean, work, rigid), the viewmodel's
// set (with self-shadowing: its cascade set, private copy and one row of private local slots), the static sun pair,
// and clean, work and rigid local slots for the realtime-light cap at six faces each.
uint64 ShadowLevelBytes( int level )
{
	const ShadowMapResolution_t &r=kShadowResolution[level];
	const uint64 atlas=uint64(r.atlas)*r.atlas, csm=uint64(r.csm)*r.csm, sun=uint64(r.sun)*r.sun, local=uint64(r.local)*r.local;
	const uint64 viewModel=r_shadowmap_viewmodel_self.GetBool() ? 4*csm+kViewModelLocalColumns*local : r_shadowmap_viewmodel_cascade.GetBool() ? 3*atlas : 0;
	const float cap=HybridNonnegativeSetting(r_shadowmap_max_realtime_lights.GetString(),4.0f);
	const uint64 lights=cap==0 || cap>8 ? 8 : MAX((uint64)cap,(uint64)1);
	return 4*( 3*atlas+viewModel+2*sun+3*lights*6*local );
}
// The highest level up to the requested one whose shadow targets fit r_shadowmap_vram_limit of the dedicated video
// memory, given what the process uses without them. Over that the frame cannot be held in video memory at all, and a
// GTX 1050 (2 GB) was removed as hung on the first Ultra frame (2.4 GB). Under it but over the OS budget, Windows pages.
int AllowedShadowResolution( int requested )
{
	uint64 usage=0, budget=0, dedicated=0;
	const float limit=r_shadowmap_vram_limit.GetFloat();
	if ( limit<=0 || !g_ShaderAPIDX12 || !g_ShaderAPIDX12->GetVideoMemory(usage,budget,dedicated) || !dedicated ) return requested;
	bool allocated=g_CascadeTargets[0].work!=0;
	for ( int p=0;!allocated && p<g_Pages.Count();++p ) allocated=g_Pages[p].work!=0;
	const uint64 current=allocated ? ShadowLevelBytes(g_ShadowResLevel) : 0;
	const uint64 base=usage>current ? usage-current : 0, available=(uint64)( limit*(double)dedicated );
	int level=requested;
	while ( level>0 && base+ShadowLevelBytes(level)>available ) --level;
	if ( level!=requested )
		Warning( "Shadowmaps: r_shadowmap_resolution %d needs about %llu MiB of shadow maps; %llu MiB of %llu MiB video memory are in use without them (r_shadowmap_vram_limit %.2f). Using %d.\n",
			requested, ShadowLevelBytes(requested)>>20, base>>20, dedicated>>20, limit, level );
	return level;
}
// Changing shadow target resolution or re-enabling shadows invalidates
// depth contents, not the model hardware/LOD identities prepared at signon.
void InvalidateShadowDepthCaches()
{
	++g_StaticGeneration; if ( !g_StaticGeneration ) ++g_StaticGeneration;
	++g_CasterContentGeneration;
	if ( !g_CasterContentGeneration ) ShadowMapsDX12_InvalidateCasterRegistration();
}
void ApplyShadowResolution()
{
	int requested=r_shadowmap_resolution.GetInt();
	if ( requested<0 || requested>3 ) requested=2;
	if ( requested!=g_RequestedResLevel )
	{
		g_RequestedResLevel=requested;
		g_AllowedResLevel=AllowedShadowResolution(requested);
	}
	const int level=g_AllowedResLevel;
	if ( level==g_ShadowResLevel ) return;
	if ( !ShadowResolutionTargetsIdle() ) return;
	for ( int p=0;p<g_Pages.Count();++p ) if ( g_Pages[p].work ) EvictPage(p);
	ResetSunTargets();
	for ( int v=0;v<g_ViewPool.Count();++v )
		for ( int c=0;c<4;++c ) g_ViewPool[v]->cascadeFits[c]=SunCascadeFit_t();
	DestroyTarget(g_SunSkyTarget);
	g_ShadowResLevel=level; g_ShadowRes=kShadowResolution[level];
	InvalidateShadowDepthCaches();
}
void DetachLocalFace( LocalPage_t &page, LocalLight_t &local, int face, int owner )
{
	Assert(page.owners[local.slot[face]]==owner);
	page.owners[local.slot[face]]=-1; page.ownershipChanged=true;
	local.page[face]=local.slot[face]=-1; local.cache[face]=ShadowCache_t();
}

void ReleaseOwnerSlots( int owner )
{
	LocalLight_t &local=LightByOwner(owner);
	local.projectionNear=local.projectionFar=0;
	for ( int f=0;f<local.faceCount;++f )
	{
		if ( local.page[f]>=0 ) DetachLocalFace(g_Pages[local.page[f]],local,f,owner);
		else local.cache[f]=ShadowCache_t();
	}
}

void ReleaseBakedSlots()
{
	// Frame-boundary metadata detachment does not touch leased pixels. Waiting
	// for a whole shared page to become idle can starve forever while another
	// resident keeps rendering that page. Reuse is protected by work COW below.
	for ( int l=0;l<g_Locals.Count();++l )
	{
		LocalLight_t &local=g_Locals[l];
		if ( local.resident || !LocalHasSlots(local) ) continue;
		local.projectionNear=local.projectionFar=0;
		for ( int f=0;f<local.faceCount;++f )
		{
			if ( local.page[f]>=0 ) DetachLocalFace(g_Pages[local.page[f]],local,f,l);
			else local.cache[f]=ShadowCache_t();
		}
	}
	for ( int p=0;p<g_Pages.Count();++p )
	{
		bool empty=true;
		for ( int s=0;s<PageSlotCount();++s ) if ( g_Pages[p].owners[s]>=0 ) { empty=false; break; }
		if ( empty && g_Pages[p].work && PageTargetsIdle(p) ) EvictPage(p);
	}
}
bool CreatePage( CShadowViewData &data, int index )
{
	LocalPage_t &page=g_Pages[index];
	if ( page.work && page.clean && page.width>=page.requiredWidth && page.height>=page.requiredHeight ) return true;
	int width=MAX(page.width,g_ShadowRes.local), height=MAX(page.height,g_ShadowRes.local);
	// Allocate after the receiver has assigned every face, so a first-use page
	// and a growing page each create their final dimensions only once per view.
	while ( width<page.requiredWidth ) width*=2;
	while ( height<page.requiredHeight ) height*=2;
	const DX12ShadowTarget_t previous[3]={page.work,page.clean,page.rigid};
	DX12ShadowTarget_t next[3]={0,0,0};
	const char *suffix[3]={"work","static","rigid"};
	for ( int t=0;t<3;++t )
	{
		if ( t==2 && !previous[t] ) continue;
		char name[80]; V_snprintf(name,sizeof(name),"shadow_local_%u_%d_%s",g_MapGeneration,index,suffix[t]);
		next[t]=g_Lighting->CreateShadowDepthTarget(name,width,height);
		if ( !next[t] )
		{
			for ( int n=0;n<3;++n ) DestroyTarget(next[n]);
			return false;
		}
	}
	// Preserve every initialized chart before any receiver uses the new targets.
	// Backend copy/draw leases keep the old resources valid through their fence,
	// including a parent view that still samples the old work page.
	for ( int t=0;t<3;++t ) if ( previous[t] )
	{
		CopyDepthRect(data,next[t],previous[t],0,0,page.width,page.height);
		if ( ShadowWorkFailed() )
		{
			for ( int n=0;n<3;++n ) DestroyTarget(next[n]);
			return false;
		}
	}
	if ( previous[0] ) for ( int s=0;s<PageSlotCount();++s ) if ( page.owners[s]>=0 )
	{
		LocalLight_t &local=LightByOwner(page.owners[s]);
		for ( int f=0;f<local.faceCount;++f ) if ( local.page[f]==index && local.slot[f]==s )
		{
			ShadowCache_t &cache=local.cache[f];
			if ( cache.workTarget==previous[0] ) cache.workTarget=next[0];
			if ( cache.pendingWorkTarget==previous[0] ) cache.pendingWorkTarget=next[0];
			if ( cache.rigidTarget==previous[2] ) cache.rigidTarget=next[2];
			if ( cache.pendingRigidTarget==previous[2] ) cache.pendingRigidTarget=next[2];
			cache.footprintKnown=false; cache.pendingFootprintWorkTarget=0;
		}
	}
	// Spares of the old dimensions cannot be used for later full-page COW.
	for ( int i=g_PageSpares.Count()-1;i>=0;--i ) if ( g_PageSpares[i].page==index )
	{
		DestroyTarget(g_PageSpares[i].target); g_PageSpares.FastRemove(i);
	}
	DX12ShadowTarget_t oldWork=page.work, oldClean=page.clean, oldRigid=page.rigid;
	page.work=next[0]; page.clean=next[1]; page.rigid=next[2];
	page.width=width; page.height=height; page.ownershipChanged=false;
	DestroyTarget(oldWork); DestroyTarget(oldClean); DestroyTarget(oldRigid);
	return true;
}
void AssignPageSlot( int index, int slot, int owner, int face )
{
	LocalPage_t &page=g_Pages[index];
	LocalLight_t &light=LightByOwner(owner);
	page.owners[slot]=owner; light.page[face]=index; light.slot[face]=slot;
	page.requiredWidth=MAX(page.requiredWidth,(slot%g_ShadowRes.slots+1)*g_ShadowRes.local);
	page.requiredHeight=MAX(page.requiredHeight,(slot/g_ShadowRes.slots+1)*g_ShadowRes.local);
}
bool AllocateSlot( int owner, int face )
{
	VPROF_BUDGET( "ShadowMapsDX12::AllocateSlot", "Shadowmaps" );
	LocalLight_t &light=LightByOwner(owner);
	if ( light.page[face]>=0 ) return true;
	for ( int p=0;p<g_Pages.Count();++p )
	{
		for ( int s=0;s<PageSlotCount();++s ) if ( g_Pages[p].owners[s]<0 )
		{
			AssignPageSlot(p,s,owner,face);
			return true;
		}
	}
	// Reclaim only a complete inactive page with no outstanding replay/GPU lease.
	for ( int p=0;p<g_Pages.Count();++p ) if ( PageInactive(g_Pages[p]) && PageTargetsIdle(p) )
	{
		EvictPage(p);
		AssignPageSlot(p,0,owner,face); return true;
	}
	if ( g_Pages.Count()>=DX12_SHADOW_MAX_LOCAL_PAGES ) return false;
	int p=g_Pages.AddToTail();
	AssignPageSlot(p,0,owner,face); return true;
}
bool ParentSamples( DX12ShadowTarget_t target )
{
	for ( int v=0;v<g_ViewStack.Count();++v )
	{
		const CShadowViewData &parent=*g_ViewStack[v];
		if ( parent.packet.cascadeAtlasTarget==target || parent.packet.staticSunTarget==target ) return true;
		for ( int p=0;p<parent.targets.Count();++p ) if ( parent.targets[p]==target ) return true;
	}
	return false;
}
bool WritablePage( CShadowViewData &data, int pageIndex )
{
	VPROF_BUDGET( "ShadowMapsDX12::WritablePage", "Shadowmaps" );
	LocalPage_t &page=g_Pages[pageIndex];
	const bool parentSamples=ParentSamples(page.work);
	const bool ownershipCopy=page.ownershipChanged && !TargetIdle(page.work);
	if ( !parentSamples && !ownershipCopy ) { page.ownershipChanged=false; return true; }
	DX12ShadowTarget_t previous=page.work;
	DX12ShadowTarget_t next=0;
	for ( int i=0;i<g_PageSpares.Count();++i ) if ( g_PageSpares[i].page==pageIndex && TargetIdle(g_PageSpares[i].target) )
	{
		next=g_PageSpares[i].target; g_PageSpares.FastRemove(i); break;
	}
	if ( !next )
	{
		char name[80]; V_snprintf(name,sizeof(name),"shadow_local_%u_%d_nested_%u",g_MapGeneration,pageIndex,data.packet.viewGeneration);
		next=g_Lighting->CreateShadowDepthTarget(name,page.width,page.height);
		if ( !next )
		{
			for ( int p=0;p<g_Pages.Count();++p ) if ( p!=pageIndex && PageInactive(g_Pages[p]) && PageTargetsIdle(p) ) EvictPage(p);
			next=g_Lighting->CreateShadowDepthTarget(name,page.width,page.height);
		}
	}
	if ( !next ) return false;
	CopyDepthRect(data,next,previous,0,0,page.width,page.height);
	if ( ShadowWorkFailed() ) { DestroyTarget(next); return false; }
	++data.stats.pageCopies;
	if ( g_PageCopyFrame!=(uint32)gpGlobals->framecount )
	{
		g_PageCopyFrame=(uint32)gpGlobals->framecount;
		g_FramePageCopies=0;
	}
	++g_FramePageCopies;
	page.work=next; page.ownershipChanged=false;
	// This exact full-page copy preserves every chart, including a pending
	// earlier cube face. Transfer identities before any subsequent chart write.
	// Clean/rigid intermediates are not sampled by receiver packets. Their
	// ordered depth/copy commands retain separate leases, so only work needs
	// COW; each chart's rigidTarget identity deliberately remains page.rigid.
	for ( int s=0;s<PageSlotCount();++s ) if ( page.owners[s]>=0 )
	{
		LocalLight_t &local=LightByOwner(page.owners[s]);
		for ( int f=0;f<local.faceCount;++f ) if ( local.page[f]==pageIndex && local.slot[f]==s )
		{
			ShadowCache_t &cache=local.cache[f];
			// Force a full next overlay even if spare targets later cycle A->B->A.
			// Also invalidate an already-rendered pending cube face before commit.
			cache.footprintKnown=false; cache.pendingFootprintWorkTarget=0; cache.footprintCowInvalidated=true;
			if ( cache.workTarget==previous ) cache.workTarget=next;
			if ( cache.pendingWorkTarget==previous ) cache.pendingWorkTarget=next;
		}
	}
	SparePage_t spare; spare.page=pageIndex; spare.target=previous; g_PageSpares.AddToTail(spare);
	return true;
}

void SetupLightView( CViewSetup &setup, const Vector &origin, const Vector &forward, const Vector &up,
	const VMatrix &projection, float nearDepth, float farDepth, int size, bool ortho, float halfExtent, float tanHalfFov )
{
	setup=CViewSetup(); setup.origin=origin; VectorAngles(forward,up,setup.angles);
	setup.x=setup.y=setup.m_nUnscaledX=setup.m_nUnscaledY=0;
	setup.width=setup.height=setup.m_nUnscaledWidth=setup.m_nUnscaledHeight=size;
	setup.zNear=nearDepth; setup.zFar=farDepth; setup.zNearViewmodel=nearDepth; setup.zFarViewmodel=farDepth;
	setup.fov=setup.fovViewmodel=RAD2DEG(2*atanf(tanHalfFov)); setup.m_flAspectRatio=1;
	setup.m_bOrtho=ortho; setup.m_OrthoLeft=-halfExtent; setup.m_OrthoRight=halfExtent;
	setup.m_OrthoTop=-halfExtent; setup.m_OrthoBottom=halfExtent;
	setup.m_bDoBloomAndToneMapping=false;
	setup.m_bViewToProjectionOverride=true; setup.m_ViewToProjection=projection;
	// The engine camera convention is right/up/-forward, unlike the shared
	// +forward chart. Convert ONLY this engine projection; GPU records stay P*V.
	for ( int row=0;row<4;++row ) setup.m_ViewToProjection[row][2]=-projection[row][2];
}
int ChartCasterCompare( const ShadowChartCaster_t *a, const ShadowChartCaster_t *b )
{
	uintp x=(uintp)a->renderable,y=(uintp)b->renderable;
	if ( x!=y ) return x<y ? -1 : 1;
	if ( a->immutable!=b->immutable ) return a->immutable ? 1 : -1;
	return a->staticProp==b->staticProp ? 0 : a->staticProp ? 1 : -1;
}
struct ShadowFaceJob_t
{
	const CShadowViewData *data;
	const ShadowCasterVolume_t *volume;
	ShadowFaceCandidates_t *output;
};

void CollectFaceJob( ShadowFaceJob_t &job )
{
	const CShadowViewData &data=*job.data;
	ShadowFaceCandidates_t &out=*job.output;
	out.keys.RemoveAll();
	out.drawOrder.RemoveAll();
	int count=data.drawCandidateFirst>=0 ? data.drawCandidateCount : data.dynamicIndices.Count();
	bool ordered=true;
	for ( int i=0;i<count;++i )
	{
		int index=data.drawCandidateFirst>=0 ? data.casterIndices[data.drawCandidateFirst+i] : data.dynamicIndices[i];
		const ShadowMapSceneCaster_t &caster=data.casters[index];
		if ( !BoxInVolume(*job.volume,caster.mins,caster.maxs) ) continue;
		out.drawOrder.AddToTail(index);
		const ShadowChartCaster_t &entry=data.casterKeys[index];
		if ( out.keys.Count() && ChartCasterCompare(&out.keys.Tail(),&entry)>0 ) ordered=false;
		out.keys.AddToTail(entry);
	}
	if ( !ordered )
		std::sort( out.keys.Base(), out.keys.Base()+out.keys.Count(),
			[]( const ShadowChartCaster_t &a, const ShadowChartCaster_t &b ) { return ChartCasterCompare(&a,&b)<0; } );
}

void UseFaceCandidates( CShadowViewData &data, ShadowFaceCandidates_t &face )
{
	data.dynamicFaceDrawOrder.Swap(face.drawOrder);
	data.localFaceCasters.Swap(face.keys);
}

void CollectLocalFaceCasters( CShadowViewData &data, const ShadowCasterVolume_t &volume )
{
	VPROF_BUDGET( "ShadowMapsDX12::CollectLocalFaceCasters", "Shadowmaps" );
	ShadowFaceJob_t job={ &data, &volume, &data.cubeFaces[0] };
	CollectFaceJob(job);
	UseFaceCandidates(data,*job.output);
}

// Only the viewmodel bracket has an AABB enclosing *every* gather point.
// Main-view detail cards can gather at a lighting origin outside the camera
// frustum. Don't cull those cube faces based on screen visibility.
unsigned ViewModelCubeFaceMask( const CShadowViewData &data, const Vector &origin, float planeToTexel )
{
	if ( data.kind!=SHADOWMAP_VIEW_VIEWMODEL || !data.selfCasters.Count() ) return 63;
	Vector lo=data.selfReceiverMins-origin, hi=data.selfReceiverMaxs-origin;
	if ( !lo.IsValid() || !hi.IsValid() || !(planeToTexel>0) ) return 63;
	Vector extent;
	for ( int a=0;a<3;++a )
	{
		if ( lo[a]>hi[a] ) return 63;
		extent[a]=MAX(fabsf(lo[a]),fabsf(hi[a]));
	}
	// A biased point moves by 0.5*r/planeToTexel. A PCF seam tap adds
	// at most two texels along each transverse face axis, scaled by the
	// biased axial depth. Enclose both and leave slack for raster rounding.
	const float pad=1.0f+8.0f*extent.Length()/planeToTexel;
	lo-=Vector(pad,pad,pad); hi+=Vector(pad,pad,pad);
	unsigned mask=0;
	for ( int a=0;a<3;++a )
	{
		int b=(a+1)%3,c=(a+2)%3;
		float transverse=MAX(0.0f,MAX(MAX(lo[b],-hi[b]),MAX(lo[c],-hi[c])));
		if ( hi[a]>=transverse ) mask|=1u<<(2*a);
		if ( -lo[a]>=transverse ) mask|=2u<<(2*a);
	}
	return mask;
}

bool CollectCachedCubeFaces( CShadowViewData &data, const LocalLight_t &local, unsigned mask )
{
	static ConVarRef threaded("r_threaded_renderables");
	if ( local.faceCount!=6 || data.drawCandidateCount<64 || !threaded.GetBool() ) return false;
	ShadowFaceJob_t jobs[6];
	int n=0;
	for ( int f=0;f<6;++f )
	{
		if ( !(mask&(1u<<f)) ) continue;
		if ( !local.cache[f].valid ) return false;
		jobs[n++]={ &data, &local.faceVolumes[f], &data.cubeFaces[f] };
	}
	// Each worker uses only frozen receiver bounds/keys and its own vectors.
	// Join before any draw or target update; callbacks stay on the caller.
	if ( n<2 ) return false;
	ParallelProcess("ShadowMapsDX12::CubeFaces",jobs,n,&CollectFaceJob,NULL,NULL,3);
	return true;
}
bool SameDetailOrientation( const ShadowMapDetailOrientation_t &a, const ShadowMapDetailOrientation_t &b )
{
	return a.m_nGeneration==b.m_nGeneration && a.m_vecViewOrigin==b.m_vecViewOrigin &&
		a.m_vecViewForward==b.m_vecViewForward && a.m_vecViewRight==b.m_vecViewRight && a.m_vecViewUp==b.m_vecViewUp;
}
bool ReuseCommittedChart( const CShadowViewData &data, const ShadowCache_t &cache, DX12ShadowTarget_t work,
	uint32 slotGeneration, bool billboards, uint32 detailGeneration )
{
	VPROF_BUDGET( "ShadowMapsDX12::ReuseCommittedChart", "Shadowmaps" );
	if ( !cache.valid || cache.pending || cache.committedFrame<0 || cache.committedFrame==gpGlobals->framecount || !cache.reusableContent ||
		cache.workTarget!=work || cache.staticGeneration!=g_StaticGeneration ||
		cache.slotGeneration!=slotGeneration || cache.registrationGeneration!=g_CasterRegistrationGeneration ||
		cache.detailGeneration!=detailGeneration || cache.hadBillboards!=billboards ||
		(billboards && !SameDetailOrientation(cache.detail,data.detail)) ||
		cache.dynamicCasters.Count()!=data.localFaceCasters.Count() ) return false;
	// Detail cards in a shadow chart are the receiver orientation snapshot only
	// (no sway). A matching snapshot is already in the retained depth.
	for ( int i=0;i<cache.dynamicCasters.Count();++i )
	{
		const ShadowChartCaster_t &old=cache.dynamicCasters[i], &now=data.localFaceCasters[i];
		if ( ChartCasterCompare(&old,&now) || !old.certified || !now.certified ||
			old.contentBytes!=now.contentBytes ||
			memcmp(cache.content.Base()+old.contentFirst,data.casterContent.Base()+now.contentFirst,now.contentBytes) ) return false;
	}
	return true;
}
bool ReuseLocalChart( const CShadowViewData &data, const ShadowCache_t &cache, const LocalPage_t &page,
	float nearDepth, float farDepth, bool billboards, uint32 detailGeneration )
{
	VPROF_BUDGET( "ShadowMapsDX12::ReuseLocalChart", "Shadowmaps" );
	// Keep the established Source once-per-frame state boundary unchanged.
	// Certification is an additional shortcut only on a later frame.
	if ( cache.valid && !cache.pending && cache.committedFrame==gpGlobals->framecount &&
		cache.workTarget==page.work && cache.view.zNear==nearDepth && cache.view.zFar==farDepth &&
		cache.staticGeneration==g_StaticGeneration && cache.slotGeneration==page.generation &&
		cache.detailGeneration==detailGeneration && cache.committedNotifications==cache.notifications &&
		cache.hadBillboards==billboards && (!billboards || SameDetailOrientation(cache.detail,data.detail)) &&
		cache.dynamicCasters.Count()==data.localFaceCasters.Count() )
	{
		for ( int i=0;i<cache.dynamicCasters.Count();++i )
			if ( ChartCasterCompare(&cache.dynamicCasters[i],&data.localFaceCasters[i]) ) return false;
		return true;
	}
	return cache.view.zNear==nearDepth && cache.view.zFar==farDepth &&
		ReuseCommittedChart(data,cache,page.work,page.generation,billboards,detailGeneration);
}
void CaptureChartContent( CShadowViewData &data, ShadowCache_t &cache, DX12ShadowTarget_t work )
{
	cache.pendingDetail=data.detail; cache.pendingWorkTarget=work;
	cache.pendingContentGeneration=data.casterContentGeneration;
	cache.pendingDynamicCasters.RemoveAll(); cache.pendingContent.RemoveAll();
	cache.pendingRigidCasters=false; cache.pendingOverlayCasters=false;
	int oldIndex=0;
	for ( int i=0;i<data.localFaceCasters.Count();++i )
	{
		ShadowChartCaster_t key=data.localFaceCasters[i];
		int source=key.contentFirst;
		while ( oldIndex<cache.dynamicCasters.Count() && ChartCasterCompare(&cache.dynamicCasters[oldIndex],&key)<0 ) ++oldIndex;
		bool sameCaster=oldIndex<cache.dynamicCasters.Count() && !ChartCasterCompare(&cache.dynamicCasters[oldIndex],&key);
		key.stableAtCommit=false; key.layerRigid=false;
		if ( sameCaster )
		{
			const ShadowChartCaster_t &old=cache.dynamicCasters[oldIndex++];
			key.stableAtCommit=key.certified && old.certified && key.registrationRevision==old.registrationRevision &&
				key.contentBytes==old.contentBytes &&
				!memcmp(cache.content.Base()+old.contentFirst,data.casterContent.Base()+source,key.contentBytes);
			// A key that changed at the previous commit is still an overlay
			// input, even if this one sample happens to coincide (tick cadence).
			key.layerRigid=key.stableAtCommit && old.stableAtCommit;
		}
		data.casters[key.casterIndex].rigid=key.layerRigid;
		if ( key.layerRigid ) cache.pendingRigidCasters=true;
		else cache.pendingOverlayCasters=true;
		key.contentFirst=cache.pendingContent.Count();
		if ( key.contentBytes )
		{
			int first=cache.pendingContent.AddMultipleToTail(key.contentBytes);
			memcpy(cache.pendingContent.Base()+first,data.casterContent.Base()+source,key.contentBytes);
		}
		cache.pendingDynamicCasters.AddToTail(key);
	}
}
void AddReportVolume( CShadowViewData &data, int id, const ShadowCasterVolume_t &volume )
{
	VPROF_BUDGET( "ShadowMapsDX12::AddReportVolume", "Shadowmaps" );
	ShadowVolumeReport_t report; report.light=id; report.volume=volume; data.volumes.AddToTail(report);
}
bool CreateSunTarget( DX12ShadowTarget_t &target, const char *name, int size )
{
	if ( !target ) target=g_Lighting->CreateShadowDepthTarget(name,size,size);
	return target!=0;
}
bool WritableSunTarget( CShadowViewData &data, DX12ShadowTarget_t &work, int size, ShadowCache_t *caches, int count )
{
	if ( !ParentSamples(work) ) return true;
	DX12ShadowTarget_t next=0;
	for ( int i=0;i<g_SunSpares.Count();++i ) if ( g_SunSpares[i].size==size && TargetIdle(g_SunSpares[i].target) )
	{
		next=g_SunSpares[i].target; g_SunSpares.FastRemove(i); break;
	}
	if ( !next )
	{
		char name[80]; V_snprintf(name,sizeof(name),"shadow_sun_nested_%u",data.packet.viewGeneration);
		next=g_Lighting->CreateShadowDepthTarget(name,size,size);
	}
	if ( !next ) return false;
	const DX12ShadowTarget_t previous=work;
	// The single-cache caller is the whole static-sun target. A pending clean
	// rebuild overwrites every texel in RenderChart: either RenderDepth clears
	// work directly, or its rebuilt clean target is restored over all of work.
	// Preserve the old pixels for every other case (especially cascade atlases).
	const bool overwriteWholeTarget=count==1 && caches[0].pending && !caches[0].pendingReady && !caches[0].pendingClean;
	if ( !overwriteWholeTarget ) CopyDepthRect(data,next,previous,0,0,size);
	if ( ShadowWorkFailed() ) { DestroyTarget(next); return false; }
	for ( int c=0;c<count;++c )
	{
		ShadowCache_t &cache=caches[c];
		if ( cache.workTarget==previous ) cache.workTarget=next;
		if ( cache.pendingWorkTarget==previous ) cache.pendingWorkTarget=next;
		cache.footprintKnown=false; cache.pendingFootprintWorkTarget=0; cache.footprintCowInvalidated=true;
	}
	work=next;
	SpareSunTarget_t spare; spare.size=size; spare.target=previous; g_SunSpares.AddToTail(spare);
	return true;
}
// The entry sky is map geometry. Dynamic caster movement requires another
// depth pass, not another projection of the same triangles.
void ProjectSunSkyMesh( ProjectedSkyMesh_t &mesh, const float matrix[16], int region )
{
	mesh.positions.RemoveAll();
	VMatrix clip; memcpy(&clip[0][0],matrix,sizeof(mesh.matrix));
	for ( int e=0;e<g_SunSky.entryFaces.Count();++e )
	{
		const SunSkyFace_t &face=g_SunSky.faces[g_SunSky.entryFaces[e]];
		if ( region>=0 && face.region!=region ) continue;
		const Vector *polygon=&g_SunSky.vertices[face.firstVertex];
		for ( int v=1;v+1<face.vertexCount;++v )
		{
			const Vector *corners[3]={ polygon, polygon+v, polygon+v+1 };
			for ( int c=0;c<3;++c )
			{
				Vector4D position; Vector4DMultiplyPosition(clip,*corners[c],position);
				const int first=mesh.positions.AddMultipleToTail(4);
				memcpy(mesh.positions.Base()+first,position.Base(),4*sizeof(float));
			}
		}
	}
	memcpy(mesh.matrix,matrix,sizeof(mesh.matrix));
	mesh.map=g_MapCounter; mesh.region=region; mesh.travel=g_SunSky.travel;
}
bool BuildSunSkyClip( CShadowViewData &data, const ShadowCache_t &cache, int chartLight, DX12ShadowSkyClip &skyClip )
{
	VPROF_BUDGET( "ShadowMapsDX12::BuildSunSkyClip", "Shadowmaps" );
	if ( data.sunSkyRegion==kSunSkyClipOff ) return false;
	ProjectedSkyMesh_t &mesh=data.skyMesh[~uint32(chartLight) % ARRAYSIZE(data.skyMesh)];
	if ( mesh.map!=g_MapCounter || mesh.region!=data.sunSkyRegion || mesh.travel!=g_SunSky.travel ||
		memcmp(mesh.matrix,cache.pendingMatrix,sizeof(mesh.matrix)) )
		ProjectSunSkyMesh(mesh,cache.pendingMatrix,data.sunSkyRegion);
	if ( !mesh.positions.Count() ) return false;
	if ( !CreateSunTarget(g_SunSkyTarget,"shadow_sun_sky_clip",MAX(g_ShadowRes.csm,g_ShadowRes.sun)) || !data.Lease(g_SunSkyTarget) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
	skyClip.target=g_SunSkyTarget; skyClip.clipPositions=mesh.positions.Base(); skyClip.vertexCount=mesh.positions.Count()/4;
	skyClip.depthBias=kSunSkyClipBiasUnits/(cache.pendingDepth[1]-cache.pendingDepth[0]);
	return true;
}
bool RenderDepth( CShadowViewData &data, DX12ShadowTarget_t target, int x, int y, int size,
	const CViewSetup &lightView, const ShadowCasterVolume_t &volume, bool clear, bool world, bool immutable, bool dynamic, bool detail,
	bool orientedDetail = false, ShadowMapDynamicLayer_t dynamicLayer = SHADOWMAP_DYNAMIC_ALL,
	ShadowMapDepthFootprint_t *footprint = NULL, CShadowMapRopeFootprint *ropeFootprint = NULL, const DX12ShadowSkyClip *skyClip = NULL )
{
	VPROF_BUDGET( "ShadowMapsDX12::RenderDepth", "Shadowmaps" );
	if ( !data.Lease(target) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
	++g_FrameDepthRenders;
	++data.stats.depthRenders;
	ShadowMapDepthScene_t scene;
	scene.lightView=lightView; scene.receiverView=data.receiver; scene.volume=volume; scene.detail=data.detail; scene.detail.m_nShadowSkyRegion=skyClip ? data.sunSkyRegion : -1;
	scene.casters=&data.casters; scene.lighting=g_Lighting; scene.target=target;
	// Clean depth already retains the static world/props across frames. Don't
	// distribute those props to every moving overlay; gather them on a clean
	// miss only. All faces of a local share its ordered influence candidates.
	Assert( !immutable || !dynamic );
	scene.candidateIndices=&data.dynamicFaceDrawOrder;
	if ( immutable )
	{
		scene.candidateIndices=&data.immutableIndices;
		if ( data.cleanLight )
		{
			if ( !data.cleanLightCollected )
			{
				data.lightImmutableIndices.RemoveAll();
				for ( int i=0;i<data.immutableIndices.Count();++i )
				{
					int index=data.immutableIndices[i];
					const ShadowMapSceneCaster_t &caster=data.casters[index];
					if ( ShadowMapScene_VolumeIntersectsBox(*data.cleanLight,caster.mins,caster.maxs) && !ShadowCasterHousesLight(caster,data.cleanLightOrigin) )
						data.lightImmutableIndices.AddToTail(index);
				}
				data.cleanLightCollected=true;
			}
			scene.candidateIndices=&data.lightImmutableIndices;
		}
	}
	scene.candidateFirst=0;
	scene.candidateCount=(immutable || dynamic) ? scene.candidateIndices->Count() : 0;
	scene.x=x; scene.y=y; scene.size=size; scene.clear=clear;
	scene.drawWorld=world; scene.drawStatic=immutable; scene.drawDynamic=dynamic; scene.drawDetail=detail; scene.orientedDetail=orientedDetail; scene.instanceCasters=r_shadowmap_instancing.GetBool();
	scene.dynamicLayer=dynamicLayer;
	scene.overlayCasterDraws=dynamic ? &data.stats.overlayCasterDraws : NULL;
	if ( dynamicLayer==SHADOWMAP_DYNAMIC_RIGID ) scene.overlayCasterDraws=NULL;
	scene.overlayFootprint=footprint;
	scene.overlayRopeFootprint=ropeFootprint;
	scene.skyClip=skyClip; scene.skyRegion=skyClip ? data.sunSkyRegion : -1;
	{
		VPROF_BUDGET( "ShadowMapsDX12::RenderDepth.DrawScene", "Shadowmaps" );
		ViewRender_DrawShadowMapScene(scene);
	}
	if ( world || immutable || (detail && !orientedDetail) ) ++data.stats.staticRedraws;
	if ( dynamic || (detail && orientedDetail) ) ++data.stats.dynamicRedraws;
	return true;
}

void StartChart( ShadowCache_t &cache, const float matrix[16], const float depth[4], const CViewSetup &setup,
	const ShadowCasterVolume_t &volume, bool rebuild, bool dynamic, bool billboards, uint32 detailGeneration, uint32 slotGeneration )
{
	cache.pending=true; cache.pendingReady=false; cache.pendingClean=!rebuild;
	cache.pendingRopeFootprint=NULL;
	cache.pendingDynamic=dynamic; cache.pendingBillboards=billboards;
	cache.pendingStaticGeneration=g_StaticGeneration; cache.pendingDetailGeneration=detailGeneration; cache.pendingSlotGeneration=slotGeneration;
	// Capture before any clean/overlay draw, including callbacks from DrawModel.
	cache.pendingNotifications=cache.notifications;
	cache.pendingWorkTarget=0;
	cache.pendingRigidReady=false; cache.pendingRigidInputsInvalidated=false; cache.pendingRigidTarget=0;
	cache.pendingRigidCasters=false; cache.pendingOverlayCasters=false;
	cache.pendingRegistrationGeneration=g_CasterRegistrationGeneration;
	memcpy(cache.pendingMatrix,matrix,sizeof(cache.pendingMatrix));
	if ( depth ) memcpy(cache.pendingDepth,depth,sizeof(cache.pendingDepth));
	cache.pendingView=setup; cache.pendingVolume=volume;
}

// Only retained-layer casters participate in this proof. An actor's draw-time
// notification must not invalidate an unrelated sleeping prop's rigid layer.
// Handle resolution and per-entity registration stamps protect removal/re-add
// without invalidating unchanged rigids when an uncertain actor is registered.
bool PendingRigidInputsUnchanged( const ShadowCache_t &cache, ShadowRigidChange_t *change = NULL )
{
	uint32 failure=cache.pendingRigidInputsInvalidated ? RIGID_PROOF_INVALIDATED :
		(cache.pendingStaticGeneration!=g_StaticGeneration ? RIGID_CLEAN_CHANGED : 0);
	for ( int i=0;i<cache.pendingDynamicCasters.Count() && !failure;++i )
	{
		const ShadowChartCaster_t &key=cache.pendingDynamicCasters[i];
		if ( !key.layerRigid ) continue;
		C_BaseEntity *entity=key.entity.Get();
		if ( !entity ) failure=RIGID_MEMBERSHIP_CHANGED;
		else if ( entity->GetShadowDepthRegistrationRevision()!=key.registrationRevision ) failure=RIGID_REGISTRATION_CHANGED;
		else if ( entity->GetShadowDepthRevision()!=key.notificationRevision ) failure=RIGID_DRAW_NOTIFICATION;
		if ( failure && change ) change->entity=key.entity;
	}
	if ( change ) change->flags|=failure;
	return failure==0;
}
uint32 RigidEntityChangedFields( const unsigned char *old, const unsigned char *now )
{
	uint32 fields=0;
	// Only executed after an actual key mismatch, never on the warm path.
	if ( memcmp(old+offsetof(ShadowRigidEntityKey_t,renderToWorld),now+offsetof(ShadowRigidEntityKey_t,renderToWorld),
		offsetof(ShadowRigidEntityKey_t,modulation)-offsetof(ShadowRigidEntityKey_t,renderToWorld)) ) fields|=1;
	if ( memcmp(old,now,sizeof(void *)) ||
		memcmp(old+offsetof(ShadowRigidEntityKey_t,entitySerial),now+offsetof(ShadowRigidEntityKey_t,entitySerial),4*sizeof(int)) ) fields|=4;
	if ( memcmp(old+offsetof(ShadowRigidEntityKey_t,modulation),now+offsetof(ShadowRigidEntityKey_t,modulation),3*sizeof(float)) ||
		memcmp(old+offsetof(ShadowRigidEntityKey_t,mode),now+offsetof(ShadowRigidEntityKey_t,mode),5*sizeof(int)) ||
		memcmp(old+offsetof(ShadowRigidEntityKey_t,color),now+offsetof(ShadowRigidEntityKey_t,color),sizeof(color32)) ) fields|=8;
	if ( memcmp(old+offsetof(ShadowRigidEntityKey_t,drawEntities),now+offsetof(ShadowRigidEntityKey_t,drawEntities),6*sizeof(int)) ) fields|=16;
	return fields;
}
bool RigidLayerMatches( const ShadowCache_t &cache, DX12ShadowTarget_t rigid, ShadowRigidChange_t &change )
{
	if ( !cache.rigidValid ) change.flags|=cache.rigidInvalidReason ? cache.rigidInvalidReason : RIGID_NO_LAYER;
	if ( cache.rigidTarget!=rigid ) change.flags|=RIGID_TARGET_CHANGED;
	if ( cache.staticGeneration!=cache.pendingStaticGeneration ) change.flags|=RIGID_CLEAN_CHANGED;
	if ( cache.slotGeneration!=cache.pendingSlotGeneration ) change.flags|=RIGID_SLOT_CHANGED;
	if ( memcmp(cache.matrix,cache.pendingMatrix,sizeof(cache.matrix)) ) change.flags|=RIGID_PROJECTION_CHANGED;
	if ( memcmp(cache.depth,cache.pendingDepth,sizeof(cache.depth)) ) change.flags|=RIGID_DEPTH_CHANGED;
	// A changing clean chart or rejected draw proof already requires the full
	// overlay; do not scan unchanged rigid keys merely to diagnose another reason.
	if ( change.flags & ~(RIGID_NO_LAYER|RIGID_TARGET_CHANGED) ) return false;
	int oldIndex=0, newIndex=0;
	for ( ;; )
	{
		while ( oldIndex<cache.dynamicCasters.Count() && !cache.dynamicCasters[oldIndex].layerRigid ) ++oldIndex;
		while ( newIndex<cache.pendingDynamicCasters.Count() && !cache.pendingDynamicCasters[newIndex].layerRigid ) ++newIndex;
		bool oldEnd=oldIndex==cache.dynamicCasters.Count(), newEnd=newIndex==cache.pendingDynamicCasters.Count();
		if ( oldEnd || newEnd )
		{
			if ( oldEnd!=newEnd )
			{
				change.flags|=RIGID_MEMBERSHIP_CHANGED;
				change.entity=oldEnd ? cache.pendingDynamicCasters[newIndex].entity : cache.dynamicCasters[oldIndex].entity;
			}
			return change.flags==0;
		}
		const ShadowChartCaster_t &old=cache.dynamicCasters[oldIndex++], &now=cache.pendingDynamicCasters[newIndex++];
		if ( ChartCasterCompare(&old,&now) || old.contentBytes!=now.contentBytes )
		{
			change.flags|=RIGID_MEMBERSHIP_CHANGED; change.entity=now.entity; return false;
		}
		if ( old.registrationRevision!=now.registrationRevision )
		{
			change.flags|=RIGID_REGISTRATION_CHANGED; change.entity=now.entity; return false;
		}
		const unsigned char *oldBytes=cache.content.Base()+old.contentFirst, *newBytes=cache.pendingContent.Base()+now.contentFirst;
		if ( memcmp(oldBytes,newBytes,now.contentBytes) )
		{
			if ( memcmp(oldBytes,newBytes,sizeof(ShadowRigidEntityKey_t)) )
			{
				change.flags|=RIGID_ENTITY_CHANGED; change.keyFields=RigidEntityChangedFields(oldBytes,newBytes);
			}
			if ( memcmp(oldBytes+sizeof(ShadowRigidEntityKey_t),newBytes+sizeof(ShadowRigidEntityKey_t),
				now.contentBytes-sizeof(ShadowRigidEntityKey_t)) ) change.flags|=RIGID_MATERIAL_CHANGED;
			change.entity=now.entity; return false;
		}
	}
}
void RecordRigidEvent( const CShadowViewData &data, int light, int face, int action, const ShadowRigidChange_t &change )
{
	ShadowRigidEvent_t event;
	event.kind=data.kind; event.light=light; event.face=face; event.action=action; event.change=change;
	g_FrameRigidEvents.AddToTail(event);
}
CShadowMapRopeFootprint *AcquireRopeFootprint( ShadowCache_t &cache, int size )
{
	for ( int i=0;i<cache.ropeFootprintPool.Count();++i )
	{
		CShadowMapRopeFootprint *record=cache.ropeFootprintPool[i].GetObject();
		if ( record->CanReset() ) { record->Reset(cache.pendingMatrix,size); return record; }
	}
	CShadowMapRopeFootprint *record=new CShadowMapRopeFootprint;
	cache.ropeFootprintPool[cache.ropeFootprintPool.AddToTail()]=record;
	record->Release(); // Transfer the initial reference to the sharing pool entry.
	record->Reset(cache.pendingMatrix,size);
	return record;
}

bool RenderChart( CShadowViewData &data, ShadowCache_t &cache, DX12ShadowTarget_t clean, DX12ShadowTarget_t work,
	int x, int y, int size, DX12ShadowTarget_t *rigid, int rigidWidth, int rigidHeight, const char *rigidName, int chartLight = -5, int chartFace = 0 )
{
	VPROF_BUDGET( "ShadowMapsDX12::RenderChart", "Shadowmaps" );
	if ( !cache.pending || cache.pendingReady ) return true;
	bool baseRebuilt=!cache.pendingClean;
	// Every caster pass of a sun chart (clean, rigid, overlay) is clipped by the same sky map.
	DX12ShadowSkyClip skyClip, *sunSkyClip=NULL;
	if ( chartLight<0 && BuildSunSkyClip(data,cache,chartLight,skyClip) ) sunSkyClip=&skyClip;
	if ( ShadowWorkFailed() ) return false;
	// Required work is synchronous; no throttling or deferred visible updates.
	if ( !cache.pendingClean )
	{
		VPROF_BUDGET( "ShadowMapsDX12::RenderChart.CleanDepth", "Shadowmaps" );
		cache.rigidValid=false;
		// Moving casters belong to the work overlay, never to its reusable clean source.
		if ( !RenderDepth(data,clean,x,y,size,cache.pendingView,cache.pendingVolume,true,true,true,false,
			DetailObjectSystem()->HasShadowCasters(cache.pendingVolume,false),false,SHADOWMAP_DYNAMIC_ALL,NULL,NULL,sunSkyClip) ) return false;
		cache.pendingClean=true;
	}
	DX12ShadowTarget_t source=clean;
	ShadowMapDynamicLayer_t overlayLayer=SHADOWMAP_DYNAMIC_ALL;
	bool overlayDynamic=cache.pendingDynamic;
	DX12ShadowTarget_t rigidTarget=rigid && *rigid ? *rigid : 0;
	cache.pendingRigidTarget=rigidTarget;
	ShadowRigidChange_t change;
	bool inputsUnchanged=rigid && PendingRigidInputsUnchanged(cache,&change);
	bool matches=inputsUnchanged && rigidTarget && RigidLayerMatches(cache,rigidTarget,change);
	// Do not build an extra layer for a currently changing chart. The normal
	// complete overlay commits current keys while stable peers qualify for the
	// intermediate. All changing inputs still draw in the current overlay.
	uint32 warmingFlags=RIGID_NO_LAYER|RIGID_TARGET_CHANGED;
	if ( !cache.rigidValid ) warmingFlags|=RIGID_MEMBERSHIP_CHANGED;
	bool stableInputs=cache.valid && !(change.flags & ~warmingFlags);
	if ( inputsUnchanged && cache.pendingRigidCasters && (matches || stableInputs) )
	{
		if ( !matches )
		{
			VPROF_BUDGET( "ShadowMapsDX12::RenderChart.RigidDepth", "Shadowmaps" );
			if ( !rigidTarget )
			{
				*rigid=g_Lighting->CreateShadowDepthTarget(rigidName,rigidWidth,rigidHeight);
				rigidTarget=*rigid;
				if ( !rigidTarget ) return Fail(SHADOWMAP_ERR_RESIDENCY);
			}
			baseRebuilt=true;
			CopyDepthRect(data,rigidTarget,clean,x,y,size);
			if ( ShadowWorkFailed() ) return false;
			if ( cache.pendingRigidCasters && !RenderDepth(data,rigidTarget,x,y,size,cache.pendingView,cache.pendingVolume,
				false,false,false,true,false,false,SHADOWMAP_DYNAMIC_RIGID,NULL,NULL,sunSkyClip) ) return false;
			++data.stats.rigidLayerRebuilds;
			++g_FrameRigidLayerRebuilds;
			RecordRigidEvent(data,chartLight,chartFace,0,change);
		}
		// Private PSOs force D32 <=/write, fixed bias, no color or stencil:
		// min(clean,rigid,uncertain) is identical to the original draw union.
		// The persistent intermediate is clean + certified rigid casters only.
		// Receiver packets never sample it; their independently protected work
		// chart is restored before the ordinary dynamic/detail overlay.
		source=rigidTarget; overlayLayer=SHADOWMAP_DYNAMIC_OVERLAY;
		overlayDynamic=cache.pendingOverlayCasters;
		cache.pendingRigidTarget=rigidTarget; cache.pendingRigidReady=true;
	}
	else if ( rigid )
	{
		if ( !cache.pendingRigidCasters ) change.flags|=RIGID_NO_CASTERS;
		++data.stats.rigidLayerBypasses;
		RecordRigidEvent(data,chartLight,chartFace,1,change);
	}
	// Work outside the previous overlay is already identical to this unchanged
	// clean/rigid base. Restore ONLY old pixels, then draw the whole new overlay.
	const bool ropePending=cache.ropeFootprint.GetObject() && !cache.ropeFootprint->IsComplete();
	ShadowTileRect_t previous={0,0,size,size};
	if ( cache.footprintKnown ) previous=cache.footprint;
	uint32 previousReasons=cache.footprintReasons;
	bool ropeCovered=!ropePending;
	if ( cache.footprintKnown && cache.ropeFootprint.GetObject() && !ropePending )
	{
		const ShadowMapDepthFootprint_t &rope=cache.ropeFootprint->GetFootprint();
		previous.x0=MIN(previous.x0,rope.x0); previous.y0=MIN(previous.y0,rope.y0);
		previous.x1=MAX(previous.x1,rope.x1); previous.y1=MAX(previous.y1,rope.y1);
		previousReasons|=rope.reasons;
	}
	else if ( ropePending )
	{
		int rx0,ry0,rx1,ry1; bool ropeFull; uint32 ropeReasons=0;
		if ( cache.ropeFootprint->CopyConservative(rx0,ry0,rx1,ry1,ropeFull,ropeReasons) )
		{
			previous.x0=MIN(previous.x0,rx0); previous.y0=MIN(previous.y0,ry0);
			previous.x1=MAX(previous.x1,rx1); previous.y1=MAX(previous.y1,ry1);
			previousReasons|=ropeReasons|SHADOWMAP_FOOTPRINT_QUEUED_ROPE|(ropeFull?SHADOWMAP_FOOTPRINT_QUEUED_ROPE:0);
			ropeCovered=true;
		}
		else previousReasons|=SHADOWMAP_FOOTPRINT_ROPE|SHADOWMAP_FOOTPRINT_QUEUED_ROPE;
	}
	const bool unknownPrev=!cache.valid || !cache.footprintKnown || !ropeCovered;
	const bool changedMatrix=memcmp(cache.matrix,cache.pendingMatrix,sizeof(cache.matrix))!=0;
	const bool changedDepth=memcmp(cache.depth,cache.pendingDepth,sizeof(cache.depth))!=0;
	const bool changedSlot=cache.slotGeneration!=cache.pendingSlotGeneration || (cache.footprintKnown &&
		(cache.footprintChart.x0!=x || cache.footprintChart.y0!=y || cache.footprintChart.x1!=x+size || cache.footprintChart.y1!=y+size));
	const bool changedTarget=cache.footprintWorkTarget!=work, changedSource=cache.footprintSource!=source;
	const bool rebuilt=baseRebuilt || cache.staticGeneration!=cache.pendingStaticGeneration;
	const bool partial=!(unknownPrev || rebuilt || changedMatrix || changedDepth || changedSlot || changedTarget || changedSource);
	ShadowTileRect_t restore={0,0,size,size};
	if ( partial ) restore=previous;
	const int width=restore.x1-restore.x0, height=restore.y1-restore.y0;
	Assert(source!=work || (!overlayDynamic && !cache.pendingBillboards));
	if ( width>0 && height>0 && source!=work )
	{
		if ( !data.Lease(work) || !data.Lease(source) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
		{
			CMatRenderContextPtr pRenderContext( materials );
			PIXEVENT( pRenderContext, "Depth restore" );
			g_Lighting->CopyShadowDepthRect(work,source,x+restore.x0,y+restore.y0,x+restore.x0,y+restore.y0,width,height);
		}
		++data.stats.depthCopies;
		data.stats.footprintRestorePixels+=uint64(width)*height;
		data.stats.depthCopyPixels+=uint64(width)*height;
		g_FrameDepthCopyPixels+=uint64(width)*height;
		if ( width==size && height==size )
		{
			++data.stats.fullRestores;
			ShadowFullRestoreReasons_t &r=data.stats.fullRestoreReasons;
			r.unknownPrev+=unknownPrev; r.rebuild+=rebuilt; r.matrix+=changedMatrix; r.depth+=changedDepth;
			r.slot+=changedSlot; r.target+=changedTarget; r.source+=changedSource; r.cow+=cache.footprintCowInvalidated;
			const uint32 why=previousReasons;
			r.rope+=(why&SHADOWMAP_FOOTPRINT_ROPE)!=0; r.customDraw+=(why&SHADOWMAP_FOOTPRINT_CUSTOM_DRAW)!=0;
			r.nonfinite+=(why&SHADOWMAP_FOOTPRINT_NONFINITE)!=0; r.wNonPositive+=(why&SHADOWMAP_FOOTPRINT_W_NONPOSITIVE)!=0;
			r.invalidBounds+=(why&SHADOWMAP_FOOTPRINT_INVALID_BOUNDS)!=0; r.unknownGeometry+=(why&SHADOWMAP_FOOTPRINT_UNKNOWN)!=0;
			r.queuedRope+=(why&SHADOWMAP_FOOTPRINT_QUEUED_ROPE)!=0;
			r.boundsCoverChart+=partial && !why;
		}
	}
	if ( ShadowWorkFailed() ) return false;
	ShadowMapDepthFootprint_t footprint;
	footprint.Reset(cache.pendingMatrix,size);
	if ( overlayDynamic ) cache.pendingRopeFootprint=AcquireRopeFootprint(cache,size);
	if ( overlayDynamic || cache.pendingBillboards )
	{
		VPROF_BUDGET( "ShadowMapsDX12::RenderChart.OverlayDepth", "Shadowmaps" );
		if ( !RenderDepth(data,work,x,y,size,cache.pendingView,cache.pendingVolume,false,false,false,
			overlayDynamic,cache.pendingBillboards,true,overlayLayer,&footprint,cache.pendingRopeFootprint.GetObject(),sunSkyClip) ) return false;
	}
	if ( ShadowWorkFailed() ) return false;
	cache.pendingFootprint.x0=footprint.x0; cache.pendingFootprint.y0=footprint.y0;
	cache.pendingFootprint.x1=footprint.x1; cache.pendingFootprint.y1=footprint.y1;
	cache.pendingFootprintReasons=footprint.reasons;
	cache.pendingFootprintChart.x0=x; cache.pendingFootprintChart.y0=y;
	cache.pendingFootprintChart.x1=x+size; cache.pendingFootprintChart.y1=y+size;
	cache.pendingFootprintWorkTarget=work; cache.pendingFootprintSource=source;
	cache.pendingReady=true; return true;
}

void CommitChart( CShadowViewData &data, ShadowCache_t &cache, int chartLight = -5, int chartFace = 0 )
{
	Assert(cache.pending && cache.pendingReady);
	memcpy(cache.matrix,cache.pendingMatrix,sizeof(cache.matrix)); memcpy(cache.depth,cache.pendingDepth,sizeof(cache.depth));
	cache.view=cache.pendingView;
	cache.staticGeneration=cache.pendingStaticGeneration; cache.slotGeneration=cache.pendingSlotGeneration; cache.skyRegion=cache.pendingSkyRegion;
	cache.hadDynamic=cache.pendingDynamic; cache.detailGeneration=cache.pendingDetailGeneration;
	cache.dirty=cache.pendingNotifications!=cache.notifications;
	cache.committedNotifications=cache.pendingNotifications;
	cache.valid=true; cache.pending=false;
	cache.footprint=cache.pendingFootprint; cache.footprintChart=cache.pendingFootprintChart;
	cache.footprintWorkTarget=cache.pendingFootprintWorkTarget; cache.footprintSource=cache.pendingFootprintSource;
	cache.footprintKnown=cache.footprintWorkTarget!=0;
	cache.footprintReasons=cache.pendingFootprintReasons;
	cache.ropeFootprint=cache.pendingRopeFootprint;
	cache.pendingRopeFootprint=NULL;
	if ( cache.footprintKnown ) cache.footprintCowInvalidated=false;
	if ( cache.pendingWorkTarget )
	{
		cache.rigidTarget=cache.pendingRigidTarget;
		ShadowRigidChange_t change;
		bool unchanged=PendingRigidInputsUnchanged(cache,&change);
		cache.rigidValid=cache.pendingRigidReady && unchanged;
		cache.rigidInvalidReason=unchanged ? 0 : change.flags;
		if ( cache.pendingRigidTarget && !unchanged )
		{
			if ( cache.pendingRigidReady ) ++data.stats.invalidRigidLayers;
			RecordRigidEvent(data,chartLight,chartFace,2,change);
		}
		cache.workTarget=cache.pendingWorkTarget;
		cache.registrationGeneration=cache.pendingRegistrationGeneration;
		cache.committedFrame=cache.dirty ? -1 : gpGlobals->framecount;
		cache.reusableContent=!cache.dirty && cache.pendingContentGeneration==g_CasterContentGeneration &&
			cache.pendingRegistrationGeneration==g_CasterRegistrationGeneration && cache.pendingStaticGeneration==g_StaticGeneration;
		cache.hadBillboards=cache.pendingBillboards;
		cache.detail=cache.pendingDetail;
		cache.dynamicCasters.Swap(cache.pendingDynamicCasters);
		cache.content.Swap(cache.pendingContent);
	}
}

// Explicit map/editor opt-ins use the ordinary medium. A map light_spot without an explicit setting uses the
// beam medium only while a live fake beam baked to it (.hspot) is at its authored pose. Residency is not required:
// a published light without sampled charts is marched unshadowed.
uint32 VolumetricLightFlags( const LocalLight_t &local )
{
	if ( !g_VolumeScope || !ScreenSpaceDX12_Available() ) return 0;
	if ( local.dynamic ) return local.volumetric ? DX12_VOLUMETRIC_LIGHT_ENABLED : 0;
	if ( local.bakedLightIndex>=(uint32)g_LightEntities.Count() ) return 0;
	const MapLightEntity_t &entity=g_LightEntities[local.bakedLightIndex];
	if ( entity.volumetric>=0 ) return entity.volumetric==1 ? DX12_VOLUMETRIC_LIGHT_ENABLED : 0;
	return entity.classname==MAPLIGHT_SPOT && local.spotlightPaired ?
		DX12_VOLUMETRIC_LIGHT_ENABLED | DX12_VOLUMETRIC_LIGHT_BEAM : 0;
}

bool BuildLocal( CShadowViewData &data, int index, int relevantIndex )
{
	VPROF_BUDGET( "ShadowMapsDX12::BuildLocal", "Shadowmaps" );
	LocalLight_t &local=LightByOwner(index);
	if ( data.shadowsEnabled && data.realtimeLocals[relevantIndex] )
	{
		data.drawCandidateFirst=data.casterRanges[relevantIndex*2]; data.drawCandidateCount=data.casterRanges[relevantIndex*2+1];
		data.cleanLight=&local.influence;
		data.cleanLightOrigin.Init(local.selected.origin[0],local.selected.origin[1],local.selected.origin[2]);
		data.cleanLightCollected=false;
	}
	RuntimeShadowLightGpu &gpu=data.lights[data.lights.AddToTail()]; memset(&gpu,0,sizeof(gpu));
	const DX12LightingSelectedLight &light=local.selected;
	gpu.lightId=light.lightId; gpu.type=light.type; gpu.style=light.style; gpu.faceCount=local.faceCount;
	gpu.realtimeWeight=local.realtimeWeight;
	gpu.visibilityFlags=local.dynamic ? (data.realtimeLocals[relevantIndex] ? 0 : DX12_SHADOW_VISIBILITY_UNSHADOWED) : DX12_SHADOW_VISIBILITY_BAKED_AVAILABLE;
	if ( !data.shadowsEnabled && gpu.realtimeWeight!=0 ) gpu.visibilityFlags|=DX12_SHADOW_VISIBILITY_UNSHADOWED;
	gpu.bakedLightIndex=local.dynamic ? 0xffffffffu : local.bakedLightIndex;
	// §8 opt-in rides every published record (charted or not); older backends receive zero.
	gpu.reserved0=VolumetricLightFlags(local);
	memcpy(gpu.origin,light.origin,sizeof(gpu.origin)); memcpy(gpu.travelDirection,light.direction,sizeof(gpu.travelDirection));
	float style=data.packet.styles[light.style];
	for ( int c=0;c<3;++c ) gpu.radiance[c]=light.radiance[c]*style;
	gpu.attenuationRadius=light.attenuationRadius; gpu.innerConeCos=light.innerConeCos; gpu.outerConeCos=light.outerConeCos;
	gpu.constantAttn=light.constantAttn; gpu.linearAttn=light.linearAttn; gpu.quadraticAttn=light.quadraticAttn; gpu.exponent=light.exponent;
	gpu.fadeStart=light.startFade; gpu.fadeEnd=light.endFade; gpu.capDist=light.capDist; gpu.shadowSourceRadius=light.shadowSourceRadius;
	// Nothing is lit past the hard fade or the attenuation radius (ShadowMap_StandardLightRadiance), so no receiver or
	// occluder of one lies beyond it: the shadow camera ends there instead of at the map bounds.
	gpu.shadowFar=local.influence.zFar;
	if ( gpu.fadeEnd>gpu.fadeStart ) gpu.shadowFar=MIN(gpu.shadowFar,gpu.fadeEnd);
	if ( gpu.attenuationRadius>0 ) gpu.shadowFar=MIN(gpu.shadowFar,gpu.attenuationRadius);
	gpu.shadowFar=MAX(gpu.shadowFar,local.influence.zNear+1.0f);
	if ( !ShadowMap_IsFiniteFloat(gpu.shadowFar) || gpu.shadowFar<=local.influence.zNear )
		return Fail(SHADOWMAP_ERR_INVALID_METADATA);
	// Camera coverage only: CSR, receiver relevance and server transmission keep the shared .1-unit influence near.
	// Spots and points alike start at r_shadowmap_local_near, so a fixture around the emitter (a bulb socket on a
	// c8m1 corridor ceiling threw a disc over the floor) is clipped. Tiny finite-radius lights cap it at half far.
	gpu.shadowNear=MIN(data.localShadowNear,MAX(local.influence.zNear,gpu.shadowFar*0.5f));
	float nominalTan=local.influence.tanRenderedHalfFov*float(DX12_SHADOW_LOCAL_SLOT_USEFUL)/float(DX12_SHADOW_LOCAL_SLOT_SIZE);
	gpu.tanRenderedHalfFov=nominalTan*float(g_ShadowRes.local)/float(g_ShadowRes.localUseful);
	if ( !ShadowMap_IsFiniteFloat(gpu.shadowNear) || gpu.shadowNear<=0 || gpu.shadowNear>=gpu.shadowFar ||
		!ShadowMap_IsFiniteFloat(nominalTan) || nominalTan<=0 )
		return Fail(SHADOWMAP_ERR_INVALID_METADATA);
	gpu.planeToTexel=float(g_ShadowRes.localUseful)/(2*nominalTan);
	// Keep valid identity/radiometry/projection ranges, but zero faces/matrices
	// and no target references when runtime depth sampling is bypassed.
	if ( !data.shadowsEnabled || !data.realtimeLocals[relevantIndex] ) return true;
	AddReportVolume(data,(int)light.lightId,CasterVolume(local.influence));
	const bool projectionChanged=local.projectionNear!=gpu.shadowNear || local.projectionFar!=gpu.shadowFar;
	unsigned updateMask=63;
	if ( local.faceCount==6 && !projectionChanged )
		updateMask=ViewModelCubeFaceMask(data,local.world.origin,gpu.planeToTexel);
	// A new face, page generation, or interrupted transaction still initializes
	// synchronously. Skipping a warm, unsampled face does not advance its proof.
	for ( int f=0;f<local.faceCount;++f )
		if ( !local.cache[f].valid || local.cache[f].pending ||
			local.cache[f].slotGeneration!=g_Pages[local.page[f]].generation )
			updateMask|=1u<<f;
	const bool haveCubeFaces=!projectionChanged && CollectCachedCubeFaces(data,local,updateMask);
	for ( int f=0;f<local.faceCount;++f )
	{
		if ( !(updateMask&(1u<<f)) ) continue;
		ShadowCache_t &cache=local.cache[f];
		int pageIndex=local.page[f], slot=local.slot[f], x=(slot%g_ShadowRes.slots)*g_ShadowRes.local, y=(slot/g_ShadowRes.slots)*g_ShadowRes.local;
		LocalPage_t &page=g_Pages[pageIndex];
		if ( !CreatePage(data,pageIndex) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
		if ( projectionChanged || !cache.valid )
		{
			VPROF_BUDGET( "ShadowMapsDX12::BuildLocal.NewProjection", "Shadowmaps" );
			VMatrix view,projection,clip; float tanHalfFov;
			ShadowMapScene_LocalFaceMatrices(local.world,f,gpu.shadowNear,gpu.shadowFar,g_ShadowRes.local,g_ShadowRes.localUseful,view,projection,clip,tanHalfFov);
			float matrix[16]; CopyMatrix(clip,matrix);
			ShadowCasterVolume_t volume; if ( !ExtractVolume(clip,volume) ) return false;
			bool billboards=DetailObjectSystem()->HasShadowCasters(volume,true);
			CollectLocalFaceCasters(data,volume);
			bool dynamic=data.localFaceCasters.Count()!=0;
			uint32 detailGeneration=billboards ? data.detail.m_nGeneration : 0;
			Vector forward,up,right;
			if ( local.faceCount==6 ) ShadowMapScene_CubeFaceBasis(f,forward,up,right);
			else { forward=local.world.normal; VectorNormalize(forward); ShadowMapScene_SunBasis(forward,right,up); }
			CViewSetup setup; SetupLightView(setup,local.world.origin,forward,up,projection,gpu.shadowNear,gpu.shadowFar,g_ShadowRes.local,false,0,tanHalfFov);
			StartChart(cache,matrix,NULL,setup,volume,true,dynamic,billboards,detailGeneration,page.generation);
		}
		else
		{
			VPROF_BUDGET( "ShadowMapsDX12::BuildLocal.ReuseChecks", "Shadowmaps" );
			const ShadowCasterVolume_t &volume=local.faceVolumes[f];
			bool billboards=DetailObjectSystem()->HasShadowCasters(volume,true);
			if ( haveCubeFaces ) UseFaceCandidates(data,data.cubeFaces[f]);
			else CollectLocalFaceCasters(data,volume);
			bool dynamic=data.localFaceCasters.Count()!=0;
			uint32 detailGeneration=billboards ? data.detail.m_nGeneration : 0;
			bool rebuild=cache.staticGeneration!=g_StaticGeneration || cache.slotGeneration!=page.generation;
			if ( ReuseLocalChart(data,cache,page,gpu.shadowNear,gpu.shadowFar,billboards,detailGeneration) )
			{
				if ( cache.committedFrame==gpGlobals->framecount ) ++data.stats.reusedCharts;
				else ++data.stats.crossFrameReusedCharts;
			}
			else
				StartChart(cache,cache.matrix,NULL,cache.view,volume,rebuild,dynamic,billboards,detailGeneration,page.generation);
		}
		// Protect any parent receiver before the first write, not after rendering.
		if ( cache.pending )
		{
			if ( !WritablePage(data,pageIndex) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
			CaptureChartContent(data,cache,page.work);
		}
		{
			CMatRenderContextPtr pRenderContext( materials );
			PIXEVENT( pRenderContext, "Local chart" );
			char rigidName[80]; V_snprintf(rigidName,sizeof(rigidName),"shadow_local_%u_%d_rigid",g_MapGeneration,pageIndex);
			if ( !RenderChart(data,cache,page.clean,page.work,x,y,g_ShadowRes.local,&page.rigid,page.width,page.height,rigidName,gpu.lightId,f) ) return false;
		}
	}
	bool pending=false;
	for ( int f=0;f<local.faceCount;++f ) if ( local.cache[f].pending )
	{
		pending=true;
		Assert(local.cache[f].pendingReady);
	}
	if ( pending )
	{
		// Publish an entire cube transaction together: near/far and every face
		// matrix always describe exactly the working pixels that are sampled.
		for ( int f=0;f<local.faceCount;++f ) if ( local.cache[f].pending )
		{
			local.faceVolumes[f]=local.cache[f].pendingVolume;
			CommitChart(data,local.cache[f],gpu.lightId,f);
		}
		local.projectionNear=gpu.shadowNear; local.projectionFar=gpu.shadowFar;
	}
	bool valid=local.projectionNear>0;
	for ( int f=0;f<local.faceCount;++f )
	{
		if ( !local.cache[f].valid || local.cache[f].slotGeneration!=g_Pages[local.page[f]].generation ) valid=false;
		if ( local.cache[f].pending ) ++data.stats.deferredCharts;
	}
	if ( !valid )
	{
		data.stats.initializingCharts+=local.faceCount;
		return Fail("Shadowmaps: visible local chart not initialized after required update");
	}
	// Build promotions synchronously at zero weight; expose no chart or target
	// references until a later frame's ramp samples the complete transaction.
	if ( gpu.realtimeWeight==0 ) return true;
	gpu.shadowNear=local.projectionNear; gpu.shadowFar=local.projectionFar;
	for ( int f=0;f<local.faceCount;++f )
	{
		memcpy(gpu.worldToClip[f],local.cache[f].matrix,sizeof(local.cache[f].matrix));
		int slot=local.slot[f];
		gpu.faces[f][0]=local.page[f]; gpu.faces[f][1]=(slot%g_ShadowRes.slots)*g_ShadowRes.local; gpu.faces[f][2]=(slot/g_ShadowRes.slots)*g_ShadowRes.local; gpu.faces[f][3]=g_ShadowRes.local;
	}
	return true;
}

void ReceiverCorners( const CViewSetup &setup, const VMatrix &clip, const Vector &forward, float nearDepth, float farDepth, Vector corners[8] )
{
	VMatrix inverse; MatrixInverseGeneral(clip,inverse);
	for ( int i=0;i<4;++i )
	{
		Vector a=Unproject(inverse,i&1?1:-1,i&2?1:-1,0), b=Unproject(inverse,i&1?1:-1,i&2?1:-1,1);
		float da=DotProduct(a-setup.origin,forward), db=DotProduct(b-setup.origin,forward);
		Vector step=(b-a)/(db-da);
		corners[i]=a+step*(nearDepth-da); corners[i+4]=a+step*(farDepth-da);
	}
}
// Sun cascade square half-size relative to its slice's bounding sphere (BuildSun keeps a fit while the slice stays inside).
static const float kSunCascadeMargin=1.2f;
Vector SnapSunCenter( const Vector &center, float nominalRadius, const Vector &basisX, const Vector &basisY, int useful )
{
	float units=2*nominalRadius/useful, x=DotProduct(center,basisX), y=DotProduct(center,basisY);
	return center+basisX*(floorf(x/units+0.5f)*units-x)+basisY*(floorf(y/units+0.5f)*units-y);
}

bool SunBoxOverlapsSquare( const ShadowMapSceneCaster_t &caster, const Vector &center, float halfExtent, const Vector &basisX, const Vector &basisY )
{
	Vector offset=(caster.mins+caster.maxs)*0.5f-center, extent=(caster.maxs-caster.mins)*0.5f;
	float xRadius=fabsf(basisX.x)*extent.x+fabsf(basisX.y)*extent.y+fabsf(basisX.z)*extent.z;
	float yRadius=fabsf(basisY.x)*extent.x+fabsf(basisY.y)*extent.y+fabsf(basisY.z)*extent.z;
	return fabsf(DotProduct(offset,basisX))<=halfExtent+xRadius+0.01f && fabsf(DotProduct(offset,basisY))<=halfExtent+yRadius+0.01f;
}

void SunProjection( const Vector &boundsMins, const Vector &boundsMaxs, const Vector &snapped, float nominalRadius,
	const Vector &travel, const Vector &basisX, const Vector &basisY, int S, int U,
	VMatrix &clip, VMatrix &clipToWorld, CViewSetup &setup, float depth[4] )
{
	float units=2*nominalRadius/U;
	float minimum=FLT_MAX, maximum=-FLT_MAX;
	for ( int i=0;i<8;++i ) { float d=DotProduct(BoxCorner(boundsMins,boundsMaxs,i),travel); minimum=MIN(minimum,d); maximum=MAX(maximum,d); }
	Vector origin=snapped+travel*(minimum-1-DotProduct(snapped,travel));
	depth[0]=0.1f; depth[1]=MAX(1.1f,maximum-minimum+2); depth[2]=units; depth[3]=0;
	float rendered=ShadowMapScene_RenderedOrthoHalfExtent(nominalRadius,S,U);
	VMatrix view,projection;
	ShadowMapScene_BuildViewMatrix(origin,travel,basisY,view);
	ShadowMapScene_BuildOrtho(rendered,rendered,depth[0],depth[1],projection); MatrixMultiply(projection,view,clip);
	// Invert the known orthographic camera analytically. The general inverse's
	// absolute 1e-5 pivot cutoff rejects valid wide cutscene cascades.
	view.InverseTR( clipToWorld );
	for ( int row = 0; row < 3; ++row )
	{
		clipToWorld[row][3] += clipToWorld[row][2] * depth[0];
		clipToWorld[row][0] *= rendered;
		clipToWorld[row][1] *= rendered;
		clipToWorld[row][2] *= depth[1] - depth[0];
	}
	SetupLightView(setup,origin,travel,basisY,projection,depth[0],depth[1],S,true,rendered,1);
}
// Viewmodel private charts. A chart the viewmodel reads starts from its clean depth (world and static props); every
// dynamic caster that can shadow the viewmodel is drawn again in the viewmodel depth view, then the viewmodel. In that
// view the first-person shadow body stands in without the arms and the world weapon the viewmodel itself shows
// (C_TerrorFirstPersonBody::ROLE_VIEWMODEL_SHADOW): their low-poly copies, posed by third-person animation, would cut
// the viewmodel into facets. The rest of the body, other players, props and the viewmodel itself still shadow it.
static bool s_bInViewModelDepthView=false;
void DrawViewModelChart( CShadowViewData &data, DX12ShadowTarget_t target, int x, int y, int size, const CViewSetup &lightView,
	const ShadowCasterVolume_t &volume )
{
	ShadowMapDepthScene_t scene;
	scene.lightView=lightView; scene.receiverView=data.receiver; scene.volume=volume;
	scene.detail=data.detail; scene.detail.m_nShadowSkyRegion=-1;
	scene.lighting=g_Lighting; scene.target=target;
	scene.x=x; scene.y=y; scene.size=size; scene.clear=false;
	scene.drawWorld=false; scene.drawStatic=false; scene.drawDynamic=true; scene.orientedDetail=true;
	scene.dynamicLayer=SHADOWMAP_DYNAMIC_ALL;
	scene.overlayCasterDraws=NULL; scene.overlayFootprint=NULL; scene.overlayRopeFootprint=NULL;
	scene.skyClip=NULL; scene.skyRegion=-1;
	s_bInViewModelDepthView=true;
	// Camera-facing detail billboards are not in the clean depth; the shared charts draw them in their overlay.
	const bool billboards=DetailObjectSystem()->HasShadowCasters(volume,true);
	if ( data.viewModelCasters.Count() || billboards )
	{
		scene.casters=&data.casters; scene.candidateIndices=&data.viewModelCasters;
		scene.candidateFirst=0; scene.candidateCount=data.viewModelCasters.Count();
		scene.drawDetail=billboards; scene.instanceCasters=r_shadowmap_instancing.GetBool();
		++g_FrameDepthRenders; ++data.stats.depthRenders; ++data.stats.dynamicRedraws;
		ViewRender_DrawShadowMapScene(scene);
	}
	scene.casters=&data.selfCasters; scene.candidateIndices=NULL; scene.candidateFirst=0; scene.candidateCount=0;
	scene.drawDetail=false; scene.instanceCasters=r_shadowmap_instancing.GetBool();
	++g_FrameDepthRenders; ++data.stats.depthRenders; ++data.stats.dynamicRedraws;
	ViewRender_DrawShadowMapScene(scene);
	s_bInViewModelDepthView=false;
}
// Clean layer of a viewmodel chart of a local light (AddViewModelSelfLocals): the world, the static props in
// data.viewModelCasters and fixed detail, in the viewmodel depth view.
void DrawViewModelLocalClean( CShadowViewData &data, DX12ShadowTarget_t target, int x, int y, int size, const CViewSetup &lightView,
	const ShadowCasterVolume_t &volume )
{
	ShadowMapDepthScene_t scene;
	scene.lightView=lightView; scene.receiverView=data.receiver; scene.volume=volume;
	scene.detail=data.detail; scene.detail.m_nShadowSkyRegion=-1;
	scene.lighting=g_Lighting; scene.target=target;
	scene.x=x; scene.y=y; scene.size=size; scene.clear=true;
	scene.drawWorld=true; scene.drawStatic=true; scene.drawDynamic=false;
	scene.drawDetail=DetailObjectSystem()->HasShadowCasters(volume,false); scene.orientedDetail=false;
	scene.instanceCasters=r_shadowmap_instancing.GetBool();
	scene.dynamicLayer=SHADOWMAP_DYNAMIC_ALL;
	scene.overlayCasterDraws=NULL; scene.overlayFootprint=NULL; scene.overlayRopeFootprint=NULL;
	scene.skyClip=NULL; scene.skyRegion=-1;
	scene.casters=&data.casters; scene.candidateIndices=&data.viewModelCasters;
	scene.candidateFirst=0; scene.candidateCount=data.viewModelCasters.Count();
	s_bInViewModelDepthView=true;
	++g_FrameDepthRenders; ++data.stats.depthRenders; ++data.stats.staticRedraws;
	ViewRender_DrawShadowMapScene(scene);
	s_bInViewModelDepthView=false;
}
// Sun: in the viewmodel's own cascade, the texels its receivers can read (their footprint plus the largest filter reach)
// become a private chart (DrawViewModelChart). Only this packet samples it: the world never receives a viewmodel shadow
// and no cached chart holds viewmodel depth.
bool AddViewModelSelfShadow( CShadowViewData &data, const SunCascadeTargets_t &source )
{
	VPROF_BUDGET( "ShadowMapsDX12::ViewModelSelfShadow", "Shadowmaps" );
	DX12LightingViewConstantsV1 &constants=data.packet.constants;
	if ( !data.selfCasters.Count() || !r_shadowmap_viewmodel_self.GetBool() ||
		!(constants.cShadowView1[3]&DX12_SHADOW_VIEW_CSM_VALID) || !data.packet.cascadeAtlasTarget ) return true;
	if ( !CreateSunTarget(g_ViewModelSelfSun,"shadow_cascade_viewmodel_self",g_ShadowRes.csm) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
	const DX12ShadowTarget_t shared=data.packet.cascadeAtlasTarget;
	const Vector basisX(constants.cSunBasisX[0],constants.cSunBasisX[1],constants.cSunBasisX[2]);
	const Vector basisY(constants.cSunBasisY[0],constants.cSunBasisY[1],constants.cSunBasisY[2]);
	const Vector receiverCenter=(data.selfReceiverMins+data.selfReceiverMaxs)*0.5f;
	const float receiverRadius=(data.selfReceiverMaxs-data.selfReceiverMins).Length()*0.5f;
	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "Viewmodel self shadow" );
	for ( int i=0;i<4;++i )
	{
		const int x=(int)constants.cCascadeRects[i][0], y=(int)constants.cCascadeRects[i][1], size=(int)constants.cCascadeRects[i][2];
		// Absent cascades and those no viewmodel pixel reaches are never sampled, so their texels may stay stale.
		const float nearSlice=i ? constants.cCascadeSplits[i-1]-constants.cCascadeBlend[i-1] : 0.0f;
		if ( !size || nearSlice>data.receiverMaxDepth ) continue;
		ShadowMapDepthFootprint_t footprint;
		footprint.Reset(constants.cSunWorldToClip[i],size);
		footprint.AddBounds(data.selfReceiverMins,data.selfReceiverMaxs);
		// The filter (DX12_SHADOW_PCSS_MAX_TEXELS) and receiver normal offset stay inside twice the chart guard.
		const int margin=2*DX12_SHADOW_GUARD_TEXELS;
		const int x0=MAX(footprint.x0-margin,0), y0=MAX(footprint.y0-margin,0);
		const int x1=MIN(footprint.x1+margin,size), y1=MIN(footprint.y1+margin,size);
		if ( x1<=x0 || y1<=y0 ) continue;
		// The packet samples this chart with its committed matrix; the private chart needs the same light view. A chart
		// not committed this frame keeps the shared texels and no viewmodel depth.
		const ShadowCache_t &cache=source.caches[i];
		const bool current=cache.valid && !memcmp(cache.matrix,constants.cSunWorldToClip[i],sizeof(cache.matrix));
		CopyDepthRect(data,g_ViewModelSelfSun,current ? source.clean : shared,x+x0,y+y0,x1-x0,y1-y0);
		if ( ShadowWorkFailed() ) return false;
		if ( !current ) continue;
		// Dynamic casters in the column through the viewmodel along the sun, widened by the filter reach.
		const float reach=receiverRadius+margin*constants.cShadowDepthRecords[i][2];
		data.viewModelCasters.RemoveAll();
		for ( int c=0;c<data.casters.Count();++c )
			if ( !data.casters[c].immutable && SunBoxOverlapsSquare(data.casters[c],receiverCenter,reach,basisX,basisY) )
				data.viewModelCasters.AddToTail(c);
		DrawViewModelChart(data,g_ViewModelSelfSun,x,y,size,cache.view,source.volumes[i]);
		// DX12Position in the studio depth shader moves clip.xy by (+1,-1)/viewportSize
		// for D3D9 raster compatibility. Match its texel centers in the private receiver
		// chart: a half-texel XY error becomes a signed, face-dependent depth error
		// in a receiver-plane comparison. This is independent of the axial acne bias.
		const float halfPixelClip=1.0f/size;
		constants.cSunWorldToClip[i][3]+=halfPixelClip;
		constants.cSunWorldToClip[i][7]-=halfPixelClip;
		// Axial bias always moves the comparison toward the sun. Normal bias
		// moves back-facing triangles away from it at a smooth terminator.
		constants.cShadowDepthRecords[i][3]=0.5f;
	}
	if ( !data.Lease(g_ViewModelSelfSun) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
	data.packet.cascadeAtlasTarget=g_ViewModelSelfSun;
	return true;
}
// Local lights, as CS:GO fits its viewmodel cascade (c_env_cascade_light.cpp: one cascade a few units deep around the
// camera, holding the world, renderables and the viewmodel): the r_shadowmap_viewmodel_lights brightest shadowed lights
// at the viewmodel each get a perspective chart from the emitter enclosing a sphere around the eye that holds every
// viewmodel receiver plus a margin, r_shadowmap_viewmodel_resolution texels across. Turning the camera keeps the
// receivers inside that sphere, so its clean layer (world, static props, fixed detail) is redrawn only when the eye
// walks out of the margin, the light moves or static content changes; every frame the work slot is the clean layer
// plus the moving casters and the viewmodel. The packet's record of that light becomes this one face, so the viewmodel
// does not read the shared charts: their texels are far coarser than the weapon, and the first-person body's low-poly
// proxy in them would cut the viewmodel into facets. The other lights, and one whose emitter is inside the sphere, keep
// the shared charts. Runs after the page leases; the work target is appended as one more packet page.
const float kViewModelLocalMargin=1.25f, kViewModelLocalMarginUnits=4.0f;
int ViewModelLocalChartSize()
{
	int size=256;
	while ( size*2<=r_shadowmap_viewmodel_resolution.GetInt() ) size*=2;
	return size;
}
// Unshadowed direct light of a record at a point, for ranking only: falloff, hard cutoffs and the spot cone.
float ViewModelLightImportance( const RuntimeShadowLightGpu &gpu, const Vector &point )
{
	Vector delta=point-Vector(gpu.origin[0],gpu.origin[1],gpu.origin[2]);
	const float distance=delta.Length();
	if ( !(distance>0) ) return 0;
	if ( gpu.attenuationRadius>0 && distance>gpu.attenuationRadius ) return 0;
	if ( gpu.fadeEnd>gpu.fadeStart && distance>=gpu.fadeEnd ) return 0;
	const float falloff=gpu.constantAttn+gpu.linearAttn*distance+gpu.quadraticAttn*distance*distance;
	float attenuation=falloff>0 ? 1.0f/falloff : 1.0f/MAX(distance*distance,1.0f);
	if ( gpu.type==DX12_SHADOW_LIGHT_SPOT )
	{
		const float cosine=DotProduct(delta,Vector(gpu.travelDirection[0],gpu.travelDirection[1],gpu.travelDirection[2]))/distance;
		if ( cosine<=gpu.outerConeCos ) return 0;
		if ( cosine<gpu.innerConeCos && gpu.innerConeCos>gpu.outerConeCos ) attenuation*=(cosine-gpu.outerConeCos)/(gpu.innerConeCos-gpu.outerConeCos);
	}
	return MAX(gpu.radiance[0],MAX(gpu.radiance[1],gpu.radiance[2]))*attenuation*gpu.realtimeWeight;
}
// Fits a slot's perspective chart from the emitter around the sphere (center, radius); false when the emitter is too
// close to it for a frustum.
bool FitViewModelLocalChart( ViewModelLocalChart_t &chart, const RuntimeShadowLightGpu &gpu, const Vector &center, float radius, int size )
{
	const Vector origin(gpu.origin[0],gpu.origin[1],gpu.origin[2]);
	Vector forward=center-origin;
	const float distance=VectorNormalize(forward);
	// Past about 76 degrees from the axis the emitter is practically among the receivers.
	if ( !(distance>radius*1.02f) ) return false;
	const float nominalTan=radius/sqrtf(distance*distance-radius*radius);
	const float zNear=gpu.shadowNear, zFar=MIN(distance+radius+1.0f,gpu.shadowFar);
	if ( !(nominalTan<=4.0f) || !(zFar>zNear*1.01f) ) return false;
	const float tanRendered=nominalTan*float(size)/float(size-2*DX12_SHADOW_GUARD_TEXELS);
	Vector right,up; ShadowMapScene_SunBasis(forward,right,up);
	VMatrix view,projection;
	ShadowMapScene_BuildViewMatrix(origin,forward,up,view);
	ShadowMapScene_BuildPerspective(tanRendered,zNear,zFar,projection);
	MatrixMultiply(projection,view,chart.clip);
	if ( !ExtractVolume(chart.clip,chart.volume) ) return false;
	SetupLightView(chart.view,origin,forward,up,projection,zNear,zFar,size,false,0,tanRendered);
	chart.origin=origin; chart.center=center; chart.radius=radius;
	chart.zNear=zNear; chart.zFar=zFar; chart.lightFar=gpu.shadowFar; chart.nominalTan=nominalTan;
	return true;
}
bool AddViewModelSelfLocals( CShadowViewData &data )
{
	VPROF_BUDGET( "ShadowMapsDX12::ViewModelSelfLocals", "Shadowmaps" );
	if ( data.kind!=SHADOWMAP_VIEW_VIEWMODEL || !data.shadowsEnabled || !data.selfCasters.Count() || !r_shadowmap_viewmodel_self.GetBool() ) return true;
	const Vector eye=data.receiver.origin;
	float eyeRadius=0;
	for ( int i=0;i<8;++i )
		eyeRadius=MAX(eyeRadius,(BoxCorner(data.selfReceiverMins,data.selfReceiverMaxs,i)-eye).Length());
	const Vector receiverCenter=(data.selfReceiverMins+data.selfReceiverMaxs)*0.5f;
	if ( !eye.IsValid() || !receiverCenter.IsValid() || !ShadowMap_IsFiniteFloat(eyeRadius) || eyeRadius<=0 ) return true;
	const float fitRadius=eyeRadius*kViewModelLocalMargin+kViewModelLocalMarginUnits;
	struct Candidate_t { float score; int light; };
	CUtlVectorFixedGrowable<Candidate_t,16> ranked;
	for ( int l=0;l<data.relevant.Count();++l )
	{
		const RuntimeShadowLightGpu &gpu=data.lights[l];
		if ( !gpu.faceCount || !gpu.faces[0][3] || !(gpu.realtimeWeight>0) || (gpu.visibilityFlags&DX12_SHADOW_VISIBILITY_UNSHADOWED) ) continue;
		const Candidate_t candidate={ ViewModelLightImportance(gpu,receiverCenter), l };
		if ( candidate.score>0 ) ranked.AddToTail(candidate);
	}
	if ( !ranked.Count() ) return true;
	ranked.Sort( []( const Candidate_t *a, const Candidate_t *b ) { return a->score>b->score ? -1 : a->score<b->score ? 1 : a->light-b->light; } );
	const int slots=r_shadowmap_viewmodel_lights.GetInt(), size=ViewModelLocalChartSize();
	int rows=1; while ( rows*kViewModelLocalColumns<slots ) rows*=2;
	if ( data.targets.Count()>=DX12_SHADOW_MAX_LOCAL_PAGES ) return Fail(SHADOWMAP_ERR_RESIDENCY);
	ViewModelLocalTargets_t &targets=g_ViewModelLocal;
	if ( targets.size!=size || targets.rows!=rows || !targets.clean || !targets.work )
	{
		// Packets that still sample the old targets hold backend leases on them.
		DestroyTarget(targets.clean); DestroyTarget(targets.work);
		targets=ViewModelLocalTargets_t();
		targets.clean=g_Lighting->CreateShadowDepthTarget("shadow_local_viewmodel_clean",kViewModelLocalColumns*size,rows*size);
		targets.work=g_Lighting->CreateShadowDepthTarget("shadow_local_viewmodel_work",kViewModelLocalColumns*size,rows*size);
		if ( !targets.clean || !targets.work ) return Fail(SHADOWMAP_ERR_RESIDENCY);
		targets.size=size; targets.rows=rows;
		g_ViewModelLocalCharts.RemoveAll();
	}
	g_ViewModelLocalCharts.SetCount(slots);
	if ( !data.Lease(targets.work) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
	const int page=data.targets.AddToTail(targets.work);
	const int frame=gpGlobals->framecount, useful=size-2*DX12_SHADOW_GUARD_TEXELS;
	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "Viewmodel self shadow (local)" );
	for ( int k=0;k<MIN(slots,ranked.Count());++k )
	{
		RuntimeShadowLightGpu &gpu=data.lights[ranked[k].light];
		// The light's slot from an earlier frame, else one no light of this frame holds.
		int slot=-1;
		for ( int s=0;s<slots && slot<0;++s )
		{
			const ViewModelLocalChart_t &chart=g_ViewModelLocalCharts[s];
			if ( chart.valid && chart.lightId==gpu.lightId && chart.mapGeneration==g_MapGeneration && chart.usedFrame!=frame ) slot=s;
		}
		for ( int s=0;s<slots && slot<0;++s ) if ( !g_ViewModelLocalCharts[s].valid ) slot=s;
		for ( int s=0;s<slots && slot<0;++s ) if ( g_ViewModelLocalCharts[s].usedFrame!=frame ) slot=s;
		if ( slot<0 ) break;
		ViewModelLocalChart_t &chart=g_ViewModelLocalCharts[slot];
		chart.usedFrame=frame;
		const Vector origin(gpu.origin[0],gpu.origin[1],gpu.origin[2]);
		const bool keep=chart.valid && chart.lightId==gpu.lightId && chart.mapGeneration==g_MapGeneration &&
			chart.staticGeneration==g_StaticGeneration && chart.origin==origin && chart.zNear==gpu.shadowNear && chart.lightFar==gpu.shadowFar &&
			(eye-chart.center).Length()+eyeRadius<=chart.radius && chart.radius<=fitRadius*kViewModelLocalMargin;
		const int px=(slot%kViewModelLocalColumns)*size, py=(slot/kViewModelLocalColumns)*size;
		if ( !keep )
		{
			chart.valid=false;
			if ( !FitViewModelLocalChart(chart,gpu,eye,fitRadius,size) ) continue;
			// Static casters in the chart's box except the fixture housing the emitter (its clean depth leaves it out
			// too); the scene tests each against the frustum planes.
			data.viewModelCasters.RemoveAll();
			for ( int c=0;c<data.casters.Count();++c )
			{
				const ShadowMapSceneCaster_t &caster=data.casters[c];
				if ( caster.immutable && QuickBoxIntersectTest(caster.mins,caster.maxs,chart.volume.m_vecMins,chart.volume.m_vecMaxs) &&
					!ShadowCasterHousesLight(caster,origin) ) data.viewModelCasters.AddToTail(c);
			}
			if ( !data.Lease(targets.clean) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
			DrawViewModelLocalClean(data,targets.clean,px,py,size,chart.view,chart.volume);
			if ( ShadowWorkFailed() ) return false;
			chart.valid=true; chart.lightId=gpu.lightId; chart.mapGeneration=g_MapGeneration; chart.staticGeneration=g_StaticGeneration;
		}
		CopyDepthRectTo(data,targets.work,px,py,targets.clean,px,py,size,size);
		data.viewModelCasters.RemoveAll();
		for ( int c=0;c<data.casters.Count();++c )
		{
			const ShadowMapSceneCaster_t &caster=data.casters[c];
			if ( !caster.immutable && QuickBoxIntersectTest(caster.mins,caster.maxs,chart.volume.m_vecMins,chart.volume.m_vecMaxs) )
				data.viewModelCasters.AddToTail(c);
		}
		DrawViewModelChart(data,targets.work,px,py,size,chart.view,chart.volume);
		if ( ShadowWorkFailed() ) return false;
		gpu.faceCount=1;
		memset(gpu.faces,0,sizeof(gpu.faces)); memset(gpu.worldToClip,0,sizeof(gpu.worldToClip));
		CopyMatrix(chart.clip,gpu.worldToClip[0]);
		gpu.faces[0][0]=page; gpu.faces[0][1]=px; gpu.faces[0][2]=py; gpu.faces[0][3]=size;
		gpu.shadowNear=chart.zNear; gpu.shadowFar=chart.zFar;
		gpu.tanRenderedHalfFov=chart.nominalTan*float(size)/float(useful);
		gpu.planeToTexel=float(useful)/(2*chart.nominalTan);
	}
	return true;
}
bool BuildSun( CShadowViewData &data, const VMatrix &receiverClip, const Vector &forward )
{
	VPROF_BUDGET( "ShadowMapsDX12::BuildSun", "Shadowmaps" );
	data.drawCandidateFirst=-1; data.drawCandidateCount=0;
	data.cleanLight=NULL;
	if ( g_Sun<0 ) return true;
	const ShadowMapClientMapState &map=ShadowMapsDX12_MapState();
	const DX12LightingSelectedLight &sun=g_Selected[g_Sun];
	Vector travel(sun.direction[0],sun.direction[1],sun.direction[2]), basisX,basisY; VectorNormalize(travel); ShadowMapScene_SunBasis(travel,basisX,basisY);
	DX12LightingViewConstantsV1 &constants=data.packet.constants;
	constants.cShadowView1[3]|=DX12_SHADOW_VIEW_HAS_SUN;
	float style=data.packet.styles[sun.style];
	for ( int i=0;i<3;++i ) constants.cSunRadiance[i]=sun.radiance[i]*style;
	// Maps that author SunSpreadAngle 0 (c1m2, c1m3) record a zero angular radius, which turns the PCSS filter into PCF
	// (r_shadowmap_filter did nothing). Realtime shadows use at least r_shadowmap_sun_angle.
	constants.cSunRadiance[3]=tanf(DEG2RAD(MAX(sun.shadowSunAngularRadius,r_shadowmap_sun_angle.GetFloat())));
	CopyVector3(travel,constants.cSunTravel); CopyVector3(basisX,constants.cSunBasisX); CopyVector3(basisY,constants.cSunBasisY);
	constants.cSunIdentity[0]=sun.lightId; constants.cSunIdentity[1]=sun.style;
	if ( !data.shadowsEnabled && !data.staticSunOnly ) return true;
	SelectSunSkyEntryFaces(travel);
	data.sunSkyRegion=r_shadowmap_sky_clip.GetBool() ? SunSkyRegionForPoint(data.receiver.origin) : kSunSkyClipOff;
	Vector staticMins=map.worldMins,staticMaxs=map.worldMaxs;
	for ( int i=0;i<data.casters.Count();++i )
	{
		const ShadowMapSceneCaster_t &caster=data.casters[i];
		if ( caster.immutable ) AddBounds(staticMins,staticMaxs,caster.mins,caster.maxs);
	}
	if ( data.hasDetails ) AddBounds(staticMins,staticMaxs,data.detailMins,data.detailMaxs);
	Vector center=(staticMins+staticMaxs)*0.5f;
	float radius=1;
	for ( int i=0;i<8;++i )
	{
		Vector v=BoxCorner(staticMins,staticMaxs,i)-center;
		radius=MAX(radius,MAX(fabsf(DotProduct(v,basisX)),fabsf(DotProduct(v,basisY))));
	}
	// Include half-texel snapping slack in the nominal square itself.
	radius+=2*radius/g_ShadowRes.sunUseful;
	VMatrix staticClip, staticClipToWorld; CViewSetup staticView; float staticDepth[4],staticMatrix[16];
	SunProjection(staticMins,staticMaxs,SnapSunCenter(center,radius,basisX,basisY,g_ShadowRes.sunUseful),radius,travel,basisX,basisY,g_ShadowRes.sun,g_ShadowRes.sunUseful,staticClip,staticClipToWorld,staticView,staticDepth);
	CopyMatrix(staticClip,staticMatrix);
	ShadowCasterVolume_t staticVolume; if ( !ExtractVolume(staticClip,staticVolume,&staticClipToWorld) ) return false;
	AddReportVolume(data,-5,staticVolume);
	ShadowCache_t &staticCache=g_StaticSunCache;
	bool staticBillboards=DetailObjectSystem()->HasShadowCasters(staticVolume,true);
	uint32 staticDetailGeneration=staticBillboards ? data.detail.m_nGeneration : 0;
	const bool separateStatic=staticBillboards;
	bool staticRebuild=!staticCache.valid || staticCache.staticGeneration!=g_StaticGeneration || staticCache.skyRegion!=data.sunSkyRegion ||
		memcmp(staticCache.matrix,staticMatrix,sizeof(staticMatrix)) || separateStatic!=(g_StaticSunClean!=0);
	if ( !CreateSunTarget(g_StaticSunWork,"shadow_static_sun",g_ShadowRes.sun) ||
		(separateStatic && !CreateSunTarget(g_StaticSunClean,"shadow_static_sun_clean",g_ShadowRes.sun)) )
		return Fail(SHADOWMAP_ERR_RESIDENCY);
	if ( !separateStatic )
	{
		DestroyTarget(g_StaticSunClean);
		g_StaticSunClean=0;
	}
	if ( staticRebuild || staticCache.detailGeneration!=staticDetailGeneration || staticCache.hadBillboards!=staticBillboards ||
		(staticBillboards && !SameDetailOrientation(staticCache.detail,data.detail)) )
	{
		StartChart(staticCache,staticMatrix,staticDepth,staticView,staticVolume,staticRebuild,false,staticBillboards,staticDetailGeneration,0);
		staticCache.pendingSkyRegion=data.sunSkyRegion;
		if ( !WritableSunTarget(data,g_StaticSunWork,g_ShadowRes.sun,&staticCache,1) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
		staticCache.pendingWorkTarget=g_StaticSunWork; staticCache.pendingDetail=data.detail;
		staticCache.pendingContentGeneration=data.casterContentGeneration;
	}
	{
		CMatRenderContextPtr pRenderContext( materials );
		PIXEVENT( pRenderContext, "Static sun" );
		if ( !RenderChart(data,staticCache,g_StaticSunClean ? g_StaticSunClean : g_StaticSunWork, g_StaticSunWork,0,0,g_ShadowRes.sun,NULL,0,0,NULL) ) return false;
	}
	if ( staticCache.pending && staticCache.pendingReady )
	{
		CommitChart(data,staticCache);
	}
	if ( staticCache.pending ) ++data.stats.deferredCharts;
	if ( staticCache.valid )
	{
		memcpy(constants.cStaticSunWorldToClip,staticCache.matrix,sizeof(staticCache.matrix));
		memcpy(constants.cShadowDepthRecords[4],staticCache.depth,sizeof(staticCache.depth));
		constants.cStaticSunRect[2]=g_ShadowRes.sun;
		if ( !data.Lease(g_StaticSunWork) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
		data.packet.staticSunTarget=g_StaticSunWork; constants.cShadowView1[3]|=DX12_SHADOW_VIEW_STATIC_SUN_VALID;
	}
	if ( data.staticSunOnly ) return true;
	// Self-shadowing needs texels of a fraction of a unit; the main charts give the whole weapon a few texels.
	const bool viewModelSelf=data.kind==SHADOWMAP_VIEW_VIEWMODEL && data.selfCasters.Count() && r_shadowmap_viewmodel_self.GetBool();
	// r_shadowmap_viewmodel_self overrides r_shadowmap_viewmodel_cascade: its own set holds one cascade, so a frame
	// without viewmodel casters samples the main cascades instead.
	if ( data.kind==SHADOWMAP_VIEW_VIEWMODEL && !viewModelSelf && ( !r_shadowmap_viewmodel_cascade.GetBool() || r_shadowmap_viewmodel_self.GetBool() ) )
	{
		// No cascade of its own: one chart render and its depth restore less per frame. A receiver outside the main
		// charts' cores (a viewmodel field of view wider than the main one) falls back to the static sun map.
		const MainSunCascades_t &main=g_MainSunCascades;
		if ( main.frame!=gpGlobals->framecount || !main.target ) return true;
		constants.cSunTravel[3]=main.farDepth; constants.cSunBasisX[3]=0.9f*main.farDepth;
		memcpy(constants.cCascadeSplits,main.splits,sizeof(main.splits)); memcpy(constants.cCascadeBlend,main.blend,sizeof(main.blend));
		memcpy(constants.cShadowDepthRecords,main.depth,sizeof(main.depth));
		memcpy(constants.cSunWorldToClip,main.worldToClip,sizeof(main.worldToClip)); memcpy(constants.cCascadeRects,main.rects,sizeof(main.rects));
		if ( !data.Lease(main.target) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
		data.packet.cascadeAtlasTarget=main.target; constants.cShadowView1[3]|=DX12_SHADOW_VIEW_CSM_VALID;
		return true;
	}
	const int cascadeOwner=data.kind==SHADOWMAP_VIEW_VIEWMODEL ? 1 : 0;
	SunCascadeTargets_t &cascade=g_CascadeTargets[cascadeOwner];
	// The self-shadow set renders cascade 0 only (rect 0,0): one csm square, a quarter of the four-cascade atlas.
	const int atlasSize=viewModelSelf ? g_ShadowRes.csm : g_ShadowRes.atlas;
	if ( cascade.size && cascade.size!=atlasSize )
	{
		// r_shadowmap_viewmodel_self toggled: replace the set once no packet leases it; meanwhile the static sun map.
		if ( !TargetIdle(cascade.clean) || !TargetIdle(cascade.work) || !TargetIdle(cascade.rigid) ) return true;
		ResetCascadeTargets(cascade);
	}
	float splits[5],blend[3],farDepth=MIN(data.receiver.zFar,r_csm_distance.GetFloat());
	const bool haveSplits=ShadowMapScene_CascadeSplits(data.receiver.zNear,farDepth,r_csm_split_log.GetFloat(),splits,blend);
	// Fewer cascades keep the near splits unchanged and end the dynamic range at the last kept split; the shader's
	// existing coverage fade (0.9-1.0 of the far distance) then hands receivers over to the static sun map.
	int cascadeCount=r_csm_cascades.GetInt();
	if ( haveSplits && viewModelSelf )
	{
		// One cascade over the viewmodel's own depth range: every receiver lies before 0.9 of it, where the coverage
		// fade towards the static sun map starts.
		const float fit=MIN(farDepth,MAX(data.receiverMaxDepth/0.9f,2.0f*data.receiver.zNear));
		for ( int i=1;i<5;++i ) splits[i]=fit;
		cascadeCount=1;
	}
	if ( haveSplits && cascadeCount<4 )
	{
		farDepth=splits[cascadeCount];
		for ( int i=cascadeCount-1;i<3;++i ) blend[i]=0;
	}
	constants.cSunTravel[3]=farDepth; constants.cSunBasisX[3]=0.9f*farDepth;
	if ( !haveSplits )
	{
		for ( int i=0;i<4;++i )
		{
			ShadowCache_t &cache=cascade.caches[i];
			cache.pending=false; cache.staticGeneration=0; cache.dirty=true;
		}
		return true;
	}
	// Every cascade starts at the static/world box. A caster contained by
	// that box cannot enlarge it, irrespective of the cascade square.
	CUtlVector<int> &outliers=data.sunDepthOutliers;
	outliers.RemoveAll();
	for ( int c=0;c<data.casters.Count();++c )
	{
		const ShadowMapSceneCaster_t &caster=data.casters[c];
		if ( !caster.immutable && !(caster.mins.x>=staticMins.x && caster.mins.y>=staticMins.y && caster.mins.z>=staticMins.z &&
			caster.maxs.x<=staticMaxs.x && caster.maxs.y<=staticMaxs.y && caster.maxs.z<=staticMaxs.z) )
			outliers.AddToTail(c);
	}
	for ( int i=0;i<4;++i ) constants.cCascadeSplits[i]=splits[i+1];
	for ( int i=0;i<3;++i ) constants.cCascadeBlend[i]=blend[i];
	if ( !CreateSunTarget(cascade.clean,kCascadeTargetNames[cascadeOwner][0],atlasSize) || !CreateSunTarget(cascade.work,kCascadeTargetNames[cascadeOwner][1],atlasSize) )
		return Fail(SHADOWMAP_ERR_RESIDENCY);
	cascade.size=atlasSize;
	bool anyCascade=false;
	for ( int i=0;i<cascadeCount;++i )
	{
		VPROF_BUDGET( "ShadowMapsDX12::BuildSun.Cascade", "Shadowmaps" );
		float nearSlice=splits[i]-(i?blend[i-1]:0), farSlice=splits[i+1]+(i<3?blend[i]:0);
		// The shader reaches cascade i only at camera-forward distances >= nearSlice; no receiver of this view lies
		// there, so it is never sampled. Its cache stays untouched and its packet entry wholly zero (absent).
		if ( nearSlice>data.receiverMaxDepth ) continue;
		Vector corners[8]; ReceiverCorners(data.receiver,receiverClip,forward,nearSlice,farSlice,corners);
		// The slice's bounding sphere, or (r_csm_eye_centered) the sphere around the eye that holds the slice. The
		// second does not move when the camera turns, so turning never leaves a kept square: every refit re-renders
		// the chart's static, rigid and overlay layers. It is about a fifth larger.
		const bool eyeCentered=r_csm_eye_centered.GetBool();
		Vector sphereCenter(0,0,0);
		if ( eyeCentered ) sphereCenter=data.receiver.origin;
		else { for ( int c=0;c<8;++c ) sphereCenter+=corners[c]; sphereCenter*=1.0f/8; }
		float sphereRadius=1; for ( int c=0;c<8;++c ) sphereRadius=MAX(sphereRadius,(corners[c]-sphereCenter).Length());
		sphereRadius=ceilf(sphereRadius*16)/16; sphereRadius+=2*sphereRadius/g_ShadowRes.csmUseful;
		// The square keeps a margin around the slice sphere. Keep that square (and its chart) while the sphere and the
		// receiver/caster depth range stay inside it and it is at most one more margin too large (FOV zoom). The quantized
		// sphere radius jitters as the camera turns, so it is not an equality key.
		const float squareRadius=sphereRadius*kSunCascadeMargin;
		// Extend upstream through world and RELEVANT dynamic bounds. An actor
		// outside this XY square must not perturb the other cascades' caches.
		float halfExtent=0;
		auto depthBounds=[&]( const Vector &center, Vector &mins, Vector &maxs )
		{
			mins=staticMins; maxs=staticMaxs;
			for ( int c=0;c<outliers.Count();++c )
			{
				const ShadowMapSceneCaster_t &caster=data.casters[outliers[c]];
				if ( SunBoxOverlapsSquare(caster,center,halfExtent,basisX,basisY) ) AddBounds(mins,maxs,caster.mins,caster.maxs);
			}
			// The eye sphere's own box, not the slice corners inside it: the depth range must not depend on the view direction either.
			const Vector sphereExtent(sphereRadius,sphereRadius,sphereRadius);
			if ( eyeCentered ) AddBounds(mins,maxs,sphereCenter-sphereExtent,sphereCenter+sphereExtent);
			else for ( int c=0;c<8;++c ) AddBounds(mins,maxs,corners[c],corners[c]);
		};
		auto travelRange=[&]( const Vector &mins, const Vector &maxs, float &lo, float &hi )
		{
			lo=FLT_MAX; hi=-FLT_MAX;
			for ( int c=0;c<8;++c ) { float d=DotProduct(BoxCorner(mins,maxs,c),travel); lo=MIN(lo,d); hi=MAX(hi,d); }
		};
		SunCascadeFit_t &fit=cascade.fits[i];
		auto covers=[&]( const SunCascadeFit_t &candidate )
		{
			return candidate.valid && candidate.radius<=squareRadius*kSunCascadeMargin &&
				fabsf(DotProduct(sphereCenter-candidate.center,basisX))+sphereRadius<=candidate.radius &&
				fabsf(DotProduct(sphereCenter-candidate.center,basisY))+sphereRadius<=candidate.radius;
		};
		// AcquireView pins the last completed packet, so consecutive MAIN packets
		// alternate pooled entries. Prefer the physical cache's fit whenever it
		// still covers this receiver; otherwise this entry computes a new exact fit.
		if ( covers(cascade.fits[i]) ) fit=cascade.fits[i];
		bool keep=covers(fit);
		Vector snapped,depthMins,depthMaxs;
		if ( keep )
		{
			halfExtent=ShadowMapScene_RenderedOrthoHalfExtent(fit.radius,g_ShadowRes.csm,g_ShadowRes.csmUseful);
			depthBounds(fit.center,depthMins,depthMaxs);
			float lo,hi,fitLo,fitHi;
			travelRange(depthMins,depthMaxs,lo,hi); travelRange(fit.depthMins,fit.depthMaxs,fitLo,fitHi);
			keep=lo>=fitLo && hi<=fitHi;
		}
		float usedRadius=squareRadius;
		if ( keep )
		{
			snapped=fit.center; depthMins=fit.depthMins; depthMaxs=fit.depthMaxs; usedRadius=fit.radius;
		}
		else
		{
			snapped=SnapSunCenter(sphereCenter,squareRadius,basisX,basisY,g_ShadowRes.csmUseful);
			halfExtent=ShadowMapScene_RenderedOrthoHalfExtent(squareRadius,g_ShadowRes.csm,g_ShadowRes.csmUseful);
			depthBounds(snapped,depthMins,depthMaxs);
			// Pad by the margin so receiver corners moving inside the square do not leave the depth range.
			const Vector pad(squareRadius-sphereRadius,squareRadius-sphereRadius,squareRadius-sphereRadius);
			depthMins-=pad; depthMaxs+=pad;
			fit.valid=true; fit.center=snapped; fit.radius=squareRadius; fit.depthMins=depthMins; fit.depthMaxs=depthMaxs;
		}
		VMatrix clip, clipToWorld; CViewSetup lightView; float depth[4],matrix[16];
		SunProjection(depthMins,depthMaxs,snapped,usedRadius,travel,basisX,basisY,g_ShadowRes.csm,g_ShadowRes.csmUseful,clip,clipToWorld,lightView,depth);
		CopyMatrix(clip,matrix);
		int x=(i&1)*g_ShadowRes.csm,y=(i/2)*g_ShadowRes.csm;
		ShadowCasterVolume_t volume; if ( !ExtractVolume(clip,volume,&clipToWorld) ) return false;
		AddReportVolume(data,-1-i,volume);
		ShadowCache_t &cache=cascade.caches[i];
		CollectLocalFaceCasters(data,volume);
		bool billboards=DetailObjectSystem()->HasShadowCasters(volume,true), dynamic=data.localFaceCasters.Count()!=0;
		uint32 detailGeneration=billboards ? data.detail.m_nGeneration : 0;
		bool rebuild=!cache.valid || cache.staticGeneration!=g_StaticGeneration || cache.skyRegion!=data.sunSkyRegion ||
			memcmp(cache.matrix,matrix,sizeof(matrix)) || memcmp(cache.depth,depth,sizeof(depth));
		if ( !rebuild && ReuseCommittedChart(data,cache,cascade.work,0,billboards,detailGeneration) )
		{
			if ( cache.committedFrame!=gpGlobals->framecount ) ++data.stats.crossFrameReusedSunCharts;
		}
		else
		{
			StartChart(cache,matrix,depth,lightView,volume,rebuild,dynamic,billboards,detailGeneration,0);
			cache.pendingSkyRegion=data.sunSkyRegion;
			if ( !WritableSunTarget(data,cascade.work,atlasSize,cascade.caches,4) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
			CaptureChartContent(data,cache,cascade.work);
		}
		{
			CMatRenderContextPtr pRenderContext( materials );
			PIXEVENT( pRenderContext, "Sun cascade" );
			if ( !RenderChart(data,cache,cascade.clean,cascade.work,x,y,g_ShadowRes.csm,&cascade.rigid,atlasSize,atlasSize,kCascadeTargetNames[cascadeOwner][2],-1-i) ) return false;
		}
		if ( cache.pending && cache.pendingReady )
		{
			cascade.volumes[i]=cache.pendingVolume;
			cascade.fits[i]=fit;
			CommitChart(data,cache,-1-i);
		}
		if ( cache.pending ) ++data.stats.deferredCharts;
		if ( cache.valid )
		{
			memcpy(constants.cSunWorldToClip[i],cache.matrix,sizeof(cache.matrix));
			memcpy(constants.cShadowDepthRecords[i],cache.depth,sizeof(cache.depth));
			constants.cCascadeRects[i][0]=x; constants.cCascadeRects[i][1]=y; constants.cCascadeRects[i][2]=g_ShadowRes.csm;
			anyCascade=true;
		}
		else ++data.stats.initializingCharts;
	}
	if ( anyCascade )
	{
		if ( !data.Lease(cascade.work) ) return Fail(SHADOWMAP_ERR_RESIDENCY);
		data.packet.cascadeAtlasTarget=cascade.work; constants.cShadowView1[3]|=DX12_SHADOW_VIEW_CSM_VALID;
	}
	if ( data.kind==SHADOWMAP_VIEW_VIEWMODEL && !AddViewModelSelfShadow(data,cascade) ) return false;
	if ( data.kind==SHADOWMAP_VIEW_MAIN )
	{
		MainSunCascades_t &main=g_MainSunCascades;
		main.frame=gpGlobals->framecount; main.target=data.packet.cascadeAtlasTarget; main.farDepth=farDepth;
		memcpy(main.splits,constants.cCascadeSplits,sizeof(main.splits)); memcpy(main.blend,constants.cCascadeBlend,sizeof(main.blend));
		memcpy(main.depth,constants.cShadowDepthRecords,sizeof(main.depth));
		memcpy(main.worldToClip,constants.cSunWorldToClip,sizeof(main.worldToClip)); memcpy(main.rects,constants.cCascadeRects,sizeof(main.rects));
	}
	return true;
}

ShadowTileRect_t ProjectInfluence( const LocalLight_t &local, const CShadowViewData &data, const VMatrix &clip, const Vector &forward, int tilesX, int tilesY )
{
	ShadowTileRect_t rect={0,0,tilesX,tilesY};
	if ( local.world.radius<=0 ) return rect;
	Vector corners[8];
	if ( local.influence.cube ) for ( int i=0;i<8;++i ) corners[i]=BoxCorner(local.influence.mins,local.influence.maxs,i);
	else
	{
		Vector f=local.world.normal,r,u; VectorNormalize(f); ShadowMapScene_SunBasis(f,r,u);
		for ( int i=0;i<8;++i )
		{
			float d=i&4?local.influence.zFar:local.influence.zNear;
			corners[i]=local.world.origin+(f+(r*(i&1?1:-1)+u*(i&2?1:-1))*local.influence.tanRenderedHalfFov)*d;
		}
	}
	float minX=FLT_MAX,minY=FLT_MAX,maxX=-FLT_MAX,maxY=-FLT_MAX;
	int projected=0;
	const Vector &eye=data.receiver.origin;
	const float nearPlane=data.receiver.zNear+0.25f;
	for ( int i=0;i<8;++i )
	{
		const float depthI=DotProduct(corners[i]-eye,forward);
		if ( depthI>nearPlane )
		{
			const float w=clip[3][0]*corners[i].x+clip[3][1]*corners[i].y+clip[3][2]*corners[i].z+clip[3][3];
			if ( w>1e-4f )
			{
				float x=(clip[0][0]*corners[i].x+clip[0][1]*corners[i].y+clip[0][2]*corners[i].z+clip[0][3])/w;
				float y=(clip[1][0]*corners[i].x+clip[1][1]*corners[i].y+clip[1][2]*corners[i].z+clip[1][3])/w;
				x=(0.5f*x+0.5f)*data.receiver.width; y=(0.5f-0.5f*y)*data.receiver.height;
				minX=MIN(minX,x); maxX=MAX(maxX,x); minY=MIN(minY,y); maxY=MAX(maxY,y);
				++projected;
			}
		}
		else for ( int j=0;j<8;++j )
		{
			const float depthJ=DotProduct(corners[j]-eye,forward);
			if ( depthJ<=nearPlane || depthJ==depthI ) continue;
			const float t=(nearPlane-depthI)/(depthJ-depthI);
			const Vector p=corners[i]+(corners[j]-corners[i])*t;
			const float w=clip[3][0]*p.x+clip[3][1]*p.y+clip[3][2]*p.z+clip[3][3];
			if ( w<=1e-4f ) continue;
			float x=(clip[0][0]*p.x+clip[0][1]*p.y+clip[0][2]*p.z+clip[0][3])/w;
			float y=(clip[1][0]*p.x+clip[1][1]*p.y+clip[1][2]*p.z+clip[1][3])/w;
			x=(0.5f*x+0.5f)*data.receiver.width; y=(0.5f-0.5f*y)*data.receiver.height;
			minX=MIN(minX,x); maxX=MAX(maxX,x); minY=MIN(minY,y); maxY=MAX(maxY,y);
			++projected;
		}
	}
	if ( !projected )
	{
		const float radius=local.world.radius;
		if ( radius>0 && (local.world.origin-eye).LengthSqr()<radius*radius ) return rect;
		return ShadowTileRect_t{tilesX,0,tilesX,0};
	}
	// Round outward by a pixel for raster/jitter boundaries, and clamp FLOAT
	// coordinates before conversion: a very large projected box must cover the
	// viewport, not overflow an integer and silently produce an empty CSR rect.
	minX=clamp(minX-1,0.0f,(float)data.receiver.width); minY=clamp(minY-1,0.0f,(float)data.receiver.height);
	maxX=clamp(maxX+1,0.0f,(float)data.receiver.width); maxY=clamp(maxY+1,0.0f,(float)data.receiver.height);
	rect.x0=(int)floorf(minX/16); rect.y0=(int)floorf(minY/16);
	rect.x1=MIN((int)floorf(maxX/16)+1,tilesX); rect.y1=MIN((int)floorf(maxY/16)+1,tilesY);
	return rect;
}
// The fields of a view light that rank it: the 608-byte RuntimeShadowLightGpu (shadow matrices, face rects) is
// copied down once per view so the per-tile ranking walks a compact array.
struct TileSpecularLight_t
{
	Vector origin, travelDirection;
	float attenuationRadius, capDist, constantAttn, linearAttn, quadraticAttn;
	float innerConeCos, outerConeCos, exponent, fadeStart, fadeEnd, luminance;
	bool spot;
};
// Unshadowed radiance (luminance) of one view light at a world point: the scalar twin of the shader's
// StandardLightRadianceInRange (attenuation/cap, spot cone, fade, radius), used only to rank a tile's
// specular candidates. Diffuse is never ranked or dropped.
float TileSpecularScore( const TileSpecularLight_t &light, const Vector &point )
{
	const Vector offset = light.origin - point;
	const float distance = offset.Length();
	if ( distance <= 0.0f || ( light.attenuationRadius > 0.0f && distance > light.attenuationRadius ) ) return 0.0f;
	const float clamped = MAX( distance, 1.0f );
	const float evaluation = light.capDist > 0.0f ? MIN( clamped, light.capDist ) : clamped;
	const float denominator = light.constantAttn + evaluation * light.linearAttn + evaluation * evaluation * light.quadraticAttn;
	float falloff = denominator > 0.0f ? 1.0f / denominator : 0.0f;
	if ( light.spot )
	{
		const float coneDot = -DotProduct( offset, light.travelDirection ) / distance;
		float cone = 1.0f;
		if ( coneDot <= light.innerConeCos )
		{
			cone = clamp( ( coneDot - light.outerConeCos ) / ( light.innerConeCos - light.outerConeCos ), 0.0f, 1.0f );
			if ( light.exponent != 0.0f && light.exponent != 1.0f ) cone = powf( cone, light.exponent );
		}
		falloff = coneDot <= light.outerConeCos ? 0.0f : falloff * coneDot * cone;
	}
	if ( light.fadeEnd > light.fadeStart )
	{
		const float t = 1.0f - clamp( ( clamped - light.fadeStart ) / ( light.fadeEnd - light.fadeStart ), 0.0f, 1.0f );
		falloff *= t * t * t * ( t * ( t * 6.0f - 15.0f ) + 10.0f );
	}
	return light.luminance * falloff;
}
bool BuildTiles( CShadowViewData &data, const VMatrix &clip, const Vector &forward )
{
	VPROF_BUDGET( "ShadowMapsDX12::BuildTiles", "Shadowmaps" );
	int x=(data.receiver.width+15)/16,y=(data.receiver.height+15)/16;
	uint64 tileCount=(uint64)x*y;
	if ( !x || !y || tileCount>INT_MAX/2 ) return Fail(SHADOWMAP_ERR_RESIDENCY);
	data.ranges.SetCount((int)tileCount*2);
	data.rects.SetCount(data.relevant.Count());
	data.tileRunIndices.SetCount(data.relevant.Count());
	{
		VPROF_BUDGET( "ShadowMapsDX12::BuildTiles.CountEntries", "Shadowmaps" );
		for ( int l=0;l<data.relevant.Count();++l )
		{
			ShadowTileRect_t rect=ProjectInfluence(LightByOwner(data.relevant[l]),data,clip,forward,x,y); data.rects[l]=rect;
		}
	}
	data.indices.RemoveAll();
	{
		VPROF_BUDGET( "ShadowMapsDX12::BuildTiles.FillIndices", "Shadowmaps" );
		// A tile range is an offset/count, not an exclusive allocation. Share
		// the exact ascending list across each rectangle-edge cell instead of
		// copying it once per pixel tile (most locals cover the whole view).
		for ( int row=0;row<y; )
		{
			int nextRow=y;
			for ( int l=0;l<data.rects.Count();++l )
			{
				const ShadowTileRect_t &rect=data.rects[l];
				if ( rect.y0>row ) nextRow=MIN(nextRow,rect.y0);
				if ( rect.y1>row ) nextRow=MIN(nextRow,rect.y1);
			}
			for ( int column=0;column<x; )
			{
				int next=x, count=0;
				for ( int l=0;l<data.rects.Count();++l )
				{
					const ShadowTileRect_t &rect=data.rects[l];
					if ( row<rect.y0 || row>=rect.y1 ) continue;
					if ( rect.x0>column ) next=MIN(next,rect.x0);
					if ( rect.x1>column ) next=MIN(next,rect.x1);
					if ( column>=rect.x0 && column<rect.x1 ) data.tileRunIndices[count++]=l;
				}
				const uint32 first=data.indices.Count();
				if ( count>INT_MAX-data.indices.Count() ) return Fail(SHADOWMAP_ERR_RESIDENCY);
				if ( count )
				{
					int at=data.indices.AddMultipleToTail(count);
					memcpy(data.indices.Base()+at,data.tileRunIndices.Base(),count*sizeof(uint32));
				}
				for ( int bandRow=row;bandRow<nextRow;++bandRow )
					for ( int tile=column;tile<next;++tile )
					{
						data.ranges[2*(bandRow*x+tile)]=first;
						data.ranges[2*(bandRow*x+tile)+1]=count;
					}
				column=next;
			}
			row=nextRow;
		}
	}
	data.packet.constants.cShadowView1[0]=x; data.packet.constants.cShadowView1[1]=y;
	// Per-tile world-specular top-4 (view-light indices, 0xFFFFFFFF padding): ranked by unshadowed
	// radiance at the point of the tile-centre ray closest to each light. Built once per view packet;
	// the shader only tests membership, diffuse is unaffected. See r_world_local_specular.
	// Only the world shader's cap reads it, and stdshader applies the cap only while baked-only lights add
	// specular (r_world_baked_specular): every other view publishes the neutral list and skips the
	// tiles x lights ranking, which otherwise dominates the frame's CPU time in light-dense rooms.
	data.tileSpecular.SetCount( (int) tileCount * 4 );
	memset( data.tileSpecular.Base(), 0xFF, (size_t) data.tileSpecular.Count() * sizeof( uint32 ) );
	static ConVarRef worldSpecularCap( "r_world_local_specular" ), worldBakedSpecular( "r_world_baked_specular" );
	if ( data.kind != SHADOWMAP_VIEW_VIEWMODEL && worldSpecularCap.GetInt() != 0 && worldBakedSpecular.GetBool() )
	{
		VPROF_BUDGET( "ShadowMapsDX12::BuildTiles.Specular", "Shadowmaps" );
		static CUtlVector<TileSpecularLight_t> rankLights; // main-thread scratch, reused across views
		rankLights.SetCount( data.lights.Count() );
		for ( int l = 0; l < data.lights.Count(); ++l )
		{
			const RuntimeShadowLightGpu &source = data.lights[l];
			TileSpecularLight_t &light = rankLights[l];
			light.origin.Init( source.origin[0], source.origin[1], source.origin[2] );
			light.travelDirection.Init( source.travelDirection[0], source.travelDirection[1], source.travelDirection[2] );
			light.attenuationRadius = source.attenuationRadius; light.capDist = source.capDist;
			light.constantAttn = source.constantAttn; light.linearAttn = source.linearAttn; light.quadraticAttn = source.quadraticAttn;
			light.innerConeCos = source.innerConeCos; light.outerConeCos = source.outerConeCos; light.exponent = source.exponent;
			light.fadeStart = source.fadeStart; light.fadeEnd = source.fadeEnd;
			light.luminance = source.radiance[0] * 0.2126f + source.radiance[1] * 0.7152f + source.radiance[2] * 0.0722f;
			light.spot = source.type == DX12_SHADOW_LIGHT_SPOT;
		}
		VMatrix inverse;
		const bool haveInverse = MatrixInverseGeneral( clip, inverse );
		const Vector eye = data.receiver.origin;
		for ( int ty = 0; haveInverse && ty < y; ++ty )
		{
			for ( int tx = 0; tx < x; ++tx )
			{
				uint32 *out = data.tileSpecular.Base() + 4 * ( ty * x + tx );
				const float ndcX = ( ( tx + 0.5f ) / x ) * 2.0f - 1.0f;
				const float ndcY = 1.0f - ( ( ty + 0.5f ) / y ) * 2.0f;
				Vector a = Unproject( inverse, ndcX, ndcY, 0.0f ), b = Unproject( inverse, ndcX, ndcY, 1.0f );
				Vector dir = b - a;
				if ( dir.NormalizeInPlace() <= 0.0f ) continue;
				float best[4] = {};
				const uint32 first = data.ranges[2 * ( ty * x + tx )], count = data.ranges[2 * ( ty * x + tx ) + 1];
				for ( uint32 k = 0; k < count; ++k )
				{
					const uint32 index = data.indices[first + k];
					const TileSpecularLight_t &light = rankLights[index];
					const float t = MAX( DotProduct( light.origin - eye, dir ), 0.0f );
					const float score = TileSpecularScore( light, eye + dir * t );
					if ( score <= 0.0f ) continue;
					float carryScore = score;
					uint32 carryIndex = index;
					for ( int slot = 0; slot < 4; ++slot )
					{
						if ( carryScore > best[slot] )
						{
							const float ts = best[slot];
							const uint32 ti = out[slot];
							best[slot] = carryScore; out[slot] = carryIndex;
							carryScore = ts; carryIndex = ti;
						}
					}
				}
			}
		}
	}
	data.packet.tileCount=(uint32)tileCount; data.packet.tileRanges=data.ranges.Base();
	data.packet.tileIndices=data.indices.Base(); data.packet.tileIndexCount=data.indices.Count();
	data.packet.tileSpecular=data.tileSpecular.Base(); data.packet.tileSpecularCount=(uint32)data.tileSpecular.Count();
	data.stats.csrEntries=data.indices.Count(); return true;
}

#ifdef _DEBUG
Vector ProjectionUvDepth( const VMatrix &clip, const Vector &point )
{
	float w=clip[3][0]*point.x+clip[3][1]*point.y+clip[3][2]*point.z+clip[3][3];
	float x=clip[0][0]*point.x+clip[0][1]*point.y+clip[0][2]*point.z+clip[0][3];
	float y=clip[1][0]*point.x+clip[1][1]*point.y+clip[1][2]*point.z+clip[1][3];
	float z=clip[2][0]*point.x+clip[2][1]*point.y+clip[2][2]*point.z+clip[2][3];
	return Vector(0.5f+0.5f*x/w,0.5f-0.5f*y/w,z/w);
}

// These checks exercise the same uncapped BSP/RLE and residency algorithms used
// by the renderer, without engine rendering state or baked/shader radiance.
void CameraPvsSelectionSelfCheck()
{
	unsigned char decoded[4]={};
	const unsigned char encoded[]={5,0,2,128};
	Assert(CShadowCameraPvs::DecodeRow(encoded,4,0,decoded,4));
	Assert(decoded[0]==5 && decoded[1]==0 && decoded[2]==0 && decoded[3]==128);
	Assert(!CShadowCameraPvs::DecodeRow(encoded,3,0,decoded,4));
	const unsigned char zeroRun[]={0,0}, oversizedRun[]={0,5};
	Assert(!CShadowCameraPvs::DecodeRow(zeroRun,2,0,decoded,4));
	Assert(!CShadowCameraPvs::DecodeRow(oversizedRun,2,0,decoded,4));
	Assert(!CShadowCameraPvs::DecodeRow(encoded,4,-1,decoded,4));
	Assert(!CShadowCameraPvs::DecodeRow(encoded,4,4,decoded,4));

	CShadowCameraPvs pvs;
	pvs.planes.SetCount(2); pvs.nodes.SetCount(2); pvs.leafClusters.SetCount(3);
	for ( int i=0;i<2;++i ) { pvs.planes[i].normal.Init(1,0,0); pvs.planes[i].dist=i ? -64.0f : 0.0f; pvs.nodes[i].planenum=i; }
	pvs.nodes[0].children[0]=-1; pvs.nodes[0].children[1]=1;
	pvs.nodes[1].children[0]=-2; pvs.nodes[1].children[1]=-3;
	pvs.leafClusters[0]=0; pvs.leafClusters[1]=-1; pvs.leafClusters[2]=1;
	pvs.visibility.SetCount(22); memset(pvs.visibility.Base(),0,22);
	const int clusterCount=2, firstRow=20, secondRow=21;
	memcpy(pvs.visibility.Base(),&clusterCount,4);
	memcpy(pvs.visibility.Base()+4,&firstRow,4); memcpy(pvs.visibility.Base()+12,&secondRow,4);
	pvs.visibility[20]=1; pvs.visibility[21]=2;
	Assert(pvs.Validate());
	CUtlVector<unsigned char> nearClusters, farClusters, boundaryClusters, emptyClusters, finiteClusters;
	pvs.BuildLightClusters(Vector(32,0,0),0,vec3_origin,vec3_origin,false,nearClusters);
	pvs.BuildLightClusters(Vector(-96,0,0),1,vec3_origin,vec3_origin,false,farClusters);
	pvs.BuildLightClusters(vec3_origin,-1,vec3_origin,vec3_origin,false,boundaryClusters);
	pvs.BuildLightClusters(Vector(-32,0,0),-1,vec3_origin,vec3_origin,false,emptyClusters);
	pvs.BuildLightClusters(Vector(-32,0,0),-1,Vector(-96,-8,-8),Vector(-16,8,8),true,finiteClusters);
	Assert(boundaryClusters[0]==1 && emptyClusters[0]==0 && finiteClusters[0]==2);
	pvs.UpdateCamera(Vector(32,0,0));
	Assert(pvs.Eligible(nearClusters) && !pvs.Eligible(farClusters) && pvs.Eligible(boundaryClusters) && pvs.Eligible(emptyClusters));
	pvs.UpdateCamera(Vector(48,0,0)); // Cached cluster row.
	Assert(!pvs.Eligible(farClusters));
	pvs.UpdateCamera(Vector(-96,0,0));
	Assert(!pvs.Eligible(nearClusters) && pvs.Eligible(farClusters) && pvs.Eligible(finiteClusters));
	pvs.UpdateCamera(Vector(-8,0,0)); // Solid eye recovers neighboring valid cluster.
	Assert(pvs.Eligible(nearClusters) && !pvs.Eligible(farClusters));
	pvs.UpdateCamera(Vector(-32,0,0)); // Fully solid: conservative all-visible.
	Assert(pvs.Eligible(nearClusters) && pvs.Eligible(farClusters));
	pvs.UpdateCamera(vec3_origin); // Plane boundary union, not a dropped eye.
	Assert(pvs.Eligible(boundaryClusters));
	pvs.nodes[1].children[1]=0; Assert(!pvs.Validate()); // Cycle.
	pvs.nodes[1].children[1]=INT_MIN; Assert(!pvs.Validate()); // Invalid negative leaf, no signed overflow.
	pvs.nodes[1].children[1]=-3;
	pvs.visibility[21]=0; Assert(!pvs.Validate()); // Truncated row.
	pvs.visibility[21]=2;
	int badOffset=19; memcpy(pvs.visibility.Base()+4,&badOffset,4); Assert(!pvs.Validate());
	memcpy(pvs.visibility.Base()+4,&firstRow,4); Assert(pvs.Validate());
	pvs.visibility.RemoveAll(); Assert(pvs.Validate());
	pvs.UpdateCamera(Vector(32,0,0)); Assert(pvs.Eligible(farClusters)); // Standard absent vis.
	pvs.Clear();
	// A deep valid tree must never recurse or impose a leaf-list cap.
	pvs.planes.SetCount(1); pvs.planes[0].normal.Init(1,0,0); pvs.planes[0].dist=0;
	pvs.nodes.SetCount(2048); pvs.leafClusters.SetCount(2); pvs.leafClusters[0]=0; pvs.leafClusters[1]=1;
	for ( int n=0;n<pvs.nodes.Count();++n )
	{
		pvs.nodes[n].planenum=0; pvs.nodes[n].children[0]=-1;
		pvs.nodes[n].children[1]=n+1<pvs.nodes.Count() ? n+1 : -2;
	}
	Assert(pvs.Validate()); // No-vis still validates every tree node.
	pvs.visibility.SetCount(22); memset(pvs.visibility.Base(),0,22);
	memcpy(pvs.visibility.Base(),&clusterCount,4);
	memcpy(pvs.visibility.Base()+4,&firstRow,4); memcpy(pvs.visibility.Base()+12,&secondRow,4);
	pvs.visibility[20]=1; pvs.visibility[21]=2; Assert(pvs.Validate());
	pvs.BuildLightClusters(vec3_origin,-1,Vector(-1,-1,-1),Vector(1,1,1),true,finiteClusters);
	Assert(finiteClusters[0]==3); // Must reach the far leaf, past any 256-leaf/node cap.

	Assert(fabsf(ShadowLocalProximityScore(vec3_origin,Vector(10,0,0),true,1)-0.1f)<0.000001f);
	Assert(ShadowLocalProximityScore(vec3_origin,vec3_origin,true,1)==1);
	Assert(ShadowLocalProximityScore(vec3_origin,Vector(1,0,0),false,1)==0);
	Assert(ShadowLocalProximityScore(vec3_origin,Vector(1,0,0),true,0)==0);
	struct RegressionLocal { float score, realtimeWeight; bool resident, desired; };
	CUtlVector<RegressionLocal> locals; locals.SetCount(8);
	CUtlVector<ShadowLightRank_t> ranks; ranks.SetCount(8);
	CUtlVector<float> freeSeconds; freeSeconds.EnsureCapacity(8);
	auto reset=[&]()
	{
		for ( int i=0;i<8;++i )
		{
			locals[i].score=i<4 ? 1.0f : 0.0f; locals[i].resident=i<4;
			locals[i].desired=i<4; locals[i].realtimeWeight=i<4 ? 1.0f : 0.0f;
		}
	};
	auto tick=[&](float delta,int cap,float fade,bool instant=false)
	{
		for ( int i=0;i<8;++i ) { ranks[i].relevantIndex=i; ranks[i].lightId=i; ranks[i].score=locals[i].score; }
		ranks.Sort(LightRankCompare);
		const int limit=cap<0 ? 0 : cap ? cap : locals.Count();
		ShadowHybridChoose(locals,ranks,limit,instant);
		uint32 demotions=0,promotions=0;
		ShadowHybridRetire(locals,ranks,limit,instant,fade*0.5f,delta,freeSeconds,demotions);
		ShadowHybridPromote(locals,ranks,instant,fade*0.5f,freeSeconds,promotions);
		int residents=0;
		for ( int i=0;i<8;++i ) { if ( locals[i].resident ) ++residents; Assert(locals[i].realtimeWeight>=0 && locals[i].realtimeWeight<=1); }
		Assert(residents<=limit);
	};
	reset();
	CViewSetup nearestBefore,nearestAfter; nearestBefore.origin=nearestAfter.origin=vec3_origin;
	nearestBefore.angles=vec3_angle; nearestAfter.angles=Vector(75,180,0);
	for ( int i=0;i<8;++i ) locals[i].score=ShadowLocalProximityScore(nearestBefore.origin,Vector((i+1)*10,0,0),true,1);
	tick(0,4,0.5f,true);
	for ( int i=0;i<8;++i ) Assert(locals[i].resident==(i<4));
	for ( int i=0;i<8;++i ) locals[i].score=ShadowLocalProximityScore(nearestAfter.origin,Vector((i+1)*10,0,0),true,1);
	tick(0,4,0.5f,HybridCameraCut(nearestBefore.origin,nearestAfter.origin));
	for ( int i=0;i<8;++i ) Assert(locals[i].resident==(i<4) && locals[i].desired==(i<4));
	nearestAfter.origin.Init(75,0,0);
	for ( int i=0;i<8;++i ) locals[i].score=ShadowLocalProximityScore(nearestAfter.origin,Vector((i+1)*10,0,0),true,1);
	tick(0,4,0.5f,HybridCameraCut(nearestBefore.origin,nearestAfter.origin));
	for ( int i=0;i<8;++i ) Assert(locals[i].desired==(i>=4)); // Movement, not pitch/yaw, changes priority.
	reset();
	locals[4].score=1.24f; tick(0,4,0.5f); Assert(!locals[4].desired); // 25% priority hysteresis.
	locals[4].score=1.26f; tick(0,4,0.5f); Assert(locals[4].desired && !locals[3].desired);
	reset();
	for ( int i=0;i<8;++i ) locals[i].score=i<4 ? 0.0f : 1.0f;
	tick(0.125f,4,0.5f);
	for ( int i=0;i<4;++i ) Assert(locals[i].resident && locals[i].realtimeWeight==0.5f);
	CViewSetup beforeTurn,afterTurn; beforeTurn.origin=afterTurn.origin=vec3_origin;
	beforeTurn.angles=vec3_angle; afterTurn.angles=Vector(75,180,0);
	beforeTurn.fov=90; afterTurn.fov=120; beforeTurn.m_bOrtho=false; afterTurn.m_bOrtho=true;
	tick(0,4,0.5f,HybridCameraCut(beforeTurn.origin,afterTurn.origin));
	for ( int i=0;i<4;++i ) Assert(locals[i].resident && locals[i].realtimeWeight==0.5f);
	tick(0.125f,4,0.5f);
	for ( int i=0;i<8;++i ) Assert(locals[i].resident==(i>=4) && locals[i].realtimeWeight==0);
	tick(0.125f,4,0.5f);
	for ( int i=4;i<8;++i ) Assert(locals[i].realtimeWeight==0.5f);
	tick(0.125f,4,0.5f);
	for ( int i=4;i<8;++i ) Assert(locals[i].realtimeWeight==1); // Four-light exchange completes in 500ms.
	reset(); for ( int i=0;i<8;++i ) locals[i].score=i<4 ? 0.0f : 1.0f;
	tick(0.5f,4,0.5f); // A crossing frame consumes delta once, no extra frame/ramp.
	for ( int i=0;i<8;++i ) Assert(locals[i].resident==(i>=4) && locals[i].realtimeWeight==(i>=4 ? 1.0f : 0.0f));
	reset(); for ( int i=0;i<8;++i ) locals[i].score=i<4 ? 0.0f : 1.0f;
	tick(0.125f,4,0.5f);
	for ( int i=0;i<8;++i ) locals[i].score=i<4 ? 1.0f : 0.0f;
	tick(0.0625f,4,0.5f);
	for ( int i=0;i<4;++i ) Assert(locals[i].resident && locals[i].realtimeWeight==0.75f); // Reversal from current weight.
	reset(); locals[0].score=0; locals[4].score=1;
	tick(0,0,0); Assert(!locals[0].resident && locals[4].resident); // Cap zero does not bypass PVS/style eligibility.
	reset(); tick(0,2,0.5f);
	Assert(locals[0].resident && locals[1].resident && !locals[2].resident && !locals[3].resident);
	tick(0,-1,0.5f); for ( int i=0;i<8;++i ) Assert(!locals[i].resident && locals[i].realtimeWeight==0); // Disable.
	reset(); for ( int i=0;i<8;++i ) locals[i].score=i<4 ? 0.0f : 1.0f;
	tick(0,4,0); for ( int i=0;i<8;++i ) Assert(locals[i].resident==(i>=4) && locals[i].realtimeWeight==(i>=4 ? 1.0f : 0.0f));
	reset(); locals[4].score=2; tick(0,4,0.5f,true);
	Assert(locals[4].resident && locals[4].realtimeWeight==1 && !locals[3].resident); // Positional cut.
	reset(); locals[0].resident=false; locals[0].realtimeWeight=0;
	tick(0.125f,4,0.5f); Assert(locals[0].resident && locals[0].realtimeWeight==0.5f); // Cold free slot half-ramp.
	Msg("Shadowmaps: camera PVS/RLE/proximity/parallel-500ms/reversal/cap/zero-fade assertions completed\n");
}

void HybridSelectionSelfCheck()
{
	CViewSetup beforeCut,afterCut; beforeCut.origin=afterCut.origin=vec3_origin;
	beforeCut.angles=afterCut.angles=vec3_angle; beforeCut.fov=afterCut.fov=90;
	beforeCut.m_bOrtho=afterCut.m_bOrtho=false;
	Assert(!HybridCameraCut(beforeCut.origin,afterCut.origin));
	afterCut.origin.x=255; Assert(!HybridCameraCut(beforeCut.origin,afterCut.origin));
	afterCut.origin.x=256; Assert(HybridCameraCut(beforeCut.origin,afterCut.origin));
	afterCut.origin=vec3_origin; afterCut.angles.y=180; Assert(!HybridCameraCut(beforeCut.origin,afterCut.origin));
	afterCut.angles=vec3_angle; afterCut.fov=105; Assert(!HybridCameraCut(beforeCut.origin,afterCut.origin));
	afterCut.m_bOrtho=true; Assert(!HybridCameraCut(beforeCut.origin,afterCut.origin));
	// Retire a face from a shared page without checking whole-page idleness or
	// mutating any target: another resident and leased old pixels must survive.
	LocalPage_t page; LocalLight_t retiring;
	page.work=42; page.clean=43; page.rigid=44; page.owners[3]=2; page.owners[4]=1;
	retiring.page[0]=0; retiring.slot[0]=3; retiring.cache[0].valid=retiring.cache[0].rigidValid=true;
	DetachLocalFace(page,retiring,0,2);
	Assert(page.owners[3]==-1 && page.owners[4]==1 && page.ownershipChanged);
	Assert(page.work==42 && page.clean==43 && page.rigid==44);
	Assert(retiring.page[0]==-1 && retiring.slot[0]==-1 && !retiring.cache[0].valid && !retiring.cache[0].rigidValid);
	Assert(HybridNonnegativeSetting("0",4)==0);
	Assert(HybridNonnegativeSetting("-1",4)==4);
	Assert(HybridNonnegativeSetting("nan",4)==4);
	Assert(HybridNonnegativeSetting("junk",4)==4);
	Assert(HybridNonnegativeSetting("4junk",4)==4);
	ShadowLightRank_t a={}, b={}; a.score=b.score=1; a.lightId=3; b.lightId=4;
	Assert(LightRankCompare(&a,&b)<0 && LightRankCompare(&b,&a)>0);
	Msg("Shadowmaps: hybrid settings/tie/positional-cut/retirement assertions completed\n");
}

void ProjectionSelfCheck()
{
	HybridSelectionSelfCheck();
	CameraPvsSelectionSelfCheck();
	dworldlight_t light; memset(&light,0,sizeof(light)); light.type=emit_point;
	const float core=18.0f/512.0f;
	for ( int face=0;face<6;++face )
	{
		Vector f,u,r; ShadowMapScene_CubeFaceBasis(face,f,u,r);
		VMatrix view,projection,clip; float t;
		ShadowMapScene_LocalFaceMatrices(light,face,0.1f,100,512,476,view,projection,clip,t);
		Vector center=ProjectionUvDepth(clip,f*10);
		Assert(fabsf(center.x-0.5f)<0.00001f && fabsf(center.y-0.5f)<0.00001f);
		Assert(fabsf(ProjectionUvDepth(clip,f*0.1f).z)<0.00001f);
		Assert(fabsf(ProjectionUvDepth(clip,f*100).z-1)<0.00001f);
		Assert(ShadowMapScene_SelectCubeFace(f)==face);
		for ( int axis=0;axis<2;++axis ) for ( int sign=-1;sign<=1;sign+=2 )
		{
			Vector basis=axis?u:r;
			Vector corePoint=ProjectionUvDepth(clip,(f+basis*sign)*10);
			float edge=axis?corePoint.y:corePoint.x;
			float expected=(axis?-sign:sign)<0?core:1-core;
			AssertMsg(fabsf(edge-expected)<0.00001f,"cube logical core fits useful square");
			Vector guardPoint=ProjectionUvDepth(clip,(f+basis*(sign*t))*10);
			edge=axis?guardPoint.y:guardPoint.x;
			expected=(axis?-sign:sign)<0?0:1;
			AssertMsg(fabsf(edge-expected)<0.00001f,"cube rendered guard edge");
			Vector seam=f+basis*(sign*1.001f);
			int neighbor=ShadowMapScene_SelectCubeFace(seam);
			Assert(neighbor!=face);
			VMatrix neighborView,neighborProjection,neighborClip; float neighborTan;
			ShadowMapScene_LocalFaceMatrices(light,neighbor,0.1f,100,512,476,neighborView,neighborProjection,neighborClip,neighborTan);
			Vector uv=ProjectionUvDepth(neighborClip,seam*10),nf,nu,nr;
			ShadowMapScene_CubeFaceBasis(neighbor,nf,nu,nr);
			Vector recovered=nf+nr*((uv.x-0.5f)*2*neighborTan)+nu*((0.5f-uv.y)*2*neighborTan);
			VectorNormalize(recovered); VectorNormalize(seam);
			AssertMsg(DotProduct(recovered,seam)>0.99999f,"neighbor chart seam ray round trip");
			Assert(uv.x>=core-0.001f && uv.x<=1-core+0.001f && uv.y>=core-0.001f && uv.y<=1-core+0.001f);
		}
	}
	Assert(ShadowMapScene_SelectCubeFace(Vector(1,1,1))==0);
	Assert(ShadowMapScene_SelectCubeFace(Vector(0,1,1))==2);
	Vector travel(0.70710678f,0,-0.70710678f),x,y;
	ShadowMapScene_SunBasis(travel,x,y);
	for ( int map=0;map<2;++map )
	{
		int S=map?4096:2048,U=map?4060:2012;
		float rendered=ShadowMapScene_RenderedOrthoHalfExtent(64,S,U);
		VMatrix view,projection,clip;
		ShadowMapScene_BuildViewMatrix(vec3_origin,travel,y,view);
		ShadowMapScene_BuildOrtho(rendered,rendered,0.1f,100,projection); MatrixMultiply(projection,view,clip);
		Vector center=ProjectionUvDepth(clip,travel*10);
		Assert(fabsf(center.x-0.5f)<0.00001f && fabsf(center.y-0.5f)<0.00001f);
		Assert(fabsf(ProjectionUvDepth(clip,travel*0.1f).z)<0.00001f && fabsf(ProjectionUvDepth(clip,travel*100).z-1)<0.00001f);
		for ( int axis=0;axis<2;++axis ) for ( int sign=-1;sign<=1;sign+=2 )
		{
			Vector basis=axis?y:x;
			Vector corePoint=ProjectionUvDepth(clip,travel*10+basis*(sign*64));
			Vector guardPoint=ProjectionUvDepth(clip,travel*10+basis*(sign*rendered));
			float expected=(axis?-sign:sign)<0?18.0f/S:1-18.0f/S;
			Assert(fabsf((axis?corePoint.y:corePoint.x)-expected)<0.00001f);
			expected=(axis?-sign:sign)<0?0:1;
			Assert(fabsf((axis?guardPoint.y:guardPoint.x)-expected)<0.00001f);
		}
	}
	float splits[5],blend[3];
	Assert(ShadowMapScene_CascadeSplits(1,4096,0.6f,splits,blend));
	for ( int i=1;i<4;++i ) Assert(fabsf(blend[i-1]-0.05f*MIN(splits[i]-splits[i-1],splits[i+1]-splits[i]))<0.00001f);
	Assert(!ShadowMapScene_CascadeSplits(1,1,0.6f,splits,blend));
	Msg("Shadowmaps: numerical projection assertions completed\n");
}
#endif


void WriteDynamicLight( LocalLight_t &local, const DeferredLight_t &src )
{
	Vector forward;
	AngleVectors( src.angles, &forward );
	memset( &local.world, 0, sizeof(local.world) );
	local.world.origin=src.origin;
	local.world.intensity=src.color*src.intensity;
	local.world.normal=forward;
	local.world.cluster=-1;
	local.world.type=src.spot ? emit_spotlight : emit_point;
	local.world.style=0;
	local.world.stopdot=cosf( DEG2RAD( ShadowMap_SpotInnerConeDegrees( src.innerCone, src.outerCone ) ) );
	local.world.stopdot2=cosf( DEG2RAD( src.outerCone ) );
	local.world.exponent=1;
	local.world.radius=src.radius;
	local.world.quadratic_attn=1;
	local.world.owner=src.id;
	memset( &local.selected, 0, sizeof(local.selected) );
	local.selected.lightId=0xffffffffu;
	local.selected.type=src.spot ? DX12_SHADOW_LIGHT_SPOT : DX12_SHADOW_LIGHT_POINT;
	local.selected.origin[0]=src.origin.x; local.selected.origin[1]=src.origin.y; local.selected.origin[2]=src.origin.z;
	local.selected.direction[0]=forward.x; local.selected.direction[1]=forward.y; local.selected.direction[2]=forward.z;
	local.selected.radiance[0]=local.world.intensity.x; local.selected.radiance[1]=local.world.intensity.y; local.selected.radiance[2]=local.world.intensity.z;
	local.selected.quadraticAttn=1; local.selected.exponent=1;
	local.selected.innerConeCos=local.world.stopdot; local.selected.outerConeCos=local.world.stopdot2;
	local.selected.attenuationRadius=src.radius;
	local.selected.startFade=src.radius*0.8f; local.selected.endFade=src.radius;
	local.dynamic=true; local.castShadow=src.shadow; local.volumetric=src.volumetric; local.bakedLightIndex=0xffffffffu; local.realtimeWeight=1;
	ShadowMapScene_LocalInfluence( local.world, g_State.worldMins, g_State.worldMaxs, local.influence );
	local.faceCount=local.influence.cube ? 6 : 1;
	g_CameraPvs.BuildLightClusters( local.world.origin, -1, local.influence.mins, local.influence.maxs, local.world.radius>0, local.pvsClusters );
}
bool DynamicGeometryChanged( const LocalLight_t &local, const DeferredLight_t &src )
{
	Vector forward; AngleVectors( src.angles, &forward );
	const emittype_t type=src.spot ? emit_spotlight : emit_point;
	const float stop=cosf( DEG2RAD( ShadowMap_SpotInnerConeDegrees( src.innerCone, src.outerCone ) ) ), stop2=cosf( DEG2RAD( src.outerCone ) );
	return !local.dynamic || local.world.type!=type || local.world.origin!=src.origin || local.world.normal!=forward ||
		local.world.radius!=src.radius || local.world.stopdot!=stop || local.world.stopdot2!=stop2;
}
int DynamicFaceCount( const DeferredLight_t &src )
{
	dworldlight_t world;
	memset( &world, 0, sizeof(world) );
	Vector forward; AngleVectors( src.angles, &forward );
	world.origin=src.origin; world.normal=forward; world.type=src.spot ? emit_spotlight : emit_point;
	world.stopdot2=cosf( DEG2RAD( src.outerCone ) ); world.radius=src.radius;
	ShadowMapInfluenceVolume_t influence;
	ShadowMapScene_LocalInfluence( world, g_State.worldMins, g_State.worldMaxs, influence );
	return influence.cube ? 6 : 1;
}
void SetDynamicLightsInternal( const DeferredLight_t *lights, int count )
{
	CUtlVector<unsigned char> keep;
	keep.SetCount( g_Dynamic.Count() );
	if ( keep.Count() ) memset( keep.Base(), 0, keep.Count() );
	CUtlVector<int> added;
	for ( int i=0; i<count; ++i )
	{
		int existing=-1;
		for ( int d=0; d<g_Dynamic.Count(); ++d )
		{
			if ( keep[d] ) continue;
			if ( g_Dynamic[d].dynamic && g_Dynamic[d].world.owner==lights[i].id ) { existing=d; break; }
		}
		if ( existing<0 ) { added.AddToTail( i ); continue; }
		keep[existing]=1;
		LocalLight_t &local=g_Dynamic[existing];
		const int faces=DynamicFaceCount( lights[i] );
		const bool geometry=DynamicGeometryChanged( local, lights[i] );
		if ( local.faceCount!=faces ) ReleaseOwnerSlots( existing|kDynamicOwnerBit );
		WriteDynamicLight( local, lights[i] );
		if ( geometry )
		{
			local.projectionNear=local.projectionFar=0;
			for ( int f=0; f<6; ++f ) local.cache[f].valid=false;
		}
	}
	// LocalLight_t is not copyable: remove dropped lights in place (CUtlVector shifts by memmove) and append new ones.
	CUtlVector<int> remap;
	remap.SetCount( g_Dynamic.Count() );
	for ( int d=0, kept=0; d<g_Dynamic.Count(); ++d )
	{
		if ( !keep[d] ) ReleaseOwnerSlots( d|kDynamicOwnerBit );
		remap[d]=keep[d] ? kept++ : -1;
	}
	for ( int p=0; p<g_Pages.Count(); ++p )
	{
		for ( int s=0; s<PageSlotCount(); ++s )
		{
			const int owner=g_Pages[p].owners[s];
			if ( owner<0 || (owner & kDynamicOwnerBit)==0 ) continue;
			const int neu=remap[owner & ~kDynamicOwnerBit];
			g_Pages[p].owners[s]=neu<0 ? -1 : (neu|kDynamicOwnerBit);
		}
	}
	for ( int d=g_Dynamic.Count()-1; d>=0; --d )
		if ( !keep[d] ) g_Dynamic.Remove( d );
	for ( int i=0; i<added.Count(); ++i )
		WriteDynamicLight( g_Dynamic[g_Dynamic.AddToTail()], lights[added[i]] );
}
struct EditorShadowRank_t { int index; float distance; };
int EditorShadowRankCompare( const EditorShadowRank_t *a, const EditorShadowRank_t *b )
{
	if ( a->distance<b->distance ) return -1;
	if ( a->distance>b->distance ) return 1;
	return a->index<b->index ? -1 : a->index>b->index ? 1 : 0;
}
void UpdateDynamicShadowBudget( const Vector &eye )
{
	const float setting=HybridNonnegativeSetting( r_editor_lights_max_shadowed.GetString(), 8 );
	const int cap=!g_FrameShadowsEnabled ? 0 : setting>=INT_MAX ? INT_MAX : (int)setting;
	CUtlVector<EditorShadowRank_t> ranks;
	for ( int i=0; i<g_Dynamic.Count(); ++i )
	{
		LocalLight_t &light=g_Dynamic[i];
		light.resident=false; light.desired=false; light.shadowRelevant=false; light.realtimeWeight=1;
		if ( !light.castShadow || cap<=0 ) continue;
		EditorShadowRank_t rank; rank.index=i; rank.distance=(light.world.origin-eye).LengthSqr();
		ranks.AddToTail( rank );
	}
	ranks.Sort( EditorShadowRankCompare );
	const int chosen=MIN( cap, ranks.Count() );
	for ( int i=0; i<chosen; ++i )
	{
		LocalLight_t &light=g_Dynamic[ranks[i].index];
		light.resident=true; light.desired=true; light.shadowRelevant=true;
	}
	for ( int i=0; i<g_Dynamic.Count(); ++i )
		if ( !g_Dynamic[i].resident && LocalHasSlots( g_Dynamic[i] ) ) ReleaseOwnerSlots( i|kDynamicOwnerBit );
	for ( int p=0; p<g_Pages.Count(); ++p )
	{
		bool empty=true;
		for ( int s=0; s<PageSlotCount(); ++s ) if ( g_Pages[p].owners[s]>=0 ) { empty=false; break; }
		if ( empty && g_Pages[p].work && PageTargetsIdle(p) ) EvictPage(p);
	}
}
void AppendDynamicLights( CShadowViewData &data, const ShadowCasterVolume_t &receiverVolume, const CViewSetup &setup, ShadowMapReceiverViewKind_t kind )
{
	for ( int i=0; i<g_Dynamic.Count(); ++i )
	{
		LocalLight_t &light=g_Dynamic[i];
		light.relevant=light.world.radius<=0 || (BoxInVolume(receiverVolume,light.influence.mins,light.influence.maxs) && ShadowMapScene_VolumeIntersectsBox(light.influence,receiverVolume.m_vecMins,receiverVolume.m_vecMaxs));
		if ( light.relevant && light.world.radius>0 && kind!=SHADOWMAP_VIEW_VIEWMODEL && !setup.m_bOrtho && engine->IsOccluded(light.influence.mins,light.influence.maxs) )
			light.relevant=false;
		if ( !light.relevant ) continue;
		data.relevant.AddToTail( i|kDynamicOwnerBit );
		const bool shadowed=light.resident && data.shadowsEnabled;
		data.realtimeLocals.AddToTail( shadowed );
		++data.stats.positiveWeightLocals;
		if ( shadowed ) ++data.stats.realtimeLights;
	}
}

}

void ShadowMapsDX12_Init()
{
	ResolveLightingInterface(); ResetMapState();
}
void ShadowMapsDX12_Shutdown()
{
	if ( g_DeviceCallbacksRegistered )
	{
		materials->RemoveRestoreFunc(ShadowMapRestoreFunc);
		materials->RemoveReleaseFunc(ShadowMapReleaseFunc);
		g_DeviceCallbacksRegistered=false;
	}
	ShadowMapsDX12_LevelShutdown();
	for ( int i=0;i<g_ViewPool.Count();++i ) g_ViewPool[i]->Release();
	g_ViewPool.Purge(); g_ViewStack.Purge(); g_SpotlightBeams.Purge(); g_SpotlightPairs.Purge();
	g_Lighting=NULL; g_Highres=NULL;
}
struct MapLightSource_t { int sourceEntity, record; };
int MapLightSourceCompare( const MapLightSource_t *a, const MapLightSource_t *b ) { return a->sourceEntity-b->sourceEntity; }
// §8: cache classname and the presence/value of `_volumetric` for every admitted record whose sourceEntity is known.
// Walks the pristine BSP entity string once, counting blocks exactly like the baker's entity array (worldspawn is 0).
// Missing/malformed entity data or sourceEntity -1 leaves MAPLIGHT_UNKNOWN / absent: no authored opt-in, no pairing.
void ParseMapLightEntities()
{
	g_LightEntities.SetCount((int)g_State.lightCount);
	CUtlVector<MapLightSource_t> sources;
	for ( uint32 i=0;i<g_State.lightCount;++i )
	{
		g_LightEntities[i].classname=MAPLIGHT_UNKNOWN; g_LightEntities[i].volumetric=-1;
		if ( g_State.lights[i].sourceEntity<0 ) continue;
		MapLightSource_t &source=sources[sources.AddToTail()]; source.sourceEntity=g_State.lights[i].sourceEntity; source.record=(int)i;
	}
	if ( !sources.Count() ) return;
	sources.Sort(MapLightSourceCompare);
	char token[MAPKEY_MAXLENGTH], value[MAPKEY_MAXLENGTH];
	const char *data=engine->GetMapEntitiesString();
	int next=0;
	for ( int entity=0; data && next<sources.Count(); ++entity )
	{
		data=MapEntity_ParseToken(data,token);
		if ( !data || token[0]!='{' ) break;
		for ( ; next<sources.Count() && sources[next].sourceEntity==entity; ++next )
		{
			MapLightEntity_t &info=g_LightEntities[sources[next].record];
			if ( !MapEntity_ExtractValue(data,"classname",value) ) continue;
			if ( !V_stricmp(value,"light") ) info.classname=MAPLIGHT_LIGHT;
			else if ( !V_stricmp(value,"light_spot") ) info.classname=MAPLIGHT_SPOT;
			else if ( !V_stricmp(value,"light_environment") ) info.classname=MAPLIGHT_ENVIRONMENT;
			else continue;
			if ( MapEntity_ExtractValue(data,"_volumetric",value) ) info.volumetric=atoi(value)!=0 ? 1 : 0;
		}
		data=MapEntity_SkipToNextEntity(data,token);
	}
}
static bool AdmitMap( const char *mapName, char *error, int bytes )
{
	if ( g_ClientLevelShutdown ) return Fail("Highres lightmaps: admission attempted during client level shutdown",error,bytes);
	if ( g_MapGeneration || g_State.featureMap ) ShadowMapsDX12_LevelShutdown();
	ResetMapState(); g_Error[0]='\0'; g_Admitted=false;
	if ( !g_ResourceResetInProgress ) g_OrdinaryAutoexecFrames=0;
	if ( error && bytes>0 ) error[0]='\0';
	V_strncpy(g_MapName,mapName && *mapName ? mapName : engine->GetLevelName(),sizeof(g_MapName));
	if ( !ReadMapMetadata(g_MapName,error,bytes) ) return false;
	if ( !g_State.featureMap )
	{
		if ( g_Lighting ) g_Lighting->SetReceiverFeatureGeneration(0);
		return true;
	}
	if ( !g_Lighting || !g_Highres ) ResolveLightingInterface();
	if ( !g_Lighting || !g_Highres ) return Fail(SHADOWMAP_ERR_REQUIRES_DX12,error,bytes);
	DX12HighresMapStatus native={}; char nativeError[256]={0};
	g_Highres->GetStatus(native,nativeError,sizeof(nativeError));
	if ( native.state==DX12_HIGHRES_REJECTED ) return Fail(nativeError,error,bytes);
	if ( !native.nativeMapGeneration || !hlight::ValidPair(native.faceLump,native.lightingLump) )
	{
		// RequireMap can provide the exact compatibility/reload diagnosis, but
		// never invent a native pair or attach the replacement after map load.
		g_Highres->RequireMap(g_MapName,native,nativeError,sizeof(nativeError));
		return Fail(nativeError[0]?nativeError:"Highres lightmaps: native startup mode unavailable; clean map reload required",error,bytes);
	}
	g_State.selectedMode=native.lightingLump==LUMP_LIGHTING_HDR ? SHADOWMAP_MODE_HDR : SHADOWMAP_MODE_LDR;
	const hlight::ManifestModeView &mode=g_State.manifest.mode[g_State.selectedMode];
	const bool activeMode=mode.runtime;
	const uint64 nativeGeneration=native.nativeMapGeneration;
	const uint32 faceLump=native.faceLump, lightingLump=native.lightingLump;
	if ( activeMode && (mode.record->faceLump!=faceLump || mode.record->lightingLump!=lightingLump) )
		return Fail("Highres lightmaps: manifest/native face and lighting pair mismatch",error,bytes);
	if ( !g_Highres->RequireMap(g_MapName,native,nativeError,sizeof(nativeError)) )
		return Fail(nativeError,error,bytes);
	if ( native.nativeMapGeneration!=nativeGeneration || native.faceLump!=faceLump || native.lightingLump!=lightingLump )
		return Fail("Highres lightmaps: native admission generation or mode changed",error,bytes);
	if ( !activeMode )
	{
		// This independently captured native lighting mode has no replacement.
		if ( native.state!=DX12_HIGHRES_ORDINARY )
			return Fail("Highres lightmaps: client/native rendering mode mismatch",error,bytes);
		g_Lighting->SetReceiverFeatureGeneration(0);
		return true;
	}
	if ( (native.state!=DX12_HIGHRES_READY && native.state!=DX12_HIGHRES_PENDING) || !native.nativeMapGeneration )
		return Fail("Highres lightmaps: required native map generation unavailable",error,bytes);
	// PublishDomain registers the bridge callbacks before entering the original
	// native LevelInit, which in turn calls client admission. Append only now,
	// never at client Init (which precedes that first native registration).
	RegisterDeviceCallbacks();
	g_State.nativeMapGeneration=native.nativeMapGeneration;
	g_State.lights=mode.lights; g_State.lightCount=mode.lightCount; g_State.sunLightIndex=mode.sunLightIndex;
	static ConVarRef portalsOpenAll("r_portalsopenall",true);
	if ( !portalsOpenAll.IsValid() ) return Fail(SHADOWMAP_ERR_CASTER_TRAVERSAL,error,bytes);
	g_Selected.RemoveAll(); g_Locals.RemoveAll(); g_Sun=g_State.sunLightIndex;
	g_BakedLightToLocal.SetCount((int)g_State.lightCount);
	for ( uint32 i=0;i<g_State.lightCount;++i ) g_BakedLightToLocal[i]=-1;
	for ( uint32 i=0;i<g_State.lightCount;++i )
	{
		const ShadowMapLightDisk &record=g_State.lights[i];
		DX12LightingSelectedLight selected;
		if ( !ShadowMapScene_SelectedLightFromWorldLight(record,i,selected) ) return Fail(SHADOWMAP_ERR_INVALID_METADATA,error,bytes);
		g_Selected.AddToTail(selected);
		if ( selected.type!=DX12_SHADOW_LIGHT_SUN )
		{
			LocalLight_t &local=g_Locals[g_Locals.AddToTail()];
			local.world=record.light;
			if ( local.world.radius<1.0f )
				local.world.radius=ShadowMapScene_EffectiveRadius(record.light,g_State.selectedMode==SHADOWMAP_MODE_HDR);
			local.selected=selected; local.selected.attenuationRadius=local.world.radius; local.bakedLightIndex=i;
			g_BakedLightToLocal[i]=g_Locals.Count()-1;
			ShadowMapScene_LocalInfluence(local.world,g_State.worldMins,g_State.worldMaxs,local.influence);
			BuildStaticSelectionAim(local);
			local.faceCount=local.influence.cube?6:1;
			g_CameraPvs.BuildLightClusters(local.world.origin,local.world.cluster,local.influence.mins,local.influence.maxs,
				local.world.radius>0,local.pvsClusters);
		}
	}
	ParseMapLightEntities();
	if ( g_SpotlightBeamBytes.Count() &&
		!hspot::Validate(g_SpotlightBeamBytes.Base(),(uint32)g_SpotlightBeamBytes.Count(),g_State.lightCount,g_BakedBeams,g_BakedBeamCount) )
		return Fail(SHADOWMAP_ERR_INVALID_METADATA ": invalid .hspot member; rebake with -restir_shadowmaps",error,bytes);
	g_LightRanks.EnsureCapacity(g_Locals.Count()); g_FreeSlotSeconds.EnsureCapacity(g_Locals.Count());
	if ( !++g_MapCounter ) ++g_MapCounter;
	g_MapGeneration=g_MapCounter; g_State.mapGeneration=g_MapGeneration;
	// PrepareMap copies the selected-light span synchronously. Route 1 uses only
	// explicit native metadata; the zero-initialized inverse spans stay empty.
	DX12LightingMapDesc map={};
	map.mapGeneration=g_MapGeneration; map.mode=g_State.selectedMode; map.shaderAbi=DX12_LIGHTING_SHADER_ABI;
	map.highresRoute=1; map.nativeMapGeneration=g_State.nativeMapGeneration;
	map.selectedLightCount=g_Selected.Count(); map.selectedLights=g_Selected.Base(); map.sunLightIndex=g_State.sunLightIndex;
	CopyVector3(g_State.worldMins,map.worldMins); CopyVector3(g_State.worldMaxs,map.worldMaxs);
	// Moving models don't have a face/prop visibility record. Flatten the
	// already validated world tree once; PrepareMap copies this span.
	CUtlVector<DX12ModelLightNode> modelNodes;
	modelNodes.SetCount( g_CameraPvs.nodes.Count() );
	for ( int i = 0; i < modelNodes.Count(); ++i )
	{
		const dnode_t &node = g_CameraPvs.nodes[i];
		const dplane_t &plane = g_CameraPvs.planes[node.planenum];
		DX12ModelLightNode &out = modelNodes[i];
		CopyVector3( plane.normal, out.plane );
		out.plane[3] = plane.dist;
		for ( int side = 0; side < 2; ++side )
		{
			const int child = node.children[side];
			out.children[side] = child >= 0 ? child : g_SunSky.leaves[-1-child].solid ? -2 : -1;
		}
	}
	map.modelLightNodeCount = modelNodes.Count();
	map.modelLightNodes = modelNodes.Base();
	char reason[256]={0};
	if ( !g_Lighting->ValidateMap(map,reason,sizeof(reason)) ) return Fail(reason,error,bytes);
	g_Lighting->SetReceiverFeatureGeneration(g_MapGeneration);
	// Material snapshots already carry the receiver state: shaderapidx12 refreshed them at R_LevelInit entry, before
	// world meshes were built. A resource readmission only needs the new generation's snapshot contexts.
	if ( g_ResourceResetInProgress )
	{
		g_Lighting->CommitPbrOverride();
		RefreshAllPrecachedMaterials();
	}
	g_Lighting->PrepareMap(map);
	if ( g_Lighting->GetStatus(g_MapGeneration,0,reason,sizeof(reason))!=DX12_LIGHTING_STATUS_READY ) return Fail(reason[0]?reason:SHADOWMAP_ERR_RESIDENCY,error,bytes);
	// Sign-on DT_World can arrive after PreEntity. Check its capability before
	// the FIRST receiver draw, not prematurely while the map is still loading.
	g_State.runtimeActive=true; g_Admitted=true;
	return true;
}

// An enhanced map that cannot be admitted (invalid or mismatched .light, backend validation) keeps its own lighting;
// false only when the native bridge rejected the map or the client is shutting the level down.
bool ShadowMapsDX12_LevelInitPreEntity( const char *mapName, char *error, int bytes )
{
	if ( AdmitMap(mapName,error,bytes) ) return true;
	if ( g_ClientLevelShutdown || HighresRejected() ) return false;
	FallBackToNativeLighting();
	if ( error && bytes>0 ) error[0]='\0';
	return true;
}

const ShadowMapClientMapState &ShadowMapsDX12_MapState() { return g_State; }
void ShadowMapsDX12_BeginClientLevelShutdown()
{
	if ( g_ClientLevelShutdown ) return;
	g_ClientLevelShutdown=true; g_Admitted=false; g_TransmitReady=false;
	CloseReceiverScopes();
	// The backend disables native capture and synchronously drains material
	// jobs with all existing client references/depth resources still intact.
	if ( g_Highres ) g_Highres->BeginClientLevelShutdown();
	PollCompletedViews();
	ViewRender_ClearShadowMapScenes();
	for ( int i=0;i<g_ViewPool.Count();++i )
	{
		CShadowViewData *data=g_ViewPool[i];
		data->active=false;
		data->casters.RemoveAll(); data->casterRanges.RemoveAll(); data->casterIndices.RemoveAll(); data->suppressedBeams.RemoveAll();
		data->drawCandidateFirst=-1; data->drawCandidateCount=0;
	}
	// Release fixture-owned renderables while their leaf/entity owners exist.
	DestroySpawnedRenderables();
	// Entities are torn down after this bracket; no beam can rejoin until the next map's OnDataChanged.
	g_SpotlightBeams.RemoveAll(); g_SpotlightPairs.RemoveAll();
}
void ShadowMapsDX12_EndClientLevelShutdown()
{
	if ( !g_ClientLevelShutdown ) return;
	if ( g_Highres ) g_Highres->EndClientLevelShutdown();
	g_ClientLevelShutdown=false;
}
void ShadowMapsDX12_LevelShutdown()
{
	g_Admitted=false; CloseReceiverScopes();
	g_ShadowModelImmutability.Purge(); // model_t pointers do not survive the map.
	g_CasterSnapshot.frame=-1;
	g_CasterSnapshot.casters.RemoveAll(); g_CasterSnapshot.keys.RemoveAll(); g_CasterSnapshot.content.RemoveAll();
	if ( !g_ResourceResetInProgress ) DestroySpawnedRenderables();
	if ( !g_ResourceResetInProgress ) g_StaticPropReceivers.Purge();
	g_TransmitReady=false;
	if ( g_Lighting ) g_Lighting->SetReceiverFeatureGeneration(0);
	for ( int p=0;p<g_Pages.Count();++p ) { DestroyTarget(g_Pages[p].work); DestroyTarget(g_Pages[p].clean); DestroyTarget(g_Pages[p].rigid); }
	for ( int i=0;i<g_PageSpares.Count();++i ) DestroyTarget(g_PageSpares[i].target);
	DestroyTarget(g_SunSkyTarget);
	g_PageSpares.RemoveAll();
	g_Pages.RemoveAll(); g_Locals.RemoveAll(); g_Dynamic.RemoveAll(); g_Selected.RemoveAll(); g_Sun=-1; g_VolumeScope=false;
	g_SelectionFrame=0xffffffffu; g_FramePromotions=g_FrameDemotions=0; g_LightRanks.RemoveAll();
	g_HaveSelectionView=false;
	if ( g_LastMain ) { g_LastMain->Release(); g_LastMain=NULL; }
	memset(&g_LastStats,0,sizeof(g_LastStats));
	g_FrameRigidLayerRebuilds=0; memset(g_FrameViewStats,0,sizeof(g_FrameViewStats)); g_FrameRigidEvents.RemoveAll();
	ResetSunTargets();
	for ( int i=0;i<g_PendingViews.Count();++i ) g_PendingViews[i]->Release();
	g_PendingViews.RemoveAll(); g_ViewStack.RemoveAll();
	ViewRender_ClearShadowMapScenes();
	// CPU queues drain at the early CHLClient boundary; backend leases/fences
	// separately retire destroyed GPU storage (also safe for resource reset).
	// Prop prepass captures name this level's materials and meshes.
	if ( IShaderAPIDX12ScreenSpace *screen = ScreenSpaceDX12_DepthPrepass() ) screen->PrepassPropFlush();
	if ( g_Lighting && g_MapGeneration ) g_Lighting->UnloadMap(g_MapGeneration);
	// Caster reuse signatures and retained caster lists name this level's model pointers.
	if ( g_Lighting ) g_Lighting->ResetShadowCasterReplay();
	ResetRetainedCasters();
	g_MapGeneration=0; ShadowMapsDX12_InvalidateStatic(); g_Error[0]='\0'; ResetMapState();
	g_MapName[0]='\0'; g_DeviceResetPending=false; g_DeviceRestoreComplete=false;
}
void ShadowMapsDX12_OnDeviceReset()
{
	if ( !g_DeviceResetPending || !g_DeviceRestoreComplete ) return;
	if ( !ThreadInMainThread() ) Error("Shadowmaps: device readmission left the main thread\n");
	if ( g_ClientLevelShutdown || !g_State.runtimeActive || !g_MapName[0] || g_Error[0] ) return;
	if ( !g_Highres ) { Fail(SHADOWMAP_ERR_REQUIRES_DX12); return; }
	DX12HighresMapStatus native={}; char reason[256]={0};
	g_Highres->GetStatus(native,reason,sizeof(reason));
	// A resource-release callback retains the native domain/dynamic CPU data but
	// leaves its GPU atlas PENDING. Never read the BSP or admit targets then.
	if ( native.state==DX12_HIGHRES_PENDING ) return;
	const hlight::ManifestModeDisk &mode=*g_State.manifest.mode[g_State.selectedMode].record;
	if ( native.state!=DX12_HIGHRES_READY || native.nativeMapGeneration!=g_State.nativeMapGeneration ||
		native.faceLump!=mode.faceLump || native.lightingLump!=mode.lightingLump )
	{
		Fail(reason[0]?reason:"Highres lightmaps: device restore requires READY exact native generation/mode");
		return;
	}
	const bool transmit=g_TransmitReady;
	char mapName[MAX_PATH]; V_strncpy(mapName,g_MapName,sizeof(mapName));
	// FRAME_START precedes all view construction. Drain old draws before
	// changing their generation or reloading snapshots; retain the native domain.
	if ( !g_Highres->BeginClientResourceReadmission() )
	{
		Fail("Highres lightmaps: cannot quiesce resource readmission");
		return;
	}
	g_ResourceResetInProgress=true;
	ShadowMapsDX12_LevelShutdown();
	const bool admitted=ShadowMapsDX12_LevelInitPreEntity(mapName,reason,sizeof(reason));
	g_ResourceResetInProgress=false;
	g_TransmitReady=transmit;
	g_Highres->EndClientResourceReadmission();
	if ( !admitted ) engine->ClientCmd_Unrestricted("disconnect\n");
}
// Applies a pending mat_pbr_override request: committed and re-snapshotted at FRAME_START, before any view of the frame exists.
void ShadowMapsDX12_CommitPbrOverride()
{
	if ( !g_Lighting || g_DeviceResetPending || !g_Lighting->PbrOverridePending() ) return;
	if ( !g_Lighting->BeginMaterialTransaction() )
	{
		static bool warned=false;
		if ( !warned ) { warned=true; Warning("mat_pbr_override: native material transaction unavailable on this engine; the request stays pending\n"); }
		return;
	}
	if ( g_Lighting->CommitPbrOverride() ) RefreshAllPrecachedMaterials();
	g_Lighting->EndMaterialTransaction();
}
bool ShadowMapsDX12_ProjectedLightsAvailable() { return g_Lighting!=NULL; }
void ShadowMapsDX12_PublishProjectedLights( const DX12ProjectedLightPacket &packet ) { g_Lighting->BeginProjectedLights(packet); }
bool ShadowMapsDX12_Active() { return !g_DeviceResetPending && g_Admitted && !g_Error[0] && g_State.runtimeActive; }

void ShadowMapsDX12_RegisterStaticPropReceiver( uint32 ordinal, ICollideable *prop, const StaticPropLump_t &authored )
{
	IClientUnknown *unknown = prop ? prop->GetIClientUnknown() : NULL;
	IClientRenderable *renderable = unknown ? unknown->GetClientRenderable() : NULL;
	if ( !renderable || renderable->GetIClientUnknown() != unknown ) return;
	StaticPropReceiverPose record = {};
	record.ordinal = ordinal; record.authored = authored;
	CacheCasterSkyRegion( renderable, authored.m_Origin );
	g_StaticPropRegistrationComplete = false;
	const auto found = g_StaticPropReceivers.Find(renderable);
	if ( found == g_StaticPropReceivers.InvalidHandle() ) g_StaticPropReceivers.Insert(renderable,record);
	else g_StaticPropReceivers[found] = record;
}

void ShadowMapsDX12_PrepareStaticPropReceiver( IClientRenderable *renderable )
{
	if ( !ShadowMapsDX12_Active() || !g_Lighting || !renderable ) return;
	const model_t *model = renderable->GetModel();
	if ( !model ) return;
	const auto cacheIndex = g_StaticPropModels.Find(model);
	StaticPropModelVisibility *cached = cacheIndex != g_StaticPropModels.InvalidHandle() ? g_StaticPropModels[cacheIndex] : NULL;
	// The model cache is consulted once per model per frame, not once per prop and pass.
	if ( !cached || cached->validatedFrame != gpGlobals->framecount )
	{
		if ( modelinfo->GetModelType(model) != mod_studio ) return;
		MDLCACHE_CRITICAL_SECTION();
		const MDLHandle_t handle = modelinfo->GetCacheHandle(model);
		const studiohdr_t *hdr = handle != MDLHANDLE_INVALID ? mdlcache->GetStudioHdr(handle) : NULL;
		const studiohwdata_t *hw = handle != MDLHANDLE_INVALID ? mdlcache->GetHardwareData(handle) : NULL;
		if ( !hdr || !hw || !hw->m_pLODs || hw->m_NumLODs <= 0 ||
			hw->m_RootLOD < 0 || hw->m_RootLOD >= hw->m_NumLODs ) return;
		if ( !cached || cached->header != hdr || cached->hardware != hw || cached->checksum != uint32(hdr->checksum) ||
			cached->hardwareLODs != hw->m_pLODs || cached->rootLOD != hw->m_RootLOD ||
			cached->lodCount != hw->m_NumLODs || cached->studioMeshCount != hw->m_NumStudioMeshes )
		{
			if ( cached ) { delete cached; g_StaticPropModels.RemoveByHandle(cacheIndex); }
			cached = new StaticPropModelVisibility;
			cached->header = hdr; cached->hardware = hw; cached->checksum = hdr->checksum;
			cached->hardwareLODs = hw->m_pLODs; cached->rootLOD = hw->m_RootLOD;
			cached->lodCount = hw->m_NumLODs; cached->studioMeshCount = hw->m_NumStudioMeshes;
			if ( !++g_StaticPropModelGeneration ) ++g_StaticPropModelGeneration;
			cached->generation = g_StaticPropModelGeneration;
			cached->valid = BuildStaticPropModelVisibility(model,hdr,hw,*cached);
			if ( !cached->valid ) cached->meshes.Purge();
			g_StaticPropModels.Insert(model,cached);
			PublishModelMeshMetadata(model,hdr,hw);
		}
		cached->validatedFrame = gpGlobals->framecount;
	}
	const auto propIndex = g_StaticPropReceivers.Find(renderable);
	if ( propIndex == g_StaticPropReceivers.InvalidHandle() ) return;
	StaticPropReceiverPose &prop = g_StaticPropReceivers[propIndex];
	if ( prop.publishedGeneration == cached->generation ) return;
	DX12StaticPropReceiver receiver = {};
	receiver.staticPropOrdinal = prop.ordinal; receiver.modelChecksum = cached->checksum;
	receiver.poseIdentity = DX12StaticPropPoseIdentity(prop.authored.m_Origin.Base(),prop.authored.m_Angles.Base(),
		prop.authored.m_LightingOrigin.Base(),prop.authored.m_Flags);
	matrix3x4_t modelToWorld;
	AngleMatrix(prop.authored.m_Angles,prop.authored.m_Origin,modelToWorld);
	memcpy(receiver.modelToWorld,modelToWorld.Base(),sizeof(receiver.modelToWorld));
	// CStaticProp::Init: the authored lighting origin when the prop has one, else the model's illumination point
	// (R_ComputeLightingOrigin without an illumination attachment, from the public studio header).
	Vector lighting = prop.authored.m_LightingOrigin;
	if ( !( prop.authored.m_Flags & STATIC_PROP_USE_LIGHTING_ORIGIN ) )
		VectorTransform(cached->header->illumposition,modelToWorld,lighting);
	VectorCopy(lighting.Base(),receiver.lightingOrigin);
	receiver.meshCount = cached->meshes.Count(); receiver.meshes = cached->meshes.Base();
	receiver.modelName = modelinfo->GetModelName(model); receiver.skin = prop.authored.m_Skin;
	g_Lighting->RegisterStaticPropReceiver(uint64(reinterpret_cast<uintptr_t>(renderable)),receiver);
	prop.publishedGeneration = cached->generation;
}
// Authored props have stable model handles by post-entity init. If a model
// isn't ready yet, the main view retries the same registration pass.
void ShadowMapsDX12_PrepareStaticPropReceivers()
{
	if ( !ShadowMapsDX12_Active() ) return;
	static ConVarRef rootLOD("r_rootlod");
	if ( g_StaticPropRegistrationRootLOD != rootLOD.GetInt() )
	{
		ClearStaticPropModelVisibility();
		g_StaticPropRegistrationRootLOD = rootLOD.GetInt();
	}
	if ( g_StaticPropRegistrationComplete ) return;
	g_StaticPropRegistrationComplete = true;
	FOR_EACH_HASHTABLE( g_StaticPropReceivers, prop )
	{
		ShadowMapsDX12_PrepareStaticPropReceiver(g_StaticPropReceivers.Key(prop));
		if ( !g_StaticPropReceivers[prop].publishedGeneration ) g_StaticPropRegistrationComplete = false;
	}
}
static ConVar r_dx12_prop_prepass_replay( "r_dx12_prop_prepass_replay", "0", FCVAR_NONE,
	"Experimental: the renderer replays the depth prepass of static props instead of submitting them through the engine a second time. 2 also re-submits a rotating sample through the engine and counts differences (-dx12stats)." );
static ConVar r_dx12_prop_color_replay( "r_dx12_prop_color_replay", "0", FCVAR_NONE,
	"Experimental: the renderer replays the main view's colour draws of static props instead of submitting them through the engine every frame. 2 also re-submits a rotating sample through the engine and counts differences (-dx12stats)." );
// A renderer or material cvar may change a material's shader variant; captures of an older epoch are not replayed.
// Game cvars never reach the prop depth path. A cvar the game rewrites every frame (mat_hdr_tonemapscale from auto
// exposure) would restart every capture every frame: one that changes in eight consecutive frames is ignored from
// then on, and the periodic re-capture below covers whatever it might have changed.
static uint32 g_PropPrepassEpoch = 1;
static void PropPrepassCvarChanged( IConVar *var, const char *, float )
{
	const char *name = var->GetName();
	if ( V_strncmp( name, "r_", 2 ) && V_strncmp( name, "mat_", 4 ) ) return;
	struct Seen { IConVar *var; int frame, streak; bool noisy; };
	static Seen seen[16];
	static int next = 0;
	const int frame = gpGlobals->framecount;
	Seen *entry = NULL;
	for ( Seen &candidate : seen ) if ( candidate.var == var ) entry = &candidate;
	if ( !entry )
	{
		entry = &seen[next++ % ARRAYSIZE( seen )];
		*entry = { var, frame, 0, false };
	}
	else if ( frame != entry->frame )
	{
		entry->streak = frame == entry->frame + 1 ? entry->streak + 1 : 0;
		entry->frame = frame;
	}
	entry->noisy = entry->noisy || entry->streak >= 8;
	if ( entry->noisy ) return;
	g_PropPrepassEpoch = ( g_PropPrepassEpoch & 0x07ffffff ) + 1;
	if ( r_dx12_prop_prepass_replay.GetInt() == 2 || r_dx12_prop_color_replay.GetInt() == 2 )
	{
		static int reported = 0;
		if ( reported++ < 24 ) Msg( "Prop prepass: captures restart after %s changed\n", name );
	}
}
// The engine draws a prop's decals together with the prop, so a colour capture made before a decal landed lacks it.
// Client decal placement goes through IVEfx: this wrapper notes where, and the route starts a prop near a new decal
// over. Its next capture then holds the decal draw, which is not replayable, so the prop stays with the engine.
static Vector g_PropDecals[64];
static uint32 g_PropDecalSerial = 0;
class CPropDecalEfx : public IVEfx
{
public:
	IVEfx *m_pEngine;
	static void Note( const Vector &position ) { g_PropDecals[g_PropDecalSerial++ % ARRAYSIZE( g_PropDecals )] = position; }
	virtual int Draw_DecalIndexFromName( char *name ) { return m_pEngine->Draw_DecalIndexFromName( name ); }
	virtual void DecalShoot( int textureIndex, int entity, const model_t *model, const Vector &model_origin, const QAngle &model_angles,
		const Vector &position, const Vector *saxis, int flags )
	{
		Note( position );
		m_pEngine->DecalShoot( textureIndex, entity, model, model_origin, model_angles, position, saxis, flags );
	}
	virtual void DecalColorShoot( int textureIndex, int entity, const model_t *model, const Vector &model_origin, const QAngle &model_angles,
		const Vector &position, const Vector *saxis, int flags, const color32 &rgbaColor )
	{
		Note( position );
		m_pEngine->DecalColorShoot( textureIndex, entity, model, model_origin, model_angles, position, saxis, flags, rgbaColor );
	}
	virtual void PlayerDecalShoot( IMaterial *material, void *userdata, int entity, const model_t *model, const Vector &model_origin,
		const QAngle &model_angles, const Vector &position, const Vector *saxis, int flags, const color32 &rgbaColor )
	{
		Note( position );
		m_pEngine->PlayerDecalShoot( material, userdata, entity, model, model_origin, model_angles, position, saxis, flags, rgbaColor );
	}
	virtual dlight_t *CL_AllocDlight( int key ) { return m_pEngine->CL_AllocDlight( key ); }
	virtual dlight_t *CL_AllocElight( int key ) { return m_pEngine->CL_AllocElight( key ); }
	virtual int CL_GetActiveDLights( dlight_t *pList[MAX_DLIGHTS] ) { return m_pEngine->CL_GetActiveDLights( pList ); }
	virtual const char *Draw_DecalNameFromIndex( int nIndex ) { return m_pEngine->Draw_DecalNameFromIndex( nIndex ); }
	virtual dlight_t *GetElightByKey( int key ) { return m_pEngine->GetElightByKey( key ); }
};
static CPropDecalEfx g_PropDecalEfx;
IVEfx *ShadowMapsDX12_WrapEffects( IVEfx *engine )
{
	g_PropDecalEfx.m_pEngine = engine;
	return &g_PropDecalEfx;
}
// r_dx12_prop_lod_report: what the static props of one frame's colour pass cost in triangles, by model, and what
// level of detail each prop used. Recorded by the route below, so a prop replay cvar must be on.
struct PropLodReportRow_t
{
	const model_t *model;
	const studiohwdata_t *hardware;
	int props[8];
};
static CUtlVector<PropLodReportRow_t> g_PropLodReport;
static int g_PropLodReportFrame = -1;
static int PropLodTriangles( const studiohwdata_t *hw, int lod )
{
	int triangles = 0;
	const studiomeshdata_t *meshes = hw->m_pLODs[lod].m_pMeshData;
	for ( int mesh = 0; meshes && mesh < hw->m_NumStudioMeshes; ++mesh )
		for ( int group = 0; group < meshes[mesh].m_NumGroup; ++group )
		{
			const studiomeshgroup_t &strips = meshes[mesh].m_pMeshGroup[group];
			for ( int strip = 0; strip < strips.m_NumStrips; ++strip )
				triangles += ( strips.m_pStripData[strip].flags & OptimizedModel::STRIP_IS_TRISTRIP ) ? MAX( strips.m_pStripData[strip].numIndices - 2, 0 ) : strips.m_pStripData[strip].numIndices / 3;
		}
	return triangles;
}
static void PrintPropLodReport()
{
	struct Line_t { int row, drawn; };
	CUtlVector<Line_t> lines;
	int props = 0, drawn = 0, coarsest = 0, singleProps = 0, singleDrawn = 0;
	FOR_EACH_VEC( g_PropLodReport, i )
	{
		const PropLodReportRow_t &row = g_PropLodReport[i];
		const studiohwdata_t *hw = row.hardware;
		Line_t line = { i, 0 };
		for ( int lod = 0; lod < 8; ++lod )
		{
			if ( !row.props[lod] ) continue;
			line.drawn += row.props[lod] * PropLodTriangles( hw, lod );
			props += row.props[lod];
			coarsest += row.props[lod] * PropLodTriangles( hw, hw->m_NumLODs - 1 );
			if ( hw->m_NumLODs - hw->m_RootLOD <= 1 ) singleProps += row.props[lod];
		}
		if ( hw->m_NumLODs - hw->m_RootLOD <= 1 ) singleDrawn += line.drawn;
		drawn += line.drawn;
		lines.AddToTail( line );
	}
	lines.Sort( []( const Line_t *a, const Line_t *b ) { return b->drawn - a->drawn; } );
	Msg( "Static props in the colour pass: %d props of %d models, %d triangles; %d if every prop used its coarsest level. Models with a single level: %d props, %d triangles.\n",
		props, g_PropLodReport.Count(), drawn, coarsest, singleProps, singleDrawn );
	for ( int i = 0; i < MIN( lines.Count(), 25 ); ++i )
	{
		const PropLodReportRow_t &row = g_PropLodReport[lines[i].row];
		const studiohwdata_t *hw = row.hardware;
		char used[96] = "";
		for ( int lod = 0; lod < 8; ++lod )
			if ( row.props[lod] ) V_snprintf( used + V_strlen( used ), sizeof( used ) - V_strlen( used ), " L%d:%d", lod, row.props[lod] );
		Msg( "  %8d triangles |%s | levels %d (root %d), level 0 %d triangles, coarsest %d | %s\n", lines[i].drawn, used, hw->m_NumLODs, hw->m_RootLOD,
			PropLodTriangles( hw, hw->m_RootLOD ), PropLodTriangles( hw, hw->m_NumLODs - 1 ), modelinfo->GetModelName( row.model ) );
	}
	g_PropLodReport.RemoveAll();
}
CON_COMMAND( r_dx12_prop_lod_report, "Lists the static props of the next frame's colour pass by model: triangles drawn, the level of detail each prop used and how many levels the model has. Needs r_dx12_prop_color_replay 1." )
{
	g_PropLodReport.RemoveAll();
	g_PropLodReportFrame = gpGlobals->framecount + 1;
}
static PropPrepassRoute_t PropRouteDecide( IClientRenderable *renderable, IMatRenderContext *context, bool colour, uint32 &slot, uint32 &epoch, float &pixelsPerUnit )
{
	static const volatile uint32 *status = NULL;
	const int mode = ( colour ? r_dx12_prop_color_replay : r_dx12_prop_prepass_replay ).GetInt();
	IShaderAPIDX12ScreenSpace *screen = mode && ShadowMapsDX12_Active() ? ScreenSpaceDX12_DepthPrepass() : NULL;
	if ( !screen ) return PROP_PREPASS_ENGINE;
	// Mode 2 reports where the pass's props went, per frame over 512 frames: 0 replayed, 1 captured or re-submitted,
	// then the engine-path causes: 2 not a registered static prop, 3 model not validated this frame, 4 LOD,
	// 5 near a dynamic light, 6 the renderer cannot replay the prop's draws (its -dx12stats line says why).
	static uint32 routes[2][7];
	static int routesFrame[2];
	uint32 *counts = routes[colour ? 1 : 0];
	if ( mode == 2 && gpGlobals->framecount - routesFrame[colour ? 1 : 0] >= 512 )
	{
		const float n = float( gpGlobals->framecount - routesFrame[colour ? 1 : 0] );
		if ( routesFrame[colour ? 1 : 0] )
			Msg( "Prop replay routes/frame (%s): replayed %.1f captured %.1f | engine: unregistered %.1f model %.1f lod %.1f dlight %.1f renderer %.1f\n", colour ? "colour" : "depth",
				counts[0] / n, counts[1] / n, counts[2] / n, counts[3] / n, counts[4] / n, counts[5] / n, counts[6] / n );
		memset( counts, 0, sizeof( routes[0] ) );
		routesFrame[colour ? 1 : 0] = gpGlobals->framecount;
	}
	if ( !status )
	{
		status = screen->PrepassPropStatus();
		g_pCVar->InstallGlobalChangeCallback( PropPrepassCvarChanged );
	}
	const auto propIndex = g_StaticPropReceivers.Find(renderable);
	const auto modelIndex = g_StaticPropModels.Find(renderable->GetModel());
	if ( propIndex == g_StaticPropReceivers.InvalidHandle() || modelIndex == g_StaticPropModels.InvalidHandle() ) { ++counts[2]; return PROP_PREPASS_ENGINE; }
	StaticPropReceiverPose &prop = g_StaticPropReceivers[propIndex];
	const StaticPropModelVisibility *model = g_StaticPropModels[modelIndex];
	if ( model->validatedFrame != gpGlobals->framecount || prop.ordinal >= IShaderAPIDX12ScreenSpace::kPrepassPropSlots / 16 ) { ++counts[3]; return PROP_PREPASS_ENGINE; }
	// A replayed pass must match the one the engine still draws: the LOD the engine picks
	// (CModelRender::DrawStaticPropArrayFast) and the vertex shader variant it binds.
	const studiohwdata_t *hw = model->hardware;
	static ConVarRef r_lod( "r_lod" ), r_staticprop_lod( "r_staticprop_lod" );
	int lod = r_staticprop_lod.IsValid() && r_staticprop_lod.GetInt() >= 0 ? r_staticprop_lod.GetInt() : r_lod.IsValid() ? r_lod.GetInt() : -1;
	// The pixels one world unit covers at the prop: the engine's LOD metric, and the scale of a generated level's error.
	pixelsPerUnit = context->ComputePixelWidthOfSphere( prop.authored.m_Origin, 0.5f );
	if ( lod >= 0 ) lod = clamp( lod, hw->m_RootLOD, hw->m_NumLODs - 1 );
	else lod = MAX( hw->GetLODForMetric( hw->LODMetric( pixelsPerUnit ) ), hw->m_RootLOD );
	if ( lod < 0 || lod > 7 ) { ++counts[4]; return PROP_PREPASS_ENGINE; }
	if ( colour && gpGlobals->framecount == g_PropLodReportFrame )
	{
		int found = -1;
		FOR_EACH_VEC( g_PropLodReport, i ) if ( g_PropLodReport[i].hardware == hw ) { found = i; break; }
		if ( found < 0 )
		{
			PropLodReportRow_t row = { renderable->GetModel(), hw, {} };
			found = g_PropLodReport.AddToTail( row );
		}
		++g_PropLodReport[found].props[lod];
	}
	else if ( g_PropLodReport.Count() && gpGlobals->framecount > g_PropLodReportFrame )
		PrintPropLodReport();
	// A dynamic light gives the prop engine lights, which selects another vertex shader variant in the colour pass.
	static int dlightFrame = -1, dlightCount = 0;
	static dlight_t *dlights[MAX_DLIGHTS];
	if ( dlightFrame != gpGlobals->framecount )
	{
		dlightCount = effects->CL_GetActiveDLights( dlights );
		dlightFrame = gpGlobals->framecount;
	}
	for ( int i = 0; i < dlightCount; ++i )
	{
		const float reach = dlights[i]->radius + 512.0f;
		if ( prop.authored.m_Origin.DistToSqr( dlights[i]->origin ) < reach * reach ) { ++counts[5]; return PROP_PREPASS_ENGINE; }
	}
	if ( colour && prop.decalSeen != g_PropDecalSerial )
	{
		const uint32 pending = g_PropDecalSerial - prop.decalSeen;
		Vector mins, maxs;
		renderable->GetRenderBounds( mins, maxs );
		const float reach = MAX( mins.Length(), maxs.Length() ) + 64.0f;
		// More decals than the ring holds since this prop was last routed: assume one of them reached it.
		bool hit = pending > ARRAYSIZE( g_PropDecals );
		for ( uint32 i = 1; !hit && i <= pending; ++i )
			hit = prop.authored.m_Origin.DistToSqr( g_PropDecals[( g_PropDecalSerial - i ) % ARRAYSIZE( g_PropDecals )] ) < reach * reach;
		prop.decalSeen = g_PropDecalSerial;
		if ( hit ) ++prop.decals;
	}
	slot = ( ( prop.ordinal * 8 + lod ) << 1 ) | ( colour ? 1u : 0u );
	// A capture is not replayed once something that selected its shader variants changed: the fog mode (DOWATERFOG),
	// and which side of r_pbr_light_passes_distance the prop is on (two-pass or single-pass lighting; the shader
	// applies the same test to the model origin).
	static ConVarRef splitDistance( "r_pbr_light_passes_distance" );
	const float split = splitDistance.IsValid() ? splitDistance.GetFloat() : 0.0f;
	const uint32 nearSide = split > 0.0f && prop.authored.m_Origin.DistToSqr( CurrentViewOrigin() ) <= split * split ? 4u : 0u;
	epoch = ( ( g_PropPrepassEpoch + ( colour ? prop.decals : 0u ) ) << 3 ) | nearSide | ( uint32( context->GetFogMode() ) & 3u );
	const uint32 ready = epoch + 1, published = status[slot];
	if ( published == ( ready | 0x80000000u ) ) { ++counts[6]; return PROP_PREPASS_ENGINE; }
	if ( published != ready ) { ++counts[1]; return PROP_PREPASS_CAPTURE; }
	// Every prop goes back through the engine now and then (once per 64 frames with 2, per 256 otherwise): the fresh
	// capture replaces the stored one, so a change no epoch covers heals within seconds.
	const uint32 period = mode == 2 ? 63 : 255;
	const bool resubmit = ( ( prop.ordinal + gpGlobals->framecount ) & period ) == 0;
	++counts[resubmit ? 1 : 0];
	return resubmit ? PROP_PREPASS_VERIFY : PROP_PREPASS_REPLAY;
}
static ConVar r_dx12_prop_cull_pixels( "r_dx12_prop_cull_pixels", "0", FCVAR_ARCHIVE,
	"Static props whose bounding sphere is fewer pixels across than this are not drawn in the scene (0 = off). They still cast their shadows, and they pop in when they grow past the size.", true, 0, false, 0 );
bool ShadowMapsDX12_PropCulled( IClientRenderable *renderable, IMatRenderContext *context )
{
	const float limit = r_dx12_prop_cull_pixels.GetFloat();
	if ( limit <= 0.0f ) return false;
	// A sphere about the prop's origin that holds its render bounds: never smaller than the prop.
	Vector mins, maxs;
	renderable->GetRenderBounds( mins, maxs );
	const Vector reach( MAX( fabsf( mins.x ), fabsf( maxs.x ) ), MAX( fabsf( mins.y ), fabsf( maxs.y ) ), MAX( fabsf( mins.z ), fabsf( maxs.z ) ) );
	return context->ComputePixelWidthOfSphere( renderable->GetRenderOrigin(), reach.Length() ) < limit;
}
PropPrepassRoute_t ShadowMapsDX12_PropPrepassRoute( IClientRenderable *renderable, IMatRenderContext *context, bool colour, DX12PropReplaySlot &slot, uint32 &epoch )
{
	slot.pixelsPerUnit = 0.0f;
	const auto index = g_StaticPropReceivers.Find(renderable);
	if ( index == g_StaticPropReceivers.InvalidHandle() )
	{
		float unused;
		return PropRouteDecide( renderable, context, colour, slot.slot, epoch, unused );
	}
	StaticPropReceiverPose &prop = g_StaticPropReceivers[index];
	if ( prop.routeFrame != gpGlobals->framecount )
	{
		prop.routeFrame = gpGlobals->framecount;
		prop.pixelsPerUnit = 0.0f;
		for ( int pass = 0; pass < 2; ++pass )
			prop.routes[pass] = uint8( PropRouteDecide( renderable, context, pass != 0, prop.routeSlots[pass], prop.routeEpochs[pass], prop.pixelsPerUnit ) );
		if ( prop.routes[0] != PROP_PREPASS_REPLAY || prop.routes[1] != PROP_PREPASS_REPLAY )
			prop.pixelsPerUnit = 0.0f;
	}
	const int pass = colour ? 1 : 0;
	slot.slot = prop.routeSlots[pass];
	slot.pixelsPerUnit = prop.pixelsPerUnit;
	epoch = prop.routeEpochs[pass];
	return PropPrepassRoute_t( prop.routes[pass] );
}
bool ShadowMapsDX12_ShadowsEnabled() { return !g_ClientLevelShutdown && ShadowMapsDX12_Active() && r_shadowmap_enable.GetBool(); }
static bool s_bInFeatureDepthView = false;
bool ShadowMapsDX12_InFeatureDepthView() { return s_bInFeatureDepthView; }
bool ShadowMapsDX12_InViewModelDepthView() { return s_bInViewModelDepthView; }
void ShadowMapsDX12_SetInFeatureDepthView( bool inView ) { s_bInFeatureDepthView = inView; }

//-----------------------------------------------------------------------------
// Retained shadow casters. The strip list mirrors what studiorender draws for a model under the depth-write override
// (r_studiodraw.cpp R_StudioRenderFinal -> R_StudioDrawPoints -> R_StudioDrawMesh -> R_StudioDrawGroupHWSkin): per
// body part the submodel the body selects, per mesh its skin's material (none: skipped; translucent: skipped;
// eyeballs: not drawn here), per hardware-skinned mesh group every strip, with the hardware bone slots each strip's
// state changes leave loaded (they carry over across the whole model, as LoadBoneMatrix does). Flexed groups draw
// their unflexed base mesh. A model with a software-skinned group, a triangle strip or a slot outside the palette
// stays on the engine path.
//-----------------------------------------------------------------------------
static ConVar r_shadowmap_retained_casters( "r_shadowmap_retained_casters", "1", FCVAR_NONE, "Draw moving studio model shadow casters from a strip list built once per model, LOD, body and skin instead of through studiorender and the material system (flexes and eyeballs are not drawn)" );
static bool s_bRetainedCasterScope = false;
void ShadowMapsDX12_SetRetainedCasterScope( bool open ) { s_bRetainedCasterScope = open; }

struct RetainedCasterKey_t
{
	const studiohwdata_t *hw;
	int lod, skin, body;
};
struct RetainedCasterEntry_t
{
	RetainedCasterKey_t key;
	uint32 id = 0;
	uint32 generation = 0;			// backend generation the list was registered under; 0: not built
	uint32 variants = 0;			// depth-write variants (bit alphaTest*2 + noCull) the strips use
	bool usable = false;			// false: the engine draws the model
	bool empty = false;				// no strip: the engine would draw nothing either
	CUtlVector<int16> bones;		// model bones the strips use, in DrawRetainedCaster matrix order
};
static CUtlHashtable<uint64, RetainedCasterEntry_t *> s_RetainedCasters;
static uint32 s_RetainedCasterNextId = 0;
static CUtlVector<matrix3x4_t> s_RetainedCasterPose;
struct RetainedStaticModel_t
{
	const studiohdr_t *hdr = NULL;
	const studiohwdata_t *hw = NULL;
	uint32 generation = 0;			// RetainedCasterGeneration the pointers were read under
};
static CUtlHashtable<const model_t *, RetainedStaticModel_t> s_RetainedStaticModels;

static void ResetRetainedCasters()
{
	FOR_EACH_HASHTABLE( s_RetainedCasters, i ) delete s_RetainedCasters[i];
	s_RetainedCasters.Purge();
	s_RetainedStaticModels.Purge();
}

// Builds and registers the list. False when it cannot be decided now (a material translucent only through its alpha
// modulation): the engine draws this time and the next draw retries.
static bool BuildRetainedCaster( RetainedCasterEntry_t &entry, const studiohdr_t *hdr, uint32 generation )
{
	entry.usable = entry.empty = false;
	entry.variants = 0;
	entry.bones.RemoveAll();
	entry.generation = generation;
	const studioloddata_t &lod = entry.key.hw->m_pLODs[entry.key.lod];
	if ( !lod.m_pMeshData || !lod.ppMaterials || !lod.pMaterialFlags || hdr->numbones <= 0 )
		return true;
	const short *skinref = hdr->pSkinref( 0 ) + entry.key.skin * hdr->numskinref;
	const bool rigidModel = hdr->numbones == 1;
	int16 *compact = (int16 *)stackalloc( hdr->numbones * sizeof( int16 ) );
	for ( int i = 0; i < hdr->numbones; ++i ) compact[i] = -1;
	const auto compactBone = [&]( int bone ) -> int16
	{
		if ( compact[bone] < 0 ) compact[bone] = int16( entry.bones.AddToTail( int16( bone ) ) );
		return compact[bone];
	};
	int slots[DX12_RETAINED_CASTER_PALETTE_BONES];
	for ( int i = 0; i < DX12_RETAINED_CASTER_PALETTE_BONES; ++i ) slots[i] = -1;
	int slotCount = 0;
	CUtlVector<DX12RetainedCasterDraw> draws;
	CUtlVector<int16> map;
	static unsigned baseTextureToken = 0, alphaRefToken = 0, treeSwayToken = 0;
	for ( int part = 0; part < hdr->numbodyparts; ++part )
	{
		const mstudiobodyparts_t *bodyPart = hdr->pBodypart( part );
		if ( bodyPart->nummodels <= 0 || bodyPart->base <= 0 )
			continue;
		const mstudiomodel_t *subModel = bodyPart->pModel( ( entry.key.body / bodyPart->base ) % bodyPart->nummodels );
		for ( int m = 0; m < subModel->nummeshes; ++m )
		{
			const mstudiomesh_t *mesh = subModel->pMesh( m );
			if ( mesh->meshid < 0 || mesh->meshid >= entry.key.hw->m_NumStudioMeshes )
				return true;
			const studiomeshdata_t &meshData = lod.m_pMeshData[mesh->meshid];
			IMaterial *material = lod.ppMaterials[skinref[mesh->material]];
			if ( !meshData.m_NumGroup || !material || mesh->materialtype == 1 )
				continue;
			// A translucent cutout (chain-link fence, razor wire, vines) still casts: in a shadow pass studiorender's
			// depth admission treats an alpha-tested material as opaque (StudioDepthIsTranslucentHook).
			const bool alphaTested = material->IsAlphaTested();
			if ( !alphaTested && material->IsTranslucent() )
			{
				// studiorender resets the modulation to 1 before it asks.
				if ( material->GetAlphaModulation() < 1.0f )
				{
					entry.generation = 0;
					return false;
				}
				continue;
			}
			IMaterialVar *baseTexture = material->FindVarFast( "$basetexture", &baseTextureToken );
			const bool alphaTest = alphaTested && baseTexture && baseTexture->IsTexture();
			const bool noCull = material->IsTwoSided();
			// studiorender's tree-sway depth-write variant bends vertices in its vertex shader: the engine draws it.
			IMaterialVar *treeSway = material->FindVarFast( "$treesway", &treeSwayToken );
			if ( treeSway && treeSway->GetIntValue() )
				return true;
			uint32 flags = ( alphaTest ? DX12_RETAINED_CASTER_ALPHATEST : 0 ) | ( noCull ? DX12_RETAINED_CASTER_NOCULL : 0 );
			float alphaRef = 0.0f;
			const char *texture = NULL;
			if ( alphaTest )
			{
				ITexture *value = baseTexture->GetTextureValue();
				texture = value ? value->GetName() : NULL;
				if ( !texture || !texture[0] )
					return true;
				// depthwrite.cpp: a missing or non-positive reference clips at 0.7.
				IMaterialVar *reference = material->FindVarFast( "$AlphaTestReference", &alphaRefToken );
				alphaRef = reference && reference->GetFloatValue() > 0.0f ? reference->GetFloatValue() : 0.7f;
			}
			entry.variants |= 1u << ( ( alphaTest ? 2 : 0 ) + ( noCull ? 1 : 0 ) );
			for ( int g = 0; g < meshData.m_NumGroup; ++g )
			{
				const studiomeshgroup_t &group = meshData.m_pMeshGroup[g];
				const bool flexed = ( group.m_Flags & MESHGROUP_IS_FLEXED ) != 0, deltaFlexed = ( group.m_Flags & MESHGROUP_IS_DELTA_FLEXED ) != 0;
				if ( !( group.m_Flags & MESHGROUP_IS_HWSKINNED ) || ( flexed && !deltaFlexed ) || !group.m_pMesh )
					return true;
				for ( int s = 0; s < group.m_NumStrips; ++s )
				{
					const OptimizedModel::StripHeader_t &strip = group.m_pStripData[s];
					if ( strip.flags & OptimizedModel::STRIP_IS_TRISTRIP )
						return true;
					bool skinned = false;
					if ( !rigidModel )
					{
						for ( int c = 0; c < strip.numBoneStateChanges; ++c )
						{
							const OptimizedModel::BoneStateChangeHeader_t *change = strip.pBoneStateChange( c );
							if ( change->newBoneID < 0 )
								break;
							if ( change->hardwareID < 0 || change->hardwareID >= DX12_RETAINED_CASTER_PALETTE_BONES || change->newBoneID >= hdr->numbones )
								return true;
							slots[change->hardwareID] = change->newBoneID;
							slotCount = MAX( slotCount, change->hardwareID + 1 );
						}
						skinned = strip.numBones > 0;
					}
					if ( strip.numIndices <= 0 )
						continue;
					DX12RetainedCasterDraw &draw = draws[draws.AddToTail()];
					draw.meshToken = uint64( reinterpret_cast<uintptr_t>( group.m_pMesh ) );
					draw.firstIndex = strip.indexOffset;
					draw.indexCount = strip.numIndices;
					draw.boneFirst = uint32( map.Count() );
					draw.flags = flags | ( skinned ? DX12_RETAINED_CASTER_SKINNED : 0 );
					draw.alphaRef = alphaRef;
					draw.texture = texture;
					if ( skinned )
					{
						draw.boneCount = uint32( MAX( slotCount, 1 ) );
						for ( int slot = 0; slot < int( draw.boneCount ); ++slot )
							map.AddToTail( slots[slot] >= 0 ? compactBone( slots[slot] ) : int16( -1 ) );
					}
					else
					{
						// Rigid: cModel[0]. A one-bone model loads bone 0 there; any other model, slot 0's last bone
						// (studiorender's identity when no strip loaded it: left to the engine).
						const int bone = rigidModel ? 0 : slots[0];
						if ( bone < 0 )
							return true;
						draw.boneCount = 1;
						map.AddToTail( compactBone( bone ) );
					}
				}
			}
		}
	}
	entry.usable = true;
	entry.empty = draws.Count() == 0;
	if ( entry.empty )
		return true;
	DX12RetainedCasterDesc desc;
	desc.drawCount = uint32( draws.Count() );
	desc.draws = draws.Base();
	desc.boneMapCount = uint32( map.Count() );
	desc.bones = map.Base();
	desc.boneCount = uint32( entry.bones.Count() );
	g_Lighting->RegisterRetainedCaster( entry.id, generation, desc );
	return true;
}

// Draws a model at a concrete LOD from its retained list. rootPose: the model draws from boneToWorld[0] alone
// (ComputePoseToWorld of a $staticprop model, DrawModelStaticProp's root-to-world), so its strips may use bone 0 only.
static bool DrawRetainedModel( const studiohdr_t *hdr, const studiohwdata_t *hw, int lod, int skin, int body, const matrix3x4_t *boneToWorld, bool rootPose )
{
	// CModelRender::DrawModelExecute: such a model draws nothing into a shadow depth map.
	if ( hdr->flags & STUDIOHDR_FLAGS_DO_NOT_CAST_SHADOWS )
		return true;
	RetainedCasterKey_t key;
	memset( &key, 0, sizeof( key ) );
	key.hw = hw;
	key.lod = lod;
	// R_StudioDrawPoints' skin family.
	key.skin = skin > 0 && skin < hdr->numskinfamilies ? skin : 0;
	key.body = body;
	const uint64 hash = MurmurHash64( &key, sizeof( key ), 0 );
	UtlHashHandle_t handle = s_RetainedCasters.Find( hash );
	RetainedCasterEntry_t *entry;
	if ( handle == s_RetainedCasters.InvalidHandle() )
	{
		entry = new RetainedCasterEntry_t;
		entry->key = key;
		if ( !++s_RetainedCasterNextId ) ++s_RetainedCasterNextId;
		entry->id = s_RetainedCasterNextId;
		s_RetainedCasters.Insert( hash, entry );
	}
	else
	{
		entry = s_RetainedCasters[handle];
		if ( memcmp( &entry->key, &key, sizeof( key ) ) )
			return false; // hash collision: this model keeps the engine path
	}
	const uint32 generation = g_Lighting->RetainedCasterGeneration();
	if ( entry->generation != generation && !BuildRetainedCaster( *entry, hdr, generation ) )
		return false;
	if ( !entry->usable )
		return false;
	if ( entry->empty )
		return true;
	// The backend learns each depth-write variant from an engine draw of it.
	if ( ( g_Lighting->RetainedCasterTemplates() & entry->variants ) != entry->variants )
		return false;
	const int count = entry->bones.Count();
	rootPose |= ( hdr->flags & STUDIOHDR_FLAGS_STATIC_PROP ) != 0;
	if ( rootPose && ( count != 1 || entry->bones[0] != 0 ) )
		return false;
	s_RetainedCasterPose.EnsureCount( count );
	matrix3x4_t *pose = s_RetainedCasterPose.Base();
	if ( rootPose )
		MatrixCopy( boneToWorld[0], pose[0] );
	else
	{
		for ( int i = 0; i < count; ++i )
		{
			const int bone = entry->bones[i];
			ConcatTransforms( boneToWorld[bone], hdr->pBone( bone )->poseToBone, pose[i] );
		}
	}
	g_Lighting->DrawRetainedCaster( entry->id, pose[0].Base(), uint32( count ) );
	return true;
}

bool ShadowMapsDX12_DrawRetainedCaster( const ModelRenderInfo_t &info, const DrawModelState_t &state, const matrix3x4_t *boneToWorld )
{
	if ( !s_bRetainedCasterScope || !g_Lighting || !boneToWorld || !( info.flags & STUDIO_SHADOWDEPTHTEXTURE ) || !r_shadowmap_retained_casters.GetBool() )
		return false;
	const studiohdr_t *hdr = state.m_pStudioHdr;
	const studiohwdata_t *hw = state.m_pStudioHWData;
	if ( !hdr || !hw || !hw->m_pLODs || hw->m_NumLODs <= 0 )
		return false;
	// CStudioRenderContext::ComputeRenderLOD with an explicit LOD.
	return DrawRetainedModel( hdr, hw, clamp( state.m_lod, hw->m_RootLOD, hw->m_NumLODs - 1 ), info.skin, info.body, boneToWorld, false );
}

bool ShadowMapsDX12_DrawRetainedStaticProp( IClientRenderable *prop, IMatRenderContext *context )
{
	if ( !s_bRetainedCasterScope || !g_Lighting || !r_shadowmap_retained_casters.GetBool() )
		return false;
	const model_t *model = prop->GetModel();
	if ( !model )
		return false;
	const uint32 generation = g_Lighting->RetainedCasterGeneration();
	UtlHashHandle_t handle = s_RetainedStaticModels.Find( model );
	if ( handle == s_RetainedStaticModels.InvalidHandle() )
		handle = s_RetainedStaticModels.Insert( model );
	RetainedStaticModel_t &cached = s_RetainedStaticModels[handle];
	if ( cached.generation != generation )
	{
		const MDLHandle_t mdl = modelinfo->GetCacheHandle( model );
		cached.hdr = mdl != MDLHANDLE_INVALID ? mdlcache->GetStudioHdr( mdl ) : NULL;
		cached.hw = mdl != MDLHANDLE_INVALID ? mdlcache->GetHardwareData( mdl ) : NULL;
		cached.generation = generation;
	}
	const studiohdr_t *hdr = cached.hdr;
	const studiohwdata_t *hw = cached.hw;
	if ( !hdr || !hw || !hw->m_pLODs || hw->m_NumLODs <= 0 )
		return false;
	// CModelRender::DrawStaticPropArrayFast: a forced LOD (r_staticprop_lod, else r_lod) or the screen size of the
	// origin's half-unit sphere in this view; never above the root LOD.
	static ConVarRef r_lod( "r_lod" ), r_staticprop_lod( "r_staticprop_lod" );
	const int forced = r_staticprop_lod.IsValid() && r_staticprop_lod.GetInt() >= 0 ? r_staticprop_lod.GetInt() : r_lod.IsValid() ? r_lod.GetInt() : -1;
	const matrix3x4_t &toWorld = prop->RenderableToWorldTransform();
	int lod;
	if ( forced < 0 )
	{
		Vector origin;
		MatrixGetColumn( toWorld, 3, origin );
		lod = MAX( hw->GetLODForMetric( hw->LODMetric( context->ComputePixelWidthOfSphere( origin, 0.5f ) ) ), hw->m_RootLOD );
	}
	else
		lod = clamp( forced, hw->m_RootLOD, hw->m_NumLODs - 1 );
	// DrawStaticPropArrayFast draws body 0.
	return DrawRetainedModel( hdr, hw, lod, prop->GetSkin(), 0, &toWorld, true );
}
const char *ShadowMapsDX12_LastError() { PollCompletedViews(); return g_Error; }
void ShadowMapsDX12_RejectMap( const char *reason ) { Fail(reason); }
bool ShadowMapsDX12_CanDrawReceiverViews()
{
	return !g_ClientLevelShutdown && !g_DeviceResetPending && !ShadowMapsDX12_LastError()[0];
}
void ShadowMapsDX12_SetServerTransmitReady( bool ready ) { g_TransmitReady=ready; }

// Lit draws outside a receiver scope get the backend's neutral packet (no
// selected sun/local irradiance). No additional client scopes are needed there.
// Acceptance automation: r_shadowmap_autoexec holds a ';'-separated cfg list; item i is exec'd on the
// (i+1)*60th playable main view of the map; loading plaques and menu backgrounds do not advance it.
void AutoexecTick( ShadowMapReceiverViewKind_t kind )
{
	const char *list=r_shadowmap_autoexec.GetString();
	if ( kind!=SHADOWMAP_VIEW_MAIN || !list[0] || !engine->IsInGame() ||
		engine->IsDrawingLoadingImage() || engine->IsLevelMainMenuBackground() ) return;
	++g_OrdinaryAutoexecFrames;
	if ( g_OrdinaryAutoexecFrames%60 ) return;
	int index=g_OrdinaryAutoexecFrames/60-1;
	const char *p=list;
	for ( int i=0;i<index && p;++i ) { p=strchr(p,';'); if ( p ) ++p; }
	if ( !p || !*p ) return;
	const char *end=strchr(p,';'); int len=end?int(end-p):int(strlen(p));
	char cmd[MAX_PATH+8]; V_snprintf(cmd,sizeof(cmd),"exec %.*s\n",len,p);
	engine->ClientCmd_Unrestricted(cmd);
}
void ShadowMapsDX12_SetDynamicLights( const DeferredLight_t *lights, int count )
{
	SetDynamicLightsInternal( lights, count );
}

//-----------------------------------------------------------------------------
// §8 sun opt-in / §9 baked fake-beam replacement
//-----------------------------------------------------------------------------
bool ShadowMapsDX12_VolumetricSunEnabled()
{
	return g_Sun>=0 && g_Sun<g_LightEntities.Count() && g_LightEntities[g_Sun].volumetric==1;
}

// Marked, live, drawable beam. ShouldDraw covers NODRAW and the beam's own minimum DX level; DX12 is checked by the caller.
bool SpotlightBeamCandidate( C_Beam *beam )
{
	return beam && (beam->GetBeamFlags() & FBEAM_POINT_SPOTLIGHT) && !beam->IsDormant() && !beam->IsMarkedForDeletion() &&
		beam->ShouldDraw() && beam->GetBrightness()>0;
}
// The live beam is still at the authored pose the baker scored: start within 1 unit, axis within 2 degrees. A moved
// parent, a rotating beam_spotlight or a point_spotlight still settling on its target keeps the stock beam.
static const float kSpotlightPoseDistanceSqr=1.0f;
static const float kSpotlightPoseMinCos=0.99939083f; // cos(2 degrees)
bool SpotlightBeamAtRecord( C_Beam *beam, const hspot::Beam &record )
{
	const Vector start=beam->GetAbsStartPos();
	Vector axis=beam->GetAbsEndPos()-start;
	if ( VectorNormalize(axis)<=0 ) return false;
	const Vector origin(record.origin[0],record.origin[1],record.origin[2]), authored(record.axis[0],record.axis[1],record.axis[2]);
	return (start-origin).LengthSqr()<=kSpotlightPoseDistanceSqr && DotProduct(axis,authored)>=kSpotlightPoseMinCos;
}

// Admission rebuilds g_Locals outside the scope; a pair left over from an unclosed scope must not index the new array.
void ClearSpotlightPairs()
{
	for ( int p=0;p<g_SpotlightPairs.Count();++p )
		if ( g_SpotlightPairs[p].light<g_Locals.Count() ) g_Locals[g_SpotlightPairs[p].light].spotlightPaired=false;
	g_SpotlightPairs.RemoveAll();
}
// Applies the baked .hspot records independently of shadow chart residency: each live registered beam at its
// authored pose pairs with its record's light. Storage is reused after warmup.
void PairSpotlightBeams()
{
	ClearSpotlightPairs();
	for ( int b=g_SpotlightBeams.Count()-1;b>=0;--b ) if ( !g_SpotlightBeams[b].beam.Get() ) g_SpotlightBeams.FastRemove(b);
	if ( !g_BakedBeamCount ) return;
	for ( int b=0;b<g_SpotlightBeams.Count();++b )
	{
		C_Beam *beam=g_SpotlightBeams[b].beam;
		if ( !SpotlightBeamCandidate(beam) ) continue;
		for ( uint32 r=0;r<g_BakedBeamCount;++r )
		{
			const hspot::Beam &record=g_BakedBeams[r];
			if ( record.classname!=g_SpotlightBeams[b].classname || !SpotlightBeamAtRecord(beam,record) ) continue;
			const int light=g_BakedLightToLocal[record.light];
			if ( light>=0 && record.light<(uint32)g_LightEntities.Count() &&
				g_LightEntities[record.light].classname==MAPLIGHT_SPOT && g_LightEntities[record.light].volumetric<0 )
			{
				SpotlightPair_t &pair=g_SpotlightPairs[g_SpotlightPairs.AddToTail()];
				pair.beam=beam; pair.light=light; pair.record=(int)r;
				g_Locals[light].spotlightPaired=true;
			}
			break;
		}
	}
}
// Only suppress a stock beam when its paired light participates in the independent beam medium.
// An explicit _volumetric opt-in still uses the ordinary medium and does not replace the stock beam.
void PublishSuppressedBeams( CShadowViewData &data )
{
	data.suppressedBeams.RemoveAll();
	const DX12VolumetricSettings *settings=g_VolumeScope && data.kind==SHADOWMAP_VIEW_MAIN ? ScreenSpaceDX12_GetVolumetricSettings() : NULL;
	if ( !settings || !settings->control[2] || !(settings->beamMedium[0]>0 && settings->beamMedium[1]>0) || !g_SpotlightPairs.Count() ) return;
	const uint32 beamFlags=DX12_VOLUMETRIC_LIGHT_ENABLED | DX12_VOLUMETRIC_LIGHT_BEAM;
	for ( int i=0;i<data.relevant.Count();++i )
	{
		const RuntimeShadowLightGpu &gpu=data.lights[i];
		if ( (gpu.reserved0 & beamFlags)!=beamFlags ) continue;
		if ( gpu.radiance[0]<=0 && gpu.radiance[1]<=0 && gpu.radiance[2]<=0 ) continue;
		for ( int p=0;p<g_SpotlightPairs.Count();++p )
			if ( g_SpotlightPairs[p].light==data.relevant[i] ) data.suppressedBeams.AddToTail(g_SpotlightPairs[p].beam);
	}
}

bool ShadowMapsDX12_BeginVolumetrics()
{
	g_VolumeScope=true;
	if ( ShadowMapsDX12_Active() && ScreenSpaceDX12_Available() ) PairSpotlightBeams();
	else ClearSpotlightPairs();
	return g_SpotlightPairs.Count()!=0;
}
void ShadowMapsDX12_EndVolumetrics()
{
	g_VolumeScope=false;
	ClearSpotlightPairs();
}
void ShadowMapsDX12_UpdateSpotlightBeam( C_Beam *beam, hspot::BeamClass classname )
{
	for ( int b=0;b<g_SpotlightBeams.Count();++b )
		if ( g_SpotlightBeams[b].beam.Get()==beam ) { g_SpotlightBeams[b].classname=classname; return; }
	SpotlightBeam_t &entry=g_SpotlightBeams[g_SpotlightBeams.AddToTail()];
	entry.beam=beam; entry.classname=classname;
}
void ShadowMapsDX12_RemoveSpotlightBeam( C_Beam *beam )
{
	for ( int b=g_SpotlightBeams.Count()-1;b>=0;--b ) if ( g_SpotlightBeams[b].beam.Get()==beam ) g_SpotlightBeams.FastRemove(b);
}
// True only while the current receiver bracket is a suppressing main view that listed this beam, and the beam is
// still at its record's authored pose; pairs never change during drawing.
bool ShadowMapsDX12_ReplaceSpotlightBeam( C_Beam *beam )
{
	if ( !g_VolumeScope || !g_ViewStack.Count() ) return false;
	const CShadowViewData &data=*g_ViewStack.Tail();
	if ( data.kind!=SHADOWMAP_VIEW_MAIN ) return false;
	int b=0;
	for ( ;b<data.suppressedBeams.Count();++b ) if ( data.suppressedBeams[b].Get()==beam ) break;
	if ( b==data.suppressedBeams.Count() ) return false;
	for ( int p=0;p<g_SpotlightPairs.Count();++p )
	{
		if ( g_SpotlightPairs[p].beam.Get()!=beam ) continue;
		const SpotlightPair_t &pair=g_SpotlightPairs[p];
		return SpotlightBeamCandidate(beam) && SpotlightBeamAtRecord(beam,g_BakedBeams[pair.record]);
	}
	return false;
}

void ShadowMapsDX12_PrepareMainView( const CViewSetup &setup )
{
	if ( g_ClientLevelShutdown || g_DeviceResetPending || !ShadowMapsDX12_Active() ) return;
	if ( !PollCompletedViews() ) return;
	ApplyShadowResolution();
	if ( g_SelectionFrame==(uint32)gpGlobals->framecount ) return;
	UpdateRealtimeSelection(setup);
	UpdateDynamicShadowBudget(setup.origin);
}

static bool BuildReceiverView( const CViewSetup &setup, ShadowMapReceiverViewKind_t kind, float maxReceiverDepth,
	const ShadowMapViewModelCasters_t *viewModel, uint64 nativeMapGeneration );
bool ShadowMapsDX12_BeginReceiverView( const CViewSetup &setup, ShadowMapReceiverViewKind_t kind, float maxReceiverDepth,
	const ShadowMapViewModelCasters_t *viewModel )
{
	VPROF_BUDGET( "ShadowMapsDX12_BeginReceiverView", "Shadowmaps" );
	if ( g_ClientLevelShutdown || g_DeviceResetPending || !PollCompletedViews() ) return false;
	AutoexecTick(kind);
	if ( !ShadowMapsDX12_Active() ) return false;
	if ( g_DepthFrame!=(uint32)gpGlobals->framecount )
	{
		g_DepthFrame=(uint32)gpGlobals->framecount;
		g_FrameDepthRenders=0;
		g_FrameDepthCopyPixels=0;
		g_FrameRigidLayerRebuilds=0; memset(g_FrameViewStats,0,sizeof(g_FrameViewStats)); g_FrameRigidEvents.RemoveAll();
	}
	DX12HighresMapStatus native={}; char nativeError[256]={0};
	if ( !g_Highres ) return Fail(SHADOWMAP_ERR_REQUIRES_DX12);
	{
		VPROF_BUDGET( "ShadowMapsDX12::ReceiverHighresStatus", "Shadowmaps" );
		g_Highres->GetStatus(native,nativeError,sizeof(nativeError));
	}
	const hlight::ManifestModeDisk &mode=*g_State.manifest.mode[g_State.selectedMode].record;
	if ( native.state!=DX12_HIGHRES_READY || native.nativeMapGeneration!=g_State.nativeMapGeneration ||
		native.faceLump!=mode.faceLump || native.lightingLump!=mode.lightingLump )
		return Fail(nativeError[0]?nativeError:"Highres lightmaps: receiver requires READY exact native generation/mode");
	if ( !g_TransmitReady && kind==SHADOWMAP_VIEW_MAIN && !g_TransmitWarned )
	{
		g_TransmitWarned=true;
		Warning( "%s; realtime shadows stay off until the server provides it\n", SHADOWMAP_ERR_TRANSMIT_UNAVAILABLE );
	}
	if ( setup.width<=0 || setup.height<=0 ) return Fail(SHADOWMAP_ERR_INVALID_METADATA);
	g_ViewFailed=false; g_BuildingView=true;
	const bool begun=BuildReceiverView(setup,kind,maxReceiverDepth,viewModel,native.nativeMapGeneration);
	g_BuildingView=false;
	if ( g_ViewFailed ) NoteViewFailure(g_ViewError,kind==SHADOWMAP_VIEW_MAIN);
	return begun;
}
// The CPU build of one receiver view. A Fail inside it fails only this view (FailView): the view is not published and
// its draws take the backend's neutral packet.
static bool BuildReceiverView( const CViewSetup &setup, ShadowMapReceiverViewKind_t kind, float maxReceiverDepth,
	const ShadowMapViewModelCasters_t *viewModel, uint64 nativeMapGeneration )
{
	CShadowViewData *data=AcquireView(setup,kind); data->receiver=setup; data->kind=kind; data->receiverMaxDepth=maxReceiverDepth;
	data->selfCasters.RemoveAll();
	if ( viewModel )
	{
		data->selfReceiverMins=viewModel->receiverMins; data->selfReceiverMaxs=viewModel->receiverMaxs;
		for ( int i=0;i<viewModel->casterCount;++i )
		{
			ShadowMapSceneCaster_t &caster=data->selfCasters[data->selfCasters.AddToTail()];
			caster.renderable=viewModel->casters[i]; caster.renderable->GetRenderBoundsWorldspace(caster.mins,caster.maxs);
			caster.staticProp=false; caster.immutable=false; caster.rigid=false; caster.skyRegion=-1;
		}
	}
	if ( g_SelectionFrame!=(uint32)gpGlobals->framecount ) { Fail("Shadowmaps: main-view hybrid selection was not prepared before receiver views"); return AbortView(*data); }
	data->shadowsEnabled=g_FrameShadowsEnabled;
	// Do not mutate targets retained by in-flight packets. Reenable invalidates
	// CPU cache identities only; the usual leases/copy-on-write protect pixels.
	if ( data->shadowsEnabled && !g_RuntimeShadowsWereEnabled ) InvalidateShadowDepthCaches();
	g_RuntimeShadowsWereEnabled=data->shadowsEnabled;
	// Secondary world receivers keep the unshadowed packet (baked lightmaps and visibility).
	// Their depth must not invalidate the main view's residency latch above.
	if ( kind!=SHADOWMAP_VIEW_MAIN && kind!=SHADOWMAP_VIEW_VIEWMODEL )
		data->shadowsEnabled=false;
	// r_shadowmap_enable 0 keeps the sun's static map (world and static props, redrawn only when they change). Models
	// carry no baked sun visibility, so without it one in a building's shadow would take the same full sun as one in
	// the open.
	data->staticSunOnly=!data->shadowsEnabled && ( kind==SHADOWMAP_VIEW_MAIN || kind==SHADOWMAP_VIEW_VIEWMODEL ) && g_Sun>=0 &&
		!r_shadowmap_enable.GetBool() && ShadowMapsDX12_Active() && !g_ClientLevelShutdown && !g_ShadowsSuspended;
	// Admit every authored prop, independent of PVS/occlusion and draw order.
	if ( kind == SHADOWMAP_VIEW_MAIN )
		ShadowMapsDX12_PrepareStaticPropReceivers();
	if ( !++g_ViewGeneration ) ++g_ViewGeneration;
	data->packet.mapGeneration=g_MapGeneration; data->packet.viewGeneration=g_ViewGeneration;
	data->packet.highresRoute=1; data->packet.nativeMapGeneration=nativeMapGeneration;
	for ( uint32 i=0;i<hlight::kLightstyleCount;++i )
		data->packet.styles[i]=engine->LightStyleValue(i);
	data->stats.selectedLights=g_Selected.Count();
	DX12LightingViewConstantsV1 &constants=data->packet.constants;
	constants.cShadowView0[0]=g_MapGeneration; constants.cShadowView0[1]=g_ViewGeneration;
	constants.cShadowView0[2]=r_shadowmap_filter.GetInt(); constants.cShadowView0[3]=r_shadowmap_debug.GetInt();
	float skipRadiance=r_shadowmap_skip_radiance.GetFloat();
	constants.cSunBasisY[3]=ShadowMap_IsFiniteFloat(skipRadiance) ? MAX(skipRadiance,0.0f) : 0.0f;
	constants.cShadowViewport[0]=(float)setup.x; constants.cShadowViewport[1]=(float)setup.y;
	constants.cShadowViewport[2]=1.0f/setup.width; constants.cShadowViewport[3]=1.0f/setup.height;
	constants.cSunIdentity[0]=0xffffffffu;
	if ( !data->shadowsEnabled && !data->staticSunOnly ) constants.cShadowView1[3]|=DX12_SHADOW_VIEW_UNSHADOWED;
	if ( r_shadowmap_local_filter.GetBool() ) constants.cShadowView1[3]|=DX12_SHADOW_VIEW_LOCAL_SMOOTH;
	Vector forward,right,up; AngleVectors(setup.angles,&forward,&right,&up);
	CopyVector3(setup.origin,constants.cEyePosition); constants.cEyePosition[3]=setup.zNear;
	CopyVector3(forward,constants.cViewForward);
	// Shadow filter dither (shadow_dither.hlsli): 0 off, 1 + noise index. The index animates only where a temporal
	// upscaler accumulates the view, the GTAO/volumetric convention; other views keep a static pattern.
	const bool temporalDither=( kind==SHADOWMAP_VIEW_MAIN || kind==SHADOWMAP_VIEW_VIEWMODEL ) && UpscalerDX12_Enabled() && UpscalerDX12_Status()>0;
	constants.cViewForward[3]=r_shadowmap_dither.GetBool() ? 1.0f+( temporalDither ? (float)( gpGlobals->framecount&63 ) : 0.0f ) : 0.0f;
	// Fixed detail enters clean depth; only intersecting orientation-dependent
	// detail is overlaid into working depth using this immutable receiver tuple.
	data->detail=DetailObjectSystem()->SnapshotShadowOrientation(setup.origin,forward,right,up);
#ifdef _DEBUG
	static int checkedMode=0;
	if ( r_shadowmap_debug.GetInt()!=checkedMode ) { checkedMode=r_shadowmap_debug.GetInt(); if ( checkedMode>0 ) ProjectionSelfCheck(); }
#endif
	// The engine writes all four outputs unconditionally (NULL crashes inside its matrix concat).
	VMatrix worldToView,projection,clip,worldToPixels;
	{
		VPROF_BUDGET( "ShadowMapsDX12::ReceiverMatrices", "Shadowmaps" );
		render->GetMatricesForView(setup,&worldToView,&projection,&clip,&worldToPixels);
	}
	ShadowCasterVolume_t receiverVolume; if ( !ExtractVolume(clip,receiverVolume) ) return AbortView(*data);
	const ShadowMapClientMapState &map=ShadowMapsDX12_MapState();
	{
		VPROF_BUDGET( "ShadowMapsDX12::SelectRelevantLights", "Shadowmaps" );
		for ( int i=0;i<g_Locals.Count();++i )
		{
			LocalLight_t &light=g_Locals[i];
			light.relevant=light.world.radius<=0 || (BoxInVolume(receiverVolume,light.influence.mins,light.influence.maxs) && ShadowMapScene_VolumeIntersectsBox(light.influence,receiverVolume.m_vecMins,receiverVolume.m_vecMaxs));
			// Query the complete finite influence, not the emitter origin: a hidden
			// light can still illuminate a visible doorway/window. The receiver's
			// pushed engine view owns occlusion here, before any shadow traversal.
			// Viewmodel projection is not world visibility; keep its lights.
			if ( light.relevant && light.world.radius>0 && kind!=SHADOWMAP_VIEW_VIEWMODEL &&
				!setup.m_bOrtho && engine->IsOccluded(light.influence.mins,light.influence.maxs) )
				light.relevant=false;
			if ( !light.relevant ) continue;
			data->relevant.AddToTail(i);
		}
	}
	// Radiance relevance stays per receiver; chart membership/weights are the
	// immutable frame-global main-player selection, including nested views.
	SelectRealtimeLocals(*data);
	AppendDynamicLights(*data,receiverVolume,setup,kind);
	ShadowCasterVolume_t query; query.m_nPlaneCount=0;
	query.m_vecMins.Init(FLT_MAX,FLT_MAX,FLT_MAX); query.m_vecMaxs.Init(-FLT_MAX,-FLT_MAX,-FLT_MAX);
	bool needsCasters=g_Sun>=0;
	for ( int i=0;i<data->relevant.Count();++i )
	{
		if ( !data->realtimeLocals[i] ) continue;
		const LocalLight_t &light=LightByOwner(data->relevant[i]);
		needsCasters=true;
		if ( light.world.radius<=0 )
		{
			query.m_vecMins.Init(MIN_COORD_FLOAT,MIN_COORD_FLOAT,MIN_COORD_FLOAT);
			query.m_vecMaxs.Init(MAX_COORD_FLOAT,MAX_COORD_FLOAT,MAX_COORD_FLOAT);
		}
		else AddBounds(query.m_vecMins,query.m_vecMaxs,light.influence.mins,light.influence.maxs);
	}
	// Baked-only locals never require caster input. Sun still needs every
	// outside-BSP/upstream registration for conservative depth coverage.
	if ( g_Sun>=0 )
	{
		query.m_vecMins.Init(MIN_COORD_FLOAT,MIN_COORD_FLOAT,MIN_COORD_FLOAT);
		query.m_vecMaxs.Init(MAX_COORD_FLOAT,MAX_COORD_FLOAT,MAX_COORD_FLOAT);
	}
	if ( ( data->shadowsEnabled || data->staticSunOnly ) && needsCasters )
	{
		VPROF_BUDGET( "ShadowMapsDX12::EnumerateCasters", "Shadowmaps" );
		CollectReceiverCasters(*data,query);
	}
	data->stats.casters=data->casters.Count(); data->stats.relevantLights=data->relevant.Count()+(g_Sun>=0?1:0);
	Vector supportedMins=map.worldMins,supportedMaxs=map.worldMaxs;
	{
		VPROF_BUDGET( "ShadowMapsDX12::SupportedCasterBounds", "Shadowmaps" );
		AddBounds(supportedMins,supportedMaxs,receiverVolume.m_vecMins,receiverVolume.m_vecMaxs);
		for ( int c=0;c<data->casters.Count();++c ) AddBounds(supportedMins,supportedMaxs,data->casters[c].mins,data->casters[c].maxs);
		data->hasDetails=DetailObjectSystem()->GetShadowCasterBounds(data->detailMins,data->detailMaxs);
		if ( data->hasDetails ) AddBounds(supportedMins,supportedMaxs,data->detailMins,data->detailMaxs);
	}
	{
		VPROF_BUDGET( "ShadowMapsDX12::AllocateSlots", "Shadowmaps" );
		for ( int i=0;i<data->relevant.Count();++i )
		{
			LocalLight_t &light=LightByOwner(data->relevant[i]);
			if ( !data->realtimeLocals[i] ) continue;
			// A common far plane only grows to cover supported geometry/views. Do
			// not shrink it on A->B->A receiver switches and thrash static depth.
			// This is projection coverage, never an illumination-radius cutoff.
			if ( light.world.radius<=0 && ShadowMapScene_LocalFar(light.world,supportedMins,supportedMaxs)>light.influence.zFar )
				ShadowMapScene_LocalInfluence(light.world,supportedMins,supportedMaxs,light.influence);
			for ( int f=0;data->shadowsEnabled && f<light.faceCount;++f ) if ( !AllocateSlot(data->relevant[i],f) )
			{
				++data->stats.residencyFailures; Fail(SHADOWMAP_ERR_RESIDENCY); return AbortView(*data);
			}
		}
	}
	if ( ( data->shadowsEnabled || data->staticSunOnly ) && !DistributeCasters(*data) ) return AbortView(*data);
	{
		VPROF_BUDGET( "ShadowMapsDX12::BuildLocals", "Shadowmaps" );
		for ( int i=0;i<data->relevant.Count();++i ) if ( !BuildLocal(*data,data->relevant[i],i) ) return AbortView(*data);
	}
	if ( !BuildSun(*data,clip,forward) || !BuildTiles(*data,clip,forward) ) return AbortView(*data);
	{
		VPROF_BUDGET( "ShadowMapsDX12::LeaseLocalTargets", "Shadowmaps" );
		if ( data->shadowsEnabled ) data->targets.SetCount(g_Pages.Count());
		if ( data->targets.Count() ) memset(data->targets.Base(),0,data->targets.Count()*sizeof(DX12ShadowTarget_t));
		for ( int l=0;data->shadowsEnabled && l<data->relevant.Count();++l )
		{
			LocalLight_t &light=LightByOwner(data->relevant[l]);
			for ( int f=0;f<light.faceCount;++f )
			{
				if ( !data->lights[l].faces[f][3] ) continue;
				int p=light.page[f];
				if ( !data->targets[p] ) { data->targets[p]=g_Pages[p].work; ++data->stats.pages; }
				if ( !data->Lease(data->targets[p]) ) { Fail(SHADOWMAP_ERR_RESIDENCY); return AbortView(*data); }
			}
		}
		if ( !AddViewModelSelfLocals(*data) ) return AbortView(*data);
	}
	data->packet.viewportX=setup.x; data->packet.viewportY=setup.y; data->packet.viewportWidth=setup.width; data->packet.viewportHeight=setup.height;
	data->packet.localTargets=data->targets.Base(); data->packet.localTargetCount=data->targets.Count();
	data->packet.lights=data->lights.Base(); data->packet.lightCount=data->lights.Count(); constants.cShadowView1[2]=data->lights.Count();
	// Keep the complete CSR prefix for models/detail/moved/non-highres receivers.
	// Baked-direct world draws use only this ascending packet-local GPU-index
	// tail in the existing t1028 buffer. Publish after BuildSun, which owns xy.
	const int residentCount=(int)data->stats.positiveWeightLocals;
	if ( residentCount>INT_MAX-data->indices.Count() ) { Fail(SHADOWMAP_ERR_RESIDENCY); return AbortView(*data); }
	constants.cSunIdentity[2]=(uint32)data->indices.Count();
	data->indices.EnsureCapacity(data->indices.Count()+residentCount);
	for ( int l=0;l<data->lights.Count();++l )
		if ( data->lights[l].realtimeWeight>0 ) data->indices.AddToTail((uint32)l);
	constants.cSunIdentity[3]=(uint32)data->indices.Count()-constants.cSunIdentity[2];
	Assert(constants.cSunIdentity[3]==data->stats.positiveWeightLocals);
	// Canonical light map after the tail: manifest ordinal -> view light index + 1 (0: not in this view). The PBR
	// kernel resolves a face's style-overflow IDs and a receiver's entry IDs with one load instead of searching
	// the view's light records.
	const int canonicalFirst=data->indices.Count();
	if ( (int)g_State.lightCount>INT_MAX-canonicalFirst ) { Fail(SHADOWMAP_ERR_RESIDENCY); return AbortView(*data); }
	data->indices.AddMultipleToTail((int)g_State.lightCount);
	if ( g_State.lightCount ) memset(data->indices.Base()+canonicalFirst,0,g_State.lightCount*sizeof(uint32));
	for ( int l=0;l<data->lights.Count();++l )
	{
		const RuntimeShadowLightGpu &light=data->lights[l];
		if ( ( light.visibilityFlags&DX12_SHADOW_VISIBILITY_BAKED_AVAILABLE ) && light.bakedLightIndex<g_State.lightCount )
			data->indices[canonicalFirst+(int)light.bakedLightIndex]=(uint32)l+1;
	}
	data->packet.canonicalMapCount=g_State.lightCount;
	// Appending may have reallocated; no packet pointer may keep the CSR's old base.
	data->packet.tileIndices=data->indices.Base(); data->packet.tileIndexCount=data->indices.Count();
	data->packet.tileSpecular=data->tileSpecular.Base(); data->packet.tileSpecularCount=(uint32)data->tileSpecular.Count();
	DetailObjectSystem()->GetShadowReport(data->detailReport);
	PublishSuppressedBeams(*data);
	if ( constants.cShadowView0[3]==DX12_SHADOW_DEBUG_CASTER_BOUNDS )
	{
		VPROF_BUDGET( "ShadowMapsDX12::DebugCasterBounds", "Shadowmaps" );
		for ( int i=0;i<data->casters.Count();++i )
		{
			const ShadowMapSceneCaster_t &caster=data->casters[i];
			debugoverlay->AddBoxOverlay(vec3_origin,caster.mins,caster.maxs,vec3_angle,caster.immutable?0:255,caster.immutable?255:64,64,32,0);
		}
	}
	if ( g_ViewFailed ) return AbortView(*data);
	// Nonzero-view status remains Pending until EndView replay completes.
	// PollCompletedViews owns its sole terminal consumption after that point.
	{
		VPROF_BUDGET( "ShadowMapsDX12::BeginView.UploadPacket", "Shadowmaps" );
		g_Lighting->BeginView(data->packet);
	}
	g_ViewStack.AddToTail(data); return true;
}
void ShadowMapsDX12_EndReceiverView()
{
	VPROF_BUDGET( "ShadowMapsDX12_EndReceiverView", "Shadowmaps" );
	if ( !g_ViewStack.Count() ) return;
	CShadowViewData *data=g_ViewStack.Tail(); g_ViewStack.Remove(g_ViewStack.Count()-1);
	{
		VPROF_BUDGET( "ShadowMapsDX12::EndView", "Shadowmaps" );
		g_Lighting->EndView();
	}
	ShadowFrameViewStats_t &frame=g_FrameViewStats[data->kind];
	++frame.views; frame.depthRenders+=data->stats.depthRenders;
	frame.rigidLayerRebuilds+=data->stats.rigidLayerRebuilds; frame.overlayCasterDraws+=data->stats.overlayCasterDraws;
	frame.rigidLayerBypasses+=data->stats.rigidLayerBypasses; frame.invalidRigidLayers+=data->stats.invalidRigidLayers;
	data->active=false;
	// The parent bracket's own set (empty for non-main kinds) is current again once this view pops.
	data->suppressedBeams.RemoveAll();
	data->AddRef(); g_PendingViews.AddToTail(data);
	PollCompletedViews();
	if ( g_ViewStack.Count() )
	{
		const ShadowMapDetailOrientation_t &parent=g_ViewStack.Tail()->detail;
		DetailObjectSystem()->SnapshotShadowOrientation(parent.m_vecViewOrigin,parent.m_vecViewForward,parent.m_vecViewRight,parent.m_vecViewUp);
	}
}
void ShadowMapsDX12_OnCasterMoved( IClientRenderable *renderable, const Vector &oldMins, const Vector &oldMaxs, const Vector &newMins, const Vector &newMaxs )
{
	IClientUnknown *unknown=renderable ? renderable->GetIClientUnknown() : NULL;
	C_BaseEntity *entity=unknown ? unknown->GetBaseEntity() : NULL;
	if ( entity && !entity->AdvanceShadowDepthRevision() ) ShadowMapsDX12_InvalidateCasterRegistration(renderable);
	if ( renderable )
		CacheCasterSkyRegion( renderable, entity ? entity->GetAbsOrigin() : renderable->GetRenderOrigin() );
	++g_CasterContentGeneration;
	if ( !g_CasterContentGeneration ) ShadowMapsDX12_InvalidateCasterRegistration();
	for ( int l=0;l<g_Locals.Count();++l )
	{
		LocalLight_t &local=g_Locals[l];
		for ( int f=0;f<local.faceCount;++f )
		{
			ShadowCache_t &cache=local.cache[f];
			// Uninitialized/pending faces are conservatively notified; initialized
			// faces include their committed camera; a pending replacement is
			// conservatively covered even before its volume is initialized.
			if ( !cache.valid || cache.pending ||
				BoxInVolume(local.faceVolumes[f],oldMins,oldMaxs) || BoxInVolume(local.faceVolumes[f],newMins,newMaxs) )
			{
				++cache.notifications;
				// Wrap cannot alias a stamp, even in the theoretical 2^64-event case.
				if ( !cache.notifications ) cache.committedFrame=-1;
				cache.dirty=true;
			}
		}
	}
	for ( int l=0;l<g_Dynamic.Count();++l )
	{
		LocalLight_t &local=g_Dynamic[l];
		for ( int f=0;f<local.faceCount;++f )
		{
			ShadowCache_t &cache=local.cache[f];
			if ( !cache.valid || cache.pending ||
				BoxInVolume(local.faceVolumes[f],oldMins,oldMaxs) || BoxInVolume(local.faceVolumes[f],newMins,newMaxs) )
			{
				++cache.notifications;
				if ( !cache.notifications ) cache.committedFrame=-1;
				cache.dirty=true;
			}
		}
	}
	for ( int v=0;v<ARRAYSIZE(g_CascadeTargets);++v ) for ( int c=0;c<4;++c )
	{
		SunCascadeTargets_t &sun=g_CascadeTargets[v];
		ShadowCache_t &cache=sun.caches[c];
		if ( !cache.valid || cache.pending || BoxInVolume(sun.volumes[c],oldMins,oldMaxs) ||
			BoxInVolume(sun.volumes[c],newMins,newMaxs) )
		{
			++cache.notifications;
			if ( !cache.notifications ) cache.committedFrame=-1;
			cache.dirty=true;
		}
	}
}
void ShadowMapsDX12_InvalidateCasterRegistration( IClientRenderable *renderable )
{
	IClientUnknown *unknown=renderable ? renderable->GetIClientUnknown() : NULL;
	C_BaseEntity *entity=unknown ? unknown->GetBaseEntity() : NULL;
	++g_CasterContentGeneration;
	bool wrapped=++g_CasterRegistrationGeneration==0;
	if ( wrapped ) ++g_CasterRegistrationGeneration;
	// Stamp from a global sequence, not a constructor-reset local counter:
	// pointer/EHANDLE reuse cannot alias an older rigid registration key.
	if ( entity ) entity->SetShadowDepthRegistrationRevision(g_CasterRegistrationGeneration);
	if ( renderable )
	{
		int skyIndex = g_CasterSkyRegions.Find( renderable );
		if ( skyIndex != g_CasterSkyRegions.InvalidIndex() ) g_CasterSkyRegions.RemoveAt( skyIndex );
	}
	if ( renderable && !wrapped ) return;
	// Unspecified invalidation and theoretical wraps cannot be localized.
	for ( int l=0;l<g_Locals.Count();++l ) for ( int f=0;f<g_Locals[l].faceCount;++f )
	{
		ShadowCache_t &cache=g_Locals[l].cache[f];
		if ( wrapped ) cache.committedFrame=-1;
		cache.rigidValid=false; cache.pendingRigidInputsInvalidated=true;
	}
	for ( int l=0;l<g_Dynamic.Count();++l ) for ( int f=0;f<g_Dynamic[l].faceCount;++f )
	{
		ShadowCache_t &cache=g_Dynamic[l].cache[f];
		if ( wrapped ) cache.committedFrame=-1;
		cache.rigidValid=false; cache.pendingRigidInputsInvalidated=true;
	}
	for ( int v=0;v<ARRAYSIZE(g_CascadeTargets);++v ) for ( int c=0;c<4;++c )
	{
		ShadowCache_t &cache=g_CascadeTargets[v].caches[c];
		if ( wrapped ) cache.committedFrame=-1;
		cache.rigidValid=false; cache.pendingRigidInputsInvalidated=true;
	}
}
void ShadowMapsDX12_InvalidateStatic()
{
	InvalidateShadowDepthCaches();
	ClearStaticPropModelVisibility();
}
int ShadowMapsDX12_CasterSkyRegion( IClientRenderable *renderable )
{
	if ( !renderable ) return -1;
	int index = CasterSkyIndex(renderable,false);
	if ( index != g_CasterSkyRegions.InvalidIndex() && g_CasterSkyRegions[index].mapCounter == g_MapCounter )
		return g_CasterSkyRegions[index].region;
	IClientUnknown *unknown = renderable->GetIClientUnknown();
	C_BaseEntity *entity = unknown ? unknown->GetBaseEntity() : NULL;
	const Vector &origin = entity ? entity->GetAbsOrigin() : renderable->GetRenderOrigin();
	return CacheCasterSkyRegion( renderable, origin );
}
bool ShadowMapsDX12_IsSkyClipExempt( IClientRenderable *renderable, int receiverRegion )
{
	return receiverRegion >= 0 && ShadowMapsDX12_CasterSkyRegion( renderable ) == receiverRegion;
}
bool ShadowMapsDX12_IsSkyClipExemptAtPoint( int leaf, const Vector &point, int receiverRegion )
{
	if ( receiverRegion < 0 || !point.IsValid() ) return false;
	int index = g_DetailLeafSkyRegions.Find( leaf );
	if ( index == g_DetailLeafSkyRegions.InvalidIndex() )
	{
		index = g_DetailLeafSkyRegions.Insert( leaf );
		g_DetailLeafSkyRegions[index] = SunSkyRegionForPoint( point );
	}
	return g_DetailLeafSkyRegions[index] == receiverRegion;
}
void ShadowMapsDX12_SetShadowCasterSkyClipExempt( bool exempt )
{
	if ( g_Lighting ) g_Lighting->SetShadowCasterSkyClipExempt( exempt );
}

namespace
{
bool ParseSpawnInteger( const char *text, int &value )
{
	char *end;
	long parsed = strtol( text, &end, 10 );
	if ( !*text || *end || parsed < 0 || parsed > INT_MAX )
		return false;
	value = (int)parsed;
	return true;
}

void ShadowSpawnRenderablesCommand( const CCommand &args )
{
	const char *usage = "Usage: r_shadowmap_spawn_renderables <count> [model] [ox oy oz] [gridX gridY] [sx sy sz]\n";
	int argc = args.ArgC(), count;
	if ( ( argc != 2 && argc != 3 && argc != 6 && argc != 8 && argc != 11 ) ||
		!ParseSpawnInteger( args[1], count ) )
	{
		Warning( "%s", usage );
		return;
	}
	if ( count == 0 )
	{
		if ( !g_SpawnedRenderables.Count() )
			Msg( "ShadowMapSpawnRenderables: destroyed=0\n" );
		else
			DestroySpawnedRenderables();
		return;
	}
	if ( !engine->IsInGame() )
	{
		Warning( "ShadowMapSpawnRenderables: load a map before spawning renderables\n" );
		return;
	}

	const char *modelName = argc >= 3 ? args[2] : "models/props_junk/garbage_carboard001a.mdl";
	Vector origin( -448, -448, 8 ), spacing( 2, 2, 0 );
	int gridX = 17, gridY = 241;
	if ( argc >= 6 )
		origin.Init( V_atof( args[3] ), V_atof( args[4] ), V_atof( args[5] ) );
	if ( argc >= 8 && ( !ParseSpawnInteger( args[6], gridX ) || !ParseSpawnInteger( args[7], gridY ) ) )
	{
		Warning( "%s", usage );
		return;
	}
	if ( argc == 11 )
		spacing.Init( V_atof( args[8] ), V_atof( args[9] ), V_atof( args[10] ) );
	if ( gridX <= 0 || gridY <= 0 || !origin.IsValid() || !spacing.IsValid() )
	{
		Warning( "ShadowMapSpawnRenderables: require finite coordinates and positive grid dimensions\n" );
		return;
	}

	const model_t *model = modelinfo->FindOrLoadModel( modelName );
	if ( !model || !filesystem->FileExists( modelName, "GAME" ) ||
		modelinfo->GetModelType( model ) != mod_studio || !modelinfo->GetStudiomodel( model ) )
	{
		Warning( "ShadowMapSpawnRenderables: missing or invalid studio model %s\n", modelName );
		return;
	}
	// Loading a model does not necessarily give it an index usable by client entities.
	if ( modelinfo->GetModelIndex( modelName ) == -1 && modelinfo->RegisterDynamicModel( modelName, true ) == -1 )
	{
		Warning( "ShadowMapSpawnRenderables: cannot register model %s\n", modelName );
		return;
	}

	DestroySpawnedRenderables();
	int nonNetworkable = ClientEntityList().NumberOfEntities( true ) - ClientEntityList().NumberOfEntities( false );
	if ( count > NUM_ENT_ENTRIES - MAX_EDICTS - 1 - nonNetworkable )
	{
		Warning( "ShadowMapSpawnRenderables: insufficient client-only entity slots for %d renderables\n", count );
		return;
	}
	g_SpawnedRenderables.EnsureCapacity( count );
	for ( int i = 0; i < count; ++i )
	{
		CShadowMapFixtureRenderable *entity = new CShadowMapFixtureRenderable;
		if ( !entity->InitializeAsClientEntity( modelName, RENDER_GROUP_OPAQUE_ENTITY ) )
		{
			entity->Release();
			DestroySpawnedRenderables();
			Warning( "ShadowMapSpawnRenderables: failed to initialize renderable %d for %s\n", i, modelName );
			return;
		}
		entity->SetAbsOrigin( origin + Vector( ( i % gridX ) * spacing.x, ( i / gridX ) * spacing.y, spacing.z ) );
		entity->SetAbsAngles( vec3_angle );
		// Refresh the registered leaf-system bounds after positioning; no think/update loop is needed.
		entity->AddToLeafSystem( RENDER_GROUP_OPAQUE_ENTITY );
		EHANDLE handle = entity;
		g_SpawnedRenderables.AddToTail( handle );
	}
	Msg( "ShadowMapSpawnRenderables: spawned=%d model=%s\n", count, modelName );
}

void ReadSunVisibilityStats( DX12LightingSunVisibilityStats &stats )
{
	memset(&stats,0,sizeof(stats));
	if ( g_Lighting && g_MapGeneration ) g_Lighting->GetSunVisibilityStats(g_MapGeneration,stats);
}
void PrintTileCounts()
{
	if ( !g_LastMain ) return;
	const CShadowViewData &v=*g_LastMain;
	const int tilesX=(int)v.packet.constants.cShadowView1[0];
	const int tilesY=(int)v.packet.constants.cShadowView1[1];
	const int tiles=tilesX*tilesY;
	if ( tiles<=0 || v.ranges.Count()<tiles*2 ) return;
	int hist[33];
	memset(hist,0,sizeof(hist));
	int maxCount=0;
	int64 sum=0;
	for ( int i=0;i<tiles;++i )
	{
		int count=(int)v.ranges[i*2+1];
		sum+=count;
		if ( count>maxCount ) maxCount=count;
		hist[count<32?count:32]++;
	}
	int full=0, uncapped=0;
	for ( int l=0;l<v.rects.Count() && l<v.relevant.Count();++l )
	{
		const ShadowTileRect_t &rect=v.rects[l];
		if ( rect.x0<=0 && rect.y0<=0 && rect.x1>=tilesX && rect.y1>=tilesY ) ++full;
		if ( LightByOwner(v.relevant[l]).world.radius<=0 ) ++uncapped;
	}
	Msg("Shadowmaps tiles: %dx%d relevant=%d fullScreenRects=%d uncapped=%d maxPerTile=%d avgPerTile=%.2f residentTail=%u\n",
		tilesX,tilesY,v.rects.Count(),full,uncapped,maxCount,tiles?(float)sum/tiles:0.0f,v.packet.constants.cSunIdentity[3]);
	for ( int c=0;c<33;++c ) if ( hist[c] )
		Msg("Shadowmaps tileCount %d%s: %d\n",c,c==32?"+":"",hist[c]);
}

void PrintStats( const ShadowStats_t &s, const DX12LightingSunVisibilityStats &visibility )
{
	PrintTileCounts();
	Msg("Shadowmaps: selectedLights=%u relevantLights=%u pages=%u casters=%u staticRedraws=%u dynamicRedraws=%u depthCopies=%u csrEntries=%u residencyFailures=%u\n",
		s.selectedLights,s.relevantLights,s.pages,s.casters,s.staticRedraws,s.dynamicRedraws,s.depthCopies,s.csrEntries,s.residencyFailures);
	Msg("Shadowmaps hybrid: realtimeLights=%u positiveWeightLocals=%u bakedOnlyLocals=%u transitioningLocals=%u promotions=%u demotions=%u (sun excluded)\n",
		s.realtimeLights,s.positiveWeightLocals,s.bakedOnlyLocals,s.transitioningLocals,s.promotions,s.demotions);
	Msg("Shadowmaps depthWork: frame=%u renders=%u pageCopies=%u; lastView depthRenders=%u deferredCharts=%u initializingCharts=%u reusedCharts=%u pageCopies=%u crossFrameReusedCharts=%u crossFrameReusedSunCharts=%u uncertifiedCasters=%u rigidLayerRebuilds=%u overlayCasterDraws=%u\n",
		g_DepthFrame,g_FrameDepthRenders,FramePageCopies(),s.depthRenders,s.deferredCharts,s.initializingCharts,s.reusedCharts,s.pageCopies,
		s.crossFrameReusedCharts,s.crossFrameReusedSunCharts,s.uncertifiedCasters,s.rigidLayerRebuilds,s.overlayCasterDraws);
	Msg("Shadowmaps footprint: footprintRestorePixels=%llu fullRestores=%u (work restores only)\n",s.footprintRestorePixels,s.fullRestores);
	Msg("Shadowmaps copyTraffic: depthCopyPixels=%llu depthCopyBytes=%llu frameDepthCopyPixels=%llu frameDepthCopyBytes=%llu (D32 read+write, all restores)\n",s.depthCopyPixels,s.depthCopyPixels*8,g_FrameDepthCopyPixels,g_FrameDepthCopyPixels*8);
	const ShadowFullRestoreReasons_t &r=s.fullRestoreReasons;
	Msg("Shadowmaps fullRestoreReasons: unknownPrev=%u rebuild=%u matrix=%u depth=%u slot=%u target=%u source=%u cow=%u rope=%u customDraw=%u nonfinite=%u wNonPositive=%u invalidBounds=%u unknownGeometry=%u queuedRope=%u boundsCoverChart=%u\n",
		r.unknownPrev,r.rebuild,r.matrix,r.depth,r.slot,r.target,r.source,r.cow,r.rope,r.customDraw,r.nonfinite,r.wNonPositive,r.invalidBounds,r.unknownGeometry,r.queuedRope,r.boundsCoverChart);
	Msg("Shadowmaps frameRigid: frame=%u rigidLayerRebuilds=%u\n",g_DepthFrame,g_FrameRigidLayerRebuilds);
	for ( int k=0;k<=SHADOWMAP_VIEW_VIEWMODEL;++k ) if ( g_FrameViewStats[k].views )
	{
		const ShadowFrameViewStats_t &v=g_FrameViewStats[k];
		Msg("Shadowmaps viewDepth: kind=%d views=%u renders=%u rigidLayerRebuilds=%u overlayCasterDraws=%u rigidLayerBypasses=%u invalidRigidLayers=%u\n",
			k,v.views,v.depthRenders,v.rigidLayerRebuilds,v.overlayCasterDraws,v.rigidLayerBypasses,v.invalidRigidLayers);
	}
	for ( int v=0;v<ARRAYSIZE(g_CascadeTargets);++v )
	{
		const int kind=v ? SHADOWMAP_VIEW_VIEWMODEL : SHADOWMAP_VIEW_MAIN;
		int cpuEntries=0;
		for ( int i=0;i<g_ViewPool.Count();++i ) cpuEntries+=g_ViewPool[i]->kind==kind;
		const SunCascadeTargets_t &sun=g_CascadeTargets[v];
		Msg("Shadowmaps sunPool: kind=%d cpuEntries=%d sharedCascadeClean=%llu sharedCascadeWork=%llu sharedCascadeRigid=%llu\n",
			kind,cpuEntries,sun.clean,sun.work,sun.rigid);
	}
	Msg("Shadowmaps staticSun: sharedClean=%llu sharedWork=%llu cowSpares=%d\n",g_StaticSunClean,g_StaticSunWork,g_SunSpares.Count());
	for ( int p=0;p<g_Pages.Count();++p ) if ( g_Pages[p].work )
	{
		int slots=0;
		for ( int s=0;s<PageSlotCount();++s ) slots+=g_Pages[p].owners[s]>=0;
		Msg("Shadowmaps localAtlas: page=%d width=%d height=%d occupiedSlots=%d\n",p,g_Pages[p].width,g_Pages[p].height,slots);
	}
	for ( int i=0;i<g_FrameRigidEvents.Count();++i )
	{
		const ShadowRigidEvent_t &e=g_FrameRigidEvents[i];
		Msg("Shadowmaps rigidChart: kind=%d light=%d face=%d action=%d reasons=%u entity=%d keyFields=%u\n",
			e.kind,e.light,e.face,e.action,e.change.flags,e.change.entity.ToInt(),e.change.keyFields);
	}
	Msg("Shadowmaps sunVisibility: receiverFaces=%u mappedFaces=%u pages=%u unresolvedDraws=%u\n",
		visibility.receiverFaces,visibility.mappedFaces,visibility.pages,visibility.unresolvedDraws);
}
void ShadowStatsCommand()
{
	PollCompletedViews();
	DX12LightingSunVisibilityStats visibility;
	ReadSunVisibilityStats(visibility);
	PrintStats(g_LastStats,visibility);
	DX12StaticPropVisibilityStats props = {};
	if ( g_Lighting && g_MapGeneration ) g_Lighting->GetStaticPropVisibilityStats(g_MapGeneration,props);
	Msg("Shadowmaps propVisibility: registeredProps=%u mappedDraws=%llu unmatchedDraws=%llu movedDraws=%llu ambiguousDraws=%llu topologyCacheBuilds=%llu\n",
		props.registeredProps,props.mappedDraws,props.unmatchedDraws,props.movedDraws,props.ambiguousDraws,props.topologyCacheBuilds);
	Msg("Shadowmaps model attribution: modelDraws=%llu authoredModelDraws=%llu registeredReceiverDraws=%llu registeredReceiverFallbackDraws=%llu detailOverflowDraws=%llu\n",
		props.modelDraws,props.authoredModelDraws,props.registeredReceiverDraws,props.registeredReceiverFallbackDraws,props.detailOverflowDraws);
	for ( uint32 reason=0;reason<DX12_PROP_VISIBILITY_REASON_COUNT;++reason )
		if ( props.reasonCounts[reason] ) Msg("Shadowmaps prop reason %s=%llu\n",
			DX12StaticPropVisibilityReasonName(DX12StaticPropVisibilityReason(reason)),props.reasonCounts[reason]);
	if ( g_LastMain ) for ( int r=0;r<g_LastMain->lightRanks.Count();++r )
	{
		const ShadowLightRank_t &rank=g_LastMain->lightRanks[r];
		if ( rank.resident ) Msg("Shadowmaps realtimeLightIds: lightId=%u score=%.9g weight=%.9g departing=%d\n",rank.lightId,rank.score,rank.weight,rank.desired ? 0 : 1);
	}
	if ( g_Highres )
	{
		DX12HighresMapStatus status={}; char error[256]={0};
		g_Highres->GetStatus(status,error,sizeof(error));
		// Probes never gate admission: an unavailable grid names its reason and PBR models use the engine ambient cube.
		char probes[sizeof(status.probeError)+32]={0};
		if ( status.probeError[0] ) V_snprintf(probes,sizeof(probes)," probes: unavailable (%s)",status.probeError);
		else if ( status.probeBrickCount ) V_snprintf(probes,sizeof(probes)," probes: %u bricks, %llu bytes",status.probeBrickCount,static_cast<unsigned long long>(status.probeBytes));
		Msg("Highres: state=%u density=%u native=%llu layout=%llu faceLump=%u lightingLump=%u faces=%u pages=%u gpuBytes=%llu assetBytes=%llu error=\"%s\"%s\n",
			unsigned(status.state),status.density,static_cast<unsigned long long>(status.nativeMapGeneration),
			static_cast<unsigned long long>(status.layoutGeneration),status.faceLump,status.lightingLump,
			status.faceCount,status.pageCount,static_cast<unsigned long long>(status.gpuBytes),
			static_cast<unsigned long long>(status.assetBytes),error,probes);
	}
}
class CReportCasterSink : public IShadowCasterSink
{
public:
	virtual void Add( IClientRenderable *renderable, bool isStaticProp )
	{
		entries.AddToTail(renderable);
		staticProps += isStaticProp;
	}
	void Reset() { entries.RemoveAll(); staticProps = 0; }
	CUtlVector<IClientRenderable *> entries;
	int staticProps;
};
int PointerCompare( IClientRenderable * const *a, IClientRenderable * const *b )
{
	uintp x=(uintp)*a,y=(uintp)*b; return x<y?-1:x>y?1:0;
}
void JsonString( CUtlBuffer &out, const char *text )
{
	out.PutChar('"');
	for ( const unsigned char *p=(const unsigned char *)text;*p;++p )
	{
		if ( *p=='"' || *p=='\\' ) { out.PutChar('\\'); out.PutChar(*p); }
		else if ( *p<32 ) out.Printf("\\u%04x",(unsigned)*p);
		else out.PutChar(*p);
	}
	out.PutChar('"');
}
class CReportPropVisibilitySink : public IDX12StaticPropVisibilityDetailsSink
{
public:
	explicit CReportPropVisibilitySink( CUtlBuffer &out ) : m_Out(out), m_First(true) {}
	virtual void OnStaticPropVisibilityDetail( const DX12StaticPropVisibilityDetail &detail )
	{
		if ( !m_First ) m_Out.PutChar(',');
		m_First=false;
		m_Out.PutString("{\"reason\":"); JsonString(m_Out,DX12StaticPropVisibilityReasonName(detail.reason));
		m_Out.PutString(",\"model\":"); JsonString(m_Out,detail.modelName ? detail.modelName : "");
		m_Out.PutString(",\"material\":"); JsonString(m_Out,detail.materialName ? detail.materialName : "");
		m_Out.PutString(",\"vertexShader\":"); JsonString(m_Out,detail.vertexShader ? detail.vertexShader : "");
		m_Out.PutString(",\"pixelShader\":"); JsonString(m_Out,detail.pixelShader ? detail.pixelShader : "");
		m_Out.Printf(",\"draws\":%llu,\"meshToken\":%llu,\"materialToken\":%llu,\"checksum\":%u,"
			"\"bodyPart\":%u,\"subModel\":%u,\"lod\":%u,\"studioMesh\":%u,\"stripGroup\":%u,\"skin\":%u,"
			"\"pass\":%u,\"flags\":%u,\"primitive\":%u,\"positionSlot\":%u,\"positionFormat\":%u,\"positionRepetitions\":%u}",
			detail.draws,detail.meshToken,detail.materialToken,detail.modelChecksum,detail.bodyPart,detail.subModel,
			detail.lod,detail.studioMesh,detail.stripGroup,detail.skin,detail.pass,detail.flags,detail.primitive,
			detail.positionSlot,detail.positionFormat,detail.positionRepetitions);
	}
private:
	CUtlBuffer &m_Out;
	bool m_First;
};
void WriteDepthWorkReport( CUtlBuffer &out )
{
	out.Printf("\"depthWork\":{\"frame\":%u,\"renders\":%u,\"pageCopies\":%u,\"rigidLayerRebuilds\":%u,\"depthCopyPixels\":%llu,\"depthCopyBytes\":%llu,"
		"\"reasonBits\":{\"noLayer\":1,\"clean\":2,\"projection\":4,\"depth\":8,\"slot\":16,\"target\":32,\"membership\":64,"
		"\"registration\":128,\"entityKey\":256,\"materialKey\":512,\"drawNotification\":1024,\"proofInvalidated\":2048,\"noCasters\":4096},"
		"\"keyFieldBits\":{\"transform\":1,\"identity\":4,\"appearance\":8,\"drawSettings\":16},\"views\":[",
		g_DepthFrame,g_FrameDepthRenders,FramePageCopies(),g_FrameRigidLayerRebuilds,g_FrameDepthCopyPixels,g_FrameDepthCopyPixels*8);
	bool comma=false;
	for ( int k=0;k<=SHADOWMAP_VIEW_VIEWMODEL;++k ) if ( g_FrameViewStats[k].views )
	{
		const ShadowFrameViewStats_t &v=g_FrameViewStats[k];
		out.Printf("%s{\"kind\":%d,\"views\":%u,\"depthRenders\":%u,\"rigidLayerRebuilds\":%u,\"overlayCasterDraws\":%u,\"rigidLayerBypasses\":%u,\"invalidRigidLayers\":%u}",
			comma ? "," : "",k,v.views,v.depthRenders,v.rigidLayerRebuilds,v.overlayCasterDraws,v.rigidLayerBypasses,v.invalidRigidLayers);
		comma=true;
	}
	out.PutString("],\"rigidEvents\":[");
	for ( int i=0;i<g_FrameRigidEvents.Count();++i )
	{
		const ShadowRigidEvent_t &e=g_FrameRigidEvents[i];
		out.Printf("%s{\"kind\":%d,\"light\":%d,\"face\":%d,\"action\":%d,\"reasons\":%u,\"entity\":%d,\"keyFields\":%u,\"model\":",
			i ? "," : "",e.kind,e.light,e.face,e.action,e.change.flags,e.change.entity.ToInt(),e.change.keyFields);
		C_BaseEntity *entity=e.change.entity.Get();
		const model_t *model=entity ? entity->GetModel() : NULL;
		JsonString(out,model ? modelinfo->GetModelName(model) : "");
		out.PutChar('}');
	}
	out.PutString("]},");
}
void ShadowReportCommand( const CCommand &args )
{
	if ( args.ArgC()!=2 ) { Warning("Usage: r_shadowmap_report <path>\n"); return; }
	PollCompletedViews();
	CShadowViewData *data=g_LastMain;
	if ( data ) data->AddRef();
	if ( !data ) { Warning("Shadowmaps: no completed main receiver view\n"); return; }
	CUtlBuffer out(0,0,CUtlBuffer::TEXT_BUFFER);
	const ShadowStats_t &s=data->stats;
	DX12LightingSunVisibilityStats visibility;
	ReadSunVisibilityStats(visibility);
	out.Printf("{\"schema\":1,\"counters\":{\"selectedLights\":%u,\"relevantLights\":%u,\"pages\":%u,\"casters\":%u,\"staticRedraws\":%u,\"dynamicRedraws\":%u,\"depthCopies\":%u,\"csrEntries\":%u,\"residencyFailures\":%u,\"depthRenders\":%u,\"deferredCharts\":%u,\"initializingCharts\":%u,\"reusedCharts\":%u,\"pageCopies\":%u,\"crossFrameReusedCharts\":%u,\"crossFrameReusedSunCharts\":%u,\"uncertifiedCasters\":%u,\"rigidLayerRebuilds\":%u,\"overlayCasterDraws\":%u,\"rigidLayerBypasses\":%u,\"invalidRigidLayers\":%u,\"realtimeLights\":%u,\"positiveWeightLocals\":%u,\"bakedOnlyLocals\":%u,\"transitioningLocals\":%u,\"promotions\":%u,\"demotions\":%u,\"footprintRestorePixels\":%llu,\"fullRestores\":%u",
		s.selectedLights,s.relevantLights,s.pages,s.casters,s.staticRedraws,s.dynamicRedraws,s.depthCopies,s.csrEntries,s.residencyFailures,
		s.depthRenders,s.deferredCharts,s.initializingCharts,s.reusedCharts,s.pageCopies,
		s.crossFrameReusedCharts,s.crossFrameReusedSunCharts,s.uncertifiedCasters,s.rigidLayerRebuilds,s.overlayCasterDraws,
		s.rigidLayerBypasses,s.invalidRigidLayers,s.realtimeLights,s.positiveWeightLocals,s.bakedOnlyLocals,s.transitioningLocals,s.promotions,s.demotions,
		s.footprintRestorePixels,s.fullRestores);
	out.Printf(",\"depthCopyPixels\":%llu,\"depthCopyBytes\":%llu",s.depthCopyPixels,s.depthCopyPixels*8);
	const ShadowFullRestoreReasons_t &r=s.fullRestoreReasons;
	out.Printf(",\"fullRestoreReasons\":{\"unknownPrev\":%u,\"rebuild\":%u,\"matrix\":%u,\"depth\":%u,\"slot\":%u,\"target\":%u,\"source\":%u,\"cow\":%u,\"rope\":%u,\"customDraw\":%u,\"nonfinite\":%u,\"wNonPositive\":%u,\"invalidBounds\":%u,\"unknownGeometry\":%u,\"queuedRope\":%u,\"boundsCoverChart\":%u}},",
		r.unknownPrev,r.rebuild,r.matrix,r.depth,r.slot,r.target,r.source,r.cow,r.rope,r.customDraw,r.nonfinite,r.wNonPositive,r.invalidBounds,r.unknownGeometry,r.queuedRope,r.boundsCoverChart);
	out.Printf("\"realtimeLightIds\":[");
	bool firstRealtime=true;
	for ( int l=0;l<data->lightRanks.Count();++l ) if ( data->lightRanks[l].resident )
	{
		const ShadowLightRank_t &rank=data->lightRanks[l];
		out.Printf("%s{\"lightId\":%u,\"score\":%.9g,\"weight\":%.9g,\"departing\":%s}",firstRealtime ? "" : ",",rank.lightId,rank.score,rank.weight,rank.desired ? "false" : "true"); firstRealtime=false;
	}
	out.Printf("],");
	WriteDepthWorkReport(out);
	DX12StaticPropVisibilityStats props = {};
	if ( g_Lighting && g_MapGeneration ) g_Lighting->GetStaticPropVisibilityStats(g_MapGeneration,props);
	out.Printf("\"propVisibility\":{\"registeredProps\":%u,\"mappedDraws\":%llu,\"unmatchedDraws\":%llu,\"movedDraws\":%llu,\"ambiguousDraws\":%llu,\"topologyCacheBuilds\":%llu,"
		"\"modelDraws\":%llu,\"authoredModelDraws\":%llu,\"registeredReceiverDraws\":%llu,\"registeredReceiverFallbackDraws\":%llu,\"detailOverflowDraws\":%llu,\"reasons\":{",
		props.registeredProps,props.mappedDraws,props.unmatchedDraws,props.movedDraws,props.ambiguousDraws,props.topologyCacheBuilds,
		props.modelDraws,props.authoredModelDraws,props.registeredReceiverDraws,props.registeredReceiverFallbackDraws,props.detailOverflowDraws);
	for ( uint32 reason=0;reason<DX12_PROP_VISIBILITY_REASON_COUNT;++reason )
	{
		if ( reason ) out.PutChar(',');
		JsonString(out,DX12StaticPropVisibilityReasonName(DX12StaticPropVisibilityReason(reason)));
		out.Printf(":%llu",props.reasonCounts[reason]);
	}
	out.PutString("},\"details\":[");
	CReportPropVisibilitySink propDetails(out);
	if ( g_Lighting && g_MapGeneration ) g_Lighting->GetStaticPropVisibilityDetails(g_MapGeneration,propDetails);
	out.PutString("]},");
	out.Printf("\"sunVisibility\":{\"receiverFaces\":%u,\"mappedFaces\":%u,\"pages\":%u,\"unresolvedDraws\":%u},\"casterValidation\":[",
		visibility.receiverFaces,visibility.mappedFaces,visibility.pages,visibility.unresolvedDraws);
	CReportCasterSink reported,exhaustive;
	for ( int v=0;v<data->volumes.Count();++v )
	{
		reported.Reset(); exhaustive.Reset();
		ClientLeafSystem()->EnumerateShadowCasters(data->volumes[v].volume,reported);
		ClientLeafSystem()->EnumerateShadowCastersExhaustive(data->volumes[v].volume,exhaustive);
		reported.entries.Sort(PointerCompare); exhaustive.entries.Sort(PointerCompare);
		int a=0,b=0,mismatch=0;
		while ( a<reported.entries.Count() || b<exhaustive.entries.Count() )
		{
			if ( a==reported.entries.Count() ) { mismatch+=exhaustive.entries.Count()-b; break; }
			if ( b==exhaustive.entries.Count() ) { mismatch+=reported.entries.Count()-a; break; }
			if ( reported.entries[a]==exhaustive.entries[b] ) { ++a; ++b; }
			else if ( (uintp)reported.entries[a]<(uintp)exhaustive.entries[b] ) { ++a; ++mismatch; }
			else { ++b; ++mismatch; }
		}
		out.Printf("%s{\"light\":%d,\"testedCount\":%d,\"reportedCount\":%d,\"exhaustiveCount\":%d,"
			"\"reportedStaticProps\":%d,\"exhaustiveStaticProps\":%d,\"mismatchCount\":%d,\"exceeds4096\":%s}",
			v?",":"",data->volumes[v].light,exhaustive.entries.Count(),reported.entries.Count(),exhaustive.entries.Count(),
			reported.staticProps,exhaustive.staticProps,mismatch,exhaustive.entries.Count()>4096?"true":"false");
	}
	const IDetailObjectSystem::ShadowReport_t &detail=data->detailReport;
	out.Printf("],\"detailCases\":[{\"name\":\"fast\",\"fast\":true,\"matched\":%s,\"count\":%d},{\"name\":\"ordinary\",\"fast\":false,\"matched\":%s,\"count\":%d}],\"mapState\":{",detail.m_bShadowLitSprites?"true":"false",detail.m_nFastSprites,detail.m_bShadowLitSprites?"true":"false",detail.m_nOrdinarySprites);
	const ShadowMapClientMapState &map=ShadowMapsDX12_MapState();
	out.Printf("\"featureMap\":%s,\"runtimeActive\":%s,\"mode\":%d,\"selectedLights\":%u,\"sun\":%d,\"error\":",map.featureMap?"true":"false",map.runtimeActive?"true":"false",map.selectedMode,map.lightCount,map.sunLightIndex);
	JsonString(out,g_Error[0]?g_Error:map.error);
	const CViewSetup &view=data->receiver;
	out.Printf("},\"receiver\":{\"kind\":%d,\"frame\":%u,\"generation\":%u,"
		"\"origin\":[%.9g,%.9g,%.9g],\"angles\":[%.9g,%.9g,%.9g],"
		"\"fov\":%.9g,\"aspect\":%.9g,\"near\":%.9g,\"far\":%.9g,"
		"\"viewport\":[%d,%d,%d,%d],\"orthographic\":%s}}\n",
		(int)data->kind,data->lastUsedFrame,data->packet.viewGeneration,
		view.origin.x,view.origin.y,view.origin.z,view.angles.x,view.angles.y,view.angles.z,
		view.fov,view.m_flAspectRatio,view.zNear,view.zFar,
		view.x,view.y,view.width,view.height,view.m_bOrtho?"true":"false");
	if ( filesystem->WriteFile(args[1],"GAME",out) ) Msg("Shadowmaps: wrote %s\n",args[1]);
	else Warning("Shadowmaps: cannot write %s\n",args[1]);
	data->Release();
}
ConCommand r_shadowmap_stats("r_shadowmap_stats",ShadowStatsCommand,"Print last completed shadow receiver view counters",FCVAR_NONE);
ConCommand r_shadowmap_report("r_shadowmap_report",ShadowReportCommand,"Write last completed main-view shadow data and exhaustive caster comparison as JSON",FCVAR_CHEAT);
ConCommand r_shadowmap_spawn_renderables( "r_shadowmap_spawn_renderables", ShadowSpawnRenderablesCommand,
	"Spawn client-only shadow caster fixtures: <count> [model] [ox oy oz] [gridX gridY] [sx sy sz]; 0 destroys them", FCVAR_CHEAT );
}
