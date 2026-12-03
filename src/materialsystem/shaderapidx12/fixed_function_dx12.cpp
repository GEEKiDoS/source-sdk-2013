//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Selects prebuilt fixed-function shaders and packs their uniforms.
//
//=============================================================================//

#include "fixed_function_dx12.h"
#include "../stdshaders_dx12/generated/inc/fixed_function_vs51.inc"
#include "../stdshaders_dx12/generated/inc/fixed_function_ps51.inc"
#include "../stdshaders_dx12/generated/inc/fixed_function_highres_ps51.inc"

namespace shaderapidx12
{
namespace
{
constexpr unsigned kFixedSamplers = 16;
static_assert( VERTEX_MAX_TEXTURE_COORDINATES == 8 );

unsigned StageCount( const FixedFunctionStateDX12 &state )
{
	if ( state.customPipe )
		return static_cast<unsigned>( clamp( state.texCoordCount, 0, static_cast<int>( kFixedSamplers ) ) );
	unsigned count = kFixedSamplers;
	while ( count && !state.textureEnabled[count - 1] && !state.textureAlpha[count - 1] )
		--count;
	return count;
}

uint32_t Operation( ShaderTexOp_t op, ShaderTexArg_t a, ShaderTexArg_t b )
{
	return static_cast<uint32_t>( op ) | ( static_cast<uint32_t>( a ) << 4 ) | ( static_cast<uint32_t>( b ) << 8 );
}

template <typename Combo>
int PixelIndex( int pipe, bool typedTextures, bool flatShade, int coverage )
{
	Combo combo;
	combo.SetPIPE( pipe );
	combo.SetTYPED_TEXTURES( typedTextures );
	combo.SetFLAT( flatShade );
	combo.SetCOVERAGE( coverage );
	return combo.GetIndex();
}
} // namespace

FixedFunctionComboDX12 FixedFunctionVertexComboDX12( const FixedFunctionStateDX12 &state, VertexFormat_t format, bool highres )
{
	const bool skin = state.vertexBlend && NumBoneWeights( format );
	const bool normal = ( format & VERTEX_NORMAL ) != 0;
	const int inputs = ( normal ? 1 : 0 ) | ( ( format & VERTEX_COLOR ) && ( state.drawFlags & SHADER_DRAW_COLOR ) ? 2 : 0 ) |
	    ( format & VERTEX_SPECULAR ? 4 : 0 ) | ( skin ? 8 : 0 );
	int texcoords = VERTEX_MAX_TEXTURE_COORDINATES;
	while ( texcoords && !TexCoordSize( texcoords - 1, format ) )
		--texcoords;
	fixed_function_vs51_Static_Index combo;
	combo.SetINPUTS( inputs );
	combo.SetCOMPRESSED( ( skin || normal ) && ( format & VERTEX_FORMAT_COMPRESSED ) );
	combo.SetTEXCOORDS( texcoords );
	combo.SetHIGHRES( highres );
	return { "fixed_function_vs51", combo.GetIndex() };
}

FixedFunctionComboDX12 FixedFunctionPixelComboDX12( const FixedFunctionStateDX12 &state, uint32_t textureTypes,
    uint32_t highresMask, bool flatShade, bool earlyDepth )
{
	const unsigned count = StageCount( state );
	bool typedTextures = false;
	for ( unsigned stage = 0; stage < count; ++stage )
		if ( state.textureEnabled[stage] && ( ( textureTypes >> ( stage * 2 ) ) & 2u ) )
		{
			typedTextures = true;
			break;
		}
	const int pipe = count == 0 ? 0 : state.customPipe ? 2 :
	                                                     1;
	const int coverage = state.alphaTest ? 1 : earlyDepth ? 2 :
	                                                        0;
	if ( highresMask )
		return { "fixed_function_highres_ps51", PixelIndex<fixed_function_highres_ps51_Static_Index>( pipe, typedTextures, flatShade, coverage ) };
	return { "fixed_function_ps51", PixelIndex<fixed_function_ps51_Static_Index>( pipe, typedTextures, flatShade, coverage ) };
}

FixedFunctionVertexUniformsDX12 FixedFunctionVertexUniforms( const FixedFunctionStateDX12 &state, VertexFormat_t format )
{
	FixedFunctionVertexUniformsDX12 out{};
	if ( state.materialSource == SHADER_MATERIALSOURCE_COLOR2 && ( format & VERTEX_SPECULAR ) )
		out.flags = 2;
	else if ( ( state.materialSource == SHADER_MATERIALSOURCE_COLOR1 || !state.lighting ) && ( state.drawFlags & SHADER_DRAW_COLOR ) )
		out.flags = 1;
	out.flags |= ( state.lighting ? 4u : 0u ) | ( state.specular ? 8u : 0u ) | ( TexCoordSize( 1, format ) ? 16u : 0u );
	for ( unsigned stage = 0; stage < VERTEX_MAX_TEXTURE_COORDINATES; ++stage )
	{
		unsigned coord = stage;
		if ( stage < 4 )
		{
			if ( state.drawFlags & ( SHADER_DRAW_TEXCOORD0 << stage ) )
				coord = 0;
			else if ( state.drawFlags & ( SHADER_DRAW_LIGHTMAP_TEXCOORD0 << stage ) )
				coord = 1;
			else if ( state.drawFlags & ( SHADER_DRAW_SECONDARY_TEXCOORD0 << stage ) )
				coord = 2;
		}
		const ShaderTexGenParam_t mode = state.texgenParam[stage];
		const bool generate = state.texgen[stage] && ( mode == SHADER_TEXGENPARAM_EYE_LINEAR || ( format & VERTEX_NORMAL ) );
		out.texgen[stage] = ( generate ? static_cast<uint32_t>( mode ) << 4 : 0u ) | ( TexCoordSize( coord, format ) ? coord : 15u );
	}
	return out;
}

FixedFunctionPixelUniformsDX12 FixedFunctionPixelUniforms( const FixedFunctionStateDX12 &state, uint32_t textureTypes, uint32_t highresMask )
{
	FixedFunctionPixelUniformsDX12 out{};
	out.flags = ( state.constantColor ? 1u : 0u ) | ( state.alphaPipe ? 2u : 0u ) |
	    ( state.vertexAlpha && ( state.drawFlags & SHADER_DRAW_COLOR ) ? 4u : 0u ) | ( state.constantAlpha ? 8u : 0u ) |
	    ( state.specular ? 16u : 0u ) | ( state.fogMode != SHADER_FOGMODE_DISABLED ? 32u : 0u ) |
	    ( static_cast<uint32_t>( state.alphaFunction ) << 6 );
	out.highresStages = highresMask;
	out.stageCount = StageCount( state );
	for ( unsigned stage = 0; stage < out.stageCount; ++stage )
	{
		if ( state.textureEnabled[stage] )
			out.enabledStages |= 1u << stage;
		const unsigned overbright = state.overbright[stage] < 2.f ? 0 : state.overbright[stage] < 4.f ? 1 :
		                                                                                                2;
		out.stages[stage] = Operation( state.colorOp[stage], state.colorArg1[stage], state.colorArg2[stage] ) |
		    ( Operation( state.alphaOp[stage], state.alphaArg1[stage], state.alphaArg2[stage] ) << 12 ) |
		    ( ( ( textureTypes >> ( stage * 2 ) ) & 3u ) << 24 ) | ( state.textureAlpha[stage] ? 1u << 26 : 0u ) | ( overbright << 27 );
	}
	return out;
}
} // namespace shaderapidx12
