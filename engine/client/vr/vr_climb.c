/*
vr_climb.c - Half-Life: Convergence VR ladder climbing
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
#include "pm_local.h" // PM_PlayerTraceExt
#include "server.h" // SV_Move, svgame: vr_ladder_survey

// Ladders climbed hand over hand, like Half-Life: Alyx. A ladder in Half-Life
// is an invisible brush volume (func_ladder, CONTENTS_LADDER) without rungs,
// so a hand can take hold anywhere on it: a fresh grip squeeze with the
// controller within VR_LADDER_REACH of the volume. While a hand holds on, the
// player hangs there, and each command carries the opposite of how far that
// hand moved (VR_CMDF_CLIMB, the move in impact_position), so pulling down
// lifts the player and the hand stays where it took hold. pm_shared's
// PM_ClimbMove moves the box with collision. The other hand can take hold
// too; the newest grip climbs, and letting go of it hands the climb back to
// the other one. Letting go with both drops the player as normal.
//
// Walking into a ladder doesn't hold the player any more (VR_CMDF_GRABLADDERS
// in every command): only a hand does. Pushing the move stick while holding on
// climbs as well, like the original ladder. Only letting go moves the player
// off: straight to an exit point (VR_ClimbDismount), over the top included.
// vr_ladders 0 brings back the original ladders.

#define VR_LADDER_REACH    3.0f  // game units: a hand this close to a ladder's volume can take hold
#define VR_LADDER_BREAK    10.0f // the controller this far from the volume (the player got stuck) lets go
#define VR_CLIMB_HOLD      0.6f  // grip squeezed this far takes hold (like VR_GRAB_HOLD)
#define VR_CLIMB_LET_GO    0.4f  // ... and below this lets go
#define VR_CLIMB_MAX_STEP  24.0f // a hand jumping further in one frame is a tracking glitch, not a pull
#define VR_CLIMB_STICK     150.0f // units a second the move stick climbs at (the original ladder: 200)
#define VR_CLIMB_STICK_OVER 6.0f // ... until the hand is this far above the ladder's top (inside VR_LADDER_BREAK, so it holds on)
#define VR_MANTLE_HEAD     12.0f // letting go with the head this far above the ladder's top can climb over it
#define VR_MANTLE_SPEED    160.0f // units a second, up and then forward
#define VR_MANTLE_FORWARD  24.0f // how far past the ladder the player is carried
#define VR_MANTLE_LIFT_STEP 8.0f // VR_FindLanding tries the box this much higher each time...
#define VR_MANTLE_LIFT_MAX 34.0f // ... up to this far above the ladder's top
#define VR_MANTLE_REACH    40.0f // and looks this far over the top for floor
#define VR_LANDING_DROP    20.0f // a landing's floor is at most this far below the box
#define VR_LANDING_FOOTING 16.0f // the box goes this much further onto it
#define VR_DISMOUNT_REACH  48.0f // letting go: a landing this close where the head faces is stepped onto...
#define VR_DISMOUNT_BELOW  8.0f  // ... with the box bottom moved down at most this far
#define VR_DISMOUNT_ABOVE  24.0f // ... or up at most this far
#define VR_MANTLE_CLEAR    2.0f  // the box bottom ends this far above the top
#define VR_MANTLE_TIMEOUT  1.0f  // seconds: a mantle that hasn't finished by then is blocked, the hands hold on again
#define VR_CLIMB_PRESS_SPEED 64.0f // units a second the box is drawn into the ladder while climbing...
#define VR_CLIMB_PRESS_OWED  4.0f  // ... with at most this much of it not yet seen to move the box
#define VR_CLIMB_PRESS_LEAK  8.0f  // units a second of that forgotten (the box was blocked)
#define VR_CLIMB_PRESS_YIELD 4.0f  // the hand pushing the box back this far (net) from the ladder stops it for the climb
#define VR_CLIMB_PRESS_EXACT 0.0625f // the box moved within this of what was sent: nothing blocked it
#define VR_CLIMB_HEAD_AHEAD 8.0f   // a blocked pull toward the ladder takes the head at most this far ahead of the box center
#define VR_VAULT_MIN       20.0f // mantling onto an obstacle: its top at least this far above the box bottom (lower is a step, walked up)...
#define VR_VAULT_MAX       56.0f // ... and at most this far (about waist to chest height)
#define VR_VAULT_REACH     32.0f // ... and within this far ahead
#define VR_HANG_GAP        1.0f  // beside a ladder's end, the box this far from it
#define VR_HANG_OUT        8.0f  // where the box doesn't fit beside a ladder, it's tried this much further out
#define VR_HANG_STEP       8.0f  // the heights tried along a ladder
#define VR_HANG_HEAD       64.0f // the head above the box bottom, standing
#define VR_EXIT_MAX        32    // exit points kept per ladder side (besides the one over the top)
#define VR_EXIT_BOTTOM     40.0f // a landing with its floor this close above the ladder's foot, or below it, is the bottom: one is enough
#define VR_SNAP_SPEED      400.0f // units a second, straight to the exit after letting go
#define VR_EXIT_LOOK       40.0f // an exit this close in height that the player faces beats a nearer one they don't
#define VR_EXIT_CAPTURE    16.0f // letting go this far above or below an exit's heights still takes it
#define VR_EXIT_MERGE      20.0f // landings this close in height (VR_LANDING_DROP), the same way, are one exit

static CVAR_DEFINE_AUTO( vr_mantle, "1", FCVAR_ARCHIVE, "standing in front of a crate or another low obstacle, the right stick pushed up climbs onto it" );
static CVAR_DEFINE_AUTO( vr_ladderexits, "1", FCVAR_ARCHIVE, "while holding a ladder, glowing pads on the floor where letting go would put you (0 = off)" );
static CVAR_DEFINE_AUTO( vr_ladders, "1", FCVAR_ARCHIVE, "climb ladders by gripping them hand over hand; 0 = the original ladders (walk onto one, move with the stick)" );

static struct
{
	qboolean holding[2]; // the hand grips the ladder
	qboolean squeeze_down[2]; // the grip was already squeezed, a new squeeze is needed to take hold
	int      hand; // the hand that climbs (the newest grip), -1 = none
	int      ladder; // the ladder's entity number
	vec3_t   absmin, absmax; // its volume in the world

	qboolean prev_valid; // prev holds the climbing hand's last position
	vec3_t   prev; // in the play space, game units (VR_HandPlayPosition)
	vec3_t   carry; // world units of climb the netcode's 1/8 unit rounding cut off, sent next time

	qboolean mantle; // climbing over the top
	double   mantle_start;
	float    mantle_top; // where the box bottom goes
	vec3_t   mantle_dir; // horizontal, unit length: over the ladder
	float    mantle_forward; // how far to carry it
	float    mantle_done; // units carried forward so far
	qboolean mantle_duck; // the way off only fits the ducked box: duck on the way
	qboolean snap; // off a ladder: straight to mantle_dest (x, y) at mantle_top, through what's between
	float    mantle_dest[2];
	qboolean vault; // the mantle is onto an obstacle (VR_StartVault), not off a ladder

	float    press_owed; // units the box was asked to move into the ladder and wasn't yet seen to
	qboolean press_valid; // the press_* of the last command are set
	float    press_away; // units the hand pushed the box back from the ladder this climb, net
	float    press_step; // units the last command's press asked toward the ladder
	float    press_sent; // units the last command sent toward the ladder in all (pull + press, rounded)
	float    press_dir; // the last command's toward-the-ladder sign along press_axis
	int      press_axis; // the ladder's thin axis, 0 or 1
	vec3_t   applied; // how far pm_shared really moved the box for the last climbing command (VR_ClimbApplied)
	qboolean applied_valid; // applied arrived since VR_ClimbPress last looked

	qboolean jump_was_down;
	float    climbed; // units moved by climbing since the last grab, for vr_info
	float    hand_z; // the climbing hand's height in the world, last frame
	float    stick_climbed; // units the stick has climbed since the last rung sound
} vrc;

static void VR_LadderSurvey_f( void );
static void VR_LadderExits_f( void );

/*
Rung sounds

The ladder's own step sound (player/pl_ladder1-4) plays once for each grab of
a rung, hand over hand, like Half-Life: Alyx; PM_UpdateStepSound can't, since
a hanging player has no velocity. Climbing with the stick takes no grabs, so
it sounds one every VR_RUNG_SPACING units climbed instead. Registered with
the map's sounds (VR_ClimbLoadSounds), never loaded while playing.
*/
#define VR_RUNG_SPACING 16.0f // units a stick climb covers per rung sound
#define VR_RUNG_VOLUME  0.45f

static sound_t vr_rung_sounds[4];
static int     vr_rung_last = -1;

void VR_ClimbLoadSounds( void )
{
	static const char *names[4] = { "player/pl_ladder1.wav", "player/pl_ladder2.wav", "player/pl_ladder3.wav", "player/pl_ladder4.wav" };

	for( int i = 0; i < 4; i++ )
		vr_rung_sounds[i] = S_RegisterSound( names[i] );
}

// one rung sound at a point, never the same one twice in a row
static void VR_RungSound( const vec3_t at )
{
	int i = COM_RandomLong( 0, 3 );

	if( i == vr_rung_last )
		i = ( i + 1 ) & 3;
	vr_rung_last = i;
	if( vr_rung_sounds[i] >= 0 )
		S_StartSound( at, 0, CHAN_BODY, vr_rung_sounds[i], VR_RUNG_VOLUME, ATTN_NORM, PITCH_NORM, 0 );
}

void VR_ClimbInit( void )
{
	Cvar_RegisterVariable( &vr_ladders );
	Cvar_RegisterVariable( &vr_mantle );
	Cvar_RegisterVariable( &vr_ladderexits );
	Cmd_AddCommand( "vr_ladder_survey", VR_LadderSurvey_f, "developer check: lists the loaded map's ladders the climbing code finds no way off" );
	Cmd_AddCommand( "vr_ladder_exits", VR_LadderExits_f, "developer check: lists the exit points of every ladder in the loaded map, with the texture under each" );
	vrc.hand = -1;
}

static void VR_ClimbLetGo( void )
{
	vrc.holding[0] = vrc.holding[1] = false;
	vrc.hand = -1;
	vrc.prev_valid = false;
	vrc.mantle = false;
	vrc.press_valid = false;
	vrc.press_owed = 0.0f;
	vrc.press_away = 0.0f;
	VectorClear( vrc.carry );
}

qboolean VR_ClimbHolding( int hand )
{
	return hand >= 0 && hand <= 1 && vrc.holding[hand];
}

qboolean VR_Climbing( void )
{
	return vrc.hand >= 0 || vrc.mantle;
}

// how far a point is outside a box, 0 inside
static float VR_BoxDistance( const vec3_t p, const vec3_t mins, const vec3_t maxs )
{
	vec3_t d;

	for( int i = 0; i < 3; i++ )
		d[i] = p[i] < mins[i] ? mins[i] - p[i] : ( p[i] > maxs[i] ? p[i] - maxs[i] : 0.0f );
	return VectorLength( d );
}

/*
VR_FindLadder

The nearest ladder volume to a point within reach, from the ladders
prediction collected this frame (CL_SetSolidEntities puts every
CONTENTS_LADDER brush in the moveents). Ladders don't rotate, so their
boxes are the volumes. False if none is close enough.
*/
static qboolean VR_FindLadder( const vec3_t p, float reach, int *number, vec3_t absmin, vec3_t absmax )
{
	playermove_t *pm = clgame.pmove;
	float best = reach;
	qboolean found = false;

	if( !pm )
		return false;

	for( int i = 0; i < pm->nummoveent; i++ )
	{
		const physent_t *pe = &pm->moveents[i];
		vec3_t mins, maxs;
		float d;

		if( pe->skin != CONTENTS_LADDER || !pe->model || pe->model->type != mod_brush )
			continue;

		VectorAdd( pe->origin, pe->mins, mins );
		VectorAdd( pe->origin, pe->maxs, maxs );
		d = VR_BoxDistance( p, mins, maxs );
		if( d > best )
			continue;

		best = d;
		*number = pe->info;
		VectorCopy( mins, absmin );
		VectorCopy( maxs, absmax );
		found = true;
	}

	return found;
}

// what VR_FindLanding needs from a trace of the player's standing box
typedef struct
{
	qboolean startsolid;
	float    fraction;
	float    normal_z; // the hit surface's
} vr_ledge_t;

typedef vr_ledge_t (*vr_ledgetrace_t)( const vec3_t start, const vec3_t end );

// a trace of a point, to check that a landing has footing (VR_LandingSupported)
// while the ladder code looks for one; NULL = not checked (mantling onto crates)
static vr_ledgetrace_t vr_support_trace;
static float vr_support_floor; // the floor height under the last landing that passed
static qboolean vr_support_debug; // vr_ladder_exits <entity>: say why landings were turned down

/*
VR_LedgeTrace

The player's box (the hull prediction uses now) moved from start to end
through the world and solid entities, like pm_shared's PM_PlayerTrace.
*/
static vr_ledge_t VR_LedgeTraceHull( const vec3_t start, const vec3_t end, int usehull )
{
	int hull = clgame.pmove->usehull; // whatever pmove or the client DLL's traces left there
	pmtrace_t tr;
	vr_ledge_t out;

	clgame.pmove->usehull = usehull;
	tr = PM_PlayerTraceExt( clgame.pmove, (float *)start, (float *)end, PM_NORMAL,
		clgame.pmove->numphysent, clgame.pmove->physents, -1, NULL );
	clgame.pmove->usehull = hull;
	out.startsolid = tr.startsolid;
	out.fraction = tr.fraction;
	out.normal_z = tr.plane.normal[2];
	return out;
}

// with the player's box as prediction has it now (cl.local.usehull)
static vr_ledge_t VR_LedgeTrace( const vec3_t start, const vec3_t end )
{
	return VR_LedgeTraceHull( start, end, cl.local.usehull );
}

// with the standing box
static vr_ledge_t VR_LedgeTraceStanding( const vec3_t start, const vec3_t end )
{
	return VR_LedgeTraceHull( start, end, 0 );
}

// a point (hull 2)
static vr_ledge_t VR_LedgePointTrace( const vec3_t start, const vec3_t end )
{
	return VR_LedgeTraceHull( start, end, 2 );
}

// with the ducked box
static vr_ledge_t VR_LedgeTraceDucked( const vec3_t start, const vec3_t end )
{
	return VR_LedgeTraceHull( start, end, 1 );
}

// the box bottom's height below its origin, standing or ducked
static float VR_BottomOffset( qboolean ducked )
{
	return ducked ? -18.0f : -36.0f;
}

#define VR_SUPPORT_REACH  8.0f // footing is looked for this far round a landing's middle...
#define VR_SUPPORT_SPREAD 6.0f // ... all at the same height to within this

/*
VR_LandingSupported

A landing the player's box can rest on isn't always somewhere to stand: the
box rests on the thin top of a railing, a light fixture on a wall or a pipe
because the game's boxes are bigger than what they touch. With the box ending
up forward along dir from up and its bottom at bottom, the floor is looked
for with points under its middle and 8 units round it; the middle and three
of the four others must find floor within the landing's drop, none steeper
than walkable, and all of it within VR_SUPPORT_SPREAD of the same height.
Gives the floor's height in vr_support_floor.
*/
static qboolean VR_LandingSupported( const vec3_t up, const vec3_t dir, float forward, float bottom )
{
	static const float spots[5][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { -1.0f, 0.0f }, { 0.0f, 1.0f }, { 0.0f, -1.0f } };
	float lo = 1.0e9f, hi = -1.0e9f, sum = 0.0f;
	int hits = 0;

	for( int i = 0; i < 5; i++ )
	{
		vec3_t from, to;
		vr_ledge_t tr;
		float z;

		from[0] = up[0] + dir[0] * ( forward + spots[i][0] * VR_SUPPORT_REACH ) - dir[1] * spots[i][1] * VR_SUPPORT_REACH;
		from[1] = up[1] + dir[1] * ( forward + spots[i][0] * VR_SUPPORT_REACH ) + dir[0] * spots[i][1] * VR_SUPPORT_REACH;
		from[2] = bottom + 4.0f;
		VectorCopy( from, to );
		to[2] = bottom - VR_LANDING_DROP - 4.0f;

		tr = vr_support_trace( from, to );
		if( tr.startsolid || tr.fraction >= 1.0f || tr.normal_z < 0.7f )
		{
			if( vr_support_debug )
				Con_Printf( "  turned down: box bottom %.0f at (%.0f %.0f), spot %d (%.0f %.0f): %s\n", bottom, up[0] + dir[0] * forward, up[1] + dir[1] * forward,
					i, from[0], from[1], tr.startsolid ? "inside something" : ( tr.fraction >= 1.0f ? "no floor" : "too steep" ));
			if( i == 0 )
				return false; // nothing under the middle
			continue;
		}

		z = from[2] + ( to[2] - from[2] ) * tr.fraction;
		lo = Q_min( lo, z );
		hi = Q_max( hi, z );
		sum += z;
		hits++;
	}

	if( hits < 4 || hi - lo > VR_SUPPORT_SPREAD )
	{
		if( vr_support_debug )
			Con_Printf( "  turned down: box bottom %.0f at (%.0f %.0f): %d of 5 spots, floor heights %.0f..%.0f\n", bottom,
				up[0] + dir[0] * forward, up[1] + dir[1] * forward, hits, lo, hi );
		return false;
	}

	vr_support_floor = sum / hits;
	return true;
}

/*
VR_FindLanding

Somewhere to stand along dir (horizontal, unit length) for the player's
box at start (bottom_ofs from its origin to its bottom), traced with
trace: the box is moved up or down to a box bottom lift_from..lift_to
above where it is now (a step at a time, from the lowest), then forward
up to reach units; the first place on the way with floor under it, at
most VR_LANDING_DROP below, is a landing, if the box can go
VR_LANDING_FOOTING further onto it, or onto it up to a wall (a narrow
ledge at the top of a ladder). Gives the box bottom height to move to first and how far forward to
go from there; false if there's nowhere (a ceiling, a wall, a drop).
*/
static qboolean VR_FindLanding( vr_ledgetrace_t trace, const vec3_t start, float bottom_ofs, const vec3_t dir,
	float lift_from, float lift_to, float reach, float *top, float *forward )
{
	vec3_t up, ahead, p, below;
	vr_ledge_t tr;

	if( trace( start, start ).startsolid )
		return false;

	for( float lift = lift_from; lift <= lift_to; lift += VR_MANTLE_LIFT_STEP )
	{
		float avail;

		VectorCopy( start, up );
		up[2] += lift;

		tr = trace( start, up );
		if( tr.startsolid || tr.fraction < 1.0f )
		{
			if( lift > 0.0f )
				return false; // a ceiling: no higher than this
			continue; // the floor: not that low
		}

		// the run goes on past reach, so floor found at the end of it can still have footing
		VectorMA( up, reach + VR_LANDING_FOOTING, dir, ahead );
		tr = trace( up, ahead );
		if( tr.startsolid )
			continue;
		avail = tr.fraction * ( reach + VR_LANDING_FOOTING );

		for( float d = VR_MANTLE_LIFT_STEP; d <= Q_min( avail, reach ); d += VR_MANTLE_LIFT_STEP )
		{
			VectorMA( up, d, dir, p );
			VectorCopy( p, below );
			below[2] -= VR_LANDING_DROP;
			tr = trace( p, below );
			if( tr.startsolid || tr.fraction >= 1.0f || tr.normal_z < 0.7f )
				continue;

			if( d + VR_LANDING_FOOTING > avail )
			{
				// a narrow ledge: fine if it goes on to a wall (the run ended on
				// something, with floor still under the box there), not a lip over a drop
				VectorMA( up, avail, dir, p );
				VectorCopy( p, below );
				below[2] -= VR_LANDING_DROP;
				tr = trace( p, below );
				if( tr.startsolid || tr.fraction >= 1.0f || tr.normal_z < 0.7f )
					continue;
			}

			*top = up[2] + bottom_ofs;
			*forward = Q_min( d + VR_LANDING_FOOTING, avail );
			if( vr_support_trace )
			{
				// the box's middle is at the ledge's edge there: further onto it, up to
				// the free run's end, is where the footing is looked for. Somewhere the
				// box rests but nobody could stand (a railing, a light fixture) has none
				float f = *forward;
				qboolean standable = VR_LandingSupported( up, dir, f, *top );

				for( float extra = VR_SUPPORT_REACH; !standable && extra <= 2.0f * VR_SUPPORT_REACH && f < avail; extra += VR_SUPPORT_REACH )
				{
					f = Q_min( *forward + extra, avail );
					standable = VR_LandingSupported( up, dir, f, *top );
				}

				if( !standable )
					continue;
				*forward = f;
			}
			return true;
		}
	}

	return false;
}

// carries the player to a landing VR_FindLanding found: up or down to the
// box bottom top, then forward along dir
static void VR_StartMantle( const vec3_t dir, float top, float forward, qboolean duck, const char *what )
{
	VectorCopy( dir, vrc.mantle_dir );
	vrc.mantle_top = top;
	vrc.mantle_forward = forward;
	vrc.mantle = true;
	vrc.mantle_duck = duck;
	vrc.mantle_start = host.realtime;
	vrc.mantle_done = 0.0f;
	vrc.vault = false;
	vrc.snap = true;
	vrc.mantle_dest[0] = cl.simorg[0] + dir[0] * forward;
	vrc.mantle_dest[1] = cl.simorg[1] + dir[1] * forward;
	Con_Reportf( "VR: %s ladder %d%s: box bottom to %.1f (ladder top %.1f), %.0f units toward %.0f degrees\n",
		what, vrc.ladder, duck ? ", ducking" : "", top, vrc.absmax[2], forward, RAD2DEG( atan2f( dir[1], dir[0] )));
}

/*
VR_LandingEitherHull

VR_FindLanding from where the box is now, with the player's box as it is,
then, if that finds nothing and the player is standing, with the ducked
box (ducking in the air keeps the origin, so it's tried from the same
one): many ladders lead into vents. lift is from the box bottom as it is.
*/
static qboolean VR_LandingEitherHull( const vec3_t dir, float lift_from, float lift_to, float reach, float *top, float *forward, qboolean *duck )
{
	qboolean ducked = cl.local.usehull == 1;
	float shift = VR_BottomOffset( true ) - VR_BottomOffset( ducked ); // the ducked bottom above the current one

	// a landing found with the ducked box needs the duck held all the way,
	// even if the player is ducked already (they'd stand up in the air)
	*duck = ducked;
	if( VR_FindLanding( VR_LedgeTrace, cl.simorg, VR_BottomOffset( ducked ), dir, lift_from, lift_to, reach, top, forward ))
		return true;
	if( ducked || !VR_FindLanding( VR_LedgeTraceDucked, cl.simorg, VR_BottomOffset( true ), dir,
		lift_from - shift, lift_to - shift, reach, top, forward ))
		return false;
	*duck = true;
	return true;
}

// with the standing box, then the ducked one (many ladders lead into vents),
// both from origin; stand_ofs is the standing box bottom's offset from it
static qboolean VR_LandingStandingOrDucked( vr_ledgetrace_t stand, vr_ledgetrace_t ducked, const vec3_t origin, float stand_ofs,
	const vec3_t dir, float lift_from, float lift_to, float reach, float *top, float *forward, qboolean *duck )
{
	float shift = VR_BottomOffset( true ) - stand_ofs;

	*duck = false;
	if( VR_FindLanding( stand, origin, stand_ofs, dir, lift_from, lift_to, reach, top, forward ))
		return true;
	if( !VR_FindLanding( ducked, origin, VR_BottomOffset( true ), dir, lift_from - shift, lift_to - shift, reach, top, forward ))
		return false;
	*duck = true;
	return true;
}

/*
VR_HangFit

Where the box hangs on one side of a ladder (axis, sign: the side's
outward direction) with its bottom at b, h being the box's half height:
across the ladder's thin side, drawn in up to the far face like
VR_ClimbPress, or as far as it fits; at its ends, just beside it. Where
neither fits (a ladder in the corner of a round manhole), further out or
off to one side, within the arm's reach, as a player would hang. False
if it fits nowhere there.
*/
static qboolean VR_HangFit( vr_ledgetrace_t trace, float h, const vec3_t mins, const vec3_t maxs, int axis, int sign, float b, vec3_t p )
{
	static const float aside[] = { 0.0f, 4.0f, -4.0f, 8.0f, -8.0f, 12.0f, -12.0f, 16.0f, -16.0f };
	int thin = ( maxs[0] - mins[0] <= maxs[1] - mins[1] ) ? 0 : 1, other = !axis;
	float beside = sign > 0 ? maxs[axis] + 16.0f + VR_HANG_GAP : mins[axis] - 16.0f - VR_HANG_GAP;
	float in = axis == thin ? maxs[axis] - mins[axis] + VR_HANG_GAP : 0.0f;
	vec3_t center;

	VectorAverage( mins, maxs, center );
	VectorCopy( center, p );
	p[2] = b + h;
	for( int a = 0; a < ARRAYSIZE( aside ); a++ )
	{
		p[other] = center[other] + aside[a];
		for( float back = in; back >= -VR_HANG_OUT; back -= 1.0f )
		{
			p[axis] = beside - sign * back;
			if( !trace( p, p ).startsolid )
				return true;
		}
	}
	p[other] = center[other];
	p[axis] = beside;
	return false;
}

/*
Exit points

Half-Life: Alyx's ladders have fixed places to get off, so the player always
ends up in the right one. Here they're worked out from the map: for one side
of a ladder, the box is hung where it hangs while climbing (VR_HangFit) at
every height along it, and from each the searches for a way off run in a
fixed order that doesn't depend on where the head faces or where the body
is (away from the ladder, along it both ways, into it; over the top: into it
first). A landing found at several heights, the same way, is one exit with
the heights it works from; letting go within VR_EXIT_CAPTURE of them takes
it, to the same place every time. The way over the top is one more exit.
The scan is one height a frame while a hand holds on (VR_ExitsStep), a few
dozen box traces each, so no frame stalls; a table that hasn't reached
the player's height yet isn't used, and the old search from the body's
place (VR_ClimbMantle, VR_ClimbDismount) does it, as it does for a ladder
where the scan finds nothing. The survey shows the same table
(vr_ladder_survey <entity>).
*/
typedef struct
{
	vec3_t   dir; // horizontal, unit length
	float    top; // the box bottom to rise to
	float    forward; // then this far along dir, from where the box hung
	vec3_t   dest; // where the box's origin ends up (x, y)
	float    floor; // the floor there, for the marker
	qboolean duck; // only the ducked box fits
	float    lo, hi; // the box bottoms it was found from
	int      rank; // which way: 0 away from the ladder, 1 and 2 along it, 3 into it
} vr_exit_t;

typedef struct
{
	qboolean active; // started
	qboolean done; // every height scanned
	int      ladder, servercount; // what it was made for
	vec3_t   mins, maxs; // the ladder
	int      axis, sign; // the side
	float    next; // the next box bottom to scan
	qboolean relaxed; // the scan went round again for a way over the top without the footing check (see VR_ExitsStepInner)
	qboolean has_top;
	vr_exit_t top; // over the top of the ladder
	vr_exit_t side[VR_EXIT_MAX]; // getting off partway (the floor too)
	int      sides;
	float    step_ms; // the slowest step so far, for vr_info
} vr_exits_t;

static vr_exits_t vrx;

static void VR_ExitsStart( vr_exits_t *x, const vec3_t mins, const vec3_t maxs, int axis, int sign )
{
	memset( x, 0, sizeof( *x ));
	VectorCopy( mins, x->mins );
	VectorCopy( maxs, x->maxs );
	x->axis = axis;
	x->sign = sign;
	x->next = mins[2] - 16.0f; // as low as the survey starts
	x->active = true;
}

// the exit's fixed direction: 0 away from the ladder, 1 and 2 along it, 3 into it
static void VR_ExitDir( const vr_exits_t *x, int d, vec3_t dir )
{
	VectorClear( dir );
	if( d == 0 || d == 3 )
		dir[x->axis] = d == 0 ? (float)x->sign : (float)-x->sign;
	else dir[!x->axis] = d == 1 ? 1.0f : -1.0f;
}

static void VR_ExitSet( vr_exit_t *e, vr_ledgetrace_t trace, float h, const vec3_t p, const vec3_t dir, float top, float forward, qboolean duck, float b )
{
	vec3_t from, to;
	vr_ledge_t tr;

	VectorCopy( dir, e->dir );
	e->top = top;
	e->forward = forward;
	e->dest[0] = p[0] + dir[0] * forward;
	e->dest[1] = p[1] + dir[1] * forward;
	e->dest[2] = 0.0f;
	e->duck = duck;
	e->lo = e->hi = b;

	// the floor under the landing: the box dropped from its landing height until it rests
	from[0] = e->dest[0];
	from[1] = e->dest[1];
	from[2] = top + ( duck ? 18.0f : h );
	VectorCopy( from, to );
	to[2] -= VR_LANDING_DROP + 4.0f;
	tr = trace( from, to );
	e->floor = vr_support_trace ? vr_support_floor : ( tr.startsolid || tr.fraction >= 1.0f ? top : top - ( VR_LANDING_DROP + 4.0f ) * tr.fraction );
}

// the last exit added may be a second way off at the ladder's foot: only one
// is kept there, the one straight back from the ladder before those to the side
static void VR_ExitsOneAtBottom( vr_exits_t *x )
{
	vr_exit_t *e = &x->side[x->sides - 1];

	if( e->floor > x->mins[2] + VR_EXIT_BOTTOM )
		return;

	for( int i = 0; i < x->sides - 1; i++ )
	{
		vr_exit_t *other = &x->side[i];

		if( other->floor > x->mins[2] + VR_EXIT_BOTTOM || other->rank == e->rank )
			continue;
		if( other->rank > e->rank )
			*other = *e;
		x->sides--;
		return;
	}
}

/*
VR_ExitsStep

Scans one more height of x's side with the standing box (h is its half
height) and, where the way off needs it, the ducked one. True when
every height is done.
*/
static qboolean VR_ExitsStepInner( vr_exits_t *x, vr_ledgetrace_t stand, vr_ledgetrace_t ducked, float h )
{
	static const int top_order[4] = { 3, 1, 2, 0 }; // over the top: into the ladder first
	static const int side_order[4] = { 0, 1, 2, 3 }; // letting go: away from it first
	vec3_t p, dir;
	float b = x->next, top, forward;
	qboolean duck;

	if( x->done )
		return true;
	if( b > x->maxs[2] )
	{
		// no way off that has footing: some ladders end at a strip of ledge narrower
		// than the player (the box rests on it, which is how the game itself lets the
		// player off), the only way off there is. Once round again without the check.
		qboolean up = x->has_top;

		for( int i = 0; i < x->sides; i++ )
			up = up || x->side[i].lo > x->mins[2] + 48.0f;

		if( !up && !x->relaxed )
		{
			x->relaxed = true;
			x->next = x->mins[2] - 16.0f;
			return false;
		}
		x->done = true;
		return true;
	}
	x->next += VR_HANG_STEP;

	if( !VR_HangFit( stand, h, x->mins, x->maxs, x->axis, x->sign, b, p ))
		return false;

	if( x->relaxed )
		vr_support_trace = NULL; // the wrapper puts it back

	if( !x->has_top && b + VR_HANG_HEAD > x->maxs[2] + VR_MANTLE_HEAD )
	{
		for( int i = 0; i < 4; i++ )
		{
			VR_ExitDir( x, top_order[i], dir );
			if( VR_LandingStandingOrDucked( stand, ducked, p, -h, dir, 0.0f, Q_max( 0.0f, x->maxs[2] + VR_MANTLE_LIFT_MAX - b ),
				VR_MANTLE_REACH, &top, &forward, &duck ))
			{
				VR_ExitSet( &x->top, duck ? ducked : stand, h, p, dir, top, forward, duck, b );
				x->top.rank = top_order[i];
				x->has_top = true;
				break;
			}
		}
	}

	// the second round's landings partway are for the ladder's faces, where the
	// player hangs, not its narrow ends: there the strict round's are all there is
	if( x->relaxed && x->axis != ( ( x->maxs[0] - x->mins[0] <= x->maxs[1] - x->mins[1] ) ? 0 : 1 ))
		return false;

	for( int i = 0; i < 4; i++ )
	{
		VR_ExitDir( x, side_order[i], dir );
		if( !VR_LandingStandingOrDucked( stand, ducked, p, -h, dir, -VR_DISMOUNT_BELOW, VR_DISMOUNT_ABOVE,
			VR_DISMOUNT_REACH, &top, &forward, &duck ))
			continue;

		// the landing the last height found, the same way: one exit
		int j;

		for( j = 0; j < x->sides; j++ )
		{
			vr_exit_t *e = &x->side[j];

			if( DotProduct( e->dir, dir ) > 0.99f && fabsf( e->top - top ) <= VR_EXIT_MERGE && b - e->hi <= 2.0f * VR_HANG_STEP )
			{
				e->lo = Q_min( e->lo, b );
				e->hi = Q_max( e->hi, b );
				break;
			}
		}
		if( j == x->sides && x->sides < VR_EXIT_MAX )
		{
			VR_ExitSet( &x->side[x->sides], duck ? ducked : stand, h, p, dir, top, forward, duck, b );
			x->side[x->sides++].rank = side_order[i];
			VR_ExitsOneAtBottom( x );
		}
	}

	return false;
}

// the same with landings checked for footing (point is the trace of a point)
static qboolean VR_ExitsStep( vr_exits_t *x, vr_ledgetrace_t stand, vr_ledgetrace_t ducked, vr_ledgetrace_t point, float h )
{
	qboolean done;

	vr_support_trace = point;
	done = VR_ExitsStepInner( x, stand, ducked, h );
	vr_support_trace = NULL;
	return done;
}

// the exits cover the box bottom b (what's scanned reaches VR_EXIT_CAPTURE above it)
static qboolean VR_ExitsKnown( const vr_exits_t *x, float b )
{
	return x->active && ( x->done || x->next > b + VR_EXIT_CAPTURE );
}

static float vr_exit_look[2]; // the way the head faces (x, y, unit), set each frame by VR_UpdateClimb

// how far the box bottom b is from an exit's heights (the way over the top
// stays open above the height it was found from)
static float VR_ExitHeightGap( const vr_exits_t *x, const vr_exit_t *e, float b )
{
	if( b < e->lo )
		return e->lo - b;
	return ( e != &x->top && b > e->hi ) ? b - e->hi : 0.0f;
}

// the exit the box bottom b takes when it lets go: the one the player faces
// (within VR_EXIT_LOOK in height, 60 degrees either side), else the one whose
// heights are nearest, within VR_EXIT_CAPTURE
static const vr_exit_t *VR_ExitsPick( const vr_exits_t *x, float b )
{
	const vr_exit_t *best = NULL, *faced = NULL;
	float best_d = VR_EXIT_CAPTURE + 0.1f, best_score = -1.0f;

	for( int i = x->has_top ? -1 : 0; i < x->sides; i++ )
	{
		const vr_exit_t *e = i < 0 ? &x->top : &x->side[i];
		float d = VR_ExitHeightGap( x, e, b );
		float to[2] = { e->dest[0] - cl.simorg[0], e->dest[1] - cl.simorg[1] };
		float len = sqrtf( to[0] * to[0] + to[1] * to[1] ), c;
		float ranked = d + 0.01f * e->rank; // equally near: away from the ladder first

		if( d <= VR_EXIT_CAPTURE && ranked < best_d )
		{
			best_d = ranked;
			best = e;
		}

		if( d > VR_EXIT_LOOK || len < 1.0f )
			continue;

		c = ( to[0] * vr_exit_look[0] + to[1] * vr_exit_look[1] ) / len;
		if( c > 0.5f && c - 0.002f * d > best_score )
		{
			best_score = c - 0.002f * d;
			faced = e;
		}
	}

	return faced ? faced : best;
}

/*
VR_StartVault

Like Half-Life: Alyx's mantling: standing in front of a crate or another
obstacle between step and chest height (VR_VAULT_MIN..VR_VAULT_MAX above
the box bottom) with room on top, the right stick pushed up climbs onto
it, carried by the ladders' mantle (up, then forward, VR_CMDF_CLIMB).
Looks along yaw (where the head faces, in the world) with the standing
box, then with the ducked one (an opening at waist height). The landing
is VR_FindLanding's, tried one lift at a time from the lowest, so a step
in front of a higher crate doesn't stop the search; the box is carried
just above the obstacle's top when the way forward is clear there, so
it doesn't drop onto it. Once, on the flick: a few dozen box traces.
*/
qboolean VR_StartVault( float yaw )
{
	vec3_t dir;

	if( !vr_mantle.value || VR_Climbing( ) || cls.state != ca_active || cls.key_dest != key_game
		|| cl.local.health <= 0 || cl.intermission || cl_nopred.value
		|| cl.local.onground == -1 || cl.local.usehull != 0 || !clgame.pmove )
		return false;

	dir[0] = cosf( DEG2RAD( yaw ));
	dir[1] = sinf( DEG2RAD( yaw ));
	dir[2] = 0.0f;

	for( int ducked = 0; ducked < 2; ducked++ )
	{
		vr_ledgetrace_t trace = ducked ? VR_LedgeTraceDucked : VR_LedgeTrace;
		float bottom_ofs = VR_BottomOffset( ducked );
		float shift = VR_BottomOffset( true ) - VR_BottomOffset( false ); // the ducked box's bottom sits this much higher
		float bottom = cl.simorg[2] + VR_BottomOffset( false ); // where the player stands

		for( float lift = VR_VAULT_MIN; lift <= VR_VAULT_MAX + VR_LANDING_DROP; lift += VR_MANTLE_LIFT_STEP )
		{
			float l = ducked ? lift - shift : lift; // VR_FindLanding's lift is from this box's bottom
			float top, forward, floor_z;
			vec3_t p, below, low, ahead;
			vr_ledge_t tr;

			if( !VR_FindLanding( trace, cl.simorg, bottom_ofs, dir, l, l, VR_VAULT_REACH, &top, &forward ))
				continue;

			// the obstacle's top, under where the box ends up
			VectorCopy( cl.simorg, p );
			p[2] += l;
			VectorMA( p, forward, dir, p );
			VectorCopy( p, below );
			below[2] -= VR_LANDING_DROP;
			tr = trace( p, below );
			if( tr.startsolid || tr.fraction >= 1.0f )
				continue;
			floor_z = p[2] + bottom_ofs - tr.fraction * VR_LANDING_DROP;
			if( floor_z - bottom < VR_VAULT_MIN || floor_z - bottom > VR_VAULT_MAX )
				continue; // a step (walked up anyway), or too high

			// just above the top, if the way forward is clear that low too
			VectorCopy( cl.simorg, low );
			low[2] += floor_z + VR_MANTLE_CLEAR - ( cl.simorg[2] + bottom_ofs );
			VectorMA( low, forward, dir, ahead );
			if( low[2] < cl.simorg[2] + l )
			{
				tr = trace( cl.simorg, low );
				if( !tr.startsolid && tr.fraction >= 1.0f && trace( low, ahead ).fraction >= 1.0f )
					top = floor_z + VR_MANTLE_CLEAR;
			}

			VectorCopy( dir, vrc.mantle_dir );
			vrc.mantle_top = top;
			vrc.mantle_forward = forward;
			vrc.mantle = true;
			vrc.mantle_duck = ducked;
			vrc.mantle_start = host.realtime;
			vrc.mantle_done = 0.0f;
			vrc.vault = true;
			vrc.snap = false;
			VectorClear( vrc.carry );
			VR_HapticPlay( VR_HAPTIC_BOTH, VR_HAP_GRAB, 0.7f );
			Con_Reportf( "VR: mantling onto an obstacle %.1f units up%s: box bottom to %.1f, %.0f units toward %.0f degrees\n",
				floor_z - bottom, ducked ? ", ducking" : "", top, forward, yaw );
			return true;
		}
	}

	Con_Reportf( "VR: nothing to mantle onto toward %.0f degrees\n", yaw );
	return false;
}

// carries the player straight to an exit point, the place it was found at
static void VR_StartExit( const vr_exit_t *e, const char *what )
{
	VR_StartMantle( e->dir, e->top, e->forward, e->duck, what );
	vrc.mantle_dest[0] = e->dest[0];
	vrc.mantle_dest[1] = e->dest[1];
}

// the exits belong to the ladder held now, on the side the player is on, in this map
static qboolean VR_ExitsCurrent( void )
{
	return vrx.active && vrx.ladder == vrc.ladder && vrx.servercount == cl.servercount
		&& VectorCompare( vrx.mins, vrc.absmin ) && VectorCompare( vrx.maxs, vrc.absmax );
}

// the scan of this ladder's side is done and found no way off above the floor,
// even without the footing check: the old searches go without it too then
static qboolean VR_ExitsUseless( void )
{
	if( !VR_ExitsCurrent( ) || !vrx.done || vrx.has_top )
		return false;
	for( int i = 0; i < vrx.sides; i++ )
		if( vrx.side[i].lo > vrx.mins[2] + 48.0f )
			return false;
	return true;
}

/*
VR_ClimbMantle

The player let go with the head above the ladder's top, before the exit
scan had a way over: finds one from where the box is now to a little above
the ladder's top (some ladders go on above their ledge), away from where
the player hangs, toward the ladder's middle, or where the head faces.
Nothing moves if there's none (the ladder ends under a ceiling).
*/
static void VR_ClimbMantle( float head_yaw )
{
	float bottom = cl.simorg[2] + VR_BottomOffset( cl.local.usehull == 1 );
	vec3_t center, dirs[2];
	float len, top, forward;
	qboolean duck;
	int i;

	// the ladder's own way over the top, the same every time
	if( VR_ExitsCurrent( ) && vrx.has_top )
	{
		VR_StartExit( &vrx.top, "climbing over the top of" );
		return;
	}

	VectorAverage( vrc.absmin, vrc.absmax, center );
	dirs[0][0] = center[0] - cl.simorg[0];
	dirs[0][1] = center[1] - cl.simorg[1];
	dirs[0][2] = 0.0f;
	len = VectorLength( dirs[0] );
	dirs[1][0] = cosf( DEG2RAD( head_yaw ));
	dirs[1][1] = sinf( DEG2RAD( head_yaw ));
	dirs[1][2] = 0.0f;

	if( len < 4.0f )
		VectorCopy( dirs[1], dirs[0] ); // inside the ladder's volume
	else VectorScale( dirs[0], 1.0f / len, dirs[0] );

	for( i = 0; i < 2; i++ )
	{
		// from where the box is now: some ladders go on above their ledge
		if( VR_LandingEitherHull( dirs[i], 0.0f, Q_max( 0.0f, vrc.absmax[2] + VR_MANTLE_LIFT_MAX - bottom ),
			VR_MANTLE_REACH, &top, &forward, &duck ))
		{
			VR_StartMantle( dirs[i], top, forward, duck, "climbing over the top of" );
			return;
		}
	}

	Con_Reportf( "VR: no way over the top of ladder %d\n", vrc.ladder );
}

/*
VR_ClimbDismount

The last hand let go of the ladder. Many ladders are left from the side
or backwards, onto a landing beside the shaft at about the height the
player hangs at (the ladder goes on above it). If there's one within
VR_DISMOUNT_REACH where the head faces, or else straight back from the
ladder (the original game's way off: walking backwards), or to either
side along it, the player is carried onto it like climbing over the top;
otherwise the player drops as normal. At most four directions of a few
box traces each, once, on the frame the hands let go.
*/
static void VR_ClimbDismount( float head_yaw, float head_z )
{
	vec3_t dirs[4], center, back;
	float top, forward, len;
	qboolean duck;

	// pulled up over the top before the scan got there: the search for the way over it
	if( head_z > vrc.absmax[2] + VR_MANTLE_HEAD && !( VR_ExitsCurrent( ) && vrx.has_top ))
	{
		VR_ClimbMantle( head_yaw );
		if( vrc.mantle )
			return;
	}

	// the ladder's exit points, once the scan has reached the player's height:
	// the one faced or the nearest, or the drop if none is near
	if( VR_ExitsCurrent( ) && ( vrx.sides || vrx.has_top ))
	{
		float b = cl.simorg[2] - 36.0f; // the standing box bottom, whatever the player's box is now

		if( VR_ExitsKnown( &vrx, b ))
		{
			const vr_exit_t *e = VR_ExitsPick( &vrx, b );

			if( e )
				VR_StartExit( e, "stepping off" );
			else Con_Reportf( "VR: no exit point near box bottom %.1f of ladder %d, dropping\n", b, vrc.ladder );
			return;
		}
	}

	dirs[0][0] = cosf( DEG2RAD( head_yaw ));
	dirs[0][1] = sinf( DEG2RAD( head_yaw ));
	dirs[0][2] = 0.0f;

	// back from the ladder; inside its volume, back from where the head faces
	VectorAverage( vrc.absmin, vrc.absmax, center );
	back[0] = cl.simorg[0] - center[0];
	back[1] = cl.simorg[1] - center[1];
	back[2] = 0.0f;
	if(( len = VectorLength( back )) > 4.0f )
		VectorScale( back, 1.0f / len, back );
	else VectorScale( dirs[0], -1.0f, back );

	VectorCopy( back, dirs[1] );
	dirs[2][0] = -back[1]; dirs[2][1] = back[0]; dirs[2][2] = 0.0f; // along the ladder, both ways
	dirs[3][0] = back[1]; dirs[3][1] = -back[0]; dirs[3][2] = 0.0f;

	for( int i = 0; i < 4; i++ )
	{
		if( VR_LandingEitherHull( dirs[i], -VR_DISMOUNT_BELOW, VR_DISMOUNT_ABOVE, VR_DISMOUNT_REACH, &top, &forward, &duck ))
		{
			VR_StartMantle( dirs[i], top, forward, duck, "stepping off" );
			return;
		}
	}
}

/*
VR_UpdateClimb

Once per rendered frame, from VR_UpdateHands after both hands are placed:
takes hold and lets go. tracked are the controllers in the world, drawn
the hands as drawn (kept out of walls: a ladder against a wall is thin,
and a hand pushed into the wall has its controller past the ladder),
head the head center; left_busy says the left hand already holds something
(ammo, the gun's grab point), so its grip isn't for the ladder.
*/
void VR_UpdateClimb( const qboolean valid[2], const vec3_t tracked[2], const vec3_t drawn[2], const vec3_t head, float head_yaw, qboolean left_busy )
{
	qboolean allowed = cls.state == ca_active && cls.key_dest == key_game
		&& cl.local.health > 0 && !cl.intermission && !cl_nopred.value;

	vr_exit_look[0] = cosf( DEG2RAD( head_yaw ));
	vr_exit_look[1] = sinf( DEG2RAD( head_yaw ));

	if( !allowed )
	{
		VR_ClimbLetGo( );
		vrc.squeeze_down[0] = vrc.squeeze_down[1] = true;
		return;
	}

	if( vrc.mantle )
	{
		if( host.realtime - vrc.mantle_start > VR_MANTLE_TIMEOUT )
		{
			Con_Reportf( "VR: %s%s\n", vrc.vault ? "the mantle was blocked" : "the way off the ladder is blocked",
				vrc.hand >= 0 ? ", holding on" : "" );
			vrc.mantle = false;
			vrc.prev_valid = false;
		}
		return;
	}

	// the original ladders: only mantling onto obstacles uses this
	if( !vr_ladders.value )
	{
		VR_ClimbLetGo( );
		return;
	}

	qboolean was_climbing = vrc.hand >= 0;
	qboolean opened = false; // a hand let go on purpose this frame, not pulled off or lost

	for( int hand = 0; hand < 2; hand++ )
	{
		float trigger, squeeze;
		int number;
		vec3_t mins, maxs;

		VR_HandFingers( hand, &trigger, &squeeze );

		if( vrc.holding[hand] )
		{
			// let go: the grip opened, or the hand was pulled away (the player got stuck)
			float away = Q_min( VR_BoxDistance( tracked[hand], vrc.absmin, vrc.absmax ),
				VR_BoxDistance( drawn[hand], vrc.absmin, vrc.absmax ));

			if( !valid[hand] || squeeze < VR_CLIMB_LET_GO || away > VR_LADDER_BREAK )
			{
				Con_Reportf( "VR: the %s hand let go of ladder %d (%s)\n", hand == VR_HAND_LEFT ? "left" : "right", vrc.ladder,
					!valid[hand] ? "not tracked" : squeeze < VR_CLIMB_LET_GO ? "grip opened" : "pulled away" );
				opened |= valid[hand] && squeeze < VR_CLIMB_LET_GO;
				vrc.holding[hand] = false;
				if( vrc.hand == hand )
				{
					// the other hand climbs on from where it is now
					vrc.hand = vrc.holding[!hand] ? !hand : -1;
					vrc.prev_valid = false;
				}
			}
		}
		else if( valid[hand] && !vrc.squeeze_down[hand] && squeeze >= VR_CLIMB_HOLD
			&& !( hand == VR_HAND_LEFT && left_busy )
			&& ( VR_FindLadder( drawn[hand], VR_LADDER_REACH, &number, mins, maxs )
			|| VR_FindLadder( tracked[hand], VR_LADDER_REACH, &number, mins, maxs )))
		{
			qboolean fresh = vrc.hand < 0;

			if( fresh )
			{
				vrc.climbed = 0.0f;
				vrc.press_valid = false;
				vrc.press_owed = 0.0f;
				vrc.press_away = 0.0f;
			}
			vrc.holding[hand] = true;
			vrc.hand = hand; // the newest grip climbs
			vrc.prev_valid = false;
			vrc.ladder = number;
			VectorCopy( mins, vrc.absmin );
			VectorCopy( maxs, vrc.absmax );
			VR_HapticPlay( hand, VR_HAP_GRAB, 1.0f );
			VR_RungSound( drawn[hand] );
			vrc.stick_climbed = 0.0f;

			if( fresh )
			{
				// the side the player is on: where the box hangs, so which exits apply
				vec3_t center;
				float dx, dy;
				int axis, sign;

				VectorAverage( mins, maxs, center );
				dx = ( cl.simorg[0] - center[0] ) / ( ( maxs[0] - mins[0] ) * 0.5f + 16.0f );
				dy = ( cl.simorg[1] - center[1] ) / ( ( maxs[1] - mins[1] ) * 0.5f + 16.0f );
				axis = fabsf( dx ) >= fabsf( dy ) ? 0 : 1;
				sign = ( axis ? dy : dx ) >= 0.0f ? 1 : -1;

				if( !VR_ExitsCurrent( ) || vrx.axis != axis || vrx.sign != sign )
				{
					VR_ExitsStart( &vrx, mins, maxs, axis, sign );
					vrx.ladder = number;
					vrx.servercount = cl.servercount;
				}
			}
		}

		if( squeeze >= VR_CLIMB_HOLD )
			vrc.squeeze_down[hand] = true;
		else if( squeeze < VR_CLIMB_LET_GO )
			vrc.squeeze_down[hand] = false;
	}

	// the last hand let go: step off onto a landing where the head faces, if there's one
	if( vrc.hand < 0 )
	{
		if( was_climbing && opened )
		{
			vr_support_trace = VR_ExitsUseless( ) ? NULL : VR_LedgePointTrace;
			VR_ClimbDismount( head_yaw, head[2] );
			vr_support_trace = NULL;
		}
		return;
	}

	vrc.hand_z = Q_max( tracked[vrc.hand][2], drawn[vrc.hand][2] );

	// the ladder's exit points, one height a frame
	if( VR_ExitsCurrent( ) && !vrx.done )
	{
		double t = Sys_DoubleTime( );

		VR_ExitsStep( &vrx, VR_LedgeTraceStanding, VR_LedgeTraceDucked, VR_LedgePointTrace, 36.0f );
		vrx.step_ms = Q_max( vrx.step_ms, (float)(( Sys_DoubleTime( ) - t ) * 1000.0 ));
	}
}

// rounds toward zero to the netcode's 1/8 unit (delta.lst, impact_position
// multiplier 8), keeping what was cut off for the next command
static void VR_ClimbSend( usercmd_t *cmd, const vec3_t move )
{
	float *out = VR_CMD_ROOMMOVE( cmd );

	for( int i = 0; i < 3; i++ )
	{
		float v = move[i] + vrc.carry[i];

		out[i] = (int)( v * 8.0f ) / 8.0f;
		vrc.carry[i] = v - out[i];
	}
	vrc.climbed += VectorLength( out );
}

/*
VR_ClimbPress

While a hand holds on, draws the box into the ladder's volume up to its
far face, as Half-Life's own ladders hold the player: many ladders run
through hoops (a safety cage) or a hatch only that fits, while the
hands hold on at arm's length. Only across the ladder's thin side, when
the box is in front of it (not beside its end). The head stays where it
is: when the box moved exactly as sent (pm_shared's answer,
VR_ClimbApplied), the press part goes into the room scale gap
(VR_RoomShift), so the view doesn't slide, while the hands' own pull
moves the head with the box. A pull toward the ladder the box couldn't
follow (it's against the wall behind the ladder) still takes the head
toward it, up to VR_CLIMB_HEAD_AHEAD ahead of the box center: the head
goes where the hands pulled it, so it never drifts away from the ladder
push by push. What's asked for but not seen (the box is blocked) is at
most VR_CLIMB_PRESS_OWED, and leaks away. Once the hand pushes the box back from the ladder (more than
VR_CLIMB_PRESS_YIELD, net), it stops for the rest of the climb: the
player leans back as far as the arm takes them.
*/
static void VR_ClimbPress( float dt, vec3_t move )
{
	int axis = ( vrc.absmax[0] - vrc.absmin[0] <= vrc.absmax[1] - vrc.absmin[1] ) ? 0 : 1, other = !axis;
	float o = cl.simorg[axis], lo = vrc.absmin[axis], hi = vrc.absmax[axis];
	float dir = ( o < ( lo + hi ) * 0.5f ) ? 1.0f : -1.0f;
	float left = dir > 0.0f ? hi - ( o + 16.0f ) : ( o - 16.0f ) - lo; // to the far face
	float step;

	// what the last command did across the ladder: the head goes exactly as
	// far as the hands asked (pull = sent - press), the box as far as it could
	if( vrc.press_valid && vrc.applied_valid && vrc.press_axis == axis )
	{
		float d = vrc.applied[axis] * vrc.press_dir; // the box, toward the ladder
		float pull = vrc.press_sent - vrc.press_step;
		float g = VR_RoomGap( axis ) * vrc.press_dir; // the head ahead of the box, toward the ladder
		float shift = 0.0f; // the head's offset from the box changes by this, toward the ladder

		if( fabsf( d - vrc.press_sent ) <= VR_CLIMB_PRESS_EXACT )
		{
			// the box moved as sent: the press moved it without the head
			shift = -vrc.press_step;
			vrc.press_owed = Q_max( 0.0f, vrc.press_owed - vrc.press_step );
		}
		else if( d < pull && g < VR_CLIMB_HEAD_AHEAD )
		{
			// blocked (against the wall behind the ladder) or pushed out by
			// something: the head still goes where the hands pulled it, as
			// far as a little ahead of the box center (still over the box,
			// so never into a wall)
			shift = Q_min( pull - d, VR_CLIMB_HEAD_AHEAD - g );
		}

		if( shift != 0.0f )
		{
			vec3_t box = { 0.0f, 0.0f, 0.0f };

			box[axis] = -shift * vrc.press_dir; // VR_RoomShift takes how the box moved against the head
			VR_RoomShift( box );
		}
	}
	vrc.press_owed = Q_max( 0.0f, vrc.press_owed - VR_CLIMB_PRESS_LEAK * dt );
	vrc.press_valid = true;
	vrc.press_axis = axis;
	vrc.press_dir = dir;
	vrc.press_step = 0.0f;
	vrc.applied_valid = false;

	// the hand pushed the player back (net, so tracking jitter and pulls
	// that wobble don't count): let them, for the rest of the climb
	if( vrc.press_away <= VR_CLIMB_PRESS_YIELD )
		vrc.press_away = Q_max( 0.0f, vrc.press_away - move[axis] * dir );
	if( vrc.press_away > VR_CLIMB_PRESS_YIELD )
		return;

	// in front of the ladder, not beside its end
	if( left <= 0.0f || cl.simorg[other] + 16.0f < vrc.absmin[other] || cl.simorg[other] - 16.0f > vrc.absmax[other] )
		return;

	step = Q_min( Q_min( VR_CLIMB_PRESS_SPEED * dt, left ), VR_CLIMB_PRESS_OWED - vrc.press_owed );
	if( step <= 0.0f )
		return;

	move[axis] += step * dir;
	vrc.press_owed += step;
	vrc.press_step = step;
}

/*
VR_ClimbApplied

From VR_RoomApplied, on a climbing command's first prediction: how far
pm_shared's PM_ClimbMove really moved the box (it writes that back into
its copy of the command). VR_ClimbPress compares it with what was sent.
Added up: a long command is predicted in halves (CL_RunUsercmd), the
second with no move.
*/
void VR_ClimbApplied( const float *moved )
{
	if( !vrc.applied_valid )
		VectorClear( vrc.applied );
	VectorAdd( vrc.applied, moved, vrc.applied );
	vrc.applied_valid = true;
}

/*
VR_ClimbCommand

From VR_CreateMove, every command: tells pm_shared whether walking onto a
ladder holds the player, and while a hand holds on (or the player climbs
over the top), puts this command's climb in it. The climb is the opposite
of how far the climbing hand moved in the play space since the last
command, turned into the world by the body's yaw (the same yaw before and
after, so turning never climbs), plus the move stick's push. While
climbing the stick only climbs and the jump button lets go; while the
right hand holds on it doesn't shoot.
*/
void VR_ClimbCommand( usercmd_t *cmd, float stick )
{
	float dt = bound( 0.0f, (float)host.frametime, 0.1f ); // cmd->msec is only set after VR_CreateMove
	qboolean jump = FBitSet( cmd->buttons, IN_JUMP ) != 0;
	vec3_t move = { 0.0f, 0.0f, 0.0f };

	if( !vr_ladders.value && !vrc.mantle )
	{
		VR_ClimbLetGo( );
		vrc.jump_was_down = jump;
		return;
	}

	if( vr_ladders.value )
		SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_GRABLADDERS );

	// jump lets go of the ladder
	if( jump && !vrc.jump_was_down && VR_Climbing( ) && !( vrc.mantle && vrc.snap ))
	{
		vrc.holding[0] = vrc.holding[1] = false;
		vrc.hand = -1;
		vrc.prev_valid = false;
		vrc.mantle = false;
		ClearBits( cmd->buttons, IN_JUMP );
	}
	vrc.jump_was_down = jump;

	if( vrc.mantle )
	{
		float step = VR_MANTLE_SPEED * dt;
		float bottom = cl.simorg[2] + VR_BottomOffset( cl.local.usehull == 1 );

		// into a vent: ducking in the air is instant and keeps the origin, and
		// on the ledge the game keeps the player ducked while standing won't fit
		if( vrc.mantle_duck )
			SetBits( cmd->buttons, IN_DUCK );
		vrc.press_valid = false; // VR_ClimbPress starts over if the hands hold on again

		if( vrc.snap )
		{
			// straight there in one line, quickly; pm_shared moves the box
			// through whatever is between (the landing itself is free)
			vec3_t to = { vrc.mantle_dest[0] - cl.simorg[0], vrc.mantle_dest[1] - cl.simorg[1], vrc.mantle_top - bottom };
			float len = VectorLength( to );

			SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_SNAP );
			step = VR_SNAP_SPEED * dt;
			if( len <= step )
			{
				VectorCopy( to, move );
				vrc.mantle = false;
				vrc.holding[0] = vrc.holding[1] = false;
				vrc.hand = -1;
				vrc.prev_valid = false;
			}
			else VectorScale( to, step / len, move );
		}
		else if( bottom < vrc.mantle_top )
			move[2] = Q_min( step, vrc.mantle_top - bottom );
		else
		{
			float f = Q_min( step, vrc.mantle_forward - vrc.mantle_done );

			VectorScale( vrc.mantle_dir, f, move );
			vrc.mantle_done += f;
			if( vrc.mantle_done >= vrc.mantle_forward )
			{
				// over: this is the last command that holds on
				vrc.mantle = false;
				vrc.holding[0] = vrc.holding[1] = false;
				vrc.hand = -1;
				vrc.prev_valid = false;
			}
		}
	}
	else if( vrc.hand >= 0 )
	{
		vec3_t now, d;
		float yaw = DEG2RAD( cl.viewangles[YAW] ), s = sinf( yaw ), c = cosf( yaw );

		if( VR_HandPlayPosition( vrc.hand, now ))
		{
			if( vrc.prev_valid )
			{
				VectorSubtract( now, vrc.prev, d );
				if( VectorLength( d ) < VR_CLIMB_MAX_STEP )
				{
					move[0] = -( d[0] * c - d[1] * s );
					move[1] = -( d[0] * s + d[1] * c );
					move[2] = -d[2];
				}
			}
			VectorCopy( now, vrc.prev );
			vrc.prev_valid = true;
		}

		// the stick climbs too, but never takes the hand far past the ladder's top
		if( stick < 0.0f || vrc.hand_z < vrc.absmax[2] + VR_CLIMB_STICK_OVER )
		{
			move[2] += stick * VR_CLIMB_STICK * dt;

			// no grabs when the stick climbs: a rung sound for each stretch of it
			vrc.stick_climbed += fabsf( stick * VR_CLIMB_STICK * dt );
			if( vrc.stick_climbed >= VR_RUNG_SPACING )
			{
				vrc.stick_climbed = 0.0f;
				VR_RungSound( cl.simorg );
			}
		}

		VR_ClimbPress( dt, move );
	}
	else
	{
		VectorClear( vrc.carry );
		return;
	}

	SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_CLIMB );
	VR_ClimbSend( cmd, move );
	vrc.press_sent = VR_CMD_ROOMMOVE( cmd )[vrc.press_axis] * vrc.press_dir; // what pm_shared gets, rounded

	// hanging on: the stick climbs instead of walking
	cmd->forwardmove = cmd->sidemove = cmd->upmove = 0.0f;
	ClearBits( cmd->buttons, IN_JUMP );
	if( vrc.holding[VR_HAND_RIGHT] )
		ClearBits( cmd->buttons, IN_ATTACK | IN_ATTACK2 );
}

/*
VR_ClimbPaused

From VR_CreateMove while the pause menu is up: the player keeps hanging
on, but nothing climbs, and the hand's movement meanwhile never counts.
*/
void VR_ClimbPaused( usercmd_t *cmd )
{
	if( !vr_ladders.value )
		return;

	SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_GRABLADDERS );
	vrc.prev_valid = false;
	vrc.press_valid = false;
	if( VR_Climbing( ))
		SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_CLIMB );
	if( vrc.mantle && vrc.snap ) // halfway through a wall: wait there
	{
		SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_SNAP );
		vrc.mantle_start = host.realtime;
	}
}

/*
vr_ladder_survey

A developer check of every ladder in the loaded map: whether the climbing
code finds a way off it above its bottom. For each side of a ladder's
volume, it puts the player's box where the game would hang it (drawn
into the ladder up to its far face across the thin side, VR_ClimbPress,
or as far as the walls let it; beside it at the ends), takes the column
the box can climb there, then from every height along it runs the
searches the game runs: climbing over the top (VR_ClimbMantle's, once the
head is high enough) and stepping off when letting go
(VR_ClimbDismount's), each in eight directions, since the head can face
any way. It tries the standing box first, then the ducked one (the game
ducks into vents). A ladder with no way off is listed, to be looked at
in the map. It traces on the server (every ladder, not only the ones the
client has been sent), with monsters left out. One "VR survey:" line per
ladder in the console and the log; it takes a moment, so it's for test
runs only. vr_ladder_survey <entity number> [1 = ducked] also prints, for
that ladder, where the box fits along each side, a cut through the map
across it and what each top search found.
*/
#define VR_SURVEY_HEAD    64.0f // the head above the box bottom, standing
#define VR_SURVEY_STEP    8.0f  // the heights tried along a column
#define VR_SURVEY_ABOVE   24.0f // a landing this far above the column's floor is a way off, not the bottom
#define VR_SURVEY_FLOOR   64.0f // the column's floor is looked for this far down
#define VR_SURVEY_NEXT    16.0f // a ladder this close to another with a way off is left by grabbing that one

static vec3_t vr_survey_mins = { -16.0f, -16.0f, -36.0f };
static vec3_t vr_survey_maxs = { 16.0f, 16.0f, 36.0f };
static float  vr_survey_h = 36.0f; // the box's half height: 36 standing, 18 ducked

static const struct { float h; const char *name; } vr_survey_modes[] =
{
	{ 36.0f, "ok" },
	{ 18.0f, "ok ducked" },
};

static vr_ledge_t VR_SurveyTrace( const vec3_t start, const vec3_t end )
{
	trace_t tr = SV_Move( start, vr_survey_mins, vr_survey_maxs, end, MOVE_NOMONSTERS, NULL, false );
	vr_ledge_t out = { tr.startsolid || tr.allsolid, tr.fraction, tr.plane.normal[2] };

	return out;
}

// a point
static vr_ledge_t VR_SurveyPointTrace( const vec3_t start, const vec3_t end )
{
	static vec3_t zero = { 0.0f, 0.0f, 0.0f };
	trace_t tr = SV_Move( start, zero, zero, end, MOVE_NOMONSTERS, NULL, false );
	vr_ledge_t out = { tr.startsolid || tr.allsolid, tr.fraction, tr.plane.normal[2] };

	return out;
}

// the ducked box, from the same origin as the standing one
static vr_ledge_t VR_SurveyTraceDucked( const vec3_t start, const vec3_t end )
{
	static vec3_t mins = { -16.0f, -16.0f, -18.0f }, maxs = { 16.0f, 16.0f, 18.0f };
	trace_t tr = SV_Move( start, mins, maxs, end, MOVE_NOMONSTERS, NULL, false );
	vr_ledge_t out = { tr.startsolid || tr.allsolid, tr.fraction, tr.plane.normal[2] };

	return out;
}

static void VR_SurveyHull( float h )
{
	vr_survey_h = h;
	vr_survey_mins[2] = -h;
	vr_survey_maxs[2] = h;
}

// the survey's box: VR_HangFit with its trace and half height
static qboolean VR_SurveyFit( const vec3_t mins, const vec3_t maxs, int axis, int sign, float b, vec3_t p )
{
	return VR_HangFit( VR_SurveyTrace, vr_survey_h, mins, maxs, axis, sign, b, p );
}

typedef struct
{
	qboolean top; // over the top
	float    top_z; // its landing's box bottom
	int      sides; // heights with a step off above the floor
	float    side_lo, side_hi; // their landings' box bottoms
	float    floor; // the column's floor, box bottom
	qboolean has_floor;
	float    col_lo, col_hi; // the column, box bottoms
} vr_survey_side_t;

// 0: from p toward the ladder's middle; 1-8: the compass every 45 degrees
static void VR_SurveyDir( const vec3_t p, const vec3_t center, int d, vec3_t dir )
{
	if( d == 0 )
	{
		dir[0] = center[0] - p[0];
		dir[1] = center[1] - p[1];
	}
	else
	{
		dir[0] = cosf( DEG2RAD(( d - 1 ) * 45.0f ));
		dir[1] = sinf( DEG2RAD(( d - 1 ) * 45.0f ));
	}
	dir[2] = 0.0f;
	VectorNormalize( dir );
}

static qboolean VR_SurveySide( const vec3_t mins, const vec3_t maxs, int axis, int sign, vr_survey_side_t *out )
{
	vec3_t p, below, center, dir;
	float best_lo = 0.0f, best_hi = -1.0f, run_lo = 0.0f, top, forward, b;
	qboolean in_run = false;
	vr_ledge_t tr;

	memset( out, 0, sizeof( *out ));
	VectorAverage( mins, maxs, center );

	// the longest run of heights the box fits at on this side: the column climbed there
	for( b = mins[2] - 16.0f; b <= maxs[2] + VR_SURVEY_STEP; b += VR_SURVEY_STEP )
	{
		qboolean free = b <= maxs[2] && VR_SurveyFit( mins, maxs, axis, sign, b, p );

		if( free && !in_run )
		{
			run_lo = b;
			in_run = true;
		}
		else if( !free && in_run )
		{
			if( b - VR_SURVEY_STEP - run_lo > best_hi - best_lo )
			{
				best_lo = run_lo;
				best_hi = b - VR_SURVEY_STEP;
			}
			in_run = false;
		}
	}

	if( best_hi - best_lo < 32.0f )
		return false;

	out->col_lo = best_lo;
	out->col_hi = best_hi;

	VR_SurveyFit( mins, maxs, axis, sign, best_lo, p );
	VectorCopy( p, below );
	below[2] -= VR_SURVEY_FLOOR;
	tr = VR_SurveyTrace( p, below );
	out->has_floor = tr.fraction < 1.0f && tr.normal_z >= 0.7f;
	out->floor = best_lo - VR_SURVEY_FLOOR * tr.fraction;

	for( b = best_lo; b <= best_hi; b += VR_SURVEY_STEP )
	{
		VR_SurveyFit( mins, maxs, axis, sign, b, p );

		for( int d = 0; d < 9 && !out->top && b + VR_SURVEY_HEAD > maxs[2] + VR_MANTLE_HEAD; d++ )
		{
			// 0: toward the ladder's middle, VR_ClimbMantle's first try; then eight ways the head can face
			VR_SurveyDir( p, center, d, dir );
			if( VR_FindLanding( VR_SurveyTrace, p, -vr_survey_h, dir, 0.0f, Q_max( 0.0f, maxs[2] + VR_MANTLE_LIFT_MAX - b ),
				VR_MANTLE_REACH, &top, &forward ))
			{
				out->top = true;
				out->top_z = top;
			}
		}

		for( int d = 1; d < 9; d++ )
		{
			VR_SurveyDir( p, center, d, dir );
			if( VR_FindLanding( VR_SurveyTrace, p, -vr_survey_h, dir, -VR_DISMOUNT_BELOW, VR_DISMOUNT_ABOVE,
				VR_DISMOUNT_REACH, &top, &forward ) && top > out->floor + VR_SURVEY_ABOVE )
			{
				if( !out->sides || top < out->side_lo )
					out->side_lo = top;
				if( !out->sides || top > out->side_hi )
					out->side_hi = top;
				out->sides++;
				break; // one per height is enough
			}
		}
	}

	return true;
}

/*
VR_SurveyExplain

vr_ladder_survey <entity number>: for one ladder, per side, where the box
fits along it, a cut through the map across that side, and why climbing
over its top finds nothing: for each height the head clears the top
from, and each lift VR_FindLanding tries there, each direction's free
run forward (a) and where along it floor was found (f, or - for none).
*/
static void VR_SurveyExplain( const vec3_t mins, const vec3_t maxs )
{
	vec3_t center, p, up, ahead, q, below, dir;
	vr_survey_side_t side;
	char text[256];
	int n;

	VectorAverage( mins, maxs, center );

	// brush entities near it (doors, lifts, trains move the way off)
	for( int i = 1; i < svgame.numEntities; i++ )
	{
		edict_t *e = SV_EdictNum( i );
		vec3_t emin, emax, d;

		if( !e || e->free || e->v.solid == SOLID_NOT || e->v.modelindex <= 0 || e->v.solid != SOLID_BSP )
			continue;
		VectorAdd( e->v.origin, e->v.mins, emin );
		VectorAdd( e->v.origin, e->v.maxs, emax );
		for( int c = 0; c < 3; c++ )
			d[c] = Q_max( 0.0f, Q_max( emin[c] - maxs[c], mins[c] - emax[c] ));
		if( VectorLength( d ) <= 128.0f && e->v.solid == SOLID_BSP )
			Con_Printf( "near: %d %s \"%s\" (%.0f %.0f %.0f)-(%.0f %.0f %.0f) movetype %d\n", i, SV_ClassName( e ),
				SV_GetString( e->v.targetname ), emin[0], emin[1], emin[2], emax[0], emax[1], emax[2], e->v.movetype );
	}

	// seen from above around the top, 8 units a letter, x across, y down
	// the rows: # solid, L the ladder, _ open with floor within 20 below, . open
	for( float z = maxs[2] - 32.0f; z <= maxs[2] + 72.0f; z += 26.0f )
	{
		Con_Printf( "  from above at %.0f (x from %.0f, y from %.0f down):\n", z, mins[0] - 96.0f, maxs[1] + 96.0f );
		for( float y = maxs[1] + 96.0f; y >= mins[1] - 96.0f; y -= 8.0f )
		{
			char row[64];
			int n = 0;

			for( float x = mins[0] - 96.0f; x <= maxs[0] + 96.0f && n < sizeof( row ) - 1; x += 8.0f )
			{
				vec3_t c = { x, y, z }, f = { x, y, z - 20.0f };
				qboolean lad = x >= mins[0] && x <= maxs[0] && y >= mins[1] && y <= maxs[1] && z <= maxs[2];

				if( SV_PointContents( c ) == CONTENTS_SOLID )
					row[n++] = '#';
				else if( lad )
					row[n++] = 'L';
				else
				{
					vec3_t zero = { 0.0f, 0.0f, 0.0f };
					trace_t tr = SV_Move( c, zero, zero, f, MOVE_NOMONSTERS, NULL, false );
					row[n++] = ( tr.fraction < 1.0f && !tr.startsolid ) ? '_' : '.';
				}
			}
			row[n] = 0;
			Con_Printf( "    %s\n", row );
		}
	}

	for( int k = 0; k < 4; k++ )
	{
		int axis = k / 2, sign = ( k & 1 ) ? -1 : 1;

		// where the box fits along this side, from the ladder's bottom: . fits, # doesn't
		n = 0;
		for( float b = mins[2] - 16.0f; b <= maxs[2] + 32.0f && n < sizeof( text ) - 1; b += VR_SURVEY_STEP )
			text[n++] = VR_SurveyFit( mins, maxs, axis, sign, b, p ) ? '.' : '#';
		text[n] = 0;
		Con_Printf( "side %d: fits from %.0f: %s\n", k, mins[2] - 16.0f, text );

		if( !VR_SurveySide( mins, maxs, axis, sign, &side ))
			continue;
		Con_Printf( "  column %.0f..%.0f\n", side.col_lo, side.col_hi );

		// the map cut through the ladder across this side, from where the column
		// ends to above the top, 4 units a letter: # solid, L the ladder, . open
		for( float z = Q_max( maxs[2], side.col_hi + 72.0f ) + 64.0f; z >= side.col_hi - 24.0f; z -= 4.0f )
		{
			vec3_t c;

			VectorCopy( center, c );
			c[2] = z;
			n = 0;
			for( float u = mins[axis] - 96.0f; u <= maxs[axis] + 96.0f && n < 79; u += 4.0f )
			{
				c[axis] = u;
				text[n++] = SV_PointContents( c ) == CONTENTS_SOLID ? '#'
					: ( u >= mins[axis] && u <= maxs[axis] && z >= mins[2] && z <= maxs[2] ) ? 'L' : '.';
			}
			text[n] = 0;
			Con_Printf( "  %6.0f %s\n", z, text );
		}

		for( float b = Q_max( side.col_lo, maxs[2] + VR_MANTLE_HEAD - VR_SURVEY_HEAD ); b <= side.col_hi; b += VR_SURVEY_STEP )
		{
			VR_SurveyFit( mins, maxs, axis, sign, b, p );
			for( float lift = 0.0f; lift <= Q_max( 0.0f, maxs[2] + VR_MANTLE_LIFT_MAX - b ); lift += VR_MANTLE_LIFT_STEP )
			{
				vr_ledge_t tr;

				VectorCopy( p, up );
				up[2] += lift;
				tr = VR_SurveyTrace( p, up );
				if( tr.startsolid || tr.fraction < 1.0f )
				{
					Con_Printf( "  bottom %.0f lift %.0f: ceiling\n", b, lift );
					break;
				}

				n = Q_snprintf( text, sizeof( text ), "  bottom %.0f lift %.0f:", b, lift );
				for( int d = 0; d < 9; d++ )
				{
					float avail, f = -1.0f;

					VR_SurveyDir( p, center, d, dir );
					VectorMA( up, VR_MANTLE_REACH + VR_LANDING_FOOTING, dir, ahead );
					tr = VR_SurveyTrace( up, ahead );
					avail = tr.startsolid ? 0.0f : tr.fraction * ( VR_MANTLE_REACH + VR_LANDING_FOOTING );
					for( float dd = VR_MANTLE_LIFT_STEP; f < 0.0f && dd <= Q_min( avail, VR_MANTLE_REACH ); dd += VR_MANTLE_LIFT_STEP )
					{
						VectorMA( up, dd, dir, q );
						VectorCopy( q, below );
						below[2] -= VR_LANDING_DROP;
						tr = VR_SurveyTrace( q, below );
						if( !tr.startsolid && tr.fraction < 1.0f && tr.normal_z >= 0.7f )
							f = dd;
					}
					if( f < 0.0f )
						n += Q_snprintf( text + n, sizeof( text ) - n, " %d:a%.0f f-", d, avail );
					else n += Q_snprintf( text + n, sizeof( text ) - n, " %d:a%.0f f%.0f", d, avail, f );
				}
				Con_Printf( "%s\n", text );
			}
		}
	}
}

typedef struct
{
	int      num;
	qboolean ok;
	vec3_t   mins, maxs;
} vr_survey_ladder_t;

// things that move or break: one in the way of a ladder at spawn may not be later
static const char *vr_survey_movers[] =
{
	"func_breakable", "func_pushable", "func_door", "func_door_rotating", "momentary_door",
	"func_train", "func_tracktrain", "func_plat", "func_platrot", "func_wall_toggle",
};

/*
VR_SurveyMovers

Takes every mover and breakable out of the world for the survey's traces
(clear), or puts them back as they were.
*/
static void VR_SurveyMovers( qboolean clear )
{
	static struct { int num; int solid; } saved[1024];
	static int nsaved;

	if( !clear )
	{
		for( int k = 0; k < nsaved; k++ )
		{
			edict_t *ent = SV_EdictNum( saved[k].num );

			ent->v.solid = saved[k].solid;
			SV_LinkEdict( ent, false );
		}
		nsaved = 0;
		return;
	}

	for( int i = 1; i < svgame.numEntities && nsaved < ARRAYSIZE( saved ); i++ )
	{
		edict_t *ent = SV_EdictNum( i );
		const char *name;

		if( !ent || ent->free || ent->v.solid == SOLID_NOT )
			continue;
		name = SV_ClassName( ent );
		for( int c = 0; c < ARRAYSIZE( vr_survey_movers ); c++ )
		{
			if( Q_strcmp( name, vr_survey_movers[c] ))
				continue;
			saved[nsaved].num = i;
			saved[nsaved].solid = ent->v.solid;
			nsaved++;
			ent->v.solid = SOLID_NOT;
			SV_LinkEdict( ent, false );
			break;
		}
	}
}

/*
VR_SurveyExits

vr_ladder_survey <entity number>: each side's exit points, as the climbing
code works them out (VR_ExitsStep, run to the end here).
*/
static void VR_SurveyExits( const vec3_t mins, const vec3_t maxs )
{
	static const char *sides[4] = { "+x", "-x", "+y", "-y" };
	static vr_exits_t x;

	for( int k = 0; k < 4; k++ )
	{
		VR_ExitsStart( &x, mins, maxs, k / 2, ( k & 1 ) ? -1 : 1 );
		while( !VR_ExitsStep( &x, VR_SurveyTrace, VR_SurveyTraceDucked, VR_SurveyPointTrace, 36.0f ));

		if( x.next <= mins[2] - 16.0f + VR_HANG_STEP && !x.has_top && !x.sides )
			continue;

		Con_Printf( "exits %s: %s%d off\n", sides[k], x.has_top ? "over the top, " : "", x.sides );
		if( x.has_top )
			Con_Printf( "  top: box bottom to %.0f, %.0f toward (%.0f %.0f)%s, found from %.0f\n", x.top.top, x.top.forward,
				x.top.dir[0], x.top.dir[1], x.top.duck ? ", ducking" : "", x.top.lo );
		for( int i = 0; i < x.sides; i++ )
			Con_Printf( "  off %d: from box bottoms %.0f..%.0f, to %.0f (floor %.0f at %.0f %.0f), %.0f toward (%.0f %.0f)%s\n", i, x.side[i].lo, x.side[i].hi,
				x.side[i].top, x.side[i].floor, x.side[i].dest[0], x.side[i].dest[1], x.side[i].forward, x.side[i].dir[0], x.side[i].dir[1],
				x.side[i].duck ? ", ducking" : "" );
	}
}

/*
VR_SurveyLadder

The survey of one ladder: the plainest way off that works (1 standing,
2 ducked; 0 for none), and its line, or the standing box's if none does.
*/
static int VR_SurveyLadder( int num, const vec3_t mins, const vec3_t maxs, char *line, size_t size, qboolean *any_side )
{
	static const char *sides[4] = { "+x", "-x", "+y", "-y" };
	vr_survey_side_t s[4];
	qboolean ok = false;
	size_t len = 0;
	int m;

	*any_side = false;
	vr_support_trace = VR_SurveyPointTrace; // landings need footing, as in the game
	for( m = 0; m < ARRAYSIZE( vr_survey_modes ) && !ok; m++ )
	{
		qboolean rewritten = false;

		VR_SurveyHull( vr_survey_modes[m].h );
		if( m == 0 )
			len = Q_snprintf( line, size, "VR survey: %s ladder %d (%.0f %.0f %.0f)-(%.0f %.0f %.0f):",
				sv.name, num, mins[0], mins[1], mins[2], maxs[0], maxs[1], maxs[2] );

		for( int k = 0; k < 4; k++ )
		{
			if( !VR_SurveySide( mins, maxs, k / 2, ( k & 1 ) ? -1 : 1, &s[k] ))
				continue;

			*any_side = true;
			if( s[k].top || s[k].sides )
				ok = true;
			else if( m > 0 )
				continue; // past the standing box, only the sides that work are listed

			if( m > 0 && !rewritten )
			{
				len = Q_snprintf( line, size, "VR survey: %s ladder %d (%.0f %.0f %.0f)-(%.0f %.0f %.0f):",
					sv.name, num, mins[0], mins[1], mins[2], maxs[0], maxs[1], maxs[2] );
				rewritten = true;
			}
			if( len >= size - 160 )
				continue;

			len += Q_snprintf( line + len, size - len, " [%s climb %.0f..%.0f floor %s%.0f", sides[k],
				s[k].col_lo, s[k].col_hi, s[k].has_floor ? "" : "none ", s[k].floor );
			if( s[k].top )
				len += Q_snprintf( line + len, size - len, " top->%.0f", s[k].top_z );
			if( s[k].sides )
				len += Q_snprintf( line + len, size - len, " off x%d->%.0f..%.0f", s[k].sides, s[k].side_lo, s[k].side_hi );
			len += Q_snprintf( line + len, size - len, "]" );
		}
	}
	VR_SurveyHull( 36.0f );
	vr_support_trace = NULL;

	return ok ? m : 0;
}

static void VR_LadderSurvey_f( void )
{
	static vr_survey_ladder_t list[512];
	static struct { char line[1024]; int num; qboolean any_side; } fail[64];
	int ladders = 0, flagged = 0, counts[ARRAYSIZE( vr_survey_modes ) + 2] = { 0 }, nlist = 0, nfail = 0, nleft = 0;
	int only = Cmd_Argc( ) > 1 ? Q_atoi( Cmd_Argv( 1 )) : 0, explain = Cmd_Argc( ) > 2 ? Q_atoi( Cmd_Argv( 2 )) : 0;

	if( !SV_Active( ) || !svgame.edicts )
	{
		Con_Printf( "vr_ladder_survey: no map is running\n" );
		return;
	}

	for( int i = 1; i < svgame.numEntities; i++ )
	{
		edict_t *ent = SV_EdictNum( i );
		vec3_t mins, maxs;
		qboolean any_side;
		char line[1024];
		int m;

		if( !ent || ent->free || ent->v.solid != SOLID_NOT || ent->v.skin != CONTENTS_LADDER || ent->v.modelindex <= 0
			|| ( only && i != only ))
			continue;

		VectorAdd( ent->v.origin, ent->v.mins, mins );
		VectorAdd( ent->v.origin, ent->v.maxs, maxs );
		ladders++;

		m = VR_SurveyLadder( i, mins, maxs, line, sizeof( line ), &any_side );

		if( nlist < ARRAYSIZE( list ))
		{
			list[nlist].num = i;
			list[nlist].ok = m > 0;
			VectorCopy( mins, list[nlist].mins );
			VectorCopy( maxs, list[nlist].maxs );
			nlist++;
		}

		if( m > 0 )
		{
			counts[m - 1]++;
			Con_Printf( "%s %s\n", line, vr_survey_modes[m - 1].name );
		}
		else if( nfail < ARRAYSIZE( fail ))
		{
			// held back: it may lead onto another ladder
			Q_strncpy( fail[nfail].line, line, sizeof( fail[nfail].line ));
			fail[nfail].num = i;
			fail[nfail].any_side = any_side;
			nfail++;
		}
		else
		{
			flagged++;
			Con_Printf( "%s %s\n", line, any_side ? "NO WAY OFF" : "NO SIDE FITS" );
		}

		if( only )
		{
			VR_SurveyHull( 36.0f );
			VR_SurveyExits( mins, maxs );
			VR_SurveyHull( vr_survey_modes[bound( 0, explain, ARRAYSIZE( vr_survey_modes ) - 1 )].h );
			VR_SurveyExplain( mins, maxs );
			VR_SurveyHull( 36.0f );
		}
	}

	// a ladder with no way off of its own that runs into one with a way off
	// (stacked, or side by side) is left by grabbing that one
	for( int f = 0; f < nfail; f++ )
	{
		const vr_survey_ladder_t *a = NULL;
		int onto = 0;

		for( int j = 0; j < nlist; j++ )
			if( list[j].num == fail[f].num )
				a = &list[j];

		for( int j = 0; a && j < nlist && !onto; j++ )
		{
			vec3_t d;

			if( !list[j].ok || list[j].num == a->num )
				continue;
			for( int c = 0; c < 3; c++ )
				d[c] = Q_max( 0.0f, Q_max( list[j].mins[c] - a->maxs[c], a->mins[c] - list[j].maxs[c] ));
			if( VectorLength( d ) <= VR_SURVEY_NEXT )
				onto = list[j].num;
		}

		if( onto )
		{
			counts[ARRAYSIZE( vr_survey_modes )]++;
			Con_Printf( "%s ok onto ladder %d\n", fail[f].line, onto );
		}
		else fail[nleft++] = fail[f];
	}

	// the rest again with doors, trains and breakables out of the way: a ladder
	// they block where they spawn (a vent grate, the compactor's walls, a lift
	// waiting at the top) is meant to be climbed once they've moved
	if( nleft )
		VR_SurveyMovers( true );
	for( int f = 0; f < nleft; f++ )
	{
		const vr_survey_ladder_t *a = NULL;
		qboolean any_side;
		char line[1024];

		for( int j = 0; j < nlist; j++ )
			if( list[j].num == fail[f].num )
				a = &list[j];

		if( a && VR_SurveyLadder( a->num, a->mins, a->maxs, line, sizeof( line ), &any_side ) > 0 )
		{
			counts[ARRAYSIZE( vr_survey_modes ) + 1]++;
			Con_Printf( "%s ok once something moves or breaks\n", fail[f].line );
		}
		else
		{
			flagged++;
			Con_Printf( "%s %s\n", fail[f].line, fail[f].any_side ? "NO WAY OFF" : "NO SIDE FITS" );
		}
	}
	if( nleft )
		VR_SurveyMovers( false );

	Con_Printf( "VR survey: %s done: %d ladders, %d with no way off (%d standing, %d ducked, %d onto another ladder, %d once something moves or breaks)\n",
		sv.name, ladders, flagged, counts[0], counts[1], counts[2], counts[3] );
}

/*
VR_DrawLadderExits

While a hand holds a ladder, a glowing pad on the floor at each exit point
within reach of the climb (VR_DrawTransparent's eye passes): flat additive
HUD orange hexagons, a ring and a faint fill, pulsing like the pickup outline. The
one letting go would take now is bright, the others fade with how far
above or below their heights the player is (gone past 64 units).
Depth tested, so walls hide them. vr_ladderexits 0 turns them off.
*/
#define VR_PAD_RADIUS 16.0f // the hexagon's corner distance: about the player's box across
#define VR_PAD_RING   1.8f  // the ring's width
#define VR_PAD_LIFT   0.5f  // above the floor, so it doesn't z fight

static void VR_DrawExitPad( const vr_exit_t *e, float alpha, float pulse )
{
	float z = e->floor + VR_PAD_LIFT, inner = VR_PAD_RADIUS - VR_PAD_RING / 0.866f; // 0.866: cos 30, the ring's width across a corner
	int ring = (int)( 230.0f * alpha * pulse ), fill = (int)( 50.0f * alpha * pulse );
	float ox[7], oy[7], ix[7], iy[7];

	for( int k = 0; k <= 6; k++ )
	{
		float a = DEG2RAD( 60.0f * k ), c = cosf( a ), s = sinf( a );

		ox[k] = e->dest[0] + VR_PAD_RADIUS * c;
		oy[k] = e->dest[1] + VR_PAD_RADIUS * s;
		ix[k] = e->dest[0] + inner * c;
		iy[k] = e->dest[1] + inner * s;
	}

	ref.dllFuncs.Begin( TRI_QUADS );

	// the ring: six strips between the outer and inner hexagon
	ref.dllFuncs.Color4ub( 255, 160, 0, ring );
	for( int k = 0; k < 6; k++ )
	{
		ref.dllFuncs.Vertex3f( ox[k], oy[k], z );
		ref.dllFuncs.Vertex3f( ox[k + 1], oy[k + 1], z );
		ref.dllFuncs.Vertex3f( ix[k + 1], iy[k + 1], z );
		ref.dllFuncs.Vertex3f( ix[k], iy[k], z );
	}

	// the fill: the inner hexagon as three rhombi round its middle
	ref.dllFuncs.Color4ub( 255, 160, 0, fill );
	for( int m = 0; m < 3; m++ )
	{
		ref.dllFuncs.Vertex3f( e->dest[0], e->dest[1], z );
		ref.dllFuncs.Vertex3f( ix[2 * m], iy[2 * m], z );
		ref.dllFuncs.Vertex3f( ix[2 * m + 1], iy[2 * m + 1], z );
		ref.dllFuncs.Vertex3f( ix[2 * m + 2], iy[2 * m + 2], z );
	}

	ref.dllFuncs.End( );
}

void VR_DrawLadderExits( void )
{
	const vr_exit_t *pick;
	float b = cl.simorg[2] - 36.0f, pulse = 0.8f + 0.2f * sinf( (float)cl.time * 6.0f );
	int white;

	if( !vr_ladderexits.value || vrc.hand < 0 || vrc.mantle || !VR_ExitsCurrent( ) || !( vrx.sides || vrx.has_top ))
		return;
	if( !( white = ref.dllFuncs.GL_FindTexture( REF_WHITE_TEXTURE )))
		return;

	pick = VR_ExitsKnown( &vrx, b ) ? VR_ExitsPick( &vrx, b ) : NULL;

	ref.dllFuncs.GL_Bind( XASH_TEXTURE0, white );
	ref.dllFuncs.TriRenderMode( kRenderTransAdd );
	ref.dllFuncs.CullFace( TRI_NONE );

	for( int i = -1; i < vrx.sides; i++ )
	{
		const vr_exit_t *e = i < 0 ? &vrx.top : &vrx.side[i];
		float d = VR_ExitHeightGap( &vrx, e, b ), alpha;

		if( i < 0 && !vrx.has_top )
			continue;

		alpha = e == pick ? 1.0f : 0.45f * bound( 0.0f, 1.0f - ( d - VR_EXIT_CAPTURE ) / 48.0f, 1.0f );
		if( alpha > 0.01f )
			VR_DrawExitPad( e, alpha, pulse );
	}

	ref.dllFuncs.CullFace( TRI_FRONT );
	ref.dllFuncs.TriRenderMode( kRenderNormal );
}

/*
vr_ladder_exits

Developer check: every exit point of every ladder in the loaded map, one line
each (map, ladder, side, kind, the heights it works from, where it lands and
the floor's texture there), to look through for ones that land on a light
fixture, a railing or a pipe. Runs on the server like the survey.
*/
static void VR_PrintExit( int ladder, const char *side, const char *kind, int index, const vr_exit_t *e )
{
	vec3_t a = { e->dest[0], e->dest[1], e->floor + 2.0f }, b = { e->dest[0], e->dest[1], e->floor - 4.0f };
	const char *tex = SV_TraceTexture( SV_EdictNum( 0 ), a, b );

	Con_Printf( "VR exit: %s ladder %d %s %s%d: from %.0f..%.0f to (%.0f %.0f %.0f) dir (%.0f %.0f)%s tex %s\n", sv.name, ladder, side, kind, index,
		e->lo, e->hi, e->dest[0], e->dest[1], e->floor, e->dir[0], e->dir[1], e->duck ? " duck" : "", tex && tex[0] ? tex : "?" );
}

static void VR_LadderExits_f( void )
{
	static const char *sides[4] = { "+x", "-x", "+y", "-y" };
	static vr_exits_t x;
	int only = Cmd_Argc( ) > 1 ? Q_atoi( Cmd_Argv( 1 )) : 0, ladders = 0, missing = 0;

	if( !SV_Active( ) || !svgame.edicts )
	{
		Con_Printf( "vr_ladder_exits: no map is running\n" );
		return;
	}

	for( int i = 1; i < svgame.numEntities; i++ )
	{
		edict_t *ent = SV_EdictNum( i );
		vec3_t mins, maxs;

		if( !ent || ent->free || ent->v.solid != SOLID_NOT || ent->v.skin != CONTENTS_LADDER || ent->v.modelindex <= 0 || ( only && i != only ))
			continue;

		VectorAdd( ent->v.origin, ent->v.mins, mins );
		VectorAdd( ent->v.origin, ent->v.maxs, maxs );
		VR_SurveyHull( 36.0f );
		vr_support_debug = only != 0;
		qboolean up = false; // some side has a way off above the floor
		ladders++;

		for( int k = 0; k < 4; k++ )
		{
			if( only )
				Con_Printf( "side %s:\n", sides[k] );
			VR_ExitsStart( &x, mins, maxs, k / 2, ( k & 1 ) ? -1 : 1 );
			while( !VR_ExitsStep( &x, VR_SurveyTrace, VR_SurveyTraceDucked, VR_SurveyPointTrace, 36.0f ));

			if( x.has_top )
				VR_PrintExit( i, sides[k], "top", 0, &x.top );
			for( int j = 0; j < x.sides; j++ )
				VR_PrintExit( i, sides[k], "off", j, &x.side[j] );

			up = up || x.has_top;
			for( int j = 0; j < x.sides; j++ )
				up = up || x.side[j].lo > mins[2] + 48.0f;
		}

		if( !up )
		{
			missing++;
			Con_Printf( "VR exit: %s ladder %d (%.0f %.0f %.0f)-(%.0f %.0f %.0f) NO EXIT ABOVE THE FLOOR\n", sv.name, i,
				mins[0], mins[1], mins[2], maxs[0], maxs[1], maxs[2] );
		}
	}

	vr_support_debug = false;
	Con_Printf( "VR exit: %s done: %d ladders, %d with no exit above the floor\n", sv.name, ladders, missing );
}

void VR_ClimbInfo( void )
{
	if( vrc.mantle && vrc.vault )
	{
		Con_Printf( "VR: mantling onto an obstacle (box bottom to %.1f, %.1f of %.0f forward)\n",
			vrc.mantle_top, vrc.mantle_done, vrc.mantle_forward );
		return;
	}

	if( !vr_ladders.value )
	{
		Con_Printf( "VR: ladders: the original (vr_ladders 0)\n" );
		return;
	}

	if( vrc.mantle )
		Con_Printf( "VR: ladders: getting off ladder %d (box bottom to %.1f, %.1f of %.0f forward)\n",
			vrc.ladder, vrc.mantle_top, vrc.mantle_done, vrc.mantle_forward );
	else if( vrc.hand >= 0 )
		Con_Printf( "VR: ladders: on ladder %d (top %.1f), holding with %s%s, climbed %.1f units, %s\n", vrc.ladder, vrc.absmax[2],
			vrc.holding[VR_HAND_LEFT] ? "left " : "", vrc.holding[VR_HAND_RIGHT] ? "right " : "", vrc.climbed,
			vrc.press_away > VR_CLIMB_PRESS_YIELD ? "pushed back from it (no longer drawn in)" : "drawn into it" );
	else
		Con_Printf( "VR: ladders: not holding one (last climb %.1f units)\n", vrc.climbed );

	if( vrx.active )
		Con_Printf( "VR: ladder exits: ladder %d, side %c%c: %s, %d off%s, %s, slowest step %.2f ms\n", vrx.ladder,
			vrx.sign > 0 ? '+' : '-', vrx.axis ? 'y' : 'x', vrx.has_top ? "over the top" : "no way over", vrx.sides,
			vrx.sides == 0 && vrx.done ? " (the search from the body is used)" : "",
			vrx.done ? "all scanned" : "still scanning", vrx.step_ms );
}

#endif // XASH_OPENXR
