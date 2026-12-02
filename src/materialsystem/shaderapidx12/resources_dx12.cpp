//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 shader, vertex, index buffers and meshes backed by CPU byte storage.
//
//=============================================================================//

#include "resources_dx12.h"
#include "shaderdevice_dx12.h"
#include "shaderapi_dx12.h"
#include "render_alloc_stats_dx12.h"
#include "materialsystem/mod_impl/mod_dx12_host.h"
#include "../materialsystem_global.h"
#include "tier1/convar.h"
#include "shaderapi/ishaderutil.h"
#include "tier0/dbg.h"
#include "tier0/threadtools.h"
#include "tier1/callqueue.h"
#include <algorithm>
#include <atomic>
#include <new>
#include <vector>
#include <windows.h>

namespace shaderapidx12
{
static std::atomic<uint64_t> s_NextGeometryIdentity{ 1 };

// The filesystem worker owns its CPU color mesh until publication. Only main can produce queue work.
static IShaderUtil *GeometryProducerHost()
{
	return ThreadInMainThread() && g_pShaderDeviceMgrDX12 ? g_pShaderDeviceMgrDX12->HostShaderUtil() : nullptr;
}

void CGeometryTransactionDX12::Begin()
{
	Assert( !m_Host );
	auto *host = GeometryProducerHost();
	if ( host && !host->IsRenderThreadSafe() )
	{
		m_Host = g_pShaderDeviceMgrDX12->OwnedMaterialHost();
		m_Host->BeginMaterialTransaction();
	}
}

void CGeometryTransactionDX12::End()
{
	if ( auto *host = m_Host )
	{
		m_Host = nullptr;
		host->EndMaterialTransaction();
	}
}

void CVertexBufferDX12::SetBorrowed( VertexFormat_t format, const void *data, int count )
{
	Assert( m_bDynamic && !m_Bytes.Base() );
	if ( data == m_Borrowed && format == m_Format && count == m_nWritten )
		return;
	if ( format != m_Format )
	{
		m_Format = format;
		m_Layout = ComputeVertexLayoutDX12( format );
		m_nStride = m_Layout.stride;
		m_nSwapLayoutStride = 0;
	}
	m_Borrowed = static_cast<const unsigned char *>( data );
	m_nVertexCount = m_nWritten = count;
	m_nByteSize = static_cast<size_t>( count ) * m_nStride;
	MarkModified();
}

void CIndexBufferDX12::SetBorrowed( MaterialIndexFormat_t format, const void *data, int count )
{
	Assert( m_bDynamic && !m_Bytes.Base() );
	if ( data == m_Borrowed && format == m_Format && count == m_nWritten )
		return;
	m_Format = format;
	m_nIndexSize = format == MATERIAL_INDEX_FORMAT_32BIT ? 4u : 2u;
	m_Borrowed = static_cast<const unsigned char *>( data );
	m_nIndexCount = m_nWritten = count;
	m_nByteSize = static_cast<size_t>( count ) * m_nIndexSize;
	MarkModified();
}

namespace
{
struct ResourceMemoryEntryDX12
{
	ID3D12Device *device = nullptr; // identity only; never dereferenced by the registry
	D3D12_RESOURCE_DESC desc{};
	D3D12_RESOURCE_ALLOCATION_INFO allocation{};
	CUtlString category, name;
	uint64_t identity = 0;
	bool placed = false;
};

class CResourceMemorySentinelDX12;
// Native locks have no destructors: late resource releases during module teardown remain safe.
static SRWLOCK s_ResourceMemoryMutex = SRWLOCK_INIT;
static SRWLOCK s_ResourceRegistrationMutex = SRWLOCK_INIT;
static CResourceMemorySentinelDX12 *s_pResourceMemoryHead = nullptr;
static uint64_t s_nNextResourceMemoryIdentity = 1; // registration mutex
static const GUID kResourceMemorySentinelDX12 = { 0x57687b67, 0x7fa9, 0x4b8b, { 0x9b, 0xac, 0x81, 0x35, 0x2f, 0x0d, 0x94, 0xf8 } };

class CResourceMemorySentinelDX12 final : public IUnknown
{
public:
	HRESULT STDMETHODCALLTYPE QueryInterface( REFIID iid, void **out ) override
	{
		if ( !out )
			return E_POINTER;
		*out = nullptr;
		if ( iid != __uuidof( IUnknown ) )
			return E_NOINTERFACE;
		*out = static_cast<IUnknown *>( this );
		AddRef();
		return S_OK;
	}

	ULONG STDMETHODCALLTYPE AddRef() override { return m_nReferences.fetch_add( 1, std::memory_order_relaxed ) + 1; }

	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = m_nReferences.fetch_sub( 1, std::memory_order_acq_rel ) - 1;
		if ( !remaining )
			delete this;
		return remaining;
	}

	void Register()
	{
		AcquireSRWLockExclusive( &s_ResourceMemoryMutex );
		next = s_pResourceMemoryHead;
		if ( next )
			next->previous = this;
		s_pResourceMemoryHead = this;
		m_bRegistered = true;
		ReleaseSRWLockExclusive( &s_ResourceMemoryMutex );
	}

	ResourceMemoryEntryDX12 entry;
	CResourceMemorySentinelDX12 *previous = nullptr, *next = nullptr;

private:
	~CResourceMemorySentinelDX12()
	{
		if ( !m_bRegistered )
			return;
		AcquireSRWLockExclusive( &s_ResourceMemoryMutex );
		if ( previous )
			previous->next = next;
		else
			s_pResourceMemoryHead = next;
		if ( next )
			next->previous = previous;
		ReleaseSRWLockExclusive( &s_ResourceMemoryMutex );
	}

	std::atomic<ULONG> m_nReferences{ 1 };
	bool m_bRegistered = false;
};

static bool IsMemoryTextureDX12( const D3D12_RESOURCE_DESC &desc )
{
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D || desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
}

static const char *MemoryDimensionNameDX12( D3D12_RESOURCE_DIMENSION dimension )
{
	switch ( dimension )
	{
	case D3D12_RESOURCE_DIMENSION_BUFFER: return "buffer";
	case D3D12_RESOURCE_DIMENSION_TEXTURE1D: return "texture1D";
	case D3D12_RESOURCE_DIMENSION_TEXTURE2D: return "texture2D";
	case D3D12_RESOURCE_DIMENSION_TEXTURE3D: return "texture3D";
	default: return "unknown";
	}
}

static const char *MemoryFormatNameDX12( DXGI_FORMAT format )
{
	switch ( format )
	{
	case DXGI_FORMAT_UNKNOWN: return "UNKNOWN";
	case DXGI_FORMAT_R32G32B32A32_FLOAT: return "R32G32B32A32_FLOAT";
	case DXGI_FORMAT_R32G32B32_FLOAT: return "R32G32B32_FLOAT";
	case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
	case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
	case DXGI_FORMAT_R32G32_FLOAT: return "R32G32_FLOAT";
	case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
	case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
	case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "R8G8B8A8_TYPELESS";
	case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
	case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
	case DXGI_FORMAT_R16G16_UNORM: return "R16G16_UNORM";
	case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
	case DXGI_FORMAT_D32_FLOAT: return "D32_FLOAT";
	case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
	case DXGI_FORMAT_R32_UINT: return "R32_UINT";
	case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TYPELESS";
	case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return "R24_UNORM_X8_TYPELESS";
	case DXGI_FORMAT_R8G8_UNORM: return "R8G8_UNORM";
	case DXGI_FORMAT_R16_FLOAT: return "R16_FLOAT";
	case DXGI_FORMAT_R16_UNORM: return "R16_UNORM";
	case DXGI_FORMAT_R8_UNORM: return "R8_UNORM";
	case DXGI_FORMAT_A8_UNORM: return "A8_UNORM";
	case DXGI_FORMAT_BC1_TYPELESS: return "BC1_TYPELESS";
	case DXGI_FORMAT_BC1_UNORM: return "BC1_UNORM";
	case DXGI_FORMAT_BC1_UNORM_SRGB: return "BC1_UNORM_SRGB";
	case DXGI_FORMAT_BC2_TYPELESS: return "BC2_TYPELESS";
	case DXGI_FORMAT_BC2_UNORM: return "BC2_UNORM";
	case DXGI_FORMAT_BC2_UNORM_SRGB: return "BC2_UNORM_SRGB";
	case DXGI_FORMAT_BC3_TYPELESS: return "BC3_TYPELESS";
	case DXGI_FORMAT_BC3_UNORM: return "BC3_UNORM";
	case DXGI_FORMAT_BC3_UNORM_SRGB: return "BC3_UNORM_SRGB";
	case DXGI_FORMAT_BC4_UNORM: return "BC4_UNORM";
	case DXGI_FORMAT_BC5_UNORM: return "BC5_UNORM";
	case DXGI_FORMAT_B5G6R5_UNORM: return "B5G6R5_UNORM";
	case DXGI_FORMAT_B5G5R5A1_UNORM: return "B5G5R5A1_UNORM";
	case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
	case DXGI_FORMAT_B8G8R8X8_UNORM: return "B8G8R8X8_UNORM";
	case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "B8G8R8A8_TYPELESS";
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
	case DXGI_FORMAT_B8G8R8X8_TYPELESS: return "B8G8R8X8_TYPELESS";
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return "B8G8R8X8_UNORM_SRGB";
	case DXGI_FORMAT_BC6H_UF16: return "BC6H_UF16";
	case DXGI_FORMAT_BC7_UNORM: return "BC7_UNORM";
	case DXGI_FORMAT_BC7_UNORM_SRGB: return "BC7_UNORM_SRGB";
	default: return "DXGI_FORMAT"; // numeric value is always printed alongside the name
	}
}
} // namespace

void TrackResourceMemoryDX12( ID3D12Device *device, ID3D12Resource *resource, const char *category, const char *name, bool placed )
{
	if ( !device || !resource )
		return;
	// Serialize attachment separately: SetPrivateDataInterface can release an old sentinel, whose
	// destructor takes the registry lock. The registry never calls COM methods while locked.
	AcquireSRWLockExclusive( &s_ResourceRegistrationMutex );
	IUnknown *existing = nullptr;
	UINT size = sizeof( existing );
	if ( SUCCEEDED( resource->GetPrivateData( kResourceMemorySentinelDX12, &size, &existing ) ) && existing )
	{
		existing->Release();
		ReleaseSRWLockExclusive( &s_ResourceRegistrationMutex );
		return;
	}
	CResourceMemorySentinelDX12 *sentinel = new ( std::nothrow ) CResourceMemorySentinelDX12;
	if ( !sentinel )
	{
		ReleaseSRWLockExclusive( &s_ResourceRegistrationMutex );
		Warning( "ShaderAPIDX12 memory: could not allocate lifetime sentinel\n" );
		return;
	}
	ResourceMemoryEntryDX12 &entry = sentinel->entry;
	entry.device = device;
	entry.desc = resource->GetDesc();
	entry.allocation = device->GetResourceAllocationInfo( 0, 1, &entry.desc );
	const char *trackedCategory = category && *category ? category : "other";
	entry.placed = placed;
	entry.identity = s_nNextResourceMemoryIdentity++;
	D3D12_HEAP_PROPERTIES heap{};
	D3D12_HEAP_FLAGS flags{};
	if ( SUCCEEDED( resource->GetHeapProperties( &heap, &flags ) ) )
	{
		if ( heap.Type == D3D12_HEAP_TYPE_UPLOAD )
			trackedCategory = "upload pages";
		else if ( heap.Type == D3D12_HEAP_TYPE_READBACK )
			trackedCategory = "readback";
	}
	entry.category = trackedCategory;
	if ( name && *name )
		entry.name = name;
	else
		entry.name.Format( "unnamed %s #%llu", entry.category.Get(), static_cast<unsigned long long>( entry.identity ) );
	const HRESULT hr = resource->SetPrivateDataInterface( kResourceMemorySentinelDX12, sentinel );
	if ( SUCCEEDED( hr ) )
		sentinel->Register();
	// Only the resource's private-data reference remains. There is deliberately no resource AddRef.
	sentinel->Release();
	ReleaseSRWLockExclusive( &s_ResourceRegistrationMutex );
	if ( FAILED( hr ) )
		Warning( "ShaderAPIDX12 memory: attaching lifetime sentinel failed (0x%08x)\n", static_cast<unsigned>( hr ) );
}

// Residency priority. Over the OS video memory budget, Windows moves allocations of this process to system memory
// (the GPU then reads them over PCIe) and keeps the higher-priority ones in video memory. Every allocation stays
// movable; render, depth and UAV targets, written every frame, are HIGH so that sampled textures and buffers
// (NORMAL, the default) leave video memory first. Raising the high-resolution lightmap pages as well was measured
// (zc1_m1, 1080p, 2 GB card): 6 ms per frame faster 130 MiB over the budget, 60 ms slower 540 MiB over it, where
// every other sampled texture and the vertex buffers then leave instead.
static void SetResidencyPriorityDX12( ID3D12Device *device, const D3D12_HEAP_PROPERTIES *heap, const D3D12_RESOURCE_DESC *desc, ID3D12Resource *resource )
{
	const D3D12_RESOURCE_FLAGS written = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if ( !heap || heap->Type != D3D12_HEAP_TYPE_DEFAULT || !desc || !( desc->Flags & written ) )
		return;
	Microsoft::WRL::ComPtr<ID3D12Device1> device1;
	if ( FAILED( device->QueryInterface( IID_PPV_ARGS( &device1 ) ) ) )
		return;
	ID3D12Pageable *pageable = resource;
	const D3D12_RESIDENCY_PRIORITY priority = D3D12_RESIDENCY_PRIORITY_HIGH;
	device1->SetResidencyPriority( 1, &pageable, &priority );
}

HRESULT CreateCommittedResourceDX12( ID3D12Device *device, const D3D12_HEAP_PROPERTIES *heap, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear, REFIID iid, void **out, const char *category, const char *name )
{
	const HRESULT hr = device->CreateCommittedResource( heap, flags, desc, state, clear, iid, out );
	if ( SUCCEEDED( hr ) && out && *out )
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		if ( SUCCEEDED( static_cast<IUnknown *>( *out )->QueryInterface( IID_PPV_ARGS( &resource ) ) ) )
		{
			TrackResourceMemoryDX12( device, resource.Get(), category, name );
			SetResidencyPriorityDX12( device, heap, desc, resource.Get() );
		}
	}
	return hr;
}

D3D12_RESOURCE_BARRIER ResourceSegmentUseDX12::SplitTo( D3D12_RESOURCE_STATES nextEntry ) const
{
	Assert( !readOnly && exit != nextEntry );
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
	barrier.Transition = { resource, subresource, exit, nextEntry };
	return barrier;
}

bool CResourceStateRefDX12::MakeTransition( D3D12_RESOURCE_STATES next, D3D12_RESOURCE_BARRIER &barrier ) const
{
	if ( m_State == next )
		return false;
	barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = { m_Resource, m_Subresource, m_State, next };
	m_State = next;
	return true;
}

bool CResourceStateRefDX12::Transition( CCommandRecorderDX12 &list, D3D12_RESOURCE_STATES next ) const
{
	D3D12_RESOURCE_BARRIER barrier;
	if ( !MakeTransition( next, barrier ) )
		return false;
	list.ResourceBarrier( 1, &barrier );
	return true;
}

ResourceSegmentUseDX12 CResourceStateRefDX12::DeclareSegment( D3D12_RESOURCE_STATES entry,
	D3D12_RESOURCE_STATES exit, bool readOnly ) const
{
	Assert( !readOnly || entry == exit );
	return { m_Resource, m_Subresource, entry, exit, readOnly };
}

void CResourceStateRefDX12::EnterSegment( CCommandRecorderDX12 &ordered, const ResourceSegmentUseDX12 &use ) const
{
	Assert( use.resource == m_Resource && use.subresource == m_Subresource );
	if ( use.readOnly )
		Assert( m_State == use.entry );
	else
		Transition( ordered, use.entry );
}

void CResourceStateRefDX12::CommitSegmentExit( const ResourceSegmentUseDX12 &use ) const
{
	Assert( use.resource == m_Resource && use.subresource == m_Subresource && m_State == use.entry );
	if ( !use.readOnly )
		m_State = use.exit;
}

D3D12_RESOURCE_BARRIER CResourceStateRefDX12::EndSplit( const D3D12_RESOURCE_BARRIER &begin ) const
{
	Assert( begin.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
		begin.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY && begin.Transition.pResource == m_Resource &&
		begin.Transition.Subresource == m_Subresource && begin.Transition.StateBefore == m_State );
	auto end = begin;
	end.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
	m_State = end.Transition.StateAfter;
	return end;
}


namespace
{
struct CComputeBufferDX12 final : IComputeBuffer
{
	int AddRef() override { return ++refs; }
	int Release() override
	{
		const int count = --refs;
		if ( !count )
			delete this;
		return count;
	}
	CInterlockedInt refs{ 1 };
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	uint32 stride = 0, elements = 0;
	bool allowUAV = false;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON; // recording owner
	uint64 fence = 0;
	CUtlVector<uint8> uploadBytes;
	uint32 written = 0;
	ID3D12Resource *upload = nullptr;
	uint64 uploadOffset = 0;
};
}

IComputeBuffer *CShaderAPIDX12::CreateComputeBuffer( uint64 byteSize, uint32 stride, bool allowUAV,
	const void *initialBytes )
{
	const uint32 elementBytes = stride ? stride : 4;
	if ( !m_pDevice || !m_pDevice->IsRecordingOwner() || !m_pDevice->CommandList() ||
		!byteSize || elementBytes % 4 || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
		byteSize % elementBytes || byteSize / elementBytes > UINT_MAX )
		return nullptr;
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = byteSize;
	desc.Height = 1;
	desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if ( allowUAV )
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	if ( FAILED( CreateCommittedResourceDX12( m_pDevice->NativeDevice(), &heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS( &resource ), "compute buffers", nullptr ) ) )
		return nullptr;
	const uint64 fence = m_pDevice->NextFenceValue();
	if ( initialBytes )
	{
		ID3D12Resource *upload = nullptr;
		size_t offset = 0;
		unsigned char *mapped = nullptr;
		if ( !m_Pipeline.ReserveTextureUpload( byteSize, fence, &upload, offset, &mapped ) )
			return nullptr;
		memcpy( mapped, initialBytes, byteSize );
		// COPY_DEST promotion is tracked for subsequent commands on this submission.
		m_pDevice->CommandList()->CopyBufferRegion( resource.Get(), 0, upload, offset, byteSize );
		m_pDevice->RetainResource( resource.Get() );
	}
	auto *buffer = new CComputeBufferDX12;
	buffer->resource = std::move( resource );
	buffer->stride = stride;
	buffer->elements = static_cast<uint32>( byteSize / elementBytes );
	buffer->allowUAV = allowUAV;
	buffer->fence = fence;
	buffer->state = initialBytes ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
	return buffer;
}

IComputeBuffer *CShaderAPIDX12::CreateUploadBuffer( uint32 capacity, uint32 stride )
{
	if ( !capacity || !stride || ( stride % 4 ) || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
		uint64( capacity ) * stride > INT_MAX - 256 )
		return nullptr;
	auto *buffer = new CComputeBufferDX12;
	buffer->stride = stride;
	buffer->elements = capacity;
	buffer->uploadBytes.SetCount( static_cast<int>( capacity * stride ) );
	buffer->state = D3D12_RESOURCE_STATE_GENERIC_READ;
	return buffer;
}

void CShaderAPIDX12::UpdateUploadBuffer( IComputeBuffer *handle, const void *data, uint32 count )
{
	auto &buffer = *static_cast<CComputeBufferDX12 *>( handle );
	Assert( !buffer.uploadBytes.IsEmpty() && count <= buffer.elements && data );
	struct Command final : CFunctor
	{
		Command( CShaderAPIDX12 &api, CComputeBufferDX12 &buffer, uint32 count )
			: api( api ), buffer( buffer ), count( count ) { buffer.AddRef(); }
		~Command() { buffer.Release(); }
		int AddRef() override { return ++refs; }
		int Release() override
		{
			const int remaining = --refs;
			if ( !remaining ) this->~Command();
			return remaining;
		}
		static void Apply( CShaderAPIDX12 &api, CComputeBufferDX12 &buffer, uint32 count, const void *data )
		{
			memcpy( buffer.uploadBytes.Base(), data, size_t( count ) * buffer.stride );
			buffer.written = count;
			buffer.fence = 0;
			api.SceneInputsChanged();
		}
		void operator()() override { Apply( api, buffer, count, this + 1 ); }

		CShaderAPIDX12 &api;
		CComputeBufferDX12 &buffer;
		uint32 count;
		CInterlockedInt refs{ 1 };
	};

	CMatRenderContextPtr context( g_pMaterialSystem );
	context->Flush( false );
	if ( ICallQueue *queue = context->GetCallQueue() )
	{
		const uint32 bytes = count * buffer.stride;
		void *storage = context->LockRenderData( static_cast<int>( sizeof( Command ) + bytes ) );
		if ( !storage ) Error( "Scene buffer render-data pool exhausted\n" );
		auto *command = new ( storage ) Command( *this, buffer, count );
		memcpy( command + 1, data, bytes );
		queue->QueueFunctor( command );
		command->Release();
		context->UnlockRenderData( storage );
	}
	else
		Command::Apply( *this, buffer, count, data );
}

bool CShaderAPIDX12::ResolveComputeBuffer( const ComputeBufferView &view, bool writable, ResolvedComputeViewDX12 &out )
{
	auto *buffer = static_cast<CComputeBufferDX12 *>( view.buffer );
	if ( !buffer || !view.elementCount || view.firstElement >= buffer->elements ||
		view.elementCount > buffer->elements - view.firstElement || ( writable && !buffer->allowUAV ) )
		return false;
	out = {};
	out.resource = buffer->resource.Get();
	out.states = &buffer->state;
	out.bufferFence = &buffer->fence;
	out.wholeResource = true;
	uint64 firstElement = view.firstElement;
	if ( !buffer->uploadBytes.IsEmpty() )
	{
		if ( view.firstElement + view.elementCount > buffer->written )
			return false;
		const uint64 fence = m_pDevice->NextFenceValue();
		if ( buffer->fence != fence )
		{
			if ( !m_Pipeline.UploadStructured( buffer->uploadBytes.Base(), size_t( buffer->written ) * buffer->stride,
				buffer->stride, fence, &buffer->upload, &buffer->uploadOffset ) )
				return false;
			buffer->fence = fence;
		}
		out.resource = buffer->upload;
		out.bufferFence = nullptr; // upload heaps do not decay or transition
		firstElement += buffer->uploadOffset / buffer->stride;
	}
	const DXGI_FORMAT format = buffer->stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
	if ( writable )
	{
		out.uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		out.uav.Format = format;
		out.uav.Buffer = { view.firstElement, view.elementCount, buffer->stride, 0,
			buffer->stride ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW };
	}
	else
	{
		out.srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		out.srv.Format = format;
		out.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		out.srv.Buffer = { firstElement, view.elementCount, buffer->stride,
			buffer->stride ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW };
	}
	return true;
}

void PrintResourceMemoryReportDX12( ID3D12Device *device, bool detailed )
{
	CUtlVector<ResourceMemoryEntryDX12> snapshot;
	AcquireSRWLockShared( &s_ResourceMemoryMutex );
	int count = 0;
	for ( CResourceMemorySentinelDX12 *p = s_pResourceMemoryHead; p; p = p->next )
		if ( p->entry.device == device )
			++count;
	snapshot.EnsureCapacity( count );
	for ( CResourceMemorySentinelDX12 *p = s_pResourceMemoryHead; p; p = p->next )
		if ( p->entry.device == device )
			snapshot.AddToTail( p->entry );
	ReleaseSRWLockShared( &s_ResourceMemoryMutex );
	// All strings/descriptions/allocation info are now owned by the snapshot; resources can die
	// concurrently with printing, and console callbacks never run while the registry is locked.
	uint64_t committedBytes = 0, placedBytes = 0;
	unsigned committedCount = 0, placedCount = 0;
	for ( const ResourceMemoryEntryDX12 &entry : snapshot )
	{
		if ( entry.placed )
		{
			placedBytes += entry.allocation.SizeInBytes;
			++placedCount;
		}
		else
		{
			committedBytes += entry.allocation.SizeInBytes;
			++committedCount;
		}
	}
	const double mib = 1024.0 * 1024.0;
	Msg( "ShaderAPIDX12 memory report: live tracked resources (includes fence-retired allocations)\n" );
	Msg( "  committed: %u resources, %llu bytes (%.3f MiB); placed: %u resources, %llu allocation bytes (%.3f MiB)\n",
	    committedCount, static_cast<unsigned long long>( committedBytes ), committedBytes / mib,
	    placedCount, static_cast<unsigned long long>( placedBytes ), placedBytes / mib );
	Msg( "  Sizes are GetResourceAllocationInfo, not texel estimates. Placed allocation sums can overlap/share heaps and are NOT additive heap usage.\n" );
	Msg( "  Tracked allocations are not residency: swap chains, driver/descriptor/query storage and external provider allocations may be untracked; use DXGI usage/budget below for the process.\n" );
	if ( snapshot.Count() )
		std::sort( snapshot.Base(), snapshot.Base() + snapshot.Count(), []( const ResourceMemoryEntryDX12 &a, const ResourceMemoryEntryDX12 &b )
		{
			const int categoryOrder = V_strcmp( a.category.Get(), b.category.Get() );
			if ( categoryOrder )
				return categoryOrder < 0;
			if ( a.allocation.SizeInBytes != b.allocation.SizeInBytes )
				return a.allocation.SizeInBytes > b.allocation.SizeInBytes;
			return a.identity < b.identity;
		} );
	for ( int first = 0; first < snapshot.Count(); )
	{
		int end = first;
		uint64_t committed = 0, placed = 0;
		while ( end < snapshot.Count() && snapshot[end].category == snapshot[first].category )
		{
			const ResourceMemoryEntryDX12 &entry = snapshot[end++];
			( entry.placed ? placed : committed ) += entry.allocation.SizeInBytes;
		}
		Msg( "  category %s: %d resources, committed %llu bytes (%.3f MiB), placed %llu bytes (%.3f MiB)\n",
		    snapshot[first].category.Get(), end - first, static_cast<unsigned long long>( committed ), committed / mib,
		    static_cast<unsigned long long>( placed ), placed / mib );
		for ( int i = first; detailed && i < end; ++i )
		{
			const ResourceMemoryEntryDX12 &entry = snapshot[i];
			const D3D12_RESOURCE_DESC &desc = entry.desc;
			Msg( "    #%llu \"%s\": %s %llu bytes (%.3f MiB), %s %llux%ux%u, mips %u, samples %u, format %s(%u), alignment %llu\n",
			    static_cast<unsigned long long>( entry.identity ), entry.name.Get(), entry.placed ? "placed" : "committed",
			    static_cast<unsigned long long>( entry.allocation.SizeInBytes ), entry.allocation.SizeInBytes / mib,
			    MemoryDimensionNameDX12( desc.Dimension ), static_cast<unsigned long long>( desc.Width ), desc.Height, static_cast<unsigned>( desc.DepthOrArraySize ),
			    static_cast<unsigned>( desc.MipLevels ), desc.SampleDesc.Count, MemoryFormatNameDX12( desc.Format ), static_cast<unsigned>( desc.Format ),
			    static_cast<unsigned long long>( entry.allocation.Alignment ) );
		}
		first = end;
	}
	if ( !detailed )
		return;
	if ( snapshot.Count() )
		std::sort( snapshot.Base(), snapshot.Base() + snapshot.Count(), []( const ResourceMemoryEntryDX12 &a, const ResourceMemoryEntryDX12 &b )
		{
			const bool aTexture = IsMemoryTextureDX12( a.desc ), bTexture = IsMemoryTextureDX12( b.desc );
			return aTexture != bTexture ? aTexture : a.desc.Format < b.desc.Format;
		} );
	Msg( "  textures by DXGI format (all categories):\n" );
	for ( int first = 0; first < snapshot.Count() && IsMemoryTextureDX12( snapshot[first].desc ); )
	{
		int end = first;
		uint64_t bytes = 0;
		const DXGI_FORMAT format = snapshot[first].desc.Format;
		while ( end < snapshot.Count() && IsMemoryTextureDX12( snapshot[end].desc ) && snapshot[end].desc.Format == format )
			bytes += snapshot[end++].allocation.SizeInBytes;
		Msg( "    %s(%u): %d textures, %llu allocation bytes (%.3f MiB)\n", MemoryFormatNameDX12( format ), static_cast<unsigned>( format ), end - first, static_cast<unsigned long long>( bytes ), bytes / mib );
		first = end;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Grows the byte storage geometrically and zero-fills the new tail
//-----------------------------------------------------------------------------
static bool ResizeBytes( CUtlMemoryConservative<unsigned char> &bytes, size_t &nCurrentSize, size_t nRequestedSize )
{
	if ( nRequestedSize > nCurrentSize )
	{
		const size_t nCapacity = bytes.AllocSize();
		if ( nRequestedSize > nCapacity )
		{
			size_t nNewCapacity = nCapacity ? nCapacity : 64;
			const size_t nMaxSize = static_cast<size_t>( -1 );
			while ( nNewCapacity < nRequestedSize )
			{
				if ( nNewCapacity > nMaxSize / 2 )
				{
					nNewCapacity = nRequestedSize;
					break;
				}
				nNewCapacity *= 2;
			}
			bytes.ReAlloc( nNewCapacity );
			if ( !bytes.Base() )
				return false;
		}
		memset( bytes.Base() + nCurrentSize, 0, nRequestedSize - nCurrentSize );
	}
	nCurrentSize = nRequestedSize;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Copies the shader blob into owned storage
//-----------------------------------------------------------------------------
CShaderBufferDX12::CShaderBufferDX12( const void *pData, size_t nSize )
{
	if ( pData && nSize )
	{
		m_Bytes.ReAlloc( nSize );
		if ( !m_Bytes.Base() )
			return;
		memcpy( m_Bytes.Base(), pData, nSize );
		m_nByteSize = nSize;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Static buffers allocate their whole storage up front
//-----------------------------------------------------------------------------
CVertexBufferDX12::CVertexBufferDX12( VertexFormat_t format, int nCount, bool bDynamic )
    : m_Format( format ), m_nVertexCount( MAX( 0, nCount ) ), m_bDynamic( bDynamic )
{
	m_nIdentity = s_NextGeometryIdentity.fetch_add( 1 );
	m_Layout = ComputeVertexLayoutDX12( format );
	m_nStride = m_Layout.valid ? m_Layout.stride : 0;
	if ( !m_bDynamic && m_nStride && m_nVertexCount > 0 &&
	    !ResizeBytes( m_Bytes, m_nByteSize, static_cast<size_t>( m_nStride ) * static_cast<size_t>( m_nVertexCount ) ) )
		m_nVertexCount = 0;
}

//-----------------------------------------------------------------------------
// Purpose: Bumps the content version; zero is reserved for "never uploaded"
//-----------------------------------------------------------------------------
void CVertexBufferDX12::MarkModified()
{
	++m_nContentVersion;
	if ( !m_nContentVersion )
		m_nContentVersion = 1;
}

//-----------------------------------------------------------------------------
// Purpose: Grows the buffer to hold at least nCount vertices
//-----------------------------------------------------------------------------
bool CVertexBufferDX12::EnsureCapacity( int nCount )
{
	if ( nCount < 0 || !m_nStride || static_cast<size_t>( nCount ) > static_cast<size_t>( -1 ) / m_nStride )
		return false;
	if ( nCount <= m_nVertexCount )
		return true;
	if ( !ResizeBytes( m_Bytes, m_nByteSize, static_cast<size_t>( nCount ) * m_nStride ) )
		return false;
	m_nVertexCount = nCount;
	MarkModified();
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Reinterprets the buffer with a new vertex format
//-----------------------------------------------------------------------------
void CVertexBufferDX12::BeginCastBuffer( VertexFormat_t format )
{
	m_Format = format;
	m_Layout = ComputeVertexLayoutDX12( format );
	m_nStride = m_Layout.valid ? m_Layout.stride : 0;
	m_nWritten = 0;
	m_nByteSize = 0;
	if ( !m_bDynamic && m_nStride && m_nVertexCount > 0 &&
	    !ResizeBytes( m_Bytes, m_nByteSize, static_cast<size_t>( m_nStride ) * static_cast<size_t>( m_nVertexCount ) ) )
		m_nVertexCount = 0;
	MarkModified();
}

void CVertexBufferDX12::EndCastBuffer()
{
}

int CVertexBufferDX12::GetRoomRemaining() const
{
	return MAX( 0, m_nVertexCount - m_nWritten );
}

//-----------------------------------------------------------------------------
// Purpose: Dynamic-style lock: append after the written range or restart at 0
//-----------------------------------------------------------------------------
bool CVertexBufferDX12::Lock( int nVertexCount, bool bAppend, VertexDesc_t &desc )
{
	if ( nVertexCount < 0 || nVertexCount > ( bAppend ? GetRoomRemaining() : m_nVertexCount ) )
		return false;
	if ( !m_bDynamic )
		m_Transaction.Begin();
	const int nFirst = bAppend ? m_nWritten : 0;
	if ( !bAppend )
		m_nWritten = 0;
	const bool locked = LockRange( nFirst, nVertexCount, desc );
	if ( !locked )
		m_Transaction.End();
	return locked;
}

//-----------------------------------------------------------------------------
// Purpose: Static-mesh lock; always starts at vertex 0
//-----------------------------------------------------------------------------
bool CVertexBufferDX12::LockStatic( int nVertexCount, VertexDesc_t &desc )
{
	m_nStaticLockCount = 0;
	if ( m_bDynamic || nVertexCount < 0 || nVertexCount > m_nVertexCount || !LockRange( 0, nVertexCount, desc ) )
		return false;
	m_nStaticLockCount = nVertexCount;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Fills desc for vertices [nFirst, nFirst + nVertexCount)
//-----------------------------------------------------------------------------
bool CVertexBufferDX12::LockRange( int nFirst, int nVertexCount, VertexDesc_t &desc )
{
	const size_t nFirstSize = static_cast<size_t>( nFirst );
	const size_t nCountSize = static_cast<size_t>( nVertexCount );
	if ( !m_nStride || nFirstSize > static_cast<size_t>( -1 ) / m_nStride || nCountSize > static_cast<size_t>( -1 ) / m_nStride - nFirstSize )
		return false;
	const size_t nRequired = ( nFirstSize + nCountSize ) * m_nStride;
	if ( ( m_bDynamic && m_nByteSize < nRequired && !ResizeBytes( m_Bytes, m_nByteSize, nRequired ) ) ||
	    ( !m_bDynamic && m_nByteSize < nRequired ) )
		return false;
	unsigned char *pData = m_nByteSize ? m_Bytes.Base() + nFirstSize * m_nStride : nullptr;
	VertexLayoutDX12 layout = ComputeVertexLayoutDX12( m_Format, pData, &desc );
	if ( !layout.valid )
		return false;
	desc.m_nFirstVertex = nFirst;
	desc.m_nOffset = static_cast<unsigned int>( nFirstSize * m_nStride );
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Extends the written range past the locked vertices
//-----------------------------------------------------------------------------
void CVertexBufferDX12::Unlock( int nVertexCount, VertexDesc_t &desc )
{
	if ( nVertexCount > 0 )
	{
		m_nWritten = MIN( m_nVertexCount, MAX( m_nWritten, static_cast<int>( desc.m_nFirstVertex ) ) + nVertexCount );
		MarkModified();
	}
	m_Transaction.End();
}

//-----------------------------------------------------------------------------
// Purpose: A static unlock defines the whole locked range
//-----------------------------------------------------------------------------
void CVertexBufferDX12::UnlockStatic()
{
	if ( m_nStaticLockCount > 0 )
	{
		m_nWritten = MAX( m_nWritten, MIN( m_nVertexCount, m_nStaticLockCount ) );
		MarkModified();
	}
	m_nStaticLockCount = 0;
}

//-----------------------------------------------------------------------------
// Purpose: Debug output and validation
//-----------------------------------------------------------------------------
void CVertexBufferDX12::Spew( int nVertexCount, const VertexDesc_t &desc )
{
	Msg( "ShaderAPIDX12: vertex buffer %d vertices, stride %u, offset %u\n", nVertexCount, m_nStride, desc.m_nOffset );
}

void CVertexBufferDX12::ValidateData( int nVertexCount, const VertexDesc_t &desc )
{
	if ( nVertexCount < 0 || nVertexCount > m_nVertexCount || desc.m_ActualVertexSize != static_cast<int>( m_nStride ) )
		Warning( "ShaderAPIDX12: invalid vertex buffer range or stride\n" );
}

//-----------------------------------------------------------------------------
// Purpose: Static buffers allocate their whole storage up front
//-----------------------------------------------------------------------------
CIndexBufferDX12::CIndexBufferDX12( MaterialIndexFormat_t format, int nCount, bool bDynamic )
    : m_Format( format ), m_nIndexCount( MAX( 0, nCount ) ), m_bDynamic( bDynamic )
{
	m_nIdentity = s_NextGeometryIdentity.fetch_add( 1 );
	m_nIndexSize = format == MATERIAL_INDEX_FORMAT_32BIT ? 4u : 2u;
	if ( !m_bDynamic && !ResizeBytes( m_Bytes, m_nByteSize, static_cast<size_t>( m_nIndexSize ) * static_cast<size_t>( m_nIndexCount ) ) )
		m_nIndexCount = 0;
}

//-----------------------------------------------------------------------------
// Purpose: Grows the buffer to hold at least nCount indices
//-----------------------------------------------------------------------------
bool CIndexBufferDX12::EnsureCapacity( int nCount )
{
	if ( nCount < 0 || static_cast<size_t>( nCount ) > static_cast<size_t>( -1 ) / m_nIndexSize )
		return false;
	if ( nCount <= m_nIndexCount )
		return true;
	if ( !ResizeBytes( m_Bytes, m_nByteSize, static_cast<size_t>( nCount ) * m_nIndexSize ) )
		return false;
	m_nIndexCount = nCount;
	MarkModified();
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Bumps the content version; zero is reserved for "never uploaded"
//-----------------------------------------------------------------------------
void CIndexBufferDX12::MarkModified()
{
	++m_nContentVersion;
	if ( !m_nContentVersion )
		m_nContentVersion = 1;
}

//-----------------------------------------------------------------------------
// Purpose: Reinterprets the buffer with a new index format
//-----------------------------------------------------------------------------
void CIndexBufferDX12::BeginCastBuffer( MaterialIndexFormat_t format )
{
	m_Format = format;
	m_nIndexSize = format == MATERIAL_INDEX_FORMAT_32BIT ? 4u : 2u;
	m_nWritten = 0;
	m_nByteSize = 0;
	if ( !m_bDynamic && !ResizeBytes( m_Bytes, m_nByteSize, static_cast<size_t>( m_nIndexSize ) * static_cast<size_t>( m_nIndexCount ) ) )
		m_nIndexCount = 0;
	MarkModified();
}

void CIndexBufferDX12::EndCastBuffer()
{
}

int CIndexBufferDX12::GetRoomRemaining() const
{
	return MAX( 0, m_nIndexCount - m_nWritten );
}

//-----------------------------------------------------------------------------
// Purpose: Dynamic-style lock: append after the written range or restart at 0
//-----------------------------------------------------------------------------
bool CIndexBufferDX12::Lock( int nMaxIndexCount, bool bAppend, IndexDesc_t &desc )
{
	if ( nMaxIndexCount < 0 || nMaxIndexCount > ( bAppend ? GetRoomRemaining() : m_nIndexCount ) )
		return false;
	const int nFirst = bAppend ? m_nWritten : 0;
	const size_t nFirstSize = static_cast<size_t>( nFirst );
	const size_t nCountSize = static_cast<size_t>( nMaxIndexCount );
	if ( nFirstSize > static_cast<size_t>( -1 ) / m_nIndexSize || nCountSize > static_cast<size_t>( -1 ) / m_nIndexSize - nFirstSize )
		return false;
	const size_t nRequired = ( nFirstSize + nCountSize ) * m_nIndexSize;
	if ( ( m_bDynamic && m_nByteSize < nRequired && !ResizeBytes( m_Bytes, m_nByteSize, nRequired ) ) ||
	    ( !m_bDynamic && m_nByteSize < nRequired ) )
		return false;
	if ( !m_bDynamic )
		m_Transaction.Begin();
	if ( !bAppend )
		m_nWritten = 0;
	desc.m_pIndices = m_nByteSize ? reinterpret_cast<unsigned short *>( m_Bytes.Base() + nFirstSize * m_nIndexSize ) : nullptr;
	desc.m_nOffset = static_cast<unsigned int>( nFirstSize * m_nIndexSize );
	desc.m_nFirstIndex = static_cast<unsigned int>( nFirst );
	desc.m_nIndexSize = static_cast<unsigned char>( m_nIndexSize / sizeof( unsigned short ) );
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Extends the written range past the locked indices
//-----------------------------------------------------------------------------
void CIndexBufferDX12::Unlock( int nWrittenIndexCount, IndexDesc_t &desc )
{
	if ( nWrittenIndexCount > 0 )
	{
		m_nWritten = MIN( m_nIndexCount, MAX( m_nWritten, static_cast<int>( desc.m_nFirstIndex ) ) + nWrittenIndexCount );
		MarkModified();
	}
	m_Transaction.End();
}

//-----------------------------------------------------------------------------
// Purpose: Exposes an existing index range; desc is zeroed on failure
//-----------------------------------------------------------------------------
void CIndexBufferDX12::ModifyBegin( bool bReadOnly, int nFirstIndex, int nIndexCount, IndexDesc_t &desc )
{
	m_bModifyingWritable = false;
	if ( nFirstIndex < 0 || nIndexCount < 0 || nFirstIndex > m_nIndexCount || nIndexCount > m_nIndexCount - nFirstIndex )
	{
		memset( &desc, 0, sizeof( desc ) );
		return;
	}
	const size_t nFirstSize = static_cast<size_t>( nFirstIndex );
	const size_t nCountSize = static_cast<size_t>( nIndexCount );
	if ( nFirstSize > static_cast<size_t>( -1 ) / m_nIndexSize || nCountSize > static_cast<size_t>( -1 ) / m_nIndexSize - nFirstSize )
	{
		memset( &desc, 0, sizeof( desc ) );
		return;
	}
	const size_t nRequired = ( nFirstSize + nCountSize ) * m_nIndexSize;
	if ( nRequired > m_nByteSize )
	{
		if ( bReadOnly || !m_bDynamic || !ResizeBytes( m_Bytes, m_nByteSize, nRequired ) )
		{
			memset( &desc, 0, sizeof( desc ) );
			return;
		}
	}
	if ( !m_bDynamic )
		m_Transaction.Begin();
	desc.m_pIndices = m_nByteSize ? reinterpret_cast<unsigned short *>( m_Bytes.Base() + nFirstSize * m_nIndexSize ) : nullptr;
	desc.m_nOffset = static_cast<unsigned int>( nFirstSize * m_nIndexSize );
	desc.m_nFirstIndex = static_cast<unsigned int>( nFirstIndex );
	desc.m_nIndexSize = static_cast<unsigned char>( m_nIndexSize / sizeof( unsigned short ) );
	if ( !bReadOnly && nIndexCount > 0 )
	{
		m_nWritten = MAX( m_nWritten, nFirstIndex + nIndexCount );
		m_bModifyingWritable = true;
	}
}

void CIndexBufferDX12::ModifyEnd( IndexDesc_t & )
{
	if ( m_bModifyingWritable )
		MarkModified();
	m_bModifyingWritable = false;
	m_Transaction.End();
}

//-----------------------------------------------------------------------------
// Purpose: Debug output and validation
//-----------------------------------------------------------------------------
void CIndexBufferDX12::Spew( int nIndexCount, const IndexDesc_t &desc )
{
	Msg( "ShaderAPIDX12: index buffer %d indices, %u-byte elements, offset %u\n", nIndexCount, m_nIndexSize, desc.m_nOffset );
}

void CIndexBufferDX12::ValidateData( int nIndexCount, const IndexDesc_t &desc )
{
	if ( nIndexCount < 0 || nIndexCount > m_nIndexCount || desc.m_nIndexSize != m_nIndexSize / sizeof( unsigned short ) )
		Warning( "ShaderAPIDX12: invalid index buffer range or format\n" );
}

//-----------------------------------------------------------------------------
// Purpose: Constructor; draws are forwarded to the owning shader API
//-----------------------------------------------------------------------------
CMeshDX12::CMeshDX12( VertexFormat_t format, int nVertexCount, bool bDynamic, DrawCallback pfnDraw, void *pDrawContext )
    : m_Vertices( format, nVertexCount, bDynamic ), m_Indices( MATERIAL_INDEX_FORMAT_16BIT, INDEX_BUFFER_SIZE, bDynamic ), m_pfnDraw( pfnDraw ), m_pDrawContext( pDrawContext )
{
}

//-----------------------------------------------------------------------------
// Purpose: Whether pMesh is this mesh or one of its buffer overrides
//-----------------------------------------------------------------------------
bool CMeshDX12::DependsOn( const CMeshDX12 *pMesh ) const
{
	return this == pMesh || ( m_pVertexOverride && m_pVertexOverride->DependsOn( pMesh ) ) || ( m_pIndexOverride && m_pIndexOverride->DependsOn( pMesh ) );
}

//-----------------------------------------------------------------------------
// Purpose: Draws from another mesh's buffers; rejects override cycles
//-----------------------------------------------------------------------------
bool CMeshDX12::OverrideBuffers( IMesh *pVertexMesh, IMesh *pIndexMesh )
{
	CMeshDX12 *pVertex = static_cast<CMeshDX12 *>( pVertexMesh );
	CMeshDX12 *pIndex = static_cast<CMeshDX12 *>( pIndexMesh );
	if ( ( pVertex && pVertex->DependsOn( this ) ) || ( pIndex && pIndex->DependsOn( this ) ) )
		return false;
	m_pVertexOverride = pVertex;
	m_pIndexOverride = pIndex;
	return true;
}

void CMeshDX12::EndCastBuffer()
{
	m_Vertices.EndCastBuffer();
	m_Indices.EndCastBuffer();
}

bool CMeshDX12::IsDynamic() const
{
	return m_Vertices.IsDynamic() || m_Indices.IsDynamic();
}

//-----------------------------------------------------------------------------
// Purpose: Mesh state setters; the host shader util may intercept them
//-----------------------------------------------------------------------------
void CMeshDX12::SetPrimitiveType( MaterialPrimitiveType_t type )
{
	auto *host = GeometryProducerHost();
	if ( host && !host->OnSetPrimitiveType( this, type ) )
		return;
	m_Primitive = type;
}

void CMeshDX12::SetColorMesh( IMesh *pMesh, int nOffset )
{
	if ( g_pShaderDeviceMgrDX12 && g_pShaderDeviceMgrDX12->HostShaderUtil() && !g_pShaderDeviceMgrDX12->HostShaderUtil()->OnSetColorMesh( this, pMesh, nOffset ) )
		return;
	m_pColorMesh = pMesh;
	m_nColorOffset = nOffset;
}

void CMeshDX12::SetFlexMesh( IMesh *pMesh, int nOffset )
{
	if ( g_pShaderDeviceMgrDX12 && g_pShaderDeviceMgrDX12->HostShaderUtil() && !g_pShaderDeviceMgrDX12->HostShaderUtil()->OnSetFlexMesh( this, pMesh, nOffset ) )
		return;
	m_pFlexMesh = pMesh;
	m_nFlexOffset = nOffset;
}

//-----------------------------------------------------------------------------
// Purpose: Draws a range of the written indices through the draw callback
//-----------------------------------------------------------------------------
void CMeshDX12::Draw( int nFirstIndex, int nIndexCount )
{
	if ( g_pShaderDeviceMgrDX12 && g_pShaderDeviceMgrDX12->HostShaderUtil() && !g_pShaderDeviceMgrDX12->HostShaderUtil()->OnDrawMesh( this, nFirstIndex, nIndexCount ) )
		return;
	if ( nFirstIndex < 0 )
		nFirstIndex = 0;
	const int written = m_Primitive == MATERIAL_POINTS ? DrawVertices().WrittenCount() : DrawIndices().WrittenCount();
	if ( nIndexCount <= 0 )
		nIndexCount = written - nFirstIndex;
	if ( nFirstIndex >= written || nIndexCount > written - nFirstIndex )
		return;
	if ( m_pfnDraw )
		m_pfnDraw( m_pDrawContext, this, nFirstIndex, nIndexCount, nullptr, 0 );
	m_bDrawn = true;
}

static ConVar r_dx12_merge_prim_lists( "r_dx12_merge_prim_lists", "1", FCVAR_NONE,
	"The displacements of one material are drawn together: those back to back in their index buffer as one draw, and each pass of the material for all of them before the next. 0: every displacement through the whole material on its own, for comparison." );

//-----------------------------------------------------------------------------
// Purpose: Draws the valid primitive lists through the draw callback. The engine sends one list per visible
//          displacement of a material. Lists that touch in the index buffer become one range (an opaque material's
//          lists are put in index order first: the visible displacements of a group are stored back to back, whatever
//          order the engine found them in), and the ranges are drawn pass by pass, as the DX9 backend issues them:
//          a two-pass material no longer switches pipeline twice per displacement.
//-----------------------------------------------------------------------------
void CMeshDX12::Draw( CPrimList *pLists, int nLists )
{
	if ( g_pShaderDeviceMgrDX12 && g_pShaderDeviceMgrDX12->HostShaderUtil() && !g_pShaderDeviceMgrDX12->HostShaderUtil()->OnDrawMesh( this, pLists, nLists ) )
		return;
	if ( !pLists || nLists <= 0 || !m_pfnDraw )
		return;
	const COwnerRenderAllocScopeDX12 allocationScope( RenderAllocDrawDX12 );
	static thread_local std::vector<CPrimList> ranges;
	ranges.assign( pLists, pLists + nLists );
	DrawPreparedRanges( ranges.data(), nLists );
}

void CMeshDX12::DrawPreparedRanges( CPrimList *ranges, int nLists )
{
	const COwnerRenderAllocScopeDX12 allocationScope( RenderAllocDrawDX12 );
	const int written = DrawIndices().WrittenCount();
	int count = 0;
	for ( int i = 0; i < nLists; ++i )
	{
		const int first = ranges[i].m_FirstIndex, length = ranges[i].m_NumIndices;
		if ( first >= 0 && length > 0 && first <= written && length <= written - first )
			ranges[count++] = ranges[i];
	}
	m_bDrawn = true;
	if ( !count || !m_pfnDraw )
		return;
	if ( !r_dx12_merge_prim_lists.GetBool() )
	{
		for ( int i = 0; i < count; ++i )
			m_pfnDraw( m_pDrawContext, this, ranges[i].m_FirstIndex, ranges[i].m_NumIndices, nullptr, 0 );
		return;
	}
	if ( m_Primitive == MATERIAL_TRIANGLES )
	{
		if ( !( g_pShaderAPIDX12 && g_pShaderAPIDX12->DrawOrderMatters() ) )
			std::sort( ranges, ranges + count, []( const CPrimList &a, const CPrimList &b )
			    { return a.m_FirstIndex < b.m_FirstIndex; } );
		int merged = 0;
		for ( int i = 1; i < count; ++i )
		{
			if ( ranges[i].m_FirstIndex == ranges[merged].m_FirstIndex + ranges[merged].m_NumIndices )
				ranges[merged].m_NumIndices += ranges[i].m_NumIndices;
			else
				ranges[++merged] = ranges[i];
		}
		count = merged + 1;
	}
	m_pfnDraw( m_pDrawContext, this, ranges[0].m_FirstIndex, ranges[0].m_NumIndices, ranges + 1, count - 1 );
}

//-----------------------------------------------------------------------------
// Purpose: Copies vertices and rebased 16-bit indices into a mesh builder
//-----------------------------------------------------------------------------
void CMeshDX12::CopyToMeshBuilder( int nFirstVertex, int nVertexCount, int nFirstIndex, int nIndexCount, int nIndexOffset, CMeshBuilder &builder )
{
	const CVertexBufferDX12 &sourceVertices = DrawVertices();
	const CIndexBufferDX12 &sourceIndices = DrawIndices();
	if ( nFirstVertex < 0 || nVertexCount < 0 || nFirstIndex < 0 || nIndexCount < 0 || nFirstVertex > sourceVertices.WrittenCount() || nVertexCount > sourceVertices.WrittenCount() - nFirstVertex || nFirstIndex > sourceIndices.WrittenCount() || nIndexCount > sourceIndices.WrittenCount() - nFirstIndex ||
	    ( nVertexCount > 0 && ( builder.VertexSize() != static_cast<int>( sourceVertices.Stride() ) || !builder.Position() ) ) )
	{
		Warning( "ShaderAPIDX12: CopyToMeshBuilder received incompatible vertex layout or range\n" );
		return;
	}
	const unsigned char *pSource = sourceIndices.Bytes().data() + static_cast<size_t>( nFirstIndex ) * sourceIndices.IndexSize();
	for ( int i = 0; i < nIndexCount; ++i )
	{
		uint32_t nIndex = 0;
		if ( sourceIndices.IndexSize() == 2 )
		{
			uint16_t nValue;
			memcpy( &nValue, pSource + static_cast<size_t>( i ) * 2, 2 );
			nIndex = nValue;
		}
		else
			memcpy( &nIndex, pSource + static_cast<size_t>( i ) * 4, 4 );
		const int64_t nAdjusted = static_cast<int64_t>( nIndex ) + nIndexOffset;
		if ( nAdjusted < 0 || nAdjusted > UINT16_MAX )
		{
			Warning( "ShaderAPIDX12: CopyToMeshBuilder index exceeds 16-bit destination\n" );
			return;
		}
	}
	if ( nVertexCount )
	{
		memcpy( const_cast<float *>( builder.Position() ), sourceVertices.Bytes().data() + static_cast<size_t>( nFirstVertex ) * sourceVertices.Stride(), static_cast<size_t>( nVertexCount ) * sourceVertices.Stride() );
		builder.AdvanceVertices( nVertexCount );
	}
	for ( int i = 0; i < nIndexCount; ++i )
	{
		uint32_t nIndex = 0;
		if ( sourceIndices.IndexSize() == 2 )
		{
			uint16_t nValue;
			memcpy( &nValue, pSource + static_cast<size_t>( i ) * 2, 2 );
			nIndex = nValue;
		}
		else
			memcpy( &nIndex, pSource + static_cast<size_t>( i ) * 4, 4 );
		builder.Index( static_cast<unsigned short>( static_cast<int64_t>( nIndex ) + nIndexOffset ) );
		builder.AdvanceIndex();
	}
}

//-----------------------------------------------------------------------------
// Purpose: Debug output and validation forwarded to both buffers
//-----------------------------------------------------------------------------
void CMeshDX12::Spew( int nVertexCount, int nIndexCount, const MeshDesc_t &desc )
{
	m_Vertices.Spew( nVertexCount, desc );
	m_Indices.Spew( nIndexCount, desc );
}

void CMeshDX12::ValidateData( int nVertexCount, int nIndexCount, const MeshDesc_t &desc )
{
	m_Vertices.ValidateData( nVertexCount, desc );
	m_Indices.ValidateData( nIndexCount, desc );
}

//-----------------------------------------------------------------------------
// Purpose: Locks writable vertices and indices; overridden buffers lock 0
//-----------------------------------------------------------------------------
void CMeshDX12::LockMesh( int nVertexCount, int nIndexCount, MeshDesc_t &desc )
{
	if ( nVertexCount < 0 || nIndexCount < -1 )
	{
		memset( &desc, 0, sizeof( desc ) );
		return;
	}
	if ( !IsDynamic() )
		m_Transaction.Begin();
	const int nWritableVertices = m_pVertexOverride ? 0 : nVertexCount;
	const int nWritableIndices = m_pIndexOverride && nIndexCount >= 0 ? 0 : nIndexCount;
	if ( !m_Vertices.EnsureCapacity( nWritableVertices ) || ( nWritableIndices >= 0 && !m_Indices.EnsureCapacity( nWritableIndices ) ) )
	{
		memset( &desc, 0, sizeof( desc ) );
		m_Transaction.End();
		return;
	}
	const bool bVertices = m_Vertices.IsDynamic() ? m_Vertices.Lock( nWritableVertices, false, desc ) : m_Vertices.LockStatic( nWritableVertices, desc );
	const bool bIndices = nWritableIndices < 0 || m_Indices.Lock( nWritableIndices, false, desc );
	if ( !bVertices || !bIndices )
	{
		memset( &desc, 0, sizeof( desc ) );
		m_Transaction.End();
	}
}

//-----------------------------------------------------------------------------
// Purpose: Exposes existing vertex and index ranges for writing
//-----------------------------------------------------------------------------
void CMeshDX12::ModifyBegin( int nFirstVertex, int nVertexCount, int nFirstIndex, int nIndexCount, MeshDesc_t &desc )
{
	if ( nFirstVertex < 0 || nVertexCount < 0 || nFirstIndex < 0 || nIndexCount < 0 ||
	    nFirstVertex > m_Vertices.VertexCount() || nVertexCount > m_Vertices.VertexCount() - nFirstVertex || nFirstIndex > m_Indices.IndexCount() || nIndexCount > m_Indices.IndexCount() - nFirstIndex )
	{
		memset( &desc, 0, sizeof( desc ) );
		return;
	}
	if ( !IsDynamic() )
		m_Transaction.Begin();
	if ( nVertexCount > 0 )
		m_Vertices.MarkModified();
	VertexLayoutDX12 layout = ComputeVertexLayoutDX12( m_Vertices.GetVertexFormat(),
	    m_Vertices.Data().empty() ? nullptr : const_cast<unsigned char *>( m_Vertices.Data().data() ) + static_cast<size_t>( nFirstVertex ) * m_Vertices.Stride(), &desc );
	m_Indices.ModifyBegin( false, nFirstIndex, nIndexCount, desc );
	desc.m_nFirstVertex = nFirstVertex;
	desc.VertexDesc_t::m_nOffset = static_cast<unsigned int>( static_cast<size_t>( nFirstVertex ) * m_Vertices.Stride() );
	if ( !layout.valid )
		memset( &desc, 0, sizeof( desc ) );
}

void CMeshDX12::ModifyEnd( MeshDesc_t &desc )
{
	m_Indices.ModifyEnd( desc );
	m_Transaction.End();
}

//-----------------------------------------------------------------------------
// Purpose: Ends a LockMesh; overridden buffers do not advance
//-----------------------------------------------------------------------------
void CMeshDX12::UnlockMesh( int nVertexCount, int nIndexCount, MeshDesc_t &desc )
{
	if ( m_Vertices.IsDynamic() )
		m_Vertices.Unlock( m_pVertexOverride ? 0 : nVertexCount, desc );
	else
		m_Vertices.UnlockStatic();
	if ( nIndexCount >= 0 )
		m_Indices.Unlock( m_pIndexOverride ? 0 : nIndexCount, desc );
	m_Transaction.End();
}

//-----------------------------------------------------------------------------
// Purpose: Read-only modify exposes data without bumping content versions
//-----------------------------------------------------------------------------
void CMeshDX12::ModifyBeginEx( bool bReadOnly, int nFirstVertex, int nVertexCount, int nFirstIndex, int nIndexCount, MeshDesc_t &desc )
{
	if ( bReadOnly )
	{
		if ( nFirstVertex < 0 || nVertexCount < 0 || nFirstVertex > m_Vertices.VertexCount() || nVertexCount > m_Vertices.VertexCount() - nFirstVertex )
		{
			memset( &desc, 0, sizeof( desc ) );
			return;
		}
		if ( !IsDynamic() )
			m_Transaction.Begin();
		ComputeVertexLayoutDX12( m_Vertices.GetVertexFormat(), m_Vertices.Data().empty() ? nullptr : const_cast<unsigned char *>( m_Vertices.Data().data() ) + static_cast<size_t>( nFirstVertex ) * m_Vertices.Stride(), &desc );
		desc.m_nFirstVertex = nFirstVertex;
		desc.VertexDesc_t::m_nOffset = static_cast<unsigned int>( static_cast<size_t>( nFirstVertex ) * m_Vertices.Stride() );
		if ( nIndexCount >= 0 )
			m_Indices.ModifyBegin( true, nFirstIndex, nIndexCount, desc );
	}
	else
		ModifyBegin( nFirstVertex, nVertexCount, nFirstIndex, nIndexCount, desc );
}

//-----------------------------------------------------------------------------
// Purpose: CPU bytes held by the mesh's own buffers
//-----------------------------------------------------------------------------
unsigned CMeshDX12::ComputeMemoryUsed()
{
	return static_cast<unsigned>( m_Vertices.Data().size() + m_Indices.Data().size() );
}

} // namespace shaderapidx12
