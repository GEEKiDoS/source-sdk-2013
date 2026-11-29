//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSViewModel implementation.
//          Ported from C_INSViewModel::CalcViewModelView (C:0x1803a8d80).
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_viewmodel.h"
#include "ins2/ins_weapon_entity.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

IMPLEMENT_NETWORKCLASS_ALIASED( INSViewModel, DT_INSViewModel )

BEGIN_NETWORK_TABLE( CINSViewModel, DT_INSViewModel )
END_NETWORK_TABLE()

LINK_ENTITY_TO_CLASS( ins_viewmodel, CINSViewModel );

CINSViewModel::CINSViewModel()
{
}

void CINSViewModel::CalcViewModelView( CBasePlayer *owner, const Vector &eyePosition, const QAngle &eyeAngles )
{
	QAngle vmAngles = eyeAngles;
	Vector vmOrigin = eyePosition;

	if ( owner )
	{
		CWeaponINSBase *pINS = ToINSWeapon( owner->GetActiveWeapon() );
		if ( pINS )
		{
			// Apply weapon sway and freeaim offset (C:0x1803a8d80)
			const QAngle angSway = pINS->GetSwayAngles();
			const Vector2D vecFA = pINS->GetFreeaimOffset();
			vmAngles.x += angSway.x + vecFA.y;
			vmAngles.y += angSway.y + vecFA.x;
			vmAngles.z += angSway.z;
		}
	}

	BaseClass::CalcViewModelView( owner, vmOrigin, vmAngles );
}
