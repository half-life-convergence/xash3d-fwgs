/*
vr_wheel.c - Half-Life: Convergence: the weapon wheel held in the hand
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
#include "sound.h"

#if XASH_OPENXR

#include "vr_local.h"
#include "ref_common.h" // ref.dllFuncs
#include "const.h" // kRenderTransAdd
#include "triangleapi.h"

extern triangleapi_t gTriApi; // cl_game.c, for TexCoord2f

// Holding the next weapon button opens a wheel of Half-Life's weapon icons
// around the hand that holds the button. Moving that hand toward an icon
// points at it, letting go of the button takes it. Every weapon has its own
// fixed place, grouped as in the HUD's five slots, so the hand learns where
// each one is. In the middle, as in Half-Life: Alyx, is what a quick press of
// the button takes: the empty hand while a weapon is held, else the weapon
// held last.
//
// The wheel is placed in the play space when it opens and stays there, so
// walking or turning with the sticks carries it along. The hand's movement is
// read on the wheel's own plane (vr_wheel_t's right and up).

static CVAR_DEFINE_AUTO( vr_weaponwheel, "1", FCVAR_ARCHIVE, "holding the next weapon button opens a weapon wheel at the hand; 0 = it puts the weapon away instead" );
static CVAR_DEFINE_AUTO( vr_debug_wheel, "", 0, "developer: the wheel's pointer at \"right up\" metres from its middle instead of the hand's movement" );
// the client DLL sets a bit per weapon id that's out of ammo (its value only,
// like vr_recoil_pending), so the wheel can show those in red like the HUD
static CVAR_DEFINE_AUTO( vr_noammo, "0", 0, "set by the game: weapons out of ammo, a bit per weapon id" );

#define VR_WHEEL_ICON_W    0.07f  // metres
#define VR_WHEEL_ICON_H    ( VR_WHEEL_ICON_W * 45.0f / 170.0f ) // the icons' shape
#define VR_WHEEL_HAND_UNIT 0.0013f // the empty hand's picture, metres per unit of its blocks
#define VR_WHEEL_ROW       0.023f // between the weapons of one slot
#define VR_WHEEL_DEAD      0.035f // the pointer this close to the middle points at nothing
#define VR_WHEEL_STICKY    0.004f // another icon has to be this much closer to take over
#define VR_WHEEL_GAIN      1.2f   // the pointer moves this much further than the hand
#define VR_WHEEL_MIN_DIST  0.35f  // from the head, a wheel opened near the face is pushed away

typedef struct
{
	int        id;   // weapon id, cl.local.weapons bit
	const char *name;
	int        slot, row; // the HUD's bucket and position
} vr_wheel_def_t;

static const vr_wheel_def_t vr_wheel_defs[] =
{
	{  1, "weapon_crowbar", 0, 0 },
	{  2, "weapon_9mmhandgun", 1, 0 },
	{  3, "weapon_357", 1, 1 },
	{  4, "weapon_9mmAR", 2, 0 },
	{  7, "weapon_shotgun", 2, 1 },
	{  6, "weapon_crossbow", 2, 2 },
	{  8, "weapon_rpg", 3, 0 },
	{  9, "weapon_gauss", 3, 1 },
	{ 10, "weapon_egon", 3, 2 },
	{ 11, "weapon_hornetgun", 3, 3 },
	{ 12, "weapon_handgrenade", 4, 0 },
	{ 14, "weapon_satchel", 4, 1 },
	{ 13, "weapon_tripmine", 4, 2 },
	{ 15, "weapon_snark", 4, 3 },
};

#define VR_WHEEL_ITEMS ARRAYSIZE( vr_wheel_defs )
#define VR_WHEEL_SLOTS 5

// each slot's middle on the wheel (right, up) and how many places it has
static const struct
{
	float x, y;
	int   rows;
} vr_wheel_slots[VR_WHEEL_SLOTS] =
{
	{  0.0f,    0.105f, 1 }, // crowbar, on top
	{  0.095f,  0.055f, 2 }, // pistols
	{  0.095f, -0.050f, 3 }, // primary
	{ -0.095f, -0.050f, 4 }, // heavy
	{ -0.095f,  0.055f, 4 }, // thrown
};

typedef struct
{
	model_t *sprite;
	wrect_t rc;
} vr_wheel_pic_t;

static struct
{
	vr_wheel_pic_t pics[VR_WHEEL_ITEMS][2]; // [item][plain, selected]

	qboolean   open;
	int        hand;
	int        hover;  // index into vr_wheel_defs, -1 = the middle
	int        middle; // what the middle holds, see VR_WheelMiddle
	int        last;   // the weapon id held last, 0 = none yet
	XrVector3f start;  // the hand when it opened, play space
	XrVector3f center; // the wheel's middle
	XrVector3f right, up; // its plane, unit length
	float      pointer[2]; // metres right and up from the middle

	// in the world, this frame
	qboolean   placed;
	vec3_t     world_center;
	vec3_t     world_right, world_up; // game units per metre along the wheel
} vrw;

void VR_WheelInit( void )
{
	Cvar_RegisterVariable( &vr_weaponwheel );
	Cvar_RegisterVariable( &vr_debug_wheel );
	Cvar_RegisterVariable( &vr_noammo );
}

qboolean VR_WheelEnabled( void )
{
	return vr_weaponwheel.value != 0.0f;
}

qboolean VR_WheelOpen( void )
{
	return vrw.open;
}

int VR_WheelHand( void )
{
	return vrw.hand;
}

// the best picture a weapon's sprite list (sprites/weapon_x.txt, the same
// one the HUD reads) has for "weapon" or "weapon_s": the 25th anniversary's
// 1280 one, else the 640 one
static void VR_WheelLoadPics( int item )
{
	static const char *entries[2] = { "weapon", "weapon_s" };
	char path[MAX_QPATH], token[256];
	int found[2] = { 0 };
	byte *file;
	char *p;

	Q_snprintf( path, sizeof( path ), "sprites/%s.txt", vr_wheel_defs[item].name );
	file = FS_LoadFile( path, NULL, false );
	if( !file )
		return;

	// count, then per line: name resolution sprite x y width height
	p = COM_ParseFile( (char *)file, token, sizeof( token ));

	while( p )
	{
		char name[64], sprite[MAX_QPATH];
		int res, i, x, y, w, h;
		model_t *mod;

		if( !( p = COM_ParseFile( p, name, sizeof( name ))))
			break;
		if( !( p = COM_ParseFile( p, token, sizeof( token ))))
			break;
		res = Q_atoi( token );
		if( !( p = COM_ParseFile( p, token, sizeof( token ))))
			break;
		Q_snprintf( sprite, sizeof( sprite ), "sprites/%s.spr", token );
		if( !( p = COM_ParseFile( p, token, sizeof( token ))))
			break;
		x = Q_atoi( token );
		if( !( p = COM_ParseFile( p, token, sizeof( token ))))
			break;
		y = Q_atoi( token );
		if( !( p = COM_ParseFile( p, token, sizeof( token ))))
			break;
		w = Q_atoi( token );
		if( !( p = COM_ParseFile( p, token, sizeof( token ))))
			break;
		h = Q_atoi( token );

		for( i = 0; i < 2; i++ )
		{
			if( Q_stricmp( name, entries[i] ) || ( res != 640 && res != 1280 ) || res <= found[i] )
				continue;

			if( !FS_FileExists( sprite, false ) || !( mod = CL_LoadClientSprite( sprite )))
				continue;

			found[i] = res;
			vrw.pics[item][i].sprite = mod;
			vrw.pics[item][i].rc.left = x;
			vrw.pics[item][i].rc.top = y;
			vrw.pics[item][i].rc.right = x + w;
			vrw.pics[item][i].rc.bottom = y + h;
		}
	}

	Mem_Free( file );
}

// with the map, so opening the wheel loads nothing
void VR_LoadWheel( void )
{
	int i;

	memset( vrw.pics, 0, sizeof( vrw.pics ));
	vrw.open = vrw.placed = false;

	if( !VR_Active( ))
		return;

	for( i = 0; i < VR_WHEEL_ITEMS; i++ )
	{
		VR_WheelLoadPics( i );
	}

	S_RegisterSound( "common/wpn_hudon.wav" );
	S_RegisterSound( "common/wpn_moveselect.wav" );
}

static qboolean VR_WheelHas( int item )
{
	return FBitSet( cl.local.weapons, BIT( vr_wheel_defs[item].id )) != 0;
}

static int VR_WheelItem( int id )
{
	int i;

	for( i = 0; i < VR_WHEEL_ITEMS; i++ )
	{
		if( vr_wheel_defs[i].id == id )
			return i;
	}

	return -1;
}

// the weapon in the hand by the game's latest data, 0 = empty hands
static int VR_WheelHeld( void )
{
	return cl.frames[cl.parsecountmod].clientdata.m_iId;
}

void VR_WheelTrack( void )
{
	if( cls.state == ca_active && VR_WheelHeld( ) > 0 )
		vrw.last = VR_WheelHeld( );
}

int VR_WheelMiddle( void )
{
	int item;

	if( VR_WheelHeld( ) > 0 )
		return 0;

	item = VR_WheelItem( vrw.last );
	return item >= 0 && VR_WheelHas( item ) ? vrw.last : -1;
}

// an item's place on the wheel, metres right and up from the middle
static void VR_WheelItemPlace( int item, float *x, float *y )
{
	const vr_wheel_def_t *def = &vr_wheel_defs[item];

	*x = vr_wheel_slots[def->slot].x;
	*y = vr_wheel_slots[def->slot].y + (( vr_wheel_slots[def->slot].rows - 1 ) * 0.5f - def->row ) * VR_WHEEL_ROW;
}

// the pointer from where the hand is now, and what it points at
static void VR_WheelPoint( void )
{
	XrPosef aim;
	float x, y, dist, best_dist = 1e9f, hover_dist = 1e9f;
	int i, best = -1;

	if( vr_debug_wheel.string[0] )
	{
		if( sscanf( vr_debug_wheel.string, "%f %f", &vrw.pointer[0], &vrw.pointer[1] ) != 2 )
			vrw.pointer[0] = vrw.pointer[1] = 0.0f;
	}
	else if( VR_HandAimPose( vrw.hand, &aim ))
	{
		float dx = aim.position.x - vrw.start.x;
		float dy = aim.position.y - vrw.start.y;
		float dz = aim.position.z - vrw.start.z;

		vrw.pointer[0] = ( dx * vrw.right.x + dy * vrw.right.y + dz * vrw.right.z ) * VR_WHEEL_GAIN;
		vrw.pointer[1] = ( dx * vrw.up.x + dy * vrw.up.y + dz * vrw.up.z ) * VR_WHEEL_GAIN;
	}

	if( vrw.pointer[0] * vrw.pointer[0] + vrw.pointer[1] * vrw.pointer[1] >= VR_WHEEL_DEAD * VR_WHEEL_DEAD )
	{
		for( i = 0; i < VR_WHEEL_ITEMS; i++ )
		{
			if( !VR_WheelHas( i ))
				continue;

			VR_WheelItemPlace( i, &x, &y );
			x -= vrw.pointer[0];
			y -= vrw.pointer[1];
			dist = sqrtf( x * x + y * y );

			if( i == vrw.hover )
				hover_dist = dist;
			if( dist < best_dist )
			{
				best_dist = dist;
				best = i;
			}
		}

		// on the line between two icons it mustn't flicker
		if( vrw.hover >= 0 && hover_dist < best_dist + VR_WHEEL_STICKY )
			best = vrw.hover;
	}

	if( best == vrw.hover )
		return;

	vrw.hover = best;
	if( best >= 0 || vrw.middle >= 0 )
	{
		VR_HapticPlay( vrw.hand, VR_HAP_HOVER, 1.0f );
		S_StartLocalSound( "common/wpn_moveselect.wav", VOL_NORM, false );
	}
}

qboolean VR_WheelShow( int hand )
{
	XrVector3f head, to_head;
	XrPosef aim;
	float len;

	if( !VR_HeadPlayPosition( &head ) || !VR_HandAimPose( hand, &aim ))
		return false;

	to_head.x = head.x - aim.position.x;
	to_head.y = head.y - aim.position.y;
	to_head.z = head.z - aim.position.z;
	len = sqrtf( to_head.x * to_head.x + to_head.y * to_head.y + to_head.z * to_head.z );
	if( len < 0.05f )
		return false;
	to_head.x /= len;
	to_head.y /= len;
	to_head.z /= len;

	vrw.start = vrw.center = aim.position;
	if( len < VR_WHEEL_MIN_DIST )
	{
		vrw.center.x -= to_head.x * ( VR_WHEEL_MIN_DIST - len );
		vrw.center.y -= to_head.y * ( VR_WHEEL_MIN_DIST - len );
		vrw.center.z -= to_head.z * ( VR_WHEEL_MIN_DIST - len );
	}

	// upright and turned to the head (the play space's up is +Y):
	// right = up x to_head, and the wheel's up = to_head x right
	len = sqrtf( to_head.x * to_head.x + to_head.z * to_head.z );
	if( len < 0.05f )
		return false; // straight above or below the head
	vrw.right.x = to_head.z / len;
	vrw.right.y = 0.0f;
	vrw.right.z = -to_head.x / len;
	vrw.up.x = to_head.y * vrw.right.z - to_head.z * vrw.right.y;
	vrw.up.y = to_head.z * vrw.right.x - to_head.x * vrw.right.z;
	vrw.up.z = to_head.x * vrw.right.y - to_head.y * vrw.right.x;

	vrw.open = true;
	vrw.placed = false;
	vrw.hand = hand;
	vrw.hover = -1;
	vrw.middle = VR_WheelMiddle( );
	vrw.pointer[0] = vrw.pointer[1] = 0.0f;

	VR_HapticPlay( hand, VR_HAP_TICK, 1.0f );
	S_StartLocalSound( "common/wpn_hudon.wav", VOL_NORM, false );
	Con_Reportf( "VR: weapon wheel open\n" );
	return true;
}

void VR_WheelUpdate( void )
{
	if( vrw.open )
		VR_WheelPoint( );
}

void VR_WheelCancel( void )
{
	vrw.open = vrw.placed = false;
}

// closes the wheel: what it pointed at, a weapon id or 0 for empty hands, or
// what the middle holds (-1 = nothing there)
int VR_WheelClose( void )
{
	if( !vrw.open )
		return -1;

	VR_WheelPoint( );
	VR_WheelCancel( );

	if( vrw.hover >= 0 && VR_WheelHas( vrw.hover ))
		return vr_wheel_defs[vrw.hover].id;
	return vrw.middle;
}

// the wheel's middle and one metre right and up of it, in the play space, for
// vr_openxr.c to put in the world
qboolean VR_WheelPlayPoints( XrVector3f points[3] )
{
	if( !vrw.open )
		return false;

	points[0] = points[1] = points[2] = vrw.center;
	points[1].x += vrw.right.x;
	points[1].y += vrw.right.y;
	points[1].z += vrw.right.z;
	points[2].x += vrw.up.x;
	points[2].y += vrw.up.y;
	points[2].z += vrw.up.z;
	return true;
}

void VR_WheelPlace( const vec3_t center, const vec3_t right_end, const vec3_t up_end )
{
	VectorCopy( center, vrw.world_center );
	VectorSubtract( right_end, center, vrw.world_right );
	VectorSubtract( up_end, center, vrw.world_up );
	vrw.placed = true;
}

// a quad on the wheel, x and y its middle in metres; with a sprite's
// rectangle it's textured with that
static void VR_WheelQuad( float x, float y, float w, float h, const vr_wheel_pic_t *pic, int r, int g, int b, int a )
{
	const float dx[4] = { -0.5f, 0.5f, 0.5f, -0.5f };
	const float dy[4] = { 0.5f, 0.5f, -0.5f, -0.5f };
	float s[4] = { 0.0f, 1.0f, 1.0f, 0.0f };
	float t[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
	int tex, i, k;
	vec3_t corner[4];

	if( pic )
	{
		int tw = 0, th = 0;

		if( !pic->sprite || !( tex = R_GetSpriteTexture( pic->sprite, 0 )))
			return;
		R_GetSpriteParms( &tw, &th, NULL, 0, pic->sprite );
		if( tw <= 0 || th <= 0 )
			return;
		s[0] = s[3] = (float)pic->rc.left / tw;
		s[1] = s[2] = (float)pic->rc.right / tw;
		t[0] = t[1] = (float)pic->rc.top / th;
		t[2] = t[3] = (float)pic->rc.bottom / th;
	}
	else if( !( tex = ref.dllFuncs.GL_FindTexture( REF_WHITE_TEXTURE )))
		return;

	for( i = 0; i < 4; i++ )
	{
		for( k = 0; k < 3; k++ )
			corner[i][k] = vrw.world_center[k] + vrw.world_right[k] * ( x + dx[i] * w ) + vrw.world_up[k] * ( y + dy[i] * h );
	}

	ref.dllFuncs.GL_Bind( XASH_TEXTURE0, tex );
	ref.dllFuncs.Begin( TRI_QUADS );
	ref.dllFuncs.Color4ub( r, g, b, a );
	for( i = 0; i < 4; i++ )
	{
		gTriApi.TexCoord2f( s[i], t[i] );
		ref.dllFuncs.Vertex3fv( corner[i] );
	}
	ref.dllFuncs.End( );
}

// a place's dim backing, brighter while pointed at
static void VR_WheelBacking( float x, float y, qboolean hover )
{
	if( hover )
		VR_WheelQuad( x, y, VR_WHEEL_ICON_W + 0.006f, VR_WHEEL_ICON_H + 0.004f, NULL, 110, 70, 0, 230 );
	else VR_WheelQuad( x, y, VR_WHEEL_ICON_W, VR_WHEEL_ICON_H, NULL, 20, 14, 0, 160 );
}

static void VR_WheelWeapon( int item, float x, float y, qboolean hover )
{
	int r = 255, g = 160, b = 0; // the HUD's orange

	if( FBitSet( (int)vr_noammo.value, BIT( vr_wheel_defs[item].id )))
	{
		r = 250;
		g = 0;
	}

	VR_WheelQuad( x, y, VR_WHEEL_ICON_W, VR_WHEEL_ICON_H, &vrw.pics[item][hover], r, g, b, hover ? 255 : 225 );
}

// there's no picture of an empty hand among the HUD's: an open one in blocks,
// palm, four fingers and the thumb
static void VR_WheelHandIcon( qboolean hover )
{
	static const float blocks[6][4] = // middle x, y, width, height, in VR_WHEEL_HAND_UNIT
	{
		{  0.0f, -3.0f, 9.0f, 7.0f },
		{ -3.5f,  3.0f, 1.7f, 4.4f },
		{ -1.2f,  3.7f, 1.7f, 5.8f },
		{  1.1f,  3.5f, 1.7f, 5.4f },
		{  3.4f,  2.6f, 1.7f, 3.6f },
		{ -6.2f, -1.8f, 2.6f, 2.4f },
	};
	int i;

	for( i = 0; i < 6; i++ )
		VR_WheelQuad( blocks[i][0] * VR_WHEEL_HAND_UNIT, blocks[i][1] * VR_WHEEL_HAND_UNIT,
			blocks[i][2] * VR_WHEEL_HAND_UNIT, blocks[i][3] * VR_WHEEL_HAND_UNIT,
			NULL, 255, 160, 0, hover ? 255 : 190 );
}

// from VR_DrawTransparent in the eye passes, with depth testing off: a menu
// in the hand mustn't sink into a wall
void VR_DrawWheel( void )
{
	int i, middle;
	float x, y;

	if( !vrw.open || !vrw.placed )
		return;

	middle = vrw.middle > 0 ? VR_WheelItem( vrw.middle ) : -1;
	ref.dllFuncs.CullFace( TRI_NONE );

	// the dim backings first, so the icons read against bright walls
	ref.dllFuncs.TriRenderMode( kRenderTransAlpha );
	for( i = 0; i < VR_WHEEL_ITEMS; i++ )
	{
		if( !VR_WheelHas( i ))
			continue;
		VR_WheelItemPlace( i, &x, &y );
		VR_WheelBacking( x, y, i == vrw.hover );
	}
	if( vrw.middle >= 0 )
		VR_WheelBacking( 0.0f, 0.0f, vrw.hover < 0 );

	ref.dllFuncs.TriRenderMode( kRenderTransAdd );
	for( i = 0; i < VR_WHEEL_ITEMS; i++ )
	{
		if( !VR_WheelHas( i ))
			continue;
		VR_WheelItemPlace( i, &x, &y );
		VR_WheelWeapon( i, x, y, i == vrw.hover );
	}
	if( middle >= 0 )
		VR_WheelWeapon( middle, 0.0f, 0.0f, vrw.hover < 0 );
	else if( vrw.middle == 0 )
		VR_WheelHandIcon( vrw.hover < 0 );

	// where the hand points
	if( vrw.middle < 0 )
		VR_WheelQuad( 0.0f, 0.0f, 0.004f, 0.004f, NULL, 255, 160, 0, 90 );
	// (not while it rests on the middle's picture)
	if( vrw.middle < 0 || fabsf( vrw.pointer[0] ) > 0.012f || fabsf( vrw.pointer[1] ) > 0.012f )
		VR_WheelQuad( vrw.pointer[0], vrw.pointer[1], 0.006f, 0.006f, NULL, 255, 200, 80, 255 );

	ref.dllFuncs.CullFace( TRI_FRONT );
	ref.dllFuncs.TriRenderMode( kRenderNormal );
}

void VR_WheelInfo( void )
{
	int i, loaded = 0;

	for( i = 0; i < VR_WHEEL_ITEMS; i++ )
		loaded += vrw.pics[i][0].sprite != NULL;

	Con_Printf( "VR: weapon wheel: %s, pointing at %s (%.3f %.3f), middle %d, last weapon %d, %d of %d pictures, weapons 0x%x, out of ammo 0x%x\n",
		vrw.open ? "open" : "closed",
		vrw.open && vrw.hover >= 0 ? vr_wheel_defs[vrw.hover].name : "the middle",
		vrw.pointer[0], vrw.pointer[1], VR_WheelMiddle( ), vrw.last, loaded, (int)VR_WHEEL_ITEMS, cl.local.weapons, (int)vr_noammo.value );
}

#endif // XASH_OPENXR
