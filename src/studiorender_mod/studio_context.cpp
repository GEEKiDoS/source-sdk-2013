// Expose the studio ABI and capture producer-side draw state.
#include "studio_internal.h"

#include "../common/studio_draw_dx12.h"
#include "filesystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterialvar.h"
#include "tier1/tier1.h"
#include "tier1/utlmap.h"

#include <cfloat>

namespace studio
{
namespace
{
IMaterialSystem *s_pMaterials;
IMaterialSystem *s_pDefaultMaterials;
IMaterialSystemHardwareConfig *s_pHardwareConfig;
IStudioDataCache *s_pStudioDataCache;
IMDLCache *s_pModelCache;
IFileSystem *s_pFileSystem;
IStudioDrawDX12 *s_pStudioDraw;

const Vector kAmbientDirections[kAmbientFaces] = {
    { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

class CStudioRender final : public IStudioRender
{
public:
	CStudioRender() : m_Models( DefLessFunc( const studiohwdata_t * ) ) {}

	bool Connect( CreateInterfaceFn factory ) override;
	void Disconnect() override;
	void *QueryInterface( const char *pName ) override;
	InitReturnVal_t Init() override;
	void Shutdown() override;

	void BeginFrame() override;
	void EndFrame() override;
	void Mat_Stub( IMaterialSystem *pMatSys ) override;
	void UpdateConfig( const StudioRenderConfig_t &config ) override;
	void GetCurrentConfig( StudioRenderConfig_t &config ) override;
	bool LoadModel( studiohdr_t *pHdr, void *pVtx, studiohwdata_t *pHW ) override;
	void UnloadModel( studiohwdata_t *pHW ) override;
	void RefreshStudioHdr( studiohdr_t *pHdr, studiohwdata_t *pHW ) override;
	void SetEyeViewTarget( const studiohdr_t *, int, const Vector &target ) override;
	int GetNumAmbientLightSamples() override;
	const Vector *GetAmbientLightDirections() override;
	void SetAmbientLightColors( const Vector4D *pColors ) override;
	void SetAmbientLightColors( const Vector *pColors ) override;
	void SetLocalLights( int count, const LightDesc_t *pLights ) override;
	void SetViewState( const Vector &origin, const Vector &right, const Vector &up, const Vector &normal ) override;
	void LockFlexWeights( int count, float **ppWeights, float **ppDelayed ) override;
	void UnlockFlexWeights() override;
	matrix3x4_t *LockBoneMatrices( int count ) override;
	void UnlockBoneMatrices() override;
	int GetNumLODs( const studiohwdata_t &hw ) const override;
	float GetLODSwitchValue( const studiohwdata_t &hw, int lod ) const override;
	void SetLODSwitchValue( studiohwdata_t &hw, int lod, float value ) override;
	void SetColorModulation( const float *pColor ) override;
	void SetAlphaModulation( float alpha ) override;
	void DrawModel( DrawModelResults_t *pResults, const DrawModelInfo_t &info, matrix3x4_t *pBones,
	    float *pFlex, float *pDelayed, const Vector &origin, int flags ) override;
	void DrawModelStaticProp( const DrawModelInfo_t &info, const matrix3x4_t &modelToWorld, int flags ) override;
	void DrawStaticPropDecals( const DrawModelInfo_t &info, const matrix3x4_t &modelToWorld ) override;
	void DrawStaticPropShadows( const DrawModelInfo_t &info, const matrix3x4_t &modelToWorld, int flags ) override;
	void ForcedMaterialOverride( IMaterial *pMaterial, OverrideType_t type ) override;
	StudioDecalHandle_t CreateDecalList( studiohwdata_t *pHW ) override;
	void DestroyDecalList( StudioDecalHandle_t handle ) override;
	void AddDecal( StudioDecalHandle_t handle, studiohdr_t *, matrix3x4_t *pBones, const Ray_t &ray,
	    const Vector &up, IMaterial *pMaterial, float radius, int body, bool noPokethru, int maxLOD ) override;
	void ComputeLighting( const Vector *pAmbient, int count, LightDesc_t *pLights,
	    const Vector &point, const Vector &normal, Vector &lighting ) override;
	void ComputeLightingConstDirectional( const Vector *pAmbient, int count, LightDesc_t *pLights,
	    const Vector &point, const Vector &normal, Vector &lighting, float directionalAmount ) override;
	void AddShadow( IMaterial *pMaterial, void *pProxyData, FlashlightState_t *pFlashlight,
	    VMatrix *pWorldToTexture, ITexture *pDepth ) override;
	void ClearAllShadows() override;
	int ComputeModelLod( studiohwdata_t *pHW, float pixelWidth, float *pMetric ) override;
	void GetPerfStats( DrawModelResults_t *pResults, const DrawModelInfo_t &info, CUtlBuffer *pSpew ) const override;
	void GetTriangles( const DrawModelInfo_t &info, matrix3x4_t *pBones, GetTriangles_Output_t &out ) override;
	int GetMaterialList( studiohdr_t *pHdr, int count, IMaterial **ppMaterials ) override;
	int GetMaterialListFromBodyAndSkin( MDLHandle_t handle, int skin, int body, int count,
	    IMaterial **ppMaterials ) override;
	void DrawModelArray( const DrawModelInfo_t &info, int count, model_array_instance_t *pInstances,
	    int stride, int flags ) override;
	void GetMaterialOverride( IMaterial **ppMaterial, OverrideType_t *pType ) override;

private:
	CPreparedModel *FindModel( const studiohwdata_t *pHW ) const;
	int Skin( int skin ) const;
	CPreparedList SelectDrawList( const CPreparedModel &model, const DrawModelInfo_t &info, float pixels, float &metric );
	CStudioPacket DrawPacket( const CPreparedList &list, StudioOp op, int flags, const matrix3x4_t *pBones,
	    int boneCount, int instances, const Vector &origin, float pixels ) const;
	void SubmitProp( const DrawModelInfo_t &info, const matrix3x4_t &matrix, int flags, StudioOp op );
	void ApplyAmbient();
	void ApplyProxies( const CPreparedList &list, void *pEntity ) const;
	void *LockData( IMatRenderContext &ctx, int bytes );

	// The MDL cache publishes and withdraws hardware on the producer. Replay uses only retained generations.
	CUtlMap<const studiohwdata_t *, CPreparedModel *, int> m_Models;
	CStudioState m_State;
	CMatRenderDataReference m_ImmediateRenderData;
};

CStudioRender s_StudioRender;

void BindCallbacks()
{
	Materials().AddReleaseFunc( ReleaseStudioResources );
	Materials().AddRestoreFunc( RestoreStudioResources );
}

void UnbindCallbacks()
{
	Materials().RemoveRestoreFunc( RestoreStudioResources );
	Materials().RemoveReleaseFunc( ReleaseStudioResources );
}

void ResetResults( DrawModelResults_t &out )
{
	out.m_ActualTriCount = out.m_TextureMemoryBytes = out.m_NumHardwareBones = out.m_NumBatches = out.m_NumMaterials = 0;
	out.m_nLODUsed = out.m_flLODMetric = 0;
	out.m_Materials.RemoveAll();
}

void GetDecalLighting( CStudioPacket &draw, const DrawModelInfo_t &info, CStudioDecalLighting &lighting )
{
	if ( !draw.m_pDecals || !draw.m_StaticLighting ||
	    ( draw.m_Flags & ( STUDIORENDER_SHADOWDEPTHTEXTURE | STUDIORENDER_SSAODEPTHTEXTURE ) ) )
		return;
	for ( int i = 0; i < kAmbientFaces; ++i )
		lighting.m_AmbientCube[i] = info.m_vecAmbientCube[i];
	lighting.m_LocalLightCount = clamp( info.m_nLocalLightCount, 0, kLocalLights );
	for ( int i = 0; i < lighting.m_LocalLightCount; ++i )
		lighting.m_LocalLights[i] = info.m_LocalLightDescs[i];
	draw.m_pDecalLighting = &lighting;
}

bool CStudioRender::Connect( CreateInterfaceFn factory )
{
	s_pMaterials = static_cast<IMaterialSystem *>( factory( MATERIAL_SYSTEM_INTERFACE_VERSION, nullptr ) );
	s_pHardwareConfig = static_cast<IMaterialSystemHardwareConfig *>(
	    factory( MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr ) );
	s_pStudioDataCache = static_cast<IStudioDataCache *>( factory( STUDIO_DATA_CACHE_INTERFACE_VERSION, nullptr ) );
	s_pModelCache = static_cast<IMDLCache *>( factory( MDLCACHE_INTERFACE_VERSION, nullptr ) );
	s_pFileSystem = static_cast<IFileSystem *>( factory( FILESYSTEM_INTERFACE_VERSION, nullptr ) );
	if ( !s_pMaterials || !s_pHardwareConfig || !s_pStudioDataCache || !s_pModelCache || !s_pFileSystem )
	{
		Warning( "Studio renderer could not connect to the material system or model cache\n" );
		s_pFileSystem = nullptr;
		s_pModelCache = nullptr;
		s_pStudioDataCache = nullptr;
		s_pHardwareConfig = nullptr;
		s_pMaterials = nullptr;
		return false;
	}
	s_pDefaultMaterials = s_pMaterials;
	ConnectTier1Libraries( &factory, 1 );
	return true;
}

void CStudioRender::Disconnect()
{
	DisconnectTier1Libraries();
	s_pFileSystem = nullptr;
	s_pModelCache = nullptr;
	s_pStudioDataCache = nullptr;
	s_pHardwareConfig = nullptr;
	s_pDefaultMaterials = nullptr;
	s_pMaterials = nullptr;
}

void *CStudioRender::QueryInterface( const char *pName )
{
	return Sys_GetFactoryThis()( pName, nullptr );
}

InitReturnVal_t CStudioRender::Init()
{
	MathLib_Init( 2.2f, 2.2f, 0.0f, 2 );
	ConVar_Register();
	if ( CreateInterfaceFn factory = Sys_GetFactory( "shaderapidx12" ) )
		s_pStudioDraw = static_cast<IStudioDrawDX12 *>( factory( STUDIO_DRAW_DX12_INTERFACE_VERSION, nullptr ) );
	InitStudioQueue();
	InitStudioResources();
	BindCallbacks();
	return INIT_OK;
}

void CStudioRender::Shutdown()
{
	m_ImmediateRenderData.Release();
	Materials().AllowThreading( false, -1 );
	const MaterialLock_t lock = Materials().Lock();
	SubmitClearStudioShadows();
	ShutdownStudioQueue();
	Materials().Unlock( lock );
	StopPropLodWorker();
	UnbindCallbacks();
	ShutdownStudioResources();
	ConVar_Unregister();
	FOR_EACH_MAP_FAST( m_Models, i )
	{
		CPreparedModel &model = *m_Models[i];
		ReleaseModel( model );
	}
	m_Models.Purge();
	s_pStudioDraw = nullptr;
}

void CStudioRender::BeginFrame()
{
	SubmitStudioFrame( true );
}

void CStudioRender::EndFrame()
{
	SubmitStudioFrame( false );
	m_ImmediateRenderData.Release();
}

void CStudioRender::Mat_Stub( IMaterialSystem *pMatSys )
{
	if ( pMatSys == s_pMaterials )
		return;
	m_ImmediateRenderData.Release();
	const bool allowed = Materials().AllowThreading( false, -1 );
	SubmitClearStudioShadows();
	UnbindCallbacks();
	ShutdownStudioResources();
	Materials().AllowThreading( allowed, -1 );
	s_pMaterials = pMatSys;
	InitStudioResources();
	BindCallbacks();
}

void CStudioRender::UpdateConfig( const StudioRenderConfig_t &config )
{
	m_State.m_Config = config;
}

void CStudioRender::GetCurrentConfig( StudioRenderConfig_t &config )
{
	config = m_State.m_Config;
}

CPreparedModel *CStudioRender::FindModel( const studiohwdata_t *pHW ) const
{
	const int index = m_Models.Find( pHW );
	return index == m_Models.InvalidIndex() ? nullptr : m_Models[index];
}

bool CStudioRender::LoadModel( studiohdr_t *pHdr, void *pVtx, studiohwdata_t *pHW )
{
	Assert( ThreadInMainThread() && !FindModel( pHW ) );
	*pHW = {};
	auto *pModel = new CPreparedModel;
	pModel->m_pMeshOwner = s_pMaterials;
	pModel->m_pNativeDraw = StudioDrawDX12();
	if ( !BuildModel( *pHdr, pVtx, *pHW, *pModel ) )
	{
		ReleaseModel( *pModel );
		*pHW = {};
		return false;
	}
	pModel->m_Hardware = *pHW;
	m_Models.Insert( pHW, pModel );
	ScheduleModelPropLods( *pModel );
	return true;
}

void CStudioRender::UnloadModel( studiohwdata_t *pHW )
{
	Assert( ThreadInMainThread() );
	const int index = m_Models.Find( pHW );
	if ( index != m_Models.InvalidIndex() )
	{
		CPreparedModel &model = *m_Models[index];
		m_Models.RemoveAt( index );
		CancelModelPropLods( model );
		*pHW = {};
		RetireModel( model );
	}
}

void CStudioRender::RefreshStudioHdr( studiohdr_t *pHdr, studiohwdata_t *pHW )
{
	if ( const CPreparedModel *pModel = FindModel( pHW ) )
		RefreshModelHeader( *pHdr, *pModel );
}

void CStudioRender::SetEyeViewTarget( const studiohdr_t *, int, const Vector &target )
{
	m_State.m_EyeTarget = target;
}

int CStudioRender::GetNumAmbientLightSamples()
{
	return kAmbientFaces;
}

const Vector *CStudioRender::GetAmbientLightDirections()
{
	return kAmbientDirections;
}

void CStudioRender::ApplyAmbient()
{
	CMatRenderContextPtr ctx( &Materials() );
	ctx->SetAmbientLightCube( m_State.m_AmbientCube );
}

void CStudioRender::SetAmbientLightColors( const Vector4D *pColors )
{
	for ( int i = 0; i < kAmbientFaces; ++i )
		m_State.m_AmbientCube[i] = pColors[i];
	ApplyAmbient();
}

void CStudioRender::SetAmbientLightColors( const Vector *pColors )
{
	for ( int i = 0; i < kAmbientFaces; ++i )
		m_State.m_AmbientCube[i].Init( pColors[i].x, pColors[i].y, pColors[i].z, 1 );
	ApplyAmbient();
}

void CStudioRender::SetLocalLights( int count, const LightDesc_t *pLights )
{
	m_State.m_LocalLightCount = clamp( count, 0, kLocalLights );
	for ( int i = 0; i < m_State.m_LocalLightCount; ++i )
		m_State.m_LocalLights[i] = pLights[i];
	for ( int i = m_State.m_LocalLightCount; i < kLocalLights; ++i )
		m_State.m_LocalLights[i] = LightDesc_t{};

	CMatRenderContextPtr ctx( &Materials() );
	if ( m_State.m_Config.bSoftwareLighting || !m_State.m_LocalLightCount )
		ctx->DisableAllLocalLights();
	else
	{
		const int slots = MIN( kLocalLights, HardwareConfig().MaxNumLights() );
		for ( int i = 0; i < slots; ++i )
			ctx->SetLight( i, m_State.m_LocalLights[i] );
	}
}

void CStudioRender::SetViewState( const Vector &origin, const Vector &right, const Vector &up, const Vector &normal )
{
	m_State.m_ViewOrigin = origin;
	m_State.m_ViewRight = right;
	m_State.m_ViewUp = up;
	m_State.m_ViewNormal = normal;
}

void *CStudioRender::LockData( IMatRenderContext &ctx, int bytes )
{
	if ( !ctx.GetCallQueue() )
		m_ImmediateRenderData.Lock( &ctx );
	void *pData = ctx.LockRenderData( bytes );
	if ( !pData )
		Error( "Studio frame render-data pool exhausted\n" );
	ctx.UnlockRenderData( pData );
	return pData;
}

void CStudioRender::LockFlexWeights( int count, float **ppWeights, float **ppDelayed )
{
	if ( !count )
	{
		*ppWeights = nullptr;
		if ( ppDelayed )
			*ppDelayed = nullptr;
		return;
	}
	CMatRenderContextPtr ctx( &Materials() );
	const int bytes = count * static_cast<int>( sizeof( float ) );
	const int total = ppDelayed ? 2 * bytes : bytes;
	float *pWeights = static_cast<float *>( LockData( *ctx, total ) );
	V_memset( pWeights, 0, total );
	*ppWeights = pWeights;
	if ( ppDelayed )
		*ppDelayed = pWeights + count;
}

// The caller's writes end here. The material frame owns the spans, including the draw following the unlock.
void CStudioRender::UnlockFlexWeights() {}

matrix3x4_t *CStudioRender::LockBoneMatrices( int count )
{
	CMatRenderContextPtr ctx( &Materials() );
	return static_cast<matrix3x4_t *>( LockData( *ctx, count * static_cast<int>( sizeof( matrix3x4_t ) ) ) );
}

void CStudioRender::UnlockBoneMatrices() {}

int CStudioRender::GetNumLODs( const studiohwdata_t &hw ) const
{
	return hw.m_NumLODs;
}

float CStudioRender::GetLODSwitchValue( const studiohwdata_t &hw, int lod ) const
{
	return hw.m_pLODs[lod].m_SwitchPoint;
}

void CStudioRender::SetLODSwitchValue( studiohwdata_t &hw, int lod, float value )
{
	hw.m_pLODs[lod].m_SwitchPoint = value;
}

void CStudioRender::SetColorModulation( const float *pColor )
{
	m_State.m_Color.Init( pColor[0], pColor[1], pColor[2] );
}

void CStudioRender::SetAlphaModulation( float alpha )
{
	m_State.m_Alpha = alpha;
}

int CStudioRender::Skin( int skin ) const
{
	return m_State.m_Config.skin > 0 ? m_State.m_Config.skin : skin;
}

CPreparedList CStudioRender::SelectDrawList( const CPreparedModel &model, const DrawModelInfo_t &info,
    float pixels, float &metric )
{
	int lod = info.m_Lod;
	metric = 0;
	studiohwdata_t &hw = *info.m_pHardwareData;
	int last = hw.m_NumLODs - 1;
	if ( lod == USESHADOWLOD )
		lod = last;
	else if ( lod == -1 )
	{
		lod = ComputeModelLod( &hw, pixels, &metric );
		if ( last > hw.m_RootLOD && ( model.m_Flags & STUDIOHDR_FLAGS_HASSHADOWLOD ) )
			--last;
	}
	return SelectList( model, clamp( lod, hw.m_RootLOD, last ), info.m_Body, Skin( info.m_Skin ) );
}

CStudioPacket CStudioRender::DrawPacket( const CPreparedList &list, StudioOp op, int flags,
    const matrix3x4_t *pBones, int boneCount, int instances, const Vector &origin, float pixels ) const
{
	CStudioPacket draw{};
	draw.m_Op = op;
	draw.m_List = list;
	draw.m_State = m_State;
	draw.m_Flags = flags;
	draw.m_pBones = pBones;
	draw.m_BoneCount = boneCount;
	draw.m_InstanceCount = instances;
	draw.m_Origin = origin;
	draw.m_PixelWidth = pixels;
	return draw;
}

void CStudioRender::ApplyProxies( const CPreparedList &list, void *pEntity ) const
{
	if ( IMaterial *pOverride = m_State.m_pForcedMaterial )
	{
		if ( m_State.m_OverrideType == OVERRIDE_NORMAL && pOverride->HasProxy() )
			pOverride->CallBindProxy( pEntity );
		return;
	}

	const auto &model = *list.m_pModel;
	auto **ppSeen = static_cast<IMaterial **>( stackalloc( sizeof( IMaterial * ) * model.m_MaterialSlotCount ) );
	int seenCount = 0;
	for ( int i = 0; i < model.m_BodyParts.Count(); ++i )
	{
		const CStudioRange range = list.Strips( i );
		for ( int s = range.m_First; s < range.m_First + range.m_Count; ++s )
		{
			IMaterial *pMaterial = list.Material( model.m_Strips[s].m_MaterialSlot );
			if ( !pMaterial || !pMaterial->HasProxy() )
				continue;
			int j = 0;
			while ( j < seenCount && ppSeen[j] != pMaterial )
				++j;
			if ( j == seenCount )
			{
				ppSeen[seenCount++] = pMaterial;
				pMaterial->CallBindProxy( pEntity );
			}
		}
	}
}

void CStudioRender::DrawModel( DrawModelResults_t *pResults, const DrawModelInfo_t &info, matrix3x4_t *pBones,
    float *pFlex, float *pDelayed, const Vector &origin, int flags )
{
	if ( pResults )
		ResetResults( *pResults );
	const CPreparedModel *pModel = FindModel( info.m_pHardwareData );
	if ( !pModel || !pBones )
		return;

	CMatRenderContextPtr ctx( &Materials() );
	const float pixels = info.m_Lod == -1 ? ctx->ComputePixelWidthOfSphere( origin, 0.5f ) : 0;
	float metric;
	const auto list = SelectDrawList( *pModel, info, pixels, metric );
	const bool accurate = ( flags & STUDIORENDER_DRAW_ACCURATETIME ) != 0;
	MaterialLock_t lock = 0;
	if ( accurate )
	{
		ctx.SafeRelease();
		lock = Materials().Lock();
		Materials().Flush( true );
		ctx = Materials().GetRenderContext();
	}
	if ( pResults )
		pResults->m_RenderTime.Start();

	auto draw = DrawPacket( list, StudioOp::DrawModel, flags, pBones, pModel->m_InverseBinds.Count(), 1, origin, pixels );
	draw.m_HitboxSet = info.m_HitboxSet;
	draw.m_pFlexWeights = pFlex;
	draw.m_pFlexDelayedWeights = pDelayed;
	draw.m_FlexCount = pModel->m_FlexCount;
	draw.m_pDecals = reinterpret_cast<CStudioDecalHandle *>( info.m_Decals );
	draw.m_StaticLighting = info.m_bStaticLighting;
	CStudioDecalLighting decalLighting{};
	GetDecalLighting( draw, info, decalLighting );
	if ( ctx->GetCallQueue() || ( accurate && Materials().GetThreadMode() != MATERIAL_SINGLE_THREADED ) )
		ApplyProxies( list, info.m_pClientEntity );
	else
		draw.m_pImmediateProxyData = info.m_pClientEntity;
	SubmitDraw( *ctx, draw, info.m_pColorMeshes, 0 );

	if ( accurate )
	{
		ctx.SafeRelease();
		Materials().Flush( true );
		Materials().Unlock( lock );
	}
	if ( pResults )
	{
		pResults->m_RenderTime.End();
		if ( flags & ( STUDIORENDER_DRAW_GET_PERF_STATS | STUDIORENDER_GENERATE_STATS ) )
			studio::GetPerfStats( *pResults, list, nullptr, m_State.m_pForcedMaterial );
		pResults->m_nLODUsed = list.m_Lod;
		pResults->m_flLODMetric = static_cast<int>( metric );
	}
}

void CStudioRender::SubmitProp( const DrawModelInfo_t &info, const matrix3x4_t &matrix, int flags, StudioOp op )
{
	const CPreparedModel *pModel = FindModel( info.m_pHardwareData );
	if ( !pModel )
		return;
	CMatRenderContextPtr ctx( &Materials() );
	Vector origin;
	MatrixGetColumn( matrix, 3, origin );
	const float pixels = ctx->ComputePixelWidthOfSphere( origin, 0.5f );
	float metric;
	const auto list = SelectDrawList( *pModel, info, pixels, metric );
	auto draw = DrawPacket( list, op, flags, &matrix, 1, 1, origin, pixels );
	if ( op != StudioOp::DrawShadows )
		draw.m_pDecals = reinterpret_cast<CStudioDecalHandle *>( info.m_Decals );
	CStudioDecalLighting decalLighting{};
	if ( op == StudioOp::DrawStaticProp )
	{
		draw.m_StaticLighting = info.m_bStaticLighting;
		GetDecalLighting( draw, info, decalLighting );
		if ( ctx->GetCallQueue() )
			ApplyProxies( list, info.m_pClientEntity );
		else
			draw.m_pImmediateProxyData = info.m_pClientEntity;
	}
	SubmitDraw( *ctx, draw, info.m_pColorMeshes, 0 );
}

void CStudioRender::DrawModelStaticProp( const DrawModelInfo_t &info, const matrix3x4_t &modelToWorld, int flags )
{
	SubmitProp( info, modelToWorld, flags, StudioOp::DrawStaticProp );
}

void CStudioRender::DrawStaticPropDecals( const DrawModelInfo_t &info, const matrix3x4_t &modelToWorld )
{
	SubmitProp( info, modelToWorld, 0, StudioOp::DrawDecals );
}

void CStudioRender::DrawStaticPropShadows( const DrawModelInfo_t &info, const matrix3x4_t &modelToWorld, int flags )
{
	SubmitProp( info, modelToWorld, flags, StudioOp::DrawShadows );
}

void CStudioRender::ForcedMaterialOverride( IMaterial *pMaterial, OverrideType_t type )
{
	m_State.m_pForcedMaterial = pMaterial;
	m_State.m_OverrideType = type;
}

StudioDecalHandle_t CStudioRender::CreateDecalList( studiohwdata_t *pHW )
{
	CPreparedModel *pModel = FindModel( pHW );
	if ( !pModel )
		return STUDIORENDER_DECAL_INVALID;
	AddModelRef( *pModel );
	auto *pHandle = new CStudioDecalHandle;
	pHandle->m_pModel = pModel;
	pHandle->m_pList = CreateDecalStorage( *pModel );
	return reinterpret_cast<StudioDecalHandle_t>( pHandle );
}

void CStudioRender::DestroyDecalList( StudioDecalHandle_t handle )
{
	if ( handle != STUDIORENDER_DECAL_INVALID )
		SubmitDestroyDecalList( *reinterpret_cast<CStudioDecalHandle *>( handle ) );
}

void CStudioRender::AddDecal( StudioDecalHandle_t handle, studiohdr_t *, matrix3x4_t *pBones, const Ray_t &ray,
    const Vector &up, IMaterial *pMaterial, float radius, int body, bool noPokethru, int maxLOD )
{
	if ( handle == STUDIORENDER_DECAL_INVALID )
		return;
	auto *pHandle = reinterpret_cast<CStudioDecalHandle *>( handle );
	const auto &model = *pHandle->m_pModel;
	bool found;
	IMaterialVar *pModelMaterial = pMaterial->FindVar( "$modelmaterial", &found, false );
	if ( found )
	{
		IMaterial *pSpecific = Materials().FindMaterial( pModelMaterial->GetStringValue(), TEXTURE_GROUP_DECAL, false );
		if ( !IsErrorMaterial( pSpecific ) )
			pMaterial = pSpecific;
	}
	const CStudioDecalProjection projection{ ray, up, pMaterial, radius, maxLOD, noPokethru };
	const auto list = SelectList( model, model.m_Hardware.m_RootLOD, body, Skin( 0 ) );
	auto draw = DrawPacket( list, StudioOp::AddDecal, 0, pBones, model.m_InverseBinds.Count(), 1, ray.m_Start, 0 );
	draw.m_pDecals = pHandle;
	draw.m_pProjection = &projection;
	SubmitDraw( draw );
}

void CStudioRender::ComputeLighting( const Vector *pAmbient, int count, LightDesc_t *pLights,
    const Vector &point, const Vector &normal, Vector &lighting )
{
	ComputeLightingConstDirectional( pAmbient, count, pLights, point, normal, lighting, -FLT_MAX );
}

void CStudioRender::ComputeLightingConstDirectional( const Vector *pAmbient, int count, LightDesc_t *pLights,
    const Vector &point, const Vector &normal, Vector &lighting, float directionalAmount )
{
	if ( m_State.m_Config.fullbright )
		lighting.Init( 1, 1, 1 );
	else
		studio::ComputeLighting( pAmbient, count, pLights, point, normal, lighting, directionalAmount );
}

void CStudioRender::AddShadow( IMaterial *pMaterial, void *pProxyData, FlashlightState_t *pFlashlight,
    VMatrix *pWorldToTexture, ITexture *pDepth )
{
	CStudioShadow shadow{};
	shadow.m_pMaterial = pMaterial;
	shadow.m_IsFlashlight = pFlashlight != nullptr;
	shadow.m_pDepthTexture = pDepth;
	if ( pFlashlight )
		shadow.m_Flashlight = *pFlashlight;
	else
		shadow.m_Flashlight.m_pSpotlightTexture = nullptr;
	if ( pWorldToTexture )
		shadow.m_WorldToTexture = *pWorldToTexture;
	else
		shadow.m_WorldToTexture.Identity();
	SubmitStudioShadow( shadow, pProxyData );
}

void CStudioRender::ClearAllShadows()
{
	SubmitClearStudioShadows();
}

int CStudioRender::ComputeModelLod( studiohwdata_t *pHW, float pixelWidth, float *pMetric )
{
	const float metric = pHW->LODMetric( pixelWidth );
	if ( pMetric )
		*pMetric = metric;
	return MAX( pHW->m_RootLOD, pHW->GetLODForMetric( metric ) );
}

void CStudioRender::GetPerfStats( DrawModelResults_t *pResults, const DrawModelInfo_t &info, CUtlBuffer *pSpew ) const
{
	ResetResults( *pResults );
	if ( const auto *pModel = FindModel( info.m_pHardwareData ) )
	{
		const auto list = SelectList( *pModel, info.m_Lod, info.m_Body, Skin( info.m_Skin ) );
		studio::GetPerfStats( *pResults, list, pSpew, m_State.m_pForcedMaterial );
		pResults->m_nLODUsed = list.m_Lod;
	}
}

void CStudioRender::GetTriangles( const DrawModelInfo_t &info, matrix3x4_t *pBones, GetTriangles_Output_t &out )
{
	out.m_MaterialBatches.RemoveAll();
	if ( const auto *pModel = FindModel( info.m_pHardwareData ) )
		studio::GetTriangles( SelectList( *pModel, info.m_Lod, info.m_Body, Skin( info.m_Skin ) ), pBones, out );
}

int CStudioRender::GetMaterialList( studiohdr_t *pHdr, int count, IMaterial **ppMaterials )
{
	return pHdr ? studio::GetMaterialList( *pHdr, count, ppMaterials ) : 0;
}

int CStudioRender::GetMaterialListFromBodyAndSkin( MDLHandle_t handle, int skin, int body, int count,
    IMaterial **ppMaterials )
{
	if ( const auto *pModel = FindModel( ModelCache().GetHardwareData( handle ) ) )
	{
		const auto list = SelectList( *pModel, pModel->m_Hardware.m_RootLOD, body, Skin( skin ) );
		return studio::GetMaterialList( list, count, ppMaterials );
	}
	return 0;
}

void CStudioRender::DrawModelArray( const DrawModelInfo_t &info, int count, model_array_instance_t *pInstances,
    int stride, int flags )
{
	const CPreparedModel *pModel = FindModel( info.m_pHardwareData );
	if ( !pModel || count <= 0 )
		return;
	const int bones = pModel->m_InverseBinds.Count();
	if ( stride < bones * static_cast<int>( sizeof( matrix3x4_t ) ) )
	{
		AssertMsg( false, "Studio array stride does not cover the model pose" );
		return;
	}
	CMatRenderContextPtr ctx( &Materials() );
	Vector origin;
	MatrixGetColumn( pInstances->modelToWorld, 3, origin );
	const float pixels = ctx->ComputePixelWidthOfSphere( origin, 0.5f );
	float metric;
	const auto list = SelectDrawList( *pModel, info, pixels, metric );
	auto draw = DrawPacket( list, StudioOp::DrawArray, flags, &pInstances->modelToWorld, bones, count, origin, pixels );
	if ( ctx->GetCallQueue() )
		ApplyProxies( list, info.m_pClientEntity );
	else
		draw.m_pImmediateProxyData = info.m_pClientEntity;
	SubmitDraw( *ctx, draw, nullptr, static_cast<size_t>( stride ) );
}

void CStudioRender::GetMaterialOverride( IMaterial **ppMaterial, OverrideType_t *pType )
{
	*ppMaterial = m_State.m_pForcedMaterial;
	*pType = m_State.m_OverrideType;
}

} // namespace

IMaterialSystem &Materials()
{
	return *s_pMaterials;
}

IMaterialSystemHardwareConfig &HardwareConfig()
{
	return *s_pHardwareConfig;
}

IStudioDataCache &StudioDataCache()
{
	return *s_pStudioDataCache;
}

IMDLCache &ModelCache()
{
	return *s_pModelCache;
}

IFileSystem &FileSystem()
{
	return *s_pFileSystem;
}

IStudioDrawDX12 *StudioDrawDX12()
{
	return s_pMaterials == s_pDefaultMaterials ? s_pStudioDraw : nullptr;
}
} // namespace studio

using studio::CStudioRender;
EXPOSE_SINGLE_INTERFACE_GLOBALVAR(
    CStudioRender, IStudioRender, STUDIO_RENDER_INTERFACE_VERSION, studio::s_StudioRender );
