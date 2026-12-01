// Prepared model ranges contain only fence-retained bindings, GPU views and draw arguments.
#pragma once

#include "command_recorder_dx12.h"
#include "resources_dx12.h"
#include "tier1/utlvector.h"
#include <memory>

namespace shaderapidx12
{
struct PreparedModelViewDX12
{
	D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8], dsv;
	UINT colorCount;
	D3D12_VIEWPORT viewport;
	D3D12_RECT scissor;
};

struct ResolvedDrawCommandDX12
{
	RecordedPipelineDX12 *pipeline;
	UINT stencil, count, instances, first;
	bool indexed;

	void Emit( CCommandRecorderDX12 &recorder ) const
	{
		recorder.PipelineDraw( pipeline, stencil, indexed, count, instances, first );
	}
};

struct PreparedModelDrawDX12
{
	ResolvedDrawCommandDX12 command;
	CCommandRecorderDX12::DrawBindings roots;
	D3D12_GPU_VIRTUAL_ADDRESS continuedTransforms; // Nonzero: keep the preceding roots, change only space 7.
	D3D12_VERTEX_BUFFER_VIEW vertices[18];
	UINT vertexCount;
	D3D12_INDEX_BUFFER_VIEW indices;
	D3D12_PRIMITIVE_TOPOLOGY topology;
};

void EmitPreparedModelRange( CCommandRecorderDX12 &commands, const PreparedModelViewDX12 &view,
                             const PreparedModelDrawDX12 *draws, unsigned count );
void ObserveRecordingOwner();
void CountModelResolverAllocations( unsigned requests );
// Called only by the job that owns the lane. Root tables are resolved GPU handles, never material or texture slots.
void RecordPreparedModelRange( CWorkerRecordingLaneDX12 &lane, const PreparedModelViewDX12 &view,
    const PreparedModelDrawDX12 *draws, unsigned count, const D3D12_RESOURCE_BARRIER *exitBarriers, unsigned exits );

// One block swaps from the collecting owner to the job. No palettes or linked instance rows are recopied at fan-out.
struct CasterInstanceRowsDX12
{
	static constexpr unsigned kInstances = 4096, kPaletteFloats = 53 * 12;

	CasterInstanceRowsDX12() { palettes.EnsureCapacity( kInstances * kPaletteFloats ); }

	float rows[kInstances][12];
	uint16_t palette[kInstances], next[kInstances];
	CUtlVector<float> palettes;
};

struct PreparedModelRangeDX12
{
	static constexpr unsigned kCapacity = 512;
	PreparedModelViewDX12 view;
	std::unique_ptr<PreparedModelDrawDX12[]> draws{ new PreparedModelDrawDX12[kCapacity] };

	struct Copy
	{
		unsigned offset;
		uint16_t head;
		bool skinned;
	};

	Copy copies[kCapacity];
	std::unique_ptr<CasterInstanceRowsDX12> instances;
	D3D12_GPU_VIRTUAL_ADDRESS uploadBase;
	enum class Pass
	{
		Caster,
		Opaque,
		Depth
	} pass;
	unsigned uploadBytes, copyCount;
	unsigned count;
};

class CShaderDeviceDX12;
class CPipelineCacheDX12;
class CWorkerSegmentRefDX12;
void StartPreparedModelJob( CWorkerSegmentRefDX12 *job );

// Owner-only physical state slots. Jobs receive barrier values, never references to these slots.
struct PreparedResourceDX12
{
	CResourceStateRefDX12 owner;
	ResourceSegmentUseDX12 use;
	D3D12_RESOURCE_STATES next;
};

class CParallelRecordingDX12
{
public:
	bool Initialize( CShaderDeviceDX12 &device );
	void Shutdown();
	PreparedModelRangeDX12 *Begin( CShaderDeviceDX12 &device, CPipelineCacheDX12 &pipeline, unsigned uploadBytes );
	void Publish( CShaderDeviceDX12 &device, const PreparedResourceDX12 *resources, unsigned count );

private:
	// Only the recording owner selects slots. A published slot belongs to its job until completion.
	CWorkerSegmentRefDX12 *m_Jobs[2]{};
	unsigned m_Next = 0;
};
} // namespace shaderapidx12
