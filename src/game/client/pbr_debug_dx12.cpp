//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Expand the selected G-buffer channel into a texture and display it over the opaque scene.
//
//===========================================================================//
#include "cbase.h"
#include "pbr_debug_dx12.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "tier0/icommandline.h"
#include "../../materialsystem/mod_impl/imatgpu_dx12.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

ConVar mat_pbr_showgbuffer( "mat_pbr_showgbuffer", "0", FCVAR_CHEAT, "DX12 PBR G-buffer debug view: 0 off, 1 world normals, 2 F0, 3 roughness, 4 albedo (requires flashlight bounce)", true, 0, true, 4 );

namespace
{
static bool s_bDX12 = false;
static bool s_bMaterialsReady = false;
static CTextureReference s_DebugTarget;
static IMaterial *s_pCompute = nullptr;
static IMaterial *s_pBlit = nullptr;
static IMaterialSystemDX12 *s_pNativeSystem = nullptr;
static IMaterialSystem *s_pRestoreSystem = nullptr;
static IComputeShader *s_pShaders[2];

static void ReleaseShaders()
{
	for ( auto *&shader : s_pShaders )
	{
		if ( shader )
			shader->Release();
		shader = nullptr;
	}
}

static void RestoreShaders( int )
{
	ReleaseShaders();
	for ( int msaa = 0; msaa < ARRAYSIZE( s_pShaders ); ++msaa )
		s_pShaders[msaa] = s_pNativeSystem->LoadComputeShader( "pbr_gbuffer_debug_cs51", msaa, 0 );
}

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
	const bool legacy = !s_pNativeSystem && CommandLine()->CheckParm( "-legacydx12compute" ) &&
	    !CommandLine()->CheckParm( "-stockmaterialsystem" );
	if ( !s_pNativeSystem && !legacy )
		return;
	constexpr char kDebugTarget[] = "_rt_PBRGBufferDebug";
	constexpr uint32 kFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_POINTSAMPLE;
	if ( s_pNativeSystem )
		s_DebugTarget.Init( s_pNativeSystem->CreateRenderTarget( { kDebugTarget, 1, 1, RT_SIZE_FULL_FRAME_BUFFER,
		    IMAGE_FORMAT_RGBA8888, MATERIAL_RT_DEPTH_NONE, kFlags, 0, RenderTargetDescDX12::AllowUAV } ) );
	else
		s_DebugTarget.Init( pMaterialSystem->CreateNamedRenderTargetTextureEx2( kDebugTarget, 1, 1,
		    RT_SIZE_FULL_FRAME_BUFFER, IMAGE_FORMAT_RGBA8888, MATERIAL_RT_DEPTH_NONE, kFlags, 0 ) );
	if ( !s_DebugTarget.IsValid() )
		return;

	if ( legacy )
		s_pCompute = pMaterialSystem->CreateMaterial( "dx12/pbr_gbuffer_debug", new KeyValues( "DX12_PBRGBufferDebug" ) );
	else
	{
		RestoreShaders( 0 );
		s_pRestoreSystem = pMaterialSystem;
		s_pRestoreSystem->AddRestoreFunc( RestoreShaders );
	}

	// The compute pass writes raw channel values: read them back without the sRGB decode.
	KeyValues *pBlit = new KeyValues( "UnlitGeneric" );
	pBlit->SetString( "$basetexture", kDebugTarget );
	pBlit->SetInt( "$ignorez", 1 );
	pBlit->SetInt( "$nofog", 1 );
	pBlit->SetInt( "$gammacolorread", 1 );
	s_pBlit = pMaterialSystem->CreateMaterial( "dx12/pbr_gbuffer_debug_blit", pBlit );

	s_bMaterialsReady = s_pBlit && !s_pBlit->IsErrorMaterial() &&
	    ( s_pNativeSystem || ( s_pCompute && !s_pCompute->IsErrorMaterial() ) );
}

void PBRDebugDX12_Shutdown()
{
	if ( s_pRestoreSystem )
		s_pRestoreSystem->RemoveRestoreFunc( RestoreShaders );
	s_pRestoreSystem = nullptr;
	s_pNativeSystem = nullptr;
	ReleaseShaders();
	ReleaseMaterial( s_pCompute );
	ReleaseMaterial( s_pBlit );
	s_DebugTarget.Shutdown();
	s_bMaterialsReady = false;
	s_bDX12 = false;
}

bool PBRDebugDX12_GBufferEnabled()
{
	return s_bDX12;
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
	if ( s_pNativeSystem )
	{
		auto *context = s_pNativeSystem->QueryRenderContext( pRenderContext, MATRENDERCONTEXT_DX12_INTERFACE_VERSION );
		const auto &scene = context->GetSceneTargets();
		auto *shader = s_pShaders[scene.sampleCount > 1];
		if ( !scene.stencil || !shader )
			return;
		const auto view = []( ITexture *texture )
		{
			return ComputeView{ ComputeView::Kind::Texture, { texture, 0, 1, false, 0 } };
		};
		const uint32 constants[] = { uint32( nChannel - 1 ), uint32( s_DebugTarget->GetActualWidth() ),
		    uint32( s_DebugTarget->GetActualHeight() ), 0 };
		const ComputeView srvs[] = { view( scene.normal ), view( scene.specular ), {}, view( scene.stencil ),
		    nChannel == 4 ? view( scene.albedo ) : ComputeView{} };
		const auto uav = view( s_DebugTarget );
		context->Dispatch( shader, { srvs, &uav, ARRAYSIZE( srvs ), 1 }, { constants, sizeof( constants ) },
		    { ( constants[1] + 7 ) / 8, ( constants[2] + 7 ) / 8, 1 } );
	}
	else
	{
		bool bFound;
		s_pCompute->FindVar( "$output", &bFound, false )->SetTextureValue( s_DebugTarget );
		s_pCompute->FindVar( "$mode", &bFound, false )->SetIntValue( nChannel - 1 );
		pRenderContext->DrawScreenSpaceRectangle( s_pCompute, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1 );
	}
	pRenderContext->DrawScreenSpaceRectangle( s_pBlit, 0, 0, width, height, 0, 0, width - 1, height - 1,
	    s_DebugTarget->GetActualWidth(), s_DebugTarget->GetActualHeight() );
}
