// Allocate lightmap pages and preserve the engine sort and offset contract.
#include "mod_core.h"
#include "mod_queue.h"
#include "lightmaps_internal.h"
#include "materialsystem/materialsystem_config.h"
#include "pixelwriter.h"
#include "tier1/strtools.h"

namespace materialsystem_mod
{
namespace
{
// Packing and sort data are producer-owned. The page table changes only with replay drained.
CLightmapPacker s_Packer;
CUtlVector<LightmapPageView> s_Pages;
uint64 s_AllocationGeneration;
ShaderAPITextureHandle_t s_White[2];
HDRType_t s_PageHDR;
bool s_Released;

// The recording owner maintains the update bracket and pixel writer.
CPixelWriter s_LockedWriter;
int s_LockedPage = -1;
int s_UpdateDepth;

class CLightmapTransaction
{
public:
	CLightmapTransaction() { BeginMaterialTransaction(); }

	~CLightmapTransaction() { EndMaterialTransaction(); }
};

void FinishUpload()
{
	if ( s_LockedPage < 0 )
		return;
	// Other texture operations can change ModifyTexture's selection during an update bracket.
	g_pShaderAPI->ModifyTexture( s_Pages[s_LockedPage].handle );
	g_pShaderAPI->TexUnlock();
	s_LockedPage = -1;
}

void DeletePages()
{
	FinishUpload();
	for ( auto &page : s_Pages )
	{
		if ( page.handle != INVALID_SHADERAPI_TEXTURE_HANDLE )
			g_pShaderAPI->DeleteTexture( page.handle );
		page.handle = INVALID_SHADERAPI_TEXTURE_HANDLE;
	}
}

void Filter( ShaderTexFilterMode_t mode )
{
	g_pShaderAPI->TexMinFilter( mode );
	g_pShaderAPI->TexMagFilter( mode );
}

int EncodeByte( float value )
{
	return RoundFloatToInt( clamp( value, 0.0f, 1.0f ) * 255.0f );
}

int EncodeHDR( float value, float scale )
{
	return static_cast<int>( clamp( value * scale, 0.0f, 65535.0f ) );
}

void CreateWhites()
{
	const float value = HardwareCaps().GetHDRType() == HDR_TYPE_INTEGER ? 1.0f / 16.0f : 1.0f;
	const auto gray = static_cast<uint8>( EncodeByte( LinearToVertexLight( value ) ) );
	uint8 pixel[4] = { gray, gray, gray, 255 };
	const char *names[] = { "[FULLBRIGHT_LIGHTMAP_TEXID]", "[FULLBRIGHT_BUMPED_LIGHTMAP_TEXID]" };
	for ( int role = 0; role < 2; ++role )
	{
		s_White[role] = g_pShaderAPI->CreateTexture( 1, 1, 1, IMAGE_FORMAT_BGRX8888, 1, 1, TEXTURE_CREATE_MANAGED,
		    names[role], TEXTURE_GROUP_LIGHTMAP );
		g_pShaderAPI->ModifyTexture( s_White[role] );
		Filter( SHADER_TEXFILTERMODE_LINEAR );
		g_pShaderAPI->TexImage2D( 0, 0, IMAGE_FORMAT_BGRX8888, 0, 1, 1, IMAGE_FORMAT_BGRX8888, false, pixel );
	}
}

void CreatePages()
{
	s_PageHDR = HardwareCaps().GetHDRType();
	const ImageFormat format = s_PageHDR == HDR_TYPE_NONE ? IMAGE_FORMAT_RGBA8888 :
	    s_PageHDR == HDR_TYPE_INTEGER                     ? IMAGE_FORMAT_RGBA16161616 :
	                                                        IMAGE_FORMAT_RGBA16161616F;
	const int flags = TEXTURE_CREATE_MANAGED | ( s_PageHDR == HDR_TYPE_NONE ? TEXTURE_CREATE_SRGB : 0 );
	const auto filter = g_config.bFilterLightmaps ? SHADER_TEXFILTERMODE_LINEAR : SHADER_TEXFILTERMODE_NEAREST;
	for ( int index = 0; index < s_Pages.Count(); ++index )
	{
		auto &page = s_Pages[index];
		char name[32];
		V_snprintf( name, sizeof( name ), "[lightmap %d]", index );
		page.handle = g_pShaderAPI->CreateTexture( page.width, page.height, 1, format, 1, 1, flags, name,
		    TEXTURE_GROUP_LIGHTMAP );
		g_pShaderAPI->ModifyTexture( page.handle );
		Filter( filter );
		g_pShaderAPI->TexSetPriority( 1 );
		g_pShaderAPI->TexWrap( SHADER_TEXCOORD_S, SHADER_TEXWRAPMODE_CLAMP );
		g_pShaderAPI->TexWrap( SHADER_TEXCOORD_T, SHADER_TEXWRAPMODE_CLAMP );

		CPixelWriter writer;
		if ( !g_pShaderAPI->TexLock( 0, 0, 0, 0, page.width, page.height, writer ) )
			continue;
		for ( int y = 0; y < page.height; ++y )
		{
			writer.Seek( 0, y );
			if ( s_PageHDR == HDR_TYPE_FLOAT )
				for ( int x = 0; x < page.width; ++x )
					writer.WritePixelF( 1.0f, 1.0f, 1.0f );
			else
				for ( int x = 0; x < page.width; ++x )
					writer.WritePixel( 0, 0, 0 );
		}
		g_pShaderAPI->TexUnlock();
	}
}

void NormalizeBump( Vector ( &colors )[4] )
{
	for ( int channel = 0; channel < 3; ++channel )
	{
		const float average = ( colors[1][channel] + colors[2][channel] + colors[3][channel] ) * ( 1.0f / 3.0f );
		const float scale = average != 0.0f ? colors[0][channel] / average : 0.0f;
		for ( int plane = 1; plane < 4; ++plane )
			colors[plane][channel] *= scale;
	}
}

float Peak( const Vector &color )
{
	return std::max( color.x, std::max( color.y, color.z ) );
}

void ClampLDRBump( Vector ( &colors )[4] )
{
	// Share a plane's excess with the other two to preserve the total directional energy.
	const float peaks[] = { 0.0f, Peak( colors[1] ), Peak( colors[2] ), Peak( colors[3] ) };
	if ( std::max( peaks[1], std::max( peaks[2], peaks[3] ) ) <= 1.0f )
		return;
	int order[] = { 3, 2, 1 };
	auto sortPair = [&]( int first, int second )
	{
		if ( peaks[order[first]] < peaks[order[second]] )
			std::swap( order[first], order[second] );
	};
	sortPair( 0, 1 );
	sortPair( 1, 2 );
	sortPair( 0, 1 );
	for ( int i = 0; i < 3; ++i )
	{
		auto &color = colors[order[i]];
		const float peak = Peak( color );
		if ( peak <= 1.0f )
			continue;
		const Vector excess = color * ( ( peak - 1.0f ) / peak );
		color -= excess;
		colors[order[( i + 1 ) % 3]] += excess * 0.5f;
		colors[order[( i + 2 ) % 3]] += excess * 0.5f;
	}
	for ( int plane = 1; plane < 4; ++plane )
		ColorClamp( colors[plane] );
}

template <HDRType_t HDR, int Planes>
void WriteRectangle( const packet::LightmapUpdate &update, int x, int y )
{
	CPixelWriter writers[Planes];
	const float *data[Planes];
	for ( int plane = 0; plane < Planes; ++plane )
	{
		writers[plane] = s_LockedWriter;
		data[plane] = static_cast<const float *>( update.planes[plane].data );
	}
	for ( int row = 0; row < update.height; ++row )
	{
		for ( int plane = 0; plane < Planes; ++plane )
			writers[plane].Seek( x + plane * update.width, y + row );
		for ( int column = 0; column < update.width; ++column )
		{
			const float alpha = data[0][3];
			Vector colors[Planes];
			for ( int plane = 0; plane < Planes; ++plane )
			{
				colors[plane].Init( data[plane][0], data[plane][1], data[plane][2] );
				data[plane] += 4;
			}
			if constexpr ( HDR == HDR_TYPE_NONE )
			{
				for ( int channel = 0; channel < 3; ++channel )
					colors[0][channel] = LinearToVertexLight( colors[0][channel] );
				if constexpr ( Planes == 1 )
					ColorClamp( colors[0] );
			}
			if constexpr ( Planes == 4 && HDR != HDR_TYPE_FLOAT )
			{
				NormalizeBump( colors );
				if constexpr ( HDR == HDR_TYPE_NONE )
					ClampLDRBump( colors );
			}
			for ( int plane = 0; plane < Planes; ++plane )
			{
				const auto &c = colors[plane];
				if constexpr ( HDR == HDR_TYPE_NONE )
					writers[plane].WritePixel( EncodeByte( c.x ), EncodeByte( c.y ), EncodeByte( c.z ),
					    EncodeByte( alpha ) );
				else if constexpr ( HDR == HDR_TYPE_INTEGER )
					writers[plane].WritePixel( EncodeHDR( c.x, 4096.0f ), EncodeHDR( c.y, 4096.0f ),
					    EncodeHDR( c.z, 4096.0f ), EncodeHDR( alpha, 65536.0f ) );
				else
					writers[plane].WritePixelF( c.x, c.y, c.z, alpha );
			}
		}
	}
}

template <int Planes>
void Upload( const packet::LightmapUpdate &update )
{
	const auto &page = s_Pages[update.page];
	const bool coalesce = s_UpdateDepth != 0;
	if ( s_LockedPage != update.page )
	{
		FinishUpload();
		g_pShaderAPI->ModifyTexture( page.handle );
		const bool locked = coalesce ?
		    g_pShaderAPI->TexLock( 0, 0, 0, 0, page.width, page.height, s_LockedWriter ) :
		    g_pShaderAPI->TexLock( 0, 0, update.x, update.y, update.width * Planes, update.height, s_LockedWriter );
		if ( !locked )
			return;
		s_LockedPage = update.page;
	}
	const int x = coalesce ? update.x : 0;
	const int y = coalesce ? update.y : 0;
	switch ( s_PageHDR )
	{
	case HDR_TYPE_NONE:
		WriteRectangle<HDR_TYPE_NONE, Planes>( update, x, y );
		break;
	case HDR_TYPE_INTEGER:
		WriteRectangle<HDR_TYPE_INTEGER, Planes>( update, x, y );
		break;
	case HDR_TYPE_FLOAT:
		WriteRectangle<HDR_TYPE_FLOAT, Planes>( update, x, y );
		break;
	}
	if ( !coalesce )
		FinishUpload();
}

void ApplyUpdate( const packet::LightmapUpdate &update )
{
	if ( update.planes[1].data )
		Upload<4>( update );
	else
		Upload<1>( update );
}

void UpdateBracket( PacketTag tag )
{
	if ( tag == PacketTag::BeginLightmapUpdates )
		++s_UpdateDepth;
	else
	{
		Assert( s_UpdateDepth > 0 );
		if ( --s_UpdateDepth == 0 )
			FinishUpload();
	}
}
} // namespace

void CMaterialSystem::BeginLightmapAllocation()
{
	CLightmapTransaction transaction;
	DeletePages();
	s_Pages.RemoveAll();
	AssignMaterialEnumerationIDs();
	s_Packer.Begin( std::min( kLightmapWidth, HardwareCaps().MaxTextureWidth() ),
	    std::min( kLightmapHeight, HardwareCaps().MaxTextureHeight() ), GetNumMaterials() );
}

void CMaterialSystem::EndLightmapAllocation()
{
	CLightmapTransaction transaction;
	s_Packer.End( HardwareCaps().MaxTextureAspectRatio() );
	s_Pages.SetCount( s_Packer.PageCount() );
	for ( int page = 0; page < s_Pages.Count(); ++page )
		s_Pages[page] = { s_Packer.Width( page ), s_Packer.Height( page ), INVALID_SHADERAPI_TEXTURE_HANDLE };
	if ( !s_Released )
		CreatePages();
	++s_AllocationGeneration;
}

int CMaterialSystem::AllocateLightmap( int width, int height, int xy[2], IMaterial *material )
{
	Assert( material );
	if ( !material )
		return s_Packer.SortCount();
	if ( !s_Packer.FitsEmptyPage( width, height ) )
	{
		static bool warned;
		if ( !warned )
		{
			Warning( "MaterialSystem: lightmap %dx%d cannot fit on a page\n", width, height );
			warned = true;
		}
		xy[0] = xy[1] = 0;
		return -1;
	}
	return s_Packer.Allocate( material->GetEnumerationID(), width, height, xy );
}

int CMaterialSystem::AllocateWhiteLightmap( IMaterial *material )
{
	Assert( material );
	return material ? s_Packer.AllocateWhite( material->GetEnumerationID() ) : s_Packer.SortCount();
}

int CMaterialSystem::GetNumSortIDs()
{
	return s_Packer.SortCount();
}

void CMaterialSystem::GetSortInfo( MaterialSystem_SortInfo_t *out )
{
	int sort = 0;
	for ( auto h = FirstMaterial(); h != InvalidMaterial(); h = NextMaterial( h ) )
	{
		auto *material = GetMaterial( h );
		const auto &range = s_Packer.Range( material->GetEnumerationID() );
		for ( int page = range.first; page <= range.last; ++page )
			out[sort++] = { material, page };
	}
	for ( auto h = FirstMaterial(); h != InvalidMaterial(); h = NextMaterial( h ) )
	{
		auto *material = GetMaterial( h );
		if ( s_Packer.Range( material->GetEnumerationID() ).white && MaterialHasReferences( *material ) )
		{
			const bool bumped = material->GetPropertyFlag( MATERIAL_PROPERTY_NEEDS_BUMPED_LIGHTMAPS );
			out[sort++] = { material,
			    bumped ? MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE_BUMP : MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE };
		}
	}
	Assert( sort == s_Packer.SortCount() );
}

void CMaterialSystem::GetLightmapPageSize( int page, int *width, int *height ) const
{
	const auto view = ResolveLightmapTexture( TEXTURE_LIGHTMAP, page );
	*width = view.width;
	*height = view.height;
}

void CMaterialSystem::ResetMaterialLightmapPageInfo()
{
	s_Packer.ResetRanges();
}

int CMaterialSystem::AllocateDynamicLightmap( int[2], int *, int )
{
	// The SDK census sees no dedicated dynamic pages. Animated styles and dlights update static pages.
	return -1;
}

void CMaterialSystem::BeginUpdateLightmaps()
{
	if ( IsRenderOwner() )
		UpdateBracket( PacketTag::BeginLightmapUpdates );
	else
		AppendPacket( ProducerFrame(), PacketTag::BeginLightmapUpdates, 0 );
}

void CMaterialSystem::EndUpdateLightmaps()
{
	if ( IsRenderOwner() )
		UpdateBracket( PacketTag::EndLightmapUpdates );
	else
		AppendPacket( ProducerFrame(), PacketTag::EndLightmapUpdates, 0 );
}

void CMaterialSystem::UpdateLightmap( int page, int size[2], int xy[2], float *base, float *bump1, float *bump2,
    float *bump3 )
{
	const int planeCount = bump1 && bump2 && bump3 ? 4 : 1;
	if ( !s_Pages.IsValidIndex( page ) || !base || size[0] <= 0 || size[1] <= 0 || xy[0] < 0 || xy[1] < 0 ||
	    size[0] > ( s_Pages[page].width - xy[0] ) / planeCount || size[1] > s_Pages[page].height - xy[1] )
	{
		AssertMsg( false, "Lightmap update is outside its allocated rectangle" );
		return;
	}
	const float *planes[] = { base, bump1, bump2, bump3 };
	packet::LightmapUpdate update{ page, size[0], size[1], xy[0], xy[1], {} };
	const size_t bytes = size_t( size[0] ) * size[1] * 4 * sizeof( float );
	if ( IsRenderOwner() )
	{
		for ( int i = 0; i < planeCount; ++i )
			update.planes[i] = { planes[i], bytes };
		ApplyUpdate( update );
		return;
	}
	auto &frame = ProducerFrame();
	for ( int i = 0; i < planeCount; ++i )
		update.planes[i] = CopyFrameBytes( frame, planes[i], bytes, alignof( float ) );
	*static_cast<packet::LightmapUpdate *>( AppendPacket( frame, PacketTag::UpdateLightmap, sizeof( update ) ) ) = update;
}

void ReplayLightmapPacket( const PacketHeader &header )
{
	if ( header.tag == PacketTag::UpdateLightmap )
		ApplyUpdate( *reinterpret_cast<const packet::LightmapUpdate *>( &header + 1 ) );
	else
		UpdateBracket( header.tag );
}

void FlushLightmapPage( int page )
{
	if ( s_LockedPage >= 0 && s_LockedPage == page )
		FinishUpload();
}

void ReleaseLightmapPages()
{
	DeletePages();
	for ( auto &handle : s_White )
	{
		if ( handle != INVALID_SHADERAPI_TEXTURE_HANDLE )
			g_pShaderAPI->DeleteTexture( handle );
		handle = INVALID_SHADERAPI_TEXTURE_HANDLE;
	}
	s_Released = true;
}

void RestoreLightmapPages()
{
	if ( s_White[0] != INVALID_SHADERAPI_TEXTURE_HANDLE )
		return;
	CreateWhites();
	CreatePages();
	s_Released = false;
	++s_AllocationGeneration;
}

void ShutdownLightmaps()
{
	ReleaseLightmapPages();
	s_Pages.Purge();
	s_Packer.Purge();
	s_UpdateDepth = 0;
	s_Released = false;
}

void SetLightmapFiltering( bool enabled )
{
	const auto filter = enabled ? SHADER_TEXFILTERMODE_LINEAR : SHADER_TEXFILTERMODE_NEAREST;
	for ( const auto &page : s_Pages )
	{
		if ( page.handle == INVALID_SHADERAPI_TEXTURE_HANDLE )
			continue;
		g_pShaderAPI->ModifyTexture( page.handle );
		Filter( filter );
	}
}

LightmapAtlasView BorrowLightmapAtlas()
{
	return { s_Pages.Base(), s_Pages.Count(), s_AllocationGeneration, s_White[0], s_White[1] };
}

StandardTextureView ResolveLightmapTexture( StandardTextureId_t id, int page )
{
	if ( s_Pages.IsValidIndex( page ) )
	{
		const auto &entry = s_Pages[page];
		return { entry.handle, entry.width, entry.height };
	}
	if ( page == MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE_BUMP ||
	    ( page == MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE && id == TEXTURE_LIGHTMAP_BUMPED ) )
		return { s_White[1], 1, 1 };
	if ( page == MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE )
		return { s_White[0], 1, 1 };
	return { INVALID_SHADERAPI_TEXTURE_HANDLE, 1, 1 };
}
} // namespace materialsystem_mod
