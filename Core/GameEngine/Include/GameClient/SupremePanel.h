#pragma once

#include "GameClient/GameWindow.h"

// Supreme Commander in-game panel (Slice 1).
//
// A minimal operator panel that lives INSIDE the game window. It is created
// lazily from Window\SupremePanel.wnd the first time it is shown, toggled by
// the global F12 hotkey (wired in MetaEvent.cpp), and torn down when the game
// is reset so the next game rebuilds it cleanly.
//
// English-only for now: the engine draws Unicode but does not shape or reorder
// Arabic, so panel strings are ASCII. Later slices add data and buttons.

// Show / hide / toggle the panel. Safe no-ops unless a real game is running
// (they refuse to appear in the shell, the shell demo game, or a replay, and
// before the client exists).
void SupremePanelShow();
void SupremePanelHide();
void SupremePanelToggle();

// Destroy the live panel if one exists. Called when a game is torn down.
void SupremePanelReset();

// System callback wired to Window\SupremePanel.wnd via
// SYSTEMCALLBACK = "SupremePanelSystem" and registered in FunctionLexicon.
WindowMsgHandledType SupremePanelSystem( GameWindow *window, UnsignedInt msg,
                                         WindowMsgData mData1, WindowMsgData mData2 );