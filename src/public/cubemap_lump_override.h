//========= Copyright Valve Corporation, All rights reserved. ============//
#ifndef CUBEMAP_LUMP_OVERRIDE_H
#define CUBEMAP_LUMP_OVERRIDE_H

#include "shadowmap_bsp.h"

namespace cubemap_override
{
// The .light BSP directory holds the actual replacement lumps. This game lump ties
// that complete set to the decoded original BSP and to the exact replacement bytes.
constexpr uint32 kGameLump = 'cubo'; // same on-disk ordering as rshd and sprp
constexpr uint32 kVersion = 1;
constexpr int kMaxLumps = 6;
constexpr char kPatchPrefix[] = "restir_cube_";

struct Lump
{
	uint32 id, version, originalBytes, originalCRC32, bytes, crc32;
};
struct Directory
{
	uint32 count;
	Lump lumps[kMaxLumps]; // sorted by ID; unused records are zero

	const Lump *Find( uint32 id ) const
	{
		for ( uint32 i = 0; i < count; ++i ) if ( lumps[i].id == id ) return lumps + i;
		return nullptr;
	}
};
static_assert( sizeof( Directory ) == 148, "cubemap override wire layout" );

inline uint32 MaxBytes( uint32 id )
{
	switch ( id )
	{
	case LUMP_FACES: case LUMP_FACES_HDR: return MAX_MAP_FACES * sizeof( dface_t );
	case LUMP_TEXINFO: return MAX_MAP_TEXINFO * sizeof( texinfo_t );
	case LUMP_TEXDATA: return MAX_MAP_TEXDATA * sizeof( dtexdata_t );
	case LUMP_TEXDATA_STRING_TABLE: return MAX_MAP_TEXDATA_STRING_TABLE * sizeof( int );
	case LUMP_TEXDATA_STRING_DATA: return MAX_MAP_TEXDATA_STRING_DATA;
	default: return 0;
	}
}

// Absence is valid for existing sidecars. A present but malformed set is never partial.
inline bool ReadDirectory( ShadowMapBspReadFn read, void *context, const ShadowMapBspLumpInfo (&table)[HEADER_LUMPS], Directory &out )
{
	out = {};
	const auto &game = table[LUMP_GAME_LUMP];
	if ( !game.filelen ) return true;
	uint32 count;
	if ( game.uncompressedSize || game.filelen < sizeof( count ) || !read( context, game.fileofs, sizeof( count ), &count ) ||
		count > 256 || sizeof( count ) + count * sizeof( dgamelump_t ) > game.filelen ) return false;
	const uint64 start = uint64( game.fileofs ) + sizeof( count ) + count * sizeof( dgamelump_t );
	const uint64 end = uint64( game.fileofs ) + game.filelen;
	bool found = false;
	for ( uint32 i = 0; i < count; ++i )
	{
		dgamelump_t entry;
		if ( !read( context, game.fileofs + sizeof( count ) + i * sizeof( entry ), sizeof( entry ), &entry ) ) return false;
		if ( uint32( entry.id ) != kGameLump ) continue;
		if ( found || entry.flags || entry.version != kVersion || entry.fileofs < 0 || entry.filelen != sizeof( out ) ||
			uint64( entry.fileofs ) < start || uint64( entry.fileofs ) + sizeof( out ) > end ||
			!read( context, entry.fileofs, sizeof( out ), &out ) ) return false;
		found = true;
	}
	if ( !found ) return true;
	if ( out.count < 5 || out.count > kMaxLumps ) return false;
	for ( uint32 i = 0; i < out.count; ++i )
	{
		const Lump &r = out.lumps[i];
		const uint32 limit = MaxBytes( r.id );
		if ( !limit || ( i && out.lumps[i-1].id >= r.id ) || !r.originalBytes || r.bytes < r.originalBytes || r.bytes > limit ) return false;
		const bool face = r.id == LUMP_FACES || r.id == LUMP_FACES_HDR;
		const auto &l = table[r.id];
		if ( r.version != ( face ? uint32( LUMP_FACES_VERSION ) : 0u ) || ( face && r.bytes != r.originalBytes ) ||
			l.version != r.version || l.filelen != r.bytes || l.uncompressedSize || l.fileofs < sizeof( dheader_t ) || ( l.fileofs & 3 ) ) return false;
		for ( uint32 j = 0; j < HEADER_LUMPS; ++j )
		{
			const auto &other = table[j];
			if ( j != r.id && other.filelen && uint64( l.fileofs ) < uint64( other.fileofs ) + other.filelen &&
				uint64( other.fileofs ) < uint64( l.fileofs ) + l.filelen ) return false;
		}
	}
	return out.Find( LUMP_FACES_HDR ) && out.Find( LUMP_TEXINFO ) && out.Find( LUMP_TEXDATA ) &&
		out.Find( LUMP_TEXDATA_STRING_TABLE ) && out.Find( LUMP_TEXDATA_STRING_DATA );
}
}
#endif
