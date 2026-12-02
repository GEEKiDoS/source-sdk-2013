// Legacy forward SSR camera. The volumetric passes now use their own material parameters.
#ifndef SCREENSPACE_VIEW_HLSLI
#define SCREENSPACE_VIEW_HLSLI

cbuffer DX12ScreenSpaceView : register( b0, space6 )
{
	row_major float4x4 cScreenWorldToClip;   // native-aligned scene world-to-clip, also used by forward SSR
	row_major float4x4 cScreenClipToWorld;   // scene inverse, or VM world-to-clip in the forward viewmodel binding
	float4 cScreenEyeLength;                 // eye xyz, forward SSR ray length
	float4 cScreenForwardThickness;          // unit camera forward xyz, forward SSR depth thickness
	float4 cScreenViewport;                  // scene-pixel x, y, width, height
	uint4 cScreenControl;                    // legacy enable, scene sample count or AO dimensions, steps or forward flags, SSR capture
	float4 cScreenDepth;                     // depth clear, normal bias, first ray distance, edge fade pixels
	float4 cScreenContactParams;             // Bend surface thickness fraction, edge threshold, contrast, sun mask valid
	float4 cScreenContactDepth;              // receiver projection and valid raw depth range
	uint4 cScreenContactLights;              // 1 + lightId of the local light whose mask is at t8 + i; 0 none
	uint4 cScreenContactControl;             // mask scope 0 off 1 world 2 viewmodel, samples, trace pixels, debug
};

// Absolute scene pixel -> world position for a native depth value, through the native-aligned camera.
float3 Screen_PixelToWorld( float2 scenePixel, float depth )
{
	float2 local = ( scenePixel - cScreenViewport.xy ) / cScreenViewport.zw;
	float4 clip = float4( local.x * 2.0 - 1.0, 1.0 - local.y * 2.0, depth, 1.0 );
	float4 world = mul( cScreenClipToWorld, clip );
	return world.xyz / world.w;
}

// Positive camera-forward distance of a world position.
float Screen_ViewDepth( float3 positionWS )
{
	return dot( positionWS - cScreenEyeLength.xyz, cScreenForwardThickness.xyz );
}

#endif // SCREENSPACE_VIEW_HLSLI
