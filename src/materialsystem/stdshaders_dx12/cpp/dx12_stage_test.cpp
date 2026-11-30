// Developer screen overlay for comparing plain, GS, and two flat tessellation draws on the same mesh.
#include "BaseVSShaderDX12.h"
#include "ishadershadowdx12.h"
#include "dx12_stage_test_hs51.inc"
#include "dx12_stage_test_vs51.inc"
#include "tier0/memdbgon.h"

BEGIN_VS_SHADER_FLAGS( DX12_StageTest, "Validate DX12 extra stages with r_screenoverlay", SHADER_NOT_EDITABLE )
	BEGIN_SHADER_PARAMS
		SHADER_PARAM( MODE, SHADER_PARAM_TYPE_INTEGER, "0", "0 plain, 1 passthrough GS, 2 tess factor 1, 3 factor 4" )
	END_SHADER_PARAMS

	SHADER_INIT_PARAMS()
	{
		// r_screenoverlay submits a screen-space rectangle (triangle list) for this flag.
		SET_FLAGS2( MATERIAL_VAR2_NEEDS_FULL_FRAME_BUFFER_TEXTURE );
	}

	SHADER_FALLBACK
	{
		return Sys_GetFactory( "shaderapidx12" ) ? nullptr : "UnlitGeneric";
	}

	SHADER_INIT
	{
	}

	SHADER_DRAW
	{
		SHADOW_STATE
		{
			pShaderShadow->EnableDepthTest( false );
			pShaderShadow->EnableDepthWrites( false );
			pShaderShadow->EnableCulling( false );
			pShaderShadow->VertexShaderVertexFormat( VERTEX_POSITION, 0, nullptr, 0 );
			IShaderShadowDX12 *pStages = GetShaderShadowDX12( pShaderShadow );
			const int mode = pStages ? params[MODE]->GetIntValue() : 0;
			const bool tessellated = mode == 2 || mode == 3;
			dx12_stage_test_vs51_Static_Index vs;
			vs.SetTESSELLATED( tessellated );
			pShaderShadow->SetVertexShader( "dx12_stage_test_vs51", vs.GetIndex() );
			pShaderShadow->SetPixelShader( "dx12_stage_test_ps51", 0 );
			if ( mode == 1 )
				pStages->SetGeometryShader( "dx12_stage_test_gs51" );
			else if ( tessellated )
			{
				dx12_stage_test_hs51_Static_Index hs;
				hs.SetFACTOR4( mode == 3 );
				pStages->SetHullShader( "dx12_stage_test_hs51", hs.GetIndex() );
				pStages->SetDomainShader( "dx12_stage_test_ds51" );
			}
		}
		DYNAMIC_STATE
		{
			const float stageConstants[] = { 1.0f, 1.0f, 0.0f, 0.0f };
			pShaderAPI->SetVertexShaderConstant( VERTEX_SHADER_SHADER_SPECIFIC_CONST_0, stageConstants );
			pShaderAPI->SetVertexShaderIndex( 0 );
			pShaderAPI->SetPixelShaderIndex( 0 );
		}
		Draw();
	}
END_SHADER
