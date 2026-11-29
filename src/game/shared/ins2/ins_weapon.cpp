//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 theater-driven weapon instance implementation.
//          Values and formulas derived from INS2 theater + C:0x180317ae0 /
//          S:0x1803903b0 / S:0x1803941e0 / C:0x1802c29f0 / C:0x1802c1cd0.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_weapon.h"
#include "ammodef.h"
#include "filesystem.h"
#include "weapon_parse.h"
#include "gamerules.h"
#include "l4d2/weapons/terror_weapon_parse.h"
#include "l4d2/gamerules/terror_gamerules.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

void INSMagazineState_t::Init( int nMagCapacity, int nMagCount )
{
	const int nCap = MAX( nMagCapacity, 0 );
	nCurrentMagRounds = nCap;
	reserveMags.RemoveAll();
	for ( int i = 0; i < MAX( nMagCount - 1, 0 ); ++i )
		reserveMags.AddToTail( nCap );
}

bool INSMagazineState_t::ReloadBestMagazine( int nMagCapacity, bool bLoseRounds )
{
	if ( bInfiniteReserve )
	{
		// Deviation (user balance): a full magazine without using the reserve.
		nCurrentMagRounds = MAX( nMagCapacity, 0 );
		return true;
	}
	if ( reserveMags.Count() == 0 )
		return false;

	int bestIdx = 0;
	for ( int i = 1; i < reserveMags.Count(); ++i )
	{
		if ( reserveMags[i] > reserveMags[bestIdx] )
			bestIdx = i;
	}
	if ( reserveMags[bestIdx] <= 0 )
		return false;

	const int oldRounds = nCurrentMagRounds;
	nCurrentMagRounds = reserveMags[bestIdx];
	if ( !bLoseRounds && oldRounds > 0 )
		reserveMags[bestIdx] = oldRounds;
	else
		reserveMags.Remove( bestIdx );
	return true;
}

bool INSMagazineState_t::TakeReserveRound()
{
	if ( bInfiniteReserve )
		return true;
	for ( int i = 0; i < reserveMags.Count(); ++i )
	{
		if ( reserveMags[i] > 0 )
		{
			reserveMags[i] -= 1;
			if ( reserveMags[i] <= 0 )
				reserveMags.Remove( i );
			return true;
		}
	}
	return false;
}

int INSMagazineState_t::GetTotalReserveRounds() const
{
	int nTotal = 0;
	for ( int i = 0; i < reserveMags.Count(); ++i )
		nTotal += reserveMags[i];
	return nTotal;
}

bool INSWeaponInstance_t::Initialize( const char *pszWeaponName, bool bRollRandomAttachments )
{
	if ( !INSTheater()->IsLoaded() )
		INSTheater()->Load();

	pDef = INSTheater()->FindWeapon( pszWeaponName );
	if ( !pDef )
		return false;

	upgrades.RemoveAll();
	if ( bRollRandomAttachments )
		INSTheater()->RollRandomUpgradesForWeapon( pDef->name.Get(), upgrades );

	RefreshAmmoAndMagOverrides( 0, true );

	// Highest available firemode bit (6..0), matching C_INSWeaponBallistic::Deploy (C:0x1803904E0 / S:0x18039DF90)
	nFireMode = INS_FIREMODE_SEMI;
	for ( int m = INS_FIREMODE_COUNT - 1; m >= 0; --m )
	{
		if ( pDef->nFireModes & ( 1 << m ) )
		{
			nFireMode = m;
			break;
		}
	}
	return true;
}

void INSWeaponInstance_t::RefreshAmmoAndMagOverrides( int nExtraGearMags, bool bResetAmmo )
{
	if ( !pDef )
		return;

	const char *pszAmmo = pDef->ammoType.Get();
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( !upgrades[i]->ammoTypeOverride.IsEmpty() )
			pszAmmo = upgrades[i]->ammoTypeOverride.Get();
	}
	pAmmoDef = ( pszAmmo && pszAmmo[0] ) ? INSTheater()->FindAmmo( pszAmmo ) : NULL;

	if ( bResetAmmo )
	{
		const int nCap = GetEffectiveMagCapacity();
		int nCount = GetEffectiveDefaultMagCount( nExtraGearMags );
		int nLooseRounds = GetEffectiveDefaultMagCount( MAX( nExtraGearMags, 0 ) * MAX( nCap, 1 ) );
		magState.bChambered = false;
		magState.bInfiniteReserve = false;

		// Deviation (user balance, 2026-11-28): reserve ammo from the L4D2 reference weapon's
		// ammo type maximum (ammo_*_max): rounds for single-load weapons, whole magazines
		// (rounded up) otherwise, plus the gear's extra magazines. -2 (pistols) keeps the INS2
		// default and reloads without using it, except in realism mode; 0 means no reserve.
		const CTerrorWeaponInfo *pRef = GetL4D2Reference();
		const int nRefAmmo = pRef ? pRef->iAmmoType : -1;
		if ( nRefAmmo > 0 && nCap > 0 )
		{
			const int nMaxCarry = GetAmmoDef()->MaxCarry( nRefAmmo, NULL );
			if ( nMaxCarry == -2 )
			{
				const CTerrorGameRules *pRules = TerrorGameRules();
				magState.bInfiniteReserve = !( pRules && pRules->IsRealismMode() );
			}
			else if ( nMaxCarry >= 0 )
			{
				const int nGear = MAX( nExtraGearMags, 0 );
				nLooseRounds = nMaxCarry + nGear * nCap;
				nCount = 1 + ( nMaxCarry + nCap - 1 ) / nCap + nGear;
			}
		}

		if ( pDef->bSingleReload )
		{
			// Loose-round ammo (single-load weapons): S:0x18037CE00 gives the owner clip_default
			// rounds (+ gear extra x magazine size) and fills the clip separately through vfunc
			// +3152 (S:0x1803A8110), so the clip is not taken from the reserve. The reserve stays
			// capped by clip_max like the magazine count.
			magState.nCurrentMagRounds = MAX( nCap, 0 );
			magState.reserveMags.RemoveAll();
			if ( nLooseRounds > 0 )
				magState.reserveMags.AddToTail( nLooseRounds );
			// S:0x1803A8110 (clip fill): with "tacticalreload" one round is chambered first
			// (clip 1, S:0x18039CA20 moves it to the chamber on a closed bolt), then the clip
			// is set to its maximum.
			if ( pDef->bTacticalReload && pDef->bClosedBolt && nCap > 0 )
				magState.bChambered = true;
		}
		else if ( nCap <= 0 && pDef->nClipMaxRounds < 0 )
		{
			// "clip_max_rounds" -1 ("no clips", e.g. grenades): INS2 keeps clip_default as the
			// owner's ammo count for the primary ammo type (grenade PrimaryAttack S:0x180399930
			// requires sub_180089F40(owner, ammo type) > 0); the port keeps it as the count.
			magState.nCurrentMagRounds = nCount;
			magState.reserveMags.RemoveAll();
		}
		else
		{
			magState.Init( nCap, nCount );
		}
	}
}

const CTerrorWeaponInfo *INSWeaponInstance_t::GetL4D2Reference() const
{
	if ( !pDef || pDef->l4d2Reference.IsEmpty() )
		return NULL;
	WEAPON_FILE_INFO_HANDLE hInfo = LookupWeaponInfoSlot( pDef->l4d2Reference.Get() );
	if ( hInfo == GetInvalidWeaponInfoHandle() &&
		!ReadWeaponDataFromFileForSlot( filesystem, pDef->l4d2Reference.Get(), &hInfo, g_pGameRules ? g_pGameRules->GetEncryptionKey() : NULL ) )
		return NULL;
	return static_cast< const CTerrorWeaponInfo * >( GetFileWeaponInfoFromHandle( hInfo ) );
}

int INSWeaponInstance_t::GetEffectiveMagCapacity() const
{
	if ( !pDef )
		return 0;
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( upgrades[i]->nMagSizeOverride > 0 )
			return MIN( upgrades[i]->nMagSizeOverride, 256 );
	}
	if ( pDef->nClipMaxRounds > 0 )
		return pDef->nClipMaxRounds;
	return 0;
}

int INSWeaponInstance_t::GetEffectiveDefaultMagCount( int nExtraGearMags ) const
{
	if ( !pDef )
		return 0;
	int nBase = pDef->nClipDefault;
	int nMax = pDef->nClipMax;
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( upgrades[i]->nMaxCarryOverride > 0 )
			nMax = upgrades[i]->nMaxCarryOverride;
	}
	// Default security chest rig extra_ammo when nExtraGearMags == 0:
	// theater sec_chest_rig grants primary=2, secondary=2, explosive=0.
	int nTotal = nBase + MAX( nExtraGearMags, 0 );
	if ( nMax > 0 )
		nTotal = MIN( nTotal, nMax );
	return MAX( nTotal, 0 );
}

const INSAmmoDef_t *INSWeaponInstance_t::GetEffectiveAmmoDef() const
{
	if ( pAmmoDef )
		return pAmmoDef;
	if ( pDef && !pDef->ammoType.IsEmpty() )
		return INSTheater()->FindAmmo( pDef->ammoType.Get() );
	return NULL;
}

const INSExplosiveDef_t *INSWeaponInstance_t::GetEffectiveExplosiveDef() const
{
	if ( !pDef )
		return NULL;
	const char *pszExp = pDef->explosiveEntity.Get();
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( !upgrades[i]->explosiveOverride.IsEmpty() )
			pszExp = upgrades[i]->explosiveOverride.Get();
	}
	return ( pszExp && pszExp[0] ) ? INSTheater()->FindExplosive( pszExp ) : NULL;
}

static const INSWeaponUpgradeDef_t::OpticsFovOverride_t *FindWeaponOpticsOverride(
	const INSWeaponUpgradeDef_t *pUpg, const char *pszWeaponName )
{
	if ( !pUpg || !pszWeaponName )
		return NULL;
	for ( int i = 0; i < pUpg->weaponOpticsFovOverrides.Count(); ++i )
	{
		if ( Q_stricmp( pUpg->weaponOpticsFovOverrides[i].weaponName.Get(), pszWeaponName ) == 0 )
			return &pUpg->weaponOpticsFovOverrides[i];
	}
	return NULL;
}

float INSWeaponInstance_t::GetIronsightFOVDelta() const
{
	if ( !pDef )
		return 0.0f;

	// L4I2 §1 / M5: No PiP scope zoom; optics act as ironsights using optics_fov_override (S:0x1803941E0 / C:0x180397B20).
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( const INSWeaponUpgradeDef_t::OpticsFovOverride_t *pOv = FindWeaponOpticsOverride( upgrades[i], pDef->name.Get() ) )
		{
			if ( pOv->flFovPlrIronsight != 0.0f )
				return pOv->flFovPlrIronsight;
		}
		if ( upgrades[i]->flFovPlrIronsightOverride != 0.0f )
			return upgrades[i]->flFovPlrIronsightOverride;
		if ( upgrades[i]->flOpticsFovOverride != 0.0f )
			return upgrades[i]->flOpticsFovOverride;
	}
	return pDef->flFovPlrIronsight;
}

float INSWeaponInstance_t::GetFocusFOVDelta() const
{
	if ( !pDef )
		return 0.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( const INSWeaponUpgradeDef_t::OpticsFovOverride_t *pOv = FindWeaponOpticsOverride( upgrades[i], pDef->name.Get() ) )
		{
			if ( pOv->flFovPlrFocus != 0.0f )
				return pOv->flFovPlrFocus;
		}
		if ( upgrades[i]->flFovPlrFocusOverride != 0.0f )
			return upgrades[i]->flFovPlrFocusOverride;
	}
	return pDef->flFovPlrFocus;
}

float INSWeaponInstance_t::GetViewModelFOVDefault() const
{
	// C:0x180397B70 + C:0x1802C29F0 -> C:0x18026B960 (viewmodel_fov default 56, C:0x1800241E0)
	return ( pDef && pDef->flFovWpnDefault > 0.0f ) ? pDef->flFovWpnDefault : 56.0f;
}

float INSWeaponInstance_t::GetViewModelFOVIronsight() const
{
	// C:0x180397D00
	if ( !pDef )
		return 56.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( const INSWeaponUpgradeDef_t::OpticsFovOverride_t *pOv = FindWeaponOpticsOverride( upgrades[i], pDef->name.Get() ) )
		{
			if ( pOv->flFovWpnIronsight > 0.0f )
				return pOv->flFovWpnIronsight;
		}
		if ( upgrades[i]->flFovWpnIronsightOverride > 0.0f )
			return upgrades[i]->flFovWpnIronsightOverride;
	}
	return ( pDef->flFovWpnIronsight > 0.0f ) ? pDef->flFovWpnIronsight : GetViewModelFOVDefault();
}

float INSWeaponInstance_t::GetViewModelFOVFocus() const
{
	// C:0x180397C30
	if ( !pDef )
		return 56.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( const INSWeaponUpgradeDef_t::OpticsFovOverride_t *pOv = FindWeaponOpticsOverride( upgrades[i], pDef->name.Get() ) )
		{
			if ( pOv->flFovWpnFocus > 0.0f )
				return pOv->flFovWpnFocus;
		}
		if ( upgrades[i]->flFovWpnFocusOverride > 0.0f )
			return upgrades[i]->flFovWpnFocusOverride;
	}
	return ( pDef->flFovWpnFocus > 0.0f ) ? pDef->flFovWpnFocus : GetViewModelFOVIronsight();
}

float INSWeaponInstance_t::GetCycleTime() const
{
	// S:0x1803903b0: if rounds_per_minute > FLT_EPSILON, fire_cycle = 60.0f / rpm.
	if ( !pDef || pDef->nRoundsPerMinute <= 0 )
		return 0.0f;
	return 60.0f / (float)pDef->nRoundsPerMinute;
}

void INSWeaponInstance_t::CycleFireMode()
{
	if ( !pDef )
		return;
	for ( int step = 1; step <= INS_FIREMODE_COUNT; ++step )
	{
		int next = ( nFireMode + step ) % INS_FIREMODE_COUNT;
		if ( pDef->nFireModes & ( 1 << next ) )
		{
			nFireMode = next;
			return;
		}
	}
}

float INSWeaponInstance_t::GetUpgradeRecoilLateralScale() const
{
	float fl = 1.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
		fl *= upgrades[i]->flRecoilLateralScale;
	return fl;
}

float INSWeaponInstance_t::GetUpgradeRecoilVerticalScale() const
{
	float fl = 1.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
		fl *= upgrades[i]->flRecoilVerticalScale;
	return fl;
}

float INSWeaponInstance_t::GetUpgradeRecoilRollScale() const
{
	float fl = 1.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
		fl *= upgrades[i]->flRecoilRollScale;
	return fl;
}

float INSWeaponInstance_t::GetUpgradeSpreadScale() const
{
	float fl = 1.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
		fl *= upgrades[i]->flSpreadScale;
	return fl;
}

float INSWeaponInstance_t::GetUpgradeSwayRadiusScale() const
{
	float fl = 1.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
		fl *= upgrades[i]->flSwayScale;
	return fl;
}

float INSWeaponInstance_t::GetUpgradeSwaySpeedScale() const
{
	float fl = 1.0f;
	for ( int i = 0; i < upgrades.Count(); ++i )
		fl *= upgrades[i]->flSwaySpeedScale;
	return fl;
}

bool INSWeaponInstance_t::HasSilencer() const
{
	for ( int i = 0; i < upgrades.Count(); ++i )
		if ( upgrades[i]->bSilencer ) return true;
	return false;
}

bool INSWeaponInstance_t::HasBipod() const
{
	for ( int i = 0; i < upgrades.Count(); ++i )
		if ( upgrades[i]->bBipod ) return true;
	return false;
}

bool INSWeaponInstance_t::HasFlashlight() const
{
	for ( int i = 0; i < upgrades.Count(); ++i )
		if ( upgrades[i]->bFlashlight ) return true;
	return false;
}

bool INSWeaponInstance_t::HasLaser() const
{
	for ( int i = 0; i < upgrades.Count(); ++i )
		if ( upgrades[i]->bLaser ) return true;
	return false;
}

bool INSWeaponInstance_t::HasUpgradeInSlot( const char *pszSlot ) const
{
	if ( !pszSlot || !pszSlot[0] )
		return false;
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( Q_stricmp( upgrades[i]->upgradeSlot.Get(), pszSlot ) == 0 )
			return true;
	}
	return false;
}

bool INSWeaponInstance_t::HasAbility( int nAbility ) const
{
	if ( nAbility < 0 || nAbility >= 32 )
		return false;
	const unsigned int nBit = 1u << nAbility;
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( upgrades[i]->nAbilities & nBit )
			return true;
	}
	return pDef && ( pDef->nAbilities & nBit ) != 0;
}

const char *INSWeaponInstance_t::GetAttachWeaponName() const
{
	for ( int i = 0; i < upgrades.Count(); ++i )
	{
		if ( !upgrades[i]->attachWeapon.IsEmpty() )
			return upgrades[i]->attachWeapon.Get();
	}
	return NULL;
}

#ifdef GAME_DLL
CON_COMMAND( ins_give_weapon, "Inspect/spawn an INS2 theater weapon with random valid attachments" )
{
	if ( args.ArgC() < 2 )
	{
		Msg( "Usage: ins_give_weapon <weapon_name>\n" );
		return;
	}
	char szName[128];
	if ( Q_strnicmp( args[1], "weapon_", 7 ) == 0 )
		Q_strncpy( szName, args[1], sizeof( szName ) );
	else
		Q_snprintf( szName, sizeof( szName ), "weapon_%s", args[1] );

	INSWeaponInstance_t inst;
	if ( !inst.Initialize( szName, true ) )
	{
		Warning( "[L4I2] Unknown theater weapon: %s\n", szName );
		return;
	}
	Msg( "[L4I2] Spawned %s (RPM=%d, cycle=%.4fs, clip=%d, mags=%d, adsFOV=%.1f, upgrades=%d)\n",
		inst.pDef->name.Get(), inst.pDef->nRoundsPerMinute, inst.GetCycleTime(),
		inst.magState.nCurrentMagRounds, inst.magState.GetReserveMagCount(),
		inst.GetIronsightFOVDelta(), inst.upgrades.Count() );
	for ( int i = 0; i < inst.upgrades.Count(); ++i )
	{
		Msg( "  + [%s] %s\n", inst.upgrades[i]->upgradeSlot.Get(), inst.upgrades[i]->name.Get() );
	}
}
#endif
