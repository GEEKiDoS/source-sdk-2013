// Snapshot and bind the native kernels used by the client-owned PostFX chain.
#include "BaseVSShaderDX12.h"
#include "dx12_effect_passes.h"
#include "../../shaderapidx12/ishadershadowdx12.h"
#include "shaderapi/ishaderdynamicdx12.h"

#include "tier0/memdbgon.h"

using namespace DX12EffectPasses;

namespace
{
struct PostKernel
{
	const char *name;
	int staticIndex;
};

constexpr PostKernel kPostKernels[PostPassCount] = {
	{ "postfx_downsample_cs51", 0 }, { "postfx_upsample_cs51", 0 }, { "postfx_downsample_cs51", 1 },
	{ "postfx_flare_cs51", 0 }, { "postfx_kawase_down_cs51", 0 }, { "postfx_kawase_up_cs51", 0 },
	{ "postfx_glare_cs51", 0 }, { "postfx_downsample_cs51", 2 }, { "postfx_glare_cs51", 1 },
	{ "postfx_glare_cs51", 2 }, { "postfx_jpeg_cs51", 0 }, { "postfx_dof_input_cs51", 0 },
	{ "postfx_dof_input_cs51", 1 },
};
}

BEGIN_VS_SHADER_FLAGS( DX12_PostFXCompute, "DX12 PostFX compute kernels", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( PASS, SHADER_PARAM_TYPE_INTEGER, "0", "PostFX pass snapshot" )
		SHADER_PARAM( SOURCE, SHADER_PARAM_TYPE_TEXTURE, "", "Color input" )
		SHADER_PARAM( DESTINATION, SHADER_PARAM_TYPE_TEXTURE, "", "Color output UAV" )
		SHADER_PARAM( AUXILIARY, SHADER_PARAM_TYPE_TEXTURE, "", "Additional input or bloom's second output UAV" )
		SHADER_PARAM( MIPS, SHADER_PARAM_TYPE_VEC3, "[0 0 0]", "Source, destination and auxiliary mip levels" )
		SHADER_PARAM( SIZES, SHADER_PARAM_TYPE_VEC4, "[1 1 1 1]", "Source and destination texel extents" )
		SHADER_PARAM( PARAMS0, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "Texel step and primary effect settings" )
		SHADER_PARAM( PARAMS1, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "Additional effect settings" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		const int pass = Clamp( params[PASS]->GetIntValue(), int( PostDownsample ), int( PostPassCount ) - 1 );
		SHADOW_STATE
		{
			const auto &kernel = kPostKernels[pass];
			GetShaderShadowDX12( pShaderShadow )->SetComputeShader( kernel.name, kernel.staticIndex );
		}
		DYNAMIC_STATE
		{
			auto *compute = GetShaderDynamicDX12( pShaderAPI );
			const float *mips = params[MIPS]->GetVecValue();
			const float *sizes = params[SIZES]->GetVecValue();
			const float *p0 = params[PARAMS0]->GetVecValue();
			const float *p1 = params[PARAMS1]->GetVecValue();
			const PostConstantsDX12 constants = {
				uint32( sizes[0] ), uint32( sizes[1] ), uint32( sizes[2] ), uint32( sizes[3] ),
				p0[0], p0[1], p0[2], p0[3], p1[0], p1[1], p1[2], p1[3],
			};
			compute->BindComputeTexture( 0, false, params[SOURCE]->GetTextureValue(), { uint32( mips[0] ), 1 } );
			compute->BindComputeTexture( 0, true, params[DESTINATION]->GetTextureValue(), { uint32( mips[1] ), 1 } );
			if ( pass == PostDof || pass == PostDofMSAA )
				compute->BindComputeTexture( 1, false, params[AUXILIARY]->GetTextureValue(),
					{ 0, 1, DXGI_FORMAT_R24_UNORM_X8_TYPELESS } );
			else if ( pass == PostBloomFirst )
				compute->BindComputeTexture( 1, true, params[AUXILIARY]->GetTextureValue(), { uint32( mips[2] ), 1 } );
			else if ( PostUsesSource2( pass, constants.p1 ) )
				compute->BindComputeTexture( 1, false, params[AUXILIARY]->GetTextureValue(), { uint32( mips[2] ), 1 } );
			compute->SetComputeShaderConstants( &constants, sizeof( constants ) );
		}
		Draw();
	}
END_SHADER
