// Maintain render-context state and execute immediate commands on the render owner.
#include "context_internal.h"
#include "scene_effects_dx12.h"
#include "texture_internal.h"
#include "../shaderapidx12/matsys_backend_dx12.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "mathlib/mathlib.h"
#include "tier0/threadtools.h"
#include "tier1/convar.h"
#include "tier1/utlmap.h"
#include "winlite.h"
#include <intrin.h>
#include <new>

namespace materialsystem_mod
{
namespace
{
// Set/clear on the main thread at device startup/teardown, or with the queue drained.
CMatRenderContext *s_Immediate = nullptr;

// The selected reference belongs to this thread; a null selection falls back to the immediate context.
struct ThreadSelection
{
	IMatRenderContext *m_Context = nullptr;
	~ThreadSelection()
	{
		if ( m_Context )
			m_Context->Release();
	}
};
thread_local ThreadSelection s_Selection;

// Studio returns unlocked bone and flex inputs that it reads later. Match the SDK's two
// rotating frame arenas so neither a later lock nor the next BeginFrame can overwrite them.
class CImmediateRenderData
{
public:
	~CImmediateRenderData()
	{
		for ( Slab *head : m_Heads )
		{
			while ( head )
			{
				Slab *slab = head;
				head = slab->m_Next;
				VirtualFree( slab, 0, MEM_RELEASE );
			}
		}
	}

	void *Lock( int size )
	{
		Assert( size >= 0 );
		const size_t bytes = ( static_cast<size_t>( Max( 1, size ) ) + kAlignment - 1 ) & ~( kAlignment - 1 );
		Slab **link = m_Current ? &m_Current : &m_Heads[m_Slot];
		while ( *link && ( *link )->m_Capacity - ( *link )->m_Used < bytes )
			link = &( *link )->m_Next;
		if ( !*link )
		{
			const size_t capacity = Max( bytes, kSlabBytes );
			void *memory = VirtualAlloc( nullptr, sizeof( Slab ) + capacity, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE );
			if ( !memory )
				Error( "MaterialSystem: could not allocate %zu bytes of render data\n", capacity );
			*link = new ( memory ) Slab{ nullptr, capacity, 0 };
		}
		m_Current = *link;
		void *data = m_Current->Bytes() + m_Current->m_Used;
		m_Current->m_Used += bytes;
		++m_Pins;
		return data;
	}

	void AddRef() { ++m_Pins; }

	void Release()
	{
		Assert( m_Pins > 0 );
		--m_Pins;
	}

	void BeginFrame()
	{
		if ( m_Pins != 0 )
			return;
		m_Slot ^= 1;
		m_Current = m_Heads[m_Slot];
		for ( Slab *slab = m_Current; slab; slab = slab->m_Next )
			slab->m_Used = 0;
	}

	bool Contains( const void *pointer ) const
	{
		if ( !pointer )
			return true; // Public IsRenderData(NULL) contract.
		const uintptr_t address = reinterpret_cast<uintptr_t>( pointer );
		for ( Slab *slab = m_Heads[m_Slot]; slab; slab = slab->m_Next )
		{
			const uintptr_t base = reinterpret_cast<uintptr_t>( slab->Bytes() );
			if ( address - base < slab->m_Used )
				return true;
		}
		return false;
	}

private:
	static constexpr size_t kSlabBytes = 256 * 1024;
	static constexpr size_t kAlignment = 32;
	struct alignas( kAlignment ) Slab
	{
		Slab *m_Next;
		size_t m_Capacity, m_Used;
		unsigned char *Bytes() { return reinterpret_cast<unsigned char *>( this + 1 ); }
	};

	Slab *m_Heads[2] = {}, *m_Current = nullptr;
	int m_Slot = 0;
	int m_Pins = 0;
};

struct ContextQuery
{
	static constexpr unsigned kSlots = 4;

	~ContextQuery()
	{
		for ( auto handle : m_Handles )
		{
			if ( handle )
				g_pShaderAPI->DestroyOcclusionQueryObject( handle );
		}
	}

	bool Poll( unsigned slot, bool flush = false )
	{
		const unsigned bit = 1u << slot;
		if ( !( m_Pending & bit ) )
			return true;
		const int result = g_pShaderAPI->OcclusionQuery_GetNumPixelsRendered( m_Handles[slot], flush );
		if ( result == OCCLUSION_QUERY_RESULT_PENDING )
			return false;
		m_Pending &= ~bit;
		if ( result >= 0 )
			m_LastResult = result;
		return true;
	}

	ShaderAPIOcclusionQuery_t m_Handles[kSlots]{};
	unsigned m_Next = 0, m_Pending = 0; // Recording owner only.
	CInterlockedInt m_LastResult{ OCCLUSION_QUERY_RESULT_PENDING }; // Published to the queued producer.
};

ConVar mat_hdr_manual_tonemap_rate( "mat_hdr_manual_tonemap_rate", "1.0" );
ConVar mat_accelerate_adjust_exposure_down( "mat_accelerate_adjust_exposure_down", "3.0", FCVAR_CHEAT );
ConVar mat_tonemap_algorithm( "mat_tonemap_algorithm", "1", FCVAR_CHEAT );

ContextState &ImmediateState()
{
	return ContextAccess::Logical( *s_Immediate );
}

void ReplaceTextureReference( ITexture *&slot, ITexture *texture )
{
	if ( slot == texture )
		return;
	RetainTexture( texture );
	ReleaseTexture( slot );
	slot = texture;
}

void SetTarget( const ContextTargets &state, int index )
{
	ITexture *color = state.m_Color[index];
	const auto depth = index == 0 && state.m_Depth ? TextureHandle( state.m_Depth ) : TextureDepthHandle( color );
	g_pShaderAPI->SetRenderTargetEx( index, TextureColorHandle( color ), depth );
	if ( index == 0 )
		g_pShaderAPI->EnableLinearColorSpaceFrameBuffer( color && color->GetImageFormat() == IMAGE_FORMAT_RGBA16161616F );
}

void ApplyViewport( const CMatRenderContext &context, const ContextState &state )
{
	int x, y, width, height;
	context.GetViewport( x, y, width, height );
	ShaderViewport_t viewport;
	viewport.Init( x, y, width, height, state.m_MinDepth, state.m_MaxDepth );
	g_pShaderAPI->SetViewports( 1, &viewport );
}

void ApplyTargets( const CMatRenderContext &context, const ContextState &state )
{
	for ( int index = 0; index < kContextTargets; ++index )
		SetTarget( state.m_Targets, index );
	ApplyViewport( context, state );
}

void ApplyClipPlanes( const ContextState &state )
{
	const int count = state.m_Clipping ? state.m_ClipPlanes.Count() : 0;
	const int limit = HardwareCaps().MaxUserClipPlanes();
	if ( limit && !HardwareCaps().UseFastClipping() )
	{
		const int first = Max( 0, count - limit );
		for ( int index = 0; index < limit; ++index )
		{
			const bool enabled = first + index < count;
			if ( enabled )
				g_pShaderAPI->SetClipPlane( index, state.m_ClipPlanes[first + index].Base() );
			g_pShaderAPI->EnableClipPlane( index, enabled );
		}
		g_pShaderAPI->EnableFastClip( false );
	}
	else
	{
		for ( int index = 0; index < limit; ++index )
			g_pShaderAPI->EnableClipPlane( index, false );
		if ( count )
			g_pShaderAPI->SetFastClipPlane( state.m_ClipPlanes.Tail().Base() );
		g_pShaderAPI->EnableFastClip( count != 0 );
	}
	g_pShaderAPI->SetHeightClipMode( state.m_Clipping ? state.m_HeightClip : MATERIAL_HEIGHTCLIPMODE_DISABLE );
}

void ApplyMatrix( ContextState &state, int mode )
{
	const uint64 bit = uint64( 1 ) << mode;
	const VMatrix &matrix = state.m_Matrices[mode];
	if ( state.m_BoneMatrices & bit )
		g_pShaderAPI->LoadBoneMatrix( mode - MATERIAL_MODEL, matrix.Base() );
	else
	{
		VMatrix transpose;
		MatrixTranspose( matrix, transpose );
		g_pShaderAPI->MatrixMode( static_cast<MaterialMatrixMode_t>( mode ) );
		g_pShaderAPI->LoadMatrix( transpose.Base() );
	}
	state.m_DirtyMatrices &= ~bit;
}

template <typename T>
int Compare( const T &lhs, const T &rhs )
{
	return lhs < rhs ? -1 : rhs < lhs ? 1 : 0;
}
} // namespace

ContextState::ContextState()
{
	for ( auto &matrix : m_Matrices )
		matrix.Identity();
	for ( auto &face : m_AmbientCube )
		face.Init( 0, 0, 0, 0 );
	for ( auto &light : m_Lights )
	{
		light = LightDesc_t{};
		light.m_Color.Init();
		light.m_Position.Init();
		light.m_Direction.Init();
	}
	for ( auto &value : m_VectorParams )
		value.Init();
	m_WorldToFlashlight.Identity();
	m_ClipTransform.Identity();
	m_ViewProjection.Identity();
}

VMatrix &ContextState::ChangeMatrix( int mode )
{
	const uint64 bit = uint64( 1 ) << mode;
	m_DirtyMatrices |= bit;
	m_UsedMatrices |= bit;
	m_BoneMatrices &= ~bit;
	m_ViewDirty |= mode == MATERIAL_VIEW;
	m_ViewProjectionDirty |= mode == MATERIAL_VIEW || mode == MATERIAL_PROJECTION;
	return m_Matrices[mode];
}

void ContextState::UpdateView()
{
	if ( !m_ViewDirty )
		return;
	m_ViewDirty = false;
	const VMatrix &view = m_Matrices[MATERIAL_VIEW];
	m_CameraRight.Init( view[0][0], view[0][1], view[0][2] );
	m_CameraUp.Init( view[1][0], view[1][1], view[1][2] );
	m_CameraForward.Init( view[2][0], view[2][1], view[2][2] );
	m_CameraPosition = -view[0][3] * m_CameraRight - view[1][3] * m_CameraUp - view[2][3] * m_CameraForward;
}

void ContextState::UpdateViewProjection()
{
	if ( !m_ViewProjectionDirty )
		return;
	m_ViewProjectionDirty = false;
	MatrixMultiply( m_Matrices[MATERIAL_PROJECTION], m_Matrices[MATERIAL_VIEW], m_ViewProjection );
}

struct CMatRenderContext::State
{
	explicit State( MaterialContextType_t type ) : m_Type( type )
	{
		if ( type == MATERIAL_HARDWARE_CONTEXT )
			m_Effects = new SceneEffectsDX12;
		static constexpr const char *names[SceneAttachmentCount] = {
			"scene color", "scene depth", "scene stencil", "contact depth", "G-buffer normal", "G-buffer specular",
			"G-buffer albedo", "SSR environment", "SSR response", "SSR direct specular", "SSR specular distance"
		};
		for ( uint32 i = 0; i < SceneAttachmentCount; ++i )
		{
			auto &alias = m_SceneAliases[i];
			auto &texture = TextureAccess::Data( alias );
			texture.m_Name = names[i];
			texture.m_Group = TEXTURE_GROUP_RENDER_TARGET;
			texture.m_SceneAttachment = static_cast<SceneAttachment>( i );
			texture.m_Flags = TEXTUREFLAGS_RENDERTARGET | TEXTUREFLAGS_NOMIP;
		}
	}

	~State()
	{
		for ( auto i = m_NamedTextures.FirstInorder(); i != m_NamedTextures.InvalidIndex();
			i = m_NamedTextures.NextInorder( i ) )
			ReleaseTexture( m_NamedTextures[i].texture );
		for ( auto i = m_NamedBuffers.FirstInorder(); i != m_NamedBuffers.InvalidIndex();
			i = m_NamedBuffers.NextInorder( i ) )
			m_NamedBuffers[i].buffer->Release();
		ReleaseTexture( m_DepthPage );
		delete m_Effects;
	}

	ContextState m_Logical;
	CImmediateRenderData m_RenderData;
	CInterlockedInt m_Refs{ 1 };
	MaterialContextType_t m_Type;
	// Producer and immediate contexts each own their view-facing ITexture identities.
	CTexture m_SceneAliases[SceneAttachmentCount];
	SceneTargets m_SceneTargets{};
	SceneEffectsDX12 *m_Effects = nullptr; // Immediate context only; mutated by the recording owner.
	struct SceneTexture { ITexture *texture; TextureViewDX12 view; };
	struct SceneConstants { uint32 size; unsigned char bytes[ConstantBytes::kMaxBytes]; };
	// Published references and their views belong to the immediate recording owner.
	CUtlMap<uint32, SceneTexture> m_NamedTextures{ 0, 96, DefLessFunc( uint32 ) };
	CUtlMap<uint32, ComputeBufferView> m_NamedBuffers{ 0, 16, DefLessFunc( uint32 ) };
	CUtlMap<uint32, SceneConstants> m_NamedConstants{ 0, 8, DefLessFunc( uint32 ) };
	ITexture *m_DepthPage = nullptr;
};

void ContextAccess::PublishSceneView( CMatRenderContext &context, int width, int height )
{
	auto &state = *context.m_State;
	auto &alias = state.m_SceneAliases;
	auto &scene = state.m_SceneTargets;
	scene = { &alias[SceneColor], &alias[SceneDepth], &alias[SceneStencil], &alias[SceneContactDepth],
		&alias[SceneNormal], &alias[SceneSpecular], &alias[SceneAlbedo], &alias[SceneEnvironment],
		&alias[SceneResponse], &alias[SceneDirectSpecular], &alias[SceneSpecularDistance], 0, 0, width, height };
	TextureBackend().GetSceneSampling( scene.sampleCount, scene.sampleQuality );
	for ( auto &texture : alias )
	{
		auto &data = TextureAccess::Data( texture );
		data.m_Actual = data.m_Mapping = { scene.width, scene.height, 1 };
	}
}

void CMatRenderContext::SetGeometryReplay( const GeometryReplayDX12 &replay )
{
	StateSnapshot_t snapshot = -1;
	if ( replay.material )
	{
		const auto &passes = ReplayMaterialPasses( *BackingMaterial( replay.material ) );
		Assert( passes.variants.Count() && passes.variants[0].snapshots.Count() == 1 );
		snapshot = passes.variants[0].snapshots[0];
	}
	g_pShaderAPI->FlushBufferedPrimitives();
	TextureBackend().SetGeometryReplay( replay, snapshot );
}

void CMatRenderContext::SetGeometryReplayObject( uint32 object )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	TextureBackend().SetGeometryReplayObject( object );
}

void CMatRenderContext::PublishFrameMotion( const FrameMotionDX12 &motion )
{
	TextureBackend().PublishFrameMotion( TextureHandle( motion.vectors ), motion );
}

bool ContextAccess::ValidDispatch( IComputeShader *shader, const ComputeBindings &bindings, ConstantBytes constants )
{
	const bool valid = shader && bindings.srvCount <= ComputeBindings::kMaxSRVs &&
		bindings.uavCount <= ComputeBindings::kMaxUAVs && ( !bindings.srvCount || bindings.srvs ) &&
		( !bindings.uavCount || bindings.uavs ) && constants.size <= ConstantBytes::kMaxBytes &&
		( !constants.size || constants.data );
	Assert( valid );
	return valid;
}

const SceneTargets &CMatRenderContext::GetSceneTargets() const
{
	return m_State->m_SceneTargets;
}

void CMatRenderContext::BeginSceneView()
{
	int width, height;
	g_pShaderDevice->GetBackBufferDimensions( width, height );
	ContextAccess::PublishSceneView( *this, width, height );
	SetForwardInputs( {} );
	SetPostSceneOutput( nullptr );
	TextureBackend().ReserveMaterialComputeDispatch( 0 );
}

void CMatRenderContext::EndSceneView()
{
	m_State->m_SceneTargets = {};
}

void CMatRenderContext::SetForwardInputs( const ForwardInputsDX12 &inputs )
{
	if ( m_State->m_Effects )
		m_State->m_Effects->ao = inputs;
	g_pShaderAPI->FlushBufferedPrimitives();
	TextureBackend().SetAmbientOcclusionTerm( inputs.ambientOcclusion ? TextureHandle( inputs.ambientOcclusion ) : 0,
		inputs.width, inputs.height, inputs.packed, inputs.viewModel );
}

void CMatRenderContext::SetPostSceneOutput( ITexture *texture )
{
	TextureBackend().SetPostSceneOutput( TextureHandle( texture ) );
}

void CMatRenderContext::DispatchSceneSSR()
{
	m_State->m_Effects->ssr.Draw( m_State->m_Effects->ao );
}

void CMatRenderContext::BeginSceneWaterSSR( ITexture *opaqueColor )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	m_State->m_Effects->ssr.BeginWater( opaqueColor );
}

void CMatRenderContext::EndSceneWaterSSR()
{
	g_pShaderAPI->FlushBufferedPrimitives();
	TextureBackend().SetWaterSSR( false, 0, 0, 0 );
}

void CMatRenderContext::BeginSceneVolumetrics( const DX12VolumetricSettings &settings )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	m_State->m_Effects->volume.Begin( settings );
}

void CMatRenderContext::DrawSceneVolumetrics()
{
	g_pShaderAPI->FlushBufferedPrimitives();
	m_State->m_Effects->volume.Draw();
}

void CMatRenderContext::Dispatch( IComputeShader *shader, const ComputeBindings &bindings, ConstantBytes constants,
	GroupCount groups )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	DispatchSceneCompute( shader, bindings, constants, groups );
}

void ContextAccess::DispatchResolved( IMaterial *material, GroupCount groups )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	DispatchMaterialPasses( *material, groups );
}

void CMatRenderContext::Dispatch( IMaterial *material, uint32 x, uint32 y, uint32 z )
{
	ContextAccess::DispatchResolved( BindMaterial( material, nullptr ), { x, y, z } );
}

void CMatRenderContext::SetPassState( const RenderPassStateDX12 &state )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	m_State->m_Logical.m_Pass = state;
	TextureBackend().SetPassState( state );
}

RenderPassStateDX12 CMatRenderContext::GetPassState() const
{
	return m_State->m_Logical.m_Pass;
}

void CMatRenderContext::OverrideDepthFunc( bool enable, ShaderDepthFunc_t func )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	TextureBackend().OverrideDepthFunc( enable, func );
}

void CMatRenderContext::SetDepthAttachment( ITexture *page, DepthAccessDX12 access )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	ReplaceTextureReference( m_State->m_DepthPage, page );
	TextureBackend().SetDepthAttachment( page ? TextureHandle( page ) : INVALID_SHADERAPI_TEXTURE_HANDLE, access );
}

void CMatRenderContext::ClearDepthRect( const Rect_t &rect, float depth )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	TextureBackend().ClearDepthRect( rect, depth );
}

void CMatRenderContext::OverrideStencil( const StencilStateDX12 *state )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	TextureBackend().OverrideStencil( state );
}

void CMatRenderContext::SetSceneTexture( CUtlStringToken name, ITexture *texture )
{
	SetSceneTextureView( name, texture, {} );
}

void CMatRenderContext::SetSceneTextureView( CUtlStringToken name, ITexture *texture, const TextureViewDX12 &view )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	auto &inputs = m_State->m_NamedTextures;
	const uint32 key = name.GetHashCode();
	const auto index = inputs.Find( key );
	if ( inputs.IsValidIndex( index ) )
	{
		auto &input = inputs[index];
		ReplaceTextureReference( input.texture, texture );
		if ( texture )
			input.view = view;
		else
			inputs.RemoveAt( index );
	}
	else if ( texture )
	{
		RetainTexture( texture );
		inputs.Insert( key, { texture, view } );
	}
	TextureBackend().SceneInputsChanged();
}

void CMatRenderContext::SetSceneBuffer( CUtlStringToken name, const ComputeBufferView &view )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	auto &inputs = m_State->m_NamedBuffers;
	const uint32 key = name.GetHashCode();
	const auto index = inputs.Find( key );
	if ( view.buffer )
		view.buffer->AddRef();
	if ( inputs.IsValidIndex( index ) )
	{
		inputs[index].buffer->Release();
		if ( view.buffer )
			inputs[index] = view;
		else
			inputs.RemoveAt( index );
	}
	else if ( view.buffer )
		inputs.Insert( key, view );
	TextureBackend().SceneInputsChanged();
}

void CMatRenderContext::SetSceneConstants( CUtlStringToken name, const void *data, uint32 size )
{
	if ( size > ConstantBytes::kMaxBytes || ( size && !data ) )
	{
		Assert( false );
		return;
	}
	g_pShaderAPI->FlushBufferedPrimitives();
	auto &inputs = m_State->m_NamedConstants;
	const uint32 key = name.GetHashCode();
	if ( size )
	{
		const auto index = inputs.Find( key );
		auto &input = inputs[inputs.IsValidIndex( index ) ? index : inputs.Insert( key )];
		input.size = size;
		memcpy( input.bytes, data, size );
	}
	else
		inputs.Remove( key );
	TextureBackend().SceneInputsChanged();
}

ITexture *ContextAccess::GetSceneTexture( CUtlStringToken name, TextureViewDX12 &view )
{
	const auto &inputs = s_Immediate->m_State->m_NamedTextures;
	const auto index = inputs.Find( name.GetHashCode() );
	if ( !inputs.IsValidIndex( index ) )
		return nullptr;
	view = inputs[index].view;
	return inputs[index].texture;
}

ComputeBufferView ContextAccess::GetSceneBuffer( CUtlStringToken name )
{
	const auto &inputs = s_Immediate->m_State->m_NamedBuffers;
	const auto index = inputs.Find( name.GetHashCode() );
	return inputs.IsValidIndex( index ) ? inputs[index] : ComputeBufferView{};
}

ConstantBytes ContextAccess::GetSceneConstants( CUtlStringToken name )
{
	const auto &inputs = s_Immediate->m_State->m_NamedConstants;
	const auto index = inputs.Find( name.GetHashCode() );
	return inputs.IsValidIndex( index ) ? ConstantBytes{ inputs[index].bytes, inputs[index].size } : ConstantBytes{};
}

void CMatRenderContext::ExternalCommand( ExternalCommandFnDX12 callback, const ExternalTextureDX12 *textures,
	uint32 count, const void *payload, uint32 size )
{
	if ( !callback || count > kMaxExternalTexturesDX12 || size > kMaxExternalPayloadDX12 ||
		( count && !textures ) || ( size && !payload ) )
	{
		Assert( false );
		return;
	}
	g_pShaderAPI->FlushBufferedPrimitives();
	TextureBackend().RecordExternalCommand( callback, textures, count, payload, size );
}

bool ContextAccess::ResolveTextureView( ITexture *texture, const TextureViewDX12 &view, bool writable,
	shaderapidx12::ResolvedComputeViewDX12 &out )
{
	auto &backend = TextureBackend();
	const auto attachment = TextureAccess::Data( *texture ).m_SceneAttachment;
	if ( attachment == SceneAttachmentCount )
		return backend.ResolveTextureView( TextureHandle( texture, view.frame ), view, writable, out );
	if ( writable || view.firstMip || view.mipCount > 1 || view.frame )
		return false;
	using Views = shaderapidx12::SceneComputeViewsDX12;
	using View = shaderapidx12::ResolvedComputeViewDX12;
	static constexpr View Views::*members[SceneAttachmentCount] = {
		&Views::color, &Views::depth, &Views::stencil, &Views::contactDepth, &Views::normal, &Views::specular,
		&Views::albedo, &Views::environment, &Views::response, &Views::directSpecular, &Views::specularDistance
	};
	const auto plane = attachment == SceneDepth && view.plane == 1 ? SceneStencil : attachment;
	out = backend.ResolveSceneComputeViews().*members[plane];
	if ( view.format != DXGI_FORMAT_UNKNOWN )
		out.srv.Format = view.format;
	return true;
}

bool CMatRenderContext::DispatchSceneCompute( IComputeShader *shader, const ComputeBindings &bindings,
    ConstantBytes constants, GroupCount groups )
{
	if ( !ContextAccess::ValidDispatch( shader, bindings, constants ) )
		return false;
	using shaderapidx12::ResolvedComputeViewDX12;
	using Views = shaderapidx12::SceneComputeViewsDX12;
	auto &backend = TextureBackend();
	ResolvedComputeViewDX12 srvs[ComputeBindings::kMaxSRVs], uavs[ComputeBindings::kMaxUAVs];
	Views scene;
	static constexpr ResolvedComputeViewDX12 Views::*members[SceneAttachmentCount] = {
		&Views::color, &Views::depth, &Views::stencil, &Views::contactDepth, &Views::normal, &Views::specular,
		&Views::albedo, &Views::environment, &Views::response, &Views::directSpecular, &Views::specularDistance
	};
	bool hasScene = false;
	uint32 barriers = 0;
	const auto lower = [&]( const ComputeView *views, uint32 count, ResolvedComputeViewDX12 *resolved, bool writable )
	{
		for ( uint32 i = 0; i < count; ++i )
		{
			const auto &view = views[i];
			auto &out = resolved[i];
			bool valid = true;
			switch ( view.kind )
			{
			case ComputeView::Kind::Null:
				break;
			case ComputeView::Kind::Buffer:
				valid = backend.ResolveComputeBuffer( view.buffer, writable, out );
				break;
			case ComputeView::Kind::Texture:
			{
				const auto &desc = view.texture;
				const auto attachment = TextureAccess::Data( *desc.texture ).m_SceneAttachment;
				if ( attachment == SceneAttachmentCount )
				{
					valid = backend.ResolveComputeTexture( TextureHandle( desc.texture, desc.frame ), desc.firstMip,
					    desc.mipCount, desc.srgb, writable, out );
					break;
				}
				valid = m_State->m_SceneTargets.color && !writable && !desc.firstMip && desc.mipCount <= 1 &&
				    !desc.srgb && !desc.frame;
				if ( !valid )
					break;
				if ( !hasScene )
				{
					scene = backend.ResolveSceneComputeViews();
					hasScene = true;
				}
				out = scene.*members[attachment];
				break;
			}
			}
			Assert( valid );
			if ( !valid )
				return false;
			if ( out.resource )
				barriers += out.arrayCount * out.mipCount;
		}
		return true;
	};
	if ( !lower( bindings.srvs, bindings.srvCount, srvs, false ) ||
		!lower( bindings.uavs, bindings.uavCount, uavs, true ) ||
		!backend.ReserveMaterialComputeDispatch( constants.size ) )
		return false;
	backend.PrepareComputeRecorder( 1, barriers );
	return backend.ExecuteDispatch( shader, { srvs, uavs, bindings.srvCount, bindings.uavCount }, constants, groups );
}

ContextState &ContextAccess::Logical( CMatRenderContext &context )
{
	return context.m_State->m_Logical;
}

void ContextAccess::BindResolved( CMatRenderContext &context, IMaterial *material, void *proxyData )
{
	ContextState &state = Logical( context );
	IMaterial *previous = state.m_Material;
	if ( material != previous )
	{
		RetainMaterial( material );
		g_pShaderAPI->Bind( material );
		state.m_Material = material;
		ReleaseMaterial( previous );
	}
	state.m_Proxy = proxyData;
}

CMatRenderContext::CMatRenderContext( MaterialContextType_t type ) : m_State( new State( type ) )
{
}

CMatRenderContext::~CMatRenderContext()
{
	ContextState &state = m_State->m_Logical;
	ReleaseMaterial( state.m_Material );
	ReleaseTexture( state.m_UserLightmap );
	ReleaseTexture( state.m_Pacifier );
	for ( ITexture *target : state.m_NonInteractiveTargets )
		ReleaseTexture( target );
	delete m_State;
}

MaterialContextType_t CMatRenderContext::GetContextType() const
{
	return m_State->m_Type;
}

int CMatRenderContext::AddRef()
{
	return ++m_State->m_Refs;
}

int CMatRenderContext::Release()
{
	const int refs = --m_State->m_Refs;
	if ( !refs )
		delete this;
	return refs;
}

bool InitContexts()
{
	Assert( !s_Immediate );
	s_Immediate = new CMatRenderContext( MATERIAL_HARDWARE_CONTEXT );
	s_Immediate->UnlockRenderData( s_Immediate->LockRenderData( 1 ) );
	ApplyViewport( *s_Immediate, ImmediateState() );
	return true;
}

void ShutdownContexts()
{
	if ( auto *selected = SetThreadContext( nullptr ) )
		selected->Release();
	g_pShaderAPI->Bind( nullptr );
	CMatRenderContext *immediate = s_Immediate;
	s_Immediate = nullptr;
	immediate->Release();
}

IMatRenderContext *ImmediateContext()
{
	return s_Immediate;
}

IMatRenderContext *ThreadContext()
{
	return s_Selection.m_Context;
}

IMatRenderContext *SetThreadContext( IMatRenderContext *context )
{
	IMatRenderContext *previous = s_Selection.m_Context;
	s_Selection.m_Context = context;
	return previous;
}

void ReleaseContextResources()
{
	if ( auto *effects = s_Immediate->m_State->m_Effects )
	{
		effects->ssr.Release();
		effects->volume.Release();
		effects->ao = {};
	}
	ContextState &state = ImmediateState();
	state.m_BatchMesh = state.m_BatchIndices = nullptr;
	for ( int stream = 0; stream < kContextVertexStreams; ++stream )
	{
		if ( state.m_VertexBuffers[stream] )
			s_Immediate->BindVertexBuffer( stream, nullptr, 0, 0, 0, 0 );
	}
	if ( state.m_IndexBuffer )
		s_Immediate->BindIndexBuffer( nullptr, 0 );
	state.m_FullFrameDepthValid = false;
}

void RestoreContextResources()
{
	ResetImmediateState();
	if ( auto *effects = s_Immediate->m_State->m_Effects )
		effects->ssr.LoadShaders();
}

void ResetImmediateState()
{
	ContextState &state = ImmediateState();
	ApplyTargets( *s_Immediate, state );
	state.m_DirtyMatrices = state.m_UsedMatrices;
	SyncImmediateMatrices();
	g_pShaderAPI->Bind( state.m_Material );
	g_pShaderAPI->SetNumBoneWeights( state.m_BoneCount );
	g_pShaderAPI->SetAmbientLight( state.m_Ambient.x, state.m_Ambient.y, state.m_Ambient.z );
	g_pShaderAPI->SetAmbientLightCube( state.m_AmbientCube );
	g_pShaderAPI->SetLightingOrigin( state.m_LightingOrigin );
	for ( int i = 0; i < kContextLocalLights; ++i )
		g_pShaderAPI->SetLight( i, state.m_Lights[i] );
	g_pShaderAPI->SetFlashlightStateEx( state.m_Flashlight, state.m_WorldToFlashlight, state.m_FlashlightDepth );
	g_pShaderAPI->SceneFogMode( state.m_FogMode );
	g_pShaderAPI->SceneFogRadial( state.m_FogRadial );
	g_pShaderAPI->SceneFogColor3ub( state.m_FogColor[0], state.m_FogColor[1], state.m_FogColor[2] );
	g_pShaderAPI->FogStart( state.m_FogStart );
	g_pShaderAPI->FogEnd( state.m_FogEnd );
	g_pShaderAPI->SetFogZ( state.m_FogZ );
	g_pShaderAPI->FogMaxDensity( state.m_FogDensity );
	g_pShaderAPI->CullMode( state.m_Cull );
	g_pShaderAPI->SetHeightClipZ( state.m_ClipHeight );
	g_pShaderAPI->EnableUserClipTransformOverride( state.m_ClipTransformOverride );
	g_pShaderAPI->UserClipTransform( state.m_ClipTransform );
	ApplyClipPlanes( state );
	const ContextStencil &stencil = state.m_Stencil;
	g_pShaderAPI->SetStencilEnable( stencil.m_Enabled );
	g_pShaderAPI->SetStencilFailOperation( stencil.m_Fail );
	g_pShaderAPI->SetStencilZFailOperation( stencil.m_DepthFail );
	g_pShaderAPI->SetStencilPassOperation( stencil.m_Pass );
	g_pShaderAPI->SetStencilCompareFunction( stencil.m_Compare );
	g_pShaderAPI->SetStencilReferenceValue( stencil.m_Reference );
	g_pShaderAPI->SetStencilTestMask( stencil.m_TestMask );
	g_pShaderAPI->SetStencilWriteMask( stencil.m_WriteMask );
	g_pShaderAPI->OverrideDepthEnable( state.m_OverrideDepth.m_Enabled, state.m_OverrideDepth.m_Value );
	g_pShaderAPI->OverrideColorWriteEnable( state.m_OverrideColor.m_Enabled, state.m_OverrideColor.m_Value );
	g_pShaderAPI->OverrideAlphaWriteEnable( state.m_OverrideAlpha.m_Enabled, state.m_OverrideAlpha.m_Value );
	const Rect_t &scissor = state.m_Scissor;
	g_pShaderAPI->SetScissorRect( scissor.x, scissor.y, scissor.x + scissor.width, scissor.y + scissor.height,
	                            state.m_ScissorEnabled );
	g_pShaderAPI->SetShadowDepthBiasFactors( state.m_SlopeDepthBias, state.m_DepthBias );
	const auto &clear = state.m_ClearColor;
	g_pShaderAPI->ClearColor4ub( clear[0], clear[1], clear[2], clear[3] );
	g_pShaderAPI->SetToneMappingScaleLinear( state.m_ToneScale );
	// DX12 render parameters include one-shot commands, e.g. DispatchUpscaler. Do not replay the cache.
}

void BeginImmediateFrame( float frameTime )
{
	s_Immediate->m_State->m_RenderData.BeginFrame();
	ImmediateState().m_FrameTime = frameTime;
	if ( auto *effects = s_Immediate->m_State->m_Effects )
		effects->ssr.BeginFrame();
}

void SyncImmediateMatrices()
{
	if ( !s_Immediate )
		return;
	ContextState &state = ImmediateState();
	if ( !state.m_DirtyMatrices )
		return;
	unsigned long mode;
	while ( _BitScanForward64( &mode, state.m_DirtyMatrices ) )
		ApplyMatrix( state, static_cast<int>( mode ) );
	g_pShaderAPI->MatrixMode( state.m_MatrixMode );
}

void SyncImmediateMatrix( MaterialMatrixMode_t mode )
{
	if ( s_Immediate && ( ImmediateState().m_DirtyMatrices & ( uint64( 1 ) << mode ) ) )
	{
		ContextState &state = ImmediateState();
		ApplyMatrix( state, mode );
		g_pShaderAPI->MatrixMode( state.m_MatrixMode );
	}
}

int ImmediateLightmapPage()
{
	return s_Immediate ? ImmediateState().m_LightmapPage : MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE;
}

StandardTextureView ImmediateLightmapTexture()
{
	ITexture *texture = s_Immediate ? ImmediateState().m_UserLightmap : nullptr;
	return texture ? StandardTextureView{ TextureHandle( texture ), texture->GetActualWidth(), texture->GetActualHeight() }
	               : ResolveLightmapTexture( TEXTURE_LIGHTMAP_FULLBRIGHT, MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE );
}

MorphFormat_t ImmediateMorphFormat()
{
	// DX12 doesn't advertise hardware morph accumulation. CPU flex uses the device's flex vertex stream.
	return 0;
}

ITexture *ImmediateRenderTarget( int index )
{
	return s_Immediate && index >= 0 && index < kContextTargets ? ImmediateState().m_Targets.m_Color[index] : nullptr;
}

bool ImmediateFullFrameDepthValid()
{
	return s_Immediate && ImmediateState().m_FullFrameDepthValid;
}

void DrawImmediateClearQuad( unsigned char r, unsigned char g, unsigned char b, unsigned char a,
                            bool color, bool alpha, bool depth )
{
	auto &clear = ImmediateState().m_ClearColor;
	g_pShaderAPI->ClearColor4ub( r, g, b, a );
	g_pShaderAPI->ClearBuffersObeyStencilEx( color, alpha, depth );
	g_pShaderAPI->ClearColor4ub( clear[0], clear[1], clear[2], clear[3] );
}

void CMatRenderContext::BeginRender()
{
	++m_State->m_Logical.m_RenderDepth;
}

void CMatRenderContext::EndRender()
{
	Assert( m_State->m_Logical.m_RenderDepth > 0 );
	--m_State->m_Logical.m_RenderDepth;
}

void CMatRenderContext::Flush( bool hardware )
{
	g_pShaderAPI->FlushBufferedPrimitives();
	// Ordered scene markers can read the camera before the next draw, including without a depth prepass.
	auto &state = m_State->m_Logical;
	constexpr uint64 kView = uint64( 1 ) << MATERIAL_VIEW;
	constexpr uint64 kProjection = uint64( 1 ) << MATERIAL_PROJECTION;
	const uint64 camera = state.m_DirtyMatrices & ( kView | kProjection );
	if ( camera )
	{
		if ( camera & kView )
			ApplyMatrix( state, MATERIAL_VIEW );
		if ( camera & kProjection )
			ApplyMatrix( state, MATERIAL_PROJECTION );
		g_pShaderAPI->MatrixMode( state.m_MatrixMode );
	}
	if ( hardware )
		g_pShaderAPI->FlushHardware();
}

void CMatRenderContext::Bind( IMaterial *material, void *proxyData )
{
	ContextAccess::BindResolved( *this, BindMaterial( material, proxyData ), proxyData );
}

IMaterial *CMatRenderContext::GetCurrentMaterial()
{
	return m_State->m_Logical.m_Material;
}

void *CMatRenderContext::GetCurrentProxy()
{
	return m_State->m_Logical.m_Proxy;
}

void CMatRenderContext::BindLocalCubemap( ITexture *texture )
{
	ITexture *&cubemap = m_State->m_Logical.m_Cubemap;
	if ( !texture )
		texture = &ErrorTexture();
	if ( cubemap != texture )
	{
		Flush();
		cubemap = texture;
	}
}

ITexture *CMatRenderContext::GetLocalCubemap()
{
	ITexture *texture = m_State->m_Logical.m_Cubemap;
	return texture ? texture : &ErrorTexture();
}

void CMatRenderContext::BindLightmapPage( int page )
{
	auto &state = m_State->m_Logical;
	if ( page != state.m_LightmapPage )
	{
		Flush();
		state.m_LightmapPage = page;
	}
}

void CMatRenderContext::BindLightmapTexture( ITexture *texture )
{
	ContextState &state = m_State->m_Logical;
	if ( state.m_LightmapPage != MATERIAL_SYSTEM_LIGHTMAP_PAGE_USER_DEFINED || state.m_UserLightmap != texture )
	{
		Flush();
		state.m_LightmapPage = MATERIAL_SYSTEM_LIGHTMAP_PAGE_USER_DEFINED;
		ReplaceTextureReference( state.m_UserLightmap, texture );
	}
}

void CMatRenderContext::SetFrameBufferCopyTexture( ITexture *texture, int index )
{
	Assert( index >= 0 && index < kContextFrameCopies );
	ITexture *&copy = m_State->m_Logical.m_FrameCopies[index];
	if ( copy != texture )
	{
		Flush();
		copy = texture;
	}
}

ITexture *CMatRenderContext::GetFrameBufferCopyTexture( int index )
{
	Assert( index >= 0 && index < kContextFrameCopies );
	return m_State->m_Logical.m_FrameCopies[index];
}

void CMatRenderContext::SetFullScreenDepthTextureValidityFlag( bool valid )
{
	m_State->m_Logical.m_FullFrameDepthValid = valid;
}

void CMatRenderContext::SetRenderTarget( ITexture *texture )
{
	SetRenderTargetEx( 0, texture );
}

ITexture *CMatRenderContext::GetRenderTarget()
{
	return m_State->m_Logical.m_Targets.m_Color[0];
}

void CMatRenderContext::GetRenderTargetDimensions( int &width, int &height ) const
{
	if ( ITexture *target = m_State->m_Logical.m_Targets.m_Color[0] )
	{
		width = target->GetActualWidth();
		height = target->GetActualHeight();
	}
	else
		g_pShaderAPI->GetBackBufferDimensions( width, height );
}

void CMatRenderContext::SetRenderTargetEx( int index, ITexture *texture )
{
	Assert( index >= 0 && index < kContextTargets );
	ContextState &state = m_State->m_Logical;
	if ( state.m_Targets.m_Color[index] != texture )
		Flush();
	state.m_Targets.m_Color[index] = texture;
	SetTarget( state.m_Targets, index );
	if ( index == 0 )
		ApplyViewport( *this, state );
}

void CMatRenderContext::PushRenderTargetAndViewport()
{
	ContextState &state = m_State->m_Logical;
	state.m_TargetStack.AddToTail( state.m_Targets );
}

void CMatRenderContext::PushRenderTargetAndViewport( ITexture *texture )
{
	PushRenderTargetAndViewport( texture, nullptr, 0, 0, -1, -1 );
}

void CMatRenderContext::PushRenderTargetAndViewport( ITexture *texture, int x, int y, int width, int height )
{
	PushRenderTargetAndViewport( texture, nullptr, x, y, width, height );
}

void CMatRenderContext::PushRenderTargetAndViewport( ITexture *texture, ITexture *depth, int x, int y,
                                                   int width, int height )
{
	PushRenderTargetAndViewport();
	Flush();
	ContextState &state = m_State->m_Logical;
	state.m_Targets = { { texture }, depth, { x, y, width, height } };
	ApplyTargets( *this, state );
}

void CMatRenderContext::PopRenderTargetAndViewport()
{
	ContextState &state = m_State->m_Logical;
	Assert( state.m_TargetStack.Count() );
	Flush();
	state.m_Targets = state.m_TargetStack.Tail();
	state.m_TargetStack.RemoveMultipleFromTail( 1 );
	ApplyTargets( *this, state );
}

void CMatRenderContext::Viewport( int x, int y, int width, int height )
{
	ContextState &state = m_State->m_Logical;
	state.m_Targets.m_Viewport = { x, y, width, height };
	ApplyViewport( *this, state );
}

void CMatRenderContext::GetViewport( int &x, int &y, int &width, int &height ) const
{
	const Rect_t &rect = m_State->m_Logical.m_Targets.m_Viewport;
	if ( rect.width < 0 || rect.height < 0 )
	{
		x = y = 0;
		GetRenderTargetDimensions( width, height );
	}
	else
	{
		x = rect.x;
		y = rect.y;
		width = rect.width;
		height = rect.height;
	}
}

void CMatRenderContext::DepthRange( float nearDepth, float farDepth )
{
	ContextState &state = m_State->m_Logical;
	state.m_MinDepth = nearDepth;
	state.m_MaxDepth = farDepth;
	ApplyViewport( *this, state );
}

void CMatRenderContext::GetWindowSize( int &width, int &height ) const
{
	g_pShaderDevice->GetWindowSize( width, height );
}

void CMatRenderContext::ReadPixels( int x, int y, int width, int height, unsigned char *data, ImageFormat format )
{
	Flush();
	g_pShaderAPI->ReadPixels( x, y, width, height, data, format );
}

void CMatRenderContext::ReadPixelsAndStretch( Rect_t *source, Rect_t *destination, unsigned char *data,
                                            ImageFormat format, int stride )
{
	Flush();
	g_pShaderAPI->ReadPixels( source, destination, data, format, stride );
}

void CMatRenderContext::CopyRenderTargetToTexture( ITexture *texture )
{
	CopyRenderTargetToTextureEx( texture, 0, nullptr, nullptr );
}

void CMatRenderContext::CopyRenderTargetToTextureEx( ITexture *texture, int target, Rect_t *source, Rect_t *destination )
{
	Flush();
	g_pShaderAPI->CopyRenderTargetToTextureEx( TextureHandle( texture ), target, source, destination );
}

void CMatRenderContext::CopyTextureToRenderTargetEx( int target, ITexture *texture, Rect_t *source, Rect_t *destination )
{
	Flush();
	g_pShaderAPI->CopyTextureToRenderTargetEx( target, TextureHandle( texture ), source, destination );
}

void CMatRenderContext::ClearBuffers( bool color, bool depth, bool stencil )
{
	Flush();
	int width, height;
	GetRenderTargetDimensions( width, height );
	g_pShaderAPI->ClearBuffers( color, depth, stencil, width, height );
}

void CMatRenderContext::ClearColor3ub( unsigned char r, unsigned char g, unsigned char b )
{
	ClearColor4ub( r, g, b, 255 );
}

void CMatRenderContext::ClearColor4ub( unsigned char r, unsigned char g, unsigned char b, unsigned char a )
{
	auto &clear = m_State->m_Logical.m_ClearColor;
	clear[0] = r;
	clear[1] = g;
	clear[2] = b;
	clear[3] = a;
	g_pShaderAPI->ClearColor4ub( r, g, b, a );
}

void CMatRenderContext::ClearBuffersObeyStencil( bool color, bool depth )
{
	ClearBuffersObeyStencilEx( color, color, depth );
}

void CMatRenderContext::ClearBuffersObeyStencilEx( bool color, bool alpha, bool depth )
{
	Flush();
	g_pShaderAPI->ClearBuffersObeyStencilEx( color, alpha, depth );
}

void CMatRenderContext::ClearStencilBufferRectangle( int xmin, int ymin, int xmax, int ymax, int value )
{
	Flush();
	g_pShaderAPI->ClearStencilBufferRectangle( xmin, ymin, xmax, ymax, value );
}

void CMatRenderContext::MatrixMode( MaterialMatrixMode_t mode )
{
	Assert( mode >= MATERIAL_VIEW && mode < kContextMatrices );
	m_State->m_Logical.m_MatrixMode = mode;
}

void CMatRenderContext::PushMatrix()
{
	ContextState &state = m_State->m_Logical;
	state.m_MatrixStacks[state.m_MatrixMode].AddToTail( state.m_Matrices[state.m_MatrixMode] );
}

void CMatRenderContext::PopMatrix()
{
	ContextState &state = m_State->m_Logical;
	auto &stack = state.m_MatrixStacks[state.m_MatrixMode];
	Assert( stack.Count() );
	LoadMatrix( stack.Tail() );
	stack.RemoveMultipleFromTail( 1 );
}

void CMatRenderContext::LoadMatrix( const VMatrix &matrix )
{
	ContextState &state = m_State->m_Logical;
	state.ChangeMatrix( state.m_MatrixMode ) = matrix;
}

void CMatRenderContext::LoadMatrix( const matrix3x4_t &matrix )
{
	LoadMatrix( VMatrix( matrix ) );
}

void CMatRenderContext::MultMatrix( const VMatrix &matrix )
{
	ContextState &state = m_State->m_Logical;
	LoadMatrix( matrix * state.m_Matrices[state.m_MatrixMode] );
}

void CMatRenderContext::MultMatrix( const matrix3x4_t &matrix )
{
	MultMatrix( VMatrix( matrix ) );
}

void CMatRenderContext::MultMatrixLocal( const VMatrix &matrix )
{
	ContextState &state = m_State->m_Logical;
	LoadMatrix( state.m_Matrices[state.m_MatrixMode] * matrix );
}

void CMatRenderContext::MultMatrixLocal( const matrix3x4_t &matrix )
{
	MultMatrixLocal( VMatrix( matrix ) );
}

void CMatRenderContext::GetMatrix( MaterialMatrixMode_t mode, VMatrix *matrix )
{
	*matrix = m_State->m_Logical.m_Matrices[mode];
}

void CMatRenderContext::GetMatrix( MaterialMatrixMode_t mode, matrix3x4_t *matrix )
{
	*matrix = m_State->m_Logical.m_Matrices[mode].As3x4();
}

void CMatRenderContext::LoadIdentity()
{
	ContextState &state = m_State->m_Logical;
	state.ChangeMatrix( state.m_MatrixMode ).Identity();
}

void CMatRenderContext::Ortho( double left, double top, double right, double bottom, double nearZ, double farZ )
{
	VMatrix matrix;
	MatrixBuildOrtho( matrix, left, top, right, bottom, nearZ, farZ );
	MultMatrixLocal( matrix );
}

void CMatRenderContext::PerspectiveX( double fovx, double aspect, double nearZ, double farZ )
{
	VMatrix matrix;
	MatrixBuildPerspectiveX( matrix, fovx, aspect, nearZ, farZ );
	MultMatrixLocal( matrix );
}

void CMatRenderContext::PerspectiveOffCenterX( double fovx, double aspect, double nearZ, double farZ,
                                              double bottom, double top, double left, double right )
{
	VMatrix matrix;
	MatrixBuildPerspectiveOffCenterX( matrix, fovx, aspect, nearZ, farZ, bottom, top, left, right );
	MultMatrixLocal( matrix );
}

void CMatRenderContext::PickMatrix( int x, int y, int width, int height )
{
	int vx, vy, vw, vh;
	GetViewport( vx, vy, vw, vh );
	Assert( width > 0 && height > 0 );
	VMatrix matrix;
	matrix.Identity();
	matrix[0][0] = static_cast<float>( vw ) / width;
	matrix[1][1] = static_cast<float>( vh ) / height;
	matrix[0][3] = static_cast<float>( vw - 2 * ( x - vx ) ) / width;
	matrix[1][3] = static_cast<float>( vh - 2 * ( y - vy ) ) / height;
	MultMatrixLocal( matrix );
}

void CMatRenderContext::Rotate( float angle, float x, float y, float z )
{
	ContextState &state = m_State->m_Logical;
	MatrixRotate( state.ChangeMatrix( state.m_MatrixMode ), Vector( x, y, z ), angle );
}

void CMatRenderContext::Translate( float x, float y, float z )
{
	ContextState &state = m_State->m_Logical;
	MatrixTranslate( state.ChangeMatrix( state.m_MatrixMode ), Vector( x, y, z ) );
}

void CMatRenderContext::Scale( float x, float y, float z )
{
	VMatrix matrix;
	MatrixBuildScale( matrix, x, y, z );
	MultMatrixLocal( matrix );
}

void CMatRenderContext::LoadBoneMatrix( int bone, const matrix3x4_t &matrix )
{
	Assert( bone >= 0 && bone < NUM_MODEL_TRANSFORMS );
	if ( bone < 0 || bone >= NUM_MODEL_TRANSFORMS )
		return; // Same hardware palette bound as the DX12 API.
	ContextState &state = m_State->m_Logical;
	const int mode = MATERIAL_MODEL + bone;
	state.ChangeMatrix( mode ) = VMatrix( matrix );
	state.m_BoneMatrices |= uint64( 1 ) << mode;
}

void CMatRenderContext::GetWorldSpaceCameraPosition( Vector *position )
{
	ContextState &state = m_State->m_Logical;
	state.UpdateView();
	*position = state.m_CameraPosition;
}

void CMatRenderContext::GetWorldSpaceCameraVectors( Vector *forward, Vector *right, Vector *up )
{
	ContextState &state = m_State->m_Logical;
	state.UpdateView();
	if ( forward )
		*forward = state.m_CameraForward;
	if ( right )
		*right = state.m_CameraRight;
	if ( up )
		*up = state.m_CameraUp;
}

float CMatRenderContext::ComputePixelDiameterOfSphere( const Vector &origin, float radius )
{
	ContextState &state = m_State->m_Logical;
	state.UpdateView();
	state.UpdateViewProjection();
	const Vector delta = radius * state.m_CameraUp;
	const Vector4D above( origin.x + delta.x, origin.y + delta.y, origin.z + delta.z, 1.0f );
	const Vector4D below( origin.x - delta.x, origin.y - delta.y, origin.z - delta.z, 1.0f );
	Vector4D top, bottom;
	Vector4DMultiply( state.m_ViewProjection, above, top );
	Vector4DMultiply( state.m_ViewProjection, below, bottom );
	int x, y, width, height;
	GetViewport( x, y, width, height );
	return 0.5f * height * fabsf( top.y / Max( 0.001f, top.w ) - bottom.y / Max( 0.001f, bottom.w ) );
}

float CMatRenderContext::ComputePixelWidthOfSphere( const Vector &origin, float radius )
{
	// The legacy width query scales the newer pixel-diameter convention by two.
	return 2.0f * ComputePixelDiameterOfSphere( origin, radius );
}

void CMatRenderContext::SetAmbientLight( float r, float g, float b )
{
	m_State->m_Logical.m_Ambient.Init( r, g, b );
	g_pShaderAPI->SetAmbientLight( r, g, b );
}

void CMatRenderContext::SetLight( int index, const LightDesc_t &light )
{
	Assert( index >= 0 && index < kContextLocalLights );
	LightDesc_t &stored = m_State->m_Logical.m_Lights[index];
	// Disabled descriptors may set only m_Type.
	if ( light.m_Type == MATERIAL_LIGHT_DISABLE )
		stored.m_Type = MATERIAL_LIGHT_DISABLE;
	else
		stored = light;
	g_pShaderAPI->SetLight( index, stored );
}

void CMatRenderContext::SetAmbientLightCube( Vector4D cube[6] )
{
	memcpy( m_State->m_Logical.m_AmbientCube, cube, sizeof( m_State->m_Logical.m_AmbientCube ) );
	g_pShaderAPI->SetAmbientLightCube( cube );
}

void CMatRenderContext::DisableAllLocalLights()
{
	for ( auto &light : m_State->m_Logical.m_Lights )
		light.m_Type = MATERIAL_LIGHT_DISABLE;
	g_pShaderAPI->DisableAllLocalLights();
}

void CMatRenderContext::SetLightingOrigin( Vector origin )
{
	m_State->m_Logical.m_LightingOrigin = origin;
	g_pShaderAPI->SetLightingOrigin( origin );
}

void CMatRenderContext::SetNumBoneWeights( int count )
{
	m_State->m_Logical.m_BoneCount = count;
	g_pShaderAPI->SetNumBoneWeights( count );
}

int CMatRenderContext::GetCurrentNumBones() const
{
	return m_State->m_Logical.m_BoneCount;
}

void CMatRenderContext::SetFlashlightMode( bool enabled )
{
	bool &current = m_State->m_Logical.m_FlashlightEnabled;
	if ( current != enabled )
	{
		Flush();
		current = enabled;
	}
}

bool CMatRenderContext::GetFlashlightMode() const
{
	return m_State->m_Logical.m_FlashlightEnabled;
}

void CMatRenderContext::SetFlashlightState( const FlashlightState_t &state, const VMatrix &matrix )
{
	SetFlashlightStateEx( state, matrix, nullptr );
}

void CMatRenderContext::SetFlashlightStateEx( const FlashlightState_t &state, const VMatrix &matrix, ITexture *depth )
{
	ContextState &current = m_State->m_Logical;
	current.m_Flashlight = state;
	current.m_WorldToFlashlight = matrix;
	current.m_FlashlightDepth = depth;
	g_pShaderAPI->SetFlashlightStateEx( state, matrix, depth );
}

void CMatRenderContext::CullMode( MaterialCullMode_t mode )
{
	m_State->m_Logical.m_Cull = mode;
	g_pShaderAPI->CullMode( mode );
}

void CMatRenderContext::SetHeightClipMode( MaterialHeightClipMode_t mode )
{
	ContextState &state = m_State->m_Logical;
	state.m_HeightClip = mode;
	if ( state.m_Clipping )
		g_pShaderAPI->SetHeightClipMode( mode );
}

MaterialHeightClipMode_t CMatRenderContext::GetHeightClipMode()
{
	return m_State->m_Logical.m_HeightClip;
}

void CMatRenderContext::SetHeightClipZ( float height )
{
	m_State->m_Logical.m_ClipHeight = height;
	g_pShaderAPI->SetHeightClipZ( height );
}

void CMatRenderContext::PushCustomClipPlane( const float *plane )
{
	ContextState &state = m_State->m_Logical;
	state.m_ClipPlanes.AddToTail( Vector4D( plane[0], plane[1], plane[2], plane[3] ) );
	if ( state.m_Clipping )
		ApplyClipPlanes( state );
}

void CMatRenderContext::PopCustomClipPlane()
{
	ContextState &state = m_State->m_Logical;
	Assert( state.m_ClipPlanes.Count() );
	state.m_ClipPlanes.RemoveMultipleFromTail( 1 );
	if ( state.m_Clipping )
		ApplyClipPlanes( state );
}

bool CMatRenderContext::EnableClipping( bool enabled )
{
	ContextState &state = m_State->m_Logical;
	const bool previous = state.m_Clipping;
	if ( previous != enabled )
	{
		state.m_Clipping = enabled;
		ApplyClipPlanes( state );
	}
	return previous;
}

void CMatRenderContext::EnableUserClipTransformOverride( bool enabled )
{
	m_State->m_Logical.m_ClipTransformOverride = enabled;
	g_pShaderAPI->EnableUserClipTransformOverride( enabled );
}

void CMatRenderContext::UserClipTransform( const VMatrix &matrix )
{
	m_State->m_Logical.m_ClipTransform = matrix;
	g_pShaderAPI->UserClipTransform( matrix );
}

void CMatRenderContext::FogMode( MaterialFogMode_t mode )
{
	m_State->m_Logical.m_FogMode = mode;
	g_pShaderAPI->SceneFogMode( mode );
}

MaterialFogMode_t CMatRenderContext::GetFogMode()
{
	return m_State->m_Logical.m_FogMode;
}

void CMatRenderContext::FogStart( float start )
{
	m_State->m_Logical.m_FogStart = start;
	g_pShaderAPI->FogStart( start );
}

void CMatRenderContext::FogEnd( float end )
{
	m_State->m_Logical.m_FogEnd = end;
	g_pShaderAPI->FogEnd( end );
}

void CMatRenderContext::SetFogZ( float z )
{
	m_State->m_Logical.m_FogZ = z;
	g_pShaderAPI->SetFogZ( z );
}

void CMatRenderContext::GetFogDistances( float *start, float *end, float *z )
{
	const ContextState &state = m_State->m_Logical;
	if ( start )
		*start = state.m_FogStart;
	if ( end )
		*end = state.m_FogEnd;
	if ( z )
		*z = state.m_FogZ;
}

void CMatRenderContext::FogMaxDensity( float density )
{
	m_State->m_Logical.m_FogDensity = density;
	g_pShaderAPI->FogMaxDensity( density );
}

void CMatRenderContext::FogRadial( bool radial )
{
	m_State->m_Logical.m_FogRadial = radial;
	g_pShaderAPI->SceneFogRadial( radial );
}

bool CMatRenderContext::GetFogRadial()
{
	return m_State->m_Logical.m_FogRadial;
}

void CMatRenderContext::FogColor3f( float r, float g, float b )
{
	FogColor3ub( static_cast<unsigned char>( clamp( r, 0.0f, 1.0f ) * 255.0f ),
	             static_cast<unsigned char>( clamp( g, 0.0f, 1.0f ) * 255.0f ),
	             static_cast<unsigned char>( clamp( b, 0.0f, 1.0f ) * 255.0f ) );
}

void CMatRenderContext::FogColor3fv( const float *rgb )
{
	FogColor3f( rgb[0], rgb[1], rgb[2] );
}

void CMatRenderContext::FogColor3ub( unsigned char r, unsigned char g, unsigned char b )
{
	auto &color = m_State->m_Logical.m_FogColor;
	color[0] = r;
	color[1] = g;
	color[2] = b;
	g_pShaderAPI->SceneFogColor3ub( r, g, b );
}

void CMatRenderContext::FogColor3ubv( const unsigned char *rgb )
{
	FogColor3ub( rgb[0], rgb[1], rgb[2] );
}

void CMatRenderContext::GetFogColor( unsigned char *rgb )
{
	memcpy( rgb, m_State->m_Logical.m_FogColor, sizeof( m_State->m_Logical.m_FogColor ) );
}

void CMatRenderContext::SetStencilEnable( bool enabled )
{
	m_State->m_Logical.m_Stencil.m_Enabled = enabled;
	g_pShaderAPI->SetStencilEnable( enabled );
}

void CMatRenderContext::SetStencilFailOperation( StencilOperation_t op )
{
	m_State->m_Logical.m_Stencil.m_Fail = op;
	g_pShaderAPI->SetStencilFailOperation( op );
}

void CMatRenderContext::SetStencilZFailOperation( StencilOperation_t op )
{
	m_State->m_Logical.m_Stencil.m_DepthFail = op;
	g_pShaderAPI->SetStencilZFailOperation( op );
}

void CMatRenderContext::SetStencilPassOperation( StencilOperation_t op )
{
	m_State->m_Logical.m_Stencil.m_Pass = op;
	g_pShaderAPI->SetStencilPassOperation( op );
}

void CMatRenderContext::SetStencilCompareFunction( StencilComparisonFunction_t compare )
{
	m_State->m_Logical.m_Stencil.m_Compare = compare;
	g_pShaderAPI->SetStencilCompareFunction( compare );
}

void CMatRenderContext::SetStencilReferenceValue( int value )
{
	m_State->m_Logical.m_Stencil.m_Reference = value;
	g_pShaderAPI->SetStencilReferenceValue( value );
}

void CMatRenderContext::SetStencilTestMask( uint32 mask )
{
	m_State->m_Logical.m_Stencil.m_TestMask = mask;
	g_pShaderAPI->SetStencilTestMask( mask );
}

void CMatRenderContext::SetStencilWriteMask( uint32 mask )
{
	m_State->m_Logical.m_Stencil.m_WriteMask = mask;
	g_pShaderAPI->SetStencilWriteMask( mask );
}

void CMatRenderContext::PerformFullScreenStencilOperation()
{
	g_pShaderAPI->PerformFullScreenStencilOperation();
}

void CMatRenderContext::OverrideDepthEnable( bool enabled, bool value )
{
	m_State->m_Logical.m_OverrideDepth = { enabled, value };
	g_pShaderAPI->OverrideDepthEnable( enabled, value );
}

void CMatRenderContext::OverrideAlphaWriteEnable( bool enabled, bool value )
{
	m_State->m_Logical.m_OverrideAlpha = { enabled, value };
	g_pShaderAPI->OverrideAlphaWriteEnable( enabled, value );
}

void CMatRenderContext::OverrideColorWriteEnable( bool enabled, bool value )
{
	m_State->m_Logical.m_OverrideColor = { enabled, value };
	g_pShaderAPI->OverrideColorWriteEnable( enabled, value );
}

void CMatRenderContext::SetScissorRect( int left, int top, int right, int bottom, bool enabled )
{
	ContextState &state = m_State->m_Logical;
	state.m_Scissor = { left, top, right - left, bottom - top };
	state.m_ScissorEnabled = enabled;
	g_pShaderAPI->SetScissorRect( left, top, right, bottom, enabled );
}

void CMatRenderContext::SetShadowDepthBiasFactors( float slope, float constant )
{
	ContextState &state = m_State->m_Logical;
	state.m_SlopeDepthBias = slope;
	state.m_DepthBias = constant;
	g_pShaderAPI->SetShadowDepthBiasFactors( slope, constant );
}

void CMatRenderContext::SetFloatRenderingParameter( int index, float value )
{
	if ( index >= 0 && index < kContextRenderParams )
		m_State->m_Logical.m_FloatParams[index] = value;
	g_pShaderAPI->SetFloatRenderingParameter( index, value );
}

void CMatRenderContext::SetIntRenderingParameter( int index, int value )
{
	if ( index >= 0 && index < kContextRenderParams )
		m_State->m_Logical.m_IntParams[index] = value;
	g_pShaderAPI->SetIntRenderingParameter( index, value );
}

void CMatRenderContext::SetVectorRenderingParameter( int index, const Vector &value )
{
	if ( index >= 0 && index < kContextRenderParams )
		m_State->m_Logical.m_VectorParams[index] = value;
	g_pShaderAPI->SetVectorRenderingParameter( index, value );
}

void CMatRenderContext::ResetToneMappingScale( float scale )
{
	ContextState &state = m_State->m_Logical;
	state.m_ToneCurrent = scale;
	state.m_ToneGoal = 1.0f;
	SetToneMappingScaleLinear( Vector( scale, scale, scale ) );
}

void CMatRenderContext::SetGoalToneMappingScale( float scale )
{
	Assert( IsFinite( scale ) );
	m_State->m_Logical.m_ToneGoal = scale;
}

void CMatRenderContext::TurnOnToneMapping()
{
	ContextState &state = m_State->m_Logical;
	if ( HardwareCaps().GetHDRType() == HDR_TYPE_NONE || state.m_FrameTime <= 0.0f )
		return;
	const bool histogram = mat_tonemap_algorithm.GetInt() == 1;
	float rate = mat_hdr_manual_tonemap_rate.GetFloat();
	if ( rate == 0.0f )
		state.m_ToneCurrent = state.m_ToneGoal;
	else
	{
		if ( histogram )
			rate *= 2.0f;
		const float overshoot = state.m_ToneCurrent - state.m_ToneGoal;
		if ( overshoot > 0.0f )
		{
			const float fraction = Min( 1.0f, overshoot / 1.5f );
			rate *= Lerp( fraction, 1.0f, mat_accelerate_adjust_exposure_down.GetFloat() );
		}
		const float blend = clamp( rate * state.m_FrameTime, 0.0f, histogram ? 1.0f / 64.0f : 1.0f );
		state.m_ToneCurrent = Lerp( blend, state.m_ToneCurrent, state.m_ToneGoal );
	}
	const float scale = state.m_ToneCurrent;
	SetToneMappingScaleLinear( Vector( scale, scale, scale ) );
}

void CMatRenderContext::SetToneMappingScaleLinear( const Vector &scale )
{
	m_State->m_Logical.m_ToneScale = scale;
	g_pShaderAPI->SetToneMappingScaleLinear( scale );
}

Vector CMatRenderContext::GetToneMappingScaleLinear()
{
	return m_State->m_Logical.m_ToneScale;
}

int CMatRenderContext::CompareMaterialCombos( IMaterial *first, IMaterial *second, int firstPage, int secondPage )
{
	if ( first == second )
		return Compare( firstPage, secondPage );
	const MaterialPasses &firstPasses = ReplayMaterialPasses( *BackingMaterial( first ) );
	const MaterialPasses &secondPasses = ReplayMaterialPasses( *BackingMaterial( second ) );
	const MaterialSnapshotSet *a = firstPasses.variants.Count() ? &firstPasses.variants[0] : nullptr;
	const MaterialSnapshotSet *b = secondPasses.variants.Count() ? &secondPasses.variants[0] : nullptr;
	const int count = a ? a->snapshots.Count() : 0;
	if ( int order = Compare( b ? b->snapshots.Count() : 0, count ) )
		return order;
	const int formatOrder = Compare( firstPasses.vertexFormat, secondPasses.vertexFormat );
	if ( count > 1 && formatOrder )
		return formatOrder;
	for ( int i = 0; i < count; ++i )
	{
		if ( a->snapshots[i] != b->snapshots[i] )
		{
			if ( int order = g_pShaderAPI->CompareSnapshots( a->snapshots[i], b->snapshots[i] ) )
				return order;
		}
	}
	if ( formatOrder )
		return formatOrder;
	bool hasA, hasB;
	auto *baseA = first->FindVar( "$basetexture", &hasA, false );
	auto *baseB = second->FindVar( "$basetexture", &hasB, false );
	hasA = hasA && baseA->GetType() == MATERIAL_VAR_TYPE_TEXTURE;
	hasB = hasB && baseB->GetType() == MATERIAL_VAR_TYPE_TEXTURE;
	if ( hasA != hasB )
		return Compare( hasB, hasA );
	if ( hasA )
	{
		if ( int order = V_stricmp( baseA->GetTextureValue()->GetName(), baseB->GetTextureValue()->GetName() ) )
			return order;
	}
	if ( int order = Compare( firstPage, secondPage ) )
		return order;
	return Compare( reinterpret_cast<uintptr_t>( first ), reinterpret_cast<uintptr_t>( second ) );
}

int CMatRenderContext::SelectionMode( bool enabled )
{
	return g_pShaderAPI->SelectionMode( enabled );
}

void CMatRenderContext::SelectionBuffer( unsigned int *buffer, int size )
{
	g_pShaderAPI->SelectionBuffer( buffer, size );
}

void CMatRenderContext::ClearSelectionNames()
{
	g_pShaderAPI->ClearSelectionNames();
}

void CMatRenderContext::LoadSelectionName( int name )
{
	g_pShaderAPI->LoadSelectionName( name );
}

void CMatRenderContext::PushSelectionName( int name )
{
	g_pShaderAPI->PushSelectionName( name );
}

void CMatRenderContext::PopSelectionName()
{
	g_pShaderAPI->PopSelectionName();
}

OcclusionQueryObjectHandle_t CMatRenderContext::CreateOcclusionQueryObject()
{
	auto *query = new ContextQuery;
	for ( auto &handle : query->m_Handles )
	{
		handle = g_pShaderAPI->CreateOcclusionQueryObject();
		if ( !handle )
		{
			delete query;
			return INVALID_OCCLUSION_QUERY_OBJECT_HANDLE;
		}
	}
	return reinterpret_cast<OcclusionQueryObjectHandle_t>( query );
}

void CMatRenderContext::DestroyOcclusionQueryObject( OcclusionQueryObjectHandle_t handle )
{
	delete reinterpret_cast<ContextQuery *>( handle );
}

void CMatRenderContext::BeginOcclusionQueryDrawing( OcclusionQueryObjectHandle_t handle )
{
	if ( auto *query = reinterpret_cast<ContextQuery *>( handle ) )
	{
		Flush();
		const unsigned slot = query->m_Next;
		// Preserve outstanding results if the GPU is far enough behind that the ring wraps.
		if ( !query->Poll( slot ) )
			query->Poll( slot, true );
		query->m_Pending &= ~( 1u << slot );
		g_pShaderAPI->BeginOcclusionQueryDrawing( query->m_Handles[slot] );
	}
}

void CMatRenderContext::EndOcclusionQueryDrawing( OcclusionQueryObjectHandle_t handle )
{
	if ( auto *query = reinterpret_cast<ContextQuery *>( handle ) )
	{
		Flush();
		const unsigned slot = query->m_Next;
		g_pShaderAPI->EndOcclusionQueryDrawing( query->m_Handles[slot] );
		query->m_Pending |= 1u << slot;
		query->m_Next = ( slot + 1 ) % ContextQuery::kSlots;
	}
}

int CMatRenderContext::OcclusionQuery_GetNumPixelsRendered( OcclusionQueryObjectHandle_t handle )
{
	auto *query = reinterpret_cast<ContextQuery *>( handle );
	if ( !query )
		return OCCLUSION_QUERY_RESULT_ERROR;
	for ( unsigned i = 0; query->m_Pending && i < ContextQuery::kSlots; ++i )
		query->Poll( ( query->m_Next + i ) % ContextQuery::kSlots );
	return query->m_LastResult;
}

int ContextAccess::CachedOcclusionQueryResult( OcclusionQueryObjectHandle_t handle )
{
	const auto *query = reinterpret_cast<const ContextQuery *>( handle );
	return query ? static_cast<int>( query->m_LastResult ) : OCCLUSION_QUERY_RESULT_ERROR;
}

void CMatRenderContext::ResetOcclusionQueryObject( OcclusionQueryObjectHandle_t handle )
{
	if ( auto *query = reinterpret_cast<ContextQuery *>( handle ) )
	{
		query->m_Pending = 0;
		query->m_LastResult = OCCLUSION_QUERY_RESULT_PENDING;
	}
}

void CMatRenderContext::PushDeformation( const DeformationBase_t *deformation )
{
	g_pShaderAPI->PushDeformation( deformation );
}

void CMatRenderContext::PopDeformation()
{
	g_pShaderAPI->PopDeformation();
}

int CMatRenderContext::GetNumActiveDeformations() const
{
	return g_pShaderAPI->GetNumActiveDeformations();
}

// DX12 advertises no GPU morph accumulation. Flex vertex streams remain supported by IMesh.
IMorph *CMatRenderContext::CreateMorph( MorphFormat_t, const char * ) { return nullptr; }
void CMatRenderContext::DestroyMorph( IMorph * ) {}
void CMatRenderContext::BindMorph( IMorph * ) {}
void CMatRenderContext::BeginMorphAccumulation() {}
void CMatRenderContext::EndMorphAccumulation() {}
void CMatRenderContext::AccumulateMorph( IMorph *, int, const MorphWeight_t * ) {}
bool CMatRenderContext::GetMorphAccumulatorTexCoord( Vector2D *, IMorph *, int ) { return false; }

void CMatRenderContext::SetFlexWeights( int first, int count, const MorphWeight_t *weights )
{
	g_pShaderAPI->SetFlexWeights( first, count, weights );
}

void CMatRenderContext::EnableColorCorrection( bool enabled )
{
	m_State->m_Logical.m_ColorCorrectionEnabled = enabled;
	ColorCorrectionInterface().EnableColorCorrection( enabled );
}

ColorCorrectionHandle_t CMatRenderContext::AddLookup( const char *name )
{
	return ColorCorrectionInterface().AddLookup( name );
}

bool CMatRenderContext::RemoveLookup( ColorCorrectionHandle_t handle )
{
	return ColorCorrectionInterface().RemoveLookup( handle );
}

void CMatRenderContext::LockLookup( ColorCorrectionHandle_t handle )
{
	ColorCorrectionInterface().LockLookup( handle );
}

void CMatRenderContext::LoadLookup( ColorCorrectionHandle_t handle, const char *name )
{
	ColorCorrectionInterface().LoadLookup( handle, name );
}

void CMatRenderContext::UnlockLookup( ColorCorrectionHandle_t handle )
{
	ColorCorrectionInterface().UnlockLookup( handle );
}

void CMatRenderContext::SetLookupWeight( ColorCorrectionHandle_t handle, float weight )
{
	ColorCorrectionInterface().SetLookupWeight( handle, weight );
}

void CMatRenderContext::ResetLookupWeights()
{
	ColorCorrectionInterface().ResetLookupWeights();
}

void CMatRenderContext::SetResetable( ColorCorrectionHandle_t handle, bool resettable )
{
	ColorCorrectionInterface().SetResetable( handle, resettable );
}

void CMatRenderContext::SetNonInteractivePacifierTexture( ITexture *texture, float x, float y, float size )
{
	ContextState &state = m_State->m_Logical;
	ReplaceTextureReference( state.m_Pacifier, texture );
	state.m_PacifierRect.Init( x, y, size );
}

void CMatRenderContext::SetNonInteractiveTempFullscreenBuffer( ITexture *texture, MaterialNonInteractiveMode_t mode )
{
	if ( mode != MATERIAL_NON_INTERACTIVE_MODE_NONE )
		ReplaceTextureReference( m_State->m_Logical.m_NonInteractiveTargets[mode], texture );
}

void CMatRenderContext::EnableNonInteractiveMode( MaterialNonInteractiveMode_t mode )
{
	ContextState &state = m_State->m_Logical;
	state.m_NonInteractiveMode = mode;
	if ( mode == MATERIAL_NON_INTERACTIVE_MODE_NONE )
	{
		g_pShaderDevice->EnableNonInteractiveMode( mode );
		return;
	}
	ShaderNonInteractiveInfo_t info{};
	info.m_hTempFullscreenTexture = TextureHandle( state.m_NonInteractiveTargets[mode] );
	info.m_flNormalizedX = state.m_PacifierRect.x;
	info.m_flNormalizedY = state.m_PacifierRect.y;
	info.m_flNormalizedSize = state.m_PacifierRect.z;
	if ( ITexture *pacifier = state.m_Pacifier )
	{
		info.m_nPacifierCount = Min( pacifier->GetNumAnimationFrames(),
		                            static_cast<int>( ARRAYSIZE( info.m_pPacifierTextures ) ) );
		for ( int frame = 0; frame < info.m_nPacifierCount; ++frame )
			info.m_pPacifierTextures[frame] = TextureHandle( pacifier, frame );
	}
	g_pShaderDevice->EnableNonInteractiveMode( mode, &info );
}

void CMatRenderContext::RefreshFrontBufferNonInteractive()
{
	g_pShaderDevice->RefreshFrontBufferNonInteractive();
}

ICallQueue *CMatRenderContext::GetCallQueue()
{
	return nullptr; // Only a producer context exposes a call queue.
}

void *CMatRenderContext::LockRenderData( int size )
{
	return m_State->m_RenderData.Lock( size );
}

void CMatRenderContext::UnlockRenderData( void *data )
{
	Assert( data && IsRenderData( data ) );
	(void)data;
	ReleaseRenderData();
}

void CMatRenderContext::AddRefRenderData()
{
	m_State->m_RenderData.AddRef();
}

void CMatRenderContext::ReleaseRenderData()
{
	m_State->m_RenderData.Release();
}

bool CMatRenderContext::IsRenderData( const void *data ) const
{
	return m_State->m_RenderData.Contains( data );
}

void CMatRenderContext::AsyncCreateTextureFromRenderTarget( ITexture *source, const char *name, ImageFormat format,
                                                          bool genMips, int flags,
                                                          IAsyncTextureOperationReceiver *receiver, void *args )
{
	// Mode 0 is already on the main thread. The queue's synchronous prefix join supplies this same readback.
	Assert( ThreadInMainThread() );
	ITexture *result = nullptr;
	if ( source && source->IsRenderTarget() && format >= 0 && format < NUM_IMAGE_FORMATS &&
	     ( !genMips || format < IMAGE_FORMAT_R8 ) )
	{
		const int width = source->GetActualWidth(), height = source->GetActualHeight();
		const int bytes = ShaderUtil()->GetMemRequired( width, height, 1, format, genMips );
		if ( bytes > 0 && !ShaderUtil()->ImageFormatInfo( format ).m_IsCompressed )
		{
			CUtlMemory<unsigned char> output( 0, bytes );
			int mips = 1;
			PushRenderTargetAndViewport( source );
			if ( genMips )
			{
				const int rgbaBytes = ImageLoader::GetMemRequired( width, height, 1, IMAGE_FORMAT_RGBA8888, false );
				CUtlMemory<unsigned char> rgba( 0, rgbaBytes );
				ReadPixels( 0, 0, width, height, rgba.Base(), IMAGE_FORMAT_RGBA8888 );
				mips = ImageLoader::GetNumMipMapLevels( width, height, 1 );
				ImageLoader::GenerateMipmapLevels( rgba.Base(), output.Base(), width, height, 1, format,
				                                  1.0f, 1.0f, mips );
			}
			else
				ReadPixels( 0, 0, width, height, output.Base(), format );
			PopRenderTargetAndViewport();
			result = MaterialSystem().CreateNamedTextureFromBitsEx( name, TEXTURE_GROUP_OTHER, width, height, mips,
			                                                       format, bytes, output.Base(), flags );
		}
	}
	receiver->OnAsyncCreateComplete( result ? result : &ErrorTexture(), args );
	ReleaseTexture( result );
}

void CMatRenderContext::BeginPIXEvent( unsigned long color, const char *name )
{
	g_pShaderAPI->BeginPIXEvent( color, name );
}

void CMatRenderContext::EndPIXEvent()
{
	g_pShaderAPI->EndPIXEvent();
}

void CMatRenderContext::SetPIXMarker( unsigned long color, const char *name )
{
	g_pShaderAPI->SetPIXMarker( color, name );
}

void CMatRenderContext::SyncToken( const char *token )
{
	g_pShaderAPI->SyncToken( token );
}

void CMatRenderContext::PrintfVA( char *format, va_list args )
{
	g_pShaderAPI->PrintfVA( format, args );
}

void CMatRenderContext::Printf( const char *format, ... )
{
	va_list args;
	va_start( args, format );
	PrintfVA( const_cast<char *>( format ), args );
	va_end( args );
}

float CMatRenderContext::Knob( char *name, float *value )
{
	return g_pShaderAPI->Knob( name, value );
}
} // namespace materialsystem_mod
