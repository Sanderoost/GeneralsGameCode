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

// FILE: Win32Gamepad.h ///////////////////////////////////////////////////////
//
// XInput gamepad support with a console style control scheme inspired by
// Red Alert 3 on Xbox 360 / PS3:
//
//   Left stick ........ moves the camera, the reticle stays in the middle of the screen
//                       (slows down over units). With CenteredCursor = 0: free cursor.
//   Right stick ....... zoom (up/down) and rotate (left/right)
//   A ................. select / context command (tap), select all of type (double tap),
//                       paint select circle (hold)
//   B ................. cancel / deselect (right click)
//   X ................. attack move
//   Y ................. select all units on screen (tap), all units on map (hold)
//   RT (hold) ......... command wheel (everything on the command bar of the selection),
//                       point with a stick, release to execute
//   LB (hold) ......... generals powers wheel
//   D-pad ............. control groups 1-4 (tap = select, tap twice = jump to group)
//   RB + D-pad ........ assign control group,   LT + D-pad: add selection to group
//   LT (held) ......... add to selection (like shift)
//   RB (held) ......... force attack (like ctrl)
//   L3 ................ next idle worker
//   R3 ................ center camera on selection (LT + R3: reset camera)
//   Back / View ....... jump to command center
//   Start / Menu ...... options menu
//
// Menus: left stick / d-pad jump between buttons, A = click, B = back, right stick = free
// cursor, LT / RT = scroll lists.
//
// Optional tuning is read from GamepadSettings.ini in the game folder.
//
///////////////////////////////////////////////////////////////////////////////

#pragma once

#include <windows.h>

#include "GameClient/Gamepad.h"
#include "Common/UnicodeString.h"

class DisplayString;
class GameWindow;
class Image;

//-----------------------------------------------------------------------------
class Win32Gamepad : public Gamepad
{
public:
	Win32Gamepad();
	virtual ~Win32Gamepad() override;

	virtual void init() override;
	virtual void reset() override;
	virtual void update() override;
	virtual void draw() override;

	virtual Bool isConnected() const override { return m_connected; }
	virtual Bool isRadialMenuOpen() const override { return m_radialType != RADIAL_NONE; }

	// public so the static region iteration callbacks can reach them
	enum { MAX_PICKED = 128 };
	struct PickContext
	{
		Real centerX;
		Real centerY;
		Real radiusSq;					///< <= 0 means "whole region"
		Bool excludeWorkers;
		Int count;
		UnsignedInt ids[ MAX_PICKED ];	///< DrawableIDs
	};

private:

	//---------------------------------------------------------------------------
	struct Settings
	{
		Real stickDeadZone;					///< 0..1
		Real triggerThreshold;			///< 0..1
		Real cursorSpeed;						///< screen heights per second at full deflection
		Real cursorBoost;						///< extra speed multiplier after holding full deflection
		Real cursorCurve;						///< response curve exponent
		Real magnetism;							///< 0..1, slow down and pull over units
		Real cameraPanSpeed;				///< multiplier on the game's own keyboard scroll speed
		Real zoomSpeed;							///< multiplier
		Real rotateSpeed;						///< multiplier
		Bool invertZoom;
		Bool centeredCursor;				///< TRUE (default): reticle fixed in the middle, left stick moves the camera
		Bool rumble;
		UnsignedInt holdTimeMs;			///< tap vs hold
		Real paintRadiusMin;				///< fraction of screen height
		Real paintRadiusMax;				///< fraction of screen height
	};

	enum RadialType
	{
		RADIAL_NONE = 0,
		RADIAL_COMMANDS,
		RADIAL_POWERS
	};

	enum ButtonPhase
	{
		PHASE_IDLE = 0,
		PHASE_PENDING,			///< pressed, waiting to see if it is a tap or a hold
		PHASE_HOLD,					///< held long enough
		PHASE_RAW						///< mirrored 1:1 as a mouse button (menus, GUI, placement)
	};

	enum { MAX_RADIAL_ITEMS = 24, MAX_NAV_TARGETS = 128 };

	struct NavTarget
	{
		GameWindow *window;
		Int x, y, width, height;
	};

	struct RadialItem
	{
		GameWindow *window;
		const Image *image;
		Bool enabled;
		UnicodeString label;
	};

	//---------------------------------------------------------------------------
	// controller
	void loadXInput();
	void unloadXInput();
	void loadSettings();
	void pollController( UnsignedInt now );
	void setRumble( Real left, Real right, UnsignedInt durationMs );
	void updateRumble( UnsignedInt now );

	Bool isDown( WORD button ) const { return (m_buttons & button) != 0; }
	Bool wasPressed( WORD button ) const { return (m_buttons & button) && !(m_prevButtons & button); }
	Bool wasReleased( WORD button ) const { return !(m_buttons & button) && (m_prevButtons & button); }

	// game state
	Bool isInGame() const;
	Bool isMenuMode() const;
	Bool isCursorOverGUI() const;
	Bool wantsRawLeftButton() const;

	// mouse emulation
	void syncCursorWithMouse( Bool stickActive );
	void sendMouseEvent( UINT msg );
	void sendMouseWheel( Int delta );
	void moveCursorTo( Int x, Int y );
	void clampCursor( Bool inGame );

	// per frame input handling
	void updateCursorAndCamera( Real dt );
	void updateModifiers( Bool inGame );
	void updateLeftButton( UnsignedInt now, Real dt, Bool inGame );
	void updateButtons( UnsignedInt now );

	// menu navigation
	void updateMenu( UnsignedInt now, Real dt );
	void collectNavTargets();
	void visitNavWindow( GameWindow *window );
	Int findNavTargetUnderCursor() const;
	void moveCursorToNavTarget( Int index );
	void snapToFirstNavTarget();
	void navigateMenu( Int dir );
	GameWindow *findBackButton();
	void releaseEverything();

	// camera
	void panCamera( Real dx, Real dy, Real dt );

	// selection
	void paintSelectAccumulate();
	void commitPicked( const PickContext &ctx, Bool addToGroup );
	void selectAllOnScreen();
	void centerOnSelection();

	// radial menus
	void openRadial( RadialType type, WORD button, UnsignedInt now );
	void closeRadial();
	void collectRadialItems();
	void addRadialItemFromWindow( GameWindow *window );
	void updateRadial( UnsignedInt now );
	void executeRadialItem( Int index );
	void cancelLastQueuedProduction();
	void clickButtonWindow( GameWindow *window );
	void drawRadial();
	void drawPaintCircle();
	void drawReticle();
	void drawMenuPointer();
	void ensureDisplayStrings();

	//---------------------------------------------------------------------------
	// XInput
	HMODULE m_xinputDll;
	void *m_xinputGetState;			///< XInputGetState
	void *m_xinputSetState;			///< XInputSetState
	Int m_userIndex;						///< connected controller slot, -1 if none
	UnsignedInt m_nextScanTime;
	Bool m_connected;

	// controller state this frame
	WORD m_buttons;
	WORD m_prevButtons;
	Real m_lx, m_ly, m_rx, m_ry;	///< dead zone corrected, -1..1, +y is up
	Real m_lt, m_rt;							///< 0..1
	Bool m_ltDown, m_rtDown;
	Bool m_prevLtDown, m_prevRtDown;

	// rumble
	UnsignedInt m_rumbleEndTime;
	Bool m_rumbleActive;

	// cursor
	Real m_cursorX, m_cursorY;
	Int m_lastSentX, m_lastSentY;
	Bool m_cursorValid;
	Real m_fullDeflectionTime;

	// buttons
	ButtonPhase m_aPhase;
	UnsignedInt m_aDownTime;
	UnsignedInt m_lastTapTime;
	Int m_lastTapX, m_lastTapY;
	ButtonPhase m_yPhase;
	UnsignedInt m_yDownTime;
	Bool m_preferSelectionSent;
	Bool m_forceAttackSent;

	// paint select
	PickContext m_paint;
	Real m_paintRadius;

	// radial
	RadialType m_radialType;
	WORD m_radialButton;						///< button that holds the wheel open, 0 = right trigger
	UnsignedInt m_radialOpenTime;
	Int m_radialHighlight;
	Int m_numRadialItems;
	RadialItem m_radialItems[ MAX_RADIAL_ITEMS ];

	// menus
	Real m_wheelAccum;
	Bool m_usingGamepad;						///< the controller is the active pointing device (not the mouse)
	NavTarget m_nav[ MAX_NAV_TARGETS ];
	Int m_numNav;
	Int m_navDir;
	UnsignedInt m_navRepeatTime;
	UnsignedInt m_navNextCollect;
	UnsignedInt m_navSignature;
	UnsignedInt m_scrollRepeatTime;

	// text
	DisplayString *m_labelString;
	DisplayString *m_hintString;
	GameWindow *m_labelWindow;		///< window whose label is currently in m_labelString
	Int m_hintType;								///< RadialType currently in m_hintString

	Settings m_settings;
	UnsignedInt m_lastUpdateTime;
};
