/*
vr_input.c - OpenXR controller actions for Half-Life: Convergence
Copyright (C) 2026 Half-Life: Convergence contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "common.h"
#include "client.h"

#if XASH_OPENXR

#include "vr_local.h"
#include "const.h" // IN_ buttons

static PFN_xrStringToPath                      pxrStringToPath;
static PFN_xrPathToString                      pxrPathToString;
static PFN_xrCreateActionSet                   pxrCreateActionSet;
static PFN_xrDestroyActionSet                  pxrDestroyActionSet;
static PFN_xrCreateAction                      pxrCreateAction;
static PFN_xrSuggestInteractionProfileBindings pxrSuggestInteractionProfileBindings;
static PFN_xrAttachSessionActionSets           pxrAttachSessionActionSets;
static PFN_xrSyncActions                       pxrSyncActions;
static PFN_xrGetActionStateBoolean             pxrGetActionStateBoolean;
static PFN_xrGetActionStateFloat               pxrGetActionStateFloat;
static PFN_xrGetActionStateVector2f            pxrGetActionStateVector2f;
static PFN_xrGetCurrentInteractionProfile      pxrGetCurrentInteractionProfile;
static PFN_xrCreateActionSpace                 pxrCreateActionSpace;
static PFN_xrLocateSpace                       pxrLocateSpace;
static PFN_xrDestroySpace                      pxrDestroySpace;
static PFN_xrApplyHapticFeedback               pxrApplyHapticFeedback;
static PFN_xrStopHapticFeedback                pxrStopHapticFeedback;

static CVAR_DEFINE_AUTO( vr_turnmode, "0", FCVAR_ARCHIVE, "right stick turning: 0 = snap (comfortable), 1 = smooth" );
static CVAR_DEFINE_AUTO( vr_snapturn, "45", FCVAR_ARCHIVE, "degrees per snap turn" );
static CVAR_DEFINE_AUTO( vr_turnspeed, "120", FCVAR_ARCHIVE, "smooth turning speed, degrees per second" );
static CVAR_DEFINE_AUTO( vr_movespeed, "4", FCVAR_ARCHIVE, "stick movement speed at full tilt in metres per second (the original game runs at ~8); 0 = the original full speed" );
static CVAR_DEFINE_AUTO( vr_runspeed, "6.5", FCVAR_ARCHIVE, "running speed in metres per second, toggled with the left stick click until the player stops (capped at sv_maxspeed, ~8 m/s); only with vr_movespeed above 0" );
static CVAR_DEFINE_AUTO( vr_autocrouch, "1", FCVAR_ARCHIVE, "jumping ducks the player until landing, like a crouch jump, so ledges and vents need only the jump button" );
static CVAR_DEFINE_AUTO( vr_crouchtoggle, "1", FCVAR_ARCHIVE, "the crouch button: 1 = press to toggle ducking, 0 = hold to duck" );
static CVAR_DEFINE_AUTO( vr_instantduck, "1", FCVAR_ARCHIVE, "ducking on the ground: 1 = at once, 0 = the original 0.4 s" );
static CVAR_DEFINE_AUTO( vr_movedir, "0", FCVAR_ARCHIVE, "the move stick goes where: 0 = the head looks, 1 = the left hand points" );
static CVAR_DEFINE_AUTO( vr_debug_sticks, "0 0 0 0", 0, "developer: pretend the sticks are at \"left_x left_y right_x right_y\", to test without controllers" );
static CVAR_DEFINE_AUTO( vr_debug_fingers, "0 0 0 0", 0, "developer: pretend the triggers and grips are at \"left_trigger left_grip right_trigger right_grip\" (0 to 1), to test the hand poses without controllers" );
static CVAR_DEFINE_AUTO( vr_debug_hands, "0", 0, "developer: \"1 [yaw pitch]\" fakes both hands held in front of the head (45 cm forward, 20 cm down), the right one turned by yaw/pitch degrees, to test without controllers" );

// Hand aim for the game DLLs. Singleplayer runs client and server in this
// process, and both DLLs can read engine cvars, so these carry the gun's
// start point without a protocol or interface change. Written by the engine
// every command, do not set by hand.
static CVAR_DEFINE_AUTO( vr_aim_active, "0", 0, "VR: 1 while shots start at the tracked hand (set by the engine)" );
static CVAR_DEFINE_AUTO( vr_aim_x, "0", 0, "VR: gun start point relative to the player origin (set by the engine)" );
static CVAR_DEFINE_AUTO( vr_aim_y, "0", 0, "VR: gun start point relative to the player origin (set by the engine)" );
static CVAR_DEFINE_AUTO( vr_aim_z, "0", 0, "VR: gun start point relative to the player origin (set by the engine)" );

typedef enum
{
	VR_ACT_MOVE = 0, // vector2f
	VR_ACT_TURN, // vector2f: x turns, flicking y down crouches and up stands
	VR_ACT_FIRE,
	VR_ACT_ALTFIRE,
	VR_ACT_JUMP,
	VR_ACT_CROUCH,
	VR_ACT_USE,
	VR_ACT_RELOAD,
	VR_ACT_MENU,
	VR_ACT_NEXTWEAPON,
	VR_ACT_BACK, // steps back a page in the menu; shares its button with a game action
	VR_ACT_RUN, // toggles running until the player stops
	VR_ACT_FINGER_TRIGGER, // float, per hand: how far the trigger is pulled, for the hand model
	VR_ACT_FINGER_SQUEEZE, // float, per hand: how hard the grip is squeezed, for the hand model
	VR_ACT_GRIP_POSE, // pose, per hand: where the hand holds things
	VR_ACT_AIM_POSE, // pose, per hand: the pointing ray
	VR_ACT_HAPTIC, // vibration output, per hand
	VR_ACT_COUNT
} vr_action_t;

typedef struct
{
	const char *name; // lowercase, OpenXR rules
	const char *title; // shown in SteamVR's binding UI
	XrActionType type;
	int button; // IN_ bit for boolean actions that are plain buttons
} vr_action_def_t;

static const vr_action_def_t vr_action_defs[VR_ACT_COUNT] =
{
	{ "move", "Move", XR_ACTION_TYPE_VECTOR2F_INPUT, 0 },
	{ "turn", "Turn / crouch (down) / stand (up)", XR_ACTION_TYPE_VECTOR2F_INPUT, 0 },
	{ "fire", "Fire", XR_ACTION_TYPE_BOOLEAN_INPUT, IN_ATTACK },
	{ "altfire", "Alt fire", XR_ACTION_TYPE_BOOLEAN_INPUT, IN_ATTACK2 },
	{ "jump", "Jump", XR_ACTION_TYPE_BOOLEAN_INPUT, IN_JUMP },
	{ "crouch", "Crouch", XR_ACTION_TYPE_BOOLEAN_INPUT, IN_DUCK },
	{ "use", "Use", XR_ACTION_TYPE_BOOLEAN_INPUT, IN_USE },
	{ "reload", "Reload", XR_ACTION_TYPE_BOOLEAN_INPUT, IN_RELOAD },
	{ "menu", "Menu", XR_ACTION_TYPE_BOOLEAN_INPUT, 0 },
	{ "next_weapon", "Next weapon", XR_ACTION_TYPE_BOOLEAN_INPUT, 0 },
	{ "menu_back", "Menu: back", XR_ACTION_TYPE_BOOLEAN_INPUT, 0 },
	{ "run", "Run (toggle, until stopping)", XR_ACTION_TYPE_BOOLEAN_INPUT, 0 },
	{ "finger_trigger", "Index finger (hand pose)", XR_ACTION_TYPE_FLOAT_INPUT, 0 },
	{ "finger_squeeze", "Hand closing (hand pose)", XR_ACTION_TYPE_FLOAT_INPUT, 0 },
	{ "hand_grip", "Hand grip pose", XR_ACTION_TYPE_POSE_INPUT, 0 },
	{ "hand_aim", "Hand aim pose", XR_ACTION_TYPE_POSE_INPUT, 0 },
	{ "haptic", "Vibration", XR_ACTION_TYPE_VIBRATION_OUTPUT, 0 },
};

// the pose and finger actions are per hand
#define VR_ACTION_PER_HAND( i ) ( vr_action_defs[i].type == XR_ACTION_TYPE_POSE_INPUT || vr_action_defs[i].type == XR_ACTION_TYPE_FLOAT_INPUT \
	|| vr_action_defs[i].type == XR_ACTION_TYPE_VIBRATION_OUTPUT || ( i ) == VR_ACT_NEXTWEAPON ) // per hand: the wheel opens on the button's hand

typedef struct
{
	vr_action_t action;
	const char *path;
} vr_binding_t;

// Suggested bindings. SteamVR adapts them to any controller it knows,
// including ones without a profile here (the Steam Frame's), and players
// can rebind everything in SteamVR's own controller binding screen.
#define VR_HAND_POSES \
	{ VR_ACT_GRIP_POSE, "/user/hand/left/input/grip/pose" }, \
	{ VR_ACT_GRIP_POSE, "/user/hand/right/input/grip/pose" }, \
	{ VR_ACT_AIM_POSE, "/user/hand/left/input/aim/pose" }, \
	{ VR_ACT_AIM_POSE, "/user/hand/right/input/aim/pose" }, \
	{ VR_ACT_HAPTIC, "/user/hand/left/output/haptic" }, \
	{ VR_ACT_HAPTIC, "/user/hand/right/output/haptic" }

// both trigger and squeeze report a value on the Index and Touch profiles
#define VR_HAND_FINGERS 	{ VR_ACT_FINGER_TRIGGER, "/user/hand/left/input/trigger/value" }, 	{ VR_ACT_FINGER_TRIGGER, "/user/hand/right/input/trigger/value" }, 	{ VR_ACT_FINGER_SQUEEZE, "/user/hand/left/input/squeeze/value" }, 	{ VR_ACT_FINGER_SQUEEZE, "/user/hand/right/input/squeeze/value" }

static const vr_binding_t vr_bindings_index[] =
{
	VR_HAND_POSES,
	VR_HAND_FINGERS,
	{ VR_ACT_MOVE, "/user/hand/left/input/thumbstick" },
	{ VR_ACT_TURN, "/user/hand/right/input/thumbstick" },
	{ VR_ACT_FIRE, "/user/hand/right/input/trigger/click" },
	{ VR_ACT_ALTFIRE, "/user/hand/right/input/trackpad/force" }, // pressing the trackpad, the runtime turns the force into a click
	{ VR_ACT_JUMP, "/user/hand/right/input/a/click" },
	{ VR_ACT_RELOAD, "/user/hand/right/input/b/click" },
	{ VR_ACT_USE, "/user/hand/left/input/a/click" },
	{ VR_ACT_NEXTWEAPON, "/user/hand/left/input/b/click" }, // crouch is on the right stick
	{ VR_ACT_BACK, "/user/hand/right/input/b/click" },
	{ VR_ACT_BACK, "/user/hand/left/input/b/click" },
	{ VR_ACT_RUN, "/user/hand/left/input/thumbstick/click" },
	{ VR_ACT_MENU, "/user/hand/right/input/thumbstick/click" }, // the turn stick's click is free
};

static const vr_binding_t vr_bindings_touch[] =
{
	VR_HAND_POSES,
	VR_HAND_FINGERS,
	{ VR_ACT_MOVE, "/user/hand/left/input/thumbstick" },
	{ VR_ACT_TURN, "/user/hand/right/input/thumbstick" },
	{ VR_ACT_FIRE, "/user/hand/right/input/trigger/value" },
	{ VR_ACT_ALTFIRE, "/user/hand/right/input/thumbstick/click" },
	{ VR_ACT_JUMP, "/user/hand/right/input/a/click" },
	{ VR_ACT_RELOAD, "/user/hand/right/input/b/click" },
	{ VR_ACT_USE, "/user/hand/left/input/x/click" },
	{ VR_ACT_NEXTWEAPON, "/user/hand/left/input/y/click" }, // crouch is on the right stick
	{ VR_ACT_BACK, "/user/hand/right/input/b/click" },
	{ VR_ACT_BACK, "/user/hand/left/input/y/click" },
	{ VR_ACT_RUN, "/user/hand/left/input/thumbstick/click" },
	{ VR_ACT_MENU, "/user/hand/left/input/menu/click" }, // the right controller's only button left is the system one, which the runtime keeps
};

// The Steam Frame's controllers (XR_VALVE_frame_controller_interaction):
// the right one has A/B/X/Y, a menu button and a bumper, the left one a
// d-pad and a view button. Both menu and view pause.
static const vr_binding_t vr_bindings_frame[] =
{
	VR_HAND_POSES,
	VR_HAND_FINGERS,
	{ VR_ACT_MOVE, "/user/hand/left/input/thumbstick" },
	{ VR_ACT_TURN, "/user/hand/right/input/thumbstick" },
	{ VR_ACT_FIRE, "/user/hand/right/input/trigger/value" },
	{ VR_ACT_ALTFIRE, "/user/hand/right/input/bumper/click" },
	{ VR_ACT_JUMP, "/user/hand/right/input/a/click" },
	{ VR_ACT_USE, "/user/hand/right/input/b/click" },
	{ VR_ACT_BACK, "/user/hand/right/input/b/click" },
	{ VR_ACT_RELOAD, "/user/hand/right/input/x/click" }, // drops the magazine with vr_manualreload 1
	{ VR_ACT_NEXTWEAPON, "/user/hand/right/input/y/click" },
	{ VR_ACT_NEXTWEAPON, "/user/hand/right/input/thumbstick/click" },
	{ VR_ACT_RUN, "/user/hand/left/input/thumbstick/click" },
	{ VR_ACT_MENU, "/user/hand/right/input/menu/click" },
	{ VR_ACT_MENU, "/user/hand/left/input/view/click" },
};

static const vr_binding_t vr_bindings_simple[] =
{
	VR_HAND_POSES,
	{ VR_ACT_FIRE, "/user/hand/right/input/select/click" },
	{ VR_ACT_USE, "/user/hand/left/input/select/click" },
	{ VR_ACT_MENU, "/user/hand/left/input/menu/click" },
	{ VR_ACT_MENU, "/user/hand/right/input/menu/click" },
};

static const struct
{
	const char *profile;
	const vr_binding_t *bindings;
	size_t count;
} vr_profiles[] =
{
	{ "/interaction_profiles/valve/frame_controller", vr_bindings_frame, ARRAYSIZE( vr_bindings_frame ) }, // only with its extension, see VR_SuggestBindings
	{ "/interaction_profiles/valve/index_controller", vr_bindings_index, ARRAYSIZE( vr_bindings_index ) },
	{ "/interaction_profiles/oculus/touch_controller", vr_bindings_touch, ARRAYSIZE( vr_bindings_touch ) },
	{ "/interaction_profiles/khr/simple_controller", vr_bindings_simple, ARRAYSIZE( vr_bindings_simple ) },
};

static struct
{
	qboolean     initialized;
	XrActionSet  set;
	XrAction     actions[VR_ACT_COUNT];
	XrPath       hand_paths[2]; // left, right
	XrSpace      hand_spaces[2][2]; // [grip, aim][left, right]

	// this frame's state, read by VR_PreCreateMove
	int          buttons; // IN_ bits held
	qboolean     menu;
	qboolean     nextweapon;
	int          nextweapon_hand; // the hand whose next weapon button it is
	qboolean     back; // the menu's back button
	qboolean     run_button; // the run button is held
	XrVector2f   move;
	XrVector2f   turn;
	float        fingers[2][2]; // [left, right][trigger, squeeze], 0 to 1

	// edge tracking
	qboolean     menu_was_down;
	qboolean     back_was_down; // the menu back button (B, and the left B/Y on Index and Touch)
	qboolean     back_hold; // back closed the menu: the game actions on its button wait until it's let go
	qboolean     nextweapon_was_down;
	qboolean     run_was_down;
	qboolean     running; // toggled by the run button, until the move stick rests
	double       run_still; // since when the move stick has been at rest while running, 0 = it isn't
	qboolean     flashlight_pending; // switched at the temple, VR_CreateMove sends impulse 100
	qboolean     headlamp_pull; // the left trigger was pulled at the head flashlight's switch and is still held
	qboolean     snap_armed; // the turn stick went back to center since the last snap
	qboolean     flick_armed; // same for the crouch/stand flicks
	int          crouch_flick; // the turn stick was flicked: 1 = down (crouch), -1 = up (stand), 0 = none yet
	qboolean     crouch_was_down;
	qboolean     reload_was_down; // the reload button, for the magazine eject
	qboolean     crouch_latched; // vr_crouchtoggle: ducked by the button
	qboolean     crouch_asked; // the last command ducked for a button (latched, held or keyboard), not only for a real crouch
	qboolean     crouch_debug_press; // vr_debug_crouchpress
	qboolean     reload_debug_press; // vr_debug_reloadpress
	qboolean     run_debug_press; // vr_debug_runpress
	double       weapon_debug_until; // vr_debug_weaponpress: the next weapon button is held until then
	double       nextweapon_down; // when the next weapon button went down
	qboolean     nextweapon_held; // ... and it was held long enough to open the wheel or holster
	qboolean     holster_pending; // VR_CreateMove sends VR_IMPULSE_HOLSTER
	qboolean     jump_ducking; // vr_autocrouch: a jump is under way
	qboolean     jump_left_ground; // ... and the player has left the ground
	double       jump_time;
	float        aim_yaw_offset; // last command: the hand's aim yaw minus the body yaw, see VR_SetAngles
	int          profile; // the controllers' interaction profile, 1 + its vr_profiles index, 0 = not known yet (VR_InputName)
} vri;

static void VR_DebugReloadPress_f( void )
{
	vri.reload_debug_press = true;
}

static void VR_DebugRunPress_f( void )
{
	vri.run_debug_press = true;
}

static void VR_DebugWeaponPress_f( void )
{
	// tap by default; longer than VR_HOLSTER_HOLD holsters
	vri.weapon_debug_until = host.realtime + ( Cmd_Argc( ) > 1 ? Q_atof( Cmd_Argv( 1 )) : 0.1 );
}

static void VR_DebugCrouchPress_f( void )
{
	vri.crouch_debug_press = true;
}

static qboolean VR_LoadInputProcs( void )
{
	return VR_LOAD_PROC( xrStringToPath )
		&& VR_LOAD_PROC( xrPathToString )
		&& VR_LOAD_PROC( xrCreateActionSet )
		&& VR_LOAD_PROC( xrDestroyActionSet )
		&& VR_LOAD_PROC( xrCreateAction )
		&& VR_LOAD_PROC( xrSuggestInteractionProfileBindings )
		&& VR_LOAD_PROC( xrAttachSessionActionSets )
		&& VR_LOAD_PROC( xrSyncActions )
		&& VR_LOAD_PROC( xrGetActionStateBoolean )
		&& VR_LOAD_PROC( xrGetActionStateFloat )
		&& VR_LOAD_PROC( xrGetActionStateVector2f )
		&& VR_LOAD_PROC( xrGetCurrentInteractionProfile )
		&& VR_LOAD_PROC( xrCreateActionSpace )
		&& VR_LOAD_PROC( xrLocateSpace )
		&& VR_LOAD_PROC( xrDestroySpace )
		&& VR_LOAD_PROC( xrApplyHapticFeedback )
		&& VR_LOAD_PROC( xrStopHapticFeedback );
}

static XrPath VR_Path( const char *str )
{
	XrPath path = XR_NULL_PATH;
	pxrStringToPath( VR_GetInstance( ), str, &path );
	return path;
}

static void VR_SuggestBindings( void )
{
	size_t p, b;

	for( p = 0; p < ARRAYSIZE( vr_profiles ); p++ )
	{
		XrActionSuggestedBinding suggested[32];
		XrInteractionProfileSuggestedBinding info = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
		XrResult result;

		if( vr_profiles[p].count > ARRAYSIZE( suggested ))
			continue;

		// the runtime refuses a profile from an extension that isn't enabled
		if( vr_profiles[p].bindings == vr_bindings_frame && !VR_HasFrameController( ))
			continue;

		for( b = 0; b < vr_profiles[p].count; b++ )
		{
			suggested[b].action = vri.actions[vr_profiles[p].bindings[b].action];
			suggested[b].binding = VR_Path( vr_profiles[p].bindings[b].path );
		}

		info.interactionProfile = VR_Path( vr_profiles[p].profile );
		info.suggestedBindings = suggested;
		info.countSuggestedBindings = (uint32_t)vr_profiles[p].count;

		// a runtime that doesn't know a profile or path refuses just that profile
		result = pxrSuggestInteractionProfileBindings( VR_GetInstance( ), &info );
		if( XR_FAILED( result ))
			Con_Printf( S_WARN "VR: bindings for %s refused: %s\n", vr_profiles[p].profile, VR_ResultString( result ));
		else Con_Reportf( "VR: suggested bindings for %s\n", vr_profiles[p].profile );
	}
}

/*
VR_RegisterInput, VR_InitInput

VR_RegisterInput registers the cvars and commands, once. VR_InitInput
makes one action set with the card's actions, suggested bindings for the
common controllers, attached to the session. Attaching can only happen
once per session, so every action exists from the start.
*/
void VR_RegisterInput( void )
{
	Cvar_RegisterVariable( &vr_turnmode );
	Cvar_RegisterVariable( &vr_snapturn );
	Cvar_RegisterVariable( &vr_turnspeed );
	Cvar_RegisterVariable( &vr_movespeed );
	Cvar_RegisterVariable( &vr_runspeed );
	Cvar_RegisterVariable( &vr_movedir );
	Cvar_RegisterVariable( &vr_crouchtoggle );
	Cvar_RegisterVariable( &vr_instantduck );
	Cvar_RegisterVariable( &vr_autocrouch );
	Cmd_AddCommand( "vr_debug_crouchpress", VR_DebugCrouchPress_f, "developer: press the crouch button once, to test without controllers" );
	Cmd_AddCommand( "vr_debug_runpress", VR_DebugRunPress_f, "developer: press the run button once, to test without controllers" );
	Cmd_AddCommand( "vr_debug_weaponpress", VR_DebugWeaponPress_f, "developer: hold the next weapon button for [seconds] (default 0.1, a tap; 0.5 or more puts the weapon away), to test without controllers" );
	Cmd_AddCommand( "vr_debug_reloadpress", VR_DebugReloadPress_f, "developer: press the reload button once (the magazine eject), to test without controllers" );
	Cvar_RegisterVariable( &vr_debug_sticks );
	Cvar_RegisterVariable( &vr_debug_hands );
	Cvar_RegisterVariable( &vr_debug_fingers );
	Cvar_RegisterVariable( &vr_aim_active );
	Cvar_RegisterVariable( &vr_aim_x );
	Cvar_RegisterVariable( &vr_aim_y );
	Cvar_RegisterVariable( &vr_aim_z );
}

// every session start (VR_Start can run again after the headset went away)
qboolean VR_InitInput( void )
{
	XrActionSetCreateInfo set_info = { XR_TYPE_ACTION_SET_CREATE_INFO };
	XrSessionActionSetsAttachInfo attach = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
	XrResult result;
	int i;

	if( !VR_LoadInputProcs( ))
		return false;

	vri.hand_paths[0] = VR_Path( "/user/hand/left" );
	vri.hand_paths[1] = VR_Path( "/user/hand/right" );

	Q_strncpy( set_info.actionSetName, "gameplay", sizeof( set_info.actionSetName ));
	Q_strncpy( set_info.localizedActionSetName, "Gameplay", sizeof( set_info.localizedActionSetName ));
	result = pxrCreateActionSet( VR_GetInstance( ), &set_info, &vri.set );
	if( XR_FAILED( result ))
	{
		Con_Printf( S_ERROR "VR: xrCreateActionSet failed: %s\n", VR_ResultString( result ));
		return false;
	}

	for( i = 0; i < VR_ACT_COUNT; i++ )
	{
		XrActionCreateInfo info = { XR_TYPE_ACTION_CREATE_INFO };

		Q_strncpy( info.actionName, vr_action_defs[i].name, sizeof( info.actionName ));
		Q_strncpy( info.localizedActionName, vr_action_defs[i].title, sizeof( info.localizedActionName ));
		info.actionType = vr_action_defs[i].type;
		if( VR_ACTION_PER_HAND( i ))
		{
			info.countSubactionPaths = 2;
			info.subactionPaths = vri.hand_paths;
		}

		result = pxrCreateAction( vri.set, &info, &vri.actions[i] );
		if( XR_FAILED( result ))
		{
			Con_Printf( S_ERROR "VR: xrCreateAction %s failed: %s\n", vr_action_defs[i].name, VR_ResultString( result ));
			return false;
		}
	}

	VR_SuggestBindings( );

	attach.countActionSets = 1;
	attach.actionSets = &vri.set;
	result = pxrAttachSessionActionSets( VR_GetSession( ), &attach );
	if( XR_FAILED( result ))
	{
		Con_Printf( S_ERROR "VR: xrAttachSessionActionSets failed: %s\n", VR_ResultString( result ));
		return false;
	}

	// one space per pose and hand, located against the world space every frame
	for( i = 0; i < 2; i++ )
	{
		int hand;

		for( hand = 0; hand < 2; hand++ )
		{
			XrActionSpaceCreateInfo info = { XR_TYPE_ACTION_SPACE_CREATE_INFO };

			info.action = vri.actions[i ? VR_ACT_AIM_POSE : VR_ACT_GRIP_POSE];
			info.subactionPath = vri.hand_paths[hand];
			info.poseInActionSpace.orientation.w = 1.0f;

			result = pxrCreateActionSpace( VR_GetSession( ), &info, &vri.hand_spaces[i][hand] );
			if( XR_FAILED( result ))
			{
				Con_Printf( S_ERROR "VR: xrCreateActionSpace failed: %s\n", VR_ResultString( result ));
				return false;
			}
		}
	}

	vri.snap_armed = vri.flick_armed = true;
	vri.initialized = true;
	Con_Printf( "VR: controller actions ready (%d actions)\n", VR_ACT_COUNT );
	return true;
}

/*
VR_GetHandPose

where a hand is at the given time in the given space: which = 0 for the
grip pose (where the hand holds things), 1 for the aim pose (the pointing
ray). False when the hand isn't tracked.
*/
qboolean VR_GetHandPose( int hand, int which, XrTime time, XrSpace base, XrPosef *out )
{
	XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
	const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;

	if( !vri.initialized || hand < 0 || hand > 1 || which < 0 || which > 1 )
		return false;

	if( XR_FAILED( pxrLocateSpace( vri.hand_spaces[which][hand], base, time, &loc )))
		return false;

	if(( loc.locationFlags & valid ) != valid )
		return false;

	*out = loc.pose;
	return true;
}

qboolean VR_DebugHands( float *yaw, float *pitch )
{
	float on = 0.0f, y = 0.0f, p = 0.0f;

	sscanf( vr_debug_hands.string, "%f %f %f", &on, &y, &p );
	if( yaw ) *yaw = y;
	if( pitch ) *pitch = p;
	return on != 0.0f;
}

void VR_ShutdownInput( void )
{
	int i, hand;

	for( i = 0; i < 2; i++ )
	{
		for( hand = 0; hand < 2; hand++ )
		{
			if( vri.hand_spaces[i][hand] != XR_NULL_HANDLE && pxrDestroySpace )
				pxrDestroySpace( vri.hand_spaces[i][hand] );
		}
	}

	// destroying the set destroys its actions too
	if( vri.set != XR_NULL_HANDLE && pxrDestroyActionSet )
		pxrDestroyActionSet( vri.set );

	memset( &vri, 0, sizeof( vri ));
}

void VR_InputProfileChanged( void )
{
	static const char *hands[2] = { "/user/hand/left", "/user/hand/right" };
	int i;

	if( !vri.initialized )
		return;

	for( i = 0; i < 2; i++ )
	{
		XrInteractionProfileState state = { XR_TYPE_INTERACTION_PROFILE_STATE };
		char name[XR_MAX_PATH_LENGTH] = "none";
		uint32_t len = 0;

		if( XR_SUCCEEDED( pxrGetCurrentInteractionProfile( VR_GetSession( ), VR_Path( hands[i] ), &state ))
			&& state.interactionProfile != XR_NULL_PATH )
			pxrPathToString( VR_GetInstance( ), state.interactionProfile, sizeof( name ), &len, name );

		Con_Printf( "VR: %s hand uses %s\n", i ? "right" : "left", name );

		// the notices name buttons after the left hand's (or the right's
		// while the left has none)
		if( state.interactionProfile != XR_NULL_PATH && ( i == 0 || !vri.profile ))
		{
			size_t p;

			for( p = 0; p < ARRAYSIZE( vr_profiles ); p++ )
			{
				if( !Q_strcmp( vr_profiles[p].profile, name ))
					vri.profile = (int)p + 1;
			}
		}
	}
}

/*
VR_InputName

What to call the button an action is bound to, in the words of the
suggested bindings above, for the controller in use (for the notices).
Controllers without a profile here (the Steam Frame's) are mapped by
SteamVR onto one of these; players can rebind in SteamVR, which this
can't know.
*/
const char *VR_InputName( const char *action )
{
	static const struct
	{
		const char *action;
		const char *index, *touch, *frame, *other;
	} names[] =
	{
		{ "use", "left A", "X", "B", "left A / X" },
		{ "next", "left B", "Y", "Y", "left B / Y" },
		{ "jump", "right A", "A", "A", "right A" },
		{ "reload", "right B", "B", "X", "right B" },
		{ "alt", "press the right trackpad", "click the right stick", "press the right bumper", "press the alternate fire button" },
	};
	const char *profile = vri.profile > 0 ? vr_profiles[vri.profile - 1].profile : "";
	size_t i;

	for( i = 0; i < ARRAYSIZE( names ); i++ )
	{
		if( Q_strcmp( names[i].action, action ))
			continue;
		if( !Q_strcmp( profile, "/interaction_profiles/valve/index_controller" ))
			return names[i].index;
		if( !Q_strcmp( profile, "/interaction_profiles/oculus/touch_controller" ))
			return names[i].touch;
		if( !Q_strcmp( profile, "/interaction_profiles/valve/frame_controller" ))
			return names[i].frame;
		return names[i].other;
	}
	return action;
}

qboolean VR_AutoCrouch( void )
{
	return vr_autocrouch.value != 0.0f;
}

static qboolean VR_Bool( vr_action_t act )
{
	XrActionStateGetInfo info = { XR_TYPE_ACTION_STATE_GET_INFO };
	XrActionStateBoolean state = { XR_TYPE_ACTION_STATE_BOOLEAN };

	info.action = vri.actions[act];
	return XR_SUCCEEDED( pxrGetActionStateBoolean( VR_GetSession( ), &info, &state ))
		&& state.isActive && state.currentState;
}

static XrVector2f VR_Vector( vr_action_t act )
{
	XrActionStateGetInfo info = { XR_TYPE_ACTION_STATE_GET_INFO };
	XrActionStateVector2f state = { XR_TYPE_ACTION_STATE_VECTOR2F };
	XrVector2f zero = { 0.0f, 0.0f };

	info.action = vri.actions[act];
	if( XR_SUCCEEDED( pxrGetActionStateVector2f( VR_GetSession( ), &info, &state )) && state.isActive )
		return state.currentState;
	return zero;
}

static qboolean VR_HandBool( vr_action_t act, int hand )
{
	XrActionStateGetInfo info = { XR_TYPE_ACTION_STATE_GET_INFO };
	XrActionStateBoolean state = { XR_TYPE_ACTION_STATE_BOOLEAN };

	info.action = vri.actions[act];
	info.subactionPath = vri.hand_paths[hand];
	return XR_SUCCEEDED( pxrGetActionStateBoolean( VR_GetSession( ), &info, &state ))
		&& state.isActive && state.currentState;
}

static float VR_HandFloat( vr_action_t act, int hand )
{
	XrActionStateGetInfo info = { XR_TYPE_ACTION_STATE_GET_INFO };
	XrActionStateFloat state = { XR_TYPE_ACTION_STATE_FLOAT };

	info.action = vri.actions[act];
	info.subactionPath = vri.hand_paths[hand];
	if( XR_SUCCEEDED( pxrGetActionStateFloat( VR_GetSession( ), &info, &state )) && state.isActive )
		return bound( 0.0f, state.currentState, 1.0f );
	return 0.0f;
}

/*
VR_HandFingers

How far a hand's trigger is pulled and its grip squeezed, 0 to 1, for
the hand model's pose. vr_debug_fingers overrides it without controllers.
*/
void VR_HandFingers( int hand, float *trigger, float *squeeze )
{
	float f[4] = { 0 };

	*trigger = *squeeze = 0.0f;
	if( hand < 0 || hand > 1 )
		return;

	if( sscanf( vr_debug_fingers.string, "%f %f %f %f", &f[0], &f[1], &f[2], &f[3] ) == 4
		&& ( f[0] || f[1] || f[2] || f[3] ))
	{
		*trigger = bound( 0.0f, f[hand * 2], 1.0f );
		*squeeze = bound( 0.0f, f[hand * 2 + 1], 1.0f );
		return;
	}

	*trigger = vri.fingers[hand][0];
	*squeeze = vri.fingers[hand][1];
}

/*
VR_HapticOutput

A buzz in one controller, as is. Fire and forget: the runtime plays it on
its own, nothing waits. Everything else uses the presets in vr_haptics.c,
which call this.
*/
void VR_HapticOutput( int hand, float seconds, float amplitude )
{
	XrHapticActionInfo info = { XR_TYPE_HAPTIC_ACTION_INFO };
	XrHapticVibration vib = { XR_TYPE_HAPTIC_VIBRATION };

	if( !vri.initialized || hand < 0 || hand > 1 || !VR_SessionFocused( ))
		return;

	info.action = vri.actions[VR_ACT_HAPTIC];
	info.subactionPath = vri.hand_paths[hand];
	vib.duration = (XrDuration)( seconds * 1e9f );
	vib.frequency = XR_FREQUENCY_UNSPECIFIED;
	vib.amplitude = bound( 0.0f, amplitude, 1.0f );
	pxrApplyHapticFeedback( VR_GetSession( ), &info, (const XrHapticBaseHeader *)&vib );
}

// stops whatever VR_HapticOutput is playing in a controller
void VR_HapticStop( int hand )
{
	XrHapticActionInfo info = { XR_TYPE_HAPTIC_ACTION_INFO };

	if( !vri.initialized || hand < 0 || hand > 1 || VR_GetSession( ) == XR_NULL_HANDLE )
		return;

	info.action = vri.actions[VR_ACT_HAPTIC];
	info.subactionPath = vri.hand_paths[hand];
	pxrStopHapticFeedback( VR_GetSession( ), &info );
}

static void VR_ReadActions( void )
{
	XrActiveActionSet active = { 0 };
	XrActionsSyncInfo sync = { XR_TYPE_ACTIONS_SYNC_INFO };
	float sticks[4] = { 0 };
	int i;

	vri.buttons = 0;
	vri.menu = false;
	vri.nextweapon = false;
	vri.back = false;
	vri.run_button = false;
	vri.move.x = vri.move.y = vri.turn.x = vri.turn.y = 0.0f;
	memset( vri.fingers, 0, sizeof( vri.fingers ));
	if( host.realtime < vri.weapon_debug_until )
	{
		vri.nextweapon = true;
		vri.nextweapon_hand = VR_HAND_RIGHT;
	}

	// actions only report while the session has input focus
	if( VR_SessionFocused( ))
	{
		active.actionSet = vri.set;
		active.subactionPath = XR_NULL_PATH;
		sync.countActiveActionSets = 1;
		sync.activeActionSets = &active;

		if( XR_SUCCEEDED( pxrSyncActions( VR_GetSession( ), &sync )))
		{
			for( i = 0; i < VR_ACT_COUNT; i++ )
			{
				if( vr_action_defs[i].button && VR_Bool( i ))
					vri.buttons |= vr_action_defs[i].button;
			}

			vri.menu = VR_Bool( VR_ACT_MENU );
			if( VR_Bool( VR_ACT_NEXTWEAPON ))
			{
				vri.nextweapon = true;
				vri.nextweapon_hand = VR_HandBool( VR_ACT_NEXTWEAPON, VR_HAND_LEFT ) ? VR_HAND_LEFT : VR_HAND_RIGHT;
			}
			vri.back = VR_Bool( VR_ACT_BACK );
			vri.run_button = VR_Bool( VR_ACT_RUN );
			vri.move = VR_Vector( VR_ACT_MOVE );
			vri.turn = VR_Vector( VR_ACT_TURN );

			for( i = 0; i < 2; i++ )
			{
				vri.fingers[i][0] = VR_HandFloat( VR_ACT_FINGER_TRIGGER, i );
				vri.fingers[i][1] = VR_HandFloat( VR_ACT_FINGER_SQUEEZE, i );
			}
		}
	}

	// developer override for testing without controllers
	if( sscanf( vr_debug_sticks.string, "%f %f %f %f", &sticks[0], &sticks[1], &sticks[2], &sticks[3] ) == 4
		&& ( sticks[0] || sticks[1] || sticks[2] || sticks[3] ))
	{
		vri.move.x = sticks[0];
		vri.move.y = sticks[1];
		vri.turn.x = sticks[2];
		vri.turn.y = sticks[3];
	}
}

#define VR_RUN_STOP 0.25 // seconds the move stick rests before running ends
#define VR_HOLSTER_HOLD    0.5 // seconds the next weapon button is held to put the weapon away (vr_weaponwheel 0)
#define VR_WHEEL_HOLD      0.25 // seconds it's held to open the weapon wheel
#define VR_IMPULSE_HOLSTER 211 // hlsdk weapons.h: put the weapon away, or draw the last one
#define VR_WEAPON_SUIT_BIT 31  // Half-Life's suit bit in the weapons bits, not a weapon

// the game's latest weapon data says a weapon is out
static qboolean VR_HoldsWeapon( void )
{
	return cl.frames[cl.parsecountmod].clientdata.m_iId > 0;
}

// ... and that the player has any weapon at all
static qboolean VR_HasWeapons( void )
{
	return ( cl.local.weapons & ~BIT( VR_WEAPON_SUIT_BIT )) != 0;
}


static float VR_Deadzone( float v )
{
	const float dz = 0.15f;

	if( fabsf( v ) < dz )
		return 0.0f;
	return ( v - ( v > 0 ? dz : -dz )) / ( 1.0f - dz );
}

// takes what the weapon wheel picked: a weapon id, 0 = empty hands, or -1,
// which with empty hands lets the game choose a weapon
static void VR_TakeWeapon( int id )
{
	if( id > 0 )
	{
		Cbuf_AddTextf( "vr_selectweapon %d\n", id );
		Con_Reportf( "VR: taking weapon %d\n", id );
	}
	else if( id == 0 ? VR_HoldsWeapon( ) : !VR_HoldsWeapon( ) && VR_HasWeapons( ))
	{
		vri.holster_pending = true;
		Con_Reportf( "VR: %s\n", id == 0 ? "putting the weapon away" : "drawing a weapon" );
	}
}

/*
VR_PreCreateMove

Before the client builds the command: read the controllers, then turn the
view (the client reads cl.viewangles in CL_CreateMove) and handle the
one-shot inputs, the crouch/stand flicks, weapon switching and the menu
button.
*/
void VR_PreCreateMove( float frametime )
{
	float tx;

	if( !vri.initialized || !VR_Active( ))
		return;

	VR_ReadActions( );
	VR_WheelTrack( );

	// the wheel goes without picking when something else takes over: the
	// pause menu, the console, death, a load, or the session losing focus
	// (which looks like letting the button go)
	if( VR_WheelOpen( ) && ( vri.menu || cls.key_dest != key_game || cls.state != ca_active
		|| cl.local.health <= 0 || ( !VR_SessionFocused( ) && host.realtime >= vri.weapon_debug_until && !VR_DebugHands( NULL, NULL ))))
		VR_WheelCancel( );

	// menu on press (either controller's): the VR pause menu in a game,
	// Half-Life's 2D menu elsewhere
	if( vri.menu && !vri.menu_was_down )
		VR_MenuButton( );
	vri.menu_was_down = vri.menu;

	// the back button (B; on Index and Touch the left B/Y too) steps back a
	// page in the menu and closes the pause menu from its first page. When
	// it closes the menu the button is still down: the game action sharing
	// it (reload, use, next weapon) mustn't also happen as the game comes back.
	if( vri.back && !vri.back_was_down && VR_MenuBackButton( ))
	{
		vri.back_hold = true;
		vri.nextweapon_was_down = vri.nextweapon;
		vri.nextweapon_held = true; // its release mustn't switch either
	}
	vri.back_was_down = vri.back;

	// the pause menu takes the right hand and the trigger; while it's up
	// nothing else of the game reacts to the controllers
	VR_MenuUpdate( );
	if( VR_MenuOpen( ))
	{
		vri.nextweapon_was_down = vri.nextweapon;
		vri.nextweapon_held = true;
		vri.crouch_flick = 0;
		return;
	}

	// the run button toggles running; VR_CreateMove ends it when the player stops
	if( vri.run_debug_press )
	{
		vri.run_button = true;
		vri.run_debug_press = false;
	}
	if( vri.run_button && !vri.run_was_down && cls.key_dest == key_game )
	{
		vri.running = !vri.running;
		vri.run_still = 0.0;
		VR_HapticPlay( VR_HAND_LEFT, VR_HAP_CLICK, vri.running ? 0.85f : 0.4f );
		Con_Reportf( "VR: running %s\n", vri.running ? "on" : "off" );
	}
	vri.run_was_down = vri.run_button;

	// the next weapon button works like Half-Life: Alyx's: a tap takes the
	// wheel's middle (puts the weapon away, or with empty hands draws the last
	// one), held for VR_WHEEL_HOLD it opens the weapon wheel, and letting go
	// takes what the hand points at. With vr_weaponwheel 0 a tap is the next
	// weapon (hlsdk's vr_nextweapon; Half-Life's weapon menu isn't drawn in
	// the headset) or draws the last one, and held for VR_HOLSTER_HOLD it puts
	// the weapon away. Drawing and putting away are VR_IMPULSE_HOLSTER.
	if( vri.nextweapon && !vri.nextweapon_was_down )
	{
		vri.nextweapon_down = host.realtime;
		vri.nextweapon_held = false;
	}
	else if( vri.nextweapon && !vri.nextweapon_held
		&& host.realtime - vri.nextweapon_down >= ( VR_WheelEnabled( ) ? VR_WHEEL_HOLD : VR_HOLSTER_HOLD ))
	{
		vri.nextweapon_held = true;
		if( cls.key_dest != key_game )
		{
		}
		else if( VR_WheelEnabled( ))
		{
			if( cls.state == ca_active && cl.local.health > 0 && VR_HasWeapons( ))
				VR_WheelShow( vri.nextweapon_hand );
		}
		else if( VR_HoldsWeapon( ))
		{
			VR_TakeWeapon( 0 );
			VR_HapticPlay( VR_HAND_RIGHT, VR_HAP_CLICK, 0.7f );
		}
	}
	else if( !vri.nextweapon && vri.nextweapon_was_down )
	{
		if( VR_WheelOpen( ))
		{
			int hand = VR_WheelHand( );
			int id = VR_WheelClose( );

			if( id >= 0 )
			{
				VR_TakeWeapon( id );
				VR_HapticPlay( hand, VR_HAP_CLICK, 0.7f );
			}
		}
		else if( !vri.nextweapon_held && cls.key_dest == key_game )
		{
			if( VR_WheelEnabled( ))
			{
				VR_TakeWeapon( VR_WheelMiddle( ));
				VR_HapticPlay( vri.nextweapon_hand, VR_HAP_CLICK, 0.7f );
			}
			else if( VR_HoldsWeapon( ))
				Cbuf_AddText( "vr_nextweapon\n" );
			else VR_TakeWeapon( -1 );
		}
	}
	VR_WheelUpdate( );
	vri.nextweapon_was_down = vri.nextweapon;

	// the flashlight is on the head and switches like a headlamp: the left
	// trigger pulled beside the left temple, in the game only. VR_CreateMove
	// puts impulse 100 in the command, and the game does the rest (sound,
	// battery, the light), as with the keyboard.
	{
		qboolean at_lamp = VR_HeadlampZone( );
		float trigger, squeeze;

		VR_HandFingers( VR_HAND_LEFT, &trigger, &squeeze );

		if( vri.headlamp_pull )
		{
			if( trigger < 0.3f )
				vri.headlamp_pull = false;
		}
		else if( at_lamp && trigger > 0.7f )
		{
			vri.headlamp_pull = true;
			if( cls.key_dest == key_game )
			{
				vri.flashlight_pending = true;
				Con_Reportf( "VR: left trigger at the temple, flashlight impulse\n" );
			}
		}
	}

	// the wheel: no turning or crouching from the stick (the Frame opens it
	// with the turn stick's click)
	if( VR_WheelOpen( ) && vri.nextweapon_hand == VR_HAND_RIGHT )
	{
		vri.snap_armed = vri.flick_armed = false;
		return;
	}

	tx = VR_Deadzone( vri.turn.x );

	// stick right turns right, which lowers the yaw
	if( vr_turnmode.value )
	{
		cl.viewangles[YAW] -= tx * vr_turnspeed.value * frametime;
	}
	else
	{
		if( vri.snap_armed && fabsf( vri.turn.x ) > 0.7f )
		{
			cl.viewangles[YAW] -= ( vri.turn.x > 0.0f ? 1.0f : -1.0f ) * vr_snapturn.value;
			vri.snap_armed = false;
		}
		else if( fabsf( vri.turn.x ) < 0.3f )
			vri.snap_armed = true;
	}
	cl.viewangles[YAW] = anglemod( cl.viewangles[YAW] );

	// flick the turn stick down to crouch and up to stand, only when it's
	// clearly vertical so a diagonal turn doesn't crouch too.
	// VR_CrouchButtons applies it to the latched duck.
	if( vri.flick_armed && fabsf( vri.turn.y ) > 0.7f && fabsf( vri.turn.y ) > 2.0f * fabsf( vri.turn.x ))
	{
		if( cls.key_dest == key_game )
			vri.crouch_flick = vri.turn.y < 0.0f ? 1 : -1;
		vri.flick_armed = false;
	}
	else if( fabsf( vri.turn.y ) < 0.3f )
		vri.flick_armed = true;
}

/*
VR_CreateMove

After the client built the command from the keyboard: add the held
buttons and the move stick. The stick moves where the head faces, or
with vr_movedir 1 where the left hand points: that yaw in the play space
is folded in, so "forward" is wherever the player looks (or points),
whichever way the game body points. Full tilt is vr_movespeed metres per
second; starts and stops stay as instant as in the original, since slow
ramps are worse for comfort than sudden ones.
*/
static void VR_SetAimCvar( convar_t *var, float value )
{
	if( var->value != value )
		Cvar_DirectSetValue( var, value );
}

/*
VR_AimFromHand

While the weapon is in the tracked right hand, shots must go where it
points. The command's view angles are what every weapon fires along
(pev->v_angle on the server, the event angles on the client) and the VR
eyes no longer use them, so they become the hand's aim. Movement in the
command is relative to those angles, so it is turned from the body yaw
into the new yaw, and walking keeps going where it went. The start point
is published through the vr_aim_* cvars for GetGunPosition and
EV_GetGunPosition.
*/
static void VR_AimFromHand( usercmd_t *cmd )
{
	vec3_t origin, angles;
	float old_yaw, new_yaw, delta, s, c, f, r;

	if( !VR_RightHandAim( origin, angles ))
	{
		VR_SetAimCvar( &vr_aim_active, 0.0f );
		vri.aim_yaw_offset = 0.0f;
		return;
	}

	old_yaw = cmd->viewangles[YAW];
	new_yaw = angles[YAW];
	vri.aim_yaw_offset = anglemod( new_yaw - old_yaw + 180.0f ) - 180.0f; // -180 to 180

	// same world direction, expressed in the new yaw: rotate (forward, right)
	// by the yaw difference (yaw grows to the left, right is -left)
	delta = DEG2RAD( new_yaw - old_yaw );
	s = sinf( delta );
	c = cosf( delta );
	f = cmd->forwardmove;
	r = cmd->sidemove;
	cmd->forwardmove = f * c - r * s;
	cmd->sidemove = f * s + r * c;

	VectorCopy( angles, cmd->viewangles );

	VR_SetAimCvar( &vr_aim_x, origin[0] - cl.simorg[0] );
	VR_SetAimCvar( &vr_aim_y, origin[1] - cl.simorg[1] );
	VR_SetAimCvar( &vr_aim_z, origin[2] - cl.simorg[2] );
	VR_SetAimCvar( &vr_aim_active, 1.0f );
}

/*
VR_CrouchButtons

The held buttons, with ducking worked out: with vr_crouchtoggle the
crouch button toggles a latched duck instead of holding it, so long vent
crawls don't need a button held down. Crouching for real (VR_PhysicalCrouch)
ducks too, but only the box: the view stays where the real head is
(VR_CrouchAsked, VR_UpdateDuckView). Either one keeps the player ducked. Player movement only
stands up when there's room, so letting go in a vent stays ducked until
the player is out.

With vr_autocrouch, a jump (from the controller or the keyboard) ducks
from the moment the player leaves the ground until he lands, like a
crouch jump. Ducking in the air is instant in player movement, and the
view doesn't move when the legs tuck up (see VR_UpdateStairs).
*/
qboolean VR_CrouchAsked( void )
{
	return vri.crouch_asked;
}

static int VR_CrouchButtons( int cmdbuttons )
{
	int buttons = vri.buttons;
	qboolean onground = cl.local.onground != -1;
	qboolean down = FBitSet( buttons, IN_DUCK ) || vri.crouch_debug_press;

	vri.crouch_debug_press = false;

	if( cls.state != ca_active || cl.local.health <= 0 )
	{
		vri.crouch_latched = false; // dead, loading: start the next life standing
		vri.crouch_flick = 0;
	}

	// the right stick: down crouches, up stands, in both button modes; up
	// while already standing climbs onto an obstacle in front, if there's one
	if( vri.crouch_flick )
	{
		qboolean duck = vri.crouch_flick > 0;

		if( !duck && !vri.crouch_latched && !VR_PhysicalCrouch( ))
			VR_StartVault( anglemod( cl.viewangles[YAW] + VR_HeadYaw( )));

		if( duck != vri.crouch_latched )
			Con_Reportf( "VR: crouch %s\n", duck ? "on" : "off" );
		vri.crouch_latched = duck;
		vri.crouch_flick = 0;
	}

	// the crouch button (unbound by default, SteamVR can bind it): toggles
	// the latched duck with vr_crouchtoggle, otherwise ducks while held
	if( vr_crouchtoggle.value )
	{
		ClearBits( buttons, IN_DUCK );
		if( down && !vri.crouch_was_down )
		{
			vri.crouch_latched = !vri.crouch_latched;
			Con_Reportf( "VR: crouch %s\n", vri.crouch_latched ? "on" : "off" );
		}
	}
	else if( down )
		SetBits( buttons, IN_DUCK );

	if( vri.crouch_latched )
		SetBits( buttons, IN_DUCK );

	vri.crouch_was_down = down;

	// a duck from a button lowers the view to the game's ducked eyes; a real
	// crouch only ducks the box, the view stays at the real head (VR_UpdateDuckView)
	vri.crouch_asked = cls.state == ca_active && FBitSet( buttons | cmdbuttons, IN_DUCK );

	if( VR_PhysicalCrouch( ))
		SetBits( buttons, IN_DUCK );

	// swimming, jump rises (PM_Jump): no crouch jump in water
	if( vr_autocrouch.value && cls.state == ca_active && cl.local.waterlevel < 2 )
	{
		if( FBitSet( buttons | cmdbuttons, IN_JUMP ) && onground && !vri.jump_ducking )
		{
			vri.jump_ducking = true;
			vri.jump_left_ground = false;
			vri.jump_time = host.realtime;
		}

		if( vri.jump_ducking )
		{
			if( !onground )
				vri.jump_left_ground = true;
			else if( vri.jump_left_ground || host.realtime - vri.jump_time > 0.3 )
				vri.jump_ducking = false; // landed, or the jump never happened (a ceiling)
		}

		if( vri.jump_ducking && vri.jump_left_ground )
			SetBits( buttons, IN_DUCK );
	}
	else vri.jump_ducking = false;

	return buttons;
}

void VR_CreateMove( usercmd_t *cmd )
{
	float mx, my, h, dx, dy, fwd, side, yaw;
	qboolean swim;

	if( !vri.initialized || !VR_Active( ))
		return;

	// the pause menu is up: the game is paused, send nothing that would
	// act once it runs again
	if( VR_MenuOpen( ))
	{
		cmd->buttons = 0;
		cmd->impulse = 0;
		cmd->forwardmove = cmd->sidemove = cmd->upmove = 0.0f;
		VR_ClimbPaused( cmd );
		VR_AimFromHand( cmd );
		return;
	}

	{
		int buttons = VR_CrouchButtons( cmd->buttons );

		// back closed the menu: nothing from its button until it's let go
		if( vri.back_hold )
		{
			if( vri.back )
				ClearBits( buttons, IN_RELOAD | IN_USE );
			else vri.back_hold = false;
		}

		// with reloading by hand the reload button drops the magazine
		if( vri.reload_debug_press )
		{
			SetBits( buttons, IN_RELOAD );
			vri.reload_debug_press = false;
		}

		if( VR_ManualReload( ))
		{
			if( FBitSet( buttons, IN_RELOAD ) && !vri.reload_was_down && cls.key_dest == key_game )
				VR_ReloadEject( );
			vri.reload_was_down = FBitSet( buttons, IN_RELOAD ) != 0;
			ClearBits( buttons, IN_RELOAD );
		}
		cmd->buttons |= buttons;

		// the trigger that clicked in the menu doesn't shoot as it closes
		if( VR_MenuHoldsFire( ))
			ClearBits( cmd->buttons, IN_ATTACK );

		// the hand is moving to pick a weapon, not to shoot
		if( VR_WheelOpen( ))
			ClearBits( cmd->buttons, IN_ATTACK | IN_ATTACK2 );
	}

	// pm_shared ducks at once for this command, see PM_Duck
	if( vr_instantduck.value )
		SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_INSTANTDUCK );

	// the ammo just went in: press reload for the game
	VR_ReloadCommand( cmd );

	// the flashlight switch, unless the command already carries an impulse
	// (it waits for the next one then)
	if( vri.flashlight_pending && !cmd->impulse )
	{
		cmd->impulse = 100;
		vri.flashlight_pending = false;
	}

	// putting the weapon away or drawing it again, the same way
	if( vri.holster_pending && !cmd->impulse )
	{
		cmd->impulse = VR_IMPULSE_HOLSTER;
		vri.holster_pending = false;
	}

	mx = VR_Deadzone( vri.move.x );
	my = VR_Deadzone( vri.move.y );

	// running lasts until the player stops: the stick at rest for a moment
	// (not just passing through the middle when changing direction), dying
	// or climbing. VR_RUN_STOP is short enough to feel like stopping.
	if( vri.running )
	{
		if( cls.state != ca_active || cl.local.health <= 0 || VR_Climbing( ))
			vri.running = false;
		else if( mx != 0.0f || my != 0.0f )
			vri.run_still = 0.0;
		else if( vri.run_still == 0.0 )
			vri.run_still = host.realtime;
		else if( host.realtime - vri.run_still > VR_RUN_STOP )
			vri.running = false;

		if( !vri.running )
			Con_Reportf( "VR: running off (stopped)\n" );
	}

	// swimming (and not on a ladder): pm_shared takes forward and side as
	// level moves and upmove as straight up (VR_CMDF_LEVELSWIM), so the stick
	// swims where the head looks, up and down included, not where the gun points
	swim = cl.local.waterlevel >= 2 && !VR_Climbing( );
	SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_LEVELSWIM );

	if( mx != 0.0f || my != 0.0f )
	{
		float pitch = 0.0f, ahead = my, up = 0.0f;

		// head forward = (cos h, sin h), head right = (sin h, -cos h) in the
		// play space, which is the player's frame (X forward, Y left)
		if( !vr_movedir.value || !VR_HandYaw( VR_HAND_LEFT, &yaw ) || !VR_HandPitch( VR_HAND_LEFT, &pitch ))
		{
			yaw = VR_HeadYaw( ); // and when the left hand isn't tracked
			pitch = VR_HeadPitch( );
		}

		// in water the stick's forward tilts with the look: part of it goes up
		if( swim )
		{
			float p = DEG2RAD( pitch );

			ahead = my * cosf( p );
			up = my * sinf( p );
		}

		h = DEG2RAD( yaw );
		dx = ahead * cosf( h ) + mx * sinf( h );
		dy = ahead * sinf( h ) - mx * cosf( h );

		if( vr_movespeed.value > 0.0f )
		{
			// player movement caps the speed at sv_maxspeed (320), so anything
			// below that comes out exactly; the keyboard keeps its own speeds
			float speed = vri.running ? Q_max( vr_movespeed.value, vr_runspeed.value ) : vr_movespeed.value;

			fwd = side = speed * Q_max( 1.0f, Cvar_VariableValue( "vr_worldscale" ));
		}
		else
		{
			fwd = Cvar_VariableValue( "cl_forwardspeed" );
			side = Cvar_VariableValue( "cl_sidespeed" );
			if( fwd <= 0.0f ) fwd = 400.0f;
			if( side <= 0.0f ) side = 400.0f;
		}

		cmd->forwardmove += dx * fwd;
		cmd->sidemove += -dy * side; // sidemove is positive to the right
		cmd->upmove += up * fwd;
	}

	// on a ladder: the climb, and the stick pushed forward climbs instead of walking
	VR_ClimbCommand( cmd, my );

	// last: it turns all of the command's movement, keyboard included
	VR_AimFromHand( cmd );

	// the buttons are final now
	VR_WeaponHaptics( cmd );

	// the netcode sends these as whole units, cut toward zero (delta.lst,
	// 12 bits, multiplier 1), but the client predicts with what's here. Send
	// the same value both ways, or the server ends up somewhere else than
	// predicted, and every correction moves the player.
	cmd->forwardmove = (int)cmd->forwardmove;
	cmd->sidemove = (int)cmd->sidemove;
	cmd->upmove = (int)cmd->upmove;
}

/*
VR_SetAngles

The server set the view angles: a level change or a loaded save restores
the player's v_angle, a respawn or a teleport picks new ones. In VR
v_angle is the right hand's aim (VR_AimFromHand), not the body, so the
body would turn to wherever the hand pointed, and the world with it.
Take the last command's offset between the two off again, so the hand
keeps pointing that way and the body faces as before. Pitch and roll come
from the headset alone, so they're cleared.
*/
void VR_SetAngles( float *viewangles )
{
	if( !vri.initialized || !VR_Active( ))
		return;

	viewangles[YAW] = anglemod( viewangles[YAW] - vri.aim_yaw_offset );
	viewangles[PITCH] = 0.0f;
	viewangles[ROLL] = 0.0f;
	Con_Reportf( "VR: server set the yaw, body turned by %.1f to %.1f (hand aim offset)\n", -vri.aim_yaw_offset, viewangles[YAW] );
}

#endif // XASH_OPENXR
