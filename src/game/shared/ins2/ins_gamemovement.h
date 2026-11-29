//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 GameMovement (deriving from CTerrorGameMovement so
//          L4D2 ladders, elevators, SI pins, and horde wading stay intact
//          while survivor ground movement uses INS2 theater curves, stance
//          hulls, stamina/sprint/slide/lean, and jump physics).
//          All 33 overrides from CINSGameMovement vtable (S:0x1806b4ff0).
//
//=============================================================================//
#ifndef INS_GAMEMOVEMENT_H
#define INS_GAMEMOVEMENT_H
#ifdef _WIN32
#pragma once
#endif

#include "l4d2/player/terror_gamemovement.h"

class CINSPlayerShared;

class CINSGameMovement : public CTerrorGameMovement
{
public:
	DECLARE_CLASS( CINSGameMovement, CTerrorGameMovement );

	CINSGameMovement();
	virtual ~CINSGameMovement(); // Slot 0: S:0x180330a10

	// Slot 1: S:0x1803353f0
	virtual void ProcessMovement( CBasePlayer *pPlayer, CMoveData *pMove ) OVERRIDE;

	// Slots 6-8: S:0x180333550, S:0x180333530, S:0x180333560
	virtual Vector GetPlayerMins( bool ducked ) const OVERRIDE;
	virtual Vector GetPlayerMaxs( bool ducked ) const OVERRIDE;
	virtual Vector GetPlayerViewOffset( bool ducked ) const OVERRIDE;

	// Slot 11: S:0x180336860 (INS2/CS:GO branch virtual)
	virtual void UnblockPusher( CBasePlayer *pPlayer, CBaseEntity *pPusher );

	// Slot 12: S:0x180336070 (INS2-specific; no base virtual in SDK2013 CGameMovement)
	void SetupMovementBounds( CMoveData *pMove );

	// Slots 13-14: S:0x180333540, S:0x180333520 (match CGameMovement::GetPlayerMins/Maxs(void) return Vector)
	virtual Vector GetPlayerMins( void ) const OVERRIDE;
	virtual Vector GetPlayerMaxs( void ) const OVERRIDE;
	// Slot 15: S:0x1803366b0
	virtual void TracePlayerBBox( const Vector &start, const Vector &end, unsigned int fMask, int collisionGroup, trace_t &pm ) OVERRIDE;

	// Slot 16: S:0x1803353b0
	virtual unsigned int PlayerSolidMask( bool brushOnly = false, CBasePlayer *testPlayer = NULL ) OVERRIDE;

	// Slot 17: S:0x180334f00
	virtual void PlayerMove( void ) OVERRIDE;

	// Slot 25: S:0x180330e80
	virtual void AirMove( void ) OVERRIDE;

	// Slot 26: S:0x180330ea0
	virtual bool CanAccelerate( void ) OVERRIDE;

	// Slot 28: S:0x180337c30
	virtual void WalkMove( void ) OVERRIDE;

	// Slot 30: S:0x180333470
	virtual void FullWalkMove( void ) OVERRIDE;

	// Slot 38: S:0x180331330
	virtual bool CheckJumpButton( void ) OVERRIDE;

	// Slots 42-46: S:0x180333e40, S:0x180334c90, S:0x180333e20, S:0x18018fbc0, S:0x180332d80
	virtual bool LadderMove( void ) OVERRIDE;
	virtual bool OnLadder( trace_t &trace ) OVERRIDE;
	virtual float LadderDistance( void ) const OVERRIDE;
	virtual unsigned int LadderMask( void ) const OVERRIDE;
	virtual float ClimbSpeed( void ) const OVERRIDE;

	// Slots 48-50: INS2 branch-specific virtuals (S:0x1803337d0, S:0x1803334e0/C:0x1802d8770, S:0x1803334b0/C:0x1802d8740)
	virtual void OnTryPlayerMoveCollision( trace_t &pm ) OVERRIDE;
	virtual float GetFriction( CBasePlayer *pPlayer ) const;
	virtual float GetAccelerate( CBasePlayer *pPlayer ) const;
	// INS2 base CGameMovement::Accelerate (S:0x180139850) / Friction (S:0x18013D030)
	virtual void Accelerate( Vector &wishdir, float wishspeed, float accel ) OVERRIDE;
	virtual void Friction( void ) OVERRIDE;
	// Slot 52: S:0x1803322c0. INS2 survivors: nearest-free-position unstuck (start-solid or wedged), no teleport.
	virtual int CheckStuck( void ) OVERRIDE;
	// L4D2 stuck gate (CTerrorGameMovement::CanCheckStuck S2D33F0) without its L4D2 activity list.
	virtual bool CanCheckStuck() OVERRIDE;

	// Slot 53: S:0x180332b20
	virtual bool CheckWater( void ) OVERRIDE;

	// Slot 56: S:0x1803315a0
	virtual void CheckParameters( void ) OVERRIDE;

	// Slot 59: S:0x180335370
	virtual void PlayerRoughLandingEffects( float fvol ) OVERRIDE;

	// Slots 60, 65: S:0x180294b30 (nullsub_1 in INS2; handled by stance system; UpdateDuckJumpEyeOffset is non-virtual in SDK2013)
	virtual void Duck( void ) OVERRIDE;
	void UpdateDuckJumpEyeOffset( void );
	// Slot 74: S:0x180335aa0
	virtual void SetGroundEntity( trace_t *pm ) OVERRIDE;

	// Slot 76: S:0x180334c20
	virtual ITraceFilter *LockTraceFilter( int collisionGroup );

	// L4D2 ground move (CTerrorGameMovement::TryGroundMove) hull: INS2 traces every survivor
	// move with the stance hull (GetPlayerMins/Maxs(void), S:0x180333540/520).
	virtual void GetGroundMoveHull( const CTerrorPlayer *movingPlayer, Vector &mins, Vector &maxs ) const OVERRIDE;

	// INS2 recoil punch decay (C:0x1802EB1A0) for survivors; the incapacitated roll and other
	// teams keep CTerrorGameMovement::DecayPunchAngle.
	virtual void DecayPunchAngle() OVERRIDE;

private:
	static bool IsINSSurvivor( const CTerrorPlayer *pPlayer );
	static bool IsINSSurvivorMobile( const CTerrorPlayer *pPlayer );
	bool IsINSSurvivor() const { return IsINSSurvivor( m_pTerrorPlayer ); }
	bool IsINSSurvivorMobile() const { return IsINSSurvivorMobile( m_pTerrorPlayer ); }
	CINSPlayerShared *GetINSShared() const;
	void UpdateINSStanceAndStates();
	bool CanINSJump() const;
	bool HasINSFreeDirection( const Vector &origin );
	bool FindINSUnstuckPosition( bool bMobile, Vector &result );
};

#endif // INS_GAMEMOVEMENT_H
