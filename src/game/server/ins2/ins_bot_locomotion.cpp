//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 bot locomotion & button hold implementation.
//          Binary evidence:
//          - CINSNextBot input slots 558-571 (S:0x18069ee20: 0x1802f37b0..0x1802f4540)
//          - INextBotPlayerInput Walk slots 22-23 (S:0x1806a02d0: 0x1802f3920, 0x1802f45f0)
//          - CINSNextBot::Update timer evaluation (S:0x1802f6170)
//          - CINSNextBot::Spawn timer reset (S:0x1802f57b0)
//          - CINSBotLocomotion::GetMaxJumpHeight (S:0x1802fda60 -> 48.0f)
//          - CINSBotLocomotion::GetDeathDropHeight (S:0x1802fd880 -> 260.0f)
//          - CINSBotLocomotion::GetRunSpeed (S:0x1802fde90)
//          - M0 server.dll ConVar dump for bot_loco_* & ins_bot_path_update_interval
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_bot_locomotion.h"
#include "ins2/ins_input.h"
#include "ins2/ins_theater.h"
#include "ins2/ins_player_shared.h"
#include "l4d2/player/terrorplayer.h"
#include "l4d2/player/bots/survivor_bot.h"
#include "l4d2/player/bots/survivor_locomotion.h"
#include "usercmd.h"
#include "in_buttons.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

// §2.4 INS2 bot locomotion ConVars (verified from server.dll dynamic initializers S:0x180025fb0..S:0x1800276a0)
ConVar bot_loco_hurry_sprinthold_min( "bot_loco_hurry_sprinthold_min", "0.25", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Minimum time to hold the sprint when ShouldHurry returns true (S:0x180026020)", true, 0.01f, true, 2.0f );
ConVar bot_loco_hurry_sprinthold_max( "bot_loco_hurry_sprinthold_max", "1.0", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Maximum time to hold the sprint when ShouldHurry returns true (S:0x180025fb0)", true, 0.01f, true, 2.0f );
ConVar bot_loco_slowdown_walkhold_min( "bot_loco_slowdown_walkhold_min", "0.25", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Minimum time to hold the walk button when within slowdown distance (S:0x180026a30)", true, 0.01f, true, 2.0f );
ConVar bot_loco_slowdown_walkhold_max( "bot_loco_slowdown_walkhold_max", "1.0", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Maximum time to hold the walk button when within slowdown distance (S:0x1800269c0)", true, 0.01f, true, 2.0f );
ConVar bot_loco_pronehold_min( "bot_loco_pronehold_min", "3.0", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Minimum time to hold the prone button (S:0x180026170)", true, 0.01f, true, 20.0f );
ConVar bot_loco_pronehold_max( "bot_loco_pronehold_max", "8.0", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Maximum time to hold the prone button (S:0x180026100)", true, 0.01f, true, 20.0f );
ConVar bot_loco_path_minlookahead( "bot_loco_path_minlookahead", "120", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Minimum look-ahead distance for bot pathing (S:0x1800261e0)", true, 0.0f, true, 2000.0f );
ConVar ins_bot_path_update_interval( "ins_bot_path_update_interval", "0.05", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Time between each path update (tweaked for optimization) (S:0x1800276a0)" );

static INSBotInputHolds_t s_BotInputHolds[ MAX_PLAYERS + 1 ];

void INSBotInputHolds_t::Reset()
{
	m_nInputButtons = 0;
	m_sprintTimer.Invalidate();
	m_walkTimer.Invalidate();
	m_proneTimer.Invalidate();
	m_leanLeftTimer.Invalidate();
	m_leanRightTimer.Invalidate();
	m_firemodeTimer.Invalidate();
	m_ironsightTimer.Invalidate();
	m_special1Timer.Invalidate();
	m_pathUpdateTimer.Invalidate();
}

// Mirrors CINSNextBot::Update (S:0x1802f6170): evaluates all 8 INS2 button timers.
int INSBotInputHolds_t::CollectINSButtons()
{
	int nBits = m_nInputButtons;
	if ( !m_sprintTimer.IsElapsed() )    nBits |= IN_INS_SPRINT;
	if ( !m_walkTimer.IsElapsed() )      nBits |= IN_INS_WALK;
	if ( !m_proneTimer.IsElapsed() )     nBits |= IN_INS_PRONE;
	if ( !m_leanLeftTimer.IsElapsed() )  nBits |= IN_INS_LEANLEFT;
	if ( !m_leanRightTimer.IsElapsed() ) nBits |= IN_INS_LEANRIGHT;
	if ( !m_firemodeTimer.IsElapsed() )  nBits |= IN_INS_FIREMODE;
	if ( !m_ironsightTimer.IsElapsed() ) nBits |= IN_INS_SPECIAL2;
	if ( !m_special1Timer.IsElapsed() )  nBits |= IN_INS_SPECIAL1;
	m_nInputButtons = 0;
	return nBits;
}

void INSBotInputHolds_t::PressSprintButton( float flDuration )
{
	m_nInputButtons |= IN_INS_SPRINT;
	if ( flDuration > 0.0f )
		m_sprintTimer.Start( flDuration );
}

void INSBotInputHolds_t::ReleaseSprintButton()
{
	m_nInputButtons &= ~IN_INS_SPRINT;
	m_sprintTimer.Invalidate();
}

void INSBotInputHolds_t::PressWalkButton( float flDuration )
{
	m_nInputButtons |= IN_INS_WALK;
	if ( flDuration > 0.0f )
		m_walkTimer.Start( flDuration );
}

void INSBotInputHolds_t::ReleaseWalkButton()
{
	m_nInputButtons &= ~IN_INS_WALK;
	m_walkTimer.Invalidate();
}

void INSBotInputHolds_t::PressProneButton( float flDuration )
{
	m_nInputButtons |= IN_INS_PRONE;
	if ( flDuration > 0.0f )
		m_proneTimer.Start( flDuration );
}

void INSBotInputHolds_t::ReleaseProneButton()
{
	m_nInputButtons &= ~IN_INS_PRONE;
	m_proneTimer.Invalidate();
}

void INSBotInputHolds_t::PressLeanLeftButton( float flDuration )
{
	m_nInputButtons |= IN_INS_LEANLEFT;
	if ( flDuration > 0.0f )
		m_leanLeftTimer.Start( flDuration );
}

void INSBotInputHolds_t::ReleaseLeanLeftButton()
{
	m_nInputButtons &= ~IN_INS_LEANLEFT;
	m_leanLeftTimer.Invalidate();
}

void INSBotInputHolds_t::PressLeanRightButton( float flDuration )
{
	m_nInputButtons |= IN_INS_LEANRIGHT;
	if ( flDuration > 0.0f )
		m_leanRightTimer.Start( flDuration );
}

void INSBotInputHolds_t::ReleaseLeanRightButton()
{
	m_nInputButtons &= ~IN_INS_LEANRIGHT;
	m_leanRightTimer.Invalidate();
}

void INSBotInputHolds_t::PressFiremodeButton( float flDuration )
{
	m_nInputButtons |= IN_INS_FIREMODE;
	if ( flDuration > 0.0f )
		m_firemodeTimer.Start( flDuration );
}

void INSBotInputHolds_t::ReleaseFiremodeButton()
{
	m_nInputButtons &= ~IN_INS_FIREMODE;
	m_firemodeTimer.Invalidate();
}

void INSBotInputHolds_t::PressIronsightButton( float flDuration )
{
	m_nInputButtons |= IN_INS_SPECIAL2;
	if ( flDuration > 0.0f )
		m_ironsightTimer.Start( flDuration );
}

void INSBotInputHolds_t::ReleaseIronsightButton()
{
	m_nInputButtons &= ~IN_INS_SPECIAL2;
	m_ironsightTimer.Invalidate();
}

void INSBotInputHolds_t::PressSpecial1Button( float flDuration )
{
	m_nInputButtons |= IN_INS_SPECIAL1;
	if ( flDuration > 0.0f )
		m_special1Timer.Start( flDuration );
}

void INSBotInputHolds_t::ReleaseSpecial1Button()
{
	m_nInputButtons &= ~IN_INS_SPECIAL1;
	m_special1Timer.Invalidate();
}

INSBotInputHolds_t *INS2_GetBotInputHolds( CTerrorPlayer *pPlayer )
{
	if ( !pPlayer )
		return NULL;
	const int idx = pPlayer->entindex();
	if ( idx < 1 || idx > MAX_PLAYERS )
		return NULL;
	return &s_BotInputHolds[ idx ];
}

void INS2_ResetBotInputHolds( CTerrorPlayer *pPlayer )
{
	if ( INSBotInputHolds_t *pHolds = INS2_GetBotInputHolds( pPlayer ) )
		pHolds->Reset();
}

void INS2_UpdateSurvivorBotLocomotion( SurvivorLocomotion *pLoco, CTerrorPlayer *pPlayer )
{
	if ( !pLoco || !pPlayer || !pPlayer->IsAlive() )
		return;

	INSBotInputHolds_t *pHolds = INS2_GetBotInputHolds( pPlayer );
	if ( !pHolds )
		return;

	INextBot *pNextBot = pPlayer->MyNextBotPointer();
	SurvivorBot *pBot = pNextBot ? pNextBot->MySurvivorBotPointer() : NULL;
	if ( !pBot )
		return;

	// Drive INS2 sprint/walk/prone button holds from L4D2 SurvivorIntention decisions
	// (AI decisions stay L4D2; only locomotion button holds use INS2 §2.4 convars).
	const bool bShouldHurry = ( pBot->GetIntentionInterface()->ShouldHurry( pBot ) == ANSWER_YES ) || pBot->IsRushing();
	const int nPace = pBot->GetDesiredPace(); // 1 = walk, 2 = run

	if ( bShouldHurry && pLoco->IsOnGround() && !pLoco->IsUsingLadder() )
	{
		pHolds->ReleaseWalkButton();
		pHolds->ReleaseProneButton();
		if ( pHolds->m_sprintTimer.IsElapsed() )
		{
			const float flDur = RandomFloat( bot_loco_hurry_sprinthold_min.GetFloat(),
				bot_loco_hurry_sprinthold_max.GetFloat() );
			pHolds->PressSprintButton( flDur );
		}
	}
	else if ( nPace == 1 )
	{
		pHolds->ReleaseSprintButton();
		if ( pHolds->m_walkTimer.IsElapsed() )
		{
			const float flDur = RandomFloat( bot_loco_slowdown_walkhold_min.GetFloat(),
				bot_loco_slowdown_walkhold_max.GetFloat() );
			pHolds->PressWalkButton( flDur );
		}
	}
	else
	{
		pHolds->ReleaseSprintButton();
		pHolds->ReleaseWalkButton();
	}

	// Publish active bot INS2 buttons into the shared per-player button state so
	// GetPlayerMaxSpeed (terrorplayer_shared.cpp) and CINSGameMovement observe them.
	const int nInsBits = pHolds->CollectINSButtons();
	INS2_UpdatePlayerButtonState( pPlayer, nInsBits );
}

void INS2_ApplyBotButtonsToUserCmd( CTerrorPlayer *pPlayer, CUserCmd *pCmd )
{
	if ( !pPlayer || !pCmd )
		return;
	if ( INSBotInputHolds_t *pHolds = INS2_GetBotInputHolds( pPlayer ) )
	{
		const int nBits = pHolds->CollectINSButtons();
		pCmd->m_nINSButtons = nBits;
		if ( nBits & IN_INS_SPRINT )
			pCmd->buttons |= IN_INS_SPRINT_CMD_BIT;
	}
}

// Deviation (user request, 2026-11-28): L4I2 survivors have no shove (IN_ATTACK2 is the INS2
// ironsight), so an L4D2 SurvivorBot shove (PressAltFireButton: shove when aimed, liberate a
// pinned friend, clear the path) becomes the INS2 quick melee (+melee). Called from the guarded
// NextBotPlayer::PhysicsSimulate before ProcessUsercmds; infected bots keep IN_ATTACK2.
void INS2_ApplyBotShoveToUserCmd( CBasePlayer *pPlayer, CUserCmd *pCmd )
{
	if ( !pPlayer || !pCmd || !( pCmd->buttons & IN_ATTACK2 ) ||
		( pPlayer->GetTeamNumber() != TEAM_SURVIVOR && pPlayer->GetTeamNumber() != TEAM_L4D1_SURVIVOR ) )
		return;
	pCmd->buttons &= ~IN_ATTACK2;
	pCmd->m_nINSButtons |= IN_INS_QUICKMELEE;
}

// S:0x1802fda60: CINSBotLocomotion::GetMaxJumpHeight returns 48.0f
float INS2_GetBotMaxJumpHeight()
{
	return 48.0f;
}

// S:0x1802fd880: CINSBotLocomotion::GetDeathDropHeight returns 260.0f
float INS2_GetBotDeathDropHeight()
{
	return 260.0f;
}

// S:0x1802fde90: CINSBotLocomotion::GetRunSpeed -> theater flSpeedRun (170 u/s)
float INS2_GetBotRunSpeed()
{
	return INSTheater()->GetPlayerSettings().flSpeedRun;
}

float INS2_GetBotWalkSpeed()
{
	return INSTheater()->GetPlayerSettings().flSpeedWalk;
}

float INS2_GetBotSprintSpeed()
{
	return INSTheater()->GetPlayerSettings().flSpeedSprint;
}
