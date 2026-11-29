//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Runtime VTF 7.5 support for the engine materialsystem VTF loader.
//
// The Source SDK Base 2013 MP x64 materialsystem.dll links vtf.lib with
// VTF_MINOR_VERSION 4. CVTFTexture::UnserializeEx (+0x841D0) switches on the
// minor version and rejects 5 with "*** Encountered VTF file with an invalid
// minor version!". INS2 ships 7.5 VTFs, whose header layout equals 7.4
// (cstrike15 vtf.cpp ReadHeaderFromBufferPastBaseHeader reads both the same);
// 7.5 only drops the cubemap spheremap face. CVTFTexture::LoadImageData
// (+0x82F80) reads 6 faces when header.version[1] < 1 and 7 otherwise.
//
// UnserializeEx detour: a 7.5 header in the source buffer is presented as 7.4
// for the call (restored afterwards). LoadImageData detour: for those textures
// the header copy it receives is presented as minor 0 so cubemaps read 6 faces.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_vtf75.h"

#ifdef _WIN32
#include "winlite.h"
#include "../../server/l4d2/bsp21/third_party/minhook-1.3.4/include/MinHook.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

#ifdef _WIN32
namespace
{
	// Engine CUtlBuffer layout (CUtlBuffer::Get, materialsystem.dll+0x73120):
	// +0 memory, +8 allocation count, +16 get, +24 error, +32 max put, +36 offset.
	struct EngineUtlBuffer_t
	{
		unsigned char *m_pMemory;
		int m_nAllocationCount;
		int m_nGrowSize;
		int m_Get;
		int m_Put;
		unsigned char m_Error;
		unsigned char m_Flags;
		unsigned char m_Reserved;
		unsigned char m_pad;
		int m_nTell;
		int m_nMaxPut;
		int m_nOffset;
	};
	static_assert( offsetof( EngineUtlBuffer_t, m_Get ) == 16, "engine CUtlBuffer m_Get" );
	static_assert( offsetof( EngineUtlBuffer_t, m_Error ) == 24, "engine CUtlBuffer m_Error" );
	static_assert( offsetof( EngineUtlBuffer_t, m_nMaxPut ) == 32, "engine CUtlBuffer m_nMaxPut" );
	static_assert( offsetof( EngineUtlBuffer_t, m_nOffset ) == 36, "engine CUtlBuffer m_nOffset" );

	// VTFFileBaseHeader_t: "VTF\0", version[2]; flags at +20 (TEXTUREFLAGS_ENVMAP 0x4000).
	const int VTF_HEADER_PEEK = 24;
	const unsigned int TEXTUREFLAGS_ENVMAP = 0x00004000;

	typedef bool ( __fastcall *UnserializeExFn )( void *pThis, EngineUtlBuffer_t *pBuf, bool bHeaderOnly, int nForceFlags, int nSkipMipLevels );
	typedef bool ( __fastcall *LoadImageDataFn )( void *pThis, EngineUtlBuffer_t *pBuf, int *pHeader, int nSkipMipLevels );

	struct PinnedHook_t
	{
		uintptr_t rva;
		unsigned char instructions[16];
		void *pDetour;
		void **ppOriginal;
		void *pTarget;
	};

	UnserializeExFn s_pfnUnserializeEx = NULL;
	LoadImageDataFn s_pfnLoadImageData = NULL;
	thread_local bool t_bSphereless75 = false;
	bool s_bInstalled = false;

	unsigned char *PeekHeader( EngineUtlBuffer_t *pBuf )
	{
		if ( !pBuf || pBuf->m_Error || !pBuf->m_pMemory )
			return NULL;
		const int nRel = pBuf->m_Get - pBuf->m_nOffset;
		if ( nRel < 0 || pBuf->m_nMaxPut < pBuf->m_Get + VTF_HEADER_PEEK || pBuf->m_nAllocationCount < nRel + VTF_HEADER_PEEK )
			return NULL;
		return pBuf->m_pMemory + nRel;
	}

	bool __fastcall UnserializeEx_Detour( void *pThis, EngineUtlBuffer_t *pBuf, bool bHeaderOnly, int nForceFlags, int nSkipMipLevels )
	{
		unsigned char *pHeader = PeekHeader( pBuf );
		int *pMinor = NULL;
		if ( pHeader && V_memcmp( pHeader, "VTF\0", 4 ) == 0 )
		{
			int *pVersion = reinterpret_cast<int *>( pHeader + 4 );
			if ( pVersion[0] == 7 && pVersion[1] == 5 )
				pMinor = &pVersion[1];
		}
		if ( !pMinor )
			return s_pfnUnserializeEx( pThis, pBuf, bHeaderOnly, nForceFlags, nSkipMipLevels );

		const unsigned int nFlags = *reinterpret_cast<unsigned int *>( pHeader + 20 );
		*pMinor = 4;
		const bool bPrevSphereless = t_bSphereless75;
		t_bSphereless75 = ( nFlags & TEXTUREFLAGS_ENVMAP ) != 0;
		const bool bResult = s_pfnUnserializeEx( pThis, pBuf, bHeaderOnly, nForceFlags, nSkipMipLevels );
		t_bSphereless75 = bPrevSphereless;
		*pMinor = 5;
		return bResult;
	}

	bool __fastcall LoadImageData_Detour( void *pThis, EngineUtlBuffer_t *pBuf, int *pHeader, int nSkipMipLevels )
	{
		if ( !t_bSphereless75 || !pHeader )
			return s_pfnLoadImageData( pThis, pBuf, pHeader, nSkipMipLevels );
		// pHeader is UnserializeEx's stack copy (version[1] at +8).
		const int nMinor = pHeader[2];
		pHeader[2] = 0;
		const bool bResult = s_pfnLoadImageData( pThis, pBuf, pHeader, nSkipMipLevels );
		pHeader[2] = nMinor;
		return bResult;
	}

	PinnedHook_t s_Hooks[] =
	{
		// CVTFTexture::UnserializeEx
		{ 0x841D0, { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7c, 0x24, 0x20, 0x55 },
			reinterpret_cast<void *>( &UnserializeEx_Detour ), reinterpret_cast<void **>( &s_pfnUnserializeEx ), NULL },
		// CVTFTexture::LoadImageData
		{ 0x82F80, { 0x44, 0x89, 0x4c, 0x24, 0x20, 0x4c, 0x89, 0x44, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x56, 0x48 },
			reinterpret_cast<void *>( &LoadImageData_Detour ), reinterpret_cast<void **>( &s_pfnLoadImageData ), NULL },
	};
}

void INS2_InstallVTF75Hooks()
{
	if ( s_bInstalled )
		return;
	HMODULE hMaterialSystem = GetModuleHandleW( L"materialsystem.dll" );
	if ( !hMaterialSystem )
	{
		Warning( "[L4I2] VTF 7.5 hooks: materialsystem.dll not loaded\n" );
		return;
	}
	const uintptr_t base = reinterpret_cast<uintptr_t>( hMaterialSystem );
	for ( PinnedHook_t &hook : s_Hooks )
	{
		hook.pTarget = reinterpret_cast<void *>( base + hook.rva );
		if ( V_memcmp( hook.pTarget, hook.instructions, sizeof( hook.instructions ) ) != 0 )
		{
			Warning( "[L4I2] VTF 7.5 hooks: materialsystem.dll+0x%zx does not match the pinned build; INS2 VTF 7.5 textures stay unsupported\n", hook.rva );
			return;
		}
	}

	MH_STATUS status = MH_Initialize();
	if ( status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED )
	{
		Warning( "[L4I2] VTF 7.5 hooks: MH_Initialize %s\n", MH_StatusToString( status ) );
		return;
	}
	for ( PinnedHook_t &hook : s_Hooks )
	{
		status = MH_CreateHook( hook.pTarget, hook.pDetour, hook.ppOriginal );
		if ( status == MH_OK )
			status = MH_QueueEnableHook( hook.pTarget );
		if ( status != MH_OK )
		{
			Warning( "[L4I2] VTF 7.5 hooks: materialsystem.dll+0x%zx %s\n", hook.rva, MH_StatusToString( status ) );
			for ( PinnedHook_t &created : s_Hooks )
				MH_RemoveHook( created.pTarget );
			return;
		}
	}
	status = MH_ApplyQueued();
	if ( status != MH_OK )
	{
		Warning( "[L4I2] VTF 7.5 hooks: MH_ApplyQueued %s\n", MH_StatusToString( status ) );
		for ( PinnedHook_t &hook : s_Hooks )
			MH_RemoveHook( hook.pTarget );
		return;
	}
	s_bInstalled = true;
	DevMsg( "[L4I2] VTF 7.5 hooks installed (materialsystem.dll UnserializeEx/LoadImageData)\n" );
}

void INS2_RemoveVTF75Hooks()
{
	if ( !s_bInstalled )
		return;
	for ( PinnedHook_t &hook : s_Hooks )
		MH_RemoveHook( hook.pTarget );
	MH_Uninitialize();
	s_bInstalled = false;
}
#else
void INS2_InstallVTF75Hooks() {}
void INS2_RemoveVTF75Hooks() {}
#endif
