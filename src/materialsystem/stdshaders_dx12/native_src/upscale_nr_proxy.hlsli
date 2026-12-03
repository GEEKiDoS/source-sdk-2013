// Map scene-linear HDR to the model's display-referred sRGB proxy and back.
cbuffer NRProxy : register(b0, space1)
{
    float4 gImage; // width, height, paper white, curve
#ifndef NR_ENCODE_ONLY
    float4 gEdit; // strength, chroma strength, limit, apply model
    float4 gCompare; // debug view, comparison, split position, zoom
    float4 gOptions; // swap sides
#endif
};

float3 ToSRGB(float3 c)
{
    return lerp(12.92 * c, 1.055 * pow(c, 1.0 / 2.4) - 0.055, step(0.0031308, c));
}

float3 FromSRGB(float3 c)
{
    return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c));
}

float3 EncodeProxy(float3 hdr)
{
    float3 x = max(hdr, 0.0) / gImage.z;
    if (gImage.w == 1 || gImage.w == 2)
        x /= sqrt(1 + x * x);
    else if (gImage.w >= 3)
        x = x * (1 + 0.4 * x) / (1 + x + 0.4 * x * x);
    else
        x /= 1 + x;
    return ToSRGB(saturate(x));
}

float3 DecodeProxy(float3 proxy)
{
    float3 x = min(FromSRGB(saturate(proxy)), 1.0 - 1.0 / 4096.0);
    float3 remaining = 1 - x;
    if (gImage.w == 1 || gImage.w == 2)
        x /= sqrt(remaining * (1 + x));
    else if (gImage.w >= 3)
        x = 2 * x / (remaining + sqrt(remaining * (remaining + 1.6 * x)));
    else
        x /= remaining;
    return x * gImage.z;
}
