//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Snapshot state and offline fixed-function shader selection.
//
//=============================================================================//

#ifndef FIXED_FUNCTION_DX12_H
#define FIXED_FUNCTION_DX12_H
#pragma once

#include "shaderapi/ishadershadow.h"
#include <cstdint>

namespace shaderapidx12
{
// The same effective coverage contract gates named and fixed-function UAV receivers.
inline bool CanUseEarlyDepthDX12( bool alphaTest, bool snapshotAlphaToCoverage, bool drawAlphaToCoverage )
{
	return !alphaTest && !snapshotAlphaToCoverage && !drawAlphaToCoverage;
}

struct FixedFunctionStateDX12
{
	unsigned drawFlags = SHADER_DRAW_POSITION;
	int texCoordCount = 0;
	bool textureEnabled[16] = {}, texgen[16] = {}, textureAlpha[16] = {};
	float overbright[16] = {};
	ShaderTexGenParam_t texgenParam[16] = {};
	ShaderTexOp_t colorOp[16] = {}, alphaOp[16] = {};
	ShaderTexArg_t colorArg1[16] = {}, colorArg2[16] = {}, alphaArg1[16] = {}, alphaArg2[16] = {};
	bool customPipe = false, lighting = false, specular = false, vertexBlend = false, constantColor = false, alphaPipe = false, constantAlpha = false, vertexAlpha = false;
	bool alphaTest = false;
	ShaderAlphaFunc_t alphaFunction = SHADER_ALPHAFUNC_GEQUAL;
	ShaderMaterialSource_t materialSource = SHADER_MATERIALSOURCE_MATERIAL;
	ShaderFogMode_t fogMode = SHADER_FOGMODE_DISABLED;
};

struct FixedFunctionVertexUniformsDX12
{
	uint32_t flags;
	uint32_t texgen[8]; // Stored in the spare .w of each texture transform's flags.
};

struct FixedFunctionPixelUniformsDX12
{
	uint32_t flags, enabledStages, highresStages, stageCount;
	uint32_t stages[16];
};

static_assert( sizeof( FixedFunctionPixelUniformsDX12 ) == 80 );

struct FixedFunctionComboDX12
{
	const char *name;
	int index;
};

FixedFunctionComboDX12 FixedFunctionVertexComboDX12( const FixedFunctionStateDX12 &state, VertexFormat_t format, bool highres );
FixedFunctionComboDX12 FixedFunctionPixelComboDX12( const FixedFunctionStateDX12 &state, uint32_t textureTypes,
    uint32_t highresMask, bool flatShade, bool earlyDepth );
FixedFunctionVertexUniformsDX12 FixedFunctionVertexUniforms( const FixedFunctionStateDX12 &state, VertexFormat_t format );
FixedFunctionPixelUniformsDX12 FixedFunctionPixelUniforms( const FixedFunctionStateDX12 &state, uint32_t textureTypes, uint32_t highresMask );
} // namespace shaderapidx12

#endif // FIXED_FUNCTION_DX12_H
