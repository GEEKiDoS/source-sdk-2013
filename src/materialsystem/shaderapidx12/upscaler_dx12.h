//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: D3D12 SDK lifecycle and native evaluation for the client upscaler.
//          Feature handles live on the recording owner and survive queued external commands.
//
//=============================================================================//
#ifndef UPSCALER_DX12_H
#define UPSCALER_DX12_H
#pragma once

#include "tier0/platform.h"
#include "tier0/threadtools.h"
#include "tier1/utlstring.h"
#include "shaderapi/upscaler_provider_dx12.h"
#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

struct MaterialAdapterInfo_t;

namespace shaderapidx12
{
constexpr uint32_t kNrMaxLayersDX12 = 8;
constexpr uint32_t kNrMinWidth = 320, kNrMinHeight = 180;

enum class UpscalerKindDX12 : uint8_t
{
	None = 0,
	DLSS = 1,
	FSR = 2,
	XeSS = 3,
	SmaaT2x = 4,
	Taau = 5,
	RayReconstruction = 6
};
const char *UpscalerKindNameDX12( UpscalerKindDX12 kind );

// `width`/`height` is the output (scene) size, `renderWidth`/`renderHeight` the input viewport at (0, 0) of the
// scene-sized colour, depth and motion-vector textures; equal sizes are native AA. A different render size is a
// different feature.
struct UpscalerFeatureDescDX12
{
	UpscalerKindDX12 kind = UpscalerKindDX12::None;
	uint32_t width = 0, height = 0;
	uint32_t renderWidth = 0, renderHeight = 0;
	bool depthInverted = false;

	bool Scaled() const { return renderWidth != width || renderHeight != height; }

	bool operator==( const UpscalerFeatureDescDX12 &o ) const
	{
		return kind == o.kind && width == o.width && height == o.height && renderWidth == o.renderWidth && renderHeight == o.renderHeight && depthInverted == o.depthInverted;
	}

	bool operator!=( const UpscalerFeatureDescDX12 &o ) const { return !( *this == o ); }
};

// DLSS-NR model tuning. The model reads these once, while each layer's feature is created; a change rebuilds the chain.
struct DlssNrTuningDX12
{
	uint32_t preset = 0, style = 0;
	float intensity = 1.f, localStructure = 1.f, localTone = 1.f, skinStructure = -1.f;
	bool autoMask = true, uiCorrection = true;

	bool operator==( const DlssNrTuningDX12 &o ) const
	{
		return preset == o.preset && style == o.style && intensity == o.intensity && localStructure == o.localStructure && localTone == o.localTone &&
		    skinStructure == o.skinStructure && autoMask == o.autoMask && uiCorrection == o.uiCorrection;
	}

	bool operator!=( const DlssNrTuningDX12 &o ) const { return !( *this == o ); }
};

class CUpscalerDX12
{
public:
	CUpscalerDX12();
	~CUpscalerDX12();
	CUpscalerDX12( const CUpscalerDX12 & ) = delete;
	CUpscalerDX12 &operator=( const CUpscalerDX12 & ) = delete;

	// Loads every installed provider module beside the renderer and logs vendor/device and runtime versions.
	bool Initialize( ID3D12Device *pDevice, const MaterialAdapterInfo_t &adapter, const wchar_t *pszModuleDir, bool bVerbose );

	bool Initialized() const { return m_pDevice != nullptr; }

	// Mode 1 auto, 2 DLSS/DLAA, 3 FSR, 4 XeSS, 5 native SMAA T2x, 6 lightweight TAAU, 7 DLSS-RR (falls back to 2).
	UpscalerKindDX12 Resolve( int nMode ) const;
	// Creates the provider context for `desc` when it differs from the current one. DLSS records its creation on a
	// private list executed on `pQueue` and waited for, so no recorded frame ever creates and evaluates together.
	// The caller destroys any previous feature through ReleaseFeature first.
	bool PrepareFeature( const UpscalerFeatureDescDX12 &desc, ID3D12CommandQueue *pQueue );

	const UpscalerFeatureDescDX12 &Feature() const { return m_Feature; }

	static void ReplayTemporal( ID3D12GraphicsCommandList *list, ID3D12Device *device,
	    ID3D12Resource *const *resources, uint32 count, const void *payload ) noexcept;
	static void ReplayNeural( ID3D12GraphicsCommandList *list, ID3D12Device *device,
	    ID3D12Resource *const *resources, uint32 count, const void *payload ) noexcept;

	uint32 TemporalError() const { return m_TemporalError(); }

	uint32 NeuralError() const { return m_NeuralError(); }

	// Destroys the current feature and the DLSS-NR chain. Only after SubmitAndWaitForGpu: no recorded callback may
	// still name them.
	void ReleaseFeature();
	// ReleaseFeature plus runtime shutdown and module unload; the same GPU-idle precondition applies.
	void Shutdown();

	// DLSS-NR: availability is decided at Initialize from the installed files; the snippet itself loads on first use.
	bool NrAvailable() const { return m_Nr.available; }

	// Reuses the lazy runtime initialization without creating a model feature.
	bool ProbeNrRuntime() { return InitNrSnippet(); }

	const CUtlString &NrReason() const { return m_Nr.reason; }

	bool NrReady( const DlssNrTuningDX12 &tuning, uint32_t layers, uint32_t width, uint32_t height ) const;
	uint32_t NrLayers() const;
	bool PrepareNr( const DlssNrTuningDX12 &tuning, uint32_t layers, uint32_t width, uint32_t height,
	    ID3D12CommandQueue *queue );
	void ReleaseNr();

private:
	enum class State : uint8_t
	{
		Disabled,
		Ready,
		Failed
	};
	struct XeSSApi;
	struct FfxApi;
	struct NgxApi;
	struct NrApi;
	struct NrChain;

	struct Provider
	{
		HMODULE module = nullptr;
		bool available = false;
		CUtlString version, reason;
		uint64_t versionId = 0; // FFX: the provider id returned by the version query
	};

	uint32_t Execute( ID3D12GraphicsCommandList *list, ID3D12Resource *const *resources,
	    const UpscalerProviderDX12::Temporal &params ) const noexcept;
	uint32_t EvaluateNr( ID3D12GraphicsCommandList *list, ID3D12Resource *const *resources,
	    const UpscalerProviderDX12::Neural &params ) const noexcept;
	bool LoadFfx( const wchar_t *pszDir );

	bool LoadXeSS( const wchar_t *pszDir );
	bool LoadNgx( const wchar_t *pszDir );
	void ProbeNr( const wchar_t *pszDir );
	bool InitNrSnippet();
	bool CreateXeSS( const UpscalerFeatureDescDX12 &desc );
	bool CreateFfx( const UpscalerFeatureDescDX12 &desc );
	bool CreateDlss( const UpscalerFeatureDescDX12 &desc, ID3D12CommandQueue *pQueue );
	// Private one-shot list for feature creation; EndImmediate executes it on `pQueue` and waits for completion.
	ID3D12GraphicsCommandList *BeginImmediate();
	bool EndImmediate( ID3D12CommandQueue *pQueue );

	ID3D12Device *m_pDevice = nullptr;
	bool m_bVerbose = false;
	unsigned m_nVendor = 0, m_nDeviceId = 0;
	wchar_t m_szDir[MAX_PATH] = {}; // renderer directory with a trailing separator
	Provider m_Dlss, m_Fsr, m_Xess, m_NgxCore, m_Nr;
	bool m_bRrAvailable = false;
	XeSSApi *m_pXessApi = nullptr;
	FfxApi *m_pFfxApi = nullptr;
	NgxApi *m_pNgxApi = nullptr;
	NrApi *m_pNrApi = nullptr;
	NrChain *m_pNrChain = nullptr;
	State m_State = State::Disabled;
	UpscalerFeatureDescDX12 m_Feature{};
	void *m_pXessContext = nullptr;
	void *m_pFfxContext = nullptr;
	void *m_pDlssHandle = nullptr;
	// Worker writes the latest evaluation error; recording owner reads it and reconfigures features after GPU idle.
	CInterlockedUInt m_TemporalError, m_NeuralError;
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_pImmediateAllocator;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_pImmediateList;
	Microsoft::WRL::ComPtr<ID3D12Fence> m_pImmediateFence;
	uint64_t m_nImmediateValue = 0;
};

} // namespace shaderapidx12

#endif // UPSCALER_DX12_H
