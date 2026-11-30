// Slot-owned CPU mesh views for ordered playback; no backend allocation or copy is needed to lower a build.
#pragma once

#include "materialsystem/imesh.h"

namespace shaderapidx12
{
inline constexpr char kQueueGeometryVersion[] = "MatSysQueueGeometryDX12_001";

struct QueuedMeshDataDX12
{
	VertexFormat_t format;
	MaterialIndexFormat_t indexFormat;
	const void *vertices, *indices;
	int vertexCount, indexCount;
};

class IMatSysQueueGeometryDX12
{
public:
	virtual size_t MeshSize() const = 0;
	virtual size_t MeshAlignment() const = 0;
	// Object storage is owned by the producer's frame slot. Construction is CPU-only and thread-independent.
	virtual IMesh *Construct( void *storage, VertexFormat_t format ) = 0;
	virtual void Destroy( IMesh *mesh ) = 0;
	// The recording owner sets the visible build at its exact FIFO position. The bytes occupy the same slot.
	virtual void DrawRanges( IMesh &mesh, CPrimList *scratch, int count ) = 0;
	virtual void SetData( IMesh &mesh, const QueuedMeshDataDX12 &data ) = 0;
	virtual void SetOverrides( IMesh &mesh, IMesh *vertices, IMesh *indices ) = 0;
	virtual IVertexBuffer *VertexBuffer( IMesh &mesh ) = 0;
	virtual IIndexBuffer *IndexBuffer( IMesh &mesh ) = 0;
};
} // namespace shaderapidx12
