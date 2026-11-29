//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 theater-driven weapon instance data:
//          magazine pool (ammo_clip + gear extra_ammo), upgrade set,
//          optics FOV (optics_fov_override without PiP), firemodes, ammo lookup.
//
//=============================================================================//
#ifndef INS_WEAPON_H
#define INS_WEAPON_H
#ifdef _WIN32
#pragma once
#endif

#include "ins2/ins_theater.h"
#include "utlvector.h"
#include "utlstring.h"

// Exact firemode enum from S:0x1806CD220 (sub_1803B2600)
enum INSFireMode_t
{
	INS_FIREMODE_SEMI = 0,
	INS_FIREMODE_BURST = 1,
	INS_FIREMODE_FULLAUTO = 2,
	INS_FIREMODE_RAPID = 3,
	INS_FIREMODE_SLOW = 4,
	INS_FIREMODE_BOLT = 5,
	INS_FIREMODE_PUMP = 6,
	INS_FIREMODE_COUNT = 7,
};

struct INSMagazineState_t
{
	int nCurrentMagRounds = 0;
	// m_bChamberedRound (S:+0x4981, netprop at S:0x18039C439): a round sits in the chamber in
	// addition to nCurrentMagRounds (closed-bolt weapons, S:0x18039CA20).
	bool bChambered = false;
	CUtlVector<int> reserveMags;
	// Deviation (user balance): reloads take no rounds from the reserve (L4D2 pistols,
	// ammo_pistol_max -2, outside realism mode).
	bool bInfiniteReserve = false;

	void Init( int nMagCapacity, int nMagCount );
	bool ReloadBestMagazine( int nMagCapacity, bool bLoseRounds = false );
	// Removes one round from the reserve (S:0x1803AD740 with 1).
	bool TakeReserveRound();
	int GetReserveMagCount() const { return reserveMags.Count(); }
	int GetTotalReserveRounds() const;
};

class CTerrorWeaponInfo;

struct INSWeaponInstance_t
{
	const INSWeaponDef_t *pDef = NULL;
	const INSAmmoDef_t *pAmmoDef = NULL;
	CUtlVector<const INSWeaponUpgradeDef_t *> upgrades;
	INSMagazineState_t magState;
	int nFireMode = INS_FIREMODE_SEMI;

	bool Initialize( const char *pszWeaponName, bool bRollRandomAttachments = true );
	void RefreshAmmoAndMagOverrides( int nExtraGearMags = 0, bool bResetAmmo = false );
	int GetEffectiveMagCapacity() const;
	int GetEffectiveDefaultMagCount( int nExtraGearMags = 0 ) const;
	const INSAmmoDef_t *GetEffectiveAmmoDef() const;
	const INSExplosiveDef_t *GetEffectiveExplosiveDef() const;
	// Deviation (user balance): the L4D2 weapon script named by scripts/l4i2_weapon_balance.txt
	// for this weapon (damage, range falloff, pellets, ammo type), or NULL.
	const CTerrorWeaponInfo *GetL4D2Reference() const;

	// Optics / ADS FOV (no PiP; uses optics_fov_override -> fov_plr_ironsight / fov_wpn_ironsight)
	float GetIronsightFOVDelta() const;
	float GetFocusFOVDelta() const;
	float GetViewModelFOVDefault() const;
	float GetViewModelFOVIronsight() const;
	float GetViewModelFOVFocus() const;

	// Timing & modifiers derived from theater + upgrades
	float GetCycleTime() const;
	void CycleFireMode();
	float GetUpgradeRecoilLateralScale() const;
	float GetUpgradeRecoilVerticalScale() const;
	float GetUpgradeRecoilRollScale() const;
	float GetUpgradeSpreadScale() const;
	float GetUpgradeSwayRadiusScale() const;
	float GetUpgradeSwaySpeedScale() const;
	bool HasSilencer() const;
	bool HasBipod() const;
	bool HasFlashlight() const;
	bool HasLaser() const;
	bool HasUpgradeInSlot( const char *pszSlot ) const;
	// S:0x1803A87B0: the ability bit is set by an upgrade or by the weapon.
	bool HasAbility( int nAbility ) const;
	const char *GetAttachWeaponName() const;
};

#endif // INS_WEAPON_H
