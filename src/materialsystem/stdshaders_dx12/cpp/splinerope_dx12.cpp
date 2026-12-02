// L4D2 material behavior using native DX12 programs.
#include "BaseVSShaderDX12.h"
#include "l4d2_splinerope_vs51.inc"
#include "l4d2_splinerope_ps51.inc"

#include "tier0/memdbgon.h"

static ConVar rope_min_pixel_diameter( "rope_min_pixel_diameter", "2.0", FCVAR_CHEAT );

BEGIN_VS_SHADER( SplineRope, "Help for SplineRope" )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( SHADERSRGBREAD360, SHADER_PARAM_TYPE_BOOL, "0", "Simulate srgb read in shader code" )
		SHADER_PARAM( SHADOWDEPTH, SHADER_PARAM_TYPE_INTEGER, "0", "writing to a shadow depth buffer" )
		SHADER_PARAM( BUMPMAP, SHADER_PARAM_TYPE_TEXTURE, "cable/cablenormalmap", "normal map" )
	END_SHADER_PARAMS

	SHADER_INIT_PARAMS()
	{
		if ( !params[SHADERSRGBREAD360]->IsDefined() )
			params[SHADERSRGBREAD360]->SetIntValue( 0 );
		if ( !params[SHADOWDEPTH]->IsDefined() )
			params[SHADOWDEPTH]->SetIntValue( 0 );
		if ( !params[BUMPMAP]->IsDefined() )
			params[BUMPMAP]->SetStringValue( "cable/cablenormalmap" );
		SET_FLAGS2( MATERIAL_VAR2_IS_SPRITECARD );
	}

	SHADER_FALLBACK
	{
		return NULL;
	}

	SHADER_INIT
	{
		SET_FLAGS2( MATERIAL_VAR2_LIGHTING_VERTEX_LIT );
		LoadTexture( BASETEXTURE, TEXTUREFLAGS_SRGB );
		LoadBumpMap( BUMPMAP );
	}

	SHADER_DRAW
	{
		g_DX12Constants.shadowmapPassAdmitted = true;
		const bool bShadowDepth = params[SHADOWDEPTH]->GetIntValue() != 0;

		SHADOW_STATE
		{
			pShaderShadow->EnableCulling( false );
			if ( bShadowDepth )
			{
				pShaderShadow->EnableColorWrites( false );
				pShaderShadow->EnableAlphaWrites( false );
				pShaderShadow->EnablePolyOffset( SHADER_POLYOFFSET_SHADOW_BIAS );
			}
			else
			{
				pShaderShadow->EnableAlphaWrites( true );
				pShaderShadow->EnableTexture( SHADER_SAMPLER0, true );
				pShaderShadow->EnableSRGBRead( SHADER_SAMPLER0, true );
				pShaderShadow->EnableTexture( SHADER_SAMPLER1, true );
				pShaderShadow->EnableSRGBWrite( true );
				FogToFogColor();
			}
			int nTexCoordDimensions[] = { 4, 4, 4, 4 };
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION | VERTEX_COLOR,
				4, nTexCoordDimensions, 0 );
			DECLARE_STATIC_VERTEX_SHADER( l4d2_splinerope_vs51 );
			SET_STATIC_VERTEX_SHADER( l4d2_splinerope_vs51 );
			DECLARE_STATIC_PIXEL_SHADER( l4d2_splinerope_ps51 );
			SET_STATIC_PIXEL_SHADER_COMBO( SHADOWDEPTH, bShadowDepth );
			SET_STATIC_PIXEL_SHADER( l4d2_splinerope_ps51 );
		}
		DYNAMIC_STATE
		{
			LoadModelViewMatrixIntoVertexShaderConstant( 48 );
			LoadProjectionMatrixIntoVertexShaderConstant( 51 );
			ShaderViewport_t viewport;
			pShaderAPI->GetViewports( &viewport, 1 );
			const float flMinPixelSize = g_pHardwareConfig->IsAAEnabled() ? 0.0f :
				rope_min_pixel_diameter.GetFloat() / (float)viewport.m_nWidth;
			float vMinPixelSize[4] = { flMinPixelSize, flMinPixelSize, flMinPixelSize, flMinPixelSize };
			DX12SetVertexShaderConstant( 55, vMinPixelSize );
			BindTexture( SHADER_SAMPLER0, BASETEXTURE, FRAME );
			BindTexture( SHADER_SAMPLER1, BUMPMAP );
			if ( !bShadowDepth )
			{
				pShaderAPI->SetPixelShaderFogParams( 0 );
				float vEyePos[4];
				pShaderAPI->GetWorldSpaceCameraPosition( vEyePos );
				vEyePos[3] = 0.0f;
				DX12SetPixelShaderConstant( 1, vEyePos );
			}
			DECLARE_DYNAMIC_VERTEX_SHADER( l4d2_splinerope_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( l4d2_splinerope_vs51 );
			DECLARE_DYNAMIC_PIXEL_SHADER( l4d2_splinerope_ps51 );
			SET_DYNAMIC_PIXEL_SHADER( l4d2_splinerope_ps51 );
		}
		Draw();
	}
END_SHADER
