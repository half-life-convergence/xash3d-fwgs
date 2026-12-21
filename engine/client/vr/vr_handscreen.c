/*
vr_handscreen.c - Half-Life: Convergence: health, armor and ammo on the off hand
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
#include "ref_common.h" // ref.dllFuncs
#include "const.h" // kRenderTransAdd
#include "triangleapi.h"

extern triangleapi_t gTriApi; // cl_game.c, for TexCoord2f

// Small screens lying on the back of the left hand, turning with it like a
// watch face: turn the back of the hand toward you and look at it. The bigger
// one shows the suit's health and armor, the smaller one under it the held
// weapon's rounds (clip and reserve, plus MP5 grenades), in the HUD's own
// pictures. Like the HUD it needs the HEV suit.
//
// They read upright in the watch pose: forearm across the body, fingers to
// the right.
//
// It's a few textured quads in the world (TriAPI, drawn from
// VR_DrawTransparent in the eye passes), placed once a frame so both eyes see
// the same thing. The pictures load with the map; nothing is allocated or
// loaded while drawing.

static CVAR_DEFINE_AUTO( vr_handscreen, "1", FCVAR_ARCHIVE, "health, armor and ammo on the back of the left hand when it's turned toward you and looked at; 0 = off, 2 = always up (testing)" );

// when it shows, with a margin before it goes again so it doesn't flicker
#define VR_HS_FACE_ON      0.55f // cosine of the angle between the hand's back and the way to the head
#define VR_HS_FACE_OFF     0.35f
#define VR_HS_LOOK_ON      0.82f // cosine of the angle between where the head faces and the way to the screen
#define VR_HS_LOOK_OFF     0.72f
#define VR_HS_REACH        32.0f // game units from the head, about 80 cm
#define VR_HS_FADE         0.15f // seconds in or out

#define VR_HS_BACK         1.1f   // from the grip out to the back of the hand, game units (the placeholder fist is 0.9)
#define VR_HS_LOWER        0.25f  // from the grip toward the little finger: the middle of the hand
#define VR_HS_UNIT         0.01f  // game units per picture pixel on the health screen: about 10 cm wide
#define VR_HS_AMMO_UNIT    0.0075f // the ammo screen is smaller
#define VR_HS_SPACE        0.15f  // game units between the two

// the layout, in the 1280 HUD's pixels
#define VR_HS_WIDTH        412.0f // of the health screen
#define VR_HS_PAD          16.0f
#define VR_HS_AMMO_PAD     12.0f
#define VR_HS_ICON         52.0f
#define VR_HS_DIGIT_W      40.0f
#define VR_HS_DIGIT_H      48.0f
#define VR_HS_ROW          56.0f
#define VR_HS_GAP          12.0f
#define VR_HS_DIVIDER_W    4.0f

enum
{
	VR_HS_CROSS = 10, // after the ten digits
	VR_HS_SUIT,
	VR_HS_DIVIDER,
	VR_HS_PICS,
};

typedef struct
{
	const char *sharp; // the 25th anniversary HUD's own file, all of it
	const char *sheet; // older installs: a rectangle of a 640 HUD sheet
	int x, y, w, h;
} vr_hs_pic_def_t;

static const vr_hs_pic_def_t vr_hs_defs[VR_HS_PICS] =
{
	{ "sprites/1280/hud_number_0.spr", "sprites/640hud7.spr", 0, 0, 20, 24 },
	{ "sprites/1280/hud_number_1.spr", "sprites/640hud7.spr", 24, 0, 20, 24 },
	{ "sprites/1280/hud_number_2.spr", "sprites/640hud7.spr", 48, 0, 20, 24 },
	{ "sprites/1280/hud_number_3.spr", "sprites/640hud7.spr", 72, 0, 20, 24 },
	{ "sprites/1280/hud_number_4.spr", "sprites/640hud7.spr", 96, 0, 20, 24 },
	{ "sprites/1280/hud_number_5.spr", "sprites/640hud7.spr", 120, 0, 20, 24 },
	{ "sprites/1280/hud_number_6.spr", "sprites/640hud7.spr", 144, 0, 20, 24 },
	{ "sprites/1280/hud_number_7.spr", "sprites/640hud7.spr", 168, 0, 20, 24 },
	{ "sprites/1280/hud_number_8.spr", "sprites/640hud7.spr", 192, 0, 20, 24 },
	{ "sprites/1280/hud_number_9.spr", "sprites/640hud7.spr", 216, 0, 20, 24 },
	{ "sprites/1280/hud_cross.spr", "sprites/640hud7.spr", 80, 24, 32, 32 },
	{ "sprites/1280/hud_suit_full.spr", "sprites/640hud7.spr", 0, 24, 40, 40 },
	{ "sprites/1280/hud_divider.spr", "sprites/640hud7.spr", 240, 0, 2, 40 },
};

typedef struct
{
	model_t *sprite;
	float    s0, t0, s1, t1; // texture coordinates
} vr_hs_pic_t;

static struct
{
	vr_hs_pic_t pics[VR_HS_PICS];
	int      armor;    // from the Battery user message, like the HUD's
	qboolean showing;  // the hand is turned and looked at
	float    alpha;    // fading toward showing
	double   last;     // last update
	vec3_t   anchor;   // the middle of the back of the hand, this frame
	vec3_t   right, up; // the screens' axes, fixed to the hand
} vrhs;

void VR_HandScreenInit( void )
{
	Cvar_RegisterVariable( &vr_handscreen );
}

void VR_HandScreenBattery( const byte *buf, int size )
{
	if( size >= 2 )
		vrhs.armor = (short)( buf[0] | ( buf[1] << 8 ));
}

void VR_LoadHandScreen( void )
{
	int i;

	memset( vrhs.pics, 0, sizeof( vrhs.pics ));
	vrhs.showing = false;
	vrhs.alpha = 0.0f;

	if( !VR_Active( ))
		return;

	for( i = 0; i < VR_HS_PICS; i++ )
	{
		const vr_hs_pic_def_t *def = &vr_hs_defs[i];
		qboolean sharp = FS_FileExists( def->sharp, false );
		const char *path = sharp ? def->sharp : def->sheet;
		vr_hs_pic_t *pic = &vrhs.pics[i];
		int w = 0, h = 0;

		if( !FS_FileExists( path, false ) || !( pic->sprite = CL_LoadClientSprite( path )))
			continue;

		R_GetSpriteParms( &w, &h, NULL, 0, pic->sprite );
		if( w <= 0 || h <= 0 )
		{
			pic->sprite = NULL;
			continue;
		}

		if( sharp )
		{
			pic->s1 = pic->t1 = 1.0f;
		}
		else
		{
			pic->s0 = (float)def->x / w;
			pic->t0 = (float)def->y / h;
			pic->s1 = (float)( def->x + def->w ) / w;
			pic->t1 = (float)( def->y + def->h ) / h;
		}
	}
}

// the left hand (hand_valid, as drawn) and the head, once a frame; allowed
// is false while the hand is busy (on the gun, a ladder, ammo) or a menu is up
void VR_UpdateHandScreen( qboolean allowed, const vec3_t hand, const vec3_t hand_angles, const vec3_t head, const vec3_t head_angles )
{
	double now = Platform_DoubleTime( );
	float dt = (float)bound( 0.0, now - vrhs.last, 0.1 );
	vec3_t hf, hr, hu, look, to_head, to_screen;
	float facing, looking, dist;
	int i;

	vrhs.last = now;

	if( !allowed || !vr_handscreen.value || cls.state != ca_active || cl.local.health <= 0 || !VR_HasSuit( ))
	{
		vrhs.showing = false;
		vrhs.alpha = 0.0f;
		return;
	}

	AngleVectors( hand_angles, hf, hr, hu );
	AngleVectors( head_angles, look, NULL, NULL );

	// flat on the back of the left hand, which faces away from the palm (the
	// hand's left); right is toward the fingers, up toward the little finger
	for( i = 0; i < 3; i++ )
	{
		vrhs.anchor[i] = hand[i] - hr[i] * VR_HS_BACK - hu[i] * VR_HS_LOWER;
		vrhs.right[i] = hf[i];
		vrhs.up[i] = -hu[i];
	}

	VectorSubtract( head, vrhs.anchor, to_head );
	dist = VectorNormalizeLength( to_head );
	facing = -DotProduct( hr, to_head );
	VectorNegate( to_head, to_screen );
	looking = DotProduct( look, to_screen );

	if( vr_handscreen.value >= 2.0f )
		vrhs.showing = true;
	else if( vrhs.showing )
		vrhs.showing = facing > VR_HS_FACE_OFF && looking > VR_HS_LOOK_OFF && dist < VR_HS_REACH * 1.15f;
	else vrhs.showing = facing > VR_HS_FACE_ON && looking > VR_HS_LOOK_ON && dist < VR_HS_REACH;

	vrhs.alpha = bound( 0.0f, vrhs.alpha + ( vrhs.showing ? dt : -dt ) / VR_HS_FADE, 1.0f );
}

// the held weapon's rounds from the game's last frame: clip -1 = none,
// reserve -1 = the weapon takes no ammo, grenades -1 = no second kind
static void VR_HandScreenAmmo( int *clip, int *reserve, int *second )
{
	const frame_t *frame = &cl.frames[cl.parsecountmod];
	int id = frame->clientdata.m_iId;

	*clip = *reserve = *second = -1;

	// vuser4: primary ammo type, its count, the secondary's count; vuser3[2]: the secondary type
	if( !cl_lw.value || id <= 0 || id >= MAX_LOCAL_WEAPONS || (int)frame->clientdata.vuser4[0] < 0 )
		return;

	*clip = frame->weapondata[id].m_iClip;
	*reserve = Q_max( 0, (int)frame->clientdata.vuser4[1] );
	if( (int)frame->clientdata.vuser3[2] > 0 )
		*second = Q_max( 0, (int)frame->clientdata.vuser4[2] );
}

// one of the two screens, being drawn
typedef struct
{
	vec3_t center;
	float  unit;          // game units per pixel
	float  width, height; // pixels
} vr_hs_screen_t;

// a point of a screen, x and y in pixels from its top left
static void VR_HandScreenPoint( const vr_hs_screen_t *screen, float x, float y, vec3_t out )
{
	const float along = ( x - screen->width * 0.5f ) * screen->unit;
	const float rise = ( screen->height * 0.5f - y ) * screen->unit;
	int i;

	for( i = 0; i < 3; i++ )
		out[i] = screen->center[i] + vrhs.right[i] * along + vrhs.up[i] * rise;
}

// a picture at x, y (pixels from the screen's top left) sized w, h
static void VR_HandScreenPic( const vr_hs_screen_t *screen, int index, float x, float y, float w, float h, const byte rgb[3] )
{
	const vr_hs_pic_t *pic = &vrhs.pics[index];
	vec3_t corner[4];
	int tex;

	if( !pic->sprite || !( tex = R_GetSpriteTexture( pic->sprite, 0 )))
		return;

	VR_HandScreenPoint( screen, x, y, corner[0] );
	VR_HandScreenPoint( screen, x + w, y, corner[1] );
	VR_HandScreenPoint( screen, x + w, y + h, corner[2] );
	VR_HandScreenPoint( screen, x, y + h, corner[3] );

	ref.dllFuncs.GL_Bind( XASH_TEXTURE0, tex );
	ref.dllFuncs.Begin( TRI_QUADS );
	ref.dllFuncs.Color4ub( rgb[0], rgb[1], rgb[2], (byte)( 255 * vrhs.alpha ));
	gTriApi.TexCoord2f( pic->s0, pic->t0 );
	ref.dllFuncs.Vertex3fv( corner[0] );
	gTriApi.TexCoord2f( pic->s1, pic->t0 );
	ref.dllFuncs.Vertex3fv( corner[1] );
	gTriApi.TexCoord2f( pic->s1, pic->t1 );
	ref.dllFuncs.Vertex3fv( corner[2] );
	gTriApi.TexCoord2f( pic->s0, pic->t1 );
	ref.dllFuncs.Vertex3fv( corner[3] );
	ref.dllFuncs.End( );
}

// up to three digits, right aligned in their field like the HUD's
static void VR_HandScreenNumber( const vr_hs_screen_t *screen, int value, float x, float y, const byte rgb[3] )
{
	int place = 2;

	value = bound( 0, value, 999 );
	do
	{
		VR_HandScreenPic( screen, value % 10, x + place * VR_HS_DIGIT_W, y, VR_HS_DIGIT_W, VR_HS_DIGIT_H, rgb );
		value /= 10;
		place--;
	} while( value && place >= 0 );
}

// the dim backing behind the pictures, then on to drawing them
static void VR_HandScreenBacking( const vr_hs_screen_t *screen )
{
	int white = ref.dllFuncs.GL_FindTexture( REF_WHITE_TEXTURE );
	vec3_t corner[4];
	int i;

	if( white )
	{
		VR_HandScreenPoint( screen, 0.0f, 0.0f, corner[0] );
		VR_HandScreenPoint( screen, screen->width, 0.0f, corner[1] );
		VR_HandScreenPoint( screen, screen->width, screen->height, corner[2] );
		VR_HandScreenPoint( screen, 0.0f, screen->height, corner[3] );

		ref.dllFuncs.TriRenderMode( kRenderTransAlpha ); // no depth write: the pictures lie on the same plane
		ref.dllFuncs.GL_Bind( XASH_TEXTURE0, white );
		ref.dllFuncs.Begin( TRI_QUADS );
		ref.dllFuncs.Color4ub( 20, 14, 0, (byte)( 190 * vrhs.alpha ));
		for( i = 0; i < 4; i++ )
			ref.dllFuncs.Vertex3fv( corner[i] );
		ref.dllFuncs.End( );
	}

	ref.dllFuncs.TriRenderMode( kRenderTransAdd );
}

// from VR_DrawTransparent, in the eye passes
void VR_DrawHandScreen( void )
{
	static const byte orange[3] = { 255, 160, 0 }; // the HUD's colour
	static const byte red[3] = { 250, 0, 0 };      // its low health
	int health = cl.local.health, clip, reserve, second, i;
	float x, y, main_h, ammo_h, shift;
	vr_hs_screen_t screen;
	const byte *color;

	if( vrhs.alpha <= 0.0f )
		return;

	VR_HandScreenAmmo( &clip, &reserve, &second );

	// health and armor; with an ammo screen under it, both are centered
	// together on the hand
	screen.unit = VR_HS_UNIT;
	screen.width = VR_HS_WIDTH;
	screen.height = VR_HS_PAD * 2 + VR_HS_ROW;
	main_h = screen.height * VR_HS_UNIT;
	ammo_h = reserve >= 0 ? ( VR_HS_AMMO_PAD * 2 + VR_HS_DIGIT_H ) * VR_HS_AMMO_UNIT : 0.0f;
	shift = reserve >= 0 ? ( ammo_h + VR_HS_SPACE ) * 0.5f : 0.0f;
	for( i = 0; i < 3; i++ )
		screen.center[i] = vrhs.anchor[i] + vrhs.up[i] * shift;

	ref.dllFuncs.CullFace( TRI_NONE );
	VR_HandScreenBacking( &screen );

	color = health > 25 ? orange : red;
	x = VR_HS_PAD;
	y = VR_HS_PAD;
	VR_HandScreenPic( &screen, VR_HS_CROSS, x, y + ( VR_HS_ROW - VR_HS_ICON ) * 0.5f, VR_HS_ICON, VR_HS_ICON, color );
	VR_HandScreenNumber( &screen, health, x + VR_HS_ICON, y + ( VR_HS_ROW - VR_HS_DIGIT_H ) * 0.5f, color );

	x = VR_HS_WIDTH - VR_HS_PAD - VR_HS_ICON - 3 * VR_HS_DIGIT_W;
	VR_HandScreenPic( &screen, VR_HS_SUIT, x, y + ( VR_HS_ROW - VR_HS_ICON ) * 0.5f, VR_HS_ICON, VR_HS_ICON, orange );
	VR_HandScreenNumber( &screen, vrhs.armor, x + VR_HS_ICON, y + ( VR_HS_ROW - VR_HS_DIGIT_H ) * 0.5f, orange );

	// ammo: "clip | reserve", or the count alone for throwables and the
	// like; MP5 grenades after it while there are any
	if( reserve >= 0 )
	{
		screen.unit = VR_HS_AMMO_UNIT;
		screen.width = VR_HS_AMMO_PAD * 2 + 3 * VR_HS_DIGIT_W;
		if( clip >= 0 )
			screen.width += 3 * VR_HS_DIGIT_W + VR_HS_DIVIDER_W + VR_HS_GAP * 2;
		if( second > 0 )
			screen.width += 3 * VR_HS_DIGIT_W + VR_HS_GAP;
		screen.height = VR_HS_AMMO_PAD * 2 + VR_HS_DIGIT_H;
		for( i = 0; i < 3; i++ )
			screen.center[i] = vrhs.anchor[i] - vrhs.up[i] * (( main_h + VR_HS_SPACE ) * 0.5f );

		VR_HandScreenBacking( &screen );

		x = VR_HS_AMMO_PAD;
		y = VR_HS_AMMO_PAD;
		if( clip >= 0 )
		{
			VR_HandScreenNumber( &screen, clip, x, y, orange );
			x += 3 * VR_HS_DIGIT_W + VR_HS_GAP;
			VR_HandScreenPic( &screen, VR_HS_DIVIDER, x, y, VR_HS_DIVIDER_W, VR_HS_DIGIT_H, orange );
			x += VR_HS_DIVIDER_W + VR_HS_GAP;
		}
		VR_HandScreenNumber( &screen, reserve, x, y, orange );

		if( second > 0 )
			VR_HandScreenNumber( &screen, second, x + 3 * VR_HS_DIGIT_W + VR_HS_GAP, y, orange );
	}

	ref.dllFuncs.CullFace( TRI_FRONT );
	ref.dllFuncs.TriRenderMode( kRenderNormal );
}

void VR_HandScreenInfo( void )
{
	int clip, reserve, second, i, loaded = 0;

	for( i = 0; i < VR_HS_PICS; i++ )
		loaded += vrhs.pics[i].sprite != NULL;

	VR_HandScreenAmmo( &clip, &reserve, &second );
	Con_Printf( "VR: hand screen: %s, health %d, armor %d, ammo %d | %d (second %d), %d of %d pictures\n",
		vrhs.alpha > 0.0f ? "showing" : "hidden", cl.local.health, vrhs.armor, clip, reserve, second, loaded, VR_HS_PICS );
}

#endif // XASH_OPENXR
