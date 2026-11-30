// Connect context geometry to the device and stage producer mesh builds.
#include "context_internal.h"
#include "mod_queue.h"

namespace materialsystem_mod
{
namespace
{
// Scoped screen geometry uses the supplied viewport but bypasses the view and projection matrices.
class CScreenMatrices
{
public:
	explicit CScreenMatrices( CMatRenderContext &context )
	    : m_Context( context ), m_Mode( ContextAccess::Logical( context ).m_MatrixMode )
	{
		m_Context.MatrixMode( MATERIAL_VIEW );
		m_Context.PushMatrix();
		m_Context.LoadIdentity();
		m_Context.MatrixMode( MATERIAL_PROJECTION );
		m_Context.PushMatrix();
		m_Context.LoadIdentity();
	}

	~CScreenMatrices()
	{
		m_Context.MatrixMode( MATERIAL_PROJECTION );
		m_Context.PopMatrix();
		m_Context.MatrixMode( MATERIAL_VIEW );
		m_Context.PopMatrix();
		m_Context.MatrixMode( m_Mode );
	}

private:
	CMatRenderContext &m_Context;
	MaterialMatrixMode_t m_Mode;
};

void EmitScreenVertex( CMeshBuilder &builder, float x, float y, float u, float v )
{
	builder.Position3f( x, y, 0.0f );
	builder.Normal3f( 0.0f, 0.0f, 1.0f );
	builder.TangentS3f( 0.0f, 1.0f, 0.0f );
	builder.TangentT3f( 1.0f, 0.0f, 0.0f );
	builder.TexCoord2f( 0, u, v );
	builder.Color4ub( 255, 255, 255, 255 );
	builder.AdvanceVertex();
}
} // namespace

int DynamicMeshSkinWeights( int boneCount )
{
	// The final weight of a multi-bone vertex is implicit.
	return boneCount > 1 ? boneCount - 1 : boneCount;
}

VertexFormat_t DynamicMeshFormat( IMaterial *material, VertexFormat_t requested, int skinWeights,
                                   const IMesh *vertexOverride )
{
	if ( vertexOverride )
		return vertexOverride->GetVertexFormat();
	VertexFormat_t format = requested;
	if ( !format && material )
		format = material->GetVertexFormat() & ~VertexFormat_t( VERTEX_FORMAT_COMPRESSED );
	skinWeights = Max( skinWeights, NumBoneWeights( format ) );
	format &= ~VERTEX_BONE_WEIGHT_MASK;
	if ( skinWeights > 0 )
		format |= VERTEX_BONEWEIGHT( 2 ) | VERTEX_BONE_INDEX;
	if ( !VertexStride( format ) )
		format |= VERTEX_POSITION;
	return format;
}

int VertexStride( VertexFormat_t format )
{
	return g_pShaderAPI->VertexFormatSize( format );
}

int IndexStride( MaterialIndexFormat_t format )
{
	switch ( format )
	{
	case MATERIAL_INDEX_FORMAT_16BIT: return 2;
	case MATERIAL_INDEX_FORMAT_32BIT: return 4;
	default: return 0;
	}
}

bool DescribeVertices( VertexFormat_t format, void *bytes, int firstVertex, VertexDesc_t &desc )
{
	MeshDesc_t layout{};
	g_pShaderAPI->ComputeVertexDescription( static_cast<unsigned char *>( bytes ), format, layout );
	desc = layout;
	desc.m_nFirstVertex = firstVertex;
	desc.m_nOffset = static_cast<unsigned int>( firstVertex ) * desc.m_ActualVertexSize;
	return desc.m_ActualVertexSize != 0;
}

void DescribeIndices( MaterialIndexFormat_t format, void *bytes, int firstIndex, IndexDesc_t &desc )
{
	alignas( uint32 ) static thread_local unsigned short s_Discard[2];
	const auto stride = static_cast<unsigned int>( IndexStride( format ) );
	desc.m_pIndices = bytes ? static_cast<unsigned short *>( bytes ) : s_Discard;
	desc.m_nFirstIndex = static_cast<unsigned int>( firstIndex );
	desc.m_nOffset = desc.m_nFirstIndex * stride;
	desc.m_nIndexSize = static_cast<unsigned char>( stride / sizeof( unsigned short ) );
}

unsigned char *LockedVertexBytes( const VertexDesc_t &desc )
{
	// First live field in the backend's interleaved stream. Absent fields point at discard storage.
	const void *base = nullptr;
	if ( desc.m_VertexSize_Position )
		base = desc.m_pPosition;
	else if ( desc.m_VertexSize_BoneWeight )
		base = desc.m_pBoneWeight;
	else if ( desc.m_VertexSize_BoneMatrixIndex )
		base = desc.m_pBoneMatrixIndex;
	else if ( desc.m_VertexSize_Normal )
		base = desc.m_pNormal;
	else if ( desc.m_VertexSize_Color )
		base = desc.m_pColor;
	else if ( desc.m_VertexSize_Specular )
		base = desc.m_pSpecular;
	else
	{
		for ( int stage = 0; stage < VERTEX_MAX_TEXTURE_COORDINATES; ++stage )
		{
			if ( desc.m_VertexSize_TexCoord[stage] )
				return reinterpret_cast<unsigned char *>( desc.m_pTexCoord[stage] );
		}
		if ( desc.m_VertexSize_TangentS )
			base = desc.m_pTangentS;
		else if ( desc.m_VertexSize_TangentT )
			base = desc.m_pTangentT;
		else if ( desc.m_VertexSize_UserData )
			base = desc.m_pUserData;
	}
	return static_cast<unsigned char *>( const_cast<void *>( base ) );
}

namespace
{
template <typename Index>
void RebaseIndices( Index *destination, const Index *source, int count, int delta )
{
	for ( int i = 0; i < count; ++i )
	{
		const int64 rebased = static_cast<int64>( source[i] ) + delta;
		Assert( static_cast<int64>( static_cast<Index>( rebased ) ) == rebased );
		destination[i] = static_cast<Index>( rebased );
	}
}
} // namespace

void CopyLockedIndices( const IndexDesc_t &destination, const void *source, MaterialIndexFormat_t format,
                        int count, int vertexDelta )
{
	if ( !count )
		return;
	const int stride = IndexStride( format );
	Assert( stride && stride == destination.m_nIndexSize * static_cast<int>( sizeof( unsigned short ) ) );
	if ( !vertexDelta )
		memcpy( destination.m_pIndices, source, static_cast<size_t>( count ) * stride );
	else if ( format == MATERIAL_INDEX_FORMAT_32BIT )
		RebaseIndices( reinterpret_cast<uint32 *>( destination.m_pIndices ), static_cast<const uint32 *>( source ),
		               count, vertexDelta );
	else
		RebaseIndices( destination.m_pIndices, static_cast<const unsigned short *>( source ), count, vertexDelta );
}

IMesh *CMatRenderContext::CreateStaticMesh( VertexFormat_t format, const char *group, IMaterial *material )
{
	return g_pShaderDevice->CreateStaticMesh( format, group, material );
}

void CMatRenderContext::DestroyStaticMesh( IMesh *mesh )
{
	Flush();
	g_pShaderDevice->DestroyStaticMesh( mesh );
}

IMesh *CMatRenderContext::GetDynamicMesh( bool buffered, IMesh *vertices, IMesh *indices, IMaterial *autoBind )
{
	return GetDynamicMeshEx( 0, buffered, vertices, indices, autoBind );
}

IMesh *CMatRenderContext::GetDynamicMeshEx( VertexFormat_t format, bool buffered, IMesh *vertices, IMesh *indices,
                                           IMaterial *autoBind )
{
	if ( autoBind )
		Bind( autoBind );
	IMesh *mesh = g_pShaderAPI->GetDynamicMeshEx( GetCurrentMaterial(), format,
	                                            DynamicMeshSkinWeights( GetCurrentNumBones() ),
	                                            buffered, vertices, indices );
	if ( mesh )
	{
		// A returned dynamic mesh starts a new build, even if the device recycled its storage.
		mesh->DisableFlexMesh();
		mesh->SetColorMesh( nullptr, 0 );
	}
	return mesh;
}

IVertexBuffer *CMatRenderContext::CreateStaticVertexBuffer( VertexFormat_t format, int count, const char *group )
{
	return g_pShaderDevice->CreateVertexBuffer( SHADER_BUFFER_TYPE_STATIC, format, count, group );
}

IIndexBuffer *CMatRenderContext::CreateStaticIndexBuffer( MaterialIndexFormat_t format, int count, const char *group )
{
	return g_pShaderDevice->CreateIndexBuffer( SHADER_BUFFER_TYPE_STATIC, format, count, group );
}

void CMatRenderContext::DestroyVertexBuffer( IVertexBuffer *buffer )
{
	Flush();
	ContextState &state = ContextAccess::Logical( *this );
	for ( int stream = 0; stream < kContextVertexStreams; ++stream )
	{
		if ( state.m_VertexBuffers[stream] == buffer )
			BindVertexBuffer( stream, nullptr, 0, 0, 0, 0 );
	}
	g_pShaderDevice->DestroyVertexBuffer( buffer );
}

void CMatRenderContext::DestroyIndexBuffer( IIndexBuffer *buffer )
{
	Flush();
	if ( ContextAccess::Logical( *this ).m_IndexBuffer == buffer )
		BindIndexBuffer( nullptr, 0 );
	g_pShaderDevice->DestroyIndexBuffer( buffer );
}

IVertexBuffer *CMatRenderContext::GetDynamicVertexBuffer( int stream, VertexFormat_t format, bool buffered )
{
	return g_pShaderDevice->GetDynamicVertexBuffer( stream, format, buffered );
}

IIndexBuffer *CMatRenderContext::GetDynamicIndexBuffer( MaterialIndexFormat_t format, bool buffered )
{
	return g_pShaderDevice->GetDynamicIndexBuffer( format, buffered );
}

void CMatRenderContext::BindVertexBuffer( int stream, IVertexBuffer *buffer, int offset, int firstVertex, int count,
                                         VertexFormat_t format, int repetitions )
{
	Assert( stream >= 0 && stream < kContextVertexStreams );
	ContextAccess::Logical( *this ).m_VertexBuffers[stream] =
	    offset >= 0 && firstVertex >= 0 && count > 0 && repetitions > 0 ? buffer : nullptr;
	g_pShaderAPI->BindVertexBuffer( stream, buffer, offset, firstVertex, count, format, repetitions );
}

void CMatRenderContext::BindIndexBuffer( IIndexBuffer *buffer, int offset )
{
	ContextAccess::Logical( *this ).m_IndexBuffer = offset >= 0 ? buffer : nullptr;
	g_pShaderAPI->BindIndexBuffer( buffer, offset );
}

void CMatRenderContext::Draw( MaterialPrimitiveType_t primitive, int firstIndex, int count )
{
	SyncImmediateMatrices();
	g_pShaderAPI->Draw( primitive, firstIndex, count );
}

void CMatRenderContext::GetMaxToRender( IMesh *mesh, bool untilFlush, int *vertices, int *indices )
{
	g_pShaderAPI->GetMaxToRender( mesh, untilFlush, vertices, indices );
}

int CMatRenderContext::GetMaxVerticesToRender( IMaterial *material )
{
	return g_pShaderAPI->GetMaxVerticesToRender( material );
}

int CMatRenderContext::GetMaxIndicesToRender()
{
	return g_pShaderAPI->GetMaxIndicesToRender();
}

IMesh *CMatRenderContext::GetFlexMesh()
{
	return g_pShaderAPI->GetFlexMesh();
}

void CMatRenderContext::BeginBatch( IMesh *indices )
{
	ContextState &state = ContextAccess::Logical( *this );
	Assert( indices && !state.m_BatchIndices );
	state.m_BatchIndices = indices;
}

void CMatRenderContext::BindBatch( IMesh *vertices, IMaterial *autoBind )
{
	ContextState &state = ContextAccess::Logical( *this );
	Assert( state.m_BatchIndices );
	state.m_BatchMesh = GetDynamicMesh( false, vertices, state.m_BatchIndices, autoBind );
	state.m_BatchMesh->SetPrimitiveType( MATERIAL_TRIANGLES );
}

void CMatRenderContext::DrawBatch( int firstIndex, int count )
{
	IMesh *mesh = ContextAccess::Logical( *this ).m_BatchMesh;
	Assert( mesh );
	mesh->Draw( firstIndex, count );
}

void CMatRenderContext::EndBatch()
{
	ContextState &state = ContextAccess::Logical( *this );
	state.m_BatchIndices = state.m_BatchMesh = nullptr;
}

namespace
{
void DrawScreenQuad( CMatRenderContext &context, IMaterial *material, bool resolved )
{
	int x, y, width, height;
	context.GetViewport( x, y, width, height );
	if ( width <= 0 || height <= 0 )
		return;
	CScreenMatrices matrices( context );
	if ( resolved )
		ContextAccess::BindResolved( context, material, nullptr );
	else
		context.Bind( material );
	IMesh *mesh = context.GetDynamicMesh();
	if ( !mesh )
		return;
	const float dx = 1.0f / width, dy = 1.0f / height;
	CMeshBuilder builder;
	builder.Begin( mesh, MATERIAL_TRIANGLES, 1 );
	EmitScreenVertex( builder, -1.0f - dx, 1.0f + dy, 0.0f, 0.0f );
	EmitScreenVertex( builder, -1.0f - dx, -3.0f + dy, 0.0f, 2.0f );
	EmitScreenVertex( builder, 3.0f - dx, 1.0f + dy, 2.0f, 0.0f );
	builder.End( false, true );
}

void DrawScreenRect( CMatRenderContext &context, IMaterial *material, int x, int y, int width, int height,
                     float u0, float v0, float u1, float v1, int textureWidth, int textureHeight,
                     void *proxy, int xDice, int yDice, bool resolved )
{
	int vx, vy, vw, vh;
	context.GetViewport( vx, vy, vw, vh );
	if ( width <= 0 || height <= 0 || vw <= 0 || vh <= 0 || textureWidth <= 0 || textureHeight <= 0 )
		return;

	const float xScale = 2.0f / vw, yScale = -2.0f / vh;
	const float left = ( static_cast<float>( x ) - 0.5f ) * xScale - 1.0f;
	const float top = ( static_cast<float>( y ) - 0.5f ) * yScale + 1.0f;
	// Texel arguments name the centers of the first and last pixels, not the quad edges.
	const float halfU = width > 1 ? 0.5f * ( u1 - u0 ) / ( width - 1 ) : 0.0f;
	const float halfV = height > 1 ? 0.5f * ( v1 - v0 ) / ( height - 1 ) : 0.0f;
	const float u = ( u0 + 0.5f - halfU ) / textureWidth;
	const float v = ( v0 + 0.5f - halfV ) / textureHeight;
	xDice = Max( 1, xDice );
	yDice = Max( 1, yDice );
	const float dx = width * xScale / xDice, dy = height * yScale / yDice;
	const float du = ( u1 - u0 + 2.0f * halfU ) / textureWidth / xDice;
	const float dv = ( v1 - v0 + 2.0f * halfV ) / textureHeight / yDice;

	CScreenMatrices matrices( context );
	if ( resolved )
		ContextAccess::BindResolved( context, material, nullptr );
	else
		context.Bind( material, proxy );
	IMesh *mesh = context.GetDynamicMesh();
	if ( !mesh )
		return;
	CMeshBuilder builder;
	builder.Begin( mesh, MATERIAL_QUADS, xDice * yDice );
	for ( int column = 0; column < xDice; ++column )
	{
		const float x0 = left + column * dx, s0 = u + column * du;
		for ( int row = 0; row < yDice; ++row )
		{
			const float y0 = top + row * dy, t0 = v + row * dv;
			EmitScreenVertex( builder, x0, y0, s0, t0 );
			EmitScreenVertex( builder, x0 + dx, y0, s0 + du, t0 );
			EmitScreenVertex( builder, x0 + dx, y0 + dy, s0 + du, t0 + dv );
			EmitScreenVertex( builder, x0, y0 + dy, s0, t0 + dv );
		}
	}
	builder.End( false, true );
}
} // namespace

void CMatRenderContext::DrawScreenSpaceQuad( IMaterial *material )
{
	DrawScreenQuad( *this, material, false );
}

void CMatRenderContext::DrawScreenSpaceRectangle( IMaterial *material, int x, int y, int width, int height,
                                                  float u0, float v0, float u1, float v1, int textureWidth,
                                                  int textureHeight, void *proxy, int xDice, int yDice )
{
	DrawScreenRect( *this, material, x, y, width, height, u0, v0, u1, v1, textureWidth, textureHeight,
	                proxy, xDice, yDice, false );
}

void ContextAccess::DrawScreenQuadResolved( CMatRenderContext &context, IMaterial *material )
{
	DrawScreenQuad( context, material, true );
}

void ContextAccess::DrawScreenRectResolved( CMatRenderContext &context, const packet::DrawScreenRect &draw )
{
	const packet::Rect &rect = draw.destination;
	DrawScreenRect( context, draw.material, rect.x, rect.y, rect.w, rect.h, draw.srcX0, draw.srcY0,
	                draw.srcX1, draw.srcY1, draw.srcWidth, draw.srcHeight, nullptr, draw.xDice, draw.yDice, true );
}
} // namespace materialsystem_mod
