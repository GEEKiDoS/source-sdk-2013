// Material declarations and native bindings for the client-owned SSR graph.
#include "BaseVSShaderDX12.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "ishadershadowdx12.h"
#include "ssr_material_dx12.h"
#include "screenspaceeffect_vs51.inc"

#include "tier0/memdbgon.h"

namespace
{
void ReadLanes( const float *from, float ( &to )[4] )
{
	memcpy( to, from, sizeof( to ) );
}

void ReadLanes( const float *from, uint32 ( &to )[4] )
{
	for ( int i = 0; i < 4; ++i )
		to[i] = static_cast<uint32>( from[i] );
}

TextureViewDX12 InputView( ssrdx12::Pass pass, int slot, const ssrdx12::Constants &c )
{
	TextureViewDX12 view;
	view.mipCount = 1;
	const bool trace = pass >= ssrdx12::Trace && pass <= ssrdx12::SparseTrace;
	if ( pass == ssrdx12::ReduceColor )
		view.firstMip = c.mip[0];
	else if ( pass == ssrdx12::Trace && slot == 1 )
		view.mipCount = c.control[2];
	else if ( pass >= ssrdx12::Trace && slot == 4 )
	{
		view.format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
		view.plane = 1;
	}
	else if ( pass == ssrdx12::Depth || ( trace && slot == 6 ) ||
		( ( pass == ssrdx12::Resolve || pass == ssrdx12::Expand ) && slot == 6 ) ||
		( pass == ssrdx12::Composite && slot == 7 ) )
		view.format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
	return view;
}
}

BEGIN_VS_SHADER_FLAGS( DX12_SSRCompute, "Screen-space reflection compute pass", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( PASS, SHADER_PARAM_TYPE_INTEGER, "0", "SSR program" )
		SHADER_PARAM( SSRFRAME, SHADER_PARAM_TYPE_INTEGER, "0", "SSR sampling frame" )
		SHADER_PARAM( SCALE, SHADER_PARAM_TYPE_FLOAT, "1", "Resolution scale" )
#define SSR_MATRIX( param, member ) SHADER_PARAM( param, SHADER_PARAM_TYPE_MATRIX, "", "" )
		SSR_MATRIX_PARAMS( SSR_MATRIX )
#undef SSR_MATRIX
#define SSR_VECTOR( param, member ) SHADER_PARAM( param, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "" )
		SSR_VECTOR_PARAMS( SSR_VECTOR )
#undef SSR_VECTOR
#define SSR_INPUT( n ) SHADER_PARAM( INPUT##n, SHADER_PARAM_TYPE_TEXTURE, "", "Source at t" #n )
		SSR_INPUT( 0 ) SSR_INPUT( 1 ) SSR_INPUT( 2 ) SSR_INPUT( 3 ) SSR_INPUT( 4 ) SSR_INPUT( 5 ) SSR_INPUT( 6 )
		SSR_INPUT( 7 ) SSR_INPUT( 8 ) SSR_INPUT( 9 ) SSR_INPUT( 10 ) SSR_INPUT( 11 ) SSR_INPUT( 12 )
#undef SSR_INPUT
#define SSR_OUTPUT( n ) SHADER_PARAM( OUTPUT##n, SHADER_PARAM_TYPE_TEXTURE, "", "Destination at u" #n )
		SSR_OUTPUT( 0 ) SSR_OUTPUT( 1 ) SSR_OUTPUT( 2 )
#undef SSR_OUTPUT
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		const auto pass = static_cast<ssrdx12::Pass>( params[PASS]->GetIntValue() );
		const auto &desc = ssrdx12::kPasses[pass];
		SHADOW_STATE
		{
			GetShaderShadowDX12( pShaderShadow )->SetComputeShader( desc.shader, desc.combo );
		}
		DYNAMIC_STATE
		{
			auto *native = GetShaderDynamicDX12( pShaderAPI );
			ssrdx12::Constants c;
#define SSR_MATRIX( param, member ) memcpy( c.member, params[param]->GetMatrixValue().Base(), sizeof( c.member ) );
			SSR_MATRIX_PARAMS( SSR_MATRIX )
#undef SSR_MATRIX
#define SSR_VECTOR( param, member ) ReadLanes( params[param]->GetVecValue(), c.member );
			SSR_VECTOR_PARAMS( SSR_VECTOR )
#undef SSR_VECTOR
			c.control[3] = static_cast<uint32>( params[SSRFRAME]->GetIntValue() );
			const float scale = params[SCALE]->GetFloatValue();
			memcpy( &c.resolve[3], &scale, sizeof( scale ) );
			for ( int i = 0; i < desc.inputs; ++i )
				native->BindComputeTexture( i, false, params[INPUT0 + i]->IsDefined() ?
					params[INPUT0 + i]->GetTextureValue() : nullptr, InputView( pass, i, c ) );
			TextureViewDX12 output;
			output.firstMip = pass == ssrdx12::ReduceColor ? c.mip[1] : 0;
			output.mipCount = 1;
			for ( int i = 0; i < desc.outputs; ++i )
				native->BindComputeTexture( i, true, params[OUTPUT0 + i]->GetTextureValue(), output );
			native->SetComputeShaderIndex( 0 );
			native->SetComputeShaderConstants( &c, sizeof( c ) );
		}
		Draw();
	}
END_SHADER

BEGIN_VS_SHADER_FLAGS( DX12_SSRApply, "Add the signed SSR correction to the scene", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( DELTA, SHADER_PARAM_TYPE_TEXTURE, "", "Signed scene correction (mip zero)" )
		SHADER_PARAM( ORIGIN, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "Scene viewport origin" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			pShaderShadow->EnableDepthTest( false );
			pShaderShadow->EnableDepthWrites( false );
			pShaderShadow->EnableAlphaWrites( false );
			pShaderShadow->EnableTexture( SHADER_SAMPLER0, true );
			pShaderShadow->EnableBlending( true );
			pShaderShadow->BlendFunc( SHADER_BLEND_ONE, SHADER_BLEND_ONE );
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 1, nullptr, 0 );
			DECLARE_STATIC_VERTEX_SHADER( screenspaceeffect_vs51 );
			SET_STATIC_VERTEX_SHADER( screenspaceeffect_vs51 );
			pShaderShadow->SetPixelShader( "ssr_apply_ps51", 0 );
		}
		DYNAMIC_STATE
		{
			BindTexture( SHADER_SAMPLER0, DELTA, -1 );
			DX12SetPixelShaderConstant( 0, params[ORIGIN]->GetVecValue() );
			DECLARE_DYNAMIC_VERTEX_SHADER( screenspaceeffect_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( screenspaceeffect_vs51 );
			DX12SelectNativeBlockByName( "ssr_apply_ps51", dx12native::kStagePixel );
			pShaderAPI->SetPixelShaderIndex( 0 );
		}
		Draw();
	}
END_SHADER
