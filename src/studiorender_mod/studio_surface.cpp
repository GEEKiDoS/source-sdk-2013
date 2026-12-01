// Replays studio surface and projected-light passes through the public material context.
#include "studio_surface.h"
#include "../common/studio_draw_dx12.h"

#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imesh.h"
#include "materialsystem/itexture.h"
#include "tier1/convar.h"

#include <cfloat>
#include <cstring>

namespace studio
{
namespace
{
constexpr int kDepthFlags = STUDIORENDER_SHADOWDEPTHTEXTURE | STUDIORENDER_SSAODEPTHTEXTURE;
constexpr int kFlexFlags = MESHGROUP_IS_FLEXED | MESHGROUP_IS_DELTA_FLEXED;
// The engine's model-shadow association list is indexed by unsigned short, with 0xffff invalid.
constexpr int kShadowCapacity = 0xffff;
ConVar r_flashlightscissor( "r_flashlightscissor", "1", 0 );
ConVar
    r_dx12_worker_models( "r_dx12_worker_models", "0", FCVAR_NONE,
                          "Record contiguous prepared opaque studio colour and depth ranges on worker direct lists." );

// Recording-owner state. Resource callbacks run at the material system's quiescent boundary.
CUtlVector<CStudioShadow> s_Shadows;
IMaterial *s_pWireframe[2];
IMaterial *s_pEnvCubemap;
IMaterial *s_pDebugVertexColor;
IMaterial *s_pDebugBones;

IMaterial *LoadDebugMaterial( const char *pName )
{
	IMaterial *pMaterial = Materials().FindMaterial( pName, TEXTURE_GROUP_OTHER );
	pMaterial->IncrementReferenceCount();
	return pMaterial;
}

void ReleaseDebugMaterial( IMaterial *&pMaterial )
{
	pMaterial->DecrementReferenceCount();
	pMaterial = nullptr;
}

void HoldShadow( const CStudioShadow &shadow )
{
	if ( shadow.m_pMaterial )
		shadow.m_pMaterial->IncrementReferenceCount();
	if ( shadow.m_IsFlashlight && shadow.m_Flashlight.m_pSpotlightTexture )
		shadow.m_Flashlight.m_pSpotlightTexture->IncrementReferenceCount();
	if ( shadow.m_pDepthTexture )
		shadow.m_pDepthTexture->IncrementReferenceCount();
}

void ClearShadowList()
{
	for ( int i = 0; i < s_Shadows.Count(); ++i )
	{
		const CStudioShadow &shadow = s_Shadows[i];
		if ( shadow.m_pMaterial )
			shadow.m_pMaterial->DecrementReferenceCount();
		if ( shadow.m_IsFlashlight && shadow.m_Flashlight.m_pSpotlightTexture )
			shadow.m_Flashlight.m_pSpotlightTexture->DecrementReferenceCount();
		if ( shadow.m_pDepthTexture )
			shadow.m_pDepthTexture->DecrementReferenceCount();
	}
	s_Shadows.RemoveAll();
}

class CModelMatrixScope
{
public:
	explicit CModelMatrixScope( IMatRenderContext &ctx ) : m_Ctx( ctx )
	{
		m_Ctx.MatrixMode( MATERIAL_MODEL );
		m_Ctx.PushMatrix();
	}

	~CModelMatrixScope()
	{
		m_Ctx.SetNumBoneWeights( 0 );
		m_Ctx.MatrixMode( MATERIAL_MODEL );
		m_Ctx.PopMatrix();
	}

private:
	IMatRenderContext &m_Ctx;
};

bool Wireframe( const CStudioPacket &draw )
{
	return draw.m_State.m_Config.bWireframe || ( draw.m_Flags & STUDIORENDER_DRAW_WIREFRAME );
}

bool FlexEnabled( const CStudioPacket &draw, const CPreparedStrip &strip )
{
	return ( strip.m_Flags & kFlexFlags ) && draw.m_State.m_Config.bFlex &&
	    !( draw.m_Flags & STUDIORENDER_DRAW_NO_FLEXES );
}

bool SoftwareSkin( const CStudioPacket &draw, const CPreparedStrip &strip, IMaterial &material )
{
	return !( strip.m_Flags & MESHGROUP_IS_HWSKINNED ) || draw.m_State.m_Config.bSoftwareSkin ||
	    material.NeedsSoftwareSkinning();
}

const CStudioColorMesh *SurfaceColor( const CStudioPacket &draw, const CPreparedStrip &strip )
{
	if ( !draw.m_pColors || strip.m_ColorMeshID < 0 || !HardwareConfig().SupportsColorOnSecondStream() )
		return nullptr;
	return &draw.m_pColors[strip.m_ColorMeshID];
}

struct CColorBinding
{
	IMesh *m_pMesh = nullptr;
	int m_Offset = 0;
	bool m_Dynamic = false;
};

CColorBinding BindableColors( IMatRenderContext &ctx, const CPreparedModel &model, const CPreparedStrip &strip,
                              const CStudioColorMesh *pColor )
{
	if ( !pColor || !pColor->m_pMesh || pColor->m_VertexCount <= 0 )
		return {};
	const int count = strip.m_VertexRemap.m_Count;
	if ( strip.m_OriginalColorLayout )
	{
		if ( count > pColor->m_VertexCount )
			return {};
		return { pColor->m_pMesh, pColor->m_OffsetInBytes, false };
	}

	// A split hardware chunk reordered its vertices. Gather exactly its VHV rows from the engine's pool.
	IMesh &source = *pColor->m_pMesh;
	MeshDesc_t src{};
	const int sourceCount = source.VertexCount();
	source.ModifyBeginEx( true, 0, sourceCount, 0, 0, src );
	const int stride = src.m_VertexSize_Specular;
	const int bytes = pColor->m_OffsetInBytes;
	if ( stride == 0 || bytes < 0 || bytes % stride != 0 || bytes / stride > sourceCount - pColor->m_VertexCount )
	{
		source.ModifyEnd( src );
		return {};
	}
	const unsigned short *pRemap = model.m_ColorVertexRemap.Base() + strip.m_VertexRemap.m_First;
	for ( int i = 0; i < count; ++i )
	{
		if ( pRemap[i] >= pColor->m_VertexCount )
		{
			source.ModifyEnd( src );
			return {};
		}
	}

	ctx.SetNumBoneWeights( 0 );
	IMesh *pColors = ctx.GetDynamicMeshEx( MATERIAL_VERTEX_FORMAT_COLOR, false );
	MeshDesc_t dst{};
	pColors->LockMesh( count, -1, dst );
	const unsigned char *pSrc = src.m_pSpecular + bytes;
	unsigned char *pDst = dst.m_pSpecular;
	for ( int i = 0; i < count; ++i, pDst += dst.m_VertexSize_Specular )
		std::memcpy( pDst, pSrc + pRemap[i] * stride, 4 );
	pColors->UnlockMesh( count, -1, dst );
	source.ModifyEnd( src );
	return { pColors, static_cast<int>( dst.VertexDesc_t::m_nOffset ), true };
}

void LoadStripPose( IMatRenderContext &ctx, const CPreparedModel &model, const CPreparedStrip &strip,
                    CStudioScratch &scratch, bool software )
{
	if ( software )
	{
		if ( !scratch.m_LoadedSoftwarePose || scratch.m_LoadedBoneWeights != 0 )
		{
			ctx.SetNumBoneWeights( 0 );
			ctx.MatrixMode( MATERIAL_MODEL );
			ctx.LoadIdentity();
			scratch.m_LoadedSoftwarePose = true;
			scratch.m_LoadedBoneWeights = 0;
			scratch.m_LoadedPaletteFirst = scratch.m_LoadedPaletteCount = -1;
			scratch.m_LoadedRigidBone = -1;
		}
	}
	else if ( strip.m_BoneWeights == 0 )
	{
		const int bone = strip.m_Palette.m_Count ? model.m_Palettes[strip.m_Palette.m_First] : 0;
		if ( scratch.m_LoadedSoftwarePose || scratch.m_LoadedBoneWeights != 0 || scratch.m_LoadedRigidBone != bone )
		{
			ctx.SetNumBoneWeights( 0 );
			ctx.MatrixMode( MATERIAL_MODEL );
			ctx.LoadMatrix( scratch.m_Pose[bone] );
			scratch.m_LoadedSoftwarePose = false;
			scratch.m_LoadedBoneWeights = 0;
			scratch.m_LoadedPaletteFirst = scratch.m_LoadedPaletteCount = -1;
			scratch.m_LoadedRigidBone = bone;
		}
	}
	else if ( scratch.m_LoadedSoftwarePose || scratch.m_LoadedBoneWeights != strip.m_BoneWeights ||
	          scratch.m_LoadedPaletteFirst != strip.m_Palette.m_First ||
	          scratch.m_LoadedPaletteCount != strip.m_Palette.m_Count )
	{
		if ( scratch.m_LoadedBoneWeights != strip.m_BoneWeights )
			ctx.SetNumBoneWeights( strip.m_BoneWeights );
		const auto *pPalette = model.m_Palettes.Base() + strip.m_Palette.m_First;
		const auto *pPrior = scratch.m_LoadedPaletteCount > 0 ?
		    model.m_Palettes.Base() + scratch.m_LoadedPaletteFirst :
		    nullptr;
		for ( int slot = 0; slot < strip.m_Palette.m_Count; ++slot )
			if ( slot >= scratch.m_LoadedPaletteCount || pPalette[slot] != pPrior[slot] )
				ctx.LoadBoneMatrix( slot, scratch.m_Pose[pPalette[slot]] );
		scratch.m_LoadedSoftwarePose = false;
		scratch.m_LoadedBoneWeights = strip.m_BoneWeights;
		scratch.m_LoadedPaletteFirst = strip.m_Palette.m_First;
		scratch.m_LoadedPaletteCount = strip.m_Palette.m_Count;
		scratch.m_LoadedRigidBone = -1;
	}
}

void SkinVertex( const CPreparedVertex &source, const matrix3x4_t *pPose, Vector &position, Vector &normal,
                 Vector *pTangent )
{
	const matrix3x4_t *pMatrix = pPose;
	matrix3x4_t weighted;
	if ( source.m_BoneCount == 1 && source.m_BoneWeights[0] > 0.0f )
		pMatrix = &pPose[source.m_Bones[0]];
	else if ( source.m_BoneCount > 1 )
	{
		// Admission retains only active joints in the pose. Zero-weight slots can name any bone.
		for ( int i = 0; i < source.m_BoneCount; ++i )
		{
			const float weight = source.m_BoneWeights[i];
			if ( weight == 0.0f )
				continue;
			const matrix3x4_t &bone = pPose[source.m_Bones[i]];
			if ( pMatrix != &weighted )
			{
				for ( int row = 0; row < 12; ++row )
					weighted.Base()[row] = weight * bone.Base()[row];
				pMatrix = &weighted;
			}
			else
			{
				for ( int row = 0; row < 12; ++row )
					weighted.Base()[row] += weight * bone.Base()[row];
			}
		}
	}
	Vector result;
	VectorTransform( position, *pMatrix, result );
	position = result;
	VectorRotate( normal, *pMatrix, result );
	normal = result;
	if ( pTangent )
	{
		VectorRotate( *pTangent, *pMatrix, result );
		*pTangent = result;
	}
}

void WriteDebugLine( CMeshBuilder &builder, const Vector &a, const Vector &b, unsigned char r, unsigned char g,
                     unsigned char blue )
{
	builder.Position3fv( a.Base() );
	builder.Color4ub( r, g, blue, 255 );
	builder.AdvanceVertex();
	builder.Position3fv( b.Base() );
	builder.Color4ub( r, g, blue, 255 );
	builder.AdvanceVertex();
}

void DrawVertexAxes( IMatRenderContext &ctx, const CStudioScratch &scratch, int count, bool tangentFrame )
{
	ctx.SetNumBoneWeights( 0 );
	ctx.LoadIdentity();
	ctx.Bind( s_pDebugVertexColor );
	constexpr int kVerticesPerBatch = 8192;
	for ( int first = 0; first < count; first += kVerticesPerBatch )
	{
		const int end = MIN( count, first + kVerticesPerBatch );
		IMesh *pMesh = ctx.GetDynamicMeshEx( VERTEX_POSITION | VERTEX_COLOR, false );
		CMeshBuilder builder;
		builder.Begin( pMesh, MATERIAL_LINES, ( end - first ) * ( tangentFrame ? 3 : 1 ) );
		for ( int i = first; i < end; ++i )
		{
			const CStudioFlexVertex &vertex = scratch.m_TransientVertices[i];
			WriteDebugLine( builder, vertex.m_Position, vertex.m_Position + vertex.m_Normal, 0, 0, 255 );
			if ( tangentFrame )
			{
				const Vector &tangent = vertex.m_Tangent.AsVector3D();
				const Vector bitangent = CrossProduct( vertex.m_Normal, tangent ) * vertex.m_Tangent.w;
				WriteDebugLine( builder, vertex.m_Position, vertex.m_Position + tangent, 255, 0, 0 );
				WriteDebugLine( builder, vertex.m_Position, vertex.m_Position + bitangent, 0, 255, 0 );
			}
		}
		builder.End( false, true );
	}
}

enum class SurfaceLight
{
	Shader,
	Software,
	Mouth,
};

IMesh *BindFlexStream( IMatRenderContext &ctx, const CPreparedModel &model, const CPreparedStrip &strip,
    const CStudioScratch &scratch )
{
	const int first = model.m_Meshes[strip.m_Mesh].m_Vertices.m_First;
	const int count = strip.m_VertexRemap.m_Count;
	const auto *pRemap = model.m_VertexRemap.Base() + strip.m_VertexRemap.m_First;
	const auto *pEpoch = scratch.m_FlexVertexEpoch.Base() + first;
	const auto *pOffsets = scratch.m_FlexOffsets.Base() + first;
	IMesh *pFlex = ctx.GetFlexMesh();
	CMeshBuilder builder;
	int byteOffset;
	builder.Begin( pFlex, MATERIAL_HETEROGENOUS, count, 0, &byteOffset );
	// The index buffer addresses base vertex IDs, including vertices untouched by the active flexes.
	for ( int i = 0; i < count; ++i )
	{
		const int source = pRemap[i];
		if ( pEpoch[source] == scratch.m_FaceEpoch )
		{
			const auto &offset = pOffsets[source];
			builder.Position3fv( offset.m_Data );
			builder.Wrinkle1f( offset.m_Data[3] );
			builder.NormalDelta3fv( offset.m_Data + 4 );
		}
		else
		{
			builder.Position3f( 0, 0, 0 );
			builder.Wrinkle1f( 0 );
			builder.NormalDelta3f( 0, 0, 0 );
		}
		builder.AdvanceVertex();
	}
	builder.End();
	strip.m_pMesh->SetFlexMesh( pFlex, byteOffset );
	return pFlex;
}

void DrawGeometry( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
    CStudioScratch &scratch, const CStudioColorMesh *pColor, bool software, bool flex,
    SurfaceLight lighting, bool axes, bool opaqueSurface, bool streamFlex = false )
{
	const auto &model = *draw.m_List.m_pModel;
	const CColorBinding colors = BindableColors( ctx, model, strip, pColor );
	if ( colors.m_Dynamic )
	{
		scratch.m_LoadedSoftwarePose = false;
		scratch.m_LoadedBoneWeights = -1;
		scratch.m_LoadedPaletteFirst = scratch.m_LoadedPaletteCount = -1;
		scratch.m_LoadedRigidBone = -1;
	}
	LoadStripPose( ctx, model, strip, scratch, software );
	IMesh *pMesh = strip.m_pMesh;
	IMesh *pFlexMesh = nullptr;
	if ( streamFlex )
		pFlexMesh = BindFlexStream( ctx, model, strip, scratch );
	else if ( software || flex )
	{
		// Copy just the vertex stream; the authored/chunk index buffer is also valid after deformation.
		VertexFormat_t format = strip.m_VertexFormat & ~VERTEX_FORMAT_COMPRESSED;
		if ( software )
			format &= ~( VERTEX_BONE_INDEX | VERTEX_BONE_WEIGHT_MASK );
		if ( lighting != SurfaceLight::Shader )
			format |= VERTEX_COLOR;
		pMesh = ctx.GetDynamicMeshEx( format, false, nullptr, strip.m_pMesh );
		const bool userData = UserDataSize( format ) == 4;
		const bool tangents = userData || ( format & VERTEX_TANGENT_SPACE ) || axes;
		int texStages[VERTEX_MAX_TEXTURE_COORDINATES], texSizes[VERTEX_MAX_TEXTURE_COORDINATES];
		int texCoords = 0;
		for ( int stage = 0; stage < VERTEX_MAX_TEXTURE_COORDINATES; ++stage )
		{
			const int size = TexCoordSize( stage, format );
			if ( size )
			{
				texStages[texCoords] = stage;
				texSizes[texCoords++] = size;
			}
		}
		const CPreparedMesh &mesh = model.m_Meshes[strip.m_Mesh];
		const CPreparedVertex *pVertices = model.m_Vertices.Base() + mesh.m_Vertices.m_First;
		const int first = strip.m_VertexRemap.m_First, count = strip.m_VertexRemap.m_Count;
		Vector ambient[kAmbientFaces];
		const bool softwareLight = lighting != SurfaceLight::Shader && !draw.m_State.m_Config.fullbright;
		if ( softwareLight )
		{
			for ( int i = 0; i < kAmbientFaces; ++i )
				ambient[i] = draw.m_State.m_AmbientCube[i].AsVector3D();
		}
		CMeshBuilder builder;
		builder.Begin( pMesh, MATERIAL_HETEROGENOUS, count, 0 );
		for ( int i = 0; i < count; ++i )
		{
			const int sourceID = model.m_VertexRemap[first + i];
			const CPreparedVertex &source = pVertices[sourceID];
			const auto *pFlex = flex ? FindFlexVertex( scratch, mesh, sourceID ) : nullptr;
			Vector position = pFlex ? pFlex->m_Position.AsVector3D() : source.m_Position;
			Vector normal = pFlex ? pFlex->m_Normal.AsVector3D() : source.m_Normal;
			Vector4D tangent = pFlex ? pFlex->m_Tangent : source.m_Tangent;
			if ( software )
				SkinVertex( source, scratch.m_Pose.Base(), position, normal,
				            tangents ? &tangent.AsVector3D() : nullptr );
			builder.Position3fv( position.Base() );
			builder.Normal3fv( normal.Base() );
			for ( int t = 0; t < texCoords; ++t )
			{
				const int stage = texStages[t];
				const float u = source.m_TexCoord.x, v = source.m_TexCoord.y;
				switch ( texSizes[t] )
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
			if ( userData )
				builder.UserData( tangent.Base() );
			if ( format & VERTEX_SPECULAR )
				builder.Specular4ub( 255, 255, 255, 255 );
			if ( format & VERTEX_TANGENT_S )
				builder.TangentS3fv( tangent.Base() );
			if ( format & VERTEX_TANGENT_T )
			{
				const Vector bitangent = CrossProduct( normal, tangent.AsVector3D() ) * tangent.w;
				builder.TangentT3fv( bitangent.Base() );
			}
			if ( !software && strip.m_BoneWeights != 0 )
			{
				const CPreparedSkinVertex &skin = model.m_SkinVertices[first + i];
				builder.CompressedBoneWeight3fv<VERTEX_COMPRESSION_NONE>( skin.m_Weights );
				for ( int j = 0; j < 3; ++j )
					builder.BoneMatrix( j, skin.m_Slots[j] );
				builder.BoneMatrix( 3, 0 );
			}
			if ( softwareLight )
			{
				Vector light;
				ComputeLighting( ambient, draw.m_State.m_LocalLightCount, draw.m_State.m_LocalLights, position, normal,
				                 light, -FLT_MAX );
				if ( lighting == SurfaceLight::Mouth )
					light *= MouthLight( scratch, normal );
				builder.Color4ub( LinearToLightmap( light.x ), LinearToLightmap( light.y ), LinearToLightmap( light.z ),
				                  255 );
			}
			else if ( format & VERTEX_COLOR )
				builder.Color4ub( 255, 255, 255, 255 );
			builder.AdvanceVertex();
			if ( axes )
				scratch.m_TransientVertices[i] = { position, normal, tangent };
		}
		builder.End();
	}

	pMesh->SetPrimitiveType( strip.m_Primitive );
	if ( colors.m_pMesh )
		pMesh->SetColorMesh( colors.m_pMesh, colors.m_Offset );
	if ( opaqueSurface && r_dx12_worker_models.GetBool() && draw.m_Op == StudioOp::DrawModel && !software && !flex &&
	     !draw.m_State.m_pForcedMaterial && !( draw.m_Flags & STUDIORENDER_DRAW_ACCURATETIME ) && StudioDrawDX12() )
		StudioDrawDX12()->DrawOpaqueRange( pMesh, strip.m_FirstIndex, strip.m_IndexCount );
	else
		pMesh->Draw( strip.m_FirstIndex, strip.m_IndexCount );
	if ( pFlexMesh )
	{
		pMesh->DisableFlexMesh();
		pFlexMesh->MarkAsDrawn();
	}
	if ( colors.m_pMesh )
		pMesh->SetColorMesh( nullptr, 0 );
	if ( colors.m_Dynamic )
		colors.m_pMesh->MarkAsDrawn();
	if ( axes )
	{
		DrawVertexAxes( ctx, scratch, strip.m_VertexRemap.m_Count, draw.m_State.m_Config.bDrawTangentFrame );
		scratch.m_LoadedSoftwarePose = false;
		scratch.m_LoadedBoneWeights = -1;
		scratch.m_LoadedPaletteFirst = scratch.m_LoadedPaletteCount = -1;
		scratch.m_LoadedRigidBone = -1;
	}
}

bool IsDepthOverride( const CStudioPacket &draw )
{
	return draw.m_State.m_OverrideType == OVERRIDE_DEPTH_WRITE ||
	    draw.m_State.m_OverrideType == OVERRIDE_SSAO_DEPTH_WRITE || ( draw.m_Flags & STUDIORENDER_SSAODEPTHTEXTURE );
}

IMaterial *SurfaceMaterial( IMatRenderContext &ctx, const CStudioPacket &draw, IMaterial &original )
{
	const auto &state = draw.m_State;
	if ( IsDepthOverride( draw ) )
		return ResolveStudioDepthMaterial( original,
		                                   state.m_OverrideType == OVERRIDE_SSAO_DEPTH_WRITE ||
		                                       ( draw.m_Flags & STUDIORENDER_SSAODEPTHTEXTURE ) );
	if ( Wireframe( draw ) && !state.m_pForcedMaterial )
		return s_pWireframe[state.m_Config.bDrawZBufferedWireframe];
	if ( state.m_Config.bShowEnvCubemapOnly && !state.m_pForcedMaterial )
		return s_pEnvCubemap;

	IMaterial *pMaterial = state.m_pForcedMaterial ? state.m_pForcedMaterial : &original;
	if ( state.m_pForcedMaterial && state.m_OverrideType == OVERRIDE_BUILD_SHADOWS )
	{
		static unsigned originalToken = 0;
		original.AlphaModulate( 1.0f );
		ctx.Bind( &original, draw.m_pImmediateProxyData );
		if ( IMaterialVar *pVar = pMaterial->FindVarFast( "$translucent_material", &originalToken ) )
			pVar->SetMaterialValue( original.IsTranslucent() || original.IsAlphaTested() ? &original : nullptr );
	}
	pMaterial->AlphaModulate( state.m_Alpha );
	pMaterial->ColorModulate( state.m_Color.x, state.m_Color.y, state.m_Color.z );
	return pMaterial;
}

bool DrawSurfaceGroup( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
    CStudioScratch &scratch, int group, int stripCount = 1 )
{
	const bool depth = IsDepthOverride( draw );
	if ( depth && group == STUDIORENDER_DRAW_TRANSLUCENT_ONLY )
		return false;

	IMaterial *pOriginal = draw.m_List.Material( strip.m_MaterialSlot );
	IMaterial *pMaterial = SurfaceMaterial( ctx, draw, *pOriginal );
	if ( !pMaterial )
		return false;
	if ( depth )
	{
		if ( FlexEnabled( draw, strip ) )
			FlexMesh( draw, strip.m_Mesh, scratch, false );
		DrawDepthGeometry( ctx, draw, strip, scratch, *pMaterial );
		return false;
	}

	const CStudioColorMesh *pColor = SurfaceColor( draw, strip );
	static unsigned lightmapToken = 0;
	if ( IMaterialVar *pVar = pMaterial->FindVarFast( "$lightmap", &lightmapToken ) )
	{
		if ( pColor && pColor->m_pLightmap )
			pVar->SetTextureValue( pColor->m_pLightmap );
		else
			pVar->SetUndefined();
	}

	// Each material issues its own shader passes; the SDK translucency query chooses its model draw group.
	const bool debug = pMaterial == s_pWireframe[0] || pMaterial == s_pWireframe[1] || pMaterial == s_pEnvCubemap;
	void *pProxyData = debug ? nullptr : draw.m_pImmediateProxyData;
	if ( pMaterial == pOriginal && pMaterial != draw.m_State.m_pForcedMaterial &&
	     !BindFaceMaterial( ctx, draw, strip, scratch, *pMaterial ) )
		return false;
	ctx.Bind( pMaterial, pProxyData );
	const bool translucent = !debug && pMaterial->IsTranslucent();
	if ( group != STUDIORENDER_DRAW_ENTIRE_MODEL && ( group == STUDIORENDER_DRAW_TRANSLUCENT_ONLY ) != translucent )
		return translucent;

	const auto &config = draw.m_State.m_Config;
	const bool axes = config.bDrawNormals || config.bDrawTangentFrame;
	const bool softwareLight = !( pColor && pColor->m_pMesh ) &&
	    ( config.bSoftwareLighting || ( pMaterial->IsVertexLit() && pMaterial->NeedsSoftwareLighting() ) );
	const bool mouth = softwareLight && draw.m_List.m_pModel->m_Mouth.m_Bone >= 0 && IsMouthMaterial( *pMaterial );
	const SurfaceLight lighting =
	    !softwareLight ? SurfaceLight::Shader : ( mouth ? SurfaceLight::Mouth : SurfaceLight::Software );
	const bool software = axes || softwareLight || SoftwareSkin( draw, strip, *pMaterial );
	const bool flexEnabled = FlexEnabled( draw, strip );
	const bool flexStream = flexEnabled && strip.m_StreamFlex && !software && !debug && !draw.m_State.m_pForcedMaterial;
	if ( flexEnabled )
		FlexMesh( draw, strip.m_Mesh, scratch, !flexStream );
	const bool flex = flexEnabled && scratch.m_FlexedMesh == strip.m_Mesh;
	if ( software || ( flex && !flexStream ) ? !config.bNoSoftware : !config.bNoHardware )
		for ( int i = 0; i < stripCount; ++i )
			DrawGeometry( ctx, draw, ( &strip )[i], scratch, pColor, software, flex, lighting, axes,
				!translucent && !debug, flex && flexStream );
	return translucent;
}

void DrawModelSurfaces( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch )
{
	const int group = draw.m_Flags & STUDIORENDER_DRAW_GROUP_MASK;
	const auto &model = *draw.m_List.m_pModel;
	const CStudioRange *pRanges = model.m_SubmodelStrips.Base() + model.m_Lods[draw.m_List.m_Lod].m_SubmodelStrips.m_First;
	const auto *pStrips = model.m_Strips.Base();
	const auto &config = draw.m_State.m_Config;
	const bool coalesce = !IsDepthOverride( draw ) && !config.bDrawNormals && !config.bDrawTangentFrame &&
	    !draw.m_State.m_pForcedMaterial;
	bool translucent = group == STUDIORENDER_DRAW_TRANSLUCENT_ONLY;
	for ( const int pass : { STUDIORENDER_DRAW_OPAQUE_ONLY, STUDIORENDER_DRAW_TRANSLUCENT_ONLY } )
	{
		if ( ( group != STUDIORENDER_DRAW_ENTIRE_MODEL && group != pass ) ||
		     ( pass == STUDIORENDER_DRAW_TRANSLUCENT_ONLY && !translucent ) )
			continue;
		for ( int i = 0; i < model.m_BodyParts.Count(); ++i )
		{
			const int submodel = draw.m_List.Submodel( i );
			const CStudioRange range = pRanges[submodel];
			if ( !range.m_Count )
				continue;
			EvaluateFace( draw, submodel, scratch );
			const auto *pEnd = pStrips + range.m_First + range.m_Count;
			for ( const auto *pStrip = pStrips + range.m_First; pStrip < pEnd; )
			{
				const auto sameGroup = [pStrip]( const CPreparedStrip &other )
				{
					return other.m_Mesh == pStrip->m_Mesh && other.m_Group == pStrip->m_Group;
				};
				const auto *pNext = pStrip + 1;
				if ( coalesce && pNext < pEnd && sameGroup( *pNext ) &&
				    !draw.m_List.Material( pStrip->m_MaterialSlot )->HasProxy() )
				{
					do
					{
						++pNext;
					} while ( pNext < pEnd && sameGroup( *pNext ) );
				}
				translucent |= DrawSurfaceGroup( ctx, draw, *pStrip, scratch, pass, static_cast<int>( pNext - pStrip ) );
				pStrip = pNext;
			}
		}
	}
}

void DrawModelDebug( IMatRenderContext &ctx, const CStudioPacket &draw )
{
	const auto &model = *draw.m_List.m_pModel;
	ctx.SetNumBoneWeights( 0 );
	ctx.LoadIdentity();
	if ( draw.m_State.m_Config.drawEntities == 2 )
	{
		ctx.Bind( s_pDebugBones );
		IMesh *pMesh = ctx.GetDynamicMeshEx( VERTEX_POSITION | VERTEX_COLOR, false );
		CMeshBuilder builder;
		builder.Begin( pMesh, MATERIAL_LINES, draw.m_BoneCount );
		for ( int bone = 0; bone < draw.m_BoneCount; ++bone )
		{
			const int parent = model.m_BoneParents[bone];
			if ( parent < 0 )
				continue;
			Vector a, b;
			MatrixGetColumn( draw.m_pBones[parent], 3, a );
			MatrixGetColumn( draw.m_pBones[bone], 3, b );
			WriteDebugLine( builder, a, b, 255, 255, 255 );
		}
		builder.End( false, true );
	}
	else if ( model.m_HitboxSets.IsValidIndex( draw.m_HitboxSet ) )
	{
		const CStudioRange bounds = model.m_HitboxSets[draw.m_HitboxSet];
		ctx.Bind( s_pDebugVertexColor );
		for ( int i = bounds.m_First; i < bounds.m_First + bounds.m_Count; ++i )
		{
			const auto &box = model.m_Hitboxes[i];
			Vector corners[8];
			for ( int j = 0; j < 8; ++j )
			{
				const Vector pos( j & 1 ? box.m_Max.x : box.m_Min.x, j & 2 ? box.m_Max.y : box.m_Min.y,
				                  j & 4 ? box.m_Max.z : box.m_Min.z );
				VectorTransform( pos, draw.m_pBones[box.m_Bone], corners[j] );
			}
			IMesh *pMesh = ctx.GetDynamicMeshEx( VERTEX_POSITION | VERTEX_COLOR, false );
			CMeshBuilder builder;
			builder.Begin( pMesh, MATERIAL_LINES, 12 );
			for ( int j = 0; j < 8; ++j )
			{
				for ( int axis = 1; axis <= 4; axis *= 2 )
				{
					if ( !( j & axis ) )
						WriteDebugLine( builder, corners[j], corners[j | axis], 255, 255, 255 );
				}
			}
			builder.End( false, true );
		}
	}
}

void DrawFlashlights( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch, bool decals )
{
	bool flashlight = false;
	for ( int i = 0; i < s_Shadows.Count(); ++i )
	{
		CStudioShadow &shadow = s_Shadows[i];
		if ( !shadow.m_IsFlashlight )
			continue;
		if ( !flashlight )
		{
			ctx.SetFlashlightMode( true );
			flashlight = true;
		}
		auto &state = shadow.m_Flashlight;
		ctx.SetFlashlightStateEx( state, shadow.m_WorldToTexture, shadow.m_pDepthTexture );
		const bool scissor = r_flashlightscissor.GetBool() && state.DoScissor() && !ctx.GetRenderTarget();
		if ( scissor )
			ctx.SetScissorRect( state.GetLeft(), state.GetTop(), state.GetRight(), state.GetBottom(), true );
		if ( decals )
			DrawDecals( ctx, draw, scratch );
		else
			DrawModelSurfaces( ctx, draw, scratch );
		if ( scissor )
			ctx.SetScissorRect( -1, -1, -1, -1, false );
	}
	if ( flashlight )
		ctx.SetFlashlightMode( false );
}

void DrawShadows( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch, bool decalPass )
{
	if ( s_Shadows.IsEmpty() || ( draw.m_Flags & STUDIORENDER_DRAW_NO_SHADOWS ) || ctx.GetFlashlightMode() )
		return;

	DrawFlashlights( ctx, draw, scratch, false );
	for ( int i = 0; i < s_Shadows.Count(); ++i )
	{
		const CStudioShadow &shadow = s_Shadows[i];
		if ( shadow.m_IsFlashlight )
			continue;
		CStudioPacket projected = draw;
		projected.m_State.m_pForcedMaterial = shadow.m_pMaterial;
		projected.m_State.m_OverrideType = OVERRIDE_NORMAL;
		projected.m_pImmediateProxyData = shadow.m_pImmediateProxyData;
		projected.m_pColors = nullptr;
		DrawModelSurfaces( ctx, projected, scratch );
	}
	if ( decalPass )
		DrawFlashlights( ctx, draw, scratch, true );
}

void PrepareInstance( const CStudioPacket &draw, CStudioScratch &scratch )
{
	if ( draw.m_Op == StudioOp::DrawModel )
		BuildPose( *draw.m_List.m_pModel, draw.m_List.m_Lod, draw.m_pBones, scratch.m_Pose.Base() );
	else
		scratch.m_Pose[0] = draw.m_pBones[0];
	BeginFaceDraw( draw, scratch );
}
} // namespace

void InitStudioResources()
{
	s_Shadows.EnsureCapacity( kShadowCapacity );
	RestoreStudioResources( 0 );
	// The material system restores the glint render target with its other named targets.
	InitFaceResources();
}

void ShutdownStudioResources()
{
	ShutdownFaceResources();
	ReleaseStudioResources();
	s_Shadows.Purge();
}

void ReleaseStudioResources()
{
	ClearShadowList();
	// Restore may be omitted on shutdown after a device release.
	if ( !s_pWireframe[0] )
		return;
	ShutdownStudioDepth();
	ReleaseDebugMaterial( s_pWireframe[0] );
	ReleaseDebugMaterial( s_pWireframe[1] );
	ReleaseDebugMaterial( s_pEnvCubemap );
	ReleaseDebugMaterial( s_pDebugVertexColor );
	ReleaseDebugMaterial( s_pDebugBones );
}

void RestoreStudioResources( int )
{
	if ( s_pWireframe[0] )
		return;
	InitStudioDepth();
	s_pWireframe[0] = LoadDebugMaterial( "//platform/materials/debug/debugmrmwireframe" );
	s_pWireframe[1] = LoadDebugMaterial( "//platform/materials/debug/debugmrmwireframezbuffer" );
	s_pEnvCubemap = LoadDebugMaterial( "//platform/materials/debug/env_cubemap_model" );
	s_pDebugVertexColor = LoadDebugMaterial( "//platform/materials/debug/debugvertexcolor" );
	s_pDebugBones = LoadDebugMaterial( "//platform/materials/debug/debugmodelbones" );
}

IMaterial *DecalWireframeMaterial()
{
	return s_pWireframe[0];
}

void ReplayStudioFrame( IMatRenderContext &ctx, bool begin )
{
	if ( !begin )
		ctx.Flush( false );
}

void ReplayStudioShadow( IMatRenderContext &, const CStudioShadow &shadow )
{
	Assert( s_Shadows.Count() < kShadowCapacity );
	HoldShadow( shadow );
	s_Shadows.AddToTail( shadow );
}

void ClearStudioShadows( IMatRenderContext & )
{
	ClearShadowList();
}

bool StudioDepthNeedsDynamicGeometry( const CStudioPacket &draw, const CPreparedStrip &strip,
                                      const CStudioScratch &scratch, IMaterial &depth )
{
	return SoftwareSkin( draw, strip, depth ) || ( FlexEnabled( draw, strip ) && scratch.m_FlexedMesh == strip.m_Mesh );
}

void DrawDepthGeometry( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
                        CStudioScratch &scratch, IMaterial &depth )
{
	const bool software = SoftwareSkin( draw, strip, depth );
	const bool flex = FlexEnabled( draw, strip ) && scratch.m_FlexedMesh == strip.m_Mesh;
	const auto &config = draw.m_State.m_Config;
	if ( software || flex ? config.bNoSoftware : config.bNoHardware )
		return;
	// Keep deformed positions in stream zero for shadow replay.
	if ( flex )
		FlexMesh( draw, strip.m_Mesh, scratch );
	ctx.Bind( &depth );
	DrawGeometry( ctx, draw, strip, scratch, nullptr, software, flex, SurfaceLight::Shader, false, false );
}

void DrawSurface( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
                  CStudioScratch &scratch )
{
	DrawSurfaceGroup( ctx, draw, strip, scratch, draw.m_Flags & STUDIORENDER_DRAW_GROUP_MASK );
}

void ReplayDraw( IMatRenderContext &ctx, const CStudioPacket &draw )
{
	const auto &model = *draw.m_List.m_pModel;
	auto &scratch = model.m_Scratch;
	if ( draw.m_Op == StudioOp::AddDecal )
	{
		ProjectDecal( ctx, draw, scratch );
		return;
	}
	if ( draw.m_Flags & STUDIORENDER_GENERATE_STATS )
		return;
	if ( draw.m_Flags & STUDIORENDER_SHADOWDEPTHTEXTURE )
	{
		DrawStudioDepth( ctx, draw, scratch );
		return;
	}

	CModelMatrixScope matrixScope( ctx );
	const bool opaque = ( draw.m_Flags & STUDIORENDER_DRAW_GROUP_MASK ) != STUDIORENDER_DRAW_TRANSLUCENT_ONLY;
	const int debug = draw.m_State.m_Config.drawEntities;
	if ( debug == 2 || debug == 3 )
	{
		if ( opaque )
			DrawModelDebug( ctx, draw );
		return;
	}
	const bool depth = IsDepthOverride( draw );
	// Studio setters and direct engine light writes are already in this queue, in caller order.
	// Reinstalling the packet's last studio light values here would undo engine VHV/fullbright disables.
	if ( draw.m_Op == StudioOp::DrawArray )
	{
		DrawProps( ctx, draw );
		return;
	}
	const bool decals = opaque && draw.m_pDecals && !depth && !draw.m_State.m_pForcedMaterial;
	if ( draw.m_Op == StudioOp::DrawStaticProp )
	{
		DrawProps( ctx, draw );
		if ( depth || ( !decals && s_Shadows.IsEmpty() ) )
			return;
	}
	PrepareInstance( draw, scratch );
	if ( draw.m_Op == StudioOp::DrawModel )
		DrawModelSurfaces( ctx, draw, scratch );
	if ( decals && draw.m_Op != StudioOp::DrawShadows )
		DrawDecals( ctx, draw, scratch );
	if ( !depth && draw.m_Op != StudioOp::DrawDecals && !draw.m_State.m_pForcedMaterial )
		DrawShadows( ctx, draw, scratch, decals );
}
} // namespace studio
