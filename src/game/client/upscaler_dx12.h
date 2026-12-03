//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 temporal upscaler client trigger (DLAA / FSR / XeSS, native AA or a reduced render scale).
//
//===========================================================================//
#ifndef UPSCALER_DX12_H
#define UPSCALER_DX12_H
#ifdef _WIN32
#pragma once
#endif

#include "renderparm.h"

class IMaterialSystem;
class IMaterialSystemHardwareConfig;
class IMatRenderContext;
class CViewSetup;

void UpscalerDX12_Init( IMaterialSystem *system, IMaterialSystemHardwareConfig *pHardwareConfig );
void UpscalerDX12_Shutdown();
// DX12, r_upscaler != 0 and a valid _rt_MotionVectors target; says nothing about provider readiness.
bool UpscalerDX12_Enabled();
// Called once per normal RenderView before any 3D draw: submits the selected mode for the eligible main view and
// mode 0 otherwise, so no later view inherits an armed provider.
void UpscalerDX12_BeginFrame( IMatRenderContext *pRenderContext, bool bMainTemporalViewEligible, const CViewSetup &view );
// The existing BeginFrame eligibility latch, before Dispatch consumes it (includes the chained NR layers).
bool UpscalerDX12_RequiresMotionVectors();
// True after the backend admits RR and before the main AA pass consumes this view.
bool UpscalerDX12_RayReconstructionView();
bool UpscalerDX12_RayReconstructionView( int width, int height );
// Exact current main-view raster position offset, in render pixels with positive Y down.
void UpscalerDX12_RasterJitter( float &x, float &y );
// Runs after the viewmodel; true means later post-processing uses the unscaled viewport.
bool UpscalerDX12_Dispatch( IMatRenderContext *pRenderContext, const CViewSetup &view, bool bReset );
// Render scale per axis for the main 3D view (r_upscaler_scale): 1 when the upscaler is off, the scale is native, or a
// scaled feature failed on this adapter (until r_upscaler or r_upscaler_scale changes).
float UpscalerDX12_RenderScale();
// Backend status (INT_RENDERPARM_DX12_UPSCALE_STATUS); 0 when not on DX12.
int UpscalerDX12_Status();
// Backend DLSS-NR status (INT_RENDERPARM_DX12_NR_STATUS): >0 = active layers, 0 = off, <0 = error/unavailable.
int UpscalerDX12_NrStatus();
// Read-only snapshot from the renderer's own probes (DX12_UPSCALE_CAP_*).
int UpscalerDX12_Capabilities();
void UpscalerDX12_RequestCapabilityProbe();
bool UpscalerDX12_IsTechniqueAvailable( int mode );
// Configuration-level availability. Individual frames still have to pass dispatch validation.
UpscalerDX12NrAvailability_t UpscalerDX12_NrAvailability();
// Turns mat_antialias off (temporal AA and frame generation both need a single-sample scene); shared with framegen_dx12.cpp.
void UpscalerDX12_ReconcileMSAA();

#endif // UPSCALER_DX12_H
