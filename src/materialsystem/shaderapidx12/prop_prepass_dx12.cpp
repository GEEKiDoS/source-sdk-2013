//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Emit prepared static props from the real material's current shader passes. A run lives
//          only through one material dispatch and never names a previously recorded snapshot.
//=============================================================================//

#include "shaderapi_dx12.h"
#include "shaderdevice_dx12.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imaterialvar.h"
#include "renderparm.h"
#include "tier2/tier2.h"
#include "tier1/convar.h"
#include <cstring>

namespace shaderapidx12
{
float NativePropLodError( bool alphaTested );
void RecordNativePropLod( bool depth, unsigned authored, unsigned drawn );

namespace
{
constexpr int kInstanceRows = 64;

bool FlagEnabled( IMaterial &material, const char *pName, unsigned &token )
{
	IMaterialVar *pVar = material.FindVarFast( pName, &token );
	return pVar && pVar->GetIntValue() != 0;
}

bool MayDrawPbrModel( IMaterial &material )
{
	const char *pShader = material.GetShaderName();
	if ( !V_stricmp( pShader, "VertexLitGeneric" ) || !V_stricmp( pShader, "PBR_VertexLitGeneric" ) ||
		!V_stricmp( pShader, "PBR_Skin" ) )
	{
		// The adapter may issue unrelated extra passes after the base PBR draw. Those must stay instance-ordered.
		static unsigned cloak, emissive, flesh;
		return !FlagEnabled( material, "$cloakpassenabled", cloak ) &&
			!FlagEnabled( material, "$emissiveblendenabled", emissive ) &&
			!FlagEnabled( material, "$fleshinteriorenabled", flesh );
	}
	return !V_stricmp( pShader, "PBR" ) || !V_stricmp( pShader, "PBR_Metalness" ) ||
		!V_stricmp( pShader, "PBR_Specular" );
}
} // namespace

struct CShaderAPIDX12::PropRangeDrawDX12
{
	const CStudioPropRange &range;
	const CStudioPropInstance *instances;
	const PropLodDX12 *lod;
	const int *levels;
	int count;
	bool consumed = false;
};

bool CShaderAPIDX12::SubmitPropRange( const CStudioPropRange &range, const CStudioPropInstance *pInstances, int count )
{
	if ( !m_pDevice || !g_pMaterialSystem || m_pPropRangeDraw || range.m_Pass != StudioPropPass::Surface ||
		!( m_bDepthPrepass || m_bDepthPrepassResolved || m_ScreenSpace.active ) || m_bSkyboxPass ||
		m_ScreenSpace.contactReplay || MotionPassActive() || m_pDevice->Lighting().ShadowPassActive() ||
		( m_RenderingInts[INT_RENDERPARM_DX12_VIEW_FLAGS] & ( DX12_VIEW_FLAG_REFLECTION | DX12_VIEW_FLAG_REFRACTION ) ) ||
		InFlashlightMode() || m_bStencilEnabled || m_bColorWriteOverride || m_bAlphaWriteOverride ||
		m_bOverrideDepthEnable || m_bMorphing || m_Deformations.Count() != 0 ||
		m_hBoundGS != GEOMETRY_SHADER_HANDLE_INVALID )
		return false;

	IMaterial &material = *range.m_pMaterial;
	if ( material.HasProxy() || material.IsTranslucent() || material.GetMaterialVarFlag( MATERIAL_VAR_DECAL ) ||
		!MayDrawPbrModel( material ) )
		return false;

	auto &mesh = *static_cast<CMeshDX12 *>( range.m_pMesh );
	const CStudioPropInstance &first = pInstances[0];
	// The array ABI does not carry independent lighting/material state. A baked colour stream is valid on a singleton
	// and its registered mesh+pose determines the origin inside DrawMaterialMesh. Texture lightmaps use DrawSurface.
	if ( mesh.IsDynamic() || mesh.FlexMesh() || first.m_pLightmap || ( count > 1 && first.m_pColorMesh ) )
		return false;
	if ( first.m_pColorMesh )
	{
		auto &colorMesh = *static_cast<CMeshDX12 *>( first.m_pColorMesh );
		const auto &colors = colorMesh.Vertices();
		const size_t bytes = size_t( colors.WrittenCount() ) * colors.Stride();
		if ( colorMesh.IsDynamic() || !colors.Stride() || size_t( first.m_ColorOffsetInBytes ) >= bytes )
			return false;
	}

	const bool alpha = material.IsAlphaTested();
	const float maxError = NativePropLodError( alpha );
	const auto *pLod = maxError > 0.f ? FindPropLod( mesh, range.m_FirstIndex, range.m_IndexCount, alpha ) : nullptr;
	CMatRenderContextPtr ctx( g_pMaterialSystem );
	static unsigned lightmapToken;
	if ( IMaterialVar *pVar = material.FindVarFast( "$lightmap", &lightmapToken ) )
		pVar->SetUndefined();
	ctx->SetNumBoneWeights( 0 );
	ctx->Bind( &material );
	mesh.SetPrimitiveType( MATERIAL_TRIANGLES );
	mesh.SetColorMesh( first.m_pColorMesh, first.m_ColorOffsetInBytes );

	// DrawPBR selects its single/split pass sequence from the representative's distance. Do not share a
	// material execution with an instance on the other side of that threshold, even in a depth prepass.
	float split = 0.f;
	if ( count > 1 )
	{
		static ConVarRef splitDistance( "r_pbr_light_passes_distance", true );
		split = splitDistance.GetFloat();
	}
	const float splitSquared = split * split;
	Vector eye;
	if ( split > 0.f )
		ctx->GetWorldSpaceCameraPosition( &eye );
	const auto inSplitRange = [&]( const matrix3x4_t &model )
	{
		Vector origin;
		MatrixGetColumn( model, 3, origin );
		return origin.DistToSqr( eye ) <= splitSquared;
	};

	const Vector savedOrigin = m_LightingOrigin;
	bool consumed = false;
	for ( int i = 0; i < count; )
	{
		int end = i + 1;
		const bool splitFirst = split > 0.f && inSplitRange( pInstances[i].m_ModelToWorld );
		while ( end < count && end - i < kInstanceRows &&
			( split <= 0.f || inSplitRange( pInstances[end].m_ModelToWorld ) == splitFirst ) )
			++end;

		int levels[kInstanceRows];
		for ( int j = i; j < end; ++j )
		{
			int level = -1;
			if ( pLod )
			{
				float pixels = pInstances[j].m_PixelWidth;
				if ( pixels <= 0.f )
				{
					Vector origin;
					MatrixGetColumn( pInstances[j].m_ModelToWorld, 3, origin );
					pixels = ctx->ComputePixelWidthOfSphere( origin, 0.5f );
				}
				if ( pixels > 0.f )
					for ( int candidate = pLod->levelCount - 1; candidate >= 0; --candidate )
						if ( pLod->levels[candidate].error * pixels <= maxError )
						{
							level = candidate;
							break;
						}
			}
			levels[j - i] = level;
		}

		ctx->LoadMatrix( pInstances[i].m_ModelToWorld );
		PropRangeDrawDX12 draw{ range, pInstances + i, pLod, levels, end - i };
		m_pPropRangeDraw = &draw;
		static ConVarRef workerModels( "r_dx12_worker_models" );
		if ( workerModels.GetBool() )
			DrawOpaqueRange( &mesh, range.m_FirstIndex, range.m_IndexCount );
		else
			mesh.Draw( range.m_FirstIndex, range.m_IndexCount );
		m_pPropRangeDraw = nullptr;
		if ( !draw.consumed )
			break; // the material selected its non-PBR adapter; no geometry was submitted
		consumed = true;
		i = end;
	}
	m_LightingOrigin = savedOrigin;
	if ( first.m_pColorMesh )
		mesh.SetColorMesh( nullptr, 0 );
	return consumed;
}

bool CShaderAPIDX12::RenderPropPass( CMeshDX12 &mesh )
{
	auto &draw = *m_pPropRangeDraw;
	if ( static_cast<IMesh *>( &mesh ) != draw.range.m_pMesh )
		return false;

	constexpr const char *kModelVS = "pbr_model_vs51";
	if ( V_strcmp( m_ActiveSnapshot.vertexShaderName.c_str(), kModelVS ) ||
		V_strcmp( m_ActiveSnapshot.pixelShaderName.c_str(), "pbr_model_ps51" ) )
		return true; // The public fallback will run the adapter in order.
	draw.consumed = true;

	const bool depth = m_bDepthPrepass;
	if ( depth && ( m_ActiveSnapshot.translucent || !m_ActiveSnapshot.depthTest || !m_ActiveSnapshot.depthWrite ||
		m_ActiveSnapshot.polygonOffset == SHADER_POLYOFFSET_DECAL ) )
		return true;

	auto &vertices = mesh.DrawVertices();
	VertexBindingDX12 streams[16]{};
	streams[0] = { &vertices, 0, 0, uint32( vertices.WrittenCount() ), 1, mesh.GetVertexFormat() };
	if ( IMesh *pColor = mesh.ColorMesh() )
	{
		auto &colors = static_cast<CMeshDX12 *>( pColor )->Vertices();
		const uint32 offset = static_cast<uint32>( mesh.ColorOffset() );
		const uint32 bytes = uint32( colors.WrittenCount() ) * colors.Stride();
		streams[1] = { &colors, offset, 0, ( bytes - offset ) / colors.Stride(), 1, colors.GetVertexFormat() };
	}

	const uint64 token = uint64( reinterpret_cast<uintptr_t>( static_cast<IMesh *>( &mesh ) ) );
	const VMatrix representative = m_Matrices[MATERIAL_MODEL];
	const int vertexIndex = m_nVertexShaderIndex;
	const ShaderRecordDX12 *pInstanced = nullptr;
	if ( depth && draw.count > 1 && !( vertexIndex & 6 ) )
		pInstanced = ResolveNamedShader( kModelVS, false, m_ActiveSnapshot.staticVertexIndex,
			vertexIndex | dx12native::kPbrModelVsInstanced );

	// The callback runs inside the material dispatcher. The eye, wind, time and lighting rows have just been
	// resolved by the real shader. Array instances have the same installed lighting, not a guessed per-model cube.
	// DrawBuffers and ReplayRunDraw independently resolve each instance's receiver and choose its own bindings.
	m_ReplayRun.valid = false;
	m_ReplayRun.recording = draw.count > 1;
	for ( int i = 0; i < draw.count; )
	{
		const int level = draw.levels[i];
		auto *pIndices = &mesh.DrawIndices();
		int firstIndex = draw.range.m_FirstIndex, indexCount = draw.range.m_IndexCount;
		if ( level >= 0 )
		{
			pIndices = draw.lod->indices.get();
			firstIndex = draw.lod->levels[level].firstIndex;
			indexCount = draw.lod->levels[level].indexCount;
		}

		int copies = 1;
		if ( pInstanced && pInstanced->legacyBytecode.IsEmpty() )
		{
			int end = i + 1;
			while ( end < draw.count && draw.levels[end] == level )
				++end;
			if ( end - i > 1 )
			{
				float rows[kInstanceRows][12];
				copies = end - i;
				for ( int row = 0; row < copies; ++row )
					memcpy( rows[row], draw.instances[i + row].m_ModelToWorld.Base(), sizeof( rows[row] ) );
				const size_t bytes = sizeof( rows[0] ) * copies;
				D3D12_GPU_VIRTUAL_ADDRESS address;
				if ( m_Pipeline.UploadTransient( rows, bytes, bytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT,
					m_pDevice->NextFenceValue(), address ) )
				{
					m_PropInstances.instances = static_cast<UINT>( copies );
					m_PropInstances.transforms = address;
					SetVertexShaderIndex( vertexIndex | dx12native::kPbrModelVsInstanced );
				}
				else
					copies = 1;
			}
		}

		if ( i != 0 )
		{
			m_Matrices[MATERIAL_MODEL].Init( draw.instances[i].m_ModelToWorld );
			m_bTransformsDirty = true;
		}
		const uint64 drawsBefore = m_DrawStats.draws;
		if ( copies > 1 || !m_ReplayRun.valid ||
			!ReplayRunDraw( streams, pIndices, firstIndex, indexCount, token, &mesh ) )
			DrawBuffers( streams, pIndices, 0, MATERIAL_TRIANGLES, firstIndex, indexCount, true, token, &mesh );
		if ( copies > 1 )
		{
			m_PropInstances = {};
			SetVertexShaderIndex( vertexIndex );
		}
		i += copies;
		if ( m_DrawStats.draws == drawsBefore )
			continue;
		if ( copies > 1 )
		{
			++m_DrawStats.prepassPropInstancedDraws;
			m_DrawStats.prepassPropInstances += copies;
		}
		++m_DrawStats.nativePropPassDraws;
		if ( level >= 0 )
		{
			m_DrawStats.prepassPropLodDraws += copies;
			m_DrawStats.prepassPropLodTriangles[0] += uint64( copies ) * ( draw.range.m_IndexCount / 3 );
			m_DrawStats.prepassPropLodTriangles[1] += uint64( copies ) * ( indexCount / 3 );
		}
		RecordNativePropLod( depth, copies * ( draw.range.m_IndexCount / 3 ), copies * ( indexCount / 3 ) );
	}
	m_ReplayRun.recording = m_ReplayRun.valid = false;
	if ( draw.count > 1 )
	{
		m_Matrices[MATERIAL_MODEL] = representative;
		m_bTransformsDirty = true;
		CommitTransforms();
	}
	return true;
}
} // namespace shaderapidx12
