//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSWeaponRocketBase — INS2 rocket/grenade launchers (RPG-7, AT4,
//          M203, GP-25). Ported from S:0x1803b1e90 / S:0x1803b1c00 /
//          S:0x1803b1880 / S:0x1803b1660 (client C:0x1803a2d90 / C:0x1803a2c60 /
//          C:0x1803a2aa0 / C:0x1803a28c0).
//=============================================================================//
#ifndef INS_WEAPON_ROCKET_H
#define INS_WEAPON_ROCKET_H
#ifdef _WIN32
#pragma once
#endif

#include "ins2/ins_weapon_entity.h"

#ifdef CLIENT_DLL
#define CINSWeaponRocketBase C_INSWeaponRocketBase
#endif

class CINSWeaponRocketBase : public CWeaponINSBase
{
public:
	DECLARE_CLASS( CINSWeaponRocketBase, CWeaponINSBase );
	DECLARE_NETWORKCLASS();
	DECLARE_PREDICTABLE();

	CINSWeaponRocketBase();

	virtual bool Holster( CBaseCombatWeapon *pSwitchingTo = NULL );
	virtual void PrimaryAttack();
	virtual void ItemPostFrame();

protected:
	void LaunchProjectile( CBasePlayer *pOwner );

	CNetworkVar( float, m_flFireDelayTime );
	CNetworkVar( bool, m_bFirePending );

private:
	CINSWeaponRocketBase( const CINSWeaponRocketBase & );
};

#endif // INS_WEAPON_ROCKET_H
