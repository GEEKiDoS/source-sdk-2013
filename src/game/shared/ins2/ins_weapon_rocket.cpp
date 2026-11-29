//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSWeaponRocketBase implementation:
//          delayed/instant rocket/40mm launcher fire & projectile spawn.
//          Ported from S:0x1803b1e90 (PrimaryAttack), S:0x1803b1c00 (ItemPostFrame),
//          S:0x1803b1880 (FireRocket), S:0x1803b1660 (Holster);
//          client C:0x1803a2d90 / C:0x1803a2c60 / C:0x1803a2aa0 / C:0x1803a28c0.
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_weapon_rocket.h"

#ifdef GAME_DLL
#include "ins2/ins_projectiles.h"
#include "player.h"
#else
#include "c_baseplayer.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

IMPLEMENT_NETWORKCLASS_ALIASED( INSWeaponRocketBase, DT_INSWeaponRocketBase )

BEGIN_NETWORK_TABLE( CINSWeaponRocketBase, DT_INSWeaponRocketBase )
#ifdef CLIENT_DLL
	RecvPropTime( RECVINFO( m_flFireDelayTime ) ),
	RecvPropBool( RECVINFO( m_bFirePending ) ),
#else
	SendPropTime( SENDINFO( m_flFireDelayTime ) ),
	SendPropBool( SENDINFO( m_bFirePending ) ),
#endif
END_NETWORK_TABLE()

BEGIN_PREDICTION_DATA( CINSWeaponRocketBase )
#ifdef CLIENT_DLL
	DEFINE_PRED_FIELD( m_flFireDelayTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bFirePending, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
#endif
END_PREDICTION_DATA()

LINK_ENTITY_TO_CLASS( weapon_ins_rocket_base, CINSWeaponRocketBase );

CINSWeaponRocketBase::CINSWeaponRocketBase()
{
	m_flFireDelayTime = 0.0f;
	m_bFirePending = false;
}

bool CINSWeaponRocketBase::Holster( CBaseCombatWeapon *pSwitchingTo )
{
	// S:0x1803b1660 / C:0x1803a28c0: clear pending rocket fire on holster
	m_flFireDelayTime = 0.0f;
	m_bFirePending = false;
	return BaseClass::Holster( pSwitchingTo );
}

void CINSWeaponRocketBase::PrimaryAttack()
{
	// S:0x1803b1e90 / C:0x1803a2d90
	EnsureTheaterInitialized();
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner || !m_Instance.pDef )
		return;

	if ( m_Instance.magState.nCurrentMagRounds <= 0 )
	{
		// S:0x1803a8280 (HandleEmpty): empty sound + 0.1f delay via S:0x1803acb60
		WeaponSound( EMPTY );
		m_flNextPrimaryAttack = gpGlobals->curtime + 0.1f;
		return;
	}

	if ( m_bFirePending && m_flFireDelayTime > gpGlobals->curtime )
		return;

	SendWeaponAnim( ACT_VM_PRIMARYATTACK );
	DoOwnerAnimEvent( PLAYERANIMEVENT_ATTACK_PRIMARY );

	// S:0x1803b1f5f..0x1803b203b: fire time = curtime + SequenceDuration();
	// SetWeaponIdleTime( fireTime ). If bFireInstantly (def+416), fire now;
	// otherwise defer LaunchProjectile until fireTime (m_flFireDelayTime).
	float flSeqDur = GetActivityDurationSafe( ACT_VM_PRIMARYATTACK, 1.0f );
	const float flFireTime = gpGlobals->curtime + flSeqDur;
	SetWeaponIdleTime( flFireTime );

	if ( m_Instance.pDef->bFireInstantly || flSeqDur <= 0.0f )
	{
		LaunchProjectile( pOwner );
		m_bFirePending = false;
		m_flFireDelayTime = 0.0f;
	}
	else
	{
		m_bFirePending = true;
		m_flFireDelayTime = flFireTime;
		m_flNextPrimaryAttack = flFireTime;
	}
}

void CINSWeaponRocketBase::LaunchProjectile( CBasePlayer *pOwner )
{
	// S:0x1803b1880 / C:0x1803a2aa0
	if ( !pOwner || !m_Instance.pDef )
		return;

	m_Instance.magState.nCurrentMagRounds = MAX( m_Instance.magState.nCurrentMagRounds - 1, 0 );
	SyncNetStateFromInstance();

	WeaponSound( SINGLE );

	CalculateRecoil();

#ifdef GAME_DLL
	const INSExplosiveDef_t *pExp = m_Instance.GetEffectiveExplosiveDef();
	if ( pExp )
	{
		Vector vecSrc = pOwner->Weapon_ShootPosition();
		QAngle angShoot = pOwner->EyeAngles();
		Vector vecFwd;
		AngleVectors( angShoot, &vecFwd );
		// S:0x1803b1a60: spawn offset forward * 25.0f
		vecSrc += vecFwd * 25.0f;
		INS2_CreateRocketProjectile( pExp->name.Get(), pOwner, vecSrc, angShoot );
	}
#endif

	// S:0x1803b1e90 / S:0x1803903b0: cycle from theater if set, else viewmodel sequence duration
	const float flCycle = m_Instance.GetCycleTime();
	if ( flCycle > 0.0f )
	{
		m_flNextPrimaryAttack = gpGlobals->curtime + flCycle;
	}
	else
	{
		float flSeqDur = GetActivityDurationSafe( ACT_VM_PRIMARYATTACK, 1.0f );
		m_flNextPrimaryAttack = gpGlobals->curtime + flSeqDur;
	}
}

void CINSWeaponRocketBase::ItemPostFrame()
{
	// S:0x1803b1c00 / C:0x1803a2c60: fire when m_flFireDelayTime expires
	if ( m_bFirePending )
	{
		if ( gpGlobals->curtime < m_flFireDelayTime )
			return;
		m_bFirePending = false;
		m_flFireDelayTime = 0.0f;
		LaunchProjectile( ToBasePlayer( GetOwner() ) );
	}
	BaseClass::ItemPostFrame();
}
