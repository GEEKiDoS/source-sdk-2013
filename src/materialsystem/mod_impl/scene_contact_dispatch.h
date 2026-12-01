// Build the same Bend waves for the native recorder and the temporary legacy comparison path.
#pragma once

#include "scene_effects.h"
#include "../stdshaders_dx12/native_src/bend_sss_cpu.h"

struct alignas( 16 ) BendShadowConstantsDX12
{
	float lightCoordinate[4];
	int waveOffset[2], viewportOrigin[2];
	float visual[4], depth[4];
	int dimensions[4];
};

static_assert( sizeof( BendShadowConstantsDX12 ) == 80 );

template <typename SendWave>
bool DispatchContactWaves( const ContactViewDX12 &view, const float lightPosition[4], SendWave sendWave )
{
	Vector4D lightProjection;
	Vector4DMultiply( view.worldToClip,
	    Vector4D( lightPosition[0], lightPosition[1], lightPosition[2], lightPosition[3] ), lightProjection );
	// Use the same limiting homogeneous coordinate for XY and Z at the horizon or on the camera plane.
	constexpr float kMinimumW = 0.000002f * 64.f;
	if ( fabsf( lightProjection.w ) < kMinimumW )
		lightProjection.w = lightProjection.w < 0.f ? -kMinimumW : kMinimumW;
	const int viewport[] = { view.width, view.height }, minBounds[] = { 0, 0 };
	const auto list = Bend::BuildDispatchList( lightProjection.Base(), viewport, minBounds, viewport, false, 64 );
	BendShadowConstantsDX12 cb{};
	memcpy( cb.lightCoordinate, list.LightCoordinate_Shader, sizeof( cb.lightCoordinate ) );
	cb.viewportOrigin[0] = view.x;
	cb.viewportOrigin[1] = view.y;
	memcpy( cb.visual, view.visual, sizeof( cb.visual ) );
	cb.depth[0] = view.depthRange[0];
	cb.depth[1] = view.depthRange[1];
	cb.depth[2] = 1.f;
	cb.dimensions[0] = view.width;
	cb.dimensions[1] = view.height;
	cb.dimensions[2] = view.samples;
	for ( int i = 0; i < list.DispatchCount; ++i )
	{
		const auto &wave = list.Dispatch[i];
		memcpy( cb.waveOffset, wave.WaveOffset_Shader, sizeof( cb.waveOffset ) );
		const GroupCount groups{ uint32( wave.WaveCount[0] ), uint32( wave.WaveCount[1] ), uint32( wave.WaveCount[2] ) };
		if ( !sendWave( ConstantBytes{ &cb, sizeof( cb ) }, groups ) )
			return false;
	}
	return list.DispatchCount > 0;
}
