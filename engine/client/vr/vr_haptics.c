/*
vr_haptics.c - Half-Life: Convergence: controller vibration presets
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

// Every vibration goes through here, by name, so the same kind of thing
// always feels the same: a click is a click whether it's a menu button, a
// holster or a magazine release. Tune the feel in vr_haptic_presets.
//
// Two kinds:
// - one-shots (VR_HapticPlay): fire and forget, the runtime plays them;
// - holds (VR_HapticHold): a steady hum or a tension that rises with a
//   level, asked for every frame it should last. VR_UpdateHaptics, once a
//   frame, keeps them going with short vibrations re-sent before they run
//   out, and stops them the frame nobody asks any more. A one-shot plays
//   over a hold, which picks up again after it.
//
// vr_haptics scales everything (0 = off). Nothing here allocates or waits:
// xrApplyHapticFeedback only queues, so it's safe on the render path.

static CVAR_DEFINE_AUTO( vr_haptics, "1", FCVAR_ARCHIVE, "controller vibration strength: 0 off, 1 normal, up to 2" );

typedef struct
{
	const char *name;
	float seconds;   // one-shots; holds re-send VR_HOLD_SECONDS
	float amplitude; // 0 to 1 at vr_haptics 1 and scale 1
} vr_haptic_preset_t;

// in the order of vr_haptic_t
static const vr_haptic_preset_t vr_haptic_presets[VR_HAP_COUNT] =
{
	{ "hover",     0.015f, 0.25f }, // pointing moved onto a menu button
	{ "tick",      0.02f,  0.3f  }, // something is in reach (ammo over the shoulder), or let go
	{ "press",     0.02f,  0.4f  }, // a trigger pressed down on a menu button
	{ "click",     0.04f,  0.6f  }, // a button did something: menu click, holster, magazine release, run toggle
	{ "touch",     0.03f,  0.7f  }, // a finger or the gun pressed a button in the world
	{ "grab",      0.04f,  0.6f  }, // took hold: a ladder, a grab point on the gun, ammo, a mantle
	{ "snap",      0.08f,  1.0f  }, // something went into place: the magazine
	{ "soft",      0.04f,  0.25f }, // a gentle pulse: each charger tick
	{ "impact",    0.025f, 0.45f }, // the hand or the barrel ran into a wall
	{ "knock",     0.07f,  1.0f  }, // a hard melee hit
	{ "recoil",    0.035f, 0.55f }, // a light gun's shot: pistol, MP5, crossbow, gauss, hornets
	{ "recoil2",   0.07f,  0.9f  }, // a heavy gun's shot: 357, shotgun, MP5 grenade
	{ "rocket",    0.18f,  0.8f  }, // the RPG's launch
	{ "explosion", 0.0f,   1.0f  }, // a hold: the ground shakes (ScreenShake), amplitude at full strength
	{ "hum",       0.0f,   0.15f }, // a hold: something running in the hand (the egon), amplitude at level 1
	{ "tension",   0.0f,   0.6f  }, // a hold: a rising load (the gauss charging), amplitude at level 1
};

#define VR_HOLD_SECONDS  0.1f   // each vibration a hold sends
#define VR_HOLD_RESEND   0.035f // ... sent again this long before it runs out
#define VR_HOLD_CHANGE   0.04f  // or once its amplitude moved this much
#define VR_SHAKE_FULL    16.0f  // ScreenShake amplitude at full strength (env_shake's maximum)
#define VR_SHAKE_LONGEST 4.0f   // seconds; earthquakes last longer, the hands don't need to
#define VR_GAUSS_FULL    4.0f   // seconds the gauss takes to charge fully in singleplayer

typedef struct
{
	// a one-shot playing
	double pulse_until;
	float pulse_amp;

	// a hold asked since the last update, and the strongest one
	qboolean asked;
	float asked_amp;
	vr_haptic_t asked_kind;

	// what's playing for the holds
	float sent;        // 0 = nothing
	double sent_until;
	vr_haptic_t sent_kind;
} vr_haptic_hand_t;

static struct
{
	vr_haptic_hand_t hand[2];

	// the ground shaking (ScreenShake): fades out like the client's shake
	float shake_amp;
	double shake_start, shake_until;

	// the gauss being charged (alt fire held)
	double gauss_start;
} vrh;

static float VR_HapticStrength( void )
{
	return bound( 0.0f, vr_haptics.value, 2.0f );
}

static int VR_HapticFind( const char *name )
{
	for( int i = 0; i < VR_HAP_COUNT; i++ )
	{
		if( !Q_stricmp( name, vr_haptic_presets[i].name ))
			return i;
	}
	return -1;
}

/*
VR_HapticPlay

A one-shot preset in one hand (VR_HAND_LEFT, VR_HAND_RIGHT) or both
(VR_HAPTIC_BOTH), scale 1 as tuned. A pulse much weaker than one still
playing is dropped, so a hover tick doesn't cut a recoil short.
*/
void VR_HapticPlay( int hand, vr_haptic_t preset, float scale )
{
	const vr_haptic_preset_t *p;
	float amp;

	if( preset < 0 || preset >= VR_HAP_COUNT || vr_haptic_presets[preset].seconds <= 0.0f )
		return;

	if( hand == VR_HAPTIC_BOTH )
	{
		VR_HapticPlay( VR_HAND_LEFT, preset, scale );
		VR_HapticPlay( VR_HAND_RIGHT, preset, scale );
		return;
	}

	if( hand < 0 || hand > 1 )
		return;

	p = &vr_haptic_presets[preset];
	amp = Q_min( p->amplitude * scale * VR_HapticStrength( ), 1.0f );
	if( amp < 0.01f )
		return;

	{
		vr_haptic_hand_t *h = &vrh.hand[hand];

		if( host.realtime < h->pulse_until && amp < h->pulse_amp * 0.5f )
			return;

		VR_HapticOutput( hand, p->seconds, amp );
		h->pulse_until = host.realtime + p->seconds;
		h->pulse_amp = amp;
		h->sent = 0.0f; // the pulse replaced whatever the hold sent
	}
}

// a hold's amplitude at a level (0 to 1), before vr_haptics
static float VR_HoldAmplitude( vr_haptic_t kind, float level )
{
	const float full = vr_haptic_presets[kind].amplitude;

	level = bound( 0.0f, level, 1.0f );
	if( kind == VR_HAP_TENSION )
		return full * ( 0.08f + 0.92f * level * level ); // slow at first, then climbing
	return full * level;
}

/*
VR_HapticHold

Keep a hold preset (explosion, hum, tension) going in a hand this frame,
at a level from 0 to 1. Ask again every frame it should last; the
strongest hold asked for a hand wins.
*/
void VR_HapticHold( int hand, vr_haptic_t preset, float level )
{
	float amp;

	if( preset < 0 || preset >= VR_HAP_COUNT || vr_haptic_presets[preset].seconds > 0.0f )
		return;

	if( hand == VR_HAPTIC_BOTH )
	{
		VR_HapticHold( VR_HAND_LEFT, preset, level );
		VR_HapticHold( VR_HAND_RIGHT, preset, level );
		return;
	}

	if( hand < 0 || hand > 1 )
		return;

	amp = VR_HoldAmplitude( preset, level );
	if( !vrh.hand[hand].asked || amp > vrh.hand[hand].asked_amp )
	{
		vrh.hand[hand].asked = true;
		vrh.hand[hand].asked_amp = amp;
		vrh.hand[hand].asked_kind = preset;
	}
}

/*
VR_HapticRecoil

A shot: punch is what Half-Life's weapon events kicked the view by this
frame (degrees, see VR_UpdateRecoil). The gun in hand picks light, heavy
or rocket, and the punch scales it a little within that, so the shotgun's
double shot is stronger than its single. The left hand feels it too while
it holds the gun.
*/
void VR_HapticRecoil( float punch, qboolean twohanded )
{
	const frame_t *frame = &cl.frames[cl.parsecountmod];
	vr_haptic_t preset;
	float ref, scale;

	if( punch <= 0.0f )
		return;

	if( frame->clientdata.m_iId == 8 ) // WEAPON_RPG
		preset = VR_HAP_ROCKET, ref = 5.0f;
	else if( punch >= 4.0f )
		preset = VR_HAP_RECOIL_HEAVY, ref = 8.0f;
	else preset = VR_HAP_RECOIL, ref = 2.0f;

	scale = bound( 0.75f, sqrtf( punch / ref ), 1.3f );
	VR_HapticPlay( VR_HAND_RIGHT, preset, scale );
	if( twohanded )
		VR_HapticPlay( VR_HAND_LEFT, preset, scale * 0.6f );
}

/*
VR_HapticShake

The ScreenShake user message (env_shake, the mortar, the gargantua, the
egon's beam): amplitude, duration and frequency as unsigned shorts, 4.12,
4.12 and 8.8 fixed. Its amplitude is already the player's own (the
server leaves out players off the ground). Both hands rumble and fade out
over its duration, as the client fades the camera shake. The message
still goes on to the client DLL.
*/
void VR_HapticShake( const byte *buf, int size )
{
	float amp, duration;

	if( size < 6 )
		return;

	amp = (float)( buf[0] | ( buf[1] << 8 )) / (float)( 1 << 12 );
	duration = (float)( buf[2] | ( buf[3] << 8 )) / (float)( 1 << 12 );

	if( amp <= 0.0f || duration <= 0.0f )
	{
		vrh.shake_until = 0.0;
		return;
	}

	amp = Q_min( amp / VR_SHAKE_FULL, 1.0f );
	duration = Q_min( duration, VR_SHAKE_LONGEST );

	// a weaker shake doesn't cut a stronger one short
	if( host.realtime < vrh.shake_until )
	{
		float left = vrh.shake_amp * (float)(( vrh.shake_until - host.realtime ) / ( vrh.shake_until - vrh.shake_start ));

		if( left > amp )
			return;
	}

	vrh.shake_amp = amp;
	vrh.shake_start = host.realtime;
	vrh.shake_until = host.realtime + duration;
}

/*
VR_WeaponHaptics

From VR_CreateMove, once its buttons are final: guns that run while a
button is held. The egon hums in the hand while it fires; the gauss's
charge (alt fire held) rises as a tension until it's full. Only with
ammo, from the game's last frame (needs cl_lw, as manual reload does).
*/
void VR_WeaponHaptics( const usercmd_t *cmd )
{
	const frame_t *frame = &cl.frames[cl.parsecountmod];
	int id = frame->clientdata.m_iId;
	qboolean ammo = frame->clientdata.vuser4[1] > 0.0f;

	if( !cl_lw.value || cls.key_dest != key_game )
	{
		vrh.gauss_start = 0.0;
		return;
	}

	if( id == 10 && FBitSet( cmd->buttons, IN_ATTACK ) && ammo ) // WEAPON_EGON
		VR_HapticHold( VR_HAND_RIGHT, VR_HAP_HUM, 1.0f );

	if( id == 9 && FBitSet( cmd->buttons, IN_ATTACK2 ) && ammo ) // WEAPON_GAUSS
	{
		if( !vrh.gauss_start )
			vrh.gauss_start = host.realtime;
		VR_HapticHold( VR_HAND_RIGHT, VR_HAP_TENSION, (float)(( host.realtime - vrh.gauss_start ) / VR_GAUSS_FULL ));
	}
	else vrh.gauss_start = 0.0;
}

/*
vr_haptic <preset> [left|right|both] [scale]: try a preset in the hand.
Holds play for a second. Without arguments, lists the presets.
*/
static double vr_haptic_test_until;
static int vr_haptic_test_hand;
static vr_haptic_t vr_haptic_test_kind;

// the vr_haptic test's hold, each frame while it lasts
static void VR_HapticTestFrame( void )
{
	if( host.realtime >= vr_haptic_test_until )
		return;

	if( vr_haptic_test_kind == VR_HAP_TENSION )
		VR_HapticHold( vr_haptic_test_hand, VR_HAP_TENSION, (float)( 1.0 - ( vr_haptic_test_until - host.realtime )));
	else VR_HapticHold( vr_haptic_test_hand, vr_haptic_test_kind, 1.0f );
}

/*
VR_UpdateHaptics

Once a frame, from VR_PollEvents: plays the holds asked since the last
call, and stops the ones nobody asked for.
*/
void VR_UpdateHaptics( void )
{
	float strength = VR_HapticStrength( );
	qboolean live = VR_SessionFocused( ) && !VR_MenuOpen( ) && strength > 0.0f;

	VR_HapticTestFrame( );

	// the ground shaking is a hold on both hands while it lasts
	if( live && host.realtime < vrh.shake_until )
	{
		float frac = (float)(( vrh.shake_until - host.realtime ) / ( vrh.shake_until - vrh.shake_start ));
		VR_HapticHold( VR_HAPTIC_BOTH, VR_HAP_EXPLOSION, vrh.shake_amp * frac );
	}

	for( int hand = 0; hand < 2; hand++ )
	{
		vr_haptic_hand_t *h = &vrh.hand[hand];
		float amp = h->asked ? Q_min( h->asked_amp * strength, 1.0f ) : 0.0f;

		h->asked = false;

		if( !live || amp < 0.01f )
		{
			if( h->sent > 0.0f )
			{
				VR_HapticStop( hand );
				h->sent = 0.0f;
			}
			continue;
		}

		// a one-shot is playing: it goes first
		if( host.realtime < h->pulse_until )
			continue;

		if( h->sent <= 0.0f || fabsf( amp - h->sent ) > VR_HOLD_CHANGE || host.realtime > h->sent_until - VR_HOLD_RESEND )
		{
			VR_HapticOutput( hand, VR_HOLD_SECONDS, amp );
			h->sent = amp;
			h->sent_until = host.realtime + VR_HOLD_SECONDS;
			h->sent_kind = h->asked_kind;
		}
	}
}

// the session ended: nothing is playing any more
void VR_ResetHaptics( void )
{
	memset( &vrh, 0, sizeof( vrh ));
}

static void VR_Haptic_f( void )
{
	const char *which = Cmd_Argc( ) > 2 ? Cmd_Argv( 2 ) : "right";
	float scale = Cmd_Argc( ) > 3 ? Q_atof( Cmd_Argv( 3 )) : 1.0f;
	int preset, hand;

	if( Cmd_Argc( ) < 2 )
	{
		Con_Printf( S_USAGE "vr_haptic <preset> [left|right|both] [scale or level]\n" );
		for( int i = 0; i < VR_HAP_COUNT; i++ )
		{
			const vr_haptic_preset_t *p = &vr_haptic_presets[i];

			if( p->seconds > 0.0f )
				Con_Printf( "  %-10s %3.0f ms at %.2f\n", p->name, p->seconds * 1000.0f, p->amplitude );
			else Con_Printf( "  %-10s hold, up to %.2f\n", p->name, p->amplitude );
		}
		return;
	}

	if(( preset = VR_HapticFind( Cmd_Argv( 1 ))) < 0 )
	{
		Con_Printf( "vr_haptic: no preset \"%s\"\n", Cmd_Argv( 1 ));
		return;
	}

	hand = !Q_stricmp( which, "left" ) ? VR_HAND_LEFT : !Q_stricmp( which, "both" ) ? VR_HAPTIC_BOTH : VR_HAND_RIGHT;
	if( vr_haptic_presets[preset].seconds > 0.0f )
	{
		VR_HapticPlay( hand, preset, scale );
		return;
	}

	vr_haptic_test_until = host.realtime + 1.0;
	vr_haptic_test_hand = hand;
	vr_haptic_test_kind = preset;
	vrh.gauss_start = host.realtime; // the tension test rises over its second
}

void VR_HapticsInfo( void )
{
	Con_Printf( "haptics: strength %.2f%s\n", vr_haptics.value, VR_HapticStrength( ) > 0.0f ? "" : " (off)" );
	for( int hand = 0; hand < 2; hand++ )
	{
		const vr_haptic_hand_t *h = &vrh.hand[hand];

		Con_Printf( "  %s: %s%s\n", hand ? "right" : "left",
			host.realtime < h->pulse_until ? "pulse playing" : "quiet",
			h->sent > 0.0f ? va( ", holding %s at %.2f", vr_haptic_presets[h->sent_kind].name, h->sent ) : "" );
	}
	if( host.realtime < vrh.shake_until )
		Con_Printf( "  ground shaking at %.2f for %.1f s more\n", vrh.shake_amp, vrh.shake_until - host.realtime );
}

void VR_HapticsInit( void )
{
	Cvar_RegisterVariable( &vr_haptics );
	Cmd_AddCommand( "vr_haptic", VR_Haptic_f, "try a controller vibration preset: vr_haptic <preset> [left|right|both] [scale]" );
}

#endif // XASH_OPENXR
