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

// FILE: Gamepad.h ////////////////////////////////////////////////////////////
//
// Device independent interface for a game controller (gamepad).
//
// The gamepad drives the game through the same input paths as the mouse and
// keyboard (raw mouse events, meta messages and the control bar buttons), so
// all game rules (selection, context commands, build placement, ...) stay
// exactly the same as with mouse and keyboard.
//
///////////////////////////////////////////////////////////////////////////////

#pragma once

#include "Common/SubsystemInterface.h"

//-----------------------------------------------------------------------------
class Gamepad : public SubsystemInterface
{
public:
	Gamepad() {}
	virtual ~Gamepad() override {}

	/// TRUE when a controller is plugged in and being read
	virtual Bool isConnected() const = 0;

	/// TRUE while a radial (command or powers) menu is open
	virtual Bool isRadialMenuOpen() const = 0;
};

extern Gamepad *TheGamepad;  ///< may be nullptr (headless, or no device implementation)
