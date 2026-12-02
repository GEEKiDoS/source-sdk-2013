//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Backing state and graphics copies for the ordered material context's SSR passes.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "tier0/dbg.h"
#include "tier1/convar.h"

namespace shaderapidx12
{
namespace
{
ConVar r_ssr_debug( "r_ssr_debug", "0", FCVAR_CHEAT,
	"DX12 SSR confidence: black = no receiver, red = miss, green = full replacement", true, 0, true, 1 );
constexpr uint32 kForwardSSRDebug = 0x80000u; // PBR_FORWARD_SSR_DEBUG
} // namespace

//-----------------------------------------------------------------------------
// Purpose: Records this frame's AO term (called with the GTAO compute passes, before the SSR marker replays). The
//			viewmodel draws later in the frame bind it when it carries their depth (PrepareForwardScreenSpaceBinding).
//-----------------------------------------------------------------------------
void CShaderAPIDX12::SetAmbientOcclusionTerm( ShaderAPITextureHandle_t hTerm, int nWidth, int nHeight, bool bPacked, bool bViewModel )
{
	m_SSR.aoTerm = hTerm;
	m_SSR.aoWidth = nWidth;
	m_SSR.aoHeight = nHeight;
	m_SSR.aoPacked = bPacked;
	m_SSR.aoViewModel = bViewModel;
	m_SSR.aoFrame = hTerm ? m_nFrameCounter : ~0ull;
	m_ScreenSpace.forwardTableFence = 0;
	m_ScreenSpace.forwardConstantsFence[0] = m_ScreenSpace.forwardConstantsFence[1] = 0;
}

//-----------------------------------------------------------------------------
// Purpose: Identify the active single-sample bracket with captured SSR material payload.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::GetSSRRect( Rect_t &rect )
{
	m_SSR.rawTraceFrame = ~0ull;
	if ( !m_pDevice || !m_pDevice->IsRecordingOwner() || !m_pDevice->CommandList() || !m_ScreenSpace.active ||
		!m_ScreenSpace.ssrCapture ||
	     !m_pGBufferEnvironment || !m_pDevice->SceneColor() || !m_pDevice->SceneDepth() )
		return false;
	if ( m_pDevice->SceneSampleCount() > 1 )
	{
		if ( !m_SSR.msaaWarned )
		{
			m_SSR.msaaWarned = true;
			Warning( "ShaderAPIDX12: SSR requires a single-sample scene; skipped at %dx MSAA\n", m_pDevice->SceneSampleCount() );
		}
		return false;
	}
	const float *pViewport = m_ScreenSpace.constants.viewport;
	rect = { static_cast<int>( pViewport[0] ), static_cast<int>( pViewport[1] ),
		static_cast<int>( pViewport[2] ), static_cast<int>( pViewport[3] ) };
	if ( rect.width <= 0 || rect.height <= 0 )
		return false;
	FlushBufferedPrimitives();
	return true;
}

bool CShaderAPIDX12::SSRUsesRawTrace( const Rect_t &rect ) const
{
	const auto &feature = m_Upscaler.Feature();
	return RayReconstructionView() && rect.x == 0 && rect.y == 0 &&
		feature.renderWidth == uint32( rect.width ) && feature.renderHeight == uint32( rect.height );
}

bool CShaderAPIDX12::SnapshotSSR( SSRSceneViewDX12 &view )
{
	if ( !GetSSRRect( view.rect ) )
		return false;
	view.camera = m_ScreenSpace.constants;
	view.settings = m_ScreenSpace.ssr;
	view.frame = m_nFrameCounter;
	view.fixtureMargin = 2.f * m_pDevice->Lighting().GetLocalShadowNear();
	const auto *motion = m_nMotionResolvedFrame == m_nFrameCounter ? FindTexture( m_hMotionResolvedHandle ) : nullptr;
	view.motion = motion && motion->width == m_pDevice->SceneWidth() && motion->height == m_pDevice->SceneHeight() ?
		m_hMotionResolvedHandle : 0;
	view.raw = SSRUsesRawTrace( view.rect );
	view.debug = r_ssr_debug.GetBool();
	return true;
}

bool CShaderAPIDX12::CaptureSSRColor( ShaderAPITextureHandle_t scene, const Rect_t &rect )
{
	auto *target = FindTexture( scene );
	if ( !target || !EnsureTextureResident( *target ) )
		return false;
	const Rect_t local{ 0, 0, rect.width, rect.height };
	const bool copied = BlitTexture( m_pDevice->SceneColor(), m_pDevice->SceneColorBackingState(), true,
		CShaderDeviceDX12::kSceneImageFormat, target->resource.Get(), target->subresourceStates[0], false,
		target->format, rect, local, false, false );
	m_pDevice->TransitionSceneColor( D3D12_RESOURCE_STATE_RENDER_TARGET );
	if ( !copied )
		return false;
	target->dirtySubresources[0] = 0;
	target->initializedSubresources[0] = 0;
	target->gpuAuthoritativeSubresources[0] = 1;
	target->gpuDirty = false; // Scratch targets have no CPU staging data.
	target->sampledStateValid = false;
	++m_nTextureStateEpoch;
	return true;
}

bool CShaderAPIDX12::CompositeSSRColor( ShaderAPITextureHandle_t delta, const Rect_t &rect, bool debug )
{
	auto *source = FindTexture( delta );
	const Rect_t local{ 0, 0, rect.width, rect.height };
	if ( !BlitTexture( source->resource.Get(), source->subresourceStates[0], false, source->format,
		m_pDevice->SceneColor(), m_pDevice->SceneColorBackingState(), true, CShaderDeviceDX12::kSceneImageFormat,
		local, rect, false, false, nullptr, BlitEncodeDX12::None, !debug ) )
		return false;
	source->sampledStateValid = false;
	++m_nTextureStateEpoch;
	return true;
}

void CShaderAPIDX12::PublishSSR( ShaderAPITextureHandle_t scene, int mips, ShaderAPITextureHandle_t depth,
	ShaderAPITextureHandle_t rawDelta, uint32 refinements )
{
	if ( rawDelta )
	{
		m_SSR.rawDelta = rawDelta;
		m_SSR.rawTraceFrame = m_nFrameCounter;
	}
	// The translucents and viewmodels after this bracket trace the same scene copy and view depth in their PBR shaders
	// (pbr_forward_screenspace.hlsli): a clipped screen-space march with additional crossing refinements, no reuse
	// or history. control.w (payload capture) stays zero. control.z carries the flags and step counts.
	const uint32 nForwardSteps = MIN( m_ScreenSpace.ssr.forwardSteps, 32u );
	if ( !nForwardSteps )
		return;
	m_SSR.forwardScene = scene;
	m_SSR.forwardMipLevels = mips;
	m_SSR.forwardDepth = depth;
	DX12ScreenSpaceViewConstants &forward = m_ScreenSpace.forwardConstants;
	forward = m_ScreenSpace.constants;
	forward.control[0] = forward.control[1] = forward.control[3] = 0;
	forward.control[2] = DX12_SCREENSPACE_FORWARD_SSR | ( ( refinements + 3u ) << 8 ) | nForwardSteps;
	if ( r_ssr_debug.GetBool() )
		forward.control[2] |= kForwardSSRDebug;
	forward.eyeLength[3] = m_ScreenSpace.ssr.maxDistance;
	forward.forwardThickness[3] = m_ScreenSpace.ssr.thickness;
	m_ScreenSpace.forwardSSR = true;
	m_ScreenSpace.forwardSSRFrame = m_nFrameCounter;
	m_ScreenSpace.forwardTableFence = 0;
	m_ScreenSpace.forwardConstantsFence[0] = m_ScreenSpace.forwardConstantsFence[1] = 0;
}

void CShaderAPIDX12::SetWaterSSR( bool drawing, ShaderAPITextureHandle_t color, ShaderAPITextureHandle_t depth,
    uint32 refinements )
{
	auto &state = m_ScreenSpace;
	const bool previousWaterSSR = state.waterDraw && state.forwardSSR;
	state.waterDraw = drawing && state.active && state.ssrCapture && m_pDevice->SceneSampleCount() == 1;
	state.forwardSSR = state.waterDraw && depth;
	if ( previousWaterSSR || state.forwardSSR )
	{
		m_bNamedPixelShaderDirty |= !m_ActiveSnapshot.pixelShaderName.empty();
		m_bNamedVertexShaderDirty |= !m_ActiveSnapshot.vertexShaderName.empty();
	}
	state.forwardTableFence = 0;
	if ( !state.forwardSSR )
		return;
	m_SSR.forwardScene = color;
	m_SSR.forwardMipLevels = 1;
	m_SSR.forwardDepth = depth;
	auto &forward = state.forwardConstants;
	forward = state.constants;
	forward.control[0] = forward.control[1] = forward.control[3] = 0;
	// Use the same budget controls as forward SSR, with a full-resolution color copy at mip zero.
	forward.control[2] = DX12_SCREENSPACE_FORWARD_SSR | ( ( refinements + 3u ) << 8 ) | state.ssr.forwardSteps;
	forward.eyeLength[3] = state.ssr.maxDistance;
	forward.forwardThickness[3] = state.ssr.thickness;
	state.forwardSSRFrame = m_nFrameCounter;
}

//-----------------------------------------------------------------------------
// Purpose: Retire the G-buffer's SSR payload when reflections have been idle.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReleaseIdleSSRResources()
{
	constexpr uint64_t kIdleFrames = 120;
	if ( !m_pDevice || !m_pDevice->IsRecordingOwner() )
		return;
	if ( m_pGBufferEnvironment && !m_bGBufferPass && m_nFrameCounter - m_nGBufferSsrFrame > kIdleFrames )
	{
		for ( UINT i = kGBufferBaseTargets; i < kGBufferAlbedoTarget; ++i )
			if ( ID3D12Resource *pOld = GBufferTarget( i ) )
				m_pDevice->RetainResource( pOld );
		m_pGBufferEnvironment.Reset();
		m_pGBufferResponse.Reset();
		m_pGBufferSpecular.Reset();
		m_pGBufferDistance.Reset();
	}
}
} // namespace shaderapidx12
