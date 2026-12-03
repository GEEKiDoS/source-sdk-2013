//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 PBR G-buffer debug view (mat_pbr_showgbuffer).
//
//===========================================================================//
#ifndef PBR_DEBUG_DX12_H
#define PBR_DEBUG_DX12_H
#ifdef _WIN32
#pragma once
#endif

class IMaterialSystem;
class IMaterialSystemHardwareConfig;

void PBRDebugDX12_Init( IMaterialSystemHardwareConfig *pHardwareConfig );
void PBRDebugDX12_CreateRenderTargets( IMaterialSystem *pMaterialSystem, IMaterialSystemHardwareConfig *pHardwareConfig );
void PBRDebugDX12_Shutdown();

// The channel selected by mat_pbr_showgbuffer (0 off, 1 normal, 2 F0, 3 roughness, 4 albedo).
int PBRDebugDX12_GBufferChannel();
void PBRDebugDX12_Dispatch( int channel );

#endif // PBR_DEBUG_DX12_H
