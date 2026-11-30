// Publish immutable draws and ordered changes to the material call queue.
#include "studio_internal.h"

#include "materialsystem/itexture.h"
#include "tier1/callqueue.h"

#include <climits>
#include <new>

namespace studio
{
namespace
{
constexpr float kZeroFlexWeights[MAXSTUDIOFLEXDESC]{};

template<typename T> void Retain( T *p )
{
	if ( p )
		p->AddRef();
}

template<typename T> void Release( T *p )
{
	if ( p )
		p->Release();
}

void ReleaseDecal( CStudioDecalHandle *pHandle )
{
	if ( pHandle && --pHandle->m_Refs == 0 )
	{
		DestroyDecalStorage( pHandle->m_pList );
		ReleaseModel( *pHandle->m_pModel );
		delete pHandle;
	}
}

void RetainShadow( const CStudioShadow &shadow )
{
	Retain( shadow.m_pMaterial );
	Retain( shadow.m_pDepthTexture );
	if ( shadow.m_IsFlashlight )
		Retain( shadow.m_Flashlight.m_pSpotlightTexture );
}

void ReleaseShadow( const CStudioShadow &shadow )
{
	if ( shadow.m_IsFlashlight )
		Release( shadow.m_Flashlight.m_pSpotlightTexture );
	Release( shadow.m_pDepthTexture );
	Release( shadow.m_pMaterial );
}

// Only queued packets need a releasable functor. The queue may execute it or just release it.
template<typename T> class CStudioFunctor final : public CFunctor
{
public:
	template<typename U> explicit CStudioFunctor( const U &data ) : m_Data( data ) {}
	int AddRef() override { return ++m_Refs; }
	int Release() override
	{
		const int refs = --m_Refs;
		if ( !refs )
			this->~CStudioFunctor();
		return refs;
	}
	void operator()() override
	{
		CMatRenderContextPtr ctx( &Materials() );
		Assert( !ctx->GetCallQueue() );
		m_Data.Replay( *ctx );
	}

private:
	CInterlockedInt m_Refs{ 1 };
	T m_Data;
};

struct CDrawCommand
{
	explicit CDrawCommand( const CStudioPacket &draw ) : m_Draw( draw )
	{
		AddModelRef( *m_Draw.m_List.m_pModel );
		if ( m_Draw.m_pDecals )
			++m_Draw.m_pDecals->m_Refs;
		Retain( m_Draw.m_State.m_pForcedMaterial );
		if ( m_Draw.m_pProjection )
			Retain( m_Draw.m_pProjection->m_pMaterial );
		if ( m_Draw.m_pColors )
		{
			for ( int i = 0; i < m_Draw.m_List.m_pModel->m_ColorMeshCount; ++i )
				Retain( m_Draw.m_pColors[i].m_pLightmap );
		}
	}
	~CDrawCommand()
	{
		if ( m_Draw.m_pColors )
		{
			for ( int i = 0; i < m_Draw.m_List.m_pModel->m_ColorMeshCount; ++i )
				Release( m_Draw.m_pColors[i].m_pLightmap );
		}
		if ( m_Draw.m_pProjection )
			Release( m_Draw.m_pProjection->m_pMaterial );
		Release( m_Draw.m_State.m_pForcedMaterial );
		ReleaseDecal( m_Draw.m_pDecals );
		ReleaseModel( *m_Draw.m_List.m_pModel );
	}
	void Replay( IMatRenderContext &ctx ) const { ReplayDraw( ctx, m_Draw ); }

private:
	const CStudioPacket m_Draw;
};

struct CFrameCommand
{
	bool m_Begin;
	void Replay( IMatRenderContext &ctx ) const { ReplayStudioFrame( ctx, m_Begin ); }
};

struct CShadowCommand
{
	explicit CShadowCommand( const CStudioShadow &shadow ) : m_Shadow( shadow ) { RetainShadow( m_Shadow ); }
	CShadowCommand( const CShadowCommand &other ) : CShadowCommand( other.m_Shadow ) {}
	~CShadowCommand() { ReleaseShadow( m_Shadow ); }
	void Replay( IMatRenderContext &ctx ) const { ReplayStudioShadow( ctx, m_Shadow ); }
	CStudioShadow m_Shadow;
};

struct CClearShadowsCommand
{
	void Replay( IMatRenderContext &ctx ) const { ClearStudioShadows( ctx ); }
};

struct CRegisterModelPropLodsCommand
{
	explicit CRegisterModelPropLodsCommand( const CPreparedModel &model ) : m_Model( model )
	{
		AddModelRef( model );
	}
	CRegisterModelPropLodsCommand( const CRegisterModelPropLodsCommand &other ) :
		CRegisterModelPropLodsCommand( other.m_Model ) {}
	~CRegisterModelPropLodsCommand() { ReleaseModel( m_Model ); }
	void Replay( IMatRenderContext & ) const { RegisterModelPropLods( m_Model ); }
	const CPreparedModel &m_Model;
};

struct CRetireModelCommand
{
	// Takes the registry's reference, including if the command is discarded without replay.
	explicit CRetireModelCommand( const CPreparedModel &model ) : m_Model( model ) {}
	CRetireModelCommand( const CRetireModelCommand & ) = delete;
	~CRetireModelCommand()
	{
		RetireModelPropLods( m_Model );
		ReleaseModel( m_Model );
	}
	void Replay( IMatRenderContext &ctx ) const { ctx.Flush( false ); }
	const CPreparedModel &m_Model;
};

struct CDestroyDecalsCommand
{
	explicit CDestroyDecalsCommand( CStudioDecalHandle &handle ) : m_Handle( handle ) { ++handle.m_Refs; }
	CDestroyDecalsCommand( const CDestroyDecalsCommand &other ) : CDestroyDecalsCommand( other.m_Handle ) {}
	~CDestroyDecalsCommand() { ReleaseDecal( &m_Handle ); }
	void Replay( IMatRenderContext & ) const {} // Final release is the ordered operation, including on discard.
	CStudioDecalHandle &m_Handle;
};

// LockRenderData aligns each frame allocation. Align the spans inside it as well.
template<typename T> size_t Reserve( size_t &size, size_t count = 1 )
{
	size = ( size + alignof( T ) - 1 ) & ~( alignof( T ) - 1 );
	const size_t offset = size;
	size += count * sizeof( T );
	return offset;
}

class CFrameStorage
{
public:
	CFrameStorage( IMatRenderContext &ctx, size_t size ) : m_Context( ctx )
	{
		if ( size )
		{
			if ( size > INT_MAX )
				Error( "Studio draw packet exceeds the material render-data limit\n" );
			m_pStorage = static_cast<byte *>( ctx.LockRenderData( static_cast<int>( size ) ) );
			if ( !m_pStorage )
				Error( "Studio frame render-data pool exhausted\n" );
		}
	}
	~CFrameStorage()
	{
		if ( m_pStorage )
			m_Context.UnlockRenderData( m_pStorage );
	}
	template<typename T> T *At( size_t offset ) const { return reinterpret_cast<T *>( m_pStorage + offset ); }

private:
	IMatRenderContext &m_Context;
	byte *m_pStorage = nullptr;
};

template<typename T, typename U> void Enqueue( ICallQueue &queue, CStudioFunctor<T> *pStorage, const U &data )
{
	auto *pCommand = new ( pStorage ) CStudioFunctor<T>( data );
	queue.QueueFunctor( pCommand );
	pCommand->Release();
}

template<typename T> void SubmitCommand( const T &data )
{
	CMatRenderContextPtr ctx( &Materials() );
	if ( ICallQueue *pQueue = ctx->GetCallQueue() )
	{
		ctx->Flush( false );
		CFrameStorage storage( *ctx, sizeof( CStudioFunctor<T> ) );
		Enqueue( *pQueue, storage.At<CStudioFunctor<T>>( 0 ), data );
	}
	else
		data.Replay( *ctx );
}

// The SDK color cache protects the non-refcounted mesh through its ordered draw/unlock boundary.
// Only the per-group descriptors and lightmap references need to be retained here.
void CopyColors( const CPreparedList &list, CStudioColorMesh *pOut, const ColorMeshInfo_t *pSource )
{
	const auto &model = *list.m_pModel;
	V_memset( pOut, 0, sizeof( *pOut ) * model.m_ColorMeshCount );
	for ( int i = 0; i < model.m_BodyParts.Count(); ++i )
	{
		const auto range = list.Strips( i );
		int copied = -1;
		for ( int s = range.m_First; s < range.m_First + range.m_Count; ++s )
		{
			const int id = model.m_Strips[s].m_ColorMeshID;
			if ( id >= 0 && id != copied )
			{
				const ColorMeshInfo_t &color = pSource[id];
				pOut[id] = { color.m_pMesh, color.m_nVertOffsetInBytes, color.m_nNumVerts, color.m_pLightmap };
				copied = id;
			}
		}
	}
}
} // namespace

void AddModelRef( const CPreparedModel &model )
{
	++model.m_Refs;
}

void ReleaseModel( const CPreparedModel &model )
{
	if ( --model.m_Refs == 0 )
		delete &model;
}

void SubmitRegisterModelPropLods( const CPreparedModel &model )
{
	SubmitCommand( CRegisterModelPropLodsCommand( model ) );
}

void RetireModel( CPreparedModel &model )
{
	CMatRenderContextPtr ctx( &Materials() );
	if ( ICallQueue *pQueue = ctx->GetCallQueue() )
	{
		ctx->Flush( false );
		CFrameStorage storage( *ctx, sizeof( CStudioFunctor<CRetireModelCommand> ) );
		Enqueue( *pQueue, storage.At<CStudioFunctor<CRetireModelCommand>>( 0 ), model );
	}
	else
	{
		CRetireModelCommand retire( model );
		retire.Replay( *ctx );
	}
}

void SubmitDraw( const CStudioPacket &packet )
{
	CMatRenderContextPtr ctx( &Materials() );
	CStudioPacket draw = packet;
	SubmitDraw( *ctx, draw, nullptr, sizeof( matrix3x4_t ) * draw.m_BoneCount );
}

void SubmitDraw( IMatRenderContext &ctx, CStudioPacket &draw, const ColorMeshInfo_t *pColors, size_t stride )
{
	ICallQueue *pQueue = ctx.GetCallQueue();
	Assert( !pQueue || !draw.m_pImmediateProxyData );
	CMatRenderDataReference immediateReference;
	if ( !pQueue )
		immediateReference.Lock( &ctx );
	const size_t boneSize = sizeof( matrix3x4_t ) * draw.m_BoneCount;
	const size_t boneStride = draw.m_InstanceCount == 1 ? boneSize : stride;
	const bool copyBones = boneStride != boneSize || ( pQueue && !ctx.IsRenderData( draw.m_pBones ) );
	const bool copyFlex = pQueue && draw.m_pFlexWeights && !ctx.IsRenderData( draw.m_pFlexWeights );
	const bool aliasDelayed = !draw.m_pFlexDelayedWeights || draw.m_pFlexDelayedWeights == draw.m_pFlexWeights;
	const bool copyDelayed = pQueue && !aliasDelayed && !ctx.IsRenderData( draw.m_pFlexDelayedWeights );
	const int colorCount = pColors ? draw.m_List.m_pModel->m_ColorMeshCount : 0;

	size_t size = pQueue ? sizeof( CStudioFunctor<CDrawCommand> ) : 0;
	const size_t bones = copyBones ? Reserve<matrix3x4_t>( size, size_t( draw.m_BoneCount ) * draw.m_InstanceCount ) : 0;
	const size_t flex = copyFlex ? Reserve<float>( size, draw.m_FlexCount ) : 0;
	const size_t delayed = copyDelayed ? Reserve<float>( size, draw.m_FlexCount ) : 0;
	const size_t colors = colorCount ? Reserve<CStudioColorMesh>( size, colorCount ) : 0;
	const size_t projection = pQueue && draw.m_pProjection ? Reserve<CStudioDecalProjection>( size ) : 0;
	const size_t decalLights = pQueue && draw.m_pDecalLighting ? Reserve<CStudioDecalLighting>( size ) : 0;

	if ( pQueue )
		ctx.Flush( false );
	CFrameStorage storage( ctx, size );
	if ( copyBones )
	{
		byte *pDst = storage.At<byte>( bones );
		const byte *pSrc = reinterpret_cast<const byte *>( draw.m_pBones );
		if ( boneStride == boneSize )
			V_memcpy( pDst, pSrc, static_cast<int>( boneSize * draw.m_InstanceCount ) );
		else
		{
			for ( int i = 0; i < draw.m_InstanceCount; ++i )
				V_memcpy( pDst + boneSize * i, pSrc + boneStride * i, static_cast<int>( boneSize ) );
		}
		draw.m_pBones = storage.At<matrix3x4_t>( bones );
	}
	if ( copyFlex )
	{
		V_memcpy( storage.At<float>( flex ), draw.m_pFlexWeights, sizeof( float ) * draw.m_FlexCount );
		draw.m_pFlexWeights = storage.At<float>( flex );
	}
	else if ( !draw.m_pFlexWeights && draw.m_FlexCount )
		draw.m_pFlexWeights = kZeroFlexWeights;
	if ( copyDelayed )
	{
		V_memcpy( storage.At<float>( delayed ), draw.m_pFlexDelayedWeights, sizeof( float ) * draw.m_FlexCount );
		draw.m_pFlexDelayedWeights = storage.At<float>( delayed );
	}
	else if ( aliasDelayed )
		draw.m_pFlexDelayedWeights = draw.m_pFlexWeights;
	if ( colorCount )
	{
		auto *pDescriptors = storage.At<CStudioColorMesh>( colors );
		CopyColors( draw.m_List, pDescriptors, pColors );
		draw.m_pColors = pDescriptors;
	}
	if ( projection )
		draw.m_pProjection = new ( storage.At<CStudioDecalProjection>( projection ) )
			CStudioDecalProjection( *draw.m_pProjection );
	if ( decalLights )
		draw.m_pDecalLighting = new ( storage.At<CStudioDecalLighting>( decalLights ) )
			CStudioDecalLighting( *draw.m_pDecalLighting );
	if ( pQueue )
		Enqueue( *pQueue, storage.At<CStudioFunctor<CDrawCommand>>( 0 ), draw );
	else
		ReplayDraw( ctx, draw );
}

void SubmitStudioFrame( bool begin )
{
	SubmitCommand( CFrameCommand{ begin } );
}

void SubmitStudioShadow( CStudioShadow &shadow, void *pProxyData )
{
	CMatRenderContextPtr ctx( &Materials() );
	if ( ICallQueue *pQueue = ctx->GetCallQueue() )
	{
		if ( shadow.m_pMaterial && shadow.m_pMaterial->HasProxy() )
			shadow.m_pMaterial->CallBindProxy( pProxyData );
		ctx->Flush( false );
		CFrameStorage storage( *ctx, sizeof( CStudioFunctor<CShadowCommand> ) );
		Enqueue( *pQueue, storage.At<CStudioFunctor<CShadowCommand>>( 0 ), shadow );
	}
	else
	{
		shadow.m_pImmediateProxyData = pProxyData;
		ReplayStudioShadow( *ctx, shadow );
	}
}

void SubmitClearStudioShadows()
{
	SubmitCommand( CClearShadowsCommand{} );
}

void SubmitDestroyDecalList( CStudioDecalHandle &handle )
{
	SubmitCommand( CDestroyDecalsCommand( handle ) );
	ReleaseDecal( &handle );
}
} // namespace studio
