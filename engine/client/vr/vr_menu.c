/*
vr_menu.c - Half-Life: Convergence VR pause menu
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

/*
The pause menu is a panel that floats in the room in front of the player,
its own OpenXR quad layer (vr_openxr.c owns the swapchain, draws into it
through VR_MenuDraw and submits it over the eyes). The controller's menu
button opens it in a game instead of the 2D menu; the game pauses (through
VR_PausesGame) and the world dims behind it.

It looks like Half-Life's weapon selection: everything is drawn additively
in the HUD's orange, the buttons are translucent orange boxes like the
weapon buckets, each with a HUD weapon icon that lights up (its _s
picture) when pointed at, the pointed one gets the HUD's selection frame
(snapping in) and the HUD's divider beside it, and its description scans
out letter by letter like Half-Life's on-screen messages. The button labels
are Half-Life's own menu buttons (gfx/shell/btns_main.bmp, normal, glow
and pressed pictures for each), with the main menu's effects copied from
mainui: the pointed button glows and the glow fades out after it, the
pressed picture shows while the trigger is held (the click is on
release), pages fade in, and the clicked button's label flies up to
become the next page's title. Other text is the HUD font (creditsfont) at
whole-number scales. The sounds are the main menu's (launch_*.wav). The quad is submitted with
premultiplied alpha over a mostly transparent backdrop, so the orange adds
light to the world behind it exactly like the HUD does on the desktop.

The right hand points (its aim ray onto the panel), the trigger clicks.
Nothing here loads anything while the menu is up: the pictures and sounds
come in with the map (VR_LoadMenuAssets).

The same panel is the main menu. In VR, when Half-Life's menu is up with
nothing running, VR_MainMenuStart loads vr_mainmenu_scene's map as the
engine's background map (map_background: the player is frozen, nothing attacks,
Half-Life's menu stays active over it). While that runs, the eyes draw
the world (cl_view.c asks VR_MainMenuOpen) and the panel opens on its own
with the main menu's pages instead of the pause menu's. The menu button
swaps between it and Half-Life's 2D menu (vrm.gamemenu), which the eyes
then get as the desktop copy, as before. The scene can name where the
player stands (VR_MainMenuPlace), since spawn points are often cramped.
*/

#include "common.h"
#include "client.h"

#if XASH_OPENXR

#include "vr_local.h"
#include "ref_common.h" // refState, R_GetTextureParms
#include "const.h" // kRenderTransAdd
#include "platform/platform.h" // Platform_DoubleTime
#include "server.h" // sv, svs: placing the player on the background map

// Half-Life's HUD colors (hud.h in the client: RGB_YELLOWISH, RGB_REDISH)
#define VR_MENU_R 255
#define VR_MENU_G 160
#define VR_MENU_B 0

// layout, in panel pixels (VR_MENU_WIDTH x VR_MENU_HEIGHT)
#define VR_MENU_TITLE_X  64
#define VR_MENU_TITLE_Y  40
#define VR_MENU_BOX_X    64  // the button boxes, the HUD's selection frame's height
#define VR_MENU_BOX_W    500
#define VR_MENU_BOX_H    90
#define VR_MENU_BOX_GAP  12
#define VR_MENU_ITEMS_Y  136
#define VR_MENU_TEXT_PAD 28  // label from the box's left edge
#define VR_MENU_ICON_W   204 // the weapon icon at the box's right end: the HUD's 340 x 90 at 0.6
#define VR_MENU_ICON_H   54
#define VR_MENU_ICON_PAD 16  // from the box's right edge
#define VR_MENU_DIVIDER_X ( VR_MENU_BOX_X + VR_MENU_BOX_W + 20 ) // the HUD's divider beside the pointed box
#define VR_MENU_HELP_X   ( VR_MENU_BOX_X + VR_MENU_BOX_W + 44 ) // the pointed item's description
#define VR_MENU_HELP_W   ( VR_MENU_WIDTH - VR_MENU_HELP_X - 40 )

#define VR_MENU_DIM       0.6f  // how dark the world gets behind the menu
#define VR_MENU_DIM_TIME  0.15f // seconds the dimming takes
#define VR_MENU_PRESS     0.75f // trigger pulled this far clicks
#define VR_MENU_RELEASE   0.35f // ... and must go back under this before the next click
#define VR_BEAM_MISS      0.6f  // metres the laser beam reaches when it misses the panel
#define VR_MAIN_LAUNCH_HOLD 2.0 // seconds the main menu stays shut after it started a game, so it doesn't reopen before the load begins
#define VR_MENU_LABEL_SCALE 2     // button labels, times their 156 x 26 pictures
#define VR_MENU_BANNER_SCALE 3    // a page's title when it's the clicked button's label
#define VR_MENU_DECAY     0.512f  // seconds the glow takes to fade from a button left behind (mainui: 512 ms)
#define VR_MENU_FADE_TIME 0.2f    // seconds a page fades in and a title flies up (mainui's TTT_PERIOD)
#define VR_MENU_GLOW      176     // the glow picture's brightness under a pointed label (mainui: full, but on black)
#define VR_MENU_HOVER_IN  0.12f   // seconds the selection frame takes to snap in and the icon to light up
#define VR_MENU_FRAME_GROW 14.0f  // pixels the selection frame starts out bigger by
#define VR_MENU_SCAN_RATE 110.0f  // letters a second the description scans out at
#define VR_MAIN_SETTLE 1.5 // seconds of server time the menu scene runs behind the loading panel, so its NPCs reach their places (VR_MainMenuSettling)

typedef enum
{
	VR_MA_RESUME = 0,
	VR_MA_QUICKSAVE,
	VR_MA_QUICKLOAD,
	VR_MA_GAMEMENU,
	VR_MA_QUIT,
	VR_MA_QUIT_YES,
	VR_MA_QUIT_NO,
	VR_MA_NEWGAME,
	VR_MA_HAZARD,
	VR_MA_SKILL_EASY,
	VR_MA_SKILL_MEDIUM,
	VR_MA_SKILL_HARD,
	VR_MA_BACK, // to the main menu's first page
} vr_menu_action_t;

// Half-Life's menu buttons, rows of gfx/shell/btns_main.bmp (mainui's
// EDefaultBtns, Btns.h)
#define VR_BTN_NONE     -1 // no picture: the label in the HUD font
#define VR_BTN_NEWGAME   0
#define VR_BTN_RESUME    1
#define VR_BTN_HAZARD    2
#define VR_BTN_LOADGAME  4
#define VR_BTN_QUIT      7
#define VR_BTN_EASY      9
#define VR_BTN_MEDIUM   10
#define VR_BTN_DIFFICULT 11
#define VR_BTN_SAVEGAME 12
#define VR_BTN_CANCEL   14

// the HUD weapon icons in the boxes, rising through the weapon slots
// like the boxes go down (vr_icon_defs)
#define VR_ICON_NONE       -1
#define VR_ICON_CROWBAR     0
#define VR_ICON_GLOCK       1
#define VR_ICON_MP5         2
#define VR_ICON_GAUSS       3
#define VR_ICON_GRENADE     4
#define VR_ICON_RPG         5
#define VR_ICON_COUNT       6

#define VR_BTN_W      156 // pixels; each button has three 26 pixel rows: normal, glow, pressed
#define VR_BTN_H      26
#define VR_BTN_NORMAL 0
#define VR_BTN_GLOW   1
#define VR_BTN_PRESSED 2

typedef struct
{
	const char *label; // as the button's picture reads (logs, and the fallback text)
	const char *help;
	vr_menu_action_t action;
	int button; // VR_BTN_*
	int icon; // VR_ICON_*
} vr_menu_item_t;

typedef struct
{
	const char *title;
	const vr_menu_item_t *items;
	int count;
} vr_menu_page_t;

static const vr_menu_item_t vr_menu_main_items[] =
{
	{ "Resume game", "Back to the game.", VR_MA_RESUME, VR_BTN_RESUME, VR_ICON_CROWBAR },
	{ "Save game", "Saves in the quick save slot and carries on.", VR_MA_QUICKSAVE, VR_BTN_SAVEGAME, VR_ICON_GLOCK },
	{ "Load game", "Go back to the last quick save.", VR_MA_QUICKLOAD, VR_BTN_LOADGAME, VR_ICON_MP5 },
	{ "Game menu", "Half-Life's menu: saves, new game, options.", VR_MA_GAMEMENU, VR_BTN_NONE, VR_ICON_GAUSS },
	{ "Quit", "Leave Half-Life.", VR_MA_QUIT, VR_BTN_QUIT, VR_ICON_GRENADE },
};

static const vr_menu_item_t vr_menu_quit_items[] =
{
	{ "Quit", "Progress since the last save is lost.", VR_MA_QUIT_YES, VR_BTN_QUIT, VR_ICON_GRENADE },
	{ "Cancel", "Back to the menu.", VR_MA_QUIT_NO, VR_BTN_CANCEL, VR_ICON_NONE },
};

// the main menu, over the background map
static const vr_menu_item_t vr_menu_title_items[] =
{
	{ "New game", "Start Half-Life from the beginning.", VR_MA_NEWGAME, VR_BTN_NEWGAME, VR_ICON_CROWBAR },
	{ "Hazard course", "Learn to move and fight in the HEV suit.", VR_MA_HAZARD, VR_BTN_HAZARD, VR_ICON_GLOCK },
	{ "Load game", "Carry on from the last quick save.", VR_MA_QUICKLOAD, VR_BTN_LOADGAME, VR_ICON_MP5 },
	{ "Game menu", "Half-Life's menu: saved games and options.", VR_MA_GAMEMENU, VR_BTN_NONE, VR_ICON_GAUSS },
	{ "Quit", "Leave Half-Life.", VR_MA_QUIT, VR_BTN_QUIT, VR_ICON_GRENADE },
};

static const vr_menu_item_t vr_menu_skill_items[] =
{
	{ "Easy", "Enemies are weaker and do less damage.", VR_MA_SKILL_EASY, VR_BTN_EASY, VR_ICON_CROWBAR },
	{ "Medium", "Half-Life as it was meant to be played.", VR_MA_SKILL_MEDIUM, VR_BTN_MEDIUM, VR_ICON_GLOCK },
	{ "Difficult", "Enemies are tougher and hit harder.", VR_MA_SKILL_HARD, VR_BTN_DIFFICULT, VR_ICON_RPG },
	{ "Cancel", "Back to the main menu.", VR_MA_BACK, VR_BTN_CANCEL, VR_ICON_NONE },
};

static const vr_menu_item_t vr_menu_mainquit_items[] =
{
	{ "Quit", "Close Half-Life.", VR_MA_QUIT_YES, VR_BTN_QUIT, VR_ICON_GRENADE },
	{ "Cancel", "Back to the main menu.", VR_MA_BACK, VR_BTN_CANCEL, VR_ICON_NONE },
};

#define VR_PAGE_MAIN     0
#define VR_PAGE_QUIT     1
#define VR_PAGE_TITLE    2
#define VR_PAGE_SKILL    3
#define VR_PAGE_MAINQUIT 4

static const vr_menu_page_t vr_menu_pages[] =
{
	{ "Paused", vr_menu_main_items, ARRAYSIZE( vr_menu_main_items ) },
	{ "Quit Half-Life?", vr_menu_quit_items, ARRAYSIZE( vr_menu_quit_items ) },
	{ "Half-Life", vr_menu_title_items, ARRAYSIZE( vr_menu_title_items ) },
	{ "Difficulty", vr_menu_skill_items, ARRAYSIZE( vr_menu_skill_items ) },
	{ "Quit Half-Life?", vr_menu_mainquit_items, ARRAYSIZE( vr_menu_mainquit_items ) },
};

// a rectangle of a sprite's first frame, in the sprite's pixels
typedef struct
{
	const char *path;
	int x, y, w, h;
} vr_menu_pic_def_t;

typedef struct
{
	model_t *sprite;
	int x, y, w, h;
} vr_menu_pic_t;

// the 25th anniversary update's sharp HUD first, the original 640 HUD
// (the same pictures at half the size) for older installs
static const vr_menu_pic_def_t vr_selection_defs[] =
{
	{ "sprites/1280/hud_selection.spr", 0, 0, 340, 90 },
	{ "sprites/640hud3.spr", 0, 180, 170, 45 },
};

static const vr_menu_pic_def_t vr_divider_defs[] =
{
	{ "sprites/1280/hud_divider.spr", 0, 0, 4, 80 },
	{ "sprites/640hud7.spr", 240, 0, 2, 40 },
};

// [icon][0 = weapon, 1 = weapon_s (lit)][1280, 640], from sprites/weapon_*.txt
static const vr_menu_pic_def_t vr_icon_defs[VR_ICON_COUNT][2][2] =
{
	{ { { "sprites/1280/weapon_crowbar_weapon.spr", 0, 0, 340, 90 }, { "sprites/640hud1.spr", 0, 0, 170, 45 } },
	  { { "sprites/1280/weapon_crowbar_weapon_s.spr", 0, 0, 340, 90 }, { "sprites/640hud4.spr", 0, 0, 170, 45 } } },
	{ { { "sprites/1280/weapon_9mmhandgun_weapon.spr", 0, 0, 340, 90 }, { "sprites/640hud1.spr", 0, 45, 170, 45 } },
	  { { "sprites/1280/weapon_9mmhandgun_weapon_s.spr", 0, 0, 340, 90 }, { "sprites/640hud4.spr", 0, 45, 170, 45 } } },
	{ { { "sprites/1280/weapon_9mmar_weapon.spr", 0, 0, 340, 90 }, { "sprites/640hud1.spr", 0, 135, 170, 45 } },
	  { { "sprites/1280/weapon_9mmar_weapon_s.spr", 0, 0, 340, 90 }, { "sprites/640hud4.spr", 0, 135, 170, 45 } } },
	{ { { "sprites/1280/weapon_gauss_weapon.spr", 0, 0, 340, 90 }, { "sprites/640hud2.spr", 0, 90, 170, 45 } },
	  { { "sprites/1280/weapon_gauss_weapon_s.spr", 0, 0, 340, 90 }, { "sprites/640hud5.spr", 0, 90, 170, 45 } } },
	{ { { "sprites/1280/weapon_handgrenade_weapon.spr", 0, 0, 340, 90 }, { "sprites/640hud3.spr", 0, 0, 170, 45 } },
	  { { "sprites/1280/weapon_handgrenade_weapon_s.spr", 0, 0, 340, 90 }, { "sprites/640hud6.spr", 0, 0, 170, 45 } } },
	{ { { "sprites/1280/weapon_rpg_weapon.spr", 0, 0, 340, 90 }, { "sprites/640hud2.spr", 0, 45, 170, 45 } },
	  { { "sprites/1280/weapon_rpg_weapon_s.spr", 0, 0, 340, 90 }, { "sprites/640hud5.spr", 0, 45, 170, 45 } } },
};

// Half-Life's main menu sounds (mainui's uiSounds: in, out, launch, glow)
#define VR_SND_OPEN   "common/launch_upmenu1.wav"
#define VR_SND_CLOSE  "common/launch_dnmenu1.wav"
#define VR_SND_MOVE   "common/launch_glow1.wav"
#define VR_SND_SELECT "common/launch_select2.wav"

#define VR_MENU_BUTTONS_PIC "gfx/shell/btns_main.bmp"
#define VR_MENU_MAX_ITEMS 8

static CVAR_DEFINE_AUTO( vr_menu, "1", FCVAR_ARCHIVE, "the controller's menu button opens the VR pause menu in a game; 0 = Half-Life's 2D menu" );
static CVAR_DEFINE_AUTO( vr_mainmenu, "1", FCVAR_ARCHIVE, "in VR, the main menu is a panel over a 3D scene (vr_mainmenu_scene) instead of Half-Life's 2D menu" );
static CVAR_DEFINE_AUTO( vr_mainmenu_scene, "c1a0", FCVAR_ARCHIVE, "the VR main menu's background scene: \"map\" (a scene from vr_menu_scenes, or any map) or \"map x y z yaw\" (where the player stands: the standing player's origin, as vr_info prints it)" );
static CVAR_DEFINE_AUTO( vr_mainmenu_block, "", 0, "targetnames that never fire in the menu scene (the game DLL's FireTargets checks it), set from vr_menu_scenes when the scene loads" );
static CVAR_DEFINE_AUTO( vr_debug_menupoint, "", 0, "developer: point at \"x y\" panel pixels on the VR menu instead of with the right hand (the panel is 1024 x 704)" );

static struct
{
	qboolean open;
	qboolean main; // the open menu is the main menu (background map), not the pause menu
	qboolean gamemenu; // on the background map, the player chose Half-Life's 2D menu
	qboolean bg_started; // VR_MainMenuStart loaded the background since the last real game
	qboolean placed; // VR_MainMenuPlace ran for this background map
	double   launch_until; // the main menu started a game: don't reopen it before this
	int      page;
	int      hover; // item pointed at, -1 = none
	XrPosef  pose; // in the play space, set when the menu opens

	qboolean cursor_valid; // the pointer is on the panel
	float    cursor_x, cursor_y; // panel pixels from the top left

	// the laser beam, play space, see VR_MenuPointer
	qboolean   beam_valid;
	qboolean   beam_hit; // it ends on the panel
	XrVector3f beam_start, beam_end;

	qboolean trigger_down; // the right trigger is pulled (with hysteresis)
	qboolean hold_fire; // the menu closed with the trigger pulled: no shot until it's let go
	qboolean debug_click; // vr_debug_menuclick
	int      pressed; // item the trigger went down on, -1 = none; it clicks if the trigger comes up on it

	// effects, Platform_DoubleTime seconds
	double   page_time; // the page changed: it fades in
	double   unfocus_time[VR_MENU_MAX_ITEMS]; // the pointer left the item: its glow fades out
	int      banner_button; // the page's title is this button's label (VR_BTN_*), it flew up from...
	int      banner_item; // ...this item of the page before
	int      banner_dir; // 1 = flying up to the title, -1 = back down to banner_item, 0 = none
	double   banner_time;

	float    dim; // 0..1 of VR_MENU_DIM
	double   dim_time; // last update

	vr_menu_pic_t selection;
	vr_menu_pic_t divider;
	vr_menu_pic_t icons[VR_ICON_COUNT][2];
	double   hover_time; // the pointer reached vrm.hover: the frame snaps in, the description scans out
	int      buttons_tex; // btns_main.bmp, 0 = not found (labels in the HUD font)
	int      buttons_w, buttons_h; // its size in pixels
	int      buttons_count;

	float    sx, sy; // window units per panel pixel while drawing
	float    ox, oy; // window units where the panel's top left lands
	float    fade; // the page fading in, 0..1: everything is additive, so it scales the brightness
} vrm;

static void VR_LoadMenuPic( vr_menu_pic_t *pic, const vr_menu_pic_def_t *defs, int count )
{
	int i;

	memset( pic, 0, sizeof( *pic ));

	for( i = 0; i < count; i++ )
	{
		model_t *spr;

		if( !FS_FileExists( defs[i].path, false ))
			continue;

		spr = CL_LoadClientSprite( defs[i].path );
		if( !spr )
			continue;

		pic->sprite = spr;
		pic->x = defs[i].x;
		pic->y = defs[i].y;
		pic->w = defs[i].w;
		pic->h = defs[i].h;
		return;
	}
}

void VR_LoadMenuAssets( void )
{
	int i;

	VR_LoadMenuPic( &vrm.selection, vr_selection_defs, ARRAYSIZE( vr_selection_defs ));
	VR_LoadMenuPic( &vrm.divider, vr_divider_defs, ARRAYSIZE( vr_divider_defs ));
	for( i = 0; i < VR_ICON_COUNT; i++ )
	{
		VR_LoadMenuPic( &vrm.icons[i][0], vr_icon_defs[i][0], 2 );
		VR_LoadMenuPic( &vrm.icons[i][1], vr_icon_defs[i][1], 2 );
	}

	// Half-Life's menu buttons, one picture of 156 x 78 pixel rows; loaded
	// by name, so after the first map this only finds the texture again
	vrm.buttons_tex = 0;
	vrm.buttons_count = 0;
	if( FS_FileExists( VR_MENU_BUTTONS_PIC, false ))
	{
		int tex = ref.dllFuncs.GL_LoadTexture( VR_MENU_BUTTONS_PIC, NULL, 0, TF_IMAGE );
		int w = 0, h = 0;

		if( tex )
			R_GetTextureParms( &w, &h, tex );
		if( tex && w >= VR_BTN_W && h >= VR_BTN_H * 3 )
		{
			vrm.buttons_tex = tex;
			vrm.buttons_w = w;
			vrm.buttons_h = h;
			vrm.buttons_count = h / ( VR_BTN_H * 3 );
		}
	}

	// loaded with the map's sounds, so playing them reads nothing
	S_RegisterSound( VR_SND_OPEN );
	S_RegisterSound( VR_SND_CLOSE );
	S_RegisterSound( VR_SND_MOVE );
	S_RegisterSound( VR_SND_SELECT );
}

// local sounds on the static channel play while the game is paused
static void VR_MenuSound( const char *name )
{
	S_StartLocalSound( name, VOL_NORM, true );
}

/*
VR_MenuAvailable

The menu belongs to a running singleplayer game: not in Half-Life's own
menu or console, not on the menu's background map, not while loading.
*/
static qboolean VR_MenuAvailable( void )
{
	return vr_menu.value && cls.state == ca_active && !cl.background && cl.maxclients <= 1
		&& cls.key_dest == key_game && !UI_IsVisible( ) && !cls.disable_screen;
}

/*
VR_MainMenuAvailable

The main menu belongs to the background map, once it's loaded and while
nothing else (a load, the console) is in front of it.
*/
static qboolean VR_MainMenuAvailable( void )
{
	return vr_mainmenu.value && cls.state == ca_active && cl.background && !cls.demoplayback
		&& cls.key_dest != key_console && !cls.disable_screen && !UI_CreditsActive( )
		&& GameState->curstate == STATE_RUNFRAME && GameState->nextstate == STATE_RUNFRAME
		&& !VR_MainMenuSettling( ) && !VR_ShowingLoad( );
}

/*
VR_MainMenuSettling

True for the first VR_MAIN_SETTLE seconds of server time on the menu's
background map. The map's scripted_sequences only start a second after
it spawns (CCineMonster::Spawn), and until then the NPCs stand where the
mapper put them, not where the scene shows them (Barney beside his desk
instead of in his chair). VR_UpdateTransition keeps the loading panel up
meanwhile, and the menu opens once the scene is shown. The server spawns
every map at 1.0 s.
*/
qboolean VR_MainMenuSettling( void )
{
	return vr_mainmenu.value && VR_Active( ) && SV_Active( ) && sv.background && sv.time < 1.0 + VR_MAIN_SETTLE;
}

qboolean VR_MainMenuOverWorld( void )
{
	// the eyes draw the scene while it settles too: the loading panel
	// covers it, but the hold counts drawn frames and the menu's placement
	// needs a fresh head pose. And while the eyes fade in after the panel,
	// before the menu opens (VR_ShowingLoad), unless Half-Life's menu was chosen
	return ( vrm.open && vrm.main ) || VR_MainMenuSettling( )
		|| ( vr_mainmenu.value && cl.background && !vrm.gamemenu && VR_ShowingLoad( ));
}

qboolean VR_MenuOpen( void )
{
	return vrm.open;
}

qboolean VR_MainMenuOpen( void )
{
	return vrm.open && vrm.main;
}

/*
VR_MainMenuStart

Once a frame while the session runs (VR_PollEvents, the top of the
client frame): at Half-Life's main menu with nothing running, loads the
VR main menu's scene as the background map. Once per stay at the menu,
so a missing or broken map doesn't load over and over; a real game
arms it again for the next visit (quitting to the menu). Executed
directly rather than through the command buffer, so the load is set up
in this frame and the loading panel goes out with it.
*/
/*
vr_menu_scenes

The maps known as main menu scenes: where the player stands (the standing
player's origin, as vr_info prints it, and the yaw the menu faces) and the
targetnames that must not fire there. A map plays out as if Gordon had
just arrived, so things done for him (c1a0's security door opening for
the tram) go in block; NPC scripts that only share a multi_manager with
them keep running. To make another map a scene, add a row; any map
works without one too, just with no spot and nothing blocked.
*/
typedef struct
{
	const char *map;
	float       origin[3];
	float       yaw;
	const char *block; // targetnames, space separated (vr_mainmenu_block)
} vr_menu_scene_t;

static const vr_menu_scene_t vr_menu_scenes[] =
{
	// the Anomalous Materials lobby, facing the desk; the security door
	// behind stays shut (entrymm opens it for the tram)
	{ "c1a0", { 60.0f, 380.0f, -204.0f }, 180.0f,
		"doors doorbars doorwheels doorunlock1 doorunlock1b doorunlock2 doorunlock2b doorbuttonlight" },
};

static const vr_menu_scene_t *VR_FindScene( const char *map )
{
	size_t i;

	for( i = 0; i < ARRAYSIZE( vr_menu_scenes ); i++ )
	{
		if( !Q_stricmp( vr_menu_scenes[i].map, map ))
			return &vr_menu_scenes[i];
	}
	return NULL;
}

/*
VR_ParseScene

vr_mainmenu_scene: the map, then optionally where the player stands; with
the map alone, the spot comes from vr_menu_scenes. Returns false without
a map; *has_spot says whether there's a spot.
*/
static qboolean VR_ParseScene( char *map, size_t size, vec3_t origin, float *yaw, qboolean *has_spot )
{
	char name[MAX_QPATH];
	int n = sscanf( vr_mainmenu_scene.string, "%63s %f %f %f %f", name, &origin[0], &origin[1], &origin[2], yaw );
	const vr_menu_scene_t *scene;

	if( n < 1 )
		return false;
	Q_strncpy( map, name, size );

	*has_spot = n == 5;
	if( !*has_spot && ( scene = VR_FindScene( map )))
	{
		VectorCopy( scene->origin, origin );
		*yaw = scene->yaw;
		*has_spot = true;
	}
	return true;
}

/*
VR_MainMenuPlace

Moves the player on the background map to vr_mainmenu_scene's spot, once
the map's player has spawned (the loading panel still covers it). Done on
the server: the frozen player stays there, prediction starts from it, and
fixangle sends the facing, which VR_SetAngles turns into the body's yaw.
Only on the scene's own map, so a stale spot never lands in another map.
force: now, again (vr_mainmenu_place).
*/
static void VR_MainMenuPlace( qboolean force )
{
	char map[MAX_QPATH];
	vec3_t origin;
	float yaw = 0.0f;
	qboolean has_spot;
	edict_t *ent;

	if( !SV_Active( ) || !svs.clients || !( sv.background || ( force && Cvar_VariableInteger( "sv_cheats" ))))
	{
		vrm.placed = false;
		return;
	}

	if( vrm.placed && !force )
		return;

	if( svs.clients[0].state != cs_spawned || !( ent = svs.clients[0].edict ))
		return;

	vrm.placed = true;

	if( !VR_ParseScene( map, sizeof( map ), origin, &yaw, &has_spot ) || !has_spot )
		return;

	if( Q_stricmp( map, sv.name ))
	{
		if( force )
			Con_Printf( "VR: vr_mainmenu_scene's spot is for %s, this is %s\n", map, sv.name );
		return;
	}

	VectorCopy( origin, ent->v.origin );
	VectorClear( ent->v.velocity );
	VectorSet( ent->v.angles, 0.0f, yaw, 0.0f );
	VectorCopy( ent->v.angles, ent->v.v_angle );
	ent->v.fixangle = 1;
	SV_LinkEdict( ent, false );

	Con_Reportf( "VR: main menu scene: player placed at %.0f %.0f %.0f yaw %.0f\n", origin[0], origin[1], origin[2], yaw );
}

static void VR_MainMenuPlace_f( void )
{
	if( !SV_Active( ) || !( sv.background || Cvar_VariableInteger( "sv_cheats" )))
	{
		Con_Printf( "VR: vr_mainmenu_place only works on a background map (map_background) or with sv_cheats 1\n" );
		return;
	}
	VR_MainMenuPlace( true );
}

void VR_MainMenuStart( void )
{
	char map[MAX_QPATH];
	vec3_t origin;
	float yaw;
	qboolean has_spot;

	VR_MainMenuPlace( false );

	if( cls.state == ca_active && !cl.background )
	{
		vrm.bg_started = false;
		return;
	}

	if( !vr_mainmenu.value || vrm.bg_started || !VR_ParseScene( map, sizeof( map ), origin, &yaw, &has_spot ))
		return;

	if( cls.state != ca_disconnected || SV_Active( ) || cls.demoplayback || cls.key_dest != key_menu
		|| !UI_IsVisible( ) || UI_CreditsActive( )
		|| GameState->curstate != STATE_RUNFRAME || GameState->nextstate != STATE_RUNFRAME )
		return;

	vrm.bg_started = true;

	if( !FS_FileExists( va( "maps/%s.bsp", map ), false ))
	{
		Con_Printf( S_WARN "VR: main menu scene maps/%s.bsp not found, Half-Life's menu stays\n", map );
		return;
	}

	// what the game DLL mustn't fire on this map, before it spawns
	{
		const vr_menu_scene_t *scene = VR_FindScene( map );
		Cvar_DirectSet( &vr_mainmenu_block, scene ? scene->block : "" );
	}

	Con_Reportf( "VR: loading the main menu scene %s\n", map );
	Cmd_ExecuteString( va( "map_background %s", map ));
}

/*
VR_MenuSetPage

Shows a page, fading in. From a button (item of the current page, with a
picture): that button's label flies up to become the page's title.
Back (from < 0) sends the title back down to the button it came from.
*/
static void VR_MenuSetPage( int page, int from )
{
	double now = Platform_DoubleTime( );
	int i;

	if( from >= 0 )
	{
		const vr_menu_item_t *item = &vr_menu_pages[vrm.page].items[from];

		vrm.banner_button = item->button;
		vrm.banner_item = from;
		vrm.banner_dir = item->button >= 0 ? 1 : 0;
	}
	else if( vrm.banner_dir == 1 )
		vrm.banner_dir = -1;
	else vrm.banner_dir = 0;

	vrm.banner_time = now;
	vrm.page = page;
	vrm.page_time = now;
	vrm.hover = -1;
	vrm.pressed = -1;
	for( i = 0; i < VR_MENU_MAX_ITEMS; i++ )
		vrm.unfocus_time[i] = -1.0;
}

static void VR_MenuSetOpen( qboolean open, qboolean sound )
{
	if( open == vrm.open )
		return;

	vrm.open = open;
	vrm.banner_dir = 0;
	VR_MenuSetPage( vrm.main ? VR_PAGE_TITLE : VR_PAGE_MAIN, -1 );
	vrm.cursor_valid = false;
	vrm.beam_valid = false;

	if( open )
	{
		// the main menu faces the scene's chosen view, the pause menu the head
		if( vrm.main )
			VR_PoseForward( VR_MENU_DISTANCE, VR_MENU_DROP, &vrm.pose );
		else VR_PoseAhead( VR_MENU_DISTANCE, VR_MENU_DROP, &vrm.pose );
		// a trigger already held doesn't click
		vrm.trigger_down = true;
	}
	else
	{
		// the trigger that clicked Resume mustn't fire the gun
		vrm.hold_fire = true;
	}

	if( sound )
		VR_MenuSound( open ? VR_SND_OPEN : VR_SND_CLOSE );
	Con_Reportf( "VR: %s menu %s at %.2f s\n", vrm.main ? "main" : "pause", open ? "open" : "closed", host.realtime );
}

static void VR_MainMenuSetOpen( qboolean open, qboolean sound )
{
	if( open && !vrm.open )
		vrm.main = true;
	VR_MenuSetOpen( open, sound );
	vrm.hold_fire = false; // there's no gun on the background map
}

/*
VR_MenuButton

The controller's menu button: opens the menu in a game, closes it when
it's up. Anywhere else (Half-Life's own menu, the console, not in a game)
it toggles Half-Life's 2D menu as before.
*/
static qboolean VR_MenuToggle( void )
{
	if( vrm.open && vrm.main )
	{
		// over to Half-Life's 2D menu, which is still up behind ours
		vrm.gamemenu = true;
		VR_MainMenuSetOpen( false, true );
	}
	else if( vrm.open )
		VR_MenuSetOpen( false, true );
	else if( VR_MenuAvailable( ))
	{
		vrm.main = false;
		VR_MenuSetOpen( true, true );
	}
	else if( VR_MainMenuAvailable( ))
	{
		vrm.gamemenu = false;
		VR_MainMenuSetOpen( true, true );
	}
	else return false;
	return true;
}

void VR_MenuButton( void )
{
	if( !VR_MenuToggle( ))
		Cbuf_AddText( "togglemenu\n" );
}

static void VR_Menu_f( void )
{
	if( !VR_MenuToggle( ))
		Con_Printf( "VR: the VR menu only opens in a running singleplayer game or on the main menu's scene\n" );
}

static void VR_DebugMenuClick_f( void )
{
	vrm.debug_click = true;
}

const XrPosef *VR_MenuPose( void )
{
	return &vrm.pose;
}

float VR_MenuDim( void )
{
	return vrm.dim * VR_MENU_DIM;
}

qboolean VR_MenuHoldsFire( void )
{
	return vrm.hold_fire;
}

static void VR_Rotate( const XrQuaternionf *q, float x, float y, float z, XrVector3f *out )
{
	// v + 2w(q x v) + 2 q x (q x v)
	float cx = q->y * z - q->z * y;
	float cy = q->z * x - q->x * z;
	float cz = q->x * y - q->y * x;

	out->x = x + 2.0f * ( q->w * cx + q->y * cz - q->z * cy );
	out->y = y + 2.0f * ( q->w * cy + q->z * cx - q->x * cz );
	out->z = z + 2.0f * ( q->w * cz + q->x * cy - q->y * cx );
}

static float VR_Dot( const XrVector3f *a, const XrVector3f *b )
{
	return a->x * b->x + a->y * b->y + a->z * b->z;
}

/*
VR_MenuPointer

Where the right hand's aim ray meets the panel, in panel pixels. The quad
faces along its +Z, its image's top is +Y. Also sets the laser beam: from
the hand to where the ray meets the panel, or VR_BEAM_MISS metres along
the ray when it misses. With vr_debug_menupoint the beam goes to that
point instead.
*/
static qboolean VR_MenuPointer( float *px, float *py )
{
	XrPosef aim;
	XrVector3f dir, normal, right, up, to, hit;
	float denom, t, x, y, w = VR_MENU_METRES, h = VR_MENU_METRES * VR_MENU_HEIGHT / VR_MENU_WIDTH;
	qboolean has_aim = VR_HandAimPose( VR_HAND_RIGHT, &aim ), on;

	vrm.beam_valid = false;

	VR_Rotate( &vrm.pose.orientation, 0.0f, 0.0f, 1.0f, &normal );
	VR_Rotate( &vrm.pose.orientation, 1.0f, 0.0f, 0.0f, &right );
	VR_Rotate( &vrm.pose.orientation, 0.0f, 1.0f, 0.0f, &up );

	if( vr_debug_menupoint.string[0] )
	{
		if( sscanf( vr_debug_menupoint.string, "%f %f", px, py ) != 2 )
			return false;

		if( has_aim )
		{
			x = ( *px / VR_MENU_WIDTH - 0.5f ) * w;
			y = ( 0.5f - *py / VR_MENU_HEIGHT ) * h;
			vrm.beam_start = aim.position;
			vrm.beam_end.x = vrm.pose.position.x + right.x * x + up.x * y;
			vrm.beam_end.y = vrm.pose.position.y + right.y * x + up.y * y;
			vrm.beam_end.z = vrm.pose.position.z + right.z * x + up.z * y;
			vrm.beam_hit = true;
			vrm.beam_valid = true;
		}
		return true;
	}

	if( !has_aim )
		return false;

	VR_Rotate( &aim.orientation, 0.0f, 0.0f, -1.0f, &dir );

	// a beam that misses the panel ends a short way along the ray
	vrm.beam_start = aim.position;
	vrm.beam_end.x = aim.position.x + dir.x * VR_BEAM_MISS;
	vrm.beam_end.y = aim.position.y + dir.y * VR_BEAM_MISS;
	vrm.beam_end.z = aim.position.z + dir.z * VR_BEAM_MISS;
	vrm.beam_hit = false;
	vrm.beam_valid = true;

	denom = VR_Dot( &dir, &normal );
	if( denom > -0.0001f )
		return false; // pointing away from the panel or along it

	to.x = vrm.pose.position.x - aim.position.x;
	to.y = vrm.pose.position.y - aim.position.y;
	to.z = vrm.pose.position.z - aim.position.z;
	t = VR_Dot( &to, &normal ) / denom;
	if( t < 0.0f )
		return false; // behind the hand

	hit.x = aim.position.x + dir.x * t - vrm.pose.position.x;
	hit.y = aim.position.y + dir.y * t - vrm.pose.position.y;
	hit.z = aim.position.z + dir.z * t - vrm.pose.position.z;
	x = VR_Dot( &hit, &right );
	y = VR_Dot( &hit, &up );

	*px = ( x / w + 0.5f ) * VR_MENU_WIDTH;
	*py = ( 0.5f - y / h ) * VR_MENU_HEIGHT;

	on = *px >= 0.0f && *px < VR_MENU_WIDTH && *py >= 0.0f && *py < VR_MENU_HEIGHT;
	if( on )
	{
		vrm.beam_end.x = hit.x + vrm.pose.position.x;
		vrm.beam_end.y = hit.y + vrm.pose.position.y;
		vrm.beam_end.z = hit.z + vrm.pose.position.z;
		vrm.beam_hit = true;
	}
	return true;
}

qboolean VR_MenuBeam( XrVector3f *start, XrVector3f *end, qboolean *hit )
{
	if( !vrm.open || !vrm.beam_valid )
		return false;

	*start = vrm.beam_start;
	*end = vrm.beam_end;
	*hit = vrm.beam_hit;
	return true;
}

static int VR_MenuItemY( int i )
{
	return VR_MENU_ITEMS_Y + i * ( VR_MENU_BOX_H + VR_MENU_BOX_GAP );
}

static int VR_MenuHitItem( float x, float y )
{
	const vr_menu_page_t *page = &vr_menu_pages[vrm.page];
	int i;

	if( x < VR_MENU_BOX_X || x >= VR_MENU_BOX_X + VR_MENU_BOX_W )
		return -1;

	for( i = 0; i < page->count; i++ )
	{
		int top = VR_MenuItemY( i );

		if( y >= top && y < top + VR_MENU_BOX_H )
			return i;
	}

	return -1;
}

// closes the menu and runs a command that starts a game (or loads one)
static void VR_MenuLaunch( const char *cmd )
{
	if( vrm.main )
	{
		// the load only starts when the command buffer runs, next frame:
		// keep the main menu from opening again until then, and come back
		// if nothing was loaded (no quick save)
		vrm.launch_until = Platform_DoubleTime( ) + VR_MAIN_LAUNCH_HOLD;
		VR_MainMenuSetOpen( false, false );
	}
	else VR_MenuSetOpen( false, false );
	Cbuf_AddText( cmd );
}

static void VR_MenuActivate( int index, vr_menu_action_t action )
{
	switch( action )
	{
	case VR_MA_RESUME:
		VR_MenuSetOpen( false, false );
		break;
	case VR_MA_QUICKSAVE:
		// the game saves and carries on, like the quick save key
		VR_MenuSetOpen( false, false );
		Cbuf_AddText( "save quick\n" );
		break;
	case VR_MA_QUICKLOAD:
		VR_MenuLaunch( "load quick\n" );
		break;
	case VR_MA_GAMEMENU:
		if( vrm.main )
		{
			// Half-Life's 2D menu is up behind ours already
			vrm.gamemenu = true;
			VR_MainMenuSetOpen( false, false );
		}
		else
		{
			VR_MenuSetOpen( false, false );
			Cbuf_AddText( "togglemenu\n" );
		}
		break;
	case VR_MA_QUIT:
		VR_MenuSetPage( vrm.main ? VR_PAGE_MAINQUIT : VR_PAGE_QUIT, index );
		break;
	case VR_MA_NEWGAME:
		VR_MenuSetPage( VR_PAGE_SKILL, index );
		break;
	case VR_MA_HAZARD:
		VR_MenuLaunch( "hazardcourse\n" );
		break;
	case VR_MA_SKILL_EASY:
		VR_MenuLaunch( "skill 1\nnewgame\n" );
		break;
	case VR_MA_SKILL_MEDIUM:
		VR_MenuLaunch( "skill 2\nnewgame\n" );
		break;
	case VR_MA_SKILL_HARD:
		VR_MenuLaunch( "skill 3\nnewgame\n" );
		break;
	case VR_MA_BACK:
		VR_MenuSound( VR_SND_CLOSE );
		VR_MenuSetPage( VR_PAGE_TITLE, -1 );
		break;
	case VR_MA_QUIT_YES:
		VR_MenuSetOpen( false, false );
		Cbuf_AddText( "quit\n" );
		break;
	case VR_MA_QUIT_NO:
		VR_MenuSound( VR_SND_CLOSE );
		VR_MenuSetPage( VR_PAGE_MAIN, -1 );
		break;
	}
}

/*
VR_MenuUpdate

Once a frame, after the controllers were read (VR_PreCreateMove): the
dimming, the pointer, hovering and clicking. Closes the menu by itself
when the game it belongs to goes away (a load, Half-Life's menu, the
console).
*/
void VR_MenuUpdate( void )
{
	double now = Platform_DoubleTime( );
	float dt = (float)bound( 0.0, now - vrm.dim_time, 0.1 );
	float trigger = 0.0f, squeeze = 0.0f;
	qboolean press = false, release = false, click = false;

	vrm.dim_time = now;

	VR_HandFingers( VR_HAND_RIGHT, &trigger, &squeeze );
	if( trigger < VR_MENU_RELEASE )
	{
		release = vrm.trigger_down;
		vrm.trigger_down = false;
		vrm.hold_fire = false;
	}
	else if( trigger > VR_MENU_PRESS && !vrm.trigger_down )
	{
		vrm.trigger_down = true;
		press = true;
	}

	if( vrm.open && !( vrm.main ? VR_MainMenuAvailable( ) : VR_MenuAvailable( )))
	{
		if( vrm.main )
			VR_MainMenuSetOpen( false, false );
		else VR_MenuSetOpen( false, false );
	}

	// off the background map the next visit starts with our menu again
	if( !cl.background )
		vrm.gamemenu = false;

	// the main menu opens by itself over its scene
	if( !vrm.open && !vrm.gamemenu && now >= vrm.launch_until && VR_MainMenuAvailable( ))
		VR_MainMenuSetOpen( true, true );

	// fade the world down and back up; the main menu's scene stays lit
	if( vrm.open && !vrm.main )
		vrm.dim = Q_min( 1.0f, vrm.dim + dt / VR_MENU_DIM_TIME );
	else vrm.dim = Q_max( 0.0f, vrm.dim - dt / VR_MENU_DIM_TIME );

	if( !vrm.open )
	{
		vrm.debug_click = false;
		vrm.pressed = -1;
		return;
	}

	vrm.cursor_valid = VR_MenuPointer( &vrm.cursor_x, &vrm.cursor_y )
		&& vrm.cursor_x >= 0.0f && vrm.cursor_x < VR_MENU_WIDTH && vrm.cursor_y >= 0.0f && vrm.cursor_y < VR_MENU_HEIGHT;

	{
		int hover = vrm.cursor_valid ? VR_MenuHitItem( vrm.cursor_x, vrm.cursor_y ) : -1;

		if( hover != vrm.hover )
		{
			if( vrm.hover >= 0 && vrm.hover < VR_MENU_MAX_ITEMS )
				vrm.unfocus_time[vrm.hover] = now;
			vrm.hover = hover;
			vrm.hover_time = now;
			if( hover >= 0 )
			{
				VR_MenuSound( VR_SND_MOVE );
				VR_Haptic( VR_HAND_RIGHT, 0.015f, 0.25f );
				Con_Reportf( "VR: menu pointing at %s\n", vr_menu_pages[vrm.page].items[hover].label );
			}
		}
	}

	// like Half-Life's menu, a button goes down with the trigger (its
	// pressed picture) and clicks when the trigger comes up on it
	if( press && vrm.hover >= 0 )
	{
		vrm.pressed = vrm.hover;
		VR_Haptic( VR_HAND_RIGHT, 0.02f, 0.4f );
	}
	if( release )
	{
		click = vrm.pressed >= 0 && vrm.pressed == vrm.hover;
		vrm.pressed = -1;
	}

	if( vrm.debug_click )
	{
		click = vrm.hover >= 0;
		vrm.debug_click = false;
	}

	if( click && vrm.hover >= 0 )
	{
		int index = vrm.hover;
		const vr_menu_item_t *item = &vr_menu_pages[vrm.page].items[index];

		VR_MenuSound( VR_SND_SELECT );
		VR_Haptic( VR_HAND_RIGHT, 0.04f, 0.6f );
		Con_Reportf( "VR: menu: %s\n", item->label );
		VR_MenuActivate( index, item->action );
	}
}

/*
Drawing. Everything is placed in panel pixels and turned into the
renderer's 2D window units on the way out.
*/
static void VR_MenuFill( float x, float y, float w, float h, int a )
{
	ref.dllFuncs.FillRGBA( kRenderTransAdd, vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy, w * vrm.sx, h * vrm.sy, VR_MENU_R, VR_MENU_G, VR_MENU_B, (int)( a * vrm.fade ));
}

/*
VR_MenuPicPart

Columns u0..u1 (0..1 of its width) of a picture, stretched onto x y w h.
*/
static void VR_MenuPicPart( const vr_menu_pic_t *pic, float u0, float u1, float x, float y, float w, float h, int brightness )
{
	int tex, fw = 0, fh = 0;
	float left, right;

	if( !pic->sprite || brightness <= 0 || !( tex = R_GetSpriteTexture( pic->sprite, 0 )))
		return;

	brightness = bound( 0, (int)( brightness * vrm.fade ), 255 );

	R_GetSpriteParms( &fw, &fh, NULL, 0, pic->sprite );
	if( fw <= 0 || fh <= 0 )
		return;

	left = pic->x + pic->w * u0;
	right = pic->x + pic->w * u1;
	ref.dllFuncs.GL_SetRenderMode( kRenderTransAdd );
	ref.dllFuncs.Color4ub( VR_MENU_R * brightness / 255, VR_MENU_G * brightness / 255, VR_MENU_B * brightness / 255, 255 );
	ref.dllFuncs.R_DrawStretchPic( vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy, w * vrm.sx, h * vrm.sy,
		left / fw, (float)pic->y / fh, right / fw, (float)( pic->y + pic->h ) / fh, tex );
}

// a whole HUD picture, tinted with the HUD colour like the game's SPR_Set
static void VR_MenuPic( const vr_menu_pic_t *pic, float x, float y, float w, float h, int brightness )
{
	int tex, fw = 0, fh = 0;

	if( !pic->sprite || !( tex = R_GetSpriteTexture( pic->sprite, 0 )))
		return;

	brightness = (int)( brightness * vrm.fade );

	R_GetSpriteParms( &fw, &fh, NULL, 0, pic->sprite );
	if( fw <= 0 || fh <= 0 )
		return;

	ref.dllFuncs.GL_SetRenderMode( kRenderTransAdd );
	ref.dllFuncs.Color4ub( VR_MENU_R * brightness / 255, VR_MENU_G * brightness / 255, VR_MENU_B * brightness / 255, 255 );
	ref.dllFuncs.R_DrawStretchPic( vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy, w * vrm.sx, h * vrm.sy,
		(float)pic->x / fw, (float)pic->y / fh, (float)( pic->x + pic->w ) / fw, (float)( pic->y + pic->h ) / fh, tex );
}

// the HUD font's glyphs at their own size times scale, whole pixels
static int VR_MenuCharWidth( const cl_font_t *font, int c )
{
	c &= 255;
	if( c < ' ' || ( c == ' ' && !font->charWidths[' '] ))
		return 0;
	return font->fontRc[c].right - font->fontRc[c].left;
}

static int VR_MenuTextWidth( const char *s, int len, int scale )
{
	const cl_font_t *font = &cls.creditsFont;
	int i, w = 0;

	if( !font->valid )
		return 0;

	for( i = 0; s[i] && ( len < 0 || i < len ); i++ )
		w += VR_MenuCharWidth( font, (byte)s[i] ) * scale;
	return w;
}

static int VR_MenuLineHeight( int scale )
{
	const cl_font_t *font = &cls.creditsFont;

	if( !font->valid )
		return 0;
	return ( font->fontRc['A'].bottom - font->fontRc['A'].top ) * scale;
}

static void VR_MenuText( const char *s, int len, float x, float y, int scale, int brightness )
{
	const cl_font_t *font = &cls.creditsFont;
	int i, texw = 0, texh = 0;

	if( !font->valid )
		return;

	R_GetTextureParms( &texw, &texh, font->hFontTexture );
	if( texw <= 0 || texh <= 0 )
		return;

	brightness = (int)( brightness * vrm.fade );
	ref.dllFuncs.GL_SetRenderMode( kRenderTransAdd );
	ref.dllFuncs.Color4ub( VR_MENU_R * brightness / 255, VR_MENU_G * brightness / 255, VR_MENU_B * brightness / 255, 255 );

	for( i = 0; s[i] && ( len < 0 || i < len ); i++ )
	{
		int c = (byte)s[i];
		const wrect_t *rc = &font->fontRc[c];
		int w = VR_MenuCharWidth( font, c );

		if( c > ' ' && w > 0 )
		{
			ref.dllFuncs.R_DrawStretchPic( vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy,
				w * scale * vrm.sx, ( rc->bottom - rc->top ) * scale * vrm.sy,
				(float)rc->left / texw, (float)rc->top / texh, (float)rc->right / texw, (float)rc->bottom / texh,
				font->hFontTexture );
		}
		x += w * scale;
	}
}

// word-wrapped into maxw pixels; only the first shown letters, the
// newest few brighter, like Half-Life's scanning-out messages
// (shown < 0: all of it)
#define VR_MENU_SCAN_TAIL 3

static void VR_MenuWrapped( const char *s, float x, float y, int maxw, int scale, int brightness, int shown )
{
	int line = VR_MenuLineHeight( scale ) + 4 * scale;

	while( *s && shown != 0 )
	{
		int len = 0, fit = 0;

		// take whole words while they fit
		while( s[len] )
		{
			int end = len;

			while( s[end] && s[end] != ' ' )
				end++;
			if( fit && VR_MenuTextWidth( s, end, scale ) > maxw )
				break;
			fit = end;
			len = s[end] ? end + 1 : end;
		}
		if( !fit )
			fit = len;

		if( shown >= 0 && shown < fit )
		{
			// the line being scanned out: the letters so far, and the
			// newest ones once more on top (additive: brighter)
			int tail = Q_max( 0, shown - VR_MENU_SCAN_TAIL );

			VR_MenuText( s, shown, x, y, scale, brightness );
			VR_MenuText( s + tail, shown - tail, x + VR_MenuTextWidth( s, tail, scale ), y, scale, 255 - brightness / 2 );
			return;
		}

		VR_MenuText( s, fit, x, y, scale, brightness );
		if( shown > 0 )
			shown = Q_max( 0, shown - len );
		y += line;
		s += len;
	}
}

/*
VR_MenuGlowText

Text with a soft halo around it, the HUD font's stand-in for the blurred
glow of Half-Life's menu text: the glyphs again, dim, around the text.
glow 0 draws the plain text.
*/
static void VR_MenuGlowText( const char *s, float x, float y, int scale, int brightness, int glow )
{
	static const int offsets[8][2] = { { -2, 0 }, { 2, 0 }, { 0, -2 }, { 0, 2 }, { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 } };
	int i;

	if( glow > 0 )
	{
		for( i = 0; i < 8; i++ )
			VR_MenuText( s, -1, x + offsets[i][0] * scale, y + offsets[i][1] * scale, scale, glow );
	}
	VR_MenuText( s, -1, x, y, scale, brightness );
}

// one of a menu button's pictures (VR_BTN_NORMAL/GLOW/PRESSED), scale
// times its 156 x 26 pixels, additive and untinted (they're orange already)
static void VR_MenuButtonPic( int button, int state, float x, float y, float scale, int brightness )
{
	float top;

	if( !vrm.buttons_tex || button < 0 || button >= vrm.buttons_count || brightness <= 0 )
		return;

	brightness = bound( 0, (int)( brightness * vrm.fade ), 255 );
	top = (float)(( button * 3 + state ) * VR_BTN_H );

	// half a texel in at the top and bottom, so the rows above and below
	// don't bleed in through the filtering
	ref.dllFuncs.GL_SetRenderMode( kRenderTransAdd );
	ref.dllFuncs.Color4ub( brightness, brightness, brightness, 255 );
	ref.dllFuncs.R_DrawStretchPic( vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy, VR_BTN_W * scale * vrm.sx, VR_BTN_H * scale * vrm.sy,
		0.0f, ( top + 0.5f ) / vrm.buttons_h, (float)VR_BTN_W / vrm.buttons_w, ( top + VR_BTN_H - 0.5f ) / vrm.buttons_h,
		vrm.buttons_tex );
}

// how much of the glow a button left behind still shows, 0..255
static int VR_MenuDecay( int i, double now )
{
	double t;

	if( i < 0 || i >= VR_MENU_MAX_ITEMS || vrm.unfocus_time[i] < 0.0 )
		return 0;
	t = now - vrm.unfocus_time[i];
	if( t >= VR_MENU_DECAY )
		return 0;
	return (int)( 255.0 * ( 1.0 - t / VR_MENU_DECAY ));
}

/*
VR_MenuLabel

A button's label with Half-Life's menu effects (mainui's
CMenuPicButton::Draw): the pointed one is its glow picture under the
normal one, the pressed one its pressed picture, and one the pointer
just left keeps a glow that fades out. Labels without a picture are
the HUD font, with a halo for the glow.
*/
static void VR_MenuLabel( const vr_menu_item_t *item, int i, float x, float y, double now )
{
	qboolean hover = i == vrm.hover;
	int decay = ( hover ? 255 : VR_MenuDecay( i, now )) * VR_MENU_GLOW / 255;

	if( vrm.buttons_tex && item->button >= 0 && item->button < vrm.buttons_count )
	{
		float by = y - VR_BTN_H * VR_MENU_LABEL_SCALE / 2;

		if( hover && vrm.pressed == i )
			VR_MenuButtonPic( item->button, VR_BTN_PRESSED, x, by, VR_MENU_LABEL_SCALE, 255 );
		else
		{
			VR_MenuButtonPic( item->button, VR_BTN_GLOW, x, by, VR_MENU_LABEL_SCALE, decay );
			VR_MenuButtonPic( item->button, VR_BTN_NORMAL, x, by, VR_MENU_LABEL_SCALE, 255 );
		}
	}
	else
	{
		int line = VR_MenuLineHeight( 2 );
		int pressed = hover && vrm.pressed == i;

		VR_MenuGlowText( item->label, x, y - line / 2, 2, pressed ? 160 : hover ? 255 : 192, decay * ( pressed ? 32 : 64 ) / VR_MENU_GLOW );
	}
}

/*
VR_MenuTitle

The page's title. A page opened from a button has that button's label
as its title, which flies up from the button over VR_MENU_FADE_TIME
(back down when going back, over the page before), like the banner of
Half-Life's menu; other pages have their name in the HUD font.
*/
static void VR_MenuBannerAt( float frac, float item_y )
{
	float x0 = VR_MENU_BOX_X + VR_MENU_TEXT_PAD, y0 = item_y - VR_BTN_H * VR_MENU_LABEL_SCALE / 2;
	float x1 = VR_MENU_TITLE_X, y1 = VR_MENU_TITLE_Y - 10;
	float x = x0 + ( x1 - x0 ) * frac;
	float y = y0 + ( y1 - y0 ) * frac;
	float scale = VR_MENU_LABEL_SCALE + ( VR_MENU_BANNER_SCALE - VR_MENU_LABEL_SCALE ) * frac;
	float fade = vrm.fade;

	// the flying title isn't part of the page fading in under it
	vrm.fade = 1.0f;
	VR_MenuButtonPic( vrm.banner_button, VR_BTN_GLOW, x, y, scale, 255 );
	VR_MenuButtonPic( vrm.banner_button, VR_BTN_NORMAL, x, y, scale, 255 );
	vrm.fade = fade;
}

static void VR_MenuTitle( const vr_menu_page_t *page, double now )
{
	float frac = bound( 0.0f, (float)(( now - vrm.banner_time ) / VR_MENU_FADE_TIME ), 1.0f );
	float item_y = VR_MenuItemY( vrm.banner_item ) + VR_MENU_BOX_H * 0.5f;
	qboolean banner = vrm.buttons_tex && vrm.banner_button >= 0 && vrm.banner_button < vrm.buttons_count;

	if( banner && vrm.banner_dir == 1 )
	{
		VR_MenuBannerAt( frac, item_y );
		return;
	}

	VR_MenuGlowText( page->title, VR_MENU_TITLE_X, VR_MENU_TITLE_Y, 3, 255, 48 );

	// going back: the title on its way down to its button
	if( banner && vrm.banner_dir == -1 && frac < 1.0f )
		VR_MenuBannerAt( 1.0f - frac, item_y );
}

/*
VR_MenuDraw

Draws the menu into a vw x vh viewport (the panel's swapchain, or the
desktop window) in the renderer's 2D mode. The caller cleared it to the
backdrop.
*/
void VR_MenuDraw( int vw, int vh )
{
	const vr_menu_page_t *page = &vr_menu_pages[vrm.page];
	int i, line = VR_MenuLineHeight( 2 );
	double now = Platform_DoubleTime( );
	float hover_in = bound( 0.0f, (float)(( now - vrm.hover_time ) / VR_MENU_HOVER_IN ), 1.0f );

	if( vw <= 0 || vh <= 0 )
		return;

	// a new page fades in, like the windows of Half-Life's menu
	vrm.fade = bound( 0.0f, (float)(( now - vrm.page_time ) / VR_MENU_FADE_TIME ), 1.0f );

	// panel pixels onto the viewport, aspect kept, centered (the panel's
	// swapchain fits exactly, the desktop window gets bars)
	{
		float fit = Q_min( (float)vw / VR_MENU_WIDTH, (float)vh / VR_MENU_HEIGHT );

		vrm.sx = fit * refState.width / vw;
		vrm.sy = fit * refState.height / vh;
		vrm.ox = ( vw - VR_MENU_WIDTH * fit ) * 0.5f * refState.width / vw;
		vrm.oy = ( vh - VR_MENU_HEIGHT * fit ) * 0.5f * refState.height / vh;
	}

	VR_MenuTitle( page, now );

	for( i = 0; i < page->count; i++ )
	{
		const vr_menu_item_t *item = &page->items[i];
		qboolean hover = i == vrm.hover;
		int y = VR_MenuItemY( i );
		// how lit the box is: snapping in when pointed at, the glow's
		// fade-out after the pointer left
		float lit = hover ? hover_in : VR_MenuDecay( i, now ) / 255.0f;

		// the box: a weapon bucket's translucent fill (dimmer than the
		// label's glow, which would wash out over it)
		VR_MenuFill( VR_MENU_BOX_X, y, VR_MENU_BOX_W, VR_MENU_BOX_H, 40 + (int)( 16 * lit ));

		// the weapon icon at its right end, the lit one fading in over the
		// plain one and sliding a little towards the label
		if( item->icon >= 0 && item->icon < VR_ICON_COUNT )
		{
			float ix = VR_MENU_BOX_X + VR_MENU_BOX_W - VR_MENU_ICON_PAD - VR_MENU_ICON_W - 6.0f * lit;
			float iy = y + ( VR_MENU_BOX_H - VR_MENU_ICON_H ) * 0.5f;

			VR_MenuPic( &vrm.icons[item->icon][0], ix, iy, VR_MENU_ICON_W, VR_MENU_ICON_H, (int)( 150 * ( 1.0f - lit )));
			VR_MenuPic( &vrm.icons[item->icon][1], ix, iy, VR_MENU_ICON_W, VR_MENU_ICON_H, (int)( 255 * lit ));
		}

		// the selected weapon's frame: its left and right halves (the
		// corner brackets) at the box's ends, starting out a little bigger
		if( hover )
		{
			float grow = VR_MENU_FRAME_GROW * ( 1.0f - hover_in ) * ( 1.0f - hover_in );
			float half = VR_MENU_BOX_H * 340.0f / 90.0f * 0.5f; // the frame's own aspect
			float fy = y - grow, fh = VR_MENU_BOX_H + 2.0f * grow;
			int b = (int)( 255 * hover_in );

			VR_MenuPicPart( &vrm.selection, 0.0f, 0.5f, VR_MENU_BOX_X - grow, fy, half, fh, b );
			VR_MenuPicPart( &vrm.selection, 0.5f, 1.0f, VR_MENU_BOX_X + VR_MENU_BOX_W + grow - half, fy, half, fh, b );

			// the HUD's divider between the box and its description
			VR_MenuPic( &vrm.divider, VR_MENU_DIVIDER_X, y + ( VR_MENU_BOX_H - 80 ) * 0.5f, 4, 80, b );
		}

		VR_MenuLabel( item, i, VR_MENU_BOX_X + VR_MENU_TEXT_PAD, y + VR_MENU_BOX_H * 0.5f, now );
	}

	if( vrm.hover >= 0 )
		VR_MenuWrapped( page->items[vrm.hover].help, VR_MENU_HELP_X, VR_MenuItemY( vrm.hover ) + ( VR_MENU_BOX_H - line ) / 2,
			VR_MENU_HELP_W, 2, 192, (int)(( now - vrm.hover_time ) * VR_MENU_SCAN_RATE ) + 1 );

	// the pointer: a small cross like the HUD's crosshair, never faded
	vrm.fade = 1.0f;
	if( vrm.cursor_valid )
	{
		VR_MenuFill( vrm.cursor_x - 9, vrm.cursor_y - 2, 18, 4, 255 );
		VR_MenuFill( vrm.cursor_x - 2, vrm.cursor_y - 9, 4, 18, 255 );
	}
}

void VR_MenuInfo( void )
{
	Con_Printf( "VR: main menu %s, scene %s%s%s\n",
		VR_MainMenuOpen( ) ? "open" : VR_MainMenuAvailable( ) ? "closed" : "not available here",
		vr_mainmenu_scene.string, cl.background ? " (background map running)" : "",
		vrm.gamemenu ? ", showing Half-Life's menu" : "" );
	Con_Printf( "VR: menu scene blocks: %s\n", vr_mainmenu_block.string[0] ? vr_mainmenu_block.string : "nothing" );
	Con_Printf( "VR: %s menu %s%s, page %s, pointing at %s, cursor %s %.0f %.0f, dim %.2f%s\n",
		vrm.main ? "main" : "pause", vrm.open ? "open" : "closed", ( vrm.main || VR_MenuAvailable( )) ? "" : " (not available here)",
		vr_menu_pages[vrm.page].title,
		vrm.hover >= 0 ? vr_menu_pages[vrm.page].items[vrm.hover].label : "nothing",
		vrm.cursor_valid ? "on the panel at" : "off the panel, last", vrm.cursor_x, vrm.cursor_y, VR_MenuDim( ),
		vrm.hold_fire ? ", holding fire until the trigger is let go" : "" );
	if( vrm.open )
		Con_Printf( "VR: menu panel at %.2f %.2f %.2f (play space, m), facing yaw %.0f (0 = the play space's forward)\n",
			vrm.pose.position.x, vrm.pose.position.y, vrm.pose.position.z,
			RAD2DEG( 2.0f * atan2f( vrm.pose.orientation.y, vrm.pose.orientation.w )));
	if( vrm.open && vrm.beam_valid )
		Con_Printf( "VR: laser beam from %.2f %.2f %.2f to %.2f %.2f %.2f (play space, m), %.2f m long, %s\n",
			vrm.beam_start.x, vrm.beam_start.y, vrm.beam_start.z, vrm.beam_end.x, vrm.beam_end.y, vrm.beam_end.z,
			sqrtf(( vrm.beam_end.x - vrm.beam_start.x ) * ( vrm.beam_end.x - vrm.beam_start.x )
				+ ( vrm.beam_end.y - vrm.beam_start.y ) * ( vrm.beam_end.y - vrm.beam_start.y )
				+ ( vrm.beam_end.z - vrm.beam_start.z ) * ( vrm.beam_end.z - vrm.beam_start.z )),
			vrm.beam_hit ? "ends on the panel" : "misses the panel" );
	else Con_Printf( "VR: no laser beam\n" );
	Con_Printf( "VR: menu art: selection frame %s, divider %s, icons %s, buttons %s (%d)\n",
		vrm.selection.sprite ? vrm.selection.sprite->name : "missing",
		vrm.divider.sprite ? vrm.divider.sprite->name : "missing",
		vrm.icons[0][1].sprite ? vrm.icons[0][1].sprite->name : "missing",
		vrm.buttons_tex ? VR_MENU_BUTTONS_PIC : "missing, labels in the HUD font", vrm.buttons_count );
	if( vrm.open )
		Con_Printf( "VR: menu effects: page fade %.2f, pressed %s, title %s\n",
			bound( 0.0f, (float)(( Platform_DoubleTime( ) - vrm.page_time ) / VR_MENU_FADE_TIME ), 1.0f ),
			vrm.pressed >= 0 ? vr_menu_pages[vrm.page].items[vrm.pressed].label : "nothing",
			vrm.banner_dir == 1 ? "the clicked button's label" : vrm.banner_dir == -1 ? "the page's name (banner went back)" : "the page's name" );
}

void VR_MenuInit( void )
{
	Cvar_RegisterVariable( &vr_menu );
	Cvar_RegisterVariable( &vr_mainmenu );
	Cvar_RegisterVariable( &vr_mainmenu_scene );
	Cvar_RegisterVariable( &vr_mainmenu_block );
	Cvar_RegisterVariable( &vr_debug_menupoint );
	Cmd_AddCommand( "vr_pausemenu", VR_Menu_f, "open or close the VR pause menu (or the main menu on its scene)" );
	Cmd_AddCommand( "vr_mainmenu_place", VR_MainMenuPlace_f, "move the player to vr_mainmenu_scene's spot now, on a background map (to try spots, also without VR)" );
	Cmd_AddCommand( "vr_debug_menuclick", VR_DebugMenuClick_f, "developer: click the VR menu once, as if the right trigger was pulled" );
}

#endif // XASH_OPENXR
