// Logical context values shared by the immediate renderer and the queue's producer mirror.
#pragma once

#include "mod_core.h"
#include "mathlib/lightdesc.h"
#include "mathlib/vmatrix.h"
#include "mathlib/vector4d.h"
#include "shaderapi/IShaderDevice.h"

namespace materialsystem_mod
{
inline constexpr int kContextTargets = 8;
inline constexpr int kContextFrameCopies = 2;
inline constexpr int kContextLocalLights = 4;
inline constexpr int kContextRenderParams = 64; // Includes the DX12 renderparm extensions.
inline constexpr int kContextVertexStreams = 16;
inline constexpr int kContextMatrices = MATERIAL_MODEL_MAX + 1;
static_assert( kContextMatrices <= 64 );

struct ContextTargets
{
	ITexture *m_Color[kContextTargets]{};
	ITexture *m_Depth = nullptr;
	Rect_t m_Viewport{ 0, 0, -1, -1 }; // Negative extent means the entire primary target.
};

struct ContextStencil
{
	StencilOperation_t m_Fail = STENCILOPERATION_KEEP;
	StencilOperation_t m_DepthFail = STENCILOPERATION_KEEP;
	StencilOperation_t m_Pass = STENCILOPERATION_KEEP;
	StencilComparisonFunction_t m_Compare = STENCILCOMPARISONFUNCTION_ALWAYS;
	int m_Reference = 0;
	uint32 m_TestMask = 0xff, m_WriteMask = 0xff;
	bool m_Enabled = false;
};

struct ContextOverride
{
	bool m_Enabled = false, m_Value = true;
};

// Each recording owner has its own copy. Pointer values are borrowed; ownership of bound
// resources, render-data pins, and pending packet references is outside this value type.
struct ContextState
{
	ContextState();
	VMatrix &ChangeMatrix( int mode );
	void UpdateView();
	void UpdateViewProjection();

	ContextTargets m_Targets;
	CCopyableUtlVectorFixedGrowable<ContextTargets, 8> m_TargetStack;
	float m_MinDepth = 0.0f, m_MaxDepth = 1.0f;
	RenderPassStateDX12 m_Pass;

	VMatrix m_Matrices[kContextMatrices];
	CCopyableUtlVectorFixedGrowable<VMatrix, 4> m_MatrixStacks[kContextMatrices];
	MaterialMatrixMode_t m_MatrixMode = MATERIAL_MODEL;
	uint64 m_DirtyMatrices = 0, m_UsedMatrices = 0, m_BoneMatrices = 0;
	VMatrix m_ViewProjection;
	Vector m_CameraPosition{ 0, 0, 0 }, m_CameraForward{ 0, 0, 1 };
	Vector m_CameraRight{ 1, 0, 0 }, m_CameraUp{ 0, 1, 0 };
	bool m_ViewDirty = true, m_ViewProjectionDirty = true;

	IMaterial *m_Material = nullptr;
	void *m_Proxy = nullptr;
	ITexture *m_Cubemap = nullptr, *m_UserLightmap = nullptr;
	int m_LightmapPage = MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE;
	ITexture *m_FrameCopies[kContextFrameCopies]{};
	bool m_FullFrameDepthValid = false;

	Vector m_Ambient{ 0, 0, 0 }, m_LightingOrigin{ 0, 0, 0 };
	Vector4D m_AmbientCube[6];
	LightDesc_t m_Lights[kContextLocalLights];
	int m_BoneCount = 0;
	bool m_FlashlightEnabled = false;
	FlashlightState_t m_Flashlight;
	VMatrix m_WorldToFlashlight;
	ITexture *m_FlashlightDepth = nullptr;

	MaterialFogMode_t m_FogMode = MATERIAL_FOG_NONE;
	float m_FogStart = 0.0f, m_FogEnd = 1.0f, m_FogZ = 0.0f, m_FogDensity = 1.0f;
	unsigned char m_FogColor[3]{};
	bool m_FogRadial = false;

	MaterialCullMode_t m_Cull = MATERIAL_CULLMODE_CCW;
	MaterialHeightClipMode_t m_HeightClip = MATERIAL_HEIGHTCLIPMODE_DISABLE;
	float m_ClipHeight = 0.0f;
	bool m_Clipping = true, m_ClipTransformOverride = false;
	VMatrix m_ClipTransform;
	CCopyableUtlVectorFixedGrowable<Vector4D, 8> m_ClipPlanes;
	ContextStencil m_Stencil;
	ContextOverride m_OverrideDepth, m_OverrideColor, m_OverrideAlpha;
	Rect_t m_Scissor{}; // x/y/width/height, not right/bottom.
	bool m_ScissorEnabled = false;
	float m_SlopeDepthBias = 0.0f, m_DepthBias = 0.0f;
	unsigned char m_ClearColor[4]{ 0, 0, 0, 255 };

	float m_FloatParams[kContextRenderParams]{};
	int m_IntParams[kContextRenderParams]{};
	Vector m_VectorParams[kContextRenderParams];
	float m_FrameTime = 0.0f, m_ToneCurrent = 1.0f, m_ToneGoal = 1.0f;
	Vector m_ToneScale{ 1, 1, 1 };
	bool m_ColorCorrectionEnabled = false;

	ITexture *m_Pacifier = nullptr;
	ITexture *m_NonInteractiveTargets[MATERIAL_NON_INTERACTIVE_MODE_COUNT]{};
	Vector m_PacifierRect{ 0, 0, 0 };
	MaterialNonInteractiveMode_t m_NonInteractiveMode = MATERIAL_NON_INTERACTIVE_MODE_NONE;

	IVertexBuffer *m_VertexBuffers[kContextVertexStreams]{};
	IIndexBuffer *m_IndexBuffer = nullptr;
	IMesh *m_BatchIndices = nullptr, *m_BatchMesh = nullptr;
	int m_RenderDepth = 0;
};

struct ContextAccess
{
	static ContextState &Logical( CMatRenderContext &context );
	static void BindResolved( CMatRenderContext &context, IMaterial *material, void *proxyData );
	static void DispatchResolved( IMaterial *material, GroupCount groups );
	static bool ResolveTextureView( ITexture *texture, const TextureViewDX12 &view, bool writable,
		shaderapidx12::ResolvedComputeViewDX12 &out );
	static ITexture *GetSceneTexture( CUtlStringToken name, TextureViewDX12 &view );
	static ComputeBufferView GetSceneBuffer( CUtlStringToken name );
	static ConstantBytes GetSceneConstants( CUtlStringToken name );
	static void PublishSceneView( CMatRenderContext &context, int width, int height );
	static bool ValidDispatch( IComputeShader *shader, const ComputeBindings &bindings, ConstantBytes constants );
	static int CachedOcclusionQueryResult( OcclusionQueryObjectHandle_t query );
};

// Only read the backend's pure layout queries. These helpers never take recording ownership.
int DynamicMeshSkinWeights( int boneCount );
VertexFormat_t DynamicMeshFormat( IMaterial *material, VertexFormat_t requested, int skinWeights,
                                   const IMesh *vertexOverride );
int VertexStride( VertexFormat_t format );
int IndexStride( MaterialIndexFormat_t format );
bool DescribeVertices( VertexFormat_t format, void *bytes, int firstVertex, VertexDesc_t &desc );
void DescribeIndices( MaterialIndexFormat_t format, void *bytes, int firstIndex, IndexDesc_t &desc );
unsigned char *LockedVertexBytes( const VertexDesc_t &desc );
void CopyLockedIndices( const IndexDesc_t &destination, const void *source, MaterialIndexFormat_t format,
                        int count, int vertexDelta );
} // namespace materialsystem_mod
