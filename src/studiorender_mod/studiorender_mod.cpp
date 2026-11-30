// Serve IStudioRender from the SDK image so native cutout and bone-limit patches still target it.
#include "../materialsystem/mod_impl/abi_surface.h"
#include <intrin.h>

namespace
{
// MSVC primary vtable order from IAppSystem and IStudioRender in public/istudiorender.h.
constexpr const char *kStudioRender[] = {
    "Connect",
    "Disconnect",
    "QueryInterface",
    "Init",
    "Shutdown",
    "BeginFrame",
    "EndFrame",
    "Mat_Stub",
    "UpdateConfig",
    "GetCurrentConfig",
    "LoadModel",
    "UnloadModel",
    "RefreshStudioHdr",
    "SetEyeViewTarget",
    "GetNumAmbientLightSamples",
    "GetAmbientLightDirections",
    "SetAmbientLightColors(Vector)",
    "SetAmbientLightColors(Vector4D)",
    "SetLocalLights",
    "SetViewState",
    "LockFlexWeights",
    "UnlockFlexWeights",
    "LockBoneMatrices",
    "UnlockBoneMatrices",
    "GetNumLODs",
    "GetLODSwitchValue",
    "SetLODSwitchValue",
    "SetColorModulation",
    "SetAlphaModulation",
    "DrawModel",
    "DrawModelStaticProp",
    "DrawStaticPropDecals",
    "DrawStaticPropShadows",
    "ForcedMaterialOverride",
    "CreateDecalList",
    "DestroyDecalList",
    "AddDecal",
    "ComputeLighting",
    "ComputeLightingConstDirectional",
    "AddShadow",
    "ClearAllShadows",
    "ComputeModelLod",
    "GetPerfStats",
    "GetTriangles",
    "GetMaterialList",
    "GetMaterialListFromBodyAndSkin",
    "DrawModelArray",
    "GetMaterialOverride",
};
constexpr AbiInterface kInterfaces[] = { ABI_INTERFACE( IStudioRender, kStudioRender ) };
constexpr const char *kFactoryNames[] = { "VStudioRender025" };
} // namespace

extern "C" __declspec( dllexport ) HMODULE RendererShim_Init()
{
	static const HMODULE stock = AbiInitialize( L"studiorender", kInterfaces, _countof( kInterfaces ),
	    kFactoryNames, _countof( kFactoryNames ) );
	return stock;
}

extern "C" __declspec( dllexport ) void *CreateInterface( const char *pName, int *pResult )
{
	if ( RendererShim_Init() )
		return AbiCreateInterface( pName, pResult, _ReturnAddress() );
	if ( pResult )
		*pResult = IFACE_FAILED;
	return nullptr;
}
