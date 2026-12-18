/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

// FILE: Win32Gamepad.cpp /////////////////////////////////////////////////////
//
// XInput gamepad with a console (Red Alert 3 style) control scheme.
// See Win32Gamepad.h for the button layout.
//
// Design notes:
// - The cursor and the A/B buttons are fed into the regular Win32 mouse event
//   buffer, so selection, context commands, build placement, GUI buttons and
//   menus behave exactly like with a real mouse.
// - Modifiers (LT = shift / add to selection, RT = ctrl / force attack) use the
//   same meta messages the keyboard produces.
// - The radial menus mirror the buttons that are currently visible on the
//   command bar / generals powers bar and "click" them through the window
//   system, so every rule of the command bar (cost, prerequisites, cooldowns,
//   multi select, ...) is respected automatically.
//
///////////////////////////////////////////////////////////////////////////////

#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Common/GlobalData.h"
#include "Common/MessageStream.h"
#include "Common/NameKeyGenerator.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "Common/PlayerTemplate.h"

#include "GameClient/Color.h"
#include "GameClient/ControlBar.h"
#include "GameClient/Display.h"
#include "GameClient/DisplayString.h"
#include "GameClient/DisplayStringManager.h"
#include "GameClient/Drawable.h"
#include "GameClient/Gadget.h"
#include "GameClient/GadgetPushButton.h"
#include "GameClient/GameClient.h"
#include "GameClient/GameFont.h"
#include "GameClient/GameText.h"
#include "GameClient/GameWindow.h"
#include "GameClient/GameWindowManager.h"
#include "GameClient/Image.h"
#include "GameClient/InGameUI.h"
#include "GameClient/Keyboard.h"
#include "GameClient/Mouse.h"
#include "GameClient/SelectionXlat.h"
#include "GameClient/Shell.h"
#include "GameClient/View.h"

#include "GameLogic/GameLogic.h"
#include "GameLogic/Object.h"

#include "Win32Device/GameClient/Win32Gamepad.h"
#include "Win32Device/GameClient/Win32Mouse.h"
#include "WinMain.h"

extern Win32Mouse *TheWin32Mouse;

///////////////////////////////////////////////////////////////////////////////
// XInput declarations. Declared here so we do not depend on xinput.h / xinput.lib
// (the library is loaded at runtime, so the game still runs without it).
///////////////////////////////////////////////////////////////////////////////
namespace
{
	struct GP_XINPUT_GAMEPAD
	{
		WORD wButtons;
		BYTE bLeftTrigger;
		BYTE bRightTrigger;
		SHORT sThumbLX;
		SHORT sThumbLY;
		SHORT sThumbRX;
		SHORT sThumbRY;
	};

	struct GP_XINPUT_STATE
	{
		DWORD dwPacketNumber;
		GP_XINPUT_GAMEPAD Gamepad;
	};

	struct GP_XINPUT_VIBRATION
	{
		WORD wLeftMotorSpeed;
		WORD wRightMotorSpeed;
	};

	typedef DWORD (WINAPI *XInputGetStateFunc)( DWORD dwUserIndex, GP_XINPUT_STATE *pState );
	typedef DWORD (WINAPI *XInputSetStateFunc)( DWORD dwUserIndex, GP_XINPUT_VIBRATION *pVibration );

	enum
	{
		PAD_DPAD_UP					= 0x0001,
		PAD_DPAD_DOWN				= 0x0002,
		PAD_DPAD_LEFT				= 0x0004,
		PAD_DPAD_RIGHT			= 0x0008,
		PAD_START						= 0x0010,
		PAD_BACK						= 0x0020,
		PAD_LEFT_THUMB			= 0x0040,
		PAD_RIGHT_THUMB			= 0x0080,
		PAD_LEFT_SHOULDER		= 0x0100,
		PAD_RIGHT_SHOULDER	= 0x0200,
		PAD_A								= 0x1000,
		PAD_B								= 0x2000,
		PAD_X								= 0x4000,
		PAD_Y								= 0x8000
	};

	const Real GP_PI = 3.14159265358979f;

	//---------------------------------------------------------------------------
	Real clampReal( Real v, Real lo, Real hi )
	{
		if( v < lo ) return lo;
		if( v > hi ) return hi;
		return v;
	}

	//---------------------------------------------------------------------------
	/** Radial dead zone with rescaling, result is -1..1 and +y is up */
	void normalizeStick( SHORT rawX, SHORT rawY, Real deadZone, Real &outX, Real &outY )
	{
		Real x = clampReal( (Real)rawX / 32767.0f, -1.0f, 1.0f );
		Real y = clampReal( (Real)rawY / 32767.0f, -1.0f, 1.0f );
		Real mag = (Real)sqrt( x * x + y * y );
		if( mag <= deadZone || mag <= 0.0001f )
		{
			outX = 0.0f;
			outY = 0.0f;
			return;
		}
		Real scaled = (mag - deadZone) / (1.0f - deadZone);
		if( scaled > 1.0f )
			scaled = 1.0f;
		outX = x / mag * scaled;
		outY = y / mag * scaled;
	}

	//---------------------------------------------------------------------------
	/** Apply a response curve to a stick vector, keeping its direction */
	void curveStick( Real x, Real y, Real exponent, Real &outX, Real &outY )
	{
		Real mag = (Real)sqrt( x * x + y * y );
		if( mag <= 0.0001f )
		{
			outX = 0.0f;
			outY = 0.0f;
			return;
		}
		Real curved = (Real)pow( mag, exponent );
		outX = x / mag * curved;
		outY = y / mag * curved;
	}

	//---------------------------------------------------------------------------
	Real wrapAngle( Real a )
	{
		while( a > GP_PI ) a -= 2.0f * GP_PI;
		while( a < -GP_PI ) a += 2.0f * GP_PI;
		return a;
	}

	//---------------------------------------------------------------------------
	void appendMeta( GameMessage::Type type )
	{
		if( TheMessageStream )
			TheMessageStream->appendMessage( type );
	}

	//---------------------------------------------------------------------------
	Bool isWindowShown( GameWindow *window )
	{
		for( GameWindow *w = window; w; w = w->winGetParent() )
		{
			if( w->winIsHidden() )
				return FALSE;
		}
		return window != nullptr;
	}

	//---------------------------------------------------------------------------
	GameWindow *findWindow( const AsciiString &name )
	{
		if( TheWindowManager == nullptr || TheNameKeyGenerator == nullptr )
			return nullptr;
		return TheWindowManager->winGetWindowFromId( nullptr, TheNameKeyGenerator->nameToKey( name ) );
	}

	//---------------------------------------------------------------------------
	void drawCircle( Real cx, Real cy, Real radius, Real width, Color color )
	{
		const Int segments = 40;
		Real prevX = cx + radius;
		Real prevY = cy;
		for( Int i = 1; i <= segments; ++i )
		{
			Real a = (2.0f * GP_PI * i) / segments;
			Real x = cx + (Real)cos( a ) * radius;
			Real y = cy + (Real)sin( a ) * radius;
			TheDisplay->drawLine( (Int)prevX, (Int)prevY, (Int)x, (Int)y, width, color );
			prevX = x;
			prevY = y;
		}
	}

	//---------------------------------------------------------------------------
	/** Region iteration callback: collect my own selectable units (optionally in a circle) */
	Bool pickCallback( Drawable *draw, void *userData )
	{
		Win32Gamepad::PickContext *ctx = (Win32Gamepad::PickContext *)userData;
		if( draw == nullptr || ctx->count >= Win32Gamepad::MAX_PICKED )
			return FALSE;

		// same rules as a mouse drag selection (own units only, no structures, not hidden, ...)
		if( !CanSelectDrawable( draw, TRUE ) )
			return FALSE;

		const Object *obj = draw->getObject();
		if( obj == nullptr || !obj->isLocallyControlled() || obj->getContainedBy() != nullptr )
			return FALSE;

		if( ctx->excludeWorkers &&
				( obj->isKindOf( KINDOF_DOZER ) || obj->isKindOf( KINDOF_HARVESTER ) || obj->isKindOf( KINDOF_IGNORES_SELECT_ALL ) ) )
			return FALSE;

		if( ctx->radiusSq > 0.0f )
		{
			ICoord2D screen;
			if( !TheTacticalView->worldToScreen( draw->getPosition(), &screen ) )
				return FALSE;
			Real dx = (Real)screen.x - ctx->centerX;
			Real dy = (Real)screen.y - ctx->centerY;
			if( dx * dx + dy * dy > ctx->radiusSq )
				return FALSE;
		}

		UnsignedInt id = (UnsignedInt)draw->getID();
		for( Int i = 0; i < ctx->count; ++i )
		{
			if( ctx->ids[ i ] == id )
				return FALSE;
		}
		ctx->ids[ ctx->count++ ] = id;
		return TRUE;
	}

	//---------------------------------------------------------------------------
	void trimLine( char *s )
	{
		char *end = s + strlen( s );
		while( end > s && ( end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t' ) )
			*--end = 0;
	}
}

///////////////////////////////////////////////////////////////////////////////
// Construction
///////////////////////////////////////////////////////////////////////////////

//-------------------------------------------------------------------------------------------------
Win32Gamepad::Win32Gamepad()
{
	m_xinputDll = nullptr;
	m_xinputGetState = nullptr;
	m_xinputSetState = nullptr;
	m_userIndex = -1;
	m_nextScanTime = 0;
	m_connected = FALSE;

	m_buttons = 0;
	m_prevButtons = 0;
	m_lx = m_ly = m_rx = m_ry = 0.0f;
	m_lt = m_rt = 0.0f;
	m_ltDown = m_rtDown = FALSE;
	m_prevLtDown = m_prevRtDown = FALSE;

	m_rumbleEndTime = 0;
	m_rumbleActive = FALSE;

	m_cursorX = m_cursorY = 0.0f;
	m_lastSentX = m_lastSentY = -1;
	m_cursorValid = FALSE;
	m_fullDeflectionTime = 0.0f;

	m_aPhase = PHASE_IDLE;
	m_aDownTime = 0;
	m_lastTapTime = 0;
	m_lastTapX = m_lastTapY = 0;
	m_yPhase = PHASE_IDLE;
	m_yDownTime = 0;
	m_preferSelectionSent = FALSE;
	m_forceAttackSent = FALSE;

	memset( &m_paint, 0, sizeof( m_paint ) );
	m_paintRadius = 0.0f;

	m_radialType = RADIAL_NONE;
	m_radialButton = 0;
	m_radialOpenTime = 0;
	m_radialSticky = FALSE;
	m_radialHighlight = -1;
	m_numRadialItems = 0;
	for( Int i = 0; i < MAX_RADIAL_ITEMS; ++i )
	{
		m_radialItems[ i ].window = nullptr;
		m_radialItems[ i ].image = nullptr;
		m_radialItems[ i ].enabled = FALSE;
	}

	m_wheelAccum = 0.0f;

	m_labelString = nullptr;
	m_hintString = nullptr;
	m_labelWindow = nullptr;
	m_hintType = -1;

	m_lastUpdateTime = 0;

	// defaults, can be overridden by GamepadSettings.ini
	m_settings.stickDeadZone = 0.24f;
	m_settings.triggerThreshold = 0.35f;
	m_settings.cursorSpeed = 0.9f;
	m_settings.cursorBoost = 1.8f;
	m_settings.cursorCurve = 1.8f;
	m_settings.magnetism = 0.5f;
	m_settings.cameraPanSpeed = 0.8f;
	m_settings.zoomSpeed = 1.0f;
	m_settings.rotateSpeed = 1.0f;
	m_settings.invertZoom = FALSE;
	m_settings.centeredCursor = FALSE;
	m_settings.rumble = TRUE;
	m_settings.holdTimeMs = 220;
	m_settings.paintRadiusMin = 0.04f;
	m_settings.paintRadiusMax = 0.18f;
}

//-------------------------------------------------------------------------------------------------
Win32Gamepad::~Win32Gamepad()
{
	setRumble( 0.0f, 0.0f, 0 );
	updateRumble( 0xFFFFFFFF );

	if( TheKeyboard )
		TheKeyboard->setExternalModifiers( KEY_STATE_NONE );

	if( TheDisplayStringManager )
	{
		if( m_labelString )
			TheDisplayStringManager->freeDisplayString( m_labelString );
		if( m_hintString )
			TheDisplayStringManager->freeDisplayString( m_hintString );
	}
	m_labelString = nullptr;
	m_hintString = nullptr;

	unloadXInput();
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::init()
{
	loadSettings();
	loadXInput();
}

//-------------------------------------------------------------------------------------------------
/** Called when a game is reset; window pointers and drawables are no longer valid */
void Win32Gamepad::reset()
{
	closeRadial();
	m_aPhase = PHASE_IDLE;
	m_yPhase = PHASE_IDLE;
	m_paint.count = 0;
	m_preferSelectionSent = FALSE;
	m_forceAttackSent = FALSE;
	m_labelWindow = nullptr;
	if( TheKeyboard )
		TheKeyboard->setExternalModifiers( KEY_STATE_NONE );
}

///////////////////////////////////////////////////////////////////////////////
// Controller
///////////////////////////////////////////////////////////////////////////////

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::loadXInput()
{
	static const char *const dllNames[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
	for( Int i = 0; i < 3 && m_xinputDll == nullptr; ++i )
		m_xinputDll = LoadLibraryA( dllNames[ i ] );

	if( m_xinputDll )
	{
		m_xinputGetState = (void *)GetProcAddress( m_xinputDll, "XInputGetState" );
		m_xinputSetState = (void *)GetProcAddress( m_xinputDll, "XInputSetState" );
	}
	DEBUG_LOG(( "Win32Gamepad: XInput %s", m_xinputGetState ? "loaded" : "not available" ));
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::unloadXInput()
{
	if( m_xinputDll )
		FreeLibrary( m_xinputDll );
	m_xinputDll = nullptr;
	m_xinputGetState = nullptr;
	m_xinputSetState = nullptr;
}

//-------------------------------------------------------------------------------------------------
/** Read optional "key = value" tuning from GamepadSettings.ini in the game folder */
void Win32Gamepad::loadSettings()
{
	FILE *file = fopen( "GamepadSettings.ini", "rt" );
	if( file == nullptr )
		return;

	char line[ 256 ];
	while( fgets( line, sizeof( line ), file ) )
	{
		trimLine( line );
		char *p = line;
		while( *p == ' ' || *p == '\t' )
			++p;
		if( *p == 0 || *p == ';' || *p == '#' || *p == '[' )
			continue;

		char *eq = strchr( p, '=' );
		if( eq == nullptr )
			continue;
		*eq = 0;
		char *key = p;
		char *value = eq + 1;
		trimLine( key );
		while( *value == ' ' || *value == '\t' )
			++value;

		Real v = (Real)atof( value );
		Bool b = ( v != 0.0f ) || _stricmp( value, "yes" ) == 0 || _stricmp( value, "true" ) == 0;

		if( _stricmp( key, "DeadZone" ) == 0 )							m_settings.stickDeadZone = clampReal( v, 0.0f, 0.9f );
		else if( _stricmp( key, "TriggerThreshold" ) == 0 )	m_settings.triggerThreshold = clampReal( v, 0.05f, 0.95f );
		else if( _stricmp( key, "CursorSpeed" ) == 0 )			m_settings.cursorSpeed = clampReal( v, 0.1f, 5.0f );
		else if( _stricmp( key, "CursorBoost" ) == 0 )			m_settings.cursorBoost = clampReal( v, 1.0f, 5.0f );
		else if( _stricmp( key, "CursorCurve" ) == 0 )			m_settings.cursorCurve = clampReal( v, 1.0f, 4.0f );
		else if( _stricmp( key, "Magnetism" ) == 0 )				m_settings.magnetism = clampReal( v, 0.0f, 1.0f );
		else if( _stricmp( key, "CameraPanSpeed" ) == 0 )		m_settings.cameraPanSpeed = clampReal( v, 0.05f, 5.0f );
		else if( _stricmp( key, "ZoomSpeed" ) == 0 )				m_settings.zoomSpeed = clampReal( v, 0.05f, 5.0f );
		else if( _stricmp( key, "RotateSpeed" ) == 0 )			m_settings.rotateSpeed = clampReal( v, 0.05f, 5.0f );
		else if( _stricmp( key, "InvertZoom" ) == 0 )				m_settings.invertZoom = b;
		else if( _stricmp( key, "CenteredCursor" ) == 0 )		m_settings.centeredCursor = b;
		else if( _stricmp( key, "Rumble" ) == 0 )						m_settings.rumble = b;
		else if( _stricmp( key, "HoldTimeMs" ) == 0 )				m_settings.holdTimeMs = (UnsignedInt)clampReal( v, 80.0f, 1000.0f );
		else if( _stricmp( key, "PaintRadiusMin" ) == 0 )		m_settings.paintRadiusMin = clampReal( v, 0.01f, 0.5f );
		else if( _stricmp( key, "PaintRadiusMax" ) == 0 )		m_settings.paintRadiusMax = clampReal( v, 0.01f, 0.5f );
	}
	fclose( file );

	if( m_settings.paintRadiusMax < m_settings.paintRadiusMin )
		m_settings.paintRadiusMax = m_settings.paintRadiusMin;
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::pollController( UnsignedInt now )
{
	m_prevButtons = m_buttons;
	m_prevLtDown = m_ltDown;
	m_prevRtDown = m_rtDown;

	Bool wasConnected = m_connected;
	Bool ok = FALSE;
	GP_XINPUT_STATE state;
	memset( &state, 0, sizeof( state ) );

	if( m_xinputGetState )
	{
		XInputGetStateFunc getState = (XInputGetStateFunc)m_xinputGetState;

		if( m_userIndex >= 0 )
		{
			ok = ( getState( (DWORD)m_userIndex, &state ) == ERROR_SUCCESS );
			if( !ok )
			{
				m_userIndex = -1;
				m_nextScanTime = now + 1000;
			}
		}

		// polling empty slots is slow, so only look for a new controller now and then
		if( !ok && m_userIndex < 0 && (Int)( now - m_nextScanTime ) >= 0 )
		{
			for( Int i = 0; i < 4; ++i )
			{
				if( getState( (DWORD)i, &state ) == ERROR_SUCCESS )
				{
					m_userIndex = i;
					ok = TRUE;
					break;
				}
			}
			if( !ok )
				m_nextScanTime = now + 1500;
		}
	}

	m_connected = ok;
	if( !ok )
	{
		m_buttons = 0;
		m_lx = m_ly = m_rx = m_ry = 0.0f;
		m_lt = m_rt = 0.0f;
		m_ltDown = m_rtDown = FALSE;
		return;
	}

	m_buttons = state.Gamepad.wButtons;
	normalizeStick( state.Gamepad.sThumbLX, state.Gamepad.sThumbLY, m_settings.stickDeadZone, m_lx, m_ly );
	normalizeStick( state.Gamepad.sThumbRX, state.Gamepad.sThumbRY, m_settings.stickDeadZone, m_rx, m_ry );
	m_lt = state.Gamepad.bLeftTrigger / 255.0f;
	m_rt = state.Gamepad.bRightTrigger / 255.0f;

	// small hysteresis so a trigger resting on the threshold does not flicker
	Real threshold = m_settings.triggerThreshold;
	m_ltDown = m_ltDown ? ( m_lt > threshold * 0.7f ) : ( m_lt >= threshold );
	m_rtDown = m_rtDown ? ( m_rt > threshold * 0.7f ) : ( m_rt >= threshold );

	if( !wasConnected )
	{
		DEBUG_LOG(( "Win32Gamepad: controller connected in slot %d", m_userIndex ));
		if( TheInGameUI && isInGame() )
			TheInGameUI->messageNoFormat( UnicodeString( L"Controller connected" ) );
		setRumble( 0.3f, 0.3f, 150 );
	}
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::setRumble( Real left, Real right, UnsignedInt durationMs )
{
	if( m_xinputSetState == nullptr || m_userIndex < 0 )
		return;
	if( !m_settings.rumble && ( left > 0.0f || right > 0.0f ) )
		return;

	GP_XINPUT_VIBRATION vibration;
	vibration.wLeftMotorSpeed = (WORD)( clampReal( left, 0.0f, 1.0f ) * 65535.0f );
	vibration.wRightMotorSpeed = (WORD)( clampReal( right, 0.0f, 1.0f ) * 65535.0f );
	( (XInputSetStateFunc)m_xinputSetState )( (DWORD)m_userIndex, &vibration );

	m_rumbleActive = ( vibration.wLeftMotorSpeed != 0 || vibration.wRightMotorSpeed != 0 );
	m_rumbleEndTime = timeGetTime() + durationMs;
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::updateRumble( UnsignedInt now )
{
	if( m_rumbleActive && (Int)( now - m_rumbleEndTime ) >= 0 )
	{
		m_rumbleActive = FALSE;
		if( m_xinputSetState && m_userIndex >= 0 )
		{
			GP_XINPUT_VIBRATION vibration;
			vibration.wLeftMotorSpeed = 0;
			vibration.wRightMotorSpeed = 0;
			( (XInputSetStateFunc)m_xinputSetState )( (DWORD)m_userIndex, &vibration );
		}
	}
}

///////////////////////////////////////////////////////////////////////////////
// Game state
///////////////////////////////////////////////////////////////////////////////

//-------------------------------------------------------------------------------------------------
/** In a real match (not the animated main menu background) */
Bool Win32Gamepad::isInGame() const
{
	return TheGameLogic && TheGameLogic->isInGame() && !TheGameLogic->isInShellGame() &&
				 TheInGameUI && TheTacticalView;
}

//-------------------------------------------------------------------------------------------------
/** TRUE when the gamepad should act as a plain mouse (menus, in game menus, cinematics) */
Bool Win32Gamepad::isMenuMode() const
{
	if( !isInGame() )
		return TRUE;
	if( TheShell && TheShell->isShellActive() )
		return TRUE;
	if( TheInGameUI->isQuitMenuVisible() )
		return TRUE;
	if( !TheInGameUI->getInputEnabled() )
		return TRUE;
	return FALSE;
}

//-------------------------------------------------------------------------------------------------
/** TRUE when the cursor is over an opaque GUI window (command bar, dialog, ...) */
Bool Win32Gamepad::isCursorOverGUI() const
{
	if( TheWindowManager == nullptr )
		return FALSE;

	GameWindow *window = TheWindowManager->getWindowUnderCursor( m_lastSentX, m_lastSentY );
	while( window )
	{
		if( !BitIsSet( window->winGetStatus(), WIN_STATUS_SEE_THRU ) )
			return TRUE;
		window = window->winGetParent();
	}
	return FALSE;
}

//-------------------------------------------------------------------------------------------------
/** Situations where A must behave exactly like the left mouse button (press = down, release = up) */
Bool Win32Gamepad::wantsRawLeftButton() const
{
	if( isMenuMode() || isCursorOverGUI() )
		return TRUE;

	// placing a structure (click, or click and drag to rotate) or targeting a special power
	if( TheInGameUI->getPendingPlaceType() != nullptr || TheInGameUI->getGUICommand() != nullptr )
		return TRUE;

	return FALSE;
}

///////////////////////////////////////////////////////////////////////////////
// Mouse emulation
///////////////////////////////////////////////////////////////////////////////

//-------------------------------------------------------------------------------------------------
/** Keep our cursor in sync with the real mouse, so mouse and gamepad can be mixed */
void Win32Gamepad::syncCursorWithMouse( Bool stickActive )
{
	const MouseIO *io = TheMouse->getMouseStatus();

	if( !m_cursorValid )
	{
		m_cursorX = (Real)io->pos.x;
		m_cursorY = (Real)io->pos.y;
		m_lastSentX = io->pos.x;
		m_lastSentY = io->pos.y;
		m_cursorValid = TRUE;
		return;
	}

	if( !stickActive && ( abs( io->pos.x - m_lastSentX ) > 1 || abs( io->pos.y - m_lastSentY ) > 1 ) )
	{
		// the real mouse moved
		m_cursorX = (Real)io->pos.x;
		m_cursorY = (Real)io->pos.y;
		m_lastSentX = io->pos.x;
		m_lastSentY = io->pos.y;
	}
}

//-------------------------------------------------------------------------------------------------
/** Put a mouse event in the Win32 mouse buffer, exactly like the window procedure does */
void Win32Gamepad::sendMouseEvent( UINT msg )
{
	if( TheWin32Mouse == nullptr )
		return;

	LPARAM lParam = MAKELPARAM( (WORD)m_lastSentX, (WORD)m_lastSentY );
	TheWin32Mouse->addWin32Event( msg, 0, lParam, GetTickCount() );
}

//-------------------------------------------------------------------------------------------------
/** Mouse wheel, used to scroll lists in menus. Wheel messages carry screen coordinates */
void Win32Gamepad::sendMouseWheel( Int delta )
{
	if( TheWin32Mouse == nullptr )
		return;

	POINT p;
	p.x = m_lastSentX;
	p.y = m_lastSentY;
	ClientToScreen( ApplicationHWnd, &p );

	WPARAM wParam = MAKEWPARAM( 0, (WORD)(Short)delta );
	LPARAM lParam = MAKELPARAM( (WORD)p.x, (WORD)p.y );
	TheWin32Mouse->addWin32Event( 0x020A /*WM_MOUSEWHEEL*/, wParam, lParam, GetTickCount() );
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::moveCursorTo( Int x, Int y )
{
	if( x == m_lastSentX && y == m_lastSentY )
		return;

	m_lastSentX = x;
	m_lastSentY = y;
	sendMouseEvent( WM_MOUSEMOVE );

	// keep the operating system cursor in the same place (hardware cursor and real mouse)
	POINT p;
	p.x = x;
	p.y = y;
	ClientToScreen( ApplicationHWnd, &p );
	SetCursorPos( p.x, p.y );
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::clampCursor( Bool inGame )
{
	// stay just inside the native edge scroll area in game, we do our own analog edge panning
	Real margin = inGame ? 4.0f : 0.0f;
	Real maxX = (Real)TheDisplay->getWidth() - 1.0f - margin;
	Real maxY = (Real)TheDisplay->getHeight() - 1.0f - margin;
	m_cursorX = clampReal( m_cursorX, margin, maxX );
	m_cursorY = clampReal( m_cursorY, margin, maxY );
}

///////////////////////////////////////////////////////////////////////////////
// Per frame update
///////////////////////////////////////////////////////////////////////////////

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::update()
{
	UnsignedInt now = timeGetTime();
	Real dt = 0.0f;
	if( m_lastUpdateTime != 0 )
		dt = clampReal( (Real)( now - m_lastUpdateTime ) / 1000.0f, 0.0f, 0.1f );
	m_lastUpdateTime = now;

	pollController( now );
	updateRumble( now );

	if( !m_connected || TheWin32Mouse == nullptr || TheMouse == nullptr || TheDisplay == nullptr )
	{
		releaseEverything();
		return;
	}

	// never move the cursor or click while another application has the focus
	if( GetForegroundWindow() != ApplicationHWnd )
	{
		releaseEverything();
		m_cursorValid = FALSE;
		return;
	}

	const Bool inGame = isInGame();
	const Bool playing = inGame && !isMenuMode();

	if( !playing )
	{
		if( m_radialType != RADIAL_NONE )
			closeRadial();
		if( m_aPhase == PHASE_PENDING || m_aPhase == PHASE_HOLD )
			m_aPhase = PHASE_IDLE;
		m_yPhase = PHASE_IDLE;
	}

	const Bool stickActive = ( m_lx != 0.0f || m_ly != 0.0f ) || ( playing && m_settings.centeredCursor );
	syncCursorWithMouse( stickActive );

	updateModifiers( playing );

	if( m_radialType != RADIAL_NONE )
	{
		updateRadial( now );
		return;
	}

	updateCursorAndCamera( dt, playing );
	updateLeftButton( now, dt, playing );
	updateButtons( now, playing );
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::updateCursorAndCamera( Real dt, Bool playing )
{
	const Real width = (Real)TheDisplay->getWidth();
	const Real height = (Real)TheDisplay->getHeight();

	// left stick, with response curve and a speed boost when held at full deflection
	Real lx, ly;
	curveStick( m_lx, m_ly, m_settings.cursorCurve, lx, ly );
	const Real mag = (Real)sqrt( m_lx * m_lx + m_ly * m_ly );

	if( mag > 0.95f )
		m_fullDeflectionTime += dt;
	else
		m_fullDeflectionTime = 0.0f;

	Real boost = 1.0f;
	if( m_fullDeflectionTime > 0.35f )
		boost = 1.0f + ( m_settings.cursorBoost - 1.0f ) * clampReal( ( m_fullDeflectionTime - 0.35f ) / 0.5f, 0.0f, 1.0f );

	// only touch the cursor when the gamepad moves it, so a real mouse keeps working normally
	// (e.g. mouse edge scrolling while a controller is plugged in)
	Bool cursorMoved = FALSE;

	if( playing && m_settings.centeredCursor )
	{
		// cursor stays in the middle of the screen, left stick moves the camera
		m_cursorX = width * 0.5f;
		m_cursorY = height * 0.5f;
		panCamera( lx * boost, -ly * boost, dt );
		cursorMoved = TRUE;
	}
	else if( mag > 0.0f )
	{
		Real speedScale = 1.0f;
		Drawable *hover = nullptr;

		// "magnetism": slow down over units so they are easy to pick
		if( playing && m_settings.magnetism > 0.0f && !isCursorOverGUI() )
		{
			ICoord2D pos;
			pos.x = m_lastSentX;
			pos.y = m_lastSentY;
			hover = TheTacticalView->pickDrawable( &pos, FALSE, PICK_TYPE_SELECTABLE );
			if( hover )
				speedScale = 1.0f - 0.55f * m_settings.magnetism;
		}

		const Real speed = m_settings.cursorSpeed * height * boost * speedScale;
		Real newX = m_cursorX + lx * speed * dt;
		Real newY = m_cursorY - ly * speed * dt;

		if( playing )
		{
			// pushing against the screen edge pans the camera
			const Real margin = 4.0f;
			Real panX = 0.0f;
			Real panY = 0.0f;
			if( ( newX <= margin && lx < 0.0f ) || ( newX >= width - 1.0f - margin && lx > 0.0f ) )
				panX = lx;
			if( ( newY <= margin && ly > 0.0f ) || ( newY >= height - 1.0f - margin && ly < 0.0f ) )
				panY = -ly;
			if( panX != 0.0f || panY != 0.0f )
				panCamera( panX * boost, panY * boost, dt );

			// gentle pull towards the unit under the cursor while the stick moves slowly
			if( hover && mag < 0.35f )
			{
				ICoord2D screen;
				if( TheTacticalView->worldToScreen( hover->getPosition(), &screen ) )
				{
					Real dx = (Real)screen.x - newX;
					Real dy = (Real)screen.y - newY;
					if( dx * dx + dy * dy < 48.0f * 48.0f )
					{
						Real k = clampReal( dt * 4.0f * m_settings.magnetism, 0.0f, 1.0f );
						newX += dx * k;
						newY += dy * k;
					}
				}
			}
		}

		m_cursorX = newX;
		m_cursorY = newY;
		cursorMoved = TRUE;
	}

	if( cursorMoved )
	{
		clampCursor( playing );
		moveCursorTo( (Int)( m_cursorX + 0.5f ), (Int)( m_cursorY + 0.5f ) );
	}

	if( playing )
	{
		if( m_ltDown )
		{
			// LT + right stick: zoom and rotate
			Real zoom = m_settings.invertZoom ? m_ry : -m_ry;
			if( zoom != 0.0f )
				TheTacticalView->userZoom( zoom * 45.0f * m_settings.zoomSpeed * dt );
			if( m_rx != 0.0f )
				TheTacticalView->userSetAngle( TheTacticalView->getAngle() + m_rx * 1.8f * m_settings.rotateSpeed * dt );
		}
		else if( m_rx != 0.0f || m_ry != 0.0f )
		{
			Real rx, ry;
			curveStick( m_rx, m_ry, 1.5f, rx, ry );
			panCamera( rx, -ry, dt );
		}
	}
	else
	{
		// menus: right stick up/down scrolls lists like a mouse wheel
		m_wheelAccum += m_ry * dt * 10.0f;
		while( m_wheelAccum >= 1.0f )
		{
			sendMouseWheel( MOUSE_WHEEL_DELTA );
			m_wheelAccum -= 1.0f;
		}
		while( m_wheelAccum <= -1.0f )
		{
			sendMouseWheel( -MOUSE_WHEEL_DELTA );
			m_wheelAccum += 1.0f;
		}
		if( m_ry == 0.0f )
			m_wheelAccum = 0.0f;
	}
}

//-------------------------------------------------------------------------------------------------
/** dx/dy in screen directions (+x right, +y down), -1..1 */
void Win32Gamepad::panCamera( Real dx, Real dy, Real dt )
{
	if( TheTacticalView == nullptr || TheGlobalData == nullptr )
		return;

	// full deflection scrolls as fast as the keyboard scrolling of the game (incl. its speed slider)
	const Real base = 30.0f * 200.0f * TheGlobalData->m_keyboardScrollFactor * m_settings.cameraPanSpeed * dt;

	Coord2D offset;
	offset.x = dx * base * TheGlobalData->m_horizontalScrollSpeedFactor;
	offset.y = dy * base * TheGlobalData->m_verticalScrollSpeedFactor;
	if( offset.x != 0.0f || offset.y != 0.0f )
		TheTacticalView->userScrollBy( &offset );
}

//-------------------------------------------------------------------------------------------------
/** LT = shift (add to selection), RT = ctrl (force attack), same messages as the keyboard */
void Win32Gamepad::updateModifiers( Bool playing )
{
	const Bool wantPrefer = playing && m_ltDown;
	const Bool wantForce = playing && m_rtDown;

	if( wantPrefer != m_preferSelectionSent )
	{
		appendMeta( wantPrefer ? GameMessage::MSG_META_BEGIN_PREFER_SELECTION : GameMessage::MSG_META_END_PREFER_SELECTION );
		m_preferSelectionSent = wantPrefer;
	}

	if( wantForce != m_forceAttackSent )
	{
		appendMeta( wantForce ? GameMessage::MSG_META_BEGIN_FORCEATTACK : GameMessage::MSG_META_END_FORCEATTACK );
		m_forceAttackSent = wantForce;
	}

	if( TheKeyboard )
	{
		KeyState mods = KEY_STATE_NONE;
		if( wantPrefer )
			mods |= KEY_STATE_LSHIFT;
		if( wantForce )
			mods |= KEY_STATE_LCONTROL;
		TheKeyboard->setExternalModifiers( mods );
	}
}

//-------------------------------------------------------------------------------------------------
/** A button: tap = click, double tap = double click, hold = paint select */
void Win32Gamepad::updateLeftButton( UnsignedInt now, Real dt, Bool playing )
{
	if( wasPressed( PAD_A ) )
	{
		if( !playing || wantsRawLeftButton() )
		{
			sendMouseEvent( WM_LBUTTONDOWN );
			m_aPhase = PHASE_RAW;
		}
		else
		{
			m_aPhase = PHASE_PENDING;
			m_aDownTime = now;
		}
	}
	else if( isDown( PAD_A ) )
	{
		if( m_aPhase == PHASE_PENDING && now - m_aDownTime >= m_settings.holdTimeMs )
		{
			m_aPhase = PHASE_HOLD;
			m_paint.count = 0;
			m_paintRadius = m_settings.paintRadiusMin * (Real)TheDisplay->getHeight();
			setRumble( 0.12f, 0.12f, 60 );
		}

		if( m_aPhase == PHASE_HOLD )
		{
			// the circle grows while held, every unit it touches stays picked ("paint select")
			const Real height = (Real)TheDisplay->getHeight();
			const Real maxRadius = m_settings.paintRadiusMax * height;
			const Real growPerSecond = ( m_settings.paintRadiusMax - m_settings.paintRadiusMin ) * height / 0.8f;
			m_paintRadius = clampReal( m_paintRadius + growPerSecond * dt, 0.0f, maxRadius );
			paintSelectAccumulate();
		}
	}
	else if( wasReleased( PAD_A ) )
	{
		switch( m_aPhase )
		{
			case PHASE_RAW:
				sendMouseEvent( WM_LBUTTONUP );
				break;

			case PHASE_PENDING:
			{
				const UnsignedInt doubleClickMs = TheGlobalData ? TheGlobalData->m_doubleClickTimeMS : 500;
				if( m_lastTapTime != 0 && now - m_lastTapTime <= doubleClickMs &&
						abs( m_lastSentX - m_lastTapX ) <= 12 && abs( m_lastSentY - m_lastTapY ) <= 12 )
				{
					// same sequence windows produces: down, up, double click, up
					sendMouseEvent( WM_LBUTTONDBLCLK );
					sendMouseEvent( WM_LBUTTONUP );
					m_lastTapTime = 0;
				}
				else
				{
					sendMouseEvent( WM_LBUTTONDOWN );
					sendMouseEvent( WM_LBUTTONUP );
					m_lastTapTime = now;
					m_lastTapX = m_lastSentX;
					m_lastTapY = m_lastSentY;
				}
				break;
			}

			case PHASE_HOLD:
				if( m_paint.count > 0 )
					commitPicked( m_paint, TheInGameUI->isInPreferSelectionMode() );
				m_paint.count = 0;
				break;

			default:
				break;
		}
		m_aPhase = PHASE_IDLE;
	}
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::updateButtons( UnsignedInt now, Bool playing )
{
	// B: right click (cancel, deselect)
	if( wasPressed( PAD_B ) )
	{
		if( m_aPhase == PHASE_HOLD || m_aPhase == PHASE_PENDING )
		{
			// cancel a paint selection in progress
			m_aPhase = PHASE_IDLE;
			m_paint.count = 0;
		}
		else
		{
			sendMouseEvent( WM_RBUTTONDOWN );
			sendMouseEvent( WM_RBUTTONUP );
		}
	}

	if( !playing )
	{
		// menus: d-pad up/down scroll like the mouse wheel
		if( wasPressed( PAD_DPAD_UP ) )
			sendMouseWheel( MOUSE_WHEEL_DELTA );
		if( wasPressed( PAD_DPAD_DOWN ) )
			sendMouseWheel( -MOUSE_WHEEL_DELTA );

		// start toggles the in game options menu off again
		if( wasPressed( PAD_START ) && isInGame() )
			appendMeta( GameMessage::MSG_META_OPTIONS );
		return;
	}

	// X: attack move
	if( wasPressed( PAD_X ) && TheInGameUI->getSelectCount() > 0 )
		appendMeta( GameMessage::MSG_META_TOGGLE_ATTACKMOVE );

	// Y: tap = all units on screen, hold = all units on the map
	if( wasPressed( PAD_Y ) )
	{
		m_yPhase = PHASE_PENDING;
		m_yDownTime = now;
	}
	else if( isDown( PAD_Y ) )
	{
		if( m_yPhase == PHASE_PENDING && now - m_yDownTime >= m_settings.holdTimeMs * 2 )
		{
			appendMeta( GameMessage::MSG_META_SELECT_ALL );
			setRumble( 0.2f, 0.2f, 80 );
			m_yPhase = PHASE_HOLD;
		}
	}
	else if( wasReleased( PAD_Y ) )
	{
		if( m_yPhase == PHASE_PENDING )
			selectAllOnScreen();
		m_yPhase = PHASE_IDLE;
	}

	// radial menus
	if( wasPressed( PAD_RIGHT_SHOULDER ) )
	{
		openRadial( RADIAL_COMMANDS, PAD_RIGHT_SHOULDER, now );
		return;
	}
	if( wasPressed( PAD_LEFT_SHOULDER ) )
	{
		openRadial( RADIAL_POWERS, PAD_LEFT_SHOULDER, now );
		return;
	}

	// d-pad: control groups 1-4
	static const WORD dpadButtons[ 4 ] = { PAD_DPAD_UP, PAD_DPAD_RIGHT, PAD_DPAD_DOWN, PAD_DPAD_LEFT };
	for( Int i = 0; i < 4; ++i )
	{
		if( !wasPressed( dpadButtons[ i ] ) )
			continue;

		const Int group = i + 1;
		GameMessage::Type type;
		if( m_rtDown )
		{
			type = (GameMessage::Type)( GameMessage::MSG_META_CREATE_TEAM0 + group );
			setRumble( 0.25f, 0.25f, 100 );
		}
		else if( m_ltDown )
			type = (GameMessage::Type)( GameMessage::MSG_META_ADD_TEAM0 + group );
		else
			type = (GameMessage::Type)( GameMessage::MSG_META_SELECT_TEAM0 + group );
		appendMeta( type );
	}

	if( wasPressed( PAD_START ) )
		appendMeta( GameMessage::MSG_META_OPTIONS );

	if( wasPressed( PAD_BACK ) )
		appendMeta( GameMessage::MSG_META_VIEW_COMMAND_CENTER );

	if( wasPressed( PAD_LEFT_THUMB ) )
		appendMeta( GameMessage::MSG_META_SELECT_NEXT_IDLE_WORKER );

	if( wasPressed( PAD_RIGHT_THUMB ) )
	{
		if( m_ltDown )
			appendMeta( GameMessage::MSG_META_CAMERA_RESET );
		else
			centerOnSelection();
	}
}

//-------------------------------------------------------------------------------------------------
/** Undo every pressed state, used when the controller disconnects or the game loses focus */
void Win32Gamepad::releaseEverything()
{
	if( m_aPhase == PHASE_RAW )
		sendMouseEvent( WM_LBUTTONUP );
	m_aPhase = PHASE_IDLE;
	m_yPhase = PHASE_IDLE;
	m_paint.count = 0;

	if( m_radialType != RADIAL_NONE )
		closeRadial();

	if( m_preferSelectionSent )
	{
		appendMeta( GameMessage::MSG_META_END_PREFER_SELECTION );
		m_preferSelectionSent = FALSE;
	}
	if( m_forceAttackSent )
	{
		appendMeta( GameMessage::MSG_META_END_FORCEATTACK );
		m_forceAttackSent = FALSE;
	}

	if( TheKeyboard )
		TheKeyboard->setExternalModifiers( KEY_STATE_NONE );

	m_fullDeflectionTime = 0.0f;
	m_wheelAccum = 0.0f;
}

///////////////////////////////////////////////////////////////////////////////
// Selection
///////////////////////////////////////////////////////////////////////////////

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::paintSelectAccumulate()
{
	const Int r = (Int)m_paintRadius + 1;
	IRegion2D region;
	region.lo.x = m_lastSentX - r;
	region.lo.y = m_lastSentY - r;
	region.hi.x = m_lastSentX + r;
	region.hi.y = m_lastSentY + r;

	m_paint.centerX = (Real)m_lastSentX;
	m_paint.centerY = (Real)m_lastSentY;
	m_paint.radiusSq = m_paintRadius * m_paintRadius;
	m_paint.excludeWorkers = FALSE;

	Int before = m_paint.count;
	TheTacticalView->iterateDrawablesInRegion( &region, pickCallback, &m_paint );
	if( m_paint.count > before )
		setRumble( 0.0f, 0.15f, 30 );
}

//-------------------------------------------------------------------------------------------------
/** Select the picked drawables, same messages as a mouse drag selection */
void Win32Gamepad::commitPicked( const PickContext &ctx, Bool addToGroup )
{
	Drawable *list[ MAX_PICKED ];
	Int count = 0;

	Int alreadySelected = addToGroup ? TheInGameUI->getSelectCount() : 0;
	const Int maxSelect = TheInGameUI->getMaxSelectCount();

	for( Int i = 0; i < ctx.count; ++i )
	{
		Drawable *draw = TheGameClient->findDrawableByID( (DrawableID)ctx.ids[ i ] );
		if( draw == nullptr || draw->getObject() == nullptr || !CanSelectDrawable( draw, TRUE ) )
			continue;
		if( addToGroup && draw->isSelected() )
			continue;
		if( maxSelect > 0 && alreadySelected + count >= maxSelect )
			break;
		list[ count++ ] = draw;
	}

	if( count == 0 )
		return;

	if( !addToGroup )
		TheInGameUI->deselectAllDrawables();

	GameMessage *msg = TheMessageStream->appendMessage( GameMessage::MSG_CREATE_SELECTED_GROUP );
	msg->appendBooleanArgument( !addToGroup );
	for( Int j = 0; j < count; ++j )
	{
		msg->appendObjectIDArgument( list[ j ]->getObject()->getID() );
		TheInGameUI->selectDrawable( list[ j ] );
	}

	TheInGameUI->clearAttackMoveToMode();
	setRumble( 0.2f, 0.2f, 70 );
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::selectAllOnScreen()
{
	PickContext ctx;
	memset( &ctx, 0, sizeof( ctx ) );
	ctx.radiusSq = 0.0f;
	ctx.excludeWorkers = TRUE;

	IRegion2D region;
	region.lo.x = 0;
	region.lo.y = 0;
	region.hi.x = TheDisplay->getWidth();
	region.hi.y = TheDisplay->getHeight();

	TheTacticalView->iterateDrawablesInRegion( &region, pickCallback, &ctx );
	commitPicked( ctx, TheInGameUI->isInPreferSelectionMode() );
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::centerOnSelection()
{
	Drawable *draw = TheInGameUI->getFirstSelectedDrawable();
	if( draw )
		TheTacticalView->userLookAt( draw->getPosition() );
}

///////////////////////////////////////////////////////////////////////////////
// Radial menus
///////////////////////////////////////////////////////////////////////////////

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::openRadial( RadialType type, WORD button, UnsignedInt now )
{
	// a paint selection or held click must not continue under the menu
	if( m_aPhase == PHASE_RAW )
		sendMouseEvent( WM_LBUTTONUP );
	m_aPhase = PHASE_IDLE;
	m_paint.count = 0;

	m_radialType = type;
	m_radialButton = button;
	m_radialOpenTime = now;
	m_radialSticky = FALSE;
	m_radialHighlight = -1;
	m_labelWindow = nullptr;

	collectRadialItems();
	if( m_numRadialItems == 0 )
	{
		closeRadial();
		TheInGameUI->messageNoFormat( UnicodeString( type == RADIAL_POWERS ?
			L"No general's powers available" : L"Nothing to command - select a unit or building first" ) );
		return;
	}

	setRumble( 0.1f, 0.1f, 40 );
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::closeRadial()
{
	m_radialType = RADIAL_NONE;
	m_radialButton = 0;
	m_radialHighlight = -1;
	m_numRadialItems = 0;
	m_labelWindow = nullptr;
}

//-------------------------------------------------------------------------------------------------
/** Mirror the buttons that are currently visible on the command bar or generals powers bar */
void Win32Gamepad::collectRadialItems()
{
	m_numRadialItems = 0;
	AsciiString name;

	if( m_radialType == RADIAL_COMMANDS )
	{
		for( Int i = 0; i < MAX_COMMANDS_PER_SET; ++i )
		{
			name.format( "ControlBar.wnd:ButtonCommand%02d", i + 1 );
			addRadialItemFromWindow( findWindow( name ) );
		}
	}
	else if( m_radialType == RADIAL_POWERS )
	{
		Player *player = ThePlayerList ? ThePlayerList->getLocalPlayer() : nullptr;
		const PlayerTemplate *pt = player ? player->getPlayerTemplate() : nullptr;
		if( pt && pt->getSpecialPowerShortcutWinName().isNotEmpty() )
		{
			for( Int i = 0; i < MAX_SPECIAL_POWER_SHORTCUTS; ++i )
			{
				name.format( "%s:ButtonCommand%d", pt->getSpecialPowerShortcutWinName().str(), i + 1 );
				addRadialItemFromWindow( findWindow( name ) );
			}
		}
	}
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::addRadialItemFromWindow( GameWindow *window )
{
	if( window == nullptr || m_numRadialItems >= MAX_RADIAL_ITEMS )
		return;
	if( !isWindowShown( window ) )
		return;

	const CommandButton *command = (const CommandButton *)GadgetButtonGetData( window );
	if( command == nullptr )
		return;

	RadialItem &item = m_radialItems[ m_numRadialItems++ ];
	item.window = window;
	item.image = window->winGetEnabledImage( 0 );
	if( item.image == nullptr )
		item.image = command->getButtonImage();
	item.enabled = window->winGetEnabled();

	item.label.clear();
	if( TheGameText && command->getTextLabel().isNotEmpty() )
	{
		// strip the '&' hotkey markers
		UnicodeString text = TheGameText->fetch( command->getTextLabel().str() );
		for( Int c = 0; c < text.getLength(); ++c )
		{
			WideChar ch = text.getCharAt( c );
			if( ch != L'&' )
				item.label.concat( ch );
		}
	}
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::updateRadial( UnsignedInt now )
{
	// refresh every frame: costs, cooldowns and the selection can change while the menu is open
	GameWindow *highlighted = ( m_radialHighlight >= 0 && m_radialHighlight < m_numRadialItems ) ?
		m_radialItems[ m_radialHighlight ].window : nullptr;

	collectRadialItems();
	if( m_numRadialItems == 0 )
	{
		closeRadial();
		return;
	}

	// keep the highlight on the same button if the list changed
	m_radialHighlight = -1;
	for( Int k = 0; k < m_numRadialItems && highlighted; ++k )
	{
		if( m_radialItems[ k ].window == highlighted )
			m_radialHighlight = k;
	}

	// point with either stick
	Real sx = m_rx;
	Real sy = m_ry;
	if( m_lx * m_lx + m_ly * m_ly > m_rx * m_rx + m_ry * m_ry )
	{
		sx = m_lx;
		sy = m_ly;
	}
	if( sx * sx + sy * sy > 0.5f * 0.5f )
	{
		const Real angle = (Real)atan2( -sy, sx );	// screen space, +y down
		Real bestDiff = 100.0f;
		for( Int i = 0; i < m_numRadialItems; ++i )
		{
			const Real itemAngle = -GP_PI * 0.5f + ( 2.0f * GP_PI * i ) / m_numRadialItems;
			const Real diff = (Real)fabs( wrapAngle( angle - itemAngle ) );
			if( diff < bestDiff )
			{
				bestDiff = diff;
				m_radialHighlight = i;
			}
		}
	}

	// hold the shoulder button, point, release = execute. A quick tap keeps the menu open.
	if( !m_radialSticky && wasReleased( m_radialButton ) )
	{
		if( now - m_radialOpenTime < m_settings.holdTimeMs && m_radialHighlight < 0 )
		{
			m_radialSticky = TRUE;
		}
		else
		{
			if( m_radialHighlight >= 0 )
				executeRadialItem( m_radialHighlight );
			closeRadial();
			return;
		}
	}

	if( m_radialSticky && wasPressed( m_radialButton ) )
	{
		closeRadial();
		return;
	}

	if( wasPressed( PAD_A ) )
	{
		if( m_radialHighlight >= 0 )
			executeRadialItem( m_radialHighlight );
		closeRadial();
		return;
	}

	if( wasPressed( PAD_B ) )
	{
		closeRadial();
		return;
	}

	if( m_radialType == RADIAL_COMMANDS && wasPressed( PAD_X ) )
		cancelLastQueuedProduction();

	// switch directly to the other wheel
	const WORD otherButton = ( m_radialButton == PAD_RIGHT_SHOULDER ) ? (WORD)PAD_LEFT_SHOULDER : (WORD)PAD_RIGHT_SHOULDER;
	if( wasPressed( otherButton ) )
		openRadial( otherButton == PAD_RIGHT_SHOULDER ? RADIAL_COMMANDS : RADIAL_POWERS, otherButton, now );
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::executeRadialItem( Int index )
{
	if( index < 0 || index >= m_numRadialItems )
		return;

	RadialItem &item = m_radialItems[ index ];
	if( item.window == nullptr )
		return;

	if( !item.enabled )
	{
		setRumble( 0.0f, 0.35f, 120 );
		return;
	}

	clickButtonWindow( item.window );
	setRumble( 0.25f, 0.25f, 70 );
}

//-------------------------------------------------------------------------------------------------
/** Cancel the last unit / upgrade in the production queue of the selected building */
void Win32Gamepad::cancelLastQueuedProduction()
{
	AsciiString name;
	for( Int i = MAX_BUILD_QUEUE_BUTTONS; i >= 1; --i )
	{
		name.format( "ControlBar.wnd:ButtonQueue%02d", i );
		GameWindow *window = findWindow( name );
		if( window && isWindowShown( window ) && window->winGetEnabled() && GadgetButtonGetData( window ) )
		{
			clickButtonWindow( window );
			setRumble( 0.0f, 0.25f, 70 );
			return;
		}
	}
}

//-------------------------------------------------------------------------------------------------
/** Click a push button through the window system, exactly like a mouse click on it */
void Win32Gamepad::clickButtonWindow( GameWindow *window )
{
	if( window == nullptr || TheWindowManager == nullptr )
		return;

	GameWindow *owner = window->winGetOwner();
	if( owner == nullptr )
		owner = window->winGetParent();
	if( owner == nullptr )
		return;

	TheWindowManager->winSendSystemMsg( owner, GBM_SELECTED, (WindowMsgData)window, 0 );
}

///////////////////////////////////////////////////////////////////////////////
// Drawing
///////////////////////////////////////////////////////////////////////////////

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::draw()
{
	if( !m_connected || TheDisplay == nullptr || !isInGame() )
		return;

	if( m_aPhase == PHASE_HOLD )
		drawPaintCircle();

	if( m_radialType != RADIAL_NONE )
		drawRadial();
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::ensureDisplayStrings()
{
	if( TheDisplayStringManager == nullptr || TheFontLibrary == nullptr )
		return;

	AsciiString fontName = "Arial";
	Int fontSize = 12;
	if( TheMouse && TheMouse->m_tooltipFontName.isNotEmpty() )
	{
		fontName = TheMouse->m_tooltipFontName;
		if( TheMouse->m_tooltipFontSize > 0 )
			fontSize = TheMouse->m_tooltipFontSize;
	}

	if( m_labelString == nullptr )
	{
		m_labelString = TheDisplayStringManager->newDisplayString();
		if( m_labelString )
			m_labelString->setFont( TheFontLibrary->getFont( fontName, fontSize + 4, TRUE ) );
	}

	if( m_hintString == nullptr )
	{
		m_hintString = TheDisplayStringManager->newDisplayString();
		if( m_hintString )
			m_hintString->setFont( TheFontLibrary->getFont( fontName, fontSize, FALSE ) );
	}
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::drawPaintCircle()
{
	const Color ringColor = GameMakeColor( 120, 255, 120, 230 );
	const Color markColor = GameMakeColor( 120, 255, 120, 255 );

	drawCircle( (Real)m_lastSentX, (Real)m_lastSentY, m_paintRadius, 2.0f, ringColor );
	drawCircle( (Real)m_lastSentX, (Real)m_lastSentY, m_paintRadius - 3.0f, 1.0f, GameMakeColor( 120, 255, 120, 90 ) );

	// mark every unit that will be selected on release
	for( Int i = 0; i < m_paint.count; ++i )
	{
		Drawable *draw = TheGameClient->findDrawableByID( (DrawableID)m_paint.ids[ i ] );
		if( draw == nullptr )
			continue;
		ICoord2D screen;
		if( !TheTacticalView->worldToScreen( draw->getPosition(), &screen ) )
			continue;
		TheDisplay->drawOpenRect( screen.x - 6, screen.y - 6, 12, 12, 2.0f, markColor );
	}
}

//-------------------------------------------------------------------------------------------------
void Win32Gamepad::drawRadial()
{
	ensureDisplayStrings();

	const Int width = TheDisplay->getWidth();
	const Int height = TheDisplay->getHeight();
	const Real cx = width * 0.5f;
	const Real cy = height * 0.5f;
	const Real minDim = (Real)( width < height ? width : height );
	const Real radius = minDim * 0.26f;
	Int iconSize = (Int)( minDim * 0.09f );
	if( iconSize < 32 )
		iconSize = 32;

	// darken the battlefield
	TheDisplay->drawFillRect( 0, 0, width, height, GameMakeColor( 0, 0, 0, 110 ) );
	drawCircle( cx, cy, radius, 2.0f, GameMakeColor( 255, 255, 255, 50 ) );

	for( Int i = 0; i < m_numRadialItems; ++i )
	{
		const RadialItem &item = m_radialItems[ i ];
		const Real angle = -GP_PI * 0.5f + ( 2.0f * GP_PI * i ) / m_numRadialItems;
		const Int ix = (Int)( cx + (Real)cos( angle ) * radius ) - iconSize / 2;
		const Int iy = (Int)( cy + (Real)sin( angle ) * radius ) - iconSize / 2;
		const Bool highlighted = ( i == m_radialHighlight );

		const Int pad = highlighted ? 6 : 3;
		const Color frame = highlighted ? GameMakeColor( 255, 196, 40, 235 ) : GameMakeColor( 15, 15, 15, 210 );
		TheDisplay->drawFillRect( ix - pad, iy - pad, iconSize + pad * 2, iconSize + pad * 2, frame );

		const Color tint = item.enabled ? GameMakeColor( 255, 255, 255, 255 ) : GameMakeColor( 90, 90, 90, 255 );
		if( item.image )
			TheDisplay->drawImage( item.image, ix, iy, ix + iconSize, iy + iconSize, tint );
		else
			TheDisplay->drawFillRect( ix, iy, iconSize, iconSize, GameMakeColor( 60, 60, 60, 255 ) );

		if( highlighted )
		{
			const Int ex = (Int)( cx + (Real)cos( angle ) * ( radius - iconSize * 0.7f ) );
			const Int ey = (Int)( cy + (Real)sin( angle ) * ( radius - iconSize * 0.7f ) );
			TheDisplay->drawLine( (Int)cx, (Int)cy, ex, ey, 3.0f, GameMakeColor( 255, 196, 40, 200 ) );
		}
	}

	// name of the highlighted button in the middle
	if( m_labelString )
	{
		GameWindow *window = ( m_radialHighlight >= 0 ) ? m_radialItems[ m_radialHighlight ].window : nullptr;
		if( window != m_labelWindow )
		{
			m_labelWindow = window;
			m_labelString->setText( window ? m_radialItems[ m_radialHighlight ].label : UnicodeString::TheEmptyString );
		}
		if( window )
		{
			Int tw = 0, th = 0;
			m_labelString->getSize( &tw, &th );
			const Bool enabled = m_radialItems[ m_radialHighlight ].enabled;
			const Color textColor = enabled ? GameMakeColor( 255, 255, 255, 255 ) : GameMakeColor( 170, 170, 170, 255 );
			m_labelString->draw( (Int)cx - tw / 2, (Int)cy - th / 2, textColor, GameMakeColor( 0, 0, 0, 255 ) );
		}
	}

	// button hints under the wheel
	if( m_hintString )
	{
		if( m_hintType != (Int)m_radialType )
		{
			m_hintType = (Int)m_radialType;
			m_hintString->setText( UnicodeString( m_radialType == RADIAL_COMMANDS ?
				L"A: use     B: close     X: cancel last in queue" : L"A: use     B: close" ) );
		}
		Int tw = 0, th = 0;
		m_hintString->getSize( &tw, &th );
		m_hintString->draw( (Int)cx - tw / 2, (Int)( cy + radius ) + iconSize, GameMakeColor( 230, 230, 230, 255 ), GameMakeColor( 0, 0, 0, 255 ) );
	}
}
