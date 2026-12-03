// Project studio decals onto prepared triangles and reattach them to the current pose at draw time.
#include "studio_internal.h"
#include "studio_surface.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imesh.h"

namespace studio
{
namespace
{
constexpr int kMaxIndices = 2048;
constexpr int kMaxHits = 256;
constexpr int kPageCount = 2048;
constexpr int kPolygonsPerPage = 8;
constexpr int kClipVertices = 7; // Triangle plus at most one vertex for each UV clip plane.
// A single pending hit cannot exhaust the pool even if one triangle occupies every index slot it can use.
static_assert( kPageCount > MAX_NUM_LODS * ( kMaxIndices / 3 + kPolygonsPerPage - 1 ) / kPolygonsPerPage );

struct CDecalPoint
{
	Vector2D m_UV;
	Vector2D m_Bary; // Weights of source corners 1 and 2; corner 0 is implicit.
};

struct CDecalPolygon
{
	int m_Strip;
	unsigned short m_Vertex[3];
	unsigned char m_Count;
	CDecalPoint m_Point[kClipVertices];
};

struct CDecalPage
{
	int m_Next, m_Count;
	CDecalPolygon m_Polygons[kPolygonsPerPage];
};

struct CDecalLod
{
	int m_Head, m_Tail, m_Indices;
};

struct CDecalHit
{
	int m_PrevGlobal, m_NextGlobal, m_PrevOnModel, m_NextOnModel;
	CStudioDecalList *m_pOwner;
	IMaterial *m_pMaterial;
	double m_FadeStart;
	float m_FadeDuration;
	CDecalLod m_Lods[MAX_NUM_LODS];
};

// FIFO replay owns both pools. Index zero is null; freed entries are reused without a heap allocation.
CDecalHit s_Hits[kMaxHits + 1];
CDecalPage s_Pages[kPageCount + 1];
int s_FirstHit, s_LastHit, s_HitCount, s_FreeHit, s_FreePage;
int s_NextHit = 1, s_NextPage = 1;
} // namespace

struct CStudioDecalList
{
	int m_Head = 0, m_Tail = 0, m_Count = 0;
};

namespace
{
void Retire( int index )
{
	auto &hit = s_Hits[index];
	auto &owner = *hit.m_pOwner;
	( hit.m_PrevGlobal ? s_Hits[hit.m_PrevGlobal].m_NextGlobal : s_FirstHit ) = hit.m_NextGlobal;
	( hit.m_NextGlobal ? s_Hits[hit.m_NextGlobal].m_PrevGlobal : s_LastHit ) = hit.m_PrevGlobal;
	( hit.m_PrevOnModel ? s_Hits[hit.m_PrevOnModel].m_NextOnModel : owner.m_Head ) = hit.m_NextOnModel;
	( hit.m_NextOnModel ? s_Hits[hit.m_NextOnModel].m_PrevOnModel : owner.m_Tail ) = hit.m_PrevOnModel;
	for ( const auto &lod : hit.m_Lods )
	{
		if ( lod.m_Head )
		{
			s_Pages[lod.m_Tail].m_Next = s_FreePage;
			s_FreePage = lod.m_Head;
		}
	}
	hit.m_pMaterial->DecrementReferenceCount();
	hit.m_NextGlobal = s_FreeHit;
	s_FreeHit = index;
	--owner.m_Count;
	--s_HitCount;
}

void Publish( CDecalHit &pending, CStudioDecalList &owner )
{
	const int index = s_FreeHit ? s_FreeHit : s_NextHit++;
	if ( s_FreeHit )
		s_FreeHit = s_Hits[index].m_NextGlobal;
	pending.m_PrevGlobal = s_LastHit;
	pending.m_PrevOnModel = owner.m_Tail;
	pending.m_pOwner = &owner;
	pending.m_pMaterial->IncrementReferenceCount();
	s_Hits[index] = pending;
	( s_LastHit ? s_Hits[s_LastHit].m_NextGlobal : s_FirstHit ) = index;
	( owner.m_Tail ? s_Hits[owner.m_Tail].m_NextOnModel : owner.m_Head ) = index;
	s_LastHit = owner.m_Tail = index;
	++s_HitCount;
	++owner.m_Count;
}

void Append( CDecalLod &lod, const CDecalPolygon &polygon )
{
	if ( !lod.m_Tail || s_Pages[lod.m_Tail].m_Count == kPolygonsPerPage )
	{
		if ( !s_FreePage && s_NextPage > kPageCount )
			Retire( s_FirstHit );
		const int index = s_FreePage ? s_FreePage : s_NextPage++;
		auto &page = s_Pages[index];
		if ( s_FreePage )
			s_FreePage = page.m_Next;
		page.m_Next = page.m_Count = 0;
		( lod.m_Tail ? s_Pages[lod.m_Tail].m_Next : lod.m_Head ) = index;
		lod.m_Tail = index;
	}
	auto &page = s_Pages[lod.m_Tail];
	auto &out = page.m_Polygons[page.m_Count++];
	out.m_Strip = polygon.m_Strip;
	out.m_Count = polygon.m_Count;
	for ( int i = 0; i < 3; ++i )
		out.m_Vertex[i] = polygon.m_Vertex[i];
	for ( int i = 0; i < polygon.m_Count; ++i )
		out.m_Point[i] = polygon.m_Point[i];
	lod.m_Indices += 3 * ( polygon.m_Count - 2 );
}

bool ExceedsMaterialBudget( const CStudioDecalList &list, const CDecalHit &pending )
{
	for ( int lod = 0; lod < MAX_NUM_LODS; ++lod )
	{
		int indices = pending.m_Lods[lod].m_Indices;
		if ( !indices )
			continue;
		for ( int i = list.m_Head; i; i = s_Hits[i].m_NextOnModel )
		{
			const auto &hit = s_Hits[i];
			if ( hit.m_pMaterial == pending.m_pMaterial )
				indices += hit.m_Lods[lod].m_Indices;
		}
		if ( indices > kMaxIndices )
			return true;
	}
	return false;
}

struct CDecalBasis
{
	Vector m_Origin, m_U, m_V, m_Normal;
	float m_Radius;
	bool m_NoPokethru;

	bool Init( const CStudioDecalProjection &project )
	{
		m_Origin = project.m_Ray.m_Start;
		m_Normal = -Vector( project.m_Ray.m_Delta.x, project.m_Ray.m_Delta.y, project.m_Ray.m_Delta.z );
		if ( !VectorNormalize( m_Normal ) || !( project.m_Radius > 0.0f ) )
			return false;
		CrossProduct( project.m_Up, m_Normal, m_U );
		if ( VectorNormalize( m_U ) < 1e-3f )
		{
			const Vector perpendicular( project.m_Up.y, project.m_Up.z, project.m_Up.x );
			CrossProduct( perpendicular, m_Normal, m_U );
			if ( VectorNormalize( m_U ) < 1e-3f )
				return false;
		}
		CrossProduct( m_Normal, m_U, m_V );
		m_Radius = project.m_Radius;
		m_NoPokethru = project.m_NoPokethru;
		const float scale = 0.5f / m_Radius;
		m_U *= scale;
		m_V *= scale;
		return true;
	}
};

int UVOutcode( const Vector2D &uv )
{
	return ( uv.x < 0.0f ? 1 : uv.x > 1.0f ? 2 :
	                                         0 ) |
	    ( uv.y < 0.0f ? 4 : uv.y > 1.0f ? 8 :
	                                      0 );
}

int ClipPlane( CDecalPoint *pOut, const CDecalPoint *pIn, int count, int plane )
{
	const int axis = plane / 2;
	const bool upper = ( plane & 1 ) != 0;
	const float planeValue = upper ? 1.0f : 0.0f;
	const CDecalPoint *pPrevious = &pIn[count - 1];
	int out = 0;
	for ( int i = 0; i < count; ++i )
	{
		const auto &point = pIn[i];
		const float a = pPrevious->m_UV[axis];
		const float b = point.m_UV[axis];
		const bool inside = upper ? b <= planeValue : b >= planeValue;
		if ( inside != ( upper ? a <= planeValue : a >= planeValue ) && a != planeValue && b != planeValue )
		{
			const float fraction = ( planeValue - a ) / ( b - a );
			auto &intersection = pOut[out++];
			intersection.m_UV[axis] = planeValue;
			intersection.m_UV[1 - axis] = Lerp( fraction, pPrevious->m_UV[1 - axis], point.m_UV[1 - axis] );
			intersection.m_Bary.x = Lerp( fraction, pPrevious->m_Bary.x, point.m_Bary.x );
			intersection.m_Bary.y = Lerp( fraction, pPrevious->m_Bary.y, point.m_Bary.y );
		}
		if ( inside )
			pOut[out++] = point;
		pPrevious = &point;
	}
	return out;
}

int ClipToRect( CDecalPoint ( &points )[kClipVertices] )
{
	const int flags[3] = { UVOutcode( points[0].m_UV ), UVOutcode( points[1].m_UV ), UVOutcode( points[2].m_UV ) };
	if ( flags[0] & flags[1] & flags[2] )
		return 0;
	const int planes = flags[0] | flags[1] | flags[2];
	if ( !planes )
		return 3;

	// Stock used the original triangles for skinned targets because an interpolated vertex cannot carry one
	// set of bone indices. Keeping its three corner weights instead gives the same skinned surface after clipping.
	CDecalPoint temp[kClipVertices];
	CDecalPoint *pIn = points, *pOut = temp;
	int count = 3;
	for ( int plane = 0; plane < 4; ++plane )
	{
		if ( !( planes & ( 1 << plane ) ) )
			continue;
		count = ClipPlane( pOut, pIn, count, plane );
		if ( count < 3 )
			return 0;
		V_swap( pIn, pOut );
	}
	if ( pIn != points )
	{
		for ( int i = 0; i < count; ++i )
			points[i] = pIn[i];
	}
	return count;
}

bool ProjectTriangle( const CDecalBasis &basis, const CStudioFlexVertex ( &triangle )[3], CDecalPolygon &out )
{
	bool nearSurface = !basis.m_NoPokethru;
	for ( int i = 0; i < 3; ++i )
	{
		if ( DotProduct( triangle[i].m_Normal, basis.m_Normal ) < 0.1f )
			return false;
		const Vector offset = triangle[i].m_Position - basis.m_Origin;
		if ( !nearSurface )
			nearSurface = fabsf( DotProduct( offset, basis.m_Normal ) ) < basis.m_Radius;
		out.m_Point[i].m_UV.Init( 0.5f + DotProduct( offset, basis.m_U ), 0.5f + DotProduct( offset, basis.m_V ) );
		out.m_Point[i].m_Bary.Init( i == 1 ? 1.0f : 0.0f, i == 2 ? 1.0f : 0.0f );
	}
	if ( !nearSurface )
		return false;
	out.m_Count = static_cast<unsigned char>( ClipToRect( out.m_Point ) );
	return out.m_Count != 0;
}

bool FlexedStrip( const CPreparedStrip &strip )
{
	return ( strip.m_Flags & ( MESHGROUP_IS_FLEXED | MESHGROUP_IS_DELTA_FLEXED ) ) != 0;
}

bool DecalReceiver( const CPreparedList &list, IMaterial &material )
{
	return !material.GetMaterialVarFlag( MATERIAL_VAR_SUPPRESS_DECALS ) &&
	    ( !( list.m_pModel->m_Flags & STUDIOHDR_FLAGS_TRANSLUCENT_TWOPASS ) || !material.IsTranslucent() );
}

bool UsesPalette( const CStudioPacket &draw, const CPreparedStrip &strip, IMaterial &material )
{
	const auto &config = draw.m_State.m_Config;
	return ( strip.m_Flags & MESHGROUP_IS_HWSKINNED ) && !config.bSoftwareSkin && !config.bSoftwareLighting &&
	    !config.bDrawNormals && !config.bDrawTangentFrame && !material.NeedsSoftwareSkinning() &&
	    ( !material.IsVertexLit() || !material.NeedsSoftwareLighting() );
}

void Skin( const matrix3x4_t *pPose, const unsigned char *pBones, const float *pWeights, int count, bool tangent,
    CStudioFlexVertex &vertex )
{
	const matrix3x4_t *pMatrix = pPose + pBones[0];
	matrix3x4_t blended;
	if ( count > 1 )
	{
		const float *pFirst = pMatrix->Base(), *pSecond = pPose[pBones[1]].Base();
		for ( int i = 0; i < 12; ++i )
			blended.Base()[i] = pWeights[0] * pFirst[i] + pWeights[1] * pSecond[i];
		if ( count == 3 )
		{
			const float *pThird = pPose[pBones[2]].Base();
			for ( int i = 0; i < 12; ++i )
				blended.Base()[i] += pWeights[2] * pThird[i];
		}
		pMatrix = &blended;
	}
	Vector transformed;
	VectorTransform( vertex.m_Position, *pMatrix, transformed );
	vertex.m_Position = transformed;
	VectorRotate( vertex.m_Normal, *pMatrix, transformed );
	vertex.m_Normal = transformed;
	if ( tangent )
	{
		VectorRotate( vertex.m_Tangent.AsVector3D(), *pMatrix, transformed );
		vertex.m_Tangent.AsVector3D() = transformed;
	}
}

class CDecalVertexCache
{
public:
	CDecalVertexCache( const CStudioPacket &draw, const CStudioScratch &scratch, bool tangent )
	    : m_Model( *draw.m_List.m_pModel ),
	      m_Scratch( scratch ),
	      m_Tangent( tangent )
	{
	}

	void SetStrip( const CPreparedStrip &strip, bool palette, bool flex )
	{
		if ( m_pStrip == &strip )
			return;
		m_pStrip = &strip;
		m_pMesh = &m_Model.m_Meshes[strip.m_Mesh];
		m_Palette = palette;
		m_Flex = flex;
		memset( m_Tags, 0xff, sizeof( m_Tags ) );
	}

	const CStudioFlexVertex &Get( int vertex )
	{
		const int slot = vertex & ( kCacheSize - 1 );
		CStudioFlexVertex &out = m_Vertices[slot];
		if ( m_Tags[slot] == vertex )
			return out;
		m_Tags[slot] = vertex;
		const CPreparedStrip &strip = *m_pStrip;
		const int remap = strip.m_VertexRemap.m_First + vertex;
		const int sourceIndex = m_Model.m_VertexRemap[remap];
		const auto &source = m_Model.m_Vertices[m_pMesh->m_Vertices.m_First + sourceIndex];
		const auto *pFlex = m_Flex ? FindFlexVertex( m_Scratch, *m_pMesh, sourceIndex ) : nullptr;
		out.m_Position = pFlex ? pFlex->m_Position.AsVector3D() : source.m_Position;
		out.m_Normal = pFlex ? pFlex->m_Normal.AsVector3D() : source.m_Normal;
		if ( m_Tangent )
			out.m_Tangent = pFlex ? pFlex->m_Tangent : source.m_Tangent;
		const matrix3x4_t *pPose = m_Scratch.m_Pose.Base();
		if ( !m_Palette )
		{
			const unsigned char root = 0;
			Skin( pPose, source.m_BoneCount ? source.m_Bones : &root, source.m_BoneWeights, source.m_BoneCount,
			    m_Tangent, out );
		}
		else if ( strip.m_BoneWeights == 0 )
		{
			const unsigned char bone = strip.m_Palette.m_Count ? m_Model.m_Palettes[strip.m_Palette.m_First] : 0;
			Skin( pPose, &bone, nullptr, 1, m_Tangent, out );
		}
		else
		{
			const auto &skin = m_Model.m_SkinVertices[remap];
			const unsigned char *pPalette = m_Model.m_Palettes.Base() + strip.m_Palette.m_First;
			unsigned char bones[3]{};
			int count = 1;
			for ( int i = 0; i < 3; ++i )
			{
				if ( skin.m_Weights[i] > 0.0f )
				{
					bones[i] = pPalette[skin.m_Slots[i]];
					count = i + 1;
				}
			}
			Skin( pPose, bones, skin.m_Weights, count, m_Tangent, out );
		}
		return out;
	}

private:
	static constexpr int kCacheSize = 32;
	const CPreparedModel &m_Model;
	const CStudioScratch &m_Scratch;
	const CPreparedStrip *m_pStrip = nullptr;
	const CPreparedMesh *m_pMesh;
	CStudioFlexVertex m_Vertices[kCacheSize];
	int m_Tags[kCacheSize];
	bool m_Palette, m_Flex, m_Tangent;
};

void ProjectLod( const CStudioPacket &draw, CStudioScratch &scratch, const CDecalBasis &basis, CDecalLod &out )
{
	const auto &model = *draw.m_List.m_pModel;
	BuildPose( model, draw.m_List.m_Lod, draw.m_pBones, scratch.m_Pose.Base() );
	BeginFaceDraw( draw, scratch );
	CDecalVertexCache samples( draw, scratch, false );
	for ( int body = 0; body < model.m_BodyParts.Count(); ++body )
	{
		EvaluateFace( draw, draw.m_List.Submodel( body ), scratch );
		const auto range = draw.m_List.Strips( body );
		for ( int i = range.m_First; i < range.m_First + range.m_Count; ++i )
		{
			const auto &strip = model.m_Strips[i];
			IMaterial &material = *draw.m_List.Material( strip.m_MaterialSlot );
			if ( !DecalReceiver( draw.m_List, material ) )
				continue;
			const bool flex = FlexedStrip( strip );
			if ( flex )
				FlexMesh( draw, strip.m_Mesh, scratch );
			samples.SetStrip( strip, UsesPalette( draw, strip, material ), flex && scratch.m_FlexedMesh == strip.m_Mesh );
			const auto &tris = strip.m_SourceIndices;
			const auto *pIndices = model.m_SourceIndices.Base() + tris.m_First;
			for ( int j = 0; j < tris.m_Count; j += 3 )
			{
				CDecalPolygon polygon;
				polygon.m_Strip = i;
				CStudioFlexVertex triangle[3];
				for ( int k = 0; k < 3; ++k )
				{
					polygon.m_Vertex[k] = pIndices[j + k];
					const auto &v = samples.Get( pIndices[j + k] );
					triangle[k].m_Position = v.m_Position;
					triangle[k].m_Normal = v.m_Normal;
				}
				if ( !ProjectTriangle( basis, triangle, polygon ) )
					continue;
				if ( out.m_Indices + 3 * ( polygon.m_Count - 2 ) > kMaxIndices )
					return;
				Append( out, polygon );
			}
		}
	}
}

struct CDecalCursor
{
	int m_Hit, m_Stop, m_Lod;
	int m_Page = 0, m_Polygon = 0;

	void StartHit()
	{
		while ( m_Hit != m_Stop )
		{
			m_Page = s_Hits[m_Hit].m_Lods[m_Lod].m_Head;
			if ( m_Page )
				return;
			m_Hit = s_Hits[m_Hit].m_NextOnModel;
		}
	}

	void Advance()
	{
		const auto &page = s_Pages[m_Page];
		if ( ++m_Polygon == page.m_Count )
		{
			m_Page = page.m_Next;
			m_Polygon = 0;
			if ( !m_Page )
			{
				m_Hit = s_Hits[m_Hit].m_NextOnModel;
				StartHit();
			}
		}
	}

	const CDecalPolygon &Get() const { return s_Pages[m_Page].m_Polygons[m_Polygon]; }
};

void WritePolygon( CMeshBuilder &builder, CDecalVertexCache &cache, const CDecalPolygon &polygon, int &first,
    VertexFormat_t format, float offset, unsigned char alpha )
{
	const bool tangent = UserDataSize( format ) == 4;
	CStudioFlexVertex corners[3];
	for ( int i = 0; i < 3; ++i )
	{
		const auto &sample = cache.Get( polygon.m_Vertex[i] );
		corners[i].m_Position = sample.m_Position;
		corners[i].m_Normal = sample.m_Normal;
		if ( tangent )
			corners[i].m_Tangent = sample.m_Tangent;
	}
	for ( int i = 0; i < polygon.m_Count; ++i )
	{
		const auto &point = polygon.m_Point[i];
		const float b = point.m_Bary.x, c = point.m_Bary.y, a = 1.0f - b - c;
		Vector normal = a * corners[0].m_Normal + b * corners[1].m_Normal + c * corners[2].m_Normal;
		VectorNormalize( normal );
		const Vector position =
		    a * corners[0].m_Position + b * corners[1].m_Position + c * corners[2].m_Position + offset * normal;
		builder.Position3fv( position.Base() );
		builder.Normal3fv( normal.Base() );
		builder.Color4ub( 255, 255, 255, alpha );
		builder.TexCoord2fv( 0, point.m_UV.Base() );
		if ( TexCoordSize( 2, format ) == 3 )
			builder.TexCoord3f( 2, 0.0f, 0.0f, 0.0f ); // No hardware morph vertex address.
		if ( tangent )
		{
			const auto &x = corners[0].m_Tangent, &y = corners[1].m_Tangent, &z = corners[2].m_Tangent;
			Vector direction = a * x.AsVector3D() + b * y.AsVector3D() + c * z.AsVector3D();
			VectorNormalize( direction );
			const Vector4D value( direction.x, direction.y, direction.z, a * x.w + b * y.w + c * z.w < 0 ? -1.f : 1.f );
			builder.UserData( value.Base() );
		}
		builder.AdvanceVertex();
	}
	for ( int i = 1; i + 1 < polygon.m_Count; ++i )
	{
		builder.FastIndex( static_cast<unsigned short>( first ) );
		builder.FastIndex( static_cast<unsigned short>( first + i ) );
		builder.FastIndex( static_cast<unsigned short>( first + i + 1 ) );
	}
	first += polygon.m_Count;
}

int ActiveBodyPart( const CPreparedList &list, int stripIndex )
{
	for ( int body = 0; body < list.m_pModel->m_BodyParts.Count(); ++body )
	{
		const auto range = list.Strips( body );
		if ( stripIndex >= range.m_First && stripIndex < range.m_First + range.m_Count )
			return body;
	}
	return -1;
}

void DrawSpan( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch, int firstHit, int stop,
    IMaterial &material, float fade )
{
	const auto &model = *draw.m_List.m_pModel;
	const VertexFormat_t format =
	    material.GetVertexFormat() & ~( VERTEX_FORMAT_COMPRESSED | VERTEX_BONEWEIGHT( 7 ) | VERTEX_BONE_INDEX );
	const int maxVertices = ctx.GetMaxVerticesToRender( &material );
	const int maxIndices = ctx.GetMaxIndicesToRender();
	const bool vertexFade = material.GetMaterialVarFlag( MATERIAL_VAR_VERTEXALPHA );
	const unsigned char alpha = vertexFade ? static_cast<unsigned char>( fade * 255.0f + 0.5f ) : 255;
	const bool modulate = !vertexFade && fade < 1.0f;
	const float previousAlpha = modulate ? material.GetAlphaModulation() : 1.0f;
	if ( modulate )
		material.AlphaModulate( previousAlpha * fade );
	CDecalVertexCache cache( draw, scratch, UserDataSize( format ) == 4 );
	CDecalCursor cursor{ firstHit, stop, draw.m_List.m_Lod };
	cursor.StartHit();
	while ( cursor.m_Page )
	{
		const CDecalCursor begin = cursor;
		int vertices = 0, indices = 0;
		while ( cursor.m_Page )
		{
			const auto &polygon = cursor.Get();
			const int verts = polygon.m_Count, inds = ( verts - 2 ) * 3;
			if ( vertices + verts > maxVertices || indices + inds > maxIndices )
				break;
			vertices += verts;
			indices += inds;
			cursor.Advance();
		}
		Assert( vertices > 0 );
		if ( !vertices )
			break;

		ctx.Bind( &material );
		IMesh *pMesh = ctx.GetDynamicMeshEx( format, false, nullptr, nullptr, &material );
		CMeshBuilder builder;
		builder.Begin( pMesh, MATERIAL_TRIANGLES, vertices, indices );
		int first = 0, previousStrip = -1, body = -1;
		const float offset = model.m_InverseBinds.Count() > 1 ? 0.1f : 0.0f;
		for ( CDecalCursor it = begin; it.m_Page != cursor.m_Page || it.m_Polygon != cursor.m_Polygon; it.Advance() )
		{
			const auto &polygon = it.Get();
			if ( polygon.m_Strip != previousStrip )
			{
				previousStrip = polygon.m_Strip;
				body = ActiveBodyPart( draw.m_List, polygon.m_Strip );
				if ( body < 0 )
					continue;
				const auto &strip = model.m_Strips[polygon.m_Strip];
				IMaterial &receiver = *draw.m_List.Material( strip.m_MaterialSlot );
				if ( !DecalReceiver( draw.m_List, receiver ) )
				{
					body = -1;
					continue;
				}
				const bool flex = FlexedStrip( strip );
				if ( flex )
				{
					EvaluateFace( draw, draw.m_List.Submodel( body ), scratch );
					FlexMesh( draw, strip.m_Mesh, scratch );
				}
				cache.SetStrip( strip, UsesPalette( draw, strip, receiver ), flex && scratch.m_FlexedMesh == strip.m_Mesh );
			}
			if ( body >= 0 )
				WritePolygon( builder, cache, polygon, first, format, offset, alpha );
		}
		builder.End();
		if ( first )
			pMesh->Draw();
		else
			pMesh->MarkAsDrawn();
	}
	if ( modulate )
		material.AlphaModulate( previousAlpha );
}
} // namespace

CStudioDecalList *CreateDecalStorage( const CPreparedModel & )
{
	return new CStudioDecalList;
}

void DestroyDecalStorage( CStudioDecalList *pList )
{
	while ( pList->m_Head )
		Retire( pList->m_Head );
	delete pList;
}

void ProjectDecal( IMatRenderContext &, const CStudioPacket &draw, CStudioScratch &scratch )
{
	const int budget = clamp( draw.m_State.m_Config.maxDecalsPerModel, 0, kMaxHits );
	const auto &project = *draw.m_pProjection;
	auto &list = *draw.m_pDecals->m_pList;
	const auto &model = *draw.m_List.m_pModel;
	CDecalBasis basis;
	if ( !budget || !basis.Init( project ) )
		return;

	CDecalHit hit{};
	hit.m_pMaterial = project.m_pMaterial;
	const int endLod =
	    project.m_MaxLOD == ADDDECAL_TO_ALL_LODS ? model.m_Lods.Count() : Min( project.m_MaxLOD, model.m_Lods.Count() );
	bool newDecal = false;
	CStudioPacket lodDraw = draw;
	// The public AddDecal slot supplies bone matrices only, not current animation-controller weights.
	if ( !lodDraw.m_FlexCount )
		lodDraw.m_Flags |= STUDIORENDER_DRAW_NO_FLEXES;
	for ( int lod = model.m_Hardware.m_RootLOD; lod < endLod; ++lod )
	{
		lodDraw.m_List.m_Lod = lod;
		ProjectLod( lodDraw, scratch, basis, hit.m_Lods[lod] );
		newDecal |= hit.m_Lods[lod].m_Head != 0;
	}
	if ( !newDecal )
		return;

	static unsigned durationToken, timeToken;
	if ( auto *pDuration = hit.m_pMaterial->FindVarFast( "$decalFadeDuration", &durationToken ) )
	{
		hit.m_FadeDuration = Max( 0.0f, pDuration->GetFloatValue() );
		if ( hit.m_FadeDuration > 0.0f )
		{
			const auto *pDelay = hit.m_pMaterial->FindVarFast( "$decalFadeTime", &timeToken );
			hit.m_FadeStart = Plat_FloatTime() + ( pDelay ? pDelay->GetFloatValue() : 0.0f );
		}
	}
	const int totalBudget = Min( kMaxHits, budget + budget / 2 );
	while ( s_HitCount >= totalBudget )
		Retire( s_FirstHit );
	while ( list.m_Count >= budget || ExceedsMaterialBudget( list, hit ) )
		Retire( list.m_Head );
	Publish( hit, list );
}

void DrawDecals( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch )
{
	if ( !draw.m_pDecals || draw.m_pDecals->m_pModel != draw.m_List.m_pModel || draw.m_State.m_pForcedMaterial ||
	    draw.m_State.m_OverrideType != OVERRIDE_NORMAL ||
	    ( draw.m_Flags & ( STUDIORENDER_SHADOWDEPTHTEXTURE | STUDIORENDER_SSAODEPTHTEXTURE ) ) ||
	    ( draw.m_Flags & STUDIORENDER_DRAW_GROUP_MASK ) == STUDIORENDER_DRAW_TRANSLUCENT_ONLY )
	{
		return;
	}
	const auto &list = *draw.m_pDecals->m_pList;
	if ( !list.m_Head )
		return;

	if ( draw.m_StaticLighting && draw.m_pDecalLighting )
	{
		CStudioState decalState = draw.m_State;
		const auto &lighting = *draw.m_pDecalLighting;
		for ( int i = 0; i < kAmbientFaces; ++i )
			decalState.m_AmbientCube[i].AsVector3D() = lighting.m_AmbientCube[i];
		decalState.m_LocalLightCount = lighting.m_LocalLightCount;
		for ( int i = 0; i < lighting.m_LocalLightCount; ++i )
			decalState.m_LocalLights[i] = lighting.m_LocalLights[i];
		ApplyStudioLighting( ctx, decalState );
	}
	ctx.MatrixMode( MATERIAL_MODEL );
	ctx.PushMatrix();
	ctx.LoadIdentity();
	ctx.SetNumBoneWeights( 0 );
	IMaterial *pWireframe = draw.m_State.m_Config.bWireframeDecals ? DecalWireframeMaterial() : nullptr;
	double now = 0.0;
	for ( int index = list.m_Head; index; )
	{
		const auto &hit = s_Hits[index];
		int next = hit.m_NextOnModel;
		float fade = 1.0f;
		if ( hit.m_FadeDuration > 0.0f )
		{
			if ( now == 0.0 )
				now = Plat_FloatTime();
			fade = clamp( 1.0f - static_cast<float>( now - hit.m_FadeStart ) / hit.m_FadeDuration, 0.0f, 1.0f );
			if ( fade == 0.0f )
			{
				Retire( index );
				index = next;
				continue;
			}
		}
		if ( !hit.m_Lods[draw.m_List.m_Lod].m_Head )
		{
			index = next;
			continue;
		}
		IMaterial *pMaterial = pWireframe ? pWireframe : hit.m_pMaterial;
		if ( fade == 1.0f )
		{
			while ( next && ( pWireframe || s_Hits[next].m_pMaterial == pMaterial ) && !s_Hits[next].m_FadeDuration )
				next = s_Hits[next].m_NextOnModel;
		}
		DrawSpan( ctx, draw, scratch, index, next, *pMaterial, fade );
		index = next;
	}
	ctx.PopMatrix();
	scratch.m_LoadedSoftwarePose = false;
	scratch.m_LoadedBoneWeights = -1;
	scratch.m_LoadedPaletteFirst = scratch.m_LoadedPaletteCount = -1;
	scratch.m_LoadedRigidBone = -1;
	if ( draw.m_StaticLighting && draw.m_pDecalLighting )
		ApplyStudioLighting( ctx, draw.m_State );
}
} // namespace studio
