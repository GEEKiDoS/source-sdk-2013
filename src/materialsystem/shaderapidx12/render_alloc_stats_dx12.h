// Counts tier0 allocation requests on the DX12 recording owner between frame boundaries.
#pragma once

namespace shaderapidx12
{
void BeginRenderAllocFrame();
void FinishRenderAllocFrame();
void SetRenderAllocOwner( bool active );
void PrintRenderAllocStats( unsigned nFrames );

enum RenderAllocWorkDX12
{
	RenderAllocDrawDX12,
	RenderAllocDispatchDX12,
	RenderAllocWorkCountDX12,
};

extern thread_local bool g_bCountRenderOwnerAllocDX12;
void RecordOwnerAllocPacketDX12( RenderAllocWorkDX12 work );

inline void CountOwnerAllocPacketDX12( RenderAllocWorkDX12 work )
{
	if ( g_bCountRenderOwnerAllocDX12 )
		RecordOwnerAllocPacketDX12( work );
}

// Nested mesh, material and packet work belongs to the outermost owner scope.
class COwnerRenderAllocScopeDX12
{
public:
	explicit COwnerRenderAllocScopeDX12( RenderAllocWorkDX12 work ) : m_Active( g_bCountRenderOwnerAllocDX12 && Begin( work ) )
	{
	}

	~COwnerRenderAllocScopeDX12()
	{
		if ( m_Active )
			End();
	}

	COwnerRenderAllocScopeDX12( const COwnerRenderAllocScopeDX12 & ) = delete;
	COwnerRenderAllocScopeDX12 &operator=( const COwnerRenderAllocScopeDX12 & ) = delete;

private:
	static bool Begin( RenderAllocWorkDX12 work );
	static void End();
	const bool m_Active;
};

struct WorkerAllocScopeDX12
{
	unsigned start;
	bool active, previous, previousWorker;
};

WorkerAllocScopeDX12 BeginWorkerAllocScope();
bool EndWorkerAllocScope( WorkerAllocScopeDX12 scope, unsigned &requests );
void ShutdownRenderAllocStats();
} // namespace shaderapidx12
