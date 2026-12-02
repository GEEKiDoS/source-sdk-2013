// Private recording-owner bridge from the mod material system to shaderapidx12.
#pragma once

#include "materialsystem/mod_impl/imatgpu_dx12.h"
#include "shaderapi/ishaderapi.h"
#include "shaderapi/ishaderapidx12screenspace.h"
#include <d3d12.h>

struct BounceViewDX12;
struct ContactMasksDX12;
struct ContactViewDX12;
struct DX12ProjectedLightDesc;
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
	uint64 *bufferFence = nullptr; // buffers decay to COMMON between ExecuteCommandLists calls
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
	const ResolvedComputeViewDX12 *srvs;
	const ResolvedComputeViewDX12 *uavs;
	uint32 srvCount;
	uint32 uavCount;
};

struct SceneComputeViewsDX12
{
	ResolvedComputeViewDX12 color, depth, stencil, contactDepth;
	ResolvedComputeViewDX12 normal, specular, albedo, environment, response, directSpecular, specularDistance;
	uint32 sampleCount, sampleQuality;
	int width, height;
};

// Playback-time snapshots of the jittered bracket and actual scene attachments, never stored in packets.
struct SSRSceneViewDX12
{
	DX12ScreenSpaceViewConstants camera;
	DX12SSRSettings settings;
	Rect_t rect;
	uint64 frame;
	float fixtureMargin;
	ShaderAPITextureHandle_t motion;
	bool raw, debug;
};

struct VolumetricSceneViewDX12
{
	DX12ScreenSpaceViewConstants camera;
	uint64 frame;
	bool historyValid;
};

struct VolumetricTargetsDX12
{
	ShaderAPITextureHandle_t scatter, depth, historyRead, historyWrite;
};

// Private texture creation flags for explicit DX12 render targets.
constexpr int kTextureCreateSceneSamples = 1 << 16;
constexpr int kTextureCreateSRGBRenderTarget = 1 << 17;
constexpr int kTextureCreateClearAlphaZero = 1 << 18;

class IMatSysBackendDX12
{
public:
	// Physical size is already resolved by the material system. Flags are ordinary TEXTURE_CREATE_* flags.
	virtual ShaderAPITextureHandle_t CreateMaterialRenderTarget( int width, int height, ImageFormat format,
		int mipLevels, int flags, bool allowUAV, const char *name, const char *group ) = 0;
	virtual IComputeShader *LoadComputeShader( const char *name, int staticIndex, int dynamicIndex ) = 0;
	virtual IComputeBuffer *CreateComputeBuffer( uint64 byteSize, uint32 stride, bool allowUAV,
		const void *initialBytes ) = 0;
	virtual void SetGeometryReplay( const GeometryReplayDX12 &replay, StateSnapshot_t snapshot ) = 0;
	virtual void SetGeometryReplayObject( uint32 object ) = 0;
	virtual void PublishFrameMotion( ShaderAPITextureHandle_t vectors, const FrameMotionDX12 &motion ) = 0;

	// Resolve on the recording owner after preceding uploads. Scene views refer to the actual existing attachments.
	virtual bool ResolveComputeTexture( ShaderAPITextureHandle_t handle, uint32 firstMip, uint32 mipCount,
		bool srgb, bool writable, ResolvedComputeViewDX12 &out ) = 0;
	virtual SceneComputeViewsDX12 ResolveSceneComputeViews() = 0;
	virtual bool ResolveComputeBuffer( const ComputeBufferView &view, bool writable, ResolvedComputeViewDX12 &out ) = 0;

	// Reserve recorder bytes before each contiguous dispatch span; the barrier bound includes touched subresources.
	virtual void PrepareComputeRecorder( uint32 dispatchCount, uint32 barrierUpperBound ) = 0;
	virtual bool ExecuteDispatch( IComputeShader *shader, const ResolvedComputeBindingsDX12 &bindings,
		ConstantBytes constants, GroupCount groups ) = 0;

	// Sampling is mode-owned, stable on the producer until the queue drains for a mode change.
	virtual void GetSceneSampling( uint32 &samples, uint32 &quality ) const = 0;
	virtual bool ReserveMaterialComputeDispatch( uint32 uploadBytes ) = 0;
	virtual void SetAmbientOcclusionTerm( ShaderAPITextureHandle_t term, int width, int height,
		bool packed, bool viewModel ) = 0;
	virtual void SetPostSceneOutput( ShaderAPITextureHandle_t output ) = 0;
	virtual void SetSceneProjectedLights( const DX12ProjectedLightDesc *lights, const ShaderAPITextureHandle_t *cookies,
	    const ShaderAPITextureHandle_t *depths, uint32 count ) = 0;
	virtual void PrepareSceneContactDepth() = 0;
	virtual void BeginSceneContacts( bool viewModel, bool reuseDepth ) = 0;
	virtual bool FinishSceneContactDepth( ContactViewDX12 &view ) = 0;
	virtual void PublishSceneContacts( const ContactMasksDX12 &masks ) = 0;
	virtual void EndSceneViewModelContacts() = 0;
	virtual bool BeginSceneBounce( BounceViewDX12 &view ) = 0;
	virtual void ApplySceneBounce( bool viewModel, const ShaderAPITextureHandle_t *histories, uint32 count ) = 0;
	virtual bool SnapshotSSR( SSRSceneViewDX12 &view ) = 0;
	virtual bool CaptureSSRColor( ShaderAPITextureHandle_t scene, const Rect_t &rect ) = 0;
	virtual bool CompositeSSRColor( ShaderAPITextureHandle_t delta, const Rect_t &rect, bool debug ) = 0;
	virtual void PublishSSR( ShaderAPITextureHandle_t scene, int mips, ShaderAPITextureHandle_t depth,
		ShaderAPITextureHandle_t rawDelta, uint32 refinements ) = 0;
	virtual void BeginVolumeScope( const DX12VolumetricSettings &settings,
		const DX12ScreenSpaceViewConstants *historyCamera, uint64 historyFrame ) = 0;
	virtual bool SnapshotVolume( VolumetricSceneViewDX12 &view ) const = 0;
	virtual bool RecordVolume( const VolumetricTargetsDX12 &targets, const DX12ScreenSpaceViewConstants &historyCamera,
		bool historyValid ) = 0;
	virtual void EndVolumeScope() = 0;
	virtual void SetWaterSSR( bool drawing, ShaderAPITextureHandle_t color, ShaderAPITextureHandle_t depth,
		uint32 refinements ) = 0;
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
