// Measure flashlight radiance in the completed opaque scene without copying scene color.
#include "BaseVSShaderDX12.h"
#include "../shaderapidx12/ishadershadowdx12.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "tier0/memdbgon.h"

BEGIN_VS_SHADER( DX12_FlashlightBounceMeasure, "Flashlight bounce measurement" )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( COLOR, SHADER_PARAM_TYPE_TEXTURE, "", "Opaque HDR scene color" )
		SHADER_PARAM( DEPTH, SHADER_PARAM_TYPE_TEXTURE, "", "Opaque scene depth/stencil" )
		SHADER_PARAM( NORMAL, SHADER_PARAM_TYPE_TEXTURE, "", "Opaque G-buffer normals" )
		SHADER_PARAM( ALBEDO, SHADER_PARAM_TYPE_TEXTURE, "", "Opaque G-buffer albedo" )
		SHADER_PARAM( COOKIE, SHADER_PARAM_TYPE_TEXTURE, "", "Projected light cookie" )
		SHADER_PARAM( COOKIEFRAME, SHADER_PARAM_TYPE_INTEGER, "0", "Projected light cookie frame" )
		SHADER_PARAM( PREVIOUS, SHADER_PARAM_TYPE_TEXTURE, "", "Previous flashlight measurement" )
		SHADER_PARAM( OUTPUT, SHADER_PARAM_TYPE_TEXTURE, "", "Measurement output" )
		SHADER_PARAM( CLIPTOWORLD, SHADER_PARAM_TYPE_MATRIX, "", "Inverse native view projection" )
		SHADER_PARAM( WORLDTOCLIP, SHADER_PARAM_TYPE_MATRIX, "", "Native view projection" )
		SHADER_PARAM( VIEWPORT, SHADER_PARAM_TYPE_VEC4, "", "Scene viewport" )
		SHADER_PARAM( EYEEXPOSURE, SHADER_PARAM_TYPE_VEC4, "", "Eye and scene HDR scale" )
		SHADER_PARAM( SETTINGS, SHADER_PARAM_TYPE_VEC4, "", "Strength, history validity, depth clear and debug" )
		SHADER_PARAM( LIGHTINDEX, SHADER_PARAM_TYPE_INTEGER, "0", "Projected light table index" )
		SHADER_PARAM( MSAA, SHADER_PARAM_TYPE_INTEGER, "0", "Scene uses multisampled textures" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			GetShaderShadowDX12( pShaderShadow )->SetComputeShader( "flashlight_bounce_cs51" );
		}
		DYNAMIC_STATE
		{
			static auto *const api = GetShaderDynamicDX12( pShaderAPI );
			struct Constants
			{
				VMatrix clipToWorld, worldToClip;
				float viewport[4], eyeExposure[4], settings[4];
				uint32 lightIndex, pad[3];
			} constants{};
			static_assert( sizeof( Constants ) == 192, "BounceMeasure cbuffer layout" );
			constants.clipToWorld = params[CLIPTOWORLD]->GetMatrixValue();
			constants.worldToClip = params[WORLDTOCLIP]->GetMatrixValue();
			memcpy( constants.viewport, params[VIEWPORT]->GetVecValue(), sizeof( constants.viewport ) );
			memcpy( constants.eyeExposure, params[EYEEXPOSURE]->GetVecValue(), sizeof( constants.eyeExposure ) );
			memcpy( constants.settings, params[SETTINGS]->GetVecValue(), sizeof( constants.settings ) );
			constants.lightIndex = params[LIGHTINDEX]->GetIntValue();
			api->SetComputeShaderIndex( params[MSAA]->GetIntValue() );
			api->BindComputeTexture( 0, false, params[COLOR]->GetTextureValue(), { 0, 1 } );
			api->BindComputeTexture( 1, false, params[DEPTH]->GetTextureValue(),
				{ 0, 1, DXGI_FORMAT_R24_UNORM_X8_TYPELESS } );
			api->BindComputeTexture( 2, false, params[NORMAL]->GetTextureValue(), { 0, 1 } );
			api->BindComputeTexture( 3, false, params[DEPTH]->GetTextureValue(),
				{ 0, 1, DXGI_FORMAT_X24_TYPELESS_G8_UINT, 1 } );
			api->BindComputeTexture( 4, false, params[COOKIE]->GetTextureValue(),
				{ 0, 0, DXGI_FORMAT_UNKNOWN, 0, true, params[COOKIEFRAME]->GetIntValue() } );
			api->BindComputeTexture( 5, false, params[PREVIOUS]->GetTextureValue(), { 0, 1 } );
			api->BindComputeTexture( 6, false, params[ALBEDO]->GetTextureValue(),
				{ 0, 1, DXGI_FORMAT_UNKNOWN, 0, true } );
			api->BindComputeSceneBuffer( 7, MakeStringToken( "ProjectedLightTable" ) );
			api->BindComputeTexture( 0, true, params[OUTPUT]->GetTextureValue() );
			api->SetComputeShaderConstants( &constants, sizeof( constants ) );
		}
		Draw();
	}
END_SHADER
