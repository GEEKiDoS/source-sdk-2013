// Admission-only views of model bytes; never retained by a prepared generation.
#pragma once

#include "studio_internal.h"
#include "optimize.h"

namespace studio
{
class CStudioBytes
{
public:
	CStudioBytes( const void *pData, size_t size ) : m_pData( static_cast<const byte *>( pData ) ), m_Size( size ) {}

	const byte *Span( const void *pOwner, int offset, size_t size ) const
	{
		const auto owner = static_cast<const byte *>( pOwner ) - m_pData;
		if ( owner < 0 || size_t( owner ) > m_Size )
			return nullptr;
		// Compilers may leave an arbitrary relative offset when the count is zero.
		if ( size == 0 )
			return m_pData + owner;
		const auto start = owner + offset;
		return start >= 0 && size_t( start ) <= m_Size && size <= m_Size - start ? m_pData + start : nullptr;
	}

	template <typename T>
	const T *Array( const void *pOwner, int offset, int count = 1 ) const
	{
		if ( count < 0 || ( count > 0 && offset == 0 ) )
			return nullptr;
		return reinterpret_cast<const T *>( Span( pOwner, offset, sizeof( T ) * count ) );
	}

	const char *String( const void *pOwner, int offset ) const
	{
		const byte *p = offset ? Span( pOwner, offset, 1 ) : nullptr;
		return p && memchr( p, 0, m_Size - ( p - m_pData ) ) ? reinterpret_cast<const char *>( p ) : nullptr;
	}

private:
	const byte *m_pData;
	size_t m_Size;
};

struct CVtxLayout
{
	int m_GroupStride, m_StripStride;

	const OptimizedModel::StripGroupHeader_t &Group( const OptimizedModel::MeshHeader_t &mesh, int index ) const
	{
		const auto *p = reinterpret_cast<const byte *>( &mesh ) + mesh.stripGroupHeaderOffset;
		return *reinterpret_cast<const OptimizedModel::StripGroupHeader_t *>( p + size_t( index ) * m_GroupStride );
	}

	const OptimizedModel::StripHeader_t &Strip( const OptimizedModel::StripGroupHeader_t &group, int index ) const
	{
		const auto *p = reinterpret_cast<const byte *>( &group ) + group.stripOffset;
		return *reinterpret_cast<const OptimizedModel::StripHeader_t *>( p + size_t( index ) * m_StripStride );
	}
};

const OptimizedModel::FileHeader_t *ValidateVtx( const studiohdr_t &hdr, const void *pData, size_t size,
                                                 CVtxLayout &layout );
IMaterial *FindModelMaterial( const studiohdr_t &hdr, const char *pName );
} // namespace studio
