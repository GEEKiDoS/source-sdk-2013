//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Generated index levels for prepared static-prop ranges (r_dx12_prop_autolod).
//
//          Most L4D2 props ship with one level of detail, so a wide view draws every one of them in full. The engine's
//          own draw path cannot be given other index buffers, but prop replay issues its draws itself. A level here is
//          a shorter index list over the SAME vertices: the prop's baked per-vertex lighting stream and the receiver's
//          per-triangle records (built from whatever index range is drawn) stay valid as they are.
//
//          Levels come from meshoptimizer's edge-collapse simplifier, each made from the full mesh under a bound on
//          its error, which the simplifier reports back. Native prop submission uses the coarsest level whose error
//          stays under r_dx12_prop_autolod pixels on screen. Jobs begin at model admission and carry only copied
//          geometry; completed results are cached under the hash of their input.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "tier0/dbg.h"
#include "tier1/convar.h"
#include "thirdparty/meshoptimizer/meshoptimizer.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

ConVar r_dx12_prop_autolod( "r_dx12_prop_autolod", "0", FCVAR_ARCHIVE,
	"Maximum generated static-prop LOD error in pixels (1 is a good start); 0 draws the full authored range.",
	true, 0, false, 0 );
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
constexpr int kMinPropLodIndices = 192;
using PropLodKey = std::array<uint64, 7>;

// Buffer identities are monotonic, not addresses. Content versions also invalidate rebuilt meshes.
PropLodKey LodKey( const CMeshDX12 &mesh, int firstIndex, int indexCount, bool alphaTested )
{
	const auto &vertices = mesh.DrawVertices();
	const auto &indices = mesh.DrawIndices();
	return { vertices.Identity(), vertices.ContentVersion(), indices.Identity(), indices.ContentVersion(),
		uint64( firstIndex ), uint64( indexCount ), alphaTested ? 1u : 0u };
}

struct PropLodFrameDX12
{
	uint64 authored = 0, drawn = 0;
};
// Recording owner accumulates the frame; the console command only reads published counts.
PropLodFrameDX12 s_PropLodFrame[2];
float s_PropLodError[2]; // recording-owner settings, fixed until the next frame
std::atomic<uint64> s_PropLodReport[2];

CON_COMMAND( r_dx12_prop_lod_report, "Reports native static-prop triangles before and after generated LOD." )
{
	constexpr const char *kPassNames[] = { "depth", "color" };
	for ( int pass = 0; pass < 2; ++pass )
	{
		const uint64 counts = s_PropLodReport[pass].load( std::memory_order_relaxed );
		Msg( "DX12 prop LOD %s (last frame): %u authored -> %u drawn triangles\n", kPassNames[pass],
			static_cast<unsigned>( counts >> 32 ), static_cast<unsigned>( counts ) );
	}
}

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
	PropLodKey key{};
	uint32 attributeFloats = 0;
	bool alphaTested = false;
	std::vector<float> positions, attributes;
	std::vector<uint32> indices;
	// Result
	std::vector<uint32> levels[3];
	float errors[3]{};
	int levelCount = 0;
};

struct CShaderAPIDX12::PropLodsDX12
{
	// The table belongs to the recording owner (or a quiescent material-queue discard).
	std::map<PropLodKey, std::unique_ptr<PropLodDX12>> entries;
	// The worker and recording owner exchange jobs under this lock; draws never take it.
	std::mutex mutex;
	std::condition_variable wake;
	std::deque<std::unique_ptr<PropLodJobDX12>> pending;
	std::vector<std::unique_ptr<PropLodJobDX12>> finished, publishing;
	std::atomic<bool> hasFinished{ false };
	std::thread worker;
	bool quit = false;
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
			hasFinished.store( true, std::memory_order_release );
		}
	}
};

void CShaderAPIDX12::RegisterPropLod( IMesh *pMesh, int firstIndex, int indexCount, bool alphaTested )
{
	const auto &mesh = *static_cast<CMeshDX12 *>( pMesh );
	const auto &buffer = mesh.DrawVertices();
	const auto &indices = mesh.DrawIndices();
	if ( mesh.IsDynamic() || indexCount < kMinPropLodIndices || indexCount % 3 )
		return;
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
	const PropLodKey key = LodKey( mesh, firstIndex, indexCount, alphaTested );
	if ( lods.entries.find( key ) != lods.entries.end() )
		return;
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
	const uint32 vertexCount = static_cast<uint32>( buffer.WrittenCount() );
	if ( !position || !vertexCount || !stride || uint64( vertexCount ) * stride > vertexBytes.size() ||
		( uint64( firstIndex ) + indexCount ) * indexSize > indexBytes.size() )
		return;
	auto job = std::make_unique<PropLodJobDX12>();
	job->key = key;
	job->alphaTested = alphaTested;
	job->attributeFloats = ( normal ? 3 : 0 ) + ( texture ? 2 : 0 );
	job->positions.resize( size_t( vertexCount ) * 3 );
	job->attributes.resize( size_t( vertexCount ) * job->attributeFloats );
	for ( uint32 v = 0; v < vertexCount; ++v )
	{
		const unsigned char *vertex = vertexBytes.data() + size_t( v ) * stride;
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
		if ( index >= vertexCount )
			return;
		job->indices[i] = index;
	}
	lods.entries.emplace( key, std::make_unique<PropLodDX12>() );
	{
		std::lock_guard<std::mutex> lock( lods.mutex );
		lods.pending.push_back( std::move( job ) );
	}
	lods.wake.notify_one();
}

const CShaderAPIDX12::PropLodDX12 *CShaderAPIDX12::FindPropLod( const CMeshDX12 &mesh, int firstIndex,
	int indexCount, bool alphaTested ) const
{
	if ( !m_PropLods )
		return nullptr;
	const auto found = m_PropLods->entries.find( LodKey( mesh, firstIndex, indexCount, alphaTested ) );
	return found != m_PropLods->entries.end() && found->second->ready ? found->second.get() : nullptr;
}

float NativePropLodError( bool alphaTested )
{
	return s_PropLodError[alphaTested];
}

void RecordNativePropLod( bool depth, unsigned authored, unsigned drawn )
{
	auto &pass = s_PropLodFrame[depth ? 0 : 1];
	pass.authored += authored;
	pass.drawn += drawn;
}

// Publish before either pass records, so both see the same index levels for the entire frame.
void CShaderAPIDX12::PublishPropLods()
{
	s_PropLodError[0] = r_dx12_prop_autolod.GetFloat();
	s_PropLodError[1] = r_dx12_prop_autolod_alphatest.GetBool() ? s_PropLodError[0] : 0.f;
	for ( int pass = 0; pass < 2; ++pass )
	{
		auto &frame = s_PropLodFrame[pass];
		s_PropLodReport[pass].store( ( frame.authored << 32 ) | static_cast<uint32>( frame.drawn ),
			std::memory_order_relaxed );
		frame = {};
	}
	if ( !m_PropLods || !m_PropLods->hasFinished.load( std::memory_order_acquire ) )
		return;
	PropLodsDX12 &lods = *m_PropLods;
	Assert( lods.publishing.empty() );
	{
		std::lock_guard<std::mutex> lock( lods.mutex );
		lods.publishing.swap( lods.finished );
		lods.hasFinished.store( false, std::memory_order_relaxed );
	}
	for ( const auto &job : lods.publishing )
	{
		const auto found = lods.entries.find( job->key );
		if ( found == lods.entries.end() || !job->levelCount )
			continue; // retired or no useful reduction
		PropLodDX12 &entry = *found->second;
		size_t total = 0;
		for ( int level = 0; level < job->levelCount; ++level )
			total += job->levels[level].size();
		const bool wide = job->positions.size() / 3 > 65536;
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
				if ( wide )
					reinterpret_cast<uint32 *>( desc.m_pIndices )[written++] = index;
				else
					desc.m_pIndices[written++] = static_cast<unsigned short>( index );
		}
		entry.indices->Unlock( int( total ), desc );
		entry.levelCount = job->levelCount;
		entry.ready = true;
	}
	lods.publishing.clear();
}

void CShaderAPIDX12::RetirePropLods( IMesh *pMesh )
{
	if ( !m_PropLods )
		return;
	const auto &mesh = *static_cast<CMeshDX12 *>( pMesh );
	PropLodKey first{};
	first[0] = mesh.DrawVertices().Identity();
	auto &entries = m_PropLods->entries;
	auto found = entries.lower_bound( first );
	while ( found != entries.end() && found->first[0] == first[0] )
		found = entries.erase( found );
}

} // namespace shaderapidx12
