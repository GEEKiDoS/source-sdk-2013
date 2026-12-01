// Evaluate per-instance eyes and sparse model-space flex on the recording owner.
#include "studio_internal.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imesh.h"
#include "materialsystem/itexture.h"
#include "texture_group_names.h"
#include "tier1/KeyValues.h"

#include <cfloat>
#include <immintrin.h>

namespace studio
{
namespace
{
constexpr float kByteWeight = 1.0f / 255.0f;
constexpr int kGlintSize = 32;
constexpr unsigned kMeshDeformed = 1u << 31;
constexpr unsigned kMeshCpuResolved = 1u << 30;
constexpr unsigned kMeshFlexFlags = kMeshDeformed | kMeshCpuResolved;

// Resources live from studio init to shutdown. The recording owner generates the current glint target.
IMaterial *s_pGlintMaterial;
ITexture *s_pGlintTexture;
ITexture *s_pBlackGlint;
const CStudioEyeState *s_pRenderedEye;

float Ramp( const float ( &target )[4], float weight )
{
	if ( weight <= target[0] || weight >= target[3] )
		return 0.0f;
	if ( weight < target[1] )
		return ( weight - target[0] ) / ( target[1] - target[0] );
	if ( weight > target[2] )
		return ( target[3] - weight ) / ( target[3] - target[2] );
	return 1.0f;
}

float Weight( const float *pWeights, int count, int index )
{
	return pWeights && index >= 0 && index < count ? pWeights[index] : 0.0f;
}

__m128 LoadFlexVector( const Vector &v )
{
	return _mm_setr_ps( v.x, v.y, v.z, 0.0f );
}

void NormalizeFlexFrame( CStudioFlexResult &v )
{
	const __m128 normal = _mm_loadu_ps( v.m_Normal.Base() );
	const __m128 tangent = _mm_loadu_ps( v.m_Tangent.Base() );
	const __m256 frame = _mm256_set_m128( tangent, normal );
	const __m256 length = _mm256_sqrt_ps( _mm256_dp_ps( frame, frame, 0x7f ) );
	const __m256 denom = _mm256_add_ps( length, _mm256_set1_ps( FLT_EPSILON ) );
	const __m256 unit = _mm256_div_ps( frame, denom );
	_mm_storeu_ps( v.m_Normal.Base(), _mm256_castps256_ps128( unit ) );
	_mm_storeu_ps( v.m_Tangent.Base(), _mm_blend_ps( _mm256_extractf128_ps( unit, 1 ), tangent, 8 ) );
}

void Projection( const Vector &axis, float scale, const Vector &origin, Vector4D &row )
{
	const Vector xyz = axis * scale;
	row.Init( xyz.x, xyz.y, xyz.z, 0.5f - DotProduct( xyz, origin ) );
}

float Shift( float value, float shift )
{
	return value + ( value > 0.0f ? shift : value < 0.0f ? -shift : 0.0f );
}

void AimEye( const CPreparedEye &eye, const CStudioPacket &draw, CStudioEyeState &out )
{
	const auto &state = draw.m_State;
	const auto &config = state.m_Config;
	const auto &bone = draw.m_pBones[eye.m_Bone];
	Vector origin( Shift( eye.m_Origin.x, config.fEyeShiftX ), Shift( eye.m_Origin.y, config.fEyeShiftY ),
	               Shift( eye.m_Origin.z, config.fEyeShiftZ ) );
	VectorTransform( origin, bone, out.m_Origin );
	VectorRotate( eye.m_Up, bone, out.m_Up );
	out.m_Forward = state.m_EyeTarget - out.m_Origin;
	if ( !config.bEyeMove || VectorNormalize( out.m_Forward ) == 0.0f )
	{
		VectorRotate( eye.m_Forward, bone, out.m_Forward );
		out.m_Forward.Negate();
	}
	CrossProduct( out.m_Forward, out.m_Up, out.m_Right );
	if ( VectorNormalize( out.m_Right ) < 1e-4f )
	{
		// Looking along the up axis leaves no horizontal direction; use the authored right axis.
		Vector authoredForward;
		VectorRotate( eye.m_Forward, bone, authoredForward );
		CrossProduct( out.m_Up, authoredForward, out.m_Right );
		VectorNormalize( out.m_Right );
	}
	out.m_Forward += ( 2.0f * eye.m_ZOffset ) * out.m_Right;
	VectorNormalize( out.m_Forward );
	CrossProduct( out.m_Right, out.m_Forward, out.m_Up );
	VectorNormalize( out.m_Up );
	CrossProduct( out.m_Forward, out.m_Up, out.m_Right );

	const float size = 1.0f / eye.m_IrisScale + config.fEyeSize;
	const float scale = size > 0.0f ? -1.0f / size : -size;
	Projection( out.m_Right, scale, out.m_Origin, out.m_IrisU );
	Projection( out.m_Up, scale, out.m_Origin, out.m_IrisV );
	const float glintScale = 0.5f / eye.m_Radius;
	Projection( state.m_ViewRight, glintScale, out.m_Origin, out.m_GlintU );
	Projection( state.m_ViewUp, glintScale, out.m_Origin, out.m_GlintV );
}

float LidWeight( const CUtlVector<float> &weights, const int ( &source )[3], const float ( &target )[3], float radius,
                 float up, float forward )
{
	float angle = 0.0f;
	for ( int i = 0; i < 3; ++i )
	{
		if ( source[i] >= 0 )
			angle += weights[source[i]] * asinf( clamp( target[i] / radius, -1.0f, 1.0f ) );
	}
	return radius * ( sinf( angle ) * up + cosf( angle ) * forward );
}

void AdjustLids( const CPreparedEye &eye, CUtlVector<float> &weights, float up, float forward )
{
	const float upper = LidWeight( weights, eye.m_UpperFlex, eye.m_UpperTarget, eye.m_Radius, up, forward );
	const float lower = LidWeight( weights, eye.m_LowerFlex, eye.m_LowerTarget, eye.m_Radius, up, forward );
	if ( eye.m_UpperLid >= 0 )
		weights[eye.m_UpperLid] = upper;
	if ( eye.m_LowerLid >= 0 )
		weights[eye.m_LowerLid] = lower;
}

struct CGlint
{
	float m_X, m_Y;
	Vector m_Color;
};

CGlint GlintSpot( const CStudioState &state, const Vector &point, float radius, const Vector &color )
{
	const float scale = static_cast<float>( kGlintSize ) * 0.5f / radius;
	const float x = 0.5f * kGlintSize + scale * DotProduct( state.m_ViewRight, point );
	const float y = 0.5f * kGlintSize + scale * DotProduct( state.m_ViewUp, point );
	return { x, y, color };
}

void RenderGlints( IMatRenderContext &ctx, const CGlint *pSpots, int count )
{
	ctx.PushRenderTargetAndViewport( s_pGlintTexture );
	const int bones = ctx.GetCurrentNumBones();
	const auto heightClip = ctx.GetHeightClipMode();
	const bool clip = ctx.EnableClipping( false );
	ctx.SetHeightClipMode( MATERIAL_HEIGHTCLIPMODE_DISABLE );
	ctx.SetNumBoneWeights( 0 );
	ctx.ClearColor4ub( 0, 0, 0, 0 );
	ctx.ClearBuffers( true, false, false );
	ctx.Bind( s_pGlintMaterial );

	// EyeGlint consumes clip-space positions and interpolates a pixel coordinate across each quad.
	IMesh *pMesh = ctx.GetDynamicMesh( false );
	CMeshBuilder builder;
	builder.Begin( pMesh, MATERIAL_QUADS, count );
	constexpr float kScale = 2.0f / kGlintSize;
	constexpr float kHalfPixel = 0.5f / kGlintSize;
	constexpr int kQuad[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	for ( int i = 0; i < count; ++i )
	{
		const auto &spot = pSpots[i];
		const float x0 = floorf( spot.m_X ) - 2.0f;
		const float y0 = floorf( spot.m_Y ) - 2.0f;
		for ( const auto &corner : kQuad )
		{
			const float x = x0 + 3.0f * static_cast<float>( corner[0] );
			const float y = y0 + 3.0f * static_cast<float>( corner[1] );
			builder.Position3f( x * kScale + kHalfPixel - 1.0f, 1.0f - ( y * kScale + kHalfPixel ), 0.0f );
			builder.TexCoord2f( 0, x, y );
			builder.TexCoord2f( 1, spot.m_X, spot.m_Y );
			builder.TexCoord3fv( 2, spot.m_Color.Base() );
			builder.AdvanceVertex();
		}
	}
	builder.End( false, true );
	ctx.PopRenderTargetAndViewport();
	ctx.SetNumBoneWeights( bones );
	ctx.SetHeightClipMode( heightClip );
	ctx.EnableClipping( clip );
	// BindFaceMaterial precedes the caller's surface bind; do not re-run the previous material's proxies here.
}

float GlintLight( const LightDesc_t &light, const Vector &point, Vector &direction )
{
	if ( light.m_Type == MATERIAL_LIGHT_DIRECTIONAL )
	{
		direction = -light.m_Direction;
		return 1.0f;
	}
	direction = light.m_Position - point;
	const float distance = VectorNormalize( direction );
	if ( light.m_Range > 0.0f && distance > light.m_Range )
		return 0.0f;
	const float attenuation =
	    light.m_Attenuation0 + distance * ( light.m_Attenuation1 + light.m_Attenuation2 * distance );
	return 1.0f / Max( attenuation, 1e-6f );
}

ITexture *GlintTexture( IMatRenderContext &ctx, const CStudioState &state, const CPreparedEye &eye,
                        const CStudioEyeState &pose )
{
	if ( s_pRenderedEye == &pose )
		return s_pGlintTexture;
	if ( !state.m_LocalLightCount || ctx.GetFlashlightMode() ||
	     ctx.ComputePixelWidthOfSphere( pose.m_Origin, eye.m_Radius ) < state.m_Config.fEyeGlintPixelWidthLODThreshold )
	{
		return s_pBlackGlint;
	}

	// A smaller sphere at the iris models the cornea. Add the sclera reflection outside it.
	constexpr float kIrisEdge = 0.8660254f; // sqrt(1 - (iris radius / eye radius)^2)
	const float corneaRadius = eye.m_Radius * ( 2.0f / 3.0f );
	const Vector corneaOffset = ( eye.m_Radius * kIrisEdge - corneaRadius * 0.6614378f ) * pose.m_Forward;
	const Vector cornea = pose.m_Origin + corneaOffset;
	Vector view = state.m_ViewOrigin - pose.m_Origin;
	VectorNormalize( view );
	CGlint spots[2 * kLocalLights];
	int count = 0;
	for ( int i = 0; i < state.m_LocalLightCount; ++i )
	{
		const auto &light = state.m_LocalLights[i];
		if ( light.m_Type == MATERIAL_LIGHT_DISABLE )
			continue;
		Vector direction;
		const float gain = GlintLight( light, cornea, direction );
		if ( gain <= 0.0f || DotProduct( direction, pose.m_Forward ) <= 0.0f )
			continue;
		Vector reflection = direction + view;
		VectorNormalize( reflection );
		spots[count++] =
		    GlintSpot( state, corneaOffset + corneaRadius * reflection, eye.m_Radius, gain * light.m_Color );
		const float scleraGain = GlintLight( light, pose.m_Origin, direction );
		if ( scleraGain > 0.0f && DotProduct( direction, pose.m_Forward ) < kIrisEdge )
			spots[count++] = GlintSpot( state, eye.m_Radius * reflection, eye.m_Radius, scleraGain * light.m_Color );
	}
	if ( !count )
		return s_pBlackGlint;

	RenderGlints( ctx, spots, count );
	s_pRenderedEye = &pose;
	return s_pGlintTexture;
}

void SetVector( IMaterial &material, const char *name, unsigned &token, const float *values, int count )
{
	if ( auto *pVar = material.FindVarFast( name, &token ) )
		pVar->SetVecValue( values, count );
}
} // namespace

void InitFaceResources()
{
	s_pBlackGlint = Materials().FindTexture( "vgui/black", TEXTURE_GROUP_MODEL, false );
	s_pBlackGlint->IncrementReferenceCount();
	s_pGlintTexture =
	    Materials().CreateNamedRenderTargetTextureEx( "_rt_studio_mod_glint", kGlintSize, kGlintSize, RT_SIZE_NO_CHANGE,
	                                                  IMAGE_FORMAT_BGRA8888, MATERIAL_RT_DEPTH_NONE );
	s_pGlintMaterial = Materials().CreateMaterial( "__studio_mod_glint", new KeyValues( "EyeGlint" ) );
}

void ShutdownFaceResources()
{
	if ( s_pGlintTexture )
	{
		s_pGlintTexture->DecrementReferenceCount();
		s_pGlintTexture = nullptr;
	}
	if ( s_pBlackGlint )
	{
		s_pBlackGlint->DecrementReferenceCount();
		s_pBlackGlint = nullptr;
	}
	if ( s_pGlintMaterial )
	{
		s_pGlintMaterial->DecrementReferenceCount();
		s_pGlintMaterial = nullptr;
	}
	s_pRenderedEye = nullptr;
}

void BeginFaceDraw( const CStudioPacket &draw, CStudioScratch &scratch )
{
	if ( ++scratch.m_FaceEpoch == kMeshCpuResolved )
	{
		scratch.m_FaceEpoch = 1;
		scratch.m_FlexVertexEpoch.FillWithValue( 0 );
		scratch.m_FlexMeshEpoch.FillWithValue( 0 );
		scratch.m_EyeEpoch.FillWithValue( 0 );
	}
	scratch.m_FlexedMesh = -1;
	scratch.m_LoadedBoneWeights = -1;
	scratch.m_LoadedPaletteFirst = scratch.m_LoadedPaletteCount = -1;
	scratch.m_LoadedRigidBone = -1;
	scratch.m_LoadedSoftwarePose = false;
	s_pRenderedEye = nullptr;
	const auto &model = *draw.m_List.m_pModel;
	const auto &mouth = model.m_Mouth;
	scratch.m_MouthIllumination = 0.0f;
	scratch.m_MouthGammaIllumination = 0.0f;
	if ( mouth.m_Bone >= 0 )
	{
		const float illumination = clamp( Weight( draw.m_pFlexWeights, draw.m_FlexCount, mouth.m_Flex ), 0.0f, 1.0f );
		scratch.m_MouthIllumination = illumination;
		scratch.m_MouthGammaIllumination = static_cast<float>( LinearToTexture( illumination ) ) * kByteWeight;
		VectorRotate( mouth.m_Forward, draw.m_pBones[mouth.m_Bone], scratch.m_MouthInward );
		scratch.m_MouthInward.Negate();
	}

	if ( model.m_Eyes.IsEmpty() || !draw.m_State.m_Config.bFlex || ( draw.m_Flags & STUDIORENDER_DRAW_NO_FLEXES ) ||
	     !model.m_FlexCount )
		return;
	const int count = Min( draw.m_FlexCount, model.m_FlexCount );
	const size_t bytes = static_cast<size_t>( count ) * sizeof( float );
	const size_t tail = static_cast<size_t>( model.m_FlexCount - count ) * sizeof( float );
	float *pCurrent = scratch.m_FlexWeights.Base();
	float *pDelayed = scratch.m_FlexDelayedWeights.Base();
	if ( draw.m_pFlexWeights && count )
		memcpy( pCurrent, draw.m_pFlexWeights, bytes );
	else
		memset( pCurrent, 0, bytes );
	if ( draw.m_pFlexDelayedWeights && count )
		memcpy( pDelayed, draw.m_pFlexDelayedWeights, bytes );
	else
		memcpy( pDelayed, pCurrent, bytes );
	memset( pCurrent + count, 0, tail );
	memset( pDelayed + count, 0, tail );
}

void EvaluateFace( const CStudioPacket &draw, int submodel, CStudioScratch &scratch )
{
	const auto &model = *draw.m_List.m_pModel;
	const auto &eyes = model.m_Submodels[submodel].m_Eyes;
	if ( !eyes.m_Count || scratch.m_EyeEpoch[submodel] == scratch.m_FaceEpoch )
		return;
	scratch.m_EyeEpoch[submodel] = scratch.m_FaceEpoch;
	for ( int i = eyes.m_First; i < eyes.m_First + eyes.m_Count; ++i )
	{
		const auto &eye = model.m_Eyes[i];
		auto &pose = scratch.m_Eyes[i];
		AimEye( eye, draw, pose );
		if ( eye.m_NonFACS || !draw.m_State.m_Config.bFlex || ( draw.m_Flags & STUDIORENDER_DRAW_NO_FLEXES ) )
			continue;
		const auto &bone = draw.m_pBones[eye.m_Bone];
		Vector headUp, headForward;
		VectorIRotate( pose.m_Up, bone, headUp );
		VectorIRotate( pose.m_Forward, bone, headForward );
		const float up = DotProduct( eye.m_Up, headUp );
		const float forward = DotProduct( eye.m_Up, headForward );
		AdjustLids( eye, scratch.m_FlexWeights, up, forward );
		AdjustLids( eye, scratch.m_FlexDelayedWeights, up, forward );
	}
}

static void ResolveFlexMesh( const CPreparedModel &model, const CPreparedMesh &mesh, CStudioScratch &scratch,
    int touched )
{
	const int first = mesh.m_Vertices.m_First;
	for ( int i = first; i < first + touched; ++i )
	{
		const int index = first + scratch.m_FlexTouched[i];
		const auto &base = model.m_Vertices[index];
		const auto &offset = scratch.m_FlexOffsets[index];
		auto &out = scratch.m_FlexVertices[index];
		const auto normalDelta = _mm_loadu_ps( offset.m_Data + 4 );
		const auto tangent = _mm_loadu_ps( base.m_Tangent.Base() );
		_mm_storeu_ps( out.m_Position.Base(),
		    _mm_add_ps( LoadFlexVector( base.m_Position ), _mm_loadu_ps( offset.m_Data ) ) );
		_mm_storeu_ps( out.m_Normal.Base(), _mm_add_ps( LoadFlexVector( base.m_Normal ), normalDelta ) );
		_mm_storeu_ps( out.m_Tangent.Base(), _mm_blend_ps( _mm_add_ps( tangent, normalDelta ), tangent, 8 ) );
		NormalizeFlexFrame( out );
	}
}

void FlexMesh( const CStudioPacket &draw, int meshIndex, CStudioScratch &scratch, bool resolveCpu )
{
	scratch.m_FlexedMesh = -1;
	if ( !draw.m_State.m_Config.bFlex || ( draw.m_Flags & STUDIORENDER_DRAW_NO_FLEXES ) )
		return;
	const auto &model = *draw.m_List.m_pModel;
	const auto &mesh = model.m_Meshes[meshIndex];
	if ( !mesh.m_Flexes.m_Count )
		return;
	unsigned &meshEpoch = scratch.m_FlexMeshEpoch[meshIndex];
	const unsigned epoch = scratch.m_FaceEpoch;
	if ( ( meshEpoch & ~kMeshFlexFlags ) == epoch )
	{
		if ( meshEpoch & kMeshDeformed )
		{
			scratch.m_FlexedMesh = meshIndex;
			if ( resolveCpu && !( meshEpoch & kMeshCpuResolved ) )
			{
				ResolveFlexMesh( model, mesh, scratch, scratch.m_FlexTouchedCount[meshIndex] );
				meshEpoch |= kMeshCpuResolved;
			}
		}
		return;
	}
	meshEpoch = epoch;

	int touched = 0;
	const int vertexLimit = mesh.m_LodVertexCount[draw.m_List.m_Lod];
	const bool adjusted = !model.m_Eyes.IsEmpty();
	const float *pCurrent = adjusted ? scratch.m_FlexWeights.Base() : draw.m_pFlexWeights;
	const float *pDelayed = adjusted ? scratch.m_FlexDelayedWeights.Base() : draw.m_pFlexDelayedWeights;
	if ( !pDelayed )
		pDelayed = pCurrent;
	const bool sameWeights = pCurrent == pDelayed;
	const __m256 scale = _mm256_set1_ps( model.m_FlexScale );
	for ( int i = mesh.m_Flexes.m_First; i < mesh.m_Flexes.m_First + mesh.m_Flexes.m_Count; ++i )
	{
		const auto &flex = model.m_Flexes[i];
		// The packet carries full model-sized weight spans; admission validates every authored index.
		const int left = flex.m_Weight;
		const int right = flex.m_PairWeight;
		const float currentWeight = pCurrent ? pCurrent[left] : 0.0f;
		const float delayedWeight = pDelayed ? pDelayed[left] : 0.0f;
		const float rightCurrentWeight = right >= 0 && pCurrent ? pCurrent[right] : currentWeight;
		const float rightDelayedWeight = right >= 0 && pDelayed ? pDelayed[right] : delayedWeight;
		const auto &target = flex.m_Target;
		if ( currentWeight == 0.0f && delayedWeight == 0.0f && rightCurrentWeight == 0.0f &&
		    rightDelayedWeight == 0.0f && ( target[0] >= 0.0f || target[3] <= 0.0f ) )
			continue;
		const float current = Ramp( target, currentWeight );
		const float delayed = sameWeights ? current : Ramp( target, delayedWeight );
		const float rightCurrent = right >= 0 ? Ramp( target, rightCurrentWeight ) : current;
		const float rightDelayed = right < 0 ? delayed : sameWeights ? rightCurrent :
		                                                               Ramp( target, rightDelayedWeight );
		if ( Max( Max( current, delayed ), Max( rightCurrent, rightDelayed ) ) < 0.001f )
			continue;
		const bool uniform = current == delayed && current == rightCurrent && current == rightDelayed;
		const __m256 uniformFactor = _mm256_mul_ps( scale, _mm256_set1_ps( current ) );

		for ( int j = flex.m_Deltas.m_First; j < flex.m_Deltas.m_First + flex.m_Deltas.m_Count; ++j )
		{
			const auto &delta = model.m_FlexDeltas[j];
			if ( delta.m_Vertex >= vertexLimit )
				continue;
			__m256 factor = uniformFactor;
			if ( !uniform )
			{
				const float speed = static_cast<float>( delta.m_Speed ) * kByteWeight;
				const float a = Lerp( speed, delayed, current );
				const float b = Lerp( speed, rightDelayed, rightCurrent );
				const float weight = Lerp( static_cast<float>( delta.m_Side ) * kByteWeight, a, b );
				if ( weight == 0.0f )
					continue;
				factor = _mm256_mul_ps( scale, _mm256_set1_ps( weight ) );
			}

			const int vertexIndex = mesh.m_Vertices.m_First + delta.m_Vertex;
			auto &out = scratch.m_FlexOffsets[vertexIndex];
			__m256 sum = _mm256_setzero_ps();
			if ( scratch.m_FlexVertexEpoch[vertexIndex] != epoch )
			{
				scratch.m_FlexVertexEpoch[vertexIndex] = epoch;
				scratch.m_FlexTouched[mesh.m_Vertices.m_First + touched++] = delta.m_Vertex;
			}
			else
				sum = _mm256_loadu_ps( out.m_Data );
			const auto packed = _mm_loadu_si128( reinterpret_cast<const __m128i *>( &delta ) );
			const auto fixed = _mm256_cvtepi32_ps( _mm256_cvtepi16_epi32( packed ) );
			_mm256_storeu_ps( out.m_Data, _mm256_fmadd_ps( fixed, factor, sum ) );
		}
	}
	if ( !touched )
		return;
	meshEpoch |= kMeshDeformed;
	scratch.m_FlexedMesh = meshIndex;
	scratch.m_FlexTouchedCount[meshIndex] = touched;
	if ( resolveCpu )
	{
		ResolveFlexMesh( model, mesh, scratch, touched );
		meshEpoch |= kMeshCpuResolved;
	}
}

const CStudioFlexResult *FindFlexVertex( const CStudioScratch &scratch, const CPreparedMesh &mesh, int sourceVertex )
{
	const int index = mesh.m_Vertices.m_First + sourceVertex;
	return scratch.m_FlexVertexEpoch[index] == scratch.m_FaceEpoch ? &scratch.m_FlexVertices[index] : nullptr;
}

bool IsMouthMaterial( IMaterial &material )
{
	static unsigned clientShaderToken;
	if ( auto *pVar = material.FindVarFast( "$clientShader", &clientShaderToken ) )
		return !V_stricmp( pVar->GetStringValue(), "MouthShader" );
	return false;
}

float MouthLight( const CStudioScratch &scratch, const Vector &normal )
{
	return scratch.m_MouthGammaIllumination * Max( 0.0f, DotProduct( normal, scratch.m_MouthInward ) );
}

bool BindFaceMaterial( IMatRenderContext &ctx, const CStudioPacket &draw, const CPreparedStrip &strip,
                       CStudioScratch &scratch, IMaterial &material )
{
	const auto &model = *draw.m_List.m_pModel;
	const int eyeIndex = model.m_Meshes[strip.m_Mesh].m_Eye;
	const auto &config = draw.m_State.m_Config;
	if ( eyeIndex >= 0 )
	{
		if ( !config.bEyes )
			return false;
		const auto &eye = model.m_Eyes[eyeIndex];
		const auto &pose = scratch.m_Eyes[eyeIndex];
		static unsigned origin, up, irisU, irisV, glintU, glintV, glint;
		SetVector( material, "$eyeorigin", origin, pose.m_Origin.Base(), 3 );
		SetVector( material, "$eyeup", up, eye.m_Up.Base(), 3 );
		SetVector( material, "$irisu", irisU, pose.m_IrisU.Base(), 4 );
		SetVector( material, "$irisv", irisV, pose.m_IrisV.Base(), 4 );
		SetVector( material, "$glintu", glintU, pose.m_GlintU.Base(), 4 );
		SetVector( material, "$glintv", glintV, pose.m_GlintV.Base(), 4 );
		if ( auto *pVar = material.FindVarFast( "$glint", &glint ) )
			pVar->SetTextureValue( GlintTexture( ctx, draw.m_State, eye, pose ) );
	}
	if ( model.m_Mouth.m_Bone >= 0 && IsMouthMaterial( material ) )
	{
		if ( !config.bTeeth || draw.m_State.m_Alpha <= 0.0f )
			return false;
		static unsigned illumination, forward;
		if ( auto *pVar = material.FindVarFast( "$illumfactor", &illumination ) )
			pVar->SetFloatValue( scratch.m_MouthIllumination );
		SetVector( material, "$forward", forward, scratch.m_MouthInward.Base(), 3 );
	}
	return true;
}
} // namespace studio
