// Serve the SDK material factory unchanged while recording calls on its public interfaces.
#include "abi_surface.h"
#include "mod_core.h"
#include "materialsystem/materialsystem_config.h"
#include "../materialsystem_global.h"
#include <intrin.h>
#include <array>

namespace
{
#include "abi_methods.inc"

constexpr auto kMaterialSystemStub = []
{
	std::array<const char *, _countof( kMaterialSystem ) + 1> methods{};
	for ( size_t i = 0; i < _countof( kMaterialSystem ); ++i )
		methods[i] = kMaterialSystem[i];
	methods.back() = "SetRealMaterialSystem";
	return methods;
}();

constexpr AbiInterface kInterfaces[] = {
    { ".?AVIMaterialSystemStub@@", "IMaterialSystemStub", kMaterialSystemStub.data(), kMaterialSystemStub.size() },
    ABI_INTERFACE( IMaterialSystem, kMaterialSystem ),
    ABI_INTERFACE( IMatRenderContext, kMatRenderContext ),
    ABI_INTERFACE( IMaterial, kMaterial ),
    ABI_INTERFACE( IMaterialVar, kMaterialVar ),
    ABI_INTERFACE( ITexture, kTexture ),
    ABI_INTERFACE( IMesh, kMesh ),
    ABI_INTERFACE( IVertexBuffer, kVertexBuffer ),
    ABI_INTERFACE( IIndexBuffer, kIndexBuffer ),
    ABI_INTERFACE( IMaterialSystemHardwareConfig, kHardwareConfig ),
    ABI_INTERFACE( IColorCorrectionSystem, kColorCorrectionSystem ),
    ABI_INTERFACE( IShaderSystem, kShaderSystem ),
    ABI_INTERFACE( IShaderUtil, kShaderUtil ),
    ABI_INTERFACE( IShaderDLLInternal, kShaderDLLInternal ),
    ABI_INTERFACE( IShaderInit, kShaderInit ),
    ABI_INTERFACE( IMaterialProxy, kMaterialProxy ),
    ABI_INTERFACE( ITextureCompositor, kTextureCompositor ),
    ABI_INTERFACE( IMorph, kMorph ),
    ABI_INTERFACE( ICallQueue, kCallQueue ),
    ABI_INTERFACE( IVTFTexture, kVTFTexture ),
    ABI_INTERFACE( IShader, kShader ),
    ABI_INTERFACE( ICvar, kCvar ),
};

// VMaterialSystem080 and 082 alias the same SDK object; VMaterialSystemConfig002 is plain data.
constexpr const char *kFactoryNames[] = {
    "VMaterialSystem082",
    "VMaterialSystem080",
    "VMaterialSystemStub001",
    "VMaterialSystemConfig002",
    "MaterialSystemHardwareConfig012",
    "ShaderSystem002",
    "ShaderDLL004",
    "COLORCORRECTION_VERSION_1",
    "VEngineCvar004",
    "replace_proxy_IMaterialProxy003",
};
} // namespace

extern "C" __declspec( dllexport ) bool RendererShim_UsesOwnedMaterialSystem()
{
	return materialsystem_mod::OwnedBringUpRequested();
}

extern "C" __declspec( dllexport ) HMODULE RendererShim_Init()
{
	static const HMODULE stock = []
	{
		HMODULE material = AbiInitialize( L"materialsystem", kInterfaces, _countof( kInterfaces ),
			kFactoryNames, _countof( kFactoryNames ) );
		if ( !material || AbiObserve( GetModuleHandleW( L"vstdlib.dll" ) ) )
			return material;
		FreeLibrary( material );
		return static_cast<HMODULE>( nullptr );
	}();
	return stock;
}

extern "C" __declspec( dllexport ) bool RendererShim_ObserveBackend( HMODULE backend )
{
	return AbiObserve( backend );
}

extern "C" __declspec( dllexport ) void *CreateInterface( const char *pName, int *pResult )
{
	if ( materialsystem_mod::OwnedBringUpRequested() )
		return materialsystem_mod::CreateOwnedInterface( pName, pResult );
	if ( RendererShim_Init() )
		return AbiCreateInterface( pName, pResult, _ReturnAddress() );
	if ( pResult )
		*pResult = IFACE_FAILED;
	return nullptr;
}
