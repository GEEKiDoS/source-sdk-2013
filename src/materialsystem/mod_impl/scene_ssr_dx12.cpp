// Record the opaque SSR sequence in the material context, including forward and RR publication.
#include "scene_effects_dx12.h"
#include <cmath>
#include <cstring>

namespace materialsystem_mod
{
namespace
{
// The b0/space1 layout shared by the SSR shaders.
struct alignas( 16 ) SSRConstants
{
	float worldToClip[16], clipToWorld[16], prevWorldToClip[16];
	float eye[4], forward[4], viewport[4], sizes[4], trace[4];
	uint32 control[4], mip[4];
	float limits[4], temporal[4];
	uint32 resolve[4];
	float ambient[4];
};
static_assert( sizeof( SSRConstants ) == 368 );

struct SSRProfile
{
	bool half;
	uint32 samples, refinements, taps;
};
constexpr SSRProfile kProfiles[] = { { true, 24, 3, 4 }, { true, 48, 4, 6 }, { false, 96, 5, 8 } };

class CGpuEvent
{
public:
	explicit CGpuEvent( const char *name ) { g_pShaderAPI->BeginPIXEvent( 0, name ); }
	~CGpuEvent() { g_pShaderAPI->EndPIXEvent(); }
};
} // namespace

bool CSceneEffectTarget::Resize( int width, int height, ImageFormat format, uint32 flags, const char *name )
{
	// Scene-private ITextures are never named or touched by the producer. Replace their backing only at a
	// shape change; shaderapidx12 retires the old generation after the recording fence.
	auto &state = TextureAccess::Data( m_Texture );
	if ( !state.m_Handles.IsEmpty() && state.m_Actual.width == width && state.m_Actual.height == height )
		return true;
	Release();
	const TextureExtent size{ width, height, 1 };
	const int mips = flags & RenderTargetDescDX12::FullMipChain ? TextureMipCount( size ) : 1;
	const auto handle = TextureBackend().CreateMaterialRenderTarget( width, height, format, mips, 0,
		( flags & RenderTargetDescDX12::AllowUAV ) != 0, name, TEXTURE_GROUP_RENDER_TARGET );
	if ( !handle )
		return false;
	state.m_Handles.AddToTail( handle );
	state.m_Actual = state.m_Mapping = size;
	state.m_Format = state.m_SourceFormat = format;
	state.m_Mips = state.m_AuthoredMips = mips;
	state.m_Flags = TEXTUREFLAGS_RENDERTARGET | TEXTUREFLAGS_NODEPTHBUFFER | ( mips == 1 ? TEXTUREFLAGS_NOMIP : 0 );
	if ( state.m_Name.IsEmpty() )
	{
		state.m_Name = name;
		state.m_Group = TEXTURE_GROUP_RENDER_TARGET;
	}
	return true;
}

void CSceneSSR::LoadShaders()
{
	static constexpr struct { const char *name; int combo; } shaders[PassCount] = {
		{ "ssr_depth_cs51", 0 }, { "ssr_reduce_color_cs51", 0 }, { "ssr_trace_cs51", 0 },
		{ "ssr_trace_cs51", 1 }, { "ssr_trace_cs51", 2 }, { "ssr_resolve_cs51", 0 },
		{ "ssr_rr_expand_cs51", 0 }, { "ssr_composite_cs51", 0 },
	};
	for ( int i = 0; i < PassCount; ++i )
		m_Shaders[i] = TextureBackend().LoadComputeShader( shaders[i].name, shaders[i].combo, 0 );
}

void CSceneSSR::ReleaseTargets()
{
	m_Scene.Release();
	m_Trace.Release();
	m_Ray.Release();
	m_Resolve.Release();
	m_ResolveAux.Release();
	for ( int i = 0; i < 2; ++i )
	{
		m_Depth[i].Release();
		m_History[i].Release();
		m_HistoryAux[i].Release();
	}
	m_Next = 0;
	m_PreviousFrame = ~0ull;
}

void CSceneSSR::Release()
{
	ReleaseTargets();
	for ( auto *&shader : m_Shaders )
	{
		if ( shader )
			shader->Release();
		shader = nullptr;
	}
}

void CSceneSSR::BeginFrame()
{
	constexpr uint32 kIdleFrames = 120;
	if ( m_IdleFrames < kIdleFrames && ++m_IdleFrames == kIdleFrames )
		ReleaseTargets();
}

void CSceneSSR::BeginWater( ITexture *opaqueColor )
{
	auto &backend = TextureBackend();
	shaderapidx12::SSRSceneViewDX12 view;
	const auto color = TextureHandle( opaqueColor );
	ShaderAPITextureHandle_t depth = 0;
	uint32 refinements = 0;
	if ( color != INVALID_SHADERAPI_TEXTURE_HANDLE && m_Shaders[Depth] && backend.SnapshotSSR( view ) &&
	    view.settings.forwardSteps )
	{
		CGpuEvent event( "Water SSR depth" );
		const auto &rect = view.rect;
		// The opaque pass will overwrite this frame's depth after water, not last frame's history.
		const int current = view.raw ? 0 : m_Next;
		auto &target = m_Depth[current];
		if ( target.Resize( rect.width, rect.height, IMAGE_FORMAT_R32F, RenderTargetDescDX12::AllowUAV,
		         current == 0 ? "DX12_SSRDepth0" : "DX12_SSRDepth1" ) )
		{
			const auto &camera = view.camera;
			SSRConstants c{};
			memcpy( c.clipToWorld, camera.clipToWorld, sizeof( c.clipToWorld ) );
			memcpy( c.eye, camera.eyeLength, 3 * sizeof( float ) );
			memcpy( c.forward, camera.forwardThickness, 3 * sizeof( float ) );
			memcpy( c.viewport, camera.viewport, sizeof( c.viewport ) );
			c.limits[0] = camera.depth[0];
			const shaderapidx12::ResolvedComputeViewDX12 srvs[] = { backend.ResolveSceneComputeViews().depth };
			shaderapidx12::ResolvedComputeViewDX12 uavs[1];
			if ( backend.ResolveComputeTexture( target.Handle(), 0, 1, false, true, uavs[0] ) &&
			    backend.ReserveMaterialComputeDispatch( sizeof( c ) ) )
			{
				backend.PrepareComputeRecorder( 1, 2 );
				if ( backend.ExecuteDispatch( m_Shaders[Depth], { srvs, uavs, 1, 1 }, { &c, sizeof( c ) },
				         { uint32( rect.width + 7 ) / 8, uint32( rect.height + 7 ) / 8, 1 } ) )
				{
					depth = target.Handle();
					refinements = kProfiles[MIN( view.settings.quality, 2u )].refinements;
				}
			}
		}
	}
	backend.SetWaterSSR( true, color, depth, refinements );
}

void CSceneSSR::Draw( const ForwardInputsDX12 &ao )
{
	using shaderapidx12::ResolvedComputeViewDX12;
	shaderapidx12::SSRSceneViewDX12 view;
	auto &backend = TextureBackend();
	const uint64 previousFrame = m_PreviousFrame;
	m_PreviousFrame = ~0ull;
	if ( !backend.SnapshotSSR( view ) )
		return;
	CGpuEvent ssrEvent( "SSR" );
	const auto &rect = view.rect;
	const auto &camera = view.camera;
	const auto &settings = view.settings;
	const auto &profile = kProfiles[MIN( settings.quality, 2u )];
	const int w = rect.width, h = rect.height;
	const int profileWidth = !view.raw && profile.half ? ( w + 1 ) / 2 : w;
	const int profileHeight = !view.raw && profile.half ? ( h + 1 ) / 2 : h;
	const float scale = clamp( settings.resolutionScale, 0.25f, 1.f );
	const int traceWidth = static_cast<int>( ceilf( profileWidth * scale ) );
	const int traceHeight = static_cast<int>( ceilf( profileHeight * scale ) );
	const int resolveWidth = static_cast<int>( ceilf( w * scale ) );
	const int resolveHeight = static_cast<int>( ceilf( h * scale ) );
	const bool sparse = view.raw && ( traceWidth != w || traceHeight != h );
	const int current = view.raw ? 0 : m_Next, previous = current ^ 1;
	const auto previousDepth = m_Depth[previous].Handle(), previousHistory = m_History[previous].Handle();
	const auto previousAux = m_HistoryAux[previous].Handle();
	const auto oldTrace = m_Trace.Handle(), oldResolve = m_Resolve.Handle();
	constexpr uint32 uav = RenderTargetDescDX12::AllowUAV;
	constexpr auto color = IMAGE_FORMAT_RGBA16161616F;
	if ( !m_Scene.Resize( w, h, color, uav | RenderTargetDescDX12::FullMipChain, "DX12_SSRScene" ) ||
		!m_Depth[0].Resize( w, h, IMAGE_FORMAT_R32F, uav, "DX12_SSRDepth0" ) ||
		!m_Trace.Resize( traceWidth, traceHeight, color, uav, "DX12_SSRTrace" ) ||
		( ( !view.raw || sparse ) &&
			!m_Ray.Resize( traceWidth, traceHeight, IMAGE_FORMAT_RGBA32323232F, uav, "DX12_SSRRay" ) ) ||
		( !view.raw && ( !m_Depth[1].Resize( w, h, IMAGE_FORMAT_R32F, uav, "DX12_SSRDepth1" ) ||
			!m_Resolve.Resize( resolveWidth, resolveHeight, color, uav, "DX12_SSRResolve" ) ||
			!m_ResolveAux.Resize( resolveWidth, resolveHeight, color, uav, "DX12_SSRResolveAux" ) ||
			!m_History[0].Resize( w, h, color, uav, "DX12_SSRHistory0" ) ||
			!m_History[1].Resize( w, h, color, uav, "DX12_SSRHistory1" ) ||
			!m_HistoryAux[0].Resize( w, h, color, uav, "DX12_SSRHistoryAux0" ) ||
			!m_HistoryAux[1].Resize( w, h, color, uav, "DX12_SSRHistoryAux1" ) ) ) )
		return;
	m_IdleFrames = 0;

	const bool history = !view.raw && previousFrame != ~0ull && previousFrame + 1 == view.frame &&
		m_PreviousRect.x == rect.x && m_PreviousRect.y == rect.y && m_PreviousRect.width == w &&
		m_PreviousRect.height == h && previousDepth == m_Depth[previous].Handle() &&
		previousHistory == m_History[previous].Handle() && previousAux == m_HistoryAux[previous].Handle() &&
		oldTrace == m_Trace.Handle() && oldResolve == m_Resolve.Handle();
	const auto scene = backend.ResolveSceneComputeViews();
	const uint32 mips = m_Scene.Mips();
	const bool ambient = ao.ambientOcclusion && ao.width > 0 && ao.height > 0 &&
		ao.ambientOcclusion->GetActualWidth() >= ao.width && ao.ambientOcclusion->GetActualHeight() >= ao.height;
	SSRConstants c{};
	memcpy( c.worldToClip, camera.worldToClip, sizeof( c.worldToClip ) );
	memcpy( c.clipToWorld, camera.clipToWorld, sizeof( c.clipToWorld ) );
	memcpy( c.prevWorldToClip, history ? m_PreviousWorldToClip : camera.worldToClip, sizeof( c.prevWorldToClip ) );
	memcpy( c.eye, camera.eyeLength, 3 * sizeof( float ) );
	memcpy( c.forward, camera.forwardThickness, 3 * sizeof( float ) );
	c.forward[3] = view.fixtureMargin;
	memcpy( c.viewport, camera.viewport, sizeof( c.viewport ) );
	c.sizes[0] = static_cast<float>( w );
	c.sizes[1] = static_cast<float>( h );
	c.sizes[2] = static_cast<float>( traceWidth );
	c.sizes[3] = static_cast<float>( traceHeight );
	c.trace[0] = settings.maxDistance;
	c.trace[1] = settings.thickness;
	c.trace[2] = 3.f; // Neighbour disk radius in trace texels at roughness 1.
	c.trace[3] = 0.5f; // Skip geometry within one half unit of the ray origin.
	c.control[0] = profile.samples;
	c.control[1] = profile.refinements;
	c.control[2] = mips;
	c.control[3] = static_cast<uint32>( view.frame );
	c.limits[0] = camera.depth[0];
	c.limits[1] = 0.25f;
	c.limits[2] = 8.f;
	c.limits[3] = view.debug ? 1.f : 0.f;
	c.temporal[0] = history ? 1.f : 0.f;
	c.temporal[1] = 32.f; // Maximum accumulation for rough lobes.
	c.temporal[2] = static_cast<float>( scene.width );
	c.temporal[3] = static_cast<float>( scene.height );
	c.resolve[0] = profile.taps;
	c.resolve[1] = view.motion ? 1u : 0u;
	c.resolve[2] = scale < 1.f ? 1u : 0u;
	memcpy( &c.resolve[3], &scale, sizeof( scale ) );
	if ( ambient )
	{
		c.ambient[0] = static_cast<float>( ao.width ) / ( c.sizes[0] * ao.ambientOcclusion->GetActualWidth() );
		c.ambient[1] = static_cast<float>( ao.height ) / ( c.sizes[1] * ao.ambientOcclusion->GetActualHeight() );
		c.ambient[2] = ao.packed ? 1.5f : 1.f;
		c.ambient[3] = 1.f;
	}

	bool resolved = true;
	const auto lower = [&]( ShaderAPITextureHandle_t handle, uint32 first, uint32 count, bool writable )
	{
		ResolvedComputeViewDX12 out;
		resolved &= backend.ResolveComputeTexture( handle, first, count, false, writable, out );
		return out;
	};
	const auto read = [&]( CSceneEffectTarget &target, uint32 first = 0, uint32 count = 1 )
	{
		return lower( TextureHandle( target.Texture() ), first, count, false );
	};
	const auto write = [&]( CSceneEffectTarget &target, uint32 mip = 0 )
	{
		return lower( TextureHandle( target.Texture() ), mip, 1, true );
	};
	const auto dispatch = [&]( Pass pass, const auto &srvs, const auto &uavs, int width, int height )
	{
		if ( !resolved || !m_Shaders[pass] || !backend.ReserveMaterialComputeDispatch( sizeof( c ) ) )
			return false;
		uint32 barriers = 0;
		for ( const auto &srv : srvs )
			barriers += srv.resource ? srv.arrayCount * srv.mipCount : 0;
		for ( const auto &out : uavs )
			barriers += out.arrayCount * out.mipCount;
		backend.PrepareComputeRecorder( 1, barriers );
		return backend.ExecuteDispatch( m_Shaders[pass], { srvs, uavs, ARRAYSIZE( srvs ), ARRAYSIZE( uavs ) },
			{ &c, sizeof( c ) }, { uint32( width + 7 ) / 8, uint32( height + 7 ) / 8, 1 } );
	};
	{
		CGpuEvent capture( "SSR capture" );
		if ( !backend.CaptureSSRColor( m_Scene.Handle(), rect ) )
			return;
		const ResolvedComputeViewDX12 srvs[] = { scene.depth }, uavs[] = { write( m_Depth[current] ) };
		if ( !dispatch( Depth, srvs, uavs, w, h ) )
			return;
	}
	if ( !view.raw || settings.forwardSteps )
	{
		CGpuEvent reduce( "SSR color mips" );
		for ( uint32 mip = 1; mip < mips; ++mip )
		{
			c.mip[0] = mip - 1;
			c.mip[1] = mip;
			c.mip[2] = MAX( 1, w >> ( mip - 1 ) );
			c.mip[3] = MAX( 1, h >> ( mip - 1 ) );
			const ResolvedComputeViewDX12 srvs[] = { read( m_Scene, mip - 1 ) }, uavs[] = { write( m_Scene, mip ) };
			if ( !dispatch( Reduce, srvs, uavs, MAX( 1, w >> mip ), MAX( 1, h >> mip ) ) )
				return;
		}
		memset( c.mip, 0, sizeof( c.mip ) );
	}
	const bool denseRaw = view.raw && !sparse;
	{
		CGpuEvent trace( "SSR trace" );
		const ResolvedComputeViewDX12 srvs[] = { read( m_Depth[current] ), read( m_Scene, 0, view.raw ? 1 : mips ),
			scene.normal, scene.specular, scene.stencil, scene.response, scene.depth,
			ambient ? lower( TextureHandle( ao.ambientOcclusion ), 0, 1, false ) : ResolvedComputeViewDX12{},
			denseRaw ? scene.environment : ResolvedComputeViewDX12{},
			denseRaw ? scene.directSpecular : ResolvedComputeViewDX12{},
			denseRaw ? scene.specularDistance : ResolvedComputeViewDX12{} };
		const ResolvedComputeViewDX12 uavs[] = { write( m_Trace ),
			denseRaw ? ResolvedComputeViewDX12{} : write( m_Ray ) };
		if ( !dispatch( denseRaw ? RawTrace : sparse ? SparseTrace : Trace, srvs, uavs, traceWidth, traceHeight ) )
			return;
	}
	if ( !denseRaw )
	{
		CGpuEvent resolve( "SSR resolve" );
		const ResolvedComputeViewDX12 srvs[] = { read( m_Trace ), read( m_Ray ), scene.normal, scene.specular,
			scene.stencil, scene.response, scene.depth, scene.environment, scene.directSpecular, scene.specularDistance };
		const ResolvedComputeViewDX12 uavs[] = { write( sparse ? m_Scene : m_Resolve ),
			sparse ? ResolvedComputeViewDX12{} : write( m_ResolveAux ) };
		if ( !dispatch( sparse ? Expand : Resolve, srvs, uavs, sparse ? w : resolveWidth, sparse ? h : resolveHeight ) )
			return;
	}
	if ( !view.raw )
	{
		CGpuEvent composite( "SSR composite" );
		const ResolvedComputeViewDX12 srvs[] = { read( m_Resolve ), read( m_ResolveAux ), scene.normal,
			scene.specular, scene.stencil, scene.environment, scene.response, scene.depth, scene.directSpecular,
			read( m_History[previous] ), read( m_HistoryAux[previous] ), read( m_Depth[previous] ),
			view.motion ? lower( view.motion, 0, 1, false ) : ResolvedComputeViewDX12{} };
		// Trace was the last reader of mip 0. Its storage now holds the signed delta; forward reads mips 1+ only.
		const ResolvedComputeViewDX12 uavs[] = { write( m_Scene ), write( m_History[current] ),
			write( m_HistoryAux[current] ) };
		if ( !dispatch( Composite, srvs, uavs, w, h ) )
			return;
	}
	const auto delta = denseRaw ? m_Trace.Handle() : m_Scene.Handle();
	if ( !backend.CompositeSSRColor( delta, rect, view.debug ) )
		return;
	backend.PublishSSR( m_Scene.Handle(), mips, m_Depth[current].Handle(), view.raw ? delta : 0, profile.refinements );
	m_Next = previous;
	if ( !view.raw )
	{
		m_PreviousFrame = view.frame;
		m_PreviousRect = rect;
		memcpy( m_PreviousWorldToClip, camera.worldToClip, sizeof( m_PreviousWorldToClip ) );
	}
}
} // namespace materialsystem_mod
