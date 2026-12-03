//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 GTAO client render-target, material and pass scheduling.
//
//===========================================================================//
#include "cbase.h"
#include "gtao_dx12.h"
#include "ssr_dx12.h"
#include "motionvectors_dx12.h"
#include "upscaler_dx12.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "rendertexture.h"
#include "fmtstr.h"
#include "view_shared.h"
#include "ivrenderview.h"
#include "mathlib/vmatrix.h"
#include "../../materialsystem/stdshaders_dx12/cpp/dx12_effect_passes.h"
#include <cmath>

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

namespace
{
using namespace DX12EffectPasses;

// The client owns the pass materials, their texture bindings, and view history.
static IMaterialSystemDX12 *s_pGtaoSystem = nullptr;
struct GtaoComputeMaterial
{
	IMaterial *material = nullptr;
	IMaterialVar *inputs[5], *outputs[2], *constants[12];

	bool Init( IMaterialSystem &system, int pass )
	{
		KeyValues *values = new KeyValues( "DX12_GTAOCompute" );
		values->SetInt( "$pass", pass );
		material = system.CreateMaterial( CFmtStr( "dx12/gtao_compute_%d", pass ), values );
		return !material->IsErrorMaterial();
	}

	void CacheVars()
	{
		for ( int i = 0; i < ARRAYSIZE( inputs ); ++i )
			inputs[i] = material->FindVar( CFmtStr( "$input%d", i ), nullptr );
		for ( int i = 0; i < ARRAYSIZE( outputs ); ++i )
			outputs[i] = material->FindVar( CFmtStr( "$output%d", i ), nullptr );
		for ( int i = 0; i < ARRAYSIZE( constants ); ++i )
			constants[i] = material->FindVar( CFmtStr( "$c%d", i ), nullptr );
	}

	template <size_t N, size_t M, size_t R>
	void Dispatch( IMatRenderContextDX12 &context, GroupCount groups, ITexture *const ( &srvs )[N],
		ITexture *const ( &uavs )[M], const float ( &rows )[R][4] ) const
	{
		for ( size_t i = 0; i < N; ++i )
			inputs[i]->SetTextureValue( srvs[i] );
		for ( size_t i = 0; i < M; ++i )
			outputs[i]->SetTextureValue( uavs[i] );
		for ( size_t i = 0; i < R; ++i )
			constants[i]->SetVecValue( rows[i], 4 );
		context.Dispatch( material, groups.x, groups.y, groups.z );
	}

	template <size_t N, size_t M>
	void Dispatch( IMatRenderContextDX12 &context, GroupCount groups, ITexture *const ( &srvs )[N],
		ITexture *const ( &uavs )[M], const GtaoConstantsDX12 &values ) const
	{
		float rows[9][4];
		PackGtaoMaterialConstants( values, rows );
		Dispatch( context, groups, srvs, uavs, rows );
	}
};
static GtaoComputeMaterial s_GtaoMaterials[GtaoPassCount];
static GtaoLayout s_GtaoLayout = {};
static float s_flGtaoScale = 0.f;

static bool s_bDX12 = false;
static bool s_bRenderTargetsReady = false;
static bool s_bMaterialsReady = false;
static int s_nComputedFrame = -1;
static int s_nAppliedFrame = -1;
static int s_nApplyWidth = 0, s_nApplyHeight = 0;
struct GtaoApplyMaterial
{
	enum Var
	{
		Ao, ViewDepth, DepthMips, Origin, FullSize, AoSize, FullRes, RestoreScale, FogClipZ, FogEye,
		FogWorld, Count = FogWorld + 4,
	};
	IMaterial *material = nullptr;
	IMaterialVar *vars[Count];

	bool Init( IMaterialSystem &system, const char *name, bool debug )
	{
		KeyValues *values = new KeyValues( "DX12_GTAOApply" );
		values->SetInt( "$debugview", debug );
		material = system.CreateMaterial( name, values );
		return !material->IsErrorMaterial();
	}

	void CacheVars()
	{
		static const char *const names[Count] = {
			"$aoin", "$viewdepth", "$depthmips", "$sceneorigin", "$fullsize", "$aosize", "$fullres", "$restorescale",
			"$fogclipz", "$fogeye", "$fogworld0", "$fogworld1", "$fogworld2", "$fogworld3",
		};
		for ( int i = 0; i < Count; ++i )
			vars[i] = material->FindVar( names[i], nullptr );
	}
};
static GtaoApplyMaterial s_Apply, s_ApplyDebug;
static CTextureReference s_GtaoDepth;
static CTextureReference s_GtaoViewDepth;
static CTextureReference s_GtaoTerm0;
static CTextureReference s_GtaoTerm1;
static CTextureReference s_GtaoEdges;
static CTextureReference s_GtaoHistory[2];
static CTextureReference s_GtaoHistoryDepth[2];
static int s_nTemporalCurrent = 0;
static int s_nTemporalAoWidth = 0, s_nTemporalAoHeight = 0;
static int s_nTemporalFullWidth = 0, s_nTemporalFullHeight = 0;
static bool s_bTemporalValid = false;
static Vector s_vecTemporalPreviousEye( 0, 0, 0 );
static Vector s_vecTemporalPreviousForward( 0, 0, 1 );
static VMatrix s_TemporalPreviousWorldToClip;
static char s_TemporalLevel[256] = {};
static int s_nTemporalPreviousFrame = -1;

static uint64 s_nGtaoMaterialVarGeneration;

static void CacheGtaoMaterialVars()
{
	for ( auto &pass : s_GtaoMaterials )
		pass.CacheVars();
	s_Apply.CacheVars();
	s_ApplyDebug.CacheVars();
	s_nGtaoMaterialVarGeneration = s_pGtaoSystem->GetMaterialVarGeneration();
}


static void ReleaseMaterial( IMaterial *&material )
{
	if ( material )
	{
		material->DecrementReferenceCount();
		material = nullptr;
	}
}

static void SetGtaoApplyConstants( const GtaoApplyMaterial &material, int aoWidth, int aoHeight, int fullWidth,
	int fullHeight, bool restoreScale, int originX, int originY, const Vector &eye, const VMatrix &clipToWorld,
	const VMatrix &projection )
{
	const float sceneOrigin[4] = { static_cast<float>( originX ), static_cast<float>( originY ), 0.f, 0.f };
	const float fullSize[4] = { static_cast<float>( fullWidth ), static_cast<float>( fullHeight ), 0.f, 0.f };
	const float aoSize[4] = { static_cast<float>( aoWidth ), static_cast<float>( aoHeight ), 0.f, 0.f };
	using Param = GtaoApplyMaterial;
	auto *const *vars = material.vars;
	vars[Param::Origin]->SetVecValue( sceneOrigin, 4 );
	vars[Param::FullSize]->SetVecValue( fullSize, 4 );
	vars[Param::AoSize]->SetVecValue( aoSize, 4 );
	vars[Param::FullRes]->SetIntValue( aoWidth == fullWidth && aoHeight == fullHeight );
	vars[Param::RestoreScale]->SetIntValue( restoreScale );

	// Scene fog reconstruction. GTAO view depth d is -z_view, so the materials' projPos.z is P23 - P22 * d, and
	// clip = C * ( ndc.xy * d, d, 1 ) with clip.w = -P32 * d; world = inverse( P * V ) * C (homogeneous).
	const float clipZ[4] = { projection[2][3], -projection[2][2], 0.f, 0.f };
	const float fogEye[4] = { eye.x, eye.y, eye.z, 0.f };
	vars[Param::FogClipZ]->SetVecValue( clipZ, 4 );
	vars[Param::FogEye]->SetVecValue( fogEye, 4 );
	const float w = -projection[3][2];
	const VMatrix depthToClip( w, 0.f, 0.f, 0.f,
		0.f, w, 0.f, 0.f,
		0.f, 0.f, -projection[2][2], projection[2][3],
		0.f, 0.f, w, 0.f );
	const VMatrix toWorld = clipToWorld * depthToClip;
	for ( int i = 0; i < 4; ++i )
		vars[Param::FogWorld + i]->SetVecValue( toWorld[i], 4 );
}

static void DispatchGtao( IMatRenderContextDX12 &context, const GtaoLayout &layout, GtaoConstantsDX12 &constants,
	bool reduced, int denoisePasses, const GtaoTemporalConstantsDX12 *temporal, ITexture *motion, int historyOut )
{
	const auto &scene = context.GetSceneTargets();
	const int msaa = scene.sampleCount > 1;
	ITexture *const depthSrvs[] = { scene.depth };
	ITexture *const depthUavs[] = { s_GtaoDepth };
	s_GtaoMaterials[GtaoPrefilter + msaa].Dispatch( context, layout.prefilter, depthSrvs, depthUavs, constants );

	if ( reduced )
	{
		const auto full = MakeGtaoFullConstants( constants, layout.full );
		ITexture *const viewDepthUavs[] = { s_GtaoViewDepth };
		s_GtaoMaterials[GtaoViewDepth + msaa].Dispatch( context, layout.viewDepth, depthSrvs, viewDepthUavs, full );
	}

	ITexture *const mainSrvs[] = { s_GtaoDepth };
	ITexture *const mainUavs[] = { s_GtaoTerm0, s_GtaoEdges };
	s_GtaoMaterials[GtaoMain].Dispatch( context, layout.main, mainSrvs, mainUavs, constants );

	ITexture *terms[] = { s_GtaoTerm0, s_GtaoTerm1 };
	for ( int i = 0; i < denoisePasses; ++i )
	{
		const bool final = i + 1 == denoisePasses;
		SetGtaoDenoiseFinal( constants, final );
		ITexture *const srvs[] = { terms[i & 1], s_GtaoEdges };
		ITexture *const uavs[] = { terms[( i & 1 ) ^ 1] };
		s_GtaoMaterials[GtaoDenoise + final].Dispatch( context, layout.denoise, srvs, uavs, constants );
	}

	if ( temporal )
	{
		const int historyIn = historyOut ^ 1;
		ITexture *const srvs[] = { terms[denoisePasses & 1], reduced ? static_cast<ITexture *>( s_GtaoViewDepth ) :
			static_cast<ITexture *>( s_GtaoDepth ), s_GtaoHistory[historyIn], s_GtaoHistoryDepth[historyIn], motion };
		ITexture *const uavs[] = { s_GtaoHistory[historyOut], s_GtaoHistoryDepth[historyOut] };
		float rows[12][4];
		memcpy( rows, temporal, sizeof( rows ) );
		s_GtaoMaterials[GtaoTemporal].Dispatch( context, layout.main, srvs, uavs, rows );
	}
}
}

ConVar r_gtao( "r_gtao", "1", FCVAR_ARCHIVE, "DX12: ground-truth ambient occlusion over the opaque scene (0 off, 1 on)", true, 0, true, 1 );
ConVar r_gtao_slices( "r_gtao_slices", "2", FCVAR_ARCHIVE, "GTAO slices per pixel (1 fastest, 9 highest quality)", true, 1, true, 9 );
ConVar r_gtao_steps( "r_gtao_steps", "3", FCVAR_ARCHIVE, "GTAO horizon steps per slice side", true, 1, true, 8 );
ConVar r_gtao_resolution( "r_gtao_resolution", "0.5", FCVAR_ARCHIVE, "GTAO internal resolution scale per axis; below 1 the term is upsampled depth-aware", true, 0.25f, true, 1.f );
ConVar r_gtao_radius( "r_gtao_radius", "24", FCVAR_ARCHIVE, "GTAO effect radius in world units", true, 1.f, true, 1024.f );
// Calibrated to the old Medium appearance after fixing depth rejection in the half-resolution resolve.
ConVar r_gtao_power( "r_gtao_power", "0.65", FCVAR_ARCHIVE, "GTAO final value power (occlusion contrast)", true, 0.1f, true, 8.f );
ConVar r_gtao_denoise( "r_gtao_denoise", "1", FCVAR_ARCHIVE, "GTAO spatial denoise passes (with temporal AA the noise pattern also animates so the upscaler accumulates it)", true, 0, true, 3 );
ConVar r_gtao_debug( "r_gtao_debug", "0", 0, "GTAO: 1 shows the AO term instead of applying it", true, 0, true, 1 );
ConVar r_gtao_temporal( "r_gtao_temporal", "1", FCVAR_ARCHIVE, "DX12: accumulate GTAO across frames with motion/depth rejection", true, 0, true, 1 );
ConVar r_gtao_temporal_weight( "r_gtao_temporal_weight", "0.93", FCVAR_ARCHIVE, "DX12 GTAO history weight after reprojection", true, 0.5f, true, 0.98f );
static ConVar r_upscaler_rr_raw_gtao( "r_upscaler_rr_raw_gtao", "0", FCVAR_ARCHIVE,
	"With DLSS Ray Reconstruction active, apply the full-resolution raw horizon term (no GTAO spatial or temporal denoiser)", true, 0, true, 1 );

void GTAODX12_Init( IMaterialSystemHardwareConfig *pHardwareConfig )
{
	const char *shaderDLL = pHardwareConfig ? pHardwareConfig->GetShaderDLLName() : nullptr;
	s_bDX12 = shaderDLL && !V_stricmp( shaderDLL, "stdshader_dx12" );
	s_bMaterialsReady = false;
	s_nComputedFrame = s_nAppliedFrame = -1;
	s_nTemporalCurrent = 0;
	s_bTemporalValid = false;
	s_nTemporalAoWidth = s_nTemporalAoHeight = s_nTemporalFullWidth = s_nTemporalFullHeight = 0;
	s_TemporalLevel[0] = '\0';
	s_nTemporalPreviousFrame = -1;
}

void GTAODX12_CreateRenderTargets( IMaterialSystem *pMaterialSystem, IMaterialSystemHardwareConfig *pHardwareConfig )
{
	s_bRenderTargetsReady = false;
	s_bMaterialsReady = false;
	const char *shaderDLL = pHardwareConfig ? pHardwareConfig->GetShaderDLLName() : nullptr;
	if ( !pMaterialSystem || !shaderDLL || V_stricmp( shaderDLL, "stdshader_dx12" ) )
		return;
	s_pGtaoSystem = static_cast<IMaterialSystemDX12 *>(
		pMaterialSystem->QueryInterface( MATERIALSYSTEM_DX12_INTERFACE_VERSION ) );
	if ( !s_pGtaoSystem )
		return;
	const auto createTarget = [&]( const char *name, ImageFormat format, bool mips = false ) {
		const uint32 textureFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_POINTSAMPLE;
		const uint32 flags = RenderTargetDescDX12::AllowUAV | ( mips ? RenderTargetDescDX12::FullMipChain : 0u );
		return s_pGtaoSystem->CreateRenderTarget( { name, 1, 1, RT_SIZE_FULL_FRAME_BUFFER, format,
		    MATERIAL_RT_DEPTH_NONE, textureFlags, 0, flags } );
	};
	s_GtaoDepth.Init( createTarget( "_rt_GTAODepth", IMAGE_FORMAT_R32F, true ) );
	s_GtaoViewDepth.Init( createTarget( "_rt_GTAOViewDepth", IMAGE_FORMAT_R32F ) );
	s_GtaoTerm0.Init( createTarget( "_rt_GTAOTerm0", IMAGE_FORMAT_I8 ) );
	s_GtaoTerm1.Init( createTarget( "_rt_GTAOTerm1", IMAGE_FORMAT_I8 ) );
	s_GtaoEdges.Init( createTarget( "_rt_GTAOEdges", IMAGE_FORMAT_I8 ) );
	for ( int i = 0; i < 2; ++i )
	{
		s_GtaoHistory[i].Init( createTarget( CFmtStr( "_rt_GTAOHistory%d", i ), IMAGE_FORMAT_I8 ) );
		s_GtaoHistoryDepth[i].Init( createTarget( CFmtStr( "_rt_GTAOHistoryDepth%d", i ), IMAGE_FORMAT_R32F ) );
	}
	s_bRenderTargetsReady = s_GtaoDepth.IsValid() && s_GtaoViewDepth.IsValid() && s_GtaoTerm0.IsValid() && s_GtaoTerm1.IsValid() && s_GtaoEdges.IsValid();
	for ( int i = 0; i < 2; ++i )
		s_bRenderTargetsReady = s_bRenderTargetsReady && s_GtaoHistory[i].IsValid() && s_GtaoHistoryDepth[i].IsValid();
	if ( !s_bRenderTargetsReady )
		return;

	s_bMaterialsReady = s_Apply.Init( *pMaterialSystem, "dx12/gtao_apply", false );
	s_bMaterialsReady &= s_ApplyDebug.Init( *pMaterialSystem, "dx12/gtao_apply_debug", true );
	for ( int i = 0; i < GtaoPassCount; ++i )
		s_bMaterialsReady &= s_GtaoMaterials[i].Init( *pMaterialSystem, i );
	if ( s_bMaterialsReady )
		CacheGtaoMaterialVars();
}

void GTAODX12_Shutdown()
{
	for ( auto &pass : s_GtaoMaterials )
		ReleaseMaterial( pass.material );
	s_pGtaoSystem = nullptr;
	s_GtaoLayout = {};
	ReleaseMaterial( s_Apply.material );
	ReleaseMaterial( s_ApplyDebug.material );
	s_GtaoDepth.Shutdown();
	s_GtaoViewDepth.Shutdown();
	s_GtaoTerm0.Shutdown();
	s_GtaoTerm1.Shutdown();
	s_GtaoEdges.Shutdown();
	for ( int i = 0; i < 2; ++i )
	{
		s_GtaoHistory[i].Shutdown();
		s_GtaoHistoryDepth[i].Shutdown();
	}
	s_bMaterialsReady = false;
	s_bRenderTargetsReady = false;
	s_bDX12 = false;
	s_nComputedFrame = s_nAppliedFrame = -1;
	s_nTemporalCurrent = 0;
	s_bTemporalValid = false;
	s_nTemporalAoWidth = s_nTemporalAoHeight = s_nTemporalFullWidth = s_nTemporalFullHeight = 0;
	s_TemporalLevel[0] = '\0';
	s_nTemporalPreviousFrame = -1;
}

bool GTAODX12_Enabled()
{
	return s_bDX12 && r_gtao.GetBool() && s_bRenderTargetsReady && s_bMaterialsReady;
}

// The AO term is computed from depth alone, so it runs as soon as the opaque depth is complete: before the SSR
// marker, which occludes reflected hits with it. The apply darkens the scene after SSR added its correction.
void GTAODX12_Compute( IMatRenderContext *pRenderContext, const CViewSetup *pViewModel )
{
	if ( !GTAODX12_Enabled() || s_nComputedFrame == gpGlobals->framecount )
		return;

	int viewportX, viewportY, fullWidth, fullHeight;
	pRenderContext->GetViewport( viewportX, viewportY, fullWidth, fullHeight );
	if ( fullWidth <= 0 || fullHeight <= 0 )
		return;
	VMatrix projection, view;
	pRenderContext->GetMatrix( MATERIAL_PROJECTION, &projection );
	pRenderContext->GetMatrix( MATERIAL_VIEW, &view );
	const float projectionDepth = projection[3][2];
	if ( projection[3][3] != 0.f || projectionDepth == 0.f || projection[0][0] == 0.f || projection[1][1] == 0.f )
		return;
	VMatrix worldToClip = projection * view;
	VMatrix clipToWorld;
	VMatrix cameraToWorld;
	if ( !MatrixInverseGeneral( worldToClip, clipToWorld ) || !MatrixInverseGeneral( view, cameraToWorld ) )
		return;
	const Vector eye = cameraToWorld.GetTranslation();
	const Vector forward = cameraToWorld.GetForward();
	// Viewmodel pixels hold native depth z = 0.1 * ndc of their own projection (DepthRange( 0, 0.1 )): view depth
	// 0.1 * P23 / P32 / ( 0.1 * P22 / P32 - z ). It is scaled by tan( viewmodel half FOV ) / tan( scene half FOV ) so the
	// scene projection GTAO reconstructs with puts the pixel at its true lateral position (its depth is compressed by
	// that ratio: the term is the viewmodel's own occlusion, not an exact one).
	float viewModelDepth[4] = { 0.f, 0.f, 0.f, 0.f };
	if ( pViewModel )
	{
		VMatrix vmWorldToView, vmProjection, vmWorldToProjection, vmWorldToPixels;
		render->GetMatricesForView( *pViewModel, &vmWorldToView, &vmProjection, &vmWorldToProjection, &vmWorldToPixels );
		const float vmDepth = vmProjection[3][2];
		if ( vmDepth != 0.f && vmProjection[0][0] != 0.f && vmProjection[3][3] == 0.f )
		{
			viewModelDepth[0] = 0.1f * vmProjection[2][3] / vmDepth;
			viewModelDepth[1] = 0.1f * vmProjection[2][2] / vmDepth;
			viewModelDepth[2] = fabsf( projection[0][0] / vmProjection[0][0] );
			viewModelDepth[3] = 1.f;
		}
	}
	// A request which fell back to SR must keep the ordinary AO path. Under queued rendering the
	// first RR frame can still use filtered AO until the backend publishes its active status.
	const bool raw = r_upscaler_rr_raw_gtao.GetBool() && UpscalerDX12_RayReconstructionView() &&
		UpscalerDX12_Status() == DX12_UPSCALE_STATUS_RR;
	const float scale = raw ? 1.f : Clamp( r_gtao_resolution.GetFloat(), 0.25f, 1.f );
	const Extent full = { static_cast<uint32>( fullWidth ), static_cast<uint32>( fullHeight ) };
	if ( !( s_GtaoLayout.full == full ) || s_flGtaoScale != scale )
	{
		s_GtaoLayout = MakeGtaoLayout( full, GtaoExtent( full, scale ) );
		s_flGtaoScale = scale;
	}
	const int aoWidth = static_cast<int>( s_GtaoLayout.ao.width ), aoHeight = static_cast<int>( s_GtaoLayout.ao.height );
	bool bLevelChange = false;
	const char *pszLevel = engine ? engine->GetLevelName() : nullptr;
	if ( pszLevel && V_stricmp( pszLevel, s_TemporalLevel ) )
	{
		V_strncpy( s_TemporalLevel, pszLevel, sizeof( s_TemporalLevel ) );
		bLevelChange = true;
	}
	const bool bFrameGap = s_bTemporalValid && s_nTemporalPreviousFrame + 1 != gpGlobals->framecount;
	const bool bCameraCut = s_bTemporalValid &&
		( eye.DistToSqr( s_vecTemporalPreviousEye ) > 512.f * 512.f ||
		  forward.Dot( s_vecTemporalPreviousForward ) < 0.5f );
	const bool bResize = s_nTemporalAoWidth != aoWidth || s_nTemporalAoHeight != aoHeight ||
		s_nTemporalFullWidth != fullWidth || s_nTemporalFullHeight != fullHeight;
	const int slices = Clamp( r_gtao_slices.GetInt(), 1, 9 );
	const int steps = Clamp( r_gtao_steps.GetInt(), 1, 8 );
	const bool bTemporalAccumulation = !raw && r_gtao_temporal.GetBool();
	// A temporal accumulator deliberately keeps the animated noise sequence alive; the
	// reprojection turns it into stratified samples instead of visible frame noise.
	const bool bTemporal = bTemporalAccumulation || ( UpscalerDX12_Enabled() && UpscalerDX12_Status() > 0 );
	const int denoisePasses = raw ? 0 : Clamp( r_gtao_denoise.GetInt(), 0, 3 );
	// 0..63 is XeGTAO's tiled sequence; 64+ selects independent RR samples in gtao_main.
	const int noiseIndex = raw ? 64 + ( gpGlobals->framecount & 0xfffff ) : bTemporal ? gpGlobals->framecount & 63 : 0;
	const float radius = Clamp( r_gtao_radius.GetFloat(), 1.f, 1024.f );
	const float power = Clamp( r_gtao_power.GetFloat(), 0.1f, 8.f );
	if ( !bTemporalAccumulation || bLevelChange || bFrameGap || bCameraCut || bResize )
	{
		s_bTemporalValid = false;
		s_nTemporalCurrent = 0;
	}
	const bool bMotion = bTemporalAccumulation && MotionVectorsDX12_Enabled() && MotionVectorsDX12_RenderTarget() != nullptr;

	const int nHistoryOut = s_nTemporalCurrent;
	ITexture *motion = bMotion ? MotionVectorsDX12_RenderTarget() : static_cast<ITexture *>( s_GtaoDepth );
	const VMatrix &previousWorldToClip = s_bTemporalValid ? s_TemporalPreviousWorldToClip : worldToClip;
	const float historyWeight = Clamp( r_gtao_temporal_weight.GetFloat(), 0.5f, 0.98f );
	auto *native = s_pGtaoSystem->QueryRenderContext( pRenderContext, MATRENDERCONTEXT_DX12_INTERFACE_VERSION );
	Assert( native );
	if ( !native )
		return;
	if ( s_nGtaoMaterialVarGeneration != s_pGtaoSystem->GetMaterialVarGeneration() )
		CacheGtaoMaterialVars();
	ITexture *ao = bTemporalAccumulation ? s_GtaoHistory[nHistoryOut] :
	                                       ( denoisePasses & 1 ? s_GtaoTerm1 : s_GtaoTerm0 );
	const auto &apply = r_gtao_debug.GetBool() ? s_ApplyDebug : s_Apply;
	apply.vars[GtaoApplyMaterial::Ao]->SetTextureValue( ao );
	apply.vars[GtaoApplyMaterial::ViewDepth]->SetTextureValue( s_GtaoViewDepth );
	apply.vars[GtaoApplyMaterial::DepthMips]->SetTextureValue( s_GtaoDepth );

	const GtaoProjection proj = { projection[0][0], projection[1][1], projection[0][2], projection[1][2],
		projection[2][2], projection[2][3], projectionDepth };
	auto constants = MakeGtaoConstants( s_GtaoLayout, proj, radius, power, noiseIndex, slices, steps,
		viewportX, viewportY, viewModelDepth );
	GtaoTemporalConstantsDX12 temporal;
	if ( bTemporalAccumulation )
		temporal = MakeGtaoTemporalConstants( s_GtaoLayout, constants, previousWorldToClip[0], clipToWorld[0],
			s_bTemporalValid, bMotion, historyWeight );

	DispatchGtao( *native, s_GtaoLayout, constants, scale < 1.f, denoisePasses,
	    bTemporalAccumulation ? &temporal : nullptr, motion, nHistoryOut );
	SSRDX12_SetAmbientOcclusion( ao, aoWidth, aoHeight, denoisePasses == 0, constants.viewModelDepth[3] != 0.f );
	SetGtaoApplyConstants( apply, aoWidth, aoHeight, fullWidth, fullHeight, denoisePasses == 0, viewportX, viewportY,
		eye, clipToWorld, projection );
	if ( bTemporalAccumulation )
	{
		s_bTemporalValid = true;
		s_nTemporalCurrent ^= 1;
		s_nTemporalAoWidth = aoWidth;
		s_nTemporalAoHeight = aoHeight;
		s_nTemporalFullWidth = fullWidth;
		s_nTemporalFullHeight = fullHeight;
		s_TemporalPreviousWorldToClip = worldToClip;
		s_vecTemporalPreviousEye = eye;
		s_vecTemporalPreviousForward = forward;
		s_nTemporalPreviousFrame = gpGlobals->framecount;
	}
	s_nApplyWidth = fullWidth;
	s_nApplyHeight = fullHeight;
	s_nComputedFrame = gpGlobals->framecount;
}

void GTAODX12_Apply( IMatRenderContext *pRenderContext )
{
	if ( !GTAODX12_Enabled() || s_nComputedFrame != gpGlobals->framecount || s_nAppliedFrame == gpGlobals->framecount )
		return;
	IMaterial *pApply = ( r_gtao_debug.GetBool() ? s_ApplyDebug : s_Apply ).material;
	pRenderContext->DrawScreenSpaceRectangle( pApply, 0, 0, s_nApplyWidth, s_nApplyHeight, 0, 0, s_nApplyWidth - 1, s_nApplyHeight - 1, s_nApplyWidth, s_nApplyHeight );
	s_nAppliedFrame = gpGlobals->framecount;
}

int GTAODX12_Status()
{
	return GTAODX12_Enabled() ? 1 : 0;
}
