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

// FILE: SupremePanel.cpp /////////////////////////////////////////////////////
//
// Slice 1 of the in-game Supreme Commander operator panel.
//
// This is deliberately the smallest visible thing that proves the mechanism:
// a titled, empty, scrollable panel that appears INSIDE the game window when
// the player presses F12 and closes with its Close button or F12 again.
// There is no data, no bridge call, no command button, and no Arabic yet.
//
// The layout lives in Window\SupremePanel.wnd (a loose file that shadows any
// archive entry); this file owns the live behaviour: create-on-first-show,
// show/hide, and the close button.

#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include "GameClient/SupremePanel.h"

#include "Common/NameKeyGenerator.h"
#include "GameClient/GameWindow.h"
#include "GameClient/GameWindowManager.h"
#include "GameClient/GadgetListBox.h"
#include "GameClient/GUICallbacks.h"
#include "GameClient/InGameUI.h"
#include "GameLogic/GameLogic.h"

// ---------------------------------------------------------------------------
// Panel state. Static because there is exactly one operator panel per process.
// ---------------------------------------------------------------------------
static GameWindow *s_panel = nullptr;
static GameWindow *s_listBox = nullptr;

// ---------------------------------------------------------------------------
// The panel only makes sense while a real match is running. It is hidden in
// the front-end shell, in the shell's background demo game, and in replays,
// matching the guard the in-game chat screen uses (InGameChat.cpp).
// ---------------------------------------------------------------------------
static Bool canShowPanel()
{
	if (!TheGameLogic)
		return FALSE;

	if (!TheGameLogic->isInGame())
		return FALSE;

	if (TheGameLogic->isInShellGame())
		return FALSE;

	if (TheGameLogic->isInReplayGame())
		return FALSE;

	return TRUE;
}

// ---------------------------------------------------------------------------
// Create the panel from the .wnd the first time it is needed.
// ---------------------------------------------------------------------------
static void createPanel()
{
	// The engine prefixes the logical name with a literal "Window\"; the loose
	// file under the run directory wins over the WindowZH.big archive.
	s_panel = TheWindowManager->winCreateFromScript("SupremePanel.wnd");
	if (!s_panel)
	{
		DEBUG_LOG(("SupremePanel: could not load Window\\SupremePanel.wnd"));
		return;
	}

	s_listBox = TheWindowManager->winGetWindowFromId(nullptr, NAMEKEY("SupremePanel.wnd:ListBoxEntries"));
	if (s_listBox)
	{
		// Slice 1 keeps the list empty. Later slices fill it with rows.
		GadgetListBoxReset(s_listBox);
	}

	// A .wnd TEXT value is a *string-table label*, not a literal: "Supreme
	// Commander" and "Close" are not in generals.str, so the panel rendered
	// "MISSING: 'Supreme Commander'". Setting the text through winSetText
	// stores the UnicodeString directly and skips the label lookup.
	if (GameWindow *title = TheWindowManager->winGetWindowFromId(s_panel, NAMEKEY("SupremePanel.wnd:StaticTextTitle")))
	{
		title->winSetText(UnicodeString(L"Supreme Commander"));
	}
	if (GameWindow *close = TheWindowManager->winGetWindowFromId(s_panel, NAMEKEY("SupremePanel.wnd:ButtonClose")))
	{
		close->winSetText(UnicodeString(L"Close"));
	}

	// Start hidden; SupremePanelShow() reveals it immediately afterwards.
	s_panel->winHide(TRUE);
	s_panel->winEnable(FALSE);
}

// ---------------------------------------------------------------------------
// PUBLIC FUNCTIONS
// ---------------------------------------------------------------------------
void SupremePanelShow()
{
	if (!canShowPanel())
		return;

	if (!s_panel)
		createPanel();

	if (!s_panel)
		return;

	// A pending building-placement ghost would swallow the clicks we want for
	// the panel, so cancel it exactly as the general's powers screen does.
	if (TheInGameUI)
		TheInGameUI->placeBuildAvailable(nullptr, nullptr);

	s_panel->winHide(FALSE);
	s_panel->winEnable(TRUE);
	s_panel->winBringToTop();
}

void SupremePanelHide()
{
	if (s_panel)
	{
		s_panel->winHide(TRUE);
		s_panel->winEnable(FALSE);
	}
}

void SupremePanelToggle()
{
	if (s_panel && !s_panel->winIsHidden())
		SupremePanelHide();
	else
		SupremePanelShow();
}

void SupremePanelReset()
{
	if (s_panel)
	{
		TheWindowManager->winDestroy(s_panel);
		s_panel = nullptr;
	}
	s_listBox = nullptr;
}

// ---------------------------------------------------------------------------
// SYSTEM CALLBACK -- registered as "SupremePanelSystem" in FunctionLexicon and
// referenced by SYSTEMCALLBACK = "SupremePanelSystem" inside the .wnd.
// ---------------------------------------------------------------------------
WindowMsgHandledType SupremePanelSystem( GameWindow *window, UnsignedInt msg,
																				 WindowMsgData mData1, WindowMsgData mData2 )
{
	switch (msg)
	{
		// ---------------------------------------------------------------------
		case GWM_INPUT_FOCUS:
		{
			// The panel never takes the keyboard focus; the player keeps playing.
			if (mData1 == TRUE)
				*(Bool *)mData2 = FALSE;
			return MSG_HANDLED;
		}

		// ---------------------------------------------------------------------
		case GBM_SELECTED:
		{
			GameWindow *control = (GameWindow *)mData1;
			NameKeyType controlID = (NameKeyType)control->winGetWindowId();
			static NameKeyType buttonCloseID = NAMEKEY("SupremePanel.wnd:ButtonClose");
			if (controlID == buttonCloseID)
			{
				SupremePanelHide();
				return MSG_HANDLED;
			}
			break;
		}

		// ---------------------------------------------------------------------
		default:
			break;
	}

	return MSG_IGNORED;
}