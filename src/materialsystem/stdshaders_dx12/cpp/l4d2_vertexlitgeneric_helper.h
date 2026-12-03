// L4D2 material parameters and native DX12 pass entry points.
#pragma once

#include "vertexlitgeneric_dx9_helper.h"

void InitParamsL4D2VertexLitGeneric( CBaseVSShaderDX12 *shader, IMaterialVar **params, const char *materialName,
	bool vertexLit, const VertexLitGeneric_DX9_Vars_t &info );
void InitL4D2VertexLitGeneric( CBaseVSShaderDX12 *shader, IMaterialVar **params, bool vertexLit,
	const VertexLitGeneric_DX9_Vars_t &info );
void DrawL4D2VertexLitGeneric( CBaseVSShaderDX12 *shader, IMaterialVar **params, IShaderDynamicAPI *api,
	IShaderShadow *shadow, bool vertexLit, const VertexLitGeneric_DX9_Vars_t &info,
	VertexCompressionType_t compression, CBasePerMaterialContextData **context );
