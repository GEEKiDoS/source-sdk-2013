//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Insurgency 2 local HUD elements (M7, §2.8):
//   - CINS2HudClipCount:        ported from CHudWeaponInfo_ClipCount
//     (ctor C:0x180357b30, Init C:0x180357e90, ShouldDraw C:0x180358f10,
//      OnThink/Apply C:0x1803589b0, PaintBg C:0x180358e70, Paint C:0x180358b30)
//   - CINS2HudFireMode:         ported from CHudWeaponInfo_FireMode
//     (ctor C:0x180358f70, Reset C:0x18035a260, ShouldDraw C:0x18035a2c0,
//      OnThink C:0x180359df0, PaintBg C:0x18035a190, Paint C:0x18035a010,
//      firemode table C:0x18087bf00, cl_hud_firemode_show_always C:0x18002f050)
//   - CINS2HudWeaponSelection:  ported from CHudWeaponSelection
//     (ctor C:0x18035a3a0, Init C:0x18035a940, Reset C:0x18035c410,
//      ShouldDraw C:0x18035c5b0, Paint C:0x18035be70)
//   - CINS2HudDamageIndicator:  ported from CHudDamageIndicator
//     (ctor C:0x18032cb90, Init C:0x18032d7d0, Reset C:0x18032ed50,
//      ShouldDraw C:0x18032edc0, Paint C:0x18032e840,
//      GetIndicatorPos C:0x18032d4e0, DrawIndicator C:0x18032cf30,
//      cl_hud_damageindicator_{alpha,scale,time} C:0x18002e270..0x18002e320)
//
//   Layout values from INS2 vpk:scripts/hudlayout.res and vpk:resource/clientscheme.res.
//   Reads Weapons slice contract getters on C_WeaponINSBase.
//
//=============================================================================//
#include "cbase.h"
#include "hud.h"
#include "hudelement.h"
#include "hud_macros.h"
#include "iclientmode.h"
#include "view.h"
#include "ins2/hud/ins_hud_common.h"
#include "ins2/ins_weapon_entity.h"
#include "ins2/ins_theater.h"
#include "materialsystem/imesh.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/MaterialSystemUtil.h"
#include <vgui/ILocalize.h>
#include <vgui/ISurface.h>
#include <vgui/IScheme.h>
#include <vgui_controls/Panel.h>
#include <vgui_controls/EditablePanel.h>
#include <vgui_controls/AnimationController.h>
#include <math.h>
#include "c_playerresource.h"
#include "ins2/ins_player_shared.h"
#include "l4d2/hud/terror_hud_helpers.h"
#include "l4d2/player/c_terror_player_resource.h"
#include "materialsystem/itexture.h"
#include "filesystem.h"
#include "tier1/utlbuffer.h"
#include "vtf/vtf.h"
#include "fmtstr.h"
#include "materialsystem/imaterialvar.h"
// SMAA lookup tables (iryoku/smaa, MIT) for the minimap's SMAA 1x.
#include "../../../../thirdparty/smaa/AreaTex.h"
#include "../../../../thirdparty/smaa/SearchTex.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

// INS2 HUD ConVars (C:0x18002e270, C:0x18002e2e0, C:0x18002e320, C:0x18002f050)
static ConVar cl_hud_damageindicator_alpha( "cl_hud_damageindicator_alpha", "0.5", FCVAR_ARCHIVE, "Alpha of the HUD damage indicator", true, 0.0f, true, 1.0f );
static ConVar cl_hud_damageindicator_scale( "cl_hud_damageindicator_scale", "0.7", FCVAR_ARCHIVE, "Scales the HUD damage indicator" );
static ConVar cl_hud_damageindicator_time( "cl_hud_damageindicator_time", "1", FCVAR_ARCHIVE, "Time indicator displays for", true, 0.0f, true, 2.0f );
static ConVar cl_hud_firemode_show_always( "cl_hud_firemode_show_always", "0", FCVAR_ARCHIVE, "Always show firemode display?" );

// INS2 ClientScheme colors (vpk:resource/clientscheme.res)
static const Color s_InsBlack( 27, 22, 22, 255 );
static const Color s_InsBlack75( 27, 22, 22, 192 );
static const Color s_InsWhite( 242, 235, 216, 255 );
static const Color s_InsWhite50( 242, 235, 216, 128 );
static const Color s_InsLightGrey5( 195, 188, 189, 12 );

static const wchar_t *INS2_LocalizeOrFallback( const char *pszToken, const wchar_t *pszFallback )
{
	if ( g_pVGuiLocalize && pszToken && pszToken[0] )
	{
		const wchar_t *pLoc = g_pVGuiLocalize->Find( pszToken );
		if ( pLoc && pLoc[0] )
			return pLoc;
	}
	return pszFallback;
}

//=============================================================================
// 1. CINS2HudClipCount (ported from CHudWeaponInfo_ClipCount, C:0x180357b30)
//    Displays magazine/round count + ammo type label ("MAGS" / "ROUNDS" /
//    "SHELLS" / "GRENADES" / "AMMO") in bottom-right corner using INS2
//    hudlayout.res geometry (xpos r108, ypos r60, wide 128, tall 60).
//=============================================================================
class CINS2HudClipCount : public CHudElement, public vgui::EditablePanel
{
	DECLARE_CLASS_SIMPLE( CINS2HudClipCount, vgui::EditablePanel );

public:
	CINS2HudClipCount( const char *pElementName )
		: CHudElement( pElementName )
		, BaseClass( g_pClientMode->GetViewport(), "INS2HudClipCount" )
		, m_iBgTexture( -1 )
		, m_nLastCount( -1 )
		, m_flHideTime( 0.0f )
	{
		// L4D2 has no HEV suit; the explicit INS2 survivor/weapon guards below
		// are the visibility policy, so HIDEHUD_NEEDSUIT must not suppress this.
		SetHiddenBits( HIDEHUD_PLAYERDEAD );
		SetPaintBackgroundEnabled( true );
		SetProportional( true );
	}

	virtual void Init() OVERRIDE
	{
		// C:0x180357e90
		m_hLastWeapon = NULL;
		m_nLastCount = -1;
		m_flHideTime = 0.0f;
	}

	virtual void Reset() OVERRIDE
	{
		Init();
	}

	virtual bool ShouldDraw() OVERRIDE
	{
		// C:0x180358f10
		if ( !INS2_IsLocalPlayerINSControlled() )
			return false;
		C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
		if ( !pPlayer || !dynamic_cast<C_WeaponINSBase *>( pPlayer->GetActiveWeapon() ) )
			return false;
		return CHudElement::ShouldDraw();
	}

protected:
	virtual void ApplySchemeSettings( vgui::IScheme *pScheme ) OVERRIDE
	{
		BaseClass::ApplySchemeSettings( pScheme );
		if ( m_iBgTexture < 0 )
		{
			m_iBgTexture = vgui::surface()->CreateNewTextureID();
			vgui::surface()->DrawSetTextureFile( m_iBgTexture, "vgui/hud/spacial", true, false );
		}
		m_hFontCounter = pScheme->GetFont( "HudAmmo", true );
		if ( !m_hFontCounter )
			m_hFontCounter = pScheme->GetFont( "DefaultLarge", true );
		m_hFontAmmoType = pScheme->GetFont( "HudAmmoSmall", true );
		if ( !m_hFontAmmoType )
			m_hFontAmmoType = pScheme->GetFont( "Default", true );
	}

	virtual void PaintBackground() OVERRIDE
	{
		// C:0x180358e70
		if ( m_iBgTexture >= 0 && vgui::surface()->IsTextureIDValid( m_iBgTexture ) )
		{
			int w, h;
			GetSize( w, h );
			vgui::surface()->DrawSetTexture( m_iBgTexture );
			vgui::surface()->DrawSetColor( s_InsBlack75 );
			vgui::surface()->DrawTexturedRect( 0, 0, w, h );
		}
	}

	virtual void Paint() OVERRIDE
	{
		// C:0x180358b30: right-aligned ammo type label + counter
		C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
		if ( !pPlayer )
			return;
		C_WeaponINSBase *pWpn = dynamic_cast<C_WeaponINSBase *>( pPlayer->GetActiveWeapon() );
		if ( !pWpn )
			return;
		const INSWeaponDef_t *pDef = pWpn->GetINSInstance().pDef;
		if ( !pDef )
			return;

		// Determine ammo type label & count (C:0x180358c30..0x180358cc0)
		const bool bExplosive = ( Q_stricmp( pDef->weaponSlot.Get(), "explosive" ) == 0 );
		const bool bMelee = ( Q_stricmp( pDef->weaponSlot.Get(), "melee" ) == 0 );
		if ( bMelee )
			return;

		const char *pszToken = "#hud_mag_display";
		const wchar_t *pszFallback = L"MAGS";
		int nCount = pWpn->GetINSInstance().magState.GetReserveMagCount();

		if ( bExplosive )
		{
			pszToken = "#hud_grenades_display";
			pszFallback = L"GRENADES";
			nCount = MAX( 1, pWpn->GetINSInstance().magState.GetReserveMagCount() + ( pWpn->Clip1() > 0 ? 1 : 0 ) );
		}
		else if ( pDef->bSingleReload )
		{
			if ( Q_stricmp( pDef->actTable.Get(), "shot" ) == 0 )
			{
				pszToken = "#hud_shell_display";
				pszFallback = L"SHELLS";
			}
			else
			{
				pszToken = "#hud_round_display";
				pszFallback = L"ROUNDS";
			}
			nCount = pWpn->Clip1() + pWpn->GetINSInstance().magState.GetReserveMagCount() * MAX( pDef->nClipMaxRounds, 1 );
		}

		if ( nCount < 0 )
			return;

		const wchar_t *pLabel = INS2_LocalizeOrFallback( pszToken, pszFallback );
		const int nPanelWide = GetWide();
		int nLabelW = 0, nLabelH = 0;

		vgui::surface()->DrawSetTextColor( s_InsWhite50 );
		int nRightEdge = nPanelWide - m_iStartXCounter;

		if ( pLabel && pLabel[0] )
		{
			vgui::surface()->GetTextSize( m_hFontAmmoType, pLabel, nLabelW, nLabelH );
			vgui::surface()->DrawSetTextFont( m_hFontAmmoType );
			vgui::surface()->DrawSetTextPos( nPanelWide - m_iStartXAmmoType - nLabelW, m_iStartYAmmoType );
			vgui::surface()->DrawPrintText( pLabel, V_wcslen( pLabel ) );
			nRightEdge -= nLabelW;
		}

		wchar_t szCount[16];
		V_snwprintf( szCount, ARRAYSIZE( szCount ), L"%i", nCount );
		int nNumW = 0, nNumH = 0;
		vgui::surface()->GetTextSize( m_hFontCounter, szCount, nNumW, nNumH );
		vgui::surface()->DrawSetTextFont( m_hFontCounter );
		vgui::surface()->DrawSetTextPos( nRightEdge - nNumW, m_iStartYCounter );
		vgui::surface()->DrawPrintText( szCount, V_wcslen( szCount ) );
	}

private:
	int m_iBgTexture;
	int m_nLastCount;
	float m_flHideTime;
	EHANDLE m_hLastWeapon;
	vgui::HFont m_hFontCounter;
	vgui::HFont m_hFontAmmoType;

	// INS2 vpk:scripts/hudlayout.res CHudWeaponInfo_ClipCount defaults
	CPanelAnimationVarAliasType( int, m_iStartXCounter, "StartXCounter", "36", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iStartYCounter, "StartYCounter", "12", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iStartXAmmoType, "StartXAmmoType", "30", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iStartYAmmoType, "StartYAmmoType", "28", "proportional_int" );
};

DECLARE_HUDELEMENT( CINS2HudClipCount );

//=============================================================================
// 2. CINS2HudFireMode (ported from CHudWeaponInfo_FireMode, C:0x180358f70)
//    Displays available weapon firemodes (SEMI / BURST / AUTOMATIC) with
//    active mode highlighted in InsWhite50 and inactive in InsLightGrey5.
//    Layout from vpk:scripts/hudlayout.res (xpos r124, ypos r120, wide 144, tall 210).
//=============================================================================
class CINS2HudFireMode : public CHudElement, public vgui::EditablePanel
{
	DECLARE_CLASS_SIMPLE( CINS2HudFireMode, vgui::EditablePanel );

public:
	CINS2HudFireMode( const char *pElementName )
		: CHudElement( pElementName )
		, BaseClass( g_pClientMode->GetViewport(), "INS2HudFireMode" )
		, m_iBgTexture( -1 )
		, m_nLastFireMode( -1 )
		, m_flHideTime( 0.0f )
	{
		// L4D2 has no HEV suit; the explicit INS2 survivor/weapon guards below
		// are the visibility policy, so HIDEHUD_NEEDSUIT must not suppress this.
		SetHiddenBits( HIDEHUD_PLAYERDEAD );
		SetPaintBackgroundEnabled( true );
		SetProportional( true );
	}

	virtual void Reset() OVERRIDE
	{
		// C:0x18035a260
		m_hLastWeapon = NULL;
		m_nLastFireMode = -1;
		m_flHideTime = 0.0f;
	}

	virtual bool ShouldDraw() OVERRIDE
	{
		// C:0x18035a2c0
		if ( !INS2_IsLocalPlayerINSControlled() )
			return false;
		C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
		if ( !pPlayer )
			return false;
		C_WeaponINSBase *pWpn = dynamic_cast<C_WeaponINSBase *>( pPlayer->GetActiveWeapon() );
		if ( !pWpn || !pWpn->GetINSInstance().pDef )
			return false;
		const INSWeaponDef_t *pDef = pWpn->GetINSInstance().pDef;
		if ( pDef->nFireModes == 0 || Q_stricmp( pDef->weaponSlot.Get(), "melee" ) == 0 || Q_stricmp( pDef->weaponSlot.Get(), "explosive" ) == 0 )
			return false;
		return CHudElement::ShouldDraw();
	}

protected:
	virtual void ApplySchemeSettings( vgui::IScheme *pScheme ) OVERRIDE
	{
		BaseClass::ApplySchemeSettings( pScheme );
		if ( m_iBgTexture < 0 )
		{
			m_iBgTexture = vgui::surface()->CreateNewTextureID();
			vgui::surface()->DrawSetTextureFile( m_iBgTexture, "vgui/hud/spacial", true, false );
		}
		m_hFont = pScheme->GetFont( "HudAmmoSmall", true );
		if ( !m_hFont )
			m_hFont = pScheme->GetFont( "Default", true );
	}

	virtual void OnThink() OVERRIDE
	{
		// C:0x180359df0: track weapon / firemode changes and timeout
		C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
		C_WeaponINSBase *pWpn = pPlayer ? dynamic_cast<C_WeaponINSBase *>( pPlayer->GetActiveWeapon() ) : NULL;
		if ( !pWpn )
		{
			m_hLastWeapon = NULL;
			return;
		}
		const int nCurMode = pWpn->GetINSInstance().nFireMode;
		if ( m_hLastWeapon.Get() != pWpn || m_nLastFireMode != nCurMode )
		{
			m_hLastWeapon = pWpn;
			m_nLastFireMode = nCurMode;
			m_flHideTime = gpGlobals->curtime + m_flTimeout;
		}
	}

	virtual void PaintBackground() OVERRIDE
	{
		// C:0x18035a190
		if ( !cl_hud_firemode_show_always.GetBool() && gpGlobals->curtime > m_flHideTime )
			return;

		C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
		C_WeaponINSBase *pWpn = pPlayer ? dynamic_cast<C_WeaponINSBase *>( pPlayer->GetActiveWeapon() ) : NULL;
		if ( !pWpn || !pWpn->GetINSInstance().pDef )
			return;

		const int nMask = pWpn->GetINSInstance().pDef->nFireModes;
		int nCount = 0;
		for ( int i = 0; i < 3; ++i )
		{
			if ( nMask & ( 1 << i ) )
				++nCount;
		}
		if ( nCount <= 0 )
			return;

		if ( m_iBgTexture >= 0 && vgui::surface()->IsTextureIDValid( m_iBgTexture ) )
		{
			const int nFontTall = vgui::surface()->GetFontTall( m_hFont );
			const int nTall = m_iItemGap * ( nCount - 1 ) + nCount * nFontTall + 2 * m_iStartY;
			vgui::surface()->DrawSetTexture( m_iBgTexture );
			vgui::surface()->DrawSetColor( s_InsBlack75 );
			vgui::surface()->DrawTexturedRect( 0, 0, GetWide(), nTall );
		}
	}

	virtual void Paint() OVERRIDE
	{
		// C:0x18035a010 + firemode table C:0x18087bf00
		if ( !cl_hud_firemode_show_always.GetBool() && gpGlobals->curtime > m_flHideTime )
			return;

		C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
		C_WeaponINSBase *pWpn = pPlayer ? dynamic_cast<C_WeaponINSBase *>( pPlayer->GetActiveWeapon() ) : NULL;
		if ( !pWpn || !pWpn->GetINSInstance().pDef )
			return;

		static const char *const s_FireModeTokens[3] = {
			"#weapon_firemode_semi",
			"#weapon_firemode_burst",
			"#weapon_firemode_auto",
		};
		static const wchar_t *const s_FireModeFallbacks[3] = {
			L"SINGLE",
			L"BURST",
			L"AUTOMATIC",
		};

		const int nMask = pWpn->GetINSInstance().pDef->nFireModes;
		const int nActive = pWpn->GetINSInstance().nFireMode;
		int nY = m_iStartY;

		vgui::surface()->DrawSetTextFont( m_hFont );
		for ( int i = 0; i < 3; ++i )
		{
			if ( !( nMask & ( 1 << i ) ) )
				continue;

			const wchar_t *pText = INS2_LocalizeOrFallback( s_FireModeTokens[i], s_FireModeFallbacks[i] );
			int nW = 0, nH = 0;
			vgui::surface()->GetTextSize( m_hFont, pText, nW, nH );
			vgui::surface()->DrawSetTextColor( ( i == nActive ) ? s_InsWhite50 : s_InsLightGrey5 );
			vgui::surface()->DrawSetTextPos( m_iStartX, nY );
			vgui::surface()->DrawPrintText( pText, V_wcslen( pText ) );
			nY += nH + m_iItemGap;
		}
	}

private:
	int m_iBgTexture;
	int m_nLastFireMode;
	float m_flHideTime;
	EHANDLE m_hLastWeapon;
	vgui::HFont m_hFont;

	// INS2 vpk:scripts/hudlayout.res CHudWeaponInfo_FireMode defaults
	CPanelAnimationVarAliasType( int, m_iStartX, "StartX", "31", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iStartY, "StartY", "14", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iItemGap, "ItemGap", "0", "proportional_int" );
	CPanelAnimationVar( float, m_flTimeout, "Timeout", "2.0" );
};

DECLARE_HUDELEMENT( CINS2HudFireMode );

//=============================================================================
// 3. CINS2HudWeaponSelection (ported from CHudWeaponSelection, C:0x18035a3a0)
//    4-bucket vertical weapon selection strip on the right side of screen
//    (slots 0..3: primary, secondary, melee, explosive) drawn bottom-to-top,
//    showing slot key binding and localized weapon print_name.
//    Layout from vpk:scripts/hudlayout.res (xpos r400, ypos r425, wide 420, tall 300).
//=============================================================================
class CINS2HudWeaponSelection : public CHudElement, public vgui::Panel
{
	DECLARE_CLASS_SIMPLE( CINS2HudWeaponSelection, vgui::Panel );

public:
	CINS2HudWeaponSelection( const char *pElementName )
		: CHudElement( pElementName )
		, BaseClass( g_pClientMode->GetViewport(), "INS2HudWeaponSelection" )
		, m_iBgTexture( -1 )
		, m_flSelectionTime( 0.0f )
	{
		// L4D2 has no HEV suit; use the explicit INS2 guard instead.
		SetHiddenBits( HIDEHUD_WEAPONSELECTION | HIDEHUD_PLAYERDEAD );
		SetPaintBackgroundEnabled( false );
		SetProportional( true );
	}

	virtual void Init() OVERRIDE
	{
		// C:0x18035a940
		ListenForGameEvent( "weapon_pickup" );
		Reset();
	}

	virtual void Reset() OVERRIDE
	{
		// C:0x18035c410
		m_hLastActiveWeapon = NULL;
		m_flSelectionTime = 0.0f;
	}

	virtual void FireGameEvent( IGameEvent *pEvent ) OVERRIDE
	{
		// C:0x18035a5b0: show selection strip briefly on weapon_pickup
		if ( pEvent && Q_stricmp( pEvent->GetName(), "weapon_pickup" ) == 0 )
		{
			m_flSelectionTime = gpGlobals->curtime;
		}
	}

	virtual bool ShouldDraw() OVERRIDE
	{
		// C:0x18035c5b0
		if ( !INS2_IsLocalPlayerINSControlled() )
			return false;
		if ( !CHudElement::ShouldDraw() )
			return false;
		C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
		if ( !pPlayer )
			return false;
		C_BaseCombatWeapon *pActive = pPlayer->GetActiveWeapon();
		if ( pActive != m_hLastActiveWeapon.Get() )
		{
			m_hLastActiveWeapon = pActive;
			m_flSelectionTime = gpGlobals->curtime;
		}
		return ( gpGlobals->curtime - m_flSelectionTime ) < ( m_flSelectionTimeout + 1.5f );
	}

protected:
	virtual void ApplySchemeSettings( vgui::IScheme *pScheme ) OVERRIDE
	{
		BaseClass::ApplySchemeSettings( pScheme );
		if ( m_iBgTexture < 0 )
		{
			m_iBgTexture = vgui::surface()->CreateNewTextureID();
			vgui::surface()->DrawSetTextureFile( m_iBgTexture, "vgui/hud/spacial", true, false );
		}
		m_hFont = pScheme->GetFont( "HudSelectionText", true );
		if ( !m_hFont )
			m_hFont = pScheme->GetFont( "Default", true );
		m_hFontNumbers = pScheme->GetFont( "HudSelectionNumbers", true );
		if ( !m_hFontNumbers )
			m_hFontNumbers = pScheme->GetFont( "DefaultLarge", true );
	}

	virtual void Paint() OVERRIDE
	{
		// C:0x18035be70: iterate slots 3 down to 0, stack buckets from bottom of panel upward
		C_BasePlayer *pPlayer = C_BasePlayer::GetLocalPlayer();
		if ( !pPlayer || !pPlayer->IsAlive() )
			return;

		C_BaseCombatWeapon *pActive = pPlayer->GetActiveWeapon();
		const float flElapsed = gpGlobals->curtime - m_flSelectionTime;
		float flAlphaFrac = 1.0f;
		if ( flElapsed > m_flSelectionTimeout )
		{
			flAlphaFrac = clamp( 1.0f - ( flElapsed - m_flSelectionTimeout ) / 1.5f, 0.0f, 1.0f );
		}
		if ( flAlphaFrac <= 0.01f )
			return;

		int nBottomY = GetTall();
		const int nPanelWide = GetWide();
		const int nFontTall = vgui::surface()->GetFontTall( m_hFont );

		for ( int nSlot = 3; nSlot >= 0; --nSlot )
		{
			CUtlVector<C_WeaponINSBase *> slotWeapons;
			bool bSlotActive = false;

			for ( int i = 0; i < MAX_WEAPONS; ++i )
			{
				C_WeaponINSBase *pWpn = dynamic_cast<C_WeaponINSBase *>( pPlayer->GetWeapon( i ) );
				if ( !pWpn )
					continue;
				if ( INS2_GetWeaponSlotIndex( pWpn ) == nSlot )
				{
					slotWeapons.AddToTail( pWpn );
					if ( pWpn == pActive )
						bSlotActive = true;
				}
			}

			if ( slotWeapons.Count() == 0 )
				continue;

			const int nBucketW = bSlotActive ? m_iBucketWidthS : m_iBucketWidth;
			const int nItemGap = bSlotActive ? m_iBucketItemGapS : m_iBucketItemGap;
			const int nBucketH = nFontTall * slotWeapons.Count() + nItemGap * ( slotWeapons.Count() - 1 ) + 2 * m_iBucketVerticalPadding;
			const int nTopY = nBottomY - nBucketH;
			const int nLeftX = nPanelWide - nBucketW;

			Color bgCol = bSlotActive ? s_InsBlack : s_InsBlack75;
			bgCol[3] = static_cast<unsigned char>( bgCol[3] * flAlphaFrac );
			if ( m_iBgTexture >= 0 && vgui::surface()->IsTextureIDValid( m_iBgTexture ) )
			{
				vgui::surface()->DrawSetColor( bgCol );
				vgui::surface()->DrawSetTexture( m_iBgTexture );
				vgui::surface()->DrawTexturedRect( nLeftX, nTopY, nLeftX + nBucketW, nTopY + nBucketH );
			}

			// Slot number / binding (C:0x18035c140)
			wchar_t szSlot[16];
			V_snwprintf( szSlot, ARRAYSIZE( szSlot ), L"%i", nSlot + 1 );
			int nNumW = 0, nNumH = 0;
			vgui::surface()->GetTextSize( m_hFontNumbers, szSlot, nNumW, nNumH );
			Color numCol = bSlotActive ? s_InsWhite : s_InsWhite50;
			numCol[3] = static_cast<unsigned char>( numCol[3] * flAlphaFrac );
			vgui::surface()->DrawSetTextFont( m_hFontNumbers );
			vgui::surface()->DrawSetTextColor( numCol );
			vgui::surface()->DrawSetTextPos( nLeftX + nBucketW - m_iBucketNumbersIndent - nNumW, nTopY + ( nBucketH - nNumH ) / 2 );
			vgui::surface()->DrawPrintText( szSlot, V_wcslen( szSlot ) );

			// Weapon names in bucket
			int nCurY = nTopY + m_iBucketVerticalPadding;
			for ( int j = 0; j < slotWeapons.Count(); ++j )
			{
				C_WeaponINSBase *pWpn = slotWeapons[j];
				const bool bIsActive = ( pWpn == pActive );
				const INSWeaponDef_t *pDef = pWpn->GetINSInstance().pDef;
				const char *pszPrint = ( pDef && !pDef->printName.IsEmpty() ) ? pDef->printName.Get() : pWpn->GetClassname();

				wchar_t szName[64];
				const wchar_t *pLoc = g_pVGuiLocalize ? g_pVGuiLocalize->Find( pszPrint ) : NULL;
				if ( pLoc && pLoc[0] )
				{
					V_wcsncpy( szName, pLoc, sizeof( szName ) );
				}
				else
				{
					g_pVGuiLocalize->ConvertANSIToUnicode( pszPrint, szName, sizeof( szName ) );
				}

				Color textCol = bIsActive ? s_InsWhite : s_InsWhite50;
				textCol[3] = static_cast<unsigned char>( textCol[3] * flAlphaFrac );
				const int nSlotIndent = bSlotActive ? m_iSlotActiveIndent : m_iSlotInactiveIndent;
				const int nItemIndent = bIsActive ? m_iBucketItemActiveIndent : m_iBucketItemInactiveIndent;

				vgui::surface()->DrawSetTextFont( m_hFont );
				vgui::surface()->DrawSetTextColor( textCol );
				vgui::surface()->DrawSetTextPos( nLeftX + nSlotIndent + nItemIndent, nCurY );
				vgui::surface()->DrawPrintText( szName, V_wcslen( szName ) );
				nCurY += nFontTall + nItemGap;
			}

			nBottomY = nTopY - m_iBucketGap;
		}
	}

private:
	int m_iBgTexture;
	float m_flSelectionTime;
	EHANDLE m_hLastActiveWeapon;
	vgui::HFont m_hFont;
	vgui::HFont m_hFontNumbers;

	// INS2 vpk:scripts/hudlayout.res HudWeaponSelection defaults
	CPanelAnimationVar( float, m_flSelectionTimeout, "SelectionTimeout", "1.0" );
	CPanelAnimationVarAliasType( int, m_iBucketGap, "BucketGap", "-21", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iBucketWidth, "BucketWidth", "180", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iBucketWidthS, "BucketWidth_S", "210", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iBucketItemGap, "BucketItemGap", "2", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iBucketItemGapS, "BucketItemGap_S", "2", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iBucketItemActiveIndent, "BucketItemActiveIndent", "0", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iBucketItemInactiveIndent, "BucketItemInactiveIndent", "5", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iBucketNumbersIndent, "BucketNumbersIndent", "30", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iBucketVerticalPadding, "BucketVerticalPadding", "21", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iSlotActiveIndent, "SlotActiveIndent", "30", "proportional_int" );
	CPanelAnimationVarAliasType( int, m_iSlotInactiveIndent, "SlotInactiveIndent", "21", "proportional_int" );
};

DECLARE_HUDELEMENT( CINS2HudWeaponSelection );

//=============================================================================
// 4. CINS2HudDamageIndicator (ported from CHudDamageIndicator, C:0x18032cb90)
//    Hooks L4D2's "Damage" usermessage (7-bit dmg, 11-bit inflictor entindex)
//    and renders INS2's directional damage arc using vgui/damageindicator
//    with cl_hud_damageindicator_{alpha 0.5, scale 0.7, time 1.0}.
//    Layout from vpk:scripts/hudlayout.res (width 80, height 40, radius 120).
//=============================================================================
class CINS2HudDamageIndicator : public CHudElement, public vgui::Panel
{
	DECLARE_CLASS_SIMPLE( CINS2HudDamageIndicator, vgui::Panel );

public:
	CINS2HudDamageIndicator( const char *pElementName )
		: CHudElement( pElementName )
		, BaseClass( g_pClientMode->GetViewport(), "INS2HudDamageIndicator" )
	{
		SetHiddenBits( HIDEHUD_PLAYERDEAD );
		SetPaintBackgroundEnabled( false );
		m_Material.Init( "vgui/damageindicator", TEXTURE_GROUP_VGUI );
	}

	virtual void Init() OVERRIDE;

	virtual void Reset() OVERRIDE
	{
		// C:0x18032ed50
		m_Records.Purge();
	}

	virtual bool ShouldDraw() OVERRIDE
	{
		// C:0x18032edc0
		if ( !INS2_IsLocalPlayerINSControlled() )
			return false;
		return CHudElement::ShouldDraw() && m_Records.Count() > 0;
	}

	void MsgFunc_Damage( bf_read &msg )
	{
		if ( !INS2_IsLocalPlayerINSControlled() )
			return;

		// L4D2 server "Damage" usermessage wire format (terrorplayer_damage.cpp:668-671):
		//   7-bit unsigned damage, 11-bit unsigned inflictor entindex.
		const int nDamage = msg.ReadUBitLong( 7 );
		const int nInflictorIndex = msg.ReadUBitLong( 11 );
		C_BaseEntity *pInflictor = cl_entitylist ? cl_entitylist->GetEnt( nInflictorIndex ) : NULL;

		DamageRecord_t rec;
		rec.nDamage = MIN( nDamage, static_cast<int>( m_flMaximumDamage ) );
		rec.flStartTime = gpGlobals->curtime;
		rec.flEndTime = gpGlobals->curtime + MAX( cl_hud_damageindicator_time.GetFloat(), 0.1f );
		rec.vecOrigin = pInflictor ? pInflictor->WorldSpaceCenter() : MainViewOrigin();
		m_Records.AddToTail( rec );
	}

protected:
	virtual void ApplySchemeSettings( vgui::IScheme *pScheme ) OVERRIDE
	{
		BaseClass::ApplySchemeSettings( pScheme );
		SetPaintBackgroundEnabled( false );
		SetPaintBorderEnabled( false );
		SetBounds( 0, 0, ScreenWidth(), ScreenHeight() );
	}

	virtual void Paint() OVERRIDE
	{
		// C:0x18032e840
		const float flScale = cl_hud_damageindicator_scale.GetFloat();
		const float flAlphaScale = cl_hud_damageindicator_alpha.GetFloat();

		for ( int i = m_Records.Count() - 1; i >= 0; --i )
		{
			const DamageRecord_t &r = m_Records[i];
			if ( r.flEndTime <= gpGlobals->curtime )
			{
				m_Records.Remove( i );
				continue;
			}

			const float flDmg = clamp( static_cast<float>( r.nDamage ), 0.0f, m_flMaximumDamage );
			const float flFracDmg = ( m_flMaximumDamage > 0.0f ) ? ( flDmg / m_flMaximumDamage ) : 1.0f;

			const float flMinW = m_flMinimumWidth * flScale;
			const float flMaxW = m_flMaximumWidth * flScale;
			const float flMinH = m_flMinimumHeight * flScale;
			const float flMaxH = m_flMaximumHeight * flScale;
			const int nHalfW = static_cast<int>( ( flMinW + ( flMaxW - flMinW ) * flFracDmg ) * 0.5f );
			const int nHalfH = static_cast<int>( ( flMinH + ( flMaxH - flMinH ) * flFracDmg ) * 0.5f );

			const float flElapsed = gpGlobals->curtime - r.flStartTime;
			const float flDuration = MAX( r.flEndTime - r.flStartTime, 0.001f );
			const float flLifeFrac = flElapsed / flDuration;

			float flAlpha = 1.0f;
			if ( flLifeFrac > m_flFadeOutPercentage )
			{
				flAlpha = ( m_flFadeOutPercentage >= 1.0f )
					? 0.0f
					: ( 1.0f - ( flLifeFrac - m_flFadeOutPercentage ) / ( 1.0f - m_flFadeOutPercentage ) );
			}

			const float flRadius = m_flEndRadius * flScale;
			float flX = 0.0f, flY = 0.0f, flAngle = 0.0f;
			GetIndicatorPosition( r.vecOrigin, flRadius, flX, flY, flAngle );

			DrawIndicator(
				static_cast<int>( flX - nHalfW ),
				static_cast<int>( flY - nHalfH ),
				static_cast<int>( flX + nHalfW ),
				static_cast<int>( flY + nHalfH ),
				clamp( flAlpha * flAlphaScale, 0.0f, 1.0f ),
				flAngle );
		}
	}

private:
	struct DamageRecord_t
	{
		int nDamage;
		float flStartTime;
		float flEndTime;
		Vector vecOrigin;
	};

	void GetIndicatorPosition( const Vector &vecOrigin, float flRadius, float &flX, float &flY, float &flAngle ) const
	{
		// C:0x18032d4e0
		Vector vecForward, vecRight, vecUp;
		AngleVectors( MainViewAngles(), &vecForward, &vecRight, &vecUp );

		Vector vecDelta = vecOrigin - MainViewOrigin();
		VectorNormalize( vecDelta );

		const float flDotRight = DotProduct( vecDelta, -vecRight );
		const float flDotFwd = DotProduct( vecDelta, vecForward );

		flAngle = RAD2DEG( atan2f( flDotRight * flRadius, flDotFwd * flRadius ) );
		const float flRad = DEG2RAD( -flAngle );
		flX = static_cast<float>( ScreenWidth() / 2 ) + sinf( flRad ) * flRadius;
		flY = static_cast<float>( ScreenHeight() / 2 ) - cosf( flRad ) * flRadius;
	}

	void DrawIndicator( int x0, int y0, int x1, int y1, float flAlpha, float flAngle )
	{
		// C:0x18032cf30
		const float flRad = DEG2RAD( -flAngle );
		const float flCos = cosf( flRad );
		const float flSin = sinf( flRad );
		const float flWide = static_cast<float>( x1 - x0 );
		const float flTall = static_cast<float>( y1 - y0 );

		const float flLeft = ( flCos * ( flWide * -0.5f ) + ( flWide * 0.5f + x0 ) ) + ( -flSin * ( flTall * -0.5f ) );
		const float flTop = ( flSin * ( flWide * -0.5f ) + ( flTall * 0.5f + y0 ) ) + ( flCos * ( flTall * -0.5f ) );
		const float flRight = flCos * flWide + flLeft;
		const float flLower = flSin * flWide + flTop;

		const float pos[4][2] = {
			{ flLeft, flTop },
			{ flRight, flLower },
			{ -flSin * flTall + flRight, flCos * flTall + flLower },
			{ -flSin * flTall + flLeft, flCos * flTall + flTop },
		};
		const float uv[4][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };

		CMatRenderContextPtr pRenderContext( materials );
		IMesh *pMesh = pRenderContext->GetDynamicMesh( true, NULL, NULL, m_Material );
		CMeshBuilder meshBuilder;
		meshBuilder.Begin( pMesh, MATERIAL_QUADS, 1 );
		const unsigned char ucAlpha = static_cast<unsigned char>( clamp( flAlpha * 255.0f, 0.0f, 255.0f ) );
		const float flZ = vgui::surface()->GetZPos();
		for ( int i = 0; i < 4; ++i )
		{
			meshBuilder.Color4ub( 255, 255, 255, ucAlpha );
			meshBuilder.TexCoord2f( 0, uv[i][0], uv[i][1] );
			meshBuilder.Position3f( pos[i][0], pos[i][1], flZ );
			meshBuilder.AdvanceVertex();
		}
		meshBuilder.End();
		pMesh->Draw();
	}

	CUtlVector<DamageRecord_t> m_Records;
	CMaterialReference m_Material;

	// INS2 vpk:scripts/hudlayout.res HudDamageIndicator defaults
	CPanelAnimationVarAliasType( float, m_flMinimumWidth, "MinimumWidth", "80", "proportional_float" );
	CPanelAnimationVarAliasType( float, m_flMaximumWidth, "MaximumWidth", "80", "proportional_float" );
	CPanelAnimationVarAliasType( float, m_flMinimumHeight, "MinimumHeight", "40", "proportional_float" );
	CPanelAnimationVarAliasType( float, m_flMaximumHeight, "MaximumHeight", "40", "proportional_float" );
	CPanelAnimationVarAliasType( float, m_flStartRadius, "StartRadius", "120", "proportional_float" );
	CPanelAnimationVarAliasType( float, m_flEndRadius, "EndRadius", "120", "proportional_float" );
	CPanelAnimationVar( float, m_flMaximumDamage, "MaximumDamage", "100" );
	CPanelAnimationVar( float, m_flFadeOutPercentage, "FadeOutPercentage", "0.7" );
};

DECLARE_HUDELEMENT( CINS2HudDamageIndicator );
DECLARE_HUD_MESSAGE( CINS2HudDamageIndicator, Damage );

void CINS2HudDamageIndicator::Init()
{
	HOOK_HUD_MESSAGE( CINS2HudDamageIndicator, Damage );
	Reset();
}

//=============================================================================
// 5. CINS2HudSquad: L4I2 minimal player HUD (Deviation, user request 2026-11-28; replaces the
//    L4D2 CHudTeamDisplay / CHudLocalPlayerDisplay). Bottom-left quarter ellipse over the
//    blurred small render target (_rt_SmallFB0); teammates as name + health line, the local
//    player as a larger name + health line + stamina line. The right side keeps the INS2 HUD.
//    Geometry from the user's mock-up (fractions of the screen height).
//=============================================================================
extern void INS2_PrepareHudBlur();

// Blur for the HUD backdrops: once per frame (the squad HUD and the minimap share it). Returns the
// texture-coordinate scale per screen pixel into _rt_SmallFB0 (the blur fills its top-left
// quarter-size rectangle), or false without the targets.
static bool INS2_HudPrepareBlur( Vector2D &vecUVScale )
{
	ITexture *pSmall = materials->FindTexture( "_rt_SmallFB0", TEXTURE_GROUP_RENDER_TARGET );
	ITexture *pFull = materials->FindTexture( "_rt_FullFrameFB", TEXTURE_GROUP_RENDER_TARGET );
	if ( !pSmall || pSmall->IsError() || !pFull || pFull->IsError() )
		return false;
	static int s_nBlurFrame = -1;
	if ( s_nBlurFrame != gpGlobals->framecount )
	{
		s_nBlurFrame = gpGlobals->framecount;
		CMatRenderContextPtr pRenderContext( materials );
		// The blur passes replace the view / projection matrices vgui draws with.
		pRenderContext->MatrixMode( MATERIAL_PROJECTION );
		pRenderContext->PushMatrix();
		pRenderContext->MatrixMode( MATERIAL_VIEW );
		pRenderContext->PushMatrix();
		pRenderContext->MatrixMode( MATERIAL_MODEL );
		pRenderContext->PushMatrix();
		INS2_PrepareHudBlur();
		pRenderContext->MatrixMode( MATERIAL_PROJECTION );
		pRenderContext->PopMatrix();
		pRenderContext->MatrixMode( MATERIAL_VIEW );
		pRenderContext->PopMatrix();
		pRenderContext->MatrixMode( MATERIAL_MODEL );
		pRenderContext->PopMatrix();
	}
	vecUVScale.Init( (float)( pFull->GetActualWidth() / 4 ) / (float)pSmall->GetActualWidth() / (float)ScreenWidth(),
		(float)( pFull->GetActualHeight() / 4 ) / (float)pSmall->GetActualHeight() / (float)ScreenHeight() );
	return true;
}

static void INS2_InitHudBlurMaterial( CMaterialReference &material, const char *pszName )
{
	KeyValues *pMaterial = new KeyValues( "UnlitGeneric" );
	pMaterial->SetString( "$basetexture", "_rt_SmallFB0" );
	pMaterial->SetInt( "$ignorez", 1 );
	pMaterial->SetInt( "$nocull", 1 );
	pMaterial->SetInt( "$nofog", 1 );
	pMaterial->SetInt( "$vertexcolor", 1 );
	pMaterial->SetInt( "$vertexalpha", 1 );
	pMaterial->SetInt( "$translucent", 1 );
	// As the transition backdrop (CTransitionStatsPanel): no conversion of the target's values.
	pMaterial->SetInt( "$linearwrite", 1 );
	pMaterial->SetInt( "$gammacolorread", 1 );
	material.Init( pszName, pMaterial );
}

class CINS2HudSquad : public CHudElement, public vgui::Panel
{
	DECLARE_CLASS_SIMPLE( CINS2HudSquad, vgui::Panel );

public:
	CINS2HudSquad( const char *pElementName )
		: CHudElement( pElementName )
		, BaseClass( g_pClientMode->GetViewport(), "INS2HudSquad" )
		, m_hFontName( vgui::INVALID_FONT )
		, m_hFontLocal( vgui::INVALID_FONT )
	{
		SetHiddenBits( HIDEHUD_MISCSTATUS );
		SetPaintBackgroundEnabled( false );
		SetProportional( true );
		INS2_InitHudBlurMaterial( m_BlurMaterial, "__l4i2/hud_squad_blur" );
	}

	virtual bool ShouldDraw() OVERRIDE
	{
		C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
		static ConVarRef s_menu( "gameui_ingame_menu_active" );
		if ( !pLocal || pLocal->GetTeamNumber() != TEAM_SURVIVOR || s_menu.GetInt() )
			return false;
		return CHudElement::ShouldDraw();
	}

protected:
	virtual void ApplySchemeSettings( vgui::IScheme *pScheme ) OVERRIDE
	{
		BaseClass::ApplySchemeSettings( pScheme );
		SetPaintBackgroundEnabled( false );
		SetBounds( 0, 0, ScreenWidth(), ScreenHeight() );
		m_hFontName = pScheme->GetFont( "PlayerDisplayName", true );
		m_hFontLocal = pScheme->GetFont( "DefaultLarge", true );
	}

	virtual void Paint() OVERRIDE
	{
		C_TerrorPlayer *pLocal = ToTerrorPlayer( C_BasePlayer::GetLocalPlayer() );
		if ( !pLocal || !g_PR )
			return;
		const float flH = (float)ScreenHeight();
		PaintBackdrop( (float)ScreenWidth(), flH );

		const int x = (int)( 0.035f * flH );
		const int nGap = MAX( 1, (int)( 0.004f * flH ) );
		// Local block, bottom-up: the stamina line ends on the INS2 HUD's bottom edge (user
		// request: aligned with the right side), then the health line, then the name just above.
		const int nStaminaTall = MAX( 2, (int)( 0.004f * flH ) );
		const int nHealthTall = MAX( 4, (int)( 0.010f * flH ) );
		const int nStaminaY = (int)( 0.958f * flH ) - nStaminaTall;
		const int nHealthY = nStaminaY - nGap - nHealthTall;
		const int nLocalNameY = nHealthY - nGap - vgui::surface()->GetFontTall( m_hFontLocal );
		const int nLocalWide = (int)( 0.33f * flH );
		const bool bLocalAlive = PaintPlayer( pLocal->entindex(), m_hFontLocal, x, nLocalNameY, nHealthY, nLocalWide, nHealthTall );
		const CINSPlayerShared *pShared = INS2_GetPlayerShared( pLocal );
		const float flMaxStamina = pShared ? pShared->GetMaxStamina() : 0.0f;
		const float flStamina = ( bLocalAlive && flMaxStamina > 0.0f ) ? clamp( pShared->GetStamina() / flMaxStamina, 0.0f, 1.0f ) : 0.0f;
		PaintLine( x, nStaminaY, nLocalWide, nStaminaTall, flStamina, s_StaminaColor );

		// Teammates above, nearest first.
		const int nNameTall = vgui::surface()->GetFontTall( m_hFontName );
		const int nLineTall = MAX( 2, (int)( 0.003f * flH ) );
		const int nRowTall = nNameTall + nGap + nLineTall + (int)( 0.014f * flH );
		int nRowBottom = nLocalNameY - (int)( 0.012f * flH );
		for ( int i = 1, nRows = 0; i <= MAX_PLAYERS && nRows < 4; ++i )
		{
			if ( i == pLocal->entindex() || !g_PR->IsConnected( i ) || g_PR->GetTeam( i ) != TEAM_SURVIVOR )
				continue;
			const int nLineY = nRowBottom - nLineTall;
			PaintPlayer( i, m_hFontName, x, nLineY - nGap - nNameTall, nLineY, (int)( 0.22f * flH ), nLineTall );
			nRowBottom -= nRowTall;
			++nRows;
		}
	}

private:
	// Quarter ellipse around the bottom-left corner (the user's mock-up, made compact); the
	// outer band fades the blur out.
	void PaintBackdrop( float flW, float flH )
	{
		Vector2D vecUVScale;
		if ( !INS2_HudPrepareBlur( vecUVScale ) )
			return;
		CMatRenderContextPtr pRenderContext( materials );
		const float flUScale = vecUVScale.x, flVScale = vecUVScale.y;
		const float flRx = 0.54f * flH, flRy = 0.42f * flH, flFade = 0.20f * flH;
		const int nSegments = 32;
		const float flZ = vgui::surface()->GetZPos();
		IMesh *pMesh = pRenderContext->GetDynamicMesh( true, NULL, NULL, m_BlurMaterial );
		CMeshBuilder meshBuilder;
		meshBuilder.Begin( pMesh, MATERIAL_TRIANGLES, nSegments * 3 );
		for ( int i = 0; i < nSegments; ++i )
		{
			// Inner (opaque) and outer (transparent) arc points of this segment.
			float inner[2][2], outer[2][2];
			for ( int k = 0; k < 2; ++k )
			{
				const float flAngle = ( M_PI_F * 0.5f ) * (float)( i + k ) / (float)nSegments;
				const float c = cosf( flAngle ), s = sinf( flAngle );
				inner[k][0] = ( flRx - flFade ) * c;
				inner[k][1] = flH - ( flRy - flFade ) * s;
				outer[k][0] = flRx * c;
				outer[k][1] = flH - flRy * s;
			}
			const float tris[3][3][3] = {
				{ { 0.0f, flH, 255.0f }, { inner[0][0], inner[0][1], 255.0f }, { inner[1][0], inner[1][1], 255.0f } },
				{ { inner[0][0], inner[0][1], 255.0f }, { outer[0][0], outer[0][1], 0.0f }, { outer[1][0], outer[1][1], 0.0f } },
				{ { inner[0][0], inner[0][1], 255.0f }, { outer[1][0], outer[1][1], 0.0f }, { inner[1][0], inner[1][1], 255.0f } },
			};
			for ( int t = 0; t < 3; ++t )
			{
				for ( int v = 0; v < 3; ++v )
				{
					meshBuilder.Color4ub( 150, 150, 150, (unsigned char)tris[t][v][2] );
					meshBuilder.TexCoord2f( 0, tris[t][v][0] * flUScale, tris[t][v][1] * flVScale );
					meshBuilder.Position3f( tris[t][v][0], tris[t][v][1], flZ );
					meshBuilder.AdvanceVertex();
				}
			}
		}
		meshBuilder.End();
		pMesh->Draw();
	}

	// Name and health line; returns whether the player is alive.
	bool PaintPlayer( int nIndex, vgui::HFont hFont, int x, int nNameY, int nLineY, int nLineWide, int nLineTall )
	{
		wchar_t szName[MAX_PLAYER_NAME_LENGTH];
		C_TerrorPlayer *pPlayer = ToTerrorPlayer( UTIL_PlayerByIndex( nIndex ) );
		const wchar_t *pszName = NULL;
		if ( pPlayer && g_PR->IsFakePlayer( nIndex ) )
			pszName = g_pVGuiLocalize->Find( GetTerrorSurvivorDisplayNameToken( pPlayer->GetSurvivorCharacter() ) );
		if ( !pszName )
		{
			g_pVGuiLocalize->ConvertANSIToUnicode( g_PR->GetPlayerName( nIndex ), szName, sizeof( szName ) );
			pszName = szName;
		}
		const bool bAlive = g_PR->IsAlive( nIndex );
		vgui::surface()->DrawSetTextFont( hFont );
		vgui::surface()->DrawSetTextColor( bAlive ? s_InsWhite : s_InsWhite50 );
		vgui::surface()->DrawSetTextPos( x, nNameY );
		vgui::surface()->DrawPrintText( pszName, V_wcslen( pszName ) );

		C_TerrorPlayerResource *pResource = dynamic_cast<C_TerrorPlayerResource *>( g_PR );
		const int nMaxHealth = MAX( pResource ? pResource->GetMaxHealth( nIndex ) : 100, 1 );
		const float flHealth = bAlive ? clamp( (float)g_PR->GetHealth( nIndex ) / (float)nMaxHealth, 0.0f, 1.0f ) : 0.0f;
		PaintLine( x, nLineY, nLineWide, nLineTall, flHealth, s_InsWhite );
		return bAlive;
	}

	static void PaintLine( int x, int y, int nWide, int nTall, float flFrac, const Color &color )
	{
		const int nFill = (int)( nWide * flFrac + 0.5f );
		vgui::surface()->DrawSetColor( color );
		vgui::surface()->DrawFilledRect( x, y, x + nFill, y + nTall );
		vgui::surface()->DrawSetColor( Color( color.r(), color.g(), color.b(), 48 ) );
		vgui::surface()->DrawFilledRect( x + nFill, y, x + nWide, y + nTall );
	}

	// Stamina line colour (user request): amber, apart from the white health lines.
	static const Color s_StaminaColor;

	CMaterialReference m_BlurMaterial;
	vgui::HFont m_hFontName;
	vgui::HFont m_hFontLocal;
};

const Color CINS2HudSquad::s_StaminaColor( 232, 176, 64, 255 );
DECLARE_HUDELEMENT( CINS2HudSquad );

//=============================================================================
// 6. CINS2HudMinimap: L4I2 minimap (Deviation, user request 2026-11-28 + follow-ups). Top-left
//    square drawn from the map's navigation mesh (maps/<map>.nav, read on the client), rotated
//    with the view (heading up), over the blurred backdrop of the squad HUD. The current floor
//    is drawn solid with a light outline and slope shading (light from the map's top-left);
//    lower floors faint underneath; upper floors left out. Teammates are dots, the player an
//    arrow in the centre, north a triangle at the rim. 600 units to the edge outdoors, 300
//    indoors. Drawn at 1x into _rt_L4I2Minimap and anti-aliased by SMAA 1x (L4I2_SMAA compute).
//=============================================================================
// SMAA lookup tables: areaTex RG8 160x560, searchTex R8 64x16, uploaded as BGRA8888 procedural
// textures (R, G in the red and green channels).

class CINS2SmaaTableRegenerator : public ITextureRegenerator
{
public:
	CINS2SmaaTableRegenerator( const unsigned char *pBytes, int nWidth, int nHeight, int nChannels )
		: m_pBytes( pBytes ), m_nWidth( nWidth ), m_nHeight( nHeight ), m_nChannels( nChannels ) {}
	virtual void RegenerateTextureBits( ITexture *pTexture, IVTFTexture *pVTFTexture, Rect_t *pRect ) OVERRIDE
	{
		unsigned char *pDst = pVTFTexture->ImageData( 0, 0, 0 );
		if ( !pDst || pVTFTexture->Width() != m_nWidth || pVTFTexture->Height() != m_nHeight )
			return;
		for ( int i = 0; i < m_nWidth * m_nHeight; ++i )
		{
			const unsigned char *pSrc = m_pBytes + i * m_nChannels;
			pDst[i * 4 + 0] = 0;                                    // B
			pDst[i * 4 + 1] = m_nChannels > 1 ? pSrc[1] : 0;         // G
			pDst[i * 4 + 2] = pSrc[0];                              // R
			pDst[i * 4 + 3] = 255;                                  // A
		}
	}
	virtual void Release() OVERRIDE {}

private:
	const unsigned char *m_pBytes;
	int m_nWidth, m_nHeight, m_nChannels;
};
static CINS2SmaaTableRegenerator s_SmaaAreaRegenerator( areaTexBytes, AREATEX_WIDTH, AREATEX_HEIGHT, 2 );
static CINS2SmaaTableRegenerator s_SmaaSearchRegenerator( searchTexBytes, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1 );

struct INS2MinimapArea_t
{
	Vector2D lo, hi;
	float z[4]; // (lo.x, lo.y), (hi.x, lo.y), (hi.x, hi.y), (lo.x, hi.y)
	float zCenter;
};

// Reads the area rectangles of an L4D2 nav file (server nav_file.cpp CNavMesh::Load /
// CNavArea::Load / TerrorNavArea::Load layout: versions 15 / 16, sub-versions 0 / 13 / 14).
static bool INS2_LoadMinimapAreas( const char *pszFile, CUtlVector< INS2MinimapArea_t > &areas )
{
	areas.RemoveAll();
	CUtlBuffer buf;
	if ( !filesystem->ReadFile( pszFile, "GAME", buf ) )
		return false;
	if ( buf.GetUnsignedInt() != 0xFEEDFACE )
		return false;
	const unsigned int nVersion = buf.GetUnsignedInt();
	const unsigned int nSubVersion = buf.GetUnsignedInt();
	if ( nVersion < 15 || nVersion > 16 )
		return false;
	buf.GetUnsignedInt(); // bsp size
	buf.GetUnsignedChar(); // analyzed
	// Place directory: length-prefixed names, then the unnamed-areas byte.
	const int nPlaces = buf.GetUnsignedShort();
	for ( int i = 0; i < nPlaces && buf.IsValid(); ++i )
		buf.SeekGet( CUtlBuffer::SEEK_CURRENT, buf.GetUnsignedShort() );
	buf.GetUnsignedChar();
	if ( nSubVersion != 0 )
	{
		// Terror population: a NUL-terminated name, then length-prefixed names.
		while ( buf.IsValid() && buf.GetBytesRemaining() > 0 && buf.GetChar() != 0 )
			;
		const int nPopulations = buf.GetUnsignedShort();
		for ( int i = 0; i < nPopulations && buf.IsValid(); ++i )
			buf.SeekGet( CUtlBuffer::SEEK_CURRENT, buf.GetUnsignedShort() );
	}
	const unsigned int nAreas = buf.GetUnsignedInt();
	if ( !buf.IsValid() || nAreas > 100000 )
		return false;
	areas.EnsureCapacity( nAreas );
	for ( unsigned int a = 0; a < nAreas && buf.IsValid(); ++a )
	{
		buf.GetUnsignedInt(); // id
		buf.GetInt(); // attributes
		float nw[3], se[3];
		buf.Get( nw, sizeof( nw ) );
		buf.Get( se, sizeof( se ) );
		const float flNeZ = buf.GetFloat();
		const float flSwZ = buf.GetFloat();
		for ( int d = 0; d < 4; ++d ) // connections
			buf.SeekGet( CUtlBuffer::SEEK_CURRENT, 4 * buf.GetUnsignedInt() );
		buf.SeekGet( CUtlBuffer::SEEK_CURRENT, 17 * buf.GetUnsignedChar() ); // hiding spots
		const unsigned int nEncounters = buf.GetUnsignedInt();
		for ( unsigned int e = 0; e < nEncounters && buf.IsValid(); ++e )
		{
			buf.SeekGet( CUtlBuffer::SEEK_CURRENT, 10 );
			buf.SeekGet( CUtlBuffer::SEEK_CURRENT, 5 * buf.GetUnsignedChar() );
		}
		buf.GetUnsignedShort(); // place
		for ( int d = 0; d < 2; ++d ) // ladders
			buf.SeekGet( CUtlBuffer::SEEK_CURRENT, 4 * buf.GetUnsignedInt() );
		buf.SeekGet( CUtlBuffer::SEEK_CURRENT, 2 * 4 + 4 * 4 ); // earliest occupy times, light
		if ( nSubVersion == 0 )
		{
			if ( nVersion >= 16 )
			{
				buf.SeekGet( CUtlBuffer::SEEK_CURRENT, 5 * buf.GetUnsignedInt() );
				buf.GetUnsignedInt();
			}
		}
		else
		{
			buf.GetUnsignedInt(); // spawn attributes
			buf.GetUnsignedShort(); // population
			buf.SeekGet( CUtlBuffer::SEEK_CURRENT, 5 * buf.GetUnsignedInt() );
			buf.GetUnsignedInt();
		}
		INS2MinimapArea_t &area = areas[areas.AddToTail()];
		area.lo.Init( MIN( nw[0], se[0] ), MIN( nw[1], se[1] ) );
		area.hi.Init( MAX( nw[0], se[0] ), MAX( nw[1], se[1] ) );
		area.z[0] = nw[2];
		area.z[1] = flNeZ;
		area.z[2] = se[2];
		area.z[3] = flSwZ;
		area.zCenter = ( nw[2] + se[2] ) * 0.5f;
	}
	if ( !buf.IsValid() )
	{
		areas.RemoveAll();
		return false;
	}
	return true;
}

class CINS2HudMinimap : public CHudElement, public vgui::Panel
{
	DECLARE_CLASS_SIMPLE( CINS2HudMinimap, vgui::Panel );

	struct Poly_t
	{
		Vector2D v[12];
		int n;
		Color color;
	};

public:
	CINS2HudMinimap( const char *pElementName )
		: CHudElement( pElementName )
		, BaseClass( g_pClientMode->GetViewport(), "INS2HudMinimap" )
		, m_flRange( 600.0f )
		, m_flNextIndoorCheck( 0.0f )
		, m_bIndoors( false )
	{
		SetHiddenBits( HIDEHUD_MISCSTATUS );
		SetPaintBackgroundEnabled( false );
		SetProportional( true );
		INS2_InitHudBlurMaterial( m_BlurMaterial, "__l4i2/hud_minimap_blur" );

		KeyValues *pLayer = new KeyValues( "UnlitGeneric" );
		pLayer->SetString( "$basetexture", "vgui/white" );
		pLayer->SetInt( "$ignorez", 1 );
		pLayer->SetInt( "$nocull", 1 );
		pLayer->SetInt( "$nofog", 1 );
		pLayer->SetInt( "$vertexcolor", 1 );
		pLayer->SetInt( "$vertexalpha", 1 );
		pLayer->SetInt( "$translucent", 1 );
		pLayer->SetInt( "$linearwrite", 1 );
		pLayer->SetInt( "$gammacolorread", 1 );
		m_LayerMaterial.Init( "__l4i2/hud_minimap_layer", pLayer );

		// SMAA lookup tables, then the three SMAA passes over _rt_L4I2Minimap.
		const int nTableFlags = TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT | TEXTUREFLAGS_NOMIP | TEXTUREFLAGS_NOLOD |
			TEXTUREFLAGS_PROCEDURAL | TEXTUREFLAGS_SINGLECOPY;
		m_SmaaArea.InitProceduralTexture( "_rt_L4I2SmaaArea", TEXTURE_GROUP_OTHER, AREATEX_WIDTH, AREATEX_HEIGHT, IMAGE_FORMAT_BGRA8888, nTableFlags );
		m_SmaaArea->SetTextureRegenerator( &s_SmaaAreaRegenerator );
		m_SmaaArea->Download();
		m_SmaaSearch.InitProceduralTexture( "_rt_L4I2SmaaSearch", TEXTURE_GROUP_OTHER, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, IMAGE_FORMAT_BGRA8888, nTableFlags );
		m_SmaaSearch->SetTextureRegenerator( &s_SmaaSearchRegenerator );
		m_SmaaSearch->Download();
		static const char *s_pszPassTextures[3][4] = {
			{ "_rt_L4I2Minimap", "", "", "_rt_L4I2MinimapEdges" },
			{ "_rt_L4I2MinimapEdges", "_rt_L4I2SmaaArea", "_rt_L4I2SmaaSearch", "_rt_L4I2MinimapWeights" },
			{ "_rt_L4I2Minimap", "_rt_L4I2MinimapWeights", "", "_rt_L4I2MinimapAA" } };
		for ( int nPass = 0; nPass < 3; ++nPass )
		{
			KeyValues *pSmaa = new KeyValues( "L4I2_SMAA" );
			pSmaa->SetInt( "$pass", nPass );
			pSmaa->SetString( "$srctexture", s_pszPassTextures[nPass][0] );
			if ( s_pszPassTextures[nPass][1][0] )
				pSmaa->SetString( "$srctexture2", s_pszPassTextures[nPass][1] );
			if ( s_pszPassTextures[nPass][2][0] )
				pSmaa->SetString( "$srctexture3", s_pszPassTextures[nPass][2] );
			pSmaa->SetString( "$dsttexture", s_pszPassTextures[nPass][3] );
			m_SmaaMaterials[nPass].Init( CFmtStr( "__l4i2/hud_minimap_smaa%d", nPass ), pSmaa );
		}

		// Screen composite: screen x uncovered fraction, then + premultiplied colour.
		KeyValues *pModulate = new KeyValues( "Modulate" );
		pModulate->SetString( "$basetexture", "_rt_L4I2MinimapAA" );
		pModulate->SetInt( "$ignorez", 1 );
		pModulate->SetInt( "$nocull", 1 );
		pModulate->SetInt( "$nofog", 1 );
		m_ModulateMaterial.Init( "__l4i2/hud_minimap_modulate", pModulate );
		KeyValues *pAdditive = new KeyValues( "UnlitGeneric" );
		pAdditive->SetString( "$basetexture", "_rt_L4I2MinimapAA" );
		pAdditive->SetInt( "$ignorez", 1 );
		pAdditive->SetInt( "$nocull", 1 );
		pAdditive->SetInt( "$nofog", 1 );
		pAdditive->SetInt( "$additive", 1 );
		pAdditive->SetInt( "$linearwrite", 1 );
		pAdditive->SetInt( "$gammacolorread", 1 );
		m_AdditiveMaterial.Init( "__l4i2/hud_minimap_additive", pAdditive );
	}

	virtual void LevelInit() OVERRIDE
	{
		char szNav[MAX_PATH];
		V_StripExtension( engine->GetLevelName(), szNav, sizeof( szNav ) );
		V_strncat( szNav, ".nav", sizeof( szNav ) );
		if ( !INS2_LoadMinimapAreas( szNav, m_Areas ) )
			DevMsg( "[L4I2] minimap: no navigation areas read from %s\n", szNav );
	}

	virtual void LevelShutdown() OVERRIDE
	{
		DestroyCache();
		m_Areas.RemoveAll();
	}

	virtual ~CINS2HudMinimap()
	{
		DestroyCache();
	}

	virtual bool ShouldDraw() OVERRIDE
	{
		C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
		static ConVarRef s_menu( "gameui_ingame_menu_active" );
		if ( !pLocal || !pLocal->IsAlive() || pLocal->GetTeamNumber() != TEAM_SURVIVOR || s_menu.GetInt() || !m_Areas.Count() )
			return false;
		return CHudElement::ShouldDraw();
	}

protected:
	virtual void ApplySchemeSettings( vgui::IScheme *pScheme ) OVERRIDE
	{
		BaseClass::ApplySchemeSettings( pScheme );
		SetPaintBackgroundEnabled( false );
		const int nMargin = (int)( 0.025f * ScreenHeight() );
		const int nSize = (int)( 0.26f * ScreenHeight() );
		SetBounds( nMargin, nMargin, nSize, nSize );
	}

	virtual void Paint() OVERRIDE
	{
		C_BasePlayer *pLocal = C_BasePlayer::GetLocalPlayer();
		ITexture *pTarget = materials->FindTexture( "_rt_L4I2Minimap", TEXTURE_GROUP_RENDER_TARGET );
		int w, h;
		GetSize( w, h );
		if ( !pLocal || !pTarget || pTarget->IsError() || w <= 0 || h <= 0 || w > kTargetWidth || h > kRegionRows )
			return;

		// Indoors = the sky is not straight above the eyes (a brush-only trace up hits a non-sky
		// surface), checked four times a second; the range eases between the two.
		if ( gpGlobals->curtime >= m_flNextIndoorCheck || gpGlobals->curtime < m_flNextIndoorCheck - 1.0f )
		{
			m_flNextIndoorCheck = gpGlobals->curtime + 0.25f;
			trace_t tr;
			const Vector vecEye = pLocal->EyePosition();
			UTIL_TraceLine( vecEye, vecEye + Vector( 0.0f, 0.0f, 4096.0f ), MASK_SOLID_BRUSHONLY, pLocal, COLLISION_GROUP_NONE, &tr );
			m_bIndoors = tr.fraction < 1.0f && !( tr.surface.flags & SURF_SKY );
		}
		m_flRange = Approach( m_bIndoors ? 300.0f : 600.0f, m_flRange, 900.0f * gpGlobals->frametime );

		// Geometry in target pixels (1x).
		const float flW = (float)w, flH = (float)h;
		const float flScale = ( flW * 0.5f ) / m_flRange;
		const float cx = flW * 0.5f, cy = flH * 0.5f;
		const Vector vecOrigin = pLocal->GetAbsOrigin();
		const float flYaw = DEG2RAD( pLocal->EyeAngles().y );
		const Vector2D vecFwd( cosf( flYaw ), sinf( flYaw ) );
		const Vector2D vecRight( vecFwd.y, -vecFwd.x );
		const float flOutline = MAX( 1.5f, flW / 220.0f ) / flScale; // world units

		// The floor height is the player's own (user request: judge the level by height), with a
		// 48-unit hysteresis so jumps and stair steps keep the floor.
		const float flFloorZ = ( m_bCacheValid && fabsf( vecOrigin.z - m_flCacheFloorZ ) <= 48.0f ) ? m_flCacheFloorZ : vecOrigin.z;

		// The floor classification (areas, colours, outlines in world coordinates) is cached and
		// rebuilt only when the floor height or the outline width (range) changes; per frame the
		// polygons in range are only transformed.
		if ( !m_bCacheValid || flFloorZ != m_flCacheFloorZ || fabsf( flOutline - m_flCacheOutline ) > m_flCacheOutline * 0.05f )
			RebuildCache( flFloorZ, flOutline );
		m_Polys.RemoveAll();

		// Markers on another floor (user request): translucent, larger above, smaller below.
		auto markerLevel = [flFloorZ]( float z, float &flSize, int &nAlpha )
		{
			const float flDz = z - flFloorZ;
			flSize = flDz > 96.0f ? 1.35f : flDz < -64.0f ? 0.7f : 1.0f;
			nAlpha = flSize == 1.0f ? 255 : 120;
		};

		// Teammates: blue dots on a dark ring (user request: markers more visible).
		const float flDot = flW / 36.0f;
		for ( int i = 1; i <= gpGlobals->maxClients; ++i )
		{
			C_BasePlayer *pPlayer = UTIL_PlayerByIndex( i );
			if ( !pPlayer || pPlayer == pLocal || pPlayer->IsDormant() || !pPlayer->IsAlive() || pPlayer->GetTeamNumber() != TEAM_SURVIVOR )
				continue;
			const Vector2D d( pPlayer->GetAbsOrigin().x - vecOrigin.x, pPlayer->GetAbsOrigin().y - vecOrigin.y );
			const Vector2D p( cx + DotProduct2D( d, vecRight ) * flScale, cy - DotProduct2D( d, vecFwd ) * flScale );
			float flSize;
			int nAlpha;
			markerLevel( pPlayer->GetAbsOrigin().z, flSize, nAlpha );
			const float flR = flDot * flSize;
			if ( p.x < flR || p.y < flR || p.x > flW - flR || p.y > flH - flR )
				continue;
			AddCircle( p, flR * 1.45f, Color( 16, 20, 28, nAlpha ) );
			AddCircle( p, flR, Color( 90, 190, 255, nAlpha ) );
		}

		// Special infected (user request): red diamonds on a dark ring for live, non-ghost players
		// of the infected team and for witches (scanned twice a second), clamped to the rim.
		if ( gpGlobals->curtime >= m_flNextWitchScan || gpGlobals->curtime < m_flNextWitchScan - 1.0f )
		{
			m_flNextWitchScan = gpGlobals->curtime + 0.5f;
			m_Witches.RemoveAll();
			for ( C_BaseEntity *pEnt = ClientEntityList().FirstBaseEntity(); pEnt; pEnt = ClientEntityList().NextBaseEntity( pEnt ) )
			{
				ClientClass *pClass = pEnt->GetClientClass();
				if ( pClass && !V_stricmp( pClass->m_pNetworkName, "Witch" ) )
					m_Witches.AddToTail( pEnt );
			}
		}
		const float flSI = flW / 34.0f;
		const float flRimLimit = flW * 0.5f - flSI * 1.6f;
		for ( int i = 1; i <= gpGlobals->maxClients + m_Witches.Count(); ++i )
		{
			C_BaseEntity *pEnt = NULL;
			if ( i <= gpGlobals->maxClients )
			{
				C_TerrorPlayer *pPlayer = ToTerrorPlayer( UTIL_PlayerByIndex( i ) );
				if ( !pPlayer || pPlayer->IsDormant() || !pPlayer->IsAlive() || pPlayer->GetTeamNumber() != TEAM_INFECTED || pPlayer->IsGhost() )
					continue;
				pEnt = pPlayer;
			}
			else
			{
				pEnt = m_Witches[i - gpGlobals->maxClients - 1].Get();
				if ( !pEnt || pEnt->IsDormant() )
					continue;
			}
			const Vector2D d( pEnt->GetAbsOrigin().x - vecOrigin.x, pEnt->GetAbsOrigin().y - vecOrigin.y );
			Vector2D p( DotProduct2D( d, vecRight ) * flScale, -DotProduct2D( d, vecFwd ) * flScale );
			const float flEdge = MAX( fabsf( p.x ), fabsf( p.y ) );
			if ( flEdge > flRimLimit )
				p *= flRimLimit / flEdge;
			p.x += cx;
			p.y += cy;
			float flSize;
			int nAlpha;
			markerLevel( pEnt->GetAbsOrigin().z, flSize, nAlpha );
			const float flR = flSI * flSize;
			AddCircle( p, flR * 1.5f, Color( 16, 20, 28, nAlpha ) );
			Poly_t &poly = m_Polys[m_Polys.AddToTail()];
			poly.n = 4;
			poly.color = Color( 235, 60, 50, nAlpha );
			poly.v[0].Init( p.x, p.y - flR * 1.15f );
			poly.v[1].Init( p.x + flR, p.y );
			poly.v[2].Init( p.x, p.y + flR * 1.15f );
			poly.v[3].Init( p.x - flR, p.y );
		}

		// The player: an arrow pointing up, on a dark outline.
		const float flArrow = flW / 16.0f;
		const float flBorder = flW / 90.0f;
		AddTriangle( Vector2D( cx, cy - flArrow - flBorder * 1.8f ), Vector2D( cx + flArrow * 0.6f + flBorder * 1.6f, cy + flArrow * 0.6f + flBorder ),
			Vector2D( cx - flArrow * 0.6f - flBorder * 1.6f, cy + flArrow * 0.6f + flBorder ), Color( 16, 20, 28, 255 ) );
		AddTriangle( Vector2D( cx, cy - flArrow ), Vector2D( cx + flArrow * 0.6f, cy + flArrow * 0.6f ),
			Vector2D( cx - flArrow * 0.6f, cy + flArrow * 0.6f ), Color( 255, 186, 48, 255 ) );

		// North (world +y): a triangle on the rim pointing out.
		const Vector2D vecNorth( vecRight.y, -vecFwd.y ); // screen direction of world +y
		const Vector2D vecNorthSide( -vecNorth.y, vecNorth.x );
		const float flRim = flW * 0.5f - flW / 22.0f, flTri = flW / 30.0f;
		const Vector2D vecTip( cx + vecNorth.x * ( flRim + flTri ), cy + vecNorth.y * ( flRim + flTri ) );
		const Vector2D vecBase( cx + vecNorth.x * ( flRim - flTri * 0.4f ), cy + vecNorth.y * ( flRim - flTri * 0.4f ) );
		AddTriangle( vecTip, vecBase + vecNorthSide * ( flTri * 0.75f ), vecBase - vecNorthSide * ( flTri * 0.75f ), Color( 242, 235, 216, 255 ) );

		RenderLayers( pTarget, flW, flH, vecOrigin, vecFwd, vecRight, flScale, cx, cy );

		// SMAA 1x over both regions (the whole target width; rows up to the end of the coverage).
		CMatRenderContextPtr pRenderContext( materials );
		const float flSizes[4] = { (float)kTargetWidth, (float)( 2 * kRegionRows ), (float)kTargetWidth, (float)( kRegionRows + h ) };
		for ( int nPass = 0; nPass < 3; ++nPass )
		{
			if ( IMaterialVar *pSizes = m_SmaaMaterials[nPass]->FindVar( "$sizes", NULL ) )
				pSizes->SetVecValue( flSizes, 4 );
			pRenderContext->DrawScreenSpaceRectangle( m_SmaaMaterials[nPass], 0, 0, 1, 1, 0, 0, 0, 0, 1, 1 );
		}

		// Screen: blurred backdrop, x uncovered fraction, + premultiplied colour.
		int x0 = 0, y0 = 0;
		LocalToScreen( x0, y0 );
		const float flZ = vgui::surface()->GetZPos();
		Vector2D vecUVScale;
		if ( INS2_HudPrepareBlur( vecUVScale ) )
			DrawScreenQuad( pRenderContext, m_BlurMaterial, x0, y0, w, h, flZ, x0 * vecUVScale.x, y0 * vecUVScale.y,
				( x0 + w ) * vecUVScale.x, ( y0 + h ) * vecUVScale.y, Color( 150, 150, 150, 255 ) );
		const float flU1 = flW / kTargetWidth, flV1 = flH / ( 2.0f * kRegionRows );
		DrawScreenQuad( pRenderContext, m_ModulateMaterial, x0, y0, w, h, flZ, 0.0f, 0.5f, flU1, 0.5f + flV1, Color( 255, 255, 255, 255 ) );
		DrawScreenQuad( pRenderContext, m_AdditiveMaterial, x0, y0, w, h, flZ, 0.0f, 0.0f, flU1, flV1, Color( 255, 255, 255, 255 ) );

		vgui::surface()->DrawSetColor( Color( 242, 235, 216, 70 ) );
		vgui::surface()->DrawOutlinedRect( 0, 0, w, h );
	}

private:
	enum { kTargetWidth = 640, kRegionRows = 640, kTrianglesPerMesh = 10000 };

	static bool CachePolyInRange( const Poly_t &poly, const Vector &vecOrigin, float flCull )
	{
		// v[0] is the low corner and v[2] the high corner of an (outline-grown) area rectangle.
		return poly.v[2].x >= vecOrigin.x - flCull && poly.v[0].x <= vecOrigin.x + flCull &&
			poly.v[2].y >= vecOrigin.y - flCull && poly.v[0].y <= vecOrigin.y + flCull;
	}

	// Sutherland-Hodgman against one axis-aligned edge: keeps the side where
	// ( axis value - flEdge ) * flSign >= 0.
	static int ClipPolyEdge( const Vector2D *pIn, int nIn, int nAxis, float flEdge, float flSign, Vector2D *pOut )
	{
		int nOut = 0;
		for ( int i = 0; i < nIn; ++i )
		{
			const Vector2D &a = pIn[i];
			const Vector2D &b = pIn[( i + 1 ) % nIn];
			const float da = ( a[nAxis] - flEdge ) * flSign;
			const float db = ( b[nAxis] - flEdge ) * flSign;
			if ( da >= 0.0f )
				pOut[nOut++] = a;
			if ( ( da >= 0.0f ) != ( db >= 0.0f ) )
				pOut[nOut++] = a + ( b - a ) * ( da / ( da - db ) );
		}
		return nOut;
	}

	// A convex quad clipped to [0, kTargetWidth] x [0, kRegionRows] (at most 8 vertices).
	static int ClipQuadToRegion( const Vector2D *pIn, Vector2D *pOut )
	{
		Vector2D tmp[8];
		int n = ClipPolyEdge( pIn, 4, 0, 0.0f, 1.0f, tmp );
		n = ClipPolyEdge( tmp, n, 0, (float)kTargetWidth, -1.0f, pOut );
		n = ClipPolyEdge( pOut, n, 1, 0.0f, 1.0f, tmp );
		return ClipPolyEdge( tmp, n, 1, (float)kRegionRows, -1.0f, pOut );
	}

	// Lower floors faint, then the current floor's outline (areas grown by flOutline world units
	// in a light colour), then the current floor solid on top; each layer in world coordinates.
	// Kept as world-space quads; RenderLayers transforms those in range every frame.
	void RebuildCache( float flFloorZ, float flOutline )
	{
		DestroyCache();
		m_bCacheValid = true;
		m_flCacheFloorZ = flFloorZ;
		m_flCacheOutline = flOutline;
		m_CachePolys.RemoveAll();
		for ( int nPass = 0; nPass < 3; ++nPass )
		{
			for ( int i = 0; i < m_Areas.Count(); ++i )
			{
				const INS2MinimapArea_t &area = m_Areas[i];
				const float flDz = area.zCenter - flFloorZ;
				if ( flDz > 100.0f || flDz < -600.0f )
					continue;
				const bool bCurrentFloor = flDz >= -64.0f;
				if ( bCurrentFloor != ( nPass > 0 ) )
					continue;
				Color color;
				if ( nPass == 1 )
				{
					color = Color( 250, 246, 232, 255 );
				}
				else
				{
					// Slope: light from the map's top-left (world -x / +y) over the corner heights.
					const float flWide = MAX( area.hi.x - area.lo.x, 1.0f ), flDeep = MAX( area.hi.y - area.lo.y, 1.0f );
					const float flSlopeX = ( ( area.z[1] + area.z[2] ) - ( area.z[0] + area.z[3] ) ) * 0.5f / flWide;
					const float flSlopeY = ( ( area.z[2] + area.z[3] ) - ( area.z[0] + area.z[1] ) ) * 0.5f / flDeep;
					const float flLight = clamp( 0.8f + 0.8f * ( flSlopeX - flSlopeY ), 0.45f, 1.0f );
					if ( bCurrentFloor )
					{
						const int nShade = (int)( 200.0f * flLight );
						color = Color( nShade, nShade, (int)( nShade * 0.94f ), 255 );
					}
					else
					{
						// Fainter the further down.
						const float flLevel = 1.0f - clamp( -flDz / 600.0f, 0.0f, 1.0f );
						const int nShade = (int)( 170.0f * flLight );
						color = Color( nShade, nShade, (int)( nShade * 0.94f ), (int)( 12.0f + 30.0f * flLevel ) );
					}
				}
				const float e = ( nPass == 1 ) ? flOutline : 0.0f;
				Poly_t &poly = m_CachePolys[m_CachePolys.AddToTail()];
				poly.n = 4;
				poly.color = color;
				poly.v[0].Init( area.lo.x - e, area.lo.y - e );
				poly.v[1].Init( area.lo.x - e, area.hi.y + e );
				poly.v[2].Init( area.hi.x + e, area.hi.y + e );
				poly.v[3].Init( area.hi.x + e, area.lo.y - e );
			}
		}
	}

	void DestroyCache()
	{
		m_bCacheValid = false;
		m_CachePolys.Purge();
	}

	void AddTriangle( const Vector2D &a, const Vector2D &b, const Vector2D &c, const Color &color )
	{
		Poly_t &poly = m_Polys[m_Polys.AddToTail()];
		poly.n = 3;
		poly.color = color;
		poly.v[0] = a;
		poly.v[1] = b;
		poly.v[2] = c;
	}

	void AddCircle( const Vector2D &center, float flRadius, const Color &color )
	{
		Poly_t &poly = m_Polys[m_Polys.AddToTail()];
		poly.n = 12;
		poly.color = color;
		for ( int k = 0; k < 12; ++k )
		{
			const float a = ( 2.0f * M_PI_F ) * k / 12.0f;
			poly.v[k].Init( center.x + cosf( a ) * flRadius, center.y + sinf( a ) * flRadius );
		}
	}

	// Into _rt_L4I2Minimap: rows [0, 640) get the premultiplied colour (cleared to 0, layers
	// blended over), rows [640, 1280) the uncovered fraction (cleared to 1, layers drawn black
	// with their alpha). The current floor is drawn solid, then everything is scaled to 85 %
	// opacity so the world shows through.
	void RenderLayers( ITexture *pTarget, float flW, float flH, const Vector &vecOrigin, const Vector2D &vecFwd,
		const Vector2D &vecRight, float flScale, float cx, float cy )
	{
		const float kOpacity = 0.85f;
		CMatRenderContextPtr pRenderContext( materials );
		pRenderContext->PushRenderTargetAndViewport( pTarget, 0, 0, kTargetWidth, 2 * kRegionRows );
		pRenderContext->MatrixMode( MATERIAL_PROJECTION );
		pRenderContext->PushMatrix();
		pRenderContext->LoadIdentity();
		// Rows grow downward in the target (top and bottom as the texture is sampled).
		pRenderContext->Ortho( 0, 2 * kRegionRows, kTargetWidth, 0, -1, 1 );
		pRenderContext->MatrixMode( MATERIAL_VIEW );
		pRenderContext->PushMatrix();
		pRenderContext->LoadIdentity();
		pRenderContext->MatrixMode( MATERIAL_MODEL );
		pRenderContext->PushMatrix();
		pRenderContext->LoadIdentity();
		pRenderContext->ClearColor4ub( 0, 0, 0, 0 );
		pRenderContext->ClearBuffers( true, false );

		// Cached floors in range, world (x, y) -> target pixels, heading up, clipped to one region.
		// Unclipped, a large area rotated by the heading reached past its 640 rows: the uncovered
		// region's black quads landed in the colour region and erased the faint lower floors there,
		// differently at every heading. (Static meshes were dropped earlier: the renderer skipped
		// whole static-mesh draws depending on the camera view.)
		m_ClipPolys.RemoveAll();
		const float flCull = 0.75f * flW / flScale;
		for ( int i = 0; i < m_CachePolys.Count(); ++i )
		{
			const Poly_t &world = m_CachePolys[i];
			if ( !CachePolyInRange( world, vecOrigin, flCull ) )
				continue;
			Vector2D v[4];
			for ( int k = 0; k < 4; ++k )
			{
				const Vector2D d( world.v[k].x - vecOrigin.x, world.v[k].y - vecOrigin.y );
				v[k].Init( cx + DotProduct2D( d, vecRight ) * flScale, cy - DotProduct2D( d, vecFwd ) * flScale );
			}
			Poly_t clipped;
			clipped.n = ClipQuadToRegion( v, clipped.v );
			if ( clipped.n < 3 )
				continue;
			clipped.color = world.color;
			m_ClipPolys.AddToTail( clipped );
		}

		const unsigned char nScale = (unsigned char)( ( 1.0f - kOpacity ) * 255.0f + 0.5f );
		const Vector2D clear[4] = { Vector2D( 0, 0 ), Vector2D( flW, 0 ), Vector2D( flW, flH ), Vector2D( 0, flH ) };
		for ( int nRegion = 0; nRegion < 2; ++nRegion )
		{
			const float flOffset = nRegion ? (float)kRegionRows : 0.0f;
			const unsigned char nBase = nRegion ? 255 : 0;
			// Clear and background (a light darkening of the blur).
			pRenderContext->MatrixMode( MATERIAL_MODEL );
			pRenderContext->LoadIdentity();
			IMesh *pMesh = pRenderContext->GetDynamicMesh( true, NULL, NULL, m_LayerMaterial );
			CMeshBuilder meshBuilder;
			meshBuilder.Begin( pMesh, MATERIAL_TRIANGLES, 4 );
			EmitFan( meshBuilder, clear, 4, flOffset, nBase, nBase, nBase, nBase );
			EmitFan( meshBuilder, clear, 4, flOffset, 0, 0, 0, 40 );
			meshBuilder.End();
			pMesh->Draw();

			// Cached floors in range, clipped to one region above.
			for ( int nStart = 0; nStart < m_ClipPolys.Count(); )
			{
				int nTriangles = 0;
				int nEnd = nStart;
				for ( ; nEnd < m_ClipPolys.Count() && nTriangles + m_ClipPolys[nEnd].n - 2 <= kTrianglesPerMesh; ++nEnd )
					nTriangles += m_ClipPolys[nEnd].n - 2;
				pMesh = pRenderContext->GetDynamicMesh( true, NULL, NULL, m_LayerMaterial );
				meshBuilder.Begin( pMesh, MATERIAL_TRIANGLES, nTriangles );
				for ( int i = nStart; i < nEnd; ++i )
				{
					const Poly_t &poly = m_ClipPolys[i];
					if ( nRegion )
						EmitFan( meshBuilder, poly.v, poly.n, flOffset, 0, 0, 0, poly.color.a() );
					else
						EmitFan( meshBuilder, poly.v, poly.n, flOffset, poly.color.r(), poly.color.g(), poly.color.b(), poly.color.a() );
				}
				meshBuilder.End();
				pMesh->Draw();
				nStart = nEnd;
			}

			// Markers, then the opacity scale.
			int nTriangles = 2;
			for ( int i = 0; i < m_Polys.Count(); ++i )
				nTriangles += m_Polys[i].n - 2;
			pMesh = pRenderContext->GetDynamicMesh( true, NULL, NULL, m_LayerMaterial );
			meshBuilder.Begin( pMesh, MATERIAL_TRIANGLES, nTriangles );
			for ( int i = 0; i < m_Polys.Count(); ++i )
			{
				const Poly_t &poly = m_Polys[i];
				if ( nRegion )
					EmitFan( meshBuilder, poly.v, poly.n, flOffset, 0, 0, 0, poly.color.a() );
				else
					EmitFan( meshBuilder, poly.v, poly.n, flOffset, poly.color.r(), poly.color.g(), poly.color.b(), poly.color.a() );
			}
			EmitFan( meshBuilder, clear, 4, flOffset, nBase, nBase, nBase, nScale );
			meshBuilder.End();
			pMesh->Draw();
		}

		pRenderContext->MatrixMode( MATERIAL_PROJECTION );
		pRenderContext->PopMatrix();
		pRenderContext->MatrixMode( MATERIAL_VIEW );
		pRenderContext->PopMatrix();
		pRenderContext->MatrixMode( MATERIAL_MODEL );
		pRenderContext->PopMatrix();
		pRenderContext->PopRenderTargetAndViewport();
	}

	static void EmitFan( CMeshBuilder &meshBuilder, const Vector2D *pVerts, int nVerts, float flOffsetY,
		unsigned char r, unsigned char g, unsigned char b, unsigned char a )
	{
		for ( int i = 1; i + 1 < nVerts; ++i )
		{
			const Vector2D *tri[3] = { &pVerts[0], &pVerts[i], &pVerts[i + 1] };
			for ( int k = 0; k < 3; ++k )
			{
				meshBuilder.Color4ub( r, g, b, a );
				meshBuilder.TexCoord2f( 0, 0.5f, 0.5f );
				meshBuilder.Position3f( tri[k]->x, tri[k]->y + flOffsetY, 0.0f );
				meshBuilder.AdvanceVertex();
			}
		}
	}

	static void DrawScreenQuad( IMatRenderContext *pRenderContext, IMaterial *pMaterial, int x, int y, int w, int h, float flZ,
		float u0, float v0, float u1, float v1, const Color &color )
	{
		IMesh *pMesh = pRenderContext->GetDynamicMesh( true, NULL, NULL, pMaterial );
		CMeshBuilder meshBuilder;
		meshBuilder.Begin( pMesh, MATERIAL_TRIANGLES, 2 );
		const float pos[4][4] = { { (float)x, (float)y, u0, v0 }, { (float)( x + w ), (float)y, u1, v0 },
			{ (float)( x + w ), (float)( y + h ), u1, v1 }, { (float)x, (float)( y + h ), u0, v1 } };
		static const int s_nIndices[6] = { 0, 1, 2, 0, 2, 3 };
		for ( int k = 0; k < 6; ++k )
		{
			const float *p = pos[s_nIndices[k]];
			meshBuilder.Color4ub( color.r(), color.g(), color.b(), color.a() );
			meshBuilder.TexCoord2f( 0, p[2], p[3] );
			meshBuilder.Position3f( p[0], p[1], flZ );
			meshBuilder.AdvanceVertex();
		}
		meshBuilder.End();
		pMesh->Draw();
	}

	CUtlVector< INS2MinimapArea_t > m_Areas;
	CUtlVector< Poly_t > m_Polys;
	CUtlVector< Poly_t > m_CachePolys;
	CUtlVector< Poly_t > m_ClipPolys; // per-frame scratch: m_CachePolys in range, in target pixels
	float m_flCacheFloorZ = 0.0f;
	float m_flCacheOutline = 0.0f;
	bool m_bCacheValid = false;
	CMaterialReference m_BlurMaterial;
	CMaterialReference m_LayerMaterial;
	CMaterialReference m_ModulateMaterial;
	CMaterialReference m_AdditiveMaterial;
	CMaterialReference m_SmaaMaterials[3];
	CTextureReference m_SmaaArea;
	CTextureReference m_SmaaSearch;
	float m_flRange;
	float m_flNextIndoorCheck;
	bool m_bIndoors;
	CUtlVector< EHANDLE > m_Witches;
	float m_flNextWitchScan = 0.0f;
};

DECLARE_HUDELEMENT( CINS2HudMinimap );
