// Measure ordered flashlight inputs, then apply signed bounce to the world and hand depth ranges.
#include "mod_core.h"
#include "scene_effects.h"
#include "materialsystem/shaderapidx12/matsys_backend_dx12.h"

namespace materialsystem_mod
{
namespace
{
struct BounceHistoryDX12
{
	ITexture *textures[2];
	uint64 frame = ~0ull;
	uint32 identity = 0;
	int current = 0;
};

// Immediate recording owner; lifecycle changes drain all packets before touching this state.
BounceHistoryDX12 s_Histories[DX12_PBR_RESERVED_FLASHLIGHTS];
ProjectedLightDX12 s_Spots[DX12_PBR_RESERVED_FLASHLIGHTS];
uint32 s_SpotCount;
IComputeShader *s_BounceShaders[2];
ShaderAPITextureHandle_t s_ApplyHistories[DX12_PBR_RESERVED_FLASHLIGHTS];
uint32 s_ApplyCount;

ComputeView View( ITexture *texture, int frame = 0, bool srgb = false, uint32 mips = 1 )
{
	return texture ? ComputeView{ ComputeView::Kind::Texture, { texture, 0, mips, srgb, frame } } : ComputeView{};
}
} // namespace

void InitBounceTargets()
{
	for ( int i = 0; i < ARRAYSIZE( s_Histories ); ++i )
	{
		for ( int j = 0; j < 2; ++j )
		{
			auto *&texture = s_Histories[i].textures[j];
			if ( texture )
				continue;
			char name[40];
			V_snprintf( name, sizeof( name ), "_rt_FlashlightBounce%d_%d", i, j );
			texture = MaterialSystem().CreateRenderTarget( { name, 16, 5, RT_SIZE_LITERAL, IMAGE_FORMAT_RGBA32323232F,
			    MATERIAL_RT_DEPTH_NONE, TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT, 0, RenderTargetDescDX12::AllowUAV } );
			RetainTexture( texture );
		}
	}
}

void RestoreBounceShaders()
{
	for ( int msaa = 0; msaa < ARRAYSIZE( s_BounceShaders ); ++msaa )
		s_BounceShaders[msaa] = TextureBackend().LoadComputeShader( "flashlight_bounce_cs51", msaa, 0 );
}

void ReleaseBounceShaders()
{
	for ( auto *&shader : s_BounceShaders )
	{
		if ( shader )
			shader->Release();
		shader = nullptr;
	}
	for ( auto &history : s_Histories )
		history.frame = ~0ull;
	s_ApplyCount = 0;
}

void ShutdownBounceTargets()
{
	ReleaseBounceShaders();
	for ( uint32 i = 0; i < s_SpotCount; ++i )
		ReleaseTexture( s_Spots[i].cookie );
	s_SpotCount = 0;
	for ( auto &history : s_Histories )
	{
		for ( auto *texture : history.textures )
			ReleaseTexture( texture );
		history = {};
	}
}

void CMatRenderContext::SetProjectedLights( const ProjectedLightDX12 *lights, uint32 count )
{
	Assert( count <= DX12_PBR_MAX_PROJECTED_LIGHTS );
	g_pShaderAPI->FlushBufferedPrimitives();
	DX12ProjectedLightDesc records[DX12_PBR_MAX_PROJECTED_LIGHTS];
	ShaderAPITextureHandle_t cookies[DX12_PBR_MAX_PROJECTED_LIGHTS], depths[DX12_PBR_MAX_PROJECTED_LIGHTS];
	uint32 spots = 0;
	for ( uint32 i = 0; i < count; ++i )
	{
		const auto &input = lights[i];
		records[i] = input.light;
		cookies[i] = TextureHandle( input.cookie, input.cookieFrame );
		depths[i] = TextureHandle( input.depth );
		if ( !( input.light.flags >> 8 ) || spots == ARRAYSIZE( s_Spots ) )
			continue;
		auto &spot = s_Spots[spots];
		if ( spots >= s_SpotCount || spot.cookie != input.cookie )
		{
			RetainTexture( input.cookie );
			if ( spots < s_SpotCount )
				ReleaseTexture( spot.cookie );
		}
		spot = { input.light, input.cookie, nullptr, input.cookieFrame };
		++spots;
	}
	for ( uint32 i = spots; i < s_SpotCount; ++i )
		ReleaseTexture( s_Spots[i].cookie );
	s_SpotCount = spots;
	TextureBackend().SetSceneProjectedLights( records, cookies, depths, count );
}

void CMatRenderContext::DrawSceneBounce( bool viewModel )
{
	Flush( false );
	auto &backend = TextureBackend();
	if ( viewModel )
	{
		backend.ApplySceneBounce( true, s_ApplyHistories, s_ApplyCount );
		return;
	}

	BounceViewDX12 view;
	if ( !backend.BeginSceneBounce( view ) )
		return;
	s_ApplyCount = 0;
	auto *shader = s_BounceShaders[view.camera.control[1] > 1];
	if ( !s_SpotCount || !shader )
		return;

	const auto &scene = GetSceneTargets();
	BeginPIXEvent( 0, "Flashlight bounce measure" );
	for ( uint32 i = 0; i < s_SpotCount; ++i )
	{
		const auto &spot = s_Spots[i];
		auto &history = s_Histories[i];
		const int write = history.current ^ 1;
		if ( !history.textures[write] || !history.textures[history.current] )
			continue;
		const auto cb = MakeBounceConstants( view, spot.light,
		    history.identity == spot.light.flags && history.frame + 1 == view.frame );
		const ComputeView srvs[] = { View( scene.color ), View( scene.depth ), View( scene.normal ), View( scene.stencil ),
		    View( spot.cookie, spot.cookieFrame, true, 0 ), View( history.textures[history.current] ), View( scene.albedo ) };
		const auto output = View( history.textures[write] );
		if ( DispatchSceneCompute( shader, { srvs, &output, ARRAYSIZE( srvs ), 1 }, { &cb, sizeof( cb ) }, { 4, 4, 1 } ) )
		{
			history.current = write;
			history.identity = spot.light.flags;
			history.frame = view.frame;
			s_ApplyHistories[s_ApplyCount++] = TextureHandle( history.textures[write] );
		}
	}
	EndPIXEvent();
	backend.ApplySceneBounce( false, s_ApplyHistories, s_ApplyCount );
}
} // namespace materialsystem_mod
