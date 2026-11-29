//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 shared input implementation:
//          - Client command registrations & GetButtonBits (C:0x18019fb00)
//          - Client freeaim mouse accumulation & clamping (C:0x18025efe0 / C:0x1802f7d70)
//          - Shared CUserCmd::m_nINSButtons / m_angINSFreeAim accessors
//          - Shared per-player INS button state (current/last/pressed/released)
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_input.h"
#include "ins2/ins_theater.h"
#include "ins2/ins_weapon_entity.h"
#include "usercmd.h"
#include "ins2/ins_player_shared.h"
#include "in_buttons.h"
#include <math.h>

#ifdef CLIENT_DLL
#include "kbutton.h"
#include "c_baseplayer.h"
#include "l4d2/player/c_terrorplayer.h"
#else
#include "player.h"
#include "l4d2/player/terrorplayer.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

//-----------------------------------------------------------------------------
// Shared CUserCmd accessors (CLIENT_DLL + GAME_DLL)
//-----------------------------------------------------------------------------
int INS2_GetUserCmdButtons( const CUserCmd *pCmd )
{
	return pCmd ? pCmd->m_nINSButtons : 0;
}

void INS2_SetUserCmdButtons( CUserCmd *pCmd, int nButtons )
{
	if ( pCmd )
		pCmd->m_nINSButtons = nButtons;
}

QAngle INS2_GetUserCmdFreeAim( const CUserCmd *pCmd )
{
	return pCmd ? pCmd->m_angINSFreeAim : vec3_angle;
}

void INS2_SetUserCmdFreeAim( CUserCmd *pCmd, const QAngle &angFreeAim )
{
	if ( pCmd )
		pCmd->m_angINSFreeAim = angFreeAim;
}

//-----------------------------------------------------------------------------
// Shared per-player INS button state (indexed by entindex 1..MAX_PLAYERS)
// Mirrors CBasePlayer::UpdateButtonState (baseplayer_shared.cpp:797) so
// movement/weapons code can query hold/pressed/released edges identically on
// client prediction and server simulation.
//-----------------------------------------------------------------------------
struct INSPlayerButtonState_t
{
	int nButtons;
	int nButtonLast;
	int nButtonPressed;
	int nButtonReleased;
};

static INSPlayerButtonState_t s_INSPlayerButtonState[ MAX_PLAYERS + 1 ];

static int INS2_PlayerSlot( const CBasePlayer *pPlayer )
{
	if ( !pPlayer )
		return -1;
	const int idx = pPlayer->entindex();
	if ( idx < 1 || idx > MAX_PLAYERS )
		return -1;
	return idx;
}

void INS2_UpdatePlayerButtonState( const CBasePlayer *pPlayer, int nNewINSButtons )
{
	const int slot = INS2_PlayerSlot( pPlayer );
	if ( slot < 0 )
		return;

	// The previous command's bits come from the networked + predicted
	// CTerrorPlayer::m_nINSButtonsLast, so client prediction replays reproduce the
	// server's press/release edges (CBasePlayer::m_afButtonLast semantics).
	CTerrorPlayer *pTerror = ToTerrorPlayer( const_cast<CBasePlayer *>( pPlayer ) );
	INSPlayerButtonState_t &st = s_INSPlayerButtonState[ slot ];
	st.nButtonLast = pTerror ? (int)pTerror->m_nINSButtonsLast : st.nButtons;
	st.nButtons = nNewINSButtons;
	const int nChanged = st.nButtonLast ^ st.nButtons;
	st.nButtonPressed = nChanged & st.nButtons;
	st.nButtonReleased = nChanged & ( ~st.nButtons );
	if ( pTerror && pTerror->m_nINSButtonsLast != nNewINSButtons )
		pTerror->m_nINSButtonsLast = nNewINSButtons;
}

int INS2_GetPlayerINSButtons( const CBasePlayer *pPlayer )
{
	const int slot = INS2_PlayerSlot( pPlayer );
	if ( slot < 0 )
		return 0;

	const CUserCmd *pCmd = pPlayer->GetCurrentUserCommand();
	if ( pCmd )
		return pCmd->m_nINSButtons;
	return s_INSPlayerButtonState[ slot ].nButtons;
}

int INS2_GetPlayerINSButtonsLast( const CBasePlayer *pPlayer )
{
	const int slot = INS2_PlayerSlot( pPlayer );
	return ( slot >= 0 ) ? s_INSPlayerButtonState[ slot ].nButtonLast : 0;
}

int INS2_GetPlayerINSButtonsPressed( const CBasePlayer *pPlayer )
{
	const int slot = INS2_PlayerSlot( pPlayer );
	return ( slot >= 0 ) ? s_INSPlayerButtonState[ slot ].nButtonPressed : 0;
}

int INS2_GetPlayerINSButtonsReleased( const CBasePlayer *pPlayer )
{
	const int slot = INS2_PlayerSlot( pPlayer );
	return ( slot >= 0 ) ? s_INSPlayerButtonState[ slot ].nButtonReleased : 0;
}

void INS2_ResetPlayerButtonState( const CBasePlayer *pPlayer )
{
	const int slot = INS2_PlayerSlot( pPlayer );
	if ( slot < 0 )
		return;
	Q_memset( &s_INSPlayerButtonState[ slot ], 0, sizeof( s_INSPlayerButtonState[ slot ] ) );
}

//-----------------------------------------------------------------------------
// Client input commands & freeaim (CINSInput C:0x18019fb00, C:0x18025efe0, C:0x1802f7d70)
//-----------------------------------------------------------------------------
#ifdef CLIENT_DLL

// INS2 freeaim convars (client.dll C:0x18002bab0, C:0x1800279d0, C:0x180027a10)
ConVar cl_freeaim( "cl_freeaim", "1", FCVAR_DEVELOPMENTONLY | FCVAR_CHEAT, "Enable INS2 freeaim mouse deadzone (C:0x18002bab0 / C:0x1802f7d70)" );
ConVar cl_freeaim_distance( "cl_freeaim_distance", "-1", FCVAR_DEVELOPMENTONLY | FCVAR_CHEAT, "force freeaim distance (C:0x1800279d0)" );
ConVar cl_freeaim_swr_fraction( "cl_freeaim_swr_fraction", "-1", FCVAR_DEVELOPMENTONLY | FCVAR_CHEAT, "force freeaim screen weapon relation fraction (C:0x180027a10)" );

// INS2 option_speed_method convar (C:0x180017340: default 0, flags 0x8080 = FCVAR_ARCHIVE | FCVAR_INTERNAL_USE; checked by IN_SprintDown C:0x1801a27e0)
ConVar option_speed_method( "option_speed_method", "0", FCVAR_ARCHIVE | FCVAR_INTERNAL_USE, "0 = hold to sprint, 1 = toggle sprint (C:0x180017340 / C:0x1801a27e0)" );

// INS2 client userinfo / legacy convars (C:0x180029fa0, C:0x18002a160, C:0x1800213b0, C:0x180021330)
ConVar cl_bipod_auto( "cl_bipod_auto", "1", FCVAR_ARCHIVE | FCVAR_USERINFO, "1 = automatically attempt bipod deployment when ironsighting (C:0x180029fa0)" );
ConVar cl_grenade_auto_switch( "cl_grenade_auto_switch", "1", FCVAR_ARCHIVE | FCVAR_USERINFO, "If enabled, automatically switch to primary after throwing a grenade (C:0x18002a160)" );
ConVar cl_sprint_hold( "cl_sprint_hold", "-1", 0, "Legacy setting, no longer used (C:0x1800213b0)." );
ConVar cl_crouch_hold( "cl_crouch_hold", "-1", 0, "Legacy setting, no longer used (C:0x180021330)." );

static kbutton_t in_ins_sprint;
static kbutton_t in_ins_sprint_toggle; // secondary latch for option_speed_method != 0 (C:0x18099da50)
static kbutton_t in_ins_toggle_sprint;
static kbutton_t in_ins_toggle_walk;
static kbutton_t in_ins_toggle_duck;
static kbutton_t in_ins_prone;
static kbutton_t in_ins_stance;
static kbutton_t in_ins_leanleft;
static kbutton_t in_ins_leanright;
static kbutton_t in_ins_firemode;
static kbutton_t in_ins_toggle_zoom;
static kbutton_t in_ins_zoom_in;
static kbutton_t in_ins_zoom_out;
static kbutton_t in_ins_special1;
static kbutton_t in_ins_special2;
static kbutton_t in_ins_flashlight;
static kbutton_t in_ins_underbarrel;
static kbutton_t in_ins_use_accessory;
static kbutton_t in_ins_usereload;
static kbutton_t in_ins_melee;

static int s_nINSClearInputState = 0;
static QAngle s_angClientFreeAim( 0.0f, 0.0f, 0.0f );

static void KeyDownBtn( kbutton_t *b, const CCommand &args )
{
	int k = ( args.ArgC() > 1 && args[1][0] ) ? atoi( args[1] ) : -1;
	if ( k == b->down[0] || k == b->down[1] )
		return;
	if ( !b->down[0] )
		b->down[0] = k;
	else if ( !b->down[1] )
		b->down[1] = k;
	else
		return;

	if ( b->state & 1 )
		return;
	b->state |= 3; // down + impulse down
}

static void KeyUpBtn( kbutton_t *b, const CCommand &args )
{
	if ( args.ArgC() <= 1 || !args[1][0] )
	{
		b->down[0] = b->down[1] = 0;
		b->state = 4;
		return;
	}

	int k = atoi( args[1] );
	if ( b->down[0] == k )
		b->down[0] = 0;
	else if ( b->down[1] == k )
		b->down[1] = 0;
	else
		return;

	if ( b->down[0] || b->down[1] )
		return;

	if ( !( b->state & 1 ) )
		return;

	b->state = ( b->state & ~1 ) | 4;
}

// IN_SprintDown / IN_SprintUp matching C:0x1801a27e0 (handles option_speed_method)
static void IN_INS_SprintDown( const CCommand &args )
{
	if ( option_speed_method.GetInt() != 0 )
	{
		if ( in_ins_sprint_toggle.state & 1 )
		{
			in_ins_sprint_toggle.down[0] = in_ins_sprint_toggle.down[1] = 0;
			in_ins_sprint_toggle.state = 4;
		}
		else
		{
			KeyDownBtn( &in_ins_sprint_toggle, args );
		}
		return;
	}

	KeyDownBtn( &in_ins_sprint, args );
	if ( in_ins_sprint_toggle.state & 1 )
	{
		in_ins_sprint_toggle.down[0] = in_ins_sprint_toggle.down[1] = 0;
		in_ins_sprint_toggle.state = 4;
	}
}

static void IN_INS_SprintUp( const CCommand &args )
{
	if ( option_speed_method.GetInt() != 0 )
		return;
	KeyUpBtn( &in_ins_sprint, args );
}

static ConCommand kdown_sprint( "+sprint", IN_INS_SprintDown, "INS2 key down +sprint", FCVAR_CLIENTDLL );
static ConCommand kup_sprint( "-sprint", IN_INS_SprintUp, "INS2 key up -sprint", FCVAR_CLIENTDLL );

#define DEFINE_INS_KEY( name, var ) \
	static ConCommand kdown_##name( "+" #name, []( const CCommand &a ) { KeyDownBtn( &var, a ); }, "INS2 key down +" #name, FCVAR_CLIENTDLL ); \
	static ConCommand kup_##name( "-" #name, []( const CCommand &a ) { KeyUpBtn( &var, a ); }, "INS2 key up -" #name, FCVAR_CLIENTDLL );

DEFINE_INS_KEY( toggle_sprint, in_ins_toggle_sprint )
DEFINE_INS_KEY( toggle_walk, in_ins_toggle_walk )
DEFINE_INS_KEY( toggle_duck, in_ins_toggle_duck )
DEFINE_INS_KEY( prone, in_ins_prone )
DEFINE_INS_KEY( stance, in_ins_stance )
DEFINE_INS_KEY( leanleft, in_ins_leanleft )
DEFINE_INS_KEY( leanright, in_ins_leanright )
DEFINE_INS_KEY( firemode, in_ins_firemode )
DEFINE_INS_KEY( toggle_zoom, in_ins_toggle_zoom )
DEFINE_INS_KEY( zoom_in, in_ins_zoom_in )
DEFINE_INS_KEY( zoom_out, in_ins_zoom_out )
DEFINE_INS_KEY( special1, in_ins_special1 )
DEFINE_INS_KEY( special2, in_ins_special2 )
DEFINE_INS_KEY( flashlight, in_ins_flashlight )
DEFINE_INS_KEY( underbarrel, in_ins_underbarrel )
DEFINE_INS_KEY( use_accessory, in_ins_use_accessory )
DEFINE_INS_KEY( usereload, in_ins_usereload )
DEFINE_INS_KEY( melee, in_ins_melee )

// CalcINSButtonBits mirrors CINSInput::GetButtonBits (C:0x18019fb00):
//   if ( btn->state & 3 ) bits |= mask;
//   if ( bResetState ) btn->state &= ( ( clearBits & mask ) ? ~3 : ~2 );
static void CalcINSButtonBits( int &bits, int nMask, int nClearBits, kbutton_t *pBtn, bool bResetState )
{
	if ( pBtn->state & 3 )
		bits |= nMask;

	if ( bResetState )
	{
		const int nClearMask = ( nClearBits & nMask ) ? ~3 : ~2;
		pBtn->state &= nClearMask;
	}
}

void INS2_InitInputCommands()
{
	// Static ConCommands self-register on DLL load.
}

void INS2_ClearInputButton( int nBits )
{
	s_nINSClearInputState |= nBits;
}

// Mirrors CINSInput::GetButtonBits (C:0x18019fb00) for all INS2-specific kbutton_t inputs.
int INS2_GetExtraInputButtons( bool bResetState )
{
	int bits = 0;

	CalcINSButtonBits( bits, IN_INS_SPRINT,        s_nINSClearInputState, &in_ins_sprint,        bResetState );
	CalcINSButtonBits( bits, IN_INS_PRONE,         s_nINSClearInputState, &in_ins_prone,         bResetState );
	CalcINSButtonBits( bits, IN_INS_FIREMODE,      s_nINSClearInputState, &in_ins_firemode,      bResetState );
	CalcINSButtonBits( bits, IN_INS_LEANLEFT,      s_nINSClearInputState, &in_ins_leanleft,      bResetState );
	CalcINSButtonBits( bits, IN_INS_LEANRIGHT,     s_nINSClearInputState, &in_ins_leanright,     bResetState );
	CalcINSButtonBits( bits, IN_INS_SPECIAL1,      s_nINSClearInputState, &in_ins_special1,      bResetState );
	CalcINSButtonBits( bits, IN_INS_SPECIAL2,      s_nINSClearInputState, &in_ins_special2,      bResetState );
	CalcINSButtonBits( bits, IN_INS_ZOOM_IN,       s_nINSClearInputState, &in_ins_zoom_in,       bResetState );
	CalcINSButtonBits( bits, IN_INS_ZOOM_OUT,      s_nINSClearInputState, &in_ins_zoom_out,      bResetState );
	CalcINSButtonBits( bits, IN_INS_ACCESSORY_UB,  s_nINSClearInputState, &in_ins_flashlight,    bResetState );
	CalcINSButtonBits( bits, IN_INS_ACCESSORY_UB,  s_nINSClearInputState, &in_ins_underbarrel,   bResetState );
	CalcINSButtonBits( bits, IN_INS_TOGGLE_DUCK,   s_nINSClearInputState, &in_ins_toggle_duck,   bResetState );
	CalcINSButtonBits( bits, IN_INS_TOGGLE_WALK,   s_nINSClearInputState, &in_ins_toggle_walk,   bResetState );
	CalcINSButtonBits( bits, IN_INS_TOGGLE_SPRINT, s_nINSClearInputState, &in_ins_toggle_sprint, bResetState );
	CalcINSButtonBits( bits, IN_INS_TOGGLE_ZOOM,   s_nINSClearInputState, &in_ins_toggle_zoom,   bResetState );
	CalcINSButtonBits( bits, IN_INS_USE_ACCESSORY, s_nINSClearInputState, &in_ins_use_accessory, bResetState );
	CalcINSButtonBits( bits, IN_INS_STANCE,        s_nINSClearInputState, &in_ins_stance,        bResetState );
	CalcINSButtonBits( bits, IN_INS_USERELOAD,     s_nINSClearInputState, &in_ins_usereload,     bResetState );
	CalcINSButtonBits( bits, IN_INS_QUICKMELEE,    s_nINSClearInputState, &in_ins_melee,         bResetState );

	// Secondary sprint latch when option_speed_method != 0 (C:0x18019fb00 qword_18099DA50)
	if ( in_ins_sprint_toggle.state & 1 )
		bits |= IN_INS_SPRINT;

	bits &= ~s_nINSClearInputState;
	if ( bResetState )
		s_nINSClearInputState = 0;

	return bits;
}

// Populates CUserCmd::m_nINSButtons and CUserCmd::m_angINSFreeAim from both INS2-specific
// kbutton_t commands and L4D2 shared commands (+walk, +speed, +zoom, +grenade1, +grenade2)
// that in_main.cpp already registered.
void INS2_PopulateUserCmd( CUserCmd *pCmd )
{
	if ( !pCmd )
		return;

	int nINSButtons = INS2_GetExtraInputButtons( true );

	// Mirror L4D2 in_main.cpp buttons that share command names with INS2 (C:0x18019fb00):
	//   +walk     -> in_main sets IN_WALK (1<<18)  -> INS2 IN_INS_WALK (1<<16)
	//   +speed    -> in_main sets IN_SPEED (1<<17) -> INS2 +speed aliases +sprint (1<<15)
	//                (Leave L4D2 IN_SPEED alone on cmd->buttons only for non-INS players;
	//                 note config_default.cfg binds SHIFT to +sprint and ALT to +walk.)
	//   +zoom     -> in_main sets IN_ZOOM (1<<19)  -> INS2 IN_INS_SPECIAL2 (1<<18, ironsight hold)
	//   +grenade1 -> in_main sets IN_GRENADE1 (1<<23) -> INS2 IN_INS_ZOOM_IN (1<<20)
	//   +grenade2 -> in_main sets IN_GRENADE2 (1<<24) -> INS2 IN_INS_ZOOM_OUT (1<<21)
	if ( pCmd->buttons & IN_WALK )
		nINSButtons |= IN_INS_WALK;
	if ( pCmd->buttons & IN_ZOOM )
		nINSButtons |= IN_INS_SPECIAL2;
	if ( pCmd->buttons & IN_GRENADE1 )
		nINSButtons |= IN_INS_ZOOM_IN;
	if ( pCmd->buttons & IN_GRENADE2 )
		nINSButtons |= IN_INS_ZOOM_OUT;

	pCmd->m_nINSButtons = nINSButtons;
	pCmd->m_angINSFreeAim = s_angClientFreeAim;

	// C:0x1802C11D0: the weapon aim cache (C:0x1802C2DD0) goes out as muzzleposition /
	// muzzleangles.
	if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( C_BasePlayer::GetLocalPlayer() ) )
	{
		pCmd->m_vecINSMuzzle = pShared->m_vecAimOrigin;
		pCmd->m_angINSMuzzle = pShared->m_angAim;
	}

	// Compatibility mirror onto free bit 28 of cmd->buttons for any legacy check.
	if ( nINSButtons & IN_INS_SPRINT )
		pCmd->buttons |= IN_INS_SPRINT_CMD_BIT;
}

// Port of INS2 freeaim mouse accumulation (CINSInput::ApplyMouse C:0x18025efe0 -> sub_1802F7D70).
// Accumulates mouse deltas into s_angClientFreeAim clamped to an elliptical/circular radius
// flDistance, and scales view-turn mouse deltas by (mag / flDistance) * flScreenRatio while
// inside the freeaim deadzone. The deadzone shrinks with the ADS fraction (C:0x180398080,
// freeaim_ads 0), so aiming leaves no deadzone to slow the mouse.
// Deviation (user request, 2026-11-28): the freeaim cut off by the shrinking deadzone turns the
// view (freeaim and view angles share sign conventions), so ADS moves the view to where the
// weapon pointed instead of pulling the weapon to the view centre.
void INS2_ApplyFreeAimMouse( QAngle &viewangles, float &flMouseX, float &flMouseY, float flYawSens, float flPitchSens )
{
	C_TerrorPlayer *pPlayer = ToTerrorPlayer( C_BasePlayer::GetLocalPlayer() );
	if ( !pPlayer || !pPlayer->IsAlive() ||
		( pPlayer->GetTeamNumber() != TEAM_SURVIVOR && pPlayer->GetTeamNumber() != TEAM_L4D1_SURVIVOR ) ||
		!cl_freeaim.GetBool() )
	{
		s_angClientFreeAim.Init();
		return;
	}

	// Read weapon theater freeaim parameters if an INS2 weapon is active; fall back to defaults.
	float flDistance = cl_freeaim_distance.GetFloat();
	float flScreenRatio = cl_freeaim_swr_fraction.GetFloat();
	float flFreeaimFrac = 1.0f;

	C_BaseCombatWeapon *pWpn = pPlayer->GetActiveWeapon();
	// Client weapon class names are the shared factory names; the theater def is networked.
	const C_WeaponINSBase *pINSWpn = ToINSWeapon( pWpn );
	const INSWeaponDef_t *pDef = pINSWpn ? pINSWpn->GetINSDef() : NULL;
	// Deviation (user request, 2026-11-28: "free aim angle smaller"): the theater freeaim_distance
	// is halved.
	if ( flDistance < 0.0f )
		flDistance = pDef ? pDef->flFreeaimDistance * 0.5f : 0.0f;
	if ( flScreenRatio < 0.0f )
		flScreenRatio = pDef ? pDef->flFreeaimScreenRatio : 1.0f;
	if ( pINSWpn )
		flDistance *= 1.0f - pINSWpn->GetRenderIronsightFraction();

	// The part of the freeaim outside the (shrunk) deadzone moves into the view.
	const QAngle angBefore = s_angClientFreeAim;
	if ( flDistance <= 0.0f )
	{
		s_angClientFreeAim.Init();
	}
	else
	{
		const float flMag = sqrtf( s_angClientFreeAim.x * s_angClientFreeAim.x + s_angClientFreeAim.y * s_angClientFreeAim.y );
		if ( flMag > flDistance )
		{
			const float flAngle = atan2f( s_angClientFreeAim.x, s_angClientFreeAim.y );
			const float flMaxPitch = fabsf( sinf( flAngle ) * flDistance );
			const float flMaxYaw = fabsf( cosf( flAngle ) * flDistance );
			s_angClientFreeAim.x = clamp( s_angClientFreeAim.x, -flMaxPitch, flMaxPitch );
			s_angClientFreeAim.y = clamp( s_angClientFreeAim.y, -flMaxYaw, flMaxYaw );
		}
	}
	viewangles.x += angBefore.x - s_angClientFreeAim.x;
	viewangles.y += angBefore.y - s_angClientFreeAim.y;
	if ( flDistance <= 0.0f )
		return;

	// C:0x1802f7d70:
	//   freeaim.x (pitch) += (mouseY * m_pitch) * frac
	//   freeaim.y (yaw)   -= (mouseX * m_yaw)   * frac
	s_angClientFreeAim.x += ( flMouseY * flPitchSens ) * flFreeaimFrac;
	s_angClientFreeAim.y -= ( flMouseX * flYawSens ) * flFreeaimFrac;
	s_angClientFreeAim.z = 0.0f;

	const float flMag = sqrtf( s_angClientFreeAim.x * s_angClientFreeAim.x +
		s_angClientFreeAim.y * s_angClientFreeAim.y );
	const bool bHasScreenRatio = ( flScreenRatio > 0.0f );

	if ( bHasScreenRatio || flMag >= flDistance )
	{
		const float flAngle = atan2f( s_angClientFreeAim.x, s_angClientFreeAim.y );
		const float flSin = sinf( flAngle );
		const float flCos = cosf( flAngle );
		const float flMaxPitch = fabsf( flSin * flDistance );
		const float flCurPitch = fabsf( flSin * flMag );
		const float flMaxYaw   = fabsf( flCos * flDistance );
		const float flCurYaw   = fabsf( flCos * flMag );
		const float flRatio    = ( flMag >= 0.0f ) ? ( flMag / flDistance ) : 1.0f;

		if ( flCurPitch <= flMaxPitch )
		{
			if ( bHasScreenRatio )
				flMouseY *= ( flRatio * flScreenRatio );
		}
		else
		{
			s_angClientFreeAim.x = clamp( s_angClientFreeAim.x, -flMaxPitch, flMaxPitch );
		}

		// Note: exact binary check at C:0x1802f7d70 compares flCurYaw against flMaxYaw when clamping.
		if ( flCurYaw <= flMaxYaw )
		{
			if ( bHasScreenRatio )
				flMouseX *= ( flRatio * flScreenRatio );
		}
		else
		{
			s_angClientFreeAim.y = clamp( s_angClientFreeAim.y, -flMaxYaw, flMaxYaw );
		}
	}
}

QAngle INS2_GetClientFreeAimAngles()
{
	return s_angClientFreeAim;
}

void INS2_ResetClientFreeAimAngles()
{
	s_angClientFreeAim.Init();
}

#endif // CLIENT_DLL
