// Draws the luxel grid in lightmap UV space.
#include "BaseVSShaderDX12.h"
#include "materialsystem/ishadersystem_declarations.h"
#include "debugluxel_ps51.inc"
#include "debugluxel_vs51.inc"
#include "tier0/memdbgon.h"

BEGIN_VS_SHADER_FLAGS( DebugLuxels, "Lightmap luxel grid", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( NOSCALE, SHADER_PARAM_TYPE_BOOL, "0", "Use unscaled lightmap UVs" )
	END_SHADER_PARAMS

	SHADER_INIT_PARAMS()
	{
		SET_FLAGS( MATERIAL_VAR_NO_DEBUG_OVERRIDE );
		SET_FLAGS2( MATERIAL_VAR2_LIGHTING_LIGHTMAP );
		SET_FLAGS2( MATERIAL_VAR2_SUPPORTS_HW_SKINNING );
	}

	SHADER_INIT
	{
		LoadTexture( BASETEXTURE );
	}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			pShaderShadow->EnableTexture( SHADER_SAMPLER0, true );
			SetDefaultBlendingShadowState( BASETEXTURE );
			DisableFog();
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 2, nullptr, 0 );

			DECLARE_STATIC_VERTEX_SHADER( debugluxel_vs51 );
			SET_STATIC_VERTEX_SHADER( debugluxel_vs51 );
			DECLARE_STATIC_PIXEL_SHADER( debugluxel_ps51 );
			SET_STATIC_PIXEL_SHADER( debugluxel_ps51 );
		}
		DYNAMIC_STATE
		{
			BindTexture( SHADER_SAMPLER0, BASETEXTURE, FRAME );
			int width = 1, height = 1;
			if ( !params[NOSCALE]->GetIntValue() )
				pShaderAPI->GetLightmapDimensions( &width, &height );
			const float luxelScale[4] = { float( width ), float( height ), 0.0f, 0.0f };
			DX12SetVertexShaderConstant( VERTEX_SHADER_SHADER_SPECIFIC_CONST_0, luxelScale );

			DECLARE_DYNAMIC_VERTEX_SHADER( debugluxel_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( debugluxel_vs51 );
			DECLARE_DYNAMIC_PIXEL_SHADER( debugluxel_ps51 );
			SET_DYNAMIC_PIXEL_SHADER( debugluxel_ps51 );
			// The lightmap coordinates select the grid, not a shadow receiver.
			g_DX12Constants.shadowmapPassAdmitted = true;
		}
		Draw();
	}
END_SHADER
