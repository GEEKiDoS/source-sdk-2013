//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CWeaponINSBase implementation: theater-driven lifecycle,
//          magazine pools, bonemerged viewmodel/world attachments +
//          fallback_for_slot + attach_weapon, ADS/focus/bipod/recoil/sway/freeaim,
//          theater-driven factory registration for all 46 default_checkpoint weapons,
//          and ins_test_give_all server command.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_weapon_entity.h"
#include "ins2/ins_weapon_ballistic.h"
#include "ins2/ins_weapon_melee.h"
#include "ins2/ins_weapon_rocket.h"
#include "ins2/ins_weapon_grenade.h"
#include "ins2/ins_player_shared.h"
#include "ins2/ins_input.h"
#include "in_buttons.h"
#include "takedamageinfo.h"
#include "engine/ivdebugoverlay.h"
#include "activitylist.h"
#include "eventlist.h"
#include "particle_parse.h"
#include "tier1/fmtstr.h"

#ifdef CLIENT_DLL
#include "c_baseanimating.h"
#include "prediction.h"
#include "c_baseplayer.h"
#include "c_baseviewmodel.h"
#include "iclassmap.h"
#include "l4d2/player/c_terrorplayer.h"
#include "ins2/ins_spawn_mapping.h"
#include "l4d2/effects/terror_glow_render.h"
#include "c_te_effect_dispatch.h"
#include "c_te_legacytempents.h"
#include "tempent.h"
#include "view.h"
#include "iinput.h"
#include "glow_outline_effect.h"
#include "materialsystem/imesh.h"
#include "texture_group_names.h"
#include "model_types.h"
#include "particles_new.h"
extern void FormatViewModelAttachment( Vector &vOrigin, bool bInverse );
#else
#include "baseanimating.h"
#include "player.h"
#include "util.h"
#include "l4d2/player/terrorplayer.h"
#include "l4d2/player/terror_playeranimstate.h"
#include "te_effect_dispatch.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

// weapon_parse.cpp (INSURGENCY2 only): slot lookup/creation without reading scripts/<name>.txt.
extern WEAPON_FILE_INFO_HANDLE INS2_FindOrCreateWeaponInfoSlot( const char *name );

// ConVar registrations re-read from INS2 client.dll (default string in r8, flags in r9d):
//   bot_recoil_multiplier   C:0x180029F60  "0.8"  0x2000
//   cl_ads_weapon_fov_scale C:0x1800276B0  "1.0"  0x80, min 0.7 / max 1.3
//   sv_bipod_min_dot        C:0x180030430  "0.95" 0x6000
//   melee_combo_reset_time  C:0x180030540  "1.2"  0x6000
//   cl_freeaim_distance     C:0x1800279D0  "-1"   0x4002 (defined client-only in ins_input.cpp)
ConVar bot_recoil_multiplier( "bot_recoil_multiplier", "0.8", FCVAR_REPLICATED, "Multiplier applied to recoil if the shooter is a bot" );
ConVar cl_ads_weapon_fov_scale( "cl_ads_weapon_fov_scale", "1.0", FCVAR_ARCHIVE, "Weapon FOV scale when ADS", true, 0.7f, true, 1.3f );
ConVar sv_bipod_min_dot( "sv_bipod_min_dot", "0.95", FCVAR_REPLICATED | FCVAR_CHEAT );
ConVar melee_combo_reset_time( "melee_combo_reset_time", "1.2", FCVAR_REPLICATED | FCVAR_CHEAT, "Seconds after a swing until we reset the combo" );
//   wpn_muzzleoffset        C:0x180030040  "-25"  0x2002
//   wpn_muzzleoffset_ads    C:0x180030080  "-25"  0x2002
ConVar wpn_muzzleoffset( "wpn_muzzleoffset", "-25", FCVAR_REPLICATED | FCVAR_DEVELOPMENTONLY );
ConVar wpn_muzzleoffset_ads( "wpn_muzzleoffset_ads", "-25", FCVAR_REPLICATED | FCVAR_DEVELOPMENTONLY );
#ifdef CLIENT_DLL
//   cl_vm_sway_interp       C:0x1800308F0  "0.1"  0x4002
ConVar cl_vm_sway_interp( "cl_vm_sway_interp", "0.1", FCVAR_DEVELOPMENTONLY | FCVAR_CHEAT );
//   cl_vm_holo_test         C:0x180030870  "0"    0x4000
static ConVar cl_vm_holo_test( "cl_vm_holo_test", "0", FCVAR_CHEAT, "Disables stencil rendering of holographics" );
#endif

IMPLEMENT_NETWORKCLASS_ALIASED( WeaponINSBase, DT_WeaponINSBase )

BEGIN_NETWORK_TABLE( CWeaponINSBase, DT_WeaponINSBase )
#ifdef CLIENT_DLL
	RecvPropInt( RECVINFO( m_iINSClip ) ),
	RecvPropBool( RECVINFO( m_bINSChambered ) ),
	RecvPropBool( RECVINFO( m_bINSFlashlightOn ) ),
	RecvPropBool( RECVINFO( m_bINSLaserOn ) ),
	RecvPropBool( RECVINFO( m_bINSLaserUpgrade ) ),
	RecvPropInt( RECVINFO( m_iINSReserveMags ) ),
	RecvPropArray3( RECVINFO_ARRAY( m_iINSReserveMagRounds ), RecvPropInt( RECVINFO( m_iINSReserveMagRounds[0] ) ) ),
	RecvPropInt( RECVINFO( m_iINSFireMode ) ),
	RecvPropBool( RECVINFO( m_bIronsighted ) ),
	RecvPropBool( RECVINFO( m_bBipodDeployed ) ),
	RecvPropBool( RECVINFO( m_bFocusing ) ),
	RecvPropBool( RECVINFO( m_bINSReloading ) ),
	RecvPropTime( RECVINFO( m_flReloadCompleteTime ) ),
	RecvPropFloat( RECVINFO( m_flIronsightFrac ) ),
	RecvPropTime( RECVINFO( m_flIronsightTransStart ) ),
	RecvPropFloat( RECVINFO( m_flIronsightTransDuration ) ),
	RecvPropFloat( RECVINFO( m_flFocusFrac ) ),
	RecvPropInt( RECVINFO( m_iBurstShotsRemaining ) ),
	RecvPropTime( RECVINFO( m_flNextBurstShotTime ) ),
	RecvPropInt( RECVINFO( m_iRecoilShotsFired ) ),
	RecvPropTime( RECVINFO( m_flLastShotTime ) ),
	RecvPropEHandle( RECVINFO( m_hAttachedWeapon ) ),
	RecvPropArray3( RECVINFO_ARRAY( m_iINSUpgradeIdx ), RecvPropInt( RECVINFO( m_iINSUpgradeIdx[0] ) ) ),
	RecvPropInt( RECVINFO( m_iINSWeaponDefIdx ) ),
#else
	SendPropInt( SENDINFO( m_iINSClip ), 10, SPROP_UNSIGNED ),
	SendPropBool( SENDINFO( m_bINSChambered ) ),
	SendPropBool( SENDINFO( m_bINSFlashlightOn ) ),
	SendPropBool( SENDINFO( m_bINSLaserOn ) ),
	SendPropBool( SENDINFO( m_bINSLaserUpgrade ) ),
	SendPropInt( SENDINFO( m_iINSReserveMags ), 8, SPROP_UNSIGNED ),
	SendPropArray3( SENDINFO_ARRAY3( m_iINSReserveMagRounds ), SendPropInt( SENDINFO_ARRAY( m_iINSReserveMagRounds ), 10, SPROP_UNSIGNED ) ),
	SendPropInt( SENDINFO( m_iINSFireMode ), 4, SPROP_UNSIGNED ),
	SendPropBool( SENDINFO( m_bIronsighted ) ),
	SendPropBool( SENDINFO( m_bBipodDeployed ) ),
	SendPropBool( SENDINFO( m_bFocusing ) ),
	SendPropBool( SENDINFO( m_bINSReloading ) ),
	SendPropTime( SENDINFO( m_flReloadCompleteTime ) ),
	SendPropFloat( SENDINFO( m_flIronsightFrac ), 8, 0, 0.0f, 1.0f ),
	SendPropTime( SENDINFO( m_flIronsightTransStart ) ),
	SendPropFloat( SENDINFO( m_flIronsightTransDuration ), 0, SPROP_NOSCALE ),
	SendPropFloat( SENDINFO( m_flFocusFrac ), 8, 0, 0.0f, 1.0f ),
	SendPropInt( SENDINFO( m_iBurstShotsRemaining ), 6, SPROP_UNSIGNED ),
	SendPropTime( SENDINFO( m_flNextBurstShotTime ) ),
	SendPropInt( SENDINFO( m_iRecoilShotsFired ), 8, SPROP_UNSIGNED ),
	SendPropTime( SENDINFO( m_flLastShotTime ) ),
	SendPropEHandle( SENDINFO( m_hAttachedWeapon ) ),
	SendPropArray3( SENDINFO_ARRAY3( m_iINSUpgradeIdx ), SendPropInt( SENDINFO_ARRAY( m_iINSUpgradeIdx ), 9 ) ),
	// Client entities are created from the shared network class (e.g. weapon_ins_ballistic),
	// so the theater weapon identity is networked explicitly.
	SendPropInt( SENDINFO( m_iINSWeaponDefIdx ), 9 ),
#endif
END_NETWORK_TABLE()

BEGIN_PREDICTION_DATA( CWeaponINSBase )
#ifdef CLIENT_DLL
	DEFINE_PRED_FIELD( m_iINSClip, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bINSChambered, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bINSFlashlightOn, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bINSLaserOn, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iINSReserveMags, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_ARRAY( m_iINSReserveMagRounds, FIELD_INTEGER, CWeaponINSBase::INS_MAX_NET_RESERVE_MAGS, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iINSFireMode, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bIronsighted, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bBipodDeployed, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bFocusing, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bINSReloading, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	// SendPropTime fields compare with the base weapon's time tolerance; the 8-bit [0,1]
	// fractions (SendPropFloat 8 bits) with one quantization step.
	DEFINE_PRED_FIELD_TOL( m_flReloadCompleteTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, TD_MSECTOLERANCE ),
	DEFINE_PRED_FIELD_TOL( m_flIronsightFrac, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, 1.0f / 255.0f ),
	DEFINE_PRED_FIELD_TOL( m_flIronsightTransStart, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, TD_MSECTOLERANCE ),
	DEFINE_PRED_FIELD( m_flIronsightTransDuration, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD_TOL( m_flFocusFrac, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, 1.0f / 255.0f ),
	DEFINE_PRED_FIELD( m_iBurstShotsRemaining, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD_TOL( m_flNextBurstShotTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, TD_MSECTOLERANCE ),
	DEFINE_PRED_FIELD( m_iRecoilShotsFired, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD_TOL( m_flLastShotTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, TD_MSECTOLERANCE ),
	// Client-only edge state: re-predicted commands must see the pre-command value.
	DEFINE_PRED_FIELD( m_bINSTriggerLatched, FIELD_BOOLEAN, 0 ),
	DEFINE_PRED_FIELD( m_iINSWeaponState, FIELD_INTEGER, 0 ),
#endif
END_PREDICTION_DATA()

LINK_ENTITY_TO_CLASS( weapon_ins_base, CWeaponINSBase );

CWeaponINSBase::CWeaponINSBase()
	: m_bTheaterInitialized( false )
	, m_bSkipRandomUpgradesOnSpawn( false )
	, m_flSwayTime( 0.0f )
	, m_flSwayRadiusCur( 1.0f )
	, m_angSway( vec3_angle )
	, m_vecFreeaim( 0.0f, 0.0f )
{
#ifdef CLIENT_DLL
	// C:0x180391156: C_INSWeapon ctor -> SetPredictionEligible( true ) (C:0x1800A8DF0 writes the
	// +732 flag read by CheckInitPredictable C:0x1800A0360).
	SetPredictionEligible( true );
#endif
	m_iINSClip = 0;
	m_bINSChambered = false;
	m_bINSFlashlightOn = false;
	m_bINSLaserOn = false;
	m_bINSLaserUpgrade = false;
	m_iINSReserveMags = 0;
	m_iINSFireMode = INS_FIREMODE_SEMI;
	m_bIronsighted = false;
	m_bBipodDeployed = false;
	m_bFocusing = false;
	m_bINSReloading = false;
	m_flReloadCompleteTime = 0.0f;
	m_flIronsightFrac = 0.0f;
	m_flIronsightTransStart = 0.0f;
	m_flIronsightTransDuration = 0.0f;
	m_flFocusFrac = 0.0f;
	m_iBurstShotsRemaining = 0;
	m_flNextBurstShotTime = 0.0f;
	m_iRecoilShotsFired = 0;
	m_flLastShotTime = 0.0f;
	m_iINSWeaponDefIdx = -1;
	m_iINSWeaponState = 0;
	m_flVMBobTime = 0.0f;
	m_flVMBobLastTime = 0.0f;
	m_flVMBobSpeed = 0.0f;
	m_flVMBobVert = 0.0f;
	m_flVMBobLat = 0.0f;
	m_vecVMSpringPos.Init();
	m_vecVMSpringVel.Init();
	m_vecVMLeanOffset.Init();
#ifdef CLIENT_DLL
	m_vecVMSwayAngles.Init();
	m_vecVMSwayOffset.Init();
	m_iv_vecVMSwayAngles.Setup( &m_vecVMSwayAngles, 0 );
#endif
	for ( int i = 0; i < INS_MAX_NET_UPGRADES; ++i )
		m_iINSUpgradeIdx.Set( i, -1 );
	for ( int i = 0; i < INS_MAX_NET_RESERVE_MAGS; ++i )
		m_iINSReserveMagRounds.Set( i, 0 );
#ifdef CLIENT_DLL
	m_iViewAttachmentsModelIndex = -1;
	m_bViewAttachmentsDirty = true;
	m_flReticleScale = 1.0f;
	m_iVMMuzzleAttachment = -1;
	m_iVMMuzzleAdsAttachment = -1;
	m_iVMBeltOverride = -1;
	m_iVMShells = -1;
#endif
}

CWeaponINSBase::~CWeaponINSBase()
{
	DestroyAttachments();
}

void CWeaponINSBase::EnsureTheaterInitialized()
{
	if ( m_bTheaterInitialized && m_Instance.pDef )
		return;

	const char *pszClass = GetClassname();
#ifdef CLIENT_DLL
	// The client class name is the shared factory name; use the networked theater index.
	const INSWeaponDef_t *pNetDef = ( m_iINSWeaponDefIdx >= 0 && m_iINSWeaponDefIdx < INSTheater()->GetWeaponCount() )
		? INSTheater()->GetWeapon( m_iINSWeaponDefIdx ) : NULL;
	pszClass = pNetDef ? pNetDef->name.Get() : NULL;
#endif
	if ( !pszClass || !pszClass[0] )
		return;

#ifdef GAME_DLL
	bool bRoll = !m_bSkipRandomUpgradesOnSpawn;
#else
	bool bRoll = false;
#endif
	if ( m_Instance.Initialize( pszClass, bRoll ) )
	{
		m_bTheaterInitialized = true;
#ifdef GAME_DLL
		m_iINSWeaponDefIdx = INSTheater()->FindWeaponIndex( pszClass );
#endif
		SyncNetStateFromInstance();
	}
}

void CWeaponINSBase::SyncNetStateFromInstance()
{
	// Clip, reserve magazines and fire mode are predicted (the client adopts them into
	// m_Instance each command, ItemPostFrame); upgrades stay server-owned. Outside prediction
	// the client keeps the received values.
#ifdef CLIENT_DLL
	if ( !prediction->InPrediction() )
		return;
#endif
	m_iINSClip = m_Instance.magState.nCurrentMagRounds;
	m_bINSChambered = m_Instance.magState.bChambered;
	m_iINSFireMode = m_Instance.nFireMode;
	m_iClip1 = m_iINSClip;
	m_iINSReserveMags = m_Instance.magState.GetReserveMagCount();
	for ( int i = 0; i < INS_MAX_NET_RESERVE_MAGS; ++i )
	{
		const int nRounds = i < m_Instance.magState.reserveMags.Count() ? m_Instance.magState.reserveMags[i] : 0;
		if ( m_iINSReserveMagRounds[i] != nRounds )
			m_iINSReserveMagRounds.Set( i, nRounds );
	}
#ifdef GAME_DLL
	for ( int i = 0; i < INS_MAX_NET_UPGRADES; ++i )
	{
		const int idx = i < m_Instance.upgrades.Count() ? INSTheater()->FindUpgradeIndex( m_Instance.upgrades[i]->name.Get() ) : -1;
		if ( m_iINSUpgradeIdx[i] != idx )
			m_iINSUpgradeIdx.Set( i, idx );
	}
#endif
}

void CWeaponINSBase::Precache()
{
	EnsureTheaterInitialized();
	// INS2 has no scripts/<classname>.txt; populate the weapon-info slot from the
	// theater so CBaseCombatWeapon::Precache sets model indices instead of failing.
	if ( m_Instance.pDef )
	{
		FileWeaponInfo_t *pInfo = GetFileWeaponInfoFromHandle( INS2_FindOrCreateWeaponInfoSlot( GetClassname() ) );
		if ( pInfo && !pInfo->bParsedScript )
		{
			const INSWeaponDef_t *pSlotDef = m_Instance.pDef;
			Q_strncpy( pInfo->szClassName, GetClassname(), sizeof( pInfo->szClassName ) );
			Q_strncpy( pInfo->szPrintName, pSlotDef->printName.Get(), sizeof( pInfo->szPrintName ) );
			Q_strncpy( pInfo->szViewModel, pSlotDef->viewModel.Get(), sizeof( pInfo->szViewModel ) );
			Q_strncpy( pInfo->szWorldModel, pSlotDef->worldModel.Get(), sizeof( pInfo->szWorldModel ) );
			pInfo->iSlot = GetSlot();
			pInfo->iMaxClip1 = pSlotDef->nClipMaxRounds;
			pInfo->iDefaultClip1 = pSlotDef->nClipMaxRounds;
			pInfo->bParsedScript = true;
		}
	}
#ifdef CLIENT_DLL
	else
	{
		// Client entities precache before the networked theater index arrives; their
		// shared factory class (weapon_ins_*) has no script either. Models come from
		// the GetViewModel/GetWorldModel overrides once the index is received.
		FileWeaponInfo_t *pInfo = GetFileWeaponInfoFromHandle( INS2_FindOrCreateWeaponInfoSlot( GetClassname() ) );
		if ( pInfo && !pInfo->bParsedScript )
		{
			Q_strncpy( pInfo->szClassName, GetClassname(), sizeof( pInfo->szClassName ) );
			pInfo->bParsedScript = true;
		}
	}
#endif
	BaseClass::Precache();
	if ( !m_Instance.pDef )
		return;

	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pDef->viewModel.IsEmpty() )
		PrecacheModel( pDef->viewModel.Get() );
	if ( !pDef->worldModel.IsEmpty() )
		PrecacheModel( pDef->worldModel.Get() );

	// Precache fallback attachment models
	for ( int i = 0; i < pDef->vmFallbackAttachments.Count(); ++i )
	{
		if ( !pDef->vmFallbackAttachments[i].model.IsEmpty() )
			PrecacheModel( pDef->vmFallbackAttachments[i].model.Get() );
	}
	for ( int i = 0; i < pDef->wmFallbackAttachments.Count(); ++i )
	{
		if ( !pDef->wmFallbackAttachments[i].model.IsEmpty() )
			PrecacheModel( pDef->wmFallbackAttachments[i].model.Get() );
	}

	// Precache every upgrade this weapon can roll (random attachments are chosen
	// per spawn, possibly after the precache window).
	CUtlVector<const INSWeaponUpgradeDef_t *> validUpgrades;
	INSTheater()->GetUpgradesForWeapon( pDef->name.Get(), validUpgrades );
	validUpgrades.AddVectorToTail( m_Instance.upgrades );
	for ( int i = 0; i < validUpgrades.Count(); ++i )
	{
		const INSWeaponUpgradeDef_t *pUpg = validUpgrades[i];
		for ( int a = 0; a < pUpg->vmAttachments.Count(); ++a )
		{
			if ( !pUpg->vmAttachments[a].model.IsEmpty() && pUpg->vmAttachments[a].AppliesToWeapon( pDef->name.Get() ) )
				PrecacheModel( pUpg->vmAttachments[a].model.Get() );
		}
		for ( int a = 0; a < pUpg->wmAttachments.Count(); ++a )
		{
			if ( pUpg->wmAttachments[a].AppliesToWeapon( pDef->name.Get() ) )
				PrecacheModel( pUpg->wmAttachments[a].model.Get() );
		}
		// Holographic reticle (C:0x1803A7750 finds optic_material in "Model textures").
		if ( !pUpg->opticMaterial.IsEmpty() )
			PrecacheMaterial( pUpg->opticMaterial.Get() );
	}
	// Viewmodel hands (C:0x1803A5E10): the player-template hands or any gear override.
	if ( const char *pszTeamHands = INSTheater()->GetTeamViewmodelHands( "security" ) )
		PrecacheModel( pszTeamHands );
	if ( const char *pszInsHands = INSTheater()->GetTeamViewmodelHands( "insurgents" ) )
		PrecacheModel( pszInsHands );
	for ( int i = 0; i < INSTheater()->GetGearCount(); ++i )
	{
		const INSGearDef_t *pGear = INSTheater()->GetGear( i );
		if ( pGear && !pGear->viewmodelHandsOverride.IsEmpty() )
			PrecacheModel( pGear->viewmodelHandsOverride.Get() );
	}
	if ( !pDef->particleMuzzle1st.IsEmpty() )
		PrecacheParticleSystem( pDef->particleMuzzle1st.Get() );
	if ( !pDef->particleMuzzle3rd.IsEmpty() )
		PrecacheParticleSystem( pDef->particleMuzzle3rd.Get() );
	// C:0x180390330: particle_tracer, else "weapon_tracers".
	PrecacheParticleSystem( pDef->particleTracer.IsEmpty() ? "weapon_tracers" : pDef->particleTracer.Get() );
	// Explosive "Particles"/"Sounds" blocks (detonation and bounce): the projectile dispatches
	// them by name, and an unprecached particle has index 0, which clients drop.
	if ( const INSExplosiveDef_t *pExp = m_Instance.GetEffectiveExplosiveDef() )
	{
		if ( !pExp->detonateParticle.IsEmpty() )
			PrecacheParticleSystem( pExp->detonateParticle.Get() );
		if ( !pExp->detonateSound.IsEmpty() )
			PrecacheScriptSound( pExp->detonateSound.Get() );
		if ( !pExp->bounceSound.IsEmpty() )
			PrecacheScriptSound( pExp->bounceSound.Get() );
	}
	static const char *const s_INSWeaponStateSounds[] =
	{
		"Universal.BeginADS", "Universal.EndADS", "Universal.WeaponRaise", "Universal.WeaponLower", "Universal.SprintWeaponLower",
	};
	for ( int i = 0; i < ARRAYSIZE( s_INSWeaponStateSounds ); ++i )
		PrecacheScriptSound( s_INSWeaponStateSounds[i] );
	// "sounds" block (C:0x180317AE0); played by WeaponSound below, per weapon def.
	const char *const pszShotSounds[] = { pDef->soundShotSingle.Get(), pDef->soundShotSingleLocal.Get(),
		pDef->soundShotSilent.Get(), pDef->soundShotSilentLocal.Get(), pDef->soundEmpty.Get() };
	for ( int i = 0; i < ARRAYSIZE( pszShotSounds ); ++i )
	{
		if ( pszShotSounds[i][0] )
			PrecacheScriptSound( pszShotSounds[i] );
	}
	PrecacheEffect( "INS2WeaponFire" );
	// Brass (C:0x18026A340): the ammo's brass_model and the "shell_eject" particle.
	if ( const INSAmmoDef_t *pAmmo = m_Instance.GetEffectiveAmmoDef() )
	{
		if ( !pAmmo->brassModel.IsEmpty() )
			PrecacheModel( pAmmo->brassModel.Get() );
	}
	PrecacheParticleSystem( "shell_eject" );
	// C:0x1802C7170 laser sight: first-person beam and third-person dot.
	PrecacheParticleSystem( "weapon_laser_sight_FP" );
	PrecacheParticleSystem( "weapon_laser_sight_dot_TP" );
	PrecacheEffect( "INSTracer" );
}

// C:0x1803A06A0 (CINSWeapon::WeaponSound): shots play "<type>_local" to the shooter (and in-eye
// spectators) and "<type>" to everyone else. The client sound system (ins_sound.cpp) performs
// that routing plus the INS2 operator stacks, driven by the INS2WeaponFire effect: the server
// broadcast skips the predicting shooter (te.cpp SuppressTE), whose client dispatches it during
// first-time prediction. The server also fires the local weapon_fire event (INS2: S:0x18039D160)
// for L4D2 listeners. Other sounds use a PAS attenuation filter at the owner.
void CWeaponINSBase::WeaponSound( WeaponSound_t sound_type, float soundtime )
{
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pDef )
	{
		BaseClass::WeaponSound( sound_type, soundtime );
		return;
	}
	const char *pszSound = NULL;
	const char *pszLocal = NULL;
	switch ( sound_type )
	{
	case SINGLE:
		pszSound = pDef->soundShotSingle.Get();
		pszLocal = pDef->soundShotSingleLocal.Get();
		break;
	case SPECIAL1: // silenced shot (INS2 shot_silent / shot_silent_local)
		pszSound = pDef->soundShotSilent.Get();
		pszLocal = pDef->soundShotSilentLocal.Get();
		break;
	case EMPTY:
		pszSound = pDef->soundEmpty.Get();
		break;
	default:
		BaseClass::WeaponSound( sound_type, soundtime );
		return;
	}
	if ( !pszSound || !pszSound[0] )
		return;
	CSoundParameters params;
	if ( !GetParametersForSound( pszSound, params, NULL ) )
		return;

	const bool bPredicted = IsPredicted() && CBaseEntity::GetPredictionPlayer();
	CBaseEntity *pOwnerEnt = GetOwner();
	CBasePlayer *pOwner = ToBasePlayer( pOwnerEnt );
	if ( params.play_to_owner_only )
	{
		if ( pOwner )
		{
			CSingleUserRecipientFilter filter( pOwner );
			if ( bPredicted )
				filter.UsePredictionRules();
			EmitSound( filter, pOwner->entindex(), pszSound, NULL, soundtime );
		}
		return;
	}
	if ( !pOwnerEnt )
	{
		CPASAttenuationFilter filter( this, params.soundlevel );
		if ( bPredicted )
			filter.UsePredictionRules();
		EmitSound( filter, entindex(), pszSound, NULL, soundtime );
		return;
	}
	if ( pszLocal && pOwner )
	{
#ifdef GAME_DLL
		if ( gameeventmanager )
		{
			if ( IGameEvent *pEvent = gameeventmanager->CreateEvent( "weapon_fire" ) )
			{
				const char *pszName = pDef->name.Get();
				if ( Q_strnicmp( pszName, "weapon_", 7 ) == 0 )
					pszName += 7;
				const INSAmmoDef_t *pAmmo = m_Instance.GetEffectiveAmmoDef();
				pEvent->SetInt( "userid", pOwner->GetUserID() );
				pEvent->SetString( "weapon", pszName );
				pEvent->SetInt( "weaponid", 0 ); // INS weapons have no L4D2 weapon ID
				pEvent->SetInt( "count", pAmmo ? pAmmo->nBulletCount : 1 );
				gameeventmanager->FireEvent( pEvent );
			}
		}
#endif
		CEffectData data;
		data.m_vOrigin = pOwner->WorldSpaceCenter();
#ifdef CLIENT_DLL
		data.m_hEntity = pOwner->GetRefEHandle();
#else
		data.m_nEntIndex = pOwner->entindex();
#endif
		data.m_fFlags = ( sound_type == SPECIAL1 ) ? 1 : 0;
		CBroadcastRecipientFilter filter;
		DispatchEffect( "INS2WeaponFire", data, filter );
		return;
	}
	CPASAttenuationFilter filter( pOwnerEnt, params.soundlevel );
	if ( bPredicted )
		filter.UsePredictionRules();
	EmitSound( filter, pOwnerEnt->entindex(), pszSound, NULL, soundtime );
}

// C:0x180390330 (weapon MakeTracer): particle = def particle_tracer (+4173), else
// "weapon_tracers"; C:0x1803903B0 dispatches "INSTracer" (tracer type 2) with origin = the
// trace end, start = the shot start, entity = the owner, hitbox = particle index, flag 2 (first
// person shooter). The server broadcast skips the predicting shooter (te.cpp SuppressTE), whose
// client dispatches it during first-time prediction.
void CWeaponINSBase::DispatchINSTracer( CBasePlayer *pOwner, const Vector &vecStart, const Vector &vecEnd )
{
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pDef || !pOwner )
		return;
	CEffectData data;
	data.m_vOrigin = vecEnd;
	data.m_vStart = vecStart;
#ifdef CLIENT_DLL
	data.m_hEntity = pOwner->GetRefEHandle();
#else
	data.m_nEntIndex = pOwner->entindex();
#endif
	data.m_nHitBox = GetParticleSystemIndex( pDef->particleTracer.IsEmpty() ? "weapon_tracers" : pDef->particleTracer.Get() );
	data.m_fFlags = 2;
	CBroadcastRecipientFilter filter;
	DispatchEffect( "INSTracer", data, filter );
}

#ifdef CLIENT_DLL
// C:0x180269940 with the particle enabled (INSTracer, C:0x18026A230). The near-miss whiz sound
// it also plays for third-person shooters (C:0x180269C80) is not ported. The start moves to the
// viewmodel "muzzle" attachment for the local first-person shooter (C:0x1802C3A80 / vfunc +2760;
// the viewmodel muzzle index at VM+5452), else to the weapon's world "muzzle" (C:0x180398DD0).
// cl_tracers is read here; INS2 reads it in the shooter's FireBullets (C:0x1802D1E90).
static void INS2TracerCallback( const CEffectData &data )
{
	static ConVarRef r_drawtracers( "r_drawtracers" );
	static ConVarRef r_drawtracers_firstperson( "r_drawtracers_firstperson" );
	static ConVarRef cl_tracers( "cl_tracers" );
	if ( !C_BasePlayer::GetLocalPlayer() || !r_drawtracers.GetBool() || !cl_tracers.GetBool() )
		return;

	Vector vecStart = data.m_vStart;
	const Vector vecEnd = data.m_vOrigin;
	C_BasePlayer *pOwner = ToBasePlayer( data.GetEntity() );
	if ( pOwner && ( data.m_fFlags & 2 ) )
	{
		const bool bFirstPerson = pOwner == C_BasePlayer::GetLocalPlayer() && !input->CAM_IsThirdPerson();
		C_BaseViewModel *pViewModel = pOwner->GetViewModel( 0 );
		if ( bFirstPerson && pViewModel )
		{
			if ( !r_drawtracers_firstperson.GetBool() )
				return;
			const int iAttachment = pViewModel->LookupAttachment( "muzzle" );
			if ( iAttachment <= 0 )
				return;
			pViewModel->GetAttachment( iAttachment, vecStart );
		}
		else if ( C_BaseCombatWeapon *pWeapon = pOwner->GetActiveWeapon() )
		{
			const int iAttachment = pWeapon->LookupAttachment( "muzzle" );
			Vector vecMuzzle;
			if ( iAttachment > 0 && pWeapon->GetAttachment( iAttachment, vecMuzzle ) )
				vecStart = vecMuzzle;
		}
	}
	if ( data.m_nHitBox > 0 )
	{
		Vector vecDir = vecEnd - vecStart;
		VectorNormalize( vecDir );
		QAngle angDir;
		VectorAngles( vecDir, angDir );
		DispatchParticleEffect( data.m_nHitBox, vecStart, vecEnd, angDir );
	}
}
DECLARE_CLIENT_EFFECT( "INSTracer", INS2TracerCallback );
#endif

void CWeaponINSBase::Spawn()
{
	EnsureTheaterInitialized();
	Precache();
	BaseClass::Spawn();

	if ( m_Instance.pDef )
	{
		const char *pszWorld = m_Instance.pDef->worldModel.Get();
		if ( pszWorld && pszWorld[0] )
			SetModel( pszWorld );
	}

	SyncNetStateFromInstance();
	RebuildAttachments();

#ifdef GAME_DLL
	SpawnAttachedWeaponIfNeeded();

	const char *pszWModel = ( m_Instance.pDef && !m_Instance.pDef->worldModel.IsEmpty() )
		? m_Instance.pDef->worldModel.Get() : "(none)";
	const int nModelIdx = GetModelIndex();
	Msg( "[L4I2] Spawn %s clip=%d mags=%d upgrades=%d worldmodel=%s modelidx=%d(%s)\n",
		GetClassname(),
		m_Instance.magState.nCurrentMagRounds,
		m_Instance.magState.GetReserveMagCount(),
		m_Instance.upgrades.Count(),
		pszWModel,
		nModelIdx,
		( nModelIdx > 0 ) ? "valid" : "INVALID" );
#endif
}

void CWeaponINSBase::UpdateOnRemove()
{
	DestroyAttachments();
	BaseClass::UpdateOnRemove();
}

const char *CWeaponINSBase::GetViewModel( int viewmodelindex ) const
{
	if ( m_Instance.pDef && !m_Instance.pDef->viewModel.IsEmpty() )
		return m_Instance.pDef->viewModel.Get();
	return BaseClass::GetViewModel( viewmodelindex );
}

const char *CWeaponINSBase::GetWorldModel() const
{
	if ( m_Instance.pDef && !m_Instance.pDef->worldModel.IsEmpty() )
		return m_Instance.pDef->worldModel.Get();
	return BaseClass::GetWorldModel();
}

int CWeaponINSBase::GetSlot() const
{
	if ( !m_Instance.pDef )
		return 0;
	const char *pszSlot = m_Instance.pDef->weaponSlot.Get();
	if ( Q_stricmp( pszSlot, "primary" ) == 0 )
		return 0;
	if ( Q_stricmp( pszSlot, "secondary" ) == 0 )
		return 1;
	// Deviation (user request, 2026-11-28): melee weapons use the L4D2 medkit slot (medical
	// items are removed), so a melee weapon and a pistol are carried together.
	if ( Q_stricmp( pszSlot, "melee" ) == 0 )
		return 3;
	if ( Q_stricmp( pszSlot, "explosive" ) == 0 )
		return 2;
	return 0;
}

bool CWeaponINSBase::HasAnyAmmo()
{
	if ( m_Instance.pDef && Q_stricmp( m_Instance.pDef->weaponSlot.Get(), "melee" ) == 0 )
		return true;
	return ( m_iINSClip > 0 ) || m_bINSChambered || ( m_iINSReserveMags > 0 );
}

bool CWeaponINSBase::HasPrimaryAmmo()
{
	return HasAnyAmmo();
}

float CWeaponINSBase::GetActivityDurationSafe( Activity act, float flSpeed )
{
	// Derive timing from sequence duration on viewmodel/weapon; never fabricate arbitrary constants.
	float flDur = 0.0f;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( pOwner )
	{
		CBaseViewModel *pVM = pOwner->GetViewModel();
		if ( pVM )
		{
			int seq = pVM->SelectWeightedSequence( act );
			if ( seq >= 0 )
				flDur = pVM->SequenceDuration( seq );
		}
	}
	if ( flDur <= 0.0f )
	{
		int seq = SelectWeightedSequence( act );
		if ( seq >= 0 )
			flDur = SequenceDuration( seq );
	}
	const float flRate = ( flSpeed > 0.01f ) ? flSpeed : 1.0f;
	return ( flDur > 0.0f ) ? ( flDur / flRate ) : 0.0f;
}

bool CWeaponINSBase::Deploy()
{
	EnsureTheaterInitialized();
	m_bIronsighted = false;
	m_bBipodDeployed = false;
	m_bFocusing = false;
	m_bINSReloading = false;
	m_iBurstShotsRemaining = 0;

	const float flDrawSpeed = m_Instance.pDef ? m_Instance.pDef->flDrawSpeed : 1.0f;
	bool bRet = DefaultDeploy( (char *)GetViewModel(), (char *)GetWorldModel(), ACT_VM_DRAW, (char *)GetAnimPrefix() );
	if ( bRet )
	{
		float flDur = GetActivityDurationSafe( ACT_VM_DRAW, flDrawSpeed );
		if ( flDur > 0.0f )
		{
			m_flNextPrimaryAttack = gpGlobals->curtime + flDur;
			m_flNextSecondaryAttack = gpGlobals->curtime + flDur;
		}
		RebuildAttachments();
	}
	return bRet;
}

bool CWeaponINSBase::Holster( CBaseCombatWeapon *pSwitchingTo )
{
	SetIronsights( false );
	SetBipod( false );
	m_bINSReloading = false;
	m_iBurstShotsRemaining = 0;
	return BaseClass::Holster( pSwitchingTo );
}

bool CWeaponINSBase::CanIronsight() const
{
	if ( m_bINSReloading )
		return false;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner )
		return false;
	if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
	{
		if ( pShared->IsSprinting() )
			return false;
	}
	return true;
}

void CWeaponINSBase::SetIronsights( bool bEnabled )
{
	if ( bEnabled && !CanIronsight() )
		bEnabled = false;
	if ( m_bIronsighted == bEnabled )
		return;

	// S:0x1803ACD00: restart the countdown (S:0x18035CD40, end = start + duration). While the
	// previous transition still runs (S:0x180356C50: now <= end) the start is backdated by the
	// unfinished part r * T so the fraction continues instead of jumping; T is the weapon time
	// and the duration T / product of the installed upgrades' ads_in/out_speed.
	const float flNow = gpGlobals->curtime;
	const float flEnd = m_flIronsightTransStart + m_flIronsightTransDuration;
	const float flTime = GetIronsightTransitionTime( bEnabled );
	float flSpeed = 1.0f;
	for ( int i = 0; i < m_Instance.upgrades.Count(); ++i )
		flSpeed *= bEnabled ? m_Instance.upgrades[i]->flAdsInSpeed : m_Instance.upgrades[i]->flAdsOutSpeed;
	float flStart = flNow;
	if ( flNow <= flEnd && m_flIronsightTransDuration > 0.0f )
		flStart -= clamp( ( flEnd - flNow ) / m_flIronsightTransDuration, 0.0f, 1.0f ) * flTime;
	m_flIronsightTransStart = flStart;
	m_flIronsightTransDuration = ( flSpeed > 0.0f ) ? flTime / flSpeed : flTime;
	m_bIronsighted = bEnabled;
	if ( !bEnabled )
		m_bFocusing = false;

	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( pOwner )
		if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
		{
			if ( bEnabled )
				pShared->AddPlayerFlag( INS_PL_IRONSIGHT );
			else
			{
				pShared->RemovePlayerFlag( INS_PL_IRONSIGHT );
				pShared->RemovePlayerFlag( INS_PL_FOCUSING );
			}
		}

	// S:0x1803ACD00: "Universal.BeginADS" / "Universal.EndADS", then the idle for the new state.
	PlayOwnerSound( bEnabled ? "Universal.BeginADS" : "Universal.EndADS" );
	if ( !m_bINSReloading )
		m_flTimeWeaponIdle = gpGlobals->curtime;
}

void CWeaponINSBase::DoOwnerAnimEvent( PlayerAnimEvent_t event )
{
#ifdef GAME_DLL
	// CCSPlayer::SetAnimation is an empty stub in L4D2; INS events go straight to the
	// player's animstate (CINSPlayerAnimState::DoAnimationEvent), whose gesture is networked
	// by CTerrorPlayerAnimState::OnGestureStarted (m_NetGesture*).
	CTerrorPlayer *pPlayer = dynamic_cast<CTerrorPlayer *>( GetOwner() );
	if ( pPlayer && pPlayer->GetTerrorAnimState() )
		pPlayer->GetTerrorAnimState()->DoAnimationEvent( event, 0 );
#endif
}

#ifdef CLIENT_DLL
// Held L4D2 weapons draw through C_CombatWeaponClone, so the weapon entity's own
// DoAnimationEvents (the stock parity consumer) never runs. The shooter's predicted
// DoMuzzleFlash and, for everyone else, the networked parity in OnDataChanged trigger it.
void CWeaponINSBase::DoMuzzleFlash()
{
	BaseClass::DoMuzzleFlash();
	if ( prediction->InPrediction() && !prediction->IsFirstTimePredicted() )
		return;
	DisableMuzzleFlash();
	ProcessMuzzleFlashEvent();
}

void CWeaponINSBase::ProcessMuzzleFlashEvent()
{
	// C:0x1802C50A0: unless the weapon world model draws and the owner is in a third-person
	// view, a drawing viewmodel (or none) means the first-person AE_MUZZLEFLASH path owns it.
	C_BasePlayer *pOwner = ToBasePlayer( GetOwner() );
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pOwner || !pDef || pOwner->GetActiveWeapon() != this )
		return;
	const bool bThirdPerson = pOwner->GetPlayerViewType() == C_BasePlayer::PLAYER_VIEW_THIRD_PERSON;
	if ( !( ShouldDrawWeapon() && bThirdPerson ) )
	{
		C_BaseViewModel *pVM = pOwner->GetViewModel( 0 );
		if ( !pVM || pVM->ShouldDraw() )
			return;
	}
	if ( engine->IsPlayingDemo() )
		return;
	// Silenced without a barrel-upgrade particle override → no flash (C:0x18039AC70).
	if ( m_Instance.HasSilencer() || pDef->particleMuzzle3rd.IsEmpty() )
		return;
	// CBaseCombatWeapon::GetAttachment resolves through the rendering clone.
	const int iAttachment = LookupAttachment( "muzzle" );
	if ( iAttachment > 0 )
		DispatchParticleEffect( pDef->particleMuzzle3rd.Get(), PATTACH_POINT_FOLLOW, this, iAttachment );
}
#endif

void CWeaponINSBase::PlayOwnerSound( const char *pszSound )
{
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner || !pszSound || !pszSound[0] )
		return;
	CPASAttenuationFilter filter( pOwner, pszSound );
	filter.UsePredictionRules();
	EmitSound( filter, pOwner->entindex(), pszSound );
}

const INSWeaponUpgradeDef_t *CWeaponINSBase::GetUpgradeInSlot( const char *pszSlot ) const
{
	for ( int i = 0; i < m_Instance.upgrades.Count(); ++i )
	{
		if ( m_Instance.upgrades[i] && Q_stricmp( m_Instance.upgrades[i]->upgradeSlot.Get(), pszSlot ) == 0 )
			return m_Instance.upgrades[i];
	}
	return NULL;
}

// C:0x1803A7750: each weapon-filtered entry with a "Gesture" (re)assigns the slot's layer,
// so the last applicable one is used. INS2 walks a symbol-keyed map (S:0x1804753C0); theater
// order is used here (only differs if an upgrade has several gestures for one weapon).
const char *CWeaponINSBase::GetUpgradeGesture( const INSWeaponUpgradeDef_t *pUpg ) const
{
	const char *pszGesture = "";
	if ( !pUpg || !m_Instance.pDef )
		return pszGesture;
	for ( int i = 0; i < pUpg->vmAttachments.Count(); ++i )
	{
		const INSUpgradeAttachment_t &att = pUpg->vmAttachments[i];
		if ( !att.gesture.IsEmpty() && att.AppliesToWeapon( m_Instance.pDef->name.Get() ) )
			pszGesture = att.gesture.Get();
	}
	return pszGesture;
}

// C:0x180397D60: optic upgrade (slot 0) fov_wpn_scope (int, upgrade +780) when > 0, else the
// weapon definition's fov_wpn_scope. Not ported: INS2 first walks from an attached underbarrel
// weapon (weapon+22588) to its parent weapon.
float CWeaponINSBase::GetScopeFOV() const
{
	const INSWeaponUpgradeDef_t *pOptic = GetUpgradeInSlot( "optics" );
	if ( pOptic && pOptic->nFovWpnScopeOverride > 0 )
		return (float)pOptic->nFovWpnScopeOverride;
	return m_Instance.pDef ? m_Instance.pDef->flFovWpnScope : 0.0f;
}

// S:0x1803A97F0 → S:0x1803A64A0: freeaim distance blended from freeaim_distance_ads (ADS) to
// freeaim_distance (hip) by 1 - the ironsight fraction (S:0x1803551A0), times each upgrade's
// freeaim_distance_frac; while ironsighted it applies only with freeaim_ads or before the ADS
// countdown ends (S:0x180356C50).
bool CWeaponINSBase::IsFreeAimShotEnabled() const
{
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pDef )
		return false;
	const float flHipFrac = clamp( 1.0f - ComputeIronsightFraction( gpGlobals->curtime ), 0.0f, 1.0f );
	float flDistance = ( pDef->flFreeaimDistance - pDef->flFreeaimDistanceAds ) * flHipFrac + pDef->flFreeaimDistanceAds;
	for ( int i = 0; i < m_Instance.upgrades.Count(); ++i )
	{
		if ( m_Instance.upgrades[i] )
			flDistance *= m_Instance.upgrades[i]->flFreeaimDistanceFrac;
	}
	if ( flDistance <= 0.0f )
		return false;
	return pDef->bFreeaimAds || !m_bIronsighted ||
		gpGlobals->curtime <= m_flIronsightTransStart + m_flIronsightTransDuration;
}

void CWeaponINSBase::GetINSShootPosition( CBasePlayer *pOwner, Vector &vecSrc, QAngle &angShoot ) const
{
	vecSrc = pOwner->Weapon_ShootPosition();
	// S:0x1803A5010 (a4 = 0): bots (FL_FAKECLIENT, S:0x18035BE70) keep the eye path. The weapon
	// aim is the command's muzzle data (server: stored per command, S:0x1801B9DF0); the client
	// outside a predicted command reads its aim cache. The origin is used only within 76 units of
	// the shoot position.
	if ( ( IsFreeAimShotEnabled() || HasScope() ) && !( pOwner->GetFlags() & FL_FAKECLIENT ) )
	{
		const CUserCmd *pCmd = pOwner->GetCurrentUserCommand();
		Vector vecMuzzle;
		QAngle angMuzzle;
		if ( pCmd )
		{
			vecMuzzle = pCmd->m_vecINSMuzzle;
			angMuzzle = pCmd->m_angINSMuzzle;
		}
#ifdef CLIENT_DLL
		else if ( const CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
		{
			vecMuzzle = pShared->m_vecAimOrigin;
			angMuzzle = pShared->m_angAim;
		}
#endif
		else
		{
			angShoot = pOwner->EyeAngles() + pOwner->GetPunchAngle() + m_angSway;
			return;
		}
		if ( vecMuzzle.DistTo( vecSrc ) <= 76.0f )
			vecSrc = vecMuzzle;
		angShoot = angMuzzle;
		return;
	}
	// S:0x1803535F0: Weapon_ShootPosition, eye angles + aim punch + sway (S:0x18034F1A0).
	angShoot = pOwner->EyeAngles() + pOwner->GetPunchAngle() + m_angSway;
}

bool CWeaponINSBase::HasViewModelActivity( int iActivity )
{
	// S:0x1803A8A00: the activity exists on the current viewmodel model.
	if ( iActivity < 0 )
		return false;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	CBaseViewModel *pVM = pOwner ? pOwner->GetViewModel( m_nViewModelIndex ) : NULL;
	return pVM && pVM->SelectWeightedSequence( (Activity)iActivity ) >= 0;
}

static int INS2_Act( const char *pszName )
{
	return ActivityList_IndexForName( pszName );
}

int CWeaponINSBase::TranslateINSViewModelActivity( int iActivity )
{
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	CINSPlayerShared *pShared = pOwner ? INS2_GetPlayerShared( pOwner ) : NULL;

	// Ironsight variants of the hip activities (INS2 viewmodels: ACT_VM_ISHOOT etc.).
	if ( m_bIronsighted )
	{
		int iIron = -1;
		if ( iActivity == ACT_VM_PRIMARYATTACK )
			iIron = INS2_Act( "ACT_VM_ISHOOT" );
		else if ( iActivity == INS2_Act( "ACT_VM_DRYFIRE" ) )
			iIron = INS2_Act( "ACT_VM_ISHOOTDRY" );
		else if ( iActivity == INS2_Act( "ACT_VM_FIREMODE" ) )
			iIron = INS2_Act( "ACT_VM_IFIREMODE" );
		if ( HasViewModelActivity( iIron ) )
			iActivity = iIron;
	}

	// S:0x1803AECB0: ACT_VM_IDLE has prone / crouch variants.
	if ( iActivity == ACT_VM_IDLE && pOwner && pShared )
	{
		const int iProne = INS2_Act( "ACT_VM_IDLE_PRONE" );
		const int iCrouch = INS2_Act( "ACT_VM_IDLE_CROUCH" );
		if ( pShared->IsProne() )
		{
			if ( HasViewModelActivity( iProne ) )
				return iProne;
		}
		else if ( ( pOwner->GetFlags() & FL_DUCKING ) && HasViewModelActivity( iCrouch ) )
		{
			return iCrouch;
		}
	}

	// S:0x1803AECB0: "%s%s" activity name + ActSuffix (e.g. _FOREGRIP, _GL). Only the
	// underbarrel upgrade (slot 6, S:0x1806CBD50) is consulted; its weapon-filtered entries
	// (C:0x18031AC90) are walked in order and the first existing suffixed activity wins.
	const char *pszActName = ActivityList_NameForIndex( iActivity );
	const INSWeaponUpgradeDef_t *pUnder = GetUpgradeInSlot( "underbarrel" );
	if ( pszActName && pUnder )
	{
		for ( int i = 0; i < pUnder->vmAttachments.Count(); ++i )
		{
			const INSUpgradeAttachment_t &att = pUnder->vmAttachments[i];
			if ( att.actSuffix.IsEmpty() || !att.AppliesToWeapon( m_Instance.pDef->name.Get() ) )
				continue;
			const int iSuffixed = INS2_Act( CFmtStr( "%s%s", pszActName, att.actSuffix.Get() ) );
			if ( HasViewModelActivity( iSuffixed ) )
				return iSuffixed;
		}
	}
	return iActivity;
}

bool CWeaponINSBase::SendWeaponAnim( int iActivity )
{
	// The viewmodel plays at m_flINSNextAnimRate (PlayINSActivity's rate, e.g. the reload speed),
	// every other activity at 1x: a sped-up stage whose animation stayed at 1x ran its next stage
	// before the animation finished (revolver per-round inserts broke).
	const float flRate = m_flINSNextAnimRate;
	m_flINSNextAnimRate = 1.0f;
	if ( !BaseClass::SendWeaponAnim( TranslateINSViewModelActivity( iActivity ) ) )
		return false;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( CBaseViewModel *pVM = pOwner ? pOwner->GetViewModel( m_nViewModelIndex ) : NULL )
		pVM->SetPlaybackRate( flRate );
	// The base idles after the 1x duration: a sped-up end stage (2x revolver reload end) held its
	// last frame until then. Idle after duration / rate, as S:0x18039C760 does for the cycle.
	if ( flRate != 1.0f && m_flTimeWeaponIdle > gpGlobals->curtime )
		m_flTimeWeaponIdle = gpGlobals->curtime + ( m_flTimeWeaponIdle - gpGlobals->curtime ) / flRate;
	return true;
}

int CWeaponINSBase::GetINSIdleActivity()
{
	// S:0x1803A9690: empty = no clip round and nothing chambered on a closed bolt.
	const bool bEmpty = IsINSEmpty() && m_Instance.pDef && Q_stricmp( m_Instance.pDef->weaponSlot.Get(), "melee" ) != 0;
	// S:0x1803A5D20 (state 4 → crawl, state 2 → sprint) / S:0x1803A5970 / S:0x1803A7B80
	if ( m_iINSWeaponState == 4 )
	{
		const int iCrawlEmpty = INS2_Act( "ACT_VM_CRAWL_EMPTY" );
		if ( bEmpty && HasViewModelActivity( iCrawlEmpty ) )
			return iCrawlEmpty;
		const int iCrawl = INS2_Act( "ACT_VM_CRAWL" );
		if ( HasViewModelActivity( iCrawl ) )
			return iCrawl;
	}
	else if ( m_iINSWeaponState == 2 )
	{
		const int iSprintEmpty = INS2_Act( "ACT_VM_SPRINT_EMPTY" );
		if ( bEmpty && HasViewModelActivity( iSprintEmpty ) )
			return iSprintEmpty;
		const int iSprint = INS2_Act( "ACT_VM_SPRINT" );
		if ( HasViewModelActivity( iSprint ) )
			return iSprint;
	}
	// S:0x1803A5740 → S:0x1803A7F70 (empty) / S:0x1803A6CD0 (ready)
	if ( bEmpty )
	{
		const int iEmpty = INS2_Act( m_bIronsighted ? "ACT_VM_IIDLE_EMPTY" : "ACT_VM_IDLE_EMPTY" );
		if ( HasViewModelActivity( iEmpty ) )
			return iEmpty;
	}
	if ( m_bIronsighted )
	{
		const int iIIdle = INS2_Act( "ACT_VM_IIDLE" );
		if ( HasViewModelActivity( iIIdle ) )
			return iIIdle;
	}
	return ACT_VM_IDLE;
}

int CWeaponINSBase::ComputeINSWeaponState() const
{
	// S:0x1803A5B80 (subset): 2 = sprinting, 4 = crawling while prone, 0 = ready.
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	CINSPlayerShared *pShared = pOwner ? INS2_GetPlayerShared( pOwner ) : NULL;
	if ( !pShared )
		return 0;
	if ( pShared->IsSprinting() )
		return 2;
	if ( pShared->IsProne() && pOwner->GetAbsVelocity().Length2DSqr() > 1.0f )
		return 4;
	return 0;
}

// C:0x1803A3FD0 phase mapping: the first "up" fraction of the cycle covers [0, pi),
// the rest [pi, 2pi).
static float INS2_BobPhase( float flFrac, float flUp )
{
	if ( flFrac < flUp )
		return flFrac * M_PI_F / flUp;
	return ( flFrac - flUp ) * M_PI_F / ( 1.0f - flUp ) + M_PI_F;
}

void CWeaponINSBase::CalcINSViewModelView( CBasePlayer *pOwner, Vector &origin, QAngle &angles )
{
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pOwner || !pDef )
		return;
	const QAngle angEye = angles; // C:0x1803A8D80 passes the unmodified eye angles to C:0x1803A4F30

	// C:0x1803A3FD0 (procedural bob; cl_vm_move_x C:0x1800308B0 defaults to "0", so the
	// pose-parameter path C:0x1803A3C60 is not used).
	const float flCycle = pDef->flViewBobCycle;
	if ( gpGlobals->frametime != 0.0f && flCycle > 0.0f )
	{
		const float flDt = gpGlobals->curtime - m_flVMBobLastTime;
		const float flMaxDelta = MAX( flDt * 640.0f, 0.0f );
		const Vector vecVel = pOwner->GetAbsVelocity();
		float flSpeed = sqrtf( vecVel.x * vecVel.x + vecVel.y * vecVel.y );
		flSpeed = clamp( flSpeed, m_flVMBobSpeed - flMaxDelta, m_flVMBobSpeed + flMaxDelta );
		flSpeed = clamp( flSpeed, -320.0f, 320.0f );
		m_flVMBobSpeed = flSpeed;
		m_flVMBobTime += flDt * ( flSpeed * 0.003125f );
		m_flVMBobLastTime = gpGlobals->curtime;

		const float flUp = pDef->flViewBobUp;
		float flVert = pDef->flViewBobVert;
		float flLat = pDef->flViewBobLat;
		const float flIron = GetRenderIronsightFraction();
		const float flScale = pOwner->GetGroundEntity() ? 0.00625f : 0.00125f;

		const float flFrac = ( m_flVMBobTime - (float)(int)( ( 1.0f / flCycle ) * m_flVMBobTime ) * flCycle ) * ( 1.0f / flCycle );
		const float flPhase = INS2_BobPhase( flFrac, flUp );
		if ( m_bIronsighted )
			flVert *= ( 1.0f - flIron * 0.75f );
		const float flVertAmp = flVert * flScale * flSpeed;
		m_flVMBobVert = clamp( sinf( flPhase ) * flVertAmp * 0.7f + flVertAmp * 0.3f, -8.0f, 4.0f );

		const float flFrac2 = ( m_flVMBobTime - (float)(int)( ( 1.0f / flCycle ) * m_flVMBobTime * 2.0f ) * flCycle * 2.0f ) / ( flCycle * 2.0f );
		const float flPhase2 = INS2_BobPhase( flFrac2, flUp );
		if ( m_bIronsighted )
			flLat *= ( 1.0f - flIron * 0.75f );
		const float flLatAmp = flLat * flScale * flSpeed;
		m_flVMBobLat = clamp( sinf( flPhase2 ) * flLatAmp * 0.7f + flLatAmp * 0.3f, -8.0f, 4.0f );
	}

	Vector vecForward, vecRight;
	AngleVectors( angles, &vecForward, &vecRight, NULL );
	origin += vecForward * ( m_flVMBobVert * 0.4f );
	origin.z += m_flVMBobVert * 0.1f;
	angles.z += m_flVMBobVert * 0.5f;
	angles.x -= m_flVMBobVert * 0.4f;
	angles.y -= m_flVMBobLat * 0.3f;
	origin += vecRight * ( m_flVMBobLat * 0.2f );

#ifdef CLIENT_DLL
	// C:0x1803A4B30 (cl_vm_sway_interp > 0): the current viewmodel angles are recorded in an
	// interpolated history (NoteChanged/Interpolate at curtime with cl_vm_sway_interp as the
	// interpolation amount); the forward vector of (current - lagged) angles, scaled from
	// ViewSwayScale to ViewSwayIronSightScale by the ADS fraction and clamped to ViewMaxSway,
	// is added to the origin in the current basis.
	const float flSwayInterp = cl_vm_sway_interp.GetFloat();
	if ( flSwayInterp > 0.0f )
	{
		if ( gpGlobals->frametime != 0.0f )
		{
			Vector vecFwd, vecRgt, vecUpv;
			AngleVectors( angles, &vecFwd, &vecRgt, &vecUpv );
			m_vecVMSwayAngles.Init( angles.x, angles.y, angles.z );
			m_iv_vecVMSwayAngles.NoteChanged( gpGlobals->curtime, flSwayInterp, false );
			m_iv_vecVMSwayAngles.Interpolate( gpGlobals->curtime, flSwayInterp );
			const QAngle angDelta( angles.x - m_vecVMSwayAngles.x, angles.y - m_vecVMSwayAngles.y, angles.z - m_vecVMSwayAngles.z );
			Vector vecDeltaFwd;
			AngleVectors( angDelta, &vecDeltaFwd );
			const float flScale = ( pDef->flViewSwayIronSightScale - pDef->flViewSwayScale ) * GetRenderIronsightFraction() + pDef->flViewSwayScale;
			m_vecVMSwayOffset = vecFwd * ( ( 1.0f - vecDeltaFwd.x ) * flScale ) + vecRgt * ( vecDeltaFwd.y * flScale ) + vecUpv * ( -vecDeltaFwd.z * flScale );
			const float flMax = pDef->flViewMaxSway;
			if ( m_vecVMSwayOffset.LengthSqr() > flMax * flMax )
				m_vecVMSwayOffset *= flMax / m_vecVMSwayOffset.Length();
		}
		origin += m_vecVMSwayOffset;
	}
#endif

	// C:0x1803A4F30: stance offsets ("x back, y left, z down") driven through a damped spring,
	// plus the lean offset stepped at LeanViewModelSpeedByWeight. Basis = eye angles.
	CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner );
	Vector vecEyeFwd, vecEyeRight, vecEyeUp;
	AngleVectors( angEye, &vecEyeFwd, &vecEyeRight, &vecEyeUp );
	if ( gpGlobals->frametime != 0.0f && pShared )
	{
		const float flDt = clamp( gpGlobals->frametime, 0.01f, 1.0f );
		Vector vecOffset = vec3_origin;
		Vector vecLeanTarget = vec3_origin;
		if ( !pShared->IsIronsighted() ) // shared+828 bit 0 → no offsets while ADS
		{
			const int nStance = pShared->GetCurrentStance();
			// INS2 lean (player+11940) is positive to the left; CINSPlayerShared::m_flLean is the opposite.
			const float flLean = ( nStance != STANCE_PRONE ) ? -pShared->GetLean() : 0.0f;
			if ( flLean > 0.0f )
				vecLeanTarget = pDef->vecVMOffsetLeanLeft * flLean;
			else if ( flLean < 0.0f )
				vecLeanTarget = pDef->vecVMOffsetLeanRight * -flLean;

			const Vector *pMove = NULL;
			if ( nStance == STANCE_STAND )
			{
				vecOffset = pDef->vecVMOffsetStand;
				pMove = &pDef->vecVMOffsetStandMove;
			}
			else if ( nStance == STANCE_CROUCH )
			{
				vecOffset = pDef->vecVMOffsetCrouch;
				pMove = &pDef->vecVMOffsetCrouchMove;
			}
			else if ( nStance == STANCE_PRONE )
			{
				vecOffset = pDef->vecVMOffsetProne;
				pMove = &pDef->vecVMOffsetProneMove;
			}

			const Vector vecVel = pOwner->GetAbsVelocity();
			const float flSpeed = vecVel.Length();
			const float flMaxSpeed = pOwner->MaxSpeed();
			if ( flSpeed > 1.0f && pMove && flMaxSpeed > 0.0f )
			{
				Vector vecFwd, vecRight, vecUp;
				pOwner->EyeVectors( &vecFwd, &vecRight, &vecUp );
				const Vector vecDir = vecVel / flSpeed;
				const float flScale = flSpeed / flMaxSpeed;
				vecOffset.x += DotProduct( vecFwd, vecDir ) * flScale * pMove->x;
				vecOffset.y += DotProduct( vecRight, vecDir ) * flScale * pMove->y;
				vecOffset.z += DotProduct( vecUp, vecDir ) * flScale * pMove->z;
			}
		}
		const Vector vecTarget = -( vecEyeFwd * vecOffset.x + vecEyeRight * vecOffset.y + vecEyeUp * vecOffset.z );

		const Vector vecDelta = m_vecVMSpringPos - vecTarget;
		const float flDist = vecDelta.Length();
		const float flVelSqr = m_vecVMSpringVel.LengthSqr();
		if ( flDist >= 0.001f || flVelSqr >= 0.000001f )
		{
			const Vector vecDir = ( flDist > 0.001f ) ? vecDelta / flDist : vec3_origin;
			const float f = GetRenderIronsightFraction();
			const float k = ( pDef->flViewOffsetSpringSights - pDef->flViewOffsetSpring ) * f + pDef->flViewOffsetSpring;
			const float c = ( pDef->flViewOffsetDampSights - pDef->flViewOffsetDamp ) * f + pDef->flViewOffsetDamp;
			const float flVisc = ( pDef->flViewOffsetViscousSights - pDef->flViewOffsetViscous ) * f + pDef->flViewOffsetViscous;
			const float flForce = -( DotProduct( vecDir, m_vecVMSpringVel ) * c + k * flDist );
			const Vector vecAccel = vecDir * flForce - m_vecVMSpringVel * flVisc;
			m_vecVMSpringPos += m_vecVMSpringVel * flDt;
			m_vecVMSpringVel += vecAccel * flDt;
			if ( flVelSqr > 1000000.0f )
				m_vecVMSpringVel *= 1000.0f / sqrtf( flVelSqr );
		}

		const float flLeanStep = INSTheater()->GetPlayerSettings().leanViewModelSpeedByWeight.Evaluate( pShared->GetCarryWeight(), 0.0f ) * flDt;
		for ( int i = 0; i < 3; ++i )
			m_vecVMLeanOffset[i] = clamp( vecLeanTarget[i], m_vecVMLeanOffset[i] - flLeanStep, m_vecVMLeanOffset[i] + flLeanStep );
	}
	origin += m_vecVMSpringPos;
	origin -= vecEyeFwd * m_vecVMLeanOffset.x + vecEyeRight * m_vecVMLeanOffset.y + vecEyeUp * m_vecVMLeanOffset.z;

	// Weapon sway and freeaim (C:0x180393C00 applies the weapon's aim offsets). The client
	// freeaim angles accumulate per frame (INS2_ApplyFreeAimMouse, C:0x1802F7D70), so the drawn
	// offset uses them and the render-time ADS fraction directly instead of the tick-rate copy
	// made in ItemPostFrame (which stepped visibly between ticks and during the ADS blend).
	const QAngle angSway = GetSwayAngles();
#ifdef CLIENT_DLL
	// The deadzone itself shrinks with the ADS fraction (INS2_ApplyFreeAimMouse).
	const QAngle angFreeaim = INS2_GetClientFreeAimAngles();
	const Vector2D vecFreeaim( angFreeaim.y, angFreeaim.x );
#else
	const Vector2D vecFreeaim = GetFreeaimOffset();
#endif
	angles.x += angSway.x + vecFreeaim.y;
	angles.y += angSway.y + vecFreeaim.x;
	angles.z += angSway.z;
}

void CWeaponINSBase::UpdateINSWeaponState()
{
	const int iOld = m_iINSWeaponState;
	const int iNew = ComputeINSWeaponState();
	if ( iOld == iNew )
		return;
	m_iINSWeaponState = iNew;
	if ( iNew != 0 && m_bIronsighted )
		SetIronsights( false );
	// S:0x1803AA310: raise / lower sounds on weapon state changes.
	if ( iOld >= 1 && iOld <= 3 )
		PlayOwnerSound( "Universal.WeaponRaise" );
	else if ( iNew == 2 || iNew == 3 )
		PlayOwnerSound( "Universal.SprintWeaponLower" );
	else if ( iNew == 1 )
		PlayOwnerSound( "Universal.WeaponLower" );
	if ( !m_bINSReloading )
		m_flTimeWeaponIdle = gpGlobals->curtime;
}

bool CWeaponINSBase::CanDeployBipod() const
{
	// Ported from C_INSWeapon::CanDeployBipod (C:0x180393ed0):
	// Requires bipod upgrade/ability, grounded, not sprinting, and either prone or
	// a horizontal rest surface ahead with normal.z >= sv_bipod_min_dot.
	if ( !m_Instance.pDef || !m_Instance.HasBipod() )
		return false;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner || !( pOwner->GetFlags() & FL_ONGROUND ) )
		return false;

	if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
	{
		if ( pShared->IsSprinting() )
			return false;
		if ( pShared->IsProne() )
			return true;
	}

	Vector vecEye = pOwner->EyePosition();
	Vector vecForward;
	AngleVectors( pOwner->EyeAngles(), &vecForward );
	vecForward.z = 0.0f;
	if ( vecForward.NormalizeInPlace() < 0.01f )
		return false;

	const float flDist = m_Instance.pDef->flBipodPosition;
	const float flHeight = m_Instance.pDef->flBipodHeight;
	Vector vecStart = vecEye + vecForward * flDist;
	Vector vecEnd = vecStart - Vector( 0, 0, flHeight );

	trace_t tr;
	UTIL_TraceLine( vecStart, vecEnd, MASK_SOLID_BRUSHONLY, pOwner, COLLISION_GROUP_NONE, &tr );
	return ( tr.DidHit() && !tr.startsolid && tr.plane.normal.z >= sv_bipod_min_dot.GetFloat() );
}

void CWeaponINSBase::SetBipod( bool bEnabled )
{
	if ( bEnabled && !CanDeployBipod() )
		bEnabled = false;
	m_bBipodDeployed = bEnabled;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( pOwner )
		if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
		{
			if ( bEnabled )
				pShared->AddPlayerFlag( INS_PL_BIPOD );
			else
				pShared->RemovePlayerFlag( INS_PL_BIPOD );
		}
}

float CWeaponINSBase::GetIronsightTransitionTime( bool bEntering ) const
{
	// S:0x1803ACD00: uses theater ironsights.in_time / out_time when > 0;
	// otherwise falls back to the viewmodel sequence duration (no hardcoded 0.25f).
	if ( m_Instance.pDef )
	{
		float flTime = bEntering ? m_Instance.pDef->flIronsightInTime : m_Instance.pDef->flIronsightOutTime;
		if ( flTime > 0.0f )
			return flTime;
	}
	// Fallback to viewmodel sequence duration if theater left in_time/out_time unset (-1.0f)
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( pOwner )
	{
		if ( CBaseViewModel *pVM = pOwner->GetViewModel() )
		{
			float flDur = pVM->SequenceDuration( pVM->GetSequence() );
			if ( flDur > 0.0f )
				return flDur;
		}
	}
	return 0.0f;
}

float CWeaponINSBase::GetPlayerFOVOffset() const
{
	// No-PiP ADS + Focus FOV offset (C:0x1802C1CD0):
	// smoothstep(ironsightFrac) * fov_plr_ironsight + focusFrac * fov_plr_focus
	const float t = GetRenderIronsightFraction();
	const float flSmooth = t * t * ( 3.0f - 2.0f * t );
	float flIronsightDelta = m_Instance.GetIronsightFOVDelta() * flSmooth;
	float flFocusDelta = m_Instance.GetFocusFOVDelta() * m_flFocusFrac;
	return flIronsightDelta + flFocusDelta;
}

// Deviation (user request, 2026-11-28: "zoom too big overall"): the ADS / optic view zoom keeps
// this power of its magnification, tan( fov / 2 ) / tan( base / 2 ) -> that ratio ^ kADSZoomScale.
static const float kADSZoomScale = 0.6f;

static float INS2_ScaleZoomFOV( float flBaseFov, float flFov )
{
	if ( flBaseFov <= 0.0f || flFov <= 0.0f || flFov >= flBaseFov )
		return flFov;
	const float flHalfBase = tanf( DEG2RAD( flBaseFov ) * 0.5f );
	const float flRatio = tanf( DEG2RAD( flFov ) * 0.5f ) / flHalfBase;
	return RAD2DEG( 2.0f * atanf( flHalfBase * powf( flRatio, kADSZoomScale ) ) );
}

float CWeaponINSBase::GetPlayerFOV( float flBaseFov ) const
{
	// Deviation (user request, 2026-11-28): a magnified optic (fov_wpn_scope > 0, INS2's lens
	// image field of view, C:0x180397D60) zooms the whole view to that field of view while
	// aiming, with the same smoothstep as the ironsight offset; other weapons keep
	// C:0x1802C1CD0's offset. Both scaled by INS2_ScaleZoomFOV.
	const float flScopeFov = GetScopeFOV();
	if ( flScopeFov <= 0.0f )
		return INS2_ScaleZoomFOV( flBaseFov, flBaseFov + GetPlayerFOVOffset() );
	const float t = GetRenderIronsightFraction();
	const float flSmooth = t * t * ( 3.0f - 2.0f * t );
	return INS2_ScaleZoomFOV( flBaseFov, Lerp( flSmooth, flBaseFov + m_Instance.GetFocusFOVDelta() * m_flFocusFrac, flScopeFov ) );
}

float CWeaponINSBase::GetViewModelFOV() const
{
	// C:0x1802C29F0:
	//   fov = Lerp( focusFrac, def, focus )
	//   fov += ( ( iron * cl_ads_weapon_fov_scale ) - def ) * ironsightFrac * ( 1.0f - focusFrac )
	float flDef = m_Instance.GetViewModelFOVDefault();
	float flIron = m_Instance.GetViewModelFOVIronsight();
	float flFocus = m_Instance.GetViewModelFOVFocus();
	const float flIronFrac = GetRenderIronsightFraction();
	float flFov = flDef;
	if ( m_flFocusFrac > 0.0f )
		flFov = Lerp( m_flFocusFrac, flDef, flFocus );
	if ( flIronFrac > 0.0f )
	{
		float flIronDelta = ( flIron * cl_ads_weapon_fov_scale.GetFloat() ) - flDef;
		flFov += flIronDelta * flIronFrac * ( 1.0f - m_flFocusFrac );
	}
	return ( flFov > 0.0f ) ? flFov : 56.0f;
}

float CWeaponINSBase::GetViewModelFOVForView( float flBaseFov ) const
{
	// Deviation (user request, 2026-11-28): ADS scales the viewmodel FOV by the same rate as the
	// view's ironsight zoom (base + GetPlayerFOVOffset: fov_plr_ironsight, the optic's when it
	// sets one, and focus, scaled as the view by INS2_ScaleZoomFOV), e.g. view 90 -> 65 gives
	// viewmodel 65 -> 47.
	// A magnified optic's much stronger view zoom (GetPlayerFOV) is not applied to the viewmodel,
	// which would then fill the screen.
	const float flFov = GetViewModelFOV();
	if ( flBaseFov <= 0.0f )
		return flFov;
	return flFov * INS2_ScaleZoomFOV( flBaseFov, clamp( flBaseFov + GetPlayerFOVOffset(), 1.0f, 179.0f ) ) / flBaseFov;
}

// C:0x180262C60 returns 1.0 for a curve without points; every recoil curve is read at the
// owner's carry weight (an int at player+13240, C:0x1802E4A90).
static inline float INS2_RecoilCurve( const INSTheaterCurve_t &curve, float flWeight )
{
	return curve.Evaluate( flWeight, 1.0f );
}

// Approach zero by flStep (the inline pattern in C:0x1802EB1A0 / C:0x1802EB760).
static inline float INS2_ApproachZero( float flValue, float flStep )
{
	if ( -flValue > flStep )
		return flValue + flStep;
	if ( -flValue < -flStep )
		return flValue - flStep;
	return 0.0f;
}

// C_INSWeapon::CalculateRecoil (C:0x1803954A0). Deviations: the stance-transition blend
// (C:0x1802E5710 / C:0x1802E4850) and the bipod transition blend (C:0x1802E5610 /
// C:0x1802E33F0) are not ported (no stance/bipod transition timers): the current stance's
// curve and the deployed bipod curve are used. INS2's ironsight countdown (player-shared+920)
// is this weapon's m_flIronsightFrac. INS2 tests player flag 0x20 for focus (C:0x1802E6360);
// its writer is unlocated, the port uses m_bFocusing.
void CWeaponINSBase::CalculateRecoil()
{
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	CINSPlayerShared *pShared = pOwner ? INS2_GetPlayerShared( pOwner ) : NULL;
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pShared || !pDef )
		return;

	const float flWeight = (float)(int)pShared->GetCarryWeight();
	const float flBase = INS2_RecoilCurve( pDef->recoilBaseFracByWeight, flWeight );
	float flScale = flBase;

	// Leaning (C:0x1802E6450: stance != prone && lean direction set). INS2 reads
	// RecoilBaseFracByWeight (def+0x3F8) here; RecoilLeanFracByWeight (def+0x458) is unread.
	if ( !pShared->IsProne() && pShared->GetLeanType() != LEAN_NONE )
	{
		const float flLeanFrac = clamp( ( fabsf( pShared->GetLean() ) - 0.0099999998f ) * 1.010101f, 0.0f, 1.0f );
		flScale *= ( flBase - 1.0f ) * flLeanFrac + 1.0f;
	}

	// Moving (C:0x1802E66E0 -> C:0x1802634B0: |vx| >= 1 or |vy| >= 1), speed / 180.
	const Vector &vecVelocity = pOwner->GetAbsVelocity();
	if ( fabsf( vecVelocity.x ) >= 1.0f || fabsf( vecVelocity.y ) >= 1.0f )
	{
		const float flMoveFrac = clamp( vecVelocity.Length() * 0.0055555557f, 0.0f, 1.0f );
		flScale *= ( INS2_RecoilCurve( pDef->recoilMoveFracByWeight, flWeight ) - 1.0f ) * flMoveFrac + 1.0f;
	}

	// Stance curves def+0x498 / +0x4B8 / +0x4D8 indexed by the current stance.
	const INSTheaterCurve_t *pStanceCurves[3] = { &pDef->recoilStandFracByWeight, &pDef->recoilCrouchFracByWeight, &pDef->recoilProneFracByWeight };
	const int nStance = clamp( pShared->m_iCurrentStance, (int)STANCE_STAND, (int)STANCE_PRONE );
	flScale *= INS2_RecoilCurve( *pStanceCurves[nStance], flWeight );

	// Low stamina (player+12080 vs the max-stamina curve, C:0x1802E47E0 / C:0x1802E47F0).
	const float flStamina = pShared->GetStamina();
	const float flMaxStamina = pShared->GetMaxStamina();
	if ( flStamina < flMaxStamina )
	{
		float flLow = INS2_RecoilCurve( pDef->recoilLowStaminaFracByWeight, flWeight );
		if ( flMaxStamina == 0.0f )
		{
			if ( flStamina < 0.0f )
				flLow = 1.0f;
		}
		else
		{
			const float flFrac = clamp( ( flStamina - flMaxStamina ) / -flMaxStamina, 0.0f, 1.0f );
			flLow = ( flLow - 1.0f ) * flFrac + 1.0f;
		}
		flScale *= flLow;
	}

	const float flIronFrac = clamp( m_flIronsightFrac.Get(), 0.0f, 1.0f );
	if ( m_bIronsighted || flIronFrac > 0.0f )
	{
		flScale *= ( INS2_RecoilCurve( pDef->recoilIronsightFracByWeight, flWeight ) - 1.0f ) * flIronFrac + 1.0f;
		flScale *= ( pDef->flRecoilIronsightFrac - 1.0f ) * flIronFrac + 1.0f;
	}
	if ( m_bBipodDeployed )
		flScale *= INS2_RecoilCurve( pDef->recoilBipodFracByWeight, flWeight );
	if ( m_bFocusing )
		flScale *= pDef->flRecoilFocusFrac;

	// Upgrade loop (C:0x180395A30): the vertical scale takes upgrade def+0x364 and the lateral
	// scale def+0x368; the upgrade parser (C:0x18031CB18) stores recoil_lateral_frac at +0x364
	// and recoil_vertical_frac at +0x368. Roll starts at 1.0.
	float flVertScale = flScale * m_Instance.GetUpgradeRecoilLateralScale();
	float flLatScale = flScale * m_Instance.GetUpgradeRecoilVerticalScale();
	float flRollScale = m_Instance.GetUpgradeRecoilRollScale();
	const float flMax = INS2_RecoilCurve( pDef->recoilMaxFracByWeight, flWeight );
	flVertScale = clamp( flVertScale, 0.0f, flMax );
	flLatScale = clamp( flLatScale, 0.0f, flMax );
	flRollScale = clamp( flRollScale, 0.0f, flMax );

	// Ranges: lateral def+0x390, vertical +0x398, roll +0x3A0, aim punch +0x3A8 (parser C:0x18031841A..).
	const Vector vecRecoil(
		SharedRandomFloat( "INSRecoilVert", pDef->flRecoilVerticalMin, pDef->flRecoilVerticalMax ) * flVertScale,
		SharedRandomFloat( "INSRecoilLat", pDef->flRecoilLateralMin, pDef->flRecoilLateralMax ) * flLatScale,
		SharedRandomFloat( "INSRecoilRoll", pDef->flRecoilRollMin, pDef->flRecoilRollMax ) * flRollScale );
	const float flAimPunch = clamp( SharedRandomFloat( "INSAimPunch", pDef->flRecoilAimPunchMin, pDef->flRecoilAimPunchMax ), 0.0f, 1.0f );
	// flt_1805A4CE4 = -1.0, dword_180627B70 = -0.5. The offset's z (stack slot rsp+0x38) is not
	// written by CalculateRecoil; the port passes 0.
	const Vector vecOffset( SharedRandomFloat( "INSWeaponAimOffset", -1.0f, -0.5f ), 0.0f, 0.0f );
	ApplyRecoil( pOwner, pShared, vecRecoil, vecOffset, flAimPunch );
}

// C_INSPlayer::ApplyRecoil (C:0x1802E5760); vecRecoil = (vertical, lateral, roll).
// INS2 m_aimPunchAngle is m_vecPunchAngle, m_aimPunchAngleVel is m_vecPunchAngleVel.
// The third-person fractions (def+0x12E4 recoil_frac_aim, +0x12E8 / +0x12EC cam pitch / yaw)
// apply only when vfunc +2360 (C:0x1802E5640) is false (INS2 third-person mode, flag 0x1000);
// L4I2 views are first person. The controller fraction (def+0x3DC, C:0x180877D80 +120) is not
// applied: no controller input.
void CWeaponINSBase::ApplyRecoil( CBasePlayer *pOwner, CINSPlayerShared *pShared, const Vector &vecRecoil, const Vector &vecOffset, float flAimPunch )
{
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	float flVert = vecRecoil.x;
	float flLat = vecRecoil.y;
	float flOffsetX = vecOffset.x;
	float flOffsetY = vecOffset.y;
	if ( !pShared->IsProne() && pShared->GetLeanType() != LEAN_NONE )
	{
		// Rotate (lateral, vertical) by the lean roll: INS2 lean (player+11940, positive left =
		// -m_flLean) * lean_roll_offset_stance (player settings +0x2D8, parser C:0x180312597).
		const QAngle angRoll( 0.0f, 0.0f, -pShared->GetLean() * INSTheater()->GetPlayerSettings().flLeanRollOffsetStance );
		Vector vecUp, vecLeft;
		VectorRotate( Vector( 0.0f, 0.0f, 1.0f ), angRoll, vecUp );
		VectorRotate( Vector( 0.0f, -1.0f, 0.0f ), angRoll, vecLeft );
		flVert = vecRecoil.y * vecUp.y + vecRecoil.x * vecUp.z;
		flLat = vecRecoil.y * vecLeft.y + vecRecoil.x * vecLeft.z;
		flOffsetX = vecOffset.y * vecUp.y + vecOffset.x * vecUp.z;
		flOffsetY = vecOffset.y * vecLeft.y + vecOffset.x * vecLeft.z;
	}

	QAngle angPunch = pOwner->m_Local.m_vecPunchAngle.Get();
	float flCarried = pDef->flRecoilPunchAdditiveFactor * angPunch.x;
	if ( pDef->flRecoilPunchAdditiveMax > 0.0f && -flCarried > pDef->flRecoilPunchAdditiveMax )
		flCarried = -pDef->flRecoilPunchAdditiveMax;
	angPunch.x = clamp( flCarried - flVert * flAimPunch, -89.0f, 89.0f );
	angPunch.z = clamp( -vecRecoil.z, -8.0f, 8.0f );
	if ( angPunch != pOwner->m_Local.m_vecPunchAngle.Get() )
		pOwner->m_Local.m_vecPunchAngle = angPunch;

	QAngle angPunchVel = pOwner->m_Local.m_vecPunchAngleVel.Get();
	angPunchVel.x = clamp( angPunchVel.x - flOffsetX, -5.0f, 5.0f );
	angPunchVel.y = clamp( angPunchVel.y - flOffsetY, -8.0f, 8.0f );
	angPunchVel.z = clamp( angPunchVel.z - vecOffset.z, -8.0f, 8.0f );
	if ( angPunchVel != pOwner->m_Local.m_vecPunchAngleVel.Get() )
		pOwner->m_Local.m_vecPunchAngleVel = angPunchVel;

#ifdef CLIENT_DLL
	// off_18087AE50 +136 (CPrediction vtable C:0x180681018 -> C:0x1801E1B30), taken as
	// IsFirstTimePredicted [inference].
	if ( prediction->IsFirstTimePredicted() )
	{
		const float flCamFrac = 1.0f - flAimPunch;
		pShared->m_flRecoilPitchAccum = flCamFrac * flVert;
		pShared->m_flRecoilYawAccum = flCamFrac * flLat;
		if ( pOwner->IsBot() )
			pShared->m_flRecoilPitchAccum *= bot_recoil_multiplier.GetFloat();
		pShared->m_flRecoilKickTime = 0.1f;
		if ( !pDef->bRecoilReturnControllerOnly )
		{
			const bool bReturning = pShared->m_flRecoilReturnAccum > 0.0f;
			pShared->m_flRecoilReturnSpeed = (float)m_iRecoilShotsFired * pDef->flRecoilReturnSpeedPerShot + pDef->flRecoilReturnSpeed;
			pShared->m_flRecoilReturnFrac = pDef->flRecoilReturnFrac;
			if ( bReturning && pShared->m_flRecoilReturnStart <= 0.0f )
				pShared->m_flRecoilReturnStart = pDef->flRecoilReturnDelay + gpGlobals->curtime;
		}
	}
#endif

	// player+12212 (last shot time) and +12216 (shots fired) live on the weapon.
	m_flLastShotTime = gpGlobals->curtime;
	m_iRecoilShotsFired = m_iRecoilShotsFired + 1;
}

// C_INSPlayer recoil decay (C:0x1802EB1A0) with the rates of the given weapon, or INS2's
// no-weapon defaults (rest 18, roll rest 200, rest delay 0.1, shot reset 0).
static void INS2_DecayRecoilPunchWith( CBasePlayer *pPlayer, float flRestRate, float flRollRestRate, float flRestDelay, float flShotResetTime, float flLastShotTime, int nShots, bool *pbResetShots )
{
	const float flFrameTime = gpGlobals->frametime;
	QAngle angPunch = pPlayer->m_Local.m_vecPunchAngle.Get();
	QAngle angPunchVel = pPlayer->m_Local.m_vecPunchAngleVel.Get();

	const float flSinceShot = gpGlobals->curtime - flLastShotTime;
	if ( flSinceShot >= flRestDelay )
	{
		const float flMult = MAX( ( flSinceShot - flRestDelay ) * (float)nShots, 1.0f );
		const float flStep = flRestRate * flFrameTime * flMult;
		if ( angPunch.LengthSqr() > 0.0f )
			angPunch.x = INS2_ApproachZero( angPunch.x, flStep );
		if ( angPunchVel.LengthSqr() > 0.0f )
		{
			angPunchVel.x = INS2_ApproachZero( angPunchVel.x, flStep );
			angPunchVel.y = INS2_ApproachZero( angPunchVel.y, flStep );
		}
		if ( nShots > 0 && flSinceShot >= flShotResetTime + flRestDelay )
			*pbResetShots = true;
	}
	if ( fabsf( angPunch.z ) > 0.0f )
		angPunch.z = INS2_ApproachZero( angPunch.z, flRollRestRate * flFrameTime );
	if ( fabsf( angPunchVel.z ) > 0.0f )
		angPunchVel.z = INS2_ApproachZero( angPunchVel.z, flRestRate * flFrameTime );

	if ( angPunch != pPlayer->m_Local.m_vecPunchAngle.Get() )
		pPlayer->m_Local.m_vecPunchAngle = angPunch;
	if ( angPunchVel != pPlayer->m_Local.m_vecPunchAngleVel.Get() )
		pPlayer->m_Local.m_vecPunchAngleVel = angPunchVel;
}

void CWeaponINSBase::DecayOwnerRecoil( CBasePlayer *pOwner )
{
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	// C:0x180399240: rest_rate + min(shots, recoil_rest_max_shots if > 0) * additional_rest_per_shot once shots > 1.
	const int nShots = m_iRecoilShotsFired;
	float flRestRate = pDef->flRecoilRestRate;
	if ( nShots > 1 )
	{
		const int nCounted = ( pDef->nRecoilRestMaxShots <= 0 ) ? nShots : MIN( nShots, pDef->nRecoilRestMaxShots );
		flRestRate = (float)nCounted * pDef->flRecoilAdditionalRestPerShot + pDef->flRecoilRestRate;
	}
	bool bResetShots = false;
	INS2_DecayRecoilPunchWith( pOwner, flRestRate, pDef->flRecoilRollRestRate, pDef->flRecoilRestDelay,
		pDef->flRecoilShotResetTime, m_flLastShotTime, nShots, &bResetShots );
	if ( bResetShots )
		m_iRecoilShotsFired = 0;
}

void INS2_DecayRecoilPunch( CBasePlayer *pPlayer )
{
	if ( !pPlayer || gpGlobals->frametime == 0.0f )
		return;
	CWeaponINSBase *pWeapon = ToINSWeapon( pPlayer->GetActiveWeapon() );
	if ( pWeapon && pWeapon->GetINSDef() )
	{
		pWeapon->DecayOwnerRecoil( pPlayer );
		return;
	}
	// INS2's last-shot time and shot counter are player fields; without an INS weapon the
	// port has neither, so the decay runs as if the last shot is long past.
	bool bResetShots = false;
	INS2_DecayRecoilPunchWith( pPlayer, 18.0f, 200.0f, 0.1f, 0.0f, -FLT_MAX, 0, &bResetShots );
}

#ifdef CLIENT_DLL
// C:0x1802EB760. Kick: over 0.1 s the engine view pitch / yaw move by frac * accum per frame,
// frac = -((10t - 2) * 10t), t = min(kick time left, frametime). Return: after the return delay
// the pitch moves back by the return accumulation at the return speed. Not ported: the
// freeaim clamp while not ironsighted (engine vfuncs +160 / +168, def+0x3D4) and the
// byte_1809D7D40 gate (unidentified).
void INS2_UpdateRecoilViewKick( C_BasePlayer *pPlayer )
{
	CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer );
	if ( !pShared )
		return;
	const float flFrameTime = gpGlobals->frametime;
	if ( pShared->m_flRecoilKickTime > 0.0f )
	{
		QAngle angView;
		engine->GetViewAngles( angView );
		const float t = MIN( pShared->m_flRecoilKickTime, flFrameTime ) * 10.0f;
		const float flFrac = -( ( t - 2.0f ) * t );
		const float flPitch = flFrac * pShared->m_flRecoilPitchAccum;
		angView.x -= flPitch;
		angView.y -= flFrac * pShared->m_flRecoilYawAccum;
		pShared->m_flRecoilReturnAccum += flPitch * pShared->m_flRecoilReturnFrac;
		engine->SetViewAngles( angView );
		pShared->m_flRecoilKickTime -= flFrameTime;
	}

	const float flAccum = pShared->m_flRecoilReturnAccum;
	if ( fabsf( flAccum ) >= FLT_EPSILON && pShared->m_flRecoilReturnStart <= gpGlobals->curtime )
	{
		const float flNew = INS2_ApproachZero( flAccum, flFrameTime * pShared->m_flRecoilReturnSpeed );
		pShared->m_flRecoilReturnAccum = flNew;
		QAngle angView;
		engine->GetViewAngles( angView );
		angView.x -= flNew - flAccum;
		engine->SetViewAngles( angView );
		if ( fabsf( flNew ) < FLT_EPSILON && fabsf( pShared->m_flRecoilPitchAccum ) < FLT_EPSILON )
		{
			pShared->m_flRecoilReturnStart = -1.0f;
			pShared->m_flRecoilReturnAccum = 0.0f;
			pShared->m_flRecoilReturnSpeed = 0.0f;
		}
	}
}

// C:0x1802E0030: the eye origin moves by m_aimPunchAngleVel along the view axes
// (C:0x18040A140 forward / right / up of the view angles).
void INS2_ApplyRecoilViewOffset( C_BasePlayer *pPlayer, Vector &vecEye, const QAngle &angles )
{
	const QAngle &angOffset = pPlayer->m_Local.m_vecPunchAngleVel.Get();
	if ( angOffset.x * angOffset.x + angOffset.y * angOffset.y + angOffset.z * angOffset.z <= 0.0f )
		return;
	Vector vecForward, vecRight, vecUp;
	AngleVectors( angles, &vecForward, &vecRight, &vecUp );
	vecEye += vecForward * angOffset.x + vecRight * angOffset.y + vecUp * angOffset.z;
}
#endif

static float INS2_SwayNoiseHash( int n )
{
	// Exact 1D smoothed value-noise hash from C:0x1802EA9E0
	auto raw = []( int x ) -> float
	{
		int h = ( x * ( 15731 * x * x + 789221 ) - 771171059 ) & 0x7FFFFFFF;
		return 1.0f - (float)h * 9.3132257e-10f;
	};
	return raw( n - 1 ) * 0.25f + raw( n ) * 0.5f + raw( n + 1 ) * 0.25f;
}

static float INS2_SwayPerlin1D( float t )
{
	// Exact 4-octave (3 iterations, persistence=1.0f) 1D noise from C:0x1802E7060
	float flSum = 0.0f;
	float flFreq = 1.0f;
	for ( int i = 0; i < 3; ++i )
	{
		float x = t * flFreq;
		int xi = (int)x;
		float frac = x - (float)xi;
		flSum += INS2_SwayNoiseHash( xi ) * ( 1.0f - frac ) + INS2_SwayNoiseHash( xi + 1 ) * frac;
		flFreq *= 2.0f;
	}
	return flSum;
}

void CWeaponINSBase::UpdateSway( float flDt )
{
	// Ported from C_INSPlayer::UpdateSway (C:0x1802E9F50, run from C_INSPlayer::PostThink).
	// INS2 advances the sway only while prediction->InPrediction() && IsFirstTimePredicted()
	// (prediction vtable +128 / +136): re-predicted commands must not advance the sway clock,
	// or it runs once per unacknowledged command every frame (latency-dependent speed-up).
	if ( !m_Instance.pDef || flDt <= 0.0f )
		return;
#ifdef CLIENT_DLL
	if ( !prediction->InPrediction() || !prediction->IsFirstTimePredicted() )
		return;
#endif
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner )
		return;

	float flRadius = pDef->flSwayRadiusStandFrac;
	float flSpeed = m_Instance.GetUpgradeSwaySpeedScale();

	if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
	{
		if ( pShared->IsProne() )
			flRadius = pDef->flSwayRadiusProneFrac;
		else if ( pShared->IsCrouched() )
			flRadius = pDef->flSwayRadiusCrouchFrac;
		if ( pShared->GetLeanType() != LEAN_NONE )
			flRadius *= pDef->flSwayRadiusLeanFrac;
	}
	if ( m_bIronsighted )
	{
		flRadius *= ( ( pDef->flSwayRadiusIronsightFrac - 1.0f ) * m_flIronsightFrac ) + 1.0f;
		flSpeed  *= ( ( pDef->flSwaySpeedIronsightFrac  - 1.0f ) * m_flIronsightFrac ) + 1.0f;
	}
	if ( m_bBipodDeployed )
	{
		flRadius *= pDef->flSwayRadiusBipodFrac;
		flSpeed  *= pDef->flSwaySpeedBipodFrac;
	}
	if ( m_bFocusing )
	{
		flRadius *= pDef->flSwayAmountFocusFrac;
		flSpeed  *= pDef->flSwaySpeedFocusFrac;
	}
	flRadius *= m_Instance.GetUpgradeSwayRadiusScale();
	flRadius = clamp( flRadius, -10.0f, 10.0f );

	// Approach( flRadius, m_flSwayRadiusCur, sway_radius_interp_speed * flDt ) (C:0x1800DC7C0)
	const float flMaxDelta = pDef->flSwayRadiusInterpSpeed * flDt;
	if ( flRadius - m_flSwayRadiusCur > flMaxDelta )
		m_flSwayRadiusCur += flMaxDelta;
	else if ( flRadius - m_flSwayRadiusCur < -flMaxDelta )
		m_flSwayRadiusCur -= flMaxDelta;
	else
		m_flSwayRadiusCur = flRadius;

	m_flSwayTime += flDt * flSpeed;
	const float flPhase = m_flSwayTime * pDef->flSwaySpeed;

	// C:0x1802E9F50: sway_style == 0 (Lissajous: sin(2*phase)*r, sin(3*phase)*r) or 1 (Perlin noise)
	if ( pDef->nSwayStyle == 1 )
	{
		const float flAngle = ( INS2_SwayPerlin1D( flPhase ) + 1.0f ) * M_PI_F;
		m_angSway.x = clamp( cosf( flAngle ) * m_flSwayRadiusCur, -10.0f, 10.0f );
		m_angSway.y = clamp( sinf( flAngle ) * m_flSwayRadiusCur, -10.0f, 10.0f );
		m_angSway.z = 0.0f;
	}
	else
	{
		m_angSway.x = sinf( flPhase * 2.0f ) * m_flSwayRadiusCur;
		m_angSway.y = sinf( flPhase * 3.0f ) * m_flSwayRadiusCur;
		m_angSway.z = 0.0f;
	}
}

void CWeaponINSBase::UpdateFreeaim( float flDt )
{
	// Client freeaim is accumulated and clamped in INS2_ApplyFreeAimMouse (C:0x1802F7D70).
	// The effective deadzone radius scales by (1 - ironsightFrac) per C:0x180398080
	// (GetFreeaimDistance), applied to the accumulated angles in INS2_ApplyFreeAimMouse.
	(void)flDt;
#ifdef CLIENT_DLL
	QAngle angFA = INS2_GetClientFreeAimAngles();
	m_vecFreeaim.x = angFA.y;
	m_vecFreeaim.y = angFA.x;
#else
	m_vecFreeaim.Init();
#endif
}

// C:0x1802E3A90 / S:0x1803551A0: x = (end - t) / duration (duration 0 when end <= 0);
// ironsighted → 1 - clamp(x, 0, 1), otherwise clamp(x, 0, 1).
float CWeaponINSBase::ComputeIronsightFraction( float flTime ) const
{
	const float flEnd = m_flIronsightTransStart + m_flIronsightTransDuration;
	const float flDuration = ( flEnd > 0.0f ) ? m_flIronsightTransDuration.Get() : 0.0f;
	float x;
	if ( flDuration > 0.0f )
		x = clamp( ( flEnd - flTime ) / flDuration, 0.0f, 1.0f );
	else
		x = ( flEnd - flTime > 0.0f ) ? 1.0f : 0.0f;
	return m_bIronsighted ? 1.0f - x : x;
}

float CWeaponINSBase::GetRenderIronsightFraction() const
{
	float flTime = gpGlobals->curtime;
#ifdef CLIENT_DLL
	// C:0x1802E3A90: the local player (not in demo playback) evaluates at its final predicted
	// time plus the interpolation amount of one tick.
	C_BasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( pOwner && pOwner->IsLocalPlayer() && !engine->IsPlayingDemo() )
		flTime = pOwner->GetFinalPredictedTime() + gpGlobals->interpolation_amount * gpGlobals->interval_per_tick;
#endif
	return ComputeIronsightFraction( flTime );
}

void CWeaponINSBase::UpdateIronsightAndFocus( float flDt )
{
	if ( m_bIronsighted && !CanIronsight() )
		SetIronsights( false );

	m_flIronsightFrac = ComputeIronsightFraction( gpGlobals->curtime );

	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	bool bWantFocus = m_bIronsighted && pOwner && ( ( pOwner->m_nButtons & IN_INS_SPRINT ) != 0 );
	m_bFocusing = bWantFocus;
	if ( pOwner )
		if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
		{
			if ( bWantFocus )
				pShared->AddPlayerFlag( INS_PL_FOCUSING );
			else
				pShared->RemovePlayerFlag( INS_PL_FOCUSING );
		}

	// Focus transition rate = 3.030303f (1 / 0.33s) from C:0x1802E3720 (GetFocusFraction)
	const float flFocusRate = 3.030303f;
	if ( m_bFocusing )
		m_flFocusFrac = MIN( 1.0f, m_flFocusFrac + flDt * flFocusRate );
	else
		m_flFocusFrac = MAX( 0.0f, m_flFocusFrac - flDt * flFocusRate );
}

// IN_INS_FIREMODE travels in the usercmd (CUserCmd::m_nINSButtons, C:0x18019FB00 bit 12), so
// the server and the predicting client cycle the fire mode on the same command.
void CWeaponINSBase::HandleFireModeToggle()
{
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( pOwner && ( INS2_GetPlayerINSButtonsPressed( pOwner ) & IN_INS_FIREMODE ) )
	{
		m_Instance.CycleFireMode();
		SyncNetStateFromInstance();
	}
}

void CWeaponINSBase::ItemPostFrame()
{
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner )
		return;

	EnsureTheaterInitialized();
#ifdef CLIENT_DLL
	// Magazine/fire-mode state lives in m_Instance on the server; the predicting client
	// starts each command from the (predicted) networked values, so re-predicted commands
	// start from the same state. Magazines beyond the networked array count as full.
	m_Instance.magState.nCurrentMagRounds = m_iINSClip;
	m_Instance.magState.bChambered = m_bINSChambered;
	m_Instance.nFireMode = m_iINSFireMode;
	CUtlVector<int> &reserveMags = m_Instance.magState.reserveMags;
	reserveMags.SetCount( MAX( (int)m_iINSReserveMags, 0 ) );
	const int nMagCapacity = m_Instance.GetEffectiveMagCapacity();
	for ( int i = 0; i < reserveMags.Count(); ++i )
		reserveMags[i] = i < INS_MAX_NET_RESERVE_MAGS ? (int)m_iINSReserveMagRounds[i] : nMagCapacity;
	// The viewmodel can lose and regain this weapon's model without a weapon network update (an
	// SI pin holsters it server-side, the release deploys it again), which left the hands and
	// upgrade attachments released; rebuild them whenever they no longer match.
	UpdateClientViewAttachments();
#endif
	const float flDt = gpGlobals->frametime;

	UpdateINSWeaponState();
	UpdateIronsightAndFocus( flDt );
	UpdateSway( flDt );
	UpdateFreeaim( flDt );
	HandleFireModeToggle();

	CheckINSReload();
	UpdateINSFlashlight( pOwner );

	// S:0x1803AA310: +toggle_zoom (pressed) toggles ADS; +special1 (held) is the weapon's
	// secondary action. INFERENCE: +zoom (held) aims while held.
	const int nINSButtons = INS2_GetPlayerINSButtons( pOwner );
	const int nINSPressed = INS2_GetPlayerINSButtonsPressed( pOwner );
	const int nINSReleased = INS2_GetPlayerINSButtonsReleased( pOwner );
#ifdef GAME_DLL
	// Deviation (user request, 2026-11-28): +melee switches to the carried melee weapon and
	// swings at once (ins_weapon_melee.cpp); the melee weapon handles repeats and the switch back.
	if ( ( nINSPressed & IN_INS_QUICKMELEE ) && INS2_StartQuickMelee( pOwner, this ) )
		return;
#endif
	if ( nINSPressed & IN_INS_TOGGLE_ZOOM )
		SetIronsights( !m_bIronsighted );
	else if ( nINSPressed & IN_INS_SPECIAL2 )
		SetIronsights( true );
	else if ( nINSReleased & IN_INS_SPECIAL2 )
		SetIronsights( false );

	// Sprinting / crawling lowers the weapon (S:0x1803A5B80 states 2 and 4).
	const bool bLowered = m_iINSWeaponState != 0;
	// S:0x1803AA310: the per-trigger fired latch (C:0x18039C650) clears once attack is released.
	if ( !( pOwner->m_nButtons & IN_ATTACK ) )
		m_bINSTriggerLatched = false;
	if ( !bLowered && ( nINSButtons & IN_INS_SPECIAL1 ) && ( m_flNextSecondaryAttack <= gpGlobals->curtime ) )
	{
		SecondaryAttack();
	}
	else if ( !bLowered && !m_bINSReloading && m_flNextPrimaryAttack <= gpGlobals->curtime && IsINSEmpty() && Reload() )
	{
		// Deviation (user request, 2026-11-28): an empty weapon reloads by itself, as in L4D2.
	}
	else if ( !bLowered && !m_bINSReloading && ( pOwner->m_nButtons & IN_ATTACK ) && ( m_flNextPrimaryAttack <= gpGlobals->curtime ) )
	{
		PrimaryAttack();
	}
	else if ( ( pOwner->m_nButtons & IN_RELOAD ) && !m_bINSReloading )
	{
		Reload();
	}
	else if ( gpGlobals->curtime >= m_flTimeWeaponIdle )
	{
		WeaponIdle();
	}
	// Ironsight / focus / bipod flags changed here are networked + predicted via CTerrorPlayer.
	INS2_PushPlayerNetState( pOwner );
}

void CWeaponINSBase::PrimaryAttack()
{
	// Overridden by CINSWeaponBallistic / CINSWeaponMeleeBase / CINSWeaponRocketBase / CINSGrenadeBase
}

void CWeaponINSBase::SecondaryAttack()
{
	// S:0x1803AC880: CINSWeapon base secondary attack is empty; subclasses override.
}

bool CWeaponINSBase::Reload()
{
	return false;
}

void CWeaponINSBase::FinishReload()
{
	m_bINSReloading = false;
	SyncNetStateFromInstance();
}

void CWeaponINSBase::CheckINSReload()
{
	if ( m_bINSReloading && gpGlobals->curtime >= m_flReloadCompleteTime )
		FinishReload();
}

bool CWeaponINSBase::IsINSEmpty() const
{
	// S:0x1803A9690 (clip weapons): clip <= 0 and (not a closed bolt or nothing chambered).
	return m_Instance.magState.nCurrentMagRounds <= 0 && ( !IsClosedBolt() || !m_Instance.magState.bChambered );
}

bool CWeaponINSBase::IsSingleLoad() const
{
	// S:0x1803A9950: never with speedreload; with stripperclip only while a full stripper clip
	// (magazine size, S:0x1803A6930) does not fit or is not carried; then the def's singleReload.
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pDef || m_Instance.HasAbility( INS_ABILITY_SPEEDRELOAD ) )
		return false;
	if ( m_Instance.HasAbility( INS_ABILITY_STRIPPERCLIP ) )
	{
		const int nMagSize = m_Instance.GetEffectiveMagCapacity();
		const int nRoom = nMagSize - m_Instance.magState.nCurrentMagRounds;
		if ( !( nRoom < nMagSize || m_Instance.magState.GetTotalReserveRounds() < nMagSize ) )
			return false;
	}
	return pDef->bSingleReload;
}

float CWeaponINSBase::GetViewModelEventCycle( int nEvent )
{
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	CBaseViewModel *pVM = pOwner ? pOwner->GetViewModel( m_nViewModelIndex ) : NULL;
	CStudioHdr *pHdr = pVM ? pVM->GetModelPtr() : NULL;
	if ( !pHdr || pVM->GetSequence() < 0 || pVM->GetSequence() >= pHdr->GetNumSeq() )
		return -1.0f;
	mstudioseqdesc_t &seqdesc = pHdr->pSeqdesc( pVM->GetSequence() );
	for ( int i = 0; i < seqdesc.numevents; ++i )
	{
		const mstudioevent_t *pEvent = seqdesc.pEvent( i );
		if ( pEvent->event == nEvent )
			return clamp( pEvent->cycle, 0.0f, 1.0f );
	}
	return -1.0f;
}

void CWeaponINSBase::SetChamberedRound( bool bChambered )
{
	EnsureTheaterInitialized();
	m_Instance.magState.bChambered = bChambered && IsClosedBolt();
	SyncNetStateFromInstance();
}

void CWeaponINSBase::SetINSFlashlight( bool bOn, bool bPlaySound )
{
	// S:0x1803AE750: the weapon's m_bFlashlightOn changes and the owner plays
	// Player.FlashlightOn / Off with prediction rules (S:0x180206000 + S:0x1801E8FE0).
	if ( m_bINSFlashlightOn == bOn )
		return;
	m_bINSFlashlightOn = bOn;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner || !bPlaySound )
		return;
	const char *pszSound = bOn ? "Player.FlashlightOn" : "Player.FlashlightOff";
	CPASAttenuationFilter filter( pOwner, pszSound );
	filter.UsePredictionRules();
	EmitSound( filter, pOwner->entindex(), pszSound );
}

void CWeaponINSBase::UpdateINSFlashlight( CBasePlayer *pOwner )
{
	// S:0x1803AA310: a weapon without the flashlight ability (S:0x1803A88E0) turns its light
	// off; a press of +flashlight (0x400000) runs the accessory toggle (vfunc 459, S:0x1803AEA20):
	// the flashlight (S:0x1803AE750) when the weapon has it, else the laser sight (S:0x1803A8960
	// -> S:0x1803AE960). Not ported: the pending accessory byte weapon+0x48B4 that also gates the
	// toggle (writer unresolved).
	const bool bAccessory = ( INS2_GetPlayerINSButtonsPressed( pOwner ) & IN_INS_ACCESSORY_UB ) != 0;
	if ( !HasINSFlashlight() )
	{
		SetINSFlashlight( false );
		if ( bAccessory && HasINSLaser() )
			SetINSLaser( !m_bINSLaserOn );
	}
	else if ( bAccessory )
		SetINSFlashlight( !m_bINSFlashlightOn );
#ifndef CLIENT_DLL
	// The player's EF_DIMLIGHT (the L4D2 flashlight the client renders, C:0x1802E3070) follows
	// the active weapon's accessory (C:0x1802E2410 / C:0x18039E6E0 read the weapon state).
	if ( pOwner->GetActiveWeapon() == this )
	{
		const bool bLight = m_bINSFlashlightOn && pOwner->IsAlive();
		if ( bLight != pOwner->IsEffectActive( EF_DIMLIGHT ) )
		{
			if ( bLight )
				pOwner->AddEffects( EF_DIMLIGHT );
			else
				pOwner->RemoveEffects( EF_DIMLIGHT );
		}
	}
#endif
}

#ifndef CLIENT_DLL
bool INS2_RouteFlashlightRequest( CBasePlayer *pPlayer, bool bOn, bool bPlaySound )
{
	// Deviation (user request, 2026-11-28): the L4D2 flashlight requests (spawn, impulse 100,
	// survivor bots, transitions) drive the active INS2 weapon's flashlight accessory; a weapon
	// without the flashlight ability gives no light. Dead players keep the L4D2 path.
	CWeaponINSBase *pWeapon = ( pPlayer && pPlayer->IsAlive() ) ? ToINSWeapon( pPlayer->GetActiveWeapon() ) : NULL;
	if ( !pWeapon )
		return false;
	pWeapon->SetINSFlashlight( bOn && pWeapon->HasINSFlashlight(), bPlaySound );
	return true;
}

bool CWeaponINSBase::AddL4D2LaserSight()
{
	// Deviation (user request, 2026-11-28): the L4D2 laser sight upgrade (CTerrorGun::AddUpgrade
	// S3E79B0: a weapon that has it refuses another; the owner plays Player.LaserOn) adds the laser
	// accessory, switched on like the L4D2 laser, and the L4D2 spread factor
	// (CINSWeaponBallistic::ComputeSpreadMultiplier).
	if ( m_bINSLaserUpgrade )
		return false;
	m_bINSLaserUpgrade = true;
	m_bINSLaserOn = true;
	if ( CBaseEntity *pOwner = GetOwner() )
		pOwner->EmitSound( "Player.LaserOn" );
	return true;
}
#endif

void CWeaponINSBase::WeaponIdle()
{
	// S:0x1803AF040: once the idle time has passed, play the state's idle activity a single
	// time and park the idle timer at FLT_MAX (dword_18058F854); state changes, ADS and
	// shots re-arm it.
	if ( m_flTimeWeaponIdle > gpGlobals->curtime )
		return;
	SendWeaponAnim( GetINSIdleActivity() );
	m_flTimeWeaponIdle = FLT_MAX;
}

void CWeaponINSBase::RefillMagazines()
{
	EnsureTheaterInitialized();
	if ( !m_Instance.pDef )
		return;
	// Full clip and default reserve (loose rounds for single-load weapons); a chambered round
	// stays chambered.
	const bool bWasChambered = m_Instance.magState.bChambered;
	m_Instance.RefreshAmmoAndMagOverrides( 0, true );
	m_Instance.magState.bChambered = m_Instance.magState.bChambered || ( bWasChambered && IsClosedBolt() );
	SyncNetStateFromInstance();
}

void CWeaponINSBase::SetClipRounds( int nRounds )
{
	EnsureTheaterInitialized();
	m_Instance.magState.nCurrentMagRounds = MAX( nRounds, 0 );
	SyncNetStateFromInstance();
}

void CWeaponINSBase::GetReserveMagazines( CUtlVector<int> &outMags ) const
{
	outMags.RemoveAll();
	for ( int i = 0; i < m_Instance.magState.reserveMags.Count(); ++i )
		outMags.AddToTail( m_Instance.magState.reserveMags[i] );
}

void CWeaponINSBase::SetReserveMagazines( const CUtlVector<int> &inMags )
{
	EnsureTheaterInitialized();
	m_Instance.magState.reserveMags.RemoveAll();
	for ( int i = 0; i < inMags.Count(); ++i )
		m_Instance.magState.reserveMags.AddToTail( MAX( inMags[i], 0 ) );
	SyncNetStateFromInstance();
}

void CWeaponINSBase::SetFireMode( int nMode )
{
	EnsureTheaterInitialized();
	m_Instance.nFireMode = clamp( nMode, (int)INS_FIREMODE_SEMI, (int)INS_FIREMODE_PUMP );
	SyncNetStateFromInstance();
}

void CWeaponINSBase::GetUpgradeNames( CUtlVector<CUtlString> &outNames ) const
{
	outNames.RemoveAll();
	for ( int i = 0; i < m_Instance.upgrades.Count(); ++i )
		outNames.AddToTail( m_Instance.upgrades[i]->name );
}

bool CWeaponINSBase::ApplyUpgradeNames( const CUtlVector<CUtlString> &inNames )
{
	EnsureTheaterInitialized();
	if ( !m_Instance.pDef )
		return false;

	m_bSkipRandomUpgradesOnSpawn = true;
	m_Instance.upgrades.RemoveAll();
	for ( int i = 0; i < inNames.Count(); ++i )
	{
		const INSWeaponUpgradeDef_t *pUpg = INSTheater()->FindUpgrade( inNames[i].Get() );
		if ( pUpg )
			m_Instance.upgrades.AddToTail( pUpg );
	}
	m_Instance.RefreshAmmoAndMagOverrides( 0, false );
	SyncNetStateFromInstance();
	RebuildAttachments();
	return true;
}

bool CWeaponINSBase::ForceUpgrade( const char *pszUpgradeName )
{
	EnsureTheaterInitialized();
	if ( !m_Instance.pDef || !pszUpgradeName || !pszUpgradeName[0] )
		return false;

	const INSWeaponUpgradeDef_t *pUpg = INSTheater()->FindUpgrade( pszUpgradeName );
	if ( !pUpg )
		return false;

	// Replace any existing upgrade in the same slot
	for ( int i = m_Instance.upgrades.Count() - 1; i >= 0; --i )
	{
		if ( Q_stricmp( m_Instance.upgrades[i]->upgradeSlot.Get(), pUpg->upgradeSlot.Get() ) == 0 )
			m_Instance.upgrades.Remove( i );
	}
	m_Instance.upgrades.AddToTail( pUpg );
	m_Instance.RefreshAmmoAndMagOverrides( 0, false );
	SyncNetStateFromInstance();
	RebuildAttachments();
#ifdef GAME_DLL
	SpawnAttachedWeaponIfNeeded();
#endif
	return true;
}

void CWeaponINSBase::DestroyAttachments()
{
#ifdef GAME_DLL
	for ( int i = 0; i < m_hWorldAttachments.Count(); ++i )
	{
		if ( CBaseAnimating *pEnt = m_hWorldAttachments[i].Get() )
			UTIL_Remove( pEnt );
	}
	m_hWorldAttachments.RemoveAll();
#else
	ReleaseViewAttachments();
	for ( int i = 0; i < m_hClientWorldAttachments.Count(); ++i )
	{
		if ( C_BaseAnimating *pEnt = m_hClientWorldAttachments[i].Get() )
			pEnt->Release();
	}
	m_hClientWorldAttachments.RemoveAll();
#endif
}

#ifdef CLIENT_DLL
// C:0x1803A5E10: the first equipped gear (slots 0..6) with "viewmodel_hands_override"
// supplies the hands; otherwise the player template's "viewmodel_hands".
// INFERENCE: the "special" branch (gear "override_models_on_special") is not reachable
// for L4D2 survivors, so the override is taken whenever present.
static const char *INS2_GetViewmodelHandsModel( C_BasePlayer *pOwner )
{
	if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
	{
		for ( int i = 0; i < INS_GEAR_SLOT_COUNT; ++i )
		{
			const INSGearDef_t *pGear = pShared->GetGearInSlot( (INSGearSlot_t)i );
			if ( pGear && !pGear->viewmodelHandsOverride.IsEmpty() )
				return pGear->viewmodelHandsOverride.Get();
		}
	}
	// Gear is equipped server-side only; the client resolves the same default
	// survivor gear set (ins_spawn_mapping) the server equips at spawn.
	if ( C_TerrorPlayer *pTerror = ToTerrorPlayer( pOwner ) )
	{
		const char *gearNames[INS_GEAR_SLOT_COUNT];
		int nGear = 0;
		INS2_GetDefaultGearForSurvivor( pTerror->GetSurvivorCharacter(), gearNames, INS_GEAR_SLOT_COUNT, nGear );
		for ( int i = 0; i < nGear; ++i )
		{
			const INSGearDef_t *pGear = INSTheater()->FindGear( gearNames[i] );
			if ( pGear && !pGear->viewmodelHandsOverride.IsEmpty() )
				return pGear->viewmodelHandsOverride.Get();
		}
	}
	C_TerrorPlayer *pTerrorOwner = ToTerrorPlayer( pOwner );
	return INSTheater()->GetTeamViewmodelHands( pTerrorOwner ? INS2_GetSurvivorTemplateTeam( pTerrorOwner->GetSurvivorCharacter() ) : "security" );
}
#endif

void CWeaponINSBase::CollectAttachmentModels( CUtlVector<const char *> &worldModels, CUtlVector<const char *> &viewModels,
	CUtlVector<ViewAttachmentSource_t> *pViewSources ) const
{
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pDef )
		return;
	// Upgrade attachment models filtered per weapon (C:0x18031AC90) + fallback_for_slot
	// models (C:0x180318c43 / S:0x1803903b0)
	for ( int i = 0; i < m_Instance.upgrades.Count(); ++i )
	{
		const INSWeaponUpgradeDef_t *pUpg = m_Instance.upgrades[i];
		for ( int a = 0; a < pUpg->wmAttachments.Count(); ++a )
		{
			if ( pUpg->wmAttachments[a].AppliesToWeapon( pDef->name.Get() ) )
				worldModels.AddToTail( pUpg->wmAttachments[a].model.Get() );
		}
		for ( int a = 0; a < pUpg->vmAttachments.Count(); ++a )
		{
			const INSUpgradeAttachment_t &att = pUpg->vmAttachments[a];
			if ( !att.model.IsEmpty() && att.AppliesToWeapon( pDef->name.Get() ) )
			{
				viewModels.AddToTail( att.model.Get() );
				if ( pViewSources )
				{
					ViewAttachmentSource_t src = { pUpg, &att };
					pViewSources->AddToTail( src );
				}
			}
		}
	}
	for ( int i = 0; i < pDef->wmFallbackAttachments.Count(); ++i )
	{
		if ( !m_Instance.HasUpgradeInSlot( pDef->wmFallbackAttachments[i].fallbackForSlot.Get() ) )
			worldModels.AddToTail( pDef->wmFallbackAttachments[i].model.Get() );
	}
	for ( int i = 0; i < pDef->vmFallbackAttachments.Count(); ++i )
	{
		if ( !m_Instance.HasUpgradeInSlot( pDef->vmFallbackAttachments[i].fallbackForSlot.Get() ) )
		{
			viewModels.AddToTail( pDef->vmFallbackAttachments[i].model.Get() );
			if ( pViewSources )
			{
				ViewAttachmentSource_t src = { NULL, NULL };
				pViewSources->AddToTail( src );
			}
		}
	}
}

void CWeaponINSBase::RebuildAttachments()
{
	DestroyAttachments();
	if ( !m_Instance.pDef )
		return;

#ifdef GAME_DLL
	CUtlVector<const char *> worldModels;
	CUtlVector<const char *> viewModels;
	CollectAttachmentModels( worldModels, viewModels );
	for ( int i = 0; i < worldModels.Count() && i < INS_MAX_WEAPON_ATTACHMENTS; ++i )
	{
		CBaseAnimating *pProp = static_cast<CBaseAnimating *>( CreateEntityByName( "prop_dynamic_override" ) );
		if ( !pProp )
			continue;
		PrecacheModel( worldModels[i] );
		pProp->SetModel( worldModels[i] );
		pProp->SetSolid( SOLID_NONE );
		pProp->AddEffects( EF_BONEMERGE | EF_BONEMERGE_FASTCULL | EF_PARENT_ANIMATES );
		pProp->FollowEntity( this, true );
		m_hWorldAttachments.AddToTail( pProp );
	}
#else
	m_bViewAttachmentsDirty = true;
	UpdateClientViewAttachments();
#endif
}

#ifdef CLIENT_DLL
// C:0x18039E6C0: owner (MyCombatCharacterPointer) is the local player.
bool CWeaponINSBase::ShouldPredict()
{
	CBaseCombatCharacter *pOwner = GetOwner();
	return pOwner && pOwner->IsPlayer() && static_cast< C_BasePlayer * >( pOwner )->IsLocalPlayer();
}

void CWeaponINSBase::OnDataChanged( DataUpdateType_t updateType )
{
	BaseClass::OnDataChanged( updateType );
	// INS2 CheckShutdownPredictable (C:0x1800A03E0); this engine's C_BaseEntity has none.
	if ( GetPredictable() && !ShouldPredict() )
		ShutdownPredictable();
	EnsureTheaterInitialized();
	if ( updateType == DATA_UPDATE_CREATED )
		INS2_FixupWeaponModelMaterials( GetModel() );

	// Networked muzzle parity (CBaseCombatCharacter::DoMuzzleFlash → weapon); a weapon the
	// local client predicts already ran it from DoMuzzleFlash.
	if ( ShouldMuzzleFlash() )
	{
		DisableMuzzleFlash();
		if ( updateType != DATA_UPDATE_CREATED && !GetPredictable() )
			ProcessMuzzleFlashEvent();
	}

	// Adopt the server-rolled upgrade set (networked theater indices).
	CUtlVector<const INSWeaponUpgradeDef_t *> netUpgrades;
	for ( int i = 0; i < INS_MAX_NET_UPGRADES; ++i )
	{
		const int idx = m_iINSUpgradeIdx[i];
		if ( idx >= 0 && idx < INSTheater()->GetUpgradeCount() )
			netUpgrades.AddToTail( INSTheater()->GetUpgrade( idx ) );
	}
	bool bChanged = netUpgrades.Count() != m_Instance.upgrades.Count();
	for ( int i = 0; !bChanged && i < netUpgrades.Count(); ++i )
		bChanged = netUpgrades[i] != m_Instance.upgrades[i];
	if ( bChanged )
	{
		m_Instance.upgrades.RemoveAll();
		m_Instance.upgrades.AddVectorToTail( netUpgrades );
		m_bViewAttachmentsDirty = true;
	}
	UpdateClientViewAttachments();
}

// CVMAttachment (ctor C:0x1803A3BF0): a viewmodel upgrade/hands model bonemerged to C_INSViewModel.
class C_INSViewModelAttachment : public C_BaseAnimating
{
public:
	DECLARE_CLASS( C_INSViewModelAttachment, C_BaseAnimating );
	C_INSViewModelAttachment() : m_iIdleSequence( 0 ), m_iIronSightsSequence( 0 ), m_bIronsighted( false ) {}

	// C:0x1803A5C40: skin, per-weapon scale and the AnimIdle / AnimIronSights sequences; a found
	// sequence starts the per-frame think.
	void Setup( const INSUpgradeAttachment_t &entry, const char *pszWeapon )
	{
		SetSkin( entry.nSkin );
		const float flScale = entry.GetScale( pszWeapon );
		if ( flScale < 0.99999988f || flScale > 1.0000001f )
			SetModelScale( flScale );
		if ( !entry.animIdle.IsEmpty() )
		{
			m_iIdleSequence = LookupSequence( entry.animIdle.Get() );
			if ( m_iIdleSequence != 0 )
				SetNextClientThink( CLIENT_THINK_ALWAYS );
		}
		if ( !entry.animIronSights.IsEmpty() )
		{
			m_iIronSightsSequence = LookupSequence( entry.animIronSights.Get() );
			if ( m_iIronSightsSequence != 0 )
				SetNextClientThink( CLIENT_THINK_ALWAYS );
		}
	}

	// C:0x1803A6E60: attachment matrices are carried from the viewmodel FOV into the world FOV
	// like the viewmodel's own (C_BaseViewModel::FormatViewModelAttachment).
	virtual void FormatViewModelAttachment( int nAttachment, matrix3x4_t &attachmentToWorld ) OVERRIDE
	{
		Vector vecOrigin;
		MatrixGetColumn( attachmentToWorld, 3, vecOrigin );
		::FormatViewModelAttachment( vecOrigin, false );
		MatrixSetColumn( vecOrigin, 3, attachmentToWorld );
	}

	// C:0x1803A5B90: follow the local player's ironsight flag (player flags bit 0).
	virtual void ClientThink() OVERRIDE
	{
		SetNextClientThink( CLIENT_THINK_ALWAYS );
		C_TerrorPlayer *pLocal = ToTerrorPlayer( C_BasePlayer::GetLocalPlayer() );
		if ( !pLocal )
			return;
		const bool bIronsighted = ( pLocal->m_iINSPlayerFlags & INS_PL_IRONSIGHT ) != 0;
		if ( bIronsighted == m_bIronsighted )
			return;
		m_bIronsighted = bIronsighted;
		int iSequence = 0;
		if ( bIronsighted && m_iIronSightsSequence > 0 )
			iSequence = m_iIronSightsSequence;
		else if ( m_iIdleSequence > 0 )
			iSequence = m_iIdleSequence;
		SetSequence( iSequence );
	}

private:
	int m_iIdleSequence;
	int m_iIronSightsSequence;
	bool m_bIronsighted;
};

void CWeaponINSBase::UpdateClientViewAttachments()
{
	C_BasePlayer *pOwner = ToBasePlayer( GetOwner() );
	C_BaseViewModel *pVM = ( pOwner && pOwner->GetActiveWeapon() == this ) ? pOwner->GetViewModel() : NULL;
	if ( !pVM || !m_Instance.pDef || pVM->GetModelIndex() != modelinfo->GetModelIndex( GetViewModel() ) )
	{
		if ( pVM && m_hViewAttachmentsVM.Get() != NULL )
			DevMsg( "[L4I2] %s viewmodel attachments dropped (vm model %d, weapon vm %d)\n", GetClassname(),
				pVM->GetModelIndex(), modelinfo->GetModelIndex( GetViewModel() ) );
		ReleaseViewAttachments();
		m_hViewAttachmentsVM = NULL;
		return;
	}
	if ( !m_bViewAttachmentsDirty && m_hViewAttachmentsVM.Get() == pVM && m_iViewAttachmentsModelIndex == pVM->GetModelIndex() )
	{
		// A server-side holster (an SI pin, HolsterPinWeapon) leaves the client attachments
		// unparented (no follow, drawn at the world origin): the hands vanished and the bare
		// viewmodel showed. Follow the viewmodel again.
		for ( int i = 0; i < m_hViewAttachments.Count(); ++i )
		{
			C_BaseAnimating *pEnt = m_hViewAttachments[i].Get();
			if ( pEnt && pEnt->GetFollowedEntity() != pVM )
				pEnt->FollowEntity( pVM, true );
		}
		return;
	}

	ReleaseViewAttachments();
	m_hViewAttachmentsVM = pVM;
	m_iViewAttachmentsModelIndex = pVM->GetModelIndex();
	m_bViewAttachmentsDirty = false;
	INS2_FixupWeaponModelMaterials( pVM->GetModel() );

	CUtlVector<const char *> worldModels;
	CUtlVector<const char *> viewModels;
	CUtlVector<ViewAttachmentSource_t> viewSources;
	CollectAttachmentModels( worldModels, viewModels, &viewSources );
	if ( m_Instance.pDef->bUseHands )
	{
		// C:0x1803A7750 → C:0x1803A5E10: when the weapon "use_hands", the hands are the
		// first viewmodel attachment, bonemerged like the upgrade attachments (C:0x1803A5C40).
		if ( const char *pszHands = INS2_GetViewmodelHandsModel( pOwner ) )
		{
			viewModels.AddToHead( pszHands );
			ViewAttachmentSource_t src = { NULL, NULL };
			viewSources.AddToHead( src );
		}
	}
	for ( int i = 0; i < viewModels.Count() && i < INS_MAX_WEAPON_ATTACHMENTS; ++i )
	{
		C_INSViewModelAttachment *pProp = new C_INSViewModelAttachment();
		if ( !pProp->InitializeAsClientEntity( viewModels[i], true ) )
		{
			pProp->Release();
			continue;
		}
		pProp->FollowEntity( pVM, true );
		// Drawn by the viewmodel (DrawViewAttachments), not as standalone renderables.
		pProp->AddEffects( EF_BONEMERGE | EF_BONEMERGE_FASTCULL | EF_NODRAW );
		m_bViewScopeLens |= INS2_FixupWeaponModelMaterials( pProp->GetModel() );
		const ViewAttachmentSource_t &src = viewSources[i];
		if ( src.pEntry )
			pProp->Setup( *src.pEntry, m_Instance.pDef->name.Get() );
		m_hViewAttachments.AddToTail( pProp );
		m_ViewAttachmentIsOptic.AddToTail( src.pUpgrade && Q_stricmp( src.pUpgrade->upgradeSlot.Get(), "optics" ) == 0 );
		// C:0x1803A7750: a "Main" optics entry is the slot's attachment; with an optic_material
		// it also sets the reticle material ("Model textures") and the entry's ReticleScale.
		if ( m_ViewAttachmentIsOptic.Tail() && src.pEntry->bMain )
		{
			m_hOpticMainAttachment = pProp;
			if ( !src.pUpgrade->opticMaterial.IsEmpty() )
			{
				m_ReticleMaterial.Init( src.pUpgrade->opticMaterial.Get(), TEXTURE_GROUP_MODEL );
				m_flReticleScale = src.pEntry->flReticleScale;
			}
		}
	}

	// C:0x1803A8230: muzzle attachment indices of this viewmodel model.
	m_iVMMuzzleAttachment = pVM->LookupAttachment( GetMuzzleAttachmentName() );
	m_iVMMuzzleAdsAttachment = pVM->LookupAttachment( "muzzle_ads" );
	if ( m_iVMMuzzleAdsAttachment <= 0 )
	{
		m_iVMMuzzleAdsAttachment = m_iVMMuzzleAttachment;
		Warning( "Muzzle ADS align attachment (muzzle_ads) not found for %s\n", GetClassname() );
	}
	DevMsg( "[L4I2] %s viewmodel attachments: %d built (hands=%s, vm model %d)\n", GetClassname(),
		m_hViewAttachments.Count(), m_Instance.pDef->bUseHands ? "yes" : "no", pVM->GetModelIndex() );
}

void CWeaponINSBase::ReleaseViewAttachments()
{
	for ( int i = 0; i < m_hViewAttachments.Count(); ++i )
	{
		if ( C_BaseAnimating *pEnt = m_hViewAttachments[i].Get() )
			pEnt->Release();
	}
	m_hViewAttachments.RemoveAll();
	m_ViewAttachmentIsOptic.RemoveAll();
	m_bViewScopeLens = false;
	m_hOpticMainAttachment = NULL;
	m_ReticleMaterial.Shutdown();
	m_flReticleScale = 1.0f;
	m_iVMMuzzleAttachment = -1;
	m_iVMMuzzleAdsAttachment = -1;
}

// C:0x1803987B0: the barrel upgrade (INS2 slot 3) particle_attach when set, else the weapon's
// attachment_muzzleflash.
const char *CWeaponINSBase::GetMuzzleAttachmentName() const
{
	if ( !m_Instance.pDef )
		return "";
	const INSWeaponUpgradeDef_t *pBarrel = GetUpgradeInSlot( "barrel" );
	if ( pBarrel && !pBarrel->particleAttach.IsEmpty() )
		return pBarrel->particleAttach.Get();
	return m_Instance.pDef->attachmentMuzzleflash.Get();
}

// Optics attachments write stencil 4 (CVMAttachment::GetStencilState C:0x1803A5C10: pass
// REPLACE, ALWAYS, ref 4; applied by C_BaseAnimating::DrawModel C:0x18008F220 for STUDIO_RENDER)
// and the reticle draws only where it equals 4 (C:0x1803A5FE0) unless cl_vm_holo_test.
// Deviation: CTerrorViewModel::DrawModel keeps the L4D2 viewmodel glow mask (ref 128, write
// mask 128) active around these draws, so the optic writes 4|128 through write mask 4|128,
// the reticle tests both bits, and the viewmodel mask is restored afterwards.
static const int INS2_STENCIL_OPTIC = 4;
static const int INS2_STENCIL_VIEWMODEL = 128;

static void INS2_SetOpticStencil( bool bWrite )
{
	ShaderStencilState_t state;
	state.m_bEnable = true;
	state.m_PassOp = bWrite ? STENCILOPERATION_REPLACE : STENCILOPERATION_KEEP;
	state.m_CompareFunc = bWrite ? STENCILCOMPARISONFUNCTION_ALWAYS : STENCILCOMPARISONFUNCTION_EQUAL;
	state.m_nReferenceValue = INS2_STENCIL_OPTIC | INS2_STENCIL_VIEWMODEL;
	state.m_nTestMask = bWrite ? 0xFFFFFFFF : ( INS2_STENCIL_OPTIC | INS2_STENCIL_VIEWMODEL );
	state.m_nWriteMask = bWrite ? ( INS2_STENCIL_OPTIC | INS2_STENCIL_VIEWMODEL ) : 0;
	CMatRenderContextPtr pRenderContext( materials );
	state.SetStencilState( pRenderContext );
}

void CWeaponINSBase::DrawViewAttachments( int flags )
{
	UpdateClientViewAttachments();
	if ( C_BaseViewModel *pVM = m_hViewAttachmentsVM.Get() ? dynamic_cast<C_BaseViewModel *>( m_hViewAttachmentsVM.Get() ) : NULL )
	{
		UpdateViewModelLayers( pVM );
		UpdateViewModelBodygroups( pVM );
	}
	// CTerrorViewModel::DrawModel begins its stencil mask exactly when STUDIO_RENDER is set.
	const bool bStencil = ( flags & STUDIO_RENDER ) != 0;
	for ( int i = 0; i < m_hViewAttachments.Count(); ++i )
	{
		if ( C_BaseAnimating *pEnt = m_hViewAttachments[i].Get() )
		{
			const bool bOpticStencil = bStencil && m_ViewAttachmentIsOptic[i];
			if ( bOpticStencil )
				INS2_SetOpticStencil( true );
			TerrorModel_DrawModel( pEnt, flags );
			if ( bOpticStencil )
				TerrorGlow_BeginStencilMask( INS2_STENCIL_VIEWMODEL, false, INS2_STENCIL_VIEWMODEL );
		}
	}
}

// C:0x1803A5FE0 (called from the viewmodel draw C:0x1803A6BF0 after the attachments; here from
// CTerrorViewModel::DrawModel after the viewmodel, inside its stencil mask, which it then ends).
void CWeaponINSBase::DrawHolographicReticle()
{
	C_BasePlayer *pOwner = ToBasePlayer( GetOwner() );
	C_BaseAnimating *pOptic = m_hOpticMainAttachment.Get();
	const INSWeaponUpgradeDef_t *pUpg = GetUpgradeInSlot( "optics" );
	CINSPlayerShared *pShared = pOwner ? INS2_GetPlayerShared( pOwner ) : NULL;
	if ( !pShared || !pOptic || !pUpg || !m_ReticleMaterial.IsValid() || !m_Instance.pDef )
		return;
	const int iReticle = pOptic->LookupAttachment( "reticle" );
	if ( iReticle <= 0 )
		return;

	// Pitch/yaw follow the weapon aim cache; roll is the reticle attachment roll - 90.
	Vector vecOrigin;
	QAngle angAttach;
	if ( pUpg->bOpticHolographicEyePos )
	{
		vecOrigin = MainViewOrigin();
		angAttach = MainViewAngles();
	}
	else
	{
		pOptic->GetAttachment( iReticle, vecOrigin, angAttach );
	}
	QAngle angReticle = pShared->m_angAim;
	angReticle.z = angAttach.z - 90.0f;
	Vector vecFwd, vecRight, vecUp;
	AngleVectors( angReticle, &vecFwd, &vecRight, &vecUp );

	float flParalax, flSize;
	pUpg->GetOpticReticle( m_Instance.pDef->name.Get(), flParalax, flSize );
	Vector vecCenter = vecOrigin + vecFwd * flParalax;
	::FormatViewModelAttachment( vecCenter, true );
	const float s = m_flReticleScale * flSize;

	CMatRenderContextPtr pRenderContext( materials );
	if ( !cl_vm_holo_test.GetInt() )
		INS2_SetOpticStencil( false );
	IMesh *pMesh = pRenderContext->GetDynamicMesh( true, NULL, NULL, m_ReticleMaterial );
	CMeshBuilder mb;
	mb.Begin( pMesh, MATERIAL_QUADS, 1 );
	const Vector vecCorner[4] =
	{
		vecCenter - vecRight * s + vecUp * s + vecFwd * s,
		vecCenter + vecRight * s + vecUp * s + vecFwd * s,
		vecCenter + vecRight * s - vecUp * s + vecFwd * s,
		vecCenter - vecRight * s - vecUp * s + vecFwd * s,
	};
	static const float s_flTexCoord[4][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
	for ( int i = 0; i < 4; ++i )
	{
		mb.Position3fv( vecCorner[i].Base() );
		mb.Color4ub( 255, 255, 255, 255 );
		mb.TexCoord2f( 0, s_flTexCoord[i][0], s_flTexCoord[i][1] );
		mb.AdvanceVertex();
	}
	mb.End();
	pMesh->Draw();
}

// C:0x180398800
void CWeaponINSBase::GetViewModelAim( Vector &vecOrigin, QAngle &angAim )
{
	C_BasePlayer *pOwner = ToBasePlayer( GetOwner() );
	C_BaseViewModel *pVM = pOwner ? pOwner->GetViewModel( m_nViewModelIndex ) : NULL;
	if ( !pVM || !m_Instance.pDef )
		return;
	UpdateClientViewAttachments();
	const float flIron = GetRenderIronsightFraction();
	Vector vecDir( 0.0f, 0.0f, 0.0f );
	if ( m_Instance.pDef->bUseWeaponMuzzle || flIron < 1.0f )
	{
		// Muzzle forward measured in viewmodel space, carried back through the viewmodel FOV.
		QAngle angMuzzle;
		pVM->GetAttachment( m_iVMMuzzleAttachment, vecOrigin, angMuzzle );
		Vector vecFwd;
		AngleVectors( angMuzzle, &vecFwd );
		Vector vecStart = vecOrigin;
		::FormatViewModelAttachment( vecStart, true );
		Vector vecEnd = vecStart + vecFwd * 10.0f;
		::FormatViewModelAttachment( vecStart, false );
		::FormatViewModelAttachment( vecEnd, false );
		vecDir = vecEnd - vecStart;
		VectorNormalize( vecDir );
	}
	if ( flIron > 0.0f )
	{
		Vector vecAdsOrigin, vecAdsDir;
		C_BaseAnimating *pOptic = m_hOpticMainAttachment.Get();
		// Not ported: INS2 also requires the weapon not to be an attached underbarrel weapon
		// (C:0x18039B4B0); this port never makes the attached weapon active.
		if ( HasScope() && pOptic )
		{
			// Scope axis: optic attachments 1 → 2.
			Vector vecEnd;
			pOptic->GetAttachment( 1, vecAdsOrigin );
			pOptic->GetAttachment( 2, vecEnd );
			vecAdsDir = vecEnd - vecAdsOrigin;
			VectorNormalize( vecAdsDir );
		}
		else
		{
			QAngle angAds;
			pVM->GetAttachment( m_iVMMuzzleAdsAttachment, vecAdsOrigin, angAds );
			::FormatViewModelAttachment( vecAdsOrigin, true );
			Vector vecFwd;
			AngleVectors( angAds, &vecFwd );
			Vector vecEnd = vecAdsOrigin + vecFwd * 10.0f;
			::FormatViewModelAttachment( vecAdsOrigin, false );
			::FormatViewModelAttachment( vecEnd, false );
			vecAdsDir = vecEnd - vecAdsOrigin;
			VectorNormalize( vecAdsDir );
		}
		if ( flIron >= 1.0f )
		{
			vecOrigin = vecAdsOrigin;
			vecDir = vecAdsDir;
		}
		else
		{
			vecDir += ( vecAdsDir - vecDir ) * flIron;
			VectorNormalize( vecDir );
			vecOrigin += ( vecAdsOrigin - vecOrigin ) * flIron;
		}
	}
	const float flOffset = ( wpn_muzzleoffset_ads.GetFloat() - wpn_muzzleoffset.GetFloat() ) * flIron + wpn_muzzleoffset.GetFloat();
	vecOrigin += vecDir * flOffset;
	VectorAngles( vecDir, angAim );
}

// C:0x1802C2DD0 (from C:0x1802C0BD0 / C:0x1802C6770): the local living player's aim cache. The
// eye path (C:0x1802E9EF0 true: no INS weapon active) is Weapon_ShootPosition with eye angles
// + punch (C:0x1802E1F30); INS2's cl_debug_muzzle pitch/yaw offsets are not ported.
void INS2_UpdateAimCache( C_BasePlayer *pPlayer )
{
	if ( !pPlayer || pPlayer != C_BasePlayer::GetLocalPlayer() || !pPlayer->IsAlive() )
		return;
	CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer );
	if ( !pShared )
		return;
	if ( C_WeaponINSBase *pWeapon = ToINSWeapon( pPlayer->GetActiveWeapon() ) )
	{
		pWeapon->GetViewModelAim( pShared->m_vecAimOrigin, pShared->m_angAim );
		return;
	}
	pShared->m_vecAimOrigin = pPlayer->Weapon_ShootPosition();
	pShared->m_angAim = pPlayer->EyeAngles() + pPlayer->GetPunchAngle();
}

bool INS2_LocalViewModelHasScopeLens()
{
	C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
	const C_WeaponINSBase *pWeapon = pLocal ? ToINSWeapon( pLocal->GetActiveWeapon() ) : NULL;
	return pWeapon && pWeapon->m_bViewScopeLens;
}

int CWeaponINSBase::GetINSLaserWorldAttachment()
{
	// C:0x18039FD80: attachment_laserpointer on the world model; <= 0 falls back to the muzzle.
	if ( !m_Instance.pDef )
		return -1;
	if ( m_iLaserWorldModelIndex != GetModelIndex() )
	{
		m_iLaserWorldModelIndex = GetModelIndex();
		const char *pszLaser = m_Instance.pDef->attachmentLaserpointer.Get();
		m_iLaserWorldAttachment = ( pszLaser && pszLaser[0] ) ? LookupAttachment( pszLaser ) : 0;
		if ( m_iLaserWorldAttachment <= 0 )
			m_iLaserWorldAttachment = LookupAttachment( GetMuzzleAttachmentName() );
	}
	return m_iLaserWorldAttachment;
}

bool CWeaponINSBase::ShouldDrawINSLaser()
{
	// C:0x18039E700: no laser without a world laser attachment (weapon+22468 < 0); else m_bLaserOn.
	// Not ported: the weapon+22444 > 0 gate (field unresolved) and the parent-weapon read
	// (weapon+22588, attached underbarrel weapons).
	return m_bINSLaserOn && GetINSLaserWorldAttachment() >= 0;
}

bool CWeaponINSBase::GetINSLaserViewAttachment( C_BaseViewModel *pVM, Vector &origin, QAngle &angles )
{
	// C:0x1803A8230: VM+5468 = attachment_laserpointer (C:0x180398680), < 0 -> the muzzle
	// attachment; C:0x1802C7170 draws nothing for an index <= 0. Not ported: the upgrade
	// attachment model's own laser attachment (C:0x1802C25F0 slot of the upgrade flagged
	// +892 & 8, child+5012; both unresolved).
	if ( !pVM || !m_Instance.pDef )
		return false;
	if ( m_iLaserVMModelIndex != pVM->GetModelIndex() )
	{
		m_iLaserVMModelIndex = pVM->GetModelIndex();
		m_iLaserVMAttachment = pVM->LookupAttachment( m_Instance.pDef->attachmentLaserpointer.Get() );
		if ( m_iLaserVMAttachment < 0 )
			m_iLaserVMAttachment = pVM->LookupAttachment( GetMuzzleAttachmentName() );
	}
	if ( m_iLaserVMAttachment <= 0 )
		return false;
	pVM->GetAttachment( m_iLaserVMAttachment, origin, angles );
	return true;
}

static void INS2_DestroyLaserEffect( C_BasePlayer *pPlayer, HPARTICLEFFECT &hEffect )
{
	if ( hEffect )
	{
		pPlayer->ParticleProp()->StopEmissionAndDestroyImmediately( hEffect );
		hEffect = NULL;
	}
}

// C:0x1802C7170 (C_INSPlayer laser sight, per frame): the first-person "weapon_laser_sight_FP"
// beam for the local (or in-eye spectated) player, else the third-person
// "weapon_laser_sight_dot_TP" dot. Returns false when the active weapon is not an INS2 weapon
// (the L4D2 laser path runs). bDrawFirstPerson / bDrawThirdPerson are
// r_draw_lasersight_1st_person / _3rd_person (C:0x1800282B0 / C:0x1800282F0, the same names as
// L4D2's). Not ported: r_draw_lasersight_debug overlays.
bool INS2_UpdatePlayerLaserSight( C_BasePlayer *pPlayer, HPARTICLEFFECT &hFirstPerson, HPARTICLEFFECT &hThirdPerson,
	bool bDrawFirstPerson, bool bDrawThirdPerson )
{
	C_WeaponINSBase *pWeapon = ToINSWeapon( pPlayer->GetActiveWeapon() );
	if ( !pWeapon )
		return false;
	if ( !pPlayer->IsAlive() )
	{
		INS2_DestroyLaserEffect( pPlayer, hFirstPerson );
		INS2_DestroyLaserEffect( pPlayer, hThirdPerson );
		return true;
	}
	CParticleProperty *pProp = pPlayer->ParticleProp();
	C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
	// [INFERENCE] the player+10544 / vfunc 2360 first-person tests: the local player or its in-eye
	// target, viewed in first person.
	const bool bFirstPerson = pLocal && ( pLocal == pPlayer ||
		( pLocal->GetObserverMode() == OBS_MODE_IN_EYE && pLocal->GetObserverTarget() == pPlayer ) ) &&
		!input->CAM_IsThirdPerson() && !pLocal->IsThirdPersonCameraActive();
	if ( bFirstPerson )
	{
		INS2_DestroyLaserEffect( pPlayer, hThirdPerson );
		C_BaseViewModel *pVM = pPlayer->GetViewModel( 0 );
		C_WeaponINSBase *pVMWeapon = pVM ? ToINSWeapon( pVM->GetOwningWeapon() ) : NULL;
		const CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer );
		Vector vecStart;
		QAngle angAttachment;
		if ( !bDrawFirstPerson || !pVMWeapon || !pShared || !pVMWeapon->IsWeaponVisible() || !pVM->ShouldDraw() ||
			!pVMWeapon->ShouldDrawINSLaser() || !pVMWeapon->GetINSLaserViewAttachment( pVM, vecStart, angAttachment ) )
		{
			INS2_DestroyLaserEffect( pPlayer, hFirstPerson );
			return true;
		}
		if ( !hFirstPerson )
		{
			hFirstPerson = pProp->Create( "weapon_laser_sight_FP", PATTACH_CUSTOMORIGIN );
			if ( !hFirstPerson )
				return true;
			pProp->AddControlPoint( hFirstPerson, 1, pPlayer, PATTACH_CUSTOMORIGIN );
			pProp->AddControlPoint( hFirstPerson, 2, pPlayer, PATTACH_CUSTOMORIGIN );
			pProp->AddControlPoint( hFirstPerson, 3, pPlayer, PATTACH_CUSTOMORIGIN );
		}
		// The beam aims along the weapon aim (player+8356 / +8368, the aim cache), traced 200000
		// units with mask 0x2006081.
		Vector vecAimForward;
		AngleVectors( pShared->m_angAim, &vecAimForward );
		trace_t tr;
		UTIL_TraceLine( pShared->m_vecAimOrigin, pShared->m_vecAimOrigin + vecAimForward * 200000.0f, 0x2006081,
			pPlayer, COLLISION_GROUP_NONE, &tr );
		// Engine adaptation: the viewmodel effect draws in viewmodel space, so the viewmodel
		// attachment points go back through FormatViewModelAttachment (as the stock L4D2 FP laser).
		Vector vecBeamStart = vecStart;
		::FormatViewModelAttachment( vecBeamStart, true );
		Vector vecNear = vecStart + vecAimForward * 32.0f;
		::FormatViewModelAttachment( vecNear, true );
		hFirstPerson->SetControlPoint( 1, vecBeamStart );
		// No dot on a miss, the sky, or a hit within 32 units of the trace start.
		const bool bNoDot = ( tr.fraction >= 1.0f && !tr.allsolid && !tr.startsolid ) || ( tr.surface.flags & SURF_SKY ) ||
			tr.startpos.DistToSqr( tr.endpos ) < 1024.0f;
		hFirstPerson->SetControlPoint( 2, bNoDot ? vecBeamStart : tr.endpos );
		hFirstPerson->SetControlPoint( 3, vecNear );
		return true;
	}

	INS2_DestroyLaserEffect( pPlayer, hFirstPerson );
	if ( !bDrawThirdPerson || !pWeapon->ShouldDraw() || !pWeapon->ShouldDrawINSLaser() )
	{
		INS2_DestroyLaserEffect( pPlayer, hThirdPerson );
		return true;
	}
	pWeapon->EnsureCorrectRenderingModel();
	Vector vecOrigin, vecForward, vecRight, vecUp;
	QAngle angAttachment;
	pWeapon->GetAttachment( pWeapon->GetINSLaserWorldAttachment(), vecOrigin, angAttachment );
	AngleVectors( angAttachment, &vecForward, &vecRight, &vecUp );
	trace_t tr;
	UTIL_TraceLine( vecOrigin, vecOrigin + vecForward * 10000.0f, MASK_SHOT, pPlayer, COLLISION_GROUP_NONE, &tr );
	if ( !hThirdPerson )
	{
		hThirdPerson = pProp->Create( "weapon_laser_sight_dot_TP", PATTACH_CUSTOMORIGIN );
		if ( !hThirdPerson )
			return true;
		pProp->AddControlPoint( hThirdPerson, 1, pPlayer, PATTACH_CUSTOMORIGIN );
		pProp->AddControlPoint( hThirdPerson, 2, pPlayer, PATTACH_CUSTOMORIGIN );
	}
	// CP4 = beam start oriented along the laser, CP5 = -(local view . laser) (the beam fades when
	// it points away from the viewer).
	hThirdPerson->SetControlPoint( 4, tr.startpos );
	if ( pLocal )
	{
		// [INFERENCE] C:0x1802DD430 = the local eye angles; the lean eye offset (C:0x1802DFE30)
		// moves only the eye position, which the dot product does not read.
		Vector vecEyeForward;
		AngleVectors( pLocal->EyeAngles(), &vecEyeForward );
		const float flDot = DotProduct( vecEyeForward, vecForward );
		hThirdPerson->SetControlPointOrientation( 4, vecForward, vecRight, vecUp );
		hThirdPerson->SetControlPoint( 5, Vector( -flDot, -flDot, -flDot ) );
	}
	else
		hThirdPerson->SetControlPoint( 5, vec3_origin );
	Vector vecSurfaceRight, vecSurfaceUp;
	VectorVectors( tr.plane.normal, vecSurfaceRight, vecSurfaceUp );
	hThirdPerson->SetControlPoint( 2, tr.endpos );
	hThirdPerson->SetControlPointForwardVector( 1, vecUp );
	hThirdPerson->SetControlPointOrientation( 2, -vecSurfaceRight, vecSurfaceUp, tr.plane.normal );
	return true;
}

void CWeaponINSBase::UpdateViewModelBodygroups( C_BaseViewModel *pVM )
{
	// C:0x1803A8460 (from CalcViewModelView C:0x1803A8D80; groups looked up by C:0x1803A8230):
	// "clip" = Clip1, "belt" = the belt override (C:0x180396FE0, -1 = Clip1), "shells" = the
	// shell count for single-load / speedreload weapons (C:0x18039A2F0), else Clip1; each
	// clamped to the group's choices. Rounds that load raise the shell count to the clip
	// (C:0x1803A0A90; unset = max clip).
	if ( !pVM || !m_Instance.pDef )
		return;
	const int nClip = m_iINSClip;
	const bool bShellCount = IsSingleLoad() || m_Instance.HasAbility( INS_ABILITY_SPEEDRELOAD );
	if ( bShellCount )
	{
		if ( m_iVMShells < 0 )
			m_iVMShells = m_Instance.GetEffectiveMagCapacity();
		else if ( nClip > m_iVMShells )
			m_iVMShells = nClip;
	}
	const int nValues[3] = { nClip, m_iVMBeltOverride > -1 ? m_iVMBeltOverride : nClip, bShellCount ? m_iVMShells : nClip };
	static const char *s_pszGroups[3] = { "clip", "belt", "shells" };
	for ( int i = 0; i < 3; ++i )
	{
		const int iGroup = pVM->FindBodygroupByName( s_pszGroups[i] );
		if ( iGroup < 0 )
			continue;
		const int nValue = clamp( nValues[i], 0, MAX( pVM->GetBodygroupCount( iGroup ) - 1, 0 ) );
		if ( pVM->GetBodygroup( iGroup ) != nValue )
			pVM->SetBodygroup( iGroup, nValue );
	}
}

void CWeaponINSBase::UpdateViewModelLayers( C_BaseViewModel *pVM )
{
	if ( !pVM || !m_Instance.pDef )
		return;
	// C:0x1803A7750: three overlay layers. Layer 0 = ADS gesture (the optic upgrade's
	// "Gesture" when present, else the weapon's ironsights/GestureIronsights); layer 2 =
	// underbarrel upgrade "Gesture" (foregrip / launcher hand pose).
	if ( pVM->GetNumAnimOverlays() < 3 )
		pVM->SetNumAnimOverlays( 3 );

	const char *pszAds = GetUpgradeGesture( GetUpgradeInSlot( "optics" ) );
	if ( !pszAds[0] )
		pszAds = m_Instance.pDef->gestureIronsights.Get();
	const INSWeaponUpgradeDef_t *pUnderDef = GetUpgradeInSlot( "underbarrel" );
	const char *pszUnder = GetUpgradeGesture( pUnderDef );

	// C:0x1803A7EB0: the underbarrel gesture (e.g. delta_foregrip) is additive to sequences
	// without the upgrade's activity suffix; the suffixed sequences (ACT_VM_RELOAD_FOREGRIP
	// etc.) already hold the grip, so the layer is off while one plays and cross-fades with the
	// sequence transition (C_AnimationLayer::GetFadeout of queued sequences whose suffix state
	// differs). The first half of ACT_VM_TRANSITION(_EMPTY) (cycle <= 0.5, dword_180616570)
	// forces 0. Suffix: the last weapon-applicable underbarrel entry with an ActSuffix
	// (upgrade entry +344). Deviation: with an attached launcher INS2 reads the weapon def
	// string +0xEBD instead; the port uses the same upgrade entry.
	float flUnderWeight = 1.0f;
	const char *pszSuffix = NULL;
	if ( pUnderDef )
	{
		for ( int i = 0; i < pUnderDef->vmAttachments.Count(); ++i )
		{
			const INSUpgradeAttachment_t &att = pUnderDef->vmAttachments[i];
			if ( !att.actSuffix.IsEmpty() && att.AppliesToWeapon( m_Instance.pDef->name.Get() ) )
				pszSuffix = att.actSuffix.Get();
		}
	}
	const int iMainSeq = pVM->GetSequence();
	const int iMainAct = pVM->GetSequenceActivity( iMainSeq );
	if ( ( iMainAct == TranslateINSViewModelActivity( INS2_Act( "ACT_VM_TRANSITION" ) ) ||
		iMainAct == TranslateINSViewModelActivity( INS2_Act( "ACT_VM_TRANSITION_EMPTY" ) ) ) && pVM->GetCycle() <= 0.5f )
	{
		flUnderWeight = 0.0f;
	}
	else if ( pszSuffix )
	{
		const bool bMainSuffixed = Q_stristr( pVM->GetSequenceActivityName( iMainSeq ), pszSuffix ) != NULL;
		CUtlVector< C_AnimationLayer > &queue = pVM->m_SequenceTransitioner.m_animationQueue;
		if ( queue.Count() > 0 )
		{
			for ( int i = 0; i < queue.Count(); ++i )
			{
				const int iSeq = queue[i].m_nSequence;
				if ( iSeq == iMainSeq )
					continue;
				if ( ( Q_stristr( pVM->GetSequenceActivityName( iSeq ), pszSuffix ) != NULL ) != bMainSuffixed )
					flUnderWeight -= queue[i].GetFadeout( gpGlobals->curtime );
			}
			if ( !( flUnderWeight > 0.0f ) )
				flUnderWeight = 0.0f;
		}
		if ( bMainSuffixed )
			flUnderWeight = 1.0f - flUnderWeight;
	}

	// C:0x1803A7EB0: layer 0 weight = 3f^2 - 2f^3 of the ironsight fraction (constants
	// C:0x180616590 = 3.0, C:0x1806183B8 = 2.0).
	const float f = GetRenderIronsightFraction();
	const float flAdsWeight = ( 3.0f * f * f ) - ( 2.0f * f * f * f );

	struct LayerSetup_t { const char *pszSeq; float flWeight; };
	const LayerSetup_t setup[3] = { { pszAds, flAdsWeight }, { "", 0.0f }, { pszUnder, flUnderWeight } };
	for ( int i = 0; i < 3; ++i )
	{
		C_AnimationLayer *pLayer = pVM->GetAnimOverlay( i );
		if ( !pLayer )
			continue;
		const int iSeq = ( setup[i].pszSeq && setup[i].pszSeq[0] ) ? pVM->LookupSequence( setup[i].pszSeq ) : -1;
		pLayer->SetOrder( i );
		pLayer->SetSequence( iSeq >= 0 ? iSeq : 0 );
		pLayer->SetCycle( 0.0f );
		pLayer->m_flPlaybackRate = 0.0f;
		pLayer->SetWeight( iSeq >= 0 ? setup[i].flWeight : 0.0f );
	}
}

// C:0x180396200 (C_INSWeapon brass eject, the viewmodel's AE_CL_CREATE_PARTICLE_BRASS): with
// brass_enable (def+0x10ED, reset 1; no stock theater sets it) the "INSBrassEject" effect runs
// C:0x18026A340, done here directly for the local viewmodel: the ammo's brass_model leaves the
// "attachment_shellejection" attachment as a temp model (life 10 s, flags 0x1286 = gravity |
// rotate | fadeout | hitsound | collideall) with velocity right*U(-20,20) + up*U(-10,10) +
// forward*U(brass_velocity_min, max) + owner velocity, angular velocity (U(-100,100),
// U(-3500,-2500), U(-100,100)), bounce sound brass_sound and the owner's index; then the
// "shell_eject" particle when cpu_level > 0 (first person). The weapon "particle_ejectshell"
// (def+0xFFD) is empty in every stock theater and is not ported.
void CWeaponINSBase::EjectINSBrass( C_BaseViewModel *pVM )
{
	extern ConVar cl_ejectbrass;
	if ( !cl_ejectbrass.GetBool() || !pVM || !m_Instance.pDef )
		return;
	C_BasePlayer *pOwner = ToBasePlayer( GetOwner() );
	const INSAmmoDef_t *pAmmo = m_Instance.GetEffectiveAmmoDef();
	if ( !pOwner || !pAmmo || pAmmo->brassModel.IsEmpty() )
		return;
	const model_t *pModel = modelinfo->FindOrLoadModel( pAmmo->brassModel.Get() );
	if ( !pModel )
		return;
	const char *pszAttach = m_Instance.pDef->attachmentShellEjection.Get();
	const int iAttach = pszAttach[0] ? pVM->LookupAttachment( pszAttach ) : -1;
	if ( iAttach <= 0 )
		return;
	Vector vecOrigin;
	QAngle angAttach;
	if ( !pVM->GetAttachment( iAttach, vecOrigin, angAttach ) )
		return;

	Vector vecForward, vecRight, vecUp;
	AngleVectors( angAttach, &vecForward, &vecRight, &vecUp );
	const float flRight = random->RandomFloat( -20.0f, 20.0f );
	const float flUp = random->RandomFloat( -10.0f, 10.0f );
	const float flForward = random->RandomFloat( pAmmo->flBrassVelocityMin, pAmmo->flBrassVelocityMax );
	const Vector vecVelocity = vecForward * flForward + vecUp * flUp + vecRight * flRight + pOwner->GetAbsVelocity();
	QAngle angVelocity;
	angVelocity.z = random->RandomFloat( -100.0f, 100.0f );
	angVelocity.y = random->RandomFloat( -3500.0f, -2500.0f );
	angVelocity.x = random->RandomFloat( -100.0f, 100.0f );

	const int nFlags = FTENT_GRAVITY | FTENT_ROTATE | FTENT_FADEOUT | FTENT_HITSOUND | FTENT_COLLIDEALL; // 0x1286
	if ( C_LocalTempEntity *pTemp = tempents->SpawnTempModel( pModel, vecOrigin, angAttach, vecVelocity, 10.0f, nFlags ) )
	{
		pTemp->m_vecTempEntAngVelocity = angVelocity;
		pTemp->hitSound = pAmmo->nBrassSound;
		pTemp->clientIndex = pOwner->entindex();
	}

	static ConVarRef s_cpu_level( "cpu_level" );
	if ( s_cpu_level.IsValid() && s_cpu_level.GetInt() > 0 )
		DispatchParticleEffect( "shell_eject", vecOrigin, angAttach );
}

bool CWeaponINSBase::OnFireEvent( C_BaseViewModel *pViewModel, const Vector &origin, const QAngle &angles, int event, const char *options )
{
	// INS2 viewmodels fire named events (AE_MUZZLEFLASH / AE_CL_CREATE_PARTICLE_BRASS); the
	// effect is the theater "particles/particle_muzzleflash_1st" at the "muzzle" (or
	// suppressed "muzzle_supp") attachment.
	if ( event == AE_MUZZLEFLASH )
	{
		if ( m_Instance.pDef && !m_Instance.pDef->particleMuzzle1st.IsEmpty() && pViewModel )
		{
			const char *pszAttach = m_Instance.HasSilencer() ? "muzzle_supp" : "muzzle";
			if ( pViewModel->LookupAttachment( pszAttach ) <= 0 )
				pszAttach = "muzzle";
			DispatchParticleEffect( m_Instance.pDef->particleMuzzle1st.Get(), PATTACH_POINT_FOLLOW, pViewModel, pszAttach );
		}
		return true;
	}
	if ( event == AE_CL_CREATE_PARTICLE_BRASS )
	{
		EjectINSBrass( pViewModel );
		return true;
	}
	return BaseClass::OnFireEvent( pViewModel, origin, angles, event, options );
}
#else
void CWeaponINSBase::DefaultTouch( CBaseEntity *pOther )
{
	// Intentionally empty: pickup happens through +use (CTerrorPlayer use path).
}
#endif

void CWeaponINSBase::SpawnAttachedWeaponIfNeeded()
{
#ifdef GAME_DLL
	// Underbarrel M203/GP25 creation via attach_weapon (S:0x1803941E0 / theater upgrade_underbarrel_*)
	const char *pszAttach = m_Instance.GetAttachWeaponName();
	if ( !pszAttach || !pszAttach[0] )
		return;
	if ( m_hAttachedWeapon.Get() != NULL )
		return;

	CBaseEntity *pEnt = CreateEntityByName( pszAttach );
	CWeaponINSBase *pAttached = dynamic_cast<CWeaponINSBase *>( pEnt );
	if ( pAttached )
	{
		pAttached->SetOwnerEntity( GetOwnerEntity() );
		DispatchSpawn( pAttached );
		m_hAttachedWeapon = pAttached;
	}
	else if ( pEnt )
	{
		UTIL_Remove( pEnt );
	}
#endif
}

//=============================================================================
// Theater-driven factory registration (S:0x1803903B0 / S:0x1803B2740)
// Maps every weapon in default_checkpoint.theater to its C++ subclass factory
// (CINSWeaponBallistic / CINSWeaponMeleeBase / CINSWeaponRocketBase / CINSGrenadeBase).
//=============================================================================
#ifdef GAME_DLL
static CEntityFactory<CINSWeaponBallistic> s_INSBallisticFactory( "weapon_ins_ballistic_factory" );
static CEntityFactory<CINSWeaponMeleeBase> s_INSMeleeFactory( "weapon_ins_melee_factory" );
static CEntityFactory<CINSWeaponRocketBase> s_INSRocketFactory( "weapon_ins_rocket_factory" );
static CEntityFactory<CINSGrenadeBase> s_INSGrenadeFactory( "weapon_ins_grenade_factory" );
#else
static C_BaseEntity *INSBallisticClientFactory() { return new C_INSWeaponBallistic(); }
static C_BaseEntity *INSMeleeClientFactory() { return new C_INSWeaponMeleeBase(); }
static C_BaseEntity *INSRocketClientFactory() { return new C_INSWeaponRocketBase(); }
static C_BaseEntity *INSGrenadeClientFactory() { return new C_INSGrenadeBase(); }
#endif

static bool s_bINSFactoriesRegistered = false;

void INS2_RegisterTheaterWeaponFactories()
{
	if ( s_bINSFactoriesRegistered )
		return;
	if ( !INSTheater()->IsLoaded() )
		INSTheater()->Load();
	if ( !INSTheater()->IsLoaded() )
		return;

	s_bINSFactoriesRegistered = true;
	const int nTotalWeapons = INSTheater()->GetWeaponCount();

	int nRegistered = 0;
	int nSkippedExisting = 0;
	int nMissing = 0;

	for ( int i = 0; i < nTotalWeapons; ++i )
	{
		const INSWeaponDef_t *pDef = INSTheater()->GetWeapon( i );
		const char *pszName = pDef->name.Get();
		if ( !pszName || !pszName[0] )
			continue;

		const char *pszClass = pDef->weaponClass.Get();
		const char *pszSlot = pDef->weaponSlot.Get();
		const bool bIsMelee = ( Q_stricmp( pszSlot, "melee" ) == 0 || Q_stristr( pszClass, "melee" ) != NULL );
		const bool bIsRocket = ( Q_stristr( pszClass, "launcher" ) != NULL );
		const bool bIsGrenade = ( !bIsRocket && ( Q_stricmp( pszSlot, "explosive" ) == 0 || Q_stristr( pszClass, "grenade" ) != NULL || Q_stristr( pszClass, "remote" ) != NULL ) );

#ifdef GAME_DLL
		// Preserve existing L4D2 factory if present (e.g., weapon_molotov) to avoid collision;
		// register all other theater weapons via EntityFactoryDictionary()->InstallFactory.
		if ( EntityFactoryDictionary()->FindFactory( pszName ) != NULL )
		{
			++nSkippedExisting;
			continue;
		}

		IEntityFactory *pFactory = &s_INSBallisticFactory;
		if ( bIsMelee )
			pFactory = &s_INSMeleeFactory;
		else if ( bIsRocket )
			pFactory = &s_INSRocketFactory;
		else if ( bIsGrenade )
			pFactory = &s_INSGrenadeFactory;

		EntityFactoryDictionary()->InstallFactory( pFactory, pszName );
		if ( EntityFactoryDictionary()->FindFactory( pszName ) != NULL )
			++nRegistered;
		else
		{
			++nMissing;
			Warning( "[L4I2] Theater weapon missing factory after registration: %s\n", pszName );
		}
#else
		if ( bIsMelee )
			GetClassMap().Add( pszName, "C_INSWeaponMeleeBase", sizeof( C_INSWeaponMeleeBase ), &INSMeleeClientFactory );
		else if ( bIsRocket )
			GetClassMap().Add( pszName, "C_INSWeaponRocketBase", sizeof( C_INSWeaponRocketBase ), &INSRocketClientFactory );
		else if ( bIsGrenade )
			GetClassMap().Add( pszName, "C_INSGrenadeBase", sizeof( C_INSGrenadeBase ), &INSGrenadeClientFactory );
		else
			GetClassMap().Add( pszName, "C_INSWeaponBallistic", sizeof( C_INSWeaponBallistic ), &INSBallisticClientFactory );
		++nRegistered;
#endif
	}
	Msg( "[L4I2] INS2_RegisterTheaterWeaponFactories: total=%d registered=%d existing=%d missing=%d\n",
		nTotalWeapons, nRegistered, nSkippedExisting, nMissing );
}

#ifdef GAME_DLL
CON_COMMAND( ins_test_give_all, "Give every default_checkpoint theater weapon to listen-server host and log OK/MISSING/no-def" )
{
	INS2_RegisterTheaterWeaponFactories();

	CBasePlayer *pPlayer = UTIL_GetListenServerHost();
	if ( !pPlayer )
	{
		Warning( "[L4I2] ins_test_give_all: deferred — UTIL_GetListenServerHost() is NULL (join map first)\n" );
		return;
	}
	const int nTotalWeapons = INSTheater()->GetWeaponCount();

	int nOK = 0, nMissing = 0, nNoDef = 0;
	for ( int i = 0; i < nTotalWeapons; ++i )
	{
		const INSWeaponDef_t *pDef = INSTheater()->GetWeapon( i );
		const char *pszName = pDef->name.Get();

		CBaseEntity *pEnt = pPlayer->GiveNamedItem( pszName );
		if ( !pEnt )
		{
			Msg( "[L4I2] ins_test_give_all %s: MISSING (GiveNamedItem returned NULL)\n", pszName );
			++nMissing;
			continue;
		}
		CWeaponINSBase *pINS = dynamic_cast<CWeaponINSBase *>( pEnt );
		if ( pINS && !pINS->GetINSDef() )
		{
			Msg( "[L4I2] ins_test_give_all %s: no-def\n", pszName );
			++nNoDef;
		}
		else
		{
			Msg( "[L4I2] ins_test_give_all %s: OK (worldmodel=%s idx=%d)\n",
				pszName, pDef->worldModel.Get(), pEnt->GetModelIndex() );
			++nOK;
		}
		UTIL_Remove( pEnt );
	}

	Msg( "[L4I2] ins_test_give_all summary: total=%d OK=%d MISSING=%d no-def=%d\n",
		nTotalWeapons, nOK, nMissing, nNoDef );
}
#endif

#ifdef CLIENT_DLL
CON_COMMAND_F( cl_ins_debug_viewmodel, "Print the local player's INS2 viewmodel attachment state", FCVAR_CHEAT )
{
	C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
	C_BaseCombatWeapon *pActive = pPlayer ? pPlayer->GetActiveWeapon() : NULL;
	C_BaseViewModel *pVM = pPlayer ? pPlayer->GetViewModel() : NULL;
	C_WeaponINSBase *pINS = ToINSWeapon( pActive );
	Msg( "[L4I2] vm: player=%p active=%s ins=%d vm=%p(%s) vmModel=%d seq=%d cycle=%.3f act=%s\n", pPlayer, pActive ? pActive->GetClassname() : "none",
		pINS != NULL, pVM, pVM ? pVM->GetClassname() : "none", pVM ? pVM->GetModelIndex() : -1,
		pVM ? pVM->GetSequence() : -1, pVM ? pVM->GetCycle() : 0.0f,
		pVM ? ActivityList_NameForIndex( pVM->GetSequenceActivity( pVM->GetSequence() ) ) : "" );
	for ( int i = 0; pVM && i < pVM->GetNumAnimOverlays(); ++i )
	{
		if ( C_AnimationLayer *pLayer = pVM->GetAnimOverlay( i ) )
			Msg( "[L4I2] vm layer %d seq=%d (%s) weight=%.3f\n", i, pLayer->m_nSequence, pVM->GetSequenceName( pLayer->m_nSequence ), (float)pLayer->m_flWeight );
	}
	if ( pINS )
		pINS->DebugPrintViewAttachments();
}

// M4 gate diagnostic: cl_showerror is FCVAR_DEVELOPMENTONLY (not settable from the console in
// this build); set it from code. 1 = errors/latch resets, 2 = plus per-field prediction deltas.
CON_COMMAND_F( cl_ins_showerror, "Set cl_showerror (prediction error reporting): cl_ins_showerror <0|1|2>", FCVAR_CHEAT )
{
	static ConVarRef cl_showerror( "cl_showerror" );
	if ( args.ArgC() >= 2 && cl_showerror.IsValid() )
		cl_showerror.SetValue( atoi( args[1] ) );
	Msg( "[L4I2] cl_showerror = %d\n", cl_showerror.IsValid() ? cl_showerror.GetInt() : -1 );
}

void CWeaponINSBase::DebugPrintViewAttachments()
{
	Msg( "[L4I2] weapon vm=%s idx=%d upgrades=%d attachments=%d dirty=%d useHands=%d owner=%p\n", GetViewModel(),
		modelinfo->GetModelIndex( GetViewModel() ), m_Instance.upgrades.Count(), m_hViewAttachments.Count(),
		m_bViewAttachmentsDirty, m_Instance.pDef ? m_Instance.pDef->bUseHands : -1, GetOwner() );
	for ( int i = 0; i < m_hViewAttachments.Count(); ++i )
	{
		if ( C_BaseAnimating *pEnt = m_hViewAttachments[i].Get() )
			Msg( "[L4I2]   att %d %s\n", i, modelinfo->GetModelName( pEnt->GetModel() ) );
	}
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	CBaseViewModel *pVM = pOwner ? pOwner->GetViewModel( m_nViewModelIndex ) : NULL;
	const Vector vecRel = pVM ? pVM->GetAbsOrigin() - MainViewOrigin() : vec3_origin;
	const QAngle angVM = pVM ? pVM->GetAbsAngles() : vec3_angle;
	const QAngle &angView = MainViewAngles();
	Msg( "[L4I2] vmxf rel=(%.2f %.2f %.2f) vmang=(%.1f %.1f %.1f) view=(%.1f %.1f %.1f) spring=(%.2f %.2f %.2f) sway=(%.2f %.2f %.2f) swayang=(%.2f %.2f) freeaim=(%.2f %.2f) fov=%.1f\n",
		vecRel.x, vecRel.y, vecRel.z, angVM.x, angVM.y, angVM.z, angView.x, angView.y, angView.z,
		m_vecVMSpringPos.x, m_vecVMSpringPos.y, m_vecVMSpringPos.z,
		m_vecVMSwayOffset.x, m_vecVMSwayOffset.y, m_vecVMSwayOffset.z,
		m_angSway.x, m_angSway.y, m_vecFreeaim.x, m_vecFreeaim.y, GetViewModelFOV() );
}
#endif
