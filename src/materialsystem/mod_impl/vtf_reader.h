// Loads desktop VTF metadata and exposes tightly packed texture data for upload.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "bitmap/imageformat.h"

namespace materialsystem_mod
{
constexpr uint32_t VtfResourceTag( char a, char b, char c )
{
	return static_cast<uint32_t>( a ) | ( static_cast<uint32_t>( b ) << 8 ) | ( static_cast<uint32_t>( c ) << 16 );
}

enum VtfResourceTag_t : uint32_t
{
	VTF_RESOURCE_THUMBNAIL = 0x01,
	VTF_RESOURCE_PARTICLE_SHEET = 0x10,
	VTF_RESOURCE_HOTSPOT = 0x2b,
	VTF_RESOURCE_IMAGE = 0x30,
	VTF_RESOURCE_AXC = VtfResourceTag( 'A', 'X', 'C' ),
	VTF_RESOURCE_CRC = VtfResourceTag( 'C', 'R', 'C' ),
	VTF_RESOURCE_KVD = VtfResourceTag( 'K', 'V', 'D' ),
	VTF_RESOURCE_LOD = VtfResourceTag( 'L', 'O', 'D' ),
	VTF_RESOURCE_PCC = VtfResourceTag( 'P', 'C', 'C' ),
	VTF_RESOURCE_TS0 = VtfResourceTag( 'T', 'S', '0' ),
};

struct VtfBytes_t
{
	const unsigned char *m_pData = nullptr;
	size_t m_nSize = 0;
};

struct VtfResource_t
{
	uint32_t m_nTag = 0;
	unsigned int m_nFlags = 0;
	// Original chunk offset (including any size prefix), or offset of the inline directory value.
	size_t m_nFileOffset = 0;
	// The original payload (no size prefix), or the four inline bytes in the directory.
	VtfBytes_t m_Data;

	bool ReadUInt32( uint32_t &nValue ) const;
};

struct VtfInfo_t
{
	int m_nVersionMinor = 0;
	int m_nWidth = 0;
	int m_nHeight = 0;
	int m_nDepth = 0;
	int m_nFrameCount = 0;
	int m_nFirstFrame = 0;
	int m_nFaceCount = 0;
	int m_nMipCount = 0;
	uint32_t m_nFlags = 0;
	float m_Reflectivity[3]{};
	float m_flBumpScale = 0.0f;
	ImageFormat m_Format = IMAGE_FORMAT_UNKNOWN;
	ImageFormat m_ThumbnailFormat = IMAGE_FORMAT_UNKNOWN;
	int m_nThumbnailWidth = 0;
	int m_nThumbnailHeight = 0;
	int m_nCompressionLevel = 0;
	int m_nCompressionMethod = 0;
};

class CVtfReader
{
public:
	CVtfReader() = default;
	~CVtfReader();
	CVtfReader( const CVtfReader & ) = delete;
	CVtfReader &operator=( const CVtfReader & ) = delete;

	// Keep pData alive until Reset, the next Load, or destruction. A failed load leaves no texture.
	// Invalid input produces one warning for this load; the texture manager owns fallback and caching.
	bool Load( const void *pData, size_t nSize, const char *pName = nullptr );
	void Reset();

	const VtfInfo_t &GetInfo() const { return m_Info; }

	VtfBytes_t GetThumbnail() const { return m_Thumbnail; }

	// Mip zero is full size. Each view includes all depth slices of that mip/frame/face.
	VtfBytes_t GetImage( int nMip, int nFrame, int nFace ) const;

	int GetResourceCount() const { return m_nResourceCount; }

	const VtfResource_t *GetResource( int nIndex ) const;
	const VtfResource_t *FindResource( uint32_t nTag ) const;

private:
	static constexpr int kMaxMipCount = 16;      // 16-bit dimensions
	static constexpr int kMaxResourceCount = 32; // PC VTF resource dictionary limit

	struct Mip_t
	{
		size_t m_nOffset;
		size_t m_nImageBytes;
	};

	const char *Parse( VtfBytes_t file );
	bool ParseResources( VtfBytes_t file, size_t nHeaderSize );
	const char *Decompress( VtfBytes_t image, VtfBytes_t axc, size_t nDecodedBytes );

	VtfInfo_t m_Info;
	VtfBytes_t m_Thumbnail;
	const unsigned char *m_pImage = nullptr;
	unsigned char *m_pDecoded = nullptr;
	Mip_t m_Mips[kMaxMipCount];
	VtfResource_t m_Resources[kMaxResourceCount];
	int m_nResourceCount = 0;
};
} // namespace materialsystem_mod
