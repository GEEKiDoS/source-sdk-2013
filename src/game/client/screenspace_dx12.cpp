//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Client scheduling and resources for DX12 screen-space effect materials.
//
//===========================================================================//
#include "cbase.h"
#include "screenspace_dx12.h"
#include "ssr_dx12.h"
#include "iclientshadowmgr.h"
#include "motionvectors_dx12.h"
#include "scene_passes_dx12.h"
#include "shadowmaps_dx12.h"
#include "upscaler_dx12.h"
#include "viewrender.h"
#include "view_shared.h"
#include "../../materialsystem/mod_impl/imatgpu_dx12.h"
#include "../../materialsystem/stdshaders_dx12/native_src/bend_sss_cpu.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/itexture.h"
#include "shaderapi/ishaderapidx12screenspace.h"
#include "tier1/interface.h"
#include "fmtstr.h"
#include "winlite.h"
#include <d3d12.h>

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

extern ConVar building_cubemaps;

static ConVar r_contactshadows( "r_contactshadows", "0", FCVAR_ARCHIVE, "DX12: Bend screen-space contact shadows for the shadowmapped sun and r_contactshadows_local local lights", true, 0, true, 1 );
static ConVar r_contactshadows_local( "r_contactshadows_local", "4", FCVAR_ARCHIVE,
	"Realtime-shadowed local lights also given Bend contact shadows with r_contactshadows, nearest relative to their radius first; one full-screen pass each", true, 0, true, 4 );
static ConVar r_contactshadows_debug( "r_contactshadows_debug", "0", FCVAR_CHEAT,
	"Show contact visibility (sun and local lights) on supported receivers: white is unoccluded. Does not enable contact shadows.", true, 0, true, 1 );
static ConVar r_contactshadows_quality( "r_contactshadows_quality", "1", FCVAR_ARCHIVE, "Contact-shadow samples: 0 = 16, 1 = 32, 2 = 60", true, 0, true, 2 );
static ConVar r_contactshadows_surface_thickness( "r_contactshadows_surface_thickness", "0.005", FCVAR_ARCHIVE, "Assumed surface thickness as a fraction of the remaining device-depth range", true, 0.0001f, true, 0.1f );
static ConVar r_contactshadows_edge_threshold( "r_contactshadows_edge_threshold", "0.2", FCVAR_ARCHIVE, "Relative device-depth threshold for rejecting interpolation across edges; below about 0.1 distant grazing floors read as edges and shadow themselves in a grid", true, 0.f, true, 1.f );
// Every archived cvar is written to config.cfg, so configs saved before the 0.2 default keep Bend's 0.02. Migrated once,
// after the config has run (first screen-space view), only when the stored value is still that old default.
static ConVar r_contactshadows_edge_threshold_migrated( "r_contactshadows_edge_threshold_migrated", "0", FCVAR_ARCHIVE | FCVAR_HIDDEN, "Internal: r_contactshadows_edge_threshold moved from the old 0.02 default" );
static ConVar r_contactshadows_contrast( "r_contactshadows_contrast", "4", FCVAR_ARCHIVE, "Bend contact-shadow contrast", true, 1.f, true, 8.f );

static ConVar r_flashlight_bounce( "r_flashlight_bounce", "1", FCVAR_ARCHIVE, "Screen-space flashlight bounce lighting", true, 0, true, 1 );
static ConVar r_flashlight_bounce_scale( "r_flashlight_bounce_scale", "0.12", FCVAR_ARCHIVE, "Reflected flashlight radiance multiplier", true, 0.f, true, 4.f );
static ConVar r_flashlight_bounce_debug( "r_flashlight_bounce_debug", "0", FCVAR_CHEAT, "Show measured flashlight colour at the weighted centroid", true, 0, true, 1 );

static ConVar r_volumetric( "r_volumetric", "1", FCVAR_ARCHIVE, "DX12: additive volumetric lighting from opted-in shadowmapped lights", true, 0, true, 1 );
static ConVar r_volumetric_quality( "r_volumetric_quality", "0", FCVAR_ARCHIVE, "Volumetric quality: 0 low, 1 balanced, 2 high", true, 0, true, 2 );
static ConVar r_volumetric_density( "r_volumetric_density", "0.00025", FCVAR_ARCHIVE, "Volumetric scattering coefficient in inverse Source units", true, 0.f, true, 0.01f );
static ConVar r_volumetric_strength( "r_volumetric_strength", "1", FCVAR_ARCHIVE, "Volumetric radiance multiplier", true, 0.f, true, 8.f );
static ConVar r_volumetric_beam_density( "r_volumetric_beam_density", "0.0012", FCVAR_ARCHIVE, "Scattering coefficient for paired spotlight beams; zero keeps the stock beams", true, 0.f, true, 0.01f );
static ConVar r_volumetric_beam_strength( "r_volumetric_beam_strength", "1", FCVAR_ARCHIVE, "Radiance multiplier for paired spotlight beams", true, 0.f, true, 8.f );
static ConVar r_volumetric_anisotropy( "r_volumetric_anisotropy", "0.2", FCVAR_ARCHIVE, "Volumetric Henyey-Greenstein phase anisotropy", true, -0.9f, true, 0.9f );
static ConVar r_volumetric_max_distance( "r_volumetric_max_distance", "2048", FCVAR_ARCHIVE, "Volumetric ray distance in Source units", true, 64.f, true, 8192.f );
static ConVar r_volumetric_sun_override( "r_volumetric_sun_override", "0", FCVAR_NONE, "Override the sun's map volumetric opt-in and medium settings", true, 0, true, 1 );
static ConVar r_volumetric_sun_enable( "r_volumetric_sun_enable", "1", FCVAR_ARCHIVE, "Enable sun volumetrics when sun override is on; valid shadow coverage is still required", true, 0, true, 1 );
static ConVar r_volumetric_sun_density( "r_volumetric_sun_density", "0.00025", FCVAR_ARCHIVE, "Sun-only volumetric scattering coefficient with sun override on", true, 0.f, true, 0.01f );
static ConVar r_volumetric_sun_strength( "r_volumetric_sun_strength", "1", FCVAR_ARCHIVE, "Sun-only volumetric radiance multiplier with sun override on", true, 0.f, true, 8.f );
static ConVar r_volumetric_sun_anisotropy( "r_volumetric_sun_anisotropy", "0.2", FCVAR_ARCHIVE, "Sun-only volumetric phase anisotropy with sun override on", true, -0.9f, true, 0.9f );
static ConVar r_volumetric_sun_max_distance( "r_volumetric_sun_max_distance", "2048", FCVAR_ARCHIVE, "Sun-only volumetric ray distance with sun override on, clipped to valid shadow coverage", true, 64.f, true, 8192.f );

namespace
{
IShaderAPIDX12ScreenSpace *s_pScreenSpace = nullptr;
IMaterialSystemDX12 *s_pSceneSystem = nullptr;
bool s_bVolumetricScope = false;
DX12VolumetricSettings s_VolumetricSettings = {};
const uint32 kContactSteps[3] = { 16, 32, 60 };
const uint32 kVolumetricSteps[3] = { 8, 16, 32 };
#include "screenspace_effects_dx12.inl"
}

void ScreenSpaceDX12_Init( IMaterialSystem *pMaterialSystem, IMaterialSystemHardwareConfig *pHardwareConfig )
{
	const char *shaderDLL = pHardwareConfig ? pHardwareConfig->GetShaderDLLName() : nullptr;
	s_pScreenSpace = nullptr;
	s_pSceneSystem = nullptr;
	s_bVolumetricScope = false;
	s_VolumetricSettings = DX12VolumetricSettings{};
	if ( !shaderDLL || V_stricmp( shaderDLL, "stdshader_dx12" ) )
		return;

	CreateInterfaceFn factory = Sys_GetFactory( "shaderapidx12" );
	s_pScreenSpace = factory ? static_cast<IShaderAPIDX12ScreenSpace *>( factory( SHADERAPIDX12_SCREENSPACE_INTERFACE_VERSION, nullptr ) ) : nullptr;
	s_pSceneSystem = static_cast<IMaterialSystemDX12 *>(
	    pMaterialSystem->QueryInterface( MATERIALSYSTEM_DX12_INTERFACE_VERSION ) );
	SSRDX12_Init( pMaterialSystem, pHardwareConfig );
	if ( s_pSceneSystem )
		InitEffectMaterials( *pMaterialSystem );
}

void ScreenSpaceDX12_Shutdown()
{
	SSRDX12_Shutdown();
	if ( s_pSceneSystem )
		ReleaseEffectMaterials();
	if ( s_bVolumetricScope )
		ShadowMapsDX12_EndVolumetrics();
	s_bVolumetricScope = false;
	s_VolumetricSettings = DX12VolumetricSettings{};
	s_pScreenSpace = nullptr;
	s_pSceneSystem = nullptr;
}

void ScreenSpaceDX12_BeginFrame()
{
	if ( s_pSceneSystem && s_EffectMaterialVarGeneration != s_pSceneSystem->GetMaterialVarGeneration() )
		CacheEffectMaterialVars();
}

IMatRenderContextDX12 *ScreenSpaceDX12_NativeContext( IMatRenderContext *pRenderContext )
{
	return s_pSceneSystem ? s_pSceneSystem->QueryRenderContext( pRenderContext, MATRENDERCONTEXT_DX12_INTERFACE_VERSION ) : nullptr;
}

bool ScreenSpaceDX12_Available()
{
	return s_pScreenSpace != nullptr;
}

bool ScreenSpaceDX12_NativeEffectsAvailable()
{
	return s_pScreenSpace && s_pSceneSystem;
}


bool ScreenSpaceDX12_ViewModelContacts()
{
	static ConVarRef compact( "r_pbr_lean_lighting", true );
	return ScreenSpaceDX12_NativeEffectsAvailable() && r_contactshadows.GetBool() &&
	    !( compact.IsValid() && compact.GetBool() );
}

bool ScreenSpaceDX12_ViewModelBounce()
{
	return ScreenSpaceDX12_NativeEffectsAvailable() && r_flashlight_bounce.GetBool() &&
	    r_flashlight_bounce_scale.GetFloat() > 0.f;
}

bool ScreenSpaceDX12_ContactDebug()
{
	return ScreenSpaceDX12_NativeEffectsAvailable() && r_contactshadows_debug.GetBool();
}

bool ScreenSpaceDX12_BeginEffects( IMatRenderContext *pRenderContext, const Vector &eye, const Vector &forward )
{
	s_MainCameraFrame = -1;
	if ( !ScreenSpaceDX12_NativeEffectsAvailable() )
		return false;

	if ( !r_contactshadows_edge_threshold_migrated.GetBool() )
	{
		if ( fabsf( r_contactshadows_edge_threshold.GetFloat() - 0.02f ) < 1e-6f )
			r_contactshadows_edge_threshold.SetValue( r_contactshadows_edge_threshold.GetDefault() );
		r_contactshadows_edge_threshold_migrated.SetValue( 1 );
	}
	const bool contacts = r_contactshadows.GetBool();
	const bool debugContacts = ScreenSpaceDX12_ContactDebug();
	const bool bounce = ScreenSpaceDX12_ViewModelBounce() && !debugContacts;
	auto &native = *ScreenSpaceDX12_NativeContext( pRenderContext );
	if ( ( contacts || bounce || s_bVolumetricScope ) &&
		CaptureCamera( *pRenderContext, native.GetSceneTargets(), s_MainCamera, eye, forward ) )
		s_MainCameraFrame = gpGlobals->framecount;
	if ( debugContacts && !contacts )
		PublishContactInputs( native, false );
	return contacts;
}

IShaderAPIDX12ScreenSpace *ScreenSpaceDX12_BeginView( IMatRenderContext *pRenderContext, const Vector &eye,
	const Vector &forward, bool &contacts, bool &ssr )
{
	contacts = ScreenSpaceDX12_BeginEffects( pRenderContext, eye, forward );
	ssr = ScreenSpaceDX12_NativeEffectsAvailable() && SSRDX12_Enabled();
	if ( !( contacts || ssr || s_ContactsPublished || s_MainCameraFrame == gpGlobals->framecount ) )
		return nullptr;

	int x, y, width, height;
	pRenderContext->GetViewport( x, y, width, height );
	s_pScreenSpace->BeginView( { width, height, ssr } );
	return s_pScreenSpace;
}

bool ScreenSpaceDX12_BeginContacts( IMatRenderContext *context, bool hands, bool reuseDepth, bool prepass )
{
	auto &native = *ScreenSpaceDX12_NativeContext( context );
	ClearContactInputs( native );
	s_ContactOpen = false;
	if ( s_MainCameraFrame != gpGlobals->framecount || !s_ContactMaterial.material )
		return false;

	const auto &scene = native.GetSceneTargets();
	if ( hands )
	{
		if ( !CaptureCamera( *context, scene, s_ContactCamera, s_MainCamera.eye, s_MainCamera.forward ) )
			return false;
	}
	else
	{
		s_ContactCamera = s_MainCamera;
		s_ContactCopyFrame = -1;
	}

	VMatrix projection;
	context->GetMatrix( MATERIAL_PROJECTION, &projection );
	if ( projection[3][3] != 0.f || projection[3][2] == 0.f || projection[2][0] != 0.f ||
		projection[2][1] != 0.f || projection[2][3] == 0.f )
		return false;
	s_ContactRange[0] = !hands && reuseDepth && prepass ? kViewModelDepth : 0.f;
	s_ContactRange[1] = hands ? kViewModelDepth : 1.f;
	s_ContactRange[2] = 1.f;

	if ( !EnsureTarget( s_ContactDepth, "_rt_ContactDepth", scene.width, scene.height, IMAGE_FORMAT_NV_DST24,
		RenderTargetDescDX12::MatchSceneSamples, MATERIAL_RT_DEPTH_ONLY ) )
		return false;
	s_ContactReplay = hands ? !reuseDepth : !prepass;
	if ( !hands )
	{
		const ExternalTextureDX12 textures[]{
			{ scene.depth, D3D12_RESOURCE_STATE_COPY_SOURCE },
			{ s_ContactDepth, D3D12_RESOURCE_STATE_COPY_DEST },
		};
		native.ExternalCommand( CopyContactDepth, textures, ARRAYSIZE( textures ), nullptr, 0 );
		s_ContactCopyFrame = gpGlobals->framecount;
		s_ContactCopyHasHands = s_ContactRange[0] != 0.f;
	}
	else if ( reuseDepth && ( s_ContactCopyFrame != gpGlobals->framecount || !s_ContactCopyHasHands ) )
	{
		return false;
	}

	if ( s_ContactReplay )
	{
		native.SetDepthAttachment( s_ContactDepth );
		s_ContactPreviousPass = native.GetPassState();
		auto pass = s_ContactPreviousPass;
		pass.pass = RenderPassDX12::DepthOnly;
		native.SetPassState( pass );
		if ( hands )
			context->ClearBuffers( false, true, true );
	}
	s_ContactOpen = true;
	return s_ContactReplay;
}

void ScreenSpaceDX12_EndContacts( IMatRenderContext *context )
{
	auto &native = *ScreenSpaceDX12_NativeContext( context );
	if ( s_ContactOpen && s_ContactReplay )
	{
		native.SetPassState( s_ContactPreviousPass );
		native.SetDepthAttachment( nullptr );
	}
	PublishContactInputs( native, s_ContactOpen );
	s_ContactOpen = false;
}

void ScreenSpaceDX12_ClearContacts( IMatRenderContext *context )
{
	if ( s_ContactsPublished )
		ClearContactInputs( *ScreenSpaceDX12_NativeContext( context ) );
}

void ScreenSpaceDX12_DrawBounce( IMatRenderContext *context, bool hands, bool depthEqual )
{
	const int frame = gpGlobals->framecount;
	if ( s_MainCameraFrame != frame || ScreenSpaceDX12_ContactDebug() )
		return;
	auto &native = *ScreenSpaceDX12_NativeContext( context );
	const auto &scene = native.GetSceneTargets();
	const auto &gBuffer = SceneDX12_GetGBufferTargets();
	auto &apply = s_BounceApply[hands];
	if ( !apply.material || !gBuffer.normal || !gBuffer.albedo )
		return;
	const float exposure = MAX( 0.01f, context->GetToneMappingScaleLinear().x );
	const float eyeExposure[]{ s_MainCamera.eye.x, s_MainCamera.eye.y, s_MainCamera.eye.z, exposure };
	if ( !hands )
	{
		if ( s_BounceFrame == frame || !s_BounceMeasure.material )
			return;
		s_BounceFrame = frame;
		s_BounceCount = 0;
		const ProjectedLightDX12 *lights;
		const int count = g_pClientShadowMgr->GetProjectedLights( lights );
		if ( !count )
			return;
		PIXEVENT( context, "Flashlight bounce measure" );
		auto &measure = s_BounceMeasure;
		measure.Tex( MeasureColor, scene.color );
		measure.Tex( MeasureDepth, scene.depth );
		measure.Tex( MeasureNormal, gBuffer.normal );
		measure.Tex( MeasureAlbedo, gBuffer.albedo );
		measure.Mat( MeasureInverse, s_MainCamera.clipToWorld );
		measure.Mat( MeasureProjection, s_MainCamera.worldToClip );
		measure.Vec( MeasureViewport, s_MainCamera.viewport );
		measure.Vec( MeasureEye, eyeExposure );
		measure.Int( MeasureMSAA, scene.sampleCount > 1 );
		const float scale = r_flashlight_bounce_scale.GetFloat();
		const float debug = r_flashlight_bounce_debug.GetBool() ? 1.f : 0.f;
		for ( int i = 0; i < count && s_BounceCount < ARRAYSIZE( s_BounceHistory ); ++i )
		{
			const auto &light = lights[i];
			if ( !( light.light.flags >> 8 ) )
				continue;
			auto &history = s_BounceHistory[s_BounceCount];
			const int next = history.current ^ 1;
			for ( int j = 0; j < 2; ++j )
				EnsureTarget( history.textures[j], CFmtStr( "_rt_FlashlightBounce%d_%d", s_BounceCount, j ), 16, 5,
					IMAGE_FORMAT_RGBA32323232F, RenderTargetDescDX12::AllowUAV, MATERIAL_RT_DEPTH_NONE,
					TEXTUREFLAGS_VERTEXTEXTURE );
			if ( !history.textures[next] || !history.textures[history.current] )
				continue;
			const bool previous = history.identity == light.light.flags && history.frame + 1 == frame;
			const float settings[]{ scale, previous ? 1.f : 0.f, 1.f, debug };
			measure.Tex( MeasureCookie, light.cookie );
			measure.Int( MeasureCookieFrame, light.cookieFrame );
			measure.Tex( MeasurePrevious, history.textures[history.current] );
			measure.Tex( MeasureOutput, history.textures[next] );
			measure.Vec( MeasureSettings, settings );
			measure.Int( MeasureIndex, i );
			native.Dispatch( measure.material, 4, 4, 1 );
			history.identity = light.light.flags;
			history.frame = frame;
			history.current = next;
			++s_BounceCount;
		}
	}
	if ( s_BounceFrame != frame || !s_BounceCount )
		return;

	EffectCamera handsCamera;
	if ( hands && !CaptureCamera( *context, scene, handsCamera, s_MainCamera.eye, s_MainCamera.forward ) )
		return;
	const auto &camera = hands ? handsCamera : s_MainCamera;
	apply.Tex( BounceDepth, scene.depth );
	apply.Tex( BounceNormal, gBuffer.normal );
	apply.Tex( BounceAlbedo, gBuffer.albedo );
	apply.Mat( BounceInverse, camera.clipToWorld );
	apply.Vec( BounceViewport, camera.viewport );
	apply.Vec( BounceEye, eyeExposure );
	apply.Int( BounceMSAA, scene.sampleCount > 1 );
	const int width = static_cast<int>( camera.viewport[2] ), height = static_cast<int>( camera.viewport[3] );

	PIXEVENT( context, hands ? "Flashlight bounce hands" : "Flashlight bounce apply" );
	native.SetDepthAttachment( nullptr, DepthAccessDX12::ReadOnlyDepthStencil );
	if ( depthEqual )
		native.OverrideDepthFunc( false );
	if ( hands )
		context->DepthRange( 0.f, 1.f );
	for ( int i = 0; i < s_BounceCount; ++i )
	{
		auto &history = s_BounceHistory[i];
		apply.Tex( BounceMeasure, history.textures[history.current] );
		context->DrawScreenSpaceRectangle( apply.material, 0, 0, width, height, 0, 0,
			width - 1, height - 1, width, height );
	}
	if ( hands )
		context->DepthRange( 0.f, kViewModelDepth );
	if ( depthEqual )
		native.OverrideDepthFunc( true );
	native.SetDepthAttachment( nullptr );
}

void ScreenSpaceDX12_BeginVolumetrics( const CViewSetup &view )
{
	if ( !ScreenSpaceDX12_NativeEffectsAvailable() || ScreenSpaceDX12_ContactDebug() ||
	    !r_volumetric.GetBool() || CurrentViewID() != VIEW_MAIN || view.m_eStereoEye != STEREO_EYE_MONO ||
	    building_cubemaps.GetBool() || g_pIntroData )
		return;
	CMatRenderContextPtr pRenderContext( materials );
	// NULL denotes the native scene target. The backend also checks the actual scene color/depth pair.
	if ( pRenderContext->GetRenderTarget() != nullptr )
		return;

	DX12VolumetricSettings settings = {};
	settings.medium[0] = r_volumetric_density.GetFloat();
	settings.medium[1] = r_volumetric_strength.GetFloat();
	settings.medium[2] = r_volumetric_anisotropy.GetFloat();
	settings.medium[3] = r_volumetric_max_distance.GetFloat();
	settings.beamMedium[0] = r_volumetric_beam_density.GetFloat();
	settings.beamMedium[1] = r_volumetric_beam_strength.GetFloat();
	const bool bSunOverride = r_volumetric_sun_override.GetBool();
	if ( bSunOverride )
	{
		settings.sunMedium[0] = r_volumetric_sun_density.GetFloat();
		settings.sunMedium[1] = r_volumetric_sun_strength.GetFloat();
		settings.sunMedium[2] = r_volumetric_sun_anisotropy.GetFloat();
		settings.sunMedium[3] = r_volumetric_sun_max_distance.GetFloat();
	}
	else
	{
		for ( int i = 0; i < ARRAYSIZE( settings.medium ); ++i )
			settings.sunMedium[i] = settings.medium[i];
	}
	const bool bSunEnabled = bSunOverride ? r_volumetric_sun_enable.GetBool() : ShadowMapsDX12_VolumetricSunEnabled();
	settings.control[0] = kVolumetricSteps[r_volumetric_quality.GetInt()];
	settings.control[1] = bSunEnabled && settings.sunMedium[0] > 0.f && settings.sunMedium[1] > 0.f ? 1u : 0u;
	const bool bLocalMedium = settings.medium[0] > 0.f && settings.medium[1] > 0.f;
	const bool bBeamMedium = settings.beamMedium[0] > 0.f && settings.beamMedium[1] > 0.f;
	if ( !settings.control[1] && !bLocalMedium && !bBeamMedium )
		return;
	const bool bPairedBeam = ShadowMapsDX12_BeginVolumetrics();
	if ( !settings.control[1] && !bLocalMedium && !bPairedBeam )
	{
		ShadowMapsDX12_EndVolumetrics();
		return;
	}
	settings.control[2] = 1u;
	// All volume paths use the same rotating 64-frame IGN sequence. It is
	// deliberately independent of the selected AA provider so quarter-res
	// shaft integration is not replaced by a provider-specific pattern.
	settings.control[3] = static_cast<uint32>( gpGlobals->framecount & 63u );
	s_VolumetricSettings = settings;
	s_bVolumetricScope = true;
}

void ScreenSpaceDX12_DrawVolumetrics( IMatRenderContext *context )
{
	const int frame = gpGlobals->framecount;
	if ( !s_bVolumetricScope || s_MainCameraFrame != frame || s_VolumeHistoryFrame == frame )
		return;
	for ( auto &pass : s_VolumePass )
		if ( !pass.material )
			return;
	auto &native = *ScreenSpaceDX12_NativeContext( context );
	const auto &scene = native.GetSceneTargets();
	const auto &camera = s_MainCamera;
	const auto &settings = s_VolumetricSettings;
	const auto &previous = s_PreviousVolumeCamera;
	const bool quarter = settings.control[0] <= 8;
	const int footprint = quarter ? 4 : 2;
	const int width = ( static_cast<int>( camera.viewport[2] ) + footprint - 1 ) / footprint;
	const int height = ( static_cast<int>( camera.viewport[3] ) + footprint - 1 ) / footprint;
	const auto color = IMAGE_FORMAT_RGBA16161616F;
	auto &historyRead = s_VolumeHistory[s_VolumeIndex];
	const auto &old = s_PreviousVolumeSettings;
	const bool historyValid = s_VolumeHistoryFrame + 1 == frame &&
		historyRead && historyRead->GetActualWidth() == width && historyRead->GetActualHeight() == height &&
		!memcmp( &settings, &old, sizeof( settings ) - sizeof( settings.control ) ) &&
		settings.control[1] == old.control[1] &&
		( camera.eye - previous.eye ).LengthSqr() <= 128.f * 128.f &&
		DotProduct( camera.forward, previous.forward ) >= 0.8f &&
		!memcmp( camera.viewport, previous.viewport, sizeof( camera.viewport ) );
	if ( !EnsureTarget( s_VolumeScatter, "_rt_VolumeScatter", width, height, color ) ||
		!EnsureTarget( s_VolumeDepth, "_rt_VolumeDepth", width, height, IMAGE_FORMAT_R32F ) ||
		!EnsureTarget( s_VolumeHistory[0], "_rt_VolumeHistory0", width, height, color ) ||
		!EnsureTarget( s_VolumeHistory[1], "_rt_VolumeHistory1", width, height, color ) )
		return;
	const int next = s_VolumeIndex ^ 1;
	ITexture *motion = MotionVectorsDX12_FrameValid( nullptr ) ? MotionVectorsDX12_RenderTarget() : nullptr;
	if ( motion && ( motion->GetActualWidth() != scene.width || motion->GetActualHeight() != scene.height ) )
		motion = nullptr;
	const float eye[]{ camera.eye.x, camera.eye.y, camera.eye.z,
		historyValid ? DotProduct( previous.eye, previous.forward ) : 0.f };
	const float forward[]{ camera.forward.x, camera.forward.y, camera.forward.z, static_cast<float>( camera.samples ) };
	const float sceneZ[]{ 1.f, previous.forward.x, previous.forward.y, previous.forward.z };
	const float output[]{ context->GetToneMappingScaleLinear().x, historyValid ? 1.f : 0.f,
		motion ? 1.f : 0.f, static_cast<float>( footprint ) };
	const float control[]{ static_cast<float>( settings.control[0] ), static_cast<float>( settings.control[1] ),
		static_cast<float>( settings.control[2] ), static_cast<float>( settings.control[3] ) };
	for ( const auto &pass : s_VolumePass )
	{
		pass.Tex( VolumeSceneDepth, scene.depth );
		pass.Mat( VolumeInverse, camera.clipToWorld );
		pass.Vec( VolumeViewport, camera.viewport );
		pass.Vec( VolumeEye, eye );
		pass.Vec( VolumeForward, forward );
		pass.Vec( VolumeSceneZ, sceneZ );
		pass.Vec( VolumeOutputScale, output );
	}
	auto &march = s_VolumePass[0];
	auto &temporal = s_VolumePass[1];
	auto &upsample = s_VolumePass[2];
	march.Int( VolumeQuarter, quarter );
	march.Vec( VolumeControl, control );
	march.Vec( VolumeMedium, settings.medium );
	march.Vec( VolumeSun, settings.sunMedium );
	march.Vec( VolumeBeam, settings.beamMedium );
	temporal.Tex( VolumeScatter, s_VolumeScatter );
	temporal.Tex( VolumeDepth, s_VolumeDepth );
	temporal.Tex( VolumeHistory, historyRead );
	temporal.Tex( VolumeMotion, motion );
	temporal.Mat( VolumePreviousClip, historyValid ? previous.worldToClip : camera.worldToClip );
	upsample.Int( VolumeQuarter, quarter );
	upsample.Vec( VolumeControl, control );
	upsample.Tex( VolumeScatter, s_VolumeHistory[next] );
	upsample.Tex( VolumeDepth, s_VolumeDepth );

	PIXEVENT( context, "Volumetric lighting" );
	context->PushRenderTargetAndViewport( s_VolumeScatter );
	context->SetRenderTargetEx( 1, s_VolumeDepth );
	{
		PIXEVENT( context, "Volumetric march" );
		context->DrawScreenSpaceQuad( march.material );
	}
	context->SetRenderTargetEx( 1, nullptr );
	context->SetRenderTarget( s_VolumeHistory[next] );
	{
		PIXEVENT( context, "Volumetric temporal" );
		context->DrawScreenSpaceQuad( temporal.material );
	}
	context->PopRenderTargetAndViewport();
	{
		PIXEVENT( context, "Volumetric upsample" );
		native.SetDepthAttachment( nullptr, DepthAccessDX12::ReadOnlyDepthStencil );
		context->DrawScreenSpaceQuad( upsample.material );
		native.SetDepthAttachment( nullptr );
	}

	s_PreviousVolumeCamera = camera;
	s_PreviousVolumeSettings = settings;
	s_VolumeIndex = next;
	s_VolumeHistoryFrame = frame;
}

void ScreenSpaceDX12_EndVolumetrics()
{
	if ( s_bVolumetricScope )
	{
		ShadowMapsDX12_EndVolumetrics();
		s_bVolumetricScope = false;
	}
}

const DX12VolumetricSettings *ScreenSpaceDX12_GetVolumetricSettings()
{
	return s_bVolumetricScope ? &s_VolumetricSettings : nullptr;
}
