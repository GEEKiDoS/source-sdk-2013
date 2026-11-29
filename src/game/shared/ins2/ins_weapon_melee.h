//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSWeaponMeleeBase — INS2 melee swing combo + L4D2 shove via
//          CTerrorPlayer::TraceTerrorShove.
//          Ported from INS2 S:0x1803b0620 / S:0x1803b0740 / S:0x1803affa0 /
//          S:0x1803b0950 / S:0x1803b03e0 / S:0x1803578e0 (client C:0x1803a1aa0 /
//          C:0x1803a1bd0 / C:0x1803a1570 / C:0x1803a1d80 / C:0x1803a1950).
//=============================================================================//
#ifndef INS_WEAPON_MELEE_H
#define INS_WEAPON_MELEE_H
#ifdef _WIN32
#pragma once
#endif

#include "ins2/ins_weapon_entity.h"
#include "util_shared.h"
#include "utlvector.h"

#ifdef CLIENT_DLL
#define CINSWeaponMeleeBase C_INSWeaponMeleeBase
#endif

class CINSWeaponMeleeBase : public CWeaponINSBase
{
public:
	DECLARE_CLASS( CINSWeaponMeleeBase, CWeaponINSBase );
	DECLARE_NETWORKCLASS();
	DECLARE_PREDICTABLE();

	CINSWeaponMeleeBase();

	virtual bool Holster( CBaseCombatWeapon *pSwitchingTo = NULL );
	virtual void PrimaryAttack();
	virtual void SecondaryAttack();
	virtual void ItemPostFrame();
	virtual bool CanIronsight() const { return false; }

#ifdef GAME_DLL
	// Deviation (user request, 2026-11-28): +melee. Becomes active without the draw animation,
	// swings at once, and switches back to pReturn (with its draw) when no swing is pending.
	void StartQuickMelee( CBaseCombatWeapon *pReturn );
#endif

protected:
	// INS2 melee swing (S:0x1803b0740 / S:0x1803affa0 / S:0x1803b0950)
	void StartINSMeleeSwing( CBasePlayer *pOwner );
	void UpdateINSMeleeSwing( CBasePlayer *pOwner );
	bool TraceINSMeleeHit( CBasePlayer *pOwner, const Vector &vecDir );

	// L4D2 shove sweep (approved non-stock feature; driven like CTerrorWeapon::Swing/UpdateSwing)
	void StartL4D2Shove( CBasePlayer *pOwner );
	void UpdateL4D2Shove( CBasePlayer *pOwner );
	void CancelL4D2Shove();

	CNetworkVar( int, m_iSwingIndex );
	CNetworkVar( float, m_flLastAttackTime );
	CNetworkVar( bool, m_bINSMeleeSwinging );
	CNetworkVar( float, m_flINSMeleeSwingStartTime );
	CNetworkVar( float, m_flINSMeleeSwingDuration );
	CNetworkVar( int, m_iActiveSwingIndex );

	Vector m_vecLastMeleeSwingDir;
	CUtlVectorFixed< EHANDLE, 128 > m_meleeHitEntities;

	// L4D2 shove state (CTerrorWeapon::Swing / UpdateSwing in terror_weapon.cpp:691-891)
	bool m_bShoveInProgress;
	float m_flShoveStartTime;
	float m_flShoveDuration;
	float m_flShoveRange;
	int m_nShoveFrames;
	Vector m_vecLastShoveDir;
	CUtlVectorFixed< EHANDLE, 128 > m_shoveAffectedEntities;
	CountdownTimer m_shoveHitSoundTimer;
	bool m_bReleasedAltFire;
	// +melee: weapon to switch back to, and a swing requested during the current one.
	CHandle< CBaseCombatWeapon > m_hQuickMeleeReturn;
	bool m_bQuickMeleeQueued;
private:
	CINSWeaponMeleeBase( const CINSWeaponMeleeBase & );
};

#endif // INS_WEAPON_MELEE_H
