//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Client-owned temporal AA, SDK inputs, and the Neural Rendering pass chain.
//
//===========================================================================//
#include "cbase.h"
#include "upscaler_dx12.h"
#include "motionvectors_dx12.h"
#include "framegen_dx12.h"
#include "screenspace_dx12.h"
#include "scene_passes_dx12.h"
#include "postprocess_dx12.h"
#include "igamesystem.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/MaterialSystemUtil.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "shaderapi/ishaderapi.h"
#include "tier1/interface.h"
#include "tier1/KeyValues.h"
#include "tier1/fmtstr.h"
#include "shaderapi/upscalermaterial_dx12.h"
#include "shaderapi/upscaler_provider_dx12.h"
#include "../../materialsystem/mod_impl/imatgpu_dx12.h"
#include "../../thirdparty/smaa/AreaTex.h"
#include "../../thirdparty/smaa/SearchTex.h"
#include "renderparm.h"
#include "view_shared.h"
#ifdef L4D2
#include "l4d2/effects/terror_depth_of_field.h"
#endif

#include <math.h>
#include <initializer_list>

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

static bool s_bDX12 = false;
static IShaderAPI *s_pShaderAPI = nullptr;
// History gap: the next dispatch must carry reset (level load, cvar/mode change, view or frame discontinuity).
static bool s_bResetPending = true;
static bool s_bLastFrameEligible = false;
static bool s_bFrameLatched = false;
static bool s_bRayReconstructionView = false;
static Vector s_vecLastOrigin( 0, 0, 0 );
static bool s_bHaveLastOrigin = false;
static int s_nLastWidth = 0, s_nLastHeight = 0, s_nLastStatus = 0, s_nLastNrStatus = 0;
// A scaled dispatch reported no provider / feature creation failure / replay error: render native until the
// mode or the scale changes (a scaled feature that cannot exist must not be recreated every other frame).
static bool s_bScaleFailed = false;

void UpscalerDX12_ReconcileMSAA()
{
	// Looked up per call: a ConVarRef cached before the engine registers mat_antialias stays invalid.
	ConVarRef mat_antialias( "mat_antialias", true );
	if ( mat_antialias.IsValid() && mat_antialias.GetInt() != 0 )
	{
		mat_antialias.SetValue( 0 );
		Msg( "r_upscaler: temporal AA / frame generation replaces MSAA; mat_antialias set to 0\n" );
	}
}

static void OnUpscalerChanged( IConVar *pVar, const char *pOldValue, float flOldValue )
{
	s_bResetPending = true;
	s_bScaleFailed = false;
	ConVarRef var( pVar );
	if ( s_bDX12 && var.GetInt() != 0 )
		UpscalerDX12_ReconcileMSAA();
}

ConVar r_upscaler( "r_upscaler", "1", FCVAR_ARCHIVE,
	"DX12 temporal AA / upscaler: 0 off, 1 auto (DLSS / FSR / XeSS), 2 DLSS, 3 FSR (FSR 4 on AMD is untested), 4 XeSS, 5 SMAA T2x (native only), 6 Lightweight TAAU, 7 DLSS Ray Reconstruction (raw SSR; falls back to DLSS SR)",
	true, 0, true, 7, OnUpscalerChanged );

static void OnUpscalerScaleChanged( IConVar *pVar, const char *pOldValue, float flOldValue );

static void OnUpscalerLodBiasChanged( IConVar *pVar, const char *pOldValue, float flOldValue )
{
	s_bResetPending = true;
}

ConVar r_upscaler_lod_bias( "r_upscaler_lod_bias", "-1", FCVAR_ARCHIVE,
	"DX12 temporal texture mip LOD bias: -1 auto when r_upscaler_lod_bias_auto is 1; explicit range -2..0",
	true, -2.f, true, 0.f, OnUpscalerLodBiasChanged );

ConVar r_upscaler_lod_bias_auto( "r_upscaler_lod_bias_auto", "1", FCVAR_ARCHIVE,
	"DX12 temporal texture mip LOD bias: 1 uses provider/scale auto (-1 at native, -2 at half scale), 0 honors r_upscaler_lod_bias",
	true, 0, true, 1, OnUpscalerLodBiasChanged );

static void OnUpscalerScaleChanged( IConVar *pVar, const char *pOldValue, float flOldValue )
{
	s_bResetPending = true;
	s_bScaleFailed = false;
}
// Rendering below native resolution is the main lever on older GPUs: every pixel-bound pass (world shading, SSR,
// GTAO, volumetrics, post) shrinks with the render area. The upscaler reconstructs the unscaled frame.
ConVar r_upscaler_scale( "r_upscaler_scale", "1", FCVAR_ARCHIVE,
	"DX12 temporal upscaler render scale per axis: 1 native-resolution AA, 0.77 ultra quality, 0.667 quality, 0.58 balanced, 0.5 performance (ignored by SMAA T2x)",
	true, 0.5f, true, 1.f, OnUpscalerScaleChanged );


// DLSS-NR (NVIDIA neural rendering, nvngx_dlssnr.dll) runs after the temporal AA, before the HUD. Layers chain: the
// temporal-AA frame -> NR -> NR output -> NR -> ... -> final image. Model tuning rebuilds every layer's feature.
static ConVar r_dlss_nr_layers( "r_dlss_nr_layers", "0", FCVAR_ARCHIVE,
	"DLSS-NR layers after the temporal AA (0 off); each layer is fed the previous layer's output and costs a full model pass",
	true, 0, true, DX12_NR_MAX_LAYERS );
static ConVar r_dlss_nr_preset( "r_dlss_nr_preset", "0", FCVAR_ARCHIVE, "DLSS-NR model preset: 0 default, 1-3 model presets", true, 0, true, 3 );
static ConVar r_dlss_nr_style( "r_dlss_nr_style", "0", FCVAR_ARCHIVE, "DLSS-NR style: 0 standard, 1 natural, 2 cinematic", true, 0, true, 2 );
static ConVar r_dlss_nr_intensity( "r_dlss_nr_intensity", "0.5", FCVAR_ARCHIVE, "DLSS-NR model intensity", true, 0, true, 2 );
static ConVar r_dlss_nr_local_structure( "r_dlss_nr_local_structure", "1", FCVAR_ARCHIVE, "DLSS-NR local structure strength", true, 0, true, 2 );
static ConVar r_dlss_nr_local_tone( "r_dlss_nr_local_tone", "0.2", FCVAR_ARCHIVE, "DLSS-NR local tone strength", true, 0, true, 2 );
static ConVar r_dlss_nr_skin_structure( "r_dlss_nr_skin_structure", "0.5", FCVAR_ARCHIVE, "DLSS-NR skin structure strength; -1 follows local structure", true, -1, true, 2 );
static ConVar r_dlss_nr_auto_mask( "r_dlss_nr_auto_mask", "1", FCVAR_ARCHIVE, "DLSS-NR automatic skin mask", true, 0, true, 1 );
static ConVar r_dlss_nr_ui_correction( "r_dlss_nr_ui_correction", "1", FCVAR_ARCHIVE, "DLSS-NR UI correction (the model's default; no UI layer is supplied)", true, 0, true, 1 );
static ConVar r_dlss_nr_white_point( "r_dlss_nr_white_point", "1", FCVAR_ARCHIVE,
	"DLSS-NR paper white: the scene value shown to the model as display white; higher treats highlights as less extreme", true, 0.01f, true, 64 );
static ConVar r_dlss_nr_transfer_strength( "r_dlss_nr_transfer_strength", "1", FCVAR_ARCHIVE,
	"DLSS-NR detail strength: how much of the model's answer reaches the frame; above 1 amplifies its luminance edit", true, 0, true, 2 );
static ConVar r_dlss_nr_colour_strength( "r_dlss_nr_colour_strength", "1", FCVAR_ARCHIVE,
	"DLSS-NR colour strength: 0 keeps the frame's hue, 1 takes the model's colour, above 1 over-saturates", true, 0, true, 4 );
static ConVar r_dlss_nr_max_ratio( "r_dlss_nr_max_ratio", "2", FCVAR_ARCHIVE, "DLSS-NR highlight guard: the most a pixel may be brightened or darkened by", true, 1, true, 8 );
static ConVar r_dlss_nr_reversible_mode( "r_dlss_nr_reversible_mode", "0", FCVAR_ARCHIVE,
	"DLSS-NR proxy curve: 0 soft knee, 1 neutral composed, 2 neutral replace, 3 hybrid composed, 4 hybrid replace", true, 0, true, 4 );
static ConVar r_dlss_nr_apply_model( "r_dlss_nr_apply_model", "1", FCVAR_ARCHIVE, "DLSS-NR: 0 runs the model but shows each layer's input (A/B)", true, 0, true, 1 );
static ConVar r_dlss_nr_debug_view( "r_dlss_nr_debug_view", "0", 0, "DLSS-NR debug view: 0 off, 1 model input proxy, 2 model answer, 3 amplified edit", true, 0, true, 3 );
static ConVar r_dlss_nr_compare( "r_dlss_nr_compare", "0", 0, "DLSS-NR comparison per layer: 0 off, 1 side by side, 2 wipe", true, 0, true, 2 );
static ConVar r_dlss_nr_compare_split( "r_dlss_nr_compare_split", "0.5", 0, "DLSS-NR wipe position", true, 0, true, 1 );
static ConVar r_dlss_nr_compare_zoom( "r_dlss_nr_compare_zoom", "1", 0, "DLSS-NR side by side: 1 fits the frame, 2 fills each half", true, 1, true, 2 );
static ConVar r_dlss_nr_compare_swap( "r_dlss_nr_compare_swap", "0", 0, "DLSS-NR comparison: put the edited frame on the other side", true, 0, true, 1 );

static void SubmitNrConfig( IMatRenderContext *pRenderContext )
{
	const int nConfig = ( r_dlss_nr_layers.GetInt() << DX12_NR_CONFIG_LAYERS_SHIFT ) |
		( r_dlss_nr_preset.GetInt() << DX12_NR_CONFIG_PRESET_SHIFT ) |
		( r_dlss_nr_style.GetInt() << DX12_NR_CONFIG_STYLE_SHIFT ) |
		( r_dlss_nr_auto_mask.GetBool() ? DX12_NR_CONFIG_AUTO_MASK : 0 ) |
		( r_dlss_nr_ui_correction.GetBool() ? DX12_NR_CONFIG_UI_CORRECTION : 0 );
	pRenderContext->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_NR_INTENSITY, r_dlss_nr_intensity.GetFloat() );
	pRenderContext->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_NR_LOCAL_STRUCTURE, r_dlss_nr_local_structure.GetFloat() );
	pRenderContext->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_NR_LOCAL_TONE, r_dlss_nr_local_tone.GetFloat() );
	pRenderContext->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_NR_SKIN_STRUCTURE, r_dlss_nr_skin_structure.GetFloat() );
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_NR_CONFIG, nConfig );
}

namespace
{
namespace Pass = UpscaleMaterialsDX12;
namespace SDK = UpscalerProviderDX12;
constexpr uint32 kShaderRead = SDK::ShaderReadState;
constexpr uint32 kUav = SDK::UnorderedAccessState;
constexpr ImageFormat kHdr = IMAGE_FORMAT_RGBA16161616F;

IMaterialSystemDX12 *s_pGpu;
const SDK::EntryPoints *s_pCommands;
struct MaterialPass
{
	CMaterialReference material;
	unsigned input[ARRAYSIZE( Pass::kInputVars )]{}, output[ARRAYSIZE( Pass::kOutputVars )]{};
	unsigned constants[ARRAYSIZE( Pass::kConstantVars )]{};
} s_Passes[Pass::Count];

enum Target
{
	Resolve, Edges, Weights, Spatial, History0, History1, DepthClone, VelocityClone,
	RrDiffuse, RrSpecular, RrNormal, RrHit, NrDepth, NrVelocity, NrDown, NrProxy, NrAnswer, NrDelta, NrOut0, NrOut1, TargetCount
};
CTextureReference s_Targets[TargetCount], s_AreaLut, s_SearchLut;
Vector s_RasterJitter;
int s_FrameMode, s_PriorMode, s_LastDispatchFrame = -1, s_LastNrCurve = -1;
uint32 s_JitterIndex, s_WriteHistory;
double s_LastDispatchTime;

void CreateMaterials( IMaterialSystem &system )
{
	for ( int i = 0; i < Pass::Count; ++i )
	{
		auto *params = new KeyValues( "DX12_Upscale" );
		params->SetInt( "$pass", i );
		auto &pass = s_Passes[i];
		auto *material = system.CreateMaterial( CFmtStr( "dx12/%s", Pass::kLayouts[i].logical ), params );
		pass.material.Init( material );
		if ( material ) material->DecrementReferenceCount();
	}
}

void CreateTargets()
{
	struct Desc { const char *name; ImageFormat format; RenderTargetSizeMode_t size; };
	static constexpr Desc desc[TargetCount] = {
		{ "_rt_Upscale", kHdr, RT_SIZE_FULL_FRAME_BUFFER }, { "_rt_SMAAEdges", IMAGE_FORMAT_RGBA8888, RT_SIZE_FULL_FRAME_BUFFER },
		{ "_rt_SMAAWeights", IMAGE_FORMAT_RGBA8888, RT_SIZE_FULL_FRAME_BUFFER }, { "_rt_SMAASpatial", kHdr, RT_SIZE_FULL_FRAME_BUFFER },
		{ "_rt_UpscaleHistory0", kHdr, RT_SIZE_FULL_FRAME_BUFFER }, { "_rt_UpscaleHistory1", kHdr, RT_SIZE_FULL_FRAME_BUFFER },
		{ "_rt_UpscaleDepth", IMAGE_FORMAT_R32F, RT_SIZE_FULL_FRAME_BUFFER }, { "_rt_UpscaleRRVelocity", IMAGE_FORMAT_RG1616F, RT_SIZE_FULL_FRAME_BUFFER },
		{ "_rt_UpscaleRRDiffuse", kHdr, RT_SIZE_FULL_FRAME_BUFFER }, { "_rt_UpscaleRRSpecular", kHdr, RT_SIZE_FULL_FRAME_BUFFER }, { "_rt_UpscaleRRNormalRoughness", kHdr, RT_SIZE_FULL_FRAME_BUFFER },
		{ "_rt_UpscaleRRHitDistance", IMAGE_FORMAT_R32F, RT_SIZE_FULL_FRAME_BUFFER }, { "_rt_UpscaleNRDepth", IMAGE_FORMAT_R32F, RT_SIZE_HDR },
		{ "_rt_UpscaleNRVelocity", IMAGE_FORMAT_RG1616F, RT_SIZE_HDR }, { "_rt_UpscaleNRDown", kHdr, RT_SIZE_HDR }, { "_rt_UpscaleNRProxy", kHdr, RT_SIZE_HDR },
		{ "_rt_UpscaleNRAnswer", kHdr, RT_SIZE_HDR }, { "_rt_UpscaleNRDelta", kHdr, RT_SIZE_HDR },
		{ "_rt_UpscaleNROutput0", kHdr, RT_SIZE_FULL_FRAME_BUFFER }, { "_rt_UpscaleNROutput1", kHdr, RT_SIZE_FULL_FRAME_BUFFER }
	};
	for ( int i = 0; i < TargetCount; ++i )
		s_Targets[i].Init( s_pGpu->CreateRenderTarget( { desc[i].name, 1, 1, desc[i].size, desc[i].format,
			MATERIAL_RT_DEPTH_NONE, TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT, CREATERENDERTARGETFLAGS_TEMP,
			RenderTargetDescDX12::AllowUAV } ) );
}

void CreateLuts( IMaterialSystem &system )
{
	// The normal upload path copies these bytes. SMAA uses rg from the area LUT and r from the search LUT.
	CUtlVector<byte> area;
	area.SetCount( AREATEX_WIDTH * AREATEX_HEIGHT * 4 );
	for ( int i = 0; i < AREATEX_WIDTH * AREATEX_HEIGHT; ++i )
	{
		area[4 * i] = areaTexBytes[2 * i];
		area[4 * i + 1] = areaTexBytes[2 * i + 1];
		area[4 * i + 2] = area[4 * i + 3] = 0;
	}
	const auto upload = [&]( CTextureReference &ref, const char *name, int w, int h, ImageFormat fmt, int size, byte *data )
	{
		ITexture *texture = system.CreateNamedTextureFromBitsEx( name, TEXTURE_GROUP_OTHER, w, h, 1, fmt, size, data,
			TEXTUREFLAGS_SINGLECOPY | TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT );
		ref.Init( texture );
		if ( texture ) texture->DecrementReferenceCount();
	};
	upload( s_AreaLut, "dx12/smaa_area", AREATEX_WIDTH, AREATEX_HEIGHT, IMAGE_FORMAT_RGBA8888, area.Count(), area.Base() );
	upload( s_SearchLut, "dx12/smaa_search", SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, IMAGE_FORMAT_R8,
		sizeof( searchTexBytes ), const_cast<byte *>( searchTexBytes ) );
}

bool RunPass( IMatRenderContextDX12 &context, Pass::Pass which, uint32 w, uint32 h,
	std::initializer_list<ITexture *> inputs, std::initializer_list<ITexture *> outputs, const float ( &constants )[4][4] )
{
	auto &pass = s_Passes[which];
	if ( !pass.material.IsValid() || pass.material->IsErrorMaterial() )
		return false;
	Assert( inputs.size() == static_cast<size_t>( Pass::kLayouts[which].inputs ) &&
		outputs.size() == static_cast<size_t>( Pass::kLayouts[which].outputs ) );
	for ( auto *texture : inputs )
		if ( !texture || texture->IsError() ) return false;
	for ( auto *texture : outputs )
		if ( !texture || texture->IsError() ) return false;
	int i = 0;
	for ( auto *texture : inputs )
	{
		pass.material->FindVarFast( Pass::kInputVars[i], &pass.input[i] )->SetTextureValue( texture );
		++i;
	}
	i = 0;
	for ( auto *texture : outputs )
	{
		pass.material->FindVarFast( Pass::kOutputVars[i], &pass.output[i] )->SetTextureValue( texture );
		++i;
	}
	for ( i = 0; i < Pass::kLayouts[which].constants; ++i )
		pass.material->FindVarFast( Pass::kConstantVars[i], &pass.constants[i] )->SetVecValue( constants[i], 4 );
	context.Dispatch( pass.material, ( w + 7 ) / 8, ( h + 7 ) / 8, 1 );
	return true;
}

void CopyToScene( IMatRenderContext &context, ITexture *source, uint32 w, uint32 h )
{
	Rect_t rect{ 0, 0, int( w ), int( h ) };
	context.CopyTextureToRenderTargetEx( 0, source, &rect, &rect );
}

int ResolveMode( int mode, int caps )
{
	if ( mode == 1 )
	{
		if ( caps & DX12_UPSCALE_CAP_DLSS ) return 2;
		if ( caps & DX12_UPSCALE_CAP_AUTO_XESS ) return 4;
		if ( caps & DX12_UPSCALE_CAP_FSR ) return 3;
		return 0;
	}
	if ( mode == 7 && !( caps & DX12_UPSCALE_CAP_RR ) ) return 2;
	return mode;
}

float RadicalInverse( uint32 index, uint32 base )
{
	float fraction = 1.f, value = 0.f;
	for ( ; index; index /= base )
	{
		fraction /= float( base );
		value += fraction * float( index % base );
	}
	return value;
}

void SampleJitter( int mode, const CViewSetup &view )
{
	const uint32 index = s_JitterIndex++;
	const bool haveHistory = s_PriorMode == mode && s_LastDispatchFrame + 1 == gpGlobals->framecount;
	if ( haveHistory && mode == 5 )
	{
		const float phase = ( index & 1 ) ? -.25f : .25f;
		s_RasterJitter.Init( phase, phase, 0.f );
		return;
	}
	uint32 phases = 8;
	if ( haveHistory )
	{
		if ( mode == 2 || mode == 6 || mode == 7 ) phases = 32;
		if ( mode == 3 )
		{
			const float ratio = float( view.m_nUnscaledWidth ) / float( view.width );
			phases = Max( 8u, static_cast<uint32>( 8.f * ratio * ratio ) );
		}
	}
	const uint32 phase = index % phases + 1;
	s_RasterJitter.Init( RadicalInverse( phase, 2 ) - .5f, RadicalInverse( phase, 3 ) - .5f, 0.f );
}

bool RunNativeAA( IMatRenderContextDX12 &context, const SceneTargets &scene, ITexture *motion, ITexture *output,
	const SDK::Temporal &frame, bool inverted, bool taau )
{
	const uint32 w = frame.width, h = frame.height;
	const float subsample = frame.jitter[0] > 0.f ? 2.f : frame.jitter[0] < 0.f ? 1.f : 0.f;
	const float constants[4][4] = {
		{ 1.f / w, 1.f / h, float( w ), float( h ) },
		{ frame.jitter[0], frame.jitter[1], frame.cameraNear, frame.cameraFar },
		{ float( frame.reset ), subsample, float( inverted ), float( frame.renderWidth ) },
		{ float( frame.renderHeight ) }
	};
	ITexture *read = s_Targets[History0 + ( s_WriteHistory ^ 1u )], *write = s_Targets[History0 + s_WriteHistory];
	if ( taau )
		return RunPass( context, Pass::Taau, w, h, { scene.color, read, motion, scene.depth }, { output, write }, constants );
	return RunPass( context, Pass::SmaaEdges, w, h, { scene.color }, { s_Targets[Edges] }, constants ) &&
		RunPass( context, Pass::SmaaWeights, w, h, { s_Targets[Edges], s_AreaLut, s_SearchLut }, { s_Targets[Weights] }, constants ) &&
		RunPass( context, Pass::SmaaNeighborhood, w, h, { scene.color, s_Targets[Weights] }, { s_Targets[Spatial] }, constants ) &&
		RunPass( context, Pass::SmaaTemporal, w, h, { s_Targets[Spatial], read, motion }, { output, write }, constants );
}

bool RunAligned( IMatRenderContextDX12 &context, Pass::Pass pass, ITexture *source, ITexture *output,
	uint32 w, uint32 h, const SDK::Temporal &frame, bool align )
{
	const float constants[4][4] = {
		{ float( w ), float( h ), float( frame.renderWidth ), float( frame.renderHeight ) },
		{ align ? frame.jitter[0] : 0.f, align ? frame.jitter[1] : 0.f }
	};
	return RunPass( context, pass, w, h, { source }, { output }, constants );
}

bool RunRrGuides( IMatRenderContextDX12 &context, const SceneTargets &scene, SDK::Temporal &frame,
	const VMatrix &view, VMatrix proj, bool inverted )
{
	const uint32 w = frame.renderWidth, h = frame.renderHeight;
	const float dx = 1.f / w, dy = 1.f / h;
	for ( int col = 0; col < 4; ++col )
	{
		proj[0][col] += dx * proj[3][col];
		proj[1][col] -= dy * proj[3][col];
		for ( int row = 0; row < 4; ++row )
		{
			frame.worldToView[col * 4 + row] = view[row][col];
			frame.viewToClip[col * 4 + row] = proj[row][col];
		}
	}
	const float x = ( 1.f - dx + 2.f * dx * frame.jitter[0] - proj[0][2] ) / proj[0][0];
	const float y = ( dy - 1.f - 2.f * dy * frame.jitter[1] - proj[1][2] ) / proj[1][1];
	float constants[4][4] = { { float( w ), float( h ), 0.f, inverted ? 0.f : 1.f } };
	for ( int axis = 0; axis < 3; ++axis )
	{
		constants[1][axis] = -2.f * dx / proj[0][0] * view[0][axis];
		constants[2][axis] = 2.f * dy / proj[1][1] * view[1][axis];
		constants[3][axis] = x * view[0][axis] + y * view[1][axis] + view[2][axis];
	}
	const auto &guides = SceneDX12_GetGBufferTargets();
	return RunPass( context, Pass::RrGuides, w, h,
		{ guides.albedo, guides.normal, guides.specular, scene.depth, scene.depth },
		{ s_Targets[RrDiffuse], s_Targets[RrSpecular], s_Targets[RrNormal], s_Targets[RrHit] }, constants );
}

void RunNeural( IMatRenderContext &context, IMatRenderContextDX12 &native, const SceneTargets &scene, ITexture *motion,
	const SDK::Temporal &frame, bool inverted, bool haveModel )
{
	const int curve = r_dlss_nr_reversible_mode.GetInt();
	const int debug = r_dlss_nr_debug_view.GetInt();
	const uint32 w = frame.width, h = frame.height;
	const uint32 nrW = Max<uint32>( 1, w / SDK::NrDownsample ), nrH = Max<uint32>( 1, h / SDK::NrDownsample );
	const bool scaled = w != frame.renderWidth || h != frame.renderHeight;
	ITexture *depth = s_Targets[NrDepth], *input = scene.color;
	if ( haveModel )
	{
		const float guideConstants[4][4] = {
			{ float( nrW ), float( nrH ), float( w ), float( h ) },
			{ 0, 0, 0, 0 }
		};
		if ( !RunPass( native, Pass::Depth, nrW, nrH, { scene.depth }, { depth }, guideConstants ) )
			return;
		if ( scaled )
		{
			if ( !RunPass( native, Pass::Motion, nrW, nrH, { motion }, { s_Targets[NrVelocity] }, guideConstants ) )
				return;
			motion = s_Targets[NrVelocity];
		}
	}
	const float constants[4][4] = {
		{ float( nrW ), float( nrH ), r_dlss_nr_white_point.GetFloat(), float( curve ) },
		{ r_dlss_nr_transfer_strength.GetFloat(), r_dlss_nr_colour_strength.GetFloat(), r_dlss_nr_max_ratio.GetFloat(),
			float( r_dlss_nr_apply_model.GetBool() ) },
		{ float( debug ), float( r_dlss_nr_compare.GetInt() ), r_dlss_nr_compare_split.GetFloat(),
			r_dlss_nr_compare_zoom.GetFloat() },
		{ float( r_dlss_nr_compare_swap.GetBool() ) }
	};
	const float downConstants[4][4] = { { float( nrW ), float( nrH ), float( w ), float( h ) } };
	const float addConstants[4][4] = { { float( w ), float( h ), float( nrW ), float( nrH ) } };
	if ( !RunPass( native, Pass::NrDownsample, nrW, nrH, { input }, { s_Targets[NrDown] }, downConstants ) )
		return;
	if ( !RunPass( native, Pass::NrEncode, nrW, nrH, { s_Targets[NrDown] }, { s_Targets[NrProxy] }, constants ) )
		return;
	ITexture *answer = haveModel ? static_cast<ITexture *>( s_Targets[NrAnswer] ) : s_Targets[NrProxy];
	const SDK::Neural payload{ 0, nrW, nrH, inverted, frame.reset || s_LastNrCurve != curve };
	if ( haveModel )
	{
		const ExternalTextureDX12 resources[SDK::NrTextureCount] = {
			{ s_Targets[NrProxy], kShaderRead }, { depth, kShaderRead }, { motion, kShaderRead }, { answer, kUav },
		};
		native.ExternalCommand( s_pCommands->neural, resources, ARRAYSIZE( resources ), &payload, sizeof( payload ) );
	}
	if ( !RunPass( native, Pass::NrDelta, nrW, nrH, { answer, s_Targets[NrDown] }, { s_Targets[NrDelta] }, constants ) )
		return;
	for ( uint32 i = 0, layers = haveModel ? r_dlss_nr_layers.GetInt() : 1; i < layers; ++i )
	{
		ITexture *output = s_Targets[NrOut0 + ( i & 1 )];
		if ( !RunPass( native, Pass::NrAdd, w, h, { input, s_Targets[NrDelta] }, { output }, addConstants ) )
			return;
		input = output;
		if ( i + 1 < layers && haveModel )
		{
			// The first layer owns D; later layers intentionally skip encode/model/compose.
		}
	}
	CopyToScene( context, input, w, h );
	s_LastNrCurve = curve;
}
}
class CUpscalerDX12GameSystem : public CAutoGameSystem
{
public:
	CUpscalerDX12GameSystem() : CAutoGameSystem( "CUpscalerDX12GameSystem" ) {}
	virtual void LevelInitPostEntity() { s_bResetPending = true; s_bHaveLastOrigin = false; }
	virtual void LevelShutdownPostEntity() { s_bResetPending = true; s_bHaveLastOrigin = false; }
};
static CUpscalerDX12GameSystem s_UpscalerDX12GameSystem;

void UpscalerDX12_Init( IMaterialSystem *system, IMaterialSystemHardwareConfig *pHardwareConfig )
{
	const char *shaderDLL = pHardwareConfig ? pHardwareConfig->GetShaderDLLName() : nullptr;
	s_bDX12 = shaderDLL && !V_stricmp( shaderDLL, "stdshader_dx12" );
	s_bResetPending = true;
	s_bHaveLastOrigin = false;
	if ( !s_bDX12 )
		return;
	CreateInterfaceFn factory = Sys_GetFactory( "shaderapidx12" );
	s_pShaderAPI = factory ? static_cast<IShaderAPI *>( factory( SHADERAPI_INTERFACE_VERSION, nullptr ) ) : nullptr;
	s_pCommands = factory ? static_cast<SDK::EntryPoints *>( factory( UPSCALER_PROVIDER_DX12_INTERFACE_VERSION, nullptr ) ) : nullptr;
	s_pGpu = static_cast<IMaterialSystemDX12 *>( system->QueryInterface( MATERIALSYSTEM_DX12_INTERFACE_VERSION ) );
	if ( s_pGpu )
	{
		CreateTargets();
		CreateMaterials( *system );
		CreateLuts( *system );
	}
	if ( r_upscaler.GetInt() != 0 )
		UpscalerDX12_ReconcileMSAA();
}

void UpscalerDX12_Shutdown()
{
	for ( auto &pass : s_Passes )
		pass.material.Shutdown();
	for ( auto &target : s_Targets )
		target.Shutdown();
	s_AreaLut.Shutdown();
	s_SearchLut.Shutdown();
	s_bDX12 = false;
	s_pShaderAPI = nullptr;
	s_pGpu = nullptr;
	s_pCommands = nullptr;
	s_bResetPending = true;
	s_bFrameLatched = s_bLastFrameEligible = s_bHaveLastOrigin = false;
	s_LastDispatchFrame = s_LastNrCurve = -1;
	s_JitterIndex = s_WriteHistory = 0;
	s_LastDispatchTime = 0;
}

bool UpscalerDX12_Enabled()
{
	return s_bDX12 && r_upscaler.GetInt() != 0 && MotionVectorsDX12_RenderTarget() != nullptr;
}

bool UpscalerDX12_RequiresMotionVectors()
{
	// NR is dispatched only as part of this latched temporal-AA dispatch.
	return s_bFrameLatched;
}

bool UpscalerDX12_RayReconstructionView()
{
	return s_bFrameLatched && s_bRayReconstructionView;
}
bool UpscalerDX12_RayReconstructionView( int width, int height )
{
	return UpscalerDX12_RayReconstructionView() && width == s_nLastWidth && height == s_nLastHeight;
}
void UpscalerDX12_RasterJitter( float &x, float &y )
{
	x = s_bFrameLatched ? s_RasterJitter.x : 0.f;
	y = s_bFrameLatched ? s_RasterJitter.y : 0.f;
}

static float UpscalerDX12_ViewLodBias( const CViewSetup &view )
{
	if ( !r_upscaler_lod_bias_auto.GetBool() )
		return r_upscaler_lod_bias.GetFloat();
	if ( r_upscaler.GetInt() == 5 )
		return -0.5f;
	const float flScale = view.x == 0 && view.width > 0 && view.m_nUnscaledWidth > 0
		? MIN( 1.f, float( view.width ) / float( view.m_nUnscaledWidth ) ) : 1.f;
	return Clamp( log2f( flScale ) - 1.f, -2.f, 0.f );
}

void UpscalerDX12_BeginFrame( IMatRenderContext *pRenderContext, bool bMainTemporalViewEligible, const CViewSetup &view )
{
	s_bFrameLatched = false;
	if ( !s_bDX12 || !pRenderContext )
		return;
	if ( !UpscalerDX12_Enabled() )
	{
		// Mode 0 disarms the backend for every draw of this view; the target-less case never dispatches.
		pRenderContext->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_LOD_BIAS, 0.f );
		pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_UPSCALE_MODE, 0 );
		s_bLastFrameEligible = false;
		s_bResetPending = true;
		return;
	}
	if ( bMainTemporalViewEligible != s_bLastFrameEligible || view.width != s_nLastWidth || view.height != s_nLastHeight )
		s_bResetPending = true;
	s_bLastFrameEligible = bMainTemporalViewEligible;
	s_nLastWidth = view.width; s_nLastHeight = view.height;
	s_bFrameLatched = bMainTemporalViewEligible;
	// Submit before the mode arms the provider and before any material draw; the backend changes
	// sampler cache keys only when this value actually changes.
	pRenderContext->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_LOD_BIAS,
		bMainTemporalViewEligible ? UpscalerDX12_ViewLodBias( view ) : 0.f );
	int mode = bMainTemporalViewEligible ? r_upscaler.GetInt() : 0;
	// RR guides and the traced hit positions cover the render rectangle at (0, 0).
	if ( mode == 7 && ( !ScreenSpaceDX12_Available() || view.x != 0 || view.y != 0 ) )
		mode = 2;
#ifdef L4D2
	// L4D2 DoF operates on render-resolution world depth before drawing the sharp viewmodel.
	// Without a DoF guide, blurred input must not be passed to RR.
	if ( mode == 7 && Terror_IsDepthOfFieldEnabled( &view ) ) mode = 2;
#endif
	const int caps = UpscalerDX12_Capabilities();
	s_FrameMode = ResolveMode( mode, caps );
	s_bRayReconstructionView = s_FrameMode == 7 && UpscalerDX12_Status() == DX12_UPSCALE_STATUS_RR;
	if ( r_dlss_nr_layers.GetInt() && !( caps & DX12_UPSCALE_CAP_NR_CHECKED ) )
		UpscalerDX12_RequestCapabilityProbe();
	if ( mode )
	{
		SampleJitter( s_FrameMode, view );
		pRenderContext->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_RENDER_WIDTH, float( view.width ) );
		pRenderContext->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_RENDER_HEIGHT, float( view.height ) );
	}
	else
		s_RasterJitter.Init();
	pRenderContext->SetVectorRenderingParameter( VECTOR_RENDERPARM_DX12_UPSCALE_JITTER, s_RasterJitter );
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_UPSCALE_MODE, mode );
}

bool UpscalerDX12_Dispatch( IMatRenderContext *context, const CViewSetup &view, bool reset )
{
	if ( !s_bFrameLatched || !context )
		return false;
	s_bFrameLatched = false;
	const bool scaled = view.x == 0 && view.y == 0 &&
		( view.width < view.m_nUnscaledWidth || view.height < view.m_nUnscaledHeight );
	if ( s_bHaveLastOrigin && view.origin.DistToSqr( s_vecLastOrigin ) > 512.f * 512.f )
		s_bResetPending = true;
	s_vecLastOrigin = view.origin;
	s_bHaveLastOrigin = true;
	reset = reset || s_bResetPending || s_nLastStatus < 0 || s_PriorMode != s_FrameMode ||
		s_LastDispatchFrame + 1 != gpGlobals->framecount;

	auto *native = s_pGpu ? s_pGpu->QueryRenderContext( context, MATRENDERCONTEXT_DX12_INTERFACE_VERSION ) : nullptr;
	const SceneTargets *scene = native ? &native->GetSceneTargets() : nullptr;
	ITexture *motion = MotionVectorsDX12_RenderTarget();
	bool ready = scene && scene->color && scene->depth && motion && MotionVectorsDX12_FrameValid( nullptr ) &&
		scene->sampleCount == 1 && scene->width > 0 && scene->height > 0;
	const bool softwareAA = s_FrameMode == 5 || s_FrameMode == 6;
	bool post = false;
	bool inverted = false;
	SDK::Temporal frame{};
	ITexture *output = s_Targets[Resolve];
	ITexture *typedDepth = nullptr, *typedVelocity = nullptr;
	bool rrGuides = false;
	if ( ready )
	{
		frame.width = scene->width;
		frame.height = scene->height;
		frame.renderWidth = scaled ? static_cast<uint32>( view.width ) : frame.width;
		frame.renderHeight = scaled ? static_cast<uint32>( view.height ) : frame.height;
		frame.jitter[0] = s_RasterJitter.x;
		frame.jitter[1] = s_RasterJitter.y;
		frame.cameraNear = view.zNear;
		frame.cameraFar = view.zFar;
		const float aspect = view.m_flAspectRatio > 0.f ? view.m_flAspectRatio : float( view.width ) / view.height;
		frame.fovY = 2.f * atanf( tanf( DEG2RAD( view.fov ) * 0.5f ) / aspect );
		const double now = Plat_FloatTime();
		frame.frameTimeMs = s_LastDispatchTime ? float( Clamp( ( now - s_LastDispatchTime ) * 1000.0, 1.0, 100.0 ) ) : 16.6667f;
		s_LastDispatchTime = now;
		frame.reset = reset;
		VMatrix projection;
		context->GetMatrix( MATERIAL_PROJECTION, &projection );
		if ( projection[2][2] != 0.f && projection[2][2] != projection[3][2] )
			inverted = fabsf( projection[2][3] / projection[2][2] ) >
				fabsf( ( projection[3][3] - projection[2][3] ) / ( projection[2][2] - projection[3][2] ) );
		if ( softwareAA )
		{
			static ConVarRef reduction( "mat_postfx_taau_reduction" );
			static ConVarRef compact( "mat_postfx_compact" );
			ITexture *postScene = PostProcessDX12_UpscalerOutput();
			post = s_FrameMode == 6 && scaled && !r_dlss_nr_layers.GetInt() && compact.GetBool() && reduction.GetBool() &&
				postScene && !postScene->IsError() && postScene->GetImageFormat() == kHdr &&
				postScene->GetActualWidth() == scene->width && postScene->GetActualHeight() == scene->height;
			if ( post ) output = postScene;
			ready = RunNativeAA( *native, *scene, motion, output, frame, inverted, s_FrameMode == 6 );
			if ( ready )
			{
				CopyToScene( *context, output, frame.width, frame.height );
				s_WriteHistory ^= 1u;
			}
		}
		else if ( s_FrameMode && s_pCommands && output && !output->IsError() )
		{
			if ( s_FrameMode == 2 || s_FrameMode == 7 || ( s_FrameMode == 4 && scaled ) )
			{
				typedDepth = s_Targets[DepthClone];
				ready = RunAligned( *native, Pass::Depth, scene->depth, typedDepth, frame.renderWidth,
					frame.renderHeight, frame, false );
			}
			if ( ready && s_FrameMode == 7 )
			{
				VMatrix mainView;
				context->GetMatrix( MATERIAL_VIEW, &mainView );
				typedVelocity = s_Targets[VelocityClone];
				rrGuides = RunAligned( *native, Pass::Motion, motion, typedVelocity, frame.renderWidth,
					frame.renderHeight, frame, false ) && RunRrGuides( *native, *scene, frame, mainView, projection, inverted );
				ready = rrGuides;
			}
		}
		else
			ready = false;
	}

	// This ordered marker disarms raster jitter and prepares SDK features, not a shader pass.
	SubmitNrConfig( context );
	context->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_RENDER_WIDTH, scaled ? float( view.width ) : 0.f );
	context->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_RENDER_HEIGHT, scaled ? float( view.height ) : 0.f );
	context->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_NEAR, view.zNear );
	context->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_FAR, view.zFar );
	context->SetFloatRenderingParameter( FLOAT_RENDERPARM_DX12_UPSCALE_FOV_Y, frame.fovY );
	context->SetIntRenderingParameter( INT_RENDERPARM_DX12_UPSCALE_DISPATCH,
		DX12_UPSCALE_DISPATCH_RUN | ( ready ? DX12_UPSCALE_DISPATCH_INPUTS : 0 ) |
		( ready && post ? DX12_UPSCALE_DISPATCH_POST_SCENE : 0 ) );
	if ( ready && !softwareAA )
	{
		const ExternalTextureDX12 resources[SDK::TemporalTextureCount] = {
			{ scene->color, kShaderRead }, { s_FrameMode == 3 ? scene->depth : nullptr, kShaderRead },
			{ typedDepth, kShaderRead }, { motion, kShaderRead }, { typedVelocity, kShaderRead }, { output, kUav },
			{ rrGuides ? static_cast<ITexture *>( s_Targets[RrDiffuse] ) : nullptr, kShaderRead },
			{ rrGuides ? static_cast<ITexture *>( s_Targets[RrSpecular] ) : nullptr, kShaderRead },
			{ rrGuides ? static_cast<ITexture *>( s_Targets[RrNormal] ) : nullptr, kShaderRead },
			{ rrGuides ? static_cast<ITexture *>( s_Targets[RrHit] ) : nullptr, kShaderRead },
		};
		native->ExternalCommand( s_pCommands->temporal, resources, ARRAYSIZE( resources ), &frame, sizeof( frame ) );
	}
	const bool haveModel = s_pCommands && ( UpscalerDX12_Capabilities() & DX12_UPSCALE_CAP_NR ) != 0;
	// Show the display-referred proxy without running NGX when the diagnostic is requested on a non-RTX GPU.
	if ( ready && r_dlss_nr_layers.GetInt() && ( haveModel || r_dlss_nr_debug_view.GetInt() == 1 ) )
		RunNeural( *context, *native, *scene, motion, frame, inverted, haveModel );
	if ( ready )
	{
		s_LastDispatchFrame = gpGlobals->framecount;
		s_PriorMode = s_FrameMode;
	}
	s_bResetPending = !ready;
	s_RasterJitter.Init();

	const int status = UpscalerDX12_Status();
	if ( status != s_nLastStatus )
		DevMsg( "r_upscaler: status %d -> %d\n", s_nLastStatus, status );
	s_nLastStatus = status;
	if ( scaled && !s_bScaleFailed && ( status == -1 || status == -2 || status == -6 ) )
	{
		s_bScaleFailed = true;
		Warning( "r_upscaler_scale: upscaler failed at %dx%d -> %dx%d (status %d); rendering at native resolution\n",
			view.width, view.height, view.m_nUnscaledWidth, view.m_nUnscaledHeight, status );
	}
	const int nrStatus = s_pShaderAPI ? s_pShaderAPI->GetIntRenderingParameter( INT_RENDERPARM_DX12_NR_STATUS ) : 0;
	if ( nrStatus != s_nLastNrStatus )
		DevMsg( "r_dlss_nr: status %d -> %d\n", s_nLastNrStatus, nrStatus );
	s_nLastNrStatus = nrStatus;
	return scaled;
}

float UpscalerDX12_RenderScale()
{
	// SMAA T2x is native-only; frame generation also needs scene-sized motion vectors and depth.
	if ( !UpscalerDX12_Enabled() || r_upscaler.GetInt() == 5 || s_bScaleFailed || FrameGenDX12_Enabled() )
		return 1.f;
	// A known-unavailable explicit provider (or empty Auto) resolves to no AA.
	// Render that fallback at native resolution without changing the saved cvar.
	if ( ( UpscalerDX12_Capabilities() & DX12_UPSCALE_CAP_READY ) && !UpscalerDX12_IsTechniqueAvailable( r_upscaler.GetInt() ) )
		return 1.f;
	const float flScale = r_upscaler_scale.GetFloat();
	return flScale < 0.995f ? Clamp( flScale, 0.5f, 1.f ) : 1.f;
}

int UpscalerDX12_Capabilities()
{
	if ( !s_bDX12 || !s_pShaderAPI )
		return 0;
	return s_pShaderAPI->GetIntRenderingParameter( INT_RENDERPARM_DX12_UPSCALE_CAPS );
}

void UpscalerDX12_RequestCapabilityProbe()
{
	if ( s_bDX12 && s_pShaderAPI && !( UpscalerDX12_Capabilities() & DX12_UPSCALE_CAP_NR_CHECKED ) )
		s_pShaderAPI->SetIntRenderingParameter( INT_RENDERPARM_DX12_UPSCALE_PROBE, 1 );
}

bool UpscalerDX12_IsTechniqueAvailable( int mode )
{
	const int caps = UpscalerDX12_Capabilities();
	switch ( mode )
	{
	case 0:
		return true;
	case 1:
		return ( caps & ( DX12_UPSCALE_CAP_DLSS | DX12_UPSCALE_CAP_FSR | DX12_UPSCALE_CAP_XESS ) ) != 0;
	case 7: // RR can fall back to DLSS SR at the same fixed scale.
	case 2:
		return ( caps & DX12_UPSCALE_CAP_DLSS ) != 0;
	case 3:
		return ( caps & DX12_UPSCALE_CAP_FSR ) != 0;
	case 4:
		return ( caps & DX12_UPSCALE_CAP_XESS ) != 0;
	case 6:
	case 5:
		return true;
	default:
		return false;
	}
}

UpscalerDX12NrAvailability_t UpscalerDX12_NrAvailability()
{
	// Use the backend probe, not the last dispatch status: the latter can lag
	// behind a menu selection or be unset when no map is loaded.
	const bool bTemporalProvider = UpscalerDX12_Enabled() && UpscalerDX12_IsTechniqueAvailable( r_upscaler.GetInt() );
	return DX12NrInputAvailability( bTemporalProvider );
}

int UpscalerDX12_Status()
{
	return s_pShaderAPI ? s_pShaderAPI->GetIntRenderingParameter( INT_RENDERPARM_DX12_UPSCALE_STATUS ) : 0;
}

int UpscalerDX12_NrStatus()
{
	return s_pShaderAPI ? s_pShaderAPI->GetIntRenderingParameter( INT_RENDERPARM_DX12_NR_STATUS ) : 0;
}

static void UpscalerDX12_PrintStatus( const CCommand & )
{
	const int status = UpscalerDX12_Status();
	const int kind = status > 0 ? ( status >> 8 ) & 0xff : 0;
	const char *const names[] = { "none", "DLSS/DLAA", "FSR", "XeSS", "SMAA T2x", "Lightweight TAAU", "DLSS Ray Reconstruction" };
	Msg( "r_upscaler: mode %d, render scale %.3f, status %d (%s%s)\n", r_upscaler.GetInt(), UpscalerDX12_RenderScale(), status,
	    kind >= 0 && kind < ARRAYSIZE( names ) ? names[kind] : "unknown", status > 0 ? " active" : "" );
}
static ConCommand r_upscaler_status( "r_upscaler_status", UpscalerDX12_PrintStatus,
    "Print the requested temporal AA mode, native/render scale and backend runtime status", FCVAR_CHEAT );
