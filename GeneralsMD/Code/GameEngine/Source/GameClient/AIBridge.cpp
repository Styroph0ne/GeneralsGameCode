/*
**	Command & Conquer Generals Zero Hour(tm)
**	AI General: local connection for an outside player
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

// FILE: AIBridge.cpp /////////////////////////////////////////////////////////////////////////////
// Desc:   Local connection that lets an outside program play the local player's seat.
//
// See AIBridge.h for the rules this file must keep. Two traps worth repeating:
//  - WeaponTemplate::getDelayBetweenShots() rolls the game logic random numbers. Never call it.
//  - Shared special power timers are created the first time they are asked about. Only ask about
//    powers whose science the local player owns, which is when the normal UI asks as well.
///////////////////////////////////////////////////////////////////////////////////////////////////

#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include <winsock.h>

#include <deque>
#include <map>
#include <math.h>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>

#include "GameClient/AIBridge.h"

#include "Common/ActionManager.h"
#include "Common/BuildAssistant.h"
#include "Common/DisabledTypes.h"
#include "Common/Energy.h"
#include "Common/GlobalData.h"
#include "Common/KindOf.h"
#include "Common/Money.h"
#include "Common/NameKeyGenerator.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "Common/PlayerTemplate.h"
#include "Common/ProductionPrerequisite.h"
#include "Common/Science.h"
#include "Common/SpecialPower.h"
#include "Common/Team.h"
#include "Common/ThingFactory.h"
#include "Common/ThingTemplate.h"
#include "Common/Upgrade.h"
#include "GameClient/Color.h"
#include "GameClient/ControlBar.h"
#include "GameClient/Display.h"
#include "GameClient/DisplayString.h"
#include "GameClient/DisplayStringManager.h"
#include "GameClient/Drawable.h"
#include "GameClient/GameFont.h"
#include "GameClient/GameText.h"
#include "GameClient/GameWindowManager.h"
#include "GameClient/GlobalLanguage.h"
#include "GameClient/InGameUI.h"
#include "GameClient/KeyDefs.h"
#include "GameClient/TerrainVisual.h"
#include "GameClient/View.h"
#include "GameLogic/ExperienceTracker.h"
#include "GameLogic/GameLogic.h"
#include "GameLogic/Object.h"
#include "GameLogic/ObjectScriptStatusBits.h"
#include "GameLogic/PartitionManager.h"
#include "GameLogic/TerrainLogic.h"
#include "GameLogic/Weapon.h"
#include "GameLogic/WeaponSet.h"
#include "GameLogic/Module/AIUpdate.h"
#include "GameLogic/Module/BodyModule.h"
#include "GameLogic/Module/ContainModule.h"
#include "GameLogic/Module/DozerAIUpdate.h"
#include "GameLogic/Module/ProductionUpdate.h"
#include "GameLogic/Module/SpecialPowerModule.h"
#include "GameLogic/Module/StealthUpdate.h"
#include "GameLogic/Module/SupplyTruckAIUpdate.h"
#include "GameLogic/Module/SupplyWarehouseDockUpdate.h"
#include "GameNetwork/GameInfo.h"

AIBridge *TheAIBridge = nullptr;

// ------------------------------------------------------------------------------------------------
// Settings
// ------------------------------------------------------------------------------------------------
enum
{
	BRIDGE_PORT = 17650,
	STATE_INTERVAL_MS = 250,
	OPTIONS_INTERVAL_MS = 1000,
	IDLE_INTERVAL_MS = 1000,
	ORDERS_PER_LOGIC_FRAME = 3,
	MAX_IDS_PER_MESSAGE = 100,							// message argument counts are one byte
	MAX_INPUT_BYTES = 256 * 1024,
	SOFT_OUTPUT_BYTES = 512 * 1024,					// skip a state update while this much is still waiting
	HARD_OUTPUT_BYTES = 8 * 1024 * 1024,		// give up on a client that has stopped reading
	PLACEMENT_TRIES_PER_FRAME = 40,
	RESERVED_SPOT_FRAMES = 150,
	FOG_GRID = 20
};

static const char *const HELLO_LINE = "HELLO zero-hour-ai 1";

enum ControlState
{
	CONTROL_IDLE,			///< the outside player has not asked to play. Normal game
	CONTROL_CLAUDE,		///< the outside player gives the orders
	CONTROL_USER			///< the user took over with the hotkey
};

// ------------------------------------------------------------------------------------------------
// Text helpers
// ------------------------------------------------------------------------------------------------
static void appendInt( std::string& s, Int v )
{
	char buf[ 32 ];
	sprintf( buf, "%d", v );
	s += buf;
}

// ------------------------------------------------------------------------------------------------
static void appendUtf8( std::string& s, UnsignedInt c )
{
	if( c < 0x80 )
	{
		s += (char)c;
	}
	else if( c < 0x800 )
	{
		s += (char)( 0xC0 | ( c >> 6 ) );
		s += (char)( 0x80 | ( c & 0x3F ) );
	}
	else
	{
		s += (char)( 0xE0 | ( c >> 12 ) );
		s += (char)( 0x80 | ( ( c >> 6 ) & 0x3F ) );
		s += (char)( 0x80 | ( c & 0x3F ) );
	}
}

// ------------------------------------------------------------------------------------------------
static std::string toUtf8( const UnicodeString& text )
{
	std::string out;
	const WideChar *p = text.str();
	for( ; p && *p; ++p )
	{
		UnsignedInt c = (UnsignedInt)(UnsignedShort)*p;
		if( c >= 0xD800 && c <= 0xDFFF )
			c = '?';		// not worth supporting here
		appendUtf8( out, c );
	}
	return out;
}

// ------------------------------------------------------------------------------------------------
/** Builds one line of JSON */
// ------------------------------------------------------------------------------------------------
class JsonLine
{

public:

	JsonLine() : m_needComma( FALSE ) { }

	void open() { separate(); m_text += '{'; m_needComma = FALSE; }
	void open( const char *key ) { writeKey( key ); m_text += '{'; m_needComma = FALSE; }
	void close() { m_text += '}'; m_needComma = TRUE; }
	void openArray( const char *key ) { writeKey( key ); m_text += '['; m_needComma = FALSE; }
	void closeArray() { m_text += ']'; m_needComma = TRUE; }

	void num( const char *key, Int v ) { writeKey( key ); appendInt( m_text, v ); m_needComma = TRUE; }
	void round( const char *key, Real v ) { num( key, REAL_TO_INT( v ) ); }
	void flag( const char *key, Bool v ) { if( v ) num( key, 1 ); }		///< left out when false, to keep lines short
	void text( const char *key, const char *v ) { writeKey( key ); writeString( v ); m_needComma = TRUE; }
	void text( const char *key, const std::string& v ) { text( key, v.c_str() ); }
	void text( const char *key, const AsciiString& v ) { text( key, v.str() ); }
	void text( const char *key, const UnicodeString& v ) { text( key, toUtf8( v ) ); }
	void item( Int v ) { separate(); appendInt( m_text, v ); m_needComma = TRUE; }

	const std::string& str() const { return m_text; }

private:

	void separate() { if( m_needComma ) m_text += ','; m_needComma = FALSE; }
	void writeKey( const char *key ) { separate(); m_text += '"'; m_text += key; m_text += "\":"; }
	void writeString( const char *v )
	{
		m_text += '"';
		for( ; v && *v; ++v )
		{
			const unsigned char c = (unsigned char)*v;
			if( c == '"' || c == '\\' )
			{
				m_text += '\\';
				m_text += (char)c;
			}
			else if( c < 0x20 )
			{
				m_text += ' ';
			}
			else
			{
				m_text += (char)c;
			}
		}
		m_text += '"';
	}

	std::string m_text;
	Bool m_needComma;

};

// ------------------------------------------------------------------------------------------------
// What the bridge remembers
// ------------------------------------------------------------------------------------------------

/// A building or map feature the local player has seen, or that the map preview shows to everyone
struct SeenThing
{
	const ThingTemplate *type;
	Int owner;									///< player index it appeared to belong to, or -1 when nobody has looked yet
	Coord3D pos;
	UnsignedInt lastSeen;				///< logic frame, 0 when known from the map preview only
	Int supplies;								///< money left in it when last seen, or -1
	Int health;									///< percent when last seen
};

typedef std::map<Int, SeenThing> SeenMap;

struct TimerOnScreen
{
	Int player;
	std::string name;
	Int seconds;
	Bool ready;
	UnsignedInt when;
};

enum OrderKind
{
	ORDER_MOVE,
	ORDER_ATTACK_MOVE,
	ORDER_ATTACK,
	ORDER_FORCE_ATTACK_GROUND,
	ORDER_GUARD,
	ORDER_GUARD_OBJECT,
	ORDER_STOP,
	ORDER_SCATTER,
	ORDER_TRAIN,
	ORDER_CANCEL_TRAIN,
	ORDER_BUILD,
	ORDER_CANCEL_BUILD,
	ORDER_UPGRADE,
	ORDER_CANCEL_UPGRADE,
	ORDER_RALLY,
	ORDER_REPAIR,
	ORDER_RESUME,
	ORDER_GET_REPAIRED,
	ORDER_GET_HEALED,
	ORDER_ENTER,
	ORDER_EVACUATE,
	ORDER_DOCK,
	ORDER_SELL,
	ORDER_SCIENCE,
	ORDER_ABILITY
};

struct Order
{
	Int requestID;
	OrderKind kind;
	std::vector<ObjectID> ids;
	ObjectID target;
	Coord3D pos;
	Bool hasPos;
	const ThingTemplate *thing;
	const UpgradeTemplate *upgrade;
	const CommandButton *button;
	ScienceType science;
	Int number;							///< how many to train, or which production entry
	Real angle;

	Order() : requestID( 0 ), kind( ORDER_STOP ), target( INVALID_ID ), hasPos( FALSE ), thing( nullptr ),
		upgrade( nullptr ), button( nullptr ), science( SCIENCE_INVALID ), number( 0 ), angle( 0.0f )
	{
		pos.zero();
	}
};

/// Looking for a legal spot takes many checks, so it is spread over several frames
struct PlacementSearch
{
	Order order;
	Real radius;
	Real gap;								///< wanted free space around the building
	Int ring;
	Int step;
	Bool haveSecondBest;		///< legal, but tighter than wanted
	Coord3D secondBest;
	Int failures[ LBC_GENERIC_FAILURE + 1 ];
};

struct ReservedSpot
{
	Coord3D pos;
	Real radius;
	UnsignedInt frame;
};

struct AIBridgeData
{
	// connection
	SOCKET listener;
	SOCKET client;
	Bool winsockStarted;
	Bool greeted;
	std::string input;
	std::string output;

	// match
	Bool inMatch;
	Bool matchOver;
	Int matchNumber;
	UnsignedInt lastFrame;
	ControlState control;

	// reporting
	UnsignedInt lastStateTime;
	UnsignedInt lastOptionsTime;
	UnsignedInt lastIdleTime;
	UnsignedInt lastSeenTime;
	std::set<std::string> knownTypes;
	std::set<std::string> knownUpgrades;
	std::vector<const ThingTemplate *> newTypes;
	std::vector<const UpgradeTemplate *> newUpgrades;
	SeenMap seen;
	std::vector<TimerOnScreen> timers;

	// orders
	std::deque<Order> queue;
	std::deque<PlacementSearch> searches;
	std::vector<ReservedSpot> reserved;
	std::vector<const GameMessage *> ownMessages;
	UnsignedInt lastOrderFrame;
	Int ordersThisFrame;

	// panel
	std::string planText;
	Bool planChanged;
	Bool thinking;
	Bool panelHidden;
	UnsignedInt hintUntil;
	DisplayString *titleString;
	DisplayString *planString;
	DisplayString *hintString;
	UnsignedInt fontForHeight;

	// camera
	Bool cameraMoving;
	Coord3D cameraTarget;
	UnsignedInt lastCameraTime;

	AIBridgeData() : listener( INVALID_SOCKET ), client( INVALID_SOCKET ), winsockStarted( FALSE ), greeted( FALSE ),
		inMatch( FALSE ), matchOver( FALSE ), matchNumber( 0 ), lastFrame( 0 ), control( CONTROL_IDLE ),
		lastStateTime( 0 ), lastOptionsTime( 0 ), lastIdleTime( 0 ), lastSeenTime( 0 ), lastOrderFrame( 0 ), ordersThisFrame( 0 ),
		planChanged( FALSE ), thinking( FALSE ), panelHidden( FALSE ), hintUntil( 0 ), titleString( nullptr ),
		planString( nullptr ), hintString( nullptr ), fontForHeight( 0 ), cameraMoving( FALSE ), lastCameraTime( 0 )
	{
		cameraTarget.zero();
	}

	// connection
	void closeClient();
	void pollConnection();
	void flushOutput();
	void sendLine( const std::string& line );
	void sendEvent( const char *name, const char *detail = nullptr );
	void answer( Int requestID, Bool ok, const char *why = nullptr );
	void answerAt( Int requestID, const Coord3D& pos );

	// match
	void clearMatchData();
	void trackMatch();
	void setControl( ControlState state );
	void dropOrders( const char *why );

	// reporting
	void noteType( const ThingTemplate *type );
	void noteUpgrade( const UpgradeTemplate *upgrade );
	void updateSeen( Player *me );
	void sendTypes( Player *me );
	void sendState( Player *me );
	void sendOptions( Player *me );
	void writeButton( JsonLine& json, const CommandButton *button );

	// orders
	void handleLine( const std::string& line );
	void addSearch( const Order& order, Real radius, Real gap );
	void runSearches();
	void runOrders();
	Int emit( Order& order );
	void emitSelection( const std::vector<ObjectID>& ids );
	void emitSelection( ObjectID id );
	GameMessage *say( GameMessage::Type type );

	// panel and camera
	void updateCamera();
	void draw( Int top );
};

// ------------------------------------------------------------------------------------------------
// Game state helpers. All read-only
// ------------------------------------------------------------------------------------------------
static Bool isPlayableMatch()
{
	if( TheGameLogic == nullptr || ThePlayerList == nullptr || TheInGameUI == nullptr )
		return FALSE;
	if( TheGameLogic->isInGame() == FALSE || TheGameLogic->isInShellGame() || TheGameLogic->isInReplayGame() )
		return FALSE;
	if( TheGameLogic->isInSkirmishGame() == FALSE && TheGameLogic->isInLanGame() == FALSE )
		return FALSE;
	if( TheGameLogic->isLoadingMap() || TheGameLogic->isClearingGameData() || TheGameLogic->getFrame() < 2 )
		return FALSE;
	Player *me = ThePlayerList->getLocalPlayer();
	return me != nullptr && me->getPlayerTemplate() != nullptr && me->isPlayerObserver() == FALSE;
}

// ------------------------------------------------------------------------------------------------
/** Only what is on this player's screen counts as visible.
	* Object::getShroudedStatus() calls soldiers inside buildings and transports "clear", so
	* anything contained has to be ruled out first. */
// ------------------------------------------------------------------------------------------------
static Bool canLocalPlayerSee( Object *obj, Player *me )
{
	if( obj->isDestroyed() || obj->isEffectivelyDead() || obj->isContained() || obj->isOffMap() )
		return FALSE;
	const ObjectShroudStatus shroud = obj->getShroudedStatus( me->getPlayerIndex() );
	if( shroud != OBJECTSHROUD_CLEAR && shroud != OBJECTSHROUD_PARTIAL_CLEAR )
		return FALSE;
	if( obj->isLogicallyVisible() == FALSE )
		return FALSE;
	const Drawable *draw = obj->getDrawable();
	return draw != nullptr && draw->isDrawableEffectivelyHidden() == FALSE;
}

// ------------------------------------------------------------------------------------------------
/** What a unit looks like to the local player: disguises, hidden garrisons and fake buildings
	* are all reported as what they pretend to be. */
// ------------------------------------------------------------------------------------------------
static void getAppearance( Object *obj, Player *me, const ThingTemplate *&type, Player *&owner )
{
	type = obj->getTemplate();
	owner = obj->getControllingPlayer();

	if( owner == me || ( owner && me->getRelationship( obj->getTeam() ) == ALLIES ) )
		return;

	StealthUpdate *stealth = obj->getStealth();
	if( stealth && stealth->isDisguised() )
	{
		const ThingTemplate *disguiseType = stealth->getDisguisedTemplate();
		Player *disguiseOwner = ThePlayerList->getNthPlayer( stealth->getDisguisedPlayerIndex() );
		if( disguiseType )
			type = disguiseType;
		if( disguiseOwner )
			owner = disguiseOwner;
	}

	const ContainModuleInterface *contain = obj->getContain();
	if( contain )
	{
		const Player *apparent = contain->getApparentControllingPlayer( me );
		if( apparent )
			owner = const_cast<Player *>( apparent );
	}

	if( type->isKindOf( KINDOF_FS_FAKE ) )
	{
		std::string name = type->getName().str();
		const std::string::size_type at = name.find( "Fake" );
		if( at != std::string::npos )
		{
			name.erase( at, 4 );
			const ThingTemplate *real = TheThingFactory->findTemplate( AsciiString( name.c_str() ), FALSE );
			if( real )
				type = real;
		}
	}
}

// ------------------------------------------------------------------------------------------------
static Bool isUnitOrBuilding( const Object *obj )
{
	if( obj->isKindOf( KINDOF_PROJECTILE ) || obj->isKindOf( KINDOF_INERT ) || obj->isKindOf( KINDOF_SHRUBBERY ) ||
			obj->isKindOf( KINDOF_PARACHUTE ) || obj->isKindOf( KINDOF_MINE ) || obj->isKindOf( KINDOF_HULK ) ||
			obj->isKindOf( KINDOF_IGNORED_IN_GUI ) || obj->isKindOf( KINDOF_DRAWABLE_ONLY ) || obj->isKindOf( KINDOF_BRIDGE ) ||
			obj->isKindOf( KINDOF_BRIDGE_TOWER ) )
		return FALSE;
	return obj->isKindOf( KINDOF_STRUCTURE ) || obj->isKindOf( KINDOF_INFANTRY ) || obj->isKindOf( KINDOF_VEHICLE ) ||
				 obj->isKindOf( KINDOF_AIRCRAFT ) || obj->isKindOf( KINDOF_HUGE_VEHICLE );
}

// ------------------------------------------------------------------------------------------------
/** Neutral things worth knowing about. Most civilian houses and cars are left out */
// ------------------------------------------------------------------------------------------------
static Bool isUsefulNeutral( const Object *obj )
{
	if( obj->isKindOf( KINDOF_CRATE ) || obj->isKindOf( KINDOF_SUPPLY_SOURCE ) || obj->isKindOf( KINDOF_TECH_BUILDING ) ||
			obj->isKindOf( KINDOF_CAPTURABLE ) )
		return TRUE;
	if( obj->isKindOf( KINDOF_STRUCTURE ) )
		return obj->getContain() != nullptr && obj->getContain()->isGarrisonable();
	return obj->isDisabledByType( DISABLED_UNMANNED );
}

// ------------------------------------------------------------------------------------------------
static Int getHealthPercent( const Object *obj )
{
	const BodyModuleInterface *body = obj->getBodyModule();
	if( body == nullptr || body->getMaxHealth() <= 0.0f )
		return 100;
	Int percent = REAL_TO_INT( 100.0f * body->getHealth() / body->getMaxHealth() );
	if( percent < 1 && body->getHealth() > 0.0f )
		percent = 1;
	return percent > 100 ? 100 : percent;
}

// ------------------------------------------------------------------------------------------------
/** The same number the game shows when the mouse is over a supply dock, or -1 */
// ------------------------------------------------------------------------------------------------
static Int getSupplyMoney( const Object *obj )
{
	static const NameKeyType warehouseKey = TheNameKeyGenerator->nameToKey( "SupplyWarehouseDockUpdate" );
	const SupplyWarehouseDockUpdate *warehouse = (const SupplyWarehouseDockUpdate *)obj->findUpdateModule( warehouseKey );
	if( warehouse == nullptr )
		return -1;
	return warehouse->getBoxesStored() * TheGlobalData->m_baseValuePerSupplyBox;
}

// ------------------------------------------------------------------------------------------------
static const char *getRelationLetter( Relationship r )
{
	return r == ENEMIES ? "E" : ( r == ALLIES ? "A" : "N" );
}

// ------------------------------------------------------------------------------------------------
static const CommandSet *getButtons( const Object *obj )
{
	const AsciiString& name = obj->getCommandSetString();
	if( name.isEmpty() || TheControlBar == nullptr )
		return nullptr;
	return TheControlBar->findCommandSet( name );
}

// ------------------------------------------------------------------------------------------------
static Bool isUnitProducedBy( const CommandButton *button )
{
	return button->getCommandType() == GUI_COMMAND_UNIT_BUILD || button->getCommandType() == GUI_COMMAND_DOZER_CONSTRUCT;
}

// ------------------------------------------------------------------------------------------------
static Bool isUpgradeButton( const CommandButton *button )
{
	return button->getCommandType() == GUI_COMMAND_PLAYER_UPGRADE || button->getCommandType() == GUI_COMMAND_OBJECT_UPGRADE;
}

// ------------------------------------------------------------------------------------------------
static Bool isPowerButton( const CommandButton *button )
{
	switch( button->getCommandType() )
	{
		case GUI_COMMAND_SPECIAL_POWER:
		case GUI_COMMAND_SPECIAL_POWER_FROM_SHORTCUT:
		case GUI_COMMAND_SPECIAL_POWER_CONSTRUCT:
		case GUI_COMMAND_SPECIAL_POWER_CONSTRUCT_FROM_SHORTCUT:
			return button->getSpecialPowerTemplate() != nullptr;
		default:
			return FALSE;
	}
}

// ------------------------------------------------------------------------------------------------
static const char *getMoneyReason( Int cost, Player *me, char *buf )
{
	sprintf( buf, "costs %d, you have %u", cost, me->getMoney()->countMoney() );
	return buf;
}

// ------------------------------------------------------------------------------------------------
/** The missing requirements, in the same words as the game's own tooltip */
// ------------------------------------------------------------------------------------------------
static std::string getMissingRequirements( const ThingTemplate *type, const Player *me )
{
	std::string out;
	for( Int i = 0; i < type->getPrereqCount(); ++i )
	{
		const ProductionPrerequisite *prereq = type->getNthPrereq( i );
		if( prereq->isSatisfied( me ) )
			continue;
		std::string part = toUtf8( prereq->getRequiresList( me ) );
		for( std::string::size_type at = 0; at < part.size(); ++at )
			if( part[ at ] == '\n' || part[ at ] == '\r' )
				part[ at ] = ' ';
		if( part.empty() )
			part = "a general's power you don't have";
		if( out.empty() == false )
			out += ", ";
		out += part;
	}
	return out;
}

// ------------------------------------------------------------------------------------------------
/** Can this building or builder make this now? Empty text means yes */
// ------------------------------------------------------------------------------------------------
static std::string whyCantMake( Object *producer, const ThingTemplate *type, Player *me )
{
	char buf[ 96 ];

	if( producer->testStatus( OBJECT_STATUS_UNDER_CONSTRUCTION ) )
		return "it is still being built";
	if( producer->testStatus( OBJECT_STATUS_SOLD ) )
		return "it is being sold";

	// this comes before "already building", which would hide that something isn't unlocked yet
	if( me->canBuild( type ) == FALSE )
	{
		const std::string missing = getMissingRequirements( type, me );
		return missing.empty() ? std::string( "not allowed in this match" ) : "needs " + missing;
	}

	AIUpdateInterface *ai = producer->getAIUpdateInterface();
	DozerAIInterface *dozer = ai ? ai->getDozerAIInterface() : nullptr;
	if( dozer && type->isKindOf( KINDOF_STRUCTURE ) && dozer->isTaskPending( DOZER_TASK_BUILD ) )
		return "this builder is already building something";

	if( producer->isDisabled() )
		return "it is disabled or has no power";

	ProductionUpdateInterface *production = producer->getProductionUpdateInterface();
	if( production && production->getProductionCount() >= MAX_BUILD_QUEUE_BUTTONS )
		return "its queue is full";

	switch( TheBuildAssistant->canMakeUnit( producer, type ) )
	{
		case CANMAKE_OK:
			break;
		case CANMAKE_NO_PREREQ:
			return "this building can't make that";
		case CANMAKE_NO_MONEY:
			return getMoneyReason( type->calcCostToBuild( me ), me, buf );
		case CANMAKE_FACTORY_IS_DISABLED:
			return "it is disabled or has no power";
		case CANMAKE_QUEUE_FULL:
			return "its queue is full";
		case CANMAKE_PARKING_PLACES_FULL:
			return "no free parking place";
		case CANMAKE_MAXED_OUT_FOR_PLAYER:
			return "you already have as many as allowed";
	}
	return "";
}

// ------------------------------------------------------------------------------------------------
/** Can this building research this now? Empty text means yes. "done" means there is nothing to do */
// ------------------------------------------------------------------------------------------------
static std::string whyCantUpgrade( Object *producer, const CommandButton *button, Player *me )
{
	char buf[ 96 ];
	const UpgradeTemplate *upgrade = button->getUpgradeTemplate();

	if( producer->testStatus( OBJECT_STATUS_UNDER_CONSTRUCTION ) )
		return "it is still being built";
	if( producer->testStatus( OBJECT_STATUS_SOLD ) )
		return "it is being sold";

	ProductionUpdateInterface *production = producer->getProductionUpdateInterface();
	if( button->getCommandType() == GUI_COMMAND_PLAYER_UPGRADE )
	{
		if( me->hasUpgradeComplete( upgrade ) )
			return "done";
		if( me->hasUpgradeInProduction( upgrade ) )
			return "already being researched";
	}
	else
	{
		if( production == nullptr )
			return "this unit can't research";
		if( producer->hasUpgrade( upgrade ) )
			return "done";
		if( production->isUpgradeInQueue( upgrade ) )
			return "already being researched";
		if( producer->affectedByUpgrade( upgrade ) == FALSE )
			return "doesn't apply right now";
	}

	const ScienceVec& sciences = button->getScienceVec();
	for( UnsignedInt i = 0; i < sciences.size(); ++i )
		if( me->hasScience( sciences[ i ] ) == FALSE )
			return "needs a general's power you don't have";

	if( producer->isDisabled() )
		return "it is disabled or has no power";
	if( production && production->getProductionCount() >= MAX_BUILD_QUEUE_BUTTONS )
		return "its queue is full";
	const Int cost = upgrade->calcCostToBuild( me );
	if( cost > (Int)me->getMoney()->countMoney() )
		return getMoneyReason( cost, me, buf );
	return "";
}

// ------------------------------------------------------------------------------------------------
/** The general rules for pressing any button of a unit, matching what the game greys out */
// ------------------------------------------------------------------------------------------------
static std::string whyCantPress( Object *obj, const CommandButton *button, Player *me )
{
	if( obj->testStatus( OBJECT_STATUS_UNDER_CONSTRUCTION ) )
		return "it is still being built";
	if( obj->testStatus( OBJECT_STATUS_SOLD ) )
		return "it is being sold";
	if( obj->isDisabledByType( DISABLED_UNMANNED ) )
		return "it has no crew";
	if( obj->hasSingleUseCommandBeenUsed() )
		return "it can only do that once";
	if( BitIsSet( button->getOptions(), SCRIPT_ONLY ) )
		return "it can't do that";

	Bool disabled = obj->isDisabled();
	if( disabled && BitIsSet( button->getOptions(), IGNORES_UNDERPOWERED ) &&
			obj->isDisabledByType( DISABLED_UNDERPOWERED ) && obj->getDisabledFlags().count() == 1 )
		disabled = FALSE;
	if( disabled && button->getCommandType() != GUI_COMMAND_SWITCH_WEAPON && button->getCommandType() != GUI_COMMAND_EVACUATE )
		return "it is disabled or has no power";

	if( BitIsSet( button->getOptions(), MUST_BE_STOPPED ) )
	{
		AIUpdateInterface *ai = obj->getAIUpdateInterface();
		if( ai && ai->isMoving() )
			return "it must stop moving first";
	}

	if( BitIsSet( button->getOptions(), NEED_UPGRADE ) && button->getUpgradeTemplate() )
	{
		const UpgradeTemplate *upgrade = button->getUpgradeTemplate();
		const Bool have = upgrade->getUpgradeType() == UPGRADE_TYPE_PLAYER ? me->hasUpgradeComplete( upgrade ) : obj->hasUpgrade( upgrade );
		if( have == FALSE )
			return std::string( "needs the upgrade " ) + upgrade->getUpgradeName().str();
	}

	if( isPowerButton( button ) )
	{
		const SpecialPowerTemplate *power = button->getSpecialPowerTemplate();
		const ScienceType science = power->getRequiredScience();
		// this check must stay in front of every question about the timer, see the top of this file
		if( science != SCIENCE_INVALID && me->hasScience( science ) == FALSE )
			return "needs a general's power you don't have";
		SpecialPowerModuleInterface *module = obj->getSpecialPowerModule( power );
		if( module == nullptr )
			return "it doesn't have that power";
		if( module->isReady() == FALSE )
		{
			char buf[ 64 ];
			const UnsignedInt now = TheGameLogic->getFrame();
			const UnsignedInt ready = module->getReadyFrame();
			sprintf( buf, "not ready for another %d seconds", ready > now ? (Int)( ( ready - now ) / LOGICFRAMES_PER_SECOND ) : 0 );
			return buf;
		}
	}
	else if( button->getCommandType() == GUI_COMMAND_EVACUATE )
	{
		if( obj->getContain() == nullptr || obj->getContain()->getContainCount() == 0 )
			return "it is empty";
	}
	return "";
}

// ------------------------------------------------------------------------------------------------
static const char *getButtonTarget( const CommandButton *button )
{
	const UnsignedInt options = button->getOptions();
	const Bool wantsObject = BitIsSet( options, COMMAND_OPTION_NEED_OBJECT_TARGET );
	const Bool wantsPos = BitIsSet( options, NEED_TARGET_POS );
	if( button->getCommandType() == GUI_COMMAND_SPECIAL_POWER_CONSTRUCT ||
			button->getCommandType() == GUI_COMMAND_SPECIAL_POWER_CONSTRUCT_FROM_SHORTCUT )
		return "pos";
	if( wantsObject && wantsPos )
		return "any";
	return wantsObject ? "obj" : ( wantsPos ? "pos" : "none" );
}

// ------------------------------------------------------------------------------------------------
// Connection
// ------------------------------------------------------------------------------------------------
void AIBridgeData::closeClient()
{
	if( client != INVALID_SOCKET )
		closesocket( client );
	client = INVALID_SOCKET;
	greeted = FALSE;
	input.erase();
	output.erase();
	planText.erase();
	thinking = FALSE;
	queue.clear();
	searches.clear();
	if( control != CONTROL_IDLE )
		control = CONTROL_IDLE;		// the user simply has the game back
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::pollConnection()
{
	if( listener == INVALID_SOCKET )
		return;

	// a new program is only let in when nobody else is connected
	SOCKET incoming = accept( listener, nullptr, nullptr );
	if( incoming != INVALID_SOCKET )
	{
		if( client != INVALID_SOCKET )
		{
			const char *busy = "{\"t\":\"busy\"}\n";
			send( incoming, busy, (int)strlen( busy ), 0 );
			closesocket( incoming );
		}
		else
		{
			unsigned long nonBlocking = 1;
			ioctlsocket( incoming, FIONBIO, &nonBlocking );
			client = incoming;
			greeted = FALSE;
			lastStateTime = 0;
			lastOptionsTime = 0;
			lastIdleTime = 0;
			knownTypes.clear();
			knownUpgrades.clear();
			newTypes.clear();
			newUpgrades.clear();
		}
	}

	if( client == INVALID_SOCKET )
		return;

	char buf[ 8192 ];
	for( Int reads = 0; reads < 16; ++reads )
	{
		const int got = recv( client, buf, sizeof( buf ), 0 );
		if( got > 0 )
		{
			input.append( buf, got );
			if( got < (int)sizeof( buf ) )
				break;
			continue;
		}
		if( got == 0 || WSAGetLastError() != WSAEWOULDBLOCK )
		{
			closeClient();
			return;
		}
		break;
	}

	if( input.size() > MAX_INPUT_BYTES )
	{
		closeClient();
		return;
	}

	std::string::size_type end = input.find( '\n' );
	while( end != std::string::npos )
	{
		std::string line = input.substr( 0, end );
		input.erase( 0, end + 1 );
		if( line.empty() == false && line[ line.size() - 1 ] == '\r' )
			line.erase( line.size() - 1 );

		if( greeted == FALSE )
		{
			// keeps web pages and other programs that merely found the port from giving orders
			if( line != HELLO_LINE )
			{
				closeClient();
				return;
			}
			greeted = TRUE;
			sendLine( "{\"t\":\"hello\",\"v\":1,\"game\":\"zero-hour\"}" );
		}
		else if( line.empty() == false )
		{
			handleLine( line );
		}
		if( client == INVALID_SOCKET )
			return;
		end = input.find( '\n' );
	}
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::flushOutput()
{
	Int rounds = 0;
	while( client != INVALID_SOCKET && output.empty() == false && rounds++ < 32 )
	{
		const int chunk = output.size() > 32768 ? 32768 : (int)output.size();
		const int sent = send( client, output.data(), chunk, 0 );
		if( sent > 0 )
		{
			output.erase( 0, sent );
			continue;
		}
		if( WSAGetLastError() != WSAEWOULDBLOCK )
			closeClient();
		return;
	}
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::sendLine( const std::string& line )
{
	if( client == INVALID_SOCKET || greeted == FALSE )
		return;
	if( output.size() + line.size() > HARD_OUTPUT_BYTES )
	{
		closeClient();
		return;
	}
	output += line;
	output += '\n';
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::sendEvent( const char *name, const char *detail )
{
	JsonLine json;
	json.open();
	json.text( "t", "event" );
	json.text( "e", name );
	json.num( "m", matchNumber );
	json.num( "f", TheGameLogic ? (Int)TheGameLogic->getFrame() : 0 );
	if( detail )
		json.text( "d", detail );
	json.close();
	sendLine( json.str() );
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::answer( Int requestID, Bool ok, const char *why )
{
	JsonLine json;
	json.open();
	json.text( "t", "ack" );
	json.num( "id", requestID );
	json.num( "ok", ok ? 1 : 0 );
	if( why && *why )
		json.text( "why", why );
	json.close();
	sendLine( json.str() );
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::answerAt( Int requestID, const Coord3D& pos )
{
	JsonLine json;
	json.open();
	json.text( "t", "ack" );
	json.num( "id", requestID );
	json.num( "ok", 1 );
	json.round( "x", pos.x );
	json.round( "y", pos.y );
	json.close();
	sendLine( json.str() );
}

// ------------------------------------------------------------------------------------------------
// Match tracking and control
// ------------------------------------------------------------------------------------------------
void AIBridgeData::clearMatchData()
{
	seen.clear();
	timers.clear();
	queue.clear();
	searches.clear();
	reserved.clear();
	ownMessages.clear();
	knownTypes.clear();
	knownUpgrades.clear();
	newTypes.clear();
	newUpgrades.clear();
	planText.erase();
	planChanged = TRUE;
	thinking = FALSE;
	cameraMoving = FALSE;
	lastOrderFrame = 0;
	ordersThisFrame = 0;
	lastStateTime = 0;
	lastOptionsTime = 0;
	lastSeenTime = 0;
	control = CONTROL_IDLE;
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::dropOrders( const char *why )
{
	std::deque<Order>::iterator order;
	for( order = queue.begin(); order != queue.end(); ++order )
		answer( order->requestID, FALSE, why );
	queue.clear();
	std::deque<PlacementSearch>::iterator search;
	for( search = searches.begin(); search != searches.end(); ++search )
		answer( search->order.requestID, FALSE, why );
	searches.clear();
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::setControl( ControlState state )
{
	if( control == state )
		return;
	control = state;
	cameraMoving = FALSE;
	hintUntil = 0;
	if( state != CONTROL_CLAUDE )
	{
		dropOrders( "the user has control" );
		thinking = FALSE;
	}
	// start clean, so the user's next order can't go to whatever was selected before the swap
	if( TheInGameUI )
	{
		TheInGameUI->placeBuildAvailable( nullptr, nullptr );
		TheInGameUI->setGUICommand( nullptr );
		TheInGameUI->deselectAllDrawables();
	}
	lastStateTime = 0;
	sendEvent( "control", state == CONTROL_CLAUDE ? "claude" : ( state == CONTROL_USER ? "user" : "idle" ) );
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::trackMatch()
{
	const Bool playable = isPlayableMatch();
	const UnsignedInt frame = playable ? TheGameLogic->getFrame() : 0;

	if( inMatch && ( playable == FALSE || frame < lastFrame ) )
	{
		if( matchOver == FALSE )
			sendEvent( "match_end", "left" );
		inMatch = FALSE;
		clearMatchData();
	}

	if( playable == FALSE )
		return;
	lastFrame = frame;

	if( inMatch == FALSE )
	{
		clearMatchData();
		inMatch = TRUE;
		matchOver = FALSE;
		++matchNumber;
		sendEvent( "match_start", TheGameLogic->isInLanGame() ? "lan" : "skirmish" );
	}

	if( matchOver || frame < 3 * LOGICFRAMES_PER_SECOND )
		return;

	Player *me = ThePlayerList->getLocalPlayer();
	const char *result = nullptr;
	if( me->isPlayerActive() == FALSE )
	{
		result = "defeat";
	}
	else
	{
		Int enemies = 0, alive = 0;
		for( Int i = 0; i < ThePlayerList->getPlayerCount(); ++i )
		{
			Player *player = ThePlayerList->getNthPlayer( i );
			if( player == nullptr || player == me || player->isPlayableSide() == FALSE || player->isPlayerObserver() )
				continue;
			if( me->getRelationship( player->getDefaultTeam() ) != ENEMIES )
				continue;
			++enemies;
			if( player->isPlayerActive() )
				++alive;
		}
		if( enemies > 0 && alive == 0 )
			result = "victory";
	}
	if( result )
	{
		matchOver = TRUE;
		if( control != CONTROL_IDLE )
			setControl( CONTROL_IDLE );
		sendEvent( "match_end", result );
	}
}

// ------------------------------------------------------------------------------------------------
// Reporting
// ------------------------------------------------------------------------------------------------
struct KindName { KindOfType kind; const char *name; };
static const KindName TheKindNames[] =
{
	{ KINDOF_STRUCTURE, "building" },
	{ KINDOF_INFANTRY, "infantry" },
	{ KINDOF_VEHICLE, "vehicle" },
	{ KINDOF_AIRCRAFT, "aircraft" },
	{ KINDOF_CAN_ATTACK, "armed" },
	{ KINDOF_DOZER, "builder" },
	{ KINDOF_HARVESTER, "gatherer" },
	{ KINDOF_TRANSPORT, "transport" },
	{ KINDOF_HERO, "hero" },
	{ KINDOF_DRONE, "drone" },
	{ KINDOF_COMMANDCENTER, "command_center" },
	{ KINDOF_FS_POWER, "power_plant" },
	{ KINDOF_FS_FACTORY, "factory" },
	{ KINDOF_FS_BARRACKS, "barracks" },
	{ KINDOF_FS_WARFACTORY, "war_factory" },
	{ KINDOF_FS_AIRFIELD, "airfield" },
	{ KINDOF_FS_SUPPLY_CENTER, "supply_center" },
	{ KINDOF_FS_SUPPLY_DROPZONE, "supply_dropzone" },
	{ KINDOF_FS_BLACK_MARKET, "black_market" },
	{ KINDOF_FS_INTERNET_CENTER, "internet_center" },
	{ KINDOF_FS_STRATEGY_CENTER, "strategy_center" },
	{ KINDOF_FS_ADVANCED_TECH, "advanced_tech" },
	{ KINDOF_FS_TECHNOLOGY, "tech" },
	{ KINDOF_FS_BASE_DEFENSE, "base_defense" },
	{ KINDOF_FS_SUPERWEAPON, "superweapon" },
	{ KINDOF_TECH_BUILDING, "tech_building" },
	{ KINDOF_SUPPLY_SOURCE, "supplies" },
	{ KINDOF_CAPTURABLE, "capturable" },
	{ KINDOF_REPAIR_PAD, "repair_pad" },
	{ KINDOF_HEAL_PAD, "heal_pad" },
	{ KINDOF_POWERED, "needs_power" },
	{ KINDOF_CRATE, "crate" },
	{ KINDOF_MONEY_HACKER, "hacker" },
	{ KINDOF_DEMOTRAP, "demo_trap" },
	{ KINDOF_REBUILD_HOLE, "rebuild_hole" },
	{ KINDOF_LINEBUILD, "wall" },
	{ KINDOF_CASH_GENERATOR, "makes_money" },
	{ KINDOF_CANNOT_BUILD_NEAR_SUPPLIES, "not_near_supplies" }
};

// ------------------------------------------------------------------------------------------------
void AIBridgeData::noteType( const ThingTemplate *type )
{
	if( type && knownTypes.insert( std::string( type->getName().str() ) ).second )
		newTypes.push_back( type );
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::noteUpgrade( const UpgradeTemplate *upgrade )
{
	if( upgrade && knownUpgrades.insert( std::string( upgrade->getUpgradeName().str() ) ).second )
		newUpgrades.push_back( upgrade );
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::writeButton( JsonLine& json, const CommandButton *button )
{
	const char *kind = nullptr;
	switch( button->getCommandType() )
	{
		case GUI_COMMAND_DOZER_CONSTRUCT:		kind = "build"; break;
		case GUI_COMMAND_UNIT_BUILD:				kind = "train"; break;
		case GUI_COMMAND_PLAYER_UPGRADE:
		case GUI_COMMAND_OBJECT_UPGRADE:		kind = "upgrade"; break;
		case GUI_COMMAND_SPECIAL_POWER:
		case GUI_COMMAND_SPECIAL_POWER_FROM_SHORTCUT:
		case GUI_COMMAND_SPECIAL_POWER_CONSTRUCT:
		case GUI_COMMAND_SPECIAL_POWER_CONSTRUCT_FROM_SHORTCUT:	kind = "power"; break;
		case GUI_COMMAND_FIRE_WEAPON:				kind = "weapon"; break;
		case GUI_COMMAND_SWITCH_WEAPON:			kind = "switch"; break;
		case GUI_COMMAND_HACK_INTERNET:			kind = "hack"; break;
		case GUI_COMMAND_TOGGLE_OVERCHARGE:	kind = "overcharge"; break;
		case GUI_COMMAND_COMBATDROP:				kind = "drop"; break;
		case GUICOMMANDMODE_HIJACK_VEHICLE:
		case GUICOMMANDMODE_CONVERT_TO_CARBOMB:
		case GUICOMMANDMODE_SABOTAGE_BUILDING:	kind = "enter"; break;
		default: return;		// moving, stopping, guarding and so on have their own orders
	}
	if( BitIsSet( button->getOptions(), SCRIPT_ONLY ) )
		return;

	const ThingTemplate *thing = button->getThingTemplate();
	if( thing && isUnitProducedBy( button ) )
	{
		const BuildableStatus status = thing->getBuildable();
		if( status == BSTATUS_NO || status == BSTATUS_ONLY_BY_AI )
			return;
	}

	json.open();
	json.text( "n", button->getName() );
	json.text( "k", kind );
	if( thing && isUnitProducedBy( button ) )
	{
		json.text( "u", thing->getName() );
		noteType( thing );
	}
	else if( isUpgradeButton( button ) && button->getUpgradeTemplate() )
	{
		json.text( "u", button->getUpgradeTemplate()->getUpgradeName() );
		noteUpgrade( button->getUpgradeTemplate() );
	}
	else
	{
		json.text( "to", getButtonTarget( button ) );
	}
	if( isPowerButton( button ) )
	{
		const SpecialPowerTemplate *power = button->getSpecialPowerTemplate();
		json.text( "pw", power->getName() );
		json.num( "rl", (Int)( power->getReloadTime() / LOGICFRAMES_PER_SECOND ) );
		if( power->getRadiusCursorRadius() > 0.0f )
			json.round( "rad", power->getRadiusCursorRadius() );
		if( power->getRequiredScience() != SCIENCE_INVALID )
			json.text( "sci", TheScienceStore->getInternalNameForScience( power->getRequiredScience() ) );
	}
	if( BitIsSet( button->getOptions(), NEED_UPGRADE ) && button->getUpgradeTemplate() )
		json.text( "up", button->getUpgradeTemplate()->getUpgradeName() );
	json.close();
}

// ------------------------------------------------------------------------------------------------
/** Describe every unit, building and upgrade the first time it comes up. Costs and requirements
	* come from the running game, so they match the player's army */
// ------------------------------------------------------------------------------------------------
void AIBridgeData::sendTypes( Player *me )
{
	Int sentThisTime = 0;
	while( newTypes.empty() == false && sentThisTime < 40 )
	{
		const ThingTemplate *type = newTypes.back();
		newTypes.pop_back();
		++sentThisTime;

		JsonLine json;
		json.open();
		json.text( "t", "type" );
		json.text( "n", type->getName() );
		json.text( "d", type->getDisplayName() );
		json.text( "s", type->getDefaultOwningSide() );
		json.num( "c", type->calcCostToBuild( me ) );
		json.num( "s10", type->calcTimeToBuild( me ) * 10 / LOGICFRAMES_PER_SECOND );
		if( type->getEnergyProduction() != 0 )
			json.num( "en", type->getEnergyProduction() );
		json.round( "r", type->getTemplateGeometryInfo().getBoundingCircleRadius() );
		if( type->getMaxSimultaneousOfType() != 0 )
			json.num( "max", (Int)type->getMaxSimultaneousOfType() );

		std::string kinds;
		for( Int k = 0; k < (Int)( sizeof( TheKindNames ) / sizeof( TheKindNames[ 0 ] ) ); ++k )
		{
			if( type->isKindOf( TheKindNames[ k ].kind ) )
			{
				if( kinds.empty() == false )
					kinds += ' ';
				kinds += TheKindNames[ k ].name;
			}
		}
		json.text( "k", kinds );

		const std::string missing = getMissingRequirements( type, me );
		if( missing.empty() == false )
			json.text( "req", missing );

		const WeaponTemplateSetVector& weaponSets = type->getWeaponTemplateSets();
		if( weaponSets.empty() == false )
		{
			json.openArray( "w" );
			for( Int slot = 0; slot < WEAPONSLOT_COUNT; ++slot )
			{
				const WeaponTemplate *weapon = weaponSets[ 0 ].getNth( (WeaponSlotType)slot );
				if( weapon == nullptr )
					continue;
				WeaponBonus noBonus;
				json.open();
				json.round( "r", weapon->getUnmodifiedAttackRange() );
				json.round( "d", weapon->getPrimaryDamage( noBonus ) );
				json.num( "dt", (Int)weapon->getDamageType() );
				json.num( "a", weapon->getAntiMask() );
				json.close();
			}
			json.closeArray();
		}

		const AsciiString& setName = type->friend_getCommandSetString();
		const CommandSet *buttons = setName.isEmpty() ? nullptr : TheControlBar->findCommandSet( setName );
		if( buttons )
		{
			json.openArray( "b" );
			for( Int b = 0; b < MAX_COMMANDS_PER_SET; ++b )
			{
				const CommandButton *button = buttons->getCommandButton( b );
				if( button )
					writeButton( json, button );
			}
			json.closeArray();
		}
		json.close();
		sendLine( json.str() );
	}

	while( newUpgrades.empty() == false )
	{
		const UpgradeTemplate *upgrade = newUpgrades.back();
		newUpgrades.pop_back();
		JsonLine json;
		json.open();
		json.text( "t", "upgrade" );
		json.text( "n", upgrade->getUpgradeName() );
		if( upgrade->getDisplayNameLabel().isNotEmpty() )
			json.text( "d", TheGameText->fetch( upgrade->getDisplayNameLabel().str() ) );
		json.num( "c", upgrade->calcCostToBuild( me ) );
		json.num( "s10", upgrade->calcTimeToBuild( me ) * 10 / LOGICFRAMES_PER_SECOND );
		json.close();
		sendLine( json.str() );
	}
}

// ------------------------------------------------------------------------------------------------
/** Keep our own memory of buildings, the way a player remembers them. A building destroyed under
	* the fog stays in the list until the player can see that the spot is empty */
// ------------------------------------------------------------------------------------------------
void AIBridgeData::updateSeen( Player *me )
{
	const UnsignedInt frame = TheGameLogic->getFrame();
	const Bool firstLook = seen.empty() && frame < 10 * LOGICFRAMES_PER_SECOND;

	for( Object *obj = TheGameLogic->getFirstObject(); obj; obj = obj->getNextObject() )
	{
		const Bool onPreview = obj->isKindOf( KINDOF_SUPPLY_SOURCE_ON_PREVIEW ) || obj->isKindOf( KINDOF_TECH_BUILDING );
		if( obj->isKindOf( KINDOF_STRUCTURE ) == FALSE && obj->isKindOf( KINDOF_SUPPLY_SOURCE ) == FALSE )
			continue;
		if( isUnitOrBuilding( obj ) == FALSE && onPreview == FALSE )
			continue;

		const Int id = (Int)obj->getID();
		if( obj->getControllingPlayer() == me )
		{
			seen.erase( id );
			continue;
		}

		if( canLocalPlayerSee( obj, me ) )
		{
			const ThingTemplate *type;
			Player *owner;
			getAppearance( obj, me, type, owner );
			const Bool hostile = owner && me->getRelationship( owner->getDefaultTeam() ) == ENEMIES;
			if( hostile == FALSE && isUsefulNeutral( obj ) == FALSE )
				continue;
			SeenThing& thing = seen[ id ];
			thing.type = type;
			thing.owner = owner ? owner->getPlayerIndex() : -1;
			thing.pos = *obj->getPosition();
			thing.lastSeen = frame;
			thing.supplies = getSupplyMoney( obj );
			thing.health = getHealthPercent( obj );
		}
		else if( firstLook && onPreview )
		{
			// the map preview shows every player where these are before the match starts
			SeenThing& thing = seen[ id ];
			thing.type = obj->getTemplate();
			thing.owner = -1;
			thing.pos = *obj->getPosition();
			thing.lastSeen = 0;
			thing.supplies = -1;
			thing.health = 100;
		}
	}

	SeenMap::iterator it = seen.begin();
	while( it != seen.end() )
	{
		SeenMap::iterator current = it++;
		if( current->second.lastSeen == frame )
			continue;
		if( ThePartitionManager->getShroudStatusForPlayer( me->getPlayerIndex(), &current->second.pos ) != CELLSHROUD_CLEAR )
			continue;
		Object *obj = TheGameLogic->findObjectByID( (ObjectID)current->first );
		if( obj == nullptr || obj->isDestroyed() || obj->isEffectivelyDead() )
			seen.erase( current );
	}
}

// ------------------------------------------------------------------------------------------------
static void writeOwnObject( JsonLine& json, Object *obj )
{
	const Coord3D *pos = obj->getPosition();
	json.open();
	json.num( "i", (Int)obj->getID() );
	json.text( "ty", obj->getTemplate()->getName() );
	json.round( "x", pos->x );
	json.round( "y", pos->y );
	json.num( "h", getHealthPercent( obj ) );
	if( obj->getBodyModule() )
		json.round( "mh", obj->getBodyModule()->getMaxHealth() );
	if( obj->getVeterancyLevel() != LEVEL_REGULAR )
		json.num( "v", (Int)obj->getVeterancyLevel() );
	if( obj->isContained() )
		json.num( "in", (Int)obj->getContainedBy()->getID() );
	json.flag( "air", obj->isAirborneTarget() );
	json.flag( "st", obj->testStatus( OBJECT_STATUS_STEALTHED ) );
	json.flag( "det", obj->testStatus( OBJECT_STATUS_STEALTHED ) && obj->testStatus( OBJECT_STATUS_DETECTED ) );
	json.flag( "nosel", obj->isSelectable() == FALSE );
	json.flag( "noammo", obj->isKindOf( KINDOF_AIRCRAFT ) && obj->isOutOfAmmo() );

	if( obj->isDisabled() )
	{
		const char *why = "disabled";
		if( obj->isDisabledByType( DISABLED_UNDERPOWERED ) )			why = "no power";
		else if( obj->isDisabledByType( DISABLED_HACKED ) )				why = "hacked";
		else if( obj->isDisabledByType( DISABLED_EMP ) )					why = "emp";
		else if( obj->isDisabledByType( DISABLED_UNMANNED ) )			why = "no crew";
		else if( obj->isDisabledByType( DISABLED_SUBDUED ) )			why = "jammed";
		else if( obj->isDisabledByType( DISABLED_HELD ) )					why = "held";
		json.text( "ds", why );
	}

	const char *activity = nullptr;
	Int targetID = 0;
	const Coord3D *goal = nullptr;
	if( obj->testStatus( OBJECT_STATUS_SOLD ) )
	{
		activity = "selling";
	}
	else if( obj->testStatus( OBJECT_STATUS_UNDER_CONSTRUCTION ) )
	{
		activity = "constructing";
		json.round( "uc", obj->getConstructionPercent() );
		json.num( "bid", (Int)obj->getBuilderID() );
	}
	else
	{
		AIUpdateInterface *ai = obj->getAIUpdateInterface();
		if( ai )
		{
			DozerAIInterface *dozer = ai->getDozerAIInterface();
			const SupplyTruckAIInterface *truck = ai->getSupplyTruckAIInterface();
			if( dozer && dozer->isTaskPending( DOZER_TASK_BUILD ) )
			{
				activity = "building";
				targetID = (Int)dozer->getTaskTarget( DOZER_TASK_BUILD );
			}
			else if( dozer && dozer->isTaskPending( DOZER_TASK_REPAIR ) )
			{
				activity = "repairing";
				targetID = (Int)dozer->getTaskTarget( DOZER_TASK_REPAIR );
			}
			else if( truck && truck->isCurrentlyFerryingSupplies() )
			{
				activity = "gathering";
			}
			else if( ai->isAttacking() )
			{
				activity = "attacking";
				const Object *victim = ai->getCurrentVictim();
				if( victim )
					targetID = (Int)victim->getID();
			}
			else if( ai->isMoving() )
			{
				activity = "moving";
				goal = ai->getGoalPosition();
			}
			else if( ai->isIdle() )
			{
				activity = "idle";
			}
			else
			{
				activity = "busy";
			}
		}
	}
	if( activity )
		json.text( "a", activity );
	if( targetID )
		json.num( "g", targetID );
	if( goal )
	{
		json.round( "gx", goal->x );
		json.round( "gy", goal->y );
	}

	ProductionUpdateInterface *production = obj->getProductionUpdateInterface();
	if( production && production->firstProduction() )
	{
		json.openArray( "q" );
		for( const ProductionEntry *entry = production->firstProduction(); entry; entry = production->nextProduction( entry ) )
		{
			json.open();
			if( entry->getProductionType() == PRODUCTION_UPGRADE && entry->getProductionUpgrade() )
			{
				json.text( "u", entry->getProductionUpgrade()->getUpgradeName() );
				json.num( "up", 1 );
			}
			else if( entry->getProductionObject() )
			{
				json.text( "u", entry->getProductionObject()->getName() );
				json.num( "id", (Int)entry->getProductionID() );
			}
			json.round( "p", entry->getPercentComplete() );
			json.close();
		}
		json.closeArray();
	}

	const ContainModuleInterface *contain = obj->getContain();
	if( contain && contain->getContainMax() > 0 )
	{
		json.num( "cn", (Int)contain->getContainCount() );
		json.num( "cm", contain->getContainMax() );
	}
	json.close();
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::sendState( Player *me )
{
	const UnsignedInt frame = TheGameLogic->getFrame();
	const Int myIndex = me->getPlayerIndex();

	JsonLine json;
	json.open();
	json.text( "t", "state" );
	json.num( "m", matchNumber );
	json.num( "f", (Int)frame );
	json.num( "sec", (Int)( frame / LOGICFRAMES_PER_SECOND ) );
	json.text( "mode", TheGameLogic->isInLanGame() ? "lan" : "skirmish" );
	json.text( "ctl", control == CONTROL_CLAUDE ? "claude" : ( control == CONTROL_USER ? "user" : "idle" ) );
	json.flag( "over", matchOver );

	Region3D extent;
	TheTerrainLogic->getExtent( &extent );
	json.round( "w", extent.hi.x );
	json.round( "h", extent.hi.y );

	json.open( "me" );
	json.num( "i", myIndex );
	json.text( "side", me->getSide() );
	json.text( "army", me->getPlayerTemplate()->getDisplayName() );
	json.num( "cash", (Int)me->getMoney()->countMoney() );
	json.num( "pp", me->getEnergy()->getProduction() );
	json.num( "pc", me->getEnergy()->getConsumption() );
	json.num( "rank", me->getRankLevel() );
	json.num( "gp", me->getSciencePurchasePoints() );
	json.flag( "radar", me->hasRadar() );
	json.close();

	json.openArray( "players" );
	for( Int i = 0; i < ThePlayerList->getPlayerCount(); ++i )
	{
		Player *player = ThePlayerList->getNthPlayer( i );
		if( player == nullptr || player == me || player->isPlayableSide() == FALSE || player->isPlayerObserver() )
			continue;
		json.open();
		json.num( "i", player->getPlayerIndex() );
		json.text( "n", player->getPlayerDisplayName() );
		json.text( "r", getRelationLetter( me->getRelationship( player->getDefaultTeam() ) ) );
		json.flag( "cpu", player->getPlayerType() == PLAYER_COMPUTER );
		json.flag( "dead", player->isPlayerActive() == FALSE );
		const Int slotIndex = ThePlayerList->getSlotIndex( player->getPlayerIndex() );
		const GameSlot *slot = ( TheGameInfo && slotIndex >= 0 ) ? TheGameInfo->getConstSlot( slotIndex ) : nullptr;
		if( slot )
			json.text( "army", slot->getApparentPlayerTemplateDisplayName() );		// says "Random" when that is all the menu showed
		json.close();
	}
	json.closeArray();

	json.openArray( "own" );
	Object *obj;
	for( obj = TheGameLogic->getFirstObject(); obj; obj = obj->getNextObject() )
	{
		if( obj->getControllingPlayer() != me || obj->isDestroyed() || obj->isEffectivelyDead() || isUnitOrBuilding( obj ) == FALSE )
			continue;
		noteType( obj->getTemplate() );
		writeOwnObject( json, obj );
	}
	json.closeArray();

	json.openArray( "vis" );
	for( obj = TheGameLogic->getFirstObject(); obj; obj = obj->getNextObject() )
	{
		if( obj->getControllingPlayer() == me )
			continue;
		const Bool crate = obj->isKindOf( KINDOF_CRATE );
		const Bool missile = obj->isKindOf( KINDOF_BALLISTIC_MISSILE );
		if( crate == FALSE && missile == FALSE && isUnitOrBuilding( obj ) == FALSE && obj->isKindOf( KINDOF_SUPPLY_SOURCE ) == FALSE )
			continue;
		if( canLocalPlayerSee( obj, me ) == FALSE )
			continue;

		const ThingTemplate *type;
		Player *owner;
		getAppearance( obj, me, type, owner );
		const Relationship relation = owner ? me->getRelationship( owner->getDefaultTeam() ) : NEUTRAL;
		if( relation == NEUTRAL && isUsefulNeutral( obj ) == FALSE )
			continue;

		noteType( type );
		json.open();
		json.num( "i", (Int)obj->getID() );
		json.text( "ty", type->getName() );
		json.num( "p", owner ? owner->getPlayerIndex() : -1 );
		json.text( "r", getRelationLetter( relation ) );
		json.round( "x", obj->getPosition()->x );
		json.round( "y", obj->getPosition()->y );
		json.num( "h", getHealthPercent( obj ) );
		if( obj->getVeterancyLevel() != LEVEL_REGULAR )
			json.num( "v", (Int)obj->getVeterancyLevel() );
		json.flag( "air", obj->isAirborneTarget() );
		json.flag( "msl", missile );
		json.flag( "crate", crate );
		json.flag( "uc", obj->testStatus( OBJECT_STATUS_UNDER_CONSTRUCTION ) );
		json.flag( "nocrew", obj->isDisabledByType( DISABLED_UNMANNED ) );
		json.close();
	}
	json.closeArray();

	json.openArray( "mem" );
	SeenMap::iterator it;
	for( it = seen.begin(); it != seen.end(); ++it )
	{
		const SeenThing& thing = it->second;
		Player *owner = thing.owner >= 0 ? ThePlayerList->getNthPlayer( thing.owner ) : nullptr;
		noteType( thing.type );
		json.open();
		json.num( "i", it->first );
		json.text( "ty", thing.type->getName() );
		json.num( "p", thing.owner );
		json.text( "r", getRelationLetter( owner ? me->getRelationship( owner->getDefaultTeam() ) : NEUTRAL ) );
		json.round( "x", thing.pos.x );
		json.round( "y", thing.pos.y );
		json.num( "h", thing.health );
		json.num( "ls", thing.lastSeen == 0 ? -1 : (Int)( ( frame - thing.lastSeen ) / LOGICFRAMES_PER_SECOND ) );
		if( thing.supplies >= 0 )
			json.num( "sup", thing.supplies );
		json.close();
	}
	json.closeArray();

	// poison, radiation and fire on the ground
	json.openArray( "hz" );
	for( obj = TheGameLogic->getFirstObject(); obj; obj = obj->getNextObject() )
	{
		if( obj->isKindOf( KINDOF_CLEANUP_HAZARD ) == FALSE || canLocalPlayerSee( obj, me ) == FALSE )
			continue;
		json.open();
		json.round( "x", obj->getPosition()->x );
		json.round( "y", obj->getPosition()->y );
		json.round( "r", obj->getGeometryInfo().getBoundingCircleRadius() );
		json.close();
	}
	json.closeArray();

	// superweapon countdowns, only while the game itself is showing them
	json.openArray( "swt" );
	const UnsignedInt now = timeGetTime();
	std::vector<TimerOnScreen>::iterator timer = timers.begin();
	while( timer != timers.end() )
	{
		if( now - timer->when > 1500 )
		{
			timer = timers.erase( timer );
			continue;
		}
		json.open();
		json.num( "p", timer->player );
		json.text( "n", timer->name );
		json.num( "s", timer->seconds );
		json.flag( "rdy", timer->ready );
		json.close();
		++timer;
	}
	json.closeArray();

	json.close();

	// new descriptions go first, so the reader never meets a name it doesn't know
	sendTypes( me );
	sendLine( json.str() );
}

// ------------------------------------------------------------------------------------------------
/** What can be built, trained, researched and fired right now, with reasons for what can't */
// ------------------------------------------------------------------------------------------------
void AIBridgeData::sendOptions( Player *me )
{
	JsonLine json;
	json.open();
	json.text( "t", "options" );
	json.num( "m", matchNumber );
	json.num( "f", (Int)TheGameLogic->getFrame() );

	JsonLine powers;
	powers.openArray( "pow" );

	json.openArray( "by" );
	for( Object *obj = TheGameLogic->getFirstObject(); obj; obj = obj->getNextObject() )
	{
		if( obj->getControllingPlayer() != me || obj->isDestroyed() || obj->isEffectivelyDead() || isUnitOrBuilding( obj ) == FALSE )
			continue;
		if( obj->testStatus( OBJECT_STATUS_UNDER_CONSTRUCTION ) || obj->testStatus( OBJECT_STATUS_SOLD ) )
			continue;
		const CommandSet *buttons = getButtons( obj );
		if( buttons == nullptr )
			continue;

		Bool opened = FALSE;
		for( Int b = 0; b < MAX_COMMANDS_PER_SET; ++b )
		{
			const CommandButton *button = buttons->getCommandButton( b );
			if( button == nullptr || BitIsSet( button->getOptions(), SCRIPT_ONLY ) )
				continue;

			if( isPowerButton( button ) )
			{
				const SpecialPowerTemplate *power = button->getSpecialPowerTemplate();
				const ScienceType science = power->getRequiredScience();
				if( science != SCIENCE_INVALID && me->hasScience( science ) == FALSE )
					continue;
				SpecialPowerModuleInterface *module = obj->getSpecialPowerModule( power );
				if( module == nullptr )
					continue;
				const std::string why = whyCantPress( obj, button, me );
				if( why.compare( 0, 5, "needs" ) == 0 )
					continue;
				const UnsignedInt now = TheGameLogic->getFrame();
				const UnsignedInt ready = module->getReadyFrame();
				powers.open();
				powers.text( "b", button->getName() );
				powers.num( "s", (Int)obj->getID() );
				powers.num( "ok", why.empty() ? 1 : 0 );
				powers.num( "sec", ready > now ? (Int)( ( ready - now ) / LOGICFRAMES_PER_SECOND ) : 0 );
				if( why.empty() == false )
					powers.text( "w", why );
				powers.close();
				continue;
			}

			std::string why;
			const char *name = nullptr;
			const char *kind = nullptr;
			Int cost = 0;
			if( isUnitProducedBy( button ) && button->getThingTemplate() )
			{
				const ThingTemplate *thing = button->getThingTemplate();
				const BuildableStatus status = thing->getBuildable();
				if( status == BSTATUS_NO || status == BSTATUS_ONLY_BY_AI )
					continue;
				name = thing->getName().str();
				kind = button->getCommandType() == GUI_COMMAND_DOZER_CONSTRUCT ? "B" : "U";
				cost = thing->calcCostToBuild( me );
				why = whyCantMake( obj, thing, me );
			}
			else if( isUpgradeButton( button ) && button->getUpgradeTemplate() )
			{
				name = button->getUpgradeTemplate()->getUpgradeName().str();
				kind = "R";
				cost = button->getUpgradeTemplate()->calcCostToBuild( me );
				why = whyCantUpgrade( obj, button, me );
				if( why == "done" )
					continue;
			}
			if( name == nullptr )
				continue;

			if( opened == FALSE )
			{
				json.open();
				json.num( "i", (Int)obj->getID() );
				json.openArray( "b" );
				opened = TRUE;
			}
			json.open();
			json.text( "n", name );
			json.text( "k", kind );
			json.num( "c", cost );
			if( why.empty() == false )
				json.text( "w", why );
			json.close();
		}
		if( opened )
		{
			json.closeArray();
			json.close();
		}
	}
	json.closeArray();
	powers.closeArray();

	json.openArray( "sci" );
	ScienceVec available, later;
	TheScienceStore->getPurchasableSciences( me, available, later );
	for( Int pass = 0; pass < 2; ++pass )
	{
		const ScienceVec& list = pass == 0 ? available : later;
		for( UnsignedInt s = 0; s < list.size(); ++s )
		{
			if( me->isScienceHidden( list[ s ] ) || me->isScienceDisabled( list[ s ] ) )
				continue;
			UnicodeString name, description;
			TheScienceStore->getNameAndDescription( list[ s ], name, description );
			json.open();
			json.text( "n", TheScienceStore->getInternalNameForScience( list[ s ] ) );
			json.text( "d", name );
			json.num( "c", TheScienceStore->getSciencePurchaseCost( list[ s ] ) );
			json.flag( "ok", pass == 0 );
			json.close();
		}
	}
	json.closeArray();

	// how much of the map has been explored: . never seen, o seen before, # in view now
	Region3D extent;
	TheTerrainLogic->getExtent( &extent );
	std::string fog;
	for( Int gy = 0; gy < FOG_GRID; ++gy )
	{
		for( Int gx = 0; gx < FOG_GRID; ++gx )
		{
			Coord3D pos;
			pos.x = extent.lo.x + ( extent.hi.x - extent.lo.x ) * ( gx + 0.5f ) / FOG_GRID;
			pos.y = extent.lo.y + ( extent.hi.y - extent.lo.y ) * ( gy + 0.5f ) / FOG_GRID;
			pos.z = 0.0f;
			const CellShroudStatus status = ThePartitionManager->getShroudStatusForPlayer( me->getPlayerIndex(), &pos );
			fog += status == CELLSHROUD_CLEAR ? '#' : ( status == CELLSHROUD_FOGGED ? 'o' : '.' );
		}
	}
	json.text( "fog", fog );
	json.num( "fogn", FOG_GRID );

	// the numbered start positions, as shown on the map preview
	json.openArray( "starts" );
	for( Waypoint *way = TheTerrainLogic->getFirstWaypoint(); way; way = way->getNext() )
	{
		const char *name = way->getName().str();
		if( strncmp( name, "Player_", 7 ) != 0 || strstr( name, "_Start" ) == nullptr )
			continue;
		json.open();
		json.num( "n", atoi( name + 7 ) );
		json.round( "x", way->getLocation()->x );
		json.round( "y", way->getLocation()->y );
		json.close();
	}
	json.closeArray();

	std::string line = json.str();
	line += ',';
	line += powers.str();
	line += '}';
	sendTypes( me );
	sendLine( line );
}

// ------------------------------------------------------------------------------------------------
// Orders
// ------------------------------------------------------------------------------------------------
static void splitWords( const std::string& text, std::vector<std::string>& words )
{
	std::string word;
	for( std::string::size_type i = 0; i <= text.size(); ++i )
	{
		const char c = i < text.size() ? text[ i ] : ' ';
		if( c == ' ' || c == '\t' )
		{
			if( word.empty() == false )
				words.push_back( word );
			word.erase();
		}
		else
		{
			word += c;
		}
	}
}

// ------------------------------------------------------------------------------------------------
static Object *findOwnObject( ObjectID id, Player *me, std::string& why )
{
	char buf[ 80 ];
	Object *obj = TheGameLogic->findObjectByID( id );
	if( obj == nullptr || obj->isDestroyed() || obj->isEffectivelyDead() )
	{
		sprintf( buf, "%d no longer exists", (Int)id );
		why = buf;
		return nullptr;
	}
	if( obj->getControllingPlayer() != me )
	{
		sprintf( buf, "%d is not yours", (Int)id );
		why = buf;
		return nullptr;
	}
	return obj;
}

// ------------------------------------------------------------------------------------------------
/** A target has to be something the player could click on right now */
// ------------------------------------------------------------------------------------------------
static Object *findTarget( ObjectID id, Player *me, std::string& why )
{
	Object *obj = TheGameLogic->findObjectByID( id );
	if( obj && obj->getControllingPlayer() == me && obj->isDestroyed() == FALSE && obj->isEffectivelyDead() == FALSE )
		return obj;
	if( obj == nullptr || canLocalPlayerSee( obj, me ) == FALSE )
	{
		// the same words whether it is dead or only hidden, so the answer gives nothing away
		why = "that target isn't visible right now. Attack-move to where it was last seen instead";
		return nullptr;
	}
	return obj;
}

// ------------------------------------------------------------------------------------------------
static const CommandButton *findButton( const Object *obj, const char *name )
{
	const CommandSet *buttons = getButtons( obj );
	if( buttons == nullptr )
		return nullptr;
	for( Int b = 0; b < MAX_COMMANDS_PER_SET; ++b )
	{
		const CommandButton *button = buttons->getCommandButton( b );
		if( button && button->getName().compareNoCase( name ) == 0 )
			return button;
	}
	return nullptr;
}

// ------------------------------------------------------------------------------------------------
static const CommandButton *findProductionButton( const Object *obj, const char *name, Bool upgrade )
{
	const CommandSet *buttons = getButtons( obj );
	if( buttons == nullptr )
		return nullptr;
	for( Int b = 0; b < MAX_COMMANDS_PER_SET; ++b )
	{
		const CommandButton *button = buttons->getCommandButton( b );
		if( button == nullptr )
			continue;
		if( upgrade )
		{
			if( isUpgradeButton( button ) && button->getUpgradeTemplate() &&
					button->getUpgradeTemplate()->getUpgradeName().compareNoCase( name ) == 0 )
				return button;
		}
		else if( isUnitProducedBy( button ) && button->getThingTemplate() &&
						 button->getThingTemplate()->getName().compareNoCase( name ) == 0 )
		{
			return button;
		}
	}
	return nullptr;
}

// ------------------------------------------------------------------------------------------------
static Bool readPosition( const std::vector<std::string>& words, UnsignedInt at, Coord3D& pos )
{
	if( words.size() < at + 2 )
		return FALSE;
	char *end = nullptr;
	pos.x = (Real)strtod( words[ at ].c_str(), &end );
	if( end == words[ at ].c_str() )
		return FALSE;
	pos.y = (Real)strtod( words[ at + 1 ].c_str(), &end );
	if( end == words[ at + 1 ].c_str() )
		return FALSE;

	// keep it on the map, the way a mouse click would be
	Region3D extent;
	TheTerrainLogic->getExtent( &extent );
	const Real margin = 10.0f;
	if( !( pos.x > extent.lo.x + margin ) )	pos.x = extent.lo.x + margin;
	if( !( pos.y > extent.lo.y + margin ) )	pos.y = extent.lo.y + margin;
	if( pos.x > extent.hi.x - margin )	pos.x = extent.hi.x - margin;
	if( pos.y > extent.hi.y - margin )	pos.y = extent.hi.y - margin;
	pos.z = TheTerrainLogic->getGroundHeight( pos.x, pos.y );
	return TRUE;
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::handleLine( const std::string& line )
{
	// "<request id> <VERB> <arguments> | <object id> <object id> ..."
	const std::string::size_type bar = line.find( '|' );
	std::vector<std::string> words;
	splitWords( bar == std::string::npos ? line : line.substr( 0, bar ), words );
	if( words.size() < 2 )
	{
		answer( words.empty() ? 0 : atoi( words[ 0 ].c_str() ), FALSE, "I need a number and an order" );
		return;
	}

	const Int requestID = atoi( words[ 0 ].c_str() );
	const std::string& verb = words[ 1 ];

	// ---- things that aren't orders to units
	if( verb == "PING" )
	{
		answer( requestID, TRUE );
		return;
	}
	if( verb == "PLAN" )
	{
		std::string::size_type at = line.find( "PLAN" ) + 4;
		while( at < line.size() && line[ at ] == ' ' )
			++at;
		planText = line.substr( at, 240 );
		planChanged = TRUE;
		answer( requestID, TRUE );
		return;
	}
	if( verb == "THINKING" )
	{
		thinking = words.size() > 2 && words[ 2 ] == "1";
		answer( requestID, TRUE );
		return;
	}
	if( verb == "TAKE" )
	{
		if( inMatch == FALSE || matchOver )
			answer( requestID, FALSE, "no match is running" );
		else if( control == CONTROL_USER )
			answer( requestID, FALSE, "the user has control. They press F11 to hand it back" );
		else
		{
			setControl( CONTROL_CLAUDE );
			answer( requestID, TRUE );
		}
		return;
	}
	if( verb == "RELEASE" )
	{
		if( control != CONTROL_IDLE )
			setControl( CONTROL_IDLE );
		answer( requestID, TRUE );
		return;
	}

	if( inMatch == FALSE || matchOver )
	{
		answer( requestID, FALSE, "no match is running" );
		return;
	}
	if( control != CONTROL_CLAUDE )
	{
		answer( requestID, FALSE, control == CONTROL_USER ? "the user has control" : "ask for control first" );
		return;
	}

	if( verb == "CAMERA" )
	{
		if( readPosition( words, 2, cameraTarget ) == FALSE )
		{
			answer( requestID, FALSE, "I need x and y" );
			return;
		}
		if( cameraMoving == FALSE )
			lastCameraTime = timeGetTime();
		cameraMoving = TRUE;
		answer( requestID, TRUE );
		return;
	}

	// ---- orders to units
	Player *me = ThePlayerList->getLocalPlayer();
	Order order;
	order.requestID = requestID;
	std::string why;

	std::vector<std::string> idWords;
	if( bar != std::string::npos )
		splitWords( line.substr( bar + 1 ), idWords );
	std::vector<Object *> objects;
	std::set<Int> already;
	for( UnsignedInt i = 0; i < idWords.size(); ++i )
	{
		const Int id = atoi( idWords[ i ].c_str() );
		if( already.insert( id ).second == false )
			continue;
		Object *obj = findOwnObject( (ObjectID)id, me, why );
		if( obj == nullptr )
			continue;
		if( obj->isContained() )
		{
			why = "it is inside something. Unload it first";
			continue;
		}
		if( obj->isSelectable() == FALSE )
		{
			why = "that unit can't be selected";
			continue;
		}
		objects.push_back( obj );
	}

	if( verb == "SCIENCE" )
	{
		order.kind = ORDER_SCIENCE;
		order.science = words.size() > 2 ? TheScienceStore->getScienceFromInternalName( AsciiString( words[ 2 ].c_str() ) ) : SCIENCE_INVALID;
		if( order.science == SCIENCE_INVALID || TheScienceStore->isValidScience( order.science ) == FALSE )
			why = "there is no general's power with that name";
		else if( me->hasScience( order.science ) )
			why = "you already have that";
		else if( me->isCapableOfPurchasingScience( order.science ) == FALSE )
			why = "not enough general's points, or an earlier power is needed first";
		else
			why.erase();
		if( why.empty() )
			queue.push_back( order );
		answer( requestID, why.empty(), why.c_str() );
		return;
	}

	if( objects.empty() )
	{
		answer( requestID, FALSE, idWords.empty() ? "no units were given" : why.c_str() );
		return;
	}
	why.erase();

	UnsignedInt n;
	std::vector<Object *> able;
	const ObjectID targetID = words.size() > 2 ? (ObjectID)atoi( words[ 2 ].c_str() ) : INVALID_ID;

	if( verb == "MOVE" || verb == "ATTACKMOVE" || verb == "FORCEATTACK" || verb == "GUARD" || verb == "RALLY" )
	{
		if( readPosition( words, 2, order.pos ) == FALSE )
		{
			answer( requestID, FALSE, "I need x and y" );
			return;
		}
		order.hasPos = TRUE;
		order.kind = verb == "MOVE" ? ORDER_MOVE : verb == "ATTACKMOVE" ? ORDER_ATTACK_MOVE :
								 verb == "FORCEATTACK" ? ORDER_FORCE_ATTACK_GROUND : verb == "GUARD" ? ORDER_GUARD : ORDER_RALLY;
		for( n = 0; n < objects.size(); ++n )
		{
			const Bool building = objects[ n ]->isKindOf( KINDOF_STRUCTURE );
			if( order.kind == ORDER_RALLY )
			{
				if( building && objects[ n ]->getObjectExitInterface() )
					able.push_back( objects[ n ] );
				else
					why = "it has no rally point";
			}
			else if( building && order.kind != ORDER_FORCE_ATTACK_GROUND )
			{
				why = "buildings can't move";
			}
			else if( objects[ n ]->getAIUpdateInterface() == nullptr )
			{
				why = "it can't take that order";
			}
			else
			{
				able.push_back( objects[ n ] );
			}
		}
	}
	else if( verb == "STOP" || verb == "SCATTER" )
	{
		order.kind = verb == "STOP" ? ORDER_STOP : ORDER_SCATTER;
		able = objects;
	}
	else if( verb == "SELL" || verb == "CANCELBUILD" )
	{
		order.kind = verb == "SELL" ? ORDER_SELL : ORDER_CANCEL_BUILD;
		for( n = 0; n < objects.size(); ++n )
		{
			const Bool unfinished = objects[ n ]->testStatus( OBJECT_STATUS_UNDER_CONSTRUCTION );
			if( objects[ n ]->isKindOf( KINDOF_STRUCTURE ) == FALSE )
				why = "only buildings can be sold";
			else if( order.kind == ORDER_CANCEL_BUILD && unfinished == FALSE )
				why = "it is already finished. Sell it instead";
			else if( order.kind == ORDER_SELL && unfinished )
				why = "it is still being built. Cancel it instead";
			else if( objects[ n ]->testStatus( OBJECT_STATUS_SOLD ) || objects[ n ]->isDisabledByType( DISABLED_SUBDUED ) ||
							 objects[ n ]->testScriptStatusBit( OBJECT_STATUS_SCRIPT_UNSELLABLE ) )
				why = "it can't be sold right now";
			else
				able.push_back( objects[ n ] );
		}
	}
	else if( verb == "EVACUATE" )
	{
		order.kind = ORDER_EVACUATE;
		for( n = 0; n < objects.size(); ++n )
		{
			if( objects[ n ]->getContain() && objects[ n ]->getContain()->getContainCount() > 0 )
				able.push_back( objects[ n ] );
			else
				why = "it is empty";
		}
	}
	else if( verb == "TRAIN" || verb == "BUILD" || verb == "UPGRADE" )
	{
		if( words.size() < 3 )
		{
			answer( requestID, FALSE, "I need a name" );
			return;
		}
		Object *producer = objects[ 0 ];
		const CommandButton *button = findProductionButton( producer, words[ 2 ].c_str(), verb == "UPGRADE" );
		if( button == nullptr )
		{
			answer( requestID, FALSE, "it can't make that" );
			return;
		}
		if( verb == "UPGRADE" )
		{
			why = whyCantUpgrade( producer, button, me );
			if( why == "done" )
				why = "you already have that";
			order.kind = ORDER_UPGRADE;
			order.upgrade = button->getUpgradeTemplate();
		}
		else
		{
			order.thing = button->getThingTemplate();
			why = whyCantMake( producer, order.thing, me );
			if( ( button->getCommandType() == GUI_COMMAND_DOZER_CONSTRUCT ) != ( verb == "BUILD" ) )
				why = verb == "BUILD" ? "that is a unit. Train it instead" : "that is a building. Build it instead";
		}
		if( why.empty() == false )
		{
			answer( requestID, FALSE, why.c_str() );
			return;
		}
		order.ids.push_back( producer->getID() );
		if( verb == "TRAIN" )
		{
			order.kind = ORDER_TRAIN;
			order.number = words.size() > 3 ? atoi( words[ 3 ].c_str() ) : 1;
			if( order.number < 1 )
				order.number = 1;
			if( order.number > MAX_BUILD_QUEUE_BUTTONS )
				order.number = MAX_BUILD_QUEUE_BUTTONS;
			const Int cost = order.thing->calcCostToBuild( me );
			const Int affordable = cost > 0 ? (Int)me->getMoney()->countMoney() / cost : order.number;
			if( order.number > affordable )
			{
				char buf[ 80 ];
				sprintf( buf, "only enough money for %d", affordable );
				why = buf;
				order.number = affordable;
			}
		}
		else if( verb == "BUILD" )
		{
			order.kind = ORDER_BUILD;
			if( readPosition( words, 3, order.pos ) == FALSE )
			{
				answer( requestID, FALSE, "I need x and y" );
				return;
			}
			order.hasPos = TRUE;
			const Real radius = words.size() > 5 ? (Real)atof( words[ 5 ].c_str() ) : 200.0f;
			const Real gap = words.size() > 6 ? (Real)atof( words[ 6 ].c_str() ) : 0.0f;
			order.angle = words.size() > 7 ? (Real)( atof( words[ 7 ].c_str() ) * 3.14159265 / 180.0 ) : order.thing->getPlacementViewAngle();
			addSearch( order, radius, gap );		// answered when a spot is found
			return;
		}
		queue.push_back( order );
		answer( requestID, TRUE, why.c_str() );
		return;
	}
	else if( verb == "CANCEL" || verb == "CANCELUPGRADE" )
	{
		ProductionUpdateInterface *production = objects[ 0 ]->getProductionUpdateInterface();
		order.kind = verb == "CANCEL" ? ORDER_CANCEL_TRAIN : ORDER_CANCEL_UPGRADE;
		order.number = words.size() > 2 ? atoi( words[ 2 ].c_str() ) : 0;
		why = "that isn't in its queue";
		for( const ProductionEntry *entry = production ? production->firstProduction() : nullptr; entry; entry = production->nextProduction( entry ) )
		{
			if( order.kind == ORDER_CANCEL_TRAIN && entry->getProductionType() == PRODUCTION_UNIT && (Int)entry->getProductionID() == order.number )
				why.erase();
			if( order.kind == ORDER_CANCEL_UPGRADE && entry->getProductionUpgrade() && words.size() > 2 &&
					entry->getProductionUpgrade()->getUpgradeName().compareNoCase( words[ 2 ].c_str() ) == 0 )
			{
				order.upgrade = entry->getProductionUpgrade();
				why.erase();
			}
		}
		if( why.empty() )
			able.push_back( objects[ 0 ] );
	}
	else if( verb == "ATTACK" || verb == "GUARDUNIT" || verb == "REPAIR" || verb == "RESUME" || verb == "GETREPAIRED" ||
					 verb == "GETHEALED" || verb == "ENTER" || verb == "DOCK" )
	{
		Object *target = findTarget( targetID, me, why );
		if( target == nullptr )
		{
			answer( requestID, FALSE, why.c_str() );
			return;
		}
		order.target = targetID;
		for( n = 0; n < objects.size(); ++n )
		{
			Object *obj = objects[ n ];
			Bool can = FALSE;
			if( verb == "ATTACK" )
			{
				order.kind = ORDER_ATTACK;
				const CanAttackResult result = TheActionManager->getCanAttackObject( obj, target, CMD_FROM_PLAYER, ATTACK_NEW_TARGET );
				can = result == ATTACKRESULT_POSSIBLE || result == ATTACKRESULT_POSSIBLE_AFTER_MOVING;
				why = "it can't attack that target";
			}
			else if( verb == "GUARDUNIT" )
			{
				order.kind = ORDER_GUARD_OBJECT;
				can = obj != target && obj->getAIUpdateInterface() != nullptr && obj->isKindOf( KINDOF_STRUCTURE ) == FALSE;
				why = "it can't guard that";
			}
			else if( verb == "REPAIR" )
			{
				order.kind = ORDER_REPAIR;
				can = TheActionManager->canRepairObject( obj, target, CMD_FROM_PLAYER );
				why = "it can't repair that, or it isn't damaged";
			}
			else if( verb == "RESUME" )
			{
				order.kind = ORDER_RESUME;
				can = TheActionManager->canResumeConstructionOf( obj, target, CMD_FROM_PLAYER );
				why = "it can't continue building that, or someone already is";
			}
			else if( verb == "GETREPAIRED" )
			{
				order.kind = ORDER_GET_REPAIRED;
				can = TheActionManager->canGetRepairedAt( obj, target, CMD_FROM_PLAYER );
				why = "it can't be repaired there, or it isn't damaged";
			}
			else if( verb == "GETHEALED" )
			{
				order.kind = ORDER_GET_HEALED;
				can = TheActionManager->canGetHealedAt( obj, target, CMD_FROM_PLAYER );
				why = "it can't be healed there, or it isn't hurt";
			}
			else if( verb == "ENTER" )
			{
				order.kind = ORDER_ENTER;
				can = TheActionManager->canEnterObject( obj, target, CMD_FROM_PLAYER, CHECK_CAPACITY ) ||
							TheActionManager->canHijackVehicle( obj, target, CMD_FROM_PLAYER ) ||
							TheActionManager->canConvertObjectToCarBomb( obj, target, CMD_FROM_PLAYER ) ||
							TheActionManager->canSabotageBuilding( obj, target, CMD_FROM_PLAYER );
				why = "it can't go in there, or there is no room";
			}
			else
			{
				order.kind = ORDER_DOCK;
				can = TheActionManager->canDockAt( obj, target, CMD_FROM_PLAYER );
				why = "it can't gather or unload there";
			}
			if( can )
				able.push_back( obj );
		}
	}
	else if( verb == "ABILITY" )
	{
		// "ABILITY <button> [@<target id> | <x> <y>]"
		if( words.size() < 3 )
		{
			answer( requestID, FALSE, "I need the name of the ability" );
			return;
		}
		order.kind = ORDER_ABILITY;
		Object *target = nullptr;
		if( words.size() > 3 && words[ 3 ][ 0 ] == '@' )
		{
			order.target = (ObjectID)atoi( words[ 3 ].c_str() + 1 );
			target = findTarget( order.target, me, why );
			if( target == nullptr )
			{
				answer( requestID, FALSE, why.c_str() );
				return;
			}
			order.pos = *target->getPosition();
		}
		else if( words.size() > 4 )
		{
			if( readPosition( words, 3, order.pos ) == FALSE )
			{
				answer( requestID, FALSE, "I need x and y" );
				return;
			}
			order.hasPos = TRUE;
		}
		for( n = 0; n < objects.size(); ++n )
		{
			const CommandButton *button = findButton( objects[ n ], words[ 2 ].c_str() );
			if( button == nullptr || ( order.button && order.button != button ) )
			{
				if( why.empty() )
					why = "it doesn't have that ability";
				continue;
			}
			std::string reason;
			const char *wants = getButtonTarget( button );
			if( isUnitProducedBy( button ) || isUpgradeButton( button ) )
				reason = "use build, train or upgrade for that";
			else if( strcmp( wants, "obj" ) == 0 && target == nullptr )
				reason = "it needs a target unit or building";
			else if( strcmp( wants, "pos" ) == 0 && order.hasPos == FALSE && target == nullptr )
				reason = "it needs a position";
			else if( strcmp( wants, "any" ) == 0 && order.hasPos == FALSE && target == nullptr )
				reason = "it needs a target or a position";
			else
				reason = whyCantPress( objects[ n ], button, me );

			if( reason.empty() && isPowerButton( button ) )
			{
				const SpecialPowerTemplate *power = button->getSpecialPowerTemplate();
				if( target && BitIsSet( button->getOptions(), COMMAND_OPTION_NEED_OBJECT_TARGET ) &&
						TheActionManager->canDoSpecialPowerAtObject( objects[ n ], target, CMD_FROM_PLAYER, power, button->getOptions() ) == FALSE )
					reason = "it can't use that on this target";
			}
			if( reason.empty() == false )
			{
				why = reason;
				continue;
			}
			order.button = button;
			able.push_back( objects[ n ] );
		}
	}
	else
	{
		answer( requestID, FALSE, "I don't know that order" );
		return;
	}

	if( able.empty() )
	{
		answer( requestID, FALSE, why.c_str() );
		return;
	}
	for( n = 0; n < able.size(); ++n )
		order.ids.push_back( able[ n ]->getID() );
	queue.push_back( order );

	const Int skipped = (Int)idWords.size() - (Int)able.size();
	if( skipped > 0 && why.empty() == false )
	{
		char buf[ 32 ];
		sprintf( buf, "%d left out: ", skipped );
		answer( requestID, TRUE, ( buf + why ).c_str() );
	}
	else
	{
		answer( requestID, TRUE );
	}
}

// ------------------------------------------------------------------------------------------------
// Finding a place to build
// ------------------------------------------------------------------------------------------------
void AIBridgeData::addSearch( const Order& order, Real radius, Real gap )
{
	PlacementSearch search;
	search.order = order;
	search.radius = radius < 20.0f ? 20.0f : ( radius > 800.0f ? 800.0f : radius );
	search.gap = gap < 0.0f ? 0.0f : ( gap > 100.0f ? 100.0f : gap );
	search.ring = 0;
	search.step = 0;
	search.haveSecondBest = FALSE;
	search.secondBest.zero();
	for( Int i = 0; i <= LBC_GENERIC_FAILURE; ++i )
		search.failures[ i ] = 0;
	searches.push_back( search );
}

// ------------------------------------------------------------------------------------------------
static LegalBuildCode checkSpot( const Coord3D& pos, const Order& order, const Object *builder )
{
	// the same checks as clicking to place a building
	return TheBuildAssistant->isLocationLegalToBuild( &pos, order.thing, order.angle,
																										BuildAssistant::USE_QUICK_PATHFIND |
																										BuildAssistant::TERRAIN_RESTRICTIONS |
																										BuildAssistant::CLEAR_PATH |
																										BuildAssistant::NO_OBJECT_OVERLAP |
																										BuildAssistant::SHROUD_REVEALED |
																										BuildAssistant::IGNORE_STEALTHED |
																										BuildAssistant::FAIL_STEALTHED_WITHOUT_FEEDBACK,
																										builder, nullptr );
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::runSearches()
{
	if( searches.empty() )
		return;

	const UnsignedInt frame = TheGameLogic->getFrame();
	std::vector<ReservedSpot>::iterator spot = reserved.begin();
	while( spot != reserved.end() )
	{
		if( frame - spot->frame > RESERVED_SPOT_FRAMES )
			spot = reserved.erase( spot );
		else
			++spot;
	}

	const Real spacing = 20.0f;
	PlacementSearch& search = searches.front();
	const Order& order = search.order;
	Player *me = ThePlayerList->getLocalPlayer();
	std::string why;
	Object *builder = findOwnObject( order.ids[ 0 ], me, why );
	const Real footprint = order.thing->getTemplateGeometryInfo().getBoundingCircleRadius();
	Bool found = FALSE;
	Bool finished = builder == nullptr;
	Coord3D best;
	best.zero();

	for( Int tries = 0; tries < PLACEMENT_TRIES_PER_FRAME && found == FALSE && finished == FALSE; ++tries )
	{
		const Int steps = search.ring == 0 ? 1 : search.ring * 6;
		const double around = 6.2831853 * search.step / steps;
		Coord3D pos;
		pos.x = order.pos.x + (Real)( cos( around ) * search.ring * spacing );
		pos.y = order.pos.y + (Real)( sin( around ) * search.ring * spacing );
		pos.z = TheTerrainLogic->getGroundHeight( pos.x, pos.y );

		if( ++search.step >= steps )
		{
			search.step = 0;
			++search.ring;
			if( search.ring * spacing > search.radius )
				finished = TRUE;
		}

		// another building ordered a moment ago may not be on the map yet
		Bool taken = FALSE;
		for( UnsignedInt r = 0; r < reserved.size(); ++r )
		{
			const Real dx = reserved[ r ].pos.x - pos.x;
			const Real dy = reserved[ r ].pos.y - pos.y;
			const Real apart = reserved[ r ].radius + footprint + 10.0f;
			if( dx * dx + dy * dy < apart * apart )
				taken = TRUE;
		}
		if( taken )
			continue;

		const LegalBuildCode code = checkSpot( pos, order, builder );
		if( code != LBC_OK )
		{
			++search.failures[ code ];
			continue;
		}

		Bool roomy = TRUE;
		if( search.gap > 0.0f )
		{
			for( Int side = 0; side < 4 && roomy; ++side )
			{
				Coord3D next = pos;
				next.x += side == 0 ? search.gap : ( side == 1 ? -search.gap : 0.0f );
				next.y += side == 2 ? search.gap : ( side == 3 ? -search.gap : 0.0f );
				next.z = TheTerrainLogic->getGroundHeight( next.x, next.y );
				const LegalBuildCode nextCode = checkSpot( next, order, builder );
				if( nextCode == LBC_OBJECTS_IN_THE_WAY || nextCode == LBC_GENERIC_FAILURE )
					roomy = FALSE;
			}
		}
		if( roomy )
		{
			best = pos;
			found = TRUE;
		}
		else if( search.haveSecondBest == FALSE )
		{
			search.haveSecondBest = TRUE;
			search.secondBest = pos;
		}
	}

	// checking spots paints red marks on the ground. The game wipes them the same way after placing
	TheTerrainVisual->removeAllBibs();

	if( finished && found == FALSE && search.haveSecondBest && builder )
	{
		best = search.secondBest;
		found = TRUE;
	}

	if( found )
	{
		Order ready = order;
		ready.pos = best;
		why = whyCantMake( builder, ready.thing, me );
		searches.pop_front();
		if( why.empty() == false )
		{
			answer( ready.requestID, FALSE, why.c_str() );
			return;
		}
		ReservedSpot taken;
		taken.pos = best;
		taken.radius = footprint;
		taken.frame = frame;
		reserved.push_back( taken );
		queue.push_back( ready );
		answerAt( ready.requestID, best );
		return;
	}

	if( finished )
	{
		if( builder )
		{
			Int worst = LBC_GENERIC_FAILURE;
			for( Int code = 1; code <= LBC_GENERIC_FAILURE; ++code )
				if( search.failures[ code ] > search.failures[ worst ] )
					worst = code;
			switch( worst )
			{
				case LBC_RESTRICTED_TERRAIN:			why = "no legal spot there: the ground can't be built on"; break;
				case LBC_NOT_FLAT_ENOUGH:					why = "no legal spot there: the ground isn't flat enough"; break;
				case LBC_OBJECTS_IN_THE_WAY:			why = "no legal spot there: something is in the way"; break;
				case LBC_NO_CLEAR_PATH:						why = "no legal spot there: the builder can't reach it"; break;
				case LBC_SHROUD:									why = "no legal spot there: you need to see the area first"; break;
				case LBC_TOO_CLOSE_TO_SUPPLIES:		why = "no legal spot there: too close to the supplies"; break;
				default:													why = "no legal spot there. Try a wider area"; break;
			}
		}
		answer( order.requestID, FALSE, why.c_str() );
		searches.pop_front();
	}
}

// ------------------------------------------------------------------------------------------------
// Sending orders. This is the only place that gives them, always as normal player messages
// ------------------------------------------------------------------------------------------------
GameMessage *AIBridgeData::say( GameMessage::Type type )
{
	GameMessage *msg = TheMessageStream->appendMessage( type );
	ownMessages.push_back( msg );
	return msg;
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::emitSelection( const std::vector<ObjectID>& ids )
{
	for( UnsignedInt at = 0; at < ids.size(); at += MAX_IDS_PER_MESSAGE )
	{
		GameMessage *msg = say( GameMessage::MSG_CREATE_SELECTED_GROUP );
		msg->appendBooleanArgument( at == 0 );		// the first one starts a new group, the rest add to it
		for( UnsignedInt i = at; i < ids.size() && i < at + MAX_IDS_PER_MESSAGE; ++i )
			msg->appendObjectIDArgument( ids[ i ] );
	}
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::emitSelection( ObjectID id )
{
	std::vector<ObjectID> one;
	one.push_back( id );
	emitSelection( one );
}

// ------------------------------------------------------------------------------------------------
/** Returns how many orders this counted as */
// ------------------------------------------------------------------------------------------------
Int AIBridgeData::emit( Order& order )
{
	Player *me = ThePlayerList->getLocalPlayer();
	GameMessage *msg;
	Int i;

	if( order.kind == ORDER_SCIENCE )
	{
		if( me->isCapableOfPurchasingScience( order.science ) )
		{
			msg = say( GameMessage::MSG_PURCHASE_SCIENCE );
			msg->appendIntegerArgument( order.science );
		}
		return 1;
	}

	// things may have changed since the order was accepted
	std::vector<ObjectID> ids;
	std::string why;
	for( i = 0; i < (Int)order.ids.size(); ++i )
	{
		const Object *obj = findOwnObject( order.ids[ i ], me, why );
		if( obj && obj->isContained() == FALSE && obj->isSelectable() )
			ids.push_back( order.ids[ i ] );
	}
	if( ids.empty() )
		return 0;
	if( order.target != INVALID_ID && findTarget( order.target, me, why ) == nullptr )
		return 0;
	Object *first = TheGameLogic->findObjectByID( ids[ 0 ] );

	switch( order.kind )
	{
		case ORDER_MOVE:
		case ORDER_ATTACK_MOVE:
		case ORDER_FORCE_ATTACK_GROUND:
			emitSelection( ids );
			msg = say( order.kind == ORDER_MOVE ? GameMessage::MSG_DO_MOVETO :
								 order.kind == ORDER_ATTACK_MOVE ? GameMessage::MSG_DO_ATTACKMOVETO : GameMessage::MSG_DO_FORCE_ATTACK_GROUND );
			msg->appendLocationArgument( order.pos );
			break;

		case ORDER_GUARD:
			emitSelection( ids );
			msg = say( GameMessage::MSG_DO_GUARD_POSITION );
			msg->appendLocationArgument( order.pos );
			msg->appendIntegerArgument( GUARDMODE_NORMAL );
			break;

		case ORDER_GUARD_OBJECT:
			emitSelection( ids );
			msg = say( GameMessage::MSG_DO_GUARD_OBJECT );
			msg->appendObjectIDArgument( order.target );
			msg->appendIntegerArgument( GUARDMODE_NORMAL );
			break;

		case ORDER_ATTACK:
		case ORDER_REPAIR:
		case ORDER_RESUME:
		case ORDER_GET_REPAIRED:
		case ORDER_GET_HEALED:
		case ORDER_DOCK:
			emitSelection( ids );
			msg = say( order.kind == ORDER_ATTACK ? GameMessage::MSG_DO_ATTACK_OBJECT :
								 order.kind == ORDER_REPAIR ? GameMessage::MSG_DO_REPAIR :
								 order.kind == ORDER_RESUME ? GameMessage::MSG_RESUME_CONSTRUCTION :
								 order.kind == ORDER_GET_REPAIRED ? GameMessage::MSG_GET_REPAIRED :
								 order.kind == ORDER_GET_HEALED ? GameMessage::MSG_GET_HEALED : GameMessage::MSG_DOCK );
			msg->appendObjectIDArgument( order.target );
			break;

		case ORDER_ENTER:
			emitSelection( ids );
			msg = say( GameMessage::MSG_ENTER );
			msg->appendObjectIDArgument( INVALID_ID );		// means the current selection
			msg->appendObjectIDArgument( order.target );
			break;

		case ORDER_STOP:
			emitSelection( ids );
			say( GameMessage::MSG_DO_STOP );
			break;

		case ORDER_SCATTER:
			emitSelection( ids );
			say( GameMessage::MSG_DO_SCATTER );
			break;

		case ORDER_EVACUATE:
			emitSelection( ids );
			say( GameMessage::MSG_EVACUATE );
			break;

		case ORDER_SELL:
			emitSelection( ids );
			say( GameMessage::MSG_SELL );
			break;

		case ORDER_CANCEL_BUILD:
			for( i = 0; i < (Int)ids.size(); ++i )
			{
				emitSelection( ids[ i ] );
				say( GameMessage::MSG_DOZER_CANCEL_CONSTRUCT );
			}
			return (Int)ids.size();

		case ORDER_RALLY:
			for( i = 0; i < (Int)ids.size(); ++i )
			{
				msg = say( GameMessage::MSG_SET_RALLY_POINT );
				msg->appendObjectIDArgument( ids[ i ] );
				msg->appendLocationArgument( order.pos );
			}
			return (Int)ids.size();

		case ORDER_TRAIN:
		{
			ProductionUpdateInterface *production = first->getProductionUpdateInterface();
			if( production == nullptr || TheBuildAssistant->canMakeUnit( first, order.thing ) != CANMAKE_OK )
				return 0;
			emitSelection( ids[ 0 ] );
			for( i = 0; i < order.number; ++i )
			{
				msg = say( GameMessage::MSG_QUEUE_UNIT_CREATE );
				msg->appendIntegerArgument( order.thing->getTemplateID() );
				msg->appendIntegerArgument( production->requestUniqueUnitID() );		// what the build button does as well
			}
			break;
		}

		case ORDER_CANCEL_TRAIN:
			emitSelection( ids[ 0 ] );
			msg = say( GameMessage::MSG_CANCEL_UNIT_CREATE );
			msg->appendIntegerArgument( order.number );
			break;

		case ORDER_UPGRADE:
			emitSelection( ids[ 0 ] );
			msg = say( GameMessage::MSG_QUEUE_UPGRADE );
			msg->appendObjectIDArgument( ids[ 0 ] );
			msg->appendIntegerArgument( order.upgrade->getUpgradeNameKey() );
			break;

		case ORDER_CANCEL_UPGRADE:
			emitSelection( ids[ 0 ] );
			msg = say( GameMessage::MSG_CANCEL_UPGRADE );
			msg->appendIntegerArgument( order.upgrade->getUpgradeNameKey() );
			break;

		case ORDER_BUILD:
			if( TheBuildAssistant->canMakeUnit( first, order.thing ) != CANMAKE_OK )
				return 0;
			emitSelection( ids[ 0 ] );
			msg = say( GameMessage::MSG_DOZER_CONSTRUCT );
			msg->appendIntegerArgument( order.thing->getTemplateID() );
			msg->appendLocationArgument( order.pos );
			msg->appendRealArgument( order.angle );
			break;

		case ORDER_ABILITY:
		{
			const CommandButton *button = order.button;
			const UnsignedInt options = button->getOptions();
			const Bool atObject = order.target != INVALID_ID && BitIsSet( options, COMMAND_OPTION_NEED_OBJECT_TARGET );
			const Bool atPos = atObject == FALSE && ( order.hasPos || order.target != INVALID_ID );

			if( isPowerButton( button ) )
			{
				const Bool construct = button->getCommandType() == GUI_COMMAND_SPECIAL_POWER_CONSTRUCT ||
															 button->getCommandType() == GUI_COMMAND_SPECIAL_POWER_CONSTRUCT_FROM_SHORTCUT;
				for( i = 0; i < (Int)ids.size(); ++i )
				{
					emitSelection( ids[ i ] );
					if( atObject )
					{
						msg = say( GameMessage::MSG_DO_SPECIAL_POWER_AT_OBJECT );
						msg->appendIntegerArgument( button->getSpecialPowerTemplate()->getID() );
						msg->appendObjectIDArgument( order.target );
						msg->appendIntegerArgument( options );
						msg->appendObjectIDArgument( ids[ i ] );
					}
					else if( atPos || construct )
					{
						msg = say( GameMessage::MSG_DO_SPECIAL_POWER_AT_LOCATION );
						msg->appendIntegerArgument( button->getSpecialPowerTemplate()->getID() );
						msg->appendLocationArgument( order.pos );
						msg->appendRealArgument( construct ? 0.0f : INVALID_ANGLE );
						msg->appendObjectIDArgument( INVALID_ID );
						msg->appendIntegerArgument( options );
						msg->appendObjectIDArgument( ids[ i ] );
					}
					else
					{
						msg = say( GameMessage::MSG_DO_SPECIAL_POWER );
						msg->appendIntegerArgument( button->getSpecialPowerTemplate()->getID() );
						msg->appendIntegerArgument( options );
						msg->appendObjectIDArgument( ids[ i ] );
					}
				}
				return (Int)ids.size();
			}

			emitSelection( ids );
			switch( button->getCommandType() )
			{
				case GUI_COMMAND_FIRE_WEAPON:
					if( atObject && BitIsSet( options, ATTACK_OBJECTS_POSITION ) == FALSE )
					{
						msg = say( GameMessage::MSG_DO_WEAPON_AT_OBJECT );
						msg->appendIntegerArgument( button->getWeaponSlot() );
						msg->appendObjectIDArgument( order.target );
						msg->appendIntegerArgument( button->getMaxShotsToFire() );
					}
					else if( atObject || atPos )
					{
						msg = say( GameMessage::MSG_DO_WEAPON_AT_LOCATION );
						msg->appendIntegerArgument( button->getWeaponSlot() );
						msg->appendLocationArgument( order.pos );
						msg->appendIntegerArgument( button->getMaxShotsToFire() );
						msg->appendObjectIDArgument( order.target );
					}
					else
					{
						msg = say( GameMessage::MSG_DO_WEAPON );
						msg->appendIntegerArgument( button->getWeaponSlot() );
						msg->appendIntegerArgument( button->getMaxShotsToFire() );
					}
					break;
				case GUI_COMMAND_SWITCH_WEAPON:
					msg = say( GameMessage::MSG_SWITCH_WEAPONS );
					msg->appendIntegerArgument( button->getWeaponSlot() );
					break;
				case GUI_COMMAND_HACK_INTERNET:
					say( GameMessage::MSG_INTERNET_HACK );
					break;
				case GUI_COMMAND_TOGGLE_OVERCHARGE:
					say( GameMessage::MSG_TOGGLE_OVERCHARGE );
					break;
				case GUI_COMMAND_COMBATDROP:
					if( atObject )
					{
						msg = say( GameMessage::MSG_COMBATDROP_AT_OBJECT );
						msg->appendObjectIDArgument( order.target );
					}
					else
					{
						msg = say( GameMessage::MSG_COMBATDROP_AT_LOCATION );
						msg->appendLocationArgument( order.pos );
					}
					break;
				case GUICOMMANDMODE_HIJACK_VEHICLE:
				case GUICOMMANDMODE_CONVERT_TO_CARBOMB:
				case GUICOMMANDMODE_SABOTAGE_BUILDING:
					msg = say( GameMessage::MSG_ENTER );
					msg->appendObjectIDArgument( INVALID_ID );
					msg->appendObjectIDArgument( order.target );
					break;
				case GUI_COMMAND_EVACUATE:
					say( GameMessage::MSG_EVACUATE );
					break;
				case GUI_COMMAND_EXECUTE_RAILED_TRANSPORT:
					say( GameMessage::MSG_EXECUTE_RAILED_TRANSPORT );
					break;
				default:
					break;
			}
			break;
		}

		default:
			break;
	}
	return 1;
}

// ------------------------------------------------------------------------------------------------
/** Hand over a few orders each logic frame, so a big batch never floods the network */
// ------------------------------------------------------------------------------------------------
void AIBridgeData::runOrders()
{
	const UnsignedInt frame = TheGameLogic->getFrame();
	if( frame != lastOrderFrame )
	{
		lastOrderFrame = frame;
		ordersThisFrame = 0;
	}
	while( queue.empty() == false && ordersThisFrame < ORDERS_PER_LOGIC_FRAME )
	{
		Order order = queue.front();
		queue.pop_front();
		ordersThisFrame += emit( order );
	}
}

// ------------------------------------------------------------------------------------------------
// Camera and panel
// ------------------------------------------------------------------------------------------------
void AIBridgeData::updateCamera()
{
	if( cameraMoving == FALSE || TheTacticalView == nullptr )
		return;
	if( control != CONTROL_CLAUDE || TheTacticalView->isUserControlLocked() )
	{
		cameraMoving = FALSE;
		return;
	}

	const UnsignedInt now = timeGetTime();
	Real seconds = ( now - lastCameraTime ) / 1000.0f;
	lastCameraTime = now;
	if( seconds > 0.1f )
		seconds = 0.1f;

	Coord3D pos = TheTacticalView->getPosition();
	const Real dx = cameraTarget.x - pos.x;
	const Real dy = cameraTarget.y - pos.y;
	const Real distance = (Real)sqrt( dx * dx + dy * dy );
	if( distance < 4.0f )
	{
		cameraMoving = FALSE;
		return;
	}
	// fast at first, easing in at the end
	Real move = distance * (Real)( 1.0 - exp( -2.5 * seconds ) );
	const Real fastest = 2500.0f * seconds;
	if( move > fastest )
		move = fastest;
	pos.x += dx / distance * move;
	pos.y += dy / distance * move;
	pos.z = 0.0f;
	TheTacticalView->userLookAt( &pos );
}

// ------------------------------------------------------------------------------------------------
void AIBridgeData::draw( Int top )
{
	if( client == INVALID_SOCKET || inMatch == FALSE || matchOver || control == CONTROL_IDLE || panelHidden )
		return;
	if( TheDisplay == nullptr || TheDisplayStringManager == nullptr || TheWindowManager == nullptr || TheGlobalLanguageData == nullptr )
		return;

	const Int screenWidth = (Int)TheDisplay->getWidth();
	const Int screenHeight = (Int)TheDisplay->getHeight();
	Int width = screenHeight / 2;		// measured from the height, so ultra-wide screens don't get a huge panel
	if( width < 340 )
		width = 340;
	if( width > screenWidth / 2 )
		width = screenWidth / 2;
	const Int margin = 8;

	if( titleString == nullptr )
	{
		titleString = TheDisplayStringManager->newDisplayString();
		planString = TheDisplayStringManager->newDisplayString();
		hintString = TheDisplayStringManager->newDisplayString();
		fontForHeight = 0;
	}
	if( titleString == nullptr || planString == nullptr || hintString == nullptr )
		return;
	if( fontForHeight != (UnsignedInt)screenHeight )
	{
		fontForHeight = screenHeight;
		GameFont *bold = TheWindowManager->winFindFont( AsciiString( "Arial" ), TheGlobalLanguageData->adjustFontSize( 11 ), TRUE );
		GameFont *plain = TheWindowManager->winFindFont( AsciiString( "Arial" ), TheGlobalLanguageData->adjustFontSize( 11 ), FALSE );
		titleString->setFont( bold );
		planString->setFont( plain );
		hintString->setFont( plain );
		planChanged = TRUE;
	}

	UnicodeString text;
	if( control == CONTROL_USER )
	{
		text.format( L"CLAUDE  (standing by, F11 to hand back)" );
	}
	else if( thinking )
	{
		text.format( L"CLAUDE  (thinking...)" );
	}
	else
	{
		text.format( L"CLAUDE" );
	}
	titleString->setText( text );

	Int titleWidth, titleHeight;
	titleString->getSize( &titleWidth, &titleHeight );

	if( planChanged )
	{
		planChanged = FALSE;
		planString->setWordWrap( width - 2 * margin );
		std::string plan = planText.empty() ? std::string() : "Plan: " + planText;
		// three short lines at most
		for( ;; )
		{
			text.translate( AsciiString( plan.c_str() ) );
			planString->setText( text );
			Int planWidth, planHeight;
			planString->getSize( &planWidth, &planHeight );
			if( planHeight <= titleHeight * 7 / 2 || plan.size() < 24 )
				break;
			// drop the last word
			const std::string::size_type space = plan.find_last_of( ' ', plan.size() - 5 );
			plan.erase( space == std::string::npos || space < 12 ? plan.size() - 8 : space );
			plan += "...";
		}
	}

	Int planWidth = 0, planHeight = 0;
	const Bool showPlan = control == CONTROL_CLAUDE && planText.empty() == false;
	if( showPlan )
		planString->getSize( &planWidth, &planHeight );

	Int hintWidth = 0, hintHeight = 0;
	const Bool showHint = control == CONTROL_CLAUDE && hintUntil != 0 && (Int)( hintUntil - timeGetTime() ) > 0;
	if( showHint )
	{
		text.format( L"Claude has control. Press F11 to take over" );
		hintString->setText( text );
		hintString->getSize( &hintWidth, &hintHeight );
	}

	Int panelWidth = titleWidth;
	if( planWidth > panelWidth )
		panelWidth = planWidth;
	if( hintWidth > panelWidth )
		panelWidth = hintWidth;
	panelWidth += 2 * margin;

	const Int x = margin;
	Int y = titleHeight * 2;		// leaves room for the frame rate and clock text
	if( y < top + margin / 2 )
		y = top + margin / 2;			// and for the game's own messages
	const Color shadow = GameMakeColor( 0, 0, 0, 255 );
	TheDisplay->drawFillRect( x, y, panelWidth, titleHeight + planHeight + hintHeight + 2 * margin, GameMakeColor( 0, 0, 0, 130 ) );
	y += margin;
	titleString->draw( x + margin, y, GameMakeColor( 255, 200, 80, 255 ), shadow );
	y += titleHeight;
	if( showPlan )
	{
		planString->draw( x + margin, y, GameMakeColor( 235, 235, 235, 255 ), shadow );
		y += planHeight;
	}
	if( showHint )
		hintString->draw( x + margin, y, GameMakeColor( 255, 140, 120, 255 ), shadow );
}

// ------------------------------------------------------------------------------------------------
// The class everyone else uses
// ------------------------------------------------------------------------------------------------
AIBridge::AIBridge()
{
	m_data = NEW AIBridgeData;
}

// ------------------------------------------------------------------------------------------------
AIBridge::~AIBridge()
{
	m_data->closeClient();
	if( m_data->listener != INVALID_SOCKET )
		closesocket( m_data->listener );
	if( m_data->winsockStarted )
		WSACleanup();
	if( TheDisplayStringManager )
	{
		if( m_data->titleString )
			TheDisplayStringManager->freeDisplayString( m_data->titleString );
		if( m_data->planString )
			TheDisplayStringManager->freeDisplayString( m_data->planString );
		if( m_data->hintString )
			TheDisplayStringManager->freeDisplayString( m_data->hintString );
	}
	delete m_data;
	m_data = nullptr;
}

// ------------------------------------------------------------------------------------------------
void AIBridge::init()
{
	WSADATA wsa;
	if( WSAStartup( MAKEWORD( 1, 1 ), &wsa ) != 0 )
		return;
	m_data->winsockStarted = TRUE;

	SOCKET s = socket( AF_INET, SOCK_STREAM, 0 );
	if( s == INVALID_SOCKET )
		return;

	sockaddr_in address;
	memset( &address, 0, sizeof( address ) );
	address.sin_family = AF_INET;
	address.sin_port = htons( BRIDGE_PORT );
	address.sin_addr.s_addr = htonl( INADDR_LOOPBACK );		// this PC only, never the network
	unsigned long nonBlocking = 1;
	if( bind( s, (sockaddr *)&address, sizeof( address ) ) != 0 || listen( s, 1 ) != 0 || ioctlsocket( s, FIONBIO, &nonBlocking ) != 0 )
	{
		closesocket( s );		// another copy of the game has it. This one just runs as normal
		return;
	}
	m_data->listener = s;
}

// ------------------------------------------------------------------------------------------------
void AIBridge::onGameReset()
{
	if( m_data->inMatch )
	{
		if( m_data->matchOver == FALSE )
			m_data->sendEvent( "match_end", "left" );
		m_data->inMatch = FALSE;
	}
	m_data->clearMatchData();
}

// ------------------------------------------------------------------------------------------------
void AIBridge::update()
{
	AIBridgeData& data = *m_data;

	data.ownMessages.clear();		// last frame's messages have been passed on by now
	data.pollConnection();
	data.trackMatch();

	const UnsignedInt now = timeGetTime();
	if( data.inMatch && data.matchOver == FALSE && ( data.lastSeenTime == 0 || now - data.lastSeenTime >= STATE_INTERVAL_MS ) )
	{
		// kept up even with nobody connected, so joining in the middle of a match works too
		data.lastSeenTime = now | 1;
		data.updateSeen( ThePlayerList->getLocalPlayer() );
	}
	if( data.client == INVALID_SOCKET || data.greeted == FALSE )
		return;

	if( data.inMatch && data.matchOver == FALSE )
	{
		Player *me = ThePlayerList->getLocalPlayer();
		if( data.control == CONTROL_CLAUDE )
		{
			data.runSearches();
			data.runOrders();
			data.updateCamera();
		}
		if( data.output.size() < SOFT_OUTPUT_BYTES )
		{
			if( data.lastStateTime == 0 || now - data.lastStateTime >= STATE_INTERVAL_MS )
			{
				data.lastStateTime = now | 1;
				data.sendState( me );
			}
			else if( data.lastOptionsTime == 0 || now - data.lastOptionsTime >= OPTIONS_INTERVAL_MS )
			{
				data.lastOptionsTime = now | 1;
				data.sendOptions( me );
			}
		}
	}
	else if( data.lastIdleTime == 0 || now - data.lastIdleTime >= IDLE_INTERVAL_MS )
	{
		data.lastIdleTime = now | 1;
		data.sendLine( data.inMatch ? "{\"t\":\"idle\",\"why\":\"the match is over\"}" : "{\"t\":\"idle\",\"why\":\"no skirmish or LAN match is running\"}" );
	}
	data.flushOutput();
}

// ------------------------------------------------------------------------------------------------
void AIBridge::drawPanel( Int top )
{
	m_data->draw( top );
}

// ------------------------------------------------------------------------------------------------
void AIBridge::onEvaMessage( const char *name )
{
	if( m_data->inMatch && m_data->matchOver == FALSE )
		m_data->sendEvent( "eva", name );
}

// ------------------------------------------------------------------------------------------------
void AIBridge::onSuperweaponTimer( Int playerIndex, const AsciiString& powerName, Int secondsLeft, Bool ready )
{
	if( m_data->client == INVALID_SOCKET || m_data->inMatch == FALSE )
		return;

	const UnsignedInt now = timeGetTime();
	std::vector<TimerOnScreen>& timers = m_data->timers;
	for( UnsignedInt i = 0; i < timers.size(); ++i )
	{
		// two of the same kind are told apart by their countdown
		if( timers[ i ].player == playerIndex && timers[ i ].name == powerName.str() && abs( timers[ i ].seconds - secondsLeft ) <= 2 )
		{
			timers[ i ].seconds = secondsLeft;
			timers[ i ].ready = ready;
			timers[ i ].when = now;
			return;
		}
	}
	if( timers.size() >= 32 )
		return;
	TimerOnScreen timer;
	timer.player = playerIndex;
	timer.name = powerName.str();
	timer.seconds = secondsLeft;
	timer.ready = ready;
	timer.when = now;
	timers.push_back( timer );
}

// ------------------------------------------------------------------------------------------------
Bool AIBridge::onKey( Int key, Int state, Bool isDown )
{
	if( key != KEY_F11 || m_data->client == INVALID_SOCKET || m_data->inMatch == FALSE || m_data->matchOver )
		return FALSE;
	if( m_data->control == CONTROL_IDLE )
		return FALSE;

	if( isDown && BitIsSet( state, KEY_STATE_AUTOREPEAT ) == FALSE )
	{
		if( BitIsSet( state, KEY_STATE_CONTROL ) )
			m_data->panelHidden = !m_data->panelHidden;
		else if( BitIsSet( state, KEY_STATE_SHIFT ) == FALSE && BitIsSet( state, KEY_STATE_ALT ) == FALSE )
			m_data->setControl( m_data->control == CONTROL_CLAUDE ? CONTROL_USER : CONTROL_CLAUDE );
	}
	return TRUE;
}

// ------------------------------------------------------------------------------------------------
Bool AIBridge::shouldDropMessage( const GameMessage *msg )
{
	if( m_data->control != CONTROL_CLAUDE )
		return FALSE;

	const GameMessage::Type type = msg->getType();
	if( type <= GameMessage::MSG_BEGIN_NETWORK_MESSAGES || type >= GameMessage::MSG_END_NETWORK_MESSAGES )
		return FALSE;

	UnsignedInt i;
	for( i = 0; i < m_data->ownMessages.size(); ++i )
		if( m_data->ownMessages[ i ] == msg )
			return FALSE;

	// the user may still look around, select things, leave the match and so on
	if( type >= GameMessage::MSG_CREATE_SELECTED_GROUP && type <= GameMessage::MSG_ADD_TEAM9 )
		return FALSE;
	switch( type )
	{
		case GameMessage::MSG_LOGIC_CRC:
		case GameMessage::MSG_SET_REPLAY_CAMERA:
		case GameMessage::MSG_SELF_DESTRUCT:
		case GameMessage::MSG_CLEAR_INGAME_POPUP_MESSAGE:
		case GameMessage::MSG_PLACE_BEACON:
		case GameMessage::MSG_REMOVE_BEACON:
		case GameMessage::MSG_SET_BEACON_TEXT:
		case GameMessage::MSG_ENABLE_RETALIATION_MODE:
			return FALSE;
		default:
			break;
	}

	m_data->hintUntil = ( timeGetTime() + 3000 ) | 1;
	return TRUE;
}

// ------------------------------------------------------------------------------------------------
GameMessageDisposition AIBridgeKeyTranslator::translateGameMessage( const GameMessage *msg )
{
	const GameMessage::Type type = msg->getType();
	if( TheAIBridge && ( type == GameMessage::MSG_RAW_KEY_DOWN || type == GameMessage::MSG_RAW_KEY_UP ) )
	{
		if( TheAIBridge->onKey( msg->getArgument( 0 )->integer, msg->getArgument( 1 )->integer, type == GameMessage::MSG_RAW_KEY_DOWN ) )
			return DESTROY_MESSAGE;
	}
	return KEEP_MESSAGE;
}

// ------------------------------------------------------------------------------------------------
GameMessageDisposition AIBridgeOrderFilter::translateGameMessage( const GameMessage *msg )
{
	if( TheAIBridge && TheAIBridge->shouldDropMessage( msg ) )
		return DESTROY_MESSAGE;
	return KEEP_MESSAGE;
}
