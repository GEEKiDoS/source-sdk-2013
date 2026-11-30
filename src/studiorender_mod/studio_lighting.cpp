// Installs captured material-context lighting and answers synchronous linear-space lighting queries.
#include "studio_internal.h"

#include "materialsystem/imaterialsystemhardwareconfig.h"

#include <cfloat>
#include <cmath>

namespace studio
{
void ApplyStudioLighting( IMatRenderContext &ctx, const CStudioState &state )
{
	// The SDK setter takes a non-const array but only reads its six entries.
	ctx.SetAmbientLightCube( const_cast<Vector4D *>( state.m_AmbientCube ) );
	if ( state.m_Config.bSoftwareLighting || !state.m_LocalLightCount )
	{
		ctx.DisableAllLocalLights();
		return;
	}

	const int maxLights = HardwareConfig().MaxNumLights();
	const int count = MIN( state.m_LocalLightCount, maxLights );
	int i = 0;
	for ( ; i < count; ++i )
		ctx.SetLight( i, state.m_LocalLights[i] );
	const LightDesc_t disabled{};
	for ( ; i < maxLights; ++i )
		ctx.SetLight( i, disabled );
}

namespace
{
float SpotCone( const LightDesc_t &light, const Vector &toLight )
{
	const float cone = -DotProduct( toLight, light.m_Direction );
	if ( cone <= light.m_PhiDot )
		return 0.0f;
	if ( cone >= light.m_ThetaDot )
		return 1.0f;

	const float fraction = ( cone - light.m_PhiDot ) / ( light.m_ThetaDot - light.m_PhiDot );
	return light.m_Falloff == 0.0f || light.m_Falloff == 1.0f ? fraction : std::pow( fraction, light.m_Falloff );
}

float LightStrength( const LightDesc_t &light, const Vector &point, const Vector &normal, float amount )
{
	const bool directional = light.m_Type == MATERIAL_LIGHT_DIRECTIONAL;
	Vector toLight = directional ? -light.m_Direction : light.m_Position - point;
	const float distanceSquared = toLight.LengthSqr();
	if ( light.m_Range != 0.0f && distanceSquared > light.m_Range * light.m_Range )
		return 0.0f;

	const bool spot = light.m_Type == MATERIAL_LIGHT_SPOT;
	if ( spot || ( !directional && amount == -FLT_MAX ) )
		VectorNormalizeFast( toLight );
	if ( amount == -FLT_MAX )
	{
		// Directional incidence uses the authored direction, not the normalized delta used for point lights.
		amount = DotProduct( normal, toLight );
	}
	if ( amount <= 0.0f )
		return 0.0f;
	if ( spot )
		amount *= SpotCone( light, toLight );

	const unsigned flags = light.m_Flags;
	float attenuation = flags & LIGHTTYPE_OPTIMIZATIONFLAGS_HAS_ATTENUATION0 ? light.m_Attenuation0 : FLT_EPSILON;
	if ( flags & LIGHTTYPE_OPTIMIZATIONFLAGS_HAS_ATTENUATION1 )
		attenuation += light.m_Attenuation1 * FastSqrt( distanceSquared );
	if ( flags & LIGHTTYPE_OPTIMIZATIONFLAGS_HAS_ATTENUATION2 )
		attenuation += light.m_Attenuation2 * distanceSquared;
	return amount / attenuation;
}
} // namespace

void ComputeLighting( const Vector *pAmbient, int lightCount, const LightDesc_t *pLights, const Vector &point,
                      const Vector &normal, Vector &lighting, float directionalAmount )
{
	VectorScale( pAmbient[normal.x > 0.0f ? 0 : 1], normal.x * normal.x, lighting );
	VectorMA( lighting, normal.y * normal.y, pAmbient[normal.y > 0.0f ? 2 : 3], lighting );
	VectorMA( lighting, normal.z * normal.z, pAmbient[normal.z > 0.0f ? 4 : 5], lighting );

	// Both stock queries accumulate only the four material light slots, even if given more descriptors.
	const int count = MIN( lightCount, kLocalLights );
	for ( int i = 0; i < count; ++i )
	{
		const LightDesc_t &light = pLights[i];
		if ( light.m_Type == MATERIAL_LIGHT_DISABLE )
			continue;
		const float strength = LightStrength( light, point, normal, directionalAmount );
		if ( strength > 0.0f )
			VectorMA( lighting, strength, light.m_Color, lighting );
	}
}
} // namespace studio
