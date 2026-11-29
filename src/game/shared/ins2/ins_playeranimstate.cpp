//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 third-person player animation state for Security
//          soldiers (remote players and survivor bots).
//
// Binary citations (INS2 x64):
//   Client vtable: C:0x1806f5f38   Server vtable: S:0x1806bc538
//   ClearAnimationState:       C:0x1802ee190 / S:0x180361090
//   DoAnimationEvent:          C:0x1802ee950 / S:0x1803615c0
//   Update:                    C:0x1802f0ae0 / S:0x180363750
//   TranslateActivity:         C:0x1802f0980 / S:0x180363600
//   HandleJumping:             C:0x1802efda0 / S:0x180362990
//   HandleMoving:              C:0x1802f0260 / S:0x180362e50
//   SetupPoseParameters:       C:0x1802f0920 / S:0x1803635a0 ("body_height")
//   ComputePoseParam_AimPitch: S:0x18016bdb0 (negates m_flEyePitch)
//   ComputePoseParam_AimYaw:   C:0x1802ee330 / S:0x180361210 (45 deg deadzone, negates yaw delta)
//   ComputePoseParam_MoveYaw:  S:0x18016c010 (move_x = cos*scale, move_y = -sin*scale)
//   ComputePoseParam_BodyHeight: C:0x1802ee500 (world-unit height [45..75] per animations_player_a.mdl)
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_playeranimstate.h"
#include "ins2/ins_theater.h"
#include "ins2/ins_weapon_entity.h"
#include "ins2/ins_player_shared.h"
#include "activitylist.h"
#include "studio.h"
#include "animation.h"
#include "bone_setup.h"
#include "datacache/imdlcache.h"

#ifdef CLIENT_DLL
#include "l4d2/player/c_terrorplayer.h"
#include "ins2/ins_sound.h"
#else
#include "l4d2/player/terrorplayer.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

extern ConVar mp_feetyawrate;

CINSPlayerAnimState::CINSPlayerAnimState( CTerrorPlayer *pPlayer )
	: BaseClass( pPlayer )
	, m_bINSAirborne( false )
	, m_flINSJumpStartTime( 0.0f )
	, m_nINSBodyHeightPoseParam( -1 )
	, m_bINSSlideAnim( false )
	, m_bINSStanceTransition( false )
	, m_iINSTransitionTarget( -1 )
	, m_iINSCurrentStance( -1 )
	, m_iINSLastStance( -1 )
	, m_eUntranslatedActivity( ACT_INVALID )
	, m_flUntranslatedStart( 0.0f )
	, m_flUntranslatedDuration( 0.0f )
{
}

void CINSPlayerAnimState::ClearAnimationState()
{
	// C:0x1802ee190 / S:0x180361090
	m_bINSAirborne = false;
	m_flINSJumpStartTime = 0.0f;
	m_nINSBodyHeightPoseParam = -1;
	m_bINSSlideAnim = false;
	m_bINSStanceTransition = false;
	m_iINSTransitionTarget = -1;
	m_iINSCurrentStance = -1;
	m_iINSLastStance = -1;
	BaseClass::ClearAnimationState();
}

bool CINSPlayerAnimState::IsINSControlled() const
{
	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( const_cast<CINSPlayerAnimState *>( this )->GetBasePlayer() );
	if ( !pPlayer )
		return false;
	const int nTeam = pPlayer->GetTeamNumber();
	if ( nTeam != TEAM_SURVIVOR && nTeam != TEAM_L4D1_SURVIVOR )
		return false;
	if ( !pPlayer->IsAlive() )
		return false;
	// A pinned (dominated) survivor stays INS-controlled: the L4D2 victim activity then falls back
	// to an INS2 idle (never the 'ragdoll' bind pose, sequence 0) and is retargeted on the client.
	if ( pPlayer->IsIncapacitated() || pPlayer->IsHangingFromLedge() )
		return false;
	return true;
}

bool CINSPlayerAnimState::IsWeaponIronsighted() const
{
	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( const_cast<CINSPlayerAnimState *>( this )->GetBasePlayer() );
	if ( !pPlayer )
		return false;
	CBaseCombatWeapon *pWpn = pPlayer->GetActiveWeapon();
	CWeaponINSBase *pINSWpn = dynamic_cast<CWeaponINSBase *>( pWpn );
	if ( pINSWpn )
		return pINSWpn->IsIronsighted();
	return false;
}

bool CINSPlayerAnimState::IsWeaponMelee() const
{
	const char *pszTable = GetActiveWeaponActTable();
	return pszTable && Q_stricmp( pszTable, "KNIFE" ) == 0;
}

const char *CINSPlayerAnimState::GetActiveWeaponActTable() const
{
	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( const_cast<CINSPlayerAnimState *>( this )->GetBasePlayer() );
	if ( !pPlayer )
		return "SHORTRIFLE";

	CBaseCombatWeapon *pWpn = pPlayer->GetActiveWeapon();
	if ( !pWpn )
		return "KNIFE";

	// Prefer theater act_table directly from CWeaponINSBase (all 17 INS2 act tables).
	if ( CWeaponINSBase *pINSWpn = dynamic_cast<CWeaponINSBase *>( pWpn ) )
	{
		if ( const INSWeaponDef_t *pDef = pINSWpn->GetINSInstance().pDef )
		{
			if ( !pDef->actTable.IsEmpty() )
				return pDef->actTable.Get();
		}
	}

	const char *pszClass = pWpn->GetClassname();
	if ( !pszClass || !pszClass[0] )
		return "SHORTRIFLE";

	if ( const INSWeaponDef_t *pDef = INSTheater()->FindWeapon( pszClass ) )
	{
		if ( !pDef->actTable.IsEmpty() )
			return pDef->actTable.Get();
	}

	if ( Q_stristr( pszClass, "pistol" ) )
		return "PISTOL";
	if ( Q_stristr( pszClass, "shotgun" ) )
		return "SHOT";
	if ( Q_stristr( pszClass, "smg" ) )
		return "SMG_MAGHELD";
	if ( Q_stristr( pszClass, "sniper" ) || Q_stristr( pszClass, "hunting" ) )
		return "BOLT";
	if ( Q_stristr( pszClass, "melee" ) || Q_stristr( pszClass, "knife" ) || Q_stristr( pszClass, "kabar" ) || Q_stristr( pszClass, "gurkha" ) )
		return "KNIFE";
	if ( Q_stristr( pszClass, "molotov" ) || Q_stristr( pszClass, "pipe_bomb" ) || Q_stristr( pszClass, "vomitjar" ) || Q_stristr( pszClass, "grenade" ) )
		return "GRENADE";
	return "SHORTRIFLE";
}

Activity CINSPlayerAnimState::LookupINS2Activity( const char *pszBase, const char *pszTable ) const
{
	if ( !pszBase || !pszBase[0] )
		return ACT_INVALID;

	CBasePlayer *pPlayer = const_cast<CINSPlayerAnimState *>( this )->GetBasePlayer();

	// Theater act_table names are lowercase ("shortrifle", "pistol"); INS2
	// activity registry names are uppercase ("ACT_STAND_IDLE_SHORTRIFLE").
	char szUpperTable[64];
	Q_strncpy( szUpperTable, ( pszTable && pszTable[0] ) ? pszTable : "SHORTRIFLE", sizeof( szUpperTable ) );
	Q_strupr( szUpperTable );

	char szName[128];
	Q_snprintf( szName, sizeof( szName ), "%s_%s", pszBase, szUpperTable );
	int idx = ActivityList_IndexForName( szName );
	if ( idx != ACT_INVALID )
	{
		if ( !pPlayer || pPlayer->SelectWeightedSequence( (Activity)idx ) != -1 )
			return (Activity)idx;
	}

	// Table lacked this specific base (e.g., GRENADE/KNIFE lack _IRON, SHOT/BOLT lack
	// full-mag RELOAD): try the bare activity name, then SHORTRIFLE fallback.
	idx = ActivityList_IndexForName( pszBase );
	if ( idx != ACT_INVALID )
	{
		if ( !pPlayer || pPlayer->SelectWeightedSequence( (Activity)idx ) != -1 )
			return (Activity)idx;
	}

	if ( Q_stricmp( szUpperTable, "SHORTRIFLE" ) != 0 )
	{
		Q_snprintf( szName, sizeof( szName ), "%s_SHORTRIFLE", pszBase );
		idx = ActivityList_IndexForName( szName );
		if ( idx != ACT_INVALID )
		{
			if ( !pPlayer || pPlayer->SelectWeightedSequence( (Activity)idx ) != -1 )
				return (Activity)idx;
		}
	}

	return ACT_INVALID;
}

bool CINSPlayerAnimState::HandleJumping( Activity &idealActivity )
{
	// C:0x1802efda0 / S:0x180362990
	if ( !IsINSControlled() )
		return BaseClass::HandleJumping( idealActivity );

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	const bool bAirborne = !( pPlayer->GetFlags() & FL_ONGROUND );

	if ( bAirborne )
	{
		if ( !m_bINSAirborne )
		{
			m_bINSAirborne = true;
			m_flINSJumpStartTime = gpGlobals->curtime;
			RestartMainSequence();
		}

		// C:0x1802eff19: ACT_JUMP_START (659) for first 0.2s while cycle <= 0.9, then ACT_AIRWALK (660)
		if ( ( gpGlobals->curtime - m_flINSJumpStartTime ) < 0.2f && pPlayer->GetCycle() <= 0.9f )
			idealActivity = ACT_JUMP;
		else
			idealActivity = ACT_MP_JUMP_FLOAT;
		return true;
	}

	if ( m_bINSAirborne )
	{
		m_bINSAirborne = false;
		RestartMainSequence();
		// C:0x1802efe28: ACT_GESTURE_JUMP_LAND (784) on GESTURE_SLOT_JUMP
		Activity landAct = LookupINS2Activity( "ACT_GESTURE_JUMP_LAND", GetActiveWeaponActTable() );
		if ( landAct != ACT_INVALID )
			RestartGesture( GESTURE_SLOT_JUMP, landAct, true, false );
	}

	return false;
}

bool CINSPlayerAnimState::HandleDucking( Activity &idealActivity )
{
	// C:0x1802efbf0 / C:0x1802f0260
	if ( !IsINSControlled() )
		return BaseClass::HandleDucking( idealActivity );

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	if ( m_bINSAirborne )
		return false;

#ifndef CLIENT_DLL
	// C:0x1802ee080 (CalcMainActivity): after jumping, the slide (C:0x1802F03F0) and stance
	// transition (C:0x1802F0520) selectors run before crouch / prone / locomotion. The server
	// picks the main sequence; the client calls this only for side effects.
	if ( HandleINSSlide( idealActivity ) || HandleINSStanceTransition( idealActivity ) )
		return true;
#endif

	const float flSpeed = GetOuterXYSpeed();
	const bool bProne = ( INS2_GetNetStance( pPlayer ) == STANCE_PRONE );
	if ( bProne )
	{
		// C:0x1802f0320: prone crawl (656) if moving > 0.5 u/s, else prone idle (654/657)
		idealActivity = ( flSpeed > 0.5f ) ? ACT_MP_SWIM : ACT_MP_CROUCH_DEPLOYED_IDLE;
		return true;
	}

	const bool bCrouched = ( ( pPlayer->GetFlags() & FL_DUCKING ) != 0 ) || pPlayer->m_Local.m_bDucked;
	if ( !bCrouched )
		return false;

	if ( flSpeed > 0.5f )
	{
		const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
		if ( IsWeaponIronsighted() || flSpeed <= ps.flSpeedCrouchWalk + 10.0f )
			idealActivity = ACT_MP_CROUCHWALK;
		else
			idealActivity = ACT_RUN_CROUCH;
	}
	else
	{
		idealActivity = ACT_CROUCHIDLE;
	}
	return true;
}

bool CINSPlayerAnimState::HandleINSSlide( Activity &idealActivity )
{
	// C:0x1802F03F0. The slide start (ACT_TRANS_SLIDE_START) has no sequence in the stock
	// animations_player_*.mdl, so the port goes straight to the slide idle there (inference:
	// the INS2 selector does not check the sequence).
	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	const CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer );
	const bool bSliding = pShared && pShared->IsSliding();
	const Activity actStart = (Activity)ActivityList_IndexForName( "ACT_TRANS_SLIDE_START" );
	const Activity actIdle = (Activity)ActivityList_IndexForName( "ACT_TRANS_SLIDE_IDLE" );
	const Activity actEnd = (Activity)ActivityList_IndexForName( "ACT_TRANS_SLIDE_END" );
	const float flCycle = pPlayer->GetCycle();
	if ( !bSliding )
	{
		if ( m_eCurrentMainSequenceActivity == actEnd )
		{
			if ( flCycle > 0.9f )
			{
				m_bINSSlideAnim = false;
				return false;
			}
		}
		else
		{
			if ( !m_bINSSlideAnim )
				return false;
			RestartMainSequence(); // C:0x1801B9B30
		}
		idealActivity = actEnd;
		m_iINSTransitionTarget = STANCE_CROUCH;
		return true;
	}
	const bool bHasStart = LookupINS2Activity( "ACT_TRANS_SLIDE_START", GetActiveWeaponActTable() ) != ACT_INVALID;
	if ( m_bINSSlideAnim )
	{
		if ( bHasStart && m_eCurrentMainSequenceActivity == actStart && flCycle <= 0.9f )
		{
			idealActivity = actStart;
			m_iINSTransitionTarget = STANCE_CROUCH;
			return true;
		}
		idealActivity = actIdle;
		return true;
	}
	idealActivity = bHasStart ? actStart : actIdle;
	RestartMainSequence(); // C:0x1801B9B30
	m_bINSSlideAnim = true;
	return true;
}

bool CINSPlayerAnimState::HandleINSStanceTransition( Activity &idealActivity )
{
	// C:0x1802F0520: from the last stance to the current one (player+11976 -> +11968/+11972)
	// play ACT_TRANS_<FROM>_<TO>, crouch <-> stand with the lean variants while leaning
	// (C:0x1802E6450 / C:0x1802E3C50). A new transition restarts the main sequence when the
	// weapon table has it; it lasts until cycle 0.9, and a stand <-> crouch one also ends once
	// moving (>= 0.5 u/s). Not ported: the 0.2 s guard on animstate+176 (a predicted player
	// time, writer unresolved) and the reload-gesture carry-over (C:0x1802F08D0 /
	// C:0x1802F1830).
	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	const int nStance = INS2_GetNetStance( pPlayer );
	if ( nStance != m_iINSCurrentStance )
	{
		m_iINSLastStance = m_iINSCurrentStance;
		m_iINSCurrentStance = nStance;
	}
	const bool bChanged = ( m_iINSTransitionTarget != nStance );
	m_iINSTransitionTarget = nStance;
	if ( !bChanged && !m_bINSStanceTransition )
		return false;

	const CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer );
	const int nLean = pShared ? pShared->GetLeanType() : LEAN_NONE;
	const bool bLean = ( nStance != STANCE_PRONE && nLean != LEAN_NONE );
	const char *pszAct = NULL;
	bool bProneInvolved = false;
	switch ( m_iINSLastStance )
	{
	case STANCE_STAND:
		if ( nStance == STANCE_CROUCH )
			pszAct = bLean ? ( nLean == LEAN_LEFT ? "ACT_TRANS_STAND_CROUCH_LEANLEFT" : "ACT_TRANS_STAND_CROUCH_LEANRIGHT" ) : "ACT_TRANS_STAND_CROUCH";
		else if ( nStance == STANCE_PRONE )
		{
			pszAct = "ACT_TRANS_STAND_PRONE";
			bProneInvolved = true;
		}
		break;
	case STANCE_CROUCH:
		if ( nStance == STANCE_PRONE )
		{
			pszAct = "ACT_TRANS_CROUCH_PRONE";
			bProneInvolved = true;
		}
		else if ( nStance == STANCE_STAND )
			pszAct = bLean ? ( nLean == LEAN_LEFT ? "ACT_TRANS_CROUCH_STAND_LEANLEFT" : "ACT_TRANS_CROUCH_STAND_LEANRIGHT" ) : "ACT_TRANS_CROUCH_STAND";
		break;
	case STANCE_PRONE:
		if ( nStance == STANCE_CROUCH )
			pszAct = "ACT_TRANS_PRONE_CROUCH";
		else if ( nStance == STANCE_STAND )
			pszAct = "ACT_TRANS_PRONE_STAND";
		bProneInvolved = true;
		break;
	default:
		break;
	}
	if ( !pszAct )
		return m_bINSStanceTransition;

	const Activity act = (Activity)ActivityList_IndexForName( pszAct );
	const bool bHasSequence = ( act != ACT_INVALID ) && LookupINS2Activity( pszAct, GetActiveWeaponActTable() ) != ACT_INVALID;
	idealActivity = act;
	if ( bChanged )
	{
		m_bINSStanceTransition = bHasSequence;
		if ( bHasSequence )
			RestartMainSequence();
	}
	else if ( !( pPlayer->GetCycle() <= 0.9f && ( bProneInvolved || GetOuterXYSpeed() < 0.5f ) && bHasSequence ) )
	{
		m_bINSStanceTransition = false;
	}
	return m_bINSStanceTransition;
}

bool CINSPlayerAnimState::HandleMoving( Activity &idealActivity )
{
	// C:0x1802f0260 / S:0x180362e50
	if ( !IsINSControlled() )
		return BaseClass::HandleMoving( idealActivity );

	const float flSpeed = GetOuterXYSpeed();
	if ( flSpeed <= 0.5f )
		return false;

	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	// C:0x1802f02c8: sprint threshold = run speed + 10.0f
	if ( !IsWeaponIronsighted() && flSpeed > ps.flSpeedRun + 10.0f )
	{
		idealActivity = ACT_MP_SPRINT;
	}
	else if ( IsWeaponIronsighted() || flSpeed <= ps.flSpeedWalk + 15.0f )
	{
		idealActivity = ACT_WALK;
	}
	else
	{
		idealActivity = ACT_RUN;
	}
	return true;
}

Activity CINSPlayerAnimState::TranslateActivity( Activity activity )
{
	// C:0x1802f0980 / S:0x180363600
	if ( !IsINSControlled() )
		return BaseClass::TranslateActivity( activity );

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	const char *pszTable = GetActiveWeaponActTable();
	const char *pszBase = GetINSActivityBase( activity );
	if ( !pszBase )
	{
		// If the activity is already a valid sequence on the INS2 model, keep it.
		if ( pPlayer && pPlayer->SelectWeightedSequence( activity ) != -1 )
			return activity;
		// Otherwise never return an L4D2 ACT_TERROR_* activity that resolves to
		// sequence 0 (ragdoll bind pose): fall back to INS2 standing/crouched idle.
		pszBase = ( ( pPlayer->GetFlags() & FL_DUCKING ) != 0 ) ? "ACT_CROUCH_IDLE" : "ACT_STAND_IDLE";
	}

	Activity insAct = LookupINS2Activity( pszBase, pszTable );
	if ( insAct != ACT_INVALID )
		return insAct;

	// Secondary fallback: non-iron stand idle for the weapon table
	insAct = LookupINS2Activity( "ACT_STAND_IDLE", pszTable );
	if ( insAct != ACT_INVALID )
		return insAct;

	return BaseClass::TranslateActivity( activity );
}

void CINSPlayerAnimState::RestartGesture( int iGestureSlot, Activity iGestureActivity, bool bAutoKill, bool bLooping )
{
	// L4D2 gestures the INS2 model has no sequence for (e.g. the survivor landing gesture of
	// TERROR_ANIMEVENT_LAND) are not played: TranslateActivity's idle fallback is meant for the
	// main sequence, and as a gesture it laid a full-body standing idle over every locomotion
	// and stance for the gesture's length. INS2 has no such gestures (its landing gesture is
	// played by HandleJumping, C:0x1802efe28).
	if ( IsINSControlled() && !GetINSActivityBase( iGestureActivity ) &&
		GetBasePlayer()->SelectWeightedSequence( iGestureActivity ) == -1 )
		return;
	BaseClass::RestartGesture( iGestureSlot, iGestureActivity, bAutoKill, bLooping );
}

const char *CINSPlayerAnimState::GetINSActivityBase( Activity activity )
{
	const bool bIron = IsWeaponIronsighted();
	const char *pszBase = NULL;
	switch ( activity )
	{
	case ACT_MP_STAND_IDLE:
	case ACT_IDLE:
		pszBase = bIron ? "ACT_STAND_IDLE_IRON" : "ACT_STAND_IDLE";
		break;
	case ACT_MP_CROUCH_IDLE:
	case ACT_CROUCHIDLE:
		pszBase = bIron ? "ACT_CROUCH_IDLE_IRON" : "ACT_CROUCH_IDLE";
		break;
	case ACT_MP_CROUCH_DEPLOYED_IDLE:
		pszBase = bIron ? "ACT_PRONE_IRON" : "ACT_PRONE_IDLE";
		break;
	case ACT_MP_SWIM:
		pszBase = "ACT_PRONE_CRAWL";
		break;
	case ACT_MP_SPRINT:
		pszBase = IsWeaponMelee() ? "ACT_SPRINT_MELEE" : "ACT_SPRINT";
		break;
	case ACT_MP_RUN:
	case ACT_RUN:
		{
			const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
			if ( !bIron && GetOuterXYSpeed() > ps.flSpeedRun + 10.0f )
				pszBase = IsWeaponMelee() ? "ACT_SPRINT_MELEE" : "ACT_SPRINT";
			else
				pszBase = "ACT_STAND_RUN";
		}
		break;
	case ACT_MP_WALK:
	case ACT_WALK:
		pszBase = "ACT_STAND_WALK";
		break;
	case ACT_MP_CROUCHWALK:
		pszBase = "ACT_CROUCH_WALK";
		break;
	case ACT_RUN_CROUCH:
		pszBase = "ACT_CROUCH_RUN";
		break;
	case ACT_MP_JUMP:
	case ACT_MP_JUMP_START:
	case ACT_JUMP:
		pszBase = "ACT_JUMP_START";
		break;
	case ACT_MP_JUMP_FLOAT:
		pszBase = "ACT_AIRWALK";
		break;
	case ACT_MP_ATTACK_STAND_PRIMARYFIRE:
		pszBase = bIron ? "ACT_GESTURE_STAND_AIMED_ATTACK" : "ACT_GESTURE_STAND_ATTACK";
		break;
	case ACT_MP_ATTACK_CROUCH_PRIMARYFIRE:
		pszBase = bIron ? "ACT_GESTURE_CROUCH_AIMED_ATTACK" : "ACT_GESTURE_CROUCH_ATTACK";
		break;
	case ACT_MP_RELOAD_STAND:
	case ACT_RELOAD:
		pszBase = "ACT_GESTURE_STAND_RELOAD";
		break;
	case ACT_MP_RELOAD_CROUCH:
		pszBase = "ACT_GESTURE_CROUCH_RELOAD";
		break;
	default:
		{
			// INS2 stance / slide transition activities (ACT_TRANS_*) take the weapon table
			// suffix like the other INS2 activities (ACT_TRANS_STAND_PRONE_PISTOL, ...).
			const char *pszName = ActivityList_NameForIndex( activity );
			if ( pszName && Q_strncmp( pszName, "ACT_TRANS_", 10 ) == 0 )
				pszBase = pszName;
		}
		break;
	}
	return pszBase;
}

void CINSPlayerAnimState::DoAnimationEvent( PlayerAnimEvent_t event, int nData )
{
	// C:0x1802ee950 / S:0x1803615c0
	if ( !IsINSControlled() )
	{
		BaseClass::DoAnimationEvent( event, nData );
		return;
	}

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	const char *pszTable = GetActiveWeaponActTable();
	const bool bCrouched = ( ( pPlayer->GetFlags() & FL_DUCKING ) != 0 );
	const bool bProne = ( INS2_GetNetStance( pPlayer ) == STANCE_PRONE );
	const bool bIron = IsWeaponIronsighted();

	switch ( event )
	{
	case PLAYERANIMEVENT_ATTACK_PRIMARY:
		{
			const char *pszBase = NULL;
			if ( IsWeaponMelee() )
				pszBase = bProne ? "ACT_GESTURE_PRONE_MELEE" : ( bCrouched ? "ACT_GESTURE_CROUCH_MELEE" : "ACT_GESTURE_STAND_MELEE" );
			else if ( Q_stricmp( pszTable, "GRENADE" ) == 0 )
				pszBase = bProne ? "ACT_GESTURE_PRONE_THROW_HIGH" : ( bCrouched ? "ACT_GESTURE_CROUCH_THROW_HIGH" : "ACT_GESTURE_STAND_THROW_HIGH" );
			else if ( bIron )
				pszBase = bProne ? "ACT_GESTURE_PRONE_AIMED_ATTACK" : ( bCrouched ? "ACT_GESTURE_CROUCH_AIMED_ATTACK" : "ACT_GESTURE_STAND_AIMED_ATTACK" );
			else
				pszBase = bProne ? "ACT_GESTURE_PRONE_ATTACK" : ( bCrouched ? "ACT_GESTURE_CROUCH_ATTACK" : "ACT_GESTURE_STAND_ATTACK" );

			Activity act = LookupINS2Activity( pszBase, pszTable );
			if ( act != ACT_INVALID )
				RestartGesture( GESTURE_SLOT_ATTACK_AND_RELOAD, act, true, false );
		}
		return;

	case PLAYERANIMEVENT_RELOAD:
		{
			const char *pszBase = bProne ? "ACT_GESTURE_PRONE_RELOAD" : ( bCrouched ? "ACT_GESTURE_CROUCH_RELOAD" : "ACT_GESTURE_STAND_RELOAD" );
			Activity act = LookupINS2Activity( pszBase, pszTable );
			if ( act == ACT_INVALID )
			{
				const char *pszStart = bProne ? "ACT_GESTURE_PRONE_RELOAD_START" : ( bCrouched ? "ACT_GESTURE_CROUCH_RELOAD_START" : "ACT_GESTURE_STAND_RELOAD_START" );
				act = LookupINS2Activity( pszStart, pszTable );
			}
			if ( act != ACT_INVALID )
				RestartGesture( GESTURE_SLOT_ATTACK_AND_RELOAD, act, true, false );
		}
		return;

	case PLAYERANIMEVENT_JUMP:
		m_bINSAirborne = true;
		m_flINSJumpStartTime = gpGlobals->curtime;
		RestartMainSequence();
		return;

	default:
		BaseClass::DoAnimationEvent( event, nData );
		return;
	}
}

double CINSPlayerAnimState::GetCurrentMaxGroundSpeed()
{
	if ( !IsINSControlled() )
		return BaseClass::GetCurrentMaxGroundSpeed();

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	const float flSpeed = GetOuterXYSpeed();

	if ( INS2_GetNetStance( pPlayer ) == STANCE_PRONE )
		return ps.flSpeedProne;
	if ( ( pPlayer->GetFlags() & FL_DUCKING ) != 0 )
		return ( flSpeed > ps.flSpeedCrouchWalk + 10.0f ) ? ps.flSpeedCrouchRun : ps.flSpeedCrouchWalk;
	if ( flSpeed > ps.flSpeedRun + 10.0f )
		return ps.flSpeedSprint;
	if ( flSpeed <= ps.flSpeedWalk + 15.0f )
		return ps.flSpeedWalk;
	return ps.flSpeedRun;
}

void CINSPlayerAnimState::ComputePoseParam_AimPitch( CStudioHdr *pStudioHdr )
{
	// S:0x18016bdb0: INS2 negates m_flEyePitch before writing body_pitch (MDL range [-45, +90]).
	if ( !IsINSControlled() )
	{
		BaseClass::ComputePoseParam_AimPitch( pStudioHdr );
		return;
	}

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	if ( m_PoseParameterData.m_iAimPitch >= 0 )
	{
		const float flAimPitch = clamp( -m_flEyePitch, -45.0f, 90.0f );
		pPlayer->SetPoseParameter( pStudioHdr, m_PoseParameterData.m_iAimPitch, flAimPitch );
		m_DebugAnimData.m_flAimPitch = flAimPitch;
	}
}

void CINSPlayerAnimState::ComputePoseParam_AimYaw( CStudioHdr *pStudioHdr )
{
	// C:0x1802ee330 / S:0x180361210:
	// - If moving (> 1 u/s), goal feet yaw tracks eye yaw immediately.
	// - If standing still, 45 deg deadzone before shifting goal feet yaw.
	// - Smoothly converge m_flCurrentFeetYaw toward m_flGoalFeetYaw.
	// - Negates (m_flEyeYaw - m_flCurrentFeetYaw) when setting body_yaw (MDL range [-80, +80]).
	if ( !IsINSControlled() )
	{
		BaseClass::ComputePoseParam_AimYaw( pStudioHdr );
		return;
	}

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	const float flSpeed = GetOuterXYSpeed();

	if ( !m_bCurrentFeetYawInitialized )
	{
		m_flGoalFeetYaw = m_flEyeYaw;
		m_flCurrentFeetYaw = m_flEyeYaw;
		m_bCurrentFeetYawInitialized = true;
		m_flLastAimTurnTime = gpGlobals->curtime;
	}
	else if ( flSpeed > 1.0f )
	{
		m_flGoalFeetYaw = m_flEyeYaw;
	}
	else
	{
		const float flYawDelta = AngleNormalize( m_flGoalFeetYaw - m_flEyeYaw );
		if ( fabs( flYawDelta ) > 45.0f )
		{
			const float flStep = ( flYawDelta > 0.0f ) ? -45.0f : 45.0f;
			m_flGoalFeetYaw = AngleNormalize( m_flGoalFeetYaw + flStep );
		}
	}

	m_flGoalFeetYaw = AngleNormalize( m_flGoalFeetYaw );
	if ( m_flCurrentFeetYaw != m_flGoalFeetYaw )
	{
		const float flTurnRate = MAX( mp_feetyawrate.GetFloat(), 180.0f );
		m_flCurrentFeetYaw = ApproachAngle( m_flGoalFeetYaw, m_flCurrentFeetYaw, flTurnRate * gpGlobals->frametime );
		m_flCurrentFeetYaw = AngleNormalize( m_flCurrentFeetYaw );
		m_flLastAimTurnTime = gpGlobals->curtime;
	}

	m_angRender.Init( 0.0f, m_flCurrentFeetYaw, 0.0f );

	const float flAimYaw = AngleNormalize( m_flEyeYaw - m_flCurrentFeetYaw );
	if ( m_PoseParameterData.m_iAimYaw >= 0 )
	{
		// S:0x1803613b0: xorps sign flip on aim yaw delta
		const float flPoseYaw = clamp( -flAimYaw, -80.0f, 80.0f );
		pPlayer->SetPoseParameter( pStudioHdr, m_PoseParameterData.m_iAimYaw, flPoseYaw );
		m_DebugAnimData.m_flAimYaw = flAimYaw;
	}
}

void CINSPlayerAnimState::ComputePoseParam_MoveYaw( CStudioHdr *pStudioHdr )
{
	// S:0x18016c010: move_x = cos(yaw)*scale, move_y = -sin(yaw)*scale (range [-1, 1])
	if ( !IsINSControlled() )
	{
		BaseClass::ComputePoseParam_MoveYaw( pStudioHdr );
		return;
	}

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	Vector vecVelocity;
	GetOuterAbsVelocity( vecVelocity );
	vecVelocity.z = 0.0f;
	const float flSpeed = vecVelocity.Length2D();

	float flMoveX = 0.0f;
	float flMoveY = 0.0f;
	const float flMaxSpeed = static_cast<float>( GetCurrentMaxGroundSpeed() );
	if ( flSpeed > 0.5f && flMaxSpeed > 0.0f )
	{
		QAngle angMove;
		VectorAngles( vecVelocity, angMove );
		const float flYaw = AngleNormalize( m_flCurrentFeetYaw - angMove.y );
		const float flScale = clamp( flSpeed / flMaxSpeed, 0.01f, 1.0f );
		const float flRad = DEG2RAD( flYaw );
		flMoveX = cosf( flRad ) * flScale;
		flMoveY = -sinf( flRad ) * flScale;
	}

	if ( m_PoseParameterData.m_iMoveX >= 0 )
		pPlayer->SetPoseParameter( pStudioHdr, m_PoseParameterData.m_iMoveX, flMoveX );
	if ( m_PoseParameterData.m_iMoveY >= 0 )
		pPlayer->SetPoseParameter( pStudioHdr, m_PoseParameterData.m_iMoveY, flMoveY );
	m_DebugAnimData.m_vecMoveYaw.Init( flMoveX, flMoveY );
	m_angRender.Init( 0.0f, m_flCurrentFeetYaw, 0.0f );
}

void CINSPlayerAnimState::ComputePoseParam_BodyHeight( CStudioHdr *pStudioHdr )
{
	// C:0x1802f0920 ("body_height") & C:0x1802ee500; MDL range is [45.0, 75.0] world units
	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	if ( !pPlayer || !pStudioHdr )
		return;

	if ( m_nINSBodyHeightPoseParam < 0 )
		m_nINSBodyHeightPoseParam = pPlayer->LookupPoseParameter( pStudioHdr, "body_height" );

	if ( m_nINSBodyHeightPoseParam >= 0 )
	{
		const float flEyeZ = pPlayer->GetViewOffset().z;
		const float flBodyHeight = clamp( flEyeZ > 1.0f ? flEyeZ : ( ( pPlayer->GetFlags() & FL_DUCKING ) ? 46.0f : 64.0f ), 45.0f, 75.0f );
		pPlayer->SetPoseParameter( pStudioHdr, m_nINSBodyHeightPoseParam, flBodyHeight );
	}
}

void CINSPlayerAnimState::EnsureValidClientSequence()
{
#ifdef CLIENT_DLL
	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	if ( !pPlayer || !pPlayer->IsAlive() )
		return;

	// Guard against sequence 0 (security_*.mdl 'ragdoll' bind pose) on remote players / bots
	// before the first server sequence update or after an unmapped L4D2 activity.
	const int nSeq = pPlayer->GetSequence();
	const Activity curAct = ( nSeq >= 0 ) ? pPlayer->GetSequenceActivity( nSeq ) : ACT_INVALID;
	if ( nSeq <= 0 || curAct == ACT_DIERAGDOLL || curAct == ACT_INVALID )
	{
		Activity ideal = ACT_IDLE;
		if ( !HandleJumping( ideal ) && !HandleDucking( ideal ) )
			HandleMoving( ideal );
		const Activity insAct = TranslateActivity( ideal );
		const int nDesired = SelectWeightedSequence( insAct );
		if ( nDesired > 0 )
		{
			pPlayer->SetSequence( nDesired );
			m_eCurrentMainSequenceActivity = insAct;
		}
	}
#endif
}

void CINSPlayerAnimState::Update( float eyeYaw, float eyePitch )
{
	// C:0x1802f0ae0 / S:0x180363750
	BaseClass::Update( eyeYaw, eyePitch );

	if ( !IsINSControlled() )
	{
#ifdef GAME_DLL
		static_cast<CTerrorPlayer *>( GetBasePlayer() )->m_nINSVictimActivity = -1;
#endif
		return;
	}

	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	CStudioHdr *pHdr = pPlayer ? pPlayer->GetModelPtr() : NULL;
	if ( !pHdr || !pHdr->IsValid() )
		return;

	EnsureValidClientSequence();
	ComputePoseParam_BodyHeight( pHdr );
	UpdateUntranslatedMainSequence();
}

void CINSPlayerAnimState::RestartMainSequence()
{
	BaseClass::RestartMainSequence();
	m_flUntranslatedStart = gpGlobals->curtime;
}

// The duration of the L4D2 survivor sequence for a terror activity (models/survivors/
// anim_gambler.mdl, precached by terror_model_precache.cpp under INSURGENCY2), or 0.
float CINSPlayerAnimState::GetL4D2SurvivorActivityDuration( Activity activity )
{
	static CUtlMap< int, float > s_Durations( DefLessFunc( int ) );
	const unsigned short iFound = s_Durations.Find( (int)activity );
	if ( iFound != s_Durations.InvalidIndex() )
		return s_Durations[iFound];
	const int nModel = modelinfo->GetModelIndex( "models/survivors/anim_gambler.mdl" );
	const model_t *pModel = nModel >= 0 ? modelinfo->GetModel( nModel ) : NULL;
	studiohdr_t *pStudio = pModel ? modelinfo->GetStudiomodel( pModel ) : NULL;
	if ( !pStudio )
		return 0.0f; // not cached until the model is available
	CStudioHdr hdr( pStudio, mdlcache );
	float flDuration = 0.0f;
	// Deterministic pick (the client retarget samples the same sequence, ins_victim_retarget.cpp).
	const int nSequence = ::SelectHeaviestSequence( &hdr, activity );
	if ( nSequence >= 0 )
	{
		float flPoseParameters[MAXSTUDIOPOSEPARAM] = {};
		flDuration = Studio_Duration( &hdr, nSequence, flPoseParameters );
	}
	s_Durations.Insert( (int)activity, flDuration );
	return flDuration;
}

void CINSPlayerAnimState::UpdateUntranslatedMainSequence()
{
	CTerrorPlayer *pPlayer = static_cast<CTerrorPlayer *>( GetBasePlayer() );
	const Activity activity = GetCurrentMainActivity();
	if ( activity != m_eUntranslatedActivity )
	{
		m_eUntranslatedActivity = activity;
		m_flUntranslatedStart = gpGlobals->curtime;
		const bool bTranslated = activity == ACT_INVALID || GetINSActivityBase( activity ) ||
			pPlayer->SelectWeightedSequence( activity ) != -1;
		m_flUntranslatedDuration = bTranslated ? 0.0f : GetL4D2SurvivorActivityDuration( activity );
		if ( m_flUntranslatedDuration <= 0.0f )
			pPlayer->SetPlaybackRate( 1.0f );
	}
#ifdef GAME_DLL
	// The client draws players from the networked main sequence and never runs the L4D2 victim
	// states, so the server names the activity for the client retarget (ins_victim_retarget.cpp).
	const int nOriginal = m_flUntranslatedDuration > 0.0f ? TerrorActivityToOriginal( activity ) : -1;
	pPlayer->m_nINSVictimActivity = ( nOriginal >= 0 && nOriginal < NUM_TERROR_ORIGINAL_ACTIVITIES ) ? nOriginal : -1;
	pPlayer->m_flINSVictimActivityStart = m_flUntranslatedStart;
#endif
	if ( m_flUntranslatedDuration <= 0.0f )
		return;
	pPlayer->SetPlaybackRate( 0.0f );
	pPlayer->SetCycle( MIN( ( gpGlobals->curtime - m_flUntranslatedStart ) / m_flUntranslatedDuration, 1.0f ) );
}

void CINSPlayerAnimState::FireEvent( const Vector &origin, const QAngle &angles, int event, const char *options )
{
#ifdef CLIENT_DLL
	// Route client-side model sound anim events (AE_CL_PLAYSOUND = 5004) through INS2Sound
	// when they reference a flattened INS2 operator-stack sound entry.
	if ( event == 5004 && options && options[0] && INS2Sound::HasOperatorMetadata( options ) )
	{
		INS2Sound::EmitEntitySound( GetBasePlayer(), options );
		return;
	}
#endif
	BaseClass::FireEvent( origin, angles, event, options );
}

CTerrorPlayerAnimState *CreateINS2PlayerAnimState( CTerrorPlayer *pPlayer )
{
	return new CINSPlayerAnimState( pPlayer );
}
