// L4I2 optic lens (Left 4 Insurgency 2 scope "lense_rt" replacement): the scene captured before
// the viewmodel pass, read in screen space, under the INS2 parallax mask. $masktransform is
// driven by the ScopeGeometry material proxy (client ins_material_proxies.cpp).
#include "BaseVSShaderDX12.h"
#include "nekotoon_model_vs51.inc"
#include "l4i2_scopelens_ps51.inc"
#include "tier0/memdbgon.h"

namespace {
const int kBaseTransformRegister = 48;
}

BEGIN_VS_SHADER( L4I2_ScopeLens, "L4I2 optic lens: screen-space scene under the parallax mask" )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( MASKTEXTURE, SHADER_PARAM_TYPE_TEXTURE, "", "Parallax mask (scope shadow)" )
		SHADER_PARAM( MASKTRANSFORM, SHADER_PARAM_TYPE_MATRIX, "center .5 .5 scale 1 1 rotate 0 translate 0 0", "Parallax mask transform" )
		SHADER_PARAM( SCENEOFFSET, SHADER_PARAM_TYPE_VEC2, "[0 0]", "Screen UV offset from the lens centre to the weapon aim point" )
	END_SHADER_PARAMS

	SHADER_FALLBACK
	{
		return 0;
	}

	SHADER_INIT_PARAMS()
	{
		SET_FLAGS2( MATERIAL_VAR2_SUPPORTS_HW_SKINNING );
		SET_FLAGS2( MATERIAL_VAR2_USES_VERTEXID );
	}

	SHADER_INIT
	{
		if ( params[BASETEXTURE]->IsDefined() )
			LoadTexture( BASETEXTURE );
		if ( params[MASKTEXTURE]->IsDefined() )
			LoadTexture( MASKTEXTURE );
	}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION | VERTEX_NORMAL | VERTEX_FORMAT_COMPRESSED, 1, 0, 0 );
			pShaderShadow->EnableTexture( SHADER_SAMPLER0, true );
			pShaderShadow->EnableTexture( SHADER_SAMPLER1, true );
			pShaderShadow->EnableSRGBWrite( true );
			DefaultFog();
			DECLARE_STATIC_VERTEX_SHADER( nekotoon_model_vs51 );
			SET_STATIC_VERTEX_SHADER_COMBO( BUMP, false );
			SET_STATIC_VERTEX_SHADER_COMBO( HULL, false );
			SET_STATIC_VERTEX_SHADER_COMBO( DEPTHOFFSET, false );
			SET_STATIC_VERTEX_SHADER( nekotoon_model_vs51 );
			DECLARE_STATIC_PIXEL_SHADER( l4i2_scopelens_ps51 );
			SET_STATIC_PIXEL_SHADER( l4i2_scopelens_ps51 );
		}
		DYNAMIC_STATE
		{
			if ( params[BASETEXTURE]->IsTexture() && !params[BASETEXTURE]->GetTextureValue()->IsError() )
				BindTexture( SHADER_SAMPLER0, BASETEXTURE, FRAME );
			else
				pShaderAPI->BindStandardTexture( SHADER_SAMPLER0, TEXTURE_BLACK );
			if ( params[MASKTEXTURE]->IsTexture() && !params[MASKTEXTURE]->GetTextureValue()->IsError() )
				BindTexture( SHADER_SAMPLER1, MASKTEXTURE, -1 );
			else
				pShaderAPI->BindStandardTexture( SHADER_SAMPLER1, TEXTURE_BLACK );
			SetVertexShaderTextureTransform( kBaseTransformRegister, BASETEXTURETRANSFORM );
			SetHWMorphVertexShaderState( VERTEX_SHADER_SHADER_SPECIFIC_CONST_10, VERTEX_SHADER_SHADER_SPECIFIC_CONST_11,
				SHADER_VERTEXTEXTURE_SAMPLER0 );
			DECLARE_DYNAMIC_VERTEX_SHADER( nekotoon_model_vs51 );
			SET_DYNAMIC_VERTEX_SHADER_COMBO( COMPRESSED_VERTS, (int)vertexCompression );
			SET_DYNAMIC_VERTEX_SHADER_COMBO( SKINNING, pShaderAPI->GetCurrentNumBones() > 0 );
			SET_DYNAMIC_VERTEX_SHADER_COMBO( MORPHING, pShaderAPI->IsHWMorphingEnabled() );
			SET_DYNAMIC_VERTEX_SHADER_COMBO( DOWATERFOG, false );
			SET_DYNAMIC_VERTEX_SHADER( nekotoon_model_vs51 );
			DECLARE_DYNAMIC_PIXEL_SHADER( l4i2_scopelens_ps51 );
			SET_DYNAMIC_PIXEL_SHADER( l4i2_scopelens_ps51 );
			// Rows u and v of the 2D mask transform (x, y, unused, translation), then the scene offset.
			const VMatrix &mask = params[MASKTRANSFORM]->GetMatrixValue();
			float offset[2] = { 0.0f, 0.0f };
			params[SCENEOFFSET]->GetVecValue( offset, 2 );
			const float rows[12] = { mask[0][0], mask[0][1], mask[0][2], mask[0][3],
									 mask[1][0], mask[1][1], mask[1][2], mask[1][3],
									 offset[0], offset[1], 0.0f, 0.0f };
			DX12SetPixelShaderConstant( 0, rows, 3 );
			g_DX12Constants.shadowmapPassAdmitted = true; // Unlit screen copy; not a light receiver.
		}
		Draw();
	}
END_SHADER
