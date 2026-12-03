// Shared naming contract for baked PBR pixel output signatures.
#pragma once

#include <string_view>

namespace shaderapidx12
{
inline const char *PbrRtvSuffix( unsigned int mask )
{
	switch ( mask )
	{
	case 0x00:
		return "_rtv00";
	case 0x01:
		return "_rtv01";
	case 0x03:
		return "_rtv03";
	case 0x05:
		return "_rtv05";
	case 0x07:
		return "_rtv07";
	case 0x17:
		return "_rtv17";
	case 0x81:
		return "_rtv81";
	case 0x83:
		return "_rtv83";
	case 0x87:
		return "_rtv87";
	case 0x97:
		return "_rtv97";
	case 0x3f:
		return "_rtv3f";
	case 0x7f:
		return "_rtv7f";
	case 0xbf:
		return "_rtvbf";
	default:
		return nullptr;
	}
}

// A top-level source opts into signatures without changing any material combo indices.
// The primary logical keeps the source's default signature; aliases share its combo table.
template <class Visitor>
void VisitPbrRtvLayouts( std::string_view source, Visitor &&emit )
{
	if ( source.find( "// PBR_RTV_VARIANTS: color" ) != std::string_view::npos )
	{
		emit( 0xff, "" );
		constexpr int masks[] = { 0x00, 0x01, 0x03, 0x05, 0x07, 0x17, 0x81, 0x83, 0x87, 0x97, 0x3f, 0x7f, 0xbf };
		for ( int mask : masks )
			emit( mask, PbrRtvSuffix( mask ) );
	}
	else if ( source.find( "// PBR_RTV_VARIANTS: depth" ) != std::string_view::npos )
	{
		emit( 0x01, "" );
		emit( 0x00, PbrRtvSuffix( 0x00 ) );
	}
	else
		emit( -1, "" );
}
} // namespace shaderapidx12
