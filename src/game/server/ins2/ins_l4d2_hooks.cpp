//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Server-side L4D2 integration hooks for the M67 pipe-bomb lure and the
//          M18 smoke blocking infected vision (L4I2_PORT_PLAN.md §1 Throwables & §4 M6).
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_l4d2_hooks.h"
#include "l4d2/director/terror_director.h"
#include "l4d2/terror_shareddefs.h"
#include "NextBot/NextBotManager.h"
#include "tier1/KeyValues.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

struct INSArmedFragEntry_t
{
	EHANDLE hGrenade;
	float flLastLurePulse;
};

static CUtlVector< INSArmedFragEntry_t > s_ArmedFragGrenades;
static bool s_bFragLureDirty = false;

// Emit the same SeekAndDestroy NextBot sound stimulus that L4D2's PipeBomb.TimerBeep
// GameData dispatches (infected_behavior.cpp:360 SoundForcesAttack), so common
// infected actively chase the live M67 during its fuse.
static void INS2_PulseFragLureStimulus( CBaseEntity *pGrenade )
{
	if ( !pGrenade || pGrenade->IsMarkedForDeletion() )
		return;

	KeyValues *pKeys = new KeyValues( "GameData" );
	pKeys->SetString( "Reaction", "SeekAndDestroy" );
	TheNextBots().OnSound( pGrenade, pGrenade->GetAbsOrigin(), pKeys );
	pKeys->deleteThis();
}

static void INS2_PruneInvalidFrags()
{
	for ( int i = s_ArmedFragGrenades.Count() - 1; i >= 0; --i )
	{
		CBaseEntity *pEnt = s_ArmedFragGrenades[i].hGrenade.Get();
		if ( !pEnt || pEnt->IsMarkedForDeletion() )
		{
			s_ArmedFragGrenades.FastRemove( i );
			s_bFragLureDirty = true;
		}
	}
}

void INS2_OnFragGrenadeArmed( CBaseEntity *pGrenade )
{
	if ( !pGrenade )
		return;

	INS2_PruneInvalidFrags();

	for ( int i = 0; i < s_ArmedFragGrenades.Count(); ++i )
	{
		if ( s_ArmedFragGrenades[i].hGrenade.Get() == pGrenade )
			return;
	}

	INSArmedFragEntry_t entry;
	entry.hGrenade = pGrenade;
	entry.flLastLurePulse = gpGlobals->curtime;
	s_ArmedFragGrenades.AddToTail( entry );
	s_bFragLureDirty = true;

	INS2_PulseFragLureStimulus( pGrenade );
	if ( TheDirector )
		TheDirector->UpdatePipeBombs();
}

void INS2_OnFragGrenadeRemoved( CBaseEntity *pGrenade )
{
	for ( int i = s_ArmedFragGrenades.Count() - 1; i >= 0; --i )
	{
		CBaseEntity *pEnt = s_ArmedFragGrenades[i].hGrenade.Get();
		if ( !pEnt || pEnt == pGrenade || pEnt->IsMarkedForDeletion() )
		{
			s_ArmedFragGrenades.FastRemove( i );
			s_bFragLureDirty = true;
		}
	}
	if ( TheDirector )
		TheDirector->UpdatePipeBombs();
}

bool INS2_ConsumeFragLureDirty()
{
	// Also detect if any tracked grenade was deleted without calling INS2_OnFragGrenadeRemoved.
	INS2_PruneInvalidFrags();
	const bool bDirty = s_bFragLureDirty;
	s_bFragLureDirty = false;
	return bDirty;
}

void INS2_AppendArmedFragGrenades( CUtlVector< EHANDLE > &outPipeBombs )
{
	for ( int i = s_ArmedFragGrenades.Count() - 1; i >= 0; --i )
	{
		CBaseEntity *pEnt = s_ArmedFragGrenades[i].hGrenade.Get();
		if ( !pEnt || pEnt->IsMarkedForDeletion() )
		{
			s_ArmedFragGrenades.FastRemove( i );
			continue;
		}

		bool bAlreadyPresent = false;
		for ( int j = 0; j < outPipeBombs.Count(); ++j )
		{
			if ( outPipeBombs[j].Get() == pEnt )
			{
				bAlreadyPresent = true;
				break;
			}
		}
		if ( !bAlreadyPresent )
			outPipeBombs.AddToTail( EHANDLE( pEnt ) );

		// Re-pulse the infected lure stimulus during the fuse so newly alerted/spawned
		// infected also divert to the armed M67.
		if ( gpGlobals->curtime - s_ArmedFragGrenades[i].flLastLurePulse >= 0.5f )
		{
			s_ArmedFragGrenades[i].flLastLurePulse = gpGlobals->curtime;
			INS2_PulseFragLureStimulus( pEnt );
		}
	}
}

// Deviation (user decision, 2026-11-28): M18 smoke hides survivors from infected instead of
// the bile attraction. The rule is INS2's bot smoke check (CINSBotVision::IsLineOfSightClear-
// ToEntity S:0x180305BE0 -> S:0x18025AD50): beyond 64 units, a sight line crossing a smoke
// volume is blocked. INS2's server smoke volumes (S:0x18082E6C0, 64-byte box entries) have no
// resolved writer, so the volume is a sphere around the grenade with the main cloud's spawn
// radius (ins_smokegrenade.pcf smokegrenade_a, Position Within Sphere distance_max 250).
struct INSSmokeCloud_t
{
	EHANDLE hFollow;
	bool bFollow;
	Vector vecOrigin;
	float flEndTime;
};
static CUtlVector< INSSmokeCloud_t > s_SmokeClouds;
static const float INS2_SMOKE_RADIUS = 250.0f;
static const float INS2_SMOKE_MIN_SIGHT_RANGE = 64.0f; // S:0x180305BE0

void INS2_OnSmokeGrenadeDetonated( CBaseEntity *pFollow, const Vector &vecOrigin, float flDuration )
{
	INSSmokeCloud_t &cloud = s_SmokeClouds[s_SmokeClouds.AddToTail()];
	cloud.hFollow = pFollow;
	cloud.bFollow = ( pFollow != NULL );
	cloud.vecOrigin = vecOrigin;
	cloud.flEndTime = gpGlobals->curtime + flDuration;
}

bool INS2_IsVisionBlockedBySmoke( CBaseEntity *pLooker, const Vector &vecFrom, CBaseEntity *pSubject )
{
	if ( s_SmokeClouds.Count() == 0 || !pLooker || !pSubject )
		return false;
	if ( pLooker->GetTeamNumber() != TEAM_INFECTED || !pSubject->IsPlayer() ||
		( pSubject->GetTeamNumber() != TEAM_SURVIVOR && pSubject->GetTeamNumber() != TEAM_L4D1_SURVIVOR ) )
		return false;
	const Vector vecTo = pSubject->WorldSpaceCenter();
	const Vector vecDelta = vecTo - vecFrom;
	if ( vecDelta.LengthSqr() <= INS2_SMOKE_MIN_SIGHT_RANGE * INS2_SMOKE_MIN_SIGHT_RANGE )
		return false;
	for ( int i = s_SmokeClouds.Count() - 1; i >= 0; --i )
	{
		CBaseEntity *pFollow = s_SmokeClouds[i].hFollow.Get();
		if ( ( s_SmokeClouds[i].bFollow && !pFollow ) || gpGlobals->curtime >= s_SmokeClouds[i].flEndTime )
		{
			s_SmokeClouds.FastRemove( i );
			continue;
		}
		// Segment vs sphere: closest point of the sight line to the cloud centre.
		const Vector vecCenter = pFollow ? pFollow->GetAbsOrigin() : s_SmokeClouds[i].vecOrigin;
		const float flLenSqr = vecDelta.LengthSqr();
		const float t = clamp( DotProduct( vecCenter - vecFrom, vecDelta ) / flLenSqr, 0.0f, 1.0f );
		if ( ( vecFrom + vecDelta * t - vecCenter ).LengthSqr() <= INS2_SMOKE_RADIUS * INS2_SMOKE_RADIUS )
			return true;
	}
	return false;
}
