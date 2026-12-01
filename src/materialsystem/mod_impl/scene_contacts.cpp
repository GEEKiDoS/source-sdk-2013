// Produce Bend contact masks between private depth replay and the corresponding receiver draws.
#include "mod_core.h"
#include "scene_contact_dispatch.h"
#include "materialsystem/shaderapidx12/matsys_backend_dx12.h"

namespace materialsystem_mod
{
namespace
{
// Lifecycle changes drain the queue first. Only the immediate recording owner uses these during a view.
ITexture *s_ContactMasks[1 + kSceneLocalContacts];
IComputeShader *s_ContactShaders[2];
}

void InitContactTargets()
{
	static const char *const names[] = { "_rt_SunContact", "_rt_LocalContact0", "_rt_LocalContact1",
	    "_rt_LocalContact2", "_rt_LocalContact3" };
	static_assert( ARRAYSIZE( names ) == ARRAYSIZE( s_ContactMasks ) );
	for ( int i = 0; i < ARRAYSIZE( names ); ++i )
	{
		if ( s_ContactMasks[i] )
			continue;
		s_ContactMasks[i] = MaterialSystem().CreateRenderTarget( { names[i], 1, 1, RT_SIZE_FULL_FRAME_BUFFER,
		    IMAGE_FORMAT_R32F, MATERIAL_RT_DEPTH_NONE, TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT, 0,
		    RenderTargetDescDX12::AllowUAV } );
		RetainTexture( s_ContactMasks[i] );
	}
}

void RestoreContactShaders()
{
	for ( int msaa = 0; msaa < ARRAYSIZE( s_ContactShaders ); ++msaa )
		s_ContactShaders[msaa] = TextureBackend().LoadComputeShader( "bend_screen_space_shadow_cs51", 0, msaa );
	TextureBackend().PrepareSceneContactDepth();
}

void ReleaseContactShaders()
{
	for ( auto *&shader : s_ContactShaders )
	{
		if ( shader )
			shader->Release();
		shader = nullptr;
	}
}

void ShutdownContactTargets()
{
	ReleaseContactShaders();
	for ( auto *&mask : s_ContactMasks )
	{
		ReleaseTexture( mask );
		mask = nullptr;
	}
}

void CMatRenderContext::BeginSceneContacts( bool viewModel, bool reuseDepth )
{
	Flush( false );
	TextureBackend().BeginSceneContacts( viewModel, reuseDepth );
}

void CMatRenderContext::EndSceneContacts()
{
	Flush( false );
	auto &backend = TextureBackend();
	ContactViewDX12 view;
	if ( !backend.FinishSceneContactDepth( view ) )
		return;

	ContactMasksDX12 masks{};
	auto *shader = s_ContactShaders[view.samples > 1];
	if ( shader )
	{
		const ComputeView depth{ ComputeView::Kind::Texture, { GetSceneTargets().contactDepth, 0, 1, false, 0 } };
		const auto dispatchMask = [&]( ITexture *target, const float light[4] ) -> ShaderAPITextureHandle_t
		{
			if ( !target )
				return 0;
			const ComputeView output{ ComputeView::Kind::Texture, { target, 0, 1, false, 0 } };
			const ComputeBindings bindings{ &depth, &output, 1, 1 };
			const bool recorded = DispatchContactWaves( view, light, [&]( ConstantBytes cb, GroupCount groups )
			    {
				    return DispatchSceneCompute( shader, bindings, cb, groups );
			    } );
			return recorded ? TextureHandle( target ) : 0;
		};
		if ( view.sun )
			masks.sun = dispatchMask( s_ContactMasks[0], view.towardSun );
		for ( int i = 0; i < view.count; ++i )
		{
			masks.local[i] = dispatchMask( s_ContactMasks[i + 1], view.origins[i] );
			if ( masks.local[i] )
				masks.lightIds[i] = view.lightIds[i] + 1;
		}
	}
	backend.PublishSceneContacts( masks );
}

void CMatRenderContext::EndSceneViewModelContacts()
{
	TextureBackend().EndSceneViewModelContacts();
}
} // namespace materialsystem_mod
