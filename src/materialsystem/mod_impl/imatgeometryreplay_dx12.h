// Ordered original-geometry shader substitution; a caller owns the replay's transform history.
#pragma once

#include "imatgpu_dx12.h"

#define MATRENDERCONTEXT_GEOMETRY_REPLAY_DX12_VERSION "MatRenderContextDX12GeometryReplay_001"

struct GeometryReplayDrawDX12
{
	const void *staticIndexBuffer;
	uint64 vertexShader;
	uint64 indexOffset;
	uint32 firstIndex, indexCount, vertexCount, transformCount;
	const float *transforms;     // contiguous 3x4 matrices in engine bone-register order
	const float *viewProjection; // 4x4, unjittered, in engine view-projection register order
};

// Invoked on the recording owner. A true return skips the original geometry after recording its history.
// Pointers are borrowed until return; callbacks must not call back into the rendering interfaces.
using GeometryReplayTransformDX12 = bool ( * )( int frame, uint32 object,
    const GeometryReplayDrawDX12 &draw, const float *previousViewProjection, float *previousTransforms );
using GeometryReplayBeginDX12 = void ( * )( int frame, uint32 generation );

struct GeometryReplayDX12
{
	IMaterial *material;
	GeometryReplayBeginDX12 begin;
	GeometryReplayTransformDX12 transform;
	int frame;
	uint32 generation;
	float previousViewProjection[16];
};

// SDK frame-generation input, published at the ordered resolve point. Not a pass marker.
struct FrameMotionDX12
{
	ITexture *vectors;
	bool previousCameraValid;
	float view[16], projection[16], previousViewProjection[16];
};

class IMatRenderContextDX12GeometryReplay : public IMatRenderContextDX12
{
public:
	virtual void SetGeometryReplay( const GeometryReplayDX12 &replay ) = 0;
	virtual void SetGeometryReplayObject( uint32 object ) = 0;
	virtual void PublishFrameMotion( const FrameMotionDX12 &motion ) = 0;
};
