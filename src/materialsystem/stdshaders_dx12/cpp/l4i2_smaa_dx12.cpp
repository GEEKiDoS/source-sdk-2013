// L4I2 SMAA 1x compute passes (iryoku/smaa reference) for HUD render targets (the minimap). $pass selects
// 0 luma edge detection, 1 blending weights, 2 neighbourhood blending; $srctexture/$srctexture2/$srctexture3 are the
// pass inputs (see l4i2_smaa_cs51.fxc) and $dsttexture the output. $sizes = texture width/height and the processed
// rectangle width/height at the texture origin.
#include "BaseVSShaderDX12.h"
#include "dx12_compute_material_common.h"
#include "l4i2_smaa_cs51.inc"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

namespace
{
// Mirrors cbuffer L4I2SmaaConstants : register( b0, space1 ) in l4i2_smaa_cs51.fxc.
struct L4I2SmaaConstantsDX12
{
	float metrics[4];
	float extent[4];
};
static_assert( sizeof( L4I2SmaaConstantsDX12 ) == 8 * sizeof( float ), "L4I2 SMAA cbuffer layout mismatch" );

const int kSmaaThreadGroupSize = 8;
}

BEGIN_VS_SHADER( L4I2_SMAA, "L4I2 SMAA 1x compute passes" )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( PASS, SHADER_PARAM_TYPE_INTEGER, "0", "SMAA pass" )
		SHADER_PARAM( SRCTEXTURE, SHADER_PARAM_TYPE_TEXTURE, "", "Colour (passes 0, 2) or edges (pass 1)" )
		SHADER_PARAM( SRCTEXTURE2, SHADER_PARAM_TYPE_TEXTURE, "", "areaTex (pass 1) or blending weights (pass 2)" )
		SHADER_PARAM( SRCTEXTURE3, SHADER_PARAM_TYPE_TEXTURE, "", "searchTex (pass 1)" )
		SHADER_PARAM( DSTTEXTURE, SHADER_PARAM_TYPE_TEXTURE, "", "Destination texture" )
		SHADER_PARAM( SIZES, SHADER_PARAM_TYPE_VEC4, "[1 1 1 1]", "Texture size and processed rectangle size" )
	END_SHADER_PARAMS

	SHADER_FALLBACK
	{
		return 0;
	}

	SHADER_INIT
	{
		// The client names render targets / procedural tables in the material key values.
		const int nTextures[4] = { SRCTEXTURE, SRCTEXTURE2, SRCTEXTURE3, DSTTEXTURE };
		for ( int i = 0; i < 4; ++i )
		{
			if ( params[nTextures[i]]->IsDefined() )
				LoadTexture( nTextures[i] );
		}
	}

	SHADER_DRAW
	{
		DYNAMIC_STATE
		{
			const int nPass = clamp( params[PASS]->GetIntValue(), 0, 2 );
			const float *pSizes = params[SIZES]->GetVecValue();

			L4I2SmaaConstantsDX12 constants = {};
			constants.metrics[0] = 1.0f / MAX( pSizes[0], 1.0f );
			constants.metrics[1] = 1.0f / MAX( pSizes[1], 1.0f );
			constants.metrics[2] = pSizes[0];
			constants.metrics[3] = pSizes[1];
			constants.extent[0] = pSizes[2];
			constants.extent[1] = pSizes[3];

			l4i2_smaa_cs51_Static_Index staticIndex;
			staticIndex.SetPASS( nPass );
			l4i2_smaa_cs51_Dynamic_Index dynamicIndex;

			ShaderAPIDX12ComputeDispatch_t dispatch = {};
			dispatch.m_pShaderName = "l4i2_smaa_cs51";
			dispatch.m_nStaticIndex = staticIndex.GetIndex();
			dispatch.m_nDynamicIndex = dynamicIndex.GetIndex();
			dispatch.m_pConstants = &constants;
			dispatch.m_nConstantBytes = sizeof( constants );
			dispatch.m_nGroupsX = ( static_cast<int>( pSizes[2] ) + kSmaaThreadGroupSize - 1 ) / kSmaaThreadGroupSize;
			dispatch.m_nGroupsY = ( static_cast<int>( pSizes[3] ) + kSmaaThreadGroupSize - 1 ) / kSmaaThreadGroupSize;
			dispatch.m_nGroupsZ = 1;
			dispatch.m_Srv[0] = DX12MaterialTexture( GetShaderAPITextureBindHandle( SRCTEXTURE, -1 ), 0, 1 );
			if ( nPass >= 1 )
				dispatch.m_Srv[1] = DX12MaterialTexture( GetShaderAPITextureBindHandle( SRCTEXTURE2, -1 ), 0, 1 );
			if ( nPass == 1 )
				dispatch.m_Srv[2] = DX12MaterialTexture( GetShaderAPITextureBindHandle( SRCTEXTURE3, -1 ), 0, 1 );
			dispatch.m_Uav[0] = DX12MaterialTexture( GetShaderAPITextureBindHandle( DSTTEXTURE, -1 ), 0 );
			DX12ComputeAPI()->Dispatch( dispatch );
		}
		Draw( false );
	}
END_SHADER
