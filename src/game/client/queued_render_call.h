// Store client callbacks in the render-data generation that owns their queued frame.
#ifndef QUEUED_RENDER_CALL_H
#define QUEUED_RENDER_CALL_H

#include "materialsystem/imaterialsystem.h"
#include "tier1/callqueue.h"

namespace queued_render_call
{
template <typename Call>
class CFrameFunctor final : public CFunctor
{
public:
	explicit CFrameFunctor( const Call &call ) : m_Call( call ) {}

	int AddRef() override { return ++m_References; }
	int Release() override
	{
		const int references = --m_References;
		if ( !references )
			this->~CFrameFunctor();
		return references;
	}
	void operator()() override { m_Call(); }

private:
	CInterlockedInt m_References{ 0 };
	Call m_Call;
};
}

template <typename Call>
void QueueRenderCall( IMatRenderContext *context, ICallQueue *queue, const Call &call )
{
	using Functor = queued_render_call::CFrameFunctor<Call>;
	auto *storage = static_cast<Functor *>( context->LockRenderData( static_cast<int>( sizeof( Functor ) ) ) );
	queue->QueueFunctor( Construct<Functor, const Call &>( storage, call ) );
	// The packet releases the callback before its frame storage is recycled.
	context->UnlockRenderData( storage );
}

#endif
