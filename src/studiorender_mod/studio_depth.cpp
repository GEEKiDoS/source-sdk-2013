// Submit prepared studio geometry to the current depth pass.
#include "studio_surface.h"
#include "studio_draw_dx12.h"
#include "materialsystem/imaterialvar.h"
#include "tier1/KeyValues.h"

namespace studio
{
namespace
{
// Created and destroyed at quiescent material-system boundaries; vars belong to the recording owner.
IMaterial *s_DepthMaterials[2][3][2][2]{};

CStudioCasterStrip ResolveDepth( IMaterial &original, bool ssao )
{
	CStudioCasterStrip caster{};
	caster.m_AlphaTest = original.IsAlphaTested();
	if ( !caster.m_AlphaTest )
	{
		// Surface draws modulate the shared material, which must not affect depth admission.
		if ( original.GetAlphaModulation() != 1.f )
			original.AlphaModulate( 1.f );
		if ( original.IsTranslucent() )
			return caster;
	}
	caster.m_NoCull = original.IsTwoSided();
	if ( caster.m_AlphaTest )
	{
		static unsigned baseToken, frameToken, refToken;
		IMaterialVar *base = original.FindVarFast( "$basetexture", &baseToken );
		IMaterialVar *frame = original.FindVarFast( "$frame", &frameToken );
		IMaterialVar *ref = original.FindVarFast( "$alphatestreference", &refToken );
		caster.m_pBaseTexture = base && base->IsTexture() ? base->GetTextureValue() : nullptr;
		// A cutout with no texture still casts, but has no alpha mask to sample.
		caster.m_AlphaTest = caster.m_pBaseTexture != nullptr;
		if ( caster.m_AlphaTest )
		{
			caster.m_BaseTextureFrame = frame ? frame->GetIntValue() : 0;
			const float alphaRef = ref ? ref->GetFloatValue() : 0.f;
			caster.m_AlphaRef = alphaRef > 0.f ? alphaRef : 0.7f;
		}
	}
	static unsigned swayToken;
	if ( IMaterialVar *mode = original.FindVarFast( "$treesway", &swayToken ) )
		caster.m_Sway.m_Mode = clamp( mode->GetIntValue(), 0, 2 );
	if ( caster.m_Sway.m_Mode )
	{
		static unsigned staticToken;
		static unsigned tokens[ARRAYSIZE( kStudioSwayParams )];
		IMaterialVar *stationary = original.FindVarFast( "$treeswaystatic", &staticToken );
		caster.m_Sway.m_Static = stationary && stationary->GetIntValue();
		for ( int i = 0; i < ARRAYSIZE( kStudioSwayParams ); ++i )
		{
			const CStudioSwayParam &param = kStudioSwayParams[i];
			IMaterialVar *var = original.FindVarFast( param.m_pName, &tokens[i] );
			caster.m_Sway.*param.m_pValue = var && var->IsDefined() ? var->GetFloatValue() : param.m_Default;
		}
	}

	caster.m_pDepthMaterial = s_DepthMaterials[ssao][caster.m_Sway.m_Mode][caster.m_AlphaTest][caster.m_NoCull];
	return caster;
}

void SetDepthVars( const CStudioCasterStrip &caster )
{
	IMaterial &depth = *caster.m_pDepthMaterial;
	if ( caster.m_AlphaTest )
	{
		static unsigned baseToken, frameToken, refToken;
		depth.FindVarFast( "$basetexture", &baseToken )->SetTextureValue( caster.m_pBaseTexture );
		depth.FindVarFast( "$frame", &frameToken )->SetIntValue( caster.m_BaseTextureFrame );
		depth.FindVarFast( "$alphatestreference", &refToken )->SetFloatValue( caster.m_AlphaRef );
	}
	if ( caster.m_Sway.m_Mode )
	{
		static unsigned staticToken;
		static unsigned tokens[ARRAYSIZE( kStudioSwayParams )];
		depth.FindVarFast( "$treeswaystatic", &staticToken )->SetIntValue( caster.m_Sway.m_Static );
		for ( int i = 0; i < ARRAYSIZE( kStudioSwayParams ); ++i )
		{
			const CStudioSwayParam &param = kStudioSwayParams[i];
			depth.FindVarFast( param.m_pName, &tokens[i] )->SetFloatValue( caster.m_Sway.*param.m_pValue );
		}
	}
}
} // namespace

void InitStudioDepth()
{
	for ( int ssao = 0; ssao < 2; ++ssao )
		for ( int sway = 0; sway < 3; ++sway )
			for ( int alpha = 0; alpha < 2; ++alpha )
				for ( int noCull = 0; noCull < 2; ++noCull )
				{
					char name[48];
					V_snprintf( name, sizeof( name ), "__StudioDepth_%d%d%d%d", ssao, sway, alpha, noCull );
					auto *params = new KeyValues( "DepthWrite" );
					params->SetInt( "$no_fullbright", 1 );
					params->SetInt( "$model", 1 );
					params->SetInt( "$alphatest", alpha );
					params->SetInt( "$nocull", noCull );
					params->SetInt( "$color_depth", ssao );
					params->SetInt( "$treesway", sway );
					IMaterial *material = Materials().FindProceduralMaterial( name, TEXTURE_GROUP_OTHER, params );
					material->IncrementReferenceCount();
					material->GetVertexFormat();
					s_DepthMaterials[ssao][sway][alpha][noCull] = material;
				}
}

void ShutdownStudioDepth()
{
	if ( IStudioDrawDX12 *backend = StudioDrawDX12() )
		backend->ClearStudioCasters();
	for ( auto &pass : s_DepthMaterials )
		for ( auto &sway : pass )
			for ( auto &alpha : sway )
				for ( IMaterial *&material : alpha )
				{
					material->DecrementReferenceCount();
					material = nullptr;
				}
}

IMaterial *ResolveStudioDepthMaterial( IMaterial &original, bool ssao )
{
	const CStudioCasterStrip caster = ResolveDepth( original, ssao );
	if ( caster.m_pDepthMaterial )
		SetDepthVars( caster );
	return caster.m_pDepthMaterial;
}

void DrawStudioDepth( IMatRenderContext &ctx, const CStudioPacket &draw, CStudioScratch &scratch )
{
	const CPreparedModel &model = *draw.m_List.m_pModel;
	if ( model.m_Flags & STUDIOHDR_FLAGS_DO_NOT_CAST_SHADOWS )
		return;

	IStudioDrawDX12 *backend = StudioDrawDX12();
	const matrix3x4_t *pBones = draw.m_pBones;
	bool pushedModelMatrix = false;
	for ( int instance = 0; instance < draw.m_InstanceCount; ++instance, pBones += draw.m_BoneCount )
	{
		BuildPose( model, draw.m_List.m_Lod, pBones, scratch.m_Pose.Base() );
		BeginFaceDraw( draw, scratch );
		for ( int part = 0; part < model.m_BodyParts.Count(); ++part )
		{
			const CStudioRange range = draw.m_List.Strips( part );
			if ( !range.m_Count )
				continue;
			EvaluateFace( draw, draw.m_List.Submodel( part ), scratch );
			scratch.m_FlexedMesh = -1;
			int lastMesh = -1, lastSlot = -1;
			CStudioCasterStrip caster{};
			for ( int i = range.m_First; i < range.m_First + range.m_Count; ++i )
			{
				const CPreparedStrip &strip = model.m_Strips[i];
				if ( lastSlot != strip.m_MaterialSlot )
				{
					lastSlot = strip.m_MaterialSlot;
					IMaterial *original = draw.m_List.Material( lastSlot );
					caster = original ? ResolveDepth( *original, false ) : CStudioCasterStrip{};
				}
				if ( !caster.m_pDepthMaterial )
					continue;
				if ( lastMesh != strip.m_Mesh && ( strip.m_Flags & ( MESHGROUP_IS_FLEXED | MESHGROUP_IS_DELTA_FLEXED ) ) )
				{
					lastMesh = strip.m_Mesh;
					FlexMesh( draw, lastMesh, scratch, false );
				}
				if ( backend && !draw.m_State.m_Config.bNoHardware &&
				    strip.m_pMesh && strip.m_Primitive == MATERIAL_TRIANGLES &&
				    !StudioDepthNeedsDynamicGeometry( draw, strip, scratch, *caster.m_pDepthMaterial ) )
				{
					const int count = strip.m_BoneWeights ? strip.m_Palette.m_Count : 1;
					const auto *palette = strip.m_Palette.m_Count ? &model.m_Palettes[strip.m_Palette.m_First] : nullptr;
					matrix3x4_t slots[kPaletteBones];
					for ( int slot = 0; slot < count; ++slot )
						slots[slot] = scratch.m_Pose[palette ? palette[slot] : 0];
					caster.m_pMesh = strip.m_pMesh;
					caster.m_FirstIndex = strip.m_FirstIndex;
					caster.m_IndexCount = strip.m_IndexCount;
					caster.m_BoneWeights = strip.m_BoneWeights;
					caster.m_Compressed = CompressionType( strip.m_VertexFormat ) == VERTEX_COMPRESSION_ON;
					caster.m_pOwner = &model;
					caster.m_pAddOwnerRef = []( const void *owner )
					{
						AddModelRef( *static_cast<const CPreparedModel *>( owner ) );
					};
					caster.m_pReleaseOwnerRef = []( const void *owner )
					{
						ReleaseModel( *static_cast<const CPreparedModel *>( owner ) );
					};
					if ( backend->SubmitCaster( caster, slots, count ) )
						continue;
				}

				// Transient geometry and other non-batchable draws must execute before the dynamic mesh is reused.
				if ( backend )
					backend->FlushCasterBatch();
				if ( !pushedModelMatrix )
				{
					ctx.MatrixMode( MATERIAL_MODEL );
					ctx.PushMatrix();
					pushedModelMatrix = true;
				}
				SetDepthVars( caster );
				DrawDepthGeometry( ctx, draw, strip, scratch, *caster.m_pDepthMaterial );
			}
		}
	}
	if ( pushedModelMatrix )
	{
		ctx.MatrixMode( MATERIAL_MODEL );
		ctx.PopMatrix();
	}
}
} // namespace studio
