//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Responsible for drawing the scene
//
//===========================================================================//

#include "cbase.h"
#include "view.h"
#include "iviewrender.h"
#include "view_shared.h"
#include "ivieweffects.h"
#include "iinput.h"
#include "model_types.h"
#include "clientsideeffects.h"
#include "particlemgr.h"
#include "viewrender.h"
#include "motionvectors_dx12.h"
#include "upscaler_dx12.h"
#include "postprocess_dx12.h"
#include "../../materialsystem/mod_impl/imatgpu_dx12.h"
#include "../../materialsystem/mod_impl/imatcaster_dx12.h"
#include "gtao_dx12.h"
#include "pbr_debug_dx12.h"
#include "screenspace_dx12.h"
#include "shaderapi/ishaderapidx12screenspace.h"
#include "framegen_dx12.h"
#include "iclientmode.h"
#include "voice_status.h"
#include "glow_overlay.h"
#include "materialsystem/imesh.h"
#include "materialsystem/itexture.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/imaterialsystem.h"
#include "detailobjectsystem.h"
#include "tier0/vprof.h"
#include "tier1/mempool.h"
#include "tier1/generichash.h"
#include "tier1/utlhashtable.h"
#include "vstdlib/jobthread.h"
#include "datacache/imdlcache.h"
#include "engine/IEngineTrace.h"
#include "engine/ivmodelinfo.h"
#include "tier0/icommandline.h"
#include "view_scene.h"
#include "particles_ez.h"
#include "engine/IStaticPropMgr.h"
#include "engine/ivdebugoverlay.h"
#include "c_pixel_visibility.h"
#include "clienteffectprecachesystem.h"
#include "c_rope.h"
#include "c_effects.h"
#include "smoke_fog_overlay.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "VGuiMatSurface/IMatSystemSurface.h"
#include "vgui_int.h"
#include "ienginevgui.h"
#include "ScreenSpaceEffects.h"
#include "toolframework_client.h"
#include "c_func_reflective_glass.h"
#include "KeyValues.h"
#include "renderparm.h"
#include "studio_stats.h"
#include "con_nprint.h"
#include "clientmode_shared.h"
#include "sourcevr/isourcevirtualreality.h"
#include "client_virtualreality.h"
#ifdef TF_CLIENT_DLL
#include "tf/c_tf_player.h"
#endif

#ifdef PORTAL
//#include "C_Portal_Player.h"
#include "portal_render_targets.h"
#include "PortalRender.h"
#endif
#if defined( HL2_CLIENT_DLL ) || defined( CSTRIKE_DLL ) || defined( TF_CLIENT_DLL )
#define USE_MONITORS
#endif
#include "rendertexture.h"
#include "viewpostprocess.h"
#if defined( L4D2 )
#include "l4d2/effects/terror_depth_of_field.h"
#include "l4d2/terror_physics_math.h"
#endif
#include "viewdebug.h"

#if defined USES_ECON_ITEMS
#include "econ_wearable.h"
#endif

#ifdef USE_MONITORS
#include "c_point_camera.h"
#endif // USE_MONITORS

// Projective textures
#include "C_Env_Projected_Texture.h"
#include "shadowmaps_dx12.h"
#include "shadowmap_scene.h"

// memdbgon must be the last include file in a .cpp file!!!
#if defined( L4D2 )
#include "c_basecombatweapon.h"
#endif // L4D2
#include "tier0/memdbgon.h"

static void testfreezeframe_f( void )
{
	view->FreezeFrame( 3.0 );
}
static ConCommand test_freezeframe( "test_freezeframe", testfreezeframe_f, "Test the freeze frame code.", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );

class CShadowMapReceiverScope
{
public:
	CShadowMapReceiverScope() : m_bBegun( false ) {}
	CShadowMapReceiverScope( const CViewSetup &setup, ShadowMapReceiverViewKind_t kind )
		: m_bBegun( false ) { Begin( setup, kind ); }
	~CShadowMapReceiverScope() { Finish(); }
	void Begin( const CViewSetup &setup, ShadowMapReceiverViewKind_t kind, float maxReceiverDepth = FLT_MAX,
		const ShadowMapViewModelCasters_t *viewModel = NULL )
	{
		Finish();
		m_bBegun = ShadowMapsDX12_BeginReceiverView( setup, kind, maxReceiverDepth, viewModel );
		if ( m_bBegun )
		{
			// PopView restores matrices, but not the engine's cached near/far
			// distances. The sky cube is sized from that cache, not the matrix.
			// Refresh receiver metadata without touching its targets or depth range.
			render->Push3DView( setup, VIEW_NO_DRAW, NULL, NULL );
			render->PopView( NULL );
		}
	}
	bool CanDraw() const { return ShadowMapsDX12_CanDrawReceiverViews(); }
	void Finish() { if ( m_bBegun ) { ShadowMapsDX12_EndReceiverView(); m_bBegun = false; } }
private:
	bool m_bBegun;
};

static ShadowMapReceiverViewKind_t ShadowMapViewKind( view_id_t id, int flags )
{
	if ( flags & DF_RENDER_REFLECTION ) return SHADOWMAP_VIEW_REFLECTION;
	if ( flags & DF_RENDER_REFRACTION ) return SHADOWMAP_VIEW_REFRACTION;
	if ( id == VIEW_MONITOR ) return SHADOWMAP_VIEW_MONITOR;
	if ( id == VIEW_REFLECTION ) return SHADOWMAP_VIEW_REFLECTION;
	if ( id == VIEW_REFRACTION ) return SHADOWMAP_VIEW_REFRACTION;
	if ( id == VIEW_INTRO_PLAYER || id == VIEW_INTRO_CAMERA ) return SHADOWMAP_VIEW_INTRO;
	return SHADOWMAP_VIEW_MAIN;
}

//-----------------------------------------------------------------------------

static ConVar r_visocclusion( "r_visocclusion", "0", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
extern ConVar r_flashlightdepthtexture;
extern ConVar vcollide_wireframe;
extern ConVar r_depthoverlay;
extern ConVar mat_viewportscale;
extern ConVar mat_viewportupscale;
extern bool g_bDumpRenderTargets;

//-----------------------------------------------------------------------------
// Convars related to controlling rendering
//-----------------------------------------------------------------------------
static ConVar cl_maxrenderable_dist("cl_maxrenderable_dist", "3000", FCVAR_CHEAT, "Max distance from the camera at which things will be rendered" );

ConVar r_entityclips( "r_entityclips", "1"
#if defined( L4D2 )
	, 0x0000000A
#endif
 ); //FIXME: Nvidia drivers before 81.94 on cards that support user clip planes will have problems with this, require driver update? Detect and disable?

// Matches the version in the engine
static ConVar r_drawopaqueworld( "r_drawopaqueworld", "1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar r_drawtranslucentworld( "r_drawtranslucentworld", "1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar r_3dsky( "r_3dsky","1", 
#if defined( L4D2 )
	0x0000000A
#else
	0
#endif
, "Enable the rendering of 3d sky boxes" );
#if defined( L4D2 ) && defined( CLIENT_DLL )
ConVar r_skybox( "r_skybox", "1", 0x4008, "Enable the rendering of sky boxes" );
#else
static ConVar r_skybox( "r_skybox","1", FCVAR_CHEAT, "Enable the rendering of sky boxes" );
#endif
#ifdef TF_CLIENT_DLL
ConVar r_drawviewmodel( "r_drawviewmodel","1", FCVAR_DONTRECORD );
#else
ConVar r_drawviewmodel( "r_drawviewmodel","1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
#endif
static ConVar r_viewmodel_depth_prepass( "r_viewmodel_depth_prepass", "1", FCVAR_ARCHIVE, "DX12: draw the opaque first-person viewmodels into depth with the main view's opaque depth prepass (r_depth_prepass), so the scene is not shaded under them", true, 0, true, 1 );
static ConVar r_drawtranslucentrenderables( "r_drawtranslucentrenderables", "1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar r_drawopaquerenderables( "r_drawopaquerenderables", "1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar r_threaded_renderables( "r_threaded_renderables", "1", 0,
	"Use client workers to cull large shadow draws and project caster footprints." );
#if defined( L4D2 )
// The local flashlight starts a few units from the eye (r_flashlightoffset*: ~7 high, ~19 low), so seen from that eye
// any caster's flashlight shadow falls almost exactly behind the caster itself: the visible sliver is the light-to-eye
// offset projected across the caster's distance. Far casters only cost depth-pass work (a horde, a street of props).
static ConVar r_flashlight_shadow_caster_dist( "r_flashlight_shadow_caster_dist", "400", FCVAR_ARCHIVE,
	"Models and static props whose bounds are all farther than this (and than 16x the flashlight's offset from the eye) "
	"from the local player's flashlight do not cast into its shadow depth texture; 0 keeps every caster" );

// True while the local player's own flashlight depth texture is rendering (other projected lights are seen from the
// side and keep every caster) for a caster whose nearest bounds point is beyond the cutoff.
static bool SkipFlashlightCaster( IClientRenderable *pRenderable )
{
	const float cutoff = r_flashlight_shadow_caster_dist.GetFloat();
	if ( cutoff <= 0.0f || CurrentViewID() != VIEW_SHADOW_DEPTH_TEXTURE )
		return false;
	C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
	if ( !pLocal )
		return false;
	const Vector &light = CurrentViewOrigin();
	const float offset = light.DistTo( pLocal->EyePosition() );
	if ( offset > 128.0f )
		return false;
	// 16x the offset keeps the shadow's parallax from the eye under ~3.6 degrees past the cutoff.
	const float maxDistance = MAX( cutoff, 16.0f * offset );
	Vector mins, maxs;
	pRenderable->GetRenderBoundsWorldspace( mins, maxs );
	Vector nearest;
	for ( int axis = 0; axis < 3; ++axis )
		nearest[axis] = clamp( light[axis], mins[axis], maxs[axis] );
	return nearest.DistToSqr( light ) > maxDistance * maxDistance;
}
#endif

// FIXME: This is not static because we needed to turn it off for TF2 playtests
ConVar r_DrawDetailProps( "r_DrawDetailProps", "1", 
#if defined( L4D2 )
	0x0000000A
#else
	FCVAR_NONE
#endif
, "0=Off, 1=Normal, 2=Wireframe" );

ConVar r_worldlistcache( "r_worldlistcache", "1"
#if defined( L4D2 )
	, 0x0000000A
#endif
 );

//-----------------------------------------------------------------------------
// Convars related to fog color
//-----------------------------------------------------------------------------
static ConVar fog_override( "fog_override", "0", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif

#if defined( L4D2 )
	, "Overrides the map's fog settings (-1 populates fog_ vars with map's values)"
#endif
 );
// set any of these to use the maps fog
static ConVar fog_start( "fog_start", "-1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_end( "fog_end", "-1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_color( "fog_color", "-1 -1 -1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_enable( "fog_enable", 
#if defined( L4D2 )
	"1"
#else
	"-1"
#endif
, 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_startskybox( "fog_startskybox", "-1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_endskybox( "fog_endskybox", "-1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_maxdensityskybox( "fog_maxdensityskybox", "-1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_colorskybox( "fog_colorskybox", "-1 -1 -1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_enableskybox( "fog_enableskybox", 
#if defined( L4D2 )
	"1"
#else
	"-1"
#endif
, 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_maxdensity( "fog_maxdensity", "-1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar fog_radial( "fog_radial", "-1", FCVAR_CHEAT );
static ConVar fog_radialskybox( "fog_radialskybox", "-1", FCVAR_CHEAT );


//-----------------------------------------------------------------------------
// Water-related convars
//-----------------------------------------------------------------------------
static ConVar r_debugcheapwater( "r_debugcheapwater", "0", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
#ifndef _X360
static ConVar r_waterforceexpensive( "r_waterforceexpensive", "0", 
#if defined( L4D2 )
	0x0000000A
#else
	FCVAR_ARCHIVE
#endif
 );
#endif
static ConVar r_waterforcereflectentities( "r_waterforcereflectentities", "0", 
#if defined( L4D2 )
	0x0000000A
#else
	FCVAR_ALLOWED_IN_COMPETITIVE
#endif
 );
static ConVar r_WaterDrawRefraction( "r_WaterDrawRefraction", "1", 
#if defined( L4D2 )
	0x0000000A
#else
	0
#endif
, "Enable water refraction" );
static ConVar r_WaterDrawReflection( "r_WaterDrawReflection", "1", 
#if defined( L4D2 )
	0x0000000A
#else
	0
#endif
, "Enable water reflection" );
static ConVar r_ForceWaterLeaf( "r_ForceWaterLeaf", "1", 
#if defined( L4D2 )
	0x0000000A
#else
	0
#endif
, "Enable for optimization to water - considers view in leaf under water for purposes of culling" );
static ConVar mat_drawwater( "mat_drawwater", "1", 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );
static ConVar mat_clipz( "mat_clipz", "1"
#if defined( L4D2 )
	, 0x0000000A
#endif
 );


//-----------------------------------------------------------------------------
// Other convars
//-----------------------------------------------------------------------------
static ConVar r_screenfademinsize( "r_screenfademinsize", "0" );
static ConVar r_screenfademaxsize( "r_screenfademaxsize", "0" );
static ConVar cl_drawmonitors( "cl_drawmonitors", "1"
#if defined( L4D2 )
	, 0x0000000A
#endif
 );
static ConVar r_eyewaterepsilon( "r_eyewaterepsilon", 
#if defined( L4D2 )
	"7.0f"
#else
	"10.0f"
#endif
, 
#if defined( L4D2 )
	0x00004008
#else
	FCVAR_CHEAT
#endif
 );

#ifdef TF_CLIENT_DLL
static ConVar pyro_dof( "pyro_dof", "1", FCVAR_ARCHIVE );
#endif

extern ConVar cl_leveloverview;

extern ConVar localplayer_visionflags;

//-----------------------------------------------------------------------------
// Globals
//-----------------------------------------------------------------------------
static Vector g_vecCurrentRenderOrigin(0,0,0);
static QAngle g_vecCurrentRenderAngles(0,0,0);
static Vector g_vecCurrentVForward(0,0,0), g_vecCurrentVRight(0,0,0), g_vecCurrentVUp(0,0,0);
static VMatrix g_matCurrentCamInverse;
bool s_bCanAccessCurrentView = false;
IntroData_t *g_pIntroData = NULL;
static bool	g_bRenderingView = false;			// For debugging...
static int g_CurrentViewID = VIEW_NONE;
bool g_bRenderingScreenshot = false;


#define FREEZECAM_SNAPSHOT_FADE_SPEED 340
float g_flFreezeFlash = 0.0f;

//-----------------------------------------------------------------------------


#if defined( L4D2 )
CON_COMMAND_F( r_cheapwaterstart,  "" , 0x00000008)
#else
CON_COMMAND( r_cheapwaterstart,  "" )
#endif
{
	if( args.ArgC() == 2 )
	{
		float dist = atof( args[ 1 ] );
		view->SetCheapWaterStartDistance( dist );
	}
	else
	{
		float start, end;
		view->GetWaterLODParams( start, end );
		Warning( "r_cheapwaterstart: %f\n", start );
	}
}


#if defined( L4D2 )
CON_COMMAND_F( r_cheapwaterend,  "" , 0x00000008)
#else
CON_COMMAND( r_cheapwaterend,  "" )
#endif
{
	if( args.ArgC() == 2 )
	{
		float dist = atof( args[ 1 ] );
		view->SetCheapWaterEndDistance( dist );
	}
	else
	{
		float start, end;
		view->GetWaterLODParams( start, end );
		Warning( "r_cheapwaterend: %f\n", end );
	}
}



//-----------------------------------------------------------------------------
// Describes a pruned set of leaves to be rendered this view. Reference counted
// because potentially shared by a number of views
//-----------------------------------------------------------------------------
struct ClientWorldListInfo_t : public CRefCounted1<WorldListInfo_t>
{
	ClientWorldListInfo_t() 
	{ 
		memset( (WorldListInfo_t *)this, 0, sizeof(WorldListInfo_t) ); 
		m_pActualLeafIndex = NULL;
		m_bPooledAlloc = false;
	}

	// Allocate a list intended for pruning
	static ClientWorldListInfo_t *AllocPooled( const ClientWorldListInfo_t &exemplar );

	// Because we remap leaves to eliminate unused leaves, we need a remap
	// when drawing translucent surfaces, which requires the *original* leaf index
	// using m_pActualLeafMap[ remapped leaf index ] == actual leaf index
	LeafIndex_t *m_pActualLeafIndex;

private:
	virtual bool OnFinalRelease();

	bool m_bPooledAlloc;
	static CObjectPool<ClientWorldListInfo_t> gm_Pool;
};


//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------

class CWorldListCache
{
public:
	CWorldListCache()
	{

	}
	void Flush()
	{
		for ( int i = m_Entries.FirstInorder(); i != m_Entries.InvalidIndex(); i = m_Entries.NextInorder( i ) )
		{
			delete m_Entries[i];
		}
		m_Entries.RemoveAll();
	}

	bool Find( const CViewSetup &viewSetup, IWorldRenderList **ppList, ClientWorldListInfo_t **ppListInfo )
	{
		Entry_t lookup( viewSetup );

		int i = m_Entries.Find( &lookup );

		if ( i != m_Entries.InvalidIndex() )
		{
			Entry_t *pEntry = m_Entries[i];
			*ppList = InlineAddRef( pEntry->pList );
			*ppListInfo = InlineAddRef( pEntry->pListInfo );
			return true;
		}

		return false;
	}

	void Add( const CViewSetup &viewSetup, IWorldRenderList *pList, ClientWorldListInfo_t *pListInfo )
	{
		m_Entries.Insert( new Entry_t( viewSetup, pList, pListInfo ) );
	}

private:
	struct Entry_t
	{
		Entry_t( const CViewSetup &viewSetup, IWorldRenderList *pList = NULL, ClientWorldListInfo_t *pListInfo = NULL ) :
			pList( ( pList ) ? InlineAddRef( pList ) : NULL ),
			pListInfo( ( pListInfo ) ? InlineAddRef( pListInfo ) : NULL )
		{
            // @NOTE (toml 8/18/2006): because doing memcmp, need to fill all of the fields and the padding!
			memset( &m_bOrtho, 0, offsetof(Entry_t, pList ) - offsetof(Entry_t, m_bOrtho ) );
			m_bOrtho = viewSetup.m_bOrtho;			
			m_OrthoLeft = viewSetup.m_OrthoLeft;		
			m_OrthoTop = viewSetup.m_OrthoTop;
			m_OrthoRight = viewSetup.m_OrthoRight;
			m_OrthoBottom = viewSetup.m_OrthoBottom;
			fov = viewSetup.fov;				
			origin = viewSetup.origin;					
			angles = viewSetup.angles;				
			zNear = viewSetup.zNear;			
			zFar = viewSetup.zFar;			
			m_flAspectRatio = viewSetup.m_flAspectRatio;
			m_bOffCenter = viewSetup.m_bOffCenter;
			m_flOffCenterTop = viewSetup.m_flOffCenterTop;
			m_flOffCenterBottom = viewSetup.m_flOffCenterBottom;
			m_flOffCenterLeft = viewSetup.m_flOffCenterLeft;
			m_flOffCenterRight = viewSetup.m_flOffCenterRight;
		}

		~Entry_t()
		{
			if ( pList )
				pList->Release();
			if ( pListInfo )
				pListInfo->Release();
		}

		// The fields from CViewSetup that would actually affect the list
		float	m_OrthoLeft;		
		float	m_OrthoTop;
		float	m_OrthoRight;
		float	m_OrthoBottom;
		float	fov;				
		Vector	origin;					
		QAngle	angles;				
		float	zNear;			
		float	zFar;			
		float	m_flAspectRatio;
		float	m_flOffCenterTop;
		float	m_flOffCenterBottom;
		float	m_flOffCenterLeft;
		float	m_flOffCenterRight;
		bool	m_bOrtho;			
		bool	m_bOffCenter;

		IWorldRenderList *pList;
		ClientWorldListInfo_t *pListInfo;
	};

	class CEntryComparator
	{
	public:
		CEntryComparator( int ) {}
		bool operator!() const { return false; }
		bool operator()( const Entry_t *lhs, const Entry_t *rhs ) const 
		{ 
			return ( memcmp( lhs, rhs, sizeof(Entry_t) - ( sizeof(Entry_t) - offsetof(Entry_t, pList ) ) ) < 0 );
		}
	};

	CUtlRBTree<Entry_t *, unsigned short, CEntryComparator> m_Entries;
};

CWorldListCache g_WorldListCache;

//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
#if defined( L4D2 )
static ITexture *CopyL4D2WaterRefractionTexture( IMatRenderContext *pRenderContext, const CViewSetup &view );
#endif

class CBaseWorldView : public CRendering3dView
{
	DECLARE_CLASS( CBaseWorldView, CRendering3dView );
protected:
	CBaseWorldView(CViewRender *pMainView) : CRendering3dView( pMainView ) {}
	CShadowMapReceiverScope m_ShadowReceiverScope;

	virtual bool	AdjustView( float waterHeight );

	void			DrawSetup( float waterHeight, int flags, float waterZAdjust, int iForceViewLeaf = -1 );
	void			DrawExecute( float waterHeight, view_id_t viewID, float waterZAdjust,
		float flWaterFogEnd = 0.0f, bool bWaterFrameBuffer = false, bool bCheapWaterView = false );

	virtual void	PushView( float waterHeight );
	virtual void	PopView();

	void			SSAO_DepthPass();
	void			DrawDepthOfField();
	void			CollectMotionVectorRenderables( CUtlVector< CClientRenderablesList::CEntry > &list );
	void			DrawMotionVectors( const CUtlVector< CClientRenderablesList::CEntry > &list );
	void			DrawDeferredSkybox( view_id_t viewID );
};
//-----------------------------------------------------------------------------
// Standard 3d skybox view
//-----------------------------------------------------------------------------
#if defined( L4D2 )
class CSkyboxView : public CBaseWorldView
#else
class CSkyboxView : public CRendering3dView
#endif
{
#if defined( L4D2 )
	DECLARE_CLASS( CSkyboxView, CBaseWorldView );
#else
	DECLARE_CLASS( CSkyboxView, CRendering3dView );
#endif
public:
	CSkyboxView(CViewRender *pMainView) : 
		BaseClass( pMainView ),
		m_pSky3dParams( NULL )
	  {
	  }

	bool			Setup( const CViewSetup &view, int *pClearFlags, SkyboxVisibility_t *pSkyboxVisible, bool bDeferred = false );
	void			Draw();

protected:

#ifdef PORTAL
	virtual bool ShouldDrawPortals() { return false; }
#endif

	virtual SkyboxVisibility_t	ComputeSkyboxVisibility();

	bool			GetSkyboxFogEnable();

	void			Enable3dSkyboxFog( void );
	void			DrawInternal( view_id_t iSkyBoxViewID, bool bInvokePreAndPostRender, ITexture *pRenderTarget, ITexture *pDepthTarget );

	sky3dparams_t *	PreRender3dSkyboxWorld( SkyboxVisibility_t nSkyboxVisible );

	sky3dparams_t *m_pSky3dParams;
};

#if defined( L4D2 )
extern ConVar mat_skybox_water_reflection;
extern ConVar mat_skybox_reflection_clip;
#include "l4d2/effects/terror_view_water_declarations.inc"
#endif

//-----------------------------------------------------------------------------
// 3d skybox view when drawing portals
//-----------------------------------------------------------------------------
#ifdef PORTAL
class CPortalSkyboxView : public CSkyboxView
{
	DECLARE_CLASS( CPortalSkyboxView, CSkyboxView );
public:
	CPortalSkyboxView(CViewRender *pMainView) : 
	  CSkyboxView( pMainView ),
		  m_pRenderTarget( NULL )
	  {}

	  bool			Setup( const CViewSetup &view, int *pClearFlags, SkyboxVisibility_t *pSkyboxVisible, ITexture *pRenderTarget = NULL );

	  //Skybox drawing through portals with workarounds to fix area bits, position/scaling, view id's..........
	  void			Draw();

private:
	virtual SkyboxVisibility_t	ComputeSkyboxVisibility();

	ITexture *m_pRenderTarget;
};
#endif


//-----------------------------------------------------------------------------
// Shadow depth texture
//-----------------------------------------------------------------------------
class CShadowDepthView : public CRendering3dView
{
	DECLARE_CLASS( CShadowDepthView, CRendering3dView );
public:
	CShadowDepthView(CViewRender *pMainView) : CRendering3dView( pMainView ) {}

	void Setup( const CViewSetup &shadowViewIn, ITexture *pRenderTarget, ITexture *pDepthTexture );
	void Draw();

private:
	ITexture *m_pRenderTarget;
	ITexture *m_pDepthTexture;
};

//-----------------------------------------------------------------------------
// Freeze frame. Redraws the frame at which it was enabled.
//-----------------------------------------------------------------------------
class CFreezeFrameView : public CRendering3dView
{
	DECLARE_CLASS( CFreezeFrameView, CRendering3dView );
public:
	CFreezeFrameView(CViewRender *pMainView) : CRendering3dView( pMainView ) {}

	void Setup( const CViewSetup &view );
	void Draw();

private:
	CMaterialReference m_pFreezeFrame;
	CMaterialReference m_TranslucentSingleColor;
};



//-----------------------------------------------------------------------------
// Draws the scene when there's no water or only cheap water
//-----------------------------------------------------------------------------
class CSimpleWorldView : public CBaseWorldView
{
	DECLARE_CLASS( CSimpleWorldView, CBaseWorldView );
public:
	CSimpleWorldView(CViewRender *pMainView) : CBaseWorldView( pMainView ) {}

	void			Setup( const CViewSetup &view, int nClearFlags, bool bDrawSkybox, const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t& info, ViewCustomVisibility_t *pCustomVisibility = NULL );
	void			Draw();

private: 
	VisibleFogVolumeInfo_t m_fogInfo;

};


//-----------------------------------------------------------------------------
// Base class for scenes with water
//-----------------------------------------------------------------------------
class CBaseWaterView : public CBaseWorldView
{
	DECLARE_CLASS( CBaseWaterView, CBaseWorldView );
public:
	CBaseWaterView(CViewRender *pMainView) : 
		CBaseWorldView( pMainView ),
		m_SoftwareIntersectionView( pMainView )
	{}

	//	void Setup( const CViewSetup &, const WaterRenderInfo_t& info );

protected:
	void			CalcWaterEyeAdjustments( const VisibleFogVolumeInfo_t &fogInfo, float &newWaterHeight, float &waterZAdjust, bool bSoftwareUserClipPlane );

	class CSoftwareIntersectionView : public CBaseWorldView
	{
		DECLARE_CLASS( CSoftwareIntersectionView, CBaseWorldView );
	public:
		CSoftwareIntersectionView(CViewRender *pMainView) : CBaseWorldView( pMainView ) {}

		void Setup( bool bAboveWater );
		void Draw();

	private: 
		CBaseWaterView *GetOuter() { return GET_OUTER( CBaseWaterView, m_SoftwareIntersectionView ); }
	};

	friend class CSoftwareIntersectionView;

	CSoftwareIntersectionView m_SoftwareIntersectionView;

	WaterRenderInfo_t m_waterInfo;
	float m_waterHeight;
	float m_waterZAdjust;
	bool m_bSoftwareUserClipPlane;
	VisibleFogVolumeInfo_t m_fogInfo;
};


//-----------------------------------------------------------------------------
// Scenes above water
//-----------------------------------------------------------------------------
class CAboveWaterView : public CBaseWaterView
{
	DECLARE_CLASS( CAboveWaterView, CBaseWaterView );
public:
	CAboveWaterView(CViewRender *pMainView) : 
		CBaseWaterView( pMainView ),
		m_ReflectionView( pMainView ),
		m_RefractionView( pMainView ),
		m_IntersectionView( pMainView )
	{}

	void Setup( const CViewSetup &view, bool bDrawSkybox, const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t &waterInfo
#if defined( L4D2 )
		, bool bPreserveSkyColor
#endif
		);
	void			Draw();
#if defined( L4D2 )
	void			DrawL4D2Water();
#endif

	class CReflectionView : public CBaseWorldView
	{
		DECLARE_CLASS( CReflectionView, CBaseWorldView );
	public:
		CReflectionView(CViewRender *pMainView) : CBaseWorldView( pMainView ) {}

		void Setup( bool bReflectEntities, bool bReflect2DSkybox = true );
		void Draw();

	private:
		CAboveWaterView *GetOuter() { return GET_OUTER( CAboveWaterView, m_ReflectionView ); }
	};

	class CRefractionView : public CBaseWorldView
	{
		DECLARE_CLASS( CRefractionView, CBaseWorldView );
	public:
		CRefractionView(CViewRender *pMainView) : CBaseWorldView( pMainView ) {}

		void Setup();
		void Draw();

	private:
		CAboveWaterView *GetOuter() { return GET_OUTER( CAboveWaterView, m_RefractionView ); }
	};

	class CIntersectionView : public CBaseWorldView
	{
		DECLARE_CLASS( CIntersectionView, CBaseWorldView );
	public:
		CIntersectionView(CViewRender *pMainView) : CBaseWorldView( pMainView ) {}

		void Setup();
		void Draw();

	private:
		CAboveWaterView *GetOuter() { return GET_OUTER( CAboveWaterView, m_IntersectionView ); }
	};


	friend class CRefractionView;
	friend class CReflectionView;
	friend class CIntersectionView;

	bool m_bViewIntersectsWater;

	CReflectionView m_ReflectionView;
	CRefractionView m_RefractionView;
	CIntersectionView m_IntersectionView;
};


//-----------------------------------------------------------------------------
// Scenes below water
//-----------------------------------------------------------------------------
class CUnderWaterView : public CBaseWaterView
{
	DECLARE_CLASS( CUnderWaterView, CBaseWaterView );
public:
	CUnderWaterView(CViewRender *pMainView) : 
		CBaseWaterView( pMainView ),
		m_RefractionView( pMainView )
	{}

	void			Setup( const CViewSetup &view, bool bDrawSkybox, const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t& info );
	void			Draw();

	class CRefractionView : public CBaseWorldView
	{
		DECLARE_CLASS( CRefractionView, CBaseWorldView );
	public:
		CRefractionView(CViewRender *pMainView) : CBaseWorldView( pMainView ) {}

		void Setup();
		void Draw();

	private:
		CUnderWaterView *GetOuter() { return GET_OUTER( CUnderWaterView, m_RefractionView ); }
	};

	friend class CRefractionView;

	bool m_bDrawSkybox; // @MULTICORE (toml 8/17/2006): remove after setup hoisted

	CRefractionView m_RefractionView;
};


//-----------------------------------------------------------------------------
// Scenes containing reflective glass
//-----------------------------------------------------------------------------
class CReflectiveGlassView : public CSimpleWorldView
{
	DECLARE_CLASS( CReflectiveGlassView, CSimpleWorldView );
public:
	CReflectiveGlassView( CViewRender *pMainView ) : BaseClass( pMainView )
	{
	}

	virtual bool AdjustView( float flWaterHeight );
	virtual void PushView( float waterHeight );
	virtual void PopView( );
	void Setup( const CViewSetup &view, int nClearFlags, bool bDrawSkybox, const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t &waterInfo, const cplane_t &reflectionPlane );
	void Draw();

	cplane_t m_ReflectionPlane;
};

class CRefractiveGlassView : public CSimpleWorldView
{
	DECLARE_CLASS( CRefractiveGlassView, CSimpleWorldView );
public:
	CRefractiveGlassView( CViewRender *pMainView ) : BaseClass( pMainView )
	{
	}

	virtual bool AdjustView( float flWaterHeight );
	virtual void PushView( float waterHeight );
	virtual void PopView( );
	void Setup( const CViewSetup &view, int nClearFlags, bool bDrawSkybox, const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t &waterInfo, const cplane_t &reflectionPlane );
	void Draw();

	cplane_t m_ReflectionPlane;
};


//-----------------------------------------------------------------------------
// Computes draw flags for the engine to build its world surface lists
//-----------------------------------------------------------------------------
static inline unsigned long BuildEngineDrawWorldListFlags( unsigned nDrawFlags )
{
	unsigned long nEngineFlags = 0;

	if ( nDrawFlags & DF_DRAWSKYBOX )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_SKYBOX;
	}

	if ( nDrawFlags & DF_RENDER_ABOVEWATER )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_STRICTLYABOVEWATER;
		nEngineFlags |= DRAWWORLDLISTS_DRAW_INTERSECTSWATER;
	}

	if ( nDrawFlags & DF_RENDER_UNDERWATER )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_STRICTLYUNDERWATER;
		nEngineFlags |= DRAWWORLDLISTS_DRAW_INTERSECTSWATER;
	}

	if ( nDrawFlags & DF_RENDER_WATER )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_WATERSURFACE;
	}

	if( nDrawFlags & DF_CLIP_SKYBOX )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_CLIPSKYBOX;
	}

	if( nDrawFlags & DF_SHADOW_DEPTH_MAP )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_SHADOWDEPTH;
	}

	if( nDrawFlags & DF_RENDER_REFRACTION )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_REFRACTION;
	}

	if( nDrawFlags & DF_RENDER_REFLECTION )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_REFLECTION;
	}

	if( nDrawFlags & DF_SSAO_DEPTH_PASS )
	{
		nEngineFlags |= DRAWWORLDLISTS_DRAW_SSAO | DRAWWORLDLISTS_DRAW_STRICTLYUNDERWATER | DRAWWORLDLISTS_DRAW_INTERSECTSWATER | DRAWWORLDLISTS_DRAW_STRICTLYABOVEWATER ;
		nEngineFlags &= ~( DRAWWORLDLISTS_DRAW_WATERSURFACE | DRAWWORLDLISTS_DRAW_REFRACTION | DRAWWORLDLISTS_DRAW_REFLECTION );
	}

	return nEngineFlags;
}

//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------
static void SetClearColorToFogColor()
{
	unsigned char ucFogColor[3];
	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->GetFogColor( ucFogColor );
	if( g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_INTEGER )
	{
		// @MULTICORE (toml 8/16/2006): Find a way to not do this twice in eye above water case
		float scale = LinearToGammaFullRange( pRenderContext->GetToneMappingScaleLinear().x );
		ucFogColor[0] *= scale;
		ucFogColor[1] *= scale;
		ucFogColor[2] *= scale;
	}
	pRenderContext->ClearColor4ub( ucFogColor[0], ucFogColor[1], ucFogColor[2], 255 );
}

//-----------------------------------------------------------------------------
// Precache of necessary materials
//-----------------------------------------------------------------------------

#ifdef HL2_CLIENT_DLL
CLIENTEFFECT_REGISTER_BEGIN( PrecacheViewRender )
	CLIENTEFFECT_MATERIAL( "scripted/intro_screenspaceeffect" )
CLIENTEFFECT_REGISTER_END()
#endif

#ifndef L4D2
CLIENTEFFECT_REGISTER_BEGIN( PrecachePostProcessingEffects )
	CLIENTEFFECT_MATERIAL( "dev/blurfiltery_and_add_nohdr" )
	CLIENTEFFECT_MATERIAL( "dev/blurfilterx" )
	CLIENTEFFECT_MATERIAL( "dev/blurfilterx_nohdr" )
	CLIENTEFFECT_MATERIAL( "dev/blurfiltery" )
	CLIENTEFFECT_MATERIAL( "dev/blurfiltery_nohdr" )
	CLIENTEFFECT_MATERIAL( "dev/bloomadd" )
	CLIENTEFFECT_MATERIAL( "dev/downsample" )
	#ifdef CSTRIKE_DLL
		CLIENTEFFECT_MATERIAL( "dev/downsample_non_hdr_cstrike" )
	#else
		CLIENTEFFECT_MATERIAL( "dev/downsample_non_hdr" )
	#endif
	CLIENTEFFECT_MATERIAL( "dev/no_pixel_write" )
	CLIENTEFFECT_MATERIAL( "dev/lumcompare" )
	CLIENTEFFECT_MATERIAL( "dev/floattoscreen_combine" )
	CLIENTEFFECT_MATERIAL( "dev/copyfullframefb_vanilla" )
	CLIENTEFFECT_MATERIAL( "dev/copyfullframefb" )
	CLIENTEFFECT_MATERIAL( "dev/engine_post" )
	CLIENTEFFECT_MATERIAL( "dev/motion_blur" )
	CLIENTEFFECT_MATERIAL( "dev/motion_blur_mv" )
	CLIENTEFFECT_MATERIAL( "dev/upscale" )

#ifdef TF_CLIENT_DLL
	CLIENTEFFECT_MATERIAL( "dev/pyro_blur_filter_y" )
	CLIENTEFFECT_MATERIAL( "dev/pyro_blur_filter_x" )
	CLIENTEFFECT_MATERIAL( "dev/pyro_dof" )
	CLIENTEFFECT_MATERIAL( "dev/pyro_vignette_border" )
	CLIENTEFFECT_MATERIAL( "dev/pyro_vignette" )
	CLIENTEFFECT_MATERIAL( "dev/pyro_post" )
#endif

CLIENTEFFECT_REGISTER_END_CONDITIONAL( engine->GetDXSupportLevel() >= 90 )
#endif // !L4D2: native resource registry owns this registration.

//-----------------------------------------------------------------------------
// Accessors to return the current view being rendered
//-----------------------------------------------------------------------------
const Vector &CurrentViewOrigin()
{
	Assert( s_bCanAccessCurrentView );
	return g_vecCurrentRenderOrigin;
}

const QAngle &CurrentViewAngles()
{
	Assert( s_bCanAccessCurrentView );
	return g_vecCurrentRenderAngles;
}

const Vector &CurrentViewForward()
{
	Assert( s_bCanAccessCurrentView );
	return g_vecCurrentVForward;
}

const Vector &CurrentViewRight()
{
	Assert( s_bCanAccessCurrentView );
	return g_vecCurrentVRight;
}

const Vector &CurrentViewUp()
{
	Assert( s_bCanAccessCurrentView );
	return g_vecCurrentVUp;
}

const VMatrix &CurrentWorldToViewMatrix()
{
	Assert( s_bCanAccessCurrentView );
	return g_matCurrentCamInverse;
}


//-----------------------------------------------------------------------------
// Methods to set the current view/guard access to view parameters
//-----------------------------------------------------------------------------
void AllowCurrentViewAccess( bool allow )
{
	s_bCanAccessCurrentView = allow;
}

bool IsCurrentViewAccessAllowed()
{
	return s_bCanAccessCurrentView;
}

void SetupCurrentView( const Vector &vecOrigin, const QAngle &angles, view_id_t viewID )
{
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	// Store off view origin and angles
	g_vecCurrentRenderOrigin = vecOrigin;
	g_vecCurrentRenderAngles = angles;

	// Compute the world->main camera transform
	ComputeCameraVariables( vecOrigin, angles, 
		&g_vecCurrentVForward, &g_vecCurrentVRight, &g_vecCurrentVUp, &g_matCurrentCamInverse );

	g_CurrentViewID = viewID;
	s_bCanAccessCurrentView = true;

	// Cache off fade distances
	float flScreenFadeMinSize, flScreenFadeMaxSize;
	view->GetScreenFadeDistances( &flScreenFadeMinSize, &flScreenFadeMaxSize );
	modelinfo->SetViewScreenFadeRange( flScreenFadeMinSize, flScreenFadeMaxSize );

	CMatRenderContextPtr pRenderContext( materials );
#ifdef PORTAL
	if ( g_pPortalRender->GetViewRecursionLevel() == 0 )
	{
		pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_WRITE_DEPTH_TO_DESTALPHA, ((viewID == VIEW_MAIN) || (viewID == VIEW_3DSKY)) ? 1 : 0 );
	}
#else
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_WRITE_DEPTH_TO_DESTALPHA, ((viewID == VIEW_MAIN) || (viewID == VIEW_3DSKY)) ? 1 : 0 );
#endif
}

view_id_t CurrentViewID()
{
	Assert( g_CurrentViewID != VIEW_ILLEGAL );
	return ( view_id_t )g_CurrentViewID;
}

//-----------------------------------------------------------------------------
// Purpose: Portal views are considered 'Main' views. This function tests a view id 
//			against all view ids used by portal renderables, as well as the main view.
//-----------------------------------------------------------------------------
bool IsMainView ( view_id_t id )
{
#if defined(PORTAL)
	return ( (id == VIEW_MAIN) || g_pPortalRender->IsPortalViewID( id ) );
#else
	return (id == VIEW_MAIN);
#endif
}

void FinishCurrentView()
{
	s_bCanAccessCurrentView = false;
}

//-----------------------------------------------------------------------------
// Constructor
//-----------------------------------------------------------------------------
void CSimpleRenderExecutor::AddView( CRendering3dView *pView )
{
 	CBase3dView *pPrevRenderer = m_pMainView->SetActiveRenderer( pView );
	pView->Draw();
	m_pMainView->SetActiveRenderer( pPrevRenderer );
}

//-----------------------------------------------------------------------------
// Constructor
//-----------------------------------------------------------------------------
CViewRender::CViewRender()
	: m_SimpleExecutor( this )
{
#if defined( L4D2 ) && defined( CLIENT_DLL )
	m_flSystemLevelFadeMin = 0.0f;
	m_flSystemLevelFadeMax = 0.0f;
	m_flScreenFadeMinSize = 0.0f;
	m_flScreenFadeMaxSize = 0.0f;
	m_flSystemLevelMaxDistance = 0.0f;
#endif
	m_flCheapWaterStartDistance = 0.0f;
	m_flCheapWaterEndDistance = 0.1f;
	m_BaseDrawFlags = 0;
	m_pActiveRenderer = NULL;
	m_pDeferredSkybox = NULL;
	m_pViewModelPrepassView = NULL;
	m_bViewModelDepthInScene = false;
	m_pCurrentlyDrawingEntity = NULL;

	m_szCurrentScriptMaterialName[0] = '\0';
}


//-----------------------------------------------------------------------------
// Purpose: Called once per level change
//-----------------------------------------------------------------------------
void CViewRender::LevelShutdown( void )
{
	g_pScreenSpaceEffects->ShutdownScreenSpaceEffects();
	g_CurrentViewID = VIEW_NONE;

	m_ScriptOverlayMaterial.Shutdown();
	m_szCurrentScriptMaterialName[0] = '\0';
}


//-----------------------------------------------------------------------------
// Purpose: 
// Output : Returns true on success, false on failure.
//-----------------------------------------------------------------------------
inline bool CViewRender::ShouldDrawEntities( void )
{
	return ( !m_pDrawEntities || (m_pDrawEntities->GetInt() != 0) );
}


//-----------------------------------------------------------------------------
// Purpose: Check all conditions which would prevent drawing the view model
// Input  : drawViewmodel - 
//			*viewmodel - 
// Output : Returns true on success, false on failure.
//-----------------------------------------------------------------------------
bool CViewRender::ShouldDrawViewModel( bool bDrawViewmodel )
{
	if ( !bDrawViewmodel )
		return false;

	if ( !r_drawviewmodel.GetBool() )
		return false;

#if defined( L4D2 )
	C_BasePlayer *pLocalPlayer = C_BasePlayer::GetLocalPlayer();
	if ( pLocalPlayer && pLocalPlayer->ShouldDrawLocalPlayerModel() )
#else
	if ( C_BasePlayer::ShouldDrawLocalPlayer() )
#endif
		return false;

	if ( !ShouldDrawEntities() )
		return false;

	if ( render->GetViewEntity() > gpGlobals->maxClients )
		return false;

	return true;
}


//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
#if defined( L4D2 )
bool CViewRender::UpdateRefractIfNeededByList( CUtlVector< ClientViewModelRenderable_t > &list )
#else
bool CViewRender::UpdateRefractIfNeededByList( CUtlVector< IClientRenderable * > &list )
#endif
{
	int nCount = list.Count();
	for( int i=0; i < nCount; ++i )
	{
#if defined( L4D2 )
		IClientUnknown *pUnk = list[i].m_pRenderable->GetIClientUnknown();
#else
#if defined( L4D2 )
		IClientUnknown *pUnk = list[i].m_pRenderable->GetIClientUnknown();
#else
		IClientUnknown *pUnk = list[i]->GetIClientUnknown();
#endif
#endif
		Assert( pUnk );

		IClientRenderable *pRenderable = pUnk->GetClientRenderable();
		Assert( pRenderable );

		if ( pRenderable->UsesPowerOfTwoFrameBufferTexture() )
		{
			UpdateRefractTexture();
			return true;
		}
	}

	return false;
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
#if defined( L4D2 )
void CViewRender::DrawRenderablesInList( CUtlVector< ClientViewModelRenderable_t > &list, int flags )
#else
void CViewRender::DrawRenderablesInList( CUtlVector< IClientRenderable * > &list, int flags )
#endif
{
	Assert( m_pCurrentlyDrawingEntity == NULL );
	int nCount = list.Count();
	for( int i=0; i < nCount; ++i )
	{
#if defined( L4D2 )
		IClientUnknown *pUnk = list[i].m_pRenderable->GetIClientUnknown();
#else
#if defined( L4D2 )
		IClientUnknown *pUnk = list[i].m_pRenderable->GetIClientUnknown();
#else
		IClientUnknown *pUnk = list[i]->GetIClientUnknown();
#endif
#endif
		Assert( pUnk );

		IClientRenderable *pRenderable = pUnk->GetClientRenderable();
		Assert( pRenderable );

		// Non-view models wanting to render in view model list...
		if ( pRenderable->ShouldDraw() )
		{
			m_pCurrentlyDrawingEntity = pUnk->GetBaseEntity();
#if defined( L4D2 )
			if ( list[i].m_bGameOwnedAlpha )
			{
				render->SetBlend( static_cast< float >( list[i].m_nAlpha ) / 255.0f );
				float color[3];
				pRenderable->GetColorModulation( color );
				render->SetColorModulation( color );
			}
#endif
			pRenderable->DrawModel( STUDIO_RENDER | flags );
		}
	}
	m_pCurrentlyDrawingEntity = NULL;
}

// Viewmodels are drawn into the front of the depth range so nothing of the scene intersects them. The screen-space
// effects read native depth below this as "no geometry" (DX12_VIEWMODEL_DEPTH_MAX, viewmodel_depth.hlsli).
static const float kViewModelDepthRangeMax = 0.1f;

// The L4D2 collation carries game-owned alpha beside each viewmodel renderable.
static inline IClientRenderable *ViewModelListRenderable( IClientRenderable *pRenderable ) { return pRenderable; }
#if defined( L4D2 )
static inline IClientRenderable *ViewModelListRenderable( const ClientViewModelRenderable_t &entry ) { return entry.m_pRenderable; }

void CViewRender::DrawViewModelMotionVectors( const CViewSetup &viewRender, CUtlVector< ClientViewModelRenderable_t > &list, bool bDepthHack )
#else
void CViewRender::DrawViewModelMotionVectors( const CViewSetup &viewRender, CUtlVector< IClientRenderable * > &list, bool bDepthHack )
#endif
{
	VPROF_BUDGET( "CViewRender::DrawViewModelMotionVectors", VPROF_BUDGETGROUP_OTHER_UNACCOUNTED );

	// Empty automatic passes advance camera history without copying unchanged
	// motion. Force mode retains the ordinary pass for custom target users.

	ITexture *pRT = MotionVectorsDX12_RenderTarget();
	if ( !pRT )
		return;

	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->PushRenderTargetAndViewport( pRT, viewRender.x, viewRender.y, viewRender.width, viewRender.height );
	// The pushed viewport is 0..1 deep. The viewmodels were drawn (and, with r_viewmodel_depth_prepass, put into the
	// depth buffer) through DepthRange( 0, kViewModelDepthRangeMax ): their velocity draws must land on that same depth
	// or the LEQUAL test rejects them, leaving the camera reprojection of their compressed depth (a large bogus velocity
	// that motion blur smears the weapon with).
	if ( bDepthHack )
		pRenderContext->DepthRange( 0.0f, kViewModelDepthRangeMax );
	static ConVarRef motionMode( "r_motionvectors" );
	const int nMotionPass = list.Count() == 0 && motionMode.GetInt() < 2 ?
		DX12_MOTION_PASS_HISTORY_VIEWMODEL : DX12_MOTION_PASS_BEGIN_VIEWMODEL;
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_MOTION_PASS, nMotionPass );

	Assert( m_pCurrentlyDrawingEntity == NULL );
	int nCount = list.Count();
	for ( int i = 0; i < nCount; ++i )
	{
		IClientRenderable *pRenderable = ViewModelListRenderable( list[i] );
		IClientUnknown *pUnk = pRenderable->GetIClientUnknown();
		Assert( pUnk );

		if ( pRenderable->ShouldDraw() )
		{
			pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_MOTION_OBJECT, MotionVectorsDX12_ObjectKey( pRenderable ) );
			m_pCurrentlyDrawingEntity = pUnk->GetBaseEntity();
			pRenderable->DrawModel( STUDIO_RENDER );
		}
	}
	m_pCurrentlyDrawingEntity = NULL;

	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_MOTION_OBJECT, 0 );
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_MOTION_PASS, DX12_MOTION_PASS_END );
	pRenderContext->PopRenderTargetAndViewport();
}



// The projection the viewmodels are drawn with: the main view through their own field of view and depth planes.
static CViewSetup ViewModelViewSetup( const CViewSetup &viewRender )
{
	CViewSetup viewModelSetup( viewRender );
	viewModelSetup.zNear = viewRender.zNearViewmodel;
	viewModelSetup.zFar = viewRender.zFarViewmodel;
	viewModelSetup.fov = viewRender.fovViewmodel;
	viewModelSetup.m_flAspectRatio = engine->GetScreenAspectRatio();
	return viewModelSetup;
}

//-----------------------------------------------------------------------------
// Purpose: Opaque viewmodel depth, drawn inside the main view's opaque depth prepass with the projection, depth
//			range and submission DrawViewModels uses after the scene. Nothing of the 3D scene shows through an
//			opaque viewmodel, so the world, renderables and translucents are then not shaded under it, and the
//			viewmodels' own colour pass has no overdraw.
//-----------------------------------------------------------------------------
void CViewRender::DrawViewModelDepthPrepass()
{
#ifndef PORTAL // Near a portal the viewmodels clear depth instead of using the depth range this relies on.
	if ( !m_pViewModelPrepassView || !r_viewmodel_depth_prepass.GetBool() || ToolsEnabled() || !ShouldDrawViewModel( true ) )
		return;
#if defined( L4D2 )
	// Depth of field filters the scene before the viewmodels are drawn, so it needs the scene behind them.
	if ( Terror_IsDepthOfFieldEnabled( view->GetViewSetup() ) )
		return;
	// The client view thread keeps depth-pass scratch separate from the colour pass.
	static thread_local CUtlVector<ClientViewModelRenderable_t> opaqueViewModelList( 32 );
	static thread_local CUtlVector<ClientViewModelRenderable_t> translucentViewModelList( 32 );
	opaqueViewModelList.RemoveAll();
	translucentViewModelList.RemoveAll();
#else
	CUtlVector< IClientRenderable * > opaqueViewModelList( 32 );
	CUtlVector< IClientRenderable * > translucentViewModelList( 32 );
#endif
	ClientLeafSystem()->CollateViewModelRenderables( opaqueViewModelList, translucentViewModelList );
	if ( opaqueViewModelList.Count() == 0 )
		return;
	// A refracting viewmodel samples the scene behind it (UpdateRefractIfNeededByList).
	for ( int i = 0; i < opaqueViewModelList.Count(); ++i )
	{
		if ( ViewModelListRenderable( opaqueViewModelList[i] )->GetIClientUnknown()->GetClientRenderable()->UsesPowerOfTwoFrameBufferTexture() )
			return;
	}
	for ( int i = 0; i < translucentViewModelList.Count(); ++i )
	{
		if ( ViewModelListRenderable( translucentViewModelList[i] )->GetIClientUnknown()->GetClientRenderable()->UsesPowerOfTwoFrameBufferTexture() )
			return;
	}

	CMatRenderContextPtr pRenderContext( materials );
	// Water fog selects another vertex shader combo than the fog-free colour pass; only identical vertex programs
	// are relied on to reproduce the depth.
	if ( pRenderContext->GetFogMode() == MATERIAL_FOG_LINEAR_BELOW_FOG_Z )
		return;
	pRenderContext->MatrixMode( MATERIAL_PROJECTION );
	pRenderContext->PushMatrix();
	m_ViewModelDepthSetup = ViewModelViewSetup( *m_pViewModelPrepassView );
	render->Push3DView( m_ViewModelDepthSetup, 0, NULL, GetFrustum() );
	pRenderContext->DepthRange( 0.0f, kViewModelDepthRangeMax );
	DrawRenderablesInList( opaqueViewModelList );
	m_bViewModelDepthInScene = true;
	pRenderContext->DepthRange( 0.0f, 1.0f );
	render->PopView( GetFrustum() );
	// The engine's near/far metadata is not stacked (see DrawDeferredSkybox): push the scene's own again.
	render->Push3DView( *m_pViewModelPrepassView, VIEW_NO_DRAW, NULL, NULL );
	render->PopView( NULL );
	pRenderContext->MatrixMode( MATERIAL_PROJECTION );
	pRenderContext->PopMatrix();
	// DrawRenderablesInList leaves a game-owned viewmodel alpha and colour modulation set.
	float one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	render->SetColorModulation( one );
	render->SetBlend( 1.0f );
#endif
}

//-----------------------------------------------------------------------------
// Purpose: Actually draw the view model
// Input  : drawViewModel - 
//-----------------------------------------------------------------------------
void CViewRender::DrawViewModels( const CViewSetup &viewRender, bool drawViewmodel )
{
	VPROF( "CViewRender::DrawViewModel" );
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

#ifdef PORTAL //in portal, we'd like a copy of the front buffer without the gun in it for use with the depth doubler
	g_pPortalRender->UpdateDepthDoublerTexture( viewRender );
#endif

	bool bShouldDrawPlayerViewModel = ShouldDrawViewModel( drawViewmodel );
	bool bShouldDrawToolViewModels = ToolsEnabled();

	CMatRenderContextPtr pRenderContext( materials );

	PIXEVENT( pRenderContext, "DrawViewModels" );

	// Restore the matrices
	pRenderContext->MatrixMode( MATERIAL_PROJECTION );
	pRenderContext->PushMatrix();

	CViewSetup viewModelSetup = ViewModelViewSetup( viewRender );

	ITexture *pRTColor = NULL;
	ITexture *pRTDepth = NULL;
#if !defined( L4D2 )
	if( viewRender.m_eStereoEye != STEREO_EYE_MONO )
	{
		pRTColor = g_pSourceVR->GetRenderTarget( (ISourceVirtualReality::VREye)(viewRender.m_eStereoEye-1), ISourceVirtualReality::RT_Color );
		pRTDepth = g_pSourceVR->GetRenderTarget( (ISourceVirtualReality::VREye)(viewRender.m_eStereoEye-1), ISourceVirtualReality::RT_Depth );
	}
#endif

	// Josh: Reset modulation color + blend
	float one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	render->SetColorModulation(	one );
	render->SetBlend( 1.0f );

	render->Push3DView( viewModelSetup, 0, pRTColor, GetFrustum(), pRTDepth );
	CShadowMapReceiverScope shadowScope;

#ifdef PORTAL //the depth range hack doesn't work well enough for the portal mod (and messing with the depth hack values makes some models draw incorrectly)
				//step up to a full depth clear if we're extremely close to a portal (in a portal environment)
	extern bool LocalPlayerIsCloseToPortal( void ); //defined in C_Portal_Player.cpp, abstracting to a single bool function to remove explicit dependence on c_portal_player.h/cpp, you can define the function as a "return true" in other build configurations at the cost of some perf
	bool bUseDepthHack = !LocalPlayerIsCloseToPortal();
	if( !bUseDepthHack )
		pRenderContext->ClearBuffers( false, true, false );
#else
	const bool bUseDepthHack = true;
#endif

	// FIXME: Add code to read the current depth range
	float depthmin = 0.0f;
	float depthmax = 1.0f;

	if ( bShouldDrawPlayerViewModel || bShouldDrawToolViewModels )
	{

#if defined( L4D2 )
		// The client view thread reuses the lists across sequential views.
		static thread_local CUtlVector<ClientViewModelRenderable_t> opaqueViewModelList( 32 );
		static thread_local CUtlVector<ClientViewModelRenderable_t> translucentViewModelList( 32 );
		opaqueViewModelList.RemoveAll();
		translucentViewModelList.RemoveAll();
#else
		CUtlVector< IClientRenderable * > opaqueViewModelList( 32 );
		CUtlVector< IClientRenderable * > translucentViewModelList( 32 );
#endif

		ClientLeafSystem()->CollateViewModelRenderables( opaqueViewModelList, translucentViewModelList );

		if ( ToolsEnabled() && ( !bShouldDrawPlayerViewModel || !bShouldDrawToolViewModels ) )
		{
			int nOpaque = opaqueViewModelList.Count();
			for ( int i = nOpaque-1; i >= 0; --i )
			{
#if defined( L4D2 )
				IClientRenderable *pRenderable = opaqueViewModelList[i].m_pRenderable;
#else
				IClientRenderable *pRenderable = opaqueViewModelList[ i ];
#endif
				bool bEntity = pRenderable->GetIClientUnknown()->GetBaseEntity();
				if ( ( bEntity && !bShouldDrawPlayerViewModel ) || ( !bEntity && !bShouldDrawToolViewModels ) )
				{
					opaqueViewModelList.FastRemove( i );
				}
			}

			int nTranslucent = translucentViewModelList.Count();
			for ( int i = nTranslucent-1; i >= 0; --i )
			{
#if defined( L4D2 )
				IClientRenderable *pRenderable = translucentViewModelList[i].m_pRenderable;
#else
				IClientRenderable *pRenderable = translucentViewModelList[ i ];
#endif
				bool bEntity = pRenderable->GetIClientUnknown()->GetBaseEntity();
				if ( ( bEntity && !bShouldDrawPlayerViewModel ) || ( !bEntity && !bShouldDrawToolViewModels ) )
				{
					translucentViewModelList.FastRemove( i );
				}
			}
		}

		// Collation may contain hidden or model-less viewmodels. Match the draw
		// predicate before preparing shadows for a receiver that will not exist.
		bool hasReceiver = false;
		bool hasOpaqueReceiver = false;
		// Camera-forward extent of the drawn viewmodels: no viewmodel pixel lies beyond it.
		float maxReceiverDepth = 0.0f;
		// Opaque studio viewmodels (weapon, arms) cast sun shadows onto the viewmodel only.
		CUtlVector< IClientRenderable * > selfCasters( 0, 8 );
		Vector receiverMins( FLT_MAX, FLT_MAX, FLT_MAX ), receiverMaxs( -FLT_MAX, -FLT_MAX, -FLT_MAX );
		Vector viewForward;
		AngleVectors( viewModelSetup.angles, &viewForward );
		auto addReceiver = [&]( IClientRenderable *pRenderable, bool opaque )
		{
			if ( !pRenderable->GetIClientUnknown()->GetClientRenderable()->ShouldDraw() )
				return;
			hasReceiver = true;
			hasOpaqueReceiver |= opaque;
			const model_t *model = pRenderable->GetModel();
			if ( opaque && model && modelinfo->GetModelType( model ) == mod_studio )
				selfCasters.AddToTail( pRenderable );
			Vector mins, maxs;
			pRenderable->GetRenderBoundsWorldspace( mins, maxs );
			VectorMin( receiverMins, mins, receiverMins );
			VectorMax( receiverMaxs, maxs, receiverMaxs );
			for ( int c = 0; c < 8; ++c )
			{
				const Vector corner( ( c & 1 ) ? maxs.x : mins.x, ( c & 2 ) ? maxs.y : mins.y, ( c & 4 ) ? maxs.z : mins.z );
				maxReceiverDepth = MAX( maxReceiverDepth, DotProduct( corner - viewModelSetup.origin, viewForward ) );
			}
		};
		for ( int i = 0; i < opaqueViewModelList.Count(); ++i )
			addReceiver( ViewModelListRenderable( opaqueViewModelList[i] ), true );
		for ( int i = 0; i < translucentViewModelList.Count(); ++i )
			addReceiver( ViewModelListRenderable( translucentViewModelList[i] ), false );
		if ( hasReceiver )
		{
			PIXEVENT( pRenderContext, "Viewmodel shadow setup" );
			const ShadowMapViewModelCasters_t viewModel = { selfCasters.Base(), selfCasters.Count(), receiverMins, receiverMaxs };
			shadowScope.Begin( viewModelSetup, SHADOWMAP_VIEW_VIEWMODEL, maxReceiverDepth, &viewModel );
		}

		// Nested shadow views reset the context depth range to 0..1.
		// Apply the viewmodel override after their depth work has finished.
		if( bUseDepthHack )
			pRenderContext->DepthRange( 0.0f, kViewModelDepthRangeMax );

		if ( shadowScope.CanDraw() )
		{
			if ( !UpdateRefractIfNeededByList( opaqueViewModelList ) )
			{
				UpdateRefractIfNeededByList( translucentViewModelList );
			}

			// Contacts need the viewmodel projection and compressed depth, not the world bracket's depth.
			// Refraction captures the scene first; the optional replay uses the exact colour-pass list.
			IMatRenderContextDX12 *pNativeScene = nullptr;
			bool bViewModelContacts = false, bViewModelBounce = false;
			if ( bShouldDrawPlayerViewModel && hasOpaqueReceiver && bUseDepthHack && !bShouldDrawToolViewModels &&
				CurrentViewID() == VIEW_MAIN && viewRender.m_eStereoEye == STEREO_EYE_MONO && !viewRender.m_bOrtho &&
				!building_cubemaps.GetBool() && !g_pIntroData && pRenderContext->GetRenderTarget() == nullptr )
			{
				bViewModelContacts = ScreenSpaceDX12_ViewModelContacts();
				bViewModelBounce = ScreenSpaceDX12_ViewModelBounce();
				if ( bViewModelContacts || bViewModelBounce )
					pNativeScene = ScreenSpaceDX12_NativeContext( pRenderContext );
				if ( pNativeScene && bViewModelContacts )
				{
					PIXEVENT( pRenderContext, "Viewmodel contact depth" );
					const bool reuseMainDepth = m_bViewModelDepthInScene;
					pNativeScene->BeginSceneContacts( true, reuseMainDepth );
					if ( !reuseMainDepth )
					{
						DrawRenderablesInList( opaqueViewModelList );
						// Game-owned alpha/modulation from the replay must not leak into its first colour draw.
						render->SetColorModulation( one );
						render->SetBlend( 1.0f );
					}
					pNativeScene->EndSceneContacts();
				}
			}

			const bool captureViewModel = ( pNativeScene && bViewModelBounce ) || UpscalerDX12_RayReconstructionView();
			if ( captureViewModel )
				pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_PBR_GBUFFER_PASS, DX12_GBUFFER_PASS_VIEWMODEL );
			{
				PIXEVENT( pRenderContext, "Viewmodel opaque lighting" );
				DrawRenderablesInList( opaqueViewModelList );
			}
			if ( captureViewModel )
			{
				PIXEVENT( pRenderContext, "Viewmodel material guides" );
				pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_PBR_GBUFFER_PASS, DX12_GBUFFER_PASS_END );
				if ( pNativeScene && bViewModelBounce )
					pNativeScene->DrawSceneBounce( true );
			}
			if ( MotionVectorsDX12_Enabled() && viewRender.m_eStereoEye == STEREO_EYE_MONO && !building_cubemaps.GetBool() )
			{
				PIXEVENT( pRenderContext, "Viewmodel velocity" );
				DrawViewModelMotionVectors( viewRender, opaqueViewModelList, bUseDepthHack );
			}
			{
				PIXEVENT( pRenderContext, "Viewmodel transparency" );
				DrawRenderablesInList( translucentViewModelList, STUDIO_TRANSPARENCY );
			}
			if ( pNativeScene && bViewModelContacts )
				pNativeScene->EndSceneViewModelContacts();
		}
	}

	// Reset the depth range to the original values
	if( bUseDepthHack )
		pRenderContext->DepthRange( depthmin, depthmax );

	shadowScope.Finish();
	render->PopView( GetFrustum() );

	// Restore the matrices
	pRenderContext->MatrixMode( MATERIAL_PROJECTION );
	pRenderContext->PopMatrix();
	m_bViewModelDepthInScene = false;
}


//-----------------------------------------------------------------------------
// Purpose: 
// Output : Returns true on success, false on failure.
//-----------------------------------------------------------------------------
bool CViewRender::ShouldDrawBrushModels( void )
{
	if ( m_pDrawBrushModels && !m_pDrawBrushModels->GetInt() )
		return false;

	return true;
}


//-----------------------------------------------------------------------------
// Purpose: Performs screen space effects, if any
//-----------------------------------------------------------------------------
void CViewRender::PerformScreenSpaceEffects( int x, int y, int w, int h )
{
	VPROF("CViewRender::PerformScreenSpaceEffects()");
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	// FIXME: Screen-space effects are busted in the editor
	if ( engine->IsHammerRunning() )
		return;

	g_pScreenSpaceEffects->RenderEffects( x, y, w, h );
}


//-----------------------------------------------------------------------------
// Purpose: Sets the screen space effect material (can't be done during rendering)
//-----------------------------------------------------------------------------
void CViewRender::SetScreenOverlayMaterial( IMaterial *pMaterial )
{
	m_ScreenOverlayMaterial.Init( pMaterial );
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
IMaterial *CViewRender::GetScreenOverlayMaterial( )
{
	return m_ScreenOverlayMaterial;
}


//-----------------------------------------------------------------------------
// Purpose: Performs screen space effects, if any
//-----------------------------------------------------------------------------
void CViewRender::PerformScreenOverlay( int x, int y, int w, int h )
{
	VPROF("CViewRender::PerformScreenOverlay()");

	if (m_ScreenOverlayMaterial)
	{
		tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

		if ( m_ScreenOverlayMaterial->NeedsFullFrameBufferTexture() )
		{
            // FIXME: check with multi/sub-rect renders. Should this be 0,0,w,h instead?
			DrawScreenEffectMaterial( m_ScreenOverlayMaterial, x, y, w, h );
		}
		else if ( m_ScreenOverlayMaterial->NeedsPowerOfTwoFrameBufferTexture() )
		{
			// First copy the FB off to the offscreen texture
			UpdateRefractTexture( x, y, w, h, true );

			// Now draw the entire screen using the material...
			CMatRenderContextPtr pRenderContext( materials );
			ITexture *pTexture = GetPowerOfTwoFrameBufferTexture( );
			int sw = pTexture->GetActualWidth();
			int sh = pTexture->GetActualHeight();
            // Note - don't offset by x,y - already done by the viewport.
			pRenderContext->DrawScreenSpaceRectangle( m_ScreenOverlayMaterial, 0, 0, w, h,
												 0, 0, sw-1, sh-1, sw, sh );
		}
		else
		{
			byte color[4] = { 255, 255, 255, 255 };
			render->ViewDrawFade( color, m_ScreenOverlayMaterial );
		}
	}

	{
		const char *pszScriptMaterial = nullptr;
		C_BasePlayer *pLocalPlayer = C_BasePlayer::GetLocalPlayer();
		if ( pLocalPlayer )
			pszScriptMaterial = pLocalPlayer->GetScriptOverlayMaterial();

		if ( pszScriptMaterial && *pszScriptMaterial )
		{
			if ( !V_strncmp( m_szCurrentScriptMaterialName, pszScriptMaterial, MAX_PATH ) )
			{
				m_ScriptOverlayMaterial.Init( pszScriptMaterial, TEXTURE_GROUP_OTHER, false );
			}

			V_strncpy( m_szCurrentScriptMaterialName, pszScriptMaterial, MAX_PATH );
		}
		else
		{
			m_ScriptOverlayMaterial.Shutdown();
			m_szCurrentScriptMaterialName[0] = '\0';
		}

		if ( m_ScriptOverlayMaterial )
		{
			if ( m_ScriptOverlayMaterial->NeedsFullFrameBufferTexture() )
			{
				// FIXME: check with multi/sub-rect renders. Should this be 0,0,w,h instead?
				DrawScreenEffectMaterial( m_ScriptOverlayMaterial, x, y, w, h );
			}
			else if ( m_ScriptOverlayMaterial->NeedsPowerOfTwoFrameBufferTexture() )
			{
				// First copy the FB off to the offscreen texture
				UpdateRefractTexture( x, y, w, h, true );

				// Now draw the entire screen using the material...
				CMatRenderContextPtr pRenderContext( materials );
				ITexture *pTexture = GetPowerOfTwoFrameBufferTexture( );
				int sw = pTexture->GetActualWidth();
				int sh = pTexture->GetActualHeight();
				// Note - don't offset by x,y - already done by the viewport.
				pRenderContext->DrawScreenSpaceRectangle( m_ScriptOverlayMaterial, 0, 0, w, h,
													 0, 0, sw-1, sh-1, sw, sh );
			}
			else
			{
				byte color[4] = { 255, 255, 255, 255 };
				render->ViewDrawFade( color, m_ScriptOverlayMaterial );
			}
		}
	}
}

void CViewRender::DrawUnderwaterOverlay( void )
{
	IMaterial *pOverlayMat = m_UnderWaterOverlayMaterial;

	if ( pOverlayMat )
	{
		tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

		CMatRenderContextPtr pRenderContext( materials );

		int x, y, w, h;

		pRenderContext->GetViewport( x, y, w, h );
		if ( pOverlayMat->NeedsFullFrameBufferTexture() )
		{
            // FIXME: check with multi/sub-rect renders. Should this be 0,0,w,h instead?
			DrawScreenEffectMaterial( pOverlayMat, x, y, w, h );
		}
		else if ( pOverlayMat->NeedsPowerOfTwoFrameBufferTexture() )
		{
			// First copy the FB off to the offscreen texture
			UpdateRefractTexture( x, y, w, h, true );

			// Now draw the entire screen using the material...
			CMatRenderContextPtr pRenderContextMat( materials );
			ITexture *pTexture = GetPowerOfTwoFrameBufferTexture( );
			int sw = pTexture->GetActualWidth();
			int sh = pTexture->GetActualHeight();
            // Note - don't offset by x,y - already done by the viewport.
			pRenderContextMat->DrawScreenSpaceRectangle( pOverlayMat, 0, 0, w, h,
													  0, 0, sw-1, sh-1, sw, sh );
		}
		else
		{
            // Note - don't offset by x,y - already done by the viewport.
            // FIXME: actually test this code path.
			pRenderContext->DrawScreenSpaceRectangle( pOverlayMat, 0, 0, w, h,
													  0, 0, 1, 1, 1, 1 );
		}
	}
}

//-----------------------------------------------------------------------------
// Purpose: Returns the min/max fade distances
//-----------------------------------------------------------------------------
#if defined( L4D2 ) && defined( CLIENT_DLL )
// Compose into viewrender.cpp; C1C9EA0 / C1CA9A0 / C1CAA30 / C1CAA70.
extern ConVar cpu_level;
extern ConVar r_fade360style;
void CViewRender::OnSystemLevelChanged()
{
	static const float levels[3][5] =
	{
		{ 0.119999997f, 0.200000003f, 122.0f, 205.0f, 800.0f },
		{ 0.119999997f, 0.200000003f, 60.0f, 90.0f, 1024.0f },
		{ 0.0f, 0.0f, 0.0f, 0.0f, 1280.0f }
	};
	const float *level = levels[clamp( cpu_level.GetInt(), 0, 2 )];
	m_flSystemLevelFadeMin = level[0];
	m_flSystemLevelFadeMax = level[1];
	m_flScreenFadeMinSize = level[2];
	m_flScreenFadeMaxSize = level[3];
	m_flSystemLevelMaxDistance = level[4];
}
void CViewRender::ScreenFadeMinSize( const CCommand &args )
{
	if ( args.ArgC() >= 2 ) m_flScreenFadeMinSize = atof( args[1] ) * 1000.0;
}
void CViewRender::ScreenFadeMaxSize( const CCommand &args )
{
	if ( args.ArgC() >= 2 ) m_flScreenFadeMaxSize = atof( args[1] ) * 1000.0;
}
// Replace the L4D2 GetScreenFadeDistances body with this native version.
void CViewRender::GetScreenFadeDistances( float *minimum, float *maximum )
{
	if ( minimum ) *minimum = m_flScreenFadeMinSize;
	if ( maximum ) *maximum = m_flScreenFadeMaxSize;
	if ( r_fade360style.GetBool() )
	{
		int width, height;
		materials->GetBackBufferDimensions( width, height );
		if ( height != 720 )
		{
			const float scale = (float)height * 0.00138888892f;
			if ( minimum ) *minimum *= scale;
			if ( maximum ) *maximum *= scale;
		}
	}
}
#else
void CViewRender::GetScreenFadeDistances( float *min, float *max )
{
	if ( min )
	{
		*min = r_screenfademinsize.GetFloat();
	}

	if ( max )
	{
		*max = r_screenfademaxsize.GetFloat();
	}
}
#endif

C_BaseEntity *CViewRender::GetCurrentlyDrawingEntity()
{
	return m_pCurrentlyDrawingEntity;
}

void CViewRender::SetCurrentlyDrawingEntity( C_BaseEntity *pEnt )
{
	m_pCurrentlyDrawingEntity = pEnt;
}

bool CViewRender::UpdateShadowDepthTexture( ITexture *pRenderTarget, ITexture *pDepthTexture, const CViewSetup &shadowViewIn )
{
	VPROF_INCREMENT_COUNTER( "shadow depth textures rendered", 1 );

	CMatRenderContextPtr pRenderContext( materials );

	char szPIXEventName[128];
	sprintf( szPIXEventName, "UpdateShadowDepthTexture (%s)", pDepthTexture->GetName() );
	PIXEVENT( pRenderContext, szPIXEventName );

	CRefPtr<CShadowDepthView> pShadowDepthView = new CShadowDepthView( this );
	pShadowDepthView->Setup( shadowViewIn, pRenderTarget, pDepthTexture );
	AddViewToScene( pShadowDepthView );

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: Renders world and all entities, etc.
//-----------------------------------------------------------------------------
void CViewRender::ViewDrawScene( bool bDrew3dSkybox, SkyboxVisibility_t nSkyboxVisible, const CViewSetup &viewRender, 
								int nClearFlags, view_id_t viewID, bool bDrawViewModel, int baseDrawFlags, ViewCustomVisibility_t *pCustomVisibility
#if defined( L4D2 )
								, const VisibleFogVolumeInfo_t *pFogVolumeInfo, const WaterRenderInfo_t *pWaterRenderInfo
#endif
								)
{
	VPROF( "CViewRender::ViewDrawScene" );
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	// this allows the refract texture to be updated once per *scene* on 360
	// (e.g. once for a monitor scene and once for the main scene)
	g_viewscene_refractUpdateFrame = gpGlobals->framecount - 1;

	g_pClientShadowMgr->PreRender();

	// Shadowed flashlights supported on ps_2_b and up...
	const bool bProjectedDepthRenderedThisView = ( viewID == VIEW_MAIN ) && r_flashlightdepthtexture.GetBool();
	if ( bProjectedDepthRenderedThisView )
	{
		g_pClientShadowMgr->ComputeShadowDepthTextures( viewRender );
	}

	// PBR shaders evaluate every projected light (flashlight, env_projectedtexture) in their standard pass; other views reuse this packet
	if ( viewID == VIEW_MAIN )
	{
		g_pClientShadowMgr->PublishProjectedLights( viewRender, bProjectedDepthRenderedThisView );
	}

	m_BaseDrawFlags = baseDrawFlags;

	SetupCurrentView( viewRender.origin, viewRender.angles, viewID );

	// Invoke pre-render methods
	IGameSystem::PreRenderAllSystems();

	// Start view
	unsigned int visFlags;
	SetupVis( viewRender, visFlags, pCustomVisibility );

	if ( !bDrew3dSkybox && 
		( nSkyboxVisible == SKYBOX_NOT_VISIBLE ) && ( visFlags & IVRenderView::VIEW_SETUP_VIS_EX_RETURN_FLAGS_USES_RADIAL_VIS ) )
	{
		// This covers the case where we don't see a 3dskybox, yet radial vis is clipping
		// the far plane.  Need to clear to fog color in this case.
		nClearFlags |= VIEW_CLEAR_COLOR;
		SetClearColorToFogColor( );
	}

	bool drawSkybox = r_skybox.GetBool();
	if ( bDrew3dSkybox || ( nSkyboxVisible == SKYBOX_NOT_VISIBLE ) )
	{
		drawSkybox = false;
	}

	ParticleMgr()->IncrementFrameCode();

	ScreenSpaceDX12_BeginVolumetrics( viewRender );
	m_pViewModelPrepassView = ( bDrawViewModel && viewID == VIEW_MAIN ) ? &viewRender : NULL;
	m_bViewModelDepthInScene = false;
	DrawWorldAndEntities( drawSkybox, viewRender, nClearFlags, pCustomVisibility
#if defined( L4D2 )
		, pFogVolumeInfo, pWaterRenderInfo, bDrew3dSkybox && ScreenSpaceDX12_Available()
#endif
		);
	m_pViewModelPrepassView = NULL;
	ScreenSpaceDX12_DrawVolumetrics();

	// Disable fog for the rest of the stuff
	DisableFog();

	// UNDONE: Don't do this with masked brush models, they should probably be in a separate list
	// render->DrawMaskEntities()

	// Here are the overlays...

	CGlowOverlay::DrawOverlays( viewRender.m_bCacheFullSceneState );

	// issue the pixel visibility tests
	if ( IsMainView( CurrentViewID() ) )
	{
		PixelVisibility_EndCurrentView();
	}

	// Draw rain..
	DrawPrecipitation();

	// Make sure sound doesn't stutter
	engine->Sound_ExtraUpdate();

	// Debugging info goes over the top
	CDebugViewRender::Draw3DDebuggingInfo( viewRender );

	// Draw client side effects
	// NOTE: These are not sorted against the rest of the frame
	clienteffects->DrawEffects( gpGlobals->frametime );	

	// Mark the frame as locked down for client fx additions
	SetFXCreationAllowed( false );

	// Invoke post-render methods
	IGameSystem::PostRenderAllSystems();

	FinishCurrentView();

	// Free shadow depth textures for use in future view
	if ( r_flashlightdepthtexture.GetBool() )
	{
		g_pClientShadowMgr->UnlockAllShadowDepthTextures();
	}
}


void CheckAndTransitionColor( float flPercent, float *pColor, float *pLerpToColor )
{
	if ( pLerpToColor[0] != pColor[0] || pLerpToColor[1] != pColor[1] || pLerpToColor[2] != pColor[2] )
	{
		float flDestColor[3];

		flDestColor[0] = pLerpToColor[0];
		flDestColor[1] = pLerpToColor[1];
		flDestColor[2] = pLerpToColor[2];

		pColor[0] = FLerp( pColor[0], flDestColor[0], flPercent );
		pColor[1] = FLerp( pColor[1], flDestColor[1], flPercent );
		pColor[2] = FLerp( pColor[2], flDestColor[2], flPercent );
	}
	else
	{
		pColor[0] = pLerpToColor[0];
		pColor[1] = pLerpToColor[1];
		pColor[2] = pLerpToColor[2];
	}
}

static void GetFogColorTransition( fogparams_t *pFogParams, float *pColorPrimary, float *pColorSecondary )
{
	if ( !pFogParams )
		return;

	if ( pFogParams->lerptime >= gpGlobals->curtime )
	{
		float flPercent = 1.0f - (( pFogParams->lerptime - gpGlobals->curtime ) / pFogParams->duration );

		float flPrimaryColorLerp[3] = { (float)pFogParams->colorPrimaryLerpTo.GetR(), (float)pFogParams->colorPrimaryLerpTo.GetG(), (float)pFogParams->colorPrimaryLerpTo.GetB() };
		float flSecondaryColorLerp[3] = { (float)pFogParams->colorSecondaryLerpTo.GetR(), (float)pFogParams->colorSecondaryLerpTo.GetG(), (float)pFogParams->colorSecondaryLerpTo.GetB() };

		CheckAndTransitionColor( flPercent, pColorPrimary, flPrimaryColorLerp );
		CheckAndTransitionColor( flPercent, pColorSecondary, flSecondaryColorLerp );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Returns the fog color to use in rendering the current frame.
//-----------------------------------------------------------------------------
#if defined( L4D2 )
extern ConVar fog_hdrcolorscale;
extern ConVar fog_hdrcolorscaleskybox;
extern ConVar r_clip3Dskyboxneartoworldfar;
extern ConVar r_clip3Dskyboxneartoworldfarfudge;
#if defined( _MSC_VER )
#pragma float_control( precise, on, push )
#endif
#endif
#if defined( L4D2 )
static void GetFogColor( fogparams_t *pFogParams, float *pColor, bool bIgnoreOverride = false, bool bIgnoreHDR = false )
#else
static void GetFogColor( fogparams_t *pFogParams, float *pColor )
#endif
{
#if defined( L4D2 )
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if ( !pbp || !pFogParams )
		return;
	const bool bOverride = fog_override.GetInt() != 0 && !bIgnoreOverride;
	float flHDRScale = pFogParams->HDRColorScale;
	if ( bOverride && fog_hdrcolorscale.GetFloat() != -1.0f )
		flHDRScale = fog_hdrcolorscale.GetFloat();
	pColor[0] = pColor[1] = pColor[2] = -1.0f;
	const char *pOverride = fog_color.GetString();
	if ( bOverride && pOverride )
		sscanf( pOverride, "%f %f %f", pColor, pColor + 1, pColor + 2 );
	if ( pColor[0] == -1.0f && pColor[1] == -1.0f && pColor[2] == -1.0f )
	{
		float flPrimary[3] = { (float)pFogParams->colorPrimary.GetR(), (float)pFogParams->colorPrimary.GetG(), (float)pFogParams->colorPrimary.GetB() };
		float flSecondary[3] = { (float)pFogParams->colorSecondary.GetR(), (float)pFogParams->colorSecondary.GetG(), (float)pFogParams->colorSecondary.GetB() };
		GetFogColorTransition( pFogParams, flPrimary, flSecondary );
		if ( pFogParams->blend )
		{
			Vector forward;
			pbp->EyeVectors( &forward, NULL, NULL );
			Vector direction = pFogParams->dirPrimary;
			TerrorPhysicsNormalize( direction );
			pFogParams->dirPrimary = direction;
			const float flBlend = ( forward.Dot( direction ) + 1.0f ) * 0.5f;
			for ( int i = 0; i < 3; ++i )
				pColor[i] = ( 1.0f - flBlend ) * flSecondary[i] + flBlend * flPrimary[i];
		}
		else
			VectorCopy( flPrimary, pColor );
	}
	if ( !bIgnoreHDR && g_pMaterialSystemHardwareConfig->GetHDRType() != HDR_TYPE_NONE )
		VectorScale( pColor, flHDRScale, pColor );
	VectorScale( pColor, 0.0039215688593685626983642578125f, pColor );
#else
	bool bUseOverride = false;

	const char *fogColorString = fog_color.GetString();
	if( fog_override.GetInt() && fogColorString )
	{
		sscanf( fogColorString, "%f%f%f", pColor, pColor+1, pColor+2 );

		bUseOverride = true;
		for ( int i = 0; i < 3; i++ )
		{
			if ( pColor[i] < 0 )
			{
				bUseOverride = false;
			}
		}
	}

	if ( !bUseOverride )
	{
		C_BasePlayer* pbp = C_BasePlayer::GetLocalPlayer();
		if ( !pbp || !pFogParams )
			return;

		float flPrimaryColor[3] = { (float)pFogParams->colorPrimary.GetR(), (float)pFogParams->colorPrimary.GetG(), (float)pFogParams->colorPrimary.GetB() };
		float flSecondaryColor[3] = { (float)pFogParams->colorSecondary.GetR(), (float)pFogParams->colorSecondary.GetG(), (float)pFogParams->colorSecondary.GetB() };

		GetFogColorTransition( pFogParams, flPrimaryColor, flSecondaryColor );

		if( pFogParams->blend )
		{
			//
			// Blend between two fog colors based on viewing angle.
			// The secondary fog color is at 180 degrees to the primary fog color.
			//
			Vector forward;
			pbp->EyeVectors( &forward, NULL, NULL );
			
			Vector vNormalized = pFogParams->dirPrimary;
			VectorNormalize( vNormalized );
			pFogParams->dirPrimary = vNormalized;

			float flBlendFactor = 0.5 * forward.Dot( pFogParams->dirPrimary ) + 0.5;

			// FIXME: convert to linear colorspace
			pColor[0] = flPrimaryColor[0] * flBlendFactor + flSecondaryColor[0] * ( 1 - flBlendFactor );
			pColor[1] = flPrimaryColor[1] * flBlendFactor + flSecondaryColor[1] * ( 1 - flBlendFactor );
			pColor[2] = flPrimaryColor[2] * flBlendFactor + flSecondaryColor[2] * ( 1 - flBlendFactor );
		}
		else
		{
			pColor[0] = flPrimaryColor[0];
			pColor[1] = flPrimaryColor[1];
			pColor[2] = flPrimaryColor[2];
		}
	}

	VectorScale( pColor, 1.0f / 255.0f, pColor );
#endif
}
#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif


#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( precise, on, push )
#if _MSC_VER >= 1933
#pragma fp_contract( off )
#endif
#endif
static float GetFogStart( fogparams_t *pFogParams )
{
#if defined( L4D2 )
	if ( !pFogParams )
		return 0.0f;
	if ( fog_override.GetInt() )
	{
		if ( fog_start.GetFloat() != -1.0f )
			return fog_start.GetFloat();
		return pFogParams->start;
	}
	if ( pFogParams->lerptime > gpGlobals->curtime && pFogParams->start != pFogParams->startLerpTo )
	{
		const float flPercent = 1.0f - ( ( pFogParams->lerptime - gpGlobals->curtime ) / pFogParams->duration );
		return flPercent * ( pFogParams->startLerpTo - pFogParams->start ) + pFogParams->start;
	}
	return pFogParams->start;
#else
	if( fog_override.GetInt() )
	{
		if( fog_start.GetInt() != -1 )
		{
			return fog_start.GetFloat();
		}
	}

	if ( !pFogParams )
		return 0.0f;

	if ( pFogParams->lerptime > gpGlobals->curtime )
	{
		if ( pFogParams->start != pFogParams->startLerpTo )
		{
			if ( pFogParams->lerptime > gpGlobals->curtime )
			{
				float flPercent = 1.0f - (( pFogParams->lerptime - gpGlobals->curtime ) / pFogParams->duration );

				return FLerp( pFogParams->start, pFogParams->startLerpTo, flPercent );
			}
			else
			{
				if ( pFogParams->start != pFogParams->startLerpTo )
				{
					pFogParams->start = pFogParams->startLerpTo;
				}
			}
		}
	}

	return pFogParams->start;
#endif
}
#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif

#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( precise, on, push )
#endif
static float GetFogEnd( fogparams_t *pFogParams )
{
#if defined( L4D2 )
	if ( !pFogParams )
		return 0.0f;
	if ( fog_override.GetInt() )
	{
		if ( fog_end.GetFloat() != -1.0f )
			return fog_end.GetFloat();
		return pFogParams->end;
	}
	if ( pFogParams->lerptime > gpGlobals->curtime && pFogParams->end != pFogParams->endLerpTo )
	{
		const float flPercent = 1.0f - ( ( pFogParams->lerptime - gpGlobals->curtime ) / pFogParams->duration );
		return flPercent * ( pFogParams->endLerpTo - pFogParams->end ) + pFogParams->end;
	}
	return pFogParams->end;
#else
	if( fog_override.GetInt() )
	{
		if( fog_end.GetInt() != -1 )
		{
			return fog_end.GetFloat();
		}
	}

	if ( !pFogParams )
		return 0.0f;

	if ( pFogParams->lerptime > gpGlobals->curtime )
	{
		if ( pFogParams->end != pFogParams->endLerpTo )
		{
			if ( pFogParams->lerptime > gpGlobals->curtime )
			{
				float flPercent = 1.0f - (( pFogParams->lerptime - gpGlobals->curtime ) / pFogParams->duration );

				return FLerp( pFogParams->end, pFogParams->endLerpTo, flPercent );
			}
			else
			{
				if ( pFogParams->end != pFogParams->endLerpTo )
				{
					pFogParams->end = pFogParams->endLerpTo;
				}
			}
		}
	}

	return pFogParams->end;
#endif
}
#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif

static bool GetFogEnable( fogparams_t *pFogParams )
{
	if ( cl_leveloverview.GetFloat() > 0 )
		return false;

	// Ask the clientmode
	if ( g_pClientMode->ShouldDrawFog() == false )
		return false;

	if( fog_override.GetInt() )
#if defined( L4D2 )
		return fog_enable.GetBool();
#else
	{
		if ( fog_enable.GetInt() != -1 )
		{
			return fog_enable.GetBool();
		}
	}
#endif


	if ( pFogParams )
		return pFogParams->enable != false;

	return false;

}


#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( precise, on, push )
#if _MSC_VER >= 1933
#pragma fp_contract( off )
#endif
#endif
static float GetFogMaxDensity( fogparams_t *pFogParams )
{
	if ( cl_leveloverview.GetFloat() > 0 )
		return 1.0f;

	// Ask the clientmode
	if ( !g_pClientMode->ShouldDrawFog() )
		return 1.0f;

#if defined( L4D2 )
	if ( !pFogParams )
		return 1.0f;
	if ( fog_override.GetInt() )
	{
		if ( fog_maxdensity.GetFloat() != -1.0f )
			return fog_maxdensity.GetFloat();
		return pFogParams->maxdensity;
	}
	if ( pFogParams->lerptime > gpGlobals->curtime && pFogParams->maxdensity != pFogParams->maxdensityLerpTo )
	{
		const float fraction = 1.0f - ( ( pFogParams->lerptime - gpGlobals->curtime ) / pFogParams->duration );
		return ( pFogParams->maxdensityLerpTo - pFogParams->maxdensity ) * fraction + pFogParams->maxdensity;
	}
	return pFogParams->maxdensity;
#else
	if ( fog_override.GetInt() )
	{
		if ( fog_maxdensity.GetInt() != -1 )
			return fog_maxdensity.GetFloat();
	}
	
	if ( !pFogParams )
		return 1.0f;

	return pFogParams->maxdensity;
#endif
}

#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif

static float GetFogRadial( fogparams_t *pFogParams )
{
	if ( cl_leveloverview.GetFloat() > 0 )
		return false;

	// Ask the clientmode
	if ( !g_pClientMode->ShouldDrawFog() )
		return false;

	if ( fog_override.GetInt() )
	{
		if ( fog_radial.GetInt() != -1 )
			return fog_radial.GetBool();
	}
	
	if ( !pFogParams )
		return false;

	return pFogParams->radial;
}


//-----------------------------------------------------------------------------
// Purpose: Returns the skybox fog color to use in rendering the current frame.
//-----------------------------------------------------------------------------
#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( precise, on, push )
#endif
#if defined( L4D2 )
static void GetSkyboxFogColor( float *pColor, bool bIgnoreOverride = false, bool bIgnoreHDR = false )
#else
static void GetSkyboxFogColor( float *pColor )
#endif
{			   
#if defined( L4D2 )
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if ( !pbp )
		return;
	fogparams_t &fog = pbp->m_Local.m_skybox3d.fog;
	const bool bOverride = fog_override.GetInt() != 0 && !bIgnoreOverride;
	float flHDRScale = fog.HDRColorScale;
	if ( bOverride && fog_hdrcolorscaleskybox.GetFloat() != -1.0f )
		flHDRScale = fog_hdrcolorscaleskybox.GetFloat();
	pColor[0] = pColor[1] = pColor[2] = -1.0f;
	const char *pOverride = fog_colorskybox.GetString();
	if ( bOverride && pOverride )
		sscanf( pOverride, "%f %f %f", pColor, pColor + 1, pColor + 2 );
	if ( pColor[0] == -1.0f && pColor[1] == -1.0f && pColor[2] == -1.0f )
	{
		if ( fog.blend )
		{
			Vector forward;
			pbp->EyeVectors( &forward, NULL, NULL );
			Vector direction = fog.dirPrimary;
			TerrorPhysicsNormalize( direction );
			fog.dirPrimary = direction;
			const float flBlend = ( forward.Dot( direction ) + 1.0f ) * 0.5f;
			pColor[0] = (float)fog.colorSecondary.GetR() * ( 1.0f - flBlend ) + (float)fog.colorPrimary.GetR() * flBlend;
			pColor[1] = (float)fog.colorSecondary.GetG() * ( 1.0f - flBlend ) + (float)fog.colorPrimary.GetG() * flBlend;
			pColor[2] = (float)fog.colorSecondary.GetB() * ( 1.0f - flBlend ) + (float)fog.colorPrimary.GetB() * flBlend;
		}
		else
		{
			pColor[0] = (float)fog.colorPrimary.GetR();
			pColor[1] = (float)fog.colorPrimary.GetG();
			pColor[2] = (float)fog.colorPrimary.GetB();
		}
	}
	if ( !bIgnoreHDR && g_pMaterialSystemHardwareConfig->GetHDRType() != HDR_TYPE_NONE )
		VectorScale( pColor, flHDRScale, pColor );
	VectorScale( pColor, 0.0039215688593685626983642578125f, pColor );
#else
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if( !pbp )
	{
		return;
	}
	CPlayerLocalData	*local		= &pbp->m_Local;

	bool bUseOverride = false;

	const char *fogColorString = fog_colorskybox.GetString();
	if ( fog_override.GetInt() && fogColorString )
	{
		sscanf( fogColorString, "%f%f%f", pColor, pColor + 1, pColor + 2 );

		bUseOverride = true;
		for ( int i = 0; i < 3; i++ )
		{
			if ( pColor[i] < 0 )
			{
				bUseOverride = false;
			}
		}
	}

	if ( !bUseOverride )
	{
		if( local->m_skybox3d.fog.blend )
		{
			//
			// Blend between two fog colors based on viewing angle.
			// The secondary fog color is at 180 degrees to the primary fog color.
			//
			Vector forward;
			pbp->EyeVectors( &forward, NULL, NULL );

			Vector vNormalized = local->m_skybox3d.fog.dirPrimary;
			VectorNormalize( vNormalized );
			local->m_skybox3d.fog.dirPrimary = vNormalized;

			float flBlendFactor = 0.5 * forward.Dot( local->m_skybox3d.fog.dirPrimary ) + 0.5;
						 
			// FIXME: convert to linear colorspace
			pColor[0] = local->m_skybox3d.fog.colorPrimary.GetR() * flBlendFactor + local->m_skybox3d.fog.colorSecondary.GetR() * ( 1 - flBlendFactor );
			pColor[1] = local->m_skybox3d.fog.colorPrimary.GetG() * flBlendFactor + local->m_skybox3d.fog.colorSecondary.GetG() * ( 1 - flBlendFactor );
			pColor[2] = local->m_skybox3d.fog.colorPrimary.GetB() * flBlendFactor + local->m_skybox3d.fog.colorSecondary.GetB() * ( 1 - flBlendFactor );
		}
		else
		{
			pColor[0] = local->m_skybox3d.fog.colorPrimary.GetR();
			pColor[1] = local->m_skybox3d.fog.colorPrimary.GetG();
			pColor[2] = local->m_skybox3d.fog.colorPrimary.GetB();
		}
	}

	VectorScale( pColor, 1.0f / 255.0f, pColor );
#endif
}
#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif


#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( precise, on, push )
#if _MSC_VER >= 1933
#pragma fp_contract( off )
#endif
#endif
static float GetSkyboxFogStart( void )
{
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if( !pbp )
	{
		return 0.0f;
	}
	CPlayerLocalData	*local		= &pbp->m_Local;

	if( fog_override.GetInt() )
	{
#if defined( L4D2 )
		if ( fog_startskybox.GetFloat() != -1.0f )
#else
		if ( fog_startskybox.GetInt() != -1 )
#endif
		{
			return fog_startskybox.GetFloat();
		}
	}

	return local->m_skybox3d.fog.start;
}

#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif

#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( precise, on, push )
#if _MSC_VER >= 1933
#pragma fp_contract( off )
#endif
#endif
static float GetSkyboxFogEnd( void )
{
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if( !pbp )
	{
		return 0.0f;
	}
	CPlayerLocalData	*local		= &pbp->m_Local;

	if( fog_override.GetInt() )
	{
#if defined( L4D2 )
		if ( fog_endskybox.GetFloat() != -1.0f )
#else
		if ( fog_endskybox.GetInt() != -1 )
#endif
		{
			return fog_endskybox.GetFloat();
		}
	}

	return local->m_skybox3d.fog.end;
}


#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif

#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( precise, on, push )
#if _MSC_VER >= 1933
#pragma fp_contract( off )
#endif
#endif
static float GetSkyboxFogMaxDensity()
{
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if ( !pbp )
		return 1.0f;

	CPlayerLocalData *local = &pbp->m_Local;

	if ( cl_leveloverview.GetFloat() > 0 )
		return 1.0f;

	// Ask the clientmode
	if ( !g_pClientMode->ShouldDrawFog() )
		return 1.0f;

	if ( fog_override.GetInt() )
	{
#if defined( L4D2 )
		if ( fog_maxdensityskybox.GetFloat() != -1.0f )
#else
		if ( fog_maxdensityskybox.GetInt() != -1 )
#endif
		{
			return fog_maxdensityskybox.GetFloat();
		}
	}

	return local->m_skybox3d.fog.maxdensity;
}

#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif

static bool GetSkyboxFogRadial()
{
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if ( !pbp )
		return false;

	CPlayerLocalData *local = &pbp->m_Local;

	if ( cl_leveloverview.GetFloat() > 0 )
		return false;

	// Ask the clientmode
	if ( !g_pClientMode->ShouldDrawFog() )
		return false;

	if ( fog_override.GetInt() )
	{
		if ( fog_radialskybox.GetInt() != -1 )
		{
			return fog_radialskybox.GetBool();
		}
	}

	return local->m_skybox3d.fog.radial;
}



void CViewRender::DisableFog( void )
{
	VPROF("CViewRander::DisableFog()");

	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->FogMode( MATERIAL_FOG_NONE );
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
void CViewRender::SetupVis( const CViewSetup& viewRender, unsigned int &visFlags, ViewCustomVisibility_t *pCustomVisibility )
{
	VPROF( "CViewRender::SetupVis" );
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	if ( pCustomVisibility && pCustomVisibility->m_nNumVisOrigins )
	{
		// Pass array or vis origins to merge
		render->ViewSetupVisEx( ShouldForceNoVis(), pCustomVisibility->m_nNumVisOrigins, pCustomVisibility->m_rgVisOrigins, visFlags );
	}
	else
	{
		// Use render origin as vis origin by default
		render->ViewSetupVisEx( ShouldForceNoVis(), 1, &viewRender.origin, visFlags );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Renders voice feedback and other sprites attached to players
// Input  : none
//-----------------------------------------------------------------------------
void CViewRender::RenderPlayerSprites()
{
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	GetClientVoiceMgr()->DrawHeadLabels();
}

//-----------------------------------------------------------------------------
// Sets up, cleans up the main 3D view
//-----------------------------------------------------------------------------
void CViewRender::SetupMain3DView( const CViewSetup &viewRender, int &nClearFlags )
{
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	// FIXME: I really want these fields removed from CViewSetup 
	// and passed in as independent flags
	// Clear the color here if requested.

	int nDepthStencilFlags = nClearFlags & ( VIEW_CLEAR_DEPTH | VIEW_CLEAR_STENCIL );
	nClearFlags &= ~( nDepthStencilFlags ); // Clear these flags
	if ( nClearFlags & VIEW_CLEAR_COLOR )
	{
		nClearFlags |= nDepthStencilFlags; // Add them back in if we're clearing color
	}

	// If we are using HDR, we render to the HDR full frame buffer texture
	// instead of whatever was previously the render target
	if( g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_FLOAT )
	{
		render->Push3DView( viewRender, nClearFlags, GetFullFrameFrameBufferTexture( 0 ), GetFrustum() );
	}
	else
	{
		ITexture *pRTColor = NULL;
		ITexture *pRTDepth = NULL;
#if !defined( L4D2 )
		if( viewRender.m_eStereoEye != STEREO_EYE_MONO )
		{
			pRTColor = g_pSourceVR->GetRenderTarget( (ISourceVirtualReality::VREye)(viewRender.m_eStereoEye-1), ISourceVirtualReality::RT_Color );
			pRTDepth = g_pSourceVR->GetRenderTarget( (ISourceVirtualReality::VREye)(viewRender.m_eStereoEye-1), ISourceVirtualReality::RT_Depth );
		}
#endif

		render->Push3DView( viewRender, nClearFlags, pRTColor, GetFrustum(), pRTDepth );
	}

	// If we didn't clear the depth here, we'll need to clear it later
	nClearFlags ^= nDepthStencilFlags; // Toggle these bits
	if ( nClearFlags & VIEW_CLEAR_COLOR )
	{
		// If we cleared the color here, we don't need to clear it later
		nClearFlags &= ~( VIEW_CLEAR_COLOR | VIEW_CLEAR_FULL_TARGET );
	}
}

void CViewRender::CleanupMain3DView( const CViewSetup &viewRender )
{
	render->PopView( GetFrustum() );
}


//-----------------------------------------------------------------------------
// Queues up an overlay rendering
//-----------------------------------------------------------------------------
void CViewRender::QueueOverlayRenderView( const CViewSetup &viewRender, int nClearFlags, int whatToDraw )
{
	// Can't have 2 in a single scene
	Assert( !m_bDrawOverlay );

    m_bDrawOverlay = true;
	m_OverlayViewSetup = viewRender;
	m_OverlayClearFlags = nClearFlags;
	m_OverlayDrawFlags = whatToDraw;
}

//-----------------------------------------------------------------------------
// Purpose: Force the view to freeze on the next frame for the specified time
//-----------------------------------------------------------------------------
void CViewRender::FreezeFrame( float flFreezeTime )
{
	if ( flFreezeTime == 0 )
	{
		m_flFreezeFrameUntil = 0;
		for( int i=0; i < STEREO_EYE_MAX; i++ )
		{
			m_rbTakeFreezeFrame[ i ] = false;
		}
	}
	else
	{
		if ( m_flFreezeFrameUntil > gpGlobals->curtime )
		{
			m_flFreezeFrameUntil += flFreezeTime;
		}
		else
		{
			m_flFreezeFrameUntil = gpGlobals->curtime + flFreezeTime;
			for( int i=GetFirstEye(); i <= GetLastEye(); i++ )
			{
				m_rbTakeFreezeFrame[ i ] = true;
			}
		}
	}
}

const char *COM_GetModDirectory();


//-----------------------------------------------------------------------------
// Purpose: This renders the entire 3D view and the in-game hud/viewmodel
// Input  : &view - 
//			whatToDraw - 
//-----------------------------------------------------------------------------
// This renders the entire 3D view.
void CViewRender::RenderView( const CViewSetup &viewRender, int nClearFlags, int whatToDraw )
{
	// Special/intro/frozen views must never inherit a previous main view's depth-prepass result.
	m_bViewModelDepthInScene = false;
	m_UnderWaterOverlayMaterial.Shutdown();					// underwater view will set

	m_CurrentView = viewRender;
	// Set when the upscaler reconstructed a scaled main view at its unscaled size (no viewport stretch afterwards).
	bool bTemporalUpscaled = false;

	C_BaseAnimating::AutoAllowBoneAccess boneaccess( true, true );
	VPROF( "CViewRender::RenderView" );
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	// Don't want TF2 running less than DX 8
	if ( g_pMaterialSystemHardwareConfig->GetDXSupportLevel() < 80 )
	{
		// We know they were running at least 8.0 when the game started...we check the 
		// value in ClientDLL_Init()...so they must be messing with their DirectX settings.
		if ( ( Q_stricmp( COM_GetModDirectory(), "tf" ) == 0 ) || ( Q_stricmp( COM_GetModDirectory(), "tf_beta" ) == 0 ) )
		{
			static bool bFirstTime = true;
			if ( bFirstTime )
			{
				bFirstTime = false;
				Msg( "This game has a minimum requirement of DirectX 8.0 to run properly.\n" );
			}
			return;
		}
	}

#if defined( L4D2 )
{
	MDLCACHE_CRITICAL_SECTION();
	ClientWeaponList_t &weapons = GetClientWeaponList();
	for ( unsigned short i = weapons.Head(); i != weapons.InvalidIndex(); i = weapons.Next( i ) )
	{
		C_BaseCombatWeapon *weapon = weapons[i];
		if ( !weapon->IsDormant() ) weapon->EnsureCorrectRenderingModel();
		// Native NEXT is resolved AFTER model callbacks; do not pre-cache it,
		// snapshot/copy the list, reject NULL entries or add a second pass.
	}
}
#endif

	CMatRenderContextPtr pRenderContext( materials );
	ITexture *saveRenderTarget = pRenderContext->GetRenderTarget();
	pRenderContext.SafeRelease(); // don't want to hold for long periods in case in a locking active share thread mode

	if ( !m_rbTakeFreezeFrame[viewRender.m_eStereoEye ] && m_flFreezeFrameUntil > gpGlobals->curtime )
	{
		CRefPtr<CFreezeFrameView> pFreezeFrameView = new CFreezeFrameView( this );
		pFreezeFrameView->Setup( viewRender );
		AddViewToScene( pFreezeFrameView );

		g_bRenderingView = true;
		s_bCanAccessCurrentView = true;
	}
	else
	{
		g_flFreezeFlash = 0.0f;

		g_pClientShadowMgr->AdvanceFrame();
		const CViewSetup *pHybridPlayerView = GetPlayerViewSetup();
		ShadowMapsDX12_PrepareMainView( pHybridPlayerView ? *pHybridPlayerView : viewRender );

	#ifdef USE_MONITORS
		if ( cl_drawmonitors.GetBool() && 
			( g_pMaterialSystemHardwareConfig->GetDXSupportLevel() >= 70 ) &&
			( ( whatToDraw & RENDERVIEW_SUPPRESSMONITORRENDERING ) == 0 ) )
		{
			CViewSetup viewMiddle = GetView( STEREO_EYE_MONO );
			DrawMonitors( viewMiddle );	
		}
	#endif

		g_bRenderingView = true;

		// Must be first 
		render->SceneBegin();

		pRenderContext.GetFrom( materials );
		static auto *const nativeSystem = static_cast<IMaterialSystemDX12 *>(
			materials->QueryInterface( MATERIALSYSTEM_DX12_INTERFACE_VERSION ) );
		if ( nativeSystem )
			nativeSystem->QueryRenderContext( pRenderContext, MATRENDERCONTEXT_DX12_INTERFACE_VERSION )->BeginSceneView();
		// The native integer-HDR capture sets an exposure bracket before each view and divides by it
		// when merging the readbacks. Don't replace it with the player camera's exposure.
		const bool bDX12HDRCubemap = building_cubemaps.GetBool() && ScreenSpaceDX12_Available() &&
			g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_INTEGER;
		if ( !bDX12HDRCubemap )
		{
#if defined( L4D2 )
			Terror_ApplyToneMapping( pRenderContext );
#else
			pRenderContext->TurnOnToneMapping();
#endif
		}
		// Native-AA latch for this RenderView: the mode (or 0) is submitted before the skybox and every 3D draw, so
		// monitor/intro/loading/stereo/render-target views never leave a provider armed for later draws.
		const bool bMainTemporalViewEligible = UpscalerDX12_Enabled() && viewRender.m_eStereoEye == STEREO_EYE_MONO &&
			!building_cubemaps.GetBool() && viewRender.m_bDoBloomAndToneMapping && saveRenderTarget == NULL &&
			!g_pIntroData && !engine->IsDrawingLoadingImage();
		UpscalerDX12_BeginFrame( pRenderContext, bMainTemporalViewEligible, viewRender );
		// Frame generation: the same main-view gate, minus paused/menu/background-map frames, which keep the provider
		// selected but present in pass-through (the interpolators must not see static or UI-only frames).
		const bool bFrameGenEligible = FrameGenDX12_Enabled() && viewRender.m_eStereoEye == STEREO_EYE_MONO &&
			!building_cubemaps.GetBool() && viewRender.m_bDoBloomAndToneMapping && saveRenderTarget == NULL &&
			!g_pIntroData && !engine->IsDrawingLoadingImage() && !engine->IsPaused() && !engine->IsLevelMainMenuBackground() &&
			!enginevgui->IsGameUIVisible();
		FrameGenDX12_BeginFrame( pRenderContext, bFrameGenEligible );
		const bool bDoMotionBlur = !building_cubemaps.GetBool() && viewRender.m_bDoBloomAndToneMapping && !PostProcessDX12_BodycamActive();
		static ConVarRef mat_motion_blur_enabled( "mat_motion_blur_enabled" );
		const bool bMotionBlurAllowed = bDoMotionBlur && mat_motion_blur_enabled.GetInt() && g_pMaterialSystemHardwareConfig->GetDXSupportLevel() >= 90;
		MotionVectorsDX12_BeginFrame( bMotionBlurAllowed && viewRender.m_eStereoEye == STEREO_EYE_MONO );
		pRenderContext.SafeRelease();

		// clear happens here probably
		SetupMain3DView( viewRender, nClearFlags );
			 	  
		bool bDrew3dSkybox = false;
		SkyboxVisibility_t nSkyboxVisible = SKYBOX_NOT_VISIBLE;
		const bool bViewInSolid = enginetrace->GetPointContents( viewRender.origin ) == CONTENTS_SOLID;

#if defined( L4D2 )
		// C1D6D80: determine water BEFORE selecting/drawing the sky view.
		VisibleFogVolumeInfo_t skyFogVolumeInfo;
		render->GetVisibleFogVolume( viewRender.origin, &skyFogVolumeInfo );
		WaterRenderInfo_t skyWaterInfo;
		DetermineWaterRenderInfo( skyFogVolumeInfo, skyWaterInfo );
#endif
		// Keep auxiliary/water views on the sky-first path: their refraction/fog scene must already contain the sky.
		bool bDeferSkybox = ScreenSpaceDX12_Available() && viewRender.m_eStereoEye == STEREO_EYE_MONO &&
			!building_cubemaps.GetBool() && !g_pIntroData && saveRenderTarget == NULL && !bViewInSolid &&
			g_pMaterialSystemHardwareConfig->GetHDRType() != HDR_TYPE_FLOAT;
#ifdef PORTAL
		bDeferSkybox = false; // Portal recursion owns the stencil/depth partition.
#endif
		if ( bDeferSkybox )
		{
			VisibleFogVolumeInfo_t fogInfo;
			render->GetVisibleFogVolume( viewRender.origin, &fogInfo );
			cplane_t glassPlane;
			bDeferSkybox = fogInfo.m_nVisibleFogVolume == -1 && !IsReflectiveGlassInView( viewRender, glassPlane );
		}
		CRendering3dView *pSavedDeferredSkybox = m_pDeferredSkybox;
		m_pDeferredSkybox = NULL;
#if defined( L4D2 )
		// A sky reflected in visible water keeps the sky-first path; deferral already requires no visible water.
		CRefPtr<CSkyboxView> pSkyView;
		if ( skyWaterInfo.m_bReflectSkyboxOnly )
		{
			CAboveWaterSkyboxView *pAboveWaterSkyView = new CAboveWaterSkyboxView( this );
			pSkyView = pAboveWaterSkyView;
			bDrew3dSkybox = pAboveWaterSkyView->Setup( viewRender, &nClearFlags, &nSkyboxVisible, skyFogVolumeInfo );
		}
		else
		{
			pSkyView = new CSkyboxView( this );
			bDrew3dSkybox = pSkyView->Setup( viewRender, &nClearFlags, &nSkyboxVisible, bDeferSkybox );
		}
		if ( bDrew3dSkybox )
#else
		CRefPtr<CSkyboxView> pSkyView = new CSkyboxView( this );
		if ( ( bDrew3dSkybox = pSkyView->Setup( viewRender, &nClearFlags, &nSkyboxVisible, bDeferSkybox ) ) != false )
#endif
		{
			if ( bDeferSkybox )
				m_pDeferredSkybox = pSkyView;
			else
				AddViewToScene( pSkyView );
		}

		// Force it to clear the framebuffer if they're in solid space.
		if ( ( nClearFlags & VIEW_CLEAR_COLOR ) == 0 )
		{
			if ( bViewInSolid )
			{
				nClearFlags |= VIEW_CLEAR_COLOR;
			}
		}

		// Render world and all entities, particles, etc.
		if( !g_pIntroData )
		{
			ViewDrawScene( bDrew3dSkybox, nSkyboxVisible, viewRender, nClearFlags, VIEW_MAIN, whatToDraw & RENDERVIEW_DRAWVIEWMODEL
#if defined( L4D2 )
				, 0, NULL, &skyFogVolumeInfo, &skyWaterInfo
#endif
				);
		}
		else
		{
			ViewDrawScene_Intro( viewRender, nClearFlags, *g_pIntroData );
		}
		m_pDeferredSkybox = pSavedDeferredSkybox;

		// We can still use the 'current view' stuff set up in ViewDrawScene
		s_bCanAccessCurrentView = true;


		engine->DrawPortals();

		DisableFog();

		// Finish scene
		render->SceneEnd();

		// Draw lightsources if enabled
		render->DrawLights();

		RenderPlayerSprites();

#if defined( L4D2 )
		// Native C1D742C: before motion blur, independent of bloom/tone-map flag.
		if ( !building_cubemaps.GetBool() && Terror_IsDepthOfFieldEnabled( view->GetViewSetup() ) )
			Terror_DrawDepthOfField( viewRender );
#endif

		// Image-space motion blur. The legacy camera-angle blur keeps its original point in the frame. The DX12
		// velocity blur runs after DrawViewModels instead, so both the colour and the velocity buffers it reads
		// already contain the opaque viewmodel.
		const bool bDX12VelocityBlur = MotionVectorsDX12_Enabled();
		if ( bMotionBlurAllowed && !bDX12VelocityBlur )
		{
			pRenderContext.GetFrom( materials );
			{
				PIXEVENT( pRenderContext, "DoImageSpaceMotionBlur" );
				DoImageSpaceMotionBlur( viewRender, viewRender.x, viewRender.y, viewRender.width, viewRender.height );
			}
			pRenderContext.SafeRelease();
		}

#if !defined( L4D2 )
		GetClientModeNormal()->DoPostScreenSpaceEffects( &viewRender );
#endif

		// Now actually draw the viewmodel
		DrawViewModels( viewRender, whatToDraw & RENDERVIEW_DRAWVIEWMODEL );

		// The temporal upscaler runs on the complete opaque+viewmodel scene, before velocity blur and every overlay/post pass.
		// MotionVectorsDX12_FrameValid only drives the reset: the backend decides -3/-5 itself.
		if ( bMainTemporalViewEligible )
		{
			pRenderContext.GetFrom( materials );
			PostProcessDX12_SetUpscalerOutput( pRenderContext );
			bTemporalUpscaled = UpscalerDX12_Dispatch( pRenderContext, viewRender, !MotionVectorsDX12_FrameValid( NULL ) );
			pRenderContext.SafeRelease();
		}
		pRenderContext.GetFrom( materials );
		pRenderContext->BeginPIXEvent( PIX_VALVE_ORANGE, "Output post" );
		pRenderContext.SafeRelease();

		// A scaled main view now holds the full-size reconstruction: velocity blur, overlays, post-processing and frame
		// generation run on the unscaled viewport. viewRender keeps the 3D render size (the valid motion-vector region).
		CViewSetup viewPost = viewRender;
		if ( bTemporalUpscaled )
		{
			viewPost.x = viewRender.m_nUnscaledX;
			viewPost.y = viewRender.m_nUnscaledY;
			viewPost.width = viewRender.m_nUnscaledWidth;
			viewPost.height = viewRender.m_nUnscaledHeight;
			m_CurrentView = viewPost;
			pRenderContext.GetFrom( materials );
			pRenderContext->Viewport( viewPost.x, viewPost.y, viewPost.width, viewPost.height );
			pRenderContext.SafeRelease();
		}

		PostMotionDX12_t postMotion = {};
		bool cleanTemporalOutput = bTemporalUpscaled && !m_ScreenOverlayMaterial && !m_UnderWaterOverlayMaterial &&
			!m_bDrawOverlay && g_SmokeFogOverlayAlpha == 0.f;
		if ( bMotionBlurAllowed && bDX12VelocityBlur )
		{
			pRenderContext.GetFrom( materials );
			// An overlay must not be swept by the scene's velocities. Preserve
			// the standalone blur whenever anything composites between the passes.
			if ( !bMainTemporalViewEligible || UpscalerDX12_Status() <= 0 || m_ScreenOverlayMaterial || m_UnderWaterOverlayMaterial ||
				g_SmokeFogOverlayAlpha != 0.f ||
				!PreparePostMotionDX12( viewRender, viewPost.x, viewPost.y, viewPost.width, viewPost.height, postMotion ) )
			{
				PIXEVENT( pRenderContext, "DoImageSpaceMotionBlur" );
				cleanTemporalOutput = false;
				DoImageSpaceMotionBlur( viewRender, viewPost.x, viewPost.y, viewPost.width, viewPost.height );
			}
			pRenderContext.SafeRelease();
		}
		postMotion.cleanTemporalOutput = cleanTemporalOutput;

		DrawUnderwaterOverlay();

		PixelVisibility_EndScene();

		// Draw fade over entire screen if needed
		byte color[4];
		bool blend;
		vieweffects->GetFadeParams( &color[0], &color[1], &color[2], &color[3], &blend );
#if defined( L4D2 )
		Terror_SetEnginePostFade( color, blend );
#endif

		// Draw an overlay to make it even harder to see inside smoke particle systems.
		DrawSmokeFogOverlay();

		// Overlay screen fade on entire screen
#if !defined( L4D2 )
		IMaterial* pMaterial = blend ? m_ModulateSingleColor : m_TranslucentSingleColor;
		render->ViewDrawFade( color, pMaterial );
#endif
		PerformScreenOverlay( viewPost.x, viewPost.y, viewPost.width, viewPost.height );

		// Prevent sound stutter if going slow
		engine->Sound_ExtraUpdate();	
	
#if defined( L4D2 )
		// Native resets the context and ShaderAPI before engine post-processing.
		if ( g_pMaterialSystemHardwareConfig->GetHDRType() != HDR_TYPE_NONE )
		{
			pRenderContext.GetFrom( materials );
			pRenderContext->ResetToneMappingScale( 1.0f );
			pRenderContext.SafeRelease();
		}
#endif

		if ( !building_cubemaps.GetBool() && viewPost.m_bDoBloomAndToneMapping )
		{
			pRenderContext.GetFrom( materials );
			{
				PIXEVENT( pRenderContext, "DoEnginePostProcessing" );

				bool bFlashlightIsOn = false;
				C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
				if ( pLocal )
				{
					bFlashlightIsOn = pLocal->IsEffectActive( EF_DIMLIGHT );
				}
				DoEnginePostProcessing( viewPost.x, viewPost.y, viewPost.width, viewPost.height, bFlashlightIsOn, false, postMotion );
			}
			pRenderContext.SafeRelease();
		}

		// And here are the screen-space effects

		if ( IsPC() )
		{
			tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "GrabPreColorCorrectedFrame" );

			// Grab the pre-color corrected frame for editing purposes
			engine->GrabPreColorCorrectedFrame( viewPost.x, viewPost.y, viewPost.width, viewPost.height );
		}

		PerformScreenSpaceEffects( 0, 0, viewPost.width, viewPost.height );

		// Frame generation reads the finished 3D image from the back buffer: this is the last point before the HUD
		// and VGUI draw over it (Push2DView below). The reset follows the motion-vector history like the upscaler.
		if ( bFrameGenEligible )
		{
			pRenderContext.GetFrom( materials );
			FrameGenDX12_Dispatch( pRenderContext, viewPost, !MotionVectorsDX12_FrameValid( NULL ) );
			pRenderContext.SafeRelease();
		}

#if defined( L4D2 )
		pRenderContext.GetFrom( materials );
		pRenderContext->BeginPIXEvent( PIX_VALVE_ORANGE, "Client post effects" );
		pRenderContext.SafeRelease();
		GetClientModeNormal()->DoPostScreenSpaceEffects( &viewRender );
		pRenderContext.GetFrom( materials );
		pRenderContext->EndPIXEvent();
		pRenderContext.SafeRelease();
#else
		if ( g_pMaterialSystemHardwareConfig->GetHDRType() == HDR_TYPE_INTEGER )
		{
			pRenderContext.GetFrom( materials );
			pRenderContext->SetToneMappingScaleLinear(Vector(1,1,1));
			pRenderContext.SafeRelease();
		}
#endif

		CleanupMain3DView( viewRender );
		pRenderContext.GetFrom( materials );
		pRenderContext->EndPIXEvent();
		pRenderContext.SafeRelease();

		if ( m_rbTakeFreezeFrame[viewRender.m_eStereoEye ] )
		{
			Rect_t rect;
			rect.x = viewPost.x;
			rect.y = viewPost.y;
			rect.width = viewPost.width;
			rect.height = viewPost.height;

			pRenderContext = materials->GetRenderContext();
			if ( IsX360() )
			{
				// 360 doesn't create the Fullscreen texture
				pRenderContext->CopyRenderTargetToTextureEx( GetFullFrameFrameBufferTexture( 1 ), 0, &rect, &rect );
			}
			else
			{
				pRenderContext->CopyRenderTargetToTextureEx( GetFullscreenTexture(), 0, &rect, &rect );
			}
			pRenderContext.SafeRelease();
			m_rbTakeFreezeFrame[viewRender.m_eStereoEye ] = false;
		}

		pRenderContext = materials->GetRenderContext();
		if ( nativeSystem )
			nativeSystem->QueryRenderContext( pRenderContext, MATRENDERCONTEXT_DX12_INTERFACE_VERSION )->EndSceneView();
		pRenderContext->SetRenderTarget( saveRenderTarget );
		pRenderContext.SafeRelease();

		// Draw the overlay
		if ( m_bDrawOverlay )
		{	   
			tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "DrawOverlay" );

			// This allows us to be ok if there are nested overlay views
			CViewSetup currentView = m_CurrentView;
			CViewSetup tempView = m_OverlayViewSetup;
			tempView.fov = ScaleFOVByWidthRatio( tempView.fov, tempView.m_flAspectRatio / ( 4.0f / 3.0f ) );
			tempView.m_bDoBloomAndToneMapping = false;	// FIXME: Hack to get Mark up and running
			m_bDrawOverlay = false;
			RenderView( tempView, m_OverlayClearFlags, m_OverlayDrawFlags );
			m_CurrentView = currentView;
		}

	}

	// A scaled view the upscaler did not reconstruct (mat_viewportscale, or r_upscaler_scale on an ineligible view) is
	// stretched back to the unscaled viewport.
	const bool bViewScaled = viewRender.width != viewRender.m_nUnscaledWidth || viewRender.height != viewRender.m_nUnscaledHeight;
	if ( !bTemporalUpscaled && bViewScaled && ( UpscalerDX12_RenderScale() < 1.0f || ( mat_viewportupscale.GetBool() && mat_viewportscale.GetFloat() < 1.0f ) ) )
	{
		CMatRenderContextPtr pRenderContextUpscale( materials );

		ITexture	*pFullFrameFB1 = materials->FindTexture( "_rt_FullFrameFB1", TEXTURE_GROUP_RENDER_TARGET );
		IMaterial	*pCopyMaterial = materials->FindMaterial( "dev/upscale", TEXTURE_GROUP_OTHER );
		pCopyMaterial->IncrementReferenceCount();

		Rect_t	DownscaleRect, UpscaleRect;

		DownscaleRect.x = viewRender.x;
		DownscaleRect.y = viewRender.y;
		DownscaleRect.width = viewRender.width;
		DownscaleRect.height = viewRender.height;

		UpscaleRect.x = viewRender.m_nUnscaledX;
		UpscaleRect.y = viewRender.m_nUnscaledY;
		UpscaleRect.width = viewRender.m_nUnscaledWidth;
		UpscaleRect.height = viewRender.m_nUnscaledHeight;

		pRenderContextUpscale->CopyRenderTargetToTextureEx( pFullFrameFB1, 0, &DownscaleRect, &DownscaleRect );
		pRenderContextUpscale->DrawScreenSpaceRectangle( pCopyMaterial, UpscaleRect.x, UpscaleRect.y, UpscaleRect.width, UpscaleRect.height,
			DownscaleRect.x, DownscaleRect.y, DownscaleRect.x+DownscaleRect.width-1, DownscaleRect.y+DownscaleRect.height-1, 
			pFullFrameFB1->GetActualWidth(), pFullFrameFB1->GetActualHeight() );

		pCopyMaterial->DecrementReferenceCount();
	}

#if !defined( L4D2 )
	// if we're in VR mode we might need to override the render target
	if( UseVR() )
	{
		saveRenderTarget = g_pSourceVR->GetRenderTarget( (ISourceVirtualReality::VREye)(viewRender.m_eStereoEye - 1), ISourceVirtualReality::RT_Color );
	}
#endif

	// Draw the 2D graphics
	render->Push2DView( viewRender, 0, saveRenderTarget, GetFrustum() );

	Render2DEffectsPreHUD( viewRender );

	if ( whatToDraw & RENDERVIEW_DRAWHUD )
	{
		VPROF_BUDGET( "VGui_DrawHud", VPROF_BUDGETGROUP_OTHER_VGUI );
		int viewWidth = viewRender.m_nUnscaledWidth;
		int viewHeight = viewRender.m_nUnscaledHeight;
		int viewActualWidth = viewRender.m_nUnscaledWidth;
		int viewActualHeight = viewRender.m_nUnscaledHeight;
		int viewX = viewRender.m_nUnscaledX;
		int viewY = viewRender.m_nUnscaledY;
#if !defined( L4D2 )
		int viewFramebufferX = 0;
		int viewFramebufferY = 0;
		int viewFramebufferWidth = viewWidth;
		int viewFramebufferHeight = viewHeight;
#endif
		bool bClear = false;
		bool bPaintMainMenu = false;
		ITexture *pTexture = NULL;
#if !defined( L4D2 )
		if( UseVR() )
		{
			if( g_ClientVirtualReality.ShouldRenderHUDInWorld() )
			{
				pTexture = materials->FindTexture( "_rt_gui", NULL, false );
				if( pTexture )
				{
					bPaintMainMenu = true;
					bClear = true;
					viewX = 0;
					viewY = 0;
					viewActualWidth = pTexture->GetActualWidth();
					viewActualHeight = pTexture->GetActualHeight();

					vgui::surface()->GetScreenSize( viewWidth, viewHeight );

					viewFramebufferX = 0;
					if( viewRender.m_eStereoEye == STEREO_EYE_RIGHT && !saveRenderTarget )
						viewFramebufferX = viewFramebufferWidth;
					viewFramebufferY = 0;
				}
			}
			else
			{
				viewFramebufferX = viewRender.m_eStereoEye == STEREO_EYE_RIGHT ? viewWidth : 0;
				viewFramebufferY = 0;
			}
		}
#endif

		// Get the render context out of materials to avoid some debug stuff.
		// WARNING THIS REQUIRES THE .SafeRelease below or it'll never release the ref
		pRenderContext = materials->GetRenderContext();

		// clear depth in the backbuffer before we push the render target
		if( bClear )
		{
			pRenderContext->ClearBuffers( false, true, true );
		}

		// constrain where VGUI can render to the view
		pRenderContext->PushRenderTargetAndViewport( pTexture, NULL, viewX, viewY, viewActualWidth, viewActualHeight );
		// If drawing off-screen, force alpha for that pass
		if (pTexture)
		{
			pRenderContext->OverrideAlphaWriteEnable( true, true );
		}

#if !defined( L4D2 )
		// let vgui know where to render stuff for the forced-to-framebuffer panels
		if( UseVR() )
		{
			g_pMatSystemSurface->SetFullscreenViewportAndRenderTarget( viewFramebufferX, viewFramebufferY, viewFramebufferWidth, viewFramebufferHeight, saveRenderTarget );
		}
#endif

		// clear the render target if we need to
		if( bClear )
		{
			pRenderContext->ClearColor4ub( 0, 0, 0, 0 );
			pRenderContext->ClearBuffers( true, false );
		}
		pRenderContext.SafeRelease();

		tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "VGui_DrawHud", __FUNCTION__ );

		// paint the vgui screen
		VGui_PreRender();

		// Make sure the client .dll root panel is at the proper point before doing the "SolveTraverse" calls
		vgui::VPANEL root = enginevgui->GetPanel( PANEL_CLIENTDLL );
		if ( root != 0 )
		{
			vgui::ipanel()->SetSize( root, viewWidth, viewHeight );
		}
		// Same for client .dll tools
		root = enginevgui->GetPanel( PANEL_CLIENTDLL_TOOLS );
		if ( root != 0 )
		{
			vgui::ipanel()->SetSize( root, viewWidth, viewHeight );
		}

		// The crosshair, etc. needs to get at the current setup stuff
		AllowCurrentViewAccess( true );

		// Draw the in-game stuff based on the actual viewport being used
		render->VGui_Paint( PAINT_INGAMEPANELS );

		// maybe paint the main menu and cursor too if we're in stereo hud mode
		if( bPaintMainMenu )
			render->VGui_Paint( PAINT_UIPANELS | PAINT_CURSOR );

		AllowCurrentViewAccess( false );

		VGui_PostRender();

		g_pClientMode->PostRenderVGui();
		pRenderContext = materials->GetRenderContext();
		if (pTexture)
		{
			pRenderContext->OverrideAlphaWriteEnable( false, true );
		}
		pRenderContext->PopRenderTargetAndViewport();

#if !defined( L4D2 )
		if ( UseVR() )
		{
			// figure out if we really want to draw the HUD based on freeze cam
			C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
			bool bInFreezeCam = ( pPlayer && pPlayer->GetObserverMode() == OBS_MODE_FREEZECAM );

			// draw the HUD after the view model so its "I'm closer" depth queues work right.
			if( !bInFreezeCam && g_ClientVirtualReality.ShouldRenderHUDInWorld() )
			{
				// Now we've rendered the HUD to its texture, actually get it on the screen.
				// Since we're drawing it as a 3D object, we need correctly set up frustum, etc.
				int ClearFlags = 0;
				SetupMain3DView( viewRender, ClearFlags );

				// TODO - a bit of a shonky test - basically trying to catch the main menu, the briefing screen, the loadout screen, etc.
				bool bTranslucent = !g_pMatSystemSurface->IsCursorVisible();
				g_ClientVirtualReality.RenderHUDQuad( g_pClientMode->ShouldBlackoutAroundHUD(), bTranslucent );
				CleanupMain3DView( viewRender );
			}
		}
#endif

		pRenderContext->Flush();
		pRenderContext.SafeRelease();
	}

	CDebugViewRender::Draw2DDebuggingInfo( viewRender );

	Render2DEffectsPostHUD( viewRender );

	g_bRenderingView = false;

	// We can no longer use the 'current view' stuff set up in ViewDrawScene
	s_bCanAccessCurrentView = false;

	if ( IsPC() )
	{
		CDebugViewRender::GenerateOverdrawForTesting();
	}

	render->PopView( GetFrustum() );
	g_WorldListCache.Flush();
}

//-----------------------------------------------------------------------------
// Purpose: Renders extra 2D effects in derived classes while the 2D view is on the stack
//-----------------------------------------------------------------------------
void CViewRender::Render2DEffectsPreHUD( const CViewSetup &viewRender )
{
}

//-----------------------------------------------------------------------------
// Purpose: Renders extra 2D effects in derived classes while the 2D view is on the stack
//-----------------------------------------------------------------------------
void CViewRender::Render2DEffectsPostHUD( const CViewSetup &viewRender )
{
}



//-----------------------------------------------------------------------------
//
// NOTE: Below here is all of the stuff that needs to be done for water rendering
//
//-----------------------------------------------------------------------------


//-----------------------------------------------------------------------------
// Determines what kind of water we're going to use
//-----------------------------------------------------------------------------
void CViewRender::DetermineWaterRenderInfo( const VisibleFogVolumeInfo_t &fogVolumeInfo, WaterRenderInfo_t &info )
{
#if defined( L4D2 )
#include "l4d2/effects/terror_view_water_info.inc"
#else
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	// By default, assume cheap water (even if there's no water in the scene!)
	info.m_bCheapWater = true;
	info.m_bRefract = false;
	info.m_bReflect = false;
	info.m_bReflectEntities = false;
	info.m_bDrawWaterSurface = false;
	info.m_bOpaqueWater = true;



	IMaterial *pWaterMaterial = fogVolumeInfo.m_pFogVolumeMaterial;
	if (( fogVolumeInfo.m_nVisibleFogVolume == -1 ) || !pWaterMaterial )
		return;


	// Use cheap water if mat_drawwater is set
	info.m_bDrawWaterSurface = mat_drawwater.GetBool();
	if ( !info.m_bDrawWaterSurface )
	{
		info.m_bOpaqueWater = false;
		return;
	}

#ifdef _X360
	bool bForceExpensive = false;
#else
	bool bForceExpensive = r_waterforceexpensive.GetBool();
#endif
	bool bForceReflectEntities = r_waterforcereflectentities.GetBool();

#ifdef PORTAL
	switch( g_pPortalRender->ShouldForceCheaperWaterLevel() )
	{
	case 0: //force cheap water
		info.m_bCheapWater = true;
		return;

	case 1: //downgrade level to "simple reflection"
		bForceExpensive = false;

	case 2: //downgrade level to "reflect world"
		bForceReflectEntities = false;
	
	default:
		break;
	};
#endif

	// Determine if the water surface is opaque or not
	info.m_bOpaqueWater = !pWaterMaterial->IsTranslucent();

	// DX level 70 can't handle anything but cheap water
	if (engine->GetDXSupportLevel() < 80)
		return;

	bool bForceCheap = false;

	// The material can override the default settings though
	IMaterialVar *pForceCheapVar = pWaterMaterial->FindVar( "$forcecheap", NULL, false );
	IMaterialVar *pForceExpensiveVar = pWaterMaterial->FindVar( "$forceexpensive", NULL, false );
	if ( pForceCheapVar && pForceCheapVar->IsDefined() )
	{
		bForceCheap = ( pForceCheapVar->GetIntValueFast() != 0 );
		if ( bForceCheap )
		{
			bForceExpensive = false;
		}
	}
	if ( !bForceCheap && pForceExpensiveVar && pForceExpensiveVar->IsDefined() )
	{
		 bForceExpensive = bForceExpensive || ( pForceExpensiveVar->GetIntValueFast() != 0 );
	}

	bool bDebugCheapWater = r_debugcheapwater.GetBool();
	if( bDebugCheapWater )
	{
		Msg( "Water material: %s dist to water: %f\nforcecheap: %s forceexpensive: %s\n", 
			pWaterMaterial->GetName(), fogVolumeInfo.m_flDistanceToWater, 
			bForceCheap ? "true" : "false", bForceExpensive ? "true" : "false" );
	}

	// Unless expensive water is active, reflections are off.
	bool bLocalReflection;
#ifdef _X360
	if( !r_WaterDrawReflection.GetBool() )
#else
	if( !bForceExpensive || !r_WaterDrawReflection.GetBool() )
#endif
	{
		bLocalReflection = false;
	}
	else
	{
		IMaterialVar *pReflectTextureVar = pWaterMaterial->FindVar( "$reflecttexture", NULL, false );
		bLocalReflection = pReflectTextureVar && (pReflectTextureVar->GetType() == MATERIAL_VAR_TYPE_TEXTURE);
	}

	// Brian says FIXME: I disabled cheap water LOD when local specular is specified.
	// There are very few places that appear to actually
	// take advantage of it (places where water is in the PVS, but outside of LOD range).
	// It was 2 hours before code lock, and I had the choice of either doubling fill-rate everywhere
	// by making cheap water lod actually work (the water LOD wasn't actually rendering!!!)
	// or to just always render the reflection + refraction if there's a local specular specified.
	// Note that water LOD *does* work with refract-only water

	// Gary says: I'm reverting this change so that water LOD works on dx9 for ep2.

	// Check if the water is out of the cheap water LOD range; if so, use cheap water
#ifdef _X360
	if ( !bForceExpensive && ( bForceCheap || ( fogVolumeInfo.m_flDistanceToWater >= m_flCheapWaterEndDistance ) ) )
	{
		return;
	}
#else
	if ( ( (fogVolumeInfo.m_flDistanceToWater >= m_flCheapWaterEndDistance) && !bLocalReflection ) || bForceCheap )
 		return;
#endif
	// Get the material that is for the water surface that is visible and check to see
	// what render targets need to be rendered, if any.
	if ( !r_WaterDrawRefraction.GetBool() )
	{
		info.m_bRefract = false;
	}
	else
	{
		IMaterialVar *pRefractTextureVar = pWaterMaterial->FindVar( "$refracttexture", NULL, false );
		info.m_bRefract = pRefractTextureVar && (pRefractTextureVar->GetType() == MATERIAL_VAR_TYPE_TEXTURE);

		// Refractive water can be seen through
		if ( info.m_bRefract )
		{
			info.m_bOpaqueWater = false;
		}
	}

	info.m_bReflect = bLocalReflection;
	if ( info.m_bReflect )
	{
		if( bForceReflectEntities )
		{
			info.m_bReflectEntities = true;
		}
		else
		{
			IMaterialVar *pReflectEntitiesVar = pWaterMaterial->FindVar( "$reflectentities", NULL, false );
			info.m_bReflectEntities = pReflectEntitiesVar && (pReflectEntitiesVar->GetIntValueFast() != 0);
		}
	}

	info.m_bCheapWater = !info.m_bReflect && !info.m_bRefract;

	if( bDebugCheapWater )
	{
		Warning( "refract: %s reflect: %s\n", info.m_bRefract ? "true" : "false", info.m_bReflect ? "true" : "false" );
	}
#endif
}

//-----------------------------------------------------------------------------
// Draws the world and all entities
//-----------------------------------------------------------------------------
void CViewRender::DrawWorldAndEntities( bool bDrawSkybox, const CViewSetup &viewIn, int nClearFlags, ViewCustomVisibility_t *pCustomVisibility
#if defined( L4D2 )
	, const VisibleFogVolumeInfo_t *pFogVolumeInfo, const WaterRenderInfo_t *pWaterRenderInfo, bool bPreserveSkyColor
#endif
	)
{
	MDLCACHE_CRITICAL_SECTION();
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	VisibleFogVolumeInfo_t fogVolumeInfo;
#if defined( L4D2 )
	if ( pFogVolumeInfo )
		fogVolumeInfo = *pFogVolumeInfo;
	else
	{
#endif
#ifdef PORTAL //in portal, we can't use the fog volume for the camera since it's almost never in the same fog volume as what's in front of the portal
	if( g_pPortalRender->GetViewRecursionLevel() == 0 )
	{
		render->GetVisibleFogVolume( viewIn.origin, &fogVolumeInfo );
	}
	else
	{
		render->GetVisibleFogVolume( g_pPortalRender->GetExitPortalFogOrigin(), &fogVolumeInfo );
	}
#else
	render->GetVisibleFogVolume( viewIn.origin, &fogVolumeInfo );
#endif
#if defined( L4D2 )
	}
#endif

	WaterRenderInfo_t info;
#if defined( L4D2 )
	if ( pWaterRenderInfo )
		info = *pWaterRenderInfo;
	else
#endif
		DetermineWaterRenderInfo( fogVolumeInfo, info );

	if ( info.m_bCheapWater )
	{		     
		tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "bCheapWater" );
		cplane_t glassReflectionPlane;
		if ( IsReflectiveGlassInView( viewIn, glassReflectionPlane ) )
		{								    
			CRefPtr<CReflectiveGlassView> pGlassReflectionView = new CReflectiveGlassView( this );
			pGlassReflectionView->Setup( viewIn, VIEW_CLEAR_DEPTH | VIEW_CLEAR_COLOR, bDrawSkybox, fogVolumeInfo, info, glassReflectionPlane );
			AddViewToScene( pGlassReflectionView );

			CRefPtr<CRefractiveGlassView> pGlassRefractionView = new CRefractiveGlassView( this );
			pGlassRefractionView->Setup( viewIn, VIEW_CLEAR_DEPTH | VIEW_CLEAR_COLOR, bDrawSkybox, fogVolumeInfo, info, glassReflectionPlane );
			AddViewToScene( pGlassRefractionView );
		}

		CRefPtr<CSimpleWorldView> pNoWaterView = new CSimpleWorldView( this );
		pNoWaterView->Setup( viewIn, nClearFlags, bDrawSkybox, fogVolumeInfo, info, pCustomVisibility );
		AddViewToScene( pNoWaterView );
		return;
	}

	Assert( !pCustomVisibility );

	// Blat out the visible fog leaf if we're not going to use it
	if ( !r_ForceWaterLeaf.GetBool() )
	{
		fogVolumeInfo.m_nVisibleFogVolumeLeaf = -1;
	}

	// We can see water of some sort
	if ( !fogVolumeInfo.m_bEyeInFogVolume )
	{
		tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "CAboveWaterView" );
		CRefPtr<CAboveWaterView> pAboveWaterView = new CAboveWaterView( this );
		pAboveWaterView->Setup( viewIn, bDrawSkybox, fogVolumeInfo, info
#if defined( L4D2 )
			, bPreserveSkyColor
#endif
			);
		AddViewToScene( pAboveWaterView );
	}
	else
	{
		tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "CUnderWaterView" );
		CRefPtr<CUnderWaterView> pUnderWaterView = new CUnderWaterView( this );
		pUnderWaterView->Setup( viewIn, bDrawSkybox, fogVolumeInfo, info );
		AddViewToScene( pUnderWaterView );
	}
}


//-----------------------------------------------------------------------------
// Pushes a water render target
//-----------------------------------------------------------------------------
static Vector SavedLinearLightMapScale(-1,-1,-1);			// x<0 = no saved scale

static void SetLightmapScaleForWater(void)
{
	if (g_pMaterialSystemHardwareConfig->GetHDRType()==HDR_TYPE_INTEGER)
	{
		CMatRenderContextPtr pRenderContext( materials );
		SavedLinearLightMapScale=pRenderContext->GetToneMappingScaleLinear();
		Vector t25=SavedLinearLightMapScale;
		t25*=0.25;
		pRenderContext->SetToneMappingScaleLinear(t25);
	}
}

//-----------------------------------------------------------------------------
// Returns true if the view plane intersects the water
//-----------------------------------------------------------------------------
bool DoesViewPlaneIntersectWater( float waterZ, int leafWaterDataID )
{
	if ( leafWaterDataID == -1 )
		return false;

#ifdef PORTAL //when rendering portal views point/plane intersections just don't cut it.
	if( g_pPortalRender->GetViewRecursionLevel() != 0 )
		return g_pPortalRender->DoesExitPortalViewIntersectWaterPlane( waterZ, leafWaterDataID );
#endif

	CMatRenderContextPtr pRenderContext( materials );
	
	VMatrix viewMatrix, projectionMatrix, viewProjectionMatrix, inverseViewProjectionMatrix;
	pRenderContext->GetMatrix( MATERIAL_VIEW, &viewMatrix );
	pRenderContext->GetMatrix( MATERIAL_PROJECTION, &projectionMatrix );
	MatrixMultiply( projectionMatrix, viewMatrix, viewProjectionMatrix );
	MatrixInverseGeneral( viewProjectionMatrix, inverseViewProjectionMatrix );

	Vector mins, maxs;
	ClearBounds( mins, maxs );
	Vector testPoint[4];
	testPoint[0].Init( -1.0f, -1.0f, 0.0f );
	testPoint[1].Init( -1.0f, 1.0f, 0.0f );
	testPoint[2].Init( 1.0f, -1.0f, 0.0f );
	testPoint[3].Init( 1.0f, 1.0f, 0.0f );
	int i;
	bool bAbove = false;
	bool bBelow = false;
	float fudge = 7.0f;
	for( i = 0; i < 4; i++ )
	{
		Vector worldPos;
		Vector3DMultiplyPositionProjective( inverseViewProjectionMatrix, testPoint[i], worldPos );
		AddPointToBounds( worldPos, mins, maxs );
//		Warning( "viewplanez: %f waterZ: %f\n", worldPos.z, waterZ );
		if( worldPos.z + fudge > waterZ )
		{
			bAbove = true;
		}
		if( worldPos.z - fudge < waterZ )
		{
			bBelow = true;
		}
	}

	// early out if the near plane doesn't cross the z plane of the water.
	if( !( bAbove && bBelow ) )
		return false;

	Vector vecFudge( fudge, fudge, fudge );
	mins -= vecFudge;
	maxs += vecFudge;
	
	// the near plane does cross the z value for the visible water volume.  Call into
	// the engine to find out if the near plane intersects the water volume.
	return render->DoesBoxIntersectWaterVolume( mins, maxs, leafWaterDataID );
} 

#ifdef PORTAL 

//-----------------------------------------------------------------------------
// Purpose: Draw the scene during another draw scene call. We must draw our portals
//			after opaques but before translucents, so this ViewDrawScene resets the view
//			and doesn't flag the rendering as ended when it ends.
// Input  : bDrawSkybox - do we draw the skybox
//			&view - the camera view to render from
//			nClearFlags -  how to clear the buffer
//-----------------------------------------------------------------------------
void CViewRender::ViewDrawScene_PortalStencil( const CViewSetup &viewIn, ViewCustomVisibility_t *pCustomVisibility )
{
	VPROF( "CViewRender::ViewDrawScene_PortalStencil" );

	CViewSetup view( viewIn );

	// Record old view stats
	Vector vecOldOrigin = CurrentViewOrigin();
	QAngle vecOldAngles = CurrentViewAngles();

	int iCurrentViewID = g_CurrentViewID;
	int iRecursionLevel = g_pPortalRender->GetViewRecursionLevel();
	Assert( iRecursionLevel > 0 );

	//get references to reflection textures
	CTextureReference pPrimaryWaterReflectionTexture;
	pPrimaryWaterReflectionTexture.Init( GetWaterReflectionTexture() );
	CTextureReference pReplacementWaterReflectionTexture;
	pReplacementWaterReflectionTexture.Init( portalrendertargets->GetWaterReflectionTextureForStencilDepth( iRecursionLevel ) );

	//get references to refraction textures
	CTextureReference pPrimaryWaterRefractionTexture;
	pPrimaryWaterRefractionTexture.Init( GetWaterRefractionTexture() );
	CTextureReference pReplacementWaterRefractionTexture;
	pReplacementWaterRefractionTexture.Init( portalrendertargets->GetWaterRefractionTextureForStencilDepth( iRecursionLevel ) );


	//swap texture contents for the primary render targets with those we set aside for this recursion level
	if( pReplacementWaterReflectionTexture != NULL )
		pPrimaryWaterReflectionTexture->SwapContents( pReplacementWaterReflectionTexture );

	if( pReplacementWaterRefractionTexture != NULL )
		pPrimaryWaterRefractionTexture->SwapContents( pReplacementWaterRefractionTexture );

	bool bDrew3dSkybox = false;
	SkyboxVisibility_t nSkyboxVisible = SKYBOX_NOT_VISIBLE;
	int iClearFlags = 0;

	Draw3dSkyboxworld_Portal( view, iClearFlags, bDrew3dSkybox, nSkyboxVisible );

	bool drawSkybox = r_skybox.GetBool();
	if ( bDrew3dSkybox || ( nSkyboxVisible == SKYBOX_NOT_VISIBLE ) )
	{
		drawSkybox = false;
	}

	//generate unique view ID's for each stencil view
	view_id_t iNewViewID = (view_id_t)g_pPortalRender->GetCurrentViewId();
	SetupCurrentView( view.origin, view.angles, (view_id_t)iNewViewID );
	
	// update vis data
	unsigned int visFlags;
	SetupVis( view, visFlags, pCustomVisibility );

	VisibleFogVolumeInfo_t fogInfo;
	if( g_pPortalRender->GetViewRecursionLevel() == 0 )
	{
		render->GetVisibleFogVolume( view.origin, &fogInfo );
	}
	else
	{
		render->GetVisibleFogVolume( g_pPortalRender->GetExitPortalFogOrigin(), &fogInfo );
	}

	WaterRenderInfo_t waterInfo;
	DetermineWaterRenderInfo( fogInfo, waterInfo );

	if ( waterInfo.m_bCheapWater )
	{		     
		cplane_t glassReflectionPlane;
		if ( IsReflectiveGlassInView( viewIn, glassReflectionPlane ) )
		{								    
			CRefPtr<CReflectiveGlassView> pGlassReflectionView = new CReflectiveGlassView( this );
			pGlassReflectionView->Setup( viewIn, VIEW_CLEAR_DEPTH | VIEW_CLEAR_COLOR | VIEW_CLEAR_OBEY_STENCIL, drawSkybox, fogInfo, waterInfo, glassReflectionPlane );
			AddViewToScene( pGlassReflectionView );

			CRefPtr<CRefractiveGlassView> pGlassRefractionView = new CRefractiveGlassView( this );
			pGlassRefractionView->Setup( viewIn, VIEW_CLEAR_DEPTH | VIEW_CLEAR_COLOR | VIEW_CLEAR_OBEY_STENCIL, drawSkybox, fogInfo, waterInfo, glassReflectionPlane );
			AddViewToScene( pGlassRefractionView );
		}

		CSimpleWorldView *pClientView = new CSimpleWorldView( this );
		pClientView->Setup( view, VIEW_CLEAR_OBEY_STENCIL, drawSkybox, fogInfo, waterInfo, pCustomVisibility );
		AddViewToScene( pClientView );
		SafeRelease( pClientView );
	}
	else
	{
		// We can see water of some sort
		if ( !fogInfo.m_bEyeInFogVolume )
		{
			CRefPtr<CAboveWaterView> pAboveWaterView = new CAboveWaterView( this );
			pAboveWaterView->Setup( viewIn, drawSkybox, fogInfo, waterInfo
#if defined( L4D2 )
				, false
#endif
				);
			AddViewToScene( pAboveWaterView );
		}
		else
		{
			CRefPtr<CUnderWaterView> pUnderWaterView = new CUnderWaterView( this );
			pUnderWaterView->Setup( viewIn, drawSkybox, fogInfo, waterInfo );
			AddViewToScene( pUnderWaterView );
		}
	}

	// Disable fog for the rest of the stuff
	DisableFog();

	CGlowOverlay::DrawOverlays( view.m_bCacheFullSceneState );

	// Draw rain..
	DrawPrecipitation();

	//prerender version only
	// issue the pixel visibility tests
	PixelVisibility_EndCurrentView();

	// Make sure sound doesn't stutter
	engine->Sound_ExtraUpdate();

	// Debugging info goes over the top
	CDebugViewRender::Draw3DDebuggingInfo( view );

	// Return to the previous view
	SetupCurrentView( vecOldOrigin, vecOldAngles, (view_id_t)iCurrentViewID );
	g_CurrentViewID = iCurrentViewID; //just in case the cast to view_id_t screwed up the id #


	//swap back the water render targets
	if( pReplacementWaterReflectionTexture != NULL )
		pPrimaryWaterReflectionTexture->SwapContents( pReplacementWaterReflectionTexture );

	if( pReplacementWaterRefractionTexture != NULL )
		pPrimaryWaterRefractionTexture->SwapContents( pReplacementWaterRefractionTexture );
}

void CViewRender::Draw3dSkyboxworld_Portal( const CViewSetup &view, int &nClearFlags, bool &bDrew3dSkybox, SkyboxVisibility_t &nSkyboxVisible, ITexture *pRenderTarget ) 
{ 
	CRefPtr<CPortalSkyboxView> pSkyView = new CPortalSkyboxView( this ); 
	if ( ( bDrew3dSkybox = pSkyView->Setup( view, &nClearFlags, &nSkyboxVisible, pRenderTarget ) ) == true )
	{
		AddViewToScene( pSkyView );
	}
}

#endif //PORTAL

//-----------------------------------------------------------------------------
// Methods related to controlling the cheap water distance
//-----------------------------------------------------------------------------
void CViewRender::SetCheapWaterStartDistance( float flCheapWaterStartDistance )
{
	m_flCheapWaterStartDistance = flCheapWaterStartDistance;
}

void CViewRender::SetCheapWaterEndDistance( float flCheapWaterEndDistance )
{
	m_flCheapWaterEndDistance = flCheapWaterEndDistance;
}

void CViewRender::GetWaterLODParams( float &flCheapWaterStartDistance, float &flCheapWaterEndDistance )
{
	flCheapWaterStartDistance = m_flCheapWaterStartDistance;
	flCheapWaterEndDistance = m_flCheapWaterEndDistance;
}

//-----------------------------------------------------------------------------
// Purpose: 
// Input  : &view - 
//			&introData - 
//-----------------------------------------------------------------------------
void CViewRender::ViewDrawScene_Intro( const CViewSetup &viewRender, int nClearFlags, const IntroData_t &introData )
{
	VPROF( "CViewRender::ViewDrawScene" );

	CMatRenderContextPtr pRenderContext( materials );

	// this allows the refract texture to be updated once per *scene* on 360
	// (e.g. once for a monitor scene and once for the main scene)
	g_viewscene_refractUpdateFrame = gpGlobals->framecount - 1;

	// -----------------------------------------------------------------------
	// Set the clear color to black since we are going to be adding up things
	// in the frame buffer.
	// -----------------------------------------------------------------------
	// Clear alpha to 255 so that masking with the vortigaunts (0) works properly.
	pRenderContext->ClearColor4ub( 0, 0, 0, 255 );
	
	// -----------------------------------------------------------------------
	// Draw the primary scene and copy it to the first framebuffer texture
	// -----------------------------------------------------------------------	
	unsigned int visFlags;

	// NOTE: We only increment this once since time doesn't move forward.
	ParticleMgr()->IncrementFrameCode();

	if( introData.m_bDrawPrimary  )
	{
		CViewSetup playerView( viewRender );
		playerView.origin = introData.m_vecCameraView;
		playerView.angles = introData.m_vecCameraViewAngles;
		if ( introData.m_playerViewFOV )
		{
			playerView.fov = ScaleFOVByWidthRatio( introData.m_playerViewFOV, engine->GetScreenAspectRatio() / ( 4.0f / 3.0f ) );
		}

		g_pClientShadowMgr->PreRender();

		// Shadowed flashlights supported on ps_2_b and up...
		if ( r_flashlightdepthtexture.GetBool() )
		{
			g_pClientShadowMgr->ComputeShadowDepthTextures( playerView );
		}

		SetupCurrentView( playerView.origin, playerView.angles, VIEW_INTRO_PLAYER );

		// Invoke pre-render methods
		IGameSystem::PreRenderAllSystems();

		// Start view, clear frame/z buffer if necessary
		SetupVis( playerView, visFlags );
		
		render->Push3DView( playerView, VIEW_CLEAR_COLOR | VIEW_CLEAR_DEPTH, NULL, GetFrustum() );
		DrawWorldAndEntities( true /* drawSkybox */, playerView, VIEW_CLEAR_COLOR | VIEW_CLEAR_DEPTH  );
		render->PopView( GetFrustum() );

		// Free shadow depth textures for use in future view
		if ( r_flashlightdepthtexture.GetBool() )
		{
			g_pClientShadowMgr->UnlockAllShadowDepthTextures();
		}
	}
	else
	{
		pRenderContext->ClearBuffers( true, true );
	}
	Rect_t actualRect;
	UpdateScreenEffectTexture( 0, viewRender.x, viewRender.y, viewRender.width, viewRender.height, false, &actualRect );

	g_pClientShadowMgr->PreRender();

	// Shadowed flashlights supported on ps_2_b and up...
	if ( r_flashlightdepthtexture.GetBool() )
	{
		g_pClientShadowMgr->ComputeShadowDepthTextures( viewRender );
	}

	// -----------------------------------------------------------------------
	// Draw the secondary scene and copy it to the second framebuffer texture
	// -----------------------------------------------------------------------
	SetupCurrentView( viewRender.origin, viewRender.angles, VIEW_INTRO_CAMERA );

	// Invoke pre-render methods
	IGameSystem::PreRenderAllSystems();

	// Start view, clear frame/z buffer if necessary
	SetupVis( viewRender, visFlags );

	// Clear alpha to 255 so that masking with the vortigaunts (0) works properly.
	pRenderContext->ClearColor4ub( 0, 0, 0, 255 );

	DrawWorldAndEntities( true /* drawSkybox */, viewRender, VIEW_CLEAR_COLOR | VIEW_CLEAR_DEPTH  );

	UpdateScreenEffectTexture( 1, viewRender.x, viewRender.y, viewRender.width, viewRender.height );

	// -----------------------------------------------------------------------
	// Draw quads on the screen for each screenspace pass.
	// -----------------------------------------------------------------------
	// Find the material that we use to render the overlays
	IMaterial *pOverlayMaterial = materials->FindMaterial( "scripted/intro_screenspaceeffect", TEXTURE_GROUP_OTHER );
	IMaterialVar *pModeVar = pOverlayMaterial->FindVar( "$mode", NULL );
	IMaterialVar *pAlphaVar = pOverlayMaterial->FindVar( "$alpha", NULL );

	pRenderContext->ClearBuffers( true, true );
	
	pRenderContext->MatrixMode( MATERIAL_VIEW );
	pRenderContext->PushMatrix();
	pRenderContext->LoadIdentity();

	pRenderContext->MatrixMode( MATERIAL_PROJECTION );
	pRenderContext->PushMatrix();
	pRenderContext->LoadIdentity();
	
	int passID;
	for( passID = 0; passID < introData.m_Passes.Count(); passID++ )
	{
		const IntroDataBlendPass_t& pass = introData.m_Passes[passID];
		if ( pass.m_Alpha == 0 )
			continue;

		// Pick one of the blend modes for the material.
		if ( pass.m_BlendMode >= 0 && pass.m_BlendMode <= 9 )
		{
			pModeVar->SetIntValue( pass.m_BlendMode );
		}
		else
		{
			Assert(0);
		}
		// Set the alpha value for the material.
		pAlphaVar->SetFloatValue( pass.m_Alpha );
		
		// Draw a quad for this pass.
		ITexture *pTexture = GetFullFrameFrameBufferTexture( 0 );
		pRenderContext->DrawScreenSpaceRectangle( pOverlayMaterial, 0, 0, viewRender.width, viewRender.height,
											actualRect.x, actualRect.y, actualRect.x+actualRect.width-1, actualRect.y+actualRect.height-1, 
											pTexture->GetActualWidth(), pTexture->GetActualHeight() );
	}
	
	pRenderContext->MatrixMode( MATERIAL_VIEW );
	pRenderContext->PopMatrix();
	
	pRenderContext->MatrixMode( MATERIAL_PROJECTION );
	pRenderContext->PopMatrix();
	
	// Draw the starfield
	// FIXME
	// blur?
	
	// Disable fog for the rest of the stuff
	DisableFog();
	
	// Here are the overlays...
	CGlowOverlay::DrawOverlays( viewRender.m_bCacheFullSceneState );

	// issue the pixel visibility tests
	PixelVisibility_EndCurrentView();

	// And here are the screen-space effects
	PerformScreenSpaceEffects( 0, 0, viewRender.width, viewRender.height );

	// Make sure sound doesn't stutter
	engine->Sound_ExtraUpdate();

	// Debugging info goes over the top
	CDebugViewRender::Draw3DDebuggingInfo( viewRender );

	// Let the particle manager simulate things that haven't been simulated.
	ParticleMgr()->PostRender();

	FinishCurrentView();

	// Free shadow depth textures for use in future view
	if ( r_flashlightdepthtexture.GetBool() )
	{
		g_pClientShadowMgr->UnlockAllShadowDepthTextures();
	}
}

//-----------------------------------------------------------------------------
// Purpose: Sets up scene and renders camera view
// Input  : cameraNum - 
//			&cameraView
//			*localPlayer - 
//			x - 
//			y - 
//			width - 
//			height - 
//			highend - 
// Output : Returns true on success, false on failure.
//-----------------------------------------------------------------------------
bool CViewRender::DrawOneMonitor( ITexture *pRenderTarget, int cameraNum, C_PointCamera *pCameraEnt, 
	const CViewSetup &cameraView, C_BasePlayer *localPlayer, int x, int y, int width, int height )
{
#ifdef USE_MONITORS
	VPROF_INCREMENT_COUNTER( "cameras rendered", 1 );
	// Setup fog state for the camera.
	fogparams_t oldFogParams;
	float flOldZFar = 0.0f;

	bool fogEnabled = pCameraEnt->IsFogEnabled();

	CViewSetup monitorView = cameraView;

	fogparams_t *pFogParams = NULL;

	if ( fogEnabled )
	{	
		if ( !localPlayer )
			return false;

		pFogParams = localPlayer->GetFogParams();

		// Save old fog data.
		oldFogParams = *pFogParams;
		flOldZFar = cameraView.zFar;

		pFogParams->enable = true;
		pFogParams->start = pCameraEnt->GetFogStart();
		pFogParams->end = pCameraEnt->GetFogEnd();
		pFogParams->farz = pCameraEnt->GetFogEnd();
		pFogParams->maxdensity = pCameraEnt->GetFogMaxDensity();
		pFogParams->radial = pCameraEnt->GetFogRadial();

		unsigned char r, g, b;
		pCameraEnt->GetFogColor( r, g, b );
		pFogParams->colorPrimary.SetR( r );
		pFogParams->colorPrimary.SetG( g );
		pFogParams->colorPrimary.SetB( b );

		monitorView.zFar = pCameraEnt->GetFogEnd();
	}

	monitorView.width = width;
	monitorView.height = height;
	monitorView.x = x;
	monitorView.y = y;
	monitorView.origin = pCameraEnt->GetAbsOrigin();
	monitorView.angles = pCameraEnt->GetAbsAngles();
	monitorView.fov = pCameraEnt->GetFOV();
	monitorView.m_bOrtho = false;
	monitorView.m_flAspectRatio = pCameraEnt->UseScreenAspectRatio() ? 0.0f : 1.0f;
	monitorView.m_bViewToProjectionOverride = false;

	// @MULTICORE (toml 8/11/2006): this should be a renderer....
	Frustum frustum;
 	render->Push3DView( monitorView, VIEW_CLEAR_DEPTH | VIEW_CLEAR_COLOR, pRenderTarget, (VPlane *)frustum );
	ViewDrawScene( false, SKYBOX_2DSKYBOX_VISIBLE, monitorView, 0, VIEW_MONITOR );
 	render->PopView( frustum );

	// Reset the world fog parameters.
	if ( fogEnabled )
	{
		if ( pFogParams )
		{
			*pFogParams = oldFogParams;
		}
		monitorView.zFar = flOldZFar;
	}
#endif // USE_MONITORS
	return true;
}

void CViewRender::DrawMonitors( const CViewSetup &cameraView )
{
#ifdef PORTAL
	g_pPortalRender->DrawPortalsToTextures( this, cameraView );
#endif

#ifdef USE_MONITORS

	// Early out if no cameras
	C_PointCamera *pCameraEnt = GetPointCameraList();
	if ( !pCameraEnt )
		return;

	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );

	g_bRenderingCameraView = true;

	// FIXME: this should check for the ability to do a render target maybe instead.
	// FIXME: shouldn't have to truck through all of the visible entities for this!!!!
	ITexture *pCameraTarget = GetCameraTexture();
	int width = pCameraTarget->GetActualWidth();
	int height = pCameraTarget->GetActualHeight();

	C_BasePlayer *player = C_BasePlayer::GetLocalPlayer();
	

#ifdef TF_CLIENT_DLL
	CTFPlayer* pLocalTFPlayer = CTFPlayer::GetLocalTFPlayer();

	bool bNeedToToggleForceDraw = !( pLocalTFPlayer && pLocalTFPlayer->m_Local.m_bForceLocalPlayerDraw );
	bool bNeedToToggleForceDrawBack = false;
#endif

	int cameraNum;
	for ( cameraNum = 0; pCameraEnt != NULL; pCameraEnt = pCameraEnt->m_pNext )
	{
		if ( !pCameraEnt->IsActive() || pCameraEnt->IsDormant() )
			continue;

#ifdef TF_CLIENT_DLL
		if ( bNeedToToggleForceDraw && pLocalTFPlayer )
		{
			pLocalTFPlayer->ForceTempForceDraw( true );

			bNeedToToggleForceDrawBack = true;
			bNeedToToggleForceDraw = false;
		}
#endif

		if ( !DrawOneMonitor( pCameraTarget, cameraNum, pCameraEnt, cameraView, player, 0, 0, width, height ) )
			continue;

		++cameraNum;
	}

#ifdef TF_CLIENT_DLL
	if ( bNeedToToggleForceDrawBack && pLocalTFPlayer )
	{
		pLocalTFPlayer->ForceTempForceDraw( false );
	}
#endif

	if ( IsX360() && cameraNum > 0 )
	{
		// resolve render target to system memory texture
		// resolving *after* all monitors drawn to ensure a single blit using fastest resolve path
		CMatRenderContextPtr pRenderContext( materials );
		pRenderContext->PushRenderTargetAndViewport( pCameraTarget );
		pRenderContext->CopyRenderTargetToTextureEx( pCameraTarget, 0, NULL, NULL );
		pRenderContext->PopRenderTargetAndViewport();
	}

	g_bRenderingCameraView = false;

#endif // USE_MONITORS
}


//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------

ClientWorldListInfo_t *ClientWorldListInfo_t::AllocPooled( const ClientWorldListInfo_t &exemplar )
{
	size_t nBytes = AlignValue( ( exemplar.m_LeafCount * ((sizeof(LeafIndex_t) * 2) + sizeof(LeafFogVolume_t)) ), 4096 );

	ClientWorldListInfo_t *pResult = gm_Pool.GetObject();

	byte *pMemory = (byte *)pResult->m_pLeafList;

	if ( pMemory )
	{
		// Previously allocated, add a reference. Otherwise comes out of GetObject as a new object with a refcount of 1
		pResult->AddRef();
	}

	if ( !pMemory || _msize( pMemory ) < nBytes )
	{
		pMemory = (byte *)realloc( pMemory, nBytes );
	}

	pResult->m_pLeafList = (LeafIndex_t*)pMemory;
	pResult->m_pLeafFogVolume = (LeafFogVolume_t*)( pMemory + exemplar.m_LeafCount * sizeof(LeafIndex_t) );
	pResult->m_pActualLeafIndex = (LeafIndex_t*)( (byte *)( pResult->m_pLeafFogVolume ) + exemplar.m_LeafCount * sizeof(LeafFogVolume_t) );

	pResult->m_bPooledAlloc = true;

	return pResult;
}

bool ClientWorldListInfo_t::OnFinalRelease()
{
	if ( m_bPooledAlloc )
	{
		Assert( m_pLeafList );
		gm_Pool.PutObject( this );
		return false;
	}
	return true;
}

//-----------------------------------------------------------------------------
// Constructor
//-----------------------------------------------------------------------------
CBase3dView::CBase3dView( CViewRender *pMainView ) :
m_pMainView( pMainView ),
m_Frustum( pMainView->m_Frustum )
{
}


//-----------------------------------------------------------------------------
// Purpose: 
// Input  : *pEnt - 
// Output : int
//-----------------------------------------------------------------------------
VPlane* CBase3dView::GetFrustum()
{
	// The frustum is only valid while in a RenderView call.
	// @MULTICORE (toml 8/11/2006): reimplement this when ready -- Assert(g_bRenderingView || g_bRenderingCameraView || g_bRenderingScreenshot);	
	return m_Frustum;
}


CObjectPool<ClientWorldListInfo_t> ClientWorldListInfo_t::gm_Pool;


//-----------------------------------------------------------------------------
// Base class for 3d views
//-----------------------------------------------------------------------------
CRendering3dView::CRendering3dView(CViewRender *pMainView) :
	CBase3dView( pMainView ),
	m_pWorldRenderList( NULL ), 
	m_pRenderablesList( NULL ), 
	m_pWorldListInfo( NULL ), 
	m_pCustomVisibility( NULL ),
	m_DrawFlags( 0 ),
	m_ClearFlags( 0 )
{
}


//-----------------------------------------------------------------------------
// Sort entities in a back-to-front ordering
//-----------------------------------------------------------------------------
void CRendering3dView::Setup( const CViewSetup &setup )
{
	// @MULTICORE (toml 8/15/2006): don't reset if parameters don't require it. For now, just reset
	memcpy( static_cast<CViewSetup *>(this), &setup, sizeof( setup ) );
	ReleaseLists();

	m_pRenderablesList = new CClientRenderablesList; 
	m_pCustomVisibility = NULL;
}


//-----------------------------------------------------------------------------
// Sort entities in a back-to-front ordering
//-----------------------------------------------------------------------------
void CRendering3dView::ReleaseLists()
{
	SafeRelease( m_pWorldRenderList );
	SafeRelease( m_pRenderablesList );
	SafeRelease( m_pWorldListInfo );
	m_pCustomVisibility = NULL;
}


//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------
void CRendering3dView::SetupRenderablesList( int viewID )
{
	VPROF( "CViewRender::SetupRenderablesList" );

	// Clear the list.
	int i;
	for( i=0; i < RENDER_GROUP_COUNT; i++ )
	{
		m_pRenderablesList->m_RenderGroupCounts[i] = 0;
	}

	// Now collate the entities in the leaves.
	if( m_pMainView->ShouldDrawEntities() )
	{
		// Precache information used commonly in CollateRenderables
		SetupRenderInfo_t setupInfo;
#if defined( L4D2 )
		setupInfo.m_nViewID = viewID;
#endif
		setupInfo.m_pWorldListInfo = m_pWorldListInfo;
		setupInfo.m_nRenderFrame = m_pMainView->BuildRenderablesListsNumber();	// only one incremented?
		setupInfo.m_nDetailBuildFrame = m_pMainView->BuildWorldListsNumber();	//
		setupInfo.m_pRenderList = m_pRenderablesList;
		setupInfo.m_bDrawDetailObjects = g_pClientMode->ShouldDrawDetailObjects() && r_DrawDetailProps.GetInt();
		setupInfo.m_bDrawTranslucentObjects = (viewID != VIEW_SHADOW_DEPTH_TEXTURE);

		setupInfo.m_vecRenderOrigin = origin;
		setupInfo.m_vecRenderForward = CurrentViewForward();

		float fMaxDist = cl_maxrenderable_dist.GetFloat();

		// Shadowing light typically has a smaller farz than cl_maxrenderable_dist
		setupInfo.m_flRenderDistSq = (viewID == VIEW_SHADOW_DEPTH_TEXTURE) ? MIN(zFar, fMaxDist) : fMaxDist;
		setupInfo.m_flRenderDistSq *= setupInfo.m_flRenderDistSq;

		ClientLeafSystem()->BuildRenderablesList( setupInfo );
	}
}

//-----------------------------------------------------------------------------
// Purpose: Builds lists of things to render in the world, called once per view
//-----------------------------------------------------------------------------
void CRendering3dView::UpdateRenderablesOpacity()
{
	// Compute the prop opacity based on the view position and fov zoom scale
	float flFactor = 1.0f;
	C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
	if ( pLocal )
	{
		flFactor = pLocal->GetFOVDistanceAdjustFactor();
	}

	if ( cl_leveloverview.GetFloat() > 0 )
	{
		// disable prop fading
		flFactor = -1;
	}

	// When zoomed in, tweak the opacity to stay visible from further away
	staticpropmgr->ComputePropOpacity( origin, flFactor );

	// Build a list of detail props to render
	DetailObjectSystem()->BuildDetailObjectRenderLists( origin );
}


//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------
// Kinda awkward...three optional parameters at the end...
void CRendering3dView::BuildWorldRenderLists( bool bDrawEntities, int iForceViewLeaf /* = -1 */, 
	bool bUseCacheIfEnabled /* = true */, bool bShadowDepth /* = false */, float *pReflectionWaterHeight /*= NULL*/ )
{
	VPROF_BUDGET( "BuildWorldRenderLists", VPROF_BUDGETGROUP_WORLD_RENDERING );

    // @MULTICORE (toml 8/18/2006): to address....
	extern void UpdateClientRenderableInPVSStatus();
	UpdateClientRenderableInPVSStatus();

	Assert( !m_pWorldRenderList && !m_pWorldListInfo);

	m_pMainView->IncWorldListsNumber();
	// Override vis data if specified this render, otherwise use default behavior with NULL
	VisOverrideData_t* pVisData = ( m_pCustomVisibility && m_pCustomVisibility->m_VisData.m_fDistToAreaPortalTolerance != FLT_MAX ) ?  &m_pCustomVisibility->m_VisData : NULL;
	// Engine cached surface lists do not own the global decal/overlay lists.
	// An enhanced caster traversal replaces those globals; reconstruct them once
	// for this receiver, never replay a pre-shadow cached generation.
	bool bUseCache = ( bUseCacheIfEnabled && r_worldlistcache.GetBool() && !ShadowMapsDX12_Active() );
	if ( !bUseCache || pVisData || !g_WorldListCache.Find( *this, &m_pWorldRenderList, &m_pWorldListInfo ) )
	{
        // @MULTICORE (toml 8/18/2006): when make parallel, will have to change caching to be atomic, where follow ons receive a pointer to a list that is not yet built
		m_pWorldRenderList =  render->CreateWorldList();
		m_pWorldListInfo = new ClientWorldListInfo_t;

		render->BuildWorldLists( m_pWorldRenderList, m_pWorldListInfo, 
			( m_pCustomVisibility ) ? m_pCustomVisibility->m_iForceViewLeaf : iForceViewLeaf, 
			pVisData, bShadowDepth, pReflectionWaterHeight );

		if ( bUseCache && !pVisData )
		{
			g_WorldListCache.Add( *this, m_pWorldRenderList, m_pWorldListInfo );
		}
	}

	if ( bDrawEntities )
	{
		UpdateRenderablesOpacity();
	}
}


//-----------------------------------------------------------------------------
// Purpose: Computes the actual world list info based on the render flags
//-----------------------------------------------------------------------------
void CRendering3dView::PruneWorldListInfo()
{
	// Drawing everything? Just return the world list info as-is 
	int nWaterDrawFlags = m_DrawFlags & (DF_RENDER_UNDERWATER | DF_RENDER_ABOVEWATER);
	if ( nWaterDrawFlags == (DF_RENDER_UNDERWATER | DF_RENDER_ABOVEWATER) )
	{
		return;
	}

	ClientWorldListInfo_t *pNewInfo;
	// Only allocate memory if actually will draw something
	if ( m_pWorldListInfo->m_LeafCount > 0 && nWaterDrawFlags )
	{
		pNewInfo = ClientWorldListInfo_t::AllocPooled( *m_pWorldListInfo );
	}
	else
	{
		pNewInfo = new ClientWorldListInfo_t;
	}

	pNewInfo->m_ViewFogVolume = m_pWorldListInfo->m_ViewFogVolume;
	pNewInfo->m_LeafCount = 0;

	// Not drawing anything? Then don't bother with renderable lists
	if ( nWaterDrawFlags != 0 )
	{
		// Create a sub-list based on the actual leaves being rendered
		bool bRenderingUnderwater = (nWaterDrawFlags & DF_RENDER_UNDERWATER) != 0;
		for ( int i = 0; i < m_pWorldListInfo->m_LeafCount; ++i )
		{
			bool bLeafIsUnderwater = ( m_pWorldListInfo->m_pLeafFogVolume[i] != -1 );
			if ( bRenderingUnderwater == bLeafIsUnderwater )
			{
				pNewInfo->m_pLeafList[ pNewInfo->m_LeafCount ] = m_pWorldListInfo->m_pLeafList[ i ];
				pNewInfo->m_pLeafFogVolume[ pNewInfo->m_LeafCount ] = m_pWorldListInfo->m_pLeafFogVolume[ i ];
				pNewInfo->m_pActualLeafIndex[ pNewInfo->m_LeafCount ] = i;
				++pNewInfo->m_LeafCount;
			}
		}
	}

	m_pWorldListInfo->Release();
	m_pWorldListInfo = pNewInfo;
}


//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
static inline void UpdateBrushModelLightmap( IClientRenderable *pEnt )
{
	model_t *pModel = ( model_t * )pEnt->GetModel();
	render->UpdateBrushModelLightmap( pModel, pEnt );
}


void CRendering3dView::BuildRenderableRenderLists( int viewID )
{
	MDLCACHE_CRITICAL_SECTION();

	if ( viewID != VIEW_SHADOW_DEPTH_TEXTURE )
	{
		render->BeginUpdateLightmaps();
	}

	m_pMainView->IncRenderablesListsNumber();

	ClientWorldListInfo_t& info = *m_pWorldListInfo;

	// For better sorting, find out the leaf *nearest* to the camera
	// and render translucent objects as if they are in that leaf.
	if( m_pMainView->ShouldDrawEntities() && ( viewID != VIEW_SHADOW_DEPTH_TEXTURE ) )
	{
		ClientLeafSystem()->ComputeTranslucentRenderLeaf( 
			info.m_LeafCount, info.m_pLeafList, info.m_pLeafFogVolume, m_pMainView->BuildRenderablesListsNumber(), viewID );
	}

	SetupRenderablesList( viewID );

	if ( viewID == VIEW_MAIN )
	{
		StudioStats_FindClosestEntity( m_pRenderablesList );
	}

	if ( viewID != VIEW_SHADOW_DEPTH_TEXTURE )
	{
		// update lightmap on brush models if necessary
		CClientRenderablesList::CEntry *pEntities = m_pRenderablesList->m_RenderGroups[RENDER_GROUP_OPAQUE_BRUSH];
		int nOpaque = m_pRenderablesList->m_RenderGroupCounts[RENDER_GROUP_OPAQUE_BRUSH];
		int i;
		for( i=0; i < nOpaque; ++i )
		{
			Assert(pEntities[i].m_TwoPass==0);
			UpdateBrushModelLightmap( pEntities[i].m_pRenderable );
		}

		// update lightmap on brush models if necessary
		pEntities = m_pRenderablesList->m_RenderGroups[RENDER_GROUP_TRANSLUCENT_ENTITY];
		int nTranslucent = m_pRenderablesList->m_RenderGroupCounts[RENDER_GROUP_TRANSLUCENT_ENTITY];
		for( i=0; i < nTranslucent; ++i )
		{
			const model_t *pModel = pEntities[i].m_pRenderable->GetModel();
			if( pModel )
			{
				int nModelType = modelinfo->GetModelType( pModel );
				if( nModelType == mod_brush )
				{
					UpdateBrushModelLightmap( pEntities[i].m_pRenderable );
				}
			}
		}

		render->EndUpdateLightmaps();
	}
}


//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------
void CRendering3dView::DrawWorld( float waterZAdjust )
{
	VPROF_INCREMENT_COUNTER( "RenderWorld", 1 );
	VPROF_BUDGET( "DrawWorld", VPROF_BUDGETGROUP_WORLD_RENDERING );
	if( !r_drawopaqueworld.GetBool() )
	{
		return;
	}

	unsigned long engineFlags = BuildEngineDrawWorldListFlags( m_DrawFlags );

	render->DrawWorldLists( m_pWorldRenderList, engineFlags, waterZAdjust );
}


CMaterialReference g_material_WriteZ; //init'ed on by CViewRender::Init()

//-----------------------------------------------------------------------------
// Fakes per-entity clip planes on cards that don't support user clip planes.
//  Achieves the effect by drawing an invisible box that writes to the depth buffer
//  around the clipped area. It's not perfect, but better than nothing.
//-----------------------------------------------------------------------------
static void DrawClippedDepthBox( IClientRenderable *pEnt, float *pClipPlane )
{
//#define DEBUG_DRAWCLIPPEDDEPTHBOX //uncomment to draw the depth box as a colorful box

	static const int iQuads[6][5] = {	{ 0, 4, 6, 2, 0 }, //always an extra copy of first index at end to make some algorithms simpler
										{ 3, 7, 5, 1, 3 },
										{ 1, 5, 4, 0, 1 },
										{ 2, 6, 7, 3, 2 },
										{ 0, 2, 3, 1, 0 },
										{ 5, 7, 6, 4, 5 } };

	static const int iLines[12][2] = {	{ 0, 1 },
										{ 0, 2 },
										{ 0, 4 },
										{ 1, 3 },
										{ 1, 5 },
										{ 2, 3 },
										{ 2, 6 },
										{ 3, 7 },
										{ 4, 6 },
										{ 4, 5 },
										{ 5, 7 },
										{ 6, 7 } };


#ifdef DEBUG_DRAWCLIPPEDDEPTHBOX
	static const float fColors[6][3] = {	{ 1.0f, 0.0f, 0.0f },
											{ 0.0f, 1.0f, 1.0f },
											{ 0.0f, 1.0f, 0.0f },
											{ 1.0f, 0.0f, 1.0f },
											{ 0.0f, 0.0f, 1.0f },
											{ 1.0f, 1.0f, 0.0f } };
#endif

	
	

	Vector vNormal = *(Vector *)pClipPlane;
	float fPlaneDist = pClipPlane[3];

	Vector vMins, vMaxs;
	pEnt->GetRenderBounds( vMins, vMaxs );

	Vector vOrigin = pEnt->GetRenderOrigin();
	QAngle qAngles = pEnt->GetRenderAngles();
	
	Vector vForward, vUp, vRight;
	AngleVectors( qAngles, &vForward, &vRight, &vUp );

	Vector vPoints[8];
	vPoints[0] = vOrigin + (vForward * vMins.x) + (vRight * vMins.y) + (vUp * vMins.z);
	vPoints[1] = vOrigin + (vForward * vMaxs.x) + (vRight * vMins.y) + (vUp * vMins.z);
	vPoints[2] = vOrigin + (vForward * vMins.x) + (vRight * vMaxs.y) + (vUp * vMins.z);
	vPoints[3] = vOrigin + (vForward * vMaxs.x) + (vRight * vMaxs.y) + (vUp * vMins.z);
	vPoints[4] = vOrigin + (vForward * vMins.x) + (vRight * vMins.y) + (vUp * vMaxs.z);
	vPoints[5] = vOrigin + (vForward * vMaxs.x) + (vRight * vMins.y) + (vUp * vMaxs.z);
	vPoints[6] = vOrigin + (vForward * vMins.x) + (vRight * vMaxs.y) + (vUp * vMaxs.z);
	vPoints[7] = vOrigin + (vForward * vMaxs.x) + (vRight * vMaxs.y) + (vUp * vMaxs.z);

	int iClipped[8];
	float fDists[8];
	for( int i = 0; i != 8; ++i )
	{
		fDists[i] = vPoints[i].Dot( vNormal ) - fPlaneDist;
		iClipped[i] = (fDists[i] > 0.0f) ? 1 : 0;
	}

	Vector vSplitPoints[8][8]; //obviously there are only 12 lines, not 64 lines or 64 split points, but the indexing is way easier like this
	int iLineStates[8][8]; //0 = unclipped, 2 = wholly clipped, 3 = first point clipped, 4 = second point clipped

	//categorize lines and generate split points where needed
	for( int i = 0; i != 12; ++i )
	{
		const int *pPoints = iLines[i];
		int iLineState = (iClipped[pPoints[0]] + iClipped[pPoints[1]]);
		if( iLineState != 1 ) //either both points are clipped, or neither are clipped
		{
			iLineStates[pPoints[0]][pPoints[1]] = 
				iLineStates[pPoints[1]][pPoints[0]] = 
					iLineState;
		}
		else
		{
			//one point is clipped, the other is not
			if( iClipped[pPoints[0]] == 1 )
			{
				//first point was clipped, index 1 has the negative distance
				float fInvTotalDist = 1.0f / (fDists[pPoints[0]] - fDists[pPoints[1]]);
				vSplitPoints[pPoints[0]][pPoints[1]] = 
					vSplitPoints[pPoints[1]][pPoints[0]] =
						(vPoints[pPoints[1]] * (fDists[pPoints[0]] * fInvTotalDist)) - (vPoints[pPoints[0]] * (fDists[pPoints[1]] * fInvTotalDist));
				
				Assert( fabs( vNormal.Dot( vSplitPoints[pPoints[0]][pPoints[1]] ) - fPlaneDist ) < 0.01f );

				iLineStates[pPoints[0]][pPoints[1]] = 3;
				iLineStates[pPoints[1]][pPoints[0]] = 4;
			}
			else
			{
				//second point was clipped, index 0 has the negative distance
				float fInvTotalDist = 1.0f / (fDists[pPoints[1]] - fDists[pPoints[0]]);
				vSplitPoints[pPoints[0]][pPoints[1]] = 
					vSplitPoints[pPoints[1]][pPoints[0]] =
						(vPoints[pPoints[0]] * (fDists[pPoints[1]] * fInvTotalDist)) - (vPoints[pPoints[1]] * (fDists[pPoints[0]] * fInvTotalDist));

				Assert( fabs( vNormal.Dot( vSplitPoints[pPoints[0]][pPoints[1]] ) - fPlaneDist ) < 0.01f );

				iLineStates[pPoints[0]][pPoints[1]] = 4;
				iLineStates[pPoints[1]][pPoints[0]] = 3;
			}
		}
	}


	CMatRenderContextPtr pRenderContext( materials );
	
#ifdef DEBUG_DRAWCLIPPEDDEPTHBOX
	pRenderContext->Bind( materials->FindMaterial( "debug/debugvertexcolor", TEXTURE_GROUP_OTHER ), NULL );
#else
	pRenderContext->Bind( g_material_WriteZ, NULL );
#endif

	CMeshBuilder meshBuilder;
	IMesh* pMesh = pRenderContext->GetDynamicMesh( false );
	meshBuilder.Begin( pMesh, MATERIAL_TRIANGLES, 18 ); //6 sides, possible one cut per side. Any side is capable of having 3 tri's. Lots of padding for things that aren't possible

	//going to draw as a collection of triangles, arranged as a triangle fan on each side
	for( int i = 0; i != 6; ++i )
	{
		const int *pPoints = iQuads[i];

		//can't start the fan on a wholly clipped line, so seek to one that isn't
		int j = 0;
		do
		{
			if( iLineStates[pPoints[j]][pPoints[j+1]] != 2 ) //at least part of this line will be drawn
				break;

			++j;
		} while( j != 3 );

		if( j == 3 ) //not enough lines to even form a triangle
			continue;

		float *pStartPoint = 0;
		float *pTriangleFanPoints[4]; //at most, one of our fans will have 5 points total, with the first point being stored separately as pStartPoint
		int iTriangleFanPointCount = 1; //the switch below creates the first for sure
		
		//figure out how to start the fan
		switch( iLineStates[pPoints[j]][pPoints[j+1]] )
		{
		case 0: //uncut
			pStartPoint = &vPoints[pPoints[j]].x;
			pTriangleFanPoints[0] = &vPoints[pPoints[j+1]].x;
			break;

		case 4: //second index was clipped
			pStartPoint = &vPoints[pPoints[j]].x;
			pTriangleFanPoints[0] = &vSplitPoints[pPoints[j]][pPoints[j+1]].x;
			break;

		case 3: //first index was clipped
			pStartPoint = &vSplitPoints[pPoints[j]][pPoints[j+1]].x;
			pTriangleFanPoints[0] = &vPoints[pPoints[j + 1]].x;
			break;

		default:
			Assert( false );
			break;
		};

		for( ++j; j != 3; ++j ) //add end points for the rest of the indices, we're assembling a triangle fan
		{
			switch( iLineStates[pPoints[j]][pPoints[j+1]] )
			{
			case 0: //uncut line, normal endpoint
				pTriangleFanPoints[iTriangleFanPointCount] = &vPoints[pPoints[j+1]].x;
				++iTriangleFanPointCount;
				break;

			case 2: //wholly cut line, no endpoint
				break;

			case 3: //first point is clipped, normal endpoint
				//special case, adds start and end point
				pTriangleFanPoints[iTriangleFanPointCount] = &vSplitPoints[pPoints[j]][pPoints[j+1]].x;
				++iTriangleFanPointCount;

				pTriangleFanPoints[iTriangleFanPointCount] = &vPoints[pPoints[j+1]].x;
				++iTriangleFanPointCount;
				break;

			case 4: //second point is clipped
				pTriangleFanPoints[iTriangleFanPointCount] = &vSplitPoints[pPoints[j]][pPoints[j+1]].x;
				++iTriangleFanPointCount;
				break;

			default:
				Assert( false );
				break;
			};
		}
		
		//special case endpoints, half-clipped lines have a connecting line between them and the next line (first line in this case)
		switch( iLineStates[pPoints[j]][pPoints[j+1]] )
		{
		case 3:
		case 4:
			pTriangleFanPoints[iTriangleFanPointCount] = &vSplitPoints[pPoints[j]][pPoints[j+1]].x;
			++iTriangleFanPointCount;
			break;
		};

		Assert( iTriangleFanPointCount <= 4 );

		//add the fan to the mesh
		int iLoopStop = iTriangleFanPointCount - 1;
		for( int k = 0; k != iLoopStop; ++k )
		{
			meshBuilder.Position3fv( pStartPoint );
#ifdef DEBUG_DRAWCLIPPEDDEPTHBOX
			float fHalfColors[3] = { fColors[i][0] * 0.5f, fColors[i][1] * 0.5f, fColors[i][2] * 0.5f };
			meshBuilder.Color3fv( fHalfColors );
#endif
			meshBuilder.AdvanceVertex();
			
			meshBuilder.Position3fv( pTriangleFanPoints[k] );
#ifdef DEBUG_DRAWCLIPPEDDEPTHBOX
			meshBuilder.Color3fv( fColors[i] );
#endif
			meshBuilder.AdvanceVertex();

			meshBuilder.Position3fv( pTriangleFanPoints[k+1] );
#ifdef DEBUG_DRAWCLIPPEDDEPTHBOX
			meshBuilder.Color3fv( fColors[i] );
#endif
			meshBuilder.AdvanceVertex();
		}
	}

	meshBuilder.End();
	pMesh->Draw();
	pRenderContext->Flush( false );
}


//-----------------------------------------------------------------------------
// Draws all opaque renderables in leaves that were rendered
//-----------------------------------------------------------------------------
static inline void DrawOpaqueRenderable( IClientRenderable *pEnt, bool bTwoPass, ERenderDepthMode DepthMode, int nDefaultFlags = 0 )
{
	tmZone( TELEMETRY_LEVEL0, TMZF_NONE, "%s", __FUNCTION__ );
	if ( DepthMode != DEPTH_MODE_SHADOW && DepthMode != DEPTH_MODE_SSA0 )
		ShadowMapsDX12_PrepareStaticPropReceiver( pEnt );

	float color[3];

	pEnt->GetColorModulation( color );
	render->SetColorModulation(	color );

	int flags = nDefaultFlags | STUDIO_RENDER;
	if ( bTwoPass )
	{
		flags |= STUDIO_TWOPASS;
	}

	if ( DepthMode == DEPTH_MODE_SHADOW )
	{
		flags |= STUDIO_SHADOWDEPTHTEXTURE;
	}
	else if ( DepthMode == DEPTH_MODE_SSA0 )
	{
		flags |= STUDIO_SSAODEPTHTEXTURE;
	}

	float *pRenderClipPlane = NULL;
	if( r_entityclips.GetBool() )
		pRenderClipPlane = pEnt->GetRenderClipPlane();

	if( pRenderClipPlane )	
	{
		CMatRenderContextPtr pRenderContext( materials );
		if( !materials->UsingFastClipping() ) //do NOT change the fast clip plane mid-scene, depth problems result. Regular user clip planes are fine though
			pRenderContext->PushCustomClipPlane( pRenderClipPlane );
		else
			DrawClippedDepthBox( pEnt, pRenderClipPlane );
		Assert( view->GetCurrentlyDrawingEntity() == NULL );
		view->SetCurrentlyDrawingEntity( pEnt->GetIClientUnknown()->GetBaseEntity() );
		pEnt->DrawModel( flags );
		view->SetCurrentlyDrawingEntity( NULL );
		if( pRenderClipPlane && !materials->UsingFastClipping() )	
			pRenderContext->PopCustomClipPlane();
	}
	else
	{
		Assert( view->GetCurrentlyDrawingEntity() == NULL );
		view->SetCurrentlyDrawingEntity( pEnt->GetIClientUnknown()->GetBaseEntity() );
		pEnt->DrawModel( flags );
		view->SetCurrentlyDrawingEntity( NULL );
	}
}

#if defined( L4D2 )
// Scene lists carry the game-owned alpha; shadow-depth and motion-vector passes draw the bare renderable.
static inline void DrawOpaqueRenderable( const CClientRenderablesList::CEntry &entry,
	ERenderDepthMode DepthMode, int nDefaultFlags = 0 )
{
	if ( entry.m_bL4D2GameOwnedAlpha ) render->SetBlend( entry.m_nL4D2Alpha / 255.0f );
	DrawOpaqueRenderable( entry.m_pRenderable, entry.m_TwoPass != 0, DepthMode, nDefaultFlags );
}
#endif

//-------------------------------------


ConVar r_drawopaquestaticpropslast( "r_drawopaquestaticpropslast", "0", 0, "Whether opaque static props are rendered after non-npcs" );

#define DEBUG_BUCKETS 0

#if DEBUG_BUCKETS
ConVar r_drawopaque_old( "r_drawopaque_old", "0", 0, "Whether old unbucketed technique is used" );
ConVar r_drawopaquesbucket( "r_drawopaquesbucket", "0", FCVAR_CHEAT, "Draw only specific bucket: positive - props, negative - ents" );
ConVar r_drawopaquesbucket_stats( "r_drawopaquesbucket_stats", "0", FCVAR_CHEAT, "Draw distribution of props/ents in the buckets" );
#endif


static void DrawOpaqueRenderables_DrawBrushModels( CClientRenderablesList::CEntry *pEntitiesBegin, CClientRenderablesList::CEntry *pEntitiesEnd, ERenderDepthMode DepthMode )
{
	for( CClientRenderablesList::CEntry *itEntity = pEntitiesBegin; itEntity < pEntitiesEnd; ++ itEntity )
	{
#if defined( L4D2 )
		DrawOpaqueRenderable( *itEntity, DepthMode );
#else
		Assert( !itEntity->m_TwoPass );
		DrawOpaqueRenderable( itEntity->m_pRenderable, false, DepthMode );
#endif
	}
}

static void DrawOpaqueRenderables_DrawStaticProps( CClientRenderablesList::CEntry *pEntitiesBegin, CClientRenderablesList::CEntry *pEntitiesEnd, ERenderDepthMode DepthMode, bool bContactDepthReplay = false )
{
	if ( pEntitiesEnd == pEntitiesBegin )
		return;

	float one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	render->SetColorModulation(	one );
	render->SetBlend( 1.0f );
	
	const int MAX_STATICS_PER_BATCH = 512;
	IClientRenderable *pStatics[ MAX_STATICS_PER_BATCH ];
	
	int numScheduled = 0, numAvailable = MAX_STATICS_PER_BATCH;
	CMatRenderContextPtr pRenderContext( materials );

	for( CClientRenderablesList::CEntry *itEntity = pEntitiesBegin; itEntity < pEntitiesEnd; ++ itEntity )
	{
		if ( itEntity->m_pRenderable )
			/**/;
		else
			continue;

		if ( !bContactDepthReplay && g_pStudioStatsEntity != NULL && g_CurrentViewID == VIEW_MAIN && itEntity->m_pRenderable == g_pStudioStatsEntity )
		{
#if defined( L4D2 )
			DrawOpaqueRenderable( *itEntity, DepthMode, STUDIO_GENERATE_STATS );
#else
			DrawOpaqueRenderable( itEntity->m_pRenderable, false, DepthMode, STUDIO_GENERATE_STATS );
#endif
			continue;
		}

#if defined( L4D2 )
		if ( DepthMode == DEPTH_MODE_SHADOW && SkipFlashlightCaster( itEntity->m_pRenderable ) )
			continue;
#endif
		if ( DepthMode != DEPTH_MODE_SHADOW && DepthMode != DEPTH_MODE_SSA0 )
			ShadowMapsDX12_PrepareStaticPropReceiver( itEntity->m_pRenderable );
		if ( DepthMode == DEPTH_MODE_NORMAL && ShadowMapsDX12_PropCulled( itEntity->m_pRenderable, pRenderContext ) )
			continue;
		pStatics[ numScheduled ++ ] = itEntity->m_pRenderable;
		if ( -- numAvailable > 0 )
			continue; // place a hint for compiler to predict more common case in the loop
		
		staticpropmgr->DrawStaticProps( pStatics, numScheduled, DepthMode, vcollide_wireframe.GetBool() );
		numScheduled = 0;
		numAvailable = MAX_STATICS_PER_BATCH;
	}
	
	if ( numScheduled )
		staticpropmgr->DrawStaticProps( pStatics, numScheduled, DepthMode, vcollide_wireframe.GetBool() );
}

static void DrawOpaqueRenderables_Range( CClientRenderablesList::CEntry *pEntitiesBegin, CClientRenderablesList::CEntry *pEntitiesEnd, ERenderDepthMode DepthMode, bool bSkipNPCs = false )
{
	for( CClientRenderablesList::CEntry *itEntity = pEntitiesBegin; itEntity < pEntitiesEnd; ++ itEntity )
	{
		if ( !itEntity->m_pRenderable )
			continue;
		if ( bSkipNPCs )
		{
			C_BaseEntity *pEntity = itEntity->m_pRenderable->GetIClientUnknown()->GetBaseEntity();
			if ( pEntity && pEntity->IsNPC() )
				continue;
		}
#if defined( L4D2 )
		if ( DepthMode == DEPTH_MODE_SHADOW && SkipFlashlightCaster( itEntity->m_pRenderable ) )
			continue;
		DrawOpaqueRenderable( *itEntity, DepthMode );
#else
		DrawOpaqueRenderable( itEntity->m_pRenderable, ( itEntity->m_TwoPass != 0 ), DepthMode );
#endif
	}
}

void CRendering3dView::DrawOpaqueRenderables( ERenderDepthMode DepthMode, bool bContactDepthReplay )
{
	VPROF_BUDGET("CViewRender::DrawOpaqueRenderables", "DrawOpaqueRenderables" );

	if( !r_drawopaquerenderables.GetBool() )
		return;

	if( !m_pMainView->ShouldDrawEntities() )
		return;

	render->SetBlend( 1 );

	//
	// Prepare to iterate over all leaves that were visible, and draw opaque things in them.	
	//
	RopeManager()->ResetRenderCache();
	g_pParticleSystemMgr->ResetRenderCache();

	//bool const bDrawopaquestaticpropslast = r_drawopaquestaticpropslast.GetBool();

	
	//
	// First do the brush models
	//
	{
		CClientRenderablesList::CEntry *pEntitiesBegin, *pEntitiesEnd;
		pEntitiesBegin = m_pRenderablesList->m_RenderGroups[RENDER_GROUP_OPAQUE_BRUSH];
		pEntitiesEnd = pEntitiesBegin + m_pRenderablesList->m_RenderGroupCounts[RENDER_GROUP_OPAQUE_BRUSH];
		DrawOpaqueRenderables_DrawBrushModels( pEntitiesBegin, pEntitiesEnd, DepthMode );
	}



#if DEBUG_BUCKETS
	{
		con_nprint_s nxPrn = { 0 };
		nxPrn.index = 16;
		nxPrn.time_to_live = -1;
		nxPrn.color[0] = 0.9f, nxPrn.color[1] = 1.0f, nxPrn.color[2] = 0.9f;
		nxPrn.fixed_width_font = true;

		engine->Con_NXPrintf( &nxPrn, "Draw Opaque Technique : NEW" );
		if ( r_drawopaque_old.GetBool() )
		{

			engine->Con_NXPrintf( &nxPrn, "Draw Opaque Technique : OLD" );

			// now the static props
			{
				for ( int bucket = RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS - 1; bucket -- > 0; )
				{
					CClientRenderablesList::CEntry
						* const pEntitiesBegin = m_pRenderablesList->m_RenderGroups[ RENDER_GROUP_OPAQUE_STATIC_HUGE + 2 * bucket ],
						* const pEntitiesEnd = pEntitiesBegin + m_pRenderablesList->m_RenderGroupCounts[ RENDER_GROUP_OPAQUE_STATIC_HUGE + 2 * bucket ];
					DrawOpaqueRenderables_DrawStaticProps( pEntitiesBegin, pEntitiesEnd, DepthMode, bContactDepthReplay );
				}
			}

			// now the other opaque entities
			for ( int bucket = RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS - 1; bucket -- > 0; )
			{
				CClientRenderablesList::CEntry
					* const pEntitiesBegin = m_pRenderablesList->m_RenderGroups[ RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket ],
					* const pEntitiesEnd = pEntitiesBegin + m_pRenderablesList->m_RenderGroupCounts[ RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket ];
				DrawOpaqueRenderables_Range( pEntitiesBegin, pEntitiesEnd, DepthMode, false );
			}

			//
			// Ropes and particles
			//
			RopeManager()->DrawRenderCache( bShadowDepth );
			g_pParticleSystemMgr->DrawRenderCache( bShadowDepth );

			return;
		}
	}
#endif



	//
	// Sort everything that's not a static prop
	//
	int numOpaqueEnts = 0;
	for ( int bucket = 0; bucket < RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS; ++ bucket )
		numOpaqueEnts += m_pRenderablesList->m_RenderGroupCounts[ RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket ];

	CUtlVector< CClientRenderablesList::CEntry > arrRenderEntsNpcsFirst( (CClientRenderablesList::CEntry *)_alloca( numOpaqueEnts * sizeof( CClientRenderablesList::CEntry ) ), numOpaqueEnts, numOpaqueEnts );
	int numNpcs = 0;

	for ( int bucket = 0; bucket < RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS; ++ bucket )
	{
		for( CClientRenderablesList::CEntry
			* const pEntitiesBegin = m_pRenderablesList->m_RenderGroups[ RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket ],
			* const pEntitiesEnd = pEntitiesBegin + m_pRenderablesList->m_RenderGroupCounts[ RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket ],
			*itEntity = pEntitiesBegin; itEntity < pEntitiesEnd; ++ itEntity )
		{
			C_BaseEntity *pEntity = itEntity->m_pRenderable ? itEntity->m_pRenderable->GetIClientUnknown()->GetBaseEntity() : NULL;
			if ( pEntity && pEntity->IsNPC() )
				arrRenderEntsNpcsFirst[ numNpcs++ ] = *itEntity;
		}
	}


	//
	// Draw static props + opaque entities from the biggest bucket to the smallest
	//
	{
		CClientRenderablesList::CEntry * pEnts[ RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS ][2];
		CClientRenderablesList::CEntry * pProps[ RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS ][2];

		for ( int bucket = 0; bucket < RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS; ++ bucket )
		{
			pEnts[bucket][0] = m_pRenderablesList->m_RenderGroups[ RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket ];
			pEnts[bucket][1] = pEnts[bucket][0] + m_pRenderablesList->m_RenderGroupCounts[ RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket ];
			
			pProps[bucket][0] = m_pRenderablesList->m_RenderGroups[ RENDER_GROUP_OPAQUE_STATIC_HUGE + 2 * bucket ];
			pProps[bucket][1] = pProps[bucket][0] + m_pRenderablesList->m_RenderGroupCounts[ RENDER_GROUP_OPAQUE_STATIC_HUGE + 2 * bucket ];

			// Render sequence debugging
			#if DEBUG_BUCKETS
 			if ( r_drawopaquesbucket_stats.GetBool() )
			{
				con_nprint_s nxPrn = { 0 };
				nxPrn.index = 20 + bucket * 3;
				nxPrn.time_to_live = -1;
				nxPrn.color[0] = 0.9f, nxPrn.color[1] = 1.0f, nxPrn.color[2] = 0.9f;
				nxPrn.fixed_width_font = true;
				
				if ( bDrawopaquestaticpropslast )
					engine->Con_NXPrintf( &nxPrn, "[ %2d  ]  Ents : %3d", bucket + 1, pEnts[bucket][1] - pEnts[bucket][0] ),
					++ nxPrn.index,
					engine->Con_NXPrintf( &nxPrn, "[ %2d  ]  Props: %3d", bucket + 1, pProps[bucket][1] - pProps[bucket][0] );
				else
					engine->Con_NXPrintf( &nxPrn, "[ %2d  ]  Props: %3d", bucket + 1, pProps[bucket][1] - pProps[bucket][0] ),
					++ nxPrn.index,
					engine->Con_NXPrintf( &nxPrn, "[ %2d  ]  Ents : %3d", bucket + 1, pEnts[bucket][1] - pEnts[bucket][0] );
			}
			#endif
		}


#if DEBUG_BUCKETS
		if ( int iBucket = r_drawopaquesbucket.GetInt() )
		{
			if ( iBucket > 0 && iBucket <= RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS )
			{
				DrawOpaqueRenderables_Range( pEnts[iBucket - 1][0], pEnts[iBucket - 1][1], DepthMode, true );
			}
			if ( iBucket < 0 && iBucket >= -RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS )
			{
				DrawOpaqueRenderables_DrawStaticProps( pProps[- 1 - iBucket][0], pProps[- 1 - iBucket][1], DepthMode, bContactDepthReplay );
			}
		}
		else
#endif

		for ( int bucket = 0; bucket < RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS; ++ bucket )
		{
			// PVS-Studio pointed out that the two sides of the if/else were identical. Fixing
			// this long-broken behavior would change rendering, so I fixed the code but
			// commented out the new behavior. Uncomment the if statement and else block
			// when needed.
			//if ( bDrawopaquestaticpropslast )
			{
				DrawOpaqueRenderables_Range( pEnts[bucket][0], pEnts[bucket][1], DepthMode, true );
				DrawOpaqueRenderables_DrawStaticProps( pProps[bucket][0], pProps[bucket][1], DepthMode, bContactDepthReplay );
			}
			/*else
			{
				DrawOpaqueRenderables_DrawStaticProps( pProps[bucket][0], pProps[bucket][1], DepthMode, bContactDepthReplay );
				DrawOpaqueRenderables_Range( pEnts[bucket][0], pEnts[bucket][1], DepthMode, true );
			}*/
		}


	}	

	//
	// Draw NPCs now
	//
	DrawOpaqueRenderables_Range( arrRenderEntsNpcsFirst.Base(), arrRenderEntsNpcsFirst.Base() + numNpcs, DepthMode, false );

	//
	// Ropes and particles
	//
	RopeManager()->DrawRenderCache( DepthMode );
	g_pParticleSystemMgr->DrawRenderCache( DepthMode );
}


//-----------------------------------------------------------------------------
// Renders all translucent world + detail objects in a particular set of leaves
//-----------------------------------------------------------------------------
void CRendering3dView::DrawTranslucentWorldInLeaves( bool bShadowDepth )
{
	VPROF_BUDGET( "CViewRender::DrawTranslucentWorldInLeaves", VPROF_BUDGETGROUP_WORLD_RENDERING );
	const ClientWorldListInfo_t& info = *m_pWorldListInfo;
	for( int iCurLeafIndex = info.m_LeafCount - 1; iCurLeafIndex >= 0; iCurLeafIndex-- )
	{
		int nActualLeafIndex = info.m_pActualLeafIndex ? info.m_pActualLeafIndex[ iCurLeafIndex ] : iCurLeafIndex;
		Assert( nActualLeafIndex != INVALID_LEAF_INDEX );
		if ( render->LeafContainsTranslucentSurfaces( m_pWorldRenderList, nActualLeafIndex, m_DrawFlags ) )
		{
			// Now draw the surfaces in this leaf
			render->DrawTranslucentSurfaces( m_pWorldRenderList, nActualLeafIndex, m_DrawFlags, bShadowDepth );
		}
	}
}


//-----------------------------------------------------------------------------
// Renders all translucent world + detail objects in a particular set of leaves
//-----------------------------------------------------------------------------
void CRendering3dView::DrawTranslucentWorldAndDetailPropsInLeaves( int iCurLeafIndex, int iFinalLeafIndex, int nEngineDrawFlags, int &nDetailLeafCount, LeafIndex_t* pDetailLeafList, bool bShadowDepth )
{
	VPROF_BUDGET( "CViewRender::DrawTranslucentWorldAndDetailPropsInLeaves", VPROF_BUDGETGROUP_WORLD_RENDERING );
	const ClientWorldListInfo_t& info = *m_pWorldListInfo;
	for( ; iCurLeafIndex >= iFinalLeafIndex; iCurLeafIndex-- )
	{
		int nActualLeafIndex = info.m_pActualLeafIndex ? info.m_pActualLeafIndex[ iCurLeafIndex ] : iCurLeafIndex;
		Assert( nActualLeafIndex != INVALID_LEAF_INDEX );
		if ( render->LeafContainsTranslucentSurfaces( m_pWorldRenderList, nActualLeafIndex, nEngineDrawFlags ) )
		{
			// First draw any queued-up detail props from previously visited leaves
			DetailObjectSystem()->RenderTranslucentDetailObjects( CurrentViewOrigin(), CurrentViewForward(), CurrentViewRight(), CurrentViewUp(), nDetailLeafCount, pDetailLeafList );
			nDetailLeafCount = 0;

			// Now draw the surfaces in this leaf
			render->DrawTranslucentSurfaces( m_pWorldRenderList, nActualLeafIndex, nEngineDrawFlags, bShadowDepth );
		}

		// Queue up detail props that existed in this leaf
		if ( ClientLeafSystem()->ShouldDrawDetailObjectsInLeaf( info.m_pLeafList[iCurLeafIndex], m_pMainView->BuildWorldListsNumber() ) )
		{
			pDetailLeafList[nDetailLeafCount] = info.m_pLeafList[iCurLeafIndex];
			++nDetailLeafCount;
		}
	}
}


//-----------------------------------------------------------------------------
// Renders all translucent entities in the render list
//-----------------------------------------------------------------------------
#if defined( L4D2 )
static inline void DrawTranslucentRenderable( const CClientRenderablesList::CEntry &entry,
	bool bShadowDepth, bool bIgnoreDepth )
#else
static inline void DrawTranslucentRenderable( IClientRenderable *pEnt, bool twoPass, bool bShadowDepth, bool bIgnoreDepth )
#endif
{
#if defined( L4D2 )
	IClientRenderable *pEnt = entry.m_pRenderable;
	const bool twoPass = entry.m_TwoPass != 0;
	const float blend = entry.m_bL4D2GameOwnedAlpha ?
		entry.m_nL4D2Alpha / 255.0f : static_cast< float >( pEnt->GetFxBlend() / 255.0f );
#else
	// Determine blending amount and tell engine
	float blend = (float)( pEnt->GetFxBlend() / 255.0f );
#endif

	// Totally gone
	if ( blend <= 0.0f )
		return;

#if defined( L4D2 )
	if ( ( entry.m_bL4D2GameOwnedAlpha ? entry.m_bL4D2IgnoreZ : pEnt->IgnoresZBuffer() ) != bIgnoreDepth )
#else
	if ( pEnt->IgnoresZBuffer() != bIgnoreDepth )
#endif
		return;

	// Tell engine
	render->SetBlend( blend );

	float color[3];
	pEnt->GetColorModulation( color );
	render->SetColorModulation(	color );

	int flags = STUDIO_RENDER | STUDIO_TRANSPARENCY;
	if ( twoPass )
		flags |= STUDIO_TWOPASS;

	if ( bShadowDepth )
		flags |= STUDIO_SHADOWDEPTHTEXTURE;
	if ( !bShadowDepth ) ShadowMapsDX12_PrepareStaticPropReceiver( pEnt );

	float *pRenderClipPlane = NULL;
	if( r_entityclips.GetBool() )
		pRenderClipPlane = pEnt->GetRenderClipPlane();

	if( pRenderClipPlane )	
	{
		CMatRenderContextPtr pRenderContext( materials );
		if( !materials->UsingFastClipping() ) //do NOT change the fast clip plane mid-scene, depth problems result. Regular user clip planes are fine though
			pRenderContext->PushCustomClipPlane( pRenderClipPlane );
		else
			DrawClippedDepthBox( pEnt, pRenderClipPlane );
		Assert( view->GetCurrentlyDrawingEntity() == NULL );
		view->SetCurrentlyDrawingEntity( pEnt->GetIClientUnknown()->GetBaseEntity() );
		pEnt->DrawModel( flags );
		view->SetCurrentlyDrawingEntity( NULL );

		if( pRenderClipPlane && !materials->UsingFastClipping() )	
			pRenderContext->PopCustomClipPlane();
	}
	else
	{
		Assert( view->GetCurrentlyDrawingEntity() == NULL );
		view->SetCurrentlyDrawingEntity( pEnt->GetIClientUnknown()->GetBaseEntity() );
		pEnt->DrawModel( flags );
		view->SetCurrentlyDrawingEntity( NULL );
	}
}


//-----------------------------------------------------------------------------
// Renders all translucent entities in the render list
//-----------------------------------------------------------------------------
void CRendering3dView::DrawTranslucentRenderablesNoWorld( bool bInSkybox )
{
	VPROF( "CViewRender::DrawTranslucentRenderablesNoWorld" );

	if ( !m_pMainView->ShouldDrawEntities() || !r_drawtranslucentrenderables.GetBool() )
		return;

	// Draw the particle singletons.
	DrawParticleSingletons( bInSkybox );

	bool bShadowDepth = (m_DrawFlags & ( DF_SHADOW_DEPTH_MAP | DF_SSAO_DEPTH_PASS ) ) != 0;

	CClientRenderablesList::CEntry *pEntities = m_pRenderablesList->m_RenderGroups[RENDER_GROUP_TRANSLUCENT_ENTITY];
	int iCurTranslucentEntity = m_pRenderablesList->m_RenderGroupCounts[RENDER_GROUP_TRANSLUCENT_ENTITY] - 1;

	while( iCurTranslucentEntity >= 0 )
	{
		IClientRenderable *pRenderable = pEntities[iCurTranslucentEntity].m_pRenderable;
		if ( pRenderable->UsesPowerOfTwoFrameBufferTexture() )
		{
			UpdateRefractTexture();
		}

		if ( pRenderable->UsesFullFrameBufferTexture() )
		{
			UpdateScreenEffectTexture();
		}

#if defined( L4D2 )
		DrawTranslucentRenderable( pEntities[iCurTranslucentEntity], bShadowDepth, false );
#else
		DrawTranslucentRenderable( pRenderable, pEntities[iCurTranslucentEntity].m_TwoPass != 0, bShadowDepth, false );
#endif
		--iCurTranslucentEntity;
	}

	// Reset the blend state.
	render->SetBlend( 1 );
}


//-----------------------------------------------------------------------------
// Renders all translucent entities in the render list that ignore the Z buffer
//-----------------------------------------------------------------------------
void CRendering3dView::DrawNoZBufferTranslucentRenderables( void )
{
	VPROF( "CViewRender::DrawNoZBufferTranslucentRenderables" );

	if ( !m_pMainView->ShouldDrawEntities() || !r_drawtranslucentrenderables.GetBool() )
		return;

	bool bShadowDepth = (m_DrawFlags & ( DF_SHADOW_DEPTH_MAP | DF_SSAO_DEPTH_PASS ) ) != 0;

	CClientRenderablesList::CEntry *pEntities = m_pRenderablesList->m_RenderGroups[RENDER_GROUP_TRANSLUCENT_ENTITY];
	int iCurTranslucentEntity = m_pRenderablesList->m_RenderGroupCounts[RENDER_GROUP_TRANSLUCENT_ENTITY] - 1;

	while( iCurTranslucentEntity >= 0 )
	{
		IClientRenderable *pRenderable = pEntities[iCurTranslucentEntity].m_pRenderable;
		if ( pRenderable->UsesPowerOfTwoFrameBufferTexture() )
		{
			UpdateRefractTexture();
		}

		if ( pRenderable->UsesFullFrameBufferTexture() )
		{
			UpdateScreenEffectTexture();
		}

#if defined( L4D2 )
		DrawTranslucentRenderable( pEntities[iCurTranslucentEntity], bShadowDepth, true );
#else
		DrawTranslucentRenderable( pRenderable, pEntities[iCurTranslucentEntity].m_TwoPass != 0, bShadowDepth, true );
#endif
		--iCurTranslucentEntity;
	}

	// Reset the blend state.
	render->SetBlend( 1 );
}



//-----------------------------------------------------------------------------
// Renders all translucent world, entities, and detail objects in a particular set of leaves
//-----------------------------------------------------------------------------
void CRendering3dView::DrawTranslucentRenderables( bool bInSkybox, bool bShadowDepth )
{
	const ClientWorldListInfo_t& info = *m_pWorldListInfo;

#ifdef PORTAL //if we're in the portal mod, we need to make a detour so we can render portal views using stencil areas
	if( ShouldDrawPortals() ) //no recursive stencil views during skybox rendering (although we might be drawing a skybox while already in a recursive stencil view)
	{
		int iDrawFlagsBackup = m_DrawFlags;

		if( g_pPortalRender->DrawPortalsUsingStencils( (CViewRender *)m_pMainView ) )// @MULTICORE (toml 8/10/2006): remove this hack cast
		{
			m_DrawFlags = iDrawFlagsBackup;

			//reset visibility
			unsigned int iVisFlags = 0;
			m_pMainView->SetupVis( *this, iVisFlags, m_pCustomVisibility );		

			//recreate drawlists (since I can't find an easy way to backup the originals)
			{
				SafeRelease( m_pWorldRenderList );
				SafeRelease( m_pWorldListInfo );
				BuildWorldRenderLists( ((m_DrawFlags & DF_DRAW_ENTITITES) != 0), m_pCustomVisibility ? m_pCustomVisibility->m_iForceViewLeaf : -1, false );

				AssertMsg( m_DrawFlags & DF_DRAW_ENTITITES, "It shouldn't be possible to get here if this wasn't set, needs special case investigation" );
				for( int i = m_pRenderablesList->m_RenderGroupCounts[RENDER_GROUP_TRANSLUCENT_ENTITY]; --i >= 0; )
				{
					m_pRenderablesList->m_RenderGroups[RENDER_GROUP_TRANSLUCENT_ENTITY][i].m_pRenderable->ComputeFxBlend();
				}
			}

			if( r_depthoverlay.GetBool() )
			{
				CMatRenderContextPtr pRenderContext( materials );
				ITexture *pDepthTex = GetFullFrameDepthTexture();

				IMaterial *pMaterial = materials->FindMaterial( "debug/showz", TEXTURE_GROUP_OTHER, true );
				pMaterial->IncrementReferenceCount();
				IMaterialVar *BaseTextureVar = pMaterial->FindVar( "$basetexture", NULL, false );
				IMaterialVar *pDepthInAlpha = NULL;
				if( IsPC() )
				{
					pDepthInAlpha = pMaterial->FindVar( "$ALPHADEPTH", NULL, false );
					pDepthInAlpha->SetIntValue( 1 );
				}

				BaseTextureVar->SetTextureValue( pDepthTex );

				pRenderContext->OverrideDepthEnable( true, false ); //don't write to depth, or else we'll never see translucents
				pRenderContext->DrawScreenSpaceQuad( pMaterial );
				pRenderContext->OverrideDepthEnable( false, true );
				pMaterial->DecrementReferenceCount();
			}
		}
		else
		{
			//done recursing in, time to go back out and do translucents
			CMatRenderContextPtr pRenderContext( materials );		

			UpdateFullScreenDepthTexture();
		}
	}
#else
	{
		//opaques generally write depth, and translucents generally don't.
		//So immediately after opaques are done is the best time to snap off the depth buffer to a texture.
		switch ( g_CurrentViewID )
		{				 
		case VIEW_MAIN:
#ifdef _X360
		case VIEW_INTRO_CAMERA:
		case VIEW_INTRO_PLAYER:
#endif
			UpdateFullScreenDepthTexture();
			break;

		default:
			materials->GetRenderContext()->SetFullScreenDepthTextureValidityFlag( false );
			break;
		}
	}
#endif

	if ( !r_drawtranslucentworld.GetBool() )
	{
		DrawTranslucentRenderablesNoWorld( bInSkybox );
		return;
	}

	VPROF_BUDGET( "CViewRender::DrawTranslucentRenderables", "DrawTranslucentRenderables" );
	int iPrevLeaf = info.m_LeafCount - 1;
	int nDetailLeafCount = 0;
	LeafIndex_t *pDetailLeafList = (LeafIndex_t*)stackalloc( info.m_LeafCount * sizeof(LeafIndex_t) );

// 	bool bDrawUnderWater = (nFlags & DF_RENDER_UNDERWATER) != 0;
// 	bool bDrawAboveWater = (nFlags & DF_RENDER_ABOVEWATER) != 0;
// 	bool bDrawWater = (nFlags & DF_RENDER_WATER) != 0;
// 	bool bClipSkybox = (nFlags & DF_CLIP_SKYBOX ) != 0;
	unsigned long nEngineDrawFlags = BuildEngineDrawWorldListFlags( m_DrawFlags & ~DF_DRAWSKYBOX );

	DetailObjectSystem()->BeginTranslucentDetailRendering();

	if ( m_pMainView->ShouldDrawEntities() && r_drawtranslucentrenderables.GetBool() )
	{
		MDLCACHE_CRITICAL_SECTION();
		// Draw the particle singletons.
		DrawParticleSingletons( bInSkybox );

		CClientRenderablesList::CEntry *pEntities = m_pRenderablesList->m_RenderGroups[RENDER_GROUP_TRANSLUCENT_ENTITY];
		int iCurTranslucentEntity = m_pRenderablesList->m_RenderGroupCounts[RENDER_GROUP_TRANSLUCENT_ENTITY] - 1;

		bool bRenderingWaterRenderTargets = m_DrawFlags & ( DF_RENDER_REFRACTION | DF_RENDER_REFLECTION );

		while( iCurTranslucentEntity >= 0 )
		{
			// Seek the current leaf up to our current translucent-entity leaf.
			int iThisLeaf = pEntities[iCurTranslucentEntity].m_iWorldListInfoLeaf;

			// First draw the translucent parts of the world up to and including those in this leaf
			DrawTranslucentWorldAndDetailPropsInLeaves( iPrevLeaf, iThisLeaf, nEngineDrawFlags, nDetailLeafCount, pDetailLeafList, bShadowDepth );

			// We're traversing the leaf list backwards to get the appropriate sort ordering (back to front)
			iPrevLeaf = iThisLeaf - 1;

			// Draw all the translucent entities with this leaf.
			int nLeaf = info.m_pLeafList[iThisLeaf];

			bool bDrawDetailProps = ClientLeafSystem()->ShouldDrawDetailObjectsInLeaf( nLeaf, m_pMainView->BuildWorldListsNumber() );
			if ( bDrawDetailProps )
			{
				// Draw detail props up to but not including this leaf
				Assert( nDetailLeafCount > 0 ); 
				--nDetailLeafCount;
				Assert( pDetailLeafList[nDetailLeafCount] == nLeaf );
				DetailObjectSystem()->RenderTranslucentDetailObjects( CurrentViewOrigin(), CurrentViewForward(), CurrentViewRight(), CurrentViewUp(), nDetailLeafCount, pDetailLeafList );

				// Draw translucent renderables in the leaf interspersed with detail props
				for( ;pEntities[iCurTranslucentEntity].m_iWorldListInfoLeaf == iThisLeaf && iCurTranslucentEntity >= 0; --iCurTranslucentEntity )
				{
					IClientRenderable *pRenderable = pEntities[iCurTranslucentEntity].m_pRenderable;

					// Draw any detail props in this leaf that's farther than the entity
					const Vector &vecRenderOrigin = pRenderable->GetRenderOrigin();
					DetailObjectSystem()->RenderTranslucentDetailObjectsInLeaf( CurrentViewOrigin(), CurrentViewForward(), CurrentViewRight(), CurrentViewUp(), nLeaf, &vecRenderOrigin );

					bool bUsesPowerOfTwoFB = pRenderable->UsesPowerOfTwoFrameBufferTexture();
					bool bUsesFullFB       = pRenderable->UsesFullFrameBufferTexture();

					if ( ( bUsesPowerOfTwoFB || bUsesFullFB )&& !bShadowDepth )
					{
						if( bRenderingWaterRenderTargets )
						{
							continue;
						}

						CMatRenderContextPtr pRenderContext( materials );
						ITexture *rt = pRenderContext->GetRenderTarget();

						if ( rt && bUsesFullFB )
						{
							UpdateScreenEffectTexture( 0, 0, 0, rt->GetActualWidth(), rt->GetActualHeight(), true );
						}
						else if ( bUsesPowerOfTwoFB )
						{
							UpdateRefractTexture();
						}

						pRenderContext.SafeRelease();
					}

					// Then draw the translucent renderable
#if defined( L4D2 )
					DrawTranslucentRenderable( pEntities[iCurTranslucentEntity], bShadowDepth, false );
#else
#if defined( L4D2 )
					DrawTranslucentRenderable( pEntities[iCurTranslucentEntity], bShadowDepth, false );
#else
					DrawTranslucentRenderable( pRenderable, (pEntities[iCurTranslucentEntity].m_TwoPass != 0), bShadowDepth, false );
#endif
#endif
				}

				// Draw all remaining props in this leaf
				DetailObjectSystem()->RenderTranslucentDetailObjectsInLeaf( CurrentViewOrigin(), CurrentViewForward(), CurrentViewRight(), CurrentViewUp(), nLeaf, NULL );
			}
			else
			{
				// Draw queued up detail props (we know that the list of detail leaves won't include this leaf, since ShouldDrawDetailObjectsInLeaf is false)
				// Therefore no fixup on nDetailLeafCount is required as in the above section
				DetailObjectSystem()->RenderTranslucentDetailObjects( CurrentViewOrigin(), CurrentViewForward(), CurrentViewRight(), CurrentViewUp(), nDetailLeafCount, pDetailLeafList );

				for( ;pEntities[iCurTranslucentEntity].m_iWorldListInfoLeaf == iThisLeaf && iCurTranslucentEntity >= 0; --iCurTranslucentEntity )
				{
					IClientRenderable *pRenderable = pEntities[iCurTranslucentEntity].m_pRenderable;

					bool bUsesPowerOfTwoFB = pRenderable->UsesPowerOfTwoFrameBufferTexture();
					bool bUsesFullFB       = pRenderable->UsesFullFrameBufferTexture();

					if ( ( bUsesPowerOfTwoFB || bUsesFullFB )&& !bShadowDepth )
					{
						if( bRenderingWaterRenderTargets )
						{
							continue;
						}

						CMatRenderContextPtr pRenderContext( materials );
						ITexture *rt = pRenderContext->GetRenderTarget();

						if ( rt )
						{
							if ( bUsesFullFB )
							{
								UpdateScreenEffectTexture( 0, 0, 0, rt->GetActualWidth(), rt->GetActualHeight(), true );
							}
							else if ( bUsesPowerOfTwoFB )
							{
								UpdateRefractTexture(0, 0, rt->GetActualWidth(), rt->GetActualHeight());
							}
						}
						else
						{
							if ( bUsesPowerOfTwoFB )
							{
								UpdateRefractTexture();
							}
						}

						pRenderContext.SafeRelease();
					}

#if defined( L4D2 )
					DrawTranslucentRenderable( pEntities[iCurTranslucentEntity], bShadowDepth, false );
#else
#if defined( L4D2 )
					DrawTranslucentRenderable( pEntities[iCurTranslucentEntity], bShadowDepth, false );
#else
					DrawTranslucentRenderable( pRenderable, (pEntities[iCurTranslucentEntity].m_TwoPass != 0), bShadowDepth, false );
#endif
#endif
				}
			}

			nDetailLeafCount = 0;
		}
	}

	// Draw the rest of the surfaces in world leaves
	DrawTranslucentWorldAndDetailPropsInLeaves( iPrevLeaf, 0, nEngineDrawFlags, nDetailLeafCount, pDetailLeafList, bShadowDepth );

	// Draw any queued-up detail props from previously visited leaves
	DetailObjectSystem()->RenderTranslucentDetailObjects( CurrentViewOrigin(), CurrentViewForward(), CurrentViewRight(), CurrentViewUp(), nDetailLeafCount, pDetailLeafList );

	// Reset the blend state.
	render->SetBlend( 1 );
}


//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------
void CRendering3dView::EnableWorldFog( void )
{
	VPROF("CViewRender::EnableWorldFog");
	CMatRenderContextPtr pRenderContext( materials );

	fogparams_t *pFogParams = NULL;
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if ( pbp )
	{
		pFogParams = pbp->GetFogParams();
	}

	if( GetFogEnable( pFogParams ) )
	{
		float fogColor[3];
		GetFogColor( pFogParams, fogColor );
		pRenderContext->FogMode( MATERIAL_FOG_LINEAR );
		pRenderContext->FogColor3fv( fogColor );
		pRenderContext->FogStart( GetFogStart( pFogParams ) );
		pRenderContext->FogEnd( GetFogEnd( pFogParams ) );
		pRenderContext->FogMaxDensity( GetFogMaxDensity( pFogParams ) );
		pRenderContext->FogRadial( GetFogRadial( pFogParams ) );
	}
	else
	{
		pRenderContext->FogMode( MATERIAL_FOG_NONE );
	}
}


//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------
int CRendering3dView::GetDrawFlags()
{
	return m_DrawFlags;
}


//-----------------------------------------------------------------------------
//
//-----------------------------------------------------------------------------
void CRendering3dView::SetFogVolumeState( const VisibleFogVolumeInfo_t &fogInfo, bool bUseHeightFog )
{
	render->SetFogVolumeState( fogInfo.m_nVisibleFogVolume, bUseHeightFog );

#ifdef PORTAL

	//the idea behind fog shifting is this...
	//Normal fog simulates the effect of countless tiny particles between your viewpoint and whatever geometry is rendering.
	//But, when rendering to a portal view, there's a large space between the virtual camera and the portal exit surface.
	//This space isn't supposed to exist, and therefore has none of the tiny particles that make up fog.
	//So, we have to shift fog start/end out to align the distances with the portal exit surface instead of the virtual camera to eliminate fog simulation in the non-space
	if( g_pPortalRender->GetViewRecursionLevel() == 0 )
		return; //rendering one of the primary views, do nothing

	g_pPortalRender->ShiftFogForExitPortalView();

#endif //#ifdef PORTAL
}


//-----------------------------------------------------------------------------
// Standard 3d skybox view
//-----------------------------------------------------------------------------
SkyboxVisibility_t CSkyboxView::ComputeSkyboxVisibility()
{
	return engine->IsSkyboxVisibleFromPoint( origin );
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
bool CSkyboxView::GetSkyboxFogEnable()
{
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if( !pbp )
	{
		return false;
	}
	CPlayerLocalData	*local		= &pbp->m_Local;

	if( fog_override.GetInt() )
#if defined( L4D2 )
		return fog_enableskybox.GetBool();
#else
	{
		if( fog_enableskybox.GetInt() != -1 )
		{
			return fog_enableskybox.GetBool();
		}
	}
#endif

	return !!local->m_skybox3d.fog.enable;
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CSkyboxView::Enable3dSkyboxFog( void )
{
	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();
	if( !pbp )
	{
		return;
	}
	CPlayerLocalData	*local		= &pbp->m_Local;

	CMatRenderContextPtr pRenderContext( materials );

	if( GetSkyboxFogEnable() )
	{
		float fogColor[3];
		GetSkyboxFogColor( fogColor );
		float scale = 1.0f;
		if ( local->m_skybox3d.scale > 0.0f )
		{
			scale = 1.0f / local->m_skybox3d.scale;
		}
		pRenderContext->FogMode( MATERIAL_FOG_LINEAR );
		pRenderContext->FogColor3fv( fogColor );
		pRenderContext->FogStart( GetSkyboxFogStart() * scale );
		pRenderContext->FogEnd( GetSkyboxFogEnd() * scale );
		pRenderContext->FogMaxDensity( GetSkyboxFogMaxDensity() );
		pRenderContext->FogRadial( GetSkyboxFogRadial() );
	}
	else
	{
		pRenderContext->FogMode( MATERIAL_FOG_NONE );
	}
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
sky3dparams_t *CSkyboxView::PreRender3dSkyboxWorld( SkyboxVisibility_t nSkyboxVisible )
{
	if ( ( nSkyboxVisible != SKYBOX_3DSKYBOX_VISIBLE ) && r_3dsky.GetInt() != 2 )
		return NULL;

	// render the 3D skybox
	if ( !r_3dsky.GetInt() )
		return NULL;

	C_BasePlayer *pbp = C_BasePlayer::GetLocalPlayer();

	// No local player object yet...
	if ( !pbp )
		return NULL;

	CPlayerLocalData* local = &pbp->m_Local;
	if ( local->m_skybox3d.area == 255 )
		return NULL;

	return &local->m_skybox3d;
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( precise, on, push )
#endif
void CSkyboxView::DrawInternal( view_id_t iSkyBoxViewID, bool bInvokePreAndPostRender, ITexture *pRenderTarget, ITexture *pDepthTarget )
{
	unsigned char **areabits = render->GetAreaBits();
	unsigned char *savebits;
	unsigned char tmpbits[ 32 ];
	savebits = *areabits;
	memset( tmpbits, 0, sizeof(tmpbits) );

	// set the sky area bit
	tmpbits[m_pSky3dParams->area>>3] |= 1 << (m_pSky3dParams->area&7);

	*areabits = tmpbits;

	// if you can get really close to the skybox geometry it's possible that you'll be able to clip into it
	// with this near plane.  If so, move it in a bit.  It's at 2.0 to give us more precision.  That means you 
	// need to keep the eye position at least 2 * scale away from the geometry in the skybox
	zNear = 2.0;
	zFar = MAX_TRACE_LENGTH;
#if defined( L4D2 )
	if ( m_pSky3dParams->scale > 0 )
	{
		const int nClip = r_clip3Dskyboxneartoworldfar.GetInt();
		if ( nClip != 0 && ( nClip == 1 || m_pSky3dParams->bClip3DSkyBoxNearToWorldFar ) )
		{
			C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
			const float flOffset = m_pSky3dParams->flClip3DSkyBoxNearToWorldFarOffset + r_clip3Dskyboxneartoworldfarfudge.GetFloat();
			const float flWorldFogEnd = GetFogEnd( pPlayer ? pPlayer->GetFogParams() : NULL );
			float flNear = ( flWorldFogEnd + flOffset ) * ( 1.0f / (float)m_pSky3dParams->scale );
			if ( !( flNear > zNear ) )
				flNear = zNear;
			zNear = flNear;
		}
	}
#endif

	// scale origin by sky scale
	if ( m_pSky3dParams->scale > 0 )
	{
		float scale = 1.0f / m_pSky3dParams->scale;
		VectorScale( origin, scale, origin );
	}
	Enable3dSkyboxFog();
	VectorAdd( origin, m_pSky3dParams->origin, origin );

	// BUGBUG: Fix this!!!  We shouldn't need to call setup vis for the sky if we're connecting
	// the areas.  We'd have to mark all the clusters in the skybox area in the PVS of any 
	// cluster with sky.  Then we could just connect the areas to do our vis.
	//m_bOverrideVisOrigin could hose us here, so call direct
	render->ViewSetupVis( false, 1, &m_pSky3dParams->origin.Get() );
	render->Push3DView( (*this), m_ClearFlags, pRenderTarget, GetFrustum(), pDepthTarget );

	// Store off view origin and angles
	SetupCurrentView( origin, angles, iSkyBoxViewID );

#if defined( _X360 )
	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->PushVertexShaderGPRAllocation( 32 );
	pRenderContext.SafeRelease();
#endif

	// Invoke pre-render methods
	if ( bInvokePreAndPostRender )
	{
		IGameSystem::PreRenderAllSystems();
	}

	CShadowMapReceiverScope shadowScope( *this, SHADOWMAP_VIEW_SKY3D );
	// Shadow traversal changed visibility as well as global decal/overlay lists.
	if ( ShadowMapsDX12_Active() ) render->ViewSetupVis( false, 1, &m_pSky3dParams->origin.Get() );

	render->BeginUpdateLightmaps();
	BuildWorldRenderLists( true, true, -1 );
	BuildRenderableRenderLists( iSkyBoxViewID );
	render->EndUpdateLightmaps();

	{
		CMatRenderContextPtr pSkyPass( materials );
		PIXEVENT( pSkyPass, "Sky legacy shadows" );
		g_pClientShadowMgr->ComputeShadowTextures( (*this), m_pWorldListInfo->m_LeafCount, m_pWorldListInfo->m_pLeafList );
	}

	// The lighting packet is already active; no caster traversal may follow the sky receiver list build.
	if ( shadowScope.CanDraw() )
	{
		{
			CMatRenderContextPtr pSkyPass( materials );
			PIXEVENT( pSkyPass, "Sky world" );
			DrawWorld( 0.0f );
		}
		{
			CMatRenderContextPtr pSkyPass( materials );
			PIXEVENT( pSkyPass, "Sky props" );
			DrawOpaqueRenderables( DEPTH_MODE_NORMAL );
		}
		{
			CMatRenderContextPtr pSkyPass( materials );
			PIXEVENT( pSkyPass, "Sky translucent" );
			DrawTranslucentRenderables( true, false );
			DrawNoZBufferTranslucentRenderables();
		}
	}
	shadowScope.Finish();

	m_pMainView->DisableFog();

	CGlowOverlay::UpdateSkyOverlays( zFar, m_bCacheFullSceneState );

	PixelVisibility_EndCurrentView();

	// restore old area bits
	*areabits = savebits;

	// Invoke post-render methods
	if( bInvokePreAndPostRender )
	{
		IGameSystem::PostRenderAllSystems();
		FinishCurrentView();
	}

#if defined( L4D2 )
	// Native C1D3CC0: alpha1 only, preserving RGB before PopView.
	Terror_ClearSkyboxDepthAlpha( view->GetViewSetup() );
#endif

	render->PopView( GetFrustum() );

#if defined( _X360 )
	pRenderContext.GetFrom( materials );
	pRenderContext->PopVertexShaderGPRAllocation();
#endif
}
#if defined( L4D2 ) && defined( _MSC_VER )
#pragma float_control( pop )
#endif

//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
bool CSkyboxView::Setup( const CViewSetup &viewRender, int *pClearFlags, SkyboxVisibility_t *pSkyboxVisible, bool bDeferred )
{
	BaseClass::Setup( viewRender );

	// The skybox might not be visible from here
	*pSkyboxVisible = ComputeSkyboxVisibility();
	m_pSky3dParams = PreRender3dSkyboxWorld( *pSkyboxVisible );

	if ( !m_pSky3dParams )
	{
		return false;
	}

	if ( bDeferred )
	{
		// Main clear/fog behaviour stays with the main view. The visibility mask admits only depth-clear pixels;
		// they are already a cleared sky depth surface, so Push3DView must not clear the main depth/stencil.
		m_ClearFlags = 0;
	}
	else
	{
		m_ClearFlags = *pClearFlags;
		*pClearFlags &= ~( VIEW_CLEAR_COLOR | VIEW_CLEAR_DEPTH | VIEW_CLEAR_STENCIL | VIEW_CLEAR_FULL_TARGET );
		*pClearFlags |= VIEW_CLEAR_DEPTH;
	}

	m_DrawFlags = DF_RENDER_UNDERWATER | DF_RENDER_ABOVEWATER | DF_RENDER_WATER;
	if( r_skybox.GetBool() )
	{
		m_DrawFlags |= DF_DRAWSKYBOX;
	}

	return true;
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CSkyboxView::Draw()
{
	VPROF_BUDGET( "CViewRender::Draw3dSkyboxworld", "3D Skybox" );
	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "3D skybox" );

	ITexture *pRTColor = NULL;
	ITexture *pRTDepth = NULL;
#if !defined( L4D2 )
	if( m_eStereoEye != STEREO_EYE_MONO )
	{
		pRTColor = g_pSourceVR->GetRenderTarget( (ISourceVirtualReality::VREye)(m_eStereoEye-1), ISourceVirtualReality::RT_Color );
		pRTDepth = g_pSourceVR->GetRenderTarget( (ISourceVirtualReality::VREye)(m_eStereoEye-1), ISourceVirtualReality::RT_Depth );
	}
#endif

	DrawInternal(VIEW_3DSKY, true, pRTColor, pRTDepth );
}

bool CViewRender::DrawDeferredSkybox()
{
	CRendering3dView *pSkybox = m_pDeferredSkybox;
	if ( !pSkybox )
		return false;
	m_pDeferredSkybox = NULL;
	IShaderAPIDX12ScreenSpace *pScreenSpace = ScreenSpaceDX12_GetAPI();
	Assert( pScreenSpace );
	pScreenSpace->BeginSkybox();
	AddViewToScene( pSkybox );
	pScreenSpace->EndSkybox();
	return true;
}


#ifdef PORTAL
//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
bool CPortalSkyboxView::Setup( const CViewSetup &view, int *pClearFlags, SkyboxVisibility_t *pSkyboxVisible, ITexture *pRenderTarget )
{
	if ( !BaseClass::Setup( view, pClearFlags, pSkyboxVisible ) )
		return false;

	m_pRenderTarget = pRenderTarget;
	return true;
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
SkyboxVisibility_t CPortalSkyboxView::ComputeSkyboxVisibility()
{
	return g_pPortalRender->IsSkyboxVisibleFromExitPortal();
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CPortalSkyboxView::Draw()
{
	AssertMsg( (g_pPortalRender->GetViewRecursionLevel() != 0) && g_pPortalRender->IsRenderingPortal(), "This is designed for through-portal views. Use the regular skybox drawing code for primary views" );

	VPROF_BUDGET( "CViewRender::Draw3dSkyboxworld_Portal", "3D Skybox (portal view)" );

	int iCurrentViewID = g_CurrentViewID;

	Frustum FrustumBackup;
	memcpy( FrustumBackup, GetFrustum(), sizeof( Frustum ) );

	CMatRenderContextPtr pRenderContext( materials );

	bool bClippingEnabled = pRenderContext->EnableClipping( false );

	//NOTE: doesn't magically map to VIEW_3DSKY at (0,0) like PORTAL_VIEWID maps to VIEW_MAIN
	view_id_t iSkyBoxViewID = (view_id_t)g_pPortalRender->GetCurrentSkyboxViewId();

	bool bInvokePreAndPostRender = ( g_pPortalRender->ShouldUseStencilsToRenderPortals() == false );

	DrawInternal( iSkyBoxViewID, bInvokePreAndPostRender, m_pRenderTarget, NULL );

	pRenderContext->EnableClipping( bClippingEnabled );

	memcpy( GetFrustum(), FrustumBackup, sizeof( Frustum ) );
	render->OverrideViewFrustum( FrustumBackup );

	g_CurrentViewID = iCurrentViewID;
}
#endif // PORTAL


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CShadowDepthView::Setup( const CViewSetup &shadowViewIn, ITexture *pRenderTarget, ITexture *pDepthTexture )
{
	BaseClass::Setup( shadowViewIn );
	m_pRenderTarget = pRenderTarget;
	m_pDepthTexture = pDepthTexture;
}


bool DrawingShadowDepthView( void ) //for easy externing
{
	return (CurrentViewID() == VIEW_SHADOW_DEPTH_TEXTURE);
}

bool DrawingMainView() //for easy externing
{
	return (CurrentViewID() == VIEW_MAIN);
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CShadowDepthView::Draw()
{
	VPROF_BUDGET( "CShadowDepthView::Draw", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );

	// Start view
	unsigned int visFlags;
	m_pMainView->SetupVis( (*this), visFlags );  // @MULTICORE (toml 8/9/2006): Portal problem, not sending custom vis down

	CMatRenderContextPtr pRenderContext( materials );

	pRenderContext->ClearColor3ub(0xFF, 0xFF, 0xFF);

#if defined( _X360 )
	pRenderContext->PushVertexShaderGPRAllocation( 112 ); //almost all work is done in vertex shaders for depth rendering, max out their threads
#endif

	pRenderContext.SafeRelease();

	if( IsPC() )
	{
		render->Push3DView( (*this), VIEW_CLEAR_DEPTH, m_pRenderTarget, GetFrustum(), m_pDepthTexture );
	}
	else if( IsX360() )
	{
		//for the 360, the dummy render target has a separate depth buffer which we Resolve() from afterward
		render->Push3DView( (*this), VIEW_CLEAR_DEPTH, m_pRenderTarget, GetFrustum() );
	}

	SetupCurrentView( origin, angles, VIEW_SHADOW_DEPTH_TEXTURE );

	MDLCACHE_CRITICAL_SECTION();

	{
		VPROF_BUDGET( "BuildWorldRenderLists", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );
		BuildWorldRenderLists( true, -1, true, true ); // @MULTICORE (toml 8/9/2006): Portal problem, not sending custom vis down
	}

	{
		VPROF_BUDGET( "BuildRenderableRenderLists", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );
		BuildRenderableRenderLists( CurrentViewID() );
	}

	engine->Sound_ExtraUpdate();	// Make sure sound doesn't stutter

	m_DrawFlags = m_pMainView->GetBaseDrawFlags() | DF_RENDER_UNDERWATER | DF_RENDER_ABOVEWATER | DF_SHADOW_DEPTH_MAP;	// Don't draw water surface...

	{
		VPROF_BUDGET( "DrawWorld", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );
		DrawWorld( 0.0f );
	}

	// Draw opaque and translucent renderables with appropriate override materials
	// OVERRIDE_DEPTH_WRITE is OK with a NULL material pointer
	modelrender->ForcedMaterialOverride( NULL, OVERRIDE_DEPTH_WRITE );	

	{
		VPROF_BUDGET( "DrawOpaqueRenderables", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );
		DrawOpaqueRenderables( DEPTH_MODE_SHADOW );
	}

	modelrender->ForcedMaterialOverride( 0 );

	m_DrawFlags = 0;

	pRenderContext.GetFrom( materials );

	if( IsX360() )
	{
		//Resolve() the depth texture here. Before the pop so the copy will recognize that the resolutions are the same
		pRenderContext->CopyRenderTargetToTextureEx( m_pDepthTexture, -1, NULL, NULL );
	}

	render->PopView( GetFrustum() );

#if defined( _X360 )
	pRenderContext->PopVertexShaderGPRAllocation();
#endif
}

void CShadowMapRopeFootprint::Reset( const float *clip, int size )
{
	memcpy(m_Matrix,clip,sizeof(m_Matrix));
	m_Footprint.Reset(m_Matrix,size);
	m_HasConservative.store(false,std::memory_order_release);
	m_Complete.store(true,std::memory_order_release);
}
void CShadowMapRopeFootprint::BeginQueued()
{
	m_Complete.store(false,std::memory_order_release);
}
ShadowMapDepthFootprint_t *CShadowMapRopeFootprint::BeginReplay()
{
	m_Complete.store(false,std::memory_order_release);
	return &m_Footprint;
}
void CShadowMapRopeFootprint::EndReplay()
{
	m_Complete.store(true,std::memory_order_release);
}
bool CShadowMapRopeFootprint::IsComplete() const
{
	return m_Complete.load(std::memory_order_acquire);
}
bool CShadowMapRopeFootprint::CanReset()
{
	// The pool owns one reference. Existing queue/cached readers own every other
	// reference; only the main thread can acquire new ones after this check.
	const int references=AddRef(); Release();
	return references==2;
}
void CShadowMapRopeFootprint::AddConservativeBounds( const Vector &mins, const Vector &maxs )
{
	ShadowMapDepthFootprint_t clip;
	clip.Reset(m_Matrix,m_Footprint.size);
	if ( m_HasConservative.load(std::memory_order_relaxed) )
	{
		clip.x0=m_ConservativeX0; clip.y0=m_ConservativeY0; clip.x1=m_ConservativeX1; clip.y1=m_ConservativeY1;
		clip.full=m_ConservativeFull; clip.reasons=m_ConservativeReasons;
	}
	clip.AddBounds(mins,maxs);
	m_ConservativeX0=clip.x0; m_ConservativeY0=clip.y0; m_ConservativeX1=clip.x1; m_ConservativeY1=clip.y1;
	m_ConservativeFull=clip.full; m_ConservativeReasons=clip.reasons;
	m_HasConservative.store(true,std::memory_order_release);
}
bool CShadowMapRopeFootprint::CopyConservative( int &x0, int &y0, int &x1, int &y1, bool &full, uint32 &reasons ) const
{
	if ( !m_HasConservative.load(std::memory_order_acquire) ) return false;
	x0=m_ConservativeX0; y0=m_ConservativeY0; x1=m_ConservativeX1; y1=m_ConservativeY1;
	full=m_ConservativeFull; reasons=m_ConservativeReasons;
	return true;
}

void ShadowMapDepthFootprint_t::Reset( const float *clip, int chartSize )
{
	matrix=clip; size=chartSize; x0=y0=size; x1=y1=0; full=false; reasons=0;
}
void ShadowMapDepthFootprint_t::SetFull( uint32 reason )
{
	full=true; reasons|=reason; x0=y0=0; x1=y1=size;
}
static bool FootprintHomogeneous( const float *matrix, const Vector &point, float out[4] )
{
	if ( !point.IsValid() ) return false;
	out[0]=matrix[0]*point.x+matrix[1]*point.y+matrix[2]*point.z+matrix[3];
	out[1]=matrix[4]*point.x+matrix[5]*point.y+matrix[6]*point.z+matrix[7];
	out[2]=matrix[8]*point.x+matrix[9]*point.y+matrix[10]*point.z+matrix[11];
	out[3]=matrix[12]*point.x+matrix[13]*point.y+matrix[14]*point.z+matrix[15];
	return ShadowMap_IsFiniteFloat(out[0]) && ShadowMap_IsFiniteFloat(out[1]) &&
		ShadowMap_IsFiniteFloat(out[2]) && ShadowMap_IsFiniteFloat(out[3]);
}
static void IncludeClipPoint( ShadowMapDepthFootprint_t &footprint, float cx, float cy, float w )
{
	if ( footprint.full ) return;
	const float px=(cx/w*0.5f+0.5f)*footprint.size, py=(0.5f-cy/w*0.5f)*footprint.size;
	if ( !ShadowMap_IsFiniteFloat(px) || !ShadowMap_IsFiniteFloat(py) ) { footprint.SetFull(SHADOWMAP_FOOTPRINT_NONFINITE); return; }
	footprint.x0=MIN(footprint.x0,int(floorf(clamp(px-2.0f,0.0f,float(footprint.size)))));
	footprint.y0=MIN(footprint.y0,int(floorf(clamp(py-2.0f,0.0f,float(footprint.size)))));
	footprint.x1=MAX(footprint.x1,int(ceilf(clamp(px+2.0f,0.0f,float(footprint.size)))));
	footprint.y1=MAX(footprint.y1,int(ceilf(clamp(py+2.0f,0.0f,float(footprint.size)))));
}
// Points with w at or below this are behind the light's near plane and are not projected.
static const float kFootprintNearW=1.0e-4f;
static void IncludeClippedSegment( ShadowMapDepthFootprint_t &footprint, const float a[4], const float b[4] )
{
	if ( footprint.full ) return;
	const bool frontA=a[3]>kFootprintNearW, frontB=b[3]>kFootprintNearW;
	if ( frontA && frontB )
	{
		IncludeClipPoint(footprint,a[0],a[1],a[3]);
		IncludeClipPoint(footprint,b[0],b[1],b[3]);
		return;
	}
	if ( !frontA && !frontB ) return;
	const float t=(kFootprintNearW-a[3])/(b[3]-a[3]);
	float c[4];
	for ( int i=0;i<4;++i ) c[i]=a[i]+(b[i]-a[i])*t;
	IncludeClipPoint(footprint,c[0],c[1],kFootprintNearW);
	if ( frontA ) IncludeClipPoint(footprint,a[0],a[1],a[3]);
	else IncludeClipPoint(footprint,b[0],b[1],b[3]);
}
void ShadowMapDepthFootprint_t::AddPoint( const Vector &point )
{
	if ( full ) return;
	float c[4];
	if ( !FootprintHomogeneous(matrix,point,c) ) { SetFull(SHADOWMAP_FOOTPRINT_NONFINITE); return; }
	// A lone vertex has no edge to clip. Callers with connectivity use AddTriangle/AddBounds.
	if ( c[3]<=0 ) { SetFull(SHADOWMAP_FOOTPRINT_W_NONPOSITIVE); return; }
	IncludeClipPoint(*this,c[0],c[1],c[3]);
}
void ShadowMapDepthFootprint_t::AddBounds( const Vector &mins, const Vector &maxs )
{
	if ( full ) return;
	if ( !mins.IsValid() || !maxs.IsValid() ) { SetFull(SHADOWMAP_FOOTPRINT_NONFINITE); return; }
	if ( mins.x>maxs.x || mins.y>maxs.y || mins.z>maxs.z ) { SetFull(SHADOWMAP_FOOTPRINT_INVALID_BOUNDS); return; }
	float corner[8][4];
	for ( int i=0;i<8;++i )
		if ( !FootprintHomogeneous(matrix,Vector(i&1?maxs.x:mins.x,i&2?maxs.y:mins.y,i&4?maxs.z:mins.z),corner[i]) )
		{ SetFull(SHADOWMAP_FOOTPRINT_NONFINITE); return; }
	// An unclipped box reaches its projected extrema at its corners. Visit
	// eight vertices once, not both endpoints of all twelve edges, and round
	// only the final extrema. Keep the edge clipper for near-plane crossings.
	float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
	int i = 0;
	for ( ; i < ARRAYSIZE( corner ); ++i )
	{
		const float *p = corner[i];
		if ( p[3] <= kFootprintNearW )
			break;
		const float px = ( p[0] / p[3] * 0.5f + 0.5f ) * size;
		const float py = ( 0.5f - p[1] / p[3] * 0.5f ) * size;
		if ( !ShadowMap_IsFiniteFloat( px ) || !ShadowMap_IsFiniteFloat( py ) )
		{
			SetFull( SHADOWMAP_FOOTPRINT_NONFINITE );
			return;
		}
		minX = MIN( minX, px );
		minY = MIN( minY, py );
		maxX = MAX( maxX, px );
		maxY = MAX( maxY, py );
	}
	if ( i == ARRAYSIZE( corner ) )
	{
		x0 = MIN( x0, int( floorf( clamp( minX - 2.0f, 0.0f, float( size ) ) ) ) );
		y0 = MIN( y0, int( floorf( clamp( minY - 2.0f, 0.0f, float( size ) ) ) ) );
		x1 = MAX( x1, int( ceilf( clamp( maxX + 2.0f, 0.0f, float( size ) ) ) ) );
		y1 = MAX( y1, int( ceilf( clamp( maxY + 2.0f, 0.0f, float( size ) ) ) ) );
		return;
	}
	static const int edges[12][2]={{0,1},{0,2},{0,4},{1,3},{1,5},{2,3},{2,6},{3,7},{4,5},{4,6},{5,7},{6,7}};
	for ( int e=0;e<12 && !full;++e )
		IncludeClippedSegment(*this,corner[edges[e][0]],corner[edges[e][1]]);
}
void ShadowMapDepthFootprint_t::AddTriangle( const Vector &a, const Vector &b, const Vector &c )
{
	if ( full ) return;
	float ca[4],cb[4],cc[4];
	if ( !FootprintHomogeneous(matrix,a,ca) || !FootprintHomogeneous(matrix,b,cb) || !FootprintHomogeneous(matrix,c,cc) )
	{ SetFull(SHADOWMAP_FOOTPRINT_NONFINITE); return; }
	IncludeClippedSegment(*this,ca,cb);
	IncludeClippedSegment(*this,cb,cc);
	IncludeClippedSegment(*this,cc,ca);
}
void ShadowMapDepthFootprint_t::AddQuad( const Vector v[4] )
{
	AddTriangle(v[0],v[1],v[2]);
	AddTriangle(v[0],v[2],v[3]);
}

// Replay only when this renderable's capture completed in this frame and depth-view kind.
// A pending or incomplete capture leaves the engine draw intact in subsequent charts.
static ConVar r_shadowmap_caster_reuse( "r_shadowmap_caster_reuse", "1", FCVAR_NONE,
	"Reuse completed moving-caster draws in later shadow charts of the same frame and depth-view kind" );
struct ShadowCasterReuse_t : CUtlHashtable<uint64>
{
	void BeginFrame( int nextFrame )
	{
		if ( frame != nextFrame )
		{
			frame = nextFrame;
			RemoveAll();
			// The first insertion into an empty table would otherwise shrink it.
			m_nMinSize = MAX( m_nMinSize, m_table.Count() );
		}
	}

	int frame = -1;
};
// Owned by the client view producer.
static ShadowCasterReuse_t s_ShadowCasterReuse;
static uint64 ShadowCasterReuseKey( IClientRenderable *renderable )
{
	IClientUnknown *unknown = renderable->GetIClientUnknown();
	C_BaseEntity *entity = unknown ? unknown->GetBaseEntity() : NULL;
	C_BaseAnimating *animating = entity ? entity->GetBaseAnimating() : NULL;
	if ( !animating ) return 0;
	const uint64 context = ShadowMapsDX12_InViewModelDepthView() ? 1 : 0;
	return ( uint64( (uintp)renderable ) << 1 ) | context;
}
struct ShadowDrawCandidate_t
{
	int index; // -1 when rejected
	ShadowMapDepthFootprint_t bounds;
};

struct ShadowDrawBatch_t
{
	const ShadowMapDepthScene_t *scene;
	const ShadowMapInfluenceVolume_t *volume;
	ShadowDrawCandidate_t *output;
	int first, end;
};

static void ClassifyShadowDrawBatch( ShadowDrawBatch_t &batch )
{
	// Only read the receiver's frozen bounds/layer snapshot. In particular,
	// no virtual renderable calls, MDL cache locks, render context or shared
	// append counters on workers. Each job owns a disjoint output interval.
	const ShadowMapDepthScene_t &s = *batch.scene;
	for ( int i = batch.first; i < batch.end; ++i )
	{
		int index = s.candidateIndices ? (*s.candidateIndices)[s.candidateFirst+i] : i;
		const ShadowMapSceneCaster_t &caster = (*s.casters)[index];
		ShadowDrawCandidate_t &out = batch.output[i];
		out.index = -1;
		if ( caster.immutable ? !s.drawStatic : !s.drawDynamic ) continue;
		if ( !caster.immutable &&
			( (s.dynamicLayer==SHADOWMAP_DYNAMIC_RIGID && !caster.rigid) ||
			  (s.dynamicLayer==SHADOWMAP_DYNAMIC_OVERLAY && caster.rigid) ) ) continue;
		if ( !ShadowMapScene_VolumeIntersectsBox(*batch.volume,caster.mins,caster.maxs) ) continue;
		out.index = index;
		if ( s.overlayFootprint )
		{
			out.bounds.Reset(s.overlayFootprint->matrix,s.overlayFootprint->size);
			out.bounds.AddBounds(caster.mins,caster.maxs);
		}
	}
}

class CShadowDrawWork
{
public:
	CShadowDrawWork( ShadowDrawBatch_t *batches, int count ) : m_Batches( batches ), m_Count( count ) {}

	void Run()
	{
		for ( int i = m_Next++; i < m_Count; i = m_Next++ )
			ClassifyShadowDrawBatch( m_Batches[i] );
	}

private:
	ShadowDrawBatch_t *m_Batches;
	int m_Count;
	CInterlockedInt m_Next{ 0 };
};

class CShadowDrawJob final : public CJob
{
public:
	CShadowDrawJob()
	{
		SetFlags( JF_QUEUE );
		SetDescription( "ShadowDraw.Classify" );
	}

	bool Queue( CShadowDrawWork &work )
	{
		// Abort can leave a finished job in the engine queue. Only the sole owner can reset it.
		const bool ownsJob = AddRef() == 2;
		Release();
		if ( !ownsJob )
			return false;
		SlamStatus( JOB_STATUS_UNSERVICED );
		AccessEvent()->Reset();
		m_Work = &work;
		g_pThreadPool->AddJob( this );
		return true;
	}

private:
	JobStatus_t DoExecute() override
	{
		m_Work->Run();
		return JOB_OK;
	}

	CShadowDrawWork *m_Work = nullptr;
};

static bool BeginShadowOverlayCaster( ShadowMapDepthFootprint_t &footprint, const ShadowMapSceneCaster_t &caster,
	const ShadowMapDepthFootprint_t &projected )
{
	if ( footprint.full ) return false;
	IClientUnknown *unknown=caster.renderable->GetIClientUnknown();
	C_BaseEntity *entity=unknown ? unknown->GetBaseEntity() : NULL;
	// Ropes report the generated mesh through their deferred draw, not the node
	// AABB (which does not include spline overshoot or view-dependent width).
	if ( entity && dynamic_cast<C_RopeKeyframe *>(entity) ) return false;
	if ( !caster.staticProp && !entity ) { footprint.SetFull(SHADOWMAP_FOOTPRINT_CUSTOM_DRAW); return false; }
	if ( projected.full ) { footprint.SetFull(projected.reasons); return false; }
	footprint.x0=MIN(footprint.x0,projected.x0); footprint.x1=MAX(footprint.x1,projected.x1);
	footprint.y0=MIN(footprint.y0,projected.y0); footprint.y1=MAX(footprint.y1,projected.y1);
	return true;
}

static void AddChangedShadowBounds( ShadowMapDepthFootprint_t &footprint, const ShadowMapSceneCaster_t &caster )
{
	if ( footprint.full ) return;
	Vector mins,maxs;
	caster.renderable->GetRenderBoundsWorldspace(mins,maxs);
	if ( mins != caster.mins || maxs != caster.maxs ) footprint.AddBounds(mins,maxs);
}

// The ordinary flashlight view above retains its engine textures and camera
// lists. Feature views own neither: private native depth is bound AFTER Push3DView.
class CFeatureShadowDepthView : public CRendering3dView
{
public:
	explicit CFeatureShadowDepthView( CViewRender *mainView )
		: CRendering3dView( mainView ), m_pScene( nullptr ), m_pReceiverVis( nullptr )
	{
		for ( auto &job : m_ClassifyJobs )
			job = new CShadowDrawJob;
	}
	~CFeatureShadowDepthView() { ClearWorldScratch(); }
	void ClearWorldScratch()
	{
		// Base pointers are non-owning aliases of these retained scratch entries.
		m_pWorldRenderList = NULL; m_pWorldListInfo = NULL;
		for ( int i = 0; i < m_WorldScratch.Count(); ++i )
		{
			m_WorldScratch[i].list->Release();
			m_WorldScratch[i].info->Release();
		}
		m_WorldScratch.RemoveAll(); m_pScene = NULL; m_pReceiverVis = NULL;
	}
	void SetScene( const ShadowMapDepthScene_t &scene, ViewCustomVisibility_t *receiverVis )
	{
		m_pScene = &scene; m_pReceiverVis = receiverVis; CopyViewSetup( scene.lightView );
	}
	virtual void Draw()
	{
		VPROF_BUDGET( "CFeatureShadowDepthView::Draw", "Shadowmaps" );
		const ShadowMapDepthScene_t &s = *m_pScene;
		Vector savedOrigin = g_vecCurrentRenderOrigin;
		QAngle savedAngles = g_vecCurrentRenderAngles;
		view_id_t savedId = (view_id_t)g_CurrentViewID;
		bool savedAccess = s_bCanAccessCurrentView;
		VPlane savedFrustum[6];
		memcpy( savedFrustum, GetFrustum(), sizeof(savedFrustum) );
		float savedBlend = render->GetBlend(), savedColor[3];
		render->GetColorModulation( savedColor );
		unsigned char **areaBits = render->GetAreaBits();
		unsigned char *savedAreaBits = *areaBits;
		unsigned char allAreas[32]; memset( allAreas, 255, sizeof(allAreas) );
		*areaBits = allAreas;
		SetupCurrentView( origin, angles, VIEW_SHADOW_DEPTH_TEXTURE );
		ShadowMapsDX12_SetInFeatureDepthView( true );
		unsigned int visFlags = 0;
		// Explicit caster arrays and spatial detail queries do not consume BSP
		// visibility marks. Only a world traversal needs full-map visibility.
		if ( s.drawWorld )
		{
			VPROF_BUDGET( "CFeatureShadowDepthView::Draw.SetupWorldVis", "Shadowmaps" );
			render->ViewSetupVisEx( true, 1, &origin, visFlags );
		}
		{
			VPROF_BUDGET( "CFeatureShadowDepthView::Draw.PushView", "Shadowmaps" );
			render->Push3DView( *this, 0, NULL, GetFrustum() );
		}
		CMatRenderContextPtr context( materials );
		MaterialHeightClipMode_t savedHeightClip = context->GetHeightClipMode();
		MaterialFogMode_t savedFog = context->GetFogMode();
		bool savedClipping = context->EnableClipping( false );
		context->SetHeightClipMode( MATERIAL_HEIGHTCLIPMODE_DISABLE );
		context->FogMode( MATERIAL_FOG_NONE );
		auto *native = s.passMaterials->QueryRenderContext( context, MATRENDERCONTEXT_DX12_INTERFACE_VERSION );
		const RenderPassStateDX12 savedPass = native->GetPassState();
		if ( s.skyClip )
			ShadowMapsDX12_RasterSkyClip( *context, *native, *s.skyClip, s.size );
		context->PushRenderTargetAndViewport( s.target, s.target, s.x, s.y, s.size, s.size );
		native->SetPassState( { RenderPassDX12::DepthOnly, RenderViewDX12::Main, 0 } );
		if ( s.clear ) native->ClearDepthRect( { s.x, s.y, s.size, s.size }, 1.f );
		s.casterDraw->BeginCasterDepth( s.skyClip ? s.skyClip->target : nullptr, s.x, s.y,
			s.skyClip ? s.skyClip->depthBias : 0.f );
		MDLCACHE_CRITICAL_SECTION();
		if ( s.drawWorld )
		{
			VPROF_BUDGET( "CFeatureShadowDepthView::Draw.World", "Shadowmaps" );
			// Never reuse a list retained by queued engine draws; no camera cache,
			// camera renderable-list allocation or pruned water leaves.
			AcquireWorldScratch();
			VisOverrideData_t visibility;
			visibility.m_vecVisOrigin = origin;
			visibility.m_fDistToAreaPortalTolerance = FLT_MAX;
			static ConVarRef portalsOpenAll( "r_portalsopenall" );
			int previousPortals = portalsOpenAll.GetInt();
			portalsOpenAll.SetValue( 1 );
			{
				VPROF_BUDGET( "CFeatureShadowDepthView::Draw.BuildWorldLists", "Shadowmaps" );
				render->BuildWorldLists( m_pWorldRenderList, m_pWorldListInfo, -1, &visibility, true, NULL );
			}
			portalsOpenAll.SetValue( previousPortals );
			m_DrawFlags = DF_RENDER_UNDERWATER | DF_RENDER_ABOVEWATER | DF_SHADOW_DEPTH_MAP;
			{
				VPROF_BUDGET( "CFeatureShadowDepthView::Draw.DrawWorldLists", "Shadowmaps" );
				render->DrawWorldLists( m_pWorldRenderList, BuildEngineDrawWorldListFlags(m_DrawFlags), 0 );
				DrawTranslucentWorldInLeaves( true );
			}
		}
		modelrender->ForcedMaterialOverride( NULL, OVERRIDE_DEPTH_WRITE );
		render->SetBlend( 1.0f );
		static const float white[3] = { 1.0f, 1.0f, 1.0f };
		IClientRenderable *statics[512], *exemptStatics[512];
		int count = 0, exemptCount = 0;
		auto drawStaticBatch = [&]( IClientRenderable **props, int &batchCount, bool exempt )
		{
			if ( !batchCount ) return;
			render->SetColorModulation( white );
			if ( s.skyClip ) s.casterDraw->SetCasterClipExempt( exempt );
			staticpropmgr->DrawStaticProps( props, batchCount, DEPTH_MODE_SHADOW, false );
			batchCount = 0;
		};
		ShadowMapInfluenceVolume_t volume;
		volume.mins = s.volume.m_vecMins; volume.maxs = s.volume.m_vecMaxs;
		volume.planeCount = s.volume.m_nPlaneCount;
		memcpy( volume.planes, s.volume.m_Planes, sizeof(volume.planes) );
		// DrawModel defers ropes and particles into per-view caches. Match the
		// ordinary opaque pass so successive light views neither accumulate
		// duplicate entries nor leave their depth geometry undrawn.
		// Rigid opaque depthwrite casters inside the markers are batched into instanced draws by the backend
		// (r_shadowmap_instancing); ropes/particles and detail casters below use other shaders and stay outside.
		if ( s.instanceCasters ) s.casterDraw->BeginCasterBatch();
		{
			VPROF_BUDGET( "CFeatureShadowDepthView::Draw.Casters", "Shadowmaps" );
			RopeManager()->ResetRenderCache();
			g_pParticleSystemMgr->ResetRenderCache();
			int candidateCount = s.candidateIndices ? s.candidateCount : s.casters->Count();
			m_Candidates.SetCount(candidateCount);
			const int batchSize = 64;
			int batches = (candidateCount + batchSize - 1) / batchSize;
			m_Batches.SetCount(batches);
			for ( int b = 0; b < batches; ++b )
			{
				ShadowDrawBatch_t &job = m_Batches[b];
				job.scene=&s; job.volume=&volume; job.output=m_Candidates.Base();
				job.first=b*batchSize; job.end=MIN(job.first+batchSize,candidateCount);
			}
			const int jobs = batches >= 4 && r_threaded_renderables.GetBool() && g_pThreadPool ?
				MIN( static_cast<int>( ARRAYSIZE( m_ClassifyJobs ) ), g_pThreadPool->NumThreads() ) : 0;
			if ( jobs > 1 )
			{
				CShadowDrawWork work( m_Batches.Base(), batches );
				bool queued[ARRAYSIZE( m_ClassifyJobs )];
				for ( int i = 0; i < jobs; ++i )
					queued[i] = m_ClassifyJobs[i]->Queue( work );
				work.Run();
				for ( int i = 0; i < jobs; ++i )
					if ( queued[i] )
						m_ClassifyJobs[i]->Abort();
			}
			else
			{
				for ( auto &batch : m_Batches )
					ClassifyShadowDrawBatch( batch );
			}
			// Workers have joined. Keep original index order, batching, and all
			// entity/rope/particle/material callbacks on the rendering caller.
			ShadowCasterReuse_t &reuse = s_ShadowCasterReuse;
			reuse.BeginFrame( gpGlobals->framecount );
			for ( int i = 0; i < candidateCount; ++i )
			{
				int casterIndex = m_Candidates[i].index;
				if ( casterIndex < 0 ) continue;
				const ShadowMapSceneCaster_t &caster = (*s.casters)[casterIndex];
				if ( !caster.immutable && s.overlayCasterDraws ) ++*s.overlayCasterDraws;
				const bool sampleBounds = s.overlayFootprint &&
					BeginShadowOverlayCaster(*s.overlayFootprint,caster,m_Candidates[i].bounds);
				if ( sampleBounds ) AddChangedShadowBounds(*s.overlayFootprint,caster);
				if ( caster.staticProp )
				{
					const bool skyExempt = s.skyClip && caster.skyRegion >= 0 && caster.skyRegion == s.skyRegion;
					IClientRenderable **batch = skyExempt ? exemptStatics : statics;
					int &batchCount = skyExempt ? exemptCount : count;
					batch[batchCount++] = caster.renderable;
					if ( batchCount == ARRAYSIZE(statics) )
						drawStaticBatch( batch, batchCount, skyExempt );
				}
				else
				{
					const model_t *model = caster.renderable->GetModel();
					const bool modelCaster = model && modelinfo->GetModelType( model ) == mod_studio;
					if ( s.skyClip ) s.casterDraw->SetCasterClipExempt( modelCaster && caster.skyRegion >= 0 && caster.skyRegion == s.skyRegion );
					const uint64 key = modelCaster && s.instanceCasters && r_shadowmap_caster_reuse.GetBool() ?
						ShadowCasterReuseKey( caster.renderable ) : 0;
					const int state = key ? s.casterDraw->CasterReplayState( key, gpGlobals->framecount ) : 2;
					const bool captured = key && reuse.HasElement( key );
					if ( captured && state == 1 )
						s.casterDraw->ReplayCaster( key );
					else
					{
						const bool capture = key && !captured && state != 2;
						if ( capture ) s.casterDraw->BeginCasterCapture( key, gpGlobals->framecount );
						DrawOpaqueRenderable( caster.renderable, modelinfo->IsTranslucentTwoPass(caster.renderable->GetModel()), DEPTH_MODE_SHADOW );
						if ( capture )
						{
							s.casterDraw->EndCasterCapture();
							reuse.Insert( key );
						}
					}
					// SetupBones/custom draw callbacks can refresh bounds during drawing.
					if ( sampleBounds ) AddChangedShadowBounds(*s.overlayFootprint,caster);
				}
			}
			drawStaticBatch( statics, count, false );
			drawStaticBatch( exemptStatics, exemptCount, true );
		}
		if ( s.instanceCasters ) s.casterDraw->EndCasterBatch();
		if ( s.skyClip ) s.casterDraw->SetCasterClipExempt( false );
		{
			VPROF_BUDGET( "CFeatureShadowDepthView::Draw.DeferredCasters", "Shadowmaps" );
			RopeManager()->DrawRenderCache( true, s.overlayRopeFootprint );
			g_pParticleSystemMgr->DrawRenderCache( true );
		}
		if ( s.drawDetail )
		{
			VPROF_BUDGET( "CFeatureShadowDepthView::Draw.DetailCasters", "Shadowmaps" );
			DetailObjectSystem()->DrawShadowCasters( s.volume, s.detail, s.orientedDetail, s.overlayFootprint );
		}
		modelrender->ForcedMaterialOverride( NULL );
		{
			VPROF_BUDGET( "CFeatureShadowDepthView::Draw.EndShadowPass", "Shadowmaps" );
			s.casterDraw->EndCasterDepth();
			native->SetPassState( savedPass );
			context->PopRenderTargetAndViewport();
		}
		{
			VPROF_BUDGET( "CFeatureShadowDepthView::Draw.RestoreViewState", "Shadowmaps" );
			context->EnableClipping( savedClipping );
			context->SetHeightClipMode( savedHeightClip );
			context->FogMode( savedFog );
			render->PopView( GetFrustum() );
			*areaBits = savedAreaBits;
			memcpy( GetFrustum(), savedFrustum, sizeof(savedFrustum) );
			if ( s.drawWorld )
			{
				VPROF_BUDGET( "CFeatureShadowDepthView::Draw.RestoreReceiverVis", "Shadowmaps" );
				m_pMainView->SetupVis( s.receiverView, visFlags, m_pReceiverVis );
			}
			SetupCurrentView( savedOrigin, savedAngles, savedId );
			ShadowMapsDX12_SetInFeatureDepthView( false );
			s_bCanAccessCurrentView = savedAccess;
			render->SetBlend( savedBlend ); render->SetColorModulation( savedColor );
		}
	}
private:
	CRefPtr<CShadowDrawJob> m_ClassifyJobs[3]; // Published and joined by the client view producer.
	CUtlVector<ShadowDrawBatch_t> m_Batches;
	CUtlVector<ShadowDrawCandidate_t> m_Candidates;
	struct WorldScratch_t { IWorldRenderList *list; ClientWorldListInfo_t *info; };
	CUtlVector<WorldScratch_t> m_WorldScratch;
	void CopyViewSetup( const CViewSetup &viewSetup )
	{
		// CRendering3dView::Setup releases lists and allocates a 4096-entry camera
		// renderable list on EVERY call. Feature draws use the manager's caster
		// arrays instead; retain only reusable world-list scratch here.
		memcpy( static_cast<CViewSetup *>(this), &viewSetup, sizeof(viewSetup) );
	}
	void AcquireWorldScratch()
	{
		VPROF_BUDGET( "CFeatureShadowDepthView::AcquireWorldScratch", "Shadowmaps" );
		for ( int i = 0; i < m_WorldScratch.Count(); ++i )
		{
			WorldScratch_t &scratch = m_WorldScratch[i];
			int refs = scratch.list->AddRef(); scratch.list->Release();
			if ( refs != 2 ) continue; // pool owner + this temporary probe
			m_pWorldRenderList = scratch.list; m_pWorldListInfo = scratch.info;
			return;
		}
		WorldScratch_t scratch;
		scratch.list = render->CreateWorldList(); scratch.info = new ClientWorldListInfo_t;
		m_WorldScratch.AddToTail( scratch );
		m_pWorldRenderList = scratch.list; m_pWorldListInfo = scratch.info;
	}
	const ShadowMapDepthScene_t *m_pScene;
	ViewCustomVisibility_t *m_pReceiverVis;
};

static CFeatureShadowDepthView *s_pFeatureShadowDepthView = NULL;

void ViewRender_ClearShadowMapScenes()
{
	if ( s_pFeatureShadowDepthView ) s_pFeatureShadowDepthView->ClearWorldScratch();
}

void ViewRender_DrawShadowMapScene( const ShadowMapDepthScene_t &scene )
{
	static CFeatureShadowDepthView shadowView( CViewRender::GetMainView() );
	s_pFeatureShadowDepthView = &shadowView;
	CBase3dView *active = CViewRender::GetMainView()->GetActiveRenderer();
	ViewCustomVisibility_t *customVis = active ? static_cast<CRendering3dView *>(active)->GetCustomVisibility() : NULL;
	shadowView.SetScene( scene, customVis );
	CViewRender::GetMainView()->AddViewToScene( &shadowView );
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CFreezeFrameView::Setup( const CViewSetup &shadowViewIn )
{
	BaseClass::Setup( shadowViewIn );

	KeyValues *pVMTKeyValues = new KeyValues( "UnlitGeneric" );
	pVMTKeyValues->SetString( "$basetexture", IsX360() ? "_rt_FullFrameFB1" : "_rt_FullScreen" );
	pVMTKeyValues->SetInt( "$nocull", 1 );
	pVMTKeyValues->SetInt( "$nofog", 1 );
	pVMTKeyValues->SetInt( "$ignorez", 1 );
	m_pFreezeFrame.Init( "FreezeFrame_FullScreen", TEXTURE_GROUP_OTHER, pVMTKeyValues );
	m_pFreezeFrame->Refresh();

	m_TranslucentSingleColor.Init( "debug/debugtranslucentsinglecolor", TEXTURE_GROUP_OTHER );
}


//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
void CFreezeFrameView::Draw( void )
{
	CMatRenderContextPtr pRenderContext( materials );

#if defined( _X360 )
	pRenderContext->PushVertexShaderGPRAllocation( 16 ); //max out pixel shader threads
#endif

	// we might only need half of the texture if we're rendering in stereo
	int nTexX0 = 0, nTexY0 = 0;
	int nTexX1 = width, nTexY1 = height;
	int nTexWidth = width, nTexHeight = height;

	switch( m_eStereoEye )
	{
	case STEREO_EYE_LEFT:
		nTexX1 = width;
		nTexWidth *= 2;
		break;

	case STEREO_EYE_RIGHT:
		nTexX0 = width;
		nTexX1 = width*2;
		nTexWidth *= 2;
		break;
	}

	pRenderContext->DrawScreenSpaceRectangle( m_pFreezeFrame, x, y, width, height,
		nTexX0, nTexY0, nTexX1-1, nTexY1-1, nTexWidth, nTexHeight );

	//Fake a fade during freezeframe view.
	if ( g_flFreezeFlash >= gpGlobals->curtime && engine->IsTakingScreenshot() == false )
	{
		// Overlay screen fade on entire screen
		IMaterial* pMaterial = m_TranslucentSingleColor;

		int iFadeAlpha = FREEZECAM_SNAPSHOT_FADE_SPEED * ( g_flFreezeFlash - gpGlobals->curtime );
		
		iFadeAlpha = MIN( iFadeAlpha, 255 );
		iFadeAlpha = MAX( 0, iFadeAlpha );
		
		pMaterial->AlphaModulate( iFadeAlpha * ( 1.0f / 255.0f ) );
		pMaterial->ColorModulate( 1.0f,	1.0f, 1.0f );
		pMaterial->SetMaterialVarFlag( MATERIAL_VAR_IGNOREZ, true );

		pRenderContext->DrawScreenSpaceRectangle( pMaterial, x, y, width, height, 0, 0, width-1, height-1, width, height );
	}

#if defined( _X360 )
	pRenderContext->PopVertexShaderGPRAllocation();
#endif
}

//-----------------------------------------------------------------------------
// Pops a water render target
//-----------------------------------------------------------------------------
bool CBaseWorldView::AdjustView( float waterHeight )
{
	if( m_DrawFlags & DF_RENDER_REFRACTION )
	{
		ITexture *pTexture = GetWaterRefractionTexture();

		// Use the aspect ratio of the main view! So, don't recompute it here
		x = y = 0;
		width = pTexture->GetActualWidth();
		height = pTexture->GetActualHeight();

		return true;
	}

	if( m_DrawFlags & DF_RENDER_REFLECTION )
	{
		ITexture *pTexture = GetWaterReflectionTexture();

		// If the main view is overriding the projection matrix (for Stereo or
		// some other nefarious purpose) make sure to include any Y offset in 
		// the custom projection matrix in our reflected overridden projection
		// matrix.
		if( m_bViewToProjectionOverride )
		{
			m_ViewToProjection[1][2] = -m_ViewToProjection[1][2];
		}

		// Use the aspect ratio of the main view! So, don't recompute it here
		x = y = 0;
		width = pTexture->GetActualWidth();
		height = pTexture->GetActualHeight();
		angles[0] = -angles[0];
		angles[2] = -angles[2];
		origin[2] -= 2.0f * ( origin[2] - (waterHeight));
		return true;
	}

	return false;
}


//-----------------------------------------------------------------------------
// Pops a water render target
//-----------------------------------------------------------------------------
void CBaseWorldView::PushView( float waterHeight )
{
	float spread = 2.0f;
	if( m_DrawFlags & DF_FUDGE_UP )
	{
		waterHeight += spread;
	}
	else
	{
		waterHeight -= spread;
	}

	MaterialHeightClipMode_t clipMode = MATERIAL_HEIGHTCLIPMODE_DISABLE;
	if ( ( m_DrawFlags & DF_CLIP_Z ) && mat_clipz.GetBool() )
	{
		if( m_DrawFlags & DF_CLIP_BELOW )
		{
			clipMode = MATERIAL_HEIGHTCLIPMODE_RENDER_ABOVE_HEIGHT;
		}
		else
		{
			clipMode = MATERIAL_HEIGHTCLIPMODE_RENDER_BELOW_HEIGHT;
		}
	}

	CMatRenderContextPtr pRenderContext( materials );

	if( m_DrawFlags & DF_RENDER_REFRACTION )
	{
		pRenderContext->SetFogZ( waterHeight );
		pRenderContext->SetHeightClipZ( waterHeight );
		pRenderContext->SetHeightClipMode( clipMode );

		// Have to re-set up the view since we reset the size
		render->Push3DView( *this, m_ClearFlags, GetWaterRefractionTexture(), GetFrustum() );

		return;
	}

	if( m_DrawFlags & DF_RENDER_REFLECTION )
	{
		ITexture *pTexture = GetWaterReflectionTexture();

		pRenderContext->SetFogZ( waterHeight );

		bool bSoftwareUserClipPlane = g_pMaterialSystemHardwareConfig->UseFastClipping();
		if( bSoftwareUserClipPlane && ( origin[2] > waterHeight - r_eyewaterepsilon.GetFloat() ) )
		{
			waterHeight = origin[2] + r_eyewaterepsilon.GetFloat();
		}

		pRenderContext->SetHeightClipZ( waterHeight );
		pRenderContext->SetHeightClipMode( clipMode );

		render->Push3DView( *this, m_ClearFlags, pTexture, GetFrustum() );

		SetLightmapScaleForWater();
		return;
	}

	if ( m_ClearFlags & ( VIEW_CLEAR_DEPTH | VIEW_CLEAR_COLOR | VIEW_CLEAR_STENCIL ) )
	{
		if ( m_ClearFlags & VIEW_CLEAR_OBEY_STENCIL )
		{
			pRenderContext->ClearBuffersObeyStencil( m_ClearFlags & VIEW_CLEAR_COLOR, m_ClearFlags & VIEW_CLEAR_DEPTH );
		}
		else
		{
			pRenderContext->ClearBuffers( m_ClearFlags & VIEW_CLEAR_COLOR, m_ClearFlags & VIEW_CLEAR_DEPTH, m_ClearFlags & VIEW_CLEAR_STENCIL );
		}
	}

	pRenderContext->SetHeightClipMode( clipMode );
	if ( clipMode != MATERIAL_HEIGHTCLIPMODE_DISABLE )
	{   
		pRenderContext->SetHeightClipZ( waterHeight );
	}
}


//-----------------------------------------------------------------------------
// Pops a water render target
//-----------------------------------------------------------------------------
void CBaseWorldView::PopView()
{
	CMatRenderContextPtr pRenderContext( materials );

	pRenderContext->SetHeightClipMode( MATERIAL_HEIGHTCLIPMODE_DISABLE );
	if( m_DrawFlags & (DF_RENDER_REFRACTION | DF_RENDER_REFLECTION) )
	{
		if ( IsX360() )
		{
			// these renders paths used their surfaces, so blit their results
			if ( m_DrawFlags & DF_RENDER_REFRACTION )
			{
				pRenderContext->CopyRenderTargetToTextureEx( GetWaterRefractionTexture(), NULL, NULL );
			}
			if ( m_DrawFlags & DF_RENDER_REFLECTION )
			{
				pRenderContext->CopyRenderTargetToTextureEx( GetWaterReflectionTexture(), NULL, NULL );
			}
		}

		render->PopView( GetFrustum() );
		if (SavedLinearLightMapScale.x>=0)
		{
			pRenderContext->SetToneMappingScaleLinear(SavedLinearLightMapScale);
			SavedLinearLightMapScale.x=-1;
		}
	}
}


//-----------------------------------------------------------------------------
// Draws the world + entities
//-----------------------------------------------------------------------------
void CBaseWorldView::DrawSetup( float waterHeight, int nSetupFlags, float waterZAdjust, int iForceViewLeaf )
{
	int savedViewID = g_CurrentViewID;
	g_CurrentViewID = VIEW_ILLEGAL;

	bool bViewChanged = AdjustView( waterHeight );

	if ( bViewChanged )
	{
		render->Push3DView( *this, 0, NULL, GetFrustum() );
	}


	// Build caster worlds before Shader_WorldBegin creates this receiver's
	// decal/overlay lists. Keep the packet alive through DrawExecute; water,
	// monitor and intro views have independent instances/scopes.
	m_ShadowReceiverScope.Begin( *this, ShadowMapViewKind( (view_id_t)savedViewID, nSetupFlags ) );
	render->BeginUpdateLightmaps();

	bool bDrawEntities = ( nSetupFlags & DF_DRAW_ENTITITES ) != 0;
	bool bDrawReflection = ( nSetupFlags & DF_RENDER_REFLECTION ) != 0;
	BuildWorldRenderLists( bDrawEntities, iForceViewLeaf, true, false, bDrawReflection ? &waterHeight : NULL );

	PruneWorldListInfo();

	if ( bDrawEntities )
	{
		BuildRenderableRenderLists( savedViewID );
	}

	render->EndUpdateLightmaps();

	if ( bViewChanged )
	{
		render->PopView( GetFrustum() );
	}

#ifdef TF_CLIENT_DLL
	bool bVisionOverride = ( localplayer_visionflags.GetInt() & ( 0x01 ) ); // Pyro-vision Goggles

	if ( savedViewID == VIEW_MAIN && bVisionOverride && pyro_dof.GetBool() )
	{
		SSAO_DepthPass();
	}
#endif

	g_CurrentViewID = savedViewID;
}


void MaybeInvalidateLocalPlayerAnimation()
{
	C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
	if ( ( pPlayer != NULL ) && pPlayer->InFirstPersonView() )
	{
		// We sometimes need different animation for the main view versus the shadow rendering,
		// so we need to reset the cache to ensure this actually happens.
		pPlayer->InvalidateBoneCache();

		C_BaseCombatWeapon *pWeapon = pPlayer->GetActiveWeapon();
		if ( pWeapon != NULL )
		{
			pWeapon->InvalidateBoneCache();
		}

#if defined USES_ECON_ITEMS
		// ...and all the things you're wearing/holding/etc
		int NumWearables = pPlayer->GetNumWearables();
		for ( int i = 0; i < NumWearables; ++i )
		{
			CEconWearable* pItem = pPlayer->GetWearable ( i );
			if ( pItem != NULL )
			{
				pItem->InvalidateBoneCache();
			}
		}
#endif // USES_ECON_ITEMS

	}
}

static void AppendMotionVectorEntries( CClientRenderablesList::CEntry *pEntries, int nEntries, CUtlVector< CClientRenderablesList::CEntry > &list )
{
	for ( int i = 0; i < nEntries; ++i )
	{
		IClientRenderable *pRenderable = pEntries[i].m_pRenderable;
		if ( pRenderable && pRenderable->GetIClientUnknown()->GetBaseEntity() )
			list.AddToTail( pEntries[i] );
	}
}

void CBaseWorldView::CollectMotionVectorRenderables( CUtlVector< CClientRenderablesList::CEntry > &list )
{
	list.RemoveAll();

	AppendMotionVectorEntries( m_pRenderablesList->m_RenderGroups[ RENDER_GROUP_OPAQUE_BRUSH ], m_pRenderablesList->m_RenderGroupCounts[ RENDER_GROUP_OPAQUE_BRUSH ], list );
	for ( int bucket = 0; bucket < RENDER_GROUP_CFG_NUM_OPAQUE_ENT_BUCKETS; ++bucket )
	{
		const int group = RENDER_GROUP_OPAQUE_ENTITY_HUGE + 2 * bucket;
		AppendMotionVectorEntries( m_pRenderablesList->m_RenderGroups[ group ], m_pRenderablesList->m_RenderGroupCounts[ group ], list );
	}
}

void CBaseWorldView::DrawMotionVectors( const CUtlVector< CClientRenderablesList::CEntry > &list )
{
	VPROF_BUDGET( "CBaseWorldView::DrawMotionVectors", VPROF_BUDGETGROUP_OTHER_UNACCOUNTED );

	ITexture *pRT = MotionVectorsDX12_RenderTarget();
	if ( !pRT )
		return;

	// Water views draw VIEW_MAIN several times per frame: the first call begins the pass, later calls append.
	static int s_nLastFrame = -1;
	const bool bFirstThisFrame = s_nLastFrame != gpGlobals->framecount;
	s_nLastFrame = gpGlobals->framecount;

	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "Motion vectors" );
	pRenderContext->PushRenderTargetAndViewport( pRT, x, y, width, height );
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_MOTION_PASS, bFirstThisFrame ? DX12_MOTION_PASS_BEGIN_MAIN : DX12_MOTION_PASS_APPEND_MAIN );
	if ( bFirstThisFrame )
		MotionVectorsDX12_RecordMainPassBegin();

	for ( int i = 0; i < list.Count(); ++i )
	{
		const CClientRenderablesList::CEntry &entry = list[i];
		pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_MOTION_OBJECT, MotionVectorsDX12_ObjectKey( entry.m_pRenderable ) );
		DrawOpaqueRenderable( entry.m_pRenderable, entry.m_TwoPass != 0, DEPTH_MODE_NORMAL );
	}

	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_MOTION_OBJECT, 0 );
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_MOTION_PASS, DX12_MOTION_PASS_END );
	pRenderContext->PopRenderTargetAndViewport();
}

void CBaseWorldView::DrawDeferredSkybox( view_id_t viewID )
{
	if ( viewID != VIEW_MAIN || !m_pMainView->DrawDeferredSkybox() )
		return;

	// Matrices and enhanced receiver packets are stacked; engine near/far metadata, client current-view
	// globals, visibility, detail generations and prop opacity are not. Opaque decals/overlays are already
	// consumed; main translucent surfaces use the retained world list and build their own decal fragments.
	render->Push3DView( *this, VIEW_NO_DRAW, NULL, NULL );
	render->PopView( NULL );
	SetupCurrentView( origin, angles, viewID );
	unsigned int visFlags;
	m_pMainView->SetupVis( *this, visFlags, m_pCustomVisibility );
	if ( m_DrawFlags & DF_DRAW_ENTITITES )
	{
		render->BeginUpdateLightmaps();
		UpdateRenderablesOpacity();
		BuildRenderableRenderLists( viewID );
		render->EndUpdateLightmaps();
	}
	EnableWorldFog();
}

void CBaseWorldView::DrawExecute( float waterHeight, view_id_t viewID, float waterZAdjust, float flWaterFogEnd,
	bool bWaterFrameBuffer, bool bCheapWaterView )
{
	int savedViewID = g_CurrentViewID;

	// Publish the view classification before shadow preparation and any material
	// draw. DX12 uses these explicit bits for the reduced auxiliary path.
	int iDrawFlagsBackup = m_DrawFlags;
	const int nDX12DrawFlags = m_DrawFlags | m_pMainView->GetBaseDrawFlags();
	int nDX12ViewFlags = 0;
	if ( nDX12DrawFlags & DF_RENDER_REFLECTION )
		nDX12ViewFlags |= DX12_VIEW_FLAG_REFLECTION;
	if ( nDX12DrawFlags & DF_RENDER_REFRACTION )
		nDX12ViewFlags |= DX12_VIEW_FLAG_REFRACTION;
	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_VIEW_FLAGS, nDX12ViewFlags );

	// @MULTICORE (toml 8/16/2006): rethink how, where, and when this is done...
	g_CurrentViewID = VIEW_SHADOW_DEPTH_TEXTURE;
	MaybeInvalidateLocalPlayerAnimation();
	g_pClientShadowMgr->ComputeShadowTextures( *this, m_pWorldListInfo->m_LeafCount, m_pWorldListInfo->m_pLeafList );
	MaybeInvalidateLocalPlayerAnimation();

	// Make sure sound doesn't stutter
	engine->Sound_ExtraUpdate();

	g_CurrentViewID = viewID;
	m_DrawFlags |= m_pMainView->GetBaseDrawFlags();


	PushView( waterHeight );
	CShadowMapReceiverScope &shadowScope = m_ShadowReceiverScope;

#if defined( _X360 )
	pRenderContext->PushVertexShaderGPRAllocation( 32 );
#endif

	ITexture *pSaveFrameBufferCopyTexture = pRenderContext->GetFrameBufferCopyTexture( 0 );
	if ( engine->GetDXSupportLevel() >= 80 )
	{
		pRenderContext->SetFrameBufferCopyTexture( GetPowerOfTwoFrameBufferTexture() );
	}

	const bool bMainSceneView = viewID == VIEW_MAIN && m_eStereoEye == STEREO_EYE_MONO && !building_cubemaps.GetBool() &&
		!g_pIntroData && !( m_DrawFlags & ( DF_RENDER_REFLECTION | DF_RENDER_REFRACTION ) );
#if defined( L4D2 )
	const bool bCheapWaterSSR = bCheapWaterView && bMainSceneView && ( m_DrawFlags & DF_RENDER_WATER ) &&
		( m_DrawFlags & DF_DRAW_ENTITITES ) && r_drawopaqueworld.GetBool() &&
		pRenderContext->GetRenderTarget() == nullptr && ScreenSpaceDX12_WaterSSREnabled();
	if ( bCheapWaterSSR )
		m_DrawFlags &= ~DF_RENDER_WATER;
	if ( bWaterFrameBuffer )
	{
		// The main opaque scene produces native vertical water depth.
		m_DrawFlags &= ~DF_RENDER_WATER;
		pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_L4D2_WRITE_WATER_FOG_TO_DESTALPHA, 1 );
	}
#endif

	pRenderContext.SafeRelease();

	ERenderDepthMode DepthMode = DEPTH_MODE_NORMAL;

	if ( shadowScope.CanDraw() )
	{
	const bool bDrawEntities = ( m_DrawFlags & DF_DRAW_ENTITITES ) != 0;

	// Use the normal world/model submission, never the flashlight shadow list or shadow-LOD studio path.
	// The backend changes only pixel coverage/color writes, so vertex transforms, skinning, flex and LOD match.
	// The backend keeps alpha-tested opaque draws on depth-EQUAL from the end of the prepass to the screen-space EndView.
	// Without a bracket (no contacts, SSR or volumetrics) the prepass alone must close that scope before translucency,
	// or alpha-tested materials drawn in the translucent pass (fences) fail EQUAL against depth they never wrote.
	IShaderAPIDX12ScreenSpace *pPrepassScope = nullptr;
	if ( bMainSceneView )
	{
		IShaderAPIDX12ScreenSpace *pDepthPrepass = ScreenSpaceDX12_DepthPrepass();
		CMatRenderContextPtr pDepthContext( materials );
		if ( pDepthPrepass && pDepthContext->GetRenderTarget() == nullptr )
		{
			PIXEVENT( pDepthContext, "Opaque depth prepass" );
			pDepthPrepass->BeginDepthPrepass();
			// Viewmodels first: neither the rest of this prepass nor the scene then shades under them.
			m_pMainView->DrawViewModelDepthPrepass();
			if ( r_drawopaqueworld.GetBool() )
			{
				const unsigned long flags = BuildEngineDrawWorldListFlags( m_DrawFlags ) &
					~( DRAWWORLDLISTS_DRAW_SKYBOX | DRAWWORLDLISTS_DRAW_WATERSURFACE );
				render->DrawWorldLists( m_pWorldRenderList, flags, waterZAdjust );
			}
			if ( bDrawEntities )
				DrawOpaqueRenderables( DEPTH_MODE_NORMAL, true );
			pDepthPrepass->EndDepthPrepass();
			pPrepassScope = pDepthPrepass;
		}
	}

	IShaderAPIDX12ScreenSpace *pScreenSpace = nullptr;
	CMatRenderContextPtr pEffectContext;
	IMatRenderContextDX12 *pNativeScene = nullptr;
	bool bContacts = false, bSSR = false;
	const bool bBounce = ScreenSpaceDX12_ViewModelBounce();
	if ( bDrawEntities && bMainSceneView )
	{
		pEffectContext.GetFrom( materials );
		// Native color is represented by NULL; BeginView replay verifies the actual scene color/depth pair.
		if ( pEffectContext->GetRenderTarget() == nullptr )
		{
			Vector forward;
			AngleVectors( angles, &forward );
			pScreenSpace = ScreenSpaceDX12_BeginView( pEffectContext, origin, forward, bContacts, bSSR );
			if ( pScreenSpace )
				pNativeScene = ScreenSpaceDX12_NativeContext( pEffectContext );
		}
	}
	if ( pNativeScene && bContacts )
	{
		pNativeScene->BeginSceneContacts( false, m_pMainView->ViewModelDepthInScene() );
		if ( !pPrepassScope )
		{
			DrawWorld( waterZAdjust );
			DrawOpaqueRenderables( DEPTH_MODE_NORMAL, true );
		}
		pNativeScene->EndSceneContacts();
	}

	// PBR shaders write their G-buffer (world normal, F0/roughness) beside the scene color in the opaque scene pass of the main view only.
	const bool bGBuffer = bDrawEntities && ( viewID == VIEW_MAIN ) && ( m_eStereoEye == STEREO_EYE_MONO ) && !building_cubemaps.GetBool() && PBRDebugDX12_GBufferEnabled();
	if ( bGBuffer )
	{
		CMatRenderContextPtr pGBufferContext( materials );
		pGBufferContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_PBR_GBUFFER_PASS,
			bBounce ? DX12_GBUFFER_PASS_BOUNCE : DX12_GBUFFER_PASS_BEGIN );
	}
	if ( viewID == VIEW_MAIN )
	{
		CMatRenderContextPtr pPass( materials );
		PIXEVENT( pPass, "Opaque world" );
		DrawWorld( waterZAdjust );
	}
	else
		DrawWorld( waterZAdjust );
#if defined( L4D2 )
	// Native draws the fog-distance blocker with this view's height clip still
	// active, after the opaque world and before entities.
	if ( ( m_DrawFlags & DF_CLIP_Z ) && !( m_DrawFlags & DF_CLIP_BELOW ) )
		m_pMainView->DrawUnderwaterFogBlocker( flWaterFogEnd );
#endif
	CUtlVector< CClientRenderablesList::CEntry > motionEntries;
	const bool bMotionVectors = bDrawEntities && ( viewID == VIEW_MAIN ) && ( m_eStereoEye == STEREO_EYE_MONO ) && MotionVectorsDX12_Enabled() && !building_cubemaps.GetBool();
	if ( bMotionVectors )
		CollectMotionVectorRenderables( motionEntries );
	if ( bDrawEntities )
	{
		if ( viewID == VIEW_MAIN )
		{
			CMatRenderContextPtr pPass( materials );
			PIXEVENT( pPass, "Opaque renderables" );
			DrawOpaqueRenderables( DepthMode );
		}
		else
			DrawOpaqueRenderables( DepthMode );
	}
	if ( bGBuffer )
	{
		CMatRenderContextPtr pGBufferContext( materials );
		pGBufferContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_PBR_GBUFFER_PASS, DX12_GBUFFER_PASS_END );
	}
	if ( bMotionVectors )
		DrawMotionVectors( motionEntries );

#if defined( L4D2 )
	if ( bWaterFrameBuffer || bCheapWaterSSR )
	{
		pRenderContext.GetFrom( materials );
		if ( bWaterFrameBuffer )
			pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_L4D2_WRITE_WATER_FOG_TO_DESTALPHA, 0 );
		ITexture *pOpaqueColor = CopyL4D2WaterRefractionTexture( pRenderContext, *this );
		const bool bWaterScope = pNativeScene && bSSR && r_drawopaqueworld.GetBool();
		if ( bWaterScope )
			pNativeScene->BeginSceneWaterSSR( pOpaqueColor );
		pRenderContext.SafeRelease();

		int nOpaqueDrawFlags = m_DrawFlags;
		m_DrawFlags = DF_RENDER_WATER;
		{
			CMatRenderContextPtr pPass( materials );
			PIXEVENT( pPass, "Water surfaces" );
			DrawWorld( waterZAdjust );
		}
		if ( bWaterScope )
			pNativeScene->EndSceneWaterSSR();
		m_DrawFlags = nOpaqueDrawFlags | DF_RENDER_WATER;
	}
#endif

	DrawDeferredSkybox( viewID );

	if ( bDrawEntities )
	{
		// GTAO over the complete opaque scene, before any translucency; the client latches repeats within a frame. The
		// AO term is computed before SSR, which occludes its reflected hits with it, and applied after SSR's correction.
		const bool bGtao = viewID == VIEW_MAIN && m_eStereoEye == STEREO_EYE_MONO && !building_cubemaps.GetBool() &&
			!ScreenSpaceDX12_ContactDebug() && GTAODX12_Enabled();
		if ( bGtao )
		{
			CMatRenderContextPtr pGtaoContext( materials );
			PIXEVENT( pGtaoContext, "GTAO compute" );
			GTAODX12_Compute( pGtaoContext, m_pMainView->ViewModelDepthInScene() );
		}
		if ( pScreenSpace )
		{
			if ( pNativeScene && bBounce )
				pNativeScene->DrawSceneBounce( false );
			if ( pNativeScene && bSSR )
				pNativeScene->DispatchSceneSSR();
			pScreenSpace->EndView();
		}
		else if ( pPrepassScope )
			pPrepassScope->EndView();
		if ( bGtao )
		{
			CMatRenderContextPtr pGtaoContext( materials );
			PIXEVENT( pGtaoContext, "GTAO apply" );
			GTAODX12_Apply( pGtaoContext );
		}
		// mat_pbr_showgbuffer replaces the opaque scene color with the selected G-buffer channel (after GTAO, so AO does not tint it).
		if ( bGBuffer && !ScreenSpaceDX12_ContactDebug() )
			PBRDebugDX12_Dispatch();

#ifdef TF_CLIENT_DLL
		bool bVisionOverride = ( localplayer_visionflags.GetInt() & ( 0x01 ) ); // Pyro-vision Goggles

		if ( g_CurrentViewID == VIEW_MAIN && bVisionOverride && pyro_dof.GetBool() ) // Pyro-vision Goggles
		{
			DrawDepthOfField();
		}
#endif
		if ( viewID == VIEW_MAIN )
		{
			CMatRenderContextPtr pPass( materials );
			PIXEVENT( pPass, "Translucent" );
			DrawTranslucentRenderables( false, false );
			DrawNoZBufferTranslucentRenderables();
		}
		else
		{
			DrawTranslucentRenderables( false, false );
			DrawNoZBufferTranslucentRenderables();
		}
	}
	else
	{
#ifdef TF_CLIENT_DLL
		bool bVisionOverride = ( localplayer_visionflags.GetInt() & ( 0x01 ) ); // Pyro-vision Goggles

		if ( g_CurrentViewID == VIEW_MAIN && bVisionOverride && pyro_dof.GetBool() ) // Pyro-vision Goggles
		{
			DrawDepthOfField();
		}
#endif
		// Draw translucent world brushes only, no entities
		if ( viewID == VIEW_MAIN )
		{
			CMatRenderContextPtr pPass( materials );
			PIXEVENT( pPass, "Translucent" );
			DrawTranslucentWorldInLeaves( false );
		}
		else
			DrawTranslucentWorldInLeaves( false );
	}
	}

	// issue the pixel visibility tests for sub-views
	if ( !IsMainView( CurrentViewID() ) && CurrentViewID() != VIEW_INTRO_CAMERA )
	{
		PixelVisibility_EndCurrentView();
	}

	pRenderContext.GetFrom( materials );
	pRenderContext->SetFrameBufferCopyTexture( pSaveFrameBufferCopyTexture );
	shadowScope.Finish();
	PopView();
	pRenderContext->SetIntRenderingParameter( INT_RENDERPARM_DX12_VIEW_FLAGS, 0 );

	m_DrawFlags = iDrawFlagsBackup;

	g_CurrentViewID = savedViewID;

#if defined( _X360 )
	pRenderContext->PopVertexShaderGPRAllocation();
#endif
}


void CBaseWorldView::SSAO_DepthPass()
{
	if ( !g_pMaterialSystemHardwareConfig->SupportsPixelShaders_2_0() )
	{
		return;
	}

#if 1
	VPROF_BUDGET( "CSimpleWorldView::SSAO_DepthPass", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );

	int savedViewID = g_CurrentViewID;
	g_CurrentViewID = VIEW_SSAO;

	ITexture *pSSAO = materials->FindTexture( "_rt_ResolvedFullFrameDepth", TEXTURE_GROUP_RENDER_TARGET );

	CMatRenderContextPtr pRenderContext( materials );

	pRenderContext->ClearColor4ub( 255, 255, 255, 255 );

#if defined( _X360 )
	Assert(0); // rebalance this if we ever use this on 360
	pRenderContext->PushVertexShaderGPRAllocation( 112 ); //almost all work is done in vertex shaders for depth rendering, max out their threads
#endif

	pRenderContext.SafeRelease();

	if( IsPC() )
	{
		render->Push3DView( (*this), VIEW_CLEAR_DEPTH | VIEW_CLEAR_COLOR, pSSAO, GetFrustum() );
	}
	else if( IsX360() )
	{
		render->Push3DView( (*this), VIEW_CLEAR_DEPTH | VIEW_CLEAR_COLOR, pSSAO, GetFrustum() );
	}

	MDLCACHE_CRITICAL_SECTION();

	engine->Sound_ExtraUpdate();	// Make sure sound doesn't stutter

	m_DrawFlags |= DF_SSAO_DEPTH_PASS;

	{
		VPROF_BUDGET( "DrawWorld", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );
		DrawWorld( 0.0f );
	}

	// Draw opaque and translucent renderables with appropriate override materials
	// OVERRIDE_SSAO_DEPTH_WRITE is OK with a NULL material pointer
	modelrender->ForcedMaterialOverride( NULL, OVERRIDE_SSAO_DEPTH_WRITE );	

	{
		VPROF_BUDGET( "DrawOpaqueRenderables", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );
		DrawOpaqueRenderables( DEPTH_MODE_SSA0 );
	}

#if 0
	if ( m_bRenderFlashlightDepthTranslucents || r_flashlightdepth_drawtranslucents.GetBool() )
	{
		VPROF_BUDGET( "DrawTranslucentRenderables", VPROF_BUDGETGROUP_SHADOW_DEPTH_TEXTURING );
		DrawTranslucentRenderables( false, true );
	}
#endif

	modelrender->ForcedMaterialOverride( 0 );

	m_DrawFlags &= ~DF_SSAO_DEPTH_PASS;

	pRenderContext.GetFrom( materials );

	if( IsX360() )
	{
		//Resolve() the depth texture here. Before the pop so the copy will recognize that the resolutions are the same
		pRenderContext->CopyRenderTargetToTextureEx( NULL, -1, NULL, NULL );
	}

	render->PopView( GetFrustum() );

#if defined( _X360 )
	pRenderContext->PopVertexShaderGPRAllocation();
#endif

	pRenderContext.SafeRelease();

	g_CurrentViewID = savedViewID;
#endif
}


void CBaseWorldView::DrawDepthOfField( )
{
	if ( !g_pMaterialSystemHardwareConfig->SupportsPixelShaders_2_0() )
	{
		return;
	}

	CMatRenderContextPtr pRenderContext( materials );

	ITexture *pSmallFB0 = materials->FindTexture( "_rt_smallfb0", TEXTURE_GROUP_RENDER_TARGET );
	ITexture *pSmallFB1 = materials->FindTexture( "_rt_smallfb1", TEXTURE_GROUP_RENDER_TARGET );

	Rect_t	DestRect;
	int w = pSmallFB0->GetActualWidth();
	int h = pSmallFB0->GetActualHeight();
	DestRect.x = 0;
	DestRect.y = 0;
	DestRect.width = w;
	DestRect.height = h;

	pRenderContext->CopyRenderTargetToTextureEx( pSmallFB0, 0, NULL, &DestRect );

	IMaterial *pPyroBlurXMaterial = materials->FindMaterial( "dev/pyro_blur_filter_x", TEXTURE_GROUP_OTHER );
	IMaterial *pPyroBlurYMaterial = materials->FindMaterial( "dev/pyro_blur_filter_y", TEXTURE_GROUP_OTHER );

	pRenderContext->PushRenderTargetAndViewport( pSmallFB1, 0, 0, w, h );
	pRenderContext->DrawScreenSpaceRectangle( pPyroBlurYMaterial, 0, 0, w, h, 0, 0, w - 1, h - 1, w, h );
	pRenderContext->PopRenderTargetAndViewport();

	pRenderContext->PushRenderTargetAndViewport( pSmallFB0, 0, 0, w, h );
	pRenderContext->DrawScreenSpaceRectangle( pPyroBlurXMaterial, 0, 0, w, h, 0, 0, w - 1, h - 1, w, h );
	pRenderContext->PopRenderTargetAndViewport();

	IMaterial *pPyroDepthOfFieldMaterial = materials->FindMaterial( "dev/pyro_dof",  TEXTURE_GROUP_OTHER );

	pRenderContext->DrawScreenSpaceRectangle( pPyroDepthOfFieldMaterial, x, y, width, height, 0, 0, width-1, height-1, width, height );
}

//-----------------------------------------------------------------------------
// Draws the scene when there's no water or only cheap water
//-----------------------------------------------------------------------------
void CSimpleWorldView::Setup( const CViewSetup &simpleView, int nClearFlags, bool bDrawSkybox, const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t &waterInfo, ViewCustomVisibility_t *pCustomVisibility )
{
	BaseClass::Setup( simpleView );

	m_ClearFlags = nClearFlags;
	m_DrawFlags = DF_DRAW_ENTITITES;

	if ( !waterInfo.m_bOpaqueWater )
	{
		m_DrawFlags |= DF_RENDER_UNDERWATER | DF_RENDER_ABOVEWATER;
	}
	else
	{
		bool bViewIntersectsWater = DoesViewPlaneIntersectWater( fogInfo.m_flWaterHeight, fogInfo.m_nVisibleFogVolume );
		if( bViewIntersectsWater )
		{
			// have to draw both sides if we can see both.
			m_DrawFlags |= DF_RENDER_UNDERWATER | DF_RENDER_ABOVEWATER;
		}
		else if ( fogInfo.m_bEyeInFogVolume )
		{
			m_DrawFlags |= DF_RENDER_UNDERWATER;
		}
		else
		{
			m_DrawFlags |= DF_RENDER_ABOVEWATER;
		}
	}
	if ( waterInfo.m_bDrawWaterSurface )
	{
		m_DrawFlags |= DF_RENDER_WATER;
	}

	if ( !fogInfo.m_bEyeInFogVolume && bDrawSkybox )
	{
		m_DrawFlags |= DF_DRAWSKYBOX;
	}

	m_pCustomVisibility = pCustomVisibility;
	m_fogInfo = fogInfo;
}


//-----------------------------------------------------------------------------
// Draws the scene when there's no water or only cheap water
//-----------------------------------------------------------------------------
void CSimpleWorldView::Draw()
{
	VPROF( "CViewRender::ViewDrawScene_NoWater" );

	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "CSimpleWorldView::Draw" );

#if defined( _X360 )
	pRenderContext->PushVertexShaderGPRAllocation( 32 ); //lean toward pixel shader threads
#endif

	pRenderContext.SafeRelease();

	DrawSetup( 0, m_DrawFlags, 0 );

	if ( !m_fogInfo.m_bEyeInFogVolume )
	{
		EnableWorldFog();
	}
	else
	{
		m_ClearFlags |= VIEW_CLEAR_COLOR;

		SetFogVolumeState( m_fogInfo, false );

		pRenderContext.GetFrom( materials );

		unsigned char ucFogColor[3];
		pRenderContext->GetFogColor( ucFogColor );
		pRenderContext->ClearColor4ub( ucFogColor[0], ucFogColor[1], ucFogColor[2], 255 );
	}

	pRenderContext.SafeRelease();

#if defined( L4D2 )
	DrawExecute( 0, CurrentViewID(), 0, 0.0f, false, !m_fogInfo.m_bEyeInFogVolume );
#else
	DrawExecute( 0, CurrentViewID(), 0 );
#endif

	pRenderContext.GetFrom( materials );
	pRenderContext->ClearColor4ub( 0, 0, 0, 255 );

#if defined( _X360 )
	pRenderContext->PopVertexShaderGPRAllocation();
#endif
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CBaseWaterView::CalcWaterEyeAdjustments( const VisibleFogVolumeInfo_t &fogInfo,
											 float &newWaterHeight, float &waterZAdjust, bool bSoftwareUserClipPlane )
{
	if( !bSoftwareUserClipPlane )
	{
		newWaterHeight = fogInfo.m_flWaterHeight;
		waterZAdjust = 0.0f;
		return;
	}

	newWaterHeight = fogInfo.m_flWaterHeight;
	float eyeToWaterZDelta = origin[2] - fogInfo.m_flWaterHeight;
	float epsilon = r_eyewaterepsilon.GetFloat();
	waterZAdjust = 0.0f;
	if( fabs( eyeToWaterZDelta ) < epsilon )
	{
		if( eyeToWaterZDelta > 0 )
		{
			newWaterHeight = origin[2] - epsilon;
		}
		else
		{
			newWaterHeight = origin[2] + epsilon;
		}
		waterZAdjust = newWaterHeight - fogInfo.m_flWaterHeight;
	}

	//	Warning( "view.origin[2]: %f newWaterHeight: %f fogInfo.m_flWaterHeight: %f waterZAdjust: %f\n", 
	//		( float )view.origin[2], newWaterHeight, fogInfo.m_flWaterHeight, waterZAdjust );
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CBaseWaterView::CSoftwareIntersectionView::Setup( bool bAboveWater )
{
	BaseClass::Setup( *GetOuter() );

	m_DrawFlags = 0;
	m_DrawFlags = ( bAboveWater ) ? DF_RENDER_UNDERWATER : DF_RENDER_ABOVEWATER;
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CBaseWaterView::CSoftwareIntersectionView::Draw()
{
	DrawSetup( GetOuter()->m_waterHeight, m_DrawFlags, GetOuter()->m_waterZAdjust );
	DrawExecute( GetOuter()->m_waterHeight, CurrentViewID(), GetOuter()->m_waterZAdjust );
}

//-----------------------------------------------------------------------------
// Draws the scene when the view point is above the level of the water
//-----------------------------------------------------------------------------
void CAboveWaterView::Setup( const CViewSetup &viewRender, bool bDrawSkybox, const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t &waterInfo
#if defined( L4D2 )
	, bool bPreserveSkyColor
#endif
	)
{
	BaseClass::Setup( viewRender );

	m_bSoftwareUserClipPlane = g_pMaterialSystemHardwareConfig->UseFastClipping();

	CalcWaterEyeAdjustments( fogInfo, m_waterHeight, m_waterZAdjust, m_bSoftwareUserClipPlane );

	// BROKEN STUFF!
	if ( m_waterZAdjust == 0.0f )
	{
		m_bSoftwareUserClipPlane = false;
	}

	m_DrawFlags = DF_RENDER_ABOVEWATER | DF_DRAW_ENTITITES;
#if defined( L4D2 )
	if ( engine->GetDXSupportLevel() >= 92 )
		m_DrawFlags |= DF_RENDER_UNDERWATER;
#endif
	m_ClearFlags = VIEW_CLEAR_DEPTH;
#if defined( L4D2 )
	// A sky-first 3D view has already written the scene color. DF_DRAWSKYBOX only asks for another 2D sky draw.
	if ( engine->GetDXSupportLevel() >= 92 && !waterInfo.m_bRefract && !bDrawSkybox && !bPreserveSkyColor )
		m_ClearFlags |= VIEW_CLEAR_COLOR;
#endif

#ifdef PORTAL
	if( g_pPortalRender->ShouldObeyStencilForClears() )
		m_ClearFlags |= VIEW_CLEAR_OBEY_STENCIL;
#endif

	if ( bDrawSkybox )
	{
		m_DrawFlags |= DF_DRAWSKYBOX;
	}

	if ( waterInfo.m_bDrawWaterSurface )
	{
		m_DrawFlags |= DF_RENDER_WATER;
	}
	if ( !waterInfo.m_bRefract && !waterInfo.m_bOpaqueWater )
	{
		m_DrawFlags |= DF_RENDER_UNDERWATER;
	}

	m_fogInfo = fogInfo;
	m_waterInfo = waterInfo;
}

		 
//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CAboveWaterView::Draw()
{
	VPROF( "CViewRender::ViewDrawScene_EyeAboveWater" );

#if defined( L4D2 )
	if ( engine->GetDXSupportLevel() >= 92 )
	{
		DrawL4D2Water();
		return;
	}
#endif

	// eye is outside of water
	
	CMatRenderContextPtr pRenderContext( materials );
	
	// render the reflection
	if ( m_waterInfo.m_bReflect
#if defined( L4D2 )
		&& !m_waterInfo.m_bReflectSkyboxOnly
#endif
		)
	{
		m_ReflectionView.Setup( m_waterInfo.m_bReflectEntities
#if defined( L4D2 )
			, m_waterInfo.m_bReflect2DSkybox
#endif
			);
		m_pMainView->AddViewToScene( &m_ReflectionView );
	}
	
	bool bViewIntersectsWater = false;

	// render refraction
	if ( m_waterInfo.m_bRefract )
	{
		m_RefractionView.Setup();
		m_pMainView->AddViewToScene( &m_RefractionView );

		if( !m_bSoftwareUserClipPlane )
		{
			bViewIntersectsWater = DoesViewPlaneIntersectWater( m_fogInfo.m_flWaterHeight, m_fogInfo.m_nVisibleFogVolume );
		}
	}
	else if ( !( m_DrawFlags & DF_DRAWSKYBOX ) )
	{
		m_ClearFlags |= VIEW_CLEAR_COLOR;
	}

#ifdef PORTAL
	if( g_pPortalRender->ShouldObeyStencilForClears() )
		m_ClearFlags |= VIEW_CLEAR_OBEY_STENCIL;
#endif

	// NOTE!!!!!  YOU CAN ONLY DO THIS IF YOU HAVE HARDWARE USER CLIP PLANES!!!!!!
	bool bHardwareUserClipPlanes = !g_pMaterialSystemHardwareConfig->UseFastClipping();
	if( bViewIntersectsWater && bHardwareUserClipPlanes )
	{
		// This is necessary to keep the non-water fogged world from drawing underwater in 
		// the case where we want to partially see into the water.
		m_DrawFlags |= DF_CLIP_Z | DF_CLIP_BELOW;
	}

	// render the world
	DrawSetup( m_waterHeight, m_DrawFlags, m_waterZAdjust );
	EnableWorldFog();
	DrawExecute( m_waterHeight, CurrentViewID(), m_waterZAdjust );

	if ( m_waterInfo.m_bRefract )
	{
		if ( m_bSoftwareUserClipPlane )
		{
			m_SoftwareIntersectionView.Setup( true );
			m_SoftwareIntersectionView.Draw( );
		}
		else if ( bViewIntersectsWater )
		{
			m_IntersectionView.Setup();
			m_pMainView->AddViewToScene( &m_IntersectionView );
		}
	}
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CAboveWaterView::CReflectionView::Setup( bool bReflectEntities, bool bReflect2DSkybox )
{
	BaseClass::Setup( *GetOuter() );

	m_ClearFlags = VIEW_CLEAR_DEPTH;

	// NOTE: Clearing the color is unnecessary since we're drawing the skybox
	// and dest-alpha is never used in the reflection
	m_DrawFlags = DF_RENDER_REFLECTION | DF_CLIP_Z | DF_CLIP_BELOW | 
		DF_RENDER_ABOVEWATER;

	// NOTE: This will cause us to draw the 2d skybox in the reflection 
	// (which we want to do instead of drawing the 3d skybox)
	if ( bReflect2DSkybox )
		m_DrawFlags |= DF_DRAWSKYBOX;

	if( bReflectEntities )
	{
		m_DrawFlags |= DF_DRAW_ENTITITES;
	}
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CAboveWaterView::CReflectionView::Draw()
{
	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "Water reflection" );
#ifdef PORTAL
	g_pPortalRender->WaterRenderingHandler_PreReflection();
#endif

	// Store off view origin and angles and set the new view
	int nSaveViewID = CurrentViewID();
	SetupCurrentView( origin, angles, VIEW_REFLECTION );

	// Disable occlusion visualization in reflection
	bool bVisOcclusion = r_visocclusion.GetInt();
	r_visocclusion.SetValue( 0 );

	DrawSetup( GetOuter()->m_fogInfo.m_flWaterHeight, m_DrawFlags, 0.0f, GetOuter()->m_fogInfo.m_nVisibleFogVolumeLeaf );

	EnableWorldFog();
	DrawExecute( GetOuter()->m_fogInfo.m_flWaterHeight, VIEW_REFLECTION, 0.0f );

	r_visocclusion.SetValue( bVisOcclusion );
	
#ifdef PORTAL
	// deal with stencil
	g_pPortalRender->WaterRenderingHandler_PostReflection();
#endif

	// finish off the view and restore the previous view.
	SetupCurrentView( origin, angles, ( view_id_t )nSaveViewID );

	// This is here for multithreading
	pRenderContext->Flush();
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CAboveWaterView::CRefractionView::Setup()
{
	BaseClass::Setup( *GetOuter() );

	m_ClearFlags = VIEW_CLEAR_COLOR | VIEW_CLEAR_DEPTH;

	m_DrawFlags = DF_RENDER_REFRACTION | DF_CLIP_Z | 
		DF_RENDER_UNDERWATER | DF_FUDGE_UP | 
		DF_DRAW_ENTITITES ;
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CAboveWaterView::CRefractionView::Draw()
{
	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "Water refraction" );
#ifdef PORTAL
	g_pPortalRender->WaterRenderingHandler_PreRefraction();
#endif

	// Store off view origin and angles and set the new view
	int nSaveViewID = CurrentViewID();
	SetupCurrentView( origin, angles, VIEW_REFRACTION );

	DrawSetup( GetOuter()->m_waterHeight, m_DrawFlags, GetOuter()->m_waterZAdjust );

	SetFogVolumeState( GetOuter()->m_fogInfo, true );
	SetClearColorToFogColor();
	DrawExecute( GetOuter()->m_waterHeight, VIEW_REFRACTION, GetOuter()->m_waterZAdjust );

#ifdef PORTAL
	// deal with stencil
	g_pPortalRender->WaterRenderingHandler_PostRefraction();
#endif

	// finish off the view.  restore the previous view.
	SetupCurrentView( origin, angles, ( view_id_t )nSaveViewID );

	// This is here for multithreading
	pRenderContext->ClearColor4ub( 0, 0, 0, 255 );
	pRenderContext->Flush();
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CAboveWaterView::CIntersectionView::Setup()
{
	BaseClass::Setup( *GetOuter() );
	m_DrawFlags = DF_RENDER_UNDERWATER | DF_CLIP_Z | DF_DRAW_ENTITITES;
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CAboveWaterView::CIntersectionView::Draw()
{
	DrawSetup( GetOuter()->m_fogInfo.m_flWaterHeight, m_DrawFlags, 0 );

	SetFogVolumeState( GetOuter()->m_fogInfo, true );
	SetClearColorToFogColor( );
	DrawExecute( GetOuter()->m_fogInfo.m_flWaterHeight, VIEW_NONE, 0 );
	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->ClearColor4ub( 0, 0, 0, 255 );
}


//-----------------------------------------------------------------------------
// Draws the scene when the view point is under the level of the water
//-----------------------------------------------------------------------------
void CUnderWaterView::Setup( const CViewSetup &underView, bool bDrawSkybox, const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t& waterInfo )
{
	BaseClass::Setup( underView );

	m_bSoftwareUserClipPlane = g_pMaterialSystemHardwareConfig->UseFastClipping();

	CalcWaterEyeAdjustments( fogInfo, m_waterHeight, m_waterZAdjust, m_bSoftwareUserClipPlane );

	IMaterial *pWaterMaterial = fogInfo.m_pFogVolumeMaterial;
	if (engine->GetDXSupportLevel() >= 90 )					// screen voerlays underwater are a dx9 feature
	{
		IMaterialVar *pScreenOverlayVar = pWaterMaterial->FindVar( "$underwateroverlay", NULL, false );
		if ( pScreenOverlayVar && ( pScreenOverlayVar->IsDefined() ) )
		{
			char const *pOverlayName = pScreenOverlayVar->GetStringValue();
			if ( pOverlayName[0] != '0' )						// fixme!!!
			{
				IMaterial *pOverlayMaterial = materials->FindMaterial( pOverlayName,  TEXTURE_GROUP_OTHER );
				m_pMainView->SetWaterOverlayMaterial( pOverlayMaterial );
			}
		}
	}
	// NOTE: We're not drawing the 2d skybox under water since it's assumed to not be visible.

	// render the world underwater
	// Clear the color to get the appropriate underwater fog color
	m_DrawFlags = DF_FUDGE_UP | DF_RENDER_UNDERWATER | DF_DRAW_ENTITITES;
	m_ClearFlags = VIEW_CLEAR_DEPTH;

	if( !m_bSoftwareUserClipPlane )
	{
		m_DrawFlags |= DF_CLIP_Z;
	}
	if ( waterInfo.m_bDrawWaterSurface )
	{
		m_DrawFlags |= DF_RENDER_WATER;
	}
	if ( !waterInfo.m_bRefract && !waterInfo.m_bOpaqueWater )
	{
		m_DrawFlags |= DF_RENDER_ABOVEWATER;
	}

	m_fogInfo = fogInfo;
	m_waterInfo = waterInfo;
	m_bDrawSkybox = bDrawSkybox;
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CUnderWaterView::Draw()
{
	// FIXME: The 3d skybox shouldn't be drawn when the eye is under water

	VPROF( "CViewRender::ViewDrawScene_EyeUnderWater" );

	CMatRenderContextPtr pRenderContext( materials );

	// render refraction (out of water)
	if ( m_waterInfo.m_bRefract )
	{
		m_RefractionView.Setup( );
		m_pMainView->AddViewToScene( &m_RefractionView );
	}

	if ( !m_waterInfo.m_bRefract )
	{
		SetFogVolumeState( m_fogInfo, true );
		unsigned char ucFogColor[3];
		pRenderContext->GetFogColor( ucFogColor );
		pRenderContext->ClearColor4ub( ucFogColor[0], ucFogColor[1], ucFogColor[2], 255 );
	}

	DrawSetup( m_waterHeight, m_DrawFlags, m_waterZAdjust );
	SetFogVolumeState( m_fogInfo, false );
#if defined( L4D2 )
	DrawExecute( m_waterHeight, CurrentViewID(), m_waterZAdjust, m_waterInfo.m_flWaterFogEnd );
#else
	DrawExecute( m_waterHeight, CurrentViewID(), m_waterZAdjust );
#endif
	m_ClearFlags = 0;

	if( m_waterZAdjust != 0.0f && m_bSoftwareUserClipPlane && m_waterInfo.m_bRefract )
	{
		m_SoftwareIntersectionView.Setup( false );
		m_SoftwareIntersectionView.Draw( );
	}
	pRenderContext->ClearColor4ub( 0, 0, 0, 255 );

}



//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CUnderWaterView::CRefractionView::Setup()
{
	BaseClass::Setup( *GetOuter() );
	// NOTE: Refraction renders into the back buffer, over the top of the 3D skybox
	// It is then blitted out into the refraction target. This is so that
	// we only have to set up 3d sky vis once, and only render it once also!
	m_DrawFlags = DF_CLIP_Z | 
		DF_CLIP_BELOW | DF_RENDER_ABOVEWATER | 
		DF_DRAW_ENTITITES;

	m_ClearFlags = VIEW_CLEAR_DEPTH;
	if ( GetOuter()->m_bDrawSkybox )
	{
		m_ClearFlags |= VIEW_CLEAR_COLOR;
		m_DrawFlags |= DF_DRAWSKYBOX | DF_CLIP_SKYBOX;
	}
}


//-----------------------------------------------------------------------------
// 
//-----------------------------------------------------------------------------
void CUnderWaterView::CRefractionView::Draw()
{
	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "Water refraction" );
	SetFogVolumeState( GetOuter()->m_fogInfo, true );
	unsigned char ucFogColor[3];
	pRenderContext->GetFogColor( ucFogColor );
	pRenderContext->ClearColor4ub( ucFogColor[0], ucFogColor[1], ucFogColor[2], 255 );

	DrawSetup( GetOuter()->m_waterHeight, m_DrawFlags, GetOuter()->m_waterZAdjust );

	EnableWorldFog();
	DrawExecute( GetOuter()->m_waterHeight, VIEW_REFRACTION, GetOuter()->m_waterZAdjust );

	Rect_t srcRect;
	srcRect.x = x;
	srcRect.y = y;
	srcRect.width = width;
	srcRect.height = height;

	// Optionally write the rendered image to a debug texture
	if ( g_bDumpRenderTargets )
	{
		DumpTGAofRenderTarget( width, height, "WaterRefract" );
	}

#if defined( L4D2 )
	if ( engine->GetDXSupportLevel() >= 92 )
	{
		CopyL4D2WaterRefractionTexture( pRenderContext, *this );
	}
	else
#endif
	{
		ITexture *pTexture = GetWaterRefractionTexture();
		pRenderContext->CopyRenderTargetToTextureEx( pTexture, 0, &srcRect, NULL );
	}
}


//-----------------------------------------------------------------------------
//
// Reflective glass view starts here
//
//-----------------------------------------------------------------------------

//-----------------------------------------------------------------------------
// Draws the scene when the view contains reflective glass
//-----------------------------------------------------------------------------
void CReflectiveGlassView::Setup( const CViewSetup &viewRender, int nClearFlags, bool bDrawSkybox,
	const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t &waterInfo, const cplane_t &reflectionPlane )
{
	BaseClass::Setup( viewRender, nClearFlags, bDrawSkybox, fogInfo, waterInfo, NULL );
	m_ReflectionPlane = reflectionPlane;
}


bool CReflectiveGlassView::AdjustView( float flWaterHeight )
{
	ITexture *pTexture = GetWaterReflectionTexture();
		   
	// Use the aspect ratio of the main view! So, don't recompute it here
	x = y = 0;
	width = pTexture->GetActualWidth();
	height = pTexture->GetActualHeight();

	// Reflect the camera origin + vectors around the reflection plane 
	float flDist = DotProduct( origin, m_ReflectionPlane.normal ) - m_ReflectionPlane.dist;
	VectorMA( origin, - 2.0f * flDist, m_ReflectionPlane.normal, origin );

	Vector vecForward, vecUp;
	AngleVectors( angles, &vecForward, NULL, &vecUp );

	float flDot = DotProduct( vecForward, m_ReflectionPlane.normal );
	VectorMA( vecForward, - 2.0f * flDot, m_ReflectionPlane.normal, vecForward );

	flDot = DotProduct( vecUp, m_ReflectionPlane.normal );
	VectorMA( vecUp, - 2.0f * flDot, m_ReflectionPlane.normal, vecUp );

	VectorAngles( vecForward, vecUp, angles );
	return true;
}

void CReflectiveGlassView::PushView( float waterHeight )
{
	render->Push3DView( *this, m_ClearFlags, GetWaterReflectionTexture(), GetFrustum() );
	 
	Vector4D plane;
	VectorCopy( m_ReflectionPlane.normal, plane.AsVector3D() );
	plane.w = m_ReflectionPlane.dist + 0.1f;

	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->PushCustomClipPlane( plane.Base() );
}

void CReflectiveGlassView::PopView( )
{
	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->PopCustomClipPlane( );
	render->PopView( GetFrustum() );
}


//-----------------------------------------------------------------------------
// Renders reflective or refractive parts of glass
//-----------------------------------------------------------------------------
void CReflectiveGlassView::Draw()
{
	VPROF( "CReflectiveGlassView::Draw" );

	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "CReflectiveGlassView::Draw" );

	// Disable occlusion visualization in reflection
	bool bVisOcclusion = r_visocclusion.GetInt();
	r_visocclusion.SetValue( 0 );
				   
	BaseClass::Draw();

	r_visocclusion.SetValue( bVisOcclusion );

	pRenderContext->ClearColor4ub( 0, 0, 0, 255 );
	pRenderContext->Flush();
}



//-----------------------------------------------------------------------------
// Draws the scene when the view contains reflective glass
//-----------------------------------------------------------------------------
void CRefractiveGlassView::Setup( const CViewSetup &viewRender, int nClearFlags, bool bDrawSkybox,
	const VisibleFogVolumeInfo_t &fogInfo, const WaterRenderInfo_t &waterInfo, const cplane_t &reflectionPlane )
{
	BaseClass::Setup( viewRender, nClearFlags, bDrawSkybox, fogInfo, waterInfo, NULL );
	m_ReflectionPlane = reflectionPlane;
}


bool CRefractiveGlassView::AdjustView( float flWaterHeight )
{
	ITexture *pTexture = GetWaterRefractionTexture();

	// Use the aspect ratio of the main view! So, don't recompute it here
	x = y = 0;
	width = pTexture->GetActualWidth();
	height = pTexture->GetActualHeight();
	return true;
}


void CRefractiveGlassView::PushView( float waterHeight )
{
	render->Push3DView( *this, m_ClearFlags, GetWaterRefractionTexture(), GetFrustum() );

	Vector4D plane;
	VectorMultiply( m_ReflectionPlane.normal, -1, plane.AsVector3D() );
	plane.w = -m_ReflectionPlane.dist + 0.1f;

	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->PushCustomClipPlane( plane.Base() );
}


void CRefractiveGlassView::PopView( )
{
	CMatRenderContextPtr pRenderContext( materials );
	pRenderContext->PopCustomClipPlane( );
	render->PopView( GetFrustum() );
}



//-----------------------------------------------------------------------------
// Renders reflective or refractive parts of glass
//-----------------------------------------------------------------------------
void CRefractiveGlassView::Draw()
{
	VPROF( "CRefractiveGlassView::Draw" );

	CMatRenderContextPtr pRenderContext( materials );
	PIXEVENT( pRenderContext, "CRefractiveGlassView::Draw" );

	BaseClass::Draw();

	pRenderContext->ClearColor4ub( 0, 0, 0, 255 );
	pRenderContext->Flush();
}

#if defined( L4D2 )
#include "l4d2/effects/terror_view_water_views.inc"
#endif
