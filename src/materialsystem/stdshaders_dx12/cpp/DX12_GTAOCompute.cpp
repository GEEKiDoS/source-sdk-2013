// Runs the GTAO kernels through material snapshots, with the targets and constants supplied by the client.
#include "BaseVSShaderDX12.h"
#include "dx12_effect_passes.h"
#include "../../shaderapidx12/ishadershadowdx12.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "tier0/memdbgon.h"

using namespace DX12EffectPasses;

BEGIN_VS_SHADER( DX12_GTAOCompute, "GTAO compute passes" )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( PASS, SHADER_PARAM_TYPE_INTEGER, "0", "GTAO pass and static combo" )
		SHADER_PARAM( INPUT0, SHADER_PARAM_TYPE_TEXTURE, "", "Input t0" )
		SHADER_PARAM( INPUT1, SHADER_PARAM_TYPE_TEXTURE, "", "Input t1" )
		SHADER_PARAM( INPUT2, SHADER_PARAM_TYPE_TEXTURE, "", "Input t2" )
		SHADER_PARAM( INPUT3, SHADER_PARAM_TYPE_TEXTURE, "", "Input t3" )
		SHADER_PARAM( INPUT4, SHADER_PARAM_TYPE_TEXTURE, "", "Input t4" )
		SHADER_PARAM( OUTPUT0, SHADER_PARAM_TYPE_TEXTURE, "", "Output u0" )
		SHADER_PARAM( OUTPUT1, SHADER_PARAM_TYPE_TEXTURE, "", "Output u1" )
		SHADER_PARAM( C0, SHADER_PARAM_TYPE_VEC4, "", "Constant row 0" )
		SHADER_PARAM( C1, SHADER_PARAM_TYPE_VEC4, "", "Constant row 1" )
		SHADER_PARAM( C2, SHADER_PARAM_TYPE_VEC4, "", "Constant row 2" )
		SHADER_PARAM( C3, SHADER_PARAM_TYPE_VEC4, "", "Constant row 3" )
		SHADER_PARAM( C4, SHADER_PARAM_TYPE_VEC4, "", "Constant row 4" )
		SHADER_PARAM( C5, SHADER_PARAM_TYPE_VEC4, "", "Constant row 5" )
		SHADER_PARAM( C6, SHADER_PARAM_TYPE_VEC4, "", "Constant row 6" )
		SHADER_PARAM( C7, SHADER_PARAM_TYPE_VEC4, "", "Constant row 7" )
		SHADER_PARAM( C8, SHADER_PARAM_TYPE_VEC4, "", "Constant row 8" )
		SHADER_PARAM( C9, SHADER_PARAM_TYPE_VEC4, "", "Constant row 9" )
		SHADER_PARAM( C10, SHADER_PARAM_TYPE_VEC4, "", "Constant row 10" )
		SHADER_PARAM( C11, SHADER_PARAM_TYPE_VEC4, "", "Constant row 11" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		const int pass = params[PASS]->GetIntValue();
		SHADOW_STATE
		{
			struct Kernel
			{
				const char *name;
				int staticIndex;
			};
			static constexpr Kernel shaders[] = {
				{ "gtao_prefilter_cs51", 0 }, { "gtao_prefilter_cs51", 1 },
				{ "gtao_viewdepth_cs51", 0 }, { "gtao_viewdepth_cs51", 1 },
				{ "gtao_main_cs51", 0 },
				{ "gtao_denoise_cs51", 0 }, { "gtao_denoise_cs51", 1 },
				{ "gtao_temporal_cs51", 0 },
			};
			static_assert( ARRAYSIZE( shaders ) == GtaoPassCount );
			const auto &shader = shaders[pass];
			GetShaderShadowDX12( pShaderShadow )->SetComputeShader( shader.name, shader.staticIndex );
		}
		DYNAMIC_STATE
		{
			auto &api = *GetShaderDynamicDX12( pShaderAPI );
			const auto texture = [params]( int index ) {
				return params[index]->IsTexture() ? params[index]->GetTextureValue() : nullptr;
			};
			const bool prefilter = pass < GtaoViewDepth;
			const bool temporal = pass == GtaoTemporal;
			const uint32 inputs = temporal ? 5 : pass >= GtaoDenoise ? 2 : 1;
			const uint32 outputs = temporal || pass == GtaoMain ? 2 : 1;
			TextureViewDX12 input;
			if ( pass < GtaoMain )
				input.format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			if ( pass == GtaoMain )
				input.mipCount = kGtaoDepthMipLevels;
			api.BindComputeTexture( 0, false, texture( INPUT0 ), input );
			for ( uint32 i = 1; i < inputs; ++i )
				api.BindComputeTexture( i, false, texture( INPUT0 + i ), { 0, temporal && i == 1 ? 0u : 1u } );
			for ( uint32 i = 0; i < outputs; ++i )
				api.BindComputeTexture( i, true, texture( OUTPUT0 + i ) );
			if ( prefilter )
				for ( uint32 mip = 1; mip < kGtaoDepthMipLevels; ++mip )
					api.BindComputeTexture( mip, true, texture( OUTPUT0 ), { mip, 1 } );

			if ( temporal )
			{
				float rows[12][4];
				for ( int i = 0; i < ARRAYSIZE( rows ); ++i )
					params[C0 + i]->GetVecValue( rows[i], 4 );
				api.SetComputeShaderConstants( rows, sizeof( rows ) );
			}
			else
			{
				float rows[9][4];
				for ( int i = 0; i < ARRAYSIZE( rows ); ++i )
					params[C0 + i]->GetVecValue( rows[i], 4 );
				const auto constants = UnpackGtaoMaterialConstants( rows );
				api.SetComputeShaderConstants( &constants, sizeof( constants ) );
			}
		}
		Draw();
	}
END_SHADER
