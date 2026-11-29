//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: IStudioRender::LoadModel wrapper converting INS2/CS:GO v49
//          33-byte StripGroupHeader_t / 35-byte StripHeader_t .dx90.vtx
//          buffers to SDK2013 25-byte / 27-byte layout on the fly.
//
//=============================================================================//
#ifndef INS_STUDIORENDER_VTX_H
#define INS_STUDIORENDER_VTX_H
#ifdef _WIN32
#pragma once
#endif

void INS2_InstallStudioRenderVtxWrapper();
void INS2_RemoveStudioRenderVtxWrapper();

#endif // INS_STUDIORENDER_VTX_H
