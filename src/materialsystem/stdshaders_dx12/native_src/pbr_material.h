// Material constants shared by pbr_world_* and pbr_model_* (PBR-only; never included by legacy sources).
// Staged by the material DLL through the legacy register vocabulary named in each @legacy annotation; the packer
// generates dx12cb::PBRMaterialPS / dx12cb::PBRMaterialVS from these blocks. This is a .h on purpose: the packer's
// annotation scan covers only .h/.fxc files, and each annotation must end its line. Bare member names must not
// collide with any @legacy member elsewhere in hlsl/ or native_src/ (the packer merges both scans), hence
// g_ReflectionTint / g_EmissionTint.
#ifndef PBR_MATERIAL_H
#define PBR_MATERIAL_H

#if defined( DX12_STAGE_PIXEL )
cbuffer PBRMaterialPS : register( b1, space1 )
{
	// rgb linear modulation, a alpha
	float4 g_BaseTint; // @legacy ps:c0
	// x metalness, y roughness, z ao (multipliers of MRAO.rgb when hasMrao), w workflow (0 metalness, 1 specular)
	float4 g_Surface; // @legacy ps:c1
	// rgb linear dielectric F0 (specular workflow, metalness workflow base F0, legacy Phong); w per draw: 1 / water fog range
	// while an opaque surface writes the L4D2 water depth to dest alpha, else 0
	float4 g_SpecularColor; // @legacy ps:c2
	// x hasMrao, y hasBump (0 none, 1 normal map, 2 ssbump), z hasSpecTex, w emissionMode (0 none, 1 base alpha * tint, 2 emission texture)
	float4 g_Flags0; // @legacy ps:c3
	// x reflection mode (0 none, 1 cubemap, 2 SSR-only world), y envmapMask (0 none, 1 texture rgb, 2 1-base alpha, 3 normal alpha), z hasDetail, w detailBlendMode (0 mod2x, 1 additive)
	float4 g_Flags1; // @legacy ps:c4
	// rgb linear envmap tint, w parallaxEnabled
	float4 g_ReflectionTint; // @legacy ps:c5
	// parallax box: world -> unit cube [0,1]^3 rows
	float4 g_Parallax0; // @legacy ps:c6
	float4 g_Parallax1; // @legacy ps:c7
	float4 g_Parallax2; // @legacy ps:c8
	// xyz cubemap capture origin; on models without a box, w=1 repurposes xyz as local-probe blend weights
	float4 g_EnvmapOrigin; // @legacy ps:c9
	// rgb emission tint, w draw-local light count (model)
	float4 g_EmissionTint; // @legacy ps:c10
	// x subsurface, y backlight, z thickness, w anisotropy (signed)
	float4 g_Options; // @legacy ps:c11
	// rgb subsurface tint, w hasThicknessTex
	float4 g_SubsurfaceTint; // @legacy ps:c12
	// rgb backlight tint, w anisotropy rotation cos
	float4 g_BacklightTint; // @legacy ps:c13
	// x anisotropy rotation sin, y halfLambert (model), z legacy Phong bits (1 Phong, 2 exponent texture, 4 mask = base alpha, 8 $shinyblood), w $blendmodulatetexture present (world)
	float4 g_Misc; // @legacy ps:c14
	// rgb $detailtint (world: raw, models: linear), w $detailblendfactor
	float4 g_PbrDetail; // @legacy ps:c30
	// x 1: $nodiffusebumplighting (diffuse from the flat lightmap plane and the vertex normal; the normal map shades reflections only)
	// y 1: legacy-replacement material gloss (roughness = 1 - environment mask; the mask no longer scales the reflection)
	// z 1 (world): $basetexture2 layer; w 1 (world): legacy-replacement material (LightmappedGeneric / WorldVertexTransition)
	float4 g_PbrFlags2; // @legacy ps:c31
	// World: x 1 $maskedblending (layer blend = 0.5, or $blendmodulatetexture.g, instead of the vertex alpha), y $alpha2 factor (1 unless
	// $alpha2 > 0), z 1 $bumpmap2 layer, w 1 $bumpmask (two scrolling normal maps under a static mask)
	float4 g_PbrBlend; // @legacy ps:c32
	// World: the texture transform hlsl/lightmappedgeneric_vs51.fxc keeps in one register for the $envmapmask texture and the second
	// normal map of $bumpmask: $envmapmasktransform when the material has an $envmapmask texture, else $bumptransform2. Rows (a b _ tx)
	// and (c d _ ty), applied to the untransformed UV in the pixel shader.
	float4 g_PbrMaskTransform[2]; // @legacy ps:c33
	// L4D2 model Phong tint/boost (xyz linear tint, w boost).
	float4 g_L4D2Phong; // @legacy ps:c35
	// L4D2 Phong Fresnel minimum/maximum/exponent (xyz); w is explicit $phongexponent override (0 = exponent-map R).
	float4 g_L4D2PhongRanges; // @legacy ps:c36
	// L4D2 blend-tint, modulation, SSBump math-fix and self-illum-mask controls.
	float4 g_L4D2Controls; // @legacy ps:c37
	// L4D2 luminance Phong mask, flashlight-no-Lambert, model diffuse exponent and albedo-tint opt-in.
	float4 g_L4D2Model; // @legacy ps:c38
	// L4D2 detail blend mode (world/model), y $envmapfresnel, z $shinybloodexponent (model Phong bit 8).
	float4 g_L4D2World; // @legacy ps:c39
	// Per-draw enhanced model local-light selection and folded directional irradiance; world draws
	// reuse .x as the r_world_local_specular cap and .y as r_world_baked_specular (the two draw
	// classes never share a shader).
	float4 g_ModelLocalIndices; // @legacy ps:c40
	float4 g_ModelLocalAmbient[6]; // @legacy ps:c41
	// INFECTED (L4D2 Infected materials, infected_ps20b.fxc semantics). x/y $bloodmaskrange, z $cutouttexturebias,
	// w 1 = palette variation (0 = $disablevariation)
	float4 g_PbrInfectedGrad; // @legacy ps:c47
	// rgb $bloodcolor, w 1 = wound cutouts enabled
	float4 g_PbrInfectedBlood; // @legacy ps:c48
	// xy blood-pattern sheet quadrant offset, zw skin / clothing palette row v coordinates (per draw)
	float4 g_PbrInfectedPalette; // @legacy ps:c49
	// rgb $eyeglowcolor, w $bloodspecboost
	float4 g_PbrInfectedEyeGlow; // @legacy ps:c50
	// x 2 * burn strength (per draw), y 1 = burn map, z 1 = detail map, w 1 = eye glow
	float4 g_PbrInfectedFeatures; // @legacy ps:c51
	// wound atlas regions (scale xy, bias zw) of the two wound packets (per draw)
	float4 g_PbrInfectedWoundUV1; // @legacy ps:c52
	float4 g_PbrInfectedWoundUV2; // @legacy ps:c53
	// Phong exponents: x detail, y skin, z default, w blood
	float4 g_PbrInfectedSpecPowers; // @legacy ps:c54
	// x 1 = $shinyblood, y $shinybloodexponent
	float4 g_PbrInfectedShiny; // @legacy ps:c55
	// xyz the camera position pbr_model_vs51 measured toEye from: the pixel stage rebuilds the world position as
	// eye - toEye instead of interpolating it
	float4 g_PbrModelEyePos; // @legacy ps:c56
	// x enabled, y world-space trace length, z maximum trace steps (runtime r_pbr_nms controls)
	float4 g_PbrNMS; // @legacy ps:c57
};
#endif

#if defined( DX12_STAGE_VERTEX )
cbuffer PBRMaterialVS : register( b2, space1 )
{
	// VERTEX_SHADER_SHADER_SPECIFIC_CONST_0/1
	float4 g_BaseTransform[2]; // @legacy vs:c48
	float4 g_BumpTransform[2]; // @legacy vs:c50
	float4 g_DetailTransform[2]; // @legacy vs:c52
	// world: $blendmodulatetexture transform
	float4 g_BlendTransform[2]; // @legacy vs:c54
	// hardware morph (SetHWMorphVertexShaderState)
	float3 g_MorphTargetTextureDim; // @legacy vs:c14
	float4 g_MorphSubrect; // @legacy vs:c15
	// x 1: $vertexcolor (the mesh COLOR stream scales albedo and alpha)
	float4 g_PbrVertexColor; // @legacy vs:c56
	// L4D2 tree sway (VERTEX_SHADER_SHADER_SPECIFIC_CONST_13..17; c58 onward holds cModel): time/wind, static
	// parameters, dimensions, speed/intensity and wind interpolation.
	float4 g_TreeSwayParams0; // @legacy vs:c217
	float4 g_TreeSwayParams1; // @legacy vs:c218
	float4 g_TreeSwayParams2; // @legacy vs:c219
	float4 g_TreeSwayParams3; // @legacy vs:c220
	float4 g_TreeSwayParams4; // @legacy vs:c221
	// INFECTED wound ellipsoids in model space (infected_vs20.fxc): center, look (w mapping scale), up, side (w on the
	// second packet: cull type) per packet, then the wound UV scale and bias (per draw).
	float4 g_PbrInfectedWound1[4]; // @legacy vs:c222
	float4 g_PbrInfectedWound2[4]; // @legacy vs:c226
	float4 g_PbrInfectedWoundUVScale; // @legacy vs:c230
	float4 g_PbrInfectedWoundUVBias; // @legacy vs:c231
};
#endif

// Two-row texture transform (a b _ tx / c d _ ty) applied to a mesh UV.
float2 PBR_TransformUV( float2 uv, float4 transform[2] )
{
	return float2( dot( uv, transform[0].xy ) + transform[0].w, dot( uv, transform[1].xy ) + transform[1].w );
}

#endif
