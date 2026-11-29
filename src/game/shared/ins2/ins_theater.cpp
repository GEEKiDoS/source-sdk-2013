//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 theater loader and typed section database.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_theater.h"
#include "filesystem.h"
#include "KeyValues.h"
#include "convar.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

#ifdef GAME_DLL
ConVar mp_theater_override( "mp_theater_override", "default_checkpoint", FCVAR_REPLICATED, "Override theater file name." );
#else
static ConVarRef s_mp_theater_override( "mp_theater_override" );
#endif

static CINSTheater s_INSTheater;

CINSTheater *INSTheater()
{
	return &s_INSTheater;
}

static int __cdecl CompareCurvePoints( const INSTheaterCurvePoint_t *a, const INSTheaterCurvePoint_t *b )
{
	if ( a->x < b->x ) return -1;
	if ( a->x > b->x ) return 1;
	return 0;
}

void INSTheaterCurve_t::Parse( KeyValues *pKV )
{
	points.RemoveAll();
	if ( !pKV )
		return;

	for ( KeyValues *pSub = pKV->GetFirstValue(); pSub; pSub = pSub->GetNextValue() )
	{
		INSTheaterCurvePoint_t pt;
		pt.x = (float)atof( pSub->GetName() );
		pt.y = pSub->GetFloat();
		points.AddToTail( pt );
	}
	points.Sort( CompareCurvePoints );
}

float INSTheaterCurve_t::Evaluate( float x, float flDefault ) const
{
	const int n = points.Count();
	if ( n == 0 )
		return flDefault;
	if ( n == 1 || x <= points[0].x )
		return points[0].y;
	if ( x >= points[n - 1].x )
		return points[n - 1].y;

	for ( int i = 0; i < n - 1; ++i )
	{
		if ( x >= points[i].x && x <= points[i + 1].x )
		{
			const float dx = points[i + 1].x - points[i].x;
			if ( dx <= 0.0f )
				return points[i].y;
			const float t = ( x - points[i].x ) / dx;
			return points[i].y + t * ( points[i + 1].y - points[i].y );
		}
	}
	return points[n - 1].y;
}

static void ParseHitgroupTable( KeyValues *pKV, float flOut[8] )
{
	if ( !pKV )
		return;
	if ( pKV->FindKey( "HITGROUP_GENERIC" ) )  flOut[0] = pKV->GetFloat( "HITGROUP_GENERIC", flOut[0] );
	if ( pKV->FindKey( "HITGROUP_HEAD" ) )     flOut[1] = pKV->GetFloat( "HITGROUP_HEAD", flOut[1] );
	if ( pKV->FindKey( "HITGROUP_CHEST" ) )    flOut[2] = pKV->GetFloat( "HITGROUP_CHEST", flOut[2] );
	if ( pKV->FindKey( "HITGROUP_STOMACH" ) )  flOut[3] = pKV->GetFloat( "HITGROUP_STOMACH", flOut[3] );
	if ( pKV->FindKey( "HITGROUP_LEFTARM" ) )  flOut[4] = pKV->GetFloat( "HITGROUP_LEFTARM", flOut[4] );
	if ( pKV->FindKey( "HITGROUP_RIGHTARM" ) ) flOut[5] = pKV->GetFloat( "HITGROUP_RIGHTARM", flOut[5] );
	if ( pKV->FindKey( "HITGROUP_LEFTLEG" ) )  flOut[6] = pKV->GetFloat( "HITGROUP_LEFTLEG", flOut[6] );
	if ( pKV->FindKey( "HITGROUP_RIGHTLEG" ) ) flOut[7] = pKV->GetFloat( "HITGROUP_RIGHTLEG", flOut[7] );
}

static Vector ParseVector3( const char *pszStr, const Vector &vecDefault )
{
	if ( !pszStr || !pszStr[0] )
		return vecDefault;
	Vector v = vecDefault;
	sscanf( pszStr, "%f %f %f", &v.x, &v.y, &v.z );
	return v;
}

static void ParseFloatRange( const char *pszStr, float &flMin, float &flMax )
{
	if ( !pszStr || !pszStr[0] )
		return;
	float a = flMin, b = flMax;
	int n = sscanf( pszStr, "%f %f", &a, &b );
	if ( n == 2 )
	{
		flMin = a;
		flMax = b;
	}
	else if ( n == 1 )
	{
		flMin = a;
		flMax = a;
	}
}

static int ParseFireModesString( const char *pszModes )
{
	// S:0x1806CD220: semi=0, burst=1, full=2, rapid=3, slow=4, bolt=5, pump=6
	if ( !pszModes || !pszModes[0] )
		return 0;
	int nMask = 0;
	if ( Q_stristr( pszModes, "semi" ) )  nMask |= ( 1 << 0 );
	if ( Q_stristr( pszModes, "burst" ) ) nMask |= ( 1 << 1 );
	if ( Q_stristr( pszModes, "full" ) )  nMask |= ( 1 << 2 );
	if ( Q_stristr( pszModes, "rapid" ) ) nMask |= ( 1 << 3 );
	if ( Q_stristr( pszModes, "slow" ) )  nMask |= ( 1 << 4 );
	if ( Q_stristr( pszModes, "bolt" ) )  nMask |= ( 1 << 5 );
	if ( Q_stristr( pszModes, "pump" ) )  nMask |= ( 1 << 6 );
	return nMask;
}

unsigned int INS2_ParseWeaponAbilities( const char *pszAbilities )
{
	// S:0x1803903B0 / S:0x1803941E0: the value is split on " ," (strtok) and each token is
	// looked up case-insensitively in S:0x1806CB9D0 (S:0x1803B2510); unknown names are skipped.
	static const char *s_pszAbilityNames[] =
	{
		"ironsight", "bipod", "flashlight", "lasersights", "foregrip", "silencer", "speedreload", "stripperclip", "bayonet",
	};
	if ( !pszAbilities || !pszAbilities[0] )
		return 0;
	char szBuf[256];
	Q_strncpy( szBuf, pszAbilities, sizeof( szBuf ) );
	unsigned int nBits = 0;
	for ( char *pszTok = strtok( szBuf, " ," ); pszTok; pszTok = strtok( NULL, " ," ) )
	{
		for ( int i = 0; i < ARRAYSIZE( s_pszAbilityNames ); ++i )
		{
			if ( Q_stricmp( pszTok, s_pszAbilityNames[i] ) == 0 )
			{
				nBits |= ( 1u << i );
				break;
			}
		}
	}
	return nBits;
}

static bool TeamAccessAllowsSecurity( const char *pszTeamAccess )
{
	if ( !pszTeamAccess || !pszTeamAccess[0] )
		return true;
	return Q_stristr( pszTeamAccess, "security" ) != NULL;
}

CINSTheater::CINSTheater()
	: m_bLoaded( false )
{
}

CINSTheater::~CINSTheater()
{
	Clear();
}

void CINSTheater::Clear()
{
	m_Ammo.PurgeAndDeleteElements();
	m_Gear.PurgeAndDeleteElements();
	m_Weapons.PurgeAndDeleteElements();
	m_Upgrades.PurgeAndDeleteElements();
	m_Explosives.PurgeAndDeleteElements();
	m_TeamViewmodelHands.Purge();
	m_PlayerSettings.Reset();
	m_szTheaterName.Clear();
	m_bLoaded = false;
}

static bool IsDuplicateListBlock( const char *pszName )
{
	return Q_stricmp( pszName, "allowed_weapons" ) == 0 ||
		Q_stricmp( pszName, "excluded_upgrades" ) == 0 ||
		Q_stricmp( pszName, "excludes" ) == 0 ||
		Q_stricmp( pszName, "weapons" ) == 0 ||
		Q_stricmp( pszName, "excluded_weapons" ) == 0;
}

void CINSTheater::MergeKVRecursive( KeyValues *pDst, KeyValues *pSrc )
{
	if ( !pDst || !pSrc )
		return;

	for ( KeyValues *pSub = pSrc->GetFirstSubKey(); pSub; pSub = pSub->GetNextKey() )
	{
		const char *pszName = pSub->GetName();
		if ( Q_stricmp( pszName, "#base" ) == 0 )
			continue;

		if ( pSub->GetDataType() == KeyValues::TYPE_NONE )
		{
			if ( IsDuplicateListBlock( pszName ) )
			{
				// Preserve repeated leaf keys (e.g. multiple "weapon" entries in allowed_weapons);
				// child override replaces the entire list block, matching KeyValues::RecursiveMergeKeyValues.
				if ( KeyValues *pOld = pDst->FindKey( pszName ) )
				{
					pDst->RemoveSubKey( pOld );
					pOld->deleteThis();
				}
				pDst->AddSubKey( pSub->MakeCopy() );
			}
			else
			{
				KeyValues *pDstSub = pDst->FindKey( pszName, true );
				MergeKVRecursive( pDstSub, pSub );
			}
		}
		else
		{
			pDst->SetString( pszName, pSub->GetString() );
		}
	}
}

KeyValues *CINSTheater::LoadTheaterKVRecursive( const char *pszTheaterFile, int nDepth )
{
	if ( !pszTheaterFile || !pszTheaterFile[0] || nDepth > 16 )
		return NULL;

	char szPath[MAX_PATH];
	if ( Q_stristr( pszTheaterFile, "scripts/theaters/" ) || Q_stristr( pszTheaterFile, "scripts\\theaters\\" ) )
		Q_strncpy( szPath, pszTheaterFile, sizeof( szPath ) );
	else
		Q_snprintf( szPath, sizeof( szPath ), "scripts/theaters/%s", pszTheaterFile );

	if ( !Q_stristr( szPath, ".theater" ) )
		Q_strncat( szPath, ".theater", sizeof( szPath ) );

	KeyValues *pRaw = new KeyValues( "theater_file" );
	if ( !pRaw->LoadFromFile( filesystem, szPath, "GAME" ) )
	{
		Warning( "[L4I2] Failed to load theater file: %s\n", szPath );
		pRaw->deleteThis();
		return NULL;
	}

	// Collect #base directives (they can appear at root or inside the file)
	KeyValues *pMerged = new KeyValues( "theater" );
	for ( KeyValues *pSub = pRaw->GetFirstSubKey(); pSub; pSub = pSub->GetNextKey() )
	{
		if ( Q_stricmp( pSub->GetName(), "#base" ) == 0 )
		{
			KeyValues *pBase = LoadTheaterKVRecursive( pSub->GetString(), nDepth + 1 );
			if ( pBase )
			{
				MergeKVRecursive( pMerged, pBase );
				pBase->deleteThis();
			}
		}
	}

	KeyValues *pTheaterBlock = pRaw->FindKey( "theater" );
	if ( pTheaterBlock )
	{
		MergeKVRecursive( pMerged, pTheaterBlock );
	}
	else if ( Q_stricmp( pRaw->GetName(), "theater" ) == 0 )
	{
		MergeKVRecursive( pMerged, pRaw );
	}

	pRaw->deleteThis();
	return pMerged;
}

KeyValues *CINSTheater::ResolveImports( KeyValues *pSection, KeyValues *pEntry, int nDepth )
{
	if ( !pSection || !pEntry || nDepth > 12 )
		return NULL;

	KeyValues *pResolved = new KeyValues( pEntry->GetName() );
	const char *pszImport = pEntry->GetString( "import", NULL );
	if ( pszImport && pszImport[0] )
	{
		KeyValues *pBaseEntry = pSection->FindKey( pszImport );
		if ( pBaseEntry && pBaseEntry != pEntry )
		{
			KeyValues *pBaseResolved = ResolveImports( pSection, pBaseEntry, nDepth + 1 );
			if ( pBaseResolved )
			{
				MergeKVRecursive( pResolved, pBaseResolved );
				pBaseResolved->deleteThis();
			}
		}
	}
	MergeKVRecursive( pResolved, pEntry );
	return pResolved;
}

bool CINSTheater::Load( const char *pszTheaterName )
{
	Clear();

	const char *pszName = pszTheaterName;
	if ( !pszName || !pszName[0] )
	{
#ifdef GAME_DLL
		pszName = mp_theater_override.GetString();
#else
		pszName = s_mp_theater_override.IsValid() ? s_mp_theater_override.GetString() : "default_checkpoint";
#endif
	}
	if ( !pszName || !pszName[0] )
		pszName = "default_checkpoint";

	KeyValues *pRoot = LoadTheaterKVRecursive( pszName, 0 );
	if ( !pRoot )
		return false;

	m_szTheaterName = pszName;
	ParsePlayerSettings( pRoot->FindKey( "player_settings" ) );
	ParseAmmoSection( pRoot->FindKey( "ammo" ) );
	ParseGearSection( pRoot->FindKey( "player_gear" ) );
	ParseWeaponsSection( pRoot->FindKey( "weapons" ) );
	ParseUpgradesSection( pRoot->FindKey( "weapon_upgrades" ) );
	ParseExplosivesSection( pRoot->FindKey( "explosives" ) );
	ParsePlayerTemplates( pRoot->FindKey( "player_templates" ) );
	ParseL4D2Balance();

	pRoot->deleteThis();
	m_bLoaded = true;
	Msg( "[L4I2] Loaded theater '%s': %d weapons, %d upgrades, %d gear, %d ammo, %d explosives\n",
		m_szTheaterName.Get(), m_Weapons.Count(), m_Upgrades.Count(), m_Gear.Count(), m_Ammo.Count(), m_Explosives.Count() );
	return true;
}

void CINSTheater::ParsePlayerSettings( KeyValues *pSection )
{
	if ( !pSection )
		return;

	if ( KeyValues *pW = pSection->FindKey( "weight" ) )
	{
		m_PlayerSettings.flFracJumpForce = pW->GetFloat( "frac_jump_force", m_PlayerSettings.flFracJumpForce );
		m_PlayerSettings.flMinWeight = pW->GetFloat( "min_weight", m_PlayerSettings.flMinWeight );
		m_PlayerSettings.flMaxWeight = pW->GetFloat( "max_weight", m_PlayerSettings.flMaxWeight );
	}
	if ( KeyValues *pS = pSection->FindKey( "speed" ) )
	{
		m_PlayerSettings.flFracSideMove = pS->GetFloat( "frac_side_move", m_PlayerSettings.flFracSideMove );
		m_PlayerSettings.flFracBackMove = pS->GetFloat( "frac_back_move", m_PlayerSettings.flFracBackMove );
		m_PlayerSettings.flFracSideStep = pS->GetFloat( "frac_side_step", m_PlayerSettings.flFracSideStep );
		m_PlayerSettings.flFracSpeedWater = pS->GetFloat( "frac_speed_water", m_PlayerSettings.flFracSpeedWater );
		m_PlayerSettings.flFracSpeedReload = pS->GetFloat( "frac_speed_reload", m_PlayerSettings.flFracSpeedReload );
		m_PlayerSettings.flSpeedProne = pS->GetFloat( "speed_prone", m_PlayerSettings.flSpeedProne );
		m_PlayerSettings.flSpeedCrouchWalk = pS->GetFloat( "speed_crouch_walk", m_PlayerSettings.flSpeedCrouchWalk );
		m_PlayerSettings.flSpeedCrouchRun = pS->GetFloat( "speed_crouch_run", m_PlayerSettings.flSpeedCrouchRun );
		m_PlayerSettings.flSpeedWalk = pS->GetFloat( "speed_walk", m_PlayerSettings.flSpeedWalk );
		m_PlayerSettings.flSpeedRun = pS->GetFloat( "speed_run", m_PlayerSettings.flSpeedRun );
		m_PlayerSettings.flSpeedSprint = pS->GetFloat( "speed_sprint", m_PlayerSettings.flSpeedSprint );
		m_PlayerSettings.accelByWeight.Parse( pS->FindKey( "AccelerationByWeight" ) );
		m_PlayerSettings.decelByWeight.Parse( pS->FindKey( "DecelerationByWeight" ) );
		m_PlayerSettings.frictionByWeight.Parse( pS->FindKey( "FrictionByWeight" ) );
	}
	if ( KeyValues *pT = pSection->FindKey( "turning" ) )
	{
		m_PlayerSettings.flFracTurnSprint = pT->GetFloat( "frac_turn_sprint", m_PlayerSettings.flFracTurnSprint );
		m_PlayerSettings.flFracTurnLean = pT->GetFloat( "frac_turn_lean", m_PlayerSettings.flFracTurnLean );
		m_PlayerSettings.flFracTurnCrawl = pT->GetFloat( "frac_turn_crawl", m_PlayerSettings.flFracTurnCrawl );
		m_PlayerSettings.flFracTurnProneLimit = pT->GetFloat( "frac_turn_prone_limit", m_PlayerSettings.flFracTurnProneLimit );
		m_PlayerSettings.flProneYawLimitAmount = pT->GetFloat( "prone_yaw_limit_amount", m_PlayerSettings.flProneYawLimitAmount );
		m_PlayerSettings.flProneYawLimitApproach = pT->GetFloat( "prone_yaw_limit_approach", m_PlayerSettings.flProneYawLimitApproach );
	}
	if ( KeyValues *pSt = pSection->FindKey( "stamina" ) )
	{
		m_PlayerSettings.staminaMaxByWeight.Parse( pSt->FindKey( "StaminaMaxByWeight" ) );
		m_PlayerSettings.flStaminaRegain = pSt->GetFloat( "stamina_regain", m_PlayerSettings.flStaminaRegain );
		m_PlayerSettings.flStaminaRegainCrouched = pSt->GetFloat( "stamina_regain_crouched", m_PlayerSettings.flStaminaRegainCrouched );
		m_PlayerSettings.flStaminaSprintTake = pSt->GetFloat( "stamina_sprint_take", m_PlayerSettings.flStaminaSprintTake );
		m_PlayerSettings.flStaminaJumpTake = pSt->GetFloat( "stamina_jump_take", m_PlayerSettings.flStaminaJumpTake );
		m_PlayerSettings.flStaminaDmgTake = pSt->GetFloat( "stamina_dmg_take", m_PlayerSettings.flStaminaDmgTake );
		m_PlayerSettings.flLandViewpunchMinVel = pSt->GetFloat( "land_viewpunch_minvel", m_PlayerSettings.flLandViewpunchMinVel );
		m_PlayerSettings.flLandViewpunchBasePitch = pSt->GetFloat( "land_viewpunch_basepitch", m_PlayerSettings.flLandViewpunchBasePitch );
		m_PlayerSettings.flLandViewpunchJumpPitch = pSt->GetFloat( "land_viewpunch_jumppitch", m_PlayerSettings.flLandViewpunchJumpPitch );
		m_PlayerSettings.flLandViewpunchLandPitch = pSt->GetFloat( "land_viewpunch_landpitch", m_PlayerSettings.flLandViewpunchLandPitch );
		m_PlayerSettings.flLandViewpunchMaxAngle = pSt->GetFloat( "land_viewpunch_maxangle", m_PlayerSettings.flLandViewpunchMaxAngle );
		m_PlayerSettings.flLandViewpunchFreeaim = pSt->GetFloat( "land_viewpunch_freeaim", m_PlayerSettings.flLandViewpunchFreeaim );
		m_PlayerSettings.flLandViewpunchViewkick = pSt->GetFloat( "land_viewpunch_viewkick", m_PlayerSettings.flLandViewpunchViewkick );
	}
	if ( KeyValues *pF = pSection->FindKey( "focus" ) )
	{
		m_PlayerSettings.focusTimeStamina.Parse( pF->FindKey( "FocusTimeStamina" ) );
		m_PlayerSettings.focusCooldownStamina.Parse( pF->FindKey( "FocusCooldownStamina" ) );
		m_PlayerSettings.focusEffectivenessStamina.Parse( pF->FindKey( "FocusEffectivenessStamina" ) );
	}
	if ( KeyValues *pSl = pSection->FindKey( "slide" ) )
	{
		m_PlayerSettings.flSlideMinSprintTime = pSl->GetFloat( "min_sprint_time", m_PlayerSettings.flSlideMinSprintTime );
		m_PlayerSettings.flSlidePostSprintGrace = pSl->GetFloat( "post_sprint_grace", m_PlayerSettings.flSlidePostSprintGrace );
		m_PlayerSettings.slideDistanceByWeight.Parse( pSl->FindKey( "DistanceByWeight" ) );
		m_PlayerSettings.slideSpeedByWeight.Parse( pSl->FindKey( "SpeedByWeight" ) );
	}
	if ( KeyValues *pL = pSection->FindKey( "lean" ) )
	{
		m_PlayerSettings.vecLeanLeftOffsetStance = ParseVector3( pL->GetString( "lean_left_offset_stance" ), m_PlayerSettings.vecLeanLeftOffsetStance );
		m_PlayerSettings.vecLeanRightOffsetStance = ParseVector3( pL->GetString( "lean_right_offset_stance" ), m_PlayerSettings.vecLeanRightOffsetStance );
		m_PlayerSettings.vecLeanLeftMovingOffsetStance = ParseVector3( pL->GetString( "lean_left_moving_offset_stance" ), m_PlayerSettings.vecLeanLeftMovingOffsetStance );
		m_PlayerSettings.vecLeanRightMovingOffsetStance = ParseVector3( pL->GetString( "lean_right_moving_offset_stance" ), m_PlayerSettings.vecLeanRightMovingOffsetStance );
		m_PlayerSettings.flLeanRollOffsetStance = pL->GetFloat( "lean_roll_offset_stance", m_PlayerSettings.flLeanRollOffsetStance );
		m_PlayerSettings.flLeanDownOffsetStance = pL->GetFloat( "lean_down_offset_stance", m_PlayerSettings.flLeanDownOffsetStance );
		m_PlayerSettings.flLeanDownOffsetStanceCrouch = pL->GetFloat( "lean_down_offset_stance_crouch", m_PlayerSettings.flLeanDownOffsetStanceCrouch );
		m_PlayerSettings.leanSpeedByWeight.Parse( pL->FindKey( "LeanSpeedByWeight" ) );
		m_PlayerSettings.leanViewModelSpeedByWeight.Parse( pL->FindKey( "LeanViewModelSpeedByWeight" ) );
	}
	if ( KeyValues *pD = pSection->FindKey( "damage" ) )
	{
		m_PlayerSettings.flDefaultPenetrationPower = pD->GetFloat( "default_penetration_power", 10.0f );
		m_PlayerSettings.flMaxPenetrationDistance = pD->GetFloat( "max_penetration_distance", 300.0f );
		ParseHitgroupTable( pD->FindKey( "DamageHitgroups" ), m_PlayerSettings.flDamageHitgroups );
		m_PlayerSettings.bulletPenetrationPower.Purge();
		if ( KeyValues *pPen = pD->FindKey( "BulletPenetrationPower" ) )
		{
			for ( KeyValues *pV = pPen->GetFirstValue(); pV; pV = pV->GetNextValue() )
			{
				m_PlayerSettings.bulletPenetrationPower.Insert( pV->GetName(), pV->GetFloat() );
			}
		}
	}
}

void CINSTheater::ParseAmmoSection( KeyValues *pSection )
{
	if ( !pSection )
		return;

	for ( KeyValues *pEntry = pSection->GetFirstTrueSubKey(); pEntry; pEntry = pEntry->GetNextTrueSubKey() )
	{
		KeyValues *pRes = ResolveImports( pSection, pEntry, 0 );
		if ( !pRes )
			continue;

		INSAmmoDef_t *pDef = new INSAmmoDef_t();
		pDef->name = pEntry->GetName();
		pDef->nCarry = pRes->GetInt( "carry", -1 ); // S:0x1800735E0
		pDef->nCarryMax = pRes->GetInt( "carry_max", pDef->nCarry );
		pDef->nMagSize = pRes->GetInt( "magsize", 1 ); // S:0x1800735E0
		pDef->flWeight = pRes->GetFloat( "weight", 0.0f );
		pDef->flSuppressionIncrement = pRes->GetFloat( "SuppressionIncrement", 0.0f ); // S:0x180072B90
		pDef->flSuppressionRadius = pRes->GetFloat( "suppression_radius", 0.0f );
		pDef->nBulletCount = MAX( pRes->GetInt( "bulletcount", 1 ), 1 ); // S:0x1800735E0
		pDef->nTracerFrequency = pRes->GetInt( "tracer_frequency", 0 );
		pDef->nTracerLowAmmo = pRes->GetInt( "tracer_lowammo", 0 );
		pDef->flBrassVelocityMin = pRes->GetFloat( "brass_velocity_min", 120.0f ); // C:0x18006B350
		pDef->flBrassVelocityMax = pRes->GetFloat( "brass_velocity_max", 280.0f );
		if ( const char *pszBrassSound = pRes->GetString( "brass_sound", NULL ) )
		{
			// C:0x180615BB0; an unknown name ends the table walk on its terminator (value 0).
			static const char *s_pszBounce[] = { "BOUNCE_GLASS", "BOUNCE_METAL", "BOUNCE_FLESH", "BOUNCE_WOOD", "BOUNCE_SHRAP", "BOUNCE_SHELL", "BOUNCE_CONCRETE", "BOUNCE_SHOTSHELL" };
			pDef->nBrassSound = 0;
			for ( int i = 0; i < ARRAYSIZE( s_pszBounce ); ++i )
			{
				if ( !Q_stricmp( pszBrassSound, s_pszBounce[i] ) )
				{
					pDef->nBrassSound = 1 << i;
					break;
				}
			}
		}
		pDef->brassModel = pRes->GetString( "brass_model", "" );
		const char *pszTracerType = pRes->GetString( "tracer_type", "" );
		pDef->nTracerType = !Q_stricmp( pszTracerType, "whiz" ) ? 1 : ( !Q_stricmp( pszTracerType, "whiz_with_line" ) ? 2 : 0 );
		const char *pszDmgType = pRes->GetString( "damageType", "" );
		if ( Q_stristr( pszDmgType, "DMG_BUCKSHOT" ) )
			pDef->nDamageType = DMG_BUCKSHOT;
		else
			pDef->nDamageType = DMG_BULLET;
		const char *pszFlags = pRes->GetString( "flags", "" );
		const char *pszFlagsClear = pRes->GetString( "flags_clear", "" );
		pDef->bUseMagazines = ( Q_stristr( pszFlags, "AMMO_USE_MAGAZINES" ) != NULL ) &&
			( Q_stristr( pszFlagsClear, "AMMO_USE_MAGAZINES" ) == NULL );
		pDef->damageCurve.Parse( pRes->FindKey( "Damage" ) );
		pDef->penetrationCurve.Parse( pRes->FindKey( "PenetrationPower" ) );
		pDef->penetrationDamageCurve.Parse( pRes->FindKey( "PenetrationDamage" ) );
		ParseHitgroupTable( pRes->FindKey( "DamageHitgroups" ), pDef->flDamageHitgroups );

		m_Ammo.Insert( pDef->name.Get(), pDef );
		pRes->deleteThis();
	}
}

void CINSTheater::ParseGearSection( KeyValues *pSection )
{
	if ( !pSection )
		return;

	for ( KeyValues *pEntry = pSection->GetFirstTrueSubKey(); pEntry; pEntry = pEntry->GetNextTrueSubKey() )
	{
		if ( pEntry->GetInt( "IsBase", 0 ) != 0 )
			continue;

		KeyValues *pRes = ResolveImports( pSection, pEntry, 0 );
		if ( !pRes )
			continue;

		INSGearDef_t *pDef = new INSGearDef_t();
		pDef->name = pEntry->GetName();
		pDef->printName = pRes->GetString( "print_name", pDef->name.Get() );
		pDef->gearSlot = pRes->GetString( "gear_slot", "" );
		pDef->model = pRes->GetString( "model", "" );
		pDef->nCost = pRes->GetInt( "gear_cost", 0 );
		pDef->nWeight = pRes->GetInt( "gear_weight", 0 );
		if ( KeyValues *pEA = pRes->FindKey( "extra_ammo" ) )
		{
			pDef->nExtraAmmoPrimary = pEA->GetInt( "primary", 0 );
			pDef->nExtraAmmoSecondary = pEA->GetInt( "secondary", 0 );
			if ( KeyValues *pEx = pEA->FindKey( "explosive" ) )
				pDef->nExtraAmmoExplosive = pEx->GetInt( "0", 0 );
		}
		ParseHitgroupTable( pRes->FindKey( "DamageHitgroups" ), pDef->flDamageHitgroups );
		pDef->viewmodelHandsOverride = pRes->GetString( "viewmodel_hands_override", "" );
		pDef->bOverrideModelsOnSpecial = pRes->GetInt( "override_models_on_special", 0 ) != 0;

		m_Gear.Insert( pDef->name.Get(), pDef );
		pRes->deleteThis();
	}
}

void CINSTheater::ParseWeaponsSection( KeyValues *pSection )
{
	if ( !pSection )
		return;

	for ( KeyValues *pEntry = pSection->GetFirstTrueSubKey(); pEntry; pEntry = pEntry->GetNextTrueSubKey() )
	{
		if ( pEntry->GetInt( "IsBase", 0 ) != 0 )
			continue;

		KeyValues *pRes = ResolveImports( pSection, pEntry, 0 );
		if ( !pRes )
			continue;

		INSWeaponDef_t *pDef = new INSWeaponDef_t();
		pDef->name = pEntry->GetName();
		pDef->printName = pRes->GetString( "print_name", pDef->name.Get() );
		pDef->weaponClass = pRes->GetString( "weapon_class", "" );
		pDef->weaponType = pRes->GetString( "weapon_type", "" );
		pDef->weaponSlot = pRes->GetString( "weapon_slot", "primary" );
		pDef->viewModel = pRes->GetString( "view_model", "" );
		pDef->worldModel = pRes->GetString( "world_model", "" );
		pDef->actTable = pRes->GetString( "act_table", "" );
		pDef->nCost = MAX( pRes->GetInt( "weapon_cost", 0 ), 0 ); // S:0x18038F530 / S:0x1803903B0
		pDef->nWeight = pRes->GetInt( "weapon_weight", 0 ); // S:0x18038F530
		pDef->flBarrelLength = pRes->GetFloat( "barrel_length", 7.0f ); // S:0x18038F530
		pDef->nRoundsPerMinute = pRes->GetInt( "rounds_per_minute", 0 ); // S:0x18038F530
		pDef->nBurstCount = pRes->GetInt( "bursts", 2 ); // S:0x1803903B0
		pDef->flBurstDelay = pRes->GetFloat( "burst_delay", 0.1f ); // S:0x1803903B0
		pDef->flTriggerDelay = pRes->GetFloat( "trigger_delay", -1.0f ); // S:0x18038F530
		pDef->bClosedBolt = ( pRes->GetInt( "closed_bolt", 1 ) != 0 ); // S:0x1803903B0
		pDef->nAbilities = INS2_ParseWeaponAbilities( pRes->GetString( "weapon_abilities", "" ) ); // S:0x1803903B0
		pDef->bFireInstantly = ( pRes->GetInt( "fire_instantly", 0 ) != 0 ); // S:0x18038F530
		pDef->flDrawSpeed = pRes->GetFloat( "draw_speed", 1.0f ); // S:0x18038F530
		pDef->flHolsterSpeed = pRes->GetFloat( "holster_speed", 1.0f ); // S:0x18038F530
		pDef->flReloadSpeed = pRes->GetFloat( "reload_speed", 1.0f ); // S:0x18038F530
		pDef->flBoltSpeed = pRes->GetFloat( "bolt_speed", 1.0f ); // S:0x18038F530
		pDef->flBipodPosition = pRes->GetFloat( "bipod_position", 28.0f ); // S:0x18038F530
		pDef->flBipodHeight = pRes->GetFloat( "bipod_height", 12.0f ); // S:0x18038F530
		pDef->flBipodYawLimit = pRes->GetFloat( "bipod_yaw_limit", 60.0f ); // S:0x18038F530
		pDef->flBipodPitchMin = pRes->GetFloat( "bipod_pitch_min", -35.0f ); // S:0x18038F530 (+0x2C8 = -35.0f)
		pDef->flBipodPitchMax = pRes->GetFloat( "bipod_pitch_max", 20.0f ); // S:0x18038F530

		if ( KeyValues *pBall = pRes->FindKey( "ballistics" ) )
		{
			pDef->vecSpread = ParseVector3( pBall->GetString( "spread" ), pDef->vecSpread );
			pDef->flSpreadFracBipod = pBall->GetFloat( "spread_frac_bipod", 1.0f ); // S:0x18038F530
			pDef->flSpreadFracJump = pBall->GetFloat( "spread_frac_jump", 1.0f ); // S:0x18038F530
			pDef->flSpreadFracLean = pBall->GetFloat( "spread_frac_lean", 1.0f ); // S:0x18038F530
			pDef->flMaxRange = pBall->GetFloat( "maxrange", 300.0f ); // S:0x18038F530
			pDef->nPellets = MAX( pBall->GetInt( "bulletcount", 1 ), 1 );
			const char *pszFM = pBall->GetString( "FireModes", "" );
			int nMask = ParseFireModesString( pszFM );
			if ( nMask == 0 )
			{
				if ( KeyValues *pFM = pBall->FindKey( "FireModes" ) )
				{
					for ( KeyValues *pM = pFM->GetFirstValue(); pM; pM = pM->GetNextValue() )
						nMask |= ParseFireModesString( pM->GetString() );
				}
			}
			pDef->nFireModes = ( nMask != 0 ) ? nMask : 1;
			pDef->bSingleReload = ( pBall->GetInt( "singleReload", 0 ) != 0 );
			pDef->bTacticalReload = ( pBall->GetInt( "tacticalreload", 0 ) != 0 );
			pDef->nLowAmmoCount = pBall->GetInt( "LowAmmoCount", -1 ); // S:0x1803903B0 (def+0x1208)
		}
		if ( KeyValues *pAmmo = pRes->FindKey( "ammo_clip" ) )
		{
			pDef->ammoType = pAmmo->GetString( "ammo_type", "" );
			pDef->nClipMax = pAmmo->GetInt( "clip_max", 0 );
			pDef->nClipDefault = pAmmo->GetInt( "clip_default", 0 );
			pDef->nClipMaxRounds = MIN( pAmmo->GetInt( "clip_max_rounds", 1 ), 256 );
			pDef->bLoseRoundsReload = ( pAmmo->GetInt( "lose_rounds_reload", 0 ) != 0 );
		}
		if ( KeyValues *pIron = pRes->FindKey( "ironsights" ) )
		{
			pDef->flIronsightInTime = pIron->GetFloat( "in_time", -1.0f );
			pDef->flIronsightOutTime = pIron->GetFloat( "out_time", -1.0f );
			pDef->gestureIronsights = pIron->GetString( "GestureIronsights", "" );
			pDef->bUseWeaponMuzzle = pIron->GetInt( "use_weapon_muzzle", 0 ) != 0;
		}
		if ( KeyValues *pAtt = pRes->FindKey( "attachments" ) )
		{
			pDef->attachmentMuzzleflash = pAtt->GetString( "attachment_muzzleflash", "" );
			pDef->attachmentShellEjection = pAtt->GetString( "attachment_shellejection", "" );
			pDef->attachmentLaserpointer = pAtt->GetString( "attachment_laserpointer", "" );
		}
		if ( KeyValues *pSnd = pRes->FindKey( "sounds" ) )
		{
			pDef->soundShotSingle = pSnd->GetString( "shot_single", "" );
			pDef->soundShotSingleLocal = pSnd->GetString( "shot_single_local", "" );
			pDef->soundShotSilent = pSnd->GetString( "shot_silent", "" );
			pDef->soundShotSilentLocal = pSnd->GetString( "shot_silent_local", "" );
			pDef->soundEmpty = pSnd->GetString( "empty", "" );
		}
		if ( KeyValues *pPart = pRes->FindKey( "particles" ) )
		{
			pDef->particleMuzzle1st = pPart->GetString( "particle_muzzleflash_1st", "" );
			pDef->particleMuzzle3rd = pPart->GetString( "particle_muzzleflash_3rd", "" );
			pDef->particleTracer = pPart->GetString( "particle_tracer", "" );
		}
		if ( KeyValues *pVMO = pRes->FindKey( "viewmodel_offsets" ) )
		{
			pDef->flViewBobVert = pVMO->GetFloat( "ViewBobVert", 0.0f );
			pDef->flViewBobLat = pVMO->GetFloat( "ViewBobLat", 0.0f );
			pDef->flViewBobCycle = pVMO->GetFloat( "ViewBobCycle", 0.0f );
			pDef->flViewBobUp = pVMO->GetFloat( "ViewBobUp", 0.0f );
			// C:0x180317AE0: each key defaults to the field's previous value.
			pDef->flViewSwayScale = pVMO->GetFloat( "ViewSwayScale", pDef->flViewSwayScale );
			pDef->flViewSwayIronSightScale = pVMO->GetFloat( "ViewSwayIronSightScale", pDef->flViewSwayIronSightScale );
			pDef->flViewMaxSway = pVMO->GetFloat( "ViewMaxSway", pDef->flViewMaxSway );
			pDef->vecVMOffsetStand = ParseVector3( pVMO->GetString( "VMOffsetStand" ), pDef->vecVMOffsetStand );
			pDef->vecVMOffsetStandMove = ParseVector3( pVMO->GetString( "VMOffsetStandMove" ), pDef->vecVMOffsetStandMove );
			pDef->vecVMOffsetCrouch = ParseVector3( pVMO->GetString( "VMOffsetCrouch" ), pDef->vecVMOffsetCrouch );
			pDef->vecVMOffsetCrouchMove = ParseVector3( pVMO->GetString( "VMOffsetCrouchMove" ), pDef->vecVMOffsetCrouchMove );
			pDef->vecVMOffsetProne = ParseVector3( pVMO->GetString( "VMOffsetProne" ), pDef->vecVMOffsetProne );
			pDef->vecVMOffsetProneMove = ParseVector3( pVMO->GetString( "VMOffsetProneMove" ), pDef->vecVMOffsetProneMove );
			pDef->vecVMOffsetLeanLeft = ParseVector3( pVMO->GetString( "VMOffsetLeanLeft" ), pDef->vecVMOffsetLeanLeft );
			pDef->vecVMOffsetLeanRight = ParseVector3( pVMO->GetString( "VMOffsetLeanRight" ), pDef->vecVMOffsetLeanRight );
			pDef->vecVMOffsetOffScreen = ParseVector3( pVMO->GetString( "VMOffsetOffScreen" ), pDef->vecVMOffsetOffScreen );
			pDef->flViewOffsetSpring = pVMO->GetFloat( "ViewOffsetSpringConstant", pDef->flViewOffsetSpring );
			pDef->flViewOffsetDamp = pVMO->GetFloat( "ViewOffsetDampConstant", pDef->flViewOffsetDamp );
			pDef->flViewOffsetViscous = pVMO->GetFloat( "ViewOffsetViscousConstant", pDef->flViewOffsetViscous );
			pDef->flViewOffsetSpringSights = pVMO->GetFloat( "ViewOffsetSpringConstantSights", pDef->flViewOffsetSpringSights );
			pDef->flViewOffsetDampSights = pVMO->GetFloat( "ViewOffsetDampConstantSights", pDef->flViewOffsetDampSights );
			pDef->flViewOffsetViscousSights = pVMO->GetFloat( "ViewOffsetViscousConstantSights", pDef->flViewOffsetViscousSights );
		}
		if ( KeyValues *pFov = pRes->FindKey( "fov" ) )
		{
			pDef->flFovPlrIronsight = pFov->GetFloat( "fov_plr_ironsight", 0.0f );
			pDef->flFovPlrFocus = pFov->GetFloat( "fov_plr_focus", 0.0f );
			pDef->flFovWpnScope = pFov->GetFloat( "fov_wpn_scope", 0.0f );
			pDef->flFovWpnDefault = pFov->GetFloat( "fov_wpn_default", 0.0f ); // S:0x18038F530
			pDef->flFovWpnIronsight = pFov->GetFloat( "fov_wpn_ironsight", 0.0f );
			pDef->flFovWpnFocus = pFov->GetFloat( "fov_wpn_focus", 0.0f );
		}
		if ( KeyValues *pRec = pRes->FindKey( "recoil" ) )
		{
			ParseFloatRange( pRec->GetString( "recoil_lateral_range" ), pDef->flRecoilLateralMin, pDef->flRecoilLateralMax );
			ParseFloatRange( pRec->GetString( "recoil_vertical_range" ), pDef->flRecoilVerticalMin, pDef->flRecoilVerticalMax );
			ParseFloatRange( pRec->GetString( "recoil_roll_range" ), pDef->flRecoilRollMin, pDef->flRecoilRollMax );
			ParseFloatRange( pRec->GetString( "recoil_aim_punch" ), pDef->flRecoilAimPunchMin, pDef->flRecoilAimPunchMax );
			pDef->flRecoilRestRate = pRec->GetFloat( "recoil_rest_rate", 3.0f );
			pDef->flRecoilRestDelay = pRec->GetFloat( "recoil_rest_delay", 0.0f );
			pDef->flRecoilRollRestRate = pRec->GetFloat( "recoil_roll_rest_rate", 200.0f );
			pDef->flRecoilPunchAdditiveFactor = pRec->GetFloat( "recoil_punch_additive_factor", 1.0f );
			pDef->flRecoilPunchAdditiveMax = pRec->GetFloat( "recoil_punch_additive_max", 0.0f );
			pDef->flRecoilIronsightFrac = pRec->GetFloat( "recoil_ironsight_frac", 1.0f );
			pDef->flRecoilFreeaimFrac = pRec->GetFloat( "recoil_freeaim_frac", 0.0f );
			pDef->flRecoilFocusFrac = pRec->GetFloat( "recoil_focus_frac", 1.0f );
			pDef->flRecoilAdditionalRestPerShot = pRec->GetFloat( "recoil_additional_rest_per_shot", 0.0f );
			pDef->nRecoilRestMaxShots = pRec->GetInt( "recoil_rest_max_shots", -1 );
			pDef->flRecoilShotResetTime = pRec->GetFloat( "recoil_shot_reset_time", 0.2f );
			pDef->flRecoilReturnFrac = pRec->GetFloat( "recoil_return_frac", 0.0f );
			pDef->flRecoilReturnDelay = pRec->GetFloat( "recoil_return_delay", 0.0f );
			pDef->flRecoilReturnSpeed = pRec->GetFloat( "recoil_return_speed", 0.0f );
			pDef->flRecoilReturnSpeedPerShot = pRec->GetFloat( "recoil_return_speed_per_shot", 0.0f );
			pDef->bRecoilReturnControllerOnly = pRec->GetInt( "recoil_return_controller_only", 0 ) != 0;
			pDef->recoilBaseFracByWeight.Parse( pRec->FindKey( "RecoilBaseFracByWeight" ) );
			pDef->recoilIronsightFracByWeight.Parse( pRec->FindKey( "RecoilIronSightFracByWeight" ) );
			pDef->recoilBipodFracByWeight.Parse( pRec->FindKey( "RecoilBipodFracByWeight" ) );
			pDef->recoilLeanFracByWeight.Parse( pRec->FindKey( "RecoilLeanFracByWeight" ) );
			pDef->recoilMoveFracByWeight.Parse( pRec->FindKey( "RecoilMoveFracByWeight" ) );
			pDef->recoilStandFracByWeight.Parse( pRec->FindKey( "RecoilStandFracByWeight" ) );
			pDef->recoilCrouchFracByWeight.Parse( pRec->FindKey( "RecoilCrouchFracByWeight" ) );
			pDef->recoilProneFracByWeight.Parse( pRec->FindKey( "RecoilProneFracByWeight" ) );
			pDef->recoilLowStaminaFracByWeight.Parse( pRec->FindKey( "RecoilLowStaminaFracByWeight" ) );
			pDef->recoilMaxFracByWeight.Parse( pRec->FindKey( "RecoilMaxFracByWeight" ) );
		}
		if ( KeyValues *pSway = pRes->FindKey( "sway" ) )
		{
			const char *pszStyle = pSway->GetString( "sway_style", "" );
			pDef->nSwayStyle = ( Q_stricmp( pszStyle, "noise" ) == 0 ) ? 1 : 0;
			pDef->flSwaySpeed = pSway->GetFloat( "sway_speed", 0.2f );
			pDef->flSwayRadiusStandFrac = pSway->GetFloat( "sway_radius_stand_frac", 1.0f );
			pDef->flSwayRadiusCrouchFrac = pSway->GetFloat( "sway_radius_crouch_frac", 1.0f );
			pDef->flSwayRadiusProneFrac = pSway->GetFloat( "sway_radius_prone_frac", 1.0f );
			pDef->flSwayRadiusIronsightFrac = pSway->GetFloat( "sway_radius_ironsight_frac", 1.0f );
			pDef->flSwayRadiusBipodFrac = pSway->GetFloat( "sway_radius_bipod_frac", 1.0f );
			pDef->flSwayRadiusLeanFrac = pSway->GetFloat( "sway_radius_lean_frac", 1.0f );
			pDef->flSwaySpeedIronsightFrac = pSway->GetFloat( "sway_speed_ironsight_frac", 0.5f );
			pDef->flSwaySpeedBipodFrac = pSway->GetFloat( "sway_speed_bipod_frac", 0.5f );
			pDef->flSwayAmountFocusFrac = pSway->GetFloat( "sway_amount_focus_frac", 0.5f );
			pDef->flSwaySpeedFocusFrac = pSway->GetFloat( "sway_speed_focus_frac", 0.5f );
			pDef->flSwayRadiusInterpSpeed = pSway->GetFloat( "sway_radius_interp_speed", 2.0f );
		}
		if ( KeyValues *pFA = pRes->FindKey( "freeaim" ) )
		{
			pDef->flFreeaimDistance = pFA->GetFloat( "freeaim_distance", 0.0f );
			pDef->flFreeaimScreenRatio = pFA->GetFloat( "freeaim_screenratio", 1.0f );
			pDef->bFreeaimAds = pFA->GetInt( "freeaim_ads", 0 ) != 0;
			pDef->flFreeaimDistanceAds = pFA->GetFloat( "freeaim_distance_ads", 0.0f );
		}
		pDef->bUseHands = pRes->GetInt( "use_hands", pDef->bUseHands ? 1 : 0 ) != 0;
		if ( KeyValues *pRest = pRes->FindKey( "player_restrictions" ) )
		{
			pDef->bAllowJumpShoot = ( pRest->GetInt( "allow_jump_shoot", 0 ) != 0 );
			pDef->bAllowReloadSprint = ( pRest->GetInt( "allow_reload_sprint", 0 ) != 0 );
			pDef->bAllowReloadJump = ( pRest->GetInt( "allow_reload_jump", 0 ) != 0 );
			pDef->bAllowReloadCrawl = ( pRest->GetInt( "allow_reload_crawl", 0 ) != 0 );
		}
		if ( KeyValues *pMelee = pRes->FindKey( "melee" ) )
		{
			pDef->nMeleeRange = pMelee->GetInt( "MeleeRange", 50 );
			pDef->nMeleeDamage = pMelee->GetInt( "MeleeDamage", 50 );
			pDef->nMeleeDamageBehindBonus = pMelee->GetInt( "MeleeDamageBehindBonus", 50 );
			const char *pszMT = pMelee->GetString( "MeleeDamageType", "DMG_SLASH" );
			pDef->nMeleeDamageType = Q_stristr( pszMT, "DMG_CLUB" ) ? DMG_CLUB : DMG_SLASH;
			pDef->flMeleeWeaponIdleTime = pMelee->GetFloat( "MeleeWeaponIdleTime", 2.0f );
			if ( KeyValues *pSwings = pMelee->FindKey( "SwingAttacks" ) )
			{
				for ( KeyValues *pS = pSwings->GetFirstTrueSubKey(); pS; pS = pS->GetNextTrueSubKey() )
				{
					INSWeaponDef_t::MeleeSwingAttack_t sw;
					sw.activityName = pS->GetString( "Activity", "ACT_INVALID" );
					sw.flStartTime = pS->GetFloat( "StartTime", 0.0f );
					sw.flEndTime = pS->GetFloat( "EndTime", 0.0f );
					sw.flDuration = pS->GetFloat( "Duration", 1.0f );
					sw.startDir = pS->GetString( "StartDirection", "E" );
					sw.endDir = pS->GetString( "EndDirection", "W" );
					sw.vecForceDir = ParseVector3( pS->GetString( "ForceDirection" ), vec3_origin );
					pDef->meleeSwings.AddToTail( sw );
				}
			}
		}
		if ( KeyValues *pExp = pRes->FindKey( "explosives" ) )
		{
			pDef->explosiveEntity = pExp->GetString( "entity", "" );
			pDef->flGrenadeThrowSpeed = pExp->GetFloat( "GrenadeThrowSpeed", 750.0f );
			pDef->flGrenadeThrowSpeedProne = pExp->GetFloat( "GrenadeThrowSpeedProne", 750.0f );
			pDef->flGrenadeRollSpeed = pExp->GetFloat( "GrenadeRollSpeed", 500.0f );
			pDef->flGrenadeRollSpeedProne = pExp->GetFloat( "GrenadeRollSpeedProne", 500.0f );
			pDef->flGrenadeRollUpSpeed = pExp->GetFloat( "GrenadeRollUpSpeed", 250.0f );
			pDef->flGrenadeRollUpSpeedProne = pExp->GetFloat( "GrenadeRollUpSpeedProne", 200.0f );
			pDef->bRemoveOnDeplete = ( pExp->GetInt( "remove_on_deplete", 1 ) != 0 );
			pDef->bReloadOnDeploy = ( pExp->GetInt( "reload_on_deploy", 0 ) != 0 );
		}
		if ( KeyValues *pVMA = pRes->FindKey( "viewmodel_attachments" ) )
		{
			for ( KeyValues *pA = pVMA->GetFirstTrueSubKey(); pA; pA = pA->GetNextTrueSubKey() )
			{
				INSWeaponDef_t::FallbackAttachment_t fa;
				fa.model = pA->GetString( "model", "" );
				fa.fallbackForSlot = pA->GetString( "fallback_for_slot", "" );
				if ( !fa.model.IsEmpty() )
					pDef->vmFallbackAttachments.AddToTail( fa );
			}
		}
		if ( KeyValues *pWMA = pRes->FindKey( "world_attachments" ) )
		{
			for ( KeyValues *pA = pWMA->GetFirstTrueSubKey(); pA; pA = pA->GetNextTrueSubKey() )
			{
				INSWeaponDef_t::FallbackAttachment_t fa;
				fa.model = pA->GetString( "model", "" );
				fa.fallbackForSlot = pA->GetString( "fallback_for_slot", "" );
				if ( !fa.model.IsEmpty() )
					pDef->wmFallbackAttachments.AddToTail( fa );
			}
		}

		m_Weapons.Insert( pDef->name.Get(), pDef );
		pRes->deleteThis();
	}
}

void CINSTheater::ParseUpgradesSection( KeyValues *pSection )
{
	if ( !pSection )
		return;

	for ( KeyValues *pEntry = pSection->GetFirstTrueSubKey(); pEntry; pEntry = pEntry->GetNextTrueSubKey() )
	{
		if ( pEntry->GetInt( "IsBase", 0 ) != 0 )
			continue;

		KeyValues *pRes = ResolveImports( pSection, pEntry, 0 );
		if ( !pRes )
			continue;

		INSWeaponUpgradeDef_t *pDef = new INSWeaponUpgradeDef_t();
		pDef->name = pEntry->GetName();
		pDef->printName = pRes->GetString( "print_name", pDef->name.Get() );
		pDef->upgradeSlot = pRes->GetString( "upgrade_slot", "" );
		pDef->nCost = pRes->GetInt( "upgrade_cost", 0 );
		pDef->nWeight = pRes->GetInt( "upgrade_weight", 0 );
		pDef->attachWeapon = pRes->GetString( "attach_weapon", "" );
		pDef->lockSlot = pRes->GetString( "lock_slot", "" );
		pDef->teamAccess = pRes->GetString( "team_access", "" );
		pDef->ammoTypeOverride = pRes->GetString( "ammo_type_override", "" );
		pDef->explosiveOverride = pRes->GetString( "explosive_override", "" );
		pDef->nMagSizeOverride = pRes->GetInt( "magsize_override", -1 );
		pDef->nMaxCarryOverride = pRes->GetInt( "maxcarry_override", -1 );
		pDef->flSpreadScale = pRes->GetFloat( "spread_frac", 1.0f );
		if ( KeyValues *pRec = pRes->FindKey( "recoil" ) )
		{
			pDef->flRecoilLateralScale = pRec->GetFloat( "recoil_lateral_frac", 1.0f );
			pDef->flRecoilVerticalScale = pRec->GetFloat( "recoil_vertical_frac", 1.0f );
			pDef->flRecoilRollScale = pRec->GetFloat( "recoil_roll_frac", 1.0f );
			pDef->flRecoilScale = pDef->flRecoilVerticalScale;
		}
		if ( KeyValues *pSw = pRes->FindKey( "sway" ) )
		{
			pDef->flSwayScale = pSw->GetFloat( "sway_radius_frac", 1.0f );
			pDef->flSwaySpeedScale = pSw->GetFloat( "sway_speed_frac", 1.0f );
		}
		const char *pszAbilities = pRes->GetString( "weapon_abilities", "" );
		pDef->nAbilities = INS2_ParseWeaponAbilities( pszAbilities ); // S:0x1803941E0
		if ( Q_stristr( pszAbilities, "silencer" ) ) pDef->bSilencer = true;
		if ( Q_stristr( pszAbilities, "bipod" ) ) pDef->bBipod = true;
		if ( Q_stristr( pszAbilities, "flashlight" ) ) pDef->bFlashlight = true;
		if ( Q_stristr( pszAbilities, "laser" ) ) pDef->bLaser = true;
		pDef->particleAttach = pRes->GetString( "particle_attach", "" );
		if ( KeyValues *pFA = pRes->FindKey( "freeaim" ) )
			pDef->flFreeaimDistanceFrac = pFA->GetFloat( "freeaim_distance_frac", pDef->flFreeaimDistanceFrac );
		// C:0x18031B8F0 0x18031CCD0..: "optics" block and its per-weapon sub-blocks.
		if ( KeyValues *pOpt = pRes->FindKey( "optics" ) )
		{
			pDef->bOpticHolographic = pOpt->GetInt( "optic_holographic", pDef->bOpticHolographic ? 1 : 0 ) != 0;
			pDef->bOpticHolographicEyePos = pOpt->GetInt( "optic_holographic_eyepos", pDef->bOpticHolographicEyePos ? 1 : 0 ) != 0;
			pDef->opticMaterial = pOpt->GetString( "optic_material", "" );
			pDef->flOpticParalaxDistance = pOpt->GetFloat( "optic_paralax_distance", pDef->flOpticParalaxDistance );
			pDef->flOpticReticleSize = pOpt->GetFloat( "optic_reticle_size", pDef->flOpticReticleSize );
			for ( KeyValues *pWpn = pOpt->GetFirstTrueSubKey(); pWpn; pWpn = pWpn->GetNextTrueSubKey() )
			{
				INSWeaponUpgradeDef_t::OpticWeaponOverride_t &ov = pDef->opticWeaponOverrides[pDef->opticWeaponOverrides.AddToTail()];
				ov.weaponName = pWpn->GetName();
				ov.flParalaxDistance = pWpn->GetFloat( "optic_paralax_distance", pDef->flOpticParalaxDistance );
				ov.flReticleSize = pWpn->GetFloat( "optic_reticle_size", pDef->flOpticReticleSize );
			}
		}

		if ( KeyValues *pOFov = pRes->FindKey( "optics_fov_override" ) )
		{
			pDef->flFovPlrIronsightOverride = pOFov->GetFloat( "fov_plr_ironsight", 0.0f );
			pDef->nFovWpnScopeOverride = pOFov->GetInt( "fov_wpn_scope", 0 );
			pDef->flFovPlrFocusOverride = pOFov->GetFloat( "fov_plr_focus", 0.0f );
			pDef->flFovWpnIronsightOverride = pOFov->GetFloat( "fov_wpn_ironsight", 0.0f );
			pDef->flFovWpnFocusOverride = pOFov->GetFloat( "fov_wpn_focus", 0.0f );
			pDef->flOpticsFovOverride = pDef->flFovPlrIronsightOverride;
			for ( KeyValues *pWpnOv = pOFov->GetFirstTrueSubKey(); pWpnOv; pWpnOv = pWpnOv->GetNextTrueSubKey() )
			{
				INSWeaponUpgradeDef_t::OpticsFovOverride_t ov;
				ov.weaponName = pWpnOv->GetName();
				ov.flFovPlrIronsight = pWpnOv->GetFloat( "fov_plr_ironsight", pDef->flFovPlrIronsightOverride );
				ov.flFovPlrFocus = pWpnOv->GetFloat( "fov_plr_focus", pDef->flFovPlrFocusOverride );
				ov.flFovWpnIronsight = pWpnOv->GetFloat( "fov_wpn_ironsight", pDef->flFovWpnIronsightOverride );
				ov.flFovWpnFocus = pWpnOv->GetFloat( "fov_wpn_focus", pDef->flFovWpnFocusOverride );
				pDef->weaponOpticsFovOverrides.AddToTail( ov );
			}
		}
		else
		{
			pDef->flOpticsFovOverride = pRes->GetFloat( "optics_fov_override", 0.0f );
			pDef->flFovPlrIronsightOverride = pRes->GetFloat( "fov_plr_ironsight_override", 0.0f );
		}

		pDef->flAdsInSpeed = pRes->GetFloat( "ads_in_speed", pDef->flAdsInSpeed );
		pDef->flAdsOutSpeed = pRes->GetFloat( "ads_out_speed", pDef->flAdsOutSpeed );
		if ( KeyValues *pAW = pRes->FindKey( "allowed_weapons" ) )
		{
			for ( KeyValues *pW = pAW->GetFirstValue(); pW; pW = pW->GetNextValue() )
			{
				pDef->allowedWeapons.AddToTail( CUtlString( pW->GetString() ) );
			}
		}
		if ( KeyValues *pEx = pRes->FindKey( "excluded_upgrades" ) )
		{
			for ( KeyValues *pE = pEx->GetFirstValue(); pE; pE = pE->GetNextValue() )
			{
				pDef->excludes.AddToTail( CUtlString( pE->GetString() ) );
			}
		}
		if ( KeyValues *pEx2 = pRes->FindKey( "excludes" ) )
		{
			for ( KeyValues *pE = pEx2->GetFirstValue(); pE; pE = pE->GetNextValue() )
			{
				pDef->excludes.AddToTail( CUtlString( pE->GetString() ) );
			}
		}
		// S:0x1803941E0 / C:0x18031B8F0: every entry is kept with its weapon filter.
		if ( KeyValues *pVM = pRes->FindKey( "viewmodel_attachments" ) )
		{
			for ( KeyValues *pAtt = pVM->GetFirstTrueSubKey(); pAtt; pAtt = pAtt->GetNextTrueSubKey() )
			{
				INSUpgradeAttachment_t &att = pDef->vmAttachments[pDef->vmAttachments.AddToTail()];
				att.model = pAtt->GetString( "model", "" );
				att.gesture = pAtt->GetString( "Gesture", "" );
				att.actSuffix = pAtt->GetString( "ActSuffix", "" );
				att.bMain = pAtt->GetInt( "Main", 0 ) != 0;
				att.flReticleScale = pAtt->GetFloat( "ReticleScale", 1.0f );
				att.animIdle = pAtt->GetString( "AnimIdle", "" );
				att.animIronSights = pAtt->GetString( "AnimIronSights", "" );
				att.nSkin = pAtt->GetInt( "skin", 0 );
				if ( KeyValues *pScales = pAtt->FindKey( "scales" ) )
				{
					for ( KeyValues *pS = pScales->GetFirstValue(); pS; pS = pS->GetNextValue() )
					{
						INSUpgradeAttachment_t::WeaponScale_t ws;
						ws.weaponName = pS->GetName();
						ws.flScale = pS->GetFloat( NULL, 0.0f );
						att.scales.AddToTail( ws );
					}
				}
				// "weapons" takes precedence; "excluded_weapons" only when "weapons" is absent.
				KeyValues *pList = pAtt->FindKey( "weapons" );
				if ( !pList )
				{
					pList = pAtt->FindKey( "excluded_weapons" );
					att.bExcludeWeapons = pList != NULL;
				}
				for ( KeyValues *pW = pList ? pList->GetFirstValue() : NULL; pW; pW = pW->GetNextValue() )
					att.weapons.AddToTail( CUtlString( pW->GetString() ) );
			}
		}
		if ( KeyValues *pWM = pRes->FindKey( "world_attachments" ) )
		{
			for ( KeyValues *pAtt = pWM->GetFirstTrueSubKey(); pAtt; pAtt = pAtt->GetNextTrueSubKey() )
			{
				const char *pszModel = pAtt->GetString( "model", "" );
				if ( !pszModel[0] )
					continue;
				INSUpgradeAttachment_t &att = pDef->wmAttachments[pDef->wmAttachments.AddToTail()];
				att.model = pszModel;
				if ( KeyValues *pList = pAtt->FindKey( "weapons" ) )
				{
					for ( KeyValues *pW = pList->GetFirstValue(); pW; pW = pW->GetNextValue() )
						att.weapons.AddToTail( CUtlString( pW->GetString() ) );
				}
			}
		}

		m_Upgrades.Insert( pDef->name.Get(), pDef );
		pRes->deleteThis();
	}
}

void CINSTheater::ParseExplosivesSection( KeyValues *pSection )
{
	if ( !pSection )
		return;

	for ( KeyValues *pEntry = pSection->GetFirstTrueSubKey(); pEntry; pEntry = pEntry->GetNextTrueSubKey() )
	{
		if ( pEntry->GetInt( "IsBase", 0 ) != 0 )
			continue;

		KeyValues *pRes = ResolveImports( pSection, pEntry, 0 );
		if ( !pRes )
			continue;

		INSExplosiveDef_t *pDef = new INSExplosiveDef_t();
		pDef->name = pEntry->GetName();
		pDef->entityClass = pRes->GetString( "entity_class", "" );
		pDef->model = pRes->GetString( "Model", "" );
		// Defaults from Explosive::Reset (S:0x180385810)
		pDef->flFuseTime = pRes->GetFloat( "FuseTime", 0.0f );
		pDef->flDetonateDamage = pRes->GetFloat( "DetonateDamage", 0.0f );
		pDef->flDetonateDamageRadius = pRes->GetFloat( "DetonateDamageRadius", 0.0f );
		pDef->flDetonatePenetrationRadius = pRes->GetFloat( "DetonatePenetrationRadius", 0.0f );
		pDef->bImpactDetonation = ( pRes->GetInt( "ImpactDetonation", 0 ) != 0 );
		pDef->bCookable = ( pRes->GetInt( "Cookable", 1 ) != 0 );
		pDef->bDetonateUnderwater = ( pRes->GetInt( "DetonateUnderwater", 1 ) != 0 );
		pDef->flRocketStartSpeed = pRes->GetFloat( "RocketStartSpeed", 200.0f );
		pDef->flRocketTopSpeed = pRes->GetFloat( "RocketTopSpeed", 3500.0f );
		pDef->flRocketAcceleration = pRes->GetFloat( "RocketAcceleration", 60.0f );
		pDef->flRocketWobble = pRes->GetFloat( "RocketWobble", 0.0f );
		pDef->flRocketWobbleFrequency = pRes->GetFloat( "RocketWobbleFrequency", 0.0f );
		pDef->flRocketGravity = pRes->GetFloat( "RocketGravity", 0.0f );
		pDef->flAreaDamageTime = pRes->GetFloat( "AreaDamageTime", 0.0f );
		pDef->flAreaDamageFrequency = pRes->GetFloat( "AreaDamageFrequency", 0.25f );
		pDef->flAreaDamageMinRadius = pRes->GetFloat( "AreaDamageMinRadius", 0.0f );
		pDef->flAreaDamageMaxRadius = pRes->GetFloat( "AreaDamageMaxRadius", 0.0f );
		pDef->flAreaDamageGrowSpeed = pRes->GetFloat( "AreaDamageGrowSpeed", 0.0f );
		pDef->flAreaDamageAmount = pRes->GetFloat( "AreaDamageAmount", 0.0f );
		pDef->flDetonateSmokeDuration = pRes->GetFloat( "DetonateSmokeDuration", 0.0f );
		pDef->flDetonateFlashDuration = pRes->GetFloat( "DetonateFlashDuration", 0.0f );
		if ( KeyValues *pP = pRes->FindKey( "Particles" ) )
		{
			pDef->detonateParticle = pP->GetString( "DetonateParticle", "" );
			pDef->trailParticle = pP->GetString( "TrailParticle", "" );
		}
		if ( KeyValues *pS = pRes->FindKey( "Sounds" ) )
		{
			pDef->detonateSound = pS->GetString( "DetonateSound", "" );
			pDef->bounceSound = pS->GetString( "BounceSound", "" );
		}
		m_Explosives.Insert( pDef->name.Get(), pDef );
		pRes->deleteThis();
	}
}

const INSAmmoDef_t *CINSTheater::FindAmmo( const char *pszName ) const
{
	int idx = m_Ammo.Find( pszName );
	return m_Ammo.IsValidIndex( idx ) ? m_Ammo[idx] : NULL;
}

const INSGearDef_t *CINSTheater::FindGear( const char *pszName ) const
{
	int idx = m_Gear.Find( pszName );
	return m_Gear.IsValidIndex( idx ) ? m_Gear[idx] : NULL;
}

const INSWeaponDef_t *CINSTheater::FindWeapon( const char *pszName ) const
{
	int idx = m_Weapons.Find( pszName );
	return m_Weapons.IsValidIndex( idx ) ? m_Weapons[idx] : NULL;
}

const INSWeaponUpgradeDef_t *CINSTheater::FindUpgrade( const char *pszName ) const
{
	int idx = m_Upgrades.Find( pszName );
	return m_Upgrades.IsValidIndex( idx ) ? m_Upgrades[idx] : NULL;
}

const INSExplosiveDef_t *CINSTheater::FindExplosive( const char *pszName ) const
{
	int idx = m_Explosives.Find( pszName );
	return m_Explosives.IsValidIndex( idx ) ? m_Explosives[idx] : NULL;
}

void CINSTheater::GetUpgradesForWeapon( const char *pszWeaponName, CUtlVector<const INSWeaponUpgradeDef_t *> &outUpgrades ) const
{
	outUpgrades.RemoveAll();
	if ( !pszWeaponName || !pszWeaponName[0] )
		return;

	for ( int i = 0; i < (int)m_Upgrades.Count(); ++i )
	{
		const INSWeaponUpgradeDef_t *pUpg = m_Upgrades[i];
		for ( int j = 0; j < pUpg->allowedWeapons.Count(); ++j )
		{
			if ( Q_stricmp( pUpg->allowedWeapons[j].Get(), pszWeaponName ) == 0 )
			{
				outUpgrades.AddToTail( pUpg );
				break;
			}
		}
	}
}

void CINSTheater::RollRandomUpgradesForWeapon( const char *pszWeaponName, CUtlVector<const INSWeaponUpgradeDef_t *> &outUpgrades ) const
{
	// Plan M5: for each of optics, barrel, underbarrel, siderail, ammo, magazine:
	// pick uniformly among "none" and the upgrades whose allowed_weapons lists the weapon,
	// whose team_access includes security, that are not IsBase, and that respect lock_slot & excludes.
	outUpgrades.RemoveAll();
	CUtlVector<const INSWeaponUpgradeDef_t *> candidates;
	GetUpgradesForWeapon( pszWeaponName, candidates );
	if ( candidates.Count() == 0 )
		return;

	static const char *s_szSlots[6] = { "optics", "barrel", "underbarrel", "siderail", "ammo", "magazine" };
	CUtlVector<CUtlString> lockedSlots;

	for ( int s = 0; s < 6; ++s )
	{
		bool bLocked = false;
		for ( int l = 0; l < lockedSlots.Count(); ++l )
		{
			if ( Q_stricmp( lockedSlots[l].Get(), s_szSlots[s] ) == 0 )
			{
				bLocked = true;
				break;
			}
		}
		if ( bLocked )
			continue;

		CUtlVector<const INSWeaponUpgradeDef_t *> slotPool;
		for ( int i = 0; i < candidates.Count(); ++i )
		{
			const INSWeaponUpgradeDef_t *pUpg = candidates[i];
			if ( pUpg->bIsBase )
				continue;
			// Deviation (user request, 2026-11-28): no underbarrel grenade launchers (upgrades
			// with an "attach_weapon", M203 / GP25) in the random attachments.
			if ( !pUpg->attachWeapon.IsEmpty() )
				continue;
			if ( Q_stricmp( pUpg->upgradeSlot.Get(), s_szSlots[s] ) != 0 )
				continue;
			if ( !TeamAccessAllowsSecurity( pUpg->teamAccess.Get() ) )
				continue;

			bool bExcluded = false;
			for ( int k = 0; k < outUpgrades.Count() && !bExcluded; ++k )
			{
				for ( int e = 0; e < pUpg->excludes.Count(); ++e )
				{
					if ( Q_stricmp( pUpg->excludes[e].Get(), outUpgrades[k]->name.Get() ) == 0 )
					{
						bExcluded = true;
						break;
					}
				}
				for ( int e = 0; e < outUpgrades[k]->excludes.Count() && !bExcluded; ++e )
				{
					if ( Q_stricmp( outUpgrades[k]->excludes[e].Get(), pUpg->name.Get() ) == 0 )
					{
						bExcluded = true;
						break;
					}
				}
			}
			if ( !bExcluded )
				slotPool.AddToTail( pUpg );
		}

		// Deviation (user request, 2026-11-28): a slot that offers a flashlight upgrade
		// ("weapon_abilities" flashlight) always gets one of those.
		CUtlVector<const INSWeaponUpgradeDef_t *> flashlightPool;
		for ( int i = 0; i < slotPool.Count(); ++i )
		{
			if ( slotPool[i]->nAbilities & ( 1u << INS_ABILITY_FLASHLIGHT ) )
				flashlightPool.AddToTail( slotPool[i] );
		}

		// Uniform choice among "none" (0) and slotPool[0..Count-1] (1..Count)
		const INSWeaponUpgradeDef_t *pChosen = NULL;
		if ( flashlightPool.Count() > 0 )
			pChosen = flashlightPool[RandomInt( 0, flashlightPool.Count() - 1 )];
		else if ( slotPool.Count() > 0 )
		{
			const int pick = RandomInt( 0, slotPool.Count() );
			if ( pick > 0 )
				pChosen = slotPool[pick - 1];
		}
		if ( pChosen )
		{
			outUpgrades.AddToTail( pChosen );
			if ( !pChosen->lockSlot.IsEmpty() )
				lockedSlots.AddToTail( pChosen->lockSlot );
		}
	}
}

void CINSTheater::ParseL4D2Balance()
{
	KeyValues *pKV = new KeyValues( "L4I2WeaponBalance" );
	if ( pKV->LoadFromFile( filesystem, "scripts/l4i2_weapon_balance.txt", "GAME" ) )
	{
		for ( KeyValues *pEntry = pKV->GetFirstValue(); pEntry; pEntry = pEntry->GetNextValue() )
		{
			const int idx = m_Weapons.Find( pEntry->GetName() );
			if ( idx == m_Weapons.InvalidIndex() )
			{
				Warning( "[L4I2] l4i2_weapon_balance.txt: unknown theater weapon '%s'\n", pEntry->GetName() );
				continue;
			}
			m_Weapons[idx]->l4d2Reference = pEntry->GetString();
		}
	}
	pKV->deleteThis();
}

void CINSTheater::ParsePlayerTemplates( KeyValues *pSection )
{
	if ( !pSection )
		return;
	// C:0x18030E940: each template's "models" block holds "viewmodel_hands" (template+512).
	// Survivors are Security soldiers, so only the first hands model per team is kept.
	for ( KeyValues *pEntry = pSection->GetFirstTrueSubKey(); pEntry; pEntry = pEntry->GetNextTrueSubKey() )
	{
		const char *pszTeam = pEntry->GetString( "team", "" );
		KeyValues *pModels = pEntry->FindKey( "models" );
		const char *pszHands = pModels ? pModels->GetString( "viewmodel_hands", "" ) : "";
		if ( !pszTeam[0] || !pszHands[0] || m_TeamViewmodelHands.Find( pszTeam ) != m_TeamViewmodelHands.InvalidIndex() )
			continue;
		m_TeamViewmodelHands.Insert( pszTeam, CUtlString( pszHands ) );
	}
}

const char *CINSTheater::GetTeamViewmodelHands( const char *pszTeam ) const
{
	const int idx = m_TeamViewmodelHands.Find( pszTeam );
	return idx != m_TeamViewmodelHands.InvalidIndex() ? m_TeamViewmodelHands[idx].Get() : NULL;
}

void CINSTheater::DumpSummary() const
{
	Msg( "=== L4I2 Theater '%s' (loaded=%d) ===\n", m_szTheaterName.Get(), m_bLoaded ? 1 : 0 );
	Msg( "PlayerSettings: run=%.1f walk=%.1f sprint=%.1f crouch_run=%.1f crouch_walk=%.1f prone=%.1f\n",
		m_PlayerSettings.flSpeedRun, m_PlayerSettings.flSpeedWalk, m_PlayerSettings.flSpeedSprint,
		m_PlayerSettings.flSpeedCrouchRun, m_PlayerSettings.flSpeedCrouchWalk, m_PlayerSettings.flSpeedProne );
	Msg( "Weapons (%d):\n", (int)m_Weapons.Count() );
	for ( int i = 0; i < (int)m_Weapons.Count(); ++i )
	{
		const INSWeaponDef_t *w = m_Weapons[i];
		Msg( "  %s (slot=%s class=%s rpm=%d clip=%d wt=%d)\n",
			w->name.Get(), w->weaponSlot.Get(), w->weaponClass.Get(), w->nRoundsPerMinute, w->nClipMaxRounds, w->nWeight );
	}
	Msg( "Upgrades: %d | Gear: %d | Ammo: %d | Explosives: %d\n",
		(int)m_Upgrades.Count(), (int)m_Gear.Count(), (int)m_Ammo.Count(), (int)m_Explosives.Count() );
}

class CINSTheaterGameSystem : public CAutoGameSystem
{
public:
	CINSTheaterGameSystem() : CAutoGameSystem( "CINSTheaterGameSystem" ) {}
	virtual void LevelInitPreEntity() OVERRIDE
	{
		INSTheater()->Load();
	}
};
static CINSTheaterGameSystem g_INSTheaterGameSystem;

#ifdef GAME_DLL
CON_COMMAND( ins_theater_dump, "Dump parsed L4I2 theater summary" )
{
	if ( !INSTheater()->IsLoaded() )
		INSTheater()->Load();
	INSTheater()->DumpSummary();
}
#else
CON_COMMAND( cl_ins_theater_dump, "Dump parsed L4I2 theater summary (client)" )
{
	if ( !INSTheater()->IsLoaded() )
		INSTheater()->Load();
	INSTheater()->DumpSummary();
}
#endif
