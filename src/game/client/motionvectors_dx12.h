//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 motion-vector render-target and client pass helpers.
//
//===========================================================================//
#ifndef MOTIONVECTORS_DX12_H
#define MOTIONVECTORS_DX12_H
#ifdef _WIN32
#pragma once
#endif

class IMaterialSystem;
class IMaterialSystemHardwareConfig;
class ITexture;
class IClientRenderable;
class IMatRenderContext;
class VMatrix;
struct Rect_t;

void MotionVectorsDX12_CreateRenderTarget( IMaterialSystem *pMaterialSystem, IMaterialSystemHardwareConfig *pHardwareConfig );
void MotionVectorsDX12_ShutdownRenderTarget();
// Called after the upscaler/framegen BeginFrame latches, before any motion draw of this RenderView.
// The blur gate must match the actual mono-main-view velocity-blur caller, without consulting Enabled().
// Automatic mode covers SDK/installed consumers plus active debug/overlay/screen-effect gates.
// Unsupported arbitrary custom map/VGUI material readers must use r_motionvectors 2.
void MotionVectorsDX12_BeginFrame( bool bVelocityBlurEligible );
// Available and needed by this RenderView's current-frame consumer latch; not a provider-selection gate.
bool MotionVectorsDX12_Enabled();
bool MotionVectorsDX12_BeginPass( IMatRenderContext *context, const Rect_t &viewport, bool viewModel, bool draw );
void MotionVectorsDX12_SetObject( IClientRenderable *renderable );
void MotionVectorsDX12_EndPass( IMatRenderContext *context );
bool MotionVectorsDX12_MainCamera( VMatrix &view, VMatrix &projection );
// Returns whether this RenderView submitted a main motion pass in the current frame. Backend dispatches
// still validate the ordered resolve themselves. Delta is zero after a history gap or when invalid.
bool MotionVectorsDX12_FrameValid( float *pDeltaSeconds );
struct MotionBlurStaticCandidateDX12
{
	int frame;
	float bound;
};
// Capture on the producer when queuing the blur, not when replaying it.
MotionBlurStaticCandidateDX12 MotionVectorsDX12_BlurStaticCandidate();
// True only for a current, CPU-certified stationary resolve whose conservative velocity bound
// guarantees that the available tile path would copy every centre pixel. No GPU readback.
bool MotionVectorsDX12_BlurIsStatic( MotionBlurStaticCandidateDX12 candidate, float flBlurScale,
	float flMaxBlurLength, int nRegionWidth, int nRegionHeight );
// Backend replay epoch on the recording owner, -1 otherwise (or on another backend).
int MotionVectorsDX12_FrameEpoch();
ITexture *MotionVectorsDX12_RenderTarget();
// Dilated 16x16 maxima of the velocity region [0, nRegionWidth) x [0, nRegionHeight) (the main 3D view's render size;
// smaller than the target under a temporal render scale). Counts stay 0 when the targets are unavailable, and the
// blur then runs its full gather.
bool MotionVectorsDX12_BuildBlurTiles( IMatRenderContext *pRenderContext, float flMaxBlurLength, int nRegionWidth, int nRegionHeight, int &nTileCountX, int &nTileCountY );

#endif // MOTIONVECTORS_DX12_H
