// Shared raster metrics and history sampling for SMAA T2x and TAAU.
cbuffer SmaaParams : register(b0, space1)
{
    float4 gMetrics;
#ifdef UPSCALE_TEMPORAL_CONSTANTS
    float2 gJitter;
    float gCameraNear, gCameraFar;
    float gReset, gSubsample, gDepthInverted;
    float gRenderWidth;
#ifdef UPSCALE_RENDER_SIZE
    float4 gRender;
#define gRenderHeight gRender.x
#endif
#endif
};
SamplerState LinearSampler : register(s1);
int2 ClampedPixel(int2 p) { return clamp(p, int2(0, 0), int2(gMetrics.zw) - 1); }
// Catmull-Rom history fetch from five bilinear taps (the four corner taps of the 4x4 kernel dropped): reprojection
// under motion stays sharp instead of losing a bilinear blur every frame.
float4 SampleHistoryCatmullRom(Texture2D<float4> history, float2 uv)
{
    float2 position = uv * gMetrics.zw;
    float2 center = floor(position - 0.5) + 0.5;
    float2 f = position - center;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 uv0 = (center - 1.0) * gMetrics.xy;
    float2 uv3 = (center + 2.0) * gMetrics.xy;
    float2 uv12 = (center + w2 / w12) * gMetrics.xy;
    float4 result = history.SampleLevel(LinearSampler, float2(uv12.x, uv0.y), 0) * (w12.x * w0.y)
                  + history.SampleLevel(LinearSampler, float2(uv0.x, uv12.y), 0) * (w0.x * w12.y)
                  + history.SampleLevel(LinearSampler, uv12, 0) * (w12.x * w12.y)
                  + history.SampleLevel(LinearSampler, float2(uv3.x, uv12.y), 0) * (w3.x * w12.y)
                  + history.SampleLevel(LinearSampler, float2(uv12.x, uv3.y), 0) * (w12.x * w3.y);
    float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return result / weight;
}
