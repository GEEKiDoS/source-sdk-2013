//========= Copyright Valve Corporation, All rights reserved. ============//
//
// First-person body. See c_terror_fp_legs.h.
//
//=============================================================================//
#include "cbase.h"
#include "l4d2/player/c_terror_fp_legs.h"
#include "l4d2/player/c_terrorplayer.h"
#include "l4d2/player/terror_playeranimstate.h"
#include "l4d2/weapons/weapon_csbase.h"
#include "shadowmaps_dx12.h"
#include "bone_setup.h"
#include "model_types.h"
#include "gamerules.h"
#include "view.h"
#if defined( INSURGENCY2 )
#include "ins2/ins_weapon_entity.h"
#endif
#include "tier0/memdbgon.h"

#if defined( INSURGENCY2 )
// Off by default (user request, 2026-11-28): the crouched INS2 legs pose puts the knee and foot into view.
ConVar cl_fp_legs( "cl_fp_legs", "0", FCVAR_ARCHIVE, "Show your survivor's legs when looking down in first person." );
#else
ConVar cl_fp_legs( "cl_fp_legs", "1", FCVAR_ARCHIVE, "Show your survivor's legs when looking down in first person." );
#endif
ConVar cl_fp_self_shadow( "cl_fp_self_shadow", "1", FCVAR_ARCHIVE,
	"In first person, your full body and weapon cast native shadowmap shadows (never into your own flashlight)." );
static ConVar cl_fp_legs_offset( "cl_fp_legs_offset", "0", 0,
	"Units the first-person legs and their shadow sit behind the camera along the view's facing." );
static ConVar cl_fp_legs_lean( "cl_fp_legs_lean", "15", 0,
	"Degrees the first-person legs' upper body leans back from cl_fp_legs_lean_bone, moving the collapsed waist behind the camera." );
static ConVar cl_fp_legs_tilt( "cl_fp_legs_tilt", "20", 0,
	"Degrees the first-person legs tip back about the feet when looking straight down (ramping in from cl_fp_legs_tilt_start), "
	"so the feet stay under the camera while the hips and the cut leave the bottom of the screen." );
static ConVar cl_fp_legs_tilt_start( "cl_fp_legs_tilt_start", "30", 0, "View pitch (degrees down) where cl_fp_legs_tilt starts ramping in." );
// Crouched values blend in with the eye height between the standing and crouched view heights.
static ConVar cl_fp_legs_duck_offset( "cl_fp_legs_duck_offset", "8", 0, "cl_fp_legs_offset while crouched." );
static ConVar cl_fp_legs_duck_lean( "cl_fp_legs_duck_lean", "45", 0, "cl_fp_legs_lean while crouched." );
static ConVar cl_fp_legs_duck_tilt( "cl_fp_legs_duck_tilt", "35", 0, "cl_fp_legs_tilt while crouched." );
static ConVar cl_fp_legs_near( "cl_fp_legs_near", "16", 0,
	"Near clip distance (units along the view direction) for the first-person legs only, at shallow view pitch: hides "
	"the jacket right under the camera, which the main view's near plane would otherwise slice into a sliver at the "
	"bottom of the screen. Depth stays consistent with the world." );
static ConVar cl_fp_legs_near_fade_start( "cl_fp_legs_near_fade_start", "35", 0,
	"View pitch (degrees down) where cl_fp_legs_near starts fading out." );
static ConVar cl_fp_legs_near_fade_end( "cl_fp_legs_near_fade_end", "45", 0,
	"View pitch (degrees down) from which cl_fp_legs_near is off: looking further down the body is in full view, and "
	"the clip would cut open the jacket." );
static int s_nBoneNamesGeneration = 0;
static void BoneNameChanged( IConVar *, const char *, float ) { ++s_nBoneNamesGeneration; }
#if defined( INSURGENCY2 )
// INS2 character skeletons (models/characters/security_*.mdl) name bones with spaces
// ("L Clavicle"), so the lists are ';'-separated.
static ConVar cl_fp_legs_hide_bones( "cl_fp_legs_hide_bones", "Neck;L Clavicle;R Clavicle", 0,
	"';'-separated bones collapsed with all of their descendants on the first-person legs. Default: head and arms "
	"(the chest stays); \"Spine1\": chest, arms and head.", BoneNameChanged );
static ConVar cl_fp_legs_lean_bone( "cl_fp_legs_lean_bone", "Spine", 0,
	"Bone the first-person legs' upper body leans back from (cl_fp_legs_lean).", BoneNameChanged );
static ConVar cl_fp_self_shadow_viewmodel_hide_bones( "cl_fp_self_shadow_viewmodel_hide_bones",
	"L Clavicle;R Clavicle", 0,
	"';'-separated bones collapsed with all of their descendants on the shadow copy drawn into the first-person "
	"viewmodel's private shadow charts, where the viewmodel casts its own arms and weapon. Default: both arms.", BoneNameChanged );
#define FP_BONE_LIST_SEPARATOR ";"
#else
static ConVar cl_fp_legs_hide_bones( "cl_fp_legs_hide_bones", "ValveBiped.Bip01_Neck1 ValveBiped.Bip01_L_Clavicle ValveBiped.Bip01_R_Clavicle", 0,
	"Space-separated bones collapsed with all of their descendants on the first-person legs. Default: head and arms "
	"(the chest stays); \"ValveBiped.Bip01_Spine1\": chest, arms and head.", BoneNameChanged );
static ConVar cl_fp_legs_lean_bone( "cl_fp_legs_lean_bone", "ValveBiped.Bip01_Spine", 0,
	"Bone the first-person legs' upper body leans back from (cl_fp_legs_lean).", BoneNameChanged );
static ConVar cl_fp_self_shadow_viewmodel_hide_bones( "cl_fp_self_shadow_viewmodel_hide_bones",
	"ValveBiped.Bip01_L_Clavicle ValveBiped.Bip01_R_Clavicle", 0,
	"Space-separated bones collapsed with all of their descendants on the shadow copy drawn into the first-person "
	"viewmodel's private shadow charts, where the viewmodel casts its own arms and weapon. Default: both arms.", BoneNameChanged );
#define FP_BONE_LIST_SEPARATOR " "
#endif

// Marks `root` and every descendant; studio bones are ordered parent before child.
static void MarkSubtree( CStudioHdr *studio, int root, CBitVec< MAXSTUDIOBONES > &bones )
{
	bones.ClearAll();
	if ( root < 0 )
		return;
	for ( int i = root; i < studio->numbones() && i < MAXSTUDIOBONES; ++i )
	{
		const int parent = studio->pBone( i )->parent;
		if ( i == root || ( parent >= 0 && bones.IsBitSet( parent ) ) )
			bones.Set( i );
	}
}

static bool InFeatureShadowDraw( int flags )
{
	return ( flags & STUDIO_SHADOWDEPTHTEXTURE ) && ShadowMapsDX12_InFeatureDepthView();
}

bool C_TerrorFirstPersonBody::LegsPose( C_TerrorPlayer *player )
{
	return player->GetTeamNumber() == TEAM_SURVIVOR && !player->IsIncapacitated() && !player->IsHangingFromLedge() &&
		!player->IsDominated() && player->GetMoveType() != MOVETYPE_LADDER;
}

bool C_TerrorFirstPersonBody::CastsSelfShadow( C_TerrorPlayer *player )
{
	// A ledge-hanging local body draws itself in first person (C_CSPlayer::DrawModel) and casts its own shadow.
	return cl_fp_self_shadow.GetBool() && ShadowMapsDX12_ShadowsEnabled() && player->IsFirstPersonLocalBody() &&
		!player->IsHangingFromLedge();
}

C_TerrorFirstPersonBody *C_TerrorFirstPersonBody::Create( C_TerrorPlayer *player, Role role )
{
	const model_t *model = player->GetModel();
	if ( !model )
		return NULL;
	C_TerrorFirstPersonBody *body = new C_TerrorFirstPersonBody( player, role );
	if ( !body->InitializeAsClientEntity( modelinfo->GetModelName( model ), false ) )
	{
		body->Release();
		return NULL;
	}
	// The legs never cast (the shadow copy casts the whole silhouette); EF_NOSHADOW would make the shadow copy ineligible.
	if ( role == ROLE_LEGS )
		body->AddEffects( EF_NOSHADOW );
	body->SetNextClientThink( CLIENT_THINK_ALWAYS );
	body->SyncFromPlayer();
	return body;
}

C_TerrorFirstPersonBody::C_TerrorFirstPersonBody( C_TerrorPlayer *player, Role role ) :
	m_hPlayer( player ), m_Role( role ), m_nSyncFrame( -1 ), m_nFirstHiddenBone( MAXSTUDIOBONES ), m_nLeanBone( -1 ),
	m_nBoneNamesGeneration( s_nBoneNamesGeneration ), m_flLean( 0.0f ), m_vecViewRight( 0.0f, -1.0f, 0.0f )
{
}

bool C_TerrorFirstPersonBody::ShouldDraw()
{
	C_TerrorPlayer *player = m_hPlayer.Get();
	if ( m_Role != ROLE_LEGS || !cl_fp_legs.GetBool() || !player || !player->IsFirstPersonLocalBody() || !LegsPose( player ) )
		return false;
	return BaseClass::ShouldDraw();
}

bool C_TerrorFirstPersonBody::ShouldCastShadowWhileHidden()
{
	C_TerrorPlayer *player = m_hPlayer.Get();
	return m_Role != ROLE_LEGS && player && CastsSelfShadow( player );
}

void C_TerrorFirstPersonBody::ClientThink()
{
	// Keeps the leaf-system placement current; the draw and bone setup sync again for the frame they run in.
	SyncFromPlayer();
}

void C_TerrorFirstPersonBody::DoAnimationEvents( CStudioHdr * )
{
	// Presentation copies of the local survivor fire no model events: the real player and the viewmodel already
	// did. Each copy replayed the player's sound events (three extra Shotgun.Pump per pump-shotgun shot).
}

int C_TerrorFirstPersonBody::DrawModel( int flags )
{
	// Legs: the local main view only. Shadow copies: native shadowmaps only, never the flashlight's projected depth
	// (that view's lists skip it anyway: its local draw bit is clear). The arm-less copy draws only into the viewmodel's
	// private charts, the full copy into every other chart.
	if ( m_Role == ROLE_LEGS ? ( flags & STUDIO_SHADOWDEPTHTEXTURE ) != 0 :
		!( InFeatureShadowDraw( flags ) && ShouldCastShadowWhileHidden() &&
			( m_Role == ROLE_VIEWMODEL_SHADOW ) == ShadowMapsDX12_InViewModelDepthView() ) )
		return 0;
	SyncFromPlayer();
	if ( m_Role != ROLE_LEGS )
		return BaseClass::DrawModel( flags );
	const Vector &forward = CurrentViewForward();
	const float pitch = RAD2DEG( asinf( -forward.z ) );
	const float start = cl_fp_legs_near_fade_start.GetFloat();
	const float clipDistance = cl_fp_legs_near.GetFloat() * clamp( ( cl_fp_legs_near_fade_end.GetFloat() - pitch ) /
		MAX( cl_fp_legs_near_fade_end.GetFloat() - start, 1.0f ), 0.0f, 1.0f );
	if ( clipDistance <= 0.0f )
		return BaseClass::DrawModel( flags );
	// A clip plane rather than a per-draw projection: a different near z would change the legs' depth values.
	float plane[4] = { forward.x, forward.y, forward.z, DotProduct( CurrentViewOrigin(), forward ) + clipDistance };
	CMatRenderContextPtr renderContext( materials );
	renderContext->PushCustomClipPlane( plane );
	const int drawn = BaseClass::DrawModel( flags );
	renderContext->PopCustomClipPlane();
	return drawn;
}

bool C_TerrorFirstPersonBody::SetupBones( matrix3x4_t *bones, int maximum, int mask, float time )
{
	SyncFromPlayer();
	return BaseClass::SetupBones( bones, maximum, mask, time );
}

void C_TerrorFirstPersonBody::SyncFromPlayer()
{
	if ( m_nSyncFrame == gpGlobals->framecount )
		return;
	C_TerrorPlayer *player = m_hPlayer.Get();
	if ( !player )
		return;
	m_nSyncFrame = gpGlobals->framecount;

	if ( GetModelIndex() != player->GetModelIndex() )
		SetModelIndex( player->GetModelIndex() );
	SetSkin( player->GetSkin() );
	SetBody( player->GetBody() );
	CStudioHdr *studio = GetModelPtr();
	CStudioHdr *source = player->GetModelPtr();
	if ( !studio || !source )
		return;
	if ( m_Role != ROLE_SHADOW && m_nBoneNamesGeneration != s_nBoneNamesGeneration )
	{
		m_nBoneNamesGeneration = s_nBoneNamesGeneration;
		FindHiddenBones();
	}

	if ( GetSequence() != player->GetSequence() )
		SetSequence( player->GetSequence() );
	SetCycle( player->GetCycle() );
	SetPlaybackRate( player->GetPlaybackRate() );
	const float *poses = player->GetPoseParameterArray();
	for ( int i = 0; i < studio->GetNumPoseParameters(); ++i )
		SetPoseParameter( studio, i, Studio_GetPoseParameter( source, i, poses[i] ) );

	const int layers = player->GetNumAnimOverlays();
	SetNumAnimOverlays( layers );
	for ( int i = 0; i < layers; ++i )
		m_AnimOverlay[i] = player->m_AnimOverlay[i];

	// The model faces the body yaw (the render angles follow the feet, lagging the view while standing). Offset and
	// tilt follow the view yaw instead, so the collapsed upper body goes behind the camera whichever way the body
	// faces. Both copies share the offset, so the shadow starts at the visible feet; the tilt pivots on the feet and
	// applies to the legs only, so the shadow keeps the upright body.
	const bool legsPose = cl_fp_legs.GetBool() && LegsPose( player );
	const float stand = g_pGameRules->GetViewVectors()->m_vView.z * player->GetEyeHeightScale();
	const float crouch = g_pGameRules->GetViewVectors()->m_vDuckView.z * player->GetEyeHeightScale();
	const float duck = clamp( ( stand - player->GetViewOffset().z ) / MAX( stand - crouch, 1.0f ), 0.0f, 1.0f );
	const float offset = legsPose ? Lerp( duck, cl_fp_legs_offset.GetFloat(), cl_fp_legs_duck_offset.GetFloat() ) : 0.0f;
	m_flLean = Lerp( duck, cl_fp_legs_lean.GetFloat(), cl_fp_legs_duck_lean.GetFloat() );
	Vector viewForward;
	AngleVectors( QAngle( 0.0f, player->EyeAngles().y, 0.0f ), &viewForward );
	m_vecViewRight = CrossProduct( viewForward, Vector( 0.0f, 0.0f, 1.0f ) );
	SetAbsOrigin( player->GetRenderOrigin() - viewForward * offset );
	QAngle angles( 0.0f, player->GetRenderAngles().y, 0.0f );
	float pitch = player->EyeAngles().x;
	if ( pitch > 180.0f )
		pitch -= 360.0f;
	const float start = cl_fp_legs_tilt_start.GetFloat();
	const float tilt = m_Role == ROLE_LEGS && legsPose && pitch > start ?
		Lerp( duck, cl_fp_legs_tilt.GetFloat(), cl_fp_legs_duck_tilt.GetFloat() ) * MIN( ( pitch - start ) / MAX( 89.0f - start, 1.0f ), 1.0f ) : 0.0f;
	if ( tilt != 0.0f )
	{
		// Rotating about forward x up (the view's right axis) by a positive angle tips the model's up toward -forward.
		matrix3x4_t yaw, rotate, tilted;
		AngleMatrix( angles, yaw );
		MatrixBuildRotationAboutAxis( m_vecViewRight, tilt, rotate );
		ConcatTransforms( rotate, yaw, tilted );
		MatrixAngles( tilted, angles );
	}
	SetAbsAngles( angles );
}

CStudioHdr *C_TerrorFirstPersonBody::OnNewModel()
{
	CStudioHdr *studio = BaseClass::OnNewModel();
	FindHiddenBones();
	return studio;
}

void C_TerrorFirstPersonBody::FindHiddenBones()
{
	m_LeanBones.ClearAll();
	m_nLeanBone = -1;
	m_nFirstHiddenBone = MAXSTUDIOBONES;
	for ( int i = 0; i < MAXSTUDIOBONES; ++i )
		m_CollapseRoot[i] = -1;
	CStudioHdr *studio = GetModelPtr();
	if ( m_Role == ROLE_SHADOW || !studio )
		return;
	const int bones = MIN( studio->numbones(), MAXSTUDIOBONES );
	CUtlStringList names;
	V_SplitString( ( m_Role == ROLE_LEGS ? cl_fp_legs_hide_bones : cl_fp_self_shadow_viewmodel_hide_bones ).GetString(), FP_BONE_LIST_SEPARATOR, names );
	for ( int n = 0; n < names.Count(); ++n )
	{
		const int root = Studio_BoneIndexByName( studio, names[n] );
		if ( root < 0 || m_CollapseRoot[root] >= 0 )
			continue;
		m_nFirstHiddenBone = MIN( m_nFirstHiddenBone, root );
		// Studio bones are ordered parent before child.
		for ( int i = root; i < bones; ++i )
		{
			const int parent = studio->pBone( i )->parent;
			if ( i == root || ( parent >= 0 && m_CollapseRoot[parent] == root ) )
				m_CollapseRoot[i] = root;
		}
	}
	if ( m_Role != ROLE_LEGS )
		return;
	m_nLeanBone = Studio_BoneIndexByName( studio, cl_fp_legs_lean_bone.GetString() );
	MarkSubtree( studio, m_nLeanBone, m_LeanBones );
}

void C_TerrorFirstPersonBody::BuildTransformations( CStudioHdr *studio, Vector *pos, Quaternion q[], const matrix3x4_t &cameraTransform,
	int boneMask, CBoneBitList &computed )
{
	BaseClass::BuildTransformations( studio, pos, q, cameraTransform, boneMask, computed );
	const int bones = MIN( studio->numbones(), MAXSTUDIOBONES );

	// Lean the upper body back about the view's right axis, pivoting at the lean bone: whatever stays visible above
	// it and the collapse points move straight away from the camera's facing while the hips and legs stay put. The
	// model's own axes would follow the body yaw, which lags the view and twists in the aim stances.
	const float lean = m_flLean;
	if ( m_nLeanBone >= 0 && lean != 0.0f )
	{
		Vector pivot;
		MatrixGetColumn( GetBone( m_nLeanBone ), 3, pivot );
		// Rotating about forward x up (the right axis) by a positive angle tips up toward -forward.
		matrix3x4_t rotate;
		MatrixBuildRotationAboutAxis( m_vecViewRight, lean, rotate );
		Vector rotatedPivot;
		VectorRotate( pivot, rotate, rotatedPivot );
		MatrixSetColumn( pivot - rotatedPivot, 3, rotate );
		for ( int i = m_nLeanBone; i < bones; ++i )
		{
			if ( !m_LeanBones.IsBitSet( i ) )
				continue;
			matrix3x4_t &bone = GetBoneForWrite( i );
			const matrix3x4_t original = bone;
			ConcatTransforms( rotate, original, bone );
		}
	}

	// Collapse each hidden subtree to its root joint: triangles skinned to it vanish, and the ones shared with visible
	// bones close into a cap at that joint, which the lean and tilt keep below the bottom of the screen.
	for ( int i = m_nFirstHiddenBone; i < bones; ++i )
	{
		const int root = m_CollapseRoot[i];
		if ( root < 0 )
			continue;
		Vector collapse;
		MatrixGetColumn( GetBone( root ), 3, collapse ); // a root keeps its position when collapsed
		matrix3x4_t &bone = GetBoneForWrite( i );
		SetIdentityMatrix( bone );
		MatrixScaleByZero( bone );
		MatrixSetColumn( collapse, 3, bone );
	}
}

void C_TerrorFirstPersonShadowWeapon::Maintain( CHandle< C_TerrorFirstPersonShadowWeapon > &handle, C_TerrorPlayer *player, C_TerrorFirstPersonBody *body )
{
	// Same visibility rules as the third-person C_ShadowWeapon (C_CSPlayer::UpdateShadowWeapon).
#if defined( INSURGENCY2 )
	// INS2 weapons are not CWeaponCSBase (the cast left the shadow without a weapon); only base
	// weapon members are read. The INS2 world model's root bone ("R Hand") bone-merges onto the body.
	C_BaseCombatWeapon *weapon = player->GetActiveWeapon();
#else
	CWeaponCSBase *weapon = static_cast< CWeaponCSBase * >( player->GetActiveWeapon() );
#endif
	int modelIndex = -1;
	if ( body && weapon && weapon->IsWeaponVisible() && weapon->m_iWorldModelIndex != 0 && player->GetTeamNumber() != TEAM_INFECTED &&
		!player->GetTerrorAnimState()->IsGrenadeProjectilePresentationActive() &&
		!player->GetTerrorAnimState()->IsGrenadePresentationSuppressed() )
		modelIndex = modelinfo->GetModelIndex( weapon->GetWorldModel() );

	C_TerrorFirstPersonShadowWeapon *current = handle.Get();
	if ( current && ( current->m_nWorldModelIndex != modelIndex || current->GetMoveParent() != body ) )
	{
		current->Release();
		current = NULL;
		handle.Term();
	}
	if ( current || modelIndex < 0 )
	{
		if ( current )
			current->SetSkin( weapon->GetSkin() );
#if defined( INSURGENCY2 )
		if ( current )
			current->SyncINSAttachments( weapon );
#endif
		return;
	}
	current = new C_TerrorFirstPersonShadowWeapon( player );
	if ( !current->InitializeAsClientEntity( weapon->GetWorldModel(), false ) )
	{
		current->Release();
		return;
	}
	current->m_nWorldModelIndex = modelIndex;
	current->FollowEntity( body, true );
	current->SetSkin( weapon->GetSkin() );
	current->SetSolid( SOLID_NONE );
	current->RemoveEFlags( EFL_USE_PARTITION_WHEN_NOT_SOLID );
	handle = current;
#if defined( INSURGENCY2 )
	current->SyncINSAttachments( weapon );
#endif
}

bool C_TerrorFirstPersonShadowWeapon::ShouldCastShadowWhileHidden()
{
	C_TerrorPlayer *player = m_hPlayer.Get();
	return player && C_TerrorFirstPersonBody::CastsSelfShadow( player ) && !IsEffectActive( EF_NODRAW );
}

int C_TerrorFirstPersonShadowWeapon::DrawModel( int flags )
{
	if ( !InFeatureShadowDraw( flags ) || ShadowMapsDX12_InViewModelDepthView() || !ShouldCastShadowWhileHidden() )
		return 0;
	return BaseClass::DrawModel( flags );
}

#if defined( INSURGENCY2 )
void C_TerrorFirstPersonShadowWeapon::Release()
{
	ReleaseINSAttachments();
	BaseClass::Release();
}

void C_TerrorFirstPersonShadowWeapon::ReleaseINSAttachments()
{
	for ( int i = 0; i < m_INSAttachments.Count(); ++i )
	{
		if ( C_TerrorFirstPersonShadowWeapon *attachment = m_INSAttachments[i].Get() )
			attachment->Release();
	}
	m_INSAttachments.RemoveAll();
	m_nINSAttachmentSignature = 0;
}

// The same world attachment models the server bone-merges onto the weapon (CWeaponINSBase::RebuildAttachments),
// rebuilt when the set changes (e.g. a laser sight added).
void C_TerrorFirstPersonShadowWeapon::SyncINSAttachments( C_BaseCombatWeapon *weapon )
{
	CUtlVector< const char * > worldModels, viewModels;
	if ( const CWeaponINSBase *insWeapon = ToINSWeapon( weapon ) )
		insWeapon->CollectAttachmentModels( worldModels, viewModels );
	const int count = MIN( worldModels.Count(), INS_MAX_WEAPON_ATTACHMENTS );
	unsigned int signature = (unsigned int)count + 1u;
	for ( int i = 0; i < count; ++i )
		signature = signature * 31u + (unsigned int)modelinfo->GetModelIndex( worldModels[i] );
	if ( signature == m_nINSAttachmentSignature )
		return;
	ReleaseINSAttachments();
	m_nINSAttachmentSignature = signature;
	for ( int i = 0; i < count; ++i )
	{
		C_TerrorFirstPersonShadowWeapon *attachment = new C_TerrorFirstPersonShadowWeapon( m_hPlayer.Get() );
		if ( !attachment->InitializeAsClientEntity( worldModels[i], false ) )
		{
			attachment->Release();
			continue;
		}
		attachment->FollowEntity( this, true );
		attachment->SetSolid( SOLID_NONE );
		attachment->RemoveEFlags( EFL_USE_PARTITION_WHEN_NOT_SOLID );
		m_INSAttachments.AddToTail( attachment );
	}
}
#endif
