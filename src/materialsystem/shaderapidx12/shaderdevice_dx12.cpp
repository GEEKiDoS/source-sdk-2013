//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Native DX12 device; display-gamma CPU curve follows shaderdevicedx8.cpp.
//
//=============================================================================//

#include "shaderdevice_dx12.h"
#include "shaderapi_dx12.h"
#include "render_alloc_stats_dx12.h"
#include "hardwareconfig_dx12.h"
#include "resources_dx12.h"
#include "materialsystem/mod_impl/mod_dx12_host.h"
#include "shader_translate_dx12.h"
#include "shader_reflect_dx12.h"
#include "tracy_dx12.h"
#include "filesystem.h"
#include "icvar.h"
#include "materialsystem/mod_impl/mod_dx12_host.h"
#include "shaderapi/ishaderutil.h"
#include "tier0/dbg.h"
#include "tier0/icommandline.h"
#include "tier0/platform.h"
#include "tier1/convar.h"
#include "tier1/strtools.h"
#include "tier1/tier1.h"
#include "tier1/utlstring.h"
#include "tier2/tier2.h"
#include <windows.h>
#include <d3d12sdklayers.h>
#include <math.h>
#include <atomic>

namespace shaderapidx12
{
// Optional PSO diagnostic: CPU start timestamps immediately before real DXGI
// presents (not DXGI_PRESENT_TEST or enqueue times). Binary QPC milliseconds.
static void TracePipelinePresent()
{
	struct Writer
	{
		FILE *file = nullptr;
		double milliseconds = 0;

		Writer()
		{
			wchar_t path[MAX_PATH];
			if ( !CommandLine()->CheckParm( "-dx12psotrace" ) )
				return;
			const DWORD n = GetEnvironmentVariableW( L"SOURCE_DX12_PRESENT_TRACE", path, ARRAYSIZE( path ) );
			if ( !n || n >= ARRAYSIZE( path ) )
				return;
			LARGE_INTEGER hz;
			if ( QueryPerformanceFrequency( &hz ) && !_wfopen_s( &file, path, L"wb" ) )
				milliseconds = 1000.0 / hz.QuadPart;
		}

		~Writer()
		{
			if ( file )
				fclose( file );
		}
	};

	static Writer writer;
	if ( writer.file )
	{
		LARGE_INTEGER now;
		QueryPerformanceCounter( &now );
		const double ms = now.QuadPart * writer.milliseconds;
		fwrite( &ms, sizeof( ms ), 1, writer.file );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Loads dxbcSigner.dll from the renderer's directory and resolves SignDxbc
//-----------------------------------------------------------------------------
static bool LoadDxbcSigner( HMODULE &hModule, SignDxbcFnDX12 &pfnSigner )
{
	char szPath[MAX_PATH]{};
	HMODULE hSelf = nullptr;
	GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>( &LoadDxbcSigner ), &hSelf );
	if ( !hSelf || !GetModuleFileNameA( hSelf, szPath, sizeof( szPath ) ) )
		return false;
	char *pszSlash = strrchr( szPath, '\\' );
	if ( !pszSlash )
		pszSlash = strrchr( szPath, '/' );
	if ( pszSlash )
		pszSlash[1] = 0;
	CUtlString full( szPath );
	full += "dxbcSigner.dll";
	hModule = LoadLibraryExA( full.Get(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH );
	if ( !hModule )
		return false;
	pfnSigner = reinterpret_cast<SignDxbcFnDX12>( GetProcAddress( hModule, "SignDxbc" ) );
	if ( !pfnSigner )
	{
		FreeLibrary( hModule );
		hModule = nullptr;
		return false;
	}
	return true;
}

CShaderDeviceMgrDX12 *g_pShaderDeviceMgrDX12 = nullptr;
CShaderDeviceDX12 *g_pShaderDeviceDX12 = nullptr;
CInterlockedInt g_bTracyZonesActiveDX12;
// Console callbacks only touch atomics, never the device/adapter while the render owner is active.
static std::atomic<bool> s_bMemoryReportAccepting{ false };
static std::atomic<bool> s_bMemoryReportRequested{ false };
static std::atomic<bool> s_bMapMemoryReportRequested{ false };

static void DX12MemoryReportCommand( const CCommand &args )
{
	if ( args.ArgC() != 1 )
	{
		Msg( "usage: dx12_memreport\n" );
		return;
	}
	if ( !s_bMemoryReportAccepting.load( std::memory_order_acquire ) )
	{
		Warning( "dx12_memreport: rejected, the DX12 device is not initialized\n" );
		return;
	}
	s_bMemoryReportRequested.store( true, std::memory_order_release );
	Msg( "dx12_memreport: queued for the next render-owner Present (pending requests coalesce)\n" );
}

static ConCommand dx12_memreport( "dx12_memreport", DX12MemoryReportCommand,
    "Development only: report live DX12 resource allocations and DXGI process usage/budget at the next render-owner Present", FCVAR_CHEAT );

// -dx12pix: loads the newest installed PIX GPU capturer (%ProgramFiles%\Microsoft PIX\<version>\WinPixGpuCapturer.dll)
// before any DXGI/D3D12 object exists, so `dx12_pix_capture <file.wpix>` can take a programmatic GPU capture
// (PIXGpuCaptureNextFrames) for per-draw GPU timing in PIX or `pixtool open-capture ... save-event-list`.
typedef HRESULT( WINAPI *PIXGpuCaptureNextFramesFnDX12 )( PCWSTR, UINT32 );
static PIXGpuCaptureNextFramesFnDX12 s_pfnPixGpuCaptureNextFrames = nullptr;

static void LoadPixGpuCapturerDX12()
{
	static bool s_bTried = false;
	if ( s_bTried || !CommandLine() || !CommandLine()->CheckParm( "-dx12pix" ) )
		return;
	s_bTried = true;
	HMODULE hCapturer = GetModuleHandleW( L"WinPixGpuCapturer.dll" );
	if ( !hCapturer )
	{
		wchar_t root[MAX_PATH];
		const DWORD rootLength = GetEnvironmentVariableW( L"ProgramFiles", root, ARRAYSIZE( root ) );
		if ( !rootLength || rootLength >= ARRAYSIZE( root ) )
			return;
		wchar_t pattern[MAX_PATH], newest[MAX_PATH] = L"";
		V_snwprintf( pattern, ARRAYSIZE( pattern ), L"%s\\Microsoft PIX\\*", root );
		WIN32_FIND_DATAW find;
		HANDLE hFind = FindFirstFileW( pattern, &find );
		if ( hFind != INVALID_HANDLE_VALUE )
		{
			// Version folders are YYMM.DD[.N]; the greatest name is the newest install.
			do
			{
				if ( ( find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) && find.cFileName[0] != L'.' && wcscmp( find.cFileName, newest ) > 0 )
					wcscpy_s( newest, find.cFileName );
			} while ( FindNextFileW( hFind, &find ) );
			FindClose( hFind );
		}
		if ( !newest[0] )
		{
			Warning( "ShaderAPIDX12: -dx12pix: no PIX installation under %ls\\Microsoft PIX\n", root );
			return;
		}
		wchar_t path[MAX_PATH];
		V_snwprintf( path, ARRAYSIZE( path ), L"%s\\Microsoft PIX\\%s\\WinPixGpuCapturer.dll", root, newest );
		hCapturer = LoadLibraryW( path );
		if ( !hCapturer )
		{
			Warning( "ShaderAPIDX12: -dx12pix: could not load %ls (error %lu)\n", path, GetLastError() );
			return;
		}
		Msg( "ShaderAPIDX12: PIX GPU capturer loaded from %ls\n", path );
	}
	// pix3_win.h's PIXGpuCaptureNextFrames is this export.
	s_pfnPixGpuCaptureNextFrames = reinterpret_cast<PIXGpuCaptureNextFramesFnDX12>( GetProcAddress( hCapturer, "CaptureNextFrame" ) );
	if ( !s_pfnPixGpuCaptureNextFrames )
		Warning( "ShaderAPIDX12: -dx12pix: WinPixGpuCapturer.dll has no CaptureNextFrame export\n" );
}

static void DX12PixCaptureCommand( const CCommand &args )
{
	// The console tokenizer splits on ':', so the path is the whole argument string ("C:/..." stays intact).
	if ( args.ArgC() < 2 )
	{
		Msg( "usage: dx12_pix_capture <file.wpix>\n" );
		return;
	}
	if ( !s_pfnPixGpuCaptureNextFrames )
	{
		Warning( "dx12_pix_capture: the PIX GPU capturer is not loaded (launch with -dx12pix)\n" );
		return;
	}
	char file[MAX_PATH];
	V_strncpy( file, args.ArgS(), sizeof( file ) );
	V_StripTrailingWhitespace( file );
	wchar_t path[MAX_PATH];
	V_UTF8ToUnicode( file, path, sizeof( path ) );
	const HRESULT hr = s_pfnPixGpuCaptureNextFrames( path, 1 );
	if ( FAILED( hr ) )
		Warning( "dx12_pix_capture: PIXGpuCaptureNextFrames failed (0x%08x)\n", static_cast<unsigned>( hr ) );
	else
		Msg( "dx12_pix_capture: capturing the next frame to %s\n", file );
}

static ConCommand dx12_pix_capture( "dx12_pix_capture", DX12PixCaptureCommand,
    "Development only: take a PIX GPU capture of the next frame to <file.wpix> (requires -dx12pix)", FCVAR_CHEAT );
static ConVar dx12_pix_draw_markers( "dx12_pix_draw_markers", "0", FCVAR_CHEAT,
    "Development only: precede every draw with a PIX marker naming its material, pixel shader, instances and indices" );

//-----------------------------------------------------------------------------
// Purpose: Recomputes g_bTracyZonesActiveDX12 (once per presented frame)
//-----------------------------------------------------------------------------
void RefreshTracyZonesDX12()
{
#ifdef TRACY_ENABLE
	// -dx12nozones keeps Tracy sampling/frames while disabling renderer zones, so sampled
	// captures measure the disconnected hot path rather than instrumentation cost.
	static const bool s_bZonesDisabled = CommandLine() && CommandLine()->CheckParm( "-dx12nozones" );
	g_bTracyZonesActiveDX12 = ( !s_bZonesDisabled && TracyIsStarted && tracy::GetProfiler().IsConnected() ) ? 1 : 0;
#endif
}

CShaderDeviceDX12::CShaderDeviceDX12() = default;

CShaderDeviceDX12::~CShaderDeviceDX12()
{
	ShutdownDevice();
	for ( int i = 0; i < ARRAYSIZE( m_pDynamicVertices ); ++i )
		delete m_pDynamicVertices[i];
	for ( int i = 0; i < ARRAYSIZE( m_pDynamicIndices ); ++i )
		delete m_pDynamicIndices[i];
}

//-----------------------------------------------------------------------------
// Purpose: Reports owned allocation metadata and the selected adapter's process memory usage
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::RequestMapMemoryReport()
{
	s_bMapMemoryReportRequested.store( true, std::memory_order_release );
}

void CShaderDeviceDX12::PrintMemoryReport( bool detailed )
{
	if ( !IsRecordingOwner() )
	{
		if ( s_bMemoryReportAccepting.load( std::memory_order_acquire ) )
			s_bMemoryReportRequested.store( true, std::memory_order_release );
		return;
	}
	if ( !IsInitialized() )
		return;
	PrintResourceMemoryReportDX12( m_pDevice.Get(), detailed );
	if ( !m_pMemoryReportAdapter )
	{
		Msg( "  DXGI process memory: IDXGIAdapter3 unavailable for the selected adapter\n" );
		return;
	}
	const DXGI_MEMORY_SEGMENT_GROUP segments[] = { DXGI_MEMORY_SEGMENT_GROUP_LOCAL, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL };
	const char *const names[] = { "LOCAL", "NON_LOCAL" };
	const double mib = 1024.0 * 1024.0;
	for ( int i = 0; i < ARRAYSIZE( segments ); ++i )
	{
		DXGI_QUERY_VIDEO_MEMORY_INFO info{};
		const HRESULT hr = m_pMemoryReportAdapter->QueryVideoMemoryInfo( 0, segments[i], &info );
		if ( FAILED( hr ) )
		{
			Msg( "  DXGI %s process memory: QueryVideoMemoryInfo failed (0x%08x)\n", names[i], static_cast<unsigned>( hr ) );
			continue;
		}
		Msg( "  DXGI %s process memory: usage %llu bytes (%.3f MiB), budget %llu bytes (%.3f MiB), reservation %llu bytes (%.3f MiB), availableForReservation %llu bytes (%.3f MiB)\n",
		    names[i], static_cast<unsigned long long>( info.CurrentUsage ), info.CurrentUsage / mib,
		    static_cast<unsigned long long>( info.Budget ), info.Budget / mib,
		    static_cast<unsigned long long>( info.CurrentReservation ), info.CurrentReservation / mib,
		    static_cast<unsigned long long>( info.AvailableForReservation ), info.AvailableForReservation / mib );
		if ( info.CurrentUsage > info.Budget )
			Warning( "ShaderAPIDX12 memory: DXGI %s usage exceeds budget by %.3f MiB\n", names[i], ( info.CurrentUsage - info.Budget ) / mib );
	}
}

bool CShaderDeviceDX12::QueryLocalVideoMemory( uint64_t &nUsage, uint64_t &nBudget ) const
{
	DXGI_QUERY_VIDEO_MEMORY_INFO info{};
	if ( !m_pMemoryReportAdapter || FAILED( m_pMemoryReportAdapter->QueryVideoMemoryInfo( 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info ) ) )
		return false;
	nUsage = info.CurrentUsage;
	nBudget = info.Budget;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Marks the device failed, logs DRED data and stops with a fatal error
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::FailDevice( const char *pszOperation, HRESULT hr )
{
	if ( m_bFailed )
		return;
	m_bFailed = true;
	const HRESULT reason = m_pDevice ? m_pDevice->GetDeviceRemovedReason() : S_OK;
	Warning( "ShaderAPIDX12: %s failed (0x%08x), device removal reason 0x%08x\n", pszOperation, static_cast<unsigned>( hr ), static_cast<unsigned>( reason ) );
	DumpBreadcrumbs();
	Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
	if ( m_pDevice && SUCCEEDED( m_pDevice.As( &dred ) ) )
	{
		D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs{};
		if ( SUCCEEDED( dred->GetAutoBreadcrumbsOutput1( &breadcrumbs ) ) )
		{
			for ( auto *node = breadcrumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext )
			{
				if ( !node->pLastBreadcrumbValue || !node->pCommandHistory )
					continue;
				const UINT done = *node->pLastBreadcrumbValue;
				if ( done >= node->BreadcrumbCount )
					continue;
				// The runtime retains only the newest 64K operation codes in a ring.
				const UINT retained = 65536;
				const bool hasOp = node->BreadcrumbCount - done <= retained;
				Warning( "ShaderAPIDX12: DRED list %p (%s) queue %p: %u/%u complete, first outstanding D3D12_AUTO_BREADCRUMB_OP %d (-1 overwritten)\n",
				    node->pCommandList, node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "unnamed", node->pCommandQueue,
				    done, node->BreadcrumbCount, hasOp ? int( node->pCommandHistory[done % retained] ) : -1 );
				const D3D12_DRED_BREADCRUMB_CONTEXT *last = nullptr;
				for ( UINT i = 0; i < node->BreadcrumbContextsCount; ++i )
				{
					const auto &ctx = node->pBreadcrumbContexts[i];
					if ( ctx.BreadcrumbIndex <= done && ( !last || ctx.BreadcrumbIndex >= last->BreadcrumbIndex ) )
						last = &ctx;
				}
				if ( last && last->pContextString )
					Warning( "ShaderAPIDX12: DRED nearest context [%u]: %ls\n", last->BreadcrumbIndex, last->pContextString );
			}
		}
		D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
		if ( SUCCEEDED( dred->GetPageFaultAllocationOutput1( &fault ) ) && fault.PageFaultVA )
		{
			Warning( "ShaderAPIDX12: DRED page fault GPU VA 0x%llx\n", static_cast<unsigned long long>( fault.PageFaultVA ) );
			for ( int freed = 0; freed < 2; ++freed )
			{
				for ( auto *node = freed ? fault.pHeadRecentFreedAllocationNode : fault.pHeadExistingAllocationNode; node; node = node->pNext )
					Warning( "ShaderAPIDX12: DRED %s allocation type %u (%s)\n", freed ? "freed" : "live",
					    unsigned( node->AllocationType ), node->ObjectNameA ? node->ObjectNameA : "unnamed" );
			}
		}
	}
	Error( "ShaderAPIDX12: native D3D12 rendering stopped at %s (0x%08x), removal 0x%08x\n", pszOperation, static_cast<unsigned>( hr ), static_cast<unsigned>( reason ) );
}

//-----------------------------------------------------------------------------
// Purpose: Returns true when hr succeeded, otherwise fails the device
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::CheckDevice( const char *pszOperation, HRESULT hr )
{
	if ( SUCCEEDED( hr ) )
		return true;
	FailDevice( pszOperation, hr );
	return false;
}

//-----------------------------------------------------------------------------
// Purpose: Coarse adapter class for default quality (SHADERAPIDX12_ADAPTER_TIER_*). The enhanced-lighting shaders are
//          large, latency-bound and register-heavy: GPUs before mesh shaders / DXR 1.1 (Pascal, Maxwell, GTX 16, RDNA1),
//          integrated (UMA) parts and small-VRAM cards run them several times slower than their raster rating suggests.
//-----------------------------------------------------------------------------
static int ClassifyPerformanceTier( ID3D12Device *pDevice, IDXGIAdapter1 *pAdapter )
{
	DXGI_ADAPTER_DESC1 desc{};
	if ( !pDevice || !pAdapter || FAILED( pAdapter->GetDesc1( &desc ) ) || ( desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ) )
		return SHADERAPIDX12_ADAPTER_TIER_LOW;
	D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
	D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
	const bool bUma = SUCCEEDED( pDevice->CheckFeatureSupport( D3D12_FEATURE_ARCHITECTURE, &architecture, sizeof( architecture ) ) ) && architecture.UMA;
	const bool bRaytracing11 = SUCCEEDED( pDevice->CheckFeatureSupport( D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof( options5 ) ) ) &&
	    options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
	const bool bMeshShaders = SUCCEEDED( pDevice->CheckFeatureSupport( D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof( options7 ) ) ) &&
	    options7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
	// 6 GB boards report slightly less than 6 GiB of dedicated memory.
	const uint64_t nDedicatedMB = static_cast<uint64_t>( desc.DedicatedVideoMemory ) >> 20;
	const bool bMemory = nDedicatedMB >= 5600;
	int nTier = !bUma && bRaytracing11 && bMeshShaders && bMemory ? SHADERAPIDX12_ADAPTER_TIER_HIGH : SHADERAPIDX12_ADAPTER_TIER_LOW;
	// -dx12adaptertier 0|1 forces the class (preset testing on another GPU).
	const int nForced = CommandLine() ? CommandLine()->ParmValue( "-dx12adaptertier", -1 ) : -1;
	if ( nForced == SHADERAPIDX12_ADAPTER_TIER_LOW || nForced == SHADERAPIDX12_ADAPTER_TIER_HIGH )
		nTier = nForced;
	Msg( "ShaderAPIDX12: adapter tier %s%s (UMA %d, DXR 1.1 %d, mesh shaders %d, %llu MB dedicated)\n", nTier == SHADERAPIDX12_ADAPTER_TIER_HIGH ? "high" : "low",
	    nForced == nTier ? " (forced)" : "", bUma ? 1 : 0, bRaytracing11 ? 1 : 0, bMeshShaders ? 1 : 0, static_cast<unsigned long long>( nDedicatedMB ) );
	return nTier;
}

//-----------------------------------------------------------------------------
// Purpose: Creates the device, queue, frame objects and the primary view on hWnd
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::Initialize( void *hWnd, int nAdapter, const ShaderDeviceInfo_t &info, IDXGIAdapter1 *pSelectedAdapter )
{
	ShutdownDevice();
	if ( !hWnd || !IsWindow( static_cast<HWND>( hWnd ) ) || !pSelectedAdapter )
	{
		Warning( "ShaderAPIDX12: valid HWND and adapter required\n" );
		return false;
	}
	if ( CommandLine() && CommandLine()->CheckParm( "-dx12dred" ) )
	{
		Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> settings;
		if ( SUCCEEDED( D3D12GetDebugInterface( IID_PPV_ARGS( &settings ) ) ) )
		{
			settings->SetAutoBreadcrumbsEnablement( D3D12_DRED_ENABLEMENT_FORCED_ON );
			settings->SetPageFaultEnablement( D3D12_DRED_ENABLEMENT_FORCED_ON );
			settings->SetBreadcrumbContextEnablement( D3D12_DRED_ENABLEMENT_FORCED_ON );
			Msg( "ShaderAPIDX12: DRED breadcrumbs, context and page-fault tracking enabled\n" );
		}
		else
			Warning( "ShaderAPIDX12: requested DRED settings unavailable\n" );
	}
	const bool bDebug = CommandLine() && CommandLine()->CheckParm( "-dx12debug" );
	const bool bGpuValidation = CommandLine() && CommandLine()->CheckParm( "-dx12gpuvalidation" );
	if ( bDebug || bGpuValidation )
	{
		Microsoft::WRL::ComPtr<ID3D12Debug> controller;
		const HRESULT hr = D3D12GetDebugInterface( IID_PPV_ARGS( &controller ) );
		if ( FAILED( hr ) )
		{
			Warning( "ShaderAPIDX12: requested DX12 debug layer unavailable (0x%08x); install Graphics Tools\n", static_cast<unsigned>( hr ) );
			return false;
		}
		controller->EnableDebugLayer();
		if ( bGpuValidation )
		{
			Microsoft::WRL::ComPtr<ID3D12Debug1> validation;
			if ( FAILED( controller.As( &validation ) ) )
			{
				Warning( "ShaderAPIDX12: GPU validation interface unavailable\n" );
				return false;
			}
			validation->SetEnableGPUBasedValidation( TRUE );
		}
	}
	HRESULT hr = CreateDXGIFactory2( ( bDebug || bGpuValidation ) ? DXGI_CREATE_FACTORY_DEBUG : 0, IID_PPV_ARGS( &m_pFactory ) );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: CreateDXGIFactory2 failed (0x%08x)\n", static_cast<unsigned>( hr ) );
		ShutdownDevice();
		return false;
	}
	hr = D3D12CreateDevice( pSelectedAdapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS( &m_pDevice ) );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: D3D12CreateDevice failed (0x%08x)\n", static_cast<unsigned>( hr ) );
		ShutdownDevice();
		return false;
	}
	pSelectedAdapter->QueryInterface( IID_PPV_ARGS( &m_pMemoryReportAdapter ) );
	D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
	const int bindingTier = SUCCEEDED( m_pDevice->CheckFeatureSupport( D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof( options ) ) ) ? int( options.ResourceBindingTier ) : 0;
	if ( g_pHardwareConfigDX12 )
		g_pHardwareConfigDX12->SetResourceBindingTier( bindingTier );
	m_nPerformanceTier = ClassifyPerformanceTier( m_pDevice.Get(), pSelectedAdapter );
	if ( ( bDebug || bGpuValidation ) && SUCCEEDED( m_pDevice.As( &m_pInfoQueue ) ) )
		m_pInfoQueue->SetMuteDebugOutput( FALSE );
	if ( !LoadDxbcSigner( m_hSignerModule, m_pfnSigner ) )
	{
		Warning( "ShaderAPIDX12: required dxbcSigner.dll/SignDxbc missing beside renderer\n" );
		ShutdownDevice();
		return false;
	}
	// Native shaders are SM 6.0 DXIL (ShaderCompiler3): the device must run them and dxcompiler.dll must reflect them.
	D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{ D3D_SHADER_MODEL_6_0 };
	if ( FAILED( m_pDevice->CheckFeatureSupport( D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof( shaderModel ) ) ) ||
	    shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_0 )
	{
		Warning( "ShaderAPIDX12: the adapter driver does not support shader model 6.0, required by the native shaders\n" );
		ShutdownDevice();
		return false;
	}
	if ( !DxilReflectionAvailableDX12() )
	{
		Warning( "ShaderAPIDX12: required dxcompiler.dll missing beside renderer\n" );
		ShutdownDevice();
		return false;
	}
	char szRendererPath[MAX_PATH]{};
	HMODULE hRendererModule = nullptr;
	GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>( &LoadDxbcSigner ), &hRendererModule );
	if ( !hRendererModule || !GetModuleFileNameA( hRendererModule, szRendererPath, sizeof( szRendererPath ) ) )
	{
		Warning( "ShaderAPIDX12: unable to locate renderer module while checking stdshader_dx12.dll\n" );
		ShutdownDevice();
		return false;
	}
	char *pszRendererSlash = strrchr( szRendererPath, '\\' );
	if ( !pszRendererSlash )
		pszRendererSlash = strrchr( szRendererPath, '/' );
	if ( pszRendererSlash )
		pszRendererSlash[1] = 0;
	CUtlString nativeShaderDll( szRendererPath );
	nativeShaderDll += "stdshader_dx12.dll";
	if ( GetFileAttributesA( nativeShaderDll.Get() ) == INVALID_FILE_ATTRIBUTES )
	{
		Warning( "ShaderAPIDX12: required stdshader_dx12.dll missing beside renderer: %s\n", nativeShaderDll.Get() );
		ShutdownDevice();
		return false;
	}
	D3D12_COMMAND_QUEUE_DESC queueDesc{};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	hr = m_pDevice->CreateCommandQueue( &queueDesc, IID_PPV_ARGS( &m_pQueue ) );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: CreateCommandQueue failed (0x%08x)\n", static_cast<unsigned>( hr ) );
		ShutdownDevice();
		return false;
	}
	m_nAdapterIndex = nAdapter;
	m_pWindow = hWnd;
	m_nOwnerThread = GetCurrentThreadId();
	m_bWaitForVsync = info.m_bWaitForVSync;
	m_bWindowed = info.m_bWindowed;
	m_nSampleCount = MAX( 1, info.m_nAASamples );
	m_nSampleQuality = info.m_nAAQuality;
	if ( !SupportsMSAA( m_nSampleCount, m_nSampleQuality ) )
	{
		Warning( "ShaderAPIDX12: unsupported MSAA count %d quality %d\n", m_nSampleCount, m_nSampleQuality );
		ShutdownDevice();
		return false;
	}
	Microsoft::WRL::ComPtr<IDXGIFactory5> factory5;
	BOOL bSupported = FALSE;
	if ( SUCCEEDED( m_pFactory.As( &factory5 ) ) )
		factory5->CheckFeatureSupport( DXGI_FEATURE_PRESENT_ALLOW_TEARING, &bSupported, sizeof( bSupported ) );
	m_bAllowTearing = bSupported != FALSE;
	m_nRtvStride = m_pDevice->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_RTV );
	m_nDsvStride = m_pDevice->GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_DSV );
	RECT rect{};
	GetClientRect( static_cast<HWND>( hWnd ), &rect );
	const int nWidth = info.m_DisplayMode.m_nWidth > 0 ? info.m_DisplayMode.m_nWidth : static_cast<int>( rect.right - rect.left );
	const int nHeight = info.m_DisplayMode.m_nHeight > 0 ? info.m_DisplayMode.m_nHeight : static_cast<int>( rect.bottom - rect.top );
	if ( !CreateFrameObjects() || !AddView( hWnd ) )
	{
		ShutdownDevice();
		return false;
	}
	if ( nWidth > 0 && nHeight > 0 && ( nWidth != m_nWidth || nHeight != m_nHeight ) && !ResizeView( *m_pCurrentView, nWidth, nHeight ) )
	{
		ShutdownDevice();
		return false;
	}
	m_nWidth = m_pCurrentView->width;
	m_nHeight = m_pCurrentView->height;
	g_pShaderDeviceDX12 = this;
	s_bMemoryReportAccepting.store( true, std::memory_order_release );
	StartSubmitThread();
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: MSAA support queries for one format / for both scene formats
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::SupportsMSAAFormat( DXGI_FORMAT format, int nCount, int nQuality ) const
{
	if ( !m_pDevice || nCount < 1 || nQuality < 0 )
		return false;
	if ( nCount == 1 )
		return nQuality == 0;
	D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{ format, static_cast<UINT>( nCount ), D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0 };
	return SUCCEEDED( m_pDevice->CheckFeatureSupport( D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof( levels ) ) ) && static_cast<UINT>( nQuality ) < levels.NumQualityLevels;
}

bool CShaderDeviceDX12::SupportsMSAA( int nCount, int nQuality ) const
{
	return SupportsMSAAFormat( SceneColorFormat(), nCount, nQuality ) && SupportsMSAAFormat( SceneDepthFormat(), nCount, nQuality );
}

//-----------------------------------------------------------------------------
// Purpose: Recorder chunk callbacks; pContext is the owning device
//-----------------------------------------------------------------------------
unsigned char *CShaderDeviceDX12::AcquireRecorderChunk( void *pContext )
{
	return static_cast<CShaderDeviceDX12 *>( pContext )->AcquireCommandChunk();
}

void CShaderDeviceDX12::FlushRecorderChunk( void *pContext, unsigned char *pChunk, size_t nBytes )
{
	static_cast<CShaderDeviceDX12 *>( pContext )->FlushCommandChunk( pChunk, nBytes );
}

//-----------------------------------------------------------------------------
// Purpose: Creates per-frame allocators/lists, the fence and its event
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::CreateFrameObjects()
{
	static const bool s_bShadowTiming = CommandLine() && CommandLine()->CheckParm( "-dx12stats" ) && CommandLine()->CheckParm( "-dx12shadowstats" );
	m_bFrameTiming = CommandLine() && CommandLine()->CheckParm( "-dx12stats" );
	m_bShadowTimingEnabled = s_bShadowTiming;
	// Frame timestamps bracket the submitted list sequence. Named scopes, unlike this pair, prohibit splits.
	m_bGpuEventTimingCommandLine = m_bFrameTiming && !CommandLine()->CheckParm( "-dx12frameonly" );
	m_bGpuEventTiming = m_bGpuEventTimingCommandLine || m_bGpuEventTimingRuntime;
	if ( m_bGpuEventTiming )
		ResetGpuTimingOverlay();
	for ( int i = 0; i < ARRAYSIZE( m_Frames ); ++i )
		if ( FAILED( m_pDevice->CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS( &m_Frames[i].allocator ) ) ) )
		{
			Warning( "ShaderAPIDX12: CreateCommandAllocator failed\n" );
			return false;
		}
	// One list per frame context: the submission worker may still be closing/executing the previous list.
	for ( int i = 0; i < ARRAYSIZE( m_Frames ); ++i )
	{
		HRESULT hr = m_pDevice->CreateCommandList( 0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_Frames[i].allocator.Get(), nullptr, IID_PPV_ARGS( &m_Frames[i].list ) );
		if ( FAILED( hr ) )
		{
			Warning( "ShaderAPIDX12: CreateCommandList failed (0x%08x)\n", static_cast<unsigned>( hr ) );
			return false;
		}
		if ( i != 0 && FAILED( m_Frames[i].list->Close() ) )
			return false;
	}
	m_nFrameIndex = 0;
	m_bRecording = true;
	m_Recorder.m_pfnAcquireChunk = AcquireRecorderChunk;
	m_Recorder.m_pfnFlushChunk = FlushRecorderChunk;
	m_Recorder.m_pChunkContext = this;
	HRESULT hr = m_pDevice->CreateFence( 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS( &m_pFence ) );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: CreateFence failed (0x%08x)\n", static_cast<unsigned>( hr ) );
		return false;
	}
	m_hFenceEvent = CreateEventW( nullptr, FALSE, FALSE, nullptr );
	if ( !m_hFenceEvent )
		return false;
	InitBreadcrumbs();
	// The first list is created open; it does not pass through BeginRecording.
	if ( EnsureGpuTiming() )
		GpuTimingAfterSubmit();
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Advances to the next frame context once its fence completed and resets its list
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::BeginRecording()
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 BeginRecording", DX12_ZONES_ACTIVE );
	m_nFrameIndex = ( m_nFrameIndex + 1 ) % ARRAYSIZE( m_Frames );
	FrameContext &frame = m_Frames[m_nFrameIndex];
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 BeginRecording Fence Wait", DX12_ZONES_ACTIVE );
		if ( frame.fence && !WaitForFence( frame.fence ) )
			return false;
	}
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 BeginRecording Retained Release", DX12_ZONES_ACTIVE );
		for ( ID3D12Pageable *resource : frame.retained )
			if ( resource )
				resource->Release();
		frame.retained.RemoveAll();
		frame.fence = 0;
		for ( int i = 0; i < frame.workerQueued; ++i )
			frame.workerSlots[i]->pipelines.reset();
		frame.workerUsed = frame.workerQueued = 0;
		for ( auto &stream : frame.constants )
			stream.nativeList = nullptr;
	}
	{
		// The allocator's previous list completed on the GPU (fence above); reset runs in submission order.
		SubmitOpDX12 op{};
		op.kind = SubmitOpDX12::Reset;
		op.list = frame.list.Get();
		op.allocator = frame.allocator.Get();
		EnqueueSubmission( op );
		if ( m_bFailed )
			return false;
	}
	m_bRecording = true;
	if ( !m_bGpuTimingStopping && EnsureGpuTiming() )
		GpuTimingAfterSubmit();
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Keeps resources and query heaps alive until the current recording's fence completes
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::RetainResource( ID3D12Pageable *pResource )
{
	if ( pResource && m_bRecording && IsRecordingOwner() )
	{
		pResource->AddRef();
		m_Frames[m_nFrameIndex].retained.AddToTail( pResource );
	}
}

int CShaderDeviceDX12::ReserveRetainedResources( int count )
{
	auto &retained = m_Frames[m_nFrameIndex].retained;
	const int first = retained.AddMultipleToTail( count );
	for ( int i = 0; i < count; ++i )
		retained[first + i] = nullptr;
	return first;
}

void CShaderDeviceDX12::RetainReservedResource( int index, ID3D12Pageable *resource )
{
	ID3D12Pageable *&slot = m_Frames[m_nFrameIndex].retained[index];
	Assert( !slot && resource );
	resource->AddRef();
	slot = resource;
}

//-----------------------------------------------------------------------------
// Purpose: Thread-safe texture deletion queue drained by the recording owner
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::QueueTextureDeletion( uintptr_t hTexture )
{
	if ( !hTexture )
		return;
	AUTO_LOCK( m_TextureDeletionMutex );
	m_PendingTextureDeletions.AddToTail( hTexture );
	m_nPendingTextureDeletionCount = m_PendingTextureDeletions.Count();
}

void CShaderDeviceDX12::TakeTextureDeletionRequests( CUtlVector<uintptr_t> &handles )
{
	handles.RemoveAll();
	AUTO_LOCK( m_TextureDeletionMutex );
	handles.Swap( m_PendingTextureDeletions );
	m_nPendingTextureDeletionCount = 0;
}

//-----------------------------------------------------------------------------
// Purpose: Replays the recording, executes and signals the current list, then starts the next recording.
//          Returns the submitted fence value, or 0 on failure.
//-----------------------------------------------------------------------------
uint64_t CShaderDeviceDX12::Submit( bool bWait )
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 Submit", DX12_ZONES_ACTIVE );
	if ( !m_bRecording || !IsRecordingOwner() || m_bFailed )
	{
		Warning( "ShaderAPIDX12: Submit rejected (wrong owner or no recording)\n" );
		return 0;
	}
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->FinishPreparedModelRange();
	m_Lighting.FinishPropAdmissions();
	const bool bTiming = GpuTimingBeforeSubmit();
	// A logical occlusion interval can cross any Submit (including descriptor-pressure waits),
	// but D3D12 requires each native Begin/End pair to stay on this list before it is closed.
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->FinishOcclusionQueriesForSubmit();
	FrameContext &frame = m_Frames[m_nFrameIndex];
	const uint64_t nValue = m_nFenceValue + 1;
	// Recorded commands replay, then Close/ExecuteCommandLists/Signal run, in FIFO order (inline without a worker).
	m_Recorder.Flush();
	SubmitOpDX12 op{};
	op.kind = SubmitOpDX12::Execute;
	op.list = frame.list.Get();
	op.value = nValue;
	for ( unsigned i = 0; i < m_nSceneList; ++i )
	{
		op.extraLists[i] = frame.extraLists[i].Get();
		op.laneEnds[i] = m_RecordLanes[i].head;
	}
	op.segments = frame.workerSlots.Base();
	Assert( frame.workerUsed == frame.workerQueued );
	op.segmentCount = static_cast<unsigned>( frame.workerQueued );
	m_pWorkerTail = nullptr;
	m_nSceneList = 0;
	m_bSceneBoundaryPending = false;
	EnqueueSubmission( op );
	if ( m_bFailed )
		return 0;
	m_bRecording = false;
	m_nFenceValue = nValue;
	frame.fence = nValue;
	if ( m_pCurrentView )
		m_pCurrentView->lastFence = nValue;
	if ( bWait )
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 Submit Wait", DX12_ZONES_ACTIVE );
		if ( !WaitForFence( nValue ) )
			return 0;
	}
	ReportDebugMessages();
	if ( !BeginRecording() )
		return 0;
	if ( bTiming && !m_bShadowTimingEnabled && !m_bGpuTimingStopping )
		GpuTimingAfterSubmit();
	ResumeGpuPIXEvents();
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->ResumeOcclusionQueriesAfterSubmit();
	return nValue;
}

//-----------------------------------------------------------------------------
// Purpose: Frame-paced submit: waits for the previous frame's fence, then submits without waiting
//-----------------------------------------------------------------------------
uint64_t CShaderDeviceDX12::SubmitFrameSync()
{
	if ( !CommandList() )
		return 0;
	// Reference DX9 waits for the previous sync query, then issues this frame's query.
	// Current-frame completion remains mandatory in readback/resource lifecycle paths.
	{
		ZoneNamedN( ___tracy_scoped_zone, "DX12 PreviousFrameWait", DX12_ZONES_ACTIVE );
		if ( !WaitForFence( m_nFrameSyncFence ) )
			return 0;
	}
	const uint64_t nValue = Submit( false );
	if ( nValue )
		m_nFrameSyncFence = nValue;
	return nValue;
}

//-----------------------------------------------------------------------------
// Purpose: Forwards stored debug-layer corruption/error messages as warnings
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::ReportDebugMessages()
{
	if ( !m_pInfoQueue )
		return;
	const UINT64 nCount = m_pInfoQueue->GetNumStoredMessages();
	CUtlVector<unsigned char> storage;
	for ( UINT64 i = 0; i < nCount; ++i )
	{
		SIZE_T nBytes = 0;
		if ( FAILED( m_pInfoQueue->GetMessage( i, nullptr, &nBytes ) ) || !nBytes )
			continue;
		storage.SetCount( static_cast<int>( nBytes ) );
		D3D12_MESSAGE *pMessage = reinterpret_cast<D3D12_MESSAGE *>( storage.Base() );
		if ( FAILED( m_pInfoQueue->GetMessage( i, pMessage, &nBytes ) ) )
			continue;
		if ( pMessage->Severity <= D3D12_MESSAGE_SEVERITY_ERROR )
			Warning( "ShaderAPIDX12 debug layer %s %d: %s\n", pMessage->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION" : "ERROR", static_cast<int>( pMessage->ID ), pMessage->pDescription );
	}
	m_pInfoQueue->ClearStoredMessages();
}

//-----------------------------------------------------------------------------
// Purpose: Owner-thread GPU-idle boundary (see header)
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::SubmitAndWaitForGpu()
{
	if ( m_bFailed || !IsRecordingOwner() )
		return false;
	if ( m_bRecording )
		return Submit( true ) != 0;
	FlushSubmissions();
	return WaitForFence( m_nFenceValue );
}

//-----------------------------------------------------------------------------
// Purpose: Issues queued submissions, then waits for nValue; removal or a 5 s GPU timeout fails the device
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::WaitForFence( uint64_t nValue )
{
	if ( !nValue || !m_pFence )
		return true;
	const uint64_t nInitial = m_pFence->GetCompletedValue();
	if ( nInitial == UINT64_MAX )
	{
		FailDevice( "fence device removal", m_pDevice->GetDeviceRemovedReason() );
		return false;
	}
	if ( nInitial >= nValue )
		return true;
	// CPU command replay (including GPU-validation instrumentation) must issue
	// the queue Signal before the GPU fence deadline begins.
	FlushSubmissions();
	if ( m_bFailed )
		return false;
	if ( !CheckDevice( "fence SetEventOnCompletion", m_pFence->SetEventOnCompletion( nValue, m_hFenceEvent ) ) )
		return false;
	while ( m_pFence->GetCompletedValue() < nValue )
	{
		const DWORD nResult = WaitForSingleObject( m_hFenceEvent, 5000 );
		if ( nResult == WAIT_OBJECT_0 )
			continue;
		const HRESULT reason = m_pDevice->GetDeviceRemovedReason();
		FailDevice( nResult == WAIT_TIMEOUT ? "fence wait timed out" : "fence wait failed", FAILED( reason ) ? reason : HRESULT_FROM_WIN32( ERROR_TIMEOUT ) );
		return false;
	}
	const uint64_t nCompleted = m_pFence->GetCompletedValue();
	if ( nCompleted == UINT64_MAX )
	{
		FailDevice( "fence device removal", m_pDevice->GetDeviceRemovedReason() );
		return false;
	}
	return m_pFence->GetCompletedValue() >= nValue;
}

//-----------------------------------------------------------------------------
// Scene target and back buffer accessors
//-----------------------------------------------------------------------------
ID3D12Resource *CShaderDeviceDX12::SceneColor() const
{
	return m_pCurrentView ? m_pCurrentView->sceneColor.Get() : nullptr;
}

ID3D12Resource *CShaderDeviceDX12::SceneDepth() const
{
	return m_pCurrentView ? m_pCurrentView->sceneDepth.Get() : nullptr;
}

D3D12_CPU_DESCRIPTOR_HANDLE CShaderDeviceDX12::SceneRTV( bool bSRGB ) const
{
	D3D12_CPU_DESCRIPTOR_HANDLE handle = m_pCurrentView && m_pCurrentView->sceneRTVHeap ? m_pCurrentView->sceneRTVStart : D3D12_CPU_DESCRIPTOR_HANDLE{};
	if ( bSRGB && handle.ptr )
		handle.ptr += m_nRtvStride;
	return handle;
}

D3D12_CPU_DESCRIPTOR_HANDLE CShaderDeviceDX12::NullColorRTV( int samples ) const
{
	return { m_pCurrentView->sceneRTVStart.ptr + ( samples > 1 ? 3u : 2u ) * m_nRtvStride };
}

D3D12_CPU_DESCRIPTOR_HANDLE CShaderDeviceDX12::SceneDSV( DepthAccessDX12 access ) const
{
	return m_pCurrentView && m_pCurrentView->sceneDSVHeap ?
	    D3D12_CPU_DESCRIPTOR_HANDLE{ m_pCurrentView->sceneDSVStart.ptr + static_cast<UINT>( access ) * m_nDsvStride } :
	    D3D12_CPU_DESCRIPTOR_HANDLE{};
}

D3D12_CPU_DESCRIPTOR_HANDLE CShaderDeviceDX12::SceneReadOnlyDSV() const
{
	return SceneDSV( DepthAccessDX12::ReadOnlyDepthStencil );
}

uint32_t CShaderDeviceDX12::CurrentBackBufferIndex() const
{
	return m_pCurrentView && m_pCurrentView->swap ? m_pCurrentView->swap->GetCurrentBackBufferIndex() : 0;
}

ID3D12Resource *CShaderDeviceDX12::CurrentBackBuffer() const
{
	return m_pCurrentView && m_pCurrentView->swap ? m_pCurrentView->backBuffers[CurrentBackBufferIndex()] : nullptr;
}

D3D12_CPU_DESCRIPTOR_HANDLE CShaderDeviceDX12::CurrentBackBufferRTV() const
{
	D3D12_CPU_DESCRIPTOR_HANDLE handle = m_pCurrentView && m_pCurrentView->rtvHeap ? m_pCurrentView->rtvHeap->GetCPUDescriptorHandleForHeapStart() : D3D12_CPU_DESCRIPTOR_HANDLE{};
	handle.ptr += static_cast<SIZE_T>( CurrentBackBufferIndex() ) * m_nRtvStride;
	return handle;
}

//-----------------------------------------------------------------------------
// Purpose: Records a scene colour / depth state transition when the state changes
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::TransitionSceneColor( D3D12_RESOURCE_STATES state )
{
	if ( !m_pCurrentView || !SceneColor() || !CommandList() || m_pCurrentView->sceneColorState == state )
		return;
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = SceneColor();
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = m_pCurrentView->sceneColorState;
	barrier.Transition.StateAfter = state;
	m_Recorder.ResourceBarrier( 1, &barrier );
	m_pCurrentView->sceneColorState = state;
}

void CShaderDeviceDX12::TransitionSceneDepth( D3D12_RESOURCE_STATES state )
{
	if ( !m_pCurrentView || !SceneDepth() || !CommandList() )
		return;
	auto *previous = m_pCurrentView->sceneDepthStates;
	if ( previous[0] == state && previous[1] == state )
		return;
	D3D12_RESOURCE_BARRIER barriers[2]{};
	UINT count = 0;
	if ( previous[0] == previous[1] )
	{
		barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barriers[count++].Transition = { SceneDepth(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, previous[0], state };
	}
	else
	{
		for ( UINT plane = 0; plane < ARRAYSIZE( m_pCurrentView->sceneDepthStates ); ++plane )
		{
			if ( previous[plane] == state )
				continue;
			barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barriers[count++].Transition = { SceneDepth(), plane, previous[plane], state };
		}
	}
	m_Recorder.ResourceBarrier( count, barriers );
	previous[0] = previous[1] = state;
}

D3D12_RESOURCE_STATES CShaderDeviceDX12::SceneDepthState()
{
	if ( !m_pCurrentView )
		return D3D12_RESOURCE_STATE_DEPTH_WRITE;
	const auto *planes = m_pCurrentView->sceneDepthStates;
	if ( planes[0] != planes[1] )
		TransitionSceneDepth( planes[0] );
	return planes[0];
}

//-----------------------------------------------------------------------------
// Purpose: Creates the back-buffer RTVs and the scene colour/depth targets of a view
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::CreateViewTargets( View &view )
{
	D3D12_DESCRIPTOR_HEAP_DESC heap{};
	heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heap.NumDescriptors = kBackBufferCount;
	if ( FAILED( m_pDevice->CreateDescriptorHeap( &heap, IID_PPV_ARGS( &view.rtvHeap ) ) ) )
		return false;
	heap.NumDescriptors = 4;
	if ( FAILED( m_pDevice->CreateDescriptorHeap( &heap, IID_PPV_ARGS( &view.sceneRTVHeap ) ) ) )
		return false;
	heap.NumDescriptors = 4;
	heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	if ( FAILED( m_pDevice->CreateDescriptorHeap( &heap, IID_PPV_ARGS( &view.sceneDSVHeap ) ) ) )
		return false;
	view.ReleaseBackBuffers();
	view.backBuffers.SetCount( kBackBufferCount );
	for ( int i = 0; i < view.backBuffers.Count(); ++i )
		view.backBuffers[i] = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE handle = view.rtvHeap->GetCPUDescriptorHandleForHeapStart();
	for ( int i = 0; i < kBackBufferCount; ++i )
	{
		HRESULT hr = view.swap->GetBuffer( i, IID_PPV_ARGS( &view.backBuffers[i] ) );
		if ( FAILED( hr ) )
		{
			Warning( "ShaderAPIDX12: GetBuffer failed (0x%08x)\n", static_cast<unsigned>( hr ) );
			return false;
		}
		m_pDevice->CreateRenderTargetView( view.backBuffers[i], nullptr, handle );
		handle.ptr += m_nRtvStride;
	}
	D3D12_HEAP_PROPERTIES heapProperties{};
	heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC resource{};
	resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	resource.Width = view.width;
	resource.Height = view.height;
	resource.DepthOrArraySize = 1;
	resource.MipLevels = 1;
	resource.SampleDesc.Count = m_nSampleCount;
	resource.SampleDesc.Quality = m_nSampleQuality;
	resource.Format = SceneColorFormat();
	resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	D3D12_CLEAR_VALUE color{};
	color.Format = SceneColorFormat();
	color.Color[3] = 1;
	HRESULT hr = CreateCommittedResourceDX12( m_pDevice.Get(), &heapProperties, D3D12_HEAP_FLAG_NONE, &resource, D3D12_RESOURCE_STATE_RENDER_TARGET, &color, IID_PPV_ARGS( &view.sceneColor ), "scene targets", "scene color" );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: Create scene color failed (0x%08x)\n", static_cast<unsigned>( hr ) );
		return false;
	}
	view.sceneColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
	D3D12_RENDER_TARGET_VIEW_DESC colorView{};
	colorView.ViewDimension = m_nSampleCount > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
	const D3D12_CPU_DESCRIPTOR_HANDLE sceneViewStart = view.sceneRTVHeap->GetCPUDescriptorHandleForHeapStart();
	view.sceneRTVStart = sceneViewStart;
	colorView.Format = SceneColorFormat();
	m_pDevice->CreateRenderTargetView( view.sceneColor.Get(), &colorView, sceneViewStart );
	D3D12_CPU_DESCRIPTOR_HANDLE gammaView{ sceneViewStart.ptr + m_nRtvStride };
	m_pDevice->CreateRenderTargetView( view.sceneColor.Get(), &colorView, gammaView );
	colorView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	m_pDevice->CreateRenderTargetView( nullptr, &colorView, { gammaView.ptr + m_nRtvStride } );
	colorView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
	m_pDevice->CreateRenderTargetView( nullptr, &colorView, { gammaView.ptr + 2 * m_nRtvStride } );
	resource.Format = DXGI_FORMAT_R24G8_TYPELESS;
	resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	D3D12_CLEAR_VALUE depth{};
	depth.Format = SceneDepthFormat();
	depth.DepthStencil.Depth = 1;
	hr = CreateCommittedResourceDX12( m_pDevice.Get(), &heapProperties, D3D12_HEAP_FLAG_NONE, &resource, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth, IID_PPV_ARGS( &view.sceneDepth ), "scene targets", "scene depth" );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: Create scene depth failed (0x%08x)\n", static_cast<unsigned>( hr ) );
		return false;
	}
	view.sceneDepthStates[0] = view.sceneDepthStates[1] = D3D12_RESOURCE_STATE_DEPTH_WRITE;
	view.sceneDSVStart = view.sceneDSVHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
	dsv.Format = SceneDepthFormat();
	dsv.ViewDimension = m_nSampleCount > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
	for ( UINT access = 0; access < 4; ++access )
	{
		dsv.Flags = static_cast<D3D12_DSV_FLAGS>( access );
		m_pDevice->CreateDepthStencilView( view.sceneDepth.Get(), &dsv,
		    { view.sceneDSVStart.ptr + access * m_nDsvStride } );
	}
	return true;
}

//-----------------------------------------------------------------------------
static const char *ShaderApiDX12ColorSpaceName( DXGI_COLOR_SPACE_TYPE colorSpace )
{
	switch ( colorSpace )
	{
	case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
		return "scRGB";
	case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
		return "sRGB";
	case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
		return "PQ/P2020";
	default:
		return "other";
	}
}

static const char *ShaderApiDX12FormatName( DXGI_FORMAT format )
{
	return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? "R16G16B16A16_FLOAT" :
	    format == DXGI_FORMAT_R8G8B8A8_UNORM        ? "R8G8B8A8_UNORM" :
	                                                  "other";
}

//-----------------------------------------------------------------------------
void CShaderDeviceDX12::QueryDisplayHdr( View &view )
{
	m_nHdrDisplayStatus = 0;
	if ( !view.swap )
		return;
	Microsoft::WRL::ComPtr<IDXGIOutput> output;
	Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
	if ( FAILED( view.swap->GetContainingOutput( &output ) ) || FAILED( output.As( &output6 ) ) )
		return;
	DXGI_OUTPUT_DESC1 desc{};
	if ( FAILED( output6->GetDesc1( &desc ) ) )
		return;
	const bool bHdr = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
	const int nits = clamp( static_cast<int>( desc.MaxLuminance + 0.5f ), 80, 10000 );
	m_nHdrDisplayStatus = ( bHdr ? SHADERAPIDX12_HDR_DISPLAY_HDR : SHADERAPIDX12_HDR_DISPLAY_SDR ) | ( nits << 8 );
	DXGI_SWAP_CHAIN_DESC1 swapDesc{};
	view.swap->GetDesc1( &swapDesc );
	DXGI_COLOR_SPACE_TYPE swapColorSpace = swapDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ?
	    DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 :
	    DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
	const int nStatus = bHdr ? SHADERAPIDX12_HDR_DISPLAY_HDR : SHADERAPIDX12_HDR_DISPLAY_SDR;
	const float flPresentScale = g_pShaderAPIDX12 ? g_pShaderAPIDX12->PresentOutputScale() : 1.f;
	if ( m_nHdrLogFormat != static_cast<int>( swapDesc.Format ) || m_nHdrLogColorSpace != static_cast<int>( swapColorSpace ) ||
	    m_nHdrLogStatus != nStatus || fabsf( m_flHdrLogPresentScale - flPresentScale ) > 0.0001f )
	{
		m_nHdrLogFormat = static_cast<int>( swapDesc.Format );
		m_nHdrLogColorSpace = static_cast<int>( swapColorSpace );
		m_nHdrLogStatus = nStatus;
		m_flHdrLogPresentScale = flPresentScale;
		Msg( "ShaderAPIDX12: HDR chain format=%s colorSpace=%s display=%s maxNits=%d presentScale=%.4f\n",
		    ShaderApiDX12FormatName( swapDesc.Format ), ShaderApiDX12ColorSpaceName( swapColorSpace ),
		    nStatus == SHADERAPIDX12_HDR_DISPLAY_HDR ? "HDR" : "SDR", nits, flPresentScale );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Creates the swap chain and targets of a view; a zero-sized view stays suspended
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::CreateView( View &view, HWND hWnd, int nWidth, int nHeight )
{
	view.hwnd = hWnd;
	view.width = nWidth;
	view.height = nHeight;
	if ( nWidth <= 0 || nHeight <= 0 )
	{
		view.suspended = true;
		return true;
	}
	view.suspended = false;
	view.occluded = false;
	DXGI_SWAP_CHAIN_DESC1 desc{};
	desc.Width = nWidth;
	desc.Height = nHeight;
	desc.Format = m_PresentFormat;
	desc.BufferCount = kBackBufferCount;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	desc.SampleDesc.Count = 1;
	if ( m_bAllowTearing )
		desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
	// DLSS-G: the chain comes from the Streamline proxy factory so its Present is intercepted.
	IDXGIFactory6 *pFactory = m_FrameGen.SwapChainFactory() ? m_FrameGen.SwapChainFactory() : m_pFactory.Get();
	Microsoft::WRL::ComPtr<IDXGISwapChain1> swap;
	HRESULT hr = pFactory->CreateSwapChainForHwnd( m_pQueue.Get(), hWnd, &desc, nullptr, nullptr, &swap );
	if ( FAILED( hr ) )
	{
		// E_ACCESSDENIED: the HWND still owns a flip-model chain, typically one this device released while an
		// injected overlay/capture hook kept a reference to it.
		Warning( hr == E_ACCESSDENIED ?
		        "ShaderAPIDX12: CreateSwapChainForHwnd failed (0x%08x): the window still has a swap chain (an overlay or capture hook holds the previous one)\n" :
		        "ShaderAPIDX12: CreateSwapChainForHwnd failed (0x%08x)\n",
		    static_cast<unsigned>( hr ) );
		return false;
	}
	if ( FAILED( swap.As( &view.swap ) ) )
		return false;
	swap.Reset();
	// scRGB: linear Rec.709 primaries, values may exceed 1. Unsupported colour spaces keep the FP16 swap chain.
	// An 8-bit chain is plain sRGB and takes no explicit colour space.
	if ( m_PresentFormat == DXGI_FORMAT_R16G16B16A16_FLOAT )
	{
		UINT nColorSpaceSupport = 0;
		if ( SUCCEEDED( view.swap->CheckColorSpaceSupport( DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &nColorSpaceSupport ) ) && ( nColorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT ) )
		{
			const HRESULT hrColorSpace = view.swap->SetColorSpace1( DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 );
			if ( FAILED( hrColorSpace ) )
				Warning( "ShaderAPIDX12: SetColorSpace1(scRGB) failed (0x%08x); presenting FP16 without an explicit colour space\n", static_cast<unsigned>( hrColorSpace ) );
		}
		else
			Warning( "ShaderAPIDX12: scRGB swap-chain colour space unsupported; presenting FP16 without an explicit colour space\n" );
	}
	m_pFactory->MakeWindowAssociation( hWnd, DXGI_MWA_NO_ALT_ENTER );
	// The provider takes the chain over while it is the only reference and before any back buffer is acquired
	// (FSR replaces it with its frame-interpolation chain, XeFG with its proxy). Frame generation never runs in
	// exclusive fullscreen (ChangeMode drops it first), so the fullscreen transition only ever sees a native chain.
	if ( m_FrameGen.Kind() != FrameGenKindDX12::None && !m_FrameGen.AdoptSwapChain( view.swap, m_pQueue.Get(), g_pShaderAPIDX12 && g_pShaderAPIDX12->ProjectionIsInverted() ) )
	{
		Warning( "ShaderAPIDX12: frame generation could not adopt the swap chain: %s\n", m_FrameGen.LastError() );
		return false;
	}
	// Flip-model chains must ResizeBuffers after every fullscreen transition before presenting; no back buffer
	// has been acquired yet, so the chain is resized in place at its creation size.
	if ( !m_bWindowed && ( !EnterFullscreen( view, nWidth, nHeight ) || !CheckDevice( "ResizeBuffers", view.swap->ResizeBuffers( kBackBufferCount, nWidth, nHeight, m_PresentFormat, desc.Flags ) ) ) )
		return false;
	const bool bTargetsCreated = CreateViewTargets( view );
	if ( bTargetsCreated )
		QueryDisplayHdr( view );
	return bTargetsCreated;
}

//-----------------------------------------------------------------------------
// Purpose: Takes exclusive fullscreen. DXGI refuses it while another window is in front (Explorer can keep the
//          foreground after a launch): the view then stays a fullscreen-sized window, marked released, and Present
//          retries when the window comes to the front. Returns false only when the device failed.
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::SetExclusiveFullscreen( View &view )
{
	const HRESULT hr = view.swap->SetFullscreenState( TRUE, nullptr );
	if ( hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE )
	{
		Warning( "ShaderAPIDX12: exclusive fullscreen refused while another window is in front; "
				 "retrying when the game window comes to the front\n" );
		view.fullscreenReleased = true;
		view.fullscreenWasForeground = GetForegroundWindow() == view.hwnd;
		return true;
	}
	return CheckDevice( "SetFullscreenState", hr );
}

//-----------------------------------------------------------------------------
// Purpose: Takes exclusive fullscreen at the view's size. SetFullscreenState keeps the output's current mode and
//          stretches the window over it; D3D9's Reset switched the display to the back-buffer size, so do that here.
//          An output without that mode gets its closest one, and DXGI scales the buffers to it.
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::EnterFullscreen( View &view, int nWidth, int nHeight )
{
	if ( !SetExclusiveFullscreen( view ) )
		return false;
	if ( view.fullscreenReleased )
		return true;
	DXGI_MODE_DESC target{};
	target.Width = nWidth;
	target.Height = nHeight;
	target.Format = DXGI_FORMAT_UNKNOWN;
	const HRESULT hr = view.swap->ResizeTarget( &target );
	if ( FAILED( hr ) )
		Warning( "ShaderAPIDX12: ResizeTarget(%dx%d) failed (0x%08x)\n", nWidth, nHeight, static_cast<unsigned>( hr ) );
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Resizes a view's swap chain and recreates its targets. Like D3D9's Present, it never runs the engine's
//          mode-change listeners: they re-apply the engine's configured mode and are only valid inside ChangeMode.
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::ResizeView( View &view, int nWidth, int nHeight, bool bForceBuffers )
{
	FlushSubmissions();
	if ( nWidth <= 0 || nHeight <= 0 )
	{
		view.suspended = true;
		return true;
	}
	if ( view.swap && !view.suspended && !bForceBuffers && nWidth == view.width && nHeight == view.height )
		return true;
	if ( m_bRecording && !Submit( false ) )
		return false;
	if ( !WaitForFence( view.lastFence ) )
		return false;
	view.sceneColor.Reset();
	view.sceneDepth.Reset();
	view.ReleaseBackBuffers();
	view.rtvHeap.Reset();
	view.sceneRTVHeap.Reset();
	view.sceneDSVHeap.Reset();
	view.width = nWidth;
	view.height = nHeight;
	view.suspended = false;
	view.occluded = false;
	if ( !view.swap )
		return CreateView( view, view.hwnd, nWidth, nHeight );
	DXGI_SWAP_CHAIN_DESC1 old{};
	if ( FAILED( view.swap->GetDesc1( &old ) ) )
		return false;
	m_FrameGen.BeforeResize( view.swap.Get() );
	if ( view.fullscreenReleased )
	{
		view.fullscreenReleased = false;
		if ( !m_bWindowed && !EnterFullscreen( view, nWidth, nHeight ) )
			return false;
	}
	HRESULT hr = view.swap->ResizeBuffers( kBackBufferCount, nWidth, nHeight, m_PresentFormat, old.Flags );
	if ( !CheckDevice( "ResizeBuffers", hr ) )
		return false;
	if ( !CreateViewTargets( view ) )
		return false;
	QueryDisplayHdr( view );
	if ( !m_FrameGen.AfterResize( nWidth, nHeight ) )
		Warning( "ShaderAPIDX12: frame generation could not follow the resize to %dx%d: %s\n", nWidth, nHeight, m_FrameGen.LastError() );
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Applies a new windowed/vsync/MSAA/back-buffer configuration to every view
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::ChangeMode( const ShaderDeviceInfo_t &info )
{
	if ( !IsRecordingOwner() )
		return false;
	FlushSubmissions();
	if ( !SupportsMSAA( MAX( 1, info.m_nAASamples ), info.m_nAAQuality ) )
		return false;
	RECT newRect{};
	if ( m_pCurrentView )
		GetClientRect( m_pCurrentView->hwnd, &newRect );
	const int nNewWidth = info.m_DisplayMode.m_nWidth > 0 ? info.m_DisplayMode.m_nWidth : newRect.right - newRect.left;
	const int nNewHeight = info.m_DisplayMode.m_nHeight > 0 ? info.m_DisplayMode.m_nHeight : newRect.bottom - newRect.top;
	const bool bResize = m_pCurrentView && ( nNewWidth != m_nWidth || nNewHeight != m_nHeight );
	const bool bDropFrameGen = !info.m_bWindowed && m_FrameGen.Kind() != FrameGenKindDX12::None;

	if ( m_bRecording && !Submit( true ) )
		return false;
	for ( View *pView : m_Views )
		if ( !WaitForFence( pView->lastFence ) )
			return false;
	// Frame generation is windowed/borderless only: leave it (natively re-created chains) before going fullscreen.
	// A pending request from this frame is dropped with it; the shader API re-requests when windowed again.
	if ( !info.m_bWindowed )
		m_PendingSelect.valid = false;
	if ( bDropFrameGen )
	{
		ReleaseViewResources();
		SelectFrameGen( FrameGenKindDX12::None, 2, false );
		if ( !CreateViewResources() )
			return false;
	}
	const bool bFullscreen = !info.m_bWindowed;
	const bool bFullscreenChanged = m_bWindowed != info.m_bWindowed;
	for ( View *pView : m_Views )
	{
		if ( !pView->swap || !bFullscreenChanged )
			continue;
		pView->fullscreenReleased = false;
		if ( bFullscreen ? !SetExclusiveFullscreen( *pView ) : !CheckDevice( "SetFullscreenState", pView->swap->SetFullscreenState( FALSE, nullptr ) ) )
			return false;
	}
	m_bWindowed = info.m_bWindowed;
	// ResizeBuffers does not change the exclusive output mode: switch the output to the new size, as D3D9's Reset did.
	if ( bFullscreen && ( bResize || bFullscreenChanged ) && m_pCurrentView->swap && !m_pCurrentView->fullscreenReleased )
	{
		DXGI_MODE_DESC target{};
		target.Width = nNewWidth;
		target.Height = nNewHeight;
		target.Format = DXGI_FORMAT_UNKNOWN;
		const HRESULT hr = m_pCurrentView->swap->ResizeTarget( &target );
		if ( FAILED( hr ) )
		{
			Warning( "ShaderAPIDX12: ResizeTarget(%dx%d) failed (0x%08x)\n", nNewWidth, nNewHeight, static_cast<unsigned>( hr ) );
			return false;
		}
	}
	m_bWaitForVsync = info.m_bWaitForVSync;
	const int nSamples = MAX( 1, info.m_nAASamples ), nQuality = info.m_nAAQuality;
	const bool bSamplesChanged = nSamples != m_nSampleCount || nQuality != m_nSampleQuality;
	if ( bSamplesChanged )
	{
		m_nSampleCount = nSamples;
		m_nSampleQuality = nQuality;
	}
	// The swap chain is always single-sampled. Rebuild the scene targets on the
	// existing chain rather than creating a second flip chain for the same HWND.
	const bool bForceBuffers = bFullscreenChanged || bSamplesChanged;
	if ( bForceBuffers )
		for ( View *pView : m_Views )
			if ( pView != m_pCurrentView && pView->swap && !ResizeView( *pView, pView->width, pView->height, true ) )
				return false;
	if ( m_pCurrentView )
	{
		RECT rect{};
		GetClientRect( m_pCurrentView->hwnd, &rect );
		const int nWidth = info.m_DisplayMode.m_nWidth > 0 ? info.m_DisplayMode.m_nWidth : rect.right - rect.left;
		const int nHeight = info.m_DisplayMode.m_nHeight > 0 ? info.m_DisplayMode.m_nHeight : rect.bottom - rect.top;
		if ( !ResizeView( *m_pCurrentView, nWidth, nHeight, bForceBuffers ) )
			return false;
		m_nWidth = m_pCurrentView->width;
		m_nHeight = m_pCurrentView->height;
	}
	// RT_SIZE_* textures belong to the material system. Rebuild them against
	// the published framebuffer size, not the dimensions of the old swap chain.
	if ( bResize && g_pShaderDeviceMgrDX12 && g_pShaderDeviceMgrDX12->HostShaderUtil() )
	{
		IShaderUtil *pShaderUtil = g_pShaderDeviceMgrDX12->HostShaderUtil();
		pShaderUtil->ReleaseShaderObjects();
		pShaderUtil->RestoreShaderObjects( Sys_GetFactoryThis() );
	}
	// The engine's listener applies the window style and placement, so a change that touches no D3D resource
	// (only the window border) still needs it, as every DX9 mode change reset the device and notified.
	if ( g_pShaderDeviceMgrDX12 )
		g_pShaderDeviceMgrDX12->NotifyModeChange();
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Releases targets and swap chains while the owning provider is still selected
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::ReleaseViewResources()
{
	for ( View *pView : m_Views )
	{
		pView->sceneColor.Reset();
		pView->sceneDepth.Reset();
		pView->ReleaseBackBuffers();
		pView->rtvHeap.Reset();
		pView->sceneRTVHeap.Reset();
		pView->sceneDSVHeap.Reset();
		m_FrameGen.ReleaseSwapChain( pView->swap );
	}
}

bool CShaderDeviceDX12::CreateViewResources()
{
	for ( View *pView : m_Views )
		if ( !CreateView( *pView, pView->hwnd, pView->width, pView->height ) )
			return false;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Switches the provider kind; DLSS-G swaps the presenting queue for a Streamline proxy queue (and back)
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::SelectFrameGen( FrameGenKindDX12 kind, uint32_t nMultiplier, bool bHudless )
{
	ID3D12CommandQueue *pQueue = m_pQueue.Get();
	const bool bOk = m_FrameGen.Select( kind, nMultiplier, bHudless, pQueue );
	if ( pQueue != m_pQueue.Get() )
		m_pQueue.Attach( pQueue ); // the provider created it with one reference for us
	m_PresentFormat = m_FrameGen.PresentFormat();
	m_nPresentFormat = static_cast<int>( m_PresentFormat );
	return bOk;
}

//-----------------------------------------------------------------------------
// Purpose: Applies the pending kind switch (F5): worker drained, GPU idle, chains released, provider selected,
//          chains created again through the provider. Failure falls back to the native chain (status -2).
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::ApplyFrameGenSelect()
{
	if ( !m_PendingSelect.valid || !IsRecordingOwner() || m_bFailed )
		return;
	const PendingSelectDX12 request = m_PendingSelect;
	m_PendingSelect.valid = false;
	FlushSubmissions();
	if ( m_bRecording && !Submit( true ) )
	{
		m_bSelectFailed = true;
		return;
	}
	for ( View *pView : m_Views )
		if ( !WaitForFence( pView->lastFence ) )
			return;
	// A provider switch only replaces our private presentation resources; it
	// does not change the window's display mode. The engine's mode callback
	// mutates the HWND and deadlocks here when Present runs on the material
	// worker while the window thread waits for that worker to finish.
	ReleaseViewResources();
	bool bOk = SelectFrameGen( request.kind, request.multiplier, request.hudless );
	bool bViews = CreateViewResources();
	if ( bOk && !bViews )
	{
		// Adoption failed: back to the native chain so the frame keeps presenting.
		bOk = false;
		ReleaseViewResources();
		SelectFrameGen( FrameGenKindDX12::None, 2, false );
		bViews = CreateViewResources();
	}
	if ( !bViews )
	{
		FailDevice( "frame generation swap chain", E_FAIL );
		return;
	}
	m_bSelectFailed = !bOk && request.kind != FrameGenKindDX12::None;
	if ( m_pCurrentView )
	{
		m_nWidth = m_pCurrentView->width;
		m_nHeight = m_pCurrentView->height;
	}
}

void CShaderDeviceDX12::SetFrameGenFpsLimit( float flFps )
{
	if ( !IsRecordingOwner() )
		return;
	FlushSubmissions();
	// XeLL's sleep mode must change with the GPU idle; Reflex tolerates a live queue.
	if ( m_FrameGen.Kind() == FrameGenKindDX12::XeFG && !SubmitAndWaitForGpu() )
		return;
	m_FrameGen.SetFpsLimit( flFps );
}

//-----------------------------------------------------------------------------
// Purpose: Replays recorded commands onto the native list; the device performs descriptor copies
//-----------------------------------------------------------------------------
void CCommandRecorderDX12::Replay( ID3D12GraphicsCommandList *list, ID3D12Device *device, const unsigned char *data,
    size_t size, ConstantState &constants, bool warmPipelinesOnly )
{
	ZoneNamedN( replayZone, "DX12 CommandReplay", DX12_ZONES_ACTIVE );
	size_t offset = 0;
	ID3D12GraphicsCommandList2 *list2 = nullptr; // queried on the first breadcrumb of this replay
	if ( constants.nativeList != list )
	{
		constants.nativeList = list;
		constants.bound.root = nullptr;
		constants.bound.heaps[0] = constants.bound.heaps[1] = nullptr;
		constants.bound.used = 0;
		constants.drawPipeline = nullptr;
		constants.drawStencil = UINT_MAX;
	}
	auto &bound = constants.bound;
	uint64_t binds[BindCounterCount]{};
	auto &drawPipeline = constants.drawPipeline;
	auto &drawStencil = constants.drawStencil;
	while ( offset < size )
	{
		Header header;
		memcpy( &header, data + offset, sizeof( header ) );
		if ( header.op == Op::ExternalCommand || header.op == Op::SetPipelineState )
			drawPipeline = nullptr;
		if ( header.op == Op::ExternalCommand || header.op == Op::OMSetStencilRef )
			drawStencil = UINT_MAX;
		const unsigned char *p = data + offset + sizeof( Header );
		offset += header.size;
		const auto get = [&]( auto &value )
		{
			memcpy( &value, p, sizeof( value ) );
			p += sizeof( value );
		};
		if ( ( header.op >= Op::SetGraphicsRootSignature && header.op <= Op::SetGraphicsRoot32BitConstants ) ||
		    header.op == Op::SetDescriptorHeaps || header.op == Op::ExternalCommand )
			bound.root = nullptr;
		if ( header.op == Op::SetDescriptorHeaps || header.op == Op::ExternalCommand )
			bound.heaps[0] = bound.heaps[1] = nullptr;
		switch ( header.op )
		{
		case Op::DrawBindings:
		{
			const auto &next = *reinterpret_cast<const DrawBindings *>( p );
			const bool reset = bound.root != next.root;
			if ( reset )
			{
				list->SetGraphicsRootSignature( next.root );
				bound.root = next.root;
				bound.used = 0;
				++binds[Root];
			}
			if ( bound.heaps[0] != next.heaps[0] || bound.heaps[1] != next.heaps[1] )
			{
				list->SetDescriptorHeaps( 2, next.heaps );
				memcpy( bound.heaps, next.heaps, sizeof( next.heaps ) );
				bound.used = 0;
				++binds[Heaps];
			}
			for ( uint64_t pending = next.used; pending; pending &= pending - 1 )
			{
				unsigned long slot;
				_BitScanForward64( &slot, pending );
				const uint64_t bit = uint64_t( 1 ) << slot;
				uint64_t value = next.values[slot];
				if ( !value && ( slot == 0 || slot == 2 ) )
					value = constants.srv.ptr + ( slot == 2 ? 16u * constants.stride : 0 );
				if ( ( bound.used & bit ) && bound.values[slot] == value )
					continue;
				if ( next.tables & bit )
				{
					list->SetGraphicsRootDescriptorTable( slot, { value } );
					++binds[Tables];
				}
				else if ( next.srvs & bit )
				{
					list->SetGraphicsRootShaderResourceView( slot, value );
					++binds[Srvs];
				}
				else if ( next.uavs & bit )
					list->SetGraphicsRootUnorderedAccessView( slot, value );
				else
				{
					list->SetGraphicsRootConstantBufferView( slot, value );
					++binds[Cbvs];
				}
				bound.values[slot] = value;
			}
			bound.used |= next.used;
			break;
		}
		case Op::OMSetRenderTargets:
		{
			UINT count, single, stored, hasDepth;
			get( count );
			get( single );
			get( stored );
			get( hasDepth );
			D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8];
			memcpy( rtvs, p, stored * sizeof( D3D12_CPU_DESCRIPTOR_HANDLE ) );
			p += stored * sizeof( D3D12_CPU_DESCRIPTOR_HANDLE );
			D3D12_CPU_DESCRIPTOR_HANDLE dsv;
			get( dsv );
			list->OMSetRenderTargets( count, stored ? rtvs : nullptr, single, hasDepth ? &dsv : nullptr );
			break;
		}
		case Op::OMSetStencilRef:
		{
			UINT value;
			get( value );
			list->OMSetStencilRef( value );
			break;
		}
		case Op::RSSetViewports:
		{
			UINT count;
			get( count );
			D3D12_VIEWPORT viewports[16];
			memcpy( viewports, p, count * sizeof( D3D12_VIEWPORT ) );
			list->RSSetViewports( count, viewports );
			break;
		}
		case Op::RSSetScissorRects:
		{
			UINT count;
			get( count );
			D3D12_RECT rects[16];
			memcpy( rects, p, count * sizeof( D3D12_RECT ) );
			list->RSSetScissorRects( count, rects );
			break;
		}
		case Op::SetGraphicsRootSignature:
		{
			ID3D12RootSignature *root;
			get( root );
			list->SetGraphicsRootSignature( root );
			break;
		}
		case Op::SetGraphicsRootDescriptorTable:
		{
			UINT index;
			D3D12_GPU_DESCRIPTOR_HANDLE table;
			get( index );
			get( table );
			list->SetGraphicsRootDescriptorTable( index, table );
			break;
		}
		case Op::SetGraphicsRootConstantBufferView:
		{
			UINT index;
			D3D12_GPU_VIRTUAL_ADDRESS address;
			get( index );
			get( address );
			list->SetGraphicsRootConstantBufferView( index, address );
			break;
		}
		case Op::SetGraphicsRootUnorderedAccessView:
		{
			UINT index;
			D3D12_GPU_VIRTUAL_ADDRESS address;
			get( index );
			get( address );
			list->SetGraphicsRootUnorderedAccessView( index, address );
			break;
		}
		case Op::SetGraphicsRootShaderResourceView:
		{
			UINT index;
			D3D12_GPU_VIRTUAL_ADDRESS address;
			get( index );
			get( address );
			list->SetGraphicsRootShaderResourceView( index, address );
			break;
		}
		case Op::SetGraphicsRoot32BitConstants:
		{
			UINT index, count, first;
			get( index );
			get( count );
			get( first );
			UINT values[64];
			memcpy( values, p, ( count < 64 ? count : 64 ) * 4 );
			list->SetGraphicsRoot32BitConstants( index, count, values, first );
			break;
		}
		case Op::SetPipelineState:
		{
			ID3D12PipelineState *pso;
			get( pso );
			list->SetPipelineState( pso );
			break;
		}
		case Op::SetDescriptorHeaps:
		{
			UINT count;
			get( count );
			ID3D12DescriptorHeap *heaps[2] = {};
			memcpy( heaps, p, count * sizeof( void * ) );
			list->SetDescriptorHeaps( count, heaps );
			break;
		}
		case Op::IASetVertexBuffers:
		{
			UINT start, count, stored;
			get( start );
			get( count );
			get( stored );
			D3D12_VERTEX_BUFFER_VIEW views[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
			memcpy( views, p, stored * sizeof( D3D12_VERTEX_BUFFER_VIEW ) );
			list->IASetVertexBuffers( start, count, stored ? views : nullptr );
			break;
		}
		case Op::IASetIndexBuffer:
		{
			UINT present;
			D3D12_INDEX_BUFFER_VIEW view;
			get( present );
			get( view );
			list->IASetIndexBuffer( present ? &view : nullptr );
			break;
		}
		case Op::IASetPrimitiveTopology:
		{
			D3D12_PRIMITIVE_TOPOLOGY topology;
			get( topology );
			list->IASetPrimitiveTopology( topology );
			break;
		}
		case Op::PipelineDraw:
		{
			RecordedPipelineDX12 *request;
			UINT stencil, indexed, count, instances, first;
			get( request );
			get( stencil );
			get( indexed );
			get( count );
			get( instances );
			get( first );
			ID3D12PipelineState *pso = warmPipelinesOnly ? request->ResolveWarmForDraw() : request->ResolveForDraw();
			if ( !pso )
				break; // A refusal, or a pipeline still compiling without a fallback, drops this draw.
			if ( drawPipeline != pso )
			{
				list->SetPipelineState( pso );
				++binds[Pipelines];
			}
			if ( drawStencil != stencil )
				list->OMSetStencilRef( stencil );
			drawPipeline = pso;
			drawStencil = stencil;
			if ( indexed )
				list->DrawIndexedInstanced( count, instances, first, 0, 0 );
			else
				list->DrawInstanced( count, instances, first, 0 );
			break;
		}
		case Op::DrawInstanced:
		{
			UINT a, b, c, d;
			get( a );
			get( b );
			get( c );
			get( d );
			list->DrawInstanced( a, b, c, d );
			break;
		}
		case Op::DrawIndexedInstanced:
		{
			UINT a, b, c, e;
			INT d;
			get( a );
			get( b );
			get( c );
			get( d );
			get( e );
			list->DrawIndexedInstanced( a, b, c, d, e );
			break;
		}
		case Op::ResourceBarrier:
		{
			UINT count;
			get( count );
			D3D12_RESOURCE_BARRIER barriers[16];
			for ( UINT done = 0; done < count; )
			{
				const UINT n = ( count - done ) < 16 ? count - done : 16;
				memcpy( barriers, p + done * sizeof( D3D12_RESOURCE_BARRIER ), n * sizeof( D3D12_RESOURCE_BARRIER ) );
				list->ResourceBarrier( n, barriers );
				done += n;
			}
			break;
		}
		case Op::CopyBufferRegion:
		{
			ID3D12Resource *dst, *src;
			UINT64 dstOffset, srcOffset, bytes;
			get( dst );
			get( dstOffset );
			get( src );
			get( srcOffset );
			get( bytes );
			list->CopyBufferRegion( dst, dstOffset, src, srcOffset, bytes );
			break;
		}
		case Op::CopyTextureRegion:
		{
			D3D12_TEXTURE_COPY_LOCATION dst, src;
			UINT x, y, z, hasBox;
			D3D12_BOX box;
			get( dst );
			get( x );
			get( y );
			get( z );
			get( src );
			get( hasBox );
			get( box );
			list->CopyTextureRegion( &dst, x, y, z, &src, hasBox ? &box : nullptr );
			break;
		}
		case Op::CopyResource:
		{
			ID3D12Resource *dst, *src;
			get( dst );
			get( src );
			list->CopyResource( dst, src );
			break;
		}
		case Op::ResolveSubresource:
		{
			ID3D12Resource *dst, *src;
			UINT dstSub, srcSub;
			DXGI_FORMAT format;
			get( dst );
			get( dstSub );
			get( src );
			get( srcSub );
			get( format );
			list->ResolveSubresource( dst, dstSub, src, srcSub, format );
			break;
		}
		case Op::ClearRenderTargetView:
		{
			D3D12_CPU_DESCRIPTOR_HANDLE rtv;
			FLOAT color[4];
			UINT count, stored;
			get( rtv );
			get( color );
			get( count );
			get( stored );
			D3D12_RECT rects[16];
			memcpy( rects, p, ( stored < 16 ? stored : 16 ) * sizeof( D3D12_RECT ) );
			list->ClearRenderTargetView( rtv, color, count, stored ? rects : nullptr );
			break;
		}
		case Op::ClearDepthStencilView:
		{
			D3D12_CPU_DESCRIPTOR_HANDLE dsv;
			D3D12_CLEAR_FLAGS flags;
			FLOAT depth;
			UINT stencil, count, stored;
			get( dsv );
			get( flags );
			get( depth );
			get( stencil );
			get( count );
			get( stored );
			D3D12_RECT rects[16];
			memcpy( rects, p, ( stored < 16 ? stored : 16 ) * sizeof( D3D12_RECT ) );
			list->ClearDepthStencilView( dsv, flags, depth, static_cast<UINT8>( stencil ), count, stored ? rects : nullptr );
			break;
		}
		case Op::BeginQuery:
		{
			ID3D12QueryHeap *heap;
			D3D12_QUERY_TYPE type;
			UINT index;
			get( heap );
			get( type );
			get( index );
			list->BeginQuery( heap, type, index );
			break;
		}
		case Op::EndQuery:
		{
			ID3D12QueryHeap *heap;
			D3D12_QUERY_TYPE type;
			UINT index;
			get( heap );
			get( type );
			get( index );
			list->EndQuery( heap, type, index );
			break;
		}
		case Op::ConstantArena:
			get( constants.mapped );
			get( constants.cursor );
			break;
		case Op::UploadConstant:
		{
			UINT slot, bytes, reserve;
			get( slot );
			get( bytes );
			get( reserve );
			const UINT padded = ( reserve + 255 ) & ~255u;
			memcpy( constants.mapped, p, bytes );
			if ( bytes == reserve && padded != bytes )
				memset( constants.mapped + bytes, 0, padded - bytes );
			constants.addresses[slot] = constants.cursor;
			constants.sizes[slot] = padded;
			constants.mapped += padded;
			constants.cursor += padded;
			break;
		}
		case Op::WriteNativeCbvTable:
		{
			D3D12_CPU_DESCRIPTOR_HANDLE dst;
			UINT stride, stage, live;
			D3D12_GPU_VIRTUAL_ADDRESS zero;
			get( dst );
			get( stride );
			get( stage );
			get( live );
			get( zero );
			for ( unsigned i = 0; i < 8; ++i, dst.ptr += stride )
			{
				const UINT slot = stage * 8 + i;
				const bool bound = ( live & ( 1u << i ) ) != 0;
				const D3D12_CONSTANT_BUFFER_VIEW_DESC view{ bound ? constants.addresses[slot] : zero, bound ? constants.sizes[slot] : 256u };
				device->CreateConstantBufferView( &view, dst );
			}
			break;
		}
		case Op::ResolveSrvTable:
		case Op::ResolvePinnedSrvTable:
		{
			const auto &in = *reinterpret_cast<const SrvPacket *>( p );
			constants.stride = in.stride;
			constants.srv = in.gpu;
			if ( !in.missing )
			{
				uint64_t hash = 0;
				for ( unsigned i = 0; i < 16; ++i )
					hash = ( hash ^ in.set.sources[i].ptr ) * 1099511628211ull;
				auto &entry = constants.entries[Mix32HashFunctor()( uint32_t( hash ) ^ uint32_t( hash >> 32 ) ) % ARRAYSIZE( constants.entries )];
				if ( header.op != Op::ResolvePinnedSrvTable && entry.fence == in.fence &&
				    entry.generation == in.generation && entry.epoch == in.epoch &&
				    !memcmp( &entry.set, &in.set, sizeof( in.set ) ) )
				{
					constants.srv = entry.gpu;
					++binds[SrvHits];
					break;
				}
				const UINT count = 32;
				device->CopyDescriptors( 1, &in.cpu, &count, count, in.set.sources, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
				entry = { in.set, in.fence, in.generation, in.epoch, in.gpu };
				++binds[SrvCopies];
				break;
			}
			auto *view = reinterpret_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC *>( &in + 1 );
			D3D12_CPU_DESCRIPTOR_HANDLE dest[32], src[32];
			UINT count = 0;
			for ( UINT i = 0; i < 32; ++i )
			{
				const D3D12_CPU_DESCRIPTOR_HANDLE address{ in.cpu.ptr + SIZE_T( i ) * in.stride };
				if ( !( in.missing & ( 1u << i ) ) )
				{
					dest[count] = address;
					src[count++] = in.set.sources[i];
					continue;
				}
				auto srv = *view++;
				if ( !srv.Shader4ComponentMapping )
					srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				if ( !srv.ViewDimension )
					srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				if ( srv.Format == DXGI_FORMAT_UNKNOWN )
					srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				if ( srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && !srv.Texture2D.MipLevels )
					srv.Texture2D.MipLevels = 1;
				device->CreateShaderResourceView( in.set.textures[i], &srv, address );
			}
			if ( count )
				device->CopyDescriptors( count, dest, nullptr, count, src, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
			break;
		}
		case Op::CopyDescriptorTable:
		{
			D3D12_CPU_DESCRIPTOR_HANDLE destination;
			UINT count, pad;
			get( destination );
			get( count );
			get( pad );
			D3D12_CPU_DESCRIPTOR_HANDLE sources[32];
			const UINT n = count < 32 ? count : 32;
			memcpy( sources, p, n * sizeof( D3D12_CPU_DESCRIPTOR_HANDLE ) );
			device->CopyDescriptors( 1, &destination, &n, n, sources, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
			break;
		}
		case Op::ResolveQueryData:
		{
			ID3D12QueryHeap *heap;
			D3D12_QUERY_TYPE type;
			UINT start, count;
			ID3D12Resource *dst;
			UINT64 destOffset;
			get( heap );
			get( type );
			get( start );
			get( count );
			get( dst );
			get( destOffset );
			list->ResolveQueryData( heap, type, start, count, dst, destOffset );
			break;
		}
		case Op::BeginEvent:
		case Op::SetMarker:
		{
			UINT n = 0;
			while ( n < 63 && p[n] )
				++n;
			if ( header.op == Op::BeginEvent )
				list->BeginEvent( 1, p, n + 1 );
			else
				list->SetMarker( 1, p, n + 1 );
			break;
		}
		case Op::EndEvent:
			list->EndEvent();
			break;
		case Op::ExternalCommand:
		{
			ExternalFnDX12 fn;
			uint32_t bytes, copy;
			get( fn );
			get( bytes );
			get( copy );
			const size_t fixed = sizeof( Header ) + sizeof( fn ) + 8;
			if ( header.size < fixed || bytes != copy || bytes > header.size - fixed || offset > size || !fn )
			{
				Warning( "ShaderAPIDX12: malformed external command (%u payload bytes in a %u-byte record)\n", bytes, header.size );
				break;
			}
			fn( list, device, p );
			break;
		}
		case Op::WriteBufferImmediate:
		{
			D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter;
			D3D12_WRITEBUFFERIMMEDIATE_MODE mode;
			get( parameter );
			get( mode );
			if ( !list2 && FAILED( list->QueryInterface( IID_PPV_ARGS( &list2 ) ) ) )
				break;
			list2->WriteBufferImmediate( 1, &parameter, &mode );
			break;
		}
		}
	}
	for ( unsigned i = 0; i < BindCounterCount; ++i )
		if ( binds[i] )
			m_BindCounts[i].fetch_add( binds[i], std::memory_order_relaxed );
	if ( list2 )
		list2->Release();
}

void CShaderDeviceDX12::DrainRecording()
{
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->FinishPreparedModelRange();
	m_Recorder.Flush();
	DrainSubmissions();
	const auto &frame = m_Frames[m_nFrameIndex];
	for ( int i = 0; i < frame.workerQueued; ++i )
		frame.workerSlots[i]->ready.Wait();
}

//-----------------------------------------------------------------------------
// Purpose: Leaves fullscreen and destroys every view
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::ReleaseViews()
{
	FlushSubmissions();
	for ( View *pView : m_Views )
	{
		if ( pView->swap && !m_bWindowed )
			pView->swap->SetFullscreenState( FALSE, nullptr );
		pView->ReleaseBackBuffers();
		m_FrameGen.ReleaseSwapChain( pView->swap );
	}
	m_Views.PurgeAndDeleteElements();
	m_pCurrentView = nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: Executes one queued operation (on the worker, or inline without one)
//-----------------------------------------------------------------------------
HRESULT CShaderDeviceDX12::RunSubmission( const SubmitOpDX12 &op )
{
	HRESULT hr = S_OK;
	switch ( op.kind )
	{
	case SubmitOpDX12::Replay:
		m_Recorder.Replay( op.list, m_pDevice.Get(), op.chunk, op.chunkBytes, *op.constants );
		{
			AUTO_LOCK( m_ChunkMutex );
			m_FreeChunks.AddToTail( op.chunk );
		}
		break;
	case SubmitOpDX12::WorkerSegmentRef:
		// Descriptor copies and native CBV writes must have run before the job records static table bindings.
		for ( unsigned i = 0; i < ARRAYSIZE( m_RecordLanes ); ++i )
			m_RecordLanes[i].Wait( op.laneEnds[i] );
		StartPreparedModelJob( op.segments[op.segmentSequence]->job );
		break;
	case SubmitOpDX12::Reset:
		hr = op.allocator->Reset();
		if ( SUCCEEDED( hr ) )
			hr = op.list->Reset( op.allocator, nullptr );
		break;
	case SubmitOpDX12::Execute:
	{
		ZoneNamedN( submitZone, "DX12 Submit Execute", DX12_ZONES_ACTIVE );
		hr = op.list->Close();
		// No caster segments: the scene lists alone fit in the fixed submission array.
		ID3D12CommandList *serialLists[3] = { op.list };
		UINT count = 1;
		for ( unsigned i = 0; i < ARRAYSIZE( op.extraLists ) && op.extraLists[i]; ++i )
		{
			m_RecordLanes[i].Wait( op.laneEnds[i] );
			const HRESULT closed = op.extraLists[i]->Close();
			if ( FAILED( closed ) )
				hr = closed;
			serialLists[count++] = op.extraLists[i];
		}
		if ( op.segmentCount )
		{
			ID3D12CommandList *lists[3 + 2 * kMaxWorkerSegments];
			UINT out = 0, next = 0;
			for ( UINT scene = 0; scene < count; ++scene )
			{
				lists[out++] = serialLists[scene];
				while ( next < op.segmentCount && op.segments[next]->afterSceneList == scene )
				{
					WorkerSegment &segment = *op.segments[next++];
					segment.ready.Wait();
					const HRESULT recorded = segment.result.load( std::memory_order_acquire );
					if ( FAILED( recorded ) )
						hr = recorded;
					const HRESULT closed = segment.continuation->Close();
					if ( FAILED( closed ) )
						hr = closed;
					lists[out++] = segment.list.Get();
					lists[out++] = segment.continuation.Get();
				}
			}
			Assert( next == op.segmentCount );
			if ( SUCCEEDED( hr ) )
				m_pQueue->ExecuteCommandLists( out, lists );
		}
		else if ( SUCCEEDED( hr ) )
			m_pQueue->ExecuteCommandLists( count, serialLists );
		// Signal even after a failed Close so fence waits cannot hang; the error is reported at the next flush.
		const HRESULT hrSignal = m_pQueue->Signal( m_pFence.Get(), op.value );
		if ( SUCCEEDED( hr ) )
			hr = hrSignal;
		break;
	}
	case SubmitOpDX12::Present:
	{
		ZoneNamedN( nativePresent, "DX12 DXGI Present", DX12_ZONES_ACTIVE );
		m_FrameGen.BeforePresent( op.frameId, op.framegenActive );
		TracePipelinePresent();
		hr = op.swap->Present( op.interval, op.flags );
		m_FrameGen.AfterPresent( op.frameId );
		if ( hr == DXGI_STATUS_OCCLUDED )
		{
			op.view->occluded = true;
			hr = S_OK;
		}
		break;
	}
	}
	return hr;
}

//-----------------------------------------------------------------------------
// Purpose: Returns a free recording chunk, allocating up to kMaxCommandChunks (unbounded without a worker)
//-----------------------------------------------------------------------------
unsigned char *CShaderDeviceDX12::AcquireCommandChunk()
{
	for ( ;; )
	{
		{
			AUTO_LOCK( m_ChunkMutex );
			if ( m_FreeChunks.Count() )
			{
				unsigned char *pChunk = m_FreeChunks.Tail();
				m_FreeChunks.RemoveMultipleFromTail( 1 );
				return pChunk;
			}
			if ( m_AllChunks.Count() < kMaxCommandChunks || !m_hSubmitThread )
			{
				unsigned char *pChunk = static_cast<unsigned char *>( MemAlloc_AllocAligned( CCommandRecorderDX12::kChunkBytes, 64 ) );
				m_AllChunks.AddToTail( pChunk );
				return pChunk;
			}
		}
		// Every chunk is queued: wait for the worker to replay one.
		m_SubmitDoneEvent.Wait();
	}
}

//-----------------------------------------------------------------------------
// Purpose: Queues a filled chunk for replay onto the current frame's list
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::FlushCommandChunk( unsigned char *pChunk, size_t nBytes )
{
	SubmitOpDX12 op{};
	op.kind = SubmitOpDX12::Replay;
	auto &frame = m_Frames[m_nFrameIndex];
	auto *serial = m_nSceneList ? frame.extraLists[m_nSceneList - 1].Get() : frame.list.Get();
	op.list = m_pWorkerTail ? m_pWorkerTail->continuation.Get() : serial;
	op.chunk = pChunk;
	op.chunkBytes = nBytes;
	// A worker placeholder waits for the prefix pass lane. Its serial continuations then replay in the same
	// submission FIFO, preserving the CPU-side descriptor/constant stream even if a draw is mid-resolution.
	op.constants = &frame.constants[m_nSceneList];
	if ( ParallelRecording() && m_Recorder.ChunkHasExternal() )
	{
		// External callbacks have submit-thread affinity and may carry mutable
		// provider state. No earlier/later pass may overtake a callback.
		DrainSubmissions();
		EnqueueSubmission( op );
		DrainSubmissions();
	}
	else if ( !m_pWorkerTail && m_nSceneList && m_RecordLanes[m_nSceneList - 1].thread )
		m_RecordLanes[m_nSceneList - 1].Push( op );
	else
		EnqueueSubmission( op );
}

void CShaderDeviceDX12::RecordLane::Push( const SubmitOpDX12 &op )
{
	AcquireSRWLockExclusive( &lock );
	while ( head - tail == ARRAYSIZE( ops ) )
		SleepConditionVariableSRW( &changed, &lock, INFINITE, 0 );
	ops[head++ % ARRAYSIZE( ops )] = op;
	WakeAllConditionVariable( &changed );
	ReleaseSRWLockExclusive( &lock );
}

uintp CShaderDeviceDX12::RecordThreadMain( void *context )
{
	auto &lane = *static_cast<RecordLane *>( context );
	ThreadSetDebugName( "DX12 pass recorder" );
	DevMsg( "DX12 pass recorder %u: tid %lu\n", unsigned( &lane - lane.owner->m_RecordLanes ), GetCurrentThreadId() );
	AcquireSRWLockExclusive( &lane.lock );
	for ( ;; )
	{
		while ( lane.tail == lane.head && !lane.exit )
			SleepConditionVariableSRW( &lane.changed, &lane.lock, INFINITE, 0 );
		if ( lane.exit )
			break;
		const SubmitOpDX12 &op = lane.ops[lane.tail % ARRAYSIZE( lane.ops )];
		ReleaseSRWLockExclusive( &lane.lock );
		const HRESULT hr = lane.owner->RunSubmission( op );
		if ( FAILED( hr ) )
			lane.owner->m_nSubmitError.AssignIf( S_OK, hr );
		lane.owner->m_SubmitDoneEvent.Set();
		AcquireSRWLockExclusive( &lane.lock );
		++lane.tail;
		WakeAllConditionVariable( &lane.changed );
	}
	ReleaseSRWLockExclusive( &lane.lock );
	return 0;
}

bool CShaderDeviceDX12::BeginSceneDrawList()
{
	if ( !m_bSceneBoundaryPending )
		return false;
	m_bSceneBoundaryPending = false;
	if ( m_nSceneList >= ARRAYSIZE( m_RecordLanes ) || !m_RecordLanes[m_nSceneList].thread || !CanSplitGraphicsList() )
		return false;
	FrameContext &frame = m_Frames[m_nFrameIndex];
	auto &allocator = frame.extraAllocators[m_nSceneList];
	auto &list = frame.extraLists[m_nSceneList];
	if ( !list )
	{
		if ( !allocator && FAILED( m_pDevice->CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS( &allocator ) ) ) )
			return false;
		if ( FAILED( m_pDevice->CreateCommandList( 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS( &list ) ) ) )
			return false;
		if ( FAILED( list->Close() ) )
		{
			list.Reset();
			return false;
		}
	}
	SuspendGpuPIXEvents();
	m_Recorder.Flush();
	m_pWorkerTail = nullptr;
	SubmitOpDX12 reset{};
	reset.kind = SubmitOpDX12::Reset;
	reset.allocator = allocator.Get();
	reset.list = list.Get();
	m_RecordLanes[m_nSceneList++].Push( reset );
	ResumeGpuPIXEvents();
	return true;
}

bool CShaderDeviceDX12::PrepareWorkerRecording( unsigned lanes, unsigned segmentsPerSubmission )
{
	Assert( IsRecordingOwner() && m_WorkerLanes.IsEmpty() && lanes && segmentsPerSubmission );
	Assert( segmentsPerSubmission <= kMaxWorkerSegments );
	const auto makeList = [this]( auto &allocator, auto &list )
	{
		if ( FAILED( m_pDevice->CreateCommandAllocator( D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS( &allocator ) ) ) )
			return false;
		return SUCCEEDED( m_pDevice->CreateCommandList( 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		           IID_PPV_ARGS( &list ) ) ) &&
		    SUCCEEDED( list->Close() );
	};
	for ( FrameContext &frame : m_Frames )
	{
		frame.workerSlots.EnsureCapacity( static_cast<int>( segmentsPerSubmission ) );
		for ( unsigned i = 0; i < segmentsPerSubmission; ++i )
		{
			auto *segment = new WorkerSegment;
			frame.workerSlots.AddToTail( segment );
			if ( !makeList( segment->allocator, segment->list ) ||
			    !makeList( segment->continuationAllocator, segment->continuation ) )
			{
				ReleaseWorkerRecording();
				return false;
			}
		}
	}
	m_WorkerLanes.EnsureCapacity( static_cast<int>( lanes ) );
	for ( unsigned i = 0; i < lanes; ++i )
		m_WorkerLanes.AddToTail( new CWorkerRecordingLaneDX12 );
	return true;
}

CShaderDeviceDX12::WorkerSegment *
CShaderDeviceDX12::ReserveWorkerSegment( CPipelineCacheDX12 &pipeline,
    const std::shared_ptr<const CWarmPipelinesDX12> &pipelines,
    uint32_t descriptors, size_t uploadBytes )
{
	Assert( IsRecordingOwner() && m_bRecording );
	// Exclusive timestamp/statistics scopes and PIX overflow cannot be moved across a direct-list boundary.
	if ( !CanSplitGraphicsList() )
		return nullptr;
	auto &frame = m_Frames[m_nFrameIndex];
	if ( frame.workerUsed == frame.workerSlots.Count() )
		return nullptr;
	WorkerSegment &segment = *frame.workerSlots[frame.workerUsed];
	if ( !pipeline.ReserveWorkerSlices( descriptors, uploadBytes, NextFenceValue(), segment.descriptors,
	         segment.upload ) )
		return nullptr;
	++frame.workerUsed;
	segment.pipelines = pipelines;
	segment.ready.Reset();
	segment.fence = NextFenceValue();
	return &segment;
}

CWorkerRecordingLaneDX12 *CShaderDeviceDX12::BeginWorkerSegment( WorkerSegment &segment, unsigned lane )
{
	Assert( lane && lane <= static_cast<unsigned>( m_WorkerLanes.Count() ) );
	HRESULT hr = segment.allocator->Reset();
	if ( SUCCEEDED( hr ) )
		hr = segment.list->Reset( segment.allocator.Get(), nullptr );
	if ( FAILED( hr ) )
	{
		segment.result.store( hr, std::memory_order_release );
		segment.ready.Set();
		return nullptr;
	}
	auto *recorder = m_WorkerLanes[static_cast<int>( lane - 1 )];
	recorder->Begin( segment.list.Get(), m_pDevice.Get(), segment.descriptors, segment.upload );
	return recorder;
}

void CShaderDeviceDX12::EndWorkerSegment( WorkerSegment &segment, CWorkerRecordingLaneDX12 &lane )
{
	segment.result.store( lane.End(), std::memory_order_release );
	segment.ready.Set();
}

void CShaderDeviceDX12::QueueWorkerSegment( WorkerSegment &segment, CWorkerSegmentRefDX12 *job )
{
	auto &frame = m_Frames[m_nFrameIndex];
	Assert( IsRecordingOwner() && m_bRecording && segment.fence == NextFenceValue() );
	Assert( frame.workerQueued < frame.workerUsed && frame.workerSlots[frame.workerQueued] == &segment );
	SuspendGpuPIXEvents();
	m_Recorder.Flush();
	SubmitOpDX12 ref{};
	ref.kind = SubmitOpDX12::WorkerSegmentRef;
	ref.segments = frame.workerSlots.Base();
	ref.segmentSequence = static_cast<unsigned>( frame.workerQueued++ );
	segment.job = job;
	segment.afterSceneList = m_nSceneList;
	if ( !m_pWorkerTail )
		for ( unsigned i = 0; i < m_nSceneList; ++i )
			ref.laneEnds[i] = m_RecordLanes[i].head;
	EnqueueSubmission( ref );
	SubmitOpDX12 reset{};
	reset.kind = SubmitOpDX12::Reset;
	reset.allocator = segment.continuationAllocator.Get();
	reset.list = segment.continuation.Get();
	EnqueueSubmission( reset );
	m_pWorkerTail = &segment;
	ResumeGpuPIXEvents();
}

void CShaderDeviceDX12::ReleaseWorkerRecording()
{
	m_pWorkerTail = nullptr;
	m_WorkerLanes.PurgeAndDeleteElements();
	for ( FrameContext &frame : m_Frames )
	{
		frame.workerSlots.PurgeAndDeleteElements();
		frame.workerUsed = frame.workerQueued = 0;
	}
}

void CShaderDeviceDX12::ReleaseCommandChunks()
{
	AUTO_LOCK( m_ChunkMutex );
	for ( unsigned char *pChunk : m_AllChunks )
		MemAlloc_FreeAligned( pChunk );
	m_AllChunks.RemoveAll();
	m_FreeChunks.RemoveAll();
}

//-----------------------------------------------------------------------------
// Purpose: Submission worker: runs queued operations in FIFO order until asked to exit
//-----------------------------------------------------------------------------
uintp CShaderDeviceDX12::SubmitThreadMain( void *pParam )
{
	CShaderDeviceDX12 &device = *static_cast<CShaderDeviceDX12 *>( pParam );
	for ( ;; )
	{
		device.m_SubmitWorkEvent.Wait();
		for ( ;; )
		{
			const uint32_t nTail = device.m_nSubmitTail;
			if ( nTail == device.m_nSubmitHead )
				break;
			const SubmitOpDX12 &op = device.m_SubmitOps[nTail % ARRAYSIZE( device.m_SubmitOps )];
			const HRESULT hr = device.RunSubmission( op );
			if ( FAILED( hr ) )
				device.m_nSubmitError.AssignIf( S_OK, hr );
			device.m_nSubmitTail = nTail + 1;
			device.m_SubmitDoneEvent.Set();
		}
		if ( device.m_bSubmitExit )
			break;
	}
	return 0;
}

//-----------------------------------------------------------------------------
// Purpose: Starts / stops the submission worker (-dx12syncsubmit keeps submission inline)
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::StartSubmitThread()
{
	if ( m_hSubmitThread || ( CommandLine() && CommandLine()->CheckParm( "-dx12syncsubmit" ) ) )
		return;
	m_bSubmitExit = 0;
	m_nSubmitHead = 0;
	m_nSubmitTail = 0;
	m_nSubmitError = S_OK;
	m_hSubmitThread = CreateSimpleThread( &CShaderDeviceDX12::SubmitThreadMain, this );
	if ( m_hSubmitThread )
		for ( auto &lane : m_RecordLanes )
		{
			lane.owner = this;
			lane.exit = false;
			lane.thread = CreateSimpleThread( RecordThreadMain, &lane );
			if ( !lane.thread )
				break;
		}
}

void CShaderDeviceDX12::StopSubmitThread()
{
	if ( !m_hSubmitThread )
		return;
	FlushSubmissions();
	for ( auto &lane : m_RecordLanes )
	{
		if ( !lane.thread )
			continue;
		AcquireSRWLockExclusive( &lane.lock );
		lane.exit = true;
		WakeAllConditionVariable( &lane.changed );
		ReleaseSRWLockExclusive( &lane.lock );
		ThreadJoin( lane.thread );
		ReleaseThreadHandle( lane.thread );
		lane.thread = nullptr;
	}
	m_bSubmitExit = 1;
	m_SubmitWorkEvent.Set();
	ThreadJoin( m_hSubmitThread );
	ReleaseThreadHandle( m_hSubmitThread );
	m_hSubmitThread = nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: Queues an operation for the worker, blocking while the ring is full
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::EnqueueSubmission( const SubmitOpDX12 &op )
{
	if ( !m_hSubmitThread )
	{
		CheckDevice( "submission", RunSubmission( op ) );
		return;
	}
	const uint32_t nHead = m_nSubmitHead;
	while ( nHead - m_nSubmitTail >= ARRAYSIZE( m_SubmitOps ) )
		m_SubmitDoneEvent.Wait();
	m_SubmitOps[nHead % ARRAYSIZE( m_SubmitOps )] = op;
	m_nSubmitHead = nHead + 1;
	m_SubmitWorkEvent.Set();
}

//-----------------------------------------------------------------------------
// Purpose: Waits for queued operations and reports the first queued failure
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::FlushSubmissions()
{
	if ( !m_hSubmitThread )
		return;
	if ( ParallelRecording() || m_nSubmitTail != m_nSubmitHead )
	{
		ZoneNamedN( presentWait, "DX12 SubmitThreadWait", DX12_ZONES_ACTIVE );
		DrainSubmissions();
	}
	const HRESULT hr = ThreadInterlockedExchange( reinterpret_cast<int32 volatile *>( &m_nSubmitError ), S_OK );
	if ( FAILED( hr ) )
		CheckDevice( "queued submission", hr );
}

//-----------------------------------------------------------------------------
// Purpose: Submits outstanding work, waits for the GPU and releases every device object
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::ShutdownDevice()
{
	s_bMemoryReportAccepting.store( false, std::memory_order_release );
	s_bMemoryReportRequested.store( false, std::memory_order_release );
	s_bMapMemoryReportRequested.store( false, std::memory_order_release );
	m_bStatsMemoryReportPrinted = false;
	m_nMapMemoryFramesLeft = 0;
	// The final Submit may reset a list, but must not record new queries referencing soon-to-be-released heaps.
	m_bGpuTimingStopping = true;
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->StopOcclusionQueriesForShutdown();
	StopSubmitThread();
	if ( m_bRecording && IsRecordingOwner() && m_pFence && !m_bFailed )
		Submit( true );
	if ( m_nFenceValue && !m_bFailed )
		WaitForFence( m_nFenceValue );
	// Device loss can skip the final submission. Still join CPU recording before releasing device state or lanes.
	for ( FrameContext &frame : m_Frames )
		for ( int i = 0; i < frame.workerUsed; ++i )
			frame.workerSlots[i]->ready.Wait();
	m_Highres.ReleaseDevice();
	m_Lighting.Shutdown();
	if ( g_pHardwareConfigDX12 )
		g_pHardwareConfigDX12->SetResourceBindingTier( 0 );
	ReleaseViews();
	// The provider outlives its chains (released above) but not the queue it may have created: drop the queue,
	// then the provider (Streamline/FFX/XeFG contexts), before the remaining device objects.
	m_PendingSelect.valid = false;
	m_pQueue.Reset();
	m_FrameGen.Shutdown();
	m_PresentFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
	m_nPresentFormat = static_cast<int>( m_PresentFormat );
	m_nLastPresentId = 0;
	m_nPresentSerial = 0;
	m_bSelectFailed = false;
	for ( int i = 0; i < ARRAYSIZE( m_pDynamicVertices ); ++i )
		if ( m_pDynamicVertices[i] )
			m_pDynamicVertices[i]->NativeResourceRef().Reset();
	for ( int i = 0; i < ARRAYSIZE( m_pDynamicIndices ); ++i )
		if ( m_pDynamicIndices[i] )
			m_pDynamicIndices[i]->NativeResourceRef().Reset();
	if ( m_hFenceEvent )
	{
		CloseHandle( m_hFenceEvent );
		m_hFenceEvent = nullptr;
	}
	if ( m_pTimestampReadback )
		m_pTimestampReadback->Unmap( 0, nullptr );
	m_pTimestampReadback.Reset();
	m_pTimestampHeap.Reset();
	m_pTimestampData = nullptr;
	if ( m_pStagePipelineData )
		m_pStagePipelineReadback->Unmap( 0, nullptr );
	m_pStagePipelineReadback.Reset();
	m_pStagePipelineHeap.Reset();
	m_pStagePipelineData = nullptr;
	if ( m_pGpuEventReadback )
		m_pGpuEventReadback->Unmap( 0, nullptr );
	m_pGpuEventReadback.Reset();
	m_pGpuEventHeap.Reset();
	m_pGpuEventData = nullptr;
	m_bFrameTiming = m_bGpuEventTiming = m_bGpuEventUnavailable = m_bGpuEventCoverOpen = false;
	m_nGpuEventSlot = m_nGpuEventCoverSlot = 0;
	m_nGpuEventResolveStartSlot = m_nGpuEventResolveCount = 0;
	m_nGpuPixDepth = m_nGpuPixOverflow = m_nGpuPixOverflowClosed = 0;
	m_flGpuEventCoveredMs = m_flGpuEventOtherMs = 0;
	m_nGpuEventCompleted = m_nGpuEventSkipped = m_nGpuEventOverflow = m_nGpuEventInvalid = m_nGpuEventScopeErrors = 0;
	memset( m_GpuEventFences, 0, sizeof( m_GpuEventFences ) );
	memset( m_GpuEventSlotNames, 0, sizeof( m_GpuEventSlotNames ) );
	memset( m_GpuEventNames, 0, sizeof( m_GpuEventNames ) );
	memset( m_GpuPixStack, 0, sizeof( m_GpuPixStack ) );
	m_bTimestampBegun = false;
	m_bTimestampUnavailable = false;
	m_bGpuTimingStopping = false;
	m_bShadowTimingEnabled = m_bStageQueriesAvailable = m_bStageTimestampBegun = false;
	m_nTimestampFrequency = 0;
	m_nTimestampSlot = m_nStageTimestampSlot = 0;
	m_nTimestampReadSlot = 0;
	m_bNextSubmitEndsFrame = false;
	m_GpuStage = GpuOther;
	m_nGpuStageDepth = m_nGpuStageOverflowDepth = 0;
	m_GpuReceiverKey = {};
	m_nGpuReceiverViewOrdinal = m_nGpuReceiverDepth = m_nGpuReceiverOverflowDepth = m_nGpuReceiverSpanDraws = 0;
	memset( m_TimestampFences, 0, sizeof( m_TimestampFences ) );
	memset( m_TimestampEndOfFrame, 0, sizeof( m_TimestampEndOfFrame ) );
	memset( m_StageTimestampFences, 0, sizeof( m_StageTimestampFences ) );
	memset( m_flGpuStageSumMs, 0, sizeof( m_flGpuStageSumMs ) );
	memset( m_nGpuStagePSInvocations, 0, sizeof( m_nGpuStagePSInvocations ) );
	memset( m_nGpuStageCInvocations, 0, sizeof( m_nGpuStageCInvocations ) );
	memset( m_nGpuStageCPrimitives, 0, sizeof( m_nGpuStageCPrimitives ) );
	m_GpuStageStats = {};
	m_flGpuTimeSumMs = 0.0;
	m_flGpuOverlayTimeSumMs = 0.0;
	m_flGpuOverlayWindowStart = 0.0;
	m_nGpuTimePresented = 0;
	m_nGpuOverlayTimePresented = 0;
	m_flGpuFrameAccumMs = 0.0;
	m_flLastGpuFrameMs = 0.0f;
	m_nLastGpuFrameSeq = 0;
	m_Recorder.Flush();
	if ( unsigned char *pChunk = m_Recorder.TakeEmptyChunk() )
	{
		AUTO_LOCK( m_ChunkMutex );
		m_FreeChunks.AddToTail( pChunk );
	}
	ReleaseCommandChunks();
	ReleaseWorkerRecording();
	for ( int nFrame = 0; nFrame < ARRAYSIZE( m_Frames ); ++nFrame )
	{
		FrameContext &frame = m_Frames[nFrame];
		frame.list.Reset();
		for ( auto &list : frame.extraLists )
			list.Reset();
		for ( auto &allocator : frame.extraAllocators )
			allocator.Reset();
		for ( ID3D12Pageable *resource : frame.retained )
			if ( resource )
				resource->Release();
		frame.retained.RemoveAll();
		frame.allocator.Reset();
		frame.fence = 0;
	}
	ReportDebugMessages();
	m_pInfoQueue.Reset();
	if ( m_pBreadcrumbs )
		m_pBreadcrumbs->Unmap( 0, nullptr );
	m_pBreadcrumbData = nullptr;
	m_pBreadcrumbs.Reset();
	delete[] m_pBreadcrumbText;
	m_pBreadcrumbText = nullptr;
	m_pFence.Reset();
	m_pQueue.Reset();
	m_pDevice.Reset();
	m_pMemoryReportAdapter.Reset();
	m_pFactory.Reset();
	if ( m_hSignerModule )
	{
		FreeLibrary( m_hSignerModule );
		m_hSignerModule = nullptr;
	}
	m_pfnSigner = nullptr;
	m_nFenceValue = m_nFrameSyncFence = 0;
	m_nFrameIndex = 0;
	m_bRecording = false;
	m_bFailed = false;
	m_nOwnerThread = 0;
	m_pWindow = nullptr;
	m_nWidth = m_nHeight = 0;
	if ( g_pShaderDeviceDX12 == this )
		g_pShaderDeviceDX12 = nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: Releases / recreates swap chains and view targets (queued to the owner from other threads)
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::ReleaseResources()
{
	if ( !IsRecordingOwner() )
	{
		if ( g_pShaderDeviceMgrDX12 && g_pShaderDeviceMgrDX12->HostShaderUtil() )
			g_pShaderDeviceMgrDX12->HostShaderUtil()->OnThreadEvent( SHADER_THREAD_RELEASE_RESOURCES );
		else
			Warning( "ShaderAPIDX12: cannot queue resource release without host shader utility\n" );
		return;
	}
	FlushSubmissions();
	if ( m_bRecording )
		Submit( true );
	for ( View *pView : m_Views )
	{
		if ( !WaitForFence( pView->lastFence ) )
			return;
		pView->sceneColor.Reset();
		pView->sceneDepth.Reset();
		pView->ReleaseBackBuffers();
		pView->rtvHeap.Reset();
		pView->sceneRTVHeap.Reset();
		pView->sceneDSVHeap.Reset();
		if ( pView->swap && !m_bWindowed )
		{
			pView->swap->SetFullscreenState( FALSE, nullptr );
			pView->fullscreenReleased = true;
		}
		// A native chain is kept and resized back on reacquire: overlay and capture hooks commonly hold a reference to
		// the chain they hooked, so a released chain can outlive this device's reference and keep the HWND bound,
		// failing the replacement's CreateSwapChainForHwnd with E_ACCESSDENIED. Provider-adopted chains are torn
		// down with their frame-generation features (ReleaseFrameGenResources relies on that).
		if ( m_FrameGen.Kind() != FrameGenKindDX12::None )
		{
			m_FrameGen.ReleaseSwapChain( pView->swap );
			pView->fullscreenReleased = false;
		}
		else
			pView->suspended = true;
	}
}

void CShaderDeviceDX12::ReacquireResources()
{
	if ( !IsRecordingOwner() )
	{
		if ( g_pShaderDeviceMgrDX12 && g_pShaderDeviceMgrDX12->HostShaderUtil() )
			g_pShaderDeviceMgrDX12->HostShaderUtil()->OnThreadEvent( SHADER_THREAD_ACQUIRE_RESOURCES );
		else
			Warning( "ShaderAPIDX12: cannot queue resource acquisition without host shader utility\n" );
		return;
	}
	for ( View *pView : m_Views )
	{
		if ( pView->swap && !pView->suspended )
			continue;
		// An exclusive fullscreen view keeps the mode size; a minimized window has no client area to follow.
		RECT rect{};
		GetClientRect( pView->hwnd, &rect );
		const bool bKeepMode = pView->swap && !m_bWindowed;
		const int nWidth = bKeepMode ? pView->width : rect.right - rect.left;
		const int nHeight = bKeepMode ? pView->height : rect.bottom - rect.top;
		const bool bOk = pView->swap ? ResizeView( *pView, nWidth, nHeight, true ) : CreateView( *pView, pView->hwnd, nWidth, nHeight );
		if ( !bOk )
		{
			FailDevice( "reacquire view", E_FAIL );
			return;
		}
	}
}

//-----------------------------------------------------------------------------
// Purpose: Logs the device's maximum supported feature level
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::SpewDriverInfo() const
{
	if ( !m_pDevice )
		return;
	D3D12_FEATURE_DATA_FEATURE_LEVELS levels{};
	const D3D_FEATURE_LEVEL requested[] = { D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	levels.NumFeatureLevels = ARRAYSIZE( requested );
	levels.pFeatureLevelsRequested = requested;
	Msg( "ShaderAPIDX12: native feature level 0x%x\n", SUCCEEDED( m_pDevice->CheckFeatureSupport( D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof( levels ) ) ) ? levels.MaxSupportedFeatureLevel : D3D_FEATURE_LEVEL_11_0 );
}

//-----------------------------------------------------------------------------
// Purpose: Creates optional fence-owned profiling queries without draining submissions or waiting for the GPU.
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::EnsureGpuTiming()
{
	if ( ( !m_bFrameTiming && !m_bGpuEventTiming ) || m_bTimestampUnavailable )
		return false;
	if ( m_pTimestampHeap )
	{
		EnsureGpuEventTiming();
		return true;
	}
	if ( FAILED( m_pQueue->GetTimestampFrequency( &m_nTimestampFrequency ) ) || !m_nTimestampFrequency )
	{
		m_bTimestampUnavailable = true;
		return false;
	}
	// If the extended allocation fails, retain ordinary total GPU timing and report missing stage samples.
	for ( uint32_t attempt = 0; attempt < ( m_bShadowTimingEnabled ? 2u : 1u ); ++attempt )
	{
		const bool extended = m_bShadowTimingEnabled && attempt == 0;
		const uint32_t slots = kTimestampSlots + ( extended ? kStageTimestampSlots : 0 );
		D3D12_QUERY_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		heapDesc.Count = slots * 2;
		if ( FAILED( m_pDevice->CreateQueryHeap( &heapDesc, IID_PPV_ARGS( &m_pTimestampHeap ) ) ) )
			continue;
		D3D12_HEAP_PROPERTIES properties{};
		properties.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = slots * 2 * sizeof( uint64_t );
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if ( FAILED( CreateCommittedResourceDX12( m_pDevice.Get(), &properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS( &m_pTimestampReadback ), "readback", "GPU timestamps" ) ) )
		{
			m_pTimestampHeap.Reset();
			continue;
		}
		void *mapped = nullptr;
		if ( FAILED( m_pTimestampReadback->Map( 0, nullptr, &mapped ) ) )
		{
			m_pTimestampHeap.Reset();
			m_pTimestampReadback.Reset();
			continue;
		}
		m_pTimestampData = static_cast<const uint64_t *>( mapped );
		m_bStageQueriesAvailable = extended;
		if ( extended )
			EnsureGpuPipelineStats();
		EnsureGpuEventTiming();
		return true;
	}
	m_bTimestampUnavailable = true;
	return false;
}

void CShaderDeviceDX12::EnsureGpuPipelineStats()
{
	// A separate allocation failure must not disable either timestamp ring. Each pipeline slot shares the
	// corresponding exclusive timestamp span's category and fence, so it cannot be reused before GPU completion.
	D3D12_QUERY_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
	heapDesc.Count = kStageTimestampSlots;
	if ( FAILED( m_pDevice->CreateQueryHeap( &heapDesc, IID_PPV_ARGS( &m_pStagePipelineHeap ) ) ) )
		return;
	D3D12_HEAP_PROPERTIES properties{};
	properties.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = kStageTimestampSlots * sizeof( D3D12_QUERY_DATA_PIPELINE_STATISTICS );
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if ( FAILED( CreateCommittedResourceDX12( m_pDevice.Get(), &properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS( &m_pStagePipelineReadback ), "readback", "GPU pipeline statistics" ) ) )
	{
		m_pStagePipelineHeap.Reset();
		return;
	}
	void *mapped = nullptr;
	if ( FAILED( m_pStagePipelineReadback->Map( 0, nullptr, &mapped ) ) )
	{
		m_pStagePipelineReadback.Reset();
		m_pStagePipelineHeap.Reset();
		return;
	}
	m_pStagePipelineData = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS *>( mapped );
}

void CShaderDeviceDX12::CollectGpuTiming()
{
	CollectGpuEvents();
	if ( !m_pTimestampData )
		return;
	const uint64_t completed = CompletedFenceValue();
	const double tickMs = 1000.0 / static_cast<double>( m_nTimestampFrequency );
	for ( uint32_t n = 0; n < kTimestampSlots; ++n )
	{
		const uint32_t slot = ( m_nTimestampReadSlot + n ) % kTimestampSlots;
		if ( !m_TimestampFences[slot] )
			continue;
		if ( m_TimestampFences[slot] > completed )
			break;
		const uint64_t begin = m_pTimestampData[slot * 2], end = m_pTimestampData[slot * 2 + 1];
		if ( end > begin )
		{
			const double ms = static_cast<double>( end - begin ) * tickMs;
			m_flGpuTimeSumMs += ms;
			if ( m_bGpuEventTimingRuntime )
			{
				m_flGpuOverlayTimeSumMs += ms;
				m_flGpuFrameAccumMs += ms;
			}
		}
		if ( m_TimestampEndOfFrame[slot] )
		{
			if ( m_bGpuEventTimingRuntime && m_flGpuFrameAccumMs > 0.0 )
			{
				m_flLastGpuFrameMs = static_cast<float>( m_flGpuFrameAccumMs );
				++m_nLastGpuFrameSeq;
			}
			m_flGpuFrameAccumMs = 0.0;
			m_TimestampEndOfFrame[slot] = false;
		}
		m_TimestampFences[slot] = 0;
		m_nTimestampReadSlot = ( slot + 1 ) % kTimestampSlots;
	}
	if ( !m_bStageQueriesAvailable )
		return;
	for ( uint32_t slot = 0; slot < kStageTimestampSlots; ++slot )
		if ( m_StageTimestampFences[slot] && m_StageTimestampFences[slot] <= completed )
		{
			const uint32_t query = ( kTimestampSlots + slot ) * 2;
			const uint64_t begin = m_pTimestampData[query], end = m_pTimestampData[query + 1];
			if ( begin && end >= begin )
			{
				m_flGpuStageSumMs[m_StageTimestampCategories[slot]] += static_cast<double>( end - begin ) * tickMs;
				++m_GpuStageStats.completedSpans;
				const GpuStageDX12 category = m_StageTimestampCategories[slot];
				if ( category == GpuReceiverRendering || category == GpuOther )
				{
					const GpuReceiverKeyDX12 &key = m_StageReceiverKeys[slot];
					GpuReceiverViewStatsDX12 &receiver = m_GpuStageStats.receiverViews[key.view];
					// The initial open list predates view creation; do not let that empty 0x0 span hide a real viewport.
					if ( !receiver.seen || receiver.width <= 0 || receiver.height <= 0 )
					{
						receiver.width = key.width;
						receiver.height = key.height;
						receiver.seen = true;
					}
					else if ( key.width > 0 && key.height > 0 )
						receiver.mixedViewport |= receiver.width != key.width || receiver.height != key.height;
					receiver.ms[key.lit ? 1 : 0] += static_cast<double>( end - begin ) * tickMs;
					receiver.draws[key.lit ? 1 : 0] += m_StageReceiverDraws[slot];
					if ( m_pStagePipelineData )
						receiver.psInvocations[key.lit ? 1 : 0] += static_cast<double>( m_pStagePipelineData[slot].PSInvocations );
				}
				if ( m_pStagePipelineData )
				{
					const D3D12_QUERY_DATA_PIPELINE_STATISTICS &pipeline = m_pStagePipelineData[slot];
					const GpuStageDX12 stage = m_StageTimestampCategories[slot];
					m_nGpuStagePSInvocations[stage] += pipeline.PSInvocations;
					m_nGpuStageCInvocations[stage] += pipeline.CInvocations;
					m_nGpuStageCPrimitives[stage] += pipeline.CPrimitives;
					++m_GpuStageStats.pipelineCompletedSpans;
				}
			}
			else
			{
				++m_GpuStageStats.invalidSpans;
				if ( m_pStagePipelineData )
					++m_GpuStageStats.pipelineInvalidSpans;
			}
			m_StageTimestampFences[slot] = 0;
		}
}

//-----------------------------------------------------------------------------
// Purpose: Ends both timers on this list; neither interval crosses a submission/CPU queue gap.
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::GpuTimingBeforeSubmit()
{
	if ( !EnsureGpuTiming() )
	{
		if ( m_bShadowTimingEnabled )
		{
			++m_GpuStageStats.skippedSpans;
			++m_GpuStageStats.pipelineSkippedSpans;
			++m_GpuStageStats.totalSkippedLists;
		}
		return false;
	}
	CollectGpuTiming();
	EndGpuStageSpan();
	ResolveGpuEventQueriesForSubmit();
	if ( m_bTimestampBegun )
	{
		const uint32_t slot = m_nTimestampSlot;
		m_Recorder.EndQuery( m_pTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1 );
		m_Recorder.ResolveQueryData( m_pTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, m_pTimestampReadback.Get(), slot * 2 * sizeof( uint64_t ) );
		m_TimestampFences[slot] = NextFenceValue();
		m_TimestampEndOfFrame[slot] = m_bNextSubmitEndsFrame;
		m_bNextSubmitEndsFrame = false;
		m_nTimestampSlot = ( slot + 1 ) % kTimestampSlots;
		m_bTimestampBegun = false;
	}
	else
	{
		m_bNextSubmitEndsFrame = false;
	}
	return m_TimestampFences[m_nTimestampSlot] == 0;
}

void CShaderDeviceDX12::GpuTimingAfterSubmit()
{
	// These are the next list's first commands. Logical nested scopes survive list submission.
	if ( !m_TimestampFences[m_nTimestampSlot] )
	{
		m_Recorder.EndQuery( m_pTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, m_nTimestampSlot * 2 );
		m_bTimestampBegun = true;
	}
	else if ( m_bShadowTimingEnabled )
		++m_GpuStageStats.totalSkippedLists;
	BeginGpuStageSpan();
}

void CShaderDeviceDX12::BeginGpuStageSpan()
{
	if ( !m_bShadowTimingEnabled )
		return;
	if ( !m_bStageQueriesAvailable || m_StageTimestampFences[m_nStageTimestampSlot] )
	{
		++m_GpuStageStats.skippedSpans;
		++m_GpuStageStats.pipelineSkippedSpans;
		if ( m_bStageQueriesAvailable )
		{
			++m_GpuStageStats.overflowSpans;
			if ( m_pStagePipelineData )
				++m_GpuStageStats.pipelineOverflowSpans;
		}
		return;
	}
	const uint32_t query = ( kTimestampSlots + m_nStageTimestampSlot ) * 2;
	m_StageTimestampCategories[m_nStageTimestampSlot] = m_GpuStage;
	m_StageReceiverKeys[m_nStageTimestampSlot] = m_GpuReceiverKey;
	if ( !m_GpuReceiverKey.view )
	{
		m_StageReceiverKeys[m_nStageTimestampSlot].width = m_pCurrentView ? m_pCurrentView->width : m_nWidth;
		m_StageReceiverKeys[m_nStageTimestampSlot].height = m_pCurrentView ? m_pCurrentView->height : m_nHeight;
	}
	m_nGpuReceiverSpanDraws = 0;
	m_Recorder.EndQuery( m_pTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query );
	if ( m_pStagePipelineData )
		m_Recorder.BeginQuery( m_pStagePipelineHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, m_nStageTimestampSlot );
	else
		++m_GpuStageStats.pipelineSkippedSpans;
	m_bStageTimestampBegun = true;
}

void CShaderDeviceDX12::EndGpuStageSpan()
{
	if ( !m_bStageTimestampBegun )
		return;
	const uint32_t slot = m_nStageTimestampSlot, query = ( kTimestampSlots + slot ) * 2;
	m_StageReceiverDraws[slot] = m_nGpuReceiverSpanDraws;
	if ( m_pStagePipelineData )
	{
		m_Recorder.EndQuery( m_pStagePipelineHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, slot );
		m_Recorder.ResolveQueryData( m_pStagePipelineHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, slot, 1, m_pStagePipelineReadback.Get(), slot * sizeof( D3D12_QUERY_DATA_PIPELINE_STATISTICS ) );
	}
	m_Recorder.EndQuery( m_pTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query + 1 );
	m_Recorder.ResolveQueryData( m_pTimestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query, 2, m_pTimestampReadback.Get(), query * sizeof( uint64_t ) );
	// Even a scope transition before submission reserves its queries for that list's future fence.
	m_StageTimestampFences[slot] = NextFenceValue();
	m_nStageTimestampSlot = ( slot + 1 ) % kStageTimestampSlots;
	m_bStageTimestampBegun = false;
}

void CShaderDeviceDX12::ChangeGpuStage( GpuStageDX12 stage )
{
	if ( m_GpuStage == stage )
		return;
	EndGpuStageSpan();
	m_GpuStage = stage;
	BeginGpuStageSpan();
}

void CShaderDeviceDX12::BeginGpuStage( GpuStageDX12 stage )
{
	if ( !m_bShadowTimingEnabled )
		return;
	if ( m_nGpuStageOverflowDepth || m_nGpuStageDepth == kGpuStageStackSize )
	{
		++m_nGpuStageOverflowDepth;
		++m_GpuStageStats.scopeErrors;
		return;
	}
	m_GpuStageStack[m_nGpuStageDepth++] = stage;
	ChangeGpuStage( stage );
}

void CShaderDeviceDX12::EndGpuStage( GpuStageDX12 stage )
{
	if ( !m_bShadowTimingEnabled )
		return;
	if ( m_nGpuStageOverflowDepth )
	{
		--m_nGpuStageOverflowDepth;
		return;
	}
	if ( !m_nGpuStageDepth || m_GpuStageStack[m_nGpuStageDepth - 1] != stage )
	{
		++m_GpuStageStats.scopeErrors;
		return;
	}
	--m_nGpuStageDepth;
	ChangeGpuStage( m_nGpuStageDepth ? m_GpuStageStack[m_nGpuStageDepth - 1] : GpuOther );
}

void CShaderDeviceDX12::BeginGpuReceiverView( int width, int height )
{
	if ( !m_bShadowTimingEnabled )
		return;
	if ( m_nGpuReceiverOverflowDepth || m_nGpuReceiverDepth == kGpuStageStackSize )
	{
		++m_nGpuReceiverOverflowDepth;
		++m_GpuStageStats.receiverScopeErrors;
		BeginGpuStage( GpuReceiverRendering );
		return;
	}
	EndGpuStageSpan();
	m_GpuReceiverStack[m_nGpuReceiverDepth++] = m_GpuReceiverKey;
	if ( m_nGpuReceiverViewOrdinal < kGpuReceiverMaxViews + 1 )
		++m_nGpuReceiverViewOrdinal;
	if ( m_nGpuReceiverViewOrdinal > kGpuReceiverMaxViews )
		++m_GpuStageStats.receiverViewOverflow;
	m_GpuReceiverKey = {};
	m_GpuReceiverKey.view = m_nGpuReceiverViewOrdinal;
	m_GpuReceiverKey.width = width;
	m_GpuReceiverKey.height = height;
	const bool sameStage = m_GpuStage == GpuReceiverRendering;
	BeginGpuStage( GpuReceiverRendering );
	if ( sameStage )
		BeginGpuStageSpan();
}

void CShaderDeviceDX12::EndGpuReceiverView()
{
	if ( !m_bShadowTimingEnabled )
		return;
	if ( m_nGpuReceiverOverflowDepth )
	{
		--m_nGpuReceiverOverflowDepth;
		EndGpuStage( GpuReceiverRendering );
		return;
	}
	if ( !m_nGpuReceiverDepth )
	{
		++m_GpuStageStats.receiverScopeErrors;
		return;
	}
	EndGpuStageSpan();
	m_GpuReceiverKey = m_GpuReceiverStack[--m_nGpuReceiverDepth];
	const bool sameStage = m_nGpuStageDepth > 1 && m_GpuStageStack[m_nGpuStageDepth - 2] == GpuReceiverRendering;
	EndGpuStage( GpuReceiverRendering );
	if ( sameStage )
		BeginGpuStageSpan();
}

void CShaderDeviceDX12::GpuReceiverDraw( bool lit )
{
	if ( !m_bShadowTimingEnabled || ( m_GpuStage != GpuReceiverRendering && m_GpuStage != GpuOther ) )
		return;
	// Consecutive draws with the same view/class share queries; classify only successfully emitted draws.
	if ( m_GpuReceiverKey.lit != lit )
	{
		EndGpuStageSpan();
		m_GpuReceiverKey.lit = lit;
		BeginGpuStageSpan();
	}
	if ( m_bStageTimestampBegun )
		++m_nGpuReceiverSpanDraws;
	else
		++m_GpuStageStats.receiverSkippedDraws;
}

bool CShaderDeviceDX12::ConsumeGpuStageStats( GpuStageStatsDX12 &stats )
{
	if ( !m_bShadowTimingEnabled )
		return false;
	stats = m_GpuStageStats;
	stats.available = m_bStageQueriesAvailable;
	stats.pipelineAvailable = m_pStagePipelineData != nullptr;
	for ( GpuReceiverViewStatsDX12 &receiver : stats.receiverViews )
		for ( uint32_t drawClass = 0; drawClass < 2; ++drawClass )
		{
			receiver.ms[drawClass] = stats.presentedFrames ? receiver.ms[drawClass] / stats.presentedFrames : 0.0;
			receiver.psInvocations[drawClass] = stats.presentedFrames ? receiver.psInvocations[drawClass] / stats.presentedFrames : 0.0;
			receiver.draws[drawClass] = stats.presentedFrames ? receiver.draws[drawClass] / stats.presentedFrames : 0.0;
		}
	for ( uint32_t stage = 0; stage < GpuStageCount; ++stage )
	{
		stats.msPerPresentedFrame[stage] = stats.presentedFrames ? m_flGpuStageSumMs[stage] / stats.presentedFrames : 0.0;
		stats.psInvocationsPerPresentedFrame[stage] = stats.presentedFrames ? static_cast<double>( m_nGpuStagePSInvocations[stage] ) / stats.presentedFrames : 0.0;
		stats.cInvocationsPerPresentedFrame[stage] = stats.presentedFrames ? static_cast<double>( m_nGpuStageCInvocations[stage] ) / stats.presentedFrames : 0.0;
		stats.cPrimitivesPerPresentedFrame[stage] = stats.presentedFrames ? static_cast<double>( m_nGpuStageCPrimitives[stage] ) / stats.presentedFrames : 0.0;
	}
	for ( uint32_t slot = 0; slot < kStageTimestampSlots; ++slot )
		if ( m_StageTimestampFences[slot] )
			++stats.pendingSpans;
	if ( m_bStageTimestampBegun )
		++stats.pendingSpans;
	memset( m_flGpuStageSumMs, 0, sizeof( m_flGpuStageSumMs ) );
	memset( m_nGpuStagePSInvocations, 0, sizeof( m_nGpuStagePSInvocations ) );
	memset( m_nGpuStageCInvocations, 0, sizeof( m_nGpuStageCInvocations ) );
	memset( m_nGpuStageCPrimitives, 0, sizeof( m_nGpuStageCPrimitives ) );
	m_GpuStageStats = {};
	return true;
}

void CShaderDeviceDX12::EnsureGpuEventTiming()
{
	if ( !m_bGpuEventTiming || m_pGpuEventHeap || m_bGpuEventUnavailable || !m_nTimestampFrequency )
		return;
	D3D12_QUERY_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
	heapDesc.Count = kGpuEventSlots * 2;
	if ( FAILED( m_pDevice->CreateQueryHeap( &heapDesc, IID_PPV_ARGS( &m_pGpuEventHeap ) ) ) )
	{
		m_bGpuEventUnavailable = true;
		return;
	}
	D3D12_HEAP_PROPERTIES properties{};
	properties.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = kGpuEventSlots * 2 * sizeof( uint64_t );
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if ( FAILED( CreateCommittedResourceDX12( m_pDevice.Get(), &properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS( &m_pGpuEventReadback ), "readback", "GPU event timestamps" ) ) )
	{
		m_pGpuEventHeap.Reset();
		m_bGpuEventUnavailable = true;
		return;
	}
	void *mapped = nullptr;
	if ( FAILED( m_pGpuEventReadback->Map( 0, nullptr, &mapped ) ) )
	{
		m_pGpuEventReadback.Reset();
		m_pGpuEventHeap.Reset();
		m_bGpuEventUnavailable = true;
		return;
	}
	m_pGpuEventData = static_cast<const uint64_t *>( mapped );
}

void CShaderDeviceDX12::CollectGpuEvents()
{
	if ( !m_pGpuEventData || !m_nTimestampFrequency )
		return;
	const uint64_t completed = CompletedFenceValue();
	const double tickMs = 1000.0 / static_cast<double>( m_nTimestampFrequency );
	for ( uint32_t slot = 0; slot < kGpuEventSlots; ++slot )
	{
		if ( !m_GpuEventFences[slot] || m_GpuEventFences[slot] > completed )
			continue;
		const uint64_t begin = m_pGpuEventData[slot * 2], end = m_pGpuEventData[slot * 2 + 1];
		const uint32_t nameId = m_GpuEventSlotNames[slot];
		if ( begin && end >= begin )
		{
			const double ms = static_cast<double>( end - begin ) * tickMs;
			if ( nameId == kGpuEventCover )
				m_flGpuEventCoveredMs += ms;
			else if ( nameId < m_nGpuEventNames )
			{
				m_GpuEventNames[nameId].sumMs += ms;
				if ( m_bGpuEventTimingRuntime )
				{
					m_GpuEventNames[nameId].overlaySumMs += ms;
				}
			}
			else
				m_flGpuEventOtherMs += ms;
			++m_nGpuEventCompleted;
		}
		else
			++m_nGpuEventInvalid;
		m_GpuEventFences[slot] = 0;
	}
}

bool CShaderDeviceDX12::BeginGpuEventSpan( uint32_t nameId, uint32_t &slot )
{
	if ( m_bGpuTimingStopping || !m_pGpuEventData || m_GpuEventFences[m_nGpuEventSlot] )
	{
		if ( m_pGpuEventData && !m_bGpuTimingStopping )
		{
			++m_nGpuEventSkipped;
			++m_nGpuEventOverflow;
		}
		return false;
	}
	slot = m_nGpuEventSlot;
	m_nGpuEventSlot = ( slot + 1 ) % kGpuEventSlots;
	if ( !m_nGpuEventResolveCount )
		m_nGpuEventResolveStartSlot = slot;
	++m_nGpuEventResolveCount;
	m_GpuEventFences[slot] = ~uint64_t( 0 );
	m_GpuEventSlotNames[slot] = nameId;
	m_Recorder.EndQuery( m_pGpuEventHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 );
	return true;
}

void CShaderDeviceDX12::EndGpuEventSpan( uint32_t slot )
{
	m_Recorder.EndQuery( m_pGpuEventHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1 );
}

void CShaderDeviceDX12::ResolveGpuEventQueriesForSubmit()
{
	if ( !m_nGpuEventResolveCount )
		return;
	const uint32_t start = m_nGpuEventResolveStartSlot;
	const uint32_t count = m_nGpuEventResolveCount;
	const uint64_t fence = NextFenceValue();
	const uint32_t first = MIN( count, kGpuEventSlots - start );
	m_Recorder.ResolveQueryData( m_pGpuEventHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, start * 2, first * 2,
	    m_pGpuEventReadback.Get(), static_cast<UINT64>( start * 2 ) * sizeof( uint64_t ) );
	for ( uint32_t i = 0; i < first; ++i )
		m_GpuEventFences[start + i] = fence;
	if ( first < count )
	{
		const uint32_t second = count - first;
		m_Recorder.ResolveQueryData( m_pGpuEventHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, second * 2,
		    m_pGpuEventReadback.Get(), 0 );
		for ( uint32_t i = 0; i < second; ++i )
			m_GpuEventFences[i] = fence;
	}
	m_nGpuEventResolveCount = 0;
	m_nGpuEventResolveStartSlot = m_nGpuEventSlot;
}

uint32_t CShaderDeviceDX12::InternGpuEventName( const char *name )
{
	for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
		if ( !V_strcmp( m_GpuEventNames[i].name, name ) )
			return i;
	if ( m_nGpuEventNames == kGpuEventNames )
		return kGpuEventNames;
	const uint32_t id = m_nGpuEventNames++;
	V_strncpy( m_GpuEventNames[id].name, name, sizeof( m_GpuEventNames[id].name ) );
	return id;
}

void CShaderDeviceDX12::SuspendGpuPIXEvents()
{
	if ( !m_bRecording )
		return;
	while ( m_nGpuPixOverflowClosed < m_nGpuPixOverflow )
	{
		m_Recorder.EndEvent();
		++m_nGpuPixOverflowClosed;
	}
	for ( int i = static_cast<int>( m_nGpuPixDepth ) - 1; i >= 0; --i )
	{
		if ( m_GpuPixStack[i].timing )
		{
			EndGpuEventSpan( m_GpuPixStack[i].slot );
			m_GpuPixStack[i].timing = false;
		}
		m_Recorder.EndEvent();
	}
	if ( m_bGpuEventCoverOpen )
	{
		EndGpuEventSpan( m_nGpuEventCoverSlot );
		m_bGpuEventCoverOpen = false;
	}
}

void CShaderDeviceDX12::ResumeGpuPIXEvents()
{
	if ( m_bGpuTimingStopping || !m_bRecording || !m_nGpuPixDepth )
		return;
	if ( m_bGpuEventTiming && m_pGpuEventData )
		m_bGpuEventCoverOpen = BeginGpuEventSpan( kGpuEventCover, m_nGpuEventCoverSlot );
	for ( uint32_t i = 0; i < m_nGpuPixDepth; ++i )
	{
		m_Recorder.BeginEvent( m_GpuPixStack[i].name );
		m_GpuPixStack[i].timing = m_bGpuEventTiming && m_pGpuEventData && BeginGpuEventSpan( m_GpuPixStack[i].nameId, m_GpuPixStack[i].slot );
	}
}

void CShaderDeviceDX12::BeginGpuPIXEvent( const char *szName )
{
	if ( !szName || !szName[0] || !m_bRecording || !IsRecordingOwner() || m_bFailed )
		return;
	char name[64];
	V_strncpy( name, szName, sizeof( name ) );
	if ( !name[0] )
		return;
	if ( m_nGpuPixOverflow || m_nGpuPixDepth == kGpuEventStack )
	{
		if ( !m_nGpuPixOverflow )
			++m_nGpuEventScopeErrors;
		++m_nGpuPixOverflow;
		m_Recorder.BeginEvent( name );
		return;
	}
	if ( m_bGpuEventTiming )
		EnsureGpuTiming();
	uint32_t nameId = kGpuEventNames;
	if ( m_bGpuEventTiming && m_pGpuEventData )
	{
		nameId = InternGpuEventName( name );
		if ( nameId < kGpuEventNames )
		{
			if ( !m_GpuEventNames[nameId].count && !m_GpuEventNames[nameId].overlayCount )
				m_GpuEventNames[nameId].depth = static_cast<uint8_t>( m_nGpuPixDepth );
			++m_GpuEventNames[nameId].count;
			if ( m_bGpuEventTimingRuntime )
				++m_GpuEventNames[nameId].overlayCount;
		}
		else
			++m_nGpuEventOtherCount;
		if ( !m_nGpuPixDepth )
			m_bGpuEventCoverOpen = BeginGpuEventSpan( kGpuEventCover, m_nGpuEventCoverSlot );
	}
	if ( m_pBreadcrumbData )
	{
		char text[kBreadcrumbText];
		V_snprintf( text, sizeof( text ), "event %s", name );
		GpuBreadcrumbEnd( GpuBreadcrumbBegin( text ) );
	}
	m_Recorder.BeginEvent( name );
	GpuPixScopeDX12 &scope = m_GpuPixStack[m_nGpuPixDepth++];
	V_strncpy( scope.name, name, sizeof( scope.name ) );
	scope.nameId = nameId;
	scope.timing = m_bGpuEventTiming && m_pGpuEventData && BeginGpuEventSpan( nameId, scope.slot );
}

void CShaderDeviceDX12::EndGpuPIXEvent()
{
	if ( !m_bRecording || !IsRecordingOwner() || m_bFailed )
		return;
	if ( m_nGpuPixOverflow )
	{
		--m_nGpuPixOverflow;
		if ( m_nGpuPixOverflowClosed )
			--m_nGpuPixOverflowClosed;
		else
			m_Recorder.EndEvent();
		return;
	}
	if ( !m_nGpuPixDepth )
	{
		++m_nGpuEventScopeErrors;
		return;
	}
	GpuPixScopeDX12 &scope = m_GpuPixStack[--m_nGpuPixDepth];
	if ( scope.timing )
		EndGpuEventSpan( scope.slot );
	m_Recorder.EndEvent();
	if ( !m_nGpuPixDepth && m_bGpuEventCoverOpen )
	{
		EndGpuEventSpan( m_nGpuEventCoverSlot );
		m_bGpuEventCoverOpen = false;
	}
}

void CShaderDeviceDX12::SetGpuPIXMarker( const char *szName )
{
	if ( !szName || !szName[0] || !m_bRecording || !IsRecordingOwner() || m_bFailed )
		return;
	m_Recorder.SetMarker( szName );
}

void CShaderDeviceDX12::ResetGpuTimingOverlay()
{
	m_flGpuOverlayTimeSumMs = 0.0;
	m_flGpuOverlayWindowStart = Plat_FloatTime();
	m_nGpuOverlayTimePresented = 0;
	m_flGpuFrameAccumMs = 0.0;
	m_flLastGpuFrameMs = 0.0f;
	m_nLastGpuFrameSeq = 0;
	for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
	{
		m_GpuEventNames[i].overlaySumMs = 0.0;
		m_GpuEventNames[i].overlayCount = 0;
	}
}

//-----------------------------------------------------------------------------
// Purpose: -dx12breadcrumbs: a persistently mapped readback buffer the queue writes sequence numbers into
//			(WriteBufferImmediate, ID3D12GraphicsCommandList2). Readback heaps stay in COPY_DEST, the state the
//			write requires.
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::InitBreadcrumbs()
{
	if ( m_pBreadcrumbData || !CommandLine() || !CommandLine()->CheckParm( "-dx12breadcrumbs" ) )
		return;
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = 256;
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	void *pData = nullptr;
	if ( FAILED( m_pDevice->CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS( &m_pBreadcrumbs ) ) ) ||
	    FAILED( m_pBreadcrumbs->Map( 0, nullptr, &pData ) ) )
	{
		Warning( "ShaderAPIDX12: -dx12breadcrumbs: readback buffer unavailable\n" );
		m_pBreadcrumbs.Reset();
		return;
	}
	m_pBreadcrumbData = static_cast<volatile uint32_t *>( pData );
	m_pBreadcrumbData[0] = m_pBreadcrumbData[1] = 0;
	m_pBreadcrumbText = new char[kBreadcrumbRing][kBreadcrumbText]();
	Msg( "ShaderAPIDX12: -dx12breadcrumbs: GPU hang breadcrumbs on every draw and GPU event\n" );
}

uint32_t CShaderDeviceDX12::GpuBreadcrumbBegin( const char *szText )
{
	if ( !m_pBreadcrumbData || !m_bRecording || !IsRecordingOwner() || m_bFailed )
		return 0;
	const uint32_t nSequence = ++m_nBreadcrumbSequence;
	V_strncpy( m_pBreadcrumbText[nSequence % kBreadcrumbRing], szText ? szText : "", kBreadcrumbText );
	m_Recorder.WriteBufferImmediate( m_pBreadcrumbs->GetGPUVirtualAddress(), nSequence, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN );
	return nSequence;
}

void CShaderDeviceDX12::GpuBreadcrumbEnd( uint32_t nSequence )
{
	if ( !nSequence || !m_pBreadcrumbData || !m_bRecording || !IsRecordingOwner() || m_bFailed )
		return;
	m_Recorder.WriteBufferImmediate( m_pBreadcrumbs->GetGPUVirtualAddress() + 4, nSequence, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT );
}

//-----------------------------------------------------------------------------
// Purpose: Logs where the queue stopped: the last breadcrumb whose top-of-pipe write landed (started) and the last
//			whose bottom-of-pipe write landed (completed), with the descriptions of everything in between.
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::DumpBreadcrumbs()
{
	if ( !m_pBreadcrumbData )
		return;
	const uint32_t nStarted = m_pBreadcrumbData[0], nCompleted = m_pBreadcrumbData[1];
	Warning( "ShaderAPIDX12 breadcrumbs: recorded %u, last started %u, last completed %u\n", m_nBreadcrumbSequence, nStarted, nCompleted );
	const uint32_t nFirst = nCompleted > 8 ? nCompleted - 8 : 1;
	const uint32_t nLast = MIN( MAX( nStarted, nCompleted ) + 8, m_nBreadcrumbSequence );
	for ( uint32_t n = nFirst; n <= nLast && n - nFirst < 64; ++n )
		Warning( "  %s %u: %s\n", n <= nCompleted ? "done   " : n <= nStarted ? "STARTED" :
		                                                                        "pending",
		    n, m_pBreadcrumbText[n % kBreadcrumbRing] );
}

void CShaderDeviceDX12::SetGpuTimingEnabled( bool bEnabled )
{
	if ( bEnabled == m_bGpuEventTimingRuntime )
		return;
	m_bGpuEventTimingRuntime = bEnabled;
	const bool bTiming = m_bGpuEventTimingCommandLine || m_bGpuEventTimingRuntime;
	if ( bTiming != m_bGpuEventTiming )
		m_bGpuEventTiming = bTiming;
	ResetGpuTimingOverlay();
}

bool CShaderDeviceDX12::LastGpuFrameMs( float &flMs, uint32_t &nSeq ) const
{
	if ( !m_nLastGpuFrameSeq )
		return false;
	flMs = m_flLastGpuFrameMs;
	nSeq = m_nLastGpuFrameSeq;
	return true;
}

bool CShaderDeviceDX12::ConsumeGpuTimingOverlay( ShaderAPIDX12GpuTiming_t &stats )
{
	if ( !m_bGpuEventTimingRuntime || !m_pGpuEventData )
		return false;
	CollectGpuTiming();
	if ( !m_flGpuOverlayWindowStart )
		ResetGpuTimingOverlay();
	if ( Plat_FloatTime() - m_flGpuOverlayWindowStart < 0.5 || !m_nGpuOverlayTimePresented )
		return false;
	const double frames = static_cast<double>( m_nGpuOverlayTimePresented );
	stats = {};
	stats.available = true;
	stats.gpuFrameMs = static_cast<float>( m_flGpuOverlayTimeSumMs / frames );
	stats.sampleFrames = m_nGpuOverlayTimePresented;
	double eventMs[kGpuEventNames] = {};
	bool selected[kGpuEventNames] = {};
	bool parent[kGpuEventNames] = {};
	bool include[kGpuEventNames] = {};
	for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
		eventMs[i] = m_GpuEventNames[i].overlaySumMs / frames;
	for ( uint32_t rank = 0; rank < SHADERAPIDX12_GPU_TIMING_MAX_EVENTS; ++rank )
	{
		int best = -1;
		for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
			if ( !selected[i] && eventMs[i] >= 0.01 && ( best < 0 || eventMs[i] > eventMs[best] ) )
				best = static_cast<int>( i );
		if ( best < 0 )
			break;
		selected[best] = true;
	}
	for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
		if ( selected[i] )
		{
			int depth = m_GpuEventNames[i].depth;
			for ( int j = static_cast<int>( i ) - 1; depth > 0 && j >= 0; --j )
				if ( m_GpuEventNames[j].depth < depth )
				{
					parent[j] = true;
					depth = m_GpuEventNames[j].depth;
				}
		}
	for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
		include[i] = selected[i] || parent[i];
	for ( ;; )
	{
		uint32_t count = 0;
		for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
			count += include[i] ? 1 : 0;
		if ( count <= SHADERAPIDX12_GPU_TIMING_MAX_EVENTS )
			break;
		int worst = -1;
		for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
			if ( include[i] && selected[i] && !parent[i] && ( worst < 0 || eventMs[i] < eventMs[worst] ) )
				worst = static_cast<int>( i );
		if ( worst < 0 )
			break;
		include[worst] = selected[worst] = false;
	}
	for ( uint32_t i = 0; i < m_nGpuEventNames && stats.count < SHADERAPIDX12_GPU_TIMING_MAX_EVENTS; ++i )
		if ( include[i] )
		{
			ShaderAPIDX12GpuTimingEvent_t &out = stats.events[stats.count++];
			V_strncpy( out.name, m_GpuEventNames[i].name, sizeof( out.name ) );
			out.ms = static_cast<float>( eventMs[i] );
			out.depth = m_GpuEventNames[i].depth;
		}
	ResetGpuTimingOverlay();
	return true;
}

bool CShaderDeviceDX12::ConsumeGpuEventStats( GpuEventStatsDX12 &stats )
{
	if ( !m_bGpuEventTiming )
		return false;
	CollectGpuEvents();
	stats = {};
	stats.available = m_pGpuEventData != nullptr;
	stats.presentedFrames = m_nGpuTimePresented;
	stats.completedSpans = m_nGpuEventCompleted;
	stats.skippedSpans = m_nGpuEventSkipped;
	stats.overflowSpans = m_nGpuEventOverflow;
	stats.invalidSpans = m_nGpuEventInvalid;
	stats.scopeErrors = m_nGpuEventScopeErrors;
	const double frames = stats.presentedFrames;
	stats.coveredMsPerFrame = frames ? m_flGpuEventCoveredMs / frames : 0.0;
	for ( uint32_t i = 0; i < m_nGpuEventNames && stats.count < ARRAYSIZE( stats.events ); ++i )
	{
		if ( !m_GpuEventNames[i].count && m_GpuEventNames[i].sumMs == 0.0 )
			continue;
		GpuEventStatDX12 &out = stats.events[stats.count++];
		V_strncpy( out.name, m_GpuEventNames[i].name, sizeof( out.name ) );
		out.msPerFrame = frames ? m_GpuEventNames[i].sumMs / frames : 0.0;
		out.countPerFrame = frames ? m_GpuEventNames[i].count / frames : 0.0;
		out.depth = m_GpuEventNames[i].depth;
	}
	if ( ( m_nGpuEventOtherCount || m_flGpuEventOtherMs != 0.0 ) && stats.count < ARRAYSIZE( stats.events ) )
	{
		GpuEventStatDX12 &out = stats.events[stats.count++];
		V_strncpy( out.name, "(other)", sizeof( out.name ) );
		out.msPerFrame = frames ? m_flGpuEventOtherMs / frames : 0.0;
		out.countPerFrame = frames ? m_nGpuEventOtherCount / frames : 0.0;
	}
	for ( uint32_t slot = 0; slot < kGpuEventSlots; ++slot )
		if ( m_GpuEventFences[slot] )
			++stats.pendingSpans;
	for ( uint32_t i = 0; i < m_nGpuPixDepth; ++i )
		if ( m_GpuPixStack[i].timing )
			++stats.pendingSpans;
	if ( m_bGpuEventCoverOpen )
		++stats.pendingSpans;
	for ( uint32_t i = 0; i < m_nGpuEventNames; ++i )
	{
		m_GpuEventNames[i].sumMs = 0;
		m_GpuEventNames[i].count = 0;
	}
	m_flGpuEventCoveredMs = m_flGpuEventOtherMs = 0;
	m_nGpuEventOtherCount = 0;
	m_nGpuEventCompleted = m_nGpuEventSkipped = m_nGpuEventOverflow = m_nGpuEventInvalid = m_nGpuEventScopeErrors = 0;
	return stats.presentedFrames != 0;
}

//-----------------------------------------------------------------------------
// Purpose: Returns and resets the average GPU frame time accumulated since the last call
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::ConsumeGpuTime( double &flAverageMs, uint32_t &nFrames )
{
	// Optional stage windows collect here too, so a short capture need not wait for another submit.
	if ( m_bShadowTimingEnabled )
		CollectGpuTiming();
	nFrames = m_nGpuTimePresented;
	flAverageMs = nFrames ? m_flGpuTimeSumMs / nFrames : 0.0;
	m_flGpuTimeSumMs = 0.0;
	m_nGpuTimePresented = 0;
	// EndFrame calls this inside the actual -dx12stats window, including -dx12statsframes overrides.
	// It still runs when timing queries are unavailable, so the boot memory report is never lost.
	if ( !m_bStatsMemoryReportPrinted && IsRecordingOwner() && IsInitialized() )
	{
		m_bStatsMemoryReportPrinted = true;
		PrintMemoryReport();
	}
	return nFrames != 0;
}

//-----------------------------------------------------------------------------
// Purpose: Copies/resolves (or gamma-corrects) scene colour to the back buffer, submits and presents
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::Present()
{
	ZoneNamedN( ___tracy_scoped_zone, "DX12 Present", DX12_ZONES_ACTIVE );
	if ( !IsRecordingOwner() )
		return;
	FinishRenderAllocFrame();
	if ( !m_pCurrentView || !CommandList() )
		return;
	const bool mapReport = s_bMapMemoryReportRequested.exchange( false, std::memory_order_acq_rel );
	const bool detailedReport = s_bMemoryReportRequested.exchange( false, std::memory_order_acq_rel );
	if ( mapReport || detailedReport )
		PrintMemoryReport( detailedReport );
	const unsigned traceFrames = 300;
	if ( mapReport && CommandLine() && CommandLine()->CheckParm( "-dx12dred" ) )
		m_nMapMemoryFramesLeft = traceFrames;
	if ( m_nMapMemoryFramesLeft )
	{
		uint64_t usage, budget;
		if ( QueryLocalVideoMemory( usage, budget ) )
			Msg( "ShaderAPIDX12: map Present %u local %llu / %llu bytes\n", traceFrames - m_nMapMemoryFramesLeft,
			    static_cast<unsigned long long>( usage ), static_cast<unsigned long long>( budget ) );
		--m_nMapMemoryFramesLeft;
	}
	m_Lighting.Reclaim();
	if ( m_Lighting.PresentationBlocked() )
	{
		Submit( false );
		return;
	}
	FlushSubmissions();
	View &view = *m_pCurrentView;
	RECT rect{};
	GetClientRect( view.hwnd, &rect );
	const int nWidth = rect.right - rect.left, nHeight = rect.bottom - rect.top;
	if ( nWidth <= 0 || nHeight <= 0 || IsIconic( view.hwnd ) )
	{
		view.suspended = true;
		Submit( false );
		ApplyFrameGenSelect();
		return;
	}
	// Exclusive fullscreen refused by DXGI (SetExclusiveFullscreen) is retried once each time the window comes to the
	// front; the forced resize re-enters it.
	bool bRetryFullscreen = false;
	if ( !m_bWindowed && view.fullscreenReleased && !view.suspended )
	{
		const bool bForeground = GetForegroundWindow() == view.hwnd;
		bRetryFullscreen = bForeground && !view.fullscreenWasForeground;
		view.fullscreenWasForeground = bForeground;
	}
	// Windowed views follow their client rect. An exclusive fullscreen view keeps the engine's mode size: DXGI scales
	// it when the output lacks that mode, and only the engine changes it (ChangeMode).
	if ( !ResizeView( view, m_bWindowed ? nWidth : view.width, m_bWindowed ? nHeight : view.height, bRetryFullscreen ) )
		return;
	m_nWidth = view.width;
	m_nHeight = view.height;
	if ( !view.sceneColor || !view.swap )
		return;
	if ( view.occluded )
	{
		const HRESULT hrTest = view.swap->Present( 0, DXGI_PRESENT_TEST );
		if ( hrTest == DXGI_STATUS_OCCLUDED )
		{
			Submit( false );
			ApplyFrameGenSelect();
			return;
		}
		if ( !CheckDevice( "occlusion test", hrTest ) )
			return;
		view.occluded = false;
	}
	// Frame generation (F10): the provider's per-present calls run here with the worker drained. A frame without a
	// dispatch presents in pass-through. Every provider reads scene depth in DEPTH_WRITE at present time.
	const bool bFrameGenActive = m_FrameGen.Kind() != FrameGenKindDX12::None && g_pShaderAPIDX12 && g_pShaderAPIDX12->FrameGenDispatchedThisFrame();
	const uint32_t nFrameId = bFrameGenActive ? g_pShaderAPIDX12->FrameGenFrameId() : m_nLastPresentId + 1;
	++m_nPresentSerial;
	if ( m_FrameGen.Kind() != FrameGenKindDX12::None )
	{
		m_FrameGen.PrepareFrame( bFrameGenActive, nFrameId, m_nPresentSerial, view.width, view.height, view.swap.Get() );
		if ( bFrameGenActive )
			TransitionSceneDepth( D3D12_RESOURCE_STATE_DEPTH_WRITE );
	}
	// Display HDR toggles arrive without a window message, so the output's colour space is polled every 60 presents.
	static uint32_t s_nHdrQueryFrame = 0;
	if ( ++s_nHdrQueryFrame >= 60 )
	{
		s_nHdrQueryFrame = 0;
		QueryDisplayHdr( view );
	}
	float flGamma[4];
	// The scene is drawn into the back buffer whenever it needs a gamma ramp, the HDR output scale or an 8-bit (sRGB)
	// encode; otherwise it is resolved or copied. MSAA never meets an 8-bit chain: frame generation (the only 8-bit
	// user) rejects MSAA.
	const float flPresentScale = g_pShaderAPIDX12 ? g_pShaderAPIDX12->PresentOutputScale() : 1.f;
	const bool bEncode = PresentGammaCoefficients( flGamma ) || flPresentScale != 1.f || m_PresentFormat != SceneColorFormat();
	ID3D12Resource *pBack = CurrentBackBuffer();
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = pBack;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
	barrier.Transition.StateAfter = bEncode ? D3D12_RESOURCE_STATE_RENDER_TARGET : ( m_nSampleCount > 1 ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST );
	m_Recorder.ResourceBarrier( 1, &barrier );
	if ( bEncode )
	{
		D3D12_RESOURCE_STATES backState = D3D12_RESOURCE_STATE_RENDER_TARGET;
		if ( !g_pShaderAPIDX12 || !g_pShaderAPIDX12->EncodeSceneTo( pBack, backState ) || backState != D3D12_RESOURCE_STATE_RENDER_TARGET )
		{
			FailDevice( "presentation encode", E_FAIL );
			return;
		}
	}
	else if ( m_nSampleCount > 1 )
	{
		TransitionSceneColor( D3D12_RESOURCE_STATE_RESOLVE_SOURCE );
		m_Recorder.ResolveSubresource( pBack, 0, view.sceneColor.Get(), 0, SceneColorFormat() );
	}
	else
	{
		TransitionSceneColor( D3D12_RESOURCE_STATE_COPY_SOURCE );
		m_Recorder.CopyResource( pBack, view.sceneColor.Get() );
	}
	V_swap( barrier.Transition.StateBefore, barrier.Transition.StateAfter );
	m_Recorder.ResourceBarrier( 1, &barrier );
	TransitionSceneColor( D3D12_RESOURCE_STATE_RENDER_TARGET );
	m_bNextSubmitEndsFrame = true;
	const bool bSubmitted = Submit( false ) != 0;
	m_bNextSubmitEndsFrame = false;
	if ( !bSubmitted )
		return;
	++m_nGpuTimePresented;
	if ( m_bGpuEventTimingRuntime )
		++m_nGpuOverlayTimePresented;
	if ( m_bShadowTimingEnabled )
	{
		++m_GpuStageStats.presentedFrames;
		m_nGpuReceiverViewOrdinal = 0;
	}
	const UINT nInterval = m_bWaitForVsync ? 1 : 0;
	const UINT nFlags = !m_bWaitForVsync && m_bAllowTearing && m_bWindowed ? DXGI_PRESENT_ALLOW_TEARING : 0;
	if ( m_hSubmitThread )
	{
		// Present runs on the submission worker after this frame's ExecuteCommandLists. Every later
		// swap-chain or queue access on this thread calls FlushPresent/FlushSubmissions first.
		SubmitOpDX12 op{};
		op.kind = SubmitOpDX12::Present;
		op.swap = view.swap.Get();
		op.view = &view;
		op.interval = nInterval;
		op.flags = nFlags;
		op.frameId = nFrameId;
		op.framegenActive = bFrameGenActive;
		EnqueueSubmission( op );
	}
	else
	{
		HRESULT hr;
		{
			ZoneNamedN( nativePresent, "DX12 DXGI Present", DX12_ZONES_ACTIVE );
			m_FrameGen.BeforePresent( nFrameId, bFrameGenActive );
			TracePipelinePresent();
			hr = view.swap->Present( nInterval, nFlags );
			m_FrameGen.AfterPresent( nFrameId );
		}
		if ( hr == DXGI_STATUS_OCCLUDED )
			view.occluded = true;
		else
			CheckDevice( "Present", hr );
	}
	m_nLastPresentId = nFrameId;
	// A kind switch requested this frame applies here: the frame's image is consumed and the recorder is empty (F5).
	ApplyFrameGenSelect();
#ifdef TRACY_ENABLE
	if ( TracyIsStarted )
	{
		FrameMark;
	}
#endif
	RefreshTracyZonesDX12();
}

//-----------------------------------------------------------------------------
// Purpose: Stores the gamma settings; exclusive fullscreen also programs the DXGI output ramp
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::SetHardwareGammaRamp( float fGamma, float fGammaTVRangeMin, float fGammaTVRangeMax, float fGammaTVExponent, bool bTVEnabled )
{
	m_flGamma = fGamma;
	m_flGammaMin = fGammaTVRangeMin;
	m_flGammaMax = fGammaTVRangeMax;
	m_flGammaExponent = fGammaTVExponent;
	m_bGammaTV = bTVEnabled;
	// DXGI output gamma is defined only for exclusive fullscreen presentation.
	FlushSubmissions();
	if ( m_bWindowed || !m_pCurrentView || !m_pCurrentView->swap )
		return;
	Microsoft::WRL::ComPtr<IDXGIOutput> output;
	HRESULT hr = m_pCurrentView->swap->GetContainingOutput( &output );
	DXGI_GAMMA_CONTROL_CAPABILITIES caps{};
	if ( SUCCEEDED( hr ) )
		hr = output->GetGammaControlCapabilities( &caps );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: gamma capabilities failed (0x%08x)\n", static_cast<unsigned>( hr ) );
		return;
	}
	DXGI_GAMMA_CONTROL ramp{};
	ramp.Scale = { 1, 1, 1 };
	for ( UINT i = 0; i < caps.NumGammaControlPoints; ++i )
	{
		float flCorrection = powf( clamp( caps.ControlPointPositions[i], 0.0f, 1.0f ), fGamma / 2.2f );
		if ( bTVEnabled )
		{
			flCorrection = powf( flCorrection, 2.2f / fGammaTVExponent );
			flCorrection = flCorrection * ( fGammaTVRangeMax - fGammaTVRangeMin ) / 255.0f + fGammaTVRangeMin / 255.0f;
		}
		flCorrection = clamp( flCorrection, caps.MinConvertedValue, caps.MaxConvertedValue );
		ramp.GammaCurve[i] = { flCorrection, flCorrection, flCorrection };
	}
	hr = output->SetGammaControl( &ramp );
	if ( FAILED( hr ) )
		Warning( "ShaderAPIDX12: SetGammaControl failed (0x%08x)\n", static_cast<unsigned>( hr ) );
}

//-----------------------------------------------------------------------------
// Purpose: View management; the first view becomes current
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::AddView( void *hWnd )
{
	if ( !IsRecordingOwner() || !hWnd || !IsWindow( static_cast<HWND>( hWnd ) ) )
		return false;
	FlushSubmissions();
	for ( const View *pView : m_Views )
		if ( pView->hwnd == hWnd )
			return true;
	RECT rect{};
	GetClientRect( static_cast<HWND>( hWnd ), &rect );
	View *pView = new View;
	if ( !CreateView( *pView, static_cast<HWND>( hWnd ), rect.right - rect.left, rect.bottom - rect.top ) )
	{
		delete pView;
		return false;
	}
	if ( !m_pCurrentView )
	{
		m_pCurrentView = pView;
		m_nWidth = pView->width;
		m_nHeight = pView->height;
	}
	m_Views.AddToTail( pView );
	return true;
}

void CShaderDeviceDX12::RemoveView( void *hWnd )
{
	if ( !IsRecordingOwner() )
		return;
	FlushSubmissions();
	for ( int i = 0; i < m_Views.Count(); ++i )
		if ( m_Views[i]->hwnd == hWnd )
		{
			View *pView = m_Views[i];
			if ( m_bRecording )
				Submit( false );
			if ( !WaitForFence( pView->lastFence ) )
				return;
			if ( pView->swap && !m_bWindowed )
				pView->swap->SetFullscreenState( FALSE, nullptr );
			if ( m_pCurrentView == pView )
				m_pCurrentView = nullptr;
			delete pView;
			m_Views.Remove( i );
			if ( !m_pCurrentView && !m_Views.IsEmpty() )
				m_pCurrentView = m_Views[0];
			m_nWidth = m_pCurrentView ? m_pCurrentView->width : 0;
			m_nHeight = m_pCurrentView ? m_pCurrentView->height : 0;
			return;
		}
}

void CShaderDeviceDX12::SetView( void *hWnd )
{
	if ( !IsRecordingOwner() )
		return;
	FlushSubmissions();
	if ( !hWnd )
		hWnd = m_pWindow;
	bool bFound = false;
	for ( const View *pView : m_Views )
		if ( pView->hwnd == hWnd )
		{
			bFound = true;
			break;
		}
	if ( !bFound && hWnd && IsWindow( static_cast<HWND>( hWnd ) ) )
	{
		if ( !AddView( hWnd ) )
			return;
		bFound = true;
	}
	if ( !bFound )
	{
		Warning( "ShaderAPIDX12: SetView requires a valid HWND\n" );
		return;
	}
	for ( View *pView : m_Views )
		if ( pView->hwnd == hWnd )
		{
			if ( pView != m_pCurrentView && m_bRecording && !Submit( false ) )
				return;
			m_pCurrentView = pView;
			m_nWidth = pView->width;
			m_nHeight = pView->height;
			return;
		}
}

//-----------------------------------------------------------------------------
// Purpose: Claims / releases the single recording-owner thread
//-----------------------------------------------------------------------------
bool CShaderDeviceDX12::AcquireRecordingOwnership()
{
	const unsigned nThread = GetCurrentThreadId();
	// A failed claim can only observe our own id if this thread already owns recording.
	if ( m_nOwnerThread.AssignIf( 0, nThread ) || m_nOwnerThread == nThread )
	{
		SetRenderAllocOwner( true );
		return true;
	}
	Warning( "ShaderAPIDX12: recording owner still active on another thread\n" );
	return false;
}

void CShaderDeviceDX12::ReleaseRecordingOwnership()
{
	if ( !IsRecordingOwner() )
	{
		Warning( "ShaderAPIDX12: release recording owner from wrong thread\n" );
		return;
	}
	SetRenderAllocOwner( false );
	// The owned FIFO joins its CPU consumer before handing off. An open command list and its
	// fence-retired resources can continue on the next owner without submitting or waiting.
	m_nOwnerThread = 0;
}

// ShaderDevice001 retains this ABI slot; no runtime source compiler is provided.
IShaderBuffer *CShaderDeviceDX12::CompileShader( const char *, size_t, const char * )
{
	Warning( "ShaderAPIDX12: runtime shader compilation is unavailable; use offline bytecode\n" );
	return nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: Reads the forced-early-depth flag of a native program: the SM5 DCL_GLOBAL_FLAGS token of DXBC, the
//          reflected requirement flags of DXIL. A force-early-depth shader has been audited by its source
//          compiler to preserve coverage before the backend removes its pixel stage.
//-----------------------------------------------------------------------------
static bool NativeShaderForcesEarlyDepth( const unsigned char *pBits, size_t nBytes )
{
	if ( ClassifyShaderBytecodeDX12( pBits, nBytes ) == ShaderBytecodeKindDX12::Dxil )
	{
		Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
		return SUCCEEDED( ReflectShaderDX12( pBits, nBytes, &reflection ) ) &&
		    ( reflection->GetRequiresFlags() & D3D_SHADER_REQUIRES_EARLY_DEPTH_STENCIL ) != 0;
	}
	if ( !pBits || nBytes < 36 || memcmp( pBits, "DXBC", 4 ) )
		return false;
	auto u32 = [&]( size_t offset, uint32_t &value )
	{
		if ( offset > nBytes - sizeof( uint32_t ) )
			return false;
		memcpy( &value, pBits + offset, sizeof( value ) );
		return true;
	};
	uint32_t total = 0, chunks = 0;
	if ( !u32( 24, total ) || total != nBytes || !u32( 28, chunks ) || !chunks || chunks > 128 ||
	    chunks > ( nBytes - 32 ) / sizeof( uint32_t ) )
		return false;
	static constexpr uint32_t kOpcodeMask = 0x000007ffu;
	static constexpr uint32_t kInstructionLengthMask = 0x7f000000u;
	static constexpr uint32_t kInstructionLengthShift = 24;
	static constexpr uint32_t kDclGlobalFlagsOpcode = 106u;
	static constexpr uint32_t kForceEarlyDepth = 1u << 13;
	for ( uint32_t chunk = 0; chunk < chunks; ++chunk )
	{
		uint32_t offset = 0, bytes = 0;
		if ( !u32( 32 + chunk * sizeof( uint32_t ), offset ) || offset > nBytes - 8 ||
		    !u32( offset + 4, bytes ) || bytes > nBytes - offset - 8 )
			return false;
		if ( memcmp( pBits + offset, "SHDR", 4 ) && memcmp( pBits + offset, "SHEX", 4 ) )
			continue;
		if ( bytes < 8 )
			return false;
		uint32_t words = 0;
		if ( !u32( offset + 12, words ) || words < 2 || words > bytes / sizeof( uint32_t ) )
			return false;
		const size_t end = offset + 8 + size_t( words ) * sizeof( uint32_t );
		if ( end > nBytes )
			return false;
		for ( size_t cursor = offset + 16; cursor < end; )
		{
			uint32_t token = 0;
			if ( !u32( cursor, token ) )
				return false;
			if ( ( token & kOpcodeMask ) == kDclGlobalFlagsOpcode )
				return ( token & kForceEarlyDepth ) != 0;
			const uint32_t length = ( token & kInstructionLengthMask ) >> kInstructionLengthShift;
			if ( !length || size_t( length ) * sizeof( uint32_t ) > end - cursor )
				return false;
			cursor += size_t( length ) * sizeof( uint32_t );
		}
	}
	return false;
}

//-----------------------------------------------------------------------------
// Purpose: Allocates a shader record holding a copy of the DXBC or legacy (VCS) bytecode
//-----------------------------------------------------------------------------
static ShaderRecordDX12 *CreateShaderRecord( IShaderBuffer *pShaderBuffer, bool bPixel )
{
	if ( !pShaderBuffer || !pShaderBuffer->GetBits() || pShaderBuffer->GetSize() < 4 )
		return nullptr;
	const unsigned char *pBits = static_cast<const unsigned char *>( pShaderBuffer->GetBits() );
	const int nBytes = static_cast<int>( pShaderBuffer->GetSize() );
	static CInterlockedIntT<uint64> s_nNextIdentity( 1 );
	ShaderRecordDX12 *pRecord = new ShaderRecordDX12;
	pRecord->identity = s_nNextIdentity.AtomicAdd( 1 );
	pRecord->stagePixel = bPixel;
	if ( memcmp( pBits, "DXBC", 4 ) == 0 )
		pRecord->bytecode.CopyArray( pBits, nBytes );
	else
		pRecord->legacyBytecode.CopyArray( pBits, nBytes );
	if ( pRecord->legacyBytecode.IsEmpty() )
	{
		pRecord->dxil = ClassifyShaderBytecodeDX12( pBits, nBytes ) == ShaderBytecodeKindDX12::Dxil;
		pRecord->forceEarlyDepth = NativeShaderForcesEarlyDepth( pBits, static_cast<size_t>( nBytes ) );
	}
	if ( pRecord->legacyBytecode.IsEmpty() )
	{
		CUtlString error;
		if ( !ValidateLightingShaderDX12( pRecord->Bytecode(), bPixel, &pRecord->lightingAbi, error, &pRecord->sunVisibilityAbi, &pRecord->propVisibilityAbi, &pRecord->pbrSpots, &pRecord->probeAbi ) )
		{
			Warning( "Shadowmaps: required native shader unavailable: %s\n", error.Get() );
			delete pRecord;
			return nullptr;
		}
	}
	return pRecord;
}

//-----------------------------------------------------------------------------
// Purpose: Shader handles are ShaderRecordDX12 pointers; destruction retires dependent pipelines first
//-----------------------------------------------------------------------------
VertexShaderHandle_t CShaderDeviceDX12::CreateVertexShader( IShaderBuffer *pShaderBuffer )
{
	return reinterpret_cast<VertexShaderHandle_t>( CreateShaderRecord( pShaderBuffer, false ) );
}

void CShaderDeviceDX12::DestroyVertexShader( VertexShaderHandle_t hShader )
{
	ShaderRecordDX12 *pRecord = reinterpret_cast<ShaderRecordDX12 *>( hShader );
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->RetireShaderPipelines( pRecord );
	delete pRecord;
}

GeometryShaderHandle_t CShaderDeviceDX12::CreateGeometryShader( IShaderBuffer *pShaderBuffer )
{
	ShaderRecordDX12 *pRecord = CreateShaderRecord( pShaderBuffer, false );
	if ( pRecord )
		pRecord->stageGeometry = true;
	return reinterpret_cast<GeometryShaderHandle_t>( pRecord );
}

void CShaderDeviceDX12::DestroyGeometryShader( GeometryShaderHandle_t hShader )
{
	ShaderRecordDX12 *pRecord = reinterpret_cast<ShaderRecordDX12 *>( hShader );
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->RetireShaderPipelines( pRecord );
	delete pRecord;
}

PixelShaderHandle_t CShaderDeviceDX12::CreatePixelShader( IShaderBuffer *pShaderBuffer )
{
	return reinterpret_cast<PixelShaderHandle_t>( CreateShaderRecord( pShaderBuffer, true ) );
}

void CShaderDeviceDX12::DestroyPixelShader( PixelShaderHandle_t hShader )
{
	ShaderRecordDX12 *pRecord = reinterpret_cast<ShaderRecordDX12 *>( hShader );
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->RetireShaderPipelines( pRecord );
	delete pRecord;
}

//-----------------------------------------------------------------------------
// Purpose: Draw callback of static meshes; renders through the shader API's material path
//-----------------------------------------------------------------------------
static void DrawStaticMesh( void *, CMeshDX12 *pMesh, int nFirst, int nCount, const CPrimList *pMore, int nMore )
{
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->DrawMaterialMesh( pMesh, nFirst, nCount, pMore, nMore );
}

//-----------------------------------------------------------------------------
// Mesh and buffer creation
//-----------------------------------------------------------------------------
IMesh *CShaderDeviceDX12::CreateStaticMesh( VertexFormat_t vertexFormat, const char *, IMaterial * )
{
	return new CMeshDX12( vertexFormat, 0, false, DrawStaticMesh, nullptr );
}

void CShaderDeviceDX12::DestroyStaticMesh( IMesh *pMesh )
{
	CGeometryTransactionDX12 transaction;
	transaction.Begin();
	delete pMesh;
}

IVertexBuffer *CShaderDeviceDX12::CreateVertexBuffer( ShaderBufferType_t type, VertexFormat_t fmt, int nVertexCount, const char * )
{
	return new CVertexBufferDX12( fmt, nVertexCount, IsDynamicBufferType( type ) );
}

void CShaderDeviceDX12::DestroyVertexBuffer( IVertexBuffer *pBuffer )
{
	CGeometryTransactionDX12 transaction;
	transaction.Begin();
	delete pBuffer;
}

IIndexBuffer *CShaderDeviceDX12::CreateIndexBuffer( ShaderBufferType_t type, MaterialIndexFormat_t fmt, int nIndexCount, const char * )
{
	return new CIndexBufferDX12( fmt, nIndexCount, IsDynamicBufferType( type ) );
}

void CShaderDeviceDX12::DestroyIndexBuffer( IIndexBuffer *pBuffer )
{
	CGeometryTransactionDX12 transaction;
	transaction.Begin();
	delete pBuffer;
}

//-----------------------------------------------------------------------------
// Purpose: Shared dynamic buffers, created on first use per stream/format and buffering mode
//-----------------------------------------------------------------------------
IVertexBuffer *CShaderDeviceDX12::GetDynamicVertexBuffer( int nStreamID, VertexFormat_t vertexFormat, bool bBuffered )
{
	if ( nStreamID < 0 || nStreamID >= 32 )
		return nullptr;
	CVertexBufferDX12 *&pBuffer = m_pDynamicVertices[nStreamID * 2 + ( bBuffered ? 1 : 0 )];
	if ( !pBuffer )
		pBuffer = new CVertexBufferDX12( vertexFormat, 65536, true );
	else if ( pBuffer->GetVertexFormat() != vertexFormat )
		pBuffer->BeginCastBuffer( vertexFormat );
	return pBuffer;
}

IIndexBuffer *CShaderDeviceDX12::GetDynamicIndexBuffer( MaterialIndexFormat_t fmt, bool bBuffered )
{
	if ( fmt != MATERIAL_INDEX_FORMAT_16BIT && fmt != MATERIAL_INDEX_FORMAT_32BIT )
		return nullptr;
	CIndexBufferDX12 *&pBuffer = m_pDynamicIndices[( fmt == MATERIAL_INDEX_FORMAT_32BIT ? 2 : 0 ) + ( bBuffered ? 1 : 0 )];
	if ( !pBuffer )
		pBuffer = new CIndexBufferDX12( fmt, 65536, true );
	return pBuffer;
}

// These callbacks tick a console front buffer during loading; Windows has no such path.
void CShaderDeviceDX12::EnableNonInteractiveMode( MaterialNonInteractiveMode_t, ShaderNonInteractiveInfo_t * ) {}

void CShaderDeviceDX12::RefreshFrontBufferNonInteractive() {}

//-----------------------------------------------------------------------------
// Purpose: Runs a host-queued device event on the recording owner
//-----------------------------------------------------------------------------
void CShaderDeviceDX12::HandleThreadEvent( uint32 threadEvent )
{
	if ( !IsRecordingOwner() )
	{
		Warning( "ShaderAPIDX12: queued device event executed on non-owner thread\n" );
		return;
	}
	switch ( threadEvent )
	{
	case SHADER_THREAD_RELEASE_RESOURCES:
	case SHADER_THREAD_OTHER_APP_START:
		ReleaseResources();
		break;
	case SHADER_THREAD_ACQUIRE_RESOURCES:
	case SHADER_THREAD_OTHER_APP_END:
		ReacquireResources();
		break;
	case SHADER_THREAD_EVICT_RESOURCES:
		if ( g_pShaderAPIDX12 )
			g_pShaderAPIDX12->EvictManagedResources();
		break;
	case SHADER_THREAD_RESET_RENDER_STATE:
		if ( g_pShaderAPIDX12 )
			g_pShaderAPIDX12->ResetRenderState();
		break;
	case SHADER_THREAD_DEVICE_LOST:
		FailDevice( "host device-lost event", m_pDevice ? m_pDevice->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED );
		break;
	default:
		Warning( "ShaderAPIDX12: unknown thread event %u\n", threadEvent );
		break;
	}
}

void CShaderDeviceDX12::GetWindowSize( int &nWidth, int &nHeight ) const
{
	RECT rect{};
	if ( m_pCurrentView )
		GetClientRect( m_pCurrentView->hwnd, &rect );
	nWidth = rect.right - rect.left;
	nHeight = rect.bottom - rect.top;
}

//-----------------------------------------------------------------------------
// Purpose: UTF-8 name of the output showing the current view (or of the adapter's first output)
//-----------------------------------------------------------------------------
char *CShaderDeviceDX12::GetDisplayDeviceName()
{
	Microsoft::WRL::ComPtr<IDXGIOutput> output;
	if ( m_pCurrentView && m_pCurrentView->swap )
		m_pCurrentView->swap->GetContainingOutput( &output );
	if ( !output && g_pShaderDeviceMgrDX12 )
	{
		const int nIndex = m_nAdapterIndex >= 0 ? m_nAdapterIndex : 0;
		if ( nIndex < g_pShaderDeviceMgrDX12->Adapters().Count() )
			g_pShaderDeviceMgrDX12->Adapters()[nIndex]->EnumOutputs( 0, &output );
	}
	DXGI_OUTPUT_DESC desc{};
	m_szDisplayDeviceName[0] = 0;
	if ( output && SUCCEEDED( output->GetDesc( &desc ) ) )
		WideCharToMultiByte( CP_UTF8, 0, desc.DeviceName, -1, m_szDisplayDeviceName, sizeof( m_szDisplayDeviceName ), nullptr, nullptr );
	return m_szDisplayDeviceName;
}

//-----------------------------------------------------------------------------
// Purpose: Releases the reference each adapter entry holds and empties the list
//-----------------------------------------------------------------------------
static void ReleaseAdapters( CUtlVector<IDXGIAdapter1 *> &adapters )
{
	for ( IDXGIAdapter1 *pAdapter : adapters )
		pAdapter->Release();
	adapters.RemoveAll();
}

CShaderDeviceMgrDX12::CShaderDeviceMgrDX12() = default;

CShaderDeviceMgrDX12::~CShaderDeviceMgrDX12()
{
	Shutdown();
}

// Pin the native lighting tier before any map load. mat_hdr_level is a registry-persisted video convar, so a value set
// once (console, command line, test cfg) is restored on every launch. The renderer implements integer HDR only:
// 3 would select Source's float HDR pipeline (wrong colour, no upscaler). Source still chooses LDR automatically
// when the map has no HDR lighting; this does not force HDR resources onto an LDR-only map or enable HDR display output.
static void EnforceNativeLightingTier( IConVar *variable, const char *, float )
{
	if ( !V_strcmp( variable->GetName(), "mat_hdr_level" ) )
	{
		ConVarRef hdrLevel( variable );
		if ( hdrLevel.GetInt() != 2 )
			hdrLevel.SetValue( 2 );
	}
	else if ( !V_strcmp( variable->GetName(), "mat_dxlevel" ) )
	{
		ConVarRef dxLevel( variable );
		if ( dxLevel.GetInt() != kSourceDXLevel )
			dxLevel.SetValue( kSourceDXLevel );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Resolves the host filesystem/shader utility and connects tier1/tier2
//-----------------------------------------------------------------------------
bool CShaderDeviceMgrDX12::Connect( CreateInterfaceFn factory )
{
	if ( !factory )
		return false;
	auto *filesystem = static_cast<IFileSystem *>( factory( FILESYSTEM_INTERFACE_VERSION, nullptr ) );
	auto *shaderUtil = static_cast<IShaderUtil *>( factory( SHADER_UTIL_INTERFACE_VERSION, nullptr ) );
	auto *materialHost = static_cast<materialsystem_mod::IMaterialSystemDX12Host *>(
	    factory( materialsystem_mod::kDX12HostVersion, nullptr ) );
	if ( !materialHost )
	{
		Warning( "ShaderAPIDX12: required owned material system interface %s is missing\n",
		    materialsystem_mod::kDX12HostVersion );
		return false;
	}
	if ( !filesystem || !shaderUtil )
	{
		Warning( "ShaderAPIDX12: required host filesystem/shader utility interface missing\n" );
		return false;
	}
	m_pfnHostFactory = factory;
	m_pFilesystem = filesystem;
	m_pShaderUtil = shaderUtil;
	m_pMaterialHost = materialHost;
	g_pShaderAPIDX12->SetMaterialHost( m_pMaterialHost );
	ConnectTier1Libraries( &factory, 1 );
	ConnectTier2Libraries( &factory, 1 );
	// Register renderer cvars and commands in the host console.
	if ( g_pCVar )
	{
		ConVar_Register( FCVAR_CHEAT );
		g_pCVar->InstallGlobalChangeCallback( EnforceNativeLightingTier );
		ConVarRef hdrLevel( "mat_hdr_level", true );
		if ( hdrLevel.IsValid() && hdrLevel.GetInt() != 2 )
			hdrLevel.SetValue( 2 );
		ConVarRef dxLevel( "mat_dxlevel", true );
		if ( dxLevel.IsValid() && dxLevel.GetInt() != kSourceDXLevel )
			dxLevel.SetValue( kSourceDXLevel );
	}
	MathLib_Init( 2.2f, 2.2f, 0.0f, 2 );
	m_DxSupport.Load( m_pFilesystem ); // Malformed profiles log and leave hardware-derived caps intact.
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Shuts down and disconnects the tier libraries connected in Connect
//-----------------------------------------------------------------------------
void CShaderDeviceMgrDX12::Disconnect()
{
	Shutdown();
	g_pShaderAPIDX12->SetMaterialHost( nullptr );
	m_DxSupport.Clear();
	if ( m_pfnHostFactory )
	{
		if ( g_pCVar )
		{
			g_pCVar->RemoveGlobalChangeCallback( EnforceNativeLightingTier );
			ConVar_Unregister();
		}
		DisconnectTier2Libraries();
		DisconnectTier1Libraries();
	}
	m_pFilesystem = nullptr;
	m_pShaderUtil = nullptr;
	m_pMaterialHost = nullptr;
	m_pfnHostFactory = nullptr;
}

void *CShaderDeviceMgrDX12::QueryInterface( const char *pszName )
{
	return pszName ? Sys_GetFactoryThis()( pszName, nullptr ) : nullptr;
}

//-----------------------------------------------------------------------------
// Purpose: Enumerates hardware adapters (plus WARP with -dx12warp), their caps and display modes
//-----------------------------------------------------------------------------
InitReturnVal_t CShaderDeviceMgrDX12::Init()
{
	ReleaseAdapters( m_pAdapters );
	m_AdapterInfo.RemoveAll();
	m_AdapterCaps.RemoveAll();
	m_AdapterModes.RemoveAll();
	// Before the first DXGI factory: PIX must hook DXGI/D3D12 creation.
	LoadPixGpuCapturerDX12();
	const bool bAllowWarp = CommandLine() && CommandLine()->CheckParm( "-dx12warp" );
	// CMaterialSystem::Init reads -forceallmips right after this Init returns; PBR IBL needs the full cubemap mip chain.
	if ( CommandLine() && !CommandLine()->CheckParm( "-forceallmips" ) )
		CommandLine()->AppendParm( "-forceallmips", nullptr );
	Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
	HRESULT hr = CreateDXGIFactory2( 0, IID_PPV_ARGS( &factory ) );
	if ( FAILED( hr ) )
	{
		Warning( "ShaderAPIDX12: adapter factory failed (0x%08x)\n", static_cast<unsigned>( hr ) );
		return INIT_FAILED;
	}
	for ( UINT i = 0;; ++i )
	{
		Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
		const HRESULT hrEnum = factory->EnumAdapters1( i, &adapter );
		if ( hrEnum == DXGI_ERROR_NOT_FOUND )
			break;
		if ( FAILED( hrEnum ) )
		{
			Warning( "ShaderAPIDX12: adapter enumeration failed (0x%08x)\n", static_cast<unsigned>( hrEnum ) );
			return INIT_FAILED;
		}
		DXGI_ADAPTER_DESC1 desc{};
		if ( FAILED( adapter->GetDesc1( &desc ) ) || ( desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ) )
			continue;
		m_pAdapters.AddToTail( adapter.Detach() );
		MaterialAdapterInfo_t info{};
		WideCharToMultiByte( CP_UTF8, 0, desc.Description, -1, info.m_pDriverName, sizeof( info.m_pDriverName ), nullptr, nullptr );
		info.m_VendorID = desc.VendorId;
		info.m_DeviceID = desc.DeviceId;
		info.m_SubSysID = desc.SubSysId;
		info.m_Revision = desc.Revision;
		DXSupportCapsDX12 caps{};
		caps.vendor = desc.VendorId;
		caps.device = desc.DeviceId;
		caps.memory = desc.DedicatedVideoMemory;
		info.m_nDXSupportLevel = kSourceDXLevel;
		info.m_nMaxDXSupportLevel = kSourceDXLevel;
		m_AdapterInfo.AddToTail( info );
		m_AdapterCaps.AddToTail( caps );
	}
	if ( bAllowWarp )
	{
		Microsoft::WRL::ComPtr<IDXGIAdapter> warpBase;
		if ( SUCCEEDED( factory->EnumWarpAdapter( IID_PPV_ARGS( &warpBase ) ) ) )
		{
			Microsoft::WRL::ComPtr<IDXGIAdapter1> warp;
			if ( SUCCEEDED( warpBase.As( &warp ) ) )
			{
				DXGI_ADAPTER_DESC1 desc{};
				if ( SUCCEEDED( warp->GetDesc1( &desc ) ) )
				{
					m_pAdapters.AddToTail( warp.Detach() );
					MaterialAdapterInfo_t info{};
					WideCharToMultiByte( CP_UTF8, 0, desc.Description, -1, info.m_pDriverName, sizeof( info.m_pDriverName ), nullptr, nullptr );
					info.m_VendorID = desc.VendorId;
					info.m_DeviceID = desc.DeviceId;
					info.m_SubSysID = desc.SubSysId;
					info.m_Revision = desc.Revision;
					DXSupportCapsDX12 caps{};
					caps.vendor = desc.VendorId;
					caps.device = desc.DeviceId;
					caps.memory = desc.DedicatedVideoMemory;
					info.m_nDXSupportLevel = kSourceDXLevel;
					info.m_nMaxDXSupportLevel = kSourceDXLevel;
					m_AdapterInfo.AddToTail( info );
					m_AdapterCaps.AddToTail( caps );
				}
			}
		}
	}
	m_AdapterModes.SetCount( m_pAdapters.Count() );
	for ( int nIndex = 0; nIndex < m_pAdapters.Count(); ++nIndex )
	{
		Microsoft::WRL::ComPtr<IDXGIOutput> output;
		for ( UINT nOutput = 0;; ++nOutput )
		{
			Microsoft::WRL::ComPtr<IDXGIOutput> candidate;
			if ( m_pAdapters[nIndex]->EnumOutputs( nOutput, &candidate ) == DXGI_ERROR_NOT_FOUND )
				break;
			if ( !candidate )
				continue;
			DXGI_OUTPUT_DESC desc{};
			if ( FAILED( candidate->GetDesc( &desc ) ) || !desc.AttachedToDesktop )
				continue;
			output = candidate;
			break;
		}
		if ( !output && FAILED( m_pAdapters[nIndex]->EnumOutputs( 0, &output ) ) )
		{
			DEVMODEW desktop{};
			desktop.dmSize = sizeof( desktop );
			ShaderDisplayMode_t mode;
			mode.m_Format = IMAGE_FORMAT_UNKNOWN;
			if ( EnumDisplaySettingsW( nullptr, ENUM_CURRENT_SETTINGS, &desktop ) )
			{
				mode.m_nWidth = desktop.dmPelsWidth;
				mode.m_nHeight = desktop.dmPelsHeight;
				mode.m_nRefreshRateNumerator = desktop.dmDisplayFrequency;
				mode.m_nRefreshRateDenominator = 1;
			}
			else
			{
				mode.m_nWidth = GetSystemMetrics( SM_CXSCREEN );
				mode.m_nHeight = GetSystemMetrics( SM_CYSCREEN );
				mode.m_nRefreshRateNumerator = mode.m_nRefreshRateDenominator = 0;
			}
			if ( mode.m_nWidth > 0 && mode.m_nHeight > 0 )
				m_AdapterModes[nIndex].AddToTail( mode );
			continue;
		}

		UINT nCount = 0;
		DXGI_FORMAT modeFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		HRESULT hrMode = output->GetDisplayModeList( modeFormat, 0, &nCount, nullptr );
		if ( FAILED( hrMode ) || nCount == 0 )
		{
			modeFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
			nCount = 0;
			hrMode = output->GetDisplayModeList( modeFormat, 0, &nCount, nullptr );
		}
		if ( FAILED( hrMode ) || nCount == 0 )
		{
			modeFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			nCount = 0;
			hrMode = output->GetDisplayModeList( modeFormat, 0, &nCount, nullptr );
		}
		if ( FAILED( hrMode ) || nCount == 0 )
			continue;

		CUtlVector<DXGI_MODE_DESC> modes;
		modes.SetCount( static_cast<int>( nCount ) );
		if ( FAILED( output->GetDisplayModeList( modeFormat, 0, &nCount, modes.Base() ) ) )
			continue;
		CUtlVector<ShaderDisplayMode_t> &dest = m_AdapterModes[nIndex];
		dest.EnsureCapacity( static_cast<int>( nCount ) );
		for ( UINT i = 0; i < nCount; ++i )
		{
			ShaderDisplayMode_t mode;
			mode.m_nWidth = modes[i].Width;
			mode.m_nHeight = modes[i].Height;
			mode.m_Format = IMAGE_FORMAT_UNKNOWN;
			mode.m_nRefreshRateNumerator = modes[i].RefreshRate.Numerator;
			mode.m_nRefreshRateDenominator = modes[i].RefreshRate.Denominator;
			if ( mode.m_nWidth > 0 && mode.m_nHeight > 0 )
				dest.AddToTail( mode );
		}
		if ( m_AdapterModes[nIndex].IsEmpty() )
		{
			DEVMODEW desktop{};
			desktop.dmSize = sizeof( desktop );
			ShaderDisplayMode_t mode;
			if ( EnumDisplaySettingsW( nullptr, ENUM_CURRENT_SETTINGS, &desktop ) )
			{
				mode.m_nWidth = desktop.dmPelsWidth;
				mode.m_nHeight = desktop.dmPelsHeight;
				mode.m_nRefreshRateNumerator = desktop.dmDisplayFrequency;
				mode.m_nRefreshRateDenominator = 1;
			}
			else
			{
				mode.m_nWidth = GetSystemMetrics( SM_CXSCREEN );
				mode.m_nHeight = GetSystemMetrics( SM_CYSCREEN );
				mode.m_nRefreshRateNumerator = 0;
				mode.m_nRefreshRateDenominator = 0;
			}
			mode.m_Format = IMAGE_FORMAT_UNKNOWN;
			if ( mode.m_nWidth > 0 && mode.m_nHeight > 0 )
				m_AdapterModes[nIndex].AddToTail( mode );
		}
	}
	if ( m_pAdapters.IsEmpty() )
		return INIT_FAILED;
#ifdef TRACY_ENABLE
	if ( !TracyIsStarted )
		tracy::StartupProfiler();
#endif
	return INIT_OK;
}

//-----------------------------------------------------------------------------
// Purpose: Releases the device and adapter lists; stops the profiler
//-----------------------------------------------------------------------------
void CShaderDeviceMgrDX12::Shutdown()
{
	// Final app-system/module shutdown, unlike SetMode's device-only reset.
	// Remove callbacks/detours while the sink and old recording resources still exist.
	m_Device.Highres().Shutdown();
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->ShutdownDeviceResources();
	m_Device.ShutdownDevice();
	ReleaseAdapters( m_pAdapters );
	m_AdapterInfo.RemoveAll();
	m_AdapterCaps.RemoveAll();
	m_AdapterModes.RemoveAll();
	m_nCurrentAdapter = -1;
#ifdef TRACY_ENABLE
	// Join profiler workers before FreeLibrary acquires the Windows loader lock.
	g_bTracyZonesActiveDX12 = 0;
	if ( TracyIsStarted )
		tracy::ShutdownProfiler();
#endif
	ShutdownRenderAllocStats();
}

//-----------------------------------------------------------------------------
// Adapter and display mode queries
//-----------------------------------------------------------------------------
void CShaderDeviceMgrDX12::GetAdapterInfo( int nAdapter, MaterialAdapterInfo_t &info ) const
{
	memset( &info, 0, sizeof( info ) );
	if ( nAdapter >= 0 && nAdapter < m_AdapterInfo.Count() )
		info = m_AdapterInfo[nAdapter];
}

bool CShaderDeviceMgrDX12::GetRecommendedConfigurationInfo( int nAdapter, int nDXLevel, KeyValues *pConfiguration )
{
	if ( nAdapter < 0 || nAdapter >= m_AdapterCaps.Count() || !pConfiguration )
		return false;
	return m_DxSupport.GetRecommendedConfigurationInfo( m_AdapterCaps[nAdapter], nDXLevel, pConfiguration );
}

int CShaderDeviceMgrDX12::GetModeCount( int nAdapter ) const
{
	const int nResolved = nAdapter >= 0 ? nAdapter : ( m_nCurrentAdapter >= 0 ? m_nCurrentAdapter : 0 );
	return nResolved < m_AdapterModes.Count() ? m_AdapterModes[nResolved].Count() : 0;
}

void CShaderDeviceMgrDX12::GetModeInfo( ShaderDisplayMode_t *pInfo, int nAdapter, int nMode ) const
{
	if ( !pInfo )
		return;
	*pInfo = ShaderDisplayMode_t();
	const int nResolved = nAdapter >= 0 ? nAdapter : ( m_nCurrentAdapter >= 0 ? m_nCurrentAdapter : 0 );
	if ( nMode >= 0 && nResolved < m_AdapterModes.Count() && nMode < m_AdapterModes[nResolved].Count() )
		*pInfo = m_AdapterModes[nResolved][nMode];
}

void CShaderDeviceMgrDX12::GetCurrentModeInfo( ShaderDisplayMode_t *pInfo, int nAdapter ) const
{
	if ( !pInfo )
		return;
	*pInfo = ShaderDisplayMode_t();
	if ( nAdapter < 0 || nAdapter >= m_pAdapters.Count() )
		return;
	Microsoft::WRL::ComPtr<IDXGIOutput> output;
	DXGI_OUTPUT_DESC desc{};
	if ( FAILED( m_pAdapters[nAdapter]->EnumOutputs( 0, &output ) ) || FAILED( output->GetDesc( &desc ) ) )
		return;
	DEVMODEW mode{};
	mode.dmSize = sizeof( mode );
	if ( !EnumDisplaySettingsW( desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode ) )
		return;
	pInfo->m_nWidth = mode.dmPelsWidth;
	pInfo->m_nHeight = mode.dmPelsHeight;
	pInfo->m_Format = IMAGE_FORMAT_UNKNOWN;
	pInfo->m_nRefreshRateNumerator = mode.dmDisplayFrequency;
	pInfo->m_nRefreshRateDenominator = 1;
}

bool CShaderDeviceMgrDX12::SetAdapter( int nAdapter, int )
{
	if ( nAdapter < 0 || nAdapter >= m_pAdapters.Count() )
		return false;
	m_nCurrentAdapter = nAdapter;
	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Creates the device on nAdapter and initializes the shader API's device resources
//-----------------------------------------------------------------------------
CreateInterfaceFn CShaderDeviceMgrDX12::SetMode( void *hWnd, int nAdapter, const ShaderDeviceInfo_t &mode )
{
	if ( !SetAdapter( nAdapter, 0 ) )
		return nullptr;
	DXSupportCapsDX12 caps = m_AdapterCaps[nAdapter];
	ShaderDeviceInfo_t nativeMode = mode;
	nativeMode.m_nDXLevel = kSourceDXLevel;
	if ( g_pShaderAPIDX12 )
		g_pShaderAPIDX12->ShutdownDeviceResources();
	if ( !m_Device.Initialize( hWnd, nAdapter, nativeMode, m_pAdapters[nAdapter] ) )
		return nullptr;
	m_DxSupport.ReadHardwareCaps( caps, kSourceDXLevel );
	MaterialAdapterInfo_t info{};
	GetAdapterInfo( nAdapter, info );
	if ( g_pHardwareConfigDX12 )
	{
		g_pHardwareConfigDX12->SetAdapter( info, caps.memory, mode.m_nAASamples > 1 );
		g_pHardwareConfigDX12->SetSupportCaps( caps.fastClipping, caps.centroidHack );
	}
	if ( !g_pShaderAPIDX12 || !g_pShaderAPIDX12->InitializeDeviceResources( &m_Device ) )
	{
		if ( g_pShaderAPIDX12 )
			g_pShaderAPIDX12->ShutdownDeviceResources();
		m_Device.ShutdownDevice();
		return nullptr;
	}
	m_Device.Highres().Initialize( &m_Device, g_pShaderAPIDX12 );
	Msg( "ShaderAPIDX12: native D3D12 initialized on %s, %dx%d, material DX level %d, %u samples\n", info.m_pDriverName, m_Device.SceneWidth(), m_Device.SceneHeight(), kSourceDXLevel, m_Device.SceneSampleCount() );
	return Sys_GetFactoryThis();
}

//-----------------------------------------------------------------------------
// Purpose: Mode-change listeners (unique, non-null)
//-----------------------------------------------------------------------------
void CShaderDeviceMgrDX12::AddModeChangeCallback( ShaderModeChangeCallbackFunc_t func )
{
	if ( func && m_Callbacks.Find( func ) == m_Callbacks.InvalidIndex() )
		m_Callbacks.AddToTail( func );
}

void CShaderDeviceMgrDX12::RemoveModeChangeCallback( ShaderModeChangeCallbackFunc_t func )
{
	m_Callbacks.FindAndRemove( func );
}

void CShaderDeviceMgrDX12::NotifyModeChange()
{
	for ( int i = 0; i < m_Callbacks.Count(); ++i )
		m_Callbacks[i]();
}

} // namespace shaderapidx12
