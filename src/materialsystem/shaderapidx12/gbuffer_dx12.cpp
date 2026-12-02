//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Private PBR G-buffer, scene-sized and scene-multisampled, main view only.
//          Render target 1 = world-space octahedral shading normal, R16G16_UNORM.
//          Render target 2 = F0.rgb + roughness, R8G8B8A8_UNORM.
//          Render target 3 = E.rgb, the material's environment (cubemap) contribution in final scene units; alpha D,
//                            the specular-luminance-weighted light distance of target 5 (0 when it is zero).
//          Render target 4 = K.rgb, the sampled-scene reflection response, zero unless a fresh eligible writer;
//                            alpha 1 for such a writer.
//          Render target 5 = S.rgb, the direct GGX specular in final scene units, alpha 0.
//          Targets 3/4/5 are R16G16B16A16_FLOAT, or R11G11B10_FLOAT at r_color_precision 1 (no alphas; render
//          target 6 = D, R16_FLOAT, then carries the distance). The format is chosen when the payload is created.
//          Targets 3/4/5(/6) exist only once an SSR bracket asked for them and are attached only while
//          m_ScreenSpace.ssrCapture is set; BEGIN clears exactly those three so only this bracket's fresh
//          PBR writers carry a response (water issues several main brackets per frame).
//          Validity is stencil bit 0x80 of the scene depth: every depth-writing draw in the pass sets it
//          for a PBR writer and clears it otherwise. Consumers read that plane, sample 0.
//          INT_RENDERPARM_DX12_PBR_GBUFFER_PASS brackets the opaque pass. BEGIN does not clear targets 1/2.
//          DrawBuffers appends the targets to every native PS that declares eight SV_Targets.
//          Lifecycle mirrors the private motion target (motion_vectors_dx12.cpp).
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "renderparm.h"
#include "tier0/dbg.h"
#include "tier1/convar.h"

namespace shaderapidx12
{

//-----------------------------------------------------------------------------
// Purpose: Resource of G-buffer target nTarget (0 normal, 1 F0/roughness, 2 environment, 3 SSR response, 4 direct
//          specular, 5 light distance); null when absent
//-----------------------------------------------------------------------------
ID3D12Resource *CShaderAPIDX12::GBufferTarget( UINT nTarget ) const
{
	switch ( nTarget )
	{
	case 0: return m_pGBufferNormal.Get();
	case 1: return m_pGBufferSpec.Get();
	case 2: return m_pGBufferEnvironment.Get();
	case 3: return m_pGBufferResponse.Get();
	case 4: return m_pGBufferSpecular.Get();
	case kGBufferDistanceTarget: return m_pGBufferDistance.Get();
	case kGBufferAlbedoTarget: return m_pGBufferAlbedo.Get();
	default: return nullptr;
	}
}

DXGI_FORMAT CShaderAPIDX12::GBufferFormat( UINT nTarget ) const
{
	switch ( nTarget )
	{
	case 0: return DXGI_FORMAT_R16G16_UNORM;
	case 1: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case kGBufferDistanceTarget: return DXGI_FORMAT_R16_FLOAT;
	case kGBufferAlbedoTarget: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	default: return m_bGBufferReducedPayload ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
	}
}

namespace
{
ResolvedComputeViewDX12 SceneComputeView( ID3D12Resource *resource, D3D12_RESOURCE_STATES &state, DXGI_FORMAT format,
	UINT samples, UINT plane = 0 )
{
	ResolvedComputeViewDX12 view;
	view.resource = resource;
	view.states = &state;
	view.wholeResource = true;
	view.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.srv.Format = format;
	view.srv.ViewDimension = samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
	if ( samples == 1 )
	{
		view.srv.Texture2D.MipLevels = 1;
		view.srv.Texture2D.PlaneSlice = plane;
	}
	return view;
}
}

ResolvedComputeViewDX12 CShaderAPIDX12::ResolveGBufferComputeView( UINT target, bool distance )
{
	ID3D12Resource *resource = GBufferTarget( target );
	const UINT samples = resource ? m_nGBufferSamples : static_cast<UINT>( m_pDevice->SceneSampleCount() );
	auto view = SceneComputeView( resource, m_GBufferState[target], GBufferFormat( target ), samples );
	if ( distance )
		view.srv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
			D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
			D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0 );
	return view;
}

void CShaderAPIDX12::GetSceneSampling( uint32 &samples, uint32 &quality ) const
{
	samples = m_pDevice->SceneSampleCount();
	quality = m_pDevice->SceneSampleQuality();
}

SceneComputeViewsDX12 CShaderAPIDX12::ResolveSceneComputeViews()
{
	SceneComputeViewsDX12 views{};
	views.width = m_pDevice->SceneWidth();
	views.height = m_pDevice->SceneHeight();
	GetSceneSampling( views.sampleCount, views.sampleQuality );
	if ( ID3D12Resource *resource = m_pDevice->SceneColor() )
		views.color = SceneComputeView( resource, m_pDevice->SceneColorBackingState(),
			m_pDevice->SceneColorFormat(), views.sampleCount );
	if ( ID3D12Resource *resource = m_pDevice->SceneDepth() )
	{
		auto *states = m_pDevice->SceneDepthBackingStates();
		views.depth = SceneComputeView( resource, states[0], DXGI_FORMAT_R24_UNORM_X8_TYPELESS, views.sampleCount );
		views.stencil = SceneComputeView( resource, states[0], DXGI_FORMAT_X24_TYPELESS_G8_UINT, views.sampleCount, 1 );
		views.depth.wholeResource = views.stencil.wholeResource = false;
		views.stencil.firstSubresource = 1;
		views.depth.readState |= D3D12_RESOURCE_STATE_DEPTH_READ;
		views.stencil.readState = views.depth.readState;
	}
	views.normal = ResolveGBufferComputeView( 0, false );
	views.specular = ResolveGBufferComputeView( 1, false );
	views.environment = ResolveGBufferComputeView( 2, false );
	views.response = ResolveGBufferComputeView( 3, false );
	views.directSpecular = ResolveGBufferComputeView( 4, false );
	views.specularDistance = m_bGBufferReducedPayload ? ResolveGBufferComputeView( kGBufferDistanceTarget, true ) :
		views.environment;
	views.albedo = ResolveGBufferComputeView( kGBufferAlbedoTarget, false );
	return views;
}

//-----------------------------------------------------------------------------
// Purpose: Releases every target and ends any pass (device reset / texture teardown)
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReleaseGBufferResources()
{
	m_bGBufferPass = false;
	m_bGBufferWarned = false;
	m_bGBufferSsrWarned = false;
	m_pGBufferRtvHeap.Reset();
	m_pGBufferAlbedo.Reset();
	m_pGBufferNormal.Reset();
	m_pGBufferSpec.Reset();
	m_pGBufferEnvironment.Reset();
	m_pGBufferResponse.Reset();
	m_pGBufferSpecular.Reset();
	m_pGBufferDistance.Reset();
}
} // namespace shaderapidx12
