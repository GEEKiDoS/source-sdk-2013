//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Server-side INS2 projectiles implementation.
//          Calls L4D2 integration hooks from ins_l4d2_hooks.h:
//            - INS2_OnFragGrenadeArmed / INS2_OnFragGrenadeRemoved (M67/F1)
//            - INS2_OnSmokeGrenadeDetonated (M18)
//          Ported from INS2 server.dll: CBaseDetonator (S:0x1802d2ac0),
//          CBaseGrenade (S:0x1802d3240 / S:0x1802d2dd0 / S:0x1802d3050),
//          CFragGrenade (S:0x1802cf510), CSmokeGrenade (S:0x1802cf810 / S:0x1802cfba0),
//          CFlashBangGrenade (S:0x1802ce480 / S:0x1802cf030),
//          CAOEGrenade (S:0x1802cd940 / S:0x1802cdc80),
//          CBaseRocketMissile (S:0x1802d1460 / S:0x1802cff30 / S:0x1802d0ee0),
//          explosiveDefinition_t::Reset (S:0x180385810) / Parse (S:0x180385c00).
#include "cbase.h"
#include "ins2/ins_projectiles.h"
#include "ins2/ins_l4d2_hooks.h"
#include "ins2/ins_theater.h"
#include "basegrenade_shared.h"
#include "explode.h"
#include "shake.h"
#include "soundent.h"
#include "particle_parse.h"
#include <math.h>
// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

//-----------------------------------------------------------------------------
// Base INS2 thrown grenade projectile
//-----------------------------------------------------------------------------
class CINSGrenadeProjectileBase : public CBaseGrenade
{
public:
	DECLARE_CLASS( CINSGrenadeProjectileBase, CBaseGrenade );
	DECLARE_DATADESC();

	CINSGrenadeProjectileBase() : m_pExpDef( NULL ), m_bDetonated( false ) {}

	virtual void InitFromTheater( const INSExplosiveDef_t *pDef, CBasePlayer *pOwner, float flFuseTime )
	{
		// S:0x1802d2ac0 (CBaseDetonator::Spawn) + S:0x1802d3240 (CBaseGrenade::Spawn) + S:0x180385810 (explosiveDefinition_t::Reset)
		m_pExpDef = pDef;
		SetThrower( pOwner );
		SetOwnerEntity( pOwner );
		if ( pDef )
		{
			if ( !pDef->model.IsEmpty() )
			{
				PrecacheModel( pDef->model.Get() );
				SetModel( pDef->model.Get() );
			}
			m_flDamage = pDef->flDetonateDamage;
			m_DmgRadius = pDef->flDetonateDamageRadius;
		}
		// S:0x1802D3240 sets movetype 5 / movecollide 2, but INS2 moves the grenade on its physics
		// object: CBaseGrenade overrides VPhysicsUpdate (slot 156, S:0x1802D3800) and
		// VPhysicsCollision (slot 160, S:0x1802D3480), and the world models carry collision
		// (models/weapons/w_m67.phy, ...). The port lets VPhysics bounce and roll it with the
		// model's surface material; INS2's extra velocity reflection in VPhysicsUpdate is not
		// ported (user request: roll like a physical grenade).
		// S:0x180385810 (explosiveDefinition_t::Reset): Friction=0.05f, Elasticity=0.40f, Gravity=0.85f
		SetFriction( 0.05f );
		SetElasticity( 0.40f );
		SetGravity( 0.85f );
		SetCollisionGroup( COLLISION_GROUP_PROJECTILE );
		const Vector vecThrow = GetAbsVelocity();
		if ( VPhysicsInitNormal( SOLID_VPHYSICS, 0, false ) )
		{
			Vector vecVel = vecThrow;
			AngularImpulse angImpulse( 0.0f, 0.0f, 0.0f );
			VPhysicsGetObject()->SetVelocity( &vecVel, &angImpulse );
			VPhysicsGetObject()->Wake();
		}
		else
		{
			// No collision model: the S:0x1802D3240 bounding box and game physics.
			SetMoveType( MOVETYPE_FLYGRAVITY, MOVECOLLIDE_FLY_BOUNCE );
			SetSolid( SOLID_BBOX );
			UTIL_SetSize( this, Vector( -2.0f, -2.0f, -2.0f ), Vector( 2.0f, 2.0f, 2.0f ) );
		}

		SetTouch( &CINSGrenadeProjectileBase::BounceTouch );
		SetThink( &CINSGrenadeProjectileBase::FuseThink );
		if ( flFuseTime > 0.0f )
		{
			SetNextThink( gpGlobals->curtime + flFuseTime );
		}
		else if ( !pDef || !pDef->bImpactDetonation )
		{
			// Overcooked grenade dropped at feet with 0s remaining detonates immediately (S:0x180398770 / S:0x1802d3240)
			SetNextThink( gpGlobals->curtime );
		}
	}

	virtual void BounceTouch( CBaseEntity *pOther )
	{
		// S:0x1802d3050 (CBaseGrenade::ImpactTouch)
		if ( !pOther || pOther == GetThrower() )
			return;
		if ( m_pExpDef && m_pExpDef->bImpactDetonation )
		{
			Detonate();
			return;
		}
		if ( m_pExpDef && !m_pExpDef->bounceSound.IsEmpty() )
			EmitSound( m_pExpDef->bounceSound.Get() );
	}

	virtual void VPhysicsCollision( int index, gamevcollisionevent_t *pEvent )
	{
		BaseClass::VPhysicsCollision( index, pEvent );
		// S:0x1802D3480 (VPhysicsCollision): impacts play the bounce sound; impact-detonating
		// explosives go off (the next frame, outside the physics callback).
		CBaseEntity *pOther = pEvent->pEntities[!index];
		if ( pOther && pOther == GetThrower() )
			return;
		if ( m_pExpDef && m_pExpDef->bImpactDetonation )
		{
			SetThink( &CINSGrenadeProjectileBase::FuseThink );
			SetNextThink( gpGlobals->curtime );
			return;
		}
		if ( m_pExpDef && !m_pExpDef->bounceSound.IsEmpty() )
			EmitSound( m_pExpDef->bounceSound.Get() );
	}

	virtual void FuseThink()
	{
		Detonate();
	}

	virtual void Detonate()
	{
		if ( m_bDetonated )
			return;
		m_bDetonated = true;

		// S:0x1802cf510 / S:0x1802cf810 / S:0x1802ce480 / S:0x1802cd940:
		// if underwater (GetWaterLevel() > 0) and !bDetonateUnderwater, fizzle/remove without detonating
		if ( GetWaterLevel() > 0 && m_pExpDef && !m_pExpDef->bDetonateUnderwater )
		{
			UTIL_Remove( this );
			return;
		}

		if ( m_pExpDef && !m_pExpDef->detonateParticle.IsEmpty() )
			DispatchParticleEffect( m_pExpDef->detonateParticle.Get(), GetAbsOrigin(), GetAbsAngles() );
		if ( m_pExpDef && !m_pExpDef->detonateSound.IsEmpty() )
			EmitSound( m_pExpDef->detonateSound.Get() );

		OnINSDetonate();
	}

	virtual void OnINSDetonate()
	{
		// S:0x1802cf510 -> S:0x1802d2dd0 -> S:0x180259ea0 (default DMG_BLAST = 64)
		RadiusDamage( CTakeDamageInfo( this, GetThrower(), m_flDamage, DMG_BLAST ),
			GetAbsOrigin(), m_DmgRadius, CLASS_NONE, NULL );
		UTIL_Remove( this );
	}

protected:
	const INSExplosiveDef_t *m_pExpDef;
	bool m_bDetonated;
};

BEGIN_DATADESC( CINSGrenadeProjectileBase )
	DEFINE_ENTITYFUNC( BounceTouch ),
	DEFINE_THINKFUNC( FuseThink ),
END_DATADESC()

//-----------------------------------------------------------------------------
// M67 / F1 Frag Grenade (CFragGrenade S:0x1802cf510; calls INS2_OnFragGrenadeArmed / Removed for L4D2 pipe-bomb lure)
//-----------------------------------------------------------------------------
class CINSFragGrenade : public CINSGrenadeProjectileBase
{
public:
	DECLARE_CLASS( CINSFragGrenade, CINSGrenadeProjectileBase );

	virtual void InitFromTheater( const INSExplosiveDef_t *pDef, CBasePlayer *pOwner, float flFuseTime )
	{
		BaseClass::InitFromTheater( pDef, pOwner, flFuseTime );
		INS2_OnFragGrenadeArmed( this );
	}

	virtual void UpdateOnRemove()
	{
		INS2_OnFragGrenadeRemoved( this );
		BaseClass::UpdateOnRemove();
	}
};

LINK_ENTITY_TO_CLASS( grenade_m67, CINSFragGrenade );
LINK_ENTITY_TO_CLASS( grenade_f1, CINSFragGrenade );

//-----------------------------------------------------------------------------
// M18 Smoke Grenade (CSmokeGrenade S:0x1802cf810 / S:0x1802cfba0; INS2_OnSmokeGrenadeDetonated blocks infected vision)
//-----------------------------------------------------------------------------
class CINSSmokeGrenade : public CINSGrenadeProjectileBase
{
public:
	DECLARE_CLASS( CINSSmokeGrenade, CINSGrenadeProjectileBase );

	virtual void OnINSDetonate()
	{
		// S:0x1802cfb04..0x1802cfb38: if DetonateSmokeDuration > 0 use it, else 20.0f (dword_18058EC44)
		const float flSmokeDur = ( m_pExpDef && m_pExpDef->flDetonateSmokeDuration > 0.0f )
			? m_pExpDef->flDetonateSmokeDuration : 20.0f;
		INS2_OnSmokeGrenadeDetonated( this, GetAbsOrigin(), flSmokeDur );
		SetTouch( NULL );
		SetThink( &CBaseEntity::SUB_Remove );
		SetNextThink( gpGlobals->curtime + flSmokeDur );
	}
};

LINK_ENTITY_TO_CLASS( grenade_m18, CINSSmokeGrenade );

//-----------------------------------------------------------------------------
// M84 Flashbang (CFlashBangGrenade S:0x1802ce480 / S:0x1802cea60 / S:0x1802cf030)
//-----------------------------------------------------------------------------
class CINSFlashGrenade : public CINSGrenadeProjectileBase
{
public:
	DECLARE_CLASS( CINSFlashGrenade, CINSGrenadeProjectileBase );

	virtual void OnINSDetonate()
	{
		// S:0x1802ce480 -> S:0x1802cea60 -> S:0x1802cf030:
		// Flashbang applies screen flash (no RadiusDamage in INS2 binary) scaled by distance,
		// LOS visibility, and view dot (< -0.5 -> *0.60, < 0.5 -> *0.75, >= 0.5 -> *1.0).
		const float flMaxFlash = m_pExpDef ? m_pExpDef->flDetonateFlashDuration : 0.0f;
		const float flFlashDmg = m_pExpDef ? m_pExpDef->flDetonateDamage : 0.0f;
		const float flRadius = m_pExpDef ? m_pExpDef->flDetonateDamageRadius : 0.0f;
		if ( flRadius > 0.0f && flFlashDmg > 0.0f )
		{
			const float flFalloff = flFlashDmg / flRadius;
			const Vector vecFlashOrigin = GetAbsOrigin() + Vector( 0.0f, 0.0f, 1.0f );
			for ( int i = 1; i <= gpGlobals->maxClients; ++i )
			{
				CBasePlayer *pPlr = UTIL_PlayerByIndex( i );
				if ( !pPlr || !pPlr->IsAlive() )
					continue;
				const Vector vecEye = pPlr->EyePosition();
				const float flDist = ( vecFlashOrigin - vecEye ).Length();
				if ( ( flFlashDmg - flDist * flFalloff ) <= 0.0f )
					continue;

				trace_t tr;
				UTIL_TraceLine( vecFlashOrigin, vecEye, MASK_OPAQUE, this, COLLISION_GROUP_NONE, &tr );
				if ( tr.fraction < 1.0f && tr.m_pEnt != pPlr )
					continue;

				float flDur = flMaxFlash - flDist * flFalloff;
				if ( flDur <= 0.0f )
					continue;

				Vector vecPlrFwd;
				AngleVectors( pPlr->EyeAngles(), &vecPlrFwd );
				Vector vecToFlash = vecFlashOrigin - vecEye;
				VectorNormalize( vecToFlash );
				const float flDot = DotProduct( vecPlrFwd, vecToFlash );
				if ( flDot < -0.5f )
					flDur *= 0.6f;
				else if ( flDot < 0.5f )
					flDur *= 0.75f;

				color32 white = { 255, 255, 255, 255 };
				UTIL_ScreenFade( pPlr, white, flDur, 0.0f, FFADE_IN );
			}
		}
		UTIL_Remove( this );
	}
};

LINK_ENTITY_TO_CLASS( grenade_m84, CINSFlashGrenade );

//-----------------------------------------------------------------------------
// AN-M14 Incendiary / Molotov AOE Grenade (CAOEGrenade S:0x1802cd940 / S:0x1802cdc80)
//-----------------------------------------------------------------------------
class CINSIncendiaryGrenade : public CINSGrenadeProjectileBase
{
public:
	DECLARE_CLASS( CINSIncendiaryGrenade, CINSGrenadeProjectileBase );
	DECLARE_DATADESC();

	CINSIncendiaryGrenade() : m_flDetonateTime( 0.0f ) {}

	virtual void OnINSDetonate()
	{
		// S:0x1802cd940: record detonate time, apply initial detonation blast (DetonateDamage/DetonateDamageRadius),
		// then schedule AreaDamageThink at curtime + AreaDamageFrequency (S:0x1802cdc34).
		m_flDetonateTime = gpGlobals->curtime;
		if ( m_flDamage > 0.0f && m_DmgRadius > 0.0f )
		{
			RadiusDamage( CTakeDamageInfo( this, GetThrower(), m_flDamage, DMG_BURN | DMG_PREVENT_PHYSICS_FORCE ),
				GetAbsOrigin(), m_DmgRadius, CLASS_NONE, NULL );
		}
		SetAbsVelocity( vec3_origin );
		SetLocalAngularVelocity( vec3_angle );
		SetMoveType( MOVETYPE_NONE );
		SetSolid( SOLID_NONE );
		SetTouch( NULL );
		// S:0x180385810 (explosiveDefinition_t::Reset): AreaDamageFrequency default = 0.25f
		const float flFreq = ( m_pExpDef && m_pExpDef->flAreaDamageFrequency > 0.0f )
			? m_pExpDef->flAreaDamageFrequency : 0.25f;
		SetThink( &CINSIncendiaryGrenade::AreaDamageThink );
		SetNextThink( gpGlobals->curtime + flFreq );
	}

	void AreaDamageThink()
	{
		// S:0x1802cdc80 (CAOEGrenade::AreaDamageThink)
		if ( !m_pExpDef )
		{
			UTIL_Remove( this );
			return;
		}
		if ( GetWaterLevel() > 0 && !m_pExpDef->bDetonateUnderwater )
		{
			UTIL_Remove( this );
			return;
		}

		// S:0x1802cdd02..0x1802cdd42:
		//   t = min( (curtime - m_flDetonateTime) / AreaDamageGrowSpeed, 1.0f )
		//   radius = AreaDamageMinRadius + (AreaDamageMaxRadius - AreaDamageMinRadius) * t
		const float flMinR = m_pExpDef->flAreaDamageMinRadius;
		const float flMaxR = m_pExpDef->flAreaDamageMaxRadius;
		const float flGrow = m_pExpDef->flAreaDamageGrowSpeed;
		float flFrac = 1.0f;
		if ( flGrow > 0.0f )
			flFrac = MIN( ( gpGlobals->curtime - m_flDetonateTime ) / flGrow, 1.0f );
		const float flRadius = flMinR + ( flMaxR - flMinR ) * flFrac;

		const float flDmg = m_pExpDef->flAreaDamageAmount;
		if ( flDmg > 0.0f && flRadius > 0.0f )
		{
			RadiusDamage( CTakeDamageInfo( this, GetThrower(), flDmg, DMG_BURN | DMG_PREVENT_PHYSICS_FORCE ),
				GetAbsOrigin(), flRadius, CLASS_NONE, NULL );
		}

		// S:0x1802cdfb9..0x1802ce001: continue while (curtime + AreaDamageFrequency) <= (m_flDetonateTime + AreaDamageTime)
		const float flFreq = ( m_pExpDef->flAreaDamageFrequency > 0.0f ) ? m_pExpDef->flAreaDamageFrequency : 0.25f;
		const float flNextThink = gpGlobals->curtime + flFreq;
		if ( flNextThink <= ( m_flDetonateTime + m_pExpDef->flAreaDamageTime ) )
		{
			SetNextThink( flNextThink );
		}
		else
		{
			UTIL_Remove( this );
		}
	}

private:
	float m_flDetonateTime;
};

BEGIN_DATADESC( CINSIncendiaryGrenade )
	DEFINE_THINKFUNC( AreaDamageThink ),
END_DATADESC()

LINK_ENTITY_TO_CLASS( grenade_anm14, CINSIncendiaryGrenade );
LINK_ENTITY_TO_CLASS( grenade_molotov, CINSIncendiaryGrenade );
LINK_ENTITY_TO_CLASS( grenade_c4, CINSGrenadeProjectileBase );
LINK_ENTITY_TO_CLASS( grenade_ied, CINSGrenadeProjectileBase );

//-----------------------------------------------------------------------------
// Rocket / 40mm Launcher Projectile (CBaseRocketMissile S:0x1802d1460 / S:0x1802cff30 / S:0x1802d0ee0)
//-----------------------------------------------------------------------------
class CINSRocketMissile : public CBaseGrenade
{
public:
	DECLARE_CLASS( CINSRocketMissile, CBaseGrenade );
	DECLARE_DATADESC();

	// S:0x180385810 (explosiveDefinition_t::Reset): RocketStartSpeed default = 200.0f
	CINSRocketMissile()
		: m_pExpDef( NULL )
		, m_angWobbleTarget( vec3_angle )
		, m_flNextWobbleTime( 0.0f )
		, m_bDetonated( false )
	{}

	void InitRocket( const INSExplosiveDef_t *pDef, CBasePlayer *pOwner, const QAngle &angShoot )
	{
		// S:0x1802d1460 (CBaseRocketMissile::Spawn)
		m_pExpDef = pDef;
		SetThrower( pOwner );
		SetOwnerEntity( pOwner );
		SetAbsAngles( angShoot );
		m_angWobbleTarget = angShoot;
		m_flNextWobbleTime = 0.0f;

		float flStartSpeed = 200.0f; // S:0x180385810 RocketStartSpeed Reset() default
		bool bRocketGravity = false; // S:0x180385810 RocketGravity Reset() default = 0
		if ( pDef )
		{
			if ( !pDef->model.IsEmpty() )
			{
				PrecacheModel( pDef->model.Get() );
				SetModel( pDef->model.Get() );
			}
			m_flDamage = pDef->flDetonateDamage;
			m_DmgRadius = pDef->flDetonateDamageRadius;
			flStartSpeed = pDef->flRocketStartSpeed;
			bRocketGravity = ( pDef->flRocketGravity != 0.0f );
		}

		// S:0x1802d14e6: MOVETYPE_FLY (4) when !RocketGravity, MOVETYPE_FLYGRAVITY (5) when RocketGravity
		SetMoveType( bRocketGravity ? MOVETYPE_FLYGRAVITY : MOVETYPE_FLY );
		SetGravity( bRocketGravity ? 0.85f : 0.0f ); // S:0x1802d1562 + S:0x180385810 Gravity default 0.85f
		SetSolid( SOLID_BBOX );
		// S:0x1802d2540 (CBaseDetonator::GetBounds): vec3_origin..vec3_origin
		UTIL_SetSize( this, vec3_origin, vec3_origin );

		Vector vecFwd;
		AngleVectors( angShoot, &vecFwd );
		SetAbsVelocity( vecFwd * flStartSpeed );

		SetTouch( &CINSRocketMissile::RocketTouch );
		SetThink( &CINSRocketMissile::FlyThink );
		// S:0x1802d15ac: first FlyThink at curtime + 0.01f (dword_1805903E8)
		SetNextThink( gpGlobals->curtime + 0.01f );
	}

	void FlyThink()
	{
		// S:0x1802cff30 (CBaseRocketMissile::FlyThink)
		if ( !m_pExpDef )
			return;

		QAngle angCur = GetAbsAngles();
		if ( m_pExpDef->flRocketWobble > 0.0f )
		{
			if ( m_flNextWobbleTime <= gpGlobals->curtime )
			{
				const float flW = m_pExpDef->flRocketWobble;
				m_angWobbleTarget.x = fmodf( angCur.x + RandomFloat( -flW, flW ), 360.0f );
				m_angWobbleTarget.y = fmodf( angCur.y + RandomFloat( -flW, flW ), 360.0f );
				m_angWobbleTarget.z = fmodf( angCur.z + RandomFloat( -flW, flW ), 360.0f );
				m_flNextWobbleTime = gpGlobals->curtime + m_pExpDef->flRocketWobbleFrequency;
			}
			const float flStep = gpGlobals->frametime * 360.0f;
			angCur.x = ApproachAngle( m_angWobbleTarget.x, angCur.x, flStep );
			angCur.y = ApproachAngle( m_angWobbleTarget.y, angCur.y, flStep );
			angCur.z = ApproachAngle( m_angWobbleTarget.z, angCur.z, flStep );
		}

		Vector vecFwd;
		AngleVectors( angCur, &vecFwd );

		// S:0x1802d011a..0x1802d01f5: vel += forward * RocketAcceleration, clamped to RocketTopSpeed
		Vector vecVel = GetAbsVelocity() + vecFwd * m_pExpDef->flRocketAcceleration;
		const float flSpeed = vecVel.Length();
		if ( flSpeed > m_pExpDef->flRocketTopSpeed && flSpeed > 0.0f )
			vecVel *= ( m_pExpDef->flRocketTopSpeed / flSpeed );

		SetAbsAngles( angCur );
		SetAbsVelocity( vecVel );
		// S:0x1802d0220: next think at gpGlobals->curtime (every server tick)
		SetNextThink( gpGlobals->curtime );
	}

	void RocketTouch( CBaseEntity *pOther )
	{
		// S:0x1802d1380 (MissileTouch) -> S:0x1802d0d10 (Detonate) -> S:0x1802d0ee0 (Explode)
		if ( m_bDetonated || pOther == GetThrower() )
			return;
		m_bDetonated = true;

		if ( m_pExpDef && !m_pExpDef->detonateParticle.IsEmpty() )
			DispatchParticleEffect( m_pExpDef->detonateParticle.Get(), GetAbsOrigin(), GetAbsAngles() );
		if ( m_pExpDef && !m_pExpDef->detonateSound.IsEmpty() )
			EmitSound( m_pExpDef->detonateSound.Get() );

		// 40mm smoke rounds leave a smoke cloud at the impact (the round is removed).
		if ( m_pExpDef && Q_stristr( m_pExpDef->name.Get(), "smoke" ) )
		{
			INS2_OnSmokeGrenadeDetonated( NULL, GetAbsOrigin(), m_pExpDef->flDetonateSmokeDuration > 0.0f ? m_pExpDef->flDetonateSmokeDuration : 20.0f );
		}
		else
		{
			RadiusDamage( CTakeDamageInfo( this, GetThrower(), m_flDamage, DMG_BLAST ),
				GetAbsOrigin(), m_DmgRadius, CLASS_NONE, NULL );
		}
		UTIL_Remove( this );
	}

private:
	const INSExplosiveDef_t *m_pExpDef;
	QAngle m_angWobbleTarget;
	float m_flNextWobbleTime;
	bool m_bDetonated;
};
BEGIN_DATADESC( CINSRocketMissile )
	DEFINE_ENTITYFUNC( RocketTouch ),
	DEFINE_THINKFUNC( FlyThink ),
END_DATADESC()

LINK_ENTITY_TO_CLASS( rocket_rpg7, CINSRocketMissile );
LINK_ENTITY_TO_CLASS( rocket_at4, CINSRocketMissile );
LINK_ENTITY_TO_CLASS( grenade_m203_he, CINSRocketMissile );
LINK_ENTITY_TO_CLASS( grenade_m203_smoke, CINSRocketMissile );
LINK_ENTITY_TO_CLASS( grenade_gp25_he, CINSRocketMissile );
LINK_ENTITY_TO_CLASS( grenade_gp25_smoke, CINSRocketMissile );

//-----------------------------------------------------------------------------
// Spawn helpers
//-----------------------------------------------------------------------------
CBaseEntity *INS2_CreateGrenadeProjectile(
	const char *pszExplosiveName,
	CBasePlayer *pOwner,
	const Vector &vecOrigin,
	const QAngle &angAngles,
	const Vector &vecVelocity,
	float flFuseTime )
{
	if ( !pszExplosiveName || !pszExplosiveName[0] )
		return NULL;
	const INSExplosiveDef_t *pDef = INSTheater()->FindExplosive( pszExplosiveName );

	CBaseEntity *pEnt = CreateEntityByName( pszExplosiveName );
	if ( !pEnt )
		pEnt = CreateEntityByName( "grenade_m67" );
	CINSGrenadeProjectileBase *pGren = dynamic_cast<CINSGrenadeProjectileBase *>( pEnt );
	if ( !pGren )
	{
		if ( pEnt ) UTIL_Remove( pEnt );
		return NULL;
	}

	pGren->SetAbsOrigin( vecOrigin );
	pGren->SetAbsAngles( angAngles );
	pGren->SetAbsVelocity( vecVelocity );
	DispatchSpawn( pGren );
	pGren->InitFromTheater( pDef, pOwner, flFuseTime );
	return pGren;
}

CBaseEntity *INS2_CreateRocketProjectile(
	const char *pszExplosiveName,
	CBasePlayer *pOwner,
	const Vector &vecOrigin,
	const QAngle &angAngles )
{
	if ( !pszExplosiveName || !pszExplosiveName[0] )
		return NULL;
	const INSExplosiveDef_t *pDef = INSTheater()->FindExplosive( pszExplosiveName );

	CBaseEntity *pEnt = CreateEntityByName( pszExplosiveName );
	if ( !pEnt )
		pEnt = CreateEntityByName( "rocket_rpg7" );
	CINSRocketMissile *pRocket = dynamic_cast<CINSRocketMissile *>( pEnt );
	if ( !pRocket )
	{
		if ( pEnt ) UTIL_Remove( pEnt );
		return NULL;
	}

	pRocket->SetAbsOrigin( vecOrigin );
	pRocket->SetAbsAngles( angAngles );
	DispatchSpawn( pRocket );
	pRocket->InitRocket( pDef, pOwner, angAngles );
	return pRocket;
}
