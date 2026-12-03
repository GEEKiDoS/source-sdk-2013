//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: 
//
//=====================================================================================//

#include "cbase.h"
#include "ifpspanel.h"
#ifdef _WIN32
#include "winlite.h"
#endif
#include <math.h>
#include <vgui_controls/Panel.h>
#include "view.h"
#include <vgui/IVGui.h>
#include "VGuiMatSurface/IMatSystemSurface.h"
#include <vgui_controls/Controls.h>
#include <vgui/ISurface.h>
#include <vgui/IScheme.h>
#include <vgui/IPanel.h>
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "filesystem.h"
#include "../common/xbox/xboxstubs.h"
#include "steam/steam_api.h"
#include "tier0/cpumonitoring.h"
#include "util_shared.h"
#include "framegen_dx12.h"
#include "upscaler_dx12.h"
#include "shadowmaps_dx12.h"
#include "shaderapi/ishaderapidx12.h"

#include "tier0/memdbgon.h"

static ConVar cl_showfps( "cl_showfps", "0",
#if defined( L4D2 )
	0x00080008
#else
	FCVAR_ARCHIVE | FCVAR_ALLOWED_IN_COMPETITIVE
#endif
,
	"Draw fps meter at top-right of screen (1 = map & fps, 2 = frame/CPU/GPU stats & graphs, 3 = level 2 + GPU pass breakdown)"
);
static ConVar cl_showpos( "cl_showpos", "0", 
#if defined( L4D2 )
	0x00080008
#else
	0
#endif
, "Draw current position at top of screen" );
static ConVar cl_showbattery( "cl_showbattery", "0", 0, "Draw current battery level at top of screen when on battery power" );

extern bool g_bDisplayParticlePerformance;
int GetParticlePerformance();
// Main-thread client CPU frame timing (FRAME_START / FRAME_RENDER_START through FRAME_RENDER_END,
// excluding Present/GPU fence waits and fps_max sleep).
static bool s_bCpuFrameOpen = false;
static double s_flCpuFrameStart = 0.0;
static float s_flLastCpuFrameMs = 0.0f;
static bool s_bHaveCpuFrameMs = false;

void FPSPanel_OnFrameStage( int nStage )
{
	if ( nStage == FRAME_START || nStage == FRAME_RENDER_START )
	{
		if ( !s_bCpuFrameOpen )
		{
			s_flCpuFrameStart = Plat_FloatTime();
			s_bCpuFrameOpen = true;
		}
	}
	else if ( nStage == FRAME_RENDER_END )
	{
		if ( s_bCpuFrameOpen )
		{
			const double flElapsedMs = ( Plat_FloatTime() - s_flCpuFrameStart ) * 1000.0;
			if ( flElapsedMs >= 0.0 && flElapsedMs < 1000.0 )
			{
				s_flLastCpuFrameMs = static_cast<float>( flElapsedMs );
				s_bHaveCpuFrameMs = true;
			}
			s_bCpuFrameOpen = false;
		}
	}
}

static IShaderAPIDX12 *GetShaderAPIDX12ForFPS()
{
	static bool s_bResolved = false;
	static IShaderAPIDX12 *s_pShaderAPIDX12 = nullptr;
	if ( !s_bResolved )
	{
		s_bResolved = true;
		CreateInterfaceFn factory = Sys_GetFactory( "shaderapidx12" );
		s_pShaderAPIDX12 = factory ? static_cast<IShaderAPIDX12 *>( factory( SHADERAPIDX12_INTERFACE_VERSION, nullptr ) ) : nullptr;
	}
	return s_pShaderAPIDX12;
}

static Color FpsMsColor( float flMs )
{
	if ( flMs < 15.0f )
		return Color( 48, 225, 96, 255 );
	if ( flMs < 22.0f )
		return Color( 255, 224, 48, 255 );
	return Color( 245, 58, 52, 255 );
}

static Color FpsPctColor( float flPct )
{
	if ( flPct < 70.0f )
		return Color( 48, 225, 96, 255 );
	if ( flPct < 90.0f )
		return Color( 255, 224, 48, 255 );
	return Color( 245, 58, 52, 255 );
}

static const char *FpsUpscalerName( int nStatus )
{
	if ( nStatus <= 0 )
		return "native";
	switch ( ( nStatus >> 8 ) & 0xff )
	{
	case 1:
	case 6:
		return "DLSS";
	case 2:
		return "FSR";
	case 3:
		return "XeSS";
	case 4: // SMAA T2x maps to native
		return "native";
	case 5:
		return "TAAU";
	default:
		return "native";
	}
}

static void FormatScalePercent( float flScale, char *pszOut, int nOutSize )
{
	const float flPct = clamp( flScale * 100.0f, 1.0f, 100.0f );
	const float flRounded = floorf( flPct + 0.5f );
	if ( flPct >= 99.95f )
	{
		V_strncpy( pszOut, "100%", nOutSize );
	}
	else if ( fabsf( flPct - flRounded ) < 0.05f )
	{
		V_snprintf( pszOut, nOutSize, "%d%%", static_cast<int>( flRounded ) );
	}
	else
	{
		V_snprintf( pszOut, nOutSize, "%.1f%%", flPct );
	}
}
static void DrawTextWithShadow( vgui::HFont hFont, int nX, int nY, const Color &clr, const char *pszText, int nShadowOffset )
{
	wchar_t wszBuf[256];
	int nLen = 0;
	for ( ; pszText[nLen] && nLen < ARRAYSIZE( wszBuf ) - 1; ++nLen )
		wszBuf[nLen] = static_cast<unsigned char>( pszText[nLen] );
	wszBuf[nLen] = 0;

	vgui::surface()->DrawSetTextFont( hFont );
	if ( nShadowOffset > 0 )
	{
		vgui::surface()->DrawSetTextColor( 0, 0, 0, 150 );
		vgui::surface()->DrawSetTextPos( nX + nShadowOffset, nY + nShadowOffset );
		vgui::surface()->DrawPrintText( wszBuf, nLen );
	}
	vgui::surface()->DrawSetTextColor( clr.r(), clr.g(), clr.b(), clr.a() );
	vgui::surface()->DrawSetTextPos( nX, nY );
	vgui::surface()->DrawPrintText( wszBuf, nLen );
}

static int MeasureTextWidth( vgui::HFont hFont, const char *pszText )
{
	wchar_t wszBuf[256];
	int nLen = 0;
	for ( ; pszText[nLen] && nLen < ARRAYSIZE( wszBuf ) - 1; ++nLen )
		wszBuf[nLen] = static_cast<unsigned char>( pszText[nLen] );
	wszBuf[nLen] = 0;

	int nWidth = 0, nTall = 0;
	vgui::surface()->GetTextSize( hFont, wszBuf, nWidth, nTall );
	return nWidth;
}

static void DrawRightAlignedText( vgui::HFont hFont, int nRight, int nY, const Color &clr, const char *pszText, int nShadowOffset )
{
	const int nWidth = MeasureTextWidth( hFont, pszText );
	const int nX = MAX( 2, nRight - nWidth );
	DrawTextWithShadow( hFont, nX, nY, clr, pszText, nShadowOffset );
}

// Draws "(" + pszInner + ")" right-aligned without the left bearing of pszInner's first glyph, so tabular digits such
// as Tahoma's '1' sit against the parenthesis.
static void DrawRightAlignedParenthesized( vgui::HFont hFont, int nRight, int nY, const Color &clr, const char *pszPrefix, const char *pszInner, int nShadowOffset )
{
	char szTail[128];
	V_snprintf( szTail, sizeof( szTail ), "%s)", pszInner );
	char szHead[96];
	V_snprintf( szHead, sizeof( szHead ), "%s(", pszPrefix );
	int nBearing = 0, nGlyph = 0, nAfter = 0;
	vgui::surface()->GetCharABCwide( hFont, static_cast<unsigned char>( szTail[0] ), nBearing, nGlyph, nAfter );
	const int nTailX = nRight - MeasureTextWidth( hFont, szTail );
	const int nHeadX = MAX( 2, nTailX + MAX( 0, nBearing ) - MeasureTextWidth( hFont, szHead ) );
	DrawTextWithShadow( hFont, nHeadX, nY, clr, szHead, nShadowOffset );
	DrawTextWithShadow( hFont, nTailX, nY, clr, szTail, nShadowOffset );
}

static const char *FormatBreakdownScopeName( const char *pszRaw )
{
	if ( !pszRaw )
		return "";
	if ( V_strcmp( pszRaw, "DoImageSpaceMotionBlur" ) == 0 )
		return "Motion blur";
	if ( V_strcmp( pszRaw, "DoEnginePostProcessing" ) == 0 )
		return "Engine post";
	if ( V_strcmp( pszRaw, "DrawViewModels" ) == 0 )
		return "View models";
	return pszRaw;
}

//-----------------------------------------------------------------------------
// Purpose: Framerate indicator panel
//-----------------------------------------------------------------------------
class CFPSPanel : public vgui::Panel
{
	DECLARE_CLASS_SIMPLE( CFPSPanel, vgui::Panel );

public:
	CFPSPanel( vgui::VPANEL parent );
	virtual			~CFPSPanel( void );

	virtual void	ApplySchemeSettings( vgui::IScheme *pScheme );
	virtual void	Paint();
	virtual void	OnTick( void );

	virtual bool	ShouldDraw( void );

protected:
	MESSAGE_FUNC_INT_INT( OnScreenSizeChanged, "OnScreenSizeChanged", oldwide, oldtall );

private:
	static constexpr int kWindowCapacity = 512;
	static constexpr int kGraphCapacity = 96;
	static constexpr double kWindowSeconds = 1.0;
	static constexpr double kGraphInterval = 0.05;
	static constexpr double kCpuPollInterval = 0.1;

	struct FrameSample_t
	{
		double time;
		float frameMs;
		float cpuMs;
		float gpuMs;
		bool hasGpu;
	};

	struct GraphSample_t
	{
		float fps;
		float frameMs;
		float cpuPct;
		float gpuPct;
		bool hasGpu;
	};

	struct MetricStats_t
	{
		float avg;
		float minVal;
		float maxVal;
		float last;
		bool valid;
	};

	void ComputeSize( void );
	void UpdateFonts( int nScreenTall );
	void UpdateGpuTimingState();
	void InitAverages();
	int ScalePx( int nVal );
	float SampleSystemCpuPercent( double flNow );
	void RecordFrameSample( double flNow, float flFrameMs, float flCpuMs, bool bHasGpu, float flGpuMs );
	void ComputeWindowStats( double flNow, MetricStats_t &frmStats, MetricStats_t &cpuStats, MetricStats_t &gpuStats ) const;
	void DrawHistoryGraph( int nLabelRight, int nGraphLeft, int nGraphRight, int nY, int nGraphH,
		const char *pszLabel, int nMetricKind, float flMaxScale ) const;

	vgui::HFont		m_hFont;
	vgui::HFont		m_hFpsFont;
	vgui::HFont		m_hFrameMsFont;
	vgui::HFont		m_hMapFont;
	vgui::HFont		m_hTableFont;
	vgui::HFont		m_hInfoFont;
	vgui::HFont		m_hSmallFont;
	int				m_nFontScreenTall;
	double			m_flLastPaintTime;
	double			m_flLastGraphSampleTime;
	double			m_flLastCpuPollTime;
	uint64			m_nPrevCpuIdle;
	uint64			m_nPrevCpuKernel;
	uint64			m_nPrevCpuUser;
	bool			m_bHaveCpuPoll;
	float			m_flLastCpuPct;

	FrameSample_t	m_Window[kWindowCapacity];
	int				m_nWindowHead;
	int				m_nWindowCount;

	GraphSample_t	m_Graph[kGraphCapacity];
	int				m_nGraphHead;
	int				m_nGraphCount;

	unsigned int	m_nLastGpuSeq;
	float			m_flLastGpuMs;
	bool			m_bHaveGpuTiming;

	bool			m_bLastDraw;
	bool			m_bGpuTimingRequested;
	int				m_BatteryPercent;
	float			m_lastBatteryPercent;
};

//-----------------------------------------------------------------------------
// Purpose:
//-----------------------------------------------------------------------------
CFPSPanel::CFPSPanel( vgui::VPANEL parent ) : BaseClass( NULL, "CFPSPanel" )
{
	SetParent( parent );
	SetVisible( false );
	SetCursor( null );
	SetMouseInputEnabled( false );
	SetKeyBoardInputEnabled( false );

	SetFgColor( Color( 255, 255, 255, 255 ) );
	SetPaintBackgroundEnabled( false );
	SetPaintBorderEnabled( false );

	m_hFont = 0;
	m_hFpsFont = vgui::INVALID_FONT;
	m_hFrameMsFont = vgui::INVALID_FONT;
	m_hMapFont = vgui::INVALID_FONT;
	m_hTableFont = vgui::INVALID_FONT;
	m_hInfoFont = vgui::INVALID_FONT;
	m_hSmallFont = vgui::INVALID_FONT;
	m_nFontScreenTall = 0;
	m_BatteryPercent = -1;
	m_lastBatteryPercent = -1.0f;
	m_bGpuTimingRequested = false;
	m_bLastDraw = false;
	InitAverages();

	ComputeSize();

	vgui::ivgui()->AddTickSignal( GetVPanel(), 250 );
}

//-----------------------------------------------------------------------------
// Purpose:
//-----------------------------------------------------------------------------
CFPSPanel::~CFPSPanel( void )
{
}

void CFPSPanel::InitAverages()
{
	m_flLastPaintTime = -1.0;
	m_flLastGraphSampleTime = -1.0;
	m_flLastCpuPollTime = -1.0;
	m_nPrevCpuIdle = 0;
	m_nPrevCpuKernel = 0;
	m_nPrevCpuUser = 0;
	m_bHaveCpuPoll = false;
	m_flLastCpuPct = 0.0f;
	m_nWindowHead = 0;
	m_nWindowCount = 0;
	m_nGraphHead = 0;
	m_nGraphCount = 0;
	m_nLastGpuSeq = 0;
	m_flLastGpuMs = 0.0f;
	m_bHaveGpuTiming = false;
}

int CFPSPanel::ScalePx( int nVal )
{
	int wide = 0, tall = 0;
	vgui::ipanel()->GetSize( GetVParent(), wide, tall );
	const float flScale = tall > 0 ? ( static_cast<float>( tall ) / 720.0f ) : 1.0f;
	return MAX( 1, static_cast<int>( nVal * flScale + 0.5f ) );
}

void CFPSPanel::UpdateGpuTimingState()
{
	const bool bEnable = cl_showfps.GetInt() >= 2;
	if ( bEnable == m_bGpuTimingRequested )
		return;
	if ( IShaderAPIDX12 *pShaderAPIDX12 = GetShaderAPIDX12ForFPS() )
	{
		pShaderAPIDX12->SetGpuTimingEnabled( bEnable );
		m_bGpuTimingRequested = bEnable;
	}
	else if ( !bEnable )
	{
		m_bGpuTimingRequested = false;
	}
}

//-----------------------------------------------------------------------------
// Purpose: Updates panel to handle the new screen size
//-----------------------------------------------------------------------------
void CFPSPanel::OnScreenSizeChanged( int iOldWide, int iOldTall )
{
	BaseClass::OnScreenSizeChanged( iOldWide, iOldTall );
	ComputeSize();
}

//-----------------------------------------------------------------------------
// Purpose: Computes panel's desired size and position
//-----------------------------------------------------------------------------
void CFPSPanel::ComputeSize( void )
{
	int wide = 0, tall = 0;
	vgui::ipanel()->GetSize( GetVParent(), wide, tall );

	if ( tall > 0 && tall != m_nFontScreenTall )
	{
		UpdateFonts( tall );
	}

	const int panelWide = MIN( wide, ScalePx( 380 ) );
	int x = wide - panelWide;
	int y = 0;
	if ( IsX360() )
	{
		x -= static_cast<int>( XBOX_MINBORDERSAFE * wide );
		y += static_cast<int>( XBOX_MINBORDERSAFE * tall );
	}
	SetPos( x, y );
	SetSize( panelWide, MAX( 64, tall - y ) );
}

static void SetCleanRegularFont( vgui::HFont &hFont, int nTall, vgui::HFont hFallback )
{
	if ( hFont == vgui::INVALID_FONT )
	{
		hFont = vgui::surface()->CreateFont();
	}
	if ( hFont == vgui::INVALID_FONT )
	{
		hFont = hFallback;
		return;
	}
	const int nFlags = vgui::ISurface::FONTFLAG_ANTIALIAS | vgui::ISurface::FONTFLAG_CUSTOM;
	if ( vgui::surface()->SetFontGlyphSet( hFont, "Tahoma", nTall, 400, 0, 0, nFlags ) )
		return;
	if ( vgui::surface()->SetFontGlyphSet( hFont, "Segoe UI", nTall, 400, 0, 0, nFlags ) )
		return;
	if ( vgui::surface()->SetFontGlyphSet( hFont, "Verdana", nTall, 400, 0, 0, nFlags ) )
		return;
	if ( !vgui::surface()->SetFontGlyphSet( hFont, "Arial", nTall, 400, 0, 0, nFlags ) )
	{
		hFont = hFallback;
	}
}

void CFPSPanel::UpdateFonts( int nScreenTall )
{
	if ( nScreenTall <= 0 )
		return;
	m_nFontScreenTall = nScreenTall;

	const float flScale = static_cast<float>( nScreenTall ) / 720.0f;
	const int nFpsTall = MAX( 18, static_cast<int>( 26.0f * flScale + 0.5f ) );
	const int nFrameMsTall = MAX( 12, static_cast<int>( 16.0f * flScale + 0.5f ) );
	const int nMapTall = MAX( 12, static_cast<int>( 12.0f * flScale + 0.5f ) );
	const int nTableTall = MAX( 11, static_cast<int>( 11.0f * flScale + 0.5f ) );
	const int nInfoTall = MAX( 11, static_cast<int>( 11.0f * flScale + 0.5f ) );
	const int nSmallTall = MAX( 10, static_cast<int>( 10.0f * flScale + 0.5f ) );

	SetCleanRegularFont( m_hFpsFont, nFpsTall, m_hFont );
	SetCleanRegularFont( m_hFrameMsFont, nFrameMsTall, m_hFont );
	SetCleanRegularFont( m_hMapFont, nMapTall, m_hFont );
	SetCleanRegularFont( m_hTableFont, nTableTall, m_hFont );
	SetCleanRegularFont( m_hInfoFont, nInfoTall, m_hFont );
	SetCleanRegularFont( m_hSmallFont, nSmallTall, m_hFont );
}

void CFPSPanel::ApplySchemeSettings( vgui::IScheme *pScheme )
{
	BaseClass::ApplySchemeSettings( pScheme );

	m_hFont = pScheme->GetFont( "DefaultFixedOutline" );
	Assert( m_hFont );

	m_nFontScreenTall = 0;
	ComputeSize();
}

//-----------------------------------------------------------------------------
// Purpose:
//-----------------------------------------------------------------------------
void CFPSPanel::OnTick( void )
{
	UpdateGpuTimingState();
	ComputeSize();
	bool bVisible = ShouldDraw();
	if ( IsVisible() != bVisible )
	{
		SetVisible( bVisible );
	}
}

//-----------------------------------------------------------------------------
// Purpose:
// Output : Returns true on success, false on failure.
//-----------------------------------------------------------------------------
bool CFPSPanel::ShouldDraw( void )
{
	UpdateGpuTimingState();
	if ( g_bDisplayParticlePerformance )
		return true;
	if ( ( !cl_showfps.GetInt() || ( gpGlobals->absoluteframetime <= 0 ) ) &&
		( !cl_showpos.GetInt() ) )
	{
		m_bLastDraw = false;
		return false;
	}

	if ( !m_bLastDraw )
	{
		m_bLastDraw = true;
		InitAverages();
	}
	return true;
}

float CFPSPanel::SampleSystemCpuPercent( double flNow )
{
#ifdef _WIN32
	if ( m_bHaveCpuPoll && ( flNow - m_flLastCpuPollTime ) < kCpuPollInterval )
		return m_flLastCpuPct;

	FILETIME ftIdle, ftKernel, ftUser;
	if ( GetSystemTimes( &ftIdle, &ftKernel, &ftUser ) )
	{
		const uint64 nIdle = ( static_cast<uint64>( ftIdle.dwHighDateTime ) << 32 ) | ftIdle.dwLowDateTime;
		const uint64 nKernel = ( static_cast<uint64>( ftKernel.dwHighDateTime ) << 32 ) | ftKernel.dwLowDateTime;
		const uint64 nUser = ( static_cast<uint64>( ftUser.dwHighDateTime ) << 32 ) | ftUser.dwLowDateTime;
		if ( m_bHaveCpuPoll )
		{
			const uint64 nDeltaIdle = nIdle - m_nPrevCpuIdle;
			const uint64 nDeltaTotal = ( nKernel - m_nPrevCpuKernel ) + ( nUser - m_nPrevCpuUser );
			if ( nDeltaTotal > 0 )
			{
				const uint64 nBusy = nDeltaTotal > nDeltaIdle ? ( nDeltaTotal - nDeltaIdle ) : 0;
				m_flLastCpuPct = clamp( static_cast<float>( ( static_cast<double>( nBusy ) * 100.0 ) / static_cast<double>( nDeltaTotal ) ), 0.0f, 100.0f );
			}
		}
		m_nPrevCpuIdle = nIdle;
		m_nPrevCpuKernel = nKernel;
		m_nPrevCpuUser = nUser;
		m_bHaveCpuPoll = true;
		m_flLastCpuPollTime = flNow;
	}
#endif
	return m_flLastCpuPct;
}

void CFPSPanel::RecordFrameSample( double flNow, float flFrameMs, float flCpuMs, bool bHasGpu, float flGpuMs )
{
	FrameSample_t &slot = m_Window[m_nWindowHead];
	slot.time = flNow;
	slot.frameMs = flFrameMs;
	slot.cpuMs = flCpuMs;
	slot.gpuMs = flGpuMs;
	slot.hasGpu = bHasGpu;
	m_nWindowHead = ( m_nWindowHead + 1 ) % kWindowCapacity;
	if ( m_nWindowCount < kWindowCapacity )
		++m_nWindowCount;

	const float flCpuPct = SampleSystemCpuPercent( flNow );
	if ( m_nGraphCount == 0 || ( flNow - m_flLastGraphSampleTime ) >= kGraphInterval )
	{
		GraphSample_t &g = m_Graph[m_nGraphHead];
		g.frameMs = flFrameMs;
		g.fps = flFrameMs > 0.01f ? ( 1000.0f / flFrameMs ) : 0.0f;
		g.cpuPct = flCpuPct;
		g.hasGpu = bHasGpu;
		g.gpuPct = ( bHasGpu && flFrameMs > 0.01f ) ? clamp( ( flGpuMs / flFrameMs ) * 100.0f, 0.0f, 100.0f ) : 0.0f;
		m_nGraphHead = ( m_nGraphHead + 1 ) % kGraphCapacity;
		if ( m_nGraphCount < kGraphCapacity )
			++m_nGraphCount;
		m_flLastGraphSampleTime = flNow;
	}
}

void CFPSPanel::ComputeWindowStats( double flNow, MetricStats_t &frmStats, MetricStats_t &cpuStats, MetricStats_t &gpuStats ) const
{
	frmStats = { 0.0f, 0.0f, 0.0f, 0.0f, false };
	cpuStats = { 0.0f, 0.0f, 0.0f, 0.0f, false };
	gpuStats = { 0.0f, 0.0f, 0.0f, 0.0f, false };

	double flFrmSum = 0.0;
	double flCpuSum = 0.0;
	double flGpuSum = 0.0;
	int nFrmCount = 0;
	int nGpuCount = 0;

	for ( int n = 0; n < m_nWindowCount; ++n )
	{
		const int nIdx = ( m_nWindowHead - 1 - n + kWindowCapacity ) % kWindowCapacity;
		const FrameSample_t &s = m_Window[nIdx];
		if ( n > 0 && ( flNow - s.time ) > kWindowSeconds )
			break;

		if ( nFrmCount == 0 )
		{
			frmStats.minVal = frmStats.maxVal = frmStats.last = s.frameMs;
			cpuStats.minVal = cpuStats.maxVal = cpuStats.last = s.cpuMs;
			frmStats.valid = true;
			cpuStats.valid = true;
		}
		else
		{
			if ( s.frameMs < frmStats.minVal ) frmStats.minVal = s.frameMs;
			if ( s.frameMs > frmStats.maxVal ) frmStats.maxVal = s.frameMs;
			if ( s.cpuMs < cpuStats.minVal ) cpuStats.minVal = s.cpuMs;
			if ( s.cpuMs > cpuStats.maxVal ) cpuStats.maxVal = s.cpuMs;
		}
		flFrmSum += s.frameMs;
		flCpuSum += s.cpuMs;
		++nFrmCount;

		if ( s.hasGpu )
		{
			if ( nGpuCount == 0 )
			{
				gpuStats.minVal = gpuStats.maxVal = gpuStats.last = s.gpuMs;
				gpuStats.valid = true;
			}
			else
			{
				if ( s.gpuMs < gpuStats.minVal ) gpuStats.minVal = s.gpuMs;
				if ( s.gpuMs > gpuStats.maxVal ) gpuStats.maxVal = s.gpuMs;
			}
			flGpuSum += s.gpuMs;
			++nGpuCount;
		}
	}

	if ( nFrmCount > 0 )
	{
		frmStats.avg = static_cast<float>( flFrmSum / nFrmCount );
		cpuStats.avg = static_cast<float>( flCpuSum / nFrmCount );
	}
	if ( nGpuCount > 0 )
	{
		gpuStats.avg = static_cast<float>( flGpuSum / nGpuCount );
	}
}

void CFPSPanel::DrawHistoryGraph( int nLabelRight, int nGraphLeft, int nGraphRight, int nY, int nGraphH,
	const char *pszLabel, int nMetricKind, float flMaxScale ) const
{
	const int nLabelTall = vgui::surface()->GetFontTall( m_hTableFont );
	const int nLabelY = nY + ( nGraphH - nLabelTall ) / 2;
	DrawRightAlignedText( m_hTableFont, nLabelRight, nLabelY, Color( 255, 255, 255, 255 ), pszLabel, 1 );

	const int nBottom = nY + nGraphH;
	// Crisp 1px white L-axis with subtle 1px shadow, no background panel.
	vgui::surface()->DrawSetColor( Color( 0, 0, 0, 170 ) );
	vgui::surface()->DrawFilledRect( nGraphLeft + 1, nY + 1, nGraphLeft + 2, nBottom + 2 );
	vgui::surface()->DrawFilledRect( nGraphLeft + 1, nBottom + 1, nGraphRight + 2, nBottom + 2 );
	vgui::surface()->DrawSetColor( Color( 255, 255, 255, 230 ) );
	vgui::surface()->DrawFilledRect( nGraphLeft, nY, nGraphLeft + 1, nBottom + 1 );
	vgui::surface()->DrawFilledRect( nGraphLeft, nBottom, nGraphRight + 1, nBottom + 1 );
	if ( m_nGraphCount <= 0 || flMaxScale <= 0.0f )
		return;

	const int nPlotLeft = nGraphLeft + 2;
	const int nPlotW = MAX( 1, nGraphRight - nPlotLeft );
	const int nPlotTop = nY + 1;
	const int nPlotH = MAX( 1, nGraphH - 2 );
	const int nStart = ( m_nGraphHead - m_nGraphCount + kGraphCapacity ) % kGraphCapacity;

	int nPrevX = 0;
	int nPrevY = 0;
	bool bHavePrev = false;

	for ( int i = 0; i < m_nGraphCount; ++i )
	{
		const GraphSample_t &s = m_Graph[( nStart + i ) % kGraphCapacity];
		if ( nMetricKind == 2 && !s.hasGpu )
		{
			bHavePrev = false;
			continue;
		}

		float flVal = 0.0f;
		Color clr( 255, 255, 255, 255 );
		if ( nMetricKind == 0 )
		{
			flVal = s.fps;
			clr = FpsMsColor( s.frameMs );
		}
		else if ( nMetricKind == 1 )
		{
			flVal = s.cpuPct;
			clr = FpsPctColor( s.cpuPct );
		}
		else
		{
			flVal = s.gpuPct;
			clr = FpsPctColor( s.gpuPct );
		}

		const float flFrac = clamp( flVal / flMaxScale, 0.0f, 1.0f );
		// Right-align samples so the newest point sits at the right edge while the buffer fills.
		const int nSlotFromRight = ( m_nGraphCount - 1 ) - i;
		const int nX = nGraphRight - ( nSlotFromRight * nPlotW ) / MAX( 1, kGraphCapacity - 1 );
		const int nPY = nPlotTop + nPlotH - static_cast<int>( flFrac * nPlotH + 0.5f );

		const int nLineT = MAX( 1, nGraphH / 12 );
		vgui::surface()->DrawSetColor( clr );
		if ( bHavePrev )
		{
			const int nSegL = MIN( nPrevX, nX );
			const int nSegR = MAX( nPrevX, nX ) + 1;
			const int nSegT = MIN( nPrevY, nPY );
			const int nSegB = MIN( nBottom, MAX( nPrevY, nPY ) + nLineT );
			vgui::surface()->DrawFilledRect( nSegL, nSegT, nSegR, nSegB );
		}
		else
		{
			vgui::surface()->DrawFilledRect( nX, nPY, nX + 1, MIN( nBottom, nPY + nLineT ) );
		}
		nPrevX = nX;
		nPrevY = nPY;
		bHavePrev = true;
	}
}

//-----------------------------------------------------------------------------
// Purpose:
//-----------------------------------------------------------------------------
void CFPSPanel::Paint()
{
	UpdateGpuTimingState();

	const int nShowFpsMode = cl_showfps.GetInt();
	const int nRight = GetWide() - ScalePx( 10 );
	int nY = ScalePx( 8 );
	char szLine[256];

	const double flNow = Plat_FloatTime();
	IShaderAPIDX12 *pShaderAPIDX12 = GetShaderAPIDX12ForFPS();
	const bool bIsDX12 = ( pShaderAPIDX12 != nullptr );

	if ( nShowFpsMode > 0 )
	{
		if ( m_flLastPaintTime > 0.0 )
		{
			const double flDeltaMs = ( flNow - m_flLastPaintTime ) * 1000.0;
			if ( flDeltaMs > 0.05 && flDeltaMs < 1000.0 )
			{
				const float flFrameMs = static_cast<float>( flDeltaMs );
				const float flCpuMs = s_bHaveCpuFrameMs ? s_flLastCpuFrameMs : flFrameMs;

				if ( bIsDX12 && nShowFpsMode >= 2 )
				{
					float flGpuMs = 0.0f;
					unsigned int nGpuSeq = 0;
					if ( pShaderAPIDX12->GetLastGpuFrameMs( flGpuMs, nGpuSeq ) && flGpuMs > 0.0f )
					{
						m_flLastGpuMs = flGpuMs;
						m_nLastGpuSeq = nGpuSeq;
						m_bHaveGpuTiming = true;
					}
				}

				RecordFrameSample( flNow, flFrameMs, flCpuMs, bIsDX12 && m_bHaveGpuTiming, m_flLastGpuMs );
			}
		}
		m_flLastPaintTime = flNow;

		MetricStats_t frmStats, cpuStats, gpuStats;
		ComputeWindowStats( flNow, frmStats, cpuStats, gpuStats );

		const float flDisplayFrameMs = frmStats.valid ? frmStats.avg : ( gpGlobals->absoluteframetime * 1000.0f );
		const int nDisplayFps = flDisplayFrameMs > 0.01f ? static_cast<int>( 1000.0f / flDisplayFrameMs + 0.5f ) : 0;

		const Color clrWhite( 255, 255, 255, 255 );
		const int nMapTall = vgui::surface()->GetFontTall( m_hMapFont );
		const int nBodyShadow = 1;

		// Level 1: <mapname> (Enhanced Lighting: on|off)
		char szMapName[128];
		const char *pszLevel = engine->GetLevelName();
		if ( pszLevel && pszLevel[0] )
			V_FileBase( pszLevel, szMapName, sizeof( szMapName ) );
		else
			V_strncpy( szMapName, "menu", sizeof( szMapName ) );

		const bool bEnhancedLighting = ShadowMapsDX12_MapState().runtimeActive;
		V_snprintf( szLine, sizeof( szLine ), "%s (Enhanced Lighting: %s)", szMapName, bEnhancedLighting ? "on" : "off" );
		DrawRightAlignedText( m_hMapFont, nRight, nY, clrWhite, szLine, nBodyShadow );
		nY += nMapTall;
		// Level 1: Large FPS readout (26px at 720p)
		V_snprintf( szLine, sizeof( szLine ), "%d FPS", nDisplayFps );
		DrawRightAlignedText( m_hFpsFont, nRight, nY, clrWhite, szLine, 1 );
		nY += vgui::surface()->GetFontTall( m_hFpsFont ) - ScalePx( 2 );

		if ( nShowFpsMode >= 2 )
		{
			// Level 2: Frame time readout (16px at 720p)
			V_snprintf( szLine, sizeof( szLine ), "%.2fms", flDisplayFrameMs );
			DrawRightAlignedText( m_hFrameMsFont, nRight, nY, clrWhite, szLine, 1 );
			nY += vgui::surface()->GetFontTall( m_hFrameMsFont ) + ScalePx( 4 );

			// Level 2: avg / min / max / last table
			const int nTableTall = vgui::surface()->GetFontTall( m_hTableFont );
			const int nColW = MeasureTextWidth( m_hTableFont, "000.00" ) + ScalePx( 6 );
			const int nColLast = nRight;
			const int nColMax = nColLast - nColW;
			const int nColMin = nColMax - nColW;
			const int nColAvg = nColMin - nColW;
			const int nColLabel = nColAvg - nColW - ScalePx( 2 );
			const int nTableStep = nTableTall + ScalePx( 1 );

			DrawRightAlignedText( m_hTableFont, nColAvg, nY, clrWhite, "avg", nBodyShadow );
			DrawRightAlignedText( m_hTableFont, nColMin, nY, clrWhite, "min", nBodyShadow );
			DrawRightAlignedText( m_hTableFont, nColMax, nY, clrWhite, "max", nBodyShadow );
			DrawRightAlignedText( m_hTableFont, nColLast, nY, clrWhite, "last", nBodyShadow );
			nY += nTableStep;

			auto DrawMetricRow = [&]( const char *pszName, const MetricStats_t &st )
			{
				DrawRightAlignedText( m_hTableFont, nColLabel, nY, clrWhite, pszName, nBodyShadow );
				V_snprintf( szLine, sizeof( szLine ), "%.2f", st.avg );
				DrawRightAlignedText( m_hTableFont, nColAvg, nY, FpsMsColor( st.avg ), szLine, nBodyShadow );
				V_snprintf( szLine, sizeof( szLine ), "%.2f", st.minVal );
				DrawRightAlignedText( m_hTableFont, nColMin, nY, FpsMsColor( st.minVal ), szLine, nBodyShadow );
				V_snprintf( szLine, sizeof( szLine ), "%.2f", st.maxVal );
				DrawRightAlignedText( m_hTableFont, nColMax, nY, FpsMsColor( st.maxVal ), szLine, nBodyShadow );
				V_snprintf( szLine, sizeof( szLine ), "%.2f", st.last );
				DrawRightAlignedText( m_hTableFont, nColLast, nY, FpsMsColor( st.last ), szLine, nBodyShadow );
				nY += nTableStep;
			};

			if ( frmStats.valid )
				DrawMetricRow( "FRM", frmStats );
			if ( cpuStats.valid )
				DrawMetricRow( "CPU", cpuStats );
			if ( bIsDX12 && gpuStats.valid )
				DrawMetricRow( "GPU", gpuStats );

			// Level 2: Small rolling history graphs (FPS, CPU %, GPU %)
			nY += ScalePx( 4 );
			const int nGraphW = MAX( ScalePx( 120 ), nColW * 4 - ScalePx( 6 ) );
			const int nGraphH = MAX( ScalePx( 11 ), nTableTall );
			const int nGraphGap = ScalePx( 3 );
			const int nGraphLeft = nRight - nGraphW;
			const int nGraphLabelRight = nGraphLeft - ScalePx( 5 );
			float flMaxFps = 120.0f;
			for ( int i = 0; i < m_nGraphCount; ++i )
			{
				const int nIdx = ( m_nGraphHead - 1 - i + kGraphCapacity ) % kGraphCapacity;
				if ( m_Graph[nIdx].fps > flMaxFps )
					flMaxFps = m_Graph[nIdx].fps;
			}
			flMaxFps = ceilf( flMaxFps / 60.0f ) * 60.0f;

			DrawHistoryGraph( nGraphLabelRight, nGraphLeft, nRight, nY, nGraphH, "FPS", 0, flMaxFps );
			nY += nGraphH + nGraphGap;

			DrawHistoryGraph( nGraphLabelRight, nGraphLeft, nRight, nY, nGraphH, "CPU", 1, 100.0f );
			nY += nGraphH + nGraphGap;

			if ( bIsDX12 && gpuStats.valid )
			{
				DrawHistoryGraph( nGraphLabelRight, nGraphLeft, nRight, nY, nGraphH, "GPU", 2, 100.0f );
				nY += nGraphH + nGraphGap;
			}

			// Level 2: Resolution + upscaler (hidden on -dx9), FG (only when active), DLSS NR (only when active)
			const int nInfoStep = vgui::surface()->GetFontTall( m_hInfoFont ) + ScalePx( 1 );
			nY += ScalePx( 3 );
			if ( bIsDX12 )
			{
				int nOutW = 0, nOutH = 0;
				vgui::surface()->GetScreenSize( nOutW, nOutH );
				char szPct[16];
				FormatScalePercent( UpscalerDX12_RenderScale(), szPct, sizeof( szPct ) );
				const char *pszUpscaler = FpsUpscalerName( UpscalerDX12_Status() );
				char szPrefix[32], szInner[48];
				V_snprintf( szPrefix, sizeof( szPrefix ), "%dx%d ", nOutW, nOutH );
				V_snprintf( szInner, sizeof( szInner ), "%s %s", szPct, pszUpscaler );
				DrawRightAlignedParenthesized( m_hInfoFont, nRight, nY, clrWhite, szPrefix, szInner, nBodyShadow );
				nY += nInfoStep;
			}

			const int nFgStatus = FrameGenDX12_Status();
			if ( nFgStatus > 0 )
			{
				if ( const char *pszFgName = FrameGenDX12_ActiveName() )
				{
					const int nMult = 1 + SHADERAPIDX12_FRAMEGEN_STATUS_GENERATED( nFgStatus );
					V_snprintf( szLine, sizeof( szLine ), "FG: %s %dx", pszFgName, nMult );
					DrawRightAlignedText( m_hInfoFont, nRight, nY, clrWhite, szLine, nBodyShadow );
					nY += nInfoStep;
				}
			}

			const int nNrLayers = UpscalerDX12_NrStatus();
			if ( nNrLayers > 0 )
			{
				V_snprintf( szLine, sizeof( szLine ), "DLSS NR: %dx", nNrLayers );
				DrawRightAlignedText( m_hInfoFont, nRight, nY, clrWhite, szLine, nBodyShadow );
				nY += nInfoStep;
			}
		}

		// Level 3: Frame Time Breakdown (hidden on -dx9 / when GPU timing unavailable)
		if ( nShowFpsMode >= 3 && bIsDX12 )
		{
			ShaderAPIDX12GpuTiming_t timing{};
			if ( pShaderAPIDX12->GetGpuTiming( timing ) && timing.available && timing.count > 0 )
			{
				nY += ScalePx( 5 );
				const int nSmallTall = vgui::surface()->GetFontTall( m_hSmallFont );
				const int nSmallStep = nSmallTall + ScalePx( 1 );
				const int nMsColW = MeasureTextWidth( m_hSmallFont, "00.00ms" );
				const int nBarGap = ScalePx( 5 );
				const int nBarW = ScalePx( 44 );
				const int nBarH = MAX( 2, ScalePx( 2 ) );
				const int nBarRight = nRight - nMsColW - nBarGap;
				const int nBarLeft = nBarRight - nBarW;
				const int nNameRight = nBarLeft - nBarGap;
				const int nIndentStep = ScalePx( 8 );

				float flBarRefMs = MAX( timing.gpuFrameMs, 0.5f );
				int nMaxNameBlockW = 0;
				for ( unsigned int event = 0; event < timing.count; ++event )
				{
					const ShaderAPIDX12GpuTimingEvent_t &ev = timing.events[event];
					if ( ev.ms > flBarRefMs )
						flBarRefMs = ev.ms;
					const int nDepthIndent = MIN( static_cast<int>( ev.depth ), 4 ) * nIndentStep;
					const int nW = nDepthIndent + MeasureTextWidth( m_hSmallFont, FormatBreakdownScopeName( ev.name ) );
					if ( nW > nMaxNameBlockW )
						nMaxNameBlockW = nW;
				}
				const int nNameColLeft = MAX( 2, nNameRight - nMaxNameBlockW );

				for ( unsigned int event = 0; event < timing.count; ++event )
				{
					const ShaderAPIDX12GpuTimingEvent_t &ev = timing.events[event];
					const Color clrName = ev.depth > 0 ? Color( 215, 215, 215, 255 ) : clrWhite;
					const int nDepthIndent = MIN( static_cast<int>( ev.depth ), 4 ) * nIndentStep;
					DrawTextWithShadow( m_hSmallFont, nNameColLeft + nDepthIndent, nY, clrName, FormatBreakdownScopeName( ev.name ), 1 );

					const int nBarY = nY + ( nSmallTall - nBarH ) / 2;
					vgui::surface()->DrawSetColor( Color( 0, 0, 0, 140 ) );
					vgui::surface()->DrawFilledRect( nBarLeft + 1, nBarY + 1, nBarRight + 1, nBarY + nBarH + 1 );
					vgui::surface()->DrawSetColor( Color( 255, 255, 255, 45 ) );
					vgui::surface()->DrawFilledRect( nBarLeft, nBarY, nBarRight, nBarY + nBarH );

					const int nFillW = clamp( static_cast<int>( ( ev.ms / flBarRefMs ) * nBarW + 0.5f ), 1, nBarW );
					vgui::surface()->DrawSetColor( Color( 245, 245, 245, 240 ) );
					vgui::surface()->DrawFilledRect( nBarLeft, nBarY, nBarLeft + nFillW, nBarY + nBarH );

					V_snprintf( szLine, sizeof( szLine ), "%.2fms", ev.ms );
					DrawRightAlignedText( m_hSmallFont, nRight, nY, clrWhite, szLine, 1 );
					nY += nSmallStep;
				}
			}
		}
	}

	const int nLegacyStep = vgui::surface()->GetFontTall( m_hFont ) + 2;
	if ( g_bDisplayParticlePerformance )
	{
		int nPerf = GetParticlePerformance();
		if ( nPerf )
		{
			V_snprintf( szLine, sizeof( szLine ), "Particle Performance Metric : %d", ( nPerf + 50 ) / 100 );
			DrawRightAlignedText( m_hFont, nRight, nY, Color( 0, 255, 0, 255 ), szLine, 0 );
			nY += nLegacyStep;
		}
	}

	int nShowPosMode = cl_showpos.GetInt();
	if ( nShowPosMode > 0 )
	{
		Vector vecOrigin = MainViewOrigin();
		QAngle angles = MainViewAngles();
		if ( nShowPosMode == 2 )
		{
			C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
			if ( pPlayer )
			{
				vecOrigin = pPlayer->GetAbsOrigin();
				angles = pPlayer->GetAbsAngles();
			}
		}

		V_snprintf( szLine, sizeof( szLine ), "pos:  %.02f %.02f %.02f", vecOrigin.x, vecOrigin.y, vecOrigin.z );
		DrawRightAlignedText( m_hFont, nRight, nY, Color( 255, 255, 255, 255 ), szLine, 0 );
		nY += nLegacyStep;

		V_snprintf( szLine, sizeof( szLine ), "ang:  %.02f %.02f %.02f", angles.x, angles.y, angles.z );
		DrawRightAlignedText( m_hFont, nRight, nY, Color( 255, 255, 255, 255 ), szLine, 0 );
		nY += nLegacyStep;

		Vector vel( 0, 0, 0 );
		C_BasePlayer *player = C_BasePlayer::GetLocalPlayer();
		if ( player )
		{
			vel = player->GetLocalVelocity();
		}

		V_snprintf( szLine, sizeof( szLine ), "vel:  %.2f", vel.Length() );
		DrawRightAlignedText( m_hFont, nRight, nY, Color( 255, 255, 255, 255 ), szLine, 0 );
		nY += nLegacyStep;
	}

	if ( cl_showbattery.GetInt() > 0 )
	{
		if ( steamapicontext && steamapicontext->SteamUtils() &&
			( m_lastBatteryPercent == -1.0f || ( gpGlobals->realtime - m_lastBatteryPercent ) > 10.0f ) )
		{
			m_BatteryPercent = steamapicontext->SteamUtils()->GetCurrentBatteryPower();
			m_lastBatteryPercent = gpGlobals->realtime;
		}

		if ( m_BatteryPercent > 0 )
		{
			if ( m_BatteryPercent == 255 )
				V_strncpy( szLine, "battery: On AC", sizeof( szLine ) );
			else
				V_snprintf( szLine, sizeof( szLine ), "battery:  %d%%", m_BatteryPercent );
			DrawRightAlignedText( m_hFont, nRight, nY, Color( 255, 255, 255, 255 ), szLine, 0 );
		}
	}
}

class CFPS : public IFPSPanel
{
private:
	CFPSPanel *fpsPanel;
public:
	CFPS( void )
	{
		fpsPanel = NULL;
	}

	void Create( vgui::VPANEL parent )
	{
		fpsPanel = new CFPSPanel( parent );
	}

	void Destroy( void )
	{
		if ( fpsPanel )
		{
			fpsPanel->SetParent( (vgui::Panel *)NULL );
			fpsPanel->MarkForDeletion();
			fpsPanel = NULL;
		}
	}
};

static CFPS g_FPSPanel;
IFPSPanel *fps = ( IFPSPanel * )&g_FPSPanel;

#if defined( TRACK_BLOCKING_IO ) && !defined( _RETAIL )

static ConVar cl_blocking_threshold( "cl_blocking_threshold", "0.000", 0, "If file ops take more than this amount of time, add to 'spewblocking' history list" );

void ShowBlockingChanged( ConVar *var, char const *pOldString )
{
	filesystem->EnableBlockingFileAccessTracking( var->GetBool() );
}

static ConVar cl_showblocking( "cl_showblocking", "0", 0, "Show blocking i/o on top of fps panel", ShowBlockingChanged );
static ConVar cl_blocking_recentsize( "cl_blocking_recentsize", "40", 0, "Number of items to store in recent spew history." );

//-----------------------------------------------------------------------------
// Purpose: blocking i/o indicator
//-----------------------------------------------------------------------------
class CBlockingFileIOPanel : public vgui::Panel
{
	typedef vgui::Panel BaseClass;
public:
	CBlockingFileIOPanel( vgui::VPANEL parent );
	virtual			~CBlockingFileIOPanel( void );

	virtual void	ApplySchemeSettings(vgui::IScheme *pScheme);
	virtual void	Paint();
	virtual void	OnTick( void );

	virtual bool	ShouldDraw( void );

	void			SpewRecent();

private:
	void			DrawIOTime( int x, int y, int w, int h, int slot, char const *label, const Color& clr );

	vgui::HFont		m_hFont;

	struct Graph_t
	{
		float			m_flCurrent;

		float			m_flHistory;
		float			m_flHistorySpike;
		float			m_flLatchTime;
		CUtlSymbol		m_LastFile;
	};

	Graph_t			m_History[ FILESYSTEM_BLOCKING_NUMBINS ];

	struct RecentPeaks_t
	{
		float		time;
		CUtlSymbol	fileName;
		float		elapsed;
		byte		reason;
		byte		ioType;
	};

	CUtlLinkedList< RecentPeaks_t, unsigned short >	m_Recent;

	void			SpewItem( const RecentPeaks_t& item );
};

#define IO_PANEL_WIDTH		400
#define IO_DECAY_FRAC		0.95f

//-----------------------------------------------------------------------------
// Purpose: 
// Input  : *parent - 
//-----------------------------------------------------------------------------
CBlockingFileIOPanel::CBlockingFileIOPanel( vgui::VPANEL parent ) : BaseClass( NULL, "CBlockingFileIOPanel" )
{
	SetParent( parent );
	int wide, tall;
	vgui::ipanel()->GetSize( parent, wide, tall );

	int x = 2;
	int y = 100;
	if ( IsX360() )
	{
		x += XBOX_MAXBORDERSAFE * wide;
		y += XBOX_MAXBORDERSAFE * tall;
	}
	SetPos( x, y );

	SetSize( IO_PANEL_WIDTH, 140 );

	SetVisible( false );
	SetCursor( null );

	SetFgColor( Color( 0, 0, 0, 255 ) );
	SetPaintBackgroundEnabled( false );

	m_hFont = 0;

	vgui::ivgui()->AddTickSignal( GetVPanel(), 250 );
	SetZPos( 1000 );
	Q_memset( m_History, 0, sizeof( m_History ) );
	SetPaintBackgroundEnabled( false );
	SetPaintBorderEnabled( false );
	MakePopup();
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
CBlockingFileIOPanel::~CBlockingFileIOPanel( void )
{
}

void CBlockingFileIOPanel::ApplySchemeSettings(vgui::IScheme *pScheme)
{
	BaseClass::ApplySchemeSettings(pScheme);

	m_hFont = pScheme->GetFont( "Default" );
	Assert( m_hFont );

	SetKeyBoardInputEnabled( false );
	SetMouseInputEnabled( false );
}


//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
void CBlockingFileIOPanel::OnTick( void )
{
	bool bVisible = ShouldDraw();
	if ( IsVisible() != bVisible )
	{
		SetVisible( bVisible );
	}
}

//-----------------------------------------------------------------------------
// Purpose: 
// Output : Returns true on success, false on failure.
//-----------------------------------------------------------------------------
bool CBlockingFileIOPanel::ShouldDraw( void )
{
	if ( !cl_showblocking.GetInt() )
	{
		return false;
	}

	return true;
}

//-----------------------------------------------------------------------------
// Purpose: 
// Input  : 
//-----------------------------------------------------------------------------
void CBlockingFileIOPanel::Paint() 
{
	int x = 2;
	
	int maxRecent = clamp( 0, cl_blocking_recentsize.GetInt(), 1000 );
	int bval = cl_showblocking.GetInt();
	if ( bval > 0 )
	{
		IBlockingFileItemList *list = filesystem->RetrieveBlockingFileAccessInfo();
		if ( list )
		{
			int i;
			int c = ARRAYSIZE( m_History );
			for ( i = 0; i < c; ++i )
			{
				m_History[ i ].m_flCurrent = 0.0f;
			}

			// Grab mutex (prevents async thread from filling in even more data...)
			list->LockMutex();
		{
			for ( int j = list->First() ; j != list->InvalidIndex(); j = list->Next( j ) )
			{
				const FileBlockingItem& item = list->Get( j );

				m_History[ item.m_ItemType ].m_flCurrent += item.m_flElapsed;

				RecentPeaks_t recent;
				recent.time = gpGlobals->realtime;
				recent.elapsed = item.m_flElapsed;
				recent.fileName = item.GetFileName();
				recent.reason = item.m_ItemType;
				recent.ioType = item.m_nAccessType;
				while ( m_Recent.Count() > maxRecent )
				{
					m_Recent.Remove( m_Recent.Head() );
				}

				m_Recent.AddToTail( recent );

				m_History[ item.m_ItemType ].m_LastFile = item.GetFileName();

				// Only care about time consuming synch or async blocking calls
				if ( item.m_ItemType == FILESYSTEM_BLOCKING_SYNCHRONOUS ||
					 item.m_ItemType == FILESYSTEM_BLOCKING_ASYNCHRONOUS_BLOCK )
				{
					if ( item.m_flElapsed > cl_blocking_threshold.GetFloat() )
					{
						SpewItem( recent );
					}
				}
			}
			list->Reset();
		}
		// Finished
		list->UnlockMutex();

		// Now draw some bars...
		int itemHeight = ( vgui::surface()->GetFontTall( m_hFont ) + 2 );

		int y = 2;
		int w = GetWide();

		DrawIOTime( x, y, w, itemHeight, FILESYSTEM_BLOCKING_SYNCHRONOUS, "Synchronous", Color( 255, 0, 0, 255 ) );
		y += 2*( itemHeight + 2 );
		DrawIOTime( x, y, w, itemHeight, FILESYSTEM_BLOCKING_ASYNCHRONOUS_BLOCK, "Async Block", Color( 255, 100, 0, 255 ) );
		y += 2*( itemHeight + 2 );
		DrawIOTime( x, y, w, itemHeight, FILESYSTEM_BLOCKING_CALLBACKTIMING, "Callback", Color( 255, 255, 0, 255 ) );
		y += 2*( itemHeight + 2 );
		DrawIOTime( x, y, w, itemHeight, FILESYSTEM_BLOCKING_ASYNCHRONOUS, "Asynchronous", Color( 0, 255, 0, 255 ) );

		for ( i = 0; i < c; ++i )
		{
			if ( m_History[ i ].m_flCurrent > m_History[ i ].m_flHistory )
			{
				m_History[ i ].m_flHistory = m_History[ i ].m_flCurrent;
				m_History[ i ].m_flHistorySpike = m_History[ i ].m_flCurrent;
				m_History[ i ].m_flLatchTime = gpGlobals->realtime;
			}
			else
			{
				// After this long, start to decay the previous history value
				if ( gpGlobals->realtime > m_History[ i ].m_flLatchTime + 1.0f )
				{
					m_History[ i ].m_flHistory = m_History[ i ].m_flHistory * IO_DECAY_FRAC + ( 1.0f - IO_DECAY_FRAC ) * m_History[ i ].m_flCurrent;
				}
			}
		}
		}
	}
}

static ConVar cl_blocking_msec( "cl_blocking_msec", "100", 0, "Vertical scale of blocking graph in milliseconds" );

static const char *GetBlockReason( int reason )
{
	switch ( reason )
	{
		case FILESYSTEM_BLOCKING_SYNCHRONOUS:
			return "Synchronous";
		case FILESYSTEM_BLOCKING_ASYNCHRONOUS:
			return "Asynchronous";
		case FILESYSTEM_BLOCKING_CALLBACKTIMING:
			return "Async Callback";
		case FILESYSTEM_BLOCKING_ASYNCHRONOUS_BLOCK:
			return "Async Blocked";
	}
	return "???";
}

static const char *GetIOType( int iotype )
{
	if ( FileBlockingItem::FB_ACCESS_APPEND == iotype )
	{
		return "Append";
	}
	else if ( FileBlockingItem::FB_ACCESS_CLOSE == iotype )
	{
		return "Close";
	}
	else if ( FileBlockingItem::FB_ACCESS_OPEN == iotype)
	{
		return "Open";
	}
	else if ( FileBlockingItem::FB_ACCESS_READ == iotype)
	{
		return "Read";
	}
	else if ( FileBlockingItem::FB_ACCESS_SIZE == iotype)
	{
		return "Size";
	}
	else if ( FileBlockingItem::FB_ACCESS_WRITE == iotype)
	{
		return "Write";
	}
	return "???";
}

void CBlockingFileIOPanel::SpewItem( const RecentPeaks_t& item )
{
	switch ( item.reason )
	{
		default:
			Assert( 0 );
			// break; -- intentionally fall through
		case FILESYSTEM_BLOCKING_ASYNCHRONOUS:
		case FILESYSTEM_BLOCKING_CALLBACKTIMING:
			Msg( "%8.3f %16.16s i/o [%6.6s] took %8.3f msec:  %33.33s\n", 
				 item.time, 
				 GetBlockReason( item.reason ), 
				 GetIOType( item.ioType ),
				 item.elapsed * 1000.0f, 
				 item.fileName.String()
				);
			break;
		case FILESYSTEM_BLOCKING_SYNCHRONOUS:
		case FILESYSTEM_BLOCKING_ASYNCHRONOUS_BLOCK:
			Warning( "%8.3f %16.16s i/o [%6.6s] took %8.3f msec:  %33.33s\n", 
					 item.time, 
					 GetBlockReason( item.reason ), 
					 GetIOType( item.ioType ),
					 item.elapsed * 1000.0f, 
					 item.fileName.String()
				);
			break;
	}
}

void CBlockingFileIOPanel::SpewRecent()
{
	FOR_EACH_LL( m_Recent, i )
	{
		const RecentPeaks_t& item = m_Recent[ i ];
		SpewItem( item );
	}
}

void  CBlockingFileIOPanel::DrawIOTime( int x, int y, int w, int h, int slot, char const *label, const Color& clr )
{
	float t = m_History[ slot ].m_flCurrent;
	float history = m_History[ slot ].m_flHistory;
	float latchedtime = m_History[ slot ].m_flLatchTime;
	float historyspike = m_History[ slot ].m_flHistorySpike;

	// 250 msec is considered a huge spike
	float maxTime = cl_blocking_msec.GetFloat() * 0.001f;
	if ( maxTime < 0.000001f )
		return;
	float frac = clamp( t / maxTime, 0.0f, 1.0f );
	float hfrac = clamp( history / maxTime, 0.0f, 1.0f );
	float spikefrac = clamp( historyspike / maxTime, 0.0f, 1.0f );

	g_pMatSystemSurface->DrawColoredText( m_hFont, x + 2, y + 1, 
										  clr[0], clr[1], clr[2], clr[3], 
										  "%s", 
										  label );

	int textWidth = 95;

	x += textWidth;
	w -= ( textWidth + 5 );

	int prevFileWidth = 140;
	w -= prevFileWidth;

	bool bDrawHistorySpike = false;

	if ( m_History[ slot ].m_LastFile.IsValid() && 
		 ( gpGlobals->realtime < latchedtime + 10.0f ) )
	{
		bDrawHistorySpike = true;
		g_pMatSystemSurface->DrawColoredText( m_hFont, x + w + 5, y + 1, 
											  255, 255, 255, 200, "[%8.3f ms]", m_History[ slot ].m_flHistorySpike * 1000.0f );
		g_pMatSystemSurface->DrawColoredText( m_hFont, x, y + h + 1, 
											  255, 255, 255, 200, "%s", m_History[ slot ].m_LastFile.String() );
	}

	y += 2;
	h -= 4;

	int barWide = ( int )( w * frac + 0.5f );
	int historyWide = ( int ) ( w * hfrac + 0.5f );
	int spikeWide = ( int ) ( w * spikefrac + 0.5f );

	int useWide = MAX( barWide, historyWide );

	vgui::surface()->DrawSetColor( Color( 0, 0, 0, 31 ) );
	vgui::surface()->DrawFilledRect( x, y, x + w, y + h );
	vgui::surface()->DrawSetColor( Color( 255, 255, 255, 128 ) );
	vgui::surface()->DrawOutlinedRect( x, y, x + w, y + h );
	vgui::surface()->DrawSetColor( clr );
	vgui::surface()->DrawFilledRect( x+1, y+1, x + useWide, y + h -1 );
	if ( bDrawHistorySpike )
	{
		vgui::surface()->DrawSetColor( Color( 255, 255, 255, 192 ) );
		vgui::surface()->DrawFilledRect( x + spikeWide, y + 1, x + spikeWide + 1, y + h - 1 );
	}
}

class CBlockingFileIO : public IShowBlockingPanel
{
private:
	CBlockingFileIOPanel *ioPanel;
public:
	CBlockingFileIO( void )
	{
		ioPanel = NULL;
	}

	void Create( vgui::VPANEL parent )
	{
		ioPanel = new CBlockingFileIOPanel( parent );
	}

	void Destroy( void )
	{
		if ( ioPanel )
		{
			ioPanel->SetParent( (vgui::Panel *)NULL );
			ioPanel->MarkForDeletion();
			ioPanel = NULL;
		}
	}

	void Spew()
	{
		if ( ioPanel )
		{
			ioPanel->SpewRecent();
		}
	}
};

static CBlockingFileIO g_IOPanel;
IShowBlockingPanel *iopanel = ( IShowBlockingPanel * )&g_IOPanel;

CON_COMMAND( spewblocking, "Spew current blocking file list." )
{
	g_IOPanel.Spew();
}

#endif // TRACK_BLOCKING_IO
