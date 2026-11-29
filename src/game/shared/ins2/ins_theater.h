//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 theater loader and typed section database.
//
//=============================================================================//
#ifndef INS_THEATER_H
#define INS_THEATER_H
#ifdef _WIN32
#pragma once
#endif

#include "utlvector.h"
#include "utlstring.h"
#include "utldict.h"
#include "mathlib/vector.h"

class KeyValues;

// "weapon_abilities" names (S:0x1806CB9D0, looked up by S:0x1803B2510); weapon (S:0x1803903B0,
// def+0x11C8) and upgrade (S:0x1803941E0, upgrade+0x37C) bit sets, tested by S:0x1803A87B0.
enum INSWeaponAbility_t
{
	INS_ABILITY_IRONSIGHT = 0,
	INS_ABILITY_BIPOD = 1,
	INS_ABILITY_FLASHLIGHT = 2,
	INS_ABILITY_LASERSIGHTS = 3,
	INS_ABILITY_FOREGRIP = 4,
	INS_ABILITY_SILENCER = 5,
	INS_ABILITY_SPEEDRELOAD = 6,
	INS_ABILITY_STRIPPERCLIP = 7,
	INS_ABILITY_BAYONET = 8,
};
unsigned int INS2_ParseWeaponAbilities( const char *pszAbilities );

struct INSTheaterCurvePoint_t
{
	float x;
	float y;
};

struct INSTheaterCurve_t
{
	CUtlVector<INSTheaterCurvePoint_t> points;

	void Clear() { points.RemoveAll(); }
	void Parse( KeyValues *pKV );
	float Evaluate( float x, float flDefault = 0.0f ) const;
};

struct INSPlayerSettings_t
{
	// weight
	float flFracJumpForce = 1.0f;
	float flMinWeight = 60.0f;
	float flMaxWeight = 640.0f;

	float flFracSideMove = 0.60f;
	float flFracBackMove = 0.65f;
	float flFracSideStep = 0.60f;
	float flFracSpeedWater = 0.72f;
	float flFracSpeedReload = 0.75f;
	float flFracSpeedSights = 0.60f;
	float flSpeedProne = 54.0f;
	float flSpeedCrouchWalk = 46.0f;
	float flSpeedCrouchRun = 108.0f;
	float flSpeedWalk = 80.0f;
	float flSpeedRun = 170.0f;
	float flSpeedSprint = 288.0f;
	INSTheaterCurve_t accelByWeight;
	INSTheaterCurve_t decelByWeight;
	INSTheaterCurve_t frictionByWeight;

	// turning
	float flFracTurnSprint = 0.85f;
	float flFracTurnLean = 0.95f;
	float flFracTurnCrawl = 0.50f;
	float flFracTurnProneLimit = 0.0f;
	float flProneYawLimitAmount = 80.0f;
	float flProneYawLimitApproach = 20.0f;

	// stamina
	INSTheaterCurve_t staminaMaxByWeight;
	float flStaminaRegain = 2.50f;
	float flStaminaRegainCrouched = 1.5f;
	float flStaminaRegainProne = 1.5f;
	float flStaminaSprintTake = 2.50f;
	float flStaminaJumpTake = 15.0f;
	float flStaminaDmgTake = 0.25f;
	float flLandViewpunchMinVel = 150.0f;
	float flLandViewpunchBasePitch = 0.75f;
	float flLandViewpunchJumpPitch = 0.05f;
	float flLandViewpunchLandPitch = 0.01f;
	float flLandViewpunchMaxAngle = 50.0f;
	float flLandViewpunchFreeaim = 1.0f;
	float flLandViewpunchViewkick = 1.0f;

	// focus
	INSTheaterCurve_t focusTimeStamina;
	INSTheaterCurve_t focusCooldownStamina;
	INSTheaterCurve_t focusEffectivenessStamina;

	// slide
	float flSlideMinSprintTime = 1.2f;
	float flSlidePostSprintGrace = 0.08f;
	INSTheaterCurve_t slideDistanceByWeight;
	INSTheaterCurve_t slideSpeedByWeight;

	// lean
	Vector vecLeanLeftOffsetStance = Vector( 14.0f, 11.0f, 8.0f );
	Vector vecLeanRightOffsetStance = Vector( 27.0f, 25.0f, 8.0f );
	Vector vecLeanLeftMovingOffsetStance = Vector( 8.0f, 5.0f, 4.0f );
	Vector vecLeanRightMovingOffsetStance = Vector( 12.0f, 8.0f, 6.0f );
	float flLeanRollOffsetStance = 10.0f;
	float flLeanDownOffsetStance = 11.0f;
	float flLeanDownOffsetStanceCrouch = 2.0f;
	// C:0x1802E4BD0 lean step (player+11728) and C:0x1803A4F30 viewmodel lean step (player+11760)
	INSTheaterCurve_t leanSpeedByWeight;
	INSTheaterCurve_t leanViewModelSpeedByWeight;

	// damage hitgroups (HITGROUP_GENERIC..HITGROUP_RIGHTLEG = 0..7)
	float flDamageHitgroups[8] = { 1.0f, 4.0f, 1.0f, 1.0f, 0.75f, 0.75f, 0.75f, 0.75f };

	// penetration (S:0x18038a680 / S:0x18038ad60)
	float flDefaultPenetrationPower = 10.0f;
	float flMaxPenetrationDistance = 300.0f;
	CUtlDict<float, int> bulletPenetrationPower; // CHAR_TEX_* -> penetration power

	void Reset()
	{
		flDefaultPenetrationPower = 10.0f;
		flMaxPenetrationDistance = 300.0f;
		bulletPenetrationPower.Purge();
	}
};

struct INSAmmoDef_t
{
	CUtlString name;
	CUtlString carry;
	int nCarry = -1;                  // S:0x1800735E0
	int nCarryMax = -1;               // S:0x1800735E0
	int nMagSize = 1;                 // S:0x1800735E0
	float flWeight = 0.0f;
	float flDamageHitgroups[8] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
	INSTheaterCurve_t damageCurve;
	INSTheaterCurve_t penetrationCurve;
	float flSuppressionIncrement = 0.0f;
	float flSuppressionRadius = 0.0f;
	int nBulletCount = 1;
	int nDamageType = 2; // DMG_BULLET
	// C:0x18006B350: tracer_type (+8; table C:0x180740250 "whiz" 1, "whiz_with_line" 2, other 0),
	// tracer_frequency (+12), tracer_lowammo (+16).
	int nTracerType = 0;
	int nTracerFrequency = 0;
	int nTracerLowAmmo = 0;
	bool bUseMagazines = false;       // S:0x1800735E0 (flags = 0)
	// C:0x18006B350 brass: "brass_velocity_min"/"_max" (+228/+232, reset 120/280 in
	// C:0x18006BEE0), "brass_sound" (+224, BOUNCE_* table C:0x180615BB0, reset 0x20
	// BOUNCE_SHELL), "brass_model" (+240).
	float flBrassVelocityMin = 120.0f;
	float flBrassVelocityMax = 280.0f;
	int nBrassSound = 0x20;
	CUtlString brassModel;
	INSTheaterCurve_t penetrationDamageCurve;
};

struct INSGearDef_t
{
	CUtlString name;
	CUtlString printName;
	CUtlString gearSlot;
	CUtlString model;
	int nCost = 0;
	int nWeight = 0;
	int nExtraAmmoPrimary = 0;
	int nExtraAmmoSecondary = 0;
	int nExtraAmmoExplosive = 0;
	float flDamageHitgroups[8] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
	// C:0x18030F8E0: "viewmodel_hands_override" (gear+620), "override_models_on_special" (gear+1072)
	CUtlString viewmodelHandsOverride;
	bool bOverrideModelsOnSpecial = false;
};

// One viewmodel_attachments / world_attachments entry of an upgrade (S:0x1803941E0,
// C:0x18031B8F0). Entries carry a weapon mask (vm entry+464, wm entry+80): "weapons" sets
// bits, "excluded_weapons" starts from all bits and clears them (vm only); the per-weapon
// upgrade copy C:0x18031AC90 keeps an entry when the mask is empty or has the weapon's bit.
struct INSUpgradeAttachment_t
{
	CUtlString model;
	CUtlString gesture;   // vm entry+264 "Gesture"
	CUtlString actSuffix; // vm entry+344 "ActSuffix"
	// C:0x18031B8F0 / entry ctor C:0x18031A580: "Main" (entry+484, default 0) marks the entry
	// whose model is the slot's main viewmodel attachment; "ReticleScale" (entry+480, default
	// 1.0) scales the holographic reticle quad (C:0x1803A7750 → C_INSViewModel+5576).
	bool bMain = false;
	float flReticleScale = 1.0f;
	// "AnimIdle" / "AnimIronSights" (entry+104 / +184): sequences the attachment switches to when
	// the local player leaves / enters ironsights (C:0x1803A5B90); "skin" (entry+488);
	// "scales" { weapon scale } resolved per weapon into entry+492, default 1.0 (C:0x18031AC90).
	CUtlString animIdle;
	CUtlString animIronSights;
	int nSkin = 0;
	struct WeaponScale_t
	{
		CUtlString weaponName;
		float flScale;
	};
	CUtlVector<WeaponScale_t> scales;
	float GetScale( const char *pszWeapon ) const
	{
		for ( int i = 0; i < scales.Count(); ++i )
		{
			if ( Q_stricmp( scales[i].weaponName.Get(), pszWeapon ) == 0 )
				return scales[i].flScale;
		}
		return 1.0f;
	}
	CUtlVector<CUtlString> weapons;
	bool bExcludeWeapons = false;

	bool AppliesToWeapon( const char *pszWeapon ) const
	{
		bool bListed = false;
		for ( int i = 0; i < weapons.Count() && !bListed; ++i )
			bListed = Q_stricmp( weapons[i].Get(), pszWeapon ) == 0;
		if ( bExcludeWeapons )
			return !bListed;
		return weapons.Count() == 0 || bListed;
	}
};

struct INSWeaponUpgradeDef_t
{
	CUtlString name;
	CUtlString printName;
	CUtlString upgradeSlot;
	CUtlVector<INSUpgradeAttachment_t> vmAttachments;
	CUtlVector<INSUpgradeAttachment_t> wmAttachments;
	int nCost = 0;
	// S:0x1803941E0 "ads_in_speed"/"ads_out_speed" (upgrade+1000/+1004, ctor S:0x180393230 = 1.0):
	// the ironsight transition time is divided by the product over installed upgrades (S:0x1803ACD00).
	float flAdsInSpeed = 1.0f;
	float flAdsOutSpeed = 1.0f;
	int nWeight = 0;
	// S:0x1803941E0 "freeaim" { "freeaim_distance_frac" } (upgrade+896, ctor S:0x180393230 = 1.0).
	float flFreeaimDistanceFrac = 1.0f;
	// C:0x18031B8F0 "particle_attach" (upgrade+676): barrel-slot override of the viewmodel
	// muzzle attachment name (C:0x1803987B0).
	CUtlString particleAttach;
	// C:0x18031B8F0 "optics" block; defaults from the upgrade ctor C:0x18031A620
	// (+904 holographic 1, +905 eyepos 0, +920 paralax 24.0, +924 reticle size 0.6). Per-weapon
	// sub-blocks (map +928 keyed by weapon) default to the block values; the per-weapon upgrade
	// copy C:0x18031AC90 resolves them into +968/+972.
	bool bOpticHolographic = true;
	bool bOpticHolographicEyePos = false;
	CUtlString opticMaterial;
	float flOpticParalaxDistance = 24.0f;
	float flOpticReticleSize = 0.6f;
	struct OpticWeaponOverride_t
	{
		CUtlString weaponName;
		float flParalaxDistance = 24.0f;
		float flReticleSize = 0.6f;
	};
	CUtlVector<OpticWeaponOverride_t> opticWeaponOverrides;
	void GetOpticReticle( const char *pszWeapon, float &flParalax, float &flSize ) const
	{
		flParalax = flOpticParalaxDistance;
		flSize = flOpticReticleSize;
		for ( int i = 0; i < opticWeaponOverrides.Count(); ++i )
		{
			if ( Q_stricmp( opticWeaponOverrides[i].weaponName.Get(), pszWeapon ) == 0 )
			{
				flParalax = opticWeaponOverrides[i].flParalaxDistance;
				flSize = opticWeaponOverrides[i].flReticleSize;
				return;
			}
		}
	}
	float flOpticsFovOverride = 0.0f;
	float flFovPlrIronsightOverride = 0.0f;
	// optics_fov_override "fov_wpn_scope": the scope pass field of view, read as an int at
	// upgrade +780 by C:0x180397D60 (> 0 = the weapon has a scope, C:0x18039AC50).
	int nFovWpnScopeOverride = 0;
	float flRecoilScale = 1.0f;
	float flSpreadScale = 1.0f;
	float flSwayScale = 1.0f;
	float flRecoilLateralScale = 1.0f;
	float flRecoilVerticalScale = 1.0f;
	float flRecoilRollScale = 1.0f;
	float flSwaySpeedScale = 1.0f;
	float flFovWpnIronsightOverride = 0.0f;
	float flFovWpnFocusOverride = 0.0f;
	float flFovPlrFocusOverride = 0.0f;
	int nMagSizeOverride = -1;
	int nMaxCarryOverride = -1;
	CUtlString ammoTypeOverride;
	CUtlString explosiveOverride;
	CUtlString attachWeapon;
	CUtlString lockSlot;
	CUtlString teamAccess;
	// Per-weapon optics_fov_override (S:0x1803941E0): weapon_name -> (fov_plr_ironsight, fov_plr_focus, fov_wpn_ironsight, fov_wpn_focus)
	struct OpticsFovOverride_t
	{
		CUtlString weaponName;
		float flFovPlrIronsight = 0.0f;
		float flFovPlrFocus = 0.0f;
		float flFovWpnIronsight = 0.0f;
		float flFovWpnFocus = 0.0f;
	};
	CUtlVector<OpticsFovOverride_t> weaponOpticsFovOverrides;
	bool bIsBase = false;
	bool bSilencer = false;
	bool bBipod = false;
	bool bFlashlight = false;
	bool bLaser = false;
	unsigned int nAbilities = 0;      // "weapon_abilities" bits (upgrade+0x37C)
	CUtlVector<CUtlString> allowedWeapons;
	CUtlVector<CUtlString> excludes;
};

struct INSWeaponDef_t
{
	CUtlString name;
	CUtlString printName;
	CUtlString weaponClass;
	CUtlString weaponType;
	CUtlString weaponSlot;
	CUtlString viewModel;
	CUtlString worldModel;
	CUtlString actTable;
	CUtlString ammoType;
	CUtlString explosiveEntity;
	// C:0x180317AE0: ironsights/GestureIronsights (weapon+3364) — additive ADS layer sequence.
	CUtlString gestureIronsights;
	// "sounds" block (shot_single, shot_single_local, shot_silent, shot_silent_local, empty)
	CUtlString soundShotSingle;
	CUtlString soundShotSingleLocal;
	CUtlString soundShotSilent;
	CUtlString soundShotSilentLocal;
	CUtlString soundEmpty;
	// "particles" block (particle_muzzleflash_1st / _3rd, particle_tracer)
	CUtlString particleMuzzle1st;
	CUtlString particleMuzzle3rd;
	CUtlString particleTracer;
	// C:0x180317AE0 "attachments" { "attachment_muzzleflash" } (def+3453): viewmodel muzzle
	// attachment name; "ironsights" { "use_weapon_muzzle" } (def+3452, default 0).
	CUtlString attachmentMuzzleflash;
	// C:0x180317AE0 "attachment_shellejection" (def+0xDCD, C:0x180399790): viewmodel / world
	// model attachment the brass leaves from.
	CUtlString attachmentShellEjection;
	// C:0x180317AE0 "attachment_laserpointer" (def+3613): viewmodel (C:0x180398680 -> VM+5468,
	// C:0x1803A8230) and world model (weapon+22468, C:0x18039FD80) laser attachment; both fall
	// back to the muzzle attachment.
	CUtlString attachmentLaserpointer;
	bool bUseWeaponMuzzle = false;
	// C:0x180317AE0 "viewmodel_offsets" (weapon+856..868): procedural viewmodel bob.
	float flViewBobVert = 0.0f;
	float flViewBobLat = 0.0f;
	float flViewBobCycle = 0.0f;
	float flViewBobUp = 0.0f;
	// weapon+872/876/880: sway lag scale (hip / ironsights) and max length (C:0x1803A4B30)
	float flViewSwayScale = 0.0f;
	float flViewSwayIronSightScale = 0.0f;
	float flViewMaxSway = 0.0f;
	// C:0x180317AE0 "viewmodel_offsets" stance offsets (weapon+720..828, "x back, y left, z down")
	// and spring constants (weapon+884..904) consumed by C:0x1803A4F30.
	Vector vecVMOffsetStand = vec3_origin;
	Vector vecVMOffsetStandMove = vec3_origin;
	Vector vecVMOffsetCrouch = vec3_origin;
	Vector vecVMOffsetCrouchMove = vec3_origin;
	Vector vecVMOffsetProne = vec3_origin;
	Vector vecVMOffsetProneMove = vec3_origin;
	Vector vecVMOffsetLeanLeft = vec3_origin;
	Vector vecVMOffsetLeanRight = vec3_origin;
	Vector vecVMOffsetOffScreen = vec3_origin;
	float flViewOffsetSpring = 0.0f;
	float flViewOffsetDamp = 0.0f;
	float flViewOffsetViscous = 0.0f;
	float flViewOffsetSpringSights = 0.0f;
	float flViewOffsetDampSights = 0.0f;
	float flViewOffsetViscousSights = 0.0f;

	// Binary defaults from Weapon::Reset (S:0x18038F530) and KV parser (S:0x1803903B0)
	int nCost = 0;                    // S:0x18038F530
	int nWeight = 0;                  // S:0x18038F530
	int nClipMax = 0;                 // theater ammo_clip.clip_max (not in S:0x18038F530)
	int nClipDefault = 0;             // S:0x18038F530
	int nClipMaxRounds = 1;           // S:0x18038F530 (capped at 256 in S:0x1803903B0)
	int nRoundsPerMinute = 0;         // S:0x18038F530 (fire_cycle = 0.0f)
	int nFireModes = 0;               // S:0x18038F530 (bitmask from S:0x1806CD220: bit0=semi,1=burst,2=full,3=rapid,4=slow,5=bolt,6=pump)
	int nBurstCount = 2;              // S:0x1803903B0 (explicit default 2)
	int nPellets = 1;                 // S:0x1800735E0 (ammo bulletcount default 1)

	float flBarrelLength = 7.0f;      // S:0x18038F530
	float flIronsightInTime = -1.0f;  // S:0x18038F530
	float flIronsightOutTime = -1.0f; // S:0x18038F530
	float flFovPlrIronsight = 0.0f;   // S:0x18038F530
	float flFovPlrFocus = 0.0f;       // S:0x18038F530
	float flFovWpnScope = 0.0f;       // S:0x18038F530
	float flFovWpnDefault = 0.0f;     // S:0x18038F530 (0 -> falls back to viewmodel_fov 56 in C:0x1802C29F0)
	float flFovWpnIronsight = 0.0f;   // S:0x18038F530
	float flFovWpnFocus = 0.0f;       // S:0x18038F530
	float flBurstDelay = 0.1f;        // S:0x18038f530 / S:0x1803903b0
	float flTriggerDelay = -1.0f;     // S:0x18038f530
	bool bClosedBolt = true;          // S:0x18038f530
	bool bFireInstantly = false;      // S:0x18038f530
	float flDrawSpeed = 1.0f;         // S:0x18038f530
	float flHolsterSpeed = 1.0f;      // S:0x18038f530
	float flReloadSpeed = 1.0f;       // S:0x18038f530
	float flBoltSpeed = 1.0f;         // S:0x18038f530
	float flMaxRange = 300.0f;        // S:0x18038f530 (ballistics.maxrange)
	bool bTacticalReload = false;
	// ballistics "LowAmmoCount" (def+0x1208, reset -1 in S:0x18038F530): ACT_VM_RELOADNEAREMPTY
	// when the clip is at or below it (S:0x1803A6E70).
	int nLowAmmoCount = -1;
	unsigned int nAbilities = 0;      // "weapon_abilities" bits (def+0x11C8)
	bool bLoseRoundsReload = false;
	// Deviation (user balance, 2026-11-28): L4D2 weapon (scripts/l4i2_weapon_balance.txt) whose
	// damage, range falloff, pellet count and ammo type (reserve ammo) this weapon uses.
	CUtlString l4d2Reference;
	// bipod (S:0x18038f530)
	float flBipodPosition = 28.0f;
	float flBipodHeight = 12.0f;
	float flBipodYawLimit = 60.0f;
	float flBipodPitchMin = -35.0f;   // S:0x18038F530 (+0x2C8 = 0xC20C0000 = -35.0f)
	float flBipodPitchMax = 20.0f;

	// recoil (S:0x18038F530; client parser C:0x180317AE0, def reset C:0x180316DF0)
	float flRecoilLateralMin = 0.0f;
	float flRecoilLateralMax = 0.0f;
	float flRecoilVerticalMin = 0.0f;
	float flRecoilVerticalMax = 0.0f;
	// def+0x3D8 is not written by the def reset C:0x180316DF0; INS2's default is unresolved.
	// 1.0 leaves ironsight recoil unscaled for weapons without the key.
	float flRecoilIronsightFrac = 1.0f;
	float flRecoilFreeaimFrac = 0.0f;
	float flRecoilFocusFrac = 1.0f;
	float flRecoilAdditionalRestPerShot = 0.0f;
	int nRecoilRestMaxShots = -1;
	float flRecoilShotResetTime = 0.2f;
	float flRecoilReturnFrac = 0.0f;
	float flRecoilReturnDelay = 0.0f;
	float flRecoilRollMin = 0.0f;
	float flRecoilRollMax = 0.0f;
	float flRecoilAimPunchMin = 0.0f;
	float flRecoilAimPunchMax = 0.0f;
	float flRecoilRestRate = 3.0f;    // S:0x18038f530
	float flRecoilRestDelay = 0.0f;
	float flRecoilRollRestRate = 200.0f;
	float flRecoilPunchAdditiveFactor = 1.0f;
	float flRecoilPunchAdditiveMax = 0.0f;
	float flRecoilReturnSpeed = 0.0f;
	float flRecoilReturnSpeedPerShot = 0.0f;
	bool bRecoilReturnControllerOnly = false; // def+0x3E0; default unresolved (not in C:0x180316DF0)
	INSTheaterCurve_t recoilBaseFracByWeight;
	INSTheaterCurve_t recoilIronsightFracByWeight;
	INSTheaterCurve_t recoilBipodFracByWeight;
	INSTheaterCurve_t recoilLeanFracByWeight;
	INSTheaterCurve_t recoilMoveFracByWeight;
	INSTheaterCurve_t recoilStandFracByWeight;
	INSTheaterCurve_t recoilCrouchFracByWeight;
	INSTheaterCurve_t recoilProneFracByWeight;
	INSTheaterCurve_t recoilLowStaminaFracByWeight; // def+0x4F8
	INSTheaterCurve_t recoilMaxFracByWeight;
	// sway (S:0x18038f530)
	int nSwayStyle = 0; // 0=figure8, 1=noise
	float flSwaySpeed = 0.2f;
	float flSwayRadiusStandFrac = 1.0f;
	float flSwayRadiusCrouchFrac = 1.0f;
	float flSwayRadiusProneFrac = 1.0f;
	float flSwayRadiusIronsightFrac = 1.0f;
	float flSwayRadiusBipodFrac = 1.0f;
	float flSwayRadiusLeanFrac = 1.0f;
	float flSwaySpeedIronsightFrac = 0.5f;
	float flSwaySpeedBipodFrac = 0.5f;
	float flSwayAmountFocusFrac = 0.5f;
	float flSwaySpeedFocusFrac = 0.5f;
	float flSwayRadiusInterpSpeed = 2.0f;
	// melee (S:0x18038f530 / S:0x1803903b0)
	int nMeleeRange = 50;
	int nMeleeDamage = 50;
	int nMeleeDamageBehindBonus = 50;
	int nMeleeDamageType = 4; // DMG_SLASH
	float flMeleeWeaponIdleTime = 2.0f;
	struct MeleeSwingAttack_t
	{
		CUtlString activityName;
		float flStartTime = 0.0f;
		float flEndTime = 0.0f;
		float flDuration = 1.0f;
		CUtlString startDir;
		CUtlString endDir;
		Vector vecForceDir = vec3_origin;
	};
	CUtlVector<MeleeSwingAttack_t> meleeSwings;
	// grenade / launcher (S:0x18038f530 / S:0x1803903b0)
	float flGrenadeThrowSpeed = 750.0f;
	float flGrenadeThrowSpeedProne = 750.0f;
	float flGrenadeRollSpeed = 500.0f;
	float flGrenadeRollSpeedProne = 500.0f;
	float flGrenadeRollUpSpeed = 250.0f;
	float flGrenadeRollUpSpeedProne = 200.0f;
	bool bRemoveOnDeplete = true;
	bool bReloadOnDeploy = false;
	// fallback bonemerge attachments (S:0x1803903b0 / C:0x180318c43)
	struct FallbackAttachment_t
	{
		CUtlString model;
		CUtlString fallbackForSlot;
	};
	CUtlVector<FallbackAttachment_t> vmFallbackAttachments;
	CUtlVector<FallbackAttachment_t> wmFallbackAttachments;

	// spread (S:0x18038F530 / S:0x1803903B0)
	Vector vecSpread = Vector( 0.0f, 0.0f, 0.0f );
	float flSpreadFracBipod = 1.0f;
	float flSpreadFracJump = 1.0f;
	float flSpreadFracLean = 1.0f;

	// freeaim (S:0x18038F530 / S:0x1803903B0 "freeaim" block: distance +0x2A0, screenratio
	// +0x2A4, freeaim_ads +0x2A8, distance_ads +0x2AC)
	float flFreeaimDistance = 0.0f;
	float flFreeaimScreenRatio = 1.0f;
	bool bFreeaimAds = false;
	float flFreeaimDistanceAds = 0.0f;

	// restrictions
	bool bAllowJumpShoot = false;
	bool bAllowReloadSprint = false;
	bool bAllowReloadJump = false;
	bool bAllowReloadCrawl = false;
	bool bSingleReload = false;
	bool bIsBase = false;
	// C:0x180317AE0: "use_hands" (weapon+908); base_weapon.theater sets "1".
	bool bUseHands = true;
};

struct INSExplosiveDef_t
{
	CUtlString name;
	CUtlString entityClass;
	// Binary defaults from Explosive::Reset (S:0x180385810)
	float flFuseTime = 0.0f;
	float flDetonateDamage = 0.0f;
	float flDetonateDamageRadius = 0.0f;
	float flDetonatePenetrationRadius = 0.0f;
	CUtlString model;
	bool bImpactDetonation = false;
	bool bCookable = true;
	bool bDetonateUnderwater = true;
	float flRocketStartSpeed = 200.0f;
	float flRocketTopSpeed = 3500.0f;
	float flRocketAcceleration = 60.0f;
	float flRocketWobble = 0.0f;
	float flRocketWobbleFrequency = 0.0f;
	float flRocketGravity = 0.0f;
	float flAreaDamageTime = 0.0f;
	float flAreaDamageFrequency = 0.25f;
	float flAreaDamageMinRadius = 0.0f;
	float flAreaDamageMaxRadius = 0.0f;
	float flAreaDamageGrowSpeed = 0.0f;
	float flAreaDamageAmount = 0.0f;
	float flDetonateSmokeDuration = 0.0f;
	float flDetonateFlashDuration = 0.0f;
	CUtlString detonateParticle;
	CUtlString detonateSound;
	CUtlString bounceSound;
	CUtlString trailParticle;
};

class CINSTheater
{
public:
	CINSTheater();
	~CINSTheater();

	bool Load( const char *pszTheaterName = NULL );
	void Clear();
	bool IsLoaded() const { return m_bLoaded; }
	const char *GetTheaterName() const { return m_szTheaterName.Get(); }

	const INSPlayerSettings_t &GetPlayerSettings() const { return m_PlayerSettings; }
	const INSAmmoDef_t *FindAmmo( const char *pszName ) const;
	const INSGearDef_t *FindGear( const char *pszName ) const;
	const INSWeaponDef_t *FindWeapon( const char *pszName ) const;
	const INSWeaponUpgradeDef_t *FindUpgrade( const char *pszName ) const;
	const INSExplosiveDef_t *FindExplosive( const char *pszName ) const;

	int GetWeaponCount() const { return m_Weapons.Count(); }
	const INSWeaponDef_t *GetWeapon( int i ) const { return m_Weapons[i]; }
	int GetUpgradeCount() const { return m_Upgrades.Count(); }
	const INSWeaponUpgradeDef_t *GetUpgrade( int i ) const { return m_Upgrades[i]; }
	int GetGearCount() const { return m_Gear.Count(); }
	const INSGearDef_t *GetGear( int i ) const { return m_Gear[i]; }
	int GetAmmoCount() const { return m_Ammo.Count(); }
	const INSAmmoDef_t *GetAmmo( int i ) const { return m_Ammo[i]; }
	int GetExplosiveCount() const { return m_Explosives.Count(); }
	const INSExplosiveDef_t *GetExplosive( int i ) const { return m_Explosives[i]; }

	// Collect all upgrades valid for a given weapon name.
	void GetUpgradesForWeapon( const char *pszWeaponName, CUtlVector<const INSWeaponUpgradeDef_t *> &outUpgrades ) const;
	// Roll a random theater-valid attachment set (respecting upgrade_slot uniqueness and excludes).
	void RollRandomUpgradesForWeapon( const char *pszWeaponName, CUtlVector<const INSWeaponUpgradeDef_t *> &outUpgrades ) const;
	void DumpSummary() const;

	// player_templates/<name>/models/viewmodel_hands (C:0x18030E940, template+512) of the
	// first template whose "team" matches; NULL if none.
	const char *GetTeamViewmodelHands( const char *pszTeam ) const;
	// Index usable with GetUpgrade(); -1 if unknown. Same on client and server (same load order).
	int FindUpgradeIndex( const char *pszName ) const
	{
		const int idx = m_Upgrades.Find( pszName );
		return idx != m_Upgrades.InvalidIndex() ? idx : -1;
	}
	// Index usable with GetWeapon(); -1 if unknown.
	int FindWeaponIndex( const char *pszName ) const
	{
		const int idx = m_Weapons.Find( pszName );
		return idx != m_Weapons.InvalidIndex() ? idx : -1;
	}

private:
	KeyValues *LoadTheaterKVRecursive( const char *pszTheaterFile, int nDepth );
	void MergeKVRecursive( KeyValues *pDst, KeyValues *pSrc );
	KeyValues *ResolveImports( KeyValues *pSection, KeyValues *pEntry, int nDepth );

	void ParsePlayerSettings( KeyValues *pSection );
	void ParseAmmoSection( KeyValues *pSection );
	void ParseGearSection( KeyValues *pSection );
	void ParseWeaponsSection( KeyValues *pSection );
	void ParseUpgradesSection( KeyValues *pSection );
	void ParseExplosivesSection( KeyValues *pSection );
	void ParsePlayerTemplates( KeyValues *pSection );
	// Deviation (user balance): scripts/l4i2_weapon_balance.txt, INS2 weapon -> L4D2 weapon.
	void ParseL4D2Balance();

	bool m_bLoaded;
	CUtlString m_szTheaterName;
	INSPlayerSettings_t m_PlayerSettings;

	CUtlDict<INSAmmoDef_t *, int> m_Ammo;
	CUtlDict<INSGearDef_t *, int> m_Gear;
	CUtlDict<INSWeaponDef_t *, int> m_Weapons;
	CUtlDict<INSWeaponUpgradeDef_t *, int> m_Upgrades;
	CUtlDict<INSExplosiveDef_t *, int> m_Explosives;
	CUtlDict<CUtlString, int> m_TeamViewmodelHands;
};

CINSTheater *INSTheater();

#endif // INS_THEATER_H
