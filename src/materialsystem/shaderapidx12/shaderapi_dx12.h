//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Native D3D12 implementation of IShaderAPI (dynamic state, textures, draws).
//
//=============================================================================//

#ifndef SHADERAPI_DX12_H
#define SHADERAPI_DX12_H
#pragma once

#include "materialsystem/shaderapidx12/native_cbuffer_dx12.h"
#include "materialsystem/shaderapidx12/native_engine_cbuffers_dx12.h"
#include "shaderapi/ishaderapi.h"
#include "shaderapi/ishaderapidx12.h"
#include "shaderapi/ishaderapidx12lighting.h"
#include "shaderapi/ishaderapidx12screenspace.h"
#include "materialsystem/shaderapidx12/matsys_backend_dx12.h"
#include "materialsystem/idebugtextureinfo.h"
#include "shaderapi/ishadershadow.h"
#include "mathlib/lightdesc.h"
#include "materialsystem/shaderapidx12/resources_dx12.h"
#include "materialsystem/shaderapidx12/shaderdevice_dx12.h"
#include "materialsystem/shaderapidx12/vertex_layout_dx12.h"
#include "materialsystem/shaderapidx12/textures_dx12.h"
#include "materialsystem/shaderapidx12/shader_vcs_dx12.h"
#include "materialsystem/shaderapidx12/fixed_function_dx12.h"
#include "materialsystem/shaderapidx12/motion_vectors_dx12.h"
#include "materialsystem/shaderapidx12/upscaler_dx12.h"
#include "materialsystem/shaderapidx12/mesh_dx12.h"
#include "materialsystem/shaderapidx12/pipeline_dx12.h"
#include "tier0/threadtools.h"
#include "tier1/utlhashtable.h"
#include "tier1/utlmap.h"
#include "tier1/utlstring.h"
#include "tier1/utlvector.h"
#include <d3d12shader.h>
#include <d3d12.h>
#include <climits>
#include <atomic>
#include <string>
#include <vector>

class IShaderUtil;
class ConVar;

namespace materialsystem_mod
{
class IMaterialSystemDX12Host;
}

namespace shaderapidx12
{
// Pointer-identity string from a process-lifetime intern pool (see InternShaderNameDX12).
struct InternedNameDX12
{
	const char *text = "";

	bool empty() const { return !*text; }

	const char *c_str() const { return text; }

	bool operator==( const InternedNameDX12 &other ) const { return text == other.text; }

	bool operator!=( const InternedNameDX12 &other ) const { return text != other.text; }
};

InternedNameDX12 InternShaderNameDX12( const char *pszName );

//-----------------------------------------------------------------------------
// Purpose: Dynamic shader state shared by the shader API (device, constants, matrices)
//-----------------------------------------------------------------------------
class CShaderDynamicDX12
{
public:
	void SetDevice( CShaderDeviceDX12 *pDevice ) { m_pDevice = pDevice; }

protected:
	CShaderDeviceDX12 *m_pDevice = nullptr;
	ShaderViewport_t m_Viewports[16]{};
	int m_nViewportCount = 0;
	float m_VsFloat[256][4]{};
	float m_PsFloat[224][4]{};
	std::shared_ptr<DrawModelRowsDX12> m_StagedRows, m_LegacyRows;
	int m_nStagedRowsLimit = 0; // limit of the last model-rows request (prop replay repeats it)
	uint32_t m_LegacyRowMask = 0;
	void MaterializeLegacyRows();
	int m_VsInt[16][4]{};
	int m_PsInt[16][4]{};
	bool m_VsBool[16]{};
	bool m_PsBool[16]{};
	uint64_t m_ConstantVersions[6] = { 1, 1, 1, 1, 1, 1 };

	// Material space-1 blocks written through the private pointer bridge (VS b2-b7, PS b1-b7); sticky like registers.
	struct NativeCBufferSlotDX12
	{
		CUtlVector<unsigned char> bytes;
		const dx12native::NativeCBufferLegacyMapDX12 *legacyMap = nullptr;
		uint64_t layoutHash = 0, version = 0;
		uint32_t byteSize = 0;
		uint64_t mirrorVersions[3]{};
		std::shared_ptr<DrawModelRowsDX12> rows;
		uint32_t rowsOffset = 0, rowsMask = 0;
		bool written = false;
	};

	NativeCBufferSlotDX12 m_NativeVSBlocks[6];
	NativeCBufferSlotDX12 m_NativePSBlocks[7];
	uint64_t m_nNativeVSVersion = 1, m_nNativePSVersion = 1;
	// Engine-owned space-1 blocks for native records, rebuilt only when their legacy inputs change.
	dx12native::DX12VSEngine m_NativeVSEngine{};
	uint64_t m_nBoneRowsVersion = 1;
	dx12native::DX12PSEngine m_NativePSEngine{};
	uint64_t m_NativeVSEngineInputs[5]{};
	uint64_t m_nNativeVSEngineVersion = 1, m_nNativePSEngineVersion = 1;
	uint64_t m_ExtensionVersions[4]{};
	ShaderVertexExtensionDX12 m_PreviousVertexExtension{};
	uint32_t m_nVertexExtensionClipMask = 0;
	ShaderPixelExtensionDX12 m_PreviousPixelExtension{};
	ShaderBumpExtensionDX12 m_PreviousBumpExtension{};
	bool m_bBumpExtensionDirty = true;
	Vector m_RenderingVectors[64]{};
	uint64_t m_nFixedVSVersion = 1, m_nFixedPSVersion = 1;
	float m_RenderingFloats[64]{};
	int m_RenderingInts[64]{};
	ShaderAPITextureHandle_t m_StandardTextures[TEXTURE_MAX_STD_TEXTURES]{};
	ShaderAPITextureHandle_t m_hInverseColorCorrection = INVALID_SHADERAPI_TEXTURE_HANDLE;
	uint64 m_nInverseCorrectionKey = 0;
	VMatrix m_Matrices[MATERIAL_MODEL_MAX + 1];
	MaterialMatrixMode_t m_MatrixMode = MATERIAL_MODEL;
	Vector m_Color{ 1, 1, 1 };
	float m_flColorAlpha = 1.0f;
	Vector m_CameraPosition{};
	Vector m_ToneScale{ 1, 1, 1 };
	FlashlightState_t m_Flashlight{};
	ITexture *m_pFlashlightDepthTexture = nullptr;
	VMatrix m_FlashlightMatrix{};
	MaterialFogMode_t m_FogMode = MATERIAL_FOG_NONE;
	unsigned char m_FogColor[3] = { 0, 0, 0 };
	int m_nVertexShaderIndex = -1, m_nPixelShaderIndex = 0;
	int m_nBoneCount = 0;
	// Number of model-matrix rows needed by the motion history block. This is
	// independent from the vertex weight-channel count.
	int m_nMotionBoneRows = 1;
	bool m_bEditorMode = false, m_bMorphing = false;
	CUtlVector<BoxDeformation_t> m_Deformations;
	CUtlVector<VMatrix> m_MatrixStacks[MATERIAL_MODEL_MAX + 1];
};

//-----------------------------------------------------------------------------
// Purpose: The DX12 shader API: IShaderAPI, IDebugTextureInfo and IShaderAPIDX12 on top of the native device
//-----------------------------------------------------------------------------
class CShaderAPIDX12 final : public CShaderDynamicDX12, public IShaderAPI, public IDebugTextureInfo,
	public IShaderAPIDX12, public IShaderAPIDX12Compute, public IShaderAPIDX12ScreenSpace, public IMatSysBackendDX12
{
public:
	CShaderAPIDX12();
	~CShaderAPIDX12();
	void ProcessPendingTextureDeletes();
	ShaderAPITextureHandle_t CreateMaterialRenderTarget( int width, int height, ImageFormat format, int mipLevels,
		int flags, bool allowUAV, const char *name, const char *group ) override;
	IComputeShader *LoadComputeShader( const char *name, int staticIndex, int dynamicIndex ) override;
	IComputeBuffer *CreateComputeBuffer( uint64 byteSize, uint32 stride, bool allowUAV, const void *initialBytes ) override;
	bool ResolveComputeTexture( ShaderAPITextureHandle_t handle, uint32 firstMip, uint32 mipCount, bool srgb,
		bool writable, ResolvedComputeViewDX12 &out ) override;
	SceneComputeViewsDX12 ResolveSceneComputeViews() override;
	bool ResolveComputeBuffer( const ComputeBufferView &view, bool writable, ResolvedComputeViewDX12 &out ) override;
	bool PrepareComputeDispatches( uint32 dispatchCount, uint32 uploadBytes ) override;
	void PrepareComputeRecorder( uint32 dispatchCount, uint32 barrierUpperBound ) override;
	bool ExecuteDispatch( IComputeShader *shader, const ResolvedComputeBindingsDX12 &bindings,
		ConstantBytes constants, GroupCount groups ) override;
	void SetViewports( int nCount, const ShaderViewport_t *pViewports ) override;
	int GetViewports( ShaderViewport_t *pViewports, int nMax ) const override;
	double CurrentTime() const override;
	void GetLightmapDimensions( int *w, int *h ) override;
	MaterialFogMode_t GetSceneFogMode() override;
	void GetSceneFogColor( unsigned char *rgb ) override;
	void MatrixMode( MaterialMatrixMode_t matrixMode ) override;
	void PushMatrix() override;
	void PopMatrix() override;
	void LoadMatrix( float *m ) override;
	void MultMatrix( float *m ) override;
	void MultMatrixLocal( float *m ) override;
	void GetMatrix( MaterialMatrixMode_t matrixMode, float *dst ) override;
	void LoadIdentity( void ) override;
	void LoadCameraToWorld( void ) override;
	void Ortho( double left, double right, double bottom, double top, double zNear, double zFar ) override;
	void PerspectiveX( double fovx, double aspect, double zNear, double zFar ) override;
	void PickMatrix( int x, int y, int width, int height ) override;
	void Rotate( float angle, float x, float y, float z ) override;
	void Translate( float x, float y, float z ) override;
	void Scale( float x, float y, float z ) override;
	void ScaleXY( float x, float y ) override;
	void Color3f( float r, float g, float b ) override;
	void Color3fv( float const *pColor ) override;
	void Color4f( float r, float g, float b, float a ) override;
	void Color4fv( float const *pColor ) override;
	void Color3ub( unsigned char r, unsigned char g, unsigned char b ) override;
	void Color3ubv( unsigned char const *pColor ) override;
	void Color4ub( unsigned char r, unsigned char g, unsigned char b, unsigned char a ) override;
	void Color4ubv( unsigned char const *pColor ) override;
	void SetVertexShaderConstant( int var, float const *pVec, int numConst = 1, bool bForce = false ) override;
	void SetPixelShaderConstant( int var, float const *pVec, int numConst = 1, bool bForce = false ) override;
	void SetDefaultState() override;
	void GetWorldSpaceCameraPosition( float *pPos ) const override;
	int GetCurrentNumBones( void ) const override;
	int GetCurrentLightCombo( void ) const override;
	MaterialFogMode_t GetCurrentFogType( void ) const override;
	void SetTextureTransformDimension( TextureStage_t textureStage, int dimension, bool projected ) override;
	void DisableTextureTransform( TextureStage_t textureStage ) override;
	void SetBumpEnvMatrix( TextureStage_t textureStage, float m00, float m01, float m10, float m11 ) override;
	void SetVertexShaderIndex( int vshIndex = -1 ) override;
	void SetPixelShaderIndex( int pshIndex = 0 ) override;
	void GetBackBufferDimensions( int &width, int &height ) const override;
	int GetMaxLights( void ) const override;
	const LightDesc_t &GetLight( int lightNum ) const override;
	void SetPixelShaderFogParams( int reg ) override;
	void SetVertexShaderStateAmbientLightCube() override;
	void SetPixelShaderStateAmbientLightCube( int pshReg, bool bForceToBlack = false ) override;
	void CommitPixelShaderLighting( int pshReg ) override;
	CMeshBuilder *GetVertexModifyBuilder() override;
	bool InFlashlightMode() const override;
	const FlashlightState_t &GetFlashlightState( VMatrix &worldToTexture ) const override;
	bool InEditorMode() const override;
	MorphFormat_t GetBoundMorphFormat() override;
	void BindStandardTexture( Sampler_t sampler, StandardTextureId_t id ) override;
	void BindInverseColorCorrection( Sampler_t sampler );
	ITexture *GetRenderTargetEx( int nRenderTargetID ) override;
	void SetToneMappingScaleLinear( const Vector &scale ) override;
	const Vector &GetToneMappingScaleLinear( void ) const override;
	float GetLightMapScaleFactor( void ) const override;
	void LoadBoneMatrix( int boneIndex, const float *m ) override;
	void PerspectiveOffCenterX( double fovx, double aspect, double zNear, double zFar, double bottom, double top, double left, double right ) override;
	void SetFloatRenderingParameter( int parm_number, float value ) override;
	void SetStencilEnable( bool onoff ) override;
	void SetStencilFailOperation( StencilOperation_t op ) override;
	void SetStencilZFailOperation( StencilOperation_t op ) override;
	void SetStencilPassOperation( StencilOperation_t op ) override;
	void SetStencilCompareFunction( StencilComparisonFunction_t cmpfn ) override;
	void SetStencilReferenceValue( int ref ) override;
	void SetStencilTestMask( uint32 msk ) override;
	void SetStencilWriteMask( uint32 msk ) override;
	void ClearStencilBufferRectangle( int xmin, int ymin, int xmax, int ymax, int value ) override;
	void GetDXLevelDefaults( uint &max_dxlevel, uint &recommended_dxlevel ) override;
	const FlashlightState_t &GetFlashlightStateEx( VMatrix &worldToTexture, ITexture **pFlashlightDepthTexture ) const override;
	float GetAmbientLightCubeLuminance() override;
	void GetDX9LightState( LightState_t *state ) const override;
	int GetPixelFogCombo() override;
	void BindStandardVertexTexture( VertexTextureSampler_t sampler, StandardTextureId_t id ) override;
	bool IsHWMorphingEnabled() const override;
	void GetStandardTextureDimensions( int *pWidth, int *pHeight, StandardTextureId_t id ) override;
	void SetBooleanVertexShaderConstant( int var, BOOL const *pVec, int numBools = 1, bool bForce = false ) override;
	void SetIntegerVertexShaderConstant( int var, int const *pVec, int numIntVecs = 1, bool bForce = false ) override;
	void SetBooleanPixelShaderConstant( int var, BOOL const *pVec, int numBools = 1, bool bForce = false ) override;
	void SetIntegerPixelShaderConstant( int var, int const *pVec, int numIntVecs = 1, bool bForce = false ) override;
	bool ShouldWriteDepthToDestAlpha( void ) const override;
	void PushDeformation( DeformationBase_t const *Deformation ) override;
	void PopDeformation() override;
	int GetNumActiveDeformations() const override;
	void ExecuteCommandBuffer( uint8 *pCmdBuffer ) override;
	void SetStandardTextureHandle( StandardTextureId_t nId, ShaderAPITextureHandle_t nHandle ) override;
	int GetPackedDeformationInformation( int nMaskOfUnderstoodDeformations, float *pConstantValuesOut, int nBufferSize, int nMaximumDeformations, int *pNumDefsOut ) const override;
	void MarkUnusedVertexFields( unsigned int nFlags, int nTexCoordCount, bool *pUnusedTexCoords ) override;
	void GetCurrentColorCorrection( ShaderColorCorrectionInfo_t *pInfo ) override;
	void SetPSNearAndFarZ( int pshReg ) override;
	void SetDepthFeatheringPixelShaderConstant( int iConstant, float fDepthBlendScale ) override;
	int GetPixelFogCombo1( bool bSupportsRadial ) override;
	void ClearBuffers( bool bClearColor, bool bClearDepth, bool bClearStencil, int renderTargetWidth, int renderTargetHeight ) override;
	void ClearColor3ub( unsigned char r, unsigned char g, unsigned char b ) override;
	void ClearColor4ub( unsigned char r, unsigned char g, unsigned char b, unsigned char a ) override;
	void BindVertexShader( VertexShaderHandle_t hVertexShader ) override;
	void BindGeometryShader( GeometryShaderHandle_t hGeometryShader ) override;
	void BindPixelShader( PixelShaderHandle_t hPixelShader ) override;
	void SetRasterState( const ShaderRasterState_t &state ) override;
	bool SetMode( void *hwnd, int nAdapter, const ShaderDeviceInfo_t &info ) override;
	void ChangeVideoMode( const ShaderDeviceInfo_t &info ) override;
	StateSnapshot_t TakeSnapshot() override;
	void TexMinFilter( ShaderTexFilterMode_t texFilterMode ) override;
	void TexMagFilter( ShaderTexFilterMode_t texFilterMode ) override;
	void TexWrap( ShaderTexCoordComponent_t coord, ShaderTexWrapMode_t wrapMode ) override;
	void CopyRenderTargetToTexture( ShaderAPITextureHandle_t textureHandle ) override;
	void Bind( IMaterial *pMaterial ) override;
	void FlushBufferedPrimitives() override;
	IMesh *GetDynamicMesh( IMaterial *pMaterial, int nHWSkinBoneCount, bool bBuffered = true, IMesh *pVertexOverride = 0, IMesh *pIndexOverride = 0 ) override;
	IMesh *GetDynamicMeshEx( IMaterial *pMaterial, VertexFormat_t vertexFormat, int nHWSkinBoneCount, bool bBuffered = true, IMesh *pVertexOverride = 0, IMesh *pIndexOverride = 0 ) override;
	bool IsTranslucent( StateSnapshot_t id ) const override;
	bool IsAlphaTested( StateSnapshot_t id ) const override;
	bool UsesVertexAndPixelShaders( StateSnapshot_t id ) const override;
	bool IsDepthWriteEnabled( StateSnapshot_t id ) const override;
	VertexFormat_t ComputeVertexFormat( int numSnapshots, StateSnapshot_t *pIds ) const override;
	VertexFormat_t ComputeVertexUsage( int numSnapshots, StateSnapshot_t *pIds ) const override;
	void BeginPass( StateSnapshot_t snapshot ) override;
	void RenderPass( int nPass, int nPassCount ) override;
	void SetNumBoneWeights( int numBones ) override;
	void SetLight( int lightNum, const LightDesc_t &desc ) override;
	void SetLightingOrigin( Vector vLightingOrigin ) override;
	void SetAmbientLight( float r, float g, float b ) override;
	void SetAmbientLightCube( Vector4D cube[6] ) override;
	void ShadeMode( ShaderShadeMode_t mode ) override;
	void CullMode( MaterialCullMode_t cullMode ) override;
	void ForceDepthFuncEquals( bool bEnable ) override;
	void OverrideDepthEnable( bool bEnable, bool bDepthEnable ) override;
	void SetHeightClipZ( float z ) override;
	void SetHeightClipMode( enum MaterialHeightClipMode_t heightClipMode ) override;
	void SetClipPlane( int index, const float *pPlane ) override;
	void EnableClipPlane( int index, bool bEnable ) override;
	void SetSkinningMatrices() override;
	ImageFormat GetNearestSupportedFormat( ImageFormat fmt, bool bFilteringRequired = true ) const override;
	ImageFormat GetNearestRenderTargetFormat( ImageFormat fmt ) const override;
	bool DoRenderTargetsNeedSeparateDepthBuffer() const override;
	ShaderAPITextureHandle_t CreateTexture( int width, int height, int depth, ImageFormat dstImageFormat, int numMipLevels, int numCopies, int flags, const char *pDebugName, const char *pTextureGroupName ) override;
	void DeleteTexture( ShaderAPITextureHandle_t textureHandle ) override;
	ShaderAPITextureHandle_t CreateDepthTexture( ImageFormat renderTargetFormat, int width, int height, const char *pDebugName, bool bTexture ) override;
	bool IsTexture( ShaderAPITextureHandle_t textureHandle ) override;
	bool IsTextureResident( ShaderAPITextureHandle_t textureHandle ) override;
	void ModifyTexture( ShaderAPITextureHandle_t textureHandle ) override;
	void TexImage2D( int level, int cubeFaceID, ImageFormat dstFormat, int zOffset, int width, int height, ImageFormat srcFormat, bool bSrcIsTiled, void *imageData ) override;
	void TexSubImage2D( int level, int cubeFaceID, int xOffset, int yOffset, int zOffset, int width, int height, ImageFormat srcFormat, int srcStride, bool bSrcIsTiled, void *imageData ) override;
	void TexImageFromVTF( IVTFTexture *pVTF, int iVTFFrame ) override;
	bool TexLock( int level, int cubeFaceID, int xOffset, int yOffset, int width, int height, CPixelWriter &writer ) override;
	void TexUnlock() override;
	void TexSetPriority( int priority ) override;
	void BindTexture( Sampler_t sampler, ShaderAPITextureHandle_t textureHandle ) override;
	void SetRenderTarget( ShaderAPITextureHandle_t colorTextureHandle = SHADER_RENDERTARGET_BACKBUFFER, ShaderAPITextureHandle_t depthTextureHandle = SHADER_RENDERTARGET_DEPTHBUFFER ) override;
	void ClearBuffersObeyStencil( bool bClearColor, bool bClearDepth ) override;
	void ReadPixels( int x, int y, int width, int height, unsigned char *data, ImageFormat dstFormat ) override;
	void ReadPixels( Rect_t *pSrcRect, Rect_t *pDstRect, unsigned char *data, ImageFormat dstFormat, int nDstStride ) override;
	void FlushHardware() override;
	void BeginFrame() override;
	void EndFrame() override;
	int SelectionMode( bool selectionMode ) override;
	void SelectionBuffer( unsigned int *pBuffer, int size ) override;
	void ClearSelectionNames() override;
	void LoadSelectionName( int name ) override;
	void PushSelectionName( int name ) override;
	void PopSelectionName() override;
	void ForceHardwareSync() override;
	void ClearSnapshots() override;
	void FogStart( float fStart ) override;
	void FogEnd( float fEnd ) override;
	void SetFogZ( float fogZ ) override;
	void SceneFogColor3ub( unsigned char r, unsigned char g, unsigned char b ) override;
	void SceneFogMode( MaterialFogMode_t fogMode ) override;
	bool CanDownloadTextures() const override;
	void ResetRenderState( bool bFullReset = true ) override;
	int GetCurrentDynamicVBSize( void ) override;
	void DestroyVertexBuffers( bool bExitingLevel = false ) override;
	void EvictManagedResources() override;
	void SetAnisotropicLevel( int nAnisotropyLevel ) override;
	void SyncToken( const char *pToken ) override;
	void SetStandardVertexShaderConstants( float fOverbright ) override;
	ShaderAPIOcclusionQuery_t CreateOcclusionQueryObject( void ) override;
	void DestroyOcclusionQueryObject( ShaderAPIOcclusionQuery_t ) override;
	void BeginOcclusionQueryDrawing( ShaderAPIOcclusionQuery_t ) override;
	void EndOcclusionQueryDrawing( ShaderAPIOcclusionQuery_t ) override;
	int OcclusionQuery_GetNumPixelsRendered( ShaderAPIOcclusionQuery_t hQuery, bool bFlush = false ) override;
	// Logical intervals survive Submit; every native interval is contained in one command list.
	void FinishOcclusionQueriesForSubmit();
	void ResumeOcclusionQueriesAfterSubmit();
	void StopOcclusionQueriesForShutdown();
	void SetFlashlightState( const FlashlightState_t &state, const VMatrix &worldToTexture ) override;
	void ClearVertexAndPixelShaderRefCounts() override;
	void PurgeUnusedVertexAndPixelShaders() override;
	void DXSupportLevelChanged() override;
	void EnableUserClipTransformOverride( bool bEnable ) override;
	void UserClipTransform( const VMatrix &worldToView ) override;
	MorphFormat_t ComputeMorphFormat( int numSnapshots, StateSnapshot_t *pIds ) const override;
	void SetRenderTargetEx( int nRenderTargetID, ShaderAPITextureHandle_t colorTextureHandle = SHADER_RENDERTARGET_BACKBUFFER, ShaderAPITextureHandle_t depthTextureHandle = SHADER_RENDERTARGET_DEPTHBUFFER ) override;
	void CopyRenderTargetToTextureEx( ShaderAPITextureHandle_t textureHandle, int nRenderTargetID, Rect_t *pSrcRect = NULL, Rect_t *pDstRect = NULL ) override;
	void CopyTextureToRenderTargetEx( int nRenderTargetID, ShaderAPITextureHandle_t textureHandle, Rect_t *pSrcRect = NULL, Rect_t *pDstRect = NULL ) override;
	void HandleDeviceLost() override;
	void EnableLinearColorSpaceFrameBuffer( bool bEnable ) override;
	void SetFullScreenTextureHandle( ShaderAPITextureHandle_t h ) override;
	void SetIntRenderingParameter( int parm_number, int value ) override;
	void SetVectorRenderingParameter( int parm_number, Vector const &value ) override;
	float GetFloatRenderingParameter( int parm_number ) const override;
	int GetIntRenderingParameter( int parm_number ) const override;
	Vector GetVectorRenderingParameter( int parm_number ) const override;
	void SetFastClipPlane( const float *pPlane ) override;
	void EnableFastClip( bool bEnable ) override;
	void GetMaxToRender( IMesh *pMesh, bool bMaxUntilFlush, int *pMaxVerts, int *pMaxIndices ) override;
	int GetMaxVerticesToRender( IMaterial *pMaterial ) override;
	int GetMaxIndicesToRender() override;
	void DisableAllLocalLights() override;
	int CompareSnapshots( StateSnapshot_t snapshot0, StateSnapshot_t snapshot1 ) override;
	IMesh *GetFlexMesh() override;
	void SetFlashlightStateEx( const FlashlightState_t &state, const VMatrix &worldToTexture, ITexture *pFlashlightDepthTexture ) override;
	bool SupportsMSAAMode( int nMSAAMode ) override;
	bool OwnGPUResources( bool bEnable ) override;
	void GetFogDistances( float *fStart, float *fEnd, float *fFogZ ) override;
	void BeginPIXEvent( unsigned long color, const char *szName ) override;
	void EndPIXEvent() override;
	void SetPIXMarker( unsigned long color, const char *szName ) override;
	void EnableAlphaToCoverage() override;
	void DisableAlphaToCoverage() override;
	void ComputeVertexDescription( unsigned char *pBuffer, VertexFormat_t vertexFormat, MeshDesc_t &desc ) const override;
	bool SupportsShadowDepthTextures( void ) override;
	void SetDisallowAccess( bool ) override;
	void EnableShaderShaderMutex( bool ) override;
	void ShaderLock() override;
	void ShaderUnlock() override;
	ImageFormat GetShadowDepthTextureFormat( void ) override;
	bool SupportsFetch4( void ) override;
	void SetShadowDepthBiasFactors( float fShadowSlopeScaleDepthBias, float fShadowDepthBias ) override;
	void BindVertexBuffer( int nStreamID, IVertexBuffer *pVertexBuffer, int nOffsetInBytes, int nFirstVertex, int nVertexCount, VertexFormat_t fmt, int nRepetitions = 1 ) override;
	void BindIndexBuffer( IIndexBuffer *pIndexBuffer, int nOffsetInBytes ) override;
	void Draw( MaterialPrimitiveType_t primitiveType, int nFirstIndex, int nIndexCount ) override;
	void PerformFullScreenStencilOperation( void ) override;
	void SetScissorRect( const int nLeft, const int nTop, const int nRight, const int nBottom, const bool bEnableScissor ) override;
	bool SupportsCSAAMode( int nNumSamples, int nQualityLevel ) override;
	void InvalidateDelayedShaderConstants( void ) override;
	void SetLinearToGammaConversionTextures( ShaderAPITextureHandle_t hSRGBWriteEnabledTexture, ShaderAPITextureHandle_t hIdentityTexture ) override;
	ImageFormat GetNullTextureFormat( void ) override;
	void BindVertexTexture( VertexTextureSampler_t nSampler, ShaderAPITextureHandle_t textureHandle ) override;
	void EnableHWMorphing( bool bEnable ) override;
	void SetFlexWeights( int nFirstWeight, int nCount, const MorphWeight_t *pWeights ) override;
	void FogMaxDensity( float flMaxDensity ) override;
	void CreateTextures( ShaderAPITextureHandle_t *pHandles, int count, int width, int height, int depth, ImageFormat dstImageFormat, int numMipLevels, int numCopies, int flags, const char *pDebugName, const char *pTextureGroupName ) override;
	void AcquireThreadOwnership() override;
	void ReleaseThreadOwnership() override;
	void EnableBuffer2FramesAhead( bool bEnable ) override;
	float GammaToLinear_HardwareSpecific( float fGamma ) const override;
	float LinearToGamma_HardwareSpecific( float fLinear ) const override;
	void PrintfVA( char *fmt, va_list vargs ) override;
	void Printf( PRINTF_FORMAT_STRING const char *fmt, ... ) override;
	float Knob( char *knobname, float *setvalue = NULL ) override;
	void OverrideAlphaWriteEnable( bool bEnable, bool bAlphaWriteEnable ) override;
	void OverrideColorWriteEnable( bool bOverrideEnable, bool bColorWriteEnable ) override;
	void ClearBuffersObeyStencilEx( bool bClearColor, bool bClearAlpha, bool bClearDepth ) override;
	void CopyRenderTargetToScratchTexture( ShaderAPITextureHandle_t srcRt, ShaderAPITextureHandle_t dstTex, Rect_t *pSrcRect = NULL, Rect_t *pDstRect = NULL ) override;
	void LockRect( void **pOutBits, int *pOutPitch, ShaderAPITextureHandle_t texHandle, int mipmap, int x, int y, int w, int h, bool bWrite, bool bRead ) override;
	void UnlockRect( ShaderAPITextureHandle_t texHandle, int mipmap ) override;
	void TexLodClamp( int finest ) override;
	void TexLodBias( float bias ) override;
	void CopyTextureToTexture( ShaderAPITextureHandle_t srcTex, ShaderAPITextureHandle_t dstTex ) override;
	int VertexFormatSize( VertexFormat_t vertexFormat ) const override;
	void SceneFogRadial( bool bRadial ) override;
	bool GetSceneFogRadial() override;

	void SetShaderUtil( IShaderUtil *pShaderUtil ) { m_pShaderUtil = pShaderUtil; }

	void SetMaterialHost( materialsystem_mod::IMaterialSystemDX12Host *host ) { m_pMaterialHost = host; }

	bool InitializeDeviceResources( CShaderDeviceDX12 *pDevice );
	void WarmLevelShaderCombos();
	void ReleaseLevelShaderPins() { m_LevelShaderFiles.Purge(); ++m_LevelPinEpoch; }
	bool ReserveTextureUpload( size_t bytes, uint64_t fence, ID3D12Resource **resource, size_t &offset, unsigned char **mapped )
	{
		return m_Pipeline.ReserveTextureUpload( bytes, fence, resource, offset, mapped );
	}
	void ShutdownDeviceResources();
	// Drops every prop prepass capture; called before a mesh, the snapshot table or the device goes away.
	void InvalidatePropPrepass();
	// Development-only shader_precache: any thread queues; the recording owner validates in BeginFrame.
	void QueueShaderPrecacheRequest( const char *pszName, int nStaticIndex, int nDynamicIndex );
	void ProcessShaderPrecacheRequests();
	void SetShaderPrecacheAccepting( bool bAccepting );
	void ApplyNativeCBufferWrite( const dx12native::NativeCBufferWriteDX12 &write, bool bPixel );

	struct PrecacheRequestDX12
	{
		CUtlString name;
		int staticIndex = -1, dynamicIndex = -1;
	};

	CThreadFastMutex m_PrecacheMutex;
	CUtlVector<PrecacheRequestDX12> m_PrecacheRequests;
	bool m_bPrecacheAccepting = false;
	// IDebugTextureInfo
	void EnableDebugTextureList( bool bEnable ) override;
	void EnableGetAllTextures( bool bEnable ) override;
	KeyValues *GetDebugTextureList() override;
	int GetTextureMemoryUsed( TextureMemoryType eTextureMemory ) override;
	bool IsDebugTextureListFresh( int numFramesAllowed = 1 ) override;
	bool SetDebugTextureRendering( bool bEnable ) override;
	void DrawMesh( CMeshDX12 *pMesh, int nFirstIndex, int nIndexCount );
	void DrawMaterialMesh( CMeshDX12 *pMesh, int nFirstIndex, int nIndexCount, const CPrimList *pMore = nullptr, int nMore = 0 );
	// A translucent material's draws blend in the order they are issued.
	bool DrawOrderMatters() const { return m_pBoundMaterial && m_pBoundMaterial->IsTranslucent(); }
	void RetireShaderPipelines( ShaderRecordDX12 *pRecord );
	void ResetNativeState();
	ShaderVcsFile *OpenNamedShader( const char *pszName, bool bPixel );
	ShaderRecordDX12 *ResolveNamedShader( const char *pszName, bool bPixel, int nStaticIndex, int nDynamicIndex );
	ShaderRecordDX12 *ResolveComputeShader( const char *pszName, int nStaticIndex, int nDynamicIndex );
	bool PrepareSampledTexture( ShaderAPITextureHandle_t hTexture, bool bSRGB, ID3D12Resource **ppResource, D3D12_SHADER_RESOURCE_VIEW_DESC &srv, D3D12_SAMPLER_DESC &sampler, D3D12_CPU_DESCRIPTOR_HANDLE *pSource = nullptr, bool bComparison = false, int nFirstMip = -1, int nMipCount = 0 );
	bool PrepareRenderTargets( RenderTargetBindingDX12 &binding, bool bEncodeSRGB = true );
	void ReleaseTextureDeviceResources();
	// Texture staging buffers and deleted textures stay pinned until the recording that retained them completes
	// (textures_dx12.cpp). Texture downloads submit once a recording pins kPinnedTextureSubmitBytes.
	static constexpr uint64_t kPinnedTextureSubmitBytes = 64ull * 1024 * 1024;
	// bDeletion: a deleted texture's resources (retained, not uploaded). pName feeds dx12_texture_upload_report.
	void PinTextureMemory( size_t nBytes, const char *pName, bool bDeletion );
	// dx12_texture_upload_report: per-texture upload and deletion totals over a frame window, printed at its end.
	struct TextureUploadReportEntryDX12
	{
		CUtlString name;
		uint64_t uploadBytes = 0, uploads = 0, deletedBytes = 0, deletions = 0;
	};
	CUtlVector<TextureUploadReportEntryDX12> m_TextureUploadReport;
	uint32_t m_nTextureUploadReportFrames = 0;
	void TickTextureUploadReport();
	void RelieveTextureMemoryPressure();
	enum class BlitEncodeDX12 : uint8_t { None, Gamma, HdrScale, HDRCubemap };
	// Presentation encode of the scene into a scene-sized FP16 or R8G8B8A8_UNORM texture (textures_dx12.cpp).
	bool EncodeSceneTo( ID3D12Resource *pDestination, D3D12_RESOURCE_STATES &destinationState );
	float PresentOutputScale() const;
	bool EnsureComputeRootSignature();
	struct TextureRecord;
	bool PromoteRenderTarget( TextureRecord &texture, bool bUav, int nMipLevels );
	bool DiscardResizeComputeTarget( TextureRecord &texture, int nWidth, int nHeight );
	void ResizeTextureStaging( TextureRecord &texture, int nMipLevels );

	int StencilReference() const { return m_nStencilRef; }
	// Frame generation hooks for the device's Present (see shaderdevice_dx12.cpp).
	bool FrameGenDispatchedThisFrame() const { return m_nFrameGenQueuedFrame == m_nFrameCounter; }

	uint32_t FrameGenFrameId() const { return m_nFrameGenLatchedFrameId; }

	// Depth convention of the current perspective projection (false when it is not a perspective matrix).
	bool ProjectionIsInverted() const;

	uint8_t StencilReadMask() const { return m_nStencilReadMask; }

	StencilComparisonFunction_t StencilCompare() const { return m_StencilCompare; }

#if defined( SHADERAPI_DX12_SMOKE )
	// Smoke host only: observes resource-heap rollover for the shadowmaps descriptor-cache checks.
	uint64_t SmokeResourceHeapGeneration() const { return m_Pipeline.ResourceHeapGeneration(); }
	// Resolve through the ordinary draw path, then observe the selected original-key entry.
	bool SmokeInspectComboFold( bool pixel, ComboFoldProjectionDX12 &projection ) const
	{
		const auto *combo = m_BoundNamedCombos[pixel ? 1 : 0];
		if ( !combo || !combo->folded || !combo->Record() ) return false;
		projection = combo->projection;
		return true;
	}
	// Substitute only the test program, preserving the logical's payload and engine-ring upload.
	bool SmokeBindComboFoldProbe( PixelShaderHandle_t probe )
	{
		if ( !m_BoundNamedCombos[1] || !m_BoundNamedCombos[1]->folded ) return false;
		m_hBoundPS = probe;
		m_bBoundPixelShaderIsNamed = true;
		m_bNamedPixelShaderDirty = false;
		return true;
	}
#endif

	friend bool PrepareSampledTextureDX12( CShaderAPIDX12 &, ShaderAPITextureHandle_t, bool, ID3D12Resource **, D3D12_SHADER_RESOURCE_VIEW_DESC &, D3D12_SAMPLER_DESC &, D3D12_CPU_DESCRIPTOR_HANDLE *, bool, int, int );
	friend bool PrepareRenderTargetsDX12( CShaderAPIDX12 &, RenderTargetBindingDX12 &, bool );
	friend class CLightingDX12;
	friend class CHighresLightmapsDX12;
	// DestroyStaticMesh, any thread: every retained shadow caster list names meshes that may be gone.
	void DropRetainedCasters();

	struct TextureRecord
	{
		ShaderAPITextureHandle_t id = 0;
		uint64 allocationSerial = 0;
		uint32 volumeUploadVersion = 0;
		uint32 highresPage = 0xffffffffu;
		uint64 highresLayoutGeneration = 0;
		int width = 0, height = 0, depth = 1, mipLevels = 1, copies = 1;
		int firstSourceMip = 0;
		int currentCopy = 0;
		bool switchNeeded = false;
		size_t bytesPerCopy = 0;
		ImageFormat format = IMAGE_FORMAT_UNKNOWN, requestedFormat = IMAGE_FORMAT_UNKNOWN;
		int flags = 0, priority = 0, binds = 0;
		CUtlString name;
		CUtlString cubemapMap; // non-empty for a named BSP sample, excluding cubemapdefault
		Vector cubemapOrigin{ 0.0f, 0.0f, 0.0f };
		bool cubemapHDR = false;
		CUtlVector<unsigned char> pixels;
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		bool uavCapable = false; // created with ALLOW_UNORDERED_ACCESS (render targets promoted by compute)
		bool gpuOnly = false;
		int statePlanes = 1;

		struct ResourceCopy
		{
			Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		};

		CUtlVector<ResourceCopy> resources;
		D3D12_CPU_DESCRIPTOR_HANDLE m_SrvSources[2]{};
		ID3D12Resource *m_pSrvResources[2]{};
		D3D12_SHADER_RESOURCE_VIEW_DESC m_SrvDescriptors[2]{};
		D3D12_SAMPLER_DESC m_SamplerDescriptors[2][2]{};
		bool m_SamplerDescriptorValid[2][2]{};
		uint64_t m_nSamplerLodBiasEpoch[2][2]{};
		int m_nSamplerDescriptorAnisotropy[2][2] = { { -1, -1 }, { -1, -1 } };
		bool lodBiasEligible = false;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap;
		D3D12_CPU_DESCRIPTOR_HANDLE rtv{}, rtvSRGB{};
		CUtlVector<unsigned char> dirtySubresources;
		CUtlVector<unsigned char> initializedSubresources;
		CUtlVector<unsigned char> gpuAuthoritativeSubresources;
		D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
		CUtlVector<D3D12_RESOURCE_STATES> subresourceStates;
		int StateBase( int faces ) const { return currentCopy * faces * mipLevels * statePlanes; }
		CUtlVector<unsigned char> lockData;
		int lockLevel = -1, lockFace = 0, lockX = 0, lockY = 0, lockWidth = 0, lockHeight = 0, lockPitch = 0;
		bool lockWrite = false, lockRead = false, resourceResident = false, sampledStateValid = false;
		int minFilter = 1, magFilter = 1;
		int wrapU = 1, wrapV = 1, wrapW = 1;
		float lodBias = 0;
		int lodClamp = 0;
		bool gpuDirty = true;
	};
	ShaderAPITextureHandle_t CreateTextureInternal( int width, int height, int depth, ImageFormat format,
		int mipLevels, int copies, int flags, const char *name, const char *group, bool explicitRT, bool allowUAV );

	CUtlVector<TextureRecord *> m_MapCubemaps;
	// Selection per (original cubemap, position): a static prop asks the same question on every draw of every frame.
	// Entries are stored only when every cubemap of the map was complete, so they stay valid until one is added or removed.
	struct MapCubemapSelection
	{
		uint64_t cubemapEpoch = 0;
		ShaderAPITextureHandle_t original = 0;
		Vector position{ 0.0f, 0.0f, 0.0f };
		ShaderAPITextureHandle_t handles[3]{};
		float weights[4]{};
		bool blended = false;
	} m_MapCubemapSelections[1024];
	uint64_t m_nMapCubemapEpoch = 1;
	void RegisterMapCubemap( TextureRecord &texture );
	void SelectMapCubemaps( ShaderAPITextureHandle_t original, const Vector &position,
		ShaderAPITextureHandle_t ( &handles )[3], float ( &weights )[4] );

	struct PreparedTextureSlot
	{
		ShaderAPITextureHandle_t handle = 0;
		TextureRecord *record = nullptr;
		ID3D12Resource *resource = nullptr;
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		D3D12_SAMPLER_DESC sampler{};
		D3D12_CPU_DESCRIPTOR_HANDLE source{};
		uint64_t epoch = 0;
		uint16_t samplerId = 0;
		bool srgb = false, comparison = false, valid = false;
	};

	PreparedTextureSlot m_PreparedTextureSlots[32];

	struct TextureSetKeyDX12
	{
		ShaderAPITextureHandle_t pixel[16];
		ShaderAPITextureHandle_t vertex[4];
		uint64_t epoch, fence, nullView;
		uint32_t sampledMask, srgbMask, comparisonMask;
	};

	TextureSetKeyDX12 m_LastTextureSet{};
	bool m_bTextureSetValid = false;
	// Bumped by every texture change that can affect a prepared sampled slot.
	uint64_t m_nTextureStateEpoch = 1;
	// Bumped when a texture's resource, copy or views change identity (create, rotate, release, delete).
	uint64_t m_nTextureIdentityEpoch = 1;

	struct RenderTargetCacheDX12
	{
		bool valid = false, srgb = false;
		uint64_t identityEpoch = 0;
		ShaderAPITextureHandle_t depthTarget = 0;
		ShaderAPITextureHandle_t handles[RenderTargetBindingDX12::kMaxColorTargets]{};
		ID3D12Resource *sceneColor = nullptr, *sceneDepth = nullptr;
		SIZE_T sceneRtv = 0;
		RenderTargetBindingDX12 binding{};
		TextureRecord *records[RenderTargetBindingDX12::kMaxColorTargets]{};
		TextureRecord *depth = nullptr;
	} m_RenderTargetCache;

	SamplerTablesDX12 m_PreparedSamplerTables{};
	uint64_t m_nPreparedSamplerFence = 0;
	uint32_t m_nPreparedSamplerMask = 0;

	struct InputLayoutCache
	{
		ShaderRecordDX12 *shader = nullptr;
		uint64_t variant = 0, policy = 0, layoutKey = 0;
		VertexFormat_t format = 0;
		uint32_t instanceCount = 0;
		uint8_t streamFlags = 0;
		UINT count = 0;
		bool zeroInput = false, valid = false;
		D3D12_INPUT_ELEMENT_DESC elements[MAX_VERTEX_INPUTS_DX12]{};
	};

	// Direct-mapped by shader/variant/format/policy; entries whose shader is retired are invalidated.
	InputLayoutCache m_InputLayoutCaches[64];
	// Draw-to-draw reused binding input; slots outside m_nDrawBindingMask always hold the null view.
	CPipelineCacheDX12::BindingInputDX12 m_DrawBindingInput{ D3D12_CPU_DESCRIPTOR_HANDLE{} };
	D3D12_CPU_DESCRIPTOR_HANDLE m_DrawBindingNull{};
	uint32_t m_nDrawBindingMask = 0;
	// Bound-texture dimension per slot; handle values are never reused and DeleteTexture clears matches.
	ShaderAPITextureHandle_t m_TextureTypeHandles[16]{};
	uint8_t m_TextureTypeValues[16]{};

	// Every input of the pipeline-selection part of DrawBuffers (translation, input layout, PSO).
	// Zero-filled before assignment so memcmp is exact.
	struct PipelineSignatureDX12
	{
		uint64_t resolveEpoch, vs, ps, gs, format, layoutKey, policy;
		uint32_t motionPass;
		int64_t snapshot;
		uint64_t textureTypes;
		DXGI_FORMAT colorFormats[RenderTargetBindingDX12::kMaxColorTargets];
		DXGI_FORMAT depthFormat;
		uint32_t instanceCount, primitive, streamFlags, clipMask, colorCount, samples, quality, hasDepth;
		ShaderRasterState_t rasterState;
		uint32_t rasterOverride, shadeMode, fogMode, pixelFog, cullMode;
		uint32_t stencilEnabled, stencilCompare, stencilFail, stencilDepthFail, stencilPass, stencilReadMask, stencilWriteMask;
		uint32_t gbufferPass, nonEnvmapSsrPayload, contactReplay, skyboxDraw;
		uint32_t alphaToCoverage, colorWriteOverride, colorWriteValue, alphaWriteOverride, alphaWriteValue, overrideDepthEnable, overrideDepthValue, forceDepthEquals, reverseDepth;
		float shadowSlope, shadowDepth, slopeDecal, slopeNormal, depthDecal, depthNormal;
	};

	struct PipelineMemoDX12
	{
		PipelineSignatureDX12 signature{};
		ShaderRecordDX12 *vs = nullptr, *ps = nullptr;
		int pipelineIndex = -1;
		uint64_t vsVariant = 0, psVariant = 0, epoch = 0, psoEpoch = 0;
		bool depthOnly = false, generatedVS = false, generatedPS = false, zeroInput = false, geometryStage = false;
	};

	struct DrawStatsDX12
	{
		uint64_t draws = 0, memoHits = 0, shadowDraws = 0, casterInstances = 0, casterInstancedDraws = 0, casterRunDraws = 0;
		// Shadow caster reuse: recorded draws added to a batch without the engine draw, and replays of a caster with
		// no complete recording this frame (its shadow is missing from that chart).
		uint64_t casterReplays = 0, casterReplayMisses = 0;
		// Draws and triangles submitted by pass kind: 0 shadow maps, 1 depth prepass, 2 colour, 3 additive relight
		// (the second pass of two-pass lighting), 4 motion vectors and the contact-depth replay.
		uint64_t passDraws[5]{}, passTriangles[5]{};
		// Queue submissions inside BeginFrame..EndFrame (sum and per-frame maximum) and texture upload bytes.
		uint64_t submits = 0, maxFrameSubmits = 0, textureUploadBytes = 0, prepassReadOnlyDraws = 0;
		// Depth-prepass draws that ran without a pixel stage / with their material pixel stage.
		uint64_t prepassNullPSDraws = 0, prepassShadedDraws = 0;
		// Motion-pass draws dropped because their previous transform rows equal the current ones.
		uint64_t motionStaticSkips = 0;
		// Mid-frame submits requested by the engine (FlushHardware), CPU-waits on the GPU (ForceHardwareSync) and
		// occlusion results fetched with flush=true before their fence completed (submit + wait).
		uint64_t hardwareFlushes = 0, forcedSyncs = 0, occlusionFlushes = 0;
		// Draws that ran out of shader-visible sampler tables and submitted + waited for the GPU to recycle them.
		uint64_t samplerStalls = 0;
		// Prop prepass replay: draws replayed, capture brackets closed, listed slots that had no capture, and verify
		// differences by kind (geometry, shader state, model matrix, vertex block).
		uint64_t prepassPropReplays = 0, prepassPropCaptures = 0, prepassPropMisses = 0, prepassPropMismatches[4]{};
		// Replayed draws that used a generated level of detail, and their triangles in full and as drawn.
		uint64_t prepassPropLodDraws = 0, prepassPropLodTriangles[2]{};
		// Replayed draws that continued the previous draw's resolved state (r_dx12_prop_replay_fast), and with value 2
		// the draws whose continued bindings differed from what DrawBuffers resolved.
		uint64_t replayRunDraws = 0, replayRunMismatches = 0;
		// Replayed prepass draws that drew several props of one mesh and material at once, and the props they drew.
		uint64_t prepassPropInstancedDraws = 0, prepassPropInstances = 0;
	} m_DrawStats;

	uint32_t m_nDrawStatsFrames = 0;
	uint64_t m_nBarrierStatsBase = 0;
	uint64_t m_nSamplerTablesCreatedBase = 0, m_nSamplerTablesRecycledBase = 0;
	uint64_t m_nFrameStartFence = 0;
	// Direct-mapped pipeline memo. Entries are valid for the current epoch, which is bumped whenever
	// shader records, snapshots or the device go away; PSO lifetime is tracked by the pipeline epoch.
	PipelineMemoDX12 m_PipelineMemos[256];
	uint64_t m_nPipelineMemoEpoch = 1;
	// Last translation state key and the exact inputs that produced it.
	ShaderRasterStateDX12 m_TranslationKeyMemoRaster{};
	uint64_t m_nTranslationKeyMemoLayout = 0, m_nTranslationKeyMemo = 0;
	bool m_bTranslationKeyMemoValid = false;

private:
	struct VertexBindingDX12
	{
		CVertexBufferDX12 *buffer = nullptr;
		uint32_t byteOffset = 0, firstVertex = 0, vertexCount = 0, repetitions = 1;
		VertexFormat_t format = 0;
	};

	void DrawBuffers( const VertexBindingDX12 ( &streams )[16], CIndexBufferDX12 *pIndices,
	    size_t nIndexOffset, MaterialPrimitiveType_t primitiveType, int nFirstIndex, int nIndexCount,
	    bool bMeshStreams = false, uint64 meshToken = 0, const CMeshDX12 *mesh = nullptr );
	// What the tail of DrawBuffers needs to issue a resolved draw (EmitDraw).
	struct DrawEmitDX12
	{
		CIndexBufferDX12 *indices = nullptr;
		size_t indexOffset = 0, indexBytes = 0;
		const float *sunValues = nullptr; // SUNVISIBILITY stream of a world receiver, or NULL
		size_t sunBytes = 0;
		D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		RecordedPipelineDX12 *pipeline = nullptr;
		int stencilReference = 0, firstIndex = 0, indexCount = 0;
		UINT instanceCount = 1;
		bool indexed = true, zeroInput = false, depthOnly = false, shadowPass = false, depthPrepass = false;
	};
	bool EmitDraw( const VertexBindingDX12 ( &bindings )[16], const DrawEmitDX12 &emit );
	void AssignNativeBlocks( ShaderRecordDX12 *vsRecord, ShaderRecordDX12 *psRecord, bool geometryStage, bool motionActive, uint32_t drawClipMask, bool bRasterFog, bool depthPrepass );
	// Prop replay fast path (r_dx12_prop_replay_fast). Replay draws one pass of one material for many props back to
	// back: between two of them only the prop's own constants, lighting origin and geometry change. While the replay
	// loop is `recording`, DrawBuffers leaves here what it resolved for a draw; ReplayRunDraw then issues the next prop
	// of the same state from it, redoing only the per-prop steps. Anything else that draws ends the run.
	struct ReplayRunDX12
	{
		bool recording = false, valid = false;
		bool lightingAbi = false, propVisibility = false, probe = false, cubeBlend = false, cubeWeights = false, cubeSelect = false, prepassReadOnly = false, rasterFog = false;
		// The slots the run's shaders sample, and what its first draw had bound.
		uint32_t pixelSamplers = 0, vertexSamplers = 0;
		ShaderAPITextureHandle_t textures[16]{}, vertexTextures[4]{};
		uint8_t pass = 0;
		int pipelineIndex = -1;
		uint32_t drawClipMask = 0, cubeWeightOffset = 0;
		uint64_t fence = 0, heapGeneration = 0, memoEpoch = 0, psoEpoch = 0, textureEpoch = 0, resolveEpoch = 0;
		ShaderRecordDX12 *vs = nullptr, *ps = nullptr;
		ShaderAPITextureHandle_t cubeOriginal = 0, cubeHandles[3]{};
		DrawEmitDX12 emit;
		SunReceiverDrawDX12 sunDraw;
		// Value 2: the continued bindings of the draw DrawBuffers is about to resolve again, for comparison.
		bool verifyPending = false;
		uint64_t verifyDigest[8]{};
	} m_ReplayRun;
	bool ReplayRunDraw( const VertexBindingDX12 ( &bindings )[16], CIndexBufferDX12 *indices, int firstIndex, int indexCount, uint64 meshToken, const CMeshDX12 *mesh, bool emit );

	// Opaque rigid depthwrite casters deferred between Begin/EndShadowCasterBatch (recording owner only). Eligible
	// draws are not recorded; FlushShadowCasterBatch emits one instanced draw per (mesh, range, snapshot, VS dynamic
	// index) group by re-entering DrawBuffers with the group's mesh arguments and the m_CasterEmit override.
	struct CasterGroupDX12
	{
		uint64 meshToken;                     // key: IMesh identity (DrawMesh passes the CMeshDX12 pointer)
		int firstIndex, indexCount;           // key: index range
		StateSnapshot_t snapshot;             // key: DepthWrite snapshot id (material/pass state)
		int vsDynamicIndex;                   // key: COMPRESSED_VERTS + 2*SKINNING (0..3)
		const CMeshDX12 *mesh;                // emit arguments (identical to the captured DrawMesh call)
		CVertexBufferDX12 *vertices;
		CIndexBufferDX12 *indices;
		uint32_t byteOffset, firstVertex, vertexCount;
		VertexFormat_t format;
		uint32_t first;                       // staging offset assigned at flush (rows: rigid; palettes: skinned)
		uint16_t head, tail, count;           // singly linked instance list (indices into rows[]/palette[]/next[])
		bool skyClipExempt;                   // key: per-draw playable-region exemption
		// key: alpha-tested retained strip (template >= 0): its base texture and alpha reference; the emission binds
		// them with the template's pixel index and block (ApplyRetainedAlphaState).
		int alphaTemplate;
		ShaderAPITextureHandle_t alphaTexture;
		float alphaRef;
	};
	struct CasterAlphaDX12 { int alphaTemplate = -1; ShaderAPITextureHandle_t texture = INVALID_SHADERAPI_TEXTURE_HANDLE; float alphaRef = 0.f; };
	static constexpr uint32_t kCasterGroups = 512, kCasterGroupSlots = 1024 /* 2x groups, open addressing */, kCasterInstances = 4096;
	// Skinned casters carry the whole cModel palette (DX12VSBones.cModel[53]); depthwrite_instanced_vs51 SKINNING
	// indexes it with the same stride.
	static constexpr uint32_t kCasterPaletteBones = 53, kCasterPaletteFloats = kCasterPaletteBones * 12;
	struct CasterBatchDX12
	{
		bool active = false;
		uint32_t groupCount = 0, instanceCount = 0;
		StateSnapshot_t lastSnapshot = -1;    // DrawBuffers eligibility memo of the snapshot test
		bool lastSnapshotEligible = false;
		ShaderRecordDX12 *instancedVS[4] = {}; // depthwrite_instanced_vs51 dynamic index 0..3, resolved at BeginShadowCasterBatch
		CasterGroupDX12 groups[kCasterGroups];
		uint16_t slots[kCasterGroupSlots];    // group index + 1, 0 = empty
		float rows[kCasterInstances][12];     // rigid: cModel[0] rows, arrival order
		uint16_t palette[kCasterInstances];   // skinned: index of the instance's palette in palettes
		uint16_t next[kCasterInstances];
		float staging[kCasterInstances][12];  // group-contiguous copy for one UploadTransient
		// Skinned palettes (kCasterPaletteFloats each) in arrival order and their group-contiguous staging copy;
		// capacity persists across batches.
		CUtlVector<float> palettes, paletteStaging;
		uint32_t paletteCount = 0;
	} m_CasterBatch;
	struct
	{
		bool active = false;
		UINT instances = 1;
		D3D12_GPU_VIRTUAL_ADDRESS transforms = 0;
		// What the last DrawBuffers of this emission resolved (set when it drew): the next group of the same run
		// (CasterRunKeyLess) reuses it and its bindings with its own geometry and transforms (ContinueCasterRun).
		bool runReady = false;
		DrawEmitDX12 run;
	} m_CasterEmit;
	static bool CasterRunKeyLess( const CasterGroupDX12 &a, const CasterGroupDX12 &b );
	bool ContinueCasterRun( const VertexBindingDX12 ( &streams )[16], const CasterGroupDX12 &group );
	// Prop replay, depth prepass (r_dx12_prop_replay_instanced): the draw in progress covers `instances` props; their
	// model rows are at `transforms` for the INSTANCED variant of pbr_model_vs51. 0: an ordinary draw.
	struct
	{
		UINT instances = 0;
		D3D12_GPU_VIRTUAL_ADDRESS transforms = 0;
	} m_PropInstances;
	bool BeginShadowCasterBatch();            // resolves instancedVS[0..1]; false when either is missing
	void CaptureShadowCaster( uint64 meshToken, const CMeshDX12 *mesh, const VertexBindingDX12 &stream0, CIndexBufferDX12 *indices, int firstIndex, int indexCount );
	// Links one instance (cModel rows; rowFloats is 12 when rigid, bones*12 when skinned) onto its batch group.
	void AddShadowCasterInstance( uint64 meshToken, const CMeshDX12 *mesh, const VertexBindingDX12 &stream0, CIndexBufferDX12 *indices,
		int firstIndex, int indexCount, StateSnapshot_t snapshot, int vsDynamicIndex, const float *rows, int rowFloats,
		const CasterAlphaDX12 &alpha = CasterAlphaDX12() );
	void FlushShadowCasterBatch( bool close ); // emits every group; close=false keeps the scope open (capacity overflow)
	// Shadow caster reuse within a frame (IShaderAPIDX12Lighting::BeginShadowCasterCapture): the batched draws of the
	// caster between Begin and End are recorded under its key; Replay adds them to the open batch of another chart.
	// Keys of an earlier frame are dropped when the first capture of a new frame begins.
	struct TaggedCasterDrawDX12
	{
		uint64 meshToken;
		const CMeshDX12 *mesh;
		VertexBindingDX12 stream0;
		CIndexBufferDX12 *indices;
		int firstIndex, indexCount;
		StateSnapshot_t snapshot;
		int vsDynamicIndex;
		uint32 rowFirst, rowFloats;
		uint32 retainedList;                  // nonzero: a retained caster (mesh unused); rows hold its pose-to-world
	};
	struct TaggedCasterDX12 { uint32 first = 0, count = 0; bool complete = true; };
	struct TaggedCasterStateDX12
	{
		bool active = false;
		int frame = INT_MIN;
		uint64 key = 0;
		TaggedCasterDX12 current;
		CUtlHashtable<uint64, TaggedCasterDX12> casters;
		CUtlVector<TaggedCasterDrawDX12> draws;
		CUtlVector<float> rows;
	} m_TaggedCasters;
	void BeginTaggedCaster( uint64 key, int frame );
	bool EndTaggedCaster();                   // true when every shadow draw of the caster went into the batch
	void ReplayTaggedCaster( uint64 key );
	// Retained shadow casters (retained_casters_dx12.cpp; IShaderAPIDX12Lighting::RegisterRetainedCaster).
	struct RetainedCasterDrawDX12
	{
		CMeshDX12 *mesh;
		uint64 meshToken;
		int firstIndex, indexCount;
		uint32 boneFirst, boneCount, flags;
		float alphaRef;
		int texture;                          // index into the list's textures, -1 when opaque
	};
	struct RetainedCasterListDX12
	{
		CUtlVector<RetainedCasterDrawDX12> draws;
		CUtlVector<int16> bones;
		CUtlVector<CUtlString> textureNames;
		CUtlVector<ShaderAPITextureHandle_t> textures;
		CUtlVector<int> textureScans;         // m_Textures.Count() at a lookup that found nothing (-1: none yet)
		uint32 boneCount = 0;
	};
	// What the material system set for a __DepthWrite<alphaTest><noCull> draw, learned from engine draws.
	struct DepthWriteTemplateDX12
	{
		StateSnapshot_t snapshot = -1;
		int pixelIndex = 0;
		CUtlVector<unsigned char> psBlock;    // material pixel block (b1): alpha threshold and depth parameters
		const dx12native::NativeCBufferLegacyMapDX12 *legacyMap = nullptr;
		uint64_t layoutHash = 0;
		int alphaOffset = -1, alphaBytes = 0; // the alpha threshold (c0.x) bytes in psBlock
	};
	struct RetainedCastersDX12
	{
		CUtlHashtable<uint32, RetainedCasterListDX12 *> lists;
		uint32 generation = 1;                // the lists' generation (recording owner)
		std::atomic<uint32> published{ 1 };   // advanced by DestroyStaticMesh
		std::atomic<uint32> templateBits{ 0 };
		DepthWriteTemplateDX12 templates[4];
		struct { IMaterial *material; int variant; } known[16] = {}; // depth-write materials seen (variant -1: tree sway)
		int knownCount = 0;
		CUtlVector<float> palette;            // scratch palette of one strip
		CUtlVector<unsigned char> alphaBlock; // scratch pixel block of one alpha-tested group
		IMaterial *lastRejected = nullptr;    // the last other material LearnDepthWriteTemplate checked by name
		uint64_t drawn = 0, triangles = 0, misses = 0; // -dx12stats
	} m_Retained;
	void SyncRetainedGeneration();            // drops the lists once DropRetainedCasters advanced the generation
	ShaderAPITextureHandle_t RetainedTexture( RetainedCasterListDX12 &list, int index );
	void RegisterRetainedCaster( uint32 id, uint32 generation, uint32 boneCount, const CUtlVector<DX12RetainedCasterDraw> &draws,
		const CUtlVector<int16> &bones, const std::vector<std::string> &textures );
	// Adds the caster's strips to the open batch; inside a tagged capture also records it for ReplayTaggedCaster.
	void DrawRetainedCaster( uint32 id, const float *poseToWorld, uint32 boneCount );
	uint32 RetainedCasterGeneration() const { return m_Retained.published.load( std::memory_order_acquire ); }
	uint32 RetainedCasterTemplates() const { return m_Retained.templateBits.load( std::memory_order_acquire ); }
	void LearnDepthWriteTemplate();           // DrawBuffers, shadow pass: the bound material is one of __DepthWrite00..11
	bool ApplyRetainedAlphaState( const CasterGroupDX12 &group );
	void SetMotionPass( int nMode );
	bool EnsureMotionShaders();
	bool EnsureMotionResources( int nMode );
	bool PrepareMotionBinding( RenderTargetBindingDX12 &binding );
	void DrawMotionReprojection();
	void ResolveMotionTarget();
	ShaderRecordDX12 *MotionVertexShader( VertexFormat_t vertexFormat );
	// Fills m_MotionBlock (previous transform rows from the history) and records this draw's rows; true when the
	// previous rows equal the current ones, i.e. the draw would only rewrite the camera reprojection.
	bool FillMotionBlock( const VertexBindingDX12 &vertexBinding, CIndexBufferDX12 *pIndexBuffer, size_t nIndexOffset, int nFirstIndex, int nIndexCount );
	void MarkMotionTargetStale();

	// An additive EQUAL-depth relight pass (pbr_helper.cpp's two-pass PBR lighting, Source's flashlight pass) adds light
	// to a surface an earlier pass of the same material already drew, writing no depth.
	bool AdditiveRelightSnapshot() const
	{
		return m_ActiveSnapshot.translucent && !m_ActiveSnapshot.depthWrite && m_ActiveSnapshot.depthFunction == SHADER_DEPTHFUNC_EQUAL &&
			m_ActiveSnapshot.blendSource == SHADER_BLEND_ONE && m_ActiveSnapshot.blendDestination == SHADER_BLEND_ONE;
	}
	bool MotionPassActive() const { return m_MotionPassState == MotionPassStateDX12::Active; }
	// The frame's resolved motion target is a stationary candidate (INT_RENDERPARM_DX12_MOTION_BLUR_STATIC). Only the
	// recording owner with a closed pass may read it: a queued client frame would otherwise certify the previous frame.
	bool MotionQuiet() const
	{
		return m_bMotionQuietCandidate && m_MotionPassState == MotionPassStateDX12::None && m_pDevice && m_pDevice->IsRecordingOwner() &&
		    m_hMotionResolvedHandle && m_nMotionResolvedFrame == m_nFrameCounter;
	}

	void ReleaseMotionResources();
	void TransitionMotionTarget( D3D12_RESOURCE_STATES desiredState );
	// PBR G-buffer targets (gbuffer_dx12.cpp).
	void SetGBufferPass( int nMode );
	bool EnsureGBufferResources();
	void TransitionGBuffer( D3D12_RESOURCE_STATES desiredState );
	void ReleaseGBufferResources();
	// Temporal AA / render-resolution upscaler (upscaler_dx12.cpp); contract U1-U4 of the upscaler plan.
	void ProbeUpscalerCapabilities();
	void ProbeUpscalerNrCapability();
	void SetUpscalerMode( int nMode );
	void SetUpscalerLodBias( float bias );
	void DispatchUpscaler( int nFlags );
	// Scaled frame rejected at record time: stretches scene colour (0, 0, render) over the scene.
	void StretchUpscalerInput( UINT nRenderWidth, UINT nRenderHeight, UINT nWidth, UINT nHeight );
	void ConsumeUpscalerReplays( bool bWait );
	bool EnsureUpscalerOutput( UINT nWidth, UINT nHeight );
	void ReleaseUpscalerFeature();
	bool PrepareRayReconstructionView();
	bool PackRayReconstructionGuides( RayReconstructionInputsDX12 &inputs );
	void ReleaseRayReconstructionGuides();
	bool RayReconstructionView() const { return m_bUpscalerViewEligible && m_UpscalerKind == UpscalerKindDX12::RayReconstruction; }
	// DLSS-NR chain after the temporal AA, configured by INT_RENDERPARM_DX12_NR_CONFIG and the NR float parameters.
	// Returns the layer count this dispatch runs (0 when off, unavailable or failed; status says which).
	uint32_t PrepareUpscalerNr( DlssNrComposeDX12 &compose );
	void ReleaseUpscalerNr();
	void ReleaseIdleUpscaler();
	bool WaitUpscalerGpuIdle();
	void ReleaseUpscalerResources();
	// Frame generation (upscaler_dx12.cpp); contract F1-F10 of the frame-generation plan. The provider object is
	// owned by the device; the shader API gates the per-frame dispatch and publishes status.
	void ApplyFrameGenSettings(); // BeginFrame: takes over the IShaderAPIDX12 requests on the recording thread
	void SetFrameGenMode( int nMode, int nMultiplier, bool bHudless );
	void SetFrameGenView( int nEligible );
	void SetReflexRequest( int nMode );
	void EnsureFrameGenInitialized();
	void DispatchFrameGen( int nFlags );
	void ConsumeFrameGenReplays( bool bWait );
	void ReleaseFrameGenResources();

	// IShaderAPIDX12 and IShaderAPIDX12Compute
	void SetFrameGeneration( int nMode, int nMultiplier, bool bHudless ) override;
	void SetReflexMode( int nMode ) override;
	void SetFrameRateLimit( float flFps ) override;
	void LatencyMarker( int nMarker, unsigned int nFrameId ) override;
	int FrameGenerationStatus() override { return m_nFrameGenStatus; }
	int FramesShown() override { return m_nFramesShown; }
	int ReflexStatus() override { return m_nReflexStatus; }
	const char *LastError() override { return m_szFrameGenError; }
	void SetHdrOutput( bool bEnable, float flUiNits ) override;
	int HdrDisplayStatus() override;
	bool HdrOutputCapable() override;
	void SetGpuTimingEnabled( bool bEnabled ) override;
	bool GetGpuTiming( ShaderAPIDX12GpuTiming_t &timing ) override;
	int AdapterPerformanceTier() override;
	bool GetVideoMemory( uint64 &nUsage, uint64 &nBudget, uint64 &nDedicated ) override;
	void WarmPipelineBatch( unsigned budget, unsigned &done, unsigned &total ) override { m_Pipeline.WarmRecipes( budget, done, total ); }
	bool Dispatch( const ShaderAPIDX12ComputeDispatch_t &dispatch ) override;
	int SceneSampleCount() override;
	void SetAmbientOcclusionTerm( ShaderAPITextureHandle_t hTerm, int nWidth, int nHeight, bool bPacked, bool bViewModel ) override;
	void SampleUpscalerJitter();

	// IShaderAPIDX12ScreenSpace (screenspace_dx12.cpp): ordered markers; each queues an immutable pooled packet that
	// replays the matching Replay* method below on the recording owner.
	void BeginView( const DX12ScreenSpaceViewDesc &view ) override;
	void BeginContactDepth( bool hasViewModelDepth ) override;
	void EndContactDepth() override;
	void DispatchSSR() override;
	void EndView() override;
	void BeginVolumetrics( const DX12VolumetricSettings &settings ) override;
	void DrawVolumetrics() override;
	void DrawBounce() override;
	void DrawViewModelBounce() override;
	void BeginDepthPrepass() override;
	void EndDepthPrepass() override;
	void BeginSkybox() override;
	void EndSkybox() override;
	void BeginViewModelContacts( bool reuseMainDepth ) override;
	void EndViewModelContacts() override;
	void PrepassPropCapture( uint32 slot, uint32 epoch, bool begin, bool verify ) override;
	void PrepassPropReplay( const DX12PropReplaySlot *slots, uint32 count ) override;
	const volatile uint32 *PrepassPropStatus() override;
	void PrepassPropFlush() override;

	// ---- Screen-space view + contact depth (screenspace_dx12.cpp), recording owner ----
	void ReplayScreenSpaceBeginView( const DX12ScreenSpaceViewDesc &view );
	void ReplayBeginContactDepth( bool hasViewModelDepth );
	void ReplayBeginViewModelContacts( bool reuseMainDepth );
	void ReplayEndViewModelContacts();
	void ReplayEndContactDepth();
	void ReplayScreenSpaceEndView();
	void ReleaseScreenSpaceResources();
	void ReplayDepthPrepass( bool bBegin );
	bool m_bDepthPrepass = false; // ordered normal-geometry replay into scene depth; independent of SSR/contact enable
	// From the end of that prepass to the main view's screen-space EndView: alpha-tested opaque scene draws test depth read-only.
	bool m_bDepthPrepassResolved = false;
	void ReplaySkybox( bool bBegin );
	static constexpr uint8_t kSkyboxStencilBit = 0x40;
	bool m_bSkyboxPass = false; // ordered ordinary-sky draws through main-view far-depth pixels
	// Current opaque bracket, owned by screenspace_dx12.cpp; read by DrawBuffers, SSR and the volume capture.
	struct ScreenSpaceViewStateDX12
	{
		DX12ScreenSpaceViewConstants constants{}; // backend-completed (matrices, sample count, clear depth)
		DX12SSRSettings ssr{};
		bool active = false;          // between a valid BeginView replay and its EndView
		bool contactReplay = false;   // between BeginContactDepth / EndContactDepth: draws write private depth only (or are dropped)
		bool contactsEnabled = false; // the current receiver scope has a completed contact mask (sun and/or local lights)
		uint32 contactLocalMax = 0;   // DX12ScreenSpaceViewDesc::contactLocalLights of the bracket
		bool ssrCapture = false;      // control.w: fresh PBR writers attach G-buffer targets 3/4/5 in this bracket
		uint64_t viewFrame = ~0ull, contactFrame = ~0ull;
		bool contactHasViewModelDepth = false;
		bool viewModelContacts = false;
		float viewModelContactDepth[4]{};
		// Forward screen-space inputs (native_src/pbr_forward_screenspace.hlsli) of the draws that follow the bracket's SSR
		// and GTAO: translucents and the first-person viewmodels. forwardSSRFrame is the frame whose bracket SSR
		// succeeded; until the next BeginView of that frame such draws bind the SSR scene copy (t5, from mip 1: mip 0 holds
		// the delta) and view depth (t6) with forwardConstants: the bracket camera, control.z the trace
		// (0x10000 | refinements << 8 | steps; contacts and capture off), eyeLength.w the max distance and
		// forwardThickness.w the thickness. Viewmodel draws (viewport depth range ending at DX12_VIEWMODEL_DEPTH_MAX) also
		// bind this frame's GTAO term (t7) when GTAO saw viewmodel depth (m_SSR.aoViewModel), flagged in control.z with
		// its working size in control.y. The table and both constant blocks ([0] translucent, [1] viewmodel) are built
		// once per recording fence.
		bool forwardSSR = false;
		uint64_t forwardSSRFrame = ~0ull;
		DX12ScreenSpaceViewConstants forwardConstants{};
		DescriptorRangeDX12 forwardTable{};
		uint64_t forwardTableFence = 0, forwardConstantsFence[2] = {};
		D3D12_GPU_VIRTUAL_ADDRESS forwardConstantsAddress[2] = {};
		bool forwardTableSSR = false, forwardTableAO = false;
		bool forwardTableContacts = false;
	} m_ScreenSpace;
	// Binds them for one translucent (viewModel false) or viewmodel draw; on any failure the draw keeps the neutral
	// bindings (its cubemap reflection, no AO) and the frame's forward inputs are dropped.
	void PrepareForwardScreenSpaceBinding( CPipelineCacheDX12::BindingInputDX12 &input, bool viewModel );
	// Ordered-marker packets (screenspace_dx12.cpp): pooled, refcounted, immutable once queued.
	struct ScreenSpacePacketDX12;
	struct ScreenSpacePacketPoolDX12
	{
		CThreadFastMutex mutex;
		CUtlVector<ScreenSpacePacketDX12 *> free;
	} m_ScreenSpacePackets;
	ScreenSpacePacketDX12 *ScreenSpacePacket( int nOperation );
	void RecycleScreenSpacePacket( ScreenSpacePacketDX12 *pPacket );
	void EnqueueScreenSpacePacket( ScreenSpacePacketDX12 *pPacket );
	void ExecuteScreenSpacePacket( ScreenSpacePacketDX12 *pPacket );
	void PurgeScreenSpacePackets();
	// Generated levels of detail for replayed props (prop_lod_dx12.cpp, r_dx12_prop_autolod). A level is a shorter
	// index list over the same vertices; error is the simplifier's geometric error in model units. Recording owner.
	struct PropLodDX12
	{
		std::unique_ptr<CIndexBufferDX12> indices; // every level, back to back
		struct Level { int firstIndex = 0, indexCount = 0; float error = 0.f; } levels[3];
		int levelCount = 0;
		bool ready = false;
	};
	struct PropLodJobDX12;
	struct PropLodsDX12;
	std::shared_ptr<PropLodsDX12> m_PropLods;
	PropLodDX12 *FindPropLod( const VertexBindingDX12 &vertices, const CIndexBufferDX12 &indices, int firstIndex, int indexCount, bool alphaTested );
	void PublishPropLods();
	void ClearPropLods();
	// Depth-prepass replay of static props (prop_prepass_dx12.cpp). A capture stores what the engine and the PBR model
	// shader set for one prepass draw; replay restores it and calls DrawBuffers, skipping the engine, studiorender, the
	// material system and the shader's dynamic state. Recording owner only, except the status words.
	struct PropPrepassDrawDX12
	{
		VertexBindingDX12 streams[2];
		CIndexBufferDX12 *indices = nullptr;
		const CMeshDX12 *mesh = nullptr;
		uint64 meshToken = 0;
		IMaterial *material = nullptr;
		int firstIndex = 0, indexCount = 0, vertexIndex = 0, pixelIndex = 0;
		MaterialPrimitiveType_t primitive = MATERIAL_TRIANGLES;
		StateSnapshot_t snapshot = static_cast<StateSnapshot_t>( -1 );
		bool relight = false; // AdditiveRelightSnapshot: adds light to what an earlier draw of the same mesh drew
		PropLodDX12 *lod = nullptr; // generated levels of this draw's geometry, when it may use them
		MaterialCullMode_t cull = MATERIAL_CULLMODE_CCW;
		unsigned unusedFields = 0;
		bool unusedCoordinates[VERTEX_MAX_TEXTURE_COORDINATES]{};
		ShaderAPITextureHandle_t textures[16]{};
		VMatrix model;
		// PBRMaterialVS (b2) and PBRMaterialPS (b1) as written for this draw; offsets into the slot's byte store.
		struct Block
		{
			const dx12native::NativeCBufferLegacyMapDX12 *legacyMap = nullptr;
			uint64 layoutHash = 0;
			uint32 offset = 0, size = 0;
		} blocks[2];
		// Tree sway reads time (x) and wind (y, z) from vertex register 217; captured values equal to the frame's
		// rendering parameters are replaced with the current ones.
		int swayOffset = -1;
		bool swayTime = false, swayWind = false;
		// Colour pass only. The pixel block's eye position (register 56) and model light rows are refreshed per frame.
		// A captured prop has neither engine lights nor an engine ambient cube, so replay clears both engine members.
		Vector lightingOrigin{ 0.f, 0.f, 0.f };
		int eyeOffset = -1, rowLimit = 0;
		uint32 rowsOffset = 0, rowsMask = 0;
		bool rows = false;
		// Hash of what an instanced draw shares between its props of the vertex block (CapturePropPrepassDraw).
		uint64 vertexBlockKey = 0;
	};
	struct PropPrepassSlotDX12
	{
		uint32 epoch = 0;
		uint64 stamp = 0;
		bool ready = false, ineligible = false;
		// Why the slot cannot be replayed (first cause seen): 0 it can, 1 not the PBR model shader, 2 material proxy,
		// 3 skinned, morphed or deformed, 4 mesh or vertex streams, 5 engine lights on the prop, 6 eye row,
		// 7 engine ambient cube (a prop without baked lighting: its ambient follows lightstyles and dynamic lights).
		uint8 reason = 0;
		std::vector<PropPrepassDrawDX12> draws;
		std::vector<unsigned char> bytes;
		std::shared_ptr<DrawModelRowsDX12> stagedRows; // replay scratch: this frame's light rows for the prop
	};
	struct PropPrepassDX12
	{
		std::vector<std::unique_ptr<PropPrepassSlotDX12>> slots;
		// Replay scratch: the listed slots with the pixels one model unit covers at each (0: draw in full), and their
		// draws with the generated level chosen for each (-1: the captured index range).
		std::vector<std::pair<PropPrepassSlotDX12 *, float>> order;
		struct Item { PropPrepassSlotDX12 *slot; const PropPrepassDrawDX12 *draw; int level; };
		std::vector<Item> items;
		std::vector<float> instanceRows; // replay scratch: model rows of the props of an instanced draw
		std::unique_ptr<std::atomic<uint32>[]> status;
		// Open capture bracket: draws go to `pending`, which replaces or is compared with slots[captureSlot] at the end.
		PropPrepassSlotDX12 pending;
		uint32 captureSlot = 0;
		bool capturing = false, verifying = false, captureColour = false;
		uint32 live = 0; // slots holding a capture or an ineligible mark
		uint32 reasons[8]{}; // stored slots by PropPrepassSlotDX12::reason
	} m_PropPrepass;
	uint64 PropPrepassStamp() const;
	void CapturePropPrepassDraw( const VertexBindingDX12 ( &streams )[16], CIndexBufferDX12 *indices, size_t indexOffset, MaterialPrimitiveType_t primitive, int firstIndex, int indexCount, bool meshStreams, uint64 meshToken, const CMeshDX12 *mesh );
	void ReplayPropPrepassCapture( uint32 slot, uint32 epoch, bool begin, bool verify );
	void ReplayPropPrepass( const DX12PropReplaySlot *slots, uint32 count );
	bool ReplayPropPrepassInstanced( const PropPrepassDX12::Item *items, size_t count );
	void ReplayPropPrepassDraw( PropPrepassSlotDX12 &slot, const PropPrepassDrawDX12 &draw, int level, bool sameState, bool verifyRun );
	// Private contact depth (section 3): typeless R24G8 copy of the scene depth at the bracket's scene shape.
	struct ContactDepthDX12
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap;
		D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
		D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
		UINT width = 0, height = 0, samples = 0, quality = 0;
		bool replayDraws = false; // replay draws target the private depth; false drops them until EndContactDepth
		bool prepared = false; // even a copy-only pass needs its EndContactDepth to publish the depth
		bool warned = false;
		bool eventOpen = false;   // "Contact depth" GPU event spans BeginContactDepth..EndContactDepth of an active bracket
		// Forward-draw bindings of the current bracket: the sun mask table and view block are built once per
		// recording fence (or heap generation / bracket version) and reused by every draw.
		DescriptorRangeDX12 table{};
		uint64_t tableFence = 0;
		D3D12_GPU_VIRTUAL_ADDRESS constants = 0;
		uint64_t constantsFence = 0, constantsVersion = 0, uploadedVersion = 0;
	} m_ContactDepth;
	// Bend contact masks: the sun's (t0) and up to DX12_SCREENSPACE_LOCAL_CONTACTS local lights' (t8 + i), R32F at the
	// receiver scope's viewport size. contactLights / sunReady describe what the last RunContactShadowPasses wrote.
	struct ContactShadowsDX12
	{
		ShaderAPITextureHandle_t sun = 0;
		ShaderAPITextureHandle_t local[DX12_SCREENSPACE_LOCAL_CONTACTS] = {};
		uint32 contactLights[DX12_SCREENSPACE_LOCAL_CONTACTS] = {}; // 1 + lightId; 0 slot unused
		bool sunReady = false;
	} m_Contacts;
	bool EnsureContactTexture( ShaderAPITextureHandle_t &handle, int nWidth, int nHeight, const char *pName );
	bool DispatchContactShadow( ShaderAPITextureHandle_t target, const VMatrix &worldToClip, const float lightPosition[4], int width, int height );
	// Writes the masks of the current receiver scope; true when any mask is ready.
	bool RunContactShadowPasses();
	void PublishContactMasks( DX12ScreenSpaceViewConstants &constants ) const;
	bool PrepareContactMaskSrv( UINT slot, ID3D12Resource *&pResource, D3D12_SHADER_RESOURCE_VIEW_DESC &srv );
	void ReleaseContactShadowResources();
	bool EnsureContactDepthResources();
	void TransitionContactDepth( D3D12_RESOURCE_STATES desiredState );
	bool PrepareScreenSpaceBinding( CPipelineCacheDX12::BindingInputDX12 &input );

	// ---- SSR (screenspace_ssr_dx12.cpp), recording owner ----
	void ReplayDispatchSSR();
	void ReleaseSSRResources();
	void ReleaseIdleSSRResources();
	// Backend-owned scratch render targets (ordinary texture records, UAV-promoted at creation, fence-retained on
	// recreation/deletion). Scene, depth, resolve, history and delta are viewport-sized, trace and ray are
	// profile-sized; none alias the live scene. depth/history/historyAux ( O, history length ) ping-pong: [current] is written this
	// frame, [current ^ 1] holds the previous SSR frame's.
	struct SSRTextureDX12
	{
		ShaderAPITextureHandle_t handle = 0;
		int width = 0, height = 0, mipLevels = 1;
	};
	struct BounceSlotDX12
	{
		SSRTextureDX12 history[2];
		uint32 identity = 0;
		uint64_t frame = ~0ull;
		int current = 0;
	};
	BounceSlotDX12 m_BounceSlots[DX12_PBR_RESERVED_FLASHLIGHTS];
	uint64_t m_nBounceFrame = ~0ull;
	float m_flBounceScale = 0;
	bool m_bBounceDebug = false;
	void MeasureBounce();
	void ApplyBounce( bool viewModel );
	void ReleaseBounce();
	struct SSRResourcesDX12
	{
		SSRTextureDX12 scene, trace, ray, resolve, resolveAux;
		SSRTextureDX12 depth[2], history[2], historyAux[2];
		int current = 0;
		// The previous successful SSR frame: its camera (gSSRWorldToClip), scene rectangle and frame counter.
		float prevWorldToClip[16]{};
		Rect_t prevRect{};
		uint64_t prevFrame = ~0ull;
		// The last frame the passes ran: their targets are released once reflections have been off for a while.
		uint64_t usedFrame = 0;
		uint64_t rawTraceFrame = ~0ull;
		ShaderAPITextureHandle_t rawDelta = 0; // render-size correction + hit distance; dense trace or expanded scene mip 0
		// SetAmbientOcclusionTerm: the frame's AO term, used to occlude reflected hits when aoFrame is the current frame.
		ShaderAPITextureHandle_t aoTerm = 0;
		int aoWidth = 0, aoHeight = 0;
		bool aoPacked = false, aoViewModel = false;
		uint64_t aoFrame = ~0ull;
		bool warned = false, msaaWarned = false;
	} m_SSR;
	bool EnsureSSRTexture( SSRTextureDX12 &texture, int nWidth, int nHeight, ImageFormat format, bool bFullMips, const char *pszName );
	bool RunSSRPasses( const Rect_t &sceneRect );

	// ---- Volumetric lighting (screenspace_volumetric_dx12.cpp), recording owner ----
	void ReplayBeginVolumetrics( const DX12VolumetricSettings &settings );
	void ReplayDrawVolumetrics();
	// Called by ReplayScreenSpaceBeginView / ReplayScreenSpaceEndView of every bracket; no-ops outside a volume scope.
	// Begin discards the previous candidate; End captures pCamera (nullptr: this bracket was ineligible/rejected).
	void VolumetricBracketBegin();
	void VolumetricBracketEnd( const DX12ScreenSpaceViewConstants *pCamera );
	void ReleaseVolumetricResources();
	// Current volume scope: the settings snapshot, the latest eligible main bracket's camera and the half-resolution
	// (ceil( viewport / 2 )) march targets. The matching lighting state is held by CLightingDX12
	// (BeginVolumetrics / CaptureVolumetricView / EndVolumetrics).
	struct VolumetricTargetDX12
	{
		ShaderAPITextureHandle_t handle = 0;
		int width = 0, height = 0;
	};
	struct VolumetricStateDX12
	{
		DX12VolumetricSettings settings{};
		DX12ScreenSpaceViewConstants camera{}; // control x/z zeroed: no contact reads / SSR capture; y keeps the scene sample count
		DX12ScreenSpaceViewConstants historyCamera{};
		bool scope = false;                    // between ReplayBeginVolumetrics and ReplayDrawVolumetrics
		bool cameraValid = false;              // the latest main bracket ended with an eligible camera
		bool historyValid = false;             // a resolved quarter/half-resolution volume is available for reprojection
		uint64_t historyFrame = 0;
		uint32_t historyIndex = 0;
		int historyWidth = 0, historyHeight = 0;
		// Ordinary texture records (fence-retained by DeleteTexture): RGBA16F in-scattering + depth in alpha, and R32F march depth.
		VolumetricTargetDX12 scatter, depth, history[2];
	} m_Volumetric;
	bool EnsureVolumetricTarget( VolumetricTargetDX12 &target, int nWidth, int nHeight, ImageFormat format, const char *pszName );
	bool DrawVolumetricPass();

	// Jitter goes only into eligible perspective scene draws (or the motion pass) before this frame's dispatch.
	bool UpscalerJitterActive( bool bMotionActive ) const
	{
		return m_pDevice && !m_pDevice->Lighting().ShadowPassActive() && m_bUpscalerViewEligible && m_nUpscalerFrameToken == m_nFrameCounter && m_nUpscalerQueuedFrame != m_nFrameCounter &&
		    ( m_UpscalerJitter[0] != 0.f || m_UpscalerJitter[1] != 0.f ) && ( bMotionActive || m_RenderTargets[0] == SHADER_RENDERTARGET_BACKBUFFER ) &&
		    m_Matrices[MATERIAL_PROJECTION][3][3] == 0.f && m_Matrices[MATERIAL_PROJECTION][3][2] != 0.f && m_pDevice && m_pDevice->SceneSampleCount() == 1;
	}

	CMeshBuilder m_VertexModifyBuilder;

	struct NamedShaderKeyView
	{
		const char *name;
		int staticIndex, dynamicIndex;
		bool pixel;
	};

	struct NamedShaderKey
	{
		CUtlString name;
		int staticIndex, dynamicIndex;
		bool pixel;

		NamedShaderKey( NamedShaderKeyView key )
		    : name( key.name ), staticIndex( key.staticIndex ), dynamicIndex( key.dynamicIndex ), pixel( key.pixel ) {}

		operator NamedShaderKeyView() const { return { name.String(), staticIndex, dynamicIndex, pixel }; }
	};

	struct NamedShaderHash
	{
		unsigned operator()( NamedShaderKeyView key ) const
		{
			unsigned hash = StringHashFunctor()( key.name );
			hash = Mix32HashFunctor()( hash ^ static_cast<uint32>( key.staticIndex ) );
			hash = Mix32HashFunctor()( hash ^ static_cast<uint32>( key.dynamicIndex ) );
			return Mix32HashFunctor()( hash ^ static_cast<uint32>( key.pixel ) );
		}
	};

	struct NamedShaderEqual
	{
		bool operator()( NamedShaderKeyView a, NamedShaderKeyView b ) const
		{
			return a.staticIndex == b.staticIndex && a.dynamicIndex == b.dynamicIndex && a.pixel == b.pixel && StringEqualFunctor()( a.name, b.name );
		}
	};

	CUtlHashtable<NamedShaderKey, bool, NamedShaderHash, NamedShaderEqual, NamedShaderKeyView> m_NamedShaderReferences;
	CUtlHashtable<CUtlString, float, StringHashFunctor, StringEqualFunctor, const char *> m_Knobs;
	unsigned int m_nUnusedVertexFields = 0;
	bool m_UnusedTextureCoordinates[VERTEX_MAX_TEXTURE_COORDINATES]{};
	void MatrixChanged();
	void CommitTransforms();
	bool ShouldUsePixelFog() const;
	void CommitFogState();
	bool m_bTransformsDirty = true;

	struct SourceLayoutEntryDX12
	{
		VertexFormat_t format = 0;
		uint8_t flags = 0;
		bool valid = false;
		uint64_t translationKey = 0;
		VertexLayoutDX12 layout{};
	};

	SourceLayoutEntryDX12 m_SourceLayouts[16];
	uint64_t m_nSourceLayoutTranslationKey = 0;
	int m_nMaxBoneLoaded = 0;
	int SortLocalLights( int ( &indices )[4] ) const;
	void CommitVertexLighting();
	LightDesc_t m_Lights[4]{};
	float m_AmbientCube[6][4]{};
	Vector m_LightingOrigin{ 0.f, 0.f, 0.f };
	bool m_bLightingDirty = false;
	bool m_bNamedVertexShaderDirty = false, m_bNamedPixelShaderDirty = false;
	bool m_bBoundVertexShaderIsNamed = false, m_bBoundPixelShaderIsNamed = false;
	bool EnsureTextureResident( TextureRecord &texture );
	bool AllocateNativeTexture( TextureRecord &texture );
	bool RefreshTextureStaging( TextureRecord &texture, int nFace, int nMip );
	void AdvanceTextureCopy( TextureRecord &texture );
	// Uploads one uncompressed rectangle (one slice) of a subresource from the texture's CPU staging copy through the
	// pooled transient upload pages: the engine rewrites small parts of whole-page locks every frame (dynamic lightmaps),
	// where a committed full-subresource staging buffer per update costs the recording thread milliseconds.
	bool UploadTextureRegion( TextureRecord &texture, int nFace, int nLevel, int x, int y, int z, int width, int height );
	CUtlVector<unsigned char> m_TextureRegionScratch;

	struct ExtraShaderDX12
	{
		InternedNameDX12 name;
		VcsStage stage;
		int staticIndex;
		ShaderVcsFile *file = nullptr;
		D3D12_SHADER_BYTECODE bytecode{};
		uint32_t floatRegisters = 0;
		uint32_t inputControlPoints = 0;
	};

	// Material snapshot creation owns this cache; draws only read stable records and VCS payloads.
	CUtlBlockVector<ExtraShaderDX12> m_ExtraShaders;
	CUtlVector<ShaderVcsFile *> m_ExtraShaderFiles;
	const ExtraShaderDX12 *ResolveExtraShader( const char *pName, int nStaticIndex, VcsStage stage );

	struct Snapshot
	{
		bool translucent = false, alphaTest = false, depthWrite = true, depthTest = true, shaders = false, colorWrites = true, alphaWrites = true, culling = true, stencil = false, alphaToCoverage = false, separateAlpha = false, srgbWrite = false, fogGammaDisabled = false;
		ShaderFogMode_t fogMode = SHADER_FOGMODE_DISABLED;
		float alphaReference = 0.f;
		ShaderAlphaFunc_t alphaFunction = SHADER_ALPHAFUNC_ALWAYS;
		ShaderBlendFactor_t blendSource = SHADER_BLEND_ONE, blendDestination = SHADER_BLEND_ZERO, blendAlphaSource = SHADER_BLEND_ONE, blendAlphaDestination = SHADER_BLEND_ZERO;
		ShaderBlendOp_t blendOperation = SHADER_BLEND_OP_ADD, blendAlphaOperation = SHADER_BLEND_OP_ADD;
		ShaderStencilFunc_t stencilFunction = SHADER_STENCILFUNC_ALWAYS;
		ShaderStencilOp_t stencilFail = SHADER_STENCILOP_KEEP, stencilDepthFail = SHADER_STENCILOP_KEEP, stencilPass = SHADER_STENCILOP_KEEP;
		uint8_t stencilReadMask = 0xff, stencilWriteMask = 0xff, stencilReference = 0;
		ShaderDepthFunc_t depthFunction = SHADER_DEPTHFUNC_NEAREROREQUAL;
		VertexFormat_t format = 0, usage = 0;
		InternedNameDX12 vertexShaderName, pixelShaderName;
		int staticVertexIndex = 0, staticPixelIndex = 0;
		const ExtraShaderDX12 *geometryShader = nullptr, *hullShader = nullptr, *domainShader = nullptr;
		bool extraStagesValid = true;
		MorphFormat_t morph = 0;
		uint16_t comparisonSamplerMask = 0, srgbReadMask = 0;
		FixedFunctionStateDX12 fixed{};
		PolygonOffsetMode_t polygonOffset = SHADER_POLYOFFSET_DISABLE;
		ShaderPolyMode_t polyFront = SHADER_POLYMODE_FILL, polyBack = SHADER_POLYMODE_FILL;

		uint64_t Fingerprint() const;
		bool Matches( const Snapshot &other ) const;
		// One field list feeds both hash and equality; no padding or draw-time cache state.
		template <typename Visitor> void VisitIdentity( const Snapshot &other, Visitor &&visit ) const;
	};

	CThreadFastMutex m_StateMutex;
	CPipelineCacheDX12 m_Pipeline;
	D3D12_VIEWPORT m_PrivateShadowViewport{};
	D3D12_RECT m_PrivateShadowScissor{};

	struct ClearPassDX12
	{
		DXGI_FORMAT color = DXGI_FORMAT_UNKNOWN, depth = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT colors[RenderTargetBindingDX12::kMaxColorTargets]{};
		int colorCount = 0;
		UINT samples = 1;
		UINT quality = 0;
		UINT8 mask = 0;
		D3D12_COMPARISON_FUNC stencilCompare = D3D12_COMPARISON_FUNC_ALWAYS;
		UINT8 stencilReadMask = 0xff;
		UINT8 stencilWriteMask = 0;
		D3D12_STENCIL_OP stencilPass = D3D12_STENCIL_OP_KEEP, stencilFail = D3D12_STENCIL_OP_KEEP;
		bool stencilOnly = false;
		bool depthWrite = false;
		bool farDepthTest = false;
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	};

	Microsoft::WRL::ComPtr<ID3D12RootSignature> m_pClearRoot;
	Microsoft::WRL::ComPtr<ID3DBlob> m_pClearVS, m_ClearPS[RenderTargetBindingDX12::kMaxColorTargets + 1];
	bool EnsureClearPrograms( int colorCount );
	CUtlVector<ClearPassDX12> m_ClearPasses;
	void DrawMaskedClear( bool bRGB, bool bAlpha, bool bDepth, const D3D12_RECT *pRect = nullptr, bool bStencilOnly = false, bool farDepthTest = false );

	struct BlitPassDX12
	{
		DXGI_FORMAT color = DXGI_FORMAT_UNKNOWN;
		UINT samples = 1;
		UINT quality = 0;
		BlitEncodeDX12 encode = BlitEncodeDX12::None;
		bool additive = false; // RGB ONE/ONE onto the destination, alpha untouched
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	};

	struct ResolveTextureRecord
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		D3D12_RESOURCE_DESC desc{};
		D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RESOLVE_DEST;
		uint64_t lastUseFence = 0;
	};

	ResolveTextureRecord *AcquireResolveTexture( const D3D12_RESOURCE_DESC &desc, HRESULT &hrCreation );
	CUtlVector<ResolveTextureRecord *> m_ResolveTextures;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> m_pBlitRoot;
	Microsoft::WRL::ComPtr<ID3DBlob> m_pBlitVS, m_BlitPS[static_cast<unsigned>( BlitEncodeDX12::HDRCubemap ) + 1];
	bool EnsureBlitPrograms( BlitEncodeDX12 encode );
	CUtlVector<BlitPassDX12> m_BlitPasses;
	// bAdditive adds the (unencoded) source RGB onto a render-target destination instead of replacing it: no copy fast
	// path, no scratch fallback, alpha and every destination sample's own colour are preserved.
	bool BlitTexture( ID3D12Resource *pSource, D3D12_RESOURCE_STATES &sourceState, bool bSourceIsScene, ImageFormat sourceFormat, ID3D12Resource *pDestination, D3D12_RESOURCE_STATES &destinationState, bool bDestinationIsScene, ImageFormat destinationFormat, Rect_t sourceRect, Rect_t destinationRect, bool bSourceSRGB, bool bDestinationSRGB, const float *pGammaCoefficients = nullptr, BlitEncodeDX12 encode = BlitEncodeDX12::None, bool bAdditive = false );
	void CopyTextureRegionDX12( ShaderAPITextureHandle_t hSource, ShaderAPITextureHandle_t hDestination, Rect_t *pSourceRect, Rect_t *pDestinationRect );
	struct OcclusionQueryDX12;
	CUtlVector<OcclusionQueryDX12 *> m_OcclusionQueries;
	CUtlVector<OcclusionQueryDX12 *> m_ActiveOcclusionQueries;
	enum { OCCLUSION_PAGE_BYTES = 65536, OCCLUSION_PAGE_SLOTS = OCCLUSION_PAGE_BYTES / sizeof( uint64_t ), OCCLUSION_MAX_PAGES = 4 };
	Microsoft::WRL::ComPtr<ID3D12Resource> m_OcclusionReadbackPages[OCCLUSION_MAX_PAGES];
	CUtlVector<int> m_OcclusionReadbackFreeSlots;
	int m_nOcclusionReadbackSlots = 0;
	void RecycleOcclusionQuery( OcclusionQueryDX12 *query );
	bool AddOcclusionQuerySegment( OcclusionQueryDX12 *query );
	bool BeginOcclusionQuerySegment( OcclusionQueryDX12 *query );
	void EndOcclusionQuerySegment( OcclusionQueryDX12 *query );
	void CollectOcclusionQuerySegments( OcclusionQueryDX12 *query, uint64_t completed );
	CUtlHashtable<ShaderAPITextureHandle_t, TextureRecord *> m_Textures;

	// Handles are never reused, so a direct-mapped cache of live records only needs clearing on deletion.
	struct TextureLookupDX12
	{
		ShaderAPITextureHandle_t handle = 0;
		TextureRecord *record = nullptr;
	};

	mutable TextureLookupDX12 m_TextureLookup[256];

	TextureRecord *FindTexture( ShaderAPITextureHandle_t hTexture ) const
	{
		TextureLookupDX12 &cached = m_TextureLookup[static_cast<size_t>( hTexture ) & ( ARRAYSIZE( m_TextureLookup ) - 1 )];
		if ( cached.record && cached.handle == hTexture )
			return cached.record;
		UtlHashHandle_t hEntry = m_Textures.Find( hTexture );
		if ( hEntry == m_Textures.InvalidHandle() )
			return nullptr;
		cached.handle = hTexture;
		cached.record = m_Textures[hEntry];
		return cached.record;
	}

	struct RetiredTextureViewsDX12
	{
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv, dsv;
		uint64_t fence = 0;
	};

	CUtlVector<RetiredTextureViewsDX12> m_RetiredTextureViews;
	ShaderAPITextureHandle_t m_hNextTexture = 16;
	uint64 m_nNextTextureAllocationSerial = 1;
	ShaderAPITextureHandle_t m_hModifiedTexture = 0;
	// Bytes pinned by the recording that ends with fence m_nPinnedTextureFence.
	uint64_t m_nPinnedTextureBytes = 0, m_nPinnedTextureFence = 0;
	ShaderAPITextureHandle_t m_BoundTextures[16]{};
	ShaderAPITextureHandle_t m_VertexTextures[4]{};
	// Canonical states are immutable and block addresses survive growth. Only ClearSnapshots
	// (after the material system invalidates its handles) may discard states and their index.
	CUtlBlockVector<Snapshot> m_Snapshots;
	struct SnapshotKey
	{
		uint64_t fingerprint;
		const Snapshot *state;
	};
	struct SnapshotHash
	{
		unsigned operator()( const SnapshotKey &key ) const { return Mix64HashFunctor()( key.fingerprint ); }
	};
	struct SnapshotEqual
	{
		bool operator()( const SnapshotKey &a, const SnapshotKey &b ) const
		{
			return a.fingerprint == b.fingerprint && a.state->Matches( *b.state );
		}
	};
	CUtlHashtable<SnapshotKey, StateSnapshot_t, SnapshotHash, SnapshotEqual> m_SnapshotIndex;
	Snapshot m_ShadowState{};
	ShaderRasterState_t m_RasterState{};
	bool m_bRasterOverride = false;
	CUtlHashtable<CUtlString, ShaderVcsFile *, StringHashFunctor, StringEqualFunctor, const char *> m_NamedShaderFiles;
	CUtlMap<ShaderVcsFile *, bool> m_LevelShaderFiles{ DefLessFunc( ShaderVcsFile * ) };
	uint64_t m_LevelPinEpoch = 1;
	struct NamedShaderRecordDX12
	{
		NamedShaderKey key;
		ShaderRecordDX12 *record;
		unsigned references = 0;
		uint64_t pinEpoch = 0;
		NamedShaderRecordDX12( NamedShaderKeyView view, ShaderRecordDX12 *value ) : key( view ), record( value ) {}
	};
	struct NamedShaderComboDX12
	{
		NamedShaderRecordDX12 *owner = nullptr;
		ComboFoldProjectionDX12 projection{};
		uint64_t version = 0;
		bool folded = false;
		ShaderRecordDX12 *Record() const { return owner ? owner->record : nullptr; }
	};
	// Original keys own payloads; projected keys own the shared native records.
	CUtlHashtable<NamedShaderKey, NamedShaderComboDX12 *, NamedShaderHash, NamedShaderEqual, NamedShaderKeyView> m_NamedShaderCombos;
	CUtlHashtable<NamedShaderKey, NamedShaderRecordDX12 *, NamedShaderHash, NamedShaderEqual, NamedShaderKeyView> m_NamedShaderRecords;
	NamedShaderComboDX12 *m_BoundNamedCombos[2]{};
	bool m_bHighresNamedRoute = false;
	bool m_bEarlyDepthNamedRoute = false;
	uint64_t m_nComboFoldVersion = 0;

	struct FixedShaderKey
	{
		StateSnapshot_t snapshot;
		VertexFormat_t format;
		bool pixel;
		uint32_t textureTypes;
		uint32_t highresSamplerMask;
		uint64_t linkage;
		bool earlyDepth;

		bool operator<( const FixedShaderKey &other ) const
		{
			if ( snapshot != other.snapshot )
				return snapshot < other.snapshot;
			if ( format != other.format )
				return format < other.format;
			if ( pixel != other.pixel )
				return pixel < other.pixel;
			if ( textureTypes != other.textureTypes )
				return textureTypes < other.textureTypes;
			if ( highresSamplerMask != other.highresSamplerMask )
				return highresSamplerMask < other.highresSamplerMask;
			if ( earlyDepth != other.earlyDepth )
				return earlyDepth < other.earlyDepth;
			return linkage < other.linkage;
		}
	};

	CUtlMap<FixedShaderKey, ShaderRecordDX12 *, uint32_t> m_FixedShaders{ DefLessFunc( FixedShaderKey ) };
	bool m_TextureTransformEnabled[8]{};
	int m_TextureTransformDimension[8]{};
	bool m_TextureTransformProjected[8]{};
	float m_BumpMatrices[8][4]{};
	// Bit per texture matrix known to be identity; any other matrix write clears it (see MatrixChanged).
	uint32_t m_nTextureMatrixIdentityMask = 0;
	Vector m_AmbientLight{ 0.f, 0.f, 0.f };
	ShaderShadeMode_t m_ShadeMode = SHADER_SMOOTH;
	bool m_bForceDepthEquals = false, m_bOverrideDepthEnable = false, m_bOverrideDepthValue = true;
	MaterialCullMode_t m_CullMode = MATERIAL_CULLMODE_CCW;
	Snapshot m_ActiveSnapshot{};
	StateSnapshot_t m_hActiveSnapshotId = static_cast<StateSnapshot_t>( -1 );
	bool m_bLinearColorSpaceFramebuffer = false;

	bool EffectiveSRGBWrite() const { return m_ActiveSnapshot.srgbWrite && !m_bLinearColorSpaceFramebuffer; }

	ShaderAPITextureHandle_t m_hRenderTarget = SHADER_RENDERTARGET_BACKBUFFER;
	ShaderAPITextureHandle_t m_RenderTargets[RenderTargetBindingDX12::kMaxColorTargets]{}; // constructor: all SHADER_RENDERTARGET_NONE, slot 0 BACKBUFFER
	ShaderAPITextureHandle_t m_hDepthTarget = SHADER_RENDERTARGET_DEPTHBUFFER;
	float m_ClearColor[4] = { 0, 0, 0, 1 };
	int m_nAnisotropy = 1;
	bool m_bDebugList = false, m_bDebugAll = false, m_bDebugRender = false;
	uint64_t m_nDebugListFrame = 0;
	KeyValues *m_pDebugTextureEntries = nullptr;
	IShaderUtil *m_pShaderUtil = nullptr;
	// Borrowed for the device manager connection; read only by the recording owner.
	materialsystem_mod::IMaterialSystemDX12Host *m_pMaterialHost = nullptr;
	CSelectionStateDX12 m_Selection;
	int m_nStencilRef = 0;
	uint8_t m_nStencilReadMask = 0xff, m_nStencilWriteMask = 0xff;
	StencilComparisonFunction_t m_StencilCompare = STENCILCOMPARISONFUNCTION_ALWAYS;
	StencilOperation_t m_StencilPassOp = STENCILOPERATION_KEEP, m_StencilFailOp = STENCILOPERATION_KEEP, m_StencilDepthFailOp = STENCILOPERATION_KEEP;
	float m_flFogStart = 0, m_flFogEnd = 1, m_flFogZ = 0, m_flFogMaxDensity = 1;
	ConVar *m_pPixelFogConVar = nullptr;
	int m_nPixelFogRegister = -1;
	bool m_bFogDirty = true, m_bLastPixelFog = false, m_bLastFogSRGBWrite = false;
	int m_nLastFogHDR = -1;
	float m_RasterFogColor[4]{};
	float m_flHeightClipZ = 0;
	MaterialHeightClipMode_t m_HeightClipMode = MATERIAL_HEIGHTCLIPMODE_DISABLE;
	VMatrix m_UserClipView{};
	bool m_bUserClipViewOverride = false;
	bool m_bFogRadial = false, m_bDisallowAccess = false, m_bMutexEnabled = true;
	float m_WorldClipPlanes[6][4]{};
	VMatrix m_CachedWorldToClip{}, m_CachedClipToWorld{};
	bool m_bClipInverseValid = false;
	float m_FastClipPlane[4]{};
	uint32_t m_nClipPlaneMask = 0;
	bool m_bFastClipEnabled = false;
	bool m_bStencilEnabled = false, m_bAlphaToCoverage = false;
	bool m_bColorWriteOverride = false, m_bColorWriteOverrideValue = true;
	bool m_bAlphaWriteOverride = false, m_bAlphaWriteOverrideValue = true;
	CThreadFastMutex m_ShaderMutex;
	float m_FastFloatParams[64]{};
	int m_FastIntParams[64]{};
	VertexShaderHandle_t m_hBoundVS = VERTEX_SHADER_HANDLE_INVALID;
	GeometryShaderHandle_t m_hBoundGS = GEOMETRY_SHADER_HANDLE_INVALID;
	PixelShaderHandle_t m_hBoundPS = PIXEL_SHADER_HANDLE_INVALID;
	VertexBindingDX12 m_BoundVertexBuffers[16];
	VertexBindingDX12 m_DrawMeshBindings[16];
	CIndexBufferDX12 *m_pBoundIndexBuffer = nullptr;
	size_t m_nBoundIndexOffset = 0;
	IMaterial *m_pBoundMaterial = nullptr;
	// Comparison-only page identity, captured while the incoming borrowed material is live.
	IMaterial *m_pBoundMaterialPage = nullptr;
	CMeshDX12 *m_pRenderMesh = nullptr;
	int m_nRenderFirstIndex = 0, m_nRenderIndexCount = 0;
	// Further index ranges of the mesh draw in progress: every pass draws them after the first range.
	const CPrimList *m_pRenderMore = nullptr;
	int m_nRenderMore = 0;
	CUtlVector<CMeshDX12 *> m_DynamicMeshes;
	// Stream-2 flex deltas (studiorender writes position, wrinkle and normal deltas); never handed out as a dynamic mesh.
	CMeshDX12 *m_pFlexMesh = nullptr;
	uint64_t m_nFrameCounter = 0;
	// Motion-vector pass (motion_vectors_dx12.cpp); contracts C2/C4/C7.
	MotionPassStateDX12 m_MotionPassState = MotionPassStateDX12::None;
	int m_nMotionPassSlot = 0;
	bool m_bMotionUnavailable = false;
	uint64_t m_nMotionMainFrame = ~0ull;
	uint8_t m_nMotionWarned = 0;
	ShaderAPITextureHandle_t m_hMotionResolveTarget = 0;
	Microsoft::WRL::ComPtr<ID3D12Resource> m_pMotionTarget;
	ShaderAPITextureHandle_t m_hMotionSharedTarget = 0;
	D3D12_RESOURCE_STATES m_MotionTargetState = D3D12_RESOURCE_STATE_RENDER_TARGET;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_pMotionRtvHeap;
	D3D12_CPU_DESCRIPTOR_HANDLE m_MotionRtv{};
	UINT m_nMotionTargetWidth = 0, m_nMotionTargetHeight = 0, m_nMotionTargetSamples = 0, m_nMotionTargetQuality = 0;
	ShaderRecordDX12 *m_MotionVS[2]{};
	ShaderRecordDX12 *m_pMotionPS = nullptr;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> m_pMotionReprojectRoot;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pMotionReprojectPso;
	UINT m_nMotionReprojectSamples = 0;
	float m_MotionCurViewProj[2][16]{}, m_MotionPrevViewProj[2][16]{};
	// Main-pass view/projection (VMatrix layout) captured at DX12_MOTION_PASS_BEGIN_MAIN for the frame generator's camera.
	float m_MotionMainView[16]{}, m_MotionMainProj[16]{};
	bool m_MotionCurViewProjValid[2]{}, m_MotionPrevViewProjValid[2]{};
	dx12native::DX12MotionVS m_MotionBlock{};
	uint64_t m_nMotionBlockVersion = 0;
	int m_nMotionObjectKey = 0, m_nMotionLastObjectKey = INT_MIN;
	uint32_t m_nMotionObjectOrdinal = 0;
	MotionHistoryTableDX12 m_MotionHistory[2];
	int m_nMotionHistoryCurrent = 0;
	uint32_t m_nMotionPassDraws = 0, m_nMotionPassObjects = 0, m_nMotionSuppressedPasses = 0;
	uint64_t m_nMotionLogFrame = 0;
	// PBR G-buffer targets (target layout: gbuffer_dx12.cpp). DrawBuffers appends them to PBR draws while m_bGBufferPass is set;
	// validity is stencil bit kGBufferStencilBit. Compute reads the targets in kGBufferReadState. Targets 0/1 (normal,
	// F0 + roughness) always exist with the pass; 2/3/4 (environment contribution E + specular light distance D, SSR
	// response K, direct specular S) are created lazily for SSR brackets and attached only while m_ScreenSpace.ssrCapture is set.
	static constexpr uint8_t kGBufferStencilBit = 0x80;
	// Bits the renderer owns (G-buffer validity, skybox hidden-pixel mask). Engine/material stencil masks never see them, so
	// game stencil tests (e.g. L4D2's glow composite, EQUAL 0 under mask 0xFA) and clears behave as on DX9.
	static constexpr uint8_t kGameStencilMask = uint8_t( ~( kGBufferStencilBit | kSkyboxStencilBit ) );
	// Targets 0/1 base (normal, F0 + roughness); 2-4 the SSR payload (E, K, S); 5 the payload's light distance D, which
	// exists only at r_color_precision 1, where 2-4 are R11G11B10_FLOAT and E has no alpha to carry it.
	static constexpr UINT kGBufferBaseTargets = 2, kGBufferSsrTargets = 5, kGBufferDistanceTarget = 5, kGBufferAlbedoTarget = 6, kGBufferTargets = 7;
	static constexpr D3D12_RESOURCE_STATES kGBufferReadState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	Microsoft::WRL::ComPtr<ID3D12Resource> m_pGBufferNormal, m_pGBufferSpec, m_pGBufferEnvironment, m_pGBufferResponse, m_pGBufferSpecular, m_pGBufferDistance;
	Microsoft::WRL::ComPtr<ID3D12Resource> m_pGBufferAlbedo;
	D3D12_CPU_DESCRIPTOR_HANDLE m_GBufferNullRtv{};
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_pGBufferRtvHeap;
	D3D12_CPU_DESCRIPTOR_HANDLE m_GBufferRtv[kGBufferTargets]{};
	D3D12_RESOURCE_STATES m_GBufferState[kGBufferTargets] = { D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET };
	UINT m_nGBufferWidth = 0, m_nGBufferHeight = 0, m_nGBufferSamples = 0, m_nGBufferQuality = 0;
	bool m_bGBufferPass = false, m_bGBufferWarned = false, m_bGBufferSsrWarned = false;
	// The SSR payload was created reduced (R11G11B10 E/K/S + R16F D).
	bool m_bGBufferReducedPayload = false;
	// The last frame a pass captured the SSR payload.
	uint64_t m_nGBufferSsrFrame = 0;
	void SetGBufferAlbedoEnabled( bool enabled );
	bool EnsureGBufferSsrResources();
	ID3D12Resource *GBufferTarget( UINT nTarget ) const;
	DXGI_FORMAT GBufferFormat( UINT nTarget ) const;
	ResolvedComputeViewDX12 ResolveGBufferComputeView( UINT target, bool distance );
	void TransitionGBufferTargets( uint32 mask, D3D12_RESOURCE_STATES desired );
	// Targets a capturing pass binds: the base two, E/K/S, and D when reduced.
	UINT GBufferPayloadTargets() const { return m_bGBufferReducedPayload ? kGBufferDistanceTarget + 1 : kGBufferSsrTargets; }
	// Native-AA upscaler. Every field is owned by the recording thread; replay results arrive through m_UpscalerReplay.
	static constexpr uint64_t kUpscalerReplaySlots = 4;
	CUpscalerDX12 m_Upscaler;
	bool m_bUpscalerInitialized = false;
	CInterlockedInt m_UpscalerProbeRequested{ 0 };
	CInterlockedInt m_UpscalerCapabilities{ 0 };
	int m_nUpscalerMode = 0, m_nUpscalerSelectedMode = 0;
	uint64_t m_nUpscalerEnabledFrame = ~0ull;
	UpscalerKindDX12 m_UpscalerKind = UpscalerKindDX12::None;
	bool m_bUpscalerViewEligible = false, m_bUpscalerHistoryGap = true;
	bool m_bRrFailed = false;
	SSRTextureDX12 m_RrDiffuse, m_RrSpecular, m_RrNormalRoughness, m_RrHitDistance;
	RayReconstructionInputsDX12 m_RrInputs[kUpscalerReplaySlots];
	uint64_t m_nUpscalerFrameToken = ~0ull;
	uint64_t m_nUpscalerQueuedFrame = ~0ull, m_nUpscalerLastDispatchFrame = ~0ull, m_nUpscalerLastSuccessFrame = ~0ull;
	uint64_t m_nUpscalerPendingSerial = 0, m_nUpscalerConsumedSerial = 0, m_nUpscalerJitterIndex = 0;
	float m_UpscalerJitter[2]{};
	float m_flUpscalerLodBias = 0.f;
	uint64_t m_nUpscalerLodBiasEpoch = 1;
	bool m_bUpscalerLodBiasMaterialEligible = false, m_bUpscalerLodBiasDrawEligible = false;
	double m_flUpscalerLastDispatchTime = 0.0;
	UpscalerReplayResultDX12 m_UpscalerReplay[kUpscalerReplaySlots]{};
	Microsoft::WRL::ComPtr<ID3D12Resource> m_pUpscalerOutput;
	ShaderAPITextureHandle_t m_hPostSceneOutput = 0;
	D3D12_RESOURCE_STATES m_UpscalerOutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> m_pComputeRoot;
	struct ComputePipelineDX12
	{
		CUtlString name;
		int staticIndex = 0, dynamicIndex = 0;
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
		uint32_t constantBytes = 0;
	};
	CUtlVector<ComputePipelineDX12> m_ComputePipelines;
	CUtlVector<ShaderRecordDX12 *> m_ComputeShaderRecords;
	struct NativeComputeShaderDX12 final : IComputeShader
	{
		int AddRef() override { return ++refs; }
		int Release() override
		{
			const int count = --refs;
			if ( !count )
				delete this;
			return count;
		}
		CInterlockedInt refs{ 1 };
		CUtlString name;
		int staticIndex = 0, dynamicIndex = 0;
		uint32 constantBytes = 0;
		D3D12_SHADER_INPUT_BIND_DESC srv[ComputeBindings::kMaxSRVs]{}, uav[ComputeBindings::kMaxUAVs]{};
		Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> nullViews;
	};
	CUtlVector<NativeComputeShaderDX12 *> m_NativeComputeShaders; // recording owner / device initialization
	NativeComputeShaderDX12 *m_GBufferDebugCompute[2]{};
	struct ComputeRecordingDX12
	{
		uint64 fence = 0;
		ID3D12DescriptorHeap *heap = nullptr;
		D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
		D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
		D3D12_GPU_VIRTUAL_ADDRESS cbv = 0;
		unsigned char *mapped = nullptr;
		uint32 dispatches = 0, uploadBytes = 0, stride = 0;
		int retainIndex = 0;
	} m_ComputeRecording; // recording owner
	uint64 m_nNativeComputeDispatches = 0, m_nNativeComputeGrowth = 0;
	void InitializeNativeCompute();
	void ReleaseNativeCompute();
	bool DispatchGBufferDebug( const ShaderAPIDX12ComputeDispatch_t &dispatch );
	// DLSS-NR: the failed key suppresses per-frame re-creation until the tuning, layer count or output changes.
	bool m_bUpscalerNrHistoryGap = true, m_bUpscalerNrFailed = false, m_bUpscalerNrUnavailableLogged = false;
	DlssNrTuningDX12 m_UpscalerNrFailedTuning{};
	uint32_t m_nUpscalerNrFailedLayers = 0, m_nUpscalerNrLastReversible = 0;
	ID3D12Resource *m_pUpscalerNrFailedSource = nullptr;
	// Set only by a successful ResolveMotionTarget, never by stale marking.
	ShaderAPITextureHandle_t m_hMotionResolvedHandle = 0;
	uint64_t m_nMotionResolvedFrame = ~0ull;
	// Stationary candidate for the frame's motion target (motion_vectors_dx12.cpp): armed by the camera reprojection when its
	// effective previous and current view-projection are bit-identical, cleared by any motion draw whose previous transforms
	// differ from its current ones. Only meaningful together with a current m_nMotionResolvedFrame; the bound is the
	// velocity-length upper bound in motion-target UV units (INT/FLOAT_RENDERPARM_DX12_MOTION_BLUR_STATIC/_STATIC_BOUND).
	bool m_bMotionQuietCandidate = false;
	float m_flMotionQuietBound = 0.f;
	static constexpr int kMotionDepthBias = 0;
	// Frame generation. Every field is owned by the recording thread; replay results arrive through m_FrameGenReplay.
	static constexpr uint64_t kFrameGenReplaySlots = 4;
	int m_nFrameGenRequest = 0; // last (mode | multiplier << 8 | hudless) request
	FrameGenKindDX12 m_FrameGenKind = FrameGenKindDX12::None; // device kind as of this BeginFrame
	bool m_bFrameGenSelectFailed = false, m_bFrameGenWarned = false, m_bFrameGenHistoryGap = true;
	uint64_t m_nFrameGenFrameToken = ~0ull, m_nFrameGenQueuedFrame = ~0ull, m_nFrameGenFrameIdFrame = ~0ull;
	uint32_t m_nFrameGenFrameId = 0, m_nFrameGenLatchedFrameId = 0;
	int m_nFrameGenFailedWidth = 0, m_nFrameGenFailedHeight = 0;
	double m_flFrameGenLastDispatchTime = 0.0;
	uint64_t m_nFrameGenPendingSerial = 0, m_nFrameGenConsumedSerial = 0;
	FrameGenReplayResultDX12 m_FrameGenReplay[kFrameGenReplaySlots]{};
	float m_UpscalerFrameJitter[2]{}; // this frame's upscaler jitter, kept after DispatchUpscaler zeroes m_UpscalerJitter
	// IShaderAPIDX12 settings/status shared with the client thread: requests are stores, applied at BeginFrame.
	CInterlockedInt m_nFrameGenSettingsRequest; // mode | multiplier << 8 | hudless << 16
	CInterlockedInt m_nReflexRequest;
	CInterlockedInt m_nFpsLimitBits;            // float bits of the last SetFrameRateLimit
	CInterlockedInt m_nGpuTimingEnabled;
	CThreadFastMutex m_GpuTimingMutex;
	ShaderAPIDX12GpuTiming_t m_GpuTimingSnapshot{};
	float m_flFrameGenFpsLimit = 0.f;
	CInterlockedInt m_nFrameGenStatus;
	CInterlockedInt m_nFramesShown;
	CInterlockedInt m_nReflexStatus;
	int m_nReflexApplied = -1;
	CInterlockedInt m_nHdrOutputUiNitsBits;
	CInterlockedInt m_nHdrOutputEnabled;
	char m_szFrameGenError[256] = {};
	uint32_t m_nFrameDrawCount = 0;
	uint32_t m_nFrameFlushCount = 0;
	uint32_t m_nFrameSyncCount = 0;
	bool m_bFrameActive = false;
	OcclusionQueryDX12 *CreateOcclusionQuery();
	// Hash handles are only hints: validate occupancy and the complete key after any table mutation.
	UtlHashHandle_t m_NamedReferenceHints[2] = { decltype( m_NamedShaderReferences )::InvalidHandle(), decltype( m_NamedShaderReferences )::InvalidHandle() };
	UtlHashHandle_t m_NamedComboHints[2] = { decltype( m_NamedShaderCombos )::InvalidHandle(), decltype( m_NamedShaderCombos )::InvalidHandle() };

	// Per-snapshot named combo results. Bumping the epoch drops every entry; required whenever
	// combos are purged, snapshots are cleared or reference marks must be re-established.
	struct NamedResolveEntryDX12
	{
		StateSnapshot_t snapshot = static_cast<StateSnapshot_t>( -1 );
		int dynamicIndex = 0;
		uint64_t epoch = 0;
		ShaderRecordDX12 *record = nullptr;
		NamedShaderComboDX12 *combo = nullptr;
		UtlHashHandle_t reference = 0;
		uint64_t referenceEpoch = 0;
	};

	// Bumped when reference marks are cleared; cached entries re-mark their reference before reuse.
	uint64_t m_nNamedReferenceEpoch = 1;
	NamedResolveEntryDX12 m_NamedResolveCache[2][1024];
	NamedResolveEntryDX12 m_HighresResolveCache[2][2][512];
	uint64_t m_nNamedResolveEpoch = 1;
	ShaderRecordDX12 *ResolveActiveNamedShader( bool bPixel, int nDynamicIndex );
	// Exact-input transform cache: recomputed only when view/projection bytes differ.
	VMatrix m_CachedTransformView{}, m_CachedTransformProjection{}, m_CachedViewProjection{};
	Vector m_CachedCameraPosition{ 0.f, 0.f, 0.f };
	bool m_bCachedTransformValid = false, m_bCachedCameraValid = false;

	// Exact-input fog cache. Zero-initialized before filling so memcmp covers padding.
	struct FogInputsDX12
	{
		float start, end, z, density, camera[3], tone;
		int mode, passFog, hdr;
		unsigned char color[3];
		bool pixelFog, srgbWrite, gammaDisabled;
	};

	FogInputsDX12 m_LastFogInputs{};
	float m_FogVertexParams[4]{}, m_FogCameraParams[4]{}, m_FogPixelParams[4]{}, m_FogPixelColor[4]{};
	bool m_bFogOutputsValid = false;
	float m_flToneScaleGamma = 1.f;
	bool m_bToneScaleConstantValid = false;

	// Render-target descriptions. The reference pins the resource, so pointer equality cannot alias a new object.
	struct CachedResourceDescDX12
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		D3D12_RESOURCE_DESC desc{};

		const D3D12_RESOURCE_DESC &Get( ID3D12Resource *pResource )
		{
			if ( resource.Get() != pResource )
			{
				resource = pResource;
				desc = pResource->GetDesc();
			}
			return desc;
		}
	};

	CachedResourceDescDX12 m_TargetDescs[RenderTargetBindingDX12::kMaxColorTargets + 1];
	// Recorded blits name their RTV until replay, so blits rotate through a ring (see BlitTexture).
	static constexpr int kBlitRtvSlots = 64;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_pBlitRtvHeap;
	int m_nBlitRtvSlot = 0;
};

extern CShaderAPIDX12 *g_pShaderAPIDX12;
} // namespace shaderapidx12

#endif // SHADERAPI_DX12_H
