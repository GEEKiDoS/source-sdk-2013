//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 bot body helpers matching CINSBotBody (S:0x1806a1550).
//          Binary evidence:
//          - CINSBotBody::GetHeadAimTrackingInterval (S:0x1802f8380)
//          - CINSBotBody::GetMaxHeadAngularVelocity (S:0x1802f8710)
//          - CINSBotBody::IsPostureMobile (S:0x1802f8bf0, bitmask 1802 = 0x70A)
//          - CINSBotBody::GetHullWidth (S:0x1802f8700 -> 32.0f)
//          - M0 server.dll ConVar dump for bot_aim_* ConVars
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_bot_body.h"
#include "ins2/ins_player_shared.h"
#include "l4d2/player/terrorplayer.h"
#include "l4d2/content/terror_model_precache.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

// §2.4 INS2 bot aim ConVars (verified from server.dll dynamic initializers S:0x180024fe0..S:0x180025600)
ConVar bot_aim_aimtracking_base( "bot_aim_aimtracking_base", "0.45", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"How often we should sample our target's position and velocity to update our aim tracking, to allow realistic slop in tracking (S:0x180024fe0)", true, 0.1f, true, 2.0f );
ConVar bot_aim_aimtracking_frac_easy( "bot_aim_aimtracking_frac_easy", "1.25", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Frac applied to the head aim tracking interval if difficulty is easy (S:0x180025050)", true, 0.1f, true, 2.0f );
ConVar bot_aim_aimtracking_frac_hard( "bot_aim_aimtracking_frac_hard", "0.85", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Frac applied to the head aim tracking interval if difficulty is hard (S:0x1800250c0)", true, 0.1f, true, 2.0f );
ConVar bot_aim_aimtracking_frac_impossible( "bot_aim_aimtracking_frac_impossible", "0.75", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Frac applied to the head aim tracking interval if difficulty is impossible (S:0x180025130)", true, 0.1f, true, 2.0f );
ConVar bot_aim_aimtracking_frac_sprinting_target( "bot_aim_aimtracking_frac_sprinting_target", "0.50", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Frac applied to the head aim tracking interval if target is sprinting (S:0x1800251a0)", true, 0.1f, true, 2.0f );

ConVar bot_aim_angularvelocity_base( "bot_aim_angularvelocity_base", "920.0", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"How fast do the bots turn their heads ( deg/second ) (S:0x180025360)", true, 1.0f, true, 2000.0f );
ConVar bot_aim_angularvelocity_base_ooc( "bot_aim_angularvelocity_base_ooc", "800.0", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"How fast do the bots turn their heads WHEN OUT OF COMBAT( deg/second ) (S:0x1800253d0)", true, 1.0f, true, 2000.0f );
ConVar bot_aim_angularvelocity_frac_easy( "bot_aim_angularvelocity_frac_easy", "0.8", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Frac applied to the angular velocity if difficulty is easy (S:0x180025440)", true, 0.1f, true, 2.0f );
ConVar bot_aim_angularvelocity_frac_hard( "bot_aim_angularvelocity_frac_hard", "1.1", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Frac applied to the angular velocity if difficulty is hard (S:0x1800254b0)", true, 0.1f, true, 2.0f );
ConVar bot_aim_angularvelocity_frac_impossible( "bot_aim_angularvelocity_frac_impossible", "1.25", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Frac applied to the angular velocity if difficulty is impossible (S:0x180025520)", true, 0.1f, true, 2.0f );
ConVar bot_aim_angularvelocity_frac_sprinting_target( "bot_aim_angularvelocity_frac_sprinting_target", "1.5", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"Frac applied to the angular velocity if target is sprinting (S:0x180025590)", true, 0.1f, true, 2.0f );
ConVar bot_aim_angularvelocity_uber( "bot_aim_angularvelocity_uber", "1400.0", FCVAR_GAMEDLL | FCVAR_CHEAT,
	"How fast do the bots turn their heads ( deg/second ) (uberbot) (S:0x180025600)", true, 1.0f, true, 2000.0f );

// CINSBotBody::GetHeadAimTrackingInterval (S:0x1802f8380)
float INS2_GetBotHeadAimTrackingInterval( const CTerrorPlayer *pBot, bool bTargetSprinting )
{
	float flInterval = bot_aim_aimtracking_base.GetFloat();
	if ( !pBot )
		return flInterval;

	if ( bTargetSprinting )
		flInterval *= bot_aim_aimtracking_frac_sprinting_target.GetFloat();

	return flInterval;
}

// CINSBotBody::GetMaxHeadAngularVelocity (S:0x1802f8710)
float INS2_GetBotMaxHeadAngularVelocity( const CTerrorPlayer *pBot, bool bInCombat )
{
	if ( pBot )
	{
		const CINSPlayerShared *pShared = INS2_GetPlayerShared( const_cast< CTerrorPlayer * >( pBot ) );
		if ( pShared && pShared->IsSliding() )
			return 0.0f; // S:0x1802f8710: returns 0.0f while sliding (playerFlag 64)
	}

	return bInCombat ? bot_aim_angularvelocity_base.GetFloat() : bot_aim_angularvelocity_base_ooc.GetFloat();
}

// CINSBotBody::GetHullWidth (S:0x1802f8700 -> 32.0f)
float INS2_GetBotHullWidth()
{
	return 32.0f;
}

// CINSBotBody::IsPostureMobile (S:0x1802f8bf0): returns false if posture in 0..10 and bitmask 0x70A (1802) is set.
bool INS2_IsBotPostureMobile( int nPosture )
{
	if ( nPosture >= 0 && nPosture <= 10 )
	{
		if ( ( 0x70A & ( 1 << nPosture ) ) != 0 )
			return false;
	}
	return true;
}

// Ensures survivor bots wear the INS2 Security soldier model for their survivor slot
// (CINSPlayerAnimState is already instantiated in CTerrorPlayer::CTerrorPlayer() at terrorplayer.cpp:408).
void INS2_EnsureBotBodyPresentation( CTerrorPlayer *pBot )
{
	if ( !pBot || !pBot->IsAlive() )
		return;
	const int team = pBot->GetTeamNumber();
	if ( team != TEAM_SURVIVOR && team != TEAM_L4D1_SURVIVOR )
		return;

	const char *pszExpected = GetTerrorSurvivorModelForCharacter( static_cast< int >( pBot->GetSurvivorCharacter() ) );
	if ( pszExpected && pszExpected[0] )
	{
		const char *pszCurrent = STRING( pBot->GetModelName() );
		if ( !pszCurrent || Q_stricmp( pszCurrent, pszExpected ) != 0 )
			pBot->SetModel( pszExpected );
	}
}
