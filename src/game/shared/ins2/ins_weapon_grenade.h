//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSGrenadeBase — INS2 thrown/cooked grenades & C4/IED detonators
//          (M67 frag, M18 smoke, M84 flash, AN-M14 incendiary, Molotov, F1, C4/IED).
//          Ported from S:0x180399930 / S:0x180399e30 / S:0x1803995c0 / S:0x180399a50 /
//          S:0x180398270 / S:0x18039a110 / S:0x180398770 / S:0x180398ca0 / S:0x180398a00
//          (client C:0x18038dc20 / C:0x18038ded0 / C:0x18038d8e0 / C:0x18038e0d0).
//=============================================================================//
#ifndef INS_WEAPON_GRENADE_H
#define INS_WEAPON_GRENADE_H
#ifdef _WIN32
#pragma once
#endif

#include "ins2/ins_weapon_entity.h"

#ifdef CLIENT_DLL
#define CINSGrenadeBase C_INSGrenadeBase
#endif

class CINSGrenadeBase : public CWeaponINSBase
{
public:
	DECLARE_CLASS( CINSGrenadeBase, CWeaponINSBase );
	DECLARE_NETWORKCLASS();
	DECLARE_PREDICTABLE();

	CINSGrenadeBase();

	virtual bool Deploy();
	virtual bool Holster( CBaseCombatWeapon *pSwitchingTo = NULL );
	virtual void PrimaryAttack();
	virtual void SecondaryAttack();
	virtual void ItemPostFrame();
	virtual bool CanIronsight() const { return false; }

protected:
	// S:0x180399F30 (pull pin), S:0x180399A50 (cook spoon), S:0x180398270 (start throw),
	// S:0x18039A110 (throw), S:0x180398770 (drop when overcooked).
	void PullPin();
	void CookSpoon();
	void StartThrow( CBasePlayer *pOwner );
	// Cycle of the playing viewmodel sequence's throw release event (1.0 without one).
	float GetThrowReleaseCycle( CBasePlayer *pOwner );
	void ThrowGrenade( CBasePlayer *pOwner );
	void DropGrenadeAtFeet( CBasePlayer *pOwner );
	bool IsCookable() const;
	float SendGrenadeActivity( int iActivity );

	// Weapon +18809 pin pulled, +18816 throw state (1 overhand, 2 overhand cookable/cooked,
	// 3 underhand, 4 underhand cooked), +18812 throw time, +18820 cook end time, +18808 thrown.
	CNetworkVar( bool, m_bPinPulled );
	CNetworkVar( int, m_iThrowState );
	CNetworkVar( float, m_flThrowTime );
	CNetworkVar( float, m_flCookEndTime );
	CNetworkVar( bool, m_bThrown );

private:
	CINSGrenadeBase( const CINSGrenadeBase & );
};

#endif // INS_WEAPON_GRENADE_H
