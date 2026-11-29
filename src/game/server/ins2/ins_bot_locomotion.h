//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 bot locomotion & input hold helpers for SurvivorBot:
//          - Button hold timers (sprint, walk, prone, lean, firemode, ironsight,
//            special1) mirroring CINSNextBot input slots 558-571 (S:0x18069ee20)
//            and INextBotPlayerInput::PressWalkButton (S:0x1806a02d0 slots 22-23)
//          - §2.4 bot locomotion ConVars (names/defaults/bounds from M0 ConVar dump)
//          - CINSBotLocomotion::Update/Approach/GetMaxJumpHeight/GetDeathDropHeight
//            integration hooks for SurvivorLocomotion.
//
//=============================================================================//
#ifndef INS_BOT_LOCOMOTION_H
#define INS_BOT_LOCOMOTION_H
#ifdef _WIN32
#pragma once
#endif

#include "utlvector.h"
#include "NextBot/NextBotInterface.h"
#include "NextBot/NextBotUtil.h"

class CTerrorPlayer;
class SurvivorBot;
class SurvivorLocomotion;
class CUserCmd;

// §2.4 INS2 bot locomotion ConVars (observed in M0 server.dll ConVar dump)
extern ConVar bot_loco_hurry_sprinthold_min;
extern ConVar bot_loco_hurry_sprinthold_max;
extern ConVar bot_loco_slowdown_walkhold_min;
extern ConVar bot_loco_slowdown_walkhold_max;
extern ConVar bot_loco_pronehold_min;
extern ConVar bot_loco_pronehold_max;
extern ConVar bot_loco_path_minlookahead;
extern ConVar ins_bot_path_update_interval;

// Per-bot INS2 button hold state matching CINSNextBot::Update (S:0x1802f6170)
// and CINSNextBot::Spawn (S:0x1802f57b0).
struct INSBotInputHolds_t
{
	int m_nInputButtons; // immediate INS2 button bits (IN_INS_*)
	CountdownTimer m_sprintTimer;     // CINSNextBot +0xD7D8 (slot 558/559, 0x8000)
	CountdownTimer m_walkTimer;       // CINSNextBot +0xD7E8 (INextBotPlayerInput 22/23, 0x10000)
	CountdownTimer m_proneTimer;      // CINSNextBot +0xD7F8 (slot 560/561, 0x8)
	CountdownTimer m_leanLeftTimer;   // CINSNextBot +0xD808 (slot 562/563, 0x2000)
	CountdownTimer m_leanRightTimer;  // CINSNextBot +0xD818 (slot 564/565, 0x4000)
	CountdownTimer m_firemodeTimer;   // CINSNextBot +0xD828 (slot 566/567, 0x1000)
	CountdownTimer m_ironsightTimer;  // CINSNextBot +0xD838 (slot 568/569, 0x40000)
	CountdownTimer m_special1Timer;   // CINSNextBot +0xD848 (slot 570/571, 0x20000)
	CountdownTimer m_pathUpdateTimer; // ins_bot_path_update_interval (0.05s)

	void Reset();
	int  CollectINSButtons(); // evaluates timers & clears one-shot m_nInputButtons

	// Press/Release pairs matching CINSNextBot vtable slots 558-571 (S:0x18069ee20)
	void PressSprintButton( float flDuration = -1.0f );
	void ReleaseSprintButton();
	void PressWalkButton( float flDuration = -1.0f );
	void ReleaseWalkButton();
	void PressProneButton( float flDuration = -1.0f );
	void ReleaseProneButton();
	void PressLeanLeftButton( float flDuration = -1.0f );
	void ReleaseLeanLeftButton();
	void PressLeanRightButton( float flDuration = -1.0f );
	void ReleaseLeanRightButton();
	void PressFiremodeButton( float flDuration = -1.0f );
	void ReleaseFiremodeButton();
	void PressIronsightButton( float flDuration = -1.0f );
	void ReleaseIronsightButton();
	void PressSpecial1Button( float flDuration = -1.0f );
	void ReleaseSpecial1Button();
};

// Accessors keyed by bot entindex (1..MAX_PLAYERS)
INSBotInputHolds_t *INS2_GetBotInputHolds( CTerrorPlayer *pPlayer );
void INS2_ResetBotInputHolds( CTerrorPlayer *pPlayer );

// Called from SurvivorLocomotion::Update() under #if defined( INSURGENCY2 ):
// drives sprint/walk/prone holds using §2.4 convars + L4D2 SurvivorIntention pace/hurry
// and updates INS2_UpdatePlayerButtonState for the bot.
void INS2_UpdateSurvivorBotLocomotion( SurvivorLocomotion *pLoco, CTerrorPlayer *pPlayer );

// Populates cmd->m_nINSButtons for a bot before ProcessUsercmds (if called from bot PhysicsSimulate)
void INS2_ApplyBotButtonsToUserCmd( CTerrorPlayer *pPlayer, CUserCmd *pCmd );

// L4I2: a survivor bot's shove (IN_ATTACK2) becomes the INS2 quick melee (guarded NextBotPlayer hook)
void INS2_ApplyBotShoveToUserCmd( CBasePlayer *pPlayer, CUserCmd *pCmd );

// INS2 CINSBotLocomotion scalar constants (S:0x1802fda60, S:0x1802fd880)
float INS2_GetBotMaxJumpHeight();
float INS2_GetBotDeathDropHeight();
float INS2_GetBotRunSpeed();
float INS2_GetBotWalkSpeed();
float INS2_GetBotSprintSpeed();

#endif // INS_BOT_LOCOMOTION_H
