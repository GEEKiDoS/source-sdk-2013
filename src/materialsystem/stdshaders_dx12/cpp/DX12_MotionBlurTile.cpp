// Reduce velocity to tile maxima and dilate them for MotionBlurMV's gather.
#include "BaseVSShaderDX12.h"
#include "dx12_effect_passes.h"
#include "../../shaderapidx12/ishadershadowdx12.h"
#include "shaderapi/ishaderdynamicdx12.h"

#include "tier0/memdbgon.h"

using namespace DX12EffectPasses;

BEGIN_VS_SHADER_FLAGS( DX12_MotionBlurTile, "DX12 motion blur tile preparation", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( DILATE, SHADER_PARAM_TYPE_INTEGER, "0", "Select dilation instead of reduction" )
		SHADER_PARAM( SOURCE, SHADER_PARAM_TYPE_TEXTURE, "", "Velocity or input tile maxima" )
		SHADER_PARAM( DESTINATION, SHADER_PARAM_TYPE_TEXTURE, "", "Output tile maxima UAV" )
		SHADER_PARAM( SIZES, SHADER_PARAM_TYPE_VEC4, "[1 1 1 1]", "Velocity width/height and tile counts x/y" )
		SHADER_PARAM( SEARCHRADIUS, SHADER_PARAM_TYPE_FLOAT, "0", "Dilation search radius" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }

	SHADER_INIT
	{
		LoadTexture( SOURCE );
		LoadTexture( DESTINATION );
	}

	SHADER_DRAW
	{
		const bool dilate = params[DILATE]->GetIntValue() != 0;
		SHADOW_STATE
		{
			GetShaderShadowDX12( pShaderShadow )->SetComputeShader(
				dilate ? "motion_blur_tile_dilate_cs51" : "motion_blur_tile_cs51" );
		}
		DYNAMIC_STATE
		{
			auto *compute = GetShaderDynamicDX12( pShaderAPI );
			const float *sizes = params[SIZES]->GetVecValue();
			compute->BindComputeTexture( 0, false, params[SOURCE]->GetTextureValue(), { 0, 1 } );
			compute->BindComputeTexture( 0, true, params[DESTINATION]->GetTextureValue(), { 0, 1 } );
			if ( dilate )
			{
				const MotionTileDilateConstantsDX12 constants = { { uint32( sizes[0] ), uint32( sizes[1] ) },
					{ uint32( sizes[2] ), uint32( sizes[3] ) }, params[SEARCHRADIUS]->GetFloatValue(), {} };
				compute->SetComputeShaderConstants( &constants, sizeof( constants ) );
			}
			else
			{
				const MotionTileReduceConstantsDX12 constants = { { uint32( sizes[0] ), uint32( sizes[1] ) },
					{ uint32( sizes[2] ), uint32( sizes[3] ) } };
				compute->SetComputeShaderConstants( &constants, sizeof( constants ) );
			}
		}
		Draw();
	}
END_SHADER
