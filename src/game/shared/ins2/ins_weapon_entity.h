//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CWeaponINSBase — shared base class for all INS2 theater weapons.
//          Subclasses: CINSWeaponBallistic, CINSWeaponMeleeBase,
//                      CINSWeaponRocketBase, CINSGrenadeBase.
//          Also provides theater-driven factory registration for all 46
//          default_checkpoint weapons, bonemerge attachments, and
//          ins_test_give_all server command.
//
//=============================================================================//
#ifndef INS_WEAPON_ENTITY_H
#define INS_WEAPON_ENTITY_H
#ifdef _WIN32
#pragma once
#endif

#include "basecombatweapon_shared.h"
#include "ins2/ins_weapon.h"
#include "Multiplayer/multiplayer_animstate.h"

#ifdef CLIENT_DLL
#define CWeaponINSBase C_WeaponINSBase
class C_BaseAnimating;
#include "materialsystem/MaterialSystemUtil.h"
#else
class CBaseAnimating;
#endif
class CINSPlayerShared;

// Max bonemerged attachment props per weapon (optics, barrel, underbarrel, siderail, magazine, fallback)
#define INS_MAX_WEAPON_ATTACHMENTS 8

class CWeaponINSBase : public CBaseCombatWeapon
{
public:
	DECLARE_CLASS( CWeaponINSBase, CBaseCombatWeapon );
	DECLARE_NETWORKCLASS();
	DECLARE_PREDICTABLE();

	CWeaponINSBase();
	virtual ~CWeaponINSBase();

	virtual void Precache();
	// C:0x180072820 (C_INSWeapon vtable +1904): INS2 weapons are predicted.
	virtual bool IsPredicted() const OVERRIDE { return true; }
	virtual void Spawn();
	virtual bool Deploy();
	virtual bool Holster( CBaseCombatWeapon *pSwitchingTo = NULL );
	virtual void ItemPostFrame();
	virtual void PrimaryAttack();
	virtual void SecondaryAttack();
	virtual bool Reload();
	virtual void FinishReload();
	virtual void WeaponIdle();
	virtual void UpdateOnRemove();
	// S:0x1803AC900 → S:0x1803AECB0: activities are translated (ADS/empty/ActSuffix) before playing.
	virtual bool SendWeaponAnim( int iActivity );
	// S:0x1803A5740 / S:0x1803A5D20 / S:0x1803A6CD0: activity for the current weapon state.
	int GetINSIdleActivity();
	// S:0x1803A5B80: 0 ready, 2 sprint, 4 crawl (weapon states this port drives).
	int GetINSWeaponState() const { return m_iINSWeaponState; }
	// C:0x1803A8D80 (C_INSViewModel::CalcViewModelView) subset: procedural bob
	// (C:0x1803A3FD0) plus weapon sway / freeaim; used instead of the L4D2 viewmodel lag.
	void CalcINSViewModelView( CBasePlayer *pOwner, Vector &origin, QAngle &angles );
#ifdef GAME_DLL
	// L4D2 weapons are picked up with +use only; touch merely completes a hand-off
	// (CTerrorWeapon::DefaultTouch). INS2 weapons never auto-pick-up on touch.
	virtual void DefaultTouch( CBaseEntity *pOther );
#else
	virtual void OnDataChanged( DataUpdateType_t updateType );
	// C:0x18039E6C0: predict only while carried by the local player.
	virtual bool ShouldPredict() OVERRIDE;
	// C:0x1802C50A0 (C_INSPlayer muzzle-flash handler) particle path, driven by this weapon's
	// networked m_nMuzzleFlashParity.
	virtual void ProcessMuzzleFlashEvent() OVERRIDE;
	virtual void DoMuzzleFlash() OVERRIDE;
	// Viewmodel attachments (hands + upgrades) are drawn by the owning viewmodel
	// (CTerrorViewModel::DrawModel), like the L4D2 survivor arms addon.
	void DrawViewAttachments( int flags );
	void UpdateClientViewAttachments();
	void DebugPrintViewAttachments();
	// C:0x180398800: weapon aim from the drawn viewmodel muzzle (blended to "muzzle_ads", or the
	// scope axis, by the ADS fraction), as written into the owner's aim cache.
	void GetViewModelAim( Vector &vecOrigin, QAngle &angAim );
	// C:0x1803A5FE0: holographic reticle quad at the optic "reticle" attachment, drawn where the
	// optic wrote its stencil value (inside the viewmodel's stencil mask).
	void DrawHolographicReticle();
	// C:0x1803987B0: barrel upgrade particle_attach, else the weapon attachment_muzzleflash.
	const char *GetMuzzleAttachmentName() const;
	// The optics "Main" viewmodel attachment (C_INSViewModel slot map key 0), read by the
	// ScopeGeometry proxy (C:0x1802F3D80).
	C_BaseAnimating *GetOpticViewAttachment() const { return m_hOpticMainAttachment.Get(); }
	// C:0x1803A7750 / C:0x1803A7EB0: additive ADS (GestureIronsights / optic Gesture) and
	// underbarrel Gesture layers on the viewmodel.
	void UpdateViewModelLayers( C_BaseViewModel *pVM );
	// C:0x1803A8460: "clip" / "belt" / "shells" viewmodel bodygroups from the round counts.
	void UpdateViewModelBodygroups( C_BaseViewModel *pVM );
	// C:0x180396200 / C:0x18026A340: brass from the viewmodel's shell attachment.
	void EjectINSBrass( C_BaseViewModel *pVM );
	virtual bool OnFireEvent( C_BaseViewModel *pViewModel, const Vector &origin, const QAngle &angles, int event, const char *options );
#endif

	// Inventory / slot / ammo queries (contract with WeaponAudit2 & L4D2 inventory)
	virtual int GetSlot() const;
	virtual bool HasAnyAmmo();
	virtual bool HasPrimaryAmmo();
	virtual const char *GetViewModel( int viewmodelindex = 0 ) const;
	virtual const char *GetWorldModel() const;

	// C:0x1803A06A0: theater "sounds" per weapon def, *_local variant to the shooter.
	virtual void WeaponSound( WeaponSound_t sound_type, float soundtime = 0.0f ) OVERRIDE;

	// Ironsight / ADS / Focus / Bipod / Recoil / Sway / Freeaim
	virtual void SetIronsights( bool bEnabled );
	virtual bool CanIronsight() const;
	virtual bool CanDeployBipod() const;
	virtual void SetBipod( bool bEnabled );
	virtual float GetIronsightTransitionTime( bool bEntering ) const;
	virtual float GetIronsightFraction() const { return m_flIronsightFrac; }
	// C:0x1802E3A90: the countdown evaluated at the render time (local player: final predicted
	// time + interpolation_amount * interval_per_tick), so ADS FOV/pose move every frame.
	float GetRenderIronsightFraction() const;
	virtual float GetFocusFraction() const { return m_flFocusFrac; }
	virtual float GetPlayerFOVOffset() const;
	// The player's view field of view from flBaseFov (ADS offset, or a magnified optic's zoom).
	float GetPlayerFOV( float flBaseFov ) const;
	virtual float GetViewModelFOV() const;
	// GetViewModelFOV, magnified by the ironsight view zoom (base + GetPlayerFOVOffset).
	float GetViewModelFOVForView( float flBaseFov ) const;
	// C:0x1803954A0: rolls the shot's recoil and applies it to the owner (ApplyRecoil C:0x1802E5760).
	virtual void CalculateRecoil();
	virtual void UpdateSway( float flDt );
	virtual void UpdateFreeaim( float flDt );
	virtual QAngle GetSwayAngles() const { return m_angSway; }
	virtual Vector2D GetFreeaimOffset() const { return m_vecFreeaim; }

	// Required cross-slice contract API (L4D2Integration2, WeaponAudit2, ClientPresentation2)
	const INSWeaponDef_t *GetINSDef() const { return m_Instance.pDef; }
	const INSWeaponInstance_t &GetINSInstance() const { return m_Instance; }
	INSWeaponInstance_t &GetINSInstanceMutable() { return m_Instance; }
	int GetClipRounds() const { return m_iINSClip; }
	bool IsChamberedINS() const { return m_bINSChambered; }
	void SetChamberedRound( bool bChambered );
	// INS2 weapon flashlight accessory (m_bFlashlightOn, S:+18521 / C:+22357).
	bool IsINSFlashlightOn() const { return m_bINSFlashlightOn; }
	bool HasINSFlashlight() const { return m_Instance.HasAbility( INS_ABILITY_FLASHLIGHT ); }
	// S:0x1803AE750: toggles the accessory and plays Player.FlashlightOn / Off on the owner.
	void SetINSFlashlight( bool bOn, bool bPlaySound = true );
	// INS2 laser accessory (m_bLaserOn, S:+18520 / C:+22356): the lasersights ability
	// (S:0x1803A8960) or the L4D2 laser sight upgrade box (Deviation, user request 2026-11-28).
	bool IsINSLaserOn() const { return m_bINSLaserOn; }
	bool HasINSLaser() const { return m_bINSLaserUpgrade || m_Instance.HasAbility( INS_ABILITY_LASERSIGHTS ); }
	bool HasL4D2LaserSight() const { return m_bINSLaserUpgrade; }
	// S:0x1803AE960 sets m_bLaserOn (no sound).
	void SetINSLaser( bool bOn ) { m_bINSLaserOn = bOn; }
#ifdef GAME_DLL
	// CTerrorPlayer::GiveUpgrade LASER_SIGHT for an INS2 primary: false when it already has one.
	bool AddL4D2LaserSight();
	void SetL4D2LaserSight( bool bHas ) { m_bINSLaserUpgrade = bHas; m_bINSLaserOn = bHas || m_bINSLaserOn; }
#else
	// C:0x18039E700: laser drawn (on, and a world laser attachment exists).
	bool ShouldDrawINSLaser();
	// C:0x1802C7170 first-person start: the viewmodel attachment_laserpointer (VM+5468,
	// C:0x1803A8230; falls back to the muzzle attachment).
	bool GetINSLaserViewAttachment( C_BaseViewModel *pVM, Vector &origin, QAngle &angles );
	// C:0x18039FD80: world model attachment_laserpointer (weapon+22468), else the muzzle.
	int GetINSLaserWorldAttachment();
#endif
	int GetReserveMagCount() const { return m_iINSReserveMags; }
	int GetFireMode() const { return m_iINSFireMode; }
	bool IsIronsighted() const { return m_bIronsighted; }
	// C:0x180397D60: the optic upgrade's fov_wpn_scope when > 0, else the weapon's;
	// C:0x18039AC50: the weapon has a scope when that is > 0.
	float GetScopeFOV() const;
	bool HasScope() const { return GetScopeFOV() > 0.0f; }
	// S:0x1803A97F0 (C_INSWeapon vfunc +3192): the shot follows the weapon aim (theater freeaim
	// distance, ADS-blended and scaled per upgrade, > 0; ADS only with freeaim_ads or while the
	// ADS transition runs).
	bool IsFreeAimShotEnabled() const;
	// S:0x18039D160 / C:0x18038F830 shot origin and angles: the usercmd weapon aim
	// (S:0x1803A5010) for a human when freeaim or a scope applies, else eye angles + punch + sway.
	void GetINSShootPosition( CBasePlayer *pOwner, Vector &vecSrc, QAngle &angShoot ) const;
	// Owner recoil decay (C:0x1802EB1A0) reads the shots-fired counter of the active weapon.
	void DecayOwnerRecoil( CBasePlayer *pOwner );
	// Weapon MakeTracer (C:0x180390330 / C:0x1803903B0): "INSTracer" effect from vecStart to vecEnd.
	void DispatchINSTracer( CBasePlayer *pOwner, const Vector &vecStart, const Vector &vecEnd );
	bool IsBipodDeployed() const { return m_bBipodDeployed; }
	bool IsFocusing() const { return m_bFocusing; }
	bool IsReloadingINS() const { return m_bINSReloading; }
	void RefillMagazines();

	// Transition persistence API (contract with L4D2Integration2)
	void SetClipRounds( int nRounds );
	void GetReserveMagazines( CUtlVector<int> &outMags ) const;
	void SetReserveMagazines( const CUtlVector<int> &inMags );
	void SetFireMode( int nMode );

	// Upgrade & attachment API
	void GetUpgradeNames( CUtlVector<CUtlString> &outNames ) const;
	bool ApplyUpgradeNames( const CUtlVector<CUtlString> &inNames );
	bool ForceUpgrade( const char *pszUpgradeName );
	void RebuildAttachments();
	void DestroyAttachments();
	// Optional pViewSources parallels viewModels: the upgrade and entry each model comes from
	// (NULL for weapon fallback attachments).
	struct ViewAttachmentSource_t
	{
		const INSWeaponUpgradeDef_t *pUpgrade;
		const INSUpgradeAttachment_t *pEntry;
	};
	void CollectAttachmentModels( CUtlVector<const char *> &worldModels, CUtlVector<const char *> &viewModels,
		CUtlVector<ViewAttachmentSource_t> *pViewSources = NULL ) const;
	// Theater upgrade indices (CINSTheater::GetUpgrade) networked so the client
	// builds the same attachment set the server rolled.
	enum { INS_MAX_NET_UPGRADES = 8 };
	// Reserve magazine round counts networked so the predicting client reloads the same
	// magazine as the server; magazines beyond the array count as full on the client.
	enum { INS_MAX_NET_RESERVE_MAGS = 16 };

	// Underbarrel attached weapon (M203 / GP25)
	CWeaponINSBase *GetAttachedWeapon() const { return m_hAttachedWeapon.Get(); }

protected:
	void EnsureTheaterInitialized();
	// Base reload completion (magazine reload ends at m_flReloadCompleteTime); the ballistic
	// weapon runs the INS2 reload interrupt / stage check instead (S:0x1803A2780 / S:0x1803A2A60).
	virtual void CheckINSReload();
	// S:0x18039E500 (vfunc +3712): the def's closed_bolt (def+0x1A1, default 1).
	bool IsClosedBolt() const { return !m_Instance.pDef || m_Instance.pDef->bClosedBolt; }
	// S:0x1803A9690 (vfunc +3704): no round in the clip and none chambered on a closed bolt.
	bool IsINSEmpty() const;
	// S:0x1803A9950 / C:0x18039B7E0: shells are loaded one by one (singleReload without
	// speedreload or a full stripper clip).
	bool IsSingleLoad() const;
	// The def's reload_speed (S:0x1803A7160) x 2: Deviation (user request, 2026-11-28), INS2
	// reloads are too slow for L4D2. The viewmodel plays the reload at the same rate.
	float GetINSReloadSpeed() const { return ( m_Instance.pDef ? m_Instance.pDef->flReloadSpeed : 1.0f ) * 2.0f; }
	// Playback rate of the next SendWeaponAnim (PlayINSActivity); reset to 1 by every send.
	float m_flINSNextAnimRate = 1.0f;
	// Cycle (0..1) of the first event nEvent in the viewmodel's current sequence, or -1.
	float GetViewModelEventCycle( int nEvent );
	void SyncNetStateFromInstance();
	void ApplyRecoil( CBasePlayer *pOwner, CINSPlayerShared *pShared, const Vector &vecRecoil, const Vector &vecOffset, float flAimPunch );
	void UpdateIronsightAndFocus( float flDt );
	void HandleFireModeToggle();
	void SpawnAttachedWeaponIfNeeded();
	float GetActivityDurationSafe( Activity act, float flSpeed );
	int TranslateINSViewModelActivity( int iActivity );
	bool HasViewModelActivity( int iActivity );
	int ComputeINSWeaponState() const;
	void UpdateINSWeaponState();
	void PlayOwnerSound( const char *pszSound );
	// Owner third-person animation event (gesture networked through the L4D2 animstate).
	void DoOwnerAnimEvent( PlayerAnimEvent_t event );
	const INSWeaponUpgradeDef_t *GetUpgradeInSlot( const char *pszSlot ) const;
	const char *GetUpgradeGesture( const INSWeaponUpgradeDef_t *pUpg ) const;
	int m_iINSWeaponState;
	// C:0x18039C650 / C:0x18039B6F0: trigger latched by a shot until attack is released.
	bool m_bINSTriggerLatched = false;
	// C:0x1803A3FD0 bob state (C_INSViewModel+5384..5400)
	float m_flVMBobTime;
	float m_flVMBobLastTime;
	float m_flVMBobSpeed;
	float m_flVMBobVert;
	float m_flVMBobLat;
	// C:0x1803A4F30 state (C_INSViewModel+5404..5436): stance-offset spring position/velocity and lean offset
	Vector m_vecVMSpringPos;
	Vector m_vecVMSpringVel;
	Vector m_vecVMLeanOffset;
#ifdef CLIENT_DLL
	// C:0x1803A4B30 sway lag: viewmodel angles history (C_INSViewModel+5272, value +5344) and offset (+5356)
	CInterpolatedVar<Vector> m_iv_vecVMSwayAngles;
	Vector m_vecVMSwayAngles;
	Vector m_vecVMSwayOffset;
#endif

	INSWeaponInstance_t m_Instance;
	bool m_bTheaterInitialized;
	bool m_bSkipRandomUpgradesOnSpawn;

	CNetworkVar( int, m_iINSClip );
	CNetworkVar( bool, m_bINSChambered );
	CNetworkVar( bool, m_bINSFlashlightOn );
	CNetworkVar( bool, m_bINSLaserOn );
	CNetworkVar( bool, m_bINSLaserUpgrade );
	void UpdateINSFlashlight( CBasePlayer *pOwner );
	CNetworkVar( int, m_iINSReserveMags );
	CNetworkArray( int, m_iINSReserveMagRounds, INS_MAX_NET_RESERVE_MAGS );
	CNetworkVar( int, m_iINSFireMode );
	CNetworkVar( bool, m_bIronsighted );
	CNetworkVar( bool, m_bBipodDeployed );
	CNetworkVar( bool, m_bFocusing );
	CNetworkVar( bool, m_bINSReloading );
	CNetworkVar( float, m_flReloadCompleteTime );
	CNetworkVar( float, m_flIronsightFrac );
	// S:0x18035CD40 countdown (player-shared+920): start time and duration of the ADS transition.
	CNetworkVar( float, m_flIronsightTransStart );
	CNetworkVar( float, m_flIronsightTransDuration );
	float ComputeIronsightFraction( float flTime ) const;
	CNetworkVar( float, m_flFocusFrac );
	CNetworkVar( int, m_iBurstShotsRemaining );
	CNetworkVar( float, m_flNextBurstShotTime );
	CNetworkVar( int, m_iRecoilShotsFired );
	CNetworkVar( float, m_flLastShotTime );
	CNetworkHandle( CWeaponINSBase, m_hAttachedWeapon );
	CNetworkArray( int, m_iINSUpgradeIdx, INS_MAX_NET_UPGRADES );
	CNetworkVar( int, m_iINSWeaponDefIdx );

	// Sway / freeaim state (client-predicted / shared)
	float m_flSwayTime;
	float m_flSwayRadiusCur;
	QAngle m_angSway;
	Vector2D m_vecFreeaim;

	// Bonemerged world/viewmodel attachment entities
#ifdef GAME_DLL
	CUtlVector< CHandle<CBaseAnimating> > m_hWorldAttachments;
#else
	CUtlVector< CHandle<C_BaseAnimating> > m_hViewAttachments;
	CUtlVector< CHandle<C_BaseAnimating> > m_hClientWorldAttachments;
	EHANDLE m_hViewAttachmentsVM;
	int m_iViewAttachmentsModelIndex;
	bool m_bViewAttachmentsDirty;
	// Parallel to m_hViewAttachments: the entry belongs to the optics upgrade (INS2 slot 0), whose
	// CVMAttachment draws write stencil 4 (C:0x1803A5C10).
	CUtlVector<bool> m_ViewAttachmentIsOptic;
	// An attachment carries the scope lens (L4I2_ScopeLens), which reads the scene behind the
	// viewmodel; the viewmodel depth prepass must not hide that scene.
	bool m_bViewScopeLens = false;
	friend bool INS2_LocalViewModelHasScopeLens();
	// C:0x1803A7750: the optics "Main" attachment (C_INSViewModel slot map +5528, key 0), its
	// "ReticleScale" (+5576) and the upgrade optic_material (+5568).
	CHandle<C_BaseAnimating> m_hOpticMainAttachment;
	float m_flReticleScale;
	CMaterialReference m_ReticleMaterial;
	// C_INSWeapon+22544 belt override (-1 = Clip1, viewmodel event 73 sets the max clip) and
	// +22504 shell count shown by single-load / speedreload weapons (C:0x18039A2F0).
	int m_iVMBeltOverride;
	int m_iVMShells;
	// C:0x1803A8230: viewmodel "muzzle" (C:0x1803987B0 name, VM+5452) and "muzzle_ads" (VM+5456,
	// falls back to the muzzle) attachment indices.
	int m_iVMMuzzleAttachment;
	int m_iVMMuzzleAdsAttachment;
	// C:0x1803A8230 VM+5468 / C:0x18039FD80 weapon+22468 laser attachment indices, per model.
	int m_iLaserVMAttachment = -1;
	int m_iLaserVMModelIndex = -1;
	int m_iLaserWorldAttachment = -1;
	int m_iLaserWorldModelIndex = -1;
	void ReleaseViewAttachments();
#endif

private:
	CWeaponINSBase( const CWeaponINSBase & );
};

inline CWeaponINSBase *ToINSWeapon( CBaseEntity *pEntity )
{
	return dynamic_cast<CWeaponINSBase *>( pEntity );
}

inline const CWeaponINSBase *ToINSWeapon( const CBaseEntity *pEntity )
{
	return dynamic_cast<const CWeaponINSBase *>( pEntity );
}

// Theater-driven factory registration (S:0x180385440 / S:0x1803b274a)
void INS2_RegisterTheaterWeaponFactories();
// INS2 recoil on the owner (m_vecPunchAngle = INS2 m_aimPunchAngle, m_vecPunchAngleVel = INS2
// m_aimPunchAngleVel, a camera position offset). Decay runs per movement command (C:0x1802EB1A0).
void INS2_DecayRecoilPunch( CBasePlayer *pPlayer );
#ifdef CLIENT_DLL
// Local player per frame: camera kick and recoil return on the engine view angles (C:0x1802EB760).
void INS2_UpdateRecoilViewKick( C_BasePlayer *pPlayer );
// Camera position offset of m_aimPunchAngleVel (C:0x1802E0030).
void INS2_ApplyRecoilViewOffset( C_BasePlayer *pPlayer, Vector &vecEye, const QAngle &angles );
// Local player per frame: weapon aim cache (C:0x1802C2DD0) sent in the usercmd.
void INS2_UpdateAimCache( C_BasePlayer *pPlayer );
// Optic lens / glass fixups and the PBR conversion of an INS2 weapon model's materials
// (ins_material_proxies.cpp); true when the model carries the scope lens.
bool INS2_FixupWeaponModelMaterials( const model_t *pModel );
// The local player's active weapon draws a scope lens (CViewRender::DrawViewModelDepthPrepass).
bool INS2_LocalViewModelHasScopeLens();
#endif
#ifndef CLIENT_DLL
// Deviation: L4D2 flashlight requests drive the active INS2 weapon's flashlight accessory;
// false when the player holds no INS2 weapon.
bool INS2_RouteFlashlightRequest( CBasePlayer *pPlayer, bool bOn, bool bPlaySound );
// Deviation (user request): +melee from pFrom to the owner's melee weapon (slot 3); false when
// pFrom is a melee weapon or there is none.
bool INS2_StartQuickMelee( CBasePlayer *pOwner, CWeaponINSBase *pFrom );
#endif

// Shared bot recoil multiplier (contract with WeaponAudit2)
extern ConVar bot_recoil_multiplier;
extern ConVar cl_ads_weapon_fov_scale;
extern ConVar sv_bipod_min_dot;
extern ConVar cl_freeaim_distance;
extern ConVar melee_combo_reset_time;

#endif // INS_WEAPON_ENTITY_H
