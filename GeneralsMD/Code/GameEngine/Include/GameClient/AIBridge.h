/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2026 TheSuperHackers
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

// FILE: AIBridge.h ///////////////////////////////////////////////////////////////////////////////
// Desc:   Local connection that lets an outside program play the local player's seat.
//
// Rules this code must keep:
//  - It only READS game state, and only what the local human could see on screen.
//  - Every order goes through TheMessageStream, exactly like a mouse click does.
//  - It never touches game logic, and never uses the game logic random numbers.
//  - It listens on 127.0.0.1 only, and works only in skirmish and LAN games.
//  - With nothing connected the game behaves exactly like normal.
///////////////////////////////////////////////////////////////////////////////////////////////////

#pragma once

#include "Common/AsciiString.h"
#include "Common/MessageStream.h"

struct AIBridgeData;

class AIBridge
{

public:

	AIBridge();
	~AIBridge();

	void init();																							///< start listening on this PC
	void onGameReset();																				///< the current match is being torn down
	void update();																						///< once per client frame, before messages are propagated
	void drawPanel( Int top );																					///< draw the plan panel below "top", on this PC only

	void onEvaMessage( const char *name );										///< the announcer is about to say this to the local player
	void onSuperweaponTimer( Int playerIndex, const AsciiString& powerName, Int secondsLeft, Bool ready );	///< this timer is on screen now

	Bool onKey( Int key, Int state, Bool isDown );						///< returns TRUE if the key was used
	Bool shouldDropMessage( const GameMessage *msg );					///< TRUE for the user's own unit orders while the outside player has control

private:

	AIBridge( const AIBridge& );
	AIBridge& operator=( const AIBridge& );

	AIBridgeData *m_data;

};

/// Sees keys before anything else does
class AIBridgeKeyTranslator : public GameMessageTranslator
{
public:
	virtual GameMessageDisposition translateGameMessage( const GameMessage *msg ) override;
};

/// Sees finished orders just before they leave for the game logic or the network
class AIBridgeOrderFilter : public GameMessageTranslator
{
public:
	virtual GameMessageDisposition translateGameMessage( const GameMessage *msg ) override;
};

extern AIBridge *TheAIBridge;
