// Expand a selected PBR G-buffer channel for the client's debug blit.
#include "BaseVSShaderDX12.h"
#include "../../shaderapidx12/ishadershadowdx12.h"
#include "shaderapi/ishaderdynamicdx12.h"

#include "tier0/memdbgon.h"

BEGIN_VS_SHADER_FLAGS( DX12_PBRGBufferDebug, "DX12 PBR G-buffer debug compute", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( MSAA, SHADER_PARAM_TYPE_INTEGER, "0", "Multisampled G-buffer" )
		SHADER_PARAM( NORMALS, SHADER_PARAM_TYPE_TEXTURE, "", "Octahedral normals" )
		SHADER_PARAM( SPECULAR, SHADER_PARAM_TYPE_TEXTURE, "", "F0 and roughness" )
		SHADER_PARAM( STENCIL, SHADER_PARAM_TYPE_TEXTURE, "", "Scene stencil (PBR validity bit)" )
		SHADER_PARAM( ALBEDO, SHADER_PARAM_TYPE_TEXTURE, "", "Optional albedo" )
		SHADER_PARAM( OUTPUT, SHADER_PARAM_TYPE_TEXTURE, "", "Debug output UAV" )
		SHADER_PARAM( VIEW, SHADER_PARAM_TYPE_VEC3, "[0 1 1]", "Channel and output texel extent" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			GetShaderShadowDX12( pShaderShadow )->SetComputeShader( "pbr_gbuffer_debug_cs51",
				params[MSAA]->GetIntValue() != 0 );
		}
		DYNAMIC_STATE
		{
			auto *compute = GetShaderDynamicDX12( pShaderAPI );
			const float *view = params[VIEW]->GetVecValue();
			const uint32 constants[] = { uint32( view[0] ), uint32( view[1] ), uint32( view[2] ), 0 };
			const auto texture = [&]( int var )
			{
				return params[var]->IsTexture() ? params[var]->GetTextureValue() : nullptr;
			};
			compute->BindComputeTexture( 0, false, texture( NORMALS ), { 0, 1 } );
			compute->BindComputeTexture( 1, false, texture( SPECULAR ), { 0, 1 } );
			compute->BindComputeTexture( 3, false, texture( STENCIL ), { 0, 1, DXGI_FORMAT_X24_TYPELESS_G8_UINT, 1 } );
			// The albedo RTV stores sRGB; the kernel expects linear before encoding for the debug blit.
			if ( constants[0] == 3 )
				compute->BindComputeTexture( 4, false, texture( ALBEDO ), { 0, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB } );
			compute->BindComputeTexture( 0, true, texture( OUTPUT ), { 0, 1 } );
			compute->SetComputeShaderConstants( constants, sizeof( constants ) );
		}
		Draw();
	}
END_SHADER
