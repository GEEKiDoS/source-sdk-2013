// Forward reflection against the opaque scene copied before the water-only draw.
#ifndef WATER_SSR_HLSLI
#define WATER_SSR_HLSLI
#define SSR_WATER
#include "pbr_forward_screenspace.hlsli"
#undef SSR_WATER

static const float WATER_SLOPE_PER_REFLECTAMOUNT = 2.0;
static const float WATER_SSR_MIN_WEIGHT = 1.0 / 128.0;

float3 Water_SSRBlend( float3 fallback, float3 P, float3 N, float3 V, float3 facing, float sceneToSample )
{
	const float3 luma = float3( 0.2126, 0.7152, 0.0722 );
	const float fallbackLuminance = dot( fallback, luma );
	[branch] if ( fallbackLuminance <= 1e-5 )
		return fallback;

	float3 R = reflect( -V, N );
	R -= 2.0 * min( dot( R, facing ), 0.0 ) * facing;
	float3 start = P + facing * gForwardLimits.z + R * gForwardLimits.w;
	float4 hit;
	float penetration;
	// Use the same regular sample phase for neighbouring ripple rays, then refine the crossing.
	[branch] if ( !SSR_TraceForward( start, R, float2( 0.0, 0.0 ), hit, penetration ) )
		return fallback;
	const float2 viewport = gForwardViewport.zw;
	const float2 edge = min( hit.xy, viewport - hit.xy );
	float confidence = smoothstep( 0.0, gForwardFade.x * 3.0, min( edge.x, edge.y ) ) *
		( 1.0 - smoothstep( 0.65, 1.0, hit.z ) ) *
		( 1.0 - smoothstep( 0.125, 0.75, penetration / gForwardLimits.y ) );
	// Only filter radiance across texels that support the hit. A depth discontinuity is a silhouette,
	// not a surface the ray can enter, and bilinear filtering across it stretches that silhouette.
	const float2 p = clamp( hit.xy - 0.5, 0.0, viewport - 1.0 );
	const int2 lo = int2( p ), hi = min( lo + 1, int2( viewport ) - 1 );
	const float4 depth = float4( g_ScreenSSRDepth.Load( int3( lo.x, lo.y, 0 ) ),
		g_ScreenSSRDepth.Load( int3( hi.x, lo.y, 0 ) ), g_ScreenSSRDepth.Load( int3( lo.x, hi.y, 0 ) ),
		g_ScreenSSRDepth.Load( int3( hi.x, hi.y, 0 ) ) );
	const float viewDepth = rcp( hit.w );
	const float4 error = abs( depth - viewDepth );
	const float tolerance = max( gForwardLimits.y, 4.0 * viewDepth / viewport.y );
	confidence *= 1.0 - smoothstep( tolerance, 2.0 * tolerance,
		max( max( error.x, error.y ), max( error.z, error.w ) ) );
	[branch] if ( confidence <= 0.0 )
		return fallback;
	const float2 f = frac( p );
	// A front-facing hit increases ray depth relative to the hit plane. Reject the reverse
	// crossing and fade rays nearly tangent to the plane, where the projected footprint stretches.
	const float2 slope = float2( lerp( depth.y - depth.x, depth.w - depth.z, f.y ),
		lerp( depth.z - depth.x, depth.w - depth.y, f.x ) );
	const float4 clipR = mul( gForwardWorldToClip, float4( R, 0.0 ) );
	const float2 ndc = hit.xy / viewport * float2( 2.0, -2.0 ) + float2( -1.0, 1.0 );
	const float2 pixelRate = ( clipR.xy - ndc * clipR.w ) * ( viewport * float2( 0.5, -0.5 ) * hit.w );
	const float surfaceRate = dot( slope, pixelRate );
	const float crossing = ( clipR.w - surfaceRate ) / max( abs( clipR.w ) + abs( surfaceRate ), 1e-4 );
	confidence *= smoothstep( 0.02, 0.25, crossing );
	[branch] if ( confidence <= 0.0 )
		return fallback;

	// A subpixel hit on foliage can pass the bilinear footprint yet flash as the ripple moves.
	// Require the same plane a few pixels out; this fades isolated hits without blurring radiance.
	const int2 outerLo = max( lo - 2, 0 ), outerHi = min( hi + 2, int2( viewport ) - 1 );
	const float z = lerp( lerp( depth.x, depth.y, f.x ), lerp( depth.z, depth.w, f.x ), f.y );
	const float2 zLo = slope * ( float2( outerLo ) - p ), zHi = slope * ( float2( outerHi ) - p );
	const float4 predicted = z + float4( zLo.x + zLo.y, zHi.x + zLo.y, zLo.x + zHi.y, zHi.x + zHi.y );
	const float4 measured = float4( g_ScreenSSRDepth.Load( int3( outerLo.x, outerLo.y, 0 ) ),
		g_ScreenSSRDepth.Load( int3( outerHi.x, outerLo.y, 0 ) ), g_ScreenSSRDepth.Load( int3( outerLo.x, outerHi.y, 0 ) ),
		g_ScreenSSRDepth.Load( int3( outerHi.x, outerHi.y, 0 ) ) );
	const float4 footprintError = abs( measured - predicted );
	confidence *= 1.0 - smoothstep( tolerance, 2.0 * tolerance,
		max( max( footprintError.x, footprintError.y ), max( footprintError.z, footprintError.w ) ) );
	[branch] if ( confidence <= 0.0 )
		return fallback;

	// Depth is viewport-local, but the full-frame colour copy is in absolute scene coordinates.
	const int2 offset = int2( gForwardViewport.xy );
	const int2 first = lo + offset, next = hi + offset;
	const float3 a = g_ScreenSSRScene.Load( int3( first.x, first.y, 0 ) ).rgb;
	const float3 b = g_ScreenSSRScene.Load( int3( next.x, first.y, 0 ) ).rgb;
	const float3 c = g_ScreenSSRScene.Load( int3( first.x, next.y, 0 ) ).rgb;
	const float3 d = g_ScreenSSRScene.Load( int3( next.x, next.y, 0 ) ).rgb;
	float3 radiance = lerp( lerp( a, b, f.x ), lerp( c, d, f.x ), f.y ) * sceneToSample;
	// Retain the authored background brightness: don't introduce a new broad highlight on a dark planar sample.
	radiance *= min( 1.0, 1.25 * fallbackLuminance / max( dot( radiance, luma ), 1e-5 ) );
	return lerp( fallback, radiance, confidence );
}
#endif
