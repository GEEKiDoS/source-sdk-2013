// Lower immutable model packets on an exclusive direct list; no shader API state is shared with the worker.
#include "parallel_recording_dx12.h"
#include "render_alloc_stats_dx12.h"
#include "tier1/convar.h"
#include "pipeline_dx12.h"
#include "shaderdevice_dx12.h"
#undef Yield // winbase.h's obsolete Yield() macro collides with IThreadPool::Yield.
#include "vstdlib/jobthread.h"
#include <algorithm>

namespace shaderapidx12
{
namespace
{
std::atomic<uint64_t> s_Segments{}, s_Draws{}, s_CountedDraws{}, s_Requests{};
std::atomic<DWORD> s_Owner{};
std::atomic<unsigned> s_ActiveLanes{};

struct ProcessorTopology
{
	DWORD physical, logical;
};

ProcessorTopology ReadProcessorTopology()
{
	const DWORD logical = GetActiveProcessorCount( ALL_PROCESSOR_GROUPS );
	DWORD bytes = 0;
	GetLogicalProcessorInformationEx( RelationProcessorCore, nullptr, &bytes );
	CUtlVector<unsigned char> topology;
	topology.SetCountNonDestructively( static_cast<int>( bytes ) );
	DWORD physical = 0;
	auto *data = topology.Base();
	if ( bytes && GetLogicalProcessorInformationEx( RelationProcessorCore,
	         reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>( data ), &bytes ) )
	{
		for ( DWORD offset = 0; offset < bytes; ++physical )
		{
			const auto *core = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>( data + offset );
			offset += core->Size;
		}
	}
	return { physical ? physical : logical, logical };
}

const ProcessorTopology &CasterProcessorTopology()
{
	static const ProcessorTopology topology = ReadProcessorTopology();
	return topology;
}
} // namespace

void ObserveRecordingOwner()
{
	const DWORD id = GetCurrentThreadId();
	if ( s_Owner.load( std::memory_order_relaxed ) != id )
		s_Owner.store( id, std::memory_order_relaxed );
}

CON_COMMAND( dx12_worker_stats, "Report active caster-worker lanes, cumulative draws and counted allocations." )
{
	const auto &topology = CasterProcessorTopology();
	Msg( "Stage6 workers: owner %lu segments %llu draws %llu countedDraws %llu allocations %llu"
	     " lanes %u physical %lu logical %lu\n",
	     s_Owner.load(), s_Segments.load(), s_Draws.load(), s_CountedDraws.load(), s_Requests.load(),
	     s_ActiveLanes.load(), topology.physical, topology.logical );
}

static void EmitCasterRange( CCommandRecorderDX12 &commands, const PreparedModelViewDX12 &view,
                             const PreparedModelDrawDX12 *draws, unsigned count )
{
	commands.OMSetRenderTargets( view.colorCount, view.rtvs, FALSE, view.dsv.ptr ? &view.dsv : nullptr );
	commands.RSSetViewports( 1, &view.viewport );
	commands.RSSetScissorRects( 1, &view.scissor );
	for ( unsigned i = 0; i < count; ++i )
	{
		const auto &draw = draws[i];
		if ( draw.continuedTransforms )
		{
			Assert( i );
			CPipelineCacheDX12::BindPreparedInstance( commands, draw.continuedTransforms );
		}
		else
		{
			Assert( draw.roots.values[0] );
			commands.CaptureBindings() = draw.roots;
		}
		commands.IASetPrimitiveTopology( draw.topology );
		commands.IASetVertexBuffers( 0, draw.vertexCount, draw.vertices );
		commands.IASetIndexBuffer( draw.command.indexed ? &draw.indices : nullptr );
		draw.command.Emit( commands );
	}
}


class CWorkerSegmentRefDX12 final : public CJob
{
public:
	// Eight colour attachments plus depth; each can have a final transition and a split to its consumer.
	static constexpr unsigned kAttachments = 9;
	D3D12_RESOURCE_BARRIER m_ExitBarriers[kAttachments * 2];
	unsigned m_Exits;
	PreparedModelRangeDX12 m_Range;
	CShaderDeviceDX12 *m_Device;
	CShaderDeviceDX12::WorkerSegment *m_Segment;
	unsigned m_Lane;
	bool m_Published = false;

	bool TryRecycle()
	{
		if ( !m_Published )
			return true;
		if ( !AccessEvent()->Check() || !TryLock() )
			return false;
		SlamStatus( JOB_STATUS_UNSERVICED );
		AccessEvent()->Reset();
		Unlock();
		m_Published = false;
		return true;
	}

private:
	JobStatus_t DoExecute() override
	{
		if ( auto *lane = m_Device->BeginWorkerSegment( *m_Segment, m_Lane ) )
		{
			const auto scope = BeginWorkerAllocScope();
			if ( m_Range.copyCount )
			{
				auto upload = lane->TakeUpload( m_Range.uploadBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT );
				Assert( upload.gpu == m_Range.uploadBase );
				const auto &source = *m_Range.instances;
				for ( unsigned i = 0; i < m_Range.copyCount; ++i )
				{
					const auto &copy = m_Range.copies[i];
					auto *dst = upload.mapped + copy.offset;
					const size_t bytes = copy.skinned ? CasterInstanceRowsDX12::kPaletteFloats * sizeof( float ) :
					                                    sizeof( source.rows[0] );
					for ( uint16_t j = copy.head; j != 0xffff; j = source.next[j], dst += bytes )
					{
						const float *src = copy.skinned ? &source.palettes[source.palette[j] *
						                                      CasterInstanceRowsDX12::kPaletteFloats] :
						                                  source.rows[j];
						memcpy( dst, src, bytes );
					}
				}
			}
			if ( m_Range.count )
				EmitCasterRange( lane->Commands(), m_Range.view, m_Range.draws, m_Range.count );
			for ( unsigned i = 0; i < m_Exits; ++i )
				lane->Barrier( m_ExitBarriers[i] );
			m_Device->EndWorkerSegment( *m_Segment, *lane );
			unsigned requests;
			if ( EndWorkerAllocScope( scope, requests ) )
			{
				s_Requests.fetch_add( requests, std::memory_order_relaxed );
				s_CountedDraws.fetch_add( m_Range.count, std::memory_order_relaxed );
			}
			s_Segments.fetch_add( 1, std::memory_order_relaxed );
			s_Draws.fetch_add( m_Range.count, std::memory_order_relaxed );
		}
		return JOB_OK;
	}
};

void StartPreparedModelJob( CWorkerSegmentRefDX12 *job )
{
	g_pThreadPool->AddJob( job );
}

bool CParallelRecordingDX12::Initialize( CShaderDeviceDX12 &device )
{
	// Prefer physical cores. Reserve one each for the main, material replay and DX12 submission threads,
	// and one for the driver. An immediate frame never uses these lanes.
	constexpr int reserved = 4;
	const int cores = static_cast<int>( CasterProcessorTopology().physical );
	constexpr int maxSegments = CShaderDeviceDX12::kMaxWorkerSegments;
	const int laneBudget = std::clamp( cores - reserved, 1, maxSegments );
	if ( !device.HasWorkerRecording() && !device.PrepareWorkerRecording( laneBudget, maxSegments ) )
		return false;
	m_Jobs.SetCountNonDestructively( laneBudget );
	for ( int i = 0; i < laneBudget; ++i )
	{
		auto *job = new CWorkerSegmentRefDX12;
		job->m_Range.instances.reset( new CasterInstanceRowsDX12 );
		job->m_Device = &device;
		job->m_Lane = i + 1;
		job->SetFlags( JF_QUEUE );
		job->SetDescription( "DX12 prepared model range" );
		m_Jobs[i] = job;
	}
	return true;
}

void CParallelRecordingDX12::Shutdown()
{
	m_Next = m_ActiveLanes = 0;
	s_ActiveLanes.store( 0, std::memory_order_relaxed );
	for ( auto *job : m_Jobs )
	{
		if ( job->m_Published )
			job->AccessEvent()->Wait();
		job->Release();
	}
	m_Jobs.Purge();
}

void CParallelRecordingDX12::BeginFrame( bool queued )
{
	const unsigned lanes = queued && g_pThreadPool
	    ? static_cast<unsigned>( std::min( m_Jobs.Count(), g_pThreadPool->NumThreads() ) )
	    : 0;
	if ( lanes != m_ActiveLanes )
	{
		m_Next = 0;
		m_ActiveLanes = lanes;
		s_ActiveLanes.store( lanes, std::memory_order_relaxed );
	}
}

PreparedModelRangeDX12 *CParallelRecordingDX12::Begin( CShaderDeviceDX12 &device, CPipelineCacheDX12 &pipeline,
    unsigned uploadBytes )
{
	if ( !m_ActiveLanes )
		return nullptr;
	// A later, shorter job can finish first. Never wait on a busy slot while preparing the next ordered range.
	// Lanes are claimed only for actual segments, so small frames fan out to fewer workers.
	unsigned lane = m_Next;
	while ( !m_Jobs[lane]->TryRecycle() )
	{
		if ( ++lane == m_ActiveLanes )
			lane = 0;
		if ( lane == m_Next )
			return nullptr;
	}
	auto *segment = device.ReserveWorkerSegment( pipeline, {}, 0, uploadBytes );
	if ( !segment )
		return nullptr;
	m_Next = lane;
	auto &job = *m_Jobs[lane];
	job.m_Segment = segment;
	job.m_Range.count = 0;
	job.m_Range.copyCount = 0;
	job.m_Range.uploadBase = segment->UploadBase();
	job.m_Range.uploadBytes = uploadBytes;
	return &job.m_Range;
}

void CParallelRecordingDX12::Publish( CShaderDeviceDX12 &device, const PreparedResourceDX12 *resources, unsigned count )
{
	auto &job = *m_Jobs[m_Next];
	if ( ++m_Next == m_ActiveLanes )
		m_Next = 0;
	Assert( count <= job.kAttachments && ( !count || job.m_Range.count ) );
	D3D12_RESOURCE_BARRIER ends[CWorkerSegmentRefDX12::kAttachments];
	unsigned endCount = 0;
	job.m_Exits = 0;
	for ( unsigned i = 0; i < count; ++i )
	{
		const auto &r = resources[i];
		r.owner.EnterSegment( *device.CommandList(), r.use );
		if ( r.use.entry != r.use.exit )
		{
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition = { r.use.resource, r.use.subresource, r.use.entry, r.use.exit };
			job.m_ExitBarriers[job.m_Exits++] = barrier;
		}
		r.owner.CommitSegmentExit( r.use );
		if ( r.use.exit != r.next )
		{
			auto &begin = job.m_ExitBarriers[job.m_Exits++];
			begin = r.use.SplitTo( r.next );
			ends[endCount++] = r.owner.EndSplit( begin );
		}
	}
	job.m_Published = true;
	device.QueueWorkerSegment( *job.m_Segment, &job );
	if ( endCount )
		device.CommandList()->ResourceBarrier( endCount, ends );
}
} // namespace shaderapidx12
