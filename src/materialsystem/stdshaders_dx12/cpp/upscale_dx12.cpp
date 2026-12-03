// Snapshot the native compute pass and bind only the textures and constants it declares.
#include "BaseVSShaderDX12.h"
#include "ishadershadowdx12.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "shaderapi/upscalermaterial_dx12.h"
#include "tier0/memdbgon.h"

using namespace UpscaleMaterialsDX12;

BEGIN_VS_SHADER_FLAGS( DX12_Upscale, "DX12 temporal reconstruction passes", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( PASS, SHADER_PARAM_TYPE_INTEGER, "0", "Upscaler pass" )
		SHADER_PARAM( INPUT0, SHADER_PARAM_TYPE_TEXTURE, "", "First source" )
		SHADER_PARAM( INPUT1, SHADER_PARAM_TYPE_TEXTURE, "", "Second source" )
		SHADER_PARAM( INPUT2, SHADER_PARAM_TYPE_TEXTURE, "", "Third source" )
		SHADER_PARAM( INPUT3, SHADER_PARAM_TYPE_TEXTURE, "", "Fourth source" )
		SHADER_PARAM( INPUT4, SHADER_PARAM_TYPE_TEXTURE, "", "Fifth source" )
		SHADER_PARAM( OUTPUT0, SHADER_PARAM_TYPE_TEXTURE, "", "First target" )
		SHADER_PARAM( OUTPUT1, SHADER_PARAM_TYPE_TEXTURE, "", "Second target" )
		SHADER_PARAM( OUTPUT2, SHADER_PARAM_TYPE_TEXTURE, "", "Third target" )
		SHADER_PARAM( OUTPUT3, SHADER_PARAM_TYPE_TEXTURE, "", "Fourth target" )
		SHADER_PARAM( C0, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "Compute constant register 0" )
		SHADER_PARAM( C1, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "Compute constant register 1" )
		SHADER_PARAM( C2, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "Compute constant register 2" )
		SHADER_PARAM( C3, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "Compute constant register 3" )
	END_SHADER_PARAMS

	SHADER_INIT_PARAMS() {}
	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		const int pass = params[PASS]->GetIntValue();
		Assert( pass >= 0 && pass < Count );
		const auto &layout = kLayouts[pass];
		SHADOW_STATE
		{
			GetShaderShadowDX12( pShaderShadow )->SetComputeShader( layout.logical );
		}
		DYNAMIC_STATE
		{
			auto *api = GetShaderDynamicDX12( pShaderAPI );
			const int src[] = { INPUT0, INPUT1, INPUT2, INPUT3, INPUT4 };
			const int dst[] = { OUTPUT0, OUTPUT1, OUTPUT2, OUTPUT3 };
			const int regs[] = { C0, C1, C2, C3 };
			for ( int i = 0; i < layout.inputs; ++i )
			{
				TextureViewDX12 view;
				if ( ( pass == Depth && i == 0 ) || ( pass == Taau && i == 3 ) || ( pass == RrGuides && i == 4 ) )
					view.format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
				if ( pass == RrGuides && i == 3 )
				{
					view.format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
					view.plane = 1;
				}
				view.srgb = pass == RrGuides && i == 0;
				api->BindComputeTexture( i, false, params[src[i]]->GetTextureValue(), view );
			}
			for ( int i = 0; i < layout.outputs; ++i )
				api->BindComputeTexture( i, true, params[dst[i]]->GetTextureValue() );
			float constants[4][4];
			for ( int i = 0; i < layout.constants; ++i )
				params[regs[i]]->GetVecValue( constants[i], 4 );
			if ( pass == RrGuides )
			{
				const CUtlStringToken rawDelta( "DX12.SSR.RawDelta" );
				const bool hasTrace = api->HasSceneTexture( rawDelta );
				constants[0][2] = hasTrace ? 1.f : 0.f;
				if ( hasTrace )
					api->BindComputeSceneTexture( 5, rawDelta );
			}
			api->SetComputeShaderIndex( 0 );
			api->SetComputeShaderConstants( constants, uint32( layout.constants * sizeof( constants[0] ) ) );
		}
		Draw();
	}
END_SHADER
