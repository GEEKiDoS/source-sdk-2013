//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: L4D2 -> INS2 weapon/spawner mapping table, removed medical/upgrade
//          predicates, and default Security coop gear table per survivor slot
//          (L4I2_PORT_PLAN.md §4 'Spawn mapping' and §4 M3/M6).
//
//=============================================================================//
#ifndef INS_SPAWN_MAPPING_H
#define INS_SPAWN_MAPPING_H
#ifdef _WIN32
#pragma once
#endif

struct INSSpawnMappingResult_t
{
	const char *pszINSWeaponClass; // e.g. "weapon_mp5", or NULL if unmapped/removed
	const char *pszForcedUpgrade;  // e.g. "barrel_silencer_sec1" for smg_silenced, else NULL
	bool bMapped;                  // true if L4D2 item maps to an INS2 weapon
	bool bRemoved;                 // true if medical or L4D2 upgrade item removed in L4I2
};

// Map an L4D2 TerrorWeaponID (terror_weapon.h) to its INS2 weapon classname + optional forced upgrade.
// Returns true if the weapon ID is either mapped to an INS2 weapon or marked removed.
// Returns false for L4D2 items kept untouched (ammo piles, carryables like gascan/gnome/cola, infected claws).
// For melee/chainsaw, chooses between weapon_kabar and weapon_gurkha (deterministic when nDeterministicSeed >= 0).
bool INS2_MapL4D2WeaponID( int nL4D2WeaponID, INSSpawnMappingResult_t &outResult, int nDeterministicSeed = -1 );

// Map an L4D2 weapon/spawner classname, alias, or melee script name
// (e.g. "weapon_smg_silenced_spawn", "weapon_smg_silenced", "smg_silenced",
// "weapon_melee_spawn", "fireaxe", "weapon_first_aid_kit_spawn", "upgrade_spawn").
// Returns true if mapped or removed; false if kept untouched (carryables, ammo, prop_physics, unknown).
bool INS2_MapL4D2Classname( const char *pszL4D2Name, INSSpawnMappingResult_t &outResult, int nDeterministicSeed = -1 );

// Convenience predicates for L4D2 medical items and upgrade spawners removed under INSURGENCY2.
bool INS2_IsRemovedL4D2WeaponID( int nL4D2WeaponID );
bool INS2_IsRemovedL4D2Classname( const char *pszClassname );
// World weapon spawns removed under INSURGENCY2: the removed IDs plus melee and the chainsaw
// (Deviation, user request 2026-11-28: survivors get their melee at spawn, as the pistol).
bool INS2_IsRemovedL4D2WorldSpawnWeaponID( int nL4D2WeaponID );

// Lookup the INS2 theater world_model path for a mapped L4D2 weapon ID (for CWeaponSpawn display).
// Returns NULL if unmapped, removed, or the theater definition has no world_model.
const char *INS2_GetMappedWorldModelForWeaponID( int nL4D2WeaponID, int nDeterministicSeed = -1 );

// Default coop gear set per L4D2 survivor character slot (plan §4 M3; default_gear_test.theater):
// sec_* for Security survivors, the matching ins_* for Insurgent ones.
// Populates up to nMaxGear theater gear names (armor + rig/carrier) into ppszGearOut.
void INS2_GetDefaultGearForSurvivor( int nSurvivorCharacter, const char **ppszGearOut, int nMaxGear, int &nOutCount );

// Deviation (user request, 2026-11-28): each L4D2 survivor is a fixed INS2 soldier; each
// survivor set has three Security soldiers and one Insurgent, or the reverse.
bool INS2_IsInsurgentSurvivor( int nSurvivorCharacter );
const char *INS2_GetSurvivorPlayerModel( int nSurvivorCharacter );
// Theater player_templates team of the survivor ("security" / "insurgents").
const char *INS2_GetSurvivorTemplateTeam( int nSurvivorCharacter );

#endif // INS_SPAWN_MAPPING_H
