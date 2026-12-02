// Camera and medium are material inputs, shared by the march, temporal and upsample draws.
// ShaderCompiler3 collects the material block's register annotations from .h files.
#ifndef VOLUMETRIC_VIEW_H
#define VOLUMETRIC_VIEW_H

cbuffer VolumetricView : register( b1, space1 )
{
	float4 gInverse0; // @legacy ps:c0
	float4 gInverse1; // @legacy ps:c1
	float4 gInverse2; // @legacy ps:c2
	float4 gInverse3; // @legacy ps:c3
	float4 gPrevious0; // @legacy ps:c4
	float4 gPrevious1; // @legacy ps:c5
	float4 gPrevious2; // @legacy ps:c6
	float4 gPrevious3; // @legacy ps:c7
	float4 cScreenViewport; // @legacy ps:c8
	float4 cScreenEyeLength; // @legacy ps:c9
	float4 cScreenForwardThickness; // @legacy ps:c10
	float4 cScreenDepth; // @legacy ps:c11
	float4 cVolumeMedium; // @legacy ps:c12
	float4 cVolumeSunMedium; // @legacy ps:c13
	float4 cVolumeBeamMedium; // @legacy ps:c14
	float4 gVolumeControl; // @legacy ps:c15
	float4 cVolumeOutputScale; // @legacy ps:c16
};
#define cScreenClipToWorld float4x4( gInverse0, gInverse1, gInverse2, gInverse3 )
#define cScreenWorldToClip float4x4( gPrevious0, gPrevious1, gPrevious2, gPrevious3 )
#define cVolumeControl uint4( gVolumeControl )

Texture2D<float> g_ScreenSceneDepth : register( t4 );
Texture2DMS<float> g_ScreenSceneDepthMS : register( t5 );

float3 Screen_PixelToWorld( float2 scenePixel, float depth )
{
	float2 local = ( scenePixel - cScreenViewport.xy ) / cScreenViewport.zw;
	float4 clip = float4( local.x * 2.0 - 1.0, 1.0 - local.y * 2.0, depth, 1.0 );
	float4 world = mul( cScreenClipToWorld, clip );
	return world.xyz / world.w;
}

float Screen_ViewDepth( float3 positionWS )
{
	return dot( positionWS - cScreenEyeLength.xyz, cScreenForwardThickness.xyz );
}
#endif
