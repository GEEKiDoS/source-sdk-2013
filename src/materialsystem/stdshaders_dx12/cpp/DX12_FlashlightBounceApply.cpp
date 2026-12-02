// Composite the measured bounce with hardware depth gating and dual-source blending.
#include "BaseVSShaderDX12.h"
#include "../shaderapidx12/ishadershadowdx12.h"
#include "shaderapi/ishaderapi.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "flashlight_bounce_ps51.inc"
#include "flashlight_bounce_vs51.inc"
#include "tier0/memdbgon.h"

BEGIN_VS_SHADER( DX12_FlashlightBounceApply, "Flashlight bounce application" )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( DEPTH, SHADER_PARAM_TYPE_TEXTURE, "", "Scene depth/stencil" )
		SHADER_PARAM( NORMAL, SHADER_PARAM_TYPE_TEXTURE, "", "Scene G-buffer normal" )
		SHADER_PARAM( ALBEDO, SHADER_PARAM_TYPE_TEXTURE, "", "Scene G-buffer albedo" )
		SHADER_PARAM( MEASUREMENT, SHADER_PARAM_TYPE_TEXTURE, "", "Measured bounce radiance" )
		SHADER_PARAM( CLIPTOWORLD, SHADER_PARAM_TYPE_MATRIX, "", "Inverse native view projection" )
		SHADER_PARAM( VIEWPORT, SHADER_PARAM_TYPE_VEC4, "", "Scene viewport" )
		SHADER_PARAM( EYEEXPOSURE, SHADER_PARAM_TYPE_VEC4, "", "Camera origin and scene HDR scale" )
		SHADER_PARAM( VIEWMODEL, SHADER_PARAM_TYPE_INTEGER, "0", "Composite on the viewmodel layer" )
		SHADER_PARAM( MSAA, SHADER_PARAM_TYPE_INTEGER, "0", "The scene uses multisampled textures" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			const bool hands = params[VIEWMODEL]->GetIntValue() != 0;
			pShaderShadow->EnableDepthTest( true );
			pShaderShadow->EnableDepthWrites( false );
			pShaderShadow->DepthFunc( hands ? SHADER_DEPTHFUNC_FARTHER : SHADER_DEPTHFUNC_NEAREROREQUAL );
			pShaderShadow->EnableAlphaWrites( false );
			pShaderShadow->EnableCulling( false );
			pShaderShadow->EnableBlending( true );
			GetShaderShadowDX12( pShaderShadow )->BlendSecondSourceColor( SHADER_BLEND_ONE );
			pShaderShadow->EnableSeparateAlphaBlending( true );
			pShaderShadow->BlendFuncSeparateAlpha( SHADER_BLEND_ZERO, SHADER_BLEND_ONE );
			FogToFogColor();
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 1, nullptr, 0 );
			DECLARE_STATIC_VERTEX_SHADER( flashlight_bounce_vs51 );
			SET_STATIC_VERTEX_SHADER_COMBO( VIEWMODEL, hands );
			SET_STATIC_VERTEX_SHADER( flashlight_bounce_vs51 );
			DECLARE_STATIC_PIXEL_SHADER( flashlight_bounce_ps51 );
			SET_STATIC_PIXEL_SHADER( flashlight_bounce_ps51 );
		}
		DYNAMIC_STATE
		{
			static auto *const api = GetShaderDynamicDX12( pShaderAPI );
			api->BindPixelTexture( 0, 0, params[DEPTH]->GetTextureValue(),
				{ 0, 1, DXGI_FORMAT_R24_UNORM_X8_TYPELESS } );
			api->BindPixelTexture( 1, 0, params[NORMAL]->GetTextureValue(), { 0, 1 } );
			api->BindPixelTexture( 2, 0, params[DEPTH]->GetTextureValue(),
				{ 0, 1, DXGI_FORMAT_X24_TYPELESS_G8_UINT, 1 } );
			api->BindPixelTexture( 3, 0, params[ALBEDO]->GetTextureValue(),
				{ 0, 1, DXGI_FORMAT_UNKNOWN, 0, true } );
			static_cast<IShaderAPI *>( pShaderAPI )->BindVertexTexture( SHADER_VERTEXTEXTURE_SAMPLER0,
				GetShaderAPITextureBindHandle( MEASUREMENT, -1 ) );
			DX12SetPixelShaderConstant( 0, params[CLIPTOWORLD]->GetMatrixValue().Base(), 4 );
			DX12SetPixelShaderConstant( 4, params[VIEWPORT]->GetVecValue() );
			DX12SetPixelShaderConstant( 5, params[EYEEXPOSURE]->GetVecValue() );
			const float fogType[4] = { static_cast<float>( pShaderAPI->GetPixelFogCombo1( true ) ) };
			DX12SetPixelShaderConstant( 6, fogType );
			DECLARE_DYNAMIC_VERTEX_SHADER( flashlight_bounce_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( flashlight_bounce_vs51 );
			DECLARE_DYNAMIC_PIXEL_SHADER( flashlight_bounce_ps51 );
			SET_DYNAMIC_PIXEL_SHADER_COMBO( MSAA, params[MSAA]->GetIntValue() );
			SET_DYNAMIC_PIXEL_SHADER( flashlight_bounce_ps51 );
		}
		Draw();
	}
END_SHADER
