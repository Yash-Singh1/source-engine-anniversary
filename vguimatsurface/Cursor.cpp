//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Methods associated with the cursor
//
// $Revision: $
// $NoKeywords: $
//===========================================================================//

#if !defined( _X360 )
	#define OEMRESOURCE //for OCR_* cursor junk
	#include "winlite.h"
#endif
#include <appframework/ilaunchermgr.h>

#if defined( USE_SDL )
#undef M_PI
#include "SDL.h"
#endif

#include "tier0/dbg.h"
#include "tier0/vcrmode.h"
#include "tier0/icommandline.h"
#include "tier1/utldict.h"
#include "Cursor.h"
#include "vguimatsurface.h"
#include "MatSystemSurface.h"
#include "filesystem.h"
#if defined( _X360 )
#include "xbox/xbox_win32stubs.h"
#endif

#if defined( USE_SDL ) 
#include "materialsystem/imaterialsystem.h"
#endif

#include "inputsystem/iinputsystem.h"

#if defined( OSX ) && defined( PLATFORM_64BITS )
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <atomic>
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

using namespace vgui;
#if defined( USE_SDL )
static SDL_Cursor *s_pDefaultCursor[ dc_last ];
static SDL_Cursor *s_hCurrentCursor = NULL;
static SDL_Cursor *s_hCurrentlySetCursor = NULL;
#elif defined( WIN32 )
static HICON s_pDefaultCursor[ dc_last ];
static HICON s_hCurrentCursor = NULL;
#endif
static bool s_bCursorLocked = false; 
static bool s_bCursorVisible = true;
static int s_nForceCursorVisibleCount = 0;
static bool s_bSoftwareCursorActive = false;
static int  s_nSoftwareCursorTexture = -1;
static float  s_fSoftwareCursorOffsetX = 0;
static float  s_fSoftwareCursorOffsetY = 0;
static int	s_rnSoftwareCursorID[20];
static float s_rfSoftwareCursorOffset[20][2];
static bool s_bSoftwareCursorsInitialized = false;
#if defined( OSX ) && defined( PLATFORM_64BITS )
static bool s_bHiddenCursorValid = false; // see UseHiddenWindowsCursor
#endif

extern CMatSystemSurface g_MatSystemSurface;

//-----------------------------------------------------------------------------
// Initializes cursors
//-----------------------------------------------------------------------------
void InitCursors()
{
	// load up all default cursors
#if defined( USE_SDL )

	s_pDefaultCursor[ dc_none ]     = NULL;
	s_pDefaultCursor[ dc_arrow ]    = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_ARROW );
	s_pDefaultCursor[ dc_ibeam ]    = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_IBEAM );
	s_pDefaultCursor[ dc_hourglass ]= SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_WAIT );
	s_pDefaultCursor[ dc_crosshair ]= SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_CROSSHAIR );
	s_pDefaultCursor[ dc_waitarrow ]= SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_WAITARROW );
	s_pDefaultCursor[ dc_sizenwse ] = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_SIZENWSE );
	s_pDefaultCursor[ dc_sizenesw ] = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_SIZENESW );
	s_pDefaultCursor[ dc_sizewe ]   = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_SIZEWE );
	s_pDefaultCursor[ dc_sizens ]   = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_SIZENS );
	s_pDefaultCursor[ dc_sizeall ]  = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_SIZEALL );
	s_pDefaultCursor[ dc_no ]       = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_NO );
	s_pDefaultCursor[ dc_hand ]     = SDL_CreateSystemCursor( SDL_SYSTEM_CURSOR_HAND );

	s_hCurrentCursor = s_pDefaultCursor[ dc_arrow ];

#elif defined( WIN32 )

	s_pDefaultCursor[ dc_none ]      = NULL;
	s_pDefaultCursor[ dc_arrow ]     =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_NORMAL);
	s_pDefaultCursor[ dc_ibeam ]     =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_IBEAM);
	s_pDefaultCursor[ dc_hourglass ] =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_WAIT);
	s_pDefaultCursor[ dc_crosshair ] =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_CROSS);
	s_pDefaultCursor[ dc_waitarrow ] =(HICON)LoadCursor(NULL, (LPCTSTR)32650);
	s_pDefaultCursor[ dc_up ]        =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_UP);
	s_pDefaultCursor[ dc_sizenwse ]  =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_SIZENWSE);
	s_pDefaultCursor[ dc_sizenesw ]  =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_SIZENESW);
	s_pDefaultCursor[ dc_sizewe ]    =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_SIZEWE);
	s_pDefaultCursor[ dc_sizens ]    =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_SIZENS);
	s_pDefaultCursor[ dc_sizeall ]   =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_SIZEALL);
	s_pDefaultCursor[ dc_no ]        =(HICON)LoadCursor(NULL, (LPCTSTR)OCR_NO);
	s_pDefaultCursor[ dc_hand ]      =(HICON)LoadCursor(NULL, (LPCTSTR)32649);

	s_hCurrentCursor = s_pDefaultCursor[ dc_arrow ];

#endif

	s_bCursorLocked = false;
	s_bCursorVisible = true;
	s_nForceCursorVisibleCount = 0;
}


#define USER_CURSOR_MASK 0x80000000

#ifdef WIN32
//-----------------------------------------------------------------------------
// Purpose: Simple manager for user loaded windows cursors in vgui
//-----------------------------------------------------------------------------
class CUserCursorManager
{
public:
	void Shutdown();
	vgui::HCursor CreateCursorFromFile( char const *curOrAniFile, char const *pPathID );
	bool LookupCursor( vgui::HCursor cursor, HCURSOR& handle );
private:
	CUtlDict< HCURSOR, int >	m_UserCursors;
};

void CUserCursorManager::Shutdown()
{
	for ( int i = m_UserCursors.First() ; i != m_UserCursors.InvalidIndex(); i = m_UserCursors.Next( i ) )
	{
		::DestroyCursor( m_UserCursors[ i ] );
	}
	m_UserCursors.RemoveAll();
}

vgui::HCursor CUserCursorManager::CreateCursorFromFile( char const *curOrAniFile, char const *pPathID )
{
	char fn[ 512 ];
	Q_strncpy( fn, curOrAniFile, sizeof( fn ) );
	Q_strlower( fn );
	Q_FixSlashes( fn );
	
	int cursorIndex = m_UserCursors.Find( fn );
	if ( cursorIndex != m_UserCursors.InvalidIndex() )
	{
		return cursorIndex | USER_CURSOR_MASK;
	}

	g_pFullFileSystem->GetLocalCopy( fn );

	char fullpath[ 512 ];
	g_pFullFileSystem->RelativePathToFullPath( fn, pPathID, fullpath, sizeof( fullpath ) );
	
	HCURSOR newCursor = (HCURSOR)LoadCursorFromFile( fullpath );
	cursorIndex = m_UserCursors.Insert( fn, newCursor );
	return cursorIndex | USER_CURSOR_MASK;
}

bool CUserCursorManager::LookupCursor( vgui::HCursor cursor, HCURSOR& handle )
{
	if ( !( (int)cursor & USER_CURSOR_MASK ) )
	{
		handle = 0;
		return false;
	}

	int cursorIndex = (int)cursor & ~USER_CURSOR_MASK;
	if ( !m_UserCursors.IsValidIndex( cursorIndex ) )
	{
		handle = 0;
		return false;
	}

	handle = m_UserCursors[ cursorIndex ];
	return true;
}

static CUserCursorManager g_UserCursors;
#endif

vgui::HCursor Cursor_CreateCursorFromFile( char const *curOrAniFile, char const *pPathID )
{
#ifdef WIN32 
	return g_UserCursors.CreateCursorFromFile( curOrAniFile, pPathID );
#else
	return dc_user;
#endif
}


void Cursor_ClearUserCursors()
{
#ifdef WIN32 
	g_UserCursors.Shutdown();
#endif
}


//-----------------------------------------------------------------------------
// Initializes all the textures for software cursors
//-----------------------------------------------------------------------------
int InitSoftwareCursorTexture( const char *pchFilename )
{
	if( !pchFilename || !*pchFilename )
		return -1;

	int nTextureID = g_MatSystemSurface.DrawGetTextureId( pchFilename );
	if( nTextureID == -1 )
	{
		nTextureID = g_MatSystemSurface.CreateNewTextureID();
		g_MatSystemSurface.DrawSetTextureFile( nTextureID, pchFilename, true, false );
	}
	return nTextureID;
}

void InitSoftwareCursors()
{
	if( s_bSoftwareCursorsInitialized )
		return;

	memset( s_rfSoftwareCursorOffset, 0, sizeof( s_rfSoftwareCursorOffset ) );

	s_rnSoftwareCursorID[dc_none]     = -1;
	s_rnSoftwareCursorID[dc_arrow]    =InitSoftwareCursorTexture( "vgui/cursors/arrow" );
	s_rnSoftwareCursorID[dc_ibeam]    =InitSoftwareCursorTexture( "vgui/cursors/ibeam" );
	s_rnSoftwareCursorID[dc_hourglass]=InitSoftwareCursorTexture( "vgui/cursors/hourglass" );
	s_rnSoftwareCursorID[dc_crosshair]=InitSoftwareCursorTexture( "vgui/cursors/crosshair" );
	s_rnSoftwareCursorID[dc_waitarrow]=InitSoftwareCursorTexture( "vgui/cursors/waitarrow" );
	s_rnSoftwareCursorID[dc_up]       =InitSoftwareCursorTexture( "vgui/cursors/up" );
	s_rnSoftwareCursorID[dc_sizenwse] =InitSoftwareCursorTexture( "vgui/cursors/sizenwse" );
	s_rnSoftwareCursorID[dc_sizenesw] =InitSoftwareCursorTexture( "vgui/cursors/sizenesw" );
	s_rnSoftwareCursorID[dc_sizewe]   =InitSoftwareCursorTexture( "vgui/cursors/sizewe" );
	s_rnSoftwareCursorID[dc_sizens]   =InitSoftwareCursorTexture( "vgui/cursors/sizens" );
	s_rnSoftwareCursorID[dc_sizeall]  =InitSoftwareCursorTexture( "vgui/cursors/sizeall" );
	s_rnSoftwareCursorID[dc_no]       =InitSoftwareCursorTexture( "vgui/cursors/no" );
	s_rnSoftwareCursorID[dc_hand]     =InitSoftwareCursorTexture( "vgui/cursors/hand" );

	// handle the cursor hotspots not being at their origin
	s_rfSoftwareCursorOffset[dc_arrow][0] = -0.1;
	s_rfSoftwareCursorOffset[dc_arrow][1] = -0.1;
	s_rfSoftwareCursorOffset[dc_ibeam][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_ibeam][1] = -0.8;
	s_rfSoftwareCursorOffset[dc_hourglass][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_hourglass][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_crosshair][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_crosshair][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_waitarrow][0] = -0.1;
	s_rfSoftwareCursorOffset[dc_waitarrow][1] = -0.1;
	s_rfSoftwareCursorOffset[dc_up][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_up][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizenwse][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizenwse][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizenesw][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizenesw][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizewe][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizewe][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizens][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizens][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizeall][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_sizeall][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_no][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_no][1] = -0.5;
	s_rfSoftwareCursorOffset[dc_hand][0] = -0.5;
	s_rfSoftwareCursorOffset[dc_hand][1] = -0.5;

	s_bSoftwareCursorsInitialized = true;
}


//-----------------------------------------------------------------------------
// Selects a cursor
//-----------------------------------------------------------------------------
void CursorSelect(HCursor hCursor)
{
	if ( ( hCursor == dc_alwaysvisible_push ) || ( hCursor == dc_alwaysvisible_pop ) )
	{
		// CConPanel in engine/console.cpp does a SetCursor(null). So when the TF2 chat window pops up
		//	and there are console commands showing and fading out in the top left, our chat window
		//	will have a cursor show/hide fight with them. So the cursor flickers or doesn't show up
		//	at all. Unfortunately on Linux, it's even worse since we recenter the mouse when it's
		//	not shown - so we added this API call which causes cursor.cpp to always show the cursor.
		s_nForceCursorVisibleCount += ( hCursor == dc_alwaysvisible_push ? 1 : -1 );
		Assert( s_nForceCursorVisibleCount >= 0 );

		if( ( s_nForceCursorVisibleCount && !s_bCursorVisible ) ||
			( !s_nForceCursorVisibleCount && s_bCursorVisible ) )
		{
			ActivateCurrentCursor();
		}
		return;
	}

	if (s_bCursorLocked)
		return;

#if defined( WIN32 ) && !defined( USE_SDL )
	s_bCursorVisible = true;
	switch (hCursor)
	{
	case dc_user:
	case dc_none:
	case dc_blank:
		s_bCursorVisible = false;
		break;

	case dc_arrow:
	case dc_waitarrow:
	case dc_ibeam:
	case dc_hourglass:
	case dc_crosshair:
	case dc_up:
	case dc_sizenwse:
	case dc_sizenesw:
	case dc_sizewe:
	case dc_sizens:
	case dc_sizeall:
	case dc_no:
	case dc_hand:
		if( !s_bSoftwareCursorActive )
		{
			s_hCurrentCursor = s_pDefaultCursor[hCursor];
		}
		else
		{
			s_nSoftwareCursorTexture = s_rnSoftwareCursorID[ hCursor ];
			s_fSoftwareCursorOffsetX = s_rfSoftwareCursorOffset[ hCursor ][0];
			s_fSoftwareCursorOffsetY = s_rfSoftwareCursorOffset[ hCursor ][1];
		}
		break;

	default:
		{
			HCURSOR custom = 0;
			if ( g_UserCursors.LookupCursor( hCursor, custom ) && custom != 0 )
			{
				s_hCurrentCursor = custom;
			}
			else
			{
				s_bCursorVisible = false;
				Assert(0);
			}
		}
		break;
	}

	ActivateCurrentCursor();

#elif defined( USE_SDL )

	switch (hCursor)
	{
	case dc_user:
	case dc_none:
	case dc_blank:
		s_bCursorVisible = false;
		break;

	default:
		// We don't support custom cursors at the moment (but could, if necessary).
		// Fall through and use the arrow for now...
		Assert(0);
		hCursor = dc_arrow;

	case dc_arrow:
	case dc_waitarrow:
	case dc_ibeam:
	case dc_hourglass:
	case dc_crosshair:
	case dc_up:
	case dc_sizenwse:
	case dc_sizenesw:
	case dc_sizewe:
	case dc_sizens:
	case dc_sizeall:
	case dc_no:
	case dc_hand:
		s_bCursorVisible = true;
		if( !s_bSoftwareCursorActive )
		{
			s_hCurrentCursor = s_pDefaultCursor[hCursor];
		}
		else
		{
			s_nSoftwareCursorTexture = s_rnSoftwareCursorID[ hCursor ];
			s_fSoftwareCursorOffsetX = s_rfSoftwareCursorOffset[ hCursor ][0];
			s_fSoftwareCursorOffsetY = s_rfSoftwareCursorOffset[ hCursor ][1];
		}
		break;
	}

	ActivateCurrentCursor();

#else
#error
#endif

}


//-----------------------------------------------------------------------------
// Hides the hardware cursor
//-----------------------------------------------------------------------------
void HideHardwareCursor()
{
#if defined( WIN32 ) && !defined( USE_SDL )
	::SetCursor(NULL);
#elif defined( USE_SDL )
	//if ( s_hCurrentlySetCursor != s_pDefaultCursor[ dc_none ] )
	{
		s_hCurrentlySetCursor = s_pDefaultCursor[ dc_none ];
		g_pLauncherMgr->SetMouseCursor( s_hCurrentlySetCursor );
		g_pLauncherMgr->SetMouseVisible( false );
	}
#else
#error
#endif
}


//-----------------------------------------------------------------------------
// Activates the current cursor
//-----------------------------------------------------------------------------
void ActivateCurrentCursor()
{
	if( s_bSoftwareCursorActive )
	{
		HideHardwareCursor();
		return;
	}

	if ( s_bCursorVisible || ( s_nForceCursorVisibleCount > 0 ) )
	{
#if defined( OSX ) && defined( PLATFORM_64BITS )
		s_bHiddenCursorValid = false;
#endif
#if defined( WIN32 ) && !defined( USE_SDL )
		::SetCursor(s_hCurrentCursor);
#elif defined( USE_SDL )
		if (s_hCurrentlySetCursor != s_hCurrentCursor )
		{
			s_hCurrentlySetCursor = s_hCurrentCursor;
			g_pLauncherMgr->SetMouseCursor( s_hCurrentlySetCursor );
			g_pLauncherMgr->SetMouseVisible( true );
		}
#else
#error
#endif
	}
	else
	{
		HideHardwareCursor();
	}
}


//-----------------------------------------------------------------------------
// Purpose: prevents vgui from changing the cursor
//-----------------------------------------------------------------------------
void LockCursor( bool bEnable )
{
	s_bCursorLocked = bEnable;
	ActivateCurrentCursor();
}


//-----------------------------------------------------------------------------
// Purpose: unlocks the cursor state
//-----------------------------------------------------------------------------
bool IsCursorLocked()
{
	return s_bCursorLocked;
}


//-----------------------------------------------------------------------------
// handles mouse movement
//-----------------------------------------------------------------------------
#if defined( OSX ) && defined( PLATFORM_64BITS )
// Window points per backbuffer pixel. A fullscreen window stretches the backbuffer, and the
// viewport is not always the backbuffer size when the cursor is read.
static bool CursorGetWindowScale( float &flScaleX, float &flScaleY )
{
	int nWindowWide = 0, nWindowTall = 0;
	SDL_GetWindowSize( ( SDL_Window * )g_pLauncherMgr->GetWindowRef(), &nWindowWide, &nWindowTall );

	int nBackBufferWide = 0, nBackBufferTall = 0;
	CMatRenderContextPtr pRenderContext( g_pMaterialSystem );
	pRenderContext->GetWindowSize( nBackBufferWide, nBackBufferTall );

	if ( nWindowWide <= 0 || nWindowTall <= 0 || nBackBufferWide <= 0 || nBackBufferTall <= 0 )
		return false;

	flScaleX = (float)nWindowWide / (float)nBackBufferWide;
	flScaleY = (float)nWindowTall / (float)nBackBufferTall;
	return true;
}
#endif

#if defined( OSX ) && defined( PLATFORM_64BITS )
//-----------------------------------------------------------------------------
// Windows cursor for a Windows game library (x86bridge).
//
// A client built for Windows reads mouse look as the hidden cursor's distance from the
// window centre each frame and then puts the cursor back in the centre (CInput::
// AccumulateMouse, PLATFORM_WINDOWS path). Here the hidden cursor is pinned to the centre
// (relative mouse mode holds the OS cursor), which turns that into no motion at all. While
// such a library is loaded and the cursor is hidden, the position works as on Windows
// instead: it is the last position set plus the mouse motion since. It is not stopped at
// the window's edge, so one fast frame of motion is not cut short (native clients and raw
// input are not either). The motion comes from an SDL event watch with its own count, so the
// launcher's delta (engine->GetMouseDelta, IInputSystem::GetRawMouseAccumulators for
// m_rawinput 1) is not shared. One count is one pixel, the unit native clients read.
//-----------------------------------------------------------------------------
static std::atomic<int> s_nHiddenMotionX( 0 ), s_nHiddenMotionY( 0 );
static std::atomic<bool> s_bHiddenMotionFocus( true );
static bool s_bHiddenCursorWatch = false;
static int s_nHiddenCursorX = 0, s_nHiddenCursorY = 0;

static int SDLCALL HiddenCursorWatch( void *, SDL_Event *pEvent )
{
	if ( pEvent->type == SDL_MOUSEMOTION )
	{
		// As the launcher, which drops motion while the window is not focused.
		if ( s_bHiddenMotionFocus )
		{
			s_nHiddenMotionX += pEvent->motion.xrel;
			s_nHiddenMotionY += pEvent->motion.yrel;
		}
	}
	else if ( pEvent->type == SDL_WINDOWEVENT )
	{
		if ( pEvent->window.event == SDL_WINDOWEVENT_FOCUS_GAINED )
			s_bHiddenMotionFocus = true;
		else if ( pEvent->window.event == SDL_WINDOWEVENT_FOCUS_LOST )
			s_bHiddenMotionFocus = false;
	}
	return 0;
}

// True once x86bridge runs a Windows game library's interfaces (x86bridge/host/x86bridge_host.h).
// Looked up again only when more libraries have loaded, as the bridge's host library is one.
static bool X86BridgeFactoriesAdapted()
{
	static int ( *s_pAdapted )() = NULL;
	static uint32_t s_nImages = 0;
	if ( !s_pAdapted && _dyld_image_count() != s_nImages )
	{
		s_nImages = _dyld_image_count();
		s_pAdapted = (int ( * )())dlsym( RTLD_DEFAULT, "x86bh_factories_adapted" );
	}
	return s_pAdapted && s_pAdapted();
}

static bool UseHiddenWindowsCursor()
{
	if ( s_bCursorVisible || s_nForceCursorVisibleCount > 0 || s_bSoftwareCursorActive ||
		 !X86BridgeFactoriesAdapted() )
		return false;
	if ( !s_bHiddenCursorWatch )
	{
		SDL_AddEventWatch( HiddenCursorWatch, NULL );
		s_bHiddenCursorWatch = true;
	}
	return true;
}

static void HiddenCursorBounds( int &nWide, int &nTall )
{
	CMatRenderContextPtr pRenderContext( g_pMaterialSystem );
	pRenderContext->GetWindowSize( nWide, nTall );
}

static void HiddenCursorSet( int x, int y )
{
	s_nHiddenCursorX = x;
	s_nHiddenCursorY = y;
	// Motion before the cursor was placed does not move it from the new place.
	s_nHiddenMotionX = 0;
	s_nHiddenMotionY = 0;
	s_bHiddenCursorValid = true;
}

static void HiddenCursorGet( int &x, int &y )
{
	if ( !s_bHiddenCursorValid )
	{
		// Hidden just now: start in the centre.
		int nWide, nTall;
		HiddenCursorBounds( nWide, nTall );
		HiddenCursorSet( nWide / 2, nTall / 2 );
	}
	// Bounded only so a cursor nobody puts back cannot overflow.
	s_nHiddenCursorX = clamp( s_nHiddenCursorX + s_nHiddenMotionX.exchange( 0 ), -1000000, 1000000 );
	s_nHiddenCursorY = clamp( s_nHiddenCursorY + s_nHiddenMotionY.exchange( 0 ), -1000000, 1000000 );
	x = s_nHiddenCursorX;
	y = s_nHiddenCursorY;
}
#endif

void CursorSetPos( void *hwnd, int x, int y )
{
#if defined( OSX ) && defined( PLATFORM_64BITS )
	if ( UseHiddenWindowsCursor() )
	{
		HiddenCursorSet( x, y );
		return;
	}
#endif
#if defined( OSX ) && defined( PLATFORM_64BITS )
	float flScaleX, flScaleY;
	if ( s_bCursorVisible && CursorGetWindowScale( flScaleX, flScaleY ) )
	{
		x = (int)( x * flScaleX );
		y = (int)( y * flScaleY );
	}
#endif
#if defined( USE_SDL )
	if ( s_bCursorVisible )
#endif
		g_pInputSystem->SetCursorPosition( x, y );
}

void CursorGetPos(void *hwnd, int &x, int &y)
{
#if defined ( USE_SDL ) && !defined( PLATFORM_WINDOWS )
	if ( s_bCursorVisible )
	{
		SDL_GetMouseState( &x, &y );

#if defined( OSX ) && defined( PLATFORM_64BITS )
		float flScaleX, flScaleY;
		if ( !s_bSoftwareCursorActive && CursorGetWindowScale( flScaleX, flScaleY ) )
		{
			x = (int)( x / flScaleX );
			y = (int)( y / flScaleY );
		}
		return;
#endif

		int windowHeight = 0;
		int windowWidth = 0;
		//unsigned int ignored;
		SDL_GetWindowSize( ( SDL_Window * )g_pLauncherMgr->GetWindowRef(), &windowWidth, &windowHeight );

		CMatRenderContextPtr pRenderContext( g_pMaterialSystem );
		int rx, ry, width, height;
		pRenderContext->GetViewport( rx, ry, width, height );
	
		if ( !s_bSoftwareCursorActive && (width != windowWidth || height != windowHeight )  )
		{
			// scale the x/y back into the co-ords of the back buffer, not the scaled up window 
			//DevMsg( "Mouse x:%d y:%d %d %d %d %d\n", x, y, width, windowWidth, height, abs( height - windowHeight ) );
			x = x * (float)width/windowWidth;
			y = y * (float)height/windowHeight;
		}
	}
	else 
	{
#if defined( OSX ) && defined( PLATFORM_64BITS )
		if ( UseHiddenWindowsCursor() )
		{
			HiddenCursorGet( x, y );
			return;
		}
#endif
		// cursor is invisible, just say we have it pinned to the middle of the screen
		CMatRenderContextPtr pRenderContext( g_pMaterialSystem );
		int rx, ry, width, height;
		pRenderContext->GetViewport( rx, ry, width, height );
#if defined( OSX ) && defined( PLATFORM_64BITS )
		rx = ry = 0;
		pRenderContext->GetWindowSize( width, height );
#endif
		x = rx + width/2;
		y = ry + height/2;
		//printf( "Mouse(inv) x:%d y:%d %d %d\n", x, y, width, height );
	}
#else
	POINT pt;

	// Default implementation
	VCRHook_GetCursorPos( &pt );
	VCRHook_ScreenToClient((HWND)hwnd, &pt);
	x = pt.x; y = pt.y;
#endif
}


void EnableSoftwareCursor( bool bEnable )
{
	if( bEnable )
		InitSoftwareCursors();

	bool bWasEnabled = s_bSoftwareCursorActive;
	s_bSoftwareCursorActive = bEnable;

	// set the cursor to the arrow (or none if appropriate) if we're activating the
	// software cursor. VGUI will likely update it again soon, but this will give
	// us some kind of cursor in the meantime
	if( !bWasEnabled && bEnable )
	{
		if( s_bCursorVisible )
			CursorSelect( dc_arrow );
	}
}

bool ShouldDrawSoftwareCursor()
{
	return s_bSoftwareCursorActive && s_bCursorVisible;
}

int  GetSoftwareCursorTexture( float *px, float *py )
{
	if( px && py )
	{
		*px = s_fSoftwareCursorOffsetX;
		*py = s_fSoftwareCursorOffsetY;
	}
	return s_nSoftwareCursorTexture;
}


