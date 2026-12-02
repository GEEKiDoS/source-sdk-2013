// Private recording-owner bridge from the mod material system to shaderapidx12.
#pragma once

#include "materialsystem/mod_impl/imatgpu_dx12.h"
#include "shaderapi/ishaderapi.h"
#include <d3d12.h>

struct FrameMotionDX12;
struct GeometryReplayDX12;

#define MATSYS_BACKEND_DX12_INTERFACE_VERSION "MatSysBackendDX12_007"

namespace shaderapidx12
{
// Borrowed lowering of a pinned backing generation. Neither these pointers nor descriptor handles belong in packets.
struct ResolvedComputeViewDX12
{
	ID3D12Resource *resource = nullptr;
	D3D12_RESOURCE_STATES *states = nullptr;
	D3D12_RESOURCE_STATES readState =
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	bool *sampledStateValid = nullptr;
	unsigned char *gpuAuthoritative = nullptr;
	UINT firstSubresource = 0, mipCount = 1, arrayCount = 1, arrayStride = 1;
	bool wholeResource = false;
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
};

struct ResolvedComputeBindingsDX12
{
	static constexpr uint32 kMaxSRVs = 16, kMaxUAVs = 8;
	const ResolvedComputeViewDX12 *srvs;
	const ResolvedComputeViewDX12 *uavs;
	uint32 srvCount;
	uint32 uavCount;
};

struct SceneComputeViewsDX12
{
	ResolvedComputeViewDX12 color, depth, stencil;
	ResolvedComputeViewDX12 normal, specular, albedo, environment, response, directSpecular, specularDistance;
	uint32 sampleCount, sampleQuality;
	int width, height;
};

// Private texture creation flags for explicit DX12 render targets.
constexpr int kTextureCreateSceneSamples = 1 << 16;
constexpr int kTextureCreateSRGBRenderTarget = 1 << 17;
constexpr int kTextureCreateClearAlphaZero = 1 << 18;
constexpr int kTextureCreateClearDepthZero = 1 << 19;
constexpr int kTextureCreateClearWhite = 1 << 20;

class IMatSysBackendDX12
{
public:
	// Physical size is already resolved by the material system. Flags are ordinary TEXTURE_CREATE_* flags.
	virtual ShaderAPITextureHandle_t CreateMaterialRenderTarget( int width, int height, ImageFormat format,
		int mipLevels, int flags, bool allowUAV, const char *name, const char *group ) = 0;
	virtual void SetGeometryReplay( const GeometryReplayDX12 &replay, StateSnapshot_t snapshot ) = 0;
	virtual void SetGeometryReplayObject( uint32 object ) = 0;
	virtual void PublishFrameMotion( ShaderAPITextureHandle_t vectors, const FrameMotionDX12 &motion ) = 0;

	// Scene views refer to the existing attachments on the recording owner.
	virtual SceneComputeViewsDX12 ResolveSceneComputeViews() = 0;

	// Sampling is mode-owned, stable on the producer until the queue drains for a mode change.
	virtual void GetSceneSampling( uint32 &samples, uint32 &quality ) const = 0;
	virtual bool ReserveMaterialComputeDispatch( uint32 uploadBytes ) = 0;
	virtual bool IsComputeSnapshot( StateSnapshot_t snapshot ) const = 0;
	virtual void DispatchMaterialPass( GroupCount groups ) = 0;
	virtual bool ResolveTextureView( ShaderAPITextureHandle_t handle, const TextureViewDX12 &view, bool writable,
		ResolvedComputeViewDX12 &out ) = 0;
	virtual void SetPassState( const RenderPassStateDX12 &state ) = 0;
	virtual void OverrideDepthFunc( bool enable, ShaderDepthFunc_t func ) = 0;
	virtual void SetDepthAttachment( ShaderAPITextureHandle_t depth, DepthAccessDX12 access ) = 0;
	virtual void ClearDepthRect( const Rect_t &rect, float depth ) = 0;
	virtual void RecordExternalCommand( ExternalCommandFnDX12 callback, const ExternalTextureDX12 *textures,
		uint32 count, const void *payload, uint32 size ) = 0;
	virtual void OverrideStencil( const StencilStateDX12 *state ) = 0;
	virtual void SceneInputsChanged() = 0;
};
} // namespace shaderapidx12
