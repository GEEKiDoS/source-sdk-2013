// Opt-in allocation tracing on the recording owner; the SDK allocator keeps its native object and ABI.
#include "render_alloc_stats_dx12.h"
#include "tier0/dbg.h"
#include "tier0/threadtools.h"
#include "tier1/convar.h"

#include <cstdlib>
#include <cstring>
#include <intrin.h>
#include <windows.h>

namespace shaderapidx12
{
thread_local bool g_bCountRenderOwnerAllocDX12;

namespace
{
constexpr unsigned kHistoryFrames = 1024;
constexpr unsigned kSampleStride = 64;
constexpr unsigned kSamplesPerFrame = 32;
constexpr unsigned kSdkSlots = 38;
constexpr unsigned kHookSlots = 4;

struct OwnerWorkAllocationsDX12
{
	unsigned long long scopes, packets, unscopedPackets, allocatingScopes, requests;
};

struct FrameAllocations_t
{
	unsigned m_nCalls;
	unsigned m_nSamples;
	const void *m_Sites[kSamplesPerFrame];
	OwnerWorkAllocationsDX12 m_Work[RenderAllocWorkCountDX12];
};

struct RecordedFrame_t : FrameAllocations_t
{
	DWORD m_nThread;
};

// Command thread requests; all hook transitions and history writes belong to the serialized recording owner.
CInterlockedInt s_nEnabled;
CInterlockedInt s_nReportFrames;
CInterlockedInt s_nRejected;
CInterlockedInt s_bInstalled;
HMODULE s_hBackend;
void ***s_ppAllocatorVtable;
void **s_pOriginalVtable;
void *s_Vtable[kSdkSlots + 1];
RecordedFrame_t s_History[kHistoryFrames];
unsigned s_nHead;
unsigned s_nFrameCount;
// A frame can span an exclusive material transaction. The recording-owner handoff serializes this state.
FrameAllocations_t s_Current;
bool s_bFrameOpen;
thread_local bool s_bCounting;
thread_local RenderAllocWorkDX12 s_OwnerWork = RenderAllocWorkCountDX12;
thread_local unsigned s_nOwnerWorkStart;
thread_local bool s_bWorkerCounting;
thread_local unsigned s_nWorkerCalls;

void SetCountRequested( IConVar *pVar, const char *, float )
{
	s_nEnabled = ConVarRef( pVar ).GetBool() ? 1 : 0;
}

ConVar mat_dx12_alloc_count( "mat_dx12_alloc_count", "0", FCVAR_NONE,
    "Count SDK tier0 Alloc/Realloc requests on the DX12 owner, with draw and dispatch scope totals.", SetCountRequested );

void CountRequest( const void *pCaller )
{
	// Keep realloc(nullptr) or allocator-internal callbacks from counting their nested calls twice.
	s_bCounting = false;
	if ( s_bWorkerCounting )
		++s_nWorkerCalls;
	if ( g_bCountRenderOwnerAllocDX12 && s_Current.m_nCalls++ % kSampleStride == 0 &&
	    s_Current.m_nSamples < kSamplesPerFrame )
		s_Current.m_Sites[s_Current.m_nSamples++] = pCaller;
}

template <unsigned Slot>
void *Alloc( void *pAllocator, size_t nSize )
{
	const bool bCount = s_bCounting;
	if ( bCount )
		CountRequest( _ReturnAddress() );
	using Fn = void *(*)( void *, size_t );
	void *pResult = reinterpret_cast<Fn>( s_pOriginalVtable[Slot] )( pAllocator, nSize );
	if ( bCount )
		s_bCounting = true;
	return pResult;
}

template <unsigned Slot>
void *Realloc( void *pAllocator, void *pMem, size_t nSize )
{
	const bool bCount = s_bCounting;
	if ( bCount )
		CountRequest( _ReturnAddress() );
	using Fn = void *(*)( void *, void *, size_t );
	void *pResult = reinterpret_cast<Fn>( s_pOriginalVtable[Slot] )( pAllocator, pMem, nSize );
	if ( bCount )
		s_bCounting = true;
	return pResult;
}

bool BindAllocator()
{
	HMODULE hTier0 = GetModuleHandleA( "tier0.dll" );
	if ( !hTier0 )
		return false;
	auto *pExport = reinterpret_cast<void **>( GetProcAddress( hTier0, "g_pMemAlloc" ) );
	if ( !pExport || !*pExport )
		return false;
	auto ***ppVtable = static_cast<void ***>( *pExport );
	void **pVtable = *ppVtable;
	const uintptr_t nBase = reinterpret_cast<uintptr_t>( hTier0 );
	// SDK 2013 MP x64 has paired Alloc/Realloc slots, unlike public IMemAlloc. Refuse unknown layouts.
	constexpr uintptr_t kAllocRva[kHookSlots] = { 0x88c0, 0x85d0, 0x86d0, 0x86d0 };
	if ( reinterpret_cast<uintptr_t>( pVtable ) != nBase + 0x42e70 )
		return false;
	for ( unsigned i = 0; i < kHookSlots; ++i )
	{
		if ( reinterpret_cast<uintptr_t>( pVtable[i] ) != nBase + kAllocRva[i] )
			return false;
	}

	// A foreign thread can still be executing a wrapper after the vptr goes back to native.
	// Hold a normal loader reference until shutdown, not a process-lifetime pin.
	if ( !GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
	         reinterpret_cast<LPCSTR>( &BindAllocator ), &s_hBackend ) )
		return false;
	memcpy( s_Vtable, pVtable - 1, sizeof( s_Vtable ) ); // Include MSVC's RTTI slot.
	s_Vtable[1] = reinterpret_cast<void *>( &Alloc<0> );
	s_Vtable[2] = reinterpret_cast<void *>( &Alloc<1> );
	s_Vtable[3] = reinterpret_cast<void *>( &Realloc<2> );
	s_Vtable[4] = reinterpret_cast<void *>( &Realloc<3> );
	s_pOriginalVtable = pVtable;
	s_ppAllocatorVtable = ppVtable;
	return true;
}

void RestoreAllocator()
{
	if ( !s_bInstalled )
		return;
	s_bCounting = g_bCountRenderOwnerAllocDX12 = s_bFrameOpen = false;
	ThreadInterlockedCompareExchangePointer( reinterpret_cast<void *volatile *>( s_ppAllocatorVtable ),
	    s_pOriginalVtable, s_Vtable + 1 );
	s_bInstalled = false;
	s_nReportFrames = 0;
}

const RecordedFrame_t &GetFrame( unsigned nAge )
{
	return s_History[( s_nHead + kHistoryFrames - 1 - nAge ) % kHistoryFrames];
}

void PrintModules( unsigned nFrames )
{
	struct ModuleCount_t
	{
		HMODULE m_hModule;
		unsigned m_nSamples;
	};

	ModuleCount_t modules[64]{};
	unsigned nModules = 0, nOther = 0;
	for ( unsigned i = 0; i < nFrames; ++i )
	{
		const RecordedFrame_t &frame = GetFrame( i );
		for ( unsigned j = 0; j < frame.m_nSamples; ++j )
		{
			HMODULE hModule = nullptr;
			GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			    static_cast<LPCSTR>( frame.m_Sites[j] ), &hModule );
			unsigned k = 0;
			while ( k < nModules && modules[k].m_hModule != hModule )
				++k;
			if ( k == ARRAYSIZE( modules ) )
			{
				++nOther;
				continue;
			}
			if ( k == nModules )
				modules[nModules++].m_hModule = hModule;
			++modules[k].m_nSamples;
		}
	}
	for ( unsigned i = 0; i < MIN( nModules, 5u ); ++i )
	{
		unsigned nBest = 0;
		for ( unsigned k = 1; k < nModules; ++k )
		{
			if ( modules[k].m_nSamples > modules[nBest].m_nSamples )
				nBest = k;
		}
		char path[MAX_PATH];
		const char *pName = "<unknown>";
		if ( modules[nBest].m_hModule && GetModuleFileNameA( modules[nBest].m_hModule, path, ARRAYSIZE( path ) ) )
		{
			const char *pSlash = strrchr( path, '\\' );
			pName = pSlash ? pSlash + 1 : path;
		}
		Msg( "ShaderAPIDX12 render alloc module: %s %u sampled calls\n", pName, modules[nBest].m_nSamples );
		modules[nBest].m_nSamples = 0;
	}
	for ( unsigned i = 0; i < nModules; ++i )
		nOther += modules[i].m_nSamples;
	if ( nOther )
		Msg( "ShaderAPIDX12 render alloc module: <other> %u sampled calls\n", nOther );
}

CON_COMMAND( mat_dx12_alloc_stats, "Report recent DX12 recording-owner allocations: mat_dx12_alloc_stats [frames]" )
{
	if ( args.ArgC() > 2 )
	{
		Msg( "Usage: mat_dx12_alloc_stats [frames]\n" );
		return;
	}
	if ( !s_nEnabled || s_nRejected )
	{
		Msg( "ShaderAPIDX12 render allocation counting is inactive (mat_dx12_alloc_count 1 enables it).\n" );
		return;
	}
	const int nFrames = args.ArgC() == 2 ? atoi( args[1] ) : 120;
	s_nReportFrames = clamp( nFrames, 1, static_cast<int>( kHistoryFrames ) );
}
} // namespace

bool COwnerRenderAllocScopeDX12::Begin( RenderAllocWorkDX12 work )
{
	if ( s_OwnerWork != RenderAllocWorkCountDX12 )
		return false;
	s_OwnerWork = work;
	s_nOwnerWorkStart = s_Current.m_nCalls;
	return true;
}

void COwnerRenderAllocScopeDX12::End()
{
	auto &entry = s_Current.m_Work[s_OwnerWork];
	const unsigned requests = s_Current.m_nCalls - s_nOwnerWorkStart;
	++entry.scopes;
	entry.allocatingScopes += requests != 0;
	entry.requests += requests;
	s_OwnerWork = RenderAllocWorkCountDX12;
}

void RecordOwnerAllocPacketDX12( RenderAllocWorkDX12 work )
{
	auto &entry = s_Current.m_Work[work];
	++entry.packets;
	entry.unscopedPackets += s_OwnerWork != work;
}

WorkerAllocScopeDX12 BeginWorkerAllocScope()
{
	const WorkerAllocScopeDX12 scope{ s_nWorkerCalls, s_bInstalled != 0 && s_nEnabled != 0, s_bCounting,
	    s_bWorkerCounting };
	if ( scope.active )
		s_bCounting = s_bWorkerCounting = true;
	return scope;
}

bool EndWorkerAllocScope( WorkerAllocScopeDX12 scope, unsigned &requests )
{
	s_bCounting = scope.previous;
	s_bWorkerCounting = scope.previousWorker;
	requests = s_nWorkerCalls - scope.start;
	return scope.active && s_bInstalled && s_nEnabled;
}

void BeginRenderAllocFrame()
{
	if ( !s_nEnabled )
	{
		RestoreAllocator();
		if ( s_nRejected )
			s_nRejected = 0;
		return;
	}
	if ( s_nRejected )
		return;
	if ( !s_bInstalled )
	{
		if ( ( !s_ppAllocatorVtable && !BindAllocator() ) ||
		    !ThreadInterlockedAssignPointerIf( reinterpret_cast<void *volatile *>( s_ppAllocatorVtable ),
		        s_Vtable + 1, s_pOriginalVtable ) )
		{
			s_nRejected = 1;
			Warning( "ShaderAPIDX12: tier0 allocator ABI not recognized; allocation counting not installed.\n" );
			return;
		}
		s_bInstalled = true;
		s_nHead = s_nFrameCount = 0;
	}
	s_Current.m_nCalls = s_Current.m_nSamples = 0;
	for ( auto &work : s_Current.m_Work )
		work = {};
	g_bCountRenderOwnerAllocDX12 = s_bFrameOpen = s_bCounting = true;
}

void FinishRenderAllocFrame()
{
	if ( !s_bFrameOpen )
		return;
	Assert( s_OwnerWork == RenderAllocWorkCountDX12 );
	g_bCountRenderOwnerAllocDX12 = s_bFrameOpen = s_bCounting = false;
	RecordedFrame_t &frame = s_History[s_nHead];
	frame.m_nCalls = s_Current.m_nCalls;
	frame.m_nSamples = s_Current.m_nSamples;
	memcpy( frame.m_Sites, s_Current.m_Sites, frame.m_nSamples * sizeof( frame.m_Sites[0] ) );
	memcpy( frame.m_Work, s_Current.m_Work, sizeof( frame.m_Work ) );
	frame.m_nThread = GetCurrentThreadId();
	s_nHead = ( s_nHead + 1 ) % kHistoryFrames;
	s_nFrameCount = MIN( s_nFrameCount + 1, kHistoryFrames );
	const int nRequested = s_nReportFrames;
	if ( nRequested && s_nReportFrames.AssignIf( nRequested, 0 ) )
	{
		const unsigned nFrames = MIN( static_cast<unsigned>( nRequested ), s_nFrameCount );
		PrintRenderAllocStats( nFrames );
		PrintModules( nFrames );
		Msg( "ShaderAPIDX12 render alloc report: %u frames\n", nFrames );
	}
}

void SetRenderAllocOwner( bool active )
{
	g_bCountRenderOwnerAllocDX12 = active && s_bFrameOpen;
	s_bCounting = g_bCountRenderOwnerAllocDX12 || s_bWorkerCounting;
}

void PrintRenderAllocStats( unsigned nFrames )
{
	nFrames = MIN( s_nFrameCount, nFrames );
	if ( !s_bInstalled || !nFrames )
		return;
	unsigned nMin = GetFrame( 0 ).m_nCalls, nMax = nMin;
	DWORD nThread = GetFrame( 0 ).m_nThread;
	unsigned long long nTotal = 0;
	OwnerWorkAllocationsDX12 totals[RenderAllocWorkCountDX12]{};
	for ( unsigned i = 0; i < nFrames; ++i )
	{
		const RecordedFrame_t &frame = GetFrame( i );
		nMin = MIN( nMin, frame.m_nCalls );
		nMax = MAX( nMax, frame.m_nCalls );
		nTotal += frame.m_nCalls;
		for ( int kind = 0; kind < RenderAllocWorkCountDX12; ++kind )
		{
			auto &total = totals[kind];
			const auto &work = frame.m_Work[kind];
			total.scopes += work.scopes;
			total.packets += work.packets;
			total.unscopedPackets += work.unscopedPackets;
			total.allocatingScopes += work.allocatingScopes;
			total.requests += work.requests;
		}
		if ( nThread != frame.m_nThread )
			nThread = 0;
	}
	const bool bCounting = s_bCounting;
	s_bCounting = false;
	Msg( "ShaderAPIDX12 render alloc/frame: min %u avg %.3f max %u total %llu (%u frames) tid %lu\n",
	    nMin, static_cast<double>( nTotal ) / nFrames, nMax, nTotal, nFrames, nThread );
	static constexpr const char *names[] = { "draw", "dispatch" };
	for ( int kind = 0; kind < RenderAllocWorkCountDX12; ++kind )
	{
		const auto &total = totals[kind];
		Msg( "ShaderAPIDX12 owner alloc/%s: scopes %llu packets %llu unscoped %llu allocatingScopes %llu"
		     " requests %llu (%u frames) tid %lu\n",
		    names[kind], total.scopes, total.packets, total.unscopedPackets, total.allocatingScopes, total.requests,
		    nFrames, nThread );
	}
	s_bCounting = bCounting;
}

void ShutdownRenderAllocStats()
{
	RestoreAllocator();
	if ( s_hBackend )
	{
		FreeLibrary( s_hBackend ); // The app system still holds its normal module reference here.
		s_hBackend = nullptr;
		s_ppAllocatorVtable = nullptr;
	}
}
} // namespace shaderapidx12
