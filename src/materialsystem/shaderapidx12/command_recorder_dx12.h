//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Records the DX12 graphics command subset into byte chunks for replay on the submission worker.
//
//=============================================================================//

#ifndef COMMAND_RECORDER_DX12_H
#define COMMAND_RECORDER_DX12_H
#pragma once

#include "bindings_dx12.h"
#include "tier0/dbg.h"
#include <d3d12.h>
#include <stdint.h>
#include <string.h>
#include <type_traits>
#include <atomic>

namespace shaderapidx12
{
// Worker-side callback for ExternalCommand. Runs only on the submission worker (or inline without one) with the
// native list and device; it must not call the recorder, the shader API, the pipeline cache or any
// recording-thread container. `payload` points at the bytes copied at record time.
typedef void ( *ExternalFnDX12 )( ID3D12GraphicsCommandList *, ID3D12Device *, const void * ) noexcept;

// Callbacks recorded with submitThread=false must be pure: list commands from the payload only.

struct RecordedPipelineDX12
{
	virtual ID3D12PipelineState *Resolve() = 0;

	// Replayed draws: never waits for a pipeline creation. May return a fallback pipeline, or NULL to drop the draw.
	virtual ID3D12PipelineState *ResolveForDraw() { return Resolve(); }

	virtual ID3D12PipelineState *ResolveWarmForDraw() const = 0;
	virtual ~RecordedPipelineDX12() = default;
};

// Chunk provider: returns a buffer of kChunkBytes.
typedef unsigned char *( *AcquireChunkFnDX12 )( void *pContext );
// Hands off [pChunk, pChunk + nBytes) for replay.
typedef void ( *FlushChunkFnDX12 )( void *pContext, unsigned char *pChunk, size_t nBytes );

// Records the graphics command-list subset used by the renderer into byte chunks. The owning device
// replays full chunks onto the native list on its submission worker, so driver work leaves the
// recording thread. All pointed-to arguments are copied at record time.
//
// Invariants for callers: every object named by a recorded command (resources, heaps, PSOs, root
// signatures) must stay alive until the recording fence completes (already required for GPU use),
// and CPU descriptors consumed at call time (OMSetRenderTargets, Clear*View) must not be rewritten
// until the recording is replayed.
class CCommandRecorderDX12
{
public:
	enum class Op : uint16_t
	{
		OMSetRenderTargets,
		OMSetStencilRef,
		RSSetViewports,
		RSSetScissorRects,
		SetGraphicsRootSignature,
		SetGraphicsRootDescriptorTable,
		SetGraphicsRootConstantBufferView,
		SetGraphicsRootUnorderedAccessView,
		SetGraphicsRootShaderResourceView,
		SetGraphicsRoot32BitConstants,
		SetPipelineState,
		SetDescriptorHeaps,
		IASetVertexBuffers,
		IASetIndexBuffer,
		IASetPrimitiveTopology,
		DrawInstanced,
		DrawIndexedInstanced,
		PipelineDraw,
		ResourceBarrier,
		CopyBufferRegion,
		CopyTextureRegion,
		CopyResource,
		ResolveSubresource,
		ClearRenderTargetView,
		ClearDepthStencilView,
		BeginQuery,
		EndQuery,
		ResolveQueryData,
		CopyDescriptorTable,
		ResolveSrvTable,
		ResolvePinnedSrvTable,
		WriteNativeCbvTable,
		DrawBindings,
		ConstantArena,
		UploadConstant,
		ExternalCommand,
		BeginEvent,
		EndEvent,
		SetMarker,
		WriteBufferImmediate,
	};
	static constexpr size_t kChunkBytes = 256 * 1024;

	// Chunk provider installed by the owning device; m_pChunkContext is passed back to both callbacks.
	AcquireChunkFnDX12 m_pfnAcquireChunk = nullptr;
	FlushChunkFnDX12 m_pfnFlushChunk = nullptr;
	void *m_pChunkContext = nullptr;
	// ResourceBarrier calls recorded (each is a potential GPU synchronization point); monotonic, for -dx12stats.
	uint64_t m_nBarrierCalls = 0;

	struct SrvSet
	{
		D3D12_CPU_DESCRIPTOR_HANDLE sources[32];
		ID3D12Resource *textures[32];
	};

	struct SrvPacket
	{
		SrvSet set;
		uint64_t epoch, generation, fence;
		D3D12_CPU_DESCRIPTOR_HANDLE cpu;
		D3D12_GPU_DESCRIPTOR_HANDLE gpu;
		UINT stride, missing;
	};

	void ResolveSrvTable( const D3D12_CPU_DESCRIPTOR_HANDLE ( &src )[32], ID3D12Resource *const ( &textures )[32],
	    const D3D12_SHADER_RESOURCE_VIEW_DESC ( &views )[32], UINT missing, UINT stride, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
	    D3D12_GPU_DESCRIPTOR_HANDLE gpu, uint64_t fence, uint64_t generation, uint64_t epoch, bool pinned = false )
	{
		unsigned n = 0;
		for ( UINT mask = missing; mask; mask &= mask - 1 )
			++n;
		const Op op = pinned ? Op::ResolvePinnedSrvTable : Op::ResolveSrvTable;
		auto *out = reinterpret_cast<SrvPacket *>( Begin( op, sizeof( SrvPacket ) + n * sizeof( views[0] ) ) );
		out->epoch = epoch;
		out->generation = generation;
		out->fence = fence;
		out->cpu = cpu;
		out->gpu = gpu;
		out->stride = stride;
		out->missing = missing;
		memcpy( out->set.sources, src, sizeof( src ) );
		memcpy( out->set.textures, textures, sizeof( textures ) );
		auto *descs = reinterpret_cast<D3D12_SHADER_RESOURCE_VIEW_DESC *>( out + 1 );
		for ( unsigned i = 0; missing; ++i )
			if ( missing & ( 1u << i ) )
			{
				*descs++ = views[i];
				missing &= ~( 1u << i );
			}
	}

	struct DrawBindings
	{
		ID3D12RootSignature *root;
		ID3D12DescriptorHeap *heaps[2];
		uint64_t used, tables, srvs, uavs, values[38];

		void Set( unsigned slot, uint64_t value )
		{
			used |= uint64_t( 1 ) << slot;
			values[slot] = value;
		}
	};

	struct ConstantState
	{
		unsigned char *mapped = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS cursor = 0, addresses[16]{};
		UINT sizes[16]{};

		struct SrvEntry
		{
			SrvSet set;
			uint64_t fence, generation, epoch;
			D3D12_GPU_DESCRIPTOR_HANDLE gpu;
		};

		SrvEntry entries[128]{};
		D3D12_GPU_DESCRIPTOR_HANDLE srv{};
		UINT stride = 0;
		// Owned by the native list's replay thread. State survives byte chunks, but not list resets.
		ID3D12GraphicsCommandList *nativeList = nullptr;
		DrawBindings bound{};
		ID3D12PipelineState *drawPipeline = nullptr;
		UINT drawStencil = UINT_MAX;
	};

	DrawBindings &CaptureBindings()
	{
		auto &packet = *reinterpret_cast<DrawBindings *>( Begin( Op::DrawBindings, sizeof( DrawBindings ) ) );
		packet.used = 0;
		return packet;
	}

	enum BindCounter
	{
		Root,
		Heaps,
		Tables,
		Cbvs,
		Srvs,
		Pipelines,
		SrvHits,
		SrvCopies,
		BindCounterCount
	};

	uint64_t TakeBindCount( BindCounter counter ) { return m_BindCounts[counter].exchange( 0, std::memory_order_relaxed ); }

	void Flush()
	{
		m_pLastHeader = nullptr;
		if ( m_pChunk && m_nUsed )
			m_pfnFlushChunk( m_pChunkContext, m_pChunk, m_nUsed );
		else if ( m_pChunk )
			m_pReleaseEmpty = m_pChunk;
		m_pChunk = nullptr;
		m_nUsed = 0;
		m_bExternal = false;
	}

	bool ChunkHasExternal() const { return m_bExternal; }

	// Returns an unused chunk to the caller on shutdown paths; null when the current chunk holds data.
	unsigned char *TakeEmptyChunk()
	{
		unsigned char *chunk = m_pReleaseEmpty;
		m_pReleaseEmpty = nullptr;
		return chunk;
	}

	void OMSetRenderTargets( UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE *rtvs, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE *dsv )
	{
		const UINT stored = rtvs ? ( single ? ( count ? 1u : 0u ) : count ) : 0u;
		unsigned char *p = Begin( Op::OMSetRenderTargets, 16 + stored * sizeof( D3D12_CPU_DESCRIPTOR_HANDLE ) + sizeof( D3D12_CPU_DESCRIPTOR_HANDLE ) );
		Put( p, count );
		Put( p, single );
		Put( p, stored );
		Put( p, static_cast<UINT>( dsv != nullptr ) );
		PutArray( p, rtvs, stored );
		D3D12_CPU_DESCRIPTOR_HANDLE depth = dsv ? *dsv : D3D12_CPU_DESCRIPTOR_HANDLE{};
		Put( p, depth );
	}

	void OMSetStencilRef( UINT value )
	{
		unsigned char *p = Begin( Op::OMSetStencilRef, 4 );
		Put( p, value );
	}

	void RSSetViewports( UINT count, const D3D12_VIEWPORT *viewports )
	{
		unsigned char *p = Begin( Op::RSSetViewports, 4 + count * sizeof( D3D12_VIEWPORT ) );
		Put( p, count );
		PutArray( p, viewports, count );
	}

	void RSSetScissorRects( UINT count, const D3D12_RECT *rects )
	{
		unsigned char *p = Begin( Op::RSSetScissorRects, 4 + count * sizeof( D3D12_RECT ) );
		Put( p, count );
		PutArray( p, rects, count );
	}

	void SetGraphicsRootSignature( ID3D12RootSignature *root )
	{
		unsigned char *p = Begin( Op::SetGraphicsRootSignature, sizeof( root ) );
		Put( p, root );
	}

	void SetGraphicsRootDescriptorTable( UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table )
	{
		unsigned char *p = Begin( Op::SetGraphicsRootDescriptorTable, 4 + sizeof( table ) );
		Put( p, index );
		Put( p, table );
	}

	void SetGraphicsRootConstantBufferView( UINT index, D3D12_GPU_VIRTUAL_ADDRESS address )
	{
		unsigned char *p = Begin( Op::SetGraphicsRootConstantBufferView, 4 + sizeof( address ) );
		Put( p, index );
		Put( p, address );
	}

	void SetGraphicsRootUnorderedAccessView( UINT index, D3D12_GPU_VIRTUAL_ADDRESS address )
	{
		unsigned char *p = Begin( Op::SetGraphicsRootUnorderedAccessView, 4 + sizeof( address ) );
		Put( p, index );
		Put( p, address );
	}

	void SetGraphicsRootShaderResourceView( UINT index, D3D12_GPU_VIRTUAL_ADDRESS address )
	{
		unsigned char *p = Begin( Op::SetGraphicsRootShaderResourceView, 4 + sizeof( address ) );
		Put( p, index );
		Put( p, address );
	}

	void SetGraphicsRoot32BitConstants( UINT index, UINT count, const void *data, UINT offset )
	{
		unsigned char *p = Begin( Op::SetGraphicsRoot32BitConstants, 12 + count * 4 );
		Put( p, index );
		Put( p, count );
		Put( p, offset );
		memcpy( p, data, count * 4 );
	}

	void SetPipelineState( ID3D12PipelineState *pso )
	{
		unsigned char *p = Begin( Op::SetPipelineState, sizeof( pso ) );
		Put( p, pso );
	}

	void SetDescriptorHeaps( UINT count, ID3D12DescriptorHeap *const *heaps )
	{
		unsigned char *p = Begin( Op::SetDescriptorHeaps, 4 + count * sizeof( void * ) );
		Put( p, count );
		PutArray( p, heaps, count );
	}

	void IASetVertexBuffers( UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW *views )
	{
		const UINT stored = views ? count : 0u;
		unsigned char *p = Begin( Op::IASetVertexBuffers, 12 + stored * sizeof( D3D12_VERTEX_BUFFER_VIEW ) );
		Put( p, start );
		Put( p, count );
		Put( p, stored );
		PutArray( p, views, stored );
	}

	void IASetIndexBuffer( const D3D12_INDEX_BUFFER_VIEW *view )
	{
		unsigned char *p = Begin( Op::IASetIndexBuffer, 4 + sizeof( D3D12_INDEX_BUFFER_VIEW ) );
		Put( p, static_cast<UINT>( view != nullptr ) );
		const D3D12_INDEX_BUFFER_VIEW value = view ? *view : D3D12_INDEX_BUFFER_VIEW{};
		Put( p, value );
	}

	void IASetPrimitiveTopology( D3D12_PRIMITIVE_TOPOLOGY topology )
	{
		unsigned char *p = Begin( Op::IASetPrimitiveTopology, sizeof( topology ) );
		Put( p, topology );
	}

	void PipelineDraw( RecordedPipelineDX12 *pipeline, UINT stencil, bool indexed, UINT count, UINT instances, UINT first )
	{
		auto *p = Begin( Op::PipelineDraw, sizeof( pipeline ) + 5 * sizeof( UINT ) );
		Put( p, pipeline );
		Put( p, stencil );
		Put( p, UINT( indexed ) );
		Put( p, count );
		Put( p, instances );
		Put( p, first );
	}

	void DrawInstanced( UINT vertices, UINT instances, UINT startVertex, UINT startInstance )
	{
		unsigned char *p = Begin( Op::DrawInstanced, 16 );
		Put( p, vertices );
		Put( p, instances );
		Put( p, startVertex );
		Put( p, startInstance );
	}

	void DrawIndexedInstanced( UINT indices, UINT instances, UINT startIndex, INT baseVertex, UINT startInstance )
	{
		unsigned char *p = Begin( Op::DrawIndexedInstanced, 20 );
		Put( p, indices );
		Put( p, instances );
		Put( p, startIndex );
		Put( p, baseVertex );
		Put( p, startInstance );
	}

	void ResourceBarrier( UINT count, const D3D12_RESOURCE_BARRIER *barriers )
	{
		if ( !count )
			return;
		++m_nBarrierCalls;
		unsigned char *p = Begin( Op::ResourceBarrier, 4 + count * sizeof( D3D12_RESOURCE_BARRIER ) );
		Put( p, count );
		PutArray( p, barriers, count );
	}

	// Reserve at a playback boundary so a following run of packets never acquires a chunk.
	void PrepareBytes( size_t bytes )
	{
		if ( HasBytes( bytes ) )
			return;
		Flush();
		m_pChunk = TakeEmptyChunk();
		if ( !m_pChunk )
			m_pChunk = m_pfnAcquireChunk( m_pChunkContext );
	}

	bool HasBytes( size_t bytes ) const { return m_pChunk && bytes <= kChunkBytes - m_nUsed; }

	const unsigned char *CurrentChunk() const { return m_pChunk; }

	static constexpr size_t BarrierPacketBytes( size_t count )
	{
		return count ? ( sizeof( Header ) + 4 + count * sizeof( D3D12_RESOURCE_BARRIER ) + 7 ) & ~size_t( 7 ) : 0;
	}

	static constexpr size_t ExternalPacketBytes( size_t bytes )
	{
		return ( sizeof( Header ) + sizeof( ExternalFnDX12 ) + 8 + bytes + 7 ) & ~size_t( 7 );
	}

	void CopyBufferRegion( ID3D12Resource *dst, UINT64 dstOffset, ID3D12Resource *src, UINT64 srcOffset, UINT64 bytes )
	{
		unsigned char *p = Begin( Op::CopyBufferRegion, 2 * sizeof( void * ) + 24 );
		Put( p, dst );
		Put( p, dstOffset );
		Put( p, src );
		Put( p, srcOffset );
		Put( p, bytes );
	}

	void CopyTextureRegion( const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box )
	{
		unsigned char *p = Begin( Op::CopyTextureRegion, 2 * sizeof( D3D12_TEXTURE_COPY_LOCATION ) + 16 + sizeof( D3D12_BOX ) );
		Put( p, *dst );
		Put( p, x );
		Put( p, y );
		Put( p, z );
		Put( p, *src );
		Put( p, static_cast<UINT>( box != nullptr ) );
		const D3D12_BOX value = box ? *box : D3D12_BOX{};
		Put( p, value );
	}

	void CopyResource( ID3D12Resource *dst, ID3D12Resource *src )
	{
		unsigned char *p = Begin( Op::CopyResource, 2 * sizeof( void * ) );
		Put( p, dst );
		Put( p, src );
	}

	void ResolveSubresource( ID3D12Resource *dst, UINT dstSub, ID3D12Resource *src, UINT srcSub, DXGI_FORMAT format )
	{
		unsigned char *p = Begin( Op::ResolveSubresource, 2 * sizeof( void * ) + 12 );
		Put( p, dst );
		Put( p, dstSub );
		Put( p, src );
		Put( p, srcSub );
		Put( p, format );
	}

	void ClearRenderTargetView( D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT color[4], UINT rectCount, const D3D12_RECT *rects )
	{
		const UINT stored = rects ? rectCount : 0u;
		unsigned char *p = Begin( Op::ClearRenderTargetView, sizeof( rtv ) + 16 + 8 + stored * sizeof( D3D12_RECT ) );
		Put( p, rtv );
		PutArray( p, color, 4 );
		Put( p, rectCount );
		Put( p, stored );
		PutArray( p, rects, stored );
	}

	void ClearDepthStencilView( D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT rectCount, const D3D12_RECT *rects )
	{
		const UINT stored = rects ? rectCount : 0u;
		// Identical adjacent clears are idempotent. Every other recorded command
		// replaces m_pLastHeader, and Flush prevents elision across list boundaries.
		const size_t payloadBytes = sizeof( dsv ) + 20 + stored * sizeof( D3D12_RECT );
		const size_t commandBytes = ( sizeof( Header ) + payloadBytes + 7 ) & ~size_t( 7 );
		if ( m_pLastHeader && m_pLastHeader->op == Op::ClearDepthStencilView &&
		    m_pLastHeader->size == commandBytes )
		{
			const unsigned char *previous = reinterpret_cast<const unsigned char *>( m_pLastHeader + 1 );
			auto same = [&]( const auto &value )
			{
				const bool equal = memcmp( previous, &value, sizeof( value ) ) == 0;
				previous += sizeof( value );
				return equal;
			};
			const UINT stencilValue = stencil;
			if ( same( dsv ) && same( flags ) && same( depth ) && same( stencilValue ) &&
			    same( rectCount ) && same( stored ) &&
			    ( !stored || memcmp( previous, rects, stored * sizeof( D3D12_RECT ) ) == 0 ) )
				return;
		}
		unsigned char *p = Begin( Op::ClearDepthStencilView, sizeof( dsv ) + 20 + stored * sizeof( D3D12_RECT ) );
		Put( p, dsv );
		Put( p, flags );
		Put( p, depth );
		Put( p, static_cast<UINT>( stencil ) );
		Put( p, rectCount );
		Put( p, stored );
		PutArray( p, rects, stored );
	}

	void BeginQuery( ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index )
	{
		unsigned char *p = Begin( Op::BeginQuery, sizeof( heap ) + 8 );
		Put( p, heap );
		Put( p, type );
		Put( p, index );
	}

	void EndQuery( ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index )
	{
		unsigned char *p = Begin( Op::EndQuery, sizeof( heap ) + 8 );
		Put( p, heap );
		Put( p, type );
		Put( p, index );
	}

	void ResolveQueryData( ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT start, UINT count, ID3D12Resource *dst, UINT64 offset )
	{
		unsigned char *p = Begin( Op::ResolveQueryData, 2 * sizeof( void * ) + 20 );
		Put( p, heap );
		Put( p, type );
		Put( p, start );
		Put( p, count );
		Put( p, dst );
		Put( p, offset );
	}

	// Device-side CBV/SRV/UAV copy of `count` single descriptors into one contiguous destination range, performed at
	// replay (before ExecuteCommandLists). Sources must not be rewritten until the recording fence completes.
	void CopyDescriptorTable( D3D12_CPU_DESCRIPTOR_HANDLE destination, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE *sources )
	{
		unsigned char *p = Begin( Op::CopyDescriptorTable, sizeof( destination ) + 8 + count * sizeof( D3D12_CPU_DESCRIPTOR_HANDLE ) );
		Put( p, destination );
		Put( p, count );
		Put( p, count );
		PutArray( p, sources, count );
	}

	// The table and uploads are already reserved through the submission fence.
	void WriteNativeCbvTable( D3D12_CPU_DESCRIPTOR_HANDLE dst, UINT stride, UINT stage, UINT live, D3D12_GPU_VIRTUAL_ADDRESS zero )
	{
		auto *p = Begin( Op::WriteNativeCbvTable, sizeof( dst ) + 3 * sizeof( UINT ) + sizeof( zero ) );
		Put( p, dst );
		Put( p, stride );
		Put( p, stage );
		Put( p, live );
		Put( p, zero );
	}

	void ConstantArena( unsigned char *mapped, D3D12_GPU_VIRTUAL_ADDRESS gpu )
	{
		auto *p = Begin( Op::ConstantArena, sizeof( mapped ) + sizeof( gpu ) );
		Put( p, mapped );
		Put( p, gpu );
	}

	// The CPU source is draw-local; never give its pointer to the workers.
	// The mapped destination is reserved exclusively through the list fence. `bytes` are copied into a slice of
	// `reserve` bytes; a shorter copy leaves the tail unwritten for a draw that never reads it.
	void UploadConstant( UINT slot, const void *source, UINT bytes, UINT reserve )
	{
		auto *p = Begin( Op::UploadConstant, 3 * sizeof( UINT ) + bytes );
		Put( p, slot );
		Put( p, bytes );
		Put( p, reserve );
		memcpy( p, source, bytes );
	}

	// Copies exactly `bytes` of a trivially-copyable, non-owning payload; `fn` receives a pointer to the copy at replay.
	// The recording owner must invalidate its cached graphics bindings afterwards: the callback may change any list state.
	// submitThread: the callback needs the submission worker and the render thread drained around it (provider SDK
	// state); false for a callback that only records list commands from its payload, which any replay lane may run.
	void ExternalCommand( ExternalFnDX12 fn, const void *payload, uint32_t bytes, bool submitThread = true )
	{
		if ( bytes )
			memcpy( BeginExternalCommand( fn, bytes, submitThread ), payload, bytes );
		else
			BeginExternalCommand( fn, bytes, submitThread );
	}

	unsigned char *BeginExternalCommand( ExternalFnDX12 fn, uint32_t bytes, bool submitThread )
	{
		unsigned char *p = Begin( Op::ExternalCommand, sizeof( fn ) + 8 + bytes );
		m_bExternal |= submitThread;
		Put( p, fn );
		Put( p, bytes );
		Put( p, bytes );
		return p;
	}

	void BeginEvent( const char *name ) { WriteEvent( Op::BeginEvent, name ); }

	void EndEvent() { Begin( Op::EndEvent, 0 ); }

	void SetMarker( const char *name ) { WriteEvent( Op::SetMarker, name ); }

	// GPU hang breadcrumbs (CShaderDeviceDX12::GpuBreadcrumbBegin): one 32-bit write into a CPU-readable buffer.
	void WriteBufferImmediate( D3D12_GPU_VIRTUAL_ADDRESS address, UINT value, D3D12_WRITEBUFFERIMMEDIATE_MODE mode )
	{
		unsigned char *p = Begin( Op::WriteBufferImmediate, sizeof( D3D12_WRITEBUFFERIMMEDIATE_PARAMETER ) + sizeof( mode ) );
		const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter{ address, value };
		Put( p, parameter );
		Put( p, mode );
	}

	template <class T>
	void ExternalCommand( ExternalFnDX12 fn, const T &payload, bool submitThread = true )
	{
		static_assert( std::is_trivially_copyable<T>::value, "external command payloads are copied bytewise" );
		ExternalCommand( fn, &payload, static_cast<uint32_t>( sizeof( T ) ), submitThread );
	}

	// Replays [data, data+size) onto the native list; device performs descriptor copies.
	void Replay( ID3D12GraphicsCommandList *list, ID3D12Device *device, const unsigned char *data, size_t size,
	    ConstantState &constants, bool warmPipelinesOnly = false );

private:
	std::atomic<uint64_t> m_BindCounts[BindCounterCount]{};

	struct Header
	{
		Op op;
		uint16_t pad;
		uint32_t size;
	};

	unsigned char *Begin( Op op, size_t payload )
	{
		const size_t total = ( sizeof( Header ) + payload + 7 ) & ~size_t( 7 );
		if ( !m_pChunk || m_nUsed + total > kChunkBytes )
		{
			Flush();
			m_pChunk = TakeEmptyChunk();
			if ( !m_pChunk )
				m_pChunk = m_pfnAcquireChunk( m_pChunkContext );
		}
		Header *pHeader = reinterpret_cast<Header *>( m_pChunk + m_nUsed );
		pHeader->op = op;
		pHeader->pad = 0;
		pHeader->size = static_cast<uint32_t>( total );
		m_pLastHeader = pHeader;
		unsigned char *payloadStart = m_pChunk + m_nUsed + sizeof( Header );
		m_nUsed += total;
		return payloadStart;
	}

	void WriteEvent( Op op, const char *name )
	{
		char text[64]{};
		if ( name )
			for ( size_t i = 0; name[i] && i < 63; ++i )
				text[i] = name[i];
		memcpy( Begin( op, 64 ), text, 64 );
	}

	template <class T>
	static void Put( unsigned char *&p, const T &value )
	{
		memcpy( p, &value, sizeof( T ) );
		p += sizeof( T );
	}

	template <class T>
	static void PutArray( unsigned char *&p, const T *values, size_t count )
	{
		if ( count )
			memcpy( p, values, sizeof( T ) * count );
		p += sizeof( T ) * count;
	}

	unsigned char *m_pChunk = nullptr;
	unsigned char *m_pReleaseEmpty = nullptr;
	Header *m_pLastHeader = nullptr;
	size_t m_nUsed = 0;
	bool m_bExternal = false;
};

struct UploadSliceDX12
{
	ID3D12Resource *resource = nullptr;
	unsigned char *mapped = nullptr;
	D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
	size_t offset = 0, bytes = 0;

	UploadSliceDX12 Take( size_t size, size_t alignment )
	{
		Assert( alignment && !( alignment & ( alignment - 1 ) ) );
		const size_t padding = ( alignment - ( offset & ( alignment - 1 ) ) ) & ( alignment - 1 );
		if ( !size || padding > bytes || size > bytes - padding )
			return {};
		UploadSliceDX12 range{ resource, mapped + padding, gpu + padding, offset + padding, size };
		mapped += padding + size;
		gpu += padding + size;
		offset += padding + size;
		bytes -= padding + size;
		return range;
	}
};

// One exclusive recorder per worker lane. The owner supplies a fresh direct list and fence-owned ring reservations.
// The same byte recorder lowers commands on this worker into its own list, using one reusable scratch chunk.
class CWorkerRecordingLaneDX12
{
public:
	void Begin( ID3D12GraphicsCommandList *list, ID3D12Device *device, DescriptorSliceDX12 descriptors,
	    UploadSliceDX12 upload )
	{
		Assert( !m_pList && !m_nBarriers );
		m_pList = list;
		m_pDevice = device;
		m_Descriptors = descriptors;
		m_Upload = upload;
		m_Memo.Reset();
		// Every segment has different storage, even when it shares the same submission fence and heap.
		m_Constants.mapped = nullptr;
		m_Constants.cursor = 0;
		m_Constants.srv = {};
		m_Constants.stride = 0;
		m_Constants.nativeList = nullptr;
		memset( m_Constants.addresses, 0, sizeof( m_Constants.addresses ) );
		memset( m_Constants.sizes, 0, sizeof( m_Constants.sizes ) );
		for ( auto &entry : m_Constants.entries )
			entry.fence = 0;
		InvalidatePipeline();
		m_Commands.m_pChunkContext = this;
		m_Commands.m_pfnAcquireChunk = []( void *ctx )
		{
			return static_cast<CWorkerRecordingLaneDX12 *>( ctx )->m_Chunk;
		};
		m_Commands.m_pfnFlushChunk = FlushChunk;
		m_bInvalid = false;
	}

	HRESULT End()
	{
		Assert( m_pList );
		FlushBarriers();
		m_Commands.Flush();
		const HRESULT hr = m_pList->Close();
		m_pList = nullptr;
		return m_bInvalid ? E_INVALIDARG : hr;
	}

	// Caller flushes before the next accessing command; Commands() also flushes on acquiring the recorder.
	void Barrier( const D3D12_RESOURCE_BARRIER &barrier )
	{
		m_Barriers[m_nBarriers++] = barrier;
		if ( m_nBarriers == ARRAYSIZE( m_Barriers ) )
			FlushBarriers();
	}

	void FlushBarriers()
	{
		if ( m_nBarriers )
		{
			m_Commands.ResourceBarrier( m_nBarriers, m_Barriers );
			m_nBarriers = 0;
		}
	}

	CCommandRecorderDX12 &Commands()
	{
		Assert( m_pList );
		FlushBarriers();
		return m_Commands;
	}

	void BindPipeline( ID3D12PipelineState *pipeline, UINT stencil )
	{
		Assert( pipeline );
		auto &commands = Commands();
		if ( m_pPipeline != pipeline )
			commands.SetPipelineState( pipeline );
		if ( !m_pPipeline || m_nStencil != stencil )
			commands.OMSetStencilRef( stencil );
		m_pPipeline = pipeline;
		m_nStencil = stencil;
	}

	// Required after an external list command or an explicit pipeline/stencil change through Commands().
	void InvalidatePipeline() { m_pPipeline = nullptr; }

	ID3D12DescriptorHeap *ResourceHeap() const { return m_Descriptors.heap; }

	UINT DescriptorStride() const { return m_Descriptors.stride; }

	DescriptorRangeDX12 TakeDescriptors( uint32_t count ) { return m_Descriptors.Take( count ); }

	UploadSliceDX12 TakeUpload( size_t size, size_t alignment ) { return m_Upload.Take( size, alignment ); }

	// Sources are captured/pinned by the producer. In particular, no worker interns samplers or resolves texture state.
	DescriptorRangeDX12 Bindings( CapturedBindingKeyDX12 key, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE *sources )
	{
		if ( DescriptorRangeDX12 match = m_Memo.Find( key ); match.count )
		{
			Assert( match.count == count );
			return match;
		}
		const DescriptorRangeDX12 range = TakeDescriptors( count );
		if ( range.count )
		{
			// CPU writes to disjoint destination ranges are independent, even on the same descriptor heap.
			m_pDevice->CopyDescriptors( 1, &range.cpu, &count, count, sources, nullptr,
			    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
			m_Memo.Store( key, range );
		}
		return range;
	}

private:
	static void FlushChunk( void *ctx, unsigned char *data, size_t bytes )
	{
		auto &lane = *static_cast<CWorkerRecordingLaneDX12 *>( ctx );
		// Provider callbacks are ordered submission-owner work, never worker-segment work.
		if ( lane.m_Commands.ChunkHasExternal() )
		{
			Assert( false );
			lane.m_bInvalid = true;
			return;
		}
		lane.m_Commands.Replay( lane.m_pList, lane.m_pDevice, data, bytes, lane.m_Constants, true );
	}

	CCommandRecorderDX12 m_Commands;
	CCommandRecorderDX12::ConstantState m_Constants;
	DescriptorSliceDX12 m_Descriptors;
	UploadSliceDX12 m_Upload;
	CLaneBindingMemoDX12 m_Memo;
	ID3D12GraphicsCommandList *m_pList = nullptr;
	ID3D12Device *m_pDevice = nullptr;
	ID3D12PipelineState *m_pPipeline = nullptr;
	UINT m_nStencil = 0;
	D3D12_RESOURCE_BARRIER m_Barriers[16];
	UINT m_nBarriers = 0;
	bool m_bInvalid = false;
	alignas( 8 ) unsigned char m_Chunk[CCommandRecorderDX12::kChunkBytes];
};
} // namespace shaderapidx12

#endif // COMMAND_RECORDER_DX12_H
