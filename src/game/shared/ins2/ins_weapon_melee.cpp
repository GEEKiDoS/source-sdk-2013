//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSWeaponMeleeBase implementation:
//          INS2 melee swing combo & sweep trace
//          (S:0x1803b0620 / S:0x1803b0740 / S:0x1803affa0 / S:0x1803b0950 /
//           S:0x1803b03e0 / S:0x1803b0330 / S:0x1803b0390 / S:0x1803578e0;
//           client C:0x1803a1aa0 / C:0x1803a1bd0 / C:0x1803a1570 / C:0x1803a1d80 /
//           C:0x1803a1950)
//          + L4D2 shove sweep via CTerrorPlayer::TraceTerrorShove (approved
//          non-stock feature; sweep parameters from terror_weapon.cpp:659-891).
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_weapon_melee.h"
#include "ins2/ins_input.h"
#include "takedamageinfo.h"
#include "in_buttons.h"
#include "activitylist.h"
#include "rumble_shared.h"
#include "l4d2/gamerules/terror_gamerules.h"
#include "l4d2/terror_trace_filter.h"

#ifdef GAME_DLL
#include "l4d2/player/terrorplayer.h"
#include "l4d2/player/terror_lagcompensation.h"
#include "ilagcompensationmanager.h"
#else
#include "l4d2/player/c_terrorplayer.h"
#include "cliententitylist.h"
#include "c_rumble.h"
#include "effect_dispatch_data.h"
#include "c_te_effect_dispatch.h"
#include "datacache/imdlcache.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

IMPLEMENT_NETWORKCLASS_ALIASED( INSWeaponMeleeBase, DT_INSWeaponMeleeBase )

BEGIN_NETWORK_TABLE( CINSWeaponMeleeBase, DT_INSWeaponMeleeBase )
#ifdef CLIENT_DLL
	RecvPropInt( RECVINFO( m_iSwingIndex ) ),
	RecvPropTime( RECVINFO( m_flLastAttackTime ) ),
	RecvPropBool( RECVINFO( m_bINSMeleeSwinging ) ),
	RecvPropTime( RECVINFO( m_flINSMeleeSwingStartTime ) ),
	RecvPropFloat( RECVINFO( m_flINSMeleeSwingDuration ) ),
	RecvPropInt( RECVINFO( m_iActiveSwingIndex ) ),
#else
	SendPropInt( SENDINFO( m_iSwingIndex ), 4, SPROP_UNSIGNED ),
	SendPropTime( SENDINFO( m_flLastAttackTime ) ),
	SendPropBool( SENDINFO( m_bINSMeleeSwinging ) ),
	SendPropTime( SENDINFO( m_flINSMeleeSwingStartTime ) ),
	SendPropFloat( SENDINFO( m_flINSMeleeSwingDuration ) ),
	SendPropInt( SENDINFO( m_iActiveSwingIndex ), 4, SPROP_UNSIGNED ),
#endif
END_NETWORK_TABLE()

BEGIN_PREDICTION_DATA( CINSWeaponMeleeBase )
#ifdef CLIENT_DLL
	DEFINE_PRED_FIELD( m_iSwingIndex, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flLastAttackTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bINSMeleeSwinging, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flINSMeleeSwingStartTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flINSMeleeSwingDuration, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iActiveSwingIndex, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
#endif
END_PREDICTION_DATA()

LINK_ENTITY_TO_CLASS( weapon_ins_melee_base, CINSWeaponMeleeBase );

// Direction enum parser (S:0x1803b2470, table S:0x1806cbdf0):
// N=0, S=1, E=2, W=3, NE=4, SE=5, SW=6, NW=7
static int ParseINSMeleeDirection( const char *pszDir )
{
	if ( !pszDir || !pszDir[0] )
		return -1;
	if ( Q_stricmp( pszDir, "N" ) == 0 ) return 0;
	if ( Q_stricmp( pszDir, "S" ) == 0 ) return 1;
	if ( Q_stricmp( pszDir, "E" ) == 0 ) return 2;
	if ( Q_stricmp( pszDir, "W" ) == 0 ) return 3;
	if ( Q_stricmp( pszDir, "NE" ) == 0 ) return 4;
	if ( Q_stricmp( pszDir, "SE" ) == 0 ) return 5;
	if ( Q_stricmp( pszDir, "SW" ) == 0 ) return 6;
	if ( Q_stricmp( pszDir, "NW" ) == 0 ) return 7;
	return -1;
}

// S:0x1803b0330: N/NE/NW -> -45.0f, S/SE/SW -> +45.0f, E/W -> 0.0f
static float GetINSMeleeDirPitch( int nDir )
{
	switch ( nDir )
	{
	case 0: case 4: case 7: return -45.0f;
	case 1: case 5: case 6: return 45.0f;
	default: return 0.0f;
	}
}

// S:0x1803b0390: E/NE/SE -> -45.0f, W/SW/NW -> +45.0f, N/S -> 0.0f
static float GetINSMeleeDirYaw( int nDir )
{
	switch ( nDir )
	{
	case 2: case 4: case 5: return -45.0f;
	case 3: case 6: case 7: return 45.0f;
	default: return 0.0f;
	}
}

// S:0x1803b0950: vertical/diagonal directions (N,S,NE,SE,SW,NW) use 16u half-extent; E/W uses 4u
static bool IsINSMeleeWideHullDir( int nDir )
{
	return ( nDir == 0 || nDir == 1 || nDir == 4 || nDir == 5 || nDir == 6 || nDir == 7 );
}

#ifdef GAME_DLL
// S:0x1803578e0: 3-dot backstab check on XY plane
static bool IsINSMeleeBackstab( CBasePlayer *pAttacker, CBaseEntity *pVictim )
{
	Vector vecToVictim = pVictim->WorldSpaceCenter() - pAttacker->WorldSpaceCenter();
	vecToVictim.z = 0.0f;
	VectorNormalize( vecToVictim );

	Vector vecAttackerFwd;
	AngleVectors( pAttacker->EyeAngles(), &vecAttackerFwd );
	vecAttackerFwd.z = 0.0f;
	VectorNormalize( vecAttackerFwd );

	Vector vecVictimFwd;
	AngleVectors( pVictim->EyeAngles(), &vecVictimFwd );
	vecVictimFwd.z = 0.0f;
	VectorNormalize( vecVictimFwd );

	return DotProduct( vecVictimFwd, vecToVictim ) > 0.0f
		&& DotProduct( vecAttackerFwd, vecToVictim ) > 0.5f
		&& DotProduct( vecAttackerFwd, vecVictimFwd ) > -0.3f;
}
#endif

CINSWeaponMeleeBase::CINSWeaponMeleeBase()
	: m_vecLastMeleeSwingDir( vec3_origin )
	, m_bShoveInProgress( false )
	, m_flShoveStartTime( 0.0f )
	, m_flShoveDuration( 0.0f )
	, m_flShoveRange( 0.0f )
	, m_nShoveFrames( 0 )
	, m_vecLastShoveDir( vec3_origin )
	, m_bReleasedAltFire( true )
	, m_bQuickMeleeQueued( false )
{
	m_iSwingIndex = 0;
	m_flLastAttackTime = 0.0f;
	m_bINSMeleeSwinging = false;
	m_flINSMeleeSwingStartTime = 0.0f;
	m_flINSMeleeSwingDuration = 0.0f;
	m_iActiveSwingIndex = 0;
}

bool CINSWeaponMeleeBase::Holster( CBaseCombatWeapon *pSwitchingTo )
{
	m_bINSMeleeSwinging = false;
	m_hQuickMeleeReturn = NULL;
	m_bQuickMeleeQueued = false;
	CancelL4D2Shove();
	return BaseClass::Holster( pSwitchingTo );
}

#ifdef GAME_DLL
void CINSWeaponMeleeBase::StartQuickMelee( CBaseCombatWeapon *pReturn )
{
	// The switch ran Deploy (draw animation, its attack delay and the owner's next-attack time
	// from DefaultDeploy); the swing replaces the draw animation in the same frame.
	m_hQuickMeleeReturn = pReturn;
	m_bQuickMeleeQueued = false;
	m_flNextPrimaryAttack = gpGlobals->curtime;
	if ( CBaseCombatCharacter *pOwner = GetOwner() )
		pOwner->SetNextAttack( gpGlobals->curtime );
	PrimaryAttack();
}

bool INS2_StartQuickMelee( CBasePlayer *pOwner, CWeaponINSBase *pFrom )
{
	if ( !pOwner || !pFrom || dynamic_cast< CINSWeaponMeleeBase * >( pFrom ) )
		return false;
	CINSWeaponMeleeBase *pMelee = dynamic_cast< CINSWeaponMeleeBase * >( pOwner->Weapon_GetSlot( 3 ) );
	if ( !pMelee || !pOwner->Weapon_Switch( pMelee ) )
		return false;
	pMelee->StartQuickMelee( pFrom );
	return true;
}
#endif

void CINSWeaponMeleeBase::PrimaryAttack()
{
	// S:0x1803b0620 / C:0x1803a1aa0
	EnsureTheaterInitialized();
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner || !m_Instance.pDef )
		return;

	StartINSMeleeSwing( pOwner );
	m_flLastAttackTime = gpGlobals->curtime;
}

void CINSWeaponMeleeBase::StartINSMeleeSwing( CBasePlayer *pOwner )
{
	// S:0x1803b0740 / C:0x1803a1bd0
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	const int nCount = pDef->meleeSwings.Count();

	m_iActiveSwingIndex = m_iSwingIndex;

	Activity actSwing = ACT_VM_HITCENTER;
	float flSwingDur = 1.0f; // S:0x1803903b0 SwingAttack Duration parser default
	if ( nCount > 0 )
	{
		if ( m_iActiveSwingIndex < 0 || m_iActiveSwingIndex >= nCount )
			m_iActiveSwingIndex = 0;
		const INSWeaponDef_t::MeleeSwingAttack_t &sw = pDef->meleeSwings[m_iActiveSwingIndex];
		if ( !sw.activityName.IsEmpty() )
		{
			int idx = ActivityList_IndexForName( sw.activityName.Get() );
			if ( idx != ACT_INVALID )
				actSwing = (Activity)idx;
		}
		flSwingDur = sw.flDuration;
	}

	SendWeaponAnim( actSwing );
	DoOwnerAnimEvent( PLAYERANIMEVENT_ATTACK_PRIMARY );

	// S:0x1803b07c0..0x1803b0848: m_flNextPrimaryAttack = curtime + SequenceDuration();
	// SetWeaponIdleTime( curtime + flMeleeWeaponIdleTime ); WeaponSound( MELEE_MISS )
	float flSeqDur = GetActivityDurationSafe( actSwing, 1.0f );
	if ( flSeqDur <= 0.0f )
		flSeqDur = flSwingDur;
	m_flNextPrimaryAttack = gpGlobals->curtime + flSeqDur;
	SetWeaponIdleTime( gpGlobals->curtime + pDef->flMeleeWeaponIdleTime );
	WeaponSound( MELEE_MISS );

	// Advance combo index (S:0x1803b03e0 / C:0x1803a1950):
	// increment, reset to 0 if melee_combo_reset_time > 0 && curtime - m_flLastAttackTime > reset_time, or >= count
	m_iSwingIndex = m_iSwingIndex + 1;
	const float flResetTime = melee_combo_reset_time.GetFloat();
	if ( ( flResetTime > 0.0f && ( gpGlobals->curtime - m_flLastAttackTime ) > flResetTime )
		|| nCount <= 0 || m_iSwingIndex >= nCount )
	{
		m_iSwingIndex = 0;
	}

	// Start swing timer (S:0x1803b0871..0x1803b08fd)
	m_bINSMeleeSwinging = true;
	m_flINSMeleeSwingStartTime = gpGlobals->curtime;
	m_flINSMeleeSwingDuration = flSwingDur;
	m_meleeHitEntities.RemoveAll();
	m_vecLastMeleeSwingDir = vec3_origin;
	UpdateINSMeleeSwing( pOwner );
}

void CINSWeaponMeleeBase::UpdateINSMeleeSwing( CBasePlayer *pOwner )
{
	// S:0x1803affa0 / C:0x1803a1570
	if ( !pOwner || !m_Instance.pDef )
		return;

	const INSWeaponDef_t *pDef = m_Instance.pDef;
	const int nCount = pDef->meleeSwings.Count();
	if ( nCount <= 0 || m_iActiveSwingIndex < 0 || m_iActiveSwingIndex >= nCount )
		return;

	const INSWeaponDef_t::MeleeSwingAttack_t &sw = pDef->meleeSwings[m_iActiveSwingIndex];
	const float flElapsed = gpGlobals->curtime - m_flINSMeleeSwingStartTime;
	if ( flElapsed < sw.flStartTime || flElapsed > sw.flEndTime )
		return;

#ifdef GAME_DLL
	StartTerrorLagCompensation( pOwner, TERROR_LAG_COMPENSATE_BOUNDS, vec3_origin, vec3_angle, 0.0f );
#endif

	const float flWindow = sw.flEndTime - sw.flStartTime;
	float flFrac = ( flWindow > 0.0f ) ? clamp( ( flElapsed - sw.flStartTime ) / flWindow, 0.0f, 1.0f ) : 0.0f;

	Vector vecEyeFwd;
	AngleVectors( pOwner->EyeAngles(), &vecEyeFwd );
	QAngle angSweep;
	VectorAngles( vecEyeFwd, angSweep );

	const int nStartDir = ParseINSMeleeDirection( sw.startDir.Get() );
	const int nEndDir = ParseINSMeleeDirection( sw.endDir.Get() );
	angSweep.y += GetINSMeleeDirYaw( nStartDir ) * ( 1.0f - flFrac ) + GetINSMeleeDirYaw( nEndDir ) * flFrac;
	angSweep.x += GetINSMeleeDirPitch( nStartDir ) * ( 1.0f - flFrac ) + GetINSMeleeDirPitch( nEndDir ) * flFrac;

	Vector vecCurDir;
	AngleVectors( angSweep, &vecCurDir );

	// S:0x1803b0180: 4 interpolated rays (i = 0..3, t = i * (1/3)) from last dir to cur dir
	if ( m_vecLastMeleeSwingDir != vec3_origin )
	{
		for ( int i = 0; i <= 3; ++i )
		{
			const float t = (float)i * ( 1.0f / 3.0f );
			Vector vecRay = m_vecLastMeleeSwingDir + ( vecCurDir - m_vecLastMeleeSwingDir ) * t;
			VectorNormalize( vecRay );
			TraceINSMeleeHit( pOwner, vecRay );
		}
	}
	m_vecLastMeleeSwingDir = vecCurDir;

#ifdef GAME_DLL
	lagcompensation->FinishLagCompensation( pOwner );
#endif
}

bool CINSWeaponMeleeBase::TraceINSMeleeHit( CBasePlayer *pOwner, const Vector &vecDir )
{
	// S:0x1803b0950 / C:0x1803a1d80
	if ( !pOwner || !m_Instance.pDef )
		return false;

	const INSWeaponDef_t *pDef = m_Instance.pDef;
	const INSWeaponDef_t::MeleeSwingAttack_t *pSw = ( m_iActiveSwingIndex >= 0 && m_iActiveSwingIndex < pDef->meleeSwings.Count() )
		? &pDef->meleeSwings[m_iActiveSwingIndex] : NULL;

	Vector vecSrc = pOwner->Weapon_ShootPosition();
	Vector vecEyeFwd, vecEyeRight, vecEyeUp;
	AngleVectors( pOwner->EyeAngles(), &vecEyeFwd, &vecEyeRight, &vecEyeUp );

	Vector vecDirNorm = vecDir;
	VectorNormalize( vecDirNorm );

	// S:0x1803b09f5: effective range = dot(eyeForward, rayDir) * MeleeRange
	const float flDist = DotProduct( vecEyeFwd, vecDirNorm ) * (float)pDef->nMeleeRange;
	Vector vecEnd = vecSrc + vecDirNorm * flDist;

	// S:0x1803b0a45: 16u hull for vertical/diagonal directions, 4u for horizontal E/W
	float flHalf = 4.0f;
	if ( pSw )
	{
		const int nStart = ParseINSMeleeDirection( pSw->startDir.Get() );
		const int nEnd = ParseINSMeleeDirection( pSw->endDir.Get() );
		if ( IsINSMeleeWideHullDir( nStart ) || IsINSMeleeWideHullDir( nEnd ) )
			flHalf = 16.0f;
	}

	trace_t tr;
	UTIL_TraceHull( vecSrc, vecEnd, Vector( -flHalf, -flHalf, -flHalf ), Vector( flHalf, flHalf, flHalf ),
		0x4600400B, pOwner, COLLISION_GROUP_NONE, &tr );

	if ( !tr.DidHit() || !tr.m_pEnt )
		return false;

	CBaseEntity *pHit = tr.m_pEnt;
	for ( int i = 0; i < m_meleeHitEntities.Count(); ++i )
	{
		if ( m_meleeHitEntities[i].Get() == pHit )
			return false;
	}

#ifdef GAME_DLL
	int nDamageType = pDef->nMeleeDamageType;
	if ( !pHit->IsWorld() )
	{
		float flDamage = (float)pDef->nMeleeDamage;
		if ( pDef->nMeleeDamageBehindBonus > 0 && pHit->MyCombatCharacterPointer() != NULL )
		{
			if ( IsINSMeleeBackstab( pOwner, pHit ) )
			{
				flDamage += (float)pDef->nMeleeDamageBehindBonus;
				nDamageType |= DMG_SONIC; // 0x200 backstab flag in S:0x1803b109d
			}
		}

		Vector vecForce = vec3_origin;
		if ( pSw )
		{
			vecForce = vecEyeFwd * pSw->vecForceDir.x + vecEyeRight * pSw->vecForceDir.y + vecEyeUp * pSw->vecForceDir.z;
		}
		if ( pHit->GetNonShadowMass() > 400.0f )
		{
			nDamageType |= DMG_PREVENT_PHYSICS_FORCE;
			vecForce = vec3_origin;
		}

		ClearMultiDamage();
		CTakeDamageInfo dmgInfo( pOwner, pOwner, this, vecForce, tr.endpos, flDamage, nDamageType );
		pHit->DispatchTraceAttack( dmgInfo, vecDirNorm, &tr );
		ApplyMultiDamage();
	}

	if ( pHit->MyCombatCharacterPointer() != NULL )
	{
		pHit->ImpactTrace( &tr, nDamageType );
		WeaponSound( MELEE_HIT );
	}
	else
	{
		WeaponSound( MELEE_HIT_WORLD );
	}
#else
	if ( pHit->MyCombatCharacterPointer() != NULL )
		WeaponSound( MELEE_HIT );
	else
		WeaponSound( MELEE_HIT_WORLD );
#endif

	if ( m_meleeHitEntities.Count() < 128 )
		m_meleeHitEntities.AddToTail( pHit );
	return true;
}

void CINSWeaponMeleeBase::SecondaryAttack()
{
	EnsureTheaterInitialized();
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner )
		return;

	// L4D2 shove on secondary attack (approved non-stock feature, plan §1 & M5)
	StartL4D2Shove( pOwner );
}

void CINSWeaponMeleeBase::StartL4D2Shove( CBasePlayer *pOwner )
{
	// Stock L4D2 CTerrorWeapon::SecondaryAttack / Swing (terror_weapon.cpp:638-760)
	CTerrorPlayer *pTerror = ToTerrorPlayer( pOwner );
	if ( !pTerror || m_bShoveInProgress || !pTerror->IsShoveAvailable() || pTerror->IsIncapacitated() || pTerror->IsGhost() || !pTerror->CanAttack() )
		return;
	if ( pTerror->IsLunging() )
		return;
	if ( pTerror->m_isHangingFromTongue ||
		( pTerror->m_tongueOwner.Get() && !pTerror->m_isHangingFromTongue && static_cast< double >( gpGlobals->curtime ) - pTerror->m_tongueVictimTimer.GetStartTime() > 1.0 ) ||
		static_cast< double >( gpGlobals->curtime ) < pTerror->m_stunTimer.m_timestamp.Get() ||
		pTerror->m_pounceAttacker.Get() || pTerror->m_pummelAttacker.Get() || !m_bReleasedAltFire )
		return;

	static ConVarRef z_gun_swing_interval( "z_gun_swing_interval" );
	static ConVarRef z_gun_swing_duration( "z_gun_swing_duration" );
	static ConVarRef z_gun_range( "z_gun_range" );
	static ConVarRef z_gun_swing_vs_cooldown( "z_gun_swing_vs_cooldown" );
	static ConVarRef z_gun_swing_vs_restore_time( "z_gun_swing_vs_restore_time" );
	static ConVarRef z_gun_swing_vs_amt_penalty( "z_gun_swing_vs_amt_penalty" );
	static ConVarRef z_gun_swing_coop_min_penalty( "z_gun_swing_coop_min_penalty" );
	static ConVarRef z_gun_swing_coop_max_penalty( "z_gun_swing_coop_max_penalty" );
	static ConVarRef z_gun_swing_vs_min_penalty( "z_gun_swing_vs_min_penalty" );
	static ConVarRef z_gun_swing_vs_max_penalty( "z_gun_swing_vs_max_penalty" );

	const float flInterval = z_gun_swing_interval.GetFloat();
	const float flDuration = z_gun_swing_duration.GetFloat();
	const float flRange = z_gun_range.GetFloat();

	float flPenaltyTime = 0.0f;
	if ( ( pTerror->GetTeamNumber() == TEAM_SURVIVOR || pTerror->GetTeamNumber() == TEAM_L4D1_SURVIVOR ) && !pTerror->IsBot() )
	{
		const int nOldPenalty = pTerror->m_iShovePenalty;
		if ( pTerror->IsAdrenalineActive() )
		{
			pTerror->m_iShovePenalty = 0;
		}
		else
		{
			const float flSinceShove = static_cast< float >( static_cast< double >( gpGlobals->curtime ) -
				static_cast< double >( pTerror->m_flNextShoveTime ) );
			const float flCool = z_gun_swing_vs_cooldown.GetFloat();
			if ( flCool != 0.0f )
			{
				const bool bCoop = TerrorGameRules() && TerrorGameRules()->IsCoopMode();
				const int nMin = bCoop ? z_gun_swing_coop_min_penalty.GetInt() : z_gun_swing_vs_min_penalty.GetInt();
				const int nMax = bCoop ? z_gun_swing_coop_max_penalty.GetInt() : z_gun_swing_vs_max_penalty.GetInt();
				const float flChange = !( flCool >= flSinceShove )
					? -RemapValClamped( flSinceShove - flCool, 0.0f, z_gun_swing_vs_restore_time.GetFloat(), 0.0f, static_cast< float >( nMax ) )
					: 1.0f;
				float flVal = clamp( static_cast< float >( nOldPenalty ) + flChange, 0.0f, static_cast< float >( nMax ) );
				const int nPenalty = static_cast< int >( flVal );
				if ( nPenalty >= nMin )
					flPenaltyTime = RemapValClamped( static_cast< float >( nPenalty ), static_cast< float >( nMin ), static_cast< float >( nMax ), 0.0f, z_gun_swing_vs_amt_penalty.GetFloat() );
				pTerror->m_iShovePenalty = nPenalty;
			}
		}
#ifdef CLIENT_DLL
		pTerror->m_flLastShoveTime = gpGlobals->curtime;
#endif
	}

	m_bShoveInProgress = true;
	m_bReleasedAltFire = false;
	m_flShoveStartTime = gpGlobals->curtime;
	m_flShoveDuration = flDuration;
	m_flShoveRange = flRange;
	m_shoveAffectedEntities.RemoveAll();
	m_nShoveFrames = 0;
	m_vecLastShoveDir = vec3_origin;
	UpdateL4D2Shove( pOwner );

#ifdef CLIENT_DLL
	{
		Vector vecFwd;
		pTerror->EyeVectors( &vecFwd );
		CEffectData impact;
		impact.m_vStart = pTerror->Weapon_ShootPosition();
		impact.m_vOrigin = impact.m_vStart + vecFwd * m_flShoveRange;
		impact.m_nDamageType = DMG_CLUB;
		MDLCACHE_CRITICAL_SECTION();
		DispatchEffect( "RagdollImpact", impact );
	}
#endif

	const float flNext = gpGlobals->curtime + flInterval;
	m_flNextPrimaryAttack = flNext;
	m_flNextSecondaryAttack = flNext;
	pTerror->ExtendNextShoveTime( flNext + flPenaltyTime );

	SendWeaponAnim( ACT_VM_HITCENTER );
#ifdef GAME_DLL
	pTerror->DelayCalm( 2.0f );
	pTerror->DoTerrorAnimationEvent( TERROR_ANIMEVENT_MELEE_SHOVE, 0 );
	pTerror->RumbleEffect( RUMBLE_CROWBAR_SWING, 0, RUMBLE_FLAG_RESTART );
	pTerror->EmitSound( "Weapon.Swing" );
	pTerror->OnShove();
#endif
}

void CINSWeaponMeleeBase::UpdateL4D2Shove( CBasePlayer *pOwner )
{
	// Stock L4D2 CTerrorWeapon::UpdateSwing (terror_weapon.cpp:846-891):
	// sweeps yaw -45..+45, pitch 0..0 across 4 sub-steps per frame
	CTerrorPlayer *pTerror = ToTerrorPlayer( pOwner );
	if ( !pTerror )
		return;

#ifdef GAME_DLL
	StartTerrorLagCompensation( pTerror, TERROR_LAG_COMPENSATE_BOUNDS, vec3_origin, vec3_angle, 0.0f );
#endif

	Vector vecFwd;
	pTerror->EyeVectors( &vecFwd );
	const float flElapsed = gpGlobals->curtime - m_flShoveStartTime;
	float flProgress = ( m_flShoveDuration > 0.0f ) ? clamp( flElapsed / m_flShoveDuration, 0.0f, 1.0f ) : 1.0f;

	QAngle angSweep;
	VectorAngles( vecFwd, angSweep );
	const float flInverse = 1.0f - flProgress;
	angSweep.y += -45.0f * flInverse + 45.0f * flProgress;
	AngleVectors( angSweep, &vecFwd );

	if ( m_vecLastShoveDir != vec3_origin )
	{
		const int nLast = 4 - ( m_nShoveFrames != 0 );
		for ( int i = ( m_nShoveFrames != 0 ); i <= nLast; ++i )
		{
			Vector vecDir = m_vecLastShoveDir + ( vecFwd - m_vecLastShoveDir ) * ( (float)i / (float)nLast );
			VectorNormalize( vecDir );
#ifdef GAME_DLL
			if ( pTerror->TraceTerrorShove( this, m_flShoveRange, m_shoveAffectedEntities, 0, m_shoveHitSoundTimer, vecDir ) )
			{
				m_bShoveInProgress = false;
				break;
			}
#else
			const Vector vecStart = pTerror->Weapon_ShootPosition();
			const Vector vecEnd = vecStart + vecDir * m_flShoveRange;
			const Vector mins( -3.0f, -3.0f, -3.0f ), maxs( 3.0f, 3.0f, 3.0f );
			CTraceFilterSimpleListNoGhosts filter( COLLISION_GROUP_NONE );
			filter.AddEntityToIgnore( pTerror );
			for ( int j = 0; j < m_shoveAffectedEntities.Count(); ++j )
			{
				C_BaseEntity *pEnt = m_shoveAffectedEntities[j].Get();
				if ( pEnt && pEnt->MyCombatCharacterPointer() )
					filter.AddEntityToIgnore( pEnt );
			}
			trace_t tr;
			UTIL_TraceHull( vecStart, vecEnd, mins, maxs, MASK_SHOT | CONTENTS_GRATE, &filter, &tr );
			if ( tr.DidHit() && tr.m_pEnt )
			{
				if ( m_shoveAffectedEntities.Find( tr.m_pEnt ) == m_shoveAffectedEntities.InvalidIndex() )
				{
					if ( m_shoveAffectedEntities.Count() < 128 )
						m_shoveAffectedEntities.AddToTail( tr.m_pEnt );
					if ( tr.m_pEnt->IsPlayer() || tr.m_pEnt->IsNextBot() )
						RumbleEffect( 5, 0, RUMBLE_FLAG_RESTART );
				}
			}
#endif
		}
		++m_nShoveFrames;
	}
	m_vecLastShoveDir = vecFwd;

#ifdef GAME_DLL
	lagcompensation->FinishLagCompensation( pTerror );
#endif
}

void CINSWeaponMeleeBase::CancelL4D2Shove()
{
	m_bShoveInProgress = false;
}

void CINSWeaponMeleeBase::ItemPostFrame()
{
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( pOwner )
		m_bReleasedAltFire = m_bReleasedAltFire || !( pOwner->m_nButtons & IN_ATTACK2 );

	BaseClass::ItemPostFrame();

	// Deviation (user request): +melee swings again (queued while a swing runs); after a quick
	// melee with nothing pending, the weapon it came from is drawn again.
	if ( pOwner )
	{
		if ( INS2_GetPlayerINSButtonsPressed( pOwner ) & IN_INS_QUICKMELEE )
			m_bQuickMeleeQueued = true;
		if ( m_bQuickMeleeQueued && m_flNextPrimaryAttack <= gpGlobals->curtime )
		{
			m_bQuickMeleeQueued = false;
			PrimaryAttack();
		}
#ifdef GAME_DLL
		CBaseCombatWeapon *pReturn = m_hQuickMeleeReturn.Get();
		if ( pReturn && !m_bQuickMeleeQueued && !m_bINSMeleeSwinging && m_flNextPrimaryAttack <= gpGlobals->curtime &&
			pReturn->GetOwner() == pOwner )
		{
			m_hQuickMeleeReturn = NULL;
			pOwner->Weapon_Switch( pReturn );
		}
#endif
	}

	// S:0x1803b0510 / C:0x1803a1a30: drive INS2 melee swing sweep
	if ( pOwner && m_bINSMeleeSwinging )
	{
		UpdateINSMeleeSwing( pOwner );
		if ( ( gpGlobals->curtime - m_flINSMeleeSwingStartTime ) > m_flINSMeleeSwingDuration )
			m_bINSMeleeSwinging = false;
	}

	// Stock L4D2 CTerrorWeapon::ItemPostFrame shove sweep driver (terror_weapon.cpp:506-521)
	if ( pOwner && m_bShoveInProgress )
	{
		CTerrorPlayer *pTerror = ToTerrorPlayer( pOwner );
		if ( !pTerror || static_cast< double >( gpGlobals->curtime ) < static_cast< double >( pTerror->m_stunTimer.m_timestamp.Get() ) ||
			pTerror->IsBeingPounced() || pTerror->IsPummelVictim() )
		{
			CancelL4D2Shove();
		}
		else if ( gpGlobals->curtime < ( m_flShoveStartTime + m_flShoveDuration ) )
		{
			UpdateL4D2Shove( pOwner );
		}
		else
		{
			m_bShoveInProgress = false;
			UpdateL4D2Shove( pOwner );
		}
	}
}
