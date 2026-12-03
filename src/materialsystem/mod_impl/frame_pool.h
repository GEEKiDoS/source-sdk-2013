// Nonmoving producer arenas; only sealed packet bytes are visible to the render owner.
#pragma once

#include "mod_queue.h"

namespace materialsystem_mod
{
class CFrameArena
{
public:
	explicit CFrameArena( size_t reservation ) : m_Reservation( reservation ) {}

	~CFrameArena();
	CFrameArena( const CFrameArena & ) = delete;
	CFrameArena &operator=( const CFrameArena & ) = delete;

	void *Allocate( size_t bytes, size_t alignment );
	void Reserve( size_t bytes, size_t alignment );
	void Reset();
	bool Contains( const void *address, size_t bytes ) const;

	struct Block;

	Block *First() const { return m_First; }

	Block *Last() const { return m_Current; }

private:
	size_t m_Reservation;
	Block *m_First = nullptr, *m_Current = nullptr;
};

// All allocations, pins and recycle decisions belong to the producer. Sealed packets keep a
// generation pinned until the producer has observed completion; replay never touches this list.
class CFrameRenderData
{
public:
	struct Generation;
	~CFrameRenderData();
	void *Lock( Generation *&generation, size_t bytes );
	Generation *Find( const void *address, size_t bytes = 1 ) const;
	void Recycle( Generation *&generation );
	void AddRef();
	void Release();
	static void AddPin( Generation &generation );
	static void Unpin( Generation &generation );

private:
	Generation *m_First = nullptr;
	CInterlockedInt m_References{ 0 }; // SDK context-wide references can be released by a queued functor.
};

struct CFrameSlot
{
	CFrameArena m_Meshes{ 4 * 1024 * 1024 }; // Only producer IMesh wrappers; distinguishes their dual ABI bases.

	explicit CFrameSlot( CFrameRenderData &renderData ) : m_RenderData( renderData ) {}

	~CFrameSlot();
	void Consume( void ( *visit )( const PacketHeader &, void * ), void *context );
	bool HasPending() const;
	void Recycle();
	void Retain( void *value, void ( *release )( void * ) );
	void ReserveComputePackets();

	CFrameArena m_Packets{ 16 * 1024 * 1024 };
	CFrameArena m_Geometry{ 64 * 1024 * 1024 };
	CFrameRenderData &m_RenderData;
	CFrameRenderData::Generation *m_DataGeneration = nullptr;

private:
	struct Reference;
	Reference *m_Refs = nullptr;
	CFrameArena::Block *m_ReadBlock = nullptr;
	size_t m_ReadOffset = 0;
};

// Resolve while producing; do not take the address of mutable state in a packet.
CFrameRenderData &ProducerRenderData();
} // namespace materialsystem_mod
