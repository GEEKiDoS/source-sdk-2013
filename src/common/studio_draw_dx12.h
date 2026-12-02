// Recording-owner submission of prepared studio geometry to shaderapidx12.
#pragma once

#include "mathlib/lightdesc.h"
#include "mathlib/mathlib.h"

class IMaterial;
class IMaterialVar;
class IIndexBuffer;
class IMesh;
class ITexture;

#define STUDIO_DRAW_DX12_INTERFACE_VERSION "StudioDrawDX12_005"

struct CStudioTreeSway
{
	int m_Mode;
	bool m_Static;
	float m_Height, m_StartHeight, m_Radius, m_StartRadius;
	float m_Speed, m_HighWindMultiplier, m_Strength;
	float m_ScrumbleSpeed, m_ScrumbleStrength, m_ScrumbleFrequency;
	float m_FalloffExp, m_ScrumbleFalloffExp, m_SpeedLerpStart, m_SpeedLerpEnd;
};

struct CStudioSwayParam
{
	const char *m_pName;
	float CStudioTreeSway::*m_pValue;
	float m_Default;
};

inline constexpr CStudioSwayParam kStudioSwayParams[] = {
	{ "$treeswayheight", &CStudioTreeSway::m_Height, 1000.f },
	{ "$treeswaystartheight", &CStudioTreeSway::m_StartHeight, 0.2f },
	{ "$treeswayradius", &CStudioTreeSway::m_Radius, 300.f },
	{ "$treeswaystartradius", &CStudioTreeSway::m_StartRadius, 0.1f },
	{ "$treeswayspeed", &CStudioTreeSway::m_Speed, 1.f },
	{ "$treeswayspeedhighwindmultiplier", &CStudioTreeSway::m_HighWindMultiplier, 2.f },
	{ "$treeswaystrength", &CStudioTreeSway::m_Strength, 10.f },
	{ "$treeswayscrumblespeed", &CStudioTreeSway::m_ScrumbleSpeed, 0.1f },
	{ "$treeswayscrumblestrength", &CStudioTreeSway::m_ScrumbleStrength, 0.1f },
	{ "$treeswayscrumblefrequency", &CStudioTreeSway::m_ScrumbleFrequency, 0.1f },
	{ "$treeswayfalloffexp", &CStudioTreeSway::m_FalloffExp, 1.5f },
	{ "$treeswayscrumblefalloffexp", &CStudioTreeSway::m_ScrumbleFalloffExp, 1.f },
	{ "$treeswayspeedlerpstart", &CStudioTreeSway::m_SpeedLerpStart, 3.f },
	{ "$treeswayspeedlerpend", &CStudioTreeSway::m_SpeedLerpEnd, 6.f },
};

enum StudioMaterialVarDX12
{
	StudioDepthBaseTexture,
	StudioDepthFrame,
	StudioDepthAlphaRef,
	StudioDepthSway,
	StudioDepthSwayStatic,
	StudioDepthSwayFirst,
	StudioLightmapVar = StudioDepthSwayFirst + ARRAYSIZE( kStudioSwayParams ),
	StudioMaterialVarCount,
};

inline const char *StudioMaterialVarName( int slot )
{
	static constexpr const char *names[StudioDepthSwayFirst]{
		"$basetexture", "$frame", "$alphatestreference", "$treesway", "$treeswaystatic"
	};
	if ( slot == StudioLightmapVar )
		return "$lightmap";
	return slot < StudioDepthSwayFirst ? names[slot] : kStudioSwayParams[slot - StudioDepthSwayFirst].m_pName;
}

struct CStudioMaterialVarViewDX12
{
	IMaterialVar *const *m_pVars;
	const int *m_pSlots;
};

class IStudioMaterialVarsDX12
{
public:
	// Borrow live values from the caller's bank. Slots include the absence of optional shader parameters.
	// An empty view leaves page/error lookup to IMaterial.
	virtual CStudioMaterialVarViewDX12 Get( IMaterial &material ) const = 0;
};
inline constexpr char kStudioMaterialVarsVersion[] = "StudioMaterialVarsDX12_002";

struct CStudioCasterStrip
{
	IMesh *m_pMesh;
	IMaterial *m_pDepthMaterial;
	ITexture *m_pBaseTexture;
	int m_FirstIndex, m_IndexCount;
	int m_BoneWeights;
	int m_BaseTextureFrame;
	float m_AlphaRef;
	bool m_Compressed, m_AlphaTest, m_NoCull;
	CStudioTreeSway m_Sway;
	// The native batch and tagged captures can outlive the replay packet that named this mesh.
	const void *m_pOwner;
	void ( *m_pAddOwnerRef )( const void * );
	void ( *m_pReleaseOwnerRef )( const void * );
};

enum class StudioPropPass : unsigned char
{
	Surface,
};

struct CStudioPropRange
{
	IMesh *m_pMesh;
	IMaterial *m_pMaterial;
	int m_FirstIndex, m_IndexCount;
	StudioPropPass m_Pass;
};

struct CStudioIndexRange
{
	IIndexBuffer *m_pIndices;
	int m_FirstIndex, m_IndexCount;
};

struct CStudioPropInstance
{
	matrix3x4_t m_ModelToWorld;
	IMesh *m_pColorMesh;
	int m_ColorOffsetInBytes;
	ITexture *m_pLightmap;
	ITexture *m_pLocalCubemap;
	Vector m_LightingOrigin;
	Vector m_AmbientCube[6];
	LightDesc_t m_Lights[4];
	int m_LightCount;
	bool m_StaticLighting, m_HasLightingOrigin;
	// Optional index range over the same vertices. Null uses the mesh's range.
	const CStudioIndexRange *m_pIndexRange;
};

struct CStudioPropDrawCounts
{
	// Counts include instances and repeat material passes, but not skipped draws. Depth, then color.
	unsigned m_Instances[2]{};
	unsigned m_Triangles[2]{};
};

class IStudioDrawDX12
{
public:
	// False leaves the draw untouched. True retains all data and references through batch emission.
	virtual bool SubmitCaster( const CStudioCasterStrip &strip, const matrix3x4_t *pSlotMatrices, int count ) = 0;
	// Consumes the instances before returning. False leaves the authored geometry to the public path.
	virtual bool SubmitPropRange( const CStudioPropRange &range, const CStudioPropInstance *pInstances, int count,
	    CStudioPropDrawCounts &counts ) = 0;
	// Emit queued studio casters before a public material draw, preserving the current batch scope.
	virtual void FlushCasterBatch() = 0;
	// Quiescent lifecycle boundary, while the renderer and all ownership callbacks are still live.
	virtual void ClearStudioCasters() = 0;
};
