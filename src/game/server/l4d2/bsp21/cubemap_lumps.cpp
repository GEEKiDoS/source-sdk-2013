//========= Copyright Valve Corporation, All rights reserved. ============//
// Included by cubemap_runtime.cpp. Validate the complete sidecar group against
// the active map, not a second resolution of its BSP name.
struct CubemapPatchSet
{
	struct Entry { int name, text, bytes; };
	CUtlVector< Entry > entries;
	CUtlVector< uint8 > data;

	const char *String( int offset ) const { return reinterpret_cast< const char * >( data.Base() + offset ); }
	void Add( const char *name, const uint8 *text, int bytes )
	{
		const int nameOffset = data.AddMultipleToTail( int( strlen( name ) ) + 1, reinterpret_cast< const uint8 * >( name ) );
		const int textOffset = data.AddMultipleToTail( bytes, text );
		entries.AddToTail( { nameOffset, textOffset, bytes } );
	}
	void Swap( CubemapPatchSet &other ) { entries.Swap( other.entries ); data.Swap( other.data ); }
	bool Copy( const char *name, CUtlVector< uint8 > &out ) const
	{
		int lo = 0, hi = entries.Count();
		while ( lo < hi )
		{
			const int mid = lo + ( hi - lo ) / 2;
			const Entry &entry = entries[mid];
			const int order = strcmp( String( entry.name ), name );
			if ( !order ) { out.AddMultipleToTail( entry.bytes, data.Base() + entry.text ); return true; }
			if ( order < 0 ) lo = mid + 1;
			else hi = mid;
		}
		return false;
	}
};

namespace cubemap_runtime_lumps
{
struct Source
{
	FileHandle_t file;
	const uint8 *queued;
	uint32 size;

	static bool ReadAt( void *context, uint32 offset, uint32 bytes, void *out )
	{
		const Source &source = *static_cast< const Source * >( context );
		if ( !Bsp21Range( offset, bytes, source.size ) ) return false;
		if ( !bytes ) return true;
		if ( !source.queued ) return ReadMountedAt( source.file, offset, out, bytes );
		memcpy( out, source.queued + offset, bytes );
		return true;
	}

	const uint8 *Lump( const ShadowMapBspLumpInfo &lump, uint32 bytes, CUtlVector< uint8 > &storage, uint32 *crc = nullptr )
	{
		if ( lump.fileofs < sizeof( dheader_t ) || ( lump.fileofs & 3 ) || !Bsp21Range( lump.fileofs, lump.filelen, size ) ) return nullptr;
		if ( queued && !lump.uncompressedSize )
		{
			if ( lump.filelen != bytes ) return nullptr;
			const uint8 *data = queued + lump.fileofs;
			if ( crc ) *crc = ShadowMap_CRC32( data, bytes );
			return data;
		}
		storage.SetCount( bytes );
		return cubemap_sidecar::DecodeLump( ReadAt, this, lump, bytes, crc, storage.Base() ) ? storage.Base() : nullptr;
	}
};

struct Payload
{
	const uint8 *original = nullptr;
	CUtlVector< uint8 > originalStorage, replacement;
};

template <typename T>
bool SameExcept( const T &a, const T &b, size_t offset, size_t bytes )
{
	const uint8 *p = reinterpret_cast< const uint8 * >( &a );
	const uint8 *q = reinterpret_cast< const uint8 * >( &b );
	const size_t tail = offset + bytes;
	return !memcmp( p, q, offset ) && !memcmp( p + tail, q + tail, sizeof( T ) - tail );
}

const char *MaterialName( const uint8 *names, uint32 bytes, int offset )
{
	if ( uint32( offset ) >= bytes ) return nullptr;
	const char *name = reinterpret_cast< const char * >( names + offset );
	return *name && memchr( name, 0, MIN( bytes - offset, uint32( TEXTURE_NAME_LENGTH ) ) ) ? name : nullptr;
}

bool Index( const char *&p, int count, int &value )
{
	if ( *p < '0' || *p > '9' || ( *p == '0' && p[1] >= '0' && p[1] <= '9' ) ) return false;
	value = 0;
	do
	{
		value = value * 10 + ( *p++ - '0' );
		if ( value >= count ) return false;
	} while ( *p >= '0' && *p <= '9' );
	return true;
}

bool ReadPatch( const CubemapSidecar &state, cubemap_sidecar::DiskFile &file, const char *name, const char *original,
	const char *mapBase, const dcubemapsample_t &sample, CubemapPatchSet &patches )
{
	char path[MAX_PATH], include[MAX_PATH];
	const int pathBytes = V_snprintf( path, sizeof( path ), "materials/%s.vmt", name );
	if ( pathBytes < 0 || pathBytes >= int( sizeof( path ) ) || !cubemap_sidecar::Normalize( original, strlen( original ), include ) ) return false;
	// Prove this is the baker's one-key Patch, rather than a new shader or a
	// redirect to an arbitrary include. Preserve the original path's case.
	for ( size_t i = 0; original[i]; ++i ) include[i] = original[i] == '\\' ? '/' : original[i];
	char expected[2 * MAX_PATH];
	const int bytes = V_snprintf( expected, sizeof( expected ),
		"\"Patch\"\n{\n\t\"include\" \"materials/%s.vmt\"\n\t\"insert\"\n\t{\n\t\t\"$envmap\" \"maps/%s/c%d_%d_%d\"\n\t}\n}\n",
		include, mapBase, sample.origin[0], sample.origin[1], sample.origin[2] );
	if ( bytes <= 0 || bytes >= int( sizeof( expected ) ) ) return false;
	const int index = state.Find( path );
	if ( index < 0 ) return false;
	const auto &entry = state.entries[index];
	uint8 text[sizeof( expected )];
	if ( entry.zip.compressionMethod != ZIP_COMPRESSION_NONE || entry.zip.uncompressedSize != uint32( bytes ) ||
		!cubemap_sidecar::DiskFile::ReadAt( &file, state.pakOffset + entry.dataOffset, bytes, text ) ||
		memcmp( expected, text, bytes ) || ShadowMap_CRC32( text, bytes ) != entry.zip.crc32 ) return false;
	patches.Add( path, text, bytes );
	return true;
}

bool Validate( const CubemapSidecar &state, cubemap_sidecar::DiskFile &file, Source &source,
	Payload ( &payloads )[cubemap_override::kMaxLumps], CubemapPatchSet &patches )
{
	using namespace cubemap_override;
	const Directory &directory = state.overrides;
	ShadowMapBspLumpInfo original[HEADER_LUMPS];
	uint32 offset, bytes, version, flags;
	bool compressed;
	if ( !ShadowMap_ReadBspDirectory( Source::ReadAt, &source, original, offset, bytes, version, compressed, flags ) ||
		( original[LUMP_FACES].filelen != 0 ) != ( directory.Find( LUMP_FACES ) != nullptr ) ) return false;

	for ( uint32 i = 0; i < directory.count; ++i )
	{
		const Lump &r = directory.lumps[i];
		const auto &lump = original[r.id];
		uint32 crc;
		Payload &payload = payloads[i];
		if ( lump.version != r.version || ( lump.uncompressedSize ? lump.uncompressedSize : lump.filelen ) != r.originalBytes ) return false;
		payload.original = source.Lump( lump, r.originalBytes, payload.originalStorage, &crc );
		if ( !payload.original || crc != r.originalCRC32 ) return false;
		payload.replacement.SetCount( r.bytes );
		if ( !cubemap_sidecar::DiskFile::ReadAt( &file, state.overrideOffsets[i], r.bytes, payload.replacement.Base() ) ||
			ShadowMap_CRC32( payload.replacement.Base(), r.bytes ) != r.crc32 ) return false;
	}
	const Lump &ti = *directory.Find( LUMP_TEXINFO ), &td = *directory.Find( LUMP_TEXDATA );
	const Lump &st = *directory.Find( LUMP_TEXDATA_STRING_TABLE ), &sd = *directory.Find( LUMP_TEXDATA_STRING_DATA );
	if ( ti.originalBytes % sizeof( texinfo_t ) || ti.bytes % sizeof( texinfo_t ) || ti.bytes == ti.originalBytes ||
		td.originalBytes % sizeof( dtexdata_t ) || td.bytes % sizeof( dtexdata_t ) || td.bytes == td.originalBytes ||
		st.originalBytes % sizeof( int ) || st.bytes % sizeof( int ) || sd.bytes == sd.originalBytes ||
		( td.bytes - td.originalBytes ) / sizeof( dtexdata_t ) != ( st.bytes - st.originalBytes ) / sizeof( int ) ) return false;
	for ( const Lump *r : { &ti, &td, &st, &sd } )
	{
		const Payload &p = payloads[r - directory.lumps];
		if ( memcmp( p.original, p.replacement.Base(), r->originalBytes ) ) return false;
	}

	const auto &models = original[LUMP_MODELS], &cubemaps = original[LUMP_CUBEMAPS];
	const uint32 modelBytes = models.uncompressedSize ? models.uncompressedSize : models.filelen;
	const uint32 sampleBytes = cubemaps.uncompressedSize ? cubemaps.uncompressedSize : cubemaps.filelen;
	if ( !modelBytes || modelBytes % sizeof( dmodel_t ) || modelBytes > MAX_MAP_MODELS * sizeof( dmodel_t ) ||
		!sampleBytes || sampleBytes % sizeof( dcubemapsample_t ) || sampleBytes > MAX_MAP_CUBEMAPSAMPLES * sizeof( dcubemapsample_t ) ) return false;
	CUtlVector< uint8 > modelStorage, sampleStorage;
	const auto *world = reinterpret_cast< const dmodel_t * >( source.Lump( models, modelBytes, modelStorage ) );
	const auto *samples = reinterpret_cast< const dcubemapsample_t * >( source.Lump( cubemaps, sampleBytes, sampleStorage ) );
	if ( !world || !samples || world->firstface < 0 || world->numfaces <= 0 ) return false;

	const int originalInfo = ti.originalBytes / sizeof( texinfo_t ), infoCount = ti.bytes / sizeof( texinfo_t );
	const int originalData = td.originalBytes / sizeof( dtexdata_t ), dataCount = td.bytes / sizeof( dtexdata_t );
	const int originalStrings = st.originalBytes / sizeof( int );
	const auto *info = reinterpret_cast< const texinfo_t * >( payloads[&ti - directory.lumps].replacement.Base() );
	const auto *texdata = reinterpret_cast< const dtexdata_t * >( payloads[&td - directory.lumps].replacement.Base() );
	const auto *names = reinterpret_cast< const int * >( payloads[&st - directory.lumps].replacement.Base() );
	const uint8 *strings = payloads[&sd - directory.lumps].replacement.Base();
	CUtlVector< uint8 > usedInfo;
	usedInfo.SetCount( infoCount - originalInfo );
	memset( usedInfo.Base(), 0, usedInfo.Count() );
	CUtlVector< int > cloneSource;
	cloneSource.SetCount( dataCount - originalData );
	std::fill_n( cloneSource.Base(), cloneSource.Count(), -1 );
	constexpr int skipped = SURF_SKY | SURF_SKY2D | SURF_WARP | SURF_TRANS | SURF_NODRAW | SURF_HINT | SURF_SKIP | SURF_TRIGGER | SURF_HITBOX;
	for ( uint32 id : { uint32( LUMP_FACES ), uint32( LUMP_FACES_HDR ) } )
	{
		const Lump *r = directory.Find( id );
		if ( !r ) continue;
		const int count = r->bytes / sizeof( dface_t );
		if ( r->bytes % sizeof( dface_t ) || !Bsp21Range( world->firstface, world->numfaces, count ) ) return false;
		const Payload &p = payloads[r - directory.lumps];
		const auto *old = reinterpret_cast< const dface_t * >( p.original );
		const auto *next = reinterpret_cast< const dface_t * >( p.replacement.Base() );
		for ( int i = 0; i < count; ++i )
		{
			const int a = old[i].texinfo, b = next[i].texinfo;
			if ( a == b )
			{
				if ( memcmp( old + i, next + i, sizeof( dface_t ) ) ) return false;
				continue;
			}
			if ( i < world->firstface || i >= world->firstface + world->numfaces || a < 0 || a >= originalInfo ||
				b < originalInfo || b >= infoCount || ( info[a].flags & skipped ) ||
				!SameExcept( old[i], next[i], offsetof( dface_t, texinfo ), sizeof( old[i].texinfo ) ) ||
				!SameExcept( info[a], info[b], offsetof( texinfo_t, texdata ), sizeof( info[a].texdata ) ) ) return false;
			const int oldData = info[a].texdata, newData = info[b].texdata;
			if ( oldData < 0 || oldData >= originalData || newData < originalData || newData >= dataCount ) return false;
			int &base = cloneSource[newData - originalData];
			if ( base != -1 && base != oldData ) return false;
			base = oldData;
			usedInfo[b - originalInfo] = 1;
		}
	}
	for ( int i = 0; i < usedInfo.Count(); ++i ) if ( !usedInfo[i] ) return false;

	char mapBase[MAX_PATH], generated[MAX_PATH];
	V_StripExtension( strrchr( state.bsp, '/' ) + 1, mapBase, sizeof( mapBase ) );
	const int prefixBytes = V_snprintf( generated, sizeof( generated ), "maps/%s/%s", mapBase, kPatchPrefix );
	if ( prefixBytes <= 0 || prefixBytes >= int( sizeof( generated ) ) ) return false;
	// An approved name must not shadow any original texdata's material.
	for ( int i = 0; i < originalData; ++i )
	{
		const int nName = texdata[i].nameStringTableID;
		if ( nName < 0 || nName >= originalStrings ) return false;
		const char *pMaterial = MaterialName( strings, sd.originalBytes, names[nName] );
		char canonical[MAX_PATH];
		if ( pMaterial && cubemap_sidecar::Normalize( pMaterial, strlen( pMaterial ), canonical ) &&
			!strncmp( canonical, generated, prefixBytes ) ) return false;
	}
	uint32 cursor = sd.originalBytes;
	for ( int i = originalData; i < dataCount; ++i )
	{
		const int base = cloneSource[i - originalData];
		const int stringIndex = originalStrings + i - originalData;
		if ( base < 0 || texdata[i].nameStringTableID != stringIndex || uint32( names[stringIndex] ) != cursor ||
			!SameExcept( texdata[i], texdata[base], offsetof( dtexdata_t, nameStringTableID ), sizeof( texdata[i].nameStringTableID ) ) ) return false;
		const int oldName = texdata[base].nameStringTableID;
		if ( oldName < 0 || oldName >= originalStrings ) return false;
		const char *oldMaterial = MaterialName( strings, sd.originalBytes, names[oldName] );
		const char *name = MaterialName( strings, sd.bytes, cursor );
		if ( !oldMaterial || !name || strncmp( name, generated, prefixBytes ) ) return false;
		const char *suffix = name + prefixBytes;
		int oldIndex, sample;
		if ( !Index( suffix, originalData, oldIndex ) || oldIndex != base || *suffix++ != '_' ||
			!Index( suffix, sampleBytes / sizeof( *samples ), sample ) || *suffix ||
			!ReadPatch( state, file, name, oldMaterial, mapBase, samples[sample], patches ) ) return false;
		cursor += uint32( strlen( name ) ) + 1;
	}
	if ( cursor != sd.bytes ) return false;
	std::sort( patches.entries.Base(), patches.entries.Base() + patches.entries.Count(), [&]( const auto &a, const auto &b ) {
		return strcmp( patches.String( a.name ), patches.String( b.name ) ) < 0;
	} );
	for ( int i = 1; i < patches.entries.Count(); ++i )
		if ( !strcmp( patches.String( patches.entries[i-1].name ), patches.String( patches.entries[i].name ) ) ) return false;
	return true;
}
} // namespace cubemap_runtime_lumps
