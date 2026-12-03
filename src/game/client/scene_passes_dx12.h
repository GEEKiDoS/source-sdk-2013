// Client-owned attachments and state for the opaque and deferred sky passes.
#pragma once

class IMaterial;
class IMaterialSystem;
class IMatRenderContext;
class IMatRenderContextDX12;
class ITexture;

struct GBufferTargetsDX12
{
	ITexture *normal, *specular, *albedo;
	ITexture *environment, *response, *directSpecular, *specularDistance;
};

enum GBufferGuideDX12 : unsigned
{
	GBUFFER_GUIDE_NORMAL = 1,
	GBUFFER_GUIDE_SPECULAR = 2,
	GBUFFER_GUIDE_ALBEDO = 4,
};

void SceneDX12_Init( IMaterialSystem *system );
void SceneDX12_Shutdown();
IMatRenderContextDX12 *SceneDX12_Context( IMatRenderContext *context );
bool SceneDX12_DepthPrepassEnabled();

// Native fullscreen triangle in the current viewport. Materials supply clip-space positions.
void SceneDX12_DrawFullscreen( IMatRenderContext *context, IMaterial *material );
void SceneDX12_BeginSkybox( IMatRenderContext *context, IMatRenderContextDX12 *native );
void SceneDX12_EndSkybox( IMatRenderContext *context, IMatRenderContextDX12 *native );
void SceneDX12_ResetGBuffer();
void SceneDX12_ReleaseSSRTargets();
const GBufferTargetsDX12 &SceneDX12_GetGBufferTargets();
bool SceneDX12_BeginGBuffer( IMatRenderContext *context, IMatRenderContextDX12 *native,
	bool ssr, unsigned guides, bool preserveAlbedo, bool viewModel = false );
void SceneDX12_EndGBuffer( IMatRenderContext *context, IMatRenderContextDX12 *native );
void SceneDX12_SetGBufferStencil( IMatRenderContextDX12 *native, bool enable, bool valid );
