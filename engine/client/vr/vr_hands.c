/*
vr_hands.c - Half-Life: Convergence: the player's hands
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
#include "studio.h"
#include "entity_types.h"
#include "ref_common.h" // ref.dllFuncs, for the placeholder hands
#include "const.h" // kRenderTransTexture

// The hands are our own model, models/vr/hands.mdl, drawn as two entities the
// engine owns, wherever the tracked hands are (kept out of walls). The weapon is a separate model the right hand holds. Contract with
// the model:
//
// - the origin is where the hand grips, like our VR weapon models, so a held
//   VR weapon lines up with the hand without offsets;
// - a bodypart named "hands" with four submodels: 0 right bare, 1 right HEV,
//   2 left bare, 3 left HEV (HEV once the player has the suit);
// - animations found by name: "grip_<weapon>" while the right hand holds that
//   weapon (grip_9mmAR for v_9mmAR.mdl), else "grip_default"; an empty hand
//   plays "hand". In all of them blend 0 follows the trigger (index finger);
//   in "hand" the frame follows the grip (open to fist);
// - the left hand on one of a weapon's grab points plays that grab point's
//   animation (see vr_weaponmodels.c), a still pose with blend 0 following
//   the trigger like the grips; "grab_default" when the model hasn't got it.
//
// The model is loaded with the map (VR_LoadHandModel), never while drawing.
static CVAR_DEFINE_AUTO( vr_hands, "1", FCVAR_ARCHIVE, "draw the player's hands (models/vr/hands.mdl)" );
static CVAR_DEFINE_AUTO( vr_debug_handsuit, "-1", 0, "developer: hands without (0) or with (1) the HEV suit; -1 = the player's real suit" );
static CVAR_DEFINE_AUTO( vr_handmarkers, "1", FCVAR_ARCHIVE, "placeholder hands: 0 off, 1 while there's no models/vr/hands.mdl, 2 always" );

#define VR_WEAPON_SUIT 31 // Half-Life's suit bit in the weapons bits
#define VR_GRIP_CACHE  32

static struct
{
	model_t     *model;
	cl_entity_t  ents[2];
	int          seq_hand;          // empty hand, -1 if the model has none
	int          seq_grip_default;  // holding a weapon without its own grip
	int          bodypart;          // the "hands" bodypart, -1 if missing
	int          body_base;
	int          body_count;

	struct
	{
		const model_t *weapon;
		int seq;
	} grips[VR_GRIP_CACHE];
	int num_grips;

	float        point[2];          // how much each free hand points its finger (VR_SetHandPoint)

	// what vr_info reports
	int          shown_seq[2];
} vrh;

/*
VR_SetHandPoint

A free hand near a button points its index finger, the other fingers
closed, by this weight (0..1), like Half-Life: Alyx's prop_handpose: the
hand isn't moved, only its pose blends. Set every frame by VR_SnapHands.
*/
void VR_SetHandPoint( int hand, float weight )
{
	if( hand >= 0 && hand < 2 )
		vrh.point[hand] = weight;
}

// the fingers, blended toward pointing (index out, the rest closed) by the hand's weight
static void VR_PointedFingers( int hand, float *trigger, float *squeeze )
{
	float w = vrh.point[hand];

	VR_HandFingers( hand, trigger, squeeze );
	*trigger += ( 0.0f - *trigger ) * w;
	*squeeze += ( 1.0f - *squeeze ) * w;
}

void VR_HandsInit( void )
{
	Cvar_RegisterVariable( &vr_hands );
	Cvar_RegisterVariable( &vr_debug_handsuit );
	Cvar_RegisterVariable( &vr_handmarkers );
}

static int VR_FindSequence( const studiohdr_t *hdr, const char *name )
{
	const mstudioseqdesc_t *seq = (const mstudioseqdesc_t *)((const byte *)hdr + hdr->seqindex);

	for( int i = 0; i < hdr->numseq; i++ )
	{
		if( !Q_stricmp( seq[i].label, name ))
			return i;
	}

	return -1;
}

int VR_HandSequence( const char *name )
{
	studiohdr_t *hdr;

	if( !vrh.model || !name || !name[0] || !( hdr = Mod_StudioExtradata( vrh.model )))
		return -1;
	return VR_FindSequence( hdr, name );
}

void VR_LoadHandModel( void )
{
	const char *path = "models/vr/hands.mdl";
	studiohdr_t *hdr;

	vrh.model = NULL;
	vrh.num_grips = 0;

	if( !VR_Active( ) || !FS_FileExists( path, false ))
		return;

	vrh.model = Mod_ForName( path, false, false );
	if( !vrh.model || vrh.model->type != mod_studio || !( hdr = Mod_StudioExtradata( vrh.model )) || hdr->numseq <= 0 )
	{
		Con_Printf( S_WARN "VR: %s isn't a usable studio model, no hands\n", path );
		vrh.model = NULL;
		return;
	}

	vrh.seq_hand = VR_FindSequence( hdr, "hand" );
	vrh.seq_grip_default = VR_FindSequence( hdr, "grip_default" );

	vrh.bodypart = -1;
	vrh.body_base = 1;
	vrh.body_count = 1;
	{
		const mstudiobodyparts_t *parts = (const mstudiobodyparts_t *)((const byte *)hdr + hdr->bodypartindex);

		for( int i = 0; i < hdr->numbodyparts; i++ )
		{
			if( !Q_stricmp( parts[i].name, "hands" ))
			{
				vrh.bodypart = i;
				vrh.body_base = Q_max( 1, parts[i].base );
				vrh.body_count = Q_max( 1, parts[i].nummodels );
				break;
			}
		}
	}

	Con_Reportf( "VR: hands from %s: %d animations, %s, %s, %s\n", path, hdr->numseq,
		vrh.seq_hand >= 0 ? "\"hand\"" : "no \"hand\"",
		vrh.seq_grip_default >= 0 ? "\"grip_default\"" : "no \"grip_default\"",
		vrh.bodypart >= 0 ? va( "%d hand bodies", vrh.body_count ) : "no \"hands\" bodypart" );
}

// the right hand's animation for holding this weapon (Half-Life's model, so
// grip_9mmAR stays right after our VR model is swapped in)
static int VR_GripSequence( const model_t *weapon )
{
	studiohdr_t *hdr = Mod_StudioExtradata( vrh.model );
	char name[64];
	const char *base;
	int i, seq;

	for( i = 0; i < vrh.num_grips; i++ )
	{
		if( vrh.grips[i].weapon == weapon )
			return vrh.grips[i].seq;
	}

	base = COM_FileWithoutPath( weapon->name );
	if( !Q_strnicmp( base, "v_", 2 ))
		base += 2;
	Q_snprintf( name, sizeof( name ), "grip_%s", base );
	COM_StripExtension( name );

	seq = hdr ? VR_FindSequence( hdr, name ) : -1;
	if( seq < 0 )
		seq = vrh.seq_grip_default;
	if( seq < 0 )
		seq = 0;

	if( vrh.num_grips < VR_GRIP_CACHE )
	{
		vrh.grips[vrh.num_grips].weapon = weapon;
		vrh.grips[vrh.num_grips].seq = seq;
		vrh.num_grips++;
	}

	return seq;
}

static qboolean VR_HasSuit( void )
{
	if( vr_debug_handsuit.value >= 0.0f )
		return vr_debug_handsuit.value != 0.0f;
	return FBitSet( cl.local.weapons, BIT( VR_WEAPON_SUIT )) != 0;
}

/*
VR_AddHands

Called at the end of VR_UpdateHands, before the eyes are drawn: puts both
hands where the tracked hands are and adds them to this frame's scene
(CL_EmitEntities already built it, R_ClearScene only runs next frame).
valid/origin/angles are the hands as drawn (origin kept out of walls,
angles in view convention); held is Half-Life's weapon model in the right
hand, or NULL. pose is -1 for a hand posed by its fingers, else the
animation of the weapon grab point it holds (VR_POSE_FIST: a closed hand).
A free hand near a button points its finger by VR_SetHandPoint's weight.
*/
void VR_AddHands( const qboolean valid[2], const vec3_t origin[2], const vec3_t angles[2], const model_t *held, const int pose[2] )
{
	const qboolean suit = VR_HasSuit( );

	vrh.shown_seq[0] = vrh.shown_seq[1] = -1;

	if( !vrh.model || !vr_hands.value || cls.state != ca_active || cl.local.health <= 0 )
		return;

	for( int hand = 0; hand < 2; hand++ )
	{
		cl_entity_t *ent = &vrh.ents[hand];
		float trigger, squeeze;
		int seq, sub;

		if( !valid[hand] )
			continue;

		VR_PointedFingers( hand, &trigger, &squeeze );

		if( pose[hand] >= 0 )
		{
			seq = pose[hand];
			squeeze = 0.0f; // still pose, like the grips
		}
		else if( hand == VR_HAND_RIGHT && held )
		{
			seq = VR_GripSequence( held );
			squeeze = 0.0f; // the grip animation already holds the gun
		}
		else
		{
			seq = vrh.seq_hand >= 0 ? vrh.seq_hand : 0;
			if( pose[hand] == VR_POSE_FIST )
				squeeze = 1.0f;
		}

		memset( ent, 0, sizeof( *ent ));
		ent->model = vrh.model;
		ent->curstate.rendermode = kRenderNormal;
		ent->curstate.renderamt = 255;

		VectorCopy( origin[hand], ent->origin );
		VectorCopy( angles[hand], ent->angles );
		ent->angles[PITCH] = -ent->angles[PITCH]; // models use the opposite pitch sign
		VectorCopy( ent->origin, ent->curstate.origin );
		VectorCopy( ent->angles, ent->curstate.angles );
		VectorCopy( ent->origin, ent->latched.prevorigin );
		VectorCopy( ent->angles, ent->latched.prevangles );

		// a still pose: the frame and blend come from the fingers, not from time
		ent->curstate.sequence = seq;
		ent->latched.prevsequence = seq;
		ent->curstate.animtime = cl.time;
		ent->curstate.framerate = 0.0f;
		ent->curstate.frame = squeeze * 255.0f;
		ent->curstate.blending[0] = ent->latched.prevblending[0] = (byte)( trigger * 255.0f );

		sub = ( hand == VR_HAND_LEFT ? 2 : 0 ) + ( suit ? 1 : 0 );
		ent->curstate.body = ( vrh.bodypart >= 0 ) ? Q_min( sub, vrh.body_count - 1 ) * vrh.body_base : 0;

		CL_AddVisibleEntity( ent, ET_NORMAL );
		vrh.shown_seq[hand] = seq;
	}
}

/*
VR_MarkerBox

One box of a placeholder hand: lo/hi are forward, right, up from the grip in
the hand's axes. Each face gets its own shade, so the shape reads without
lighting.
*/
static void VR_MarkerBox( const vec3_t org, const vec3_t f, const vec3_t r, const vec3_t u,
	const vec3_t lo, const vec3_t hi, const byte rgb[3], int alpha )
{
	// corner i: bit 0 forward, bit 1 right, bit 2 up
	static const byte faces[6][4] = {
		{ 4, 5, 7, 6 }, // up
		{ 0, 2, 3, 1 }, // down
		{ 1, 3, 7, 5 }, // forward
		{ 0, 4, 6, 2 }, // back
		{ 2, 6, 7, 3 }, // right
		{ 0, 1, 5, 4 }, // left
	};
	static const float shade[6] = { 1.0f, 0.45f, 0.85f, 0.55f, 0.7f, 0.7f };
	vec3_t corner[8];

	for( int i = 0; i < 8; i++ )
	{
		const float a = ( i & 1 ) ? hi[0] : lo[0];
		const float b = ( i & 2 ) ? hi[1] : lo[1];
		const float c = ( i & 4 ) ? hi[2] : lo[2];

		for( int k = 0; k < 3; k++ )
			corner[i][k] = org[k] + f[k] * a + r[k] * b + u[k] * c;
	}

	ref.dllFuncs.Begin( TRI_QUADS );
	for( int i = 0; i < 6; i++ )
	{
		ref.dllFuncs.Color4ub( (byte)( rgb[0] * shade[i] ), (byte)( rgb[1] * shade[i] ), (byte)( rgb[2] * shade[i] ), alpha );
		for( int k = 0; k < 4; k++ )
			ref.dllFuncs.Vertex3fv( corner[faces[i][k]] );
	}
	ref.dllFuncs.End( );
}

/*
VR_DrawHandMarkers

Placeholder hands until models/vr/hands.mdl exists (vr_handmarkers): a fist
sized box at each drawn hand (kept out of walls, so this is where the game
thinks the hand is) and an index finger along the aim that curls with the
trigger. Gripping brightens the hand. Called from VR_DrawTransparent in the
eye passes, so it's TriAPI only: no allocation, nothing loaded.
*/
void VR_DrawHandMarkers( const qboolean valid[2], const vec3_t origin[2], const vec3_t angles[2] )
{
	int white;

	if( vr_handmarkers.value <= 0.0f || ( vrh.model && vr_hands.value && vr_handmarkers.value < 2.0f ))
		return;
	if( cls.state != ca_active || cl.local.health <= 0 || ( !valid[0] && !valid[1] ))
		return;

	white = ref.dllFuncs.GL_FindTexture( REF_WHITE_TEXTURE );
	if( !white )
		return;

	ref.dllFuncs.GL_Bind( XASH_TEXTURE0, white );
	ref.dllFuncs.TriRenderMode( kRenderTransTexture );
	ref.dllFuncs.CullFace( TRI_NONE );

	for( int hand = 0; hand < 2; hand++ )
	{
		// game units (about 2.5 cm each): a fist around the grip, then the finger
		static const vec3_t fist_lo = { -1.2f, -0.9f, -1.8f }, fist_hi = { 1.3f, 0.9f, 1.3f };
		vec3_t f, r, u, lo, hi;
		float trigger, squeeze;
		byte rgb[3];

		if( !valid[hand] )
			continue;

		VR_PointedFingers( hand, &trigger, &squeeze );
		AngleVectors( angles[hand], f, r, u );

		// HUD orange; the left hand a little yellower, so the two can be told apart
		rgb[0] = 255;
		rgb[1] = hand == VR_HAND_LEFT ? 200 : 160;
		rgb[2] = (byte)( 40 * squeeze );
		VR_MarkerBox( origin[hand], f, r, u, fist_lo, fist_hi, rgb, (int)( 150 + 80 * squeeze ));

		// the index finger: straight along the aim, curled up by the trigger
		VectorSet( lo, fist_hi[0], -0.25f, 0.55f );
		VectorSet( hi, fist_hi[0] + 2.8f * ( 1.0f - 0.8f * trigger ), 0.25f, 1.05f );
		rgb[2] = (byte)( 120 * trigger );
		VR_MarkerBox( origin[hand], f, r, u, lo, hi, rgb, 220 );
	}

	ref.dllFuncs.CullFace( TRI_FRONT );
	ref.dllFuncs.TriRenderMode( kRenderNormal );
}

void VR_HandsInfo( void )
{
	studiohdr_t *hdr;

	if( !vrh.model || !( hdr = Mod_StudioExtradata( vrh.model )))
	{
		Con_Printf( "VR: hands: no models/vr/hands.mdl\n" );
		return;
	}

	for( int hand = 0; hand < 2; hand++ )
	{
		const mstudioseqdesc_t *seq = (const mstudioseqdesc_t *)((const byte *)hdr + hdr->seqindex);
		int s = vrh.shown_seq[hand];

		Con_Printf( "VR: %s hand: %s, body %d\n", hand == VR_HAND_LEFT ? "left" : "right",
			( s >= 0 && s < hdr->numseq ) ? seq[s].label : "not drawn", vrh.ents[hand].curstate.body );
	}
}

#endif // XASH_OPENXR
