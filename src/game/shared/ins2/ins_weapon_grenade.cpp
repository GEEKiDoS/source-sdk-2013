//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSGrenadeBase implementation:
//          pin pull, spoon release / cook timer, overhand/underhand throw,
//          overcook drop, and server projectile spawn (M67/F1 frag, M18 smoke,
//          M84 flash, AN-M14 incendiary, Molotov, C4/IED).
//          Ported from S:0x180399930 / S:0x180399e30 / S:0x1803995c0 / S:0x180399a50 /
//          S:0x180398270 / S:0x18039a110 / S:0x180398770 / S:0x180398ca0 / S:0x180398a00
//          (client C:0x18038dc20 / C:0x18038ded0 / C:0x18038d8e0 / C:0x18038e0d0).
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_weapon_grenade.h"
#include "ins2/ins_player_shared.h"
#include "ins2/ins_input.h"
#include "in_buttons.h"
#include "activitylist.h"

#ifdef GAME_DLL
#include "ins2/ins_projectiles.h"
#include "player.h"
#else
#include "c_baseplayer.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

IMPLEMENT_NETWORKCLASS_ALIASED( INSGrenadeBase, DT_INSGrenadeBase )

BEGIN_NETWORK_TABLE( CINSGrenadeBase, DT_INSGrenadeBase )
#ifdef CLIENT_DLL
	RecvPropBool( RECVINFO( m_bPinPulled ) ),
	RecvPropInt( RECVINFO( m_iThrowState ) ),
	RecvPropTime( RECVINFO( m_flThrowTime ) ),
	RecvPropTime( RECVINFO( m_flCookEndTime ) ),
	RecvPropBool( RECVINFO( m_bThrown ) ),
#else
	SendPropBool( SENDINFO( m_bPinPulled ) ),
	SendPropInt( SENDINFO( m_iThrowState ), 3, SPROP_UNSIGNED ),
	SendPropTime( SENDINFO( m_flThrowTime ) ),
	SendPropTime( SENDINFO( m_flCookEndTime ) ),
	SendPropBool( SENDINFO( m_bThrown ) ),
#endif
END_NETWORK_TABLE()

BEGIN_PREDICTION_DATA( CINSGrenadeBase )
#ifdef CLIENT_DLL
	DEFINE_PRED_FIELD( m_bPinPulled, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iThrowState, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD_TOL( m_flThrowTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, TD_MSECTOLERANCE ),
	DEFINE_PRED_FIELD_TOL( m_flCookEndTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, TD_MSECTOLERANCE ),
	DEFINE_PRED_FIELD( m_bThrown, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
#endif
END_PREDICTION_DATA()

LINK_ENTITY_TO_CLASS( weapon_ins_grenade_base, CINSGrenadeBase );

// INS2 player button bits (C:0x18019FB00 layout, port: L4D2 buttons + m_nINSButtons).
// S:0x1803995C0 throws once none of 0x8060041 is held (attack, bit 6, special1, special2 /
// aim, toggle_zoom) and cooks on a press of 0x8040001 (attack, special2, toggle_zoom).
// Bit 6 has no mapped L4D2/INS input in this port and is omitted.
static bool INS2_GrenadeHoldButtons( CBasePlayer *pOwner )
{
	return ( pOwner->m_nButtons & IN_ATTACK ) ||
		( INS2_GetPlayerINSButtons( pOwner ) & ( IN_INS_SPECIAL1 | IN_INS_SPECIAL2 | IN_INS_TOGGLE_ZOOM ) );
}

static bool INS2_GrenadeCookPressed( CBasePlayer *pOwner )
{
	return ( pOwner->m_afButtonPressed & IN_ATTACK ) ||
		( INS2_GetPlayerINSButtonsPressed( pOwner ) & ( IN_INS_SPECIAL2 | IN_INS_TOGGLE_ZOOM ) );
}

CINSGrenadeBase::CINSGrenadeBase()
{
	m_bPinPulled = false;
	m_iThrowState = 0;
	m_flThrowTime = 0.0f;
	m_flCookEndTime = 0.0f;
	m_bThrown = false;
}

bool CINSGrenadeBase::Deploy()
{
	m_bPinPulled = false;
	m_iThrowState = 0;
	m_flThrowTime = 0.0f;
	m_flCookEndTime = 0.0f;
	m_bThrown = false;
	return BaseClass::Deploy();
}

bool CINSGrenadeBase::Holster( CBaseCombatWeapon *pSwitchingTo )
{
	// S:0x1803984f0 / C:0x18038d410
	m_bPinPulled = false;
	m_iThrowState = 0;
	m_flThrowTime = 0.0f;
	m_flCookEndTime = 0.0f;
	return BaseClass::Holster( pSwitchingTo );
}

bool CINSGrenadeBase::IsCookable() const
{
	// S:0x180399560: the explosive's cookable flag (+1320); 1 without an explosive.
	const INSExplosiveDef_t *pExp = m_Instance.GetEffectiveExplosiveDef();
	return pExp ? pExp->bCookable : true;
}

float CINSGrenadeBase::SendGrenadeActivity( int iActivity )
{
	// S:0x1803AC990 at rate 1.0 (dword_18058EB28): play, then next primary/secondary attack =
	// curtime + the played sequence's duration (S:0x1803ACB60); returns that duration.
	if ( !SendWeaponAnim( iActivity ) )
		return 0.0f;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	CBaseViewModel *pVM = pOwner ? pOwner->GetViewModel( m_nViewModelIndex ) : NULL;
	const float flDur = pVM ? pVM->SequenceDuration() : 0.0f;
	m_flNextPrimaryAttack = gpGlobals->curtime + flDur;
	m_flNextSecondaryAttack = gpGlobals->curtime + flDur;
	return flDur;
}

void CINSGrenadeBase::PullPin()
{
	// S:0x180399F30: state 3/4 ACT_VM_PULLBACK_LOW, state 2/5 ACT_VM_PULLBACK_HIGH_BAKE, else
	// ACT_VM_PULLBACK_HIGH (S:0x180399050); idle time = curtime + duration.
	const char *pszAct = "ACT_VM_PULLBACK_HIGH";
	if ( m_iThrowState == 3 || m_iThrowState == 4 )
		pszAct = "ACT_VM_PULLBACK_LOW";
	else if ( m_iThrowState == 2 || m_iThrowState == 5 )
		pszAct = "ACT_VM_PULLBACK_HIGH_BAKE";
	const float flDur = SendGrenadeActivity( ActivityList_IndexForName( pszAct ) );
	SetWeaponIdleTime( gpGlobals->curtime + flDur );
}

void CINSGrenadeBase::PrimaryAttack()
{
	// S:0x180399930: not thrown, pin not pulled, no pending throw, ammo > 0 → pin pulled,
	// state = cookable ? 2 : 1, then pull the pin.
	EnsureTheaterInitialized();
	if ( m_bThrown || m_bPinPulled || m_flThrowTime > 0.0f || m_Instance.magState.nCurrentMagRounds <= 0 )
		return;
	m_bPinPulled = true;
	m_iThrowState = IsCookable() ? 2 : 1;
	PullPin();
}

void CINSGrenadeBase::SecondaryAttack()
{
	// S:0x180399E30: as PrimaryAttack with state 3 (underhand).
	EnsureTheaterInitialized();
	if ( m_bThrown || m_bPinPulled || m_flThrowTime > 0.0f || m_Instance.magState.nCurrentMagRounds <= 0 )
		return;
	m_bPinPulled = true;
	m_iThrowState = 3;
	PullPin();
}

void CINSGrenadeBase::CookSpoon()
{
	// S:0x180399A50: state 3 → 4, else → 2; cook end = curtime + FuseTime; SPECIAL1 sound.
	const INSExplosiveDef_t *pExp = m_Instance.GetEffectiveExplosiveDef();
	if ( !pExp )
		return;
	m_iThrowState = ( m_iThrowState == 3 ) ? 4 : 2;
	m_flCookEndTime = gpGlobals->curtime + pExp->flFuseTime;
	WeaponSound( SPECIAL1 );
}

void CINSGrenadeBase::StartThrow( CBasePlayer *pOwner )
{
	// S:0x180398270: state 3/4 ACT_VM_HAULBACK, state 2/5 ACT_VM_SECONDARYATTACK when the
	// viewmodel has it, else ACT_VM_THROW; idle time = throw time = curtime + duration
	// (immediately when the weapon fires instantly, def+416).
	m_bPinPulled = false;
	int iAct = ActivityList_IndexForName( "ACT_VM_THROW" );
	if ( m_iThrowState == 3 || m_iThrowState == 4 )
		iAct = ActivityList_IndexForName( "ACT_VM_HAULBACK" );
	else if ( m_iThrowState == 2 || m_iThrowState == 5 )
	{
		const int iBake = ActivityList_IndexForName( "ACT_VM_SECONDARYATTACK" );
		if ( HasViewModelActivity( iBake ) )
			iAct = iBake;
	}
	const float flDuration = SendGrenadeActivity( iAct );
	SetWeaponIdleTime( gpGlobals->curtime + flDuration );
	// The projectile leaves the hand at the throw sequence's release event (MDL events
	// 3005 / 3013 / 3016, EVENT_WEAPON_THROW / THROW2 / THROW3: v_m67 throw and bakethrow at
	// cycle 0.136, lowthrow at 0.24). Deviation: S:0x180398270 sets the throw time to the end
	// of the sequence (curtime + duration); changed on user request because the grenade left
	// ~0.6 s after the arm motion. Without the event the end of the sequence is used.
	m_flThrowTime = gpGlobals->curtime + flDuration * GetThrowReleaseCycle( pOwner );
	DoOwnerAnimEvent( PLAYERANIMEVENT_ATTACK_PRIMARY );
	if ( m_Instance.pDef && m_Instance.pDef->bFireInstantly )
		m_flThrowTime = gpGlobals->curtime;
}

float CINSGrenadeBase::GetThrowReleaseCycle( CBasePlayer *pOwner )
{
	CBaseViewModel *pVM = pOwner ? pOwner->GetViewModel( m_nViewModelIndex ) : NULL;
	CStudioHdr *pHdr = pVM ? pVM->GetModelPtr() : NULL;
	if ( !pHdr || pVM->GetSequence() < 0 || pVM->GetSequence() >= pHdr->GetNumSeq() )
		return 1.0f;
	mstudioseqdesc_t &seqdesc = pHdr->pSeqdesc( pVM->GetSequence() );
	for ( int i = 0; i < seqdesc.numevents; ++i )
	{
		const mstudioevent_t *pEvent = seqdesc.pEvent( i );
		const int nEvent = pEvent->event;
		if ( nEvent == 3005 || nEvent == 3013 || nEvent == 3016 )
			return clamp( pEvent->cycle, 0.0f, 1.0f );
	}
	return 1.0f;
}

void CINSGrenadeBase::ThrowGrenade( CBasePlayer *pOwner )
{
	// S:0x18039a110 (ThrowGrenade) + S:0x180398ca0 (GetThrowOrigin) + S:0x180398a00 (Create)
	if ( !pOwner || !m_Instance.pDef )
		return;

	const INSWeaponDef_t *pDef = m_Instance.pDef;
	const INSExplosiveDef_t *pExp = m_Instance.GetEffectiveExplosiveDef();
	const bool bUnderhand = ( m_iThrowState == 3 || m_iThrowState == 4 );

	// S:0x180398a00: detonation at the cook end when the spoon was released, else at
	// curtime + FuseTime; no fuse when FuseTime <= 0.
	float flFuseRemaining = 0.0f;
	if ( pExp && pExp->flFuseTime > 0.0f )
		flFuseRemaining = ( m_flCookEndTime > 0.0f ) ? MAX( m_flCookEndTime - gpGlobals->curtime, 0.0f ) : pExp->flFuseTime;

	bool bProne = false;
	if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
		bProne = pShared->IsProne();

	// S:0x180398ca0 (GetThrowOrigin): trace hull (-2,-2,-2)..(2,2,2) from eye to eye + fwd*18 (+ right*8 for underhand when not leaning)
	Vector vecEye = pOwner->Weapon_ShootPosition();
	Vector vecFwd, vecRight, vecUp;
	QAngle angThrow = pOwner->EyeAngles() + pOwner->GetPunchAngle();
	AngleVectors( angThrow, &vecFwd, &vecRight, &vecUp );

	Vector vecTarget = vecEye + vecFwd * 18.0f;
	if ( bUnderhand )
		vecTarget += vecRight * 8.0f;

	trace_t trOrigin;
	UTIL_TraceHull( vecEye, vecTarget, Vector( -2.0f, -2.0f, -2.0f ), Vector( 2.0f, 2.0f, 2.0f ),
		MASK_SOLID, pOwner, COLLISION_GROUP_NONE, &trOrigin );
	Vector vecSrc = trOrigin.endpos;

	// S:0x18039a110:
	//   Overhand: vel = fwd * throwSpeed + player.AbsVelocity (1.0x, no +vecUp*120)
	//   Underhand: vel = fwd * rollSpeed + Vector(0,0,rollUpSpeed) + player.AbsVelocity (1.0x)
	Vector vecVel;
	if ( bUnderhand )
	{
		const float flSpeed = bProne ? pDef->flGrenadeRollSpeedProne : pDef->flGrenadeRollSpeed;
		const float flUp = bProne ? pDef->flGrenadeRollUpSpeedProne : pDef->flGrenadeRollUpSpeed;
		vecVel = vecFwd * flSpeed + Vector( 0.0f, 0.0f, flUp ) + pOwner->GetAbsVelocity();
	}
	else
	{
		const float flSpeed = bProne ? pDef->flGrenadeThrowSpeedProne : pDef->flGrenadeThrowSpeed;
		vecVel = vecFwd * flSpeed + pOwner->GetAbsVelocity();
	}

#ifdef GAME_DLL
	if ( pExp )
		INS2_CreateGrenadeProjectile( pExp->name.Get(), pOwner, vecSrc, vec3_angle, vecVel, flFuseRemaining );
#endif

	if ( m_Instance.magState.nCurrentMagRounds > 0 )
		m_Instance.magState.nCurrentMagRounds -= 1;
	SyncNetStateFromInstance();

	// S:0x18039a110 tail: thrown flag set, throw time cleared.
	m_bThrown = true;
	m_flThrowTime = 0.0f;
	m_flCookEndTime = 0.0f;
}

void CINSGrenadeBase::DropGrenadeAtFeet( CBasePlayer *pOwner )
{
	// S:0x180398770 (DropGrenade on overcook): origin = eye + fwd*16, vel = player.AbsVelocity, fuse = 0
	if ( !pOwner || !m_Instance.pDef )
		return;

	m_bPinPulled = false;
	m_flCookEndTime = 0.0f;

	const INSExplosiveDef_t *pExp = m_Instance.GetEffectiveExplosiveDef();
	Vector vecFwd;
	AngleVectors( pOwner->EyeAngles(), &vecFwd );
	Vector vecSrc = pOwner->Weapon_ShootPosition() + vecFwd * 16.0f;

#ifdef GAME_DLL
	if ( pExp )
		INS2_CreateGrenadeProjectile( pExp->name.Get(), pOwner, vecSrc, vec3_angle, pOwner->GetAbsVelocity(), 0.0f );
#endif

	if ( m_Instance.magState.nCurrentMagRounds > 0 )
		m_Instance.magState.nCurrentMagRounds -= 1;
	SyncNetStateFromInstance();
	m_bThrown = true;
}

void CINSGrenadeBase::ItemPostFrame()
{
	// S:0x1803995c0 / C:0x18038d8e0
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner )
		return;
	EnsureTheaterInitialized();

	if ( gpGlobals->curtime >= m_flNextPrimaryAttack && m_bPinPulled )
	{
		// Overcooked in hand → drop at the feet (vtable +3784, S:0x180398770).
		if ( m_flCookEndTime > 0.0f && m_flCookEndTime <= gpGlobals->curtime )
		{
			DropGrenadeAtFeet( pOwner );
			return;
		}
		if ( !INS2_GrenadeHoldButtons( pOwner ) )
		{
			StartThrow( pOwner );
			return;
		}
		// Cook only once: states other than 2..5, or 3 (underhand not yet cooked).
		if ( INS2_GrenadeCookPressed( pOwner ) && ( ( m_iThrowState - 2 ) & ~3 || m_iThrowState == 3 ) && IsCookable() )
		{
			CookSpoon();
			return;
		}
	}

	// Throw time reached → projectile (vtable +3792, S:0x18039A110).
	if ( m_flThrowTime > 0.0f && m_flThrowTime <= gpGlobals->curtime )
	{
		ThrowGrenade( pOwner );
		return;
	}

	if ( m_bThrown )
	{
		// After the throw animation (idle time), INS2 redeploys or switches away
		// (S:0x1803995c0: player vfunc +2688 / weapon +2272 / +2872; the predicate
		// S:0x180354F10 is unresolved). Port: redraw while grenades remain; the last thrown
		// grenade removes the weapon from the inventory (user request).
		if ( gpGlobals->curtime <= m_flTimeWeaponIdle )
			return;
		m_bThrown = false;
		m_iThrowState = 0;
		if ( m_Instance.magState.nCurrentMagRounds > 0 )
		{
			Deploy();
			return;
		}
		pOwner->SwitchToNextBestWeapon( this );
#ifdef GAME_DLL
		if ( pOwner->RemovePlayerItem( this ) )
			UTIL_Remove( this );
#endif
		return;
	}

	BaseClass::ItemPostFrame();
}
