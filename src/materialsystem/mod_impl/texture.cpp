// Own texture identity, aliases, residency and native handle views.

#include "texture_internal.h"
#include "bitmap/tgawriter.h"
#include "filesystem.h"
#include "ifilelist.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishaderapi.h"
#include "tier1/utlbuffer.h"
#include "tier1/utldict.h"
#include "tier1/strtools.h"

#include <cmath>

namespace materialsystem_mod
{
namespace
{
// Main owns the registry, capture and async list. The filesystem worker only publishes job data.
CUtlDict<CTexture *> s_Named;
CUtlDict<CUtlString> s_Aliases;
CUtlDict<int> s_Exclusions;
CUtlVector<CTexture *> s_Textures, s_Coarse;
CTexture *s_Standards[TEXTURE_MAX_STD_TEXTURES]{};
CTexture *s_Error;
int s_StreamingSuspended;
CInterlockedInt s_CleanupRequested{ 0 };
unsigned s_NextAnonymous;
FileCacheHandle_t s_FileCache;

struct TextureJob
{
	CTexture *texture;
	IAsyncTextureOperationReceiver *receiver;
	void *args;
	uint32 flags;
	uint64 revision;
	FSAsyncControl_t control = nullptr;
	CInterlockedInt finished{ 0 };
	char filename[MAX_PATH];
	void *bytes = nullptr;
	const char *error = nullptr;
	CVtfReader image;
};

CUtlVector<TextureJob *> s_Jobs;

bool IsCoarse( const TextureState &state )
{
	return state.m_Source == TextureState::Source::File &&
	    ( state.m_Flags & TEXTUREFLAGS_STREAMABLE ) == TEXTUREFLAGS_STREAMABLE_COARSE &&
	    state.m_AuthoredMips > STREAMING_START_MIPMAP && state.m_MipBias > 0 &&
	    state.m_DimensionLimit != 0 && !state.m_LoadFailed;
}

void TrackStreaming( CTexture &texture )
{
	if ( IsCoarse( TextureAccess::Data( texture ) ) && !s_Coarse.HasElement( &texture ) )
		s_Coarse.AddToTail( &texture );
}

int Exclusion( const char *name )
{
	const int index = s_Exclusions.Find( name );
	return s_Exclusions.IsValidIndex( index ) ? s_Exclusions[index] : -1;
}

bool PrefetchMissing( const char *name )
{
	if ( !s_FileCache || ( name[0] == '/' && name[1] == '/' ) )
		return false;
	char filename[MAX_PATH];
	V_snprintf( filename, sizeof( filename ), "materials/%s.vtf", name );
	const char *file = filename;
	g_pFullFileSystem->AddFilesToFileCache( s_FileCache, &file, 1, "GAME" );
	return true;
}

CTexture &RegisterFile( const char *name, const char *group, bool complain )
{
	auto &texture = NewTextureObject( name, group, "file" );
	auto &state = TextureAccess::Data( texture );
	state.m_DimensionLimit = Exclusion( texture.GetName() );
	state.m_Complain = complain;
	return texture;
}

CTexture *FindLightmap( const char *name )
{
	if ( V_strnicmp( name, "[lightmap", 9 ) )
		return nullptr;
	char *end = nullptr;
	const long page = strtol( name + 9, &end, 10 );
	if ( end == name + 9 || ( *end && Q_strcmp( end, "]" ) ) || page < 0 )
		return nullptr;
	const auto view = ResolveLightmapTexture( TEXTURE_LIGHTMAP, page );
	if ( !view.handle )
		return nullptr;
	auto &texture = NewTextureObject( name, TEXTURE_GROUP_LIGHTMAP, "lightmap" );
	auto &state = TextureAccess::Data( texture );
	state.m_Source = TextureState::Source::Lightmap;
	state.m_LightmapPage = page;
	return &texture;
}

void *AllocateFileBytes( const char *, unsigned bytes )
{
	return malloc( bytes );
}

void ReadTextureComplete( const FileAsyncRequest_t &request, int bytes, FSAsyncStatus_t status )
{
	auto &job = *static_cast<TextureJob *>( request.pContext );
	job.bytes = request.pData;
	job.error = ( status == FSASYNC_OK && bytes > 0 ) ? job.image.Load( job.bytes, bytes ) : "not found";
	job.finished = 1;
}

void StartTextureJob( TextureJob &job )
{
	FileAsyncRequest_t request;
	request.pszFilename = job.filename;
	request.flags = FSASYNC_FLAGS_ALLOCNOFREE;
	request.pfnAlloc = AllocateFileBytes;
	request.pfnCallback = ReadTextureComplete;
	request.pContext = &job;
	if ( g_pFullFileSystem->AsyncRead( request, &job.control ) < FSASYNC_OK && !job.finished )
	{
		job.error = "could not start asynchronous read";
		job.finished = 1;
	}
}

void QueueTextureJob( CTexture &texture, uint32 flags, IAsyncTextureOperationReceiver *receiver, void *args )
{
	const auto &state = TextureAccess::Data( texture );
	auto *job = new TextureJob{ &texture, receiver, args, flags, state.m_Revision };
	RetainTexture( &texture );
	if ( receiver )
		receiver->AddRef();
	TextureFilename( texture, job->filename, sizeof( job->filename ) );
	s_Jobs.AddToTail( job );
	if ( state.m_Source != TextureState::Source::File || ( state.m_Revision && !( flags & TEXTUREFLAGS_STREAMABLE ) ) )
		job->finished = 1; // Cached result; callback still runs at the frame boundary.
	else if ( !s_StreamingSuspended || !( flags & TEXTUREFLAGS_STREAMABLE ) )
		StartTextureJob( *job );
}

void DestroyTextureJob( TextureJob *job )
{
	if ( job->control )
		g_pFullFileSystem->AsyncRelease( job->control );
	free( job->bytes );
	if ( job->receiver )
		job->receiver->Release();
	ReleaseTexture( job->texture );
	delete job;
}

class CNormalizationRegenerator final : public ITextureRegenerator
{
public:
	explicit CNormalizationRegenerator( bool useSigned ) : m_Signed( useSigned ) {}

	void RegenerateTextureBits( ITexture *, IVTFTexture *vtf, Rect_t * ) override
	{
		// Face axes use D3D cube coordinates; Source's authored +Y lives at face index 2.
		const int size = vtf->Width();
		for ( int face = 0; face < 6; ++face )
		{
			byte *data = vtf->ImageData( 0, face, 0 );
			const int axis = face / 2;
			const float sign = ( face & 1 ) ? -1.0f : 1.0f;
			for ( int y = 0; y < size; ++y )
			{
				for ( int x = 0; x < size; ++x )
				{
					const float u = ( 2.f * x + 1.f ) / size - 1.f;
					const float v = ( 2.f * y + 1.f ) / size - 1.f;
					float xyz[4]{};
					xyz[axis] = sign;
					if ( axis == 0 )
					{
						xyz[1] = -v;
						xyz[2] = -u * sign;
					}
					else if ( axis == 1 )
					{
						xyz[0] = u;
						xyz[2] = v * sign;
					}
					else
					{
						xyz[0] = u * sign;
						xyz[1] = -v;
					}
					const float inv = 1.0f / std::sqrt( 1.0f + u * u + v * v );
					if ( m_Signed )
					{
						for ( int i = 0; i < 3; ++i )
							xyz[i] *= inv;
						xyz[3] = 1.0f;
						memcpy( data, xyz, sizeof( xyz ) );
						data += sizeof( xyz );
					}
					else
					{
						for ( int i = 0; i < 3; ++i )
							data[i] = static_cast<byte>( 127.5f * ( xyz[i] * inv + 1.0f ) + 0.5f );
						data[3] = 255;
						data += 4;
					}
				}
			}
		}
	}

	void Release() override { delete this; }

private:
	bool m_Signed;
};

void SetStandard( StandardTextureId_t id, ITexture *texture )
{
	s_Standards[id] = static_cast<CTexture *>( texture );
	TextureAccess::Data( *texture ).m_Standard = true;
	texture->AddRef();
}

StandardTextureView ViewTexture( ITexture *texture )
{
	return texture ? StandardTextureView{ TextureHandle( texture ), texture->GetActualWidth(),
	                     texture->GetActualHeight() } :
	                 StandardTextureView{ INVALID_SHADERAPI_TEXTURE_HANDLE, 0, 0 };
}

const char *ResolveTextureName( const char *name, char ( &normalized )[MAX_PATH] )
{
	NormalizeTextureName( name, normalized, sizeof( normalized ) );
	const char *key = normalized;
	for ( unsigned hop = 0; hop <= s_Aliases.Count(); ++hop )
	{
		if ( s_Named.HasElement( key ) )
			return key;
		const int alias = s_Aliases.Find( key );
		if ( !s_Aliases.IsValidIndex( alias ) )
			return key;
		key = s_Aliases[alias].Get();
	}
	return nullptr;
}
} // namespace

void NormalizeTextureName( const char *name, char *normalized, int capacity )
{
	V_strncpy( normalized, name ? name : "", capacity );
	V_FixSlashes( normalized, '/' );
	V_strlower( normalized );
	char *out = normalized + ( normalized[0] == '/' && normalized[1] == '/' ? 2 : 0 );
	for ( const char *in = out; *in; ++in )
	{
		if ( *in != '/' || out == normalized || out[-1] != '/' )
			*out++ = *in;
	}
	*out = '\0';
	char *leaf = strrchr( normalized, '/' );
	char *extension = strrchr( leaf ? leaf + 1 : normalized, '.' );
	if ( extension && V_strcmp( extension, ".hdr" ) )
		*extension = '\0';
}

void TextureFilename( const CTexture &texture, char *filename, int capacity )
{
	const char *name = texture.GetName();
	V_snprintf( filename, capacity, "%s%s.vtf", name[0] == '/' && name[1] == '/' ? "" : "materials/", name );
}

CTexture *FindTextureObject( const char *name )
{
	char normalized[MAX_PATH];
	const char *key = ResolveTextureName( name, normalized );
	const int index = key ? s_Named.Find( key ) : s_Named.InvalidIndex();
	return s_Named.IsValidIndex( index ) ? s_Named[index] : nullptr;
}

CTexture &NewTextureObject( const char *name, const char *group, const char *unnamedPrefix )
{
	char normalized[MAX_PATH];
	NormalizeTextureName( name, normalized, sizeof( normalized ) );
	if ( !normalized[0] )
	{
		do
		{
			V_snprintf( normalized, sizeof( normalized ), "__%s_%u", unnamedPrefix, ++s_NextAnonymous );
		} while ( s_Named.HasElement( normalized ) );
	}
	auto *texture = new CTexture;
	auto &state = TextureAccess::Data( *texture );
	state.m_Name = normalized;
	state.m_Group = group ? group : TEXTURE_GROUP_OTHER;
	s_Textures.AddToTail( texture );
	const int index = s_Named.Find( normalized );
	if ( s_Named.IsValidIndex( index ) )
		s_Named[index] = texture;
	else
		s_Named.Insert( normalized, texture );
	return *texture;
}

CUtlVector<CTexture *> &TextureObjects()
{
	return s_Textures;
}

CTexture &MakeProceduralTexture( const char *name, const char *group, TextureExtent size, ImageFormat format,
    uint32 flags )
{
	auto &texture = NewTextureObject( name, group, "procedural" );
	auto &state = TextureAccess::Data( texture );
	state.m_Source = TextureState::Source::Procedural;
	state.m_Actual = state.m_Mapping = size;
	state.m_Format = state.m_SourceFormat = format;
	state.m_Flags = ( flags & ~( TEXTUREFLAGS_RENDERTARGET | TEXTUREFLAGS_DEPTHRENDERTARGET ) ) |
	    TEXTUREFLAGS_PROCEDURAL | TextureAlphaFlags( format );
	state.m_AuthoredFaces = ( flags & TEXTUREFLAGS_ENVMAP ) ? 6 : 1;
	state.m_AuthoredMips = state.m_Mips = ( flags & TEXTUREFLAGS_NOMIP ) ? 1 : TextureMipCount( size );
	return texture;
}

void RetireTexture( CTexture &texture )
{
	const int index = s_Named.Find( texture.GetName() );
	if ( s_Named.IsValidIndex( index ) && s_Named[index] == &texture )
	{
		s_Named.RemoveAt( index );
		for ( int i = s_Textures.Count() - 1; i >= 0; --i )
		{
			auto *previous = s_Textures[i];
			if ( previous != &texture && !V_strcmp( previous->GetName(), texture.GetName() ) )
			{
				s_Named.Insert( previous->GetName(), previous );
				break;
			}
		}
	}
	s_Coarse.FindAndRemove( &texture );
	s_Textures.FindAndRemove( &texture );
	delete &texture;
}

void ReleaseTextureStorage( TextureState &state )
{
	for ( auto handle : state.m_Handles )
		if ( handle > 0 && handle != state.m_DepthHandle )
			g_pShaderAPI->DeleteTexture( handle );
	if ( state.m_DepthHandle > 0 )
		g_pShaderAPI->DeleteTexture( state.m_DepthHandle );
	state.m_Handles.RemoveAll();
	state.m_DepthHandle = SHADER_RENDERTARGET_NONE;
}

void WarnTexture( TextureState &state, const char *message )
{
	if ( state.m_Complain && !state.m_Warned )
	{
		Warning( "Texture \"%s\": %s\n", state.m_Name.Get(), message );
		state.m_Warned = true;
	}
}

uint32 TextureAlphaFlags( ImageFormat format )
{
	if ( format >= IMAGE_FORMAT_RGBA8888 && format <= IMAGE_FORMAT_DXT5_RUNTIME )
	{
		const int alpha = ImageLoader::ImageFormatInfo( format ).m_NumAlphaBits;
		return alpha == 1 ? TEXTUREFLAGS_ONEBITALPHA : alpha > 1 ? TEXTUREFLAGS_EIGHTBITALPHA :
		                                                           0;
	}
	return format == IMAGE_FORMAT_BC7 || format == IMAGE_FORMAT_RGBA1010102 ? TEXTUREFLAGS_EIGHTBITALPHA : 0;
}

CTexture::CTexture() : m_State( new State ) {}

CTexture::~CTexture()
{
	ReleaseTextureStorage( *m_State );
	if ( m_State->m_Regenerator )
		m_State->m_Regenerator->Release();
	delete m_State;
}

const char *CTexture::GetName() const
{
	return m_State->m_Name.Get();
}

int CTexture::GetMappingWidth() const
{
	return m_State->m_LightmapPage < 0 ? m_State->m_Mapping.width : GetActualWidth();
}

int CTexture::GetMappingHeight() const
{
	return m_State->m_LightmapPage < 0 ? m_State->m_Mapping.height : GetActualHeight();
}

int CTexture::GetActualWidth() const
{
	const int page = m_State->m_LightmapPage;
	return page < 0 ? m_State->m_Actual.width : ResolveLightmapTexture( TEXTURE_LIGHTMAP, page ).width;
}

int CTexture::GetActualHeight() const
{
	const int page = m_State->m_LightmapPage;
	return page < 0 ? m_State->m_Actual.height : ResolveLightmapTexture( TEXTURE_LIGHTMAP, page ).height;
}

int CTexture::GetNumAnimationFrames() const
{
	return m_State->m_Frames;
}

bool CTexture::IsTranslucent() const
{
	return ( GetFlags() & ( TEXTUREFLAGS_ONEBITALPHA | TEXTUREFLAGS_EIGHTBITALPHA ) ) != 0;
}

bool CTexture::IsMipmapped() const
{
	return m_State->m_Mips > 1;
}

bool CTexture::IsError() const
{
	return m_State->m_LoadFailed || m_State->m_ForcedError;
}

bool CTexture::IsVolumeTexture() const
{
	return GetMappingDepth() > 1;
}

int CTexture::GetMappingDepth() const
{
	return m_State->m_Mapping.depth;
}

int CTexture::GetActualDepth() const
{
	return m_State->m_Actual.depth;
}

ImageFormat CTexture::GetImageFormat() const
{
	return m_State->m_Format;
}

NormalDecodeMode_t CTexture::GetNormalDecodeMode() const
{
	return NORMAL_DECODE_NONE;
}

bool CTexture::IsRenderTarget() const
{
	return ( GetFlags() & TEXTUREFLAGS_RENDERTARGET ) != 0;
}

bool CTexture::IsCubeMap() const
{
	return ( GetFlags() & TEXTUREFLAGS_ENVMAP ) != 0;
}

bool CTexture::IsNormalMap() const
{
	return ( GetFlags() & TEXTUREFLAGS_NORMAL ) != 0;
}

bool CTexture::IsProcedural() const
{
	return ( GetFlags() & TEXTUREFLAGS_PROCEDURAL ) != 0;
}

unsigned int CTexture::GetFlags() const
{
	return m_State->m_Flags;
}

void CTexture::GetLowResColorSample( float s, float t, float *color ) const
{
	const int width = m_State->m_LowWidth, height = m_State->m_LowHeight;
	if ( !width )
		return;
	s = ( s - std::floor( s ) ) * width;
	t = ( t - std::floor( t ) ) * height;
	const int x = static_cast<int>( s ), y = static_cast<int>( t );
	const int nextX = ( x + 1 ) % width, nextY = ( y + 1 ) % height;
	const float u = s - x, v = t - y;
	const byte *rgb = m_State->m_LowRGB.Base();
	for ( int i = 0; i < 3; ++i )
	{
		const float a = rgb[( y * width + x ) * 3 + i] * ( 1.f - u ) + rgb[( y * width + nextX ) * 3 + i] * u;
		const float b = rgb[( nextY * width + x ) * 3 + i] * ( 1.f - u ) +
		    rgb[( nextY * width + nextX ) * 3 + i] * u;
		color[i] = ( a * ( 1.f - v ) + b * v ) * ( 1.f / 255.f );
	}
}

void *CTexture::GetResourceData( uint32 type, size_t *bytes ) const
{
	for ( const auto &resource : m_State->m_Resources )
	{
		if ( ( resource.type & 0xffffff ) == ( type & 0xffffff ) )
		{
			if ( bytes )
				*bytes = resource.size;
			return m_State->m_ResourceBytes.Base() + resource.offset;
		}
	}
	if ( bytes )
		*bytes = 0;
	return nullptr;
}

void CTexture::IncrementReferenceCount()
{
	++m_State->m_Refs;
}

void CTexture::DecrementReferenceCount()
{
	if ( --m_State->m_Refs == 0 && ( m_State->m_Flags & TEXTUREFLAGS_IMMEDIATE_CLEANUP ) )
		s_CleanupRequested = 1;
}

void CTexture::SetTextureRegenerator( ITextureRegenerator *regenerator )
{
	MaterialTransaction transaction;
	if ( m_State->m_Source == State::Source::Bits )
	{
		m_State->m_Source = State::Source::Procedural;
		m_State->m_SourceBits.Purge();
	}
	auto &current = m_State->m_Regenerator;
	if ( current == regenerator )
		return;
	if ( current )
		current->Release();
	current = regenerator;
}

void CTexture::Download( Rect_t *rect, int flags )
{
	if ( rect && QueueProceduralSubrect( *this, *rect ) )
		return;
	BDownload( rect, flags );
}

bool CTexture::BDownload( Rect_t *rect, int flags )
{
	MaterialTransaction transaction;
	const bool success = DownloadTextureNow( *this, rect, static_cast<uint32>( flags ) );
	if ( success )
		TrackStreaming( *this );
	return success;
}

int CTexture::GetApproximateVidMemBytes() const
{
	if ( m_State->m_Handles.IsEmpty() )
		return 0;
	const auto layout = TextureLayout( GetImageFormat() );
	size_t size = 0;
	for ( int mip = 0; mip < m_State->m_Mips; ++mip )
		size += layout.Bytes( MipExtent( m_State->m_Actual, mip ) );
	size *= m_State->m_Handles.Count() * ( IsCubeMap() ? 6 : 1 );
	if ( m_State->m_DepthHandle > 0 && !m_State->m_DepthOnly )
		size += TextureLayout( IMAGE_FORMAT_NV_DST24 ).Bytes( m_State->m_Actual );
	return static_cast<int>( Min( size, static_cast<size_t>( INT_MAX ) ) );
}

void CTexture::DeleteIfUnreferenced()
{
	MaterialTransaction transaction;
	if ( m_State->m_Refs == 0 && !m_State->m_Standard )
		RetireTexture( *this );
}

void CTexture::SwapContents( ITexture *other )
{
	auto &texture = *static_cast<CTexture *>( other );
	if ( &texture == this )
		return;
	MaterialTransaction transaction;
	const int refs = m_State->m_Refs, otherRefs = texture.m_State->m_Refs;
	const uint64 revision = m_State->m_Revision, otherRevision = texture.m_State->m_Revision;
	std::swap( m_State->m_Name, texture.m_State->m_Name );
	std::swap( m_State->m_Standard, texture.m_State->m_Standard );
	std::swap( m_State, texture.m_State );
	m_State->m_Refs = refs;
	texture.m_State->m_Refs = otherRefs;
	m_State->m_Revision = revision + 1;
	texture.m_State->m_Revision = otherRevision + 1;
	TrackStreaming( *this );
	TrackStreaming( texture );
}

void CTexture::ForceLODOverride( int overrideValue )
{
	MaterialTransaction transaction;
	m_State->m_LODOverride = clamp( overrideValue, -16, 16 );
	BDownload();
}

bool CTexture::SaveToFile( const char *filename )
{
	MaterialTransaction transaction;
	const int width = GetActualWidth(), height = GetActualHeight();
	if ( IsError() || IsCubeMap() || IsVolumeTexture() || m_State->m_DepthOnly )
		return false;
	auto *scratch = MaterialSystem().CreateRenderTargetTexture( width, height, RT_SIZE_LITERAL, IMAGE_FORMAT_BGRA8888,
	    MATERIAL_RT_DEPTH_NONE );
	if ( !scratch )
		return false;
	Rect_t rect{ 0, 0, width, height };
	g_pShaderAPI->CopyRenderTargetToScratchTexture( TextureHandle( this ), TextureHandle( scratch ), &rect, &rect );
	void *bits = nullptr;
	int pitch = 0;
	g_pShaderAPI->LockRect( &bits, &pitch, TextureHandle( scratch ), 0, 0, 0, width, height, false, true );
	const bool ok = bits && TGAWriter::WriteTGAFile( filename, width, height, IMAGE_FORMAT_BGRA8888, static_cast<const byte *>( bits ), pitch );
	if ( bits )
		g_pShaderAPI->UnlockRect( TextureHandle( scratch ), 0 );
	scratch->Release();
	scratch->DeleteIfUnreferenced();
	return ok;
}

void CTexture::CopyToStagingTexture( ITexture *dst )
{
	Assert( dst && ( dst->GetFlags() & TEXTUREFLAGS_STAGING_MEMORY ) );
	MaterialTransaction transaction;
	const auto source = TextureHandle( this ), destination = TextureHandle( dst );
	if ( source && destination )
		g_pShaderAPI->CopyTextureToTexture( source, destination );
}

void CTexture::SetErrorTexture( bool error )
{
	MaterialTransaction transaction;
	m_State->m_ForcedError = error;
}

ITexture &ErrorTexture()
{
	return *s_Error;
}

void TextureReflectivity( ITexture &texture, Vector &reflect )
{
	reflect = TextureAccess::Data( texture ).m_Reflectivity;
}

ShaderAPITextureHandle_t TextureHandle( ITexture *texture, int frame, int channel )
{
	if ( !texture )
		return INVALID_SHADERAPI_TEXTURE_HANDLE;
	auto &state = TextureAccess::Data( *texture );
	if ( state.m_LightmapPage >= 0 )
		return ResolveLightmapTexture( TEXTURE_LIGHTMAP, state.m_LightmapPage ).handle;
	if ( state.m_Handles.IsEmpty() && state.m_Source == TextureState::Source::Target )
		ResolveTemporaryTarget( *texture );
	if ( frame == 1 && channel == 0 && state.m_DepthHandle > 0 && !state.m_DepthOnly )
		return state.m_DepthHandle;
	if ( channel != 0 )
		return channel == 1 && state.m_DepthHandle > 0 ? state.m_DepthHandle : INVALID_SHADERAPI_TEXTURE_HANDLE;
	if ( !state.m_Handles.IsEmpty() )
	{
		if ( IsCoarse( state ) && !state.m_WantsFine )
			state.m_WantsFine = 1;
		return state.m_Handles.IsValidIndex( frame ) ? state.m_Handles[frame] : state.m_Handles[0];
	}
	if ( s_Error && s_Error != texture && !texture->IsRenderTarget() )
	{
		const auto &error = TextureAccess::Data( *s_Error );
		if ( !error.m_Handles.IsEmpty() )
			return error.m_Handles[0];
	}
	return INVALID_SHADERAPI_TEXTURE_HANDLE;
}

void RetainTexture( ITexture *texture )
{
	if ( texture )
		texture->AddRef();
}

void ReleaseTexture( ITexture *texture )
{
	if ( texture )
		texture->Release();
}

bool InitTextures()
{
	byte error[16 * 16 * 4]{};
	for ( int y = 0; y < 16; ++y )
		for ( int x = 0; x < 16; ++x )
		{
			byte *rgba = error + ( y * 16 + x ) * 4;
			rgba[0] = rgba[2] = ( ( x / 4 ) ^ ( y / 4 ) ) & 1 ? 255 : 0;
			rgba[3] = 255;
		}
	const uint32 flags = TEXTUREFLAGS_NOMIP | TEXTUREFLAGS_NOLOD | TEXTUREFLAGS_SINGLECOPY;
	s_Error = static_cast<CTexture *>( MaterialSystem().CreateNamedTextureFromBitsEx( "error", TEXTURE_GROUP_OTHER,
	    16, 16, 1, IMAGE_FORMAT_RGBA8888, sizeof( error ), error, flags ) );
	if ( !s_Error )
		return false;
	TextureAccess::Data( *s_Error ).m_Standard = true;
	s_Error->SetErrorTexture( true );

	struct Solid
	{
		StandardTextureId_t id;
		const char *name;
		byte rgba[4];
	};

	Solid solids[]{
	    { TEXTURE_WHITE, "white", { 255, 255, 255, 255 } },
	    { TEXTURE_BLACK, "black", { 0, 0, 0, 255 } },
	    { TEXTURE_GREY, "grey", { 128, 128, 128, 255 } },
	    { TEXTURE_GREY_ALPHA_ZERO, "greyalphazero", { 128, 128, 128, 0 } },
	    { TEXTURE_NORMALMAP_FLAT, "flat_normal", { 128, 128, 255, 255 } },
	};
	for ( auto &solid : solids )
	{
		auto *texture = MaterialSystem().CreateNamedTextureFromBitsEx( solid.name, TEXTURE_GROUP_OTHER, 1, 1, 1,
		    IMAGE_FORMAT_RGBA8888, sizeof( solid.rgba ), solid.rgba, flags );
		if ( !texture )
			return false;
		SetStandard( solid.id, texture );
		texture->Release();
	}
	for ( bool signedCube : { false, true } )
	{
		auto &texture = MakeProceduralTexture( signedCube ? "normalizesigned" : "normalize", TEXTURE_GROUP_CUBE_MAP,
		    { 32, 32, 1 }, signedCube ? IMAGE_FORMAT_RGBA32323232F : IMAGE_FORMAT_RGBA8888,
		    flags | TEXTUREFLAGS_ENVMAP | TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_CLAMPU );
		texture.SetTextureRegenerator( new CNormalizationRegenerator( signedCube ) );
		if ( g_pShaderDevice->IsUsingGraphics() && !texture.BDownload() )
			return false;
		SetStandard( signedCube ? TEXTURE_NORMALIZATION_CUBEMAP_SIGNED : TEXTURE_NORMALIZATION_CUBEMAP, &texture );
	}
	return true;
}

void ShutdownTextures()
{
	for ( auto *job : s_Jobs )
	{
		if ( job->control )
			g_pFullFileSystem->AsyncFinish( job->control, true );
		DestroyTextureJob( job );
	}
	s_Jobs.Purge();
	ForgetStandardRenderTargets();
	ShutdownTextureUpload();
	s_Coarse.Purge();
	s_Named.Purge();
	s_Aliases.Purge();
	s_Exclusions.Purge();
	s_Textures.PurgeAndDeleteElements();
	for ( auto &texture : s_Standards )
		texture = nullptr;
	s_Error = nullptr;
	s_StreamingSuspended = 0;
	s_CleanupRequested = 0;
	s_FileCache = nullptr;
}

void ReleaseTextureResources()
{
	for ( auto *texture : s_Textures )
	{
		auto &state = TextureAccess::Data( *texture );
		if ( !state.m_Standard )
			ReleaseTextureStorage( state );
	}
}

void ReleaseStandardTextures()
{
	g_pShaderAPI->SetFullScreenTextureHandle( INVALID_SHADERAPI_TEXTURE_HANDLE );
	for ( auto *texture : s_Textures )
		if ( TextureAccess::Data( *texture ).m_Standard )
			ReleaseTextureStorage( TextureAccess::Data( *texture ) );
}

// The shader API binds standard textures by the handle published here; every path that re-creates their storage
// must publish again.
static void PublishStandardTextureHandles()
{
	for ( int id = 0; id < TEXTURE_MAX_STD_TEXTURES; ++id )
		if ( s_Standards[id] )
			DynamicAPI().SetStandardTextureHandle( static_cast<StandardTextureId_t>( id ),
			    TextureHandle( s_Standards[id] ) );
}

void RestoreStandardTextures()
{
	for ( auto *texture : s_Textures )
	{
		const auto &state = TextureAccess::Data( *texture );
		if ( state.m_Standard && state.m_Handles.IsEmpty() && !texture->IsRenderTarget() )
			DownloadTextureNow( *texture, nullptr, 0 );
	}

	struct StandardAsset
	{
		StandardTextureId_t id;
		const char *name;
	};

	static constexpr StandardAsset kAssets[]{
	    { TEXTURE_IDENTITY_LIGHTWARP, "dev/identitylightwarp" },
	    { TEXTURE_SHADOW_NOISE_2D, "engine/normalizedrandomdirections2d" },
	    { TEXTURE_DEBUG_LUXELS, "debug/debugluxelsnoalpha" },
	};
	for ( const auto &asset : kAssets )
		if ( !s_Standards[asset.id] )
			SetStandard( asset.id, MaterialSystem().FindTexture( asset.name, TEXTURE_GROUP_OTHER ) );
	PublishStandardTextureHandles();
}

void RestoreNonRenderTargetTextures()
{
	for ( auto *texture : s_Textures )
	{
		const auto &state = TextureAccess::Data( *texture );
		if ( !state.m_Standard && !texture->IsRenderTarget() && state.m_LightmapPage < 0 &&
		    state.m_Handles.IsEmpty() )
		{
			if ( DownloadTextureNow( *texture, nullptr, 0 ) )
				TrackStreaming( *texture );
		}
	}
}

void ResetTextureFiltering()
{
	for ( const auto *texture : s_Textures )
	{
		const auto &state = TextureAccess::Data( *texture );
		for ( auto handle : state.m_Handles )
			SetTextureSampler( state, handle );
	}
}

StandardTextureView ResolveStandardTexture( StandardTextureId_t id )
{
	switch ( id )
	{
	case TEXTURE_LIGHTMAP:
	case TEXTURE_LIGHTMAP_BUMPED:
		return ResolveLightmapTexture( id, ImmediateLightmapPage() );
	case TEXTURE_LIGHTMAP_FULLBRIGHT:
	case TEXTURE_LIGHTMAP_BUMPED_FULLBRIGHT:
		return ResolveLightmapTexture( id, -1 );
	case TEXTURE_FRAME_BUFFER_FULL_TEXTURE_0:
	case TEXTURE_FRAME_BUFFER_FULL_TEXTURE_1:
		if ( auto *context = ImmediateContext() )
		{
			if ( auto *buffer = context->GetFrameBufferCopyTexture( id - TEXTURE_FRAME_BUFFER_FULL_TEXTURE_0 ) )
				return ViewTexture( buffer );
		}
		break;
	case TEXTURE_COLOR_CORRECTION_VOLUME_0:
	case TEXTURE_COLOR_CORRECTION_VOLUME_1:
	case TEXTURE_COLOR_CORRECTION_VOLUME_2:
	case TEXTURE_COLOR_CORRECTION_VOLUME_3:
		return ViewTexture( ActiveColorCorrectionTexture( id - TEXTURE_COLOR_CORRECTION_VOLUME_0 ) );
	case TEXTURE_FRAME_BUFFER_FULL_DEPTH:
		if ( ImmediateFullFrameDepthValid() )
		{
			if ( auto *depth = StandardRenderTarget( id ) )
				return ViewTexture( depth );
		}
		return ViewTexture( s_Standards[TEXTURE_WHITE] );
	default:
		break;
	}
	if ( auto *target = StandardRenderTarget( id ) )
		return ViewTexture( target );
	return id >= 0 && id < TEXTURE_MAX_STD_TEXTURES ? ViewTexture( s_Standards[id] ) :
	                                                  StandardTextureView{ INVALID_SHADERAPI_TEXTURE_HANDLE, 0, 0 };
}

ITexture *CMaterialSystem::FindTexture( const char *name, const char *group, bool complain, int flags )
{
	if ( !name || !*name )
		return s_Error;
	// Ordinary cached lookups need no device transaction.
	auto *texture = FindTextureObject( name );
	if ( texture && TextureAccess::Data( *texture ).m_Revision )
	{
		auto &state = TextureAccess::Data( *texture );
		if ( complain && state.m_LoadFailed )
		{
			state.m_Complain = true;
			WarnTexture( state, "previous download failed" );
		}
		return texture;
	}

	MaterialTransaction transaction;
	if ( !texture )
		texture = FindLightmap( name );
	if ( texture && TextureAccess::Data( *texture ).m_LightmapPage >= 0 )
		return texture;
	if ( !texture )
	{
		char normalized[MAX_PATH];
		const char *key = ResolveTextureName( name, normalized );
		if ( !key || !*key )
			return s_Error;
		if ( PrefetchMissing( key ) )
			return s_Error; // The cache discovery pass doesn't create GPU textures or dictionary entries.
		texture = &RegisterFile( key, group, complain );
	}
	if ( DownloadTextureNow( *texture, nullptr, static_cast<uint32>( flags ) ) )
		TrackStreaming( *texture );
	return texture;
}

bool CMaterialSystem::IsTextureLoaded( const char *name ) const
{
	return FindTextureObject( name ) != nullptr;
}

ITexture *CMaterialSystem::CreateProceduralTexture( const char *name, const char *group, int w, int h,
    ImageFormat format, int flags )
{
	if ( w <= 0 || h <= 0 || !TextureLayout( format ).bytes )
		return nullptr;
	MaterialTransaction transaction;
	auto &texture = MakeProceduralTexture( name, group, { w, h, 1 }, format, static_cast<uint32>( flags ) );
	texture.AddRef();
	DownloadTextureNow( texture, nullptr, 0 );
	return &texture;
}

ITexture *CMaterialSystem::CreateNamedTextureFromBitsEx( const char *name, const char *group, int w, int h, int mips,
    ImageFormat format, int sourceBytes, byte *bits, int flags )
{
	const TextureExtent size{ w, h, 1 };
	const auto layout = TextureLayout( format );
	if ( !bits || w <= 0 || h <= 0 || w > 16384 || h > 16384 || !layout.bytes || sourceBytes <= 0 ||
	    mips <= 0 || mips > TextureMipCount( size ) )
		return nullptr;
	size_t required = 0;
	for ( int mip = 0; mip < mips; ++mip )
		required += layout.Bytes( MipExtent( size, mip ) );
	if ( required > static_cast<size_t>( sourceBytes ) )
		return nullptr;

	MaterialTransaction transaction;
	uint32 textureFlags = static_cast<uint32>( flags ) & ~( TEXTUREFLAGS_ENVMAP | TEXTUREFLAGS_NOMIP );
	textureFlags |= mips == 1 ? TEXTUREFLAGS_NOMIP : TEXTUREFLAGS_ALL_MIPS;
	auto &texture = MakeProceduralTexture( name, group, size, format, textureFlags );
	auto &state = TextureAccess::Data( texture );
	state.m_Source = TextureState::Source::Bits;
	state.m_AuthoredMips = state.m_Mips = mips;
	state.m_SourceBits.AddMultipleToTail( static_cast<int>( required ), bits );
	texture.AddRef();
	DownloadTextureNow( texture, nullptr, 0 );
	return &texture;
}

ITexture *CMaterialSystem::CreateTextureFromBits( int w, int h, int mips, ImageFormat format, int bytes, byte *bits )
{
	return CreateNamedTextureFromBitsEx( nullptr, TEXTURE_GROUP_OTHER, w, h, mips, format, bytes, bits,
	    TEXTUREFLAGS_SINGLECOPY );
}

void CMaterialSystem::AddTextureAlias( const char *alias, const char *name )
{
	MaterialTransaction transaction;
	char key[MAX_PATH], target[MAX_PATH];
	NormalizeTextureName( alias, key, sizeof( key ) );
	NormalizeTextureName( name, target, sizeof( target ) );
	if ( !key[0] || !target[0] || !V_strcmp( key, target ) )
		return;
	s_Aliases.Remove( key );
	s_Aliases.Insert( key, CUtlString( target ) );
}

void CMaterialSystem::RemoveTextureAlias( const char *alias )
{
	MaterialTransaction transaction;
	char key[MAX_PATH];
	NormalizeTextureName( alias, key, sizeof( key ) );
	s_Aliases.Remove( key );
}

void CMaterialSystem::SetExcludedTextures( const char *script )
{
	MaterialTransaction transaction;
	s_Exclusions.RemoveAll();
	CUtlBuffer text( 0, 0, CUtlBuffer::TEXT_BUFFER );
	if ( !script || !*script || !g_pFullFileSystem->ReadFile( script, "GAME", text ) )
		return;
	char line[MAX_PATH + 16];
	while ( text.IsValid() && text.TellGet() < text.TellMaxPut() )
	{
		text.GetLine( line, sizeof( line ) );
		if ( char *comment = strstr( line, "//" ) )
			*comment = '\0';
		char *name = line + strspn( line, " \t" );
		int limit = 0;
		if ( *name >= '0' && *name <= '9' )
		{
			char *end;
			limit = static_cast<int>( strtol( name, &end, 10 ) );
			name = end + strspn( end, " \t" );
		}
		size_t end = strlen( name );
		while ( end && strchr( " \t\r\n", name[end - 1] ) )
			name[--end] = '\0';
		char key[MAX_PATH];
		NormalizeTextureName( name, key, sizeof( key ) );
		if ( key[0] && !s_Exclusions.HasElement( key ) )
			s_Exclusions.Insert( key, limit );
	}
}

void CMaterialSystem::UpdateExcludedTextures()
{
	MaterialTransaction transaction;
	for ( auto *texture : s_Textures )
	{
		auto &state = TextureAccess::Data( *texture );
		if ( state.m_Source != TextureState::Source::File )
			continue;
		const int limit = Exclusion( texture->GetName() );
		if ( limit != state.m_DimensionLimit )
		{
			state.m_DimensionLimit = limit;
			ReleaseTextureStorage( state );
			texture->Download();
		}
	}
}

void ReloadTextureFiles( IFileList &files )
{
	for ( auto *texture : s_Textures )
	{
		const auto &state = TextureAccess::Data( *texture );
		if ( state.m_Source != TextureState::Source::File )
			continue;
		char filename[MAX_PATH];
		TextureFilename( *texture, filename, sizeof( filename ) );
		if ( files.IsFileInList( filename ) )
			texture->Download();
	}
}

void CMaterialSystem::ReloadTextures()
{
	MaterialTransaction transaction;
	RestoreRenderTargets();
	for ( auto *texture : s_Textures )
		if ( !texture->IsRenderTarget() )
			texture->Download();
	PublishStandardTextureHandles();
}

void CMaterialSystem::DebugPrintUsedTextures()
{
	for ( const auto *texture : s_Textures )
	{
		const auto &state = TextureAccess::Data( *texture );
		if ( state.m_Refs > 0 )
			Msg( "%5dx%-5d %5d KiB %s (%s)\n", texture->GetActualWidth(), texture->GetActualHeight(),
			    texture->GetApproximateVidMemBytes() / 1024, texture->GetName(), state.m_Group.Get() );
	}
}

void CMaterialSystem::SetAsyncTextureLoadCache( void *cache )
{
	s_FileCache = cache;
}

void CMaterialSystem::AsyncFindTexture( const char *name, const char *group, IAsyncTextureOperationReceiver *receiver,
    void *args, bool complain, int flags )
{
	MaterialTransaction transaction;
	auto *texture = FindTextureObject( name );
	if ( !texture )
	{
		char normalized[MAX_PATH];
		const char *key = ResolveTextureName( name, normalized );
		texture = key && *key ? &RegisterFile( key, group, complain ) : s_Error;
	}
	QueueTextureJob( *texture, static_cast<uint32>( flags ), receiver, args );
}

void CMaterialSystem::SuspendTextureStreaming()
{
	++s_StreamingSuspended;
}

void CMaterialSystem::ResumeTextureStreaming()
{
	Assert( s_StreamingSuspended > 0 );
	if ( s_StreamingSuspended > 0 )
		--s_StreamingSuspended;
}

void UpdateTextureStreaming()
{
	if ( s_CleanupRequested )
	{
		MaterialTransaction transaction;
		s_CleanupRequested = 0;
		for ( int i = s_Textures.Count() - 1; i >= 0; --i )
		{
			auto &texture = *s_Textures[i];
			const auto &state = TextureAccess::Data( texture );
			if ( !state.m_Standard && state.m_Refs == 0 && ( state.m_Flags & TEXTUREFLAGS_IMMEDIATE_CLEANUP ) )
				RetireTexture( texture );
		}
	}
	if ( !s_StreamingSuspended )
	{
		for ( int i = s_Coarse.Count() - 1; i >= 0; --i )
		{
			auto *texture = s_Coarse[i];
			const auto &state = TextureAccess::Data( *texture );
			if ( !IsCoarse( state ) || state.m_WantsFine )
			{
				s_Coarse.FastRemove( i );
				if ( IsCoarse( state ) )
					QueueTextureJob( *texture, static_cast<uint32>( TEXTUREFLAGS_STREAMABLE ), nullptr, nullptr );
			}
		}
	}

	for ( int i = 0; i < s_Jobs.Count(); )
	{
		auto *job = s_Jobs[i];
		if ( s_StreamingSuspended && ( job->flags & TEXTUREFLAGS_STREAMABLE ) )
		{
			++i;
			continue;
		}
		if ( !job->finished && !job->control )
			StartTextureJob( *job );
		if ( !job->finished )
		{
			++i;
			continue;
		}

		s_Jobs.Remove( i );
		auto &state = TextureAccess::Data( *job->texture );
		if ( state.m_Revision == job->revision )
		{
			if ( job->bytes && !job->error )
			{
				MaterialTransaction transaction;
				++state.m_Revision;
				state.m_CreationFlags |= job->flags & ~TEXTUREFLAGS_STREAMABLE;
				state.m_LoadFailed = !UploadFileTexture( *job->texture, job->image, job->flags );
				TrackStreaming( *job->texture );
			}
			else if ( job->error && !state.m_Revision )
			{
				MaterialTransaction transaction;
				++state.m_Revision;
				state.m_LoadFailed = true;
				WarnTexture( state, job->error );
			}
		}
		if ( job->receiver )
			job->receiver->OnAsyncFindComplete( job->texture, job->args );
		DestroyTextureJob( job );
	}
}

void CollectUnusedTextures()
{
	for ( int i = s_Textures.Count() - 1; i >= 0; --i )
	{
		auto &texture = *s_Textures[i];
		const auto &state = TextureAccess::Data( texture );
		if ( !state.m_Standard && state.m_Refs == 0 )
			RetireTexture( texture );
	}
}

ITextureCompositor *CMaterialSystem::NewTextureCompositor( int, int, const char *, int, uint64, KeyValues *, uint32 )
{
	return nullptr; // Optional texture-compositor feature is not advertised on DX12.
}

bool CMaterialSystem::AddTextureCompositorTemplate( const char *, KeyValues *, int )
{
	return false;
}

bool CMaterialSystem::VerifyTextureCompositorTemplates()
{
	return false;
}
} // namespace materialsystem_mod
