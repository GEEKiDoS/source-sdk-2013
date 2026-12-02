#include "BaseVSShaderDX12.h"
#include "shadow_depth_restore_ps51.inc"
#include "shadow_depth_restore_vs51.inc"
#include "shadow_sky_depth_vs51.inc"
#include "tier0/memdbgon.h"

BEGIN_VS_SHADER_FLAGS( ShadowDepthRestore, "Copy a depth rectangle", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( SRCDEPTH, SHADER_PARAM_TYPE_TEXTURE, "", "Source depth page" )
		SHADER_PARAM( TEXELOFFSET, SHADER_PARAM_TYPE_VEC4, "[0 0 0 0]", "Source minus destination texel origin" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT_PARAMS() {}
	SHADER_INIT() {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			// There are no RTVs. Keep the PS, which writes SV_Depth.
			pShaderShadow->EnableDepthWrites( true );
			pShaderShadow->DepthFunc( SHADER_DEPTHFUNC_ALWAYS );
			pShaderShadow->EnableCulling( false );
			pShaderShadow->EnableTexture( SHADER_SAMPLER0, true );
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 0, nullptr, 0 );
			DECLARE_STATIC_VERTEX_SHADER( shadow_depth_restore_vs51 );
			SET_STATIC_VERTEX_SHADER( shadow_depth_restore_vs51 );
			DECLARE_STATIC_PIXEL_SHADER( shadow_depth_restore_ps51 );
			SET_STATIC_PIXEL_SHADER( shadow_depth_restore_ps51 );
		}
		DYNAMIC_STATE
		{
			BindTexture( SHADER_SAMPLER0, SRCDEPTH );
			float offset[4];
			params[TEXELOFFSET]->GetVecValue( offset, 4 );
			DECLARE_DYNAMIC_VERTEX_SHADER( shadow_depth_restore_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( shadow_depth_restore_vs51 );
			DECLARE_DYNAMIC_PIXEL_SHADER( shadow_depth_restore_ps51 );
			SET_DYNAMIC_PIXEL_SHADER( shadow_depth_restore_ps51 );
			DX12SetPixelShaderConstant( 0, offset, 1 );
		}
		Draw();
	}
END_SHADER

BEGIN_VS_SHADER_FLAGS( ShadowSkyDepth, "Rasterize the sky entry nearest the ground", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT_PARAMS() {}
	SHADER_INIT() {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			pShaderShadow->EnableDepthWrites( true );
			pShaderShadow->DepthFunc( SHADER_DEPTHFUNC_GREATER );
			pShaderShadow->EnableColorWrites( false );
			pShaderShadow->EnableAlphaWrites( false );
			pShaderShadow->EnableCulling( false );
			const int texcoordSize = 1;
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 1, &texcoordSize, 0 );
			DECLARE_STATIC_VERTEX_SHADER( shadow_sky_depth_vs51 );
			SET_STATIC_VERTEX_SHADER( shadow_sky_depth_vs51 );
		}
		DYNAMIC_STATE
		{
			DECLARE_DYNAMIC_VERTEX_SHADER( shadow_sky_depth_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( shadow_sky_depth_vs51 );
		}
		Draw();
	}
END_SHADER
