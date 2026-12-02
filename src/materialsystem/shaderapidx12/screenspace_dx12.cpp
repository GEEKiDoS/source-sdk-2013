//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Ordered legacy view, prepass and sky markers; the remaining SSR camera adapter.
//
//          Markers queue an immutable pooled refcounted packet exactly like CLightingDX12::Enqueue: Flush( false )
//          on the current render context, then QueueFunctor through the explicit CMemberFunctor0 /
//          CFuncMemPolicyRefCount pair (tier1's CreateRefCountingFunctor never instantiates upstream), or a direct
//          replay when there is no call queue.
//
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "shaderapi/ishaderapidx12lighting.h"
#include "materialsystem/imaterialsystem.h"
#include "tier2/tier2.h"
#include "tier1/callqueue.h"
#include "tier1/refcount.h"
#include "tier0/dbg.h"
#include <atomic>
#include <cstring>

namespace shaderapidx12
{
namespace
{
enum ScreenSpaceOpDX12
{
	ScreenSpaceBeginView,
	ScreenSpaceEndView,
	ScreenSpaceBeginDepthPrepass,
	ScreenSpaceEndDepthPrepass,
	ScreenSpaceBeginSkybox,
	ScreenSpaceEndSkybox,
};

} // namespace

//-----------------------------------------------------------------------------
// Purpose: Pooled marker packet; the queue functor AddRefs it for the queue's lifetime
//-----------------------------------------------------------------------------
struct CShaderAPIDX12::ScreenSpacePacketDX12 final : IRefCounted
{
	CShaderAPIDX12 *owner = nullptr;
	std::atomic<int> references{ 1 };
	int operation = 0;
	DX12ScreenSpaceViewDesc view{};
	int AddRef() override { return ++references; }
	int Release() override
	{
		const int count = --references;
		if ( !count )
			owner->RecycleScreenSpacePacket( this );
		return count;
	}
	void Replay() { owner->ExecuteScreenSpacePacket( this ); }
};

CShaderAPIDX12::ScreenSpacePacketDX12 *CShaderAPIDX12::ScreenSpacePacket( int nOperation )
{
	ScreenSpacePacketDX12 *packet;
	{
		AUTO_LOCK( m_ScreenSpacePackets.mutex );
		if ( m_ScreenSpacePackets.free.Count() )
		{
			packet = m_ScreenSpacePackets.free.Tail();
			m_ScreenSpacePackets.free.RemoveMultipleFromTail( 1 );
			packet->references.store( 1 );
		}
		else
			packet = new ScreenSpacePacketDX12;
	}
	packet->owner = this;
	packet->operation = nOperation;
	packet->view = {};
	return packet;
}

void CShaderAPIDX12::RecycleScreenSpacePacket( ScreenSpacePacketDX12 *pPacket )
{
	AUTO_LOCK( m_ScreenSpacePackets.mutex );
	m_ScreenSpacePackets.free.AddToTail( pPacket );
}

void CShaderAPIDX12::PurgeScreenSpacePackets()
{
	AUTO_LOCK( m_ScreenSpacePackets.mutex );
	for ( ScreenSpacePacketDX12 *packet : m_ScreenSpacePackets.free )
		delete packet;
	m_ScreenSpacePackets.free.RemoveAll();
}

//-----------------------------------------------------------------------------
// Purpose: Orders the marker behind the material command stream (CLightingDX12::Enqueue pattern)
//-----------------------------------------------------------------------------
void CShaderAPIDX12::EnqueueScreenSpacePacket( ScreenSpacePacketDX12 *pPacket )
{
	if ( g_pMaterialSystem )
	{
		CMatRenderContextPtr context( g_pMaterialSystem );
		// The marker must follow the material command stream even when this thread temporarily owns the device;
		// Flush drains buffered draws, it is not a GPU wait.
		context->Flush( false );
		ICallQueue *queue = context->GetCallQueue();
		if ( queue )
		{
			typedef CMemberFunctor0<ScreenSpacePacketDX12 *, void ( ScreenSpacePacketDX12::* )(), CFunctorBase, CFuncMemPolicyRefCount<ScreenSpacePacketDX12 *> > ReplayFunctor_t;
			CFunctor *functor = new ReplayFunctor_t( pPacket, &ScreenSpacePacketDX12::Replay );
			queue->QueueFunctor( functor );
			functor->Release();
		}
		else
			pPacket->Replay();
	}
	else
		pPacket->Replay();
	pPacket->Release();
}

void CShaderAPIDX12::ExecuteScreenSpacePacket( ScreenSpacePacketDX12 *pPacket )
{
	switch ( pPacket->operation )
	{
	case ScreenSpaceBeginView: ReplayScreenSpaceBeginView( pPacket->view ); break;
	case ScreenSpaceEndView: ReplayScreenSpaceEndView(); break;
	case ScreenSpaceBeginDepthPrepass: ReplayDepthPrepass( true ); break;
	case ScreenSpaceEndDepthPrepass: ReplayDepthPrepass( false ); break;
	case ScreenSpaceBeginSkybox: ReplaySkybox( true ); break;
	case ScreenSpaceEndSkybox: ReplaySkybox( false ); break;
	default: break;
	}
}

//-----------------------------------------------------------------------------
// IShaderAPIDX12ScreenSpace: every method copies its arguments into a packet and queues it
//-----------------------------------------------------------------------------
void CShaderAPIDX12::BeginView( const DX12ScreenSpaceViewDesc &view )
{
	ScreenSpacePacketDX12 *packet = ScreenSpacePacket( ScreenSpaceBeginView );
	packet->view = view;
	EnqueueScreenSpacePacket( packet );
}

void CShaderAPIDX12::EndView()
{
	EnqueueScreenSpacePacket( ScreenSpacePacket( ScreenSpaceEndView ) );
}

void CShaderAPIDX12::BeginDepthPrepass()
{
	EnqueueScreenSpacePacket( ScreenSpacePacket( ScreenSpaceBeginDepthPrepass ) );
}

void CShaderAPIDX12::EndDepthPrepass()
{
	EnqueueScreenSpacePacket( ScreenSpacePacket( ScreenSpaceEndDepthPrepass ) );
}

void CShaderAPIDX12::ReplayDepthPrepass( bool bBegin )
{
	// The preceding buffered draws belong to the old pass, including at END.
	FlushBufferedPrimitives();
	m_bDepthPrepass = bBegin;
	m_bDepthPrepassResolved = !bBegin;
	if ( m_pDevice ) m_pDevice->RequestSceneRecordingBoundary();
	// Coverage twins use a different native material block binding; restore ordinary PS metadata on the
	// first draw of the next pass even when the last material/dynamic index happens to be unchanged.
	m_bNamedPixelShaderDirty = !m_ActiveSnapshot.pixelShaderName.empty();
}

void CShaderAPIDX12::BeginSkybox()
{
	EnqueueScreenSpacePacket( ScreenSpacePacket( ScreenSpaceBeginSkybox ) );
}

void CShaderAPIDX12::EndSkybox()
{
	EnqueueScreenSpacePacket( ScreenSpacePacket( ScreenSpaceEndSkybox ) );
}

void CShaderAPIDX12::ReplaySkybox( bool bBegin )
{
	// Buffered geometry belongs to the preceding pass, including the final sky draws at END.
	FlushBufferedPrimitives();
	const bool stencilEnabled = m_bStencilEnabled;
	const int stencilReference = m_nStencilRef;
	const uint8_t stencilReadMask = m_nStencilReadMask, stencilWriteMask = m_nStencilWriteMask;
	const StencilComparisonFunction_t stencilCompare = m_StencilCompare;
	const StencilOperation_t stencilFail = m_StencilFailOp, stencilDepthFail = m_StencilDepthFailOp, stencilPass = m_StencilPassOp;
	m_bStencilEnabled = true;
	m_nStencilRef = kSkyboxStencilBit;
	m_nStencilReadMask = m_nStencilWriteMask = kSkyboxStencilBit;
	m_StencilCompare = bBegin ? STENCILCOMPARISONFUNCTION_ALWAYS : STENCILCOMPARISONFUNCTION_EQUAL;
	m_StencilFailOp = STENCILOPERATION_KEEP;
	m_StencilDepthFailOp = bBegin ? STENCILOPERATION_ZERO : STENCILOPERATION_KEEP;
	m_StencilPassOp = bBegin ? STENCILOPERATION_REPLACE : STENCILOPERATION_ZERO;
	if ( bBegin )
	{
		// z=1 passes only clear depth; depth failure explicitly removes any stale sky bit on covered pixels.
		DrawMaskedClear( false, false, false, nullptr, true, true );
	}
	else
	{
		// Restore far depth only where sky was admitted, and remove just its reserved stencil bit.
		DrawMaskedClear( false, false, true, nullptr, true );
	}
	m_bStencilEnabled = stencilEnabled;
	m_nStencilRef = stencilReference;
	m_nStencilReadMask = stencilReadMask;
	m_nStencilWriteMask = stencilWriteMask;
	m_StencilCompare = stencilCompare;
	m_StencilFailOp = stencilFail;
	m_StencilDepthFailOp = stencilDepthFail;
	m_StencilPassOp = stencilPass;
	m_bSkyboxPass = bBegin;
}

//-----------------------------------------------------------------------------
// Purpose: Latches legacy scene eligibility for the prop fast path and G-buffer attachments.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReplayScreenSpaceBeginView( const DX12ScreenSpaceViewDesc &view )
{
	FlushBufferedPrimitives();
	auto &state = m_ScreenSpace;
	state.active = m_pDevice && m_pDevice->CommandList() && m_pDevice->SceneColor() &&
		m_pDevice->SceneDepth() && m_RenderTargets[0] == SHADER_RENDERTARGET_BACKBUFFER &&
		m_hDepthTarget == SHADER_RENDERTARGET_DEPTHBUFFER && view.width > 0 && view.height > 0;
	state.ssrCapture = state.active && view.ssrCapture;
}

void CShaderAPIDX12::ReplayScreenSpaceEndView()
{
	FlushBufferedPrimitives();
	m_bDepthPrepassResolved = false;
	m_ScreenSpace = {};
}

//-----------------------------------------------------------------------------
// Purpose: Ends legacy view and prepass state on device reset.
//-----------------------------------------------------------------------------
void CShaderAPIDX12::ReleaseScreenSpaceResources()
{
	m_ScreenSpace = ScreenSpaceViewStateDX12{};
	m_bDepthPrepass = false;
	m_bDepthPrepassResolved = false;
	m_bSkyboxPass = false;
}
} // namespace shaderapidx12
