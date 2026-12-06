/*
vr_grip.c - Half-Life: Convergence: where the hand holds Half-Life's weapon models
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
#include "mod_local.h" // Mod_StudioExtradata

// Half-Life's weapon models were made for a camera, not a hand: each sits
// somewhere else relative to the view. A grip says where a model goes in
// the right hand: the model point that lands on the controller's grip
// ("forward right up" in model units from the model's origin) and the
// model's turn against the hand's aim ("pitch yaw roll", degrees, view
// convention). Placed, a model point p goes to R * ( p - offset ) in the
// hand's axes.
//
// Where a grip comes from, first match wins:
// 1. vr_grips.txt in the game folder: "<model> f r u pitch yaw roll" lines,
//    written by vr_grip_save, read with the map;
// 2. vr_grip_table below, values tuned in the headset and copied in;
// 3. the model's own right hand: the middle of the vertices on its
//    "R Hand" and "R Finger" bones at the idle pose (the left hand's when
//    the model has no right one), which is where it held the weapon;
// 4. vr_viewmodel_grip, for a model with no hand at all.
// Our own VR weapon models (models/vr/) have their origin at the grip and
// never come here.
//
// Live tuning (vr_grip_edit 1): squeezing the left grip takes hold of the
// gun in the right hand, and it follows the left controller (moved and
// turned) until the grip is let go, like moving a gun around in one's own
// hand. vr_grip prints or sets the held weapon's grip, vr_grip_reset drops
// what was changed, vr_grip_save writes every changed grip to vr_grips.txt.
static CVAR_DEFINE_AUTO( vr_grip_edit, "0", 0, "developer: the left grip moves and turns the weapon in the right hand, to tune where Half-Life's weapon models sit; vr_grip_save keeps it" );
static CVAR_DEFINE_AUTO( vr_viewmodel_grip, "12 6 -9", FCVAR_ARCHIVE, "where the hand holds a weapon model with no hand of its own, \"forward right up\" in model units from its origin" );

#define VR_GRIP_FILE    "vr_grips.txt"
#define VR_MAX_GRIPS    48
#define VR_GRIP_BONES   128

typedef struct
{
	const char *model; // file name, no path or extension
	float       offset[3];
	float       angles[3];
} vr_grip_default_t;

// tuned in the headset (vr_grip_edit, then vr_grip prints the line), or
// worked out for models whose hand bones aren't named
static const vr_grip_default_t vr_grip_table[] =
{
	// the MP5's bones are Bone01..: the middle of the hand with fingers
	// (Bone05 and below) at the idle pose, worked out from the decompiled model
	{ "v_9mmAR", { 12.3f, 2.2f, -5.7f }, { 0.0f, 0.0f, 0.0f } },
	// its own hand's grip point, tipped 30 degrees further forward than the guns:
	// the crowbar felt right at vr_handpitch 45 where the guns did at 15
	{ "v_crowbar", { 10.9f, 8.3f, -12.8f }, { 30.0f, 0.0f, 0.0f } },
};

enum
{
	VR_GRIP_FROM_CVAR = 0,
	VR_GRIP_FROM_HAND,
	VR_GRIP_FROM_TABLE,
	VR_GRIP_FROM_FILE,
	VR_GRIP_FROM_EDIT,
};

static const char *vr_grip_from_names[] = { "vr_viewmodel_grip", "its own hand", "the built-in table", VR_GRIP_FILE, "edited" };

typedef struct
{
	char           name[32]; // file name, no path or extension
	const model_t *model; // NULL until it's seen while loaded
	int            from; // VR_GRIP_FROM_*
	vec3_t         offset, angles;
	qboolean       hand_valid; // the model's own hand was found
	vec3_t         hand_offset; // ... here
} vr_grip_t;

static struct
{
	vr_grip_t grips[VR_MAX_GRIPS];
	int       num_grips;
	int       version; // goes up whenever a grip changes, see VR_GripVersion

	// vr_grip_edit: the gun follows the left controller while it grips
	qboolean  dragging;
	matrix3x4 drag_hand_start; // the left controller in the right hand's space when it took hold
	matrix3x4 drag_grip_start; // the grip's transform then
	vr_grip_t *drag_grip;
	char      file_lines[VR_MAX_GRIPS][96]; // vr_grips.txt lines kept for models not loaded, so a save doesn't lose them
	int       num_file_lines;
} vrg;

static void VR_GripName( const model_t *model, char *out, size_t size )
{
	COM_FileBase( model->name, out, size );
}

/*
VR_HandCenter

The middle of the weapon hand in a Half-Life weapon model at its idle pose:
the vertices on the "R Hand" and "R Finger" bones, all bodyparts' default
bodies (the arms may be a bodypart of their own). Models that only have a
left hand use that. Runs with the map, never while drawing.
*/
static qboolean VR_HandCenter( model_t *model, vec3_t out )
{
	static matrix3x4 bones[VR_GRIP_BONES];
	studiohdr_t *hdr = Mod_StudioExtradata( model );
	const mstudiobone_t *pbones;
	const mstudiobodyparts_t *parts;

	if( !hdr || !VR_IdleBones( hdr, bones, VR_GRIP_BONES ))
		return false;

	pbones = (const mstudiobone_t *)((const byte *)hdr + hdr->boneindex);
	parts = (const mstudiobodyparts_t *)((const byte *)hdr + hdr->bodypartindex);

	for( int side = 0; side < 2; side++ )
	{
		const char *hand = side ? "L Hand" : "R Hand", *finger = side ? "L Finger" : "R Finger";
		vec3_t sum = { 0.0f, 0.0f, 0.0f };
		int count = 0;

		for( int i = 0; i < hdr->numbodyparts; i++ )
		{
			const mstudiomodel_t *sub;
			const vec3_t *verts;
			const byte *vertbone;

			if( parts[i].nummodels <= 0 )
				continue;

			sub = (const mstudiomodel_t *)((const byte *)hdr + parts[i].modelindex);
			verts = (const vec3_t *)((const byte *)hdr + sub->vertindex);
			vertbone = (const byte *)hdr + sub->vertinfoindex;

			for( int j = 0; j < sub->numverts; j++ )
			{
				const char *bone;
				vec3_t v;

				if( vertbone[j] >= hdr->numbones )
					continue;

				bone = pbones[vertbone[j]].name;
				if( !Q_stristr( bone, hand ) && !Q_stristr( bone, finger ))
					continue;

				Matrix3x4_VectorTransform( bones[vertbone[j]], verts[j], v );
				VectorAdd( sum, v, sum );
				count++;
			}
		}

		if( count >= 8 )
		{
			// model space is forward, left, up; a grip is forward, right, up
			VectorScale( sum, 1.0f / count, out );
			out[1] = -out[1];
			return true;
		}
	}

	return false;
}

static vr_grip_t *VR_FindGrip( const char *name )
{
	for( int i = 0; i < vrg.num_grips; i++ )
	{
		if( !Q_stricmp( vrg.grips[i].name, name ))
			return &vrg.grips[i];
	}

	return NULL;
}

static vr_grip_t *VR_NewGrip( const char *name )
{
	vr_grip_t *g = VR_FindGrip( name );

	if( g )
		return g;
	if( vrg.num_grips == VR_MAX_GRIPS )
		return NULL;

	g = &vrg.grips[vrg.num_grips++];
	memset( g, 0, sizeof( *g ));
	Q_strncpy( g->name, name, sizeof( g->name ));
	return g;
}

// the grip a model gets without vr_grips.txt or edits
static void VR_DefaultGrip( vr_grip_t *g )
{
	for( size_t i = 0; i < ARRAYSIZE( vr_grip_table ); i++ )
	{
		if( vr_grip_table[i].model && !Q_stricmp( vr_grip_table[i].model, g->name ))
		{
			VectorCopy( vr_grip_table[i].offset, g->offset );
			VectorCopy( vr_grip_table[i].angles, g->angles );
			g->from = VR_GRIP_FROM_TABLE;
			return;
		}
	}

	VectorClear( g->angles );
	if( g->hand_valid )
	{
		VectorCopy( g->hand_offset, g->offset );
		g->from = VR_GRIP_FROM_HAND;
	}
	else
	{
		VectorSet( g->offset, 12.0f, 6.0f, -9.0f );
		sscanf( vr_viewmodel_grip.string, "%f %f %f", &g->offset[0], &g->offset[1], &g->offset[2] );
		g->from = VR_GRIP_FROM_CVAR;
	}
}

/*
VR_LoadGrips

With the map (VR_LoadModels): every Half-Life weapon model loaded gets its
grip, from vr_grips.txt, the table or its own hand. Edits made this
session stay.
*/
void VR_LoadGrips( void )
{
	char *data, *p, token[64];

	vrg.dragging = false;
	vrg.drag_grip = NULL;

	for( int i = 0; i < vrg.num_grips; i++ )
		vrg.grips[i].model = NULL; // the map's models are new

	if( !VR_Active( ))
		return;

	for( int i = 1; i < cl.nummodels && i < MAX_MODELS; i++ )
	{
		model_t *mod = cl.models[i];
		char name[32];
		vr_grip_t *g;

		if( !mod || mod->type != mod_studio || Q_strnicmp( COM_FileWithoutPath( mod->name ), "v_", 2 ) || VR_IsVRWeaponModel( mod ))
			continue;

		VR_GripName( mod, name, sizeof( name ));
		if( !( g = VR_NewGrip( name )))
			break;

		g->model = mod;
		g->hand_valid = VR_HandCenter( mod, g->hand_offset );
		if( g->from != VR_GRIP_FROM_EDIT )
			VR_DefaultGrip( g );
	}

	// vr_grips.txt: "<model> f r u pitch yaw roll"
	vrg.num_file_lines = 0;
	if( FS_FileExists( VR_GRIP_FILE, false ) && ( data = (char *)FS_LoadFile( VR_GRIP_FILE, NULL, false )))
	{
		p = data;
		while(( p = COM_ParseFile( p, token, sizeof( token ))) != NULL )
		{
			char name[32];
			float v[6];
			int n;
			vr_grip_t *g;

			Q_strncpy( name, token, sizeof( name ));
			for( n = 0; n < 6; n++ )
			{
				if( !( p = COM_ParseFile( p, token, sizeof( token ))))
					break;
				v[n] = Q_atof( token );
			}
			if( n < 6 )
			{
				Con_Printf( S_WARN "VR: %s: \"%s\" is incomplete\n", VR_GRIP_FILE, name );
				break;
			}

			if( vrg.num_file_lines < VR_MAX_GRIPS )
			{
				Q_snprintf( vrg.file_lines[vrg.num_file_lines++], sizeof( vrg.file_lines[0] ), "%s %g %g %g %g %g %g",
					name, v[0], v[1], v[2], v[3], v[4], v[5] );
			}

			g = VR_FindGrip( name );
			if( !g || !g->model || g->from == VR_GRIP_FROM_EDIT )
				continue;

			VectorSet( g->offset, v[0], v[1], v[2] );
			VectorSet( g->angles, v[3], v[4], v[5] );
			g->from = VR_GRIP_FROM_FILE;
		}
		Mem_Free( data );
	}

	for( int i = 0; i < vrg.num_grips; i++ )
	{
		const vr_grip_t *g = &vrg.grips[i];

		if( g->model )
			Con_Reportf( "VR: %s grip %.1f %.1f %.1f, turned %.0f %.0f %.0f, from %s\n", g->name,
				g->offset[0], g->offset[1], g->offset[2], g->angles[0], g->angles[1], g->angles[2], vr_grip_from_names[g->from] );
	}

	vrg.version++;
}

// the loaded grip for a Half-Life weapon model, NULL if it has none
static vr_grip_t *VR_ModelGrip( const model_t *model )
{
	for( int i = 0; model && i < vrg.num_grips; i++ )
	{
		if( vrg.grips[i].model == model )
			return &vrg.grips[i];
	}

	return NULL;
}

int VR_GripVersion( void )
{
	// vr_viewmodel_grip still applies to models without a hand
	if( FBitSet( vr_viewmodel_grip.flags, FCVAR_CHANGED ))
	{
		ClearBits( vr_viewmodel_grip.flags, FCVAR_CHANGED );
		for( int i = 0; i < vrg.num_grips; i++ )
		{
			if( vrg.grips[i].from == VR_GRIP_FROM_CVAR )
				VR_DefaultGrip( &vrg.grips[i] );
		}
		vrg.version++;
	}

	return vrg.version;
}

/*
VR_GripMatrix

A grip as a transform from model space into the hand's space, both in
the model convention (forward, left, up): p -> R * ( p - offset ).
*/
static void VR_GripMatrix( const vec3_t offset, const vec3_t angles, matrix3x4 out )
{
	vec3_t f, r, u, o, t;

	AngleVectors( angles, f, r, u );
	for( int i = 0; i < 3; i++ )
	{
		out[i][0] = f[i];
		out[i][1] = -r[i];
		out[i][2] = u[i];
	}
	VectorSet( o, offset[0], -offset[1], offset[2] );
	Matrix3x4_VectorRotate( out, o, t );
	out[0][3] = -t[0];
	out[1][3] = -t[1];
	out[2][3] = -t[2];
}

// ... and back
static void VR_GripFromMatrix( const matrix3x4 m, vec3_t offset, vec3_t angles )
{
	vec3_t f, r, u, t, o;

	for( int i = 0; i < 3; i++ )
	{
		f[i] = m[i][0];
		r[i] = -m[i][1];
		u[i] = m[i][2];
		t[i] = -m[i][3];
	}
	VectorsAngles( f, r, u, angles );
	Matrix3x4_VectorIRotate( m, t, o );
	VectorSet( offset, o[0], -o[1], o[2] );
}

// a pose in the world (origin, view angles) as a transform in the model convention
static void VR_PoseMatrix( const vec3_t origin, const vec3_t angles, matrix3x4 out )
{
	vec3_t f, r, u;

	AngleVectors( angles, f, r, u );
	for( int i = 0; i < 3; i++ )
	{
		out[i][0] = f[i];
		out[i][1] = -r[i];
		out[i][2] = u[i];
		out[i][3] = origin[i];
	}
}

// a rigid transform's inverse
static void VR_InvertRigid( const matrix3x4 in, matrix3x4 out )
{
	vec3_t t, o;

	for( int i = 0; i < 3; i++ )
	{
		for( int j = 0; j < 3; j++ )
			out[i][j] = in[j][i];
		t[i] = in[i][3];
	}
	Matrix3x4_VectorRotate( out, t, o );
	out[0][3] = -o[0];
	out[1][3] = -o[1];
	out[2][3] = -o[2];
}

/*
VR_GripPoint

A point of a weapon model (model space: forward, left, up) in the hand's
axes (forward, right, up) once held. Our VR models are held at their
origin, unturned.
*/
void VR_GripPoint( const model_t *model, const vec3_t point, vec3_t out )
{
	const vr_grip_t *g;
	matrix3x4 m;
	vec3_t p;

	if( VR_IsVRWeaponModel( model ))
	{
		VectorSet( out, point[0], -point[1], point[2] );
		return;
	}

	if(( g = VR_ModelGrip( model )))
		VR_GripMatrix( g->offset, g->angles, m );
	else
	{
		vec3_t ofs = { 12.0f, 6.0f, -9.0f }, ang = { 0.0f, 0.0f, 0.0f };

		sscanf( vr_viewmodel_grip.string, "%f %f %f", &ofs[0], &ofs[1], &ofs[2] );
		VR_GripMatrix( ofs, ang, m );
	}

	Matrix3x4_VectorTransform( m, point, p );
	VectorSet( out, p[0], -p[1], p[2] );
}

/*
VR_PlaceWeapon

Where a weapon model goes for a hand at origin with aim angles (view
convention): the model's origin and angles (view convention; flip the
pitch for the entity).
*/
void VR_PlaceWeapon( const model_t *model, const vec3_t origin, const vec3_t angles, vec3_t out_origin, vec3_t out_angles )
{
	matrix3x4 hand, grip, m;
	vec3_t f, r, u, zero = { 0.0f, 0.0f, 0.0f };
	const vr_grip_t *g = NULL;

	if( !VR_IsVRWeaponModel( model ))
		g = VR_ModelGrip( model );

	if( g )
		VR_GripMatrix( g->offset, g->angles, grip );
	else if( VR_IsVRWeaponModel( model ))
		VR_GripMatrix( zero, zero, grip );
	else
	{
		vec3_t ofs = { 12.0f, 6.0f, -9.0f };

		sscanf( vr_viewmodel_grip.string, "%f %f %f", &ofs[0], &ofs[1], &ofs[2] );
		VR_GripMatrix( ofs, zero, grip );
	}

	VR_PoseMatrix( origin, angles, hand );
	Matrix3x4_ConcatTransforms( m, hand, grip );

	for( int i = 0; i < 3; i++ )
	{
		f[i] = m[i][0];
		r[i] = -m[i][1];
		u[i] = m[i][2];
		out_origin[i] = m[i][3];
	}
	VectorsAngles( f, r, u, out_angles );
}

/*
VR_GripEdit

vr_grip_edit 1, every frame before the weapon is placed: a fresh squeeze
of the left grip takes hold of the weapon in the right hand; until it's
let go the weapon keeps the place and turn it had against the left
controller, so moving and turning the left hand moves and turns the gun in
the right one.
*/
void VR_GripEdit( const model_t *model, const vec3_t right_origin, const vec3_t right_angles,
	qboolean left_valid, const vec3_t left_origin, const vec3_t left_angles, float left_squeeze )
{
	matrix3x4 hand, inv, left, rel, m;
	vr_grip_t *g;

	if( !vr_grip_edit.value || !model || VR_IsVRWeaponModel( model ) || !( g = VR_ModelGrip( model )) || !left_valid )
	{
		if( vrg.dragging )
			Con_Printf( "VR: grip edit let go\n" );
		vrg.dragging = false;
		return;
	}

	VR_PoseMatrix( right_origin, right_angles, hand );
	VR_InvertRigid( hand, inv );
	VR_PoseMatrix( left_origin, left_angles, left );
	Matrix3x4_ConcatTransforms( rel, inv, left ); // the left controller in the right hand's space

	if( !vrg.dragging )
	{
		if( left_squeeze < 0.7f )
			return;

		vrg.dragging = true;
		vrg.drag_grip = g;
		Matrix3x4_Copy( vrg.drag_hand_start, rel );
		VR_GripMatrix( g->offset, g->angles, vrg.drag_grip_start );
		VR_HapticPlay( VR_HAND_LEFT, VR_HAP_GRAB, 0.85f );
		return;
	}

	if( left_squeeze < 0.3f || vrg.drag_grip != g )
	{
		vrg.dragging = false;
		VR_HapticPlay( VR_HAND_LEFT, VR_HAP_TICK, 1.0f );
		Con_Printf( "VR: %s grip %.2f %.2f %.2f %.1f %.1f %.1f (vr_grip_save keeps it)\n", g->name,
			g->offset[0], g->offset[1], g->offset[2], g->angles[0], g->angles[1], g->angles[2] );
		return;
	}

	// grip = rel * start^-1 * grip_start: the gun moves with the left controller
	VR_InvertRigid( vrg.drag_hand_start, inv );
	Matrix3x4_ConcatTransforms( m, rel, inv );
	Matrix3x4_ConcatTransforms( rel, m, vrg.drag_grip_start );
	VR_GripFromMatrix( rel, g->offset, g->angles );
	g->from = VR_GRIP_FROM_EDIT;
	vrg.version++;
}

qboolean VR_GripEditing( void )
{
	return vr_grip_edit.value && vrg.dragging;
}

void VR_GripInfo( const model_t *model )
{
	const vr_grip_t *g = VR_ModelGrip( model );

	if( !model )
		Con_Printf( "VR: grip: no weapon held\n" );
	else if( VR_IsVRWeaponModel( model ))
		Con_Printf( "VR: grip: %s is a VR model, held at its origin\n", model->name );
	else if( !g )
		Con_Printf( "VR: grip: %s has no grip loaded, vr_viewmodel_grip applies\n", model->name );
	else
	{
		Con_Printf( "VR: grip: %s %.2f %.2f %.2f, turned %.1f %.1f %.1f, from %s%s\n", g->name,
			g->offset[0], g->offset[1], g->offset[2], g->angles[0], g->angles[1], g->angles[2],
			vr_grip_from_names[g->from], vr_grip_edit.value ? ( vrg.dragging ? " (editing, held)" : " (editing)" ) : "" );
		if( g->hand_valid )
			Con_Printf( "VR: grip: its own hand is at %.2f %.2f %.2f\n", g->hand_offset[0], g->hand_offset[1], g->hand_offset[2] );
	}
}

// the weapon the right hand holds now, for the commands
static const model_t *VR_HeldWeapon( void )
{
	const model_t *m = clgame.viewent.model;

	return ( m && m->type == mod_studio ) ? m : NULL;
}

// vr_grip [f r u [pitch yaw roll]]: print or set the held weapon's grip
static void VR_Grip_f( void )
{
	const model_t *model = VR_HeldWeapon( );
	vr_grip_t *g = VR_ModelGrip( model );
	int argc = Cmd_Argc( );

	if( argc < 4 || !g || VR_IsVRWeaponModel( model ))
	{
		if( argc >= 4 )
			Con_Printf( "VR: the held weapon has no grip to set\n" );
		VR_GripInfo( model );
		if( g && !VR_IsVRWeaponModel( model ))
			Con_Printf( "    { \"%s\", { %.2ff, %.2ff, %.2ff }, { %.1ff, %.1ff, %.1ff } }, // for vr_grip_table\n", g->name,
				g->offset[0], g->offset[1], g->offset[2], g->angles[0], g->angles[1], g->angles[2] );
		return;
	}

	VectorSet( g->offset, Q_atof( Cmd_Argv( 1 )), Q_atof( Cmd_Argv( 2 )), Q_atof( Cmd_Argv( 3 )));
	if( argc >= 7 )
		VectorSet( g->angles, Q_atof( Cmd_Argv( 4 )), Q_atof( Cmd_Argv( 5 )), Q_atof( Cmd_Argv( 6 )));
	g->from = VR_GRIP_FROM_EDIT;
	vrg.version++;
	VR_GripInfo( model );
}

// vr_grip_reset [all]: the held weapon's (or every) grip back to where it came from
static void VR_GripReset_f( void )
{
	qboolean all = Cmd_Argc( ) > 1 && !Q_stricmp( Cmd_Argv( 1 ), "all" );
	const model_t *model = VR_HeldWeapon( );

	for( int i = 0; i < vrg.num_grips; i++ )
	{
		vr_grip_t *g = &vrg.grips[i];

		if( !all && g->model != model )
			continue;
		if( g->from == VR_GRIP_FROM_EDIT )
			g->from = VR_GRIP_FROM_CVAR;
		VR_DefaultGrip( g );
	}

	vrg.dragging = false;
	VR_LoadGrips( ); // vr_grips.txt again over the defaults
	VR_GripInfo( model );
}

// vr_grip_save: every edited grip into vr_grips.txt, keeping its other lines
static void VR_GripSave_f( void )
{
	file_t *f;
	int saved = 0;

	if( !( f = FS_Open( VR_GRIP_FILE, "w", true )))
	{
		Con_Printf( S_ERROR "VR: can't write %s\n", VR_GRIP_FILE );
		return;
	}

	FS_Printf( f, "// Half-Life: Convergence: where the right hand holds Half-Life's weapon models\n" );
	FS_Printf( f, "// <model> <forward> <right> <up> <pitch> <yaw> <roll>, see vr_grip.c\n" );

	for( int i = 0; i < vrg.num_grips; i++ )
	{
		const vr_grip_t *g = &vrg.grips[i];

		if( g->from != VR_GRIP_FROM_EDIT && g->from != VR_GRIP_FROM_FILE )
			continue;
		FS_Printf( f, "%s %.2f %.2f %.2f %.1f %.1f %.1f\n", g->name,
			g->offset[0], g->offset[1], g->offset[2], g->angles[0], g->angles[1], g->angles[2] );
		saved++;
	}

	// lines for models this map hasn't loaded
	for( int i = 0; i < vrg.num_file_lines; i++ )
	{
		char name[32];
		const vr_grip_t *g;

		sscanf( vrg.file_lines[i], "%31s", name );
		g = VR_FindGrip( name );
		if( g && ( g->from == VR_GRIP_FROM_EDIT || g->from == VR_GRIP_FROM_FILE ))
			continue;
		FS_Printf( f, "%s\n", vrg.file_lines[i] );
		saved++;
	}

	FS_Close( f );
	Con_Printf( "VR: %d grips saved to %s\n", saved, VR_GRIP_FILE );
}

void VR_GripInit( void )
{
	Cvar_RegisterVariable( &vr_grip_edit );
	Cvar_RegisterVariable( &vr_viewmodel_grip );
	Cmd_AddCommand( "vr_grip", VR_Grip_f, "print the held weapon's grip, or set it: vr_grip forward right up [pitch yaw roll]" );
	Cmd_AddCommand( "vr_grip_reset", VR_GripReset_f, "put the held weapon's grip (or with \"all\" every grip) back to its default or vr_grips.txt" );
	Cmd_AddCommand( "vr_grip_save", VR_GripSave_f, "write every changed weapon grip to vr_grips.txt" );
}

#endif // XASH_OPENXR
