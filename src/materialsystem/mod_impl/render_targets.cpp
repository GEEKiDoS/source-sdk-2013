// Allocate and restore named render targets in caller order.

#include "texture_internal.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/materialsystem_config.h"
#include "shaderapi/ishaderapi.h"
#include "../shaderapidx12/matsys_backend_dx12.h"
#include "tier1/convar.h"

namespace materialsystem_mod
{
namespace
{
// Main owns allocation phase and framebuffer overrides; external standards are retained at quiescence.
int s_FrameWidth, s_FrameHeight;
bool s_Allocating;
CTexture *s_FullScreen;
ITexture *s_FrameCopy[2]{};
ITexture *s_FullFrameDepth;

bool IsDepthFormat( ImageFormat format )
{
	return format >= IMAGE_FORMAT_NV_DST16 && format <= IMAGE_FORMAT_ATI_DST24;
}

int Fit( int size, int limit )
{
	while ( size > limit && size > 1 )
		size >>= 1;
	return size;
}

int PowerOfTwo( int size, bool roundUp )
{
	int power = 1;
	while ( power <= size / 2 )
		power <<= 1;
	return roundUp && power < size ? power << 1 : power;
}

TextureExtent TargetMappingSize( const TargetRequest &request )
{
	int w = request.width, h = request.height;
	int fw, fh;
	MaterialSystem().GetRenderTargetFrameBufferDimensions( fw, fh );
	fw = Max( 1, fw );
	fh = Max( 1, fh );
	switch ( request.size )
	{
	case RT_SIZE_PICMIP:
	{
		const auto size = MipExtent( { w, h, 1 }, clamp( static_cast<int>( g_config.skipMipLevels ), 0, 15 ) );
		w = size.width;
		h = size.height;
	}
		[[fallthrough]];
	case RT_SIZE_DEFAULT:
		w = Fit( w, fw );
		h = Fit( h, fh );
		break;
	case RT_SIZE_HDR:
		w = Max( 1, fw / 4 );
		h = Max( 1, fh / 4 );
		break;
	case RT_SIZE_OFFSCREEN:
		while ( w > fw || h > fh )
		{
			w = Max( 1, w >> 1 );
			h = Max( 1, h >> 1 );
		}
		break;
	case RT_SIZE_FULL_FRAME_BUFFER:
	case RT_SIZE_FULL_FRAME_BUFFER_ROUNDED_UP:
		if ( HardwareCaps().SupportsNonPow2Textures() )
		{
			w = fw;
			h = fh;
		}
		else
		{
			const bool roundUp = request.size == RT_SIZE_FULL_FRAME_BUFFER_ROUNDED_UP;
			w = PowerOfTwo( fw, roundUp );
			h = PowerOfTwo( fh, roundUp );
		}
		break;
	case RT_SIZE_REPLAY_SCREENSHOT:
	{
		const ConVarRef resolution( "replay_screenshotresolution", true );
		const int width = resolution.IsValid() && resolution.GetInt() > 0 ? 1024 : 512;
		const int height = fw * 9 == fh * 16 ? width * 9 / 16 :
		    fw * 10 == fh * 16               ? width * 10 / 16 :
		                                       width * 3 / 4;
		w = PowerOfTwo( Min( width, fw ), true );
		h = PowerOfTwo( height, true );
		break;
	}
	case RT_SIZE_NO_CHANGE:
	case RT_SIZE_LITERAL:
	case RT_SIZE_LITERAL_PICMIP:
		break;
	}
	return { w, h, 1 };
}

void CacheTarget( ITexture *&cached, const char *name )
{
	auto *texture = FindTextureObject( name );
	ITexture *next = texture && texture->IsRenderTarget() ? texture : nullptr;
	if ( next == cached )
		return;
	RetainTexture( next );
	ReleaseTexture( cached );
	cached = next;
}

bool RecreateTarget( CTexture &texture )
{
	auto &state = TextureAccess::Data( texture );
	// The transaction drains every queued use before changing this texture's backing generation.
	++state.m_Revision;
	const bool reserve = !( state.m_Target.targetFlags & CREATERENDERTARGETFLAGS_TEMP );
	state.m_LoadFailed = !AllocateTargetStorage( texture, reserve );
	return !state.m_LoadFailed;
}

ITexture *CreateTarget( const char *name, const TargetRequest &request, bool addRef )
{
	auto *texture = name ? FindTextureObject( name ) : nullptr;
	if ( !texture )
		texture = &NewTextureObject( name, TEXTURE_GROUP_RENDER_TARGET, "render_target" );
	auto &state = TextureAccess::Data( *texture );
	if ( state.m_Source != TextureState::Source::Target )
	{
		// A previously queried name can be a failed VTF. Keep that ITexture, but put its new target
		// descriptor at this position in the target allocation order, not its first lookup position.
		auto &objects = TextureObjects();
		objects.FindAndRemove( texture );
		objects.AddToTail( texture );
		if ( state.m_Regenerator )
		{
			state.m_Regenerator->Release();
			state.m_Regenerator = nullptr;
		}
		state.m_SourceBits.Purge();
		state.m_Resources.Purge();
		state.m_ResourceBytes.Purge();
		state.m_LowRGB.Purge();
		state.m_LowWidth = state.m_LowHeight = 0;
		state.m_Source = TextureState::Source::Target;
		state.m_Group = TEXTURE_GROUP_RENDER_TARGET;
	}
	state.m_Target = request;
	state.m_Flags = request.textureFlags | TEXTUREFLAGS_RENDERTARGET;
	state.m_ForcedError = state.m_Warned = false;
	const bool ready = g_pShaderAPI && g_pShaderAPI->CanDownloadTextures();
	if ( ready && !RecreateTarget( *texture ) )
		return nullptr;
	if ( addRef )
		texture->AddRef();
	return texture;
}

TargetRequest EngineTargetRequest( const char *name, TargetRequest request )
{
	// DOF writes the engine-owned frame copy in compute; glow clears it to transparent black.
	if ( name && !V_stricmp( name, "_rt_FullFrameFB" ) )
		request.gpuFlags = RenderTargetDescDX12::AllowUAV | RenderTargetDescDX12::ClearAlphaZero;
	return request;
}
} // namespace

bool AllocateTargetStorage( CTexture &texture, bool allocate )
{
	auto &state = TextureAccess::Data( texture );
	const TargetRequest &request = state.m_Target;
	ReleaseTextureStorage( state );
	state.m_Mapping = TargetMappingSize( request );
	if ( state.m_Mapping.width <= 0 || state.m_Mapping.height <= 0 )
	{
		WarnTexture( state, "invalid render-target dimensions" );
		return false;
	}
	state.m_MipBias = request.size == RT_SIZE_LITERAL_PICMIP ?
	    clamp( static_cast<int>( g_config.skipMipLevels ) - state.m_LODOverride, 0, 15 ) :
	    0;
	state.m_Actual = MipExtent( state.m_Mapping, state.m_MipBias );
	ImageFormat format = request.format;
	if ( ( request.targetFlags & CREATERENDERTARGETFLAGS_HDR ) && HardwareCaps().GetHDRType() == HDR_TYPE_FLOAT )
		format = IMAGE_FORMAT_RGBA16161616F;
	state.m_SourceFormat = request.format;
	state.m_DepthOnly = request.depth == MATERIAL_RT_DEPTH_ONLY || IsDepthFormat( format );
	if ( state.m_DepthOnly && !IsDepthFormat( format ) && format != IMAGE_FORMAT_R32F )
		format = g_pShaderAPI->GetShadowDepthTextureFormat();
	if ( !state.m_DepthOnly )
		format = g_pShaderAPI->GetNearestRenderTargetFormat( format );
	state.m_Format = format;

	int flags = TEXTURE_CREATE_RENDERTARGET;
	if ( ( request.targetFlags & CREATERENDERTARGETFLAGS_UNFILTERABLE_OK ) ||
	    ( request.textureFlags & TEXTUREFLAGS_POINTSAMPLE ) )
		flags |= TEXTURE_CREATE_UNFILTERABLE_OK;
	if ( request.textureFlags & TEXTUREFLAGS_SRGB )
		flags |= TEXTURE_CREATE_SRGB;
	if ( request.textureFlags & TEXTUREFLAGS_VERTEXTEXTURE )
		flags |= TEXTURE_CREATE_VERTEXTEXTURE;
	const bool autoMip = !state.m_DepthOnly && ( request.targetFlags & CREATERENDERTARGETFLAGS_AUTOMIPMAP );
	const bool fullChain = autoMip || ( !state.m_DepthOnly && ( request.gpuFlags & RenderTargetDescDX12::FullMipChain ) );
	state.m_Mips = state.m_AuthoredMips = fullChain ? TextureMipCount( state.m_Actual ) : 1;
	state.m_AuthoredFaces = 1;
	if ( autoMip )
		flags |= TEXTURE_CREATE_AUTOMIPMAP;
	if ( state.m_DepthOnly )
		flags |= TEXTURE_CREATE_DEPTHBUFFER;

	int screenWidth, screenHeight;
	MaterialSystem().GetBackBufferDimensions( screenWidth, screenHeight );
	const bool separate = request.depth == MATERIAL_RT_DEPTH_SEPARATE ||
	    ( request.depth == MATERIAL_RT_DEPTH_SHARED &&
	        ( ( !request.explicitRT && g_pShaderAPI->DoRenderTargetsNeedSeparateDepthBuffer() ) ||
	            state.m_Actual.width > screenWidth || state.m_Actual.height > screenHeight ) );
	state.m_Flags = request.textureFlags | TEXTUREFLAGS_RENDERTARGET | TextureAlphaFlags( format );
	if ( fullChain )
		state.m_Flags &= ~TEXTUREFLAGS_NOMIP;
	else
		state.m_Flags |= TEXTUREFLAGS_NOMIP;
	if ( state.m_DepthOnly || separate )
		state.m_Flags |= TEXTUREFLAGS_DEPTHRENDERTARGET;
	else if ( request.depth == MATERIAL_RT_DEPTH_NONE )
		state.m_Flags |= TEXTUREFLAGS_NODEPTHBUFFER;
	state.m_Frames = separate && !state.m_DepthOnly ? 2 : 1;
	if ( !allocate )
		return true;

	const auto size = state.m_Actual;
	const char *name = state.m_Name.Get(), *group = state.m_Group.Get();
	ShaderAPITextureHandle_t handle;
	if ( request.gpuFlags & RenderTargetDescDX12::MatchSceneSamples )
		flags |= shaderapidx12::kTextureCreateSceneSamples;
	if ( request.gpuFlags & RenderTargetDescDX12::SRGBWrite )
		flags |= shaderapidx12::kTextureCreateSRGBRenderTarget;
	if ( request.gpuFlags & RenderTargetDescDX12::ClearAlphaZero )
		flags |= shaderapidx12::kTextureCreateClearAlphaZero;
	if ( request.gpuFlags & RenderTargetDescDX12::ClearDepthZero )
		flags |= shaderapidx12::kTextureCreateClearDepthZero;
	if ( request.targetFlags & kRenderTargetClearWhiteDX12 )
		flags |= shaderapidx12::kTextureCreateClearWhite;
	if ( state.m_DepthOnly || request.explicitRT || request.gpuFlags )
		handle = TextureBackend().CreateMaterialRenderTarget( size.width, size.height, format, state.m_Mips, flags,
		    ( request.gpuFlags & RenderTargetDescDX12::AllowUAV ) != 0, name, group );
	else
	{
		// Legacy color targets still use the device's existing PostFX associations.
		handle = g_pShaderAPI->CreateTexture( size.width, size.height, 1, format, state.m_Mips, 1,
		    flags, name, group );
	}
	if ( !handle )
	{
		WarnTexture( state, "could not allocate render target" );
		return false;
	}
	state.m_Handles.AddToTail( handle );
	ReadNativeTextureExtent( state );
	state.m_DepthHandle = request.depth == MATERIAL_RT_DEPTH_NONE ? SHADER_RENDERTARGET_NONE :
	                                                                SHADER_RENDERTARGET_DEPTHBUFFER;
	if ( state.m_DepthOnly )
		state.m_DepthHandle = handle;
	else if ( separate )
	{
		char depthName[MAX_PATH];
		V_snprintf( depthName, sizeof( depthName ), "%s_ZBuffer", name );
		state.m_DepthHandle = TextureBackend().CreateMaterialRenderTarget( state.m_Actual.width, state.m_Actual.height,
		    IMAGE_FORMAT_NV_DST24, 1, TEXTURE_CREATE_DEPTHBUFFER, false, depthName, group );
		if ( !state.m_DepthHandle )
		{
			ReleaseTextureStorage( state );
			WarnTexture( state, "could not allocate separate depth buffer" );
			return false;
		}
	}
	SetTextureSampler( state, handle );
	return true;
}

void ResolveTemporaryTarget( ITexture &texture )
{
	const auto &state = TextureAccess::Data( texture );
	if ( state.m_Handles.IsEmpty() && !state.m_LoadFailed &&
	    ( state.m_Target.targetFlags & CREATERENDERTARGETFLAGS_TEMP ) )
		DownloadTextureNow( static_cast<CTexture &>( texture ), nullptr, 0 );
}

ShaderAPITextureHandle_t TextureColorHandle( ITexture *texture )
{
	if ( !texture )
		return SHADER_RENDERTARGET_BACKBUFFER;
	return TextureAccess::Data( *texture ).m_DepthOnly ? SHADER_RENDERTARGET_NONE : TextureHandle( texture );
}

ShaderAPITextureHandle_t TextureDepthHandle( ITexture *texture )
{
	if ( !texture )
		return SHADER_RENDERTARGET_DEPTHBUFFER;
	ResolveTemporaryTarget( *texture );
	return TextureAccess::Data( *texture ).m_DepthHandle;
}

void CacheStandardRenderTargets()
{
	CacheTarget( s_FrameCopy[0], "_rt_FullFrameFB" );
	CacheTarget( s_FrameCopy[1], "_rt_FullFrameFB1" );
	CacheTarget( s_FullFrameDepth, "_rt_FullFrameDepth" );
	g_pShaderAPI->SetFullScreenTextureHandle( s_FullScreen ? TextureHandle( s_FullScreen ) :
	                                                         INVALID_SHADERAPI_TEXTURE_HANDLE );
}

void ForgetStandardRenderTargets()
{
	ReleaseTexture( s_FrameCopy[0] );
	ReleaseTexture( s_FrameCopy[1] );
	ReleaseTexture( s_FullFrameDepth );
	s_FrameCopy[0] = s_FrameCopy[1] = s_FullFrameDepth = nullptr;
	s_FullScreen = nullptr;
	s_Allocating = false;
	s_FrameWidth = s_FrameHeight = 0;
}

ITexture *StandardRenderTarget( StandardTextureId_t id )
{
	switch ( id )
	{
	case TEXTURE_FRAME_BUFFER_FULL_TEXTURE_0:
		return s_FrameCopy[0];
	case TEXTURE_FRAME_BUFFER_FULL_TEXTURE_1:
		return s_FrameCopy[1];
	case TEXTURE_FRAME_BUFFER_ALIAS:
		return s_FullScreen;
	case TEXTURE_FRAME_BUFFER_FULL_DEPTH:
		return s_FullFrameDepth;
	default:
		return nullptr;
	}
}

void AllocateFullScreenTexture()
{
	TargetRequest request{ 1, 1, RT_SIZE_FULL_FRAME_BUFFER_ROUNDED_UP, MaterialSystem().GetBackBufferFormat(),
	    MATERIAL_RT_DEPTH_SHARED, TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT };
	s_FullScreen = static_cast<CTexture *>( CreateTarget( "_rt_FullScreen", request, true ) );
	CacheStandardRenderTargets();
}

void RestoreRenderTargets()
{
	for ( auto *texture : TextureObjects() )
		if ( texture->IsRenderTarget() )
			RecreateTarget( *texture );
	CacheStandardRenderTargets();
}

void ResetTempRenderTargets()
{
	auto &objects = TextureObjects();
	for ( int i = objects.Count() - 1; i >= 0; --i )
	{
		auto &texture = *objects[i];
		auto &state = TextureAccess::Data( texture );
		if ( texture.IsRenderTarget() && ( state.m_Target.targetFlags & CREATERENDERTARGETFLAGS_TEMP ) )
		{
			if ( state.m_Refs == 0 )
				RetireTexture( texture );
			else
				ReleaseTextureStorage( state );
		}
	}
}

void CMaterialSystem::BeginRenderTargetAllocation()
{
	MaterialTransaction transaction;
	if ( g_pShaderAPI )
		g_pShaderAPI->FlushBufferedPrimitives();
	s_Allocating = true;
}

void CMaterialSystem::EndRenderTargetAllocation()
{
	MaterialTransaction transaction;
	if ( g_pShaderAPI )
		g_pShaderAPI->FlushBufferedPrimitives();
	s_Allocating = false;
	if ( g_pShaderAPI )
		CacheStandardRenderTargets();
}

void CMaterialSystem::OverrideRenderTargetAllocation( bool allocating )
{
	s_Allocating = allocating;
}

ITexture *CMaterialSystem::CreateRenderTargetTexture( int w, int h, RenderTargetSizeMode_t size,
    ImageFormat format, MaterialRenderTargetDepth_t depth )
{
	return CreateNamedRenderTargetTextureEx( nullptr, w, h, size, format, depth );
}

ITexture *CMaterialSystem::CreateNamedRenderTargetTexture( const char *name, int w, int h,
    RenderTargetSizeMode_t size, ImageFormat format, MaterialRenderTargetDepth_t depth, bool clamp, bool autoMip )
{
	return CreateNamedRenderTargetTextureEx( name, w, h, size, format, depth,
	    clamp ? TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT : 0, autoMip ? CREATERENDERTARGETFLAGS_AUTOMIPMAP : 0 );
}

ITexture *CMaterialSystem::CreateNamedRenderTargetTextureEx( const char *name, int w, int h,
    RenderTargetSizeMode_t size, ImageFormat format, MaterialRenderTargetDepth_t depth, uint32 flags, uint32 rtFlags )
{
	MaterialTransaction transaction;
	auto *texture = CreateTarget( name, EngineTargetRequest( name, { w, h, size, format, depth, flags, rtFlags } ),
	    true );
	if ( !s_Allocating )
		EndRenderTargetAllocation();
	return texture;
}

ITexture *CMaterialSystem::CreateNamedRenderTargetTextureEx2( const char *name, int w, int h,
    RenderTargetSizeMode_t size, ImageFormat format, MaterialRenderTargetDepth_t depth, uint32 flags, uint32 rtFlags )
{
	if ( !s_Allocating )
	{
		Warning( "CreateNamedRenderTargetTextureEx2 called outside render-target allocation\n" );
		return nullptr;
	}
	MaterialTransaction transaction;
	return CreateTarget( name, EngineTargetRequest( name, { w, h, size, format, depth, flags, rtFlags } ), false );
}

ITexture *CMaterialSystem::CreateRenderTarget( const RenderTargetDescDX12 &desc )
{
	Assert( s_Allocating );
	MaterialTransaction transaction;
	return CreateTarget( desc.name, { desc.width, desc.height, desc.sizeMode, desc.format, desc.depthMode, desc.textureFlags, desc.renderTargetFlags, desc.flags, true }, false );
}

void CMaterialSystem::SetRenderTargetFrameBufferSizeOverrides( int w, int h )
{
	MaterialTransaction transaction;
	s_FrameWidth = w;
	s_FrameHeight = h;
}

void CMaterialSystem::GetRenderTargetFrameBufferDimensions( int &w, int &h )
{
	if ( s_FrameWidth > 0 && s_FrameHeight > 0 )
	{
		w = s_FrameWidth;
		h = s_FrameHeight;
	}
	else
		GetBackBufferDimensions( w, h );
}
} // namespace materialsystem_mod
