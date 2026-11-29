//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSViewModel — INS2 viewmodel applying sway, freeaim, and
//          ironsight offset interpolation.
//          Ported from C_INSViewModel::CalcViewModelView (C:0x1803a8d80).
//
//=============================================================================//
#ifndef INS_VIEWMODEL_H
#define INS_VIEWMODEL_H
#ifdef _WIN32
#pragma once
#endif

#include "baseviewmodel_shared.h"

#ifdef CLIENT_DLL
#define CINSViewModel C_INSViewModel
#endif

class CINSViewModel : public CBaseViewModel
{
public:
	DECLARE_CLASS( CINSViewModel, CBaseViewModel );
	DECLARE_NETWORKCLASS();

	CINSViewModel();

	virtual void CalcViewModelView( CBasePlayer *owner, const Vector &eyePosition, const QAngle &eyeAngles );

private:
	CINSViewModel( const CINSViewModel & );
};

#endif // INS_VIEWMODEL_H
