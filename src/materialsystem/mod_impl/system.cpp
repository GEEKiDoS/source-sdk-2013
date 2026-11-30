// Own the material app system, DX12 device and lifecycle transactions.
#include "mod_core.h"
#include "mod_queue.h"
#include "filesystem.h"
#include "materialsystem/materialsystem_config.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "shaderapi/IShaderDevice.h"
#include "shaderapi/ishadershadow.h"
#include "tier0/icommandline.h"
#include "tier0/tslist.h"
#include "tier1/convar.h"
#include "tier1/utlvector.h"

#include <windows.h>
#include <shellapi.h>

MaterialSystem_Config_t g_config;
uint32 g_nDebugVarsSignature = 0;
int g_FrameNum = 0;
IShaderAPI *g_pShaderAPI = nullptr;
IShaderDeviceMgr *g_pShaderDeviceMgr = nullptr;
IShaderDevice *g_pShaderDevice = nullptr;
IShaderShadow *g_pShaderShadow = nullptr;
IColorCorrectionSystem *g_pColorCorrectionSystem = nullptr;
IShaderUtil *g_pShaderUtil = nullptr;

// Bind the tier services needed by this host. The tier1 loader/connection objects own their own
// CreateInterface and cvar exports; linking them would replace the shim's factory and data forwarder.
ICvar *g_pCVar = nullptr;
IFileSystem *g_pFullFileSystem = nullptr;
IMaterialSystem *g_pMaterialSystem = nullptr;
IMaterialSystem *materials = nullptr;
IMaterialSystemHardwareConfig *g_pMaterialSystemHardwareConfig = nullptr;

// Remove each guard and its missing-package link bodies when the real package lands.
#define STAGE4_MISSING_MATERIALS
#define STAGE4_MISSING_SHADERS
#define STAGE4_MISSING_TEXTURES
#define STAGE4_MISSING_LIGHTMAPS
#define STAGE4_MISSING_CONTEXTS
#define STAGE4_MISSING_QUEUE

namespace materialsystem_mod
{
namespace
{
CMaterialSystem s_MaterialSystem;
CShaderUtil s_ShaderUtil;

// Main owns app/system state, config publication and callbacks. The immediate owner uses the
// published backend pointers/config only after a frame hand-off. Mode/restore calls quiesce replay.
CreateInterfaceFn s_AppFactory;
CreateInterfaceFn s_FileSystemFactory;
CreateInterfaceFn s_CvarFactory;
CreateInterfaceFn s_BackendFactory;
CreateInterfaceFn s_ModeFactory;
HMODULE s_BackendModule;
IShaderDynamicAPI *s_DynamicAPI;
IMaterialSystemHardwareConfig *s_HardwareCaps;
IMaterialProxyFactory *s_ProxyFactory;
CUtlVector<MaterialBufferReleaseFunc_t> s_ReleaseCallbacks;
CUtlVector<MaterialBufferRestoreFunc_t> s_RestoreCallbacks;
CTSQueue<uint32> s_ThreadEvents; // Device callbacks can come from any thread; main consumes at quiescence.
MaterialAdapterInfo_t s_AdapterInfo;
MaterialSystemHardwareIdentifier_t s_Identifier;
int s_Adapter;
int s_AdapterFlags;
int s_ServiceThread = -1;
MaterialThreadMode_t s_IdealMode = MATERIAL_SINGLE_THREADED;
MaterialThreadMode_t s_ActualMode = MATERIAL_SINGLE_THREADED;
bool s_AllowThreading;
#if defined( STAGE4_MISSING_QUEUE )
constexpr bool kQueueAvailable = false;
#else
constexpr bool kQueueAvailable = true;
#endif
bool s_CompatibleAPI = true;
bool s_Initialized;
bool s_MaterialsReady;
bool s_TexturesReady;
bool s_ShadersReady;
bool s_ContextsReady;
bool s_ModActive;
bool s_ModShadersReady;
bool s_Released;
bool s_DeviceSuspended;
bool s_EditorMode;
bool s_StubMode;
bool s_InFrame;

// A transaction is nested only by its own thread. The outer scope drains before changing actual
// mode or thread context, and transfers exactly one reference to/from the saved context.
thread_local int s_TransactionDepth;
thread_local MaterialThreadMode_t s_SavedMode;
thread_local IMatRenderContext *s_SavedContext;
thread_local bool s_ChangedContext;

class CMaterialTransaction
{
public:
	CMaterialTransaction() { BeginMaterialTransaction(); }

	~CMaterialTransaction() { EndMaterialTransaction(); }
};

class CDX12Host final : public IMaterialSystemDX12Host
{
public:
	void DrawMaterial( IMaterial *material, VertexCompressionType_t compression ) override
	{
		DrawMaterialPasses( *material, compression );
	}

	void BeginMaterialTransaction() override { materialsystem_mod::BeginMaterialTransaction(); }

	void EndMaterialTransaction() override { materialsystem_mod::EndMaterialTransaction(); }

	LightmapAtlasView BorrowLightmapAtlas() const override
	{
		Assert( s_TransactionDepth > 0 );
		return materialsystem_mod::BorrowLightmapAtlas();
	}
};

CDX12Host s_DX12Host;
ConVar mat_dxlevel( "mat_dxlevel", "0", 0 );
ConVar mat_queue_mode( "mat_queue_mode", "-1", FCVAR_ARCHIVE,
                       "Material queue mode: -1 = engine policy, 0 = immediate, 2 = queued renderer" );

#define MOD_CONFIG_VARS( FLAG, FIELD )                                                                     \
	FLAG( mat_vsync, "0", 0, MATSYS_VIDCFG_FLAGS_NO_WAIT_FOR_VSYNC, true )                                 \
	FLAG( mat_trilinear, "0", 0, MATSYS_VIDCFG_FLAGS_FORCE_TRILINEAR, false )                              \
	FLAG( mat_specular, "1", 0, MATSYS_VIDCFG_FLAGS_DISABLE_SPECULAR, true )                               \
	FLAG( mat_bumpmap, "1", 0, MATSYS_VIDCFG_FLAGS_DISABLE_BUMPMAP, true )                                 \
	FLAG( mat_phong, "1", 0, MATSYS_VIDCFG_FLAGS_DISABLE_PHONG, true )                                     \
	FLAG( mat_parallaxmap, "1", FCVAR_HIDDEN, MATSYS_VIDCFG_FLAGS_ENABLE_PARALLAX_MAPPING, false )         \
	FLAG( mat_reducefillrate, "0", 0, MATSYS_VIDCFG_FLAGS_REDUCE_FILLRATE, false )                         \
	FLAG( mat_forcehardwaresync, "1", 0, MATSYS_VIDCFG_FLAGS_FORCE_HWSYNC, false )                         \
	FIELD( mat_forceaniso, "1", FCVAR_ARCHIVE, int, m_nForceAnisotropicLevel )                             \
	FIELD( mat_picmip, "0", FCVAR_ARCHIVE, int, skipMipLevels )                                            \
	FIELD( mat_antialias, "0", FCVAR_ARCHIVE, int, m_nAASamples )                                          \
	FIELD( mat_aaquality, "0", FCVAR_ARCHIVE, int, m_nAAQuality )                                          \
	FIELD( mat_monitorgamma, "2.2", FCVAR_ARCHIVE, float, m_fMonitorGamma )                                \
	FIELD( mat_monitorgamma_tv_range_min, "16", 0, float, m_fGammaTVRangeMin )                             \
	FIELD( mat_monitorgamma_tv_range_max, "255", 0, float, m_fGammaTVRangeMax )                            \
	FIELD( mat_monitorgamma_tv_exp, "2.5", 0, float, m_fGammaTVExponent )                                  \
	FIELD( mat_monitorgamma_tv_enabled, "0", 0, bool, m_bGammaTVEnabled )                                  \
	FIELD( mat_slopescaledepthbias_normal, "0", FCVAR_CHEAT, float, m_SlopeScaleDepthBias_Normal )         \
	FIELD( mat_depthbias_normal, "0", FCVAR_CHEAT, float, m_DepthBias_Normal )                             \
	FIELD( mat_slopescaledepthbias_decal, "-0.5", FCVAR_CHEAT, float, m_SlopeScaleDepthBias_Decal )        \
	FIELD( mat_depthbias_decal, "-262144", FCVAR_CHEAT, float, m_DepthBias_Decal )                         \
	FIELD( mat_slopescaledepthbias_shadowmap, "0.5", FCVAR_CHEAT, float, m_SlopeScaleDepthBias_ShadowMap ) \
	FIELD( mat_depthbias_shadowmap, "262144", FCVAR_CHEAT, float, m_DepthBias_ShadowMap )                  \
	FIELD( mat_diffuse, "1", FCVAR_CHEAT, bool, bShowDiffuse )                                             \
	FIELD( mat_normalmaps, "0", FCVAR_CHEAT, bool, bShowNormalMap )                                        \
	FIELD( mat_showlowresimage, "0", FCVAR_CHEAT, bool, bShowLowResImage )                                 \
	FIELD( mat_measurefillrate, "0", FCVAR_CHEAT, bool, bMeasureFillRate )                                 \
	FIELD( mat_fillrate, "0", FCVAR_CHEAT, bool, bVisualizeFillRate )                                      \
	FIELD( mat_filterlightmaps, "1", 0, bool, bFilterLightmaps )                                           \
	FIELD( mat_filtertextures, "1", 0, bool, bFilterTextures )                                             \
	FIELD( mat_mipmaptextures, "1", 0, bool, bMipMapTextures )                                             \
	FIELD( mat_showmiplevels, "0", FCVAR_CHEAT, char, nShowMipLevels )                                     \
	FIELD( mat_reversedepth, "0", FCVAR_CHEAT, bool, bReverseDepth )                                       \
	FIELD( mat_bufferprimitives, "1", 0, bool, bBufferPrimitives )                                         \
	FIELD( mat_drawflat, "0", FCVAR_CHEAT, bool, bDrawFlat )                                               \
	FIELD( mat_softwarelighting, "0", 0, bool, bSoftwareLighting )                                         \
	FIELD( mat_proxy, "0", FCVAR_CHEAT, unsigned char, proxiesTestMode )                                   \
	FIELD( mat_norendering, "0", FCVAR_CHEAT, bool, m_bSuppressRendering )                                 \
	FIELD( mat_compressedtextures, "1", 0, bool, bCompressedTextures )                                     \
	FIELD( mat_fastspecular, "1", 0, bool, bShowSpecular )                                                 \
	FIELD( mat_fullbright, "0", FCVAR_CHEAT, unsigned char, nFullbright )                                  \
	FIELD( mat_fastnobump, "0", FCVAR_CHEAT, bool, m_bFastNoBump )                                         \
	FIELD( mat_motion_blur_enabled, "0", FCVAR_ARCHIVE, bool, m_bMotionBlur )                              \
	FIELD( mat_supportflashlight, "-1", FCVAR_HIDDEN, bool, m_bSupportFlashlight )                         \
	FIELD( r_flashlightdepthtexture, "1", 0, bool, m_bShadowDepthTexture )

#define CONFIG_FLAG( name, initial, flags, bit, inverted ) ConVar name( #name, initial, flags );
#define CONFIG_FIELD( name, initial, flags, type, member ) ConVar name( #name, initial, flags );
MOD_CONFIG_VARS( CONFIG_FLAG, CONFIG_FIELD )
#undef CONFIG_FIELD
#undef CONFIG_FLAG

bool ConfigValue( const ConVar &var, bool )
{
	return var.GetBool();
}

int ConfigValue( const ConVar &var, int )
{
	return var.GetInt();
}

float ConfigValue( const ConVar &var, float )
{
	return var.GetFloat();
}

char ConfigValue( const ConVar &var, char )
{
	return static_cast<char>( var.GetInt() );
}

unsigned char ConfigValue( const ConVar &var, unsigned char )
{
	return static_cast<unsigned char>( var.GetInt() );
}

void ReadConfig( MaterialSystem_Config_t &config )
{
#define CONFIG_FLAG( name, initial, flags, bit, inverted ) config.SetFlag( bit, name.GetBool() != inverted );
#define CONFIG_FIELD( name, initial, flags, type, member ) config.member = ConfigValue( name, static_cast<type>( 0 ) );
	MOD_CONFIG_VARS( CONFIG_FLAG, CONFIG_FIELD )
#undef CONFIG_FIELD
#undef CONFIG_FLAG
	config.SetFlag( MATSYS_VIDCFG_FLAGS_ENABLE_HDR, HardwareCaps().GetHDREnabled() );
}

void WriteConfig( const MaterialSystem_Config_t &config )
{
#define CONFIG_FLAG( name, initial, flags, bit, inverted ) \
	name.SetValue( ( ( config.m_Flags & bit ) != 0 ) != inverted );
#define CONFIG_FIELD( name, initial, flags, type, member ) name.SetValue( config.member );
	MOD_CONFIG_VARS( CONFIG_FLAG, CONFIG_FIELD )
#undef CONFIG_FIELD
#undef CONFIG_FLAG
	mat_dxlevel.SetValue( config.dxSupportLevel );
}

#undef MOD_CONFIG_VARS

void NormalizeConfig( MaterialSystem_Config_t &config )
{
	config.dxSupportLevel = HardwareCaps().GetDXSupportLevel();
	config.m_nForceAnisotropicLevel =
	    clamp( config.m_nForceAnisotropicLevel, 1, HardwareCaps().MaximumAnisotropicLevel() );
	config.bCompressedTextures &= HardwareCaps().SupportsCompressedTextures();
	config.bEditMode = s_EditorMode;
}

ShaderDeviceInfo_t DeviceMode( const MaterialSystem_Config_t &config )
{
	const auto &video = config.m_VideoMode;
	ShaderDeviceInfo_t mode;
	mode.m_DisplayMode.m_nWidth = video.m_Width;
	mode.m_DisplayMode.m_nHeight = video.m_Height;
	mode.m_DisplayMode.m_Format = video.m_Format;
	mode.m_DisplayMode.m_nRefreshRateNumerator = video.m_RefreshRate;
	mode.m_DisplayMode.m_nRefreshRateDenominator = video.m_RefreshRate ? 1 : 0;
	mode.m_nBackBufferCount = 1;
	mode.m_nAASamples = Max( 1, config.m_nAASamples );
	mode.m_nAAQuality = config.m_nAAQuality;
	mode.m_nDXLevel = config.dxSupportLevel;
	mode.m_nWindowedSizeLimitWidth = static_cast<int>( config.m_WindowedSizeLimitWidth );
	mode.m_nWindowedSizeLimitHeight = static_cast<int>( config.m_WindowedSizeLimitHeight );
	mode.m_bWindowed = config.Windowed();
	mode.m_bResizing = config.Resizing();
	mode.m_bUseStencil = config.Stencil();
	mode.m_bLimitWindowedSize = config.LimitWindowedSize();
	mode.m_bWaitForVSync = config.WaitForVSync();
	mode.m_bScaleToOutputResolution = config.ScaleToOutputResolution();
	mode.m_bUsingMultipleWindows = config.UsingMultipleWindows();
	return mode;
}

MaterialVideoMode_t VideoMode( const ShaderDisplayMode_t &mode )
{
	const int hz = mode.m_nRefreshRateDenominator ? mode.m_nRefreshRateNumerator / mode.m_nRefreshRateDenominator : 0;
	return { mode.m_nWidth, mode.m_nHeight, mode.m_Format, hz };
}

bool ModeChanged( const MaterialSystem_Config_t &old, const MaterialSystem_Config_t &next )
{
	const auto &a = old.m_VideoMode;
	const auto &b = next.m_VideoMode;
	constexpr unsigned kModeFlags = MATSYS_VIDCFG_FLAGS_WINDOWED | MATSYS_VIDCFG_FLAGS_RESIZING |
	    MATSYS_VIDCFG_FLAGS_STENCIL | MATSYS_VIDCFG_FLAGS_NO_WAIT_FOR_VSYNC | MATSYS_VIDCFG_FLAGS_LIMIT_WINDOWED_SIZE |
	    MATSYS_VIDCFG_FLAGS_NO_WINDOW_BORDER | MATSYS_VIDCFG_FLAGS_USING_MULTIPLE_WINDOWS;
	return a.m_Width != b.m_Width || a.m_Height != b.m_Height || a.m_Format != b.m_Format ||
	    a.m_RefreshRate != b.m_RefreshRate || next.m_nAASamples != old.m_nAASamples ||
	    next.m_nAAQuality != old.m_nAAQuality || ( ( next.m_Flags ^ old.m_Flags ) & kModeFlags ) != 0 ||
	    next.m_WindowedSizeLimitWidth != old.m_WindowedSizeLimitWidth ||
	    next.m_WindowedSizeLimitHeight != old.m_WindowedSizeLimitHeight;
}

void ApplyGamma()
{
	g_pShaderDevice->SetHardwareGammaRamp( g_config.m_fMonitorGamma, g_config.m_fGammaTVRangeMin,
	                                       g_config.m_fGammaTVRangeMax, g_config.m_fGammaTVExponent,
	                                       g_config.m_bGammaTVEnabled );
}

bool GammaChanged( const MaterialSystem_Config_t &old, const MaterialSystem_Config_t &next )
{
	return old.m_fMonitorGamma != next.m_fMonitorGamma || old.m_fGammaTVRangeMin != next.m_fGammaTVRangeMin ||
	    old.m_fGammaTVRangeMax != next.m_fGammaTVRangeMax || old.m_fGammaTVExponent != next.m_fGammaTVExponent ||
	    old.m_bGammaTVEnabled != next.m_bGammaTVEnabled;
}

void TraceOwnedBoot( const char *message )
{
#if defined( DEV_BUILD )
	Msg( "MaterialSystem owned bring-up: %s\n", message );
	wchar_t directory[MAX_PATH];
	const DWORD length = GetEnvironmentVariableW( L"L4D2_ABI_SURFACE_DIR", directory, _countof( directory ) );
	if ( length && length + _countof( L"/owned_device_init.log" ) <= _countof( directory ) )
	{
		wchar_t path[MAX_PATH];
		if ( swprintf_s( path, L"%ls/owned_device_init.log", directory ) > 0 )
		{
			if ( FILE *log = _wfopen( path, L"a" ) )
			{
				fprintf( log, "MaterialSystem owned bring-up: %s\n", message );
				fclose( log );
			}
		}
	}
#else
	(void)message;
#endif
}

template <typename Interface>
Interface *GetInterface( CreateInterfaceFn factory, const char *name )
{
	return static_cast<Interface *>( factory( name, nullptr ) );
}

bool BindBackend( CreateInterfaceFn factory )
{
	g_pShaderDevice = GetInterface<IShaderDevice>( factory, SHADER_DEVICE_INTERFACE_VERSION );
	g_pShaderAPI = GetInterface<IShaderAPI>( factory, SHADERAPI_INTERFACE_VERSION );
	g_pShaderShadow = GetInterface<IShaderShadow>( factory, SHADERSHADOW_INTERFACE_VERSION );
	s_DynamicAPI = GetInterface<IShaderDynamicAPI>( factory, SHADERDYNAMIC_INTERFACE_VERSION );
	s_HardwareCaps =
	    GetInterface<IMaterialSystemHardwareConfig>( factory, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION );
	g_pMaterialSystemHardwareConfig = s_HardwareCaps;
	return g_pShaderDevice && g_pShaderAPI && g_pShaderShadow && s_DynamicAPI && s_HardwareCaps;
}

void *InterfaceResult( void *value, int *result )
{
	if ( result )
		*result = value ? IFACE_OK : IFACE_FAILED;
	return value;
}

void *CompatibilityFactory( const char *name, int *result )
{
	if ( void *value = s_FileSystemFactory( name, result ) )
		return value;
	return s_CvarFactory( name, result );
}

[[maybe_unused]] bool InitMaterialGraph()
{
	if ( !s_ContextsReady && !( s_ContextsReady = InitContexts() ) )
		return false;
	if ( !s_TexturesReady )
	{
		if ( !( s_TexturesReady = InitTextures() ) )
			return false;
		g_pColorCorrectionSystem = &ColorCorrectionInterface();
		g_pColorCorrectionSystem->Init();
		if ( s_AdapterFlags & MATERIAL_INIT_ALLOCATE_FULLSCREEN_TEXTURE )
			AllocateFullScreenTexture();
	}
	if ( !s_ShadersReady && !( s_ShadersReady = InitShaders( HostFactory ) ) )
		return false;
	if ( s_ModActive && !s_ModShadersReady && !( s_ModShadersReady = LoadModShaders( HostFactory ) ) )
		return false;
	if ( !s_MaterialsReady && !( s_MaterialsReady = InitMaterials() ) )
		return false;
	return true;
}

IMatRenderContext *CurrentContext()
{
	if ( IMatRenderContext *context = ThreadContext() )
		return context;
	return ImmediateContext();
}

void ConsumeDeviceEvents()
{
	uint32 event;
	while ( s_ThreadEvents.PopItem( &event ) )
	{
		switch ( event )
		{
		case SHADER_THREAD_RELEASE_RESOURCES:
		case SHADER_THREAD_OTHER_APP_START:
			s_MaterialSystem.ReleaseResources();
			break;
		case SHADER_THREAD_ACQUIRE_RESOURCES:
		case SHADER_THREAD_OTHER_APP_END:
			s_MaterialSystem.ReacquireResources();
			break;
		default:
		{
			CMaterialTransaction transaction;
			g_pShaderDevice->HandleThreadEvent( event );
			if ( event == SHADER_THREAD_RESET_RENDER_STATE && s_ContextsReady )
				ResetImmediateState();
			break;
		}
		}
	}
}

bool ApplyConfig( MaterialSystem_Config_t config, bool forceUpdate, bool writeConVars )
{
	NormalizeConfig( config );
	if ( !forceUpdate && !memcmp( &g_config, &config, sizeof( config ) ) )
		return false;
	CMaterialTransaction transaction;
	const MaterialSystem_Config_t previous = g_config;
	const bool hdrChanged = config.HDREnabled() != previous.HDREnabled();
	const bool depthChanged = config.ShadowDepthTexture() != previous.ShadowDepthTexture();
	const bool modeChanged = ModeChanged( previous, config );
	const bool lightmapsChanged =
	    forceUpdate || hdrChanged || depthChanged || config.bAllowCheats != previous.bAllowCheats;
	const bool texturesChanged = lightmapsChanged || config.skipMipLevels != previous.skipMipLevels ||
	    config.bCompressedTextures != previous.bCompressedTextures ||
	    config.nShowMipLevels != previous.nShowMipLevels || config.bShowLowResImage != previous.bShowLowResImage ||
	    config.bMipMapTextures != previous.bMipMapTextures;
	const bool materialsChanged = hdrChanged || depthChanged || config.UseSpecular() != previous.UseSpecular() ||
	    config.UseBumpmapping() != previous.UseBumpmapping() || config.UsePhong() != previous.UsePhong() ||
	    config.UseParallaxMapping() != previous.UseParallaxMapping() ||
	    config.ReduceFillrate() != previous.ReduceFillrate() ||
	    config.bSoftwareLighting != previous.bSoftwareLighting || config.proxiesTestMode != previous.proxiesTestMode ||
	    config.SupportFlashlight() != previous.SupportFlashlight();
	g_config = config;
	HardwareCaps().SetHDREnabled( config.HDREnabled() );
	if ( writeConVars )
		WriteConfig( config );
	if ( !g_pShaderDevice->IsUsingGraphics() )
		return false;

	if ( forceUpdate || config.bFilterLightmaps != previous.bFilterLightmaps )
		SetLightmapFiltering( config.bFilterLightmaps );
	if ( forceUpdate || config.m_nForceAnisotropicLevel != previous.m_nForceAnisotropicLevel )
		g_pShaderAPI->SetAnisotropicLevel( config.m_nForceAnisotropicLevel );
	if ( forceUpdate || config.ForceTrilinear() != previous.ForceTrilinear() ||
	     config.bFilterTextures != previous.bFilterTextures ||
	     config.m_nForceAnisotropicLevel != previous.m_nForceAnisotropicLevel )
		ResetTextureFiltering();
	if ( modeChanged )
		g_pShaderAPI->ChangeVideoMode( DeviceMode( config ) );
	if ( modeChanged || GammaChanged( previous, config ) )
		ApplyGamma();
	if ( texturesChanged && s_TexturesReady )
		s_MaterialSystem.ReloadTextures();
	if ( s_MaterialsReady )
	{
		if ( materialsChanged )
			s_MaterialSystem.ReloadMaterials( nullptr );
		else if ( forceUpdate || texturesChanged || config.bReverseDepth != previous.bReverseDepth ||
		          config.bNoTransparency != previous.bNoTransparency )
			RecomputeMaterialSnapshots();
	}
	return lightmapsChanged;
}

// The backend lives beside this module; don't search the SDK install or the process working directory.
HMODULE LoadBackend()
{
	HMODULE owner;
	const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
	if ( !GetModuleHandleExW( flags, reinterpret_cast<LPCWSTR>( &s_MaterialSystem ), &owner ) )
		return nullptr;
	wchar_t path[MAX_PATH];
	const DWORD length = GetModuleFileNameW( owner, path, _countof( path ) );
	if ( !length || length == _countof( path ) )
		return nullptr;
	wchar_t *file = wcsrchr( path, L'\\' );
	constexpr wchar_t kBackendName[] = L"shaderapidx12.dll";
	if ( !file || static_cast<size_t>( file + 1 - path ) + _countof( kBackendName ) > _countof( path ) )
		return nullptr;
	memcpy( file + 1, kBackendName, sizeof( kBackendName ) );
	return LoadLibraryExW( path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
}
} // namespace

CreateInterfaceFn ModuleFactory( CSysModule *module )
{
	if ( !module )
		return nullptr;
	return reinterpret_cast<CreateInterfaceFn>(
		GetProcAddress( reinterpret_cast<HMODULE>( module ), CREATEINTERFACE_PROCNAME ) );
}

bool OwnedBringUpRequested()
{
#if defined( DEV_BUILD )
	static const bool requested = []
	{
		int argc = 0;
		wchar_t **argv = CommandLineToArgvW( GetCommandLineW(), &argc );
		bool enabled = false;
		for ( int i = 1; i < argc; ++i )
			enabled |= wcscmp( argv[i], L"-ownedmaterialsystem" ) == 0;
		LocalFree( argv );
		return enabled;
	}();
	return requested;
#else
	return false;
#endif
}

CMaterialSystem &MaterialSystem()
{
	return s_MaterialSystem;
}

IShaderDynamicAPI &DynamicAPI()
{
	return *s_DynamicAPI;
}

IMaterialSystemHardwareConfig &HardwareCaps()
{
	return *s_HardwareCaps;
}

void *CreateOwnedInterface( const char *name, int *result )
{
	if ( !V_strcmp( name, MATERIAL_SYSTEM_INTERFACE_VERSION ) )
		return InterfaceResult( static_cast<IMaterialSystem *>( &s_MaterialSystem ), result );
	if ( !V_strcmp( name, MATERIALSYSTEM_CONFIG_VERSION ) )
		return InterfaceResult( &g_config, result );
	if ( !V_strcmp( name, SHADER_UTIL_INTERFACE_VERSION ) )
		return InterfaceResult( static_cast<IShaderUtil *>( &s_ShaderUtil ), result );
	if ( !V_strcmp( name, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION ) )
		return InterfaceResult( s_HardwareCaps, result );
	if ( !V_strcmp( name, CVAR_INTERFACE_VERSION ) )
		return InterfaceResult( g_pCVar, result );
	if ( !V_strcmp( name, kDX12HostVersion ) )
		return InterfaceResult( static_cast<IMaterialSystemDX12Host *>( &s_DX12Host ), result );
#if !defined( STAGE4_MISSING_SHADERS )
	if ( !V_strcmp( name, kShaderSystemVersion ) )
		return InterfaceResult( &ShaderSystemInterface(), result );
#endif
#if !defined( STAGE4_MISSING_TEXTURES )
	if ( !V_strcmp( name, COLORCORRECTION_INTERFACE_VERSION ) )
		return InterfaceResult( &ColorCorrectionInterface(), result );
#endif
	const CreateInterfaceFn factory = s_ModeFactory ? s_ModeFactory : s_BackendFactory;
	return factory ? factory( name, result ) : InterfaceResult( nullptr, result );
}

void *HostFactory( const char *name, int *result )
{
	if ( void *value = CreateOwnedInterface( name, result ) )
		return value;
	return s_AppFactory ? s_AppFactory( name, result ) : InterfaceResult( nullptr, result );
}

bool CMaterialSystem::Connect( CreateInterfaceFn factory )
{
	if ( !factory || !s_CompatibleAPI )
		return false;
	TraceOwnedBoot( "connecting application systems" );
	s_AppFactory = factory;
	s_BackendModule = LoadBackend();
	s_BackendFactory = ModuleFactory( reinterpret_cast<CSysModule *>( s_BackendModule ) );
	if ( !s_BackendFactory )
	{
		Warning( "MaterialSystem: could not load shaderapidx12.dll or its factory\n" );
		if ( s_BackendModule )
			FreeLibrary( s_BackendModule );
		s_BackendModule = nullptr;
		s_AppFactory = nullptr;
		return false;
	}
	g_pCVar = GetInterface<ICvar>( factory, CVAR_INTERFACE_VERSION );
	g_pFullFileSystem = GetInterface<IFileSystem>( factory, FILESYSTEM_INTERFACE_VERSION );
	if ( !g_pFullFileSystem || !g_pCVar )
	{
		Warning( "MaterialSystem: filesystem and cvar app systems are required\n" );
		Disconnect();
		return false;
	}
	ConVar_Register();
	g_pMaterialSystem = materials = this;
	g_pShaderUtil = &s_ShaderUtil;
	IShaderDeviceMgr *manager = GetInterface<IShaderDeviceMgr>( s_BackendFactory, SHADER_DEVICE_MGR_INTERFACE_VERSION );
	if ( !manager || !BindBackend( s_BackendFactory ) || !manager->Connect( HostFactory ) )
	{
		Warning( "MaterialSystem: could not connect the DX12 device manager\n" );
		Disconnect();
		return false;
	}
	g_pShaderDeviceMgr = manager;
	TraceOwnedBoot( "ShaderDeviceMgr001 connected to owned VShaderUtil001 and filesystem" );
	return true;
}

void CMaterialSystem::Disconnect()
{
	if ( s_Initialized )
		Shutdown();
	if ( g_pShaderDeviceMgr )
		g_pShaderDeviceMgr->Disconnect();
	g_pShaderDeviceMgr = nullptr;
	g_pShaderDevice = nullptr;
	g_pShaderAPI = nullptr;
	g_pShaderShadow = nullptr;
	g_pShaderUtil = nullptr;
	s_DynamicAPI = nullptr;
	s_HardwareCaps = nullptr;
	s_ModeFactory = nullptr;
	s_BackendFactory = nullptr;
	if ( s_BackendModule )
		FreeLibrary( s_BackendModule );
	s_BackendModule = nullptr;
	ConVar_Unregister();
	g_pCVar = nullptr;
	g_pFullFileSystem = nullptr;
	g_pMaterialSystem = materials = nullptr;
	g_pMaterialSystemHardwareConfig = nullptr;
	s_AppFactory = s_FileSystemFactory = s_CvarFactory = nullptr;
}

void *CMaterialSystem::QueryInterface( const char *name )
{
	return CreateOwnedInterface( name, nullptr );
}

InitReturnVal_t CMaterialSystem::Init()
{
	if ( !g_pShaderDeviceMgr || g_pShaderDeviceMgr->Init() != INIT_OK )
		return INIT_FAILED;
	if ( !g_pShaderDeviceMgr->SetAdapter( s_Adapter, s_AdapterFlags ) )
	{
		Warning( "MaterialSystem: DX12 adapter %d is not available\n", s_Adapter );
		return INIT_FAILED;
	}
	g_pShaderDeviceMgr->GetAdapterInfo( s_Adapter, s_AdapterInfo );
	s_Identifier = { s_AdapterInfo.m_pDriverName, s_AdapterInfo.m_VendorID, s_AdapterInfo.m_DeviceID };
	MathLib_Init();
	ReadConfig( g_config );
	NormalizeConfig( g_config );
	s_Initialized = true;
	TraceOwnedBoot( "DX12 device manager initialized; awaiting window mode" );
	return INIT_OK;
}

CreateInterfaceFn CMaterialSystem::Init( const char *shaderAPI, IMaterialProxyFactory *proxies,
                                         CreateInterfaceFn filesystem, CreateInterfaceFn cvars )
{
	SetShaderAPI( shaderAPI );
	s_FileSystemFactory = filesystem;
	s_CvarFactory = cvars ? cvars : ModuleFactory( reinterpret_cast<CSysModule *>( GetModuleHandleW( L"vstdlib.dll" ) ) );
	if ( !s_FileSystemFactory || !s_CvarFactory || !Connect( CompatibilityFactory ) )
		return nullptr;
	if ( Init() != INIT_OK )
	{
		Disconnect();
		return nullptr;
	}
	SetMaterialProxyFactory( proxies );
	return s_BackendFactory;
}

void CMaterialSystem::Shutdown()
{
	ShutdownQueue();
	s_ActualMode = MATERIAL_SINGLE_THREADED;
	if ( s_ContextsReady )
		ShutdownContexts();
	s_ContextsReady = false;
	ShutdownLightmaps();
	ModShutdown();
	if ( s_TexturesReady )
	{
		g_pColorCorrectionSystem->Shutdown();
		g_pColorCorrectionSystem = nullptr;
		ReleaseStandardTextures();
	}
	if ( s_ShadersReady )
		ShutdownShaders();
	if ( s_TexturesReady )
		ShutdownTextures();
	g_pShaderDeviceMgr->Shutdown();
	s_ReleaseCallbacks.RemoveAll();
	s_RestoreCallbacks.RemoveAll();
	uint32 event;
	while ( s_ThreadEvents.PopItem( &event ) )
	{
	}
	s_ShadersReady = s_TexturesReady = false;
	s_InFrame = s_Initialized = s_Released = s_DeviceSuspended = false;
	s_ModeFactory = nullptr;
}

void CMaterialSystem::SetShaderAPI( const char *shaderAPI )
{
	Assert( !s_Initialized );
	const char *name = shaderAPI ? V_UnqualifiedFileName( shaderAPI ) : "shaderapidx12";
	// Some 082 callers derive this name from the D3D9 compatibility enum. It is not a module selection.
	s_CompatibleAPI = !V_stricmp( name, "shaderapidx12" ) || !V_stricmp( name, "shaderapidx12.dll" ) ||
	    !V_stricmp( name, "shaderapidx9" ) || !V_stricmp( name, "shaderapidx9.dll" );
	if ( !s_CompatibleAPI )
		Warning( "MaterialSystem: unsupported shader API '%s' (owned host requires DX12)\n", shaderAPI );
}

void CMaterialSystem::SetAdapter( int adapter, int flags )
{
	Assert( !s_Initialized );
	s_Adapter = adapter;
	s_AdapterFlags = flags;
}

void CMaterialSystem::ModInit()
{
	s_ModActive = true;
	UpdateConfig( false );
	if ( s_ShadersReady )
	{
		CMaterialTransaction transaction;
		if ( !InitMaterialGraph() )
			Warning( "MaterialSystem: could not initialize the mounted material graph\n" );
	}
}

void CMaterialSystem::ModShutdown()
{
	CMaterialTransaction transaction;
	if ( s_MaterialsReady )
		ShutdownMaterials();
	s_MaterialsReady = false;
	if ( s_ModShadersReady )
		UnloadModShaders();
	s_ModShadersReady = s_ModActive = false;
	s_ProxyFactory = nullptr;
}

IMaterialSystemHardwareConfig *CMaterialSystem::GetHardwareConfig( const char *version, int *result )
{
	return static_cast<IMaterialSystemHardwareConfig *>( InterfaceResult(
	    !V_strcmp( version, MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION ) ? s_HardwareCaps : nullptr, result ) );
}

bool CMaterialSystem::UpdateConfig( bool forceUpdate )
{
	if ( g_pCVar->HasQueuedMaterialThreadConVarSets() )
	{
		CMaterialTransaction transaction;
		g_pCVar->ProcessQueuedMaterialThreadConVarSets();
	}
	MaterialSystem_Config_t config = g_config;
	ReadConfig( config );
	return ApplyConfig( config, forceUpdate, false );
}

bool CMaterialSystem::OverrideConfig( const MaterialSystem_Config_t &config, bool forceUpdate )
{
	return ApplyConfig( config, forceUpdate, true );
}

const MaterialSystem_Config_t &CMaterialSystem::GetCurrentConfigForVideoCard() const
{
	return g_config;
}

bool CMaterialSystem::GetRecommendedConfigurationInfo( int level, KeyValues *config )
{
	return g_pShaderDeviceMgr->GetRecommendedConfigurationInfo( s_Adapter, level, config );
}

int CMaterialSystem::GetDisplayAdapterCount() const
{
	return g_pShaderDeviceMgr->GetAdapterCount();
}

int CMaterialSystem::GetCurrentAdapter() const
{
	return s_Adapter;
}

void CMaterialSystem::GetDisplayAdapterInfo( int adapter, MaterialAdapterInfo_t &info ) const
{
	g_pShaderDeviceMgr->GetAdapterInfo( adapter, info );
}

int CMaterialSystem::GetModeCount( int adapter ) const
{
	return g_pShaderDeviceMgr->GetModeCount( adapter );
}

void CMaterialSystem::GetModeInfo( int adapter, int mode, MaterialVideoMode_t &info ) const
{
	ShaderDisplayMode_t shaderMode;
	g_pShaderDeviceMgr->GetModeInfo( &shaderMode, adapter, mode );
	info = VideoMode( shaderMode );
}

void CMaterialSystem::GetDisplayMode( MaterialVideoMode_t &mode ) const
{
	ShaderDisplayMode_t shaderMode;
	g_pShaderDeviceMgr->GetCurrentModeInfo( &shaderMode, s_Adapter );
	mode = VideoMode( shaderMode );
}

void CMaterialSystem::AddModeChangeCallBack( ModeChangeCallbackFunc_t func )
{
	g_pShaderDeviceMgr->AddModeChangeCallback( func );
}

void CMaterialSystem::RemoveModeChangeCallBack( ModeChangeCallbackFunc_t func )
{
	g_pShaderDeviceMgr->RemoveModeChangeCallback( func );
}

bool CMaterialSystem::SetMode( void *window, const MaterialSystem_Config_t &config )
{
	CMaterialTransaction transaction;
	if ( g_pShaderDevice->IsUsingGraphics() )
		ReleaseShaderObjects();
	MaterialSystem_Config_t previous = g_config;
	g_config = config;
	NormalizeConfig( g_config );
	CreateInterfaceFn factory = g_pShaderDeviceMgr->SetMode( window, s_Adapter, DeviceMode( g_config ) );
	if ( !factory || !BindBackend( factory ) )
	{
		g_config = previous;
		TraceOwnedBoot( "DX12 SetMode or interface binding failed" );
		return false;
	}
	s_ModeFactory = factory;

#if defined( STAGE4_MISSING_MATERIALS )
	int width, height;
	g_pShaderDevice->GetBackBufferDimensions( width, height );
	char text[192];
	V_snprintf(
	    text, sizeof( text ),
	    "native DX12 device ready: adapter %d, %dx%d; stopping before material initialization (package 2 absent)",
	    s_Adapter, width, height );
	TraceOwnedBoot( text );
	return false;
#else
	HardwareCaps().SetHDREnabled( g_config.HDREnabled() );
	WriteConfig( g_config );
	ApplyGamma();
	if ( !InitMaterialGraph() )
		return false;
	RestoreShaderObjects( factory, 0 );
	return true;
#endif
}

bool CMaterialSystem::SupportsMSAAMode( int mode )
{
	return g_pShaderAPI->SupportsMSAAMode( mode );
}

const MaterialSystemHardwareIdentifier_t &CMaterialSystem::GetVideoCardIdentifier() const
{
	return s_Identifier;
}

void CMaterialSystem::SpewDriverInfo() const
{
	g_pShaderDevice->SpewDriverInfo();
}

void CMaterialSystem::GetDXLevelDefaults( uint &maximum, uint &recommended )
{
	maximum = static_cast<uint>( s_AdapterInfo.m_nMaxDXSupportLevel );
	recommended = static_cast<uint>( s_AdapterInfo.m_nDXSupportLevel );
}

void CMaterialSystem::GetBackBufferDimensions( int &width, int &height ) const
{
	g_pShaderDevice->GetBackBufferDimensions( width, height );
}

ImageFormat CMaterialSystem::GetBackBufferFormat() const
{
	return g_pShaderDevice->GetBackBufferFormat();
}

bool CMaterialSystem::SupportsHDRMode( HDRType_t mode )
{
	return HardwareCaps().SupportsHDRMode( mode );
}

bool CMaterialSystem::AddView( void *window )
{
	CMaterialTransaction transaction;
	return g_pShaderDevice->AddView( window );
}

void CMaterialSystem::RemoveView( void *window )
{
	CMaterialTransaction transaction;
	g_pShaderDevice->RemoveView( window );
}

void CMaterialSystem::SetView( void *window )
{
	CMaterialTransaction transaction;
	g_pShaderDevice->SetView( window );
}

void CMaterialSystem::SetThreadMode( MaterialThreadMode_t mode, int serviceThread )
{
	s_IdealMode = mode;
	s_ServiceThread = serviceThread;
}

MaterialThreadMode_t CMaterialSystem::GetThreadMode()
{
	return s_ActualMode;
}

bool CMaterialSystem::IsRenderThreadSafe()
{
	return s_ActualMode == MATERIAL_SINGLE_THREADED ? ThreadInMainThread() : IsRenderOwner();
}

// The SDK method isn't a drain barrier; callers needing one use Lock or a result-producing context method.
void CMaterialSystem::ExecuteQueued() {}

bool CMaterialSystem::AllowThreading( bool allow, int serviceThread )
{
	const bool previous = s_AllowThreading;
	s_AllowThreading = kQueueAvailable && allow && CommandLine()->ParmValue( "-threads", 2 ) >= 2 &&
	    GetCPUInformation()->m_nPhysicalProcessors >= 2;
	SetThreadMode( s_AllowThreading ? MATERIAL_QUEUED_THREADED : MATERIAL_SINGLE_THREADED, serviceThread );
	return previous;
}

void BeginMaterialTransaction()
{
	Assert( ThreadInMainThread() || IsRenderOwner() );
	if ( s_TransactionDepth++ != 0 )
		return;
	s_SavedMode = s_ActualMode;
	if ( !ThreadInMainThread() && IsRenderOwner() )
		return; // Already replaying on the sole owner. Never join this thread or mutate the producer policy.
	if ( s_ActualMode == MATERIAL_QUEUED_THREADED )
		DrainQueuedPrefix();
	s_ActualMode = MATERIAL_SINGLE_THREADED;
	IMatRenderContext *immediate = ImmediateContext();
	if ( immediate && ThreadContext() != immediate )
	{
		immediate->AddRef();
		s_SavedContext = SetThreadContext( immediate );
		s_ChangedContext = true;
	}
}

void EndMaterialTransaction()
{
	Assert( s_TransactionDepth > 0 );
	if ( --s_TransactionDepth != 0 )
		return;
	if ( ThreadInMainThread() && s_SavedMode == MATERIAL_QUEUED_THREADED )
		FinishQueuedTransaction();
	if ( s_ChangedContext )
	{
		if ( IMatRenderContext *previous = SetThreadContext( s_SavedContext ) )
			previous->Release();
		s_SavedContext = nullptr;
		s_ChangedContext = false;
	}
	if ( ThreadInMainThread() )
		s_ActualMode = s_SavedMode;
}

MaterialLock_t CMaterialSystem::Lock()
{
	BeginMaterialTransaction();
	return reinterpret_cast<MaterialLock_t>( &s_TransactionDepth );
}

void CMaterialSystem::Unlock( MaterialLock_t token )
{
	Assert( token == reinterpret_cast<MaterialLock_t>( &s_TransactionDepth ) );
	(void)token;
	EndMaterialTransaction();
}

IMatRenderContext *CMaterialSystem::GetRenderContext()
{
	IMatRenderContext *context = CurrentContext();
	if ( context )
		context->AddRef();
	return context;
}

IMatRenderContext *CMaterialSystem::CreateRenderContext( MaterialContextType_t type )
{
#if defined( STAGE4_MISSING_QUEUE )
	( void )type;
	return nullptr;
#else
	return type == MATERIAL_QUEUED_CONTEXT ? CreateQueuedContext() : nullptr;
#endif
}

IMatRenderContext *CMaterialSystem::SetRenderContext( IMatRenderContext *context )
{
	if ( context )
		context->AddRef();
	return SetThreadContext( context );
}

void ReplayBeginFrame( float frameTime )
{
	if ( g_config.ForceHWSync() )
		g_pShaderAPI->ForceHardwareSync();
	++g_FrameNum;
	g_nDebugVarsSignature =
	    ( static_cast<uint32>( g_config.UseSpecular() ) | ( static_cast<uint32>( g_config.bShowNormalMap ) << 1 ) |
	      ( static_cast<uint32>( g_config.nFullbright ) << 2 ) |
	      ( static_cast<uint32>( g_config.m_bFastNoBump ) << 4 ) )
	    << 24;
	g_pShaderAPI->BeginFrame();
	SetImmediateFrameTime( frameTime );
	ImmediateContext()->SetToneMappingScaleLinear( Vector( 1.0f, 1.0f, 1.0f ) );
}

void ReplayEndFrame()
{
	g_pShaderAPI->EndFrame();
}

void ReplayPresent()
{
	g_pShaderAPI->FlushBufferedPrimitives();
	g_pShaderDevice->Present();
}

void CMaterialSystem::BeginFrame( float frameTime )
{
	if ( !ThreadInMainThread() || s_InFrame )
		return;
	ConsumeDeviceEvents();
	if ( s_TexturesReady )
		UpdateTextureStreaming();
	const int requested = mat_queue_mode.GetInt();
	const int chosen = requested == -1 ? static_cast<int>( s_IdealMode ) : requested;
	const bool queued = chosen == MATERIAL_QUEUED_THREADED && s_AllowThreading && g_pShaderDevice->IsUsingGraphics();
	const MaterialThreadMode_t nextMode = queued ? MATERIAL_QUEUED_THREADED : MATERIAL_SINGLE_THREADED;
	if ( nextMode != s_ActualMode )
	{
		if ( !queued )
		{
			DrainQueuedPrefix();
			if ( IMatRenderContext *previous = SetRenderContext( ImmediateContext() ) )
				previous->Release();
		}
		s_ActualMode = nextMode;
	}
	s_InFrame = true;
	if ( queued )
	{
		BeginQueuedFrame( s_ActualMode, s_ServiceThread, frameTime );
		void *payload = AppendPacket( ProducerFrame(), PacketTag::BeginFrame, sizeof( packet::Float ) );
		new ( payload ) packet::Float{ frameTime };
	}
	else
		ReplayBeginFrame( frameTime );
}

void CMaterialSystem::EndFrame()
{
	if ( !ThreadInMainThread() || !s_InFrame )
		return;
	if ( s_ActualMode == MATERIAL_QUEUED_THREADED )
	{
		AppendPacket( ProducerFrame(), PacketTag::EndFrame, 0 );
		SealQueuedFrame();
	}
	else
		ReplayEndFrame();
	s_InFrame = false;
}

bool CMaterialSystem::IsInFrame() const
{
	return s_InFrame;
}

void CMaterialSystem::Flush( bool hardware )
{
	CurrentContext()->Flush( hardware );
}

void CMaterialSystem::SwapBuffers()
{
	if ( s_ActualMode != MATERIAL_QUEUED_THREADED || IsRenderOwner() )
	{
		ReplayPresent();
		return;
	}
	QueuePresent();
	if ( !s_InFrame )
	{
		// Loading-screen presents must not wait for the first game frame.
		CMaterialTransaction transaction;
	}
}

void CMaterialSystem::ClearBuffers( bool color, bool depth, bool stencil )
{
	CurrentContext()->ClearBuffers( color, depth, stencil );
}

void CMaterialSystem::EvictManagedResources()
{
	CMaterialTransaction transaction;
	g_pShaderDevice->HandleThreadEvent( SHADER_THREAD_EVICT_RESOURCES );
}

void HandleShaderThreadEvent( uint32 event )
{
	s_ThreadEvents.PushItem( event );
}

void ReleaseShaderObjects()
{
	CMaterialTransaction transaction;
	if ( s_Released )
		return;
	s_Released = true;
	g_pShaderAPI->FlushBufferedPrimitives();
	if ( s_ContextsReady )
		ReleaseContextResources();
	if ( s_TexturesReady )
	{
		g_pColorCorrectionSystem->ReleaseTextures();
		ReleaseTextureResources();
		ReleaseStandardTextures();
	}
	ReleaseLightmapPages();
	for ( auto release : s_ReleaseCallbacks )
		release();
}

void RestoreShaderObjects( CreateInterfaceFn factory, int changeFlags )
{
	CMaterialTransaction transaction;
	if ( factory )
	{
		if ( !BindBackend( factory ) )
			Error( "MaterialSystem: DX12 restore factory omitted a required interface\n" );
		s_ModeFactory = factory;
	}
	g_pShaderAPI->SetAnisotropicLevel( g_config.m_nForceAnisotropicLevel );
	if ( s_TexturesReady )
	{
		RestoreRenderTargets();
		RestoreStandardTextures();
		g_pColorCorrectionSystem->RestoreTextures();
	}
	RestoreLightmapPages();
	if ( s_ContextsReady )
		RestoreContextResources();
	for ( auto restore : s_RestoreCallbacks )
		restore( changeFlags );
	if ( s_TexturesReady )
		RestoreNonRenderTargetTextures();
	s_Released = false;
}

void CMaterialSystem::ReleaseResources()
{
	CMaterialTransaction transaction;
	if ( s_DeviceSuspended )
		return;
	ReleaseShaderObjects();
	g_pShaderDevice->ReleaseResources();
	s_DeviceSuspended = true;
}

void CMaterialSystem::ReacquireResources()
{
	CMaterialTransaction transaction;
	if ( !s_DeviceSuspended )
		return;
	g_pShaderDevice->ReacquireResources();
	RestoreShaderObjects( s_ModeFactory, 0 );
	s_DeviceSuspended = false;
}

void CMaterialSystem::AddReleaseFunc( MaterialBufferReleaseFunc_t func )
{
	if ( s_ReleaseCallbacks.Find( func ) == s_ReleaseCallbacks.InvalidIndex() )
		s_ReleaseCallbacks.AddToTail( func );
}

void CMaterialSystem::RemoveReleaseFunc( MaterialBufferReleaseFunc_t func )
{
	s_ReleaseCallbacks.FindAndRemove( func );
}

void CMaterialSystem::AddRestoreFunc( MaterialBufferRestoreFunc_t func )
{
	if ( s_RestoreCallbacks.Find( func ) == s_RestoreCallbacks.InvalidIndex() )
		s_RestoreCallbacks.AddToTail( func );
}

void CMaterialSystem::RemoveRestoreFunc( MaterialBufferRestoreFunc_t func )
{
	s_RestoreCallbacks.FindAndRemove( func );
}

void CMaterialSystem::ResetTempHWMemory( bool exitingLevel )
{
	CMaterialTransaction transaction;
	g_pShaderAPI->DestroyVertexBuffers( exitingLevel );
	ResetTempRenderTargets();
}

void CMaterialSystem::HandleDeviceLost()
{
	CMaterialTransaction transaction;
	g_pShaderAPI->HandleDeviceLost();
}

IMaterialProxyFactory *CMaterialSystem::GetMaterialProxyFactory()
{
	return s_ProxyFactory;
}

void CMaterialSystem::SetMaterialProxyFactory( IMaterialProxyFactory *factory )
{
	if ( factory == s_ProxyFactory )
		return;
	CMaterialTransaction transaction;
	s_ProxyFactory = factory;
	if ( s_MaterialsReady )
		RebindMaterialProxies();
}

void CMaterialSystem::EnableEditorMaterials()
{
	s_EditorMode = true;
}

void CMaterialSystem::SetInStubMode( bool stub )
{
	s_StubMode = stub;
}

bool CMaterialSystem::IsInStubMode() const
{
	return s_StubMode;
}

bool CMaterialSystem::InEditorMode() const
{
	return s_EditorMode;
}

bool CMaterialSystem::UsingFastClipping()
{
	return HardwareCaps().UseFastClipping() || HardwareCaps().MaxUserClipPlanes() < 1;
}

int CMaterialSystem::StencilBufferBits()
{
	return HardwareCaps().StencilBufferBits();
}

bool CMaterialSystem::SupportsShadowDepthTextures()
{
	return g_pShaderAPI->SupportsShadowDepthTextures();
}

ImageFormat CMaterialSystem::GetShadowDepthTextureFormat()
{
	return g_pShaderAPI->GetShadowDepthTextureFormat();
}

bool CMaterialSystem::SupportsFetch4()
{
	return HardwareCaps().SupportsFetch4();
}

bool CMaterialSystem::SupportsCSAAMode( int samples, int quality )
{
	return g_pShaderAPI->SupportsCSAAMode( samples, quality );
}

ImageFormat CMaterialSystem::GetNullTextureFormat()
{
	return g_pShaderAPI->GetNullTextureFormat();
}

void CMaterialSystem::CompactMemory()
{
	CMaterialTransaction transaction;
	if ( s_MaterialsReady )
		UncacheUnusedMaterials( false );
	g_pShaderDevice->HandleThreadEvent( SHADER_THREAD_EVICT_RESOURCES );
}

void CMaterialSystem::ReloadFilesInList( IFileList *files )
{
	if ( !files )
		return;
	CMaterialTransaction transaction;
	if ( s_TexturesReady )
		ReloadTextureFiles( *files );
	if ( s_MaterialsReady )
		ReloadMaterialFiles( *files );
}

char *CMaterialSystem::GetDisplayDeviceName() const
{
	return g_pShaderDevice->GetDisplayDeviceName();
}

RenderBackend_t CMaterialSystem::GetRenderBackend() const
{
	return RENDER_BACKEND_D3D9;
}

// Device-only bring-up linkage. No missing slot is forwarded to the SDK or reports successful work.
namespace
{
[[maybe_unused, noreturn]] void MissingPackage( const char *operation )
{
	TraceOwnedBoot( operation );
	Error( "MaterialSystem: %s requires a stage-4 package not linked into this bring-up build\n", operation );
	abort();
}
} // namespace

#if defined( STAGE4_MISSING_MATERIALS )
void CMaterialSystem::DebugPrintUsedMaterials( const char *, bool )
{
	MissingPackage( "DebugPrintUsedMaterials" );
}

void CMaterialSystem::ToggleSuppressMaterial( char const * )
{
	MissingPackage( "ToggleSuppressMaterial" );
}

void CMaterialSystem::ToggleDebugMaterial( char const * )
{
	MissingPackage( "ToggleDebugMaterial" );
}

void CMaterialSystem::UncacheAllMaterials()
{
	MissingPackage( "UncacheAllMaterials" );
}

void CMaterialSystem::UncacheUnusedMaterials( bool )
{
	MissingPackage( "UncacheUnusedMaterials" );
}

void CMaterialSystem::CacheUsedMaterials()
{
	MissingPackage( "CacheUsedMaterials" );
}

void CMaterialSystem::ReloadMaterials( const char * )
{
	MissingPackage( "ReloadMaterials" );
}

IMaterial *CMaterialSystem::CreateMaterial( const char *, KeyValues * )
{
	MissingPackage( "CreateMaterial" );
}

IMaterial *CMaterialSystem::FindMaterial( char const *, const char *, bool, const char * )
{
	MissingPackage( "FindMaterial" );
}

bool CMaterialSystem::IsMaterialLoaded( char const * )
{
	MissingPackage( "IsMaterialLoaded" );
}

MaterialHandle_t CMaterialSystem::FirstMaterial() const
{
	MissingPackage( "FirstMaterial" );
}

MaterialHandle_t CMaterialSystem::NextMaterial( MaterialHandle_t ) const
{
	MissingPackage( "NextMaterial" );
}

MaterialHandle_t CMaterialSystem::InvalidMaterial() const
{
	MissingPackage( "InvalidMaterial" );
}

IMaterial *CMaterialSystem::GetMaterial( MaterialHandle_t ) const
{
	MissingPackage( "GetMaterial" );
}

int CMaterialSystem::GetNumMaterials() const
{
	MissingPackage( "GetNumMaterials" );
}

IMaterial *CMaterialSystem::FindProceduralMaterial( const char *, const char *, KeyValues * )
{
	MissingPackage( "FindProceduralMaterial" );
}

IMaterial *CMaterialSystem::FindMaterialEx( char const *, const char *, int, bool, const char * )
{
	MissingPackage( "FindMaterialEx" );
}

bool InitMaterials()
{
	MissingPackage( "InitMaterials" );
}

void ShutdownMaterials()
{
	MissingPackage( "ShutdownMaterials" );
}

void RecomputeMaterialSnapshots()
{
	MissingPackage( "RecomputeMaterialSnapshots" );
}

void RebindMaterialProxies()
{
	MissingPackage( "RebindMaterialProxies" );
}

void ReloadMaterialFiles( IFileList & )
{
	MissingPackage( "ReloadMaterialFiles" );
}

#endif

#if defined( STAGE4_MISSING_SHADERS )
int CMaterialSystem::ShaderCount() const
{
	MissingPackage( "ShaderCount" );
}

int CMaterialSystem::GetShaders( int, int, IShader ** ) const
{
	MissingPackage( "GetShaders" );
}

int CMaterialSystem::ShaderFlagCount() const
{
	MissingPackage( "ShaderFlagCount" );
}

const char *CMaterialSystem::ShaderFlagName( int ) const
{
	MissingPackage( "ShaderFlagName" );
}

void CMaterialSystem::GetShaderFallback( const char *, char *, int )
{
	MissingPackage( "GetShaderFallback" );
}

bool InitShaders( CreateInterfaceFn )
{
	MissingPackage( "InitShaders" );
}

void ShutdownShaders()
{
	MissingPackage( "ShutdownShaders" );
}

bool LoadModShaders( CreateInterfaceFn )
{
	MissingPackage( "LoadModShaders" );
}

void UnloadModShaders()
{
	MissingPackage( "UnloadModShaders" );
}

void DrawMaterialPasses( IMaterial &, VertexCompressionType_t )
{
	MissingPackage( "DrawMaterialPasses" );
}

#endif

#if defined( STAGE4_MISSING_TEXTURES )
void CMaterialSystem::DebugPrintUsedTextures()
{
	MissingPackage( "DebugPrintUsedTextures" );
}

void CMaterialSystem::ReloadTextures()
{
	MissingPackage( "ReloadTextures" );
}

void CMaterialSystem::SetAsyncTextureLoadCache( void * )
{
	MissingPackage( "SetAsyncTextureLoadCache" );
}

ITexture *CMaterialSystem::FindTexture( char const *, const char *, bool, int )
{
	MissingPackage( "FindTexture" );
}

bool CMaterialSystem::IsTextureLoaded( char const * ) const
{
	MissingPackage( "IsTextureLoaded" );
}

ITexture *CMaterialSystem::CreateProceduralTexture( const char *, const char *, int, int, ImageFormat, int )
{
	MissingPackage( "CreateProceduralTexture" );
}

void CMaterialSystem::BeginRenderTargetAllocation()
{
	MissingPackage( "BeginRenderTargetAllocation" );
}

void CMaterialSystem::EndRenderTargetAllocation()
{
	MissingPackage( "EndRenderTargetAllocation" );
}

ITexture *CMaterialSystem::CreateRenderTargetTexture( int, int, RenderTargetSizeMode_t, ImageFormat,
                                                      MaterialRenderTargetDepth_t )
{
	MissingPackage( "CreateRenderTargetTexture" );
}

ITexture *CMaterialSystem::CreateNamedRenderTargetTextureEx( const char *, int, int, RenderTargetSizeMode_t,
                                                             ImageFormat, MaterialRenderTargetDepth_t, unsigned int,
                                                             unsigned int )
{
	MissingPackage( "CreateNamedRenderTargetTextureEx" );
}

ITexture *CMaterialSystem::CreateNamedRenderTargetTexture( const char *, int, int, RenderTargetSizeMode_t, ImageFormat,
                                                           MaterialRenderTargetDepth_t, bool, bool )
{
	MissingPackage( "CreateNamedRenderTargetTexture" );
}

ITexture *CMaterialSystem::CreateNamedRenderTargetTextureEx2( const char *, int, int, RenderTargetSizeMode_t,
                                                              ImageFormat, MaterialRenderTargetDepth_t, unsigned int,
                                                              unsigned int )
{
	MissingPackage( "CreateNamedRenderTargetTextureEx2" );
}

void CMaterialSystem::AddTextureAlias( const char *, const char * )
{
	MissingPackage( "AddTextureAlias" );
}

void CMaterialSystem::RemoveTextureAlias( const char * )
{
	MissingPackage( "RemoveTextureAlias" );
}

void CMaterialSystem::SetExcludedTextures( const char * )
{
	MissingPackage( "SetExcludedTextures" );
}

void CMaterialSystem::UpdateExcludedTextures()
{
	MissingPackage( "UpdateExcludedTextures" );
}

void ReloadTextureFiles( IFileList & )
{
	MissingPackage( "ReloadTextureFiles" );
}

void UpdateTextureStreaming()
{
	MissingPackage( "UpdateTextureStreaming" );
}

void AllocateFullScreenTexture()
{
	MissingPackage( "AllocateFullScreenTexture" );
}

void CMaterialSystem::SetRenderTargetFrameBufferSizeOverrides( int, int )
{
	MissingPackage( "SetRenderTargetFrameBufferSizeOverrides" );
}

void CMaterialSystem::GetRenderTargetFrameBufferDimensions( int &, int & )
{
	MissingPackage( "GetRenderTargetFrameBufferDimensions" );
}

ITexture *CMaterialSystem::CreateTextureFromBits( int, int, int, ImageFormat, int, byte * )
{
	MissingPackage( "CreateTextureFromBits" );
}

void CMaterialSystem::OverrideRenderTargetAllocation( bool )
{
	MissingPackage( "OverrideRenderTargetAllocation" );
}

ITextureCompositor *CMaterialSystem::NewTextureCompositor( int, int, const char *, int, uint64, KeyValues *, uint32 )
{
	MissingPackage( "NewTextureCompositor" );
}

void CMaterialSystem::AsyncFindTexture( const char *, const char *, IAsyncTextureOperationReceiver *, void *, bool,
                                        int )
{
	MissingPackage( "AsyncFindTexture" );
}

ITexture *CMaterialSystem::CreateNamedTextureFromBitsEx( const char *, const char *, int, int, int, ImageFormat, int,
                                                         byte *, int )
{
	MissingPackage( "CreateNamedTextureFromBitsEx" );
}

bool CMaterialSystem::AddTextureCompositorTemplate( const char *, KeyValues *, int )
{
	MissingPackage( "AddTextureCompositorTemplate" );
}

bool CMaterialSystem::VerifyTextureCompositorTemplates()
{
	MissingPackage( "VerifyTextureCompositorTemplates" );
}

void CMaterialSystem::SuspendTextureStreaming()
{
	MissingPackage( "SuspendTextureStreaming" );
}

void CMaterialSystem::ResumeTextureStreaming()
{
	MissingPackage( "ResumeTextureStreaming" );
}

bool InitTextures()
{
	MissingPackage( "InitTextures" );
}

void ShutdownTextures()
{
	MissingPackage( "ShutdownTextures" );
}

void ReleaseTextureResources()
{
	MissingPackage( "ReleaseTextureResources" );
}

void ReleaseStandardTextures()
{
	MissingPackage( "ReleaseStandardTextures" );
}

void RestoreRenderTargets()
{
	MissingPackage( "RestoreRenderTargets" );
}

void RestoreStandardTextures()
{
	MissingPackage( "RestoreStandardTextures" );
}

void RestoreNonRenderTargetTextures()
{
	MissingPackage( "RestoreNonRenderTargetTextures" );
}

void ResetTextureFiltering()
{
	MissingPackage( "ResetTextureFiltering" );
}

void ResetTempRenderTargets()
{
	MissingPackage( "ResetTempRenderTargets" );
}

StandardTextureView ResolveStandardTexture( StandardTextureId_t )
{
	MissingPackage( "ResolveStandardTexture" );
}

IColorCorrectionSystem &ColorCorrectionInterface()
{
	MissingPackage( "ColorCorrectionInterface" );
}

#endif

#if defined( STAGE4_MISSING_LIGHTMAPS )
void CMaterialSystem::BeginLightmapAllocation()
{
	MissingPackage( "BeginLightmapAllocation" );
}

void CMaterialSystem::EndLightmapAllocation()
{
	MissingPackage( "EndLightmapAllocation" );
}

int CMaterialSystem::AllocateLightmap( int, int, int[2], IMaterial * )
{
	MissingPackage( "AllocateLightmap" );
}

int CMaterialSystem::AllocateWhiteLightmap( IMaterial * )
{
	MissingPackage( "AllocateWhiteLightmap" );
}

void CMaterialSystem::UpdateLightmap( int, int[2], int[2], float *, float *, float *, float * )
{
	MissingPackage( "UpdateLightmap" );
}

int CMaterialSystem::GetNumSortIDs()
{
	MissingPackage( "GetNumSortIDs" );
}

void CMaterialSystem::GetSortInfo( MaterialSystem_SortInfo_t * )
{
	MissingPackage( "GetSortInfo" );
}

void CMaterialSystem::GetLightmapPageSize( int, int *, int * ) const
{
	MissingPackage( "GetLightmapPageSize" );
}

void CMaterialSystem::ResetMaterialLightmapPageInfo()
{
	MissingPackage( "ResetMaterialLightmapPageInfo" );
}

void CMaterialSystem::BeginUpdateLightmaps()
{
	MissingPackage( "BeginUpdateLightmaps" );
}

void CMaterialSystem::EndUpdateLightmaps()
{
	MissingPackage( "EndUpdateLightmaps" );
}

int CMaterialSystem::AllocateDynamicLightmap( int[2], int *, int )
{
	MissingPackage( "AllocateDynamicLightmap" );
}

void SetLightmapFiltering( bool )
{
	MissingPackage( "SetLightmapFiltering" );
}

LightmapAtlasView BorrowLightmapAtlas()
{
	MissingPackage( "BorrowLightmapAtlas" );
}

StandardTextureView ResolveLightmapTexture( StandardTextureId_t, int )
{
	MissingPackage( "ResolveLightmapTexture" );
}

void ShutdownLightmaps() {}

void ReleaseLightmapPages() {}

void RestoreLightmapPages() {}
#endif

#if defined( STAGE4_MISSING_CONTEXTS )

bool InitContexts()
{
	MissingPackage( "InitContexts" );
}

void ReleaseContextResources()
{
	MissingPackage( "ReleaseContextResources" );
}

void RestoreContextResources()
{
	MissingPackage( "RestoreContextResources" );
}

void ResetImmediateState()
{
	MissingPackage( "ResetImmediateState" );
}

void SetImmediateFrameTime( float )
{
	MissingPackage( "SetImmediateFrameTime" );
}

void SyncImmediateMatrices()
{
	MissingPackage( "SyncImmediateMatrices" );
}

void SyncImmediateMatrix( MaterialMatrixMode_t )
{
	MissingPackage( "SyncImmediateMatrix" );
}

int ImmediateLightmapPage()
{
	MissingPackage( "ImmediateLightmapPage" );
}

StandardTextureView ImmediateLightmapTexture()
{
	MissingPackage( "ImmediateLightmapTexture" );
}

MorphFormat_t ImmediateMorphFormat()
{
	MissingPackage( "ImmediateMorphFormat" );
}

bool ImmediateFullFrameDepthValid()
{
	return false; // No frame-depth image exists in the device-only path.
}

ITexture *ImmediateRenderTarget( int )
{
	MissingPackage( "ImmediateRenderTarget" );
}

void DrawImmediateClearQuad( unsigned char, unsigned char, unsigned char, unsigned char, bool, bool, bool )
{
	MissingPackage( "DrawImmediateClearQuad" );
}

IMatRenderContext *ImmediateContext()
{
	return nullptr;
}

IMatRenderContext *ThreadContext()
{
	return nullptr;
}

IMatRenderContext *SetThreadContext( IMatRenderContext * )
{
	return nullptr;
}

void ShutdownContexts() {}
#endif

#if defined( STAGE4_MISSING_QUEUE )

void BeginQueuedFrame( MaterialThreadMode_t, int, float )
{
	MissingPackage( "BeginQueuedFrame" );
}

void SealQueuedFrame()
{
	MissingPackage( "SealQueuedFrame" );
}

CFrameSlot &ProducerFrame()
{
	MissingPackage( "ProducerFrame" );
}

void *AppendPacket( CFrameSlot &, PacketTag, size_t )
{
	MissingPackage( "AppendPacket" );
}

void DrainQueuedPrefix()
{
	MissingPackage( "DrainQueuedPrefix" );
}

void FinishQueuedTransaction()
{
	MissingPackage( "FinishQueuedTransaction" );
}

void QueuePresent()
{
	MissingPackage( "QueuePresent" );
}

void QueueStaticDraw( IMesh *, int, int )
{
	MissingPackage( "QueueStaticDraw" );
}

void QueueStaticDraw( IMesh *, const CPrimList *, int )
{
	MissingPackage( "QueueStaticDraw" );
}

void QueueStaticFlexMesh( IMesh *, IMesh *, int )
{
	MissingPackage( "QueueStaticFlexMesh" );
}

void QueueStaticColorMesh( IMesh *, IMesh *, int )
{
	MissingPackage( "QueueStaticColorMesh" );
}

void QueueStaticPrimitive( IMesh *, MaterialPrimitiveType_t )
{
	MissingPackage( "QueueStaticPrimitive" );
}

void QueueFlush()
{
	MissingPackage( "QueueFlush" );
}

bool IsRenderOwner()
{
	return ThreadInMainThread();
}

void ShutdownQueue() {}
#endif
} // namespace materialsystem_mod
