//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Fence-retired D3D12 descriptor heaps and the interned sampler table cache.
//
//=============================================================================//

#ifndef BINDINGS_DX12_H
#define BINDINGS_DX12_H
#pragma once

#include "tier1/utlvector.h"
#include "tier1/utlqueue.h"
#include "tier1/utllinkedlist.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>

namespace shaderapidx12
{
struct DescriptorRangeDX12
{
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	uint32_t index = 0, count = 0;
	uint64_t generation = 0;
};

// The ordered owner reserves these descriptors from the fence-retired heap. Only the assigned lane advances the
// cursor; it never rolls the heap or changes the heap generation.
struct DescriptorSliceDX12
{
	DescriptorRangeDX12 remaining;
	ID3D12DescriptorHeap *heap = nullptr;
	UINT stride = 0;

	DescriptorRangeDX12 Take( uint32_t count );
};

// Captured by the producer. The ID identifies the whole table layout and contents; bump the generation when any
// source descriptor changes. Scope is one segment (hence one destination heap reservation).
struct CapturedBindingKeyDX12
{
	uint64_t id = 0, generation = 0;
};

class CLaneBindingMemoDX12
{
public:
	void Reset();
	DescriptorRangeDX12 Find( CapturedBindingKeyDX12 key ) const;
	void Store( CapturedBindingKeyDX12 key, DescriptorRangeDX12 table );

private:
	struct Entry
	{
		CapturedBindingKeyDX12 key;
		DescriptorRangeDX12 table;
	};

	static constexpr unsigned kEntries = 64;
	static unsigned Index( CapturedBindingKeyDX12 key );
	Entry m_Entries[kEntries]{};
};

// A draw's sampler tables: s0-s15 for the pixel stage and s0-s15 for the vertex stage (root tables 1 and 3), each a
// CBindingCacheDX12 16-sampler table.
struct SamplerTablesDX12
{
	DescriptorRangeDX12 pixel, vertex;

	bool Valid() const { return pixel.count == 16 && vertex.count == 16; }
};

// Recording-thread owned (see CPipelineCacheDX12); no internal locking.
class CDescriptorAllocatorDX12
{
public:
	~CDescriptorAllocatorDX12() { Shutdown(); }

	bool Initialize( ID3D12Device *pDevice, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t nCapacity, bool bShaderVisible );
	void Shutdown();
	// Ensures a contiguous transient run fits without consuming descriptors; may switch heaps.
	bool EnsureCapacity( uint32_t nCount, uint64_t nRetireFence );
	DescriptorRangeDX12 Allocate( uint32_t nCount, uint64_t nRetireFence );
	DescriptorSliceDX12 ReserveSlice( uint32_t nCount, uint64_t nRetireFence );
	DescriptorRangeDX12 AllocatePersistent( uint32_t nCount, uint64_t nLastUseFence );
	void Reclaim( uint64_t nCompletedFence );

	ID3D12DescriptorHeap *Heap() const { return m_pHeap.Get(); }

	// Changes whenever EnsureCapacity or Allocate switches to a fresh heap.
	uint64_t Generation() const { return m_nGeneration; }

private:
	struct Retired
	{
		uint32_t first, count;
		uint64_t fence;
	};

	struct RetiredHeap
	{
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		uint64_t fence;
	};

	Microsoft::WRL::ComPtr<ID3D12Device> m_pDevice;
	CUtlLinkedList<RetiredHeap, uint32_t> m_RetiredHeaps;
	// Each pooled pointer owns one COM reference, transferred with Attach/Detach.
	CUtlVector<ID3D12DescriptorHeap *> m_AvailableHeaps;
	uint64_t m_nGeneration = 1;
	uint64_t m_nHeapFence = 0;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_pHeap;
	D3D12_DESCRIPTOR_HEAP_TYPE m_Type{};
	uint32_t m_nStride = 0, m_nCapacity = 0, m_nHead = 0, m_nUsed = 0;
	bool m_bShaderVisible = false;
	CUtlQueue<Retired> m_Retired;
	// Newest retirement run, not yet queued (see Allocate).
	Retired m_Pending{};
};

class CBindingCacheDX12
{
public:
	bool Initialize( ID3D12Device *pDevice );
	void Shutdown();
	DescriptorRangeDX12 AllocatePersistentResource( uint32_t nCount, uint64_t nLastUseFence );
	DescriptorRangeDX12 AllocatePersistentSampler( uint32_t nCount, uint64_t nLastUseFence );

	DescriptorRangeDX12 AllocateDescriptors( uint32_t nCount, uint64_t nRetireFence ) { return m_Resources.Allocate( nCount, nRetireFence ); }

	CDescriptorAllocatorDX12 &ResourceHeap() { return m_Resources; }

	const CDescriptorAllocatorDX12 &ResourceHeap() const { return m_Resources; }

	CDescriptorAllocatorDX12 &SamplerHeap() { return m_Samplers; }

	static constexpr uint16_t kUninternedSampler = 0xffff;

	static D3D12_SAMPLER_DESC DefaultSampler()
	{
		D3D12_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.MaxAnisotropy = 1;
		return sampler;
	}

	uint16_t InternSampler( const D3D12_SAMPLER_DESC &desc );
	// One stage's sampler table (s0-s15). A draw takes a pixel and a vertex table separately: the 2048-descriptor heap
	// then holds 128 tables, and the vertex halves (almost always default) are shared by nearly every draw. A frame at
	// c1m2's safe-room exit needs ~65 distinct 32-sampler tables (heap capacity 64, a submit-and-wait every frame) but
	// ~62 pixel + 2 vertex 16-sampler tables.
	static constexpr uint32_t kSamplerTableSize = 16;
	// ids[i] must be InternSampler(samplers[i]) or kUninternedSampler.
	DescriptorRangeDX12 AcquireSamplerTable( const D3D12_SAMPLER_DESC ( &samplers )[kSamplerTableSize], const uint16_t ( &ids )[kSamplerTableSize], uint64_t nFence );
	void Reclaim( uint64_t nCompletedFence );

	// -dx12stats: tables created (cache misses), tables whose descriptors were recycled, cached table count.
	uint64_t SamplerTablesCreated() const { return m_nSamplerTablesCreated; }

	uint64_t SamplerTablesRecycled() const { return m_nSamplerTablesRecycled; }

	int SamplerTablesCached() const { return m_SamplerCache.Count(); }

private:
	struct SamplerEntry
	{
		D3D12_SAMPLER_DESC samplers[kSamplerTableSize] = {};
		DescriptorRangeDX12 range{};
		uint64_t lastUseFence = 0, lastTouch = 0, hash = 0, generation = 0;
	};

	struct SamplerIdEntry
	{
		uint16_t ids[kSamplerTableSize] = {};
		int index = -1;
		uint64_t generation = 0;
	};

	SamplerIdEntry m_SamplerIds[256];
	CUtlVector<D3D12_SAMPLER_DESC> m_InternedSamplers;
	uint64_t m_nGenerationClock = 0;
	CUtlVector<SamplerEntry> m_SamplerCache;
	int m_nLastSamplerIndex = -1;
	CDescriptorAllocatorDX12 m_Resources, m_PersistentResources, m_Samplers;
	ID3D12Device *m_pDevice = nullptr;
	uint64_t m_nCompletedFence = 0, m_nTouchClock = 0, m_nSamplerTablesCreated = 0, m_nSamplerTablesRecycled = 0;
};
} // namespace shaderapidx12

#endif // BINDINGS_DX12_H
