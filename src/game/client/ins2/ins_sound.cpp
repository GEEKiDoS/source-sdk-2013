//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 client sound playback reproducing operator stacks
//          from vpk:scripts/sound_operator_stacks.txt:
//            - INS_update_weapon (1500-2500u crossfade, exp 1.2)
//            - INS_distance_weapon_start (distant layer emission)
//            - INS_DistantVoiceSwap / INS_DistantVoiceSwap2 (distance swap)
//            - INS_speed_of_sound (distance / 9002.62 u/s delay)
//            - INS_limit_start / INS_limit_start3 (per-entity active caps)
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_sound.h"
#include "ins2/ins_weapon_entity.h"
#include "ins2/ins_theater.h"
#include "engine/IEngineSound.h"
#include "SoundEmitterSystem/isoundemittersystembase.h"
#include "igamesystem.h"
#include "c_te_effect_dispatch.h"
#include "filesystem.h"
#include "KeyValues.h"
#include "tier1/utldict.h"
#include "tier1/utlvector.h"
#include "tier1/utlstring.h"
#include "view.h"
#include "c_baseplayer.h"
#include "cdll_util.h"
#include <math.h>

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

extern ISoundEmitterSystemBase *soundemitterbase;

namespace INS2Sound
{
	struct INSSoundOps_t
	{
		CUtlString distantEntry;
		CUtlString swapEntry;
		float flSwapDistance = 0.0f;
		float flXfadeStart = kNearFadeStart;
		float flXfadeEnd = kNearFadeEnd;
		float flXfadeExp = kNearFadeExponent;
		float flVolumeScale = 1.0f;
		int nMaxPerEntity = 0;
		bool bHasXfade = false;
		bool bXfadeNear = false;
		bool bSpeedOfSound = false;
	};

	struct DelayedSound_t
	{
		float flTriggerTime;
		int nEntIndex;
		CUtlString soundName;
		Vector vecOrigin;
		float flVolume;
		int nMaxPerEntity;
	};

	struct ActiveSound_t
	{
		int nEntIndex;
		CUtlSymbol symSound;
		int nGuid;
	};

	float ComputeNearVolume( float flDistanceUnits, float flStart, float flEnd, float flExp )
	{
		// vpk:scripts/sound_operator_stacks.txt INS_update_weapon (with input_map_min=0, input_map_max=1):
		//   xfade = clamp((dist - start) / (end - start), 0, 1)
		//   vol   = 1.0 - pow(xfade, exp)
		if ( flDistanceUnits <= flStart )
			return 1.0f;
		if ( flDistanceUnits >= flEnd || flEnd <= flStart )
			return 0.0f;
		const float t = ( flDistanceUnits - flStart ) / ( flEnd - flStart );
		return clamp( 1.0f - powf( t, flExp ), 0.0f, 1.0f );
	}

	float ComputeDistantVolume( float flDistanceUnits, float flStart, float flEnd, float flExp )
	{
		// vpk:scripts/sound_operator_stacks.txt INS_update_weapon default (input_map_min=1, input_map_max=0):
		//   xfade = clamp((end - dist) / (end - start), 0, 1)
		//   vol   = 1.0 - pow(xfade, exp)
		if ( flDistanceUnits <= flStart )
			return 0.0f;
		if ( flDistanceUnits >= flEnd || flEnd <= flStart )
			return 1.0f;
		const float u = ( flEnd - flDistanceUnits ) / ( flEnd - flStart );
		return clamp( 1.0f - powf( u, flExp ), 0.0f, 1.0f );
	}

	float ComputeSpeedOfSoundDelay( float flDistanceUnits )
	{
		// vpk:scripts/sound_operator_stacks.txt INS_speed_of_sound: distance / 9002.62 u/s
		if ( flDistanceUnits <= 0.0f )
			return 0.0f;
		return flDistanceUnits / kSpeedOfSoundUnitsPerSec;
	}

	class CINS2SoundSystem : public CAutoGameSystemPerFrame
	{
	public:
		CINS2SoundSystem()
			: CAutoGameSystemPerFrame( "CINS2SoundSystem" )
			, m_bOpsLoaded( false )
		{
		}

		virtual bool Init() OVERRIDE
		{
			LoadOpsMetadata();
			return true;
		}

		virtual void Shutdown() OVERRIDE
		{
			m_PendingSounds.Purge();
			m_ActiveSounds.Purge();
			m_Ops.Purge();
			m_bOpsLoaded = false;
		}

		virtual void LevelInitPreEntity() OVERRIDE
		{
			if ( !m_bOpsLoaded )
				LoadOpsMetadata();
		}

		virtual void LevelShutdownPreEntity() OVERRIDE
		{
			m_PendingSounds.Purge();
			m_ActiveSounds.Purge();
		}

		virtual void Update( float frametime ) OVERRIDE
		{
			if ( m_PendingSounds.Count() == 0 )
				return;

			const float flNow = gpGlobals->curtime;
			for ( int i = m_PendingSounds.Count() - 1; i >= 0; --i )
			{
				if ( flNow >= m_PendingSounds[i].flTriggerTime )
				{
					DelayedSound_t item = m_PendingSounds[i];
					m_PendingSounds.FastRemove( i );
					PlayImmediate( item.nEntIndex, item.soundName.Get(), item.vecOrigin, item.flVolume, item.nMaxPerEntity );
				}
			}
		}


		void LoadOpsMetadata()
		{
			m_Ops.Purge();
			m_bOpsLoaded = true;
			if ( !filesystem )
				return;

			KeyValues *pRoot = new KeyValues( "ins_sounds_ops" );
			if ( !pRoot->LoadFromFile( filesystem, "scripts/ins_sounds_ops.txt", "GAME" ) )
			{
				pRoot->deleteThis();
				return;
			}

			for ( KeyValues *pEntry = pRoot->GetFirstTrueSubKey(); pEntry; pEntry = pEntry->GetNextTrueSubKey() )
			{
				INSSoundOps_t ops;
				ops.distantEntry = pEntry->GetString( "distant_entry", "" );
				ops.swapEntry = pEntry->GetString( "swap_entry", "" );
				ops.flSwapDistance = pEntry->GetFloat( "swap_distance", 0.0f );
				if ( pEntry->FindKey( "xfade_start" ) || pEntry->FindKey( "xfade_end" ) )
				{
					ops.bHasXfade = true;
					ops.flXfadeStart = pEntry->GetFloat( "xfade_start", kNearFadeStart );
					ops.flXfadeEnd = pEntry->GetFloat( "xfade_end", kNearFadeEnd );
					ops.flXfadeExp = pEntry->GetFloat( "xfade_exp", kNearFadeExponent );
					ops.bXfadeNear = pEntry->GetInt( "xfade_near", 0 ) != 0;
				}
				ops.flVolumeScale = pEntry->GetFloat( "volume_scale", 1.0f );
				ops.nMaxPerEntity = pEntry->GetInt( "max_per_entity", 0 );
				ops.bSpeedOfSound = pEntry->GetInt( "speed_of_sound", 0 ) != 0;
				m_Ops.Insert( pEntry->GetName(), ops );
			}

			pRoot->deleteThis();
			DevMsg( "[L4I2] Loaded %d INS2 sound operator-stack entries from scripts/ins_sounds_ops.txt\n", m_Ops.Count() );
		}

		const INSSoundOps_t *FindOps( const char *pszSoundName )
		{
			if ( !m_bOpsLoaded )
				LoadOpsMetadata();
			if ( !pszSoundName || !pszSoundName[0] )
				return NULL;
			const int idx = m_Ops.Find( pszSoundName );
			return ( idx != m_Ops.InvalidIndex() ) ? &m_Ops[idx] : NULL;
		}

		void EnforcePerEntityLimit( int nEntIndex, const char *pszSoundName, int nMaxPerEntity )
		{
			if ( nMaxPerEntity <= 0 || !enginesound )
				return;

			const CUtlSymbol sym( pszSoundName );
			int nLiveCount = 0;
			for ( int i = m_ActiveSounds.Count() - 1; i >= 0; --i )
			{
				if ( !enginesound->IsSoundStillPlaying( m_ActiveSounds[i].nGuid ) )
				{
					m_ActiveSounds.Remove( i );
					continue;
				}
				if ( m_ActiveSounds[i].nEntIndex == nEntIndex && m_ActiveSounds[i].symSound == sym )
				{
					++nLiveCount;
				}
			}

			// Stop oldest matching entries on this entity until strictly below cap.
			for ( int i = 0; i < m_ActiveSounds.Count() && nLiveCount >= nMaxPerEntity; )
			{
				if ( m_ActiveSounds[i].nEntIndex == nEntIndex && m_ActiveSounds[i].symSound == sym )
				{
					enginesound->StopSoundByGuid( m_ActiveSounds[i].nGuid );
					m_ActiveSounds.Remove( i );
					--nLiveCount;
				}
				else
				{
					++i;
				}
			}
		}

		void PlayImmediate( int nEntIndex, const char *pszSoundName, const Vector &vecOrigin, float flVolume, int nMaxPerEntity )
		{
			if ( !enginesound || !soundemitterbase || !pszSoundName || !pszSoundName[0] )
				return;
			if ( flVolume <= 0.001f )
				return;

			CSoundParameters params;
			if ( !soundemitterbase->GetParametersForSound( pszSoundName, params, GENDER_NONE ) )
				return;

			if ( !params.soundname[0] )
				return;

			EnforcePerEntityLimit( nEntIndex, pszSoundName, nMaxPerEntity );

			CLocalPlayerFilter filter;
			const float flFinalVol = clamp( params.volume * flVolume, 0.0f, 1.0f );
			enginesound->EmitSound(
				filter,
				nEntIndex,
				params.channel,
				params.soundname,
				flFinalVol,
				params.soundlevel,
				0,
				params.pitch,
				0,
				&vecOrigin );

			if ( nMaxPerEntity > 0 )
			{
				const int nGuid = enginesound->GetGuidForLastSoundEmitted();
				if ( nGuid > 0 )
				{
					ActiveSound_t rec;
					rec.nEntIndex = nEntIndex;
					rec.symSound = CUtlSymbol( pszSoundName );
					rec.nGuid = nGuid;
					m_ActiveSounds.AddToTail( rec );
				}
			}
		}

		void EmitWithOps( int nEntIndex, const char *pszSoundName, const Vector &vecOrigin, float flVolume, int nDepth )
		{
			if ( !pszSoundName || !pszSoundName[0] || nDepth > 4 )
				return;

			const float flDist = ( vecOrigin - MainViewOrigin() ).Length();
			const INSSoundOps_t *pOps = FindOps( pszSoundName );

			if ( pOps )
			{
				// 1. INS_DistantVoiceSwap / INS_DistantVoiceSwap2: swap to distant entry above threshold
				if ( !pOps->swapEntry.IsEmpty() && flDist > pOps->flSwapDistance )
				{
					EmitWithOps( nEntIndex, pOps->swapEntry.Get(), vecOrigin, flVolume, nDepth + 1 );
					return;
				}

				// 2. INS_distance_weapon_start: start companion distant layer in parallel
				if ( !pOps->distantEntry.IsEmpty() )
				{
					EmitWithOps( nEntIndex, pOps->distantEntry.Get(), vecOrigin, flVolume, nDepth + 1 );
				}

				// 3. INS_update_weapon crossfade & volume_accumulate scale
				float flScaledVol = flVolume * pOps->flVolumeScale;
				if ( pOps->bHasXfade )
				{
					const float flXfade = pOps->bXfadeNear
						? ComputeNearVolume( flDist, pOps->flXfadeStart, pOps->flXfadeEnd, pOps->flXfadeExp )
						: ComputeDistantVolume( flDist, pOps->flXfadeStart, pOps->flXfadeEnd, pOps->flXfadeExp );
					flScaledVol *= flXfade;
				}

				if ( flScaledVol <= 0.001f )
					return;

				// 4. INS_speed_of_sound delay (also apply speed-of-sound delay on distant layer when >1500u)
				const bool bDelay = pOps->bSpeedOfSound || ( pOps->bHasXfade && !pOps->bXfadeNear );
				const float flDelay = bDelay ? ComputeSpeedOfSoundDelay( flDist ) : 0.0f;
				if ( flDelay > 0.005f )
				{
					DelayedSound_t pending;
					pending.flTriggerTime = gpGlobals->curtime + flDelay;
					pending.nEntIndex = nEntIndex;
					pending.soundName = pszSoundName;
					pending.vecOrigin = vecOrigin;
					pending.flVolume = flScaledVol;
					pending.nMaxPerEntity = pOps->nMaxPerEntity;
					m_PendingSounds.AddToTail( pending );
				}
				else
				{
					PlayImmediate( nEntIndex, pszSoundName, vecOrigin, flScaledVol, pOps->nMaxPerEntity );
				}
				return;
			}

			// Non-operator v1 sound entry: play immediately.
			PlayImmediate( nEntIndex, pszSoundName, vecOrigin, flVolume, 0 );
		}

	private:
		bool m_bOpsLoaded;
		CUtlDict<INSSoundOps_t, int> m_Ops;
		CUtlVector<DelayedSound_t> m_PendingSounds;
		CUtlVector<ActiveSound_t> m_ActiveSounds;
	};

	static CINS2SoundSystem s_INS2SoundSystem;

	void EmitSound( int nEntIndex, const char *pszSoundName, const Vector &vecOrigin, float flVolume )
	{
		s_INS2SoundSystem.EmitWithOps( nEntIndex, pszSoundName, vecOrigin, flVolume, 0 );
	}

	void EmitEntitySound( C_BaseEntity *pEntity, const char *pszSoundName, float flVolume )
	{
		if ( !pEntity )
			return;
		EmitSound( pEntity->entindex(), pszSoundName, pEntity->GetAbsOrigin(), flVolume );
	}


	bool HasOperatorMetadata( const char *pszSoundName )
	{
		return s_INS2SoundSystem.FindOps( pszSoundName ) != NULL;
	}
}

// Server CWeaponINSBase::WeaponSound broadcasts this effect for shot sounds (L4D2's weapon_fire
// event is "local" and never reaches clients). Routing follows C:0x1803A06A0: the shooter and
// in-eye spectators (CFirstPersonRecipientFilter C:0x18025E960) hear "<type>_local", everyone
// else "<type>"; without a local entry everyone hears "<type>". m_fFlags bit 0 = silenced.
static void INS2WeaponFireCallback( const CEffectData &data )
{
	C_BasePlayer *pShooter = ToBasePlayer( data.GetEntity() );
	C_WeaponINSBase *pWeapon = pShooter ? ToINSWeapon( pShooter->GetActiveWeapon() ) : NULL;
	const INSWeaponDef_t *pDef = pWeapon ? pWeapon->GetINSDef() : NULL;
	if ( !pDef )
		return;
	const bool bSilenced = ( data.m_fFlags & 1 ) != 0;
	const char *pszSound = bSilenced ? pDef->soundShotSilent.Get() : pDef->soundShotSingle.Get();
	const char *pszLocal = bSilenced ? pDef->soundShotSilentLocal.Get() : pDef->soundShotSingleLocal.Get();
	C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
	const bool bFirstPerson = pLocal && ( pLocal == pShooter ||
		( pLocal->GetObserverMode() == OBS_MODE_IN_EYE && pLocal->GetObserverTarget() == pShooter ) );
	if ( bFirstPerson && pszLocal[0] )
		INS2Sound::EmitSound( pShooter->entindex(), pszLocal, pShooter->WorldSpaceCenter(), 1.0f );
	else
		INS2Sound::EmitSound( pShooter->entindex(), pszSound, pShooter->WorldSpaceCenter(), 1.0f );
}
DECLARE_CLIENT_EFFECT( "INS2WeaponFire", INS2WeaponFireCallback );

// M7 verification helper: play any INS2 sound at a specified distance along view forward.
// Example: ins_test_sound Weapon_M4a1.Single 1000 ; ins_test_sound Weapon_M4a1.Single 3000
CON_COMMAND( ins_test_sound, "Test INS2 sound playback at distance: ins_test_sound <sound_name> [distance_units]" )
{
	const char *pszName = ( args.ArgC() >= 2 ) ? args.Arg( 1 ) : "Weapon_M4a1.Single";
	const float flDist = ( args.ArgC() >= 3 ) ? static_cast<float>( atof( args.Arg( 2 ) ) ) : 1000.0f;

	Vector vecForward;
	AngleVectors( MainViewAngles(), &vecForward );
	const Vector vecOrigin = MainViewOrigin() + vecForward * flDist;

	const float flNear = INS2Sound::ComputeNearVolume( flDist );
	const float flDistant = INS2Sound::ComputeDistantVolume( flDist );
	const float flDelay = INS2Sound::ComputeSpeedOfSoundDelay( flDist );

	Msg( "[L4I2] ins_test_sound '%s' dist=%.0fu nearVol=%.3f distVol=%.3f delay=%.3fs\n",
		pszName, flDist, flNear, flDistant, flDelay );
	INS2Sound::EmitSound( SOUND_FROM_WORLD, pszName, vecOrigin, 1.0f );
}
