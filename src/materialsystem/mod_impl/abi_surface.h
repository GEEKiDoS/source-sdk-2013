// Records the public Windows x64 renderer vtables without replacing their objects.
#pragma once

#include <windows.h>
#include "tier1/interface.h"

struct AbiInterface
{
	const char *m_pRttiName;
	const char *m_pName;
	const char *const *m_ppMethods;
	size_t m_nMethods;
};

#define ABI_INTERFACE( type, methods ) { ".?AV" #type "@@", #type, methods, _countof( methods ) }

HMODULE AbiInitialize( const wchar_t *pModule, const AbiInterface *pInterfaces, size_t nInterfaces,
    const char *const *ppFactoryNames, size_t nFactoryNames );
bool AbiObserve( HMODULE hModule );
void *AbiCreateInterface( const char *pName, int *pResult, const void *pCaller );
