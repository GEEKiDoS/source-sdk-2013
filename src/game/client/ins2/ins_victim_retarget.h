//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: L4D2 survivor special-infected victim animations (pounced, ridden, pulled,
//          carried, getting up, ...) retargeted at runtime onto the INS2 soldier skeleton.
//
//=============================================================================//
#ifndef INS_VICTIM_RETARGET_H
#define INS_VICTIM_RETARGET_H
#ifdef _WIN32
#pragma once
#endif

#include "ai_activity.h"

class C_TerrorPlayer;
class IBoneSetup;
class Vector;
class Quaternion;

// Overwrites the local pose with the L4D2 survivor sequence of `activity` (anim_gambler.mdl) at
// curtime - flStart, retargeted onto the INS2 skeleton and blended by flWeight; false when the
// L4D2 model or the activity's sequence is missing.
bool INS2_ApplyL4D2PoseRetarget( IBoneSetup &boneSetup, Vector pos[], Quaternion q[], Activity activity, float flStart, float flWeight );

// Overwrites the local pose (pos / q, after the main sequence and layers) of an INS2 survivor
// whose server animstate plays an L4D2 activity the INS2 model lacks (m_nINSVictimActivity).
void INS2_ApplyVictimRetarget( C_TerrorPlayer *pPlayer, IBoneSetup &boneSetup, Vector pos[], Quaternion q[] );

#endif // INS_VICTIM_RETARGET_H
