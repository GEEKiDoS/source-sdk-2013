#pragma once

#include "shaderapi/ishaderapidx12lighting.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "shaderapi/projected_light_scene_dx12.h"

inline void BindDX12ProjectedLights( IShaderDynamicAPI *api )
{
	static IShaderDynamicDX12 *const native = GetShaderDynamicDX12( api );
	if ( !native ) return;
	const auto &names = ProjectedLightSceneNames();
	native->BindPixelSceneBuffer( DX12_PBR_T_LIGHTS, DX12_PBR_REGISTER_SPACE, names.table );
	for ( unsigned i = 0; i < DX12_PBR_MAX_PROJECTED_LIGHTS; ++i )
	{
		native->BindPixelSceneTexture( DX12_PBR_T_COOKIE_FIRST + i, DX12_PBR_REGISTER_SPACE, names.cookies[i] );
		native->BindPixelSceneTexture( DX12_PBR_T_DEPTH_FIRST + i, DX12_PBR_REGISTER_SPACE, names.depths[i] );
	}
}
