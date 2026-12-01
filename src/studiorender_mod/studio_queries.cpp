// Answer synchronous studio geometry, material and performance queries.
#include "studio_loader.h"

#include "tier1/utlbuffer.h"

namespace studio
{
namespace
{
int AppendMaterial( IMaterial *pMaterial, int found, IMaterial **ppMaterials )
{
	if ( !pMaterial )
		return found;
	for ( int i = 0; i < found; ++i )
	{
		if ( ppMaterials[i] == pMaterial )
			return found;
	}
	ppMaterials[found] = pMaterial;
	return found + 1;
}

constexpr int kQueryBones = GetTriangles_Output_t::kPoseToWorldCount;

bool UsesHighBones( const CPreparedVertex &src )
{
	for ( int i = 0; i < src.m_BoneCount; ++i )
	{
		if ( src.m_Bones[i] >= kQueryBones && src.m_BoneWeights[i] > 0 )
			return true;
	}
	return false;
}

void CopyVertex( const CPreparedVertex &src, GetTriangles_Vertex_t &dst )
{
	dst.m_Position = src.m_Position;
	dst.m_Normal = src.m_Normal;
	dst.m_TangentS = src.m_Tangent;
	dst.m_TexCoord = src.m_TexCoord;
	dst.m_BoneWeight.Init();
	dst.m_NumBones = src.m_BoneCount;
	for ( int i = 0; i < 4; ++i )
	{
		dst.m_BoneIndex[i] = i < src.m_BoneCount && src.m_Bones[i] < kQueryBones ? src.m_Bones[i] : 0;
		if ( i < src.m_BoneCount )
			dst.m_BoneWeight[i] = src.m_BoneWeights[i];
	}
}

void BakeVertex( const CPreparedVertex &src, const matrix3x4_t *pPose, int identitySlot, GetTriangles_Vertex_t &dst )
{
	Vector position( 0, 0, 0 ), normal( 0, 0, 0 ), tangent( 0, 0, 0 );
	float total = 0;
	for ( int i = 0; i < src.m_BoneCount; ++i )
	{
		const float weight = src.m_BoneWeights[i];
		if ( weight <= 0 )
			continue;
		const auto &bone = pPose[src.m_Bones[i]];
		Vector p, n, t;
		VectorTransform( src.m_Position, bone, p );
		VectorRotate( src.m_Normal, bone, n );
		VectorRotate( src.m_Tangent.AsVector3D(), bone, t );
		position += p * weight;
		normal += n * weight;
		tangent += t * weight;
		total += weight;
	}
	if ( total > 0 )
	{
		dst.m_Position = position;
		dst.m_Normal = normal;
		dst.m_TangentS.Init( tangent.x, tangent.y, tangent.z, src.m_Tangent.w );
	}
	dst.m_NumBones = 1;
	dst.m_BoneWeight.Init( 1, 0, 0, 0 );
	for ( int &index : dst.m_BoneIndex )
		index = 0;
	dst.m_BoneIndex[0] = identitySlot;
}

int FindIdentitySlot( const CPreparedList &list, bool &bakeAll )
{
	const auto &model = *list.m_pModel;
	bool needIdentity = false;
	bool used[kQueryBones]{};
	for ( int b = 0; b < model.m_BodyParts.Count(); ++b )
	{
		const auto meshes = model.m_Submodels[list.Submodel( b )].m_Meshes;
		for ( int m = meshes.m_First; m < meshes.m_First + meshes.m_Count; ++m )
		{
			const auto vertices = model.m_Meshes[m].m_Vertices;
			for ( int v = vertices.m_First; v < vertices.m_First + vertices.m_Count; ++v )
			{
				const auto &src = model.m_Vertices[v];
				for ( int i = 0; i < src.m_BoneCount; ++i )
				{
					if ( src.m_BoneWeights[i] == 0 )
						continue;
					const int bone = src.m_Bones[i];
					if ( bone < kQueryBones )
						used[bone] = true;
					else
						needIdentity = true;
				}
			}
		}
	}
	if ( !needIdentity )
		return -1;
	for ( int i = 0; i < kQueryBones; ++i )
	{
		if ( !used[i] )
			return i;
	}
	// Every ABI slot has a live user. Bake the complete result to one identity transform.
	bakeAll = true;
	return 0;
}
} // namespace

CPreparedList SelectList( const CPreparedModel &model, int lod, int body, int skin )
{
	const auto &hw = model.m_Hardware;
	lod = lod == USESHADOWLOD ? hw.m_NumLODs - 1 : clamp( lod, hw.m_RootLOD, hw.m_NumLODs - 1 );
	return { &model, lod, MAX( body, 0 ), skin >= 0 && skin < model.m_SkinCount ? skin : 0 };
}

int CPreparedList::Submodel( int bodyPart ) const
{
	const auto &body = m_pModel->m_BodyParts[bodyPart];
	return body.m_Submodels.m_First + ( m_Body / body.m_Base ) % body.m_Submodels.m_Count;
}

CStudioRange CPreparedList::Strips( int bodyPart ) const
{
	const auto &lod = m_pModel->m_Lods[m_Lod];
	return m_pModel->m_SubmodelStrips[lod.m_SubmodelStrips.m_First + Submodel( bodyPart )];
}

IMaterial *CPreparedList::Material( int materialSlot ) const
{
	const auto &lod = m_pModel->m_Lods[m_Lod];
	return m_pModel
	    ->m_SkinMaterials[lod.m_SkinMaterials.m_First + m_Skin * m_pModel->m_MaterialSlotCount + materialSlot];
}

int GetMaterialList( const studiohdr_t &hdr, int count, IMaterial **ppMaterials )
{
	if ( count <= 0 || hdr.length < int( sizeof( hdr ) ) )
		return 0;
	const CStudioBytes bytes( &hdr, hdr.length );
	const auto *pTextures = bytes.Array<mstudiotexture_t>( &hdr, hdr.textureindex, hdr.numtextures );
	const auto *pDirs = bytes.Array<int>( &hdr, hdr.cdtextureindex, hdr.numcdtextures );
	if ( !pTextures || !pDirs )
		return 0;
	for ( int i = 0; i < hdr.numcdtextures; ++i )
	{
		if ( !bytes.String( &hdr, pDirs[i] ) )
			return 0;
	}
	int found = 0;
	for ( int i = 0; i < hdr.numtextures && found < count; ++i )
	{
		if ( const auto *pName = bytes.String( pTextures + i, pTextures[i].sznameindex ) )
			found = AppendMaterial( FindModelMaterial( hdr, pName ), found, ppMaterials );
	}
	return found;
}

int GetMaterialList( const CPreparedList &list, int count, IMaterial **ppMaterials )
{
	const auto &model = *list.m_pModel;
	int found = 0;
	// The body/skin query has no LOD parameter. Include replacement materials used at lower LODs.
	for ( int lod = model.m_Hardware.m_RootLOD; lod < model.m_Hardware.m_NumLODs && found < count; ++lod )
	{
		CPreparedList selected = list;
		selected.m_Lod = lod;
		for ( int b = 0; b < model.m_BodyParts.Count() && found < count; ++b )
		{
			const auto &meshes = model.m_Submodels[selected.Submodel( b )].m_Meshes;
			for ( int m = meshes.m_First; m < meshes.m_First + meshes.m_Count && found < count; ++m )
			{
				IMaterial *pMaterial = selected.Material( model.m_Meshes[m].m_MaterialSlot );
				found = AppendMaterial( pMaterial, found, ppMaterials );
			}
		}
	}
	return found;
}

void GetPerfStats( DrawModelResults_t &out, const CPreparedList &list, CUtlBuffer *pSpew, IMaterial *pForcedMaterial )
{
	out.m_ActualTriCount = out.m_TextureMemoryBytes = out.m_NumHardwareBones = out.m_NumBatches = out.m_NumMaterials =
	    0;
	out.m_Materials.RemoveAll();
	const auto &model = *list.m_pModel;
	bool bones[MAXSTUDIOBONES]{};
	const int forcedPasses = pForcedMaterial ? pForcedMaterial->GetNumPasses() : 0;
	for ( int b = 0; b < model.m_BodyParts.Count(); ++b )
	{
		const auto range = list.Strips( b );
		int currentMesh = -1;
		int passes = 0;
		for ( int i = range.m_First; i < range.m_First + range.m_Count; ++i )
		{
			const auto &strip = model.m_Strips[i];
			if ( currentMesh != strip.m_Mesh )
			{
				currentMesh = strip.m_Mesh;
				auto *pMaterial = list.Material( strip.m_MaterialSlot );
				passes = pForcedMaterial ? forcedPasses : pMaterial->GetNumPasses();
				const int bytes = pMaterial->GetTextureMemoryBytes();
				out.m_TextureMemoryBytes += bytes;
				++out.m_NumMaterials;
				if ( out.m_Materials.Count() < MAX_DRAW_MODEL_INFO_MATERIALS )
					out.m_Materials.AddToTail( pMaterial );
				if ( pSpew )
					pSpew->Printf( "    material: %s\n        numPasses:%d\n        texture memory: %d\n",
					               pMaterial->GetName(), passes, bytes );
			}
			const int tris = strip.m_SourceIndices.m_Count / 3;
			out.m_ActualTriCount += tris * passes;
			++out.m_NumBatches;
			if ( pSpew )
				pSpew->Printf( "        %s%s: %d tris, %d palette slots\n",
				               strip.m_Flags & ( MESHGROUP_IS_FLEXED | MESHGROUP_IS_DELTA_FLEXED ) ? "flexed " : "",
				               strip.m_Flags & MESHGROUP_IS_HWSKINNED ? "hwskinned" : "swskinned", tris,
				               strip.m_Palette.m_Count );
			for ( int p = strip.m_Palette.m_First; p < strip.m_Palette.m_First + strip.m_Palette.m_Count; ++p )
			{
				const auto bone = model.m_Palettes[p];
				out.m_NumHardwareBones += !bones[bone];
				bones[bone] = true;
			}
		}
	}
	if ( pSpew )
		pSpew->PutChar( '\0' );
}

void GetTriangles( const CPreparedList &list, const matrix3x4_t *pBones, GetTriangles_Output_t &out )
{
	out.m_MaterialBatches.RemoveAll();
	const auto &model = *list.m_pModel;
	const int boneCount = model.m_InverseBinds.Count();
	bool bakeAll = false;
	int identitySlot = -1;
	matrix3x4_t fullPose[MAXSTUDIOBONES];
	if ( boneCount > kQueryBones )
	{
		identitySlot = FindIdentitySlot( list, bakeAll );
		if ( identitySlot >= 0 )
		{
			for ( int i = 0; i < boneCount; ++i )
				ConcatTransforms( pBones[i], model.m_InverseBinds[i], fullPose[i] );
			if ( !bakeAll )
				memcpy( out.m_PoseToWorld, fullPose, sizeof( out.m_PoseToWorld ) );
			SetIdentityMatrix( out.m_PoseToWorld[identitySlot] );
		}
		else
		{
			for ( int i = 0; i < kQueryBones; ++i )
				ConcatTransforms( pBones[i], model.m_InverseBinds[i], out.m_PoseToWorld[i] );
		}
	}
	else if ( boneCount )
		BuildPose( model, list.m_Lod, pBones, out.m_PoseToWorld );

	for ( int b = 0; b < model.m_BodyParts.Count(); ++b )
	{
		const auto meshes = model.m_Submodels[list.Submodel( b )].m_Meshes;
		const auto strips = list.Strips( b );
		int s = strips.m_First;
		for ( int m = meshes.m_First; m < meshes.m_First + meshes.m_Count; ++m )
		{
			const auto &mesh = model.m_Meshes[m];
			auto &batch = out.m_MaterialBatches[out.m_MaterialBatches.AddToTail()];
			batch.m_pMaterial = list.Material( mesh.m_MaterialSlot );
			batch.m_Verts.SetCount( mesh.m_Vertices.m_Count );
			for ( int v = 0; v < mesh.m_Vertices.m_Count; ++v )
			{
				const auto &src = model.m_Vertices[mesh.m_Vertices.m_First + v];
				auto &dst = batch.m_Verts[v];
				CopyVertex( src, dst );
				if ( identitySlot >= 0 && ( bakeAll || UsesHighBones( src ) ) )
					BakeVertex( src, fullPose, identitySlot, dst );
			}
			for ( ; s < strips.m_First + strips.m_Count && model.m_Strips[s].m_Mesh == m; ++s )
			{
				const auto &strip = model.m_Strips[s];
				const int first = batch.m_TriListIndices.AddMultipleToTail( strip.m_SourceIndices.m_Count );
				for ( int i = 0; i < strip.m_SourceIndices.m_Count; ++i )
				{
					const int drawVertex = model.m_SourceIndices[strip.m_SourceIndices.m_First + i];
					batch.m_TriListIndices[first + i] = model.m_VertexRemap[strip.m_VertexRemap.m_First + drawVertex];
				}
			}
		}
	}
}
} // namespace studio
