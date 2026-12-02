//========= Copyright Valve Corporation, All rights reserved. ============//
// Native L4D2 glow GPU passes, C:10273210 / C:102755F0.
// No SDK2013 CGlowObjectManager, bloom replacement, particles, or render color.

#include "cbase.h"
#include "c_baseanimating.h"
#include "view.h"
#include "l4d2/effects/terror_glow_render.h"
#include "l4d2/player/c_terrorplayer.h"
#include "l4d2/effects/terror_glow_scene.h"
#include "l4d2/effects/terror_glow_policy.h"
#include "l4d2/clientmode_terror.h"
#include "postprocess_dx12.h"
#include "../../../../materialsystem/mod_impl/imatgpu_dx12.h"
#include "view_shared.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/MaterialSystemUtil.h"
#include "filesystem.h"
#include "tier1/KeyValues.h"
#include "istudiorender.h"
#include "model_types.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

#pragma float_control( precise, on, push )
static ConVar cl_glow_blur_scale( "cl_glow_blur_scale", "3", 0x00004008,
	"Controls the size of the halo shown around players and usable items" );
namespace
{
int s_GlowDrawDepth = 0;
// Screen-space union of actual color submissions, not all registered glows.
// These bounds do not use depth or PVS: outlines can be visible through walls.
struct GlowRegion_t
{
	float left, top, right, bottom;
};
static GlowRegion_t *s_pColorRegion;

static void IncludeGlowBounds( C_BaseEntity *pEntity )
{
	GlowRegion_t &region = *s_pColorRegion;
	Vector lo, hi;
	pEntity->GetRenderBoundsWorldspace( lo, hi );
	if ( engine->CullBox( lo, hi ) )
		return;
	const VMatrix &matrix = engine->WorldToScreenMatrix();
	for ( int i = 0; i < 8; ++i )
	{
		Vector4D corner( ( i & 1 ) ? hi.x : lo.x, ( i & 2 ) ? hi.y : lo.y, ( i & 4 ) ? hi.z : lo.z, 1.f );
		Vector4D clip;
		matrix.V4Mul( corner, clip );
		if ( !( clip.w > 0.001f ) )
		{
			// A near-plane crossing cannot be bounded by projected corners.
			region.left = region.top = 0.f;
			region.right = region.bottom = 1.f;
			return;
		}
		const float x = Clamp( 0.5f + 0.5f * clip.x / clip.w, 0.f, 1.f );
		const float y = Clamp( 0.5f - 0.5f * clip.y / clip.w, 0.f, 1.f );
		region.left = MIN( region.left, x );
		region.top = MIN( region.top, y );
		region.right = MAX( region.right, x );
		region.bottom = MAX( region.bottom, y );
	}
}

static void ScissorGlow( IMatRenderContext *ctx, int w, int h, int renderWidth, int renderHeight )
{
	if ( !s_pColorRegion )
		return;
	// Downsample + the separable 13-tap quarter-size blur reach at most
	// 12 quarter texels per axis. Include linear footprints and jitter.
	const float dx = 64.f / renderWidth, dy = 64.f / renderHeight;
	ctx->SetScissorRect( MAX( 0, Floor2Int( ( s_pColorRegion->left - dx ) * w ) ),
		MAX( 0, Floor2Int( ( s_pColorRegion->top - dy ) * h ) ),
		MIN( w, Ceil2Int( ( s_pColorRegion->right + dx ) * w ) ),
		MIN( h, Ceil2Int( ( s_pColorRegion->bottom + dy ) * h ) ), true );
}
// Native flags are carried through game-owned submission, not an engine ABI
// extension. Nested explicit submissions restore the previous metadata only.
bool s_SkipEntityStencil = false;
class CScopedTerrorEntityStencil
{
public:
	explicit CScopedTerrorEntityStencil( int nativeFlags ) : m_previous( s_SkipEntityStencil )
	{
		s_SkipEntityStencil = ( nativeFlags & 0x800 ) != 0;
	}
	~CScopedTerrorEntityStencil() { s_SkipEntityStencil = m_previous; }
private:
	bool m_previous;
};


enum TerrorGlowMaterial_t
{
	GLOW_MATERIAL_COLOR,
	GLOW_MATERIAL_DOWNSAMPLE,
	GLOW_MATERIAL_BLUR_X,
	GLOW_MATERIAL_BLUR_Y,
	GLOW_MATERIAL_COMPOSITE,
	GLOW_MATERIAL_COUNT
};

// Bind the unchanged native VMT resources to their real game-owned shader
// implementations, as CTerrorPostMaterials does for the other native passes.
// Do not depend on an adapted loose VMT winning over the mounted original.
class CTerrorGlowMaterials : public CAutoGameSystem
{
public:
	CTerrorGlowMaterials() : CAutoGameSystem( "TerrorGlowMaterials" ) {}
	IMaterial *Get( TerrorGlowMaterial_t material )
	{
		if ( !m_Materials[material].IsValid() )
		{
			static const char *paths[GLOW_MATERIAL_COUNT] =
			{
				"materials/dev/glow_color.vmt",
				"materials/dev/glow_downsample.vmt",
				"materials/dev/glow_blur_x.vmt",
				"materials/dev/glow_blur_y.vmt",
				"materials/dev/halo_add_to_screen.vmt"
			};
			static const char *shaders[GLOW_MATERIAL_COUNT] =
			{
				"UnlitGeneric", "L4D2_Downsample_nohdr",
				"L4D2_BlurFilterX", "L4D2_BlurFilterY", "L4D2_HaloAdd"
			};
			static const char *names[GLOW_MATERIAL_COUNT] =
			{
				"__l4d2/glow_color", "__l4d2/glow_downsample",
				"__l4d2/glow_blur_x", "__l4d2/glow_blur_y", "__l4d2/halo_add_to_screen"
			};
			KeyValues *pDefinition = new KeyValues( shaders[material] );
			if ( !pDefinition->LoadFromFile( filesystem, paths[material], "GAME" ) )
			{
				static const char *originalNames[GLOW_MATERIAL_COUNT] =
				{
					"dev/glow_color", "dev/glow_downsample",
					"dev/glow_blur_x", "dev/glow_blur_y", "dev/halo_add_to_screen"
				};
				pDefinition->deleteThis();
				m_Materials[material].Init( originalNames[material], TEXTURE_GROUP_OTHER );
				return m_Materials[material];
			}
			pDefinition->SetName( shaders[material] );
			m_Materials[material].Init( names[material], pDefinition );
		}
		return m_Materials[material];
	}
	IMaterial *GetGlowCoverageMaterial( bool maskWrite )
	{
		CMaterialReference &material = maskWrite ? m_GlowMaskMaterial : m_GlowCompositeMaterial;
		if ( !material.IsValid() )
		{
			KeyValues *pDefinition = new KeyValues( "DX12_GlowComposite" );
			if ( !maskWrite )
			{
				// Keep the mounted native material's blend and colour-space policy.
				pDefinition->LoadFromFile( filesystem, "materials/dev/halo_add_to_screen.vmt", "GAME" );
				pDefinition->SetName( "DX12_GlowComposite" );
				pDefinition->SetString( "$coveragetexture", "_rt_L4D2GlowCoverage" );
			}
			pDefinition->SetInt( "$maskwrite", maskWrite ? 1 : 0 );
			material.Init( maskWrite ? "__l4d2/glow_coverage" : "__l4d2/glow_composite", pDefinition );
		}
		return material;
	}
	ITexture *GetGlowCoverage()
	{
		return m_GlowCoverage;
	}
	void CreateRenderTargets( IMaterialSystem *pMaterialSystem )
	{
		if ( !m_GlowCoverage.IsValid() )
			m_GlowCoverage.Init( pMaterialSystem->CreateNamedRenderTargetTextureEx2( "_rt_L4D2GlowCoverage",
				1, 1, RT_SIZE_FULL_FRAME_BUFFER, IMAGE_FORMAT_I8, MATERIAL_RT_DEPTH_SHARED,
				TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_POINTSAMPLE, kRenderTargetClearWhiteDX12 ) );
	}
	void ShutdownRenderTargets()
	{
		m_GlowCoverage.Shutdown();
	}
	virtual void Shutdown() override
	{
		for ( int i = 0; i < GLOW_MATERIAL_COUNT; ++i )
			m_Materials[i].Shutdown();
		m_GlowMaskMaterial.Shutdown();
		m_GlowCompositeMaterial.Shutdown();
		m_GlowCoverage.Shutdown();
	}

private:
	CMaterialReference m_Materials[GLOW_MATERIAL_COUNT];
	CMaterialReference m_GlowMaskMaterial;
	CMaterialReference m_GlowCompositeMaterial;
	CTextureReference m_GlowCoverage;
};
static CTerrorGlowMaterials g_TerrorGlowMaterials;

ITexture *RequireNativeTarget( const char *pName )
{
	return materials->FindTexture( pName, TEXTURE_GROUP_RENDER_TARGET );
}

void SetTargetViewport( IMatRenderContext *pContext, ITexture *pTarget, int width, int height )
{
	// Native helper C:102718B0. Preserve render-target storage size; only the
	// active viewport changes, including the full-size clear before subviews.
	pContext->SetRenderTarget( pTarget );
	pContext->Viewport( 0, 0, width, height );
}

void PrepareQuarterTarget( IMatRenderContext *pContext, ITexture *pTarget, int width, int height )
{
	if ( pTarget->GetActualWidth() != width || pTarget->GetActualHeight() != height )
	{
		SetTargetViewport( pContext, pTarget, pTarget->GetActualWidth(), pTarget->GetActualHeight() );
		pContext->ClearColor4ub( 0, 0, 0, 0 );
		pContext->ClearBuffers( true, false, false );
	}
	SetTargetViewport( pContext, pTarget, width, height );
}
}
// Render targets must exist inside the engine's render-target allocation block. The glow materials stay lazy:
// this runs before the client's material and filesystem interfaces are connected.
void TerrorGlow_CreateRenderTargets( IMaterialSystem *pMaterialSystem, IMaterialSystemHardwareConfig *pHardwareConfig )
{
	const char *shaderDLL = pHardwareConfig ? pHardwareConfig->GetShaderDLLName() : nullptr;
	if ( pMaterialSystem && shaderDLL && !V_stricmp( shaderDLL, "stdshader_dx12" ) )
		g_TerrorGlowMaterials.CreateRenderTargets( pMaterialSystem );
}

void TerrorGlow_ShutdownRenderTargets()
{
	g_TerrorGlowMaterials.ShutdownRenderTargets();
}

int TerrorModel_DrawModel( C_BaseEntity *pEntity, int nativeFlags )
{
	CScopedTerrorEntityStencil scope( nativeFlags );
	return pEntity->DrawModel( nativeFlags & ~0x800 );
}

bool TerrorModel_SkipEntityStencil()
{
	return s_SkipEntityStencil;
}

void TerrorGlow_DrawModel( C_BaseEntity *pEntity, unsigned char instanceAlpha, int nativeFlags )
{
	CScopedTerrorEntityStencil scope( nativeFlags );
	// C:10045F00 consumes instance alpha only for brush models.
	// C:10030150 never dereferences it for studio models; global render
	// blend remains the caller's (player=1, Witch=alpha, death model=.5).
	C_TerrorPlayer *player = pEntity->IsPlayer() ? ToTerrorPlayer( pEntity ) : NULL;
	const bool ordinaryPlayerDraw = player && ( nativeFlags & STUDIO_RENDER ) && !( nativeFlags & 0x40000000 );
	if ( ordinaryPlayerDraw )
	{
		// C:258570 stamps even the grouped zero-alpha player rejection.
		player->MarkGlowDrawFrame( 0 );
		if ( instanceAlpha == 0 ) return;
	}
	const bool stencil = ordinaryPlayerDraw && !TerrorModel_SkipEntityStencil() &&
		TerrorGlow_ApplyPlayerStencil( player );
	if ( pEntity->GetModel() && modelinfo->GetModelType( pEntity->GetModel() ) == mod_brush )
		render->SetBlend( ( nativeFlags & 0x40000000 ) ? 1.0f : instanceAlpha * 0.0039215689f );
	++s_GlowDrawDepth;
	if ( s_pColorRegion )
		IncludeGlowBounds( pEntity );
	pEntity->DrawModel( STUDIO_RENDER | ( nativeFlags & STUDIO_WIREFRAME ) );
	--s_GlowDrawDepth;
	if ( stencil ) TerrorGlow_EndStencilMask();
}

bool TerrorGlow_DrawStudioModel( ClientModelRenderInfo_t *pInfo,
	DrawModelState_t *pState, matrix3x4_t *pBoneToWorld )
{
	if ( !s_GlowDrawDepth )
		return false;
	if ( !pState )
		return true;

	// DrawModelSetup has performed the real target model/LOD/bone work.
	// Existing virtual game checks and pre/post callbacks remain intact.
	// Bypass engine lighting/flex/decal work as native flags 0x10000600
	// request; do not pass those incompatible bits to the target engine.
	DrawModelInfo_t info;
	info.m_pStudioHdr = pState->m_pStudioHdr;
	info.m_pHardwareData = pState->m_pStudioHWData;
	info.m_Decals = STUDIORENDER_DECAL_INVALID;
	info.m_Skin = pInfo->skin;
	info.m_Body = pInfo->body;
	info.m_HitboxSet = pInfo->hitboxset;
	info.m_pClientEntity = pState->m_pRenderable;
	info.m_Lod = pState->m_lod;
	info.m_pColorMeshes = NULL;
	info.m_bStaticLighting = false;
	info.m_nLocalLightCount = 0;
	for ( int i = 0; i < ARRAYSIZE( info.m_vecAmbientCube ); ++i )
		info.m_vecAmbientCube[i].Init();

	Vector color;
	render->GetColorModulation( color.Base() );
	g_pStudioRender->SetViewState( CurrentViewOrigin(), CurrentViewRight(),
		CurrentViewUp(), CurrentViewForward() );
	g_pStudioRender->SetColorModulation( color.Base() );
	g_pStudioRender->SetAlphaModulation( render->GetBlend() );
	g_pStudioRender->DrawModel( NULL, info, pBoneToWorld, NULL, NULL, pInfo->origin,
		pState->m_drawFlags | STUDIORENDER_DRAW_NO_FLEXES );
	return true;
}

void TerrorGlow_BeginColorBuffer( const CViewSetup &view )
{
	CMatRenderContextPtr pContext( materials );
	pContext->PushRenderTargetAndViewport();
	SetTargetViewport( pContext, RequireNativeTarget( "_rt_FullFrameFB" ), view.width, view.height );
	pContext->ClearColor4ub( 0, 0, 0, 0 );
	pContext->ClearBuffers( true, false, false );
	g_pStudioRender->ForcedMaterialOverride( g_TerrorGlowMaterials.Get( GLOW_MATERIAL_COLOR ) );
}

void TerrorGlow_EndColorBuffer()
{
	CMatRenderContextPtr pContext( materials );
	pContext->PopRenderTargetAndViewport();
}

void TerrorGlow_BeginStencilMask( int reference, bool replaceOnZFail, unsigned int writeMask )
{
	CMatRenderContextPtr pContext( materials );
	pContext->SetStencilEnable( true );
	pContext->SetStencilFailOperation( STENCILOPERATION_KEEP );
	pContext->SetStencilZFailOperation( replaceOnZFail ? STENCILOPERATION_REPLACE : STENCILOPERATION_KEEP );
	pContext->SetStencilPassOperation( STENCILOPERATION_REPLACE );
	pContext->SetStencilCompareFunction( STENCILCOMPARISONFUNCTION_ALWAYS );
	pContext->SetStencilReferenceValue( reference );
	pContext->SetStencilTestMask( 0xffffffff );
	pContext->SetStencilWriteMask( writeMask );
}

void TerrorGlow_EndStencilMask()
{
	// Native ShaderStencilState_t default from C:1002B480.
	CMatRenderContextPtr pContext( materials );
	pContext->SetStencilEnable( false );
	pContext->SetStencilFailOperation( STENCILOPERATION_KEEP );
	pContext->SetStencilZFailOperation( STENCILOPERATION_KEEP );
	pContext->SetStencilPassOperation( STENCILOPERATION_KEEP );
	pContext->SetStencilCompareFunction( STENCILCOMPARISONFUNCTION_ALWAYS );
	pContext->SetStencilReferenceValue( 0 );
	pContext->SetStencilTestMask( 0xffffffff );
	pContext->SetStencilWriteMask( 0xffffffff );
}

void TerrorGlow_Composite( const CViewSetup &view, float blurScale, float compositeScale )
{
	// Custom shaders retain the original contract; stock shaders stay intact.
	IMaterial *pDownsample = g_TerrorGlowMaterials.Get( GLOW_MATERIAL_DOWNSAMPLE );
	IMaterial *pBlurX = g_TerrorGlowMaterials.Get( GLOW_MATERIAL_BLUR_X );
	IMaterial *pBlurY = g_TerrorGlowMaterials.Get( GLOW_MATERIAL_BLUR_Y );
	IMaterial *pComposite = g_TerrorGlowMaterials.Get( GLOW_MATERIAL_COMPOSITE );
	// Native dev/glow_blur_x/y supply INTEGER $kernel=1 in their VMTs.
	// Native does not look it up, rewrite it, or raise a contract Engine Error.

	ITexture *pFullFrame = RequireNativeTarget( "_rt_FullFrameFB" );
	ITexture *pSmall0 = RequireNativeTarget( "_rt_SmallFB0" );
	ITexture *pSmall1 = RequireNativeTarget( "_rt_SmallFB1" );
	const int width = view.width / 4;
	const int height = view.height / 4;
	CMatRenderContextPtr pContext( materials );
	// Push/pop below preserves the scene colour target and its viewport.
	int viewportX, viewportY, viewportWidth, viewportHeight;
	pContext->GetViewport( viewportX, viewportY, viewportWidth, viewportHeight );
	pContext->PushRenderTargetAndViewport();

	PrepareQuarterTarget( pContext, pSmall0, width, height );
	IMaterialVar *pBloomExp = pDownsample->FindVar( "$bloomexp", NULL, true );
	if ( pBloomExp )
		pBloomExp->SetFloatValue( 2.5f );
	IMaterialVar *pBloomSaturation = pDownsample->FindVar( "$bloomsaturation", NULL, true );
	if ( pBloomSaturation )
		pBloomSaturation->SetFloatValue( 1.0f );
	pContext->DrawScreenSpaceRectangle( pDownsample, 0, 0, width, height,
		0.0f, 0.0f, view.width - 4.0f, view.height - 4.0f,
		pFullFrame->GetActualWidth(), pFullFrame->GetActualHeight() );

	PrepareQuarterTarget( pContext, pSmall1, width, height );
	pContext->DrawScreenSpaceRectangle( pBlurX, 0, 0, width, height,
		0.0f, 0.0f, width - 1.0f, height - 1.0f,
		pSmall0->GetActualWidth(), pSmall0->GetActualHeight() );

	SetTargetViewport( pContext, pSmall0, width, height );
	pBlurY->FindVar( "$bloomamount", NULL, true )->SetFloatValue( blurScale );
	pContext->DrawScreenSpaceRectangle( pBlurY, 0, 0, width, height,
		0.0f, 0.0f, width - 1.0f, height - 1.0f,
		pSmall1->GetActualWidth(), pSmall1->GetActualHeight() );
	pContext->PopRenderTargetAndViewport();
	pComposite->FindVar( "$C0_X", NULL, true )->SetFloatValue( compositeScale );
	pComposite->FindVar( "$C0_Y", NULL, true )->SetFloatValue( 0.8f );

	// Under a temporal upscaler's render scale the scene depth/stencil holds the 3D view at render size (view.x/y/
	// width/height, the unscaled rect times the scale) while the composite runs over the reconstructed, unscaled
	// viewport. The interior mask is then built at render size and sampled scaled; a direct stencil test at output
	// size would read the wrong texels and halo every interior.
	const bool viewScaled = view.width != viewportWidth || view.height != viewportHeight;
	if ( PostProcessDX12_Active() || viewScaled )
	{
		ITexture *pCoverage = g_TerrorGlowMaterials.GetGlowCoverage();
		Assert( pCoverage && !pCoverage->IsError() );

		// MATERIAL_RT_DEPTH_SHARED resolves to SceneDepth/SceneDSV on DX12,
		// exactly as the native scene composite does. Clear colour only: stencil
		// still contains the jittered scene's native interior bits.
		pContext->PushRenderTargetAndViewport();
		SetTargetViewport( pContext, pCoverage, pCoverage->GetActualWidth(), pCoverage->GetActualHeight() );
		pContext->ClearColor4ub( 255, 255, 255, 255 );
		pContext->ClearBuffers( true, false, false );
		pContext->Viewport( view.x, view.y, view.width, view.height );
		pContext->SetStencilEnable( true );
		pContext->SetStencilFailOperation( STENCILOPERATION_KEEP );
		pContext->SetStencilZFailOperation( STENCILOPERATION_KEEP );
		pContext->SetStencilPassOperation( STENCILOPERATION_KEEP );
		pContext->SetStencilCompareFunction( STENCILCOMPARISONFUNCTION_NOTEQUAL );
		pContext->SetStencilReferenceValue( 0 );
		pContext->SetStencilTestMask( 0xfa );
		pContext->SetStencilWriteMask( 0 );
		ScissorGlow( pContext, view.width, view.height, view.width, view.height );
		pContext->DrawScreenSpaceRectangle( g_TerrorGlowMaterials.GetGlowCoverageMaterial( true ),
			0, 0, view.width, view.height, 0, 0, view.width - 1, view.height - 1,
			view.width, view.height );
		if ( s_pColorRegion )
			pContext->SetScissorRect( -1, -1, -1, -1, false );
		TerrorGlow_EndStencilMask();
		pContext->PopRenderTargetAndViewport();

		IMaterial *pGlowComposite = g_TerrorGlowMaterials.GetGlowCoverageMaterial( false );
		pGlowComposite->FindVar( "$C0_X", NULL, true )->SetFloatValue( compositeScale );
		// Coverage UV per output pixel: output pixel p reads coverage texel p * render/output scale.
		const float scaleX = (float)view.width / viewportWidth, scaleY = (float)view.height / viewportHeight;
		pGlowComposite->FindVar( "$coveragesize", NULL, true )->SetVecValue(
			scaleX / pCoverage->GetActualWidth(), scaleY / pCoverage->GetActualHeight(), 0.0f, 0.0f );
		// Preserve the native quarter-buffer UVs (including its -0.5 Y offset).
		// Coverage uses physical output pixel coordinates, not those UVs.
		ScissorGlow( pContext, viewportWidth, viewportHeight, view.width, view.height );
		pContext->DrawScreenSpaceRectangle( pGlowComposite, 0, 0, viewportWidth, viewportHeight,
			0.0f, -0.5f, width - 1.0f, height - 1.0f,
			pSmall1->GetActualWidth(), pSmall1->GetActualHeight() );
		if ( s_pColorRegion )
			pContext->SetScissorRect( -1, -1, -1, -1, false );
	}
	else
	{
		// Main-view stencil bits 1 and 3 suppress the interior. Bits0/2 are
		// deliberately excluded by the native 0xFA test mask. No stencil clear.
		pContext->SetStencilEnable( true );
		pContext->SetStencilFailOperation( STENCILOPERATION_KEEP );
		pContext->SetStencilZFailOperation( STENCILOPERATION_KEEP );
		pContext->SetStencilPassOperation( STENCILOPERATION_KEEP );
		pContext->SetStencilCompareFunction( STENCILCOMPARISONFUNCTION_EQUAL );
		pContext->SetStencilReferenceValue( 0 );
		pContext->SetStencilTestMask( 0xfa );
		pContext->SetStencilWriteMask( 0 );
		pContext->DrawScreenSpaceRectangle( pComposite, 0, 0, viewportWidth, viewportHeight,
			0.0f, -0.5f, width - 1.0f, height - 1.0f,
			pSmall1->GetActualWidth(), pSmall1->GetActualHeight() );
		TerrorGlow_EndStencilMask();
	}
}

bool TerrorGlow_IsModelPass()
{
	return s_GlowDrawDepth != 0;
}

// C:276460 ->2755F0. This is the real view entry, not an SDK glow-manager
// proxy. The native default-false UI suppression has a separate real writer.
void TerrorGlow_Render( const CViewSetup &view, int slot )
{
	if ( cl_glow_blur_scale.GetFloat() > 0.0f && TerrorGlow_ShouldRender( slot ) )
	{
		const float scale = TerrorGlow_GetCompositeScale( slot ) *
			static_cast< ClientModeTerrorNormal * >( GetClientModeNormal() )->GetTransitionFadeScale();
		if ( scale > 0.0000099999997f )
		{
			CViewSetup glowView = view;
			glowView.zFar = 9999999.0f;
			Frustum frustum;
			render->Push3DView( glowView, 0, NULL, frustum );
			g_pStudioRender->ForcedMaterialOverride( g_TerrorGlowMaterials.Get( GLOW_MATERIAL_COLOR ) );
			TerrorGlow_DrawStencil( glowView, slot );
			g_pStudioRender->ForcedMaterialOverride( NULL );
			if ( TerrorGlow_DrawColor( slot, false ) )
			{
				Vector color;
				render->GetColorModulation( color.Base() );
				const float blend = render->GetBlend();
				TerrorGlow_BeginColorBuffer( view );
				static ConVarRef compact( "mat_postfx_compact" );
				GlowRegion_t region = { 1.f, 1.f, 0.f, 0.f };
				if ( compact.GetBool() && PostProcessDX12_Active() && !view.x && !view.y )
					s_pColorRegion = &region;
				TerrorGlow_DrawColor( slot, true );
				g_pStudioRender->ForcedMaterialOverride( NULL );
				render->SetColorModulation( color.Base() );
				render->SetBlend( blend );
				TerrorGlow_EndColorBuffer();
				render->PopView( frustum );
				if ( !s_pColorRegion || ( region.left < region.right && region.top < region.bottom ) )
					TerrorGlow_Composite( view, cl_glow_blur_scale.GetFloat(), scale );
				s_pColorRegion = NULL;
			}
			else render->PopView( frustum );
		}
	}
}

#pragma float_control( pop )
