// Recording-owner submission of prepared studio geometry to shaderapidx12.
#pragma once

#include "mathlib/lightdesc.h"
#include "mathlib/mathlib.h"

class IMaterial;
class IMesh;
class ITexture;

#define STUDIO_DRAW_DX12_INTERFACE_VERSION "StudioDrawDX12_001"

struct CStudioTreeSway
{
	int m_Mode;
	bool m_Static;
	float m_Height, m_StartHeight, m_Radius, m_StartRadius;
	float m_Speed, m_HighWindMultiplier, m_Strength;
	float m_ScrumbleSpeed, m_ScrumbleStrength, m_ScrumbleFrequency;
	float m_FalloffExp, m_ScrumbleFalloffExp, m_SpeedLerpStart, m_SpeedLerpEnd;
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
};
