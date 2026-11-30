// Stage SDK mesh-builder writes in producer spans and lower stable build IDs to real DX12 CPU mesh views.
using shaderapidx12::IMatSysQueueGeometryDX12;

IMatSysQueueGeometryDX12 *s_Geometry = nullptr; // Set by the producer before submitting the first build.

void PrepareGeometry()
{
	if ( !s_Geometry )
	{
		s_Geometry = static_cast<IMatSysQueueGeometryDX12 *>(
		    HostFactory( shaderapidx12::kQueueGeometryVersion, nullptr ) );
		if ( !s_Geometry )
			Error( "MaterialSystem: missing DX12 queued geometry interface\n" );
	}
}

IMatSysQueueGeometryDX12 &Geometry()
{
	Assert( s_Geometry );
	return *s_Geometry;
}

struct BuildUpload
{
	packet::MeshUnlock mesh;
	packet::MeshRef vertexOverride, indexOverride;
};

IMesh *ResolveMesh( packet::MeshRef ref )
{
	return ref.build ? reinterpret_cast<IMesh *>( ref.build ) : ref.mesh;
}

struct StagedStream
{
	FrameSpan m_Written{};
	int m_Count = 0;
	unsigned char *m_Lock = nullptr;
	int m_First = 0, m_Reserved = 0;

	unsigned char *Lock( CFrameSlot &slot, int count, int stride, bool append )
	{
		m_First = append ? m_Count : 0;
		m_Reserved = count;
		const size_t prefix = static_cast<size_t>( m_First ) * stride;
		const size_t bytes = prefix + static_cast<size_t>( count ) * stride;
		m_Lock = static_cast<unsigned char *>( AllocateGeometry( slot, bytes, kPacketAlignment ) );
		if ( prefix )
			memcpy( m_Lock, m_Written.data, prefix );
		return m_Lock ? m_Lock + prefix : nullptr;
	}

	void Unlock( int count, int stride )
	{
		Assert( count >= 0 && count <= m_Reserved );
		m_Count = m_First + count;
		m_Written = { m_Lock, static_cast<size_t>( m_Count ) * stride };
		m_Lock = nullptr;
	}

	void *Modify( CFrameSlot &slot, bool readOnly, int first, int stride )
	{
		if ( !readOnly )
			m_Written = CopyFrameBytes( slot, m_Written.data, m_Written.size, kPacketAlignment );
		return m_Written.data ? static_cast<unsigned char *>( const_cast<void *>( m_Written.data ) ) +
		                            static_cast<size_t>( first ) * stride : nullptr;
	}

	bool Valid( int first, int count ) const
	{
		return first >= 0 && count >= 0 && first <= m_Count && count <= m_Count - first;
	}

	void Clear() { m_Written = {}; m_Count = 0; }
};

class CQueuedMesh final : public IMesh
{
public:
	CQueuedMesh( CFrameSlot &slot, VertexFormat_t format, MaterialIndexFormat_t indexFormat,
	             IMesh *vertices, IMesh *indices, packet::MeshRef vertexRef, packet::MeshRef indexRef )
	    : m_Slot( slot ), m_VertexOverride( vertices ), m_IndexOverride( indices ),
	      m_VertexRef( vertexRef ), m_IndexRef( indexRef ), m_Format( format ), m_IndexFormat( indexFormat ),
	      m_Stride( VertexStride( format ) )
	{
		auto &geometry = Geometry();
		void *storage = AllocateGeometry( slot, geometry.MeshSize(), geometry.MeshAlignment() );
		m_Native = geometry.Construct( storage, format );
		m_Slot.Retain( m_Native, []( void *p ) { Geometry().Destroy( static_cast<IMesh *>( p ) ); } );
		if ( vertices || indices )
			Upload();
	}

	packet::MeshRef Ref() const { return { nullptr, reinterpret_cast<MeshBuildId>( m_Native ) }; }
	int VertexCount() const override { return m_VertexOverride ? m_VertexOverride->VertexCount() : m_Vertices.m_Count; }
	int IndexCount() const override { return m_IndexOverride ? m_IndexOverride->IndexCount() : m_Indices.m_Count; }
	VertexFormat_t GetVertexFormat() const override { return m_Format; }
	MaterialIndexFormat_t IndexFormat() const override { return m_IndexFormat; }
	bool IsDynamic() const override { return true; }

	void SetPrimitiveType( MaterialPrimitiveType_t primitive ) override
	{
		m_Primitive = primitive;
		Emit( m_Slot, Tag::SetMeshPrimitive, packet::MeshPrimitive{ Ref(), primitive } );
	}

	void Draw( int first, int count ) override
	{
		if ( IsRenderOwner() )
			m_Native->Draw( first, count );
		else
			Emit( m_Slot, Tag::DrawMesh, packet::MeshDraw{ Ref(), first, count } );
	}

	void Draw( CPrimList *lists, int count ) override
	{
		if ( IsRenderOwner() )
			m_Native->Draw( lists, count );
		else if ( count > 0 )
			Emit( m_Slot, Tag::DrawMeshList, packet::MeshDrawList{ Ref(), CopyFrameBytes( m_Slot, lists,
			    count * sizeof( CPrimList ), alignof( CPrimList ) ) } );
	}

	void SetColorMesh( IMesh *stream, int offset ) override { Attach( Tag::SetColorMesh, stream, offset ); }
	void SetFlexMesh( IMesh *stream, int offset ) override { Attach( Tag::SetFlexMesh, stream, offset ); }
	void DisableFlexMesh() override { SetFlexMesh( nullptr, 0 ); }
	void MarkAsDrawn() override { Emit( m_Slot, Tag::MeshMarkDrawn, Ref() ); }
	unsigned ComputeMemoryUsed() override
	{
		return static_cast<unsigned>( Min( m_Vertices.m_Written.size + m_Indices.m_Written.size, size_t( UINT_MAX ) ) );
	}

	void BeginCastBuffer( VertexFormat_t format ) override
	{
		Assert( !m_VertexOverride );
		m_Format = format;
		m_Stride = VertexStride( format );
		m_Vertices.Clear();
		Upload();
	}

	void BeginCastBuffer( MaterialIndexFormat_t format ) override
	{
		Assert( !m_IndexOverride );
		m_IndexFormat = format;
		m_Indices.Clear();
		Upload();
	}

	void EndCastBuffer() override {} // Casting only changes the next lock's layout on DX12.
	int GetRoomRemaining() const override
	{
		return m_Format ? Max( 0, g_pShaderAPI->GetMaxVerticesToRender( nullptr ) - m_Vertices.m_Count )
		                : Max( 0, g_pShaderAPI->GetMaxIndicesToRender() - m_Indices.m_Count );
	}

	bool Lock( int vertices, bool append, VertexDesc_t &desc ) override
	{
		Assert( !m_VertexOverride && vertices >= 0 );
		return DescribeVertices( m_Format, m_Vertices.Lock( m_Slot, vertices, m_Stride, append ), m_Vertices.m_First,
		                         desc );
	}

	bool Lock( int indices, bool append, IndexDesc_t &desc ) override
	{
		Assert( !m_IndexOverride && indices >= 0 );
		const int stride = IndexStride( m_IndexFormat );
		DescribeIndices( m_IndexFormat, m_Indices.Lock( m_Slot, indices, stride, append ), m_Indices.m_First, desc );
		return stride != 0;
	}

	void Unlock( int vertices, VertexDesc_t & ) override
	{
		m_Vertices.Unlock( vertices, m_Stride );
		Upload();
	}

	void Unlock( int indices, IndexDesc_t & ) override
	{
		m_Indices.Unlock( indices, IndexStride( m_IndexFormat ) );
		Upload();
	}

	void LockMesh( int vertices, int indices, MeshDesc_t &desc ) override
	{
		if ( m_VertexOverride )
			DescribeVertices( 0, nullptr, 0, desc );
		else
			Lock( vertices, false, static_cast<VertexDesc_t &>( desc ) );
		m_WriteIndices = indices >= 0 && !m_IndexOverride && m_Primitive != MATERIAL_POINTS;
		if ( m_WriteIndices )
			Lock( indices, false, static_cast<IndexDesc_t &>( desc ) );
		else
			DescribeIndices( MATERIAL_INDEX_FORMAT_UNKNOWN, nullptr, 0, desc );
	}

	void UnlockMesh( int vertices, int indices, MeshDesc_t & ) override
	{
		if ( !m_VertexOverride )
			m_Vertices.Unlock( vertices, m_Stride );
		if ( m_WriteIndices )
			m_Indices.Unlock( indices, IndexStride( m_IndexFormat ) );
		Upload();
	}

	void ModifyBegin( int first, int vertices, int firstIndex, int indices, MeshDesc_t &desc ) override
	{
		ModifyBeginEx( false, first, vertices, firstIndex, indices, desc );
	}

	void ModifyBeginEx( bool readOnly, int first, int vertices, int firstIndex, int indices, MeshDesc_t &desc ) override
	{
		if ( !m_Vertices.Valid( first, vertices ) || ( indices >= 0 && !m_Indices.Valid( firstIndex, indices ) ) )
		{
			desc = {};
			return;
		}
		DescribeVertices( m_Format, m_Vertices.Modify( m_Slot, readOnly || !vertices, first, m_Stride ), first, desc );
		if ( indices >= 0 )
			ModifyBegin( readOnly, firstIndex, indices, static_cast<IndexDesc_t &>( desc ) );
		else
			DescribeIndices( MATERIAL_INDEX_FORMAT_UNKNOWN, nullptr, 0, desc );
		m_Modified |= !readOnly && vertices > 0;
	}

	void ModifyBegin( bool readOnly, int first, int count, IndexDesc_t &desc ) override
	{
		if ( !m_Indices.Valid( first, count ) )
		{
			desc = {};
			return;
		}
		const int stride = IndexStride( m_IndexFormat );
		DescribeIndices( m_IndexFormat, m_Indices.Modify( m_Slot, readOnly || !count, first, stride ), first, desc );
		m_Modified |= !readOnly && count > 0;
	}

	void ModifyEnd( MeshDesc_t &desc ) override { ModifyEnd( static_cast<IndexDesc_t &>( desc ) ); }
	void ModifyEnd( IndexDesc_t & ) override
	{
		if ( m_Modified )
			Upload();
		m_Modified = false;
	}

	void CopyToMeshBuilder( int first, int vertices, int firstIndex, int indices, int offset,
	                        CMeshBuilder &builder ) override
	{
		if ( m_VertexOverride || m_IndexOverride )
		{
			CImmediateAccess access;
			m_Native->CopyToMeshBuilder( first, vertices, firstIndex, indices, offset, builder );
			return;
		}
		Assert( m_Vertices.Valid( first, vertices ) && m_Indices.Valid( firstIndex, indices ) );
		if ( vertices )
		{
			Assert( builder.VertexSize() == m_Stride );
			const auto *bytes = static_cast<const unsigned char *>( m_Vertices.m_Written.data );
			memcpy( const_cast<float *>( builder.Position() ), bytes + static_cast<size_t>( first ) * m_Stride,
			        static_cast<size_t>( vertices ) * m_Stride );
			builder.AdvanceVertices( vertices );
		}
		for ( int i = 0; i < indices; ++i )
		{
			const int from = firstIndex + i;
			const auto index = m_IndexFormat == MATERIAL_INDEX_FORMAT_32BIT
			    ? static_cast<const uint32 *>( m_Indices.m_Written.data )[from]
			    : static_cast<const uint16 *>( m_Indices.m_Written.data )[from];
			const int64 adjusted = static_cast<int64>( index ) + offset;
			Assert( adjusted >= 0 && adjusted <= UINT16_MAX );
			builder.Index( static_cast<unsigned short>( adjusted ) );
			builder.AdvanceIndex();
		}
	}

	void Spew( int count, const VertexDesc_t &desc ) override
	{
		Msg( "Queued mesh: %d vertices at byte offset %u\n", count, desc.m_nOffset );
	}
	void Spew( int count, const IndexDesc_t &desc ) override
	{
		Msg( "Queued mesh: %d indices at byte offset %u\n", count, desc.m_nOffset );
	}
	void Spew( int vertices, int indices, const MeshDesc_t &desc ) override
	{
		Spew( vertices, static_cast<const VertexDesc_t &>( desc ) );
		Spew( indices, static_cast<const IndexDesc_t &>( desc ) );
	}
	void ValidateData( int count, const VertexDesc_t &desc ) override
	{
		Assert( count >= 0 && ( count == 0 || desc.m_ActualVertexSize == m_Stride ) );
		(void)count;
		(void)desc;
	}
	void ValidateData( int count, const IndexDesc_t &desc ) override
	{
		Assert( count >= 0 && ( count == 0 || desc.m_nIndexSize * 2 == IndexStride( m_IndexFormat ) ) );
		(void)count;
		(void)desc;
	}
	void ValidateData( int vertices, int indices, const MeshDesc_t &desc ) override
	{
		ValidateData( vertices, static_cast<const VertexDesc_t &>( desc ) );
		ValidateData( Max( 0, indices ), static_cast<const IndexDesc_t &>( desc ) );
	}

private:
	void Upload()
	{
		Emit( m_Slot, Tag::MeshUnlock, BuildUpload{
		    { Ref().build, m_Format, m_Primitive, m_IndexFormat, m_VertexRef.mesh, m_IndexRef.mesh,
		      m_Vertices.m_Count, m_Indices.m_Count, 0, 0, m_Stride, m_Vertices.m_Written, m_Indices.m_Written },
		    m_VertexRef, m_IndexRef } );
	}

	void Attach( Tag tag, IMesh *stream, int offset );

	CFrameSlot &m_Slot;
	IMesh *m_Native;
	IMesh *m_VertexOverride, *m_IndexOverride;
	packet::MeshRef m_VertexRef, m_IndexRef;
	VertexFormat_t m_Format;
	MaterialIndexFormat_t m_IndexFormat;
	MaterialPrimitiveType_t m_Primitive = MATERIAL_TRIANGLES;
	int m_Stride;
	StagedStream m_Vertices, m_Indices;
	bool m_WriteIndices = false, m_Modified = false;
};

packet::MeshRef MeshReference( CFrameSlot &slot, IMesh *mesh )
{
	return slot.m_Meshes.Contains( mesh, 1 ) ? static_cast<CQueuedMesh *>( mesh )->Ref()
	                                        : packet::MeshRef{ mesh, 0 };
}

void CQueuedMesh::Attach( Tag tag, IMesh *stream, int offset )
{
	Emit( m_Slot, tag, packet::MeshAttachment{ Ref(), MeshReference( m_Slot, stream ), offset } );
}

IMesh *NewMesh( CFrameSlot &slot, VertexFormat_t format, MaterialIndexFormat_t indexFormat,
                IMesh *vertices = nullptr, IMesh *indices = nullptr )
{
	PrepareGeometry();
	void *storage = slot.m_Meshes.Allocate( sizeof( CQueuedMesh ), alignof( CQueuedMesh ) );
	return new ( storage ) CQueuedMesh( slot, format, indexFormat, vertices, indices, MeshReference( slot, vertices ),
	                                    MeshReference( slot, indices ) );
}

IMesh *CQueuedContext::CreateStaticMesh( VertexFormat_t format, const char *group, IMaterial *material )
{
	return CImmediateAccess()->CreateStaticMesh( format, group, material );
}

void CQueuedContext::DestroyStaticMesh( IMesh *mesh ) { CImmediateAccess()->DestroyStaticMesh( mesh ); }

IVertexBuffer *CQueuedContext::CreateStaticVertexBuffer( VertexFormat_t format, int count, const char *group )
{
	return CImmediateAccess()->CreateStaticVertexBuffer( format, count, group );
}

IIndexBuffer *CQueuedContext::CreateStaticIndexBuffer( MaterialIndexFormat_t format, int count, const char *group )
{
	return CImmediateAccess()->CreateStaticIndexBuffer( format, count, group );
}

void CQueuedContext::DestroyVertexBuffer( IVertexBuffer *buffer ) { CImmediateAccess()->DestroyVertexBuffer( buffer ); }
void CQueuedContext::DestroyIndexBuffer( IIndexBuffer *buffer ) { CImmediateAccess()->DestroyIndexBuffer( buffer ); }

IMesh *CQueuedContext::GetDynamicMesh( bool buffered, IMesh *vertices, IMesh *indices, IMaterial *autoBind )
{
	return GetDynamicMeshEx( 0, buffered, vertices, indices, autoBind );
}

IMesh *CQueuedContext::GetDynamicMeshEx( VertexFormat_t format, bool buffered, IMesh *vertices, IMesh *indices,
                                       IMaterial *autoBind )
{
	(void)buffered; // Each build has its own storage, including unbuffered requests.
	if ( autoBind )
		Bind( autoBind, nullptr );
	format = DynamicMeshFormat( GetCurrentMaterial(), format, DynamicMeshSkinWeights( GetCurrentNumBones() ), vertices );
	const auto indexFormat = indices ? indices->IndexFormat() : MATERIAL_INDEX_FORMAT_16BIT;
	return NewMesh( Frame(), format, indexFormat, vertices, indices );
}

IMesh *CQueuedContext::GetFlexMesh()
{
	constexpr VertexFormat_t format = VERTEX_POSITION | VERTEX_NORMAL | VERTEX_WRINKLE | VERTEX_FORMAT_USE_EXACT_FORMAT;
	return NewMesh( Frame(), format, MATERIAL_INDEX_FORMAT_16BIT );
}

IVertexBuffer *CQueuedContext::GetDynamicVertexBuffer( int, VertexFormat_t format, bool )
{
	return NewMesh( Frame(), format, MATERIAL_INDEX_FORMAT_UNKNOWN );
}

IIndexBuffer *CQueuedContext::GetDynamicIndexBuffer( MaterialIndexFormat_t format, bool )
{
	return NewMesh( Frame(), 0, format );
}

void CQueuedContext::BindVertexBuffer( int stream, IVertexBuffer *buffer, int offset, int first, int count,
                                      VertexFormat_t format, int repetitions )
{
	Assert( stream >= 0 && stream < kContextVertexStreams );
	State().m_VertexBuffers[stream] = offset >= 0 && first >= 0 && count > 0 && repetitions > 0 ? buffer : nullptr;
	const auto build = Frame().m_Meshes.Contains( buffer, 1 ) ? static_cast<CQueuedMesh *>( buffer )->Ref().build : 0;
	Queue( Tag::BindVertexBuffer, packet::VertexBinding{ build ? nullptr : buffer, build, format, stream, offset,
	                                                    first, count, repetitions } );
}

void CQueuedContext::BindIndexBuffer( IIndexBuffer *buffer, int offset )
{
	State().m_IndexBuffer = offset >= 0 ? buffer : nullptr;
	const auto build = Frame().m_Meshes.Contains( buffer, 1 ) ? static_cast<CQueuedMesh *>( buffer )->Ref().build : 0;
	Queue( Tag::BindIndexBuffer, packet::IndexBinding{ build ? nullptr : buffer, build, offset } );
}

void CQueuedContext::Draw( MaterialPrimitiveType_t primitive, int first, int count )
{
	Queue( Tag::DrawBuffers, packet::BufferDraw{ primitive, first, count } );
}

void CQueuedContext::BeginBatch( IMesh *indices )
{
	Assert( indices && !State().m_BatchIndices );
	State().m_BatchIndices = indices;
	Queue( Tag::BeginBatch, MeshReference( Frame(), indices ) );
}

void CQueuedContext::BindBatch( IMesh *vertices, IMaterial *material )
{
	Assert( State().m_BatchIndices );
	IMesh *batch = GetDynamicMesh( false, vertices, State().m_BatchIndices, material );
	batch->SetPrimitiveType( MATERIAL_TRIANGLES );
	State().m_BatchMesh = batch;
	Queue( Tag::BindBatch, MeshReference( Frame(), batch ) );
}

void CQueuedContext::DrawBatch( int first, int count )
{
	Queue( Tag::DrawBatch, packet::MeshDraw{ {}, first, count } );
}

void CQueuedContext::EndBatch()
{
	State().m_BatchIndices = State().m_BatchMesh = nullptr;
	Queue( Tag::EndBatch );
}

void ReplayGeometryPacket( const PacketHeader &header, CMatRenderContext &context )
{
	switch ( header.tag )
	{
	case Tag::MeshUnlock:
	{
		const auto &p = Read<BuildUpload>( header );
		const auto &m = p.mesh;
		auto *native = ResolveMesh( { nullptr, m.build } );
		Geometry().SetData( *native, { m.format, m.indexFormat, m.vertices.data, m.indices.data,
		                              m.vertexCount, m.indexCount } );
		Geometry().SetOverrides( *native, ResolveMesh( p.vertexOverride ), ResolveMesh( p.indexOverride ) );
		break;
	}
	case Tag::DrawMesh:
	{
		const auto &p = Read<packet::MeshDraw>( header );
		ResolveMesh( p.mesh )->Draw( p.firstIndex, p.indexCount );
		break;
	}
	case Tag::DrawMeshList:
	{
		const auto &p = Read<packet::MeshDrawList>( header );
		auto *lists = static_cast<CPrimList *>( const_cast<void *>( p.lists.data ) );
		Geometry().DrawRanges( *ResolveMesh( p.mesh ), lists, static_cast<int>( p.lists.size / sizeof( CPrimList ) ) );
		break;
	}
	case Tag::SetMeshPrimitive:
	{
		const auto &p = Read<packet::MeshPrimitive>( header );
		ResolveMesh( p.mesh )->SetPrimitiveType( p.primitive );
		break;
	}
	case Tag::SetFlexMesh:
	case Tag::SetColorMesh:
	{
		const auto &p = Read<packet::MeshAttachment>( header );
		IMesh *mesh = ResolveMesh( p.mesh ), *stream = ResolveMesh( p.stream );
		if ( header.tag == Tag::SetFlexMesh )
			mesh->SetFlexMesh( stream, p.byteOffset );
		else
			mesh->SetColorMesh( stream, p.byteOffset );
		break;
	}
	case Tag::MeshMarkDrawn: ResolveMesh( Read<packet::MeshRef>( header ) )->MarkAsDrawn(); break;
	case Tag::BindVertexBuffer:
	{
		const auto &p = Read<packet::VertexBinding>( header );
		IVertexBuffer *buffer = p.build ? Geometry().VertexBuffer( *ResolveMesh( { nullptr, p.build } ) ) : p.buffer;
		context.BindVertexBuffer( p.stream, buffer, p.byteOffset, p.firstVertex, p.vertexCount, p.format, p.repetitions );
		break;
	}
	case Tag::BindIndexBuffer:
	{
		const auto &p = Read<packet::IndexBinding>( header );
		IIndexBuffer *buffer = p.build ? Geometry().IndexBuffer( *ResolveMesh( { nullptr, p.build } ) ) : p.buffer;
		context.BindIndexBuffer( buffer, p.byteOffset );
		break;
	}
	case Tag::DrawBuffers:
	{
		const auto &p = Read<packet::BufferDraw>( header );
		context.Draw( p.primitive, p.firstIndex, p.indexCount );
		break;
	}
	case Tag::BeginBatch: context.BeginBatch( ResolveMesh( Read<packet::MeshRef>( header ) ) ); break;
	case Tag::BindBatch:
		ContextAccess::Logical( context ).m_BatchMesh = ResolveMesh( Read<packet::MeshRef>( header ) );
		break;
	case Tag::DrawBatch:
	{
		const auto &p = Read<packet::MeshDraw>( header );
		context.DrawBatch( p.firstIndex, p.indexCount );
		break;
	}
	case Tag::EndBatch: context.EndBatch(); break;
	default: Assert( false );
	}
}
