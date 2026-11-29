//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Shared helper for INS2 HUD elements & L4D2 HUD hide-hooks.
//          Returns true when the local player is an INS-controlled survivor
//          (alive, survivor team, not incapacitated/dominated/ledge-hanging).
//
//=============================================================================//
#ifndef INS_HUD_COMMON_H
#define INS_HUD_COMMON_H
#ifdef _WIN32
#pragma once
#endif

#include "l4d2/player/c_terrorplayer.h"
#include "ins2/ins_weapon_entity.h"

inline bool INS2_IsLocalPlayerINSControlled()
{
	C_TerrorPlayer *pPlayer = ToTerrorPlayer( C_BasePlayer::GetLocalPlayer() );
	if ( !pPlayer )
		return false;
	const int nTeam = pPlayer->GetTeamNumber();
	if ( nTeam != TEAM_SURVIVOR && nTeam != TEAM_L4D1_SURVIVOR )
		return false;
	if ( !pPlayer->IsAlive() )
		return false;
	if ( pPlayer->IsIncapacitated() || pPlayer->IsDominated() || pPlayer->IsHangingFromLedge() )
		return false;
	return true;
}

// INS2 weapon selection bucket: theater weapon_slot primary 0, secondary 1, melee 2,
// explosive 3 (C:0x18035be70 buckets), else the weapon info slot.
inline int INS2_GetWeaponSlotIndex( const C_WeaponINSBase *pWpn )
{
	if ( !pWpn )
		return 0;
	const INSWeaponDef_t *pDef = pWpn->GetINSInstance().pDef;
	if ( pDef && !pDef->weaponSlot.IsEmpty() )
	{
		if ( Q_stricmp( pDef->weaponSlot.Get(), "primary" ) == 0 )
			return 0;
		if ( Q_stricmp( pDef->weaponSlot.Get(), "secondary" ) == 0 )
			return 1;
		if ( Q_stricmp( pDef->weaponSlot.Get(), "melee" ) == 0 )
			return 2;
		if ( Q_stricmp( pDef->weaponSlot.Get(), "explosive" ) == 0 )
			return 3;
	}
	return clamp( pWpn->GetSlot(), 0, 3 );
}

#endif // INS_HUD_COMMON_H
