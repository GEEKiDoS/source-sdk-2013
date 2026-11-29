//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 shared player state implementation.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_player_shared.h"
#include "predictable_entity.h"
#include "predictioncopy.h"
#ifdef CLIENT_DLL
#include "c_baseplayer.h"
#include "l4d2/player/c_terrorplayer.h"
#else
#include "player.h"
#include "l4d2/player/terrorplayer.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

// Replicated ConVars for INS2 stamina/slide/lean (verified from server.dll & client.dll dynamic initializers)
ConVar player_slide_cooldown( "player_slide_cooldown", "3", FCVAR_REPLICATED | FCVAR_CHEAT, "INS2 slide cooldown in seconds (S:0x18002a110 / C:0x180029d20)." );
ConVar sv_debug_stamina( "sv_debug_stamina", "0", FCVAR_REPLICATED | FCVAR_CHEAT, "INS2 stamina debug flag (S:0x18002b810 / C:0x18002a840)." );

// INSViewVectors (C:0x180022530 / C:0x1809BFFB0)
static const Vector s_vecStandMins( -17.0f, -17.0f, 0.0f );
static const Vector s_vecStandMaxs(  17.0f,  17.0f, 75.0f );
static const Vector s_vecDuckMins ( -17.0f, -17.0f, 0.0f );
static const Vector s_vecDuckMaxs (  17.0f,  17.0f, 49.0f );
static const Vector s_vecProneMins( -17.0f, -17.0f, 0.0f );
static const Vector s_vecProneMaxs(  17.0f,  17.0f, 24.0f );

static const Vector s_vecStandView( 0.0f, 0.0f, 69.0f );
static const Vector s_vecDuckView ( 0.0f, 0.0f, 44.0f );
static const Vector s_vecDuckIronView( 0.0f, 0.0f, 53.0f );
static const Vector s_vecProneView( 0.0f, 0.0f, 16.0f );

#ifdef CLIENT_DLL
// Prediction descriptor for CINSPlayerShared (matching m0_netprops_pred.md DT_INSPlayerShared)
BEGIN_PREDICTION_DATA_NO_BASE( CINSPlayerShared )
	DEFINE_PRED_FIELD( m_iPlayerFlags, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iLeanType, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iDesiredLeanType, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flLean, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iCurrentStance, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iLastStance, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iDesiredStance, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flPivotYaw, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flViewOffsetBipod, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_vecBipodPosition, FIELD_VECTOR, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bJumping, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flNextStanceThreshold, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bCrouchToggled, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flStamina, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flCarryWeight, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flSprintTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flFinishSprintTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bWasSliding, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flSlideTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_flStanceTransTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_vecStanceMins, FIELD_VECTOR, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_vecStanceMaxs, FIELD_VECTOR, FTYPEDESC_INSENDTABLE ),
END_PREDICTION_DATA()
#endif
CINSPlayerShared::CINSPlayerShared()
{
	Reset();
}

void CINSPlayerShared::Reset()
{
	m_iPlayerFlags = 0;
	m_nPlayerSpecialRole = 0;
	m_iLeanType = LEAN_NONE;
	m_iDesiredLeanType = LEAN_NONE;
	m_flLean = 0.0f;
	m_iCurrentStance = STANCE_STAND;
	m_iLastStance = STANCE_STAND;
	m_iDesiredStance = STANCE_STAND;
	m_flPivotYaw = 0.0f;
	m_flViewOffsetBipod = 0.0f;
	m_vecBipodPosition.Init();

	m_bAllowTeamChange = true;
	m_bJumping = false;
	m_flNextStanceThreshold = 0.0f;
	m_bCrouchToggled = false;

	for ( int i = 0; i < INS_GEAR_SLOT_COUNT; ++i )
		m_pEquippedGear[i] = NULL;
	m_nGearWeight = 0;
	// CINSPlayer::Spawn (S:0x180349A70) calls SetCarryWeight(0), which clamps to min_weight (S:0x180349500).
	SetCarryWeight( 0.0f );
	m_flStamina = GetMaxStamina();
	m_flIronsightStartTime = 0.0f;
	m_flIronsightDuration = 0.25f;
	m_flSprintTime = 0.0f;
	m_flFinishSprintTime = 0.0f;
	m_bWasSliding = false;
	m_flSlideTime = 0.0f;
	m_flStanceTransTime = 0.0f;
	UpdateStanceBounds();
#ifdef CLIENT_DLL
	// C:0x1802E8BF0
	m_flRecoilKickTime = 0.0f;
	m_flRecoilPitchAccum = 0.0f;
	m_flRecoilYawAccum = 0.0f;
	m_flRecoilReturnAccum = 0.0f;
	m_flRecoilReturnStart = -1.0f;
	m_flRecoilReturnSpeed = 0.0f;
	m_flRecoilReturnFrac = 0.0f;
	m_vecAimOrigin.Init();
	m_angAim.Init();
#endif
}

void CINSPlayerShared::SetStance( int nStance )
{
	if ( nStance != m_iCurrentStance )
	{
		m_iLastStance = m_iCurrentStance;
		m_iCurrentStance = nStance;
		m_flStanceTransTime = gpGlobals->curtime;
		UpdateStanceBounds();
	}
}

float CINSPlayerShared::GetMaxStamina() const
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	return ps.staminaMaxByWeight.Evaluate( m_flCarryWeight, 100.0f );
}

void CINSPlayerShared::SetStamina( float flVal )
{
	const float flMax = GetMaxStamina();
	m_flStamina = clamp( flVal, 0.0f, flMax );
}

void CINSPlayerShared::ConsumeStamina( float flAmount )
{
	SetStamina( m_flStamina - flAmount );
}

// C:0x1802E4820 (StaminaRegain): stance-dependent regain rate from theater player_settings.
float CINSPlayerShared::GetStaminaRegainRate( bool bMoving ) const
{
	(void)bMoving;
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	if ( m_iCurrentStance == STANCE_PRONE )
		return ps.flStaminaRegainProne;
	if ( m_iCurrentStance == STANCE_CROUCH )
		return ps.flStaminaRegainCrouched;
	return ps.flStaminaRegain;
}

// C:0x1802EA6E0 (UpdateStamina)
void CINSPlayerShared::UpdateStamina( float flDt, bool bMoving, bool bSprinting )
{
	if ( flDt <= 0.0f )
		return;

	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	if ( bSprinting && bMoving )
	{
		ConsumeStamina( ps.flStaminaSprintTake * flDt );
	}
	else
	{
		SetStamina( m_flStamina + GetStaminaRegainRate( bMoving ) * flDt );
	}
}

// C:0x1802E2200 (CanSprint). It does not read stamina (player+12080): C:0x1802EA6E0 drains
// stamina to 0 while the sprint flag stays set, and the sprint only ends on releasing sprint /
// forward (C:0x1802E5460) or when this check fails. Stopping at 0 stamina restarted the sprint
// on the next tick's regain and made the weapon jitter between sprint lower and raise.
bool CINSPlayerShared::CanSprint( float flForwardMove ) const
{
	if ( m_iCurrentStance == STANCE_PRONE )
		return false;
	if ( flForwardMove <= 0.0f )
		return false;
	if ( IsIronsighted() )
		return false;
	return true;
}

// C:0x1802E23A0 (CanStartSprint): requires CanSprint (no extra stamina threshold in binary).
bool CINSPlayerShared::CanStartSprint( float flForwardMove ) const
{
	return CanSprint( flForwardMove );
}

// C:0x1802E9910 (SetSprinting)
void CINSPlayerShared::SetSprinting( bool bSprinting, float flCurTime )
{
	if ( IsSprinting() == bSprinting )
		return;
	if ( bSprinting )
	{
		AddPlayerFlag( INS_PL_SPRINTING );
		m_flSprintTime = flCurTime;
		// C:0x1802E9910: starting a sprint ends walking (a latched +toggle_walk included).
		RemovePlayerFlag( INS_PL_WALKING );
	}
	else
	{
		RemovePlayerFlag( INS_PL_SPRINTING );
		m_flFinishSprintTime = flCurTime;
	}
}

// C:0x1802E5460 (UpdateSprint)
void CINSPlayerShared::UpdateSprint( float flCurTime, float flForwardMove, bool bSprintHeld )
{
	if ( IsSprinting() )
	{
		if ( !bSprintHeld || !CanSprint( flForwardMove ) )
			SetSprinting( false, flCurTime );
	}
	else if ( bSprintHeld && CanStartSprint( flForwardMove ) )
	{
		SetSprinting( true, flCurTime );
	}
}

// C:0x1802E22E0 (CanSlide): requires standing, not already sliding, sprinting >= min_sprint_time or within post_sprint_grace.
bool CINSPlayerShared::CanSlide( float flCurTime, float flSpeed2D ) const
{
	(void)flSpeed2D;
	if ( m_iCurrentStance != STANCE_STAND || IsSliding() )
		return false;
	if ( ( flCurTime - m_flSlideTime ) < player_slide_cooldown.GetFloat() )
		return false;
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	const bool bSprintedEnough = IsSprinting() && ( ( flCurTime - m_flSprintTime ) >= ps.flSlideMinSprintTime );
	const bool bInGrace = !IsSprinting() && ( ( flCurTime - m_flFinishSprintTime ) <= ps.flSlidePostSprintGrace );
	return bSprintedEnough || bInGrace;
}

// C:0x1802E96A0 (SetSliding); the server's S:0x18035B360 also clears the sprinting flag
// (player flags &= ~4) when a slide starts.
void CINSPlayerShared::SetSliding( bool bSliding, float flCurTime )
{
	if ( IsSliding() == bSliding )
		return;
	if ( bSliding )
	{
		RemovePlayerFlag( INS_PL_SPRINTING );
		AddPlayerFlag( INS_PL_SLIDING );
		m_flSlideTime = flCurTime;
		m_bWasSliding = true;
	}
	else
	{
		RemovePlayerFlag( INS_PL_SLIDING );
	}
}

// C:0x1802E2130 (CanLean)
bool CINSPlayerShared::CanLean() const
{
	if ( m_iCurrentStance == STANCE_PRONE )
		return false;
	if ( IsSprinting() || IsSliding() )
		return false;
	return true;
}

// C:0x1802E9570 (SetLean)
void CINSPlayerShared::SetLean( int nLeanType )
{
	m_iDesiredLeanType = nLeanType;
	m_iLeanType = nLeanType;
}

// C:0x1802E4BD0 (UpdateLean): steps m_flLean toward target at LeanSpeedByWeight (player+11728) per second.
void CINSPlayerShared::UpdateLean( float flDt, bool bLeanLeft, bool bLeanRight )
{
	int nDesired = LEAN_NONE;
	if ( CanLean() )
	{
		if ( bLeanLeft && !bLeanRight )
			nDesired = LEAN_LEFT;
		else if ( bLeanRight && !bLeanLeft )
			nDesired = LEAN_RIGHT;
	}
	SetLean( nDesired );

	const float flTarget = ( nDesired == LEAN_LEFT ) ? -1.0f : ( ( nDesired == LEAN_RIGHT ) ? 1.0f : 0.0f );
	const float flRate = INSTheater()->GetPlayerSettings().leanSpeedByWeight.Evaluate( m_flCarryWeight, 0.0f ) * flDt;
	if ( m_flLean < flTarget )
		m_flLean = MIN( m_flLean + flRate, flTarget );
	else if ( m_flLean > flTarget )
		m_flLean = MAX( m_flLean - flRate, flTarget );
}

// S:0x1803518C0 / C:0x1802DFE30. INS2 lean (player+11940 / +7908) is positive to the left;
// m_flLean is the opposite. left = forward x (0,0,-1), not renormalised. Distance: the
// stance entry of lean_left_offset_stance (lean > 0) or lean_right_offset_stance
// (S:0x1803554B0 / C:0x1802E3E20; player settings copy at player+0x2B68 client, theater
// offsets +0x2A8 / +0x2B4 in the parser C:0x180311840); drop: lean_down_offset_stance_crouch
// when crouched, else lean_down_offset_stance (S:0x180355310 / C:0x1802E3C70; +0x2E0 / +0x2DC).
// Deviation: INS2 blends the previous stance's values over the stance transition (timer
// player+11952, curve at the shared state); stance transitions are not ported, so the
// current stance's values are used.
void CINSPlayerShared::ApplyLeanEyeOffset( Vector &vecEye, const QAngle &angles ) const
{
	if ( m_iCurrentStance == STANCE_PRONE )
		return;
	const float flLean = -m_flLean;
	const float flAbsLean = fabsf( flLean );
	if ( flAbsLean < 0.01f )
		return;
	Vector vecForward;
	AngleVectors( angles, &vecForward );
	const Vector vecLeft( -vecForward.y, vecForward.x, 0.0f );
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	const Vector &vecDistance = ( flLean > 0.0f ) ? ps.vecLeanLeftOffsetStance : ps.vecLeanRightOffsetStance;
	const float flSide = vecDistance[m_iCurrentStance] * flLean;
	const float flDrop = flAbsLean * ( ( m_iCurrentStance == STANCE_CROUCH ) ? ps.flLeanDownOffsetStanceCrouch : ps.flLeanDownOffsetStance );
	vecEye += vecLeft * flSide;
	vecEye.z -= flDrop;
}

// C:0x180022530 / C:0x1809BFFB0 (INSViewVectors)
void CINSPlayerShared::UpdateStanceBounds()
{
	if ( m_iCurrentStance == STANCE_PRONE )
	{
		m_vecStanceMins = s_vecProneMins;
		m_vecStanceMaxs = s_vecProneMaxs;
	}
	else if ( m_iCurrentStance == STANCE_CROUCH )
	{
		m_vecStanceMins = s_vecDuckMins;
		m_vecStanceMaxs = s_vecDuckMaxs;
	}
	else
	{
		m_vecStanceMins = s_vecStandMins;
		m_vecStanceMaxs = s_vecStandMaxs;
	}
}

const Vector &CINSPlayerShared::GetStanceMins() const
{
	return m_vecStanceMins;
}

const Vector &CINSPlayerShared::GetStanceMaxs() const
{
	return m_vecStanceMaxs;
}

Vector CINSPlayerShared::GetStanceViewOffset() const
{
	if ( m_iCurrentStance == STANCE_PRONE )
		return s_vecProneView;
	if ( m_iCurrentStance == STANCE_CROUCH )
		return IsIronsighted() ? s_vecDuckIronView : s_vecDuckView;
	return s_vecStandView;
}

// S:0x180355280: jump force multiplier from theater frac_jump_force
float CINSPlayerShared::GetJumpFactor() const
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	return ( ps.flFracJumpForce > 0.0f ) ? ps.flFracJumpForce : 1.0f;
}

// S:0x180349500 (CINSPlayer::SetCarryWeight): clamps carry weight to [min_weight, max_weight]
// from theater player_settings (base_player.theater: 60..640) and caps stamina at GetMaxStamina (S:0x180355F00).
void CINSPlayerShared::SetCarryWeight( float flWeight )
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	const float flMin = ( ps.flMinWeight > 0.0f ) ? ps.flMinWeight : 0.0f;
	const float flMax = ( ps.flMaxWeight >= flMin ) ? ps.flMaxWeight : 640.0f;
	m_flCarryWeight = clamp( flWeight, flMin, flMax );
	const float flMaxStamina = GetMaxStamina();
	if ( m_flStamina > flMaxStamina )
		m_flStamina = flMaxStamina;
}

// S:0x18033B9A0 (CINSPlayer::AddCarryWeight)
void CINSPlayerShared::AddCarryWeight( float flDelta )
{
	SetCarryWeight( m_flCarryWeight + flDelta );
}

// S:0x1806B8220 / S:0x18034D530 (NameToGearSlot)
INSGearSlot_t CINSPlayerShared::GearSlotFromName( const char *pszSlotName )
{
	if ( !pszSlotName || !pszSlotName[0] )
		return INS_GEAR_SLOT_INVALID;

	static const char *const s_GearSlotNames[INS_GEAR_SLOT_COUNT] =
	{
		"armor",     // 0
		"head",      // 1
		"vest",      // 2
		"accessory", // 3
		"backpack",  // 4
		"misc1",     // 5
		"misc2",     // 6
	};
	for ( int i = 0; i < INS_GEAR_SLOT_COUNT; ++i )
	{
		if ( !Q_stricmp( pszSlotName, s_GearSlotNames[i] ) )
			return static_cast< INSGearSlot_t >( i );
	}
	return INS_GEAR_SLOT_INVALID;
}

// S:0x1806B8220 / S:0x18034D410 (GearSlotToName)
const char *CINSPlayerShared::GearSlotToName( INSGearSlot_t slot )
{
	static const char *const s_GearSlotNames[INS_GEAR_SLOT_COUNT] =
	{
		"armor", "head", "vest", "accessory", "backpack", "misc1", "misc2"
	};
	if ( slot < 0 || slot >= INS_GEAR_SLOT_COUNT )
		return "";
	return s_GearSlotNames[slot];
}

// S:0x18033F1D0 (CINSPlayer::GiveGear): removes any existing gear in the target slot
// (subtracting its gear_weight), equips the theater gear definition, and adds gear_weight
// to m_flCarryWeight via SetCarryWeight.
bool CINSPlayerShared::EquipGear( const char *pszGearName )
{
	if ( !pszGearName || !pszGearName[0] )
		return false;

	CINSTheater *pTheater = INSTheater();
	if ( !pTheater->IsLoaded() )
		pTheater->Load();

	const INSGearDef_t *pDef = pTheater->FindGear( pszGearName );
	if ( !pDef )
		return false;

	const INSGearSlot_t slot = GearSlotFromName( pDef->gearSlot.Get() );
	if ( slot == INS_GEAR_SLOT_INVALID )
		return false;

	if ( m_pEquippedGear[slot] )
		RemoveGearInSlot( slot );

	m_pEquippedGear[slot] = pDef;
	m_nGearWeight += pDef->nWeight;
	AddCarryWeight( (float)pDef->nWeight );
	return true;
}

// S:0x180347EE0 (CINSPlayer::RemoveGear): subtracts gear_weight and clears the slot.
bool CINSPlayerShared::RemoveGearInSlot( INSGearSlot_t slot )
{
	if ( slot < 0 || slot >= INS_GEAR_SLOT_COUNT )
		return false;
	const INSGearDef_t *pOld = m_pEquippedGear[slot];
	if ( !pOld )
		return false;
	m_pEquippedGear[slot] = NULL;
	m_nGearWeight -= pOld->nWeight;
	if ( m_nGearWeight < 0 )
		m_nGearWeight = 0;
	AddCarryWeight( -(float)pOld->nWeight );
	return true;
}

// S:0x180347C00 (CINSPlayer::RemoveAllGear): clears slots 0..6 and subtracts each gear_weight.
void CINSPlayerShared::RemoveAllGear()
{
	for ( int i = 0; i < INS_GEAR_SLOT_COUNT; ++i )
	{
		if ( m_pEquippedGear[i] )
			RemoveGearInSlot( static_cast< INSGearSlot_t >( i ) );
	}
}

// S:0x180354F00 (CINSPlayer::GetGearInSlot)
const INSGearDef_t *CINSPlayerShared::GetGearInSlot( INSGearSlot_t slot ) const
{
	if ( slot < 0 || slot >= INS_GEAR_SLOT_COUNT )
		return NULL;
	return m_pEquippedGear[slot];
}

void CINSPlayerShared::GetEquippedGearNames( CUtlVector< CUtlString > &outNames ) const
{
	outNames.RemoveAll();
	for ( int i = 0; i < INS_GEAR_SLOT_COUNT; ++i )
	{
		if ( m_pEquippedGear[i] && !m_pEquippedGear[i]->name.IsEmpty() )
			outNames.AddToTail( m_pEquippedGear[i]->name );
	}
}

void CINSPlayerShared::ApplyGearNames( const CUtlVector< CUtlString > &names )
{
	RemoveAllGear();
	for ( int i = 0; i < names.Count(); ++i )
	{
		EquipGear( names[i].Get() );
	}
}

// Sums theater gear extra_ammo for weapon slot (0=primary, 1=secondary, 2=explosive;
// parsed in ParsePlayerGear S:0x180388B90 from default_gear_test.theater).
int CINSPlayerShared::GetExtraAmmoForSlot( int nWeaponSlot ) const
{
	int nTotal = 0;
	for ( int i = 0; i < INS_GEAR_SLOT_COUNT; ++i )
	{
		const INSGearDef_t *pGear = m_pEquippedGear[i];
		if ( !pGear )
			continue;
		if ( nWeaponSlot == 0 )
			nTotal += pGear->nExtraAmmoPrimary;
		else if ( nWeaponSlot == 1 )
			nTotal += pGear->nExtraAmmoSecondary;
		else if ( nWeaponSlot == 2 )
			nTotal += pGear->nExtraAmmoExplosive;
	}
	return nTotal;
}

float CINSPlayerShared::GetIronsightFraction() const
{
	const bool bTarget = IsIronsighted();
	if ( m_flIronsightDuration <= 0.0f )
		return bTarget ? 1.0f : 0.0f;
	const float flElapsed = gpGlobals->curtime - m_flIronsightStartTime;
	const float flT = clamp( flElapsed / m_flIronsightDuration, 0.0f, 1.0f );
	return bTarget ? flT : ( 1.0f - flT );
}

void CINSPlayerShared::SetIronsights( bool bEnable, float flTransitionTime )
{
	if ( IsIronsighted() == bEnable )
		return;
	if ( bEnable )
		AddPlayerFlag( INS_PL_IRONSIGHT );
	else
		RemovePlayerFlag( INS_PL_IRONSIGHT );
	m_flIronsightStartTime = gpGlobals->curtime;
	m_flIronsightDuration = MAX( flTransitionTime, 0.01f );
}

float CINSPlayerShared::GetAcceleration() const
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	return ps.accelByWeight.Evaluate( m_flCarryWeight, 4.15f );
}

float CINSPlayerShared::GetDeceleration() const
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	return ps.decelByWeight.Evaluate( m_flCarryWeight, 350.0f );
}

float CINSPlayerShared::GetFriction() const
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	return ps.frictionByWeight.Evaluate( m_flCarryWeight, 4.5f );
}

float CINSPlayerShared::GetBaseStanceSpeed() const
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	if ( m_iCurrentStance == STANCE_PRONE )
		return ps.flSpeedProne;
	if ( m_iCurrentStance == STANCE_CROUCH )
		return IsWalking() ? ps.flSpeedCrouchWalk : ps.flSpeedCrouchRun;
	if ( IsSprinting() && m_flStamina > 0.0f )
		return ps.flSpeedSprint;
	if ( IsWalking() )
		return ps.flSpeedWalk;
	return ps.flSpeedRun;
}

// S:0x18035B360 (CINSPlayer::SetSliding): evaluates theater slide SpeedByWeight & DistanceByWeight curves.
float CINSPlayerShared::GetSlideSpeed() const
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	return ps.slideSpeedByWeight.Evaluate( m_flCarryWeight, 240.0f );
}

float CINSPlayerShared::GetSlideDistance() const
{
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	return ps.slideDistanceByWeight.Evaluate( m_flCarryWeight, 0.6f );
}

// Per-player storage (indexed by entindex 1..MAX_PLAYERS)
struct INSPlayerSharedSlot_t
{
	CBasePlayer *pOwner;
	CINSPlayerShared shared;
};

static INSPlayerSharedSlot_t s_INSPlayerShared[MAX_PLAYERS + 1];

CINSPlayerShared *INS2_GetPlayerShared( CBasePlayer *pPlayer )
{
	if ( !pPlayer )
		return NULL;
	const int idx = pPlayer->entindex();
	if ( idx < 1 || idx > MAX_PLAYERS )
		return NULL;
	if ( s_INSPlayerShared[idx].pOwner != pPlayer )
	{
		s_INSPlayerShared[idx].pOwner = pPlayer;
		s_INSPlayerShared[idx].shared.Reset();
	}
	return &s_INSPlayerShared[idx].shared;
}

void INS2_ResetPlayerShared( CBasePlayer *pPlayer )
{
	if ( !pPlayer )
		return;
	const int idx = pPlayer->entindex();
	if ( idx < 1 || idx > MAX_PLAYERS )
		return;
	s_INSPlayerShared[idx].pOwner = pPlayer;
	s_INSPlayerShared[idx].shared.Reset();
}

// Networked + predicted copies of the stance, player flags, carry weight and the movement
// state later commands read (stamina, lean, sprint/slide timestamps) live on CTerrorPlayer
// (m_iINS* / m_flINS*, INSURGENCY2 only). Movement pulls them before a command and pushes
// them back after, so client prediction replays start from the predicted values and remote
// players see the server state. The server owns the shared state (gear/weapon changes,
// resets), so only the client pulls the non-stance fields.
void INS2_PullPlayerNetState( CBasePlayer *pPlayer )
{
	CTerrorPlayer *pTerror = ToTerrorPlayer( pPlayer );
	CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer );
	if ( !pTerror || !pShared )
		return;
	pShared->m_iPlayerFlags = pTerror->m_iINSPlayerFlags;
	if ( pShared->m_iCurrentStance != pTerror->m_iINSStance )
	{
		pShared->m_iCurrentStance = pTerror->m_iINSStance;
		pShared->UpdateStanceBounds();
	}
#ifdef CLIENT_DLL
	if ( pShared->GetCarryWeight() != pTerror->m_flINSCarryWeight )
		pShared->SetCarryWeight( pTerror->m_flINSCarryWeight );
	pShared->m_flStamina = pTerror->m_flINSStamina;
	pShared->m_flLean = pTerror->m_flINSLean;
	pShared->m_flSprintTime = pTerror->m_flINSSprintTime;
	pShared->m_flFinishSprintTime = pTerror->m_flINSFinishSprintTime;
	pShared->m_flSlideTime = pTerror->m_flINSSlideTime;
#endif
}

void INS2_PushPlayerNetState( CBasePlayer *pPlayer )
{
	CTerrorPlayer *pTerror = ToTerrorPlayer( pPlayer );
	CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer );
	if ( !pTerror || !pShared )
		return;
	if ( pTerror->m_iINSStance != pShared->m_iCurrentStance )
		pTerror->m_iINSStance = pShared->m_iCurrentStance;
	if ( pTerror->m_iINSPlayerFlags != pShared->m_iPlayerFlags )
		pTerror->m_iINSPlayerFlags = pShared->m_iPlayerFlags;
#ifdef GAME_DLL
	if ( pTerror->m_flINSCarryWeight != pShared->GetCarryWeight() )
		pTerror->m_flINSCarryWeight = pShared->GetCarryWeight();
#endif
	if ( pTerror->m_flINSStamina != pShared->m_flStamina )
		pTerror->m_flINSStamina = pShared->m_flStamina;
	if ( pTerror->m_flINSLean != pShared->m_flLean )
		pTerror->m_flINSLean = pShared->m_flLean;
	if ( pTerror->m_flINSSprintTime != pShared->m_flSprintTime )
		pTerror->m_flINSSprintTime = pShared->m_flSprintTime;
	if ( pTerror->m_flINSFinishSprintTime != pShared->m_flFinishSprintTime )
		pTerror->m_flINSFinishSprintTime = pShared->m_flFinishSprintTime;
	if ( pTerror->m_flINSSlideTime != pShared->m_flSlideTime )
		pTerror->m_flINSSlideTime = pShared->m_flSlideTime;
}

int INS2_GetNetStance( CBasePlayer *pPlayer )
{
	CTerrorPlayer *pTerror = ToTerrorPlayer( pPlayer );
	return pTerror ? (int)pTerror->m_iINSStance : STANCE_STAND;
}

void INS2_ApplyPlayerLeanEyeOffset( CBasePlayer *pPlayer, Vector &vecEye, const QAngle &angles )
{
	CTerrorPlayer *pTerror = ToTerrorPlayer( pPlayer );
	if ( !pTerror || !pTerror->IsAlive() || pTerror->IsIncapacitated() || pTerror->m_isHangingFromLedge )
		return;
	const int nTeam = pTerror->GetTeamNumber();
	if ( nTeam != TEAM_SURVIVOR && nTeam != TEAM_L4D1_SURVIVOR )
		return;
	if ( const CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer ) )
		pShared->ApplyLeanEyeOffset( vecEye, angles );
}
