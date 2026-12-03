// Owns native sky admission/restoration and the opaque PBR guide attachments.
#include "cbase.h"
#include "scene_passes_dx12.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imesh.h"
#include "materialsystem/MaterialSystemUtil.h"
#include "../../materialsystem/mod_impl/imatgpu_dx12.h"
#include "tier0/memdbgon.h"

namespace
{
constexpr uint8 kSkyStencil = 0x40;
constexpr uint8 kValidGBufferStencil = 0x80;
constexpr uint32 kGuideFlags = RenderTargetDescDX12::MatchSceneSamples | RenderTargetDescDX12::ClearAlphaZero;

ConVar r_depth_prepass( "r_depth_prepass", "1", FCVAR_ARCHIVE,
	"DX12: replay main-view opaque geometry into depth before shading", true, 0, true, 1 );
ConVar r_color_precision( "r_color_precision", "0", FCVAR_ARCHIVE,
	"SSR G-buffer payload: 0 RGBA16F, 1 R11G11B10F with separate R16F light distance", true, 0, true, 1 );

// Owned by the client render producer; the context queues leased textures and draw material values.
IMaterialSystemDX12 *s_pSceneSystem;
IMaterial *s_pSkyDepth[2];
CTextureReference s_Normal, s_Specular, s_Albedo, s_Distance;
CTextureReference s_Payload[2][3];
GBufferTargetsDX12 s_Guides;

ITexture *CreateGuideTarget( const char *name, ImageFormat format, uint32 flags = 0, bool deferred = false )
{
	return s_pSceneSystem->CreateRenderTarget( { name, 1, 1, RT_SIZE_FULL_FRAME_BUFFER, format,
		MATERIAL_RT_DEPTH_NONE, TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_POINTSAMPLE,
		deferred ? CREATERENDERTARGETFLAGS_TEMP : 0u, kGuideFlags | flags } );
}

bool EnsureSSRTargets( bool compact )
{
	auto &payload = s_Payload[compact];
	if ( payload[0].IsValid() && payload[1].IsValid() && payload[2].IsValid() &&
		( !compact || s_Distance.IsValid() ) )
		return true;

	static constexpr const char *kNames[2][3] = {
		{ "_rt_PbrSsrEnvironment", "_rt_PbrSsrResponse", "_rt_PbrSsrSpecular" },
		{ "_rt_PbrSsrEnvironmentCompact", "_rt_PbrSsrResponseCompact", "_rt_PbrSsrSpecularCompact" },
	};
	const MaterialLock_t lock = materials->Lock();
	materials->OverrideRenderTargetAllocation( true );
	const auto format = compact ? IMAGE_FORMAT_R11G11B10F : IMAGE_FORMAT_RGBA16161616F;
	for ( int i = 0; i < ARRAYSIZE( payload ); ++i )
		if ( !payload[i].IsValid() )
			payload[i].Init( CreateGuideTarget( kNames[compact][i], format, 0, true ) );
	if ( compact && !s_Distance.IsValid() )
		s_Distance.Init( CreateGuideTarget( "_rt_PbrSsrDistance", IMAGE_FORMAT_R16F, 0, true ) );
	materials->OverrideRenderTargetAllocation( false );
	materials->Unlock( lock );
	return payload[0].IsValid() && payload[1].IsValid() && payload[2].IsValid() &&
		( !compact || s_Distance.IsValid() );
}

void DrawSkyDepth( IMatRenderContext *context, IMatRenderContextDX12 *native, bool restore )
{
	StencilStateDX12 stencil;
	stencil.enable = true;
	stencil.reference = stencil.testMask = stencil.writeMask = kSkyStencil;
	stencil.comparison = restore ? SHADER_STENCILFUNC_EQUAL : SHADER_STENCILFUNC_ALWAYS;
	stencil.depthFail = restore ? SHADER_STENCILOP_KEEP : SHADER_STENCILOP_ZERO;
	stencil.pass = restore ? SHADER_STENCILOP_ZERO : SHADER_STENCILOP_SET_TO_REFERENCE;
	native->OverrideStencil( &stencil );

	// The admission sweep touches all depth samples, including the region outside a scaled viewport.
	const auto &scene = native->GetSceneTargets();
	context->PushRenderTargetAndViewport( nullptr, 0, 0, scene.width, scene.height );
	SceneDX12_DrawFullscreen( context, s_pSkyDepth[restore] );
	context->PopRenderTargetAndViewport();
}
}

void SceneDX12_Init( IMaterialSystem *system )
{
	s_pSceneSystem = static_cast<IMaterialSystemDX12 *>( system->QueryInterface( MATERIALSYSTEM_DX12_INTERFACE_VERSION ) );
	if ( !s_pSceneSystem )
		return;
	for ( int i = 0; i < ARRAYSIZE( s_pSkyDepth ); ++i )
	{
		KeyValues *definition = new KeyValues( "SkyDepthDX12" );
		definition->SetInt( "$restore", i );
		s_pSkyDepth[i] = system->CreateMaterial( i ? "dx12/sky_restore" : "dx12/sky_admit", definition );
	}
	s_Normal.Init( CreateGuideTarget( "_rt_PbrNormal", IMAGE_FORMAT_RG1616 ) );
	s_Specular.Init( CreateGuideTarget( "_rt_PbrSpecular", IMAGE_FORMAT_RGBA8888 ) );
	s_Albedo.Init( CreateGuideTarget( "_rt_PbrAlbedo", IMAGE_FORMAT_RGBA8888, RenderTargetDescDX12::SRGBWrite, true ) );
}

void SceneDX12_Shutdown()
{
	for ( IMaterial *&material : s_pSkyDepth )
	{
		if ( material )
			material->DecrementReferenceCount();
		material = nullptr;
	}
	s_Normal.Shutdown();
	s_Specular.Shutdown();
	s_Albedo.Shutdown();
	SceneDX12_ReleaseSSRTargets();
	s_Guides = {};
	s_pSceneSystem = nullptr;
}

IMatRenderContextDX12 *SceneDX12_Context( IMatRenderContext *context )
{
	return s_pSceneSystem ? s_pSceneSystem->QueryRenderContext( context, MATRENDERCONTEXT_DX12_INTERFACE_VERSION ) : nullptr;
}

bool SceneDX12_DepthPrepassEnabled()
{
	return r_depth_prepass.GetBool();
}

void SceneDX12_DrawFullscreen( IMatRenderContext *context, IMaterial *material )
{
	context->Bind( material );
	IMesh *mesh = context->GetDynamicMesh( false );
	CMeshBuilder builder;
	builder.Begin( mesh, MATERIAL_TRIANGLES, 1 );
	builder.Position3f( -1, 1, 0 );
	builder.AdvanceVertex();
	builder.Position3f( 3, 1, 0 );
	builder.AdvanceVertex();
	builder.Position3f( -1, -3, 0 );
	builder.AdvanceVertex();
	builder.End( false, true );
}

void SceneDX12_BeginSkybox( IMatRenderContext *context, IMatRenderContextDX12 *native )
{
	DrawSkyDepth( context, native, false );
	StencilStateDX12 stencil;
	stencil.enable = true;
	stencil.comparison = SHADER_STENCILFUNC_EQUAL;
	stencil.reference = stencil.testMask = kSkyStencil;
	stencil.writeMask = 0;
	native->OverrideStencil( &stencil );
}

void SceneDX12_EndSkybox( IMatRenderContext *context, IMatRenderContextDX12 *native )
{
	DrawSkyDepth( context, native, true );
	native->OverrideStencil( nullptr );
}

void SceneDX12_ResetGBuffer()
{
	s_Guides = {};
}

void SceneDX12_ReleaseSSRTargets()
{
	s_Guides.environment = s_Guides.response = s_Guides.directSpecular = s_Guides.specularDistance = nullptr;
	s_Distance.Shutdown( true );
	for ( auto &payload : s_Payload )
		for ( auto &texture : payload )
			texture.Shutdown( true );
}

const GBufferTargetsDX12 &SceneDX12_GetGBufferTargets()
{
	return s_Guides;
}

void SceneDX12_SetGBufferStencil( IMatRenderContextDX12 *native, bool enable, bool valid )
{
	StencilStateDX12 stencil;
	stencil.enable = enable;
	stencil.reference = valid ? kValidGBufferStencil : 0;
	stencil.testMask = stencil.writeMask = kValidGBufferStencil;
	stencil.pass = SHADER_STENCILOP_SET_TO_REFERENCE;
	native->OverrideStencil( enable ? &stencil : nullptr );
}

bool SceneDX12_BeginGBuffer( IMatRenderContext *context, IMatRenderContextDX12 *native,
	bool ssr, unsigned guides, bool preserveAlbedo, bool viewModel )
{
	const auto &scene = native->GetSceneTargets();
	const bool compact = r_color_precision.GetBool();
	ssr = ssr && scene.sampleCount == 1 && EnsureSSRTargets( compact );
	if ( !viewModel )
		SceneDX12_ResetGBuffer();
	if ( ssr )
		guides |= GBUFFER_GUIDE_NORMAL | GBUFFER_GUIDE_SPECULAR;
	if ( !guides || ( ( guides & GBUFFER_GUIDE_NORMAL ) && !s_Normal.IsValid() ) ||
		( ( guides & GBUFFER_GUIDE_SPECULAR ) && !s_Specular.IsValid() ) ||
		( ( guides & GBUFFER_GUIDE_ALBEDO ) && !s_Albedo.IsValid() ) )
		return false;

	ITexture *slots[8] = {};
	uint8 count = 1;
	if ( guides & GBUFFER_GUIDE_NORMAL )
	{
		s_Guides.normal = slots[1] = s_Normal;
		count = 2;
	}
	if ( guides & GBUFFER_GUIDE_SPECULAR )
	{
		s_Guides.specular = slots[2] = s_Specular;
		count = 3;
	}
	if ( ssr )
	{
		s_Guides.environment = slots[3] = s_Payload[compact][0];
		s_Guides.response = slots[4] = s_Payload[compact][1];
		s_Guides.directSpecular = slots[5] = s_Payload[compact][2];
		s_Guides.specularDistance = compact ? static_cast<ITexture *>( s_Distance ) : s_Guides.environment;
		if ( compact )
			slots[6] = s_Distance;
		count = compact ? 7 : 6;
	}
	const bool albedo = ( guides & GBUFFER_GUIDE_ALBEDO ) != 0;
	if ( albedo )
	{
		s_Guides.albedo = slots[7] = s_Albedo;
		count = 8;
	}

	ITexture *clear[5];
	int clearCount = 0;
	if ( ssr )
		for ( int i = 3; i < ( compact ? 7 : 6 ); ++i )
			clear[clearCount++] = slots[i];
	if ( albedo && !preserveAlbedo )
		clear[clearCount++] = slots[7];
	if ( clearCount )
	{
		context->PushRenderTargetAndViewport( clear[0] );
		for ( int i = 1; i < clearCount; ++i )
			context->SetRenderTargetEx( i, clear[i] );
		context->ClearColor4ub( 0, 0, 0, 0 );
		context->ClearBuffers( true, false, false );
		context->PopRenderTargetAndViewport();
	}
	for ( int i = 1; i < count; ++i )
		context->SetRenderTargetEx( i, slots[i] );
	auto pass = native->GetPassState();
	pass.gbufferTargetCount = count;
	native->SetPassState( pass );
	SceneDX12_SetGBufferStencil( native, true, true );
	return true;
}

void SceneDX12_EndGBuffer( IMatRenderContext *context, IMatRenderContextDX12 *native )
{
	auto pass = native->GetPassState();
	for ( int i = 1; i < pass.gbufferTargetCount; ++i )
		context->SetRenderTargetEx( i, nullptr );
	pass.gbufferTargetCount = 0;
	native->SetPassState( pass );
	SceneDX12_SetGBufferStencil( native, false, false );
}
