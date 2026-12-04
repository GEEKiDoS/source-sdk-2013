// PBR light loops for the pbr_* native shaders (PBR-only; included after dx12_preamble.h).
// Projected (flashlight / env_projectedtexture) spots are sampled by projected_lighting.hlsli (register space 5);
// PBR_GatherDirect exists only when the entry file defined DX12_SHADOWMAPS (model ENHANCED=1, world highres twin).
#ifndef PBR_LIGHTING_HLSLI
#define PBR_LIGHTING_HLSLI
#include "pbr_brdf.hlsli"
#include "nms.hlsli"
#include "projected_lighting.hlsli"
#include "screenspace_contact.hlsli"

#define PBR_RECEIVER_WORLD 1
#define PBR_RECEIVER_MODEL 2

// Burley diffuse + GGX for every projected light that lights this receiver class. A shadowed light's comparison
// visibility is multiplied by the screen-space contact ray (surface normal, stopping short of the light) before the
// existing shadowAtten blend; cookie, receiver mask and distance attenuation are DX12_ProjectedSample's. Each
// light's GGX share joins specularSum at its distance (SSR occlusion payload).
float3 PBR_ProjectedSpots( PBRSurface s, float3 P, uint receiverFlag, inout PBRSpecularSum specularSum )
{
	uint count, stride;
	g_ProjectedLights.GetDimensions( count, stride );
	float3 result = 0.0;
	[loop] for ( uint i = 0; i < count; ++i )
	{
		// Receiver-class rejection touches only the flags, and cookie-window rejection only three matrix rows (the same
		// projection and test as DX12_ProjectedSampleClip): the 128-byte spot loads for points it can light.
		[branch] if ( ( uint( g_ProjectedLights[i].slotsFlags.z ) & receiverFlag ) == 0 )
			continue;
		float projectedW = dot( g_ProjectedLights[i].worldToTexture[3], float4( P, 1.0 ) );
		[branch] if ( !( projectedW > 0.0 ) )
			continue;
		float2 projectedUV = float2( dot( g_ProjectedLights[i].worldToTexture[0], float4( P, 1.0 ) ), dot( g_ProjectedLights[i].worldToTexture[1], float4( P, 1.0 ) ) ) / projectedW;
		[branch] if ( !( all( projectedUV >= 0.0 ) && all( projectedUV <= 1.0 ) ) )
			continue;
		PBRSpotGpu light = g_ProjectedLights[i];
		float3 L, radiance;
		float distance, rawVisibility;
		if ( !DX12_ProjectedSample( light, P, L, distance, radiance, rawVisibility ) )
			continue;
		float shadow = lerp( rawVisibility, 1.0, light.attnShadow.z );
		float3 specular;
		float3 diffuse = PBR_DiffuseBurley( s, L );
		if ( g_L4D2Model.y != 0.0 )
			diffuse = s.diffuseColor;
		else if ( g_L4D2Model.z > 0.0 )
		{
			float nDotL = saturate( dot( s.N, L ) );
			diffuse *= pow( nDotL, g_L4D2Model.z ) / max( nDotL, 1e-4 );
		}
		float3 ggx = PBR_Specular( s, L );
		specular = ggx * radiance * shadow;
		result += ( diffuse + ggx ) * radiance * shadow;
		PBR_AddSpecular( specularSum, specular, distance );
	}
	return result;
}

// Draw-local lights (engine cLightInfo: up to four, the fourth packed into the .w channels). Directional and
// spot lights arrive point-encoded; their cone/distance attenuation is the VS-computed lightAtten.
float3 PBR_LightColor( int i )
{
	return i == 3 ? float3( cLightInfo[0].color.w, cLightInfo[0].pos.w, cLightInfo[1].color.w ) : cLightInfo[i].color.rgb;
}
float3 PBR_LightPosition( int i )
{
	return i == 3 ? float3( cLightInfo[1].pos.w, cLightInfo[2].color.w, cLightInfo[2].pos.w ) : cLightInfo[i].pos.xyz;
}
float3 PBR_LocalLights( PBRSurface s, float3 P, int count, float4 lightAtten, inout PBRSpecularSum specularSum )
{
	float3 result = 0.0;
	// A loop: unrolled, the four slots carry four copies of the Burley + GGX lobes for draws that mostly have none.
	[loop] for ( int i = 0; i < min( count, 4 ); ++i )
	{
		float3 toLight = PBR_LightPosition( i ) - P;
		float attenuation = i == 0 ? lightAtten.x : i == 1 ? lightAtten.y : i == 2 ? lightAtten.z : lightAtten.w;
		float3 specular;
		result += PBR_DirectSplit( s, normalize( toLight ), PBR_LightColor( i ) * attenuation, 1.0, true, specular );
		PBR_AddSpecular( specularSum, specular, length( toLight ) );
	}
	return result;
}

// Engine ambient cube (PixelShaderAmbientLight): squared-normal weights over the six faces.
float3 PBR_AmbientCube( float3 n )
{
	float3 nSquared = n * n;
	float3 isNegative = n >= 0.0 ? 0.0 : nSquared;
	float3 isPositive = n >= 0.0 ? nSquared : 0.0;
	return isPositive.x * cAmbientCube[0] + isNegative.x * cAmbientCube[1] +
		isPositive.y * cAmbientCube[2] + isNegative.y * cAmbientCube[3] +
		isPositive.z * cAmbientCube[4] + isNegative.z * cAmbientCube[5];
}

#if defined( DX12_SHADOWMAPS )
// StandardLightRadianceInRange evaluated from individual g_ShadowLights member reads: the full
// RuntimeShadowLightGpu is 608 bytes (six worldToClip matrices and face rects the radiance term never
// touches), and materialising it per light per pixel is pure load traffic. Same fields, same math, same order.
float3 PBR_RadianceInRangeFields( uint index, float3 offset, float distance, out float3 receiverToLight )
{
	receiverToLight = offset / distance;
	float clampedDistance = max( distance, 1.0 );
	float capDist = g_ShadowLights[index].capDist;
	float evaluationDistance = capDist > 0.0 ? min( clampedDistance, capDist ) : clampedDistance;
	float denominator = g_ShadowLights[index].constantAttn + evaluationDistance * g_ShadowLights[index].linearAttn + evaluationDistance * evaluationDistance * g_ShadowLights[index].quadraticAttn;
	float falloff = denominator > 0.0 ? 1.0 / denominator : 0.0;
	[branch] if ( g_ShadowLights[index].type == DX12_SHADOW_LIGHT_SPOT )
	{
		float coneDot = -dot( receiverToLight, g_ShadowLights[index].travelDirection );
		float cone = 1.0;
		if ( coneDot <= g_ShadowLights[index].innerConeCos )
		{
			cone = saturate( ( coneDot - g_ShadowLights[index].outerConeCos ) / ( g_ShadowLights[index].innerConeCos - g_ShadowLights[index].outerConeCos ) );
			float exponent = g_ShadowLights[index].exponent;
			if ( exponent != 0.0 && exponent != 1.0 ) cone = pow( cone, exponent );
		}
		falloff = coneDot <= g_ShadowLights[index].outerConeCos ? 0.0 : falloff * coneDot * cone;
	}
	float fadeStart = g_ShadowLights[index].fadeStart;
	float fadeEnd = g_ShadowLights[index].fadeEnd;
	[branch] if ( fadeEnd > fadeStart )
	{
		float t = 1.0 - saturate( ( clampedDistance - fadeStart ) / ( fadeEnd - fadeStart ) );
		falloff *= t * t * t * ( t * ( t * 6.0 - 15.0 ) + 10.0 );
	}
	return g_ShadowLights[index].radiance * falloff;
}

// Baked visibility of a receiver entry: the stored constant, or the bilinear (world face) / barycentric (prop) R8 payload
// taps. A prop's lookup must have been begun; a world face's taps are derived here from its directory entry and the
// receiver's face coordinate, exactly as ShadowMap_BeginBakedLookup does.
float PBR_EntryVisibility( ShadowMapReceiver r, ShadowMapBakedLookup lookup, uint4 entry )
{
	float visibility = float( entry.y ) * ( 1.0 / 255.0 );
	[branch] if ( entry.y > 255u )
	{
		[branch] if ( r.bakedPropPrimitive != 0xFFFFFFFF )
		{
			float3 taps = float3(
				ShadowMap_VisibilityByte( entry.z + lookup.samples.x ),
				ShadowMap_VisibilityByte( entry.z + lookup.samples.y ),
				ShadowMap_VisibilityByte( entry.z + lookup.samples.z ) );
			visibility = dot( taps, lookup.barycentrics );
		}
		else
		{
			float4 taps = float4(
				ShadowMap_VisibilityByte( entry.z + lookup.samples.x ),
				ShadowMap_VisibilityByte( entry.z + lookup.samples.y ),
				ShadowMap_VisibilityByte( entry.z + lookup.samples.z ),
				ShadowMap_VisibilityByte( entry.z + lookup.samples.w ) );
			visibility = lerp( lerp( taps.x, taps.y, lookup.fraction.x ), lerp( taps.z, taps.w, lookup.fraction.x ), lookup.fraction.y );
		}
	}
	return visibility;
}

// Baked visibility of one selected light for the receiver (1 where the receiver has no entry for it): a binary search of the
// receiver's entries, sorted by selected-light index. A prop's lookup is begun on first use; its range is never advanced.
float PBR_BakedVisibility( ShadowMapReceiver r, inout ShadowMapBakedLookup lookup, uint selectedLightIndex )
{
	float visibility = 1.0;
	uint first = 0, end = 0;
	[branch] if ( ShadowMap_BeginBakedLookup( r, lookup ) )
	{
		first = lookup.cursor;
		end = lookup.end;
	}
	uint last = end;
	[loop] while ( first < end )
	{
		uint middle = first + ( end - first ) / 2u;
		if ( g_ShadowVisibilityEntries[middle].x < selectedLightIndex ) first = middle + 1u;
		else end = middle;
	}
	[branch] if ( first < last )
	{
		uint4 entry = g_ShadowVisibilityEntries[first];
		if ( entry.x == selectedLightIndex ) visibility = PBR_EntryVisibility( r, lookup, entry );
	}
	return visibility;
}

// World-face twin of PBR_BakedVisibility that keeps no lookup state between lights: the face's directory row is read
// again for each queried light (one load) and the taps are derived from it exactly as ShadowMap_BeginBakedLookup and
// PBR_EntryVisibility derive them, so no ShadowMapBakedLookup stays live across the light loop. That state cost the
// opaque world pass 0.4-0.8 ms on a GTX 1050 in views where 2-20% of the pixels look anything up (stdshaders_dx12
// README, "live state"). The search keeps the last entry whose light is <= the query.
#if defined( HIGHRES_LIGHTMAP_BICUBIC )
float PBR_BakedFaceVisibilityBilinearTap( uint byteOffset, uint width, uint height, float2 texelCenter )
{
	float2 last = float2( width, height ) - 1.0;
	float2 pixel = clamp( texelCenter - 0.5, 0.0, last );
	uint2 p0 = uint2( floor( pixel ) );
	uint2 p1 = min( p0 + 1u, uint2( width, height ) - 1u );
	float2 fraction = pixel - float2( p0 );
	uint2 rows = uint2( p0.y, p1.y ) * width;
	float4 taps = float4(
		ShadowMap_VisibilityByte( byteOffset + rows.x + p0.x ),
		ShadowMap_VisibilityByte( byteOffset + rows.x + p1.x ),
		ShadowMap_VisibilityByte( byteOffset + rows.y + p0.x ),
		ShadowMap_VisibilityByte( byteOffset + rows.y + p1.x ) );
	return lerp( lerp( taps.x, taps.y, fraction.x ), lerp( taps.z, taps.w, fraction.x ), fraction.y );
}

float PBR_BakedFaceVisibilityCubic( uint byteOffset, uint2 dimensions, float2 q )
{
	// Keep this footprint exactly in step with HighresLightmap_TileLoaded: the hlight
	// RGB carrier and the R8 visibility endpoint use the same texel-center convention,
	// B-spline weights and edge clamp.
	HlightFootprint footprint = HighresLightmap_Footprint( float2( dimensions ), saturate( q ) );
	float c00 = PBR_BakedFaceVisibilityBilinearTap( byteOffset, dimensions.x, dimensions.y, footprint.tap0 );
	float c10 = PBR_BakedFaceVisibilityBilinearTap( byteOffset, dimensions.x, dimensions.y,
		float2( footprint.tap1.x, footprint.tap0.y ) );
	float c01 = PBR_BakedFaceVisibilityBilinearTap( byteOffset, dimensions.x, dimensions.y,
		float2( footprint.tap0.x, footprint.tap1.y ) );
	float c11 = PBR_BakedFaceVisibilityBilinearTap( byteOffset, dimensions.x, dimensions.y, footprint.tap1 );
	return lerp( lerp( c11, c01, footprint.blend.x ), lerp( c10, c00, footprint.blend.x ), footprint.blend.y );
}
#endif

float PBR_BakedFaceVisibility( ShadowMapReceiver r, uint selectedLightIndex )
{
	float visibility = 1.0;
	uint4 face = g_ShadowVisibilityFaces[r.bakedFaceId];
	uint base = face.x, n = face.y;
	[loop] while ( n > 1u )
	{
		uint half = n >> 1u;
		if ( g_ShadowVisibilityEntries[base + half].x <= selectedLightIndex ) base += half;
		n -= half;
	}
	[branch] if ( n != 0u )
	{
		uint4 entry = g_ShadowVisibilityEntries[base];
		[branch] if ( entry.x == selectedLightIndex )
		{
			visibility = float( entry.y ) * ( 1.0 / 255.0 );
			[branch] if ( entry.y > 255u )
			{
#if defined( HIGHRES_LIGHTMAP_BICUBIC )
				visibility = PBR_BakedFaceVisibilityCubic( entry.z, face.zw, r.bakedQ );
#else
				uint2 last = face.zw - 1u;
				float2 pixel = saturate( r.bakedQ ) * float2( last );
				uint2 p0 = uint2( floor( pixel ) );
				uint2 p1 = min( p0 + 1u, last );
				float2 fraction = pixel - float2( p0 );
				uint2 rows = uint2( p0.y, p1.y ) * face.z;
				float4 taps = float4(
					ShadowMap_VisibilityByte( entry.z + rows.x + p0.x ),
					ShadowMap_VisibilityByte( entry.z + rows.x + p1.x ),
					ShadowMap_VisibilityByte( entry.z + rows.y + p0.x ),
					ShadowMap_VisibilityByte( entry.z + rows.y + p1.x ) );
				visibility = lerp( lerp( taps.x, taps.y, fraction.x ), lerp( taps.z, taps.w, fraction.x ), fraction.y );
#endif
			}
		}
	}
	return visibility;
}

#define PBR_LIVE_BATCH 32
// The upload owner stores a live bitmask in .w of the first entry of each receiver-local 32-entry chunk.
// It is derived from the immutable .y visibility (nonzero), including dense payload entries; disk data is unchanged.
uint PBR_LiveEntries( uint first, uint count )
{
	[branch] if ( count == 0 ) return 0;
	return g_ShadowVisibilityEntries[first].w;
}

bool PBR_IsUnbakedLight( uint2 range, uint selectedLightIndex )
{
	bool found = false;
	[loop] for ( uint j = 0; j < range.y && !found; ++j )
		found = g_ShadowVisibilityPayload.Load( range.x + 4u * j ) == selectedLightIndex;
	return found;
}
// View light index of a canonical (manifest ordinal) light ID, 0xFFFFFFFF when the view did not select it: one load
// of the view's canonical light map, published after the resident tail of t1028 as index + 1 (interface _014; the
// zero of an absent light, or of an out-of-range read, wraps to the absent value).
uint PBR_ViewLightIndex( uint selectedLightIndex )
{
	return g_ShadowTileIndices[cSunIdentity.z + cSunIdentity.w + selectedLightIndex] - 1u;
}

// Copy of ShadowMap_GatherDirect (shadowmap_lighting.hlsli) with the Phong lobe replaced by the PBR lobes.
// d.diffuse and d.specular are outgoing radiance (albedo included), not irradiance.
//  - Terms that cancel baked data keep the stored basis (Lambert, squared half-Lambert or the bumped-lightmap
//    planes): the signed (Vrt - Vbaked) * weight delta of baked-direct receivers (world highres faces, props). The
//    delta also takes every factor the shader applies to that stored carrier (PBR_BakedCarrierScale); without them it
//    removed more than the carrier holds, and a warm light's realtime shadow went negative (blue) on c3m1's gravel.
//  - Terms with no baked counterpart (the sun, non-baked receivers' tile CSR, style-overflow full terms)
//    use the Burley lobe.
//  - Specular has no baked counterpart for any light, so every light adds it with the visibility lerp( Vbaked, Vrt, weight ):
//    realtime lights fade between the stored and the realtime shadow instead of losing their highlight.
//    Subsurface/backlight extras are added with Vrt * weight and are never subtracted from baked data.
//  - Baked-only lights (weight 0) on baked-direct receivers have their diffuse entirely in the stored carriers, so they add
//    specular alone, shadowed by the stored visibility. They are found from the receiver's own entry list rather than by
//    walking every light of the tile: the bake leaves almost every entry fully blocked (constant 0), such a light adds
//    exactly nothing, and a light without an entry lies beyond its radius of the receiver (the bake keeps an entry for
//    every light that reaches the receiver). Their stored visibility is exact and cheaper than the radiance bound, so they
//    never take the r_shadowmap_skip_radiance shortcut. Realtime-weighted and style-overflow lights stay in the loop below.
// Every specular term also joins specularSum at its light distance (the sun at PBR_SUN_DISTANCE) for the SSR
// occlusion payload; d.specular is unchanged by that bookkeeping.
// World specular cap membership: the per-tile top-N view-light indices built with the view packet
// (r_world_local_specular; cap 0 = every light, the reference). Diffuse is never gated by this.
bool PBR_TileSpecularMember( uint4 list, uint cap, uint index )
{
	return cap == 0u || index == list.x || ( cap > 1u && index == list.y ) || ( cap > 2u && index == list.z ) || ( cap > 3u && index == list.w );
}
// Factors applied to the stored baked carriers at their compose sites: surface AO on every receiver (pbr_model_ps51
// ambient, static light and prop baked direct below), plus the backlight tint on the world lightmap (pbr_world_ps51).
float3 PBR_BakedCarrierScale( PBRSurface s )
{
#if defined( PBR_WORLD_HIGHRES ) && PBR_WORLD_HIGHRES
	return s.ao * ( ( 1.0 - s.back ) + s.backlightTint * s.back );
#else
	return s.ao;
#endif
}
ShadowMapDirect PBR_GatherDirect( ShadowMapReceiver r, PBRSurface s, inout PBRSpecularSum specularSum,
	PBRNMSInput nmsInput, Texture2D bumpTexture, SamplerState bumpSampler )
{
	ShadowMapDirect d = ShadowMap_NoDirect();
#if !defined( PBR_MATTE_LEAF )
#if defined( PBR_WORLD_HIGHRES ) && PBR_WORLD_HIGHRES && !defined( PBR_LEAN )
	uint specCap = uint( g_ModelLocalIndices.x );
	uint4 specList = uint4( 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF );
	[branch] if ( specCap != 0u && r.tile.x < cShadowView1.x && r.tile.y < cShadowView1.y )
		specList = g_ShadowTileSpecular[r.tile.y * cShadowView1.x + r.tile.x];
	// r_world_baked_specular 0 (retail L4D2 world surfaces: envmaps only) drops the baked-only lights' specular;
	// realtime-weighted lights keep theirs in the main loop.
	bool bakedSpecular = g_ModelLocalIndices.y != 0.0;
#else
	uint specCap = 0u;
	uint4 specList = uint4( 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF );
#if defined( PBR_LEAN )
	bool bakedSpecular = false;
#else
	bool bakedSpecular = true;
#endif
#endif
	ShadowMapBakedLookup bakedLookup = (ShadowMapBakedLookup)0;
	bakedLookup.end = 0xFFFFFFFF; // Validated entry ranges cannot reach this sentinel.
	bool bakedLocalDirect = r.bakedLocalDirect != 0;
	uint2 unbakedLocalRange = r.unbakedLocalRange;
	// Both PBR angular bases (Lambert, squared half-Lambert) have exact per-vertex prop planes.
	bool bakedProp = false;
	[branch] if ( r.bakedPropPrimitive != 0xFFFFFFFF )
	{
		const bool mapped = ShadowMap_BeginBakedLookup( r, bakedLookup );
		bakedProp = mapped && cPropDirect.x != 0xFFFFFFFF && ( bakedLookup.propFlags & 1u ) != 0;
		bakedLocalDirect = bakedProp;
		[branch] if ( bakedProp )
			unbakedLocalRange = cPropDirect.zw;
	}
	// Only the baked-only specular loop walks the receiver's entries, so only it starts their reads here (ahead of the
	// sun's shadow work that hides their latency). The main loop's PBR_BakedVisibility begins a world face's lookup
	// lazily, for the first light that needs its baked endpoint.
	uint entryFirst = 0, entryCount = 0, firstLive = 0;
	bool exactPropLocals = false;
#if defined( PBR_MODEL_LOCAL_SELECTION )
	// Some authored props carry visibility but no baked RGB (e.g. NO_PER_VERTEX_LIGHTING). Their full
	// direct term must come from the immutable receiver entries, not the view-ranked model approximation.
	exactPropLocals = !bakedProp && r.bakedPropPrimitive != 0xFFFFFFFF && bakedLookup.valid != 0;
#endif
	[branch] if ( ( bakedLocalDirect && bakedSpecular ) || exactPropLocals )
	{
		ShadowMap_BeginBakedLookup( r, bakedLookup );
		entryFirst = bakedLookup.cursor;
		entryCount = bakedLookup.end - bakedLookup.cursor;
		firstLive = PBR_LiveEntries( entryFirst, entryCount );
	}
#endif
	if ( ( cShadowView1.w & DX12_SHADOW_VIEW_HAS_SUN ) != 0 )
	{
		// Receivers facing away from the sun skip the map (silhouette taps can read "lit"). The gate must not cut a lobe
		// that is still lit: squared half-Lambert is 0.25 at the terminator and subsurface/backlight reach past it, so
		// those receivers always take the map (it self-shadows them) and only a Lambert receiver is gated, on the smooth
		// vertex normal. A per-triangle plane normal would split a curved mesh's terminator into lit/unlit triangles;
		// it still drives the map bias.
		float3 sunL = -cSunTravel.xyz;
		bool sunWraps = s.angular != 0 || s.sss != 0.0 || s.back != 0.0;
		float3 sunResult = float3( 0.0, 0.0, 0.0 );
		float csmWeight = 0.0;
		// A zero dilated baked bound makes visibility exactly zero under either cap. Keep real map evaluation
		// for blocker/radius debug views, which observe diagnostics even when capped.
		bool sunDiagnostics = cShadowView0.w == 5 || cShadowView0.w == 6;
		[branch] if ( ( r.bakedSunDilated != 0.0 || sunDiagnostics ) && ( sunWraps || dot( r.vertexNormalWS, sunL ) > 0.0 ) )
		{
			sunResult = float3( 1.0, 0.0, 0.0 );
			[branch] if ( ( cShadowView1.w & DX12_SHADOW_VIEW_UNSHADOWED ) == 0 )
			{
				// The precomputed sun contact mask affects runtime direct visibility before the baked cap.
				bool charted;
				sunResult = ShadowMap_SunResultCharted( r, 1.0, charted, csmWeight );
				[branch] if ( charted && sunResult.x > 0.0 && r.noScreenMasks == 0 )
					sunResult.x *= DX12_SunContactVisibility( r.screenPos );
			}
		}
		d.sunVisibility = min( saturate( sunResult.x ), ShadowMap_SunCap( r, csmWeight ) );
		d.sunDiagnostics = sunResult.yz;
		// A fully shadowed sun adds exactly nothing: its lobes are not evaluated.
		[branch] if ( d.sunVisibility > 0.0 )
		{
			float3 L = -cSunTravel.xyz;
#if NMS
			float nmsVisibility = 1.0;
			[branch] if ( nmsInput.enabled != 0.0 && dot( s.N, L ) > 0.0 )
				nmsVisibility = PBR_NMSVisibility( bumpTexture, bumpSampler, nmsInput, L );
			float3 radiance = cSunRadiance.rgb * d.sunVisibility * nmsVisibility;
#else
			float3 radiance = cSunRadiance.rgb * d.sunVisibility;
#endif
			d.diffuse += radiance * PBR_DiffuseBurley( s, L );
			float3 specular = radiance * PBR_Specular( s, L );
			d.specular += specular;
			PBR_AddSpecular( specularSum, specular, PBR_SUN_DISTANCE );
		}
	}
#if !defined( PBR_MATTE_LEAF )
	[branch] if ( bakedProp )
		d.diffuse += s.diffuseColor * s.ao * ShadowMap_BakedPropDirect( s.angular, bakedLookup );
	d.bakedLocalDirect = bakedLocalDirect ? 1 : 0;
	// Select the short resident tail BEFORE touching the full tile CSR.
	uint2 range;
	[branch] if ( bakedLocalDirect || exactPropLocals ) range = cSunIdentity.zw;
	else range = ShadowMap_TileRange( r );
#if defined( PBR_MODEL_LOCAL_SELECTION )
	bool modelSelection = g_ModelLocalAmbient[0].w != 0.0 && ( r.bakedPropPrimitive == 0xFFFFFFFF || bakedLookup.valid == 0 );
	if ( modelSelection ) range = uint2( 0, 4 );
#else
	bool modelSelection = false;
#endif
	uint lowestId = 0xFFFFFFFF;
	uint unbakedCursor = 0;
	uint nextUnbaked = 0xFFFFFFFF;
	bool hasUnbaked = !modelSelection && bakedLocalDirect && unbakedLocalRange.y != 0;
#if defined( PBR_MODEL_LOCAL_SELECTION )
	uint propChunk = 0;
	uint propLive = firstLive;
#endif
	// Empty lists retain the resident-only path: no raw-list loads or searches.
	[loop] for ( uint i = 0; i < range.y
		|| ( hasUnbaked && ( unbakedCursor < unbakedLocalRange.y || nextUnbaked != 0xFFFFFFFF ) )
#if defined( PBR_MODEL_LOCAL_SELECTION )
		|| ( exactPropLocals && propChunk < entryCount )
#endif
		; )
	{
		uint index;
		bool unbaked = false;
#if defined( PBR_MODEL_LOCAL_SELECTION )
		float propVisibility = 1.0;
		bool fromProp = false;
		bool modelFallbackBlocked = false;
		if ( exactPropLocals && propChunk < entryCount )
		{
			if ( propLive == 0 )
			{
				propChunk += PBR_LIVE_BATCH;
				if ( propChunk < entryCount ) propLive = PBR_LiveEntries( entryFirst + propChunk, entryCount - propChunk );
				continue;
			}
			const uint4 propEntry = g_ShadowVisibilityEntries[entryFirst + propChunk + firstbitlow( propLive )];
			propLive &= propLive - 1u;
			index = PBR_ViewLightIndex( propEntry.x );
			if ( index == 0xFFFFFFFF ) continue;
			propVisibility = PBR_EntryVisibility( r, bakedLookup, propEntry );
			if ( propVisibility == 0.0 ) continue;
			fromProp = true;
			unbaked = true;
		}
		else
		if ( modelSelection )
		{
			modelFallbackBlocked = ( uint( g_ModelLocalAmbient[1].w ) & ( 1u << i ) ) != 0;
			int selected = int( g_ModelLocalIndices[i++] );
			if ( selected < 0 ) continue;
			index = uint( selected );
			unbaked = !bakedLocalDirect || PBR_IsUnbakedLight( unbakedLocalRange, g_ShadowLights[index].bakedLightIndex );
		}
		else
#endif
		[branch] if ( hasUnbaked )
		{
			// Resolve the next present fallback once, retaining it while resident
			// indices precede it. Gaps in view selection never query visibility.
			[loop] while ( nextUnbaked == 0xFFFFFFFF && unbakedCursor < unbakedLocalRange.y )
			{
				uint canonical = g_ShadowVisibilityPayload.Load( unbakedLocalRange.x + 4u * unbakedCursor );
				++unbakedCursor;
				nextUnbaked = PBR_ViewLightIndex( canonical );
			}
			uint resident = 0xFFFFFFFF;
			[branch] if ( i < range.y ) resident = g_ShadowTileIndices[range.x + i];
			index = min( resident, nextUnbaked );
			if ( index == 0xFFFFFFFF ) break;
			unbaked = index == nextUnbaked;
			if ( unbaked ) nextUnbaked = 0xFFFFFFFF;
			if ( index == resident ) ++i; // Equal members are evaluated once, as full terms.
		}
		else
		{
			index = g_ShadowTileIndices[range.x + i];
			++i;
			// On visibility-only props, the resident tail adds editor lights only; map lights were covered above.
			if ( exactPropLocals && g_ShadowLights[index].bakedLightIndex != 0xFFFFFFFF ) continue;
		}
		uint lightId = g_ShadowLights[index].lightId;
		bool lowest = lightId < lowestId;
		if ( lowest )
		{
			lowestId = lightId;
			d.lowestLocal = index;
		}
		// The radius/fade test needs only the hot position/range rows; rejected lights never fetch the full header.
		ShadowMapLightRange lightRange;
		[branch] if ( !ShadowMap_LightInRange( index, r.positionWS, lightRange ) ) continue;
		// Only the member fields are loaded here; the 608-byte light (shadow matrices/rects) is materialised
		// lazily inside the realtime-shadow branch, the only place that reads it.
		uint visibilityFlags = g_ShadowLights[index].visibilityFlags;
		float realtimeWeight = g_ShadowLights[index].realtimeWeight;
		uint bakedLightIndex = g_ShadowLights[index].bakedLightIndex;
		bool bakedDelta = bakedLocalDirect && !unbaked && ( visibilityFlags & DX12_SHADOW_VISIBILITY_BAKED_AVAILABLE ) != 0;
		float3 L;
		float3 radiance = PBR_RadianceInRangeFields( index, lightRange.offset, lightRange.distance, L );
		[branch] if ( !any( radiance != 0.0 ) )
			continue;
		// Light-only lobes: the stored basis and subsurface extras for deltas, the Burley term otherwise. A branch, not a
		// select: a select evaluates both lobes for every light.
		float3 basis, extra = float3( 0.0, 0.0, 0.0 );
		[branch] if ( bakedDelta )
		{
			basis = PBR_DiffuseBasis( s, L );
			[branch] if ( s.sss != 0.0 || s.back != 0.0 )
				extra = PBR_DiffuseLambert( s, L ) - basis; // what subsurface/backlight add beyond the stored basis
			basis *= PBR_BakedCarrierScale( s );
		}
		else basis = PBR_DiffuseBurley( s, L );
		float3 specular = PBR_Specular( s, L );
		if ( PBR_Max3( abs( basis ) ) > 0.0 || PBR_Max3( extra ) > 0.0 || PBR_Max3( specular ) > 0.0 )
		{
			const bool charted = realtimeWeight > 0.0 && ( visibilityFlags & DX12_SHADOW_VISIBILITY_UNSHADOWED ) == 0;
			const float3 contribution = radiance * ( ( PBR_Max3( basis ) + PBR_Max3( extra ) ) * ( bakedDelta ? realtimeWeight : 1.0 ) + PBR_Max3( specular ) );
			const float fade = charted ? ShadowMap_LocalContributionFade( contribution ) : 1.0;
			if ( fade == 0.0 ) continue; // Keep the underlying baked diffuse term, if any.
			float visibility;
			float diffuseVisibility;
			float specularVisibility;
			{
				float bakedVisibility = 1.0;
#if defined( PBR_MODEL_LOCAL_SELECTION )
				[branch] if ( fromProp ) bakedVisibility = propVisibility;
				else
#endif
				// A baked light's realtime visibility never exceeds its stored visibility: the bake traced the static
				// geometry exactly, so the map only adds what moves. The PCF footprint otherwise reads through holes in
				// static occluders (c1m1 stair risers are NO_SHADOW props) at contacts, and a stored 0 skips the PCF.
				[branch] if ( ( r.bakedFaceId != 0xFFFFFFFF || r.bakedPropPrimitive != 0xFFFFFFFF ) &&
					( visibilityFlags & DX12_SHADOW_VISIBILITY_BAKED_AVAILABLE ) != 0 )
				{
					// A world receiver is a face and keeps no lookup state across the loop; a model's is a prop primitive,
					// whose begun lookup is reused.
#if defined( PBR_WORLD_HIGHRES ) && PBR_WORLD_HIGHRES
					bakedVisibility = PBR_BakedFaceVisibility( r, bakedLightIndex );
#else
					bakedVisibility = PBR_BakedVisibility( r, bakedLookup, bakedLightIndex );
#endif
				}
				float realtimeVisibility = bakedVisibility;
				// The bake caps realtime visibility; skip tracing a light already fully occluded in the bake.
				[branch] if ( charted && bakedVisibility > 0.0 )
				{
					RuntimeShadowLightGpu light = g_ShadowLights[index];
					light.origin = lightRange.origin;
					light.attenuationRadius = lightRange.attenuationRadius;
					light.fadeStart = lightRange.fade.x;
					light.fadeEnd = lightRange.fade.y;
					ShadowMapLocalChart chart = ShadowMap_MakeLocalChart( index, light, ShadowMap_LocalTerminatorPosition( light, r.positionWS, r.vertexNormalWS ), r.vertexNormalWS );
					realtimeVisibility = ShadowMap_LocalPCFChart( light, chart );
					// Like the sun's, this light's contact mask (when it has one) scales the map result before the bake cap.
					// Not within twice the shadow camera's near distance: that is the light's own fixture, which the map
					// ignores too; its trace toward an emitter inside the housing always reads occluded.
					[branch] if ( realtimeVisibility > 0.0 && r.noScreenMasks == 0 && lightRange.distance > 2.0 * light.shadowNear )
						realtimeVisibility *= DX12_LocalContactVisibility( r.screenPos, lightId );
					realtimeVisibility = min( realtimeVisibility, bakedVisibility );
				}
#if defined( PBR_MODEL_LOCAL_SELECTION )
				// Only the fallback endpoint uses the model-origin trace. The
				// chart can still light pixels across a doorway or penumbra.
				if ( modelFallbackBlocked ) bakedVisibility = 0.0;
#endif
				specularVisibility = lerp( bakedVisibility, realtimeVisibility, realtimeWeight );
				// Normal-mapping self-shadowing (nms.hlsli) scales this light's whole term, like the sun's. A baked delta
				// has its baked endpoint in the lightmap, so the delta also removes that endpoint's shadowed share.
				float nmsVisibility = 1.0;
#if NMS
				[branch] if ( nmsInput.enabled != 0.0 && dot( s.N, L ) > 0.0 )
					nmsVisibility = PBR_NMSVisibility( bumpTexture, bumpSampler, nmsInput, L );
#endif
				specularVisibility *= nmsVisibility;
				if ( bakedDelta )
				{
					diffuseVisibility = nmsVisibility * ( bakedVisibility + ( realtimeVisibility - bakedVisibility ) * realtimeWeight ) - bakedVisibility;
					visibility = realtimeVisibility * realtimeWeight * nmsVisibility;
				}
				else
				{
					visibility = specularVisibility;
					diffuseVisibility = visibility;
				}
			}
			radiance *= fade;
			d.diffuse += radiance * ( basis * diffuseVisibility + extra * visibility );
			[branch] if ( PBR_TileSpecularMember( specList, specCap, index ) )
			{
				float3 lightSpecular = radiance * specular * specularVisibility;
				d.specular += lightSpecular;
				PBR_AddSpecular( specularSum, lightSpecular, lightRange.distance );
			}
		}
	}
	// Baked-only specular (see above): only the receiver's live entries are visited.
	[branch] if ( bakedLocalDirect && !modelSelection && bakedSpecular )
	{
		[loop] for ( uint chunk = 0; chunk < entryCount; chunk += PBR_LIVE_BATCH )
		{
			uint live = chunk == 0 ? firstLive : PBR_LiveEntries( entryFirst + chunk, entryCount - chunk );
			[loop] while ( live != 0 )
			{
				uint4 entry = g_ShadowVisibilityEntries[entryFirst + chunk + firstbitlow( live )];
				live &= live - 1u;
				uint index = PBR_ViewLightIndex( entry.x );
				[branch] if ( index == 0xFFFFFFFF ) continue; // Absent from the conservative per-view selection: irrelevant.
				[branch] if ( !PBR_TileSpecularMember( specList, specCap, index ) ) continue; // Capped specular: skipped lights keep their exact diffuse (in the carriers/main loop).
				// Reject from the hot fields before loading attenuation/cone/radiance rows.
				float realtimeWeight = g_ShadowLights[index].realtimeWeight;
				float3 origin = g_ShadowLights[index].origin;
				// The resident tail evaluated the realtime-weighted lights, the unbaked stream the style-overflow ones.
				[branch] if ( realtimeWeight != 0.0 || dot( s.N, origin - r.positionWS ) <= 0.0 ) continue;
				[branch] if ( hasUnbaked && PBR_IsUnbakedLight( unbakedLocalRange, entry.x ) ) continue;
				// The live mask proves only that some sample of a dense entry is lit. Reject this pixel's exact
				// zero before fetching attenuation and evaluating GGX; zero visibility multiplies both outputs.
				float bakedVisibility = PBR_EntryVisibility( r, bakedLookup, entry );
				[branch] if ( bakedVisibility == 0.0 ) continue;
				// Field radiance only (see PBR_RadianceInRangeFields); the original lit test is replicated here.
				float3 offset = origin - r.positionWS;
				float lightDistance = length( offset );
				float3 L = float3( 0.0, 0.0, 0.0 );
				float3 radiance = float3( 0.0, 0.0, 0.0 );
				float attenuationRadius = g_ShadowLights[index].attenuationRadius;
				float fadeStart = g_ShadowLights[index].fadeStart;
				float fadeEnd = g_ShadowLights[index].fadeEnd;
				if ( lightDistance > 0.0 && !( attenuationRadius > 0.0 && lightDistance > attenuationRadius ) && !( fadeEnd > fadeStart && lightDistance > fadeEnd ) )
					radiance = PBR_RadianceInRangeFields( index, offset, lightDistance, L );
				[branch] if ( any( radiance != 0.0 ) )
				{
					float3 lightSpecular = radiance * PBR_Specular( s, L ) * bakedVisibility;
#if NMS
					[branch] if ( nmsInput.enabled != 0.0 && dot( s.N, L ) > 0.0 )
						lightSpecular *= PBR_NMSVisibility( bumpTexture, bumpSampler, nmsInput, L );
#endif
					d.specular += lightSpecular;
					PBR_AddSpecular( specularSum, lightSpecular, lightDistance );
				}
			}
		}
	}
#endif
	return d;
}
#endif

#endif
