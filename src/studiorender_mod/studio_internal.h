// Prepared studio geometry and immutable producer-to-recording-owner packets.
#pragma once

#include "cmodel.h"
#include "istudiorender.h"
#include "mathlib/lightdesc.h"
#include "mathlib/vmatrix.h"
#include "tier0/threadtools.h"

class IFileSystem;
class IStudioDrawDX12;
class IMaterialSystemHardwareConfig;
struct CStudioIndexRange;
struct CStudioPropDrawCounts;

namespace studio
{
constexpr int kAmbientFaces = 6;
constexpr int kLocalLights = 4;
constexpr int kPaletteBones = 53;

struct CStudioRange
{
	int m_First;
	int m_Count;
};

struct CPreparedVertex
{
	Vector m_Position, m_Normal;
	Vector4D m_Tangent;
	Vector2D m_TexCoord;
	float m_BoneWeights[3];
	unsigned char m_Bones[3];
	unsigned char m_BoneCount;
};

struct CPreparedSkinVertex
{
	float m_Weights[3];
	unsigned char m_Slots[3];
};

struct CPreparedFlexDelta
{
	short m_Delta[7]; // Fixed-point XYZ position, wrinkle, XYZ normal.
	unsigned short m_Vertex;
	unsigned char m_Speed, m_Side;
};

struct CPreparedFlex
{
	CStudioRange m_Deltas;
	int m_Weight, m_PairWeight;
	float m_Target[4];
};

struct CPreparedEye
{
	int m_Bone, m_MaterialSlot;
	Vector m_Origin, m_Up, m_Forward;
	float m_ZOffset, m_Radius, m_IrisScale;
	int m_UpperFlex[3], m_LowerFlex[3], m_UpperLid, m_LowerLid;
	float m_UpperTarget[3], m_LowerTarget[3];
	bool m_NonFACS;
};

struct CPreparedMouth
{
	int m_Bone, m_Flex;
	Vector m_Forward;
};

struct CPreparedMesh
{
	CStudioRange m_Vertices, m_Flexes;
	int m_MaterialSlot, m_Eye;
	int m_LodVertexCount[MAX_NUM_LODS];
};

struct CPreparedSubmodel
{
	CStudioRange m_Meshes, m_Eyes;
};

struct CPreparedBodyPart
{
	CStudioRange m_Submodels;
	int m_Base;
};

struct CPreparedHitbox
{
	int m_Bone;
	Vector m_Min, m_Max;
};

struct CPreparedStrip
{
	IMesh *m_pMesh;
	VertexFormat_t m_VertexFormat;
	MaterialPrimitiveType_t m_Primitive;
	int m_FirstIndex, m_IndexCount;
	int m_Mesh, m_Group, m_ColorMeshID, m_MaterialSlot, m_Flags, m_BoneWeights;
	CStudioRange m_Palette;       // local hardware slot -> unsigned global bone
	CStudioRange m_VertexRemap;   // draw vertex -> source mesh vertex
	CStudioRange m_SourceIndices; // triangle list in draw-vertex indices, for CPU consumers
	bool m_OriginalColorLayout;
	bool m_StreamFlex;
};

inline bool IsRigidPropRange( const CPreparedStrip &strip )
{
	return ( strip.m_Flags & MESHGROUP_IS_HWSKINNED ) &&
	    !( strip.m_Flags & ( MESHGROUP_IS_FLEXED | MESHGROUP_IS_DELTA_FLEXED ) ) &&
	    strip.m_BoneWeights == 0 && strip.m_Primitive == MATERIAL_TRIANGLES;
}

struct CPreparedLod
{
	CStudioRange m_SubmodelStrips; // one range per submodel, in model order
	CStudioRange m_SkinMaterials;  // equally sized material-slot tables, one per skin
	CStudioRange m_PoseBones;      // global bone indices needed by this LOD
};

struct CStudioFlexVertex
{
	Vector m_Position, m_Normal;
	Vector4D m_Tangent;
};

// Padded model-space rows for SIMD accumulation; tangent W retains its original handedness.
struct CStudioFlexResult
{
	Vector4D m_Position, m_Normal, m_Tangent;
};

struct CStudioFlexOffset
{
	float m_Data[8]; // Same layout as the packed delta, with an unused last lane.
};

struct CStudioEyeState
{
	Vector m_Origin, m_Forward, m_Up, m_Right;
	Vector4D m_IrisU, m_IrisV, m_GlintU, m_GlintV;
};

struct CStudioScratch
{
	// Model-sized storage, allocated at admission. Only the recording owner mutates it after publication.
	CUtlVector<matrix3x4_t> m_Pose;
	CUtlVector<CStudioFlexResult> m_FlexVertices;
	CUtlVector<CStudioFlexVertex> m_TransientVertices;
	CUtlVector<CStudioFlexOffset> m_FlexOffsets;
	CUtlVector<float> m_FlexWeights, m_FlexDelayedWeights;
	CUtlVector<CStudioEyeState> m_Eyes;
	CUtlVector<unsigned> m_FlexMeshEpoch, m_FlexVertexEpoch, m_EyeEpoch;
	CUtlVector<unsigned short> m_FlexTouched;
	CUtlVector<int> m_FlexTouchedCount;
	unsigned m_FaceEpoch = 0;
	Vector m_MouthInward;
	float m_MouthIllumination = 0, m_MouthGammaIllumination = 0;
	int m_FlexedMesh = -1;
	// The immediate material context keeps this pose until another studio instance or debug axes overwrite it.
	int m_LoadedBoneWeights = -1;
	int m_LoadedPaletteFirst = -1, m_LoadedPaletteCount = -1;
	int m_LoadedRigidBone = -1;
	bool m_LoadedSoftwarePose = false;
};

struct CPropLodGeneration;
struct CPreparedPropLods;

struct CPreparedModel
{
	CPreparedModel() = default;
	~CPreparedModel();
	CPreparedModel( const CPreparedModel & ) = delete;
	CPreparedModel &operator=( const CPreparedModel & ) = delete;

	mutable CInterlockedInt m_Refs{ 1 };
	// Owns the SDK tree. The engine's studiohwdata_t is a copy of these published fields, not an owner.
	studiohwdata_t m_Hardware{};
	IMaterialSystem *m_pMeshOwner = nullptr;
	IStudioDrawDX12 *m_pNativeDraw = nullptr;
	CPropLodGeneration *m_pAutoLod = nullptr;
	int m_Flags = 0;
	int m_MaterialSlotCount = 0, m_SkinCount = 0, m_ColorMeshCount = 0, m_FlexCount = 0;
	float m_FlexScale = 0;
	CUtlVector<CPreparedLod> m_Lods;
	CUtlVector<CPreparedBodyPart> m_BodyParts;
	CUtlVector<CPreparedSubmodel> m_Submodels;
	CUtlVector<CStudioRange> m_SubmodelStrips;
	CUtlVector<CPreparedStrip> m_Strips;
	CUtlVector<IMaterial *> m_SkinMaterials;
	CUtlVector<CPreparedMesh> m_Meshes;
	CUtlVector<CPreparedVertex> m_Vertices;
	CUtlVector<unsigned short> m_VertexRemap, m_SourceIndices;
	// Both are indexed by the strip's draw-vertex remap, not by its source mesh vertex.
	CUtlVector<unsigned short> m_ColorVertexRemap;
	CUtlVector<CPreparedSkinVertex> m_SkinVertices;
	CUtlVector<unsigned char> m_Palettes, m_PoseBones;
	CUtlVector<matrix3x4_t> m_InverseBinds;
	CUtlVector<short> m_BoneParents;
	CUtlVector<CStudioRange> m_HitboxSets;
	CUtlVector<CPreparedHitbox> m_Hitboxes;
	CUtlVector<CPreparedFlex> m_Flexes;
	CUtlVector<CPreparedFlexDelta> m_FlexDeltas;
	CUtlVector<CPreparedEye> m_Eyes;
	CPreparedMouth m_Mouth{ -1, -1, Vector( 0, 0, 0 ) };
	mutable CStudioScratch m_Scratch;
};

struct CPreparedList
{
	const CPreparedModel *m_pModel;
	int m_Lod, m_Body, m_Skin;

	int Submodel( int bodyPart ) const;
	CStudioRange Strips( int bodyPart ) const;
	IMaterial *Material( int materialSlot ) const;
};

struct CStudioState
{
	StudioRenderConfig_t m_Config{};
	Vector m_EyeTarget{ 0, 0, 0 };
	Vector m_ViewOrigin{ 0, 0, 0 }, m_ViewRight{ 0, 0, 0 }, m_ViewUp{ 0, 0, 0 }, m_ViewNormal{ 0, 0, 0 };
	Vector m_Color{ 1, 1, 1 };
	float m_Alpha = 1;
	IMaterial *m_pForcedMaterial = nullptr;
	OverrideType_t m_OverrideType = OVERRIDE_NORMAL;
	Vector4D m_AmbientCube[kAmbientFaces]{
		{ 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }
	};
	LightDesc_t m_LocalLights[kLocalLights]{};
	int m_LocalLightCount = 0;
};

struct CStudioColorMesh
{
	IMesh *m_pMesh;
	int m_OffsetInBytes, m_VertexCount;
	ITexture *m_pLightmap;
};

struct CStudioDecalList;

struct CStudioDecalHandle
{
	CInterlockedInt m_Refs{ 1 };
	CPreparedModel *m_pModel;       // stable generation retained through ordered destruction
	CStudioDecalList *m_pList;       // recording-owner data
};

struct CStudioDecalProjection
{
	Ray_t m_Ray;
	Vector m_Up;
	IMaterial *m_pMaterial;        // already resolved through $modelmaterial
	float m_Radius;
	int m_MaxLOD;
	bool m_NoPokethru;
};

struct CStudioDecalLighting
{
	Vector m_AmbientCube[kAmbientFaces];
	LightDesc_t m_LocalLights[kLocalLights];
	int m_LocalLightCount;
};

struct CStudioShadow
{
	IMaterial *m_pMaterial;
	void *m_pImmediateProxyData; // projected bind data, never stored in a queued command
	FlashlightState_t m_Flashlight;
	VMatrix m_WorldToTexture;
	ITexture *m_pDepthTexture;
	bool m_IsFlashlight;
};

enum class StudioOp : unsigned char
{
	DrawModel,
	DrawStaticProp,
	DrawArray,
	DrawDecals,
	DrawShadows,
	AddDecal,
};

struct CStudioPacket
{
	StudioOp m_Op;
	CPreparedList m_List;
	CStudioState m_State;
	int m_Flags, m_HitboxSet;
	const matrix3x4_t *m_pBones; // flat instance-major rows, m_BoneCount matrices per instance
	int m_BoneCount, m_InstanceCount;
	const float *m_pFlexWeights, *m_pFlexDelayedWeights;
	int m_FlexCount;
	CStudioDecalHandle *m_pDecals;
	const CStudioColorMesh *m_pColors; // indexed by selected strip's m_ColorMeshID; other entries are empty
	const CStudioDecalProjection *m_pProjection;
	const CStudioDecalLighting *m_pDecalLighting;
	void *m_pImmediateProxyData; // synchronous bind only; queued packets always store null
	Vector m_Origin;
	float m_PixelWidth; // submitting view; arrays compute per-instance width from current view on replay
	bool m_StaticLighting;
};

// App-system dependencies; access on the producer or current recording owner only.
IMaterialSystem &Materials();
IMaterialSystemHardwareConfig &HardwareConfig();
IStudioDataCache &StudioDataCache();
IMDLCache &ModelCache();
IFileSystem &FileSystem();
IStudioDrawDX12 *StudioDrawDX12();

// Loader owns the SDK layout, mesh/material resources and all CPU data that outlives MDL/VVD residency.
bool BuildModel( studiohdr_t &hdr, const void *pVtx, studiohwdata_t &hw, CPreparedModel &out );
void ScheduleModelPropLods( CPreparedModel &model );
void CancelModelPropLods( const CPreparedModel &model );
void DestroyModelPropLods( IMatRenderContext &ctx, CPropLodGeneration *pGeneration );
void StopPropLodWorker();
void BeginPropLodFrame( IMatRenderContext &ctx );
const CPreparedPropLods *GetPropLods( const CPreparedModel &model, int strip, bool alphaTested, float &maxError );
const CStudioIndexRange *SelectPropLod( IMatRenderContext &ctx, const CPreparedPropLods &lods,
    float maxError, const matrix3x4_t &modelToWorld, float pixels );
void RecordPropLodDraws( int authoredIndices, const CStudioPropDrawCounts &counts );
void RefreshModelHeader( studiohdr_t &hdr, const CPreparedModel &model );
CPreparedList SelectList( const CPreparedModel &model, int lod, int body, int skin );
void GetPerfStats( DrawModelResults_t &out, const CPreparedList &list, CUtlBuffer *pSpew,
	IMaterial *pForcedMaterial = nullptr );
void GetTriangles( const CPreparedList &list, const matrix3x4_t *pBones, GetTriangles_Output_t &out );
int GetMaterialList( const CPreparedList &list, int count, IMaterial **ppMaterials );
int GetMaterialList( const studiohdr_t &hdr, int count, IMaterial **ppMaterials );

void InitStudioQueue();
void ShutdownStudioQueue();
void AddModelRef( const CPreparedModel &model );
void ReleaseModel( const CPreparedModel &model );
void RetireModel( CPreparedModel &model );
void SubmitDraw( const CStudioPacket &packet );
void SubmitDraw( IMatRenderContext &ctx, CStudioPacket &draw, const ColorMeshInfo_t *pColors, size_t stride );
void ReplayDraw( IMatRenderContext &ctx, const CStudioPacket &draw );
void SubmitStudioFrame( bool begin );
void SubmitStudioShadow( CStudioShadow &shadow, void *pProxyData );
void SubmitClearStudioShadows();
void SubmitDestroyDecalList( CStudioDecalHandle &handle );

// Replay helpers share the prepared geometry and the current recording-owner scratch.
void BuildPose( const CPreparedModel &model, int lod, const matrix3x4_t *pBones, matrix3x4_t *pPose );
void BeginFaceDraw( const CStudioPacket &draw, CStudioScratch &scratch );
void EvaluateFace( const CStudioPacket &draw, int submodel, CStudioScratch &scratch );
void FlexMesh( const CStudioPacket &draw, int mesh, CStudioScratch &scratch, bool resolveCpu = true );
const CStudioFlexResult *FindFlexVertex( const CStudioScratch &scratch, const CPreparedMesh &mesh, int sourceVertex );
float MouthLight( const CStudioScratch &scratch, const Vector &normal );
bool IsMouthMaterial( IMaterial &material );
void InitFaceResources();
void ShutdownFaceResources();
bool BindFaceMaterial( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
	CStudioScratch &scratch, IMaterial &material );
void DrawSurface( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
	CStudioScratch &scratch );
void DrawDecals( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch );
void DrawStudioDepth( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch );
// Base ranges only; DrawSurface is the public fallback. ReplayDraw owns postpasses once per prop.
void DrawProps( IMatRenderContext &ctx, const CStudioPacket &draw );

CStudioDecalList *CreateDecalStorage( const CPreparedModel &model );
void DestroyDecalStorage( CStudioDecalList *pList );
void ProjectDecal( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch );
void InitStudioResources();
void ShutdownStudioResources();
void ReleaseStudioResources();
void RestoreStudioResources( int changeFlags );
void ReplayStudioFrame( IMatRenderContext &ctx, bool begin );
void ReplayStudioShadow( IMatRenderContext &ctx, const CStudioShadow &shadow );
void ClearStudioShadows( IMatRenderContext &ctx );
void ApplyStudioLighting( IMatRenderContext &ctx, const CStudioState &state );
void ComputeLighting( const Vector *pAmbient, int lightCount, const LightDesc_t *pLights,
	const Vector &point, const Vector &normal, Vector &lighting, float directionalAmount );

} // namespace studio
