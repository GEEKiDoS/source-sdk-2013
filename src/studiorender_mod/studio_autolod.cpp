// Generate static-prop index ranges without replacing the mesh's vertices or baked lighting.
#include "studio_internal.h"

#include "../common/studio_draw_dx12.h"
#include "../thirdparty/meshoptimizer/meshoptimizer.h"
#include "materialsystem/imesh.h"
#include "texture_group_names.h"
#include "tier0/tslist.h"
#include "tier1/convar.h"
#include "winlite.h"

namespace studio
{
namespace
{
constexpr int kLevelCount = 3;
constexpr int kMinIndices = 192;
constexpr float kErrorBounds[kLevelCount] = { 0.005f, 0.015f, 0.04f };
// Keep the existing disk format and hash so an ownership change doesn't invalidate the cache.
constexpr uint32 kCacheVersion = 1;
constexpr uint32 kCacheMagic = 0x31444C50; // PLD1

ConVar r_dx12_prop_autolod( "r_dx12_prop_autolod", "0", FCVAR_ARCHIVE,
    "Maximum generated static-prop LOD error in pixels (1 is a good start); 0 draws the full authored range.",
    true, 0, false, 0 );
ConVar r_dx12_prop_autolod_alphatest( "r_dx12_prop_autolod_alphatest", "0", FCVAR_ARCHIVE,
    "Generated levels of detail also for alpha-tested prop materials (foliage cards). "
    "Their triangles are never dropped as detached parts, so most cards keep their full count.",
    true, 0, true, 1 );

// Recording-owner settings and counters; the console reads only the published frame.
float s_MaxError[2];
unsigned s_Authored[2], s_Drawn[2];
CInterlockedIntT<int64> s_Report[2];

CON_COMMAND( r_dx12_prop_lod_report, "Reports native static-prop triangles before and after generated LOD." )
{
	constexpr const char *kPassNames[] = { "depth", "color" };
	for ( int pass = 0; pass < 2; ++pass )
	{
		const uint64 counts = static_cast<uint64>( s_Report[pass]() );
		Msg( "DX12 prop LOD %s (last frame): %u authored -> %u drawn triangles\n", kPassNames[pass],
		    static_cast<unsigned>( counts >> 32 ), static_cast<unsigned>( counts ) );
	}
}
} // namespace

struct CPreparedPropLods
{
	CStudioIndexRange m_Ranges[kLevelCount]{};
	float m_Errors[kLevelCount]{};
	int m_Count = 0;
};

struct CPropLodGeneration
{
	CInterlockedInt m_Refs{ 1 };
	CInterlockedInt m_Cancelled{ 0 };
	// The recording owner owns the published buffers. Jobs pin this generation, not the prepared model.
	CUtlVector<CPreparedPropLods> m_Strips;

	void Release()
	{
		if ( --m_Refs == 0 )
			delete this;
	}
};

namespace
{
struct CPropLodResult
{
	CUtlVector<uint32> m_Indices[kLevelCount];
	float m_Errors[kLevelCount]{};
	int m_Count = 0;
};

struct CPropLodJob : TSLNodeBase_t
{
	CPropLodJob( CPropLodGeneration &generation, int strip, unsigned modes )
	    : m_Generation( generation ), m_Strip( strip ), m_Modes( modes )
	{
		++m_Generation.m_Refs;
	}

	~CPropLodJob() { m_Generation.Release(); }

	CPropLodGeneration &m_Generation;
	int m_Strip;
	unsigned m_Modes, m_AttributeFloats = 0;
	CUtlVector<float> m_Positions, m_Attributes;
	CUtlVector<uint32> m_Indices;
	CPropLodResult m_Results[2];
};

uint64 HashBytes( uint64 hash, const void *pData, size_t bytes )
{
	const auto *p = static_cast<const byte *>( pData );
	for ( size_t i = 0; i < bytes; ++i )
		hash = ( hash ^ p[i] ) * 1099511628211ull;
	return hash;
}

uint64 CacheHash( const CPropLodJob &job, unsigned mode )
{
	const uint32 header[] = { kCacheVersion, uint32( job.m_Positions.Count() ), uint32( job.m_Indices.Count() ),
	    mode | ( job.m_AttributeFloats << 1 ) };
	uint64 hash = HashBytes( 14695981039346656037ull, header, sizeof( header ) );
	hash = HashBytes( hash, job.m_Positions.Base(), job.m_Positions.Count() * sizeof( float ) );
	hash = HashBytes( hash, job.m_Attributes.Base(), job.m_Attributes.Count() * sizeof( float ) );
	return HashBytes( hash, job.m_Indices.Base(), job.m_Indices.Count() * sizeof( uint32 ) );
}

bool Load( const wchar_t *pPath, const CPropLodJob &job, CPropLodResult &result )
{
	FILE *pFile = nullptr;
	if ( _wfopen_s( &pFile, pPath, L"rb" ) )
		return false;
	uint32 header[2]{};
	bool ok = fread( header, sizeof( header ), 1, pFile ) == 1 && header[0] == kCacheMagic && header[1] <= kLevelCount;
	const uint32 vertexCount = uint32( job.m_Positions.Count() / 3 );
	for ( uint32 level = 0; ok && level < header[1]; ++level )
	{
		uint32 count = 0;
		ok = fread( &count, sizeof( count ), 1, pFile ) == 1 &&
		    fread( &result.m_Errors[level], sizeof( float ), 1, pFile ) == 1 &&
		    count >= 3 && count % 3 == 0 && count < uint32( job.m_Indices.Count() );
		if ( ok )
		{
			auto &indices = result.m_Indices[level];
			indices.SetCount( int( count ) );
			ok = fread( indices.Base(), sizeof( uint32 ), count, pFile ) == count;
			for ( int i = 0; ok && i < indices.Count(); ++i )
				ok = indices[i] < vertexCount;
		}
	}
	fclose( pFile );
	result.m_Count = ok ? int( header[1] ) : 0;
	return ok;
}

void Save( const wchar_t *pPath, const CPropLodResult &result )
{
	wchar_t temporary[MAX_PATH + 72];
	swprintf_s( temporary, L"%s.%u.tmp", pPath, GetCurrentProcessId() );
	FILE *pFile = nullptr;
	if ( _wfopen_s( &pFile, temporary, L"wb" ) )
		return;
	const uint32 header[] = { kCacheMagic, uint32( result.m_Count ) };
	bool ok = fwrite( header, sizeof( header ), 1, pFile ) == 1;
	for ( int level = 0; ok && level < result.m_Count; ++level )
	{
		const auto &indices = result.m_Indices[level];
		const uint32 count = uint32( indices.Count() );
		ok = fwrite( &count, sizeof( count ), 1, pFile ) == 1 &&
		    fwrite( &result.m_Errors[level], sizeof( float ), 1, pFile ) == 1 &&
		    fwrite( indices.Base(), sizeof( uint32 ), count, pFile ) == count;
	}
	if ( fclose( pFile ) || !ok || !MoveFileExW( temporary, pPath, MOVEFILE_REPLACE_EXISTING ) )
		DeleteFileW( temporary );
}

void Simplify( const CPropLodJob &job, bool alphaTested, CPropLodResult &result, CUtlVector<uint32> &scratch )
{
	const size_t vertexCount = job.m_Positions.Count() / 3, indexCount = job.m_Indices.Count();
	const float *pPositions = job.m_Positions.Base();
	const uint32 *pIndices = job.m_Indices.Base();
	constexpr size_t kPositionStride = 3 * sizeof( float );
	const float scale = meshopt_simplifyScale( pPositions, vertexCount, kPositionStride );
	// Solid meshes may prune detached slivers. Cutouts must retain their foliage cards.
	const unsigned options = alphaTested ? 0 : meshopt_SimplifyPrune;
	constexpr float kWeights[] = { 0.5f, 0.5f, 0.5f, 0.5f, 0.5f };
	const unsigned attributes = job.m_AttributeFloats;
	scratch.SetCount( int( indexCount ) );
	size_t previous = indexCount;
	for ( float bound : kErrorBounds )
	{
		float error = 0;
		const size_t count = attributes ?
		    meshopt_simplifyWithAttributes( scratch.Base(), pIndices, indexCount, pPositions, vertexCount, kPositionStride,
		        job.m_Attributes.Base(), attributes * sizeof( float ), kWeights, attributes, nullptr, 0, bound,
		        options, &error ) :
		    meshopt_simplify( scratch.Base(), pIndices, indexCount, pPositions, vertexCount, kPositionStride,
		        0, bound, options, &error );
		if ( count < 3 || count * 100 > previous * 85 )
			continue;
		auto &indices = result.m_Indices[result.m_Count];
		indices.RemoveAll();
		indices.AddMultipleToTail( int( count ), scratch.Base() );
		result.m_Errors[result.m_Count++] = error * scale;
		previous = count;
	}
}

class CPropLodWorker
{
public:
	void Queue( const CUtlVector<CPropLodJob *> &jobs )
	{
		if ( !m_Thread )
		{
			wchar_t *pDir = m_CacheDirectory;
			DWORD length = GetEnvironmentVariableW( L"SOURCE_DX12_CACHE_HOME", pDir, MAX_PATH );
			if ( !length )
				length = GetEnvironmentVariableW( L"LOCALAPPDATA", pDir, MAX_PATH );
			if ( length && length < MAX_PATH - 64 )
			{
				wcscat_s( m_CacheDirectory, L"\\SourceDX12" );
				CreateDirectoryW( pDir, nullptr );
				wcscat_s( m_CacheDirectory, L"\\proplod" );
				CreateDirectoryW( pDir, nullptr );
			}
			else
				pDir[0] = 0;
			m_Thread = CreateSimpleThread( ThreadMain, this );
			if ( !m_Thread )
			{
				for ( auto *pJob : jobs )
					delete pJob;
				return;
			}
		}
		{
			AUTO_LOCK( m_Mutex );
			m_Pending.AddMultipleToTail( jobs.Count(), jobs.Base() );
		}
		m_Wake.Set();
	}

	CPropLodJob *TakeFinished() { return static_cast<CPropLodJob *>( m_Finished.Detach() ); }

	void Stop()
	{
		if ( !m_Thread )
			return;
		m_Stop = 1;
		m_Wake.Set();
		ThreadJoin( m_Thread );
		ReleaseThreadHandle( m_Thread );
		m_Thread = nullptr;
		m_Stop = 0;
		m_Pending.PurgeAndDeleteElements();
		for ( auto *pJob = TakeFinished(); pJob; )
		{
			auto *pNext = static_cast<CPropLodJob *>( pJob->Next );
			delete pJob;
			pJob = pNext;
		}
	}

private:
	static uintp ThreadMain( void *pSelf )
	{
		static_cast<CPropLodWorker *>( pSelf )->Work();
		return 0;
	}

	void Work()
	{
		SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL );
		CUtlVector<CPropLodJob *> jobs;
		CUtlVector<uint32> scratch;
		while ( m_Wake.Wait() && !m_Stop )
		{
			{
				AUTO_LOCK( m_Mutex );
				jobs.Swap( m_Pending );
			}
			for ( auto *pJob : jobs )
			{
				if ( m_Stop || pJob->m_Generation.m_Cancelled )
				{
					delete pJob;
					continue;
				}
				for ( unsigned mode = 0; mode < 2; ++mode )
				{
					if ( !( pJob->m_Modes & ( 1u << mode ) ) )
						continue;
					auto &result = pJob->m_Results[mode];
					const bool cacheable = m_CacheDirectory[0] != 0;
					wchar_t path[MAX_PATH + 40];
					if ( cacheable )
						swprintf_s( path, L"%s\\%016llx.bin", m_CacheDirectory, CacheHash( *pJob, mode ) );
					if ( !cacheable || !Load( path, *pJob, result ) )
					{
						Simplify( *pJob, mode != 0, result, scratch );
						if ( cacheable )
							Save( path, result );
					}
				}
				if ( pJob->m_Results[0].m_Count || pJob->m_Results[1].m_Count )
					m_Finished.Push( pJob );
				else
					delete pJob;
			}
			jobs.RemoveAll();
		}
	}

	// The producer delivers pending jobs under this lock. Completed jobs are handed to replay lock-free.
	CThreadFastMutex m_Mutex;
	CUtlVector<CPropLodJob *> m_Pending;
	CTSListBase m_Finished;
	CThreadEvent m_Wake;
	CInterlockedInt m_Stop{ 0 };
	ThreadHandle_t m_Thread = nullptr;
	wchar_t m_CacheDirectory[MAX_PATH]{}; // Set by the producer before starting the thread, then read-only.
};

CPropLodWorker s_Worker;

void CopyGeometry( CPropLodJob &job, const CPreparedModel &model, const CPreparedStrip &strip )
{
	const auto format = strip.m_VertexFormat;
	// Use the same attributes as the drawn format: packed normals did not participate in simplification.
	const bool normal = ( format & VERTEX_NORMAL ) && CompressionType( format ) == VERTEX_COMPRESSION_NONE;
	const bool texCoord = TexCoordSize( 0, format ) == 2;
	job.m_AttributeFloats = ( normal ? 3u : 0u ) + ( texCoord ? 2u : 0u );
	const auto vertices = strip.m_VertexRemap;
	const auto *pSource = &model.m_Vertices[model.m_Meshes[strip.m_Mesh].m_Vertices.m_First];
	job.m_Positions.SetCount( vertices.m_Count * 3 );
	job.m_Attributes.SetCount( vertices.m_Count * int( job.m_AttributeFloats ) );
	for ( int i = 0; i < vertices.m_Count; ++i )
	{
		const auto &vertex = pSource[model.m_VertexRemap[vertices.m_First + i]];
		V_memcpy( job.m_Positions.Base() + i * 3, vertex.m_Position.Base(), 3 * sizeof( float ) );
		if ( job.m_AttributeFloats )
		{
			float *pAttrib = job.m_Attributes.Base() + i * job.m_AttributeFloats;
			if ( normal )
				V_memcpy( pAttrib, vertex.m_Normal.Base(), 3 * sizeof( float ) );
			if ( texCoord )
				V_memcpy( pAttrib + ( normal ? 3 : 0 ), vertex.m_TexCoord.Base(), 2 * sizeof( float ) );
		}
	}
	job.m_Indices.SetCount( strip.m_IndexCount );
	const auto *pIndices = &model.m_SourceIndices[strip.m_SourceIndices.m_First];
	for ( int i = 0; i < strip.m_IndexCount; ++i )
		job.m_Indices[i] = pIndices[i];
}

void Publish( IMatRenderContext &ctx, const CPropLodResult &result, CPreparedPropLods &lods )
{
	if ( !result.m_Count )
		return;
	int total = 0;
	for ( int level = 0; level < result.m_Count; ++level )
		total += result.m_Indices[level].Count();
	// Prepared strip indices are unsigned shorts. Each accepted level still addresses that same vertex range.
	IIndexBuffer *pBuffer = ctx.CreateStaticIndexBuffer( MATERIAL_INDEX_FORMAT_16BIT, total,
	    TEXTURE_GROUP_STATIC_INDEX_BUFFER );
	if ( !pBuffer )
		return;
	IndexDesc_t desc;
	if ( !pBuffer->Lock( total, false, desc ) )
	{
		ctx.DestroyIndexBuffer( pBuffer );
		return;
	}
	int first = 0;
	for ( int level = 0; level < result.m_Count; ++level )
	{
		const auto &indices = result.m_Indices[level];
		lods.m_Ranges[level] = { pBuffer, first, indices.Count() };
		lods.m_Errors[level] = result.m_Errors[level];
		for ( uint32 index : indices )
			desc.m_pIndices[first++] = static_cast<unsigned short>( index );
	}
	pBuffer->Unlock( total, desc );
	lods.m_Count = result.m_Count;
}
} // namespace

void ScheduleModelPropLods( CPreparedModel &model )
{
	if ( !model.m_pNativeDraw || !( model.m_Flags & STUDIOHDR_FLAGS_STATIC_PROP ) )
		return;
	CUtlVector<CPropLodJob *> jobs;
	for ( int lod = model.m_Hardware.m_RootLOD; lod < model.m_Hardware.m_NumLODs; ++lod )
	{
		const auto &prepared = model.m_Lods[lod];
		for ( int i = 0; i < prepared.m_SubmodelStrips.m_Count; ++i )
		{
			const auto range = model.m_SubmodelStrips[prepared.m_SubmodelStrips.m_First + i];
			for ( int s = range.m_First; s < range.m_First + range.m_Count; ++s )
			{
				const auto &strip = model.m_Strips[s];
				if ( !IsRigidPropRange( strip ) || strip.m_IndexCount < kMinIndices || strip.m_IndexCount % 3 )
					continue;
				unsigned modes = 0;
				for ( int skin = 0; skin < model.m_SkinCount && modes != 3; ++skin )
				{
					const int material = prepared.m_SkinMaterials.m_First + skin * model.m_MaterialSlotCount +
					    strip.m_MaterialSlot;
					IMaterial *pMaterial = model.m_SkinMaterials[material];
					if ( !pMaterial->HasProxy() )
						modes |= pMaterial->IsAlphaTested() ? 2u : 1u;
				}
				if ( !modes )
					continue;
				if ( !model.m_pAutoLod )
				{
					model.m_pAutoLod = new CPropLodGeneration;
					model.m_pAutoLod->m_Strips.SetCount( model.m_Strips.Count() * 2 );
				}
				auto *pJob = new CPropLodJob( *model.m_pAutoLod, s, modes );
				CopyGeometry( *pJob, model, strip );
				jobs.AddToTail( pJob );
			}
		}
	}
	if ( !jobs.IsEmpty() )
		s_Worker.Queue( jobs );
}

void CancelModelPropLods( const CPreparedModel &model )
{
	if ( auto *pGeneration = model.m_pAutoLod )
		pGeneration->m_Cancelled = 1;
}

void DestroyModelPropLods( IMatRenderContext &ctx, CPropLodGeneration *pGeneration )
{
	for ( const auto &lods : pGeneration->m_Strips )
		if ( lods.m_Count )
			ctx.DestroyIndexBuffer( lods.m_Ranges[0].m_pIndices );
	pGeneration->m_Strips.Purge();
	pGeneration->Release();
}

void StopPropLodWorker()
{
	s_Worker.Stop();
}

void BeginPropLodFrame( IMatRenderContext &ctx )
{
	s_MaxError[0] = r_dx12_prop_autolod.GetFloat();
	s_MaxError[1] = r_dx12_prop_autolod_alphatest.GetBool() ? s_MaxError[0] : 0.f;
	for ( int pass = 0; pass < 2; ++pass )
	{
		s_Report[pass] = static_cast<int64>( ( uint64( s_Authored[pass] ) << 32 ) | s_Drawn[pass] );
		s_Authored[pass] = s_Drawn[pass] = 0;
	}
	// Publish only to the live model generation, before either pass can select one of its ranges.
	for ( auto *pJob = s_Worker.TakeFinished(); pJob; )
	{
		auto *pNext = static_cast<CPropLodJob *>( pJob->Next );
		auto &generation = pJob->m_Generation;
		if ( !generation.m_Cancelled )
			for ( int mode = 0; mode < 2; ++mode )
				Publish( ctx, pJob->m_Results[mode], generation.m_Strips[pJob->m_Strip * 2 + mode] );
		delete pJob;
		pJob = pNext;
	}
}

const CPreparedPropLods *GetPropLods( const CPreparedModel &model, int strip, bool alphaTested, float &maxError )
{
	maxError = s_MaxError[alphaTested];
	if ( maxError <= 0.f || !model.m_pAutoLod )
		return nullptr;
	const auto &lods = model.m_pAutoLod->m_Strips[strip * 2 + alphaTested];
	return lods.m_Count ? &lods : nullptr;
}

const CStudioIndexRange *SelectPropLod( IMatRenderContext &ctx, const CPreparedPropLods &lods,
    float maxError, const matrix3x4_t &modelToWorld, float pixels )
{
	if ( pixels <= 0.f )
	{
		Vector origin;
		MatrixGetColumn( modelToWorld, 3, origin );
		pixels = ctx.ComputePixelWidthOfSphere( origin, 0.5f );
	}
	if ( pixels > 0.f )
		for ( int candidate = lods.m_Count - 1; candidate >= 0; --candidate )
			if ( lods.m_Errors[candidate] * pixels <= maxError )
				return &lods.m_Ranges[candidate];
	return nullptr;
}

void RecordPropLodDraws( int authoredIndices, const CStudioPropDrawCounts &counts )
{
	for ( int pass = 0; pass < 2; ++pass )
	{
		s_Authored[pass] += counts.m_Instances[pass] * ( authoredIndices / 3 );
		s_Drawn[pass] += counts.m_Triangles[pass];
	}
}
} // namespace studio
