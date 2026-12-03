// Pack engine lightmap rectangles and track the resulting per-material page intervals.
#pragma once

#include "tier1/utlvector.h"
#include <algorithm>

namespace materialsystem_mod
{
// The Win64 SDK allocates 1024x512 pages (the older PC branch used 512x256).
inline constexpr int kLightmapWidth = 1024;
inline constexpr int kLightmapHeight = 512;

struct LightmapMaterialRange
{
	int first = 0, last = -1;
	bool white = false;
};

class CLightmapSkyline
{
public:
	void Reset( int width, int height, int sortID )
	{
		m_Width = width;
		m_Height = height;
		m_SortID = sortID;
		m_UsedHeight = 0;
		m_FailedWidth = width + 1;
		m_FailedHeight = height + 1;
		std::fill_n( m_Columns, kLightmapWidth, -1 );
	}

	bool Pack( int width, int height, int xy[2] )
	{
		if ( width >= m_FailedWidth && height >= m_FailedHeight )
			return false;

		int bestX = -1, bestTop = m_Height, previousTop = -2;
		for ( int x = 0; x <= m_Width - width; )
		{
			if ( m_Columns[x] == previousTop )
			{
				++x;
				continue;
			}
			int peak = x;
			for ( int column = x + 1; column < x + width; ++column )
				if ( m_Columns[column] >= m_Columns[peak] )
					peak = column;
			previousTop = m_Columns[peak];
			if ( previousTop < bestTop )
			{
				bestX = x;
				bestTop = previousTop;
			}
			// No start between here and the rightmost peak can lower the rectangle.
			x = peak + 1;
		}

		const int bottom = bestTop + 1 + height;
		if ( bestX < 0 || bottom >= m_Height - 1 )
		{
			if ( width <= m_FailedWidth && height <= m_FailedHeight )
			{
				m_FailedWidth = width;
				m_FailedHeight = height;
			}
			return false;
		}
		xy[0] = bestX;
		xy[1] = bestTop + 1;
		m_UsedHeight = std::max( m_UsedHeight, bottom );
		std::fill_n( m_Columns + bestX, width, bottom - 1 );
		return true;
	}

	int SortID() const { return m_SortID; }

	void SetSortID( int sortID ) { m_SortID = sortID; }

	int UsedHeight() const { return m_UsedHeight; }

private:
	int m_Columns[kLightmapWidth];
	int m_Width, m_Height, m_SortID, m_UsedHeight, m_FailedWidth, m_FailedHeight;
};

class CLightmapPacker
{
public:
	void Begin( int width, int height, int materialCount )
	{
		m_Width = width;
		m_Height = height;
		m_LastPage = m_SortID = 0;
		m_Material = m_WhiteMaterial = -1;
		m_Pages.SetCount( 1 );
		m_Pages[0].Reset( width, height, 0 );
		m_Ranges.SetCount( materialCount );
		ResetRanges();
	}

	bool FitsEmptyPage( int width, int height ) const
	{
		return width > 0 && height > 0 && width <= m_Width && height < m_Height - 1;
	}

	int Allocate( int material, int width, int height, int xy[2] )
	{
		auto &range = m_Ranges[material];
		if ( material != m_Material )
		{
			if ( m_Pages.Count() > 1 )
			{
				m_Pages[0] = m_Pages.Tail();
				m_Pages.SetCountNonDestructively( 1 );
			}
			if ( m_Material != -1 )
				m_Pages[0].SetSortID( ++m_SortID );
			m_Material = material;
			Assert( range.last < range.first );
			// The sort table reserves this page even if the material's first rectangle spills.
			range.first = range.last = m_LastPage;
		}

		for ( auto &page : m_Pages )
			if ( page.Pack( width, height, xy ) )
				return page.SortID();

		++m_SortID;
		++m_LastPage;
		range.last = m_LastPage;
		auto &page = m_Pages[m_Pages.AddToTail()];
		page.Reset( m_Width, m_Height, m_SortID );
		const bool packed = page.Pack( width, height, xy );
		Assert( packed );
		return packed ? m_SortID : -1;
	}

	int AllocateWhite( int material )
	{
		if ( material != m_WhiteMaterial )
		{
			if ( m_Material != -1 || m_WhiteMaterial != -1 )
				++m_SortID;
			m_WhiteMaterial = material;
			m_Ranges[material].white = true;
		}
		return m_SortID;
	}

	void End( int maxAspect )
	{
		m_LastWidth = RoundUpPow2( m_Width );
		m_LastHeight = RoundUpPow2( m_Pages.Tail().UsedHeight() );
		if ( m_LastWidth / m_LastHeight > maxAspect )
			m_LastHeight = m_LastWidth / maxAspect;
		m_Pages.Purge();
		++m_SortID;
	}

	int SortCount() const { return m_SortID; }

	int PageCount() const { return m_LastPage + 1; }

	int Width( int page ) const { return page == m_LastPage ? m_LastWidth : m_Width; }

	int Height( int page ) const { return page == m_LastPage ? m_LastHeight : m_Height; }

	const LightmapMaterialRange &Range( int material ) const { return m_Ranges[material]; }

	void ResetRanges()
	{
		for ( auto &range : m_Ranges )
			range = {};
	}

	void Purge()
	{
		m_Pages.Purge();
		m_Ranges.Purge();
		m_SortID = 0;
	}

private:
	static int RoundUpPow2( int value )
	{
		int result = 1;
		while ( result < value )
			result *= 2;
		return result;
	}

	CUtlVector<CLightmapSkyline> m_Pages;
	CUtlVector<LightmapMaterialRange> m_Ranges;
	int m_Width, m_Height, m_LastWidth, m_LastHeight;
	int m_LastPage, m_SortID = 0, m_Material, m_WhiteMaterial;
};
} // namespace materialsystem_mod
