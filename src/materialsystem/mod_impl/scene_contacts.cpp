// Produce Bend contact masks between private depth replay and the corresponding receiver draws.
#include "mod_core.h"
#include "scene_contact_dispatch.h"
#include "scene_effects_dx12.h"

namespace materialsystem_mod
{
namespace
{
// Lifecycle changes drain the queue first. Only the immediate recording owner uses these during a view.
CSceneEffectTarget s_ContactMasks[1 + kSceneLocalContacts];
IComputeShader *s_ContactShaders[2];
}

void RestoreContactShaders()
{
	for ( int msaa = 0; msaa < ARRAYSIZE( s_ContactShaders ); ++msaa )
		s_ContactShaders[msaa] = TextureBackend().LoadComputeShader( "bend_screen_space_shadow_cs51", 0, msaa );
}

void ReleaseContactResources()
{
	for ( auto &mask : s_ContactMasks )
		mask.Release();
	for ( auto *&shader : s_ContactShaders )
	{
		if ( shader )
			shader->Release();
		shader = nullptr;
	}
}

void CMatRenderContext::BeginSceneContacts( bool viewModel, bool reuseDepth )
{
	Flush( false );
	auto &backend = TextureBackend();
	backend.PrepareSceneContactDepth();
	backend.BeginSceneContacts( viewModel, reuseDepth );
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
		const auto dispatchMask = [&]( int slot, const float light[4] ) -> ShaderAPITextureHandle_t
		{
			static const char *const names[] = { "_rt_SunContact", "_rt_LocalContact0", "_rt_LocalContact1",
				"_rt_LocalContact2", "_rt_LocalContact3" };
			static_assert( ARRAYSIZE( names ) == ARRAYSIZE( s_ContactMasks ) );
			// Allocate only when this mask is first needed, then keep it until the extent changes.
			auto &target = s_ContactMasks[slot];
			if ( !target.Resize( view.width, view.height, IMAGE_FORMAT_R32F, RenderTargetDescDX12::AllowUAV,
					names[slot] ) )
				return 0;
			const ComputeView output{ ComputeView::Kind::Texture, { target.Texture(), 0, 1, false, 0 } };
			const ComputeBindings bindings{ &depth, &output, 1, 1 };
			const bool recorded = DispatchContactWaves( view, light, [&]( ConstantBytes cb, GroupCount groups )
			    {
				    return DispatchSceneCompute( shader, bindings, cb, groups );
			    } );
			return recorded ? target.Handle() : 0;
		};
		if ( view.sun )
			masks.sun = dispatchMask( 0, view.towardSun );
		for ( int i = 0; i < view.count; ++i )
		{
			masks.local[i] = dispatchMask( i + 1, view.origins[i] );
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
