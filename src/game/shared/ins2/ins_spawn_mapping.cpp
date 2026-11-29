//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: L4D2 -> INS2 spawn mapping implementation.
//          All INS2 weapon names verified in default_weapon.theater,
//          barrel_silencer_sec1 verified in default_weapon_upgrades.theater,
//          Security gear names verified in default_gear_test.theater.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_spawn_mapping.h"
#include "ins2/ins_theater.h"
#include "l4d2/weapons/terror_weapon.h"
#include "l4d2/terror_shareddefs.h"
#include "tier1/strtools.h"
#include "vstdlib/random.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

static const char *INS2_PickMeleeWeapon( int nDeterministicSeed )
{
	const bool bGurkha = ( nDeterministicSeed >= 0 )
		? ( ( nDeterministicSeed & 1 ) != 0 )
		: ( RandomInt( 0, 1 ) != 0 );
	return bGurkha ? "weapon_gurkha" : "weapon_kabar";
}

bool INS2_IsRemovedL4D2WeaponID( int nL4D2WeaponID )
{
	switch ( nL4D2WeaponID )
	{
	// Medical consumables removed per plan §1 Consumables & §4 M6
	case TERROR_WEAPON_FIRST_AID_KIT:
	case TERROR_WEAPON_PAIN_PILLS:
	case TERROR_WEAPON_ADRENALINE:
	case TERROR_WEAPON_DEFIBRILLATOR:
	// L4D2 weapon upgrades replaced by INS2 theater attachments; the upgrade items
	// (TERROR_WEAPON_UPGRADE_ITEM) are removed by classname, except the laser sight.
	case TERROR_WEAPON_UPGRADEPACK_INCENDIARY:
	case TERROR_WEAPON_UPGRADEPACK_EXPLOSIVE:
		return true;
	default:
		return false;
	}
}

bool INS2_IsRemovedL4D2WorldSpawnWeaponID( int nL4D2WeaponID )
{
	return nL4D2WeaponID == TERROR_WEAPON_MELEE || nL4D2WeaponID == TERROR_WEAPON_CHAINSAW ||
		INS2_IsRemovedL4D2WeaponID( nL4D2WeaponID );
}

bool INS2_MapL4D2WeaponID( int nL4D2WeaponID, INSSpawnMappingResult_t &outResult, int nDeterministicSeed )
{
	outResult.pszINSWeaponClass = NULL;
	outResult.pszForcedUpgrade = NULL;
	outResult.bMapped = false;
	outResult.bRemoved = false;

	if ( INS2_IsRemovedL4D2WeaponID( nL4D2WeaponID ) )
	{
		outResult.bRemoved = true;
		return true;
	}

	// Plan §4 'Spawn mapping' (all INS2 weapon names verified in default_weapon.theater;
	// barrel_silencer_sec1 verified in default_weapon_upgrades.theater allowing weapon_mp5).
	switch ( nL4D2WeaponID )
	{
	case TERROR_WEAPON_PISTOL:
		outResult.pszINSWeaponClass = "weapon_m9";
		break;
	case TERROR_WEAPON_PISTOL_MAGNUM:
		outResult.pszINSWeaponClass = "weapon_model10";
		break;

	case TERROR_WEAPON_SMG:
		outResult.pszINSWeaponClass = "weapon_ump45";
		break;
	case TERROR_WEAPON_SMG_SILENCED:
		outResult.pszINSWeaponClass = "weapon_mp5";
		outResult.pszForcedUpgrade = "barrel_silencer_sec1";
		break;
	case TERROR_WEAPON_SMG_MP5:
		outResult.pszINSWeaponClass = "weapon_mp5";
		break;

	case TERROR_WEAPON_PUMPSHOTGUN:
		outResult.pszINSWeaponClass = "weapon_toz";
		break;
	case TERROR_WEAPON_SHOTGUN_CHROME:
	case TERROR_WEAPON_AUTOSHOTGUN:
	case TERROR_WEAPON_SHOTGUN_SPAS:
		outResult.pszINSWeaponClass = "weapon_m590";
		break;

	case TERROR_WEAPON_RIFLE:
		outResult.pszINSWeaponClass = "weapon_m16a4";
		break;
	case TERROR_WEAPON_RIFLE_AK47:
		outResult.pszINSWeaponClass = "weapon_akm";
		break;
	case TERROR_WEAPON_RIFLE_DESERT:
		outResult.pszINSWeaponClass = "weapon_fal";
		break;
	case TERROR_WEAPON_RIFLE_SG552:
		outResult.pszINSWeaponClass = "weapon_galil";
		break;

	case TERROR_WEAPON_RIFLE_M60:
		outResult.pszINSWeaponClass = "weapon_m249";
		break;

	case TERROR_WEAPON_HUNTING_RIFLE:
		outResult.pszINSWeaponClass = "weapon_mini14";
		break;
	case TERROR_WEAPON_SNIPER_MILITARY:
		outResult.pszINSWeaponClass = "weapon_m14";
		break;
	case TERROR_WEAPON_SNIPER_SCOUT:
		outResult.pszINSWeaponClass = "weapon_mosin";
		break;
	case TERROR_WEAPON_SNIPER_AWP:
		outResult.pszINSWeaponClass = "weapon_m40a1";
		break;

	case TERROR_WEAPON_GRENADE_LAUNCHER:
		outResult.pszINSWeaponClass = "weapon_rpg7";
		break;

	case TERROR_WEAPON_MELEE:
	case TERROR_WEAPON_CHAINSAW:
		outResult.pszINSWeaponClass = INS2_PickMeleeWeapon( nDeterministicSeed );
		break;

	case TERROR_WEAPON_MOLOTOV:
		outResult.pszINSWeaponClass = "weapon_molotov";
		break;
	case TERROR_WEAPON_PIPE_BOMB:
		outResult.pszINSWeaponClass = "weapon_m67";
		break;
	case TERROR_WEAPON_VOMITJAR:
		outResult.pszINSWeaponClass = "weapon_m18";
		break;

	default:
		// Ammo piles, carryables (gascan/propane/oxygen/gnome/cola/fireworkcrate),
		// and infected weapons remain unmapped L4D2 entities.
		return false;
	}

	outResult.bMapped = true;
	return true;
}

bool INS2_MapL4D2Classname( const char *pszL4D2Name, INSSpawnMappingResult_t &outResult, int nDeterministicSeed )
{
	outResult.pszINSWeaponClass = NULL;
	outResult.pszForcedUpgrade = NULL;
	outResult.bMapped = false;
	outResult.bRemoved = false;

	if ( !pszL4D2Name || !pszL4D2Name[0] )
		return false;

	char szNorm[128];
	Q_strncpy( szNorm, pszL4D2Name, sizeof( szNorm ) );
	Q_strlower( szNorm );

	// L4D2 ammo upgrades removed in L4I2 (plan §4 M6). Deviation (user request, 2026-11-28): the
	// laser sight (upgrade_spawn, upgrade_laser_sight, trigger_upgrade_laser_sight) stays and
	// turns on the INS2 laser accessory.
	if ( Q_strcmp( szNorm, "upgrade_spawn" ) && Q_strcmp( szNorm, "upgrade_laser_sight" ) &&
		 !Q_strncmp( szNorm, "upgrade_", 8 ) )
	{
		outResult.bRemoved = true;
		return true;
	}

	// Normalize optional "weapon_" prefix and "_spawn" suffix to obtain L4D2 alias.
	const char *pszAlias = szNorm;
	if ( !Q_strncmp( pszAlias, "weapon_", 7 ) )
		pszAlias += 7;

	char szAlias[128];
	Q_strncpy( szAlias, pszAlias, sizeof( szAlias ) );
	size_t nLen = Q_strlen( szAlias );
	if ( nLen > 6 && !Q_strcmp( szAlias + nLen - 6, "_spawn" ) )
		szAlias[nLen - 6] = '\0';

	// Removed medical and upgradepack aliases.
	if ( !Q_strcmp( szAlias, "first_aid_kit" ) ||
		 !Q_strcmp( szAlias, "pain_pills" ) ||
		 !Q_strcmp( szAlias, "adrenaline" ) ||
		 !Q_strcmp( szAlias, "defibrillator" ) ||
		 !Q_strcmp( szAlias, "upgradepack_incendiary" ) ||
		 !Q_strcmp( szAlias, "upgradepack_explosive" ) )
	{
		outResult.bRemoved = true;
		return true;
	}

	// Exact alias -> TerrorWeaponID lookup (avoids AliasToWeaponID substring collisions
	// such as "smg_silenced" matching "smg").
	struct AliasToID_t
	{
		const char *pszAlias;
		int nWeaponID;
	};
	static const AliasToID_t s_AliasTable[] =
	{
		{ "pistol", TERROR_WEAPON_PISTOL },
		{ "pistol_magnum", TERROR_WEAPON_PISTOL_MAGNUM },
		{ "smg", TERROR_WEAPON_SMG },
		{ "smg_silenced", TERROR_WEAPON_SMG_SILENCED },
		{ "smg_mp5", TERROR_WEAPON_SMG_MP5 },
		{ "pumpshotgun", TERROR_WEAPON_PUMPSHOTGUN },
		{ "shotgun_chrome", TERROR_WEAPON_SHOTGUN_CHROME },
		{ "autoshotgun", TERROR_WEAPON_AUTOSHOTGUN },
		{ "shotgun_spas", TERROR_WEAPON_SHOTGUN_SPAS },
		{ "rifle", TERROR_WEAPON_RIFLE },
		{ "rifle_ak47", TERROR_WEAPON_RIFLE_AK47 },
		{ "rifle_desert", TERROR_WEAPON_RIFLE_DESERT },
		{ "rifle_sg552", TERROR_WEAPON_RIFLE_SG552 },
		{ "rifle_m60", TERROR_WEAPON_RIFLE_M60 },
		{ "hunting_rifle", TERROR_WEAPON_HUNTING_RIFLE },
		{ "sniper_military", TERROR_WEAPON_SNIPER_MILITARY },
		{ "sniper_scout", TERROR_WEAPON_SNIPER_SCOUT },
		{ "sniper_awp", TERROR_WEAPON_SNIPER_AWP },
		{ "grenade_launcher", TERROR_WEAPON_GRENADE_LAUNCHER },
		{ "chainsaw", TERROR_WEAPON_CHAINSAW },
		{ "molotov", TERROR_WEAPON_MOLOTOV },
		{ "pipe_bomb", TERROR_WEAPON_PIPE_BOMB },
		{ "hegrenade", TERROR_WEAPON_PIPE_BOMB },
		{ "vomitjar", TERROR_WEAPON_VOMITJAR },
		// Melee spawner + L4D2 melee script names
		{ "melee", TERROR_WEAPON_MELEE },
		{ "fireaxe", TERROR_WEAPON_MELEE },
		{ "crowbar", TERROR_WEAPON_MELEE },
		{ "katana", TERROR_WEAPON_MELEE },
		{ "machete", TERROR_WEAPON_MELEE },
		{ "baseball_bat", TERROR_WEAPON_MELEE },
		{ "cricket_bat", TERROR_WEAPON_MELEE },
		{ "frying_pan", TERROR_WEAPON_MELEE },
		{ "golfclub", TERROR_WEAPON_MELEE },
		{ "electric_guitar", TERROR_WEAPON_MELEE },
		{ "tonfa", TERROR_WEAPON_MELEE },
		{ "knife", TERROR_WEAPON_MELEE },
		{ "pitchfork", TERROR_WEAPON_MELEE },
		{ "shovel", TERROR_WEAPON_MELEE },
		{ "riotshield", TERROR_WEAPON_MELEE },
	};

	for ( int i = 0; i < ARRAYSIZE( s_AliasTable ); ++i )
	{
		if ( !Q_strcmp( szAlias, s_AliasTable[i].pszAlias ) )
			return INS2_MapL4D2WeaponID( s_AliasTable[i].nWeaponID, outResult, nDeterministicSeed );
	}

	return false;
}

bool INS2_IsRemovedL4D2Classname( const char *pszClassname )
{
	INSSpawnMappingResult_t result;
	return INS2_MapL4D2Classname( pszClassname, result ) && result.bRemoved;
}

const char *INS2_GetMappedWorldModelForWeaponID( int nL4D2WeaponID, int nDeterministicSeed )
{
	INSSpawnMappingResult_t result;
	if ( !INS2_MapL4D2WeaponID( nL4D2WeaponID, result, nDeterministicSeed ) || !result.bMapped || !result.pszINSWeaponClass )
		return NULL;

	CINSTheater *pTheater = INSTheater();
	if ( !pTheater->IsLoaded() )
		pTheater->Load();

	const INSWeaponDef_t *pDef = pTheater->FindWeapon( result.pszINSWeaponClass );
	if ( !pDef || pDef->worldModel.IsEmpty() )
		return NULL;

	return pDef->worldModel.Get();
}

bool INS2_IsInsurgentSurvivor( int nSurvivorCharacter )
{
	return nSurvivorCharacter == SurvivorCharacter_Mechanic || nSurvivorCharacter == SurvivorCharacter_NamVet ||
		nSurvivorCharacter == SurvivorCharacter_TeenGirl || nSurvivorCharacter == SurvivorCharacter_Biker;
}

const char *INS2_GetSurvivorPlayerModel( int nSurvivorCharacter )
{
	// Model weight class follows the survivor's armor (INS2_GetDefaultGearForSurvivor): light
	// armor -> *_light, chest rig only -> *_standard, heavy armor -> *_heavy.
	switch ( nSurvivorCharacter )
	{
	case SurvivorCharacter_Producer:	return "models/characters/security_standard.mdl";
	case SurvivorCharacter_Coach:		return "models/characters/security_heavy.mdl";
	case SurvivorCharacter_Mechanic:	return "models/characters/insurgent_light.mdl";
	case SurvivorCharacter_NamVet:		return "models/characters/insurgent_light.mdl";
	case SurvivorCharacter_TeenGirl:	return "models/characters/insurgent_standard.mdl";
	case SurvivorCharacter_Biker:		return "models/characters/insurgent_heavy.mdl";
	case SurvivorCharacter_Gambler:
	case SurvivorCharacter_Manager:
	default:							return "models/characters/security_light.mdl";
	}
}

const char *INS2_GetSurvivorTemplateTeam( int nSurvivorCharacter )
{
	return INS2_IsInsurgentSurvivor( nSurvivorCharacter ) ? "insurgents" : "security";
}

void INS2_GetDefaultGearForSurvivor( int nSurvivorCharacter, const char **ppszGearOut, int nMaxGear, int &nOutCount )
{
	nOutCount = 0;
	if ( !ppszGearOut || nMaxGear <= 0 )
		return;

	// Plan §4 M3 gear per survivor slot (verified against default_gear_test.theater):
	//   Nick / Bill (Gambler / NamVet):       light armor + chest carrier
	//   Rochelle / Zoey (Producer / TeenGirl): chest rig
	//   Coach / Francis (Coach / Biker):       heavy armor + chest carrier
	//   Ellis / Louis (Mechanic / Manager):    light armor + chest rig
	// sec_* for Security survivors, ins_* (same slots and kinds) for Insurgent ones.
	const bool bIns = INS2_IsInsurgentSurvivor( nSurvivorCharacter );
	const char *pszLightArmor = bIns ? "ins_light_armor" : "sec_light_armor";
	const char *pszHeavyArmor = bIns ? "ins_heavy_armor" : "sec_heavy_armor";
	const char *pszChestRig = bIns ? "ins_chest_rig" : "sec_chest_rig";
	const char *pszChestCarrier = bIns ? "ins_chest_carrier" : "sec_chest_carrier";
	const char *pszGear[2] = { NULL, NULL };
	int nCount = 0;
	switch ( nSurvivorCharacter )
	{
	case SurvivorCharacter_Gambler:
	case SurvivorCharacter_NamVet:
		pszGear[0] = pszLightArmor;
		pszGear[1] = pszChestCarrier;
		nCount = 2;
		break;
	case SurvivorCharacter_Producer:
	case SurvivorCharacter_TeenGirl:
		pszGear[0] = pszChestRig;
		nCount = 1;
		break;
	case SurvivorCharacter_Coach:
	case SurvivorCharacter_Biker:
		pszGear[0] = pszHeavyArmor;
		pszGear[1] = pszChestCarrier;
		nCount = 2;
		break;
	case SurvivorCharacter_Mechanic:
	case SurvivorCharacter_Manager:
	default:
		pszGear[0] = pszLightArmor;
		pszGear[1] = pszChestRig;
		nCount = 2;
		break;
	}

	for ( int i = 0; i < nCount && nOutCount < nMaxGear; ++i )
	{
		ppszGearOut[nOutCount++] = pszGear[i];
	}
}
