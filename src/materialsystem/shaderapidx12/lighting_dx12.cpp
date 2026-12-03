//========= Copyright Valve Corporation, All rights reserved. ============//
#include "lighting_dx12.h"
#include "shader_reflect_dx12.h"
#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "hardwareconfig_dx12.h"
#include "shader_vcs_dx12.h"
#include "staticprop_visibility_dx12.h"
#include "model_light_cell_dx12.h"
#include "materialsystem/mod_impl/mod_dx12_host.h"
#include "shadowmap_bsp.h"
#include "filesystem.h"
#include "materialsystem/stdshaders/common_hlsl_cpp_consts.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/itexture.h"
#include "materialsystem/ishadersystem_declarations.h"
#include "tier2/tier2.h"
#include "tier1/callqueue.h"
#include "tier1/utlmap.h"
#include "tier1/strtools.h"
#include <atomic>
#include <cmath>
#include <climits>
#include <d3dcompiler.h>
#include <d3d12shader.h>
#include <algorithm>
#include <array>
#include <cfloat>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

static ConVar r_dx12_model_light_workers( "r_dx12_model_light_workers", "1", FCVAR_NONE,
    "Prepare model light visibility hints on CPU workers." );
static ConVar r_shadowmap_prop_details( "r_shadowmap_prop_details", "0", FCVAR_NONE, "Record every static-prop receiver draw in the r_shadowmap_stats detail rows (takes the slow lookup path on each prop draw)." );
static ConVar r_dx12_prop_lighting_origin( "r_dx12_prop_lighting_origin", "1", FCVAR_NONE, "Static props with baked vertex lighting take their local lights and cubemaps at their own lighting origin. 0: at the origin the previously drawn model left (the engine sets none for these props)." );

namespace shaderapidx12
{
namespace
{
enum LightingOp
{
	View,
	EndScope,
	Unload
};

const char *const kPacketError = "Shadowmaps: invalid lighting packet";

D3D12_CPU_DESCRIPTOR_HANDLE Offset( D3D12_CPU_DESCRIPTOR_HANDLE handle, UINT index, UINT stride )
{
	handle.ptr += SIZE_T( index ) * stride;
	return handle;
}

bool RectFits( int x, int y, int width, int height, int fullWidth, int fullHeight )
{
	return x >= 0 && y >= 0 && width > 0 && height > 0 && width <= fullWidth && height <= fullHeight && x <= fullWidth - width && y <= fullHeight - height;
}

template <typename T>
bool ShadowValuesZero( const T *values, size_t count )
{
	for ( size_t i = 0; i < count; ++i )
		if ( values[i] != T( 0 ) )
			return false;
	return true;
}

struct LightingStatusDX12
{
	DX12LightingStatus state = DX12_LIGHTING_STATUS_PENDING;
	bool completed = false;
	CUtlString error;
};

// A receiver association is a geometric proof, never a colour/content association.
// All fuzzy comparisons below bound float representation error; they do not select
// a nearest face. Every candidate survives until its entire induced field is checked.
bool ReceiverNear( double a, double b )
{
	return std::abs( a - b ) <= 8.0 * FLT_EPSILON * MAX( 1.0, std::abs( a ) + std::abs( b ) );
}

struct ReceiverVertexDX12
{
	double position[3], uv[2];
};

struct ReceiverBoxDX12
{
	double lo[3]{ DBL_MAX, DBL_MAX, DBL_MAX }, hi[3]{ -DBL_MAX, -DBL_MAX, -DBL_MAX };

	void Add( const float *p )
	{
		for ( int i = 0; i < 3; ++i )
		{
			lo[i] = MIN( lo[i], double( p[i] ) );
			hi[i] = MAX( hi[i], double( p[i] ) );
		}
	}

	bool Intersects( const ReceiverBoxDX12 &b ) const
	{
		for ( int i = 0; i < 3; ++i )
			if ( ( hi[i] < b.lo[i] && !ReceiverNear( hi[i], b.lo[i] ) ) || ( b.hi[i] < lo[i] && !ReceiverNear( b.hi[i], lo[i] ) ) )
				return false;
		return true;
	}
};

struct ReceiverNodeDX12
{
	ReceiverBoxDX12 box;
	int left = -1, right = -1;
	uint32 face = 0;
};

struct ReceiverPlacementDX12
{
	uint32 face = 0;
	int x = 0, y = 0, a = 1, b = 0, c = 0, d = 1;
	int left = 0, top = 0, width = 0, height = 0;
};

struct ReceiverPageDX12
{
	int width = 0, height = 0;
	std::vector<uint32> pixels; // allocation identity (high 24 bits), R8 visibility (low 8)
	std::vector<ReceiverPlacementDX12> placements;
	std::map<uint32, size_t> placementByFace;
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
	bool initialized = false;
	DescriptorRangeDX12 table{};
	uint64_t tableFence = 0, fence = 0;
};

struct ReceiverDrawProofDX12
{
	std::shared_ptr<ReceiverPageDX12> page;
	std::vector<std::array<float, 2>> coordinates;

	SunReceiverCoordinatesDX12 Coordinates() const
	{
		return { coordinates.empty() ? nullptr : coordinates.front().data(), uint32( coordinates.size() ) };
	}
};

struct ReceiverReferenceVertexDX12
{
	std::array<float, 2> luxel;
	std::array<float, 3> normal{};
	uint8 normalState = 0; // 0: unseen, 1: proven base normal, 2: ambiguous.
};

// Values, rather than buffer pointers alone, prevent address reuse from resurrecting
// a stale proof. Layout elements are serialized fieldwise, with no padding bytes.
using ReceiverDrawKeyDX12 = std::array<uint64_t, 40>;

struct ReceiverMapDX12
{
	uint32 generation = 0;
	uint64_t fence = 0;
	bool retired = false;
	std::vector<ShadowMapReceiverFaceDisk> faces;
	std::vector<ShadowMapReceiverTriangleDisk> triangles;
	std::vector<DX12LightingReceiverQuad> quads;
	std::vector<unsigned char> visibility, mapped;
	std::vector<ReceiverBoxDX12> boxes;
	std::vector<ReceiverNodeDX12> nodes;
	std::vector<std::map<std::array<float, 3>, ReceiverReferenceVertexDX12>> referenceVertices;
	std::map<ShaderAPITextureHandle_t, std::shared_ptr<ReceiverPageDX12>> pages;
	std::map<ReceiverDrawKeyDX12, ReceiverDrawProofDX12> draws;
	std::map<uint64_t, uint64_t> bufferVersions;
	DX12LightingSunVisibilityStats stats{};

	int BuildNode( std::vector<uint32> &order, size_t begin, size_t end )
	{
		const int index = int( nodes.size() );
		nodes.emplace_back();
		ReceiverBoxDX12 box;
		for ( size_t i = begin; i < end; ++i )
			for ( int axis = 0; axis < 3; ++axis )
			{
				box.lo[axis] = MIN( box.lo[axis], boxes[order[i]].lo[axis] );
				box.hi[axis] = MAX( box.hi[axis], boxes[order[i]].hi[axis] );
			}
		nodes[index].box = box;
		if ( end - begin == 1 )
		{
			nodes[index].face = order[begin];
			return index;
		}
		int axis = 0;
		for ( int i = 1; i < 3; ++i )
			if ( box.hi[i] - box.lo[i] > box.hi[axis] - box.lo[axis] )
				axis = i;
		const size_t middle = begin + ( end - begin ) / 2;
		std::nth_element( order.begin() + begin, order.begin() + middle, order.begin() + end, [&]( uint32 a, uint32 b )
		    {
			    return boxes[a].lo[axis] + boxes[a].hi[axis] < boxes[b].lo[axis] + boxes[b].hi[axis];
		    } );
		const int left = BuildNode( order, begin, middle ), right = BuildNode( order, middle, end );
		nodes[index].left = left;
		nodes[index].right = right;
		return index;
	}

	void Candidates( int node, const ReceiverBoxDX12 &box, std::vector<uint32> &out ) const
	{
		if ( !nodes[node].box.Intersects( box ) )
			return;
		if ( nodes[node].left == -1 )
		{
			out.push_back( nodes[node].face );
			return;
		}
		Candidates( nodes[node].left, box, out );
		Candidates( nodes[node].right, box, out );
	}
};

bool ValidateReceiverSpans( const DX12LightingMapDesc &map )
{
	if ( map.sunLightIndex < 0 )
		return !map.receiverFaceCount && !map.receiverTriangleCount && !map.sunVisibilityCount && !map.receiverQuadCount;
	if ( !map.receiverFaceCount || map.receiverFaceCount > MAX_MAP_FACES || !map.receiverFaces ||
	    !map.receiverTriangleCount || map.receiverTriangleCount > 16u * 1024u * 1024u || !map.receiverTriangles ||
	    !map.sunVisibilityCount || map.sunVisibilityCount > MAX_MAP_LIGHTING || !map.sunVisibility )
		return false;
	if ( map.receiverQuadCount > map.receiverFaceCount || ( map.receiverQuadCount && !map.receiverQuads ) )
		return false;
	for ( uint32 i = 0; i < map.receiverQuadCount; ++i )
	{
		const auto &q = map.receiverQuads[i];
		if ( q.faceIndex >= map.receiverFaceCount || ( i && q.faceIndex <= map.receiverQuads[i - 1].faceIndex ) ||
		    q.gridSize < 2 || q.gridSize > 17 || ( ( q.gridSize - 1 ) & ( q.gridSize - 2 ) ) ||
		    map.receiverFaces[q.faceIndex].modelIndex || !( map.receiverFaces[q.faceIndex].flags & SHADOWMAP_RECEIVER_DISPLACEMENT ) )
			return false;
		for ( const auto &p : q.position )
			for ( float value : p )
				if ( !ShadowMap_IsFiniteFloat( value ) )
					return false;
		int drop = 0;
		for ( int a = 1; a < 3; ++a )
			if ( std::abs( map.receiverFaces[q.faceIndex].plane[a] ) > std::abs( map.receiverFaces[q.faceIndex].plane[drop] ) )
				drop = a;
		const int x = ( drop + 1 ) % 3, y = ( drop + 2 ) % 3;
		double sign = 0;
		for ( int v = 0; v < 4; ++v )
		{
			const auto &a = q.position[v], &b = q.position[( v + 1 ) % 4], &c = q.position[( v + 2 ) % 4];
			const double side = ( double( b[x] ) - a[x] ) * ( double( c[y] ) - b[y] ) - ( double( b[y] ) - a[y] ) * ( double( c[x] ) - b[x] );
			if ( side == 0 || ( v && ( side > 0 ) != ( sign > 0 ) ) )
				return false;
			sign = side;
		} // A convex projected quad has a unique bilinear inverse in [0,1]^2.
	}
	uint64_t scalar = 0, triangle = 0, previousLightingEnd = 0;
	for ( uint32 i = 0; i < map.receiverFaceCount; ++i )
	{
		const auto &f = map.receiverFaces[i];
		if ( f.dfaceIndex >= MAX_MAP_FACES || ( i && f.dfaceIndex <= map.receiverFaces[i - 1].dfaceIndex ) ||
		    f.modelIndex >= MAX_MAP_MODELS || f.reserved || ( f.flags & ~( SHADOWMAP_RECEIVER_BUMPED | SHADOWMAP_RECEIVER_DISPLACEMENT ) ) ||
		    !f.luxelW || !f.luxelH || f.luxelW > 16384 || f.luxelH > 16384 ||
		    f.numChannels != ( ( f.flags & SHADOWMAP_RECEIVER_BUMPED ) ? 4u : 1u ) || !f.numStyles || f.numStyles > 4 ||
		    f.firstSunVisibility != scalar || f.firstTriangle != triangle || !f.triangleCount )
			return false;
		if ( ( f.lightingOffset & 3u ) || f.lightingOffset < f.numStyles * 4u ||
		    f.lightingOffset - f.numStyles * 4u < previousLightingEnd )
			return false;
		previousLightingEnd = uint64_t( f.lightingOffset ) + uint64_t( f.luxelW ) * f.luxelH * f.numChannels * f.numStyles * 4;
		if ( previousLightingEnd > INT_MAX )
			return false;
		scalar += uint64_t( f.luxelW ) * f.luxelH;
		triangle += f.triangleCount;
		if ( scalar > map.sunVisibilityCount || triangle > map.receiverTriangleCount )
			return false;
		double norm = 0;
		for ( int j = 0; j < 4; ++j )
		{
			if ( !ShadowMap_IsFiniteFloat( f.plane[j] ) )
				return false;
			if ( j < 3 )
				norm += double( f.plane[j] ) * f.plane[j];
			for ( int a = 0; a < 2; ++a )
				if ( !ShadowMap_IsFiniteFloat( f.worldToLuxel[a][j] ) )
					return false;
		}
		if ( norm < 0.99 || norm > 1.01 )
			return false; // Same nominal-plane contract as the shared BSP validator.
		for ( uint32 t = f.firstTriangle; t < triangle; ++t )
			for ( int v = 0; v < 3; ++v )
			{
				const auto &p = map.receiverTriangles[t];
				for ( int a = 0; a < 3; ++a )
					if ( !ShadowMap_IsFiniteFloat( p.position[v][a] ) )
						return false;
				for ( int a = 0; a < 2; ++a )
				{
					if ( !ShadowMap_IsFiniteFloat( p.luxel[v][a] ) )
						return false;
					if ( f.flags & SHADOWMAP_RECEIVER_DISPLACEMENT )
					{
						if ( p.luxel[v][a] < 0 || p.luxel[v][a] > float( ( a ? f.luxelH : f.luxelW ) - 1 ) )
							return false;
					}
					else
					{
						double value = f.worldToLuxel[a][3], magnitude = std::abs( value );
						for ( int j = 0; j < 3; ++j )
						{
							const double term = double( p.position[v][j] ) * f.worldToLuxel[a][j];
							value += term;
							magnitude += std::abs( term );
						}
						if ( std::abs( value - p.luxel[v][a] ) > 16.0 * FLT_EPSILON * ( magnitude + std::abs( double( p.luxel[v][a] ) ) + 1.0 ) )
							return false;
					}
				}
			}
	}
	return scalar == map.sunVisibilityCount && triangle == map.receiverTriangleCount;
}

struct ReceiverPoint2DX12
{
	double x, y;
};

using ReceiverPolygonDX12 = std::vector<ReceiverPoint2DX12>;

double ReceiverSide( const ReceiverPoint2DX12 &a, const ReceiverPoint2DX12 &b, const ReceiverPoint2DX12 &p )
{
	return ( b.x - a.x ) * ( p.y - a.y ) - ( b.y - a.y ) * ( p.x - a.x );
}

double ReceiverArea( const ReceiverPolygonDX12 &p )
{
	double area = 0;
	for ( size_t i = 0; i < p.size(); ++i )
	{
		const auto &a = p[i], &b = p[( i + 1 ) % p.size()];
		area += a.x * b.y - a.y * b.x;
	}
	return std::abs( area ) * 0.5;
}

void ReceiverSplit( const ReceiverPolygonDX12 &polygon, const ReceiverPoint2DX12 &a, const ReceiverPoint2DX12 &b, double sign, ReceiverPolygonDX12 &inside, ReceiverPolygonDX12 &outside )
{
	if ( polygon.empty() )
		return;
	auto previous = polygon.back();
	double prior = ReceiverSide( a, b, previous ) * sign;
	for ( const auto &point : polygon )
	{
		const double next = ReceiverSide( a, b, point ) * sign;
		if ( ( prior < 0 ) != ( next < 0 ) )
		{
			const double weight = prior / ( prior - next );
			ReceiverPoint2DX12 split{ previous.x + weight * ( point.x - previous.x ), previous.y + weight * ( point.y - previous.y ) };
			inside.push_back( split );
			outside.push_back( split );
		}
		( next >= 0 ? inside : outside ).push_back( point );
		previous = point;
		prior = next;
	}
}

// Distance is used only to REJECT an unplaced displacement that could own a
// fragment. It never chooses a receiver or supplies coordinates for admission.
double ReceiverTriangleDistanceSquared( const double *point, const ShadowMapReceiverTriangleDisk &triangle )
{
	double result = DBL_MAX, plane[3];
	for ( int a = 0; a < 3; ++a )
		plane[a] = ( double( triangle.position[1][( a + 1 ) % 3] ) - triangle.position[0][( a + 1 ) % 3] ) *
		        ( double( triangle.position[2][( a + 2 ) % 3] ) - triangle.position[0][( a + 2 ) % 3] ) -
		    ( double( triangle.position[1][( a + 2 ) % 3] ) - triangle.position[0][( a + 2 ) % 3] ) *
		        ( double( triangle.position[2][( a + 1 ) % 3] ) - triangle.position[0][( a + 1 ) % 3] );
	for ( int edge = 0; edge < 3; ++edge )
	{
		double delta[3], length = 0, along = 0;
		for ( int a = 0; a < 3; ++a )
		{
			delta[a] = double( triangle.position[( edge + 1 ) % 3][a] ) - triangle.position[edge][a];
			length += delta[a] * delta[a];
			along += ( point[a] - triangle.position[edge][a] ) * delta[a];
		}
		const double t = length > 0 ? MAX( 0.0, MIN( 1.0, along / length ) ) : 0;
		double distance = 0;
		for ( int a = 0; a < 3; ++a )
		{
			const double value = point[a] - triangle.position[edge][a] - t * delta[a];
			distance += value * value;
		}
		result = MIN( result, distance );
	}
	double length = 0, distance = 0;
	int drop = 0;
	for ( int a = 0; a < 3; ++a )
	{
		length += plane[a] * plane[a];
		distance += plane[a] * ( point[a] - triangle.position[0][a] );
		if ( std::abs( plane[a] ) > std::abs( plane[drop] ) )
			drop = a;
	}
	if ( length > 0 )
	{
		const int x = ( drop + 1 ) % 3, y = ( drop + 2 ) % 3;
		const ReceiverPoint2DX12 projected{ point[x] - plane[x] * distance / length, point[y] - plane[y] * distance / length };
		bool inside = true;
		for ( int edge = 0; edge < 3; ++edge )
		{
			const ReceiverPoint2DX12 a{ triangle.position[edge][x], triangle.position[edge][y] };
			const ReceiverPoint2DX12 b{ triangle.position[( edge + 1 ) % 3][x], triangle.position[( edge + 1 ) % 3][y] };
			inside = inside && ReceiverSide( a, b, projected ) * ( plane[drop] > 0 ? 1 : -1 ) >= 0;
		}
		if ( inside )
			result = MIN( result, distance * distance / length );
	}
	return result;
}

// Source clips displacement decals after lifting each reference vertex by
// 0.1 * its smoothed base normal. The decal's flat normal is not that field.
// Prove one corner or the entire fragment on a lifted triangle; never project
// to a nearest surface or extend allocation ownership into foreign blocks.
bool ReceiverDecalTriangle( const ReceiverVertexDX12 *fragment, int count, const double ( &raised )[3][3],
    const ShadowMapReceiverTriangleDisk &reference, double ( *luxel )[2] )
{
	double plane[3];
	for ( int a = 0; a < 3; ++a )
		plane[a] = ( raised[1][( a + 1 ) % 3] - raised[0][( a + 1 ) % 3] ) * ( raised[2][( a + 2 ) % 3] - raised[0][( a + 2 ) % 3] ) -
		    ( raised[1][( a + 2 ) % 3] - raised[0][( a + 2 ) % 3] ) * ( raised[2][( a + 1 ) % 3] - raised[0][( a + 1 ) % 3] );
	int drop = 0;
	for ( int a = 1; a < 3; ++a )
		if ( std::abs( plane[a] ) > std::abs( plane[drop] ) )
			drop = a;
	if ( plane[drop] == 0 )
		return false;
	for ( int v = 0; v < count; ++v )
	{
		double distance = 0, magnitude = 0;
		for ( int a = 0; a < 3; ++a )
		{
			distance += plane[a] * ( fragment[v].position[a] - raised[0][a] );
			magnitude += std::abs( plane[a] ) * ( std::abs( fragment[v].position[a] ) + std::abs( raised[0][a] ) );
		}
		if ( std::abs( distance ) > 8.0 * FLT_EPSILON * MAX( 1.0, magnitude ) )
			return false;
	}
	const int x = ( drop + 1 ) % 3, y = ( drop + 2 ) % 3;
	ReceiverPoint2DX12 clip[3], points[3];
	for ( int v = 0; v < 3; ++v )
		clip[v] = { raised[v][x], raised[v][y] };
	for ( int v = 0; v < count; ++v )
		points[v] = { fragment[v].position[x], fragment[v].position[y] };
	const double winding = ReceiverSide( clip[0], clip[1], clip[2] );
	if ( winding == 0 || ( count == 3 && ReceiverSide( points[0], points[1], points[2] ) == 0 ) )
		return false;
	// These endpoints are float32 clip results, not exact reference endpoints.
	// Propagate coordinate representation error through each edge determinant;
	// an area-relative allowance incorrectly vanishes for thin fragments.
	// A triangle is convex, so these half-planes prove its entire footprint.
	for ( int edge = 0; edge < 3; ++edge )
	{
		const auto &a = clip[edge], &b = clip[( edge + 1 ) % 3];
		const double dx = b.x - a.x, dy = b.y - a.y;
		for ( int v = 0; v < count; ++v )
		{
			const auto &point = points[v];
			const double magnitude = std::abs( dx ) * MAX( 1.0, std::abs( point.y ) + std::abs( a.y ) ) +
			    std::abs( dy ) * MAX( 1.0, std::abs( point.x ) + std::abs( a.x ) );
			if ( ReceiverSide( a, b, point ) * ( winding > 0 ? 1 : -1 ) < -8.0 * FLT_EPSILON * magnitude )
				return false;
		}
	}
	for ( int v = 0; v < count; ++v )
	{
		const ReceiverPoint2DX12 point{ fragment[v].position[x], fragment[v].position[y] };
		const double b = ReceiverSide( clip[2], clip[0], point ) / winding;
		const double c = ReceiverSide( clip[0], clip[1], point ) / winding;
		for ( int a = 0; a < 2; ++a )
			luxel[v][a] = ( 1 - b - c ) * reference.luxel[0][a] + b * reference.luxel[1][a] + c * reference.luxel[2][a];
	}
	return true;
}

// Source's displacement-overlay area test accepts an unsigned weight sum
// within .001 of one, but does not normalize it before weighting WORLD
// positions. This is an engine arithmetic rule, not a geometry tolerance.
constexpr float ReceiverSourceAreaSlack = .001f;

float ReceiverFloatProduct( float a, float b )
{
	const volatile float product = a * b;
	return product;
}

void ReceiverFlatQuadPoint( const DX12LightingReceiverQuad &quad, float u, float v, float ( &point )[3] )
{
	for ( int a = 0; a < 3; ++a )
	{
		const float left = ReceiverFloatProduct( quad.position[3][a] - quad.position[0][a], v ) + quad.position[0][a];
		const float right = ReceiverFloatProduct( quad.position[2][a] - quad.position[1][a], v ) + quad.position[1][a];
		point[a] = ReceiverFloatProduct( right - left, u ) + left;
	}
}

float ReceiverSourceArea( const float *a, const float *b, const float *c )
{
	float ab[3], ac[3], n[3];
	for ( int k = 0; k < 3; ++k )
	{
		ab[k] = b[k] - a[k];
		ac[k] = c[k] - a[k];
	}
	for ( int k = 0; k < 3; ++k )
		n[k] = ReceiverFloatProduct( ab[( k + 1 ) % 3], ac[( k + 2 ) % 3] ) - ReceiverFloatProduct( ab[( k + 2 ) % 3], ac[( k + 1 ) % 3] );
	const float xy = ReceiverFloatProduct( n[0], n[0] ) + ReceiverFloatProduct( n[1], n[1] );
	return std::sqrt( xy + ReceiverFloatProduct( n[2], n[2] ) ) * .5f;
}

void ReceiverCross( const double *a, const double *b, double *result )
{
	for ( int i = 0; i < 3; ++i )
		result[i] = a[( i + 1 ) % 3] * b[( i + 2 ) % 3] - a[( i + 2 ) % 3] * b[( i + 1 ) % 3];
}

bool ReceiverSourceGridTriangle( const DX12LightingReceiverQuad &quad, float u, float v,
    const ReceiverPoint2DX12 ( &grid )[3] )
{
	const float extent = float( quad.gridSize ) - 1.000001f;
	const float gx = ReceiverFloatProduct( extent, u ), gy = ReceiverFloatProduct( extent, v );
	const int x = int( gx ), y = int( gy );
	const ReceiverPoint2DX12 corners[4] = { { double( x ), double( y ) }, { double( x + 1 ), double( y ) },
	    { double( x + 1 ), double( y + 1 ) }, { double( x ), double( y + 1 ) } };
	int choices[2][3];
	if ( ( x + int( quad.gridSize ) * y ) & 1 )
	{
		const int lower[3] = { 0, 3, 1 }, upper[3] = { 3, 2, 1 };
		const bool low = ( gy - float( y ) ) + ( gx - float( x ) ) < 1.000001f;
		std::copy( low ? lower : upper, ( low ? lower : upper ) + 3, choices[0] );
		std::copy( low ? upper : lower, ( low ? upper : lower ) + 3, choices[1] );
	}
	else
	{
		const int lower[3] = { 0, 2, 1 }, upper[3] = { 0, 3, 2 };
		const bool low = gx - float( x ) >= gy - float( y );
		std::copy( low ? lower : upper, ( low ? lower : upper ) + 3, choices[0] );
		std::copy( low ? upper : lower, ( low ? upper : lower ) + 3, choices[1] );
	}
	for ( int choice = 0; choice < 2; ++choice )
	{
		bool matches = true;
		for ( const auto &p : grid )
		{
			bool vertex = false;
			for ( int index : choices[choice] )
				vertex = vertex || ( p.x == corners[index].x && p.y == corners[index].y );
			matches = matches && vertex;
		}
		if ( !matches )
			continue;
		if ( choice == 0 )
			return true;
		// Source tries the other triangle only when the primary flat-area
		// test fails. Grid containment alone misses this nonparallelogram case.
		float primary[3][3], query[3];
		for ( int i = 0; i < 3; ++i )
			ReceiverFlatQuadPoint( quad, float( corners[choices[0][i]].x ) / float( quad.gridSize - 1 ),
			    float( corners[choices[0][i]].y ) / float( quad.gridSize - 1 ), primary[i] );
		ReceiverFlatQuadPoint( quad, u, v, query );
		const float area = ReceiverSourceArea( primary[0], primary[1], primary[2] );
		if ( !( area > 0 ) )
			return false;
		const float inverse = 1.f / area;
		const float a = ReceiverFloatProduct( ReceiverSourceArea( query, primary[1], primary[2] ), inverse );
		const float b = ReceiverFloatProduct( ReceiverSourceArea( primary[0], query, primary[2] ), inverse );
		const float c = ReceiverFloatProduct( ReceiverSourceArea( primary[0], primary[1], query ), inverse );
		return !( std::abs( 1.f - ( ( a + b ) + c ) ) < ReceiverSourceAreaSlack );
	}
	return false;
}

// Inversion generates candidates only. Admission requires replaying the
// original flat-quad/grid choice, unsigned-area test and float32 world output.
// No closest point, enlarged surface, or normalized-world-position fallback.
int ReceiverUnsignedDecalPoint( const ReceiverVertexDX12 &point, const ShadowMapReceiverFaceDisk &face,
    const ShadowMapReceiverTriangleDisk &triangle, const DX12LightingReceiverQuad &quad,
    const double ( &raised )[3][3], double *label, double *labelError )
{
	if ( face.luxelW < 2 || face.luxelH < 2 )
		return 0;
	double outputScale[3];
	for ( int a = 0; a < 3; ++a )
		outputScale[a] = 8.0 * FLT_EPSILON * MAX( 1.0, std::abs( point.position[a] ) + ( 1.0 + ReceiverSourceAreaSlack ) * MAX( std::abs( raised[0][a] ), MAX( std::abs( raised[1][a] ), std::abs( raised[2][a] ) ) ) );
	float flat[3][3];
	ReceiverPoint2DX12 grid[3];
	for ( int i = 0; i < 3; ++i )
	{
		const float u = triangle.luxel[i][0] / float( face.luxelW - 1 ), v = triangle.luxel[i][1] / float( face.luxelH - 1 );
		ReceiverFlatQuadPoint( quad, u, v, flat[i] );
		grid[i] = { double( u ) * ( quad.gridSize - 1 ), double( v ) * ( quad.gridSize - 1 ) };
	}
	const float area = ReceiverSourceArea( flat[0], flat[1], flat[2] );
	const double winding = ReceiverSide( grid[0], grid[1], grid[2] );
	if ( !( area > 0 ) || !std::isfinite( area ) || winding == 0 )
		return 0;
	const float inverseArea = 1.f / area;
	int drop = 0;
	for ( int a = 1; a < 3; ++a )
		if ( std::abs( face.plane[a] ) > std::abs( face.plane[drop] ) )
			drop = a;
	const int x = ( drop + 1 ) % 3, y = ( drop + 2 ) % 3;
	double b[3], c[3], d[3];
	for ( int a = 0; a < 3; ++a )
	{
		b[a] = double( quad.position[1][a] ) - quad.position[0][a];
		c[a] = double( quad.position[3][a] ) - quad.position[0][a];
		d[a] = double( quad.position[0][a] ) - quad.position[1][a] + quad.position[2][a] - quad.position[3][a];
	}
	bool found = false;
	// Signed flat barycentrics sum to one. Solve each unsigned-area branch
	// under that constraint, weighted by world-output float precision.
	// Homogeneous inversion then normalization loses this constraint at
	// clipped grid edges, especially when world XY dwarfs the height.
	for ( int signs = 0; signs < 7; ++signs )
	{
		double axes[2][3], target[3], plane[3];
		for ( int a = 0; a < 3; ++a )
		{
			const double origin = ( signs & 1 ) ? -raised[0][a] : raised[0][a];
			target[a] = ( point.position[a] - origin ) / outputScale[a];
			for ( int i = 0; i < 2; ++i )
				axes[i][a] = ( ( ( signs & ( 2 << i ) ) ? -raised[i + 1][a] : raised[i + 1][a] ) - origin ) / outputScale[a];
		}
		ReceiverCross( axes[0], axes[1], plane );
		const double length = plane[0] * plane[0] + plane[1] * plane[1] + plane[2] * plane[2];
		if ( !( length > 0 ) || !std::isfinite( length ) )
			continue;
		double inverse[2][3], beta[2] = {}, betaError[2] = {};
		ReceiverCross( axes[1], plane, inverse[0] );
		ReceiverCross( plane, axes[0], inverse[1] );
		for ( int i = 0; i < 2; ++i )
			for ( int a = 0; a < 3; ++a )
			{
				inverse[i][a] /= length;
				beta[i] += inverse[i][a] * target[a];
				betaError[i] += std::abs( inverse[i][a] );
			}
		double query[3], queryError[3];
		for ( int a = 0; a < 3; ++a )
		{
			query[a] = flat[0][a];
			queryError[a] = 0;
			for ( int i = 0; i < 2; ++i )
			{
				const double delta = double( flat[i + 1][a] ) - flat[0][a];
				query[a] += beta[i] * delta;
				queryError[a] += betaError[i] * std::abs( delta );
			}
			queryError[a] += 8.0 * FLT_EPSILON * MAX( 1.0, std::abs( query[a] ) + std::abs( double( quad.position[0][a] ) ) );
		}
		double u = .5, v = .5;
		bool invertible = true;
		for ( int iteration = 0; iteration < 12; ++iteration )
		{
			const double rx = quad.position[0][x] + b[x] * u + c[x] * v + d[x] * u * v - query[x];
			const double ry = quad.position[0][y] + b[y] * u + c[y] * v + d[y] * u * v - query[y];
			const double ux = b[x] + d[x] * v, uy = b[y] + d[y] * v, vx = c[x] + d[x] * u, vy = c[y] + d[y] * u;
			const double det = ux * vy - uy * vx;
			if ( det == 0 )
			{
				invertible = false;
				break;
			}
			const double du = ( rx * vy - ry * vx ) / det, dv = ( ux * ry - uy * rx ) / det;
			u -= du;
			v -= dv;
			if ( std::abs( du ) + std::abs( dv ) <= 8 * DBL_EPSILON )
				break;
		}
		if ( !invertible || !std::isfinite( u ) || !std::isfinite( v ) )
			continue;
		const double ux = b[x] + d[x] * v, uy = b[y] + d[y] * v, vx = c[x] + d[x] * u, vy = c[y] + d[y] * u;
		const double jacobian = std::abs( ux * vy - uy * vx );
		if ( jacobian == 0 )
			continue;
		const double uncertainty[2] = {
		    ( std::abs( vy ) * queryError[x] + std::abs( vx ) * queryError[y] ) / jacobian * ( face.luxelW - 1 ),
		    ( std::abs( uy ) * queryError[x] + std::abs( ux ) * queryError[y] ) / jacobian * ( face.luxelH - 1 ) };
		if ( !std::isfinite( uncertainty[0] ) || !std::isfinite( uncertainty[1] ) ||
		    uncertainty[0] >= .25 || uncertainty[1] >= .25 )
			continue;
		const float extent = float( quad.gridSize ) - 1.000001f;
		const float seedU = float( MAX( 0.0, MIN( 1.0, u ) ) ), seedV = float( MAX( 0.0, MIN( 1.0, v ) ) );
		const ReceiverPoint2DX12 selected{ ReceiverFloatProduct( extent, seedU ), ReceiverFloatProduct( extent, seedV ) };
		auto accept = [&]( float fu, float fv ) -> int
		{
			if ( !ReceiverSourceGridTriangle( quad, fu, fv, grid ) )
				return 0;
			float flatQuery[3];
			ReceiverFlatQuadPoint( quad, fu, fv, flatQuery );
			const float absolute[3] = {
			    ReceiverFloatProduct( ReceiverSourceArea( flatQuery, flat[1], flat[2] ), inverseArea ),
			    ReceiverFloatProduct( ReceiverSourceArea( flat[0], flatQuery, flat[2] ), inverseArea ),
			    ReceiverFloatProduct( ReceiverSourceArea( flat[0], flat[1], flatQuery ), inverseArea ) };
			if ( !( std::abs( 1.f - ( ( absolute[0] + absolute[1] ) + absolute[2] ) ) < ReceiverSourceAreaSlack ) )
				return 0;
			for ( int a = 0; a < 3; ++a )
			{
				const float first = ReceiverFloatProduct( absolute[0], float( raised[0][a] ) );
				const float second = ReceiverFloatProduct( absolute[1], float( raised[1][a] ) );
				const float third = ReceiverFloatProduct( absolute[2], float( raised[2][a] ) );
				const float replay = ( first + second ) + third;
				const double magnitude = std::abs( double( first ) ) + std::abs( double( second ) ) + std::abs( double( third ) ) + std::abs( point.position[a] );
				if ( !std::isfinite( replay ) || std::abs( replay - point.position[a] ) > 8.0 * FLT_EPSILON * MAX( 1.0, magnitude ) )
					return 0;
			}
			const double candidate[2] = { double( fu ) * ( face.luxelW - 1 ), double( fv ) * ( face.luxelH - 1 ) };
			if ( found && ( std::abs( candidate[0] - label[0] ) > uncertainty[0] + labelError[0] || std::abs( candidate[1] - label[1] ) > uncertainty[1] + labelError[1] ) )
				return -1;
			if ( !found )
				for ( int a = 0; a < 2; ++a )
				{
					label[a] = candidate[a];
					labelError[a] = uncertainty[a];
				}
			found = true;
			return 1;
		};
		// Query rounding and flat-world rounding are separate operations in
		// Source. A near-edge inverse may land across the selector boundary.
		// Generate its parameter-edge seeds within the propagated uncertainty;
		// none can admit a point without the unchanged forward replay below.
		int accepted = 0;
		for ( int edge = -1; edge < 3 && !accepted; ++edge )
			for ( int projection = 0; projection < ( edge >= 0 ? 3 : 1 ) && !accepted; ++projection )
			{
				float fu = seedU, fv = seedV;
				double dx = 0, dy = 0;
				if ( edge >= 0 )
				{
					const auto &a = grid[edge], &z = grid[( edge + 1 ) % 3];
					dx = z.x - a.x;
					dy = z.y - a.y;
					const double square = dx * dx + dy * dy;
					if ( square == 0 )
						continue;
					double t = ( ( selected.x - a.x ) * dx + ( selected.y - a.y ) * dy ) / square;
					// Odd cells dispatch at fracX+fracY == 1.000001, not 1.
					const double shift = dx * dy < 0 ? .5 * ( 1.000001f - 1.f ) : 0;
					// Preserve each axis in turn: the orthogonal seed can cross a
					// flat-world rounding bin even though a boundary query exists.
					if ( projection == 1 )
					{
						if ( dx == 0 )
							continue;
						t = ( selected.x - a.x - shift ) / dx;
					}
					if ( projection == 2 )
					{
						if ( dy == 0 )
							continue;
						t = ( selected.y - a.y - shift ) / dy;
					}
					t = MAX( 0.0, MIN( 1.0, t ) );
					fu = float( MAX( 0.0, MIN( 1.0, ( a.x + t * dx + shift ) / extent ) ) );
					fv = float( MAX( 0.0, MIN( 1.0, ( a.y + t * dy + shift ) / extent ) ) );
				}
				for ( int rounding = -1; rounding < ( edge >= 0 ? 3 : 0 ) && !accepted; ++rounding )
				{
					float ru = fu, rv = fv;
					const float inwardU = float( -dy * ( winding > 0 ? 1 : -1 ) );
					const float inwardV = float( dx * ( winding > 0 ? 1 : -1 ) );
					if ( ( rounding == 0 || rounding == 2 ) && inwardU != 0 )
						ru = std::nextafter( fu, fu + inwardU );
					if ( ( rounding == 1 || rounding == 2 ) && inwardV != 0 )
						rv = std::nextafter( fv, fv + inwardV );
					if ( ru < 0 || ru > 1 || rv < 0 || rv > 1 ||
					    std::abs( double( ru ) - seedU ) * ( face.luxelW - 1 ) > uncertainty[0] ||
					    std::abs( double( rv ) - seedV ) * ( face.luxelH - 1 ) > uncertainty[1] )
						continue;
					accepted = accept( ru, rv );
					if ( accepted < 0 )
						return -1;
				}
			}
	}
	return found ? 1 : 0;
}

// 0: not a planar displacement decal; 1: unique corrected coordinates;
// -1: the displacement identity/normal/coordinate proof is unresolved.
int ReceiverDisplacementDecal( const ReceiverMapDX12 &map, const ReceiverPageDX12 &page,
    const ReceiverVertexDX12 *fragment, std::array<std::array<float, 2>, 3> &coordinates, std::vector<uint32> &candidates )
{
	bool applicable = false, found = false, missing = false;
	ReceiverBoxDX12 box;
	for ( int v = 0; v < 3; ++v )
		for ( int a = 0; a < 3; ++a )
		{
			const double radius = .1 * ( 1 + ReceiverSourceAreaSlack + 8.0 * FLT_EPSILON ) + ( ReceiverSourceAreaSlack + 8.0 * FLT_EPSILON ) * std::abs( fragment[v].position[a] );
			box.lo[a] = MIN( box.lo[a], fragment[v].position[a] - radius );
			box.hi[a] = MAX( box.hi[a], fragment[v].position[a] + radius );
		}
	candidates.clear();
	map.Candidates( 0, box, candidates );
	for ( uint32 faceIndex : candidates )
	{
		const auto &face = map.faces[faceIndex];
		if ( face.modelIndex || !( face.flags & SHADOWMAP_RECEIVER_DISPLACEMENT ) )
			continue;
		const auto quadIt = std::lower_bound( map.quads.begin(), map.quads.end(), faceIndex,
		    []( const DX12LightingReceiverQuad &q, uint32 index )
		    {
			    return q.faceIndex < index;
		    } );
		const DX12LightingReceiverQuad *quad = quadIt != map.quads.end() && quadIt->faceIndex == faceIndex ? &*quadIt : nullptr;
		const auto placed = page.placementByFace.find( faceIndex );
		if ( placed == page.placementByFace.end() )
		{
			// Broken planar UVs may land wholly inside somebody else's allocation.
			// A fragment within the engine's normal-lift radius of an unplaced
			// displacement cannot acquire ownership from those foreign texels.
			bool proximate[3] = {};
			for ( uint32 t = face.firstTriangle; t < face.firstTriangle + face.triangleCount; ++t )
			{
				const auto &reference = map.triangles[t];
				for ( int v = 0; v < 3; ++v )
					if ( !proximate[v] )
					{
						double errorSquared = 0;
						for ( int a = 0; a < 3; ++a )
						{
							const double magnitude = MAX( std::abs( double( reference.position[0][a] ) ),
							    MAX( std::abs( double( reference.position[1][a] ) ), std::abs( double( reference.position[2][a] ) ) ) );
							const double error = 8.0 * FLT_EPSILON * MAX( 1.0, std::abs( fragment[v].position[a] ) + magnitude ) +
							    ( quad ? ReceiverSourceAreaSlack * magnitude : 0 );
							errorSquared += error * error;
						}
						const double radius = .1 * ( 1 + ReceiverSourceAreaSlack + 8.0 * FLT_EPSILON ) + std::sqrt( errorSquared );
						proximate[v] = ReceiverTriangleDistanceSquared( fragment[v].position, reference ) <= radius * radius;
					}
				if ( proximate[0] && proximate[1] && proximate[2] )
				{
					missing = true;
					break;
				}
			}
			continue;
		}
		const auto &placement = page.placements[placed->second];
		bool planar = true;
		for ( int v = 0; v < 3; ++v )
		{
			double label[2], error[2];
			for ( int a = 0; a < 2; ++a )
			{
				label[a] = face.worldToLuxel[a][3];
				double magnitude = std::abs( label[a] );
				for ( int k = 0; k < 3; ++k )
				{
					const double term = fragment[v].position[k] * face.worldToLuxel[a][k];
					label[a] += term;
					magnitude += std::abs( term );
				}
				error[a] = 8.0 * FLT_EPSILON * MAX( 1.0, magnitude );
			}
			const double qx = page.width * fragment[v].uv[0] - .5, qy = page.height * fragment[v].uv[1] - .5;
			const double ex = 8.0 * FLT_EPSILON * MAX( 1.0, std::abs( qx + .5 ) ) + std::abs( placement.a ) * error[0] + std::abs( placement.b ) * error[1];
			const double ey = 8.0 * FLT_EPSILON * MAX( 1.0, std::abs( qy + .5 ) ) + std::abs( placement.c ) * error[0] + std::abs( placement.d ) * error[1];
			planar = planar && ex < .25 && ey < .25 &&
			    std::abs( qx - placement.x - placement.a * label[0] - placement.b * label[1] ) <= ex &&
			    std::abs( qy - placement.y - placement.c * label[0] - placement.d * label[1] ) <= ey;
		}
		if ( !planar )
			continue;
		applicable = true;
		bool faceFound = false;
		std::array<std::array<float, 2>, 3> candidate{};
		// Prefer a common supporting triangle. Source also submits decals whose
		// corners span noncoplanar triangles: reconstruct those corners on this
		// same face, then let rectangular allocation ownership prove the UV
		// interior. Never assemble one decal from different receiver faces.
		for ( int count = quad ? 1 : 3; count >= 1 && !faceFound; count -= 2 )
		{
			int cornerFound[3] = {}; // 1: direct surface; 2: replayed Source interpolation.
			double cornerError[3][2] = {};
			for ( uint32 t = face.firstTriangle; t < face.firstTriangle + face.triangleCount; ++t )
			{
				const auto &reference = map.triangles[t];
				bool possible[3] = { true, true, true };
				for ( int a = 0; a < 3; ++a )
				{
					double lo = MIN( reference.position[0][a], MIN( reference.position[1][a], reference.position[2][a] ) ) - .1;
					double hi = MAX( reference.position[0][a], MAX( reference.position[1][a], reference.position[2][a] ) ) + .1;
					if ( quad && count == 1 )
					{
						const double expansion = ReceiverSourceAreaSlack * MAX( std::abs( lo ), std::abs( hi ) );
						lo -= expansion;
						hi += expansion;
					}
					for ( int v = 0; v < 3; ++v )
						possible[v] = possible[v] && ( fragment[v].position[a] >= lo || ReceiverNear( fragment[v].position[a], lo ) ) &&
						    ( fragment[v].position[a] <= hi || ReceiverNear( fragment[v].position[a], hi ) );
				}
				if ( count == 3 ? !( possible[0] && possible[1] && possible[2] ) : !( possible[0] || possible[1] || possible[2] ) )
					continue;
				double raised[3][3];
				bool normals = true;
				for ( int v = 0; v < 3; ++v )
				{
					const auto vertex = map.referenceVertices[placement.face].find( { reference.position[v][0], reference.position[v][1], reference.position[v][2] } );
					if ( vertex == map.referenceVertices[placement.face].end() || vertex->second.normalState != 1 )
					{
						normals = false;
						break;
					}
					for ( int a = 0; a < 3; ++a )
					{
						// Retain the engine's two float operations before polygon clipping.
						const volatile float push = .1f * vertex->second.normal[a];
						raised[v][a] = float( reference.position[v][a] + push );
					}
				}
				if ( !normals )
				{
					missing = true;
					continue;
				}
				for ( int first = 0; first < 3; first += count )
				{
					if ( !possible[first] )
						continue;
					double label[3][2];
					double labelError[2] = {};
					int proof = 0;
					if ( quad && count == 1 )
					{
						proof = ReceiverUnsignedDecalPoint( fragment[first], face, reference, *quad, raised, label[0], labelError );
						if ( proof < 0 )
							return -1;
						if ( proof )
							proof = 2;
					}
					if ( !proof && ReceiverDecalTriangle( fragment + first, count, raised, reference, label ) )
						proof = 1;
					if ( !proof )
						continue;
					for ( int i = 0; i < count; ++i )
					{
						const int v = first + i;
						if ( cornerFound[v] > proof )
							continue;
						const float u = float( ( placement.x + placement.a * label[i][0] + placement.b * label[i][1] + .5 ) / page.width );
						const float w = float( ( placement.y + placement.c * label[i][0] + placement.d * label[i][1] + .5 ) / page.height );
						const double error[2] = { std::abs( placement.a ) * labelError[0] + std::abs( placement.b ) * labelError[1],
						    std::abs( placement.c ) * labelError[0] + std::abs( placement.d ) * labelError[1] };
						if ( cornerFound[v] == proof &&
						    ( ( !ReceiverNear( page.width * u, page.width * candidate[v][0] ) &&
						          std::abs( page.width * ( double( u ) - candidate[v][0] ) ) > error[0] + cornerError[v][0] ) ||
						        ( !ReceiverNear( page.height * w, page.height * candidate[v][1] ) &&
						            std::abs( page.height * ( double( w ) - candidate[v][1] ) ) > error[1] + cornerError[v][1] ) ) )
						{
							Warning( "Sun receiver corner ambiguity: dface=%u triangle=%u corner=%d proof=%d p=(%.9g %.9g %.9g) texels=(%.9g %.9g)/(%.9g %.9g)\n",
							    face.dfaceIndex, t - face.firstTriangle, v, proof, fragment[v].position[0], fragment[v].position[1], fragment[v].position[2],
							    page.width * candidate[v][0], page.height * candidate[v][1], page.width * u, page.height * w );
							return -1;
						}
						if ( cornerFound[v] < proof )
						{
							candidate[v] = { u, w };
							cornerError[v][0] = error[0];
							cornerError[v][1] = error[1];
						}
						cornerFound[v] = proof;
					}
				}
			}
			faceFound = cornerFound[0] && cornerFound[1] && cornerFound[2];
		}
		if ( !faceFound )
			continue;
		for ( int v = 0; v < 3; ++v )
			if ( found && ( !ReceiverNear( page.width * candidate[v][0], page.width * coordinates[v][0] ) || !ReceiverNear( page.height * candidate[v][1], page.height * coordinates[v][1] ) ) )
				return -1;
		if ( !found )
			coordinates = candidate;
		found = true;
	}
	if ( ( missing || ( applicable && !found ) ) && !map.stats.unresolvedDraws )
	{
		Warning( "Sun receiver displacement proof: missing=%d found=%d candidates=%u\n", int( missing ), int( found ), uint32( candidates.size() ) );
		for ( int v = 0; v < 3; ++v )
			Warning( "  fragment p=(%.9g %.9g %.9g) texel=(%.9g %.9g)\n", fragment[v].position[0], fragment[v].position[1], fragment[v].position[2],
			    page.width * fragment[v].uv[0] - .5, page.height * fragment[v].uv[1] - .5 );
		for ( uint32 f : candidates )
		{
			const auto placed = page.placementByFace.find( f );
			if ( placed == page.placementByFace.end() || !( map.faces[f].flags & SHADOWMAP_RECEIVER_DISPLACEMENT ) )
				continue;
			const auto &p = page.placements[placed->second];
			uint32 known = 0, ambiguous = 0;
			for ( const auto &vertex : map.referenceVertices[f] )
			{
				known += vertex.second.normalState == 1;
				ambiguous += vertex.second.normalState == 2;
			}
			Warning( "  dface=%u rect=(%d,%d,%d,%d) origin=(%d,%d) axes=(%d,%d,%d,%d) normals=%u/%u ambiguous=%u\n",
			    map.faces[f].dfaceIndex, p.left, p.top, p.width, p.height, p.x, p.y, p.a, p.b, p.c, p.d, known, uint32( map.referenceVertices[f].size() ), ambiguous );
		}
	}
	return missing || ( applicable && !found ) ? -1 : found ? 1 :
	                                                          0;
}

// Subtract the reference triangle union. Testing only the three vertices would
// incorrectly accept triangles crossing a hole or a concave/primitive boundary.
bool ReceiverCovered( const ReceiverMapDX12 &map, const ShadowMapReceiverFaceDisk &face, const ReceiverVertexDX12 ( &v )[3] )
{
	double normal[3];
	for ( int a = 0; a < 3; ++a )
		normal[a] = ( v[1].position[( a + 1 ) % 3] - v[0].position[( a + 1 ) % 3] ) * ( v[2].position[( a + 2 ) % 3] - v[0].position[( a + 2 ) % 3] ) -
		    ( v[1].position[( a + 2 ) % 3] - v[0].position[( a + 2 ) % 3] ) * ( v[2].position[( a + 1 ) % 3] - v[0].position[( a + 1 ) % 3] );
	int drop = 0;
	for ( int a = 1; a < 3; ++a )
		if ( std::abs( normal[a] ) > std::abs( normal[drop] ) )
			drop = a;
	const int x = ( drop + 1 ) % 3, y = ( drop + 2 ) % 3;
	bool referenceEndpoints = true;
	const auto &lookup = map.referenceVertices[size_t( &face - map.faces.data() )];
	ReceiverPolygonDX12 initial;
	for ( const auto &p : v )
	{
		const std::array<float, 3> key{ float( p.position[0] ), float( p.position[1] ), float( p.position[2] ) };
		referenceEndpoints = referenceEndpoints && lookup.find( key ) != lookup.end();
		initial.push_back( { p.position[x], p.position[y] } );
	}
	const double area = ReceiverArea( initial );
	if ( area == 0 )
		return false;
	std::vector<ReceiverPolygonDX12> remainder{ initial };
	for ( uint32 t = face.firstTriangle; t < face.firstTriangle + face.triangleCount && !remainder.empty(); ++t )
	{
		const auto &triangle = map.triangles[t];
		// Stock BSP polygons are not necessarily on their nominal BSP plane.
		// Original reference endpoints establish polygon identity even when the
		// renderer chooses a different triangulation of that nonplanar polygon.
		// Clipped/new endpoints instead require this actual triangle's surface.
		if ( !referenceEndpoints )
		{
			double plane[3];
			for ( int a = 0; a < 3; ++a )
				plane[a] = ( double( triangle.position[1][( a + 1 ) % 3] ) - triangle.position[0][( a + 1 ) % 3] ) * ( double( triangle.position[2][( a + 2 ) % 3] ) - triangle.position[0][( a + 2 ) % 3] ) -
				    ( double( triangle.position[1][( a + 2 ) % 3] ) - triangle.position[0][( a + 2 ) % 3] ) * ( double( triangle.position[2][( a + 1 ) % 3] ) - triangle.position[0][( a + 1 ) % 3] );
			bool coplanar = true;
			for ( const auto &point : v )
			{
				double distance = 0, magnitude = 0;
				for ( int a = 0; a < 3; ++a )
				{
					distance += plane[a] * ( point.position[a] - triangle.position[0][a] );
					magnitude += std::abs( plane[a] ) * ( std::abs( point.position[a] ) + std::abs( double( triangle.position[0][a] ) ) );
				}
				coplanar = coplanar && std::abs( distance ) <= 8.0 * FLT_EPSILON * MAX( 1.0, magnitude );
			}
			if ( !coplanar )
				continue;
		}
		ReceiverPoint2DX12 clip[3];
		for ( int i = 0; i < 3; ++i )
			clip[i] = { triangle.position[i][x], triangle.position[i][y] };
		const double winding = ReceiverSide( clip[0], clip[1], clip[2] );
		if ( winding == 0 )
			continue;
		std::vector<ReceiverPolygonDX12> next;
		for ( const auto &polygon : remainder )
		{
			ReceiverPolygonDX12 inside = polygon;
			for ( int edge = 0; edge < 3 && !inside.empty(); ++edge )
			{
				ReceiverPolygonDX12 kept, outside;
				ReceiverSplit( inside, clip[edge], clip[( edge + 1 ) % 3], winding > 0 ? 1 : -1, kept, outside );
				if ( outside.size() >= 3 && ReceiverArea( outside ) > area * 32.0 * FLT_EPSILON )
					next.push_back( std::move( outside ) );
				inside = std::move( kept );
			}
		}
		remainder = std::move( next );
	}
	return remainder.empty();
}

bool ReceiverLuxels( const ReceiverMapDX12 &map, const ShadowMapReceiverFaceDisk &face, const ReceiverVertexDX12 ( &v )[3], double ( &luxel )[3][2], bool &unresolved )
{
	if ( !( face.flags & SHADOWMAP_RECEIVER_DISPLACEMENT ) )
	{
		if ( !ReceiverCovered( map, face, v ) )
			return false;
		for ( int p = 0; p < 3; ++p )
			for ( int a = 0; a < 2; ++a )
			{
				luxel[p][a] = face.worldToLuxel[a][3];
				for ( int j = 0; j < 3; ++j )
					luxel[p][a] += v[p].position[j] * face.worldToLuxel[a][j];
			}
		return true;
	}
	// LOD may connect reference vertices, but morph/seam vertices without unique
	// preserved labels are not parameterized by nearest-point/planar projection.
	for ( int p = 0; p < 3; ++p )
	{
		const std::array<float, 3> key{ float( v[p].position[0] ), float( v[p].position[1] ), float( v[p].position[2] ) };
		const auto &lookup = map.referenceVertices[size_t( &face - map.faces.data() )];
		const auto found = lookup.find( key );
		if ( found == lookup.end() )
			return false;
		if ( found->second.luxel[0] < 0 || found->second.luxel[1] < 0 )
		{
			unresolved = true;
			return false;
		}
		for ( int a = 0; a < 2; ++a )
			luxel[p][a] = found->second.luxel[a];
	}
	const double area = ( luxel[1][0] - luxel[0][0] ) * ( luxel[2][1] - luxel[0][1] ) - ( luxel[1][1] - luxel[0][1] ) * ( luxel[2][0] - luxel[0][0] );
	return area != 0;
}

bool ReceiverEquivalent( const ReceiverMapDX12 &map, const ReceiverPlacementDX12 &a, const ReceiverPlacementDX12 &b );

bool ReceiverFit( const ReceiverMapDX12 &map, uint32 faceIndex, const ReceiverVertexDX12 ( &v )[3], int width, int height, ReceiverPlacementDX12 &out, bool &unresolved )
{
	const auto &f = map.faces[faceIndex];
	double luxel[3][2];
	if ( !ReceiverLuxels( map, f, v, luxel, unresolved ) )
		return false;
	double luxelError[3][2], uvError[3][2];
	for ( int p = 0; p < 3; ++p )
		for ( int a = 0; a < 2; ++a )
		{
			double magnitude = std::abs( luxel[p][a] );
			if ( !( f.flags & SHADOWMAP_RECEIVER_DISPLACEMENT ) )
			{
				magnitude = std::abs( double( f.worldToLuxel[a][3] ) );
				for ( int j = 0; j < 3; ++j )
					magnitude += std::abs( v[p].position[j] * f.worldToLuxel[a][j] );
			}
			luxelError[p][a] = 8.0 * FLT_EPSILON * MAX( 1.0, magnitude );
			uvError[p][a] = 8.0 * FLT_EPSILON * MAX( 1.0, std::abs( ( a ? height : width ) * v[p].uv[a] ) );
		}
	const int transforms[8][4] = { { 1, 0, 0, 1 }, { -1, 0, 0, 1 }, { 1, 0, 0, -1 }, { -1, 0, 0, -1 }, { 0, 1, 1, 0 }, { 0, -1, 1, 0 }, { 0, 1, -1, 0 }, { 0, -1, -1, 0 } };
	bool found = false;
	for ( const auto &m : transforms )
	{
		const double x = width * v[0].uv[0] - 0.5 - m[0] * luxel[0][0] - m[1] * luxel[0][1];
		const double y = height * v[0].uv[1] - 0.5 - m[2] * luxel[0][0] - m[3] * luxel[0][1];
		const double rx = std::round( x ), ry = std::round( y );
		const double errorX = uvError[0][0] + std::abs( m[0] ) * luxelError[0][0] + std::abs( m[1] ) * luxelError[0][1];
		const double errorY = uvError[0][1] + std::abs( m[2] ) * luxelError[0][0] + std::abs( m[3] ) * luxelError[0][1];
		if ( rx < -16384 || rx > 32768 || ry < -16384 || ry > 32768 || errorX >= 0.25 || errorY >= 0.25 ||
		    std::abs( x - rx ) > errorX || std::abs( y - ry ) > errorY )
			continue;
		bool valid = true;
		for ( int p = 0; p < 3; ++p )
		{
			const double qx = width * v[p].uv[0] - 0.5, qy = height * v[p].uv[1] - 0.5;
			const double xError = uvError[p][0] + std::abs( m[0] ) * luxelError[p][0] + std::abs( m[1] ) * luxelError[p][1];
			const double yError = uvError[p][1] + std::abs( m[2] ) * luxelError[p][0] + std::abs( m[3] ) * luxelError[p][1];
			valid = valid && xError < 0.25 && yError < 0.25 &&
			    std::abs( qx - ( rx + m[0] * luxel[p][0] + m[1] * luxel[p][1] ) ) <= xError &&
			    std::abs( qy - ( ry + m[2] * luxel[p][0] + m[3] * luxel[p][1] ) ) <= yError;
		}
		if ( !valid )
			continue;
		ReceiverPlacementDX12 placement;
		placement.face = faceIndex;
		placement.x = int( rx );
		placement.y = int( ry );
		placement.a = m[0];
		placement.b = m[1];
		placement.c = m[2];
		placement.d = m[3];
		const int dx = m[0] * int( f.luxelW - 1 ), ex = m[1] * int( f.luxelH - 1 );
		const int dy = m[2] * int( f.luxelW - 1 ), ey = m[3] * int( f.luxelH - 1 );
		placement.left = placement.x + MIN( 0, dx ) + MIN( 0, ex );
		placement.top = placement.y + MIN( 0, dy ) + MIN( 0, ey );
		placement.width = std::abs( dx ) + std::abs( ex ) + 1;
		placement.height = std::abs( dy ) + std::abs( ey ) + 1;
		if ( !RectFits( placement.left, placement.top, placement.width, placement.height, width, height ) )
			continue;
		if ( found && !ReceiverEquivalent( map, out, placement ) )
		{
			unresolved = true;
			return false;
		}
		if ( !found )
			out = placement;
		found = true;
	}
	return found;
}

unsigned char ReceiverField( const ReceiverMapDX12 &map, const ReceiverPlacementDX12 &p, int x, int y )
{
	const auto &face = map.faces[p.face];
	// Proven brush allocations remain runtime-only, including their decals.
	if ( face.modelIndex )
		return 255;
	const int dx = x - p.x, dy = y - p.y;
	const int s = p.a * dx + p.c * dy, t = p.b * dx + p.d * dy;
	return map.visibility[face.firstSunVisibility + size_t( t ) * face.luxelW + s];
}

bool ReceiverEquivalent( const ReceiverMapDX12 &map, const ReceiverPlacementDX12 &a, const ReceiverPlacementDX12 &b )
{
	if ( a.left != b.left || a.top != b.top || a.width != b.width || a.height != b.height )
		return false;
	if ( a.face == b.face && a.x == b.x && a.y == b.y && a.a == b.a && a.b == b.b && a.c == b.c && a.d == b.d )
		return true;
	for ( int y = a.top; y < a.top + a.height; ++y )
		for ( int x = a.left; x < a.left + a.width; ++x )
			if ( ReceiverField( map, a, x, y ) != ReceiverField( map, b, x, y ) )
				return false;
	return true;
}

void Transition( CCommandRecorderDX12 *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES &state, D3D12_RESOURCE_STATES after )
{
	CResourceStateRefDX12( resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state ).Transition( *list, after );
}

bool CpuHeap( ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &heap )
{
	D3D12_DESCRIPTOR_HEAP_DESC desc{};
	desc.Type = type;
	desc.NumDescriptors = count;
	return SUCCEEDED( device->CreateDescriptorHeap( &desc, IID_PPV_ARGS( &heap ) ) );
}

bool CreateReceiverPage( ID3D12Device *device, ReceiverPageDX12 &page, int width, int height, uint32 initial )
{
	page.width = width;
	page.height = height;
	page.pixels.assign( size_t( width ) * height, initial );
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32_UINT;
	desc.SampleDesc.Count = 1;
	if ( FAILED( CreateCommittedResourceDX12( device, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS( &page.resource ), "shadow", "shadow receiver page" ) ) ||
	    !CpuHeap( device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, page.srvHeap ) )
		return false;
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32_UINT;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView( page.resource.Get(), &srv, page.srvHeap->GetCPUDescriptorHandleForHeapStart() );
	return true;
}

bool UploadReceiverRect( CShaderDeviceDX12 &device, CPipelineCacheDX12 &pipeline, ReceiverPageDX12 &page, int x, int y, int width, int height )
{
	const uint32_t pitch = ( uint32_t( width ) * sizeof( uint32 ) + 255u ) & ~255u;
	const size_t bytes = ( size_t( pitch ) * height + 511u ) & ~size_t( 511u );
	std::vector<unsigned char> upload( bytes, 0 );
	for ( int row = 0; row < height; ++row )
		memcpy( upload.data() + size_t( row ) * pitch, page.pixels.data() + size_t( y + row ) * page.width + x, size_t( width ) * sizeof( uint32 ) );
	ID3D12Resource *source = nullptr;
	uint64_t offset = 0;
	const uint64_t fence = device.NextFenceValue();
	if ( !pipeline.UploadStructured( upload.data(), bytes, 512, fence, &source, &offset ) )
		return false;
	pipeline.RetainExternalResource( page.resource.Get(), fence );
	Transition( device.CommandList(), page.resource.Get(), page.state, D3D12_RESOURCE_STATE_COPY_DEST );
	D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
	src.pResource = source;
	src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src.PlacedFootprint.Offset = offset;
	src.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_UINT, UINT( width ), UINT( height ), 1, pitch };
	dst.pResource = page.resource.Get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	device.CommandList()->CopyTextureRegion( &dst, x, y, 0, &src, nullptr );
	page.fence = fence;
	return true;
}

bool ReceiverElement( const SunReceiverDrawDX12 &draw, const VertexInputDX12 &element, uint32 index, double *out, unsigned count )
{
	if ( element.inputSlot >= ARRAYSIZE( draw.streams ) )
		return false;
	const auto &stream = draw.streams[element.inputSlot];
	if ( !stream.buffer || stream.repetitions != 1 || index < stream.firstVertex || uint64_t( index ) >= uint64_t( stream.firstVertex ) + stream.vertexCount ||
	    index >= uint32( stream.buffer->WrittenCount() ) )
		return false;
	unsigned components = element.format == DXGI_FORMAT_R32G32_FLOAT ? 2 : element.format == DXGI_FORMAT_R32G32B32_FLOAT ? 3 :
	    element.format == DXGI_FORMAT_R32G32B32A32_FLOAT                                                                 ? 4 :
	                                                                                                                       0;
	if ( components < count )
		return false;
	const uint64_t offset = uint64_t( stream.byteOffset ) + uint64_t( index ) * stream.buffer->Stride() + element.byteOffset;
	const auto bytes = stream.buffer->Data();
	if ( element.byteOffset + components * sizeof( float ) > stream.buffer->Stride() || offset > bytes.size() || components * sizeof( float ) > bytes.size() - offset )
		return false;
	float values[4];
	memcpy( values, bytes.data() + size_t( offset ), components * sizeof( float ) );
	for ( unsigned i = 0; i < count; ++i )
	{
		if ( !ShadowMap_IsFiniteFloat( values[i] ) )
			return false;
		out[i] = values[i];
	}
	return true;
}

bool StaticPropTriangleBuffer( CShaderDeviceDX12 *device, CPipelineCacheDX12 &pipeline, const void *data, size_t bytes,
    CPipelineCacheDX12::StaticBufferPage *page, Microsoft::WRL::ComPtr<ID3D12Resource> &resource, D3D12_GPU_VIRTUAL_ADDRESS &address )
{
	ID3D12Resource *upload = nullptr;
	uint64 offset = 0;
	const uint64 fence = device->NextFenceValue();
	if ( !pipeline.UploadStructured( data, bytes, sizeof( DX12StaticPropTriangleGpu ), fence, &upload, &offset ) )
		return false;
	if ( !pipeline.CopyStaticBuffer( device->CommandList(), page, upload, offset, bytes, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
	         "static prop triangle buffer", resource, address ) )
		return false;
	pipeline.RetainExternalResource( resource.Get(), fence );
	return true;
}

bool LightingNullTable( ID3D12Device *device, Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &table )
{
	if ( !CpuHeap( device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, DX12_LIGHTING_RESOURCE_TABLE_COUNT, table ) )
		return false;
	const UINT stride = device->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	D3D12_SHADER_RESOURCE_VIEW_DESC texture{};
	texture.Format = DXGI_FORMAT_R32_FLOAT;
	texture.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	texture.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	texture.Texture2D.MipLevels = 1;
	for ( UINT i = 0; i <= DX12_LIGHTING_T_STATIC_SUN; ++i )
		device->CreateShaderResourceView( nullptr, &texture, Offset( table->GetCPUDescriptorHandleForHeapStart(), i, stride ) );
	for ( UINT i = DX12_LIGHTING_T_LIGHTS; i <= DX12_LIGHTING_T_TILE_INDICES; ++i )
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC buffer{};
		buffer.Format = DXGI_FORMAT_UNKNOWN;
		buffer.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		buffer.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		buffer.Buffer.NumElements = 1;
		buffer.Buffer.StructureByteStride = i == DX12_LIGHTING_T_LIGHTS ? sizeof( RuntimeShadowLightGpu ) : i == DX12_LIGHTING_T_TILE_RANGES ? 8 :
		                                                                                                                                       4;
		device->CreateShaderResourceView( nullptr, &buffer, Offset( table->GetCPUDescriptorHandleForHeapStart(), i, stride ) );
	}
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC buffer{};
		buffer.Format = DXGI_FORMAT_UNKNOWN;
		buffer.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		buffer.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		buffer.Buffer.NumElements = 1;
		buffer.Buffer.StructureByteStride = 16;
		device->CreateShaderResourceView( nullptr, &buffer, Offset( table->GetCPUDescriptorHandleForHeapStart(), DX12_LIGHTING_T_TILE_SPECULAR, stride ) );
	}
	texture.Format = DXGI_FORMAT_R32_UINT;
	device->CreateShaderResourceView( nullptr, &texture, Offset( table->GetCPUDescriptorHandleForHeapStart(), DX12_LIGHTING_T_SUN_VISIBILITY, stride ) );
	for ( UINT i = DX12_LIGHTING_T_VISIBILITY_FACES; i <= DX12_LIGHTING_T_PROP_MESHES; ++i )
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC buffer{};
		buffer.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		buffer.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		buffer.Buffer.NumElements = 1;
		if ( i == DX12_LIGHTING_T_VISIBILITY_PAYLOAD )
		{
			buffer.Format = DXGI_FORMAT_R32_TYPELESS;
			buffer.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		}
		else
			buffer.Buffer.StructureByteStride = 16;
		device->CreateShaderResourceView( nullptr, &buffer, Offset( table->GetCPUDescriptorHandleForHeapStart(), i, stride ) );
	}
	// t1034 is bound as a root SRV, but its table slot is part of the contiguous copy.
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC buffer{};
		buffer.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		buffer.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		buffer.Buffer.NumElements = 1;
		buffer.Buffer.StructureByteStride = sizeof( DX12StaticPropTriangleGpu );
		device->CreateShaderResourceView( nullptr, &buffer, Offset( table->GetCPUDescriptorHandleForHeapStart(), DX12_LIGHTING_T_PROP_TRIANGLES, stride ) );
	}
	return true;
}

bool NativeLogicalAvailable( IFileSystem &filesystem, const char *name, bool pixel, bool lightingReceiver )
{
	ShaderVcsFile file;
	CUtlString error;
	if ( !file.Open( filesystem, name, pixel ? VcsStage::Pixel : VcsStage::Vertex, error ) )
		return false;
	if ( pixel && V_strstr( name, "_highres_" ) &&
	    ( !file.HighresAbi() || !file.SamplerRolesReady() || !file.LightmapSamplerMask() ) )
		return false;
	uint32 index = 0;
	for ( size_t ordinal = 0; file.StaticComboIndex( ordinal, index ); ++ordinal )
	{
		if ( !file.LoadStaticCombo( index, error ) )
			return false;
		for ( uint32 dynamic = 0; dynamic < file.DynamicComboCount(); ++dynamic )
		{
			const VcsPayload *payload = file.DynamicPayload( index, dynamic );
			if ( !payload )
				continue;
			if ( payload->tokens.Count() < 4 || memcmp( payload->tokens.Base(), "DXBC", 4 ) )
				return false;
			bool lighting = false, visibility = false, propVisibility = false;
			if ( !ValidateLightingShaderDX12( { payload->tokens.Base(), SIZE_T( payload->tokens.Count() ) }, pixel, &lighting, error, &visibility, &propVisibility ) )
				return false;
			if ( lighting && RequiresStaticPropReceiverShaderDX12( name ) && !propVisibility )
				return false;
			if ( pixel && !V_strcmp( name, "lightmappedgeneric_shadowmap_ps51" ) && !visibility )
				return false;
			if ( !pixel && !V_strcmp( name, "depthwrite_instanced_vs51" ) &&
			    !ValidateInstancedCasterShaderDX12( { payload->tokens.Base(), SIZE_T( payload->tokens.Count() ) } ) )
				return false;
			// Replay/unlit combos can legally precede the first actual RGB receiver.
			if ( !lightingReceiver || lighting )
				return true;
		}
	}
	return false;
}
} // namespace

bool ValidateInstancedCasterShaderDX12( const D3D12_SHADER_BYTECODE &bytecode )
{
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	if ( FAILED( ReflectShaderDX12( bytecode.pShaderBytecode, bytecode.BytecodeLength, &reflection ) ) )
		return false;
	D3D12_SHADER_DESC shader{};
	if ( FAILED( reflection->GetDesc( &shader ) ) || ( ( shader.Version >> 16 ) & 0xffffu ) != D3D12_SHVER_VERTEX_SHADER )
		return false;
	bool rows = false;
	for ( UINT i = 0; i < shader.BoundResources; ++i )
	{
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if ( FAILED( reflection->GetResourceBindingDesc( i, &binding ) ) )
			return false;
		// Engine cbuffers are validated against kEngineCBufferLayouts by the record loader; nothing else may be bound.
		if ( binding.Type == D3D_SIT_CBUFFER )
			continue;
		if ( rows || binding.Type != D3D_SIT_STRUCTURED || binding.Space != DX12_INSTANCE_REGISTER_SPACE || binding.BindPoint != DX12_INSTANCE_T_MODEL_ROWS ||
		    binding.BindCount != 1 || binding.NumSamples != DX12_INSTANCE_ROW_STRIDE || binding.Dimension != D3D_SRV_DIMENSION_BUFFER ||
		    V_strcmp( binding.Name, "g_InstanceModelRows" ) )
			return false;
		rows = true;
	}
	return rows;
}

// Reusable reference-counted receiver packet. Arrays keep capacity when recycled.
struct LightingPacketDX12 final : CFunctor
{
	CLightingDX12 *owner = nullptr;
	std::atomic<int> references{ 1 };
	int operation = 0;
	bool valid = true;
	DX12LightingMapDesc map{};
	DX12LightingViewPacket view{};
	CUtlVector<RuntimeShadowLightGpu> lights;
	CUtlVector<uint32> ranges, indices, tileSpecular;
	CUtlVector<ITexture *> leases; // cascade, static sun, then local pages
	CUtlVector<ResolvedComputeViewDX12> atlasViews;

	int AddRef() override { return ++references; }

	int Release() override
	{
		const int count = --references;
		if ( !count )
			owner->Recycle( this );
		return count;
	}

	void operator()() override { owner->Execute( this ); }
};

namespace
{
constexpr int kMaxModelLights = 8192; // The admitted view-packet limit.

struct ModelLightRayDX12
{
	int node;
	Vector a, b;
};

struct ModelLightMapDX12
{
	uint64 serial = 0;
	CUtlVector<DX12LightingSelectedLight> selected;
	CUtlVector<DX12ModelLightNode> nodes;
	CUtlVector<ModelLightRayDX12> rayStack; // Only the ordered recording owner writes this scratch.
	ModelLightCellsDX12 cells;              // Joins only at map retirement, before the borrowed spans above are freed.
};

// Chart coordinates and descriptor ordinals are irrelevant to model rows. Compare only the inputs to the CPU
// calculation, in GPU light-index order, so moving a shadow chart does not invalidate stationary model origins.
struct ModelLightKeyDX12
{
	static constexpr size_t kRadiometryBytes =
	    offsetof( RuntimeShadowLightGpu, shadowSourceRadius ) - offsetof( RuntimeShadowLightGpu, origin );
	uint32 id, type, unshadowed;
	float realtimeWeight;
	unsigned char radiometry[kRadiometryBytes];

	bool Matches( const RuntimeShadowLightGpu &light ) const
	{
		return id == light.lightId && type == light.type && realtimeWeight == light.realtimeWeight &&
		    unshadowed == ( light.visibilityFlags & DX12_SHADOW_VISIBILITY_UNSHADOWED ) &&
		    !memcmp( radiometry, light.origin, kRadiometryBytes );
	}

	void Set( const RuntimeShadowLightGpu &light )
	{
		id = light.lightId;
		type = light.type;
		unshadowed = light.visibilityFlags & DX12_SHADOW_VISIBILITY_UNSHADOWED;
		realtimeWeight = light.realtimeWeight;
		memcpy( radiometry, light.origin, kRadiometryBytes );
	}
};
} // namespace

// One lighting view scope: its packet reference and the fence-scoped descriptor table built from it.
struct LightingViewStateDX12
{
	LightingPacketDX12 *packet = nullptr;
	uint64_t fence = 0, heap = 0;
	uint64_t modelLightEpoch = 0;
	std::shared_ptr<ModelLightMapDX12> modelMap;
	DescriptorRangeDX12 table{};
	D3D12_GPU_VIRTUAL_ADDRESS constants = 0;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> nullTable;
	ID3D12Resource *structured[4]{};
	uint64_t structuredOffsets[4]{};
	bool highresScope = false, cheapAuxiliary = false, receiverVisibility = false;
	// The packet failed validation: the view keeps its stack slot, and its draws take the neutral packet (no selected
	// sun/local irradiance, as outside any receiver view) instead of being skipped.
	bool neutralized = false;
};

struct CLightingDX12::Impl
{
	CShaderDeviceDX12 *device = nullptr;
	CShaderAPIDX12 *api = nullptr;
	CThreadFastMutex mutex;
	std::atomic<uint32> receiverGeneration{ 0 };
	CUtlVector<LightingPacketDX12 *> freePackets;
	CUtlMap<uint64_t, LightingStatusDX12, uint32_t> statuses{ DefLessFunc( uint64_t ) };
	// Map admission is protected by mutex; views pin the map once. Only the recording owner touches its caches.
	std::shared_ptr<ModelLightMapDX12> modelMap;
	uint64 modelMapSerial = 0;

	void AdmitModelMap( const DX12LightingMapDesc &desc )
	{
		auto map = std::make_shared<ModelLightMapDX12>();
		map->serial = ++modelMapSerial;
		map->selected.CopyArray( desc.selectedLights, desc.selectedLightCount );
		if ( desc.highresRoute )
		{
			map->nodes.CopyArray( desc.modelLightNodes, desc.modelLightNodeCount );
			map->rayStack.SetCount( map->nodes.Count() );
			map->cells.Initialize( map->nodes, map->selected );
		}
		modelMap = std::move( map );
	}

	// Recording owner: compare a bounded set of recent view tables, then key rows by that epoch and exact origin.
	struct ModelViewKey
	{
		uint64 epoch = 0, map = 0;
		int count = 0;
		ModelLightKeyDX12 lights[kMaxModelLights];
	};

	ModelViewKey modelViewKeys[4];
	uint64 nextModelEpoch = 0;

	struct ModelLightTest
	{
		uint64 map = 0;
		Vector receiver, source;
		bool blocked = false;
	};

	std::array<ModelLightTest, 4096> modelLightTests;
	std::array<ModelLightSnapshot, 4096> modelLightingResults;

	struct ModelLightSample
	{
		Vector rgb, direction;
		bool blocked;
	};

	ModelLightSample modelLightSamples[kMaxModelLights];
	uint64 hintMap = 0;
	int hintCount = 0;
	Vector hintOrigins[32];

	void BeginModelView( LightingViewStateDX12 &scope );
	void ComputeModelRows( const LightingViewStateDX12 &scope, ModelLightSnapshot &snapshot );
	std::atomic<uint32> activeMap{ 0 };
	bool highresMap = false;
	uint64 nativeMapGeneration = 0;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mapNullTable;
	std::map<uint32, std::shared_ptr<ReceiverMapDX12>> receiverMaps;
	std::map<uint32, DX12LightingSunVisibilityStats> receiverStats;
	std::map<uint64_t, bool> carrierShaders;
	std::shared_ptr<ReceiverPageDX12> currentReceiverPage, whiteReceiverPage;

	struct RegisteredProp
	{
		DX12StaticPropReceiver receiver{};
		std::vector<DX12StaticPropMeshIdentity> meshes;
		std::string modelName;

		struct MeshProof
		{
			uint32 generation = 0, index = 0, directory[4]{};
			bool valid = false;
		};

		std::vector<MeshProof> proofs; // Only the recording owner mutates cached asset proofs.
	};

	std::map<uint64, std::shared_ptr<RegisteredProp>> registeredProps;
	std::map<StaticPropInstanceKeyDX12, std::vector<std::shared_ptr<RegisteredProp>>> propInstances;
	// Lighting origin by mesh and prop position (the pose's translation, which the engine copies from the authored
	// origin; its rotation part does not always equal the client's AngleMatrix bit for bit, so propInstances misses
	// some rotated props). Props of one mesh at one position share the first one's origin; the count is theirs.
	using PropPlaceKey = std::array<uint64, 3>;
	std::map<PropPlaceKey, std::pair<std::array<float, 3>, uint32>> propPlaces;

	static PropPlaceKey PropPlace( uint64 meshToken, const float matrix[12] )
	{
		uint32 bits[3];
		for ( int i = 0; i < 3; ++i )
		{
			const float value = matrix[3 + i * 4] == 0.f ? 0.f : matrix[3 + i * 4]; // either signed zero
			memcpy( &bits[i], &value, 4 );
		}
		return { meshToken, uint64( bits[0] ) | ( uint64( bits[1] ) << 32 ), bits[2] };
	}

	std::map<uint64, uint32> propMeshRegistrationCounts;
	std::atomic<uint64> propMapped{ 0 }, propUnmatched{ 0 }, propMoved{ 0 }, propAmbiguous{ 0 }, propCacheBuilds{ 0 };

	struct ModelMetadata
	{
		DX12ModelMeshMetadata value{};
		std::string modelName;
	};

	std::map<uint64, std::shared_ptr<ModelMetadata>> modelMeshes;

	struct PropLookup
	{
		uint64 revision = 0;
		StaticPropInstanceKeyDX12 key{};
		std::shared_ptr<ModelMetadata> metadata;
		std::shared_ptr<RegisteredProp> record;
		bool registered = false, ambiguous = false;
	};

	std::array<PropLookup, 512> propLookups{};
	std::atomic<uint64> propLookupRevision{ 1 };
	using PropDetailKey = std::array<uint64, 12>;

	struct PropDetail
	{
		DX12StaticPropVisibilityDetail value{};
		std::shared_ptr<ModelMetadata> metadata;
		std::string modelName, materialName;
	};

	CUtlMap<PropDetailKey, int, int> propDetailKeys{ DefLessFunc( PropDetailKey ) };
	std::vector<PropDetail> propDetails; // Node index selects a reusable, pre-sized label record.

	void ClearDetailRows()
	{
		FOR_EACH_MAP_FAST( propDetailKeys, i )
		propDetails[i].metadata.reset();
		propDetailKeys.RemoveAll();
	}

	uint64 propModelDraws = 0, propAuthoredModelDraws = 0, propRegisteredDraws = 0, propRegisteredFallbackDraws = 0;
	uint64 propDetailOverflow = 0;
	std::array<uint64, DX12_PROP_VISIBILITY_REASON_COUNT> propReasons{};

	void ClearPropDiagnostics()
	{
		propLookups.fill( PropLookup{} );
		++propLookupRevision;
		modelMeshes.clear();
		ClearDetailRows();
		propModelDraws = propAuthoredModelDraws = propRegisteredDraws = propRegisteredFallbackDraws = propDetailOverflow = 0;
		propMemoAuthoredDraws.store( 0, std::memory_order_relaxed );
		propMemoRegisteredDraws.store( 0, std::memory_order_relaxed );
		propMemoFallbackDraws.store( 0, std::memory_order_relaxed );
		for ( auto &count : propMemoReasons )
			count.store( 0, std::memory_order_relaxed );
		propReasons.fill( 0 );
	}

	void RecordPropDraw( uint64 meshToken, const SunReceiverDrawDX12 &draw,
	    const std::shared_ptr<ModelMetadata> &metadata, const DX12StaticPropReceiver *receiver,
	    const VertexInputDX12 *position, uint32 flags, DX12StaticPropVisibilityReason reason )
	{
		const uint32 skin = receiver ? receiver->skin : ~0u;
		const uint32 slot = position ? position->inputSlot : ~0u;
		const uint32 format = position ? uint32( position->format ) : 0u;
		const uint32 repetitions = slot < ARRAYSIZE( draw.streams ) ? draw.streams[slot].repetitions : 0u;
		if ( metadata )
		{
			flags |= DX12_PROP_DRAW_MODEL_METADATA;
			if ( metadata->value.staticPropModel )
				flags |= DX12_PROP_DRAW_AUTHORED_STATIC_MODEL;
		}
		if ( receiver )
			flags |= DX12_PROP_DRAW_REGISTERED_RECEIVER;
		const PropDetailKey key{ { meshToken, draw.materialToken,
		    uint64( reinterpret_cast<uintptr_t>( draw.vertexLogical ) ), uint64( reinterpret_cast<uintptr_t>( draw.pixelLogical ) ),
		    draw.pass, flags, uint64( reason ), skin, ( uint64( format ) << 32 ) | slot, uint64( draw.primitive ), repetitions,
		    receiver ? receiver->modelChecksum : 0u } };
		AUTO_LOCK( mutex );
		++propModelDraws;
		++propReasons[reason];
		if ( flags & DX12_PROP_DRAW_AUTHORED_STATIC_MODEL )
			++propAuthoredModelDraws;
		if ( receiver )
		{
			++propRegisteredDraws;
			if ( reason != DX12_PROP_VISIBILITY_MAPPED )
				++propRegisteredFallbackDraws;
		}
		int row = propDetailKeys.Find( key );
		if ( row == propDetailKeys.InvalidIndex() )
		{
			if ( propDetailKeys.Count() == DX12_STATIC_PROP_VISIBILITY_MAX_DETAILS )
			{
				++propDetailOverflow;
				return;
			}
			row = propDetailKeys.Insert( key, 0 );
			auto &detail = propDetails[row];
			detail.metadata = metadata;
			detail.modelName = !metadata && receiver && receiver->modelName ? receiver->modelName : "";
			detail.materialName = draw.materialName ? draw.materialName : "";
			auto &v = detail.value;
			v = {};
			// Shader snapshot names are process-lifetime interned strings.
			v.vertexShader = draw.vertexLogical ? draw.vertexLogical : "";
			v.pixelShader = draw.pixelLogical ? draw.pixelLogical : "";
			v.meshToken = meshToken;
			v.materialToken = draw.materialToken;
			v.modelChecksum = metadata ? metadata->value.modelChecksum : receiver ? receiver->modelChecksum :
			                                                                        0u;
			v.bodyPart = metadata ? metadata->value.bodyPart : ~0u;
			v.subModel = metadata ? metadata->value.subModel : ~0u;
			v.lod = metadata ? metadata->value.lod : ~0u;
			v.studioMesh = metadata ? metadata->value.studioMesh : ~0u;
			v.stripGroup = metadata ? metadata->value.stripGroup : ~0u;
			v.skin = skin;
			v.pass = draw.pass;
			v.flags = flags;
			v.reason = reason;
			v.primitive = uint32( draw.primitive );
			v.positionSlot = slot;
			v.positionFormat = format;
			v.positionRepetitions = repetitions;
		}
		++propDetails[row].value.draws;
	}

	using PropDrawKey = std::array<uint64, 20>;

	struct PropDraw
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> triangles;
		D3D12_GPU_VIRTUAL_ADDRESS triangleAddress = 0;
		uint32 count = 0;
		StaticPropDirectMetadataDX12 direct;
		uint64 retainedFence = 0, constantsFence = 0;
		DX12StaticPropDrawConstants constants{};
		D3D12_GPU_VIRTUAL_ADDRESS constantsAddress = 0;
	};

	CUtlMap<PropDrawKey, PropDraw, int> propDraws{ DefLessFunc( PropDrawKey ) };
	CUtlMap<PropDrawKey, PropDraw, int> pendingPropDraws{ DefLessFunc( PropDrawKey ) };
	unsigned pendingCapacity = 256, pendingOverflow = 0;

	// Recording-owner memo of mapped registered-prop draws: a draw seen before with the same geometry and pose skips the
	// registry lookups and the topology map. Entries point into propDraws, which only this thread mutates; every
	// erase bumps propDrawsEpoch. Hits are counted here and added to the shared totals when stats are read.
	struct PropDrawMemo
	{
		uint64 meshToken = 0, lookupRevision = 0, drawsEpoch = 0, vertexIdentity = 0, vertexVersion = 0, indexIdentity = 0, indexVersion = 0, indexOffset = 0;
		uint32 map = 0, firstIndex = 0, indexCount = 0, primitive = 0, byteOffset = 0, firstVertex = 0, vertexCount = 0;
		uint32 positionInput = 0, positionSlot = 0, positionOffset = 0, positionFormat = 0;
		const char *positionSemantic = nullptr;
		float pose[12]{};
		PropDraw *proof = nullptr;
		uint32 directory[2]{};
		// A lookup that found no receiver for this mesh at this pose: only the registry revision and the pose decide it.
		bool negative = false, authored = false, registered = false;
		uint8 reason = 0, counter = 0; // counter: 1 moved, 2 unmatched, 3 ambiguous
	};

	std::array<PropDrawMemo, 8192> propDrawMemos{};

	// Meshes no static prop registered (characters, weapons, physics props): the answer does not depend on the pose.
	struct PropMeshMemo
	{
		uint64 meshToken = 0, lookupRevision = 0;
		uint32 map = 0;
		uint8 reason = 0;
		bool authored = false;
	};

	std::array<PropMeshMemo, 2048> propMeshMemos{};

	// Recording-owner memo of StaticPropLightingOrigin by mesh and pose.
	struct PropOriginMemo
	{
		uint64 meshToken = 0, lookupRevision = 0;
		uint32 map = 0;
		float pose[12]{}, origin[3]{};
		bool found = false;
	};

	std::array<PropOriginMemo, 8192> propOriginMemos{};
	uint64 propDrawsEpoch = 1;
	std::atomic<uint64> propMemoAuthoredDraws{ 0 }, propMemoRegisteredDraws{ 0 }, propMemoFallbackDraws{ 0 };
	std::array<std::atomic<uint64>, DX12_PROP_VISIBILITY_REASON_COUNT> propMemoReasons{};

	static void Bump( std::atomic<uint64> &counter ) { counter.store( counter.load( std::memory_order_relaxed ) + 1, std::memory_order_relaxed ); }

	void CountMemoDraw( const PropDrawMemo &memo, uint32 reason )
	{
		Bump( propMemoReasons[reason] );
		if ( memo.authored )
			Bump( propMemoAuthoredDraws );
		if ( memo.registered )
		{
			Bump( propMemoRegisteredDraws );
			if ( reason != DX12_PROP_VISIBILITY_MAPPED )
				Bump( propMemoFallbackDraws );
		}
	}

	static PropDrawMemo &PropDrawMemoSlot( std::array<PropDrawMemo, 8192> &memos, uint64 meshToken, int firstIndex, const float pose[12] )
	{
		uint32 bits[3];
		memcpy( &bits[0], &pose[3], 4 );
		memcpy( &bits[1], &pose[7], 4 );
		memcpy( &bits[2], &pose[11], 4 );
		return memos[Mix32HashFunctor()( uint32( meshToken >> 4 ) ^ uint32( firstIndex ) * 0x9E3779B1u ^ bits[0] ^ bits[1] * 31u ^ bits[2] * 131u ) % memos.size()];
	}

	// Uploads the draw's constants (once per fence while unchanged) and binds its triangle buffer.
	bool EmitPropDraw( PropDraw &proof, const uint32 directory[2], const float modelToWorld[12], CPipelineCacheDX12::BindingInputDX12 &input )
	{
		const uint64 fence = device->NextFenceValue();
		DX12StaticPropDrawConstants constants{};
		constants.entriesAndTriangles[0] = directory[0];
		constants.entriesAndTriangles[1] = directory[1];
		constants.entriesAndTriangles[3] = proof.count;
		memcpy( constants.modelToWorld, modelToWorld, sizeof( constants.modelToWorld ) );
		memcpy( constants.direct, proof.direct.direct, sizeof( constants.direct ) );
		const auto &view = Scope()->packet->view;
		for ( uint32 style = 0; style < proof.direct.styleCount; ++style )
			constants.styles[style] = view.styles[proof.direct.styles[style]];
		if ( proof.constantsFence != fence || memcmp( &proof.constants, &constants, sizeof( constants ) ) )
		{
			if ( !api->m_Pipeline.UploadTransient( &constants, sizeof( constants ), 256, 256, fence, proof.constantsAddress ) )
			{
				Fail( SHADOWMAP_ERR_RESIDENCY );
				return false;
			}
			proof.constants = constants;
			proof.constantsFence = fence;
		}
		if ( proof.retainedFence != fence )
		{
			api->m_Pipeline.RetainExternalResource( proof.triangles.Get(), fence );
			proof.retainedFence = fence;
		}
		input.propDrawConstants = proof.constantsAddress;
		input.propTriangles = proof.triangleAddress;
		++propMapped;
		return true;
	}

	CPipelineCacheDX12::StaticBufferPage propTrianglePage;
	Microsoft::WRL::ComPtr<ID3D12Resource> neutralPropTriangles;
	D3D12_GPU_VIRTUAL_ADDRESS neutralPropAddress = 0;
	uint64 neutralPropFence = 0;
	D3D12_GPU_VIRTUAL_ADDRESS neutralPropConstants = 0;
	using ViewState = LightingViewStateDX12;
	CUtlVector<ViewState *> views, freeViews;
	ViewState neutral;
	LightingPacketDX12 neutralPacket;

	uint64_t Key( uint32 map, uint32 view ) const { return ( uint64_t( map ) << 32 ) | view; }

	void Status( uint32 map, uint32 view, DX12LightingStatus status, const char *error = nullptr )
	{
		AUTO_LOCK( mutex );
		const uint64_t key = Key( map, view );
		uint32_t index = statuses.Find( key );
		if ( index == statuses.InvalidIndex() )
			index = statuses.Insert( key );
		LightingStatusDX12 &entry = statuses[index];
		if ( !view )
			entry.completed = true;
		if ( entry.state == DX12_LIGHTING_STATUS_FAILED )
			return;
		entry.state = status;
		if ( error )
			entry.error = error;
	}

	void Fail( const char *error, uint32 map = 0, uint32 view = 0 )
	{
		if ( device && device->Highres().EnhancedMap() )
			device->Highres().DisableMap( error );
		if ( !map )
			map = activeMap.load() ? activeMap.load() : receiverGeneration.load();
		if ( !view && views.Count() && views.Tail()->packet->view.mapGeneration == map )
			view = views.Tail()->packet->view.viewGeneration;
		Status( map, view, DX12_LIGHTING_STATUS_FAILED, error );
		Status( map, 0, DX12_LIGHTING_STATUS_FAILED, error );
		const uint32 active = activeMap.load();
		if ( active && active != map )
			Status( active, 0, DX12_LIGHTING_STATUS_FAILED, error );
	}

	// One view's packet failed validation: only that view's status fails; the map and its enhanced lighting continue.
	void FailView( const char *error, uint32 map, uint32 view )
	{
		Status( map, view, DX12_LIGHTING_STATUS_FAILED, error );
	}

	// The innermost view that draws with its own packet; null inside a neutralized view or outside any view.
	ViewState *Scope() { return views.Count() && !views.Tail()->neutralized ? views.Tail() : nullptr; }

	bool Failed( uint32 map, uint32 view = 0 )
	{
		AUTO_LOCK( mutex );
		uint32_t i = statuses.Find( Key( map, 0 ) );
		if ( i != statuses.InvalidIndex() && statuses[i].state == DX12_LIGHTING_STATUS_FAILED )
			return true;
		i = statuses.Find( Key( map, view ) );
		return i != statuses.InvalidIndex() && statuses[i].state == DX12_LIGHTING_STATUS_FAILED;
	}
};

CLightingDX12::CLightingDX12() : m_Impl( new Impl ) {}

CLightingDX12::~CLightingDX12()
{
	Shutdown();
	for ( LightingPacketDX12 *packet : m_Impl->freePackets )
		delete packet;
	for ( Impl::ViewState *view : m_Impl->freeViews )
		delete view;
	delete m_Impl;
}

void CLightingDX12::Initialize( CShaderDeviceDX12 *device, CShaderAPIDX12 *api )
{
	AUTO_LOCK( m_Impl->mutex );
	m_Impl->device = device;
	m_Impl->api = api;
	m_Impl->pendingPropDraws.EnsureCapacity( m_Impl->pendingCapacity );
	m_Impl->propDetailKeys.EnsureCapacity( DX12_STATIC_PROP_VISIBILITY_MAX_DETAILS );
	m_Impl->propDetails.resize( DX12_STATIC_PROP_VISIBILITY_MAX_DETAILS );
	for ( auto &detail : m_Impl->propDetails )
	{
		detail.modelName.reserve( MAX_PATH );
		detail.materialName.reserve( MAX_PATH );
	}
	m_Impl->neutralPacket.view.constants.cShadowViewport[2] = 1.f;
	m_Impl->neutralPacket.view.constants.cShadowViewport[3] = 1.f;
	m_Impl->neutral.packet = &m_Impl->neutralPacket;
}

void CLightingDX12::Shutdown()
{
	Impl &s = *m_Impl;
	s.propDraws.RemoveAll();
	s.pendingPropDraws.RemoveAll();
	++s.propDrawsEpoch;
	s.neutralPropTriangles.Reset();
	s.propTrianglePage = {};
	s.neutralPropFence = 0;
	s.neutralPropConstants = 0;
	while ( s.views.Count() )
	{
		Impl::ViewState *view = s.views.Tail();
		view->packet->Release();
		s.views.RemoveMultipleFromTail( 1 );
		delete view;
	}
	AUTO_LOCK( s.mutex );
	s.registeredProps.clear();
	s.propInstances.clear();
	s.propPlaces.clear();
	s.propMeshRegistrationCounts.clear();
	s.ClearPropDiagnostics();
	s.statuses.RemoveAll();
	s.modelMap.reset();
	s.mapNullTable.Reset();
	s.currentReceiverPage.reset();
	s.whiteReceiverPage.reset();
	s.receiverMaps.clear();
	s.receiverStats.clear();
	s.carrierShaders.clear();
	s.neutral = {};
	s.activeMap = 0;
	s.highresMap = false;
	s.nativeMapGeneration = 0;
	s.receiverGeneration.store( 0 );
	s.api = nullptr;
	s.device = nullptr;
}

bool CLightingDX12::ValidateMap( const DX12LightingMapDesc &map, char *error, int errorBytes )
{
	Impl &s = *m_Impl;
	AUTO_LOCK( s.mutex );
	const char *failure = nullptr;
	if ( map.shaderAbi != DX12_LIGHTING_SHADER_ABI )
		failure = SHADOWMAP_ERR_SHADER_UNAVAILABLE;
	else if ( !s.device || !s.device->NativeDevice() || !g_pHardwareConfigDX12 || g_pHardwareConfigDX12->ResourceBindingTier() < 2 )
		failure = SHADOWMAP_ERR_REQUIRES_DX12;
	else if ( !s.api || !s.api->m_Pipeline.LightingRootAvailable() )
		failure = SHADOWMAP_ERR_SHADER_UNAVAILABLE;
	else if ( !map.mapGeneration || map.mode >= SHADOWMAP_MODE_COUNT || ( !map.highresRoute && !map.selectedLightCount ) || map.selectedLightCount > 8192 || ( map.selectedLightCount && !map.selectedLights ) || map.sunLightIndex < -1 || ( map.sunLightIndex >= 0 && uint32( map.sunLightIndex ) >= map.selectedLightCount ) )
		failure = SHADOWMAP_ERR_INVALID_METADATA;
	else if ( map.modelLightNodeCount > MAX_MAP_NODES || ( map.modelLightNodeCount && !map.modelLightNodes ) )
		failure = SHADOWMAP_ERR_INVALID_METADATA;
	bool sunFound = map.sunLightIndex == -1;
	for ( int axis = 0; !failure && axis < 3; ++axis )
		if ( !ShadowMap_IsFiniteFloat( map.worldMins[axis] ) || !ShadowMap_IsFiniteFloat( map.worldMaxs[axis] ) || map.worldMins[axis] > map.worldMaxs[axis] )
			failure = SHADOWMAP_ERR_INVALID_METADATA;
	for ( uint32 i = 0; !failure && i < map.selectedLightCount; ++i )
	{
		const DX12LightingSelectedLight &light = map.selectedLights[i];
		if ( light.type > DX12_SHADOW_LIGHT_SPOT || light.style < 0 || light.style >= 256 || light.lightId != i )
		{
			failure = SHADOWMAP_ERR_INVALID_METADATA;
			break;
		}
		const float *floats = light.origin;
		for ( size_t f = 0; f < ( sizeof( light ) - offsetof( DX12LightingSelectedLight, origin ) ) / sizeof( float ); ++f )
			if ( !ShadowMap_IsFiniteFloat( floats[f] ) )
				failure = SHADOWMAP_ERR_INVALID_METADATA;
		if ( !ShadowMap_IsFiniteFloat( light.shadowSourceRadius ) || !ShadowMap_IsFiniteFloat( light.shadowSunAngularRadius ) || light.shadowSourceRadius < 0.f || light.shadowSunAngularRadius < 0.f || light.shadowSunAngularRadius >= SHADOWMAP_MAX_SUN_ANGULAR_RADIUS )
			failure = SHADOWMAP_ERR_INVALID_EMITTER_SIZE;
		if ( light.type == DX12_SHADOW_LIGHT_SUN )
		{
			if ( sunFound || int32( light.lightId ) != map.sunLightIndex )
				failure = SHADOWMAP_ERR_INVALID_METADATA;
			sunFound = true;
		}
	}
	if ( !failure && !sunFound )
		failure = SHADOWMAP_ERR_INVALID_METADATA;
	if ( !failure && map.highresRoute )
	{
		DX12HighresMapStatus status{};
		char reason[512];
		s.device->Highres().GetStatus( status, reason, sizeof( reason ) );
		if ( map.highresRoute != 1 || !map.nativeMapGeneration || status.nativeMapGeneration != map.nativeMapGeneration ||
		    ( status.state != DX12_HIGHRES_READY && status.state != DX12_HIGHRES_PENDING ) ||
		    status.lightingLump != uint32( map.mode == SHADOWMAP_MODE_HDR ? LUMP_LIGHTING_HDR : LUMP_LIGHTING ) ||
		    ( status.faceLump != LUMP_FACES && status.faceLump != LUMP_FACES_HDR ) ||
		    map.receiverFaceCount || map.receiverFaces || map.receiverTriangleCount || map.receiverTriangles ||
		    map.sunVisibilityCount || map.sunVisibility || map.receiverQuadCount || map.receiverQuads )
			failure = SHADOWMAP_ERR_INVALID_METADATA;
	}
	else if ( !failure && ( map.nativeMapGeneration || !ValidateReceiverSpans( map ) ) )
		failure = SHADOWMAP_ERR_INVALID_METADATA;
	if ( !failure )
	{
		IFileSystem *filesystem = g_pShaderDeviceMgrDX12 ? g_pShaderDeviceMgrDX12->HostFileSystem() : nullptr;
		const char *const names[] = { "lightmappedgeneric_shadowmap_vs51", "lightmappedgeneric_shadowmap_ps51", "vertexlit_and_unlit_generic_shadowmap_vs51", "vertexlit_and_unlit_generic_shadowmap_ps51", "dx12_detailshadowlit_vs51", "dx12_detailshadowlit_ps51", "dx12_detailshadowlit_depth_ps51" };
		const char *const highresNames[] = {
		    "lightmappedgeneric_highres_vs51", "lightmappedgeneric_highres_ps51",
		    "worldtwotextureblend_highres_ps51", "lightmappedgeneric_decal_highres_vs51",
		    "lightmappedgeneric_decal_highres_ps51", "lightmappedreflective_highres_vs51",
		    "lightmappedreflective_highres_ps51", "water_highres_vs51", "water_highres_ps51",
		    "shatteredglass_highres_vs51", "shatteredglass_highres_ps51",
		    "worldvertextransition_editor_highres_vs51", "worldvertextransition_editor_highres_ps51",
		    "vertexlit_and_unlit_generic_shadowmap_vs51", "vertexlit_and_unlit_generic_shadowmap_ps51",
		    "dx12_detailshadowlit_vs51", "dx12_detailshadowlit_ps51", "dx12_detailshadowlit_depth_ps51" };
		const char *const *required = map.highresRoute ? highresNames : names;
		const size_t requiredCount = map.highresRoute ? ARRAYSIZE( highresNames ) : ARRAYSIZE( names );
		if ( !filesystem )
			failure = SHADOWMAP_ERR_SHADER_UNAVAILABLE;
		for ( size_t requiredIndex = 0; requiredIndex < requiredCount; ++requiredIndex )
		{
			if ( failure )
				break;
			const char *name = required[requiredIndex];
			const bool pixel = V_strstr( name, "ps51" ) != nullptr;
			const bool lightingReceiver = ( pixel && ( V_strstr( name, "shadowmap" ) != nullptr || V_strstr( name, "highres" ) != nullptr ) ) ||
			    !V_strcmp( name, "dx12_detailshadowlit_vs51" );
			if ( !NativeLogicalAvailable( *filesystem, name, pixel, lightingReceiver ) )
				failure = SHADOWMAP_ERR_SHADER_UNAVAILABLE;
		}
	}
	if ( error && errorBytes > 0 )
		V_strncpy( error, failure ? failure : "", errorBytes );
	return !failure;
}

DX12LightingStatus CLightingDX12::GetStatus( uint32 map, uint32 view, char *error, int errorBytes )
{
	Impl &s = *m_Impl;
	AUTO_LOCK( s.mutex );
	const uint32_t viewIndex = s.statuses.Find( s.Key( map, view ) );
	uint32_t index = viewIndex;
	if ( view && index == s.statuses.InvalidIndex() )
	{
		const uint32_t mapIndex = s.statuses.Find( s.Key( map, 0 ) );
		const char *failure = mapIndex != s.statuses.InvalidIndex() && s.statuses[mapIndex].state == DX12_LIGHTING_STATUS_FAILED ?
		    s.statuses[mapIndex].error.Get() :
		    SHADOWMAP_ERR_INVALID_METADATA;
		if ( error && errorBytes > 0 )
			V_strncpy( error, failure, errorBytes );
		return DX12_LIGHTING_STATUS_FAILED;
	}
	if ( view && !s.statuses[index].completed )
	{
		if ( error && errorBytes > 0 )
			error[0] = 0;
		return DX12_LIGHTING_STATUS_PENDING;
	}
	const uint32_t mapIndex = s.statuses.Find( s.Key( map, 0 ) );
	if ( mapIndex != s.statuses.InvalidIndex() && s.statuses[mapIndex].state == DX12_LIGHTING_STATUS_FAILED )
		index = mapIndex;
	if ( error && errorBytes > 0 )
		V_strncpy( error, index != s.statuses.InvalidIndex() ? s.statuses[index].error.Get() : "", errorBytes );
	const DX12LightingStatus result = index != s.statuses.InvalidIndex() ? s.statuses[index].state : DX12_LIGHTING_STATUS_PENDING;
	if ( view && viewIndex != s.statuses.InvalidIndex() && result != DX12_LIGHTING_STATUS_PENDING )
		s.statuses.RemoveAt( viewIndex );
	return result;
}

void CLightingDX12::SetReceiverFeatureGeneration( uint32 generation )
{
	m_Impl->receiverGeneration.store( generation, std::memory_order_relaxed );
}

uint32 CLightingDX12::ReceiverFeatureGeneration()
{
	return m_Impl->receiverGeneration.load( std::memory_order_relaxed );
}

void CLightingDX12::RejectUnsupportedLitShader( const char *name )
{
	char error[256];
	V_snprintf( error, sizeof( error ), "%s: %s", SHADOWMAP_ERR_SHADER_UNAVAILABLE, name ? name : "<unknown>" );
	if ( m_Impl->device && m_Impl->device->Highres().EnhancedMap() )
	{
		m_Impl->device->Highres().DisableMap( error );
		return;
	}
	const uint32 generation = ReceiverFeatureGeneration();
	if ( generation )
		m_Impl->Status( generation, 0, DX12_LIGHTING_STATUS_FAILED, error );
}

void CLightingDX12::Reclaim()
{
	Impl &s = *m_Impl;
	if ( !s.device )
		return;
	const uint64_t completed = s.device->CompletedFenceValue();
	AUTO_LOCK( s.mutex );
	for ( auto i = s.receiverMaps.begin(); i != s.receiverMaps.end(); )
		if ( i->second->retired && i->second->fence <= completed )
			i = s.receiverMaps.erase( i );
		else
			++i;
}

LightingPacketDX12 *CLightingDX12::Packet( int operation )
{
	AUTO_LOCK( m_Impl->mutex );
	LightingPacketDX12 *packet;
	if ( m_Impl->freePackets.Count() )
	{
		packet = m_Impl->freePackets.Tail();
		m_Impl->freePackets.RemoveMultipleFromTail( 1 );
		packet->references.store( 1 );
	}
	else
		packet = new LightingPacketDX12;
	packet->owner = this;
	packet->operation = operation;
	packet->valid = true;
	packet->map = {};
	packet->view = {};
	return packet;
}

void CLightingDX12::Recycle( LightingPacketDX12 *packet )
{
	for ( ITexture *target : packet->leases )
		if ( target )
			target->Release();
	packet->leases.RemoveAll();
	packet->atlasViews.RemoveAll();
	packet->lights.RemoveAll();
	packet->ranges.RemoveAll();
	packet->indices.RemoveAll();
	packet->tileSpecular.RemoveAll();
	AUTO_LOCK( m_Impl->mutex );
	m_Impl->freePackets.AddToTail( packet );
}

void CLightingDX12::Enqueue( LightingPacketDX12 *packet )
{
	if ( g_pMaterialSystem )
	{
		CMatRenderContextPtr context( g_pMaterialSystem );
		// Scope changes must follow the material command stream, even when this
		// thread temporarily owns the device. Drain buffered draws before the
		// marker; this is not a GPU wait or lifecycle quiescence operation.
		context->Flush( false );
		if ( ICallQueue *queue = context->GetCallQueue() )
			queue->QueueFunctor( packet ); // The recycled packet itself supplies the queue's owning reference.
		else
			( *packet )();
	}
	else
		( *packet )();
	packet->Release();
}

void CLightingDX12::PrepareMap( const DX12LightingMapDesc &map )
{
	// t1026 is uploaded from each view's RuntimeShadowLightGpu packet. Admission needs only CPU
	// descriptors and immutable selected records: no GPU submission, shared recorder access or fence wait.
	Impl &s = *m_Impl;
	char error[256];
	s.Status( map.mapGeneration, 0, DX12_LIGHTING_STATUS_PENDING );
	if ( !ValidateMap( map, error, sizeof( error ) ) )
	{
		s.Status( map.mapGeneration, 0, DX12_LIGHTING_STATUS_FAILED, error );
		return;
	}
	AUTO_LOCK( s.mutex );
	ID3D12Device *device = s.device->NativeDevice();
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> nullTable;
	const bool success = SUCCEEDED( device->GetDeviceRemovedReason() ) && LightingNullTable( device, nullTable );
	uint32_t status = s.statuses.Find( s.Key( map.mapGeneration, 0 ) );
	if ( status == s.statuses.InvalidIndex() )
		status = s.statuses.Insert( s.Key( map.mapGeneration, 0 ) );
	if ( s.statuses[status].state == DX12_LIGHTING_STATUS_FAILED )
		return;
	if ( s.activeMap.load() != map.mapGeneration )
	{
		s.registeredProps.clear();
		s.propInstances.clear();
		s.propPlaces.clear();
		s.propMeshRegistrationCounts.clear();
		s.ClearPropDiagnostics();
		s.propMapped = 0;
		s.propUnmatched = 0;
		s.propMoved = 0;
		s.propAmbiguous = 0;
		s.propCacheBuilds = 0;
	}
	if ( !success )
	{
		s.statuses[status].state = DX12_LIGHTING_STATUS_FAILED;
		s.statuses[status].error = SHADOWMAP_ERR_RESIDENCY;
		return;
	}
	if ( map.highresRoute )
	{
		s.AdmitModelMap( map );
		s.mapNullTable = nullTable;
		s.activeMap.store( map.mapGeneration );
		s.highresMap = true;
		s.nativeMapGeneration = map.nativeMapGeneration;
		s.statuses[status].state = DX12_LIGHTING_STATUS_READY;
		return; // No inverse receiver records, indices, or companion pages exist on this route.
	}
	auto receiver = std::make_shared<ReceiverMapDX12>();
	receiver->generation = map.mapGeneration;
	if ( map.receiverFaceCount )
	{
		receiver->faces.assign( map.receiverFaces, map.receiverFaces + map.receiverFaceCount );
		receiver->triangles.assign( map.receiverTriangles, map.receiverTriangles + map.receiverTriangleCount );
		if ( map.receiverQuadCount )
			receiver->quads.assign( map.receiverQuads, map.receiverQuads + map.receiverQuadCount );
		receiver->visibility.assign( map.sunVisibility, map.sunVisibility + map.sunVisibilityCount );
		receiver->mapped.assign( map.receiverFaceCount, 0 );
		receiver->boxes.resize( map.receiverFaceCount );
		receiver->referenceVertices.resize( map.receiverFaceCount );
		std::vector<uint32> order( map.receiverFaceCount );
		for ( uint32 i = 0; i < map.receiverFaceCount; ++i )
		{
			order[i] = i;
			const auto &face = receiver->faces[i];
			for ( uint32 t = face.firstTriangle; t < face.firstTriangle + face.triangleCount; ++t )
				for ( int v = 0; v < 3; ++v )
					receiver->boxes[i].Add( receiver->triangles[t].position[v] );
			// Exact reference-vertex identity is also needed for nonplanar brush polygons.
			{
				auto &vertices = receiver->referenceVertices[i];
				for ( uint32 t = face.firstTriangle; t < face.firstTriangle + face.triangleCount; ++t )
					for ( int v = 0; v < 3; ++v )
					{
						const auto &triangle = receiver->triangles[t];
						const std::array<float, 3> key{ triangle.position[v][0], triangle.position[v][1], triangle.position[v][2] };
						const std::array<float, 2> label{ triangle.luxel[v][0], triangle.luxel[v][1] };
						const auto existing = vertices.find( key );
						if ( existing == vertices.end() )
							vertices.emplace( key, ReceiverReferenceVertexDX12{ label } );
						else if ( existing->second.luxel != label )
							existing->second.luxel = { -1.f, -1.f };
					}
			}
		}
		receiver->nodes.reserve( size_t( map.receiverFaceCount ) * 2 );
		receiver->BuildNode( order, 0, order.size() );
	}
	receiver->stats.receiverFaces = map.receiverFaceCount;
	// Generation IDs are immutable. Replacing a live generation could alias queued
	// geometry proofs to different masks, so reject it rather than silently reset.
	if ( s.receiverMaps.find( map.mapGeneration ) != s.receiverMaps.end() )
	{
		s.statuses[status].state = DX12_LIGHTING_STATUS_FAILED;
		s.statuses[status].error = SHADOWMAP_ERR_INVALID_METADATA;
		return;
	}
	s.receiverMaps.emplace( map.mapGeneration, receiver );
	s.receiverStats[map.mapGeneration] = receiver->stats;
	s.AdmitModelMap( map );
	s.mapNullTable = nullTable;
	s.highresMap = false;
	s.nativeMapGeneration = 0;
	s.activeMap.store( map.mapGeneration );
	s.statuses[status].state = DX12_LIGHTING_STATUS_READY;
}

float CLightingDX12::GetLocalShadowNear()
{
	Impl &s = *m_Impl;
	const Impl::ViewState *scope = s.Scope();
	if ( !scope )
		return 0.f;
	const LightingPacketDX12 &packet = *scope->packet;
	if ( s.Failed( packet.view.mapGeneration, packet.view.viewGeneration ) )
		return 0.f;
	float nearest = 0.f;
	for ( const RuntimeShadowLightGpu &light : packet.lights )
		if ( light.realtimeWeight > 0.f && light.shadowNear > nearest )
			nearest = light.shadowNear;
	return nearest;
}

// Query immutable structural BSP leaves, not live engine collision from the
// material thread. Shrinking the segment slightly at both ends keeps a light
// or lighting origin exactly on a split from self-occluding.
static bool ModelLightBlocked( const CUtlVector<DX12ModelLightNode> &nodes, ModelLightRayDX12 *stack,
    const Vector &start, const Vector &end )
{
	int count = 1;
	stack[0] = { 0, start, end };
	while ( count )
	{
		ModelLightRayDX12 ray = stack[--count];
		while ( ray.node >= 0 )
		{
			const DX12ModelLightNode &n = nodes[ray.node];
			const float da = DotProduct( ray.a.Base(), n.plane ) - n.plane[3];
			const float db = DotProduct( ray.b.Base(), n.plane ) - n.plane[3];
			const int side = da < 0.0f;
			if ( side != ( db < 0.0f ) )
			{
				// Both pieces have positive extent or touch the split exactly as in the leaf walk.
				const int nearNode = n.children[side], farNode = n.children[1 - side];
				if ( nearNode == -2 || farNode == -2 )
					return true;
				const Vector split = ray.a + ( ray.b - ray.a ) * ( da / ( da - db ) );
				if ( nearNode < 0 )
				{
					ray.a = split;
					ray.node = farNode;
					continue;
				}
				if ( farNode >= 0 )
					stack[count++] = { farNode, split, ray.b };
				ray.b = split;
			}
			ray.node = n.children[side];
		}
		if ( ray.node == -2 )
			return true;
	}
	return false;
}

int CLightingDX12::PrepareModelRows( int limit, ModelLightSnapshot &out )
{
	Impl &s = *m_Impl;
	static const ModelLightSnapshot neutral{};
	if ( !s.Scope() )
	{
		out = neutral;
		return 4;
	}
	auto &scope = *s.Scope();
	const LightingPacketDX12 &packet = *scope.packet;
	const auto &lights = packet.lights;
	// Every prop is lit by the same carriers: probes (or the ambient cube) plus the runtime light table, which holds
	// every map light and the sun. The engine's per-model light list repeats the static worldlights (and the sun as a
	// directional light), unshadowed, on dynamic models only; those slots are blacked out in the pixel engine block
	// after CommitPixelShaderLighting. Slots stay in place: the VS attenuation follows the same order. Engine dynamic
	// lights (muzzle flashes, fire) match no runtime light and remain.
	int live = 0;
	{
		CShaderAPIDX12 &api = *s.api;
		const bool runtimeSun = ( packet.view.constants.cShadowView1[3] & DX12_SHADOW_VIEW_HAS_SUN ) != 0;
		int indices[4] = {};
		const int count = api.SortLocalLights( indices );
		live = count;
		bool changed = false;
		for ( int i = 0; i < count; ++i )
		{
			const LightDesc_t &light = api.m_Lights[indices[i]];
			bool duplicate = light.m_Type == MATERIAL_LIGHT_DIRECTIONAL && runtimeSun;
			for ( int j = 0; !duplicate && light.m_Type != MATERIAL_LIGHT_DIRECTIONAL && j < lights.Count(); ++j )
			{
				const float dx = lights[j].origin[0] - light.m_Position.x, dy = lights[j].origin[1] - light.m_Position.y,
				            dz = lights[j].origin[2] - light.m_Position.z;
				duplicate = dx * dx + dy * dy + dz * dz < 1.0f;
			}
			if ( !duplicate )
				continue;
			--live;
			float ( &info )[6][4] = api.m_NativePSEngine.cLightInfo;
			for ( int channel = 0; channel < 3; ++channel )
			{
				if ( i < 3 )
					info[i * 2][channel] = 0.0f;
				else
					info[channel][3] = 0.0f;
			}
			changed = true;
		}
		if ( changed )
			++api.m_nNativePSEngineVersion;
	}
	if ( limit <= 0 )
	{
		out = neutral;
		return live;
	}
	limit = MIN( limit, 4 );
	const Vector &origin = s.api->m_LightingOrigin;
	const uint32 hash = ( ( FloatBits( origin.x ) * 31u + FloatBits( origin.y ) ) * 31u +
	                        FloatBits( origin.z ) ) *
	    2654435761u;
	auto &cached = s.modelLightingResults[( ( hash >> 16 ) ^ uint32( limit ) ) % s.modelLightingResults.size()];
	if ( cached.epoch != scope.modelLightEpoch || cached.limit != limit || cached.origin != origin )
	{
		cached = neutral;
		cached.epoch = scope.modelLightEpoch;
		cached.origin = origin;
		cached.limit = limit;
		s.ComputeModelRows( scope, cached );
	}
	out = cached;
	return live;
}

void CLightingDX12::Impl::BeginModelView( LightingViewStateDX12 &scope )
{
	auto &map = *scope.modelMap;
	if ( hintCount && hintMap == map.serial && r_dx12_model_light_workers.GetBool() )
		map.cells.Prefetch( hintOrigins, hintCount );
	hintCount = 0;
	hintMap = map.serial;
	const auto &lights = scope.packet->lights;
	for ( const auto &key : modelViewKeys )
	{
		if ( key.map != map.serial || key.count != lights.Count() )
			continue;
		int i = 0;
		while ( i < key.count && key.lights[i].Matches( lights[i] ) )
			++i;
		if ( i == key.count )
		{
			scope.modelLightEpoch = key.epoch;
			return;
		}
	}
	auto &key = modelViewKeys[nextModelEpoch % ARRAYSIZE( modelViewKeys )];
	key.epoch = scope.modelLightEpoch = ++nextModelEpoch;
	key.map = map.serial;
	key.count = lights.Count();
	for ( int i = 0; i < key.count; ++i )
		key.lights[i].Set( lights[i] );
}

void CLightingDX12::Impl::ComputeModelRows( const LightingViewStateDX12 &scope, ModelLightSnapshot &snapshot )
{
	auto &map = *scope.modelMap;
	const auto &lights = scope.packet->lights;
	const Vector &origin = snapshot.origin;
	const int limit = snapshot.limit;
	auto &rows = snapshot.rows;
	const ModelLightCellsDX12::Cell *cell = nullptr;
	if ( !map.nodes.IsEmpty() && r_dx12_model_light_workers.GetBool() )
	{
		cell = map.cells.Lookup( origin );
		if ( !cell && hintMap == map.serial && hintCount < ARRAYSIZE( hintOrigins ) )
			hintOrigins[hintCount++] = origin;
	}
	rows[1][3] = 1.0f;
	float scores[4] = {};
	auto sample = [&]( const RuntimeShadowLightGpu &light, Vector &direction ) -> Vector
	{
		direction.Init( light.origin[0] - origin.x, light.origin[1] - origin.y, light.origin[2] - origin.z );
		const float distance = direction.NormalizeInPlace();
		if ( distance <= 0.0f || ( light.attenuationRadius > 0.0f && distance > light.attenuationRadius ) ||
		    ( light.fadeEnd > light.fadeStart && distance > light.fadeEnd ) )
			return vec3_origin;
		const float clamped = MAX( distance, 1.0f );
		const float d = light.capDist > 0.0f ? MIN( clamped, light.capDist ) : clamped;
		const float denominator = light.constantAttn + d * light.linearAttn + d * d * light.quadraticAttn;
		float falloff = denominator > 0.0f ? 1.0f / denominator : 0.0f;
		if ( light.type == DX12_SHADOW_LIGHT_SPOT )
		{
			const float coneDot = -( direction.x * light.travelDirection[0] + direction.y * light.travelDirection[1] + direction.z * light.travelDirection[2] );
			float cone = 1.0f;
			if ( coneDot <= light.innerConeCos )
			{
				cone = clamp( ( coneDot - light.outerConeCos ) / ( light.innerConeCos - light.outerConeCos ), 0.0f, 1.0f );
				if ( light.exponent != 0.0f && light.exponent != 1.0f )
					cone = powf( cone, light.exponent );
			}
			falloff = coneDot <= light.outerConeCos ? 0.0f : falloff * coneDot * cone;
		}
		if ( light.fadeEnd > light.fadeStart )
		{
			const float t = 1.0f - clamp( ( clamped - light.fadeStart ) / ( light.fadeEnd - light.fadeStart ), 0.0f, 1.0f );
			falloff *= t * t * t * ( t * ( t * 6.0f - 15.0f ) + 10.0f );
		}
		return Vector( light.radiance[0], light.radiance[1], light.radiance[2] ) * falloff;
	};
	auto blocked = [&]( const RuntimeShadowLightGpu &light, const Vector &direction )
	{
		if ( map.nodes.IsEmpty() )
			return false;
		const Vector end( light.origin[0], light.origin[1], light.origin[2] );
		const uint32 id = light.lightId;
		if ( cell && id < uint32( cell->count ) &&
		    !memcmp( light.origin, map.selected[id].origin, sizeof( light.origin ) ) &&
		    cell->result[id] != ModelCellResult::Mixed )
			return cell->result[id] == ModelCellResult::Blocked && ( end - origin ).LengthSqr() > 1.0f / 256.0f;
		// Share exact segments across a model's materials and passes. Do not
		// quantize positions: opposite sides of a wall must not alias.
		const uint32 bucket = ( FloatBits( origin.x ) >> 6 ) ^ ( FloatBits( origin.y ) >> 9 ) ^
		    ( FloatBits( origin.z ) >> 12 ) ^ ( light.lightId * 2654435761u );
		auto &test = modelLightTests[bucket % modelLightTests.size()];
		if ( test.map != map.serial || test.receiver != origin || test.source != end )
		{
			test.map = map.serial;
			test.receiver = origin;
			test.source = end;
			const Vector bias = direction * ( 1.0f / 32.0f );
			test.blocked = ( end - origin ).LengthSqr() > 1.0f / 256.0f &&
			    ModelLightBlocked( map.nodes, map.rayStack.Base(), origin + bias, end - bias );
		}
		return test.blocked;
	};
	// Charted: a positive realtime weight with a shadow map. An UNSHADOWED record (realtime shadows off, editor lights
	// past their shadow budget) has no per-pixel visibility, so it takes the model-origin trace like a static-only one.
	auto charted = []( const RuntimeShadowLightGpu &light )
	{
		return light.realtimeWeight > 0.0f && ( light.visibilityFlags & DX12_SHADOW_VISIBILITY_UNSHADOWED ) == 0;
	};
	for ( int i = 0; i < lights.Count(); ++i )
	{
		auto &contribution = modelLightSamples[i];
		contribution.rgb = sample( lights[i], contribution.direction );
		contribution.blocked = contribution.rgb.LengthSqr() != 0.0f && blocked( lights[i], contribution.direction );
		const Vector &rgb = contribution.rgb;
		const float energy = rgb.x * 0.2126f + rgb.y * 0.7152f + rgb.z * 0.0722f;
		if ( energy <= 0.0f )
			continue;
		// Charted lights precede the others, preserving moving shadow receivers.
		const bool realtime = charted( lights[i] );
		// Charted lights retain per-pixel visibility (a large door may span a
		// penumbra). A light without a map has no visibility endpoint on a
		// moving model, so don't admit it through a structural wall.
		if ( !realtime && contribution.blocked )
			continue;
		int slot = 0;
		while ( slot < limit && rows[0][slot] >= 0.0f )
		{
			const bool previousRealtime = charted( lights[int( rows[0][slot] )] );
			if ( ( realtime && !previousRealtime ) || ( realtime == previousRealtime && energy > scores[slot] ) )
				break;
			++slot;
		}
		if ( slot == limit )
			continue;
		for ( int j = limit - 1; j > slot; --j )
		{
			scores[j] = scores[j - 1];
			rows[0][j] = rows[0][j - 1];
		}
		scores[slot] = energy;
		rows[0][slot] = float( i );
	}
	// A dynamic receiver has no baked per-pixel visibility. Supply its BSP
	// endpoint for the uncharted share of partially resident lights.
	uint32 blockedSlots = 0;
	for ( int slot = 0; slot < limit && rows[0][slot] >= 0.0f; ++slot )
	{
		const auto &light = lights[int( rows[0][slot] )];
		if ( light.realtimeWeight <= 0.0f || ( charted( light ) && light.realtimeWeight >= 1.0f ) )
			continue;
		if ( modelLightSamples[int( rows[0][slot] )].blocked )
			blockedSlots |= 1u << slot;
	}
	rows[2][3] = float( blockedSlots );
	for ( int i = 0; i < lights.Count(); ++i )
	{
		bool inSlots = false;
		for ( int slot = 0; slot < limit; ++slot )
			inSlots |= rows[0][slot] == float( i );
		if ( inSlots )
			continue;
		const auto &contribution = modelLightSamples[i];
		const Vector &rgb = contribution.rgb, &direction = contribution.direction;
		if ( rgb.LengthSqr() == 0.0f || contribution.blocked )
			continue;
		// Retail's six-axis cosine projection, evaluated once at the lighting origin.
		for ( int axis = 0; axis < 3; ++axis )
		{
			const int face = 1 + axis * 2 + ( direction[axis] < 0.0f ? 1 : 0 );
			for ( int channel = 0; channel < 3; ++channel )
				rows[face][channel] += rgb[channel] * fabsf( direction[axis] );
		}
	}
}

void CLightingDX12::BeginView( const DX12LightingViewPacket &view )
{
	// Acceptance establishes Pending before queue replay; unknown/consumed IDs are not pending work.
	m_Impl->Status( view.mapGeneration, view.viewGeneration, DX12_LIGHTING_STATUS_PENDING );
	LightingPacketDX12 *packet = Packet( View );
	packet->view = view;
	packet->valid = view.localTargetCount <= DX12_SHADOW_MAX_LOCAL_PAGES && view.lightCount <= kMaxModelLights &&
	    view.tileCount <= INT_MAX / 2 && view.tileIndexCount <= INT_MAX && ( !view.localTargetCount || view.localTargets ) &&
	    ( !view.lightCount || view.lights ) && ( !view.tileCount || view.tileRanges ) &&
	    ( !view.tileIndexCount || view.tileIndices ) && uint64( view.tileSpecularCount ) == uint64( view.tileCount ) * 4u &&
	    ( !view.tileSpecularCount || view.tileSpecular );
	if ( packet->valid )
	{
		packet->lights.CopyArray( view.lights, view.lightCount );
		packet->ranges.CopyArray( view.tileRanges, view.tileCount * 2 );
		packet->indices.CopyArray( view.tileIndices, view.tileIndexCount );
		packet->tileSpecular.CopyArray( view.tileSpecular, view.tileSpecularCount );
		packet->leases.AddToTail( view.cascadeAtlasTarget );
		packet->leases.AddToTail( view.staticSunTarget );
		packet->leases.AddMultipleToTail( view.localTargetCount, view.localTargets );
		for ( ITexture *target : packet->leases )
			if ( target )
				target->AddRef();
	}
	packet->view.localTargets = packet->leases.Count() > 2 ? packet->leases.Base() + 2 : nullptr;
	packet->view.lights = packet->lights.Base();
	packet->view.tileRanges = packet->ranges.Base();
	packet->view.tileIndices = packet->indices.Base();
	packet->view.tileSpecular = packet->tileSpecular.Base();
	m_Impl->Status( view.mapGeneration, view.viewGeneration, DX12_LIGHTING_STATUS_PENDING );
	Enqueue( packet );
}

void CLightingDX12::EndView()
{
	Enqueue( Packet( EndScope ) );
}

void CLightingDX12::RegisterStaticPropReceiver( uint64 renderableToken, const DX12StaticPropReceiver &receiver )
{
	if ( !renderableToken )
		return;
	Impl &s = *m_Impl;
	std::shared_ptr<Impl::RegisteredProp> record;
	if ( receiver.meshCount && receiver.meshCount <= 1024u * 1024u && receiver.meshes )
	{
		record = std::make_shared<Impl::RegisteredProp>();
		record->receiver = receiver;
		record->modelName = receiver.modelName ? receiver.modelName : "";
		record->receiver.modelName = record->modelName.c_str();
		record->meshes.assign( receiver.meshes, receiver.meshes + receiver.meshCount );
		record->receiver.meshes = record->meshes.data();
		record->proofs.resize( receiver.meshCount );
	}
	AUTO_LOCK( s.mutex );
	++s.propLookupRevision;
	auto old = s.registeredProps.find( renderableToken );
	if ( old != s.registeredProps.end() )
	{
		for ( const auto &mesh : old->second->meshes )
		{
			auto count = s.propMeshRegistrationCounts.find( mesh.meshToken );
			if ( count != s.propMeshRegistrationCounts.end() && !--count->second )
				s.propMeshRegistrationCounts.erase( count );
			const auto place = s.propPlaces.find( Impl::PropPlace( mesh.meshToken, old->second->receiver.modelToWorld ) );
			if ( place != s.propPlaces.end() && !--place->second.second )
				s.propPlaces.erase( place );
			StaticPropInstanceKeyDX12 key;
			if ( !StaticPropInstanceKeyForDrawDX12( mesh.meshToken, old->second->receiver.modelToWorld, key ) )
				continue;
			auto entry = s.propInstances.find( key );
			if ( entry == s.propInstances.end() )
				continue;
			auto &instances = entry->second;
			instances.erase( std::remove( instances.begin(), instances.end(), old->second ), instances.end() );
			if ( instances.empty() )
				s.propInstances.erase( entry );
		}
		s.registeredProps.erase( old );
	}
	if ( !record )
		return;
	s.registeredProps.emplace( renderableToken, record );
	for ( const auto &mesh : record->meshes )
	{
		++s.propMeshRegistrationCounts[mesh.meshToken];
		auto &place = s.propPlaces[Impl::PropPlace( mesh.meshToken, receiver.modelToWorld )];
		if ( !place.second++ )
			memcpy( place.first.data(), receiver.lightingOrigin, sizeof( receiver.lightingOrigin ) );
		StaticPropInstanceKeyDX12 key;
		if ( StaticPropInstanceKeyForDrawDX12( mesh.meshToken, receiver.modelToWorld, key ) )
			s.propInstances[key].push_back( record );
	}
}

void CLightingDX12::GetStaticPropVisibilityStats( uint32 generation, DX12StaticPropVisibilityStats &stats )
{
	stats = {};
	Impl &s = *m_Impl;
	AUTO_LOCK( s.mutex );
	if ( generation != s.activeMap.load() )
		return;
	stats.mapGeneration = generation;
	stats.registeredProps = uint32( s.registeredProps.size() );
	stats.mappedDraws = s.propMapped.load();
	stats.unmatchedDraws = s.propUnmatched.load();
	stats.movedDraws = s.propMoved.load();
	stats.ambiguousDraws = s.propAmbiguous.load();
	stats.topologyCacheBuilds = s.propCacheBuilds.load();
	uint64 memoDraws = 0;
	memcpy( stats.reasonCounts, s.propReasons.data(), sizeof( stats.reasonCounts ) );
	for ( size_t reason = 0; reason < s.propMemoReasons.size(); ++reason )
	{
		const uint64 count = s.propMemoReasons[reason].load( std::memory_order_relaxed );
		stats.reasonCounts[reason] += count;
		memoDraws += count;
	}
	stats.modelDraws = s.propModelDraws + memoDraws;
	stats.authoredModelDraws = s.propAuthoredModelDraws + s.propMemoAuthoredDraws.load( std::memory_order_relaxed );
	stats.registeredReceiverDraws = s.propRegisteredDraws + s.propMemoRegisteredDraws.load( std::memory_order_relaxed );
	stats.registeredReceiverFallbackDraws = s.propRegisteredFallbackDraws + s.propMemoFallbackDraws.load( std::memory_order_relaxed );
	stats.detailOverflowDraws = s.propDetailOverflow;
}

void CLightingDX12::RegisterModelMeshMetadata( const DX12ModelMeshMetadata &metadata )
{
	Impl &s = *m_Impl;
	AUTO_LOCK( s.mutex );
	if ( !metadata.meshToken )
	{
		if ( !metadata.modelName )
		{
			++s.propLookupRevision;
			s.modelMeshes.clear();
			s.ClearDetailRows();
		}
		return;
	}
	auto old = s.modelMeshes.find( metadata.meshToken );
	if ( metadata.modelName && old != s.modelMeshes.end() )
	{
		const auto &v = old->second->value;
		if ( v.modelChecksum == metadata.modelChecksum && v.bodyPart == metadata.bodyPart &&
		    v.subModel == metadata.subModel && v.lod == metadata.lod && v.studioMesh == metadata.studioMesh &&
		    v.stripGroup == metadata.stripGroup && v.staticPropModel == metadata.staticPropModel &&
		    old->second->modelName == metadata.modelName )
			return;
	}
	++s.propLookupRevision;
	for ( int row = s.propDetailKeys.FirstInorder(); row != s.propDetailKeys.InvalidIndex(); )
	{
		const int next = s.propDetailKeys.NextInorder( row );
		if ( s.propDetailKeys.Key( row )[0] == metadata.meshToken )
		{
			s.propDetails[row].metadata.reset();
			s.propDetailKeys.RemoveAt( row );
		}
		row = next;
	}
	if ( !metadata.modelName )
	{
		if ( old != s.modelMeshes.end() )
			s.modelMeshes.erase( old );
		return;
	}
	auto record = std::make_shared<Impl::ModelMetadata>();
	record->modelName = metadata.modelName;
	record->value = metadata;
	record->value.modelName = record->modelName.c_str();
	s.modelMeshes[metadata.meshToken] = std::move( record );
}

void CLightingDX12::GetStaticPropVisibilityDetails( uint32 generation, IDX12StaticPropVisibilityDetailsSink &sink )
{
	Impl &s = *m_Impl;
	std::vector<Impl::PropDetail> snapshot;
	{
		AUTO_LOCK( s.mutex );
		if ( generation != s.activeMap.load() )
			return;
		snapshot.reserve( s.propDetailKeys.Count() );
		FOR_EACH_MAP( s.propDetailKeys, i )
		snapshot.push_back( s.propDetails[i] );
	}
	// No backend lock crosses an arbitrary caller callback.
	for ( const auto &row : snapshot )
	{
		auto detail = row.value;
		detail.modelName = row.metadata ? row.metadata->modelName.c_str() : row.modelName.c_str();
		detail.materialName = row.materialName.c_str();
		sink.OnStaticPropVisibilityDetail( detail );
	}
}

void CLightingDX12::UnloadMap( uint32 generation )
{
	LightingPacketDX12 *packet = Packet( Unload );
	packet->map.mapGeneration = generation;
	Enqueue( packet );
}

void CLightingDX12::Execute( LightingPacketDX12 *packet )
{
	Impl &s = *m_Impl;
	if ( !s.device || !s.api || !s.device->CommandList() )
	{
		s.Fail( kPacketError, packet->operation == View ? packet->view.mapGeneration : packet->map.mapGeneration, packet->view.viewGeneration );
		return;
	}
	const uint64_t fence = s.device->NextFenceValue();
	if ( packet->operation == View )
	{
		// Profile on material-queue replay, not when the caller merely enqueues the view.
		s.device->BeginGpuReceiverView( packet->view.viewportWidth, packet->view.viewportHeight );
		s.currentReceiverPage.reset();
		Impl::ViewState *scope;
		if ( s.freeViews.Count() )
		{
			scope = s.freeViews.Tail();
			s.freeViews.RemoveMultipleFromTail( 1 );
			*scope = {};
		}
		else
			scope = new Impl::ViewState;
		scope->packet = packet;
		packet->AddRef();
		{
			AUTO_LOCK( s.mutex );
			scope->nullTable = s.mapNullTable;
			if ( packet->view.mapGeneration == s.activeMap )
				scope->modelMap = s.modelMap;
		}
		s.views.AddToTail( scope );
		const DX12LightingViewPacket &v = packet->view;
		const bool unshadowed = ( v.constants.cShadowView1[3] & DX12_SHADOW_VIEW_UNSHADOWED ) != 0;
		const bool deferred = ( v.constants.cShadowView1[3] & DX12_SHADOW_VIEW_DEFERRED ) != 0;
		scope->highresScope = s.highresMap;
		if ( scope->highresScope )
			s.device->Highres().BeginView( v.nativeMapGeneration, v.styles );
		const char *failure = scope->modelMap ? nullptr : kPacketError;
		if ( !packet->valid || !v.viewGeneration || v.mapGeneration != s.activeMap || v.viewportWidth <= 0 || v.viewportHeight <= 0 || v.constants.cShadowView0[0] != v.mapGeneration || v.constants.cShadowView0[1] != v.viewGeneration || v.constants.cShadowView1[2] != v.lightCount || v.constants.cShadowView0[2] > DX12_SHADOW_FILTER_PCSS || v.constants.cShadowView0[3] > DX12_SHADOW_DEBUG_PCSS_RADIUS || uint64_t( v.constants.cShadowView1[0] ) * v.constants.cShadowView1[1] != v.tileCount || v.constants.cShadowView1[0] != ( uint32( v.viewportWidth ) + 15 ) / 16 || v.constants.cShadowView1[1] != ( uint32( v.viewportHeight ) + 15 ) / 16 )
			failure = kPacketError;
		if ( !failure && ( v.highresRoute != uint32( s.highresMap ) || v.nativeMapGeneration != s.nativeMapGeneration ) )
			failure = kPacketError;
		if ( !failure && unshadowed && ( v.localTargetCount || v.cascadeAtlasTarget || v.staticSunTarget || ( v.constants.cShadowView1[3] & ( DX12_SHADOW_VIEW_CSM_VALID | DX12_SHADOW_VIEW_STATIC_SUN_VALID ) ) ) )
			failure = kPacketError;
		if ( !failure && ( ( v.constants.cShadowView1[3] & DX12_SHADOW_VIEW_CSM_VALID ) && !v.cascadeAtlasTarget || ( v.constants.cShadowView1[3] & DX12_SHADOW_VIEW_STATIC_SUN_VALID ) && !v.staticSunTarget ) )
			failure = SHADOWMAP_ERR_RESIDENCY;
		// The resident tail and the canonical light map reuse t1028; ordinary legacy packets may omit them.
		const uint32 residentOffset = v.constants.cSunIdentity[2], residentCount = v.constants.cSunIdentity[3];
		const bool residentTail = s.highresMap || residentOffset || residentCount || v.canonicalMapCount;
		uint32 csrIndexCount = v.tileIndexCount, residentOrdinal = 0;
		if ( !failure && residentTail )
		{
			// The canonical light map follows the tail.
			if ( residentOffset > v.tileIndexCount || residentCount > v.lightCount || v.canonicalMapCount > v.tileIndexCount - residentOffset ||
			    residentCount != v.tileIndexCount - residentOffset - v.canonicalMapCount )
				failure = kPacketError;
			else
				csrIndexCount = residentOffset;
		}
		const float *viewFloats = v.constants.cShadowViewport;
		for ( size_t i = 0; !failure && i < ( offsetof( DX12LightingViewConstantsV1, cCascadeRects ) - offsetof( DX12LightingViewConstantsV1, cShadowViewport ) ) / sizeof( float ); ++i )
			if ( !ShadowMap_IsFiniteFloat( viewFloats[i] ) )
				failure = kPacketError;
		const bool csmValid = ( v.constants.cShadowView1[3] & DX12_SHADOW_VIEW_CSM_VALID ) != 0;
		uint32 initializedCascades = 0;
		uint32 csmSlot = 0, csmExtent = 0;
		if ( !failure && ( csmValid || deferred ) )
		{
			for ( uint32 i = 0; !failure && i < DX12_SHADOW_CSM_CASCADES; ++i )
			{
				const uint32 *rect = v.constants.cCascadeRects[i];
				const float *depth = v.constants.cShadowDepthRecords[i];
				const bool emptyRect = ShadowValuesZero( rect, 4 );
				const bool emptyDepth = ShadowValuesZero( depth, 4 );
				const bool emptyMatrix = ShadowValuesZero( v.constants.cSunWorldToClip[i], 16 );
				// Wholly zero is an absent cascade: a deferred warm-up chart, or one no receiver of the view reaches.
				if ( emptyRect && emptyDepth && emptyMatrix )
					continue;
				if ( !csmSlot )
					csmSlot = rect[2];
				const uint32 atlas = csmSlot * 2;
				if ( !csmValid || !csmSlot || emptyMatrix || rect[2] != csmSlot || rect[3] ||
				    ( rect[0] != 0 && rect[0] != csmSlot ) || ( rect[1] != 0 && rect[1] != csmSlot ) ||
				    !RectFits( rect[0], rect[1], rect[2], rect[2], atlas, atlas ) ||
				    depth[1] <= depth[0] || depth[2] <= 0 || depth[3] < 0 || depth[3] > 1 )
					failure = kPacketError;
				else
				{
					++initializedCascades;
					csmExtent = MAX( csmExtent, MAX( rect[0], rect[1] ) + rect[2] );
				}
			}
			if ( !failure && csmValid && !initializedCascades )
				failure = kPacketError;
		}
		const bool staticSunValid = ( v.constants.cShadowView1[3] & DX12_SHADOW_VIEW_STATIC_SUN_VALID ) != 0;
		uint32 staticSize = 0;
		if ( !failure && ( staticSunValid || deferred ) )
		{
			const uint32 *rect = v.constants.cStaticSunRect;
			const float *depth = v.constants.cShadowDepthRecords[4];
			const bool emptyChart = ShadowValuesZero( rect, 4 ) && ShadowValuesZero( depth, 4 ) &&
			    ShadowValuesZero( v.constants.cStaticSunWorldToClip, 16 );
			if ( staticSunValid )
			{
				staticSize = rect[2];
				if ( emptyChart || ShadowValuesZero( v.constants.cStaticSunWorldToClip, 16 ) || rect[0] || rect[1] ||
				    !staticSize || rect[3] || depth[1] <= depth[0] || depth[2] <= 0 || depth[3] )
					failure = kPacketError;
			}
			else if ( !emptyChart )
				failure = kPacketError;
		}
		// Local faces are power-of-two squares aligned to their own size. The viewmodel's packet adds charts fitted to
		// it (r_shadowmap_viewmodel_resolution), so the size may differ per face and per page.
		for ( int i = 0; !failure && i < packet->leases.Count(); ++i )
		{
			ITexture *target = packet->leases[i];
			if ( !target )
				continue;
			const int width = target->GetActualWidth(), height = target->GetActualHeight();
			if ( i < 2 )
			{
				// The cascade atlas holds four csm squares, or one (a viewmodel self-shadow set renders cascade 0 only).
				const bool sizeValid = i == 0 ?
				    csmSlot && width == height && ( width == int( csmSlot ) || width == int( csmSlot * 2 ) ) && width >= int( csmExtent ) :
				    staticSize && width == int( staticSize ) && height == int( staticSize );
				if ( !sizeValid )
					failure = kPacketError;
			}
			// Local pages hold different slot sizes (shared charts, viewmodel charts), and a leased page may hold no face
			// of this packet; every face is checked against its own page below.
			else if ( width <= 0 || height <= 0 || width > DX12_SHADOW_LOCAL_PAGE_SIZE ||
			    height > DX12_SHADOW_LOCAL_PAGE_SIZE || ( width & ( width - 1 ) ) || ( height & ( height - 1 ) ) )
				failure = kPacketError;
		}
		for ( int i = 0; !failure && i < packet->lights.Count(); ++i )
		{
			const RuntimeShadowLightGpu &light = packet->lights[i];
			const bool lightUnshadowed = ( light.visibilityFlags & DX12_SHADOW_VISIBILITY_UNSHADOWED ) != 0;
			const bool bakedAvailable = ( light.visibilityFlags & DX12_SHADOW_VISIBILITY_BAKED_AVAILABLE ) != 0;
			// A point light is a six-face cube, except in the viewmodel's packet, where it may be one fitted chart.
			if ( light.type != DX12_SHADOW_LIGHT_POINT && light.type != DX12_SHADOW_LIGHT_SPOT || ( light.faceCount != 1 && light.faceCount != 6 ) || !ShadowMap_IsFiniteFloat( light.shadowNear ) || !ShadowMap_IsFiniteFloat( light.shadowFar ) || light.shadowNear <= 0 || light.shadowFar <= light.shadowNear )
			{
				failure = kPacketError;
				break;
			}
			if ( !ShadowMap_IsFiniteFloat( light.realtimeWeight ) || light.realtimeWeight < 0 || light.realtimeWeight > 1 ||
			    light.visibilityFlags & ~( DX12_SHADOW_VISIBILITY_BAKED_AVAILABLE | DX12_SHADOW_VISIBILITY_UNSHADOWED ) ||
			    light.reserved0 & ~( DX12_VOLUMETRIC_LIGHT_ENABLED | DX12_VOLUMETRIC_LIGHT_BEAM ) ||
			    ( ( light.reserved0 & DX12_VOLUMETRIC_LIGHT_BEAM ) &&
			        ( !( light.reserved0 & DX12_VOLUMETRIC_LIGHT_ENABLED ) || !bakedAvailable || light.type != DX12_SHADOW_LIGHT_SPOT ) ) ||
			    ( !bakedAvailable && light.bakedLightIndex && light.bakedLightIndex != 0xffffffffu ) ||
			    ( unshadowed && light.realtimeWeight != 0 && !lightUnshadowed ) )
			{
				failure = kPacketError;
				break;
			}
			const float *lightFloats = light.origin;
			for ( size_t f = 0; f < ( offsetof( RuntimeShadowLightGpu, faces ) - offsetof( RuntimeShadowLightGpu, origin ) ) / sizeof( float ); ++f )
				if ( !ShadowMap_IsFiniteFloat( lightFloats[f] ) )
					failure = kPacketError;
			if ( failure )
				break;
			if ( bakedAvailable )
			{
				const auto &selected = scope->modelMap->selected;
				if ( light.lightId >= uint32( selected.Count() ) || selected[light.lightId].type != light.type ||
				    light.bakedLightIndex >= uint32( selected.Count() ) ||
				    selected[light.bakedLightIndex].lightId != light.lightId ||
				    selected[light.bakedLightIndex].type != light.type )
				{
					failure = kPacketError;
					break;
				}
			}
			if ( residentTail && light.realtimeWeight > 0 )
			{
				if ( residentOrdinal >= residentCount || packet->indices[residentOffset + residentOrdinal] != uint32( i ) )
				{
					failure = kPacketError;
					break;
				}
				++residentOrdinal;
			}
			// The highres pixel kernel merges canonical face entries with the CSR.
			if ( s.highresMap && bakedAvailable && i && packet->lights[i - 1].bakedLightIndex >= light.bakedLightIndex )
			{
				failure = kPacketError;
				break;
			}
			const bool cold = ShadowValuesZero( &light.faces[0][0], DX12_SHADOW_MAX_FACES * 4 );
			if ( light.realtimeWeight == 0 || lightUnshadowed )
			{
				if ( !cold || !ShadowValuesZero( &light.worldToClip[0][0], DX12_SHADOW_MAX_FACES * 16 ) )
					failure = kPacketError;
				continue;
			}
			for ( uint32 face = 0; face < DX12_SHADOW_MAX_FACES; ++face )
			{
				const uint32 *rect = light.faces[face];
				if ( face >= light.faceCount )
				{
					if ( !ShadowValuesZero( rect, 4 ) || !ShadowValuesZero( light.worldToClip[face], 16 ) )
					{
						failure = kPacketError;
						break;
					}
					continue;
				}
				if ( rect[3] < 64 || rect[3] > DX12_SHADOW_LOCAL_PAGE_SIZE || ( rect[3] & ( rect[3] - 1 ) ) || rect[1] % rect[3] || rect[2] % rect[3] ||
				    ShadowValuesZero( light.worldToClip[face], 16 ) )
				{
					failure = kPacketError;
					break;
				}
				if ( rect[0] >= v.localTargetCount || !packet->leases[2 + rect[0]] )
				{
					failure = SHADOWMAP_ERR_RESIDENCY;
					break;
				}
				const ITexture *page = packet->leases[2 + rect[0]];
				if ( !RectFits( rect[1], rect[2], rect[3], rect[3], page->GetActualWidth(), page->GetActualHeight() ) )
				{
					failure = kPacketError;
					break;
				}
			}
		}
		if ( !failure && residentTail && residentOrdinal != residentCount )
			failure = kPacketError;
		// The canonical light map holds exactly the BAKED_AVAILABLE records, each at its manifest ordinal as index + 1:
		// the PBR kernel resolves style-overflow and receiver-entry light IDs through it without a search.
		if ( !failure && residentTail )
		{
			const uint32 *map = packet->indices.Base() + residentOffset + residentCount;
			uint32 baked = 0, mapped = 0;
			for ( int i = 0; i < packet->lights.Count(); ++i )
			{
				const RuntimeShadowLightGpu &light = packet->lights[i];
				if ( !( light.visibilityFlags & DX12_SHADOW_VISIBILITY_BAKED_AVAILABLE ) )
					continue;
				++baked;
				if ( light.bakedLightIndex >= v.canonicalMapCount || map[light.bakedLightIndex] != uint32( i ) + 1 )
				{
					failure = kPacketError;
					break;
				}
			}
			for ( uint32 i = 0; !failure && i < v.canonicalMapCount; ++i )
				mapped += map[i] != 0;
			if ( !failure && mapped != baked )
				failure = kPacketError;
		}
		uint32 previousFirst = ~0u, previousCount = ~0u;
		for ( uint32 i = 0; !failure && i < v.tileCount; ++i )
		{
			const uint32 first = packet->ranges[i * 2], count = packet->ranges[i * 2 + 1];
			if ( first > csrIndexCount || count > csrIndexCount - first )
			{
				failure = kPacketError;
				break;
			}
			// Shared rectangle-cell ranges often repeat across an entire row.
			// The immutable packet's same list needs its ascending proof only once;
			// bounds are still checked independently for every tile above.
			if ( s.highresMap && ( first != previousFirst || count != previousCount ) )
				for ( uint32 j = 1; j < count; ++j )
					if ( packet->indices[first + j - 1] >= packet->indices[first + j] )
					{
						failure = kPacketError;
						break;
					}
			previousFirst = first;
			previousCount = count;
		}
		// CSR and resident tail entries are view light indices; the canonical map (index + 1) was validated above.
		for ( uint32 i = 0, checked = v.tileIndexCount - ( residentTail ? v.canonicalMapCount : 0 ); !failure && i < checked; ++i )
			if ( packet->indices[i] >= v.lightCount )
				failure = kPacketError;
		if ( !failure )
		{
			packet->atlasViews.SetCount( packet->leases.Count() );
			for ( int i = 0; i < packet->leases.Count(); ++i )
			{
				auto &resolved = packet->atlasViews[i];
				ITexture *target = packet->leases[i];
				if ( target && !s.api->m_pMaterialHost->ResolveTextureView( target, {}, false, resolved ) )
				{
					failure = SHADOWMAP_ERR_RESIDENCY;
					break;
				}
			}
		}
		if ( failure )
		{
			s.FailView( failure, v.mapGeneration, v.viewGeneration );
			scope->neutralized = true;
		}
		else
		{
			s.BeginModelView( *scope );
			CPipelineCacheDX12::BindingInputDX12 input( s.api->m_Pipeline.NullShaderResourceView() );
			input.retireFence = fence;
			PrepareReceiverDraw( true, input, false );
		}
		Reclaim();
		return;
	}
	if ( packet->operation == EndScope )
	{
		s.currentReceiverPage.reset();
		if ( !s.views.Count() )
		{
			s.Fail( kPacketError );
			return;
		}
		Impl::ViewState *scope = s.views.Tail();
		const uint32 map = scope->packet->view.mapGeneration;
		const uint32 view = scope->packet->view.viewGeneration;
		if ( scope->highresScope )
			s.device->Highres().EndView();
		s.views.RemoveMultipleFromTail( 1 );
		scope->packet->Release();
		scope->packet = nullptr;
		scope->nullTable.Reset();
		scope->modelMap.reset();
		s.freeViews.AddToTail( scope );
		s.api->m_Pipeline.InvalidateGraphicsBindings();
		s.Status( map, view, DX12_LIGHTING_STATUS_READY );
		{
			AUTO_LOCK( s.mutex );
			const uint32_t status = s.statuses.Find( s.Key( map, view ) );
			s.statuses[status].completed = true;
		}
		s.device->EndGpuReceiverView();
		return;
	}
	if ( packet->operation == Unload )
	{
		s.api->ClearStudioCasters();
		const uint32 map = packet->map.mapGeneration;
		{
			AUTO_LOCK( s.mutex );
			s.currentReceiverPage.reset();
			const auto receiver = s.receiverMaps.find( map );
			if ( receiver != s.receiverMaps.end() )
			{
				receiver->second->retired = true;
				receiver->second->fence = MAX( receiver->second->fence, fence );
				receiver->second->draws.clear();
			}
			if ( s.activeMap == map )
			{
				s.propDraws.RemoveAll();
				s.pendingPropDraws.RemoveAll();
				++s.propDrawsEpoch;
				s.propTrianglePage = {};
				s.registeredProps.clear();
				s.propInstances.clear();
				s.propPlaces.clear();
				s.propMeshRegistrationCounts.clear();
				s.ClearPropDiagnostics();
				s.activeMap = 0;
				s.highresMap = false;
				s.nativeMapGeneration = 0;
				s.modelMap.reset();
				s.mapNullTable.Reset();
			}
			// Unconsumed EndView results outlive map GPU storage; delayed callers consume them via GetStatus.
		}
		Reclaim();
		return;
	}
}

bool CLightingDX12::PresentationBlocked()
{
	// Client rejection handles the enhanced route; never latch its errors into old Present.
	if ( m_Impl->device && m_Impl->device->Highres().EnhancedMap() )
		return false;
	const uint32 generation = ReceiverFeatureGeneration();
	const uint32 active = m_Impl->activeMap.load();
	return ( generation && m_Impl->Failed( generation ) ) || ( active && m_Impl->Failed( active ) );
}

void CLightingDX12::FailRecording( const char *error )
{
	m_Impl->Fail( error );
}

void CLightingDX12::GetSunVisibilityStats( uint32 generation, DX12LightingSunVisibilityStats &stats )
{
	AUTO_LOCK( m_Impl->mutex );
	const auto found = m_Impl->receiverStats.find( generation );
	stats = found == m_Impl->receiverStats.end() ? DX12LightingSunVisibilityStats{} : found->second;
}

void CLightingDX12::ForgetSunReceiverTexture( ShaderAPITextureHandle_t texture )
{
	Impl &s = *m_Impl;
	AUTO_LOCK( s.mutex );
	for ( auto &entry : s.receiverMaps )
	{
		auto &map = *entry.second;
		auto found = map.pages.find( texture );
		if ( found == map.pages.end() )
			continue;
		if ( s.currentReceiverPage == found->second )
			s.currentReceiverPage.reset();
		// Resources used by recorded commands already have pipeline fence leases.
		map.pages.erase( found );
		for ( auto i = map.draws.begin(); i != map.draws.end(); )
			if ( i->first[0] == uint64_t( texture ) )
				i = map.draws.erase( i );
			else
				++i;
		std::fill( map.mapped.begin(), map.mapped.end(), 0 );
		for ( const auto &page : map.pages )
			for ( const auto &p : page.second->placements )
				map.mapped[p.face] = 1;
		map.stats.mappedFaces = uint32( std::count( map.mapped.begin(), map.mapped.end(), 1 ) );
		map.stats.pages = uint32( map.pages.size() );
		s.receiverStats[entry.first] = map.stats;
	}
}

bool CLightingDX12::ResolveSunReceiverDraw( const SunReceiverDrawDX12 &draw, SunReceiverCoordinatesDX12 &coordinates )
{
	coordinates = {};
	Impl &s = *m_Impl;
	s.currentReceiverPage.reset(); // Ordinary/moved draws must never inherit a prior page.
	if ( !draw.pixelShader )
		return true;
	auto shader = s.carrierShaders.find( draw.pixelShader->identity );
	if ( shader == s.carrierShaders.end() )
	{
		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
		D3D12_SHADER_DESC desc{};
		const auto bytes = draw.pixelShader->Bytecode();
		if ( FAILED( ReflectShaderDX12( bytes.pShaderBytecode, bytes.BytecodeLength, &reflection ) ) || FAILED( reflection->GetDesc( &desc ) ) )
		{
			s.Fail( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
			return false;
		}
		bool carrier = false;
		for ( UINT i = 0; i < desc.BoundResources; ++i )
		{
			D3D12_SHADER_INPUT_BIND_DESC binding{};
			if ( FAILED( reflection->GetResourceBindingDesc( i, &binding ) ) )
			{
				s.Fail( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
				return false;
			}
			carrier = carrier || ( binding.Type == D3D_SIT_TEXTURE && binding.Space == DX12_LIGHTING_REGISTER_SPACE && binding.BindPoint == DX12_LIGHTING_T_SUN_VISIBILITY );
		}
		shader = s.carrierShaders.emplace( draw.pixelShader->identity, carrier ).first;
	}
	if ( !shader->second )
	{
		const bool expected = draw.pixelLogical && ( !V_strcmp( draw.pixelLogical, "lightmappedgeneric_shadowmap_ps51" ) || !V_strcmp( draw.pixelLogical, "worldtwotextureblend_shadowmap_ps51" ) || !V_strcmp( draw.pixelLogical, "lightmappedreflective_shadowmap_ps51" ) || !V_strcmp( draw.pixelLogical, "lightmappedgeneric_decal_shadowmap_ps51" ) );
		if ( expected )
		{
			s.Fail( SHADOWMAP_ERR_SHADER_UNAVAILABLE );
			return false;
		}
		return true;
	}
	const uint32 generation = s.views.Count() ? s.views.Tail()->packet->view.mapGeneration : s.activeMap.load();
	std::shared_ptr<ReceiverMapDX12> retainedMap;
	{
		AUTO_LOCK( s.mutex );
		const auto found = s.receiverMaps.find( generation );
		if ( found != s.receiverMaps.end() && !found->second->retired )
			retainedMap = found->second;
	}
	const char *diagnosticStage = "map";
	const auto reject = [&]()
	{
		if ( !retainedMap || !retainedMap->stats.unresolvedDraws )
			Warning( "Sun receiver diagnostic: stage=%s vs=%s ps=%s indices=%d first=%d\n",
			    diagnosticStage, draw.vertexLogical ? draw.vertexLogical : "-", draw.pixelLogical ? draw.pixelLogical : "-", draw.indexCount, draw.firstIndex );
		if ( retainedMap )
		{
			AUTO_LOCK( s.mutex );
			++retainedMap->stats.unresolvedDraws;
			s.receiverStats[generation] = retainedMap->stats;
		}
		s.Fail( SHADOWMAP_ERR_RECEIVER_MAPPING, generation );
		return false;
	};
	if ( !retainedMap )
		return generation ? reject() : true;
	auto &map = *retainedMap;
	if ( map.faces.empty() )
		return true; // Local-only conversion has no scalar carrier.
	diagnosticStage = "layout";
	// The reviewed logical mapping is explicit: reflective's page is s3, not s1.
	int sampler = -1;
	bool decal = s.api->m_ActiveSnapshot.polygonOffset == SHADER_POLYOFFSET_DECAL;
	if ( !draw.vertexLogical || !draw.pixelLogical )
		return reject();
	if ( !V_strcmp( draw.vertexLogical, "lightmappedgeneric_shadowmap_vs51" ) &&
	    ( !V_strcmp( draw.pixelLogical, "lightmappedgeneric_shadowmap_ps51" ) || !V_strcmp( draw.pixelLogical, "worldtwotextureblend_shadowmap_ps51" ) ) )
		sampler = 1;
	else if ( !V_strcmp( draw.vertexLogical, "lightmappedreflective_shadowmap_vs51" ) && !V_strcmp( draw.pixelLogical, "lightmappedreflective_shadowmap_ps51" ) )
		sampler = 3;
	else if ( !V_strcmp( draw.vertexLogical, "lightmappedgeneric_decal_shadowmap_vs51" ) && !V_strcmp( draw.pixelLogical, "lightmappedgeneric_decal_shadowmap_ps51" ) )
	{
		sampler = 1;
		decal = true;
	}
	if ( sampler == -1 )
		return reject();
	// The actual VS model rows, not a guessed mesh class or matrix-stack identity.
	// Submodels at identity are considered below by recorded BSP ownership.
	for ( int row = 0; row < 3; ++row )
		for ( int column = 0; column < 4; ++column )
			if ( s.api->m_VsFloat[VERTEX_SHADER_MODEL + row][column] != ( row == column ? 1.f : 0.f ) )
				return true;
	if ( !draw.layout || !draw.layout->valid || draw.firstIndex < 0 || draw.indexCount < 3 ||
	    ( draw.primitive != MATERIAL_TRIANGLES && draw.primitive != MATERIAL_TRIANGLE_STRIP ) ||
	    ( draw.primitive == MATERIAL_TRIANGLES && draw.indexCount % 3 ) )
		return reject();
	const VertexInputDX12 *position = nullptr, *uv = nullptr, *normal = nullptr;
	for ( uint32 i = 0; i < draw.layout->inputCount; ++i )
	{
		const auto &element = draw.layout->inputs[i];
		if ( !V_strcmp( element.semantic, "POSITION" ) && !element.semanticIndex )
			position = &element;
		if ( !V_strcmp( element.semantic, "TEXCOORD" ) && element.semanticIndex == 1 )
			uv = &element;
		if ( !V_strcmp( element.semantic, "NORMAL" ) && !element.semanticIndex )
			normal = &element;
	}
	if ( !position || !uv )
		return reject();
	diagnosticStage = "texture";
	const ShaderAPITextureHandle_t handle = s.api->m_BoundTextures[sampler];
	const auto *texture = s.api->FindTexture( handle );
	if ( !texture || texture->depth != 1 || texture->width <= 0 || texture->height <= 0 || texture->width > 16384 || texture->height > 16384 ||
	    ( texture->flags & ( TEXTURE_CREATE_CUBEMAP | TEXTURE_CREATE_DEPTHBUFFER ) ) )
		return reject();
	diagnosticStage = "streams";
	ReceiverDrawKeyDX12 key{};
	key[0] = uint64_t( handle );
	key[1] = draw.pixelShader->identity;
	key[2] = draw.primitive;
	key[3] = draw.firstIndex;
	key[4] = draw.indexCount;
	key[5] = draw.indices ? draw.indices->Identity() : 0;
	key[6] = draw.indices ? draw.indices->ContentVersion() : 0;
	key[7] = draw.indexOffset;
	key[8] = draw.indices ? draw.indices->IndexSize() : 0;
	key[39] = decal; // A footprint proof is not a base-surface geometry proof.
	size_t k = 9;
	for ( const auto *element : { position, uv, normal } )
	{
		if ( !element )
		{
			k += 10;
			continue;
		}
		if ( element->inputSlot >= ARRAYSIZE( draw.streams ) || !draw.streams[element->inputSlot].buffer )
			return reject();
		const auto &stream = draw.streams[element->inputSlot];
		key[k++] = stream.buffer->Identity();
		key[k++] = stream.buffer->ContentVersion();
		key[k++] = stream.byteOffset;
		key[k++] = stream.firstVertex;
		key[k++] = stream.vertexCount;
		key[k++] = stream.buffer->Stride();
		key[k++] = stream.repetitions;
		key[k++] = element->inputSlot;
		key[k++] = element->byteOffset;
		key[k++] = element->format;
	}
	const auto version = [&]( uint64_t identity, uint64_t content, bool index )
	{
		if ( !identity )
			return;
		auto found = map.bufferVersions.find( identity );
		if ( found == map.bufferVersions.end() )
		{
			map.bufferVersions.emplace( identity, content );
			return;
		}
		if ( found->second == content )
			return;
		found->second = content;
		for ( auto entry = map.draws.begin(); entry != map.draws.end(); )
		{
			bool obsolete = index ? entry->first[5] == identity :
			                        ( entry->first[9] == identity || entry->first[19] == identity || entry->first[29] == identity );
			if ( obsolete )
				entry = map.draws.erase( entry );
			else
				++entry;
		}
	};
	version( key[5], key[6], true );
	for ( size_t field : { size_t( 9 ), size_t( 19 ), size_t( 29 ) } )
		version( key[field], key[field + 1], false );
	auto cached = map.draws.find( key );
	if ( cached != map.draws.end() )
	{
		s.currentReceiverPage = cached->second.page;
		coordinates = cached->second.Coordinates();
		map.fence = s.device->NextFenceValue();
		return true;
	}
	std::vector<ReceiverPlacementDX12> pending;
	std::vector<ReceiverVertexDX12> vertices( draw.indexCount );
	std::vector<std::array<double, 3>> normals( normal ? draw.indexCount : 0 );
	diagnosticStage = "indices/elements";
	const uint32 indexSize = draw.indices ? draw.indices->IndexSize() : 0;
	if ( draw.indices && indexSize != 2 && indexSize != 4 )
		return reject();
	const auto indexBytes = draw.indices ? draw.indices->Data() : ByteSpanDX12<const unsigned char>{ nullptr, 0 };
	if ( draw.indices && ( draw.indexOffset > indexBytes.size() || uint64_t( draw.firstIndex ) + draw.indexCount > ( indexBytes.size() - draw.indexOffset ) / indexSize ) )
		return reject();
	const auto vertexIndex = [&]( int element )
	{
		uint32 index = uint32( draw.firstIndex ) + uint32( element );
		if ( draw.indices )
		{
			const auto *address = indexBytes.data() + draw.indexOffset + size_t( index ) * indexSize;
			if ( indexSize == 2 )
			{
				uint16 value;
				memcpy( &value, address, 2 );
				index = value;
			}
			else
				memcpy( &index, address, 4 );
		}
		return index;
	};
	for ( int i = 0; i < draw.indexCount; ++i )
	{
		const uint32 index = vertexIndex( i );
		if ( !ReceiverElement( draw, *position, index, vertices[i].position, 3 ) || !ReceiverElement( draw, *uv, index, vertices[i].uv, 2 ) ||
		    ( normal && !ReceiverElement( draw, *normal, index, normals[i].data(), 3 ) ) )
			return reject();
	}
	auto page = map.pages.find( handle );
	diagnosticStage = "decal";
	if ( decal )
	{
		if ( page == map.pages.end() )
			return reject();

		struct Remap
		{
			int first;
			std::array<std::array<float, 2>, 3> uv;
		};

		std::vector<Remap> remaps;
		std::vector<uint32> candidates;
		const int step = draw.primitive == MATERIAL_TRIANGLES ? 3 : 1;
		const auto degenerate = [&]( int first )
		{
			double cross[3];
			for ( int a = 0; a < 3; ++a )
				cross[a] = ( vertices[first + 1].position[( a + 1 ) % 3] - vertices[first].position[( a + 1 ) % 3] ) *
				        ( vertices[first + 2].position[( a + 2 ) % 3] - vertices[first].position[( a + 2 ) % 3] ) -
				    ( vertices[first + 2].position[( a + 1 ) % 3] - vertices[first].position[( a + 1 ) % 3] ) *
				        ( vertices[first + 1].position[( a + 2 ) % 3] - vertices[first].position[( a + 2 ) % 3] );
			return cross[0] == 0 && cross[1] == 0 && cross[2] == 0;
		};
		const auto ownerAt = [&]( const std::array<float, 2> &uv )
		{
			const float tx = float( texture->width ) * uv[0], ty = float( texture->height ) * uv[1];
			if ( !( tx >= 0 && tx < texture->width && ty >= 0 && ty < texture->height ) )
				return uint32( 0 );
			return page->second->pixels[size_t( int( ty ) ) * texture->width + int( tx )] >> 8;
		};
		for ( int first = 0; first + 2 < draw.indexCount; first += step )
		{
			if ( degenerate( first ) )
				continue;
			std::array<std::array<float, 2>, 3> selected;
			const int remapped = ReceiverDisplacementDecal( map, *page->second, &vertices[first], selected, candidates );
			if ( remapped < 0 )
			{
				diagnosticStage = "decal displacement";
				if ( !map.stats.unresolvedDraws )
					Warning( "Sun receiver displacement decal: triangle=%d p=(%.9g %.9g %.9g)\n",
					    first / step, vertices[first].position[0], vertices[first].position[1], vertices[first].position[2] );
				if ( !map.stats.unresolvedDraws )
				{
					for ( int v = 0; v < 3; ++v )
						for ( uint32 e = 0; e < draw.layout->inputCount; ++e )
						{
							const auto &element = draw.layout->inputs[e];
							if ( V_strcmp( element.semantic, "TEXCOORD" ) )
								continue;
							double value[4] = {};
							for ( int count = 4; count > 0; --count )
								if ( ReceiverElement( draw, element, vertexIndex( first + v ), value, count ) )
								{
									Warning( "Receiver semantic: corner=%d texcoord=%u format=%u count=%d value=(%.12g %.12g %.12g %.12g)\n",
									    v, element.semanticIndex, unsigned( element.format ), count, value[0], value[1], value[2], value[3] );
									break;
								}
						}
					for ( uint32 f : candidates )
						for ( const auto &vertex : map.referenceVertices[f] )
							if ( vertex.second.normalState == 1 )
								Warning( "Receiver normal dump: dface=%u p=(%.12g %.12g %.12g) n=(%.12g %.12g %.12g)\n",
								    map.faces[f].dfaceIndex, vertex.first[0], vertex.first[1], vertex.first[2],
								    vertex.second.normal[0], vertex.second.normal[1], vertex.second.normal[2] );
					for ( int v = 0; v < draw.indexCount; ++v )
						Warning( "Receiver batch dump: element=%d id=%u p=(%.12g %.12g %.12g) uv=(%.12g %.12g)\n",
						    v, vertexIndex( v ), vertices[v].position[0], vertices[v].position[1], vertices[v].position[2], vertices[v].uv[0], vertices[v].uv[1] );
				}
				return reject();
			}
			bool changed = false;
			uint32 owner = 0;
			for ( int corner = 0; corner < 3; ++corner )
			{
				const std::array<float, 2> original{ float( vertices[first + corner].uv[0] ), float( vertices[first + corner].uv[1] ) };
				if ( !remapped )
					selected[corner] = original;
				changed = changed || selected[corner] != original;
				const uint32 candidate = ownerAt( selected[corner] );
				if ( !candidate || ( owner && owner != candidate ) )
				{
					if ( !map.stats.unresolvedDraws )
						Warning( "Sun receiver decal ownership: triangle=%d corner=%d expected=%u actual=%u\n", first / step, corner, owner, candidate );
					return reject();
				}
				owner = candidate;
			}
			if ( changed )
				remaps.push_back( { first, selected } );
		}
		ReceiverDrawProofDX12 proof{ page->second, {} };
		if ( !remaps.empty() )
		{
			uint32 maximum = 0;
			for ( int i = 0; i < draw.indexCount; ++i )
				maximum = MAX( maximum, vertexIndex( i ) );
			if ( maximum >= UINT_MAX / sizeof( std::array<float, 2> ) )
				return reject();
			proof.coordinates.assign( size_t( maximum ) + 1, { -FLT_MAX, -FLT_MAX } );
			size_t next = 0;
			for ( int first = 0; first + 2 < draw.indexCount; first += step )
			{
				if ( degenerate( first ) )
					continue;
				const Remap *remap = next < remaps.size() && remaps[next].first == first ? &remaps[next++] : nullptr;
				uint32 owner = 0;
				for ( int corner = 0; corner < 3; ++corner )
				{
					const std::array<float, 2> expected = remap ? remap->uv[corner] :
					                                              std::array<float, 2>{ float( vertices[first + corner].uv[0] ), float( vertices[first + corner].uv[1] ) };
					auto &stored = proof.coordinates[vertexIndex( first + corner )];
					if ( stored[0] == -FLT_MAX )
						stored = expected;
					else if ( !ReceiverNear( texture->width * stored[0], texture->width * expected[0] ) ||
					    !ReceiverNear( texture->height * stored[1], texture->height * expected[1] ) )
						return reject();
					const uint32 candidate = ownerAt( stored );
					if ( !candidate || ( owner && owner != candidate ) )
						return reject();
					owner = candidate;
				}
			}
			// Degenerate primitives still fetch vertices, but do not constrain visible receivers.
			for ( int i = 0; i < draw.indexCount; ++i )
			{
				auto &stored = proof.coordinates[vertexIndex( i )];
				if ( stored[0] == -FLT_MAX )
					stored = { float( vertices[i].uv[0] ), float( vertices[i].uv[1] ) };
			}
		}
		s.currentReceiverPage = page->second;
		const auto saved = map.draws.emplace( key, std::move( proof ) );
		coordinates = saved.first->second.Coordinates();
		map.fence = s.device->NextFenceValue();
		return true;
	}
	bool world = false, submodel = false, normalsChanged = false;
	diagnosticStage = "geometry";
	const int step = draw.primitive == MATERIAL_TRIANGLES ? 3 : 1;
	for ( int first = 0; first + 2 < draw.indexCount; first += step )
	{
		int offsets[3]{ first, first + 1, first + 2 };
		if ( step == 1 && ( first & 1 ) )
			std::swap( offsets[0], offsets[1] );
		ReceiverVertexDX12 triangle[3]{ vertices[offsets[0]], vertices[offsets[1]], vertices[offsets[2]] };
		double cross[3];
		for ( int a = 0; a < 3; ++a )
			cross[a] = ( triangle[1].position[( a + 1 ) % 3] - triangle[0].position[( a + 1 ) % 3] ) * ( triangle[2].position[( a + 2 ) % 3] - triangle[0].position[( a + 2 ) % 3] ) -
			    ( triangle[1].position[( a + 2 ) % 3] - triangle[0].position[( a + 2 ) % 3] ) * ( triangle[2].position[( a + 1 ) % 3] - triangle[0].position[( a + 1 ) % 3] );
		if ( cross[0] == 0 && cross[1] == 0 && cross[2] == 0 )
			continue; // Strip/list degenerates have no receiver pixels.
		ReceiverBoxDX12 box;
		for ( const auto &v : triangle )
			for ( int a = 0; a < 3; ++a )
			{
				box.lo[a] = MIN( box.lo[a], v.position[a] );
				box.hi[a] = MAX( box.hi[a], v.position[a] );
			}
		std::vector<uint32> candidates;
		map.Candidates( 0, box, candidates );
		std::vector<ReceiverPlacementDX12> matches;
		for ( uint32 f : candidates )
		{
			const auto &face = map.faces[f];
			bool orientation = true;
			if ( normal && !( face.flags & SHADOWMAP_RECEIVER_DISPLACEMENT ) )
				for ( int p = 0; p < 3; ++p )
				{
					double dot = 0;
					for ( int a = 0; a < 3; ++a )
						dot += normals[offsets[p]][a] * face.plane[a];
					orientation = orientation && dot > 0;
				}
			if ( !orientation )
				continue;
			ReceiverPlacementDX12 match;
			bool unresolved = false;
			if ( ReceiverFit( map, f, triangle, texture->width, texture->height, match, unresolved ) )
				matches.push_back( match );
			if ( unresolved )
				return reject();
		}
		if ( matches.empty() )
		{
			if ( !map.stats.unresolvedDraws )
			{
				Warning( "Sun receiver diagnostic: no match candidates=%u page=%dx%d\n", uint32( candidates.size() ), texture->width, texture->height );
				for ( int p = 0; p < 3; ++p )
					Warning( "  vertex %d p=(%.9g %.9g %.9g) uv=(%.9g %.9g) n=(%.9g %.9g %.9g)\n", p,
					    triangle[p].position[0], triangle[p].position[1], triangle[p].position[2], triangle[p].uv[0], triangle[p].uv[1],
					    normal ? normals[offsets[p]][0] : 0, normal ? normals[offsets[p]][1] : 0, normal ? normals[offsets[p]][2] : 0 );
			}
			return reject();
		}
		bool thisWorld = false, thisSubmodel = false;
		for ( const auto &match : matches )
			( map.faces[match.face].modelIndex ? thisSubmodel : thisWorld ) = true;
		if ( thisWorld && thisSubmodel )
			return reject(); // Identity MODEL alone cannot identify coincident brush ownership.
		world = world || thisWorld;
		submodel = submodel || thisSubmodel;
		for ( size_t i = 1; i < matches.size(); ++i )
			if ( !ReceiverEquivalent( map, matches[0], matches[i] ) )
				return reject();
		for ( const auto &match : matches )
		{
			if ( normal && ( map.faces[match.face].flags & SHADOWMAP_RECEIVER_DISPLACEMENT ) )
				for ( int vertex = 0; vertex < 3; ++vertex )
				{
					auto &reference = map.referenceVertices[match.face].find( { float( triangle[vertex].position[0] ), float( triangle[vertex].position[1] ), float( triangle[vertex].position[2] ) } )->second;
					const std::array<float, 3> observed{ float( normals[offsets[vertex]][0] ), float( normals[offsets[vertex]][1] ), float( normals[offsets[vertex]][2] ) };
					if ( reference.normalState == 2 )
						continue;
					const double normalLengthSquared = double( observed[0] ) * observed[0] + double( observed[1] ) * observed[1] + double( observed[2] ) * observed[2];
					const bool bounded = normalLengthSquared <= 1 + 8.0 * FLT_EPSILON; // Average of unit source normals; bounds the lift radius.
					if ( !bounded || ( reference.normalState == 1 && reference.normal != observed ) )
					{
						reference.normalState = 2;
						normalsChanged = true;
					}
					else if ( reference.normalState == 0 )
					{
						reference.normal = observed;
						reference.normalState = 1;
						normalsChanged = true;
					}
				}
			bool present = false;
			for ( const auto &existing : pending )
				if ( existing.face == match.face )
				{
					if ( !ReceiverEquivalent( map, existing, match ) )
						return reject();
					present = true;
					break;
				}
			if ( !present )
				pending.push_back( match );
		}
	}
	if ( normalsChanged )
		for ( auto drawIt = map.draws.begin(); drawIt != map.draws.end(); )
			if ( drawIt->first[39] )
				drawIt = map.draws.erase( drawIt );
			else
				++drawIt;
	if ( !world && !submodel )
	{
		map.draws.emplace( key, ReceiverDrawProofDX12{} );
		return true;
	}
	if ( page == map.pages.end() )
	{
		auto newPage = std::make_shared<ReceiverPageDX12>();
		if ( !CreateReceiverPage( s.device->NativeDevice(), *newPage, texture->width, texture->height, 0 ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		page = map.pages.emplace( handle, newPage ).first;
	}
	auto &companion = *page->second;
	diagnosticStage = "placement";
	if ( companion.width != texture->width || companion.height != texture->height )
		return reject();
	// Each owner must remain one rectangle for allocation-clamped filtering.
	// Identical full fields at identical bounds may share the existing owner.
	const auto compatible = [&]( const ReceiverPlacementDX12 &a, const ReceiverPlacementDX12 &b )
	{
		const bool overlap = a.left < b.left + b.width && b.left < a.left + a.width &&
		    a.top < b.top + b.height && b.top < a.top + a.height;
		return ( a.face != b.face && !overlap ) || ReceiverEquivalent( map, a, b );
	};
	for ( const auto &p : pending )
	{
		for ( const auto &existing : companion.placements )
			if ( !compatible( p, existing ) )
				return reject();
		for ( const auto &other : pending )
			if ( !compatible( p, other ) )
				return reject();
	}
	if ( !companion.initialized )
	{
		if ( !UploadReceiverRect( *s.device, s.api->m_Pipeline, companion, 0, 0, companion.width, companion.height ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		companion.initialized = true;
	}
	for ( const auto &p : pending )
	{
		bool present = false;
		for ( const auto &existing : companion.placements )
			if ( existing.face == p.face )
			{
				present = true;
				break;
			}
		if ( present )
			continue;
		const bool covered = ( companion.pixels[size_t( p.top ) * companion.width + p.left] >> 8 ) != 0;
		if ( covered )
		{
			companion.placementByFace.emplace( p.face, companion.placements.size() );
			companion.placements.push_back( p );
			map.mapped[p.face] = 1;
			continue;
		}
		for ( int y = p.top; y < p.top + p.height; ++y )
			for ( int x = p.left; x < p.left + p.width; ++x )
			{
				const size_t pixel = size_t( y ) * companion.width + x;
				companion.pixels[pixel] = ( ( p.face + 1 ) << 8 ) | ReceiverField( map, p, x, y );
			}
		if ( !UploadReceiverRect( *s.device, s.api->m_Pipeline, companion, p.left, p.top, p.width, p.height ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		companion.placementByFace.emplace( p.face, companion.placements.size() );
		companion.placements.push_back( p );
		map.mapped[p.face] = 1;
	}
	// Keep proven white brush coverage for decals, but base brush draws stay
	// runtime-only. A mixed world/brush batch samples the per-texel fields.
	s.currentReceiverPage = world ? page->second : std::shared_ptr<ReceiverPageDX12>();
	map.draws.emplace( key, ReceiverDrawProofDX12{ s.currentReceiverPage, {} } );
	map.fence = s.device->NextFenceValue();
	{
		AUTO_LOCK( s.mutex );
		map.stats.mappedFaces = uint32( std::count( map.mapped.begin(), map.mapped.end(), 1 ) );
		map.stats.pages = uint32( map.pages.size() );
		s.receiverStats[generation] = map.stats;
	}
	return true;
}

bool CLightingDX12::PrepareStaticPropDraw( uint64 meshToken, const SunReceiverDrawDX12 &draw,
    const float modelToWorld[12], CPipelineCacheDX12::BindingInputDX12 &input )
{
	Impl &s = *m_Impl;
	if ( !input.lightingAbi || !s.Scope() || !s.Scope()->receiverVisibility )
		return true; // PrepareReceiverDraw installed disabled constants and a legal SRV.
	const bool memoize = meshToken && !input.geometryStage && draw.layout && draw.indices &&
	    !r_shadowmap_prop_details.GetBool();
	Impl::PropDrawMemo *memo = memoize ? &Impl::PropDrawMemoSlot( s.propDrawMemos, meshToken, draw.firstIndex, modelToWorld ) : nullptr;
	Impl::PropMeshMemo *meshMemo = memoize ? &s.propMeshMemos[Mix64HashFunctor()( meshToken ) % s.propMeshMemos.size()] : nullptr;
	if ( meshMemo && meshMemo->reason && meshMemo->meshToken == meshToken && meshMemo->lookupRevision == s.propLookupRevision.load( std::memory_order_relaxed ) &&
	    meshMemo->map == s.activeMap.load( std::memory_order_relaxed ) )
	{
		bool finite = true;
		for ( int i = 0; i < 12; ++i )
			finite = finite && std::isfinite( modelToWorld[i] );
		++( finite ? s.propUnmatched : s.propMoved );
		Impl::Bump( s.propMemoReasons[meshMemo->reason] );
		if ( meshMemo->authored )
			Impl::Bump( s.propMemoAuthoredDraws );
		return true;
	}
	if ( memo && memo->meshToken == meshToken && memo->lookupRevision == s.propLookupRevision.load( std::memory_order_relaxed ) &&
	    memo->map == s.activeMap.load( std::memory_order_relaxed ) && !memcmp( memo->pose, modelToWorld, sizeof( memo->pose ) ) )
	{
		if ( memo->negative )
		{
			++( memo->counter == 1 ? s.propMoved : memo->counter == 2 ? s.propUnmatched :
			                                                            s.propAmbiguous );
			s.CountMemoDraw( *memo, memo->reason );
			return true;
		}
		if ( memo->proof && memo->drawsEpoch == s.propDrawsEpoch &&
		    memo->firstIndex == uint32( draw.firstIndex ) && memo->indexCount == uint32( draw.indexCount ) && memo->primitive == uint32( draw.primitive ) &&
		    memo->indexOffset == draw.indexOffset && memo->indexIdentity == draw.indices->Identity() && memo->indexVersion == draw.indices->ContentVersion() &&
		    memo->positionInput < draw.layout->inputCount )
		{
			const VertexInputDX12 &element = draw.layout->inputs[memo->positionInput];
			const auto &stream = draw.streams[memo->positionSlot];
			if ( element.semantic == memo->positionSemantic && !element.semanticIndex && element.inputSlot == memo->positionSlot &&
			    element.byteOffset == memo->positionOffset && uint32( element.format ) == memo->positionFormat && stream.buffer &&
			    stream.buffer->Identity() == memo->vertexIdentity && stream.buffer->ContentVersion() == memo->vertexVersion &&
			    stream.byteOffset == memo->byteOffset && stream.firstVertex == memo->firstVertex && stream.vertexCount == memo->vertexCount &&
			    stream.repetitions == 1 )
			{
				if ( !s.EmitPropDraw( *memo->proof, memo->directory, modelToWorld, input ) )
					return false;
				s.CountMemoDraw( *memo, DX12_PROP_VISIBILITY_MAPPED );
				return true;
			}
		}
	}
	const VertexInputDX12 *position = nullptr;
	if ( draw.layout )
		for ( uint32 i = 0; i < draw.layout->inputCount; ++i )
			if ( !V_strcmp( draw.layout->inputs[i].semantic, "POSITION" ) && !draw.layout->inputs[i].semanticIndex )
				position = &draw.layout->inputs[i];
	uint32 flags = draw.diagnosticFlags;
	if ( position && position->inputSlot < ARRAYSIZE( draw.streams ) && draw.streams[position->inputSlot].buffer )
	{
		flags |= DX12_PROP_DRAW_POSITION_STREAM_KNOWN;
		if ( draw.streams[position->inputSlot].buffer->IsDynamic() )
			flags |= DX12_PROP_DRAW_DYNAMIC_POSITION_STREAM;
	}
	std::shared_ptr<Impl::ModelMetadata> metadata;
	std::shared_ptr<Impl::RegisteredProp> record;
	StaticPropInstanceKeyDX12 instanceKey;
	const bool validKey = StaticPropInstanceKeyForDrawDX12( meshToken, modelToWorld, instanceKey );
	bool meshRegistered = false, ambiguous = false;
	{
		AUTO_LOCK( s.mutex );
		// Handles alone do not identify an instance: only a fully matching
		// canonical pose may reuse a registry lookup.
		Impl::PropLookup *hit = nullptr;
		if ( validKey )
		{
			const uint64 mix = ( meshToken >> 3 ) ^ ( instanceKey[2] * 31u ) ^ ( instanceKey[4] * 131u ) ^ instanceKey[6];
			hit = &s.propLookups[Mix32HashFunctor()( uint32( mix ) ^ uint32( mix >> 32 ) ) % s.propLookups.size()];
		}
		if ( hit && hit->revision == s.propLookupRevision && hit->key == instanceKey )
		{
			record = hit->record;
			metadata = hit->metadata;
			meshRegistered = hit->registered;
			ambiguous = hit->ambiguous;
		}
		else
		{
			const auto model = s.modelMeshes.find( meshToken );
			if ( model != s.modelMeshes.end() )
				metadata = model->second;
			meshRegistered = s.propMeshRegistrationCounts.find( meshToken ) != s.propMeshRegistrationCounts.end();
			if ( hit )
			{
				if ( meshRegistered )
				{
					const auto entry = s.propInstances.find( instanceKey );
					if ( entry != s.propInstances.end() )
					{
						record = UniqueStaticPropInstanceDX12( entry->second );
						ambiguous = !record;
					}
				}
				*hit = { s.propLookupRevision, instanceKey, metadata, record, meshRegistered, ambiguous };
			}
		}
	}
	const DX12StaticPropReceiver *receiver = record ? &record->receiver : nullptr;
	const auto finish = [&]( DX12StaticPropVisibilityReason reason, bool accepted = true )
	{
		s.RecordPropDraw( meshToken, draw, metadata, receiver, position, flags, reason );
		if ( memo && accepted && ( reason == DX12_PROP_VISIBILITY_AMBIGUOUS || reason == DX12_PROP_VISIBILITY_UNKNOWN_MODEL || reason == DX12_PROP_VISIBILITY_NON_STATIC_MODEL || reason == DX12_PROP_VISIBILITY_POSE_MISMATCH || reason == DX12_PROP_VISIBILITY_STATIC_MESH_UNREGISTERED ) )
		{
			*memo = {};
			memo->meshToken = meshToken;
			memo->lookupRevision = s.propLookupRevision.load( std::memory_order_relaxed );
			memo->map = s.activeMap.load();
			memcpy( memo->pose, modelToWorld, sizeof( memo->pose ) );
			memo->negative = true;
			memo->reason = uint8( reason );
			memo->counter = reason == DX12_PROP_VISIBILITY_AMBIGUOUS ? 3 : ( reason == DX12_PROP_VISIBILITY_POSE_MISMATCH || !validKey || meshRegistered ) ? 1 :
			                                                                                                                                                 2;
			memo->authored = metadata && metadata->value.staticPropModel;
			memo->registered = receiver != nullptr;
		}
		if ( meshMemo && accepted && !receiver && !meshRegistered &&
		    ( reason == DX12_PROP_VISIBILITY_UNKNOWN_MODEL || reason == DX12_PROP_VISIBILITY_NON_STATIC_MODEL ) )
			*meshMemo = { meshToken, s.propLookupRevision.load( std::memory_order_relaxed ), s.activeMap.load(), uint8( reason ), metadata && metadata->value.staticPropModel };
		return accepted;
	};
	if ( !meshToken )
		return finish( DX12_PROP_VISIBILITY_MISSING_MESH_TOKEN );
	if ( input.geometryStage )
		return finish( DX12_PROP_VISIBILITY_GEOMETRY_STAGE );
	uint32 directory[4]{}, meshIndex = 0;
	{
		if ( ambiguous )
		{
			++s.propAmbiguous;
			return finish( DX12_PROP_VISIBILITY_AMBIGUOUS );
		}
		if ( !record )
		{
			if ( !validKey || meshRegistered )
				++s.propMoved;
			else
				++s.propUnmatched;
			if ( !metadata )
				return finish( DX12_PROP_VISIBILITY_UNKNOWN_MODEL );
			if ( !metadata->value.staticPropModel )
				return finish( DX12_PROP_VISIBILITY_NON_STATIC_MODEL );
			// An authored model at an unregistered pose may be a dynamic instance.
			// It is never counted as a proven static-receiver failure.
			return finish( !validKey || meshRegistered ? DX12_PROP_VISIBILITY_POSE_MISMATCH : DX12_PROP_VISIBILITY_STATIC_MESH_UNREGISTERED );
		}
		if ( !StaticPropPoseMatchesDX12( record->receiver, modelToWorld ) )
		{
			++s.propMoved;
			return finish( DX12_PROP_VISIBILITY_POSE_MISMATCH );
		}
		size_t identity = 0;
		while ( identity < record->meshes.size() && record->meshes[identity].meshToken != meshToken )
			++identity;
		if ( identity == record->meshes.size() )
		{
			++s.propUnmatched;
			return finish( DX12_PROP_VISIBILITY_IDENTITY_PROOF );
		}
		auto &proof = record->proofs[identity];
		if ( proof.generation != s.activeMap.load() )
		{
			proof.valid = s.device->Highres().ResolveStaticPropMesh( record->receiver, meshToken, proof.directory, proof.index );
			proof.generation = s.activeMap.load();
		}
		if ( !proof.valid )
		{
			++s.propUnmatched;
			return finish( DX12_PROP_VISIBILITY_IDENTITY_PROOF, !s.device->Highres().Rejected() );
		}
		memcpy( directory, proof.directory, sizeof( directory ) );
		meshIndex = proof.index;
	}
	if ( !draw.indices || ( draw.primitive != MATERIAL_TRIANGLES && draw.primitive != MATERIAL_TRIANGLE_STRIP ) ||
	    draw.firstIndex < 0 || draw.indexCount < 3 )
	{
		++s.propUnmatched;
		return finish( DX12_PROP_VISIBILITY_UNSUPPORTED_TOPOLOGY );
	}
	if ( !position || position->inputSlot >= ARRAYSIZE( draw.streams ) ||
	    ( position->format != DXGI_FORMAT_R32G32B32_FLOAT && position->format != DXGI_FORMAT_R32G32B32A32_FLOAT ) )
	{
		++s.propUnmatched;
		return finish( DX12_PROP_VISIBILITY_POSITION_LAYOUT );
	}
	const auto &stream = draw.streams[position->inputSlot];
	if ( !stream.buffer )
	{
		++s.propUnmatched;
		return finish( DX12_PROP_VISIBILITY_MISSING_POSITION_STREAM );
	}
	if ( stream.repetitions != 1 )
	{
		++s.propUnmatched;
		return finish( DX12_PROP_VISIBILITY_INSTANCED_POSITION_STREAM );
	}
	if ( stream.buffer->IsDynamic() )
	{
		++s.propUnmatched;
		return finish( DX12_PROP_VISIBILITY_DYNAMIC_POSITION_STREAM );
	}
	const auto &vertices = *stream.buffer;
	const auto &indices = *draw.indices;
	Impl::PropDrawKey key{ { s.activeMap.load(), meshIndex, meshToken, vertices.Identity(), vertices.ContentVersion(),
	    indices.Identity(), indices.ContentVersion(), stream.byteOffset, stream.firstVertex, stream.vertexCount,
	    vertices.Stride(), position->byteOffset, uint64( position->format ), draw.indexOffset, uint64( draw.firstIndex ),
	    uint64( draw.indexCount ), uint64( draw.primitive ), indices.IndexSize(), position->inputSlot, directory[2] } };
	Impl::PropDraw firstUse;
	const int cached = s.propDraws.Find( key );
	const int pending = cached == s.propDraws.InvalidIndex() ? s.pendingPropDraws.Find( key ) :
	                                                           s.pendingPropDraws.InvalidIndex();
	auto *proof = cached != s.propDraws.InvalidIndex() ? &s.propDraws[cached] :
	    pending != s.pendingPropDraws.InvalidIndex()   ? &s.pendingPropDraws[pending] :
	                                                     &firstUse;
	if ( proof == &firstUse )
	{
		const auto vb = vertices.Data(), ib = indices.Data();
		StaticPropTopologyDX12 topology;
		topology.vertices = vb.data();
		topology.vertexBytes = size_t( vertices.WrittenCount() ) * vertices.Stride();
		topology.indices = ib.data();
		topology.indexBytes = size_t( indices.WrittenCount() ) * indices.IndexSize();
		topology.vertexOffset = stream.byteOffset;
		topology.positionOffset = position->byteOffset;
		topology.stride = vertices.Stride();
		topology.vertexCount = stream.vertexCount;
		topology.firstVertex = stream.firstVertex;
		topology.indexOffset = draw.indexOffset;
		topology.indexSize = indices.IndexSize();
		topology.firstIndex = uint32( draw.firstIndex );
		topology.indexCount = uint32( draw.indexCount );
		topology.strip = draw.primitive == MATERIAL_TRIANGLE_STRIP;
		// First use reads the same immutable triangles from the fence-owned upload. Promote the batch once
		// before submission; there is no temporary CPU vector or default-heap resource creation on a draw.
		proof->count = StaticPropTriangleCountDX12( topology );
		if ( !proof->count )
		{
			++s.propUnmatched;
			return finish( DX12_PROP_VISIBILITY_TOPOLOGY_PROOF );
		}
		DescriptorSliceDX12 descriptors;
		UploadSliceDX12 upload;
		const auto fence = s.device->NextFenceValue();
		if ( !s.api->m_Pipeline.ReserveWorkerSlices( 0, size_t( proof->count ) * sizeof( DX12StaticPropTriangleGpu ),
		         fence, descriptors, upload ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return finish( DX12_PROP_VISIBILITY_RESIDENCY_FAILURE, false );
		}
		if ( !BuildStaticPropTrianglesDX12( topology, directory[2], meshIndex,
		         reinterpret_cast<DX12StaticPropTriangleGpu *>( upload.mapped ), proof->count ) )
		{
			++s.propUnmatched;
			return finish( DX12_PROP_VISIBILITY_TOPOLOGY_PROOF );
		}
		if ( !s.device->Highres().GetStaticPropDirect( meshIndex, proof->direct ) )
			return finish( DX12_PROP_VISIBILITY_DIRECT_METADATA, false );
		proof->triangles = upload.resource;
		proof->triangleAddress = upload.gpu;
		proof->retainedFence = fence;
		if ( s.pendingPropDraws.Count() < s.pendingCapacity )
			proof = &s.pendingPropDraws[s.pendingPropDraws.Insert( key, firstUse )];
		else
			++s.pendingOverflow;
		++s.propCacheBuilds;
	}
	if ( !s.EmitPropDraw( *proof, directory, modelToWorld, input ) )
		return finish( DX12_PROP_VISIBILITY_RESIDENCY_FAILURE, false );
	if ( memo && record && proof != &firstUse )
	{
		*memo = {};
		memo->meshToken = meshToken;
		memo->lookupRevision = s.propLookupRevision.load( std::memory_order_relaxed );
		memo->drawsEpoch = s.propDrawsEpoch;
		memo->vertexIdentity = vertices.Identity();
		memo->vertexVersion = vertices.ContentVersion();
		memo->indexIdentity = indices.Identity();
		memo->indexVersion = indices.ContentVersion();
		memo->indexOffset = draw.indexOffset;
		memo->map = s.activeMap.load();
		memo->firstIndex = uint32( draw.firstIndex );
		memo->indexCount = uint32( draw.indexCount );
		memo->primitive = uint32( draw.primitive );
		memo->byteOffset = stream.byteOffset;
		memo->firstVertex = stream.firstVertex;
		memo->vertexCount = stream.vertexCount;
		memo->positionInput = uint32( position - draw.layout->inputs );
		memo->positionSlot = position->inputSlot;
		memo->positionOffset = position->byteOffset;
		memo->positionFormat = uint32( position->format );
		memo->positionSemantic = position->semantic;
		memcpy( memo->pose, modelToWorld, sizeof( memo->pose ) );
		memo->proof = proof;
		memo->directory[0] = directory[0];
		memo->directory[1] = directory[1];
		memo->authored = metadata && metadata->value.staticPropModel;
	}
	return finish( DX12_PROP_VISIBILITY_MAPPED );
}

// Promote exactly the newly encountered proofs, sharing one append-only GPU page and one transition pair.
// All draws before this point still read their fence-owned upload slices.
void CLightingDX12::FinishPropAdmissions()
{
	auto &s = *m_Impl;
	auto &pending = s.pendingPropDraws;
	if ( !pending.Count() )
		return;
	++s.propDrawsEpoch;
	size_t bytes = 0;
	FOR_EACH_MAP_FAST( pending, i )
	bytes += size_t( pending[i].count ) * sizeof( DX12StaticPropTriangleGpu );
	auto &page = s.propTrianglePage;
	auto *list = s.device->CommandList();
	auto state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	if ( !page.resource || bytes > page.resource->GetDesc().Width - page.used )
	{
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = MAX( size_t( 1024 * 1024 ), bytes );
		desc.Height = desc.SampleDesc.Count = 1;
		desc.DepthOrArraySize = desc.MipLevels = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		page = {};
		state = D3D12_RESOURCE_STATE_COPY_DEST;
		if ( FAILED( CreateCommittedResourceDX12( s.device->NativeDevice(), &heap, D3D12_HEAP_FLAG_NONE,
		         &desc, state, nullptr, IID_PPV_ARGS( &page.resource ), "other", "static prop triangles" ) ) )
		{
			pending.RemoveAll();
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return;
		}
	}
	Transition( list, page.resource.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST );
	s.propDraws.EnsureCapacity( SmallestPowerOfTwoGreaterOrEqual( s.propDraws.Count() + pending.Count() ) );
	FOR_EACH_MAP_FAST( pending, i )
	{
		const auto &key = pending.Key( i );
		for ( int old = s.propDraws.FirstInorder(); old != s.propDraws.InvalidIndex(); )
		{
			const int next = s.propDraws.NextInorder( old );
			const auto &prior = s.propDraws.Key( old );
			if ( ( prior[3] == key[3] && prior[4] != key[4] ) || ( prior[5] == key[5] && prior[6] != key[6] ) )
				s.propDraws.RemoveAt( old );
			old = next;
		}
		auto &proof = pending[i];
		const size_t size = size_t( proof.count ) * sizeof( DX12StaticPropTriangleGpu );
		list->CopyBufferRegion( page.resource.Get(), page.used, proof.triangles.Get(),
		    proof.triangleAddress - proof.triangles->GetGPUVirtualAddress(), size );
		proof.triangles = page.resource;
		proof.triangleAddress = page.resource->GetGPUVirtualAddress() + page.used;
		page.used += size;
		s.propDraws.Insert( key, proof );
	}
	Transition( list, page.resource.Get(), state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
	s.api->m_Pipeline.RetainExternalResource( page.resource.Get(), s.device->NextFenceValue() );
	pending.RemoveAll();
	if ( s.pendingOverflow )
	{
		s.pendingCapacity += s.pendingOverflow;
		s.pendingOverflow = 0;
		pending.EnsureCapacity( s.pendingCapacity );
	}
}

// The engine sets a lighting origin only for the models it lights itself. A static prop with baked vertex lighting is
// drawn with whatever origin the previous model left, which the model light rows and the cubemap selection would
// then be taken at. The client registered the origin the engine computed for each prop.
bool CLightingDX12::StaticPropLightingOrigin( uint64 meshToken, const float modelToWorld[12], Vector &origin )
{
	if ( !r_dx12_prop_lighting_origin.GetBool() )
		return false;
	Impl &s = *m_Impl;
	const uint64 revision = s.propLookupRevision.load( std::memory_order_relaxed );
	const uint32 map = s.activeMap.load( std::memory_order_relaxed );
	uint32 bits[3];
	memcpy( &bits[0], &modelToWorld[3], 4 );
	memcpy( &bits[1], &modelToWorld[7], 4 );
	memcpy( &bits[2], &modelToWorld[11], 4 );
	Impl::PropOriginMemo &memo = s.propOriginMemos[Mix32HashFunctor()( uint32( meshToken >> 4 ) ^ bits[0] ^ bits[1] * 31u ^ bits[2] * 131u ) % s.propOriginMemos.size()];
	if ( memo.meshToken != meshToken || memo.lookupRevision != revision || memo.map != map || memcmp( memo.pose, modelToWorld, sizeof( memo.pose ) ) )
	{
		memo.meshToken = meshToken;
		memo.lookupRevision = revision;
		memo.map = map;
		memo.found = false;
		memcpy( memo.pose, modelToWorld, sizeof( memo.pose ) );
		AUTO_LOCK( s.mutex );
		const auto place = s.propPlaces.find( Impl::PropPlace( meshToken, modelToWorld ) );
		if ( place != s.propPlaces.end() )
		{
			memcpy( memo.origin, place->second.first.data(), sizeof( memo.origin ) );
			memo.found = true;
		}
	}
	if ( memo.found )
		origin.Init( memo.origin[0], memo.origin[1], memo.origin[2] );
	return memo.found;
}

// Space-2 tables, view constants and structured buffers of one view state, rebuilt per recording fence / heap
// generation. receiverVisibility adds the highres receiver-visibility descriptors, which exist only inside that
// view's highres scope; the volume draw passes false (its state may be drawn after the scope ended).
bool CLightingDX12::PrepareViewTables( LightingViewStateDX12 &scope, bool receiverVisibility, bool cheapAuxiliary, CPipelineCacheDX12::BindingInputDX12 &input )
{
	Impl &s = *m_Impl;
	const DX12LightingViewPacket &view = scope.packet->view;
	CPipelineCacheDX12 &pipeline = s.api->m_Pipeline;
	const uint64_t fence = s.device->NextFenceValue();
	if ( !pipeline.ReserveResourceDescriptors( DX12_LIGHTING_RESOURCE_TABLE_COUNT + 1 + 8 + DX12_PBR_TABLE_COUNT + DX12_PROBE_TABLE_COUNT + DX12_SCREENSPACE_TABLE_COUNT + 32 + 16, fence ) )
	{
		s.Fail( SHADOWMAP_ERR_RESIDENCY );
		return false;
	}
	const uint64_t heapGeneration = pipeline.ResourceHeapGeneration();
	ID3D12Device *device = s.device->NativeDevice();
	if ( !s.neutralPropTriangles )
	{
		const DX12StaticPropTriangleGpu zero{};
		if ( !StaticPropTriangleBuffer( s.device, pipeline, &zero, sizeof( zero ), nullptr, s.neutralPropTriangles, s.neutralPropAddress ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
	}
	if ( s.neutralPropFence != fence )
	{
		DX12StaticPropDrawConstants disabled{};
		disabled.direct[0] = hlight::kMissing;
		if ( !pipeline.UploadTransient( &disabled, sizeof( disabled ), 256, 256, fence, s.neutralPropConstants ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		pipeline.RetainExternalResource( s.neutralPropTriangles.Get(), fence );
		s.neutralPropFence = fence;
	}
	input.propDrawConstants = s.neutralPropConstants;
	input.propTriangles = s.neutralPropAddress;
	const UINT stride = device->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	const uint32 counts[4] = { view.lightCount, view.tileCount, view.tileIndexCount, view.tileCount };
	const uint32 sizes[4] = { sizeof( RuntimeShadowLightGpu ), 8, 4, 16 };
	const bool bindVisibility = receiverVisibility && s.highresMap;
	// A table built with the receiver-visibility descriptors also serves a draw that does not read them (the volume
	// draw): rebuilding it there, and again for the next receiver, copied the whole table twice per frame.
	if ( scope.fence != fence || scope.heap != heapGeneration || scope.cheapAuxiliary != cheapAuxiliary || ( bindVisibility && !scope.receiverVisibility ) )
	{
		scope.cheapAuxiliary = cheapAuxiliary;
		scope.table = pipeline.AllocateTransientResources( DX12_LIGHTING_RESOURCE_TABLE_COUNT, fence );
		if ( scope.table.count != DX12_LIGHTING_RESOURCE_TABLE_COUNT )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		DX12LightingViewConstantsV1 viewConstants = view.constants;
		if ( cheapAuxiliary )
			viewConstants.cShadowView1[3] |= DX12_SHADOW_VIEW_UNSHADOWED;
		if ( !pipeline.UploadTransient( &viewConstants, sizeof( viewConstants ), 768, 256, fence, scope.constants ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		if ( scope.fence != fence )
		{
			const void *data[4] = { scope.packet->lights.Base(), scope.packet->ranges.Base(), scope.packet->indices.Base(), scope.packet->tileSpecular.Base() };
			for ( UINT i = 0; i < 4; ++i )
			{
				scope.structured[i] = nullptr;
				scope.structuredOffsets[i] = 0;
				if ( counts[i] && !pipeline.UploadStructured( data[i], size_t( counts[i] ) * sizes[i], sizes[i], fence, &scope.structured[i], &scope.structuredOffsets[i] ) )
				{
					s.Fail( SHADOWMAP_ERR_RESIDENCY );
					return false;
				}
			}
		}
		const Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &nullTable = scope.nullTable;
		if ( !nullTable )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		device->CopyDescriptorsSimple( DX12_LIGHTING_RESOURCE_TABLE_COUNT, scope.table.cpu,
		    nullTable->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
		if ( !cheapAuxiliary )
		{
			for ( int i = 0; i < scope.packet->atlasViews.Count(); ++i )
			{
				const auto &texture = scope.packet->atlasViews[i];
				if ( !texture.resource )
					continue;
				pipeline.RetainExternalResource( texture.resource, fence );
				const UINT slot = i == 0 ? DX12_LIGHTING_T_CASCADE_ATLAS : i == 1 ? DX12_LIGHTING_T_STATIC_SUN :
				                                                                    i - 2;
				device->CreateShaderResourceView( texture.resource, &texture.srv, Offset( scope.table.cpu, slot, stride ) );
			}
		}
		for ( UINT i = 0; i < 3; ++i )
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Buffer.FirstElement = scope.structuredOffsets[i] / sizes[i];
			srv.Buffer.NumElements = MAX( 1u, counts[i] );
			srv.Buffer.StructureByteStride = sizes[i];
			device->CreateShaderResourceView( scope.structured[i], &srv, Offset( scope.table.cpu, DX12_LIGHTING_T_LIGHTS + i, stride ) );
		}
		if ( counts[3] )
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Buffer.FirstElement = scope.structuredOffsets[3] / sizes[3];
			srv.Buffer.NumElements = counts[3];
			srv.Buffer.StructureByteStride = sizes[3];
			device->CreateShaderResourceView( scope.structured[3], &srv, Offset( scope.table.cpu, DX12_LIGHTING_T_TILE_SPECULAR, stride ) );
		}
		if ( bindVisibility && !s.device->Highres().PrepareVisibilityDraw( scope.table.cpu ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		scope.receiverVisibility = bindVisibility;
		scope.fence = fence;
		scope.heap = heapGeneration;
	}
	// Returning to a parent whose depth was used in an intervening pass requires transitions, but not descriptor copies.
	if ( !cheapAuxiliary )
		for ( const auto &texture : scope.packet->atlasViews )
			if ( texture.resource )
				CResourceStateRefDX12( texture.resource, texture.firstSubresource, *texture.states ).Transition( *s.device->CommandList(), texture.readState );
	input.lightingViewTable = scope.table;
	input.lightingViewConstants = scope.constants;
	return true;
}

bool CLightingDX12::PrepareReceiverDraw( bool lightingAbi, CPipelineCacheDX12::BindingInputDX12 &input, bool cheapAuxiliary )
{
	Impl &s = *m_Impl;
	input.lightingAbi = lightingAbi;
	if ( !lightingAbi )
		return true;
	Impl::ViewState &scope = s.Scope() ? *s.Scope() : s.neutral;
	if ( &scope == &s.neutral && !scope.nullTable )
	{
		if ( !LightingNullTable( s.device->NativeDevice(), scope.nullTable ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
	}
	const DX12LightingViewPacket &view = scope.packet->view;
	if ( &scope != &s.neutral && s.Failed( view.mapGeneration, view.viewGeneration ) )
		return false;
	if ( !PrepareViewTables( scope, !cheapAuxiliary, cheapAuxiliary, input ) )
		return false;
	if ( s.highresMap )
		return !s.device->Highres().Rejected();
	ID3D12Device *device = s.device->NativeDevice();
	CPipelineCacheDX12 &pipeline = s.api->m_Pipeline;
	const uint64_t fence = s.device->NextFenceValue();
	const uint64_t heapGeneration = pipeline.ResourceHeapGeneration();
	if ( !s.currentReceiverPage )
	{
		if ( !s.whiteReceiverPage )
		{
			s.whiteReceiverPage = std::make_shared<ReceiverPageDX12>();
			if ( !CreateReceiverPage( device, *s.whiteReceiverPage, 1, 1, 0x1ff ) )
			{
				s.whiteReceiverPage.reset();
				s.Fail( SHADOWMAP_ERR_RESIDENCY );
				return false;
			}
		}
		s.currentReceiverPage = s.whiteReceiverPage;
	}
	auto &carrier = *s.currentReceiverPage;
	if ( !carrier.initialized )
	{
		if ( !UploadReceiverRect( *s.device, pipeline, carrier, 0, 0, carrier.width, carrier.height ) )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		carrier.initialized = true;
	}
	pipeline.RetainExternalResource( carrier.resource.Get(), fence );
	carrier.fence = fence;
	Transition( s.device->CommandList(), carrier.resource.Get(), carrier.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
	if ( carrier.tableFence != fence || carrier.table.generation != heapGeneration )
	{
		carrier.table = pipeline.AllocateTransientResources( 1, fence );
		if ( carrier.table.count != 1 )
		{
			s.Fail( SHADOWMAP_ERR_RESIDENCY );
			return false;
		}
		device->CopyDescriptorsSimple( 1, carrier.table.cpu, carrier.srvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
		carrier.tableFence = fence;
	}
	input.lightingVisibilityTable = carrier.table;
	return true;
}
} // namespace shaderapidx12
