cbuffer FixedFunctionPSFloat : register(b0)
{
    float4 pc[30];
};
cbuffer FixedFunctionPSState : register(b1)
{
    uint pixelFlags;
    uint enabledStages;
    uint highresStages;
    uint stageCount;
    uint4 stageState[4];
};

#if PIPE
Texture2D<float4> fixedTextures[16] : register(t0);
#if TYPED_TEXTURES
// These read the same 16 descriptors as t0-t15 through aliased root ranges.
TextureCube<float4> fixedCubes[16] : register(t16);
Texture3D<float4> fixedVolumes[16] : register(t32);
#endif
SamplerState fixedSamplers[16] : register(s0);

float4 SampleStage(uint stage, uint type, float4 uv)
{
#if TYPED_TEXTURES
    [branch] if (type == 2) return fixedCubes[stage].Sample(fixedSamplers[stage], uv.xyz);
    [branch] if (type == 3) return fixedVolumes[stage].Sample(fixedSamplers[stage], uv.xyz);
#endif
    return fixedTextures[stage].Sample(fixedSamplers[stage], uv.xy);
}
#endif

struct PSIn
{
    float4 pos : SV_Position;
#if FLAT
    nointerpolation
#endif
    float4 color : COLOR0;
    float4 specular : COLOR1;
    float4 uv[8] : TEXCOORD0;
#if HIGHRES
    nointerpolation float4 baseUVFlat : TEXCOORD12;
    float4 worldPosition : TEXCOORD13;
    float4 worldNormal : TEXCOORD14;
    float4 baseUV : TEXCOORD15;
#endif
};

#if PIPE == 2
// Operands and operators match ShaderTexArg_t and ShaderTexOp_t.
float4 Argument(uint arg, float4 sampled, float4 prev, float4 color, float4 specular)
{
    switch (arg)
    {
        case 0: return sampled;
        case 1: return color;
        case 2: return specular;
        case 3: return pc[0];
        case 4: return prev;
        case 7: return sampled.aaaa;
        case 8: return 1 - sampled.aaaa;
        case 9: return 1;
        default: return 0;
    }
}

float4 Combine(uint code, float4 sampled, float4 prev, float4 color, float4 specular)
{
    float4 a = Argument((code >> 4) & 15, sampled, prev, color, specular);
    float4 b = Argument((code >> 8) & 15, sampled, prev, color, specular);
    switch (code & 15)
    {
        case 0: return a * b;
        case 1: return a * b * 2;
        case 2: return a * b * 4;
        case 3: return a;
        case 4: return b;
        case 6: return a + b;
        case 7: return a - b;
        case 8: return (a + b - 0.5) * 2;
        case 9: return a * pc[0].a + b * (1 - pc[0].a);
        case 10: return a * sampled.a + b * (1 - sampled.a);
        case 11: return a * prev.a + b * (1 - prev.a);
        case 12: return float4((a * b).rgb + a.a, a.a);
        case 13: return float4(((1 - a) * b).rgb + a.a, a.a);
        case 14: return dot(a.rgb * 2 - 1, b.rgb * 2 - 1).xxxx;
        default: return prev;
    }
}
#endif

#if COVERAGE == 2
[earlydepthstencil]
#endif
float4 main(PSIn i
#if HIGHRES
    , bool front : SV_IsFrontFace
#endif
) : SV_Target
{
    float4 prev = i.color;
    if (pixelFlags & 1) prev.rgb *= pc[0].rgb;
    if (pixelFlags & 2)
    {
        prev.a = 1;
        if (pixelFlags & 4) prev.a *= i.color.a;
        if (pixelFlags & 8) prev.a *= pc[0].a;
    }
#if HIGHRES
    HlightReceiver hlr = HighresLightmap_Begin(i.baseUV.xy, i.baseUVFlat.xy);
    float3 highresNormal = dot(i.worldNormal.xyz, i.worldNormal.xyz) > 1e-12 ? normalize(i.worldNormal.xyz)
        : normalize(cross(ddx(i.worldPosition.xyz), ddy(i.worldPosition.xyz))) * (front ? 1 : -1);
    ShadowMapReceiver smr = ShadowMap_BeginReceiver(i.worldPosition.xyz, highresNormal, i.pos.xy);
    ShadowMap_SetBakedSun(smr, hlr.sun, hlr.sunDilated);
    ShadowMap_SetBakedFace(smr, hlr.faceId, hlr.q, hlr.localVisibilityEligible, hlr.bakedDirectEligible, hlr.unbakedLocalRange);
    ShadowMapDirect fixedDirect = ShadowMap_GatherDirect(smr, ShadowMap_ShadeLambert(highresNormal));
    float3 fixedDirectRGB = 0;
#endif
#if PIPE
    [loop] for (uint stage = 0; stage < stageCount; ++stage)
    {
        uint state = stageState[stage / 4][stage % 4];
        uint bit = 1u << stage;
        bool enabled = (enabledStages & bit) != 0;
        bool textureAlpha = (state & (1u << 26)) != 0;
#if PIPE == 1
        if (!enabled && !textureAlpha) continue;
#endif
        float4 sampled = 1;
        [branch] if (enabled)
        {
            float4 uv = i.uv[stage % 8];
#if HIGHRES
            switch (stage)
            {
                case 12: uv = i.baseUVFlat; break;
                case 13: uv = i.worldPosition; break;
                case 14: uv = i.worldNormal; break;
                case 15: uv = i.baseUV; break;
            }
#endif
            sampled = SampleStage(stage, (state >> 24) & 3, uv);
#if HIGHRES
            if (highresStages & bit) sampled = HighresLightmap_Plane(hlr, 0, sampled);
#endif
        }
#if HIGHRES
        float3 sampledDirect = (highresStages & bit) ? fixedDirect.diffuse * hlr.valid : 0;
#endif
#if PIPE == 2
        if ((state & 15) != 5)
        {
            float3 nativeColor = Combine(state, sampled, prev, i.color, i.specular).rgb;
#if HIGHRES
            float4 combinedSample = float4(sampled.rgb + sampledDirect, sampled.a);
            float4 combinedPrev = float4(prev.rgb + fixedDirectRGB, prev.a);
            fixedDirectRGB = Combine(state, combinedSample, combinedPrev, i.color, i.specular).rgb - nativeColor;
#endif
            prev.rgb = nativeColor;
        }
        if (((state >> 12) & 15) != 5)
            prev.a = Combine(state >> 12, sampled, prev, i.color, i.specular).a;
#else
        if (enabled)
        {
            float overbright = float(1u << ((state >> 27) & 3));
#if HIGHRES
            fixedDirectRGB = fixedDirectRGB * sampled.rgb + (prev.rgb + fixedDirectRGB) * sampledDirect;
            if (cHlightRoute.x != 0) overbright = 1;
#endif
            prev.rgb *= sampled.rgb * overbright;
            if (!(pixelFlags & 2) || textureAlpha) prev.a *= sampled.a;
        }
#endif
#if HIGHRES
        if (cHlightRoute.x != 0) prev.a = saturate(prev.a);
        else
#endif
            prev = saturate(prev);
    }
#endif
#if COVERAGE == 1
    float alpha8 = floor(saturate(prev.a) * 255 + 0.5);
    float ref8 = floor(saturate(pc[1].a) * 255 + 1e-5);
    switch ((pixelFlags >> 6) & 7)
    {
        case 0: clip(-1); break;
        case 1: clip(ref8 - alpha8 - 0.5); break;
        case 2: clip(0.5 - abs(alpha8 - ref8)); break;
        case 3: clip(ref8 - alpha8 + 0.5); break;
        case 4: clip(alpha8 - ref8 - 0.5); break;
        case 5: clip(abs(alpha8 - ref8) - 0.5); break;
        case 6: clip(alpha8 - ref8 + 0.5); break;
    }
#endif
#if HIGHRES
    prev.rgb += fixedDirectRGB;
#endif
    if (pixelFlags & 16) prev.rgb += i.specular.rgb;
    if (pixelFlags & 32)
    {
        float ndcDepth = i.pos.z;
        float eyeDepth = abs((pc[2].y - ndcDepth * pc[2].w) / max(abs(ndcDepth * pc[2].z - pc[2].x), 1e-6));
        float fogFactor = max(1 - pc[28].w, saturate((pc[28].y - eyeDepth) * pc[28].z));
        prev.rgb = lerp(pc[29].rgb, prev.rgb, fogFactor);
    }
#if HIGHRES
    return HighresLightmap_Finish(cHlightRoute.x != 0 ? prev : saturate(prev));
#else
    return saturate(prev);
#endif
}
