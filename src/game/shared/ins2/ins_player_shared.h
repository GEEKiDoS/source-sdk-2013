//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 shared player state (stance, lean, ironsights, focus,
//          stamina, weight) matching DT_INSPlayerShared (S:0x18095DE50).
//
//=============================================================================//
#ifndef INS_PLAYER_SHARED_H
#define INS_PLAYER_SHARED_H
#ifdef _WIN32
#pragma once
#endif

#include "networkvar.h"
#include "predictable_entity.h"
#include "utlvector.h"
#include "shareddefs.h"
#include "ins2/ins_theater.h"
// INS2 stances (m_iCurrentStance / m_iDesiredStance / m_iLastStance)
enum INSStance_t
{
	STANCE_STAND = 0,
	STANCE_CROUCH = 1,
	STANCE_PRONE = 2,
};

// INS2 lean types (m_iLeanType / m_iDesiredLeanType)
enum INSLeanType_t
{
	LEAN_NONE = 0,
	LEAN_LEFT = 1,
	LEAN_RIGHT = 2,
	INS_LEAN_NONE = LEAN_NONE,
	INS_LEAN_LEFT = LEAN_LEFT,
	INS_LEAN_RIGHT = LEAN_RIGHT,
};
// INS2 player flags (m_iPlayerFlags, 13-bit unsigned; verified from C:0x1802E9910, C:0x1802E96A0, C:0x1802E8630)
enum INSPlayerFlags_t
{
	INS_PL_IRONSIGHT   = ( 1 << 0 ),  // 0x001
	INS_PL_BIPOD       = ( 1 << 1 ),  // 0x002
	INS_PL_SPRINTING   = ( 1 << 2 ),  // 0x004
	INS_PL_WALKING     = ( 1 << 3 ),  // 0x008
	INS_PL_FOCUSING    = ( 1 << 4 ),  // 0x010
	INS_PL_SLIDING     = ( 1 << 6 ),  // 0x040
	INS_PL_PRONE_LOCK  = ( 1 << 7 ),  // 0x080
};

// INS2 gear slots (S:0x1806B8220, GearSlotToName S:0x18034D410, NameToGearSlot S:0x18034D530)
enum INSGearSlot_t
{
	INS_GEAR_SLOT_INVALID   = -1,
	INS_GEAR_SLOT_ARMOR     = 0,  // "armor"
	INS_GEAR_SLOT_HEAD      = 1,  // "head"
	INS_GEAR_SLOT_VEST      = 2,  // "vest"
	INS_GEAR_SLOT_ACCESSORY = 3,  // "accessory"
	INS_GEAR_SLOT_BACKPACK  = 4,  // "backpack"
	INS_GEAR_SLOT_MISC1     = 5,  // "misc1"
	INS_GEAR_SLOT_MISC2     = 6,  // "misc2"
	INS_GEAR_SLOT_COUNT     = 7,
};

class CINSPlayerShared
{
public:
	DECLARE_CLASS_NOBASE( CINSPlayerShared );
	DECLARE_PREDICTABLE();

	CINSPlayerShared();
	void Reset();

	int GetCurrentStance() const { return m_iCurrentStance; }
	int GetDesiredStance() const { return m_iDesiredStance; }
	int GetLastStance() const { return m_iLastStance; }
	void SetStance( int nStance );
	void SetDesiredStance( int nStance ) { m_iDesiredStance = nStance; }

	int GetLeanType() const { return m_iLeanType; }
	int GetDesiredLeanType() const { return m_iDesiredLeanType; }
	float GetLean() const { return m_flLean; }
	void SetLeanType( int nLean ) { m_iLeanType = nLean; }
	void SetDesiredLeanType( int nLean ) { m_iDesiredLeanType = nLean; }
	void SetLean( float flLean ) { m_flLean = flLean; }

	int GetPlayerFlags() const { return m_iPlayerFlags; }
	bool HasPlayerFlag( int nFlag ) const { return ( m_iPlayerFlags & nFlag ) != 0; }
	void AddPlayerFlag( int nFlag ) { m_iPlayerFlags |= nFlag; }
	void RemovePlayerFlag( int nFlag ) { m_iPlayerFlags &= ~nFlag; }

	bool IsSprinting() const { return HasPlayerFlag( INS_PL_SPRINTING ); }
	bool IsWalking() const { return HasPlayerFlag( INS_PL_WALKING ); }
	bool IsIronsighted() const { return HasPlayerFlag( INS_PL_IRONSIGHT ); }
	bool IsFocusing() const { return HasPlayerFlag( INS_PL_FOCUSING ); }
	bool IsBipodDeployed() const { return HasPlayerFlag( INS_PL_BIPOD ); }
	bool IsSliding() const { return HasPlayerFlag( INS_PL_SLIDING ); }
	bool IsProne() const { return m_iCurrentStance == STANCE_PRONE; }
	bool IsCrouched() const { return m_iCurrentStance == STANCE_CROUCH; }

	void SetIronsighted( bool bEnable ) { SetIronsights( bEnable, m_flIronsightDuration ); }
	void SetFocusing( bool bEnable ) { if ( bEnable ) AddPlayerFlag( INS_PL_FOCUSING ); else RemovePlayerFlag( INS_PL_FOCUSING ); }
	void SetBipodDeployed( bool bEnable ) { if ( bEnable ) AddPlayerFlag( INS_PL_BIPOD ); else RemovePlayerFlag( INS_PL_BIPOD ); }
	float GetStamina() const { return m_flStamina; }
	float GetMaxStamina() const;
	void SetStamina( float flVal );
	void ConsumeStamina( float flAmount );
	void UpdateStamina( float flDt, bool bMoving, bool bSprinting );
	float GetStaminaRegainRate( bool bMoving ) const;

	// INS2 sprint / slide / lean state machines (C:0x1802E5460, C:0x1802E22E0, C:0x1802E4BD0)
	bool CanSprint( float flForwardMove ) const;
	bool CanStartSprint( float flForwardMove ) const;
	void SetSprinting( bool bSprinting, float flCurTime );
	void UpdateSprint( float flCurTime, float flForwardMove, bool bSprintHeld );

	bool CanSlide( float flCurTime, float flSpeed2D ) const;
	void SetSliding( bool bSliding, float flCurTime );

	bool CanLean() const;
	void SetLean( int nLeanType );
	void UpdateLean( float flDt, bool bLeanLeft, bool bLeanRight );
	// Eye offset of the current lean (S:0x1803518C0 / C:0x1802DFE30) along the horizontal
	// left axis of angles; applied to the shoot position and the first-person camera.
	void ApplyLeanEyeOffset( Vector &vecEye, const QAngle &angles ) const;

	// INS2 stance hull & view vectors (C:0x180022530 / C:0x1809BFFB0)
	const Vector &GetStanceMins() const;
	const Vector &GetStanceMaxs() const;
	Vector GetStanceViewOffset() const;
	void UpdateStanceBounds();

	// Jump force multiplier from theater frac_jump_force & carry weight (S:0x180355280)
	float GetJumpFactor() const;
	// Carry weight (S:0x180356170 GetCarryWeight, S:0x180349500 SetCarryWeight, S:0x18033B9A0 AddCarryWeight)
	float GetCarryWeight() const { return m_flCarryWeight; }
	void SetCarryWeight( float flWeight );
	void AddCarryWeight( float flDelta );

	// Per-player gear slot storage (m_iMyGear S:0x180354F00, GiveGear S:0x18033F1D0,
	// RemoveGear S:0x180347EE0, RemoveAllGear S:0x180347C00)
	static INSGearSlot_t GearSlotFromName( const char *pszSlotName );
	static const char *GearSlotToName( INSGearSlot_t slot );
	bool EquipGear( const char *pszGearName );
	bool RemoveGearInSlot( INSGearSlot_t slot );
	void RemoveAllGear();
	const INSGearDef_t *GetGearInSlot( INSGearSlot_t slot ) const;
	void GetEquippedGearNames( CUtlVector< CUtlString > &outNames ) const;
	void ApplyGearNames( const CUtlVector< CUtlString > &names );
	int GetGearWeight() const { return m_nGearWeight; }
	int GetExtraAmmoForSlot( int nWeaponSlot ) const;

	float GetPivotYaw() const { return m_flPivotYaw; }
	void SetPivotYaw( float flYaw ) { m_flPivotYaw = flYaw; }

	float GetIronsightFraction() const;
	void SetIronsights( bool bEnable, float flTransitionTime );

	// Derived movement parameters from theater curves at current carry weight
	float GetAcceleration() const;
	float GetDeceleration() const;
	float GetFriction() const;
	float GetBaseStanceSpeed() const;
	float GetSlideSpeed() const;
	float GetSlideDistance() const;

public:
	int m_iPlayerFlags;
	int m_nPlayerSpecialRole;
	int m_iLeanType;
	int m_iDesiredLeanType;
	float m_flLean;
	int m_iCurrentStance;
	int m_iLastStance;
	int m_iDesiredStance;
	float m_flPivotYaw;
	float m_flViewOffsetBipod;
	Vector m_vecBipodPosition;

	bool m_bAllowTeamChange;
	bool m_bJumping;
	float m_flNextStanceThreshold;
	bool m_bCrouchToggled;

	float m_flStamina;
	float m_flCarryWeight;
	float m_flIronsightStartTime;
	float m_flIronsightDuration;
	float m_flSprintTime;
	float m_flFinishSprintTime;
	bool m_bWasSliding;
	float m_flSlideTime;
	float m_flStanceTransTime;
	Vector m_vecStanceMins;
	Vector m_vecStanceMaxs;
	const INSGearDef_t *m_pEquippedGear[INS_GEAR_SLOT_COUNT];
	int m_nGearWeight;
#ifdef CLIENT_DLL
	// C_INSPlayer camera recoil (player+12240..12264; written by ApplyRecoil C:0x1802E5760,
	// applied per frame by C:0x1802EB760, reset by C:0x1802E8BF0).
	float m_flRecoilKickTime;
	float m_flRecoilPitchAccum;
	float m_flRecoilYawAccum;
	float m_flRecoilReturnAccum;
	float m_flRecoilReturnStart;
	float m_flRecoilReturnSpeed;
	float m_flRecoilReturnFrac;
	// C_INSPlayer weapon aim cache (player+8356 origin, +8368 angles): written per frame for the
	// local player (C:0x1802C2DD0), sent in the usercmd (C:0x1802C11D0) and read by the
	// holographic reticle (C:0x1803A5FE0).
	Vector m_vecAimOrigin;
	QAngle m_angAim;
#endif
};

// Per-player CINSPlayerShared storage (1..MAX_PLAYERS) for shared movement/prediction
class CBasePlayer;
CINSPlayerShared *INS2_GetPlayerShared( CBasePlayer *pPlayer );
void INS2_ResetPlayerShared( CBasePlayer *pPlayer );
void INS2_PullPlayerNetState( CBasePlayer *pPlayer );
void INS2_PushPlayerNetState( CBasePlayer *pPlayer );
int INS2_GetNetStance( CBasePlayer *pPlayer );
// ApplyLeanEyeOffset for an alive, non-incapacitated survivor (the INS2 gate S:0x180357EE0
// accepts only active combatants); no-op for anyone else.
void INS2_ApplyPlayerLeanEyeOffset( CBasePlayer *pPlayer, Vector &vecEye, const QAngle &angles );

#endif // INS_PLAYER_SHARED_H
