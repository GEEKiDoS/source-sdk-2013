//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Expand the selected G-buffer channel into a texture and display it over the opaque scene.
//
//===========================================================================//
#include "cbase.h"
#include "pbr_debug_dx12.h"
#include "scene_passes_dx12.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "../../materialsystem/mod_impl/imatgpu_dx12.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

ConVar mat_pbr_showgbuffer( "mat_pbr_showgbuffer", "0", FCVAR_CHEAT, "DX12 PBR G-buffer debug view: 0 off, 1 world normals, 2 F0, 3 roughness, 4 albedo (requires flashlight bounce)", true, 0, true, 4 );

namespace
{
static bool s_bDX12 = false;
static bool s_bMaterialsReady = false;
static CTextureReference s_DebugTarget;
static IMaterial *s_pBlit = nullptr;
static IMaterialSystemDX12 *s_pNativeSystem = nullptr;
enum GBufferVar
{
	Normals, Specular, Stencil, Albedo, Output, View, GBufferVarCount
};
static const char *const s_GBufferVarNames[GBufferVarCount] =
{
	"$normals", "$specular", "$stencil", "$albedo", "$output", "$view"
};
struct GBufferMaterial
{
	CMaterialReference material;
	unsigned int tokens[GBufferVarCount] = {};

	IMaterialVar *Var( GBufferVar var )
	{
		return material->FindVarFast( s_GBufferVarNames[var], &tokens[var] );
	}

	void SetTexture( GBufferVar var, ITexture *texture )
	{
		if ( texture )
			Var( var )->SetTextureValue( texture );
		else
			Var( var )->SetUndefined();
	}
};
static GBufferMaterial s_DebugMaterials[2];

static void ReleaseMaterial( IMaterial *&pMaterial )
{
	if ( pMaterial )
	{
		pMaterial->DecrementReferenceCount();
		pMaterial = nullptr;
	}
}
}

void PBRDebugDX12_Init( IMaterialSystemHardwareConfig *pHardwareConfig )
{
	const char *shaderDLL = pHardwareConfig ? pHardwareConfig->GetShaderDLLName() : nullptr;
	s_bDX12 = shaderDLL && !V_stricmp( shaderDLL, "stdshader_dx12" );
	s_bMaterialsReady = false;
}

void PBRDebugDX12_CreateRenderTargets( IMaterialSystem *pMaterialSystem, IMaterialSystemHardwareConfig *pHardwareConfig )
{
	s_bMaterialsReady = false;
	const char *shaderDLL = pHardwareConfig ? pHardwareConfig->GetShaderDLLName() : nullptr;
	if ( !pMaterialSystem || !shaderDLL || V_stricmp( shaderDLL, "stdshader_dx12" ) )
		return;
	s_pNativeSystem = static_cast<IMaterialSystemDX12 *>(
	    pMaterialSystem->QueryInterface( MATERIALSYSTEM_DX12_INTERFACE_VERSION ) );
	if ( !s_pNativeSystem )
		return;
	constexpr char kDebugTarget[] = "_rt_PBRGBufferDebug";
	constexpr uint32 kFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_POINTSAMPLE;
	s_DebugTarget.Init( s_pNativeSystem->CreateRenderTarget( { kDebugTarget, 1, 1, RT_SIZE_FULL_FRAME_BUFFER,
	    IMAGE_FORMAT_RGBA8888, MATERIAL_RT_DEPTH_NONE, kFlags, 0, RenderTargetDescDX12::AllowUAV } ) );
	if ( !s_DebugTarget.IsValid() )
		return;

	bool computeReady = true;
	for ( int msaa = 0; msaa < ARRAYSIZE( s_DebugMaterials ); ++msaa )
	{
		KeyValues *keys = new KeyValues( "DX12_PBRGBufferDebug" );
		keys->SetInt( "$msaa", msaa );
		auto &pass = s_DebugMaterials[msaa];
		IMaterial *created = pMaterialSystem->CreateMaterial(
			msaa ? "dx12/pbr_gbuffer_debug_msaa" : "dx12/pbr_gbuffer_debug", keys );
		pass.material.Init( created );
		created->DecrementReferenceCount();
		if ( created->IsErrorMaterial() )
			computeReady = false;
		else
			for ( int var = 0; var < GBufferVarCount; ++var )
				pass.Var( static_cast<GBufferVar>( var ) );
	}

	// The compute pass writes raw channel values: read them back without the sRGB decode.
	KeyValues *pBlit = new KeyValues( "UnlitGeneric" );
	pBlit->SetString( "$basetexture", kDebugTarget );
	pBlit->SetInt( "$ignorez", 1 );
	pBlit->SetInt( "$nofog", 1 );
	pBlit->SetInt( "$gammacolorread", 1 );
	s_pBlit = pMaterialSystem->CreateMaterial( "dx12/pbr_gbuffer_debug_blit", pBlit );

	s_bMaterialsReady = computeReady && s_pBlit && !s_pBlit->IsErrorMaterial();
}

void PBRDebugDX12_Shutdown()
{
	s_pNativeSystem = nullptr;
	for ( auto &pass : s_DebugMaterials )
		pass.material.Shutdown();
	ReleaseMaterial( s_pBlit );
	s_DebugTarget.Shutdown();
	s_bMaterialsReady = false;
	s_bDX12 = false;
}

bool PBRDebugDX12_GBufferEnabled()
{
	return s_bDX12 && s_pNativeSystem;
}

void PBRDebugDX12_Dispatch()
{
	const int nChannel = mat_pbr_showgbuffer.GetInt();
	if ( !s_bMaterialsReady || nChannel <= 0 )
		return;

	CMatRenderContextPtr pRenderContext( materials );
	int viewportX, viewportY, width, height;
	pRenderContext->GetViewport( viewportX, viewportY, width, height );
	if ( width <= 0 || height <= 0 )
		return;

	PIXEVENT( pRenderContext, "PBR G-buffer debug" );
	auto *context = s_pNativeSystem->QueryRenderContext( pRenderContext, MATRENDERCONTEXT_DX12_INTERFACE_VERSION );
	const auto &scene = context->GetSceneTargets();
	const auto &guides = SceneDX12_GetGBufferTargets();
	if ( !scene.stencil )
		return;
	auto &pass = s_DebugMaterials[scene.sampleCount > 1];
	const int targetWidth = s_DebugTarget->GetActualWidth(), targetHeight = s_DebugTarget->GetActualHeight();
	pass.SetTexture( Normals, guides.normal );
	pass.SetTexture( Specular, guides.specular );
	pass.SetTexture( Stencil, scene.stencil );
	if ( nChannel == 4 )
		pass.SetTexture( Albedo, guides.albedo );
	pass.SetTexture( Output, s_DebugTarget );
	pass.Var( View )->SetVecValue( static_cast<float>( nChannel - 1 ),
		static_cast<float>( targetWidth ), static_cast<float>( targetHeight ) );
	context->Dispatch( pass.material, ( targetWidth + 7 ) / 8, ( targetHeight + 7 ) / 8, 1 );
	pRenderContext->DrawScreenSpaceRectangle( s_pBlit, 0, 0, width, height, 0, 0, width - 1, height - 1,
	    targetWidth, targetHeight );
}
