// Manage stable packet, mesh and pinned render-data storage across frames.
#include "frame_pool.h"
#include "mod_core.h"
#include "winlite.h"
#include <new>

namespace materialsystem_mod
{
namespace
{
// Commit in Windows allocation-granularity chunks. Reservations are reusable, not limits:
// a request that won't fit starts another block, including a contiguous oversized request.
constexpr size_t kCommitBytes = 64 * 1024;

constexpr size_t RoundUp( size_t bytes, size_t alignment )
{
	return ( bytes + alignment - 1 ) & ~( alignment - 1 );
}

template <typename T>
const T &Payload( const PacketHeader &header )
{
	return *reinterpret_cast<const T *>( &header + 1 );
}
} // namespace

struct alignas( kRenderDataAlignment ) CFrameArena::Block
{
	Block *m_Next = nullptr;
	size_t m_Reserved, m_Committed = kCommitBytes, m_Used = 0;

	unsigned char *Bytes() { return reinterpret_cast<unsigned char *>( this + 1 ); }
};

CFrameArena::~CFrameArena()
{
	while ( m_First )
	{
		Block *block = m_First;
		m_First = block->m_Next;
		VirtualFree( block, 0, MEM_RELEASE );
	}
}

void *CFrameArena::Allocate( size_t bytes, size_t alignment )
{
	Assert( bytes && alignment && !( alignment & ( alignment - 1 ) ) );
	Block **link = m_Current ? &m_Current : &m_First;
	for ( ;; )
	{
		Block *block = *link;
		if ( !block )
		{
			const size_t reserve = Max( m_Reservation, RoundUp( sizeof( Block ) + bytes + alignment, kCommitBytes ) );
			void *base = VirtualAlloc( nullptr, reserve, MEM_RESERVE, PAGE_NOACCESS );
			if ( !base || !VirtualAlloc( base, kCommitBytes, MEM_COMMIT, PAGE_READWRITE ) )
				Error( "MaterialSystem: could not reserve %zu bytes of frame storage\n", reserve );
			*link = block = new ( base ) Block{ nullptr, reserve };
		}
		const uintptr_t base = reinterpret_cast<uintptr_t>( block->Bytes() );
		const size_t offset = RoundUp( base + block->m_Used, alignment ) - base;
		const size_t end = sizeof( Block ) + offset + bytes;
		if ( end <= block->m_Reserved )
		{
			if ( end > block->m_Committed )
			{
				const size_t committed = RoundUp( end, kCommitBytes );
				if ( !VirtualAlloc( reinterpret_cast<unsigned char *>( block ) + block->m_Committed,
				         committed - block->m_Committed, MEM_COMMIT, PAGE_READWRITE ) )
					Error( "MaterialSystem: could not commit %zu bytes of frame storage\n", committed );
				block->m_Committed = committed;
			}
			m_Current = block;
			block->m_Used = offset + bytes;
			return block->Bytes() + offset;
		}
		link = &block->m_Next;
	}
}

void CFrameArena::Reserve( size_t bytes, size_t alignment )
{
	Block *current = m_Current;
	const size_t used = current ? current->m_Used : 0;
	Allocate( bytes, alignment );
	m_Current->m_Used = m_Current == current ? used : 0;
	m_Current = current;
}

void CFrameArena::Reset()
{
	for ( Block *block = m_First; block; block = block->m_Next )
		block->m_Used = 0;
	m_Current = m_First;
}

bool CFrameArena::Contains( const void *address, size_t bytes ) const
{
	const uintptr_t value = reinterpret_cast<uintptr_t>( address );
	for ( Block *block = m_First; block; block = block->m_Next )
	{
		const size_t offset = value - reinterpret_cast<uintptr_t>( block->Bytes() );
		if ( offset < block->m_Used && bytes <= block->m_Used - offset )
			return true;
	}
	return false;
}

struct CFrameRenderData::Generation
{
	Generation *m_Next;
	CFrameArena m_Data{ 64 * 1024 * 1024 };
	CInterlockedInt m_Pins{ 0 };
	bool m_Active = true;
};

CFrameRenderData::~CFrameRenderData()
{
	Assert( m_References == 0 );
	while ( m_First )
	{
		Generation *generation = m_First;
		m_First = generation->m_Next;
		Assert( generation->m_Pins == 0 );
		generation->~Generation();
		VirtualFree( generation, 0, MEM_RELEASE );
	}
}

void *CFrameRenderData::Lock( Generation *&generation, size_t bytes )
{
	if ( !generation )
	{
		if ( m_References == 0 )
		{
			for ( Generation *candidate = m_First; candidate; candidate = candidate->m_Next )
			{
				if ( !candidate->m_Active && candidate->m_Pins == 0 )
				{
					candidate->m_Data.Reset();
					candidate->m_Active = true;
					generation = candidate;
					break;
				}
			}
		}
		if ( !generation )
		{
			void *memory = VirtualAlloc( nullptr, sizeof( Generation ), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE );
			if ( !memory )
				Error( "MaterialSystem: could not allocate a render-data generation\n" );
			m_First = generation = new ( memory ) Generation{ m_First };
		}
	}
	AddPin( *generation );
	return generation->m_Data.Allocate( Max( bytes, size_t( 1 ) ), kRenderDataAlignment );
}

CFrameRenderData::Generation *CFrameRenderData::Find( const void *address, size_t bytes ) const
{
	const bool contextPinned = m_References != 0;
	for ( Generation *generation = m_First; generation; generation = generation->m_Next )
	{
		if ( ( generation->m_Active || generation->m_Pins != 0 || contextPinned ) &&
		    generation->m_Data.Contains( address, bytes ) )
			return generation;
	}
	return nullptr;
}

void CFrameRenderData::Recycle( Generation *&generation )
{
	if ( !generation )
		return;
	if ( generation->m_Pins == 0 && m_References == 0 )
	{
		generation->m_Data.Reset();
		return;
	}
	generation->m_Active = false;
	generation = nullptr;
}

void CFrameRenderData::AddRef()
{
	++m_References;
}

void CFrameRenderData::Release()
{
	Assert( m_References > 0 );
	--m_References;
}

void CFrameRenderData::AddPin( Generation &generation )
{
	++generation.m_Pins;
}

void CFrameRenderData::Unpin( Generation &generation )
{
	Assert( generation.m_Pins > 0 );
	--generation.m_Pins;
}

struct CFrameSlot::Reference
{
	Reference *next;
	void *value;
	void ( *release )( void * );
};

CFrameSlot::~CFrameSlot()
{
	// Only an unsubmitted context can still have pending packets at destruction.
	Consume( []( const PacketHeader &header, void * )
	    {
		    if ( header.tag == PacketTag::Invoke )
			    Payload<packet::Invoke>( header ).functor->Release();
	    },
	    nullptr );
	Recycle();
}

void CFrameSlot::Retain( void *value, void ( *release )( void * ) )
{
	m_Refs = new ( m_Geometry.Allocate( sizeof( Reference ), alignof( Reference ) ) ) Reference{ m_Refs, value, release };
}

void CFrameSlot::ReserveComputePackets()
{
	// Reserve view headroom without consuming FIFO or reference space.
	m_Packets.Reserve( 128 * 1024, kPacketAlignment );
	m_Geometry.Reserve( 64 * 1024, alignof( Reference ) );
}

bool CFrameSlot::HasPending() const
{
	const auto *block = m_ReadBlock ? m_ReadBlock : m_Packets.First();
	return block && ( block != m_Packets.Last() || m_ReadOffset < block->m_Used );
}

void CFrameSlot::Consume( void ( *visit )( const PacketHeader &, void * ), void *context )
{
	auto *block = m_ReadBlock ? m_ReadBlock : m_Packets.First();
	while ( block )
	{
		while ( m_ReadOffset < block->m_Used )
		{
			const auto &header = *reinterpret_cast<const PacketHeader *>( block->Bytes() + m_ReadOffset );
			visit( header, context );
			m_ReadOffset += header.size;
		}
		m_ReadBlock = block;
		if ( block == m_Packets.Last() )
			break;
		block = block->m_Next;
		m_ReadOffset = 0;
	}
}

void CFrameSlot::Recycle()
{
	Assert( !HasPending() );
	while ( m_Refs )
	{
		Reference *ref = m_Refs;
		m_Refs = ref->next;
		ref->release( ref->value );
	}
	m_RenderData.Recycle( m_DataGeneration );
	m_Packets.Reset();
	m_Geometry.Reset();
	m_Meshes.Reset();
	m_ReadBlock = nullptr;
	m_ReadOffset = 0;
}

void *AppendPacket( CFrameSlot &slot, PacketTag tag, size_t payloadSize )
{
	const size_t size = RoundUp( sizeof( PacketHeader ) + payloadSize, kPacketAlignment );
	Assert( size <= UINT32_MAX );
	void *memory = slot.m_Packets.Allocate( size, kPacketAlignment );
	return new ( memory ) PacketHeader{ tag, static_cast<uint32>( size ) } + 1;
}

void *AllocateGeometry( CFrameSlot &slot, size_t size, size_t alignment )
{
	return size ? slot.m_Geometry.Allocate( size, alignment ) : nullptr;
}

FrameSpan CopyFrameBytes( CFrameSlot &slot, const void *data, size_t size, size_t alignment )
{
	if ( !size )
		return {};
	void *destination = AllocateGeometry( slot, size, alignment );
	memcpy( destination, data, size );
	return { destination, size };
}

FrameSpan PinOrCopyFrameBytes( CFrameSlot &slot, const void *data, size_t size, size_t alignment )
{
	if ( size && !( reinterpret_cast<uintptr_t>( data ) & ( alignment - 1 ) ) )
	{
		if ( auto *generation = slot.m_RenderData.Find( data, size ) )
		{
			CFrameRenderData::AddPin( *generation );
			slot.Retain( generation, []( void *p )
			    {
				    CFrameRenderData::Unpin(
				        *static_cast<CFrameRenderData::Generation *>( p ) );
			    } );
			return { data, size };
		}
	}
	return CopyFrameBytes( slot, data, size, alignment );
}

void RetainPacketMaterial( CFrameSlot &slot, IMaterial *material )
{
	if ( material )
	{
		RetainMaterial( material );
		slot.Retain( material, []( void *p )
		    {
			    ReleaseMaterial( static_cast<IMaterial *>( p ) );
		    } );
	}
}

void RetainPacketTexture( CFrameSlot &slot, ITexture *texture )
{
	if ( texture )
	{
		RetainTexture( texture );
		slot.Retain( texture, []( void *p )
		    {
			    ReleaseTexture( static_cast<ITexture *>( p ) );
		    } );
	}
}

void *LockFrameRenderData( size_t size )
{
	CFrameSlot &slot = ProducerFrame();
	return slot.m_RenderData.Lock( slot.m_DataGeneration, size );
}

void UnlockFrameRenderData( void *data )
{
	ReleaseFrameRenderData( data );
}

bool IsFrameRenderData( const void *data )
{
	return !data || ProducerRenderData().Find( data );
}

void AddRefFrameRenderData( const void *data )
{
	auto *generation = ProducerRenderData().Find( data );
	Assert( generation );
	CFrameRenderData::AddPin( *generation );
}

void ReleaseFrameRenderData( const void *data )
{
	auto *generation = ProducerRenderData().Find( data );
	Assert( generation );
	CFrameRenderData::Unpin( *generation );
}

void AddRefContextRenderData( CMatRenderContext &context )
{
	context.AddRefRenderData();
}

void ReleaseContextRenderData( CMatRenderContext &context )
{
	context.ReleaseRenderData();
}
} // namespace materialsystem_mod
