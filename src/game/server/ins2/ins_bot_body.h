//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 bot body helpers matching CINSBotBody (S:0x1806a1550):
//          - Head aim tracking interval (S:0x1802f8380) & max angular velocity
//            (S:0x1802f8710) with §2.4 bot_aim_* ConVars from M0 ConVar dump
//          - Posture mobility predicate (S:0x1802f8bf0) & hull width (S:0x1802f8700 -> 32.0f)
//          - Ensures survivor bots use INS2 Security soldier models & CINSPlayerAnimState
//            while AI decisions stay in L4D2 SurvivorIntention.
//
//=============================================================================//
#ifndef INS_BOT_BODY_H
#define INS_BOT_BODY_H
#ifdef _WIN32
#pragma once
#endif

class CTerrorPlayer;

// §2.4 INS2 bot body ConVars (observed in M0 server.dll ConVar dump)
extern ConVar bot_aim_aimtracking_base;
extern ConVar bot_aim_aimtracking_frac_easy;
extern ConVar bot_aim_aimtracking_frac_hard;
extern ConVar bot_aim_aimtracking_frac_impossible;
extern ConVar bot_aim_aimtracking_frac_sprinting_target;
extern ConVar bot_aim_angularvelocity_base;
extern ConVar bot_aim_angularvelocity_base_ooc;
extern ConVar bot_aim_angularvelocity_frac_easy;
extern ConVar bot_aim_angularvelocity_frac_hard;
extern ConVar bot_aim_angularvelocity_frac_impossible;
extern ConVar bot_aim_angularvelocity_frac_sprinting_target;
extern ConVar bot_aim_angularvelocity_uber;

// CINSBotBody::GetHeadAimTrackingInterval (S:0x1802f8380)
float INS2_GetBotHeadAimTrackingInterval( const CTerrorPlayer *pBot, bool bTargetSprinting = false );

// CINSBotBody::GetMaxHeadAngularVelocity (S:0x1802f8710)
float INS2_GetBotMaxHeadAngularVelocity( const CTerrorPlayer *pBot, bool bInCombat );

// CINSBotBody::GetHullWidth (S:0x1802f8700 -> 32.0f)
float INS2_GetBotHullWidth();

// CINSBotBody::IsPostureMobile (S:0x1802f8bf0, bitmask 0x70A on posture 0..10)
bool INS2_IsBotPostureMobile( int nPosture );

// Verifies survivor bot is using an INS2 Security soldier model & CINSPlayerAnimState
void INS2_EnsureBotBodyPresentation( CTerrorPlayer *pBot );

#endif // INS_BOT_BODY_H
