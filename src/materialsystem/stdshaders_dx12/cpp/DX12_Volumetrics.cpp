// Material snapshots for the march, temporal resolve and additive upsample draws.
#include "BaseVSShaderDX12.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "volumetric_vs51.inc"
#include "volumetric_ps51.inc"
#include "volumetric_temporal_ps51.inc"
#include "volumetric_upsample_ps51.inc"
#include "tier0/memdbgon.h"

namespace
{
enum VolumetricPass { March, Temporal, Upsample };
}

BEGIN_VS_SHADER( DX12_Volumetrics, "DX12 volumetric lighting" )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( PASS, SHADER_PARAM_TYPE_INTEGER, "0", "0 march, 1 temporal resolve, 2 upsample" )
		SHADER_PARAM( SCENEDEPTH, SHADER_PARAM_TYPE_TEXTURE, "", "Scene depth" )
		SHADER_PARAM( SCATTER, SHADER_PARAM_TYPE_TEXTURE, "", "Low-resolution scattered radiance" )
		SHADER_PARAM( DEPTH, SHADER_PARAM_TYPE_TEXTURE, "", "Low-resolution representative depth" )
		SHADER_PARAM( MOTION, SHADER_PARAM_TYPE_TEXTURE, "", "Current scene motion" )
		SHADER_PARAM( HISTORY, SHADER_PARAM_TYPE_TEXTURE, "", "Previous resolved scatter" )
		SHADER_PARAM( CLIPTOWORLD, SHADER_PARAM_TYPE_MATRIX, "", "Inverse native view projection" )
		SHADER_PARAM( PREVIOUSCLIP, SHADER_PARAM_TYPE_MATRIX, "", "Previous native view projection" )
		SHADER_PARAM( VIEWPORT, SHADER_PARAM_TYPE_VEC4, "", "Scene viewport" )
		SHADER_PARAM( EYE, SHADER_PARAM_TYPE_VEC4, "", "Camera origin and previous eye/forward dot product" )
		SHADER_PARAM( FORWARD, SHADER_PARAM_TYPE_VEC4, "", "Camera forward and sample count" )
		SHADER_PARAM( SCENEZ, SHADER_PARAM_TYPE_VEC4, "", "Clear depth and previous camera forward" )
		SHADER_PARAM( MEDIUM, SHADER_PARAM_TYPE_VEC4, "", "Local and projected-light medium" )
		SHADER_PARAM( SUNMEDIUM, SHADER_PARAM_TYPE_VEC4, "", "Sun medium" )
		SHADER_PARAM( BEAMMEDIUM, SHADER_PARAM_TYPE_VEC4, "", "Paired spotlight beam medium" )
		SHADER_PARAM( CONTROL, SHADER_PARAM_TYPE_VEC4, "", "Steps, sun, enable and noise phase" )
		SHADER_PARAM( OUTPUTSCALE, SHADER_PARAM_TYPE_VEC4, "", "HDR scale, history/motion validity and footprint" )
		SHADER_PARAM( QUARTER, SHADER_PARAM_TYPE_INTEGER, "0", "Use the low-cost quarter-resolution filter" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		const int pass = params[PASS]->GetIntValue();
		SHADOW_STATE
		{
			pShaderShadow->EnableDepthTest( false );
			pShaderShadow->EnableDepthWrites( false );
			pShaderShadow->EnableCulling( false );
			if ( pass == Upsample )
			{
				pShaderShadow->EnableBlending( true );
				pShaderShadow->BlendFunc( SHADER_BLEND_ONE, SHADER_BLEND_ONE );
				pShaderShadow->EnableAlphaWrites( false );
			}
			if ( pass == Temporal )
				pShaderShadow->EnableTexture( SHADER_SAMPLER3, true );
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 1, nullptr, 0 );
			DECLARE_STATIC_VERTEX_SHADER( volumetric_vs51 );
			SET_STATIC_VERTEX_SHADER( volumetric_vs51 );
			if ( pass == March )
			{
				DECLARE_STATIC_PIXEL_SHADER( volumetric_ps51 );
				SET_STATIC_PIXEL_SHADER( volumetric_ps51 );
			}
			else if ( pass == Temporal )
			{
				DECLARE_STATIC_PIXEL_SHADER( volumetric_temporal_ps51 );
				SET_STATIC_PIXEL_SHADER( volumetric_temporal_ps51 );
			}
			else
			{
				DECLARE_STATIC_PIXEL_SHADER( volumetric_upsample_ps51 );
				SET_STATIC_PIXEL_SHADER( volumetric_upsample_ps51 );
			}
		}
		DYNAMIC_STATE
		{
			static auto *const api = GetShaderDynamicDX12( pShaderAPI );
			const int msaa = params[FORWARD]->GetVecValue()[3] > 1.0f;
			const int quarter = params[QUARTER]->GetIntValue();
			api->BindPixelTexture( 4 + msaa, 0, params[SCENEDEPTH]->GetTextureValue(),
				{ 0, 1, DXGI_FORMAT_R24_UNORM_X8_TYPELESS } );
			DX12SetPixelShaderConstant( 0, params[CLIPTOWORLD]->GetMatrixValue().Base(), 4 );
			DX12SetPixelShaderConstant( 8, params[VIEWPORT]->GetVecValue() );
			DX12SetPixelShaderConstant( 9, params[EYE]->GetVecValue() );
			DX12SetPixelShaderConstant( 10, params[FORWARD]->GetVecValue() );
			DX12SetPixelShaderConstant( 11, params[SCENEZ]->GetVecValue() );
			DX12SetPixelShaderConstant( 16, params[OUTPUTSCALE]->GetVecValue() );
			DECLARE_DYNAMIC_VERTEX_SHADER( volumetric_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( volumetric_vs51 );
			if ( pass == March )
			{
				DX12SetPixelShaderConstant( 12, params[MEDIUM]->GetVecValue() );
				DX12SetPixelShaderConstant( 13, params[SUNMEDIUM]->GetVecValue() );
				DX12SetPixelShaderConstant( 14, params[BEAMMEDIUM]->GetVecValue() );
				DX12SetPixelShaderConstant( 15, params[CONTROL]->GetVecValue() );
				DECLARE_DYNAMIC_PIXEL_SHADER( volumetric_ps51 );
				SET_DYNAMIC_PIXEL_SHADER_COMBO( MSAA, msaa );
				SET_DYNAMIC_PIXEL_SHADER_COMBO( QUARTER, quarter );
				SET_DYNAMIC_PIXEL_SHADER( volumetric_ps51 );
			}
			else
			{
				api->BindPixelTexture( 0, 0, params[SCATTER]->GetTextureValue(), { 0, 1 } );
				api->BindPixelTexture( 1, 0, params[DEPTH]->GetTextureValue(), { 0, 1 } );
				if ( pass == Temporal )
				{
					api->BindPixelTexture( 2, 0, params[MOTION]->GetTextureValue(), { 0, 1 } );
					BindTexture( SHADER_SAMPLER3, HISTORY, -1 );
					DX12SetPixelShaderConstant( 4, params[PREVIOUSCLIP]->GetMatrixValue().Base(), 4 );
					DECLARE_DYNAMIC_PIXEL_SHADER( volumetric_temporal_ps51 );
					SET_DYNAMIC_PIXEL_SHADER( volumetric_temporal_ps51 );
				}
				else
				{
					DX12SetPixelShaderConstant( 15, params[CONTROL]->GetVecValue() );
					DECLARE_DYNAMIC_PIXEL_SHADER( volumetric_upsample_ps51 );
					SET_DYNAMIC_PIXEL_SHADER_COMBO( MSAA, msaa );
					SET_DYNAMIC_PIXEL_SHADER_COMBO( QUARTER, quarter );
					SET_DYNAMIC_PIXEL_SHADER( volumetric_upsample_ps51 );
				}
			}
		}
		Draw();
	}
END_SHADER
