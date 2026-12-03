// Owns SSR scratch allocation, view history, and ordered material draws for the main camera.
#include "cbase.h"
#include "ssr_dx12.h"
#include "screenspace_dx12.h"
#include "scene_passes_dx12.h"
#include "motionvectors_dx12.h"
#include "shadowmaps_dx12.h"
#include "upscaler_dx12.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/itexture.h"
#include "../../materialsystem/mod_impl/imatgpu_dx12.h"
#include "../../materialsystem/stdshaders_dx12/cpp/ssr_material_dx12.h"
#include "mathlib/vmatrix.h"
#include "fmtstr.h"
#include "tier1/KeyValues.h"

#include "tier0/memdbgon.h"

namespace
{
using namespace ssrdx12;

ConVar r_ssr( "r_ssr", "1", FCVAR_ARCHIVE,
	"DX12: screen-space reflections on reflective PBR materials and water", true, 0, true, 1 );
ConVar r_ssr_quality( "r_ssr_quality", "1", FCVAR_ARCHIVE,
	"SSR quality: 0 low, 1 balanced, 2 high", true, 0, true, 2 );
ConVar r_ssr_resolution( "r_ssr_resolution", "1", FCVAR_ARCHIVE,
	"SSR trace resolution per axis relative to the quality profile (render size for DLSS-RR); "
	"0.5 under RR traces one rotating sample per 2x2 quad", true, 0.25f, true, 1.f );
ConVar r_ssr_max_distance( "r_ssr_max_distance", "1024", FCVAR_ARCHIVE,
	"SSR ray distance in Source units", true, 16.f, true, 2048.f );
ConVar r_ssr_thickness( "r_ssr_thickness", "2", FCVAR_ARCHIVE,
	"SSR depth thickness in Source units", true, 0.1f, true, 16.f );
ConVar r_ssr_forward_steps( "r_ssr_forward_steps", "16", FCVAR_ARCHIVE,
	"SSR of water, translucents and viewmodels in their own shaders: march steps, 0 off", true, 0, true, 32 );
ConVar r_ssr_debug( "r_ssr_debug", "0", FCVAR_CHEAT,
	"DX12 SSR confidence: black = no receiver, red = miss, green = full replacement", true, 0, true, 1 );

struct Profile
{
	bool half;
	uint32 samples, refinements, taps;
};
constexpr Profile kProfiles[] = { { true, 24, 3, 4 }, { true, 48, 4, 6 }, { false, 96, 5, 8 } };
constexpr int kIdleFrames = 120;
constexpr float kDepthClear = 1.f, kNormalBias = 0.25f, kStartDistance = 0.5f, kEdgeFade = 8.f;
constexpr uint32 kForwardSSR = 0x10000u, kForwardAO = 0x20000u, kAOPacked = 0x40000u, kForwardDebug = 0x80000u;
constexpr auto kColorFormat = IMAGE_FORMAT_RGBA16161616F;

// DX12SSRForward in pbr_forward_screenspace.hlsli.
struct alignas( 16 ) ForwardConstants
{
	float worldToClip[16], viewport[4], limits[4], fade[4];
	uint32 control[4];
};
static_assert( sizeof( ForwardConstants ) == 128 );

struct ComputeMaterial
{
	IMaterial *material;
	IMaterialVar *frame, *scale;
#define SSR_VAR( name, member ) IMaterialVar *member;
	SSR_MATRIX_PARAMS( SSR_VAR )
	SSR_VECTOR_PARAMS( SSR_VAR )
#undef SSR_VAR
	IMaterialVar *input[kMaxInputs], *output[kMaxOutputs];

	bool Init( IMaterialSystem &system, Pass pass )
	{
		auto *kv = new KeyValues( "DX12_SSRCompute" );
		kv->SetInt( "$pass", pass );
		const auto &desc = kPasses[pass];
		material = system.CreateMaterial( desc.material, kv );
		return material && !material->IsErrorMaterial();
	}

	void CacheVars( Pass pass )
	{
		const auto &desc = kPasses[pass];
		frame = material->FindVar( "$ssrframe", nullptr );
		scale = material->FindVar( "$scale", nullptr );
#define SSR_CACHE( name, member ) member = material->FindVar( "$" #name, nullptr );
		SSR_MATRIX_PARAMS( SSR_CACHE )
		SSR_VECTOR_PARAMS( SSR_CACHE )
#undef SSR_CACHE
		for ( int i = 0; i < desc.inputs; ++i )
			input[i] = material->FindVar( CFmtStr( "$input%d", i ), nullptr );
		for ( int i = 0; i < desc.outputs; ++i )
			output[i] = material->FindVar( CFmtStr( "$output%d", i ), nullptr );
	}

	void ClearTextures( Pass pass )
	{
		for ( int i = 0; i < kPasses[pass].inputs; ++i )
			input[i]->SetTextureValue( nullptr );
		for ( int i = 0; i < kPasses[pass].outputs; ++i )
			output[i]->SetTextureValue( nullptr );
	}
};

struct Target
{
	ITexture *texture;

	bool Matches( int w, int h ) const
	{
		return texture && texture->GetActualWidth() == w && texture->GetActualHeight() == h;
	}
	operator ITexture *() const { return texture; }

	void Release()
	{
		if ( texture )
		{
			texture->DecrementReferenceCount();
			texture->DeleteIfUnreferenced();
			texture = nullptr;
		}
	}
};

// Client render producer. Ordered scene bindings and queued dispatch snapshots lease the textures for replay.
IMaterialSystem *s_Materials;
IMaterialSystemDX12 *s_System;
ComputeMaterial s_Passes[PassCount];
IMaterial *s_Apply;
IMaterialVar *s_ApplyDelta, *s_ApplyOrigin;
Target s_Color, s_Depth[2], s_Trace, s_Ray, s_Resolve, s_ResolveAux, s_History[2], s_HistoryAux[2];
ForwardConstants s_Forward;
struct AmbientOcclusion
{
	ITexture *ambientOcclusion;
	int width, height;
	bool packed, viewModel;
} s_AO;
ITexture *s_ForwardDepth;
Rect_t s_PreviousRect;
float s_PreviousWorldToClip[16];
int s_IdleFrames = kIdleFrames, s_Next, s_PreviousFrame = -1;
uint64 s_MaterialVarGeneration;
bool s_Ready, s_HasRaw, s_ForwardPublished, s_RestoreGraph;

const CUtlStringToken kForwardBlock = MakeStringToken( "DX12SSRForward" );
const CUtlStringToken kForwardColorToken = MakeStringToken( kForwardColor );
const CUtlStringToken kWaterColorToken = MakeStringToken( kWaterColor );
const CUtlStringToken kDepthToken = MakeStringToken( kViewDepth );
const CUtlStringToken kRawToken = MakeStringToken( kRawDelta );
const CUtlStringToken kAOToken = MakeStringToken( kViewModelAO );

void InvalidateHistory()
{
	s_PreviousFrame = -1;
	s_Next = 0;
}

void CacheMaterialVars()
{
	for ( int i = 0; i < PassCount; ++i )
		s_Passes[i].CacheVars( static_cast<Pass>( i ) );
	s_ApplyDelta = s_Apply->FindVar( "$delta", nullptr );
	s_ApplyOrigin = s_Apply->FindVar( "$origin", nullptr );
	s_MaterialVarGeneration = s_System->GetMaterialVarGeneration();
}

void ReleaseMaterial( IMaterial *&material )
{
	if ( material )
	{
		material->DecrementReferenceCount();
		material = nullptr;
	}
}

void ClearMaterialTextures()
{
	if ( s_Ready )
	{
		for ( int i = 0; i < PassCount; ++i )
			s_Passes[i].ClearTextures( static_cast<Pass>( i ) );
		s_ApplyDelta->SetTextureValue( nullptr );
	}
}

void ReleaseTargets()
{
	s_Color.Release();
	s_Trace.Release();
	s_Ray.Release();
	s_Resolve.Release();
	s_ResolveAux.Release();
	for ( int i = 0; i < 2; ++i )
	{
		s_Depth[i].Release();
		s_History[i].Release();
		s_HistoryAux[i].Release();
	}
	InvalidateHistory();
}

void RetireRuntimeTargets()
{
	ClearMaterialTextures();
	ReleaseTargets();
	SceneDX12_ReleaseSSRTargets();
	s_IdleFrames = kIdleFrames;
}

bool Resize( Target &target, int w, int h, ImageFormat format, const char *name, bool mips = false )
{
	if ( target.Matches( w, h ) )
		return true;
	s_Materials->OverrideRenderTargetAllocation( true );
	ITexture *p = s_System->CreateRenderTarget( { name, w, h, RT_SIZE_LITERAL, format, MATERIAL_RT_DEPTH_NONE,
		TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT, 0,
		RenderTargetDescDX12::AllowUAV | ( mips ? RenderTargetDescDX12::FullMipChain : 0u ) } );
	s_Materials->OverrideRenderTargetAllocation( false );
	if ( !p || p->IsError() )
		return false;
	if ( target.texture != p )
	{
		target.Release();
		p->IncrementReferenceCount(); // CreateRenderTarget returns a borrowed texture.
		target.texture = p;
	}
	return true;
}

void WriteLanes( IMaterialVar *var, const float ( &from )[4] )
{
	var->SetVecValue( from, 4 );
}

void WriteLanes( IMaterialVar *var, const uint32 ( &from )[4] )
{
	var->SetVecValue( float( from[0] ), float( from[1] ), float( from[2] ), float( from[3] ) );
}

void Dispatch( IMatRenderContextDX12 &native, Pass pass, const Constants &c, int w, int h,
	ITexture *const *inputs, ITexture *const *outputs )
{
	auto &m = s_Passes[pass];
	m.frame->SetIntValue( static_cast<int>( c.control[3] ) );
	float scale;
	memcpy( &scale, &c.resolve[3], sizeof( scale ) );
	m.scale->SetFloatValue( scale );
	VMatrix matrix;
#define SSR_SET_MATRIX( name, member ) \
	memcpy( matrix.Base(), c.member, sizeof( c.member ) ); \
	m.member->SetMatrixValue( matrix );
	SSR_MATRIX_PARAMS( SSR_SET_MATRIX )
#undef SSR_SET_MATRIX
#define SSR_SET_VECTOR( name, member ) WriteLanes( m.member, c.member );
	SSR_VECTOR_PARAMS( SSR_SET_VECTOR )
#undef SSR_SET_VECTOR
	for ( int i = 0; i < kPasses[pass].inputs; ++i )
	{
		if ( inputs[i] )
			m.input[i]->SetTextureValue( inputs[i] );
		else
			m.input[i]->SetUndefined();
	}
	for ( int i = 0; i < kPasses[pass].outputs; ++i )
		m.output[i]->SetTextureValue( outputs[i] );
	native.Dispatch( m.material, uint32( w + 7 ) / 8, uint32( h + 7 ) / 8, 1 );
}

bool Camera( IMatRenderContext *context, const SceneTargets &scene, Rect_t &rect, Constants &c )
{
	if ( !scene.depth || scene.sampleCount != 1 )
		return false;
	context->GetViewport( rect.x, rect.y, rect.width, rect.height );
	if ( rect.width <= 0 || rect.height <= 0 )
		return false;
	VMatrix view, projection, invView, clipToWorld;
	context->GetMatrix( MATERIAL_VIEW, &view );
	context->GetMatrix( MATERIAL_PROJECTION, &projection );
	VMatrix worldToClip = projection * view;
	float jitterX, jitterY;
	UpscalerDX12_RasterJitter( jitterX, jitterY );
	const float x = ( 1.f + 2.f * jitterX ) / rect.width, y = ( 1.f + 2.f * jitterY ) / rect.height;
	for ( int i = 0; i < 4; ++i )
	{
		worldToClip[0][i] += x * worldToClip[3][i];
		worldToClip[1][i] -= y * worldToClip[3][i];
	}
	if ( !MatrixInverseGeneral( worldToClip, clipToWorld ) || !MatrixInverseGeneral( view, invView ) )
		return false;
	memcpy( c.worldToClip, worldToClip.Base(), sizeof( c.worldToClip ) );
	memcpy( c.clipToWorld, clipToWorld.Base(), sizeof( c.clipToWorld ) );
	const Vector eye = invView.GetTranslation();
	memcpy( c.eye, eye.Base(), 3 * sizeof( float ) );
	// The native view matrix looks down -Z rather than using Source's forward-X object basis.
	for ( int i = 0; i < 3; ++i )
		c.forward[i] = -view[2][i];
	c.viewport[0] = float( rect.x );
	c.viewport[1] = float( rect.y );
	c.viewport[2] = float( rect.width );
	c.viewport[3] = float( rect.height );
	c.limits[0] = kDepthClear;
	return true;
}

bool RawTraceView( const Rect_t &rect )
{
	return rect.x == 0 && rect.y == 0 && UpscalerDX12_RayReconstructionView( rect.width, rect.height );
}

struct GraphSize
{
	int traceWidth, traceHeight, resolveWidth, resolveHeight;
};

GraphSize SizeGraph( int w, int h, bool raw, const Profile &profile, float scale )
{
	const int tw = !raw && profile.half ? ( w + 1 ) / 2 : w;
	const int th = !raw && profile.half ? ( h + 1 ) / 2 : h;
	return { int( ceilf( tw * scale ) ), int( ceilf( th * scale ) ), int( ceilf( w * scale ) ), int( ceilf( h * scale ) ) };
}

bool ResizeGraph( int w, int h, bool raw, GraphSize size )
{
	const bool denseRaw = raw && size.traceWidth == w && size.traceHeight == h;
	return Resize( s_Color, w, h, kColorFormat, "_rt_SSRColor", true ) &&
		Resize( s_Depth[0], w, h, IMAGE_FORMAT_R32F, "_rt_SSRDepth0" ) &&
		Resize( s_Trace, size.traceWidth, size.traceHeight, kColorFormat, "_rt_SSRTrace" ) &&
		( denseRaw || Resize( s_Ray, size.traceWidth, size.traceHeight, IMAGE_FORMAT_RGBA32323232F, "_rt_SSRRay" ) ) &&
		( raw || ( Resize( s_Depth[1], w, h, IMAGE_FORMAT_R32F, "_rt_SSRDepth1" ) &&
			Resize( s_Resolve, size.resolveWidth, size.resolveHeight, kColorFormat, "_rt_SSRResolve" ) &&
			Resize( s_ResolveAux, size.resolveWidth, size.resolveHeight, kColorFormat, "_rt_SSRResolveAux" ) &&
			Resize( s_History[0], w, h, kColorFormat, "_rt_SSRHistory0" ) &&
			Resize( s_History[1], w, h, kColorFormat, "_rt_SSRHistory1" ) &&
			Resize( s_HistoryAux[0], w, h, kColorFormat, "_rt_SSRHistoryAux0" ) &&
			Resize( s_HistoryAux[1], w, h, kColorFormat, "_rt_SSRHistoryAux1" ) ) );
}

ForwardConstants MakeForward( const Constants &c, const Profile &profile, bool debug )
{
	ForwardConstants f{};
	memcpy( f.worldToClip, c.worldToClip, sizeof( f.worldToClip ) );
	memcpy( f.viewport, c.viewport, sizeof( f.viewport ) );
	f.limits[0] = r_ssr_max_distance.GetFloat();
	f.limits[1] = r_ssr_thickness.GetFloat();
	f.limits[2] = kNormalBias;
	f.limits[3] = kStartDistance;
	f.fade[0] = kEdgeFade;
	f.control[0] = kForwardSSR | ( ( profile.refinements + 3 ) << 8 ) | uint32( r_ssr_forward_steps.GetInt() );
	if ( debug )
		f.control[0] |= kForwardDebug;
	return f;
}
}

void SSRDX12_Init( IMaterialSystem *pMaterials, IMaterialSystemHardwareConfig *hardware )
{
	const char *dll = hardware ? hardware->GetShaderDLLName() : nullptr;
	if ( !dll || V_stricmp( dll, "stdshader_dx12" ) )
		return;
	s_Materials = pMaterials;
	s_System = static_cast<IMaterialSystemDX12 *>( pMaterials->QueryInterface( MATERIALSYSTEM_DX12_INTERFACE_VERSION ) );
	if ( !s_System )
		return;
	// The engine calls this before client app systems connect, and tears it down after they disconnect.
	for ( int i = 0; i < PassCount; ++i )
		if ( !s_Passes[i].Init( *pMaterials, static_cast<Pass>( i ) ) )
			return;
	s_Apply = pMaterials->CreateMaterial( "dx12/ssr_apply", new KeyValues( "DX12_SSRApply" ) );
	if ( !s_Apply || s_Apply->IsErrorMaterial() )
		return;
	CacheMaterialVars();
	s_Materials->AddReleaseFunc( InvalidateHistory );
	s_Ready = true;
}

void SSRDX12_Shutdown()
{
	if ( s_Ready )
		s_Materials->RemoveReleaseFunc( InvalidateHistory );
	// The engine can uncache materials before this callback. The owned material references keep the identities
	// alive, but their cached vars have already been destroyed; only runtime retirement clears those bindings.
	ReleaseTargets();
	for ( auto &pass : s_Passes )
		ReleaseMaterial( pass.material );
	ReleaseMaterial( s_Apply );
	s_System = nullptr;
	s_Materials = nullptr;
	s_IdleFrames = kIdleFrames;
	s_ForwardDepth = nullptr;
	s_AO = {};
	s_Ready = s_HasRaw = s_ForwardPublished = s_RestoreGraph = false;
}

void SSRDX12_LevelShutdown()
{
	if ( !s_Ready )
		return;

	const MaterialLock_t lock = s_Materials->Lock();
	{
		if ( s_HasRaw )
		{
			CMatRenderContextPtr context( s_Materials );
			auto *native = s_System->QueryRenderContext( context, MATRENDERCONTEXT_DX12_INTERFACE_VERSION );
			native->SetSceneTexture( kRawToken, nullptr );
		}
		s_HasRaw = false;
		s_ForwardDepth = nullptr;
		s_AO = {};
		if ( s_MaterialVarGeneration != s_System->GetMaterialVarGeneration() )
			CacheMaterialVars();
		s_RestoreGraph = s_Color.texture != nullptr;
		RetireRuntimeTargets();
	}
	s_Materials->Unlock( lock );
}

bool SSRDX12_Enabled()
{
	return s_Ready && r_ssr.GetBool() && !ScreenSpaceDX12_ContactDebug();
}

bool SSRDX12_WaterEnabled()
{
	return SSRDX12_Enabled() && r_ssr_forward_steps.GetInt() != 0;
}

void SSRDX12_BeginFrame( IMatRenderContextDX12 &native )
{
	if ( s_Ready && s_MaterialVarGeneration != s_System->GetMaterialVarGeneration() )
		CacheMaterialVars();
	if ( s_HasRaw )
		native.SetSceneTexture( kRawToken, nullptr );
	s_HasRaw = false;
	s_ForwardDepth = nullptr;
	s_AO = {};
	if ( s_IdleFrames < kIdleFrames && ++s_IdleFrames == kIdleFrames )
		RetireRuntimeTargets();
}

bool SSRDX12_HasRawTrace()
{
	return s_HasRaw;
}

void SSRDX12_SetAmbientOcclusion( ITexture *ao, int width, int height, bool packed, bool viewModel )
{
	s_AO = { ao, width, height, packed, viewModel };
}

void SSRDX12_BeginWater( IMatRenderContext *context, IMatRenderContextDX12 &native, ITexture *opaqueColor )
{
	const auto &scene = native.GetSceneTargets();
	if ( scene.sampleCount != 1 )
		return;
	SceneDX12_SetGBufferStencil( &native, true, false );
	if ( !opaqueColor || !SSRDX12_WaterEnabled() )
		return;
	Rect_t r;
	Constants c{};
	if ( !Camera( context, scene, r, c ) )
		return;
	// This is the depth slot that the opaque trace will update, never the previous frame's history.
	const int current = RawTraceView( r ) ? 0 : s_Next;
	if ( !Resize( s_Depth[current], r.width, r.height, IMAGE_FORMAT_R32F,
			current ? "_rt_SSRDepth1" : "_rt_SSRDepth0" ) )
		return;
	PIXEVENT( context, "Water SSR depth" );
	const auto f = MakeForward( c, kProfiles[r_ssr_quality.GetInt()], false );
	ITexture *inputs[] = { scene.depth }, *outputs[] = { s_Depth[current] };
	Dispatch( native, Depth, c, r.width, r.height, inputs, outputs );
	TextureViewDX12 waterView;
	waterView.srgb = true;
	waterView.mipCount = 1;
	native.SetSceneTextureView( kWaterColorToken, opaqueColor, waterView );
	native.SetSceneTexture( kDepthToken, s_Depth[current] );
	native.SetSceneConstants( kForwardBlock, &f, sizeof( f ) );
	s_ForwardPublished = true;
}

void SSRDX12_EndWater( IMatRenderContextDX12 &native )
{
	SceneDX12_SetGBufferStencil( &native, false, false );
	if ( !s_ForwardPublished )
		return;
	native.SetSceneTexture( kWaterColorToken, nullptr );
	native.SetSceneTexture( kDepthToken, nullptr );
	native.SetSceneConstants( kForwardBlock, nullptr, 0 );
	s_ForwardPublished = false;
}

// Cold admission already reserves late-view memory. Re-establish the outgoing level's active working
// set before probe readmission, without retaining its textures or history through teardown.
void SSRDX12_PrepareTargets( IMatRenderContextDX12 &native, const Rect_t &rect )
{
	if ( !s_RestoreGraph || !SSRDX12_Enabled() || native.GetSceneTargets().sampleCount != 1 )
		return;
	s_RestoreGraph = false;
	const bool raw = RawTraceView( rect );
	ResizeGraph( rect.width, rect.height, raw,
		SizeGraph( rect.width, rect.height, raw, kProfiles[r_ssr_quality.GetInt()], r_ssr_resolution.GetFloat() ) );
	s_IdleFrames = 0;
}

void SSRDX12_Draw( IMatRenderContext *context, IMatRenderContextDX12 &native, bool motion )
{
	const int previousFrame = s_PreviousFrame;
	s_PreviousFrame = -1;
	const auto &scene = native.GetSceneTargets();
	const auto &gbuffer = SceneDX12_GetGBufferTargets();
	Rect_t rect;
	Constants c{};
	if ( !gbuffer.environment || !Camera( context, scene, rect, c ) )
		return;
	PIXEVENT( context, "SSR" );
	const bool forward = r_ssr_forward_steps.GetInt() > 0, debug = r_ssr_debug.GetBool();
	const auto &profile = kProfiles[r_ssr_quality.GetInt()];
	const bool raw = RawTraceView( rect );
	const int w = rect.width, h = rect.height;
	const float scale = r_ssr_resolution.GetFloat();
	const GraphSize size = SizeGraph( w, h, raw, profile, scale );
	const int traceWidth = size.traceWidth, traceHeight = size.traceHeight;
	const int resolveWidth = size.resolveWidth, resolveHeight = size.resolveHeight;
	const bool sparse = raw && ( traceWidth != w || traceHeight != h );
	const bool denseRaw = raw && !sparse;
	const int current = raw ? 0 : s_Next, previous = current ^ 1;
	const int frame = gpGlobals->framecount;
	const bool history = !raw && previousFrame == frame - 1 && previousFrame >= 0 &&
		s_PreviousRect.x == rect.x && s_PreviousRect.y == rect.y && s_PreviousRect.width == w &&
		s_PreviousRect.height == h && s_Depth[previous].Matches( w, h ) && s_History[previous].Matches( w, h ) &&
		s_HistoryAux[previous].Matches( w, h ) && s_Trace.Matches( traceWidth, traceHeight ) &&
		s_Resolve.Matches( resolveWidth, resolveHeight );
	if ( !ResizeGraph( w, h, raw, size ) )
		return;
	s_IdleFrames = 0;

	const bool ambient = s_AO.ambientOcclusion && s_AO.width > 0 && s_AO.height > 0 &&
		s_AO.ambientOcclusion->GetActualWidth() >= s_AO.width && s_AO.ambientOcclusion->GetActualHeight() >= s_AO.height;
	uint32 mips = 1;
	for ( int size = MAX( w, h ); size > 1; size >>= 1 )
		++mips;
	ITexture *velocity = motion ? MotionVectorsDX12_RenderTarget() : nullptr;
	if ( velocity && ( velocity->GetActualWidth() != scene.width || velocity->GetActualHeight() != scene.height ) )
		velocity = nullptr;
	memcpy( c.prevWorldToClip, history ? s_PreviousWorldToClip : c.worldToClip, sizeof( c.prevWorldToClip ) );
	if ( const auto *lighting = ShadowMapsDX12_CurrentLightingView() )
	{
		for ( uint32 i = 0; i < lighting->lightCount; ++i )
			if ( lighting->lights[i].realtimeWeight > 0.f )
				c.forward[3] = MAX( c.forward[3], 2.f * lighting->lights[i].shadowNear );
	}
	c.sizes[0] = float( w );
	c.sizes[1] = float( h );
	c.sizes[2] = float( traceWidth );
	c.sizes[3] = float( traceHeight );
	c.trace[0] = r_ssr_max_distance.GetFloat();
	c.trace[1] = r_ssr_thickness.GetFloat();
	c.trace[2] = 3.f;
	c.trace[3] = kStartDistance;
	c.control[0] = profile.samples;
	c.control[1] = profile.refinements;
	c.control[2] = mips;
	c.control[3] = static_cast<uint32>( frame );
	c.limits[1] = kNormalBias;
	c.limits[2] = kEdgeFade;
	c.limits[3] = debug ? 1.f : 0.f;
	c.temporal[0] = history ? 1.f : 0.f;
	c.temporal[1] = 32.f;
	c.temporal[2] = float( scene.width );
	c.temporal[3] = float( scene.height );
	c.resolve[0] = profile.taps;
	c.resolve[1] = velocity ? 1u : 0u;
	c.resolve[2] = scale < 1.f ? 1u : 0u;
	memcpy( &c.resolve[3], &scale, sizeof( scale ) );
	if ( ambient )
	{
		c.ambient[0] = float( s_AO.width ) / ( c.sizes[0] * s_AO.ambientOcclusion->GetActualWidth() );
		c.ambient[1] = float( s_AO.height ) / ( c.sizes[1] * s_AO.ambientOcclusion->GetActualHeight() );
		c.ambient[2] = s_AO.packed ? 1.5f : 1.f;
		c.ambient[3] = 1.f;
	}

	Rect_t local{ 0, 0, w, h };
	{
		PIXEVENT( context, "SSR capture" );
		context->CopyRenderTargetToTextureEx( s_Color, 0, &rect, &local );
		ITexture *inputs[] = { scene.depth }, *outputs[] = { s_Depth[current] };
		Dispatch( native, Depth, c, w, h, inputs, outputs );
	}
	if ( !raw || forward )
	{
		PIXEVENT( context, "SSR color mips" );
		ITexture *color[] = { s_Color };
		for ( uint32 mip = 1; mip < mips; ++mip )
		{
			c.mip[0] = mip - 1;
			c.mip[1] = mip;
			c.mip[2] = MAX( 1, w >> ( mip - 1 ) );
			c.mip[3] = MAX( 1, h >> ( mip - 1 ) );
			Dispatch( native, ReduceColor, c, MAX( 1, w >> mip ), MAX( 1, h >> mip ), color, color );
		}
	}
	// The compact payload keeps direct-specular distance in a dedicated R16F target.
	c.mip[0] = gbuffer.specularDistance != gbuffer.environment;
	{
		PIXEVENT( context, "SSR trace" );
		ITexture *inputs[] = { s_Depth[current], s_Color, gbuffer.normal, gbuffer.specular, scene.stencil,
			gbuffer.response, scene.depth, ambient ? s_AO.ambientOcclusion : nullptr, gbuffer.environment,
			gbuffer.directSpecular, gbuffer.specularDistance };
		ITexture *outputs[] = { s_Trace, s_Ray };
		Dispatch( native, denseRaw ? RawTrace : sparse ? SparseTrace : Trace, c, traceWidth, traceHeight, inputs, outputs );
	}
	if ( !denseRaw )
	{
		PIXEVENT( context, "SSR resolve" );
		ITexture *inputs[] = { s_Trace, s_Ray, gbuffer.normal, gbuffer.specular, scene.stencil, gbuffer.response,
			scene.depth, gbuffer.environment, gbuffer.directSpecular, gbuffer.specularDistance };
		ITexture *outputs[] = { sparse ? s_Color : s_Resolve, s_ResolveAux };
		Dispatch( native, sparse ? Expand : Resolve, c, sparse ? w : resolveWidth, sparse ? h : resolveHeight,
			inputs, outputs );
	}
	if ( !raw )
	{
		PIXEVENT( context, "SSR composite" );
		ITexture *inputs[] = { s_Resolve, s_ResolveAux, gbuffer.normal, gbuffer.specular, scene.stencil,
			gbuffer.environment, gbuffer.response, scene.depth, gbuffer.directSpecular, s_History[previous],
			s_HistoryAux[previous], s_Depth[previous], velocity };
		// Trace was the last reader of mip zero. It now holds the delta; forward samples only mips 1 and up.
		ITexture *outputs[] = { s_Color, s_History[current], s_HistoryAux[current] };
		Dispatch( native, Composite, c, w, h, inputs, outputs );
	}
	ITexture *delta = denseRaw ? s_Trace : s_Color;
	if ( debug )
		context->CopyTextureToRenderTargetEx( 0, delta, &local, &rect );
	else
	{
		s_ApplyDelta->SetTextureValue( delta );
		s_ApplyOrigin->SetVecValue( float( rect.x ), float( rect.y ), 0.f, 0.f );
		context->DrawScreenSpaceRectangle( s_Apply, 0, 0, w, h, 0, 0, w - 1, h - 1, w, h );
	}
	if ( raw )
	{
		native.SetSceneTexture( kRawToken, delta );
		s_HasRaw = true;
	}
	if ( forward && mips > 1 )
	{
		s_Forward = MakeForward( c, profile, debug );
		s_ForwardDepth = s_Depth[current];
	}
	s_Next = previous;
	if ( !raw )
	{
		s_PreviousFrame = frame;
		s_PreviousRect = rect;
		memcpy( s_PreviousWorldToClip, c.worldToClip, sizeof( s_PreviousWorldToClip ) );
	}
}

void SSRDX12_BeginForward( IMatRenderContext *context, IMatRenderContextDX12 &native, bool viewModel )
{
	const bool ao = viewModel && s_AO.viewModel && s_AO.ambientOcclusion && s_AO.width > 0 && s_AO.height > 0;
	if ( !s_ForwardDepth && !ao )
		return;
	ForwardConstants f{};
	if ( s_ForwardDepth )
	{
		f = s_Forward;
		TextureViewDX12 color;
		color.firstMip = 1;
		native.SetSceneTextureView( kForwardColorToken, s_Color, color );
		native.SetSceneTexture( kDepthToken, s_ForwardDepth );
	}
	else
	{
		int x, y, w, h;
		context->GetViewport( x, y, w, h );
		f.viewport[0] = float( x );
		f.viewport[1] = float( y );
		f.viewport[2] = float( MAX( 1, w ) );
		f.viewport[3] = float( MAX( 1, h ) );
	}
	if ( ao )
	{
		f.control[0] |= kForwardAO | ( s_AO.packed ? kAOPacked : 0u );
		f.control[1] = uint32( s_AO.width ) | ( uint32( s_AO.height ) << 16 );
		native.SetSceneTexture( kAOToken, s_AO.ambientOcclusion );
	}
	native.SetSceneConstants( kForwardBlock, &f, sizeof( f ) );
	s_ForwardPublished = true;
}

void SSRDX12_EndForward( IMatRenderContextDX12 &native )
{
	if ( !s_ForwardPublished )
		return;
	native.SetSceneTexture( kForwardColorToken, nullptr );
	native.SetSceneTexture( kDepthToken, nullptr );
	native.SetSceneTexture( kAOToken, nullptr );
	native.SetSceneConstants( kForwardBlock, nullptr, 0 );
	s_ForwardPublished = false;
}
