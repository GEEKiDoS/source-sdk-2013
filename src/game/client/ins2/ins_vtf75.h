//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Runtime VTF 7.5 support for the engine materialsystem VTF loader.
//
//=============================================================================//
#ifndef INS_VTF75_H
#define INS_VTF75_H
#pragma once

// Hooks CVTFTexture::UnserializeEx / LoadImageData in the Source SDK Base 2013 MP x64
// materialsystem.dll so INS2 VTF 7.5 textures load as 7.4 (sphere-less cubemaps read
// six faces). Pinned to that build's instruction bytes; a mismatch leaves it unhooked.
void INS2_InstallVTF75Hooks();
void INS2_RemoveVTF75Hooks();

#endif // INS_VTF75_H
