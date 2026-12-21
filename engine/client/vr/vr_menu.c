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
weapon buckets, lined with the scanlines from behind the HUD's weapon
icons (brighter when pointed at), on a panel lined the same way in a
deeper, dimmer yellow (like Half-Life: Alyx's), the pointed one gets the HUD's selection
frame (snapping in) and the HUD's divider beside it, and its description scans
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

Half-Life's Configuration item opens options pages on the panel too,
laid out like the original game's (Controls, Audio, Video, Game options),
holding the VR settings next to the original ones: rows with a name and a
value between the original menu's arrows, stepping existing archived
cvars (vr_menu_options). Pages nest (a stack), and the menu button steps
back up it; it never brings up Half-Life's 2D menu, which looks wrong in
the headset.

The same panel is the main menu. In VR, when Half-Life's menu is up with
nothing running, VR_MainMenuStart loads vr_mainmenu_scene's map as the
engine's background map (map_background: the player is frozen, nothing attacks,
Half-Life's menu stays active over it). While that runs, the eyes draw
the world (cl_view.c asks VR_MainMenuOpen) and the panel opens on its own
with the main menu's pages instead of the pause menu's. The scene can name where the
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
#include <time.h> // the save list's dates

// Half-Life's HUD colors (hud.h in the client: RGB_YELLOWISH, RGB_REDISH)
#define VR_MENU_R 255
#define VR_MENU_G 160
#define VR_MENU_B 0

// the panel's background (VR_MenuBackground): a deeper, dimmer yellow than
// the buttons, so they stand out on it
#define VR_MENU_BG_R 190
#define VR_MENU_BG_G 88
#define VR_MENU_BG_B 6
#define VR_MENU_BG_FILL  20  // the fill's strength (the buttons' is 28)
#define VR_MENU_BG_LINES 200 // the scanlines' brightness (the buttons' is 255)
#define VR_MENU_BG_EDGE  160 // the outline's strength

// layout, in panel pixels (VR_MENU_WIDTH x VR_MENU_HEIGHT)
#define VR_MENU_TITLE_X  64
#define VR_MENU_TITLE_Y  40
#define VR_MENU_BOX_X    64  // the button boxes, the HUD's selection frame's height
#define VR_MENU_BOX_W    500
#define VR_MENU_BOX_H    90
#define VR_MENU_BOX_GAP  12
#define VR_MENU_ITEMS_Y  136
#define VR_MENU_TEXT_PAD 28  // label from the box's left edge
#define VR_MENU_DIVIDER_X ( VR_MENU_BOX_X + VR_MENU_BOX_W + 20 ) // the HUD's divider beside the pointed box
#define VR_MENU_HELP_X   ( VR_MENU_BOX_X + VR_MENU_BOX_W + 44 ) // the pointed item's description
#define VR_MENU_HELP_W   ( VR_MENU_WIDTH - VR_MENU_HELP_X - 40 )
#define VR_MENU_ROW_H    50  // option rows (pages with settings): ten fit
#define VR_MENU_ROW_GAP  6
#define VR_MENU_ARROW    32  // the original menu's 16 x 16 arrows, doubled
#define VR_MENU_VALUE_W  230 // an option's value with its arrows, at the row's right end
#define VR_MENU_ARROW_HIT 64 // pixels of the value area at each end that click its arrow
#define VR_MENU_STACK    4   // how deep pages nest
#define VR_MENU_MAX_ITEMS 10 // items on a page
#define VR_MENU_SAVE_ROWS 8  // saves listed on the save and load pages (with New saved game or Cancel, nine rows fit)
#define VR_MENU_SHOT_W   480 // the pointed save's picture (the engine's 356 x 200 save shot), right of the list
#define VR_MENU_SHOT_H   270
#define VR_MENU_DATE_W   120 // a save row's date at its right end ("05 Dec", or the time for today's saves)

#define VR_MENU_DIM       0.6f  // how dark the world gets behind the menu
#define VR_MENU_DIM_TIME  0.15f // seconds the dimming takes
#define VR_MENU_PRESS     0.75f // trigger pulled this far clicks
#define VR_MENU_RELEASE   0.35f // ... and must go back under this before the next click
#define VR_BEAM_MISS      0.6f  // metres the laser beam reaches when it misses the panel
#define VR_BEAM_FADE_TAN  0.4f  // a beam is invisible when its ray misses the panel's edge by this much per metre along it (about 22 degrees)...
#define VR_BEAM_FADE_IN   0.12f // ...and fades in over this many seconds as it comes toward the panel
#define VR_BEAM_FADE_OUT  0.25f // ...and out over this many as it leaves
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
	VR_MA_PAGE, // to the item's page (a level deeper)
	VR_MA_OPTION, // steps the item's setting
	VR_MA_CALIBRATE, // the head's height now becomes the game's eye height (vr_calibrate)
	VR_MA_QUIT,
	VR_MA_QUIT_YES,
	VR_MA_HAZARD,
	VR_MA_SKILL_EASY,
	VR_MA_SKILL_MEDIUM,
	VR_MA_SKILL_HARD,
	VR_MA_BACK, // a level up (Cancel, Done)
	VR_MA_LOAD, // loads the item's save (vr_saves)
	VR_MA_SAVE, // saves into the item's slot, asking first if it's taken
	VR_MA_SAVE_YES, // overwrites the slot picked on the save page
	VR_MA_NONE, // not clickable (No saved games)
} vr_menu_action_t;

// Half-Life's menu buttons, rows of gfx/shell/btns_main.bmp (mainui's
// EDefaultBtns, Btns.h)
#define VR_BTN_NONE     -1 // no picture: the label in the HUD font
#define VR_BTN_NEWGAME   0
#define VR_BTN_RESUME    1
#define VR_BTN_HAZARD    2
#define VR_BTN_CONFIG    3
#define VR_BTN_LOADGAME  4
#define VR_BTN_QUIT      7
#define VR_BTN_EASY      9
#define VR_BTN_MEDIUM   10
#define VR_BTN_DIFFICULT 11
#define VR_BTN_SAVEGAME 12
#define VR_BTN_CANCEL   14
#define VR_BTN_GAMEOPTIONS 15
#define VR_BTN_VIDEO    16
#define VR_BTN_AUDIO    17
#define VR_BTN_CONTROLS 18
#define VR_BTN_DONE     19

#define VR_BTN_W      156 // pixels; each button has three 26 pixel rows: normal, glow, pressed
#define VR_BTN_H      26
#define VR_BTN_NORMAL 0
#define VR_BTN_GLOW   1
#define VR_BTN_PRESSED 2

/*
A setting on an options page: an archived cvar, either one of a list of
values (count > 0, names shown) or a range stepped by step (count 0,
shown with format after times display, zero's name for 0 if it has one).
*/
typedef struct
{
	const char *cvar;
	int count;
	const float *values;
	const char *const *names;
	float min, max, step;
	float display; // the value times this goes into format
	const char *format;
	const char *zero;
} vr_menu_option_t;

typedef struct
{
	const char *label; // as the button's picture reads (logs, and the fallback text)
	const char *help;
	vr_menu_action_t action;
	int button; // VR_BTN_*
	int page; // VR_MA_PAGE: VR_PAGE_*
	const vr_menu_option_t *option; // VR_MA_OPTION
} vr_menu_item_t;

typedef struct
{
	const char *title;
	const vr_menu_item_t *items;
	int count;
	qboolean rows; // options page: shorter rows, so more fit
} vr_menu_page_t;

#define VR_PAGE_MAIN     0
#define VR_PAGE_QUIT     1
#define VR_PAGE_TITLE    2
#define VR_PAGE_SKILL    3
#define VR_PAGE_MAINQUIT 4
#define VR_PAGE_CONFIG   5
#define VR_PAGE_CONTROLS 6
#define VR_PAGE_AUDIO    7
#define VR_PAGE_VIDEO    8
#define VR_PAGE_GAME     9
#define VR_PAGE_LOAD     10
#define VR_PAGE_SAVE     11
#define VR_PAGE_OVERWRITE 12

/*
vr_menu_options

The settings the options pages offer. The original game's sections, with
the VR ones where they belong: the cvars live in vr_input.c, vr_openxr.c
and vr_reload.c (all archived, so they save with the config) and the
sound code. Brightness and gamma are left out: changing them rebuilds
the lightmaps, which stalls a frame.
*/
static const float vr_values_offon[] = { 0.0f, 1.0f };
static const char *const vr_names_offon[] = { "Off", "On" };
static const char *const vr_names_turn[] = { "Snap", "Smooth" };
static const float vr_values_snap[] = { 30.0f, 45.0f, 60.0f, 90.0f };
static const char *const vr_names_snap[] = { "30 degrees", "45 degrees", "60 degrees", "90 degrees" };
static const char *const vr_names_movedir[] = { "Head", "Left hand" };
static const float vr_values_crouchbutton[] = { 1.0f, 0.0f };
static const char *const vr_names_crouchbutton[] = { "Toggle", "Hold" };
static const float vr_values_msaa[] = { 0.0f, 2.0f, 4.0f, 8.0f };
static const char *const vr_names_msaa[] = { "Off", "2x", "4x", "8x" };
static const char *const vr_names_mirror[] = { "Left eye", "Full view" };
static const float vr_values_levelfade[] = { 0.0f, 0.4f };

#define VR_OPT_LIST( cvar, values, names ) { cvar, ARRAYSIZE( values ), values, names }
#define VR_OPT_ONOFF( cvar ) VR_OPT_LIST( cvar, vr_values_offon, vr_names_offon )
#define VR_OPT_RANGE( cvar, min, max, step, display, format, zero ) { cvar, 0, NULL, NULL, min, max, step, display, format, zero }

static const vr_menu_option_t vr_opt_turnmode = VR_OPT_LIST( "vr_turnmode", vr_values_offon, vr_names_turn );
static const vr_menu_option_t vr_opt_snapturn = VR_OPT_LIST( "vr_snapturn", vr_values_snap, vr_names_snap );
static const vr_menu_option_t vr_opt_turnspeed = VR_OPT_RANGE( "vr_turnspeed", 60.0f, 360.0f, 30.0f, 1.0f, "%.0f deg/s", NULL );
static const vr_menu_option_t vr_opt_movespeed = VR_OPT_RANGE( "vr_movespeed", 0.0f, 8.0f, 0.5f, 1.0f, "%.1f m/s", "Original" );
static const vr_menu_option_t vr_opt_runspeed = VR_OPT_RANGE( "vr_runspeed", 4.0f, 8.0f, 0.5f, 1.0f, "%.1f m/s", NULL );
static const vr_menu_option_t vr_opt_movedir = VR_OPT_LIST( "vr_movedir", vr_values_offon, vr_names_movedir );
static const vr_menu_option_t vr_opt_crouchtoggle = VR_OPT_LIST( "vr_crouchtoggle", vr_values_crouchbutton, vr_names_crouchbutton );
static const vr_menu_option_t vr_opt_crouchheight = VR_OPT_RANGE( "vr_crouchheight", 0.0f, 1.5f, 0.1f, 1.0f, "%.1f m", "Off" );
static const vr_menu_option_t vr_opt_instantduck = VR_OPT_ONOFF( "vr_instantduck" );
static const vr_menu_option_t vr_opt_volume = VR_OPT_RANGE( "volume", 0.0f, 1.0f, 0.1f, 100.0f, "%.0f%%", "Off" );
static const vr_menu_option_t vr_opt_music = VR_OPT_RANGE( "MP3Volume", 0.0f, 1.0f, 0.1f, 100.0f, "%.0f%%", "Off" );
static const vr_menu_option_t vr_opt_haptics = VR_OPT_RANGE( "vr_haptics", 0.0f, 2.0f, 0.25f, 100.0f, "%.0f%%", "Off" );
static const vr_menu_option_t vr_opt_renderscale = VR_OPT_RANGE( "vr_renderscale", 0.5f, 2.0f, 0.1f, 100.0f, "%.0f%%", NULL );
static const vr_menu_option_t vr_opt_msaa = VR_OPT_LIST( "vr_msaa", vr_values_msaa, vr_names_msaa );
static const vr_menu_option_t vr_opt_mirror = VR_OPT_LIST( "vr_mirror", vr_values_offon, vr_names_mirror );
static const vr_menu_option_t vr_opt_manualreload = VR_OPT_ONOFF( "vr_manualreload" );
static const vr_menu_option_t vr_opt_ejectfirst = VR_OPT_ONOFF( "vr_ejectfirst" );
static const vr_menu_option_t vr_opt_recoil = VR_OPT_RANGE( "vr_recoil", 0.0f, 2.0f, 0.25f, 100.0f, "%.0f%%", "Off" );
static const vr_menu_option_t vr_opt_twohanded = VR_OPT_ONOFF( "vr_twohanded" );
static const vr_menu_option_t vr_opt_roomscale = VR_OPT_ONOFF( "vr_roomscale" );
static const vr_menu_option_t vr_opt_levelfade = VR_OPT_LIST( "vr_levelfade", vr_values_levelfade, vr_names_offon );
static const vr_menu_option_t vr_opt_autocrouch = VR_OPT_ONOFF( "vr_autocrouch" );
static const vr_menu_option_t vr_opt_handpitch = VR_OPT_RANGE( "vr_handpitch", -45.0f, 45.0f, 5.0f, 1.0f, "%.0f degrees", NULL );

#define VR_ROW( label, help, opt ) { label, help, VR_MA_OPTION, VR_BTN_NONE, 0, &opt }

/*
Button descriptions read as in Half-Life's own menu (mainui's strings and
resource/gameui_english.txt), changed only where they don't fit our menus
(keyboard and mouse, screen modes, where Done leads). Buttons it shows
none for get "". Only what the original doesn't have (Game options, the
setting rows, the save rows)
is described in our own words.
*/
#define VR_HELP_CONFIG  "Change game settings, configure controls"
#define VR_HELP_QUIT    "Do you wish to stop playing now?"
#define VR_HELP_TO_MAIN "Go back to the Main menu"
#define VR_HELP_SAVE    "Select 'New Saved Game' in the list to create a new file, or select a previously saved game to overwrite a file."

static const vr_menu_item_t vr_menu_main_items[] =
{
	{ "Resume game", "Return to game.", VR_MA_RESUME, VR_BTN_RESUME },
	{ "Save game", VR_HELP_SAVE, VR_MA_PAGE, VR_BTN_SAVEGAME, VR_PAGE_SAVE },
	{ "Load game", "Select a saved game in the list below to load it.", VR_MA_PAGE, VR_BTN_LOADGAME, VR_PAGE_LOAD },
	{ "Configuration", VR_HELP_CONFIG, VR_MA_PAGE, VR_BTN_CONFIG, VR_PAGE_CONFIG },
	{ "Quit", VR_HELP_QUIT, VR_MA_QUIT, VR_BTN_QUIT },
};

static const vr_menu_item_t vr_menu_quit_items[] =
{
	{ "Quit", "", VR_MA_QUIT_YES, VR_BTN_QUIT },
	{ "Cancel", "", VR_MA_BACK, VR_BTN_CANCEL },
};

// the main menu, over the background map
static const vr_menu_item_t vr_menu_title_items[] =
{
	{ "New game", "Start a new game.", VR_MA_PAGE, VR_BTN_NEWGAME, VR_PAGE_SKILL },
	{ "Hazard course", "Learn how to play Half-Life", VR_MA_HAZARD, VR_BTN_HAZARD },
	{ "Load game", "Load a previously saved game.", VR_MA_PAGE, VR_BTN_LOADGAME, VR_PAGE_LOAD },
	{ "Configuration", VR_HELP_CONFIG, VR_MA_PAGE, VR_BTN_CONFIG, VR_PAGE_CONFIG },
	{ "Quit", VR_HELP_QUIT, VR_MA_QUIT, VR_BTN_QUIT },
};

static const vr_menu_item_t vr_menu_skill_items[] =
{
	{ "Easy", "Play Half-Life on the 'easy' skill setting", VR_MA_SKILL_EASY, VR_BTN_EASY },
	{ "Medium", "Play Half-Life on the 'medium' skill setting", VR_MA_SKILL_MEDIUM, VR_BTN_MEDIUM },
	{ "Difficult", "Play Half-Life on the 'difficult' skill setting", VR_MA_SKILL_HARD, VR_BTN_DIFFICULT },
	{ "Cancel", VR_HELP_TO_MAIN, VR_MA_BACK, VR_BTN_CANCEL },
};

static const vr_menu_item_t vr_menu_mainquit_items[] =
{
	{ "Quit", "", VR_MA_QUIT_YES, VR_BTN_QUIT },
	{ "Cancel", "", VR_MA_BACK, VR_BTN_CANCEL },
};

// Half-Life's Configuration menu
static const vr_menu_item_t vr_menu_config_items[] =
{
	{ "Controls", "Change turning, movement and crouch settings", VR_MA_PAGE, VR_BTN_CONTROLS, VR_PAGE_CONTROLS },
	{ "Audio", "Change sound and music volume, and vibration", VR_MA_PAGE, VR_BTN_AUDIO, VR_PAGE_AUDIO },
	{ "Video", "Change resolution, anti-aliasing, desktop view and level fade", VR_MA_PAGE, VR_BTN_VIDEO, VR_PAGE_VIDEO },
	{ "Game options", "Hand angle, reloading, recoil and room scale.", VR_MA_PAGE, VR_BTN_GAMEOPTIONS, VR_PAGE_GAME },
	{ "Done", "Go back to the previous menu", VR_MA_BACK, VR_BTN_DONE },
};

static const vr_menu_item_t vr_menu_controls_items[] =
{
	VR_ROW( "Turning", "The right stick turns in steps or smoothly.", vr_opt_turnmode ),
	VR_ROW( "Snap angle", "How far one snap turn goes.", vr_opt_snapturn ),
	VR_ROW( "Turn speed", "How fast smooth turning goes.", vr_opt_turnspeed ),
	VR_ROW( "Move speed", "Walking speed at full stick.", vr_opt_movespeed ),
	VR_ROW( "Run speed", "Click the left stick to run until you stop.", vr_opt_runspeed ),
	VR_ROW( "Move direction", "Walk where the head looks or the left hand points.", vr_opt_movedir ),
	VR_ROW( "Crouch button", "Press once to crouch, or hold it.", vr_opt_crouchtoggle ),
	VR_ROW( "Real crouching", "Crouch when your head goes below this height.", vr_opt_crouchheight ),
	{ "Done", "", VR_MA_BACK, VR_BTN_DONE },
};

static const vr_menu_item_t vr_menu_audio_items[] =
{
	VR_ROW( "Volume", "Sound effects and voices.", vr_opt_volume ),
	VR_ROW( "Music volume", "The soundtrack.", vr_opt_music ),
	VR_ROW( "Vibration", "How strongly the controllers vibrate.", vr_opt_haptics ),
	{ "Done", "", VR_MA_BACK, VR_BTN_DONE },
};

static const vr_menu_item_t vr_menu_video_items[] =
{
	VR_ROW( "Resolution", "Eye resolution, of what the headset asks for.", vr_opt_renderscale ),
	VR_ROW( "Anti-aliasing", "Smooths edges; costs speed.", vr_opt_msaa ),
	VR_ROW( "Desktop window", "The monitor shows the left eye or a full view.", vr_opt_mirror ),
	VR_ROW( "Level fade", "Fade to black before a level change.", vr_opt_levelfade ),
	{ "Done", "", VR_MA_BACK, VR_BTN_DONE },
};

static const vr_menu_item_t vr_menu_game_items[] =
{
	VR_ROW( "Hand angle", "Tip the hands and gun forward, or back if negative.", vr_opt_handpitch ),
	VR_ROW( "Hand reloading", "Reach over a shoulder for ammo to reload.", vr_opt_manualreload ),
	VR_ROW( "Eject first", "Magazines only go in once the gun is empty.", vr_opt_ejectfirst ),
	VR_ROW( "Recoil", "How hard shots kick the gun hand.", vr_opt_recoil ),
	VR_ROW( "Two-handed aim", "Holding a gun with both hands aims it.", vr_opt_twohanded ),
	VR_ROW( "Room scale", "Walking in your room moves you in the game.", vr_opt_roomscale ),
	VR_ROW( "Instant crouch", "Crouching is at once, not the original delay.", vr_opt_instantduck ),
	VR_ROW( "Jump crouches", "Jumping tucks the legs, for ledges and vents.", vr_opt_autocrouch ),
	{ "Reset height", "Stand or sit as you'll play, then press: this is your standing height.", VR_MA_CALIBRATE, VR_BTN_NONE },
	{ "Done", "", VR_MA_BACK, VR_BTN_DONE },
};

static const vr_menu_item_t vr_menu_overwrite_items[] =
{
	{ "Save", "", VR_MA_SAVE_YES, VR_BTN_SAVEGAME },
	{ "Cancel", "", VR_MA_BACK, VR_BTN_CANCEL },
};

/*
The save and load pages list the saves on disk, newest first, read when
the page opens (VR_MenuListSaves): their items and texts live here.
*/
typedef struct
{
	vr_menu_item_t items[VR_MENU_MAX_ITEMS];
	char label[VR_MENU_MAX_ITEMS][64];
	char help[VR_MENU_MAX_ITEMS][128];
	char name[VR_MENU_MAX_ITEMS][CS_SIZE]; // the file's name for save and load ("new" = a new slot)
	int shot[VR_MENU_MAX_ITEMS]; // its picture (save/NAME.bmp), 0 = none
	char date[VR_MENU_MAX_ITEMS][16]; // short, at the row's right end
} vr_menu_savelist_t;

static vr_menu_savelist_t vr_load_list, vr_save_list;
static char vr_save_chosen[CS_SIZE]; // the taken slot the overwrite page asks about
static int vr_save_chosen_shot; // and its picture
static void VR_MenuListSaves( int pageno );

static vr_menu_page_t vr_menu_pages[] =
{
	{ "Paused", vr_menu_main_items, ARRAYSIZE( vr_menu_main_items ) },
	{ "Quit Half-Life?", vr_menu_quit_items, ARRAYSIZE( vr_menu_quit_items ) },
	{ "Half-Life", vr_menu_title_items, ARRAYSIZE( vr_menu_title_items ) },
	{ "Difficulty", vr_menu_skill_items, ARRAYSIZE( vr_menu_skill_items ) },
	{ "Quit Half-Life?", vr_menu_mainquit_items, ARRAYSIZE( vr_menu_mainquit_items ) },
	{ "Configuration", vr_menu_config_items, ARRAYSIZE( vr_menu_config_items ) },
	{ "Controls", vr_menu_controls_items, ARRAYSIZE( vr_menu_controls_items ), true },
	{ "Audio", vr_menu_audio_items, ARRAYSIZE( vr_menu_audio_items ), true },
	{ "Video", vr_menu_video_items, ARRAYSIZE( vr_menu_video_items ), true },
	{ "Game options", vr_menu_game_items, ARRAYSIZE( vr_menu_game_items ), true },
	{ "Load game", vr_load_list.items, 0, true }, // counts set by VR_MenuListSaves
	{ "Save game", vr_save_list.items, 0, true },
	{ "Overwrite this save?", vr_menu_overwrite_items, ARRAYSIZE( vr_menu_overwrite_items ) },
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

// the scanlines behind the HUD's weapon icons: a strip of the pistol
// icon's background left of the pistol (sprites/weapon_9mmhandgun.txt);
// the lines run across, so it stretches over a box's width as it is
static const vr_menu_pic_def_t vr_scanline_defs[] =
{
	{ "sprites/1280/weapon_9mmhandgun_weapon.spr", 8, 0, 180, 90 },
	{ "sprites/640hud1.spr", 4, 45, 90, 45 },
};

// Half-Life's main menu sounds (mainui's uiSounds: in, out, launch, glow)
#define VR_SND_OPEN   "common/launch_upmenu1.wav"
#define VR_SND_CLOSE  "common/launch_dnmenu1.wav"
#define VR_SND_MOVE   "common/launch_glow1.wav"
#define VR_SND_SELECT "common/launch_select2.wav"
#define VR_SND_STEP   "common/launch_select1.wav" // a setting changed (mainui's slider key)
#define VR_SND_DENY   "common/launch_deny2.wav" // a setting at its end (mainui's buzz)

// the original menu's spin control arrows: default, pointed at, pressed
static const char *const vr_arrow_pics[2][3] =
{
	{ "gfx/shell/larrowdefault.tga", "gfx/shell/larrowflyover.tga", "gfx/shell/larrowpressed.tga" },
	{ "gfx/shell/rarrowdefault.tga", "gfx/shell/rarrowflyover.tga", "gfx/shell/rarrowpressed.tga" },
};

#define VR_MENU_BUTTONS_PIC "gfx/shell/btns_main.bmp"

static CVAR_DEFINE_AUTO( vr_menu, "1", FCVAR_ARCHIVE, "the controller's menu button opens the VR pause menu in a game; 0 = Half-Life's 2D menu" );
static CVAR_DEFINE_AUTO( vr_mainmenu, "1", FCVAR_ARCHIVE, "in VR, the main menu is a panel over a 3D scene (vr_mainmenu_scene) instead of Half-Life's 2D menu" );
static CVAR_DEFINE_AUTO( vr_mainmenu_scene, "c1a0", FCVAR_ARCHIVE, "the VR main menu's background scene: \"map\" (a scene from vr_menu_scenes, or any map) or \"map x y z yaw\" (where the player stands: the standing player's origin, as vr_info prints it)" );
static CVAR_DEFINE_AUTO( vr_mainmenu_block, "", 0, "targetnames that never fire in the menu scene (the game DLL's FireTargets checks it), set from vr_menu_scenes when the scene loads" );
static CVAR_DEFINE_AUTO( vr_debug_menupoint, "", 0, "developer: point at \"x y\" panel pixels on the VR menu instead of with the right hand (the panel is 1280 x 704)" );

// a hand's menu pointer, see VR_MenuPointer
typedef struct
{
	qboolean   on; // its ray is on the panel...
	float      x, y; // ...at these panel pixels (or would be, past its edge)
	qboolean   beam_valid; // the laser beam, play space
	qboolean   beam_hit; // it ends on the panel
	XrVector3f beam_start, beam_end;
	float      aim; // 0..1, how near the ray comes to the panel: 1 on it, 0 well off it or away
	float      beam_alpha; // 0..1, follows aim over VR_BEAM_FADE_IN/OUT
	qboolean   trigger_down; // its trigger is pulled (with hysteresis)
} vr_menu_pointer_t;

static struct
{
	qboolean open;
	qboolean main; // the open menu is the main menu (background map), not the pause menu
	qboolean bg_started; // VR_MainMenuStart loaded the background since the last real game
	qboolean placed; // VR_MainMenuPlace ran for this background map
	double   launch_until; // the main menu started a game: don't reopen it before this
	int      page; // the page shown: stack[depth].page
	int      depth;
	struct
	{
		int page;
		int button; // its title is this button's label (VR_BTN_*), -1 = its name
		int item; // the item of the page below that opened it
	} stack[VR_MENU_STACK];
	int      hover; // item pointed at, -1 = none
	int      hover_part; // on an option row: -1 its left arrow, 1 its right arrow, 0 elsewhere
	XrPosef  pose; // in the play space, set when the menu opens

	qboolean cursor_valid; // the pointing hand's ray is on the panel
	float    cursor_x, cursor_y; // panel pixels from the top left
	int      hand; // the hand that points and clicks: the last one to pull its trigger on the panel

	vr_menu_pointer_t ptr[2]; // each hand's pointer
	qboolean hold_fire; // the menu closed with the trigger pulled: no shot until it's let go
	qboolean debug_click; // vr_debug_menuclick
	int      pressed; // item the trigger went down on, -1 = none; it clicks if the trigger comes up on it
	int      pressed_part; // and where on it (hover_part)

	// effects, Platform_DoubleTime seconds
	double   page_time; // the page changed: it fades in
	double   unfocus_time[VR_MENU_MAX_ITEMS]; // the pointer left the item: its glow fades out
	int      banner_button; // a title in flight: this button's label...
	int      banner_item; // ...between the title and this item...
	int      banner_page; // ...of this page
	int      banner_dir; // 1 = flying up to the title, -1 = back down to its item, 0 = none
	double   banner_time;

	float    dim; // 0..1 of VR_MENU_DIM
	double   dim_time; // last update

	vr_menu_pic_t selection;
	vr_menu_pic_t divider;
	vr_menu_pic_t scanlines;
	double   hover_time; // the pointer reached vrm.hover: the frame snaps in, the description scans out
	int      buttons_tex; // btns_main.bmp, 0 = not found (labels in the HUD font)
	int      buttons_w, buttons_h; // its size in pixels
	int      buttons_count;
	int      arrows[2][3]; // vr_arrow_pics' textures, 0 = missing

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
	VR_LoadMenuPic( &vrm.scanlines, vr_scanline_defs, ARRAYSIZE( vr_scanline_defs ));

	// the newest saves' names, so the save and load pages open without
	// reading them (VR_MenuListSaves)
	VR_MenuListSaves( -1 );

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

	// the arrows of the options' values
	{
		int side, state;

		for( side = 0; side < 2; side++ )
		{
			for( state = 0; state < 3; state++ )
			{
				const char *name = vr_arrow_pics[side][state];
				vrm.arrows[side][state] = FS_FileExists( name, false ) ? ref.dllFuncs.GL_LoadTexture( name, NULL, 0, TF_IMAGE ) : 0;
			}
		}
	}

	// loaded with the map's sounds, so playing them reads nothing
	S_RegisterSound( VR_SND_OPEN );
	S_RegisterSound( VR_SND_CLOSE );
	S_RegisterSound( VR_SND_MOVE );
	S_RegisterSound( VR_SND_SELECT );
	S_RegisterSound( VR_SND_STEP );
	S_RegisterSound( VR_SND_DENY );
}

// While the VR menu pauses the game CL_IsInGame is false, and the mixer
// (S_MixNormalChannelsToRoombuffer) then plays only static sounds, the ones
// from entity 0. S_StartLocalSound plays from the view entity, so its
// sounds would sit unplayed and all start at once when the menu closed.
// Entity 0 with no attenuation is full volume in both ears.
static void VR_MenuSound( const char *name )
{
	S_StartSound( NULL, 0, CHAN_STATIC, S_RegisterSound( name ), VOL_NORM, ATTN_NONE, PITCH_NORM, SND_LOCALSOUND|SND_STOP_LOOPING );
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
	// before the menu opens (VR_ShowingLoad)
	return ( vrm.open && vrm.main ) || VR_MainMenuSettling( )
		|| ( vr_mainmenu.value && cl.background && VR_ShowingLoad( ));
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

// the page shown changed: it fades in, nothing pointed at or pressed yet
static void VR_MenuShowPage( int page )
{
	int i;

	vrm.page = page;
	vrm.page_time = vrm.banner_time = Platform_DoubleTime( );
	vrm.hover = -1;
	vrm.hover_part = 0;
	vrm.pressed = -1;
	for( i = 0; i < VR_MENU_MAX_ITEMS; i++ )
		vrm.unfocus_time[i] = -1.0;
}

// the first page of the menu, nothing nested
static void VR_MenuRoot( int page )
{
	vrm.depth = 0;
	vrm.stack[0].page = page;
	vrm.stack[0].button = VR_BTN_NONE;
	vrm.stack[0].item = -1;
	vrm.banner_dir = 0;
	VR_MenuShowPage( page );
}

/*
VR_MenuForward

A level deeper, from item from of the page shown: that button's label
flies up to become the new page's title, like the banner of Half-Life's
menu, and stays its title.
*/
static void VR_MenuForward( int page, int from )
{
	const vr_menu_item_t *item = &vr_menu_pages[vrm.page].items[from];

	if( vrm.depth + 1 >= VR_MENU_STACK )
		return;

	vrm.banner_button = item->button;
	vrm.banner_item = from;
	vrm.banner_page = vrm.page;
	vrm.banner_dir = item->button >= 0 ? 1 : 0;

	vrm.depth++;
	vrm.stack[vrm.depth].page = page;
	vrm.stack[vrm.depth].button = item->button;
	vrm.stack[vrm.depth].item = from;
	VR_MenuShowPage( page );
}

// a level up: the title flies back down to the button it came from;
// false at the first page
static qboolean VR_MenuBack( void )
{
	if( vrm.depth <= 0 )
		return false;

	vrm.banner_button = vrm.stack[vrm.depth].button;
	vrm.banner_item = vrm.stack[vrm.depth].item;
	vrm.depth--;
	vrm.banner_page = vrm.stack[vrm.depth].page;
	vrm.banner_dir = vrm.banner_button >= 0 ? -1 : 0;
	VR_MenuSound( VR_SND_CLOSE );
	VR_MenuShowPage( vrm.stack[vrm.depth].page );
	return true;
}

static void VR_MenuSetOpen( qboolean open, qboolean sound )
{
	if( open == vrm.open )
		return;

	vrm.open = open;
	VR_MenuRoot( vrm.main ? VR_PAGE_TITLE : VR_PAGE_MAIN );
	vrm.cursor_valid = false;
	vrm.hand = VR_HAND_RIGHT;
	vrm.ptr[0].on = vrm.ptr[1].on = false;
	vrm.ptr[0].beam_valid = vrm.ptr[1].beam_valid = false;
	vrm.ptr[0].beam_alpha = vrm.ptr[1].beam_alpha = 0.0f;

	if( open )
	{
		// the main menu faces the scene's chosen view, the pause menu the
		// head; both at standing eye height, whatever the head is doing
		VR_PoseMenu( VR_MENU_DISTANCE, VR_MENU_DROP, !vrm.main, &vrm.pose );
		// a trigger already held doesn't click
		vrm.ptr[0].trigger_down = vrm.ptr[1].trigger_down = true;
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

/*
VR_MenuRecenter

The play space moved under the head (a recenter in SteamVR): the open
menu is placed again the way it was when it opened, so it comes back in
front of the player instead of staying where it was in the old space.
*/
void VR_MenuRecenter( void )
{
	if( !vrm.open )
		return;

	VR_PoseMenu( VR_MENU_DISTANCE, VR_MENU_DROP, !vrm.main, &vrm.pose );
	vrm.ptr[0].beam_valid = vrm.ptr[1].beam_valid = false;
	Con_Reportf( "VR: %s menu placed again after a recenter\n", vrm.main ? "main" : "pause" );
}

static void VR_MainMenuSetOpen( qboolean open, qboolean sound )
{
	if( open && !vrm.open )
		vrm.main = true;
	VR_MenuSetOpen( open, sound );
	vrm.hold_fire = false; // there's no gun on the background map
}

/*
VR_MenuBackButton

The B button while the menu is up: steps back a page, and closes the
pause menu (unpausing) from its first page. The main menu stays: it's all
there is over the scene. False when no menu is up.
*/
qboolean VR_MenuBackButton( void )
{
	if( !vrm.open )
		return false;

	if( VR_MenuBack( ))
		;
	else if( vrm.main )
		VR_MenuSound( VR_SND_DENY );
	else VR_MenuSetOpen( false, true );
	return true;
}

/*
VR_MenuButton

The controller's menu button: opens the menu in a game; while it's up,
does what B does (VR_MenuBackButton). Anywhere else (Half-Life's own
menu, the console, not in a game) it toggles Half-Life's 2D menu as
before.
*/
static qboolean VR_MenuToggle( void )
{
	if( VR_MenuBackButton( ))
		;
	else if( VR_MenuAvailable( ))
	{
		vrm.main = false;
		VR_MenuSetOpen( true, true );
	}
	else if( VR_MainMenuAvailable( ))
		VR_MainMenuSetOpen( true, true );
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
	// without a session nothing draws the panel, and the desktop copy of
	// it would use GL functions that were never loaded
	if( !VR_Active( ))
	{
		Con_Printf( "VR: the VR menu needs a running VR session\n" );
		return;
	}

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

Where a hand's aim ray meets the panel, in panel pixels; true when that's
on the panel. The quad faces along its +Z, its image's top is +Y. Also
sets the hand's laser beam: from the hand to where the ray meets the
panel, or VR_BEAM_MISS metres along the ray when it misses, and how near
the ray comes to the panel, which the beam fades in by. With
vr_debug_menupoint the right hand points at that spot instead.
*/
static qboolean VR_MenuPointer( int hand )
{
	XrPosef aim;
	XrVector3f dir, normal, right, up, to, hit;
	float denom, t, x, y, ex, ey, w = VR_MENU_METRES, h = VR_MENU_METRES * VR_MENU_HEIGHT / VR_MENU_WIDTH;
	qboolean has_aim = VR_HandAimPose( hand, &aim );
	vr_menu_pointer_t *p = &vrm.ptr[hand];

	p->on = false;
	p->beam_valid = false;
	p->aim = 0.0f;

	VR_Rotate( &vrm.pose.orientation, 0.0f, 0.0f, 1.0f, &normal );
	VR_Rotate( &vrm.pose.orientation, 1.0f, 0.0f, 0.0f, &right );
	VR_Rotate( &vrm.pose.orientation, 0.0f, 1.0f, 0.0f, &up );

	if( hand == VR_HAND_RIGHT && vr_debug_menupoint.string[0] )
	{
		if( sscanf( vr_debug_menupoint.string, "%f %f", &p->x, &p->y ) != 2 )
			return false;

		p->aim = 1.0f;
		if( has_aim )
		{
			x = ( p->x / VR_MENU_WIDTH - 0.5f ) * w;
			y = ( 0.5f - p->y / VR_MENU_HEIGHT ) * h;
			p->beam_start = aim.position;
			p->beam_end.x = vrm.pose.position.x + right.x * x + up.x * y;
			p->beam_end.y = vrm.pose.position.y + right.y * x + up.y * y;
			p->beam_end.z = vrm.pose.position.z + right.z * x + up.z * y;
			p->beam_hit = true;
			p->beam_valid = true;
		}
		p->on = p->x >= 0.0f && p->x < VR_MENU_WIDTH && p->y >= 0.0f && p->y < VR_MENU_HEIGHT;
		return p->on;
	}

	if( !has_aim )
		return false;

	VR_Rotate( &aim.orientation, 0.0f, 0.0f, -1.0f, &dir );

	// a beam that misses the panel ends a short way along the ray
	p->beam_start = aim.position;
	p->beam_end.x = aim.position.x + dir.x * VR_BEAM_MISS;
	p->beam_end.y = aim.position.y + dir.y * VR_BEAM_MISS;
	p->beam_end.z = aim.position.z + dir.z * VR_BEAM_MISS;
	p->beam_hit = false;
	p->beam_valid = true;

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

	p->x = ( x / w + 0.5f ) * VR_MENU_WIDTH;
	p->y = ( 0.5f - y / h ) * VR_MENU_HEIGHT;

	// how far past the panel's edge the ray lands, per metre along it:
	// about the tangent of the angle it misses the panel by
	ex = Q_max( 0.0f, fabsf( x ) - w * 0.5f );
	ey = Q_max( 0.0f, fabsf( y ) - h * 0.5f );
	p->aim = bound( 0.0f, 1.0f - sqrtf( ex * ex + ey * ey ) / ( Q_max( t, 0.1f ) * VR_BEAM_FADE_TAN ), 1.0f );

	p->on = p->x >= 0.0f && p->x < VR_MENU_WIDTH && p->y >= 0.0f && p->y < VR_MENU_HEIGHT;
	if( p->on )
	{
		p->beam_end.x = hit.x + vrm.pose.position.x;
		p->beam_end.y = hit.y + vrm.pose.position.y;
		p->beam_end.z = hit.z + vrm.pose.position.z;
		p->beam_hit = true;
	}
	return p->on;
}

qboolean VR_MenuBeam( int hand, XrVector3f *start, XrVector3f *end, qboolean *hit, float *alpha )
{
	if( !vrm.open || hand < 0 || hand > 1 || !vrm.ptr[hand].beam_valid || vrm.ptr[hand].beam_alpha <= 0.0f )
		return false;

	*start = vrm.ptr[hand].beam_start;
	*end = vrm.ptr[hand].beam_end;
	*hit = vrm.ptr[hand].beam_hit;
	*alpha = vrm.ptr[hand].beam_alpha;
	return true;
}

// a page's boxes: their height, and the top of item i
static int VR_MenuRowH( int page )
{
	return vr_menu_pages[page].rows ? VR_MENU_ROW_H : VR_MENU_BOX_H;
}

static int VR_MenuItemY( int page, int i )
{
	if( vr_menu_pages[page].rows )
		return VR_MENU_ITEMS_Y + i * ( VR_MENU_ROW_H + VR_MENU_ROW_GAP );
	return VR_MENU_ITEMS_Y + i * ( VR_MENU_BOX_H + VR_MENU_BOX_GAP );
}

// the item at x y of the page shown, -1 = none; *part: which arrow of an option row
static int VR_MenuHitItem( float x, float y, int *part )
{
	const vr_menu_page_t *page = &vr_menu_pages[vrm.page];
	int i, h = VR_MenuRowH( vrm.page );

	*part = 0;
	if( x < VR_MENU_BOX_X || x >= VR_MENU_BOX_X + VR_MENU_BOX_W )
		return -1;

	for( i = 0; i < page->count; i++ )
	{
		int top = VR_MenuItemY( vrm.page, i );

		if( y >= top && y < top + h )
		{
			if( page->items[i].option )
			{
				float left = VR_MENU_BOX_X + VR_MENU_BOX_W - VR_MENU_VALUE_W;

				if( x >= left && x < left + VR_MENU_ARROW_HIT )
					*part = -1;
				else if( x >= VR_MENU_BOX_X + VR_MENU_BOX_W - VR_MENU_ARROW_HIT )
					*part = 1;
			}
			return i;
		}
	}

	return -1;
}

/*
Options: the value of a setting, as an index into its list (the nearest
value, so a cvar set by hand still shows) or the cvar itself.
*/
static int VR_OptionIndex( const vr_menu_option_t *opt, float v )
{
	int i, best = 0;

	for( i = 1; i < opt->count; i++ )
	{
		if( fabs( opt->values[i] - v ) < fabs( opt->values[best] - v ))
			best = i;
	}
	return best;
}

// the value as shown, into buf
static void VR_OptionText( const vr_menu_option_t *opt, char *buf, size_t size )
{
	float v = Cvar_VariableValue( opt->cvar );

	if( opt->count > 0 )
		Q_strncpy( buf, opt->names[VR_OptionIndex( opt, v )], size );
	else if( opt->zero && fabs( v ) < opt->step * 0.5f )
		Q_strncpy( buf, opt->zero, size );
	else Q_snprintf( buf, size, opt->format, v * opt->display );
}

/*
VR_OptionStep

Steps a setting by dir: lists go round, ranges stop at their ends.
Returns false if it was at its end already.
*/
static qboolean VR_OptionStep( const vr_menu_option_t *opt, int dir )
{
	float v = Cvar_VariableValue( opt->cvar ), nv;

	if( opt->count > 0 )
		nv = opt->values[( VR_OptionIndex( opt, v ) + dir + opt->count ) % opt->count];
	else
	{
		// onto the step grid, so a hand-set value lines up again
		float steps = floorf(( v - opt->min ) / opt->step + 0.5f ) + dir;

		nv = bound( opt->min, opt->min + steps * opt->step, opt->max );
		if( fabs( nv - v ) < opt->step * 0.01f )
			return false;
	}

	Cvar_SetValue( opt->cvar, nv );
	return true;
}

static int VR_MenuTextWidth( const char *s, int len, int scale );

typedef struct
{
	const char *path;
	int time;
} vr_menu_savefile_t;

static int VR_CompareSaves( const void *a, const void *b )
{
	const vr_menu_savefile_t *sa = a, *sb = b;
	return sb->time - sa->time; // newest first
}

static void VR_MenuAddSave( vr_menu_page_t *page, vr_menu_savelist_t *list, const char *label, const char *help,
	vr_menu_action_t action, int button, const char *name )
{
	int i = page->count++;
	vr_menu_item_t *item = &list->items[i];

	Q_strncpy( list->label[i], label, sizeof( list->label[i] ));
	Q_strncpy( list->help[i], help, sizeof( list->help[i] ));
	Q_strncpy( list->name[i], name ? name : "", sizeof( list->name[i] ));
	list->shot[i] = 0;
	list->date[i][0] = '\0';
	memset( item, 0, sizeof( *item ));
	item->label = list->label[i];
	item->help = list->help[i];
	item->action = action;
	item->button = button;
}

/*
VR_MenuSaveTitle

A save's comment (SV_GetSaveComment: "[quick]#C1A1TITLE", or the map's
own description) as the row reads: the chapter's name from titles.txt in
title case, cut to fit the row. *type gets "quick" or "autosave".
*/
static void VR_MenuSaveTitle( const char *comment, char *out, size_t size, char *type, size_t typesize )
{
	char title[CS_SIZE];
	const char *p = comment;
	int i, len;
	qboolean start = true;

	type[0] = '\0';
	if( *p == '[' && Q_strchr( p, ']' ))
	{
		const char *end = Q_strchr( p, ']' );

		Q_strncpy( type, p + 1, Q_min( typesize, (size_t)( end - p )));
		p = end + 1;
	}
	Q_strncpy( title, p, sizeof( title ));

	if( title[0] == '#' )
	{
		client_textmessage_t *msg;

		// the engine pads the map names: the token ends at the first space
		for( i = 0; title[i]; i++ )
			if( title[i] == ' ' ) title[i] = '\0';
		msg = CL_TextMessageGet( title + 1 );
		if( msg && msg->pMessage )
			Q_strncpy( title, msg->pMessage, sizeof( title ));
	}

	// whitespace off the ends (titles.txt's lines end in newlines)
	len = Q_strlen( title );
	while( len > 0 && ((byte)title[len - 1] <= ' ' ))
		title[--len] = '\0';
	for( p = title; *p && (byte)*p <= ' '; p++ );
	Q_strncpy( out, *p ? p : "Saved game", size );

	// UNFORESEEN CONSEQUENCES -> Unforeseen Consequences: narrower, and
	// like the other labels
	for( i = 0; out[i]; i++ )
	{
		if( out[i] == ' ' )
			start = true;
		else
		{
			out[i] = start ? Q_toupper( out[i] ) : Q_tolower( out[i] );
			start = false;
		}
	}

	// cut it to the row (beside the date), with dots
	len = Q_strlen( out );
	if( VR_MenuTextWidth( out, -1, 2 ) > VR_MENU_BOX_W - 2 * VR_MENU_TEXT_PAD - VR_MENU_DATE_W )
	{
		while( len > 1 && VR_MenuTextWidth( out, len, 2 ) + VR_MenuTextWidth( "...", -1, 2 ) > VR_MENU_BOX_W - 2 * VR_MENU_TEXT_PAD - VR_MENU_DATE_W )
			len--;
		while( len > 1 && out[len - 1] == ' ' )
			len--;
		Q_strncpy( out + len, "...", size - len );
	}
}

/*
What the save lists know about each save file, kept between visits:
reading a save's header (SV_GetSaveComment opens the save and its map)
takes milliseconds, so it's done once per file and file time, the first
time while a map loads (VR_LoadMenuAssets). Opening a page then only
lists the folder and reads saves made since.
*/
#define VR_SAVE_CACHE 32

typedef struct
{
	char name[CS_SIZE]; // the file's base name, "" = free
	int time; // its file time when read
	qboolean valid; // loadable
	qboolean has_shot; // save/NAME.bmp was there
	char title[64];
	char type[16]; // quick, autosave or ""
} vr_menu_saveinfo_t;

static vr_menu_saveinfo_t vr_save_cache[VR_SAVE_CACHE];
static int vr_save_cache_next; // the entry a new file replaces

static const vr_menu_saveinfo_t *VR_MenuSaveInfo( const char *path, int time, int *reads )
{
	char name[CS_SIZE], comment[MAX_STRING];
	vr_menu_saveinfo_t *info;
	int i;

	COM_FileBase( path, name, sizeof( name ));
	for( i = 0; i < VR_SAVE_CACHE; i++ )
	{
		if( vr_save_cache[i].time == time && !Q_strcmp( vr_save_cache[i].name, name ))
			return &vr_save_cache[i];
	}

	// the file changed: forget what was read before (one entry per name)
	for( i = 0; i < VR_SAVE_CACHE; i++ )
	{
		if( !Q_strcmp( vr_save_cache[i].name, name ))
			vr_save_cache[i].name[0] = '\0';
	}

	info = &vr_save_cache[vr_save_cache_next];
	vr_save_cache_next = ( vr_save_cache_next + 1 ) % VR_SAVE_CACHE;

	// the picture of the save this entry was is no longer needed (the
	// renderer keeps textures by name, so it's freed by name)
	if( info->name[0] && info->has_shot )
		GL_FreeImage( va( DEFAULT_SAVE_DIRECTORY "%s.bmp", info->name ));

	Q_strncpy( info->name, name, sizeof( info->name ));
	info->time = time;
	info->has_shot = FS_FileExists( va( DEFAULT_SAVE_DIRECTORY "%s.bmp", name ), true ) ? true : false;
	// a new picture under an old name: never the old texture
	if( info->has_shot )
		GL_FreeImage( va( DEFAULT_SAVE_DIRECTORY "%s.bmp", name ));
	// <old version>, <corrupted>, a missing map: can't be loaded
	info->valid = SV_GetSaveComment( path, comment ) ? true : false;
	if( info->valid )
		VR_MenuSaveTitle( comment, info->title, sizeof( info->title ), info->type, sizeof( info->type ));
	(*reads)++;
	return info;
}

/*
VR_MenuListSaves

Fills the load or save page from the save folder, the newest saves
first, unreadable ones left out; pageno -1 only reads the newest saves
into the cache (while a map loads). Runs when a page opens, never on the
frames in between.
*/
static void VR_MenuListSaves( int pageno )
{
	vr_menu_page_t *page = pageno >= 0 ? &vr_menu_pages[pageno] : NULL;
	vr_menu_savelist_t *list = pageno == VR_PAGE_LOAD ? &vr_load_list : &vr_save_list;
	double start = Platform_DoubleTime( );
	search_t *t = FS_Search( DEFAULT_SAVE_DIRECTORY "*.sav", true, true );
	vr_menu_savefile_t *files = NULL;
	int i, reads = 0, listed = 0, numfiles = t ? t->numfilenames : 0;
	time_t now_t = time( NULL );
	struct tm today = { 0 };

	if( localtime( &now_t ))
		today = *localtime( &now_t );

	if( page )
	{
		page->count = 0;
		if( pageno == VR_PAGE_SAVE )
			VR_MenuAddSave( page, list, "New saved game", "Saves the game in a new slot.", VR_MA_SAVE, VR_BTN_NONE, "new" );
	}

	if( numfiles > 0 )
	{
		files = Mem_Malloc( host.mempool, numfiles * sizeof( *files ));
		for( i = 0; i < numfiles; i++ )
		{
			files[i].path = t->filenames[i];
			files[i].time = FS_FileTime( t->filenames[i], true );
		}
		qsort( files, numfiles, sizeof( *files ), VR_CompareSaves );
	}

	for( i = 0; i < numfiles && listed < VR_MENU_SAVE_ROWS; i++ )
	{
		const vr_menu_saveinfo_t *info = VR_MenuSaveInfo( files[i].path, files[i].time, &reads );
		char date[64], help[128], shortdate[16];
		time_t ft = files[i].time;
		const struct tm *tm;

		int shot;

		if( !info->valid )
			continue;
		listed++;

		// the save's picture, uploaded once (the renderer finds it by name
		// after that); while a map loads for the newest saves, so the page
		// usually only loads the picture of a save made since
		shot = info->has_shot ? ref.dllFuncs.GL_LoadTexture( va( DEFAULT_SAVE_DIRECTORY "%s.bmp", info->name ), NULL, 0, TF_IMAGE ) : 0;
		if( !page )
			continue;

		tm = localtime( &ft );
		if( tm )
		{
			strftime( shortdate, sizeof( shortdate ), tm->tm_year == today.tm_year && tm->tm_yday == today.tm_yday ? "%H:%M" : "%d %b", tm );
			strftime( date, sizeof( date ), "%d %b %Y, %H:%M", tm );
		}
		else date[0] = shortdate[0] = '\0';

		Q_snprintf( help, sizeof( help ), "%s%s.",
			!Q_stricmp( info->type, "quick" ) ? "Quick save, " : !Q_stricmp( info->type, "autosave" ) ? "Autosave, " : "Saved ", date );
		if( pageno == VR_PAGE_LOAD )
			VR_MenuAddSave( page, list, info->title, help, VR_MA_LOAD, VR_BTN_NONE, info->name );
		else
		{
			Q_strncat( help, " Save over it.", sizeof( help ));
			VR_MenuAddSave( page, list, info->title, help, VR_MA_SAVE, VR_BTN_NONE, info->name );
		}
		list->shot[page->count - 1] = shot;
		Q_strncpy( list->date[page->count - 1], shortdate, sizeof( list->date[0] ));
	}

	if( page )
	{
		if( pageno == VR_PAGE_LOAD && !listed )
			VR_MenuAddSave( page, list, "No saved games", "Save from the pause menu.", VR_MA_NONE, VR_BTN_NONE, NULL );
		VR_MenuAddSave( page, list, "Cancel", "", VR_MA_BACK, VR_BTN_CANCEL, NULL );
	}

	if( files )
		Mem_Free( files );
	if( t )
		Mem_Free( t );

	Con_Reportf( "VR: menu: %d save files, %d listed%s%s, %d read (%.1f ms)\n", numfiles, listed,
		page ? " on the " : " (cached for the menu)", page ? ( pageno == VR_PAGE_LOAD ? "load page" : "save page" ) : "",
		reads, ( Platform_DoubleTime( ) - start ) * 1000.0 );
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

static void VR_MenuActivate( int index, int part, vr_menu_action_t action )
{
	switch( action )
	{
	case VR_MA_RESUME:
		VR_MenuSetOpen( false, false );
		break;
	case VR_MA_PAGE:
	{
		int page = vr_menu_pages[vrm.page].items[index].page;

		if( page == VR_PAGE_LOAD || page == VR_PAGE_SAVE )
			VR_MenuListSaves( page );
		VR_MenuForward( page, index );
		break;
	}
	case VR_MA_LOAD:
		VR_MenuLaunch( va( "load \"%s\"\n", vr_load_list.name[index] ));
		break;
	case VR_MA_SAVE:
		if( !Q_strcmp( vr_save_list.name[index], "new" ))
		{
			// the game saves and carries on, like the quick save key;
			// the world's back at full brightness for the save's picture
			VR_MenuSetOpen( false, false );
			vrm.dim = 0.0f;
			Cbuf_AddText( "save new\n" );
		}
		else
		{
			Q_strncpy( vr_save_chosen, vr_save_list.name[index], sizeof( vr_save_chosen ));
			vr_save_chosen_shot = vr_save_list.shot[index];
			VR_MenuForward( VR_PAGE_OVERWRITE, index );
		}
		break;
	case VR_MA_SAVE_YES:
		VR_MenuSetOpen( false, false );
		vrm.dim = 0.0f;
		Cbuf_AddText( va( "save \"%s\"\n", vr_save_chosen ));
		break;
	case VR_MA_NONE:
		break;
	case VR_MA_CALIBRATE:
		Cbuf_AddText( "vr_calibrate\n" );
		break;
	case VR_MA_OPTION:
	{
		const vr_menu_item_t *item = &vr_menu_pages[vrm.page].items[index];
		char value[64];

		// an arrow steps that way, the rest of the row onwards
		if( VR_OptionStep( item->option, part ? part : 1 ))
		{
			VR_MenuSound( VR_SND_STEP );
			VR_OptionText( item->option, value, sizeof( value ));
			Con_Reportf( "VR: menu: %s is now %s (%s %s)\n", item->label, value, item->option->cvar, Cvar_VariableString( item->option->cvar ));
		}
		else VR_MenuSound( VR_SND_DENY );
		break;
	}
	case VR_MA_QUIT:
		VR_MenuForward( vrm.main ? VR_PAGE_MAINQUIT : VR_PAGE_QUIT, index );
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
		VR_MenuBack( );
		break;
	case VR_MA_QUIT_YES:
		VR_MenuSetOpen( false, false );
		Cbuf_AddText( "quit\n" );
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
	float trigger, squeeze;
	qboolean press = false, release = false, click = false;
	qboolean hand_press[2] = { false, false }, hand_release[2] = { false, false };
	int h;

	vrm.dim_time = now;

	// both triggers click, each with its own hysteresis
	for( h = 0; h < 2; h++ )
	{
		VR_HandFingers( h, &trigger, &squeeze );
		if( trigger < VR_MENU_RELEASE )
		{
			hand_release[h] = vrm.ptr[h].trigger_down;
			vrm.ptr[h].trigger_down = false;
			if( h == VR_HAND_RIGHT )
				vrm.hold_fire = false; // the fire trigger is let go
		}
		else if( trigger > VR_MENU_PRESS && !vrm.ptr[h].trigger_down )
		{
			vrm.ptr[h].trigger_down = true;
			hand_press[h] = true;
		}
	}

	if( vrm.open && !( vrm.main ? VR_MainMenuAvailable( ) : VR_MenuAvailable( )))
	{
		if( vrm.main )
			VR_MainMenuSetOpen( false, false );
		else VR_MenuSetOpen( false, false );
	}

	// the main menu opens by itself over its scene
	if( !vrm.open && now >= vrm.launch_until && VR_MainMenuAvailable( ))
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

	// both hands point; a beam fades in as its hand turns toward the panel
	for( h = 0; h < 2; h++ )
	{
		float target, rate;

		VR_MenuPointer( h );
		target = vrm.ptr[h].beam_valid ? vrm.ptr[h].aim : 0.0f;
		rate = dt / ( target > vrm.ptr[h].beam_alpha ? VR_BEAM_FADE_IN : VR_BEAM_FADE_OUT );
		if( target > vrm.ptr[h].beam_alpha )
			vrm.ptr[h].beam_alpha = Q_min( target, vrm.ptr[h].beam_alpha + rate );
		else vrm.ptr[h].beam_alpha = Q_max( target, vrm.ptr[h].beam_alpha - rate );
	}

	// one hand points and clicks at a time: a trigger pulled on the panel
	// hands it over, and so does the pointing hand leaving the panel while
	// the other one is on it
	for( h = 0; h < 2; h++ )
	{
		if( hand_press[h] && vrm.ptr[h].on && h != vrm.hand )
		{
			vrm.hand = h;
			vrm.pressed = -1;
		}
	}
	if( !vrm.ptr[vrm.hand].on && vrm.ptr[!vrm.hand].on )
	{
		vrm.hand = !vrm.hand;
		vrm.pressed = -1;
	}
	press = hand_press[vrm.hand];
	release = hand_release[vrm.hand];

	vrm.cursor_valid = vrm.ptr[vrm.hand].on;
	vrm.cursor_x = vrm.ptr[vrm.hand].x;
	vrm.cursor_y = vrm.ptr[vrm.hand].y;

	{
		int part = 0;
		int hover = vrm.cursor_valid ? VR_MenuHitItem( vrm.cursor_x, vrm.cursor_y, &part ) : -1;

		vrm.hover_part = part;
		if( hover != vrm.hover )
		{
			if( vrm.hover >= 0 && vrm.hover < VR_MENU_MAX_ITEMS )
				vrm.unfocus_time[vrm.hover] = now;
			vrm.hover = hover;
			vrm.hover_time = now;
			if( hover >= 0 )
			{
				VR_MenuSound( VR_SND_MOVE );
				VR_HapticPlay( vrm.hand, VR_HAP_HOVER, 1.0f );
				Con_Reportf( "VR: menu pointing at %s\n", vr_menu_pages[vrm.page].items[hover].label );
			}
		}
	}

	// like Half-Life's menu, a button goes down with the trigger (its
	// pressed picture) and clicks when the trigger comes up on it
	if( press && vrm.hover >= 0 )
	{
		vrm.pressed = vrm.hover;
		vrm.pressed_part = vrm.hover_part;
		VR_HapticPlay( vrm.hand, VR_HAP_PRESS, 1.0f );
	}
	if( release )
	{
		click = vrm.pressed >= 0 && vrm.pressed == vrm.hover && vrm.pressed_part == vrm.hover_part;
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

		// settings have their own step and end sounds, No saved games buzzes
		if( item->action == VR_MA_NONE )
			VR_MenuSound( VR_SND_DENY );
		else if( item->action != VR_MA_OPTION )
			VR_MenuSound( VR_SND_SELECT );
		VR_HapticPlay( vrm.hand, VR_HAP_CLICK, 1.0f );
		Con_Reportf( "VR: menu: %s\n", item->label );
		VR_MenuActivate( index, vrm.hover_part, item->action );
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
// ... tinted r g b instead of the HUD colour
static void VR_MenuPicRectTint( const vr_menu_pic_t *pic, float u0, float u1, float v0, float v1, float x, float y, float w, float h, int r, int g, int b, int brightness )
{
	int tex, fw = 0, fh = 0;
	float left, right, top, bottom;

	if( !pic->sprite || brightness <= 0 || !( tex = R_GetSpriteTexture( pic->sprite, 0 )))
		return;

	brightness = bound( 0, (int)( brightness * vrm.fade ), 255 );

	R_GetSpriteParms( &fw, &fh, NULL, 0, pic->sprite );
	if( fw <= 0 || fh <= 0 )
		return;

	left = pic->x + pic->w * u0;
	right = pic->x + pic->w * u1;
	top = pic->y + pic->h * v0;
	bottom = pic->y + pic->h * v1;
	ref.dllFuncs.GL_SetRenderMode( kRenderTransAdd );
	ref.dllFuncs.Color4ub( r * brightness / 255, g * brightness / 255, b * brightness / 255, 255 );
	ref.dllFuncs.R_DrawStretchPic( vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy, w * vrm.sx, h * vrm.sy,
		left / fw, top / fh, right / fw, bottom / fh, tex );
}

static void VR_MenuPicRect( const vr_menu_pic_t *pic, float u0, float u1, float v0, float v1, float x, float y, float w, float h, int brightness )
{
	VR_MenuPicRectTint( pic, u0, u1, v0, v1, x, y, w, h, VR_MENU_R, VR_MENU_G, VR_MENU_B, brightness );
}

/*
VR_MenuBackground

The panel itself, styled like the buttons (a translucent fill lined with
the HUD weapon icons' scanlines, additive over the dark backdrop) but in a
deeper, dimmer yellow, so the HUD-orange buttons stand out on it, like
Half-Life: Alyx's menu panels. The scanline strip is tiled down the panel
at its button size, so the lines keep the buttons' spacing. It doesn't
fade in with the page: the panel stays put while pages change.
*/
static void VR_MenuBackground( void )
{
	float fade = vrm.fade;
	int y;

	vrm.fade = 1.0f;
	ref.dllFuncs.FillRGBA( kRenderTransAdd, vrm.ox, vrm.oy, VR_MENU_WIDTH * vrm.sx, VR_MENU_HEIGHT * vrm.sy,
		VR_MENU_BG_R, VR_MENU_BG_G, VR_MENU_BG_B, VR_MENU_BG_FILL );
	for( y = 0; y < VR_MENU_HEIGHT; y += VR_MENU_BOX_H )
	{
		int h = Q_min( VR_MENU_BOX_H, VR_MENU_HEIGHT - y );

		VR_MenuPicRectTint( &vrm.scanlines, 0.0f, 1.0f, 0.0f, (float)h / VR_MENU_BOX_H, 0, y, VR_MENU_WIDTH, h,
			VR_MENU_BG_R, VR_MENU_BG_G, VR_MENU_BG_B, VR_MENU_BG_LINES );
	}

	// a thin edge around it, like a bucket's outline
	ref.dllFuncs.FillRGBA( kRenderTransAdd, vrm.ox, vrm.oy, VR_MENU_WIDTH * vrm.sx, 2 * vrm.sy, VR_MENU_BG_R, VR_MENU_BG_G, VR_MENU_BG_B, VR_MENU_BG_EDGE );
	ref.dllFuncs.FillRGBA( kRenderTransAdd, vrm.ox, vrm.oy + ( VR_MENU_HEIGHT - 2 ) * vrm.sy, VR_MENU_WIDTH * vrm.sx, 2 * vrm.sy, VR_MENU_BG_R, VR_MENU_BG_G, VR_MENU_BG_B, VR_MENU_BG_EDGE );
	ref.dllFuncs.FillRGBA( kRenderTransAdd, vrm.ox, vrm.oy + 2 * vrm.sy, 2 * vrm.sx, ( VR_MENU_HEIGHT - 4 ) * vrm.sy, VR_MENU_BG_R, VR_MENU_BG_G, VR_MENU_BG_B, VR_MENU_BG_EDGE );
	ref.dllFuncs.FillRGBA( kRenderTransAdd, vrm.ox + ( VR_MENU_WIDTH - 2 ) * vrm.sx, vrm.oy + 2 * vrm.sy, 2 * vrm.sx, ( VR_MENU_HEIGHT - 4 ) * vrm.sy, VR_MENU_BG_R, VR_MENU_BG_G, VR_MENU_BG_B, VR_MENU_BG_EDGE );
	vrm.fade = fade;
}

static void VR_MenuPicPart( const vr_menu_pic_t *pic, float u0, float u1, float x, float y, float w, float h, int brightness )
{
	VR_MenuPicRect( pic, u0, u1, 0.0f, 1.0f, x, y, w, h, brightness );
}

// a whole texture, tinted with the HUD colour, additive
static void VR_MenuTex( int tex, float x, float y, float w, float h, int brightness )
{
	if( !tex || brightness <= 0 )
		return;

	brightness = bound( 0, (int)( brightness * vrm.fade ), 255 );
	ref.dllFuncs.GL_SetRenderMode( kRenderTransAdd );
	ref.dllFuncs.Color4ub( VR_MENU_R * brightness / 255, VR_MENU_G * brightness / 255, VR_MENU_B * brightness / 255, 255 );
	ref.dllFuncs.R_DrawStretchPic( vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy, w * vrm.sx, h * vrm.sy, 0.0f, 0.0f, 1.0f, 1.0f, tex );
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

		// rows are bright behind it: a fainter halo there (like a setting's name)
		int halo = vr_menu_pages[vrm.page].rows ? 36 : 64;

		VR_MenuGlowText( item->label, x, y - line / 2, 2, pressed ? 160 : hover ? 255 : 192, decay * ( pressed ? halo / 2 : halo ) / VR_MENU_GLOW );
	}
}

/*
VR_MenuOptionRow

A setting: its name in the HUD font on the left (glowing like the labels),
its value between the original menu's arrows on the right; the arrow
pointed at shows its flyover picture, the one held down its pressed one.
*/
static void VR_MenuOptionRow( const vr_menu_item_t *item, int i, float y, int h, double now )
{
	qboolean hover = i == vrm.hover;
	int glow = ( hover ? 255 : VR_MenuDecay( i, now )) * 36 / 255; // dimmer than a label's: the row is bright behind it
	int line = VR_MenuLineHeight( 2 );
	float ty = y + ( h - line ) * 0.5f;
	float left = VR_MENU_BOX_X + VR_MENU_BOX_W - VR_MENU_VALUE_W;
	float right = VR_MENU_BOX_X + VR_MENU_BOX_W - 16 - VR_MENU_ARROW;
	float ay = y + ( h - VR_MENU_ARROW ) * 0.5f;
	char value[64];
	int side;

	VR_MenuGlowText( item->label, VR_MENU_BOX_X + VR_MENU_TEXT_PAD, ty, 2, hover ? 255 : 192, glow );

	for( side = 0; side < 2; side++ )
	{
		int part = side ? 1 : -1, state = 0;

		if( hover && vrm.hover_part == part )
			state = vrm.pressed == i && vrm.pressed_part == part ? 2 : 1;
		VR_MenuTex( vrm.arrows[side][state], side ? right : left, ay, VR_MENU_ARROW, VR_MENU_ARROW, state ? 255 : 192 );
	}

	VR_OptionText( item->option, value, sizeof( value ));
	VR_MenuText( value, -1, ( left + VR_MENU_ARROW + right ) * 0.5f - VR_MenuTextWidth( value, -1, 2 ) * 0.5f, ty, 2, hover ? 255 : 216 );
}

/*
VR_MenuTitle

The page's title. A page opened from a button has that button's label
as its title, which flies up from the button over VR_MENU_FADE_TIME
(back down when going back, over the page before), like the banner of
Half-Life's menu; other pages have their name in the HUD font.
*/
static void VR_MenuBannerAt( int button, float frac, float item_y )
{
	float x0 = VR_MENU_BOX_X + VR_MENU_TEXT_PAD, y0 = item_y - VR_BTN_H * VR_MENU_LABEL_SCALE / 2;
	float x1 = VR_MENU_TITLE_X, y1 = VR_MENU_TITLE_Y - 10;
	float x = x0 + ( x1 - x0 ) * frac;
	float y = y0 + ( y1 - y0 ) * frac;
	float scale = VR_MENU_LABEL_SCALE + ( VR_MENU_BANNER_SCALE - VR_MENU_LABEL_SCALE ) * frac;
	float fade = vrm.fade;

	// the flying title isn't part of the page fading in under it
	vrm.fade = 1.0f;
	VR_MenuButtonPic( button, VR_BTN_GLOW, x, y, scale, 255 );
	VR_MenuButtonPic( button, VR_BTN_NORMAL, x, y, scale, 255 );
	vrm.fade = fade;
}

static qboolean VR_MenuHasButton( int button )
{
	return vrm.buttons_tex && button >= 0 && button < vrm.buttons_count;
}

static void VR_MenuTitle( const vr_menu_page_t *page, double now )
{
	float frac = bound( 0.0f, (float)(( now - vrm.banner_time ) / VR_MENU_FADE_TIME ), 1.0f );
	float item_y = VR_MenuItemY( vrm.banner_page, vrm.banner_item ) + VR_MenuRowH( vrm.banner_page ) * 0.5f;
	qboolean flying = vrm.banner_dir != 0 && frac < 1.0f && VR_MenuHasButton( vrm.banner_button );
	int own = vrm.stack[vrm.depth].button;

	// on its way up: it becomes this page's title
	if( flying && vrm.banner_dir == 1 )
	{
		VR_MenuBannerAt( vrm.banner_button, frac, item_y );
		return;
	}

	// the page's own title: the label of the button that opened it, or its name
	if( VR_MenuHasButton( own ))
		VR_MenuBannerAt( own, 1.0f, item_y );
	else VR_MenuGlowText( page->title, VR_MENU_TITLE_X, VR_MENU_TITLE_Y, 3, 255, 48 );

	// going back: the title of the page left, on its way down to its button
	if( flying && vrm.banner_dir == -1 )
		VR_MenuBannerAt( vrm.banner_button, 1.0f - frac, item_y );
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
	int i, line = VR_MenuLineHeight( 2 ), h = VR_MenuRowH( vrm.page );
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

	VR_MenuBackground( );
	VR_MenuTitle( page, now );

	for( i = 0; i < page->count; i++ )
	{
		const vr_menu_item_t *item = &page->items[i];
		qboolean hover = i == vrm.hover;
		int y = VR_MenuItemY( vrm.page, i );
		// how lit the box is: snapping in when pointed at, the glow's
		// fade-out after the pointer left
		float lit = hover ? hover_in : VR_MenuDecay( i, now ) / 255.0f;

		// the box: a weapon bucket's translucent fill (dimmer than the
		// label's glow, which would wash out over it), lined like the
		// HUD's weapon icons; the lines are faint in the picture, so a
		// lit box gets them twice (additive)
		// (shorter rows get the top of the lines, not squeezed ones)
		VR_MenuFill( VR_MENU_BOX_X, y, VR_MENU_BOX_W, h, 28 + (int)( 12 * lit ));
		VR_MenuPicRect( &vrm.scanlines, 0.0f, 1.0f, 0.0f, (float)h / VR_MENU_BOX_H, VR_MENU_BOX_X, y, VR_MENU_BOX_W, h, 255 );
		VR_MenuPicRect( &vrm.scanlines, 0.0f, 1.0f, 0.0f, (float)h / VR_MENU_BOX_H, VR_MENU_BOX_X, y, VR_MENU_BOX_W, h, (int)( 255 * lit ));

		// the selected weapon's frame: its left and right halves (the
		// corner brackets) at the box's ends, starting out a little bigger
		if( hover )
		{
			float grow = VR_MENU_FRAME_GROW * ( 1.0f - hover_in ) * ( 1.0f - hover_in );
			float half = h * 340.0f / 90.0f * 0.5f; // the frame's own aspect
			float fy = y - grow, fh = h + 2.0f * grow;
			int b = (int)( 255 * hover_in );

			VR_MenuPicPart( &vrm.selection, 0.0f, 0.5f, VR_MENU_BOX_X - grow, fy, half, fh, b );
			VR_MenuPicPart( &vrm.selection, 0.5f, 1.0f, VR_MENU_BOX_X + VR_MENU_BOX_W + grow - half, fy, half, fh, b );

			// the HUD's divider between the box and its description
			VR_MenuPic( &vrm.divider, VR_MENU_DIVIDER_X, y + ( h - Q_min( h, 80 )) * 0.5f, 4, Q_min( h, 80 ), b );
		}

		if( item->option )
			VR_MenuOptionRow( item, i, y, h, now );
		else VR_MenuLabel( item, i, VR_MENU_BOX_X + VR_MENU_TEXT_PAD, y + h * 0.5f, now );

		// a save's date, so saves of the same chapter tell apart
		if( vrm.page == VR_PAGE_LOAD || vrm.page == VR_PAGE_SAVE )
		{
			const char *date = vrm.page == VR_PAGE_LOAD ? vr_load_list.date[i] : vr_save_list.date[i];

			if( date[0] )
				VR_MenuText( date, -1, VR_MENU_BOX_X + VR_MENU_BOX_W - VR_MENU_TEXT_PAD - VR_MenuTextWidth( date, -1, 2 ),
					y + ( h - line ) * 0.5f, 2, hover ? 255 : 160 );
		}
	}

	if( vrm.hover >= 0 )
	{
		int help_y = VR_MenuItemY( vrm.page, vrm.hover ) + ( h - line ) / 2;
		int shot = 0;

		// a save's picture, like Half-Life: Alyx's save list: in a frame
		// right of the list, fading in with the description, which goes
		// under it
		if( vrm.page == VR_PAGE_LOAD )
			shot = vr_load_list.shot[vrm.hover];
		else if( vrm.page == VR_PAGE_SAVE )
			shot = vr_save_list.shot[vrm.hover];
		else if( vrm.page == VR_PAGE_OVERWRITE )
			shot = vr_save_chosen_shot;
		if( shot )
		{
			float x = VR_MENU_HELP_X, y = VR_MENU_ITEMS_Y;
			int b = (int)( 255 * hover_in * vrm.fade );

			// opaque, so the world doesn't show through it (it brightens
			// up from black as it fades in): its colour replaces what's
			// there, then the panel's alpha there is filled to 1
			ref.dllFuncs.GL_SetRenderMode( kRenderNormal );
			ref.dllFuncs.Color4ub( b, b, b, 255 );
			ref.dllFuncs.R_DrawStretchPic( vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy, VR_MENU_SHOT_W * vrm.sx, VR_MENU_SHOT_H * vrm.sy, 0.0f, 0.0f, 1.0f, 1.0f, shot );
			if( VR_MenuAlphaOnly( true ))
			{
				ref.dllFuncs.FillRGBA( kRenderTransTexture, vrm.ox + x * vrm.sx, vrm.oy + y * vrm.sy, VR_MENU_SHOT_W * vrm.sx, VR_MENU_SHOT_H * vrm.sy, 0, 0, 0, 255 );
				VR_MenuAlphaOnly( false );
			}
			VR_MenuFill( x - 4, y - 4, VR_MENU_SHOT_W + 8, 2, 160 );
			VR_MenuFill( x - 4, y + VR_MENU_SHOT_H + 2, VR_MENU_SHOT_W + 8, 2, 160 );
			VR_MenuFill( x - 4, y - 2, 2, VR_MENU_SHOT_H + 4, 160 );
			VR_MenuFill( x + VR_MENU_SHOT_W + 2, y - 2, 2, VR_MENU_SHOT_H + 4, 160 );
			help_y = VR_MENU_ITEMS_Y + VR_MENU_SHOT_H + 24;
		}

		VR_MenuWrapped( page->items[vrm.hover].help, VR_MENU_HELP_X, help_y,
			VR_MENU_HELP_W, 2, 192, (int)(( now - vrm.hover_time ) * VR_MENU_SCAN_RATE ) + 1 );
	}

	// the pointer: a small cross like the HUD's crosshair, never faded
	vrm.fade = 1.0f;
	// a cross where each hand points, the pointing hand's brighter
	{
		int h;

		for( h = 0; h < 2; h++ )
		{
			int a = h == vrm.hand ? 255 : 110;

			if( !vrm.ptr[h].on )
				continue;
			VR_MenuFill( vrm.ptr[h].x - 9, vrm.ptr[h].y - 2, 18, 4, a );
			VR_MenuFill( vrm.ptr[h].x - 2, vrm.ptr[h].y - 9, 4, 18, a );
		}
	}
}

/*
VR_MenuDrawMessage

Lines of text centered in a vw x vh viewport, in the menu's font and
colour, the first one bigger and glowing like a title. The waiting screen
on the desktop window when there's no headset.
*/
void VR_MenuDrawMessage( int vw, int vh, const char *const *lines, int count )
{
	float fit, y;
	int i, total = 0;

	if( vw <= 0 || vh <= 0 || count <= 0 )
		return;

	// panel pixels onto the viewport, like VR_MenuDraw
	fit = Q_min( (float)vw / VR_MENU_WIDTH, (float)vh / VR_MENU_HEIGHT );
	vrm.sx = fit * refState.width / vw;
	vrm.sy = fit * refState.height / vh;
	vrm.ox = ( vw - VR_MENU_WIDTH * fit ) * 0.5f * refState.width / vw;
	vrm.oy = ( vh - VR_MENU_HEIGHT * fit ) * 0.5f * refState.height / vh;
	vrm.fade = 1.0f;

	for( i = 0; i < count; i++ )
		total += VR_MenuLineHeight( i ? 2 : 3 ) * ( i ? 3 : 4 ) / 2;

	y = ( VR_MENU_HEIGHT - total ) * 0.5f;
	for( i = 0; i < count; i++ )
	{
		int scale = i ? 2 : 3;
		float x = ( VR_MENU_WIDTH - VR_MenuTextWidth( lines[i], -1, scale )) * 0.5f;

		if( i )
			VR_MenuText( lines[i], -1, x, y, scale, 220 );
		else VR_MenuGlowText( lines[i], x, y, scale, 255, 60 );
		y += VR_MenuLineHeight( scale ) * ( i ? 3 : 4 ) / 2;
	}
}

/*
Notices (vr_notify.c): a box like the menu's buttons (the bucket fill,
the HUD icons' scanlines, a thin outline) just big enough for the text,
in the middle of the notice's image, the text scanning out in it like a
button's description. Everything fades with the notice.
*/
#define VR_NOTICE_SCALE  2   // the text's size, like the menu's descriptions
#define VR_NOTICE_MAXW   960 // pixels of text a line holds at most
#define VR_NOTICE_PAD_X  28
#define VR_NOTICE_PAD_Y  20

// how many lines the text wraps into, and how wide the widest is: the
// same breaks as VR_MenuWrapped
static int VR_MenuWrapMeasure( const char *s, int maxw, int scale, int *widest )
{
	int lines = 0;

	*widest = 0;
	while( *s )
	{
		int len = 0, fit = 0;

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

		*widest = Q_max( *widest, VR_MenuTextWidth( s, fit, scale ));
		lines++;
		s += len;
	}
	return lines;
}

qboolean VR_MenuNoticeBox( const char *text, int box[4] )
{
	int widest, lines, line = VR_MenuLineHeight( VR_NOTICE_SCALE ) + 4 * VR_NOTICE_SCALE;

	if( !cls.creditsFont.valid || !text[0] )
		return false;

	lines = VR_MenuWrapMeasure( text, VR_NOTICE_MAXW, VR_NOTICE_SCALE, &widest );
	box[2] = widest + 2 * VR_NOTICE_PAD_X;
	box[3] = Q_min( lines * line - 4 * VR_NOTICE_SCALE + 2 * VR_NOTICE_PAD_Y, VR_NOTICE_HEIGHT );
	box[0] = ( VR_NOTICE_WIDTH - box[2] ) / 2;
	box[1] = ( VR_NOTICE_HEIGHT - box[3] ) / 2;
	return true;
}

void VR_MenuDrawNotice( int vw, int vh, const char *text, int letters, float alpha )
{
	int box[4], y;
	float fit;

	if( vw <= 0 || vh <= 0 || alpha <= 0.0f || !VR_MenuNoticeBox( text, box ))
		return;

	// notice pixels onto the viewport, like VR_MenuDraw
	fit = Q_min( (float)vw / VR_NOTICE_WIDTH, (float)vh / VR_NOTICE_HEIGHT );
	vrm.sx = fit * refState.width / vw;
	vrm.sy = fit * refState.height / vh;
	vrm.ox = ( vw - VR_NOTICE_WIDTH * fit ) * 0.5f * refState.width / vw;
	vrm.oy = ( vh - VR_NOTICE_HEIGHT * fit ) * 0.5f * refState.height / vh;
	vrm.fade = alpha;

	// a lit button's fill and scanlines (tiled at the buttons' height, so
	// the lines keep their spacing), and an outline like the panel's
	VR_MenuFill( box[0], box[1], box[2], box[3], 40 );
	for( y = 0; y < box[3]; y += VR_MENU_BOX_H )
	{
		int h = Q_min( VR_MENU_BOX_H, box[3] - y );

		VR_MenuPicRect( &vrm.scanlines, 0.0f, 1.0f, 0.0f, (float)h / VR_MENU_BOX_H, box[0], box[1] + y, box[2], h, 255 );
	}
	VR_MenuFill( box[0], box[1], box[2], 2, 160 );
	VR_MenuFill( box[0], box[1] + box[3] - 2, box[2], 2, 160 );
	VR_MenuFill( box[0], box[1] + 2, 2, box[3] - 4, 160 );
	VR_MenuFill( box[0] + box[2] - 2, box[1] + 2, 2, box[3] - 4, 160 );

	VR_MenuWrapped( text, box[0] + VR_NOTICE_PAD_X, box[1] + VR_NOTICE_PAD_Y, VR_NOTICE_MAXW, VR_NOTICE_SCALE, 230, letters );
	vrm.fade = 1.0f;
}

void VR_MenuInfo( void )
{
	Con_Printf( "VR: main menu %s, scene %s%s\n",
		VR_MainMenuOpen( ) ? "open" : VR_MainMenuAvailable( ) ? "closed" : "not available here",
		vr_mainmenu_scene.string, cl.background ? " (background map running)" : "" );
	Con_Printf( "VR: menu scene blocks: %s\n", vr_mainmenu_block.string[0] ? vr_mainmenu_block.string : "nothing" );
	Con_Printf( "VR: %s menu %s%s, page %s (level %d), pointing at %s%s, cursor %s %.0f %.0f, dim %.2f%s\n",
		vrm.main ? "main" : "pause", vrm.open ? "open" : "closed", ( vrm.main || VR_MenuAvailable( )) ? "" : " (not available here)",
		vr_menu_pages[vrm.page].title, vrm.depth,
		vrm.hover >= 0 ? vr_menu_pages[vrm.page].items[vrm.hover].label : "nothing",
		vrm.hover_part < 0 ? " (left arrow)" : vrm.hover_part > 0 ? " (right arrow)" : "",
		vrm.cursor_valid ? "on the panel at" : "off the panel, last", vrm.cursor_x, vrm.cursor_y, VR_MenuDim( ),
		vrm.hold_fire ? ", holding fire until the trigger is let go" : "" );
	if( vrm.open )
		Con_Printf( "VR: menu panel at %.2f %.2f %.2f (play space, m), facing yaw %.0f (0 = the play space's forward)\n",
			vrm.pose.position.x, vrm.pose.position.y, vrm.pose.position.z,
			RAD2DEG( 2.0f * atan2f( vrm.pose.orientation.y, vrm.pose.orientation.w )));
	if( vrm.open )
		Con_Printf( "VR: the %s hand points and clicks\n", vrm.hand == VR_HAND_LEFT ? "left" : "right" );
	{
		int h;

		for( h = 0; h < 2; h++ )
		{
			const char *name = h == VR_HAND_LEFT ? "left" : "right";
			XrVector3f a = vrm.ptr[h].beam_start, b = vrm.ptr[h].beam_end;

			if( vrm.open && vrm.ptr[h].beam_valid )
				Con_Printf( "VR: %s laser beam from %.2f %.2f %.2f to %.2f %.2f %.2f (play space, m), %.2f m long, %s, aim %.2f, alpha %.2f\n",
					name, a.x, a.y, a.z, b.x, b.y, b.z,
					sqrtf(( b.x - a.x ) * ( b.x - a.x ) + ( b.y - a.y ) * ( b.y - a.y ) + ( b.z - a.z ) * ( b.z - a.z )),
					vrm.ptr[h].beam_hit ? "ends on the panel" : "misses the panel", vrm.ptr[h].aim, vrm.ptr[h].beam_alpha );
			else Con_Printf( "VR: no %s laser beam\n", name );
		}
	}
	Con_Printf( "VR: menu art: selection frame %s, divider %s, scanlines %s, arrows %s, buttons %s (%d)\n",
		vrm.selection.sprite ? vrm.selection.sprite->name : "missing",
		vrm.divider.sprite ? vrm.divider.sprite->name : "missing",
		vrm.scanlines.sprite ? vrm.scanlines.sprite->name : "missing",
		vrm.arrows[0][0] && vrm.arrows[1][0] ? "found" : "missing",
		vrm.buttons_tex ? VR_MENU_BUTTONS_PIC : "missing, labels in the HUD font", vrm.buttons_count );
	if( vrm.open )
		Con_Printf( "VR: menu effects: page fade %.2f, pressed %s, title %s\n",
			bound( 0.0f, (float)(( Platform_DoubleTime( ) - vrm.page_time ) / VR_MENU_FADE_TIME ), 1.0f ),
			vrm.pressed >= 0 ? vr_menu_pages[vrm.page].items[vrm.pressed].label : "nothing",
			VR_MenuHasButton( vrm.stack[vrm.depth].button ) ? "the label of the button that opened it" : "the page's name" );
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
	Cmd_AddCommand( "vr_debug_menuclick", VR_DebugMenuClick_f, "developer: click the VR menu once, as if the pointing hand's trigger was pulled" );
}

#endif // XASH_OPENXR
