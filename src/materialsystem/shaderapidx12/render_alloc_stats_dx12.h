// Counts tier0 allocation requests on the DX12 recording owner between frame boundaries.
#pragma once

namespace shaderapidx12
{
void BeginRenderAllocFrame();
void FinishRenderAllocFrame();
void SetRenderAllocOwner( bool active );
void PrintRenderAllocStats( unsigned nFrames );

struct WorkerAllocScopeDX12
{
	unsigned start;
	bool active, previous, previousResolver, previousWorker;
};

WorkerAllocScopeDX12 BeginWorkerAllocScope( bool modelResolver = false );
bool EndWorkerAllocScope( WorkerAllocScopeDX12 scope, unsigned &requests );
void ShutdownRenderAllocStats();
}
