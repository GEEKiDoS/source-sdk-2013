// Ordered caster submission through the material system. Geometry and material
// snapshots remain owned by the draw backend, never by the client.
#pragma once

#include "tier0/platform.h"

class ITexture;

#define MATCASTER_DX12_INTERFACE_VERSION "MatCasterDX12_001"

class IMatCasterDX12
{
public:
	// The client binds the chart. These scope optional caster discard and GPU census.
	virtual void BeginCasterDepth( ITexture *clipMap, int chartX, int chartY, float bias ) = 0;
	virtual void EndCasterDepth() = 0;
	virtual void BeginCasterBatch() = 0;
	virtual void EndCasterBatch() = 0;
	virtual void SetCasterClipExempt( bool exempt ) = 0;
	virtual void BeginCasterCapture( uint64 key, int frame ) = 0;
	virtual void EndCasterCapture() = 0;
	virtual void ReplayCaster( uint64 key ) = 0;
	// Synchronous: 0 pending/absent, 1 complete, 2 incomplete.
	virtual int CasterReplayState( uint64 key, int frame ) = 0;
	virtual void ResetCasterReplay() = 0;
};
