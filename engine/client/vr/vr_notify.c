/*
vr_notify.c - Half-Life: Convergence: floating notifications and VR tutorials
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

// Small notices floating low in front of the player ("Game saved", the
// hazard course's tips), in the menu's look: a yellow box with the text
// scanning out in it. The game shows these as HUD text messages from
// titles.txt (the HudText user message: env_message in the maps, the
// engine's own GAMESAVED), which the headset never sees and which talk
// about keys. Every message with a row below is shown as a notice instead,
// in VR words, and the HUD's own text is held back (VR_HudText).
//
// A notice stays up long enough to read (VR_NOTICE_READ_* from its
// length), then fades out, longer tips more slowly. More notices queue up
// behind it. They only count down while they're shown: the pause menu,
// the main menu and loading hide them (they share the menu's quad
// swapchain, see VR_DrawNoticePanel in vr_openxr.c, which also places
// them: low ahead, following where the head turns).
//
// The text can name the controller's buttons with {use}, {jump}, {reload},
// {next} and {alt} (VR_InputName, from the controller in use).

static CVAR_DEFINE_AUTO( vr_notices, "1", FCVAR_ARCHIVE, "small floating notices in VR (game saved, tutorial tips); 0 = none" );
static CVAR_DEFINE_AUTO( vr_tutorials, "1", FCVAR_ARCHIVE, "the hazard course's tips are shown as VR notices with the controller's buttons; 0 = none" );

#define VR_NOTICE_QUEUE     4
#define VR_NOTICE_FADE_IN   0.25f // seconds
#define VR_NOTICE_READ_BASE 1.5f  // seconds up at least, before fading
#define VR_NOTICE_READ_RATE 0.055f // ... and this long per letter (about 18 a second, slow reading)
#define VR_NOTICE_READ_MAX  15.0f
#define VR_NOTICE_FADE_BASE 0.5f  // fade-out seconds, and per letter: a long tip fades out slower
#define VR_NOTICE_FADE_RATE 0.004f
#define VR_NOTICE_FADE_MAX  1.5f

enum
{
	VR_NC_NONE = 0,
	VR_NC_TUTORIAL,     // a hazard course tip (vr_tutorials)
};

typedef struct
{
	const char *key;  // the titles.txt message's name
	int         kind; // VR_NC_*
	const char *text; // what VR shows instead, {tokens} for buttons
	const char *alt;  // instead of text when the matching setting is off (NULL: always text)
	int         setting; // which setting picks alt, VR_NS_*
} vr_notice_def_t;

enum
{
	VR_NS_NONE = 0,
	VR_NS_MANUALRELOAD, // vr_manualreload
	VR_NS_AUTOCROUCH,   // vr_autocrouch
	VR_NS_LADDERS,      // vr_ladders (vr_climb.c)
};

// The hazard course's tips (t0a0 to t0a0d: env_message), in VR words.
// Using things goes where the right hand points.
static const vr_notice_def_t vr_notice_defs[] =
{
	{ "GAMESAVED", VR_NC_NONE, "Game saved" },
	{ "HZMOVE", VR_NC_TUTORIAL, "Push the left stick to walk. The right stick turns, or just turn your body." },
	{ "HZBUTTON1", VR_NC_TUTORIAL, "Point your right hand at a button and press {use} to push it." },
	{ "HZBUTTON2", VR_NC_TUTORIAL, "Point your right hand at a button and press {use} to push it." },
	{ "HZJUMP", VR_NC_TUTORIAL, "Run with the left stick and press {jump} to jump." },
	{ "HZDUCK", VR_NC_TUTORIAL, "Crouch down for real, or flick the right stick down to crouch and up to stand. Move while crouched to sneak." },
	{ "HZCOMBO", VR_NC_TUTORIAL, "Run, jump with {jump}, crouch under the pipes, and jump again." },
	{ "HZDUCKJUMP", VR_NC_TUTORIAL, "Run and press {jump}: your legs tuck up in the air on their own, for high ledges.",
		"Run, press {jump}, then crouch in the air (crouch down, or flick the right stick down) to tuck your legs up.", VR_NS_AUTOCROUCH },
	{ "HZLADDER", VR_NC_TUTORIAL, "Reach for a rung and squeeze grip to hold on, then pull yourself up hand over hand. Climb over the top, or let go beside a ledge to step onto it.",
		"Walk into a ladder and push the left stick forward to climb up, back to climb down.", VR_NS_LADDERS },
	{ "HZLJUMP", VR_NC_TUTORIAL, "While running forward, press {jump} twice quickly to make a long jump." },
	{ "HZLMOD", VR_NC_TUTORIAL, "Be sure you picked up the long jump module at the start of the obstacle." },
	{ "HZMEDKIT", VR_NC_TUTORIAL, "Point at the health charger and hold {use} until your health is 100 or the charger is empty." },
	{ "HZMOMENT", VR_NC_TUTORIAL, "Point at wheels and dials and hold {use} to turn them. Hold it until the bridge is in place." },
	{ "HZPUSH", VR_NC_TUTORIAL, "Walk into a box and keep pushing the left stick to push it." },
	{ "HZPULL", VR_NC_TUTORIAL, "Point at the box, hold {use} and pull the left stick back to drag it." },
	{ "HZCROWBAR", VR_NC_TUTORIAL, "Walk up to the crowbar to pick it up, then pull the right trigger to break things." },
	{ "HZLITEON", VR_NC_TUTORIAL, "Raise your left hand beside your head and pull its trigger to turn the flashlight on." },
	{ "HZLITEOFF", VR_NC_TUTORIAL, "Do it again, left hand beside your head and trigger, to turn the flashlight off." },
	{ "HZWEAPON", VR_NC_TUTORIAL, "Walk up to a weapon to pick it up. Tap {next} to holster or draw, hold to choose." },
	{ "HZFIREWEAP", VR_NC_TUTORIAL, "The right trigger fires; for the alternate attack, {alt}. To reload, {reload} drops the magazine: reach over your shoulder, squeeze the left grip to take a new one and put it into the gun.",
		"The right trigger fires; for the alternate attack, {alt}. {reload} reloads, or reach over your shoulder, squeeze the left grip for ammo and put it into the gun.", VR_NS_MANUALRELOAD },
	{ "HZARMOR", VR_NC_TUTORIAL, "Point at the charger and hold {use} until your suit is charged or the charger is empty." },
	{ "HZSWIM", VR_NC_TUTORIAL, "Push the left stick to swim. If you start losing health, find air and wait there until it comes back." },
	{ "HZDAMAGE", VR_NC_TUTORIAL, "Some kinds of damage show on your suit's display, and red flashes tell where hits come from." },
	{ "HZHAZARD", VR_NC_TUTORIAL, "Radiation sets off your suit's Geiger counter." },
	{ "HZSCIENTIST", VR_NC_TUTORIAL, "Point at a scientist and press {use} to get health from him." },
	{ "HZBARNEY", VR_NC_TUTORIAL, "Point at the guard and press {use} to get his help. Walk to the door and he opens it for you." },
	{ "HZTRAIN", VR_NC_TUTORIAL, "Point at the train's controls and press {use} to take them. The left stick speeds up and slows down. {use} again lets go." },
	{ "HZDONE", VR_NC_TUTORIAL, "Congratulations! You have completed the Black Mesa Hazard Course. Come back any time." },
};

typedef struct
{
	const vr_notice_def_t *def; // NULL: shown with vr_notify's own text
	char  text[VR_NOTICE_TEXT];
	int   letters;
	float hold;    // seconds before it starts fading, from when it shows
	float fadeout; // seconds the fade takes
} vr_notice_t;

static struct
{
	vr_notice_t queue[VR_NOTICE_QUEUE]; // [0] is the one up
	int         count;
	float       age; // seconds queue[0] has been shown
	double      last; // when VR_NoticeUpdate last ran, 0 while hidden
} vrn;

static const vr_notice_def_t *VR_FindNotice( const char *key )
{
	int i;

	for( i = 0; i < ARRAYSIZE( vr_notice_defs ); i++ )
	{
		if( !Q_stricmp( vr_notice_defs[i].key, key ))
			return &vr_notice_defs[i];
	}
	return NULL;
}

// the text with its {tokens} replaced by the controller's button names
static void VR_NoticeExpand( const char *src, char *out, size_t size )
{
	size_t n = 0;

	while( *src && n + 1 < size )
	{
		const char *end;

		if( *src == '{' && ( end = Q_strchr( src, '}' )) != NULL && end - src < 32 )
		{
			char token[32];
			const char *name;

			size_t start = n, k = n;

			Q_strncpy( token, src + 1, Q_min( sizeof( token ), (size_t)( end - src )));
			name = VR_InputName( token );
			while( *name && n + 1 < size )
				out[n++] = *name++;

			// a sentence starting with a button name: capital letter
			while( k > 0 && out[k - 1] == ' ' )
				k--;
			if( n > start && ( k == 0 || out[k - 1] == '.' || out[k - 1] == '!' || out[k - 1] == '?' ))
				out[start] = Q_toupper( out[start] );
			src = end + 1;
			continue;
		}
		out[n++] = *src++;
	}
	out[n] = 0;
}

static void VR_NoticeAdd( const vr_notice_def_t *def, const char *text )
{
	vr_notice_t *n;
	int i;

	// the same one again: if it's up, it starts over (without fading in
	// again); if it's waiting, it stays where it is
	for( i = 0; i < vrn.count; i++ )
	{
		if( def ? vrn.queue[i].def == def : !Q_strcmp( vrn.queue[i].text, text ))
		{
			if( i == 0 )
				vrn.age = Q_min( vrn.age, VR_NOTICE_FADE_IN );
			return;
		}
	}

	// full: the oldest waiting one makes room
	if( vrn.count == VR_NOTICE_QUEUE )
	{
		memmove( &vrn.queue[1], &vrn.queue[2], sizeof( vrn.queue[0] ) * ( VR_NOTICE_QUEUE - 2 ));
		vrn.count--;
	}

	n = &vrn.queue[vrn.count];
	n->def = def;
	VR_NoticeExpand( text, n->text, sizeof( n->text ));
	n->letters = Q_strlen( n->text );
	n->hold = Q_min( VR_NOTICE_READ_BASE + n->letters * VR_NOTICE_READ_RATE, VR_NOTICE_READ_MAX );
	n->fadeout = Q_min( VR_NOTICE_FADE_BASE + n->letters * VR_NOTICE_FADE_RATE, VR_NOTICE_FADE_MAX );
	if( vrn.count == 0 )
		vrn.age = 0.0f;
	vrn.count++;

	Con_Reportf( "VR: notice \"%s\" (%.1f s, %.1f s fade)%s\n", n->text, n->hold, n->fadeout, vrn.count > 1 ? ", queued" : "" );
}

static qboolean VR_NoticeSettingOn( int setting )
{
	switch( setting )
	{
	case VR_NS_MANUALRELOAD: return VR_ManualReload( );
	case VR_NS_AUTOCROUCH: return VR_AutoCrouch( );
	case VR_NS_LADDERS: return Cvar_VariableValue( "vr_ladders" ) != 0.0f;
	}
	return true;
}

qboolean VR_HudText( const char *name )
{
	const vr_notice_def_t *def;

	if( !VR_Active( ) || COM_StringEmptyOrNULL( name ))
		return false;

	if( !( def = VR_FindNotice( name )))
		return false;

	// the HUD's version talks about keys: held back even when the notice
	// itself is turned off
	if( !vr_notices.value || ( def->kind == VR_NC_TUTORIAL && !vr_tutorials.value ))
		return true;

	VR_NoticeAdd( def, ( def->alt && !VR_NoticeSettingOn( def->setting )) ? def->alt : def->text );
	return true;
}

qboolean VR_NoticeUpdate( qboolean shown, const char **text, int *letters, float *alpha )
{
	double now = Platform_DoubleTime( );
	float dt;

	if( !shown || !vrn.count || !vr_notices.value )
	{
		vrn.last = 0.0;
		if( !vr_notices.value )
			vrn.count = 0;
		return false;
	}

	// counts only while shown; the first shown frame starts it
	dt = vrn.last ? (float)Q_min( now - vrn.last, 0.1 ) : 0.0f;
	vrn.last = now;
	vrn.age += dt;

	// done: the next one comes up
	while( vrn.count && vrn.age >= vrn.queue[0].hold + vrn.queue[0].fadeout )
	{
		memmove( &vrn.queue[0], &vrn.queue[1], sizeof( vrn.queue[0] ) * ( VR_NOTICE_QUEUE - 1 ));
		vrn.count--;
		vrn.age = 0.0f;
	}
	if( !vrn.count )
		return false;

	*text = vrn.queue[0].text;
	*letters = (int)( vrn.age * VR_NOTICE_SCAN_RATE ) + 1;
	if( vrn.age < VR_NOTICE_FADE_IN )
		*alpha = vrn.age / VR_NOTICE_FADE_IN;
	else if( vrn.age > vrn.queue[0].hold )
		*alpha = 1.0f - ( vrn.age - vrn.queue[0].hold ) / vrn.queue[0].fadeout;
	else *alpha = 1.0f;
	*alpha = bound( 0.0f, *alpha, 1.0f );
	return true;
}

qboolean VR_NoticeStarting( void )
{
	return vrn.count && vrn.last == 0.0;
}

void VR_NoticeClear( void )
{
	vrn.count = 0;
	vrn.last = 0.0;
}

// vr_notify "text" or vr_notify NAME (a titles.txt message with a row in
// vr_notice_defs): for testing
static void VR_Notify_f( void )
{
	const vr_notice_def_t *def;

	if( Cmd_Argc( ) < 2 )
	{
		Con_Printf( S_USAGE "vr_notify <\"text\" | message name, e.g. HZJUMP>\n" );
		return;
	}

	if(( def = VR_FindNotice( Cmd_Argv( 1 ))))
		VR_NoticeAdd( def, ( def->alt && !VR_NoticeSettingOn( def->setting )) ? def->alt : def->text );
	else VR_NoticeAdd( NULL, Cmd_Argv( 1 ));
}

void VR_NoticeInfo( void )
{
	if( !vrn.count )
	{
		Con_Printf( "VR: no notice%s\n", vr_notices.value ? "" : " (vr_notices 0)" );
		return;
	}

	Con_Printf( "VR: notice \"%s\", %.1f of %.1f s up + %.1f s fade, %s, %d more queued\n",
		vrn.queue[0].text, vrn.age, vrn.queue[0].hold, vrn.queue[0].fadeout,
		vrn.last ? "showing" : "hidden (menu or loading)", vrn.count - 1 );
}

void VR_NoticeInit( void )
{
	Cvar_RegisterVariable( &vr_notices );
	Cvar_RegisterVariable( &vr_tutorials );
	Cmd_AddCommand( "vr_notify", VR_Notify_f, "show a VR notice: vr_notify \"text\", or a titles.txt message with VR text (e.g. HZJUMP, GAMESAVED)" );
}

#endif // XASH_OPENXR
