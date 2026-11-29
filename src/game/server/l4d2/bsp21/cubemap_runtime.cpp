//========= Copyright Valve Corporation, All rights reserved. ============//
// Included by adapter.cpp after cubemap_sidecar.cpp. Only client world loads
// publish an overlay; the BSP, its embedded pak and other .light readers keep
// their original filesystem paths.

#include "cubemap_lumps.cpp"

static SRWLOCK g_CubemapRuntimeLock = SRWLOCK_INIT;
static CubemapSidecar g_CubemapRuntimeState;
static CubemapPatchSet g_CubemapRuntimePatches;
static void *g_CubemapWorld;
static char g_CubemapWorldBsp[MAX_PATH];
static volatile LONG g_CubemapBackings;
static thread_local bool g_CubemapOwnsMapHelper;

static void CubemapRuntimeEndLoad()
{
	if ( !g_CubemapOwnsMapHelper ) return;
	g_CubemapOwnsMapHelper = false;
	if ( Engine<int>( 0x69FDA8 ) > 0 ) Function<void (*)()>( 0x105210 )();
}

static void CubemapRuntimeClear()
{
	CubemapSidecar old;
	CubemapPatchSet oldPatches;
	AcquireSRWLockExclusive( &g_CubemapRuntimeLock );
	g_CubemapWorld = NULL;
	g_CubemapWorldBsp[0] = 0;
	g_CubemapRuntimeState.Swap( old );
	g_CubemapRuntimePatches.Swap( oldPatches );
	ReleaseSRWLockExclusive( &g_CubemapRuntimeLock );
}

static bool CubemapRuntimeCanRetire()
{
	// A native CMemoryFileHandle can keep a server-owned backing alive even
	// after the short-lived registration and the map state have been cleared.
	const LONG count = InterlockedCompareExchange( &g_CubemapBackings, 0, 0 );
	if ( !count ) return true;
	BspLog( "REJECT retirement with live cubemap backings=%ld; owner retained", count );
	return false;
}

static bool CubemapRuntimePath( const char *path, char (&canonical)[MAX_PATH] )
{
	if ( !path ) return false;
	for ( unsigned i = 0; i < MAX_PATH; ++i )
	{
		const char c = path[i];
		canonical[i] = c == '\\' ? '/' : ( c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c );
		if ( !c ) return i != 0;
	}
	return false;
}

// Called after the writer publishes a replacement .light. Invalidate the old
// directory even when the replacement cannot be loaded; its offsets are stale.
// Keep the validated VMT snapshot paired with the texinfo in the active world.
// A newly baked binding becomes eligible only on the next world load.
static void CubemapRuntimeRefresh( const char *bsp )
{
	if ( !ThreadInMainThread() ) return;
	char path[MAX_PATH];
	if ( !CubemapRuntimePath( bsp, path ) ) return;
	AcquireSRWLockShared( &g_CubemapRuntimeLock );
	void *world = !strcmp( path, g_CubemapWorldBsp ) ? g_CubemapWorld : NULL;
	ReleaseSRWLockShared( &g_CubemapRuntimeLock );
	if ( !world ) return;

	CubemapSidecar next;
	LoadCubemapSidecar( path, next );
	AcquireSRWLockExclusive( &g_CubemapRuntimeLock );
	if ( world == g_CubemapWorld && !strcmp( path, g_CubemapWorldBsp ) )
		g_CubemapRuntimeState.Swap( next );
	ReleaseSRWLockExclusive( &g_CubemapRuntimeLock );
}

typedef void (*CubemapWorldFn)( void *, void * );
static CubemapWorldFn g_CubemapLoad;

static const uintptr_t kCubemapUnmountReturn = 0xFAB97;
typedef bool ( *CubemapUnmountFn )( void *, const char *, const char * );
static CubemapUnmountFn g_CubemapUnmount;
static bool CubemapRuntimeUnmount( void *self, const char *name, const char *pathID )
{
	if ( !g_Active.load( std::memory_order_acquire ) ) return g_CubemapUnmount( self, name, pathID );
	const void *caller = _ReturnAddress();
	HookCall call;
	// The DX12 bridge already hooks UnloadModel. Scope this to its native
	// world branch's RemoveSearchPath call, after it drops cubemap refs.
	if ( caller == reinterpret_cast<void *>( g_Engine + kCubemapUnmountReturn ) )
		CubemapRuntimeClear();
	return g_CubemapUnmount( self, name, pathID );
}

// Use the pinned filesystem's early memory-file branch to obtain a real native
// handle, including Size/Seek/ReadEx/Close. Give it a private, temporary key;
// unrelated Open/Find/FileExists calls never see a mounted .light pak.
class CubemapBacking final : public CMemoryFileBacking
{
public:
	CubemapBacking( IFileSystem *pFS, CUtlVector< unsigned char > &bytes ) : CubemapBacking( pFS )
	{
		m_Bytes.Swap( bytes );
		m_pData = reinterpret_cast< const char * >( m_Bytes.Base() );
		m_nLength = m_Bytes.Count();
	}
	CubemapBacking( IFileSystem *pFS, const uint8 *pQueueData, int nBytes ) : CubemapBacking( pFS )
	{
		m_pData = reinterpret_cast< const char * >( pQueueData );
		m_nLength = nBytes;
	}
	void AdoptQueuedMap() { m_bOwnsQueuedMap = true; }
	~CubemapBacking() override
	{
		if ( m_bOwnsQueuedMap )
			Function<void (*)( const void * )>( 0x1C7EC0 )( m_pData );
		// Storage belongs to the vector, or to the engine's queue allocator.
		// Do not invoke the base's strdup/optimal-read-buffer deallocators.
		m_pFileName = NULL;
		m_pData = NULL;
	}
	static void operator delete( void *pMemory )
	{
		HookCall call;
		::operator delete( pMemory );
		InterlockedDecrement( &g_CubemapBackings );
	}
private:
	explicit CubemapBacking( IFileSystem *pFS ) : CMemoryFileBacking( pFS )
	{
		InterlockedIncrement( &g_CubemapBackings );
		V_snprintf( m_Key, sizeof( m_Key ), "__bsp21_cubemap_%llx", static_cast<unsigned long long>( reinterpret_cast<uintptr_t>( this ) ) );
		m_pFileName = m_Key;
	}
	bool m_bOwnsQueuedMap = false;
	char m_Key[64];
	CUtlVector<unsigned char> m_Bytes;
};

// OpenEx is IFileSystem slot 69 on pinned filesystem_stdio. Dedicated hosts
// skip all these hooks: they do not download render cubemap VTFs.
typedef FileHandle_t (*CubemapOpenFn)( void *, const char *, const char *, unsigned, const char *, char ** );
static CubemapOpenFn g_CubemapOpen;

static FileHandle_t CubemapOpenBacking( IFileSystem *pFS, CubemapBacking *pBacking, const char *pPathID )
{
	CMemoryFileBacking *pExisting = NULL;
	FileHandle_t hFile = FILESYSTEM_INVALID_HANDLE;
	if ( pFS->RegisterMemoryFile( pBacking, &pExisting ) )
	{
		hFile = g_CubemapOpen( pFS, pBacking->m_pFileName, "rb", 0, pPathID, NULL );
		pFS->UnregisterMemoryFile( pBacking );
	}
	else if ( pExisting )
	{
		// A live backing's address makes normal collisions impossible. Balance
		// the additional ref acquired on collision as well as its registration.
		pFS->UnregisterMemoryFile( pExisting );
		pExisting->Release();
	}
	return hFile;
}

// A rejection leaves every native slot and the queued pointer untouched.
// Once published, each slot has independent native file ownership; the
// original CMapLoadHelper::Shutdown closes them all in slot order.
struct CubemapPendingFiles
{
	BspLumpFile slots[cubemap_override::kMaxLumps] = {};
	~CubemapPendingFiles()
	{
		for ( const BspLumpFile &lump : slots ) if ( lump.file ) Close( lump.file );
	}
};

static const char *CubemapRuntimeBind( const CubemapSidecar &state, CubemapPatchSet &patches )
{
	using namespace cubemap_runtime_lumps;
	char map[MAX_PATH], light[MAX_PATH];
	if ( Engine<int>( 0x69FDA8 ) <= 0 || !Engine<void *>( 0x69FDA0 ) ||
		!cubemap_sidecar::MapPaths( &Engine<char>( 0x69F310 ), map, light ) || strcmp( map, state.bsp ) )
		return "no matching native map helper";

	// Preserve unrelated external map patches (retail c1m1 replaces entities).
	// Reject a conflict with a replacement or its authored probe domain.
	BspLumpFile *pSlots = NativeLumpFiles();
	for ( uint32 i = 0; i < state.overrides.count; ++i )
		if ( pSlots[state.overrides.lumps[i].id].file ) return "conflicting external .lmp override";
	if ( pSlots[LUMP_CUBEMAPS].file ) return "external .lmp replaces cubemap samples";
	IFileSystem *pFS = FileSystem();

	const FileHandle_t hMap = Engine<FileHandle_t>( 0x69FD98 );
	const auto *pQueueData = Engine<const uint8 *>( 0x69ECC0 );
	if ( bool( hMap ) == bool( pQueueData ) ) return "invalid native BSP input";
	const uint32 nMapBytes = pQueueData ? Engine<uint32>( 0x69ECE0 ) : pFS->Size( hMap );
	if ( nMapBytes < sizeof( dheader_t ) || nMapBytes > INT_MAX ) return "invalid native BSP size";

	cubemap_sidecar::DiskFile file;
	Payload payloads[cubemap_override::kMaxLumps];
	Source source = { hMap, pQueueData, nMapBytes };
	if ( !file.Open( state.path ) || !cubemap_sidecar::SameFile( file.info, state.file ) ||
		!Validate( state, file, source, payloads, patches ) ) return "lump identity, clone, or patch validation failed";

	const auto &overrides = state.overrides;
	dheader_t &header = Engine<dheader_t>( 0x69EDF0 );
	CubemapPendingFiles pending;
	for ( uint32 i = 0; i < overrides.count; ++i )
	{
		const auto &r = overrides.lumps[i];
		auto *pBacking = new CubemapBacking( pFS, payloads[i].replacement );
		BspLumpFile &lump = pending.slots[i];
		lump.file = CubemapOpenBacking( pFS, pBacking, "GAME" );
		pBacking->Release();
		if ( !lump.file ) return "could not open native override handle";
		// Each native file contains exactly its validated raw .light chunk.
		// -1 is outside the external .lmp name/index range.
		lump.index = -1;
		lump.header = { 0, int( r.id ), int( r.version ), int( r.bytes ), header.mapRevision };
	}
	if ( pQueueData )
	{
		// Pinned CMapLumpHelper (0xFC790) unconditionally indexes queued
		// memory even when a slot selects a different file. Switch to its
		// native file branch without copying or rewriting the queued prefix.
		auto *pBacking = new CubemapBacking( pFS, pQueueData, int( nMapBytes ) );
		FileHandle_t hPrefix = CubemapOpenBacking( pFS, pBacking, "GAME" );
		if ( hPrefix )
		{
			pBacking->AdoptQueuedMap();
			Function<void (*)( void *, void *, int, int, int )>( 0x28D0E0 )(
				&Engine<char>( 0x69ECC0 ), NULL, 0, 0, 0 );
			Engine<FileHandle_t>( 0x69FD98 ) = hPrefix;
		}
		pBacking->Release();
		if ( !hPrefix ) return "could not open native queued BSP handle";
	}

	AcquireSRWLockExclusive( &g_CubemapRuntimeLock );
	for ( uint32 i = 0; i < overrides.count; ++i )
	{
		const uint32 id = overrides.lumps[i].id;
		pSlots[id] = pending.slots[i];
		pending.slots[i].file = NULL;
		// The helper still consults the original private header's compression
		// field when the selected data came from an override file.
		header.lumps[id].uncompressedSize = 0;
	}
	const int nMaterials = patches.entries.Count();
	g_CubemapRuntimePatches.Swap( patches );
	ReleaseSRWLockExclusive( &g_CubemapRuntimeLock );
	BspTrace( "Cubemap overrides map=%s lumps=%u materials=%d queued=%d",
		state.bsp, overrides.count, nMaterials, pQueueData != NULL );
	return nullptr;
}

static void CubemapRuntimeLoad( void *loader, void *world )
{
	if ( !g_Active.load( std::memory_order_acquire ) ) return g_CubemapLoad( loader, world );
	HookCall call;
	bool bTryOverrides = false;
	// The brush-model dispatcher has already mounted the BSP's native pak.
	{
		const char *pName = Function<const char *(*)( void * )>( 0x28D9C0 )( static_cast< unsigned char * >( world ) + 8 );
		char path[MAX_PATH];
		CubemapSidecar next;
		CubemapPatchSet oldPatches;
		const bool bHavePath = CubemapRuntimePath( pName, path );
		bTryOverrides = bHavePath && LoadCubemapSidecar( path, next ) && next.overrides.count;
		AcquireSRWLockExclusive( &g_CubemapRuntimeLock );
		g_CubemapWorld = bHavePath ? world : NULL;
		if ( bHavePath ) V_strncpy( g_CubemapWorldBsp, path, sizeof( g_CubemapWorldBsp ) );
		else g_CubemapWorldBsp[0] = 0;
		g_CubemapRuntimeState.Swap( next );
		g_CubemapRuntimePatches.Swap( oldPatches );
		ReleaseSRWLockExclusive( &g_CubemapRuntimeLock );
		// Release the previous generation before a native Host_Error can
		// leave this frame via the engine's nonlocal abort.
	}
	if ( bTryOverrides )
	{
		// LoadWorldGuts initially checks HDR, then CM_LoadMap builds the
		// shared texture table, then it loads render texinfo/faces. Each
		// takes/releases a helper reference. Hold one outer reference on
		// disk, mirroring a preexisting owner on a queued load.
		if ( !Engine<int>( 0x69FDA8 ) )
		{
			g_CubemapOwnsMapHelper = true;
			DiskInit( world, static_cast< const char * >( loader ) + 608 );
		}
		CubemapPatchSet patches;
		if ( const char *pFailure = CubemapRuntimeBind( g_CubemapRuntimeState, patches ) )
		{
			BspLog( "Ignoring cubemap overrides map=%s: %s", g_CubemapWorldBsp, pFailure );
			CubemapRuntimeEndLoad();
		}
	}
	g_CubemapLoad( loader, world );
	CubemapRuntimeEndLoad();
}

static FileHandle_t CubemapRuntimeOpen( void *self, const char *name, const char *mode, unsigned flags,
	const char *pathID, char **resolved )
{
	if ( !g_Active.load( std::memory_order_acquire ) ) return g_CubemapOpen( self, name, mode, flags, pathID, resolved );
	HookCall call;
	// Native CTexture uses rb, flags=0, with NULL or GAME. The pinned VMT
	// parser's KeyValues::LoadFromFile uses rb, flags=0, GAME on these names.
	// Do not change writes, explicit paths, purity-tracked opens or other IDs.
	if ( !name || _strnicmp( name, "materials", 9 ) || (name[9] != '/' && name[9] != '\\') ||
		_strnicmp( name + 10, "maps", 4 ) || (name[14] != '/' && name[14] != '\\') ||
		!mode || strcmp( mode, "rb" ) || flags || (pathID && _stricmp( pathID, "GAME" )) || self != FileSystem() )
		return g_CubemapOpen( self, name, mode, flags, pathID, resolved );

	char path[MAX_PATH];
	if ( !CubemapRuntimePath( name, path ) ) return g_CubemapOpen( self, name, mode, flags, pathID, resolved );
	const char *pExtension = V_GetFileExtension( path );
	const char *pLeaf = strrchr( path, '/' ) + 1; // already required materials/maps/
	const bool bTexture = pExtension && !strcmp( pExtension, "vtf" );
	const bool bPatch = !resolved && pathID && pExtension && !strcmp( pExtension, "vmt" ) &&
		!strncmp( pLeaf, cubemap_override::kPatchPrefix, sizeof( cubemap_override::kPatchPrefix ) - 1 );
	if ( !bTexture && !bPatch ) return g_CubemapOpen( self, name, mode, flags, pathID, resolved );

	char source[MAX_PATH];
	CUtlVector< unsigned char > bytes;
	AcquireSRWLockShared( &g_CubemapRuntimeLock );
	const bool scoped = g_CubemapWorld && bTexture && IsCubemapMemberName( g_CubemapWorldBsp, path );
	const bool loaded = bPatch ? ( g_CubemapWorld && g_CubemapRuntimePatches.Copy( path, bytes ) ) :
		( scoped && g_CubemapRuntimeState.valid && ReadCubemapSidecarMember( g_CubemapRuntimeState, path, bytes ) );
	if ( loaded && bTexture ) V_strncpy( source, g_CubemapRuntimeState.path, sizeof( source ) );
	ReleaseSRWLockShared( &g_CubemapRuntimeLock );

	if ( loaded && bytes.Count() > 0 )
	{
		IFileSystem *fs = static_cast<IFileSystem *>(self);
		CubemapBacking *backing = new CubemapBacking( fs, bytes );
		const int size = backing->m_nLength;
		FileHandle_t file = CubemapOpenBacking( fs, backing, pathID );
		backing->Release();
		if ( file != FILESYSTEM_INVALID_HANDLE )
		{
			if ( resolved ) *resolved = NULL; // There is no standalone file to resolve.
			if ( bPatch ) BspTrace( "Cubemap VMT source=world binding bytes=%d name=%s", size, path );
			else BspTrace( "Cubemap VTF source=%s bytes=%d name=%s", source, size, path );
			return file;
		}
	}

	FileHandle_t file = g_CubemapOpen( self, name, mode, flags, pathID, resolved );
	if ( scoped )
	{
		if ( file != FILESYSTEM_INVALID_HANDLE )
			BspTrace( "Cubemap VTF source=native bytes=%u name=%s", FileSystem()->Size( file ), path );
		else BspLog( "Cubemap VTF source=missing name=%s", path );
	}
	return file;
}
