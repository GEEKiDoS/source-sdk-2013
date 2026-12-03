// Native materials for the client-owned motion and sky depth passes.
#include "BaseVSShaderDX12.h"
#include "shaderapi/ishaderdynamicdx12.h"
#include "motion_object_vs51.inc"
#include "motion_object_ps51.inc"
#include "motion_reproject_ps51.inc"
#include "scene_fullscreen_vs51.inc"
#include "tier0/memdbgon.h"

BEGIN_VS_SHADER_FLAGS( MotionObjectDX12, "Motion geometry replay", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION | VERTEX_FORMAT_COMPRESSED, 1, nullptr, 0 );
			pShaderShadow->EnableDepthWrites( false );
			pShaderShadow->DepthFunc( SHADER_DEPTHFUNC_NEAREROREQUAL );
			pShaderShadow->EnableTexture( SHADER_SAMPLER0, true );
			DECLARE_STATIC_VERTEX_SHADER( motion_object_vs51 );
			SET_STATIC_VERTEX_SHADER( motion_object_vs51 );
			DECLARE_STATIC_PIXEL_SHADER( motion_object_ps51 );
			SET_STATIC_PIXEL_SHADER( motion_object_ps51 );
		}
		DYNAMIC_STATE
		{
			DECLARE_DYNAMIC_VERTEX_SHADER( motion_object_vs51 );
			SET_DYNAMIC_VERTEX_SHADER_COMBO( COMPRESSED_VERTS, vertexCompression == VERTEX_COMPRESSION_ON );
			SET_DYNAMIC_VERTEX_SHADER( motion_object_vs51 );
			DECLARE_DYNAMIC_PIXEL_SHADER( motion_object_ps51 );
			SET_DYNAMIC_PIXEL_SHADER( motion_object_ps51 );
		}
		Draw();
	}
END_SHADER

BEGIN_VS_SHADER_FLAGS( MotionReprojectDX12, "Camera motion reprojection", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( DEPTH, SHADER_PARAM_TYPE_TEXTURE, "", "Native scene depth" )
		SHADER_PARAM( CLIPTOPREVIOUS, SHADER_PARAM_TYPE_MATRIX, "", "Current clip to previous clip" )
		SHADER_PARAM( VIEWPORT, SHADER_PARAM_TYPE_VEC4, "[1 1 0 0]", "Inverse size and origin" )
		SHADER_PARAM( MULTISAMPLED, SHADER_PARAM_TYPE_INTEGER, "0", "Per-sample depth reprojection" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 0, nullptr, 0 );
			pShaderShadow->EnableCulling( false );
			pShaderShadow->EnableDepthTest( false );
			pShaderShadow->EnableDepthWrites( false );
			pShaderShadow->EnableAlphaWrites( true );
			pShaderShadow->EnableTexture( SHADER_SAMPLER0, true );
			DECLARE_STATIC_VERTEX_SHADER( scene_fullscreen_vs51 );
			SET_STATIC_VERTEX_SHADER( scene_fullscreen_vs51 );
			DECLARE_STATIC_PIXEL_SHADER( motion_reproject_ps51 );
			SET_STATIC_PIXEL_SHADER( motion_reproject_ps51 );
		}
		DYNAMIC_STATE
		{
			TextureViewDX12 view;
			view.format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			GetShaderDynamicDX12( pShaderAPI )->BindPixelTexture( 0, 0, params[DEPTH]->GetTextureValue(), view );
			DX12SetPixelShaderConstant( 0, params[CLIPTOPREVIOUS]->GetMatrixValue().Base(), 4 );
			DX12SetPixelShaderConstant( 4, params[VIEWPORT]->GetVecValue(), 1 );
			DECLARE_DYNAMIC_VERTEX_SHADER( scene_fullscreen_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( scene_fullscreen_vs51 );
			DECLARE_DYNAMIC_PIXEL_SHADER( motion_reproject_ps51 );
			SET_DYNAMIC_PIXEL_SHADER_COMBO( MOTION_MSAA, params[MULTISAMPLED]->GetIntValue() );
			SET_DYNAMIC_PIXEL_SHADER( motion_reproject_ps51 );
		}
		Draw();
	}
END_SHADER

BEGIN_VS_SHADER_FLAGS( SkyDepthDX12, "Sky stencil admission and depth restore", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( RESTORE, SHADER_PARAM_TYPE_INTEGER, "0", "Restore clear depth after the skybox" )
	END_SHADER_PARAMS

	SHADER_FALLBACK { return nullptr; }
	SHADER_INIT {}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			const bool restore = params[RESTORE]->GetIntValue() != 0;
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 0, nullptr, 0 );
			pShaderShadow->EnableCulling( false );
			pShaderShadow->EnableColorWrites( false );
			pShaderShadow->EnableAlphaWrites( false );
			pShaderShadow->EnableDepthTest( true );
			pShaderShadow->EnableDepthWrites( restore );
			pShaderShadow->DepthFunc( restore ? SHADER_DEPTHFUNC_ALWAYS : SHADER_DEPTHFUNC_NEAREROREQUAL );
			DECLARE_STATIC_VERTEX_SHADER( scene_fullscreen_vs51 );
			SET_STATIC_VERTEX_SHADER( scene_fullscreen_vs51 );
		}
		DYNAMIC_STATE
		{
			DECLARE_DYNAMIC_VERTEX_SHADER( scene_fullscreen_vs51 );
			SET_DYNAMIC_VERTEX_SHADER( scene_fullscreen_vs51 );
		}
		Draw();
	}
END_SHADER
