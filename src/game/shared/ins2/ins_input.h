//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 shared input definitions, CUserCmd::m_nINSButtons
//          accessors, per-player INS button state (current/last/pressed/released),
//          client command registrations (+leanleft, +leanright, +sprint,
//          +toggle_sprint, +walk, +toggle_walk, +toggle_duck, +prone, +stance,
//          +firemode, +toggle_zoom, +zoom_in, +zoom_out, +special1, +special2,
//          +flashlight, +underbarrel, +use_accessory, +usereload) matching
//          CINSInput::GetButtonBits (C:0x18019fb00), and client freeaim state
//          matching CINSInput::ApplyMouse (C:0x18025efe0 / C:0x1802f7d70).
//
//=============================================================================//
#ifndef INS_INPUT_H
#define INS_INPUT_H
#ifdef _WIN32
#pragma once
#endif

#include "mathlib/vector.h"

class CUserCmd;
class CBasePlayer;

// Legacy free bit in L4D2 CUserCmd::buttons (bits 27..31 are unused in L4D2
// in_buttons.h). Kept as a compatibility constant; primary transport for ALL
// INS2 extended buttons is CUserCmd::m_nINSButtons.
#define IN_INS_SPRINT_CMD_BIT ( 1 << 28 )

// INS2 extended input bitmasks (exact bit positions from CINSInput::GetButtonBits
// C:0x18019fb00). Carried in CUserCmd::m_nINSButtons so they NEVER collide with
// L4D2 CUserCmd::buttons (where bit 3=IN_FORWARD, 4=IN_BACK, 12=IN_RUN,
// 13=IN_RELOAD, 14=IN_ALT1, 16=IN_SCORE, 17=IN_SPEED, 18=IN_WALK,
// 24=IN_GRENADE2, 25=IN_LOOKSPIN, 26=IN_RESETCAMERA).
#define IN_INS_PRONE          ( 1 << 3 )   // 0x00000008  +prone
#define IN_INS_FIREMODE       ( 1 << 12 )  // 0x00001000  +firemode
#define IN_INS_LEANLEFT       ( 1 << 13 )  // 0x00002000  +leanleft
#define IN_INS_LEANRIGHT      ( 1 << 14 )  // 0x00004000  +leanright
#define IN_INS_SPRINT         ( 1 << 15 )  // 0x00008000  +sprint / +speed (also Focus/hold-breath while ADS, C:0x1802e8630)
#define IN_INS_WALK           ( 1 << 16 )  // 0x00010000  +walk
#define IN_INS_SPECIAL1       ( 1 << 17 )  // 0x00020000  +special1 (bipod / alt-fire)
#define IN_INS_SPECIAL2       ( 1 << 18 )  // 0x00040000  +special2 / +zoom (ironsight hold)
// Deviation (user request, 2026-11-28): +melee quick melee attack. Bit 19 is unused by INS2
// (C:0x18019fb00).
#define IN_INS_QUICKMELEE     ( 1 << 19 )  // 0x00080000  +melee
#define IN_INS_ZOOM_IN        ( 1 << 20 )  // 0x00100000  +zoom_in / +grenade1
#define IN_INS_ZOOM_OUT       ( 1 << 21 )  // 0x00200000  +zoom_out / +grenade2
#define IN_INS_ACCESSORY_UB   ( 1 << 22 )  // 0x00400000  +flashlight / +underbarrel
#define IN_INS_TOGGLE_DUCK    ( 1 << 24 )  // 0x01000000  +toggle_duck
#define IN_INS_TOGGLE_WALK    ( 1 << 25 )  // 0x02000000  +toggle_walk
#define IN_INS_TOGGLE_SPRINT  ( 1 << 26 )  // 0x04000000  +toggle_sprint (also Focus while ADS)
#define IN_INS_TOGGLE_ZOOM    ( 1 << 27 )  // 0x08000000  +toggle_zoom (ironsight toggle)
#define IN_INS_USE_ACCESSORY  ( 1 << 28 )  // 0x10000000  +use_accessory
#define IN_INS_STANCE         ( 1 << 29 )  // 0x20000000  +stance
#define IN_INS_USERELOAD      ( 1 << 30 )  // 0x40000000  +usereload (>=0.3s -> IN_USE, S:0x18035d030)

// Back-compat enum aliases matching the exact IN_INS_* bit positions above.
enum INSInputBits_t
{
	INS_IN_PRONE         = IN_INS_PRONE,
	INS_IN_FIREMODE      = IN_INS_FIREMODE,
	INS_IN_LEANLEFT      = IN_INS_LEANLEFT,
	INS_IN_LEANRIGHT     = IN_INS_LEANRIGHT,
	INS_IN_SPRINT        = IN_INS_SPRINT,
	INS_IN_WALK          = IN_INS_WALK,
	INS_IN_SPECIAL1      = IN_INS_SPECIAL1,
	INS_IN_SPECIAL2      = IN_INS_SPECIAL2,
	INS_IN_ZOOM_IN       = IN_INS_ZOOM_IN,
	INS_IN_ZOOM_OUT      = IN_INS_ZOOM_OUT,
	INS_IN_ACCESSORY_UB  = IN_INS_ACCESSORY_UB,
	INS_IN_TOGGLE_DUCK   = IN_INS_TOGGLE_DUCK,
	INS_IN_TOGGLE_WALK   = IN_INS_TOGGLE_WALK,
	INS_IN_TOGGLE_SPRINT = IN_INS_TOGGLE_SPRINT,
	INS_IN_TOGGLE_ZOOM   = IN_INS_TOGGLE_ZOOM,
	INS_IN_USE_ACCESSORY = IN_INS_USE_ACCESSORY,
	INS_IN_STANCE        = IN_INS_STANCE,
	INS_IN_USERELOAD     = IN_INS_USERELOAD,
};

// Shared CUserCmd accessors (CLIENT_DLL and GAME_DLL)
int    INS2_GetUserCmdButtons( const CUserCmd *pCmd );
void   INS2_SetUserCmdButtons( CUserCmd *pCmd, int nButtons );
QAngle INS2_GetUserCmdFreeAim( const CUserCmd *pCmd );
void   INS2_SetUserCmdFreeAim( CUserCmd *pCmd, const QAngle &angFreeAim );

// Shared per-player INS2 button edge state (current / last / pressed / released),
// matching CBasePlayer::UpdateButtonState semantics (m_nButtons / m_afButtonLast /
// m_afButtonPressed / m_afButtonReleased) for CUserCmd::m_nINSButtons.
void   INS2_UpdatePlayerButtonState( const CBasePlayer *pPlayer, int nNewINSButtons );
int    INS2_GetPlayerINSButtons( const CBasePlayer *pPlayer );
int    INS2_GetPlayerINSButtonsLast( const CBasePlayer *pPlayer );
int    INS2_GetPlayerINSButtonsPressed( const CBasePlayer *pPlayer );
int    INS2_GetPlayerINSButtonsReleased( const CBasePlayer *pPlayer );
void   INS2_ResetPlayerButtonState( const CBasePlayer *pPlayer );

#ifdef CLIENT_DLL
void   INS2_InitInputCommands();
int    INS2_GetExtraInputButtons( bool bResetState = false );
void   INS2_ClearInputButton( int nBits );
void   INS2_PopulateUserCmd( CUserCmd *pCmd );
void   INS2_ApplyFreeAimMouse( QAngle &viewangles, float &flMouseX, float &flMouseY, float flYawSens, float flPitchSens );
QAngle INS2_GetClientFreeAimAngles();
void   INS2_ResetClientFreeAimAngles();
#endif

#endif // INS_INPUT_H
