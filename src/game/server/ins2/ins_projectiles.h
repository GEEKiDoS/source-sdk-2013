//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Server-side INS2 projectiles:
//          - CINSFragGrenade  (grenade_m67, grenade_f1)  -> calls INS2_OnFragGrenadeArmed/Removed
//          - CINSSmokeGrenade (grenade_m18)              -> calls INS2_OnSmokeGrenadeDetonated
//          - CINSFlashGrenade (grenade_m84)
//          - CINSIncendiaryGrenade (grenade_anm14, grenade_molotov)
//          - CINSRemoteExplosive (grenade_c4, grenade_ied)
//          - CINSRocketMissile (rocket_rpg7, rocket_at4, grenade_m203_he, grenade_m203_smoke,
//                               grenade_gp25_he, grenade_gp25_smoke)
//          Ported from INS2 server.dll: CBaseDetonator (S:0x1802d2ac0),
//          CBaseGrenade (S:0x1802d3240 / S:0x1802d2dd0), CFragGrenade (S:0x1802cf510),
//          CSmokeGrenade (S:0x1802cf810 / S:0x1802cfba0), CFlashBangGrenade (S:0x1802ce480 / S:0x1802cf030),
//          CAOEGrenade (S:0x1802cd940 / S:0x1802cdc80), CBaseRocketMissile (S:0x1802d1460 / S:0x1802cff30 / S:0x1802d0ee0),
//          explosiveDefinition_t::Reset (S:0x180385810) / Parse (S:0x180385c00).
//=============================================================================//
#ifndef INS_PROJECTILES_H
#define INS_PROJECTILES_H
#ifdef _WIN32
#pragma once
#endif

#include "mathlib/vector.h"

class CBaseEntity;
class CBasePlayer;

CBaseEntity *INS2_CreateGrenadeProjectile(
	const char *pszExplosiveName,
	CBasePlayer *pOwner,
	const Vector &vecOrigin,
	const QAngle &angAngles,
	const Vector &vecVelocity,
	float flFuseTime );

CBaseEntity *INS2_CreateRocketProjectile(
	const char *pszExplosiveName,
	CBasePlayer *pOwner,
	const Vector &vecOrigin,
	const QAngle &angAngles );

#endif // INS_PROJECTILES_H
