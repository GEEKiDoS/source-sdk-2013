// The ordinary and instanced DepthWrite passes consume the same material constant layout.
cbuffer depthwrite_vs20 : register( b2, space1 )
{
	float4 g_vTreeSwayParams0; // @legacy vs:c50
	float4 g_vTreeSwayParams1; // @legacy vs:c51
	float4 g_vTreeSwayParams2; // @legacy vs:c52
	float4 g_vTreeSwayParams3; // @legacy vs:c53
	float3 cMorphTargetTextureDim; // @legacy vs:c54
	float4 cMorphSubrect; // @legacy vs:c55
	float4 g_vTreeSwayParams4; // @legacy vs:c57
};

#if TREESWAY
#define g_flTime                 g_vTreeSwayParams0.x
#define g_vWindDir               g_vTreeSwayParams0.yz
#define g_flScrumbleFalloffCurve g_vTreeSwayParams1.x
#define g_flSwayFalloffCurve     g_vTreeSwayParams1.y
#define g_flScrumbleSpeed        g_vTreeSwayParams1.z
#define g_flFastSwaySpeedScale   g_vTreeSwayParams1.w
#define g_flHeight               g_vTreeSwayParams2.x
#define g_flStartHeight          g_vTreeSwayParams2.y
#define g_flRadius               g_vTreeSwayParams2.z
#define g_flStartRadius          g_vTreeSwayParams2.w
#define g_flSwaySpeed            g_vTreeSwayParams3.x
#define g_flSwayIntensity        g_vTreeSwayParams3.y
#define g_flScrumbleWaveCount    g_vTreeSwayParams3.z
#define g_flScrumbleIntensity    g_vTreeSwayParams3.w
#define g_flWindSpeedLerpStart   g_vTreeSwayParams4.x
#define g_flWindSpeedLerpEnd     g_vTreeSwayParams4.y
#endif
