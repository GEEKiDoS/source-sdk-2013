// Submit prepared static prop ranges and preserve public material fallbacks.
#include "studio_internal.h"

#include "../common/studio_draw_dx12.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"

namespace studio
{
namespace
{
constexpr int kPropRun = 32;

bool AllowNativeProps( const CStudioPacket &draw )
{
	const auto &state = draw.m_State;
	const auto &config = state.m_Config;
	const auto &model = *draw.m_List.m_pModel;
	return model.m_pNativeDraw && ( model.m_Flags & STUDIOHDR_FLAGS_STATIC_PROP ) &&
	    model.m_Eyes.IsEmpty() && model.m_Mouth.m_Bone < 0 && draw.m_BoneCount == 1 &&
	    state.m_OverrideType == OVERRIDE_NORMAL && !state.m_pForcedMaterial &&
	    !( draw.m_Flags & ( STUDIORENDER_DRAW_WIREFRAME | STUDIORENDER_SSAODEPTHTEXTURE ) ) &&
	    !config.bNoHardware && !config.bSoftwareSkin && !config.bSoftwareLighting && !config.bWireframe &&
	    !config.bDrawNormals && !config.bDrawTangentFrame && !config.bShowEnvCubemapOnly;
}

const CStudioColorMesh *PropColors( const CStudioPacket &draw, const CPreparedStrip &strip )
{
	if ( !draw.m_pColors || strip.m_ColorMeshID < 0 || !HardwareConfig().SupportsColorOnSecondStream() )
		return nullptr;
	return &draw.m_pColors[strip.m_ColorMeshID];
}

template <int Capacity>
bool DrawNativeRange( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
    int stripIndex, IMaterial &material, const CStudioColorMesh *pColor, int first, int count )
{
	CStudioPropInstance instances[Capacity];
	float maxError;
	const auto *pLods = GetPropLods( *draw.m_List.m_pModel, stripIndex, material.IsAlphaTested(), maxError );
	const float pixels = draw.m_Op == StudioOp::DrawArray ? 0.f : draw.m_PixelWidth;
	for ( int i = 0; i < count; ++i )
	{
		auto &instance = instances[i];
		instance.m_ModelToWorld = draw.m_pBones[first + i];
		instance.m_pColorMesh = pColor ? pColor->m_pMesh : nullptr;
		instance.m_ColorOffsetInBytes = pColor ? pColor->m_OffsetInBytes : 0;
		instance.m_pLightmap = pColor ? pColor->m_pLightmap : nullptr;
		instance.m_pIndexRange = pLods ? SelectPropLod( ctx, *pLods, maxError, instance.m_ModelToWorld, pixels ) : nullptr;
	}
	const CStudioPropRange range{
	    strip.m_pMesh, &material, strip.m_FirstIndex, strip.m_IndexCount, StudioPropPass::Surface };
	CStudioPropDrawCounts counts;
	const bool drawn = draw.m_List.m_pModel->m_pNativeDraw->SubmitPropRange( range, instances, count, counts );
	RecordPropLodDraws( strip.m_IndexCount, counts );
	return drawn;
}

void DrawPropGroup( IMatRenderContext &ctx, const CStudioPacket &draw, int submodel, int firstStrip,
    int endStrip, bool native )
{
	const auto &model = *draw.m_List.m_pModel;
	auto &scratch = model.m_Scratch;
	const auto *pStrips = model.m_Strips.Base();
	IMaterial *pMaterial = nullptr;
	const CStudioColorMesh *pColors = nullptr;
	if ( native && endStrip == firstStrip + 1 && IsRigidPropRange( pStrips[firstStrip] ) )
	{
		const auto &strip = pStrips[firstStrip];
		pColors = PropColors( draw, strip );
		const bool hasColor = pColors && pColors->m_pMesh;
		IMaterial *pSource = draw.m_List.Material( strip.m_MaterialSlot );
		if ( !pSource->HasProxy() && !pSource->NeedsSoftwareSkinning() &&
		    ( hasColor || !pSource->NeedsSoftwareLighting() ) &&
		    ( !hasColor || ( strip.m_OriginalColorLayout && strip.m_VertexRemap.m_Count <= pColors->m_VertexCount ) ) )
		{
			pSource->AlphaModulate( draw.m_State.m_Alpha );
			pSource->ColorModulate( draw.m_State.m_Color.x, draw.m_State.m_Color.y, draw.m_State.m_Color.z );
			const bool translucent = pSource->IsTranslucent();
			const bool translucentGroup =
			    ( draw.m_Flags & STUDIORENDER_DRAW_GROUP_MASK ) == STUDIORENDER_DRAW_TRANSLUCENT_ONLY;
			if ( translucent != translucentGroup )
				return;
			if ( !translucent )
				pMaterial = pSource;
		}
	}

	for ( int i = 0; i < draw.m_InstanceCount; )
	{
		if ( pMaterial )
		{
			const int count = MIN( kPropRun, draw.m_InstanceCount - i );
			const bool nativeDrawn = count == 1 ?
			    DrawNativeRange<1>( ctx, draw, pStrips[firstStrip], firstStrip, *pMaterial, pColors, i, count ) :
			    DrawNativeRange<kPropRun>( ctx, draw, pStrips[firstStrip], firstStrip, *pMaterial, pColors, i, count );
			if ( nativeDrawn )
			{
				i += count;
				continue;
			}
			pMaterial = nullptr;
		}
		CStudioPacket instance = draw;
		instance.m_pBones += i * draw.m_BoneCount;
		instance.m_InstanceCount = 1;
		if ( draw.m_Op == StudioOp::DrawArray )
			MatrixGetColumn( instance.m_pBones[0], 3, instance.m_Origin );
		if ( draw.m_Op == StudioOp::DrawStaticProp )
			scratch.m_Pose[0] = instance.m_pBones[0];
		else
			BuildPose( model, draw.m_List.m_Lod, instance.m_pBones, scratch.m_Pose.Base() );
		BeginFaceDraw( instance, scratch );
		EvaluateFace( instance, submodel, scratch );
		for ( int s = firstStrip; s < endStrip; ++s )
			DrawSurface( ctx, instance, pStrips[s], scratch );
		++i;
	}
}
} // namespace

void DrawProps( IMatRenderContext &ctx, const CStudioPacket &draw )
{
	const auto &model = *draw.m_List.m_pModel;
	const bool native = AllowNativeProps( draw );
	const int requested = draw.m_Flags & STUDIORENDER_DRAW_GROUP_MASK;
	CStudioPacket pass = draw;
	for ( int group = STUDIORENDER_DRAW_OPAQUE_ONLY; group <= STUDIORENDER_DRAW_TRANSLUCENT_ONLY; ++group )
	{
		if ( requested != STUDIORENDER_DRAW_ENTIRE_MODEL && requested != group )
			continue;
		pass.m_Flags = ( draw.m_Flags & ~STUDIORENDER_DRAW_GROUP_MASK ) | group;
		for ( int body = 0; body < model.m_BodyParts.Count(); ++body )
		{
			const int submodel = draw.m_List.Submodel( body );
			const auto range = draw.m_List.Strips( body );
			const int end = range.m_First + range.m_Count;
			for ( int s = range.m_First; s < end; )
			{
				const auto &strip = model.m_Strips[s];
				int next = s + 1;
				while ( next < end && model.m_Strips[next].m_Mesh == strip.m_Mesh &&
				    model.m_Strips[next].m_Group == strip.m_Group )
					++next;
				// A group with multiple strips stays instance-then-strip. A one-strip group may span the array.
				DrawPropGroup( ctx, pass, submodel, s, next, native );
				s = next;
			}
		}
	}
}
} // namespace studio
