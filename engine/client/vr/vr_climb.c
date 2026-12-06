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
// climbs as well, like the original ladder. Pulling the head above the
// ladder's top climbs over it (VR_ClimbMantle). vr_ladders 0 brings back the
// original ladders.

#define VR_LADDER_REACH    3.0f  // game units: a hand this close to a ladder's volume can take hold
#define VR_LADDER_BREAK    10.0f // the controller this far from the volume (the player got stuck) lets go
#define VR_CLIMB_HOLD      0.6f  // grip squeezed this far takes hold (like VR_GRAB_HOLD)
#define VR_CLIMB_LET_GO    0.4f  // ... and below this lets go
#define VR_CLIMB_MAX_STEP  24.0f // a hand jumping further in one frame is a tracking glitch, not a pull
#define VR_CLIMB_STICK     150.0f // units a second the move stick climbs at (the original ladder: 200)
#define VR_CLIMB_STICK_OVER 6.0f // ... until the hand is this far above the ladder's top (inside VR_LADDER_BREAK, so it holds on)
#define VR_MANTLE_HEAD     12.0f // the head this far above the ladder's top climbs over it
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
#define VR_MANTLE_RETRY    6.0f  // after a blocked one, the head must come down this far below the mantle height first
#define VR_CLIMB_PRESS_SPEED 64.0f // units a second the box is drawn into the ladder while climbing...
#define VR_CLIMB_PRESS_OWED  4.0f  // ... with at most this much of it not yet seen to move the box
#define VR_CLIMB_PRESS_LEAK  8.0f  // units a second of that forgotten (the box was blocked)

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
	qboolean mantle_blocked; // the last one didn't finish: no new one until the head comes down a little
	qboolean mantle_duck; // the way off only fits the ducked box: duck on the way

	float    press_owed; // units the box was asked to move into the ladder and wasn't yet seen to
	float    press_last; // the box's origin along the ladder's thin axis last command
	qboolean press_valid; // press_last is set

	qboolean jump_was_down;
	float    climbed; // units moved by climbing since the last grab, for vr_info
	float    hand_z; // the climbing hand's height in the world, last frame
} vrc;

void VR_ClimbInit( void )
{
	Cvar_RegisterVariable( &vr_ladders );
	vrc.hand = -1;
}

static void VR_ClimbLetGo( void )
{
	vrc.holding[0] = vrc.holding[1] = false;
	vrc.hand = -1;
	vrc.prev_valid = false;
	vrc.mantle = false;
	vrc.mantle_blocked = false;
	vrc.press_valid = false;
	vrc.press_owed = 0.0f;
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

		VectorMA( up, reach, dir, ahead );
		tr = trace( up, ahead );
		if( tr.startsolid )
			continue;
		avail = tr.fraction * reach;

		for( float d = VR_MANTLE_LIFT_STEP; d <= avail; d += VR_MANTLE_LIFT_STEP )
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
				if( avail >= reach )
					continue;
				VectorMA( up, avail, dir, p );
				VectorCopy( p, below );
				below[2] -= VR_LANDING_DROP;
				tr = trace( p, below );
				if( tr.startsolid || tr.fraction >= 1.0f || tr.normal_z < 0.7f )
					continue;
			}

			*top = up[2] + bottom_ofs;
			*forward = Q_min( d + VR_LANDING_FOOTING, avail );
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

/*
VR_ClimbMantle

The head came up above the ladder's top: climb over it. The commands lift
the player until the way forward is clear with floor under it (anywhere
from where the box is now to a little above the ladder's top, since some
ladders go on above their ledge), then carry it forward over the ladder (away from
where the player hangs, toward the ladder's middle, or where the head
faces), then both hands let go and the player lands on the ledge. The
hands keep holding meanwhile: if there's no way over (the ladder ends
under a ceiling) or the move doesn't finish in time, the player hangs on.
*/
static void VR_ClimbMantle( float head_yaw )
{
	float bottom = cl.simorg[2] + VR_BottomOffset( cl.local.usehull == 1 );
	vec3_t center, dirs[2];
	float len, top, forward;
	qboolean duck;
	int i;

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

	Con_Reportf( "VR: no way over the top of ladder %d, holding on\n", vrc.ladder );
	vrc.mantle_blocked = true;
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
static void VR_ClimbDismount( float head_yaw )
{
	vec3_t dirs[4], center, back;
	float top, forward, len;
	qboolean duck;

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
	qboolean allowed = vr_ladders.value && cls.state == ca_active && cls.key_dest == key_game
		&& cl.local.health > 0 && !cl.intermission && !cl_nopred.value;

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
			Con_Reportf( "VR: the way off the ladder is blocked%s\n", vrc.hand >= 0 ? ", holding on" : "" );
			vrc.mantle = false;
			vrc.mantle_blocked = true;
			vrc.prev_valid = false;
		}
		return;
	}

	qboolean was_climbing = vrc.hand >= 0;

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
			if( vrc.hand < 0 )
			{
				vrc.climbed = 0.0f;
				vrc.mantle_blocked = false;
				vrc.press_valid = false;
				vrc.press_owed = 0.0f;
			}
			vrc.holding[hand] = true;
			vrc.hand = hand; // the newest grip climbs
			vrc.prev_valid = false;
			vrc.ladder = number;
			VectorCopy( mins, vrc.absmin );
			VectorCopy( maxs, vrc.absmax );
			VR_Haptic( hand, 0.04f, 0.6f );
		}

		if( squeeze >= VR_CLIMB_HOLD )
			vrc.squeeze_down[hand] = true;
		else if( squeeze < VR_CLIMB_LET_GO )
			vrc.squeeze_down[hand] = false;
	}

	// the last hand let go: step off onto a landing where the head faces, if there's one
	if( vrc.hand < 0 )
	{
		if( was_climbing )
			VR_ClimbDismount( head_yaw );
		return;
	}

	vrc.hand_z = Q_max( tracked[vrc.hand][2], drawn[vrc.hand][2] );

	// pulled up far enough to see over the top: climb over it
	if( vrc.mantle_blocked && head[2] < vrc.absmax[2] + VR_MANTLE_HEAD - VR_MANTLE_RETRY )
		vrc.mantle_blocked = false;
	if( !vrc.mantle_blocked && head[2] > vrc.absmax[2] + VR_MANTLE_HEAD )
		VR_ClimbMantle( head_yaw );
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
is: what the box is seen to move toward the ladder goes into the room
scale gap (VR_RoomShift), so the view doesn't slide; what's asked for
but not seen (the box is blocked) is at most VR_CLIMB_PRESS_OWED, and
leaks away.
*/
static void VR_ClimbPress( float dt, vec3_t move )
{
	int axis = ( vrc.absmax[0] - vrc.absmin[0] <= vrc.absmax[1] - vrc.absmin[1] ) ? 0 : 1, other = !axis;
	float o = cl.simorg[axis], lo = vrc.absmin[axis], hi = vrc.absmax[axis];
	float dir = ( o < ( lo + hi ) * 0.5f ) ? 1.0f : -1.0f;
	float left = dir > 0.0f ? hi - ( o + 16.0f ) : ( o - 16.0f ) - lo; // to the far face
	float step;

	// credit what the box moved toward the ladder since the last command
	if( vrc.press_valid )
	{
		float got = bound( 0.0f, ( o - vrc.press_last ) * dir, vrc.press_owed );

		if( got > 0.0f )
		{
			vec3_t shift = { 0.0f, 0.0f, 0.0f };

			shift[axis] = got * dir;
			VR_RoomShift( shift );
			vrc.press_owed -= got;
		}
	}
	vrc.press_owed = Q_max( 0.0f, vrc.press_owed - VR_CLIMB_PRESS_LEAK * dt );
	vrc.press_last = o;
	vrc.press_valid = true;

	// in front of the ladder, not beside its end
	if( left <= 0.0f || cl.simorg[other] + 16.0f < vrc.absmin[other] || cl.simorg[other] - 16.0f > vrc.absmax[other] )
		return;

	step = Q_min( Q_min( VR_CLIMB_PRESS_SPEED * dt, left ), VR_CLIMB_PRESS_OWED - vrc.press_owed );
	if( step <= 0.0f )
		return;

	move[axis] += step * dir;
	vrc.press_owed += step;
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

	if( !vr_ladders.value )
	{
		VR_ClimbLetGo( );
		vrc.jump_was_down = jump;
		return;
	}

	SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_GRABLADDERS );

	// jump lets go of the ladder
	if( jump && !vrc.jump_was_down && VR_Climbing( ))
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

		if( bottom < vrc.mantle_top )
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
			move[2] += stick * VR_CLIMB_STICK * dt;

		VR_ClimbPress( dt, move );
	}
	else
	{
		VectorClear( vrc.carry );
		return;
	}

	SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_CLIMB );
	VR_ClimbSend( cmd, move );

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
	if( VR_Climbing( ))
		SetBits( VR_CMD_FLAGS( cmd ), VR_CMDF_CLIMB );
}

void VR_ClimbInfo( void )
{
	if( !vr_ladders.value )
	{
		Con_Printf( "VR: ladders: the original (vr_ladders 0)\n" );
		return;
	}

	if( vrc.mantle )
		Con_Printf( "VR: ladders: getting off ladder %d (box bottom to %.1f, %.1f of %.0f forward)\n",
			vrc.ladder, vrc.mantle_top, vrc.mantle_done, vrc.mantle_forward );
	else if( vrc.hand >= 0 )
		Con_Printf( "VR: ladders: on ladder %d (top %.1f), holding with %s%s, climbed %.1f units\n", vrc.ladder, vrc.absmax[2],
			vrc.holding[VR_HAND_LEFT] ? "left " : "", vrc.holding[VR_HAND_RIGHT] ? "right " : "", vrc.climbed );
	else
		Con_Printf( "VR: ladders: not holding one (last climb %.1f units)\n", vrc.climbed );
}

#endif // XASH_OPENXR
