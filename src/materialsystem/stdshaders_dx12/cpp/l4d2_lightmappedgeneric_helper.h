// L4D2 material parameters and native DX12 pass entry points.
#pragma once

#include "lightmappedgeneric_dx9_helper.h"

void InitParamsL4D2LightmappedGeneric( CBaseVSShaderDX12 *shader, IMaterialVar **params, const char *materialName,
	const LightmappedGeneric_DX9_Vars_t &info );
void InitL4D2LightmappedGeneric( CBaseVSShaderDX12 *shader, IMaterialVar **params,
	const LightmappedGeneric_DX9_Vars_t &info );
void DrawL4D2LightmappedGeneric( CBaseVSShaderDX12 *shader, IMaterialVar **params, IShaderDynamicAPI *api,
	IShaderShadow *shadow, const LightmappedGeneric_DX9_Vars_t &info, CBasePerMaterialContextData **context );
