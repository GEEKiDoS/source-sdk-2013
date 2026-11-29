//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Extension interface of shaderapidx12.dll for the screen-space effects that run inside the main opaque
//          bracket (contact shadows, screen-space reflections) and the final raymarched volumetric lighting pass.
//
//          Obtained from the renderer's factory: Sys_GetFactory( "shaderapidx12" )( SHADERAPIDX12_SCREENSPACE_INTERFACE_VERSION, NULL ).
//          A renderer without it returns NULL; callers must treat that as "effects unavailable".
//
//          Every method is an ordered marker: it flushes buffered draws and is queued on the material call queue
//          (replayed directly when there is none), so it executes in draw-stream order on the recording owner.
//          Arguments are copied; no caller pointer is retained.
//
//          Bracket order inside one opaque main-view pass:
//            BeginView -> [BeginContactDepth -> replayed depth geometry -> EndContactDepth] -> G-buffer pass ->
//            motion vectors -> [BeginSkybox -> ordinary sky draw -> EndSkybox] -> GTAO compute -> DispatchSSR -> EndView
//          Once per main camera view, around all of its opaque brackets: BeginVolumetrics ... DrawVolumetrics.
//
//===========================================================================//
#ifndef ISHADERAPIDX12SCREENSPACE_H
#define ISHADERAPIDX12SCREENSPACE_H
#ifdef _WIN32
#pragma once
#endif

#include "tier1/interface.h"

// _012: DX12ScreenSpaceViewConstants 256 -> 272 bytes (contactLights), DX12ScreenSpaceViewDesc::contactLocalLights.
#define SHADERAPIDX12_SCREENSPACE_INTERFACE_VERSION "ShaderAPIDX12ScreenSpace_012"

// Byte-identical to HLSL cbuffer DX12ScreenSpaceView (b0 space6, native_src/screenspace_view.hlsli).
struct alignas( 16 ) DX12ScreenSpaceViewConstants	// 272 bytes
{
	float	worldToClip[16];		// row-major, clip = mul( worldToClip, float4( P, 1 ) ); backend-filled (native raster epilogue + jitter)
	float	clipToWorld[16];		// inverse of worldToClip; forward viewmodel contacts reuse this lane for their projection
	float	eyeLength[4];			// eye xyz; forward SSR ray length
	float	forwardThickness[4];	// camera forward xyz; forward SSR depth thickness
	float	viewport[4];			// scene-pixel x, y, width, height
	uint32	control[4];				// reserved; scene samples or forward AO size; forward flags; SSR capture
	float	depth[4];				// depth-clear value (backend), normal bias 0.25, first ray distance 0.5, edge fade 8 pixels
	float	contactParams[4];		// Bend surface thickness (relative depth), edge threshold, contrast; w backend: 1 when t0 holds this scope's sun mask
	float	contactDepth[4];		// depth projection and valid raw range for the current receiver layer
	uint32	contactLights[4];		// backend: 1 + lightId (RuntimeShadowLightGpu) of the local light whose mask is at t8 + i; 0 none
	uint32	contactControl[4];		// mask scope: 0 off, 1 world, 2 viewmodel; samples; trace pixels; debug
};

struct DX12SSRSettings				// 20 bytes
{
	uint32	quality;				// 0 low, 1 balanced, 2 high
	float	maxDistance;			// Source units
	float	thickness;				// Source units
	float	resolutionScale;		// trace scale per axis relative to the quality profile, [0.25, 1]
	uint32	forwardSteps;			// march steps of the forward reflections of translucents and viewmodels, [0, 32]; 0 off
};

struct DX12ScreenSpaceViewDesc
{
	DX12ScreenSpaceViewConstants constants;
	DX12SSRSettings ssr;
	float bounceScale;
	uint32 bounceDebug;
	uint32 contactLocalLights;		// local lights given Bend contact masks, [0, 4]; only with contactControl[0]
};

// Snapshot of the volumetric controls for one main camera view. 64 bytes; the first 64 bytes of HLSL cbuffer
// DX12Volumetric (b1 space6), which appends float4 outputScale.
struct alignas( 16 ) DX12VolumetricSettings
{
	float	medium[4];				// local/projected lights: density (scattering coefficient, 1/unit), strength, HG g, maxDistance
	float	sunMedium[4];			// sun: density, strength, HG g, maxDistance
	float	beamMedium[4];			// paired map spotlights: density, strength, 0, 0; shares medium.zw
	uint32	control[4];				// steps per light segment, sun enabled, master enabled, rotating noise frame (framecount & 63)
};

struct alignas( 16 ) DX12VolumetricConstants	// 80 bytes, HLSL cbuffer DX12Volumetric (b1 space6)
{
	DX12VolumetricSettings settings;
	float	outputScale[4];			// native LINEAR_LIGHT_SCALE (m_ToneScale.x), 0, 0, 0
};

static_assert( sizeof( DX12ScreenSpaceViewConstants ) == 272, "DX12ScreenSpaceViewConstants must match HLSL DX12ScreenSpaceView" );
static_assert( sizeof( DX12SSRSettings ) == 20, "DX12SSRSettings layout" );
static_assert( sizeof( DX12VolumetricSettings ) == 64, "DX12VolumetricSettings layout" );
static_assert( sizeof( DX12VolumetricConstants ) == 80, "DX12VolumetricConstants must match HLSL DX12Volumetric" );

// One entry of a prop replay list (IShaderAPIDX12ScreenSpace::PrepassPropReplay).
struct DX12PropReplaySlot
{
	uint32 slot;
	float pixelsPerUnit;
};

abstract_class IShaderAPIDX12ScreenSpace
{
public:
	// Starts an opaque bracket of an eligible mono main view. Client supplies eye/forward, viewport, contact and
	// SSR settings; the backend fills the matrices, sample count and depth clear. An invalid camera disables the bracket.
	virtual void BeginView( const DX12ScreenSpaceViewDesc &view ) = 0;
	// Copy the current scene depth; if there was no opaque prepass, replay normal geometry into the private copy.
	virtual void BeginContactDepth( bool hasViewModelDepth ) = 0;
	virtual void EndContactDepth() = 0;
	// After the G-buffer pass and motion vectors: trace and add the signed SSR correction to the scene.
	virtual void DispatchSSR() = 0;
	// Ends the bracket: contacts off; captures the current main camera/lighting when a volume scope is active.
	virtual void EndView() = 0;
	// Once per main camera view, before its first opaque bracket.
	virtual void BeginVolumetrics( const DX12VolumetricSettings &settings ) = 0;
	// After the last bracket of that view: adds in-scattering over the completed scene depth, then ends the scope.
	virtual void DrawVolumetrics() = 0;
	virtual void DrawBounce() = 0;
	virtual void DrawViewModelBounce() = 0;
	// Replays the ordinary main-view opaque draws into scene depth, retaining their VS/LOD/alpha coverage.
	// Only opaque depth writers are admitted; the backend masks color and removes the PS only when coverage is fixed.
	virtual void BeginDepthPrepass() = 0;
	virtual void EndDepthPrepass() = 0;
	// Renders ordinary sky only through untouched main-view depth pixels, using reserved stencil bit 0x40.
	// End restores their far depth and removes the mask; main scene depth and stencil bit 0x80 stay intact.
	virtual void BeginSkybox() = 0;
	virtual void EndSkybox() = 0;
	// After the viewmodel projection and depth range are set, reuse its opaque prepass or replay it in private.
	// EndContactDepth makes the result readable; EndViewModelContacts closes the receiver scope.
	virtual void BeginViewModelContacts( bool reuseMainDepth ) = 0;
	virtual void EndViewModelContacts() = 0;
	// Replay of static-prop draws (experimental, r_dx12_prop_prepass_replay / r_dx12_prop_color_replay). A slot is one
	// prop at one LOD in one pass: ( ( ordinal * 8 + LOD ) << 1 ) | pass, pass 0 the opaque depth prepass, 1 the main
	// view's colour pass. The client brackets a prop's ordinary engine draw in that pass with
	// PrepassPropCapture( slot, epoch, true / false ); in later frames it passes ready slots to PrepassPropReplay
	// instead of submitting those props through the engine. Replay draws whatever capture the slot holds: with queued
	// rendering the client chose it from a status a frame old, and a capture made since under another epoch is still
	// that prop. pixelsPerUnit (the pixels one world unit covers at the prop) lets replay pick a generated level of
	// detail (r_dx12_prop_autolod); 0 draws the prop in full, which the client asks for unless it replays BOTH passes
	// of the prop this frame: the depth prepass and the colour pass must draw the same triangles.
	// verify compares the bracketed engine draw with the slot's existing capture and counts differences.
	// PrepassPropStatus returns kPrepassPropSlots words for the process lifetime, written by the recording thread:
	// epoch + 1 when a capture of that epoch is ready, that value | 0x80000000 when the prop cannot be replayed, else 0.
	// PrepassPropFlush drops every capture (level shutdown: captures name materials and meshes).
	enum { kPrepassPropSlots = 32768 * 16 };
	virtual void PrepassPropCapture( uint32 slot, uint32 epoch, bool begin, bool verify ) = 0;
	virtual void PrepassPropReplay( const DX12PropReplaySlot *slots, uint32 count ) = 0;
	virtual const volatile uint32 *PrepassPropStatus() = 0;
	virtual void PrepassPropFlush() = 0;
};

#endif // ISHADERAPIDX12SCREENSPACE_H
