//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Legacy native view brackets still used by the ordinary prop and G-buffer paths.
//
//          Every method is an ordered marker: it flushes buffered draws and is queued on the material call queue
//          (replayed directly when there is none), so it executes in draw-stream order on the recording owner.
//          Arguments are copied; no caller pointer is retained.
//
//          Only view, depth-prepass and sky brackets cross this interface. The owned render context
//          records the effects themselves in the same ordered draw stream.
//
//===========================================================================//
#ifndef ISHADERAPIDX12SCREENSPACE_H
#define ISHADERAPIDX12SCREENSPACE_H
#ifdef _WIN32
#pragma once
#endif

#include "tier1/interface.h"

// _014 moves effects to the owned context; the view, prepass and sky brackets remain.
#define SHADERAPIDX12_SCREENSPACE_INTERFACE_VERSION "ShaderAPIDX12ScreenSpace_014"

struct DX12ScreenSpaceViewDesc
{
	int width, height;
	bool ssrCapture;
};

abstract_class IShaderAPIDX12ScreenSpace
{
public:
	// Enters the opaque bracket of an eligible mono main view.
	virtual void BeginView( const DX12ScreenSpaceViewDesc &view ) = 0;
	virtual void EndView() = 0;
	// Replays the ordinary main-view opaque draws into scene depth, retaining their VS/LOD/alpha coverage.
	// Only opaque depth writers are admitted; the backend masks color and removes the PS only when coverage is fixed.
	virtual void BeginDepthPrepass() = 0;
	virtual void EndDepthPrepass() = 0;
	// Renders ordinary sky only through untouched main-view depth pixels, using reserved stencil bit 0x40.
	// End restores their far depth and removes the mask; main scene depth and stencil bit 0x80 stay intact.
	virtual void BeginSkybox() = 0;
	virtual void EndSkybox() = 0;
};

#endif // ISHADERAPIDX12SCREENSPACE_H
