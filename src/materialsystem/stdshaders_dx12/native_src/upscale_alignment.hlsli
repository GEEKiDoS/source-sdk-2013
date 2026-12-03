// Map a resolved output sample to its nearest jittered render-grid sample.
cbuffer Alignment : register(b0, space1)
{
    float4 gSize; // output width/height, input width/height
    float4 gRasterOffset;
};

int3 RenderSample(uint2 pixel)
{
    float2 input = (pixel + 0.5) * (gSize.zw / gSize.xy) + gRasterOffset.xy;
    return int3(clamp(floor(input), 0.0, gSize.zw - 1.0), 0);
}
