// Reads desktop VTFs without depending on the stock bitmap or VTF libraries.
#include "vtf_reader.h"

#include <limits.h>
#include <memory>
#include <stdlib.h>
#include <string.h>

#include "thirdparty/miniz/miniz.h"
#include "thirdparty/zstd/zstd.h"

struct MaterialSystem_Config_t;

#include "../materialsystem_global.h"

namespace materialsystem_mod
{
namespace
{
constexpr uint32_t kFlagAlpha = 0x3000; // One-bit or multi-bit alpha.
constexpr uint32_t kFlagEnvmap = 0x4000;
constexpr uint32_t kInlineResource = 0x02;
constexpr size_t kDictionaryOffset = 80;
constexpr size_t kResourceEntryBytes = 8;
constexpr size_t kMaxImageBytes = INT_MAX; // DX12 upload staging uses an int byte count.
constexpr int kDeflate = 8;
constexpr int kZstd = 93;

// The desktop file is little-endian. File fields can be unaligned.
template <typename T>
T Read( const unsigned char *pData )
{
	T value;
	memcpy( &value, pData, sizeof( value ) );
	return value;
}

struct FormatLayout_t
{
	ImageFormat m_Format = IMAGE_FORMAT_UNKNOWN;
	unsigned int m_nBytes = 0;
	bool m_bBlock = false;

	uint64_t ImageBytes( int nWidth, int nHeight, int nDepth ) const
	{
		if ( m_bBlock )
		{
			nWidth = ( nWidth + 3 ) / 4;
			nHeight = ( nHeight + 3 ) / 4;
		}
		return static_cast<uint64_t>( nWidth ) * nHeight * nDepth * m_nBytes;
	}
};

FormatLayout_t GetDiskFormat( uint32_t nDiskFormat, int nMinor )
{
	// The desktop engines share the first 30 color formats. Below, the two numbering schemes diverge.
	static constexpr FormatLayout_t kCommon[] = {
	    { IMAGE_FORMAT_RGBA8888, 4 },
	    { IMAGE_FORMAT_ABGR8888, 4 },
	    { IMAGE_FORMAT_RGB888, 3 },
	    { IMAGE_FORMAT_BGR888, 3 },
	    { IMAGE_FORMAT_RGB565, 2 },
	    { IMAGE_FORMAT_I8, 1 },
	    { IMAGE_FORMAT_IA88, 2 },
	    { IMAGE_FORMAT_P8, 1 },
	    { IMAGE_FORMAT_A8, 1 },
	    { IMAGE_FORMAT_RGB888_BLUESCREEN, 3 },
	    { IMAGE_FORMAT_BGR888_BLUESCREEN, 3 },
	    { IMAGE_FORMAT_ARGB8888, 4 },
	    { IMAGE_FORMAT_BGRA8888, 4 },
	    { IMAGE_FORMAT_DXT1, 8, true },
	    { IMAGE_FORMAT_DXT3, 16, true },
	    { IMAGE_FORMAT_DXT5, 16, true },
	    { IMAGE_FORMAT_BGRX8888, 4 },
	    { IMAGE_FORMAT_BGR565, 2 },
	    { IMAGE_FORMAT_BGRX5551, 2 },
	    { IMAGE_FORMAT_BGRA4444, 2 },
	    { IMAGE_FORMAT_DXT1_ONEBITALPHA, 8, true },
	    { IMAGE_FORMAT_BGRA5551, 2 },
	    { IMAGE_FORMAT_UV88, 2 },
	    { IMAGE_FORMAT_UVWQ8888, 4 },
	    { IMAGE_FORMAT_RGBA16161616F, 8 },
	    { IMAGE_FORMAT_RGBA16161616, 8 },
	    { IMAGE_FORMAT_UVLX8888, 4 },
	    { IMAGE_FORMAT_R32F, 4 },
	    { IMAGE_FORMAT_RGB323232F, 12 },
	    { IMAGE_FORMAT_RGBA32323232F, 16 },
	};
	if ( nDiskFormat < sizeof( kCommon ) / sizeof( kCommon[0] ) )
		return kCommon[nDiskFormat];

	constexpr FormatLayout_t kBC4{ IMAGE_FORMAT_ATI1N, 8, true };
	constexpr FormatLayout_t kBC5{ IMAGE_FORMAT_ATI2N, 16, true };
	if ( nMinor < 5 )
	{
		switch ( nDiskFormat )
		{
		case 37:
			return kBC5;
		case 38:
			return kBC4;
		case 39:
			return kCommon[IMAGE_FORMAT_DXT1];
		case 40:
			return kCommon[IMAGE_FORMAT_DXT5];
		default:
			return {};
		}
	}

	switch ( nDiskFormat )
	{
	case 30:
		return { IMAGE_FORMAT_RG1616F, 4 };
	case 34:
		return kBC5;
	case 35:
		return kBC4;
	case 36:
		return { IMAGE_FORMAT_RGBA1010102, 4 };
	case 38:
		return { IMAGE_FORMAT_R16F, 2 };
	default:
		break;
	}
	if ( nMinor == 6 )
	{
		switch ( nDiskFormat )
		{
		case 69:
			return { IMAGE_FORMAT_R8, 1 };
		case 70:
			return { IMAGE_FORMAT_BC7, 16, true };
		case 71:
			return { IMAGE_FORMAT_BC6H_SF16, 16, true };
		case 72:
			return { IMAGE_FORMAT_BC6H_UF16, 16, true };
		case 73:
			return kBC5;
		case 74:
			return kBC4;
		default:
			break;
		}
	}
	return {};
}
} // namespace

bool VtfResource_t::ReadUInt32( uint32_t &nValue ) const
{
	if ( m_Data.m_nSize != sizeof( nValue ) )
		return false;
	nValue = Read<uint32_t>( m_Data.m_pData );
	return true;
}

CVtfReader::~CVtfReader()
{
	free( m_pDecoded );
}

void CVtfReader::Reset()
{
	free( m_pDecoded );
	m_pDecoded = nullptr;
	m_pImage = nullptr;
	m_Info = {};
	m_Thumbnail = {};
	m_nResourceCount = 0;
}

bool CVtfReader::Load( const void *pData, size_t nSize, const char *pName )
{
	Reset();
	if ( const char *pError = Parse( { static_cast<const unsigned char *>( pData ), nSize } ) )
	{
		Reset();
		Warning( "VTF %s: %s\n", pName ? pName : "<memory>", pError );
		return false;
	}
	return true;
}

VtfBytes_t CVtfReader::GetImage( int nMip, int nFrame, int nFace ) const
{
	if ( nMip < 0 || nMip >= m_Info.m_nMipCount || nFrame < 0 || nFrame >= m_Info.m_nFrameCount ||
	    nFace < 0 || nFace >= m_Info.m_nFaceCount )
		return {};
	const Mip_t &mip = m_Mips[nMip];
	const size_t nIndex = nFrame * m_Info.m_nFaceCount + nFace;
	return { m_pImage + mip.m_nOffset + nIndex * mip.m_nImageBytes, mip.m_nImageBytes };
}

const VtfResource_t *CVtfReader::GetResource( int nIndex ) const
{
	return nIndex >= 0 && nIndex < m_nResourceCount ? &m_Resources[nIndex] : nullptr;
}

const VtfResource_t *CVtfReader::FindResource( uint32_t nTag ) const
{
	for ( int i = 0; i < m_nResourceCount; ++i )
	{
		if ( m_Resources[i].m_nTag == nTag )
			return &m_Resources[i];
	}
	return nullptr;
}

bool CVtfReader::ParseResources( VtfBytes_t file, size_t nHeaderSize )
{
	const uint32_t nCount = Read<uint32_t>( file.m_pData + 68 );
	if ( nCount > kMaxResourceCount || nCount > ( nHeaderSize - kDictionaryOffset ) / kResourceEntryBytes )
		return false;

	for ( uint32_t i = 0; i < nCount; ++i )
	{
		const size_t nEntry = kDictionaryOffset + i * kResourceEntryBytes;
		const uint32_t nTypeAndFlags = Read<uint32_t>( file.m_pData + nEntry );
		const uint32_t nTag = nTypeAndFlags & 0xffffff;
		const uint32_t nFlags = nTypeAndFlags >> 24;
		if ( FindResource( nTag ) )
			return false;
		VtfResource_t &resource = m_Resources[m_nResourceCount++];
		resource.m_nTag = nTag;
		resource.m_nFlags = nFlags;
		if ( nFlags & kInlineResource )
		{
			if ( nTag == VTF_RESOURCE_THUMBNAIL || nTag == VTF_RESOURCE_IMAGE || nTag == VTF_RESOURCE_AXC )
				return false;
			resource.m_nFileOffset = nEntry + 4;
			resource.m_Data = { file.m_pData + nEntry + 4, 4 };
			continue;
		}
		const size_t nOffset = Read<uint32_t>( file.m_pData + nEntry + 4 );
		if ( nOffset < nHeaderSize || nOffset > file.m_nSize )
			return false;
		resource.m_nFileOffset = nOffset;
	}

	// Directory order is by tag, not necessarily by file offset. The two image chunks have no size prefix.
	for ( int i = 0; i < m_nResourceCount; ++i )
	{
		VtfResource_t &resource = m_Resources[i];
		if ( resource.m_nFlags & kInlineResource )
			continue;
		const size_t nOffset = resource.m_nFileOffset;
		size_t nEnd = file.m_nSize;
		for ( int j = 0; j < m_nResourceCount; ++j )
		{
			const VtfResource_t &next = m_Resources[j];
			if ( !( next.m_nFlags & kInlineResource ) && next.m_nFileOffset > nOffset && next.m_nFileOffset < nEnd )
				nEnd = next.m_nFileOffset;
		}
		const size_t nSpan = nEnd - nOffset;
		const unsigned char *pChunk = file.m_pData + nOffset;
		if ( resource.m_nTag == VTF_RESOURCE_IMAGE || resource.m_nTag == VTF_RESOURCE_THUMBNAIL )
		{
			resource.m_Data = { pChunk, nSpan };
			continue;
		}
		if ( nSpan < sizeof( uint32_t ) )
			return false;
		const size_t nSize = Read<uint32_t>( pChunk );
		if ( nSize > nSpan - sizeof( uint32_t ) )
			return false;
		resource.m_Data = { pChunk + sizeof( uint32_t ), nSize };
	}
	return true;
}

const char *CVtfReader::Parse( VtfBytes_t file )
{
	const unsigned char *p = file.m_pData;
	if ( !p || file.m_nSize < 16 || memcmp( p, "VTF\0", 4 ) != 0 || Read<uint32_t>( p + 4 ) != 7 )
		return "not a desktop VTF 7.x file";
	const uint32_t nMinor = Read<uint32_t>( p + 8 );
	if ( nMinor > 6 )
		return "unsupported VTF version";
	const size_t nHeaderSize = Read<uint32_t>( p + 12 );
	constexpr size_t kMinHeaderByVersion[] = { 63, 63, 65, kDictionaryOffset };
	const size_t nMinHeader = kMinHeaderByVersion[Min( nMinor, 3u )];
	if ( nHeaderSize < nMinHeader || nHeaderSize > file.m_nSize )
		return "invalid header size";

	m_Info.m_nVersionMinor = static_cast<int>( nMinor );
	m_Info.m_nWidth = Read<uint16_t>( p + 16 );
	m_Info.m_nHeight = Read<uint16_t>( p + 18 );
	m_Info.m_nFlags = Read<uint32_t>( p + 20 );
	m_Info.m_nFrameCount = Read<uint16_t>( p + 24 );
	m_Info.m_nFirstFrame = Read<uint16_t>( p + 26 );
	memcpy( m_Info.m_Reflectivity, p + 32, sizeof( m_Info.m_Reflectivity ) );
	m_Info.m_flBumpScale = Read<float>( p + 48 );
	const FormatLayout_t format = GetDiskFormat( Read<uint32_t>( p + 52 ), m_Info.m_nVersionMinor );
	if ( format.m_Format == IMAGE_FORMAT_UNKNOWN )
		return "unsupported image format";
	m_Info.m_Format = format.m_Format;
	if ( m_Info.m_Format == IMAGE_FORMAT_DXT1 && ( m_Info.m_nFlags & kFlagAlpha ) )
		m_Info.m_Format = IMAGE_FORMAT_DXT1_ONEBITALPHA;
	m_Info.m_nMipCount = p[56];
	m_Info.m_nDepth = nMinor >= 2 ? Read<uint16_t>( p + 63 ) : 1;
	if ( !m_Info.m_nWidth || !m_Info.m_nHeight || !m_Info.m_nDepth || !m_Info.m_nFrameCount || !m_Info.m_nMipCount ||
	    m_Info.m_nMipCount > kMaxMipCount )
		return "invalid texture dimensions or subresource counts";
	const int nLargest = Max( Max( m_Info.m_nWidth, m_Info.m_nHeight ), m_Info.m_nDepth );
	if ( !( nLargest >> ( m_Info.m_nMipCount - 1 ) ) )
		return "too many mip levels for the dimensions";

	size_t nThumbnailBytes = 0;
	if ( p[61] && p[62] )
	{
		const FormatLayout_t thumbnail = GetDiskFormat( Read<uint32_t>( p + 57 ), m_Info.m_nVersionMinor );
		if ( thumbnail.m_Format == IMAGE_FORMAT_UNKNOWN )
			return "unsupported thumbnail format";
		m_Info.m_nThumbnailWidth = p[61];
		m_Info.m_nThumbnailHeight = p[62];
		m_Info.m_ThumbnailFormat = thumbnail.m_Format;
		nThumbnailBytes = static_cast<size_t>( thumbnail.ImageBytes( p[61], p[62], 1 ) );
	}

	VtfBytes_t image;
	if ( nMinor < 3 )
	{
		if ( nThumbnailBytes > file.m_nSize - nHeaderSize )
			return "truncated thumbnail";
		if ( nThumbnailBytes )
			m_Thumbnail = { p + nHeaderSize, nThumbnailBytes };
		const size_t nImageStart = nHeaderSize + nThumbnailBytes;
		image = { p + nImageStart, file.m_nSize - nImageStart };
	}
	else
	{
		if ( !ParseResources( file, nHeaderSize ) )
			return "invalid resource directory or data range";
		if ( nThumbnailBytes )
		{
			const VtfResource_t *pThumbnail = FindResource( VTF_RESOURCE_THUMBNAIL );
			if ( !pThumbnail || nThumbnailBytes > pThumbnail->m_Data.m_nSize )
				return "missing or truncated thumbnail";
			m_Thumbnail = { pThumbnail->m_Data.m_pData, nThumbnailBytes };
		}
		const VtfResource_t *pImage = FindResource( VTF_RESOURCE_IMAGE );
		if ( !pImage )
			return "missing image resource";
		image = pImage->m_Data;
	}

	size_t nBytesPerFace = 0;
	for ( int i = m_Info.m_nMipCount - 1; i >= 0; --i )
	{
		const int nWidth = Max( 1, m_Info.m_nWidth >> i );
		const int nHeight = Max( 1, m_Info.m_nHeight >> i );
		const int nDepth = Max( 1, m_Info.m_nDepth >> i );
		const uint64_t nBytes = format.ImageBytes( nWidth, nHeight, nDepth );
		if ( nBytes > kMaxImageBytes / m_Info.m_nFrameCount - nBytesPerFace )
			return "image is too large for texture staging";
		m_Mips[i].m_nImageBytes = static_cast<size_t>( nBytes );
		nBytesPerFace += static_cast<size_t>( nBytes );
	}

	m_Info.m_nFaceCount = 1;
	if ( m_Info.m_nFlags & kFlagEnvmap )
	{
		// Some pre-7.5 tools omit the seventh (spheremap) face. Infer it from the image extent.
		const bool bSpheremap = nMinor >= 1 && nMinor < 5 &&
		    nBytesPerFace <= image.m_nSize / ( m_Info.m_nFrameCount * 7 );
		m_Info.m_nFaceCount = bSpheremap ? 7 : 6;
	}
	const int nImagesPerMip = m_Info.m_nFrameCount * m_Info.m_nFaceCount;
	if ( nBytesPerFace > kMaxImageBytes / nImagesPerMip )
		return "image is too large for texture staging";
	size_t nTotalBytes = 0;
	for ( int i = m_Info.m_nMipCount - 1; i >= 0; --i )
	{
		m_Mips[i].m_nOffset = nTotalBytes;
		nTotalBytes += m_Mips[i].m_nImageBytes * nImagesPerMip;
	}

	const VtfResource_t *pAXC = nMinor == 6 ? FindResource( VTF_RESOURCE_AXC ) : nullptr;
	if ( pAXC )
		return Decompress( image, pAXC->m_Data, nTotalBytes );
	if ( nTotalBytes > image.m_nSize )
		return "truncated image data";
	m_pImage = image.m_pData;
	return nullptr;
}

const char *CVtfReader::Decompress( VtfBytes_t image, VtfBytes_t axc, size_t nDecodedBytes )
{
	if ( axc.m_nSize < 4 )
		return "truncated AXC header";
	m_Info.m_nCompressionLevel = Read<int16_t>( axc.m_pData );
	m_Info.m_nCompressionMethod = Read<int16_t>( axc.m_pData + 2 );
	if ( m_Info.m_nCompressionMethod <= 0 )
		m_Info.m_nCompressionMethod = kDeflate; // Early AXC writers left the method field zero.
	if ( m_Info.m_nCompressionLevel == 0 )
	{
		if ( nDecodedBytes > image.m_nSize )
			return "truncated image data";
		m_pImage = image.m_pData;
		return nullptr;
	}
	const bool bZstd = m_Info.m_nCompressionMethod == kZstd;
	if ( !bZstd && m_Info.m_nCompressionMethod != kDeflate )
		return "unsupported AXC compression method";
	const int nImagesPerMip = m_Info.m_nFrameCount * m_Info.m_nFaceCount;
	const size_t nChunks = static_cast<size_t>( nImagesPerMip ) * m_Info.m_nMipCount;
	if ( nChunks > ( axc.m_nSize - 4 ) / sizeof( uint32_t ) )
		return "truncated AXC chunk table";

	// Bound the encoded ranges before allocating any image storage. AXC encodes one stream per frame/face/mip.
	const unsigned char *pLengths = axc.m_pData + 4;
	size_t nEncodedBytes = 0;
	for ( size_t i = 0; i < nChunks; ++i )
	{
		const size_t nChunk = Read<uint32_t>( pLengths + i * sizeof( uint32_t ) );
		if ( !nChunk || nChunk > image.m_nSize - nEncodedBytes )
			return "invalid AXC chunk length";
		nEncodedBytes += nChunk;
	}
	m_pDecoded = static_cast<unsigned char *>( malloc( nDecodedBytes ) );
	if ( !m_pDecoded )
		return "cannot allocate AXC image data";

	std::unique_ptr<ZSTD_DCtx, decltype( &ZSTD_freeDCtx )> zstd( bZstd ? ZSTD_createDCtx() : nullptr, ZSTD_freeDCtx );
	if ( bZstd && !zstd )
		return "cannot allocate AXC Zstd decompressor";
	const unsigned char *pSrc = image.m_pData;
	unsigned char *pDst = m_pDecoded;
	for ( int i = m_Info.m_nMipCount - 1; i >= 0; --i )
	{
		const size_t nOutput = m_Mips[i].m_nImageBytes;
		for ( int j = 0; j < nImagesPerMip; ++j )
		{
			const size_t nInput = Read<uint32_t>( pLengths );
			if ( bZstd )
			{
				if ( ZSTD_decompressDCtx( zstd.get(), pDst, nOutput, pSrc, nInput ) != nOutput )
					return "invalid AXC Zstd stream";
			}
			else
			{
				tinfl_decompressor inflater;
				tinfl_init( &inflater );
				size_t nIn = nInput, nOut = nOutput;
				constexpr uint32_t kInflateFlags = TINFL_FLAG_PARSE_ZLIB_HEADER |
				    TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF;
				const tinfl_status status = tinfl_decompress( &inflater, pSrc, &nIn, pDst, pDst, &nOut, kInflateFlags );
				if ( status != TINFL_STATUS_DONE || nIn != nInput || nOut != nOutput )
					return "invalid AXC Deflate stream";
			}
			pLengths += sizeof( uint32_t );
			pSrc += nInput;
			pDst += nOutput;
		}
	}
	m_pImage = m_pDecoded;
	return nullptr;
}
} // namespace materialsystem_mod
