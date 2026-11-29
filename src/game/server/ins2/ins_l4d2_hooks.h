//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Server-side L4D2 integration hooks invoked by INS2 weapons/projectiles
//          (M67 pipe-bomb lure, M18 smoke blocking infected vision) and consumed by
//          CDirector / IVision.
//
//=============================================================================//
#ifndef INS_L4D2_HOOKS_H
#define INS_L4D2_HOOKS_H
#ifdef _WIN32
#pragma once
#endif

#include "mathlib/vector.h"
#include "utlvector.h"
#include "ehandle.h"

class CBaseEntity;

// Cross-slice contract hooks called by INS2 grenade projectiles (server).
void INS2_OnFragGrenadeArmed( CBaseEntity *pGrenade );
void INS2_OnFragGrenadeRemoved( CBaseEntity *pGrenade );
// The smoke cloud lasts flDuration seconds around pFollow (or at vecOrigin without one).
void INS2_OnSmokeGrenadeDetonated( CBaseEntity *pFollow, const Vector &vecOrigin, float flDuration );

// Internal Director helpers consumed by CDirector::UpdatePipeBombs (director_frame.cpp:634).
bool INS2_ConsumeFragLureDirty();
void INS2_AppendArmedFragGrenades( CUtlVector< EHANDLE > &outPipeBombs );

// IVision::IsAbleToSee (terror_vision_lifecycle.cpp): an infected looker does not see a
// survivor through or inside an M18 smoke cloud.
bool INS2_IsVisionBlockedBySmoke( CBaseEntity *pLooker, const Vector &vecFrom, CBaseEntity *pSubject );

#endif // INS_L4D2_HOOKS_H
