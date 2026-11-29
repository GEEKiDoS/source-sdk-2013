//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: CINSWeaponBallistic implementation:
//          firemodes (semi/burst/full/pump/bolt), recoil, spread,
//          BulletPenetrationPower penetration (S:0x18032E860 / S:0x18032F640 /
//          S:0x18038AC70), and magazine/single-shell reload (S:0x1803ABE50 / S:0x1803A5180).
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_weapon_ballistic.h"
#include "ins2/ins_player_shared.h"
#include "ammodef.h"
#include "l4d2/weapons/terror_weapon_parse.h"
#include "ins2/ins_input.h"
#include "tier1/fmtstr.h"

// terror_fx_shared.cpp (guarded): L4D2 bullet damage with its range falloff.
float L4I2_TerrorBulletDamage( const CTerrorWeaponInfo &info, float flDistance );
#include "decals.h"
#include "in_buttons.h"
#include "takedamageinfo.h"
#include "vphysics_interface.h"
#include "activitylist.h"

#ifdef GAME_DLL
#include "player.h"
#include "ilagcompensationmanager.h"
#else
#include "c_baseplayer.h"
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

IMPLEMENT_NETWORKCLASS_ALIASED( INSWeaponBallistic, DT_INSWeaponBallistic )

BEGIN_NETWORK_TABLE( CINSWeaponBallistic, DT_INSWeaponBallistic )
#ifdef CLIENT_DLL
	RecvPropInt( RECVINFO( m_iINSCycleState ) ),
	RecvPropInt( RECVINFO( m_iINSReloadState ) ),
	RecvPropBool( RECVINFO( m_bINSReloadInterrupt ) ),
	RecvPropTime( RECVINFO( m_flINSReloadEventTime ) ),
#else
	SendPropInt( SENDINFO( m_iINSCycleState ), 2, SPROP_UNSIGNED ),
	SendPropInt( SENDINFO( m_iINSReloadState ), 3, SPROP_UNSIGNED ),
	SendPropBool( SENDINFO( m_bINSReloadInterrupt ) ),
	SendPropTime( SENDINFO( m_flINSReloadEventTime ) ),
#endif
END_NETWORK_TABLE()

BEGIN_PREDICTION_DATA( CINSWeaponBallistic )
#ifdef CLIENT_DLL
	DEFINE_PRED_FIELD( m_iINSCycleState, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_iINSReloadState, FIELD_INTEGER, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD( m_bINSReloadInterrupt, FIELD_BOOLEAN, FTYPEDESC_INSENDTABLE ),
	DEFINE_PRED_FIELD_TOL( m_flINSReloadEventTime, FIELD_FLOAT, FTYPEDESC_INSENDTABLE, TD_MSECTOLERANCE ),
#endif
END_PREDICTION_DATA()

LINK_ENTITY_TO_CLASS( weapon_ins_ballistic, CINSWeaponBallistic );

// Viewmodel animation event that loads a shell during a single-load reload (S:0x1803A8200 ->
// vfunc +3176); v_m590 base_reload_start_empty at cycle 0.772, base_reload_insert at 0.577.
static const int INS2_AE_RELOAD_SHELL = 46;

static int INS2_BallisticAct( const char *pszName )
{
	return ActivityList_IndexForName( pszName );
}

CINSWeaponBallistic::CINSWeaponBallistic()
{
	m_iINSCycleState = 0;
	m_iINSReloadState = 0;
	m_bINSReloadInterrupt = false;
	m_flINSReloadEventTime = 0.0f;
}

extern ConVar upgrade_laser_sight_spread_factor;

float CINSWeaponBallistic::ComputeSpreadMultiplier( CBasePlayer *pOwner ) const
{
	// Ported from CINSWeaponBallistic::GetSpreadMultiplier (S:0x18039D850 -> S:0x1803A74B0):
	// Applies theater spread_frac_{bipod,jump,lean} (defaults 1.0f in S:0x18038F530)
	// and upgrade spread_frac (default 1.0f in S:0x180393230).
	float flMult = m_Instance.GetUpgradeSpreadScale();
	// Deviation (user request, 2026-11-28): the L4D2 laser sight upgrade scales the spread by
	// upgrade_laser_sight_spread_factor, as CTerrorGun does.
	if ( HasL4D2LaserSight() )
		flMult *= upgrade_laser_sight_spread_factor.GetFloat();
	if ( !pOwner || !m_Instance.pDef )
		return flMult;

	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !( pOwner->GetFlags() & FL_ONGROUND ) )
		flMult *= MAX( pDef->flSpreadFracJump, 1.0f );

	if ( CINSPlayerShared *pShared = INS2_GetPlayerShared( pOwner ) )
	{
		if ( m_bBipodDeployed )
			flMult *= pDef->flSpreadFracBipod;
		if ( pShared->GetLeanType() != LEAN_NONE )
			flMult *= pDef->flSpreadFracLean;
	}
	return flMult;
}

float CINSWeaponBallistic::GetSurfacePenetrationPower( surfacedata_t *pSurf ) const
{
	// Ported from INSTheater BulletPenetrationPower lookup (S:0x18038AC70 / S:0x18038AD60):
	const INSPlayerSettings_t &ps = INSTheater()->GetPlayerSettings();
	if ( !pSurf )
		return ps.flDefaultPenetrationPower;

	const char chMat = pSurf->game.material;
	const char *pszKey = NULL;
	switch ( chMat )
	{
		case CHAR_TEX_CONCRETE:  pszKey = "CHAR_TEX_CONCRETE"; break;
		case CHAR_TEX_METAL:     pszKey = "CHAR_TEX_METAL"; break;
		case CHAR_TEX_DIRT:      pszKey = "CHAR_TEX_DIRT"; break;
		case CHAR_TEX_VENT:      pszKey = "CHAR_TEX_VENT"; break;
		case CHAR_TEX_GRATE:     pszKey = "CHAR_TEX_GRATE"; break;
		case CHAR_TEX_TILE:      pszKey = "CHAR_TEX_TILE"; break;
		case CHAR_TEX_SLOSH:     pszKey = "CHAR_TEX_SLOSH"; break;
		case CHAR_TEX_WOOD:      pszKey = "CHAR_TEX_WOOD"; break;
		case CHAR_TEX_COMPUTER:  pszKey = "CHAR_TEX_COMPUTER"; break;
		case CHAR_TEX_GLASS:     pszKey = "CHAR_TEX_GLASS"; break;
		case CHAR_TEX_FLESH:     pszKey = "CHAR_TEX_FLESH"; break;
		case CHAR_TEX_BLOODYFLESH: pszKey = "CHAR_TEX_BLOODYFLESH"; break;
		case CHAR_TEX_CLIP:      pszKey = "CHAR_TEX_CLIP"; break;
		case CHAR_TEX_ANTLION:   pszKey = "CHAR_TEX_ANTLION"; break;
		case CHAR_TEX_ALIENFLESH: pszKey = "CHAR_TEX_ALIENFLESH"; break;
		case CHAR_TEX_FOLIAGE:   pszKey = "CHAR_TEX_FOLIAGE"; break;
		case CHAR_TEX_SAND:      pszKey = "CHAR_TEX_SAND"; break;
		case CHAR_TEX_PLASTIC:   pszKey = "CHAR_TEX_PLASTIC"; break;
		default: break;
	}
	if ( pszKey )
	{
		int idx = ps.bulletPenetrationPower.Find( pszKey );
		if ( idx != ps.bulletPenetrationPower.InvalidIndex() )
			return ps.bulletPenetrationPower[idx];
	}
	return ps.flDefaultPenetrationPower;
}

void CINSWeaponBallistic::FireINSBullets( CBasePlayer *pOwner, const Vector &vecSrc, const QAngle &angShoot, int nRoundsLoaded )
{
	// Ported from C_INSPlayer::FireBullets (C:0x1802D2A20) +
	// BulletPenetration_FireBullet (C:0x1802D2E00) + server TraceLoop (S:0x18032E860 / S:0x18032F640).
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	const INSAmmoDef_t *pAmmo = m_Instance.GetEffectiveAmmoDef();
	if ( !pDef || !pOwner )
		return;

	// Deviation (user balance, 2026-11-28): with an L4D2 reference weapon
	// (scripts/l4i2_weapon_balance.txt) the pellet count, per-pellet damage with its range
	// falloff (TerrorBulletDamage), damage type and ammo type are the L4D2 weapon's, and the
	// victim applies its own hitgroup scaling (no INS2 hitgroup multiplier). INS2 penetration,
	// spread and max range stay.
	const CTerrorWeaponInfo *pRef = m_Instance.GetL4D2Reference();
	const int nRefAmmo = pRef ? pRef->iAmmoType : -1;
	const int nPellets = pRef ? MAX( pRef->m_iBullets, 1 ) : MAX( pDef->nPellets, pAmmo ? pAmmo->nBulletCount : 1 );
	// Theater ballistics.maxrange is already in Source units (S:0x18032E860; e.g. 10000 for M4A1).
	const float flMaxDist = pDef->flMaxRange;
	const int nDamageType = ( pRef && nRefAmmo > 0 ) ? GetAmmoDef()->DamageType( nRefAmmo ) : ( pAmmo ? pAmmo->nDamageType : DMG_BULLET );
	const float flSpreadMult = ComputeSpreadMultiplier( pOwner );
	const Vector vecSpread = pDef->vecSpread * flSpreadMult;
	const float flSpreadAspect = ( vecSpread.y != 0.0f && vecSpread.x != 0.0f ) ? ( vecSpread.x / vecSpread.y ) : 1.0f;

	// C:0x1802D2A20: the ammo's tracer type when (tracer_frequency > 0 and rounds % frequency
	// == 0) or (tracer_lowammo > 0 and rounds <= tracer_lowammo), rounds = clip + chambered
	// taken before the shot consumes its round (S:0x18039D160 passes weapon+1476 + byte +18817
	// before vfunc +3720). Otherwise the def's AlwaysWhiz (def+0x1280, reset 1) gives a
	// whiz-only tracer (INSTracerSound); its near-miss sound (C:0x180269C80) is not ported, so
	// only line tracers (type 2, INSTracer) are dispatched.
	bool bTracer = false;
	if ( pAmmo )
	{
		const int nRounds = nRoundsLoaded;
		if ( ( pAmmo->nTracerFrequency > 0 && nRounds % pAmmo->nTracerFrequency == 0 ) ||
			( pAmmo->nTracerLowAmmo > 0 && nRounds <= pAmmo->nTracerLowAmmo ) )
		{
			bTracer = ( pAmmo->nTracerType == 2 );
		}
	}

#ifdef GAME_DLL
	ClearMultiDamage();
#endif

	for ( int iPellet = 0; iPellet < nPellets; ++iPellet )
	{
		// C:0x1802D2E00 polar angular spread (vecSpread is in degrees) from the shared random
		// streams "CINSPlayer::FireBullet Spread"/"SpreadDir" (sub_180211670), seeded per pellet
		// [INFERENCE: INS2 adds a caller-supplied base (a4) to the pellet index; base not resolved].
		QAngle angPellet = angShoot;
		if ( vecSpread.y != 0.0f )
		{
			const float flRadius = SharedRandomFloat( "CINSPlayer::FireBullet Spread", -vecSpread.y, vecSpread.y, iPellet );
			const float flDirRad = SharedRandomFloat( "CINSPlayer::FireBullet SpreadDir", 0.0f, 180.0f, iPellet ) * 2.0f * ( M_PI_F / 180.0f );
			angPellet.x += sinf( flDirRad ) * flRadius * flSpreadAspect;
			angPellet.y += cosf( flDirRad ) * flRadius;
		}
		Vector vecDir;
		AngleVectors( angPellet, &vecDir );

		float flPenUsed = 0.0f;
		float flDistTraveled = 0.0f;
		Vector vecCurStart = vecSrc;
		Vector vecTracerEnd = vecSrc + vecDir * flMaxDist;
		const float flMaxPenDist = INSTheater()->GetPlayerSettings().flMaxPenetrationDistance;

		// Up to 12 penetration steps (S:0x18032E860: for (i = 12; i >= 0; --i))
		for ( int iPen = 0; iPen < 12 && flDistTraveled < flMaxDist; ++iPen )
		{
			trace_t tr;
			Vector vecEnd = vecCurStart + vecDir * ( flMaxDist - flDistTraveled );
			UTIL_TraceLine( vecCurStart, vecEnd, MASK_SHOT, pOwner, COLLISION_GROUP_NONE, &tr );
			if ( iPen == 0 )
				vecTracerEnd = tr.endpos; // C:0x1802D43B0: the first hit (or the full trace end)
			if ( tr.fraction >= 1.0f )
				break;

			flDistTraveled += ( tr.endpos - vecCurStart ).Length();

			// S:0x18032F640: damage = Damage(dist) * PenetrationDamage(flPenUsed, default 1.0f)
			float flDamage = pRef ? L4I2_TerrorBulletDamage( *pRef, flDistTraveled )
				: ( pAmmo ? pAmmo->damageCurve.Evaluate( flDistTraveled, 0.0f ) : 0.0f );
			if ( pAmmo )
				flDamage *= pAmmo->penetrationDamageCurve.Evaluate( flPenUsed, 1.0f );

			if ( !pRef && tr.hitgroup >= 0 && tr.hitgroup < 8 )
			{
				float flHgMult = pAmmo ? pAmmo->flDamageHitgroups[tr.hitgroup]
					: INSTheater()->GetPlayerSettings().flDamageHitgroups[tr.hitgroup];
				flDamage *= flHgMult;
			}

#ifdef GAME_DLL
			if ( tr.m_pEnt && flDamage > 0.0f )
			{
				// L4D2 bullets (terror_fx_shared.cpp) use the shooter as inflictor and set the
				// weapon and ammo type.
				CTakeDamageInfo dmgInfo( pRef ? static_cast< CBaseEntity * >( pOwner ) : this, pOwner, flDamage, nDamageType );
				if ( pRef )
				{
					dmgInfo.SetWeapon( this );
					dmgInfo.SetAmmoType( nRefAmmo );
				}
				CalculateBulletDamageForce( &dmgInfo, pRef ? nRefAmmo : 0, vecDir, tr.endpos );
				tr.m_pEnt->DispatchTraceAttack( dmgInfo, vecDir, &tr );
			}
#endif
			if ( iPen == 0 )
				UTIL_ImpactTrace( &tr, nDamageType );

			// S:0x18032F640: remaining PenetrationPower = PenetrationPower(dist) - flPenUsed
			const float flPenPower = ( pAmmo ? pAmmo->penetrationCurve.Evaluate( flDistTraveled, 0.0f ) : 0.0f ) - flPenUsed;
			if ( flPenPower <= 0.0f || !physprops )
				break;

			surfacedata_t *pSurf = physprops->GetSurfaceData( tr.surface.surfaceProps );
			float flMatPower = GetSurfacePenetrationPower( pSurf );
			if ( flMatPower <= 0.0f )
				break;

			// S:0x180330890: step 12.0u through solid geometry up to max_penetration_distance
			const float flStep = 12.0f;
			bool bExited = false;
			Vector vecExit = tr.endpos;
			for ( float flDepth = flStep; flDepth <= flMaxPenDist; flDepth += flStep )
			{
				Vector vecTest = tr.endpos + vecDir * flDepth;
				if ( !( UTIL_PointContents( vecTest ) & MASK_PLAYERSOLID_BRUSHONLY ) )
				{
					// Back-trace to exact exit surface (S:0x18032F640)
					trace_t trExit;
					UTIL_TraceLine( vecTest, tr.endpos, MASK_SHOT, NULL, COLLISION_GROUP_NONE, &trExit );
					if ( !trExit.startsolid )
					{
						vecExit = trExit.endpos;
						const float flThickness = ( vecExit - tr.endpos ).Length();
						const float flRequiredPen = flThickness * flMatPower;
						if ( flPenPower >= flRequiredPen )
						{
							flPenUsed += flRequiredPen;
							flDistTraveled += flThickness;
							bExited = true;
						}
					}
					break;
				}
			}
			if ( !bExited )
				break;

			vecCurStart = vecExit;
		}
		// C:0x1802D1E90: tracer from the bullet origin to the first hit (C_INSPlayer MakeTracer
		// C:0x1802E6DC0 -> weapon C:0x180390330 -> C:0x1803903B0).
		if ( bTracer )
			DispatchINSTracer( pOwner, vecSrc, vecTracerEnd );
	}

#ifdef GAME_DLL
	ApplyMultiDamage();
#endif
}

bool CINSWeaponBallistic::IsBoltOrPumpMode() const
{
	return m_Instance.nFireMode == INS_FIREMODE_BOLT || m_Instance.nFireMode == INS_FIREMODE_PUMP;
}

bool CINSWeaponBallistic::IsLastRound() const
{
	// S:0x1803A98E0: closed bolt with a chambered round -> clip == 0, else clip == 1.
	const INSMagazineState_t &mag = m_Instance.magState;
	if ( IsClosedBolt() && mag.bChambered )
		return mag.nCurrentMagRounds == 0;
	return mag.nCurrentMagRounds == 1;
}

bool CINSWeaponBallistic::CanReloadINS() const
{
	// S:0x18039CA00: a burst in progress blocks reloading; the S:0x1803A2410 sprint / jump /
	// crawl restrictions are unresolved and not applied.
	return m_iBurstShotsRemaining <= 0;
}

void CINSWeaponBallistic::ChamberRound()
{
	// S:0x18039CA20
	INSMagazineState_t &mag = m_Instance.magState;
	if ( IsClosedBolt() && !mag.bChambered && mag.nCurrentMagRounds > 0 )
	{
		mag.nCurrentMagRounds -= 1;
		mag.bChambered = true;
	}
	m_iINSCycleState = 0;
}

void CINSWeaponBallistic::ConsumeShotRound()
{
	// S:0x18039CE30: bolt / pump owe a cycle; a closed bolt fires its chambered round (also the
	// last round of an empty clip). Otherwise the round comes from the clip (S:0x1803A37D0).
	INSMagazineState_t &mag = m_Instance.magState;
	if ( IsBoltOrPumpMode() )
	{
		m_iINSCycleState = 1;
		if ( IsClosedBolt() )
		{
			mag.bChambered = false;
			return;
		}
	}
	if ( mag.nCurrentMagRounds <= 0 && IsClosedBolt() )
		mag.bChambered = false;
	else
		mag.nCurrentMagRounds -= 1;
}

int CINSWeaponBallistic::GetINSFireActivity()
{
	const bool bIron = m_bIronsighted;
	const bool bBipod = m_bBipodDeployed;
	if ( IsBoltOrPumpMode() )
	{
		// S:0x18039D6A0 (bolt / pump): the START half of the shot; the cycle plays the END half.
		if ( bIron )
		{
			const int iStartDeployed = INS2_BallisticAct( "ACT_VM_ISHOOT_START_DEPLOYED" );
			if ( bBipod && HasViewModelActivity( iStartDeployed ) )
				return iStartDeployed;
			const int iLast = INS2_BallisticAct( "ACT_VM_ISHOOT_LAST" );
			if ( IsLastRound() && HasViewModelActivity( iLast ) )
				return iLast;
			const int iStart = INS2_BallisticAct( "ACT_VM_ISHOOT_START" );
			if ( HasViewModelActivity( iStart ) )
				return iStart;
		}
		const int iHipDeployed = INS2_BallisticAct( "ACT_VM_PRIMARYATTACK_START_DEPLOYED" );
		if ( bBipod && HasViewModelActivity( iHipDeployed ) )
			return iHipDeployed;
		if ( !IsLastRound() )
			return INS2_BallisticAct( "ACT_VM_PRIMARYATTACK_START" );
	}

	// S:0x1803A6B40: the last round (or an empty weapon) plays S:0x1803A7330 (ironsighted
	// ACT_VM_ISHOOT_LAST, none on the bipod, else ACT_VM_SHOOTLAST) when the viewmodel has it.
	if ( IsLastRound() || IsINSEmpty() )
	{
		int iLast = -1;
		if ( bIron && HasViewModelActivity( INS2_BallisticAct( "ACT_VM_ISHOOT_LAST" ) ) )
			iLast = INS2_BallisticAct( "ACT_VM_ISHOOT_LAST" );
		else if ( !bBipod )
			iLast = INS2_BallisticAct( "ACT_VM_SHOOTLAST" );
		if ( HasViewModelActivity( iLast ) )
			return iLast;
	}
	if ( bIron )
	{
		const int iIronDeployed = INS2_BallisticAct( "ACT_VM_ISHOOT_DEPLOYED" );
		if ( bBipod && HasViewModelActivity( iIronDeployed ) )
			return iIronDeployed;
		const int iIron = INS2_BallisticAct( "ACT_VM_ISHOOT" );
		if ( HasViewModelActivity( iIron ) )
			return iIron;
	}
	return bBipod ? INS2_BallisticAct( "ACT_VM_PRIMARYATTACK_DEPLOYED" ) : ACT_VM_PRIMARYATTACK;
}

int CINSWeaponBallistic::GetCycleActivity()
{
	// S:0x18039D520
	if ( m_bIronsighted )
	{
		const int iEndDeployed = INS2_BallisticAct( "ACT_VM_ISHOOT_END_DEPLOYED" );
		if ( m_bBipodDeployed && HasViewModelActivity( iEndDeployed ) )
			return iEndDeployed;
		const int iEnd = INS2_BallisticAct( "ACT_VM_ISHOOT_END" );
		if ( HasViewModelActivity( iEnd ) )
			return iEnd;
	}
	const int iHipEndDeployed = INS2_BallisticAct( "ACT_VM_PRIMARYATTACK_END_DEPLOYED" );
	if ( m_bBipodDeployed && HasViewModelActivity( iHipEndDeployed ) )
		return iHipEndDeployed;
	return INS2_BallisticAct( "ACT_VM_PRIMARYATTACK_END" );
}

int CINSWeaponBallistic::GetReloadStartActivity()
{
	// S:0x1803A6E70
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	const bool bBipod = m_bBipodDeployed;
	int iAct = -1;
	if ( IsSingleLoad() )
	{
		// S:0x1803A72B0
		const int iStartEmpty = INS2_BallisticAct( "ACT_VM_RELOAD_START_EMPTY" );
		const int iStart = ( IsINSEmpty() && HasViewModelActivity( iStartEmpty ) ) ? iStartEmpty : INS2_BallisticAct( "ACT_VM_RELOAD_START" );
		if ( HasViewModelActivity( iStart ) )
			iAct = iStart;
	}
	if ( iAct < 0 && IsINSEmpty() )
	{
		// S:0x1803A6FD0
		const int iEmpty = INS2_BallisticAct( bBipod ? "ACT_VM_RELOADEMPTY_DEPLOYED" : "ACT_VM_RELOADEMPTY" );
		if ( HasViewModelActivity( iEmpty ) )
			iAct = iEmpty;
	}
	if ( iAct < 0 && pDef && pDef->nLowAmmoCount >= m_Instance.magState.nCurrentMagRounds )
	{
		// S:0x1803A7110
		const int iNear = INS2_BallisticAct( bBipod ? "ACT_VM_RELOADNEAR_DEPLOYED" : "ACT_VM_RELOADNEAREMPTY" );
		if ( HasViewModelActivity( iNear ) )
			iAct = iNear;
	}
	if ( iAct < 0 )
		iAct = bBipod ? INS2_BallisticAct( "ACT_VM_RELOAD_DEPLOYED" ) : ACT_VM_RELOAD;

	// S:0x1803ABE50: translated (S:0x1803AECB0), then each magazine-slot (slot 2) upgrade
	// entry's ActSuffix whose suffixed activity exists replaces it (the last match wins).
	iAct = TranslateINSViewModelActivity( iAct );
	const INSWeaponUpgradeDef_t *pMag = GetUpgradeInSlot( "magazine" );
	const char *pszBase = ActivityList_NameForIndex( iAct );
	if ( pMag && pszBase && pDef )
	{
		CUtlString strBase( pszBase );
		for ( int i = 0; i < pMag->vmAttachments.Count(); ++i )
		{
			const INSUpgradeAttachment_t &att = pMag->vmAttachments[i];
			if ( att.actSuffix.IsEmpty() || !att.AppliesToWeapon( pDef->name.Get() ) )
				continue;
			const int iSuffixed = INS2_BallisticAct( CFmtStr( "%s%s", strBase.Get(), att.actSuffix.Get() ) );
			if ( HasViewModelActivity( iSuffixed ) )
				iAct = iSuffixed;
		}
	}
	return iAct;
}

int CINSWeaponBallistic::GetReloadInsertActivity()
{
	// S:0x1803A6F80
	return INS2_BallisticAct( m_bBipodDeployed ? "ACT_VM_RELOAD_INSERT_DEPLOYED" : "ACT_VM_RELOAD_INSERT" );
}

int CINSWeaponBallistic::GetReloadEndActivity()
{
	// S:0x1803A7020 (clip weapons): bipod ACT_VM_RELOAD_END_DEPLOYED, an unchambered closed bolt
	// ACT_VM_RELOAD_END_EMPTY, else ACT_VM_RELOAD_END, each when the viewmodel has it; else the
	// idle activity (vfunc +3456).
	const int iEndDeployed = INS2_BallisticAct( "ACT_VM_RELOAD_END_DEPLOYED" );
	if ( m_bBipodDeployed && HasViewModelActivity( iEndDeployed ) )
		return iEndDeployed;
	const int iEndEmpty = INS2_BallisticAct( "ACT_VM_RELOAD_END_EMPTY" );
	if ( IsClosedBolt() && !m_Instance.magState.bChambered && HasViewModelActivity( iEndEmpty ) )
		return iEndEmpty;
	const int iEnd = INS2_BallisticAct( "ACT_VM_RELOAD_END" );
	if ( HasViewModelActivity( iEnd ) )
		return iEnd;
	return GetINSIdleActivity();
}

float CINSWeaponBallistic::PlayINSActivity( int iActivity, float flRate )
{
	m_flINSNextAnimRate = ( flRate > 0.01f ) ? flRate : 1.0f;
	if ( iActivity < 0 || !SendWeaponAnim( iActivity ) )
	{
		m_flINSNextAnimRate = 1.0f;
		return 0.0f;
	}
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	CBaseViewModel *pVM = pOwner ? pOwner->GetViewModel( m_nViewModelIndex ) : NULL;
	const float flDur = pVM ? pVM->SequenceDuration() / ( flRate > 0.01f ? flRate : 1.0f ) : 0.0f;
	m_flNextPrimaryAttack = gpGlobals->curtime + flDur;
	m_flNextSecondaryAttack = gpGlobals->curtime + flDur;
	return flDur;
}

void CINSWeaponBallistic::ScheduleReloadInsertEvent()
{
	const float flCycle = GetViewModelEventCycle( INS2_AE_RELOAD_SHELL );
	m_flINSReloadEventTime = ( flCycle >= 0.0f )
		? MAX( gpGlobals->curtime + flCycle * ( m_flReloadCompleteTime - gpGlobals->curtime ), gpGlobals->curtime + 0.001f )
		: 0.0f;
}

void CINSWeaponBallistic::FireSingleRound()
{
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner || !m_Instance.pDef )
		return;

	// S:0x1803AA310: an empty weapon (S:0x1803A9690) dry-fires instead of attacking.
	if ( IsINSEmpty() )
	{
		WeaponSound( EMPTY );
		SendWeaponAnim( ActivityList_IndexForName( "ACT_VM_DRYFIRE" ) );
		m_flNextPrimaryAttack = gpGlobals->curtime + 0.2f; // S:0x1803AA310 (curtime + 0.2f)
		m_iBurstShotsRemaining = 0;
		return;
	}

	// S:0x18039D160: rounds loaded (clip + chambered) before this shot, its fire activity
	// (chosen before the round is consumed), then vfunc +3720 consumes the round.
	const int nRoundsLoaded = m_Instance.magState.nCurrentMagRounds + ( m_Instance.magState.bChambered ? 1 : 0 );
	const int iFireAct = GetINSFireActivity();

	Vector vecSrc;
	QAngle angShoot;
	GetINSShootPosition( pOwner, vecSrc, angShoot );

	FireINSBullets( pOwner, vecSrc, angShoot, nRoundsLoaded );

	// C:0x1803954A0: recoil, owner punch and the shots-fired counter (reset by the decay).
	CalculateRecoil();

	WeaponSound( m_Instance.HasSilencer() ? SPECIAL1 : SINGLE );
	SendWeaponAnim( iFireAct );
	pOwner->DoMuzzleFlash();
	DoOwnerAnimEvent( PLAYERANIMEVENT_ATTACK_PRIMARY );
	ConsumeShotRound();
	SyncNetStateFromInstance();

	// S:0x18039D160: next primary attack = curtime + fire_cycle; idle after the next allowed
	// shot + 1.0 (S:0x18039D4BC..4C6, dword_18058EB28 = 1.0f).
	const float flCycle = m_Instance.GetCycleTime();
	m_flNextPrimaryAttack = gpGlobals->curtime + flCycle;
	m_flTimeWeaponIdle = m_flNextPrimaryAttack + 1.0f;
}

void CINSWeaponBallistic::PrimaryAttack()
{
	EnsureTheaterInitialized();
	if ( !m_Instance.pDef )
		return;

	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner )
		return;

	// Player restriction: jump shooting (S:0x18038f530)
	if ( !m_Instance.pDef->bAllowJumpShoot && !( pOwner->GetFlags() & FL_ONGROUND ) )
		return;

	// S:0x18039C920 (vfunc +3272): a bolt / pump weapon does not fire while a cycle is owed or
	// running.
	if ( IsBoltOrPumpMode() && m_iINSCycleState != 0 && !IsINSEmpty() )
		return;

	// C:0x180390670: while the trigger latch is set only fire modes 2..4 (full auto / rapid /
	// slow, C:0x180390080) fire again; a shot sets the latch (C:0x18039C650).
	const int nMode = m_Instance.nFireMode;
	if ( m_bINSTriggerLatched && !( nMode == INS_FIREMODE_FULLAUTO || nMode == INS_FIREMODE_RAPID || nMode == INS_FIREMODE_SLOW ) )
		return;
	if ( nMode == INS_FIREMODE_BURST )
	{
		// S:0x18039E1A0: fire 1st round, set bursts remaining = bursts, next shot at curtime + fire_cycle
		FireSingleRound();
		m_iBurstShotsRemaining = m_Instance.pDef->nBurstCount;
		m_flNextBurstShotTime = gpGlobals->curtime + m_Instance.GetCycleTime();
		m_flNextPrimaryAttack = m_flNextBurstShotTime;
	}
	else
	{
		FireSingleRound();
	}
	m_bINSTriggerLatched = true;
}

void CINSWeaponBallistic::StartCycle()
{
	// S:0x18039C760: the cycle activity at bolt_speed (def+0xC60 x upgrade+0x3E4, both 1.0 in
	// the stock theaters), next attack and idle = curtime + duration / rate, state 2. The owner
	// gesture (anim event 35) is not ported.
	const float flDur = PlayINSActivity( GetCycleActivity(), m_Instance.pDef ? m_Instance.pDef->flBoltSpeed : 1.0f );
	m_flTimeWeaponIdle = gpGlobals->curtime + flDur;
	m_iINSCycleState = 2;
}

void CINSWeaponBallistic::FinishCycle()
{
	// S:0x18039CF60: the cycle ends; a closed bolt chambers the next clip round.
	m_iINSCycleState = 0;
	if ( IsClosedBolt() )
	{
		m_Instance.magState.bChambered = true;
		m_Instance.magState.nCurrentMagRounds -= 1;
	}
	SyncNetStateFromInstance();
}

void CINSWeaponBallistic::ItemPostFrame()
{
	// Continue active burst sequence (S:0x18039DCF0):
	// each burst shot schedules curtime + fire_cycle, final shot schedules curtime + burst_delay.
	if ( m_iBurstShotsRemaining > 0 && gpGlobals->curtime >= m_flNextBurstShotTime )
	{
		if ( !IsINSEmpty() )
		{
			FireSingleRound();
			m_iBurstShotsRemaining -= 1;
			const float flDelay = ( m_iBurstShotsRemaining > 0 )
				? m_Instance.GetCycleTime()
				: m_Instance.pDef->flBurstDelay;
			m_flNextBurstShotTime = gpGlobals->curtime + flDelay;
			m_flNextPrimaryAttack = m_flNextBurstShotTime;
		}
		else
		{
			m_iBurstShotsRemaining = 0;
		}
	}

	BaseClass::ItemPostFrame();

	// S:0x18039DCF0 tail (bolt / pump, next attack reached): an owed cycle starts once attack is
	// released with rounds in the clip and the weapon raised (S:0x1803A2120: weapon state < 3;
	// its other conditions are unresolved); a running cycle completes.
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( pOwner && m_Instance.pDef && IsBoltOrPumpMode() && m_flNextPrimaryAttack <= gpGlobals->curtime )
	{
		if ( m_iINSCycleState == 1 && m_Instance.magState.nCurrentMagRounds > 0 && m_iINSWeaponState < 3 &&
			!( pOwner->m_nButtons & IN_ATTACK ) )
		{
			StartCycle();
		}
		else if ( m_iINSCycleState == 2 )
		{
			FinishCycle();
		}
	}
}

bool CINSWeaponBallistic::Reload()
{
	// S:0x1803ABE50
	EnsureTheaterInitialized();
	if ( !m_Instance.pDef || m_bINSReloading || !CanReloadINS() )
		return false;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );
	if ( !pOwner )
		return false;

	const INSWeaponDef_t *pDef = m_Instance.pDef;
	const INSMagazineState_t &mag = m_Instance.magState;
	if ( mag.nCurrentMagRounds >= m_Instance.GetEffectiveMagCapacity() )
		return false;
	if ( pDef->bSingleReload ? ( mag.GetTotalReserveRounds() <= 0 ) : ( mag.GetReserveMagCount() <= 0 ) )
		return false;
	// A loaded weapon does not start reloading while attack or +special1 is held
	// (owner buttons & 0x20001).
	if ( ( mag.nCurrentMagRounds > 0 || mag.bChambered ) &&
		( ( pOwner->m_nButtons & IN_ATTACK ) || ( INS2_GetPlayerINSButtons( pOwner ) & IN_INS_SPECIAL1 ) ) )
		return false;

	SetIronsights( false );
	DoOwnerAnimEvent( PLAYERANIMEVENT_RELOAD );
	m_iBurstShotsRemaining = 0;

	// Start activity at reload_speed (S:0x1803A7160: def+0xC5C x upgrade+0x3E0, the upgrade
	// factors are 1.0 in the stock theaters); the stage ends with its duration.
	const float flDur = PlayINSActivity( GetReloadStartActivity(), GetINSReloadSpeed() );
	m_flReloadCompleteTime = gpGlobals->curtime + flDur;
	m_bINSReloading = true;
	m_iINSReloadState = 1;
	m_bINSReloadInterrupt = false;
	ScheduleReloadInsertEvent();
	return true;
}

void CINSWeaponBallistic::ReloadInsertEvent()
{
	// S:0x1803A8330
	if ( !IsSingleLoad() )
	{
		FinishReload();
		return;
	}
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	INSMagazineState_t &mag = m_Instance.magState;
	if ( m_iINSReloadState == 1 )
	{
		if ( pDef->bLoseRoundsReload )
		{
			// lose_rounds_reload (model10): the cylinder is emptied, live rounds included.
			mag.nCurrentMagRounds = 0;
#ifdef CLIENT_DLL
			m_iVMShells = 0; // C:0x18039A780: the dumped shells leave the viewmodel
#endif
		}
		if ( pDef->bTacticalReload )
		{
			// "tacticalreload": the empty start loads a shell straight into the chamber.
			if ( mag.nCurrentMagRounds <= 0 )
			{
				mag.nCurrentMagRounds = 1;
				ChamberRound();
				mag.TakeReserveRound();
			}
			m_iINSReloadState = 2;
		}
	}
	else if ( m_iINSReloadState == 3 )
	{
		mag.nCurrentMagRounds += 1;
		mag.TakeReserveRound();
		m_iINSReloadState = 4;
	}
	SyncNetStateFromInstance();
}

void CINSWeaponBallistic::ReloadNextStage()
{
	// S:0x1803AC370: next insert activity; a shell not yet loaded by the stage's event is
	// loaded now; the reload ends without reserve or with a full clip.
	if ( !CanReloadINS() )
	{
		AbortINSReload();
		return;
	}
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	INSMagazineState_t &mag = m_Instance.magState;
	const float flDur = PlayINSActivity( GetReloadInsertActivity(), GetINSReloadSpeed() );
	m_flReloadCompleteTime = gpGlobals->curtime + flDur;
	if ( m_iINSReloadState == 1 )
	{
		if ( pDef->bLoseRoundsReload )
		{
			mag.nCurrentMagRounds = 0;
#ifdef CLIENT_DLL
			m_iVMShells = 0; // C:0x18039DBD0
#endif
		}
		if ( mag.nCurrentMagRounds <= 0 && pDef->bTacticalReload )
		{
			mag.nCurrentMagRounds = 1;
			ChamberRound();
			mag.TakeReserveRound();
		}
	}
	else if ( m_iINSReloadState == 3 )
	{
		mag.nCurrentMagRounds += 1;
		mag.TakeReserveRound();
	}
	m_iINSReloadState = 3;
	SyncNetStateFromInstance();

	if ( mag.GetTotalReserveRounds() <= 0 || mag.nCurrentMagRounds >= m_Instance.GetEffectiveMagCapacity() )
	{
		FinishReload();
		return;
	}
	ScheduleReloadInsertEvent();
}

void CINSWeaponBallistic::AbortINSReload()
{
	// S:0x1803A0F50: a single-load reload finishes (end activity); a magazine reload stops with
	// the next attacks at curtime. The owner gesture (anim event 27) is not ported.
	if ( !m_bINSReloading )
		return;
	if ( IsSingleLoad() )
	{
		FinishReload();
		return;
	}
	m_flNextPrimaryAttack = gpGlobals->curtime;
	m_flNextSecondaryAttack = gpGlobals->curtime;
	m_iINSReloadState = 0;
	m_bINSReloadInterrupt = false;
	m_flINSReloadEventTime = 0.0f;
	BaseClass::FinishReload();
}

void CINSWeaponBallistic::CheckINSReload()
{
	if ( !m_bINSReloading || !m_Instance.pDef )
		return;
	CBasePlayer *pOwner = ToBasePlayer( GetOwner() );

	// S:0x1803A2780: a single-load reload is interrupted when reloading is no longer allowed or
	// on a press of attack / +special1 / +special2 / +toggle_zoom (owner pressed & 0x8060001).
	if ( !m_bINSReloadInterrupt && IsSingleLoad() )
	{
		const bool bPressed = pOwner && ( ( pOwner->m_afButtonPressed & IN_ATTACK ) ||
			( INS2_GetPlayerINSButtonsPressed( pOwner ) & ( IN_INS_SPECIAL1 | IN_INS_SPECIAL2 | IN_INS_TOGGLE_ZOOM ) ) );
		if ( !CanReloadINS() || bPressed )
			m_bINSReloadInterrupt = true;
	}

	if ( m_flINSReloadEventTime > 0.0f && gpGlobals->curtime >= m_flINSReloadEventTime )
	{
		m_flINSReloadEventTime = 0.0f;
		ReloadInsertEvent();
		if ( !m_bINSReloading )
			return;
	}

	// S:0x1803A2A60: at the end of the stage a magazine reload (or an interrupted single-load
	// reload) finishes, a single-load reload continues with the next shell.
	if ( gpGlobals->curtime >= m_flReloadCompleteTime )
	{
		if ( !IsSingleLoad() || m_bINSReloadInterrupt )
			FinishReload();
		else
			ReloadNextStage();
	}
}

void CINSWeaponBallistic::FinishReload()
{
	// S:0x18039D060 -> S:0x1803A5180
	const INSWeaponDef_t *pDef = m_Instance.pDef;
	if ( !pDef )
	{
		BaseClass::FinishReload();
		return;
	}
	INSMagazineState_t &mag = m_Instance.magState;
	const int nCap = m_Instance.GetEffectiveMagCapacity();
	if ( IsSingleLoad() )
	{
		// End activity at reload_speed; the owner gesture (anim event 14) is not ported.
		PlayINSActivity( GetReloadEndActivity(), GetINSReloadSpeed() );
	}
	else if ( pDef->bSingleReload )
	{
		// Loose-round ammo without single loading (speedreload): lose_rounds_reload empties the
		// clip, then the clip is topped up from the reserve rounds (S:0x18008E9A0).
		if ( pDef->bLoseRoundsReload && mag.nCurrentMagRounds != 0 )
			mag.nCurrentMagRounds = 0;
		while ( mag.nCurrentMagRounds < nCap && mag.TakeReserveRound() )
			mag.nCurrentMagRounds += 1;
	}
	else
	{
		mag.ReloadBestMagazine( nCap, pDef->bLoseRoundsReload );
	}
	m_bINSReloadInterrupt = false;
	m_iINSReloadState = 0;
	m_flINSReloadEventTime = 0.0f;
	// A closed bolt chambers a round after any reload.
	if ( IsClosedBolt() && !mag.bChambered )
		ChamberRound();
	// S:0x18039D060: a loaded bolt / pump weapon owes no cycle.
	if ( ( mag.nCurrentMagRounds > 0 || ( IsClosedBolt() && mag.bChambered ) ) && IsBoltOrPumpMode() )
		m_iINSCycleState = 0;
#ifdef CLIENT_DLL
	// C:0x180396B10: the shown belt follows the clip again and the shell count is the clip.
	m_iVMBeltOverride = -1;
	m_iVMShells = mag.nCurrentMagRounds;
#endif
	BaseClass::FinishReload();
}

bool CINSWeaponBallistic::Holster( CBaseCombatWeapon *pSwitchingTo )
{
	// INFERENCE (holster path not traced): a single-load reload ends like S:0x1803A0F50 (the
	// finish chambers a closed bolt and clears an owed cycle); a magazine reload is dropped.
	if ( m_bINSReloading && m_Instance.pDef && IsSingleLoad() )
		FinishReload();
	m_iINSReloadState = 0;
	m_bINSReloadInterrupt = false;
	m_flINSReloadEventTime = 0.0f;
	return BaseClass::Holster( pSwitchingTo );
}
