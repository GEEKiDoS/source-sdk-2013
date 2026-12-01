// Load and retire immutable studio model generations and SDK hardware data.
#include "studio_loader.h"

#include "tier0/icommandline.h"
#include "datacache/imdlcache.h"
#include "filesystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imesh.h"
#include "materialsystem/itexture.h"
#include "tier1/strtools.h"
#include "tier1/utlbuffer.h"

namespace studio
{
namespace
{
using namespace OptimizedModel;

constexpr int kRuntimeMaterialFlags =
    STUDIOHDR_FLAGS_USES_ENV_CUBEMAP | STUDIOHDR_FLAGS_USES_FB_TEXTURE | STUDIOHDR_FLAGS_USES_BUMPMAPPING;

bool Reject( const studiohdr_t &hdr, const char *pReason )
{
	Warning( "StudioRender: %.64s: %s\n", hdr.name, pReason );
	return false;
}

template <typename T>
CStudioRange TailRange( const CUtlVector<T> &array, int first )
{
	return { first, array.Count() - first };
}

bool ValidateMaterials( const studiohdr_t &hdr, const CStudioBytes &bytes )
{
	const auto *pTextures = bytes.Array<mstudiotexture_t>( &hdr, hdr.textureindex, hdr.numtextures );
	const auto *pDirs = bytes.Array<int>( &hdr, hdr.cdtextureindex, hdr.numcdtextures );
	if ( !pTextures || !pDirs )
		return false;
	for ( int i = 0; i < hdr.numtextures; ++i )
	{
		if ( !bytes.String( pTextures + i, pTextures[i].sznameindex ) )
			return false;
	}
	for ( int i = 0; i < hdr.numcdtextures; ++i )
	{
		if ( !bytes.String( &hdr, pDirs[i] ) )
			return false;
	}
	return true;
}

int RuntimeMaterialFlags( IMaterial &material )
{
	int flags = 0;
	if ( material.UsesEnvCubemap() )
		flags |= STUDIOHDR_FLAGS_USES_ENV_CUBEMAP;
	if ( material.NeedsPowerOfTwoFrameBufferTexture( false ) )
		flags |= STUDIOHDR_FLAGS_USES_FB_TEXTURE;
	const auto *pBump = material.FindVar( "$bumpmap", nullptr, false );
	const auto *pPhong = material.FindVar( "$phong", nullptr, false );
	if ( ( pBump->IsDefined() && material.NeedsTangentSpace() ) || ( pPhong->IsDefined() && pPhong->GetIntValue() ) )
		flags |= STUDIOHDR_FLAGS_USES_BUMPMAPPING;
	return flags;
}

int MaterialFlags( IMaterial &material )
{
	const auto *pShader = material.FindVar( "$clientshader", nullptr, false );
	return pShader->IsDefined() && !V_stricmp( pShader->GetStringValue(), "MouthShader" );
}

bool ValidateMdl( const studiohdr_t &hdr )
{
	if ( hdr.length < int( sizeof( hdr ) ) || hdr.numbones < 0 || hdr.numbones > MAXSTUDIOBONES ||
	     hdr.numflexdesc < 0 || hdr.numskinref < 0 || hdr.numskinfamilies < 0 )
		return false;
	const CStudioBytes bytes( &hdr, hdr.length );
	const int64 skinRefs = int64( hdr.numskinref ) * hdr.numskinfamilies;
	if ( skinRefs > hdr.length / int( sizeof( short ) ) ||
	     !bytes.Array<short>( &hdr, hdr.skinindex, int( skinRefs ) ) ||
	     !bytes.Array<mstudiobone_t>( &hdr, hdr.boneindex, hdr.numbones ) ||
	     !bytes.Array<mstudioflexdesc_t>( &hdr, hdr.flexdescindex, hdr.numflexdesc ) ||
	     !bytes.Array<mstudiobodyparts_t>( &hdr, hdr.bodypartindex, hdr.numbodyparts ) ||
	     !bytes.Array<mstudiomouth_t>( &hdr, hdr.mouthindex, hdr.nummouths ) ||
	     ( hdr.studiohdr2index && !bytes.Array<studiohdr2_t>( &hdr, hdr.studiohdr2index ) ) ||
	     !ValidateMaterials( hdr, bytes ) )
		return false;
	for ( int i = 0; i < skinRefs; ++i )
	{
		const short texture = *hdr.pSkinref( i );
		if ( texture < 0 || texture >= hdr.numtextures )
			return false;
	}
	for ( int b = 0; b < hdr.numbodyparts; ++b )
	{
		const auto &body = *hdr.pBodypart( b );
		if ( body.base <= 0 || body.nummodels <= 0 ||
		     !bytes.Array<mstudiomodel_t>( &body, body.modelindex, body.nummodels ) )
			return false;
		for ( int m = 0; m < body.nummodels; ++m )
		{
			const auto &model = *body.pModel( m );
			if ( model.numvertices < 0 || model.vertexindex < 0 || model.vertexindex % sizeof( mstudiovertex_t ) ||
			     model.tangentsindex < 0 || model.tangentsindex % sizeof( Vector4D ) ||
			     !bytes.Array<mstudiomesh_t>( &model, model.meshindex, model.nummeshes ) ||
			     !bytes.Array<mstudioeyeball_t>( &model, model.eyeballindex, model.numeyeballs ) )
				return false;
			for ( int k = 0; k < model.nummeshes; ++k )
			{
				const auto &mesh = *model.pMesh( k );
				const auto mdlOffset =
				    reinterpret_cast<const byte *>( &model ) - reinterpret_cast<const byte *>( &mesh );
				if ( mesh.modelindex != mdlOffset || mesh.vertexoffset < 0 || mesh.vertexoffset > model.numvertices ||
				     mesh.numvertices < 0 || mesh.numvertices > model.numvertices - mesh.vertexoffset ||
				     mesh.material < 0 || mesh.material >= hdr.numskinref || hdr.numskinfamilies == 0 ||
				     !bytes.Array<mstudioflex_t>( &mesh, mesh.flexindex, mesh.numflexes ) )
					return false;
			}
		}
	}
	return true;
}

bool CopyBones( const studiohdr_t &hdr, CPreparedModel &model )
{
	const CStudioBytes bytes( &hdr, hdr.length );
	const matrix3x4_t *pInverseBinds = nullptr;
	if ( hdr.studiohdr2index && hdr.pStudioHdr2()->linearboneindex )
	{
		const auto *pLinear = bytes.Array<mstudiolinearbone_t>( hdr.pStudioHdr2(), hdr.pStudioHdr2()->linearboneindex );
		if ( !pLinear || pLinear->numbones != hdr.numbones )
			return false;
		pInverseBinds = bytes.Array<matrix3x4_t>( pLinear, pLinear->posetoboneindex, hdr.numbones );
		if ( !pInverseBinds )
			return false;
	}
	model.m_InverseBinds.SetCount( hdr.numbones );
	model.m_BoneParents.SetCount( hdr.numbones );
	for ( int i = 0; i < hdr.numbones; ++i )
	{
		const auto &bone = *hdr.pBone( i );
		if ( bone.parent < -1 || bone.parent >= hdr.numbones )
			return false;
		MatrixCopy( pInverseBinds ? pInverseBinds[i] : bone.poseToBone, model.m_InverseBinds[i] );
		model.m_BoneParents[i] = static_cast<short>( bone.parent );
	}
	if ( !bytes.Array<mstudiohitboxset_t>( &hdr, hdr.hitboxsetindex, hdr.numhitboxsets ) )
		return false;
	for ( int i = 0; i < hdr.numhitboxsets; ++i )
	{
		const auto &set = *hdr.pHitboxSet( i );
		if ( !bytes.Array<mstudiobbox_t>( &set, set.hitboxindex, set.numhitboxes ) )
			return false;
		const int first = model.m_Hitboxes.Count();
		for ( int j = 0; j < set.numhitboxes; ++j )
		{
			const auto &box = *set.pHitbox( j );
			if ( box.bone < 0 || box.bone >= hdr.numbones )
				return false;
			model.m_Hitboxes.AddToTail( { box.bone, box.bbmin, box.bbmax } );
		}
		model.m_HitboxSets.AddToTail( TailRange( model.m_Hitboxes, first ) );
	}
	return true;
}

bool CopyFlexes( const studiohdr_t &hdr, const mstudiomesh_t &mesh, CPreparedModel &model )
{
	const CStudioBytes bytes( &hdr, hdr.length );
	for ( int i = 0; i < mesh.numflexes; ++i )
	{
		const auto &flex = *mesh.pFlex( i );
		if ( flex.flexdesc < 0 || flex.flexdesc >= hdr.numflexdesc || flex.flexpair >= hdr.numflexdesc ||
		     flex.vertanimtype > STUDIO_VERT_ANIM_WRINKLE || flex.numverts < 0 ||
		     ( flex.numverts && flex.vertindex <= 0 ) ||
		     !bytes.Span( &flex, flex.vertindex, size_t( flex.numverts ) * flex.VertAnimSizeBytes() ) )
			return false;
		const int first = model.m_FlexDeltas.Count();
		for ( int j = 0; j < flex.numverts; ++j )
		{
			auto &delta = *reinterpret_cast<mstudiovertanim_t *>(
			    flex.pBaseVertanim() + j * flex.VertAnimSizeBytes() );
			if ( delta.index >= mesh.numvertices )
				continue;
			// The datacache has already converted these records to the header's fixed-point scale.
			const Vector pos = delta.GetDeltaFixed( 1.0f ), norm = delta.GetNDeltaFixed( 1.0f );
			const short wrinkle = flex.vertanimtype == STUDIO_VERT_ANIM_WRINKLE ?
			    static_cast<const mstudiovertanim_wrinkle_t &>( delta ).wrinkledelta :
			    0;
			model.m_FlexDeltas.AddToTail(
			    { { short( pos.x ), short( pos.y ), short( pos.z ), wrinkle,
			          short( norm.x ), short( norm.y ), short( norm.z ) },
			        delta.index, delta.speed, delta.side } );
		}
		if ( model.m_FlexDeltas.Count() == first )
			continue;
		model.m_Flexes.AddToTail( { TailRange( model.m_FlexDeltas, first ),
		                            flex.flexdesc,
		                            flex.flexpair > 0 ? flex.flexpair : -1,
		                            { flex.target0, flex.target1, flex.target2, flex.target3 } } );
	}
	return true;
}

// An omitted lid descriptor must not index the caller's flex array.
bool CopyEyes( const studiohdr_t &hdr, mstudiomodel_t &sub, CPreparedModel &model )
{
	for ( int i = 0; i < sub.numeyeballs; ++i )
	{
		const auto &eye = *sub.pEyeball( i );
		if ( eye.bone < 0 || eye.bone >= hdr.numbones || !IsFinite( eye.radius ) || eye.radius <= 0 ||
		     !IsFinite( eye.iris_scale ) || eye.iris_scale == 0 )
			return false;
		const auto flexIndex = [&]( int index )
		{
			return index >= 0 && index < hdr.numflexdesc ? index : -1;
		};
		CPreparedEye copy{ eye.bone,
		                   eye.texture,
		                   eye.org,
		                   eye.up,
		                   eye.forward,
		                   eye.zoffset,
		                   eye.radius,
		                   eye.iris_scale,
		                   {},
		                   {},
		                   flexIndex( eye.upperlidflexdesc ),
		                   flexIndex( eye.lowerlidflexdesc ),
		                   {},
		                   {},
		                   eye.m_bNonFACS };
		for ( int j = 0; j < 3; ++j )
		{
			copy.m_UpperFlex[j] = flexIndex( eye.upperflexdesc[j] );
			copy.m_LowerFlex[j] = flexIndex( eye.lowerflexdesc[j] );
			copy.m_UpperTarget[j] = eye.uppertarget[j];
			copy.m_LowerTarget[j] = eye.lowertarget[j];
		}
		model.m_Eyes.AddToTail( copy );
	}
	return true;
}

bool CopyVertices( const studiohdr_t &hdr, const vertexFileHeader_t *pVvd, int root, CPreparedModel &model )
{
	const bool hasVvd = pVvd && pVvd->version == MODEL_VERTEX_FILE_VERSION && pVvd->checksum == hdr.checksum &&
	    pVvd->numLODs > root && pVvd->numLODs <= MAX_NUM_LODS && pVvd->GetVertexData();
	const int vvdVertices = hasVvd ? pVvd->numLODVertexes[root] : 0;
	const mstudiovertex_t *pVertices = hasVvd ? pVvd->GetVertexData() : nullptr;
	const Vector4D *pTangents = hasVvd ? pVvd->GetTangentData() : nullptr;
	for ( int b = 0; b < hdr.numbodyparts; ++b )
	{
		auto &body = *hdr.pBodypart( b );
		const int firstSub = model.m_Submodels.Count();
		for ( int s = 0; s < body.nummodels; ++s )
		{
			auto &sub = *body.pModel( s );
			const int firstEye = model.m_Eyes.Count();
			const int firstMesh = model.m_Meshes.Count();
			if ( !CopyEyes( hdr, sub, model ) )
				return false;
			const int vertexBase = sub.vertexdata.GetGlobalVertexIndex( 0 );
			const int tangentBase = sub.vertexdata.GetGlobalTangentIndex( 0 );
			if ( sub.numvertices )
			{
				if ( !hasVvd || vertexBase > vvdVertices || sub.numvertices > vvdVertices - vertexBase ||
				     ( pTangents && ( tangentBase > vvdVertices || sub.numvertices > vvdVertices - tangentBase ) ) )
					return false;
			}
			for ( int k = 0; k < sub.nummeshes; ++k )
			{
				auto &mesh = *sub.pMesh( k );
				const int firstVertex = model.m_Vertices.Count();
				const int firstFlex = model.m_Flexes.Count();
				const int eye =
				    mesh.materialtype == 1 && mesh.materialparam >= 0 && mesh.materialparam < sub.numeyeballs ?
				    firstEye + mesh.materialparam :
				    -1;
				for ( int j = 0; j < mesh.numvertices; ++j )
				{
					const int index = mesh.vertexdata.GetModelVertexIndex( j );
					const auto &vert = pVertices[vertexBase + index];
					const auto &weights = vert.m_BoneWeights;
					if ( weights.numbones > MAX_NUM_BONES_PER_VERT )
						return false;
					CPreparedVertex copy{ vert.m_vecPosition,
					                      vert.m_vecNormal,
					                      pTangents ? pTangents[tangentBase + index] : Vector4D( 1, 0, 0, 1 ),
					                      vert.m_vecTexCoord,
					                      {},
					                      {},
					                      weights.numbones };
					for ( int w = 0; w < weights.numbones; ++w )
					{
						if ( !IsFinite( weights.weight[w] ) || weights.weight[w] < 0 ||
						     ( weights.weight[w] > 0 && weights.bone[w] >= hdr.numbones ) )
							return false;
						copy.m_BoneWeights[w] = weights.weight[w];
						copy.m_Bones[w] = weights.bone[w] < hdr.numbones ? weights.bone[w] : 0;
					}
					model.m_Vertices.AddToTail( copy );
				}
				if ( !CopyFlexes( hdr, mesh, model ) )
					return false;
				CPreparedMesh prepared{ TailRange( model.m_Vertices, firstVertex ),
				                        TailRange( model.m_Flexes, firstFlex ), mesh.material, eye };
				for ( int l = 0; l < MAX_NUM_LODS; ++l )
					prepared.m_LodVertexCount[l] = MIN( mesh.numvertices, mesh.vertexdata.numLODVertexes[l] );
				model.m_Meshes.AddToTail( prepared );
			}
			model.m_Submodels.AddToTail(
			    { TailRange( model.m_Meshes, firstMesh ), TailRange( model.m_Eyes, firstEye ) } );
		}
		model.m_BodyParts.AddToTail( { TailRange( model.m_Submodels, firstSub ), body.base } );
	}
	model.m_Scratch.m_FlexMeshEpoch.SetCount( model.m_Meshes.Count() );
	model.m_Scratch.m_FlexMeshEpoch.FillWithValue( 0 );
	if ( !model.m_FlexDeltas.IsEmpty() )
	{
		model.m_Scratch.m_FlexVertexEpoch.SetCount( model.m_Vertices.Count() );
		model.m_Scratch.m_FlexVertexEpoch.FillWithValue( 0 );
		model.m_Scratch.m_FlexVertices.SetCount( model.m_Vertices.Count() );
		model.m_Scratch.m_FlexOffsets.SetCount( model.m_Vertices.Count() );
		model.m_Scratch.m_FlexTouched.SetCount( model.m_Vertices.Count() );
		model.m_Scratch.m_FlexTouchedCount.SetCount( model.m_Meshes.Count() );
	}
	model.m_Scratch.m_EyeEpoch.SetCount( model.m_Submodels.Count() );
	model.m_Scratch.m_EyeEpoch.FillWithValue( 0 );
	model.m_Scratch.m_Pose.SetCount( hdr.numbones );
	model.m_Scratch.m_Eyes.SetCount( model.m_Eyes.Count() );
	model.m_Scratch.m_FlexWeights.SetCount( hdr.numflexdesc );
	model.m_Scratch.m_FlexDelayedWeights.SetCount( hdr.numflexdesc );
	if ( hdr.nummouths )
	{
		const auto &mouth = *hdr.pMouth( 0 );
		if ( mouth.bone < 0 || mouth.bone >= hdr.numbones || mouth.flexdesc < 0 || mouth.flexdesc >= hdr.numflexdesc )
			return false;
		model.m_Mouth = { mouth.bone, mouth.flexdesc, mouth.forward };
	}
	return true;
}

void LoadMaterials( const studiohdr_t &hdr, const FileHeader_t &vtx, int lod, CPreparedModel &model )
{
	auto &hw = model.m_Hardware.m_pLODs[lod];
	hw.numMaterials = hdr.numtextures;
	hw.ppMaterials = new IMaterial *[hdr.numtextures] {};
	hw.pMaterialFlags = new int[hdr.numtextures]{};
	CUtlVector<const char *> names;
	names.SetCount( hdr.numtextures );
	for ( int i = 0; i < hdr.numtextures; ++i )
		names[i] = hdr.pTexture( i )->pszName();
	if ( vtx.materialReplacementListOffset )
	{
		const auto &list = *vtx.pMaterialReplacementList( lod );
		for ( int i = list.numReplacements - 1; i >= 0; --i )
		{
			auto &replacement = *list.pMaterialReplacement( i );
			names[replacement.materialID] = replacement.pMaterialReplacementName();
		}
	}
	for ( int i = 0; i < hdr.numtextures; ++i )
	{
		IMaterial *pMaterial = FindModelMaterial( hdr, names[i] );
		hw.ppMaterials[i] = pMaterial;
		pMaterial->IncrementReferenceCount();
		hw.pMaterialFlags[i] = MaterialFlags( *pMaterial );
		model.m_Flags |= RuntimeMaterialFlags( *pMaterial );
	}
	const int first = model.m_SkinMaterials.Count();
	const int count = model.m_SkinCount * model.m_MaterialSlotCount;
	model.m_SkinMaterials.AddMultipleToTail( count );
	for ( int i = 0; i < count; ++i )
		model.m_SkinMaterials[first + i] = hw.ppMaterials[*hdr.pSkinref( i )];
	model.m_Lods[lod].m_SkinMaterials = { first, count };
}

VertexFormat_t VertexFormatFor( const CPreparedModel &model, int lod, int material, bool skinned, bool compress )
{
	// Keep the attributes required by depth, flashlight and other caller material overrides.
	VertexFormat_t format = MATERIAL_VERTEX_FORMAT_MODEL & ~VertexFormat_t( VERTEX_COLOR );
	for ( int skin = 0; skin < model.m_SkinCount; ++skin )
	{
		const auto &lodRange = model.m_Lods[lod].m_SkinMaterials;
		const auto requested =
		    model.m_SkinMaterials[lodRange.m_First + skin * model.m_MaterialSlotCount + material]->GetVertexFormat();
		format |= requested & ( VERTEX_COLOR | VERTEX_SPECULAR | VERTEX_TANGENT_SPACE );
		for ( int stage = 0; stage < VERTEX_MAX_TEXTURE_COORDINATES; ++stage )
		{
			const int size = TexCoordSize( stage, requested );
			if ( size > TexCoordSize( stage, format ) )
			{
				format &= ~VERTEX_TEXCOORD_SIZE( stage, 7 );
				format |= VERTEX_TEXCOORD_SIZE( stage, size );
			}
		}
	}
	if ( skinned )
		format |= VERTEX_BONEWEIGHT( 2 ) | VERTEX_BONE_INDEX;
	return compress ? format | VERTEX_FORMAT_COMPRESSED : format;
}

template <VertexCompressionType_t Compression>
void WriteVertex( CMeshBuilder &builder, VertexFormat_t format, const CPreparedVertex &src,
                  const CPreparedSkinVertex &skin )
{
	builder.Position3fv( src.m_Position.Base() );
	builder.CompressedNormal3fv<Compression>( src.m_Normal.Base() );
	builder.CompressedUserData<Compression>( src.m_Tangent.Base() );
	if ( format & VERTEX_COLOR )
		builder.Color4ub( 255, 255, 255, 255 );
	if ( format & VERTEX_SPECULAR )
		builder.Specular4ub( 255, 255, 255, 255 );
	if ( format & VERTEX_TANGENT_SPACE )
	{
		const Vector &tangent = src.m_Tangent.AsVector3D();
		if ( format & VERTEX_TANGENT_S )
			builder.TangentS3fv( tangent.Base() );
		if ( format & VERTEX_TANGENT_T )
		{
			const Vector bitangent = CrossProduct( src.m_Normal, tangent ) * src.m_Tangent.w;
			builder.TangentT3fv( bitangent.Base() );
		}
	}
	for ( int stage = 0; stage < VERTEX_MAX_TEXTURE_COORDINATES; ++stage )
	{
		const float u = src.m_TexCoord.x;
		const float v = src.m_TexCoord.y;
		switch ( TexCoordSize( stage, format ) )
		{
		case 1:
			builder.TexCoord1f( stage, u );
			break;
		case 2:
			builder.TexCoord2f( stage, u, v );
			break;
		case 3:
			builder.TexCoord3f( stage, u, v, 0 );
			break;
		case 4:
			builder.TexCoord4f( stage, u, v, 0, 1 );
			break;
		}
	}
	if ( format & VERTEX_BONE_INDEX )
	{
		for ( int i = 0; i < 3; ++i )
			builder.BoneMatrix( i, skin.m_Slots[i] );
		builder.BoneMatrix( 3, 0 );
		builder.CompressedBoneWeight3fv<Compression>( skin.m_Weights );
	}
	builder.AdvanceVertex();
}

IMesh *CreateMesh( IMatRenderContext &ctx, VertexFormat_t format, const CPreparedVertex *pSource,
                   const CPreparedModel &model, CStudioRange vertices, const unsigned short *pIndices, int indexCount )
{
	if ( indexCount == 0 )
		return nullptr;
	auto *pMesh = ctx.CreateStaticMesh( format, TEXTURE_GROUP_STATIC_VERTEX_BUFFER_MODELS );
	if ( !pMesh )
		return nullptr;
	const auto compression = CompressionType( format );
	CMeshBuilder builder;
	builder.SetCompressionType( compression );
	builder.Begin( pMesh, MATERIAL_HETEROGENOUS, vertices.m_Count, indexCount );
	for ( int i = vertices.m_First; i < vertices.m_First + vertices.m_Count; ++i )
	{
		const auto &src = pSource[model.m_VertexRemap[i]];
		if ( compression == VERTEX_COMPRESSION_ON )
			WriteVertex<VERTEX_COMPRESSION_ON>( builder, format, src, model.m_SkinVertices[i] );
		else
			WriteVertex<VERTEX_COMPRESSION_NONE>( builder, format, src, model.m_SkinVertices[i] );
	}
	for ( int i = 0; i < indexCount; ++i )
		builder.FastIndex( pIndices[i] );
	builder.End();
	return pMesh;
}

void CopyStripMetadata( const StripGroupHeader_t &group, const CVtxLayout &layout, studiomeshgroup_t &hw )
{
	size_t dataSize = sizeof( StripHeader_t ) * group.numStrips;
	for ( int i = 0; i < group.numStrips; ++i )
		dataSize += sizeof( BoneStateChangeHeader_t ) * layout.Strip( group, i ).numBoneStateChanges;
	byte *pData = new byte[dataSize];
	hw.m_pStripData = reinterpret_cast<StripHeader_t *>( pData );
	pData += sizeof( StripHeader_t ) * group.numStrips;
	for ( int i = 0; i < group.numStrips; ++i )
	{
		const auto &src = layout.Strip( group, i );
		auto &dst = hw.m_pStripData[i];
		dst = src;
		dst.boneStateChangeOffset = int( pData - reinterpret_cast<byte *>( &dst ) );
		const size_t size = sizeof( BoneStateChangeHeader_t ) * src.numBoneStateChanges;
		if ( size )
		{
			memcpy( pData, src.pBoneStateChange( 0 ), size );
			pData += size;
		}
	}
	hw.m_NumStrips = group.numStrips;
}

bool ReadSkin( const Vertex_t &vtx, const CPreparedVertex &src, CPreparedSkinVertex &skin )
{
	float total = 0;
	int count = 0;
	for ( int i = 0; i < vtx.numBones; ++i )
	{
		const auto index = vtx.boneWeightIndex[i];
		if ( index >= src.m_BoneCount )
			return false;
		const float weight = src.m_BoneWeights[index];
		if ( weight == 0 )
			continue;
		skin.m_Weights[count] = weight;
		skin.m_Slots[count++] = static_cast<unsigned char>( vtx.boneID[i] );
		total += weight;
	}
	if ( total > 0 )
	{
		const float inv = 1.f / total;
		for ( int i = 0; i < count; ++i )
			skin.m_Weights[i] *= inv;
	}
	else
	{
		skin.m_Weights[0] = 1;
		skin.m_Slots[0] = 0;
	}
	return true;
}

int ExpandIndices( CUtlVector<unsigned short> &indices, const unsigned short *pGroup, const StripHeader_t &strip )
{
	const auto *pIndices = pGroup + strip.indexOffset;
	// Older compilers left the trilist bit unset; the stock draw still used triangles.
	if ( strip.flags != STRIP_IS_TRISTRIP )
	{
		indices.AddMultipleToTail( strip.numIndices, pIndices );
		return strip.numIndices / 3;
	}
	int unique = 0;
	for ( int i = 0; i < strip.numIndices - 2; ++i )
	{
		const unsigned short a = pIndices[i];
		// GetTriangles exposes the SDK's opposite winding for native triangle strips.
		const unsigned short b = pIndices[i + 1 + !( i & 1 )];
		const unsigned short c = pIndices[i + 1 + ( i & 1 )];
		indices.AddToTail( a );
		indices.AddToTail( b );
		indices.AddToTail( c );
		unique += a != b && b != c && c != a;
	}
	return unique;
}

class CGroupBuilder
{
public:
	CGroupBuilder( IMatRenderContext &ctx, CPreparedModel &model, const CVtxLayout &layout,
	               bool ( &poseBones )[MAXSTUDIOBONES] )
	    : m_Ctx( ctx ),
	      m_Model( model ),
	      m_Layout( layout ),
	      m_PoseBones( poseBones )
	{
	}

	bool Build( const StripGroupHeader_t &group, studiomeshgroup_t &hw, int lod, int mesh, int groupID, bool compress );

private:
	bool EmitCompact( CPreparedStrip strip, const CPreparedVertex *pSource, const short *pSlots );

	IMatRenderContext &m_Ctx;
	CPreparedModel &m_Model;
	const CVtxLayout &m_Layout;
	bool ( &m_PoseBones )[MAXSTUDIOBONES];
	CUtlVector<int> m_LocalIndex;
	CUtlVector<unsigned short> m_ChunkVertices, m_ChunkIndices;
};

bool CGroupBuilder::EmitCompact( CPreparedStrip strip, const CPreparedVertex *pSource, const short *pSlots )
{
	const int end = strip.m_SourceIndices.m_First + strip.m_SourceIndices.m_Count;
	const int originalRemap = strip.m_VertexRemap.m_First;
	m_LocalIndex.SetCount( strip.m_VertexRemap.m_Count );
	m_LocalIndex.FillWithValue( -1 );
	int first = strip.m_SourceIndices.m_First;
	while ( first < end )
	{
		int boneToLocal[MAXSTUDIOBONES];
		V_memset( boneToLocal, 0xff, sizeof( boneToLocal ) );
		unsigned char palette[kPaletteBones];
		int paletteCount = 0;
		int last = first;
		for ( ; last < end; last += 3 )
		{
			const int oldCount = paletteCount;
			bool fits = true;
			for ( int v = 0; fits && v < 3; ++v )
			{
				const auto index = m_Model.m_SourceIndices[last + v];
				const auto &skin = m_Model.m_SkinVertices[originalRemap + index];
				for ( int w = 0; w < 3 && skin.m_Weights[w] > 0; ++w )
				{
					const int bone = pSlots[skin.m_Slots[w]];
					if ( boneToLocal[bone] >= 0 )
						continue;
					if ( paletteCount == kPaletteBones )
					{
						fits = false;
						break;
					}
					palette[paletteCount] = static_cast<unsigned char>( bone );
					boneToLocal[bone] = paletteCount++;
				}
			}
			if ( !fits )
			{
				paletteCount = oldCount;
				break;
			}
		}
		CPreparedStrip chunk = strip;
		chunk.m_FirstIndex = 0;
		chunk.m_IndexCount = last - first;
		chunk.m_Primitive = MATERIAL_TRIANGLES;
		chunk.m_OriginalColorLayout = false;
		chunk.m_SourceIndices = { first, last - first };
		chunk.m_Palette = { m_Model.m_Palettes.AddMultipleToTail( paletteCount, palette ), paletteCount };
		const int firstRemap = m_Model.m_VertexRemap.Count();
		for ( int i = first; i < last; ++i )
		{
			auto &index = m_Model.m_SourceIndices[i];
			int &local = m_LocalIndex[index];
			if ( local == -1 )
			{
				const int entry = originalRemap + index;
				auto skin = m_Model.m_SkinVertices[entry];
				for ( int w = 0; w < 3 && skin.m_Weights[w] > 0; ++w )
					skin.m_Slots[w] = static_cast<unsigned char>( boneToLocal[pSlots[skin.m_Slots[w]]] );
				const auto source = m_Model.m_VertexRemap[entry];
				local = m_ChunkVertices.AddToTail( index );
				m_Model.m_VertexRemap.AddToTail( source );
				m_Model.m_ColorVertexRemap.AddToTail( index );
				m_Model.m_SkinVertices.AddToTail( skin );
			}
			index = static_cast<unsigned short>( local );
		}
		for ( auto vertex : m_ChunkVertices )
			m_LocalIndex[vertex] = -1;
		m_ChunkVertices.RemoveAll();
		chunk.m_VertexRemap = TailRange( m_Model.m_VertexRemap, firstRemap );
		const unsigned short *pDrawIndices = &m_Model.m_SourceIndices[first];
		if ( strip.m_Primitive == MATERIAL_TRIANGLE_STRIP )
		{
			// The replay is now a list. Use the winding of the original hardware strip.
			m_ChunkIndices.SetCount( chunk.m_IndexCount );
			for ( int i = 0; i < chunk.m_IndexCount; i += 3 )
			{
				m_ChunkIndices[i] = pDrawIndices[i];
				m_ChunkIndices[i + 1] = pDrawIndices[i + 2];
				m_ChunkIndices[i + 2] = pDrawIndices[i + 1];
			}
			pDrawIndices = m_ChunkIndices.Base();
		}
		chunk.m_pMesh = CreateMesh( m_Ctx, chunk.m_VertexFormat, pSource, m_Model, chunk.m_VertexRemap, pDrawIndices,
		                            chunk.m_IndexCount );
		if ( !chunk.m_pMesh )
			return false;
		m_Model.m_Strips.AddToTail( chunk );
		first = last;
	}
	return true;
}

bool CGroupBuilder::Build( const StripGroupHeader_t &group, studiomeshgroup_t &hw, int lod, int mesh, int groupID,
                           bool compress )
{
	const auto &mdlMesh = m_Model.m_Meshes[mesh];
	const auto *pSource = m_Model.m_Vertices.Base() + mdlMesh.m_Vertices.m_First;
	const bool skinned = ( group.flags & STRIPGROUP_IS_HWSKINNED ) && m_Model.m_InverseBinds.Count() > 1;
	const bool streamFlex = mdlMesh.m_Flexes.m_Count && ( group.flags & STRIPGROUP_IS_HWSKINNED ) &&
	    ( group.flags & STRIPGROUP_IS_DELTA_FLEXED ) && HardwareConfig().SupportsStreamOffset() &&
	    !CommandLine()->FindParm( "-studioflexcopy" );
	const auto format = VertexFormatFor( m_Model, lod, mdlMesh.m_MaterialSlot, skinned, compress );
	if ( m_Model.m_ColorMeshCount > SHRT_MAX )
		return false;
	hw.m_ColorMeshID = static_cast<short>( m_Model.m_ColorMeshCount++ );
	hw.m_Flags = group.flags & ( MESHGROUP_IS_FLEXED | MESHGROUP_IS_HWSKINNED | MESHGROUP_IS_DELTA_FLEXED );
	hw.m_NumVertices = group.numVerts;
	hw.m_pGroupIndexToMeshIndex = new unsigned short[group.numVerts];
	hw.m_pIndices = new unsigned short[group.numIndices];
	hw.m_pUniqueTris = new int[group.numStrips];
	if ( group.numIndices )
		memcpy( hw.m_pIndices, group.pIndex( 0 ), sizeof( *hw.m_pIndices ) * group.numIndices );
	CopyStripMetadata( group, m_Layout, hw );

	const int firstRemap = m_Model.m_VertexRemap.Count();
	bool wide = false;
	for ( int i = 0; i < group.numVerts; ++i )
	{
		const auto &vertex = *group.pVertex( i );
		const auto &src = pSource[vertex.origMeshVertID];
		CPreparedSkinVertex skin{};
		if ( skinned && !ReadSkin( vertex, src, skin ) )
			return false;
		for ( int w = 0; w < 3; ++w )
		{
			wide |= skinned && skin.m_Weights[w] > 0 && skin.m_Slots[w] >= kPaletteBones;
			if ( src.m_BoneWeights[w] > 0 )
				m_PoseBones[src.m_Bones[w]] = true;
		}
		hw.m_pGroupIndexToMeshIndex[i] = vertex.origMeshVertID;
		m_Model.m_VertexRemap.AddToTail( vertex.origMeshVertID );
		m_Model.m_ColorVertexRemap.AddToTail( static_cast<unsigned short>( i ) );
		m_Model.m_SkinVertices.AddToTail( skin );
	}
	const CStudioRange vertices{ firstRemap, group.numVerts };
	// Wide groups retain SDK index/color order. Only their compact draws use bone inputs.
	const auto publicFormat = wide ? format & ~( VERTEX_BONE_INDEX | VERTEX_BONEWEIGHT( 7 ) ) : format;
	hw.m_pMesh = CreateMesh( m_Ctx, publicFormat, pSource, m_Model, vertices, hw.m_pIndices, group.numIndices );
	if ( group.numIndices && !hw.m_pMesh )
		return false;

	short map[MAXSTUDIOBONES];
	V_memset( map, 0xff, sizeof( map ) );
	for ( int s = 0; s < group.numStrips; ++s )
	{
		const auto &src = hw.m_pStripData[s];
		for ( int k = 0; k < src.numBoneStateChanges; ++k )
		{
			const auto &change = *src.pBoneStateChange( k );
			if ( change.newBoneID == -1 )
				break;
			map[change.hardwareID] = static_cast<short>( change.newBoneID );
		}
		const int cpuFirst = m_Model.m_SourceIndices.Count();
		hw.m_pUniqueTris[s] = ExpandIndices( m_Model.m_SourceIndices, hw.m_pIndices, src );
		if ( src.numIndices == 0 )
			continue;
		unsigned char palette[kPaletteBones]{};
		int highestSlot = -1;
		int firstBone = -1;
		int weights = 0;
		bool seen[kPaletteBones]{};
		if ( skinned )
		{
			for ( int i = src.indexOffset; i < src.indexOffset + src.numIndices; ++i )
			{
				const auto &skin = m_Model.m_SkinVertices[firstRemap + hw.m_pIndices[i]];
				int w = 0;
				for ( ; w < 3 && skin.m_Weights[w] > 0; ++w )
				{
					const int slot = skin.m_Slots[w];
					const int bone = map[slot];
					if ( bone < 0 )
						return false;
					m_PoseBones[bone] = true;
					firstBone = bone;
					highestSlot = MAX( highestSlot, slot );
					if ( slot < kPaletteBones )
					{
						seen[slot] = true;
						palette[slot] = static_cast<unsigned char>( bone );
					}
				}
				weights = MAX( weights, w );
			}
		}
		CPreparedStrip strip{ hw.m_pMesh,
		    format,
		    src.flags == STRIP_IS_TRISTRIP ? MATERIAL_TRIANGLE_STRIP : MATERIAL_TRIANGLES,
		    src.indexOffset,
		    src.numIndices,
		    mesh,
		    groupID,
		    hw.m_ColorMeshID,
		    mdlMesh.m_MaterialSlot,
		    hw.m_Flags,
		    weights,
		    {},
		    vertices,
		    TailRange( m_Model.m_SourceIndices, cpuFirst ),
		    !wide,
		    streamFlex };
		if ( wide )
		{
			if ( !EmitCompact( strip, pSource, map ) )
				return false;
		}
		else
		{
			for ( int slot = 0; slot <= highestSlot; ++slot )
			{
				if ( !seen[slot] )
					palette[slot] = static_cast<unsigned char>( firstBone );
			}
			strip.m_Palette = { m_Model.m_Palettes.AddMultipleToTail( highestSlot + 1, palette ), highestSlot + 1 };
			m_Model.m_Strips.AddToTail( strip );
		}
	}
	return true;
}

bool BuildLod( IMatRenderContext &ctx, const studiohdr_t &hdr, const FileHeader_t &vtx, const CVtxLayout &layout,
               int lod, CPreparedModel &model, bool compress )
{
	studioloddata_t &hw = model.m_Hardware.m_pLODs[lod];
	auto &lodData = model.m_Lods[lod];
	LoadMaterials( hdr, vtx, lod, model );
	hw.m_pMeshData = new studiomeshdata_t[model.m_Hardware.m_NumStudioMeshes]{};
	const int firstSubmodelRange = model.m_SubmodelStrips.Count();
	bool poseBones[MAXSTUDIOBONES]{};
	for ( int i = 0; i < hdr.numbones; ++i )
		poseBones[i] = ( hdr.pBone( i )->flags & BONE_USED_BY_VERTEX_AT_LOD( lod ) ) != 0;
	for ( const auto &eye : model.m_Eyes )
		poseBones[eye.m_Bone] = true;
	if ( model.m_Mouth.m_Bone >= 0 )
		poseBones[model.m_Mouth.m_Bone] = true;
	if ( hdr.numbones )
		poseBones[0] = true;

	CGroupBuilder builder( ctx, model, layout, poseBones );
	int sub = 0;
	for ( int b = 0; b < vtx.numBodyParts; ++b )
	{
		const auto &body = *vtx.pBodyPart( b );
		for ( int s = 0; s < body.numModels; ++s, ++sub )
		{
			const auto &vtxLod = *body.pModel( s )->pLOD( lod );
			const auto &mdlSub = *hdr.pBodypart( b )->pModel( s );
			const int firstStrip = model.m_Strips.Count();
			if ( sub == 0 )
				hw.m_SwitchPoint = vtxLod.switchPoint;
			for ( int m = 0; m < vtxLod.numMeshes; ++m )
			{
				const auto &mesh = *vtxLod.pMesh( m );
				const int id = mdlSub.pMesh( m )->meshid;
				if ( id < 0 || id >= model.m_Hardware.m_NumStudioMeshes || hw.m_pMeshData[id].m_pMeshGroup )
					return false;
				auto &meshData = hw.m_pMeshData[id];
				meshData.m_NumGroup = mesh.numStripGroups;
				meshData.m_pMeshGroup = new studiomeshgroup_t[mesh.numStripGroups]{};
				const int preparedMesh = model.m_Submodels[sub].m_Meshes.m_First + m;
				for ( int g = 0; g < mesh.numStripGroups; ++g )
				{
					if ( !builder.Build( layout.Group( mesh, g ), meshData.m_pMeshGroup[g], lod, preparedMesh, g,
					                     compress ) )
						return false;
				}
			}
			model.m_SubmodelStrips.AddToTail( TailRange( model.m_Strips, firstStrip ) );
		}
	}
	lodData.m_SubmodelStrips = TailRange( model.m_SubmodelStrips, firstSubmodelRange );
	const int firstBone = model.m_PoseBones.Count();
	for ( int i = 0; i < hdr.numbones; ++i )
	{
		if ( poseBones[i] )
			model.m_PoseBones.AddToTail( static_cast<unsigned char>( i ) );
	}
	lodData.m_PoseBones = TailRange( model.m_PoseBones, firstBone );
	return true;
}
} // namespace

IMaterial *FindModelMaterial( const studiohdr_t &hdr, const char *pName )
{
	if ( hdr.flags & STUDIOHDR_FLAGS_OBSOLETE )
		return Materials().FindMaterialEx( "models/obsolete/obsolete", TEXTURE_GROUP_MODEL,
		                                   MATERIAL_FINDCONTEXT_ISONAMODEL, false );
	while ( *pName && ( *pName == '/' || *pName == '\\' ) )
		++pName;
	IMaterial *pMaterial = nullptr;
	for ( int i = 0; i < hdr.numcdtextures; ++i )
	{
		const char *pDir = hdr.pCdtexture( i );
		while ( *pDir && ( *pDir == '/' || *pDir == '\\' ) )
			++pDir;
		char path[MAX_PATH];
		V_ComposeFileName( pDir, pName, path, sizeof( path ) );
		pMaterial = Materials().FindMaterialEx( path, TEXTURE_GROUP_MODEL, MATERIAL_FINDCONTEXT_ISONAMODEL, false );
		if ( !IsErrorMaterial( pMaterial ) )
			return pMaterial;
	}
	return pMaterial ? pMaterial :
	                   Materials().FindMaterialEx( pName, TEXTURE_GROUP_MODEL, MATERIAL_FINDCONTEXT_ISONAMODEL, false );
}

bool BuildModel( studiohdr_t &hdr, const void *pVtx, studiohwdata_t &hw, CPreparedModel &out )
{
	hw = {};
	if ( !ValidateMdl( hdr ) || !pVtx )
		return Reject( hdr, "invalid MDL or missing VTX" );

	// LoadModel does not provide the callback buffer extent. Validate and use only the
	// mounted sidecar bytes, never apply this file's length to the borrowed cache pointer.
	const auto handle = VoidPtrToMDLHandle( hdr.VirtualModel() );
	char path[MAX_PATH];
	if ( ModelCache().IsErrorModel( handle ) )
		V_strncpy( path, hdr.name, sizeof( path ) );
	else
		V_strncpy( path, ModelCache().GetModelName( handle ), sizeof( path ) );
	V_SetExtension( path, ".dx90.vtx", sizeof( path ) );
	CUtlBuffer vtxBytes;
	if ( !FileSystem().ReadFile( path, "GAME", vtxBytes ) )
		return Reject( hdr, "could not read mounted DX90 VTX" );
	CVtxLayout layout{};
	const auto *pFile = ValidateVtx( hdr, vtxBytes.Base(), vtxBytes.TellPut(), layout );
	if ( !pFile )
		return Reject( hdr, "invalid or mismatched DX90 VTX" );

	const int root = MIN( hdr.rootLOD, pFile->numLODs - 1 );
	const auto *pVvd = StudioDataCache().CacheVertexData( &hdr );
	out.m_pMeshOwner = &Materials();
	out.m_Flags = hdr.flags & ~kRuntimeMaterialFlags;
	out.m_FlexCount = hdr.numflexdesc;
	out.m_FlexScale = hdr.VertAnimFixedPointScale();
	out.m_MaterialSlotCount = hdr.numskinref;
	out.m_SkinCount = hdr.numskinfamilies;
	if ( !CopyBones( hdr, out ) || !CopyVertices( hdr, pVvd, root, out ) )
		return Reject( hdr, "invalid MDL or resident VVD geometry" );
	out.m_Hardware = { root, pFile->numLODs, new studioloddata_t[pFile->numLODs]{}, out.m_Meshes.Count() };
	out.m_Lods.SetCount( pFile->numLODs );
	CMatRenderContextPtr ctx( out.m_pMeshOwner );
	// Material loading and all writable locks for this model share one ownership transfer.
	const bool queued = ctx->GetCallQueue() != nullptr;
	MaterialLock_t lock = 0;
	if ( queued )
	{
		ctx.SafeRelease();
		lock = out.m_pMeshOwner->Lock();
		ctx = out.m_pMeshOwner->GetRenderContext();
	}
	const bool compress = HardwareConfig().SupportsCompressedVertices() == VERTEX_COMPRESSION_ON;
	bool built = true;
	for ( int l = root; built && l < pFile->numLODs; ++l )
		built = BuildLod( *ctx, hdr, *pFile, layout, l, out, compress );
	if ( queued )
	{
		ctx.SafeRelease();
		out.m_pMeshOwner->Unlock( lock );
	}
	if ( !built )
		return Reject( hdr, "invalid strip palette or mesh data" );
	int maxDrawVertices = 0;
	for ( const auto &strip : out.m_Strips )
		maxDrawVertices = MAX( maxDrawVertices, strip.m_VertexRemap.m_Count );
	out.m_Scratch.m_TransientVertices.SetCount( maxDrawVertices );
	hdr.flags = out.m_Flags;
	hw = out.m_Hardware;
	return true;
}

CPreparedModel::~CPreparedModel()
{
	if ( !m_Hardware.m_pLODs )
		return;
	CMatRenderContextPtr ctx( m_pMeshOwner );
	if ( m_pAutoLod )
		DestroyModelPropLods( *ctx, m_pAutoLod );
	for ( const auto &strip : m_Strips )
	{
		if ( !strip.m_OriginalColorLayout )
			ctx->DestroyStaticMesh( strip.m_pMesh );
	}
	for ( int l = m_Hardware.m_RootLOD; l < m_Hardware.m_NumLODs; ++l )
	{
		auto &lod = m_Hardware.m_pLODs[l];
		if ( lod.m_pMeshData )
		{
			for ( int m = 0; m < m_Hardware.m_NumStudioMeshes; ++m )
			{
				auto &mesh = lod.m_pMeshData[m];
				for ( int g = 0; g < mesh.m_NumGroup; ++g )
				{
					auto &group = mesh.m_pMeshGroup[g];
					if ( group.m_pMesh )
						ctx->DestroyStaticMesh( group.m_pMesh );
					delete[] reinterpret_cast<byte *>( group.m_pStripData );
					delete[] group.m_pGroupIndexToMeshIndex;
					delete[] group.m_pUniqueTris;
					delete[] group.m_pIndices;
				}
				delete[] mesh.m_pMeshGroup;
			}
		}
		for ( int i = 0; i < lod.numMaterials; ++i )
			lod.ppMaterials[i]->DecrementReferenceCount();
		delete[] lod.m_pMeshData;
		delete[] lod.ppMaterials;
		delete[] lod.pMaterialFlags;
	}
	delete[] m_Hardware.m_pLODs;
}

void RefreshModelHeader( studiohdr_t &hdr, const CPreparedModel &model )
{
	int flags = hdr.flags & ~kRuntimeMaterialFlags;
	for ( int l = model.m_Hardware.m_RootLOD; l < model.m_Hardware.m_NumLODs; ++l )
	{
		auto &lod = model.m_Hardware.m_pLODs[l];
		for ( int i = 0; i < lod.numMaterials; ++i )
		{
			flags |= RuntimeMaterialFlags( *lod.ppMaterials[i] );
			lod.pMaterialFlags[i] = MaterialFlags( *lod.ppMaterials[i] );
		}
	}
	hdr.flags = flags;
}
} // namespace studio
