//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Generic native DX12 compute dispatch for shader materials.
//
//=============================================================================//
#include "shaderapi_dx12.h"
#include "shader_reflect_dx12.h"
#include "shaderdevice_dx12.h"
#include "command_recorder_dx12.h"
#include "materialsystem/stdshaders_dx12/generated/inc/pbr_gbuffer_debug_cs51.inc"
#include "tier0/dbg.h"
#include "tier0/icommandline.h"
#include <d3dcompiler.h>
#include <cstring>
#include <type_traits>

namespace shaderapidx12
{
namespace
{
constexpr D3D12_RESOURCE_STATES kSceneDepthRead = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr UINT kComputeDescriptorCount = SHADERAPIDX12_COMPUTE_MAX_SRVS + SHADERAPIDX12_COMPUTE_MAX_UAVS;
constexpr UINT kMaxComputeBarriers = 32;
constexpr UINT kNativeBarrierBatch = 32;
constexpr UINT kComputeRetainCount = kComputeDescriptorCount + 1; // bound resources and the PSO
constexpr UINT kComputeAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
static_assert( ComputeBindings::kMaxSRVs == SHADERAPIDX12_COMPUTE_MAX_SRVS &&
	ComputeBindings::kMaxUAVs == SHADERAPIDX12_COMPUTE_MAX_UAVS );

int ComputeEffectIndex( const char *name )
{
	if ( !V_strnicmp( name, "gtao_", 5 ) )
		return 0;
	if ( !V_strnicmp( name, "postfx_", 7 ) )
		return 1;
	if ( !V_strnicmp( name, "motion_blur_tile", 16 ) )
		return 2;
	if ( !V_stricmp( name, "bend_screen_space_shadow_cs51" ) )
		return 3;
	if ( !V_stricmp( name, "flashlight_bounce_cs51" ) )
		return 4;
	return -1;
}

// A UAV needs a fully typed, non-sRGB format; 8-bit render targets are created typeless to expose both encodings.
DXGI_FORMAT UavFormat( DXGI_FORMAT resourceFormat )
{
	return resourceFormat == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : resourceFormat;
}

struct ComputeReplayPayloadDX12
{
	ID3D12RootSignature *root = nullptr;
	ID3D12PipelineState *pso = nullptr;
	ID3D12DescriptorHeap *heap = nullptr;
	D3D12_GPU_DESCRIPTOR_HANDLE srvTable{};
	D3D12_GPU_DESCRIPTOR_HANDLE uavTable{};
	D3D12_GPU_VIRTUAL_ADDRESS constants = 0;
	UINT groupsX = 0, groupsY = 0, groupsZ = 0;
	D3D12_RESOURCE_BARRIER barriers[kMaxComputeBarriers]{};
	UINT barrierCount = 0;
	ID3D12Resource *sceneDepth = nullptr;
	D3D12_RESOURCE_STATES sceneDepthBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
	bool restoreSceneDepth = false;
	// PBR G-buffer targets moved to gbufferRead for this dispatch and restored to gbufferBefore afterwards.
	static constexpr UINT kGBufferTargets = 7; // asserted against the backend where slots are bound
	ID3D12Resource *gbuffer[kGBufferTargets] = {};
	D3D12_RESOURCE_STATES gbufferBefore[kGBufferTargets] = {}, gbufferRead = D3D12_RESOURCE_STATE_COMMON;
};
static_assert( std::is_trivially_copyable<ComputeReplayPayloadDX12>::value, "external command payloads are copied bytewise" );

struct NativeComputePayloadDX12
{
	ID3D12RootSignature *root;
	ID3D12PipelineState *pso;
	ID3D12DescriptorHeap *heap;
	D3D12_GPU_DESCRIPTOR_HANDLE srvTable, uavTable;
	D3D12_GPU_VIRTUAL_ADDRESS constants;
	GroupCount groups;
};

void NativeComputeReplay( ID3D12GraphicsCommandList *list, ID3D12Device *, const void *bytes ) noexcept
{
	NativeComputePayloadDX12 pass;
	memcpy( &pass, bytes, sizeof( pass ) );
	list->SetDescriptorHeaps( 1, &pass.heap );
	list->SetComputeRootSignature( pass.root );
	list->SetPipelineState( pass.pso );
	if ( pass.constants )
		list->SetComputeRootConstantBufferView( 0, pass.constants );
	list->SetComputeRootDescriptorTable( 1, pass.srvTable );
	list->SetComputeRootDescriptorTable( 2, pass.uavTable );
	list->Dispatch( pass.groups.x, pass.groups.y, pass.groups.z );
}

size_t NativeComputePacketBytes( uint32 barriers )
{
	return CCommandRecorderDX12::ExternalPacketBytes( sizeof( NativeComputePayloadDX12 ) ) +
		( barriers / kNativeBarrierBatch ) * CCommandRecorderDX12::BarrierPacketBytes( kNativeBarrierBatch ) +
		CCommandRecorderDX12::BarrierPacketBytes( barriers % kNativeBarrierBatch );
}

void ComputeReplayThunk( ID3D12GraphicsCommandList *pList, ID3D12Device *, const void *pData ) noexcept
{
	ComputeReplayPayloadDX12 payload;
	memcpy( &payload, pData, sizeof( payload ) );
	if ( payload.barrierCount )
		pList->ResourceBarrier( payload.barrierCount, payload.barriers );
	ID3D12DescriptorHeap *heaps[] = { payload.heap };
	pList->SetDescriptorHeaps( 1, heaps );
	pList->SetComputeRootSignature( payload.root );
	pList->SetPipelineState( payload.pso );
	pList->SetComputeRootConstantBufferView( 0, payload.constants );
	pList->SetComputeRootDescriptorTable( 1, payload.srvTable );
	pList->SetComputeRootDescriptorTable( 2, payload.uavTable );
	pList->Dispatch( payload.groupsX, payload.groupsY, payload.groupsZ );
	if ( payload.restoreSceneDepth && payload.sceneDepth )
	{
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = payload.sceneDepth;
		barrier.Transition.StateBefore = kSceneDepthRead;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		pList->ResourceBarrier( 1, &barrier );
	}
	D3D12_RESOURCE_BARRIER restore[ComputeReplayPayloadDX12::kGBufferTargets]{};
	UINT restoreCount = 0;
	for ( UINT i = 0; i < ComputeReplayPayloadDX12::kGBufferTargets; ++i )
		if ( payload.gbuffer[i] && payload.gbufferBefore[i] != payload.gbufferRead )
		{
			D3D12_RESOURCE_BARRIER &barrier = restore[restoreCount++];
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = payload.gbuffer[i];
			barrier.Transition.StateBefore = payload.gbufferRead;
			barrier.Transition.StateAfter = payload.gbufferBefore[i];
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		}
	if ( restoreCount )
		pList->ResourceBarrier( restoreCount, restore );
}

void WarnComputeOnce( const char *pszName, const char *pszReason )
{
	static CUtlVector<CUtlString> warned;
	for ( int i = 0; i < warned.Count(); ++i )
	{
		if ( !V_stricmp( warned[i].Get(), pszName ? pszName : "" ) )
			return;
	}
	warned.AddToTail( pszName ? pszName : "" );
	Warning( "ShaderAPIDX12 compute %s: %s\n", pszName ? pszName : "<null>", pszReason ? pszReason : "invalid dispatch" );
}

D3D12_CPU_DESCRIPTOR_HANDLE Offset( D3D12_CPU_DESCRIPTOR_HANDLE handle, UINT index, UINT stride )
{
	handle.ptr += static_cast<SIZE_T>( index ) * stride;
	return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE Offset( D3D12_GPU_DESCRIPTOR_HANDLE handle, UINT index, UINT stride )
{
	handle.ptr += static_cast<UINT64>( index ) * stride;
	return handle;
}

bool AddTransition( ComputeReplayPayloadDX12 &payload, ID3D12Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after, UINT subresource )
{
	if ( !resource || before == after )
		return true;
	if ( payload.barrierCount >= kMaxComputeBarriers )
		return false;
	D3D12_RESOURCE_BARRIER &barrier = payload.barriers[payload.barrierCount++];
	barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = after;
	barrier.Transition.Subresource = subresource;
	return true;
}

uint32_t ReflectedConstantBytes( const D3D12_SHADER_BYTECODE &bytecode )
{
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	if ( !bytecode.pShaderBytecode || FAILED( ReflectShaderDX12( bytecode.pShaderBytecode, bytecode.BytecodeLength, &reflection ) ) )
		return UINT_MAX;
	D3D12_SHADER_DESC shader{};
	if ( FAILED( reflection->GetDesc( &shader ) ) )
		return UINT_MAX;
	uint32_t nBytes = 0;
	for ( UINT i = 0; i < shader.BoundResources; ++i )
	{
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if ( FAILED( reflection->GetResourceBindingDesc( i, &binding ) ) )
			return UINT_MAX;
		if ( binding.Type != D3D_SIT_CBUFFER || binding.BindPoint != 0 || binding.Space != 1 )
			continue;
		if ( nBytes )
			return UINT_MAX;
		ID3D12ShaderReflectionConstantBuffer *buffer = reflection->GetConstantBufferByName( binding.Name );
		D3D12_SHADER_BUFFER_DESC desc{};
		if ( !buffer || FAILED( buffer->GetDesc( &desc ) ) )
			return UINT_MAX;
		nBytes = desc.Size;
	}
	return nBytes;
}

DXGI_FORMAT NullComputeFormat( D3D_RESOURCE_RETURN_TYPE type )
{
	switch ( type )
	{
	case D3D_RETURN_TYPE_UINT: return DXGI_FORMAT_R32_UINT;
	case D3D_RETURN_TYPE_SINT: return DXGI_FORMAT_R32_SINT;
	case D3D_RETURN_TYPE_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case D3D_RETURN_TYPE_SNORM: return DXGI_FORMAT_R8G8B8A8_SNORM;
	default: return DXGI_FORMAT_R32_FLOAT;
	}
}

D3D12_SHADER_RESOURCE_VIEW_DESC NullComputeSRV( const D3D12_SHADER_INPUT_BIND_DESC &slot )
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = NullComputeFormat( slot.ReturnType );
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	switch ( slot.Dimension )
	{
	case D3D_SRV_DIMENSION_BUFFER:
		view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		view.Buffer.NumElements = 1;
		if ( slot.Type == D3D_SIT_BYTEADDRESS )
		{
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		}
		else
		{
			view.Format = DXGI_FORMAT_UNKNOWN;
			view.Buffer.StructureByteStride = 4;
		}
		break;
	case D3D_SRV_DIMENSION_TEXTURECUBE:
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		view.TextureCube.MipLevels = 1;
		break;
	case D3D_SRV_DIMENSION_TEXTURE3D:
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
		view.Texture3D.MipLevels = 1;
		break;
	case D3D_SRV_DIMENSION_TEXTURE2DMS:
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
		break;
	default:
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels = 1;
		break;
	}
	return view;
}

D3D12_UNORDERED_ACCESS_VIEW_DESC NullComputeUAV( const D3D12_SHADER_INPUT_BIND_DESC &slot )
{
	D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
	if ( slot.Dimension == D3D_SRV_DIMENSION_BUFFER )
	{
		view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		view.Buffer.NumElements = 1;
		if ( slot.Type == D3D_SIT_UAV_RWBYTEADDRESS )
		{
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		}
		else
			view.Buffer.StructureByteStride = 4;
	}
	else
	{
		view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		view.Format = NullComputeFormat( slot.ReturnType );
	}
	return view;
}

bool ReflectNativeCompute( D3D12_SHADER_BYTECODE bytecode, uint32 &constantBytes,
	D3D12_SHADER_INPUT_BIND_DESC *srvs, D3D12_SHADER_INPUT_BIND_DESC *uavs )
{
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC shader{};
	if ( FAILED( ReflectShaderDX12( bytecode.pShaderBytecode, bytecode.BytecodeLength, &reflection ) ) ||
		FAILED( reflection->GetDesc( &shader ) ) )
		return false;
	for ( UINT i = 0; i < shader.BoundResources; ++i )
	{
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if ( FAILED( reflection->GetResourceBindingDesc( i, &binding ) ) )
			return false;
		if ( binding.Type == D3D_SIT_CBUFFER )
		{
			if ( binding.BindPoint || binding.Space != 1 || binding.BindCount != 1 || constantBytes )
				return false;
			auto *buffer = reflection->GetConstantBufferByName( binding.Name );
			D3D12_SHADER_BUFFER_DESC desc{};
			if ( !buffer || FAILED( buffer->GetDesc( &desc ) ) || desc.Size > ConstantBytes::kMaxBytes )
				return false;
			constantBytes = desc.Size;
			continue;
		}
		if ( binding.Space )
			return false;
		if ( binding.Type == D3D_SIT_SAMPLER )
		{
			if ( binding.BindPoint >= 2 || binding.BindCount > 2 - binding.BindPoint )
				return false;
			continue;
		}
		const bool readBuffer = binding.Type == D3D_SIT_STRUCTURED || binding.Type == D3D_SIT_BYTEADDRESS;
		const bool readTexture = binding.Type == D3D_SIT_TEXTURE &&
			( binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D || binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2DMS ||
				binding.Dimension == D3D_SRV_DIMENSION_TEXTURE3D || binding.Dimension == D3D_SRV_DIMENSION_TEXTURECUBE );
		const bool writeBuffer = binding.Type == D3D_SIT_UAV_RWSTRUCTURED || binding.Type == D3D_SIT_UAV_RWBYTEADDRESS;
		const bool writeTexture = binding.Type == D3D_SIT_UAV_RWTYPED && binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D;
		if ( !( readBuffer || readTexture || writeBuffer || writeTexture ) )
			return false;
		const bool writable = writeBuffer || writeTexture;
		const uint32 count = writable ? ComputeBindings::kMaxUAVs : ComputeBindings::kMaxSRVs;
		if ( binding.BindPoint >= count || binding.BindCount > count - binding.BindPoint )
			return false;
		auto *slots = writable ? uavs : srvs;
		binding.Name = nullptr;
		if ( readBuffer || writeBuffer )
			binding.Dimension = D3D_SRV_DIMENSION_BUFFER;
		for ( UINT slot = binding.BindPoint; slot < binding.BindPoint + binding.BindCount; ++slot )
			slots[slot] = binding;
	}
	return true;
}

bool ContainsSubresource( const ResolvedComputeViewDX12 &view, UINT subresource )
{
	if ( view.wholeResource || subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES )
		return true;
	if ( subresource < view.firstSubresource )
		return false;
	const UINT offset = subresource - view.firstSubresource;
	return offset / view.arrayStride < view.arrayCount && offset % view.arrayStride < view.mipCount;
}

template <typename Fn>
void ForComputeSubresources( const ResolvedComputeViewDX12 &view, Fn fn )
{
	if ( view.wholeResource )
		fn( D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, 0 );
	else
		for ( UINT slice = 0; slice < view.arrayCount; ++slice )
			for ( UINT mip = 0; mip < view.mipCount; ++mip )
			{
				const UINT subresource = view.firstSubresource + slice * view.arrayStride + mip;
				fn( subresource, subresource );
			}
}
} // namespace

//-----------------------------------------------------------------------------
// Purpose: Loads one compute combo from shaders/csh; records live until device shutdown
//-----------------------------------------------------------------------------
ShaderRecordDX12 *CShaderAPIDX12::ResolveComputeShader( const char *pszName, int nStaticIndex, int nDynamicIndex )
{
	if ( !g_pShaderDeviceMgrDX12 || !g_pShaderDeviceMgrDX12->HostFileSystem() || !pszName || !*pszName || nStaticIndex < 0 || nDynamicIndex < 0 )
		return nullptr;
	CUtlString fileKey( "c:" );
	fileKey.Append( pszName );
	UtlHashHandle_t fileHandle = m_NamedShaderFiles.Find( fileKey.String() );
	if ( fileHandle == m_NamedShaderFiles.InvalidHandle() )
	{
		ShaderVcsFile *file = new ShaderVcsFile;
		CUtlString error;
		if ( !file->Open( *g_pShaderDeviceMgrDX12->HostFileSystem(), pszName, VcsStage::Compute, error ) )
		{
			delete file;
			m_NamedShaderFiles.Insert( fileKey.String(), nullptr );
			WarnComputeOnce( pszName, error.Get() );
			return nullptr;
		}
		fileHandle = m_NamedShaderFiles.Insert( fileKey.String(), file );
	}
	ShaderVcsFile *file = m_NamedShaderFiles[fileHandle];
	if ( !file )
		return nullptr;
	if ( static_cast<uint32_t>( nDynamicIndex ) >= file->DynamicComboCount() )
		return nullptr;
	CUtlString error;
	if ( !file->LoadStaticCombo( static_cast<uint32_t>( nStaticIndex ), error ) )
		return nullptr;
	const VcsPayload *payload = file->DynamicPayload( static_cast<uint32_t>( nStaticIndex ), static_cast<uint32_t>( nDynamicIndex ) );
	if ( !payload || payload->tokens.Count() < 4 || memcmp( payload->tokens.Base(), "DXBC", 4 ) != 0 )
		return nullptr;
	ShaderRecordDX12 *record = new ShaderRecordDX12;
	record->bytecode.CopyArray( payload->tokens.Base(), payload->tokens.Count() );
	m_ComputeShaderRecords.AddToTail( record );
	return record;
}

//-----------------------------------------------------------------------------
// Purpose: The one compute root signature: CBV b0 space1, SRV t0..t15, UAV u0..u7, s0 point and s1 linear clamp
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::EnsureComputeRootSignature()
{
	if ( m_pComputeRoot )
		return true;
	if ( !m_pDevice || !m_pDevice->NativeDevice() )
		return false;
	D3D12_DESCRIPTOR_RANGE ranges[2]{};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = SHADERAPIDX12_COMPUTE_MAX_SRVS;
	ranges[0].BaseShaderRegister = 0;
	ranges[0].RegisterSpace = 0;
	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	ranges[1].NumDescriptors = SHADERAPIDX12_COMPUTE_MAX_UAVS;
	ranges[1].BaseShaderRegister = 0;
	ranges[1].RegisterSpace = 0;
	D3D12_ROOT_PARAMETER parameters[3]{};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[0].Descriptor.ShaderRegister = 0;
	parameters[0].Descriptor.RegisterSpace = 1;
	parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[1].DescriptorTable.NumDescriptorRanges = 1;
	parameters[1].DescriptorTable.pDescriptorRanges = &ranges[0];
	parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[2].DescriptorTable.NumDescriptorRanges = 1;
	parameters[2].DescriptorTable.pDescriptorRanges = &ranges[1];
	parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_STATIC_SAMPLER_DESC samplers[2]{};
	for ( int i = 0; i < 2; ++i )
	{
		samplers[i].ShaderRegister = static_cast<UINT>( i );
		samplers[i].Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
		samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	}
	D3D12_ROOT_SIGNATURE_DESC desc{};
	desc.NumParameters = ARRAYSIZE( parameters );
	desc.pParameters = parameters;
	desc.NumStaticSamplers = ARRAYSIZE( samplers );
	desc.pStaticSamplers = samplers;
	Microsoft::WRL::ComPtr<ID3DBlob> serialized, errors;
	if ( FAILED( D3D12SerializeRootSignature( &desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors ) ) )
		return false;
	return SUCCEEDED( m_pDevice->NativeDevice()->CreateRootSignature( 0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS( &m_pComputeRoot ) ) );
}

IComputeShader *CShaderAPIDX12::LoadComputeShader( const char *name, int staticIndex, int dynamicIndex )
{
	if ( !name || !*name || !EnsureComputeRootSignature() )
		return nullptr;
	for ( auto *shader : m_NativeComputeShaders )
		if ( shader->staticIndex == staticIndex && shader->dynamicIndex == dynamicIndex &&
			!V_stricmp( shader->name.Get(), name ) )
		{
			shader->AddRef();
			return shader;
		}
	const ShaderRecordDX12 *record = ResolveComputeShader( name, staticIndex, dynamicIndex );
	if ( !record )
	{
		WarnComputeOnce( name, "shader combo unavailable" );
		return nullptr;
	}
	auto *shader = new NativeComputeShaderDX12;
	const auto bytecode = record->Bytecode();
	auto *device = m_pDevice->NativeDevice();
	D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = m_pComputeRoot.Get();
	pso.CS = bytecode;
	D3D12_DESCRIPTOR_HEAP_DESC heap{};
	heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heap.NumDescriptors = kComputeDescriptorCount;
	if ( !ReflectNativeCompute( bytecode, shader->constantBytes, shader->srv, shader->uav ) ||
		FAILED( device->CreateComputePipelineState( &pso, IID_PPV_ARGS( &shader->pso ) ) ) ||
		FAILED( device->CreateDescriptorHeap( &heap, IID_PPV_ARGS( &shader->nullViews ) ) ) )
	{
		shader->Release();
		WarnComputeOnce( name, "unsupported compute combo or pipeline creation failed" );
		return nullptr;
	}
	const UINT stride = device->GetDescriptorHandleIncrementSize( heap.Type );
	const auto start = shader->nullViews->GetCPUDescriptorHandleForHeapStart();
	for ( UINT i = 0; i < ComputeBindings::kMaxSRVs; ++i )
	{
		const auto nullView = NullComputeSRV( shader->srv[i] );
		device->CreateShaderResourceView( nullptr, &nullView, Offset( start, i, stride ) );
	}
	for ( UINT i = 0; i < ComputeBindings::kMaxUAVs; ++i )
	{
		const auto nullView = NullComputeUAV( shader->uav[i] );
		device->CreateUnorderedAccessView( nullptr, nullptr, &nullView,
			Offset( start, ComputeBindings::kMaxSRVs + i, stride ) );
	}
	shader->name = name;
	shader->staticIndex = staticIndex;
	shader->dynamicIndex = dynamicIndex;
	shader->effectIndex = ComputeEffectIndex( name );
	shader->root = m_pComputeRoot;
	m_NativeComputeShaders.AddToTail( shader );
	shader->AddRef();
	return shader;
}

void CShaderAPIDX12::InitializeNativeCompute()
{
	for ( int msaa = 0; msaa < ARRAYSIZE( m_GBufferDebugCompute ); ++msaa )
	{
		pbr_gbuffer_debug_cs51_Static_Index indices;
		indices.SetMSAA( msaa );
		const int dynamicIndex = pbr_gbuffer_debug_cs51_Dynamic_Index().GetIndex();
		m_GBufferDebugCompute[msaa] = static_cast<NativeComputeShaderDX12 *>(
			LoadComputeShader( "pbr_gbuffer_debug_cs51", indices.GetIndex(), dynamicIndex ) );
	}
}

void CShaderAPIDX12::ReleaseNativeCompute()
{
	for ( auto *&shader : m_GBufferDebugCompute )
		SafeRelease( shader );
	for ( auto *shader : m_NativeComputeShaders )
		shader->Release();
	m_NativeComputeShaders.RemoveAll();
	m_ComputeRecording = {};
}

bool CShaderAPIDX12::PrepareComputeDispatches( uint32 dispatchCount, uint32 uploadBytes )
{
	if ( !m_pDevice || !m_pDevice->IsRecordingOwner() || !m_pDevice->CommandList() || !dispatchCount ||
		dispatchCount > INT_MAX / kComputeRetainCount || uploadBytes % kComputeAlignment )
		return false;
	const uint64 fence = m_pDevice->NextFenceValue();
	const UINT descriptorCount = dispatchCount * kComputeDescriptorCount;
	const auto range = m_Pipeline.AllocateTransientResources( descriptorCount, fence );
	ID3D12Resource *upload = nullptr;
	size_t offset = 0;
	unsigned char *mapped = nullptr;
	if ( range.count != descriptorCount ||
		( uploadBytes && !m_Pipeline.ReserveTextureUpload( uploadBytes, fence, &upload, offset, &mapped ) ) )
		return false;
	m_ComputeRecording = { fence, m_Pipeline.ResourceDescriptorHeap(), range.cpu, range.gpu,
		upload ? upload->GetGPUVirtualAddress() + offset : 0, mapped, dispatchCount, uploadBytes,
		m_pDevice->NativeDevice()->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ),
		m_pDevice->ReserveRetainedResources( static_cast<int>( dispatchCount * kComputeRetainCount ) ) };
	return true;
}

bool CShaderAPIDX12::ReserveMaterialComputeDispatch( uint32 uploadBytes )
{
	if ( !m_pDevice->CommandList() )
		return false;
	if ( m_ComputeRecording.fence == m_pDevice->NextFenceValue() && m_ComputeRecording.dispatches &&
		m_ComputeRecording.uploadBytes >= ( ( uploadBytes + kComputeAlignment - 1 ) & ~( kComputeAlignment - 1 ) ) )
		return true;

	// Budget one full view's native effects, including both bloom chains and all flare levels.
	// Refresh when recording crosses a submission fence (slices retire with that fence).
	constexpr uint32 kViewDispatches = 96;
	const uint64 uploadPages = m_Pipeline.Stats().uploadPagesCreated;
	const auto *heap = m_Pipeline.ResourceDescriptorHeap();
	const int retains = m_pDevice->RetainedResourceCapacity();
	const bool reserved = PrepareComputeDispatches( kViewDispatches, kViewDispatches * ConstantBytes::kMaxBytes );
	if ( uploadBytes )
		m_nNativeComputeGrowth += ( m_Pipeline.Stats().uploadPagesCreated - uploadPages ) +
			( m_Pipeline.ResourceDescriptorHeap() != heap ) + ( m_pDevice->RetainedResourceCapacity() != retains );
	return reserved;
}

void CShaderAPIDX12::PrepareComputeRecorder( uint32 dispatchCount, uint32 barrierUpperBound )
{
	// Every new dispatch can add one more partial barrier packet to the aggregate bound.
	const size_t bytes = NativeComputePacketBytes( barrierUpperBound ) + ( dispatchCount - 1 ) *
		( NativeComputePacketBytes( 0 ) + CCommandRecorderDX12::BarrierPacketBytes( 1 ) );
	Assert( dispatchCount && bytes <= CCommandRecorderDX12::kChunkBytes );
	const int chunks = m_pDevice->RecordingChunkCount();
	m_pDevice->CommandList()->PrepareBytes( bytes );
	m_nNativeComputeGrowth += m_pDevice->RecordingChunkCount() - chunks;
}

bool CShaderAPIDX12::ExecuteDispatch( IComputeShader *shader, const ResolvedComputeBindingsDX12 &bindings,
	ConstantBytes constants, GroupCount groups )
{
	Assert( m_pDevice && m_pDevice->IsRecordingOwner() );
	auto *combo = static_cast<NativeComputeShaderDX12 *>( shader );
	constexpr UINT kMaxGroups = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
	if ( !combo || combo->root.Get() != m_pComputeRoot.Get() || constants.size > ConstantBytes::kMaxBytes ||
		( constants.size && !constants.data ) ||
		( ( constants.size + 15 ) & ~15u ) != combo->constantBytes ||
		!groups.x || !groups.y || !groups.z || groups.x > kMaxGroups || groups.y > kMaxGroups || groups.z > kMaxGroups ||
		bindings.srvCount > ComputeBindings::kMaxSRVs || bindings.uavCount > ComputeBindings::kMaxUAVs )
	{
		AssertMsg( false, "Invalid native compute dispatch" );
		return false;
	}
	auto &recording = m_ComputeRecording;
	const uint64 fence = m_pDevice->NextFenceValue();
	const uint32 cbvBytes = ( constants.size + kComputeAlignment - 1 ) & ~( kComputeAlignment - 1 );
	auto *list = m_pDevice->CommandList();
	UINT barrierUpperBound = 0;
	for ( UINT i = 0; i < bindings.srvCount; ++i )
	{
		const auto &view = bindings.srvs[i];
		if ( !view.resource )
			continue;
		if ( combo->srv[i].Dimension != D3D_SRV_DIMENSION_UNKNOWN )
		{
			const auto expected = NullComputeSRV( combo->srv[i] );
			if ( expected.ViewDimension != view.srv.ViewDimension ||
				( expected.ViewDimension == D3D12_SRV_DIMENSION_BUFFER && expected.Buffer.Flags != view.srv.Buffer.Flags ) )
			{
				AssertMsg( false, "Compute SRV differs from the reflected view shape" );
				return false;
			}
		}
		barrierUpperBound += view.arrayCount * view.mipCount;
	}
	for ( UINT i = 0; i < bindings.uavCount; ++i )
	{
		const auto &view = bindings.uavs[i];
		if ( !view.resource )
			continue;
		if ( combo->uav[i].Dimension != D3D_SRV_DIMENSION_UNKNOWN )
		{
			const auto expected = NullComputeUAV( combo->uav[i] );
			if ( expected.ViewDimension != view.uav.ViewDimension ||
				( expected.ViewDimension == D3D12_UAV_DIMENSION_BUFFER && expected.Buffer.Flags != view.uav.Buffer.Flags ) )
			{
				AssertMsg( false, "Compute UAV differs from the reflected view shape" );
				return false;
			}
		}
		bool conflicts = false;
		ForComputeSubresources( view, [&]( UINT sub, UINT )
		{
			for ( UINT srv = 0; srv < bindings.srvCount; ++srv )
				if ( bindings.srvs[srv].resource == view.resource && ContainsSubresource( bindings.srvs[srv], sub ) )
					conflicts = true;
		} );
		if ( conflicts )
		{
			AssertMsg( false, "Compute SRV overlaps a UAV of the same dispatch" );
			return false;
		}
		barrierUpperBound += view.arrayCount * view.mipCount;
	}
	if ( !list || !recording.dispatches || recording.fence != fence || recording.uploadBytes < cbvBytes ||
		!list->HasBytes( NativeComputePacketBytes( barrierUpperBound ) ) )
	{
		AssertMsg( false, "Dispatch must fit its recording, descriptor and upload reservations" );
		return false;
	}

	const int chunksBefore = m_pDevice->RecordingChunkCount();
	const uint64 uploadPagesBefore = m_Pipeline.Stats().uploadPagesCreated;
	const auto *heapBefore = m_Pipeline.ResourceDescriptorHeap();
	const int retainsBefore = m_pDevice->RetainedResourceCapacity();
	D3D12_RESOURCE_BARRIER barriers[kNativeBarrierBatch];
	UINT count = 0, hazardCount = 0;
	ID3D12Resource *hazards[ComputeBindings::kMaxUAVs];
	bool textureStateChanged = false;
	const auto append = [&]() -> D3D12_RESOURCE_BARRIER &
	{
		if ( count == kNativeBarrierBatch )
		{
			list->ResourceBarrier( count, barriers );
			count = 0;
		}
		auto &barrier = barriers[count++];
		barrier = {};
		return barrier;
	};
	auto *device = m_pDevice->NativeDevice();
	device->CopyDescriptorsSimple( kComputeDescriptorCount, recording.cpu,
		combo->nullViews->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	int retain = recording.retainIndex;
	const auto writeTable = [&]( const ResolvedComputeViewDX12 *views, UINT used, UINT first, bool writable )
	{
		for ( UINT i = 0; i < used; ++i )
		{
			const auto &view = views[i];
			if ( !view.resource )
				continue;
			const auto descriptor = Offset( recording.cpu, first + i, recording.stride );
			if ( writable )
				device->CreateUnorderedAccessView( view.resource, nullptr, &view.uav, descriptor );
			else
				device->CreateShaderResourceView( view.resource, &view.srv, descriptor );
			bool firstUse = true;
			for ( UINT j = 0; j < i; ++j )
				firstUse = firstUse && views[j].resource != view.resource;
			if ( writable )
				for ( UINT j = 0; j < bindings.srvCount; ++j )
					firstUse = firstUse && bindings.srvs[j].resource != view.resource;
			if ( firstUse )
				m_pDevice->RetainReservedResource( retain++, view.resource );
			if ( view.bufferFence && *view.bufferFence != fence )
			{
				*view.states = D3D12_RESOURCE_STATE_COMMON;
				*view.bufferFence = fence;
			}
			ForComputeSubresources( view, [&]( UINT sub, UINT stateIndex )
			{
				auto &actual = view.states[stateIndex];
				const auto needed = writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : view.readState;
				if ( !writable && ( actual & needed ) == needed )
					return;
				if ( writable && view.gpuAuthoritative )
					view.gpuAuthoritative[stateIndex] = 1;
				if ( writable && actual == needed )
				{
					for ( UINT j = 0; j < i; ++j )
						if ( views[j].resource == view.resource && ContainsSubresource( views[j], sub ) )
							return; // another slot in this dispatch, not a previous pass
					for ( UINT j = 0; j < hazardCount; ++j )
						if ( hazards[j] == view.resource )
							return;
					hazards[hazardCount++] = view.resource;
					auto &barrier = append();
					barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
					barrier.UAV.pResource = view.resource;
					return;
				}
				auto &barrier = append();
				barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				barrier.Transition = { view.resource, sub, actual, needed };
				actual = needed;
				if ( view.sampledStateValid )
					*view.sampledStateValid = false;
				textureStateChanged = textureStateChanged || !view.bufferFence;
			} );
		}
	};
	writeTable( bindings.srvs, bindings.srvCount, 0, false );
	writeTable( bindings.uavs, bindings.uavCount, ComputeBindings::kMaxSRVs, true );
	list->ResourceBarrier( count, barriers );
	if ( textureStateChanged )
		++m_nTextureStateEpoch;
	if ( constants.size )
	{
		memcpy( recording.mapped, constants.data, constants.size );
		memset( recording.mapped + constants.size, 0, cbvBytes - constants.size );
	}
	// The device retains the shared root signature until all recordings have drained.
	m_pDevice->RetainReservedResource( retain, combo->pso.Get() );
	const NativeComputePayloadDX12 pass{ combo->root.Get(), combo->pso.Get(), recording.heap, recording.gpu,
		Offset( recording.gpu, ComputeBindings::kMaxSRVs, recording.stride ), cbvBytes ? recording.cbv : 0, groups };
	list->ExternalCommand( NativeComputeReplay, pass, false );
	recording.cpu = Offset( recording.cpu, kComputeDescriptorCount, recording.stride );
	recording.gpu = Offset( recording.gpu, kComputeDescriptorCount, recording.stride );
	if ( cbvBytes )
	{
		recording.cbv += cbvBytes;
		recording.mapped += cbvBytes;
		recording.uploadBytes -= cbvBytes;
	}
	recording.retainIndex += kComputeRetainCount;
	--recording.dispatches;
	m_Pipeline.InvalidateGraphicsBindings();
	++m_nNativeComputeDispatches;
	if ( combo->effectIndex >= 0 )
		++m_NativeEffectDispatches[combo->effectIndex];
	m_nNativeComputeGrowth += ( m_pDevice->RecordingChunkCount() - chunksBefore ) +
		( m_Pipeline.Stats().uploadPagesCreated - uploadPagesBefore ) +
		( m_Pipeline.ResourceDescriptorHeap() != heapBefore ) +
		( m_pDevice->RetainedResourceCapacity() != retainsBefore );
	return true;
}

bool CShaderAPIDX12::DispatchGBufferDebug( const ShaderAPIDX12ComputeDispatch_t &dispatch )
{
	auto *shader = m_GBufferDebugCompute[m_pDevice->SceneSampleCount() > 1];
	FlushBufferedPrimitives();
	auto *output = FindTexture( dispatch.m_Uav[0].m_hTexture );
	// Stock materials still allocate a non-UAV result. The native target entry needs no promotion.
	if ( !shader || !output || !PromoteRenderTarget( *output, true, 1 ) )
		return false;
	const auto scene = ResolveSceneComputeViews();
	if ( !scene.stencil.resource )
		return false;
	ResolvedComputeViewDX12 uav;
	if ( !ResolveComputeTexture( output->id, 0, 1, false, true, uav ) )
		return false;
	const auto materialReservation = m_ComputeRecording;
	if ( !PrepareComputeDispatches( 1, kComputeAlignment ) )
		return false;
	// The debug shader reads stencil validity, not scene depth (t2 is unused).
	const ResolvedComputeViewDX12 srvs[] = { scene.normal, scene.specular, {}, scene.stencil,
		dispatch.m_Srv[4].m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_NONE ? ResolvedComputeViewDX12{} : scene.albedo };
	PrepareComputeRecorder( 1, ARRAYSIZE( srvs ) + 1 );
	const bool dispatched = ExecuteDispatch( shader, { srvs, &uav, ARRAYSIZE( srvs ), 1 },
		{ dispatch.m_pConstants, static_cast<uint32>( dispatch.m_nConstantBytes ) },
		{ static_cast<uint32>( dispatch.m_nGroupsX ), static_cast<uint32>( dispatch.m_nGroupsY ),
			static_cast<uint32>( dispatch.m_nGroupsZ ) } );
	m_ComputeRecording = materialReservation;
	return dispatched;
}

//-----------------------------------------------------------------------------
// Purpose: Re-creates a colour render target with UAV access and/or a full mip chain. materialsystem.dll
//          creates every render target with one mip and no UAV flag, so compute use is what asks for them.
//          Mip 0 keeps its contents and tracked state; added mips start as render targets.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::PromoteRenderTarget( TextureRecord &texture, bool bUav, int nMipLevels )
{
	if ( ( texture.uavCapable || !bUav ) && texture.mipLevels >= nMipLevels )
		return true;
	if ( !( texture.flags & TEXTURE_CREATE_RENDERTARGET ) || ( texture.flags & ( TEXTURE_CREATE_DEPTHBUFFER | TEXTURE_CREATE_CUBEMAP ) ) ||
		texture.copies != 1 || texture.depth != 1 || !EnsureTextureResident( texture ) )
		return false;

	m_pDevice->DrainRecording();
	const Microsoft::WRL::ComPtr<ID3D12Resource> pOld = texture.resource;
	m_pDevice->RetainResource( pOld.Get() );
	const int nOldMips = texture.mipLevels;
	CUtlVector<D3D12_RESOURCE_STATES> oldStates;
	oldStates.CopyArray( texture.subresourceStates.Base(), nOldMips );
	const unsigned char bGpuAuthoritative = texture.gpuAuthoritativeSubresources[0];

	for ( int i = 0; i < ARRAYSIZE( texture.m_SrvSources ); ++i )
	{
		m_Pipeline.ReleaseResourceDescriptor( texture.m_SrvSources[i], 0 );
		texture.m_SrvSources[i] = {};
		texture.m_pSrvResources[i] = nullptr;
		texture.m_SrvDescriptors[i] = {};
	}
	for ( PreparedTextureSlot &slot : m_PreparedTextureSlots )
		slot.valid = false;
	m_bTextureSetValid = false;
	m_PreparedSamplerTables = {};
	m_nPreparedSamplerFence = 0;

	texture.uavCapable = texture.uavCapable || bUav;
	if ( nMipLevels > nOldMips )
	{
		int nFullChain = 1;
		for ( int nExtent = MAX( texture.width, texture.height ); nExtent > 1; nExtent >>= 1 )
			++nFullChain;
		ResizeTextureStaging( texture, nFullChain );
		texture.gpuAuthoritativeSubresources[0] = bGpuAuthoritative;
	}
	if ( !AllocateNativeTexture( texture ) )
		return false;

	// The old resource keeps its shape; only the mips both resources share are copied.
	CCommandRecorderDX12 *pList = m_pDevice->CommandList();
	CUtlVector<D3D12_RESOURCE_BARRIER> barriers;
	auto addTransition = [&barriers]( ID3D12Resource *pResource, UINT nSubresource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after )
	{
		if ( before == after )
			return;
		D3D12_RESOURCE_BARRIER &barrier = barriers[barriers.AddToTail()];
		barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = pResource;
		barrier.Transition.StateBefore = before;
		barrier.Transition.StateAfter = after;
		barrier.Transition.Subresource = nSubresource;
	};
	const int nCopyMips = MIN( nOldMips, texture.mipLevels );
	for ( int nMip = 0; nMip < nCopyMips; ++nMip )
	{
		addTransition( pOld.Get(), nMip, oldStates[nMip], D3D12_RESOURCE_STATE_COPY_SOURCE );
		addTransition( texture.resource.Get(), nMip, texture.subresourceStates[nMip], D3D12_RESOURCE_STATE_COPY_DEST );
	}
	if ( barriers.Count() )
		pList->ResourceBarrier( barriers.Count(), barriers.Base() );
	for ( int nMip = 0; nMip < nCopyMips; ++nMip )
	{
		D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
		source.pResource = pOld.Get();
		source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		source.SubresourceIndex = nMip;
		destination.pResource = texture.resource.Get();
		destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		destination.SubresourceIndex = nMip;
		pList->CopyTextureRegion( &destination, 0, 0, 0, &source, nullptr );
	}
	barriers.RemoveAll();
	for ( int nMip = 0; nMip < nCopyMips; ++nMip )
	{
		addTransition( texture.resource.Get(), nMip, D3D12_RESOURCE_STATE_COPY_DEST, oldStates[nMip] );
		texture.subresourceStates[nMip] = oldStates[nMip];
	}
	if ( barriers.Count() )
		pList->ResourceBarrier( barriers.Count(), barriers.Base() );
	texture.sampledStateValid = false;
	if ( texture.id == m_hMotionSharedTarget )
	{
		// The initial drain made the private RTV safe to rewrite. Active motion
		// must follow promotion now, before any buffered draw or resolve uses it.
		m_pMotionTarget = texture.resource;
		m_MotionTargetState = texture.subresourceStates[0];
		D3D12_RENDER_TARGET_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
		m_pDevice->NativeDevice()->CreateRenderTargetView( m_pMotionTarget.Get(), &view, m_MotionRtv );
	}
	m_Pipeline.InvalidateGraphicsBindings();
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Resizes fully overwritten, single-mip compute scratch targets without copying their old contents.
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::DiscardResizeComputeTarget( TextureRecord &texture, int nWidth, int nHeight )
{
	if ( nWidth <= 0 || nHeight <= 0 || nWidth > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || nHeight > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		!( texture.flags & TEXTURE_CREATE_RENDERTARGET ) || ( texture.flags & ( TEXTURE_CREATE_DEPTHBUFFER | TEXTURE_CREATE_CUBEMAP ) ) ||
		texture.copies != 1 || texture.depth != 1 || texture.mipLevels != 1 )
		return false;
	if ( texture.width == nWidth && texture.height == nHeight && texture.uavCapable )
		return EnsureTextureResident( texture );

	m_pDevice->DrainRecording();
	m_pDevice->RetainResource( texture.resource.Get() );
	for ( int i = 0; i < ARRAYSIZE( texture.m_SrvSources ); ++i )
	{
		m_Pipeline.ReleaseResourceDescriptor( texture.m_SrvSources[i], 0 );
		texture.m_SrvSources[i] = {};
		texture.m_pSrvResources[i] = nullptr;
		texture.m_SrvDescriptors[i] = {};
	}
	for ( PreparedTextureSlot &slot : m_PreparedTextureSlots )
		slot.valid = false;
	m_bTextureSetValid = false;
	m_PreparedSamplerTables = {};
	m_nPreparedSamplerFence = 0;
	m_Pipeline.InvalidateGraphicsBindings();

	texture.width = nWidth;
	texture.height = nHeight;
	ResizeTextureStaging( texture, 1 );
	texture.uavCapable = true;
	texture.sampledStateValid = false;
	texture.gpuDirty = false;
	if ( !AllocateNativeTexture( texture ) )
	{
		// A failed allocation may leave a resource without its views or initialized state.
		// Keep it nonresident and empty so the normal resident path can recreate it safely.
		texture.resource.Reset();
		texture.resources.RemoveAll();
		return false;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: IShaderAPIDX12Compute: records one dispatch into the frame's command stream
//-----------------------------------------------------------------------------
bool CShaderAPIDX12::Dispatch( const ShaderAPIDX12ComputeDispatch_t &dispatch )
{
	if ( m_pDevice && m_pDevice->Lighting().ShadowPassActive() )
		return false;
	const char *name = dispatch.m_pShaderName;
	if ( !name || !*name || dispatch.m_nConstantBytes < 0 || dispatch.m_nConstantBytes > SHADERAPIDX12_COMPUTE_MAX_CONSTANTS || ( dispatch.m_nConstantBytes && !dispatch.m_pConstants ) || dispatch.m_nGroupsX <= 0 || dispatch.m_nGroupsY <= 0 || dispatch.m_nGroupsZ <= 0 )
	{
		WarnComputeOnce( name, "invalid dispatch arguments" );
		return false;
	}
	if ( !m_pDevice || !m_pDevice->IsRecordingOwner() || !m_pDevice->CommandList() )
	{
		WarnComputeOnce( name, "recording unavailable" );
		return false;
	}
	if ( !V_stricmp( name, "pbr_gbuffer_debug_cs51" ) )
		return DispatchGBufferDebug( dispatch );
	const int effect = ComputeEffectIndex( name );
	if ( effect >= 0 )
		++m_nLegacyEffectDispatches;
	if ( effect >= 3 )
		++m_LegacySceneEffectDispatches[effect - 3];
	if ( !EnsureComputeRootSignature() )
	{
		WarnComputeOnce( name, "root signature unavailable" );
		return false;
	}
	ComputePipelineDX12 *pipeline = nullptr;
	for ( int i = 0; i < m_ComputePipelines.Count(); ++i )
	{
		ComputePipelineDX12 &candidate = m_ComputePipelines[i];
		if ( !V_stricmp( candidate.name.Get(), name ) && candidate.staticIndex == dispatch.m_nStaticIndex && candidate.dynamicIndex == dispatch.m_nDynamicIndex )
		{
			pipeline = &candidate;
			break;
		}
	}
	if ( !pipeline )
	{
		ShaderRecordDX12 *record = ResolveComputeShader( name, dispatch.m_nStaticIndex, dispatch.m_nDynamicIndex );
		if ( !record )
		{
			WarnComputeOnce( name, "shader combo unavailable" );
			return false;
		}
		const D3D12_SHADER_BYTECODE bytecode = record->Bytecode();
		// Reflection reports the cbuffer padded to a whole register; the caller's struct may stop short of it.
		const uint32_t constantBytes = ReflectedConstantBytes( bytecode );
		if ( constantBytes == UINT_MAX || ( ( dispatch.m_nConstantBytes + 15 ) & ~15 ) != static_cast<int>( constantBytes ) )
		{
			WarnComputeOnce( name, "constant buffer size does not match b0 space1" );
			return false;
		}
		ComputePipelineDX12 &entry = m_ComputePipelines[m_ComputePipelines.AddToTail()];
		entry.name = name;
		entry.staticIndex = dispatch.m_nStaticIndex;
		entry.dynamicIndex = dispatch.m_nDynamicIndex;
		entry.constantBytes = dispatch.m_nConstantBytes;
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = m_pComputeRoot.Get();
		desc.CS = bytecode;
		if ( FAILED( m_pDevice->NativeDevice()->CreateComputePipelineState( &desc, IID_PPV_ARGS( &entry.pso ) ) ) )
		{
			m_ComputePipelines.Remove( m_ComputePipelines.Count() - 1 );
			WarnComputeOnce( name, "pipeline creation failed" );
			return false;
		}
		pipeline = &entry;
	}
	if ( pipeline->constantBytes != static_cast<uint32_t>( dispatch.m_nConstantBytes ) )
	{
		WarnComputeOnce( name, "constant buffer size changed" );
		return false;
	}
	auto resolveHandle = [this]( const ShaderAPIDX12ComputeResource_t &resource ) -> ShaderAPITextureHandle_t
	{
		if ( resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_STANDARD_TEXTURE )
			return resource.m_nStandardTexture >= 0 && resource.m_nStandardTexture < TEXTURE_MAX_STD_TEXTURES ? m_StandardTextures[resource.m_nStandardTexture] : 0;
		return resource.m_hTexture;
	};
	// Only these outputs are fully overwritten and subsequently read with explicit working-region bounds.
	// AO terms stay nominal-sized: SSR's linear AO sampling can reach their unwritten border texels.
	static const bool s_bDisableVramFit = CommandLine()->FindParm( "-dx12novramfit" ) != 0;
	const bool bFitDepth = !s_bDisableVramFit && m_pDevice->PerformanceTier() == SHADERAPIDX12_ADAPTER_TIER_LOW;
	const bool bGtaoMain = !V_stricmp( name, "gtao_main_cs51" );
	const bool bGtaoViewDepth = bFitDepth && !V_stricmp( name, "gtao_viewdepth_cs51" );
	const bool bMotionTileRaw = !V_stricmp( name, "motion_blur_tile_cs51" );
	const bool bMotionTileDilate = !V_stricmp( name, "motion_blur_tile_dilate_cs51" );
	const char *pszWorkingTarget = nullptr;
	const char *pszAlternateTarget = nullptr;
	ImageFormat workingFormat = IMAGE_FORMAT_UNKNOWN;
	int nWorkingUav = 0, nWorkingWidth = 0, nWorkingHeight = 0;
	if ( ( bGtaoMain || bGtaoViewDepth ) && dispatch.m_nConstantBytes >= static_cast<int>( 2 * sizeof( int32_t ) ) )
	{
		int32_t viewportSize[2];
		memcpy( viewportSize, dispatch.m_pConstants, sizeof( viewportSize ) );
		pszWorkingTarget = bGtaoMain ? "_rt_GTAOEdges" : "_rt_GTAOViewDepth";
		workingFormat = bGtaoMain ? IMAGE_FORMAT_I8 : IMAGE_FORMAT_R32F;
		nWorkingUav = bGtaoMain ? 1 : 0;
		nWorkingWidth = viewportSize[0];
		nWorkingHeight = viewportSize[1];
	}
	else if ( bFitDepth && !V_stricmp( name, "gtao_temporal_cs51" ) )
	{
		// Resize only the output side of the ping-pong. The temporal shader writes
		// one pixel per lane; all later history loads clamp to the logical AO size.
		// Using the dispatch footprint avoids duplicating its temporal cbuffer ABI.
		const int nGroupSize = 8;
		pszWorkingTarget = "_rt_GTAOHistoryDepth0";
		pszAlternateTarget = "_rt_GTAOHistoryDepth1";
		workingFormat = IMAGE_FORMAT_R32F;
		nWorkingUav = 1;
		nWorkingWidth = dispatch.m_nGroupsX <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION / nGroupSize ? dispatch.m_nGroupsX * nGroupSize : 0;
		nWorkingHeight = dispatch.m_nGroupsY <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION / nGroupSize ? dispatch.m_nGroupsY * nGroupSize : 0;
	}
	else if ( ( bMotionTileRaw || bMotionTileDilate ) && dispatch.m_nConstantBytes >= static_cast<int>( 4 * sizeof( uint32_t ) ) )
	{
		uint32_t tileSizes[4];
		memcpy( tileSizes, dispatch.m_pConstants, sizeof( tileSizes ) );
		pszWorkingTarget = bMotionTileRaw ? "_rt_MotionBlurTileRaw" : "_rt_MotionBlurTiles";
		workingFormat = IMAGE_FORMAT_R32F;
		// Reject out-of-range dimensions before converting the unsigned tile-count ABI.
		nWorkingWidth = tileSizes[2] <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ? static_cast<int>( tileSizes[2] ) : 0;
		nWorkingHeight = tileSizes[3] <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ? static_cast<int>( tileSizes[3] ) : 0;
	}
	if ( pszWorkingTarget )
	{
		const ShaderAPIDX12ComputeResource_t &resource = dispatch.m_Uav[nWorkingUav];
		if ( resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_TEXTURE && resource.m_nMip == 0 && resource.m_nMipCount <= 1 )
		{
			TextureRecord *record = FindTexture( resource.m_hTexture );
			if ( record && ( !V_stricmp( record->name.Get(), pszWorkingTarget ) || ( pszAlternateTarget && !V_stricmp( record->name.Get(), pszAlternateTarget ) ) ) &&
				record->format == workingFormat && record->requestedFormat == workingFormat &&
				!DiscardResizeComputeTarget( *record, nWorkingWidth, nWorkingHeight ) )
			{
				WarnComputeOnce( name, "compute working target could not be resized" );
				return false;
			}
		}
	}
	// Render targets gain UAV access and the mips this dispatch addresses before any descriptor refers to them.
	for ( int i = 0; i < SHADERAPIDX12_COMPUTE_MAX_SRVS + SHADERAPIDX12_COMPUTE_MAX_UAVS; ++i )
	{
		const bool bUav = i >= SHADERAPIDX12_COMPUTE_MAX_SRVS;
		const ShaderAPIDX12ComputeResource_t &resource = bUav ? dispatch.m_Uav[i - SHADERAPIDX12_COMPUTE_MAX_SRVS] : dispatch.m_Srv[i];
		if ( resource.m_nKind != SHADERAPIDX12_COMPUTE_RESOURCE_TEXTURE && resource.m_nKind != SHADERAPIDX12_COMPUTE_RESOURCE_STANDARD_TEXTURE )
			continue;
		TextureRecord *record = FindTexture( resolveHandle( resource ) );
		if ( record && ( record->flags & TEXTURE_CREATE_RENDERTARGET ) && !PromoteRenderTarget( *record, bUav, MAX( resource.m_nMip, 0 ) + MAX( resource.m_nMipCount, 1 ) ) )
		{
			WarnComputeOnce( name, "render target could not be promoted for compute" );
			return false;
		}
	}
	FlushBufferedPrimitives();
	CCommandRecorderDX12 *list = m_pDevice->CommandList();
	const UINT stride = m_pDevice->NativeDevice()->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	const DescriptorRangeDX12 range = m_Pipeline.AllocateTransientResources( kComputeDescriptorCount, m_pDevice->NextFenceValue() );
	if ( range.count != kComputeDescriptorCount )
	{
		WarnComputeOnce( name, "descriptor allocation failed" );
		return false;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
	nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	nullSrv.Texture2D.MipLevels = 1;
	D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
	nullUav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	for ( UINT i = 0; i < SHADERAPIDX12_COMPUTE_MAX_SRVS; ++i )
		m_pDevice->NativeDevice()->CreateShaderResourceView( nullptr, &nullSrv, Offset( range.cpu, i, stride ) );
	for ( UINT i = 0; i < SHADERAPIDX12_COMPUTE_MAX_UAVS; ++i )
		m_pDevice->NativeDevice()->CreateUnorderedAccessView( nullptr, nullptr, &nullUav, Offset( range.cpu, SHADERAPIDX12_COMPUTE_MAX_SRVS + i, stride ) );
	ComputeReplayPayloadDX12 payload;
	payload.root = m_pComputeRoot.Get();
	payload.pso = pipeline->pso.Get();
	payload.heap = m_Pipeline.ResourceDescriptorHeap();
	payload.srvTable = range.gpu;
	payload.uavTable = Offset( range.gpu, SHADERAPIDX12_COMPUTE_MAX_SRVS, stride );
	payload.groupsX = static_cast<UINT>( dispatch.m_nGroupsX );
	payload.groupsY = static_cast<UINT>( dispatch.m_nGroupsY );
	payload.groupsZ = static_cast<UINT>( dispatch.m_nGroupsZ );
	const uint32_t zero = 0;
	const void *pConstants = dispatch.m_nConstantBytes ? dispatch.m_pConstants : &zero;
	const size_t constantBytes = dispatch.m_nConstantBytes ? static_cast<size_t>( dispatch.m_nConstantBytes ) : sizeof( zero );
	if ( !m_Pipeline.UploadTransient( pConstants, constantBytes, constantBytes, 256, m_pDevice->NextFenceValue(), payload.constants ) )
		return false;
	ID3D12Resource *retained[SHADERAPIDX12_COMPUTE_MAX_SRVS + SHADERAPIDX12_COMPUTE_MAX_UAVS + 1]{};
	int retainedCount = 0;
	auto retain = [&]( ID3D12Resource *resource )
	{
		if ( resource )
			retained[retainedCount++] = resource;
	};
	auto bindSrv = [&]( const ShaderAPIDX12ComputeResource_t &resource, UINT slot ) -> bool
	{
		if ( resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_NONE )
			return true;
		if ( resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_COLOR )
		{
			// Caller brackets this dispatch with native scene colour transitions.
			ID3D12Resource *scene = m_pDevice->SceneColor();
			if ( !scene || m_pDevice->SceneColorState() != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE )
				return false;
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = m_pDevice->SceneColorFormat();
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.ViewDimension = m_pDevice->SceneSampleCount() > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
			if ( srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D )
				srv.Texture2D.MipLevels = 1;
			m_pDevice->NativeDevice()->CreateShaderResourceView( scene, &srv, Offset( range.cpu, slot, stride ) );
			retain( scene );
			return true;
		}
		if ( resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_SCREEN_CONTACT_DEPTH )
		{
			// EndContactDepth transitions once for the whole list of independent wave dispatches.
			if ( !m_ContactDepth.resource || m_ContactDepth.state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE )
				return false;
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			srv.ViewDimension = m_ContactDepth.samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			if ( m_ContactDepth.samples == 1 )
				srv.Texture2D.MipLevels = 1;
			m_pDevice->NativeDevice()->CreateShaderResourceView( m_ContactDepth.resource.Get(), &srv, Offset( range.cpu, slot, stride ) );
			retain( m_ContactDepth.resource.Get() );
			return true;
		}
		if ( resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_DEPTH || resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_STENCIL )
		{
			if ( !m_pDevice->SceneDepth() )
				return false;
			const bool stencil = resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_SCENE_STENCIL;
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Format = stencil ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			if ( m_pDevice->SceneSampleCount() > 1 )
			{
				// TEXTURE2DMS has no PlaneSlice; X24_TYPELESS_G8_UINT selects the stencil plane.
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
			}
			else
			{
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				srv.Texture2D.MipLevels = 1;
				srv.Texture2D.PlaneSlice = stencil ? 1u : 0u;
			}
			m_pDevice->NativeDevice()->CreateShaderResourceView( m_pDevice->SceneDepth(), &srv, Offset( range.cpu, slot, stride ) );
			if ( !payload.restoreSceneDepth )
			{
				payload.sceneDepth = m_pDevice->SceneDepth();
				payload.sceneDepthBefore = m_pDevice->SceneDepthState();
				payload.restoreSceneDepth = true;
				if ( payload.sceneDepthBefore != kSceneDepthRead && !AddTransition( payload, payload.sceneDepth, payload.sceneDepthBefore, kSceneDepthRead, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ) )
					return false;
				retain( payload.sceneDepth );
			}
			return true;
		}
		if ( resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_NORMALS || resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SPECULAR ||
		     resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_ALBEDO ||
		     resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_ENVIRONMENT || resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_RESPONSE ||
		     resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_SPECULAR || resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_DISTANCE )
		{
			static_assert( ComputeReplayPayloadDX12::kGBufferTargets == kGBufferTargets, "payload G-buffer slots" );
			// D is E's alpha in the FP16 payload; the R11G11B10 payload keeps it in its own R16F target, read as .a.
			const bool distanceTarget = resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_DISTANCE && m_bGBufferReducedPayload;
			const UINT target = resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_NORMALS ? 0 : resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SPECULAR ? 1 :
				resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_RESPONSE ? 3 : resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_SSR_SPECULAR ? 4 :
				resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_PBR_ALBEDO ? kGBufferAlbedoTarget :
				distanceTarget ? kGBufferDistanceTarget : 2;
			ID3D12Resource *native = GBufferTarget( target );
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = GBufferFormat( target );
			srv.Shader4ComponentMapping = distanceTarget ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING( D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0 ) :
				D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			if ( ( native ? m_nGBufferSamples : static_cast<UINT>( m_pDevice->SceneSampleCount() ) ) > 1 )
			{
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
			}
			else
			{
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				srv.Texture2D.MipLevels = 1;
			}
			// Before the first G-buffer pass the slot reads zeros through a null view of the shader's shape.
			if ( !native )
				WarnComputeOnce( name, "PBR G-buffer has not been rendered yet; binding a null view" );
			m_pDevice->NativeDevice()->CreateShaderResourceView( native, &srv, Offset( range.cpu, slot, stride ) );
			if ( native && !payload.gbuffer[target] )
			{
				payload.gbuffer[target] = native;
				payload.gbufferBefore[target] = m_GBufferState[target];
				payload.gbufferRead = kGBufferReadState;
				if ( !AddTransition( payload, native, m_GBufferState[target], kGBufferReadState, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ) )
					return false;
				retain( native );
			}
			return true;
		}
		const ShaderAPITextureHandle_t handle = resolveHandle( resource );
		TextureRecord *record = FindTexture( handle );
		const int mip = MAX( resource.m_nMip, 0 );
		const int mipCount = resource.m_nMipCount > 0 ? resource.m_nMipCount : 0;
		if ( !record || mip >= record->mipLevels || ( mipCount > 0 && mip + mipCount > record->mipLevels ) )
			return false;
		ID3D12Resource *native = nullptr;
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		D3D12_SAMPLER_DESC sampler{};
		if ( !PrepareSampledTexture( handle, resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_TEXTURE_SRGB, &native, srv, sampler, nullptr, false, mip, mipCount ) || !native )
			return false;
		if ( srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D )
		{
			srv.Texture2D.MostDetailedMip = mip;
			srv.Texture2D.MipLevels = mipCount > 0 ? mipCount : record->mipLevels - mip;
		}
		m_pDevice->NativeDevice()->CreateShaderResourceView( native, &srv, Offset( range.cpu, slot, stride ) );
		retain( native );
		return true;
	};
	auto bindUav = [&]( const ShaderAPIDX12ComputeResource_t &resource, UINT slot ) -> bool
	{
		if ( resource.m_nKind == SHADERAPIDX12_COMPUTE_RESOURCE_NONE )
			return true;
		const ShaderAPITextureHandle_t handle = resolveHandle( resource );
		TextureRecord *record = FindTexture( handle );
		const int mip = MAX( resource.m_nMip, 0 );
		// A UAV must not alias the bound render or depth targets.
		bool bBoundTarget = handle == m_hDepthTarget;
		for ( ShaderAPITextureHandle_t hTarget : m_RenderTargets )
			bBoundTarget = bBoundTarget || hTarget == handle;
		if ( !record || bBoundTarget || !record->uavCapable || mip >= record->mipLevels )
			return false;
		const int nBase = record->currentCopy * ( ( record->flags & TEXTURE_CREATE_CUBEMAP ) ? 6 : 1 ) * record->mipLevels;
		const int nState = nBase + mip;
		const D3D12_RESOURCE_STATES before = record->subresourceStates[nState];
		if ( !AddTransition( payload, record->resource.Get(), before, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, static_cast<UINT>( mip ) ) )
			return false;
		record->subresourceStates[nState] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		record->sampledStateValid = false;
		++m_nTextureStateEpoch;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = UavFormat( record->resource->GetDesc().Format );
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		uav.Texture2D.MipSlice = mip;
		m_pDevice->NativeDevice()->CreateUnorderedAccessView( record->resource.Get(), nullptr, &uav, Offset( range.cpu, SHADERAPIDX12_COMPUTE_MAX_SRVS + slot, stride ) );
		retain( record->resource.Get() );
		return true;
	};
	for ( UINT i = 0; i < SHADERAPIDX12_COMPUTE_MAX_SRVS; ++i )
	{
		if ( !bindSrv( dispatch.m_Srv[i], i ) )
		{
			WarnComputeOnce( name, "SRV resource could not be bound" );
			return false;
		}
	}
	for ( UINT i = 0; i < SHADERAPIDX12_COMPUTE_MAX_UAVS; ++i )
	{
		if ( !bindUav( dispatch.m_Uav[i], i ) )
		{
			WarnComputeOnce( name, "UAV resource could not be bound" );
			return false;
		}
	}
	char breadcrumb[96];
	if ( m_pDevice->GpuBreadcrumbsEnabled() )
		V_snprintf( breadcrumb, sizeof( breadcrumb ), "compute %s %dx%dx%d", name, dispatch.m_nGroupsX, dispatch.m_nGroupsY, dispatch.m_nGroupsZ );
	const uint32_t nBreadcrumb = m_pDevice->GpuBreadcrumbsEnabled() ? m_pDevice->GpuBreadcrumbBegin( breadcrumb ) : 0;
	list->ExternalCommand( &ComputeReplayThunk, payload, false ); // list commands only: any replay lane
	m_pDevice->GpuBreadcrumbEnd( nBreadcrumb );
	m_Pipeline.InvalidateGraphicsBindings();
	for ( int i = 0; i < retainedCount; ++i )
		m_pDevice->RetainResource( retained[i] );
	if ( payload.restoreSceneDepth )
		m_pDevice->SetSceneStatesAfterExternal( m_pDevice->SceneColorState(), D3D12_RESOURCE_STATE_DEPTH_WRITE );
	return true;
}
} // namespace shaderapidx12
