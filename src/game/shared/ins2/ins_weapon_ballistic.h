//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSWeaponBallistic — ballistic firearms (firemodes, burst,
//          recoil, spread, BulletPenetrationPower penetration, reload).
//          Ported from INS2 S:0x18039DF90 / S:0x18039DCF0 / S:0x18039E1A0 /
//          S:0x18039D160 / S:0x18039D850 / S:0x1803A74B0 / S:0x18032E860 / S:0x18032F640.
//
//=============================================================================//
#ifndef INS_WEAPON_BALLISTIC_H
#define INS_WEAPON_BALLISTIC_H
#ifdef _WIN32
#pragma once
#endif

#include "ins2/ins_weapon_entity.h"

#ifdef CLIENT_DLL
#define CINSWeaponBallistic C_INSWeaponBallistic
#endif

class CINSWeaponBallistic : public CWeaponINSBase
{
public:
	DECLARE_CLASS( CINSWeaponBallistic, CWeaponINSBase );
	DECLARE_NETWORKCLASS();
	DECLARE_PREDICTABLE();

	CINSWeaponBallistic();

	virtual void PrimaryAttack();
	virtual void ItemPostFrame();
	virtual bool Reload();
	virtual void FinishReload();
	virtual bool Holster( CBaseCombatWeapon *pSwitchingTo = NULL );

protected:
	virtual void CheckINSReload();
	void FireSingleRound();
	void FireINSBullets( CBasePlayer *pOwner, const Vector &vecSrc, const QAngle &angShoot, int nRoundsLoaded );
	float ComputeSpreadMultiplier( CBasePlayer *pOwner ) const;
	float GetSurfacePenetrationPower( surfacedata_t *pSurf ) const;

private:
	// S:0x18039DAE0 (vfunc +3744) with 5 / 6: the current fire mode is bolt or pump.
	bool IsBoltOrPumpMode() const;
	// S:0x1803A98E0: the shot about to be fired is the last loaded round.
	bool IsLastRound() const;
	// S:0x18039CA00 (vfunc +3240): no burst in progress (S:0x1803A2410 restrictions unresolved).
	bool CanReloadINS() const;
	// S:0x18039CA20 (vfunc +3696): closed bolt chambers a clip round; clears the cycle state.
	void ChamberRound();
	// S:0x18039CE30 (vfunc +3720): round consumption after a shot.
	void ConsumeShotRound();
	int GetINSFireActivity();         // S:0x18039D6A0 / S:0x1803A6B40 / S:0x1803A7330
	int GetCycleActivity();           // S:0x18039D520
	int GetReloadStartActivity();     // S:0x1803A6E70 / S:0x1803A72B0 + S:0x1803ABE50 suffixes
	int GetReloadInsertActivity();    // S:0x1803A6F80
	int GetReloadEndActivity();       // S:0x1803A7020
	// S:0x1803AC990 + S:0x1803ACB60: play, next attacks = curtime + duration / rate.
	float PlayINSActivity( int iActivity, float flRate );
	void ScheduleReloadInsertEvent();
	void StartCycle();                // S:0x18039C760
	void FinishCycle();               // S:0x18039CF60
	void ReloadNextStage();           // S:0x1803AC370 (vfunc +3168)
	void ReloadInsertEvent();         // S:0x1803A8330 (vfunc +3176, viewmodel event 46)
	void AbortINSReload();            // S:0x1803A0F50 (vfunc +2264)

	// +18820: 0 ready, 1 a bolt/pump cycle is owed, 2 cycling.
	CNetworkVar( int, m_iINSCycleState );
	// +18484: 0 none, 1 started, 2 start shell loaded, 3 inserting, 4 insert shell loaded.
	CNetworkVar( int, m_iINSReloadState );
	// +18492: the single-load reload ends after the current stage.
	CNetworkVar( bool, m_bINSReloadInterrupt );
	// Time of the current stage's viewmodel event 46 (INS2 runs it from the viewmodel's anim
	// events, S:0x1803A8200); <= 0 when none is pending.
	CNetworkVar( float, m_flINSReloadEventTime );

	CINSWeaponBallistic( const CINSWeaponBallistic & );
};

#endif // INS_WEAPON_BALLISTIC_H
