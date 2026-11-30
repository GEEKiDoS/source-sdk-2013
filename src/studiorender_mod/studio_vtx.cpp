// Validate the two v7 disk layouts without converting either one into a second blob.
#include "studio_loader.h"

namespace studio
{
namespace
{
using namespace OptimizedModel;

constexpr CVtxLayout kSdk{ sizeof( StripGroupHeader_t ), sizeof( StripHeader_t ) };
constexpr CVtxLayout kExtended{ kSdk.m_GroupStride + 8, kSdk.m_StripStride + 8 };
static_assert( sizeof( Vertex_t ) == 9 && kSdk.m_GroupStride == 25 && kSdk.m_StripStride == 27 );

bool Covers( int first, int count, int limit )
{
	return first >= 0 && first <= limit && count >= 0 && count <= limit - first;
}

bool ValidateGroup( const studiohdr_t &hdr, const mstudiomesh_t &mesh, int lod, const CStudioBytes &bytes,
                    const CVtxLayout &layout, const StripGroupHeader_t &group )
{
	if ( group.numVerts > 65536 || group.numStrips < 0 ||
	     !bytes.Array<Vertex_t>( &group, group.vertOffset, group.numVerts ) ||
	     !bytes.Array<unsigned short>( &group, group.indexOffset, group.numIndices ) ||
	     ( group.numStrips && group.stripOffset < layout.m_GroupStride ) ||
	     !bytes.Span( &group, group.stripOffset, size_t( group.numStrips ) * layout.m_StripStride ) )
		return false;

	for ( int i = 0; i < group.numVerts; ++i )
	{
		const Vertex_t &vertex = *group.pVertex( i );
		if ( vertex.numBones > MAX_NUM_BONES_PER_VERT || vertex.origMeshVertID >= mesh.vertexdata.numLODVertexes[lod] ||
		     ( lod >= hdr.rootLOD && vertex.origMeshVertID >= mesh.numvertices ) )
			return false;
	}
	for ( int i = 0; i < group.numIndices; ++i )
	{
		if ( *group.pIndex( i ) >= group.numVerts )
			return false;
	}
	for ( int i = 0; i < group.numStrips; ++i )
	{
		const StripHeader_t &strip = layout.Strip( group, i );
		if ( !Covers( strip.indexOffset, strip.numIndices, group.numIndices ) ||
		     !Covers( strip.vertOffset, strip.numVerts, group.numVerts ) || strip.numBones < 0 ||
		     ( strip.numIndices && strip.flags != 0 && strip.flags != STRIP_IS_TRILIST &&
		       strip.flags != STRIP_IS_TRISTRIP ) ||
		     ( strip.flags != STRIP_IS_TRISTRIP && strip.numIndices % 3 != 0 ) ||
		     !bytes.Array<BoneStateChangeHeader_t>( &strip, strip.boneStateChangeOffset, strip.numBoneStateChanges ) )
			return false;

		for ( int change = 0; change < strip.numBoneStateChanges; ++change )
		{
			const BoneStateChangeHeader_t &state = *strip.pBoneStateChange( change );
			if ( state.newBoneID == -1 )
				break;
			if ( state.hardwareID < 0 || state.hardwareID >= MAXSTUDIOBONES || state.newBoneID < 0 ||
			     state.newBoneID >= hdr.numbones )
				return false;
		}
	}
	return true;
}

bool ValidateTree( const studiohdr_t &hdr, const CStudioBytes &bytes, const FileHeader_t &file,
                   const CVtxLayout &layout, int &strideEvidence )
{
	const byte *pPreviousGroup = nullptr;
	for ( int b = 0; b < file.numBodyParts; ++b )
	{
		const BodyPartHeader_t &body = *file.pBodyPart( b );
		const mstudiobodyparts_t &mdlBody = *hdr.pBodypart( b );
		if ( body.numModels != mdlBody.nummodels ||
		     !bytes.Array<ModelHeader_t>( &body, body.modelOffset, body.numModels ) )
			return false;

		for ( int m = 0; m < body.numModels; ++m )
		{
			const ModelHeader_t &model = *body.pModel( m );
			const mstudiomodel_t &mdlModel = *mdlBody.pModel( m );
			if ( model.numLODs != file.numLODs ||
			     !bytes.Array<ModelLODHeader_t>( &model, model.lodOffset, model.numLODs ) )
				return false;

			for ( int l = 0; l < model.numLODs; ++l )
			{
				const ModelLODHeader_t &lod = *model.pLOD( l );
				if ( lod.numMeshes != mdlModel.nummeshes || !IsFinite( lod.switchPoint ) ||
				     !bytes.Array<MeshHeader_t>( &lod, lod.meshOffset, lod.numMeshes ) )
					return false;

				for ( int k = 0; k < lod.numMeshes; ++k )
				{
					const MeshHeader_t &mesh = *lod.pMesh( k );
					if ( mesh.numStripGroups < 0 || ( mesh.numStripGroups && mesh.stripGroupHeaderOffset <= 0 ) )
						return false;
					const byte *pFirstGroup = bytes.Span( &mesh, mesh.stripGroupHeaderOffset,
					                                      size_t( mesh.numStripGroups ) * layout.m_GroupStride );
					if ( !pFirstGroup )
						return false;
					if ( mesh.numStripGroups == 0 )
						continue;
					if ( pPreviousGroup && pFirstGroup > pPreviousGroup )
					{
						const auto distance = pFirstGroup - pPreviousGroup;
						strideEvidence +=
						    int( distance % kExtended.m_GroupStride == 0 ) - int( distance % kSdk.m_GroupStride == 0 );
					}
					pPreviousGroup = pFirstGroup;
					for ( int g = 0; g < mesh.numStripGroups; ++g )
					{
						if ( !ValidateGroup( hdr, *mdlModel.pMesh( k ), l, bytes, layout, layout.Group( mesh, g ) ) )
							return false;
					}
				}
			}
		}
	}
	return true;
}
} // namespace

const OptimizedModel::FileHeader_t *ValidateVtx( const studiohdr_t &hdr, const void *pData, size_t size,
                                                 CVtxLayout &layout )
{
	using namespace OptimizedModel;
	if ( size < sizeof( FileHeader_t ) )
		return nullptr;
	const auto &file = *static_cast<const FileHeader_t *>( pData );
	const CStudioBytes bytes( pData, size );
	if ( file.version != OPTIMIZED_MODEL_FILE_VERSION || file.checkSum != hdr.checksum || file.numLODs <= 0 ||
	     file.numLODs > MAX_NUM_LODS || file.numBodyParts != hdr.numbodyparts || file.maxBonesPerVert < 0 ||
	     file.maxBonesPerVert > MAX_NUM_BONES_PER_VERT ||
	     !bytes.Array<BodyPartHeader_t>( &file, file.bodyPartOffset, file.numBodyParts ) )
		return nullptr;

	if ( file.materialReplacementListOffset )
	{
		if ( !bytes.Array<MaterialReplacementListHeader_t>( &file, file.materialReplacementListOffset, file.numLODs ) )
			return nullptr;
		for ( int l = 0; l < file.numLODs; ++l )
		{
			const auto &list = *file.pMaterialReplacementList( l );
			if ( !bytes.Array<MaterialReplacementHeader_t>( &list, list.replacementOffset, list.numReplacements ) )
				return nullptr;
			for ( int r = 0; r < list.numReplacements; ++r )
			{
				const auto &replacement = *list.pMaterialReplacement( r );
				if ( replacement.materialID < 0 || replacement.materialID >= hdr.numtextures ||
				     !bytes.String( &replacement, replacement.replacementMaterialNameOffset ) )
					return nullptr;
			}
		}
	}

	int evidence = 0;
	const bool sdkValid = ValidateTree( hdr, bytes, file, kSdk, evidence );
	if ( sdkValid && evidence <= 0 )
	{
		layout = kSdk;
		return &file;
	}
	evidence = 0;
	if ( ValidateTree( hdr, bytes, file, kExtended, evidence ) )
	{
		layout = kExtended;
		return &file;
	}
	layout = kSdk;
	return sdkValid ? &file : nullptr;
}
} // namespace studio
