//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Stochastic screen-space reflections of one opaque main-view bracket. Runs on the recording owner from
//          the ordered DispatchSSR marker, after the G-buffer pass and motion vectors, on single-sample scenes:
//            1. BlitTexture copies the scene FP16 viewport rectangle into DX12_SSRScene mip 0 (no encode), then
//               ssr_depth_cs51 writes positive view depth, clear -> 1e30 (DX12_SSRDepth[current]).
//            2. ssr_reduce_color_cs51 builds the mean-colour mip chain of DX12_SSRScene one level at a time.
//            3. ssr_trace_cs51 traces one GGX visible-normal sample per trace texel at the profile size: hit
//               radiance (occluded by this frame's GTAO term when published) / confidence (DX12_SSRTrace) and the ray
//               with its pdf (DX12_SSRRay).
//            4. ssr_resolve_cs51 reuses each reduced-resolution receiver's neighbouring rays, re-weighted to its own lobe
//               (DX12_SSRResolve, DX12_SSRResolveAux); the composite performs the edge-aware full-resolution upsample.
//            5. ssr_composite_cs51 accumulates the resolve over the reprojected history (DX12_SSRHistory[current ^ 1],
//               validated by DX12_SSRDepth[current ^ 1]; motion vectors when resolved this frame) and writes the
//               next history plus the signed correction into DX12_SSRScene mip 0.
//            6. BlitTexture adds that delta RGB onto the live scene (alpha preserved).
//          DLSS-RR uses unfiltered rays. At render resolution the trace writes correction + hit distance
//          directly; reduced grids expand one rotating sample per cell with depth/normal rejection, no history.
//          Any failure stops before step 6, so the forward scene keeps its cubemap reflections, and drops the
//          history. Scratch targets are ordinary backend texture records promoted for UAV/mips at (re)creation and
//          fence-retained by DeleteTexture.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "tier0/dbg.h"
#include "tier1/convar.h"
#include <cstring>

namespace shaderapidx12
{
namespace
{
ConVar r_ssr_debug( "r_ssr_debug", "0", FCVAR_CHEAT,
	"DX12 SSR confidence: black = no receiver, red = miss, green = full replacement", true, 0, true, 1 );
constexpr uint32 kForwardSSRDebug = 0x80000u; // PBR_FORWARD_SSR_DEBUG

// Byte-identical to HLSL cbuffer DX12SSR ( b0, space1 ) in native_src/ssr_common.hlsli.
struct alignas( 16 ) DX12SSRConstants
{
	float worldToClip[16];     // gSSRWorldToClip      row_major float4x4
	float clipToWorld[16];     // gSSRClipToWorld      row_major float4x4
	float prevWorldToClip[16]; // gSSRPrevWorldToClip  previous SSR frame's worldToClip
	float eye[4];              // gSSREye              xyz eye, w 0
	float forward[4];          // gSSRForward          xyz unit forward, w fixture margin (twice the local shadow near)
	float viewport[4];         // gSSRViewport         scene offset x, y, local width, height
	float sizes[4];            // gSSRSizes            source width, height, trace width, height
	float traceParams[4];      // gSSRTrace            maxDistance, thickness, resolveRadius, startDistance (0.5)
	uint32 control[4];         // gSSRControl          steps, refinements, colorMipCount, frame index
	uint32 mip[4];             // gSSRMip              sourceMip, destinationMip, sourceWidth, sourceHeight (reduce pass)
	float limits[4];           // gSSRLimits           depthClear, normalBias (0.25), edgeFade (8), 0
	float temporal[4];         // gSSRTemporal         history valid, max history frames (rough lobes), scene width, scene height
	uint32 resolve[4];         // gSSRResolve          resolve neighbour taps, motion vectors valid, reduced trace grid, resolution scale float bits
	float ambient[4];          // gSSRAmbient          AO term uv per local pixel x, y, value scale (1 / 1.5 packed), valid
};
static_assert( sizeof( DX12SSRConstants ) == 368, "DX12SSRConstants must match HLSL DX12SSR" );
static_assert( sizeof( DX12SSRConstants ) <= SHADERAPIDX12_COMPUTE_MAX_CONSTANTS, "DX12SSRConstants exceeds the compute constant limit" );

// Quality table. Trace size: 0/1 ceil( viewport / 2 ), 2 full viewport. Every roughness is traced.
struct SSRProfileDX12
{
	bool halfResolution;
	uint32 samples, refinements;
	uint32 resolveTaps; // neighbour rays the resolve reuses besides the receiver's own trace texel
};
constexpr SSRProfileDX12 kSSRProfiles[3] = {
	{ true, 24, 3, 4 },
	{ true, 48, 4, 6 },
	{ false, 96, 5, 8 },
};

constexpr int kSSRGroupSize = 8;
constexpr float kSSRStartDistance = 0.5f, kSSRNormalBias = 0.25f, kSSREdgeFade = 8.f;
// Resolve disk radius in trace texels at roughness 1 (1 + radius * sqrt( roughness )).
constexpr float kSSRResolveRadius = 3.f;
// Frames a stable rough-lobe pixel averages (glossy lobes cap at 8 in the shader); the temporal upscaler accumulates
// further.
constexpr float kSSRMaxHistory = 32.f;

int SSRGroups( int nExtent )
{
	return ( nExtent + kSSRGroupSize - 1 ) / kSSRGroupSize;
}

int SSRFullMipChain( int nWidth, int nHeight )
{
	int nMips = 1;
	for ( int nExtent = MAX( nWidth, nHeight ); nExtent > 1; nExtent >>= 1 )
		++nMips;
	return nMips;
}

ShaderAPIDX12ComputeResource_t SSRSpecial( int nKind )
{
	ShaderAPIDX12ComputeResource_t resource{};
	resource.m_nKind = nKind;
	resource.m_nMip = 0;
	resource.m_nMipCount = 0;
	return resource;
}

ShaderAPIDX12ComputeResource_t SSRTexture( ShaderAPITextureHandle_t hTexture, int nMip, int nMipCount )
{
	ShaderAPIDX12ComputeResource_t resource{};
	resource.m_nKind = SHADERAPIDX12_COMPUTE_RESOURCE_TEXTURE;
	resource.m_hTexture = hTexture;
	resource.m_nMip = nMip;
	resource.m_nMipCount = nMipCount;
	return resource;
}

ShaderAPIDX12ComputeDispatch_t SSRDispatch( const char *pszShader, const DX12SSRConstants &constants, int nWidth, int nHeight )
{
	ShaderAPIDX12ComputeDispatch_t dispatch{};
	dispatch.m_pShaderName = pszShader;
	dispatch.m_nStaticIndex = 0;
	dispatch.m_nDynamicIndex = 0;
	dispatch.m_pConstants = &constants;
	dispatch.m_nConstantBytes = sizeof( constants );
	dispatch.m_nGroupsX = SSRGroups( nWidth );
	dispatch.m_nGroupsY = SSRGroups( nHeight );
	dispatch.m_nGroupsZ = 1;
	return dispatch;
}

// Balanced BeginGpuPIXEvent/EndGpuPIXEvent around one pass, including its failure returns.
struct SSRGpuEventDX12
{
	CShaderDeviceDX12 *m_pDevice;
	SSRGpuEventDX12( CShaderDeviceDX12 *pDevice, const char *pszName ) : m_pDevice( pDevice ) { m_pDevice->BeginGpuPIXEvent( pszName ); }
	~SSRGpuEventDX12() { m_pDevice->EndGpuPIXEvent(); }
};
} // namespace

//-----------------------------------------------------------------------------
// Purpose: (Re)creates one scratch target at the requested shape, UAV-promoted (and mip-promoted) right away so
//			the first effect frame never drains recording mid-sequence. The replaced texture is fence-retained.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::EnsureSSRTexture( SSRTextureDX12 &texture, int nWidth, int nHeight, ImageFormat format, bool bFullMips, const char *pszName )
{
	TextureRecord *pExisting = texture.handle ? FindTexture( texture.handle ) : nullptr;
	if ( pExisting && texture.width == nWidth && texture.height == nHeight && EnsureTextureResident( *pExisting ) )
		return true;
	if ( texture.handle )
		DeleteTexture( texture.handle );
	texture = {};
	const ShaderAPITextureHandle_t hTexture = CreateTexture( nWidth, nHeight, 1, format, 1, 1, TEXTURE_CREATE_RENDERTARGET, pszName, "RenderTargets" );
	TextureRecord *pRecord = hTexture ? FindTexture( hTexture ) : nullptr;
	const int nMips = bFullMips ? SSRFullMipChain( nWidth, nHeight ) : 1;
	if ( !pRecord || !PromoteRenderTarget( *pRecord, true, nMips ) )
	{
		if ( hTexture )
			DeleteTexture( hTexture );
		return false;
	}
	texture.handle = hTexture;
	texture.width = nWidth;
	texture.height = nHeight;
	texture.mipLevels = pRecord->mipLevels;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Steps 1-6 for the bracket's scene rectangle; false leaves the scene colour untouched (step 6 not run)
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::RunSSRPasses( const Rect_t &sceneRect )
{
	SSRGpuEventDX12 ssrEvent( m_pDevice, "SSR" );
	const DX12ScreenSpaceViewConstants &view = m_ScreenSpace.constants;
	const SSRProfileDX12 &profile = kSSRProfiles[MIN( m_ScreenSpace.ssr.quality, 2u )];
	const int nWidth = sceneRect.width, nHeight = sceneRect.height;
	const bool raw = SSRUsesRawTrace( sceneRect );
	const int nProfileWidth = !raw && profile.halfResolution ? ( nWidth + 1 ) / 2 : nWidth;
	const int nProfileHeight = !raw && profile.halfResolution ? ( nHeight + 1 ) / 2 : nHeight;
	const float flResolutionScale = clamp( m_ScreenSpace.ssr.resolutionScale, 0.25f, 1.f );
	const int nTraceWidth = MAX( 1, static_cast<int>( ceilf( nProfileWidth * flResolutionScale ) ) );
	const int nTraceHeight = MAX( 1, static_cast<int>( ceilf( nProfileHeight * flResolutionScale ) ) );
	const bool sparseRaw = raw && ( nTraceWidth != nWidth || nTraceHeight != nHeight );
	const int nResolveWidth = MAX( 1, static_cast<int>( ceilf( nWidth * flResolutionScale ) ) );
	const int nResolveHeight = MAX( 1, static_cast<int>( ceilf( nHeight * flResolutionScale ) ) );
	const int nCurrent = raw ? 0 : m_SSR.current, nPrevious = nCurrent ^ 1;
	// A recreated previous depth/history/resolve target carries no history.
	const ShaderAPITextureHandle_t hPrevDepth = m_SSR.depth[nPrevious].handle, hPrevHistory = m_SSR.history[nPrevious].handle,
		hPrevAux = m_SSR.historyAux[nPrevious].handle;
	const ShaderAPITextureHandle_t hPrevTrace = m_SSR.trace.handle, hPrevResolve = m_SSR.resolve.handle;
	if ( !EnsureSSRTexture( m_SSR.scene, nWidth, nHeight, IMAGE_FORMAT_RGBA16161616F, true, "DX12_SSRScene" ) ||
	     !EnsureSSRTexture( m_SSR.depth[0], nWidth, nHeight, IMAGE_FORMAT_R32F, false, "DX12_SSRDepth0" ) ||
	     ( !raw && !EnsureSSRTexture( m_SSR.depth[1], nWidth, nHeight, IMAGE_FORMAT_R32F, false, "DX12_SSRDepth1" ) ) ||
	     !EnsureSSRTexture( m_SSR.trace, nTraceWidth, nTraceHeight, IMAGE_FORMAT_RGBA16161616F, false, "DX12_SSRTrace" ) ||
	     ( ( !raw || sparseRaw ) && !EnsureSSRTexture( m_SSR.ray, nTraceWidth, nTraceHeight, IMAGE_FORMAT_RGBA32323232F, false, "DX12_SSRRay" ) ) ||
	     ( !raw && ( !EnsureSSRTexture( m_SSR.resolve, nResolveWidth, nResolveHeight, IMAGE_FORMAT_RGBA16161616F, false, "DX12_SSRResolve" ) ||
	     !EnsureSSRTexture( m_SSR.resolveAux, nResolveWidth, nResolveHeight, IMAGE_FORMAT_RGBA16161616F, false, "DX12_SSRResolveAux" ) ||
	     !EnsureSSRTexture( m_SSR.history[0], nWidth, nHeight, IMAGE_FORMAT_RGBA16161616F, false, "DX12_SSRHistory0" ) ||
	     !EnsureSSRTexture( m_SSR.history[1], nWidth, nHeight, IMAGE_FORMAT_RGBA16161616F, false, "DX12_SSRHistory1" ) ||
	     !EnsureSSRTexture( m_SSR.historyAux[0], nWidth, nHeight, IMAGE_FORMAT_RGBA16161616F, false, "DX12_SSRHistoryAux0" ) ||
	     !EnsureSSRTexture( m_SSR.historyAux[1], nWidth, nHeight, IMAGE_FORMAT_RGBA16161616F, false, "DX12_SSRHistoryAux1" ) ) ) )
	{
		if ( !m_SSR.warned )
		{
			m_SSR.warned = true;
			Warning( "ShaderAPIDX12: SSR scratch targets unavailable at %dx%d (trace %dx%d, resolve %dx%d)\n", nWidth, nHeight, nTraceWidth, nTraceHeight, nResolveWidth, nResolveHeight );
		}
		return false;
	}
	const bool bHistory = !raw && m_SSR.prevFrame != ~0ull && m_SSR.prevFrame + 1 == m_nFrameCounter &&
		m_SSR.prevRect.x == sceneRect.x && m_SSR.prevRect.y == sceneRect.y && m_SSR.prevRect.width == nWidth && m_SSR.prevRect.height == nHeight &&
		hPrevDepth == m_SSR.depth[nPrevious].handle && hPrevHistory == m_SSR.history[nPrevious].handle &&
		hPrevAux == m_SSR.historyAux[nPrevious].handle && hPrevTrace == m_SSR.trace.handle && hPrevResolve == m_SSR.resolve.handle;
	// Motion vectors resolved this frame into a scene-sized texture.
	const int nSceneWidth = m_pDevice->SceneWidth(), nSceneHeight = m_pDevice->SceneHeight();
	TextureRecord *pMotion = m_hMotionResolvedHandle && m_nMotionResolvedFrame == m_nFrameCounter ? FindTexture( m_hMotionResolvedHandle ) : nullptr;
	const bool bMotion = pMotion && pMotion->width == nSceneWidth && pMotion->height == nSceneHeight;
	// This frame's AO term (GTAO computes before the SSR marker and applies after it).
	TextureRecord *pAmbient = m_SSR.aoTerm && m_SSR.aoFrame == m_nFrameCounter && m_SSR.aoWidth > 0 && m_SSR.aoHeight > 0 ? FindTexture( m_SSR.aoTerm ) : nullptr;
	const bool bAmbient = pAmbient && pAmbient->width >= m_SSR.aoWidth && pAmbient->height >= m_SSR.aoHeight;

	DX12SSRConstants constants;
	memset( &constants, 0, sizeof( constants ) );
	memcpy( constants.worldToClip, view.worldToClip, sizeof( constants.worldToClip ) );
	memcpy( constants.clipToWorld, view.clipToWorld, sizeof( constants.clipToWorld ) );
	memcpy( constants.prevWorldToClip, bHistory ? m_SSR.prevWorldToClip : view.worldToClip, sizeof( constants.prevWorldToClip ) );
	constants.eye[0] = view.eyeLength[0];
	constants.eye[1] = view.eyeLength[1];
	constants.eye[2] = view.eyeLength[2];
	constants.forward[0] = view.forwardThickness[0];
	constants.forward[1] = view.forwardThickness[1];
	constants.forward[2] = view.forwardThickness[2];
	// Hits this close to a light are its fixture: the shadow map ignores them, so they do not occlude its specular.
	constants.forward[3] = 2.f * m_pDevice->Lighting().GetLocalShadowNear();
	constants.viewport[0] = static_cast<float>( sceneRect.x );
	constants.viewport[1] = static_cast<float>( sceneRect.y );
	constants.viewport[2] = static_cast<float>( nWidth );
	constants.viewport[3] = static_cast<float>( nHeight );
	constants.sizes[0] = static_cast<float>( nWidth );
	constants.sizes[1] = static_cast<float>( nHeight );
	constants.sizes[2] = static_cast<float>( nTraceWidth );
	constants.sizes[3] = static_cast<float>( nTraceHeight );
	constants.traceParams[0] = m_ScreenSpace.ssr.maxDistance;
	constants.traceParams[1] = m_ScreenSpace.ssr.thickness;
	constants.traceParams[2] = kSSRResolveRadius;
	constants.traceParams[3] = kSSRStartDistance;
	constants.control[0] = profile.samples;
	constants.control[1] = profile.refinements;
	constants.control[2] = static_cast<uint32>( m_SSR.scene.mipLevels );
	constants.control[3] = static_cast<uint32>( m_nFrameCounter );
	constants.limits[0] = view.depth[0];
	constants.limits[1] = kSSRNormalBias;
	constants.limits[2] = kSSREdgeFade;
	constants.limits[3] = r_ssr_debug.GetBool() ? 1.f : 0.f;
	constants.temporal[0] = bHistory ? 1.f : 0.f;
	constants.temporal[1] = kSSRMaxHistory;
	constants.temporal[2] = static_cast<float>( nSceneWidth );
	constants.temporal[3] = static_cast<float>( nSceneHeight );
	constants.resolve[0] = profile.resolveTaps;
	constants.resolve[1] = bMotion ? 1u : 0u;
	constants.resolve[2] = flResolutionScale < 1.f ? 1u : 0u;
	memcpy( &constants.resolve[3], &flResolutionScale, sizeof( flResolutionScale ) );
	if ( bAmbient )
	{
		constants.ambient[0] = static_cast<float>( m_SSR.aoWidth ) / ( static_cast<float>( nWidth ) * static_cast<float>( pAmbient->width ) );
		constants.ambient[1] = static_cast<float>( m_SSR.aoHeight ) / ( static_cast<float>( nHeight ) * static_cast<float>( pAmbient->height ) );
		constants.ambient[2] = m_SSR.aoPacked ? 1.5f : 1.f;
		constants.ambient[3] = 1.f;
	}

	// 1. Immutable copy of the scene at the opaque boundary, then view depth.
	{
		SSRGpuEventDX12 event( m_pDevice, "SSR capture" );
		if ( !CaptureSSRColor( m_SSR.scene.handle, sceneRect ) )
			return false;

		ShaderAPIDX12ComputeDispatch_t depth = SSRDispatch( "ssr_depth_cs51", constants, nWidth, nHeight );
		depth.m_Srv[0] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_DEPTH );
		depth.m_Uav[0] = SSRTexture( m_SSR.depth[nCurrent].handle, 0, 1 );
		if ( !Dispatch( depth ) )
			return false;
	}

	// 2. Mean-colour chain: each level reads exactly one mip and writes the next (max( 1, base >> level )).
	if ( !raw || m_ScreenSpace.ssr.forwardSteps )
	{
		SSRGpuEventDX12 event( m_pDevice, "SSR color mips" );
		for ( int nLevel = 1; nLevel < m_SSR.scene.mipLevels; ++nLevel )
		{
			const int nSourceWidth = MAX( 1, nWidth >> ( nLevel - 1 ) ), nSourceHeight = MAX( 1, nHeight >> ( nLevel - 1 ) );
			const int nDestWidth = MAX( 1, nWidth >> nLevel ), nDestHeight = MAX( 1, nHeight >> nLevel );
			constants.mip[0] = static_cast<uint32>( nLevel - 1 );
			constants.mip[1] = static_cast<uint32>( nLevel );
			constants.mip[2] = static_cast<uint32>( nSourceWidth );
			constants.mip[3] = static_cast<uint32>( nSourceHeight );
			ShaderAPIDX12ComputeDispatch_t reduce = SSRDispatch( "ssr_reduce_color_cs51", constants, nDestWidth, nDestHeight );
			reduce.m_Srv[0] = SSRTexture( m_SSR.scene.handle, nLevel - 1, 1 );
			reduce.m_Uav[0] = SSRTexture( m_SSR.scene.handle, nLevel, 1 );
			if ( !Dispatch( reduce ) )
				return false;
		}
		memset( constants.mip, 0, sizeof( constants.mip ) );
	}

	// 3. Stochastic trace at the profile size.
	{
		SSRGpuEventDX12 event( m_pDevice, "SSR trace" );
		ShaderAPIDX12ComputeDispatch_t trace = SSRDispatch( "ssr_trace_cs51", constants, nTraceWidth, nTraceHeight );
		trace.m_nStaticIndex = sparseRaw ? 2 : raw ? 1 : 0;
		trace.m_Srv[0] = SSRTexture( m_SSR.depth[nCurrent].handle, 0, 1 );
		trace.m_Srv[1] = SSRTexture( m_SSR.scene.handle, 0, raw ? 1 : m_SSR.scene.mipLevels );
		trace.m_Srv[2] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_NORMALS );
		trace.m_Srv[3] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SPECULAR );
		trace.m_Srv[4] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_STENCIL );
		trace.m_Srv[5] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_RESPONSE );
		trace.m_Srv[6] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_DEPTH );
		// Without an AO term the shader never reads t7; any SRV keeps the table complete.
		trace.m_Srv[7] = SSRTexture( bAmbient ? m_SSR.aoTerm : m_SSR.depth[nCurrent].handle, 0, 1 );
		trace.m_Uav[0] = SSRTexture( m_SSR.trace.handle, 0, 1 );
		if ( raw && !sparseRaw )
		{
			trace.m_Srv[8] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_ENVIRONMENT );
			trace.m_Srv[9] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_SPECULAR );
			trace.m_Srv[10] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_DISTANCE );
		}
		else
			trace.m_Uav[1] = SSRTexture( m_SSR.ray.handle, 0, 1 );
		if ( !Dispatch( trace ) )
			return false;
	}

	// Engine SSR combines neighbouring rays. Sparse RR picks exactly one geometry-compatible ray instead
	// and writes the full-size signed correction + hit distance into the now-consumed scene mip 0.
	if ( !raw || sparseRaw )
	{
		SSRGpuEventDX12 event( m_pDevice, "SSR resolve" );
		ShaderAPIDX12ComputeDispatch_t resolve = SSRDispatch( sparseRaw ? "ssr_rr_expand_cs51" : "ssr_resolve_cs51", constants,
			sparseRaw ? nWidth : nResolveWidth, sparseRaw ? nHeight : nResolveHeight );
		resolve.m_Srv[0] = SSRTexture( m_SSR.trace.handle, 0, 1 );
		resolve.m_Srv[1] = SSRTexture( m_SSR.ray.handle, 0, 1 );
		resolve.m_Srv[2] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_NORMALS );
		resolve.m_Srv[3] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SPECULAR );
		resolve.m_Srv[4] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_STENCIL );
		resolve.m_Srv[5] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_RESPONSE );
		resolve.m_Srv[6] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_DEPTH );
		resolve.m_Srv[7] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_ENVIRONMENT );
		resolve.m_Srv[8] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_SPECULAR );
		resolve.m_Srv[9] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_DISTANCE );
		resolve.m_Uav[0] = SSRTexture( sparseRaw ? m_SSR.scene.handle : m_SSR.resolve.handle, 0, 1 );
		if ( !sparseRaw )
			resolve.m_Uav[1] = SSRTexture( m_SSR.resolveAux.handle, 0, 1 );
		if ( !Dispatch( resolve ) )
			return false;
	}

	// 5. Temporal accumulation into the signed delta and the next history, 6. additive blit onto the live scene.
	if ( !raw )
	{
		SSRGpuEventDX12 event( m_pDevice, "SSR composite" );
		ShaderAPIDX12ComputeDispatch_t composite = SSRDispatch( "ssr_composite_cs51", constants, nWidth, nHeight );
		composite.m_Srv[0] = SSRTexture( m_SSR.resolve.handle, 0, 1 );
		composite.m_Srv[1] = SSRTexture( m_SSR.resolveAux.handle, 0, 1 );
		composite.m_Srv[2] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_NORMALS );
		composite.m_Srv[3] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SPECULAR );
		composite.m_Srv[4] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_STENCIL );
		composite.m_Srv[5] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_ENVIRONMENT );
		composite.m_Srv[6] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_RESPONSE );
		composite.m_Srv[7] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_DEPTH );
		composite.m_Srv[8] = SSRSpecial( SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_SPECULAR );
		composite.m_Srv[9] = SSRTexture( m_SSR.history[nPrevious].handle, 0, 1 );
		composite.m_Srv[10] = SSRTexture( m_SSR.historyAux[nPrevious].handle, 0, 1 );
		composite.m_Srv[11] = SSRTexture( m_SSR.depth[nPrevious].handle, 0, 1 );
		// Without motion vectors the shader never reads t12; any SRV keeps the table complete.
		composite.m_Srv[12] = SSRTexture( bMotion ? m_hMotionResolvedHandle : m_SSR.resolve.handle, 0, 1 );
		// Trace is the last reader of the immutable scene copy. Its mip 0 can now hold the
		// identically formatted signed delta; resolve and temporal accumulation do not read it.
		composite.m_Uav[0] = SSRTexture( m_SSR.scene.handle, 0, 1 );
		composite.m_Uav[1] = SSRTexture( m_SSR.history[nCurrent].handle, 0, 1 );
		composite.m_Uav[2] = SSRTexture( m_SSR.historyAux[nCurrent].handle, 0, 1 );
		if ( !Dispatch( composite ) )
			return false;
	}

	const ShaderAPITextureHandle_t delta = raw && !sparseRaw ? m_SSR.trace.handle : m_SSR.scene.handle;
	if ( !CompositeSSRColor( delta, sceneRect, constants.limits[3] != 0.f ) )
		return false;
	if ( raw )
	{
		// The raw trace uses the scratch targets too: ReleaseIdleSSRResources must not free them every frame.
		m_SSR.rawTraceFrame = m_SSR.usedFrame = m_nFrameCounter;
		m_SSR.rawDelta = delta;
		m_SSR.prevFrame = ~0ull; // returning to engine SSR must not sample pre-RR histories
		m_SSR.current = nPrevious;
		return true;
	}

	memcpy( m_SSR.prevWorldToClip, view.worldToClip, sizeof( m_SSR.prevWorldToClip ) );
	m_SSR.prevRect = sceneRect;
	m_SSR.prevFrame = m_SSR.usedFrame = m_nFrameCounter;
	m_SSR.current = nPrevious;
	return true;
}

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
// Purpose: Ordered DispatchSSR replay: only an active, SSR-capturing, single-sample bracket whose payload targets
//			exist runs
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
		m_SSR.prevFrame = ~0ull;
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

void CShaderAPIDX12::ReplayDispatchSSR()
{
	Rect_t sceneRect;
	if ( !GetSSRRect( sceneRect ) )
		return;
	if ( !RunSSRPasses( sceneRect ) )
	{
		m_SSR.prevFrame = ~0ull;
		// The capture may have left the scene colour readable; forward drawing resumes on a render target.
		m_pDevice->TransitionSceneColor( D3D12_RESOURCE_STATE_RENDER_TARGET );
		return;
	}
	const auto &profile = kSSRProfiles[MIN( m_ScreenSpace.ssr.quality, 2u )];
	PublishSSR( m_SSR.scene.handle, m_SSR.scene.mipLevels, m_SSR.depth[m_SSR.current ^ 1].handle, 0,
		profile.refinements );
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

//-----------------------------------------------------------------------------
// Purpose: Drops the scratch targets (DeleteTexture fence-retains their resources) and the history; device reset /
//			texture teardown
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReleaseSSRResources()
{
	SSRTextureDX12 *const textures[] = { &m_SSR.scene, &m_SSR.trace, &m_SSR.ray, &m_SSR.resolve, &m_SSR.resolveAux,
		&m_SSR.depth[0], &m_SSR.depth[1], &m_SSR.history[0], &m_SSR.history[1], &m_SSR.historyAux[0], &m_SSR.historyAux[1] };
	for ( SSRTextureDX12 *pTexture : textures )
	{
		if ( pTexture->handle )
			DeleteTexture( pTexture->handle );
		*pTexture = {};
	}
	m_SSR.current = 0;
	m_SSR.prevFrame = ~0ull;
	m_SSR.rawTraceFrame = ~0ull;
	m_SSR.rawDelta = 0;
	m_SSR.forwardScene = m_SSR.forwardDepth = 0;
	m_SSR.forwardMipLevels = 0;
	m_SSR.aoTerm = 0;
	m_SSR.aoFrame = ~0ull;
	m_SSR.warned = m_SSR.msaaWarned = false;
}

//-----------------------------------------------------------------------------
// Purpose: Gives back the scratch targets and the G-buffer's payload targets once reflections have not run for a
//			while (r_ssr turned off, a preset change): about 140 MiB at 1080p. On a card at its video memory budget
//			that much pushes sampled textures into system memory (zc1_m1, GTX 1050: 6 ms of GPU time per frame).
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReleaseIdleSSRResources()
{
	constexpr uint64_t kIdleFrames = 120;
	if ( !m_pDevice || !m_pDevice->IsRecordingOwner() )
		return;
	if ( m_SSR.scene.handle && m_nFrameCounter - m_SSR.usedFrame > kIdleFrames )
		ReleaseSSRResources();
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
