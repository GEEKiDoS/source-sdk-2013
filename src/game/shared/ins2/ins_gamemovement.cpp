//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 GameMovement implementation.
//          Ports all 33 CINSGameMovement overrides (S:0x1806b4ff0) while
//          preserving L4D2 delegations (ladders, elevators, SI pins, incap,
//          horde wading) via CTerrorGameMovement.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_gamemovement.h"
#include "ins2/ins_player_shared.h"
#include "ins2/ins_theater.h"
#include "ins2/ins_input.h"
#include "ins2/ins_weapon_entity.h"
#include "movevars_shared.h"
#include "in_buttons.h"
#include "vphysics_interface.h"

#ifdef CLIENT_DLL
#include "l4d2/player/c_terrorplayer.h"
#else
#include "l4d2/player/terrorplayer.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

static CINSGameMovement s_INSGameMovement;
IGameMovement *g_pGameMovement = &s_INSGameMovement;
EXPOSE_SINGLE_INTERFACE_GLOBALVAR( CINSGameMovement, IGameMovement, INTERFACENAME_GAMEMOVEMENT, s_INSGameMovement );

// INS2 movement ConVars (verified from server.dll & client.dll dynamic initializers)
ConVar ladder_climb_speed( "ladder_climb_speed", "120", FCVAR_REPLICATED | FCVAR_CHEAT | FCVAR_DEVELOPMENTONLY, "INS2 ladder climb speed (S:0x180029dc0 / C:0x1800299d0)." );
// ladder_autocenter ("1"), ladder_horizon ("-0.3"), ladder_console_controls ("0") and
// sv_player_stuck_tolerance ("10") already exist in the L4D2 code (client:
// terror_client_console_variables.cpp, server: gamemovement_console_server_cvars.inc)
// with the same defaults as INS2 (S:0x180029d80 / S:0x180029eb0 / S:0x180029e00 / S:0x18002a390).
extern ConVar ladder_autocenter;
extern ConVar ladder_horizon;
extern ConVar ladder_console_controls;
ConVar ladder_mountdot( "ladder_mountdot", "0.5", FCVAR_REPLICATED | FCVAR_CHEAT | FCVAR_DEVELOPMENTONLY, "Minimum 2D dot product from player's view to a ladder to be able to grab it (S:0x180029f20 / C:0x180029b30).", true, -1.0f, true, 1.0f );
ConVar sv_stopspeed_prone( "sv_stopspeed_prone", "45", FCVAR_REPLICATED | FCVAR_NOTIFY, "Minimum stopping speed when on ground and prone (S:0x18000e6e0 / C:0x1800195a0)." );
ConVar player_slide_warmup_interval( "player_slide_warmup_interval", "0.15", FCVAR_REPLICATED | FCVAR_CHEAT, "INS2 slide warmup interval (S:0x18002a350 / C:0x180029e60)." );
ConVar player_slide_speedfrac_max( "player_slide_speedfrac_max", "1.5", FCVAR_REPLICATED | FCVAR_CHEAT, "INS2 slide speed fraction (S:0x18002a2d0)." );
ConVar player_slide_speedfrac_warmup( "player_slide_speedfrac_warmup", "1", FCVAR_REPLICATED | FCVAR_CHEAT, "INS2 slide speed fraction at the end of the slide (S:0x18002a310)." );
ConVar player_slide_probe_distance( "player_slide_probe_distance", "16", FCVAR_CHEAT, "INS2 slide probe distance (S:0x18002a1d0)." );
ConVar player_slide_probe_dot( "player_slide_probe_dot", "0.4", FCVAR_CHEAT, "INS2 slide probe dot (S:0x18002a210)." );
ConVar player_prone_pushaway_distance( "player_prone_pushaway_distance", "42", FCVAR_REPLICATED, "INS2 prone pushaway distance (S:0x180029fd0 / C:0x180029be0)." );
ConVar player_prone_pushaway_zmin( "player_prone_pushaway_zmin", "12", FCVAR_REPLICATED, "INS2 prone pushaway z-min (S:0x18002a0d0 / C:0x180029ce0)." );
ConVar player_prone_pushaway_sufacezmax( "player_prone_pushaway_sufacezmax", "0.5", FCVAR_REPLICATED, "INS2 prone pushaway surface z-max (S:0x18002a090 / C:0x180029ca0)." );
#ifdef CLIENT_DLL
ConVar sv_player_stuck_tolerance( "sv_player_stuck_tolerance", "10", FCVAR_CHEAT, "INS2 stuck tolerance (S:0x18002a390)." );
#else
extern ConVar sv_player_stuck_tolerance;
#endif
ConVar dbg_movement( "dbg_movement", "0", FCVAR_REPLICATED | FCVAR_CHEAT | FCVAR_DEVELOPMENTONLY, "INS2 movement debug output (S:0x180029c80 / C:0x1800298a0)." );

CINSGameMovement::CINSGameMovement()
{
}

// Slot 0: S:0x180330a10 (~CINSGameMovement)
CINSGameMovement::~CINSGameMovement()
{
}

bool CINSGameMovement::IsINSSurvivor( const CTerrorPlayer *pPlayer )
{
	if ( !pPlayer )
		return false;
	const int nTeam = pPlayer->GetTeamNumber();
	return ( nTeam == TEAM_SURVIVOR || nTeam == TEAM_L4D1_SURVIVOR );
}

bool CINSGameMovement::IsINSSurvivorMobile( const CTerrorPlayer *pPlayer )
{
	if ( !IsINSSurvivor( pPlayer ) )
		return false;
	if ( pPlayer->IsIncapacitated() || pPlayer->m_isHangingFromLedge ||
		pPlayer->IsBeingPounced() || pPlayer->IsPummelVictim() ||
		pPlayer->IsJockeyVictim() || pPlayer->IsTongueVictim() ||
		pPlayer->IsBeingCarried() || pPlayer->IsStaggering() )
	{
		return false;
	}
	return true;
}

void CINSGameMovement::GetGroundMoveHull( const CTerrorPlayer *movingPlayer, Vector &mins, Vector &maxs ) const
{
	// The stock L4D2 hull (±16) let a wall-pressed survivor rest where the ±17 stance hull
	// tests start-solid, so the server's CheckStuck nudged it out every offset cycle.
	if ( IsINSSurvivorMobile( movingPlayer ) )
	{
		if ( const CINSPlayerShared *pShared = INS2_GetPlayerShared( const_cast< CTerrorPlayer * >( movingPlayer ) ) )
		{
			mins = pShared->GetStanceMins();
			maxs = pShared->GetStanceMaxs();
			return;
		}
	}
	BaseClass::GetGroundMoveHull( movingPlayer, mins, maxs );
}

void CINSGameMovement::DecayPunchAngle()
{
	if ( IsINSSurvivor() && !m_pTerrorPlayer->IsIncapacitated() )
	{
		INS2_DecayRecoilPunch( player );
		return;
	}
	BaseClass::DecayPunchAngle();
}

CINSPlayerShared *CINSGameMovement::GetINSShared() const
{
	return player ? INS2_GetPlayerShared( player ) : NULL;
}

void CINSGameMovement::UpdateINSStanceAndStates()
{
	CINSPlayerShared *pShared = GetINSShared();
	if ( !pShared || !mv || !player )
		return;

	const int nINSButtons = INS2_GetPlayerINSButtons( player );
	const int nINSPressed = INS2_GetPlayerINSButtonsPressed( player );
	const bool bSprintHeld = ( ( nINSButtons & INS_IN_SPRINT ) != 0 ) || ( ( mv->m_nButtons & IN_INS_SPRINT_CMD_BIT ) != 0 );
	const int nINSReleased = INS2_GetPlayerINSButtonsReleased( player );
	const bool bDuckHeld = ( ( mv->m_nButtons & IN_DUCK ) != 0 );
	const bool bPronePressed = ( ( nINSPressed & INS_IN_PRONE ) != 0 );
	const bool bLeanLeft = ( ( nINSButtons & INS_IN_LEANLEFT ) != 0 );
	const bool bLeanRight = ( ( nINSButtons & INS_IN_LEANRIGHT ) != 0 );

	// Walking flag (INS_PL_WALKING = 0x8), S:0x1803315A0 head (m_afButtonPressed 0x111C /
	// m_afButtonReleased 0x1120, SetWalking S:0x18035B990): a +toggle_walk press flips walking,
	// a +walk press sets it, a +walk release clears it; otherwise it is kept. L4D2's walk key
	// (IN_SPEED) gets the same press / release edges.
	const bool bSpeedPressed = ( mv->m_nButtons & IN_SPEED ) && !( mv->m_nOldButtons & IN_SPEED );
	const bool bSpeedReleased = !( mv->m_nButtons & IN_SPEED ) && ( mv->m_nOldButtons & IN_SPEED );
	if ( nINSPressed & INS_IN_TOGGLE_WALK )
	{
		if ( pShared->IsWalking() )
			pShared->RemovePlayerFlag( INS_PL_WALKING );
		else
			pShared->AddPlayerFlag( INS_PL_WALKING );
	}
	else if ( ( nINSPressed & INS_IN_WALK ) || bSpeedPressed )
	{
		pShared->AddPlayerFlag( INS_PL_WALKING );
	}
	else if ( ( nINSReleased & INS_IN_WALK ) || bSpeedReleased )
	{
		pShared->RemovePlayerFlag( INS_PL_WALKING );
	}

	// Stance transitions (stand / crouch / prone)
	// C:0x1802DAF80: a fresh jump press while prone stands up (INS2 stance 2 -> 0); the press is
	// consumed so CheckJumpButton does not jump on the same tick (INS2 keeps the prone stance
	// through the transition, which blocks the jump in CanJump S:0x180353770).
	const bool bJumpPressed = ( mv->m_nButtons & IN_JUMP ) && !( mv->m_nOldButtons & IN_JUMP );
	if ( bJumpPressed && pShared->IsProne() )
	{
		pShared->SetStance( STANCE_STAND );
		mv->m_nOldButtons |= IN_JUMP;
	}
	else if ( bPronePressed && player->GetGroundEntity() != NULL )
	{
		if ( pShared->IsProne() )
			pShared->SetStance( STANCE_STAND );
		else
			pShared->SetStance( STANCE_PRONE );
	}
	else if ( bDuckHeld )
	{
		if ( !pShared->IsProne() )
		{
			if ( pShared->CanSlide( gpGlobals->curtime, mv->m_vecVelocity.Length2D() ) )
				pShared->SetSliding( true, gpGlobals->curtime );
			pShared->SetStance( STANCE_CROUCH );
		}
	}
	else if ( !pShared->IsProne() )
	{
		pShared->SetStance( STANCE_STAND );
	}

	// End slide when airborne or slide duration >= theater DistanceByWeight (C:0x1802EA8A0)
	if ( pShared->IsSliding() )
	{
		const float flSlideElapsed = gpGlobals->curtime - pShared->m_flSlideTime;
		if ( !pShared->IsCrouched() || player->GetGroundEntity() == NULL || flSlideElapsed >= pShared->GetSlideDistance() )
			pShared->SetSliding( false, gpGlobals->curtime );
	}

	// Sprint & stamina (C:0x1802E5460, C:0x1802EA6E0)
	pShared->UpdateSprint( gpGlobals->curtime, mv->m_flForwardMove, bSprintHeld );
	const bool bMoving = ( mv->m_vecVelocity.Length2D() > 1.0f );
	pShared->UpdateStamina( gpGlobals->frametime, bMoving, pShared->IsSprinting() );

	// Lean (C:0x1802E4BD0)
	pShared->UpdateLean( gpGlobals->frametime, bLeanLeft, bLeanRight );
}

// Slot 1: S:0x1803353f0 (ProcessMovement)
void CINSGameMovement::ProcessMovement( CBasePlayer *pPlayer, CMoveData *pMove )
{
	if ( pPlayer )
	{
		INS2_PullPlayerNetState( pPlayer );
		const CUserCmd *pCmd = pPlayer->GetCurrentUserCommand();
		if ( pCmd )
			INS2_UpdatePlayerButtonState( pPlayer, INS2_GetUserCmdButtons( pCmd ) );
	}
	BaseClass::ProcessMovement( pPlayer, pMove );
	if ( pPlayer )
		INS2_PushPlayerNetState( pPlayer );
}

// Slot 6: S:0x180333550 (GetPlayerMins(bool)) — tail-thunks to base in INS2
Vector CINSGameMovement::GetPlayerMins( bool ducked ) const
{
	if ( IsINSSurvivor() )
	{
		if ( const CINSPlayerShared *pShared = GetINSShared() )
		{
			if ( pShared->IsProne() )
				return Vector( -17.0f, -17.0f, 0.0f );
		}
		return Vector( -17.0f, -17.0f, 0.0f );
	}
	return BaseClass::GetPlayerMins( ducked );
}

// Slot 7: S:0x180333530 (GetPlayerMaxs(bool)) — tail-thunks to base in INS2
Vector CINSGameMovement::GetPlayerMaxs( bool ducked ) const
{
	if ( IsINSSurvivor() )
	{
		if ( const CINSPlayerShared *pShared = GetINSShared() )
		{
			if ( pShared->IsProne() )
				return Vector( 17.0f, 17.0f, 24.0f );
		}
		return ducked ? Vector( 17.0f, 17.0f, 49.0f ) : Vector( 17.0f, 17.0f, 75.0f );
	}
	return BaseClass::GetPlayerMaxs( ducked );
}

// Slot 8: S:0x180333560 (GetPlayerViewOffset(bool)) — INSViewVectors C:0x180022530
Vector CINSGameMovement::GetPlayerViewOffset( bool ducked ) const
{
	if ( IsINSSurvivorMobile() )
	{
		if ( const CINSPlayerShared *pShared = GetINSShared() )
			return pShared->GetStanceViewOffset();
		return ducked ? Vector( 0.0f, 0.0f, 44.0f ) : Vector( 0.0f, 0.0f, 69.0f );
	}
	return BaseClass::GetPlayerViewOffset( ducked );
}

// Slot 11: S:0x180336860 (UnblockPusher) — base is nullsub_1 in INS2; chain L4D2 pusher unblocking on server
void CINSGameMovement::UnblockPusher( CBasePlayer *pPlayer, CBaseEntity *pPusher )
{
#ifndef CLIENT_DLL
	BaseClass::UnblockPusher( pPlayer, pPusher );
#else
	(void)pPlayer;
	(void)pPusher;
#endif
}

// Slot 12: S:0x180336070 (SetupMovementBounds) — no base virtual in SDK2013; updates INS2 stance hull bounds
void CINSGameMovement::SetupMovementBounds( CMoveData *pMove )
{
	(void)pMove;
	if ( IsINSSurvivorMobile() )
	{
		if ( CINSPlayerShared *pShared = GetINSShared() )
			pShared->UpdateStanceBounds();
	}
}

// Slot 13: S:0x180333540 (GetPlayerMins(void)) — returns stance mins (m_pINSPlayer + 8104)
Vector CINSGameMovement::GetPlayerMins( void ) const
{
	if ( IsINSSurvivorMobile() )
	{
		if ( const CINSPlayerShared *pShared = GetINSShared() )
			return pShared->GetStanceMins();
	}
	return CGameMovement::GetPlayerMins();
}

// Slot 14: S:0x180333520 (GetPlayerMaxs(void)) — returns stance maxs (m_pINSPlayer + 8116)
Vector CINSGameMovement::GetPlayerMaxs( void ) const
{
	if ( IsINSSurvivorMobile() )
	{
		if ( const CINSPlayerShared *pShared = GetINSShared() )
			return pShared->GetStanceMaxs();
	}
	return CGameMovement::GetPlayerMaxs();
}
// Slot 15: S:0x1803366b0 (TracePlayerBBox)
void CINSGameMovement::TracePlayerBBox( const Vector &start, const Vector &end, unsigned int fMask, int collisionGroup, trace_t &pm )
{
	BaseClass::TracePlayerBBox( start, end, fMask, collisionGroup, pm );
}

// Slot 16: S:0x1803353b0 (PlayerSolidMask) — preserves L4D2 team/clip masks via CTerrorGameMovement
unsigned int CINSGameMovement::PlayerSolidMask( bool brushOnly, CBasePlayer *testPlayer )
{
	return BaseClass::PlayerSolidMask( brushOnly, testPlayer );
}

// Slot 17: S:0x180334f00 (PlayerMove)
void CINSGameMovement::PlayerMove( void )
{
	const bool bINS = IsINSSurvivorMobile();
	if ( bINS )
	{
		UpdateINSStanceAndStates();
		SetupMovementBounds( mv );
	}
	BaseClass::PlayerMove();
	// CTerrorGameMovement::PlayerMove ends with ComputeMovementViewOffset (L4D2 stand/duck
	// eye heights); INS2 survivors use their stance's INSViewVectors eye height instead.
	if ( bINS )
	{
		if ( const CINSPlayerShared *pShared = GetINSShared() )
			player->SetViewOffset( pShared->GetStanceViewOffset() );
	}
}

// Slot 25: S:0x180330e80 (AirMove)
void CINSGameMovement::AirMove( void )
{
	BaseClass::AirMove();
}

// Slot 26: S:0x180330ea0 (CanAccelerate) — INS2 allows when !(deadflag) && waterJumpTime == 0 || walking flag
bool CINSGameMovement::CanAccelerate( void )
{
	if ( IsINSSurvivorMobile() )
	{
		if ( const CINSPlayerShared *pShared = GetINSShared() )
		{
			if ( pShared->IsWalking() )
				return true;
		}
	}
	return BaseClass::CanAccelerate();
}

// Slot 28: S:0x180337c30 (WalkMove)
void CINSGameMovement::WalkMove( void )
{
	if ( IsINSSurvivorMobile() )
	{
		const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
		// Apply INS2 directional movement scaling (back 0.65, side 0.60 from theater)
		if ( mv->m_flForwardMove < 0.0f )
			mv->m_flForwardMove *= ps.flFracBackMove;
		if ( mv->m_flSideMove != 0.0f )
			mv->m_flSideMove *= ps.flFracSideMove;
	}
	BaseClass::WalkMove();
}

// Slot 30: S:0x180333470 (FullWalkMove)
void CINSGameMovement::FullWalkMove( void )
{
	BaseClass::FullWalkMove();
}

// Helper for CheckJumpButton: S:0x180353770 (CanJump)
bool CINSGameMovement::CanINSJump() const
{
	if ( !player || player->pl.deadflag )
		return false;
	if ( const CINSPlayerShared *pShared = GetINSShared() )
	{
		if ( pShared->IsProne() || pShared->IsSliding() )
			return false;
	}
	return true;
}

// Slot 38: S:0x180331330 (CheckJumpButton)
// Exact INS2 jump logic:
//   - early return on deadflag (player+4264)
//   - decrement m_flWaterJumpTime (player+5344) by frametime
//   - water level check (player+527 < 4 -> SDK WL_Waist = 2)
//   - ground check + !(oldButtons & IN_JUMP) + CanJump (S:0x180353770)
//   - SetGroundEntity(NULL), consume jump stamina, surface jumpFactor (player->m_pSurfaceData->game.jumpFactor)
//   - jump velocity: sqrtf(2.0f * sv_gravity * 52.0f) * flGroundFactor * flJumpFactor (S:0x180355280)
//   - FinishGravity(), m_outJumpVel.z += delta, m_outStepHeight += 0.15f, m_nOldButtons |= IN_JUMP
bool CINSGameMovement::CheckJumpButton( void )
{
	if ( !IsINSSurvivorMobile() )
		return BaseClass::CheckJumpButton();

	if ( player->pl.deadflag )
	{
		mv->m_nOldButtons |= IN_JUMP;
		return false;
	}

	float flWaterJumpTime = player->GetWaterJumpTime();
	if ( flWaterJumpTime != 0.0f )
	{
		flWaterJumpTime -= gpGlobals->frametime;
		if ( flWaterJumpTime < 0.0f )
			flWaterJumpTime = 0.0f;
		player->SetWaterJumpTime( flWaterJumpTime );
		return false;
	}

	// In water (WL_Waist or deeper): swim upward
	if ( player->GetWaterLevel() >= WL_Waist )
	{
		SetGroundEntity( NULL );
		if ( player->GetWaterType() == CONTENTS_WATER )
			mv->m_vecVelocity.z = 100.0f;
		else if ( player->GetWaterType() == CONTENTS_SLIME )
			mv->m_vecVelocity.z = 80.0f;

		if ( player->GetSwimSoundTime() <= 0.0f )
		{
			player->SetSwimSoundTime( 1000.0f );
			PlaySwimSound();
		}
		return false;
	}

	if ( player->GetGroundEntity() == NULL )
	{
		mv->m_nOldButtons |= IN_JUMP;
		return false;
	}

	if ( ( mv->m_nOldButtons & IN_JUMP ) || !CanINSJump() )
		return false;

	SetGroundEntity( NULL );

	// Consume jump stamina (theater stamina_jump_take, default 15.0)
	CINSPlayerShared *pShared = GetINSShared();
	float flJumpFactor = 1.0f;
	if ( pShared )
	{
		const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
		pShared->ConsumeStamina( ps.flStaminaJumpTake );
		pShared->m_bJumping = true;
		flJumpFactor = pShared->GetJumpFactor();
	}

	float flGroundFactor = 1.0f;
	surfacedata_t *pSurfaceData = player->GetSurfaceData();
	if ( pSurfaceData )
		flGroundFactor = pSurfaceData->game.jumpFactor;
	const float flStartZ = mv->m_vecVelocity.z;
	const float flGravity = sv_gravity.GetFloat();
	const float flJumpVel = sqrtf( 2.0f * flGravity * 52.0f ) * flGroundFactor * flJumpFactor;

	mv->m_vecVelocity.z += flJumpVel;
	FinishGravity();

	mv->m_outJumpVel.z += ( mv->m_vecVelocity.z - flStartZ );
	mv->m_outStepHeight += 0.15f;
	mv->m_nOldButtons |= IN_JUMP;
	return true;
}

// Slot 42: S:0x180333e40 (LadderMove) — delegate to CTerrorGameMovement for L4D2 ladder/SI compatibility
bool CINSGameMovement::LadderMove( void )
{
	return BaseClass::LadderMove();
}

// Slot 43: S:0x180334c90 (OnLadder) — delegate to CTerrorGameMovement for L4D2 CFuncSimpleLadder compatibility
bool CINSGameMovement::OnLadder( trace_t &trace )
{
	return BaseClass::OnLadder( trace );
}

// Slot 44: S:0x180333e20 (LadderDistance) — 10.0f on ladder, else 6.0f
float CINSGameMovement::LadderDistance( void ) const
{
	if ( IsINSSurvivor() )
	{
		return ( player && player->GetMoveType() == MOVETYPE_LADDER ) ? 10.0f : 6.0f;
	}
	return BaseClass::LadderDistance();
}

// Slot 45: S:0x18018fbc0 (LadderMask) — 0x0200400B (MASK_PLAYERSOLID minus CONTENTS_PLAYERCLIP)
unsigned int CINSGameMovement::LadderMask( void ) const
{
	if ( IsINSSurvivor() )
	{
		return ( MASK_PLAYERSOLID & ~CONTENTS_PLAYERCLIP );
	}
	return BaseClass::LadderMask();
}

// Slot 46: S:0x180332d80 (ClimbSpeed) — reads ConVar ladder_climb_speed (default 120)
float CINSGameMovement::ClimbSpeed( void ) const
{
	if ( IsINSSurvivor() )
	{
		return ladder_climb_speed.GetFloat();
	}
	return BaseClass::ClimbSpeed();
}

// Slot 48: S:0x1803337d0 (TryPlayerMove collision / vault hook)
void CINSGameMovement::OnTryPlayerMoveCollision( trace_t &pm )
{
	(void)pm;
}

// Slot 49: S:0x1803334e0 / C:0x1802d8770 (GetFriction) — theater frictionByWeight curve
float CINSGameMovement::GetFriction( CBasePlayer *pPlayer ) const
{
	if ( pPlayer )
	{
		if ( const CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer ) )
			return pShared->GetFriction();
	}
	return sv_friction.GetFloat();
}

// Slot 50: S:0x1803334b0 / C:0x1802d8740 (GetAccelerate) — theater AccelerationByWeight curve
float CINSGameMovement::GetAccelerate( CBasePlayer *pPlayer ) const
{
	if ( pPlayer )
	{
		if ( const CINSPlayerShared *pShared = INS2_GetPlayerShared( pPlayer ) )
			return pShared->GetAcceleration();
	}
	return sv_accelerate.GetFloat();
}

// INS2 sv_stopspeed default "100" (S:0x18000E6A0); L4D2 registers its own sv_stopspeed (75).
static const float INS2_STOPSPEED = 100.0f;

// INS2 base CGameMovement::Accelerate (S:0x180139850): the walk move passes GetAccelerate()
// (S:0x180337C30 → vfunc +0x190) and the acceleration is scaled by max(250, wishspeed), so
// slow stance speeds (crouch walk 46, prone 54) still overcome ground friction.
void CINSGameMovement::Accelerate( Vector &wishdir, float wishspeed, float accel )
{
	if ( !IsINSSurvivorMobile() )
	{
		BaseClass::Accelerate( wishdir, wishspeed, accel );
		return;
	}
	if ( !CanAccelerate() )
		return;
	const float addspeed = wishspeed - mv->m_vecVelocity.Dot( wishdir );
	if ( addspeed <= 0.0f )
		return;
	float accelspeed = GetAccelerate( player ) * gpGlobals->frametime * MAX( 250.0f, wishspeed ) * GetPlayerSurfaceFriction();
	if ( accelspeed > addspeed )
		accelspeed = addspeed;
	mv->m_vecVelocity += accelspeed * wishdir;
}

// INS2 base CGameMovement::Friction (S:0x18013D030): ground friction = GetFriction()
// (vfunc +0x188, FrictionByWeight) × surface friction; control = max(speed, sv_stopspeed).
void CINSGameMovement::Friction( void )
{
	if ( !IsINSSurvivorMobile() )
	{
		BaseClass::Friction();
		return;
	}
	if ( player->GetWaterJumpTime() )
		return;
	const float speed = mv->m_vecVelocity.Length();
	if ( speed < 0.1f )
		return;
	float drop = 0.0f;
	if ( player->GetGroundEntity() != NULL )
	{
		const float friction = GetFriction( player ) * GetPlayerSurfaceFriction();
		const float control = ( speed < INS2_STOPSPEED ) ? INS2_STOPSPEED : speed;
		drop = control * friction * gpGlobals->frametime;
	}
	float newspeed = speed - drop;
	if ( newspeed < 0.0f )
		newspeed = 0.0f;
	if ( newspeed != speed )
	{
		newspeed /= speed;
		mv->m_vecVelocity *= newspeed;
	}
	mv->m_outWishVel -= ( 1.0f - newspeed ) * mv->m_vecVelocity;
}

// Deviation (user requests, 2026-11-28 "reuse L4D2's unstuck", 2026-11-29 "unstuck them instead
// of teleporting"): INS2 survivors are moved to the nearest position they can move from, on the
// server (as CGameMovement::CheckStuck, which the client skips with cl_pred_checkstuck 0):
//  - start-solid in the world or a prop: L4D2's CheckStuck tries 27 small offsets, skips the move
//    every stuck interval and teleports to a teammate only after sv_player_stuck_tolerance (10 s);
//  - wedged: move input for 0.5 s without moving while no horizontal direction offers a clear
//    24-unit hull move (L4D2 has no check for this; the player could not move at all). A wall
//    in front still leaves the sideways moves open, so pressing into it does not count.
// Start-solid inside another character keeps L4D2's behaviour (the move runs, they separate).
#ifdef GAME_DLL
namespace
{
	float s_flINSWedgedSince[MAX_PLAYERS + 1];
	Vector s_vecINSLastOrigin[MAX_PLAYERS + 1];
}
#endif

// A clear 24-unit hull move in some horizontal direction (at the floor or one step up): small
// moves inside a pocket barely larger than the hull do not count.
bool CINSGameMovement::HasINSFreeDirection( const Vector &origin )
{
	for ( int i = 0; i < 8; ++i )
	{
		const float flYaw = DEG2RAD( 45.0f * i );
		const Vector dir( cosf( flYaw ), sinf( flYaw ), 0.0f );
		for ( int nStep = 0; nStep < 2; ++nStep )
		{
			const Vector start = origin + Vector( 0.0f, 0.0f, nStep ? player->m_Local.m_flStepSize : 0.0f );
			trace_t tr;
			TracePlayerBBox( start, start + dir * 24.0f, PlayerSolidMask(), COLLISION_GROUP_PLAYER_MOVEMENT, tr );
			if ( !tr.startsolid && tr.fraction >= 1.0f )
				return true;
		}
	}
	return false;
}

// Nearest free stance-hull position (radius, then height, 16 headings), dropped to the ground
// below it (within 96 units; a raised spot inside a pocket would only fall back into it) and
// reachable from the hull centre by a straight brush trace, so the nudge never crosses a wall;
// with bMobile the landing spot must also have a free direction.
bool CINSGameMovement::FindINSUnstuckPosition( bool bMobile, Vector &result )
{
	static const float kRadii[] = { 2.0f, 4.0f, 8.0f, 12.0f, 16.0f, 24.0f, 32.0f, 48.0f, 64.0f, 80.0f, 96.0f };
	static const float kHeights[] = { 0.0f, 4.0f, 8.0f, 16.0f, 24.0f, 32.0f, -4.0f };
	const Vector origin = mv->GetAbsOrigin();
	const Vector center = ( GetPlayerMins() + GetPlayerMaxs() ) * 0.5f;
	trace_t tr;
	for ( int r = 0; r < ARRAYSIZE( kRadii ); ++r )
	{
		for ( int h = 0; h < ARRAYSIZE( kHeights ); ++h )
		{
			for ( int i = 0; i < 16; ++i )
			{
				const float flYaw = DEG2RAD( 22.5f * i );
				const Vector candidate = origin + Vector( cosf( flYaw ) * kRadii[r], sinf( flYaw ) * kRadii[r], kHeights[h] );
				if ( TestPlayerPosition( candidate, COLLISION_GROUP_PLAYER_MOVEMENT, tr ) != INVALID_EHANDLE )
					continue;
				TracePlayerBBox( candidate, candidate - Vector( 0.0f, 0.0f, 96.0f ), PlayerSolidMask(), COLLISION_GROUP_PLAYER_MOVEMENT, tr );
				if ( tr.startsolid || tr.fraction >= 1.0f )
					continue;
				const Vector landing = tr.endpos;
				UTIL_TraceLine( origin + center, landing + center, PlayerSolidMask( true ), player, COLLISION_GROUP_PLAYER_MOVEMENT, &tr );
				if ( tr.fraction < 1.0f )
					continue;
				if ( bMobile && !HasINSFreeDirection( landing ) )
					continue;
				result = landing;
				return true;
			}
		}
	}
	return false;
}

// Slot 52: S:0x1803322c0 (CheckStuck); INS2 survivors: see above.
int CINSGameMovement::CheckStuck( void )
{
	if ( !IsINSSurvivor() )
		return BaseClass::CheckStuck();
#ifdef CLIENT_DLL
	return 0;
#else
	const int iPlayer = player->entindex();
	if ( iPlayer <= 0 || iPlayer > MAX_PLAYERS )
		return BaseClass::CheckStuck();
	player->m_hLastStuckActor = NULL;
	const Vector origin = mv->GetAbsOrigin();
	trace_t tr;
	m_bInStuckTest = true;
	const CBaseHandle hit = TestPlayerPosition( origin, COLLISION_GROUP_PLAYER_MOVEMENT, tr );
	if ( hit != INVALID_EHANDLE )
	{
		CBaseEntity *pHit = EntityFromEntityHandle( hit.Get() );
		if ( pHit )
			player->m_hLastStuckActor = pHit->MyCombatCharacterPointer();
		Vector free;
		const bool bFound = !player->m_hLastStuckActor.Get() && FindINSUnstuckPosition( false, free );
		m_bInStuckTest = false;
		s_flINSWedgedSince[iPlayer] = 0.0f;
		if ( !bFound )
			return 1;
		mv->SetAbsOrigin( free );
		s_vecINSLastOrigin[iPlayer] = free;
		return 0;
	}

	const bool bInput = mv->m_flForwardMove != 0.0f || mv->m_flSideMove != 0.0f;
	const bool bMoved = ( origin - s_vecINSLastOrigin[iPlayer] ).Length2DSqr() > 0.25f;
	s_vecINSLastOrigin[iPlayer] = origin;
	if ( !bInput || bMoved )
	{
		s_flINSWedgedSince[iPlayer] = 0.0f;
	}
	else if ( s_flINSWedgedSince[iPlayer] == 0.0f )
	{
		s_flINSWedgedSince[iPlayer] = gpGlobals->curtime;
	}
	else if ( gpGlobals->curtime - s_flINSWedgedSince[iPlayer] > 0.5f && !HasINSFreeDirection( origin ) )
	{
		Vector free;
		if ( FindINSUnstuckPosition( true, free ) )
		{
			mv->SetAbsOrigin( free );
			mv->m_vecVelocity.Init();
			s_vecINSLastOrigin[iPlayer] = free;
		}
		s_flINSWedgedSince[iPlayer] = 0.0f;
	}
	m_bInStuckTest = false;
	return 0;
#endif
}

// L4D2's CTerrorGameMovement::CanCheckStuck (S2D33F0) gate by victim state only: its activity
// list names L4D2 survivor sequences INS2 soldiers never play, while INS2 activity numbers can
// fall into it and switch the check off.
bool CINSGameMovement::CanCheckStuck()
{
	CTerrorPlayer *pTerror = ToTerrorPlayer( player );
	if ( !IsINSSurvivor() || !pTerror )
		return BaseClass::CanCheckStuck();
	return !( pTerror->IsIncapacitated() || pTerror->IsBeingPounced() || pTerror->IsJockeyVictim() ||
		pTerror->IsPummelVictim() || pTerror->IsTongueVictim() || pTerror->IsKnockedDown() );
}

// Slot 53: S:0x180332b20 (CheckWater)
bool CINSGameMovement::CheckWater( void )
{
	return BaseClass::CheckWater();
}

// Slot 56: S:0x1803315a0 (CheckParameters). INS2 sets the client max speed to the stance
// speed (S:0x180333570) and clamps the wish move against min(engine max, stance speed).
// CTerrorGameMovement::CheckParameters clamps first against its own crouch/walk caps
// (survivor_crouch_speed 75, walk 85), so for mobile INS survivors the raw move is restored
// and the CCSGameMovement::CheckSpeedParameters clamp re-run with the INS stance speed.
void CINSGameMovement::CheckParameters( void )
{
	const float flRawForward = mv->m_flForwardMove;
	const float flRawSide = mv->m_flSideMove;
	const float flRawUp = mv->m_flUpMove;
	const float flEngineMaxSpeed = mv->m_flMaxSpeed;

	BaseClass::CheckParameters();

	if ( !IsINSSurvivorMobile() )
		return;
	const CINSPlayerShared *pShared = GetINSShared();
	if ( !pShared )
		return;
	if ( pShared->IsSliding() )
	{
		// S:0x1803315A0 slide branch (player flag 0x40), button masks verbatim: duck/alt2 cleared,
		// back set then cleared with jump/use/cancel/strafe/speed; old buttons all but duck.
		// Move = slide speed (theater slide SpeedByWeight, stored by SetSliding S:0x18035B360)
		// x lerp(speedfrac_warmup, speedfrac_max, clamp(remaining / warmup_interval)), where
		// remaining = clamp(1 - elapsed / slide duration (DistanceByWeight), 0, 1) (S:0x180355E40).
		mv->m_nButtons &= 0xFFFF7FFB;
		mv->m_nButtons |= 0x10;
		mv->m_nButtons &= 0xFFFDF989;
		mv->m_nOldButtons = -5;
		const float flSlideSpeed = pShared->GetSlideSpeed();
		const float flDuration = pShared->GetSlideDistance();
		const float flElapsed = gpGlobals->curtime - pShared->m_flSlideTime;
		float flRemaining = 0.0f;
		if ( flDuration == 0.0f )
		{
			if ( flElapsed >= 0.0f )
				flRemaining = 1.0f;
		}
		else
		{
			const float flFrac = ( flElapsed - flDuration ) / -flDuration;
			if ( flFrac >= 0.0f )
				flRemaining = MIN( flFrac, 1.0f );
		}
		const float flMax = player_slide_speedfrac_max.GetFloat();
		const float flWarmup = player_slide_speedfrac_warmup.GetFloat();
		const float flInterval = player_slide_warmup_interval.GetFloat();
		float flMult = flMax;
		if ( flInterval == 0.0f )
		{
			if ( flRemaining < 0.0f )
				flMult = flWarmup;
		}
		else
		{
			flMult = ( flMax - flWarmup ) * clamp( flRemaining / flInterval, 0.0f, 1.0f ) + flWarmup;
		}
		mv->m_flForwardMove = flMult * flSlideSpeed;
		mv->m_flSideMove = 0.0f;
		mv->m_flUpMove = 0.0f;
		mv->m_flMaxSpeed = flEngineMaxSpeed;
		mv->m_flClientMaxSpeed = flMax * flSlideSpeed;
		CheckSpeedParameters();
		return;
	}
	const float flStanceSpeed = pShared->GetBaseStanceSpeed();
	if ( flStanceSpeed <= 0.0f )
		return;
	// Keep any move the base deliberately cleared (frozen / pinned / intro paths).
	if ( mv->m_flForwardMove == 0.0f && mv->m_flSideMove == 0.0f && mv->m_flUpMove == 0.0f )
		return;
	mv->m_flForwardMove = flRawForward;
	mv->m_flSideMove = flRawSide;
	mv->m_flUpMove = flRawUp;
	mv->m_flMaxSpeed = flEngineMaxSpeed;
	mv->m_flClientMaxSpeed = flStanceSpeed;
	CheckSpeedParameters();
}

// Slot 59: S:0x180335370 (PlayerRoughLandingEffects)
void CINSGameMovement::PlayerRoughLandingEffects( float fvol )
{
	BaseClass::PlayerRoughLandingEffects( fvol );
}

// Slot 60: S:0x180294b30 (Duck — nullsub_1 in INS2; delegate to base for non-survivors)
void CINSGameMovement::Duck( void )
{
	if ( !IsINSSurvivorMobile() )
	{
		BaseClass::Duck();
		return;
	}
	// Sync FL_DUCKING / m_bDucked with INS2 stance so L4D2 systems (horde, SI, camera) stay consistent
	if ( const CINSPlayerShared *pShared = GetINSShared() )
	{
		const bool bDucked = ( pShared->IsCrouched() || pShared->IsProne() );
		player->m_Local.m_bDucked = bDucked;
		if ( bDucked )
			player->AddFlag( FL_DUCKING );
		else
			player->RemoveFlag( FL_DUCKING );
		// C:0x1802DAF80 → C:0x1802E3560: outside a stance transition the eye offset is the
		// stance's INSViewVectors eye height. (The animated transition blend of
		// C:0x1802DAA50 is not ported; see ledger.)
		player->SetViewOffset( pShared->GetStanceViewOffset() );
	}
}

// Slot 65: S:0x180294b30 (UpdateDuckJumpEyeOffset — nullsub_1 in INS2)
void CINSGameMovement::UpdateDuckJumpEyeOffset( void )
{
	if ( !IsINSSurvivorMobile() )
		BaseClass::UpdateDuckJumpEyeOffset();
}

// Slot 74: S:0x180335aa0 (SetGroundEntity)
void CINSGameMovement::SetGroundEntity( trace_t *pm )
{
	BaseClass::SetGroundEntity( pm );
	if ( IsINSSurvivor() && pm && pm->m_pEnt )
	{
		if ( CINSPlayerShared *pShared = GetINSShared() )
			pShared->m_bJumping = false;
	}
}

// Slot 76: S:0x180334c20 (LockTraceFilter)
ITraceFilter *CINSGameMovement::LockTraceFilter( int collisionGroup )
{
	return GetMovementTraceFilter( collisionGroup );
}
