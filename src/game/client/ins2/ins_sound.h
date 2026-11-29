//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 client sound playback reproducing operator stacks
//          from vpk:scripts/sound_operator_stacks.txt:
//            - INS_update_weapon: near/distant crossfade (1500-2500u, exp 1.2)
//            - INS_distance_weapon_start: companion distant sound emission
//            - INS_DistantVoiceSwap / INS_DistantVoiceSwap2: distance swap
//            - INS_speed_of_sound: delay = distance / 9002.62 u/s
//            - INS_limit_start / INS_limit_start3: per-entity active copy caps
//
//=============================================================================//
#ifndef INS_SOUND_H
#define INS_SOUND_H
#ifdef _WIN32
#pragma once
#endif

class Vector;
class C_BaseEntity;

namespace INS2Sound
{
	// Default INS_update_weapon crossfade parameters (vpk:scripts/sound_operator_stacks.txt:2713-2822)
	static constexpr float kNearFadeStart = 1500.0f;
	static constexpr float kNearFadeEnd = 2500.0f;
	static constexpr float kNearFadeExponent = 1.2f;
	// INS_speed_of_sound divisor (vpk:scripts/sound_operator_stacks.txt:182-211)
	static constexpr float kSpeedOfSoundUnitsPerSec = 9002.62f;

	// Near-to-distant volume crossfade: 1.0 at <=flStart, 0.0 at >=flEnd, curve 1 - t^flExp.
	float ComputeNearVolume( float flDistanceUnits,
		float flStart = kNearFadeStart,
		float flEnd = kNearFadeEnd,
		float flExp = kNearFadeExponent );

	// Distant-to-near volume crossfade: 0.0 at <=flStart, 1.0 at >=flEnd, curve 1 - (1-t)^flExp.
	float ComputeDistantVolume( float flDistanceUnits,
		float flStart = kNearFadeStart,
		float flEnd = kNearFadeEnd,
		float flExp = kNearFadeExponent );

	// Speed-of-sound delay in seconds (distance / 9002.62 u/s).
	float ComputeSpeedOfSoundDelay( float flDistanceUnits );

	// Play a flattened INS2 sound script entry on the client, applying extracted
	// operator_stacks metadata (ins_sounds_ops.txt): voice swap, near/distant
	// crossfade, companion distant layer, speed-of-sound delay, and per-entity limits.
	void EmitSound( int nEntIndex, const char *pszSoundName, const Vector &vecOrigin, float flVolume = 1.0f );
	void EmitEntitySound( C_BaseEntity *pEntity, const char *pszSoundName, float flVolume = 1.0f );

	// Returns true if pszSoundName has extracted INS2 operator metadata.
	bool HasOperatorMetadata( const char *pszSoundName );
}

#endif // INS_SOUND_H
