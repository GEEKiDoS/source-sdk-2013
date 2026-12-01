//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 GTAO client render-target, material and pass scheduling.
//
//===========================================================================//
#include "cbase.h"
#include "gtao_dx12.h"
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

// Target setup owns the provider/combo references; the ordered view producer owns the layout and history.
static IMaterialSystemDX12 *s_pGtaoSystem = nullptr;
static IComputeShader *s_GtaoShaders[ARRAYSIZE( kGtaoShaders )] = {};
static GtaoLayout s_GtaoLayout = {};
static float s_flGtaoScale = 0.f;

struct GtaoMaterial_t
{
	IMaterial *m_pMaterial = nullptr;
};

static bool s_bDX12 = false;
static bool s_bRenderTargetsReady = false;
static bool s_bMaterialsReady = false;
static int s_nComputedFrame = -1;
static int s_nAppliedFrame = -1;
static int s_nApplyWidth = 0, s_nApplyHeight = 0;
static GtaoMaterial_t s_Prefilter;
static GtaoMaterial_t s_ViewDepth;
static GtaoMaterial_t s_Main;
static GtaoMaterial_t s_Denoise[3];
static GtaoMaterial_t s_Temporal;
static GtaoMaterial_t s_Apply;
static GtaoMaterial_t s_ApplyDebug;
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

static IMaterialVar *FindVar( IMaterial *pMaterial, const char *pName )
{
	if ( !pMaterial )
		return nullptr;
	bool bFound = false;
	return pMaterial->FindVar( pName, &bFound, false );
}

static void SetInt( IMaterial *pMaterial, const char *pName, int value )
{
	if ( IMaterialVar *pVar = FindVar( pMaterial, pName ) )
		pVar->SetIntValue( value );
}


static void SetVector4( IMaterial *pMaterial, const char *pName, const float *value )
{
	if ( IMaterialVar *pVar = FindVar( pMaterial, pName ) )
		pVar->SetVecValue( value, 4 );
}

static void SetVector4( IMaterial *pMaterial, const char *pName, float x, float y, float z = 0.f, float w = 0.f )
{
	const float values[] = { x, y, z, w };
	SetVector4( pMaterial, pName, values );
}

static void SetTexture( IMaterial *pMaterial, const char *pName, ITexture *pTexture )
{
	if ( IMaterialVar *pVar = FindVar( pMaterial, pName ) )
		pVar->SetTextureValue( pTexture );
}

// Pass selection lives in the VMT key values so it survives material reloads.
static IMaterial *CreateMaterial( IMaterialSystem *pMaterialSystem, const char *pName, const char *pShader, const char *pKey, int nValue )
{
	KeyValues *pKeyValues = new KeyValues( pShader );
	pKeyValues->SetInt( pKey, nValue );
	return pMaterialSystem->CreateMaterial( pName, pKeyValues );
}

static void ReleaseMaterial( GtaoMaterial_t &material )
{
	if ( material.m_pMaterial )
	{
		material.m_pMaterial->DecrementReferenceCount();
		material.m_pMaterial = nullptr;
	}
}

static bool MaterialValid( IMaterial *pMaterial )
{
	return pMaterial && !pMaterial->IsErrorMaterial();
}

static void SetGtaoConstants( IMaterial *pMaterial, const GtaoConstantsDX12 &c )
{
	SetVector4( pMaterial, "$viewport", static_cast<float>( c.viewportSize[0] ), static_cast<float>( c.viewportSize[1] ),
		c.viewportPixelSize[0], c.viewportPixelSize[1] );
	SetVector4( pMaterial, "$depthunpack", c.depthUnpackConsts[0], c.depthUnpackConsts[1] );
	SetVector4( pMaterial, "$cameratanhfov", c.cameraTanHalfFOV[0], c.cameraTanHalfFOV[1] );
	SetVector4( pMaterial, "$ndctoviewmul", c.ndcToViewMul[0], c.ndcToViewMul[1] );
	SetVector4( pMaterial, "$ndctoviewadd", c.ndcToViewAdd[0], c.ndcToViewAdd[1] );
	SetVector4( pMaterial, "$ndctoviewmulxpixelsize", c.ndcToViewMulXPixelSize[0], c.ndcToViewMulXPixelSize[1] );
	SetVector4( pMaterial, "$effect", c.effectRadius, c.effectFalloffRange, c.radiusMultiplier, c.finalValuePower );
	SetVector4( pMaterial, "$denoise", c.denoiseBlurBeta, c.sampleDistributionPower, c.thinOccluderCompensation,
		c.depthMIPSamplingOffset );
	SetVector4( pMaterial, "$noise", static_cast<float>( c.noiseIndex ), static_cast<float>( c.sliceCount ),
		static_cast<float>( c.stepsPerSlice ), static_cast<float>( c.denoiseFinal ) );
	SetVector4( pMaterial, "$sceneorigin", static_cast<float>( c.sceneOrigin[0] ), static_cast<float>( c.sceneOrigin[1] ) );
	SetVector4( pMaterial, "$depthscale", c.depthScale[0], c.depthScale[1] );
	SetVector4( pMaterial, "$viewmodeldepth", c.viewModelDepth );
}

static void SetGtaoTemporalConstants( IMaterial *pMaterial, const GtaoTemporalConstantsDX12 &c )
{
	static const char *const kPreviousRows[4] = { "$temporal0", "$temporal1", "$temporal2", "$temporal3" };
	static const char *const kInverseRows[4] = { "$temporal4", "$temporal5", "$temporal6", "$temporal7" };
	for ( int i = 0; i < 4; ++i )
	{
		SetVector4( pMaterial, kPreviousRows[i], c.prevWorldToClip + 4 * i );
		SetVector4( pMaterial, kInverseRows[i], c.clipToWorld + 4 * i );
	}
	SetVector4( pMaterial, "$temporalparams", c.temporalParams );
	SetVector4( pMaterial, "$temporalviewport", c.temporalViewport );
	SetVector4( pMaterial, "$temporaloriginscale", c.temporalOriginScale );
	SetVector4( pMaterial, "$temporaldepth", c.temporalDepth );
}

static void SetGtaoApplyConstants( IMaterial *pMaterial, int aoWidth, int aoHeight, int fullWidth, int fullHeight, bool bRestoreScale, int originX, int originY,
	const VMatrix &view, const VMatrix &projection )
{
	const float sceneOrigin[4] = { static_cast<float>( originX ), static_cast<float>( originY ), 0.f, 0.f };
	const float fullSize[4] = { static_cast<float>( fullWidth ), static_cast<float>( fullHeight ), 0.f, 0.f };
	const float aoSize[4] = { static_cast<float>( aoWidth ), static_cast<float>( aoHeight ), 0.f, 0.f };
	SetVector4( pMaterial, "$sceneorigin", sceneOrigin );
	SetVector4( pMaterial, "$fullsize", fullSize );
	SetVector4( pMaterial, "$aosize", aoSize );
	SetInt( pMaterial, "$fullres", aoWidth == fullWidth && aoHeight == fullHeight );
	SetInt( pMaterial, "$restorescale", bRestoreScale );

	// Scene fog reconstruction. GTAO view depth d is -z_view, so the materials' projPos.z is P23 - P22 * d, and
	// clip = C * ( ndc.xy * d, d, 1 ) with clip.w = -P32 * d; world = inverse( P * V ) * C (homogeneous).
	const float clipZ[4] = { projection[2][3], -projection[2][2], 0.f, 0.f };
	SetVector4( pMaterial, "$fogclipz", clipZ );
	VMatrix inverseView;
	if ( MatrixInverseGeneral( view, inverseView ) )
	{
		const Vector eye = inverseView.GetTranslation();
		const float fogEye[4] = { eye.x, eye.y, eye.z, 0.f };
		SetVector4( pMaterial, "$fogeye", fogEye );
	}
	VMatrix inverseViewProjection;
	if ( MatrixInverseGeneral( projection * view, inverseViewProjection ) )
	{
		const float w = -projection[3][2];
		const VMatrix depthToClip( w, 0.f, 0.f, 0.f,
			0.f, w, 0.f, 0.f,
			0.f, 0.f, -projection[2][2], projection[2][3],
			0.f, 0.f, w, 0.f );
		const VMatrix toWorld = inverseViewProjection * depthToClip;
		static const char *const kRows[4] = { "$fogworld0", "$fogworld1", "$fogworld2", "$fogworld3" };
		for ( int i = 0; i < 4; ++i )
			SetVector4( pMaterial, kRows[i], toWorld[i] );
	}
}

// Compute materials dispatch from their dynamic state and skip the raster draw; the rectangle only drives the pass.
static void DrawCompute( IMatRenderContext *pRenderContext, IMaterial *pMaterial )
{
	pRenderContext->DrawScreenSpaceRectangle( pMaterial, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1 );
}

static void DispatchGtao( IMatRenderContextDX12 &context, const GtaoLayout &layout, GtaoConstantsDX12 &constants,
	bool reduced, int denoisePasses, const GtaoTemporalConstantsDX12 *temporal, ITexture *motion, int historyOut )
{
	const auto &scene = context.GetSceneTargets();
	const int msaa = scene.sampleCount > 1;
	const ComputeView depthSrvs[] = { Texture( scene.depth ) };
	ComputeView depthUavs[kGtaoDepthMipLevels];
	for ( uint32 mip = 0; mip < kGtaoDepthMipLevels; ++mip )
		depthUavs[mip] = Texture( s_GtaoDepth, mip );
	Dispatch( context, s_GtaoShaders[GtaoPrefilter + msaa], constants, layout.prefilter, depthSrvs, depthUavs );

	if ( reduced )
	{
		const auto full = MakeGtaoFullConstants( constants, layout.full );
		const ComputeView viewDepthUavs[] = { Texture( s_GtaoViewDepth ) };
		Dispatch( context, s_GtaoShaders[GtaoViewDepth + msaa], full, layout.viewDepth, depthSrvs, viewDepthUavs );
	}

	const ComputeView mainSrvs[] = { Texture( s_GtaoDepth, 0, kGtaoDepthMipLevels ) };
	const ComputeView mainUavs[] = { Texture( s_GtaoTerm0 ), Texture( s_GtaoEdges ) };
	Dispatch( context, s_GtaoShaders[GtaoMain], constants, layout.main, mainSrvs, mainUavs );

	ITexture *terms[] = { s_GtaoTerm0, s_GtaoTerm1 };
	for ( int i = 0; i < denoisePasses; ++i )
	{
		const bool final = i + 1 == denoisePasses;
		SetGtaoDenoiseFinal( constants, final );
		const ComputeView srvs[] = { Texture( terms[i & 1] ), Texture( s_GtaoEdges ) };
		const ComputeView uavs[] = { Texture( terms[( i & 1 ) ^ 1] ) };
		Dispatch( context, s_GtaoShaders[GtaoDenoise + final], constants, layout.denoise, srvs, uavs );
	}

	if ( temporal )
	{
		const int historyIn = historyOut ^ 1;
		const ComputeView srvs[] = { Texture( terms[denoisePasses & 1] ),
			Texture( reduced ? s_GtaoViewDepth : s_GtaoDepth, 0, 0 ), Texture( s_GtaoHistory[historyIn] ),
			Texture( s_GtaoHistoryDepth[historyIn] ), Texture( motion ) };
		const ComputeView uavs[] = { Texture( s_GtaoHistory[historyOut] ), Texture( s_GtaoHistoryDepth[historyOut] ) };
		Dispatch( context, s_GtaoShaders[GtaoTemporal], *temporal, layout.main, srvs, uavs );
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
	const auto createTarget = [&]( const char *name, ImageFormat format, bool mips = false ) {
		const uint32 textureFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_POINTSAMPLE;
		if ( s_pGtaoSystem )
		{
			const uint32 flags = RenderTargetDescDX12::AllowUAV | ( mips ? RenderTargetDescDX12::FullMipChain : 0u );
			return s_pGtaoSystem->CreateRenderTarget( { name, 1, 1, RT_SIZE_FULL_FRAME_BUFFER, format,
				MATERIAL_RT_DEPTH_NONE, textureFlags, 0, flags } );
		}
		return pMaterialSystem->CreateNamedRenderTargetTextureEx2( name, 1, 1, RT_SIZE_FULL_FRAME_BUFFER, format,
			MATERIAL_RT_DEPTH_NONE, textureFlags, 0 );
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

	bool computeReady;
	if ( s_pGtaoSystem )
	{
		computeReady = Load( *s_pGtaoSystem, s_GtaoShaders, kGtaoShaders );
	}
	else
	{
		s_Prefilter.m_pMaterial = CreateMaterial( pMaterialSystem, "dx12/gtao_prefilter", "DX12_GTAO", "$pass", 0 );
		s_ViewDepth.m_pMaterial = CreateMaterial( pMaterialSystem, "dx12/gtao_viewdepth", "DX12_GTAO", "$pass", 1 );
		s_Main.m_pMaterial = CreateMaterial( pMaterialSystem, "dx12/gtao_main", "DX12_GTAO", "$pass", 2 );
		for ( int i = 0; i < ARRAYSIZE( s_Denoise ); ++i )
			s_Denoise[i].m_pMaterial = CreateMaterial( pMaterialSystem, CFmtStr( "dx12/gtao_denoise_%d", i ),
				"DX12_GTAO", "$pass", 3 );
		s_Temporal.m_pMaterial = CreateMaterial( pMaterialSystem, "dx12/gtao_temporal", "DX12_GTAO", "$pass", 4 );
		computeReady = MaterialValid( s_Prefilter.m_pMaterial ) && MaterialValid( s_ViewDepth.m_pMaterial ) &&
			MaterialValid( s_Main.m_pMaterial ) && MaterialValid( s_Denoise[0].m_pMaterial ) &&
			MaterialValid( s_Denoise[1].m_pMaterial ) && MaterialValid( s_Denoise[2].m_pMaterial ) &&
			MaterialValid( s_Temporal.m_pMaterial );
	}
	s_Apply.m_pMaterial = CreateMaterial( pMaterialSystem, "dx12/gtao_apply", "DX12_GTAOApply", "$debugview", 0 );
	s_ApplyDebug.m_pMaterial = CreateMaterial( pMaterialSystem, "dx12/gtao_apply_debug", "DX12_GTAOApply", "$debugview", 1 );
	s_bMaterialsReady = computeReady && MaterialValid( s_Apply.m_pMaterial ) && MaterialValid( s_ApplyDebug.m_pMaterial );
}

void GTAODX12_Shutdown()
{
	Release( s_GtaoShaders );
	s_pGtaoSystem = nullptr;
	s_GtaoLayout = {};
	ReleaseMaterial( s_Prefilter );
	ReleaseMaterial( s_ViewDepth );
	ReleaseMaterial( s_Main );
	for ( int i = 0; i < ARRAYSIZE( s_Denoise ); ++i )
		ReleaseMaterial( s_Denoise[i] );
	ReleaseMaterial( s_Temporal );
	ReleaseMaterial( s_Apply );
	ReleaseMaterial( s_ApplyDebug );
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
	IMatRenderContextDX12 *native = nullptr;
	if ( s_pGtaoSystem )
	{
		native = s_pGtaoSystem->QueryRenderContext( pRenderContext, MATRENDERCONTEXT_DX12_INTERFACE_VERSION );
		Assert( native );
		if ( !native )
			return;
	}
	else
	{
		SetTexture( s_Prefilter.m_pMaterial, "$depthmips", s_GtaoDepth );
		SetTexture( s_ViewDepth.m_pMaterial, "$viewdepth", s_GtaoViewDepth );
		SetTexture( s_Main.m_pMaterial, "$depthmips", s_GtaoDepth );
		SetTexture( s_Main.m_pMaterial, "$aoout", s_GtaoTerm0 );
		SetTexture( s_Main.m_pMaterial, "$edges", s_GtaoEdges );
		for ( int i = 0; i < ARRAYSIZE( s_Denoise ); ++i )
		{
			SetTexture( s_Denoise[i].m_pMaterial, "$aoin", ( i & 1 ) ? s_GtaoTerm1 : s_GtaoTerm0 );
			SetTexture( s_Denoise[i].m_pMaterial, "$edges", s_GtaoEdges );
			SetTexture( s_Denoise[i].m_pMaterial, "$aoout", ( i & 1 ) ? s_GtaoTerm0 : s_GtaoTerm1 );
		}
		const int nHistoryIn = nHistoryOut ^ 1;
		SetTexture( s_Temporal.m_pMaterial, "$aoin", denoisePasses & 1 ? s_GtaoTerm1 : s_GtaoTerm0 );
		SetTexture( s_Temporal.m_pMaterial, "$viewdepth", scale < 1.f ? s_GtaoViewDepth : s_GtaoDepth );
		SetTexture( s_Temporal.m_pMaterial, "$historyin", s_GtaoHistory[nHistoryIn] );
		SetTexture( s_Temporal.m_pMaterial, "$historydepthin", s_GtaoHistoryDepth[nHistoryIn] );
		SetTexture( s_Temporal.m_pMaterial, "$historyout", s_GtaoHistory[nHistoryOut] );
		SetTexture( s_Temporal.m_pMaterial, "$historydepthout", s_GtaoHistoryDepth[nHistoryOut] );
		SetTexture( s_Temporal.m_pMaterial, "$motion", motion );
	}
	IMaterial *pApply = r_gtao_debug.GetBool() ? s_ApplyDebug.m_pMaterial : s_Apply.m_pMaterial;
	SetTexture( pApply, "$aoin", bTemporalAccumulation ? s_GtaoHistory[nHistoryOut] : ( denoisePasses & 1 ? s_GtaoTerm1 : s_GtaoTerm0 ) );
	SetTexture( pApply, "$viewdepth", s_GtaoViewDepth );
	SetTexture( pApply, "$depthmips", s_GtaoDepth );

	const GtaoProjection proj = { projection[0][0], projection[1][1], projection[0][2], projection[1][2],
		projection[2][2], projection[2][3], projectionDepth };
	auto constants = MakeGtaoConstants( s_GtaoLayout, proj, radius, power, noiseIndex, slices, steps,
		viewportX, viewportY, viewModelDepth );
	GtaoTemporalConstantsDX12 temporal;
	if ( bTemporalAccumulation )
		temporal = MakeGtaoTemporalConstants( s_GtaoLayout, constants, previousWorldToClip[0], clipToWorld[0],
			s_bTemporalValid, bMotion, historyWeight );

	if ( native )
	{
		DispatchGtao( *native, s_GtaoLayout, constants, scale < 1.f, denoisePasses,
			bTemporalAccumulation ? &temporal : nullptr, motion, nHistoryOut );
		ITexture *ao = bTemporalAccumulation ? static_cast<ITexture *>( s_GtaoHistory[nHistoryOut] ) :
			( denoisePasses & 1 ? static_cast<ITexture *>( s_GtaoTerm1 ) : static_cast<ITexture *>( s_GtaoTerm0 ) );
		native->SetForwardInputs( { ao, aoWidth, aoHeight, denoisePasses == 0, constants.viewModelDepth[3] != 0.f } );
	}
	else
	{
		SetGtaoConstants( s_Prefilter.m_pMaterial, constants );
		SetGtaoConstants( s_ViewDepth.m_pMaterial, MakeGtaoFullConstants( constants, full ) );
		SetGtaoConstants( s_Main.m_pMaterial, constants );
		for ( int i = 0; i < denoisePasses; ++i )
		{
			SetGtaoDenoiseFinal( constants, i + 1 == denoisePasses );
			SetGtaoConstants( s_Denoise[i].m_pMaterial, constants );
		}
		if ( bTemporalAccumulation )
		{
			SetGtaoDenoiseFinal( constants, denoisePasses > 0 );
			SetGtaoConstants( s_Temporal.m_pMaterial, constants );
			SetGtaoTemporalConstants( s_Temporal.m_pMaterial, temporal );
		}
	}
	SetGtaoApplyConstants( pApply, aoWidth, aoHeight, fullWidth, fullHeight, denoisePasses == 0, viewportX, viewportY, view, projection );

	if ( !native )
	{
		DrawCompute( pRenderContext, s_Prefilter.m_pMaterial );
		if ( scale < 1.f )
			DrawCompute( pRenderContext, s_ViewDepth.m_pMaterial );
		DrawCompute( pRenderContext, s_Main.m_pMaterial );
		for ( int i = 0; i < denoisePasses; ++i )
			DrawCompute( pRenderContext, s_Denoise[i].m_pMaterial );
		if ( bTemporalAccumulation )
			DrawCompute( pRenderContext, s_Temporal.m_pMaterial );
	}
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
	IMaterial *pApply = r_gtao_debug.GetBool() ? s_ApplyDebug.m_pMaterial : s_Apply.m_pMaterial;
	pRenderContext->DrawScreenSpaceRectangle( pApply, 0, 0, s_nApplyWidth, s_nApplyHeight, 0, 0, s_nApplyWidth - 1, s_nApplyHeight - 1, s_nApplyWidth, s_nApplyHeight );
	s_nAppliedFrame = gpGlobals->framecount;
}

int GTAODX12_Status()
{
	return GTAODX12_Enabled() ? 1 : 0;
}
