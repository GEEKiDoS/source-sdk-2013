// Record and replay the ordered material queue across the frame boundary.
#include "context_internal.h"
#include "frame_pool.h"
#include "scene_effects.h"
#include "materialsystem/shaderapidx12/queue_geometry_dx12.h"
#include "shaderapi/ishaderapidx12screenspace.h"
#include "materialsystem/deformations.h"
#include "materialsystem/imorph.h"
#include "mathlib/mathlib.h"
#include "tier0/threadtools.h"
#include "tier1/strtools.h"
#include <new>
#include <type_traits>
#include <windows.h>

namespace materialsystem_mod
{
namespace
{
using Tag = PacketTag;

struct alignas( ProjectedLightDX12 ) ProjectedLightsHeader
{
	uint32 count;
};

template <typename T>
const T &Read( const PacketHeader &header )
{
	return *reinterpret_cast<const T *>( &header + 1 );
}

template <typename T>
void Emit( CFrameSlot &slot, Tag tag, const T &value )
{
	static_assert( std::is_trivially_destructible_v<T> && alignof( T ) <= kPacketAlignment );
	new ( AppendPacket( slot, tag, sizeof( T ) ) ) T( value );
}

struct ClipPlane
{
	float plane[4];
};
struct TextureVector
{
	ITexture *texture;
	Vector value;
};
struct Scissor
{
	int left, top, right, bottom;
	bool enabled;
};
struct StencilRect
{
	int x0, y0, x1, y1, value;
};
struct Marker
{
	unsigned long color;
	const char *name;
};
struct Weights
{
	int first, count;
	FrameSpan values;
};
struct Tone
{
	float current;
	Vector scale;
};

// Neither the main producer nor opaque callbacks ever target the producer mirror on replay.
class CReplayScope
{
public:
	CReplayScope() : m_Context( static_cast<CMatRenderContext &>( *ImmediateContext() ) )
	{
		m_Context.AddRef();
		m_Previous = SetThreadContext( &m_Context );
		SetMaterialReplayActive( true );
	}

	~CReplayScope()
	{
		SetMaterialReplayActive( false );
		SetThreadContext( m_Previous )->Release();
	}

	CMatRenderContext &m_Context;

private:
	IMatRenderContext *m_Previous;
};

class CImmediateAccess
{
public:
	CImmediateAccess() { BeginMaterialTransaction(); }
	~CImmediateAccess() { EndMaterialTransaction(); }
	IMatRenderContext *operator->() const { return ImmediateContext(); }
};

void ReplaceMirrorTexture( ITexture *&target, ITexture *texture )
{
	if ( target != texture )
	{
		RetainTexture( texture );
		ReleaseTexture( target );
		target = texture;
	}
}

class CQueuedContext final : public CMatRenderContext
{
public:
	CQueuedContext() : CMatRenderContext( MATERIAL_QUEUED_CONTEXT ) {}

	int AddRef() override { return ++m_Refs; }
	int Release() override
	{
		const int refs = --m_Refs;
		if ( !refs )
			delete this;
		return refs;
	}

	ContextState &State() { return ContextAccess::Logical( *this ); }
	CFrameSlot &Frame() { return m_Frames[m_WriteSlot]; }
	CFrameSlot &NextFrame() { return m_Frames[m_WriteSlot ^ 1]; }
	void Advance() { m_WriteSlot ^= 1; }
	void Seed( CMatRenderContext &from, bool keepProxy );
	void BeginFrame( float frameTime );

	template <typename T>
	void Queue( Tag tag, const T &value )
	{
		Emit( Frame(), tag, value );
	}
	void Queue( Tag tag ) { AppendPacket( Frame(), tag, 0 ); }

#define Q_VALUE( tag, method, type, field ) \
	void method( type value ) override \
	{ \
		State().field = value; \
		Queue( Tag::tag, value ); \
	}
#define Q_ARG( tag, method, type ) \
	void method( type value ) override { Queue( Tag::tag, value ); }
#define Q_EMPTY( tag, method ) \
	void method() override { Queue( Tag::tag ); }
#include "queued_setters.inl"
#undef Q_EMPTY
#undef Q_ARG
#undef Q_VALUE

	void SetGeometryReplay( const GeometryReplayDX12 &replay ) override
	{
		if ( replay.material )
			RetainPacketMaterial( Frame(), replay.material );
		Queue( Tag::GeometryReplay, replay );
	}
	void SetGeometryReplayObject( uint32 object ) override { Queue( Tag::GeometryReplayObject, object ); }
	void PublishFrameMotion( const FrameMotionDX12 &motion ) override
	{
		RetainPacketTexture( Frame(), motion.vectors );
		Queue( Tag::FrameMotion, motion );
	}

	void Dispatch( IComputeShader *shader, const ComputeBindings &bindings, ConstantBytes constants,
		GroupCount groups ) override;
	void BeginSceneView() override
	{
		Frame().ReserveComputePackets();
		ContextAccess::PublishSceneView( *this, m_BackWidth, m_BackHeight );
		Queue( Tag::BeginSceneView );
	}
	void EndSceneView() override
	{
		CMatRenderContext::EndSceneView();
		Queue( Tag::EndSceneView );
	}
	void SetForwardInputs( const ForwardInputsDX12 &inputs ) override
	{
		RetainPacketTexture( Frame(), inputs.ambientOcclusion );
		Queue( Tag::ForwardInputs, inputs );
	}
	void SetPostSceneOutput( ITexture *texture ) override
	{
		RetainPacketTexture( Frame(), texture );
		Queue( Tag::PostSceneOutput, texture );
	}
	void DispatchSceneSSR() override { Queue( Tag::SceneSSR ); }
	void BeginSceneWaterSSR( ITexture *opaqueColor ) override
	{
		RetainPacketTexture( Frame(), opaqueColor );
		Queue( Tag::BeginSceneWaterSSR, opaqueColor );
	}
	void EndSceneWaterSSR() override { Queue( Tag::EndSceneWaterSSR ); }
	void BeginSceneVolumetrics( const DX12VolumetricSettings &settings ) override
	{
		Queue( Tag::BeginSceneVolumetrics, settings );
	}
	void DrawSceneVolumetrics() override { Queue( Tag::DrawSceneVolumetrics ); }
	void Dispatch( IMaterial *material, uint32 x, uint32 y, uint32 z ) override
	{
		material = BindMaterial( material, nullptr );
		RetainPacketMaterial( Frame(), material );
		Queue( Tag::DispatchMaterial, packet::DispatchMaterial{ material, { x, y, z } } );
	}
	void SetPassState( const RenderPassStateDX12 &state ) override
	{
		State().m_Pass = state;
		Queue( Tag::PassState, state );
	}
	void OverrideDepthFunc( bool enable, ShaderDepthFunc_t func ) override
	{
		Queue( Tag::DepthFuncOverride, packet::DepthFuncOverride{ enable, func } );
	}
	void SetDepthAttachment( ITexture *page, DepthAccessDX12 access ) override
	{
		RetainPacketTexture( Frame(), page );
		Queue( Tag::DepthAttachment, packet::DepthAttachment{ page, access } );
	}
	void ClearDepthRect( const Rect_t &rect, float depth ) override
	{
		Queue( Tag::ClearDepthRect, packet::ClearDepthRect{ rect, depth } );
	}
	void SetSceneTexture( CUtlStringToken name, ITexture *texture ) override
	{
		SetSceneTextureView( name, texture, {} );
	}
	void SetSceneTextureView( CUtlStringToken name, ITexture *texture, const TextureViewDX12 &view ) override
	{
		RetainPacketTexture( Frame(), texture );
		Queue( Tag::SceneTexture, packet::SceneTexture{ name, texture, view } );
	}
	void SetSceneBuffer( CUtlStringToken name, const ComputeBufferView &view ) override
	{
		if ( view.buffer )
		{
			view.buffer->AddRef();
			Frame().Retain( view.buffer, []( void *p ) { static_cast<IComputeBuffer *>( p )->Release(); } );
		}
		Queue( Tag::SceneBuffer, packet::SceneBuffer{ name, view } );
	}
	void SetSceneConstants( CUtlStringToken name, const void *data, uint32 size ) override
	{
		if ( size > ConstantBytes::kMaxBytes || ( size && !data ) )
		{
			Assert( false );
			return;
		}
		auto *entry = new ( AppendPacket( Frame(), Tag::SceneConstants, sizeof( packet::SceneConstants ) + size ) )
			packet::SceneConstants{ name, size };
		if ( size )
			memcpy( entry + 1, data, size );
	}
	void OverrideStencil( const StencilStateDX12 *state ) override
	{
		Queue( Tag::NativeStencilOverride, packet::NativeStencilOverride{ state != nullptr,
			state ? *state : StencilStateDX12{} } );
	}
	void ExternalCommand( ExternalCommandFnDX12 callback, const ExternalTextureDX12 *textures,
		uint32 count, const void *payload, uint32 size ) override;

	void SetProjectedLights( const ProjectedLightDX12 *lights, uint32 count ) override;

	void BeginSceneContacts( bool viewModel, bool reuseDepth ) override
	{
		Queue( Tag::BeginSceneContacts, packet::SceneContacts{ viewModel, reuseDepth } );
	}

	void EndSceneContacts() override { Queue( Tag::EndSceneContacts ); }

	void EndSceneViewModelContacts() override { Queue( Tag::EndSceneViewModelContacts ); }

	void DrawSceneBounce( bool viewModel ) override { Queue( Tag::DrawSceneBounce, viewModel ); }

	void BeginRender() override;
	void EndRender() override;
	void Flush( bool hardware ) override { Queue( Tag::Flush, hardware ); }
	void Bind( IMaterial *material, void *proxy ) override;
	void BindLocalCubemap( ITexture *texture ) override;
	void BindLightmapPage( int page ) override;
	void BindLightmapTexture( ITexture *texture ) override;
	void SetFrameBufferCopyTexture( ITexture *texture, int index ) override;
	void SetRenderTargetEx( int index, ITexture *texture ) override;
	void PushRenderTargetAndViewport() override;
	void PushRenderTargetAndViewport( ITexture *texture, ITexture *depth, int x, int y, int w, int h ) override;
	void PopRenderTargetAndViewport() override;
	void Viewport( int x, int y, int width, int height ) override;
	void DepthRange( float nearZ, float farZ ) override;
	void GetRenderTargetDimensions( int &width, int &height ) const override;
	void GetWindowSize( int &width, int &height ) const override;
	void CopyRenderTargetToTextureEx( ITexture *texture, int index, Rect_t *src, Rect_t *dst ) override;
	void CopyTextureToRenderTargetEx( int index, ITexture *texture, Rect_t *src, Rect_t *dst ) override;
	void ClearBuffers( bool color, bool depth, bool stencil ) override;
	void ClearColor4ub( unsigned char r, unsigned char g, unsigned char b, unsigned char a ) override;
	void ClearBuffersObeyStencilEx( bool color, bool alpha, bool depth ) override;
	void ClearStencilBufferRectangle( int x0, int y0, int x1, int y1, int value ) override;
	// The base screen helpers call these virtual setters and GetDynamicMesh on the producer.
	// Their geometry takes the same slot path as other draws, never a lazy immediate mesh on replay.

	void PushMatrix() override;
	void PopMatrix() override;
	void LoadMatrix( const VMatrix &matrix ) override;
	void MultMatrix( const VMatrix &matrix ) override;
	void MultMatrixLocal( const VMatrix &matrix ) override;
	void LoadIdentity() override;
	void LoadBoneMatrix( int bone, const matrix3x4_t &matrix ) override;
	void Rotate( float angle, float x, float y, float z ) override;
	void Translate( float x, float y, float z ) override;
	void UserClipTransform( const VMatrix &matrix ) override;
	void PushCustomClipPlane( const float *plane ) override;
	void PopCustomClipPlane() override;
	bool EnableClipping( bool enabled ) override;
	void FogColor3ub( unsigned char r, unsigned char g, unsigned char b ) override;
	void SetAmbientLight( float r, float g, float b ) override;
	void SetAmbientLightCube( Vector4D cube[6] ) override;
	void SetLight( int index, const LightDesc_t &light ) override;
	void DisableAllLocalLights() override;
	void SetLightingOrigin( Vector origin ) override;
	void SetFlashlightStateEx( const FlashlightState_t &state, const VMatrix &matrix, ITexture *depth ) override;
	void OverrideDepthEnable( bool enabled, bool value ) override;
	void OverrideAlphaWriteEnable( bool enabled, bool value ) override;
	void OverrideColorWriteEnable( bool enabled, bool value ) override;
	void SetScissorRect( int left, int top, int right, int bottom, bool enabled ) override;
	void SetShadowDepthBiasFactors( float slope, float constant ) override;
	void ResetToneMappingScale( float scale ) override;
	void TurnOnToneMapping() override;
	void SetToneMappingScaleLinear( const Vector &scale ) override;
	void SetFloatRenderingParameter( int index, float value ) override;
	void SetIntRenderingParameter( int index, int value ) override;
	void SetVectorRenderingParameter( int index, const Vector &value ) override;
	void SetNonInteractivePacifierTexture( ITexture *texture, float x, float y, float size ) override;
	void SetNonInteractiveTempFullscreenBuffer( ITexture *texture, MaterialNonInteractiveMode_t mode ) override;
	void SetFlexWeights( int first, int count, const MorphWeight_t *weights ) override;
	void PushDeformation( const DeformationBase_t *deformation ) override;
	void PopDeformation() override;
	int GetNumActiveDeformations() const override { return m_Deformations; }
	void SyncToken( const char *name ) override;
	void BeginPIXEvent( unsigned long color, const char *name ) override;
	void SetPIXMarker( unsigned long color, const char *name ) override;
	void PrintfVA( char *format, va_list args ) override;
	float Knob( char *name, float *value ) override;

	void DestroyStaticMesh( IMesh *mesh ) override;
	IVertexBuffer *CreateStaticVertexBuffer( VertexFormat_t format, int count, const char *group ) override;
	IIndexBuffer *CreateStaticIndexBuffer( MaterialIndexFormat_t format, int count, const char *group ) override;
	void DestroyVertexBuffer( IVertexBuffer *buffer ) override;
	void DestroyIndexBuffer( IIndexBuffer *buffer ) override;
	IMesh *GetDynamicMesh( bool buffered, IMesh *vertices, IMesh *indices, IMaterial *autoBind ) override;
	IMesh *GetDynamicMeshEx( VertexFormat_t format, bool buffered, IMesh *vertices, IMesh *indices,
	                         IMaterial *autoBind ) override;
	IMesh *GetFlexMesh() override;
	IVertexBuffer *GetDynamicVertexBuffer( int stream, VertexFormat_t format, bool buffered ) override;
	IIndexBuffer *GetDynamicIndexBuffer( MaterialIndexFormat_t format, bool buffered ) override;
	void BindVertexBuffer( int stream, IVertexBuffer *buffer, int offset, int first, int count, VertexFormat_t format,
	                       int repetitions ) override;
	void BindIndexBuffer( IIndexBuffer *buffer, int offset ) override;
	void Draw( MaterialPrimitiveType_t primitive, int first, int count ) override;
	void BeginBatch( IMesh *indices ) override;
	void BindBatch( IMesh *vertices, IMaterial *material ) override;
	void DrawBatch( int first, int count ) override;
	void EndBatch() override;

	void ReadPixels( int x, int y, int w, int h, unsigned char *data, ImageFormat format ) override;
	void ReadPixelsAndStretch( Rect_t *src, Rect_t *dst, unsigned char *data, ImageFormat format, int stride ) override;
	OcclusionQueryObjectHandle_t CreateOcclusionQueryObject() override;
	void DestroyOcclusionQueryObject( OcclusionQueryObjectHandle_t query ) override;
	int OcclusionQuery_GetNumPixelsRendered( OcclusionQueryObjectHandle_t query ) override;
	int SelectionMode( bool enabled ) override;
	void SelectionBuffer( unsigned int *buffer, int size ) override;
	void AsyncCreateTextureFromRenderTarget( ITexture *source, const char *name, ImageFormat format, bool genMips,
	                                         int flags, IAsyncTextureOperationReceiver *receiver, void *args ) override;
	void *LockRenderData( int bytes ) override;
	void UnlockRenderData( void *data ) override;
	void AddRefRenderData() override { m_RenderData.AddRef(); }
	void ReleaseRenderData() override { m_RenderData.Release(); }
	bool IsRenderData( const void *data ) const override { return !data || m_RenderData.Find( data ); }
	ICallQueue *GetCallQueue() override { return &m_CallQueue; }

private:
	class CCallQueueAdapter final : public ICallQueue
	{
	public:
		explicit CCallQueueAdapter( CQueuedContext &context ) : m_Context( context ) {}

	private:
		void QueueFunctorInternal( CFunctor *functor ) override
		{
			m_Context.Queue( Tag::Invoke, packet::Invoke{ functor } );
		}
		CQueuedContext &m_Context;
	};

	void SetResolvedMaterial( IMaterial *material, void *proxy );
	void SetCopy( Tag tag, ITexture *texture, int index, Rect_t *src, Rect_t *dst );
	void QueueMarker( Tag tag, unsigned long color, const char *name );

	CFrameRenderData m_RenderData;
	CFrameSlot m_Frames[2]{ CFrameSlot( m_RenderData ), CFrameSlot( m_RenderData ) };
	CCallQueueAdapter m_CallQueue{ *this };
	CInterlockedInt m_Refs{ 1 };
	int m_WriteSlot = 0;
	int m_BackWidth = 0, m_BackHeight = 0, m_WindowWidth = 0, m_WindowHeight = 0;
	int m_Deformations = 0;
	bool m_ComputingTone = false;
};

void CQueuedContext::SetProjectedLights( const ProjectedLightDX12 *lights, uint32 count )
{
	Assert( count <= DX12_PBR_MAX_PROJECTED_LIGHTS );
	auto &slot = Frame();
	for ( uint32 i = 0; i < count; ++i )
	{
		RetainPacketTexture( slot, lights[i].cookie );
		RetainPacketTexture( slot, lights[i].depth );
	}
	const size_t bytes = count * sizeof( *lights );
	auto *packet = new ( AppendPacket( slot, Tag::ProjectedLights, sizeof( ProjectedLightsHeader ) + bytes ) )
	    ProjectedLightsHeader{ count };
	if ( count )
		memcpy( packet + 1, lights, bytes );
}

void CQueuedContext::Dispatch( IComputeShader *shader, const ComputeBindings &bindings, ConstantBytes constants,
	GroupCount groups )
{
	if ( !ContextAccess::ValidDispatch( shader, bindings, constants ) )
		return;
	CFrameSlot &slot = Frame();
	using Packet = packet::DispatchCompute;
	const size_t bytes = sizeof( Packet ) + ( bindings.srvCount + bindings.uavCount ) * sizeof( ComputeView ) +
		constants.size;
	auto *packet = new ( AppendPacket( slot, Tag::DispatchCompute, bytes ) )
		Packet{ shader, groups, bindings.srvCount, bindings.uavCount, constants.size };
	const auto retain = [&slot]( IRefCounted *object )
	{
		object->AddRef();
		slot.Retain( object, []( void *p ) { static_cast<IRefCounted *>( p )->Release(); } );
	};
	retain( shader );
	auto *entry = reinterpret_cast<ComputeView *>( packet + 1 );
	const auto copy = [&]( const ComputeView *views, uint32 count )
	{
		for ( uint32 i = 0; i < count; ++i )
		{
			const ComputeView &view = views[i];
			new ( entry++ ) ComputeView( view );
			// Replacing a texture's storage requires an exclusive transaction that drains this prefix.
			if ( view.kind == ComputeView::Kind::Texture )
				RetainPacketTexture( slot, view.texture.texture );
			else if ( view.kind == ComputeView::Kind::Buffer )
				retain( view.buffer.buffer );
		}
	};
	copy( bindings.srvs, bindings.srvCount );
	copy( bindings.uavs, bindings.uavCount );
	if ( constants.size )
		memcpy( entry, constants.data, constants.size );
}

void CQueuedContext::ExternalCommand( ExternalCommandFnDX12 callback, const ExternalTextureDX12 *textures,
	uint32 count, const void *payload, uint32 size )
{
	if ( !callback || count > kMaxExternalTexturesDX12 || size > kMaxExternalPayloadDX12 ||
		( count && !textures ) || ( size && !payload ) )
	{
		Assert( false );
		return;
	}
	auto &frame = Frame();
	for ( uint32 i = 0; i < count; ++i )
		RetainPacketTexture( frame, textures[i].texture );
	const size_t textureBytes = count * sizeof( *textures );
	auto *entry = new ( AppendPacket( frame, Tag::ExternalCommand,
		sizeof( packet::ExternalCommand ) + textureBytes + size ) ) packet::ExternalCommand{ callback, count, size };
	auto *data = reinterpret_cast<unsigned char *>( entry + 1 );
	if ( count )
		memcpy( data, textures, textureBytes );
	if ( size )
		memcpy( data + textureBytes, payload, size );
}

void CQueuedContext::Seed( CMatRenderContext &from, bool keepProxy )
{
	ContextState &state = State();
	const ContextState &source = ContextAccess::Logical( from );
	void *proxy = keepProxy && state.m_Material == source.m_Material ? state.m_Proxy : nullptr;
	RetainMaterial( source.m_Material );
	ReleaseMaterial( state.m_Material );
	ReplaceMirrorTexture( state.m_UserLightmap, source.m_UserLightmap );
	ReplaceMirrorTexture( state.m_Pacifier, source.m_Pacifier );
	for ( int i = 0; i < MATERIAL_NON_INTERACTIVE_MODE_COUNT; ++i )
		ReplaceMirrorTexture( state.m_NonInteractiveTargets[i], source.m_NonInteractiveTargets[i] );
	state = source;
	state.m_Proxy = proxy;
	from.GetWindowSize( m_WindowWidth, m_WindowHeight );
	if ( from.GetContextType() == MATERIAL_HARDWARE_CONTEXT )
	{
		g_pShaderAPI->GetBackBufferDimensions( m_BackWidth, m_BackHeight );
		m_Deformations = from.GetNumActiveDeformations();
	}
	else
	{
		const auto &queued = static_cast<const CQueuedContext &>( from );
		m_BackWidth = queued.m_BackWidth;
		m_BackHeight = queued.m_BackHeight;
		m_Deformations = queued.m_Deformations;
	}
}

void CQueuedContext::BeginFrame( float frameTime )
{
	State().m_FrameTime = frameTime;
	State().m_ToneScale.Init( 1, 1, 1 );
}

void CQueuedContext::BeginRender()
{
	CMatRenderContext::BeginRender();
	Queue( Tag::BeginRender );
}

void CQueuedContext::EndRender()
{
	CMatRenderContext::EndRender();
	Queue( Tag::EndRender );
}

void CQueuedContext::SetResolvedMaterial( IMaterial *material, void *proxy )
{
	ContextState &state = State();
	if ( material != state.m_Material )
	{
		RetainMaterial( material );
		ReleaseMaterial( state.m_Material );
		state.m_Material = material;
	}
	state.m_Proxy = proxy;
	RetainPacketMaterial( Frame(), material );
}

void CQueuedContext::Bind( IMaterial *material, void *proxy )
{
	material = BindMaterial( material, proxy );
	SetResolvedMaterial( material, proxy );
	Queue( Tag::BindMaterial, packet::Bind{ material } );
}

void CQueuedContext::BindLocalCubemap( ITexture *texture )
{
	State().m_Cubemap = texture ? texture : &ErrorTexture();
	RetainPacketTexture( Frame(), texture );
	Queue( Tag::BindTexture, packet::Texture{ texture, 0 } );
}

void CQueuedContext::BindLightmapPage( int page )
{
	State().m_LightmapPage = page;
	Queue( Tag::BindLightmapPage, page );
}

void CQueuedContext::BindLightmapTexture( ITexture *texture )
{
	State().m_LightmapPage = MATERIAL_SYSTEM_LIGHTMAP_PAGE_USER_DEFINED;
	ReplaceMirrorTexture( State().m_UserLightmap, texture );
	RetainPacketTexture( Frame(), texture );
	Queue( Tag::BindTexture, packet::Texture{ texture, 1 } );
}

void CQueuedContext::SetFrameBufferCopyTexture( ITexture *texture, int index )
{
	Assert( index >= 0 && index < kContextFrameCopies );
	State().m_FrameCopies[index] = texture;
	RetainPacketTexture( Frame(), texture );
	Queue( Tag::FrameBufferCopy, packet::Texture{ texture, index } );
}

void CQueuedContext::SetRenderTargetEx( int index, ITexture *texture )
{
	Assert( index >= 0 && index < kContextTargets );
	State().m_Targets.m_Color[index] = texture;
	RetainPacketTexture( Frame(), texture );
	Queue( Tag::SetTarget, packet::Texture{ texture, index } );
}

void CQueuedContext::PushRenderTargetAndViewport()
{
	State().m_TargetStack.AddToTail( State().m_Targets );
	Queue( Tag::PushTargets, packet::Targets{} );
}

void CQueuedContext::PushRenderTargetAndViewport( ITexture *texture, ITexture *depth, int x, int y, int w, int h )
{
	auto &state = State();
	state.m_TargetStack.AddToTail( state.m_Targets );
	state.m_Targets = { { texture }, depth, { x, y, w, h } };
	RetainPacketTexture( Frame(), texture );
	RetainPacketTexture( Frame(), depth );
	Queue( Tag::PushTargets, packet::Targets{ texture, depth, { x, y, w, h }, true } );
}

void CQueuedContext::PopRenderTargetAndViewport()
{
	auto &state = State();
	Assert( state.m_TargetStack.Count() );
	state.m_Targets = state.m_TargetStack.Tail();
	state.m_TargetStack.RemoveMultipleFromTail( 1 );
	Queue( Tag::PopTargets );
}

void CQueuedContext::Viewport( int x, int y, int w, int h )
{
	State().m_Targets.m_Viewport = { x, y, w, h };
	Queue( Tag::Viewport, packet::Rect{ x, y, w, h } );
}

void CQueuedContext::DepthRange( float nearZ, float farZ )
{
	State().m_MinDepth = nearZ;
	State().m_MaxDepth = farZ;
	Queue( Tag::DepthRange, packet::Range{ nearZ, farZ } );
}

void CQueuedContext::GetRenderTargetDimensions( int &width, int &height ) const
{
	if ( ITexture *target = const_cast<CQueuedContext *>( this )->GetRenderTarget() )
	{
		width = target->GetActualWidth();
		height = target->GetActualHeight();
	}
	else
	{
		width = m_BackWidth;
		height = m_BackHeight;
	}
}

void CQueuedContext::GetWindowSize( int &width, int &height ) const
{
	width = m_WindowWidth;
	height = m_WindowHeight;
}

void CQueuedContext::SetCopy( Tag tag, ITexture *texture, int index, Rect_t *src, Rect_t *dst )
{
	const auto rect = []( const Rect_t *r ) { return r ? packet::Rect{ r->x, r->y, r->width, r->height }
	                                                   : packet::Rect{}; };
	RetainPacketTexture( Frame(), texture );
	Queue( tag, packet::CopyTarget{ texture, index, rect( src ), rect( dst ), src != nullptr, dst != nullptr } );
}

void CQueuedContext::CopyRenderTargetToTextureEx( ITexture *texture, int index, Rect_t *src, Rect_t *dst )
{
	SetCopy( Tag::CopyTargetToTexture, texture, index, src, dst );
}

void CQueuedContext::CopyTextureToRenderTargetEx( int index, ITexture *texture, Rect_t *src, Rect_t *dst )
{
	SetCopy( Tag::CopyTextureToTarget, texture, index, src, dst );
}

void CQueuedContext::ClearBuffers( bool color, bool depth, bool stencil )
{
	Queue( Tag::Clear, packet::Clear{ color, false, depth, stencil, false } );
}

void CQueuedContext::ClearColor4ub( unsigned char r, unsigned char g, unsigned char b, unsigned char a )
{
	const packet::Color color{ { r, g, b, a } };
	memcpy( State().m_ClearColor, color.rgba, sizeof( color.rgba ) );
	Queue( Tag::ClearColor, color );
}

void CQueuedContext::ClearBuffersObeyStencilEx( bool color, bool alpha, bool depth )
{
	Queue( Tag::Clear, packet::Clear{ color, alpha, depth, false, true } );
}

void CQueuedContext::ClearStencilBufferRectangle( int x0, int y0, int x1, int y1, int value )
{
	Queue( Tag::ClearStencilRect, StencilRect{ x0, y0, x1, y1, value } );
}

struct BoneMatrix
{
	int bone;
	matrix3x4_t value;
};

void CQueuedContext::PushMatrix()
{
	CMatRenderContext::PushMatrix();
	Queue( Tag::PushMatrix );
}

void CQueuedContext::PopMatrix()
{
	auto &state = State();
	auto &stack = state.m_MatrixStacks[state.m_MatrixMode];
	Assert( stack.Count() );
	CMatRenderContext::LoadMatrix( stack.Tail() );
	stack.RemoveMultipleFromTail( 1 );
	Queue( Tag::PopMatrix );
}

void CQueuedContext::LoadMatrix( const VMatrix &matrix )
{
	CMatRenderContext::LoadMatrix( matrix );
	Queue( Tag::LoadMatrix, matrix );
}

void CQueuedContext::MultMatrix( const VMatrix &matrix )
{
	auto &state = State();
	CMatRenderContext::LoadMatrix( matrix * state.m_Matrices[state.m_MatrixMode] );
	Queue( Tag::MultMatrix, matrix );
}

void CQueuedContext::MultMatrixLocal( const VMatrix &matrix )
{
	auto &state = State();
	CMatRenderContext::LoadMatrix( state.m_Matrices[state.m_MatrixMode] * matrix );
	Queue( Tag::MultMatrixLocal, matrix );
}

void CQueuedContext::LoadIdentity()
{
	CMatRenderContext::LoadIdentity();
	Queue( Tag::LoadIdentity );
}

void CQueuedContext::LoadBoneMatrix( int bone, const matrix3x4_t &matrix )
{
	CMatRenderContext::LoadBoneMatrix( bone, matrix );
	Queue( Tag::LoadBoneMatrix, BoneMatrix{ bone, matrix } );
}

void CQueuedContext::Rotate( float angle, float x, float y, float z )
{
	CMatRenderContext::Rotate( angle, x, y, z );
	Queue( Tag::LoadMatrix, State().m_Matrices[State().m_MatrixMode] );
}

void CQueuedContext::Translate( float x, float y, float z )
{
	CMatRenderContext::Translate( x, y, z );
	Queue( Tag::LoadMatrix, State().m_Matrices[State().m_MatrixMode] );
}

void CQueuedContext::UserClipTransform( const VMatrix &matrix )
{
	State().m_ClipTransform = matrix;
	Queue( Tag::ClipTransform, matrix );
}

void CQueuedContext::PushCustomClipPlane( const float *plane )
{
	State().m_ClipPlanes.AddToTail( Vector4D( plane[0], plane[1], plane[2], plane[3] ) );
	Queue( Tag::PushClipPlane, ClipPlane{ { plane[0], plane[1], plane[2], plane[3] } } );
}

void CQueuedContext::PopCustomClipPlane()
{
	State().m_ClipPlanes.RemoveMultipleFromTail( 1 );
	Queue( Tag::PopClipPlane );
}

bool CQueuedContext::EnableClipping( bool enabled )
{
	const bool previous = State().m_Clipping;
	State().m_Clipping = enabled;
	Queue( Tag::EnableClipping, enabled );
	return previous;
}

void CQueuedContext::FogColor3ub( unsigned char r, unsigned char g, unsigned char b )
{
	const packet::Color color{ { r, g, b, 0 } };
	memcpy( State().m_FogColor, color.rgba, sizeof( State().m_FogColor ) );
	Queue( Tag::FogColor, color );
}

void CQueuedContext::SetAmbientLight( float r, float g, float b )
{
	State().m_Ambient.Init( r, g, b );
	Queue( Tag::AmbientLight, State().m_Ambient );
}

void CQueuedContext::SetAmbientLightCube( Vector4D cube[6] )
{
	const size_t bytes = sizeof( State().m_AmbientCube );
	memcpy( State().m_AmbientCube, cube, bytes );
	Queue( Tag::AmbientCube, PinOrCopyFrameBytes( Frame(), cube, bytes, alignof( Vector4D ) ) );
}

void CQueuedContext::SetLight( int index, const LightDesc_t &light )
{
	Assert( index >= 0 && index < kContextLocalLights );
	LightDesc_t &stored = State().m_Lights[index];
	if ( light.m_Type == MATERIAL_LIGHT_DISABLE )
		stored.m_Type = MATERIAL_LIGHT_DISABLE;
	else
		stored = light;
	Queue( Tag::LocalLight, packet::Light{ index,
	    CopyFrameBytes( Frame(), &stored, sizeof( stored ), alignof( LightDesc_t ) ) } );
}

void CQueuedContext::DisableAllLocalLights()
{
	for ( auto &light : State().m_Lights )
		light.m_Type = MATERIAL_LIGHT_DISABLE;
	Queue( Tag::DisableLocalLights );
}

void CQueuedContext::SetLightingOrigin( Vector origin )
{
	State().m_LightingOrigin = origin;
	Queue( Tag::LightingOrigin, origin );
}

void CQueuedContext::SetFlashlightStateEx( const FlashlightState_t &state, const VMatrix &matrix, ITexture *depth )
{
	auto &mirror = State();
	mirror.m_Flashlight = state;
	mirror.m_WorldToFlashlight = matrix;
	mirror.m_FlashlightDepth = depth;
	RetainPacketTexture( Frame(), state.m_pSpotlightTexture );
	RetainPacketTexture( Frame(), depth );
	packet::Flashlight payload{ CopyFrameBytes( Frame(), &state, sizeof( state ), alignof( FlashlightState_t ) ),
	                            {}, depth };
	memcpy( payload.worldToTexture.value, matrix.Base(), sizeof( payload.worldToTexture ) );
	Queue( Tag::FlashlightState, payload );
}

void CQueuedContext::OverrideDepthEnable( bool enabled, bool value )
{
	State().m_OverrideDepth = { enabled, value };
	Queue( Tag::DepthOverride, packet::Override{ enabled, value } );
}

void CQueuedContext::OverrideAlphaWriteEnable( bool enabled, bool value )
{
	State().m_OverrideAlpha = { enabled, value };
	Queue( Tag::AlphaOverride, packet::Override{ enabled, value } );
}

void CQueuedContext::OverrideColorWriteEnable( bool enabled, bool value )
{
	State().m_OverrideColor = { enabled, value };
	Queue( Tag::ColorOverride, packet::Override{ enabled, value } );
}

void CQueuedContext::SetScissorRect( int left, int top, int right, int bottom, bool enabled )
{
	State().m_Scissor = { left, top, right - left, bottom - top };
	State().m_ScissorEnabled = enabled;
	Queue( Tag::Scissor, Scissor{ left, top, right, bottom, enabled } );
}

void CQueuedContext::SetShadowDepthBiasFactors( float slope, float constant )
{
	State().m_SlopeDepthBias = slope;
	State().m_DepthBias = constant;
	Queue( Tag::DepthBias, packet::Range{ slope, constant } );
}

void CQueuedContext::ResetToneMappingScale( float scale )
{
	State().m_ToneCurrent = scale;
	State().m_ToneGoal = 1.0f;
	State().m_ToneScale.Init( scale, scale, scale );
	Queue( Tag::ResetToneMapping, scale );
}

void CQueuedContext::TurnOnToneMapping()
{
	m_ComputingTone = true;
	CMatRenderContext::TurnOnToneMapping();
	m_ComputingTone = false;
}

void CQueuedContext::SetToneMappingScaleLinear( const Vector &scale )
{
	State().m_ToneScale = scale;
	if ( m_ComputingTone )
		Queue( Tag::ToneMappingEnable, Tone{ State().m_ToneCurrent, scale } );
	else
		Queue( Tag::ToneMappingScale, scale );
}

void CQueuedContext::SetFloatRenderingParameter( int index, float value )
{
	if ( index >= 0 && index < kContextRenderParams )
		State().m_FloatParams[index] = value;
	Queue( Tag::FloatParam, packet::IndexedFloat{ index, value } );
}

void CQueuedContext::SetIntRenderingParameter( int index, int value )
{
	if ( index >= 0 && index < kContextRenderParams )
		State().m_IntParams[index] = value;
	Queue( Tag::IntParam, packet::IndexedInt{ index, value } );
}

void CQueuedContext::SetVectorRenderingParameter( int index, const Vector &value )
{
	if ( index >= 0 && index < kContextRenderParams )
		State().m_VectorParams[index] = value;
	Queue( Tag::VectorParam, packet::IndexedVector{ index, { value.x, value.y, value.z } } );
}

void CQueuedContext::SetNonInteractivePacifierTexture( ITexture *texture, float x, float y, float size )
{
	ReplaceMirrorTexture( State().m_Pacifier, texture );
	State().m_PacifierRect.Init( x, y, size );
	RetainPacketTexture( Frame(), texture );
	Queue( Tag::PacifierTexture, TextureVector{ texture, State().m_PacifierRect } );
}

void CQueuedContext::SetNonInteractiveTempFullscreenBuffer( ITexture *texture, MaterialNonInteractiveMode_t mode )
{
	if ( mode != MATERIAL_NON_INTERACTIVE_MODE_NONE )
		ReplaceMirrorTexture( State().m_NonInteractiveTargets[mode], texture );
	RetainPacketTexture( Frame(), texture );
	Queue( Tag::TempFullscreenBuffer, packet::Texture{ texture, mode } );
}

void CQueuedContext::SetFlexWeights( int first, int count, const MorphWeight_t *weights )
{
	Queue( Tag::FlexWeights, Weights{ first, count, PinOrCopyFrameBytes( Frame(), weights,
	    count * sizeof( MorphWeight_t ), alignof( MorphWeight_t ) ) } );
}

void CQueuedContext::PushDeformation( const DeformationBase_t *deformation )
{
	Assert( deformation->m_eType == DEFORMATION_CLAMP_TO_BOX_IN_WORLDSPACE );
	++m_Deformations;
	Queue( Tag::PushDeformation,
	       CopyFrameBytes( Frame(), deformation, sizeof( BoxDeformation_t ), alignof( BoxDeformation_t ) ) );
}

void CQueuedContext::PopDeformation()
{
	--m_Deformations;
	Queue( Tag::PopDeformation );
}

void CQueuedContext::QueueMarker( Tag tag, unsigned long color, const char *name )
{
	const auto bytes = name ? CopyFrameBytes( Frame(), name, strlen( name ) + 1, 1 ) : FrameSpan{};
	Queue( tag, Marker{ color, static_cast<const char *>( bytes.data ) } );
}

void CQueuedContext::SyncToken( const char *name ) { QueueMarker( Tag::SyncToken, 0, name ); }
void CQueuedContext::BeginPIXEvent( unsigned long color, const char *name )
{
	QueueMarker( Tag::BeginMarker, color, name );
}
void CQueuedContext::SetPIXMarker( unsigned long color, const char *name )
{
	QueueMarker( Tag::SetMarker, color, name );
}

void CQueuedContext::PrintfVA( char *format, va_list args )
{
	const int length = _vscprintf( format, args );
	if ( length >= 0 )
	{
		const size_t bytes = static_cast<size_t>( length ) + 1;
		char *text = static_cast<char *>( AllocateGeometry( Frame(), bytes, 1 ) );
		vsnprintf( text, bytes, format, args );
		Queue( Tag::Print, static_cast<const char *>( text ) );
	}
}

float CQueuedContext::Knob( char *name, float *value ) { return CImmediateAccess()->Knob( name, value ); }

void CQueuedContext::ReadPixels( int x, int y, int w, int h, unsigned char *data, ImageFormat format )
{
	CImmediateAccess()->ReadPixels( x, y, w, h, data, format );
}

void CQueuedContext::ReadPixelsAndStretch( Rect_t *src, Rect_t *dst, unsigned char *data, ImageFormat format,
                                            int stride )
{
	CImmediateAccess()->ReadPixelsAndStretch( src, dst, data, format, stride );
}

OcclusionQueryObjectHandle_t CQueuedContext::CreateOcclusionQueryObject()
{
	return CImmediateAccess()->CreateOcclusionQueryObject();
}

void CQueuedContext::DestroyOcclusionQueryObject( OcclusionQueryObjectHandle_t query )
{
	CImmediateAccess()->DestroyOcclusionQueryObject( query );
}

int CQueuedContext::OcclusionQuery_GetNumPixelsRendered( OcclusionQueryObjectHandle_t query )
{
	// The SDK getter observes the last published count; only the ordered poll needs the recording owner.
	if ( query )
		Queue( Tag::PollQuery, query );
	return ContextAccess::CachedOcclusionQueryResult( query );
}

int CQueuedContext::SelectionMode( bool enabled ) { return CImmediateAccess()->SelectionMode( enabled ); }
void CQueuedContext::SelectionBuffer( unsigned int *buffer, int size )
{
	CImmediateAccess()->SelectionBuffer( buffer, size );
}

void CQueuedContext::AsyncCreateTextureFromRenderTarget( ITexture *source, const char *name, ImageFormat format,
                                                         bool genMips, int flags,
                                                         IAsyncTextureOperationReceiver *receiver, void *args )
{
	CImmediateAccess()->AsyncCreateTextureFromRenderTarget( source, name, format, genMips, flags, receiver, args );
}

void *CQueuedContext::LockRenderData( int bytes )
{
	Assert( bytes >= 0 );
	auto &slot = Frame();
	return m_RenderData.Lock( slot.m_DataGeneration, static_cast<size_t>( bytes ) );
}

void CQueuedContext::UnlockRenderData( void *data )
{
	auto *generation = m_RenderData.Find( data );
	Assert( generation );
	CFrameRenderData::Unpin( *generation );
}

#include "queued_mesh.inl"
#include "queued_replay.inl"

thread_local bool s_WorkerThread = false;

// One outstanding sealed slot. The worker keeps device ownership between ordinary submissions;
// only the main thread can request a join, ownership transfer, or shutdown.
class CRenderWorker
{
public:
	void SetServiceThread( int serviceThread ) { m_NextServiceThread = serviceThread; }

	void Wait()
	{
		if ( m_Busy )
		{
			m_Done.Wait();
			m_Busy = false;
		}
	}

	void Submit( CFrameSlot &slot )
	{
		Assert( !m_Busy );
		if ( !m_Thread )
		{
			m_Thread = CreateSimpleThread( Run, this );
			if ( !m_Thread )
				Error( "MaterialSystem: could not start the render worker\n" );
		}
		if ( !m_WorkerOwnsDevice )
		{
			g_pShaderAPI->ReleaseThreadOwnership();
			m_WorkerOwnsDevice = true;
		}
		m_Slot = &slot;
		m_ServiceThread = m_NextServiceThread;
		Dispatch( Work::Replay );
	}

	void HandToProducer()
	{
		Wait();
		if ( m_WorkerOwnsDevice )
		{
			Dispatch( Work::Release );
			Wait();
			g_pShaderAPI->AcquireThreadOwnership();
			m_WorkerOwnsDevice = false;
		}
	}

	~CRenderWorker()
	{
		if ( m_Thread )
		{
			Assert( !m_WorkerOwnsDevice && !m_Busy );
			Dispatch( Work::Stop );
			ThreadJoin( m_Thread );
			ReleaseThreadHandle( m_Thread );
		}
	}

private:
	enum class Work { Replay, Release, Stop };

	void Dispatch( Work work )
	{
		m_Work = work;
		m_Busy = true;
		m_Wakeup.Set();
	}

	static uintp Run( void *data )
	{
		auto &worker = *static_cast<CRenderWorker *>( data );
		ThreadSetDebugName( "MatQueue" );
		s_WorkerThread = true;
		bool ownsDevice = false;
		int serviceThread = -1;
		for ( ;; )
		{
			worker.m_Wakeup.Wait();
			switch ( worker.m_Work )
			{
			case Work::Replay:
				if ( serviceThread != worker.m_ServiceThread )
				{
					serviceThread = worker.m_ServiceThread;
					const DWORD processor = serviceThread < 0 ? MAXIMUM_PROCESSORS : static_cast<DWORD>( serviceThread );
					SetThreadIdealProcessor( GetCurrentThread(), processor );
				}
				if ( !ownsDevice )
				{
					g_pShaderAPI->AcquireThreadOwnership();
					ownsDevice = true;
				}
				Replay( *worker.m_Slot );
				break;
			case Work::Release:
				g_pShaderAPI->ReleaseThreadOwnership();
				ownsDevice = false;
				break;
			case Work::Stop:
				return 0;
			}
			worker.m_Done.Set();
		}
	}

	CThreadEvent m_Wakeup, m_Done;
	ThreadHandle_t m_Thread = nullptr;
	CFrameSlot *m_Slot = nullptr; // Written before wakeup, read until completion is signaled.
	Work m_Work = Work::Stop;
	int m_NextServiceThread = -1, m_ServiceThread = -1;
	bool m_Busy = false, m_WorkerOwnsDevice = false;
};

// Main thread holds both references. The worker receives only its sealed slot.
CRenderWorker *s_Worker = nullptr;
CQueuedContext *s_Default = nullptr, *s_Producer = nullptr;

CQueuedContext *SelectedQueue()
{
	auto *context = static_cast<CMatRenderContext *>( ThreadContext() );
	return context && context->GetContextType() == MATERIAL_QUEUED_CONTEXT
	    ? static_cast<CQueuedContext *>( context ) : nullptr;
}

void SelectProducer( CQueuedContext &context )
{
	if ( s_Producer == &context )
		return;
	if ( s_Producer )
	{
		DrainQueuedPrefix();
		s_Producer->Release();
	}
	s_Producer = &context;
	s_Producer->AddRef();
}

CQueuedContext &Producer()
{
	Assert( ThreadInMainThread() );
	if ( auto *selected = SelectedQueue() )
		SelectProducer( *selected );
	Assert( s_Producer );
	return *s_Producer;
}
} // namespace

CFrameSlot &ProducerFrame() { return Producer().Frame(); }
CFrameRenderData &ProducerRenderData() { return ProducerFrame().m_RenderData; }

bool IsRenderOwner()
{
	return s_WorkerThread || ( ThreadInMainThread() && !SelectedQueue() );
}

IMatRenderContext *CreateQueuedContext()
{
	auto *context = new CQueuedContext;
	CMatRenderContext *source = SelectedQueue();
	if ( !source )
		source = static_cast<CMatRenderContext *>( ImmediateContext() );
	context->Seed( *source, false );
	return context;
}

void BeginQueuedFrame( MaterialThreadMode_t mode, int serviceThread, float frameTime )
{
	Assert( mode == MATERIAL_QUEUED_THREADED );
	(void)mode;
	auto *selected = SelectedQueue();
	if ( !selected )
	{
		if ( !s_Default )
			s_Default = new CQueuedContext;
		s_Default->Seed( static_cast<CMatRenderContext &>( *ImmediateContext() ), false );
		s_Default->AddRef();
		if ( auto *previous = SetThreadContext( s_Default ) )
			previous->Release();
		selected = s_Default;
	}
	PrepareGeometry();
	SelectProducer( *selected );
	if ( !s_Worker )
		s_Worker = new CRenderWorker;
	s_Worker->SetServiceThread( serviceThread );
	selected->BeginFrame( frameTime );
}

void SealQueuedFrame()
{
	CQueuedContext &context = Producer();
	s_Worker->Wait();
	context.NextFrame().Recycle();
	s_Worker->Submit( context.Frame() );
	context.Advance();
}

void DrainQueuedPrefix()
{
	Assert( ThreadInMainThread() );
	if ( s_Worker )
		s_Worker->HandToProducer();
	if ( s_Producer )
		Replay( s_Producer->Frame() );
}

void FinishQueuedTransaction()
{
	if ( s_Producer )
		s_Producer->Seed( static_cast<CMatRenderContext &>( *ImmediateContext() ), true );
}

void ShutdownQueue()
{
	DrainQueuedPrefix();
	delete s_Worker;
	s_Worker = nullptr;
	if ( s_Producer )
	{
		s_Producer->Frame().Recycle();
		s_Producer->NextFrame().Recycle();
		s_Producer->Release();
		s_Producer = nullptr;
	}
	if ( s_Default )
	{
		s_Default->Release();
		s_Default = nullptr;
	}
	s_Geometry = nullptr;
}

void QueuePresent() { Producer().Queue( Tag::Present ); }
void QueueFlush() { Producer().Flush( false ); }

// Static mesh identity is unchanged. The device's destroy and writable lock entry points drain
// the producer prefix before touching storage, so no per-draw reference count is needed.
void QueueStaticDraw( IMesh *mesh, int firstIndex, int indexCount )
{
	auto &slot = ProducerFrame();
	Emit( slot, Tag::DrawMesh, packet::MeshDraw{ MeshReference( slot, mesh ), firstIndex, indexCount } );
}

void QueueStaticDraw( IMesh *mesh, const CPrimList *lists, int count )
{
	if ( count > 0 )
	{
		auto &slot = ProducerFrame();
		Emit( slot, Tag::DrawMeshList, packet::MeshDrawList{ MeshReference( slot, mesh ),
		    CopyFrameBytes( slot, lists, count * sizeof( CPrimList ), alignof( CPrimList ) ) } );
	}
}

void QueueStaticFlexMesh( IMesh *mesh, IMesh *flex, int byteOffset )
{
	auto &slot = ProducerFrame();
	Emit( slot, Tag::SetFlexMesh, packet::MeshAttachment{ MeshReference( slot, mesh ),
	                                                   MeshReference( slot, flex ), byteOffset } );
}

void QueueStaticColorMesh( IMesh *mesh, IMesh *color, int byteOffset )
{
	auto &slot = ProducerFrame();
	Emit( slot, Tag::SetColorMesh, packet::MeshAttachment{ MeshReference( slot, mesh ),
	                                                    MeshReference( slot, color ), byteOffset } );
}

void QueueStaticPrimitive( IMesh *mesh, MaterialPrimitiveType_t primitive )
{
	auto &slot = ProducerFrame();
	Emit( slot, Tag::SetMeshPrimitive, packet::MeshPrimitive{ MeshReference( slot, mesh ), primitive } );
}
} // namespace materialsystem_mod
