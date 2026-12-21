/*
vr_openxr.c - OpenXR instance and system setup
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
#include "platform/platform.h"
#include "ref_common.h" // refState, the window size
#include "const.h" // kRenderTransTexture
#include "pm_local.h" // PM_CL_TraceLine flags
#include "sound.h" // snd.origin, the listener, for vr_info
#include "mod_local.h" // Mod_StudioExtradata, for the weapon's muzzle
#include "studio.h" // studiohdr_t
#include "cl_tent.h" // CL_AllocDlight, for the flashlight
#if XASH_SDL == 2
#include <SDL.h> // SDL_GL_SetSwapInterval for the desktop mirror window
#endif

#define VR_OPENGL_EXTENSION "XR_KHR_opengl_enable"
#define VR_FRAME_CONTROLLER_EXTENSION "XR_VALVE_frame_controller_interaction" // the Steam Frame controllers' own profile, not in the SDK headers yet

static PFN_xrGetInstanceProcAddr                  pxrGetInstanceProcAddr;
static PFN_xrEnumerateInstanceExtensionProperties pxrEnumerateInstanceExtensionProperties;
static PFN_xrCreateInstance                       pxrCreateInstance;
static PFN_xrDestroyInstance                      pxrDestroyInstance;
static PFN_xrGetInstanceProperties                pxrGetInstanceProperties;
static PFN_xrGetSystem                            pxrGetSystem;
static PFN_xrGetSystemProperties                  pxrGetSystemProperties;
static PFN_xrEnumerateViewConfigurationViews      pxrEnumerateViewConfigurationViews;
static PFN_xrGetOpenGLGraphicsRequirementsKHR     pxrGetOpenGLGraphicsRequirementsKHR;
static PFN_xrCreateSession                        pxrCreateSession;
static PFN_xrDestroySession                       pxrDestroySession;
static PFN_xrEnumerateReferenceSpaces             pxrEnumerateReferenceSpaces;
static PFN_xrCreateReferenceSpace                 pxrCreateReferenceSpace;
static PFN_xrDestroySpace                         pxrDestroySpace;
static PFN_xrPollEvent                            pxrPollEvent;
static PFN_xrEnumerateEnvironmentBlendModes       pxrEnumerateEnvironmentBlendModes;
static PFN_xrBeginSession                         pxrBeginSession;
static PFN_xrEndSession                           pxrEndSession;
static PFN_xrWaitFrame                            pxrWaitFrame;
static PFN_xrBeginFrame                           pxrBeginFrame;
static PFN_xrEndFrame                             pxrEndFrame;
static PFN_xrLocateViews                          pxrLocateViews;
static PFN_xrEnumerateSwapchainFormats            pxrEnumerateSwapchainFormats;
static PFN_xrCreateSwapchain                      pxrCreateSwapchain;
static PFN_xrDestroySwapchain                     pxrDestroySwapchain;
static PFN_xrEnumerateSwapchainImages             pxrEnumerateSwapchainImages;
static PFN_xrAcquireSwapchainImage                pxrAcquireSwapchainImage;
static PFN_xrWaitSwapchainImage                   pxrWaitSwapchainImage;
static PFN_xrReleaseSwapchainImage                pxrReleaseSwapchainImage;

// the few GL entry points the VR layer needs itself, loaded through
// GL_GetProcAddress so the engine doesn't depend on GL headers
#ifndef APIENTRY
#define APIENTRY
#endif
typedef unsigned int vr_GLuint;
typedef unsigned int vr_GLenum;
typedef int          vr_GLint;
typedef unsigned char vr_GLboolean;

#define VR_GL_TEXTURE_2D                0x0DE1
#define VR_GL_SCISSOR_TEST              0x0C11
#define VR_GL_DEPTH_TEST                0x0B71
#define VR_GL_SCISSOR_BOX               0x0C10
#define VR_GL_LINEAR                    0x2601
#define VR_GL_COLOR_BUFFER_BIT          0x4000
#define VR_GL_RGBA8                     0x8058
#define VR_GL_SRGB8_ALPHA8              0x8C43
#define VR_GL_DRAW_FRAMEBUFFER_BINDING  0x8CA6
#define VR_GL_READ_FRAMEBUFFER          0x8CA8
#define VR_GL_DRAW_FRAMEBUFFER          0x8CA9
#define VR_GL_READ_FRAMEBUFFER_BINDING  0x8CAA
#define VR_GL_FRAMEBUFFER_COMPLETE      0x8CD5
#define VR_GL_COLOR_ATTACHMENT0         0x8CE0
#define VR_GL_FRAMEBUFFER_SRGB          0x8DB9
#define VR_GL_FRAMEBUFFER               0x8D40
#define VR_GL_RENDERBUFFER              0x8D41
#define VR_GL_DEPTH24_STENCIL8          0x88F0
#define VR_GL_DEPTH_STENCIL_ATTACHMENT  0x821A
#define VR_GL_ALPHA_TEST                0x0BC0
#define VR_GL_MAX_SAMPLES               0x8D57
#define VR_GL_NEAREST                   0x2600
#define VR_GL_TEXTURE_BINDING_2D        0x8069
#define VR_GL_RGBA                      0x1908
#define VR_GL_UNSIGNED_BYTE             0x1401
#define VR_GL_TEXTURE_MAG_FILTER        0x2800
#define VR_GL_TEXTURE_MIN_FILTER        0x2801
#define VR_GL_TEXTURE_WRAP_S            0x2802
#define VR_GL_TEXTURE_WRAP_T            0x2803
#define VR_GL_CLAMP_TO_EDGE             0x812F
#define VR_GL_ONE                       1
#define VR_GL_ONE_MINUS_SRC_ALPHA       0x0303

static struct
{
	void (APIENTRY *GenFramebuffers)( int n, vr_GLuint *ids );
	void (APIENTRY *DeleteFramebuffers)( int n, const vr_GLuint *ids );
	void (APIENTRY *BindFramebuffer)( vr_GLenum target, vr_GLuint id );
	void (APIENTRY *FramebufferTexture2D)( vr_GLenum target, vr_GLenum attachment, vr_GLenum textarget, vr_GLuint texture, vr_GLint level );
	vr_GLenum (APIENTRY *CheckFramebufferStatus)( vr_GLenum target );
	void (APIENTRY *BlitFramebuffer)( vr_GLint sx0, vr_GLint sy0, vr_GLint sx1, vr_GLint sy1, vr_GLint dx0, vr_GLint dy0, vr_GLint dx1, vr_GLint dy1, unsigned int mask, vr_GLenum filter );
	void (APIENTRY *GetIntegerv)( vr_GLenum pname, vr_GLint *data );
	vr_GLboolean (APIENTRY *IsEnabled)( vr_GLenum cap );
	void (APIENTRY *Enable)( vr_GLenum cap );
	void (APIENTRY *Disable)( vr_GLenum cap );
	void (APIENTRY *GenRenderbuffers)( int n, vr_GLuint *ids );
	void (APIENTRY *DeleteRenderbuffers)( int n, const vr_GLuint *ids );
	void (APIENTRY *BindRenderbuffer)( vr_GLenum target, vr_GLuint id );
	void (APIENTRY *RenderbufferStorage)( vr_GLenum target, vr_GLenum format, int width, int height );
	void (APIENTRY *FramebufferRenderbuffer)( vr_GLenum target, vr_GLenum attachment, vr_GLenum rbtarget, vr_GLuint rb );
	void (APIENTRY *ClearColor)( float r, float g, float b, float a );
	void (APIENTRY *Clear)( unsigned int mask );
	void (APIENTRY *Viewport)( vr_GLint x, vr_GLint y, int width, int height );
	void (APIENTRY *RenderbufferStorageMultisample)( vr_GLenum target, int samples, vr_GLenum format, int width, int height );
	void (APIENTRY *ColorMask)( vr_GLboolean r, vr_GLboolean g, vr_GLboolean b, vr_GLboolean a );
	void (APIENTRY *GenTextures)( int n, vr_GLuint *ids );
	void (APIENTRY *DeleteTextures)( int n, const vr_GLuint *ids );
	void (APIENTRY *BindTexture)( vr_GLenum target, vr_GLuint id );
	void (APIENTRY *TexImage2D)( vr_GLenum target, vr_GLint level, vr_GLint internalformat, int width, int height, vr_GLint border, vr_GLenum format, vr_GLenum type, const void *pixels );
	void (APIENTRY *TexParameteri)( vr_GLenum target, vr_GLenum pname, vr_GLint param );
	void (APIENTRY *CopyTexSubImage2D)( vr_GLenum target, vr_GLint level, vr_GLint xoffset, vr_GLint yoffset, vr_GLint x, vr_GLint y, int width, int height );
	void (APIENTRY *BlendFunc)( vr_GLenum sfactor, vr_GLenum dfactor );
	void (APIENTRY *Scissor)( vr_GLint x, vr_GLint y, int width, int height );
} vrgl;

// a camera the desktop window was drawn from, so the panels (quad layers,
// which never show up in the eye images) can be drawn into it where the
// headset shows them, see VR_DrawMirrorPanel
typedef struct
{
	vec3_t origin, forward, right, up; // in the same space as the points drawn with it
	float  tan[4]; // the window rectangle's edges: tangents left, right, down, up (left and down negative)
	float  rect[4]; // that rectangle in the window: x, y from the top, width, height
	float  near_dist; // points closer than this along forward aren't drawn
} vr_mirror_cam_t;

// what vr.mirror_tex holds
enum
{
	VR_MIRROR_NONE = 0,
	VR_MIRROR_MENU,
	VR_MIRROR_LOADING,
	VR_MIRROR_NOTICE,
};

#define VR_RETRY_SECONDS 5.0 // between attempts to start OpenXR while there's no headset


static const dllfunc_t openxr_loader_funcs[] =
{
	{ "xrGetInstanceProcAddr", (void **)&pxrGetInstanceProcAddr },
};

static dll_info_t openxr_loader_info =
{
#if XASH_WIN32
	.name = "openxr_loader.dll",
#elif XASH_APPLE
	.name = "libopenxr_loader.dylib",
#else
	.name = "libopenxr_loader.so.1",
#endif
	.fcts = openxr_loader_funcs,
	.num_fcts = ARRAYSIZE( openxr_loader_funcs ),
	.crash = false,
};

// one slow frame, see VR_RecordFrame
#define VR_HITCHES 16
typedef struct
{
	double   when; // seconds since the session began
	float    loop; // ms, from one xrWaitFrame to the next
	float    wait; // ms in xrWaitFrame
	float    render; // ms drawing the eyes
	float    submit; // ms in xrEndFrame
	int      transition; // VR_TRANSITION_*
	int      state; // cls.state
	qboolean menu; // the pause menu's panel was up
	char     map[32];
} vr_hitch_t;

static struct
{
	qboolean   initialized;
	qboolean   has_opengl;
	qboolean   has_frame_controller; // XR_VALVE_frame_controller_interaction is enabled
	XrInstance instance;
	XrSystemId system;
	uint32_t   eye_width; // recommended per-eye render size
	uint32_t   eye_height;

	XrSession      session;
	XrSessionState session_state;
	XrSpace        space; // world origin, STAGE when the runtime has it, else LOCAL
	XrReferenceSpaceType space_type;
	XrEnvironmentBlendMode blend_mode;

	// frame loop, only runs between xrBeginSession and xrEndSession
	qboolean running;
	qboolean frame_begun; // xrBeginFrame was called, xrEndFrame is owed
	XrTime   display_time; // predicted display time of the current frame
	XrDuration display_period;
	qboolean should_render;
	qboolean submits_layers; // set once eye images are submitted, see VR_UpdatePacing
	qboolean paced; // xrWaitFrame is the frame limiter right now
	// one color swapchain per eye
	XrSwapchain swapchain[2];
	XrSwapchainImageOpenGLKHR *images[2];
	uint32_t    num_images[2];
	int64_t     swapchain_format;
	vr_GLuint   fbo; // draw target for rendering/copying into swapchain images
	vr_GLuint   depth; // depth+stencil renderbuffer shared by both eyes, stays attached to fbo
	vr_GLuint   msaa_fbo; // with vr_msaa, the eyes are drawn here and resolved into the swapchain image
	vr_GLuint   msaa_color;
	vr_GLuint   msaa_depth;
	int         samples; // 0 = no MSAA
	uint32_t    rec_width, rec_height; // the runtime's recommended eye size, before vr_renderscale
	uint32_t    max_width, max_height; // the runtime's swapchain size limit

	XrView   views[2]; // eye poses and fovs at display_time
	qboolean views_valid;
	qboolean logged_fov;
	qboolean eyes_written; // both eye images were filled this frame

	// room scale: the real head walks away from the player's collision box,
	// the box follows through player movement when the way is clear
	vec3_t   room_gap; // horizontal offset from the box to the head, game units, world axes
	vec3_t   head_prev; // last head center, game units, play space axes
	qboolean head_prev_valid;
	float    fade; // head-in-wall fade, 0..1
	float    head_yaw; // degrees, where the head faces in the play space, for head-relative stick movement
	float    head_pitch; // degrees above level, for swimming where the head looks
	float    feet_z; // the box bottom with stairs smoothed, see VR_UpdateStairs
	float    air_tuck; // ducking in the air lifted the box bottom by this, the view stays put
	int      prev_hull; // last frame's cl.local.usehull, -1 = none
	qboolean feet_valid;
	float    stair_lag_max; // largest smoothing so far, for vr_info
	float    head_height; // the head center above the play space floor, game units (vr_heightoffset included)
	float    duck_lower; // the view is lowered this much while ducked, see VR_UpdateDuckView
	float    ceiling_lower; // ... and this much more to keep the head under a ceiling, see VR_UpdateCeiling
	float    ceiling_z; // the ceiling found over the head this frame, for vr_info
	float    ceiling_prev; // last frame's ceiling_lower

	// hands in the world, this frame: grip position, aim direction.
	// hand_origin is where the hand is drawn, kept out of walls; the
	// controller itself is at hand_tracked (see VR_CollideHand)
	qboolean hand_valid[2];
	vec3_t   hand_tracked[2];
	float    hand_play_yaw[2]; // where the aim points in the play space, degrees, for vr_movedir
	float    hand_pitch[2]; // degrees above level the aim points, for swimming with vr_movedir 1
	qboolean hand_prev_valid[2]; // hand_origin holds last frame's drawn hand
	qboolean hand_separated[2]; // held back by a wall, easing back to the tracked hand
	vec3_t   hand_goal[2]; // last frame's target for the drawn hand (the tracked hand out of the head)
	qboolean hand_blocked[2]; // touching a wall this frame
	qboolean hand_at_head[2]; // pushed out of the player's head this frame
	model_t  *muzzle_model; // the weapon model muzzle_local belongs to
	vec3_t   muzzle_local; // the end of the weapon relative to the hand: forward, right, up
	vec3_t   melee_prev; // last frame's melee point in the body's axes (forward, left, up), for its speed
	qboolean melee_prev_valid;
	qboolean muzzle_measured; // muzzle_local comes from the model's shape
	vec3_t   hand_origin[2];
	vec3_t   hand_angles[2];

	// grip points, see VR_SnapHands
	float    snap_blend[2]; // 0 = the hand where it'd be, 1 = on the grip point
	float    point_weight[2]; // how much a free hand near a button points its finger
	qboolean hand_snapped[2]; // hand_origin and hand_angles were moved this frame...
	vec3_t   hand_unsnapped[2]; // ... from here, put back before next frame's collision
	vec3_t   hand_unsnapped_angles[2]; // ... and turned from the controller's angles

	// the off hand against the weapon in the right hand, see VR_OffhandWeapon
	int      hand_pose[2]; // hands.mdl pose for VR_AddHands, -1 = from the fingers
	const model_t *grab_model; // the weapon model grab_point belongs to
	int      grab_point; // the grab point the left hand holds, -1 = none
	int      grab_near; // the grab point the left hand is reaching for, -1 = none
	qboolean offhand_on_gun; // the left hand was pushed out of the weapon this frame
	qboolean twohanded; // the gun was turned toward the left hand this frame, see VR_TwoHandedAim

	// recoil, see VR_UpdateRecoil: barrel up (degrees), sideways (degrees), back (game units)
	vec3_t   recoil;
	vec3_t   recoil_vel;
	qboolean offhand_prev_valid;
	vec3_t   offhand_prev; // last frame's drawn left hand in the gun's axes

	// the flashlight, see VR_UpdateFlashlight
	qboolean flashlight_on; // lit this frame
	vec3_t   flashlight_spot;

	// the head center in the world, this frame, for the sound listener
	vec3_t   head_origin;
	qboolean head_in_water; // the head center is in water, slime or lava (VR_WaterLevel)
	int      head_water_frame; // host.framecount it was checked in
	vec3_t   head_angles;

	// loading panel: while the game loads, the headset gets only a
	// world-locked quad with the loading screen on it, see VR_UpdateTransition.
	// The pause menu draws into the same swapchain (see VR_CreatePanel)
	XrSwapchain panel_swapchain;
	XrSwapchainImageOpenGLKHR *panel_images;
	uint32_t panel_num_images;
	qboolean panel_valid; // drawn for the current loading
	XrPosef  panel_pose;
	qboolean space_change_pending; // the runtime is moving a reference space (a recenter), see VR_SpaceChanged
	XrTime   space_change_time; // when it takes effect
	int      transition; // VR_TRANSITION_*
	double   transition_time; // when the current phase began
	double   transition_last; // last update, for the fade speed
	int      hold_frames; // frames rendered since loading ended
	float    load_fade; // fade to black before and after loading, 0..1, drawn like the wall fade
	qboolean fadeout_done; // the fade-out before a level change is black, let the load run this frame
	qboolean game_paused; // the session lost focus, the game is paused
	uint32_t frames_panel; // frames submitted with the loading panel

	// the pause menu's panel (vr_menu.c draws it into panel_swapchain), submitted over the eyes
	qboolean menu_drawn; // the menu's image holds this opening's menu

	// the panels on the desktop window, see VR_DrawMirrorPanel
	vr_GLuint       mirror_tex; // a copy of the panel swapchain's latest image
	int             mirror_content; // what it holds, VR_MIRROR_*
	qboolean        mirror_valid; // this frame's eyes set the two below
	vr_mirror_cam_t mirror_cam; // the desktop window's view this frame, in the world
	vec3_t          mirror_menu[4]; // the menu panel's corners in the world: top left, top right, bottom left, bottom right
	vec3_t          mirror_notice[4]; // the notice's, the same way

	// the notice (vr_notify.c), drawn into the middle rows of panel_swapchain
	// while neither the menu nor the loading panel uses it, see VR_DrawNoticePanel
	qboolean notice_drawn; // this frame's image holds it: submit it
	XrPosef  notice_pose; // its center in the play space, low ahead of the head
	float    notice_theta; // radians: where it is around the head, following the head's turns
	double   notice_time; // when it was last placed

	// the menu's laser beams in the world, this frame, per hand, see VR_DrawTransparent
	qboolean beam_valid[2];
	qboolean beam_hit[2]; // ends on the panel
	float    beam_alpha[2]; // 0..1, fades in as the hand points toward the panel
	vec3_t   beam_start[2], beam_end[2];
	qboolean in_eye_pass; // an eye is being drawn right now
	qboolean in_desktop_pass; // the vr_mirror 1 desktop pass is being drawn right now
	vec3_t   desktop_origin; // ...from here
	vec3_t   eye_origin; // ... from here

	uint32_t frames; // frames submitted since the session began
	uint32_t frames_rendered; // ... of which the renderer drew the eyes
	uint32_t frames_copied; // ... of which the eyes got the desktop copy
	double   begin_time;
	double   wait_total; // seconds spent blocked in xrWaitFrame
	double   wait_max;
	qboolean warned_wait; // print a failing xrWaitFrame only once

	// game time steps by display time, see VR_FrameTime
	XrTime   prev_display_time; // last frame's predicted display time, 0 = none
	double   frame_step; // seconds between this frame's display time and the last one's
	qboolean frame_step_valid; // ... set by this frame's xrWaitFrame
	double   step_jitter_total; // how far the wall clock's step was from frame_step, summed
	double   step_jitter_max;
	uint32_t step_frames; // frames those two cover

	// slow frames, see VR_RecordFrame: this loop's timings, and a fixed ring
	// of the frames that took over 1.5 display periods (no allocation, no I/O)
	double   loop_start; // when this loop's xrWaitFrame started, 0 = none yet
	double   wait_time; // this loop: seconds in xrWaitFrame
	double   render_time; // ... drawing the eyes
	double   submit_time; // ... in xrEndFrame
	double   loop_total; // summed over the paced loops, for the averages in the frame stats
	double   render_total;
	double   submit_total;
	double   loopwait_total;
	uint32_t loop_frames;
	vr_hitch_t hitches[VR_HITCHES];
	uint32_t hitch_count; // since the session began, the ring keeps the last VR_HITCHES
} vr;

// Half-Life units are close to inches: the player is 72 units tall and
// his eyes are 64 units above his feet
// VR builds are VR only: without a session the window shows the waiting
// screen, and VR_Start tries again every VR_RETRY_SECONDS. Kept outside
// vr, which VR_Shutdown clears.
static qboolean vr_registered; // VR_Init ran: cvars and commands exist, starting may be retried
static double   vr_retry_time; // Platform_DoubleTime of the next VR_Start
static qboolean vr_lost; // a running session went away: the game waits paused for the headset
static qboolean vr_desktop_input; // -dev: keyboard, mouse and gamepad still work (VR_BlocksDesktopInput)

static CVAR_DEFINE_AUTO( vr_worldscale, "39.37", FCVAR_ARCHIVE, "game units per real metre for head tracking" );
static CVAR_DEFINE_AUTO( vr_heightoffset, "0", FCVAR_ARCHIVE, "metres added to the tracked head height (seated play, SteamVR null driver which sits on the floor)" );
static CVAR_DEFINE_AUTO( vr_mirror, "0", FCVAR_ARCHIVE, "desktop window in VR: 0 = copy of the left eye (fast), 1 = full desktop render (third world pass, for streaming)" );
static CVAR_DEFINE_AUTO( vr_roomscale, "1", FCVAR_ARCHIVE, "walking in the real room moves the player" );
static CVAR_DEFINE_AUTO( vr_renderscale, "1.0", FCVAR_ARCHIVE, "eye resolution relative to what the headset recommends, 0.5 to 2" );
static CVAR_DEFINE_AUTO( vr_msaa, "4", FCVAR_ARCHIVE, "multisample anti-aliasing samples for the eyes, 0 = off" );
static CVAR_DEFINE_AUTO( vr_handweapon, "1", FCVAR_ARCHIVE, "the weapon follows the right hand instead of the camera" );
static CVAR_DEFINE_AUTO( vr_handpitch, "15", FCVAR_ARCHIVE, "degrees the hands and the held weapon (and so the aim of shots) are tipped forward from the controller's aim pose; negative tips them back" );
static CVAR_DEFINE_AUTO( vr_debug_headmove, "0 0", 0, "developer: move the tracked head by \"forward left\" metres in the play space, to test room scale without a headset" );
static CVAR_DEFINE_AUTO( vr_crouchheight, "1.2", FCVAR_ARCHIVE, "the player ducks when the real head is lower than this many metres (after vr_heightoffset); 0 = no physical crouching" );
static CVAR_DEFINE_AUTO( vr_stairsmooth, "1", FCVAR_ARCHIVE, "smooth the view up and down stairs and steps instead of popping" );
static CVAR_DEFINE_AUTO( vr_hidearms, "1", FCVAR_ARCHIVE, "leave out the arms built into Half-Life's weapon models while the weapon is in the hand" );
static CVAR_DEFINE_AUTO( vr_pinweapon, "1", FCVAR_ARCHIVE, "keep the weapon still in the hand while its animations play (reloads, draws); read by the client's studio renderer" );
static CVAR_DEFINE_AUTO( vr_twosided, "1", FCVAR_ARCHIVE, "draw the weapon in the hand without back-face culling, so faces Half-Life left out of the model show the far side instead of a hole" );
static int VR_ViewmodelFlags( void );
static CVAR_DEFINE_AUTO( vr_handcollide, "1", FCVAR_ARCHIVE, "hands and the weapon stop at walls instead of going through them" );
static CVAR_DEFINE_AUTO( vr_weaponcollide, "1", FCVAR_ARCHIVE, "the off hand touches the weapon in the other hand instead of going through it (our VR weapon models)" );
static CVAR_DEFINE_AUTO( vr_grab_needgrip, "1", FCVAR_ARCHIVE, "the off hand takes hold of a weapon's grab point only while squeezing grip; 0 = as soon as it's close" );
static CVAR_DEFINE_AUTO( vr_recoil, "1", FCVAR_ARCHIVE, "how hard shots kick the gun hand: 1 = Half-Life's punch per weapon, 0 = no kick" );
// Touching the world (hlsdk's CBasePlayer::VR_TouchWorld): each hand's
// touch point relative to the player origin and what the hands can do, for
// the game DLL in this process, like vr_aim_*. Only the values are used
// (written every frame, no strings made), the strings stay "0".
static CVAR_DEFINE_AUTO( vr_touchbuttons, "1", FCVAR_ARCHIVE, "press buttons by touching them with a finger or the gun, pull levers, turn wheels, pick up items and push or drag crates with a free hand, and look into retinal scanners" );
static CVAR_DEFINE_AUTO( vr_touch_lx, "0", 0, "internal: the left hand's touch point relative to the player origin (value only, set by the engine)" );
static CVAR_DEFINE_AUTO( vr_touch_ly, "0", 0, "internal: see vr_touch_lx" );
static CVAR_DEFINE_AUTO( vr_touch_lz, "0", 0, "internal: see vr_touch_lx" );
static CVAR_DEFINE_AUTO( vr_touch_rx, "0", 0, "internal: the right hand's touch point (the fingertip, or the gun's muzzle) relative to the player origin (value only, set by the engine)" );
static CVAR_DEFINE_AUTO( vr_touch_ry, "0", 0, "internal: see vr_touch_rx" );
static CVAR_DEFINE_AUTO( vr_touch_rz, "0", 0, "internal: see vr_touch_rx" );
static CVAR_DEFINE_AUTO( vr_reach_lx, "0", 0, "internal: the left touch point where the controller is (not kept out of walls or crates), relative to the player origin, for pushing and dragging crates (value only, set by the engine, valid with vr_touch_flags 1)" );
static CVAR_DEFINE_AUTO( vr_reach_ly, "0", 0, "internal: see vr_reach_lx" );
static CVAR_DEFINE_AUTO( vr_reach_lz, "0", 0, "internal: see vr_reach_lx" );
static CVAR_DEFINE_AUTO( vr_reach_rx, "0", 0, "internal: the right touch point where the controller is (valid with vr_touch_flags 2), see vr_reach_lx" );
static CVAR_DEFINE_AUTO( vr_reach_ry, "0", 0, "internal: see vr_reach_lx" );
static CVAR_DEFINE_AUTO( vr_reach_rz, "0", 0, "internal: see vr_reach_lx" );
static CVAR_DEFINE_AUTO( vr_reach_lpitch, "0", 0, "internal: the left controller's aim angles, for small wheels turned by the wrist (value only, set by the engine, valid with vr_touch_flags 256)" );
static CVAR_DEFINE_AUTO( vr_reach_lyaw, "0", 0, "internal: see vr_reach_lpitch" );
static CVAR_DEFINE_AUTO( vr_reach_lroll, "0", 0, "internal: see vr_reach_lpitch" );
static CVAR_DEFINE_AUTO( vr_reach_rpitch, "0", 0, "internal: the right controller's aim angles, see vr_reach_lpitch" );
static CVAR_DEFINE_AUTO( vr_reach_ryaw, "0", 0, "internal: see vr_reach_lpitch" );
static CVAR_DEFINE_AUTO( vr_reach_rroll, "0", 0, "internal: see vr_reach_lpitch" );
static CVAR_DEFINE_AUTO( vr_touch_flags, "0", 0, "internal: 1/2 = the left/right touch point is valid, 4/8 = the left/right hand is free and grips, 16/32 = the left/right hand is free, 64 = the vr_melee_* point is valid, 128 = the vr_head_* values are valid, 256 = the vr_reach_*pitch/yaw/roll values are valid (value only, set by the engine)" );
static CVAR_DEFINE_AUTO( vr_touch_haptic, "0", 0, "internal: the game adds 1/2 for a buzz in the left/right hand when a touch pressed something, 4/8 for a soft pulse (a charger charging), 16/32 for a hard knock (a melee hit); taken and zeroed every frame (value only)" );
// Grip points (hlsdk's VR_PublishSnaps): a hand holding a lever or wheel is
// drawn on it, and how it's turned: the grip relative to the player
// origin, the hand's forward and up. A free hand near a button points its
// finger by a weight. Written by the game every server frame, values only.
static CVAR_DEFINE_AUTO( vr_touchsnap, "1", FCVAR_ARCHIVE, "a hand holding a lever or wheel is drawn on its handle in a set pose, and a free hand near a button points its finger" );
static CVAR_DEFINE_AUTO( vr_snap_flags, "0", 0, "internal: 4/8 = the left/right hand holds a lever or wheel: it goes to vr_snap_l*/r* (grip), facing vr_snap_*f* with up vr_snap_*u*; 1/2 = the left/right hand is near a button and points its finger by vr_snap_lw/rw (value only, set by the game)" );
static CVAR_DEFINE_AUTO( vr_pick_target, "0", 0, "internal: entity index of the pickup a free hand is locked on to (value only, set by the game; 0 = none)" );
static CVAR_DEFINE_AUTO( vr_pickoutline, "1", FCVAR_ARCHIVE, "draw a glowing outline on the pickup a hand is locked on to" );
static CVAR_DEFINE_AUTO( vr_snap_lw, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_rw, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_lx, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_ly, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_lz, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_lfx, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_lfy, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_lfz, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_lux, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_luy, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_luz, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_rx, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_ry, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_rz, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_rfx, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_rfy, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_rfz, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_rux, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_ruy, "0", 0, "internal: see vr_snap_flags" );
static CVAR_DEFINE_AUTO( vr_snap_ruz, "0", 0, "internal: see vr_snap_flags" );
// The head center relative to the player origin and where it looks, for
// retinal scanners (hlsdk's CBasePlayer::VR_ScanRetina).
static CVAR_DEFINE_AUTO( vr_head_x, "0", 0, "internal: the head center relative to the player origin (value only, set by the engine)" );
static CVAR_DEFINE_AUTO( vr_head_y, "0", 0, "internal: see vr_head_x" );
static CVAR_DEFINE_AUTO( vr_head_z, "0", 0, "internal: see vr_head_x" );
static CVAR_DEFINE_AUTO( vr_head_fx, "0", 0, "internal: the head's forward, a unit vector (value only, set by the engine)" );
static CVAR_DEFINE_AUTO( vr_head_fy, "0", 0, "internal: see vr_head_fx" );
static CVAR_DEFINE_AUTO( vr_head_fz, "0", 0, "internal: see vr_head_fx" );
// Physical melee (hlsdk's CCrowbar::VR_Melee): where the end of the held
// weapon really is, from the controller rather than the drawn hand.
static CVAR_DEFINE_AUTO( vr_melee, "1", FCVAR_ARCHIVE, "the crowbar hits what it's swung into; 0 = the trigger swings it as in the original game" );
static CVAR_DEFINE_AUTO( vr_melee_speed, "2", FCVAR_ARCHIVE, "how fast, in metres a second, the crowbar's head has to move to hit" );
static CVAR_DEFINE_AUTO( vr_melee_reach, "8", FCVAR_ARCHIVE, "how far, in game units, the crowbar reaches past itself to hit a monster (it still has to see it)" );
static CVAR_DEFINE_AUTO( vr_melee_x, "0", 0, "internal: the end of the held weapon where the controller holds it (not kept out of walls), relative to the player origin (value only, set by the engine)" );
static CVAR_DEFINE_AUTO( vr_melee_y, "0", 0, "internal: see vr_melee_x" );
static CVAR_DEFINE_AUTO( vr_melee_z, "0", 0, "internal: see vr_melee_x" );
static CVAR_DEFINE_AUTO( vr_melee_v, "0", 0, "internal: how fast the melee point moves in the play space, metres a second (turning and moving the player don't count; value only, set by the engine)" );
static CVAR_DEFINE_AUTO( vr_recoil_pending, "0", 0, "internal: degrees of punch the client's weapon events added since the last frame; only the value is used, the string isn't kept up to date" );
static CVAR_DEFINE_AUTO( vr_twohanded, "1", FCVAR_ARCHIVE, "while the off hand holds a weapon's grab point, the weapon aims along the line between the hands" );
static CVAR_DEFINE_AUTO( vr_debug_handlift, "0 0", 0, "developer: with vr_debug_hands, raise the fake hands by \"left right\" metres (and push both forward by a third value), to test climbing without controllers" );
static CVAR_DEFINE_AUTO( vr_debug_offhand, "", 0, "developer: with vr_debug_hands, put the left hand at \"forward right up\" game units from the right hand, in the gun's axes" );
static CVAR_DEFINE_AUTO( vr_weapon_length, "12", FCVAR_ARCHIVE, "for weapon models without a muzzle point that aren't in the built-in table: how far they reach past the hand along the aim, game units" );
static CVAR_DEFINE_AUTO( vr_loadfade, "0.5", FCVAR_ARCHIVE, "seconds the view takes to fade in after loading, 0 = no fade" );
static CVAR_DEFINE_AUTO( vr_displaytime, "1", FCVAR_ARCHIVE, "game time steps by the headset's display times (even motion), 0 = by the wall clock after xrWaitFrame returns" );
static CVAR_DEFINE_AUTO( vr_levelfade, "0.4", FCVAR_ARCHIVE, "seconds the view takes to fade out before a level change (the game keeps running meanwhile), 0 = cut straight to the loading panel" );
static CVAR_DEFINE_AUTO( vr_debug_unfocused, "0", 0, "developer: act as if the headset lost focus (headset off, system menu open), to test pausing without a headset" );

// stair smoothing, see VR_UpdateStairs
#define VR_STAIR_RATE 12.0f // how fast the view catches up, 1/s (~13 units behind running up stairs at 4 m/s)
#define VR_STEP_MAX 18.0f // never more than a step behind (player movement's step height)
#define VR_STEP_SNAP 24.0f // a bigger jump in height is a teleport or respawn, follow it at once
#define VR_TUCK_RATE 4.0f // how fast the view lets go of a mid-air duck, 1/s (about half of it in a normal jump)

// ducking, see VR_UpdateDuckView
#define VR_DUCK_EYE 30.0f // the game's ducked eye height above the feet: duck hull bottom 18 + view offset 12
#define VR_DUCK_EYE_STAND 64.0f // standing: hull bottom 36 + view offset 28; vr_calibrate maps the head here
#define VR_DUCK_RATE 10.0f // how fast the view lowers and rises, 1/s
#define VR_CEILING_CLEAR 4.0f // game units the head center stays below a ceiling (the near plane's top reaches about 3)
#define VR_CEILING_SPREAD 4.0f // the ceiling is also looked for this far around the head, for edges over it
#define VR_CEILING_LOOK 96.0f // and this far up from the box's eyes

// hand collision, see VR_CollideHand
#define VR_HAND_RADIUS 1.5f // game units (~4 cm) kept between a hand and a surface
#define VR_HAND_RESET 12.0f // drawn and tracked hand further apart (~30 cm): start over from the eyes
#define VR_HAND_EASE 20.0f // how fast a freed hand catches up, 1/s
#define VR_OFFHAND_RADIUS 1.5f // game units (~4 cm): the off hand's palm against the weapon
#define VR_GRAB_BREAK 6.0f // game units (~15 cm) past the snap radius: the controller pulls the hand off a grab point
#define VR_GRAB_HOLD 0.6f // grip squeezed this far takes hold of a grab point
#define VR_GRAB_LET_GO 0.4f // ... and below this lets go
#define VR_BARREL_MARGIN 2.0f // kept between the muzzle and a wall
#define VR_HEAD_RADIUS_GUN 7.0f // the weapon stays this far from the head center (~18 cm, room for the barrel's thickness)
#define VR_HEAD_RADIUS_HAND 4.0f // an empty hand (~10 cm)
#define VR_GUN_REAR 4.0f // the weapon reaches this far behind the grip, for the head check

// loading transitions, see VR_UpdateTransition
#define VR_TRANSITION_NONE    0 // playing, the eyes are submitted
#define VR_TRANSITION_LOADING 1 // the game is loading, only the panel is submitted
#define VR_TRANSITION_HOLD    2 // loaded, the panel stays until the first frames run smoothly
#define VR_TRANSITION_FADEIN  3 // the eyes are back, fading in from black
#define VR_TRANSITION_FADEOUT 4 // a level change is held back while the eyes fade to black

#define VR_PANEL_WIDTH  1280 // loading panel image, 16:9 like most desktop windows
#define VR_PANEL_HEIGHT VR_MENU_HEIGHT // 704: the menu shares its swapchain, see VR_CreatePanel
#define VR_PANEL_METRES 1.6f // panel width in the room
#define VR_PANEL_DISTANCE 2.0f // in front of the head
// the notice uses the panel image's middle VR_NOTICE_HEIGHT rows: centered,
// so its rectangle is the same whether a runtime counts rows from the top
// or from the bottom of a GL image
#define VR_NOTICE_Y ( ( VR_PANEL_HEIGHT - VR_NOTICE_HEIGHT ) / 2 )
#define VR_NOTICE_V_BOTTOM ( (float)VR_NOTICE_Y / VR_PANEL_HEIGHT )
#define VR_NOTICE_V_TOP ( (float)( VR_NOTICE_Y + VR_NOTICE_HEIGHT ) / VR_PANEL_HEIGHT )
#define VR_NOTICE_FOLLOW 3.0f // how fast the notice turns after the head, per second (exponential)
#define VR_PANEL_TEXT 0.5f // LOADING image width, part of the panel's width
#define VR_HOLD_FRAMES 5 // after loading, rendered frames before the world is shown...
#define VR_HOLD_TIME 0.25 // ... and seconds, so the first hitches stay hidden
#define VR_HOLD_SETTLE_MAX 3.0 // at most this many seconds of holding for the menu scene to settle (VR_MainMenuSettling), in case server time stalls

// the player's collision box never follows the head more than this per
// movement command, a lost tracking frame can't throw him across the room
#define VR_ROOM_MAX_STEP 16.0f

static const char *VR_SessionStateString( XrSessionState state )
{
	switch( state )
	{
#define VR_STATE_CASE( name, value ) case name: return #name;
	XR_LIST_ENUM_XrSessionState( VR_STATE_CASE )
#undef VR_STATE_CASE
	default: return "unknown";
	}
}

// works without an instance, unlike xrResultToString
const char *VR_ResultString( XrResult result )
{
	static char buf[64];

	switch( result )
	{
#define VR_RESULT_CASE( name, value ) case name: return #name;
	XR_LIST_ENUM_XrResult( VR_RESULT_CASE )
#undef VR_RESULT_CASE
	default: break;
	}

	Q_snprintf( buf, sizeof( buf ), "XrResult %d", (int)result );
	return buf;
}

qboolean VR_LoadProc( XrInstance instance, const char *name, PFN_xrVoidFunction *func )
{
	XrResult result = pxrGetInstanceProcAddr( instance, name, func );

	if( XR_FAILED( result ) || !*func )
	{
		Con_Printf( S_ERROR "VR: can't get %s: %s\n", name, VR_ResultString( result ));
		return false;
	}

	return true;
}

#define VR_GET_PROC( instance, name ) VR_LoadProc(( instance ), #name, (PFN_xrVoidFunction *)&p##name )

static qboolean VR_HasExtension( const char *name )
{
	XrExtensionProperties *props;
	uint32_t count = 0, i;
	qboolean found = false;

	if( XR_FAILED( pxrEnumerateInstanceExtensionProperties( NULL, 0, &count, NULL )) || !count )
		return false;

	props = Mem_Calloc( host.mempool, sizeof( *props ) * count );
	for( i = 0; i < count; i++ )
		props[i].type = XR_TYPE_EXTENSION_PROPERTIES;

	if( XR_SUCCEEDED( pxrEnumerateInstanceExtensionProperties( NULL, count, &count, props )))
	{
		for( i = 0; i < count; i++ )
		{
			if( !Q_strcmp( props[i].extensionName, name ))
			{
				found = true;
				break;
			}
		}
	}

	Mem_Free( props );
	return found;
}

static qboolean VR_CreateInstance( void )
{
	XrInstanceCreateInfo info = { XR_TYPE_INSTANCE_CREATE_INFO };
	XrInstanceProperties props = { XR_TYPE_INSTANCE_PROPERTIES };
	const char *extensions[2];
	uint32_t num_extensions = 0;
	XrResult result;

	if( !VR_GET_PROC( XR_NULL_HANDLE, xrEnumerateInstanceExtensionProperties )
		|| !VR_GET_PROC( XR_NULL_HANDLE, xrCreateInstance ))
		return false;

	vr.has_opengl = VR_HasExtension( VR_OPENGL_EXTENSION );
	if( !vr.has_opengl )
	{
		// without it there is no way to hand our GL frames to the runtime
		Con_Printf( S_ERROR "VR: OpenXR runtime does not support %s\n", VR_OPENGL_EXTENSION );
		return false;
	}

	extensions[num_extensions++] = VR_OPENGL_EXTENSION;

	// SteamVR's profile for the Steam Frame controllers (right A/B/X/Y, menu
	// and bumper, left d-pad and view); without it SteamVR maps the other
	// profiles' bindings onto them
	vr.has_frame_controller = VR_HasExtension( VR_FRAME_CONTROLLER_EXTENSION );
	if( vr.has_frame_controller )
		extensions[num_extensions++] = VR_FRAME_CONTROLLER_EXTENSION;

	Q_strncpy( info.applicationInfo.applicationName, "Half-Life: Convergence", sizeof( info.applicationInfo.applicationName ));
	info.applicationInfo.applicationVersion = 1;
	Q_strncpy( info.applicationInfo.engineName, XASH_ENGINE_NAME, sizeof( info.applicationInfo.engineName ));
	info.applicationInfo.engineVersion = 1;
	info.applicationInfo.apiVersion = XR_API_VERSION_1_0; // widest runtime support, we need nothing from 1.1 yet
	info.enabledExtensionCount = num_extensions;
	info.enabledExtensionNames = extensions;

	result = pxrCreateInstance( &info, &vr.instance );
	if( XR_FAILED( result ))
	{
		vr.instance = XR_NULL_HANDLE;
		Con_Printf( S_ERROR "VR: xrCreateInstance failed: %s\n", VR_ResultString( result ));
		if( result == XR_ERROR_RUNTIME_FAILURE )
			Con_Printf( "VR: SteamVR reports this when no headset is connected\n" );
		return false;
	}

	if( !VR_GET_PROC( vr.instance, xrDestroyInstance )
		|| !VR_GET_PROC( vr.instance, xrGetInstanceProperties )
		|| !VR_GET_PROC( vr.instance, xrGetSystem )
		|| !VR_GET_PROC( vr.instance, xrGetSystemProperties )
		|| !VR_GET_PROC( vr.instance, xrEnumerateViewConfigurationViews )
		|| !VR_GET_PROC( vr.instance, xrGetOpenGLGraphicsRequirementsKHR )
		|| !VR_GET_PROC( vr.instance, xrCreateSession )
		|| !VR_GET_PROC( vr.instance, xrDestroySession )
		|| !VR_GET_PROC( vr.instance, xrEnumerateReferenceSpaces )
		|| !VR_GET_PROC( vr.instance, xrCreateReferenceSpace )
		|| !VR_GET_PROC( vr.instance, xrDestroySpace )
		|| !VR_GET_PROC( vr.instance, xrPollEvent )
		|| !VR_GET_PROC( vr.instance, xrEnumerateEnvironmentBlendModes )
		|| !VR_GET_PROC( vr.instance, xrBeginSession )
		|| !VR_GET_PROC( vr.instance, xrEndSession )
		|| !VR_GET_PROC( vr.instance, xrWaitFrame )
		|| !VR_GET_PROC( vr.instance, xrBeginFrame )
		|| !VR_GET_PROC( vr.instance, xrEndFrame )
		|| !VR_GET_PROC( vr.instance, xrLocateViews )
		|| !VR_GET_PROC( vr.instance, xrEnumerateSwapchainFormats )
		|| !VR_GET_PROC( vr.instance, xrCreateSwapchain )
		|| !VR_GET_PROC( vr.instance, xrDestroySwapchain )
		|| !VR_GET_PROC( vr.instance, xrEnumerateSwapchainImages )
		|| !VR_GET_PROC( vr.instance, xrAcquireSwapchainImage )
		|| !VR_GET_PROC( vr.instance, xrWaitSwapchainImage )
		|| !VR_GET_PROC( vr.instance, xrReleaseSwapchainImage ))
		return false;

	if( XR_SUCCEEDED( pxrGetInstanceProperties( vr.instance, &props )))
	{
		Con_Printf( "VR: OpenXR runtime: %s %u.%u.%u\n", props.runtimeName,
			XR_VERSION_MAJOR( props.runtimeVersion ),
			XR_VERSION_MINOR( props.runtimeVersion ),
			XR_VERSION_PATCH( props.runtimeVersion ));
	}

	return true;
}

static qboolean VR_GetSystem( void )
{
	XrSystemGetInfo info = { XR_TYPE_SYSTEM_GET_INFO };
	XrSystemProperties props = { XR_TYPE_SYSTEM_PROPERTIES };
	XrViewConfigurationView views[2];
	uint32_t count = 0;
	XrResult result;

	info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	result = pxrGetSystem( vr.instance, &info, &vr.system );

	if( result == XR_ERROR_FORM_FACTOR_UNAVAILABLE )
	{
		Con_Printf( S_WARN "VR: no headset available, is it connected and is SteamVR running?\n" );
		return false;
	}
	else if( XR_FAILED( result ))
	{
		Con_Printf( S_ERROR "VR: xrGetSystem failed: %s\n", VR_ResultString( result ));
		return false;
	}

	if( XR_SUCCEEDED( pxrGetSystemProperties( vr.instance, vr.system, &props )))
	{
		Con_Printf( "VR: headset: %s (max swapchain %ux%u, %u layers)\n", props.systemName,
			props.graphicsProperties.maxSwapchainImageWidth,
			props.graphicsProperties.maxSwapchainImageHeight,
			props.graphicsProperties.maxLayerCount );
		vr.max_width = props.graphicsProperties.maxSwapchainImageWidth;
		vr.max_height = props.graphicsProperties.maxSwapchainImageHeight;
	}

	if( !vr.max_width || !vr.max_height )
		vr.max_width = vr.max_height = 4096;

	views[0].type = views[1].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
	views[0].next = views[1].next = NULL;

	result = pxrEnumerateViewConfigurationViews( vr.instance, vr.system,
		XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, ARRAYSIZE( views ), &count, views );

	if( XR_FAILED( result ) || count != 2 )
	{
		Con_Printf( S_ERROR "VR: headset has no stereo view configuration: %s\n", VR_ResultString( result ));
		return false;
	}

	vr.rec_width = vr.eye_width = views[0].recommendedImageRectWidth;
	vr.rec_height = vr.eye_height = views[0].recommendedImageRectHeight;
	Con_Printf( "VR: recommended eye size %ux%u\n", vr.eye_width, vr.eye_height );

	{
		// runtimes list blend modes in their preferred order, a VR headset
		// gives OPAQUE first; xrEndFrame needs a valid one even with no layers
		XrEnvironmentBlendMode modes[8];
		uint32_t num_modes = 0;

		vr.blend_mode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
		if( XR_SUCCEEDED( pxrEnumerateEnvironmentBlendModes( vr.instance, vr.system,
			XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, ARRAYSIZE( modes ), &num_modes, modes )) && num_modes > 0 )
			vr.blend_mode = modes[0];
	}

	return true;
}

static qboolean VR_CreateSession( void )
{
	XrGraphicsRequirementsOpenGLKHR reqs = { XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR };
	XrSessionCreateInfo info = { XR_TYPE_SESSION_CREATE_INFO };
	XrResult result;

	// the runtime refuses to create a session before this is called
	result = pxrGetOpenGLGraphicsRequirementsKHR( vr.instance, vr.system, &reqs );
	if( XR_FAILED( result ))
	{
		Con_Printf( S_ERROR "VR: xrGetOpenGLGraphicsRequirementsKHR failed: %s\n", VR_ResultString( result ));
		return false;
	}

	Con_Reportf( "VR: runtime wants OpenGL %u.%u to %u.%u\n",
		XR_VERSION_MAJOR( reqs.minApiVersionSupported ), XR_VERSION_MINOR( reqs.minApiVersionSupported ),
		XR_VERSION_MAJOR( reqs.maxApiVersionSupported ), XR_VERSION_MINOR( reqs.maxApiVersionSupported ));

#if XASH_WIN32
	{
		// VID_Init has made the engine's GL context current on this thread,
		// it lives until R_Shutdown, which runs after VR_Shutdown
		XrGraphicsBindingOpenGLWin32KHR binding = { XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR };

		binding.hDC = wglGetCurrentDC();
		binding.hGLRC = wglGetCurrentContext();

		if( !binding.hDC || !binding.hGLRC )
		{
			Con_Printf( S_ERROR "VR: no current OpenGL context, VR needs the GL renderer\n" );
			return false;
		}

		info.next = &binding;
		info.systemId = vr.system;
		result = pxrCreateSession( vr.instance, &info, &vr.session );
	}
#else
	Con_Printf( S_ERROR "VR: OpenGL session binding is only implemented for Windows yet\n" );
	return false;
#endif

	if( XR_FAILED( result ))
	{
		vr.session = XR_NULL_HANDLE;
		Con_Printf( S_ERROR "VR: xrCreateSession failed: %s\n", VR_ResultString( result ));
		return false;
	}

	vr.session_state = XR_SESSION_STATE_UNKNOWN;
	return true;
}

static qboolean VR_CreateSpace( void )
{
	XrReferenceSpaceCreateInfo info = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
	XrReferenceSpaceType types[8];
	uint32_t count = 0, i;
	XrResult result;

	// STAGE has its origin on the floor in the middle of the play area,
	// which is what room scale wants; LOCAL (origin at the starting head
	// position) is the fallback every runtime must have
	vr.space_type = XR_REFERENCE_SPACE_TYPE_LOCAL;
	if( XR_SUCCEEDED( pxrEnumerateReferenceSpaces( vr.session, ARRAYSIZE( types ), &count, types )))
	{
		for( i = 0; i < count; i++ )
		{
			if( types[i] == XR_REFERENCE_SPACE_TYPE_STAGE )
				vr.space_type = XR_REFERENCE_SPACE_TYPE_STAGE;
		}
	}

	info.referenceSpaceType = vr.space_type;
	info.poseInReferenceSpace.orientation.w = 1.0f; // identity

	result = pxrCreateReferenceSpace( vr.session, &info, &vr.space );
	if( XR_FAILED( result ))
	{
		vr.space = XR_NULL_HANDLE;
		Con_Printf( S_ERROR "VR: xrCreateReferenceSpace failed: %s\n", VR_ResultString( result ));
		return false;
	}

	Con_Printf( "VR: session created, %s reference space\n",
		vr.space_type == XR_REFERENCE_SPACE_TYPE_STAGE ? "STAGE" : "LOCAL" );
	return true;
}

static qboolean VR_LoadGL( void )
{
	static const struct { const char *name; void **func; } funcs[] =
	{
		{ "glGenFramebuffers", (void **)&vrgl.GenFramebuffers },
		{ "glDeleteFramebuffers", (void **)&vrgl.DeleteFramebuffers },
		{ "glBindFramebuffer", (void **)&vrgl.BindFramebuffer },
		{ "glFramebufferTexture2D", (void **)&vrgl.FramebufferTexture2D },
		{ "glCheckFramebufferStatus", (void **)&vrgl.CheckFramebufferStatus },
		{ "glBlitFramebuffer", (void **)&vrgl.BlitFramebuffer },
		{ "glGetIntegerv", (void **)&vrgl.GetIntegerv },
		{ "glIsEnabled", (void **)&vrgl.IsEnabled },
		{ "glEnable", (void **)&vrgl.Enable },
		{ "glDisable", (void **)&vrgl.Disable },
		{ "glGenRenderbuffers", (void **)&vrgl.GenRenderbuffers },
		{ "glDeleteRenderbuffers", (void **)&vrgl.DeleteRenderbuffers },
		{ "glBindRenderbuffer", (void **)&vrgl.BindRenderbuffer },
		{ "glRenderbufferStorage", (void **)&vrgl.RenderbufferStorage },
		{ "glFramebufferRenderbuffer", (void **)&vrgl.FramebufferRenderbuffer },
		{ "glClearColor", (void **)&vrgl.ClearColor },
		{ "glClear", (void **)&vrgl.Clear },
		{ "glViewport", (void **)&vrgl.Viewport },
		{ "glRenderbufferStorageMultisample", (void **)&vrgl.RenderbufferStorageMultisample },
		{ "glColorMask", (void **)&vrgl.ColorMask },
		{ "glGenTextures", (void **)&vrgl.GenTextures },
		{ "glDeleteTextures", (void **)&vrgl.DeleteTextures },
		{ "glBindTexture", (void **)&vrgl.BindTexture },
		{ "glTexImage2D", (void **)&vrgl.TexImage2D },
		{ "glTexParameteri", (void **)&vrgl.TexParameteri },
		{ "glCopyTexSubImage2D", (void **)&vrgl.CopyTexSubImage2D },
		{ "glBlendFunc", (void **)&vrgl.BlendFunc },
		{ "glScissor", (void **)&vrgl.Scissor },
	};
	size_t i;

	for( i = 0; i < ARRAYSIZE( funcs ); i++ )
	{
		*funcs[i].func = GL_GetProcAddress( funcs[i].name );
		if( !*funcs[i].func )
		{
			Con_Printf( S_ERROR "VR: OpenGL function %s is missing\n", funcs[i].name );
			return false;
		}
	}

	return true;
}

static int64_t VR_PickSwapchainFormat( void )
{
	// the engine draws gamma-encoded colors without GL_FRAMEBUFFER_SRGB, so
	// an sRGB swapchain stores them as-is and the runtime decodes them right
	static const int64_t wanted[] = { VR_GL_SRGB8_ALPHA8, VR_GL_RGBA8 };
	int64_t formats[64];
	uint32_t count = 0, i, j;

	if( XR_FAILED( pxrEnumerateSwapchainFormats( vr.session, ARRAYSIZE( formats ), &count, formats )))
		return 0;

	for( j = 0; j < ARRAYSIZE( wanted ); j++ )
	{
		for( i = 0; i < count; i++ )
		{
			if( formats[i] == wanted[j] )
				return wanted[j];
		}
	}

	return 0;
}

static vr_GLuint VR_CreateRenderbuffer( vr_GLenum format, int samples )
{
	vr_GLuint rb = 0;

	vrgl.GenRenderbuffers( 1, &rb );
	vrgl.BindRenderbuffer( VR_GL_RENDERBUFFER, rb );
	if( samples > 1 )
		vrgl.RenderbufferStorageMultisample( VR_GL_RENDERBUFFER, samples, format, vr.eye_width, vr.eye_height );
	else vrgl.RenderbufferStorage( VR_GL_RENDERBUFFER, format, vr.eye_width, vr.eye_height );
	vrgl.BindRenderbuffer( VR_GL_RENDERBUFFER, 0 );

	return rb;
}

static void VR_DestroyEyeTargets( void )
{
	vr_GLuint rbs[3] = { vr.depth, vr.msaa_color, vr.msaa_depth };
	int eye, i;

	for( i = 0; i < 3; i++ )
	{
		if( rbs[i] && vrgl.DeleteRenderbuffers )
			vrgl.DeleteRenderbuffers( 1, &rbs[i] );
	}
	vr.depth = vr.msaa_color = vr.msaa_depth = 0;
	vr.samples = 0;

	for( eye = 0; eye < 2; eye++ )
	{
		if( vr.swapchain[eye] != XR_NULL_HANDLE )
			pxrDestroySwapchain( vr.swapchain[eye] );
		vr.swapchain[eye] = XR_NULL_HANDLE;

		if( vr.images[eye] )
			Mem_Free( vr.images[eye] );
		vr.images[eye] = NULL;
		vr.num_images[eye] = 0;
	}
}

/*
VR_CreateEyeTargets

The eye swapchains at the recommended size times vr_renderscale, and
what the eyes are drawn into: with vr_msaa samples a multisampled color
and depth pair that is resolved into the swapchain image afterwards,
otherwise a plain depth buffer next to the swapchain image.
*/
static qboolean VR_CreateEyeTargets( void )
{
	float scale = bound( 0.5f, vr_renderscale.value, 2.0f );
	vr_GLint old = 0, max_samples = 0;
	int eye;

	vr.eye_width = Q_min( (uint32_t)Q_rint( vr.rec_width * scale ), vr.max_width );
	vr.eye_height = Q_min( (uint32_t)Q_rint( vr.rec_height * scale ), vr.max_height );

	for( eye = 0; eye < 2; eye++ )
	{
		XrSwapchainCreateInfo info = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
		XrResult result;
		uint32_t i;

		info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
		info.format = vr.swapchain_format;
		info.sampleCount = 1;
		info.width = vr.eye_width;
		info.height = vr.eye_height;
		info.faceCount = 1;
		info.arraySize = 1;
		info.mipCount = 1;

		result = pxrCreateSwapchain( vr.session, &info, &vr.swapchain[eye] );
		if( XR_FAILED( result ))
		{
			vr.swapchain[eye] = XR_NULL_HANDLE;
			Con_Printf( S_ERROR "VR: xrCreateSwapchain failed: %s\n", VR_ResultString( result ));
			return false;
		}

		pxrEnumerateSwapchainImages( vr.swapchain[eye], 0, &vr.num_images[eye], NULL );
		vr.images[eye] = Mem_Calloc( host.mempool, sizeof( *vr.images[eye] ) * vr.num_images[eye] );
		for( i = 0; i < vr.num_images[eye]; i++ )
			vr.images[eye][i].type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;

		result = pxrEnumerateSwapchainImages( vr.swapchain[eye], vr.num_images[eye], &vr.num_images[eye],
			(XrSwapchainImageBaseHeader *)vr.images[eye] );
		if( XR_FAILED( result ))
		{
			Con_Printf( S_ERROR "VR: xrEnumerateSwapchainImages failed: %s\n", VR_ResultString( result ));
			return false;
		}
	}

	vrgl.GetIntegerv( VR_GL_DRAW_FRAMEBUFFER_BINDING, &old );

	// the eyes are drawn one after another, so one set of buffers serves both
	vr.depth = VR_CreateRenderbuffer( VR_GL_DEPTH24_STENCIL8, 0 );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
	vrgl.FramebufferRenderbuffer( VR_GL_FRAMEBUFFER, VR_GL_DEPTH_STENCIL_ATTACHMENT, VR_GL_RENDERBUFFER, vr.depth );

	vrgl.GetIntegerv( VR_GL_MAX_SAMPLES, &max_samples );
	vr.samples = bound( 0, (int)vr_msaa.value, max_samples );
	if( vr.samples > 1 )
	{
		// RGBA8 holds the same gamma-encoded bytes the sRGB swapchain stores,
		// the resolve blit copies them unchanged with FRAMEBUFFER_SRGB off
		vr.msaa_color = VR_CreateRenderbuffer( VR_GL_RGBA8, vr.samples );
		vr.msaa_depth = VR_CreateRenderbuffer( VR_GL_DEPTH24_STENCIL8, vr.samples );
		vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.msaa_fbo );
		vrgl.FramebufferRenderbuffer( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_RENDERBUFFER, vr.msaa_color );
		vrgl.FramebufferRenderbuffer( VR_GL_FRAMEBUFFER, VR_GL_DEPTH_STENCIL_ATTACHMENT, VR_GL_RENDERBUFFER, vr.msaa_depth );

		if( vrgl.CheckFramebufferStatus( VR_GL_FRAMEBUFFER ) != VR_GL_FRAMEBUFFER_COMPLETE )
		{
			Con_Printf( S_WARN "VR: %dx MSAA eye buffers are incomplete, continuing without MSAA\n", vr.samples );
			vrgl.DeleteRenderbuffers( 1, &vr.msaa_color );
			vrgl.DeleteRenderbuffers( 1, &vr.msaa_depth );
			vr.msaa_color = vr.msaa_depth = 0;
			vr.samples = 0;
		}
	}
	else vr.samples = 0;

	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, old );

	Con_Printf( "VR: eye swapchains %ux%u (%.2fx), %s, %u images each, %s\n", vr.eye_width, vr.eye_height, scale,
		vr.swapchain_format == VR_GL_SRGB8_ALPHA8 ? "SRGB8_ALPHA8" : "RGBA8", vr.num_images[0],
		vr.samples ? va( "%dx MSAA", vr.samples ) : "no MSAA" );
	return true;
}

/*
VR_CreateQuadSwapchain

A swapchain for a quad layer (the loading panel, the pause menu), made
once per session. They're small and don't depend on vr_renderscale or
vr_msaa. Without one the game still works, that layer just isn't shown.
*/
static qboolean VR_CreateQuadSwapchain( const char *what, uint32_t width, uint32_t height,
	XrSwapchain *swapchain, XrSwapchainImageOpenGLKHR **images, uint32_t *num_images )
{
	XrSwapchainCreateInfo info = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
	XrResult result;
	uint32_t i;

	info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
	info.format = vr.swapchain_format;
	info.sampleCount = 1;
	info.width = width;
	info.height = height;
	info.faceCount = 1;
	info.arraySize = 1;
	info.mipCount = 1;

	*images = NULL;
	*num_images = 0;

	result = pxrCreateSwapchain( vr.session, &info, swapchain );
	if( XR_FAILED( result ))
	{
		*swapchain = XR_NULL_HANDLE;
		Con_Printf( S_WARN "VR: can't create the %s: %s\n", what, VR_ResultString( result ));
		return false;
	}

	pxrEnumerateSwapchainImages( *swapchain, 0, num_images, NULL );
	*images = Mem_Calloc( host.mempool, sizeof( **images ) * *num_images );
	for( i = 0; i < *num_images; i++ )
		(*images)[i].type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;

	result = pxrEnumerateSwapchainImages( *swapchain, *num_images, num_images, (XrSwapchainImageBaseHeader *)*images );
	if( XR_FAILED( result ))
	{
		Con_Printf( S_WARN "VR: can't get the %s images: %s\n", what, VR_ResultString( result ));
		pxrDestroySwapchain( *swapchain );
		*swapchain = XR_NULL_HANDLE;
		Mem_Free( *images );
		*images = NULL;
		*num_images = 0;
		return false;
	}

	return true;
}

static void VR_DestroyQuadSwapchain( XrSwapchain *swapchain, XrSwapchainImageOpenGLKHR **images, uint32_t *num_images )
{
	if( *swapchain != XR_NULL_HANDLE )
		pxrDestroySwapchain( *swapchain );
	*swapchain = XR_NULL_HANDLE;

	if( *images )
		Mem_Free( *images );
	*images = NULL;
	*num_images = 0;
}

static void VR_CreatePanel( void )
{
	// one swapchain for both quads, the loading panel and the menu (the
	// same size, VR_MENU_WIDTH x VR_MENU_HEIGHT, so the GL image's flipped
	// origin can't shift it). With a swapchain each, SteamVR (which
	// draws quad layers as overlays) kept showing the loading panel over
	// the menu when the menu followed it, flickering between the two
	VR_CreateQuadSwapchain( "panel", VR_PANEL_WIDTH, VR_PANEL_HEIGHT, &vr.panel_swapchain, &vr.panel_images, &vr.panel_num_images );

	// the desktop window's copy of it (VR_CopyPanelToMirror)
	{
		vr_GLint prev = 0;

		vrgl.GetIntegerv( VR_GL_TEXTURE_BINDING_2D, &prev );
		vrgl.GenTextures( 1, &vr.mirror_tex );
		vrgl.BindTexture( VR_GL_TEXTURE_2D, vr.mirror_tex );
		vrgl.TexImage2D( VR_GL_TEXTURE_2D, 0, VR_GL_RGBA8, VR_PANEL_WIDTH, VR_PANEL_HEIGHT, 0, VR_GL_RGBA, VR_GL_UNSIGNED_BYTE, NULL );
		vrgl.TexParameteri( VR_GL_TEXTURE_2D, VR_GL_TEXTURE_MIN_FILTER, VR_GL_LINEAR );
		vrgl.TexParameteri( VR_GL_TEXTURE_2D, VR_GL_TEXTURE_MAG_FILTER, VR_GL_LINEAR );
		vrgl.TexParameteri( VR_GL_TEXTURE_2D, VR_GL_TEXTURE_WRAP_S, VR_GL_CLAMP_TO_EDGE );
		vrgl.TexParameteri( VR_GL_TEXTURE_2D, VR_GL_TEXTURE_WRAP_T, VR_GL_CLAMP_TO_EDGE );
		vrgl.BindTexture( VR_GL_TEXTURE_2D, (vr_GLuint)prev );
		vr.mirror_content = VR_MIRROR_NONE;
	}
}

static void VR_DestroyPanel( void )
{
	VR_DestroyQuadSwapchain( &vr.panel_swapchain, &vr.panel_images, &vr.panel_num_images );
	if( vr.mirror_tex && vrgl.DeleteTextures )
		vrgl.DeleteTextures( 1, &vr.mirror_tex );
	vr.mirror_tex = 0;
	vr.mirror_content = VR_MIRROR_NONE;
	vr.panel_valid = false;
	vr.menu_drawn = false;
}

static qboolean VR_CreateSwapchains( void )
{
	if( !VR_LoadGL( ))
		return false;

	vr.swapchain_format = VR_PickSwapchainFormat( );
	if( !vr.swapchain_format )
	{
		Con_Printf( S_ERROR "VR: runtime offers no RGBA8 or SRGB8_ALPHA8 swapchain format\n" );
		return false;
	}

	vrgl.GenFramebuffers( 1, &vr.fbo );
	vrgl.GenFramebuffers( 1, &vr.msaa_fbo );

	ClearBits( vr_renderscale.flags, FCVAR_CHANGED );
	ClearBits( vr_msaa.flags, FCVAR_CHANGED );
	VR_CreatePanel( );
	return VR_CreateEyeTargets( );
}

static void VR_DestroySwapchains( void )
{
	VR_DestroyEyeTargets( );
	VR_DestroyPanel( );

	if( vr.fbo && vrgl.DeleteFramebuffers )
		vrgl.DeleteFramebuffers( 1, &vr.fbo );
	if( vr.msaa_fbo && vrgl.DeleteFramebuffers )
		vrgl.DeleteFramebuffers( 1, &vr.msaa_fbo );
	vr.fbo = vr.msaa_fbo = 0;
}

/*
VR_CheckEyeTargets

vr_renderscale and vr_msaa can change at any time (the config is read
after VR starts), the eye targets are rebuilt between frames when they do
*/
static void VR_CheckEyeTargets( void )
{
	if( !FBitSet( vr_renderscale.flags|vr_msaa.flags, FCVAR_CHANGED ))
		return;

	ClearBits( vr_renderscale.flags, FCVAR_CHANGED );
	ClearBits( vr_msaa.flags, FCVAR_CHANGED );

	VR_DestroyEyeTargets( );
	if( !VR_CreateEyeTargets( ))
	{
		Con_Printf( S_ERROR "VR: can't rebuild the eye swapchains, VR disabled\n" );
		VR_Shutdown( );
	}
}

static void VR_PlacePanel( void );

/*
VR_SpaceChanged

A recenter in SteamVR moves the play space under the head
(XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING). The quads stay at
their old play space coordinates, so they'd end up off to a side: the open
menu and the loading panel are placed in front of the head again, and the
notice snaps to where the head looks instead of swinging over.
*/
static void VR_SpaceChanged( void )
{
	VR_MenuRecenter( );
	VR_PlacePanel( ); // shown only while loading; the next load places it anyway
	vr.notice_time = 0.0; // the next VR_PlaceNotice snaps
}

static void VR_LocateViews( void )
{
	XrViewLocateInfo info = { XR_TYPE_VIEW_LOCATE_INFO };
	XrViewState state = { XR_TYPE_VIEW_STATE };
	uint32_t count = 0;

	vr.views[0].type = vr.views[1].type = XR_TYPE_VIEW;
	vr.views[0].next = vr.views[1].next = NULL;

	info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
	info.displayTime = vr.display_time;
	info.space = vr.space;

	vr.views_valid = XR_SUCCEEDED( pxrLocateViews( vr.session, &info, &state, 2, &count, vr.views ))
		&& count == 2
		&& FBitSet( state.viewStateFlags, XR_VIEW_STATE_POSITION_VALID_BIT )
		&& FBitSet( state.viewStateFlags, XR_VIEW_STATE_ORIENTATION_VALID_BIT );

	// the first views located in the moved space place the panels again
	if( vr.views_valid && vr.space_change_pending && vr.display_time >= vr.space_change_time )
	{
		vr.space_change_pending = false;
		VR_SpaceChanged( );
	}

	if( vr.views_valid && !vr.logged_fov )
	{
		int eye;

		// the per-eye angles are fixed by the headset's lenses, log them once
		for( eye = 0; eye < 2; eye++ )
		{
			const XrFovf *f = &vr.views[eye].fov;
			const XrVector3f *p = &vr.views[eye].pose.position;
			Con_Printf( "VR: %s eye fov: left %.1f, right %.1f, down %.1f, up %.1f degrees\n",
				eye ? "right" : "left",
				f->angleLeft * ( 180.0f / M_PI_F ), f->angleRight * ( 180.0f / M_PI_F ),
				f->angleDown * ( 180.0f / M_PI_F ), f->angleUp * ( 180.0f / M_PI_F ));
			Con_Printf( "VR: %s eye at %.3f %.3f %.3f m in the %s space\n", eye ? "right" : "left",
				p->x, p->y, p->z, vr.space_type == XR_REFERENCE_SPACE_TYPE_STAGE ? "STAGE" : "LOCAL" );
		}

		{
			// canted displays rotate the eyes against each other; sprites and
			// particles face each eye separately then, which can shimmer
			const XrQuaternionf *a = &vr.views[0].pose.orientation, *b = &vr.views[1].pose.orientation;
			float dot = fabsf( a->x * b->x + a->y * b->y + a->z * b->z + a->w * b->w );
			Con_Printf( "VR: eyes are canted %.2f degrees against each other\n",
				2.0f * acosf( Q_min( dot, 1.0f )) * ( 180.0f / M_PI_F ));
		}
		vr.logged_fov = true;
	}
}

/*
OpenXR spaces are right-handed with +X right, +Y up and -Z forward,
Half-Life has +X forward, +Y left and +Z up
*/
static void VR_VectorToGame( const XrVector3f *in, vec3_t out )
{
	out[0] = -in->z;
	out[1] = -in->x;
	out[2] = in->y;
}

static void VR_RotateVector( const XrQuaternionf *q, const XrVector3f *v, XrVector3f *out )
{
	// v' = v + 2w(q x v) + 2(q x (q x v))
	XrVector3f t, u;

	t.x = 2.0f * ( q->y * v->z - q->z * v->y );
	t.y = 2.0f * ( q->z * v->x - q->x * v->z );
	t.z = 2.0f * ( q->x * v->y - q->y * v->x );

	u.x = q->y * t.z - q->z * t.y;
	u.y = q->z * t.x - q->x * t.z;
	u.z = q->x * t.y - q->y * t.x;

	out->x = v->x + q->w * t.x + u.x;
	out->y = v->y + q->w * t.y + u.y;
	out->z = v->z + q->w * t.z + u.z;
}

static void VR_YawVector( const vec3_t in, float sy, float cy, vec3_t out )
{
	out[0] = in[0] * cy - in[1] * sy;
	out[1] = in[0] * sy + in[1] * cy;
	out[2] = in[2];
}

// eye or head position in game units and play space axes (not yet turned
// by the player's yaw), with the height offset and debug head move added
static void VR_PlayPosition( const XrVector3f *pos, vec3_t out )
{
	float scale = Q_max( 1.0f, vr_worldscale.value );
	float move[2] = { 0.0f, 0.0f };

	VR_VectorToGame( pos, out );
	out[2] += vr_heightoffset.value;

	if( sscanf( vr_debug_headmove.string, "%f %f", &move[0], &move[1] ) == 2 )
	{
		out[0] += move[0];
		out[1] += move[1];
	}

	VectorScale( out, scale, out );
}

static void VR_HeadCenter( vec3_t out )
{
	vec3_t l, r;

	VR_PlayPosition( &vr.views[0].pose.position, l );
	VR_PlayPosition( &vr.views[1].pose.position, r );
	VectorAverage( l, r, out );
}

// bottom of the player's collision box
static float VR_BoxBottom( void )
{
	return cl.simorg[2] + (( cl.local.usehull == 1 ) ? -18.0f : -36.0f ); // ducked or standing hull bottom
}

/*
VR_UpdateStairs

Once per rendered frame. Player movement lifts the body up each stair
(up to 18 units) in a single frame; the flat game hides that with view
smoothing in V_CalcRefdef, but in VR the whole world would pop under the
real head. So the height the eyes and hands are placed from follows the
box bottom smoothly while walking on the ground, never more than one
step behind. Jumps, falls, swimming and big jumps in height (teleports,
respawns) are followed exactly.

Ducking in the air keeps the origin and tucks the legs up, which lifts the
box bottom by 18 units; on the ground ducking lowers the origin instead
and the bottom stays. So a duck or unduck in the air is carried in
vr.air_tuck, and the view doesn't jump (auto-crouch ducks on every jump).
It fades during the flight, and on landing the rest is dropped and the
stair smoothing takes the view to the floor, so landing with tucked legs
doesn't dip the view by the whole 18 units.
*/
static void VR_UpdateStairs( void )
{
	float raw, diff;
	int hull = cl.local.usehull;

	if( cls.state != ca_active || cl.local.onground != -1 )
		vr.air_tuck = 0.0f;
	else
	{
		if( vr.prev_hull >= 0 && hull != vr.prev_hull )
			vr.air_tuck += ( hull == 1 ) ? -18.0f : 18.0f; // the bottom moved, the body didn't

		// fade it out during the flight, so a tucked landing doesn't dip the
		// view 18 units below standing height before the player stands up
		vr.air_tuck *= expf( -(float)host.realframetime * VR_TUCK_RATE );
	}
	vr.prev_hull = ( cls.state == ca_active ) ? hull : -1;

	raw = VR_BoxBottom( ) + vr.air_tuck;
	diff = raw - vr.feet_z;

	if( !vr_stairsmooth.value || cls.state != ca_active || !vr.feet_valid
		|| cl.local.onground == -1 || cl.local.waterlevel >= 2 || fabsf( diff ) > VR_STEP_SNAP
		|| VR_Climbing( )) // climbing moves the player exactly as far as the hand pulled
	{
		vr.feet_z = raw;
		vr.feet_valid = cls.state == ca_active;
		return;
	}

	vr.feet_z += diff * ( 1.0f - expf( -(float)host.realframetime * VR_STAIR_RATE ));
	vr.feet_z = bound( raw - VR_STEP_MAX, vr.feet_z, raw + VR_STEP_MAX );
	vr.stair_lag_max = Q_max( vr.stair_lag_max, fabsf( raw - vr.feet_z ));
}

/*
VR_UpdateDuckView

Once per rendered frame, after the head is located. A ducked player is
only 36 units tall (~0.9 m), less than a real crouching head, so in a
vent the head would poke into the ceiling and the view would fade.
While ducked by a button (the stick flick, the crouch toggle, a held
crouch) the view is lowered, smoothly, until the eyes are no higher than
the game's own ducked eye height; standing up raises it again. A player
who crouches really low isn't lowered any further.

A real crouch (VR_PhysicalCrouch) ducks the box but never moves the view:
the eyes stay where the real head is, so crouching feels like crouching.
The same goes for staying ducked under something low after standing up
for real. Where the ceiling is lower than the real head (a vent),
VR_UpdateCeiling lowers the view just enough to keep the head under it.
*/
static void VR_UpdateDuckView( float head_height )
{
	float target = 0.0f;

	vr.head_height = head_height;

	// not in the air: auto-crouch ducks every jump, and a jump shouldn't dip the view
	if( cls.state == ca_active && cl.local.usehull == 1 && cl.local.onground != -1 && VR_CrouchAsked( ))
		target = Q_max( 0.0f, head_height - VR_DUCK_EYE );

	vr.duck_lower += ( target - vr.duck_lower ) * ( 1.0f - expf( -(float)host.realframetime * VR_DUCK_RATE ));
	if( fabsf( target - vr.duck_lower ) < 0.05f )
		vr.duck_lower = target;
}

qboolean VR_PhysicalCrouch( void )
{
	if( !vr.running || !vr.views_valid || vr_crouchheight.value <= 0.0f || cls.state != ca_active )
		return false;

	return vr.head_height < vr_crouchheight.value * Q_max( 1.0f, vr_worldscale.value );
}

/*
VR_Calibrate_f

Stand (or sit) normally and run it: sets vr_heightoffset so the current
head height becomes the game's standing eye height. That fits the game
to the player's real height, and is how seated play works: sit, and the
view still starts at standing height. Physical crouching (vr_crouchheight)
is measured after the offset, so it follows along.
*/
static void VR_Calibrate_f( void )
{
	float scale = Q_max( 1.0f, vr_worldscale.value );
	float real, offset;

	if( !vr.running || !vr.views_valid )
	{
		Con_Printf( "VR: the headset isn't tracking, can't calibrate\n" );
		return;
	}

	real = ( vr.views[0].pose.position.y + vr.views[1].pose.position.y ) * 0.5f; // metres above the play space floor
	offset = VR_DUCK_EYE_STAND / scale - real;
	Cvar_SetValue( "vr_heightoffset", offset );
	VR_MenuRecenter( ); // an open menu (Reset height) comes to the new eye height
	Con_Printf( "VR: head at %.2f m, vr_heightoffset set to %.2f m so it's at the game's eye height (%.2f m)\n",
		real, offset, VR_DUCK_EYE_STAND / scale );
}

// where the STAGE floor is: the bottom of the collision box, with steps
// smoothed, lowered while ducked by a button so the head fits the ducked box, and
// lowered to keep the head under a ceiling
static void VR_PlayerFeet( vec3_t out )
{
	VectorCopy( cl.simorg, out );
	out[2] = ( vr.feet_valid ? vr.feet_z : VR_BoxBottom( )) - vr.duck_lower - vr.ceiling_lower;
}

// the head center in the world, from the head in the play space (VR_HeadCenter)
static void VR_HeadWorld( float yaw_degrees, const vec3_t head, vec3_t out )
{
	float yaw = DEG2RAD( yaw_degrees );
	vec3_t feet, turned, local = { 0.0f, 0.0f, head[2] };

	VR_PlayerFeet( feet );
	VR_YawVector( local, sinf( yaw ), cosf( yaw ), turned );
	VectorAdd( feet, turned, out );
	out[0] += vr.room_gap[0];
	out[1] += vr.room_gap[1];
}

/*
VR_UpdateCeiling

Once per rendered frame, after VR_UpdateDuckView and before anything is
placed from the head. The head can't go through a ceiling: where the
real head would rise past one (standing up under a low ceiling, jumping,
the legs tucking up in the air, climbing into a hatch or a vent), the
view is lowered instead, at once, so the head stays VR_CEILING_CLEAR
under it, and the world seems to rise with the head. When there's room
again it lets go smoothly, like VR_UpdateDuckView. This keeps the
head-in-wall fade for walls.

The ceiling is found with point traces up from the box's eye point,
moved over to under the head (it may stand off the box, room scale) if
the way there is clear, and from four points VR_CEILING_SPREAD around
that, for edges just beside the head: 6 point traces, no allocation.
*/
static void VR_UpdateCeiling( float yaw_degrees, const vec3_t head )
{
	static const float around[5][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { -1.0f, 0.0f }, { 0.0f, 1.0f }, { 0.0f, -1.0f } };
	vec3_t world, eye, under, start, end;
	float ceiling, target;
	pmtrace_t tr;

	if( cls.state != ca_active || !cl.worldmodel || vr.space_type != XR_REFERENCE_SPACE_TYPE_STAGE )
	{
		vr.ceiling_lower = vr.ceiling_prev = 0.0f;
		vr.ceiling_z = 0.0f;
		return;
	}

	// where the head would be without this frame's lowering
	vr.ceiling_lower = 0.0f;
	VR_HeadWorld( yaw_degrees, head, world );

	VectorCopy( cl.simorg, eye );
	eye[2] += cl.viewheight[2];
	VectorSet( under, world[0], world[1], eye[2] );
	tr = CL_TraceLine( eye, under, PM_STUDIO_IGNORE );
	if( tr.allsolid || tr.startsolid || tr.fraction < 1.0f )
		VectorCopy( eye, under ); // the head is past a wall: the wall fade has it

	ceiling = eye[2] + VR_CEILING_LOOK;
	for( int i = 0; i < 5; i++ )
	{
		VectorSet( start, under[0] + around[i][0] * VR_CEILING_SPREAD, under[1] + around[i][1] * VR_CEILING_SPREAD, under[2] );
		if( i > 0 )
		{
			// only beside the head where it's open from under it
			tr = CL_TraceLine( under, start, PM_STUDIO_IGNORE );
			if( tr.allsolid || tr.startsolid || tr.fraction < 1.0f )
				continue;
		}
		VectorSet( end, start[0], start[1], start[2] + VR_CEILING_LOOK );
		tr = CL_TraceLine( start, end, PM_STUDIO_IGNORE );
		if( tr.allsolid || tr.startsolid )
			continue;
		ceiling = Q_min( ceiling, start[2] + tr.fraction * VR_CEILING_LOOK );
	}
	vr.ceiling_z = ceiling;

	target = Q_max( 0.0f, world[2] - ( ceiling - VR_CEILING_CLEAR ));
	if( target >= vr.ceiling_prev )
		vr.ceiling_lower = target; // at once: the head never goes in
	else
	{
		vr.ceiling_lower = vr.ceiling_prev + ( target - vr.ceiling_prev ) * ( 1.0f - expf( -(float)host.realframetime * VR_DUCK_RATE ));
		if( vr.ceiling_lower - target < 0.05f )
			vr.ceiling_lower = target;
	}
	vr.ceiling_prev = vr.ceiling_lower;
}

static void VR_ResetRoom( void )
{
	VectorClear( vr.room_gap );
	vr.head_prev_valid = false;
	vr.fade = 0.0f;
}

static void VR_Recenter_f( void )
{
	VR_ResetRoom( );
	Con_Printf( "VR: recentered, the player is under the head again\n" );
}

/*
VR_UpdateRoom

Once per rendered frame: the head's horizontal movement since the last
frame, turned into world axes with the current yaw, is added to the gap
between the player's collision box and the head. Using the current yaw
for both positions means turning with the mouse or stick never shows up
as head movement. The box catches up through VR_RoomRequest.
*/
static void VR_UpdateRoom( float yaw_degrees )
{
	float yaw = DEG2RAD( yaw_degrees );
	vec3_t head, delta, world;

	if( cls.state != ca_active || !vr_roomscale.value || vr.space_type != XR_REFERENCE_SPACE_TYPE_STAGE )
	{
		VR_ResetRoom( );
		return;
	}

	VR_HeadCenter( head );

	if( vr.head_prev_valid )
	{
		VectorSubtract( head, vr.head_prev, delta );
		delta[2] = 0.0f;
		VR_YawVector( delta, sinf( yaw ), cosf( yaw ), world );
		VectorAdd( vr.room_gap, world, vr.room_gap );
	}

	VectorCopy( head, vr.head_prev );
	vr.head_prev_valid = true;
}

static void VR_EyeView( const ref_viewpass_t *rvp, const XrPosef *pose, const vec3_t head, vec3_t origin, vec3_t angles );

#define VR_EYE_ZNEAR      1.5f // the eyes' near plane, as in R_SetupProjectionMatrix (ref/gl/gl_rmain.c)
#define VR_WALLFADE_BLACK 0.5f // units before the near plane touches a surface: fully black
#define VR_WALLFADE_RANGE 3.0f // units over which the view fades before that

/*
VR_UpdateFade

Head-in-wall fade. First, trace from the collision box's eye point to the
real head: if something solid is in between, the head is past a wall and
the view is black. That alone is too late, though: each eye sits beside
the head center and draws from a near plane 1.5 units in front of it, its
corners 3 units or more away, so the near plane cuts into a wall well
before the center reaches it. So it also traces from the head center
through each eye's near-plane corners and center, a little past them: the
view is black before any of them touches a surface and fades in over the
VR_WALLFADE_RANGE units before that. 11 point traces a frame, no allocation.
*/
static void VR_UpdateFade( const ref_viewpass_t *rvp, const vec3_t head, const vec3_t head_world )
{
	vec3_t start;
	pmtrace_t tr;
	float fade = 0.0f;
	int eye, i;

	vr.fade = 0.0f;

	if( cls.state != ca_active || !cl.worldmodel )
		return;

	VectorCopy( cl.simorg, start );
	start[2] += cl.viewheight[2];

	// solid geometry only (point hull, studio models skipped); not
	// PM_CL_TraceLine, whose third argument is a mode, so PM_STUDIO_IGNORE
	// there would trace every visible entity
	tr = CL_TraceLine( start, (float *)head_world, PM_STUDIO_IGNORE );
	if( tr.allsolid || tr.startsolid || tr.fraction < 1.0f )
	{
		vr.fade = 1.0f; // the head is past a wall
		return;
	}

	for( eye = 0; eye < 2 && fade < 1.0f; eye++ )
	{
		const XrFovf *fov = &vr.views[eye].fov;
		const float tx[5] = { 0.0f, tanf( fov->angleLeft ), tanf( fov->angleRight ), tanf( fov->angleLeft ), tanf( fov->angleRight ) };
		const float ty[5] = { 0.0f, tanf( fov->angleDown ), tanf( fov->angleDown ), tanf( fov->angleUp ), tanf( fov->angleUp ) };
		vec3_t origin, angles, forward, right, up;

		VR_EyeView( rvp, &vr.views[eye].pose, head, origin, angles );
		AngleVectors( angles, forward, right, up );

		for( i = 0; i < 5 && fade < 1.0f; i++ )
		{
			vec3_t corner, dir, end;
			float dist, reach, hit, f;

			int k;

			// the near-plane point, then its direction from the head center (written
			// out per component, not as in-place VectorMA calls: see the MSVC
			// miscompile note in CLAUDE.md)
			for( k = 0; k < 3; k++ )
			{
				corner[k] = origin[k] + VR_EYE_ZNEAR * ( forward[k] + tx[i] * right[k] + ty[i] * up[k] );
				dir[k] = corner[k] - head_world[k];
			}

			dist = VectorNormalizeLength( dir );
			reach = dist + VR_WALLFADE_BLACK + VR_WALLFADE_RANGE;
			VectorMA( head_world, reach, dir, end );

			tr = CL_TraceLine( (float *)head_world, end, PM_STUDIO_IGNORE );
			if( tr.allsolid || tr.startsolid )
			{
				fade = 1.0f;
				break;
			}
			if( tr.fraction >= 1.0f )
				continue;
			if( tr.plane.normal[2] < -0.7f )
				continue; // a ceiling: VR_UpdateCeiling keeps the head under it, bumping it isn't a wall

			hit = tr.fraction * reach; // how far along the ray the surface is
			f = 1.0f - ( hit - dist - VR_WALLFADE_BLACK ) / VR_WALLFADE_RANGE;
			fade = Q_max( fade, bound( 0.0f, f, 1.0f ));
		}
	}

	vr.fade = fade;
}

/*
VR_DrawMenuPanel

While the pause menu is up, draws it into its own swapchain image once a
frame (the pointer moves), and VR_SubmitFrame puts that over the eyes.
The image is cleared to black at VR_MENU_BACKDROP alpha; the menu draws
additively on top with alpha writes off, so in the premultiplied quad
the backdrop darkens the world behind the panel and the orange adds light
to it, like the HUD on the desktop.
*/
static qboolean vr_menu_panel_pass; // VR_DrawMenuPanel is drawing into the panel's swapchain

/*
VR_CopyPanelToMirror

The panel swapchain image just drawn (attached to vr.fbo, bound for
reading) into vr.mirror_tex, for the desktop window. One GPU copy, no
wait: the runtime's image can't be read once it's released.
*/
static void VR_CopyPanelToMirror( int content )
{
	vr_GLint prev = 0;

	if( !vr.mirror_tex )
		return;

	vrgl.GetIntegerv( VR_GL_TEXTURE_BINDING_2D, &prev );
	vrgl.BindTexture( VR_GL_TEXTURE_2D, vr.mirror_tex );
	vrgl.CopyTexSubImage2D( VR_GL_TEXTURE_2D, 0, 0, 0, 0, 0, VR_PANEL_WIDTH, VR_PANEL_HEIGHT );
	vrgl.BindTexture( VR_GL_TEXTURE_2D, (vr_GLuint)prev );
	vr.mirror_content = content;
}

// a panel's corners in the play space: top left, top right, bottom left, bottom right
static void VR_PanelCorners( const XrPosef *pose, float width, float height, vec3_t out[4] )
{
	static const XrVector3f xr_right = { 1.0f, 0.0f, 0.0f }, xr_up = { 0.0f, 1.0f, 0.0f };
	XrVector3f r, u;
	int i;

	VR_RotateVector( &pose->orientation, &xr_right, &r );
	VR_RotateVector( &pose->orientation, &xr_up, &u );

	for( i = 0; i < 4; i++ )
	{
		float x = ( i & 1 ) ? width * 0.5f : width * -0.5f;
		float y = ( i & 2 ) ? height * -0.5f : height * 0.5f;

		out[i][0] = pose->position.x + r.x * x + u.x * y;
		out[i][1] = pose->position.y + r.y * x + u.y * y;
		out[i][2] = pose->position.z + r.z * x + u.z * y;
	}
}

/*
VR_CropTangents

An eye's view tangents, cropped to what a w x h window shows of it: the
same centered crop as VR_MirrorEye (pixels are even steps in tangent).
*/
static void VR_CropTangents( const XrFovf *fov, float w, float h, float tan[4] )
{
	float l = tanf( fov->angleLeft ), r = tanf( fov->angleRight );
	float d = tanf( fov->angleDown ), u = tanf( fov->angleUp );
	float fx = 1.0f, fy = 1.0f, mx = ( l + r ) * 0.5f, my = ( d + u ) * 0.5f;

	if( vr.eye_width > 0 && vr.eye_height > 0 && h > 0.0f )
	{
		if( w / h > (float)vr.eye_width / vr.eye_height )
			fy = ( vr.eye_width * h / w ) / vr.eye_height; // the window is wider: full width
		else fx = ( vr.eye_height * w / h ) / vr.eye_width; // taller: full height
	}

	tan[0] = mx - ( r - l ) * 0.5f * fx;
	tan[1] = mx + ( r - l ) * 0.5f * fx;
	tan[2] = my - ( u - d ) * 0.5f * fy;
	tan[3] = my + ( u - d ) * 0.5f * fy;
}

// the left eye in the play space, filling a w x h window
static void VR_PlayMirrorCamera( float w, float h, vr_mirror_cam_t *cam )
{
	static const XrVector3f xr_forward = { 0.0f, 0.0f, -1.0f }, xr_right = { 1.0f, 0.0f, 0.0f }, xr_up = { 0.0f, 1.0f, 0.0f };
	const XrPosef *pose = &vr.views[0].pose;
	XrVector3f v;

	VectorSet( cam->origin, pose->position.x, pose->position.y, pose->position.z );
	VR_RotateVector( &pose->orientation, &xr_forward, &v );
	VectorSet( cam->forward, v.x, v.y, v.z );
	VR_RotateVector( &pose->orientation, &xr_right, &v );
	VectorSet( cam->right, v.x, v.y, v.z );
	VR_RotateVector( &pose->orientation, &xr_up, &v );
	VectorSet( cam->up, v.x, v.y, v.z );
	VR_CropTangents( &vr.views[0].fov, w, h, cam->tan );
	cam->rect[0] = cam->rect[1] = 0.0f;
	cam->rect[2] = w;
	cam->rect[3] = h;
	cam->near_dist = 0.05f; // metres
}

#define VR_MIRROR_GRID 8 // cells a side: each is drawn flat, small enough that the missing perspective doesn't show

/*
VR_DrawMirrorPanel

Draws vr.mirror_tex (premultiplied, like the quad layer) into the desktop
window as the panel with the given corners looks from the camera, so the
window shows it floating where the headset does. The 2D TriAPI has no
perspective, so the panel goes out as a grid of small flat cells. Cells
reaching behind the camera are left out. v_bottom..v_top: the rows of the
image the panel shows (GL's v, 0 at the bottom; 0..1 for all of it).
*/
static void VR_DrawMirrorPanel( const vr_mirror_cam_t *cam, const vec3_t corners[4], float v_bottom, float v_top )
{
	float px[VR_MIRROR_GRID + 1][VR_MIRROR_GRID + 1], py[VR_MIRROR_GRID + 1][VR_MIRROR_GRID + 1];
	qboolean front[VR_MIRROR_GRID + 1][VR_MIRROR_GRID + 1];
	vr_GLint prev = 0;
	int i, j, white;

	if( !vr.mirror_tex || refState.width <= 0 || refState.height <= 0 )
		return;
	if( cam->tan[1] <= cam->tan[0] || cam->tan[3] <= cam->tan[2] )
		return;

	for( i = 0; i <= VR_MIRROR_GRID; i++ ) // rows, from the top
	{
		for( j = 0; j <= VR_MIRROR_GRID; j++ ) // columns, from the left
		{
			float a = (float)j / VR_MIRROR_GRID, b = (float)i / VR_MIRROR_GRID, z;
			vec3_t top, bottom, p, d;

			VectorLerp( corners[0], a, corners[1], top );
			VectorLerp( corners[2], a, corners[3], bottom );
			VectorLerp( top, b, bottom, p );
			VectorSubtract( p, cam->origin, d );

			z = DotProduct( d, cam->forward );
			front[i][j] = z > cam->near_dist;
			if( !front[i][j] )
				continue;

			px[i][j] = cam->rect[0] + ( DotProduct( d, cam->right ) / z - cam->tan[0] ) / ( cam->tan[1] - cam->tan[0] ) * cam->rect[2];
			py[i][j] = cam->rect[1] + ( cam->tan[3] - DotProduct( d, cam->up ) / z ) / ( cam->tan[3] - cam->tan[2] ) * cam->rect[3];
		}
	}

	white = ref.dllFuncs.GL_FindTexture( REF_WHITE_TEXTURE );

	ref.dllFuncs.R_Set2DMode( true );
	// the renderer remembers what it bound: bind through it first, then
	// swap the GL texture under it and put its texture back afterwards
	ref.dllFuncs.GL_Bind( XASH_TEXTURE0, white );
	vrgl.GetIntegerv( VR_GL_TEXTURE_BINDING_2D, &prev );
	vrgl.BindTexture( VR_GL_TEXTURE_2D, vr.mirror_tex );
	vrgl.Disable( VR_GL_ALPHA_TEST );
	ref.dllFuncs.TriRenderMode( kRenderTransAdd );
	vrgl.BlendFunc( VR_GL_ONE, VR_GL_ONE_MINUS_SRC_ALPHA ); // premultiplied
	ref.dllFuncs.CullFace( TRI_NONE );
	ref.dllFuncs.Color4ub( 255, 255, 255, 255 );
	ref.dllFuncs.Begin( TRI_QUADS );

	for( i = 0; i < VR_MIRROR_GRID; i++ )
	{
		for( j = 0; j < VR_MIRROR_GRID; j++ )
		{
			static const int corner[4][2] = { { 0, 0 }, { 0, 1 }, { 1, 1 }, { 1, 0 } };
			int k;

			if( !front[i][j] || !front[i][j + 1] || !front[i + 1][j] || !front[i + 1][j + 1] )
				continue;

			for( k = 0; k < 4; k++ )
			{
				int r = i + corner[k][0], c = j + corner[k][1];

				// the image's top row is its last (GL's origin is the bottom left)
				gTriApi.TexCoord2f( (float)c / VR_MIRROR_GRID, v_top - ( v_top - v_bottom ) * r / VR_MIRROR_GRID );
				ref.dllFuncs.Vertex3f( px[r][c], py[r][c], 0.0f );
			}
		}
	}

	ref.dllFuncs.End( );
	ref.dllFuncs.CullFace( TRI_FRONT );
	ref.dllFuncs.TriRenderMode( kRenderNormal );
	vrgl.BindTexture( VR_GL_TEXTURE_2D, (vr_GLuint)prev );
	ref.dllFuncs.R_Set2DMode( false );
}

/*
VR_MenuAlphaOnly

The panel is drawn with alpha writes off (the backdrop's alpha stays).
An opaque picture (a save's) fills its rectangle's alpha to 1 in an
alpha-only pass afterwards, so the world doesn't show through it in the
quad; the picture's own alpha (read back from the framebuffer with the
screenshot) is not 1 everywhere. Returns false outside the panel pass:
the desktop window has no alpha to fill.
*/
qboolean VR_MenuAlphaOnly( qboolean on )
{
	if( !vr_menu_panel_pass )
		return false;
	if( on )
		vrgl.ColorMask( 0, 0, 0, 1 );
	else vrgl.ColorMask( 1, 1, 1, 0 );
	return true;
}

static void VR_DrawMenuPanel( void )
{
	XrSwapchainImageAcquireInfo acquire = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	XrSwapchainImageWaitInfo wait = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	XrSwapchainImageReleaseInfo release = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
	vr_GLint old_draw = 0, old_read = 0;
	qboolean scissor, srgb;
	uint32_t index;

	// the loading panel's image is in the same swapchain while it's up
	if( !VR_MenuOpen( ) || vr.transition == VR_TRANSITION_LOADING || vr.transition == VR_TRANSITION_HOLD )
	{
		vr.menu_drawn = false;
		return;
	}

	if( vr.panel_swapchain == XR_NULL_HANDLE || !vr.fbo || refState.width <= 0 || refState.height <= 0 )
		return;

	if( XR_FAILED( pxrAcquireSwapchainImage( vr.panel_swapchain, &acquire, &index )))
		return;

	wait.timeout = XR_INFINITE_DURATION;
	if( XR_FAILED( pxrWaitSwapchainImage( vr.panel_swapchain, &wait )))
		return;

	vrgl.GetIntegerv( VR_GL_DRAW_FRAMEBUFFER_BINDING, &old_draw );
	vrgl.GetIntegerv( VR_GL_READ_FRAMEBUFFER_BINDING, &old_read );
	scissor = vrgl.IsEnabled( VR_GL_SCISSOR_TEST );
	srgb = vrgl.IsEnabled( VR_GL_FRAMEBUFFER_SRGB );
	if( scissor ) vrgl.Disable( VR_GL_SCISSOR_TEST );
	if( srgb ) vrgl.Disable( VR_GL_FRAMEBUFFER_SRGB );

	// the renderer's 2D mode maps window coordinates onto the viewport
	ref.dllFuncs.R_Set2DMode( true );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
	vrgl.FramebufferTexture2D( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, vr.panel_images[index].image, 0 );

	if( vrgl.CheckFramebufferStatus( VR_GL_FRAMEBUFFER ) == VR_GL_FRAMEBUFFER_COMPLETE )
	{
		vrgl.Viewport( 0, 0, VR_MENU_WIDTH, VR_MENU_HEIGHT );
		vrgl.ClearColor( 0.0f, 0.0f, 0.0f, VR_MENU_BACKDROP );
		vrgl.Clear( VR_GL_COLOR_BUFFER_BIT );
		vrgl.Disable( VR_GL_ALPHA_TEST );
		vrgl.ColorMask( 1, 1, 1, 0 );
		vr_menu_panel_pass = true;
		VR_MenuDraw( VR_MENU_WIDTH, VR_MENU_HEIGHT );
		vr_menu_panel_pass = false;
		vrgl.ColorMask( 1, 1, 1, 1 );
		VR_CopyPanelToMirror( VR_MIRROR_MENU );
		vr.menu_drawn = true;
		vr.panel_valid = false; // drawn over: the next load draws the panel again
	}

	ref.dllFuncs.R_Set2DMode( false );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
	vrgl.FramebufferTexture2D( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, 0, 0 );
	pxrReleaseSwapchainImage( vr.panel_swapchain, &release );

	vrgl.BindFramebuffer( VR_GL_DRAW_FRAMEBUFFER, old_draw );
	vrgl.BindFramebuffer( VR_GL_READ_FRAMEBUFFER, old_read );
	vrgl.Viewport( 0, 0, refState.width, refState.height );
	if( scissor ) vrgl.Enable( VR_GL_SCISSOR_TEST );
	if( srgb ) vrgl.Enable( VR_GL_FRAMEBUFFER_SRGB );
}

/*
VR_PlaceNotice

Once a frame with fresh views: the notice sits VR_NOTICE_DISTANCE ahead of
the head and VR_NOTICE_DROP below the eyes, tilted up to face them. It
follows the head's turns (not its pitch) a little behind, so a glance
aside doesn't drag it along at once; a new notice starts where the head
faces.
*/
static void VR_PlaceNotice( void )
{
	static const XrVector3f xr_forward = { 0.0f, 0.0f, -1.0f };
	double now = Platform_DoubleTime( );
	XrVector3f head, axis;
	float target, diff, dt, len, tilt, sy, cy, sx, cx;

	dt = vr.notice_time ? (float)Q_min( now - vr.notice_time, 0.1 ) : 0.0f;
	vr.notice_time = now;

	head.x = ( vr.views[0].pose.position.x + vr.views[1].pose.position.x ) * 0.5f;
	head.y = ( vr.views[0].pose.position.y + vr.views[1].pose.position.y ) * 0.5f;
	head.z = ( vr.views[0].pose.position.z + vr.views[1].pose.position.z ) * 0.5f;

	VR_RotateVector( &vr.views[0].pose.orientation, &xr_forward, &axis );
	len = sqrtf( axis.x * axis.x + axis.z * axis.z );
	if( len > 0.001f )
	{
		// a quad faces along its +Z: theta turns -Z to where the head looks
		target = atan2f( -axis.x / len, -axis.z / len );
		diff = target - vr.notice_theta;
		while( diff > M_PI_F ) diff -= 2.0f * M_PI_F;
		while( diff < -M_PI_F ) diff += 2.0f * M_PI_F;

		if( VR_NoticeStarting( ) || !dt )
			vr.notice_theta = target;
		else vr.notice_theta += diff * ( 1.0f - expf( -VR_NOTICE_FOLLOW * dt ));
	}

	vr.notice_pose.position.x = head.x - sinf( vr.notice_theta ) * VR_NOTICE_DISTANCE;
	vr.notice_pose.position.y = head.y - VR_NOTICE_DROP;
	vr.notice_pose.position.z = head.z - cosf( vr.notice_theta ) * VR_NOTICE_DISTANCE;

	// turned by theta around Y, then tilted back around X so its face
	// points up at the eyes
	tilt = -atan2f( VR_NOTICE_DROP, VR_NOTICE_DISTANCE );
	sy = sinf( vr.notice_theta * 0.5f );
	cy = cosf( vr.notice_theta * 0.5f );
	sx = sinf( tilt * 0.5f );
	cx = cosf( tilt * 0.5f );
	vr.notice_pose.orientation.x = cy * sx;
	vr.notice_pose.orientation.y = sy * cx;
	vr.notice_pose.orientation.z = -sy * sx;
	vr.notice_pose.orientation.w = cy * cx;
}

/*
VR_DrawNoticePanel

After the eyes and VR_DrawMenuPanel: while a notice is up and nothing
else needs the panel swapchain (no menu, no loading), draws it into the
image's middle VR_NOTICE_HEIGHT rows, and VR_SubmitFrame sends those as a
quad over the eyes. Clear (alpha 0) outside the notice's box, the menu's
backdrop inside it, the box and text added on top with alpha writes off,
all faded together (premultiplied). Notices only count down on frames
they're drawn.
*/
static void VR_DrawNoticePanel( void )
{
	XrSwapchainImageAcquireInfo acquire = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	XrSwapchainImageWaitInfo wait = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	XrSwapchainImageReleaseInfo release = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
	vr_GLint old_draw = 0, old_read = 0, old_box[4] = { 0 };
	qboolean scissor, srgb, shown;
	const char *text;
	int letters, box[4];
	float alpha;
	uint32_t index;

	vr.notice_drawn = false;

	shown = !vr.menu_drawn && !VR_MenuOpen( ) && vr.transition == VR_TRANSITION_NONE
		&& cls.state == ca_active && !cl.background && cls.key_dest == key_game
		&& vr.panel_swapchain != XR_NULL_HANDLE && vr.fbo && refState.width > 0 && refState.height > 0;

	if( !VR_NoticeUpdate( shown, &text, &letters, &alpha ) || !VR_MenuNoticeBox( text, box ))
		return;

	if( XR_FAILED( pxrAcquireSwapchainImage( vr.panel_swapchain, &acquire, &index )))
		return;

	wait.timeout = XR_INFINITE_DURATION;
	if( XR_FAILED( pxrWaitSwapchainImage( vr.panel_swapchain, &wait )))
		return;

	vrgl.GetIntegerv( VR_GL_DRAW_FRAMEBUFFER_BINDING, &old_draw );
	vrgl.GetIntegerv( VR_GL_READ_FRAMEBUFFER_BINDING, &old_read );
	vrgl.GetIntegerv( VR_GL_SCISSOR_BOX, old_box );
	scissor = vrgl.IsEnabled( VR_GL_SCISSOR_TEST );
	srgb = vrgl.IsEnabled( VR_GL_FRAMEBUFFER_SRGB );
	if( srgb ) vrgl.Disable( VR_GL_FRAMEBUFFER_SRGB );

	ref.dllFuncs.R_Set2DMode( true );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
	vrgl.FramebufferTexture2D( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, vr.panel_images[index].image, 0 );

	if( vrgl.CheckFramebufferStatus( VR_GL_FRAMEBUFFER ) == VR_GL_FRAMEBUFFER_COMPLETE )
	{
		// the box's backdrop: a scissored clear (GL counts rows from the bottom)
		if( scissor ) vrgl.Disable( VR_GL_SCISSOR_TEST );
		vrgl.ClearColor( 0.0f, 0.0f, 0.0f, 0.0f );
		vrgl.Clear( VR_GL_COLOR_BUFFER_BIT );
		vrgl.Enable( VR_GL_SCISSOR_TEST );
		vrgl.Scissor( box[0], VR_NOTICE_Y + VR_NOTICE_HEIGHT - box[1] - box[3], box[2], box[3] );
		vrgl.ClearColor( 0.0f, 0.0f, 0.0f, VR_MENU_BACKDROP * alpha );
		vrgl.Clear( VR_GL_COLOR_BUFFER_BIT );
		vrgl.Disable( VR_GL_SCISSOR_TEST );

		vrgl.Viewport( 0, VR_NOTICE_Y, VR_NOTICE_WIDTH, VR_NOTICE_HEIGHT );
		vrgl.Disable( VR_GL_ALPHA_TEST );
		vrgl.ColorMask( 1, 1, 1, 0 );
		VR_MenuDrawNotice( VR_NOTICE_WIDTH, VR_NOTICE_HEIGHT, text, letters, alpha );
		vrgl.ColorMask( 1, 1, 1, 1 );
		VR_CopyPanelToMirror( VR_MIRROR_NOTICE );
		vr.notice_drawn = true;
		vr.panel_valid = false; // drawn over: the next load draws the panel again
	}

	ref.dllFuncs.R_Set2DMode( false );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
	vrgl.FramebufferTexture2D( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, 0, 0 );
	pxrReleaseSwapchainImage( vr.panel_swapchain, &release );

	vrgl.BindFramebuffer( VR_GL_DRAW_FRAMEBUFFER, old_draw );
	vrgl.BindFramebuffer( VR_GL_READ_FRAMEBUFFER, old_read );
	vrgl.Viewport( 0, 0, refState.width, refState.height );
	vrgl.Scissor( old_box[0], old_box[1], old_box[2], old_box[3] );
	if( scissor ) vrgl.Enable( VR_GL_SCISSOR_TEST );
	if( srgb ) vrgl.Enable( VR_GL_FRAMEBUFFER_SRGB );
}

static void VR_DrawFade( void )
{
	// the head-in-wall fade, the fades around loading and the dimming
	// behind the pause menu share one black overlay
	float fade = Q_max( Q_max( vr.fade, vr.load_fade ), VR_MenuDim( ));

	if( fade <= 0.0f )
		return;

	// the renderer's 2D mode maps window coordinates onto the viewport,
	// so the window rectangle covers the whole eye image
	ref.dllFuncs.R_Set2DMode( true );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo ); // 2D mode may bind a screen target
	vrgl.Viewport( 0, 0, vr.eye_width, vr.eye_height );
	vrgl.Disable( VR_GL_ALPHA_TEST );
	ref.dllFuncs.FillRGBA( kRenderTransTexture, 0, 0, refState.width, refState.height, 0, 0, 0, (byte)( fade * 255.0f ));
	ref.dllFuncs.R_Set2DMode( false );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
}

/*
VR_RoomRequest

Called by CL_CreateCmd: asks player movement to move the collision box
under the head. The request travels in usercmd_t.impact_position, which
the netcode already sends and Half-Life never uses; the game's
pm_shared moves the box with full collision and writes back how far it
really got (see VR_RoomApplied). Only while the client predicts
movement, otherwise that answer never arrives and the box would move
twice.
*/
void VR_RoomRequest( usercmd_t *cmd )
{
	float len;
	vec3_t step;

	if( !vr.running || !vr_roomscale.value || cls.state != ca_active || cl_nopred.value || cl.intermission )
		return;

	// climbing a ladder: the slot carries the climb (vr_climb.c), and the
	// head's walking waits in the gap until the player is off the ladder
	if( FBitSet( VR_CMD_FLAGS( cmd ), VR_CMDF_CLIMB ))
		return;

	VectorCopy( vr.room_gap, step );
	step[2] = 0.0f;
	len = VectorLength( step );
	if( len < 0.125f ) // below the netcode's 1/8 unit precision
		return;

	if( len > VR_ROOM_MAX_STEP )
		VectorScale( step, VR_ROOM_MAX_STEP / len, step );

	// the netcode sends 1/8 units, cut toward zero (delta.lst, multiplier 8),
	// while the client predicts with this copy: send exactly what the server
	// gets, or tracking noise makes them disagree and the corrections jitter
	// the player while standing still. What's cut off stays in the gap.
	step[0] = (int)( step[0] * 8.0f ) / 8.0f;
	step[1] = (int)( step[1] * 8.0f ) / 8.0f;
	if( step[0] == 0.0f && step[1] == 0.0f )
		return;

	VR_CMD_ROOMMOVE( cmd )[0] = step[0];
	VR_CMD_ROOMMOVE( cmd )[1] = step[1];
	VR_CMD_ROOMMOVE( cmd )[2] = 0.0f;
}

/*
VR_RoomApplied

Called after a movement command was predicted for the first time, with
pm_shared's copy of it: VR_CMD_ROOMMOVE holds how far the box really moved
toward the head. A climbing command's move (VR_CMDF_CLIMB) moved the head
along with the box, so it leaves the gap alone.
*/
void VR_RoomApplied( const usercmd_t *cmd )
{
	const float *moved = VR_CMD_ROOMMOVE( cmd );

	if( !vr.running )
		return;

	if( FBitSet( VR_CMD_FLAGS( cmd ), VR_CMDF_CLIMB ))
	{
		VR_ClimbApplied( moved ); // vr_climb.c keeps the head where the hands pulled it
		return;
	}

	vr.room_gap[0] -= moved[0];
	vr.room_gap[1] -= moved[1];
}

/*
VR_RoomShift

The collision box moved by box_move (horizontal, world axes) without the
head: the gap to the head takes it up, so the view stays put (vr_climb.c
drawing the box into a ladder).
*/
void VR_RoomShift( const vec3_t box_move )
{
	vr.room_gap[0] -= box_move[0];
	vr.room_gap[1] -= box_move[1];
}

// the head's horizontal offset from the collision box, world axes
float VR_RoomGap( int axis )
{
	return ( axis == 0 || axis == 1 ) ? vr.room_gap[axis] : 0.0f;
}

/*
VR_EyeView

Places one eye in the game: the player's feet (predicted origin, no view
bob) plus the room-scale gap to the head, plus the eye's offset from the
head center and its height above the STAGE floor, scaled to game units
and turned by the player's yaw. The angles come from the headset alone,
so there is no view bob, punch angle or roll in the eyes. Each eye has
its own pose, so the real eye distance gives the stereo offset.
*/
static void VR_EyeView( const ref_viewpass_t *rvp, const XrPosef *pose, const vec3_t head, vec3_t origin, vec3_t angles )
{
	static const XrVector3f xr_forward = { 0.0f, 0.0f, -1.0f };
	static const XrVector3f xr_right = { 1.0f, 0.0f, 0.0f };
	static const XrVector3f xr_up = { 0.0f, 1.0f, 0.0f };
	float yaw = DEG2RAD( rvp->viewangles[YAW] );
	float sy = sinf( yaw ), cy = cosf( yaw );
	vec3_t base, offset, forward, right, up, v;
	XrVector3f axis;

	if( vr.space_type == XR_REFERENCE_SPACE_TYPE_STAGE )
	{
		// STAGE height is measured from the real floor, so start at the feet;
		// horizontally the head is wherever room scale says it is
		VR_PlayerFeet( base );
		base[0] += vr.room_gap[0];
		base[1] += vr.room_gap[1];

		VR_PlayPosition( &pose->position, v );
		v[0] -= head[0]; // eye relative to the head center, height stays absolute
		v[1] -= head[1];
	}
	else
	{
		// LOCAL starts at the head, keep the game's eye height
		VectorCopy( rvp->vieworigin, base );
		VR_PlayPosition( &pose->position, v );
	}

	VR_YawVector( v, sy, cy, offset );
	VectorAdd( base, offset, origin );

	VR_RotateVector( &pose->orientation, &xr_forward, &axis );
	VR_VectorToGame( &axis, v );
	VR_YawVector( v, sy, cy, forward );

	VR_RotateVector( &pose->orientation, &xr_right, &axis );
	VR_VectorToGame( &axis, v );
	VR_YawVector( v, sy, cy, right );

	VR_RotateVector( &pose->orientation, &xr_up, &axis );
	VR_VectorToGame( &axis, v );
	VR_YawVector( v, sy, cy, up );

	VectorsAngles( forward, right, up, angles );
}

/*
VR_PlayToWorld

A point in the play space (a controller, a spot on a panel) placed in
the game the same way VR_EyeView places the eyes.
*/
static void VR_PlayToWorld( const ref_viewpass_t *rvp, const vec3_t head, const XrVector3f *pos, vec3_t out )
{
	float yaw = DEG2RAD( rvp->viewangles[YAW] );
	vec3_t base, v, offset;

	VR_PlayPosition( pos, v );
	if( vr.space_type == XR_REFERENCE_SPACE_TYPE_STAGE )
	{
		VR_PlayerFeet( base );
		base[0] += vr.room_gap[0];
		base[1] += vr.room_gap[1];
		v[0] -= head[0];
		v[1] -= head[1];
	}
	else VectorCopy( rvp->vieworigin, base );

	VR_YawVector( v, sinf( yaw ), cosf( yaw ), offset );
	VectorAdd( base, offset, out );
}

/*
VR_UpdateWheelView

The weapon wheel for this frame, from the play space into the world.
*/
static void VR_UpdateWheelView( const ref_viewpass_t *rvp, const vec3_t head )
{
	XrVector3f play[3];
	vec3_t world[3];
	int i;

	if( !VR_WheelPlayPoints( play ))
		return;

	for( i = 0; i < 3; i++ )
		VR_PlayToWorld( rvp, head, &play[i], world[i] );
	VR_WheelPlace( world[0], world[1], world[2] );
}

/*
VR_UpdateBeam

The menu's laser beams for this frame, from the play space into the world.
*/
static void VR_UpdateBeam( const ref_viewpass_t *rvp, const vec3_t head )
{
	XrVector3f start, end;
	int hand;

	for( hand = 0; hand < 2; hand++ )
	{
		vr.beam_valid[hand] = VR_MenuBeam( hand, &start, &end, &vr.beam_hit[hand], &vr.beam_alpha[hand] );
		if( !vr.beam_valid[hand] )
			continue;

		VR_PlayToWorld( rvp, head, &start, vr.beam_start[hand] );
		VR_PlayToWorld( rvp, head, &end, vr.beam_end[hand] );
	}
}

#define VR_BEAM_WIDTH 0.2f // game units, about 5 mm

/*
VR_DrawTransparent

The placeholder hands (VR_DrawHandMarkers), then the laser beams, one per hand: thin additive strips in the HUD's orange
from the controller toward the panel, turned to face the camera drawn (an
eye, or the vr_mirror 1 desktop pass, VR_DesktopPassBegin).
They're depth tested, so walls hide them, and the panel (a quad layer
over the eyes) covers their ends; the crosses on the panel show where
they land. A beam that misses fades out along its length, and a whole
beam fades in as its hand turns toward the panel (VR_MenuPointer).
*/
void VR_DrawTransparent( void )
{
	vec3_t dir, to_eye, side, a, b, c, d, camera;
	int white, hand;

	if( !vr.in_eye_pass && !vr.in_desktop_pass )
		return;

	VR_DrawHandMarkers( vr.hand_valid, (const vec3_t *)vr.hand_origin, (const vec3_t *)vr.hand_angles );
	VR_DrawLadderExits( );
	VR_DrawHandScreen( );

	// the weapon wheel is a menu: over everything, never sunk into a wall
	if( VR_WheelOpen( ))
	{
		vr_GLboolean depth = vrgl.IsEnabled( VR_GL_DEPTH_TEST );

		if( depth ) vrgl.Disable( VR_GL_DEPTH_TEST );
		VR_DrawWheel( );
		if( depth ) vrgl.Enable( VR_GL_DEPTH_TEST );
	}

	if( !vr.beam_valid[0] && !vr.beam_valid[1] )
		return;

	// each strip turns to the camera drawn: the eye, or the desktop pass's
	VectorCopy( vr.in_eye_pass ? vr.eye_origin : vr.desktop_origin, camera );

	white = ref.dllFuncs.GL_FindTexture( REF_WHITE_TEXTURE );
	if( !white )
		return;

	ref.dllFuncs.GL_Bind( XASH_TEXTURE0, white );
	ref.dllFuncs.TriRenderMode( kRenderTransAdd );
	ref.dllFuncs.CullFace( TRI_NONE );

	for( hand = 0; hand < 2; hand++ )
	{
		float alpha = bound( 0.0f, vr.beam_alpha[hand], 1.0f );

		if( !vr.beam_valid[hand] || alpha <= 0.0f )
			continue;

		VectorSubtract( vr.beam_end[hand], vr.beam_start[hand], dir );
		VectorSubtract( camera, vr.beam_start[hand], to_eye );
		CrossProduct( dir, to_eye, side );
		if( VectorNormalizeLength( side ) < 0.0001f )
			continue; // looking straight down the beam

		VectorScale( side, VR_BEAM_WIDTH * 0.5f, side );
		VectorAdd( vr.beam_start[hand], side, a );
		VectorSubtract( vr.beam_start[hand], side, b );
		VectorSubtract( vr.beam_end[hand], side, c );
		VectorAdd( vr.beam_end[hand], side, d );

		ref.dllFuncs.Begin( TRI_QUADS );
		ref.dllFuncs.Color4ub( 255, 160, 0, (int)( 220 * alpha ));
		ref.dllFuncs.Vertex3fv( a );
		ref.dllFuncs.Vertex3fv( b );
		ref.dllFuncs.Color4ub( 255, 160, 0, vr.beam_hit[hand] ? (int)( 160 * alpha ) : 0 );
		ref.dllFuncs.Vertex3fv( c );
		ref.dllFuncs.Vertex3fv( d );
		ref.dllFuncs.End( );
	}

	ref.dllFuncs.CullFace( TRI_FRONT );
	ref.dllFuncs.TriRenderMode( kRenderNormal );
}

/*
VR_FakeHandPose

vr_debug_hands: a hand held level in front of the head, 20 cm to its side,
45 cm forward and 20 cm down (about 24 degrees below the eye, inside even
a narrow view), pointing where the head faces
*/
static void VR_FakeHandPose( int hand, XrPosef *out )
{
	static const XrVector3f xr_forward = { 0.0f, 0.0f, -1.0f };
	XrVector3f head, f, axis;
	float len, side = ( hand == VR_HAND_RIGHT ) ? 0.2f : -0.2f, theta;

	head.x = ( vr.views[0].pose.position.x + vr.views[1].pose.position.x ) * 0.5f;
	head.y = ( vr.views[0].pose.position.y + vr.views[1].pose.position.y ) * 0.5f;
	head.z = ( vr.views[0].pose.position.z + vr.views[1].pose.position.z ) * 0.5f;

	VR_RotateVector( &vr.views[0].pose.orientation, &xr_forward, &axis );
	f.x = axis.x; f.y = 0.0f; f.z = axis.z;
	len = sqrtf( f.x * f.x + f.z * f.z );
	if( len < 0.001f ) { f.x = 0.0f; f.z = -1.0f; len = 1.0f; }
	f.x /= len; f.z /= len;

	{
		float lift[3] = { 0.0f, 0.0f, 0.0f }, reach;

		sscanf( vr_debug_handlift.string, "%f %f %f", &lift[0], &lift[1], &lift[2] );
		reach = 0.45f + lift[2];

		// right = forward x up = ( -f.z, 0, f.x )
		out->position.x = head.x + side * -f.z + reach * f.x;
		out->position.y = head.y - 0.2f + lift[hand == VR_HAND_RIGHT ? 1 : 0];
		out->position.z = head.z + side * f.x + reach * f.z;
	}

	// yaw only, around +Y, so that -Z turns into f
	theta = atan2f( -f.x, -f.z );
	out->orientation.x = 0.0f;
	out->orientation.y = sinf( theta * 0.5f );
	out->orientation.z = 0.0f;
	out->orientation.w = cosf( theta * 0.5f );
}

/*
VR_LocalPitch

Turns an orientation around its own right axis (+X) by degrees: positive
tilts its forward (-Z) up, OpenXR style.
*/
static void VR_LocalPitch( XrQuaternionf *q, float degrees )
{
	XrQuaternionf t = *q;
	float s = sinf( DEG2RAD( degrees ) * 0.5f ), c = cosf( DEG2RAD( degrees ) * 0.5f );

	// q = t * ( s, 0, 0, c )
	q->w = t.w * c - t.x * s;
	q->x = t.w * s + t.x * c;
	q->y = t.y * c + t.z * s;
	q->z = t.z * c - t.y * s;
}

/*
VR_FakeAimPose

vr_debug_hands "1 yaw pitch": the fake hand's aim, the right one turned by
yaw around up, then pitch around the aim's own right axis (positive pitch
tilts it up, OpenXR style)
*/
static void VR_FakeAimPose( int hand, float dyaw, float dpitch, XrPosef *out )
{
	XrQuaternionf qy, q;

	VR_FakeHandPose( hand, out );
	if( hand != VR_HAND_RIGHT || ( !dyaw && !dpitch ))
		return;

	q = out->orientation;
	qy.x = 0.0f; qy.y = sinf( DEG2RAD( dyaw ) * 0.5f ); qy.z = 0.0f; qy.w = cosf( DEG2RAD( dyaw ) * 0.5f );

	// qy * q
	out->orientation.w = qy.w * q.w - qy.x * q.x - qy.y * q.y - qy.z * q.z;
	out->orientation.x = qy.w * q.x + qy.x * q.w + qy.y * q.z - qy.z * q.y;
	out->orientation.y = qy.w * q.y - qy.x * q.z + qy.y * q.w + qy.z * q.x;
	out->orientation.z = qy.w * q.z + qy.x * q.y - qy.y * q.x + qy.z * q.w;
	VR_LocalPitch( &out->orientation, dpitch );
}

/*
VR_HandTrace

Point trace against the world and brush entities (doors, lifts, trains),
ignoring studio models so hands don't snag on NPCs. On a hit, end is the
hit point moved off the surface by the hand's radius; returns the
surface normal in normal, or false if nothing was hit.
*/
static qboolean VR_HandTrace( const vec3_t start, vec3_t end, vec3_t normal )
{
	pmtrace_t tr = CL_TraceLine( (float *)start, end, PM_STUDIO_IGNORE );

	if( tr.fraction >= 1.0f && !tr.startsolid && !tr.allsolid )
		return false;

	VectorCopy( tr.plane.normal, normal );
	VectorMA( tr.endpos, VR_HAND_RADIUS, normal, end );
	return true;
}

/*
VR_MuzzleTable

Fallback when a weapon model's shape can't be read (no vertices, its idle
animation stored in a separate file): how far it reaches past the hand
along the aim, in game units. Others fall back to vr_weapon_length.
*/
static const struct
{
	const char *model;
	float length;
} vr_muzzle_table[] =
{
	{ "v_crowbar", 16.0f },
	{ "v_crossbow", 20.0f },
	{ "v_rpg", 20.0f },
	{ "v_hgun", 10.0f },
	{ "v_grenade", 4.0f },
	{ "v_satchel", 6.0f },
	{ "v_tripmine", 8.0f },
	{ "v_squeak", 6.0f },
};

/*
VR_WeaponTip

The point of a weapon model that reaches furthest forward (the end of
the barrel), in model space, from its real shape: the skeleton is posed
at the first frame of the first animation (the idle) and every vertex of
the default body is moved onto its bone. Neither the muzzle attachment
(often partway down the barrel, missing on the crossbow and RPG) nor the
model's bounding boxes (set by hand per animation) are reliable enough.
Runs once per weapon model, when it's first held.
*/
#define VR_MAX_TIP_BONES 128
static qboolean VR_WeaponTip( model_t *model, vec3_t tip )
{
	studiohdr_t *hdr = Mod_StudioExtradata( model );
	static matrix3x4 bones[VR_MAX_TIP_BONES];
	mstudiobodyparts_t *parts;
	qboolean found = false;
	int i, j;

	if( !VR_IdleBones( hdr, bones, VR_MAX_TIP_BONES ))
		return false;

	parts = (mstudiobodyparts_t *)((byte *)hdr + hdr->bodypartindex);
	for( i = 0; i < hdr->numbodyparts; i++ )
	{
		mstudiomodel_t *sub;
		const vec3_t *verts;
		const byte *vertbone;

		if( parts[i].nummodels <= 0 )
			continue;

		sub = (mstudiomodel_t *)((byte *)hdr + parts[i].modelindex); // the default body
		verts = (const vec3_t *)((byte *)hdr + sub->vertindex);
		vertbone = (const byte *)hdr + sub->vertinfoindex;

		for( j = 0; j < sub->numverts; j++ )
		{
			vec3_t v;

			if( vertbone[j] >= hdr->numbones )
				continue;

			Matrix3x4_VectorTransform( bones[vertbone[j]], verts[j], v );
			if( !found || v[0] > tip[0] )
			{
				VectorCopy( v, tip );
				found = true;
			}
		}
	}

	return found;
}

/*
VR_MeasureMuzzle

Where the end of the weapon is relative to the hand, in the hand's axes
(forward, right, up), for the barrel and head checks. Worked out once per
weapon model from its real shape (VR_WeaponTip); models whose shape
can't be read use VR_MuzzleTable or vr_weapon_length straight along the
aim.
*/
static void VR_MeasureMuzzle( void )
{
	static int grip_version = -1;
	cl_entity_t *view = &clgame.viewent;
	vec3_t tip;
	size_t i;
	int version = VR_GripVersion( );

	if( !view->model || view->model->type != mod_studio )
	{
		vr.muzzle_model = NULL;
		return;
	}

	if( view->model == vr.muzzle_model && version == grip_version )
		return;

	grip_version = version;
	vr.muzzle_model = view->model;
	VectorClear( vr.muzzle_local );

	if( VR_WeaponTip( view->model, tip ))
	{
		// where the grip puts the tip in the hand (vr_grip.c)
		VR_GripPoint( view->model, tip, vr.muzzle_local );
		vr.muzzle_measured = true;
		return;
	}

	vr.muzzle_measured = false;
	vr.muzzle_local[0] = Q_max( 0.0f, vr_weapon_length.value );
	for( i = 0; i < ARRAYSIZE( vr_muzzle_table ); i++ )
	{
		if( Q_stristr( view->model->name, vr_muzzle_table[i].model ))
			vr.muzzle_local[0] = vr_muzzle_table[i].length;
	}
}

// the muzzle's offset from a hand at angles, in world axes
static void VR_MuzzleOffset( const vec3_t angles, vec3_t out )
{
	vec3_t f, r, u;

	AngleVectors( angles, f, r, u );
	VectorScale( f, vr.muzzle_local[0], out );
	VectorMA( out, vr.muzzle_local[1], r, out );
	VectorMA( out, vr.muzzle_local[2], u, out );
}

/*
VR_HeadPush

Keeps a hand, or the weapon from just behind the grip to the muzzle, at
least a head radius away from the head center, so it can't be pushed
into the player's own face. Moves pos straight away from the head;
returns true if it had to.
*/
static qboolean VR_HeadPush( int hand, qboolean weapon, vec3_t pos )
{
	vec3_t a, b, ab, c, away, f;
	float t, d, radius = weapon ? VR_HEAD_RADIUS_GUN : VR_HEAD_RADIUS_HAND;

	VectorCopy( pos, a );
	VectorCopy( pos, b );
	if( weapon )
	{
		vec3_t muzzle;

		AngleVectors( vr.hand_angles[hand], f, NULL, NULL );
		VectorMA( pos, -VR_GUN_REAR, f, a );
		VR_MuzzleOffset( vr.hand_angles[hand], muzzle );
		VectorAdd( pos, muzzle, b );
	}

	// the point of a-b closest to the head
	VectorSubtract( b, a, ab );
	t = DotProduct( ab, ab );
	t = t > 0.0001f ? bound( 0.0f, ( DotProduct( vr.head_origin, ab ) - DotProduct( a, ab )) / t, 1.0f ) : 0.0f;
	VectorMA( a, t, ab, c );

	VectorSubtract( c, vr.head_origin, away );
	d = VectorLength( away );
	if( d >= radius )
		return false;

	if( d < 0.01f )
	{
		// dead center: push the hand away from the head instead
		VectorSubtract( pos, vr.head_origin, away );
		d = VectorLength( away );
		if( d < 0.01f )
		{
			AngleVectors( vr.head_angles, away, NULL, NULL );
			d = 1.0f;
		}
		VectorScale( away, 1.0f / d, away );
		VectorMA( pos, radius, away, pos );
		return true;
	}

	VectorMA( pos, ( radius - d ) / d, away, pos );
	return true;
}

/*
VR_CollideHand

Keeps the drawn hand out of walls (simplified Alyx style) and out of the
player's own head. The tracked position is vr.hand_tracked; what
everything else uses (the weapon model, where shots start, vr_info) is
vr.hand_origin, the drawn position:

- the target is the tracked position, pushed out of the head first.
- the hand moves from where it was drawn last frame toward the target;
  a wall stops it, and the rest of the move slides along the wall once,
  so a hand pressed into a wall can still move sideways.
- the gun hand also traces from the grip to the end of the barrel (from
  the weapon model's shape, see VR_MeasureMuzzle): if the barrel would go into a
  wall, the hand is pushed back along that line, so the muzzle stops at
  the surface and shots never start behind a wall. If that pushes the
  gun into the head, walls win.
- once the target is clear again, the drawn hand eases back to it
  instead of snapping: the gap between the drawn and the tracked hand
  shrinks, while the hand moves with the controller (easing toward the
  moving controller itself would trail behind it for as long as it moves,
  then snap when it stops).
- the move starts at the player's eyes instead (the collision box, which
  is never inside a wall) when there was no hand last frame, or the hands
  are more than VR_HAND_RESET apart: a snap turn, a teleport, a level
  change, or a door that closed on the hand.

Only the position changes; the hand keeps the tracked rotation.
*/
static void VR_CollideHand( int hand, qboolean weapon )
{
	vec3_t target, goal, anchor, end, normal, rest, gap;
	pmtrace_t tr;
	qboolean blocked = false;
	float d;

	vr.hand_blocked[hand] = false;
	vr.hand_at_head[hand] = false;

	// last frame's grip point snap isn't where the hand would have been
	if( vr.hand_snapped[hand] )
	{
		VectorCopy( vr.hand_unsnapped[hand], vr.hand_origin[hand] );
		vr.hand_snapped[hand] = false;
	}

	if( !vr_handcollide.value || cls.state != ca_active || !cl.worldmodel )
	{
		VectorCopy( vr.hand_tracked[hand], vr.hand_origin[hand] );
		vr.hand_prev_valid[hand] = false;
		vr.hand_separated[hand] = false;
		return;
	}

	VectorCopy( vr.hand_tracked[hand], target );
	vr.hand_at_head[hand] = VR_HeadPush( hand, weapon, target );

	// where the move starts: last frame's drawn hand if it's still usable
	if( vr.hand_prev_valid[hand] && VectorDistance( vr.hand_origin[hand], target ) < VR_HAND_RESET
		&& !CL_TraceLine( vr.hand_origin[hand], vr.hand_origin[hand], PM_STUDIO_IGNORE ).startsolid )
	{
		VectorCopy( vr.hand_origin[hand], anchor );
	}
	else
	{
		VectorCopy( cl.simorg, anchor );
		anchor[2] += cl.viewheight[2];
		vr.hand_separated[hand] = false;
	}

	// what's left of the gap the hand was held back by, between last
	// frame's drawn hand and last frame's target
	VectorSubtract( vr.hand_origin[hand], vr.hand_goal[hand], gap );
	VectorCopy( target, vr.hand_goal[hand] );

	VectorCopy( target, end );
	if( VR_HandTrace( anchor, end, normal ))
	{
		// slide the rest of the move along the wall, once
		blocked = true;
		VectorSubtract( target, end, rest );
		d = DotProduct( rest, normal );
		VectorMA( rest, -d, normal, rest );
		VectorCopy( end, anchor );
		VectorAdd( anchor, rest, end );
		VR_HandTrace( anchor, end, normal );
	}

	if( weapon )
	{
		// the barrel: push the hand back along grip -> muzzle until the muzzle is out
		vec3_t offset, muzzle, dir;
		float len;

		VR_MuzzleOffset( vr.hand_angles[hand], offset );
		len = VectorLength( offset );

		if( len > 0.1f )
		{
			VectorScale( offset, 1.0f / len, dir );
			VectorMA( end, len + VR_BARREL_MARGIN, dir, muzzle );
			tr = CL_TraceLine( end, muzzle, PM_STUDIO_IGNORE );

			if( tr.fraction < 1.0f && !tr.startsolid )
			{
				vec3_t back;

				blocked = true;
				VectorMA( end, -( 1.0f - tr.fraction ) * ( len + VR_BARREL_MARGIN ), dir, back );
				VectorCopy( end, anchor );
				VR_HandTrace( anchor, back, normal ); // never through a wall behind the hand
				VectorCopy( back, end );

				// pushed back into the face? move it out again, but walls win
				VectorCopy( end, back );
				if( VR_HeadPush( hand, weapon, back ))
				{
					VectorCopy( end, anchor );
					VR_HandTrace( anchor, back, normal );
					VectorCopy( back, end );
					vr.hand_at_head[hand] = true;
				}
			}
		}
	}

	if( blocked )
	{
		vr.hand_separated[hand] = true;
		vr.hand_blocked[hand] = true;
	}
	else if( vr.hand_separated[hand] )
	{
		// clear again: shrink the gap while following the controller's own
		// motion, only in frames where nothing blocks the hand (decaying it
		// against a wall pulls the hand in one frame and the wall pushes it
		// out the next: flicker)
		float k = 1.0f - expf( -(float)host.realframetime * VR_HAND_EASE );

		if( VectorLength( gap ) * ( 1.0f - k ) < 0.25f )
		{
			vr.hand_separated[hand] = false; // caught up
		}
		else
		{
			VectorMA( target, 1.0f - k, gap, goal );
			VectorCopy( target, anchor );
			VectorCopy( goal, end );
			VR_HandTrace( anchor, end, normal ); // never into a wall
		}
	}

	VectorCopy( end, vr.hand_origin[hand] );
	vr.hand_prev_valid[hand] = true;
}

// a hand-axes vector (forward, right, up) into world axes and back
static void VR_GunToWorld( const vec3_t f, const vec3_t r, const vec3_t u, const vec3_t in, vec3_t out )
{
	VectorScale( f, in[0], out );
	VectorMA( out, in[1], r, out );
	VectorMA( out, in[2], u, out );
}

static void VR_WorldToGun( const vec3_t f, const vec3_t r, const vec3_t u, const vec3_t in, vec3_t out )
{
	vec3_t t;

	VectorSet( t, DotProduct( in, f ), DotProduct( in, r ), DotProduct( in, u ));
	VectorCopy( t, out );
}

/*
VR_PushOutOfBox

Keeps a sphere of VR_OFFHAND_RADIUS at pos (gun axes) out of one box.
With the center outside the box it moves straight away from the nearest
point; with the center inside, it leaves through the face prev (last
frame's position) was beyond, so a hand pushed through a thin part
doesn't pop out the far side. Returns true if it moved pos.
*/
static qboolean VR_PushOutOfBox( const vr_weapon_box_t *box, vec3_t pos, const vec3_t prev, qboolean prev_valid )
{
	vec3_t d, p, q, pp;
	float dist, best = -1e9f;
	int j, axis = 0;
	qboolean inside = true;

	VectorSubtract( pos, box->center, d );
	for( j = 0; j < 3; j++ )
	{
		p[j] = DotProduct( d, box->axis[j] );
		q[j] = bound( -box->half[j], p[j], box->half[j] );
		if( q[j] != p[j] )
			inside = false;
	}

	if( !inside )
	{
		VectorSubtract( p, q, d );
		dist = VectorLength( d );
		if( dist >= VR_OFFHAND_RADIUS )
			return false;
		VectorMA( q, VR_OFFHAND_RADIUS / dist, d, p );
	}
	else
	{
		// the face the hand came through, or the nearest one
		if( prev_valid )
		{
			VectorSubtract( prev, box->center, d );
			for( j = 0; j < 3; j++ )
				pp[j] = DotProduct( d, box->axis[j] );
		}
		else VectorCopy( p, pp );

		for( j = 0; j < 3; j++ )
		{
			float out = fabsf( pp[j] ) - box->half[j];

			if( out > best )
			{
				best = out;
				axis = j;
			}
		}

		p[axis] = ( pp[axis] < 0.0f ? -1.0f : 1.0f ) * ( box->half[axis] + VR_OFFHAND_RADIUS );
	}

	VectorCopy( box->center, pos );
	for( j = 0; j < 3; j++ )
		VectorMA( pos, p[j], box->axis[j], pos );
	return true;
}

// a vector turned around a unit axis (Rodrigues)
static void VR_RotateAround( const vec3_t v, const vec3_t axis, float c, float s, vec3_t out )
{
	vec3_t kv;
	float kd = DotProduct( axis, v ) * ( 1.0f - c );

	CrossProduct( axis, v, kv );
	out[0] = v[0] * c + kv[0] * s + axis[0] * kd;
	out[1] = v[1] * c + kv[1] * s + axis[1] * kd;
	out[2] = v[2] * c + kv[2] * s + axis[2] * kd;
}

/*
VR_TwoHandedAim

The left hand holds a grab point (in the gun's axes): turn the gun, the
shortest way, so that grab point lies on the line from the right grip to
the left controller. The roll stays the right hand's. Shots follow,
because they use the right hand's angles. The right hand's wall check
then runs again with the new angles, so the barrel still stops at walls.
Skipped for a grab point too close to the grip to steer with, or with
the controller behind the grip. Returns true if it turned the gun.
*/
#define VR_TWOHAND_MIN 2.0f // game units: grab points closer to the grip than this don't steer

static qboolean VR_TwoHandedAim( const vec3_t grab )
{
	const int gun = VR_HAND_RIGHT, off = VR_HAND_LEFT;
	vec3_t f, r, u, a, b, axis, nf, nr, nu;
	float s, c;

	if( !vr_twohanded.value || VectorLength( grab ) < VR_TWOHAND_MIN )
		return false;

	AngleVectors( vr.hand_angles[gun], f, r, u );
	VR_GunToWorld( f, r, u, grab, a ); // where the grab point is now, from the grip
	VectorSubtract( vr.hand_tracked[off], vr.hand_origin[gun], b ); // where the controller is
	if( VectorNormalizeLength( b ) < VR_TWOHAND_MIN )
		return false;
	VectorNormalize( a );

	c = DotProduct( a, b );
	if( c < 0.0f )
		return false; // the controller is behind the grip

	CrossProduct( a, b, axis );
	s = VectorLength( axis );
	if( s < 0.0001f )
		return true; // already in line
	VectorScale( axis, 1.0f / s, axis );

	VR_RotateAround( f, axis, c, s, nf );
	VR_RotateAround( r, axis, c, s, nr );
	VR_RotateAround( u, axis, c, s, nu );
	VectorsAngles( nf, nr, nu, vr.hand_angles[gun] );

	VR_CollideHand( gun, true );
	return true;
}

/*
VR_UpdateRecoil

Once a frame, before the gun hand is placed. The client's weapon events
add Half-Life's per-shot punch (degrees) to vr_recoil_pending (see
V_PunchAxis in hlsdk's view.cpp); each shot gives a critically damped
spring a kick: the barrel up by the punch, a little sideways at random,
and back by VR_RECOIL_BACK per degree. The spring peaks after about
1/VR_RECOIL_OMEGA seconds and settles in about 0.15 s, so at the MP5's
10 shots a second the kicks only add up a little (a lower omega makes
automatic fire climb more). Fixed small steps keep it the same at any
frame rate.
*/
#define VR_RECOIL_OMEGA 30.0f // 1/s, the spring's speed
#define VR_RECOIL_BACK  0.4f  // game units back per degree of punch
#define VR_RECOIL_MAX_UP   20.0f // degrees
#define VR_RECOIL_MAX_SIDE 8.0f  // degrees
#define VR_RECOIL_MAX_BACK 4.0f  // game units (~10 cm)

static void VR_UpdateRecoil( void )
{
	const float limit[3] = { VR_RECOIL_MAX_UP, VR_RECOIL_MAX_SIDE, VR_RECOIL_MAX_BACK };
	float dt = bound( 0.0f, (float)host.realframetime, 0.1f );
	float punch = vr_recoil_pending.value;
	int i;

	vr_recoil_pending.value = 0.0f; // taken; only the value is shared

	VR_HapticRecoil( punch, vr.grab_point >= 0 );

	if( punch > 0.0f && vr_recoil.value > 0.0f )
	{
		// from rest, a spring kicked with v peaks at v / (omega * e)
		const float k = vr_recoil.value * punch * VR_RECOIL_OMEGA * 2.71828f;

		vr.recoil_vel[0] += k;
		vr.recoil_vel[1] += k * COM_RandomFloat( -0.25f, 0.25f );
		vr.recoil_vel[2] += Q_min( vr_recoil.value * punch * VR_RECOIL_BACK, VR_RECOIL_MAX_BACK ) * VR_RECOIL_OMEGA * 2.71828f;
	}

	while( dt > 0.0f )
	{
		float h = Q_min( dt, 0.004f );

		for( i = 0; i < 3; i++ )
		{
			vr.recoil_vel[i] += ( -VR_RECOIL_OMEGA * VR_RECOIL_OMEGA * vr.recoil[i] - 2.0f * VR_RECOIL_OMEGA * vr.recoil_vel[i] ) * h;
			vr.recoil[i] += vr.recoil_vel[i] * h;
		}
		dt -= h;
	}

	for( i = 0; i < 3; i++ )
	{
		if( fabsf( vr.recoil[i] ) > limit[i] )
		{
			vr.recoil[i] = vr.recoil[i] > 0.0f ? limit[i] : -limit[i];
			vr.recoil_vel[i] = 0.0f;
		}
	}
}

/*
VR_ApplyRecoil

The kick on the gun hand, before its wall check: the barrel turns up
around the gun's own right axis and sideways around its up axis, both
about the grip, and the grip moves back along the barrel. It changes the
hand's angles, so the next shots aim with the kick, like Half-Life's
punch did.
*/
static void VR_ApplyRecoil( int hand )
{
	vec3_t f, r, u, nf, nr, nu;
	float a;

	if( VectorIsNull( vr.recoil ))
		return;

	AngleVectors( vr.hand_angles[hand], f, r, u );

	// back first, along the barrel before it turns
	VectorMA( vr.hand_tracked[hand], -vr.recoil[2], f, vr.hand_tracked[hand] );

	// barrel up: around the right axis (right x forward = up in Quake's axes)
	a = DEG2RAD( vr.recoil[0] );
	VR_RotateAround( f, r, cosf( a ), sinf( a ), nf );
	VR_RotateAround( u, r, cosf( a ), sinf( a ), nu );
	VectorCopy( r, nr );

	// sideways: around the gun's (turned) up axis
	a = DEG2RAD( vr.recoil[1] );
	VR_RotateAround( nf, nu, cosf( a ), sinf( a ), f );
	VR_RotateAround( nr, nu, cosf( a ), sinf( a ), r );

	VectorsAngles( f, r, nu, vr.hand_angles[hand] );
}

// how far the left controller is from holding the grab point: along the
// line from the grip while aiming with two hands (steering doesn't count),
// else straight
static float VR_GrabDistance( const vec3_t tracked, const vec3_t grab )
{
	float lt = VectorLength( tracked ), lg = VectorLength( grab );

	if( vr_twohanded.value && lg >= VR_TWOHAND_MIN && lt > 0.0001f && DotProduct( tracked, grab ) > 0.0f )
		return fabsf( lt - lg );
	return VectorDistance( tracked, grab );
}

/*
VR_OffhandWeapon

After both hands are placed: the left hand and the weapon in the right
hand, for our VR weapon models (VR_WeaponShape; Half-Life's own models
include their arms, so they're left alone).

- On a grab point: the left hand sits on it, turned and posed as the
  grab point says, and moves with the gun. It takes hold when the
  controller comes within the grab point's radius while grip is squeezed
  (or right away with vr_grab_needgrip 0), and lets go when grip is
  released or the controller is pulled VR_GRAB_BREAK further away.
- Reaching for a grab point (the controller within its radius): no
  collision, so the hand can get there.
- Otherwise the palm is kept out of the gun's boxes (VR_PushOutOfBox),
  with walls winning over the gun.

Moving the drawn hand marks it separated, so VR_CollideHand eases it back
to the controller next frame instead of snapping.
*/
static void VR_OffhandWeapon( void )
{
	const int off = VR_HAND_LEFT, gun = VR_HAND_RIGHT;
	const model_t *model = clgame.viewent.model;
	const vr_weapon_shape_t *shape;
	vec3_t f, r, u, rel, tracked, pos, world, normal;
	float trigger, squeeze, best;
	qboolean moved = false;
	int i, iter;

	vr.hand_pose[off] = vr.hand_pose[gun] = -1;
	vr.grab_near = -1;
	vr.twohanded = false;
	vr.offhand_on_gun = false;

	// a hand on a ladder leaves the gun alone
	if( VR_ClimbHolding( off ))
	{
		vr.grab_point = -1;
		vr.offhand_prev_valid = false;
		return;
	}

	// a hand holding ammo goes to the magazine well, through the gun if need be
	if( VR_ReloadHolding( ))
	{
		vr.grab_point = -1;
		vr.offhand_prev_valid = false;
		vr.hand_pose[off] = VR_ReloadHandPose( );
		return;
	}

	if( !vr_weaponcollide.value || !vr_handweapon.value || !vr.hand_valid[off] || !vr.hand_valid[gun]
		|| !Cvar_VariableValue( "r_drawviewmodel" ) || !( shape = VR_WeaponShape( model )))
	{
		vr.grab_point = -1;
		vr.grab_model = NULL;
		vr.offhand_prev_valid = false;
		return;
	}

	if( model != vr.grab_model )
	{
		vr.grab_model = model;
		vr.grab_point = -1;
		vr.offhand_prev_valid = false;
	}

	AngleVectors( vr.hand_angles[gun], f, r, u );
	VectorSubtract( vr.hand_tracked[off], vr.hand_origin[gun], rel );
	VR_WorldToGun( f, r, u, rel, tracked );
	VR_HandFingers( off, &trigger, &squeeze );

	// let go?
	if( vr.grab_point >= 0 )
	{
		const vr_grab_point_t *g = &shape->grabs[vr.grab_point];

		if( VR_GrabDistance( tracked, g->origin ) > g->radius + VR_GRAB_BREAK
			|| ( vr_grab_needgrip.value && squeeze < VR_GRAB_LET_GO ))
			vr.grab_point = -1;
	}

	// the nearest grab point in reach
	best = 1e9f;
	for( i = 0; i < shape->num_grabs; i++ )
	{
		float d = VectorDistance( tracked, shape->grabs[i].origin );

		if( d < shape->grabs[i].radius && d < best )
		{
			best = d;
			vr.grab_near = i;
		}
	}

	if( vr.grab_point < 0 && vr.grab_near >= 0 && ( !vr_grab_needgrip.value || squeeze >= VR_GRAB_HOLD ))
	{
		vr.grab_point = vr.grab_near;
		VR_HapticPlay( off, VR_HAP_GRAB, 1.0f );
	}

	if( vr.grab_point >= 0 )
	{
		const vr_grab_point_t *g = &shape->grabs[vr.grab_point];
		vec3_t lf, lr, lu, wf, wr, wu;

		// two hands: the gun turns toward the left controller first
		vr.twohanded = VR_TwoHandedAim( g->origin );
		if( vr.twohanded )
			AngleVectors( vr.hand_angles[gun], f, r, u );

		VR_GunToWorld( f, r, u, g->origin, world );
		VectorAdd( vr.hand_origin[gun], world, vr.hand_origin[off] );

		// the grab point's angles are relative to the gun
		AngleVectors( g->angles, lf, lr, lu );
		VR_GunToWorld( f, r, u, lf, wf );
		VR_GunToWorld( f, r, u, lr, wr );
		VR_GunToWorld( f, r, u, lu, wu );
		VectorsAngles( wf, wr, wu, vr.hand_angles[off] );

		vr.hand_pose[off] = g->seq;
		vr.hand_separated[off] = true;
		VectorCopy( g->origin, vr.offhand_prev );
		vr.offhand_prev_valid = true;
		return;
	}

	VectorSubtract( vr.hand_origin[off], vr.hand_origin[gun], rel );
	VR_WorldToGun( f, r, u, rel, pos );

	if( vr.grab_near < 0 )
	{
		// twice, for a hand between two boxes
		for( iter = 0; iter < 2; iter++ )
		{
			for( i = 0; i < shape->num_boxes; i++ )
			{
				if( VR_PushOutOfBox( &shape->boxes[i], pos, vr.offhand_prev, vr.offhand_prev_valid ))
					moved = true;
			}
		}
	}

	if( moved )
	{
		// walls win: from where the wall check left the hand to the pushed place
		VR_GunToWorld( f, r, u, pos, world );
		VectorAdd( vr.hand_origin[gun], world, world );
		VR_HandTrace( vr.hand_origin[off], world, normal );
		VectorCopy( world, vr.hand_origin[off] );

		vr.hand_separated[off] = true;
		vr.offhand_on_gun = true;

		VectorSubtract( vr.hand_origin[off], vr.hand_origin[gun], rel );
		VR_WorldToGun( f, r, u, rel, pos );
	}

	VectorCopy( pos, vr.offhand_prev );
	vr.offhand_prev_valid = true;
}

/*
VR_WallHaptics

A knock when a hand or the barrel runs into a wall (vr.hand_blocked
turning on), once it had been clear for VR_WALL_REARM, so a hand
scraping along a wall or jittering at its surface doesn't buzz on and
off.
*/
#define VR_WALL_REARM 0.15 // seconds

static void VR_WallHaptics( void )
{
	static qboolean was_blocked[2];
	static double clear_since[2];

	for( int hand = 0; hand < 2; hand++ )
	{
		qboolean blocked = vr.hand_valid[hand] && vr.hand_blocked[hand];

		if( blocked && !was_blocked[hand] && host.realtime - clear_since[hand] >= VR_WALL_REARM )
			VR_HapticPlay( hand, VR_HAP_IMPACT, 1.0f );
		if( !blocked && was_blocked[hand] )
			clear_since[hand] = host.realtime;
		was_blocked[hand] = blocked;
	}
}

/*
VR_PublishTouch

For pressing buttons and turning wheels by hand (hlsdk's
CBasePlayer::VR_TouchWorld, on the server in this process): each hand's
touch point goes into the vr_touch_* values, relative to the player
origin. That's the fingertip (VR_FINGER_REACH ahead of the drawn grip),
or for the right hand holding a weapon the end of its barrel, both from
the drawn hands, so walls stop them. A hand is free when it holds
nothing (no gun, ammo, grab point or ladder); a free hand charges at a
health or HEV charger it rests on, and a free hand gripping can take
hold of a wheel, pick up an item or drag a crate. The same points at the
controllers go into vr_reach_*: how far a free hand went past a crate's
surface pushes it. Also plays the buzz the game asked for when a touch
pressed something, the soft pulse of each charger tick and the knock of
a melee hit. Also the end of the held weapon where the controller is,
for physical melee (hlsdk's CCrowbar::VR_Melee), in vr_melee_*, and the
head center and forward, for retinal scanners, in vr_head_*. Values
only: nothing is allocated.
*/
#define VR_FINGER_REACH 3.5f // game units (~9 cm) from the grip to the index fingertip, pointing

// a hand is free when it holds nothing: no gun, ammo, weapon grab point or ladder
static qboolean VR_HandFree( int hand, qboolean gun )
{
	if( VR_ClimbHolding( hand ))
		return false;
	if( hand == VR_HAND_RIGHT )
		return !gun;
	return !VR_ReloadHolding( ) && vr.grab_point < 0;
}

static void VR_PublishTouch( qboolean gun, float body_yaw )
{
	static convar_t *const points[2][3] = { { &vr_touch_lx, &vr_touch_ly, &vr_touch_lz }, { &vr_touch_rx, &vr_touch_ry, &vr_touch_rz } };
	static convar_t *const reach[2][3] = { { &vr_reach_lx, &vr_reach_ly, &vr_reach_lz }, { &vr_reach_rx, &vr_reach_ry, &vr_reach_rz } };
	static convar_t *const reach_angles[2][3] = { { &vr_reach_lpitch, &vr_reach_lyaw, &vr_reach_lroll }, { &vr_reach_rpitch, &vr_reach_ryaw, &vr_reach_rroll } };
	int flags = 0, haptic = (int)vr_touch_haptic.value;

	vr_touch_haptic.value = 0.0f;
	for( int hand = 0; hand < 2; hand++ )
	{
		vec3_t p, ofs;
		float trigger, squeeze;
		qboolean free;

		if( haptic & ( 16 << hand ))
			VR_HapticPlay( hand, VR_HAP_KNOCK, 1.0f );
		else if( haptic & ( 1 << hand ))
			VR_HapticPlay( hand, VR_HAP_TOUCH, 1.0f );
		else if( haptic & ( 4 << hand ))
			VR_HapticPlay( hand, VR_HAP_SOFT, 1.0f );

		if( !vr_touchbuttons.value || cls.state != ca_active || !vr.hand_valid[hand] || VR_ClimbHolding( hand ))
			continue;

		if( hand == VR_HAND_RIGHT && gun )
		{
			VR_MuzzleOffset( vr.hand_angles[hand], ofs );
			free = false;
		}
		else
		{
			vec3_t f;

			AngleVectors( vr.hand_angles[hand], f, NULL, NULL );
			VectorScale( f, VR_FINGER_REACH, ofs );
			free = VR_HandFree( hand, gun );
		}
		VectorAdd( vr.hand_origin[hand], ofs, p );

		points[hand][0]->value = p[0] - cl.simorg[0];
		points[hand][1]->value = p[1] - cl.simorg[1];
		points[hand][2]->value = p[2] - cl.simorg[2];
		flags |= 1 << hand;

		// the same point at the controller: a hand pushed into a crate stops
		// at its surface, and how far the controller went past it pushes it
		// (turned like the controller, not like a hand held on a grip point)
		if( vr.hand_snapped[hand] && !( hand == VR_HAND_RIGHT && gun ))
		{
			vec3_t f;

			AngleVectors( vr.hand_unsnapped_angles[hand], f, NULL, NULL );
			VectorScale( f, VR_FINGER_REACH, ofs );
		}
		VectorAdd( vr.hand_tracked[hand], ofs, p );
		reach[hand][0]->value = p[0] - cl.simorg[0];
		reach[hand][1]->value = p[1] - cl.simorg[1];
		reach[hand][2]->value = p[2] - cl.simorg[2];

		// the controller's own rotation, for small wheels turned by the wrist
		{
			const float *a = vr.hand_snapped[hand] ? vr.hand_unsnapped_angles[hand] : vr.hand_angles[hand];

			reach_angles[hand][0]->value = a[PITCH];
			reach_angles[hand][1]->value = a[YAW];
			reach_angles[hand][2]->value = a[ROLL];
			flags |= 256;
		}

		VR_HandFingers( hand, &trigger, &squeeze );
		if( free )
			flags |= 16 << hand;
		if( free && squeeze >= 0.6f )
			flags |= 4 << hand;
	}

	// the end of the held weapon for melee: from the controller, so it goes
	// into what it's swung at (the drawn weapon stops at walls), and how fast
	// it moves in the body's axes, so a snap turn or the player moving isn't a swing
	vr_melee_v.value = 0.0f;
	if( gun && vr_melee.value && cls.state == ca_active && !VR_ClimbHolding( VR_HAND_RIGHT ))
	{
		vec3_t ofs, local, rel;
		float s = sinf( DEG2RAD( body_yaw )), c = cosf( DEG2RAD( body_yaw ));

		VR_MuzzleOffset( vr.hand_angles[VR_HAND_RIGHT], ofs );
		VectorAdd( vr.hand_tracked[VR_HAND_RIGHT], ofs, ofs );
		VectorSubtract( ofs, cl.simorg, ofs );
		vr_melee_x.value = ofs[0];
		vr_melee_y.value = ofs[1];
		vr_melee_z.value = ofs[2];
		flags |= 64;

		// sideways, the speed is against the body's origin (what the swish and the
		// damage were tuned on; a lean or a step moves the head with the hand);
		// up and down it's against the head, because ducking (the crouch flick),
		// mantling and stairs shift the origin under a hand that isn't swinging,
		// and that made a swing that swished
		rel[0] = ofs[0];
		rel[1] = ofs[1];
		rel[2] = ofs[2] + cl.simorg[2] - vr.head_origin[2];
		local[0] = rel[0] * c + rel[1] * s;
		local[1] = rel[1] * c - rel[0] * s;
		local[2] = rel[2];
		if( vr.melee_prev_valid && vr.frame_step_valid && vr.frame_step > 0.0 )
			vr_melee_v.value = VectorDistance( local, vr.melee_prev ) / ( vr.frame_step * Q_max( 1.0f, vr_worldscale.value ));
		VectorCopy( local, vr.melee_prev );
		vr.melee_prev_valid = true;
	}
	else
	{
		vr.melee_prev_valid = false;
	}
	// the head, for retinal scanners
	if( vr_touchbuttons.value && cls.state == ca_active )
	{
		vec3_t f;

		AngleVectors( vr.head_angles, f, NULL, NULL );
		vr_head_x.value = vr.head_origin[0] - cl.simorg[0];
		vr_head_y.value = vr.head_origin[1] - cl.simorg[1];
		vr_head_z.value = vr.head_origin[2] - cl.simorg[2];
		vr_head_fx.value = f[0];
		vr_head_fy.value = f[1];
		vr_head_fz.value = f[2];
		flags |= 128;
	}
	vr_touch_flags.value = (float)flags;
}

/*
VR_SnapHands

Grip points, like Half-Life: Alyx's: only what the hand holds takes it off
the controller. The game (hlsdk's VR_PublishSnaps, which decides when a hand
takes hold and when the controller has gone far enough away to let go) says
where a hand holding a lever or wheel goes and how it's turned, in the
vr_snap_* values: it moves and turns onto the handle over VR_SNAP_IN
seconds, then ignores the controller's position and rotation, a fist on
the bar. Let go, it's back at the controller at once. A free hand near a
button keeps following the controller and only points its finger, by the
weight the game sends (Alyx's prop_handpose). Runs after everything else
has placed the hands, and VR_CollideHand puts the unsnapped position back
next frame, so the wall checks and their easing never see the snap.
*/
#define VR_SNAP_IN 0.1f

static void VR_SnapHands( qboolean gun )
{
	static convar_t *const snap[2][9] = {
		{ &vr_snap_lx, &vr_snap_ly, &vr_snap_lz, &vr_snap_lfx, &vr_snap_lfy, &vr_snap_lfz, &vr_snap_lux, &vr_snap_luy, &vr_snap_luz },
		{ &vr_snap_rx, &vr_snap_ry, &vr_snap_rz, &vr_snap_rfx, &vr_snap_rfy, &vr_snap_rfz, &vr_snap_rux, &vr_snap_ruy, &vr_snap_ruz } };
	static convar_t *const point[2] = { &vr_snap_lw, &vr_snap_rw };
	int flags = (int)vr_snap_flags.value;

	for( int hand = 0; hand < 2; hand++ )
	{
		vec3_t target, tf, tu, f, r, u;
		qboolean active = vr.hand_valid[hand] && VR_HandFree( hand, gun ) && vr_touchsnap.value && vr_touchbuttons.value && cls.state == ca_active;
		float k;

		// near a button: the finger points, the hand stays with the controller
		vr.point_weight[hand] = active && ( flags & ( 1 << hand )) ? bound( 0.0f, point[hand]->value, 1.0f ) : 0.0f;
		VR_SetHandPoint( hand, vr.point_weight[hand] );

		if( !active || !( flags & ( 4 << hand )))
		{
			vr.snap_blend[hand] = 0.0f; // back to the controller at once
			continue;
		}

		target[0] = cl.simorg[0] + snap[hand][0]->value;
		target[1] = cl.simorg[1] + snap[hand][1]->value;
		target[2] = cl.simorg[2] + snap[hand][2]->value;
		tf[0] = snap[hand][3]->value;
		tf[1] = snap[hand][4]->value;
		tf[2] = snap[hand][5]->value;
		tu[0] = snap[hand][6]->value;
		tu[1] = snap[hand][7]->value;
		tu[2] = snap[hand][8]->value;
		if( VectorNormalizeLength( tf ) < 0.5f || VectorNormalizeLength( tu ) < 0.5f )
		{
			vr.snap_blend[hand] = 0.0f;
			continue;
		}

		vr.snap_blend[hand] = Q_min( 1.0f, vr.snap_blend[hand] + (float)host.realframetime / VR_SNAP_IN );
		k = vr.snap_blend[hand];
		k = k * k * ( 3.0f - 2.0f * k );

		VectorCopy( vr.hand_origin[hand], vr.hand_unsnapped[hand] );
		VectorCopy( vr.hand_angles[hand], vr.hand_unsnapped_angles[hand] );
		VectorLerp( vr.hand_unsnapped[hand], k, target, vr.hand_origin[hand] );

		// turned from the controller's rotation to the handle's: forward and up
		// blended, then squared up again
		AngleVectors( vr.hand_unsnapped_angles[hand], f, r, u );
		VectorLerp( f, k, tf, f );
		VectorLerp( u, k, tu, u );
		VectorNormalize( f );
		CrossProduct( f, u, r );
		if( VectorNormalizeLength( r ) < 0.001f )
		{
			VectorCopy( tf, f );
			CrossProduct( tf, tu, r );
			VectorNormalize( r );
		}
		CrossProduct( r, f, u );
		VectorsAngles( f, r, u, vr.hand_angles[hand] );

		vr.hand_snapped[hand] = true;
		vr.hand_pose[hand] = VR_POSE_FIST;
	}
}

/*
VR_UpdateHands

Both hands in the world for this frame, placed exactly like the eyes
(player's feet + room gap + pose relative to the head, turned by the
player's yaw): the grip pose gives the position, the aim pose the
direction. Then the weapon model goes into the right hand, placed and
turned by its grip (vr_grip.c) so the model's grip point lands in the hand.
That replaces the client's camera-relative placement, view bob and sway
included.
*/
static void VR_UpdateHands( const ref_viewpass_t *rvp, const vec3_t head )
{
	int hand;
	const model_t *held = NULL; // Half-Life's weapon model in the right hand, for the hand's grip

	// hold our own VR model instead of Half-Life's where there is one;
	// V_SetupViewModel sets the original again every frame
	if( vr_handweapon.value && vr.hand_valid[VR_HAND_RIGHT] )
	{
		model_t *vrmodel = VR_WeaponModel( clgame.viewent.model );

		held = clgame.viewent.model;
		if( vrmodel )
			clgame.viewent.model = vrmodel;
	}

	// the right hand holds on to a ladder instead of the gun (it can't shoot then)
	if( VR_ClimbHolding( VR_HAND_RIGHT ))
	{
		clgame.viewent.model = NULL;
		held = NULL;
	}

	VR_MeasureMuzzle( ); // once per weapon model
	VR_UpdateRecoil( ); // once per frame

	// the right hand first, so vr_debug_offhand can place the left one from it
	for( int n = 0; n < 2; n++ )
	{
		XrPosef grip, aim;
		vec3_t dummy;
		float dyaw, dpitch;

		hand = n ? VR_HAND_LEFT : VR_HAND_RIGHT;

		if( VR_DebugHands( &dyaw, &dpitch ))
		{
			VR_FakeHandPose( hand, &grip );
			VR_FakeAimPose( hand, dyaw, dpitch, &aim );
		}
		else if( !VR_GetHandPose( hand, VR_POSE_GRIP, vr.display_time, vr.space, &grip )
			|| !VR_GetHandPose( hand, VR_POSE_AIM, vr.display_time, vr.space, &aim ))
		{
			vr.hand_valid[hand] = false;
			vr.hand_prev_valid[hand] = false;
			continue;
		}

		// the aim pose points along the controller, not the forearm: vr_handpitch tips
		// the hand forward around the grip point (the menu's laser keeps the raw aim)
		if( vr_handpitch.value )
			VR_LocalPitch( &aim.orientation, -vr_handpitch.value );

		VR_EyeView( rvp, &grip, head, vr.hand_tracked[hand], dummy );
		VR_EyeView( rvp, &aim, head, dummy, vr.hand_angles[hand] );
		vr.hand_play_yaw[hand] = vr.hand_angles[hand][YAW] - rvp->viewangles[YAW];
		vr.hand_pitch[hand] = -vr.hand_angles[hand][PITCH]; // view angles look down with positive pitch
		vr.hand_valid[hand] = true;

		if( hand == VR_HAND_LEFT && vr.hand_valid[VR_HAND_RIGHT] && VR_DebugHands( NULL, NULL ) && vr_debug_offhand.string[0] )
		{
			vec3_t o = { 0.0f, 0.0f, 0.0f }, f, r, u, ofs;

			sscanf( vr_debug_offhand.string, "%f %f %f", &o[0], &o[1], &o[2] );
			AngleVectors( vr.hand_angles[VR_HAND_RIGHT], f, r, u );
			VR_GunToWorld( f, r, u, o, ofs );
			VectorAdd( vr.hand_tracked[VR_HAND_RIGHT], ofs, vr.hand_tracked[hand] );
		}

		// the gun hand takes the shots' kick before its wall check
		if( hand == VR_HAND_RIGHT && vr_handweapon.value && clgame.viewent.model )
			VR_ApplyRecoil( hand );

		VR_CollideHand( hand, hand == VR_HAND_RIGHT && vr_handweapon.value && clgame.viewent.model );
	}

	// take hold of ladders and let go of them (the left hand's grip may already be the gun's or the ammo's)
	VR_UpdateClimb( vr.hand_valid, (const vec3_t *)vr.hand_tracked, (const vec3_t *)vr.hand_origin, vr.head_origin, vr.head_angles[YAW],
		VR_ReloadHolding( ) || vr.grab_point >= 0 || vr.grab_near >= 0 );

	// ammo from over the shoulder into the gun (head center already placed)
	VR_UpdateReload( held, clgame.viewent.model, held && vr.hand_valid[VR_HAND_RIGHT] && Cvar_VariableValue( "r_drawviewmodel" ),
		vr.hand_origin[VR_HAND_RIGHT], vr.hand_angles[VR_HAND_RIGHT],
		vr.hand_valid[VR_HAND_LEFT] && !VR_ClimbHolding( VR_HAND_LEFT ), vr.hand_tracked[VR_HAND_LEFT], vr.head_origin, vr.head_angles[YAW] );

	VR_OffhandWeapon( );

	// vr_grip_edit: the left grip moves the gun in the right hand
	if( vr_handweapon.value && vr.hand_valid[VR_HAND_RIGHT] )
	{
		float trigger, squeeze;

		VR_HandFingers( VR_HAND_LEFT, &trigger, &squeeze );
		VR_GripEdit( clgame.viewent.model, vr.hand_origin[VR_HAND_RIGHT], vr.hand_angles[VR_HAND_RIGHT],
			vr.hand_valid[VR_HAND_LEFT], vr.hand_tracked[VR_HAND_LEFT], vr.hand_angles[VR_HAND_LEFT], squeeze );
	}

	// a hand on a ladder is a fist
	for( hand = 0; hand < 2; hand++ )
	{
		if( VR_ClimbHolding( hand ))
			vr.hand_pose[hand] = VR_POSE_FIST;
	}

	// free hands onto the grip points of the buttons and levers they're at
	VR_SnapHands( clgame.viewent.model && vr_handweapon.value && vr.hand_valid[VR_HAND_RIGHT] );

	if( vr_handweapon.value && vr.hand_valid[VR_HAND_RIGHT] )
	{
		cl_entity_t *view = &clgame.viewent;

		// each of Half-Life's models has its own grip (vr_grip.c); our VR
		// models have their origin where the hand grips them
		VR_PlaceWeapon( view->model, vr.hand_origin[VR_HAND_RIGHT], vr.hand_angles[VR_HAND_RIGHT], view->origin, view->angles );

		// models use the opposite pitch sign from view angles (the renderer's
		// "stupid quake bug" flip, V_CalcGunAngle negates it the same way)
		view->angles[PITCH] = -view->angles[PITCH];

		// the client (V_CalcGunAngle, V_CalcRefdef with cl_viewbob) also puts its
		// bobbing camera transform into the interpolation fields, and parts of
		// the drawing use those: overwrite them too, or walking tilts the gun
		VectorCopy( view->origin, view->curstate.origin );
		VectorCopy( view->origin, view->latched.prevorigin );
		VectorCopy( view->angles, view->curstate.angles );
		VectorCopy( view->angles, view->latched.prevangles );
	}

	// the hands go where the tracked hands are; the right one grips the weapon
	if( !vr_handweapon.value || !vr.hand_valid[VR_HAND_RIGHT] || !Cvar_VariableValue( "r_drawviewmodel" ))
		held = NULL;
	VR_AddHands( vr.hand_valid, (const vec3_t *)vr.hand_origin, (const vec3_t *)vr.hand_angles, held, vr.hand_pose );
	// not while the hand is busy: on the gun, on a ladder or holding ammo
	VR_UpdateHandScreen( vr.hand_valid[VR_HAND_LEFT] && vr.grab_point < 0 && !VR_ClimbHolding( VR_HAND_LEFT ) && !VR_ReloadHolding( ) && !VR_MenuOpen( ),
		vr.hand_origin[VR_HAND_LEFT], vr.hand_angles[VR_HAND_LEFT], vr.head_origin, vr.head_angles );
	VR_WallHaptics( );

	// the wheel takes the right hand's place: no gun drawn over it, and no
	// melee or muzzle touch while the hand moves to pick. V_SetupViewModel
	// puts the model back every frame.
	if( VR_WheelOpen( ) && VR_WheelHand( ) == VR_HAND_RIGHT )
		clgame.viewent.model = NULL;

	VR_PublishTouch( clgame.viewent.model && vr_handweapon.value && vr.hand_valid[VR_HAND_RIGHT], rvp->viewangles[YAW] );
	if( vr.hand_valid[VR_HAND_LEFT] )
		VR_AddHeldAmmo( vr.hand_origin[VR_HAND_LEFT], vr.hand_angles[VR_HAND_LEFT] );
}

/*
VR_UpdateFlashlight

Half-Life's flashlight in VR. The game keeps it as it was: impulse 100
toggles it, the battery drains, the sounds play, and the player gets
EF_DIMLIGHT. CL_UpdateFlashlight then lights the spot the desktop camera
looks at, which isn't where the headset looks. Here, after the head is
placed and before the eyes are drawn, the same light (same key) is moved
to where the real head looks, like the HEV suit's headlamp, with no frame
of lag. Trace, falloff and size are CL_UpdateFlashlight's.
*/
#define VR_FLASHLIGHT_DISTANCE 2000.0f // CL_UpdateFlashlight's FLASHLIGHT_DISTANCE

/*
VR_HeadlampZone

The flashlight switches like a headlamp: the left trigger pulled with the
left controller beside the left temple (vr_input.c). True while the
controller is in that zone. Uses the last placed hands and head, so the
frame before's.
*/
#define VR_HEADLAMP_SIDE   5.0f // game units (~13 cm) left of the head center: the palm with the fingers at the temple
#define VR_HEADLAMP_RADIUS 7.0f // game units (~18 cm) around that: the whole side of the head, a fist near the ear counts too

qboolean VR_HeadlampZone( void )
{
	vec3_t right, spot;

	if( !vr.hand_valid[VR_HAND_LEFT] || cls.state != ca_active )
		return false;

	AngleVectors( vr.head_angles, NULL, right, NULL );
	VectorMA( vr.head_origin, -VR_HEADLAMP_SIDE, right, spot );
	return VectorDistance( vr.hand_tracked[VR_HAND_LEFT], spot ) < VR_HEADLAMP_RADIUS;
}

static void VR_UpdateFlashlight( void )
{
	cl_entity_t *player = CL_GetLocalPlayer( );
	vec3_t src, forward, end;
	cl_entity_t *hit = NULL;
	pmtrace_t tr;
	dlight_t *dl;
	float falloff;

	vr.flashlight_on = false;

	if( !player || cls.state != ca_active || Host_IsQuakeCompatible( )
		|| !FBitSet( player->curstate.effects, EF_DIMLIGHT ) || FBitSet( player->curstate.effects, EF_BRIGHTLIGHT ))
		return;

	VectorCopy( vr.head_origin, src );
	AngleVectors( vr.head_angles, forward, NULL, NULL );

	VectorMA( src, VR_FLASHLIGHT_DISTANCE, forward, end );
	tr = CL_TraceLine( src, end, PM_STUDIO_BOX );

	dl = CL_AllocDlight( player->index );
	if( tr.ent >= 0 && tr.ent < clgame.pmove->numphysent )
		hit = CL_GetEntityByIndex( clgame.pmove->physents[tr.ent].info );
	if( hit && hit->model && ( hit->model->type == mod_alias || hit->model->type == mod_studio ))
		VectorCopy( hit->origin, dl->origin );
	else VectorCopy( tr.endpos, dl->origin );

	falloff = tr.fraction * VR_FLASHLIGHT_DISTANCE;
	falloff = falloff < 500.0f ? 1.0f : 500.0f / falloff;
	falloff *= falloff;

	dl->color.r = dl->color.g = dl->color.b = bound( 0, falloff * 255, 255 );
	dl->die = cl.time + 0.01f; // like CL_UpdateFlashlight, it's set again every frame
	dl->radius = 80;

	VectorCopy( dl->origin, vr.flashlight_spot );
	vr.flashlight_on = true;
}

/*
VR_MirrorEye

Copies the eye image bound to vr.fbo into the desktop's 3D view
rectangle of the framebuffer the renderer was drawing to, center-cropped
to the view's aspect, so the desktop window shows what the headset shows
without drawing the world a third time. The HUD and 2D draw over it as
usual afterwards.
*/
static void VR_MirrorEye( const ref_viewpass_t *rvp, vr_GLuint desktop_fbo )
{
	int dst_x0 = rvp->viewport[0];
	int dst_y0 = refState.height - ( rvp->viewport[1] + rvp->viewport[3] ); // viewport y counts from the top
	int dst_w = rvp->viewport[2], dst_h = rvp->viewport[3];
	int src_w = vr.eye_width, src_h = vr.eye_height;
	qboolean srgb;

	if( dst_w <= 0 || dst_h <= 0 )
		return;

	if( (double)dst_w / dst_h > (double)src_w / src_h )
		src_h = (int)((double)src_w * dst_h / dst_w ); // view is wider: full eye width
	else
		src_w = (int)((double)src_h * dst_w / dst_h ); // view is taller: full eye height

	srgb = vrgl.IsEnabled( VR_GL_FRAMEBUFFER_SRGB );
	if( srgb ) vrgl.Disable( VR_GL_FRAMEBUFFER_SRGB );

	vrgl.BindFramebuffer( VR_GL_READ_FRAMEBUFFER, vr.fbo );
	vrgl.BindFramebuffer( VR_GL_DRAW_FRAMEBUFFER, desktop_fbo );
	vrgl.BlitFramebuffer(
		( vr.eye_width - src_w ) / 2, ( vr.eye_height - src_h ) / 2,
		( vr.eye_width + src_w ) / 2, ( vr.eye_height + src_h ) / 2,
		dst_x0, dst_y0, dst_x0 + dst_w, dst_y0 + dst_h,
		VR_GL_COLOR_BUFFER_BIT, VR_GL_LINEAR );

	if( srgb ) vrgl.Enable( VR_GL_FRAMEBUFFER_SRGB );
}

/*
VR_SetMirrorCamera

Where this frame's desktop window looks from, in the world, and the menu
panel's corners there, for VR_DrawMirrorPanel at the swap. With
vr_mirror 0 the window is the left eye, cropped like VR_MirrorEye; with
vr_mirror 1 it's the desktop pass's own camera.
*/
static void VR_SetMirrorCamera( const ref_viewpass_t *rvp, const ref_viewpass_t *left_eye, const vec3_t head )
{
	vr_mirror_cam_t *cam = &vr.mirror_cam;
	vec3_t play[4];
	int i;

	cam->rect[0] = rvp->viewport[0];
	cam->rect[1] = rvp->viewport[1]; // counts from the top
	cam->rect[2] = rvp->viewport[2];
	cam->rect[3] = rvp->viewport[3];
	cam->near_dist = 1.0f; // units

	if( vr_mirror.value )
	{
		float tx = tanf( DEG2RAD( rvp->fov_x ) * 0.5f ), ty = tanf( DEG2RAD( rvp->fov_y ) * 0.5f );

		VectorCopy( rvp->vieworigin, cam->origin );
		AngleVectors( rvp->viewangles, cam->forward, cam->right, cam->up );
		cam->tan[0] = -tx;
		cam->tan[1] = tx;
		cam->tan[2] = -ty;
		cam->tan[3] = ty;
	}
	else
	{
		VectorCopy( left_eye->vieworigin, cam->origin );
		AngleVectors( left_eye->viewangles, cam->forward, cam->right, cam->up );
		VR_CropTangents( &vr.views[0].fov, cam->rect[2], cam->rect[3], cam->tan );
	}

	VR_PanelCorners( VR_MenuPose( ), VR_MENU_METRES, VR_MENU_METRES * VR_MENU_HEIGHT / VR_MENU_WIDTH, play );
	for( i = 0; i < 4; i++ )
	{
		XrVector3f p = { play[i][0], play[i][1], play[i][2] };

		VR_PlayToWorld( rvp, head, &p, vr.mirror_menu[i] );
	}
	VR_PanelCorners( &vr.notice_pose, VR_NOTICE_METRES, VR_NOTICE_METRES * VR_NOTICE_HEIGHT / VR_NOTICE_WIDTH, play );
	for( i = 0; i < 4; i++ )
	{
		XrVector3f p = { play[i][0], play[i][1], play[i][2] };

		VR_PlayToWorld( rvp, head, &p, vr.mirror_notice[i] );
	}
	vr.mirror_valid = true;
}

/*
VR_RenderEyes

Draws the 3D view into both eye swapchain images, called by V_RenderView
right before the desktop pass so the renderer ends the frame in the
desktop view's state. The views are located again here, as late as
possible, so the eyes and the submitted layer use the freshest head pose.

The left eye is the frame's main pass: it steps time and runs viewmodel
events. The right eye, and the desktop pass if it still runs, are
RF_REPEAT_PASS. With vr_mirror 0 the left eye is also copied into the
desktop view and the desktop pass is skipped.
*/
static int VR_RenderEyesTimed( const ref_viewpass_t *rvp );

int VR_RenderEyes( const ref_viewpass_t *rvp )
{
	double t = Platform_DoubleTime();
	int result = VR_RenderEyesTimed( rvp );

	vr.render_time += Platform_DoubleTime() - t;
	return result;
}

static int VR_RenderEyesTimed( const ref_viewpass_t *rvp )
{
	vr_GLint old_draw = 0, old_read = 0;
	qboolean scissor, stepped = false, mirrored = false;
	vec3_t head, head_world;
	int eye;

	if( !vr.frame_begun || !vr.should_render || !vr.fbo )
		return VR_EYES_NONE;

	VR_LocateViews( );
	if( !vr.views_valid )
		return VR_EYES_NONE;

	VR_UpdateRoom( rvp->viewangles[YAW] );
	VR_UpdateStairs( );
	VR_HeadCenter( head );
	VR_UpdateDuckView( head[2] );
	VR_UpdateCeiling( rvp->viewangles[YAW], head ); // after the duck view, before anything is placed from the head
	{
		// where the head faces in the play space, the sticks move relative to it
		static const XrVector3f xr_forward = { 0.0f, 0.0f, -1.0f };
		XrVector3f axis;
		vec3_t fwd;

		VR_RotateVector( &vr.views[0].pose.orientation, &xr_forward, &axis );
		VR_VectorToGame( &axis, fwd );
		if( fwd[0] != 0.0f || fwd[1] != 0.0f )
			vr.head_yaw = RAD2DEG( atan2f( fwd[1], fwd[0] ));
		vr.head_pitch = RAD2DEG( atan2f( fwd[2], sqrtf( fwd[0] * fwd[0] + fwd[1] * fwd[1] )));
	}
	{
		// the head center: the sound listener sits here, and hands keep out of it;
		// the eye positions averaged, the eye orientations blended (equal on
		// most headsets, canted displays tilt them apart a little)
		const XrQuaternionf *a = &vr.views[0].pose.orientation, *b = &vr.views[1].pose.orientation;
		float sign = ( a->x * b->x + a->y * b->y + a->z * b->z + a->w * b->w ) < 0.0f ? -1.0f : 1.0f;
		XrPosef center;
		float len;

		center.position.x = ( vr.views[0].pose.position.x + vr.views[1].pose.position.x ) * 0.5f;
		center.position.y = ( vr.views[0].pose.position.y + vr.views[1].pose.position.y ) * 0.5f;
		center.position.z = ( vr.views[0].pose.position.z + vr.views[1].pose.position.z ) * 0.5f;
		center.orientation.x = a->x + sign * b->x;
		center.orientation.y = a->y + sign * b->y;
		center.orientation.z = a->z + sign * b->z;
		center.orientation.w = a->w + sign * b->w;
		len = sqrtf( center.orientation.x * center.orientation.x + center.orientation.y * center.orientation.y
			+ center.orientation.z * center.orientation.z + center.orientation.w * center.orientation.w );
		if( len > 0.0001f )
		{
			center.orientation.x /= len;
			center.orientation.y /= len;
			center.orientation.z /= len;
			center.orientation.w /= len;
		}
		else center.orientation = *a;

		VR_EyeView( rvp, &center, head, vr.head_origin, vr.head_angles );
	}
	{
		// underwater fog and sound follow the real head, not the body's eyes
		int contents = PM_CL_PointContents( vr.head_origin, NULL );

		vr.head_in_water = contents <= CONTENTS_WATER && contents > CONTENTS_TRANSLUCENT;
		vr.head_water_frame = host.framecount;
	}
	VR_UpdateHands( rvp, head ); // after the head center, the hands keep out of the head
	VR_UpdateFlashlight( ); // from the hand just placed
	VR_UpdateBeam( rvp, head );
	VR_UpdateWheelView( rvp, head );
	VR_PlaceNotice( ); // before the mirror camera takes its corners
	VR_HeadWorld( rvp->viewangles[YAW], head, head_world ); // the head's place in the world, for the wall check
	if( vr.space_type == XR_REFERENCE_SPACE_TYPE_STAGE )
		VR_UpdateFade( rvp, head, head_world );
	else vr.fade = 0.0f;

	vrgl.GetIntegerv( VR_GL_DRAW_FRAMEBUFFER_BINDING, &old_draw );
	vrgl.GetIntegerv( VR_GL_READ_FRAMEBUFFER_BINDING, &old_read );
	scissor = vrgl.IsEnabled( VR_GL_SCISSOR_TEST );
	if( scissor ) vrgl.Disable( VR_GL_SCISSOR_TEST );

	for( eye = 0; eye < 2; eye++ )
	{
		XrSwapchainImageAcquireInfo acquire = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
		XrSwapchainImageWaitInfo wait = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
		XrSwapchainImageReleaseInfo release = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
		const XrFovf *fov = &vr.views[eye].fov;
		ref_viewpass_t eye_rvp = *rvp;
		uint32_t index;

		if( XR_FAILED( pxrAcquireSwapchainImage( vr.swapchain[eye], &acquire, &index )))
			break;

		wait.timeout = XR_INFINITE_DURATION;
		if( XR_FAILED( pxrWaitSwapchainImage( vr.swapchain[eye], &wait )))
			break;

		vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
		vrgl.FramebufferTexture2D( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, vr.images[eye][index].image, 0 );

		if( vrgl.CheckFramebufferStatus( VR_GL_FRAMEBUFFER ) == VR_GL_FRAMEBUFFER_COMPLETE )
		{
			// with MSAA the eye is drawn into the multisampled buffers and
			// resolved into the swapchain image afterwards
			if( vr.samples )
				vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.msaa_fbo );

			// the renderer only clears depth, the image starts out undefined
			vrgl.ClearColor( 0.0f, 0.0f, 0.0f, 1.0f );
			vrgl.Clear( VR_GL_COLOR_BUFFER_BIT );

			eye_rvp.viewport[0] = eye_rvp.viewport[1] = 0;
			eye_rvp.viewport[2] = vr.eye_width;
			eye_rvp.viewport[3] = vr.eye_height;
			// fov_x/fov_y stay a symmetric cover for code that only knows those,
			// projection and culling use the exact per-eye angles
			eye_rvp.fov_x = ( fov->angleRight - fov->angleLeft ) * ( 180.0f / M_PI_F );
			eye_rvp.fov_y = ( fov->angleUp - fov->angleDown ) * ( 180.0f / M_PI_F );
			eye_rvp.fov_tan[0] = tanf( fov->angleLeft );
			eye_rvp.fov_tan[1] = tanf( fov->angleRight );
			eye_rvp.fov_tan[2] = tanf( fov->angleDown );
			eye_rvp.fov_tan[3] = tanf( fov->angleUp );
			SetBits( eye_rvp.flags, RF_EXTERNAL_TARGET|RF_ASYMMETRIC_FOV );
			if( vr_handweapon.value && vr.hand_valid[VR_HAND_RIGHT] && vr_handcollide.value )
				SetBits( eye_rvp.flags, RF_WORLD_VIEWMODEL ); // the gun is in the hand and kept out of walls
			SetBits( eye_rvp.flags, VR_ViewmodelFlags( ));
			if( stepped )
				SetBits( eye_rvp.flags, RF_REPEAT_PASS );
			// the pickup a hand is locked on to glows (the game picks it: vr_pick_target)
			eye_rvp.outline_entity = 0;
			if( vr_pickoutline.value && vr_pick_target.value >= 1.0f )
			{
				SetBits( eye_rvp.flags, RF_ENTITY_OUTLINE );
				eye_rvp.outline_entity = (int)vr_pick_target.value;
			}

			VR_EyeView( rvp, &vr.views[eye].pose, head, eye_rvp.vieworigin, eye_rvp.viewangles );
			if( eye == 0 )
				VR_SetMirrorCamera( rvp, &eye_rvp, head );

			// the laser beam is drawn in the eye passes only (VR_DrawTransparent)
			VectorCopy( eye_rvp.vieworigin, vr.eye_origin );
			vr.in_eye_pass = true;
			GL_RenderFrame( &eye_rvp );
			vr.in_eye_pass = false;

			if( vr.samples )
			{
				qboolean srgb = vrgl.IsEnabled( VR_GL_FRAMEBUFFER_SRGB );

				if( srgb ) vrgl.Disable( VR_GL_FRAMEBUFFER_SRGB );
				vrgl.BindFramebuffer( VR_GL_READ_FRAMEBUFFER, vr.msaa_fbo );
				vrgl.BindFramebuffer( VR_GL_DRAW_FRAMEBUFFER, vr.fbo );
				vrgl.BlitFramebuffer( 0, 0, vr.eye_width, vr.eye_height, 0, 0, vr.eye_width, vr.eye_height,
					VR_GL_COLOR_BUFFER_BIT, VR_GL_NEAREST );
				if( srgb ) vrgl.Enable( VR_GL_FRAMEBUFFER_SRGB );
				vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
			}

			VR_DrawFade( );
			stepped = true;

			if( eye == 0 && !vr_mirror.value )
			{
				VR_MirrorEye( rvp, (vr_GLuint)old_draw );
				mirrored = true;
			}
		}

		vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo ); // the renderer may have changed it
		vrgl.FramebufferTexture2D( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, 0, 0 );
		pxrReleaseSwapchainImage( vr.swapchain[eye], &release );

		if( eye == 1 )
		{
			vr.eyes_written = true;
			vr.frames_rendered++;
		}
	}

	vrgl.BindFramebuffer( VR_GL_DRAW_FRAMEBUFFER, old_draw );
	vrgl.BindFramebuffer( VR_GL_READ_FRAMEBUFFER, old_read );
	if( scissor ) vrgl.Enable( VR_GL_SCISSOR_TEST );

	if( stepped )
	{
		VR_DrawMenuPanel( );
		VR_DrawNoticePanel( ); // only when the menu didn't take the swapchain
	}

	if( mirrored )
		return VR_EYES_MIRRORED;
	return stepped ? VR_EYES_RENDERED : VR_EYES_NONE;
}

/*
VR_CopyDesktopToEyes

Called right before the desktop window swaps. When the eyes weren't
rendered this frame (menu, console, loading), each eye gets the finished
desktop frame instead, center-cropped to the eye's aspect ratio, so the
2D screens stay visible in the headset.
*/
/*
VR_GameLoading

True from the moment the server decides to load (a changelevel, a new
game, a save being loaded, death reloading the last save) until the
client is back in the game with the loading plaque gone. The engine
blocks for seconds somewhere in between.
*/
/*
VR_FadingOut

True while a level change is queued but held back (VR_HoldLevelChange)
so the eyes can fade to black first. Until the fade is done the game runs
on as normal; the frame whose fade is complete is the last one held, it
draws and submits the loading panel and the load starts right after it.
Only for changelevels during play: loading a save or starting a new game
already happens behind the menu or the death fade.
*/
static qboolean VR_FadingOut( void )
{
	if( GameState->curstate != STATE_RUNFRAME || GameState->nextstate != STATE_CHANGELEVEL )
		return false;
	if( vr.transition == VR_TRANSITION_FADEOUT )
		return !vr.fadeout_done;

	return vr.transition == VR_TRANSITION_NONE && vr.running && vr.submits_layers
		&& vr_levelfade.value > 0.0f && cls.state == ca_active && !cl.background;
}

/*
VR_ShowingLoad

The loading panel is up, or the eyes are still fading in after it. The
main menu waits for this to end: SteamVR draws quad layers as overlays,
and a menu quad sent in the frame right after the panel's last one kept
the panel's image on top of it (with the menu flickering through).
*/
qboolean VR_ShowingLoad( void )
{
	return vr.running && vr.transition != VR_TRANSITION_NONE && vr.transition != VR_TRANSITION_FADEOUT;
}

qboolean VR_HoldLevelChange( void )
{
	return vr.initialized && VR_FadingOut( );
}

static qboolean VR_GameLoading( void )
{
	if( VR_FadingOut( ))
		return false; // the load is held back, the eyes are still drawn
	if( GameState->curstate != STATE_RUNFRAME || GameState->nextstate != STATE_RUNFRAME )
		return true; // set during the server frame that triggers the load
	if( cls.disable_screen )
		return true; // loading plaque up
	if( cls.state > ca_disconnected && cls.state < ca_active )
		return true; // connecting to the new map, precaching
	return false;
}

/*
VR_ViewmodelFlags

The weapon is in the tracked hand: its built-in arms would float behind
it, and it can be turned to show sides the desktop camera never saw.
*/
static int VR_ViewmodelFlags( void )
{
	int flags = 0;

	if( !vr_handweapon.value || !vr.hand_valid[VR_HAND_RIGHT] )
		return 0;

	// our VR models have no arms and no holes
	if( VR_IsVRWeaponModel( clgame.viewent.model ))
		return 0;

	if( vr_hidearms.value )
		SetBits( flags, RF_VIEWMODEL_NOARMS );
	if( vr_twosided.value )
		SetBits( flags, RF_VIEWMODEL_TWOSIDED );

	return flags;
}

int VR_DesktopPassBegin( const ref_viewpass_t *rvp )
{
	vr.in_desktop_pass = true;
	VectorCopy( rvp->vieworigin, vr.desktop_origin );
	return RF_REPEAT_PASS | VR_ViewmodelFlags( );
}

/*
VR_DesktopPassEnd

The vr_mirror 1 desktop pass is drawn: darken it like VR_DrawFade darkens
the eyes, so the monitor shows the world dimmed behind the menu and
fading around loads as the headset does. Over the pass's viewport only,
before the HUD and menus are drawn on top.
*/
void VR_DesktopPassEnd( const ref_viewpass_t *rvp )
{
	float fade = Q_max( Q_max( vr.fade, vr.load_fade ), VR_MenuDim( ));

	vr.in_desktop_pass = false;
	if( fade <= 0.0f || rvp->viewport[2] <= 0 || rvp->viewport[3] <= 0 )
		return;

	ref.dllFuncs.R_Set2DMode( true ); // binds the window and its viewport
	vrgl.Disable( VR_GL_ALPHA_TEST );
	ref.dllFuncs.FillRGBA( kRenderTransTexture, rvp->viewport[0], rvp->viewport[1], rvp->viewport[2], rvp->viewport[3], 0, 0, 0, (byte)( fade * 255.0f ));
	ref.dllFuncs.R_Set2DMode( false );
}

/*
VR_PausesGame

Called through CL_IsInGame: singleplayer stops simulating and game sounds
pause while it returns true, exactly like with the menu open. True while
the session isn't focused: the headset is off or asleep, or the runtime's
system menu is up (the game resumes by itself when focus comes back),
and while our own pause menu is up.
*/
static qboolean VR_Unfocused( void )
{
	if( !vr.initialized || vr.session == XR_NULL_HANDLE || cls.state != ca_active )
		return false;

	if( vr_debug_unfocused.value )
		return true;

	return vr.session_state != XR_SESSION_STATE_FOCUSED;
}

qboolean VR_PausesGame( void )
{
	if( VR_Unfocused( ))
		return true;

	// no headset (the waiting screen): the game waits for it
	if( !vr.running && cls.state == ca_active )
		return true;

	// the VR pause menu pauses like Half-Life's own menu
	return vr.initialized && cls.state == ca_active && VR_MenuOpen( ) && !VR_MainMenuOpen( );
}

/*
VR_DrawLoadingScreen

Black with the game's LOADING image in the middle at VR_PANEL_TEXT of
the width, aspect kept. Runs in the renderer's 2D mode with a viewport of
vw x vh pixels; 2D mode works in window units, so sizes are worked out
in viewport pixels and turned into window units.
*/
static void VR_DrawLoadingScreen( int vw, int vh )
{
	int iw = 0, ih = 0;
	float pw, ph, sx = (float)refState.width / vw, sy = (float)refState.height / vh;

	vrgl.ClearColor( 0.0f, 0.0f, 0.0f, 1.0f );
	vrgl.Clear( VR_GL_COLOR_BUFFER_BIT );
	vrgl.Disable( VR_GL_ALPHA_TEST );

	if( cls.loadingBar <= 0 )
		return;

	R_GetTextureParms( &iw, &ih, cls.loadingBar );
	if( iw <= 0 || ih <= 0 )
		return;

	pw = vw * VR_PANEL_TEXT;
	ph = pw * ih / iw;
	ref.dllFuncs.Color4ub( 255, 255, 255, 255 );
	ref.dllFuncs.GL_SetRenderMode( kRenderTransTexture );
	ref.dllFuncs.R_DrawStretchPic(( vw - pw ) * 0.5f * sx, ( vh - ph ) * 0.5f * sy, pw * sx, ph * sy, 0, 0, 1, 1, cls.loadingBar );
}

/*
VR_DrawDesktopLoading

While the headset shows the loading panel, the desktop window shows the
same: black, with the panel floating where the headset has it, seen from
the left eye. In VR the window is normally a copy of the left eye, which
would stay on the last world frame.
*/
static void VR_DrawDesktopLoading( void )
{
	qboolean scissor = vrgl.IsEnabled( VR_GL_SCISSOR_TEST );

	if( refState.width <= 0 || refState.height <= 0 )
		return;

	if( scissor ) vrgl.Disable( VR_GL_SCISSOR_TEST ); // clears obey the scissor
	ref.dllFuncs.R_Set2DMode( true ); // binds the screen and sets the window viewport
	vrgl.ClearColor( 0.0f, 0.0f, 0.0f, 1.0f );
	vrgl.Clear( VR_GL_COLOR_BUFFER_BIT );
	ref.dllFuncs.R_Set2DMode( false );
	if( scissor ) vrgl.Enable( VR_GL_SCISSOR_TEST );

	if( vr.views_valid && vr.mirror_content == VR_MIRROR_LOADING )
	{
		vr_mirror_cam_t cam;
		vec3_t corners[4];

		VR_PlayMirrorCamera( refState.width, refState.height, &cam );
		VR_PanelCorners( &vr.panel_pose, VR_PANEL_METRES, VR_PANEL_METRES * VR_PANEL_HEIGHT / VR_PANEL_WIDTH, corners );
		VR_DrawMirrorPanel( &cam, corners, 0.0f, 1.0f );
	}
}

/*
VR_DrawWaitingScreen

No running session: the desktop window shows only this, over whatever the
engine drew. With -dev an open console stays visible instead.
*/
static void VR_DrawWaitingScreen( void )
{
	const char *lines[3];
	int count = 0;

	if( refState.width <= 0 || refState.height <= 0 || cls.key_dest == key_console )
		return;

	if( vr.initialized )
	{
		lines[count++] = "HEADSET FOUND";
		lines[count++] = "Put on your headset to start.";
	}
	else if( vr_lost )
	{
		lines[count++] = "THE HEADSET WAS DISCONNECTED";
		lines[count++] = "The game is paused.";
		lines[count++] = "Start SteamVR and connect your headset.";
	}
	else
	{
		lines[count++] = "A VR HEADSET IS NEEDED";
		lines[count++] = "Start SteamVR and connect your headset.";
	}

	ref.dllFuncs.R_Set2DMode( true );
	ref.dllFuncs.FillRGBA( kRenderTransTexture, 0, 0, refState.width, refState.height, 0, 0, 0, 255 );
	VR_MenuDrawMessage( refState.width, refState.height, lines, count );
	ref.dllFuncs.R_Set2DMode( false );
}

/*
VR_DrawPanel

Draws the loading panel: black with the game's LOADING image in the
middle. Called at the desktop swap while the game is loading, once per
load. The desktop's own plaque isn't copied, it's the last world frame
with LOADING on top, which floats in the dark like a photo in VR.
*/
static void VR_DrawPanel( void )
{
	XrSwapchainImageAcquireInfo acquire = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	XrSwapchainImageWaitInfo wait = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	XrSwapchainImageReleaseInfo release = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
	vr_GLint old_draw = 0, old_read = 0;
	qboolean scissor, srgb;
	uint32_t index;

	if( vr.panel_valid || vr.panel_swapchain == XR_NULL_HANDLE || !vr.fbo || refState.width <= 0 || refState.height <= 0 )
		return;

	if( XR_FAILED( pxrAcquireSwapchainImage( vr.panel_swapchain, &acquire, &index )))
		return;

	wait.timeout = XR_INFINITE_DURATION;
	if( XR_FAILED( pxrWaitSwapchainImage( vr.panel_swapchain, &wait )))
		return;

	vrgl.GetIntegerv( VR_GL_DRAW_FRAMEBUFFER_BINDING, &old_draw );
	vrgl.GetIntegerv( VR_GL_READ_FRAMEBUFFER_BINDING, &old_read );
	scissor = vrgl.IsEnabled( VR_GL_SCISSOR_TEST );
	srgb = vrgl.IsEnabled( VR_GL_FRAMEBUFFER_SRGB );
	if( scissor ) vrgl.Disable( VR_GL_SCISSOR_TEST );
	if( srgb ) vrgl.Disable( VR_GL_FRAMEBUFFER_SRGB );

	// the renderer's 2D mode maps window coordinates onto the viewport
	ref.dllFuncs.R_Set2DMode( true );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
	vrgl.FramebufferTexture2D( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, vr.panel_images[index].image, 0 );

	if( vrgl.CheckFramebufferStatus( VR_GL_FRAMEBUFFER ) == VR_GL_FRAMEBUFFER_COMPLETE )
	{
		vrgl.Viewport( 0, 0, VR_PANEL_WIDTH, VR_PANEL_HEIGHT );
		VR_DrawLoadingScreen( VR_PANEL_WIDTH, VR_PANEL_HEIGHT );
		VR_CopyPanelToMirror( VR_MIRROR_LOADING );
		vr.panel_valid = true;
	}

	ref.dllFuncs.R_Set2DMode( false );
	vrgl.BindFramebuffer( VR_GL_FRAMEBUFFER, vr.fbo );
	vrgl.FramebufferTexture2D( VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, 0, 0 );
	pxrReleaseSwapchainImage( vr.panel_swapchain, &release );

	vrgl.BindFramebuffer( VR_GL_DRAW_FRAMEBUFFER, old_draw );
	vrgl.BindFramebuffer( VR_GL_READ_FRAMEBUFFER, old_read );
	vrgl.Viewport( 0, 0, refState.width, refState.height );
	if( scissor ) vrgl.Enable( VR_GL_SCISSOR_TEST );
	if( srgb ) vrgl.Enable( VR_GL_FRAMEBUFFER_SRGB );
}

static void VR_CopyDesktop( void )
{
	vr_GLint old_draw = 0, old_read = 0;
	qboolean scissor, srgb;
	int src_w, src_h, src_x, eye;

	if( vr.running && ( VR_GameLoading( ) || vr.transition == VR_TRANSITION_LOADING || vr.transition == VR_TRANSITION_HOLD ))
	{
		// while the headset shows the loading panel (loading, and the hold
		// after it) the desktop shows the same, never the head-locked copy
		VR_DrawPanel( ); // first: the desktop draws the copy it leaves
		VR_DrawDesktopLoading( );
		return;
	}

	if( !vr.frame_begun || !vr.should_render || !vr.views_valid || !vr.fbo || vr.eyes_written )
		return;

	if( refState.width <= 0 || refState.height <= 0 )
		return;

	// largest window rect with the eye's aspect, centered
	src_h = refState.height;
	src_w = (int)((double)src_h * vr.eye_width / vr.eye_height );
	if( src_w > refState.width )
	{
		src_w = refState.width;
		src_h = (int)((double)src_w * vr.eye_height / vr.eye_width );
	}
	src_x = ( refState.width - src_w ) / 2;

	vrgl.GetIntegerv( VR_GL_DRAW_FRAMEBUFFER_BINDING, &old_draw );
	vrgl.GetIntegerv( VR_GL_READ_FRAMEBUFFER_BINDING, &old_read );
	scissor = vrgl.IsEnabled( VR_GL_SCISSOR_TEST );
	srgb = vrgl.IsEnabled( VR_GL_FRAMEBUFFER_SRGB );
	if( scissor ) vrgl.Disable( VR_GL_SCISSOR_TEST ); // blits obey the scissor
	if( srgb ) vrgl.Disable( VR_GL_FRAMEBUFFER_SRGB ); // copy bytes as they are

	vrgl.BindFramebuffer( VR_GL_READ_FRAMEBUFFER, 0 ); // the window's back buffer

	for( eye = 0; eye < 2; eye++ )
	{
		XrSwapchainImageAcquireInfo acquire = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
		XrSwapchainImageWaitInfo wait = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
		XrSwapchainImageReleaseInfo release = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
		uint32_t index;

		if( XR_FAILED( pxrAcquireSwapchainImage( vr.swapchain[eye], &acquire, &index )))
			break;

		wait.timeout = XR_INFINITE_DURATION;
		if( XR_FAILED( pxrWaitSwapchainImage( vr.swapchain[eye], &wait )))
			break; // nothing to release, the wait didn't give us the image

		vrgl.BindFramebuffer( VR_GL_DRAW_FRAMEBUFFER, vr.fbo );
		vrgl.FramebufferTexture2D( VR_GL_DRAW_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, vr.images[eye][index].image, 0 );

		if( vrgl.CheckFramebufferStatus( VR_GL_DRAW_FRAMEBUFFER ) == VR_GL_FRAMEBUFFER_COMPLETE )
		{
			vrgl.BlitFramebuffer( src_x, 0, src_x + src_w, src_h,
				0, 0, vr.eye_width, vr.eye_height, VR_GL_COLOR_BUFFER_BIT, VR_GL_LINEAR );
		}

		vrgl.FramebufferTexture2D( VR_GL_DRAW_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0, VR_GL_TEXTURE_2D, 0, 0 );
		pxrReleaseSwapchainImage( vr.swapchain[eye], &release );

		if( eye == 1 )
		{
			vr.eyes_written = true;
			vr.frames_copied++;
		}
	}

	vrgl.BindFramebuffer( VR_GL_DRAW_FRAMEBUFFER, old_draw );
	vrgl.BindFramebuffer( VR_GL_READ_FRAMEBUFFER, old_read );
	if( scissor ) vrgl.Enable( VR_GL_SCISSOR_TEST );
	if( srgb ) vrgl.Enable( VR_GL_FRAMEBUFFER_SRGB );
}

void VR_CopyDesktopToEyes( void )
{
	// no headset: the window shows nothing of the game
	if( !vr.running )
	{
		VR_DrawWaitingScreen( );
		return;
	}

	VR_CopyDesktop( );

	// after any copy, so the eyes never get the menu: the headset has the
	// menu's own panel in the room, and the window gets it drawn where the
	// headset shows it
	if( VR_MenuOpen( ) && vr.mirror_valid && vr.menu_drawn && vr.mirror_content == VR_MIRROR_MENU )
		VR_DrawMirrorPanel( &vr.mirror_cam, (const vec3_t *)vr.mirror_menu, 0.0f, 1.0f );
	else if( vr.notice_drawn && vr.mirror_valid && vr.mirror_content == VR_MIRROR_NOTICE )
		VR_DrawMirrorPanel( &vr.mirror_cam, (const vec3_t *)vr.mirror_notice, VR_NOTICE_V_BOTTOM, VR_NOTICE_V_TOP );
	vr.mirror_valid = false;
}

static void VR_PrintHitches( void );

static void VR_PrintFrameStats( void )
{
	double elapsed = Platform_DoubleTime() - vr.begin_time;

	Con_Printf( "VR: %u frames in %.1f s (%.1f fps), headset period %.2f ms\n",
		vr.frames, elapsed, elapsed > 0.0 ? vr.frames / elapsed : 0.0,
		vr.display_period / 1000000.0 );
	Con_Printf( "VR: xrWaitFrame blocked %.2f ms per frame on average, %.2f ms at most\n",
		vr.frames ? vr.wait_total * 1000.0 / vr.frames : 0.0, vr.wait_max * 1000.0 );
	Con_Printf( "VR: eyes rendered in %u frames, desktop copy in %u, empty %u\n",
		vr.frames_rendered, vr.frames_copied, vr.frames - vr.frames_rendered - vr.frames_copied );
	Con_Printf( "VR: loading panel submitted in %u frames\n", vr.frames_panel );
	Con_Printf( "VR: game time steps by %s; the wall clock was off by %.2f ms per frame on average, %.2f ms at most\n",
		vr_displaytime.value ? "display time" : "the wall clock",
		vr.step_frames ? vr.step_jitter_total * 1000.0 / vr.step_frames : 0.0, vr.step_jitter_max * 1000.0 );
	VR_PrintHitches( );
}

// the desktop mirror window must not wait for vsync while VR runs, the
// headset's xrWaitFrame is the only thing allowed to block a frame
static void VR_SetDesktopVsync( qboolean allow )
{
	if( allow )
	{
		SetBits( gl_vsync.flags, FCVAR_CHANGED ); // the platform reapplies gl_vsync next frame
		return;
	}

#if XASH_SDL == 2
	if( SDL_GL_SetSwapInterval( 0 ) < 0 )
		Con_Printf( S_WARN "VR: can't disable desktop vsync: %s\n", SDL_GetError( ));
#endif
}

static void VR_SubmitFrame( void );

static void VR_BeginSession( void )
{
	XrSessionBeginInfo info = { XR_TYPE_SESSION_BEGIN_INFO };
	XrResult result;

	info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
	result = pxrBeginSession( vr.session, &info );

	if( XR_FAILED( result ))
	{
		Con_Printf( S_ERROR "VR: xrBeginSession failed: %s\n", VR_ResultString( result ));
		return;
	}

	vr.running = true;
	vr_lost = false;
	vr.frames = vr.frames_rendered = vr.frames_copied = vr.frames_panel = 0;
	vr.wait_total = vr.wait_max = 0.0;
	vr.step_jitter_total = vr.step_jitter_max = 0.0;
	vr.step_frames = 0;
	vr.prev_display_time = 0;
	vr.hitch_count = 0;
	vr.loop_start = 0.0;
	vr.loop_total = vr.loopwait_total = vr.render_total = vr.submit_total = 0.0;
	vr.loop_frames = 0;
	vr.begin_time = Platform_DoubleTime();
	Con_Printf( "VR: session running\n" );
}

// SteamVR's xrWaitFrame does not block while a session submits frames with
// no layers (measured 0.07 ms per frame, the engine ran at ~130 fps against
// a 90 Hz headset), so the headset only takes over pacing once eye images
// are submitted. Until then the engine's own limiter and vsync stay in charge.
static void VR_UpdatePacing( void )
{
	qboolean paced = vr.running && vr.submits_layers;

	if( paced == vr.paced )
		return;

	vr.paced = paced;
	VR_SetDesktopVsync( !paced );
	Con_Reportf( "VR: frame pacing by %s\n", paced ? "the headset" : "the engine" );
}

static void VR_EndSession( void )
{
	if( !vr.running )
		return;

	VR_SubmitFrame( ); // a frame begun this host frame still has to be submitted
	pxrEndSession( vr.session );
	vr.running = false;
	VR_UpdatePacing( );
	Con_Printf( "VR: session stopped\n" );
	VR_PrintFrameStats( );
}

static void VR_DestroySession( void )
{
	if( vr.running )
	{
		// destroying a running session is legal, just restore the desktop
		VR_PrintFrameStats( );
		vr.running = false;
		vr.frame_begun = false;
		VR_UpdatePacing( );
	}

	VR_DestroySwapchains( );
	VR_ResetHaptics( );
	VR_ShutdownInput( );

	if( vr.space != XR_NULL_HANDLE )
		pxrDestroySpace( vr.space );

	if( vr.session != XR_NULL_HANDLE )
		pxrDestroySession( vr.session );

	vr.space = XR_NULL_HANDLE;
	vr.session = XR_NULL_HANDLE;
	vr.session_state = XR_SESSION_STATE_UNKNOWN;
}

// the session went away while the game runs: everything goes, and VR_Start
// tries again from VR_PollEvents
static void VR_Lose( void )
{
	VR_Shutdown( );
	vr_lost = true;
	vr_retry_time = Platform_DoubleTime( ) + VR_RETRY_SECONDS;
}

static void VR_Start( void );

static void VR_HandleSessionState( const XrEventDataSessionStateChanged *ev )
{
	vr.session_state = ev->state;
	Con_Reportf( "VR: session state %s\n", VR_SessionStateString( ev->state ));

	switch( ev->state )
	{
	case XR_SESSION_STATE_READY:
		VR_BeginSession( );
		break;
	case XR_SESSION_STATE_STOPPING:
		VR_EndSession( );
		break;
	case XR_SESSION_STATE_EXITING:
	case XR_SESSION_STATE_LOSS_PENDING:
		// the runtime is going away or asked us to quit VR: wait for it
		// to come back, paused on the waiting screen
		Con_Printf( "VR: session ended by the runtime (%s), waiting for the headset\n", VR_SessionStateString( ev->state ));
		VR_Lose( );
		break;
	default:
		break;
	}
}

void VR_PollEvents( void )
{
	XrEventDataBuffer ev;

	if( !vr.initialized )
	{
		// no headset yet, or it went away: try again now and then
		if( vr_registered && Platform_DoubleTime( ) >= vr_retry_time )
			VR_Start( );
		return;
	}

	// non-blocking, drains whatever the runtime queued since last frame
	while( vr.instance != XR_NULL_HANDLE )
	{
		ev.type = XR_TYPE_EVENT_DATA_BUFFER;
		ev.next = NULL;

		if( pxrPollEvent( vr.instance, &ev ) != XR_SUCCESS )
			break;

		switch( ev.type )
		{
		case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED:
			VR_HandleSessionState( (const XrEventDataSessionStateChanged *)&ev );
			break;
		case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
			Con_Printf( "VR: OpenXR runtime is shutting down, waiting for the headset\n" );
			VR_Lose( );
			break;
		case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:
			VR_InputProfileChanged( );
			break;
		case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
		{
			const XrEventDataReferenceSpaceChangePending *ch = (const XrEventDataReferenceSpaceChangePending *)&ev;
			// any space: re-placing panels in front of the head is right either way
			Con_Reportf( "VR: reference space %d is changing (recenter)\n", (int)ch->referenceSpaceType );
			vr.space_change_pending = true;
			vr.space_change_time = ch->changeTime;
			break;
		}
		case XR_TYPE_EVENT_DATA_EVENTS_LOST:
			Con_Printf( S_WARN "VR: lost %u OpenXR events\n", ((const XrEventDataEventsLost *)&ev )->lostEventCount );
			break;
		default:
			break;
		}
	}

	if( vr.running )
	{
		VR_MainMenuStart( );
		VR_UpdateHaptics( );
	}
}

/*
VR_PoseAhead, VR_PoseForward

A pose distance metres in front of the head, level, drop metres below
eye height, turned toward the head. Quads put there stay at that spot in
the room, so looking around behaves like the real world. VR_PoseAhead
goes where the head faces; VR_PoseForward goes along the play space's
forward, which is where the player's body faces in the game (a menu
scene's chosen view), whichever way the head happens to look.

VR_PoseMenu is VR_PoseAhead or VR_PoseForward at the player's standing
eye height instead of the head's height right now, so a menu opened while
crouching, leaning or looking at the floor still comes up where a
standing player looks. Standing height is the game's eye height mapped
into the room through vr_heightoffset (VR_Calibrate_f), so seated players
who calibrated get it at their seated eye height.
*/
static float VR_StandingEyeHeight( void )
{
	return VR_DUCK_EYE_STAND / Q_max( 1.0f, vr_worldscale.value ) - vr_heightoffset.value;
}

static void VR_PoseInFront( float distance, float drop, qboolean head_facing, qboolean standing, XrPosef *out )
{
	static const XrVector3f xr_forward = { 0.0f, 0.0f, -1.0f };
	XrVector3f head = { 0.0f, 1.6f, 0.0f }, f = { 0.0f, 0.0f, -1.0f }, axis;
	float len, theta;

	if( vr.views_valid )
	{
		head.x = ( vr.views[0].pose.position.x + vr.views[1].pose.position.x ) * 0.5f;
		head.y = ( vr.views[0].pose.position.y + vr.views[1].pose.position.y ) * 0.5f;
		head.z = ( vr.views[0].pose.position.z + vr.views[1].pose.position.z ) * 0.5f;

		if( head_facing )
		{
			VR_RotateVector( &vr.views[0].pose.orientation, &xr_forward, &axis );
			len = sqrtf( axis.x * axis.x + axis.z * axis.z );
			if( len > 0.001f )
			{
				f.x = axis.x / len;
				f.z = axis.z / len;
			}
		}
	}

	out->position.x = head.x + f.x * distance;
	out->position.y = ( standing ? VR_StandingEyeHeight( ) : head.y ) - drop;
	out->position.z = head.z + f.z * distance;

	// a quad faces along its +Z: turn around Y so -Z points away from the head
	theta = atan2f( -f.x, -f.z );
	out->orientation.x = 0.0f;
	out->orientation.y = sinf( theta * 0.5f );
	out->orientation.z = 0.0f;
	out->orientation.w = cosf( theta * 0.5f );
}

void VR_PoseAhead( float distance, float drop, XrPosef *out )
{
	VR_PoseInFront( distance, drop, true, false, out );
}

void VR_PoseForward( float distance, float drop, XrPosef *out )
{
	VR_PoseInFront( distance, drop, false, false, out );
}

void VR_PoseMenu( float distance, float drop, qboolean head_facing, XrPosef *out )
{
	VR_PoseInFront( distance, drop, head_facing, true, out );
}

/*
VR_PlacePanel

Puts the loading panel 2 m in front of where the head faces, at eye
height.
*/
static void VR_PlacePanel( void )
{
	VR_PoseAhead( VR_PANEL_DISTANCE, 0.0f, &vr.panel_pose );
}

qboolean VR_HandAimPose( int hand, XrPosef *out )
{
	float dyaw, dpitch;

	if( !vr.running || !vr.display_time || vr.space == XR_NULL_HANDLE )
		return false;

	// vr_debug_hands: the same fake hands VR_UpdateHands draws
	if( VR_DebugHands( &dyaw, &dpitch ))
	{
		if( !vr.views_valid )
			return false;
		VR_FakeAimPose( hand, dyaw, dpitch, out );
		return true;
	}

	return VR_GetHandPose( hand, VR_POSE_AIM, vr.display_time, vr.space, out );
}

qboolean VR_HeadPlayPosition( XrVector3f *out )
{
	const XrVector3f *l = &vr.views[0].pose.position, *r = &vr.views[1].pose.position;

	if( !vr.running || !vr.views_valid )
		return false;

	out->x = ( l->x + r->x ) * 0.5f;
	out->y = ( l->y + r->y ) * 0.5f;
	out->z = ( l->z + r->z ) * 0.5f;
	return true;
}

qboolean VR_HandPlayPosition( int hand, vec3_t out )
{
	XrPosef grip;

	if( !vr.running || !vr.display_time || vr.space == XR_NULL_HANDLE )
		return false;

	// vr_debug_hands: the same fake hands VR_UpdateHands draws
	if( VR_DebugHands( NULL, NULL ))
	{
		if( !vr.views_valid )
			return false;
		VR_FakeHandPose( hand, &grip );
	}
	else if( !VR_GetHandPose( hand, VR_POSE_GRIP, vr.display_time, vr.space, &grip ))
		return false;

	VR_PlayPosition( &grip.position, out );
	return true;
}

static void VR_SetTransition( int transition, double now )
{
	vr.transition = transition;
	vr.transition_time = now;
	vr.hold_frames = 0;
	vr.fadeout_done = false;
}

/*
VR_UpdateTransition

Once per submitted frame, decides what the headset gets:

NONE     playing: the eyes.
FADEOUT  a changelevel is queued and held back (VR_FadingOut): the eyes,
         fading to black over vr_levelfade (the fade is set in
         VR_WaitFrame, before the frame is drawn). The frame that reaches
         black counts as loading, so it already sends the panel.
LOADING  from the frame that triggers a load until the game is back:
         only the loading panel (or nothing, if it couldn't be drawn).
         The last frame before the engine blocks is a panel frame, so
         while the engine is frozen the runtime keeps drawing a
         world-locked panel with fresh head tracking, never a stuck world.
HOLD     loaded: the eyes are drawn again but the panel stays for a few
         frames, so the hitches of the first frames stay hidden.
FADEIN   the eyes are submitted, fading in from black over vr_loadfade.

Other loads (a save, a new game, a death reload) and changelevels with
vr_levelfade 0 cut straight to the panel.
*/
static void VR_UpdateTransition( void )
{
	double now = Platform_DoubleTime(), dt = now - vr.transition_last;
	qboolean loading = VR_GameLoading( ), paused = VR_Unfocused( );

	vr.transition_last = now;

	if( paused != vr.game_paused )
	{
		vr.game_paused = paused;
		Con_Printf( "VR: %s\n", paused ? "the headset lost focus, game paused" : "the headset has focus again, game resumed" );
	}

	if( loading && vr.transition != VR_TRANSITION_LOADING )
	{
		if( vr.transition == VR_TRANSITION_FADEOUT )
			Con_Printf( "VR: faded out in %.2f s\n", now - vr.transition_time );
		if( vr.transition == VR_TRANSITION_NONE || vr.transition == VR_TRANSITION_FADEOUT )
			VR_PlacePanel( );
		Con_Printf( "VR: loading, the headset shows the loading panel\n" );
		VR_SetTransition( VR_TRANSITION_LOADING, now );
		// black from here until the fade-in: the eyes drawn under the panel
		// in HOLD are the ones the first FADEIN frame submits (the state
		// changes after they're drawn), so they must already be faded out
		vr.load_fade = vr_loadfade.value > 0.0f ? 1.0f : 0.0f;
		return;
	}

	switch( vr.transition )
	{
	case VR_TRANSITION_NONE:
		if( VR_FadingOut( ))
		{
			Con_Printf( "VR: level change, fading out\n" );
			VR_SetTransition( VR_TRANSITION_FADEOUT, now );
			vr.load_fade = 0.0f;
		}
		break;
	case VR_TRANSITION_FADEOUT:
		// still fading, or the queued level change went away without a
		// load (disconnect, error): back to playing
		if( !VR_FadingOut( ))
		{
			VR_SetTransition( VR_TRANSITION_NONE, now );
			vr.load_fade = 0.0f;
		}
		break;
	case VR_TRANSITION_LOADING:
		if( !loading )
		{
			Con_Printf( "VR: loaded in %.2f s\n", now - vr.transition_time );
			VR_SetTransition( VR_TRANSITION_HOLD, now );
		}
		break;
	case VR_TRANSITION_HOLD:
		if( vr.eyes_written )
			vr.hold_frames++;

		// the main menu's scene also waits for its NPCs to take their places
		if( vr.hold_frames >= VR_HOLD_FRAMES && now - vr.transition_time >= VR_HOLD_TIME
			&& ( !VR_MainMenuSettling( ) || now - vr.transition_time >= VR_HOLD_SETTLE_MAX ))
		{
			if( cl.background )
				Con_Printf( "VR: menu scene shown after holding %.2f s, server time %.2f, at %.2f s\n", now - vr.transition_time, cl.mtime[0], host.realtime );
			VR_SetTransition( VR_TRANSITION_FADEIN, now );
			vr.load_fade = vr_loadfade.value > 0.0f ? 1.0f : 0.0f;
		}
		break;
	case VR_TRANSITION_FADEIN:
		if( vr_loadfade.value > 0.0f )
			vr.load_fade -= dt / vr_loadfade.value;
		else vr.load_fade = 0.0f;

		if( vr.load_fade <= 0.0f )
		{
			vr.load_fade = 0.0f;
			vr.panel_valid = false; // the next load draws it again
			VR_SetTransition( VR_TRANSITION_NONE, now );
		}
		break;
	default:
		break;
	}
}

static void VR_SubmitFrame( void )
{
	XrFrameEndInfo info = { XR_TYPE_FRAME_END_INFO };
	XrCompositionLayerProjection layer = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
	XrCompositionLayerQuad quad = { XR_TYPE_COMPOSITION_LAYER_QUAD };
	XrCompositionLayerProjectionView views[2];
	XrCompositionLayerQuad menu = { XR_TYPE_COMPOSITION_LAYER_QUAD };
	const XrCompositionLayerBaseHeader *layers[2];
	XrResult result;
	int eye;

	if( !vr.frame_begun )
		return;

	VR_UpdateTransition( );

	info.displayTime = vr.display_time;
	info.environmentBlendMode = vr.blend_mode;
	info.layerCount = 0;
	info.layers = NULL;

	if( vr.transition == VR_TRANSITION_LOADING || vr.transition == VR_TRANSITION_HOLD )
	{
		// opaque quad on black, placed in the room; if it couldn't be drawn
		// the frame goes out empty
		if( vr.panel_valid )
		{
			quad.space = vr.space;
			quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
			quad.subImage.swapchain = vr.panel_swapchain;
			quad.subImage.imageRect.extent.width = VR_PANEL_WIDTH;
			quad.subImage.imageRect.extent.height = VR_PANEL_HEIGHT;
			quad.pose = vr.panel_pose;
			quad.size.width = VR_PANEL_METRES;
			quad.size.height = VR_PANEL_METRES * VR_PANEL_HEIGHT / VR_PANEL_WIDTH;
			layers[0] = (const XrCompositionLayerBaseHeader *)&quad;

			info.layerCount = 1;
			info.layers = layers;
			vr.frames_panel++;
		}
	}
	// a frame where the eyes weren't filled (menus before the first copy,
	// shouldRender false) goes out with no layers
	else if( vr.eyes_written )
	{
		for( eye = 0; eye < 2; eye++ )
		{
			memset( &views[eye], 0, sizeof( views[eye] ));
			views[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
			views[eye].pose = vr.views[eye].pose;
			views[eye].fov = vr.views[eye].fov;
			views[eye].subImage.swapchain = vr.swapchain[eye];
			views[eye].subImage.imageRect.extent.width = vr.eye_width;
			views[eye].subImage.imageRect.extent.height = vr.eye_height;
		}

		layer.space = vr.space;
		layer.viewCount = 2;
		layer.views = views;
		layers[0] = (const XrCompositionLayerBaseHeader *)&layer;

		info.layerCount = 1;
		info.layers = layers;
		vr.submits_layers = true; // from now on the headset paces frames

		// the pause menu floats in the room over the world
		if( VR_MenuOpen( ) && vr.menu_drawn )
		{
			menu.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT; // premultiplied
			menu.space = vr.space;
			menu.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
			menu.subImage.swapchain = vr.panel_swapchain; // shared, see VR_CreatePanel
			menu.subImage.imageRect.extent.width = VR_MENU_WIDTH;
			menu.subImage.imageRect.extent.height = VR_MENU_HEIGHT;
			menu.pose = *VR_MenuPose( );
			menu.size.width = VR_MENU_METRES;
			menu.size.height = VR_MENU_METRES * VR_MENU_HEIGHT / VR_MENU_WIDTH;
			layers[1] = (const XrCompositionLayerBaseHeader *)&menu;
			info.layerCount = 2;
		}
		// or a notice, low ahead of the head, from the same swapchain's middle rows
		else if( vr.notice_drawn )
		{
			menu.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT; // premultiplied
			menu.space = vr.space;
			menu.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
			menu.subImage.swapchain = vr.panel_swapchain;
			menu.subImage.imageRect.offset.y = VR_NOTICE_Y;
			menu.subImage.imageRect.extent.width = VR_NOTICE_WIDTH;
			menu.subImage.imageRect.extent.height = VR_NOTICE_HEIGHT;
			menu.pose = vr.notice_pose;
			menu.size.width = VR_NOTICE_METRES;
			menu.size.height = VR_NOTICE_METRES * VR_NOTICE_HEIGHT / VR_NOTICE_WIDTH;
			layers[1] = (const XrCompositionLayerBaseHeader *)&menu;
			info.layerCount = 2;
		}
	}

	vr.eyes_written = false;
	vr.notice_drawn = false;

	{
		double t = Platform_DoubleTime();
		result = pxrEndFrame( vr.session, &info );
		vr.submit_time += Platform_DoubleTime() - t;
	}
	vr.frame_begun = false;

	if( XR_FAILED( result ))
		Con_Printf( S_ERROR "VR: xrEndFrame failed: %s\n", VR_ResultString( result ));
	else vr.frames++;
}

/*
VR_RecordFrame

Called right before xrWaitFrame with the time: the loop since the last
xrWaitFrame started is over. If it took over 1.5 display periods while
the headset paces the frames, it goes into the hitch ring with where the
time went: the wait, drawing the eyes, xrEndFrame, and the rest (the
game, sound, the client) is loop minus those. Fixed memory only, so
recording a slow frame can't slow the next one.
*/
static void VR_RecordFrame( double now )
{
	double loop = now - vr.loop_start;
	double period = vr.display_period / 1e9;

	// where an average frame's time goes, loads and long gaps left out
	if( vr.loop_start > 0.0 && vr.paced && vr.transition == VR_TRANSITION_NONE && loop < 0.1 )
	{
		vr.loop_total += loop;
		vr.loopwait_total += vr.wait_time;
		vr.render_total += vr.render_time;
		vr.submit_total += vr.submit_time;
		vr.loop_frames++;
	}

	if( vr.loop_start > 0.0 && vr.paced && period > 0.0 && loop > 1.5 * period )
	{
		vr_hitch_t *h = &vr.hitches[vr.hitch_count % VR_HITCHES];

		h->when = now - vr.begin_time;
		h->loop = (float)( loop * 1000.0 );
		h->wait = (float)( vr.wait_time * 1000.0 );
		h->render = (float)( vr.render_time * 1000.0 );
		h->submit = (float)( vr.submit_time * 1000.0 );
		h->transition = vr.transition;
		h->state = cls.state;
		h->menu = VR_MenuOpen( );
		Q_strncpy( h->map, cl.worldmodel ? cl.worldmodel->name : "", sizeof( h->map ));
		vr.hitch_count++;
	}

	vr.loop_start = now;
	vr.wait_time = vr.render_time = vr.submit_time = 0.0;
}

static void VR_PrintHitches( void )
{
	static const char *transitions[] = { "playing", "loading", "holding", "fading in", "fading out" };
	uint32_t i, first;

	if( vr.loop_frames )
	{
		double n = vr.loop_frames / 1000.0; // totals in seconds, averages in ms
		double rest = vr.loop_total - vr.loopwait_total - vr.render_total - vr.submit_total;

		Con_Printf( "VR: an average frame in play: %.2f ms = wait %.2f + eyes %.2f + xrEndFrame %.2f + game %.2f\n",
			vr.loop_total / n, vr.loopwait_total / n, vr.render_total / n, vr.submit_total / n, rest / n );
	}

	Con_Printf( "VR: %u slow frames (over 1.5 display periods)%s\n", vr.hitch_count,
		vr.hitch_count > VR_HITCHES ? va( ", the last %d:", VR_HITCHES ) : vr.hitch_count ? ":" : "" );

	first = vr.hitch_count > VR_HITCHES ? vr.hitch_count - VR_HITCHES : 0;
	for( i = first; i < vr.hitch_count; i++ )
	{
		const vr_hitch_t *h = &vr.hitches[i % VR_HITCHES];
		float rest = h->loop - h->wait - h->render - h->submit;

		Con_Printf( "VR:   at %7.1f s: %6.1f ms = wait %5.1f + eyes %5.1f + xrEndFrame %5.1f + game %6.1f  (%s%s, cls.state %d, %s)\n",
			h->when, h->loop, h->wait, h->render, h->submit, rest,
			h->transition >= 0 && h->transition < (int)ARRAYSIZE( transitions ) ? transitions[h->transition] : "?",
			h->menu ? ", VR menu up" : "", h->state, h->map[0] ? h->map : "no map" );
	}
}

void VR_WaitFrame( void )
{
	XrFrameWaitInfo wait_info = { XR_TYPE_FRAME_WAIT_INFO };
	XrFrameBeginInfo begin_info = { XR_TYPE_FRAME_BEGIN_INFO };
	XrFrameState state = { XR_TYPE_FRAME_STATE };
	XrResult result;

	VR_UpdatePacing( );

	vr.frame_step_valid = false;

	if( !vr.running )
		return;

	// a Host_Error/longjmp skipped last frame's VR_EndFrame, close it now
	// so every xrWaitFrame stays paired with one xrBeginFrame/xrEndFrame
	VR_SubmitFrame( );

	// the fade before a level change is set once, before anything of this
	// frame is drawn: the frame that reaches black must count as loading
	// in the swap hook (panel drawn) and in Host_RunFrame (load let go)
	if( vr.transition == VR_TRANSITION_FADEOUT && !vr.fadeout_done )
	{
		double t = vr_levelfade.value > 0.0f ? ( Platform_DoubleTime() - vr.transition_time ) / vr_levelfade.value : 1.0;

		vr.load_fade = (float)Q_min( t, 1.0 );
		if( t >= 1.0 )
			vr.fadeout_done = true;
	}

	// no frame is open here, the only safe moment to rebuild the eye swapchains
	VR_CheckEyeTargets( );
	if( !vr.running )
		return;

	// blocks until the runtime wants the next frame; this is the frame limiter
	{
		double t = Platform_DoubleTime();

		VR_RecordFrame( t ); // the loop that ends here
		result = pxrWaitFrame( vr.session, &wait_info, &state );
		vr.wait_time = Platform_DoubleTime() - t;
		vr.wait_total += vr.wait_time;
		vr.wait_max = Q_max( vr.wait_max, vr.wait_time );
	}
	if( XR_FAILED( result ))
	{
		if( !vr.warned_wait )
			Con_Printf( S_ERROR "VR: xrWaitFrame failed: %s\n", VR_ResultString( result ));
		vr.warned_wait = true;
		return;
	}

	vr.display_time = state.predictedDisplayTime;
	vr.display_period = state.predictedDisplayPeriod;
	vr.should_render = state.shouldRender;

	// the time between the images the player sees, for VR_FrameTime; a long
	// gap (a blocking load, a pause) falls back to the wall clock
	if( vr.prev_display_time > 0 && vr.display_time > vr.prev_display_time )
	{
		vr.frame_step = ( vr.display_time - vr.prev_display_time ) / 1e9;
		vr.frame_step_valid = vr.frame_step < 0.1;
	}
	vr.prev_display_time = vr.display_time;

	// XR_FRAME_DISCARDED is a success code, the frame must still be ended
	result = pxrBeginFrame( vr.session, &begin_info );
	if( XR_FAILED( result ))
	{
		Con_Printf( S_ERROR "VR: xrBeginFrame failed: %s\n", VR_ResultString( result ));
		return;
	}

	vr.frame_begun = true;
	vr.eyes_written = false;
	VR_LocateViews( );
}

void VR_EndFrame( void )
{
	VR_SubmitFrame( );
}

/*
VR_FrameTime

How far the game moves on this frame. xrWaitFrame returns a few ms
earlier or later from frame to frame, so the wall clock measured after it
gives uneven steps (9 ms, then 13 ms...), while the headset shows the
frames exactly a display period apart: moving things then speed up and
slow down a little, a micro stutter with no late frame. Stepping by the
difference between the predicted display times moves the game exactly as
far as the time between the images. A dropped frame shows up as a double
step there too. Falls back to the wall clock when there's no display time
(no session, a long gap) or vr_displaytime is 0.
*/
double VR_FrameTime( double wall )
{
	double off;

	// without submitted layers SteamVR doesn't block, so the loop doesn't
	// run at the display rate and the display times say nothing about it
	if( !vr.frame_step_valid || !VR_PacesFrames( ))
		return wall;

	off = fabs( wall - vr.frame_step );
	vr.step_jitter_total += off;
	vr.step_jitter_max = Q_max( vr.step_jitter_max, off );
	vr.step_frames++;

	return vr_displaytime.value ? vr.frame_step : wall;
}

qboolean VR_PacesFrames( void )
{
	return vr.paced;
}

static void VR_Info_f( void )
{
	if( !vr.initialized )
	{
		Con_Printf( "VR: not active: no headset yet (OpenXR failed to start, see the log), trying again every %.0f s\n", VR_RETRY_SECONDS );
		return;
	}

	Con_Printf( "VR: active, eye size %ux%u, session %s, %s space\n", vr.eye_width, vr.eye_height,
		VR_SessionStateString( vr.session_state ),
		vr.space_type == XR_REFERENCE_SPACE_TYPE_STAGE ? "STAGE" : "LOCAL" );

	if( vr.running )
		VR_PrintFrameStats( );

	{
		static const char *names[] = { "playing", "loading (panel)", "loaded, holding the panel", "fading in", "fading out before a level change" };
		Con_Printf( "VR: %s (black %.2f, %.2f s in), game %s\n", names[bound( 0, vr.transition, 4 )], vr.load_fade,
			Platform_DoubleTime() - vr.transition_time, vr.game_paused ? "paused (no focus)" : "running" );
	}

	VR_MenuInfo( );
	VR_NoticeInfo( );

	Con_Printf( "VR: room scale %s, player at %.1f %.1f %.1f yaw %.0f, head %.1f units away, wall fade %.2f\n",
		vr_roomscale.value ? "on" : "off", cl.simorg[0], cl.simorg[1], cl.simorg[2], cl.viewangles[YAW],
		sqrtf( vr.room_gap[0] * vr.room_gap[0] + vr.room_gap[1] * vr.room_gap[1] ), vr.fade );
	Con_Printf( "VR: view floor %.1f, box bottom %.1f (stairs smoothed by up to %.1f units so far)\n",
		vr.feet_valid ? vr.feet_z : VR_BoxBottom( ), VR_BoxBottom( ), vr.stair_lag_max );
	Con_Printf( "VR: head %.2f m above the floor (crouch below %.2f m), %s, %s, view lowered %.1f units\n",
		vr.head_height / Q_max( 1.0f, vr_worldscale.value ), vr_crouchheight.value,
		cl.local.usehull == 1 ? "ducked" : "standing", cl.local.onground != -1 ? "on the ground" : "in the air", vr.duck_lower );
	Con_Printf( "VR: ceiling at %.1f, view lowered %.1f units more to keep the head under it\n", vr.ceiling_z, vr.ceiling_lower );
	Con_Printf( "VR: moving at %.0f units/s (%.1f m/s) horizontally\n", sqrtf( cl.simvel[0] * cl.simvel[0] + cl.simvel[1] * cl.simvel[1] ),
		sqrtf( cl.simvel[0] * cl.simvel[0] + cl.simvel[1] * cl.simvel[1] ) / Q_max( 1.0f, vr_worldscale.value ));

	{
		int hand;

		for( hand = 0; hand < 2; hand++ )
		{
			if( vr.hand_valid[hand] )
				Con_Printf( "VR: %s hand at %.1f %.1f %.1f, aiming %.0f %.0f %.0f, %s, %.1f units from the controller\n", hand ? "right" : "left",
					vr.hand_origin[hand][0], vr.hand_origin[hand][1], vr.hand_origin[hand][2],
					vr.hand_angles[hand][0], vr.hand_angles[hand][1], vr.hand_angles[hand][2],
					vr.hand_blocked[hand] ? "against a wall" : vr.hand_at_head[hand] ? "kept out of the head" : vr.hand_separated[hand] ? "easing back" : "free",
					VectorDistance( vr.hand_origin[hand], vr.hand_tracked[hand] ));
			else Con_Printf( "VR: %s hand not tracked\n", hand ? "right" : "left" );
		}
		Con_Printf( "VR: head at %.1f %.1f %.1f facing %.0f %.0f %.0f, sound listener at %.1f %.1f %.1f\n",
			vr.head_origin[0], vr.head_origin[1], vr.head_origin[2],
			vr.head_angles[0], vr.head_angles[1], vr.head_angles[2],
			snd.origin[0], snd.origin[1], snd.origin[2] );
		Con_Printf( "VR: head %s water (body waterlevel %d, fog and sound use %d)\n",
			vr.head_in_water ? "in" : "out of", cl.local.waterlevel, VR_WaterLevel( cl.local.waterlevel ));
		if( vr.muzzle_model )
			Con_Printf( "VR: %s muzzle %.1f %.1f %.1f from the hand (%s)\n", vr.muzzle_model->name,
				vr.muzzle_local[0], vr.muzzle_local[1], vr.muzzle_local[2], vr.muzzle_measured ? "from the model's shape" : "length table" );
		Con_Printf( "VR: weapon model at %.1f %.1f %.1f\n", clgame.viewent.origin[0], clgame.viewent.origin[1], clgame.viewent.origin[2] );
		Con_Printf( "VR: last command aims %.0f %.0f, body yaw %.0f, gun start %s %.1f %.1f %.1f from the player\n",
			cl.cmd.viewangles[PITCH], cl.cmd.viewangles[YAW], cl.viewangles[YAW],
			Cvar_VariableValue( "vr_aim_active" ) ? "at the hand," : "at the eyes,",
			Cvar_VariableValue( "vr_aim_x" ), Cvar_VariableValue( "vr_aim_y" ), Cvar_VariableValue( "vr_aim_z" ));
		Con_Printf( "VR: touch points: left %s %.1f %.1f %.1f, right %s %.1f %.1f %.1f from the player%s%s\n",
			FBitSet( (int)vr_touch_flags.value, 1 ) ? "" : "(none)", vr_touch_lx.value, vr_touch_ly.value, vr_touch_lz.value,
			FBitSet( (int)vr_touch_flags.value, 2 ) ? "" : "(none)", vr_touch_rx.value, vr_touch_ry.value, vr_touch_rz.value,
			FBitSet( (int)vr_touch_flags.value, 4 ) ? ", left grips free" : "", FBitSet( (int)vr_touch_flags.value, 8 ) ? ", right grips free" : "" );
		for( hand = 0; hand < 2; hand++ )
		{
			if( vr.snap_blend[hand] > 0.0f )
				Con_Printf( "VR: %s hand holds a lever or wheel (%.0f%% there), the controller %.1f units away\n", hand ? "right" : "left",
					vr.snap_blend[hand] * 100.0f, VectorDistance( vr.hand_tracked[hand], vr.hand_origin[hand] ));
			else if( vr.point_weight[hand] > 0.0f )
				Con_Printf( "VR: %s hand near a button, pointing %.0f%%\n", hand ? "right" : "left", vr.point_weight[hand] * 100.0f );
			else Con_Printf( "VR: %s hand holds nothing it was snapped to\n", hand ? "right" : "left" );
		}
		if( FBitSet( (int)vr_touch_flags.value, 3 ))
			Con_Printf( "VR: touch points at the controllers: left %.1f %.1f %.1f, right %.1f %.1f %.1f\n",
				vr_reach_lx.value, vr_reach_ly.value, vr_reach_lz.value, vr_reach_rx.value, vr_reach_ry.value, vr_reach_rz.value );
		if( FBitSet( (int)vr_touch_flags.value, 64 ))
			Con_Printf( "VR: melee point (the weapon's end at the controller) %.1f %.1f %.1f from the player, moving %.2f m/s\n",
				vr_melee_x.value, vr_melee_y.value, vr_melee_z.value, vr_melee_v.value );
		if( vr.grab_model )
		{
			const vr_weapon_shape_t *shape = VR_WeaponShape( vr.grab_model );
			vec3_t f, r, u, rel, c, d;

			// both hands in the gun's axes (forward, right, up from the grip)
			AngleVectors( vr.hand_angles[VR_HAND_RIGHT], f, r, u );
			VectorSubtract( vr.hand_tracked[VR_HAND_LEFT], vr.hand_origin[VR_HAND_RIGHT], rel );
			VR_WorldToGun( f, r, u, rel, c );
			VectorSubtract( vr.hand_origin[VR_HAND_LEFT], vr.hand_origin[VR_HAND_RIGHT], rel );
			VR_WorldToGun( f, r, u, rel, d );
			Con_Printf( "VR: from the gun's grip, the left controller is at %.1f %.1f %.1f and the left hand drawn at %.1f %.1f %.1f (forward right up)\n",
				c[0], c[1], c[2], d[0], d[1], d[2] );

			if( shape && vr.grab_point >= 0 && vr.grab_point < shape->num_grabs )
				Con_Printf( "VR: left hand holds grab point \"%s\" of %s%s\n", shape->grabs[vr.grab_point].name, vr.grab_model->name,
					vr.twohanded ? ", aiming with both hands" : "" );
			else if( shape && vr.grab_near >= 0 && vr.grab_near < shape->num_grabs )
				Con_Printf( "VR: left hand reaching for grab point \"%s\" of %s\n", shape->grabs[vr.grab_near].name, vr.grab_model->name );
			else Con_Printf( "VR: left hand %s %s (%d boxes)\n", vr.offhand_on_gun ? "against" : "clear of",
				vr.grab_model->name, shape ? shape->num_boxes : 0 );
		}
		Con_Printf( "VR: recoil: barrel up %.1f, sideways %.1f degrees, back %.1f units\n", vr.recoil[0], vr.recoil[1], vr.recoil[2] );
		if( vr.flashlight_on )
			Con_Printf( "VR: flashlight on, lighting %.1f %.1f %.1f\n",
				vr.flashlight_spot[0], vr.flashlight_spot[1], vr.flashlight_spot[2] );
		else Con_Printf( "VR: flashlight off\n" );
		if( VR_HeadlampZone( ))
			Con_Printf( "VR: left hand at the head flashlight's switch\n" );
		VR_ReloadInfo( );
		VR_HapticsInfo( );
		VR_ClimbInfo( );
		VR_HandsInfo( );
		VR_HandScreenInfo( );
		VR_WheelInfo( );
		VR_GripInfo( clgame.viewent.model );
	}
}

XrInstance VR_GetInstance( void )
{
	return vr.instance;
}

XrSession VR_GetSession( void )
{
	return vr.session;
}

qboolean VR_SessionFocused( void )
{
	return vr.running && vr.session_state == XR_SESSION_STATE_FOCUSED;
}

qboolean VR_HasFrameController( void )
{
	return vr.has_frame_controller;
}

float VR_HeadYaw( void )
{
	return vr.head_yaw;
}

float VR_HeadPitch( void )
{
	return vr.head_pitch;
}

qboolean VR_HandYaw( int hand, float *yaw )
{
	if( !vr.running || hand < 0 || hand > 1 || !vr.hand_valid[hand] )
		return false;

	*yaw = vr.hand_play_yaw[hand];
	return true;
}

qboolean VR_HandPitch( int hand, float *pitch )
{
	if( !vr.running || hand < 0 || hand > 1 || !vr.hand_valid[hand] )
		return false;

	*pitch = vr.hand_pitch[hand];
	return true;
}

int VR_WaterLevel( int waterlevel )
{
	if( !vr.running || vr.head_water_frame != host.framecount )
		return waterlevel; // no eyes this frame: menus, loading, no headset

	if( vr.head_in_water )
		return 3;
	return Q_min( waterlevel, 2 );
}

void VR_ListenerView( struct ref_viewpass_s *rvp )
{
	// only called for frames whose eyes were drawn, so the head is fresh
	VectorCopy( vr.head_origin, rvp->vieworigin );
	VectorCopy( vr.head_angles, rvp->viewangles );
}

qboolean VR_RightHandAim( vec3_t origin, vec3_t angles )
{
	if( !vr.running || !vr_handweapon.value || !vr.hand_valid[VR_HAND_RIGHT] || cls.state != ca_active )
		return false;

	VectorCopy( vr.hand_origin[VR_HAND_RIGHT], origin );
	VectorCopy( vr.hand_angles[VR_HAND_RIGHT], angles );
	return true;
}

qboolean VR_Active( void )
{
	return vr.initialized;
}

void VR_Init( void )
{
	Cmd_AddCommand( "vr_info", VR_Info_f, "print OpenXR runtime and headset state" );
	Cvar_RegisterVariable( &vr_worldscale );
	Cvar_RegisterVariable( &vr_heightoffset );
	Cvar_RegisterVariable( &vr_mirror );
	Cvar_RegisterVariable( &vr_roomscale );
	Cvar_RegisterVariable( &vr_renderscale );
	Cvar_RegisterVariable( &vr_msaa );
	Cvar_RegisterVariable( &vr_handweapon );
	Cvar_RegisterVariable( &vr_debug_headmove );
	Cvar_RegisterVariable( &vr_crouchheight );
	Cvar_RegisterVariable( &vr_stairsmooth );
	Cvar_RegisterVariable( &vr_handcollide );
	Cvar_RegisterVariable( &vr_weaponcollide );
	Cvar_RegisterVariable( &vr_grab_needgrip );
	Cvar_RegisterVariable( &vr_debug_offhand );
	Cvar_RegisterVariable( &vr_debug_handlift );
	Cvar_RegisterVariable( &vr_twohanded );
	Cvar_RegisterVariable( &vr_recoil );
	Cvar_RegisterVariable( &vr_recoil_pending );
	Cvar_RegisterVariable( &vr_touchbuttons );
	Cvar_RegisterVariable( &vr_touch_lx );
	Cvar_RegisterVariable( &vr_touch_ly );
	Cvar_RegisterVariable( &vr_touch_lz );
	Cvar_RegisterVariable( &vr_touch_rx );
	Cvar_RegisterVariable( &vr_touch_ry );
	Cvar_RegisterVariable( &vr_touch_rz );
	Cvar_RegisterVariable( &vr_reach_lx );
	Cvar_RegisterVariable( &vr_reach_ly );
	Cvar_RegisterVariable( &vr_reach_lz );
	Cvar_RegisterVariable( &vr_reach_rx );
	Cvar_RegisterVariable( &vr_reach_ry );
	Cvar_RegisterVariable( &vr_reach_rz );
	Cvar_RegisterVariable( &vr_reach_lpitch );
	Cvar_RegisterVariable( &vr_reach_lyaw );
	Cvar_RegisterVariable( &vr_reach_lroll );
	Cvar_RegisterVariable( &vr_reach_rpitch );
	Cvar_RegisterVariable( &vr_reach_ryaw );
	Cvar_RegisterVariable( &vr_reach_rroll );
	Cvar_RegisterVariable( &vr_touch_flags );
	Cvar_RegisterVariable( &vr_touch_haptic );
	Cvar_RegisterVariable( &vr_touchsnap );
	Cvar_RegisterVariable( &vr_pick_target );
	Cvar_RegisterVariable( &vr_pickoutline );
	Cvar_RegisterVariable( &vr_snap_flags );
	Cvar_RegisterVariable( &vr_snap_lx );
	Cvar_RegisterVariable( &vr_snap_ly );
	Cvar_RegisterVariable( &vr_snap_lz );
	Cvar_RegisterVariable( &vr_snap_lfx );
	Cvar_RegisterVariable( &vr_snap_lfy );
	Cvar_RegisterVariable( &vr_snap_lfz );
	Cvar_RegisterVariable( &vr_snap_lux );
	Cvar_RegisterVariable( &vr_snap_luy );
	Cvar_RegisterVariable( &vr_snap_luz );
	Cvar_RegisterVariable( &vr_snap_rx );
	Cvar_RegisterVariable( &vr_snap_ry );
	Cvar_RegisterVariable( &vr_snap_rz );
	Cvar_RegisterVariable( &vr_snap_rfx );
	Cvar_RegisterVariable( &vr_snap_rfy );
	Cvar_RegisterVariable( &vr_snap_rfz );
	Cvar_RegisterVariable( &vr_snap_rux );
	Cvar_RegisterVariable( &vr_snap_ruy );
	Cvar_RegisterVariable( &vr_snap_ruz );
	Cvar_RegisterVariable( &vr_snap_lw );
	Cvar_RegisterVariable( &vr_snap_rw );
	Cvar_RegisterVariable( &vr_head_x );
	Cvar_RegisterVariable( &vr_head_y );
	Cvar_RegisterVariable( &vr_head_z );
	Cvar_RegisterVariable( &vr_head_fx );
	Cvar_RegisterVariable( &vr_head_fy );
	Cvar_RegisterVariable( &vr_head_fz );
	Cvar_RegisterVariable( &vr_melee );
	Cvar_RegisterVariable( &vr_melee_speed );
	Cvar_RegisterVariable( &vr_melee_reach );
	Cvar_RegisterVariable( &vr_melee_x );
	Cvar_RegisterVariable( &vr_melee_y );
	Cvar_RegisterVariable( &vr_melee_z );
	Cvar_RegisterVariable( &vr_melee_v );
	Cvar_RegisterVariable( &vr_hidearms );
	Cvar_RegisterVariable( &vr_pinweapon );
	Cvar_RegisterVariable( &vr_twosided );
	Cvar_RegisterVariable( &vr_handpitch );
	VR_WeaponModelsInit( );
	VR_HandsInit( );
	VR_HandScreenInit( );
	VR_WheelInit( );
	VR_ReloadInit( );
	VR_HapticsInit( );
	VR_ClimbInit( );
	VR_MenuInit( );
	VR_GripInit( );
	VR_NoticeInit( );
	Cvar_RegisterVariable( &vr_weapon_length );
	Cvar_RegisterVariable( &vr_loadfade );
	Cvar_RegisterVariable( &vr_levelfade );
	Cvar_RegisterVariable( &vr_displaytime );
	Cvar_RegisterVariable( &vr_debug_unfocused );
	Cmd_AddCommand( "vr_recenter", VR_Recenter_f, "put the player back under the real head" );
	Cmd_AddCommand( "vr_calibrate", VR_Calibrate_f, "stand or sit normally and run it: sets vr_heightoffset so your head is at the game's eye height" );
	VR_RegisterInput( );

	vr_desktop_input = Sys_CheckParm( "-dev" ) != 0;
	vr_registered = true;
	VR_Start( );
}

/*
VR_Start

Starts OpenXR. There's no desktop game in a VR build: when it fails (no
headset, SteamVR not running) the window shows the waiting screen and
VR_PollEvents calls this again every VR_RETRY_SECONDS.
*/
static void VR_Start( void )
{
	vr_retry_time = Platform_DoubleTime( ) + VR_RETRY_SECONDS;

	if( !Sys_LoadLibrary( &openxr_loader_info ))
	{
		Con_Printf( S_ERROR "VR: can't load %s, waiting for it\n", openxr_loader_info.name );
		return;
	}

	if( !VR_CreateInstance( ) || !VR_GetSystem( ) || !VR_CreateSession( ) || !VR_CreateSpace( ) || !VR_CreateSwapchains( ) || !VR_InitInput( ))
	{
		VR_Shutdown( );
		Con_Printf( "VR: no headset, trying again in %.0f s\n", VR_RETRY_SECONDS );
		return;
	}

	vr.initialized = true;
	Con_Printf( "VR: OpenXR ready\n" );
}

qboolean VR_BlocksDesktopInput( void )
{
	return !vr_desktop_input;
}

void VR_Shutdown( void )
{
	if( vr.instance != XR_NULL_HANDLE )
		VR_DestroySession( );

	if( vr.instance != XR_NULL_HANDLE && pxrDestroyInstance )
		pxrDestroyInstance( vr.instance );

	Sys_FreeLibrary( &openxr_loader_info );
	memset( &vr, 0, sizeof( vr ));
}

#endif // XASH_OPENXR
