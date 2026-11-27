//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Generated levels of detail for replayed static props (experimental, r_dx12_prop_autolod).
//
//          Most L4D2 props ship with one level of detail, so a wide view draws every one of them in full. The engine's
//          own draw path cannot be given other index buffers, but prop replay issues its draws itself. A level here is
//          a shorter index list over the SAME vertices: the prop's baked per-vertex lighting stream and the receiver's
//          per-triangle records (built from whatever index range is drawn) stay valid as they are.
//
//          Levels come from meshoptimizer's edge-collapse simplifier, each made from the full mesh under a bound on
//          its error, which the simplifier reports back. Replay draws the coarsest level whose error stays under
//          r_dx12_prop_autolod pixels on screen. Generation runs on a worker thread; results are cached on disk under
//          the hash of the geometry, so a mesh is simplified once per machine.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "tier0/dbg.h"
#include "tier1/convar.h"
#include "thirdparty/meshoptimizer/meshoptimizer.h"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

ConVar r_dx12_prop_autolod( "r_dx12_prop_autolod", "0", FCVAR_ARCHIVE,
	"Experimental: replayed static props are drawn with generated levels of detail. The value is the geometric error allowed on screen, in pixels (1 is a good start); 0 draws every prop in full. Needs r_dx12_prop_prepass_replay and r_dx12_prop_color_replay.", true, 0, false, 0 );
ConVar r_dx12_prop_autolod_alphatest( "r_dx12_prop_autolod_alphatest", "0", FCVAR_ARCHIVE,
	"Generated levels of detail also for alpha-tested prop materials (foliage cards). Their triangles are never dropped as detached parts, so most cards keep their full count.", true, 0, true, 1 );

namespace shaderapidx12
{
namespace
{
// Bump when the levels a given mesh gets could change (simplifier version, bounds, weights, options).
constexpr uint32 kPropLodCacheVersion = 1;
constexpr uint32 kPropLodMagic = 0x31444C50; // "PLD1"
// Error bounds of the levels, relative to the mesh's extent. A level is kept only when it is at least 15% shorter
// than the one before it.
constexpr float kPropLodErrors[3] = { 0.005f, 0.015f, 0.04f };

uint64 HashBytes( uint64 hash, const void *data, size_t bytes )
{
	const unsigned char *p = static_cast<const unsigned char *>( data );
	for ( size_t i = 0; i < bytes; ++i )
		hash = ( hash ^ p[i] ) * 1099511628211ull;
	return hash;
}
} // namespace

struct CShaderAPIDX12::PropLodJobDX12
{
	std::array<uint64, 9> key{};
	uint32 firstVertex = 0, attributeFloats = 0;
	bool alphaTested = false, cached = false;
	std::vector<float> positions, attributes;
	std::vector<uint32> indices; // relative to firstVertex
	// Result
	std::vector<uint32> levels[3];
	float errors[3]{};
	int levelCount = 0;
};

struct CShaderAPIDX12::PropLodsDX12
{
	std::map<std::array<uint64, 9>, std::unique_ptr<PropLodDX12>> entries; // recording owner
	std::mutex mutex;
	std::condition_variable wake;
	std::deque<std::unique_ptr<PropLodJobDX12>> pending, finished;
	std::thread worker;
	bool quit = false;
	uint64 publishedFrame = ~0ull;
	// Totals since the last report (recording owner).
	uint32 reportMeshes = 0, reportCached = 0;
	uint64 reportTriangles[4]{};
	wchar_t cacheDirectory[MAX_PATH]{};

	~PropLodsDX12()
	{
		{
			std::lock_guard<std::mutex> lock( mutex );
			quit = true;
		}
		wake.notify_all();
		if ( worker.joinable() )
			worker.join();
	}

	bool CachePath( const PropLodJobDX12 &job, wchar_t ( &path )[MAX_PATH + 40] ) const
	{
		if ( !cacheDirectory[0] )
			return false;
		uint64 hash = 14695981039346656037ull;
		const uint32 header[4] = { kPropLodCacheVersion, uint32( job.positions.size() ), uint32( job.indices.size() ), ( job.alphaTested ? 1u : 0u ) | ( job.attributeFloats << 1 ) };
		hash = HashBytes( hash, header, sizeof( header ) );
		hash = HashBytes( hash, job.positions.data(), job.positions.size() * sizeof( float ) );
		hash = HashBytes( hash, job.attributes.data(), job.attributes.size() * sizeof( float ) );
		hash = HashBytes( hash, job.indices.data(), job.indices.size() * sizeof( uint32 ) );
		swprintf_s( path, L"%s\\%016llx.bin", cacheDirectory, hash );
		return true;
	}

	static bool Load( const wchar_t *path, PropLodJobDX12 &job )
	{
		FILE *file = nullptr;
		if ( _wfopen_s( &file, path, L"rb" ) )
			return false;
		uint32 header[2] = {};
		bool ok = fread( header, sizeof( header ), 1, file ) == 1 && header[0] == kPropLodMagic && header[1] <= 3;
		const uint32 vertexCount = uint32( job.positions.size() / 3 );
		for ( uint32 level = 0; ok && level < header[1]; ++level )
		{
			uint32 count = 0;
			ok = fread( &count, sizeof( count ), 1, file ) == 1 && fread( &job.errors[level], sizeof( float ), 1, file ) == 1 &&
				count >= 3 && count % 3 == 0 && count < job.indices.size();
			if ( ok )
			{
				job.levels[level].resize( count );
				ok = fread( job.levels[level].data(), sizeof( uint32 ), count, file ) == count;
				for ( uint32 i = 0; ok && i < count; ++i )
					ok = job.levels[level][i] < vertexCount;
			}
		}
		fclose( file );
		job.levelCount = ok ? int( header[1] ) : 0;
		job.cached = ok;
		return ok;
	}

	static void Save( const wchar_t *path, const PropLodJobDX12 &job )
	{
		wchar_t temporary[MAX_PATH + 72];
		swprintf_s( temporary, L"%s.%u.tmp", path, GetCurrentProcessId() );
		FILE *file = nullptr;
		if ( _wfopen_s( &file, temporary, L"wb" ) )
			return;
		const uint32 header[2] = { kPropLodMagic, uint32( job.levelCount ) };
		bool ok = fwrite( header, sizeof( header ), 1, file ) == 1;
		for ( int level = 0; ok && level < job.levelCount; ++level )
		{
			const uint32 count = uint32( job.levels[level].size() );
			ok = fwrite( &count, sizeof( count ), 1, file ) == 1 && fwrite( &job.errors[level], sizeof( float ), 1, file ) == 1 &&
				fwrite( job.levels[level].data(), sizeof( uint32 ), count, file ) == count;
		}
		if ( fclose( file ) || !ok || !MoveFileExW( temporary, path, MOVEFILE_REPLACE_EXISTING ) )
			DeleteFileW( temporary );
	}

	static void Simplify( PropLodJobDX12 &job )
	{
		const size_t vertexCount = job.positions.size() / 3, indexCount = job.indices.size();
		const float scale = meshopt_simplifyScale( job.positions.data(), vertexCount, 3 * sizeof( float ) );
		// A detached part smaller than the error bound may go for a solid mesh; for cards that would strip the foliage.
		const unsigned options = job.alphaTested ? 0 : meshopt_SimplifyPrune;
		// Normals at half the weight of a unit of position, texture coordinates the same per unit of UV.
		static const float weights[5] = { 0.5f, 0.5f, 0.5f, 0.5f, 0.5f };
		std::vector<uint32> scratch( indexCount );
		size_t previous = indexCount;
		for ( float bound : kPropLodErrors )
		{
			float error = 0.0f;
			const size_t count = job.attributeFloats ?
				meshopt_simplifyWithAttributes( scratch.data(), job.indices.data(), indexCount, job.positions.data(), vertexCount, 3 * sizeof( float ),
					job.attributes.data(), job.attributeFloats * sizeof( float ), weights, job.attributeFloats, nullptr, 0, bound, options, &error ) :
				meshopt_simplify( scratch.data(), job.indices.data(), indexCount, job.positions.data(), vertexCount, 3 * sizeof( float ), 0, bound, options, &error );
			// Never a level that makes the mesh vanish, and none that saves less than 15% over the last one.
			if ( count < 3 || count * 100 > previous * 85 )
				continue;
			job.levels[job.levelCount].assign( scratch.begin(), scratch.begin() + count );
			job.errors[job.levelCount++] = error * scale;
			previous = count;
		}
	}

	void Work()
	{
		SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL );
		for ( ;; )
		{
			std::unique_ptr<PropLodJobDX12> job;
			{
				std::unique_lock<std::mutex> lock( mutex );
				wake.wait( lock, [this] { return quit || !pending.empty(); } );
				if ( quit )
					return;
				job = std::move( pending.front() );
				pending.pop_front();
			}
			wchar_t path[MAX_PATH + 40];
			const bool cacheable = CachePath( *job, path );
			if ( !cacheable || !Load( path, *job ) )
			{
				Simplify( *job );
				if ( cacheable )
					Save( path, *job );
			}
			std::lock_guard<std::mutex> lock( mutex );
			finished.push_back( std::move( job ) );
		}
	}
};

//-----------------------------------------------------------------------------
// Purpose: The generated levels for one draw's geometry (recording owner). The first request copies the positions,
//          normals, texture coordinates and indices out of the buffers and queues the generation; NULL when the
//          geometry cannot be read.
//-----------------------------------------------------------------------------
CShaderAPIDX12::PropLodDX12 *CShaderAPIDX12::FindPropLod( const VertexBindingDX12 &vertices, const CIndexBufferDX12 &indices, int firstIndex, int indexCount, bool alphaTested )
{
	const CVertexBufferDX12 &buffer = *vertices.buffer;
	if ( !m_PropLods )
	{
		m_PropLods = std::make_shared<PropLodsDX12>();
		// Beside the pipeline library (persistent_pipeline_dx12.h): a QA run can give itself a private cache.
		wchar_t *directory = m_PropLods->cacheDirectory;
		DWORD length = GetEnvironmentVariableW( L"SOURCE_DX12_CACHE_HOME", directory, MAX_PATH );
		if ( !length )
			length = GetEnvironmentVariableW( L"LOCALAPPDATA", directory, MAX_PATH );
		if ( length && length < MAX_PATH - 64 )
		{
			wcscat_s( m_PropLods->cacheDirectory, L"\\SourceDX12" );
			CreateDirectoryW( directory, nullptr );
			wcscat_s( m_PropLods->cacheDirectory, L"\\proplod" );
			CreateDirectoryW( directory, nullptr );
		}
		else
			directory[0] = 0;
		m_PropLods->worker = std::thread( [lods = m_PropLods.get()] { lods->Work(); } );
	}
	PropLodsDX12 &lods = *m_PropLods;
	const std::array<uint64, 9> key = { buffer.Identity(), buffer.ContentVersion(), indices.Identity(), indices.ContentVersion(),
		vertices.byteOffset, vertices.firstVertex, vertices.vertexCount, uint64( firstIndex ), uint64( indexCount ) };
	std::unique_ptr<PropLodDX12> &entry = lods.entries[key];
	if ( entry )
		return entry.get();
	entry.reset( new PropLodDX12 );
	// Positions must be plain floats; normals and the first texture coordinates join the error metric when they are.
	const VertexLayoutDX12 &layout = buffer.Layout();
	const VertexInputDX12 *position = nullptr, *normal = nullptr, *texture = nullptr;
	for ( uint32 i = 0; i < layout.inputCount; ++i )
	{
		const VertexInputDX12 &input = layout.inputs[i];
		if ( input.semanticIndex )
			continue;
		if ( !V_strcmp( input.semantic, "POSITION" ) && ( input.format == DXGI_FORMAT_R32G32B32_FLOAT || input.format == DXGI_FORMAT_R32G32B32A32_FLOAT ) )
			position = &input;
		else if ( !V_strcmp( input.semantic, "NORMAL" ) && input.format == DXGI_FORMAT_R32G32B32_FLOAT )
			normal = &input;
		else if ( !V_strcmp( input.semantic, "TEXCOORD" ) && input.format == DXGI_FORMAT_R32G32_FLOAT )
			texture = &input;
	}
	const auto vertexBytes = buffer.Data();
	const auto indexBytes = indices.Data();
	const uint32 stride = buffer.Stride(), indexSize = indices.IndexSize();
	const uint64 lastVertexEnd = uint64( vertices.byteOffset ) + ( uint64( vertices.firstVertex ) + vertices.vertexCount ) * stride;
	if ( !position || !stride || !vertices.vertexCount || lastVertexEnd > vertexBytes.size() ||
		( uint64( firstIndex ) + indexCount ) * indexSize > indexBytes.size() || indexCount % 3 )
		return entry.get(); // stays without levels
	std::unique_ptr<PropLodJobDX12> job( new PropLodJobDX12 );
	job->key = key;
	job->firstVertex = vertices.firstVertex;
	job->alphaTested = alphaTested;
	job->attributeFloats = ( normal ? 3 : 0 ) + ( texture ? 2 : 0 );
	job->positions.resize( size_t( vertices.vertexCount ) * 3 );
	job->attributes.resize( size_t( vertices.vertexCount ) * job->attributeFloats );
	const unsigned char *first = vertexBytes.data() + vertices.byteOffset + size_t( vertices.firstVertex ) * stride;
	for ( uint32 v = 0; v < vertices.vertexCount; ++v )
	{
		const unsigned char *vertex = first + size_t( v ) * stride;
		memcpy( &job->positions[size_t( v ) * 3], vertex + position->byteOffset, 3 * sizeof( float ) );
		float *attributes = job->attributeFloats ? &job->attributes[size_t( v ) * job->attributeFloats] : nullptr;
		if ( normal )
			memcpy( attributes, vertex + normal->byteOffset, 3 * sizeof( float ) );
		if ( texture )
			memcpy( attributes + ( normal ? 3 : 0 ), vertex + texture->byteOffset, 2 * sizeof( float ) );
	}
	job->indices.resize( indexCount );
	for ( int i = 0; i < indexCount; ++i )
	{
		const unsigned char *source = indexBytes.data() + ( size_t( firstIndex ) + i ) * indexSize;
		uint32 index = 0;
		if ( indexSize == 2 ) { uint16 value; memcpy( &value, source, 2 ); index = value; }
		else memcpy( &index, source, 4 );
		if ( index < vertices.firstVertex || index - vertices.firstVertex >= vertices.vertexCount )
			return entry.get();
		job->indices[i] = index - vertices.firstVertex;
	}
	{
		std::lock_guard<std::mutex> lock( lods.mutex );
		lods.pending.push_back( std::move( job ) );
	}
	lods.wake.notify_one();
	return entry.get();
}

//-----------------------------------------------------------------------------
// Purpose: Once per frame, before the frame's first replay: finished generations become index buffers. Both passes of
//          a prop then see the same levels within a frame.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::PublishPropLods()
{
	if ( !m_PropLods || m_PropLods->publishedFrame == m_nFrameCounter )
		return;
	PropLodsDX12 &lods = *m_PropLods;
	lods.publishedFrame = m_nFrameCounter;
	std::deque<std::unique_ptr<PropLodJobDX12>> finished;
	bool idle = false;
	{
		std::lock_guard<std::mutex> lock( lods.mutex );
		finished.swap( lods.finished );
		idle = lods.pending.empty();
	}
	for ( std::unique_ptr<PropLodJobDX12> &job : finished )
	{
		++lods.reportMeshes;
		lods.reportCached += job->cached ? 1 : 0;
		lods.reportTriangles[0] += job->indices.size() / 3;
		for ( int level = 0; level < 3; ++level )
			lods.reportTriangles[1 + level] += ( level < job->levelCount ? job->levels[level].size() : job->levelCount ? job->levels[job->levelCount - 1].size() : job->indices.size() ) / 3;
		const auto found = lods.entries.find( job->key );
		if ( found == lods.entries.end() || !job->levelCount )
			continue; // dropped since (level change), or nothing worth a level
		PropLodDX12 &entry = *found->second;
		size_t total = 0;
		for ( int level = 0; level < job->levelCount; ++level )
			total += job->levels[level].size();
		const bool wide = found->first[5] + found->first[6] > 65536; // the mesh's own index format would do as well
		entry.indices.reset( new CIndexBufferDX12( wide ? MATERIAL_INDEX_FORMAT_32BIT : MATERIAL_INDEX_FORMAT_16BIT, int( total ), false ) );
		IndexDesc_t desc;
		if ( !entry.indices->Lock( int( total ), false, desc ) || !desc.m_pIndices )
		{
			entry.indices.reset();
			continue;
		}
		size_t written = 0;
		for ( int level = 0; level < job->levelCount; ++level )
		{
			entry.levels[level].firstIndex = int( written );
			entry.levels[level].indexCount = int( job->levels[level].size() );
			entry.levels[level].error = job->errors[level];
			for ( uint32 index : job->levels[level] )
			{
				const uint32 absolute = index + job->firstVertex;
				if ( wide ) reinterpret_cast<uint32 *>( desc.m_pIndices )[written++] = absolute;
				else desc.m_pIndices[written++] = static_cast<unsigned short>( absolute );
			}
		}
		entry.indices->Unlock( int( total ), desc );
		entry.levelCount = job->levelCount;
		entry.ready = true;
	}
	if ( idle && lods.reportMeshes )
	{
		Msg( "ShaderAPIDX12 prop LODs: %u meshes (%u from the cache), triangles %llu -> %llu / %llu / %llu at the three error bounds\n", lods.reportMeshes, lods.reportCached,
			static_cast<unsigned long long>( lods.reportTriangles[0] ), static_cast<unsigned long long>( lods.reportTriangles[1] ),
			static_cast<unsigned long long>( lods.reportTriangles[2] ), static_cast<unsigned long long>( lods.reportTriangles[3] ) );
		lods.reportMeshes = lods.reportCached = 0;
		memset( lods.reportTriangles, 0, sizeof( lods.reportTriangles ) );
	}
}

// Entries name vertex and index buffers and are named by captured draws: dropped together with the captures.
void CShaderAPIDX12::ClearPropLods()
{
	if ( m_PropLods )
		m_PropLods->entries.clear();
}

} // namespace shaderapidx12
