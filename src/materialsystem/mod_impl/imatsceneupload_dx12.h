// Material-system ingress for small, changing structured scene buffers.
#pragma once

#include "tier0/platform.h"
#define MATSCENEUPLOAD_DX12_INTERFACE_VERSION "MatSceneUploadDX12_001"

class IComputeBuffer;

class IMatSceneUploadDX12
{
public:
	// CPU-backed storage, resolved into a fence-retired upload slice on first read.
	virtual IComputeBuffer *CreateUploadBuffer( uint32 capacity, uint32 stride ) = 0;
	// Copies the records before returning; replay updates the backing data at this
	// ordered position, independently of which name binds a view of the buffer.
	virtual void UpdateUploadBuffer( IComputeBuffer *buffer, const void *data, uint32 count ) = 0;
};
