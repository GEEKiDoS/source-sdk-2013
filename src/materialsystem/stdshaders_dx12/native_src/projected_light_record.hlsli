// Shared GPU record for the projected light table, matching DX12ProjectedLightDesc.
#ifndef PROJECTED_LIGHT_RECORD_HLSLI
#define PROJECTED_LIGHT_RECORD_HLSLI
struct PBRSpotGpu // 128 bytes
{
	row_major float4x4 worldToTexture;
	float4 originFar;  // origin, far Z
	float4 colorConst; // radiance, constant attenuation
	float4 attnShadow; // linear/quadratic attenuation, shadow attenuation, filter texels
	int4 slotsFlags;   // cookie slot, depth slot (-1 unshadowed), receiver flags, volumetric flags
};
#endif
