// Bend contact mask: one compute material dispatch per wave rectangle.
#include "BaseVSShaderDX12.h"
#include "../shaderapidx12/ishadershadowdx12.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "tier0/memdbgon.h"

BEGIN_VS_SHADER( DX12_ContactShadow, "Bend contact shadow mask" )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( DEPTH, SHADER_PARAM_TYPE_TEXTURE, "", "Private depth texture" )
		SHADER_PARAM( OUTPUT, SHADER_PARAM_TYPE_TEXTURE, "", "Contact visibility mask" )
		SHADER_PARAM( LIGHT, SHADER_PARAM_TYPE_VEC4, "", "Projected light" )
		SHADER_PARAM( WAVE, SHADER_PARAM_TYPE_VEC4, "", "Wave and viewport offsets" )
		SHADER_PARAM( VISUAL, SHADER_PARAM_TYPE_VEC4, "", "Trace thickness, edge threshold, contrast and samples" )
		SHADER_PARAM( RANGE, SHADER_PARAM_TYPE_VEC4, "", "Receiver depth range and normalized far/near" )
		SHADER_PARAM( SIZE, SHADER_PARAM_TYPE_VEC4, "", "Viewport dimensions and MSAA sample count" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			GetShaderShadowDX12( pShaderShadow )->SetComputeShader( "bend_screen_space_shadow_cs51" );
		}
		DYNAMIC_STATE
		{
			static auto *const api = GetShaderDynamicDX12( pShaderAPI );
			struct Constants
			{
				float light[4];
				int wave[4];
				float visual[4], range[4];
				int size[4];
			} constants;
			static_assert( sizeof( Constants ) == 80, "BendScreenSpaceShadow cbuffer layout" );
			const float *wave = params[WAVE]->GetVecValue(), *size = params[SIZE]->GetVecValue();
			const float *light = params[LIGHT]->GetVecValue(), *visual = params[VISUAL]->GetVecValue();
			const float *range = params[RANGE]->GetVecValue();
			for ( int i = 0; i < 4; ++i )
			{
				constants.light[i] = light[i];
				constants.wave[i] = static_cast<int>( wave[i] );
				constants.visual[i] = visual[i];
				constants.range[i] = range[i];
				constants.size[i] = static_cast<int>( size[i] );
			}
			api->SetComputeShaderIndex( constants.size[2] > 1 );
			api->BindComputeTexture( 0, false, params[DEPTH]->GetTextureValue(),
				{ 0, 1, DXGI_FORMAT_R24_UNORM_X8_TYPELESS } );
			api->BindComputeTexture( 0, true, params[OUTPUT]->GetTextureValue() );
			api->SetComputeShaderConstants( &constants, sizeof( constants ) );
		}
		Draw();
	}
END_SHADER
