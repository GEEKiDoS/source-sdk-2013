// Expose the material host services needed by the DX12 device.
#include "mod_core.h"
#include "mod_queue.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/materialsystem_config.h"
#include <limits.h>

namespace materialsystem_mod
{
namespace
{
// The SDK bitmap library predates these enum values. Keep native formats out of its format table.
constexpr ImageFormatInfo_t kNativeFormats[] = {
    { "R8", 1, 8, 0, 0, 0, false },
    { "BC7", 0, 0, 0, 0, 0, true },
    { "BC6H_SF16", 0, 0, 0, 0, 0, true },
    { "BC6H_UF16", 0, 0, 0, 0, 0, true },
    { "RG1616F", 4, 16, 16, 0, 0, false },
    { "R16F", 2, 16, 0, 0, 0, false },
    { "RGBA1010102", 4, 10, 10, 10, 2, false },
    { "RG1616", 4, 16, 16, 0, 0, false },
    { "R11G11B10F", 4, 11, 11, 10, 0, false },
};
static_assert( _countof( kNativeFormats ) == NUM_IMAGE_FORMATS - IMAGE_FORMAT_R8 );

int Blocks( int pixels )
{
	return 1 + ( pixels - 1 ) / 4;
}

size_t RowBytes( int width, const ImageFormatInfo_t &info )
{
	return info.m_IsCompressed ? size_t( Blocks( width ) ) * 16 : size_t( width ) * info.m_NumBytes;
}

StandardTextureView StandardTexture( StandardTextureId_t id, bool sampling )
{
	switch ( id )
	{
	case TEXTURE_LIGHTMAP:
	case TEXTURE_LIGHTMAP_BUMPED:
	{
		const int page = ImmediateLightmapPage();
		if ( sampling && page >= 0 )
			FlushLightmapPage( page );
		return page == MATERIAL_SYSTEM_LIGHTMAP_PAGE_USER_DEFINED ? ImmediateLightmapTexture() :
			ResolveLightmapTexture( id, page );
	}
	case TEXTURE_LIGHTMAP_FULLBRIGHT:
		return ResolveLightmapTexture( id, MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE );
	case TEXTURE_LIGHTMAP_BUMPED_FULLBRIGHT:
		return ResolveLightmapTexture( id, MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE_BUMP );
	default:
		return ResolveStandardTexture( id );
	}
}
} // namespace

// ShaderUtil is a view of the app system's state; connecting it does not acquire another device.
bool CShaderUtil::Connect( CreateInterfaceFn factory )
{
	return factory &&
	    factory( MATERIAL_SYSTEM_INTERFACE_VERSION, nullptr ) == static_cast<IMaterialSystem *>( &MaterialSystem() );
}

void CShaderUtil::Disconnect() {}

InitReturnVal_t CShaderUtil::Init()
{
	return INIT_OK;
}

void CShaderUtil::Shutdown() {}

void *CShaderUtil::QueryInterface( const char *name )
{
	return !V_strcmp( name, SHADER_UTIL_INTERFACE_VERSION ) ? static_cast<IShaderUtil *>( this ) : nullptr;
}

MaterialSystem_Config_t &CShaderUtil::GetConfig()
{
	return g_config;
}

bool CShaderUtil::ConvertImageFormat( unsigned char *source, ImageFormat sourceFormat, unsigned char *destination,
                                      ImageFormat destFormat, int width, int height, int sourceStride, int destStride )
{
	if ( sourceFormat < IMAGE_FORMAT_R8 && destFormat < IMAGE_FORMAT_R8 )
		return ImageLoader::ConvertImageFormat( source, sourceFormat, destination, destFormat, width, height,
		                                        sourceStride, destStride );
	// Native uploads preserve authored data. No CPU transcoder for the new formats is exposed by this ABI.
	if ( sourceFormat != destFormat || sourceFormat >= NUM_IMAGE_FORMATS || width <= 0 || height <= 0 )
		return false;
	const ImageFormatInfo_t &info = ImageFormatInfo( sourceFormat );
	const size_t row = RowBytes( width, info );
	const size_t srcPitch = sourceStride ? static_cast<size_t>( sourceStride ) : row;
	const size_t dstPitch = destStride ? static_cast<size_t>( destStride ) : row;
	if ( sourceStride < 0 || destStride < 0 || srcPitch < row || dstPitch < row )
		return false;
	const int rows = info.m_IsCompressed ? Blocks( height ) : height;
	if ( srcPitch == row && dstPitch == row )
		memmove( destination, source, row * rows );
	else
	{
		for ( int y = 0; y < rows; ++y )
			memmove( destination + y * dstPitch, source + y * srcPitch, row );
	}
	return true;
}

int CShaderUtil::GetMemRequired( int width, int height, int depth, ImageFormat format, bool mipmap )
{
	if ( format < IMAGE_FORMAT_R8 )
		return ImageLoader::GetMemRequired( width, height, depth, format, mipmap );
	if ( format >= NUM_IMAGE_FORMATS || width <= 0 || height <= 0 )
		return 0;
	const ImageFormatInfo_t &info = ImageFormatInfo( format );
	depth = Max( 1, depth );
	size_t bytes = 0;
	for ( ;; )
	{
		const size_t row = RowBytes( width, info );
		const size_t rows = info.m_IsCompressed ? Blocks( height ) : height;
		const size_t limit = ( INT_MAX - bytes ) / depth;
		if ( row > limit / rows )
			return 0;
		bytes += row * rows * depth;
		if ( !mipmap || ( width == 1 && height == 1 && depth == 1 ) )
			return static_cast<int>( bytes );
		width = Max( 1, width >> 1 );
		height = Max( 1, height >> 1 );
		depth = Max( 1, depth >> 1 );
	}
}

const ImageFormatInfo_t &CShaderUtil::ImageFormatInfo( ImageFormat format ) const
{
	if ( format >= IMAGE_FORMAT_R8 )
	{
		Assert( format < NUM_IMAGE_FORMATS );
		return kNativeFormats[format - IMAGE_FORMAT_R8];
	}
	return ImageLoader::ImageFormatInfo( format );
}

void CShaderUtil::BindStandardTexture( Sampler_t sampler, StandardTextureId_t id )
{
	const auto handle = StandardTexture( id, true ).handle;
	g_pShaderAPI->BindTexture( sampler, handle );
	if ( id == TEXTURE_LIGHTMAP_BUMPED )
	{
		g_pShaderAPI->BindTexture( static_cast<Sampler_t>( sampler + 1 ), handle );
		g_pShaderAPI->BindTexture( static_cast<Sampler_t>( sampler + 2 ), handle );
	}
}

void CShaderUtil::BindStandardVertexTexture( VertexTextureSampler_t sampler, StandardTextureId_t id )
{
	g_pShaderAPI->BindVertexTexture( sampler, StandardTexture( id, true ).handle );
}

void CShaderUtil::GetStandardTextureDimensions( int *width, int *height, StandardTextureId_t id )
{
	const StandardTextureView view = StandardTexture( id, false );
	*width = view.width;
	*height = view.height;
}

void CShaderUtil::GetLightmapDimensions( int *width, int *height )
{
	GetStandardTextureDimensions( width, height, TEXTURE_LIGHTMAP );
}

void CShaderUtil::ReleaseShaderObjects()
{
	materialsystem_mod::ReleaseShaderObjects();
}

void CShaderUtil::RestoreShaderObjects( CreateInterfaceFn factory, int changeFlags )
{
	materialsystem_mod::RestoreShaderObjects( factory, changeFlags );
}

bool CShaderUtil::IsInStubMode()
{
	return MaterialSystem().IsInStubMode();
}

bool CShaderUtil::InEditorMode() const
{
	return MaterialSystem().InEditorMode();
}

bool CShaderUtil::InFlashlightMode() const
{
	IMatRenderContext *context = ImmediateContext();
	return context && context->GetFlashlightMode();
}

void CShaderUtil::NoteAnisotropicLevel( int level )
{
	g_config.m_nForceAnisotropicLevel = level;
}

MorphFormat_t CShaderUtil::GetBoundMorphFormat()
{
	return ImmediateMorphFormat();
}

ITexture *CShaderUtil::GetRenderTargetEx( int index )
{
	return ImmediateRenderTarget( index );
}

void CShaderUtil::DrawClearBufferQuad( unsigned char r, unsigned char g, unsigned char b, unsigned char a,
                                       bool clearColor, bool clearAlpha, bool clearDepth )
{
	DrawImmediateClearQuad( r, g, b, a, clearColor, clearAlpha, clearDepth );
}

bool CShaderUtil::OnDrawMesh( IMesh *mesh, int firstIndex, int count )
{
	if ( IsInStubMode() )
		return false;
	if ( IsRenderThreadSafe() )
		return true;
	QueueStaticDraw( mesh, firstIndex, count );
	return false;
}

bool CShaderUtil::OnDrawMesh( IMesh *mesh, CPrimList *lists, int count )
{
	if ( IsInStubMode() )
		return false;
	if ( IsRenderThreadSafe() )
		return true;
	QueueStaticDraw( mesh, lists, count );
	return false;
}

bool CShaderUtil::OnSetFlexMesh( IMesh *mesh, IMesh *flex, int byteOffset )
{
	if ( IsRenderThreadSafe() )
		return true;
	QueueStaticFlexMesh( mesh, flex, byteOffset );
	return false;
}

bool CShaderUtil::OnSetColorMesh( IMesh *mesh, IMesh *color, int byteOffset )
{
	if ( IsRenderThreadSafe() )
		return true;
	QueueStaticColorMesh( mesh, color, byteOffset );
	return false;
}

bool CShaderUtil::OnSetPrimitiveType( IMesh *mesh, MaterialPrimitiveType_t primitive )
{
	if ( IsRenderThreadSafe() )
		return true;
	QueueStaticPrimitive( mesh, primitive );
	return false;
}

bool CShaderUtil::OnFlushBufferedPrimitives()
{
	if ( IsRenderThreadSafe() )
		return true;
	QueueFlush();
	return false;
}

void CShaderUtil::SyncMatrices()
{
	SyncImmediateMatrices();
}

void CShaderUtil::SyncMatrix( MaterialMatrixMode_t mode )
{
	SyncImmediateMatrix( mode );
}

int CShaderUtil::MaxHWMorphBatchCount() const
{
	return 0;
} // Optional hardware morph is not provided by this host.

void CShaderUtil::GetCurrentColorCorrection( ShaderColorCorrectionInfo_t *info )
{
	g_pColorCorrectionSystem->GetCurrentColorCorrection( info );
}

void CShaderUtil::OnThreadEvent( uint32 event )
{
	HandleShaderThreadEvent( event );
}

MaterialThreadMode_t CShaderUtil::GetThreadMode()
{
	return MaterialSystem().GetThreadMode();
}

bool CShaderUtil::IsRenderThreadSafe()
{
	return MaterialSystem().IsRenderThreadSafe();
}

void CShaderUtil::UncacheUnusedMaterials( bool recompute )
{
	MaterialSystem().UncacheUnusedMaterials( recompute );
}
} // namespace materialsystem_mod
