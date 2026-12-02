// Versioned GPU extensions for the mod material system; the stock interfaces are unchanged.
#pragma once

#include "shaderapi/shaderpass_dx12.h"

#define MATERIALSYSTEM_DX12_INTERFACE_VERSION "MaterialSystemDX12_001"
#define MATRENDERCONTEXT_DX12_INTERFACE_VERSION "MatRenderContextDX12_007"

struct ProjectedLightDX12;

class IComputeShader : public IRefCounted
{
};

class IComputeBuffer : public IRefCounted
{
};

struct ComputeTextureView
{
	ITexture *texture;
	uint32 firstMip;
	uint32 mipCount; // SRV: zero means all remaining mips. UAV: exactly one.
	bool srgb;
	int frame;
};


struct ComputeView
{
	enum class Kind : uint8 { Null, Texture, Buffer };
	Kind kind;
	union
	{
		ComputeTextureView texture;
		ComputeBufferView buffer;
	};
};

struct ComputeBindings
{
	static constexpr uint32 kMaxSRVs = 16, kMaxUAVs = 8;
	const ComputeView *srvs;
	const ComputeView *uavs;
	uint32 srvCount;
	uint32 uavCount;
};

struct ConstantBytes
{
	static constexpr uint32 kMaxBytes = 512;
	const void *data;
	uint32 size;
};

struct GroupCount
{
	uint32 x, y, z;
};

struct SceneTargets
{
	ITexture *color, *depth, *stencil, *contactDepth;
	ITexture *normal, *specular, *albedo, *environment, *response, *directSpecular, *specularDistance;
	uint32 sampleCount, sampleQuality;
	int width, height;
};

struct RenderTargetDescDX12
{
	enum Flag : uint32
	{
		AllowUAV = 1,
		FullMipChain = 2,
		MatchSceneSamples = 4,
		SRGBWrite = 8,
		ClearAlphaZero = 16,
	};
	const char *name;
	int width, height;
	RenderTargetSizeMode_t sizeMode;
	ImageFormat format;
	MaterialRenderTargetDepth_t depthMode;
	uint32 textureFlags;
	uint32 renderTargetFlags;
	uint32 flags;
};

struct ForwardInputsDX12
{
	ITexture *ambientOcclusion;
	int width, height;
	bool packed, viewModel;
};

struct DX12VolumetricSettings;

class IMatRenderContextDX12
{
public:
	// Entries and constants may live on the caller's stack. Groups count thread groups, not pixels.
	virtual void Dispatch( IComputeShader *shader, const ComputeBindings &bindings, ConstantBytes constants,
		GroupCount groups ) = 0;
	// Borrowed snapshot of this context's current view, not the device's current attachments.
	virtual const SceneTargets &GetSceneTargets() const = 0;
	virtual void BeginSceneView() = 0;
	virtual void EndSceneView() = 0;
	virtual void SetForwardInputs( const ForwardInputsDX12 &inputs ) = 0;
	virtual void SetPostSceneOutput( ITexture *texture ) = 0;
	virtual void SetProjectedLights( const ProjectedLightDX12 *lights, uint32 count ) = 0;
	virtual void BeginSceneContacts( bool viewModel, bool reuseDepth ) = 0;
	virtual void EndSceneContacts() = 0;
	virtual void EndSceneViewModelContacts() = 0;
	virtual void DrawSceneBounce( bool viewModel ) = 0;
	virtual void DispatchSceneSSR() = 0;
	virtual void BeginSceneVolumetrics( const DX12VolumetricSettings &settings ) = 0;
	virtual void DrawSceneVolumetrics() = 0;
	virtual void BeginSceneWaterSSR( ITexture *opaqueColor ) = 0;
	virtual void EndSceneWaterSSR() = 0;

	// Like a material draw, captures the current material variables in queued mode.
	virtual void Dispatch( IMaterial *material, uint32 x, uint32 y, uint32 z ) = 0;
	virtual void SetPassState( const RenderPassStateDX12 &state ) = 0;
	virtual RenderPassStateDX12 GetPassState() const = 0;
	// Overrides the material depth comparison until disabled. Does not enable depth testing/writes.
	virtual void OverrideDepthFunc( bool enable, ShaderDepthFunc_t func = SHADER_DEPTHFUNC_EQUAL ) = 0;
	// Each atlas page is an ordinary MATERIAL_RT_DEPTH_ONLY ITexture. Null uses the stock attachment.
	// Access applies until reset, including when the attachment is inherited from the stock RT stack.
	virtual void SetDepthAttachment( ITexture *page, DepthAccessDX12 access = DepthAccessDX12::ReadWrite ) = 0;
	// Clears depth, not stencil, on the current DSV. The rectangle is in target texels, not viewport space.
	virtual void ClearDepthRect( const Rect_t &rect, float depth ) = 0;
	// Name tokens are case-insensitive. Null removes the entry. Bind at the ordered draw/dispatch position.
	virtual void SetSceneTexture( CUtlStringToken name, ITexture *texture ) = 0;
	virtual void SetSceneBuffer( CUtlStringToken name, const ComputeBufferView &view ) = 0;
	// Textures are retained and arrays/payload copied before return. The callback executes on native submission.
	virtual void ExternalCommand( ExternalCommandFnDX12 callback, const ExternalTextureDX12 *textures,
		uint32 textureCount, const void *payload, uint32 payloadSize ) = 0;
	virtual void SetSceneTextureView( CUtlStringToken name, ITexture *texture, const TextureViewDX12 &view ) = 0;
	// Published bytes match the reflected size of a pixel cbuffer in space6. Zero bytes unpublish it.
	virtual void SetSceneConstants( CUtlStringToken name, const void *data, uint32 size ) = 0;
	// Null restores ordinary material/context stencil state.
	virtual void OverrideStencil( const StencilStateDX12 *state ) = 0;
};

class IMaterialSystemDX12
{
public:
	// The returned extension is borrowed from the supplied context.
	virtual IMatRenderContextDX12 *QueryRenderContext( IMatRenderContext *context, const char *version ) = 0;
	virtual ITexture *CreateRenderTarget( const RenderTargetDescDX12 &desc ) = 0;
	virtual IComputeShader *LoadComputeShader( const char *logicalName, int staticIndex, int dynamicIndex ) = 0;
	// Stride zero means raw (four-byte elements). If supplied, initialBytes points to byteSize bytes.
	virtual IComputeBuffer *CreateComputeBuffer( uint64 byteSize, uint32 stride, bool allowUAV,
		const void *initialBytes ) = 0;
};
