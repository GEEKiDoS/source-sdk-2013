//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 screen-space effect controls and main-view scheduling.
//
//===========================================================================//
#ifndef SCREENSPACE_DX12_H
#define SCREENSPACE_DX12_H
#ifdef _WIN32
#pragma once
#endif

class Vector;
class IMaterialSystem;
class IMaterialSystemHardwareConfig;
class IMatRenderContext;
class IMatRenderContextDX12;
class IShaderAPIDX12ScreenSpace;
class CViewSetup;
struct DX12VolumetricSettings
{
	float medium[4], sunMedium[4], beamMedium[4];
	unsigned int control[4]; // samples, sun enabled, master enabled, noise phase
};

void ScreenSpaceDX12_Init( IMaterialSystem *pMaterialSystem, IMaterialSystemHardwareConfig *pHardwareConfig );
void ScreenSpaceDX12_Shutdown();
void ScreenSpaceDX12_BeginFrame();
IMatRenderContextDX12 *ScreenSpaceDX12_NativeContext( IMatRenderContext *pRenderContext );
bool ScreenSpaceDX12_Available();
bool ScreenSpaceDX12_NativeEffectsAvailable();
bool ScreenSpaceDX12_ViewModelContacts();
bool ScreenSpaceDX12_ViewModelBounce();
bool ScreenSpaceDX12_ContactDebug();
IShaderAPIDX12ScreenSpace *ScreenSpaceDX12_BeginView( IMatRenderContext *pRenderContext, const Vector &eye, const Vector &forward, bool &contacts, bool &ssr );
bool ScreenSpaceDX12_BeginEffects( IMatRenderContext *context, const Vector &eye, const Vector &forward );
bool ScreenSpaceDX12_BeginContacts( IMatRenderContext *context, bool hands, bool reuseDepth, bool prepass );
void ScreenSpaceDX12_EndContacts( IMatRenderContext *context );
void ScreenSpaceDX12_ClearContacts( IMatRenderContext *context );
void ScreenSpaceDX12_DrawBounce( IMatRenderContext *context, bool hands, bool depthEqual = false );
void ScreenSpaceDX12_BeginVolumetrics( const CViewSetup &view );
void ScreenSpaceDX12_DrawVolumetrics( IMatRenderContext *context );
void ScreenSpaceDX12_EndVolumetrics();
const DX12VolumetricSettings *ScreenSpaceDX12_GetVolumetricSettings();

#endif // SCREENSPACE_DX12_H
