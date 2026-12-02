// Typed producer-to-owner FIFO and render-data lifetime rules; independent of GPU fence retirement.
#pragma once

#include "mod_abi.h"
#include "tier1/callqueue.h"

namespace materialsystem_mod
{
inline constexpr size_t kPacketAlignment = 16;
inline constexpr size_t kRenderDataAlignment = 32;

// A span belongs to one frame slot. Its storage never moves, including across prefix drains. A span over
// existing render data instead retains a pin until the packet has run. No caller stack pointers are spans.
struct FrameSpan
{
	const void *data;
	size_t size;
};

using MeshBuildId = uint64; // Zero denotes no build. Never reuse an ID while replay can address it.

enum class PacketTag : uint16
{
	BeginFrame, EndFrame, Present, BeginRender, EndRender, Flush, Invoke,
	BindMaterial, MaterialVarDelta, MaterialFlags, MaterialModulation, BindTexture, BindLightmapPage,
	UpdateLightmap, BeginLightmapUpdates, EndLightmapUpdates, TextureUpload,
	PushTargets, PopTargets, SetTarget, Viewport, DepthRange, CopyTargetToTexture, CopyTextureToTarget,
	Clear, ClearStencilRect, ClearColor, FrameBufferCopy, FullScreenDepthValid,
	MatrixMode, PushMatrix, PopMatrix, LoadMatrix, MultMatrix, MultMatrixLocal, LoadIdentity, LoadBoneMatrix,
	CullMode, ClipMode, ClipHeight, PushClipPlane, PopClipPlane, EnableClipping, ClipTransformEnable, ClipTransform,
	FogMode, FogStart, FogEnd, FogZ, FogColor, FogMaxDensity, FogRadial,
	AmbientLight, AmbientCube, LocalLight, LightingOrigin, BoneWeights, FlashlightMode, FlashlightState,
	StencilEnable, StencilFail, StencilZFail, StencilPass, StencilCompare, StencilRef, StencilTestMask,
	StencilWriteMask, FullScreenStencil, DepthOverride, AlphaOverride, ColorOverride, Scissor, DepthBias,
	ResetToneMapping, GoalToneMapping, ToneMappingEnable, ToneMappingScale, FloatParam, IntParam, VectorParam,
	BeginQuery, EndQuery, ResetQuery, BeginMarker, EndMarker, SetMarker,
	MeshUnlock, DrawMesh, DrawMeshList, SetMeshPrimitive, SetFlexMesh, SetColorMesh,
	BindVertexBuffer, BindIndexBuffer, DrawBuffers, BeginBatch, BindBatch, DrawBatch, EndBatch,
	ColorCorrectionEnable, ColorCorrectionWeight, ResetColorCorrectionWeights, ColorCorrectionResettable,
	ColorCorrectionUpload, PacifierTexture, TempFullscreenBuffer,
	DisableLocalLights, NonInteractiveMode, RefreshNonInteractive, SyncToken,
	ClearSelectionNames, LoadSelectionName, PushSelectionName, PopSelectionName,
	FlexWeights, PushDeformation, PopDeformation, MeshMarkDrawn, Print,
	DispatchCompute, BeginSceneView, EndSceneView, ForwardInputs, PostSceneOutput,
	PollQuery,
	ProjectedLights,
	BeginSceneContacts,
	EndSceneContacts,
	EndSceneViewModelContacts,
	DrawSceneBounce,
	SceneSSR, BeginSceneVolumetrics, DrawSceneVolumetrics,
	BeginSceneWaterSSR, EndSceneWaterSSR,
	DispatchMaterial, PassState, DepthFuncOverride, DepthAttachment, ClearDepthRect, SceneTexture, SceneBuffer,
	ExternalCommand, SceneConstants, NativeStencilOverride,
	GeometryReplay, GeometryReplayObject, FrameMotion,
};

struct alignas( kPacketAlignment ) PacketHeader
{
	PacketTag tag;
	uint32 size; // Entire padded packet, including this header. Large data lives in stable spans.
};

namespace packet
{
// Scalar tags of the same shape share these payloads. Span is for copied arrays, strings and image bytes.
struct Bool { bool value; };
struct Int { int value; };
struct Float { float value; };
struct Vector { float value[3]; };
struct Matrix { float value[16]; };
struct Rect { int x, y, w, h; };
struct Color { uint8 rgba[4]; };
struct IndexedInt { int index, value; };
struct IndexedFloat { int index; float value; };
struct IndexedVector { int index; float value[3]; };
struct IndexedMatrix { int index; Matrix matrix; };
struct Range { float min, max;
};

struct SceneContacts
{
	bool viewModel, reuseDepth;
};
struct Override { bool enabled, value; };
struct Query { OcclusionQueryObjectHandle_t handle; };
// SDK enqueues an already-owned reference. Invoke and Release exactly once at its ordered position;
// cancellation before submission releases without invoking.
struct Invoke { CFunctor *functor; };
struct Bind { IMaterial *material; }; // Proxies ran on the producer; never capture the opaque game proxy pointer.
struct MaterialVarDelta
{
	IMaterial *material;
	int paramIndex;
	MaterialVarType_t type;
	uint8 components;
	union
	{
		int integer;
		float floats[4];
		FrameSpan bytes;
		ITexture *texture;
		IMaterial *materialValue;
		struct { IMaterialVar::FourCC type; void *value; } fourCC;
	};
};
struct MaterialFlags { IMaterial *material; uint32 mask, values; };
struct MaterialModulation { IMaterial *material; float rgba[4]; uint8 channels; };
struct Texture { ITexture *texture; int index; };
struct Targets { ITexture *color, *depth; Rect viewport; bool explicitViewport; };
struct CopyTarget
{
	ITexture *texture;
	int index;
	Rect source, destination;
	bool hasSource, hasDestination;
};
struct Clear { bool color, alpha, depth, stencil, obeyStencil; };
struct Light { int index; FrameSpan description; };
struct Flashlight { FrameSpan state; Matrix worldToTexture; ITexture *depthTexture; };
struct LightmapUpdate { int page, width, height, x, y; FrameSpan planes[4]; };
struct TextureUpload { ITexture *texture; Rect region; ImageFormat format; int stride; const void *bytes; };
struct MeshRef { IMesh *mesh; MeshBuildId build; }; // Real device mesh or logical build, not a replay-time guess.
struct MeshUnlock
{
	MeshBuildId build;
	VertexFormat_t format;
	MaterialPrimitiveType_t primitive;
	MaterialIndexFormat_t indexFormat;
	IMesh *vertexOverride, *indexOverride;
	int vertexCount, indexCount, firstVertex, firstIndex, vertexStride;
	FrameSpan vertices, indices;
};
struct MeshDraw { MeshRef mesh; int firstIndex, indexCount; };
struct MeshDrawList { MeshRef mesh; FrameSpan lists; }; // Byte span of CPrimList.
struct MeshPrimitive { MeshRef mesh; MaterialPrimitiveType_t primitive; };
struct MeshAttachment { MeshRef mesh, stream; int byteOffset; };
struct VertexBinding
{
	IVertexBuffer *buffer;
	MeshBuildId build;
	VertexFormat_t format;
	int stream, byteOffset, firstVertex, vertexCount, repetitions;
};
struct IndexBinding { IIndexBuffer *buffer; MeshBuildId build; int byteOffset; };
struct BufferDraw { MaterialPrimitiveType_t primitive; int firstIndex, indexCount; };
struct BatchBind { MeshRef mesh; IMaterial *material; };
struct LookupWeight { ColorCorrectionHandle_t handle; float weight; };
struct LookupResettable { ColorCorrectionHandle_t handle; bool resettable; };
struct LookupUpload { ColorCorrectionHandle_t handle; FrameSpan colors; };
struct DispatchCompute
{
	IComputeShader *shader;
	GroupCount groups;
	uint32 srvCount, uavCount, constantBytes;
	// ComputeView[srvCount], ComputeView[uavCount], then constantBytes bytes.
};
static_assert( sizeof( DispatchCompute ) % alignof( ComputeView ) == 0 );
struct DispatchMaterial { IMaterial *material; GroupCount groups; };
struct DepthFuncOverride { bool enable; ShaderDepthFunc_t func; };
struct DepthAttachment { ITexture *texture; DepthAccessDX12 access; };
struct ClearDepthRect { Rect_t rect; float depth; };
struct SceneTexture { CUtlStringToken name; ITexture *texture; TextureViewDX12 view; };
struct SceneBuffer { CUtlStringToken name; ComputeBufferView view; };
struct SceneConstants { CUtlStringToken name; uint32 size; }; // Followed by size bytes.
struct NativeStencilOverride { bool enabled; StencilStateDX12 state; };
struct ExternalCommand
{
	ExternalCommandFnDX12 callback;
	uint32 count, size;
	// ExternalTextureDX12[count], then size payload bytes.
};
} // namespace packet

// Producer owns the logical context mirror, append cursor and retained references. The consumer owns
// immediate state and a sealed prefix, and never mutates producer state. New frames inherit the producer
// end state. A prefix drain resumes the same mirror without invalidating open render scopes or mesh IDs.
struct CFrameSlot;
CFrameSlot &ProducerFrame();
void *AppendPacket( CFrameSlot &slot, PacketTag tag, size_t payloadSize );
FrameSpan CopyFrameBytes( CFrameSlot &slot, const void *data, size_t size, size_t alignment );
void *AllocateGeometry( CFrameSlot &slot, size_t size, size_t alignment );
void RetainPacketMaterial( CFrameSlot &slot, IMaterial *material );
void RetainPacketTexture( CFrameSlot &slot, ITexture *texture );
FrameSpan PinOrCopyFrameBytes( CFrameSlot &slot, const void *data, size_t size, size_t alignment );

// Lock grants one pin, Unlock removes it. Per-span pins accept interior pointers. The pointerless SDK
// AddRefRenderData/ReleaseRenderData pair pins the context's render-data storage, not a guessed pointer.
// Recycle only after consumption and last pin release; only the producer commits/grows backing storage.
void *LockFrameRenderData( size_t size );
void UnlockFrameRenderData( void *data );
bool IsFrameRenderData( const void *data );
void AddRefFrameRenderData( const void *data );
void ReleaseFrameRenderData( const void *data );
void AddRefContextRenderData( CMatRenderContext &context );
void ReleaseContextRenderData( CMatRenderContext &context );

// Package 1 applies policy at the boundary; package 7 owns context hand-off. Drain finishes the old job
// and producer prefix, and hands the device to the caller without discarding the producer mirror.
// This is not SDK ExecuteQueued, which doesn't promise a drain.
void BeginQueuedFrame( MaterialThreadMode_t mode, int serviceThread, float frameTime );
void SealQueuedFrame();
void DrainQueuedPrefix();
void FinishQueuedTransaction(); // Import immediate changes before restoring the producer TLS selection.
void ShutdownQueue();
IMatRenderContext *CreateQueuedContext(); // Returns an added reference to a new context.
bool IsRenderOwner();
void QueuePresent();
void QueueStaticDraw( IMesh *mesh, int firstIndex, int indexCount );
void QueueStaticDraw( IMesh *mesh, const CPrimList *lists, int count );
void QueueStaticFlexMesh( IMesh *mesh, IMesh *flex, int byteOffset );
void QueueStaticColorMesh( IMesh *mesh, IMesh *color, int byteOffset );
void QueueStaticPrimitive( IMesh *mesh, MaterialPrimitiveType_t primitive );
void QueueFlush();
// The texture package executes these tags directly on the immediate LUT bank, even on a main-thread prefix drain.
void ReplayColorCorrectionPacket( const PacketHeader &header );
void ReplayLightmapPacket( const PacketHeader &header );
void ReplayTextureUpload( const packet::TextureUpload &upload );
} // namespace materialsystem_mod
