//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: L4D2 survivor special-infected victim animations retargeted onto the INS2 soldier.
//
// Deviation (user request, 2026-11-29, "runtime retarget"): INS2 has no pinned-survivor
// animations. While the server's CINSPlayerAnimState plays an L4D2 activity the INS2 model lacks
// (networked as CTerrorPlayer::m_nINSVictimActivity / m_flINSVictimActivityStart), the
// matching sequence of the L4D2 survivor animation model (models/survivors/anim_gambler.mdl,
// SelectHeaviestSequence) is sampled at the activity's elapsed time and its model-space bone
// rotations are moved onto the INS2 bones by name (ValveBiped.Bip01_<X>_<Y> -> "<X> <Y>",
// Spine4 -> Spine3, Neck1 -> Neck, Head1 -> Head; both bone tables from the MDLs):
//   desired = srcAnim * srcRest^-1 * align * dstRest      (model space, rest = poseToBone^-1)
// where align turns the INS2 rest direction of each limb / spine bone (bone -> child) onto the
// L4D2 rest direction (the L4D2 rest is an A-pose with the arms ~60 degrees down; the INS2 rest
// has the arms ~36 degrees down and bent forearms). INS2 bone lengths are kept; the pelvis
// position is the L4D2 one scaled by the rest pelvis heights. Unmapped INS2 bones (twist bones,
// Bip01) keep their pose. The pose blends in over 0.2 s from a non-retargeted pose.
//
//=============================================================================//
#include "cbase.h"
#include "ins2/ins_victim_retarget.h"
#include "l4d2/terror_shareddefs.h"
#include "l4d2/player/c_terrorplayer.h"
#include "animation.h"
#include "bone_setup.h"
#include "studio.h"
#include "datacache/imdlcache.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

namespace
{
const char *const kSourceModel = "models/survivors/anim_gambler.mdl";
const char kSourcePrefix[] = "ValveBiped.Bip01_";
const float kBlendInTime = 0.2f;

// Bone -> child pairs (L4D2 names without the prefix) whose rest direction is aligned.
const char *const kAlignChains[][2] =
{
	{ "Spine", "Spine1" }, { "Spine1", "Spine2" }, { "Spine2", "Spine4" }, { "Spine4", "Neck1" }, { "Neck1", "Head1" },
	{ "L_Clavicle", "L_UpperArm" }, { "L_UpperArm", "L_Forearm" }, { "L_Forearm", "L_Hand" },
	{ "R_Clavicle", "R_UpperArm" }, { "R_UpperArm", "R_Forearm" }, { "R_Forearm", "R_Hand" },
	{ "L_Thigh", "L_Calf" }, { "L_Calf", "L_Foot" }, { "L_Foot", "L_Toe0" },
	{ "R_Thigh", "R_Calf" }, { "R_Calf", "R_Foot" }, { "R_Foot", "R_Toe0" },
};

// INS2 bone name for an L4D2 bone name (with or without the prefix), false when unmapped.
bool MapBoneName( const char *pszSource, char *pszOut, int nOut )
{
	const char *p = pszSource;
	if ( !Q_strnicmp( p, kSourcePrefix, sizeof( kSourcePrefix ) - 1 ) )
		p += sizeof( kSourcePrefix ) - 1;
	else if ( !Q_strnicmp( p, "ValveBiped.", 11 ) )
		return false;
	if ( !Q_stricmp( p, "Spine4" ) )
		p = "Spine3";
	else if ( !Q_stricmp( p, "Neck1" ) )
		p = "Neck";
	else if ( !Q_stricmp( p, "Head1" ) )
		p = "Head";
	Q_strncpy( pszOut, p, nOut );
	for ( char *c = pszOut; *c; ++c )
	{
		if ( *c == '_' )
			*c = ' ';
	}
	return true;
}

int FindSourceBone( const CStudioHdr *pSrc, const char *pszShortName )
{
	char szName[64];
	Q_snprintf( szName, sizeof( szName ), "%s%s", kSourcePrefix, pszShortName );
	return Studio_BoneIndexByName( pSrc, szName );
}

int FindDestBone( const CStudioHdr *pDst, const char *pszShortName )
{
	char szName[64];
	return MapBoneName( pszShortName, szName, sizeof( szName ) ) ? Studio_BoneIndexByName( pDst, szName ) : -1;
}

void RestTransform( const CStudioHdr *pHdr, int iBone, matrix3x4_t &rest )
{
	MatrixInvert( pHdr->pBone( iBone )->poseToBone, rest );
}

// Shortest-arc rotation turning unit vector a onto unit vector b.
void RotationBetween( const Vector &a, const Vector &b, Quaternion &q )
{
	const float flDot = DotProduct( a, b );
	if ( flDot < -0.9999f )
	{
		Vector vPerp = ( fabsf( a.x ) < 0.9f ) ? CrossProduct( a, Vector( 1, 0, 0 ) ) : CrossProduct( a, Vector( 0, 1, 0 ) );
		VectorNormalize( vPerp );
		q.Init( vPerp.x, vPerp.y, vPerp.z, 0.0f );
		return;
	}
	const Vector vAxis = CrossProduct( a, b );
	q.Init( vAxis.x, vAxis.y, vAxis.z, 1.0f + flDot );
	QuaternionNormalize( q );
}

struct RetargetMap_t
{
	const studiohdr_t *pDst;
	CUtlVector< int > srcForDst;          // per INS2 bone: L4D2 bone or -1
	CUtlVector< Quaternion > restAdjust;  // per INS2 bone: align * dstRest (model space)
	CUtlVector< Quaternion > srcRestInv;  // per L4D2 bone: model-space rest rotation inverted
	int iDstPelvis;
	int iSrcPelvis;
	float flPelvisScale;
};

CStudioHdr *s_pSourceHdr = NULL;
const studiohdr_t *s_pSourceStudio = NULL;
CUtlVector< RetargetMap_t * > s_Maps;
float s_flRetargetEnter[MAX_PLAYERS + 1];
float s_flRetargetLast[MAX_PLAYERS + 1];

CStudioHdr *GetSourceHdr()
{
	const int nModel = modelinfo->GetModelIndex( kSourceModel );
	const model_t *pModel = nModel >= 0 ? modelinfo->GetModel( nModel ) : NULL;
	studiohdr_t *pStudio = pModel ? modelinfo->GetStudiomodel( pModel ) : NULL;
	if ( pStudio != s_pSourceStudio )
	{
		// A new level reloads the model: maps built against the old header are stale.
		delete s_pSourceHdr;
		s_pSourceHdr = pStudio ? new CStudioHdr( pStudio, mdlcache ) : NULL;
		s_pSourceStudio = pStudio;
		s_Maps.PurgeAndDeleteElements();
	}
	return ( s_pSourceHdr && s_pSourceHdr->IsValid() ) ? s_pSourceHdr : NULL;
}

const RetargetMap_t *GetMap( const CStudioHdr *pSrc, const CStudioHdr *pDst )
{
	const studiohdr_t *pDstStudio = pDst->GetRenderHdr();
	for ( int i = 0; i < s_Maps.Count(); ++i )
	{
		if ( s_Maps[i]->pDst == pDstStudio )
			return s_Maps[i];
	}

	RetargetMap_t *pMap = new RetargetMap_t;
	s_Maps.AddToTail( pMap );
	pMap->pDst = pDstStudio;
	pMap->iSrcPelvis = FindSourceBone( pSrc, "Pelvis" );
	pMap->iDstPelvis = FindDestBone( pDst, "Pelvis" );
	pMap->flPelvisScale = 1.0f;

	const int nDst = pDst->numbones();
	const int nSrc = pSrc->numbones();
	pMap->srcForDst.SetCount( nDst );
	pMap->restAdjust.SetCount( nDst );
	pMap->srcRestInv.SetCount( nSrc );
	for ( int j = 0; j < nDst; ++j )
	{
		pMap->srcForDst[j] = -1;
		matrix3x4_t rest;
		RestTransform( pDst, j, rest );
		MatrixQuaternion( rest, pMap->restAdjust[j] );
	}
	for ( int s = 0; s < nSrc; ++s )
	{
		matrix3x4_t rest;
		RestTransform( pSrc, s, rest );
		Quaternion qRest;
		MatrixQuaternion( rest, qRest );
		QuaternionInvert( qRest, pMap->srcRestInv[s] );
		char szDst[64];
		if ( !MapBoneName( pSrc->pBone( s )->pszName(), szDst, sizeof( szDst ) ) )
			continue;
		const int j = Studio_BoneIndexByName( pDst, szDst );
		if ( j >= 0 )
			pMap->srcForDst[j] = s;
	}

	for ( int i = 0; i < ARRAYSIZE( kAlignChains ); ++i )
	{
		const int sa = FindSourceBone( pSrc, kAlignChains[i][0] ), sb = FindSourceBone( pSrc, kAlignChains[i][1] );
		const int da = FindDestBone( pDst, kAlignChains[i][0] ), db = FindDestBone( pDst, kAlignChains[i][1] );
		if ( sa < 0 || sb < 0 || da < 0 || db < 0 )
			continue;
		matrix3x4_t restSA, restSB, restDA, restDB;
		RestTransform( pSrc, sa, restSA );
		RestTransform( pSrc, sb, restSB );
		RestTransform( pDst, da, restDA );
		RestTransform( pDst, db, restDB );
		Vector vSA, vSB, vDA, vDB;
		MatrixGetColumn( restSA, 3, vSA );
		MatrixGetColumn( restSB, 3, vSB );
		MatrixGetColumn( restDA, 3, vDA );
		MatrixGetColumn( restDB, 3, vDB );
		Vector vSrcDir = vSB - vSA, vDstDir = vDB - vDA;
		if ( VectorNormalize( vSrcDir ) < 1.0f || VectorNormalize( vDstDir ) < 1.0f )
			continue;
		Quaternion qAlign, qAdjusted;
		RotationBetween( vDstDir, vSrcDir, qAlign );
		QuaternionMult( qAlign, pMap->restAdjust[da], qAdjusted );
		pMap->restAdjust[da] = qAdjusted;
	}

	if ( pMap->iSrcPelvis >= 0 && pMap->iDstPelvis >= 0 )
	{
		matrix3x4_t restS, restD;
		RestTransform( pSrc, pMap->iSrcPelvis, restS );
		RestTransform( pDst, pMap->iDstPelvis, restD );
		if ( restS[2][3] > 1.0f )
			pMap->flPelvisScale = restD[2][3] / restS[2][3];
	}
	return pMap;
}
} // namespace

bool INS2_ApplyL4D2PoseRetarget( IBoneSetup &boneSetup, Vector pos[], Quaternion q[], Activity activity, float flStart, float flWeight )
{
	CStudioHdr *pSrc = GetSourceHdr();
	CStudioHdr *pDst = boneSetup.GetStudioHdr();
	if ( !pSrc || !pDst )
		return false;
	const int iSequence = SelectHeaviestSequence( pSrc, activity );
	if ( iSequence < 0 )
		return false;
	const RetargetMap_t *pMap = GetMap( pSrc, pDst );

	// The L4D2 pose at the activity's elapsed time (looping sequences wrap).
	float flPoseParameters[MAXSTUDIOPOSEPARAM];
	for ( int i = 0; i < pSrc->GetNumPoseParameters(); ++i )
		Studio_SetPoseParameter( pSrc, i, 0.0f, flPoseParameters[i] );
	const float flDuration = Studio_Duration( pSrc, iSequence, flPoseParameters );
	const float flElapsed = MAX( gpGlobals->curtime - flStart, 0.0f );
	float flCycle = flDuration > 0.0f ? flElapsed / flDuration : 1.0f;
	flCycle = ( pSrc->pSeqdesc( iSequence ).flags & STUDIO_LOOPING ) ? flCycle - floorf( flCycle ) : MIN( flCycle, 1.0f );

	Vector srcPos[MAXSTUDIOBONES];
	QuaternionAligned srcQ[MAXSTUDIOBONES];
	IBoneSetup srcSetup( pSrc, BONE_USED_BY_ANYTHING, flPoseParameters );
	srcSetup.InitPose( srcPos, srcQ );
	srcSetup.AccumulatePose( srcPos, srcQ, iSequence, flCycle, 1.0f, gpGlobals->curtime, NULL );

	matrix3x4_t srcModel[MAXSTUDIOBONES];
	for ( int s = 0; s < pSrc->numbones(); ++s )
	{
		matrix3x4_t local;
		QuaternionMatrix( srcQ[s], srcPos[s], local );
		const int iParent = pSrc->pBone( s )->parent;
		if ( iParent < 0 )
			MatrixCopy( local, srcModel[s] );
		else
			ConcatTransforms( srcModel[iParent], local, srcModel[s] );
	}

	// INS2 bones in parent order: mapped bones take the desired model-space transform, the rest
	// follow their parents with their own local pose.
	matrix3x4_t dstModel[MAXSTUDIOBONES];
	const int nDst = MIN( pDst->numbones(), pMap->srcForDst.Count() );
	for ( int j = 0; j < nDst; ++j )
	{
		const int iParent = pDst->pBone( j )->parent;
		const int s = pMap->srcForDst[j];
		if ( s < 0 )
		{
			matrix3x4_t local;
			QuaternionMatrix( q[j], pos[j], local );
			if ( iParent < 0 )
				MatrixCopy( local, dstModel[j] );
			else
				ConcatTransforms( dstModel[iParent], local, dstModel[j] );
			continue;
		}

		Quaternion qSrc, qDelta, qDesired;
		MatrixQuaternion( srcModel[s], qSrc );
		QuaternionMult( qSrc, pMap->srcRestInv[s], qDelta );
		QuaternionMult( qDelta, pMap->restAdjust[j], qDesired );
		Vector vDesired;
		if ( j == pMap->iDstPelvis )
		{
			MatrixGetColumn( srcModel[s], 3, vDesired );
			vDesired *= pMap->flPelvisScale;
		}
		else if ( iParent < 0 )
		{
			vDesired = pos[j];
		}
		else
		{
			VectorTransform( pos[j], dstModel[iParent], vDesired );
		}
		QuaternionMatrix( qDesired, vDesired, dstModel[j] );

		matrix3x4_t local;
		if ( iParent < 0 )
		{
			MatrixCopy( dstModel[j], local );
		}
		else
		{
			matrix3x4_t parentInv;
			MatrixInvert( dstModel[iParent], parentInv );
			ConcatTransforms( parentInv, dstModel[j], local );
		}
		Quaternion qLocal;
		Vector vLocal;
		MatrixQuaternion( local, qLocal );
		MatrixGetColumn( local, 3, vLocal );
		if ( flWeight < 1.0f )
		{
			Quaternion qBlend;
			QuaternionSlerp( q[j], qLocal, flWeight, qBlend );
			q[j] = qBlend;
			pos[j] = Lerp( flWeight, pos[j], vLocal );
		}
		else
		{
			q[j] = qLocal;
			pos[j] = vLocal;
		}
	}
	return true;
}

void INS2_ApplyVictimRetarget( C_TerrorPlayer *pPlayer, IBoneSetup &boneSetup, Vector pos[], Quaternion q[] )
{
	const int iPlayer = pPlayer->entindex();
	if ( iPlayer <= 0 || iPlayer > MAX_PLAYERS )
		return;
	// Networked by the server animstate (the client never runs the L4D2 victim states).
	if ( pPlayer->m_nINSVictimActivity < 0 || !pPlayer->IsAlive() )
		return;
	const Activity activity = TerrorActivityFromOriginal( pPlayer->m_nINSVictimActivity );
	if ( activity == ACT_INVALID )
		return;
	// Blend in from a pose that was not retargeted in the last 0.1 s.
	if ( gpGlobals->curtime - s_flRetargetLast[iPlayer] > 0.1f )
		s_flRetargetEnter[iPlayer] = gpGlobals->curtime;
	s_flRetargetLast[iPlayer] = gpGlobals->curtime;
	const float flWeight = clamp( ( gpGlobals->curtime - s_flRetargetEnter[iPlayer] ) / kBlendInTime, 0.0f, 1.0f );
	INS2_ApplyL4D2PoseRetarget( boneSetup, pos, q, activity, pPlayer->m_flINSVictimActivityStart, flWeight );
}
