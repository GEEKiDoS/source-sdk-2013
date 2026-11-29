//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 player animation state for Security soldiers
//          (human survivors and survivor bots, remote 3P and server).
//          Ported from INS2 CINSPlayerAnimState (C:0x1806f5f38 / S:0x1806bc538):
//            - Translates locomotion/stance/gesture activities using theater
//              act_table into INS2 ACT_<base>_<TABLE> activities
//            - Drives INS2 pose parameters (body_pitch, body_yaw, body_height,
//              move_x, move_y) with exact INS2 sign/range conventions
//            - Prevents fallback to sequence 0 (ragdoll bind pose)
//
//=============================================================================//
#ifndef INS_PLAYERANIMSTATE_H
#define INS_PLAYERANIMSTATE_H
#ifdef _WIN32
#pragma once
#endif

#include "l4d2/player/terror_playeranimstate.h"

class CINSPlayerAnimState : public CTerrorPlayerAnimState
{
public:
	DECLARE_CLASS( CINSPlayerAnimState, CTerrorPlayerAnimState );

	explicit CINSPlayerAnimState( CTerrorPlayer *pPlayer );

	virtual void ClearAnimationState() OVERRIDE;
	virtual void DoAnimationEvent( PlayerAnimEvent_t event, int nData = 0 ) OVERRIDE;
	virtual Activity TranslateActivity( Activity activity ) OVERRIDE;
	virtual void RestartGesture( int iGestureSlot, Activity iGestureActivity, bool bAutoKill = true, bool bLooping = false ) OVERRIDE;
	virtual void Update( float eyeYaw, float eyePitch ) OVERRIDE;
	virtual void FireEvent( const Vector &origin, const QAngle &angles, int event, const char *options ) OVERRIDE;
	virtual void RestartMainSequence() OVERRIDE;

protected:
	virtual bool HandleJumping( Activity &idealActivity ) OVERRIDE;
	virtual bool HandleDucking( Activity &idealActivity ) OVERRIDE;
	virtual bool HandleMoving( Activity &idealActivity ) OVERRIDE;
	virtual void ComputePoseParam_MoveYaw( CStudioHdr *pStudioHdr ) OVERRIDE;
	virtual void ComputePoseParam_AimPitch( CStudioHdr *pStudioHdr ) OVERRIDE;
	virtual void ComputePoseParam_AimYaw( CStudioHdr *pStudioHdr ) OVERRIDE;
	virtual double GetCurrentMaxGroundSpeed() OVERRIDE;

private:
	bool IsINSControlled() const;
	bool IsWeaponIronsighted() const;
	bool IsWeaponMelee() const;
	const char *GetActiveWeaponActTable() const;
	// INS2 activity base name for the L4D2 / MP activities TranslateActivity maps, else NULL.
	const char *GetINSActivityBase( Activity activity );
	Activity LookupINS2Activity( const char *pszBase, const char *pszTable ) const;
	void ComputePoseParam_BodyHeight( CStudioHdr *pStudioHdr );
	bool HandleINSSlide( Activity &idealActivity );
	bool HandleINSStanceTransition( Activity &idealActivity );
	void EnsureValidClientSequence();
	// L4D2 main activities with no INS2 sequence (pounced / getting up, jockey ridden, tank punch
	// land, ...): the L4D2 state machine waits for the main sequence's cycle to pass 0.99, which
	// the looping INS2 idle stand-in never reported reliably (victims stayed "getting up"). The
	// stand-in is held and its cycle runs over the L4D2 survivor sequence's duration.
	void UpdateUntranslatedMainSequence();
	static float GetL4D2SurvivorActivityDuration( Activity activity );
	Activity m_eUntranslatedActivity;
	float m_flUntranslatedStart;
	float m_flUntranslatedDuration;

	bool m_bINSAirborne;
	float m_flINSJumpStartTime;
	int m_nINSBodyHeightPoseParam;
	bool m_bINSSlideAnim;              // player+12220: the slide animation runs
	bool m_bINSStanceTransition;       // animstate+300: a stance transition plays
	int m_iINSTransitionTarget;        // animstate+316: stance the transition goes to
	int m_iINSCurrentStance;
	int m_iINSLastStance;              // player+11976: stance before the current one
};

#endif // INS_PLAYERANIMSTATE_H
