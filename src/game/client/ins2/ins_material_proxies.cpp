//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 client material proxies:
//          - CauseOfDeath (C:0x1802cece0 Init, C:0x1802cf110 OnBind,
//            C:0x1802cbdb0 dtor, C:0x1806f1628 vtable)
//            Fixes "proxy CauseOfDeath not found!" on INS2 player/helmet/gear VMTs.
//          - IronsightVectorResult (C:0x1802f3930 Init, C:0x1802f3cf0 OnBind)
//          - Scope (C:0x1802F42E0) & ScopeGeometry (C:0x1802f39a0)
//
//=============================================================================//
#include "cbase.h"
#include <KeyValues.h>
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/itexture.h"
#include "materialsystem/imaterialsystem.h"
#include "functionproxy.h"
#include "l4d2/effects/c_cs_ragdoll.h"
#include "ins2/ins_weapon_entity.h"
#include "c_baseplayer.h"
#include "ins2/ins_player_shared.h"
#include "iviewrender.h"
#include "view_shared.h"
#include "mathlib/vmatrix.h"
#include "filesystem.h"
#include "igamesystem.h"
#include "tier1/fmtstr.h"
#include "view.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

//-----------------------------------------------------------------------------
// CCauseOfDeathProxy — ported from INS2 client.dll
//   Factory: C:0x180029220 -> C:0x1802ccc20
//   Vtable:  C:0x1806f1628
//   Init:    C:0x1802cece0
//   OnBind:  C:0x1802cf110
//   Dtor:    C:0x1802cbdb0
//
// Reads $detailscale, $detailblendfactor, optional $detailroughnessinvertmix,
// $detailroughnessmultiplier, $detailroughnessblendfactor, and loads charred/
// blownup detail textures ("models/player/char_burned", "models/player/char_blownup").
// OnBind checks whether the bound entity (or its move parent) is a burning/charred
// ragdoll (DMG_BURN = 0x8) or blast ragdoll (DMG_BLAST = 0x40), switching $detail
// and detail blend/scale accordingly; living players get $detailblendfactor = 0.0f
// and $detailscale = -1.0f (matching C:0x1802cf2c8).
//-----------------------------------------------------------------------------
class CCauseOfDeathProxy : public CResultProxy
{
public:
	CCauseOfDeathProxy()
		: m_pCharredTexture( NULL )
		, m_pBlownupTexture( NULL )
		, m_pDetailScale( NULL )
		, m_pDetailBlendFactor( NULL )
		, m_pDetailRoughnessInvertMix( NULL )
		, m_pDetailRoughnessMultiplier( NULL )
		, m_pDetailRoughnessBlendFactor( NULL )
	{
	}

	virtual ~CCauseOfDeathProxy() OVERRIDE
	{
		// C:0x1802cbdb0: DecrementReferenceCount on both cached ITexture*
		if ( m_pCharredTexture )
		{
			m_pCharredTexture->DecrementReferenceCount();
			m_pCharredTexture = NULL;
		}
		if ( m_pBlownupTexture )
		{
			m_pBlownupTexture->DecrementReferenceCount();
			m_pBlownupTexture = NULL;
		}
	}

	virtual bool Init( IMaterial *pMaterial, KeyValues *pKeyValues ) OVERRIDE
	{
		if ( !CResultProxy::Init( pMaterial, pKeyValues ) )
			return false;

		bool bFound = false;
		m_pDetailScale = pMaterial->FindVar( "$detailscale", &bFound, true );
		if ( !bFound )
		{
			DevWarning( "Couldn't find $detailscale and/or $detailblendfactor on %s\n", pMaterial->GetName() );
			return false;
		}

		m_pDetailBlendFactor = pMaterial->FindVar( "$detailblendfactor", &bFound, true );
		if ( !bFound )
		{
			DevWarning( "Couldn't find $detailscale and/or $detailblendfactor on %s\n", pMaterial->GetName() );
			return false;
		}

		bool bOptionalFound = false;
		m_pDetailRoughnessInvertMix = pMaterial->FindVar( "$detailroughnessinvertmix", &bOptionalFound, false );
		if ( !bOptionalFound )
			m_pDetailRoughnessInvertMix = NULL;
		m_pDetailRoughnessMultiplier = pMaterial->FindVar( "$detailroughnessmultiplier", &bOptionalFound, false );
		if ( !bOptionalFound )
			m_pDetailRoughnessMultiplier = NULL;
		m_pDetailRoughnessBlendFactor = pMaterial->FindVar( "$detailroughnessblendfactor", &bOptionalFound, false );
		if ( !bOptionalFound )
			m_pDetailRoughnessBlendFactor = NULL;

		const char *pszCharred = pKeyValues->GetString( "charred_tex", "models/player/char_burned" );
		m_pCharredTexture = materials->FindTexture( pszCharred, TEXTURE_GROUP_MODEL, true );
		if ( m_pCharredTexture )
			m_pCharredTexture->IncrementReferenceCount();

		const char *pszBlownup = pKeyValues->GetString( "blownup_tex", "models/player/char_blownup" );
		m_pBlownupTexture = materials->FindTexture( pszBlownup, TEXTURE_GROUP_MODEL, true );
		if ( m_pBlownupTexture )
			m_pBlownupTexture->IncrementReferenceCount();

		return true;
	}

	virtual void OnBind( void *pArg ) OVERRIDE
	{
		if ( !pArg )
			return;

		C_BaseEntity *pEntity = BindArgToEntity( pArg );
		if ( !pEntity )
			return;

		// C:0x1802cf137..0x1802cf1e6: check entity or its move parent for ragdoll.
		C_CSRagdoll *pRagdoll = dynamic_cast<C_CSRagdoll *>( pEntity );
		if ( !pRagdoll )
		{
			C_BaseEntity *pParent = pEntity->GetMoveParent();
			if ( pParent )
				pRagdoll = dynamic_cast<C_CSRagdoll *>( pParent );
		}

		// C_CSRagdoll in L4D2 tracks fire death via EF_DIMLIGHT/OnFire (no INS2 m_iDamageBits);
		// check burning state on the entity or ragdoll for DMG_BURN (0x8) charred detail overlay.
		const bool bBurned = ( pRagdoll != NULL ) && ( pEntity->IsEffectActive( EF_BRIGHTLIGHT ) || ( pEntity->GetFlags() & FL_ONFIRE ) != 0 );

		if ( bBurned && m_pCharredTexture && m_pResult )
		{
			// C:0x1802cf1f1: DMG_BURN branch (blend=1.0, scale=2.0, invMix=1.0, mult=2.0, roughBlend=1.0)
			m_pResult->SetTextureValue( m_pCharredTexture );
			m_pDetailBlendFactor->SetFloatValue( 1.0f );
			m_pDetailScale->SetFloatValue( 2.0f );
			if ( m_pDetailRoughnessInvertMix )
				m_pDetailRoughnessInvertMix->SetFloatValue( 1.0f );
			if ( m_pDetailRoughnessMultiplier )
				m_pDetailRoughnessMultiplier->SetFloatValue( 2.0f );
			if ( m_pDetailRoughnessBlendFactor )
				m_pDetailRoughnessBlendFactor->SetFloatValue( 1.0f );
			return;
		}

		// C:0x1802cf2c8: default (living player / non-burned/non-blast ragdoll)
		// blend=0.0, scale=-1.0, roughBlend=0.0
		m_pDetailBlendFactor->SetFloatValue( 0.0f );
		m_pDetailScale->SetFloatValue( -1.0f );
		if ( m_pDetailRoughnessBlendFactor )
			m_pDetailRoughnessBlendFactor->SetFloatValue( 0.0f );
	}

private:
	ITexture *m_pCharredTexture;
	ITexture *m_pBlownupTexture;
	IMaterialVar *m_pDetailScale;
	IMaterialVar *m_pDetailBlendFactor;
	IMaterialVar *m_pDetailRoughnessInvertMix;
	IMaterialVar *m_pDetailRoughnessMultiplier;
	IMaterialVar *m_pDetailRoughnessBlendFactor;
};

EXPOSE_INTERFACE( CCauseOfDeathProxy, IMaterialProxy, "CauseOfDeath" IMATERIAL_PROXY_INTERFACE_VERSION );

//-----------------------------------------------------------------------------
// CIronsightVectorResult — ported from INS2 client.dll (C:0x1802f3930 / C:0x1802f3cf0)
// Lerps resultVar (e.g. $envmaptint on optic_lense.vmt) between ResultDefault
// and ResultZoomed by local weapon ironsight state.
//-----------------------------------------------------------------------------
class CIronsightVectorResult : public CResultProxy
{
public:
	CIronsightVectorResult()
		: m_vecDefault( 0.0f, 0.0f, 0.0f )
		, m_vecZoomed( 0.0f, 0.0f, 0.0f )
	{
	}

	virtual bool Init( IMaterial *pMaterial, KeyValues *pKeyValues ) OVERRIDE
	{
		const char *pszDef = pKeyValues->GetString( "ResultDefault", "0 0 0" );
		const char *pszZoom = pKeyValues->GetString( "ResultZoomed", "0 0 0" );
		sscanf( pszDef, "%f %f %f", &m_vecDefault.x, &m_vecDefault.y, &m_vecDefault.z );
		sscanf( pszZoom, "%f %f %f", &m_vecZoomed.x, &m_vecZoomed.y, &m_vecZoomed.z );
		return CResultProxy::Init( pMaterial, pKeyValues );
	}

	virtual void OnBind( void *pArg ) OVERRIDE
	{
		if ( !m_pResult )
			return;

		float flFrac = 0.0f;
		C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
		if ( pLocal )
		{
			C_WeaponINSBase *pWpn = dynamic_cast<C_WeaponINSBase *>( pLocal->GetActiveWeapon() );
			if ( pWpn && pWpn->IsIronsighted() )
				flFrac = 1.0f;
		}

		Vector vecOut;
		VectorLerp( m_vecDefault, m_vecZoomed, flFrac, vecOut );
		m_pResult->SetVecValue( vecOut.x, vecOut.y, vecOut.z );
	}

private:
	Vector m_vecDefault;
	Vector m_vecZoomed;
};

EXPOSE_INTERFACE( CIronsightVectorResult, IMaterialProxy, "IronsightVectorResult" IMATERIAL_PROXY_INTERFACE_VERSION );

//-----------------------------------------------------------------------------
// CScopeMaterialProxy: INS2 "Scope" OnBind C:0x1802F42E0 binds the lens ($basetexture of
// lense_rt) to the _rt_Scope picture-in-picture render. L4I2 has no PiP pass (§1, no in-scope
// zoom; user decision: a second scene render lacked the main view's shadows). The lens
// materials are replaced by CINS2LensMaterialFixups with a Refract material that shows the
// already rendered frame behind the optic (1x); this proxy only satisfies the VMT.
//-----------------------------------------------------------------------------
class CScopeMaterialProxy : public IMaterialProxy
{
public:
	CScopeMaterialProxy() : m_pMaterial( NULL ) {}

	virtual bool Init( IMaterial *pMaterial, KeyValues *pKeyValues ) OVERRIDE
	{
		m_pMaterial = pMaterial;
		return true;
	}

	virtual void OnBind( void *pArg ) OVERRIDE {}
	virtual void Release() OVERRIDE { delete this; }
	virtual IMaterial *GetMaterial() OVERRIDE { return m_pMaterial; }

private:
	IMaterial *m_pMaterial;
};

EXPOSE_INTERFACE( CScopeMaterialProxy, IMaterialProxy, "Scope" IMATERIAL_PROXY_INTERFACE_VERSION );

//-----------------------------------------------------------------------------
// CScopeGeometryProxy: INS2 ScopeGeometry (Init C:0x1802F39A0, OnBind C:0x1802F3D80), used by
// models/weapons/optics/parallax_mask (the scope shadow). The mask moves with the angle between
// the eye ray (MainViewOrigin → optic "scope_origin") and the scope axis ("scope_origin" →
// "scope_align") of the optics viewmodel attachment:
//   x = ipow( dyaw / parallaxAngleX, parallaxExponent ) * g^2
//   y = ipow( -dpitch / parallaxAngleY, parallaxExponent ) * g^2
// with g = lerp( scopeGeometry, scopeGeometryZoomed, ADS fraction ); the texture transform is
// T(.5) * S(lerp( textureScale, textureScaleZoomed, ADS fraction )) * T(x, y) * T(-.5) (a 2D
// offset when the var is not a matrix). Not ported: with the player's bipod flag INS2 lerps the
// scale by the bipod countdown (C:0x1803971E0); the port has no bipod countdown and uses ADS.
//-----------------------------------------------------------------------------
class CScopeGeometryProxy : public IMaterialProxy
{
public:
	CScopeGeometryProxy()
		: m_pMaterial( NULL )
		, m_pTextureTransformVar( NULL )
		, m_flScopeGeometry( 0.0f )
		, m_flScopeGeometryZoomed( 0.0f )
		, m_flParallaxAngleX( 0.0f )
		, m_flParallaxAngleY( 0.0f )
		, m_nParallaxExponent( 3 )
	{
	}

	virtual bool Init( IMaterial *pMaterial, KeyValues *pKeyValues ) OVERRIDE
	{
		m_pMaterial = pMaterial;
		const char *pszVar = pKeyValues->GetString( "textureScrollVar", NULL );
		if ( !pszVar )
			return false;
		bool bFound = false;
		m_pTextureTransformVar = pMaterial->FindVar( pszVar, &bFound, false );
		if ( !bFound )
			return false;
		m_TextureScale.Init( pMaterial, pKeyValues, "textureScale", 1.0f );
		m_TextureScaleZoomed.Init( pMaterial, pKeyValues, "textureScaleZoomed", 1.0f );
		m_flScopeGeometry = pKeyValues->GetFloat( "scopeGeometry" );
		m_flScopeGeometryZoomed = pKeyValues->GetFloat( "scopeGeometryZoomed" );
		m_flParallaxAngleX = pKeyValues->GetFloat( "parallaxAngleX" );
		m_flParallaxAngleY = pKeyValues->GetFloat( "parallaxAngleY" );
		m_nParallaxExponent = pKeyValues->GetInt( "parallaxExponent", 3 );
		return true;
	}

	// C:0x180084C10: integer power, reciprocal for a negative exponent.
	static float IntPow( float flBase, int nExponent )
	{
		float flResult = 1.0f;
		for ( unsigned int n = abs( nExponent ); ; flBase *= flBase )
		{
			if ( n & 1 )
				flResult *= flBase;
			n >>= 1;
			if ( !n )
				break;
		}
		return nExponent < 0 ? 1.0f / flResult : flResult;
	}

	virtual void OnBind( void *pArg ) OVERRIDE
	{
		C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
		if ( !pLocal )
			return;
		C_WeaponINSBase *pWeapon = ToINSWeapon( pLocal->GetActiveWeapon() );
		const float flAds = pWeapon ? pWeapon->GetRenderIronsightFraction() : 0.0f;
		float flX = 0.0f, flY = 0.0f;
		C_BaseAnimating *pOptic = pWeapon ? pWeapon->GetOpticViewAttachment() : NULL;
		const int iOrigin = pOptic ? pOptic->LookupAttachment( "scope_origin" ) : 0;
		const int iAlign = pOptic ? pOptic->LookupAttachment( "scope_align" ) : 0;
		if ( iOrigin > 0 && iAlign > 0 )
		{
			Vector vecOrigin, vecAlign;
			pOptic->GetAttachment( iOrigin, vecOrigin );
			pOptic->GetAttachment( iAlign, vecAlign );
			QAngle angScope, angEye;
			VectorAngles( vecAlign - vecOrigin, angScope );
			VectorAngles( vecOrigin - MainViewOrigin(), angEye );
			const float flGeometry = ( m_flScopeGeometryZoomed - m_flScopeGeometry ) * flAds + m_flScopeGeometry;
			const float flPitch = AngleDiff( angEye.x, angScope.x );
			const float flYaw = AngleDiff( angEye.y, angScope.y );
			flX = IntPow( flYaw / m_flParallaxAngleX, m_nParallaxExponent ) * flGeometry * flGeometry;
			flY = IntPow( -( flPitch / m_flParallaxAngleY ), m_nParallaxExponent ) * flGeometry * flGeometry;
		}

		if ( m_pTextureTransformVar->GetType() != MATERIAL_VAR_TYPE_MATRIX )
		{
			m_pTextureTransformVar->SetVecValue( flX, flY );
			return;
		}
		VMatrix mat, step;
		MatrixBuildTranslation( mat, -0.5f, -0.5f, 0.0f );
		MatrixBuildTranslation( step, flX, flY, 0.0f );
		mat = step * mat;
		const float flScaleDefault = m_TextureScale.GetFloat();
		const float flScale = ( m_TextureScaleZoomed.GetFloat() - flScaleDefault ) * flAds + flScaleDefault;
		if ( flScale != 1.0f )
		{
			MatrixBuildScale( step, flScale, flScale, 1.0f );
			mat = step * mat;
		}
		MatrixBuildTranslation( step, 0.5f, 0.5f, 0.0f );
		mat = step * mat;
		m_pTextureTransformVar->SetMatrixValue( mat );
	}

	virtual void Release() OVERRIDE { delete this; }
	virtual IMaterial *GetMaterial() OVERRIDE { return m_pMaterial; }

private:
	IMaterial *m_pMaterial;
	IMaterialVar *m_pTextureTransformVar;
	CFloatInput m_TextureScale;
	CFloatInput m_TextureScaleZoomed;
	float m_flScopeGeometry;
	float m_flScopeGeometryZoomed;
	float m_flParallaxAngleX;
	float m_flParallaxAngleY;
	int m_nParallaxExponent;
};

EXPOSE_INTERFACE( CScopeGeometryProxy, IMaterialProxy, "ScopeGeometry" IMATERIAL_PROXY_INTERFACE_VERSION );

//-----------------------------------------------------------------------------
// L4I2ScopeImage (L4I2 scope lens, no INS2 counterpart): INS2 renders the scope image from the
// optic's "scope_origin" along the weapon axis (C:0x1802F6820), so the lens shows where the
// weapon aims wherever the eye is. The 1x lens reads the pre-viewmodel frame in screen space;
// $sceneoffset (resultVar) shifts that lookup by the screen distance from the lens centre to the
// point the weapon aims at (the aim cache direction, C:0x1802C2DD0), both projected with the
// main view.
//-----------------------------------------------------------------------------
class CL4I2ScopeImageProxy : public IMaterialProxy
{
public:
	CL4I2ScopeImageProxy() : m_pMaterial( NULL ), m_pResult( NULL ) {}

	virtual bool Init( IMaterial *pMaterial, KeyValues *pKeyValues ) OVERRIDE
	{
		m_pMaterial = pMaterial;
		bool bFound = false;
		m_pResult = pMaterial->FindVar( pKeyValues->GetString( "resultVar", "" ), &bFound, false );
		return bFound;
	}

	// Main-view projection of a world point to [0,1] screen UV (y down).
	static bool ProjectToScreen( const Vector &vecPoint, Vector2D &uv )
	{
		const CViewSetup *pSetup = view->GetPlayerViewSetup();
		const Vector vecDelta = vecPoint - pSetup->origin;
		const float flForward = DotProduct( vecDelta, MainViewForward() );
		if ( flForward <= 0.001f )
			return false;
		const float flTanX = tanf( DEG2RAD( pSetup->fov * 0.5f ) );
		const float flAspect = pSetup->height > 0 ? (float)pSetup->width / (float)pSetup->height : 1.0f;
		const float flX = DotProduct( vecDelta, MainViewRight() ) / ( flForward * flTanX );
		const float flY = DotProduct( vecDelta, MainViewUp() ) / ( flForward * flTanX / flAspect );
		uv.Init( 0.5f + 0.5f * flX, 0.5f - 0.5f * flY );
		return true;
	}

	virtual void OnBind( void *pArg ) OVERRIDE
	{
		Vector2D offset( 0.0f, 0.0f );
		C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
		C_WeaponINSBase *pWeapon = pLocal ? ToINSWeapon( pLocal->GetActiveWeapon() ) : NULL;
		C_BaseAnimating *pOptic = pWeapon ? pWeapon->GetOpticViewAttachment() : NULL;
		const CINSPlayerShared *pShared = pLocal ? INS2_GetPlayerShared( pLocal ) : NULL;
		const int iOrigin = pOptic ? pOptic->LookupAttachment( "scope_origin" ) : 0;
		if ( iOrigin > 0 && pShared )
		{
			Vector vecLens, vecAimDir;
			pOptic->GetAttachment( iOrigin, vecLens );
			AngleVectors( pShared->m_angAim, &vecAimDir );
			Vector2D uvLens, uvAim;
			if ( ProjectToScreen( vecLens, uvLens ) && ProjectToScreen( MainViewOrigin() + vecAimDir * MAX_TRACE_LENGTH, uvAim ) )
				offset = uvAim - uvLens;
		}
		m_pResult->SetVecValue( offset.x, offset.y );
	}

	virtual void Release() OVERRIDE { delete this; }
	virtual IMaterial *GetMaterial() OVERRIDE { return m_pMaterial; }

private:
	IMaterial *m_pMaterial;
	IMaterialVar *m_pResult;
};

EXPOSE_INTERFACE( CL4I2ScopeImageProxy, IMaterialProxy, "L4I2ScopeImage" IMATERIAL_PROXY_INTERFACE_VERSION );

//-----------------------------------------------------------------------------
// INS2 optic materials, fixed up when the materials are known: once per level for every loaded
// material and again for each viewmodel attachment model as it is created (its materials may
// load after LevelInitPostEntity).
//
// Scope lens (lense_rt, the _rt_Scope surface in INS2): L4I2 has no scope render, so the lens
// becomes L4I2_ScopeLens: the scene captured before the viewmodel pass (_rt_L4I2Scope) at each
// pixel's own screen position, under INS2's scope shadow (models/weapons/optics/parallax_mask,
// which INS2 draws over the whole _rt_Scope image, C:0x1802F6820). The mask's ScopeGeometry
// proxy parameters come from parallax_mask.vmt and drive $masktransform.
//
// Optic glass (optic_lense, aimpoint_lense, eotech_lense, ...) is a translucent
// VertexLitGeneric with $phong, $bumpmap and $envmap whose base alpha is its coverage.
// These VMTs author the env-mask source as "normalmapalphaenvmapmask" "1" without the "$",
// which the material system does not parse. The DX12 PBR adapter then masks the cubemap
// with base alpha by default for Phong (stdshaders_dx12/cpp/pbr_helper.cpp, envmap mask
// mode 2), and that mode drops base alpha from coverage (pbr_model_ps51.fxc), so the glass
// draws opaque; INS2 draws it see-through (S8). Honouring the authored key selects the
// normal-alpha env mask (mode 3) and keeps base-alpha coverage. Restricted to translucent
// VertexLitGeneric materials whose VMT carries the unprefixed key.
//-----------------------------------------------------------------------------
static void INS2_FixupOpticMaterial( IMaterial *pMaterial )
{
	if ( !pMaterial || pMaterial->IsErrorMaterial() )
		return;
	if ( V_stristr( pMaterial->GetName(), "models/weapons/optics/lense_rt" ) )
	{
		if ( V_stristr( pMaterial->GetShaderName(), "L4I2_ScopeLens" ) )
			return;
		KeyValues *pLens = new KeyValues( "L4I2_ScopeLens" );
		pLens->SetString( "$basetexture", "_rt_L4I2Scope" );
		pLens->SetString( "$masktexture", "models/weapons/optics/parallax_mask" );
		pLens->SetInt( "$model", 1 );
		KeyValues *pMaskVmt = new KeyValues( "vmt" );
		if ( pMaskVmt->LoadFromFile( filesystem, "materials/models/weapons/optics/parallax_mask.vmt", "GAME" ) )
		{
			if ( KeyValues *pGeometry = pMaskVmt->FindKey( "Proxies/ScopeGeometry" ) )
			{
				KeyValues *pProxy = pGeometry->MakeCopy();
				pProxy->SetString( "textureScrollVar", "$masktransform" );
				// Deviation (user request): INS2's angles leave part of the image visible at the hip
				// pose (about 15 deg yaw / 6-13 deg pitch off the scope axis); the lens shadow covers
				// it unless the eye looks along the weapon axis, so the angles are a quarter.
				const float kScopeShadowTightening = 4.0f;
				pProxy->SetFloat( "parallaxAngleX", pGeometry->GetFloat( "parallaxAngleX" ) / kScopeShadowTightening );
				pProxy->SetFloat( "parallaxAngleY", pGeometry->GetFloat( "parallaxAngleY" ) / kScopeShadowTightening );
				pLens->FindKey( "Proxies", true )->AddSubKey( pProxy );
			}
		}
		pMaskVmt->deleteThis();
		pLens->FindKey( "Proxies", true )->FindKey( "L4I2ScopeImage", true )->SetString( "resultVar", "$sceneoffset" );
		pMaterial->SetShaderAndParams( pLens );
		pLens->deleteThis();
		return;
	}
	if ( !pMaterial->IsTranslucent() || pMaterial->GetMaterialVarFlag( MATERIAL_VAR_NORMALMAPALPHAENVMAPMASK ) ||
		!V_stristr( pMaterial->GetShaderName(), "VertexLitGeneric" ) )
		return;
	bool bFound = false;
	IMaterialVar *pEnvmap = pMaterial->FindVar( "$envmap", &bFound, false );
	if ( !bFound || !pEnvmap->IsDefined() )
		return;
	KeyValues *pVmt = new KeyValues( "vmt" );
	if ( pVmt->LoadFromFile( filesystem, CFmtStr( "materials/%s.vmt", pMaterial->GetName() ), "GAME" ) &&
		pVmt->GetInt( "normalmapalphaenvmapmask", 0 ) != 0 )
	{
		pMaterial->SetMaterialVarFlag( MATERIAL_VAR_NORMALMAPALPHAENVMAPMASK, true );
		pMaterial->RecomputeStateSnapshots();
	}
	pVmt->deleteThis();
}

//-----------------------------------------------------------------------------
// Deviation (user request, 2026-11-28): INS2 weapon materials (VertexLitGeneric under
// models/weapons/, the Phong + tinted-cubemap look) draw through PBR_Specular. Their albedo is
// near black (weapon_m4a1_dm averages sRGB 20/255) and INS2 builds the look from Phong
// highlights; under the legacy PBR adapter their $envmaptint (mostly 0.007) all but removes
// the image-based reflections as well, so the guns went pitch black in shadow. Kept:
// $basetexture (diffuse), $bumpmap, $color, $alphatest, $nocull, proxies. Added: untinted
// env_cubemap reflections, F0 = $phongtint x clamp( 0.2 x $phongboost, 0.06, 0.6 ), roughness
// from the Blinn-Phong exponent ( 2 / ( n + 2 ) )^(1/4) + 0.1 ($phongexponent, else 40) (user
// follow-up: a little rougher and more metallic). Not carried: Phong / envmap masks
// ($normalmapalphaenvmapmask, $basemapluminancephongmask, $phongexponenttexture), $rimlight,
// $halflambert, self-illumination (the M9 night-sight $selfillummask: through
// PBR_VertexLitGeneric the slide stayed black). Translucent materials (optic glass) stay as
// authored.
//-----------------------------------------------------------------------------
static const char *INS2_VmtString( KeyValues *pVmt, const char *pszKey )
{
	const char *pszValue = pVmt->GetString( pszKey, NULL );
	return pszValue ? pszValue : pVmt->GetString( pszKey + 1, NULL );
}

static void INS2_ConvertWeaponMaterialToPBR( IMaterial *pMaterial )
{
	if ( !pMaterial || pMaterial->IsErrorMaterial() || V_strnicmp( pMaterial->GetName(), "models/weapons/", 15 ) ||
		( V_stricmp( pMaterial->GetShaderName(), "VertexLitGeneric" ) && V_stricmp( pMaterial->GetShaderName(), "PBR_VertexLitGeneric" ) ) ||
		pMaterial->IsTranslucent() )
		return;
	KeyValues *pVmt = new KeyValues( "vmt" );
	if ( !pVmt->LoadFromFile( filesystem, CFmtStr( "materials/%s.vmt", pMaterial->GetName() ), "GAME" ) ||
		V_stricmp( pVmt->GetName(), "VertexLitGeneric" ) || !INS2_VmtString( pVmt, "$basetexture" ) )
	{
		pVmt->deleteThis();
		return;
	}
	KeyValues *pPbr = new KeyValues( "PBR_Specular" );
	pPbr->SetString( "$basetexture", INS2_VmtString( pVmt, "$basetexture" ) );
	static const char *s_pszCopied[] = { "$bumpmap", "$alphatest", "$alphatestreference", "$nocull" };
	for ( int i = 0; i < ARRAYSIZE( s_pszCopied ); ++i )
	{
		if ( const char *pszValue = INS2_VmtString( pVmt, s_pszCopied[i] ) )
			pPbr->SetString( s_pszCopied[i], pszValue );
	}
	// The near-black albedo is raised 4x (sRGB 20 -> ~46) so diffuse light shows in shade.
	const float kAlbedoScale = 4.0f;
	float flColor[3] = { 1.0f, 1.0f, 1.0f };
	if ( const char *pszColor = INS2_VmtString( pVmt, "$color" ) )
		sscanf( pszColor, " [ %f %f %f", &flColor[0], &flColor[1], &flColor[2] );
	pPbr->SetString( "$color", CFmtStr( "[%.3f %.3f %.3f]", flColor[0] * kAlbedoScale, flColor[1] * kAlbedoScale, flColor[2] * kAlbedoScale ) );
	pPbr->SetString( "$envmap", "env_cubemap" );
	pPbr->SetInt( "$model", 1 );
	const char *pszExponent = INS2_VmtString( pVmt, "$phongexponent" );
	const float flExponent = MAX( pszExponent ? (float)atof( pszExponent ) : 40.0f, 1.0f );
	pPbr->SetFloat( "$roughness", MIN( powf( 2.0f / ( flExponent + 2.0f ), 0.25f ) + 0.1f, 1.0f ) );
	const char *pszBoost = INS2_VmtString( pVmt, "$phongboost" );
	const float flF0 = clamp( 0.2f * ( pszBoost ? (float)atof( pszBoost ) : 1.0f ), 0.06f, 0.6f );
	float flTint[3] = { 1.0f, 1.0f, 1.0f };
	if ( const char *pszTint = INS2_VmtString( pVmt, "$phongtint" ) )
		sscanf( pszTint, " [ %f %f %f", &flTint[0], &flTint[1], &flTint[2] );
	const CFmtStr strF0( "[%.3f %.3f %.3f]", flTint[0] * flF0, flTint[1] * flF0, flTint[2] * flF0 );
	pPbr->SetString( "$specularcolor", strF0 );
	if ( KeyValues *pProxies = pVmt->FindKey( "Proxies" ) )
		pPbr->AddSubKey( pProxies->MakeCopy() );
	pVmt->deleteThis();
	pMaterial->SetShaderAndParams( pPbr );
	pPbr->deleteThis();
}

// Materials resolved like the studio renderer: each texture name under the first $cdmaterials
// directory where it exists. Returns whether the model carries the scope lens (L4I2_ScopeLens).
bool INS2_FixupWeaponModelMaterials( const model_t *pModel )
{
	const studiohdr_t *pHdr = pModel ? modelinfo->GetStudiomodel( pModel ) : NULL;
	if ( !pHdr )
		return false;
	bool bScopeLens = false;
	for ( int t = 0; t < pHdr->numtextures; ++t )
	{
		for ( int c = 0; c < pHdr->numcdtextures; ++c )
		{
			char szPath[MAX_PATH];
			V_ComposeFileName( pHdr->pCdtexture( c ), pHdr->pTexture( t )->pszName(), szPath, sizeof( szPath ) );
			V_FixSlashes( szPath, '/' );
			IMaterial *pMaterial = materials->FindMaterial( szPath, TEXTURE_GROUP_MODEL, false );
			if ( pMaterial && !pMaterial->IsErrorMaterial() )
			{
				INS2_FixupOpticMaterial( pMaterial );
				INS2_ConvertWeaponMaterialToPBR( pMaterial );
				bScopeLens |= V_stristr( pMaterial->GetShaderName(), "L4I2_ScopeLens" ) != NULL;
				break;
			}
		}
	}
	return bScopeLens;
}

class CINS2LensMaterialFixups : public CAutoGameSystem
{
public:
	CINS2LensMaterialFixups() : CAutoGameSystem( "CINS2LensMaterialFixups" ) {}

	virtual void LevelInitPostEntity() OVERRIDE
	{
		for ( MaterialHandle_t h = materials->FirstMaterial(); h != materials->InvalidMaterial(); h = materials->NextMaterial( h ) )
		{
			IMaterial *pMaterial = materials->GetMaterial( h );
			INS2_FixupOpticMaterial( pMaterial );
			INS2_ConvertWeaponMaterialToPBR( pMaterial );
		}
	}
};

static CINS2LensMaterialFixups g_INS2LensMaterialFixups;
