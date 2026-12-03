//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: DX12 motion-vector render-target and client pass helpers.
//
//===========================================================================//
#include "cbase.h"
#include "motionvectors_dx12.h"
#include "upscaler_dx12.h"
#include "framegen_dx12.h"
#include "iviewrender.h"
#include "ScreenSpaceEffects.h"
#include "igamesystem.h"
#include "materialsystem/imaterialsystem.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imaterialvar.h"
#include "materialsystem/itexture.h"
#include "materialsystem/MaterialSystemUtil.h"
#include "rendertexture.h"
#include "shaderapi/ishaderapi.h"
#include "iclientrenderable.h"
#include "tier1/interface.h"
#include "tier1/keyvalues.h"
#include "renderparm.h"
#include "scene_passes_dx12.h"
#include "../../materialsystem/mod_impl/imatgeometryreplay_dx12.h"
#include "materialsystem/imaterialvar.h"
#include "tier1/utlhashtable.h"
#include <cfloat>
#include "../../materialsystem/stdshaders_dx12/cpp/dx12_effect_passes.h"

using namespace DX12EffectPasses;

ConVar r_motionvectors( "r_motionvectors", "1", FCVAR_ARCHIVE,
	"DX12 motion vectors: 0 off, 1 automatic for SDK/installed consumers, 2 force for unsupported custom map/VGUI readers" );

static CTextureReference s_MotionVectorTexture;
static CTextureReference s_TileRaw;
static CTextureReference s_TileDilated;
// Target setup owns the material references; the ordered blur producer owns the cached layout.
static IMaterialSystemDX12 *s_pTileSystem = nullptr;
static CMaterialReference s_TileReduceMaterial, s_TileDilateMaterial;
static unsigned int s_nReduceSizes, s_nDilateSizes, s_nSearchRadius;
static Extent s_TileVelocityExtent = {};
static MotionTileLayout s_TileLayout = {};
static bool s_bTilesReady = false;
static bool s_bDX12 = false;
static IShaderAPI *s_pShaderAPI = nullptr;
static int s_nMotionVectorFrame = -1;
static int s_nConsumerFrame = -1;
static bool s_bFrameHasConsumer = false;
static int s_nPreviousMainPassFrame = -1;
static double s_flPreviousMainPassTime = -1.0;
static float s_flCurrentMainPassDelta = 0.0f;

namespace
{
struct HistoryEntry
{
	uint32 offset, count;
	uint64 shader;
};

struct HistoryTable : CUtlHashtable<uint64, HistoryEntry>
{
	CUtlVector<float> rows;
	int entriesSeen = 0, floatsSeen = 0;

	void Reset()
	{
		RemoveAll();
		rows.RemoveAll();
	}

	void BeginWrite( const HistoryTable &previous )
	{
		Reset();
		const int entries = MAX( 4096, previous.entriesSeen );
		m_nMinSize = MAX( m_nMinSize, MAX( static_cast<int>( GetReserveCount() ), entries * 2 ) );
		if ( static_cast<int>( GetReserveCount() ) < m_nMinSize )
			DoRealloc( m_nMinSize );
		rows.EnsureCapacity( MAX( 131072, previous.floatsSeen ) );
		entriesSeen = floatsSeen = 0;
	}

	void Record( uint64 key, uint64 shader, const float *transforms, uint32 count )
	{
		++entriesSeen;
		floatsSeen += static_cast<int>( count );
		// Fit growth at the next pass boundary rather than allocating inside a draw.
		if ( ( Count() + 1 ) * 4 > m_nMinSize * 3 || static_cast<int>( count ) > rows.NumAllocated() - rows.Count() )
			return;
		const HistoryEntry entry{ static_cast<uint32>( rows.Count() ), count, shader };
		rows.AddMultipleToTail( static_cast<int>( count ), transforms );
		Insert( key, entry );
	}
};

struct CameraHistory
{
	VMatrix current, previous;
	int frame = -1;
	bool previousValid = false;
};

// Camera and pass state are client producer-owned; object history is used only
// by the ordered geometry callback on the recording owner.
CameraHistory s_Camera[2];
VMatrix s_MainView, s_MainProjection;
uint32 s_nHistoryGeneration;
float s_flQuietBound;
IMaterial *s_pObjectMaterial, *s_pReprojectMaterial;
IMaterialVar *s_pDepth, *s_pClipToPrevious, *s_pViewport, *s_pMultisampled;
uint64 s_nReprojectVarGeneration;
CTextureReference s_MultisampledMotion;
IMatRenderContextDX12GeometryReplay *s_pActivePass;
RenderPassStateDX12 s_SavedPass;
bool s_bResolvePass, s_bPublishPass;

HistoryTable s_Objects[2];
int s_nObjectFrame = -1, s_nChangedFrame = -1;
uint32 s_nObjectGeneration, s_nLastObject, s_nObjectOrdinal;

void RefreshReprojectMaterialVars()
{
	const uint64 generation = s_pTileSystem->GetMaterialVarGeneration();
	if ( s_pDepth && generation == s_nReprojectVarGeneration )
		return;

	// ReloadMaterials replaces the procedural material's variable banks, not its IMaterial identity.
	s_pDepth = s_pReprojectMaterial->FindVar( "$depth", nullptr );
	s_pClipToPrevious = s_pReprojectMaterial->FindVar( "$cliptoprevious", nullptr );
	s_pViewport = s_pReprojectMaterial->FindVar( "$viewport", nullptr );
	s_pMultisampled = s_pReprojectMaterial->FindVar( "$multisampled", nullptr );
	s_nReprojectVarGeneration = generation;
}

uint64 HashDraw( const uint64 *values, int count )
{
	uint64 hash = 1469598103934665603ull;
	for ( int i = 0; i < count; ++i )
		hash = ( hash ^ values[i] ) * 1099511628211ull;
	return hash;
}

bool EqualFinite( const float *a, const float *b, uint32 count )
{
	if ( memcmp( a, b, count * sizeof( float ) ) )
		return false;
	for ( uint32 i = 0; i < count; ++i )
		if ( !IsFinite( b[i] ) )
			return false;
	return true;
}

// Conservative UV length bound for the nearly identity reprojection, including float math and RGBA16F rounding.
float QuietReprojectionBound( const VMatrix &matrix )
{
	constexpr double ndc = 1.0 + 8.0 * FLT_EPSILON;
	double error[4];
	for ( int i = 0; i < 4; ++i )
	{
		double delta = 0, magnitude = 0;
		for ( int j = 0; j < 4; ++j )
		{
			const double v = matrix[i][j];
			delta += fabs( v - ( i == j ? 1.0 : 0.0 ) );
			magnitude += fabs( v );
		}
		error[i] = delta * ndc + 32.0 * FLT_EPSILON * ( magnitude + 1.0 );
	}
	if ( !( error[3] < 0.5 ) )
		return 0.0f;
	const double xy = ( error[0] + error[1] + 2.0 * ndc * error[3] ) / ( 1.0 - error[3] ) +
		16.0 * FLT_EPSILON * ndc;
	const double bound = 0.5 * xy * ( 1.0 + 8.0 * FLT_EPSILON ) * ( 1.0 + 1.0 / 1024.0 ) + 2.0 / 16777216.0;
	return static_cast<float>( bound * ( 1.0 + 16.0 * FLT_EPSILON ) );
}

void BeginObjectReplay( int frame, uint32 generation )
{
	HistoryTable &write = s_Objects[frame & 1];
	HistoryTable &read = s_Objects[( frame & 1 ) ^ 1];
	if ( s_nObjectFrame != frame || s_nObjectGeneration != generation )
	{
		if ( s_nObjectFrame != frame - 1 || s_nObjectGeneration != generation )
			read.Reset();
		write.BeginWrite( read );
		s_nObjectFrame = frame;
		s_nObjectGeneration = generation;
		s_nChangedFrame = -1;
	}
	s_nLastObject = s_nObjectOrdinal = 0;
}

bool ReplayObject( int frame, uint32 object, const GeometryReplayDrawDX12 &draw,
	const float *previousViewProjection, float *previousTransforms )
{
	Assert( s_nObjectFrame == frame );
	HistoryTable &write = s_Objects[frame & 1];
	const HistoryTable &read = s_Objects[( frame & 1 ) ^ 1];
	if ( s_nLastObject != object )
	{
		s_nLastObject = object;
		s_nObjectOrdinal = 0;
	}
	const uint32 count = draw.transformCount * 12;
	const float *previous = draw.transforms;
	if ( object )
	{
		const uint64 staticKey[] = { object, reinterpret_cast<uintptr_t>( draw.staticIndexBuffer ), draw.indexOffset,
			draw.firstIndex, draw.indexCount };
		const uint64 dynamicKey[] = { object, draw.vertexShader, draw.vertexCount, draw.indexCount, s_nObjectOrdinal };
		const uint64 key = draw.staticIndexBuffer ? HashDraw( staticKey, ARRAYSIZE( staticKey ) ) :
			HashDraw( dynamicKey, ARRAYSIZE( dynamicKey ) );
		if ( !draw.staticIndexBuffer )
			++s_nObjectOrdinal;
		const auto found = read.Find( key );
		if ( found != read.InvalidHandle() && read[found].shader == draw.vertexShader && read[found].count == count )
			previous = read.rows.Base() + read[found].offset;
		if ( write.Find( key ) == write.InvalidHandle() )
			write.Record( key, draw.vertexShader, draw.transforms, count );
	}
	const bool staticTransform = EqualFinite( previous, draw.transforms, count );
	if ( !staticTransform || !EqualFinite( previousViewProjection, draw.viewProjection, 16 ) )
		s_nChangedFrame = frame;
	if ( !staticTransform )
		memcpy( previousTransforms, previous, count * sizeof( float ) );
	return staticTransform;
}
}

class CMotionVectorsDX12GameSystem : public CAutoGameSystem
{
public:
	CMotionVectorsDX12GameSystem() : CAutoGameSystem( "CMotionVectorsDX12GameSystem" ) {}
	virtual void LevelInitPostEntity() { ResetHistory(); }
	virtual void LevelShutdownPostEntity() { ResetHistory(); }
private:
	static void ResetHistory()
	{
		s_nConsumerFrame = s_nMotionVectorFrame = s_nPreviousMainPassFrame = -1;
		s_bFrameHasConsumer = false;
		s_flPreviousMainPassTime = -1.0;
		s_flCurrentMainPassDelta = 0.0f;
		s_Camera[0].frame = s_Camera[1].frame = -1;
		++s_nHistoryGeneration;
	}
};
static CMotionVectorsDX12GameSystem s_MotionVectorsDX12GameSystem;

static void RecordMainPassBegin()
{
	const double flNow = Plat_FloatTime();
	const int nFrame = gpGlobals ? gpGlobals->framecount : -1;
	s_flCurrentMainPassDelta = ( nFrame >= 0 && s_nPreviousMainPassFrame == nFrame - 1 && s_flPreviousMainPassTime >= 0.0 ) ?
		float( flNow - s_flPreviousMainPassTime ) : 0.0f;
	s_nPreviousMainPassFrame = nFrame;
	s_flPreviousMainPassTime = flNow;
	s_nMotionVectorFrame = gpGlobals ? gpGlobals->framecount : -1;
}

bool MotionVectorsDX12_BeginPass( IMatRenderContext *context, const Rect_t &viewport, bool viewModel, bool draw )
{
	Assert( !s_pActivePass );
	auto *native = static_cast<IMatRenderContextDX12GeometryReplay *>(
		s_pTileSystem->QueryRenderContext( context, MATRENDERCONTEXT_GEOMETRY_REPLAY_DX12_VERSION ) );
	const auto &scene = native->GetSceneTargets();
	const int frame = gpGlobals->framecount;
	const bool firstMain = !viewModel && s_nMotionVectorFrame != frame;
	if ( !scene.depth || viewport.width <= 0 || viewport.height <= 0 || ( viewModel && s_nMotionVectorFrame != frame ) )
		return false;
	CameraHistory &camera = s_Camera[viewModel];
	if ( firstMain || viewModel )
	{
		VMatrix view, projection;
		context->GetMatrix( MATERIAL_VIEW, &view );
		context->GetMatrix( MATERIAL_PROJECTION, &projection );
		camera.previousValid = camera.frame == frame - 1;
		const VMatrix viewProjection = projection * view;
		camera.previous = camera.previousValid ? camera.current : viewProjection;
		camera.current = viewProjection;
		camera.frame = frame;
		if ( firstMain )
		{
			s_MainView = view;
			s_MainProjection = projection;
		}
	}
	if ( viewModel && !draw && r_motionvectors.GetInt() < 2 )
		return false;

	const bool multisampled = scene.sampleCount > 1;
	ITexture *target = multisampled ? static_cast<ITexture *>( s_MultisampledMotion ) : MotionVectorsDX12_RenderTarget();
	context->PushRenderTargetAndViewport( target, viewport.x, viewport.y, viewport.width, viewport.height );
	native->SetDepthAttachment( nullptr, DepthAccessDX12::ReadOnlyDepthStencil );
	if ( firstMain )
	{
		RecordMainPassBegin();
		context->ClearColor4ub( 0, 0, 0, 255 );
		context->ClearBuffers( true, false, false );
		VMatrix inverse;
		s_flQuietBound = 0.f;
		if ( MatrixInverseGeneral( camera.current, inverse ) )
		{
			const VMatrix clipToPrevious = camera.previous * inverse;
			if ( EqualFinite( camera.current.Base(), camera.previous.Base(), 16 ) )
				s_flQuietBound = QuietReprojectionBound( clipToPrevious );
			s_pDepth->SetTextureValue( scene.depth );
			s_pClipToPrevious->SetMatrixValue( clipToPrevious );
			s_pViewport->SetVecValue( 1.f / viewport.width, 1.f / viewport.height, float( viewport.x ), float( viewport.y ) );
			s_pMultisampled->SetIntValue( multisampled );
			SceneDX12_DrawFullscreen( context, s_pReprojectMaterial );
		}
	}
	s_SavedPass = native->GetPassState();
	auto pass = s_SavedPass;
	pass.pass = RenderPassDX12::Motion;
	native->SetPassState( pass );
	GeometryReplayDX12 replay = { s_pObjectMaterial, BeginObjectReplay, ReplayObject, frame, s_nHistoryGeneration, {} };
	memcpy( replay.previousViewProjection, camera.previous.Base(), sizeof( replay.previousViewProjection ) );
	native->SetGeometryReplay( replay );
	s_pActivePass = native;
	s_bResolvePass = multisampled;
	s_bPublishPass = firstMain;
	return true;
}

void MotionVectorsDX12_EndPass( IMatRenderContext *context )
{
	auto *native = s_pActivePass;
	native->SetGeometryReplay( {} );
	native->SetPassState( s_SavedPass );
	if ( s_bResolvePass )
		context->CopyRenderTargetToTextureEx( s_MotionVectorTexture, 0, nullptr, nullptr );
	native->SetDepthAttachment( nullptr );
	context->PopRenderTargetAndViewport();
	if ( s_bPublishPass )
	{
		FrameMotionDX12 motion{ s_MotionVectorTexture, s_Camera[0].previousValid, {}, {}, {} };
		memcpy( motion.view, s_MainView.Base(), sizeof( motion.view ) );
		memcpy( motion.projection, s_MainProjection.Base(), sizeof( motion.projection ) );
		memcpy( motion.previousViewProjection, s_Camera[0].previous.Base(), sizeof( motion.previousViewProjection ) );
		native->PublishFrameMotion( motion );
	}
	s_pActivePass = nullptr;
}

bool MotionVectorsDX12_MainCamera( VMatrix &view, VMatrix &projection )
{
	if ( s_Camera[0].frame != gpGlobals->framecount )
		return false;
	view = s_MainView;
	projection = s_MainProjection;
	return true;
}

void MotionVectorsDX12_CreateRenderTarget( IMaterialSystem *pMaterialSystem, IMaterialSystemHardwareConfig *pHardwareConfig )
{
	const char *shaderDLL = pHardwareConfig ? pHardwareConfig->GetShaderDLLName() : nullptr;
	s_bDX12 = shaderDLL && !V_stricmp( shaderDLL, "stdshader_dx12" );
	if ( !s_bDX12 )
		return;

	CreateInterfaceFn f = Sys_GetFactory( "shaderapidx12" );
	s_pShaderAPI = f ? static_cast< IShaderAPI * >( f( SHADERAPI_INTERFACE_VERSION, nullptr ) ) : nullptr;

	s_pTileSystem = static_cast<IMaterialSystemDX12 *>( pMaterialSystem->QueryInterface( MATERIALSYSTEM_DX12_INTERFACE_VERSION ) );
	if ( !s_pTileSystem )
		return;
	constexpr uint32 flags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_POINTSAMPLE;
	s_MotionVectorTexture.Init( s_pTileSystem->CreateRenderTarget( { "_rt_MotionVectors", 1, 1, RT_SIZE_FULL_FRAME_BUFFER,
		IMAGE_FORMAT_RGBA16161616F, MATERIAL_RT_DEPTH_SHARED, flags, 0, 0 } ) );
	s_MultisampledMotion.Init( s_pTileSystem->CreateRenderTarget( { "_rt_MotionVectorsMSAA", 1, 1, RT_SIZE_FULL_FRAME_BUFFER,
		IMAGE_FORMAT_RGBA16161616F, MATERIAL_RT_DEPTH_SHARED, flags, CREATERENDERTARGETFLAGS_TEMP,
		RenderTargetDescDX12::MatchSceneSamples } ) );
	s_pObjectMaterial = pMaterialSystem->CreateMaterial( "dx12/motion_object", new KeyValues( "MotionObjectDX12" ) );
	s_pReprojectMaterial = pMaterialSystem->CreateMaterial( "dx12/motion_reproject", new KeyValues( "MotionReprojectDX12" ) );
	if ( !s_MotionVectorTexture.IsValid() )
		return;
	s_TileVelocityExtent = { static_cast<uint32>( s_MotionVectorTexture->GetActualWidth() ),
	    static_cast<uint32>( s_MotionVectorTexture->GetActualHeight() ) };
	s_TileLayout = MakeMotionTileLayout( s_TileVelocityExtent );
	const uint32 textureFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_POINTSAMPLE;
	RenderTargetDescDX12 desc = { "_rt_MotionBlurTileRaw", static_cast<int>( s_TileLayout.reduce.x ),
	    static_cast<int>( s_TileLayout.reduce.y ), RT_SIZE_LITERAL, IMAGE_FORMAT_R32F, MATERIAL_RT_DEPTH_NONE,
	    textureFlags, 0, RenderTargetDescDX12::AllowUAV };
	s_TileRaw.Init( s_pTileSystem->CreateRenderTarget( desc ) );
	desc.name = "_rt_MotionBlurTiles";
	s_TileDilated.Init( s_pTileSystem->CreateRenderTarget( desc ) );
	if ( !s_TileRaw.IsValid() || !s_TileDilated.IsValid() )
		return;

	const auto createTileMaterial = [&]( CMaterialReference &material, const char *name, bool dilate,
		ITexture *source, ITexture *destination, unsigned int &sizes )
	{
		KeyValues *keys = new KeyValues( "DX12_MotionBlurTile" );
		keys->SetInt( "$dilate", dilate );
		keys->SetString( "$source", source->GetName() );
		keys->SetString( "$destination", destination->GetName() );
		IMaterial *created = pMaterialSystem->CreateMaterial( name, keys );
		material.Init( created );
		created->DecrementReferenceCount();
		if ( !created->IsErrorMaterial() )
			created->FindVarFast( "$sizes", &sizes );
	};
	createTileMaterial( s_TileReduceMaterial, "dx12/motion_blur_tile_reduce", false,
		s_MotionVectorTexture, s_TileRaw, s_nReduceSizes );
	createTileMaterial( s_TileDilateMaterial, "dx12/motion_blur_tile_dilate", true,
		s_TileRaw, s_TileDilated, s_nDilateSizes );
	s_bTilesReady = !s_TileReduceMaterial->IsErrorMaterial() && !s_TileDilateMaterial->IsErrorMaterial();
	if ( s_bTilesReady )
		s_TileDilateMaterial->FindVarFast( "$searchradius", &s_nSearchRadius );
}

void MotionVectorsDX12_ShutdownRenderTarget()
{
	s_TileReduceMaterial.Shutdown();
	s_TileDilateMaterial.Shutdown();
	s_MotionVectorTexture.Shutdown();
	s_MultisampledMotion.Shutdown();
	if ( s_pObjectMaterial )
		s_pObjectMaterial->DecrementReferenceCount();
	if ( s_pReprojectMaterial )
		s_pReprojectMaterial->DecrementReferenceCount();
	s_pObjectMaterial = s_pReprojectMaterial = nullptr;
	s_pDepth = s_pClipToPrevious = s_pViewport = s_pMultisampled = nullptr;
	s_Camera[0].frame = s_Camera[1].frame = -1;
	++s_nHistoryGeneration;
	s_TileRaw.Shutdown();
	s_TileDilated.Shutdown();
	s_pTileSystem = nullptr;
	s_TileVelocityExtent = {};
	s_bTilesReady = false;
	s_bDX12 = false;
	s_pShaderAPI = nullptr;
	s_nConsumerFrame = s_nPreviousMainPassFrame = -1;
	s_bFrameHasConsumer = false;
	s_nMotionVectorFrame = -1;
	s_flPreviousMainPassTime = -1.0;
	s_flCurrentMainPassDelta = 0.0f;
}


bool MotionVectorsDX12_BuildBlurTiles( IMatRenderContext *pRenderContext, float flMaxBlurLength, int nRegionWidth, int nRegionHeight, int &nTileCountX, int &nTileCountY )
{
	nTileCountX = nTileCountY = 0;
	if ( !s_bTilesReady || !pRenderContext || !s_MotionVectorTexture.IsValid() )
		return false;
	const int nVelW = MIN( nRegionWidth, s_MotionVectorTexture->GetActualWidth() );
	const int nVelH = MIN( nRegionHeight, s_MotionVectorTexture->GetActualHeight() );
	if ( nVelW <= 0 || nVelH <= 0 )
		return false;
	const Extent velocity = { static_cast<uint32>( nVelW ), static_cast<uint32>( nVelH ) };
	if ( !( velocity == s_TileVelocityExtent ) )
	{
		s_TileLayout = MakeMotionTileLayout( velocity );
		s_TileVelocityExtent = velocity;
	}
	const MotionTileLayout &layout = s_TileLayout;
	const int nTileX = static_cast<int>( layout.reduce.x );
	const int nTileY = static_cast<int>( layout.reduce.y );
	if ( nTileX > s_TileRaw->GetActualWidth() || nTileY > s_TileRaw->GetActualHeight() )
		return false;
	const float flSearch = MAX( 0.5f * flMaxBlurLength, 3.f / MIN( nVelW, nVelH ) );
	auto *context = s_pTileSystem->QueryRenderContext( pRenderContext, MATRENDERCONTEXT_DX12_INTERFACE_VERSION );
	Assert( context );
	if ( !context )
		return false;
	const float sizes[4] = { static_cast<float>( nVelW ), static_cast<float>( nVelH ),
		static_cast<float>( nTileX ), static_cast<float>( nTileY ) };
	pRenderContext->BeginPIXEvent( PIX_VALVE_ORANGE, "Motion blur tile reduce" );
	s_TileReduceMaterial->FindVarFast( "$sizes", &s_nReduceSizes )->SetVecValue( sizes, 4 );
	context->Dispatch( s_TileReduceMaterial, layout.reduce.x, layout.reduce.y, layout.reduce.z );
	pRenderContext->EndPIXEvent();
	pRenderContext->BeginPIXEvent( PIX_VALVE_ORANGE, "Motion blur tile dilate" );
	s_TileDilateMaterial->FindVarFast( "$sizes", &s_nDilateSizes )->SetVecValue( sizes, 4 );
	s_TileDilateMaterial->FindVarFast( "$searchradius", &s_nSearchRadius )->SetFloatValue( flSearch );
	context->Dispatch( s_TileDilateMaterial, layout.dilate.x, layout.dilate.y, layout.dilate.z );
	pRenderContext->EndPIXEvent();
	nTileCountX = nTileX;
	nTileCountY = nTileY;
	return true;
}



static bool HasCustomMotionVectorReader()
{
	// Inspectors are engine-owned and can bind their selected target only after the 3D pass.
	// Do not infer "unused" from last frame's backend texture-bind counts.
	static ConVarRef mat_texture_list( "mat_texture_list", true );
	static ConVarRef mat_drawTexture( "mat_drawTexture", true );
	static ConVarRef cl_drawmaterial( "cl_drawmaterial", true );
	if ( ( mat_texture_list.IsValid() && mat_texture_list.GetBool() ) ||
		( mat_drawTexture.IsValid() && mat_drawTexture.GetString()[0] ) ||
		( cl_drawmaterial.IsValid() && cl_drawmaterial.GetString()[0] ) )
		return true;

	// Overlay inputs/proxies can change at their late bind; any active overlay is conservative.
	if ( view && view->GetScreenOverlayMaterial() )
		return true;

	// Unclassified registered effects conservatively keep motion live when active.
	// SDK effects can declare no motion input independently of their enable state.
	for ( CScreenSpaceEffectRegistration *pReg = CScreenSpaceEffectRegistration::s_pHead; pReg; pReg = pReg->m_pNext )
	{
		if ( pReg->m_pEffect && pReg->m_pEffect->RequiresMotionVectors() && pReg->m_pEffect->IsEnabled() )
			return true;
	}
	return false;
}

void MotionVectorsDX12_BeginFrame( bool bVelocityBlurEligible )
{
	s_nConsumerFrame = gpGlobals ? gpGlobals->framecount : -1;
	// Capture eligibility before either provider dispatch consumes its latch. Enabled is never
	// used to choose a provider, and later blur/FrameValid queries retain this RenderView's latch.
	s_bFrameHasConsumer = s_bDX12 && r_motionvectors.GetBool() && s_MotionVectorTexture.IsValid() &&
		( r_motionvectors.GetInt() >= 2 || UpscalerDX12_RequiresMotionVectors() || FrameGenDX12_RequiresMotionVectors() ||
		  bVelocityBlurEligible || HasCustomMotionVectorReader() );
	if ( s_bFrameHasConsumer && !s_pReprojectMaterial->IsErrorMaterial() )
		RefreshReprojectMaterialVars();
	if ( !s_bFrameHasConsumer )
	{
		s_nMotionVectorFrame = -1;
		s_flCurrentMainPassDelta = 0.0f;
	}
}

bool MotionVectorsDX12_Enabled()
{
	// Automatic mode covers verified SDK/installed readers and conservative active debug paths.
	// Arbitrary custom map/VGUI/material retargeting has no observable input epoch: force mode
	// is required for those unsupported readers. Never expose a previous frame's consumer latch.
	return gpGlobals && s_nConsumerFrame == gpGlobals->framecount && s_bFrameHasConsumer &&
		s_bDX12 && r_motionvectors.GetBool() && s_MotionVectorTexture.IsValid() &&
		s_pObjectMaterial && !s_pObjectMaterial->IsErrorMaterial() && !s_pReprojectMaterial->IsErrorMaterial();
}

bool MotionVectorsDX12_FrameValid( float *pDeltaSeconds )
{
	const bool bValid = gpGlobals && s_nMotionVectorFrame == gpGlobals->framecount && MotionVectorsDX12_Enabled();
	if ( pDeltaSeconds )
		*pDeltaSeconds = bValid ? s_flCurrentMainPassDelta : 0.0f;
	return bValid;
}

MotionBlurStaticCandidateDX12 MotionVectorsDX12_BlurStaticCandidate()
{
	return { s_nMotionVectorFrame, s_flQuietBound };
}

bool MotionVectorsDX12_BlurIsStatic( MotionBlurStaticCandidateDX12 candidate, float flBlurScale,
	float flMaxBlurLength, int nRegionWidth, int nRegionHeight )
{
	if ( candidate.bound <= 0.f || !IsFinite( candidate.bound ) || r_motionvectors.GetInt() >= 2 || !s_bTilesReady ||
		!s_MotionVectorTexture.IsValid() || !IsFinite( flBlurScale ) || !IsFinite( flMaxBlurLength ) ||
		MotionVectorsDX12_FrameEpoch() < 0 || candidate.frame != s_nObjectFrame || candidate.frame == s_nChangedFrame )
		return false;
	const int nVelW = MIN( nRegionWidth, s_MotionVectorTexture->GetActualWidth() );
	const int nVelH = MIN( nRegionHeight, s_MotionVectorTexture->GetActualHeight() );
	if ( nVelW <= 0 || nVelH <= 0 || ( nVelW + 15 ) / 16 > 512 || ( nVelH + 15 ) / 16 > 512 )
		return false;
	const float flSearch = MAX( 0.5f * flMaxBlurLength, 3.f / MIN( nVelW, nVelH ) );
	// Wide dilation returns "always gather", not the actual maximum. Keep one tile of
	// slack at its eight-tile limit so CPU/GPU arithmetic at the boundary cannot certify it.
	if ( flSearch * nVelW > 16.f * 6.f || flSearch * nVelH > 16.f * 6.f )
		return false;
	const float flReachable = MIN( candidate.bound * fabsf( flBlurScale ), MAX( flMaxBlurLength, 0.f ) );
	const float flSkipLimit = 0.5f / MAX( nVelW, nVelH );
	return flReachable < flSkipLimit;
}

int MotionVectorsDX12_FrameEpoch()
{
	return s_bDX12 && s_pShaderAPI ? s_pShaderAPI->GetIntRenderingParameter( INT_RENDERPARM_DX12_FRAME_EPOCH ) : -1;
}

CON_COMMAND_F( r_motionvectors_report, "Report DX12 motion consumer/producer frame latches (diagnostic only)", FCVAR_CHEAT )
{
	float flDelta = 0.0f;
	const bool bValid = MotionVectorsDX12_FrameValid( &flDelta );
	Msg( "DX12 motion latch: mode %d frame %d consumerFrame %d consumer %d producedFrame %d enabled %d valid %d delta %.6f upscaler %d framegen %d custom %d static %d bound %.9f\n",
		r_motionvectors.GetInt(), gpGlobals ? gpGlobals->framecount : -1, s_nConsumerFrame, s_bFrameHasConsumer,
		s_nMotionVectorFrame, MotionVectorsDX12_Enabled(), bValid, flDelta, UpscalerDX12_RequiresMotionVectors(),
		FrameGenDX12_RequiresMotionVectors(), HasCustomMotionVectorReader(),
		bValid && MotionVectorsDX12_FrameEpoch() >= 0 && s_nChangedFrame != gpGlobals->framecount && s_flQuietBound > 0.f,
		s_flQuietBound );
}

ITexture *MotionVectorsDX12_RenderTarget()
{
	return s_MotionVectorTexture;
}

void MotionVectorsDX12_SetObject( IClientRenderable *renderable )
{
	IClientUnknown *unknown = renderable ? renderable->GetIClientUnknown() : nullptr;
	s_pActivePass->SetGeometryReplayObject( unknown ? static_cast<uint32>( unknown->GetRefEHandle().ToInt() ) : 0 );
}
