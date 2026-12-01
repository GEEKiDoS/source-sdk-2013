// Recording-owner submission of prepared studio geometry to shaderapidx12.
#pragma once

#include "mathlib/lightdesc.h"
#include "mathlib/mathlib.h"

class IMaterial;
class IMesh;
class ITexture;

#define STUDIO_DRAW_DX12_INTERFACE_VERSION "StudioDrawDX12_003"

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
	ShadowDepth,
	SSAODepth,
};

struct CStudioPropRange
{
	IMesh *m_pMesh;
	IMaterial *m_pMaterial;
	int m_FirstIndex, m_IndexCount;
	StudioPropPass m_Pass;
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
	float m_PixelWidth;
};

class IStudioDrawDX12
{
public:
	// False leaves the draw untouched. True retains all data and references through batch emission.
	virtual bool SubmitCaster( const CStudioCasterStrip &strip, const matrix3x4_t *pSlotMatrices, int count ) = 0;
	// Consumes the instances before returning. False requires the same range to be drawn through the public context.
	virtual bool SubmitPropRange( const CStudioPropRange &range, const CStudioPropInstance *pInstances, int count ) = 0;
	// Emit queued studio casters before a public material draw, preserving the current batch scope.
	virtual void FlushCasterBatch() = 0;
	// Quiescent lifecycle boundary, while the renderer and all ownership callbacks are still live.
	virtual void ClearStudioCasters() = 0;
	// Recording-owner admission; captures geometry for offline simplification, not draw-time state.
	virtual void RegisterPropLod( IMesh *pMesh, int firstIndex, int indexCount, bool alphaTested ) = 0;
	// Ordered retirement or quiescent discard, before the registered mesh is destroyed.
	virtual void RetirePropLods( IMesh *pMesh ) = 0;
	// The material is bound and all producer proxy changes precede this range. Only this mesh draw is eligible.
	virtual void DrawOpaqueRange( IMesh *mesh, int firstIndex, int indexCount ) = 0;
};
