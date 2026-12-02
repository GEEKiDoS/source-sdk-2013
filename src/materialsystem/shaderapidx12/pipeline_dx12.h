//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 pipeline state cache, upload pages and per-recording draw binding filters.
//
//=============================================================================//

#ifndef PIPELINE_DX12_H
#define PIPELINE_DX12_H
#pragma once

#include "resources_dx12.h"
#include "bindings_dx12.h"
#include "command_recorder_dx12.h"
#include "pipeline_recipes_dx12.h"
#include "tier1/utlhashtable.h"
#include "tier1/utlvector.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <memory>
#include <string>
#include <vector>
class IFileSystem;

namespace shaderapidx12
{
// Register space 6: backend-owned screen-space inputs (ishaderapidx12screenspace.h, native_src/screenspace_view.hlsli).
// t0 Texture2D<float> sun contact visibility, t1 reserved, t2 / t3 final scene depth; b0 DX12ScreenSpaceView (272 B),
// b1 DX12Volumetric (80 B). The sun shadow-chart sky clip (ishaderapidx12lighting.h, native_src/shadow_sky_clip.hlsli)
// adds t4 Texture2D<float> sky entry depth and b2 DX12ShadowSkyClip (16 B). Forward screen-space effects of the draws
// after the opaque bracket (screenspace_dx12.cpp, native_src/pbr_forward_screenspace.hlsli) add t5 Texture2D<float4>
// SSR scene colour (from mip 1, or the full-resolution pre-water FB copy), t6 view depth and t7 GTAO term, with the
// DX12_SCREENSPACE_FORWARD_* flags in the view block's control.z. No sampler.
constexpr UINT DX12_SCREENSPACE_REGISTER_SPACE = 6;
constexpr UINT DX12_SCREENSPACE_TABLE_COUNT = 12;
constexpr UINT DX12_SCREENSPACE_T_SHADOW_SKY_CLIP = 4;
constexpr UINT DX12_SCREENSPACE_T_SSR_SCENE = 5;
constexpr UINT DX12_SCREENSPACE_T_SSR_DEPTH = 6;
constexpr UINT DX12_SCREENSPACE_T_AO = 7;
// t8..t11 Texture2D<float>: Bend contact masks of up to four local lights (screenspace_contact.hlsli).
constexpr UINT DX12_SCREENSPACE_T_LOCAL_CONTACT = 8;
constexpr UINT DX12_SCREENSPACE_LOCAL_CONTACTS = 4;
constexpr uint32_t DX12_SCREENSPACE_FORWARD_SSR = 0x10000u, DX12_SCREENSPACE_FORWARD_AO = 0x20000u, DX12_SCREENSPACE_FORWARD_AO_PACKED = 0x40000u;
constexpr UINT DX12_SCREENSPACE_B_VIEW = 0;
constexpr UINT DX12_SCREENSPACE_B_VOLUMETRIC = 1;
constexpr UINT DX12_SCREENSPACE_B_SHADOW_SKY_CLIP = 2;

// Backend-only factor for the second pixel output of a single-target dual-source blend.
constexpr uint32_t kBlendSecondSourceColor = 0x100;

struct GraphicsStagesDX12
{
	D3D12_SHADER_BYTECODE vs{}, ps{}, gs{}, hs{}, ds{};
};

struct PipelineKeyDX12
{
	uint64_t vs = 0, ps = 0, gs = 0, hs = 0, ds = 0;
	uint64_t input = 0, vsVariant = 0, psVariant = 0, gsVariant = 0;
	DXGI_FORMAT color = DXGI_FORMAT_B8G8R8A8_UNORM, depth = DXGI_FORMAT_D24_UNORM_S8_UINT;
	uint32_t samples = 1, topology = 3, blend = 0, depthState = 0, raster = 0;
	// Sized like RenderTargetBindingDX12::kMaxColorTargets; D3D12 allows eight simultaneous render targets.
	DXGI_FORMAT colorFormats[8] = {};
	uint32_t colorCount = 1, sampleQuality = 0;
	bool frontCounterClockwise = false, wireframe = false, scissor = false, depthBias = false;
	int depthBiasValue = 0;
	float slopeScaledDepthBias = 0.f;
	uint32_t blendSource = 1, blendDestination = 0, blendAlphaSource = 1, blendAlphaDestination = 0, blendOperation = 0, blendAlphaOperation = 0, depthFunction = 3;
	uint32_t stencilFunction = 8, stencilFail = 1, stencilDepthFail = 1, stencilPass = 1;
	uint8_t stencilReadMask = 0xff, stencilWriteMask = 0xff;
	bool separateAlpha = false, depthTest = true, depthWrite = true, culling = true, colorWrites = true, alphaWrites = true, alphaToCoverage = false, stencil = false;
	bool lightingAbi = false, highresAbi = false;
	// Render targets 1 and up are the backend's PBR G-buffer (no blending regardless of the material).
	bool gbuffer = false;
	// Non-reflecting SSR capture suppresses E/D/S writes; response alpha still invalidates those payloads.
	bool nonEnvmapSsrPayload = false;
	// The additive realtime pass of the two-pass PBR lighting with the SSR payload attached: of the G-buffer it writes
	// only the direct specular S (target 5) and its distance D (target 3 alpha, target 6); see pbr_brdf.hlsli.
	bool relightPayload = false;
	// Depth-writing draw inside the G-buffer pass: forced stencil, a second PSO from the material's usual one.
	bool gbufferPass = false;
	// Contact-depth replay (section 3): private DSV, RTV0 kept with zero write masks; an ordinary cached PSO must not match.
	bool contactReplay = false;

	bool operator==( const PipelineKeyDX12 &o ) const
	{
		return vs == o.vs && ps == o.ps && gs == o.gs && hs == o.hs && ds == o.ds &&
		    vsVariant == o.vsVariant && psVariant == o.psVariant && gsVariant == o.gsVariant &&
		    input == o.input && color == o.color && !memcmp( colorFormats, o.colorFormats, sizeof( colorFormats ) ) &&
		    colorCount == o.colorCount && sampleQuality == o.sampleQuality && depth == o.depth &&
		    samples == o.samples && topology == o.topology && blend == o.blend && depthState == o.depthState &&
		    raster == o.raster && blendSource == o.blendSource && blendDestination == o.blendDestination &&
		    blendAlphaSource == o.blendAlphaSource && blendAlphaDestination == o.blendAlphaDestination &&
		    blendOperation == o.blendOperation && blendAlphaOperation == o.blendAlphaOperation &&
		    separateAlpha == o.separateAlpha && depthFunction == o.depthFunction && stencilFunction == o.stencilFunction &&
		    stencilFail == o.stencilFail && stencilDepthFail == o.stencilDepthFail && stencilPass == o.stencilPass &&
		    stencilReadMask == o.stencilReadMask && stencilWriteMask == o.stencilWriteMask &&
		    depthTest == o.depthTest && depthWrite == o.depthWrite && culling == o.culling &&
		    colorWrites == o.colorWrites && alphaWrites == o.alphaWrites && alphaToCoverage == o.alphaToCoverage &&
		    stencil == o.stencil && frontCounterClockwise == o.frontCounterClockwise && wireframe == o.wireframe &&
		    scissor == o.scissor && depthBias == o.depthBias && depthBiasValue == o.depthBiasValue &&
		    slopeScaledDepthBias == o.slopeScaledDepthBias && lightingAbi == o.lightingAbi && highresAbi == o.highresAbi &&
		    gbuffer == o.gbuffer && nonEnvmapSsrPayload == o.nonEnvmapSsrPayload && relightPayload == o.relightPayload &&
		    gbufferPass == o.gbufferPass && contactReplay == o.contactReplay;
	}
};

struct WarmPipelineDX12
{
	ID3D12PipelineState *pipeline = nullptr;
	ID3D12RootSignature *root = nullptr;
};

// Built once at a loading/configuration boundary, then published immutable. Native objects are retained by the
// snapshot itself, so a later view can reuse it after the owner cache retires the legacy requests.
class CWarmPipelinesDX12
{
public:
	WarmPipelineDX12 Find( const PipelineKeyDX12 &key ) const;

private:
	friend class CPipelineCacheDX12;

	struct Entry
	{
		PipelineKeyDX12 key;
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
		Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
		int next = -1;
	};

	int FindEntry( const PipelineKeyDX12 &key, int head ) const;
	// Equal hashes chain in aligned vector storage. The tier1 hash table itself stores only 32-bit indices.
	CUtlHashtable<unsigned, int> m_Heads;
	CUtlVector<Entry> m_Entries;
};

// All mutable pipeline-cache operations belong to the ordered owner. Workers consume a const prewarmed snapshot,
// never the owner cache, recipes, disk library, or asynchronous compile queue.
class CPipelineCacheDX12
{
public:
	struct WarmInput
	{
		PipelineKeyDX12 key;
		GraphicsStagesDX12 stages;
		D3D12_INPUT_LAYOUT_DESC layout;
	};

	// Loading/configuration barrier. Shader bytecode and layout elements are borrowed only during this call.
	std::shared_ptr<const CWarmPipelinesDX12> PrewarmGraphics( const WarmInput *inputs, int count,
	                                                           uint64_t nRetireFence );

	ID3D12RootSignature *GraphicsRoot( const PipelineKeyDX12 &key ) const
	{
		if ( key.highresAbi )
			return m_pHighresRoot.Get();
		return key.lightingAbi ? m_pLightingRoot.Get() : m_pRoot.Get();
	}

	bool ReserveWorkerSlices( uint32_t descriptors, size_t bytes, uint64_t nRetireFence,
	                          DescriptorSliceDX12 &descriptorSlice, UploadSliceDX12 &uploadSlice );

	bool Initialize( ID3D12Device *pDevice, bool lowTier, IFileSystem *filesystem );
	void Shutdown();
	void WarmRecipes( unsigned budget, unsigned &done, unsigned &total );
	bool ObservedShader( const unsigned char *data, size_t bytes ) const { std::lock_guard<std::mutex> lock( m_RecipeMutex ); return m_Recipes.ObservedShader( data, bytes ); }
	void WarmMaterialLayouts()
	{
		std::lock_guard<std::mutex> lock( m_RecipeMutex );
		ID3D12RootSignature *roots[] = { m_pRoot.Get(), m_pLightingRoot.Get(), m_pHighresRoot.Get() };
		m_Recipes.WarmLayouts( m_pDevice, roots, m_Library );
	}
	void WarmPixelVariant( D3D12_SHADER_BYTECODE from, D3D12_SHADER_BYTECODE to, bool readOnlyDepth )
	{
		std::lock_guard<std::mutex> lock( m_RecipeMutex );
		ID3D12RootSignature *roots[] = { m_pRoot.Get(), m_pLightingRoot.Get(), m_pHighresRoot.Get() };
		m_Recipes.WarmPixelVariant( from, to, readOnlyDepth, m_pDevice, roots, m_Library );
	}
	void BindDrawState( CCommandRecorderDX12 *pList, const D3D12_VIEWPORT &viewport, const D3D12_RECT &scissor, uint64_t nRetireFence );

	D3D12_CPU_DESCRIPTOR_HANDLE NullShaderResourceView() const { return m_NullSrv; }
	bool LightingRootAvailable() const { return m_pLightingRoot.Get() != nullptr; }
	bool HighresRootAvailable() const { return m_pHighresRoot.Get() != nullptr; }

	// Renderer frame counter, independent of recording/retirement fences.
	void BeginUploadFrame( uint64_t nFrame );
	void Reclaim( uint64_t nCompletedFence );
	bool ReserveTextureUpload( size_t bytes, uint64_t fence, ID3D12Resource **resource, size_t &offset, unsigned char **mapped );
	bool UploadTransient( const void *pData, size_t nBytes, size_t nAllocationBytes, size_t nAlignment, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress, const uint32_t *pSwapOffsets = nullptr, size_t nSwapCount = 0, size_t nVertexStride = 0 );
	// Borrowed upload resource, retained through nRetireFence; offset is a multiple of nStride.
	bool UploadStructured( const void *pData, size_t nBytes, uint32_t nStride, uint64_t nRetireFence, ID3D12Resource **ppResource, uint64_t *pOffset );
	void RetainExternalResource( ID3D12Resource *pResource, uint64_t nRetireFence );
	// Recording-owner append cursors only. Each consumer owns the backing resource,
	// retains it through its draw fence, and binds the returned slice address.
	struct StaticBufferPage
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		size_t used = 0;
	};
	bool CopyStaticBuffer( CCommandRecorderDX12 *list, StaticBufferPage *page, ID3D12Resource *source,
		size_t sourceOffset, size_t bytes, D3D12_RESOURCE_STATES drawState, const char *name,
		Microsoft::WRL::ComPtr<ID3D12Resource> &resource, D3D12_GPU_VIRTUAL_ADDRESS &address );
	bool EnsureGeometryBuffer( CCommandRecorderDX12 *pList, CVertexBufferDX12 &buffer, size_t nUsedBytes, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress, const uint32_t *pSwapOffsets = nullptr, size_t nSwapCount = 0, size_t nVertexStride = 0 );
	bool EnsureIndexBuffer( CCommandRecorderDX12 *pList, CIndexBufferDX12 &buffer, size_t nUsedBytes, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress );

	struct BindingInputDX12
	{
		explicit BindingInputDX12( D3D12_CPU_DESCRIPTOR_HANDLE nullView )
		{
			for ( int i = 0; i < ARRAYSIZE( srvSources ); ++i )
				srvSources[i] = nullView;
		}

		const void *constantData[10] = {};
		size_t constantSizes[10] = {};
		uint64_t constantVersions[10] = {};
		uint64_t constantShaderIds[6] = {};
		uint32_t consumedRegisters[6] = {};
		// Native space-1 CBVs: slots 0-7 VS b0-b7, 8-15 PS b0-b7; only stages flagged in nativeStage are bound.
		const void *nativeData[16] = {};
		uint32_t nativeSizes[16] = {};
		// Leading bytes of nativeData a draw actually reads, 0 = all of nativeSizes. A rigid draw reads one bone row of the
		// 2,544-byte bone block; the rest of its upload slice stays unwritten.
		uint32_t nativeCopyBytes[16] = {};
		uint64_t nativeVersions[16] = {};
		bool nativeStage[2] = {};
		uint8_t nativeCBufferMask[2] = { 0xff, 0xff };
		ID3D12Resource *textures[32] = {};
		D3D12_CPU_DESCRIPTOR_HANDLE srvSources[32];
		// Descriptions are only read for slots whose source handle is zero; those slots must supply a description.
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDescs[32];
		D3D12_SAMPLER_DESC samplerDescs[32] = {};
		uint16_t samplerIds[32] = {};
		SamplerTablesDX12 samplerTables{};
		bool lightingAbi = false;
		bool lightingVisibilityRequired = true;
		DescriptorRangeDX12 lightingViewTable{};
		DescriptorRangeDX12 lightingVisibilityTable{};
		D3D12_GPU_VIRTUAL_ADDRESS lightingViewConstants = 0;
		D3D12_GPU_VIRTUAL_ADDRESS propDrawConstants = 0, propTriangles = 0;
		bool highresAbi = false;
		DescriptorRangeDX12 highresTable{};
		D3D12_GPU_VIRTUAL_ADDRESS highresConstants = 0, highresFailure = 0;
		// The PS reflects PBR space 5 (ShaderRecordDX12::pbrSpots): the current projected-light table, bound on every root.
		DescriptorRangeDX12 pbrSpotsTable{};
		// Space-4 ambient probe ABI inputs (lighting and highres roots; kRootProbeTable / kRootProbeConstants).
		bool probeAbi = false;
		DescriptorRangeDX12 probeTable{};
		D3D12_GPU_VIRTUAL_ADDRESS probeConstants = 0;
		// Space-6 screen-space inputs, bound on every root. Zero range / zero address = backend-owned neutral
		// (typed-null table, zero-filled constants).
		DescriptorRangeDX12 screenSpaceTable{};            // 5 descriptors: t0 Texture2D<float>, t1 Texture2DMS<float>, t2 Texture2D<float>, t3 Texture2DMS<float>, t4 Texture2D<float>
		D3D12_GPU_VIRTUAL_ADDRESS screenSpaceView = 0;     // b0 space6, DX12ScreenSpaceViewConstants
		D3D12_GPU_VIRTUAL_ADDRESS volumetricConstants = 0; // b1 space6, DX12VolumetricConstants
		D3D12_GPU_VIRTUAL_ADDRESS shadowSkyClipConstants = 0; // b2 space6, DX12ShadowSkyClipConstants
		D3D12_GPU_VIRTUAL_ADDRESS sceneConstants = 0;          // b3 space6, reflected scene constants.
		// VS space-7 root SRV of batched shadow-caster instance rows; 0 = draw is not instanced (parameter left stale,
		// the shader never declares it).
		D3D12_GPU_VIRTUAL_ADDRESS instanceTransforms = 0;
		uint64_t retireFence = 0;
		// Whether the draw samples vertex textures / runs a geometry stage; unused root parameters may stay stale.
		bool vertexTextures = true, geometryStage = true;
		bool tessellationStage = false;
		// Caller guarantees textures/srvSources equal the previous PrepareBindings call's input in this recording.
		bool texturesUnchanged = false;
	};

	bool PrepareBindings( CCommandRecorderDX12 *pList, const BindingInputDX12 &input, bool publish = false );

	const CCommandRecorderDX12::DrawBindings &PreparedRoots() const { return m_LastBindings.packet; }

	static void BindPreparedInstance( CCommandRecorderDX12 &commands, D3D12_GPU_VIRTUAL_ADDRESS transforms )
	{
		commands.SetGraphicsRootShaderResourceView( kRootInstanceTransforms, transforms );
	}
	// A caster batch run (CShaderAPIDX12::FlushShadowCasterBatch): the bindings of the previous PrepareBindings with only
	// the instance-transform root SRV moved. False when there was no previous packet in this fence and heap generation.
	bool RebindInstanceTransforms( CCommandRecorderDX12 *pList, D3D12_GPU_VIRTUAL_ADDRESS transforms,
	    uint64_t nRetireFence, bool publish = false );
	void BeginNativeCapture() { m_bLastSrvTableIsPrevious = false; m_nCaptureRemaining = 0; memset( m_LastNativeSlots, 0, sizeof( m_LastNativeSlots ) ); memset( m_NativeTableCache, 0, sizeof( m_NativeTableCache ) ); }

	// Typed null view matching the space-6 declaration of slot t0..t11: Texture2D<float> even slots below the SSR pair,
	// Texture2DMS<float> odd ones, Texture2D<float4> SSR scene colour, Texture2D<float> SSR depth, AO term and the four
	// local-light contact masks.
	static D3D12_SHADER_RESOURCE_VIEW_DESC ScreenSpaceNullSrvDesc( UINT nSlot )
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = nSlot == DX12_SCREENSPACE_T_SSR_SCENE ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32_FLOAT;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		const bool multisampled = ( nSlot & 1 ) && nSlot < DX12_SCREENSPACE_T_SSR_SCENE;
		srv.ViewDimension = multisampled ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
		if ( !multisampled )
			srv.Texture2D.MipLevels = 1;
		return srv;
	}

	struct StatsDX12
	{
		uint64_t srvTableHits = 0, srvTableCopies = 0, constantHits = 0, constantUploads = 0, transientConstants = 0, rootCbvSets = 0, rootTableSets = 0, rootSrvSets = 0;
		uint64_t pipelinesCreated = 0;
		// Command-list state switches actually issued (SetPipelineState, SetGraphicsRootSignature, SetDescriptorHeaps).
		uint64_t pipelineBinds = 0, rootSignatureBinds = 0, descriptorHeapBinds = 0;
		// Window counters; aligned demand includes reserved bytes and inter-allocation padding.
		uint64_t uploadAllocations = 0, uploadBytes = 0, uploadPeakFrameBytes = 0;
		uint64_t uploadPagesCreated = 0, uploadPagesTrimmed = 0, uploadBufferBytesTrimmed = 0;
		// Newest frame demand/growth and live pool gauges survive ResetStats.
		uint64_t uploadFrameAllocations = 0, uploadFrameBytes = 0, uploadFramePagesCreated = 0;
		// Logical buffer sizes, not device allocation sizes; buffer bytes include root-CBV read slack.
		uint64_t uploadPoolPages = 0, uploadPoolCapacityBytes = 0, uploadPoolBufferBytes = 0;
	};

	const StatsDX12 &Stats() const { return m_Stats; }

	// Changes whenever a cached PSO may have been released.
	uint64_t PipelineEpoch() const { return m_nPipelineEpoch; }

	// Uploads dynamic buffer contents once per (content version, recording fence).
	template <class Buffer>
	bool UploadDynamic( Buffer &buffer, size_t nBytes, size_t nAlignment, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress, const uint32_t *pSwapOffsets = nullptr, size_t nSwapCount = 0, size_t nVertexStride = 0 )
	{
		typename Buffer::TransientUploadDX12 &last = buffer.TransientUpload();
		if ( last.fence == nRetireFence && last.version == buffer.ContentVersion() && last.epoch == m_nRetainEpoch && last.bytes == nBytes )
		{
			nGpuAddress = last.address;
			return true;
		}
		if ( !UploadTransient( buffer.Data().data(), nBytes, nBytes, nAlignment, nRetireFence, nGpuAddress, pSwapOffsets, nSwapCount, nVertexStride ) )
			return false;
		last = { buffer.ContentVersion(), nRetireFence, m_nRetainEpoch, nBytes, nGpuAddress };
		return true;
	}

	void ResetStats();

	// Clear/blit passes that bind their own native graphics state must invalidate this draw state.
	void InvalidateGraphicsBindings()
	{
		m_bGraphicsBindingsValid = false;
		m_pBoundRoot = nullptr;
		m_bDrawStateValid = false;
		m_pBoundPipeline = nullptr;
		m_bBoundTargetsValid = false;
		m_bIaValid = false;
	}

	// Engine slots 0-15 and backend-reserved slots 16-17 are cached independently per recording fence.
	void BindInputAssembler( CCommandRecorderDX12 *pList, const D3D12_VERTEX_BUFFER_VIEW *pViews, UINT nCount, const D3D12_VERTEX_BUFFER_VIEW *pZero, const D3D12_VERTEX_BUFFER_VIEW *pSunCoordinates, D3D12_PRIMITIVE_TOPOLOGY topology, uint64_t nRetireFence )
	{
		const bool reset = !m_bIaValid || m_nIaFence != nRetireFence;
		if ( reset || m_nBoundVertexCount != nCount || memcmp( m_BoundVertexViews, pViews, sizeof( D3D12_VERTEX_BUFFER_VIEW ) * nCount ) )
		{
			if ( nCount )
				pList->IASetVertexBuffers( 0, nCount, pViews );
			memcpy( m_BoundVertexViews, pViews, sizeof( D3D12_VERTEX_BUFFER_VIEW ) * nCount );
			m_nBoundVertexCount = nCount;
		}
		const D3D12_VERTEX_BUFFER_VIEW reserved[2] = { pZero ? *pZero : D3D12_VERTEX_BUFFER_VIEW{}, pSunCoordinates ? *pSunCoordinates : D3D12_VERTEX_BUFFER_VIEW{} };
		for ( UINT i = 0; i < ARRAYSIZE( reserved ); ++i )
			if ( reset || memcmp( &m_BoundVertexViews[16 + i], &reserved[i], sizeof( reserved[i] ) ) )
			{
				// Explicitly clear an unused reserved slot; engine-prefix gaps never overwrite either cache entry.
				pList->IASetVertexBuffers( 16 + i, 1, &reserved[i] );
				m_BoundVertexViews[16 + i] = reserved[i];
			}
		if ( reset || m_BoundTopology != topology )
		{
			pList->IASetPrimitiveTopology( topology );
			m_BoundTopology = topology;
		}
		if ( reset )
		{
			m_bBoundIndexValid = false;
		}
		m_nIaFence = nRetireFence;
		m_bIaValid = true;
	}

	void BindIndexBuffer( CCommandRecorderDX12 *pList, const D3D12_INDEX_BUFFER_VIEW *pView, uint64_t nRetireFence )
	{
		// Field compare: the view was just built from separate stores, and a whole-struct reload would stall on them.
		const D3D12_INDEX_BUFFER_VIEW value = pView ? *pView : D3D12_INDEX_BUFFER_VIEW{};
		if ( !m_bIaValid || m_nIaFence != nRetireFence || !m_bBoundIndexValid || m_BoundIndexView.BufferLocation != value.BufferLocation || m_BoundIndexView.SizeInBytes != value.SizeInBytes || m_BoundIndexView.Format != value.Format )
		{
			pList->IASetIndexBuffer( pView );
			m_BoundIndexView = value;
			m_bBoundIndexValid = true;
		}
	}

	// Skips OMSetRenderTargets when the same views and resources are already bound in this recording.
	void BindRenderTargets( CCommandRecorderDX12 *pList, UINT nCount, const D3D12_CPU_DESCRIPTOR_HANDLE *pRtvs, ID3D12Resource *const *ppColors, const D3D12_CPU_DESCRIPTOR_HANDLE *pDsv, ID3D12Resource *pDepth, uint64_t nRetireFence )
	{
		bool same = m_bBoundTargetsValid && m_nBoundTargetsFence == nRetireFence && m_nBoundTargetCount == nCount && m_pBoundDepth == pDepth && m_BoundDsv.ptr == ( pDsv ? pDsv->ptr : 0 );
		for ( UINT i = 0; same && i < nCount; ++i )
			same = m_BoundRtvs[i].ptr == pRtvs[i].ptr && m_BoundColors[i] == ppColors[i];
		if ( same )
			return;
		pList->OMSetRenderTargets( nCount, nCount ? pRtvs : nullptr, FALSE, pDsv );
		m_nBoundTargetCount = nCount;
		for ( UINT i = 0; i < nCount; ++i )
		{
			m_BoundRtvs[i] = pRtvs[i];
			m_BoundColors[i] = ppColors[i];
		}
		m_BoundDsv.ptr = pDsv ? pDsv->ptr : 0;
		m_pBoundDepth = pDepth;
		m_nBoundTargetsFence = nRetireFence;
		m_bBoundTargetsValid = true;
	}

	// Shader-visible transient descriptors retired with the recording fence, plus a persistent linear-clamp sampler.
	DescriptorRangeDX12 AllocateTransientResources( uint32_t nCount, uint64_t nRetireFence ) { return m_Bindings.AllocateDescriptors( nCount, nRetireFence ); }
	// Call before building related tables; subsequent allocations totaling nCount cannot roll over.
	bool ReserveResourceDescriptors( uint32_t nCount, uint64_t nRetireFence ) { return m_Bindings.ResourceHeap().EnsureCapacity( nCount, nRetireFence ); }
	uint64_t ResourceHeapGeneration() const { return m_Bindings.ResourceHeap().Generation(); }

	D3D12_GPU_DESCRIPTOR_HANDLE LinearClampSampler() const { return m_LinearClampSampler; }

	ID3D12DescriptorHeap *ResourceDescriptorHeap() { return m_Bindings.ResourceHeap().Heap(); }

	ID3D12DescriptorHeap *SamplerDescriptorHeap() { return m_Bindings.SamplerHeap().Heap(); }
	const CBindingCacheDX12 &Bindings() const { return m_Bindings; }

	void BindPipelineState( CCommandRecorderDX12 *pList, ID3D12PipelineState *pPipeline, UINT nStencilReference, uint64_t nRetireFence )
	{
		const bool reset = !m_pBoundPipeline || m_nBoundPipelineFence != nRetireFence;
		if ( reset || m_pBoundPipeline != pPipeline )
		{
			pList->SetPipelineState( pPipeline );
			++m_Stats.pipelineBinds;
		}
		if ( reset || m_nBoundStencilReference != nStencilReference )
			pList->OMSetStencilRef( nStencilReference );
		m_pBoundPipeline = pPipeline;
		m_nBoundStencilReference = nStencilReference;
		m_nBoundPipelineFence = nRetireFence;
	}

	// Bind the returned table in the same recording batch; a submission requires a new reservation.
	static D3D12_SAMPLER_DESC DefaultSamplerDesc() { return CBindingCacheDX12::DefaultSampler(); }

	// Unset descriptions (AddressU==0) canonicalize to the default sampler, id 0.
	uint16_t InternSampler( const D3D12_SAMPLER_DESC &desc ) { return desc.AddressU == 0 ? 0 : m_Bindings.InternSampler( desc ); }

	// samplers/ids [0, 16) are the pixel stage's, [16, 32) the vertex stage's.
	SamplerTablesDX12 PrepareSamplerTables( const D3D12_SAMPLER_DESC ( &samplers )[32], const uint16_t ( &ids )[32], uint64_t nRetireFence );
	D3D12_CPU_DESCRIPTOR_HANDLE AcquireResourceDescriptor( uint64_t nLastUseFence );
	void ReleaseResourceDescriptor( D3D12_CPU_DESCRIPTOR_HANDLE descriptor, uint64_t nRetireFence );
	void NotifyShaderDestroyed( uint64_t nShaderIdentity );
	RecordedPipelineDX12 *CapturePipeline( const PipelineKeyDX12 &key, const GraphicsStagesDX12 &stages,
	    const D3D12_INPUT_LAYOUT_DESC &layout, uint64_t nRetireFence );
	void InvalidateDirectPipeline() { m_pBoundPipeline = nullptr; }
	// Memo indices are valid only while PipelineEpoch matches. Reuse is a new GPU use, not just a CPU lookup.
	int LastPipelineIndex() const { return m_nLastPipelineIndex; }
	RecordedPipelineDX12 *UseCachedPipeline( int index, uint64_t nRetireFence )
	{
		Entry &entry = m_Entries[index];
		entry.lastUseFence = nRetireFence;
		return entry.request.get();
	}

private:
	// Resolve() creates the pipeline, blocking. ResolveForDraw() never blocks on a creation: a pipeline already in the
	// resident recipes or the disk library is taken at once; otherwise a worker creates it while the draw replays with
	// the fallback pipeline (the draw's own vertex stage, pso_fallback_ps51) or is dropped (dxvk-gplasync style).
	struct PipelineRequest final : RecordedPipelineDX12, std::enable_shared_from_this<PipelineRequest>
	{
		CPipelineCacheDX12 *owner;
		PipelineKeyDX12 key;
		struct Source
		{
			std::vector<unsigned char> stages[5];

			GraphicsStagesDX12 Bytecode() const
			{
				const auto bytes = [this]( unsigned i ) -> D3D12_SHADER_BYTECODE
				{
					const auto &stage = stages[i];
					return { stage.empty() ? nullptr : stage.data(), stage.size() };
				};
				return { bytes( 0 ), bytes( 1 ), bytes( 2 ), bytes( 3 ), bytes( 4 ) };
			}
			std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
			std::vector<std::string> semantics;
		};
		std::unique_ptr<Source> source; // Guarded by resolveMutex; released once the pipeline is resolved.
		std::mutex resolveMutex;
		std::atomic<bool> ready{ false }, queued{ false };
		std::atomic<ID3D12PipelineState *> fallback{ nullptr }; // Owned by the cache's fallback list.
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pso; // Written once under resolveMutex before ready.
		ID3D12PipelineState *Resolve() override;
		ID3D12PipelineState *ResolveForDraw() override;

		ID3D12PipelineState *ResolveWarmForDraw() const override
		{
			return ready.load( std::memory_order_acquire ) ? pso.Get() : fallback.load( std::memory_order_acquire );
		}
	};

	void DescribePipeline( const PipelineKeyDX12 &key, const GraphicsStagesDX12 &stages,
	    const D3D12_INPUT_LAYOUT_DESC &layout, D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc ) const;
	// create=false: only the resident recipes or the disk library, and only if the recipe lock is free; NULL otherwise.
	Microsoft::WRL::ComPtr<ID3D12PipelineState> ResolvePipeline( const PipelineKeyDX12 &key,
	    const GraphicsStagesDX12 &stages, const D3D12_INPUT_LAYOUT_DESC &layout, bool create = true );
	bool EnqueueAsync( std::shared_ptr<PipelineRequest> request );
	void AsyncWorker();
	void StopAsync();
	ID3D12PipelineState *FallbackPipeline( const PipelineKeyDX12 &key, const D3D12_SHADER_BYTECODE &vs, const D3D12_SHADER_BYTECODE &gs,
		const D3D12_INPUT_LAYOUT_DESC &layout );
	bool m_bSyncPipelines = false; // -dx12syncpso: draws wait for their pipeline, as before.
	std::mutex m_AsyncMutex;
	std::condition_variable m_AsyncWake;
	std::deque<std::shared_ptr<PipelineRequest>> m_AsyncQueue;
	std::vector<std::thread> m_AsyncWorkers;
	bool m_bAsyncStop = false;
	struct FallbackEntry { PipelineKeyDX12 key; Microsoft::WRL::ComPtr<ID3D12PipelineState> pso; };
	std::mutex m_FallbackMutex;
	std::vector<FallbackEntry> m_Fallbacks;
	std::vector<unsigned char> m_FallbackPixelShader;
public:
	// pso_fallback_ps51 from the shader pack; without it, draws whose pipeline is still compiling are dropped.
	void SetFallbackPixelShader( const D3D12_SHADER_BYTECODE &ps )
	{
		std::lock_guard<std::mutex> lock( m_FallbackMutex );
		const auto *bytes = static_cast<const unsigned char *>( ps.pShaderBytecode );
		m_FallbackPixelShader.assign( bytes, bytes + ps.BytecodeLength );
	}
private:
	mutable std::mutex m_RecipeMutex; // Portable recipe/library publication; never taken on a realized draw.
	std::atomic<uint64_t> m_ReplayCreates{0};
public:
	uint64_t TakeCreatedPipelines() { return m_ReplayCreates.exchange( 0, std::memory_order_relaxed ); }
private:
	struct Entry
	{
		PipelineKeyDX12 key;
		std::shared_ptr<PipelineRequest> request;
		uint64_t lastUseFence = 0;
		bool destroyed = false;
	};

	bool m_bVramFit = false;
	StaticBufferPage m_VertexPage, m_IndexPage;

	struct UploadPage
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		unsigned char *mapped = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
		size_t capacity = 0, used = 0;
		uint64_t fence = 0, idleSinceFrame = ~0ull;
		bool drawPage = false; // Standard-sized direct-read pages form the reusable graphics working set.
	};
	size_t StandardUploadPageBytes() const { return ( m_bVramFit ? 2u : 4u ) * 1024u * 1024u; }
	UploadPage *CreateUploadPage( size_t bytes );
	void MarkDrawUploadPage( UploadPage &page );

	struct RetiredResource
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		uint64_t fence = 0;
	};

	// Largest legal cbuffer; also the read slack kept past every upload page used for root CBVs.
	static constexpr size_t kConstantBufferMaxBytes = 65536;
	static constexpr uint64_t kUploadIdleFrames = 120;
	static constexpr int kUploadMinPages = 4;
	// 0-3 SRV/sampler tables, 4-7 VS b0-b3, 8-13 PS b0-b5, 14-17 GS b0-b3 root CBVs (space 0); 18/19 VS/PS space-1 CBV tables; 20 PS space-5 PBR projected-light table;
	// 21 PS space-6 screen-space table, 22/23/24 PS space-6 b0/b1/b2 root CBVs; 25 VS space-7 instance-row root SRV.
	static constexpr UINT kRootVertexConstants = 4, kRootPixelConstants = 8, kRootGeometryConstants = 14, kRootNativeVertex = 18, kRootNativePixel = 19, kRootPbrSpots = 20;
	static constexpr UINT kRootScreenSpaceTable = 21, kRootScreenSpaceView = 22, kRootVolumetricConstants = 23;
	static constexpr UINT kRootShadowSkyClipConstants = 24, kRootInstanceTransforms = 25;
	static constexpr UINT kRootHullConstants = 26, kRootDomainConstants = 27, kRootParameterCount = 28;
	static constexpr UINT kRootLightingView = 28, kRootLightingViewConstants = 29, kRootLightingVisibility = 30;
	static constexpr UINT kRootPropDraw = 31, kRootPropTriangles = 32, kRootProbeTable = 33, kRootProbeConstants = 34;
	static constexpr UINT kLightingRootParameterCount = 35;
	static constexpr UINT kRootHighresTable = 35, kRootHighresConstants = 36, kRootHighresFailure = 37;
	static constexpr UINT kHighresRootParameterCount = 38;
	// Typed-null space-6 table for draws without screen-space inputs; rebuilt per recording fence / heap generation.
	bool PrepareScreenSpaceNullTable( uint64_t nRetireFence );
	struct SceneCBVTableDX12
	{
		DescriptorRangeDX12 table{};
		D3D12_GPU_VIRTUAL_ADDRESS sky = 0, scene = 0;
		uint64 fence = 0;
	} m_SceneCBVTables[4]{};
	uint32 m_nSceneCBVTable = 0;
	bool AllocateUploadLocked( const void *pData, size_t nBytes, size_t nAllocationBytes, size_t nAlignment, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress, ID3D12Resource **ppSource, size_t *pSourceOffset, const uint32_t *pSwapOffsets, size_t nSwapCount, size_t nVertexStride, unsigned char **ppMapped = nullptr );
	bool CaptureConstant( CCommandRecorderDX12 *list, UINT slot, const void *source,
		size_t bytes, size_t copyBytes, uint64_t fence );
	uint64_t m_nCaptureFence = 0;
	UINT m_nCaptureRemaining = 0;
	void RetainGeometryLocked( ID3D12Resource *pResource, uint64_t nRetireFence );
	CPersistentPipelineDX12 m_Library;
	CPipelineRecipesDX12 m_Recipes;
	CBindingCacheDX12 m_Bindings;
	CUtlVector<UploadPage> m_UploadPages;
	int m_nUploadPageHint = 0;
	int m_nDrawUploadPages = 0, m_nDrawUploadHighWater = 0;
	uint64_t m_nUploadFrame = 0, m_nLastUploadTrimFrame = ~0ull;
	// Heap properties for upload pages; chosen per adapter architecture in Initialize.
	D3D12_HEAP_PROPERTIES m_UploadHeap{};
	CUtlHashtable<ID3D12Resource *, RetiredResource> m_GeometryInFlight;

	struct RetiredDescriptor
	{
		D3D12_CPU_DESCRIPTOR_HANDLE descriptor;
		uint64_t fence;
	};

	CUtlVector<RetiredDescriptor> m_FreeResourceDescriptors; // FIFO, fence order

	struct CachedSrvTable
	{
		D3D12_CPU_DESCRIPTOR_HANDLE sources[32] = {};
		ID3D12Resource *resources[32] = {};
		D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
		uint64_t fence = 0, heapGeneration = 0, descriptorEpoch = 0;
	};

	uint64_t m_nSrvDescriptorEpoch = 1;
	CachedSrvTable m_LastSrvTable{};

	struct LastConstantSlot
	{
		uint64_t fence = 0, version = 0, shaderId = 0;
		size_t bytes = 0;
		D3D12_GPU_VIRTUAL_ADDRESS address = 0;
	};

	LastConstantSlot m_LastConstantSlots[10];
	static constexpr size_t kRecentConstants = 64;
	LastConstantSlot m_RecentConstants[10][kRecentConstants];
	D3D12_GPU_DESCRIPTOR_HANDLE m_BoundRootTables[4] = {};
	D3D12_GPU_DESCRIPTOR_HANDLE m_BoundNativeTables[2] = {}; // like m_BoundPbrSpots: only draws with a native stage bind its space-1 table
	D3D12_GPU_DESCRIPTOR_HANDLE m_BoundPbrSpots{}; // valid for the bound root only; cleared with every root/heap rebind in PrepareBindings
	D3D12_GPU_DESCRIPTOR_HANDLE m_BoundProbeTable{}; // like m_BoundPbrSpots: only probe draws bind the space-4 pair
	D3D12_GPU_VIRTUAL_ADDRESS m_nBoundProbeConstants = 0;
	D3D12_GPU_DESCRIPTOR_HANDLE m_BoundScreenSpaceTable{}; // like m_BoundPbrSpots: space 6 exists on every root
	D3D12_GPU_VIRTUAL_ADDRESS m_nBoundScreenSpaceView = 0, m_nBoundVolumetricConstants = 0, m_nBoundShadowSkyClipConstants = 0;
	DescriptorRangeDX12 m_ScreenSpaceNullTable{};
	uint64_t m_nScreenSpaceNullTableFence = 0;
	D3D12_GPU_DESCRIPTOR_HANDLE m_BoundLightingViewTable{};
	D3D12_GPU_DESCRIPTOR_HANDLE m_BoundLightingVisibilityTable{}; // like m_BoundPbrSpots: only receiver-visibility draws bind it
	D3D12_GPU_VIRTUAL_ADDRESS m_nBoundLightingViewConstants = 0;
	D3D12_GPU_DESCRIPTOR_HANDLE m_BoundHighresTable{};
	D3D12_GPU_VIRTUAL_ADDRESS m_nBoundHighresConstants = 0, m_nBoundHighresFailure = 0;
	LastConstantSlot m_LastNativeSlots[16];

	struct NativeTableCache
	{
		uint8_t live = 0;
		D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
		uint64_t fence = 0, heapGeneration = 0;
	};

	NativeTableCache m_NativeTableCache[2];
	D3D12_GPU_VIRTUAL_ADDRESS m_BoundRootConstants[kRootNativeVertex - kRootVertexConstants] = {};
	D3D12_GPU_VIRTUAL_ADDRESS m_BoundPropDraw = 0, m_BoundPropTriangles = 0;
	D3D12_GPU_VIRTUAL_ADDRESS m_BoundInstanceTransforms = 0; // like m_BoundPbrSpots: only instanced caster draws bind the space-7 rows
	ID3D12DescriptorHeap *m_pBoundResourceHeap = nullptr, *m_pBoundSamplerHeap = nullptr;
	ID3D12RootSignature *m_pBoundRoot = nullptr;
	uint64_t m_nGraphicsBindingsFence = 0;
	bool m_bGraphicsBindingsValid = false;
	D3D12_VIEWPORT m_BoundViewport{};
	D3D12_RECT m_BoundScissor{};
	uint64_t m_nDrawStateFence = 0;
	bool m_bDrawStateValid = false;
	ID3D12PipelineState *m_pBoundPipeline = nullptr;
	uint64_t m_nBoundPipelineFence = 0;
	UINT m_nBoundStencilReference = 0;
	D3D12_CPU_DESCRIPTOR_HANDLE m_BoundRtvs[8] = {};
	ID3D12Resource *m_BoundColors[8] = {};
	D3D12_CPU_DESCRIPTOR_HANDLE m_BoundDsv{};
	ID3D12Resource *m_pBoundDepth = nullptr;
	UINT m_nBoundTargetCount = 0;
	uint64_t m_nBoundTargetsFence = 0;
	bool m_bBoundTargetsValid = false;
	bool m_bVertexTablesCurrent = false, m_bGeometryConstantsCurrent = false;
	D3D12_GPU_DESCRIPTOR_HANDLE m_LinearClampSampler{};
	StatsDX12 m_Stats{};
	uint64_t m_nPipelineEpoch = 1;
	D3D12_VERTEX_BUFFER_VIEW m_BoundVertexViews[18] = {};
	D3D12_INDEX_BUFFER_VIEW m_BoundIndexView{};
	D3D12_PRIMITIVE_TOPOLOGY m_BoundTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
	UINT m_nBoundVertexCount = 0;
	uint64_t m_nIaFence = 0;
	bool m_bIaValid = false, m_bBoundIndexValid = false;
	uint64_t m_nLastReclaimedFence = 0;
	// Invalidates per-buffer retention marks when m_GeometryInFlight is purged.
	uint64_t m_nRetainEpoch = 1;
	bool m_bReclaimDirty = true;
	ID3D12Device *m_pDevice = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE m_NullSrv{};
	Microsoft::WRL::ComPtr<ID3D12Resource> m_pZeroConstants;
	D3D12_GPU_VIRTUAL_ADDRESS m_nZeroConstantAddress = 0;
	D3D12_SHADER_RESOURCE_VIEW_DESC m_NullSrvDesc{};
	SIZE_T m_nResourceStride = 0, m_nSamplerStride = 0;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> m_pRoot, m_pLightingRoot, m_pHighresRoot;
	CUtlVector<Entry> m_Entries;
	int m_nLastPipelineIndex = -1;
	// Index plus one; a collision only falls back to the complete-key search.
	uint32_t m_PipelineHints[256] = {};
	// m_LastSrvTable was produced or matched by the most recent PrepareBindings call.
	bool m_bLastSrvTableIsPrevious = false;
	// The root signature and heaps of the last captured bindings packet (RebindInstanceTransforms).
	struct
	{
		CCommandRecorderDX12::DrawBindings packet;
		uint64_t fence = 0, heapGeneration = 0;
		bool valid = false;
	} m_LastBindings;
};
} // namespace shaderapidx12

#endif // PIPELINE_DX12_H
