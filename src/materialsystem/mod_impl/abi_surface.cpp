// Instrument the image's shared vtables instead of changing individual object vptrs. This is equivalent
// to redirecting every instance to the same copied table, but also covers output arrays, asynchronous
// callbacks, queued objects and secondary bases. It preserves subobject addresses, RTTI and SDK-private
// slots. Only function pointers in public slots change; the native hook targets and method code do not.
#include "abi_surface.h"
#include <intrin.h>
#define PSAPI_VERSION 2
#include <psapi.h>
#include <stdio.h>
#include <winternl.h>
#include <string.h>

namespace
{
constexpr size_t kSlotLimit = 4096; // Must match abi_entry.asm.
constexpr size_t kEntryStride = 16;
constexpr size_t kRowLimit = 1024;
constexpr size_t kModuleLimit = 256;
constexpr size_t kUnknownModule = kModuleLimit;

struct Slot
{
	void *m_pOriginal;
	size_t m_nRow;
};

static_assert( sizeof( Slot ) == 16 && offsetof( Slot, m_pOriginal ) == 0 );

struct Module
{
	ULONG_PTR volatile m_Base;
	ULONG m_nSize;
	wchar_t m_Name[MAX_PATH];
};

struct Row
{
	const char *m_pSurface;
	const char *m_pMethod;
	size_t m_nSlot;
	bool m_bInstalled;
};

// The launcher owns setup and dumping. Loader callbacks publish module ranges; call threads only read
// published records and increment counters. Records aren't recycled: counts outlive a module unload.
Module s_Modules[kModuleLimit];
LONG volatile s_nModules;
thread_local size_t s_nLastModule = kUnknownModule;
thread_local WORD s_PageModules[128]; // Zero means no cached module for the caller page's hash.
Row s_Rows[kRowLimit];
LONG64 volatile s_Counters[kModuleLimit + 1][kRowLimit];
size_t s_nRows, s_nSlots, s_nFactoryStart;
const AbiInterface *s_pInterfaces;
size_t s_nInterfaces;
const wchar_t *s_pSdkName;
CreateInterfaceFn s_pFactory;

size_t ModuleCount()
{
	const size_t count = static_cast<size_t>( s_nModules );
	return count < kModuleLimit ? count : kModuleLimit;
}

void PublishModule( const void *pBase, ULONG nSize, const wchar_t *pName, size_t nChars )
{
	const ULONG_PTR base = reinterpret_cast<ULONG_PTR>( pBase );
	for ( size_t i = 0, count = ModuleCount(); i < count; ++i )
	{
		if ( s_Modules[i].m_Base == base )
			return;
	}

	const size_t index = static_cast<size_t>( InterlockedIncrement( &s_nModules ) - 1 );
	if ( index >= kModuleLimit )
		return;

	Module &module = s_Modules[index];
	module.m_nSize = nSize;
	volatile wchar_t *pDest = module.m_Name;
	for ( size_t i = 0; i < nChars && i < _countof( module.m_Name ) - 1; ++i )
		pDest[i] = pName[i];
	InterlockedExchangePointer( reinterpret_cast<void *volatile *>( &module.m_Base ), const_cast<void *>( pBase ) );
}

// ABI of LdrRegisterDllNotification. Its callback runs inside the loader and must not call other DLLs.
struct LoaderModule
{
	ULONG m_Flags;
	const UNICODE_STRING *m_pFullName;
	const UNICODE_STRING *m_pBaseName;
	void *m_pBase;
	ULONG m_nSize;
};

void CALLBACK OnModule( ULONG reason, const LoaderModule *pModule, void * )
{
	constexpr ULONG kLoaded = 1, kUnloaded = 2;
	if ( reason == kLoaded )
	{
		const UNICODE_STRING &name = *pModule->m_pBaseName;
		PublishModule( pModule->m_pBase, pModule->m_nSize, name.Buffer, name.Length / sizeof( wchar_t ) );
	}
	else if ( reason == kUnloaded )
	{
		const auto base = reinterpret_cast<ULONG_PTR>( pModule->m_pBase );
		for ( size_t i = 0, count = ModuleCount(); i < count; ++i )
		{
			if ( s_Modules[i].m_Base == base )
				InterlockedExchangePointer( reinterpret_cast<void *volatile *>( &s_Modules[i].m_Base ), nullptr );
		}
	}
}

bool StartModuleTracking()
{
	using RegisterFn = NTSTATUS( NTAPI * )( ULONG, decltype( &OnModule ), void *, void ** );
	const auto pRegister = reinterpret_cast<RegisterFn>(
	    GetProcAddress( GetModuleHandleW( L"ntdll.dll" ), "LdrRegisterDllNotification" ) );
	void *pCookie;
	if ( !pRegister || pRegister( 0, OnModule, nullptr, &pCookie ) < 0 )
		return false;

	HMODULE modules[kModuleLimit];
	DWORD bytes = 0;
	if ( !K32EnumProcessModules( GetCurrentProcess(), modules, sizeof( modules ), &bytes ) ||
		bytes > sizeof( modules ) )
		return false;
	for ( size_t i = 0; i < bytes / sizeof( HMODULE ); ++i )
	{
		MODULEINFO info;
		wchar_t path[MAX_PATH];
		const DWORD nChars = GetModuleFileNameW( modules[i], path, _countof( path ) );
		if ( nChars == 0 || nChars == _countof( path ) ||
		    !K32GetModuleInformation( GetCurrentProcess(), modules[i], &info, sizeof( info ) ) )
			continue;
		const wchar_t *pName = wcsrchr( path, L'\\' );
		pName = pName ? pName + 1 : path;
		PublishModule( info.lpBaseOfDll, info.SizeOfImage, pName, path + nChars - pName );
	}
	return true;
}

bool IsCallerIn( size_t index, ULONG_PTR address )
{
	if ( index == kUnknownModule )
		return false;
	const Module &module = s_Modules[index];
	const ULONG_PTR base = module.m_Base;
	return base && address - base < module.m_nSize;
}

size_t CallerModule( const void *pCaller )
{
	const auto caller = reinterpret_cast<ULONG_PTR>( pCaller );
	if ( IsCallerIn( s_nLastModule, caller ) )
		return s_nLastModule;

	const size_t bucket = ( ( caller >> 12 ) ^ ( caller >> 19 ) ) & ( _countof( s_PageModules ) - 1 );
	WORD &cached = s_PageModules[bucket];
	size_t index = cached ? cached - 1 : kUnknownModule;
	if ( !IsCallerIn( index, caller ) )
	{
		const size_t count = ModuleCount();
		for ( index = 0; index < count; ++index )
		{
			if ( IsCallerIn( index, caller ) )
				break;
		}
		if ( index == count )
			return kUnknownModule;
		cached = static_cast<WORD>( index + 1 );
	}

	s_nLastModule = index;
	return index;
}

struct Section
{
	const BYTE *m_pBegin = nullptr;
	size_t m_nSize = 0;

	bool Contains( const void *p, size_t nBytes ) const
	{
		const auto offset = reinterpret_cast<ULONG_PTR>( p ) - reinterpret_cast<ULONG_PTR>( m_pBegin );
		return offset < m_nSize && nBytes <= m_nSize - offset;
	}
};

struct Image
{
	Section m_Image, m_ReadOnly, m_Code;

	explicit Image( HMODULE module )
	{
		const auto *pBase = reinterpret_cast<const BYTE *>( module );
		const auto *pDos = reinterpret_cast<const IMAGE_DOS_HEADER *>( pBase );
		const auto *pNt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>( pBase + pDos->e_lfanew );
		m_Image = { pBase, pNt->OptionalHeader.SizeOfImage };
		const auto *pSection = IMAGE_FIRST_SECTION( pNt );
		for ( WORD i = 0; i < pNt->FileHeader.NumberOfSections; ++i, ++pSection )
		{
			const Section section = { pBase + pSection->VirtualAddress, pSection->Misc.VirtualSize };
			if ( memcmp( pSection->Name, ".rdata", 7 ) == 0 )
				m_ReadOnly = section;
			else if ( memcmp( pSection->Name, ".text", 6 ) == 0 )
				m_Code = section;
		}
	}

	template <typename T>
	const T *At( DWORD offset ) const
	{
		return reinterpret_cast<const T *>( m_Image.m_pBegin + offset );
	}
};

// MSVC complete-object locator and class hierarchy data (image-relative on x64).
struct Locator
{
	DWORD m_Signature, m_Offset, m_ConstructorOffset, m_Type, m_Hierarchy, m_Self;
};

struct Hierarchy
{
	DWORD m_Signature, m_Attributes, m_nBases, m_Bases;
};

struct Base
{
	DWORD m_Type, m_nChildren, m_Offset;
	LONG m_VirtualBase;
};

bool IsNamedType( const Image &image, DWORD type, const char *pName )
{
	const char *pType = image.At<char>( type ) + 2 * sizeof( void * );
	const size_t bytes = strlen( pName ) + 1;
	return image.m_Image.Contains( pType, bytes ) && memcmp( pType, pName, bytes ) == 0;
}

size_t FindInterface( const Image &image, const Locator *pLocator )
{
	if ( !image.m_ReadOnly.Contains( pLocator, sizeof( Locator ) ) || pLocator->m_Signature != 1 ||
	    pLocator->m_ConstructorOffset || image.At<Locator>( pLocator->m_Self ) != pLocator )
		return s_nInterfaces;

	const auto *pHierarchy = image.At<Hierarchy>( pLocator->m_Hierarchy );
	if ( !image.m_ReadOnly.Contains( pHierarchy, sizeof( Hierarchy ) ) )
		return s_nInterfaces;
	const auto *pBases = image.At<DWORD>( pHierarchy->m_Bases );
	const DWORD count = pHierarchy->m_nBases;
	if ( !image.m_ReadOnly.Contains( pBases, static_cast<size_t>( count ) * sizeof( DWORD ) ) )
		return s_nInterfaces;

	// The most specific tracked interface wins (for example IMesh over its primary IVertexBuffer base).
	size_t match = s_nInterfaces;
	for ( DWORD i = 0; i < count; ++i )
	{
		const auto *pBase = image.At<Base>( pBases[i] );
		if ( !image.m_ReadOnly.Contains( pBase, sizeof( Base ) ) || pBase->m_Offset != pLocator->m_Offset ||
		    pBase->m_VirtualBase != -1 )
			continue;
		for ( size_t j = 0; j < match; ++j )
		{
			if ( IsNamedType( image, pBase->m_Type, s_pInterfaces[j].m_pRttiName ) &&
			    !IsNamedType( image, pLocator->m_Type, s_pInterfaces[j].m_pRttiName ) )
			{
				match = j;
				break;
			}
		}
	}
	return match;
}
} // namespace

extern "C"
{
	Slot g_RendererAbiSlots[kSlotLimit];
	extern const BYTE RendererAbi_Entries[];

	void RendererAbi_Count( const Slot *pSlot, const void *pCaller )
	{
		InterlockedIncrementNoFence64( &s_Counters[CallerModule( pCaller )][pSlot->m_nRow] );
	}
}

bool AbiObserve( HMODULE hModule )
{
	// The caller holds the image's normal load reference. Pinning a renderer image changes SDK shutdown order.
	if ( !hModule )
		return false;

	const Image image( hModule );
	const auto *pStart = reinterpret_cast<void *const *>( image.m_ReadOnly.m_pBegin );
	const size_t nPointers = image.m_ReadOnly.m_nSize / sizeof( void * );
	for ( size_t i = 1; i < nPointers; ++i )
	{
		if ( !image.m_Code.Contains( pStart[i], 1 ) )
			continue;

		const size_t index = FindInterface( image, static_cast<const Locator *>( pStart[i - 1] ) );
		if ( index == s_nInterfaces )
			continue;

		size_t nMethods = 0;
		const size_t limit = s_pInterfaces[index].m_nMethods;
		while ( nMethods < limit && i + nMethods < nPointers && image.m_Code.Contains( pStart[i + nMethods], 1 ) )
			++nMethods;
		if ( nMethods > kSlotLimit - s_nSlots )
			return false;

		size_t row = 0;
		for ( size_t j = 0; j < index; ++j )
			row += s_pInterfaces[j].m_nMethods;

		void **ppTable = const_cast<void **>( pStart + i );
		const size_t nBytes = sizeof( *ppTable ) * nMethods;
		DWORD oldProtection;
		if ( !VirtualProtect( ppTable, nBytes, PAGE_READWRITE, &oldProtection ) )
			return false;
		for ( size_t j = 0; j < nMethods; ++j, ++s_nSlots )
		{
			g_RendererAbiSlots[s_nSlots] = { ppTable[j], row + j };
			s_Rows[row + j].m_bInstalled = true;
			ppTable[j] = const_cast<BYTE *>( RendererAbi_Entries + kEntryStride * s_nSlots );
		}
		if ( !VirtualProtect( ppTable, nBytes, oldProtection, &oldProtection ) )
			return false;
		i += nMethods - 1;
	}
	return true;
}

HMODULE AbiInitialize( const wchar_t *pModule, const AbiInterface *pInterfaces, size_t nInterfaces,
    const char *const *ppFactoryNames, size_t nFactoryNames )
{
	wchar_t path[MAX_PATH];
	const DWORD nChars = GetEnvironmentVariableW( L"SDK_EXEC_DIR", path, _countof( path ) );
	if ( !nChars || nChars >= _countof( path ) ||
	    _snwprintf_s( path + nChars, _countof( path ) - nChars, _TRUNCATE, L"\\bin\\x64\\%ls.dll", pModule ) < 0 )
		return nullptr;

	s_pSdkName = pModule;
	s_pInterfaces = pInterfaces;
	s_nInterfaces = nInterfaces;
	for ( size_t i = 0; i < nInterfaces; ++i )
	{
		const AbiInterface &surface = pInterfaces[i];
		if ( surface.m_nMethods > kRowLimit - s_nRows )
			return nullptr;
		for ( size_t j = 0; j < surface.m_nMethods; ++j )
			s_Rows[s_nRows++] = { surface.m_pName, surface.m_ppMethods[j], j, false };
	}
	s_nFactoryStart = s_nRows;
	if ( nFactoryNames >= kRowLimit - s_nRows )
		return nullptr;
	for ( size_t i = 0; i < nFactoryNames; ++i )
		s_Rows[s_nRows++] = { "CreateInterface", ppFactoryNames[i], i, true };
	s_Rows[s_nRows++] = { "CreateInterface", "<other>", nFactoryNames, true };

	const HMODULE stock = LoadLibraryExW( path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
	if ( !stock )
		return nullptr;

	const auto pFactory = reinterpret_cast<CreateInterfaceFn>( GetProcAddress( stock, "CreateInterface" ) );
	// The shim's own thunks and loader callback must remain usable during SDK image detach.
	HMODULE self;
	constexpr DWORD kPinByAddress = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN;
	if ( !pFactory || !GetModuleHandleExW( kPinByAddress, reinterpret_cast<const wchar_t *>( &AbiInitialize ), &self ) ||
		!StartModuleTracking() || !AbiObserve( stock ) )
	{
		FreeLibrary( stock );
		return nullptr;
	}
	s_pFactory = pFactory;
	return stock;
}

void *AbiCreateInterface( const char *pName, int *pResult, const void *pCaller )
{
	const size_t last = s_nRows - 1;
	size_t i = s_nFactoryStart;
	while ( i < last && strcmp( s_Rows[i].m_pMethod, pName ) != 0 )
		++i;
	InterlockedIncrementNoFence64( &s_Counters[CallerModule( pCaller )][i] );
	return s_pFactory( pName, pResult );
}

extern "C" __declspec( dllexport ) void RendererShim_Dump()
{
	if ( !s_pFactory )
		return;

	wchar_t path[MAX_PATH];
	const DWORD nChars = GetEnvironmentVariableW( L"L4D2_ABI_SURFACE_DIR", path, _countof( path ) );
	if ( nChars >= _countof( path ) || _snwprintf_s( path + nChars, _countof( path ) - nChars, _TRUNCATE,
			nChars ? L"\\abi_surface_%ls.tsv" : L"abi_surface_%ls.tsv", s_pSdkName ) < 0 )
		return;
	FILE *pFile;
	if ( _wfopen_s( &pFile, path, L"wt, ccs=UTF-8" ) != 0 )
		return;

	fputws( L"interface\tslot\tmethod\tcaller\tcount\n", pFile );
	for ( size_t i = 0; i < s_nRows; ++i )
	{
		const Row &row = s_Rows[i];
		fwprintf( pFile, L"%hs\t%zu\t%hs\t%ls\t0\n", row.m_pSurface, row.m_nSlot, row.m_pMethod,
		    row.m_bInstalled ? L"-" : L"<unavailable>" );
		for ( size_t j = 0; j <= kModuleLimit; ++j )
		{
			const LONG64 count = s_Counters[j][i];
			if ( count )
				fwprintf( pFile, L"%hs\t%zu\t%hs\t%ls\t%lld\n", row.m_pSurface, row.m_nSlot, row.m_pMethod,
				    j == kUnknownModule ? L"<unknown>" : s_Modules[j].m_Name, count );
		}
	}
	fclose( pFile );
}
