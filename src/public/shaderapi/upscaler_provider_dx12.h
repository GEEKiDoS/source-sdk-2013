// SDK entry points for the client's ordered external-command packets.
#pragma once

#include "shaderapi/shaderpass_dx12.h"

#define UPSCALER_PROVIDER_DX12_INTERFACE_VERSION "UpscalerProviderDX12_001"

namespace UpscalerProviderDX12
{
constexpr uint32 ShaderReadState = 0xc0u;
constexpr uint32 UnorderedAccessState = 0x08u;
// Fixed clean-room NR reduction chosen for the minimum supported model extent and stable cost.
constexpr uint32 NrDownsample = 4;

enum TemporalTexture : uint32
{
	SceneColor, SceneDepth, TypedDepth, Velocity, TypedVelocity, Output, Diffuse, Specular, NormalRoughness,
	HitDistance, TemporalTextureCount
};

struct Temporal
{
	uint32 width, height, renderWidth, renderHeight;
	float jitter[2], cameraNear, cameraFar, fovY, frameTimeMs;
	bool reset;
	float worldToView[16], viewToClip[16];
};

enum NrTexture : uint32 { Proxy, NrDepth, NrVelocity, Answer, NrTextureCount };
struct Neural
{
	uint32 layer, width, height;
	bool depthInverted, reset;
};

struct EntryPoints
{
	ExternalCommandFnDX12 temporal, neural;
};
}
