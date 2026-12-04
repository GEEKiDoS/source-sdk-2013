//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 pipeline state cache, upload pages and per-recording draw binding filters.
//
//=============================================================================//

#include "pipeline_dx12.h"
#include "shader_reflect_dx12.h"
#include "shaderapi/ishadershadow.h"
#include "shaderapi/ishaderapidx12lighting.h"
#include "shaderapi/scene_constants_dx12.h"
#include "tier0/dbg.h"
#include "tier0/icommandline.h"
#include "tier1/convar.h"
#include "tracy_dx12.h"
#include <utility>
#include <thread>
#include <atomic>

namespace shaderapidx12
{

//-----------------------------------------------------------------------------
// Purpose: Creates descriptor heaps, the null SRV, the linear-clamp sampler, the
//          zero constant buffer and ordinary/lighting root signatures
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::Initialize( ID3D12Device *pDevice, bool lowTier, IFileSystem *filesystem )
{
	Shutdown();
	m_pDevice = pDevice;
	m_Library.Open( pDevice, filesystem );
	if ( *m_Library.RecipePath() && !CommandLine()->CheckParm( "-dx12noprecache" ) )
		m_Recipes.Open( m_Library.RecipePath(), filesystem );
	m_bVramFit = lowTier && !( CommandLine() && CommandLine()->CheckParm( "-dx12novramfit" ) );
	m_bSyncPipelines = CommandLine() && CommandLine()->CheckParm( "-dx12syncpso" );
	m_nResourceStride = pDevice->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	m_nSamplerStride = pDevice->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER );
	if ( !m_Bindings.Initialize( pDevice ) )
		return false;
	++m_nSrvDescriptorEpoch;
	InvalidateGraphicsBindings();
	// Fence values restart with a new device; drop every fence-keyed reuse record.
	m_LastSrvTable = CachedSrvTable();
	memset( m_LastConstantSlots, 0, sizeof( m_LastConstantSlots ) );
	memset( m_LastNativeSlots, 0, sizeof( m_LastNativeSlots ) );
	memset( m_NativeTableCache, 0, sizeof( m_NativeTableCache ) );
	memset( m_RecentConstants, 0, sizeof( m_RecentConstants ) );
	m_nUploadPageHint = 0;
	m_nCaptureRemaining = 0;
	// Upload pages carry per-draw constants, dynamic geometry, instance rows and the per-view light records that every
	// lit pixel reads. Cached (write-back) CPU pages suit cache-coherent UMA only; on a discrete adapter they are snooped
	// system memory read across PCIe, which a large GPU L2 (Ada: 48 MB) can hide but older parts (Pascal: 2 MB, often
	// PCIe 3) cannot. The write-combined upload heap is the conventional non-snooped choice there.
	{
		D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
		const bool coherentUma = SUCCEEDED( pDevice->CheckFeatureSupport( D3D12_FEATURE_ARCHITECTURE, &architecture, sizeof( architecture ) ) ) &&
		    architecture.UMA && architecture.CacheCoherentUMA;
		m_UploadHeap = {};
		if ( coherentUma || ( CommandLine() && CommandLine()->CheckParm( "-dx12uploadwb" ) ) )
		{
			m_UploadHeap.Type = D3D12_HEAP_TYPE_CUSTOM;
			m_UploadHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
			m_UploadHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
		}
		else
			m_UploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
	}
	// A device reset destroys GPU storage, not our knowledge of the warmed graphics working set.
	while ( m_nDrawUploadPages < m_nDrawUploadHighWater )
	{
		auto *page = CreateUploadPage( StandardUploadPageBytes() );
		if ( !page )
			break;
		MarkDrawUploadPage( *page );
	}
	m_NullSrvDesc = {};
	m_NullSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	m_NullSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	m_NullSrvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	m_NullSrvDesc.Texture2D.MipLevels = 1;
	const DescriptorRangeDX12 nullViews = m_Bindings.AllocatePersistentResource( 1, 0 );
	if ( nullViews.count != 1 )
		return false;
	m_NullSrv = nullViews.cpu;
	m_pDevice->CreateShaderResourceView( nullptr, &m_NullSrvDesc, m_NullSrv );
	{
		const DescriptorRangeDX12 sampler = m_Bindings.AllocatePersistentSampler( 1, 0 );
		if ( sampler.count != 1 )
			return false;
		D3D12_SAMPLER_DESC linear{};
		linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		linear.MaxAnisotropy = 1;
		linear.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		linear.MaxLOD = D3D12_FLOAT32_MAX;
		m_pDevice->CreateSampler( &linear, sampler.cpu );
		m_LinearClampSampler = sampler.gpu;
	}
	{
		// Empty constant banks bind this zero buffer; it spans the largest possible cbuffer.
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC zeroDesc{};
		zeroDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		zeroDesc.Width = kConstantBufferMaxBytes;
		zeroDesc.Height = 1;
		zeroDesc.DepthOrArraySize = 1;
		zeroDesc.MipLevels = 1;
		zeroDesc.SampleDesc.Count = 1;
		zeroDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if ( FAILED( CreateCommittedResourceDX12( m_pDevice, &heap, D3D12_HEAP_FLAG_NONE, &zeroDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS( &m_pZeroConstants ), "upload pages", "DX12 zero constants" ) ) )
			return false;
		void *pMapped = nullptr;
		D3D12_RANGE read{};
		if ( FAILED( m_pZeroConstants->Map( 0, &read, &pMapped ) ) )
			return false;
		memset( pMapped, 0, kConstantBufferMaxBytes );
		m_pZeroConstants->Unmap( 0, nullptr );
		m_nZeroConstantAddress = m_pZeroConstants->GetGPUVirtualAddress();
	}
	// Ranges: SRV t0-15, sampler s0-15, native CBV b0-b7 in register space 1; [4] lighting visibility, [5] highres, [6] PBR
	// projected lights, [7] ambient probes t0-t9, [8] screen-space depth t0-t3.
	D3D12_DESCRIPTOR_RANGE ranges[10]{};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = 16;
	ranges[0].BaseShaderRegister = 0;
	// Fixed-function sampling can use one 2D, cube or volume view at each
	// stage. Alias the PS table so each HLSL resource type can address it.
	D3D12_DESCRIPTOR_RANGE pixelSrvRanges[] = { ranges[0], ranges[0], ranges[0] };
	pixelSrvRanges[1].BaseShaderRegister = 16;
	pixelSrvRanges[2].BaseShaderRegister = 32;
	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
	ranges[1].NumDescriptors = 16;
	ranges[1].BaseShaderRegister = 0;
	ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
	ranges[2].NumDescriptors = 8;
	ranges[2].BaseShaderRegister = 0;
	ranges[2].RegisterSpace = 1;
	// 0-3: PS SRV/sampler and VS SRV/sampler tables; 4-7 VS b0-b3, 8-13 PS b0-b5 and 14-17 GS b0-b3 root CBVs; 18/19 VS/PS space-1 CBV tables; 20 PS space-5 PBR table; 21-24 PS space-6 table and CBVs; 25 VS space-7 instance-row root SRV.
	D3D12_ROOT_PARAMETER params[kHighresRootParameterCount]{};
	for ( int i = 0; i < 4; ++i )
	{
		params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[i].DescriptorTable.NumDescriptorRanges = 1;
		params[i].DescriptorTable.pDescriptorRanges = &ranges[i & 1];
		params[i].ShaderVisibility = i < 2 ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX;
	}
	params[0].DescriptorTable = { ARRAYSIZE( pixelSrvRanges ), pixelSrvRanges };
	for ( UINT i = kRootVertexConstants; i < kRootNativeVertex; ++i )
	{
		params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		if ( i < kRootPixelConstants )
		{
			params[i].Descriptor.ShaderRegister = i - kRootVertexConstants;
			params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		}
		else if ( i < kRootGeometryConstants )
		{
			params[i].Descriptor.ShaderRegister = i - kRootPixelConstants;
			params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		}
		else
		{
			params[i].Descriptor.ShaderRegister = i - kRootGeometryConstants;
			params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_GEOMETRY;
		}
	}
	for ( UINT i = kRootNativeVertex; i < kRootPbrSpots; ++i )
	{
		params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[i].DescriptorTable.NumDescriptorRanges = 1;
		params[i].DescriptorTable.pDescriptorRanges = &ranges[2];
		params[i].ShaderVisibility = i == kRootNativeVertex ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
	}
	ranges[6].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[6].NumDescriptors = DX12_PBR_TABLE_COUNT;
	ranges[6].RegisterSpace = DX12_PBR_REGISTER_SPACE;
	params[kRootPbrSpots].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[kRootPbrSpots].DescriptorTable = { 1, &ranges[6] };
	params[kRootPbrSpots].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	// Space 6 exists on every root: ordinary forward draws read private contact depth, the volume pass reads scene depth.
	ranges[8].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[8].NumDescriptors = DX12_SCREENSPACE_TABLE_COUNT;
	ranges[8].RegisterSpace = DX12_SCREENSPACE_REGISTER_SPACE;
	params[kRootScreenSpaceTable].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[kRootScreenSpaceTable].DescriptorTable = { 1, &ranges[8] };
	params[kRootScreenSpaceTable].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[kRootScreenSpaceView].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[kRootScreenSpaceView].Descriptor.ShaderRegister = DX12_SCREENSPACE_B_VIEW;
	params[kRootScreenSpaceView].Descriptor.RegisterSpace = DX12_SCREENSPACE_REGISTER_SPACE;
	params[kRootScreenSpaceView].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[kRootVolumetricConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[kRootVolumetricConstants].Descriptor.ShaderRegister = DX12_SCREENSPACE_B_VOLUMETRIC;
	params[kRootVolumetricConstants].Descriptor.RegisterSpace = DX12_SCREENSPACE_REGISTER_SPACE;
	params[kRootVolumetricConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	ranges[9].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
	ranges[9].NumDescriptors = 2;
	ranges[9].BaseShaderRegister = DX12_SCREENSPACE_B_SHADOW_SKY_CLIP;
	ranges[9].RegisterSpace = DX12_SCREENSPACE_REGISTER_SPACE;
	params[kRootShadowSkyClipConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[kRootShadowSkyClipConstants].DescriptorTable = { 1, &ranges[9] };
	params[kRootShadowSkyClipConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[kRootInstanceTransforms].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	params[kRootInstanceTransforms].Descriptor.ShaderRegister = DX12_INSTANCE_T_MODEL_ROWS;
	params[kRootInstanceTransforms].Descriptor.RegisterSpace = DX12_INSTANCE_REGISTER_SPACE;
	params[kRootInstanceTransforms].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	// Two root descriptors keep the highres signature within D3D12's 64-DWORD budget.
	params[kRootHullConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[kRootHullConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_HULL;
	params[kRootDomainConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[kRootDomainConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_DOMAIN;
	// Static samplers accumulate: each signature binds the prefix its parameters need, so its count is the number added so far.
	D3D12_STATIC_SAMPLER_DESC samplers[5]{};
	UINT samplerCount = 0;
	const auto addSampler = [&]( D3D12_FILTER filter, D3D12_COMPARISON_FUNC comparison, UINT shaderRegister, UINT space,
	                            D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_PIXEL )
	{
		D3D12_STATIC_SAMPLER_DESC &sampler = samplers[samplerCount++];
		sampler.Filter = filter;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.MaxAnisotropy = 1;
		sampler.ComparisonFunc = comparison;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = shaderRegister;
		sampler.RegisterSpace = space;
		sampler.ShaderVisibility = visibility;
	};
	addSampler( D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_COMPARISON_FUNC_ALWAYS, DX12_PBR_S_LINEAR, DX12_PBR_REGISTER_SPACE );
	addSampler( D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR, D3D12_COMPARISON_FUNC_LESS_EQUAL, DX12_PBR_S_COMPARISON, DX12_PBR_REGISTER_SPACE );
	D3D12_ROOT_SIGNATURE_DESC desc{};
	desc.NumParameters = kRootParameterCount;
	desc.pParameters = params;
	desc.NumStaticSamplers = samplerCount;
	desc.pStaticSamplers = samplers;
	desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	Microsoft::WRL::ComPtr<ID3DBlob> blob, error;
	HRESULT hr = D3D12SerializeRootSignature( &desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: root signature serialization failed 0x%08x: %s\n", static_cast<unsigned>( hr ), error ? static_cast<const char *>( error->GetBufferPointer() ) : "unknown" );
		return false;
	}
	hr = m_pDevice->CreateRootSignature( 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS( &m_pRoot ) );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: root signature creation failed 0x%08x\n", static_cast<unsigned>( hr ) );
		return false;
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
	if ( FAILED( m_pDevice->CheckFeatureSupport( D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof( options ) ) ) || options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2 )
		return true; // Ordinary rendering does not require the lighting signature.
	// ABI 6 adds per-draw static-prop constants/triangles without coupling model draws to lightmap pages.
	D3D12_DESCRIPTOR_RANGE lightingRanges[3]{};
	lightingRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	lightingRanges[0].NumDescriptors = DX12_LIGHTING_VIEW_TABLE_COUNT;
	lightingRanges[0].BaseShaderRegister = DX12_LIGHTING_T_LOCAL_ATLAS_FIRST;
	lightingRanges[0].RegisterSpace = DX12_LIGHTING_REGISTER_SPACE;
	lightingRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	lightingRanges[1].NumDescriptors = 4;
	lightingRanges[1].BaseShaderRegister = DX12_LIGHTING_T_VISIBILITY_FACES;
	lightingRanges[1].RegisterSpace = DX12_LIGHTING_REGISTER_SPACE;
	lightingRanges[1].OffsetInDescriptorsFromTableStart = DX12_LIGHTING_T_VISIBILITY_FACES;
	lightingRanges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	lightingRanges[2].NumDescriptors = 1;
	lightingRanges[2].BaseShaderRegister = DX12_LIGHTING_T_TILE_SPECULAR;
	lightingRanges[2].RegisterSpace = DX12_LIGHTING_REGISTER_SPACE;
	lightingRanges[2].OffsetInDescriptorsFromTableStart = DX12_LIGHTING_T_TILE_SPECULAR;
	params[kRootLightingView].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[kRootLightingView].DescriptorTable.NumDescriptorRanges = 3;
	params[kRootLightingView].DescriptorTable.pDescriptorRanges = lightingRanges;
	params[kRootLightingView].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	params[kRootLightingViewConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[kRootLightingViewConstants].Descriptor.ShaderRegister = DX12_LIGHTING_B_VIEW;
	params[kRootLightingViewConstants].Descriptor.RegisterSpace = DX12_LIGHTING_REGISTER_SPACE;
	params[kRootLightingViewConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	ranges[4].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[4].NumDescriptors = 1;
	ranges[4].BaseShaderRegister = DX12_LIGHTING_T_SUN_VISIBILITY;
	ranges[4].RegisterSpace = DX12_LIGHTING_REGISTER_SPACE;
	params[kRootLightingVisibility].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[kRootLightingVisibility].DescriptorTable = { 1, &ranges[4] };
	params[kRootLightingVisibility].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[kRootPropDraw].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[kRootPropDraw].Descriptor.ShaderRegister = DX12_LIGHTING_B_PROP_DRAW;
	params[kRootPropDraw].Descriptor.RegisterSpace = DX12_LIGHTING_REGISTER_SPACE;
	params[kRootPropDraw].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	params[kRootPropTriangles].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	params[kRootPropTriangles].Descriptor.ShaderRegister = DX12_LIGHTING_T_PROP_TRIANGLES;
	params[kRootPropTriangles].Descriptor.RegisterSpace = DX12_LIGHTING_REGISTER_SPACE;
	params[kRootPropTriangles].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	ranges[7].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[7].NumDescriptors = DX12_PROBE_TABLE_COUNT;
	ranges[7].RegisterSpace = DX12_PROBE_REGISTER_SPACE;
	params[kRootProbeTable].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[kRootProbeTable].DescriptorTable = { 1, &ranges[7] };
	// Probes: pixel shaders of PBR models and the per-sprite gather of the detail vertex shader.
	params[kRootProbeTable].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	params[kRootProbeConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[kRootProbeConstants].Descriptor.RegisterSpace = DX12_PROBE_REGISTER_SPACE;
	params[kRootProbeConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	addSampler( D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR, D3D12_COMPARISON_FUNC_LESS_EQUAL, DX12_LIGHTING_S_COMPARISON, DX12_LIGHTING_REGISTER_SPACE,
	    D3D12_SHADER_VISIBILITY_ALL );
	addSampler( D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_COMPARISON_FUNC_ALWAYS, 0, DX12_PROBE_REGISTER_SPACE, D3D12_SHADER_VISIBILITY_ALL );
	desc.NumParameters = kLightingRootParameterCount;
	desc.NumStaticSamplers = samplerCount;
	blob.Reset();
	error.Reset();
	hr = D3D12SerializeRootSignature( &desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: lighting root signature serialization failed 0x%08x: %s\n", static_cast<unsigned>( hr ), error ? static_cast<const char *>( error->GetBufferPointer() ) : "unknown" );
		return true; // ValidateMap rejects lighting while the ordinary signature remains usable.
	}
	hr = m_pDevice->CreateRootSignature( 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS( &m_pLightingRoot ) );
	if ( FAILED( hr ) )
		Warning( "ShaderAPIDX12: lighting root signature creation failed 0x%08x\n", static_cast<unsigned>( hr ) );
	if ( !m_pLightingRoot )
		return true;
	ranges[5].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[5].NumDescriptors = 12;
	ranges[5].RegisterSpace = 3;
	params[kRootHighresTable].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[kRootHighresTable].DescriptorTable = { 1, &ranges[5] };
	params[kRootHighresTable].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[kRootHighresConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[kRootHighresConstants].Descriptor.RegisterSpace = 3;
	params[kRootHighresConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[kRootHighresFailure].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	params[kRootHighresFailure].Descriptor.RegisterSpace = 3;
	params[kRootHighresFailure].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	addSampler( D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_COMPARISON_FUNC_ALWAYS, 0, 3 );
	desc.NumParameters = kHighresRootParameterCount;
	desc.NumStaticSamplers = samplerCount;
	blob.Reset();
	error.Reset();
	hr = D3D12SerializeRootSignature( &desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error );
	if ( SUCCEEDED( hr ) )
		hr = m_pDevice->CreateRootSignature( 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS( &m_pHighresRoot ) );
	if ( FAILED( hr ) )
		Warning( "ShaderAPIDX12: highres root signature creation failed 0x%08x: %s\n", static_cast<unsigned>( hr ), error ? static_cast<const char *>( error->GetBufferPointer() ) : "unknown" );
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Replay distinct descriptors on the drained loading owner and up to five workers (one per spare core).
//-----------------------------------------------------------------------------
void CPipelineCacheDX12::WarmRecipes( unsigned budget, unsigned &done, unsigned &total )
{
	std::lock_guard<std::mutex> lock( m_RecipeMutex );
	total = m_Recipes.Total();
	if ( !budget || m_Recipes.Next() == total )
	{
		done = m_Recipes.Next();
		return;
	}
	const double start = Plat_FloatTime();
	unsigned compiled = 0, loaded = 0, failed = 0;
	ID3D12RootSignature *roots[] = { m_pRoot.Get(), m_pLightingRoot.Get(), m_pHighresRoot.Get() };
	while ( budget && m_Recipes.Next() < total )
	{
		struct Job
		{
			uint64_t key;
			Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
			bool created = false;
		};

		Job jobs[32];
		unsigned count = 0;
		while ( count < ARRAYSIZE( jobs ) && budget && m_Recipes.Next() < total )
		{
			const uint64_t key = m_Recipes.Pop();
			if ( m_Recipes.Find( key ) )
				continue;
			jobs[count++].key = key;
			--budget;
		}
		std::atomic<unsigned> next{ 0 };
		auto work = [&]()
		{
			for ( unsigned i = next++; i < count; i = next++ )
				m_Recipes.Replay( jobs[i].key, m_pDevice, roots, m_Library, jobs[i].pso, jobs[i].created );
		};
		std::thread workers[5];
		try
		{
			const unsigned cores = std::thread::hardware_concurrency();
			for ( unsigned i = 0; i < ARRAYSIZE( workers ) && i + 1 < count && i + 1 < cores; ++i )
				workers[i] = std::thread( work );
		}
		catch ( const std::system_error & )
		{
		}
		work();
		for ( auto &worker : workers )
			if ( worker.joinable() )
				worker.join();
		for ( unsigned i = 0; i < count; ++i )
		{
			if ( jobs[i].created )
				m_Library.Store( jobs[i].key, jobs[i].pso.Get() );
			if ( jobs[i].pso )
				m_Recipes.Publish( jobs[i].key, jobs[i].pso.Get() );
			if ( !jobs[i].pso )
				++failed;
			else if ( jobs[i].created )
				++compiled;
			else
				++loaded;
		}
	}
	done = m_Recipes.Next();
	DevMsg( "DX12 PSO warmup %u/%u: %u compiled, %u library, %u refused in %.2f ms\n",
	    done, total, compiled, loaded, failed, ( Plat_FloatTime() - start ) * 1000.0 );
}

static unsigned PipelineKeyHashDX12( const PipelineKeyDX12 &key )
{
	const uint64_t identity = key.vs ^ ( key.ps * 1099511628211ull ) ^ key.vsVariant ^ key.psVariant ^ key.gs ^
	    key.gsVariant ^ ( key.hs * 31 ) ^ ( key.ds * 131 ) ^ key.input ^ ( uint64_t( key.color ) << 8 ) ^
	    ( uint64_t( key.depth ) << 16 ) ^ key.samples ^ key.raster ^
	    ( key.lightingAbi ? 0x9E3779B97F4A7C15ull : 0ull ) ^ ( key.gbufferPass ? 0xBF58476D1CE4E5B9ull : 0ull ) ^
	    ( key.nonEnvmapSsrPayload ? 0xD6E8FEB86659FD93ull : 0ull ) ^
	    ( key.relightPayload ? 0xA0761D6478BD642Full : 0ull );
	return Mix32HashFunctor()( uint32_t( identity ) ^ uint32_t( identity >> 32 ) );
}

int CWarmPipelinesDX12::FindEntry( const PipelineKeyDX12 &key, int head ) const
{
	for ( int i = head; i >= 0; i = m_Entries[i].next )
		if ( m_Entries[i].key == key )
			return i;
	return -1;
}

WarmPipelineDX12 CWarmPipelinesDX12::Find( const PipelineKeyDX12 &key ) const
{
	const auto head = m_Heads.Find( PipelineKeyHashDX12( key ) );
	const int entry = head == m_Heads.InvalidHandle() ? -1 : FindEntry( key, m_Heads[head] );
	if ( entry < 0 )
		return {};
	return { m_Entries[entry].pipeline.Get(), m_Entries[entry].root.Get() };
}

std::shared_ptr<const CWarmPipelinesDX12> CPipelineCacheDX12::PrewarmGraphics( const WarmInput *inputs, int count,
    uint64_t nRetireFence )
{
	auto set = std::make_shared<CWarmPipelinesDX12>();
	set->m_Heads.Reserve( count );
	set->m_Entries.EnsureCapacity( count );
	for ( int i = 0; i < count; ++i )
	{
		const auto &input = inputs[i];
		const auto head = set->m_Heads.Insert( PipelineKeyHashDX12( input.key ), -1 );
		int &first = set->m_Heads[head];
		if ( set->FindEntry( input.key, first ) >= 0 )
			continue;
		ID3D12RootSignature *root = GraphicsRoot( input.key );
		if ( !root )
			continue;
		auto *request = CapturePipeline( input.key, input.stages, input.layout, nRetireFence );
		first = set->m_Entries.AddToTail( { input.key, request->Resolve(), root, first } );
	}
	return set;
}

void CPipelineCacheDX12::Shutdown()
{
	// Workers hold requests and use the library, the recipes and the device: join them before any of those go.
	StopAsync();
	{
		std::lock_guard<std::mutex> lock( m_FallbackMutex );
		m_Fallbacks.clear();
	}
	m_Recipes.Close();
	m_Library.Close();
	m_Entries.Purge();
	++m_nPipelineEpoch;
	m_nLastPipelineIndex = -1;
	memset( m_PipelineHints, 0, sizeof( m_PipelineHints ) );
	m_FreeResourceDescriptors.Purge();
	m_GeometryInFlight.Purge();
	m_VertexPage = {};
	m_IndexPage = {};
	++m_nRetainEpoch;
	for ( int i = 0; i < m_UploadPages.Count(); ++i )
		if ( m_UploadPages[i].mapped )
			m_UploadPages[i].resource->Unmap( 0, nullptr );
	m_UploadPages.Purge();
	m_nDrawUploadPages = 0;
	m_nUploadPageHint = 0;
	m_nUploadFrame = 0;
	m_nLastUploadTrimFrame = ~0ull;
	m_Stats = {};
	m_pZeroConstants.Reset();
	m_nZeroConstantAddress = 0;
	m_Bindings.Shutdown();
	m_pRoot.Reset();
	m_pLightingRoot.Reset();
	m_pHighresRoot.Reset();
	m_pBoundRoot = nullptr;
	m_ScreenSpaceNullTable = {};
	m_nScreenSpaceNullTableFence = 0;
	for ( auto &table : m_SceneCBVTables )
		table = {};
	m_pDevice = nullptr;
	m_NullSrv = {};
	m_LinearClampSampler = {};
	m_nResourceStride = m_nSamplerStride = 0;
	m_nLastReclaimedFence = 0;
	m_bReclaimDirty = true;
}

//-----------------------------------------------------------------------------
// Purpose: Starts upload demand accounting for a renderer frame
//-----------------------------------------------------------------------------
void CPipelineCacheDX12::BeginUploadFrame( uint64_t nFrame )
{
	m_nUploadFrame = nFrame;
	m_Stats.uploadFrameAllocations = 0;
	m_Stats.uploadFrameBytes = 0;
	m_Stats.uploadFramePagesCreated = 0;
}

void CPipelineCacheDX12::ResetStats()
{
	StatsDX12 stats{};
	stats.uploadFrameAllocations = m_Stats.uploadFrameAllocations;
	stats.uploadFrameBytes = m_Stats.uploadFrameBytes;
	stats.uploadFramePagesCreated = m_Stats.uploadFramePagesCreated;
	stats.uploadPoolPages = m_Stats.uploadPoolPages;
	stats.uploadPoolCapacityBytes = m_Stats.uploadPoolCapacityBytes;
	stats.uploadPoolBufferBytes = m_Stats.uploadPoolBufferBytes;
	m_Stats = stats;
}

//-----------------------------------------------------------------------------
// Purpose: Persistent CPU-only SRV slot; released slots are recycled by fence
//-----------------------------------------------------------------------------
D3D12_CPU_DESCRIPTOR_HANDLE CPipelineCacheDX12::AcquireResourceDescriptor( uint64_t nLastUseFence )
{
	// Released slots are reused only after the fence that could still replay a copy from them completes.
	if ( m_FreeResourceDescriptors.Count() && m_FreeResourceDescriptors.Head().fence <= m_nLastReclaimedFence )
	{
		const D3D12_CPU_DESCRIPTOR_HANDLE descriptor = m_FreeResourceDescriptors.Head().descriptor;
		m_FreeResourceDescriptors.Remove( 0 );
		return descriptor;
	}
	return m_Bindings.AllocatePersistentResource( 1, nLastUseFence ).cpu;
}

void CPipelineCacheDX12::ReleaseResourceDescriptor( D3D12_CPU_DESCRIPTOR_HANDLE descriptor, uint64_t nRetireFence )
{
	// Recorded table copies read these CPU-only source slots at replay; retire them by fence.
	if ( descriptor.ptr )
	{
		m_FreeResourceDescriptors.AddToTail( { descriptor, nRetireFence } );
		++m_nSrvDescriptorEpoch;
	}
}

void CPipelineCacheDX12::MarkDrawUploadPage( UploadPage &page )
{
	if ( !page.drawPage && page.capacity == StandardUploadPageBytes() )
	{
		page.drawPage = true;
		++m_nDrawUploadPages;
		m_nDrawUploadHighWater = MAX( m_nDrawUploadHighWater, m_nDrawUploadPages );
	}
}

CPipelineCacheDX12::UploadPage *CPipelineCacheDX12::CreateUploadPage( size_t bytes )
{
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = MAX( StandardUploadPageBytes(), ( bytes + 65535u ) & ~size_t( 65535u ) ) + kConstantBufferMaxBytes;
	desc.Height = desc.SampleDesc.Count = 1;
	desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	UploadPage page{};
	if ( FAILED( CreateCommittedResourceDX12( m_pDevice, &m_UploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
	         D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS( &page.resource ), "upload pages", "DX12 upload page" ) ) )
		return nullptr;
	void *mapped = nullptr;
	D3D12_RANGE read{};
	if ( FAILED( page.resource->Map( 0, &read, &mapped ) ) )
		return nullptr;
	page.mapped = static_cast<unsigned char *>( mapped );
	page.gpu = page.resource->GetGPUVirtualAddress();
	page.capacity = static_cast<size_t>( desc.Width ) - kConstantBufferMaxBytes;
	m_nUploadPageHint = m_UploadPages.AddToTail( page );
	++m_Stats.uploadPagesCreated;
	++m_Stats.uploadFramePagesCreated;
	++m_Stats.uploadPoolPages;
	m_Stats.uploadPoolCapacityBytes += page.capacity;
	m_Stats.uploadPoolBufferBytes += desc.Width;
	return &m_UploadPages[m_nUploadPageHint];
}

//-----------------------------------------------------------------------------
// Purpose: Sub-allocates from fence-retired upload pages, optionally
//          swapping red/blue of vertex colors while copying
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::AllocateUploadLocked( const void *pData, size_t nBytes, size_t nAllocationBytes, size_t nAlignment, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress, ID3D12Resource **ppSource, size_t *pSourceOffset, const uint32_t *pSwapOffsets, size_t nSwapCount, size_t nVertexStride, unsigned char **ppMapped )
{
	if ( ( !pData && !ppMapped ) || !nBytes || nAllocationBytes < nBytes || !nAlignment )
		return false;
	if ( nSwapCount && ( !pSwapOffsets || !nVertexStride || nBytes % nVertexStride ) )
		return false;
	for ( size_t i = 0; i < nSwapCount; ++i )
		if ( pSwapOffsets[i] > nVertexStride || nVertexStride - pSwapOffsets[i] < 4 )
			return false;
	// Pages are write-back system memory only on cache-coherent UMA (see Initialize); elsewhere they are the write-combined
	// upload heap, so this path only ever writes them (no reads, no compares).
	UploadPage *chosen = nullptr;
	size_t offset = 0;
	// Try the page that served the previous allocation before scanning; pages fill front to back.
	const auto fits = [&]( UploadPage &page )
	{
		// Structured records may have a non-power-of-two stride; ordinary uploads keep bitmask alignment.
		size_t padding;
		if ( nAlignment & ( nAlignment - 1 ) )
		{
			const size_t remainder = page.used % nAlignment;
			padding = remainder ? nAlignment - remainder : 0;
		}
		else
			padding = ( nAlignment - ( page.used & ( nAlignment - 1 ) ) ) & ( nAlignment - 1 );
		if ( page.used <= page.capacity && padding <= page.capacity - page.used && page.capacity - page.used - padding >= nAllocationBytes )
		{
			const size_t start = page.used + padding;
			chosen = &page;
			offset = start;
			return true;
		}
		return false;
	};
	if ( m_nUploadPageHint < m_UploadPages.Count() && fits( m_UploadPages[m_nUploadPageHint] ) )
	{
	}
	else
		for ( int i = 0; i < m_UploadPages.Count(); ++i )
			if ( fits( m_UploadPages[i] ) )
			{
				m_nUploadPageHint = i;
				break;
			}
	if ( !chosen )
	{
		chosen = CreateUploadPage( nAllocationBytes );
		if ( !chosen )
			return false;
	}
	if ( !ppSource )
		MarkDrawUploadPage( *chosen );
	if ( ppMapped )
		*ppMapped = chosen->mapped + offset;
	else
		memcpy( chosen->mapped + offset, pData, nBytes );
	if ( nSwapCount )
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 UploadColorSwap", DX12_DRAW_ZONES_ACTIVE );
		// Convert from the CPU source; the destination is only written.
		const unsigned char *pSourceBytes = static_cast<const unsigned char *>( pData );
		for ( size_t vertex = 0; vertex < nBytes / nVertexStride; ++vertex )
			for ( size_t i = 0; i < nSwapCount; ++i )
			{
				const size_t colorOffset = vertex * nVertexStride + pSwapOffsets[i];
				uint32_t color;
				memcpy( &color, pSourceBytes + colorOffset, sizeof( color ) );
				color = ( color & 0xff00ff00u ) | ( ( color & 0x00ff0000u ) >> 16 ) | ( ( color & 0x000000ffu ) << 16 );
				memcpy( chosen->mapped + offset + colorOffset, &color, sizeof( color ) );
			}
	}
	if ( nAllocationBytes > nBytes )
		memset( chosen->mapped + offset + nBytes, 0, nAllocationBytes - nBytes );
	const uint64_t nAlignedBytes = static_cast<uint64_t>( offset - chosen->used + nAllocationBytes );
	++m_Stats.uploadAllocations;
	++m_Stats.uploadFrameAllocations;
	m_Stats.uploadBytes += nAlignedBytes;
	m_Stats.uploadFrameBytes += nAlignedBytes;
	m_Stats.uploadPeakFrameBytes = MAX( m_Stats.uploadPeakFrameBytes, m_Stats.uploadFrameBytes );
	chosen->idleSinceFrame = ~0ull;
	chosen->used = offset + nAllocationBytes;
	chosen->fence = MAX( nRetireFence, chosen->fence );
	nGpuAddress = chosen->gpu + offset;
	if ( ppSource )
		*ppSource = chosen->resource.Get();
	if ( pSourceOffset )
		*pSourceOffset = offset;
	return true;
}

bool CPipelineCacheDX12::ReserveTextureUpload( size_t bytes, uint64_t fence, ID3D12Resource **resource, size_t &offset, unsigned char **mapped )
{
	D3D12_GPU_VIRTUAL_ADDRESS unused;
	return AllocateUploadLocked( nullptr, bytes, bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, fence, unused, resource, &offset, nullptr, 0, 0, mapped );
}

bool CPipelineCacheDX12::ReserveWorkerSlices( uint32_t descriptors, size_t bytes, uint64_t nRetireFence,
    DescriptorSliceDX12 &descriptorSlice, UploadSliceDX12 &uploadSlice )
{
	uploadSlice = {};
	if ( bytes )
	{
		constexpr auto alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		if ( !AllocateUploadLocked( nullptr, bytes, bytes, alignment, nRetireFence, uploadSlice.gpu,
		         &uploadSlice.resource, &uploadSlice.offset, nullptr, 0, 0, &uploadSlice.mapped ) )
			return false;
		MarkDrawUploadPage( m_UploadPages[m_nUploadPageHint] );
	}
	uploadSlice.bytes = bytes;
	descriptorSlice =
	    descriptors ? m_Bindings.ResourceHeap().ReserveSlice( descriptors, nRetireFence ) : DescriptorSliceDX12{};
	return descriptorSlice.remaining.count == descriptors;
}

//-----------------------------------------------------------------------------
// Purpose: Transient upload retired with retireFence
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::UploadTransient( const void *pData, size_t nBytes, size_t nAllocationBytes, size_t nAlignment, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress, const uint32_t *pSwapOffsets, size_t nSwapCount, size_t nVertexStride )
{
	if ( nAlignment & ( nAlignment - 1 ) )
		return false;
	return AllocateUploadLocked( pData, nBytes, nAllocationBytes, nAlignment, nRetireFence, nGpuAddress, nullptr, nullptr, pSwapOffsets, nSwapCount, nVertexStride );
}

//-----------------------------------------------------------------------------
// Purpose: Uploads structured data with an element-aligned resource offset
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::UploadStructured( const void *pData, size_t nBytes, uint32_t nStride, uint64_t nRetireFence, ID3D12Resource **ppResource, uint64_t *pOffset )
{
	if ( !ppResource || !pOffset )
		return false;
	*ppResource = nullptr;
	*pOffset = 0;
	if ( !nStride || nBytes % nStride )
		return false;
	D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
	size_t offset = 0;
	if ( !AllocateUploadLocked( pData, nBytes, nBytes, nStride, nRetireFence, gpu, ppResource, &offset, nullptr, 0, 0 ) )
		return false;
	*pOffset = static_cast<uint64_t>( offset );
	m_bReclaimDirty = true;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Keeps an external draw resource alive until its recording completes
//-----------------------------------------------------------------------------
void CPipelineCacheDX12::RetainExternalResource( ID3D12Resource *pResource, uint64_t nRetireFence )
{
	if ( pResource )
	{
		RetainGeometryLocked( pResource, nRetireFence );
		m_bReclaimDirty = true;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Keeps a static geometry resource alive until retireFence completes
//-----------------------------------------------------------------------------
void CPipelineCacheDX12::RetainGeometryLocked( ID3D12Resource *pResource, uint64_t nRetireFence )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 RetainGeometry", DX12_DRAW_ZONES_ACTIVE );
	UtlHashHandle_t hFlight = m_GeometryInFlight.Find( pResource );
	if ( hFlight == m_GeometryInFlight.InvalidHandle() )
	{
		hFlight = m_GeometryInFlight.Insert( pResource, RetiredResource{} );
		m_GeometryInFlight[hFlight].resource = pResource;
	}
	RetiredResource &flight = m_GeometryInFlight[hFlight];
	flight.fence = MAX( nRetireFence, flight.fence );
}

// Append only: a modified mesh gets a fresh slice, never bytes an earlier draw
// may still reference. Each cursor serves a single read state on the direct queue.
bool CPipelineCacheDX12::CopyStaticBuffer( CCommandRecorderDX12 *list, StaticBufferPage *page, ID3D12Resource *source,
    size_t sourceOffset, size_t bytes, D3D12_RESOURCE_STATES drawState, const char *name,
    Microsoft::WRL::ComPtr<ID3D12Resource> &resource, D3D12_GPU_VIRTUAL_ADDRESS &address )
{
	constexpr size_t kPageBytes = 1024 * 1024;
	const bool packed = m_bVramFit && page && bytes <= kPageBytes / 4;
	size_t offset = 0;
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	if ( packed && page->resource && bytes <= kPageBytes - page->used )
	{
		resource = page->resource;
		offset = page->used;
		barrier.Transition.pResource = resource.Get();
		barrier.Transition.StateBefore = drawState;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
		list->ResourceBarrier( 1, &barrier );
	}
	else
	{
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = packed ? kPageBytes : ( bytes + 3u ) & ~size_t( 3u );
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if ( FAILED( CreateCommittedResourceDX12( m_pDevice, &heap, D3D12_HEAP_FLAG_NONE, &desc,
		         D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS( &resource ), "other", name ) ) )
			return false;
		if ( packed )
			page->resource = resource;
	}
	list->CopyBufferRegion( resource.Get(), offset, source, sourceOffset, bytes );
	barrier.Transition.pResource = resource.Get();
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	barrier.Transition.StateAfter = drawState;
	list->ResourceBarrier( 1, &barrier );
	if ( packed )
		page->used = ( offset + bytes + 15u ) & ~size_t( 15u );
	address = resource->GetGPUVirtualAddress() + offset;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Dynamic buffers upload transiently; static buffers get a default-heap
//          copy that is reused while the content version matches
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::EnsureGeometryBuffer( CCommandRecorderDX12 *pList, CVertexBufferDX12 &buffer, size_t nUsedBytes, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress, const uint32_t *pSwapOffsets, size_t nSwapCount, size_t nVertexStride )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 EnsureGeometryBuffer", DX12_DRAW_ZONES_ACTIVE );
	if ( !pList || !nUsedBytes || !buffer.Stride() || nUsedBytes > buffer.Data().size() )
		return false;
	if ( buffer.IsDynamic() )
		return UploadTransient( buffer.Data().data(), nUsedBytes, nUsedBytes, 16, nRetireFence, nGpuAddress, pSwapOffsets, nSwapCount, nVertexStride ? nVertexStride : buffer.Stride() );
	const bool current = buffer.NativeResource() && buffer.NativeDevice() == m_pDevice && buffer.NativeResourceVersion() == buffer.ContentVersion() && buffer.NativeResourceBytes() >= nUsedBytes;
	// Retention for this fence already exists; skip the table update.
	if ( current && buffer.IsRetainedFor( nRetireFence, m_nRetainEpoch ) )
	{
		nGpuAddress = buffer.NativeAddress();
		return true;
	}
	if ( current )
	{
		nGpuAddress = buffer.NativeAddress();
		RetainGeometryLocked( buffer.NativeResource(), nRetireFence );
		buffer.MarkRetained( nRetireFence, m_nRetainEpoch );
		return true;
	}
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	D3D12_GPU_VIRTUAL_ADDRESS uploadGpu = 0;
	ID3D12Resource *uploadSource = nullptr;
	size_t uploadOffset = 0;
	if ( !AllocateUploadLocked( buffer.Data().data(), nUsedBytes, ( nUsedBytes + 3u ) & ~size_t( 3u ), 16, nRetireFence, uploadGpu, &uploadSource, &uploadOffset, pSwapOffsets, nSwapCount, nVertexStride ? nVertexStride : buffer.Stride() ) )
		return false;
	if ( !CopyStaticBuffer( pList, &m_VertexPage, uploadSource, uploadOffset, nUsedBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
	         "DX12 static vertex buffer", resource, nGpuAddress ) )
		return false;
	buffer.NativeResourceRef() = std::move( resource );
	buffer.SetNativeResourceVersion( buffer.ContentVersion(), nUsedBytes, m_pDevice, nGpuAddress );
	RetainGeometryLocked( buffer.NativeResource(), nRetireFence );
	buffer.MarkRetained( nRetireFence, m_nRetainEpoch );
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Index-buffer counterpart of EnsureGeometryBuffer
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::EnsureIndexBuffer( CCommandRecorderDX12 *pList, CIndexBufferDX12 &buffer, size_t nUsedBytes, uint64_t nRetireFence, D3D12_GPU_VIRTUAL_ADDRESS &nGpuAddress )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 EnsureIndexBuffer", DX12_DRAW_ZONES_ACTIVE );
	if ( !pList || !nUsedBytes || nUsedBytes > buffer.Data().size() )
		return false;
	if ( buffer.IsDynamic() )
		return UploadTransient( buffer.Data().data(), nUsedBytes, nUsedBytes, 4, nRetireFence, nGpuAddress );
	const bool current = buffer.NativeResource() && buffer.NativeDevice() == m_pDevice && buffer.NativeResourceVersion() == buffer.ContentVersion() && buffer.NativeResourceBytes() >= nUsedBytes;
	if ( current && buffer.IsRetainedFor( nRetireFence, m_nRetainEpoch ) )
	{
		nGpuAddress = buffer.NativeAddress();
		return true;
	}
	if ( current )
	{
		nGpuAddress = buffer.NativeAddress();
		RetainGeometryLocked( buffer.NativeResource(), nRetireFence );
		buffer.MarkRetained( nRetireFence, m_nRetainEpoch );
		return true;
	}
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	D3D12_GPU_VIRTUAL_ADDRESS uploadGpu = 0;
	ID3D12Resource *uploadSource = nullptr;
	size_t uploadOffset = 0;
	if ( !AllocateUploadLocked( buffer.Data().data(), nUsedBytes, ( nUsedBytes + 3u ) & ~size_t( 3u ), 4, nRetireFence, uploadGpu, &uploadSource, &uploadOffset, nullptr, 0, 0 ) )
		return false;
	if ( !CopyStaticBuffer( pList, &m_IndexPage, uploadSource, uploadOffset, nUsedBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER,
	         "DX12 static index buffer", resource, nGpuAddress ) )
		return false;
	buffer.NativeResourceRef() = std::move( resource );
	buffer.SetNativeResourceVersion( buffer.ContentVersion(), nUsedBytes, m_pDevice, nGpuAddress );
	RetainGeometryLocked( buffer.NativeResource(), nRetireFence );
	buffer.MarkRetained( nRetireFence, m_nRetainEpoch );
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Shader-visible pixel and vertex 16-sampler tables for this draw
//-----------------------------------------------------------------------------
SamplerTablesDX12 CPipelineCacheDX12::PrepareSamplerTables( const D3D12_SAMPLER_DESC ( &samplers )[32], const uint16_t ( &ids )[32], uint64_t nRetireFence )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 SamplerDescriptorAllocation", DX12_DRAW_ZONES_ACTIVE );
	// Callers supply canonical descriptions: unused slots hold DefaultSamplerDesc with id 0.
	constexpr uint32_t kTable = CBindingCacheDX12::kSamplerTableSize;
	static_assert( 2 * kTable == 32, "pixel and vertex sampler tables" );
	SamplerTablesDX12 tables;
	// The pixel table acquired first is touched at nRetireFence, so acquiring the vertex table cannot recycle it.
	tables.pixel = m_Bindings.AcquireSamplerTable( reinterpret_cast<const D3D12_SAMPLER_DESC( & )[kTable]>( samplers[0] ), reinterpret_cast<const uint16_t ( & )[kTable]>( ids[0] ), nRetireFence );
	if ( tables.pixel.count == kTable )
		tables.vertex = m_Bindings.AcquireSamplerTable( reinterpret_cast<const D3D12_SAMPLER_DESC( & )[kTable]>( samplers[kTable] ), reinterpret_cast<const uint16_t ( & )[kTable]>( ids[kTable] ), nRetireFence );
	return tables;
}

//-----------------------------------------------------------------------------
// Purpose: Viewport and scissor, filtered per recording fence
//-----------------------------------------------------------------------------
void CPipelineCacheDX12::BindDrawState( CCommandRecorderDX12 *pList, const D3D12_VIEWPORT &viewport, const D3D12_RECT &scissor, uint64_t nRetireFence )
{
	const bool reset = !m_bDrawStateValid || m_nDrawStateFence != nRetireFence;
	if ( reset || memcmp( &m_BoundViewport, &viewport, sizeof( viewport ) ) )
	{
		pList->RSSetViewports( 1, &viewport );
		m_BoundViewport = viewport;
	}
	if ( reset || memcmp( &m_BoundScissor, &scissor, sizeof( scissor ) ) )
	{
		pList->RSSetScissorRects( 1, &scissor );
		m_BoundScissor = scissor;
	}
	m_nDrawStateFence = nRetireFence;
	m_bDrawStateValid = true;
}

//-----------------------------------------------------------------------------
// Purpose: Uploads constants and binds descriptor heaps, SRV/sampler tables and
//          root CBVs for one draw, skipping state already bound in this recording
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::CaptureConstant( CCommandRecorderDX12 *list, UINT slot, const void *source,
    size_t bytes, size_t copyBytes, uint64_t fence )
{
	const UINT padded = ( static_cast<UINT>( bytes ) + 255 ) & ~255u;
	// Carve immutable output slices from one owner-side page reservation.
	// Replay fills them before the frame's (ordered, single-fence) Execute.
	if ( m_nCaptureFence != fence || m_nCaptureRemaining < padded )
	{
		const UINT grant = MAX( 65536u, padded );
		D3D12_GPU_VIRTUAL_ADDRESS base;
		unsigned char *mapped;
		if ( !AllocateUploadLocked( nullptr, grant, grant, 256, fence, base, nullptr, nullptr, nullptr, 0, 0, &mapped ) )
			return false;
		list->ConstantArena( mapped, base );
		m_nCaptureRemaining = grant;
		m_nCaptureFence = fence;
	}
	list->UploadConstant( slot, source, static_cast<UINT>( copyBytes ), static_cast<UINT>( bytes ) );
	m_nCaptureRemaining -= padded;
	return true;
}

bool CPipelineCacheDX12::PrepareBindings( CCommandRecorderDX12 *pList, const BindingInputDX12 &input, bool publish )
{
	if ( !pList )
		return false;
	if ( !input.samplerTables.Valid() || !m_nZeroConstantAddress )
		return false;
	// Reserve every ordinary draw table before consulting generation-keyed caches. A later SRV
	// allocation must not roll the heap after either stage has captured its native CBV table.
	const bool neutralTable = input.screenSpaceTable.count == 0;
	const bool neutralTableStale = neutralTable && ( m_nScreenSpaceNullTableFence != input.retireFence || m_ScreenSpaceNullTable.generation != ResourceHeapGeneration() );
	const uint32_t descriptorCount = 34u + ( input.nativeStage[0] ? 8u : 0u ) + ( input.nativeStage[1] ? 8u : 0u ) +
	    ( neutralTableStale ? DX12_SCREENSPACE_TABLE_COUNT : 0u );
	if ( !ReserveResourceDescriptors( descriptorCount, input.retireFence ) )
		return false;
	if ( neutralTable ? !PrepareScreenSpaceNullTable( input.retireFence ) :
	                    ( input.screenSpaceTable.count != DX12_SCREENSPACE_TABLE_COUNT || !input.screenSpaceTable.gpu.ptr || input.screenSpaceTable.generation != ResourceHeapGeneration() ) )
		return false;
	const auto sceneGeneration = ResourceHeapGeneration();
	const SceneCBVTableDX12 *sceneCBVs = nullptr;
	for ( const auto &cached : m_SceneCBVTables )
		if ( cached.fence == input.retireFence && cached.table.generation == sceneGeneration &&
		    cached.sky == input.shadowSkyClipConstants && cached.scene == input.sceneConstants && cached.table.count )
		{
			sceneCBVs = &cached;
			break;
		}
	if ( !sceneCBVs )
	{
		const auto table = AllocateTransientResources( 2, input.retireFence );
		if ( table.count != 2 )
			return false;
		D3D12_CONSTANT_BUFFER_VIEW_DESC desc{ input.shadowSkyClipConstants ? input.shadowSkyClipConstants :
		                                                                     m_nZeroConstantAddress,
		    kSceneConstantDescriptorBytesDX12 };
		m_pDevice->CreateConstantBufferView( &desc, table.cpu );
		desc.BufferLocation = input.sceneConstants ? input.sceneConstants : m_nZeroConstantAddress;
		m_pDevice->CreateConstantBufferView( &desc, { table.cpu.ptr + m_nResourceStride } );
		auto &cached = m_SceneCBVTables[m_nSceneCBVTable++ % ARRAYSIZE( m_SceneCBVTables )];
		cached = { table, input.shadowSkyClipConstants, input.sceneConstants, input.retireFence };
		sceneCBVs = &cached;
	}
	if ( input.lightingAbi && ( !m_pLightingRoot || input.lightingViewTable.count != DX12_LIGHTING_RESOURCE_TABLE_COUNT || !input.lightingViewTable.gpu.ptr || !input.lightingViewConstants || !input.propDrawConstants || !input.propTriangles || input.lightingViewTable.generation != ResourceHeapGeneration() || ( ( input.lightingVisibilityRequired || input.lightingVisibilityTable.count ) && ( input.lightingVisibilityTable.count != 1 || !input.lightingVisibilityTable.gpu.ptr || input.lightingVisibilityTable.generation != ResourceHeapGeneration() ) ) ) )
		return false;
	if ( input.highresAbi && ( !m_pHighresRoot || input.highresTable.count != 12 || !input.highresTable.gpu.ptr || input.highresTable.generation != ResourceHeapGeneration() || !input.highresConstants || !input.highresFailure ) )
		return false;
	if ( input.pbrSpotsTable.count && ( input.pbrSpotsTable.count != DX12_PBR_TABLE_COUNT || !input.pbrSpotsTable.gpu.ptr || input.pbrSpotsTable.generation != ResourceHeapGeneration() ) )
		return false;
	if ( input.probeAbi && ( !input.lightingAbi || input.probeTable.count != DX12_PROBE_TABLE_COUNT || !input.probeTable.gpu.ptr || input.probeTable.generation != ResourceHeapGeneration() || !input.probeConstants ) )
		return false;
	const SIZE_T resourceStride = m_nResourceStride;
	// Constant uploads are fence-scoped: an unchanged (version, shader, extent) slot keeps its address, and a
	// small per-bank table catches versions revisited within the same recording fence (A/B/A material
	// alternation). Uploads come from fence-retired transient pages, so no cross-fence pinning is needed.
	D3D12_GPU_VIRTUAL_ADDRESS constantAddresses[10]; // every slot is assigned or the call fails
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 ConstantBindings", DX12_DRAW_ZONES_ACTIVE );
		for ( unsigned i = 0; i < 10; ++i )
		{
			// Cache banks 0-5 are shader register files; 6-9 are the four extension buffers.
			const unsigned bank = i < 3 ? i : ( i == 3 ? 6 : ( i <= 6 ? i - 1 : i ) );
			size_t nBytes = input.constantSizes[i];
			if ( bank < 6 )
			{
				const size_t registerSize = ( i == 2 || i == 6 ) ? sizeof( uint32_t ) : 16;
				const size_t count = input.consumedRegisters[bank];
				if ( count * registerSize > nBytes )
					return false;
				nBytes = count * registerSize;
			}
			// Root CBVs have no extent; an empty bank reads the persistent zero buffer.
			if ( !nBytes )
			{
				constantAddresses[i] = m_nZeroConstantAddress;
				continue;
			}
			const uint64_t version = input.constantVersions[bank], shaderId = bank < 6 ? input.constantShaderIds[bank] : 0;
			LastConstantSlot &last = m_LastConstantSlots[i];
			if ( version && last.fence == input.retireFence && last.version == version && last.shaderId == shaderId && last.bytes == nBytes )
			{
				constantAddresses[i] = last.address;
				++m_Stats.constantHits;
				continue;
			}
			const size_t uploadBytes = MAX( nBytes, size_t( 4 ) );
			const size_t size = ( uploadBytes + 255 ) & ~size_t( 255 );
			if ( size > kConstantBufferMaxBytes )
				return false;
			D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
			if ( version )
			{
				LastConstantSlot &recent = m_RecentConstants[bank][Mix32HashFunctor()( static_cast<uint32_t>( version ) ^ static_cast<uint32_t>( version >> 32 ) ^ static_cast<uint32_t>( shaderId ) * 0x9E3779B1u ) & ( kRecentConstants - 1 )];
				if ( recent.fence == input.retireFence && recent.version == version && recent.shaderId == shaderId && recent.bytes == nBytes )
				{
					gpu = recent.address;
					++m_Stats.constantHits;
				}
				else
				{
					if ( !input.constantData[i] )
						return false;
					++m_Stats.constantUploads;
					if ( !AllocateUploadLocked( input.constantData[i], nBytes, size, 256, input.retireFence, gpu, nullptr, nullptr, nullptr, 0, 0 ) )
						return false;
					recent = { input.retireFence, version, shaderId, nBytes, gpu };
				}
				last = { input.retireFence, version, shaderId, nBytes, gpu };
			}
			else
			{
				++m_Stats.transientConstants;
				last.fence = 0;
				if ( !AllocateUploadLocked( input.constantData[i], uploadBytes, size, 256, input.retireFence, gpu, nullptr, nullptr, nullptr, 0, 0 ) )
					return false;
			}
			constantAddresses[i] = gpu;
		}
	}
	// Native space-1 CBV tables exist only for stages bound to native records; legacy-only draws skip them.
	D3D12_GPU_DESCRIPTOR_HANDLE nativeTables[2]{};
	for ( unsigned stage = 0; stage < 2; ++stage )
	{
		if ( !input.nativeStage[stage] )
			continue;
		uint8_t live = 0;
		bool changed = false;
		for ( unsigned slot = 0; slot < 8; ++slot )
		{
			const unsigned i = stage * 8 + slot;
			const size_t nBytes = ( input.nativeCBufferMask[stage] & ( 1u << slot ) ) ? input.nativeSizes[i] : 0;
			if ( !nBytes )
				continue;
			live |= uint8_t( 1u << slot );
			if ( !input.nativeData[i] || nBytes > kConstantBufferMaxBytes || ( nBytes & 15 ) )
				return false;
			const uint64_t version = input.nativeVersions[i];
			const size_t nCopy = input.nativeCopyBytes[i] && input.nativeCopyBytes[i] < nBytes ? input.nativeCopyBytes[i] : nBytes;
			LastConstantSlot &last = m_LastNativeSlots[i];
			// shaderId holds the slice size here; an upload that copied at least this draw's prefix serves it.
			if ( version && last.fence == input.retireFence && last.version == version && last.shaderId == nBytes && last.bytes >= nCopy )
			{
				++m_Stats.constantHits;
				continue;
			}
			m_NativeTableCache[stage].fence = 0; // A later allocation may abort this draw after changing a slot.
			if ( !CaptureConstant( pList, i, input.nativeData[i], nBytes, nCopy, input.retireFence ) )
				return false;
			++m_Stats.constantUploads;
			last = { input.retireFence, version, nBytes, nCopy, 0 };
			changed = true;
		}
		// An unchanged address set within this fence reuses the previous table.
		NativeTableCache &cached = m_NativeTableCache[stage];
		if ( !changed && cached.live == live && cached.fence == input.retireFence && cached.heapGeneration == ResourceHeapGeneration() )
		{
			nativeTables[stage] = cached.gpu;
			continue;
		}
		const DescriptorRangeDX12 table = m_Bindings.AllocateDescriptors( 8, input.retireFence );
		if ( table.count != 8 )
			return false;
		pList->WriteNativeCbvTable( table.cpu, static_cast<UINT>( resourceStride ), stage, live, m_nZeroConstantAddress );
		cached.live = live;
		cached.gpu = table.gpu;
		cached.fence = input.retireFence;
		cached.heapGeneration = table.generation;
		nativeTables[stage] = table.gpu;
	}
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 SRVBindings", DX12_DRAW_ZONES_ACTIVE );
		const auto heap = ResourceHeapGeneration();
		if ( input.texturesUnchanged && ( !publish || m_LastSrvTable.gpu.ptr ) &&
		    m_bLastSrvTableIsPrevious && m_LastSrvTable.fence == input.retireFence &&
		    m_LastSrvTable.heapGeneration == heap && m_LastSrvTable.descriptorEpoch == m_nSrvDescriptorEpoch )
			++m_Stats.srvTableHits;
		else
		{
			auto table = m_Bindings.AllocateDescriptors( 32, input.retireFence );
			if ( table.count != 32 )
				return false;
			UINT missing = 0;
			for ( unsigned i = 0; i < 32; ++i )
				if ( !input.srvSources[i].ptr )
				{
					missing |= 1u << i;
					if ( input.textures[i] )
						RetainExternalResource( input.textures[i], input.retireFence );
				}
			pList->ResolveSrvTable( input.srvSources, input.textures, input.srvDescs, missing, UINT( resourceStride ),
			    table.cpu, table.gpu, input.retireFence, heap, m_nSrvDescriptorEpoch, publish );
			m_LastSrvTable.gpu = publish ? table.gpu : D3D12_GPU_DESCRIPTOR_HANDLE{};
			m_bLastSrvTableIsPrevious = !missing;
			m_LastSrvTable.fence = input.retireFence;
			m_LastSrvTable.heapGeneration = heap;
			m_LastSrvTable.descriptorEpoch = m_nSrvDescriptorEpoch;
		}
	}
	// The lighting view table precedes ordinary draw tables; a missing reservation must not bind a stale handle.
	if ( input.lightingAbi && ( input.lightingViewTable.generation != ResourceHeapGeneration() || ( input.lightingVisibilityTable.count && input.lightingVisibilityTable.generation != ResourceHeapGeneration() ) ) )
		return false;
	if ( ( input.highresAbi && input.highresTable.generation != ResourceHeapGeneration() ) || ( input.pbrSpotsTable.count && input.pbrSpotsTable.generation != ResourceHeapGeneration() ) ||
	    ( input.probeAbi && input.probeTable.generation != ResourceHeapGeneration() ) ||
	    ( neutralTable ? m_ScreenSpaceNullTable.generation : input.screenSpaceTable.generation ) != ResourceHeapGeneration() )
		return false;
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 RootTables", DX12_DRAW_ZONES_ACTIVE );
		// Capture desired root arguments, not differences against the last draw
		// on this thread. Binding state belongs to the worker's native list.
		auto &packet = publish ? m_LastBindings.packet : pList->CaptureBindings();
		packet.used = 0;
		static_assert( kHighresRootParameterCount == ARRAYSIZE( packet.values ) );
		packet.root = input.highresAbi ? m_pHighresRoot.Get() : input.lightingAbi ? m_pLightingRoot.Get() :
		                                                                            m_pRoot.Get();
		packet.heaps[0] = m_Bindings.ResourceHeap().Heap();
		packet.heaps[1] = m_Bindings.SamplerHeap().Heap();
		constexpr auto bit = []( UINT i )
		{
			return uint64_t( 1 ) << i;
		};
		packet.tables = 15 | bit( kRootNativeVertex ) | bit( kRootNativePixel ) | bit( kRootPbrSpots ) | bit( kRootScreenSpaceTable ) |
		    bit( kRootShadowSkyClipConstants ) | bit( kRootLightingView ) | bit( kRootLightingVisibility ) |
		    bit( kRootProbeTable ) | bit( kRootHighresTable );
		packet.srvs = bit( kRootInstanceTransforms ) | bit( kRootPropTriangles );
		packet.uavs = bit( kRootHighresFailure );
		packet.Set( 0, publish ? m_LastSrvTable.gpu.ptr : 0 );
		packet.Set( 1, input.samplerTables.pixel.gpu.ptr );
		if ( input.vertexTextures )
		{
			packet.Set( 2, publish ? m_LastSrvTable.gpu.ptr + 16u * resourceStride : 0 );
			packet.Set( 3, input.samplerTables.vertex.gpu.ptr );
		}
		packet.used |= ( ( bit( ARRAYSIZE( constantAddresses ) ) - 1 ) << kRootVertexConstants );
		memcpy( packet.values + kRootVertexConstants, constantAddresses, sizeof( constantAddresses ) );
		if ( input.geometryStage )
		{
			packet.used |= uint64_t( 15 ) << kRootGeometryConstants;
			memcpy( packet.values + kRootGeometryConstants, constantAddresses, 4 * sizeof( constantAddresses[0] ) );
		}
		if ( input.tessellationStage )
		{
			packet.Set( kRootHullConstants, constantAddresses[0] );
			packet.Set( kRootDomainConstants, constantAddresses[0] );
		}
		if ( input.nativeStage[0] )
			packet.Set( kRootNativeVertex, nativeTables[0].ptr );
		if ( input.nativeStage[1] )
			packet.Set( kRootNativePixel, nativeTables[1].ptr );
		if ( input.pbrSpotsTable.count )
			packet.Set( kRootPbrSpots, input.pbrSpotsTable.gpu.ptr );
		if ( input.probeAbi )
		{
			packet.Set( kRootProbeTable, input.probeTable.gpu.ptr );
			packet.Set( kRootProbeConstants, input.probeConstants );
		}
		packet.Set( kRootScreenSpaceTable, input.screenSpaceTable.count ? input.screenSpaceTable.gpu.ptr : m_ScreenSpaceNullTable.gpu.ptr );
		packet.Set( kRootScreenSpaceView, input.screenSpaceView ? input.screenSpaceView : m_nZeroConstantAddress );
		packet.Set( kRootVolumetricConstants, input.volumetricConstants ? input.volumetricConstants : m_nZeroConstantAddress );
		packet.Set( kRootShadowSkyClipConstants, sceneCBVs->table.gpu.ptr );
		if ( input.instanceTransforms )
			packet.Set( kRootInstanceTransforms, input.instanceTransforms );
		if ( input.lightingAbi )
		{
			packet.Set( kRootLightingView, input.lightingViewTable.gpu.ptr );
			if ( input.lightingVisibilityTable.count )
				packet.Set( kRootLightingVisibility, input.lightingVisibilityTable.gpu.ptr );
			packet.Set( kRootLightingViewConstants, input.lightingViewConstants );
			packet.Set( kRootPropDraw, input.propDrawConstants );
			packet.Set( kRootPropTriangles, input.propTriangles );
		}
		if ( input.highresAbi )
		{
			packet.Set( kRootHighresTable, input.highresTable.gpu.ptr );
			packet.Set( kRootHighresConstants, input.highresConstants );
			packet.Set( kRootHighresFailure, input.highresFailure );
		}
		if ( !publish )
			m_LastBindings.packet = packet;
		m_LastBindings.fence = input.retireFence;
		m_LastBindings.heapGeneration = ResourceHeapGeneration();
		m_LastBindings.valid = true;
		return true;
	}
}

//-----------------------------------------------------------------------------
// Purpose: The whole last packet again with only the instance transforms moved: the replay worker sets just that
//          root SRV when its bound state is the packet's, and everything when a chunk boundary reset that state.
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::RebindInstanceTransforms( CCommandRecorderDX12 *pList, D3D12_GPU_VIRTUAL_ADDRESS transforms,
    uint64_t nRetireFence, bool publish )
{
	CCommandRecorderDX12::DrawBindings &last = m_LastBindings.packet;
	if ( !pList || !m_LastBindings.valid || m_LastBindings.fence != nRetireFence || m_LastBindings.heapGeneration != ResourceHeapGeneration() ||
	    !( last.used & last.srvs & ( uint64_t( 1 ) << kRootInstanceTransforms ) ) )
		return false;
	last.values[kRootInstanceTransforms] = transforms;
	if ( !publish )
		pList->CaptureBindings() = last;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Space-6 table of typed nulls (t0 2D, t1 2DMS, t2 2D, t3 2DMS) for draws
//          without screen-space inputs; one allocation per recording fence
//-----------------------------------------------------------------------------
bool CPipelineCacheDX12::PrepareScreenSpaceNullTable( uint64_t nRetireFence )
{
	if ( m_nScreenSpaceNullTableFence == nRetireFence && m_ScreenSpaceNullTable.generation == ResourceHeapGeneration() )
		return true;
	const DescriptorRangeDX12 table = AllocateTransientResources( DX12_SCREENSPACE_TABLE_COUNT, nRetireFence );
	if ( table.count != DX12_SCREENSPACE_TABLE_COUNT )
		return false;
	for ( UINT slot = 0; slot < DX12_SCREENSPACE_TABLE_COUNT; ++slot )
	{
		const D3D12_SHADER_RESOURCE_VIEW_DESC srv = ScreenSpaceNullSrvDesc( slot );
		D3D12_CPU_DESCRIPTOR_HANDLE cpu = table.cpu;
		cpu.ptr += slot * m_nResourceStride;
		m_pDevice->CreateShaderResourceView( nullptr, &srv, cpu );
	}
	m_ScreenSpaceNullTable = table;
	m_nScreenSpaceNullTableFence = nRetireFence;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Recycles fence-completed allocations and trims idle upload pages;
//          reclaims completed geometry retentions, descriptors and PSOs
//-----------------------------------------------------------------------------
void CPipelineCacheDX12::Reclaim( uint64_t nCompletedFence )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 PipelineReclaim", DX12_ZONES_ACTIVE );
	const bool bReclaim = m_bReclaimDirty || nCompletedFence > m_nLastReclaimedFence;
	const bool bTrimUploads = m_nLastUploadTrimFrame != m_nUploadFrame;
	if ( !bReclaim && !bTrimUploads )
		return;
	if ( bReclaim )
		m_Bindings.Reclaim( nCompletedFence );
	// Tail-first removal keeps the front-fill pages hot and never moves an active resource.
	for ( int i = m_UploadPages.Count() - 1; i >= 0; --i )
	{
		UploadPage &page = m_UploadPages[i];
		if ( page.used && page.fence <= nCompletedFence )
		{
			page.used = 0;
			page.idleSinceFrame = m_nUploadFrame;
		}
		const int nMinPages = m_bVramFit ? 2 : kUploadMinPages;
		if ( bTrimUploads && !page.drawPage && m_UploadPages.Count() > nMinPages && !page.used &&
		    page.fence <= nCompletedFence && page.idleSinceFrame != ~0ull && m_nUploadFrame >= page.idleSinceFrame &&
		    m_nUploadFrame - page.idleSinceFrame >= kUploadIdleFrames )
		{
			const uint64_t nBufferBytes = static_cast<uint64_t>( page.capacity ) + kConstantBufferMaxBytes;
			page.resource->Unmap( 0, nullptr );
			++m_Stats.uploadPagesTrimmed;
			m_Stats.uploadBufferBytesTrimmed += nBufferBytes;
			--m_Stats.uploadPoolPages;
			m_Stats.uploadPoolCapacityBytes -= page.capacity;
			m_Stats.uploadPoolBufferBytes -= nBufferBytes;
			m_UploadPages.Remove( i );
		}
	}
	if ( bTrimUploads )
		m_nLastUploadTrimFrame = m_nUploadFrame;
	// Removing pages shifts vector indices; always restart front-fill at a valid page.
	m_nUploadPageHint = 0;
	if ( !bReclaim )
		return;
	for ( UtlHashHandle_t index = m_GeometryInFlight.FirstHandle(); index != m_GeometryInFlight.InvalidHandle(); )
	{
		if ( m_GeometryInFlight[index].fence <= nCompletedFence )
			index = m_GeometryInFlight.RemoveAndAdvance( index );
		else
			index = m_GeometryInFlight.NextHandle( index );
	}
	bool removedPipeline = false;
	for ( int i = 0; i < m_Entries.Count(); )
		if ( ( m_Entries[i].destroyed || m_Entries.Count() > 512 ) && m_Entries[i].lastUseFence <= nCompletedFence )
		{
			m_Entries.Remove( i );
			removedPipeline = true;
		}
		else
			++i;
	if ( removedPipeline )
	{
		m_nLastPipelineIndex = -1;
		memset( m_PipelineHints, 0, sizeof( m_PipelineHints ) );
		++m_nPipelineEpoch;
	}
	m_nLastReclaimedFence = MAX( nCompletedFence, m_nLastReclaimedFence );
	m_bReclaimDirty = false;
}

//-----------------------------------------------------------------------------
// Purpose: Marks PSOs using a destroyed shader and drops constant reuse records
//          that name it
//-----------------------------------------------------------------------------
void CPipelineCacheDX12::NotifyShaderDestroyed( uint64_t nShaderIdentity )
{
	m_bReclaimDirty = true;
	for ( int i = 0; i < m_Entries.Count(); ++i )
	{
		Entry &entry = m_Entries[i];
		if ( entry.key.vs == nShaderIdentity || entry.key.ps == nShaderIdentity || entry.key.gs == nShaderIdentity ||
		    entry.key.hs == nShaderIdentity || entry.key.ds == nShaderIdentity )
			entry.destroyed = true;
	}
	// Fence-scoped constant entries may name this shader until the fence changes; drop them now.
	for ( int nBank = 0; nBank < ARRAYSIZE( m_RecentConstants ); ++nBank )
		for ( int i = 0; i < ARRAYSIZE( m_RecentConstants[nBank] ); ++i )
			if ( m_RecentConstants[nBank][i].shaderId == nShaderIdentity )
				m_RecentConstants[nBank][i].fence = 0;
	for ( int i = 0; i < ARRAYSIZE( m_LastConstantSlots ); ++i )
		if ( m_LastConstantSlots[i].shaderId == nShaderIdentity )
			m_LastConstantSlots[i].fence = 0;
}

//-----------------------------------------------------------------------------
// Purpose: Maps ShaderBlendFactor_t to the D3D12 color blend factor
//-----------------------------------------------------------------------------
static D3D12_BLEND BlendFactorDX12( uint32_t nFactor )
{
	switch ( nFactor )
	{
	case SHADER_BLEND_ZERO:
		return D3D12_BLEND_ZERO;
	case SHADER_BLEND_ONE:
		return D3D12_BLEND_ONE;
	case SHADER_BLEND_DST_COLOR:
		return D3D12_BLEND_DEST_COLOR;
	case kBlendSecondSourceColor:
		return D3D12_BLEND_SRC1_COLOR;
	case SHADER_BLEND_ONE_MINUS_DST_COLOR:
		return D3D12_BLEND_INV_DEST_COLOR;
	case SHADER_BLEND_SRC_ALPHA:
		return D3D12_BLEND_SRC_ALPHA;
	case SHADER_BLEND_ONE_MINUS_SRC_ALPHA:
		return D3D12_BLEND_INV_SRC_ALPHA;
	case SHADER_BLEND_DST_ALPHA:
		return D3D12_BLEND_DEST_ALPHA;
	case SHADER_BLEND_ONE_MINUS_DST_ALPHA:
		return D3D12_BLEND_INV_DEST_ALPHA;
	case SHADER_BLEND_SRC_ALPHA_SATURATE:
		return D3D12_BLEND_SRC_ALPHA_SAT;
	case SHADER_BLEND_SRC_COLOR:
		return D3D12_BLEND_SRC_COLOR;
	case SHADER_BLEND_ONE_MINUS_SRC_COLOR:
		return D3D12_BLEND_INV_SRC_COLOR;
	default:
		return D3D12_BLEND_ONE;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Alpha blend factors may not name color channels; map them to alpha
//-----------------------------------------------------------------------------
static D3D12_BLEND AlphaBlendFactorDX12( uint32_t nFactor )
{
	switch ( nFactor )
	{
	case SHADER_BLEND_DST_COLOR:
		return D3D12_BLEND_DEST_ALPHA;
	case SHADER_BLEND_ONE_MINUS_DST_COLOR:
		return D3D12_BLEND_INV_DEST_ALPHA;
	case SHADER_BLEND_SRC_COLOR:
		return D3D12_BLEND_SRC_ALPHA;
	case kBlendSecondSourceColor:
		return D3D12_BLEND_SRC1_ALPHA;
	case SHADER_BLEND_ONE_MINUS_SRC_COLOR:
		return D3D12_BLEND_INV_SRC_ALPHA;
	case SHADER_BLEND_SRC_ALPHA_SATURATE:
		return D3D12_BLEND_ONE;
	default:
		return BlendFactorDX12( nFactor );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Maps ShaderStencilOp_t (1-8) to D3D12; anything else keeps
//-----------------------------------------------------------------------------
static D3D12_STENCIL_OP StencilOpDX12( uint32_t nOp )
{
	static constexpr D3D12_STENCIL_OP s_StencilOps[] = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_REPLACE, D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT, D3D12_STENCIL_OP_INCR, D3D12_STENCIL_OP_DECR };
	return nOp >= 1 && nOp <= 8 ? s_StencilOps[nOp] : D3D12_STENCIL_OP_KEEP;
}

//-----------------------------------------------------------------------------
// Purpose: ShaderStencilFunc_t values 1-8 equal D3D12_COMPARISON_FUNC; else always
//-----------------------------------------------------------------------------
static D3D12_COMPARISON_FUNC StencilFunctionDX12( uint32_t nFunc )
{
	return nFunc >= 1 && nFunc <= 8 ? static_cast<D3D12_COMPARISON_FUNC>( nFunc ) : D3D12_COMPARISON_FUNC_ALWAYS;
}

//-----------------------------------------------------------------------------
// Purpose: Returns the cached PSO for key, creating it on a miss
//-----------------------------------------------------------------------------
RecordedPipelineDX12 *CPipelineCacheDX12::CapturePipeline( const PipelineKeyDX12 &key,
    const GraphicsStagesDX12 &stages, const D3D12_INPUT_LAYOUT_DESC &layout, uint64_t nRetireFence )
{
	if ( m_nLastPipelineIndex >= 0 )
	{
		Entry &entry = m_Entries[m_nLastPipelineIndex];
		if ( !entry.destroyed && entry.key == key )
		{
			entry.lastUseFence = nRetireFence;
			return entry.request.get();
		}
	}
	const unsigned hint = PipelineKeyHashDX12( key ) & ( ARRAYSIZE( m_PipelineHints ) - 1 );
	if ( m_PipelineHints[hint] )
	{
		const int index = static_cast<int>( m_PipelineHints[hint] - 1 );
		Entry &entry = m_Entries[index];
		if ( !entry.destroyed && entry.key == key )
		{
			m_nLastPipelineIndex = index;
			entry.lastUseFence = nRetireFence;
			return entry.request.get();
		}
	}
	{
		ZoneNamedN( pipelineSearch, "DX12 PSOHintFallback", DX12_DRAW_ZONES_ACTIVE );
		for ( int i = 0; i < m_Entries.Count(); ++i )
		{
			Entry &entry = m_Entries[i];
			if ( !entry.destroyed && entry.key == key )
			{
				m_nLastPipelineIndex = i;
				m_PipelineHints[hint] = static_cast<uint32_t>( i ) + 1;
				entry.lastUseFence = nRetireFence;
				return entry.request.get();
			}
		}
	}
	// Only a new key needs to pin its bytecode and semantic names. A shader
	// record may switch variants or be deleted before the lane reaches it.
	auto request = std::make_shared<PipelineRequest>();
	request->owner = this;
	request->key = key;
	request->source = std::make_unique<PipelineRequest::Source>();
	auto &source = *request->source;
	const D3D12_SHADER_BYTECODE code[] = { stages.vs, stages.ps, stages.gs, stages.hs, stages.ds };
	for ( unsigned i = 0; i < ARRAYSIZE( code ); ++i )
		if ( code[i].BytecodeLength )
		{
			auto *bytes = static_cast<const unsigned char *>( code[i].pShaderBytecode );
			source.stages[i].assign( bytes, bytes + code[i].BytecodeLength );
		}
	if ( layout.NumElements )
	{
		source.elements.assign( layout.pInputElementDescs, layout.pInputElementDescs + layout.NumElements );
		source.semantics.resize( layout.NumElements );
		for ( UINT i = 0; i < layout.NumElements; ++i )
		{
			source.semantics[i] = source.elements[i].SemanticName;
			source.elements[i].SemanticName = source.semantics[i].c_str();
		}
	}
	Entry &entry = *m_Entries.AddToTailGetPtr();
	entry.key = key;
	entry.request = std::move( request );
	entry.lastUseFence = nRetireFence;
	m_nLastPipelineIndex = m_Entries.Count() - 1;
	m_PipelineHints[hint] = static_cast<uint32_t>( m_Entries.Count() );
	return entry.request.get();
}

ID3D12PipelineState *CPipelineCacheDX12::PipelineRequest::Resolve()
{
	if ( ready.load( std::memory_order_acquire ) )
		return pso.Get();
	std::lock_guard<std::mutex> lock( resolveMutex );
	if ( !ready.load( std::memory_order_relaxed ) )
	{
		pso = owner->ResolvePipeline( key, source->Bytecode(),
		    { source->elements.data(), UINT( source->elements.size() ) } );
		source.reset();
		ready.store( true, std::memory_order_release );
	}
	return pso.Get();
}

ID3D12PipelineState *CPipelineCacheDX12::PipelineRequest::ResolveForDraw()
{
	if ( ready.load( std::memory_order_acquire ) )
		return pso.Get();
	// buildcubemaps reads every face back once: a fallback surface would be baked into the cubemap.
	static const ConVarRef buildingCubemaps( "building_cubemaps", true );
	if ( owner->m_bSyncPipelines || ( buildingCubemaps.IsValid() && buildingCubemaps.GetBool() ) )
		return Resolve();
	// The flat-color fallback requires RTV0. Use the real pipeline for depth-only draws so
	// they still populate the prepass or shadow depth, including any pixel-shader coverage.
	if ( !key.colorCount || key.colorFormats[0] == DXGI_FORMAT_UNKNOWN )
		return Resolve();
	if ( !queued.load( std::memory_order_relaxed ) )
	{
		// Already created in an earlier run or warmed for this level: take it now, no fallback frame.
		{
			std::unique_lock<std::mutex> lock( resolveMutex, std::try_to_lock );
			if ( lock.owns_lock() && !ready.load( std::memory_order_relaxed ) )
			{
				Microsoft::WRL::ComPtr<ID3D12PipelineState> cached = owner->ResolvePipeline( key, source->Bytecode(),
				    { source->elements.data(), UINT( source->elements.size() ) }, false );
				if ( cached )
				{
					pso = std::move( cached );
					source.reset();
					ready.store( true, std::memory_order_release );
				}
			}
		}
		if ( ready.load( std::memory_order_acquire ) )
			return pso.Get();
		if ( !queued.exchange( true, std::memory_order_acq_rel ) && !owner->EnqueueAsync( shared_from_this() ) )
			return Resolve(); // No worker thread could start.
	}
	return fallback.load( std::memory_order_acquire );
}

bool CPipelineCacheDX12::EnqueueAsync( std::shared_ptr<PipelineRequest> request )
{
	std::lock_guard<std::mutex> lock( m_AsyncMutex );
	if ( m_AsyncWorkers.empty() )
	{
		const unsigned hardware = std::thread::hardware_concurrency();
		const unsigned count = hardware >= 16 ? 4u : hardware >= 8 ? 2u :
		                                                             1u;
		try
		{
			for ( unsigned i = 0; i < count; ++i )
				m_AsyncWorkers.emplace_back( &CPipelineCacheDX12::AsyncWorker, this );
		}
		catch ( const std::system_error & )
		{
		}
		if ( m_AsyncWorkers.empty() )
			return false;
	}
	m_AsyncQueue.push_back( std::move( request ) );
	m_AsyncWake.notify_one();
	return true;
}

void CPipelineCacheDX12::AsyncWorker()
{
	for ( ;; )
	{
		std::shared_ptr<PipelineRequest> request;
		{
			std::unique_lock<std::mutex> lock( m_AsyncMutex );
			m_AsyncWake.wait( lock, [this]
			    {
				    return m_bAsyncStop || !m_AsyncQueue.empty();
			    } );
			if ( m_bAsyncStop )
				return;
			request = std::move( m_AsyncQueue.front() );
			m_AsyncQueue.pop_front();
		}
		// The fallback first (one per vertex stage and fixed-function state, shared by every material on it), from a
		// copy of the request's source: a blocking Resolve() elsewhere may release it meanwhile.
		std::vector<unsigned char> vs, gs;
		std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
		std::vector<std::string> semantics;
		bool haveSource = false;
		{
			std::lock_guard<std::mutex> lock( request->resolveMutex );
			if ( !request->key.hs && !request->ready.load( std::memory_order_relaxed ) && request->source )
			{
				vs = request->source->stages[0];
				gs = request->source->stages[2];
				elements = request->source->elements;
				semantics = request->source->semantics;
				haveSource = true;
			}
		}
		if ( haveSource )
		{
			for ( size_t i = 0; i < elements.size(); ++i )
				elements[i].SemanticName = semantics[i].c_str();
			request->fallback.store( FallbackPipeline( request->key, { vs.empty() ? nullptr : vs.data(), vs.size() },
			                             { gs.empty() ? nullptr : gs.data(), gs.size() }, { elements.data(), UINT( elements.size() ) } ),
			    std::memory_order_release );
		}
		// Testing aid: -dx12psoasyncdelay <ms> holds every asynchronous creation, as a cold driver cache would.
		static const int delay = CommandLine() ? CommandLine()->ParmValue( "-dx12psoasyncdelay", 0 ) : 0;
		if ( delay > 0 )
			Sleep( DWORD( delay ) );
		request->Resolve();
	}
}

void CPipelineCacheDX12::StopAsync()
{
	{
		std::lock_guard<std::mutex> lock( m_AsyncMutex );
		m_bAsyncStop = true;
	}
	m_AsyncWake.notify_all();
	for ( std::thread &worker : m_AsyncWorkers )
		worker.join();
	std::lock_guard<std::mutex> lock( m_AsyncMutex );
	m_AsyncWorkers.clear();
	m_AsyncQueue.clear();
	m_bAsyncStop = false;
}

// Only opaque geometry with RTV0 and a writable depth buffer. A flat surface in a blended or alpha-to-coverage
// pass (particles, glass, foliage cards) or a full-screen pass (post effects, screen overlays) is worse than the
// draw arriving late. Writes only render target 0; the G-buffer targets keep what they had.
ID3D12PipelineState *CPipelineCacheDX12::FallbackPipeline( const PipelineKeyDX12 &key, const D3D12_SHADER_BYTECODE &vs,
    const D3D12_SHADER_BYTECODE &gs, const D3D12_INPUT_LAYOUT_DESC &layout )
{
	if ( key.blend || key.alphaToCoverage || !key.depthTest || !key.depthWrite || key.depth == DXGI_FORMAT_UNKNOWN ||
	    !vs.BytecodeLength )
		return nullptr;
	PipelineKeyDX12 shape = key;
	shape.ps = shape.psVariant = 0;
	std::lock_guard<std::mutex> lock( m_FallbackMutex );
	if ( m_FallbackPixelShader.empty() )
		return nullptr;
	for ( const FallbackEntry &entry : m_Fallbacks )
		if ( entry.key == shape )
			return entry.pso.Get();
	// Replacing only the PS must preserve the bytecode model of the remaining graphics stages.
	const auto model = ClassifyShaderBytecodeDX12( m_FallbackPixelShader.data(), m_FallbackPixelShader.size() );
	if ( ClassifyShaderBytecodeDX12( vs.pShaderBytecode, vs.BytecodeLength ) != model ||
	    ( gs.BytecodeLength && ClassifyShaderBytecodeDX12( gs.pShaderBytecode, gs.BytecodeLength ) != model ) )
		return nullptr;
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	DescribePipeline( key, { vs, { m_FallbackPixelShader.data(), m_FallbackPixelShader.size() }, gs }, layout, desc );
	for ( UINT i = 1; i < ARRAYSIZE( desc.BlendState.RenderTarget ); ++i )
		desc.BlendState.RenderTarget[i].RenderTargetWriteMask = 0;
	desc.BlendState.AlphaToCoverageEnable = FALSE;
	FallbackEntry entry;
	entry.key = shape;
	if ( FAILED( m_pDevice->CreateGraphicsPipelineState( &desc, IID_PPV_ARGS( &entry.pso ) ) ) )
		entry.pso.Reset(); // Remembered: the shape is not retried; its draws wait for their own pipeline.
	m_Fallbacks.push_back( entry );
	return entry.pso.Get();
}

void CPipelineCacheDX12::DescribePipeline( const PipelineKeyDX12 &key, const GraphicsStagesDX12 &stages,
    const D3D12_INPUT_LAYOUT_DESC &layout, D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc ) const
{
	desc.pRootSignature = GraphicsRoot( key );
	desc.VS = stages.vs;
	desc.PS = stages.ps;
	desc.GS = stages.gs;
	desc.HS = stages.hs;
	desc.DS = stages.ds;
	desc.InputLayout = layout;
	desc.PrimitiveTopologyType = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>( key.topology );
	desc.NumRenderTargets = key.colorCount;
	for ( UINT i = 0; i < key.colorCount && i < ARRAYSIZE( key.colorFormats ); ++i )
		desc.RTVFormats[i] = key.colorFormats[i];
	desc.DSVFormat = key.depth;
	desc.SampleDesc.Count = key.samples;
	desc.SampleDesc.Quality = key.sampleQuality;
	desc.SampleMask = UINT_MAX;
	desc.RasterizerState.FillMode = key.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = key.culling ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
	desc.RasterizerState.FrontCounterClockwise = key.frontCounterClockwise;
	desc.RasterizerState.DepthBias = key.depthBiasValue;
	desc.RasterizerState.SlopeScaledDepthBias = key.slopeScaledDepthBias;
	desc.RasterizerState.DepthClipEnable = TRUE;
	desc.BlendState.AlphaToCoverageEnable = key.alphaToCoverage && key.samples > 1;
	static constexpr D3D12_BLEND_OP blendOps[] = { D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX };
	const bool nonEnvmapSsrPayload = key.gbuffer && key.colorCount >= 6 && key.nonEnvmapSsrPayload;
	const bool relightPayload = key.gbuffer && key.colorCount >= 6 && key.relightPayload;
	for ( UINT i = 0; i < key.colorCount && i < ARRAYSIZE( key.colorFormats ); ++i )
	{
		D3D12_RENDER_TARGET_BLEND_DESC &target = desc.BlendState.RenderTarget[i];
		const bool gbufferTarget = key.gbuffer && i > 0;
		target.RenderTargetWriteMask = gbufferTarget ? D3D12_COLOR_WRITE_ENABLE_ALL : ( key.colorWrites ? D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE : 0 ) | ( key.alphaWrites ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0 );
		// The relight pass owns S and D only: the baked pass already wrote normal, F0, E and K on exactly these pixels.
		if ( relightPayload && gbufferTarget )
			target.RenderTargetWriteMask = i == 5 || i == 6 ? D3D12_COLOR_WRITE_ENABLE_ALL : i == 3 ? D3D12_COLOR_WRITE_ENABLE_ALPHA :
			                                                                                          0;
		// Keep RTV4 (K/valid) fully writable: K = 0 (and K.a = 0 where it exists) rejects any stale E/S/D retained in
		// RTV3/5/6.
		if ( nonEnvmapSsrPayload && ( i == 3 || i == 5 || i == 6 ) )
			target.RenderTargetWriteMask = 0;
		const bool nullRtv = key.colorFormats[i] == DXGI_FORMAT_UNKNOWN;
		if ( nullRtv )
			target.RenderTargetWriteMask = 0;
		target.BlendEnable = key.blend != 0 && !gbufferTarget && !nullRtv;
		target.SrcBlend = BlendFactorDX12( key.blendSource );
		target.DestBlend = BlendFactorDX12( key.blendDestination );
		target.BlendOp = key.blendOperation < 5 ? blendOps[key.blendOperation] : D3D12_BLEND_OP_ADD;
		target.SrcBlendAlpha = AlphaBlendFactorDX12( key.separateAlpha ? key.blendAlphaSource : key.blendSource );
		target.DestBlendAlpha = AlphaBlendFactorDX12( key.separateAlpha ? key.blendAlphaDestination : key.blendDestination );
		target.BlendOpAlpha = ( key.separateAlpha ? key.blendAlphaOperation : key.blendOperation ) < 5 ? blendOps[key.separateAlpha ? key.blendAlphaOperation : key.blendOperation] : D3D12_BLEND_OP_ADD;
	}
	desc.BlendState.IndependentBlendEnable = key.colorCount > 1;
	desc.DepthStencilState.DepthEnable = key.depthTest && key.depth != DXGI_FORMAT_UNKNOWN;
	desc.DepthStencilState.DepthWriteMask = key.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
	static constexpr D3D12_COMPARISON_FUNC depthFuncs[] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL, D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL, D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
	desc.DepthStencilState.DepthFunc = key.depthFunction < 8 ? depthFuncs[key.depthFunction] : D3D12_COMPARISON_FUNC_LESS_EQUAL;
	desc.DepthStencilState.StencilEnable = key.stencil && key.depth != DXGI_FORMAT_UNKNOWN;
	desc.DepthStencilState.StencilReadMask = key.stencilReadMask;
	desc.DepthStencilState.StencilWriteMask = key.stencilWriteMask;
	desc.DepthStencilState.FrontFace.StencilFailOp = StencilOpDX12( key.stencilFail );
	desc.DepthStencilState.FrontFace.StencilDepthFailOp = StencilOpDX12( key.stencilDepthFail );
	desc.DepthStencilState.FrontFace.StencilPassOp = StencilOpDX12( key.stencilPass );
	desc.DepthStencilState.FrontFace.StencilFunc = StencilFunctionDX12( key.stencilFunction );
	desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
}

Microsoft::WRL::ComPtr<ID3D12PipelineState> CPipelineCacheDX12::ResolvePipeline( const PipelineKeyDX12 &key,
    const GraphicsStagesDX12 &stages, const D3D12_INPUT_LAYOUT_DESC &layout, bool create )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 PSOCreateMiss", DX12_ZONES_ACTIVE );
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	DescribePipeline( key, stages, layout, desc );
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
	const UINT root = key.highresAbi ? 2 : key.lightingAbi ? 1 :
	                                                         0;
	uint64_t diskKey;
	{
		// The lock covers the recipe and library bookkeeping, not the driver compile, so workers create in parallel.
		std::unique_lock<std::mutex> lock( m_RecipeMutex, std::defer_lock );
		if ( create )
			lock.lock();
		else if ( !lock.try_lock() )
			return nullptr;
		diskKey = m_Library.Key( desc, root );
		pso = m_Recipes.Find( diskKey );
		const bool resident = pso != nullptr;
		if ( !pso )
			m_Library.Load( diskKey, desc, pso.GetAddressOf() );
		if ( pso )
		{
			if ( !resident )
				m_Recipes.Record( diskKey, root, desc, pso.Get() );
			return pso;
		}
	}
	if ( !create )
		return nullptr;
	static const bool trace = CommandLine()->CheckParm( "-dx12psotrace" ) != nullptr;
	LARGE_INTEGER begin{}, end, frequency;
	if ( trace )
		QueryPerformanceCounter( &begin );
	const HRESULT hr = m_pDevice->CreateGraphicsPipelineState( &desc, IID_PPV_ARGS( &pso ) );
	if ( trace )
	{
		QueryPerformanceCounter( &end );
		QueryPerformanceFrequency( &frequency );
		Msg( "DX12 PSO create %016llx qpc_ms %.4f duration_ms %.4f hr %08x\n", diskKey,
		    begin.QuadPart * 1000.0 / frequency.QuadPart, ( end.QuadPart - begin.QuadPart ) * 1000.0 / frequency.QuadPart, unsigned( hr ) );
	}
	m_ReplayCreates.fetch_add( 1, std::memory_order_relaxed );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: graphics pipeline creation failed 0x%08x\n", static_cast<unsigned>( hr ) );
		return nullptr;
	}
	std::lock_guard<std::mutex> lock( m_RecipeMutex );
	m_Library.Store( diskKey, pso.Get() );
	m_Recipes.Record( diskKey, root, desc, pso.Get() );
	return pso;
}
} // namespace shaderapidx12
