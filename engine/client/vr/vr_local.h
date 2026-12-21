/*
vr_local.h - Half-Life: Convergence VR layer, shared between its own files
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

#ifndef VR_LOCAL_H
#define VR_LOCAL_H

#if XASH_OPENXR

#include "vr.h"

// the loader is opened in runtime, so only xrGetInstanceProcAddr is linked
// by name and everything else is fetched through it
#define XR_NO_PROTOTYPES 1
#if XASH_WIN32
#include <windows.h>
#include <unknwn.h> // IUnknown, used by openxr_platform.h on win32
#define XR_USE_PLATFORM_WIN32 1
#endif
#define XR_USE_GRAPHICS_API_OPENGL 1
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_reflection.h>

//
// vr_openxr.c
//
XrInstance VR_GetInstance( void );
XrSession VR_GetSession( void );
qboolean VR_SessionFocused( void );
qboolean VR_LoadProc( XrInstance instance, const char *name, PFN_xrVoidFunction *func );
const char *VR_ResultString( XrResult result );
qboolean VR_HasFrameController( void ); // the runtime has the Steam Frame controller profile (XR_VALVE_frame_controller_interaction), enabled
float VR_HeadYaw( void ); // degrees, where the head faces in the play space, game convention
qboolean VR_HandYaw( int hand, float *yaw ); // degrees, where a hand points in the play space; false if not tracked
float VR_HeadPitch( void ); // degrees above level the head looks
qboolean VR_HandPitch( int hand, float *pitch ); // degrees above level a hand points; false if not tracked
qboolean VR_PhysicalCrouch( void ); // the real head is below vr_crouchheight
qboolean VR_CrouchAsked( void ); // the last command ducked for a button (crouch toggle, held crouch, keyboard), not only for a real crouch
qboolean VR_HeadlampZone( void ); // the left controller is beside the left temple, where the trigger switches the flashlight
qboolean VR_RightHandAim( vec3_t origin, vec3_t angles ); // the weapon hand in the world (grip position, aim angles in view convention), false if not tracked or vr_handweapon 0
qboolean VR_HeadPlayPosition( XrVector3f *out ); // the middle of the eyes in the play space (OpenXR metres), false before the first views
qboolean VR_HandAimPose( int hand, XrPosef *out ); // a hand's aim pose in the play space at this frame's display time, false if not tracked
qboolean VR_HandPlayPosition( int hand, vec3_t out ); // a hand's grip position in the play space at this frame's display time, game units (VR_PlayPosition), false if not tracked
void VR_RoomShift( const vec3_t box_move ); // the box moved without the head: the room scale gap takes it up
float VR_RoomGap( int axis ); // the head's offset from the box along a horizontal world axis, game units
void VR_PoseAhead( float distance, float drop, XrPosef *out ); // level, distance metres in front of where the head faces, drop metres below the eyes, facing the head
qboolean VR_ShowingLoad( void ); // the loading panel is up or the eyes are fading in after it
void VR_PoseForward( float distance, float drop, XrPosef *out ); // the same, along the play space's forward (where the body faces in the game) instead of the head's
void VR_PoseMenu( float distance, float drop, qboolean head_facing, XrPosef *out ); // VR_PoseAhead (head_facing) or VR_PoseForward, at the standing eye height instead of the head's

// vr_menu.c: the pause menu, a panel in the room (its own quad layer)
#define VR_MENU_WIDTH    1280 // panel image, pixels: all of the panel swapchain (vr_openxr.c's VR_PANEL_WIDTH)
#define VR_MENU_HEIGHT   704
#define VR_MENU_METRES   1.8f // panel width in the room
#define VR_MENU_DISTANCE 1.3f // from the head when it opens
#define VR_MENU_DROP     0.15f // below eye height
#define VR_MENU_BACKDROP 0.5f // panel alpha behind the drawing (premultiplied: darkens the world behind it)
void VR_MenuInit( void );        // registers its cvars and commands, from VR_Init
void VR_LoadMenuAssets( void );  // with the map, from VR_LoadModels
void VR_MenuButton( void );      // a controller's menu button went down
void VR_MenuUpdate( void );      // once a frame after the controllers are read, from VR_PreCreateMove
qboolean VR_MenuOpen( void );
void VR_MenuRecenter( void );    // the play space moved (a runtime recenter): places the open menu in front again
qboolean VR_MainMenuOpen( void ); // the open menu is the main menu, over its background map
qboolean VR_MainMenuSettling( void ); // the menu scene just spawned and its NPCs aren't in place yet: keep the loading panel up
void VR_MainMenuStart( void );   // loads the main menu's scene at Half-Life's menu, from VR_PollEvents while the session runs
qboolean VR_MenuHoldsFire( void ); // the menu closed with the trigger still pulled
float VR_MenuDim( void );        // how dark the world is behind the menu, 0..1
const XrPosef *VR_MenuPose( void ); // the panel's center in the play space
qboolean VR_MenuBeam( int hand, XrVector3f *start, XrVector3f *end, qboolean *hit, float *alpha ); // a hand's laser beam in the play space while the menu is up and it shows; hit: it ends on the panel, alpha: 0..1 fade
qboolean VR_MenuBackButton( void ); // the B button: back a page, or close the pause menu; false if no menu is up
void VR_MenuDraw( int vw, int vh ); // into a vw x vh viewport, renderer in 2D mode
void VR_MenuDrawMessage( int vw, int vh, const char *const *lines, int count ); // centered lines in the menu's look (the first one bigger), renderer in 2D mode: the waiting screen
qboolean VR_MenuAlphaOnly( qboolean on ); // while VR_MenuDraw draws the panel: draws write only alpha (to make a picture opaque); false elsewhere
void VR_MenuInfo( void );        // for vr_info

// vr_notify.c: small notices floating low ahead (game saved, tutorial tips),
// drawn into part of the menu's panel swapchain while nothing else uses it
#define VR_NOTICE_TEXT      384   // letters a notice holds, buttons filled in
#define VR_NOTICE_SCAN_RATE 110.0f // letters a second its text scans out at, like the menu's descriptions
#define VR_NOTICE_WIDTH     1280  // its image, pixels: the middle rows of the panel swapchain (VR_MENU_WIDTH wide)
#define VR_NOTICE_HEIGHT    320
#define VR_NOTICE_METRES    1.2f  // its image's width in the room
#define VR_NOTICE_DISTANCE  1.0f  // ahead of the head
#define VR_NOTICE_DROP      0.4f  // below eye height, tilted up to face the eyes
void VR_NoticeInit( void );      // registers its cvars and commands, from VR_Init
qboolean VR_NoticeUpdate( qboolean shown, const char **text, int *letters, float *alpha ); // once a frame from the panel code: false = nothing to draw; it only counts down while shown
qboolean VR_NoticeStarting( void ); // a notice is waiting for its first shown frame (snap its placement)
void VR_NoticeClear( void );
void VR_NoticeInfo( void );      // for vr_info
qboolean VR_MenuNoticeBox( const char *text, int box[4] ); // the notice's box in its image (x, y from the top, w, h); false if the font is missing
void VR_MenuDrawNotice( int vw, int vh, const char *text, int letters, float alpha ); // into a VR_NOTICE_WIDTH x VR_NOTICE_HEIGHT viewport, renderer in 2D mode

// vr_weaponmodels.c
//
// The shape of a VR weapon model and the points the off hand can grab, in
// the hand's axes (forward, right, up) with the grip at 0, the idle pose
// (sequence 0, frame 0). Worked out while the map loads.
#define VR_MAX_WEAPON_BOXES 16
#define VR_MAX_GRAB_POINTS  4
#define VR_POSE_FIST        -2 // grab point pose missing from hands.mdl: closed "hand"

typedef struct
{
	vec3_t center;
	vec3_t axis[3]; // the box's own axes, unit length
	vec3_t half;    // half the size along each of them
} vr_weapon_box_t;

typedef struct
{
	char   name[32];
	vec3_t origin;   // where the off hand's grip goes
	vec3_t angles;   // the off hand's angles relative to the gun, pitch yaw roll
	float  radius;   // the hand snaps from this close
	char   pose[32]; // hands.mdl animation
	int    seq;      // pose resolved, or VR_POSE_FIST
} vr_grab_point_t;

typedef struct
{
	int             num_boxes;
	vr_weapon_box_t boxes[VR_MAX_WEAPON_BOXES];
	qboolean        from_hitboxes; // else one box per bone from the vertices
	int             num_grabs;
	vr_grab_point_t grabs[VR_MAX_GRAB_POINTS];
	qboolean        has_magwell;    // "magwell" line: where ammo goes in, else vr_reload.c's table
	vec3_t          magwell;
	float           magwell_radius;
} vr_weapon_shape_t;

void VR_WeaponModelsInit( void );                // registers its cvar, from VR_Init
model_t *VR_WeaponModel( const model_t *original ); // our VR model held instead of original, or NULL
qboolean VR_IsVRWeaponModel( const model_t *mod );  // one of ours (models/vr/), needs none of the fixes for Half-Life's
const vr_weapon_shape_t *VR_WeaponShape( const model_t *vrmodel ); // for one of our models, NULL if it has no shape
qboolean VR_IdleBones( studiohdr_t *hdr, matrix3x4 *bones, int max ); // a model's skeleton at sequence 0 frame 0, in model space
void VR_LoadWeaponModels( void );

// vr_hands.c
void VR_HandsInit( void );      // registers its cvars, from VR_Init
void VR_LoadHandModel( void );  // with the map, from VR_LoadModels
int VR_HandSequence( const char *name ); // a hands.mdl animation by name, -1 if missing
void VR_AddHands( const qboolean valid[2], const vec3_t origin[2], const vec3_t angles[2], const model_t *held, const int pose[2] ); // end of VR_UpdateHands; pose: -1 = from the fingers, else a grab pose
void VR_HandsInfo( void );      // for vr_info
qboolean VR_HasSuit( void );    // the player wears the HEV suit

// vr_handscreen.c: health, armor and ammo above the back of the left hand
void VR_HandScreenInit( void );  // registers its cvar, from VR_Init
void VR_LoadHandScreen( void );  // with the map, from VR_LoadModels
void VR_UpdateHandScreen( qboolean allowed, const vec3_t hand, const vec3_t hand_angles, const vec3_t head, const vec3_t head_angles ); // from VR_UpdateHands
void VR_DrawHandScreen( void );  // from VR_DrawTransparent
void VR_HandScreenInfo( void );  // for vr_info

// vr_wheel.c: the weapon wheel held in the hand
void VR_WheelInit( void );       // its cvars, from VR_Init
void VR_LoadWheel( void );       // its pictures and sounds, with the map, from VR_LoadModels
qboolean VR_WheelEnabled( void ); // vr_weaponwheel
qboolean VR_WheelShow( int hand ); // opens it at the hand; false if the hand or head can't be located
void VR_WheelUpdate( void );     // once a frame: follows the hand
int VR_WheelClose( void );       // closes it: the weapon id picked, 0 = empty hands, -1 = nothing
void VR_WheelTrack( void );      // once a frame: remembers the weapon held
int VR_WheelMiddle( void );      // what a quick press takes: 0 = empty hands (a weapon is held), else the last weapon's id, -1 = none known
void VR_WheelCancel( void );     // closes it without picking
qboolean VR_WheelOpen( void );
int VR_WheelHand( void );        // the hand it's open on
qboolean VR_WheelPlayPoints( XrVector3f points[3] ); // middle, 1 m right and 1 m up of it in the play space
void VR_WheelPlace( const vec3_t center, const vec3_t right_end, const vec3_t up_end ); // those in the world, this frame
void VR_DrawWheel( void );       // from VR_DrawTransparent, depth test off
void VR_WheelInfo( void );       // for vr_info

// vr_reload.c
void VR_ReloadInit( void );        // registers its cvar, from VR_Init
void VR_LoadReloadModels( void );  // with the map, from VR_LoadModels, after the hands
void VR_UpdateReload( const model_t *weapon, const model_t *drawn, qboolean gun_valid, const vec3_t gun_origin, const vec3_t gun_angles,
	qboolean off_valid, const vec3_t off_tracked, const vec3_t head_origin, float head_yaw ); // from VR_UpdateHands, before VR_OffhandWeapon
qboolean VR_ReloadHolding( void ); // the left hand holds ammo, so it leaves the gun alone
int VR_ReloadHandPose( void );     // the left hand's pose while it does
qboolean VR_ManualReload( void );  // vr_manualreload: no reload button, no automatic reload
void VR_ReloadCommand( usercmd_t *cmd ); // from VR_CreateMove: presses reload when the ammo went in, sends the eject
void VR_ReloadEject( void );       // the reload button went down with vr_manualreload: drop the magazine
void VR_AddHeldAmmo( const vec3_t origin, const vec3_t angles ); // after VR_AddHands
// vr_grip.c: where the right hand holds each of Half-Life's weapon models
void VR_GripInit( void ); // cvars and commands, from VR_Init
void VR_LoadGrips( void ); // with the map, from VR_LoadModels
int VR_GripVersion( void ); // changes whenever a grip does
void VR_GripPoint( const model_t *model, const vec3_t point, vec3_t out ); // a model point (forward, left, up) in the hand's axes (forward, right, up) once held
void VR_PlaceWeapon( const model_t *model, const vec3_t origin, const vec3_t angles, vec3_t out_origin, vec3_t out_angles ); // the model's origin and angles (view convention) for a hand there
void VR_GripEdit( const model_t *model, const vec3_t right_origin, const vec3_t right_angles, qboolean left_valid, const vec3_t left_origin, const vec3_t left_angles, float left_squeeze ); // vr_grip_edit, every frame before the weapon is placed
qboolean VR_GripEditing( void ); // the left hand holds the gun to move it (vr_grip_edit)
void VR_GripInfo( const model_t *model ); // for vr_info
void VR_DrawHandMarkers( const qboolean valid[2], const vec3_t origin[2], const vec3_t angles[2] ); // placeholder hands, from VR_DrawTransparent
void VR_SetHandPoint( int hand, float weight ); // a free hand near a button points its finger this much (0..1)
void VR_ReloadInfo( void );        // for vr_info

// vr_climb.c: ladders climbed hand over hand
void VR_ClimbLoadSounds( void );   // the rung sounds, with the map's sounds, from VR_LoadModels
void VR_ClimbInit( void );          // registers its cvar, from VR_Init
void VR_UpdateClimb( const qboolean valid[2], const vec3_t tracked[2], const vec3_t drawn[2], const vec3_t head, float head_yaw, qboolean left_busy ); // from VR_UpdateHands, after both hands are placed
void VR_ClimbCommand( usercmd_t *cmd, float stick ); // from VR_CreateMove: the ladder flags and the climb; stick is the move stick's forward push
void VR_ClimbPaused( usercmd_t *cmd ); // ... instead, while the pause menu is up
qboolean VR_ClimbHolding( int hand ); // the hand grips a ladder
qboolean VR_StartVault( float yaw ); // mantle onto a low obstacle along yaw (world degrees) if there's one; from the right stick's up flick
void VR_ClimbApplied( const float *moved ); // how far pm_shared really moved the box for a climbing command
qboolean VR_Climbing( void );      // a hand grips a ladder, or the player climbs over its top: the climb moves the player
void VR_DrawLadderExits( void );   // glowing pads where letting go of a ladder would put the player, from VR_DrawTransparent
void VR_ClimbInfo( void );         // for vr_info

// vr_haptics.c: every vibration, by preset, so the same kind of thing feels the same
typedef enum
{
	VR_HAP_HOVER = 0,    // pointing moved onto a menu button
	VR_HAP_TICK,         // something is in reach, or let go
	VR_HAP_PRESS,        // a trigger pressed down on a menu button
	VR_HAP_CLICK,        // a button did something
	VR_HAP_TOUCH,        // a finger or the gun pressed a button in the world
	VR_HAP_GRAB,         // took hold of something
	VR_HAP_SNAP,         // something went into place
	VR_HAP_SOFT,         // a gentle pulse (charger ticks)
	VR_HAP_IMPACT,       // the hand ran into a wall
	VR_HAP_KNOCK,        // a hard melee hit
	VR_HAP_RECOIL,       // a light gun's shot
	VR_HAP_RECOIL_HEAVY, // a heavy gun's shot
	VR_HAP_ROCKET,       // the RPG's launch
	VR_HAP_EXPLOSION,    // hold: the ground shakes
	VR_HAP_HUM,          // hold: something running in the hand
	VR_HAP_TENSION,      // hold: a rising load, by level
	VR_HAP_COUNT
} vr_haptic_t;

#define VR_HAPTIC_BOTH 2 // a hand argument for both hands

void VR_HapticsInit( void );   // its cvar and command, from VR_Init
void VR_HapticPlay( int hand, vr_haptic_t preset, float scale ); // a one-shot, scale 1 as tuned
void VR_HapticHold( int hand, vr_haptic_t preset, float level ); // a hold this frame, level 0 to 1; ask every frame
void VR_HapticRecoil( float punch, qboolean twohanded ); // a shot, from VR_UpdateRecoil
void VR_WeaponHaptics( const usercmd_t *cmd ); // from VR_CreateMove: the egon's hum, the gauss's charge
void VR_UpdateHaptics( void ); // once a frame, from VR_PollEvents: plays and stops the holds
void VR_ResetHaptics( void );  // from VR_Shutdown
void VR_HapticsInfo( void );   // for vr_info

// vr_input.c
void VR_HandFingers( int hand, float *trigger, float *squeeze ); // 0 to 1, for the hand poses
void VR_HapticOutput( int hand, float seconds, float amplitude ); // a raw buzz, amplitude 0 to 1; use the presets (VR_HapticPlay) instead
void VR_HapticStop( int hand );
const char *VR_InputName( const char *action ); // what to call the button bound to an action ("use", "jump", "reload", "next", "alt") on the controller in use, for notices
qboolean VR_AutoCrouch( void );  // vr_autocrouch: jumping tucks the legs up

#define VR_LOAD_PROC( name ) VR_LoadProc( VR_GetInstance( ), #name, (PFN_xrVoidFunction *)&p##name )

//
// vr_input.c
//
void VR_RegisterInput( void ); // its cvars and commands, once, from VR_Init
qboolean VR_InitInput( void ); // after the session exists, attaches the action set
void VR_ShutdownInput( void );
void VR_InputProfileChanged( void );
qboolean VR_GetHandPose( int hand, int which, XrTime time, XrSpace base, XrPosef *out ); // hand 0 left 1 right, which 0 grip 1 aim
qboolean VR_DebugHands( float *yaw, float *pitch ); // vr_debug_hands "1 [yaw pitch]": fake hands without controllers, the right one turned by yaw/pitch

#define VR_HAND_LEFT  0
#define VR_HAND_RIGHT 1
#define VR_POSE_GRIP  0
#define VR_POSE_AIM   1

#endif // XASH_OPENXR

#endif // VR_LOCAL_H
