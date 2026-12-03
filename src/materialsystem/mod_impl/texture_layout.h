// Validate and visit VTF upload views without touching a GPU or an SDK image-format table.
#pragma once

#include "vtf_reader.h"
#include <algorithm>

namespace materialsystem_mod
{
struct TextureExtent
{
	int width = 1, height = 1, depth = 1;
};

inline TextureExtent MipExtent( TextureExtent size, int mip )
{
	return { std::max( 1, size.width >> mip ), std::max( 1, size.height >> mip ),
	    std::max( 1, size.depth >> mip ) };
}

inline int TextureMipCount( TextureExtent size )
{
	int count = 1;
	for ( int side = std::max( { size.width, size.height, size.depth } ); side > 1; side >>= 1 )
		++count;
	return count;
}

struct TextureFormatLayout
{
	int bytes, block;

	size_t Row( int width ) const { return static_cast<size_t>( ( width + block - 1 ) / block ) * bytes; }

	size_t Slice( TextureExtent size ) const { return Row( size.width ) * ( ( size.height + block - 1 ) / block ); }

	size_t Bytes( TextureExtent size ) const { return Slice( size ) * size.depth; }
};

inline TextureFormatLayout TextureLayout( ImageFormat format )
{
	switch ( format )
	{
	case IMAGE_FORMAT_DXT1:
	case IMAGE_FORMAT_DXT1_ONEBITALPHA:
	case IMAGE_FORMAT_DXT1_RUNTIME:
	case IMAGE_FORMAT_ATI1N:
		return { 8, 4 };
	case IMAGE_FORMAT_DXT3:
	case IMAGE_FORMAT_DXT5:
	case IMAGE_FORMAT_DXT5_RUNTIME:
	case IMAGE_FORMAT_ATI2N:
	case IMAGE_FORMAT_BC6H_SF16:
	case IMAGE_FORMAT_BC6H_UF16:
	case IMAGE_FORMAT_BC7:
		return { 16, 4 };
	case IMAGE_FORMAT_I8:
	case IMAGE_FORMAT_P8:
	case IMAGE_FORMAT_A8:
	case IMAGE_FORMAT_R8:
		return { 1, 1 };
	case IMAGE_FORMAT_RGB565:
	case IMAGE_FORMAT_IA88:
	case IMAGE_FORMAT_BGR565:
	case IMAGE_FORMAT_BGRX5551:
	case IMAGE_FORMAT_BGRA4444:
	case IMAGE_FORMAT_BGRA5551:
	case IMAGE_FORMAT_UV88:
	case IMAGE_FORMAT_NV_DST16:
	case IMAGE_FORMAT_ATI_DST16:
	case IMAGE_FORMAT_R16F:
		return { 2, 1 };
	case IMAGE_FORMAT_RGB888:
	case IMAGE_FORMAT_BGR888:
	case IMAGE_FORMAT_RGB888_BLUESCREEN:
	case IMAGE_FORMAT_BGR888_BLUESCREEN:
		return { 3, 1 };
	case IMAGE_FORMAT_RGBA8888:
	case IMAGE_FORMAT_ABGR8888:
	case IMAGE_FORMAT_ARGB8888:
	case IMAGE_FORMAT_BGRA8888:
	case IMAGE_FORMAT_BGRX8888:
	case IMAGE_FORMAT_UVWQ8888:
	case IMAGE_FORMAT_UVLX8888:
	case IMAGE_FORMAT_R32F:
	case IMAGE_FORMAT_NV_DST24:
	case IMAGE_FORMAT_NV_INTZ:
	case IMAGE_FORMAT_NV_RAWZ:
	case IMAGE_FORMAT_ATI_DST24:
	case IMAGE_FORMAT_RG1616F:
	case IMAGE_FORMAT_RGBA1010102:
	case IMAGE_FORMAT_RG1616:
	case IMAGE_FORMAT_R11G11B10F:
		return { 4, 1 };
	case IMAGE_FORMAT_RGBA16161616:
	case IMAGE_FORMAT_RGBA16161616F:
		return { 8, 1 };
	case IMAGE_FORMAT_RGB323232F:
		return { 12, 1 };
	case IMAGE_FORMAT_RGBA32323232F:
		return { 16, 1 };
	default:
		return { 0, 1 };
	}
}

// File mip indexes include picmip; destination indexes start at zero. A seventh face is never a cube face.
struct VtfUploadRange
{
	int firstMip, mipCount, firstFace, faceCount;
};

inline VtfUploadRange SelectVtfUpload( const VtfInfo_t &info, int mipSkip, bool mipmapped, bool nativeCube )
{
	const int firstMip = std::clamp( mipSkip, 0, info.m_nMipCount - 1 );
	return { firstMip, mipmapped ? info.m_nMipCount - firstMip : 1,
	    !nativeCube && info.m_nFaceCount == 7 ? 6 : 0,
	    nativeCube && info.m_nFaceCount > 1 ? 6 : 1 };
}

template <typename Visitor>
bool VisitVtfFrame( const CVtfReader &reader, VtfUploadRange range, int frame, const Visitor &visit )
{
	const VtfInfo_t &info = reader.GetInfo();
	const TextureExtent top{ info.m_nWidth, info.m_nHeight, info.m_nDepth };
	const TextureFormatLayout layout = TextureLayout( info.m_Format );
	for ( int face = 0; face < range.faceCount; ++face )
	{
		for ( int mip = 0; mip < range.mipCount; ++mip )
		{
			const int sourceMip = mip + range.firstMip;
			const TextureExtent size = MipExtent( top, sourceMip );
			const VtfBytes_t bytes = reader.GetImage( sourceMip, frame, face + range.firstFace );
			if ( !bytes.m_pData || bytes.m_nSize != layout.Bytes( size ) )
				return false;
			visit( mip, face, size, bytes );
		}
	}
	return true;
}
} // namespace materialsystem_mod
