// Shared pass inputs copied at the recording position, without backend objects in client packets.
#pragma once

#include "imatgpu_dx12.h"
#include "mathlib/vmatrix.h"
#include "shaderapi/ishaderapidx12lighting.h"
#include "shaderapi/ishaderapidx12screenspace.h"
#include <cstring>

constexpr int kSceneLocalContacts = 4;

struct ProjectedLightDX12
{
	DX12ProjectedLightDesc light;
	ITexture *cookie, *depth;
	int cookieFrame;
};

struct ContactViewDX12
{
	VMatrix worldToClip;
	float towardSun[4], origins[kSceneLocalContacts][4];
	uint32 lightIds[kSceneLocalContacts];
	float visual[4], depthRange[2];
	int x, y, width, height, samples, count;
	bool sun;
};

struct ContactMasksDX12
{
	ShaderAPITextureHandle_t sun;
	ShaderAPITextureHandle_t local[kSceneLocalContacts];
	uint32 lightIds[kSceneLocalContacts]; // Light ID + 1; zero denotes an unused mask.
};

struct BounceViewDX12
{
	DX12ScreenSpaceViewConstants camera;
	uint64 frame;
	float scale, exposure;
	bool debug;
};

struct BounceMeasureConstantsDX12
{
	float clipToWorld[16], worldToClip[16], worldToLight[16];
	float originFar[4], colorConst[4], attenuation[4], viewport[4], eyeExposure[4], settings[4];
};

static_assert( sizeof( BounceMeasureConstantsDX12 ) == 288 );

inline BounceMeasureConstantsDX12 MakeBounceConstants( const BounceViewDX12 &view,
    const DX12ProjectedLightDesc &light, bool useHistory )
{
	BounceMeasureConstantsDX12 cb{};
	memcpy( cb.clipToWorld, view.camera.clipToWorld, sizeof( cb.clipToWorld ) );
	memcpy( cb.worldToClip, view.camera.worldToClip, sizeof( cb.worldToClip ) );
	memcpy( cb.worldToLight, light.worldToTexture, sizeof( cb.worldToLight ) );
	memcpy( cb.originFar, light.origin, sizeof( light.origin ) );
	cb.originFar[3] = light.farZ;
	memcpy( cb.colorConst, light.color, sizeof( light.color ) );
	cb.colorConst[3] = light.constantAttn;
	cb.attenuation[0] = light.linearAttn;
	cb.attenuation[1] = light.quadraticAttn;
	memcpy( cb.viewport, view.camera.viewport, sizeof( cb.viewport ) );
	memcpy( cb.eyeExposure, view.camera.eyeLength, 3 * sizeof( float ) );
	cb.eyeExposure[3] = view.exposure;
	cb.settings[0] = view.scale;
	cb.settings[1] = useHistory ? 1.f : 0.f;
	cb.settings[2] = view.camera.depth[0];
	cb.settings[3] = view.debug ? 1.f : 0.f;
	return cb;
}
