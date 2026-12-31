// Shared SP/MP VR presentation. Quake 4 SDK EULA; see src/game/LICENSE.
#include "../idlib/precompiled.h"
#pragma hdrstop

#include "Game_local.h"
#include "Weapon.h"

/*
===============================================================================

	Loading the gun by hand: see VRReload.h.

	Joints are placed about the joint the gun itself hangs on, so they hold
	while the gun kicks or sways. A joint's place about another reads
	v * axis + origin, as everywhere in the engine.

===============================================================================
*/

// Where a stock animation shows something: its name and its frame, counted from 1.
struct vrReloadFrame_t {
	const char *	anim;
	int				frame;
};

// How one gun is loaded. Raven named the railgun's two sounds the other way round.
struct vrReloadSpec_t {
	const char *	weapon;				// its class
	int				mod;				// the weapon mod that gives it a magazine: 1 with it, 0 without, -1 either
	const char *	body;				// the joint the gun hangs on
	const char *	mags[ 3 ];
	const char *	action;				// the bolt, slide or pump
	bool			pump;
	bool			rack;
	vrReloadFrame_t	hold;				// a hand on the magazine, or a shell at the loading gate
	vrReloadFrame_t	open;				// the gun open for its magazine, when it has to
	vrReloadFrame_t	back;				// the action all the way back
	vrReloadFrame_t	grab;				// a hand on the action
	// for a gun whose animations show no hand there, the palm about the body:
	// under the drum, held in the right hand and in the left, and over the slide
	float			cup[ VR_NUM_HANDS ][ 3 ];
	float			over[ 3 ];
	const char *	soundOut;
	const char *	soundIn;			// a shell's too
	const char *	soundShut;			// the gun closing on its magazine
	const char *	soundBack;
	const char *	soundForward;
};

static const vrReloadSpec_t vrReloadSpecs[] = {
	{ "rvWeaponMachinegun", -1, "gun_jt", { "clip_jt" }, "racking_round_jt", false, true,
		{ "reload", 5 }, { NULL, 0 }, { "reload", 30 }, { "reload", 25 }, {}, {},
		"weapon_machinegun_clipout", "weapon_machinegun_clipin", NULL, "weapon_machinegun_bolt", NULL },
	{ "rvWeaponShotgun", 0, "body", {}, "pump", true, false,
		{ "reload_loop", 8 }, { NULL, 0 }, { "reload_end", 10 }, { "idle", 1 }, {}, {},
		NULL, "weapon_shotgun_shell", NULL, "weapon_shotgun_pump1", "weapon_shotgun_pump2" },
	{ "rvWeaponShotgun", 1, "body", { "clip" }, "pump", true, false,
		{ "reload_clip", 10 }, { NULL, 0 }, { "reload_end", 10 }, { "idle", 1 }, {}, {},
		"weapon_shotgun_clipout", "weapon_shotgun_clipin", NULL, "weapon_shotgun_pump1", "weapon_shotgun_pump2" },
	{ "rvWeaponHyperblaster", -1, "body", { "ammo_can" }, NULL, false, false,
		{ "reload", 24 }, { "reload", 24 }, { NULL, 0 }, { NULL, 0 }, {}, {},
		"weapon_hyperblaster_cell_out", "weapon_hyperblaster_cell_in", "weapon_hyperblaster_close", NULL, NULL },
	{ "rvWeaponGrenadeLauncher", -1, "body", { "ammo_can", "grenade_reloadable" }, "slide", false, true,
		{ NULL, 0 }, { NULL, 0 }, { "reload", 3 }, { NULL, 0 }, { { 3.0f, -1.5f, 2.8f }, { -1.2f, -1.5f, 2.8f } }, { 0.0f, 3.6f, 4.0f },
		"player_grenadelauncher_clipout", "player_grenadelauncher_clipin", NULL, "weapon_shotgun_pump1", "weapon_shotgun_pump2" },
	{ "rvWeaponNailgun", -1, "nailgun_body", { "nailgun_magazine", "nailgun_lft_magazine", "nailgun_rt_magazine" }, NULL, false, false,
		{ "reload", 14 }, { NULL, 0 }, { NULL, 0 }, { NULL, 0 }, {}, {},
		"weapon_nailgun_clipout", "weapon_nailgun_clipin", "weapon_nailgun_handle", NULL, NULL },
	{ "rvWeaponRailgun", -1, "srocket_body", { "srocket_ammo" }, NULL, false, false,
		{ "reload", 16 }, { "reload", 16 }, { NULL, 0 }, { NULL, 0 }, {}, {},
		"weapon_railgun_clipin", "weapon_railgun_clipout", "weapon_railgun_smallcharge", NULL, NULL },
	{ "WeaponNapalmGun", -1, "body", { "canister" }, NULL, false, false,
		{ "reload_empty", 24 }, { NULL, 0 }, { NULL, 0 }, { NULL, 0 }, {}, {},
		"weapon_shotgun_clipout", "weapon_shotgun_clipin", "weapon_napalmgun_reload", NULL, NULL },
	// The Awakening's goob gun is the napalm launcher on the same joints and frames
	{ "WeaponGoobGun", -1, "body", { "canister" }, NULL, false, false,
		{ "reload_empty", 24 }, { NULL, 0 }, { NULL, 0 }, { NULL, 0 }, {}, {},
		"weapon_shotgun_clipout", "weapon_shotgun_clipin", "weapon_goobgun_reload", NULL, NULL },
};

static const char * const VR_SHELL_MODEL = "models/weapons/shotgun/sshell_bigger.lwo";
static const float VR_SHELL_SCALE = 0.47f;			// to 7 cm at the drawn guns' size
static const int VR_SHELL_HANDFUL = 4;
static const int VR_RELOAD_UNSEEN_MSEC = 2000;		// after this long out of sight the gun reloads itself
static const int VR_GUIDE_ASKED_MSEC = 200;			// a dry trigger asks for the guide this long
static const int VR_GUIDE_STALE_MSEC = 250;			// a gun not drawn for this long has no guide
static const int VR_RELOAD_DROP_MSEC = 600;			// a dropped magazine is drawn this long
static const int VR_RELOAD_SHUT_MSEC = 220;			// from a magazine going in to the gun closing on it

static vrReloadPart_t VRReload_About( const idJointMat &joint, const idJointMat &about ) {
	vrReloadPart_t part;
	const idMat3 inverse = about.ToMat3().Transpose();
	part.origin = ( joint.ToVec3() - about.ToVec3() ) * inverse;
	part.axis = joint.ToMat3() * inverse;
	return part;
}

static vrReloadPart_t VRReload_Part( const idJointMat &joint ) {
	vrReloadPart_t part;
	part.origin = joint.ToVec3();
	part.axis = joint.ToMat3();
	return part;
}

static vrReloadPart_t VRReload_Place( const vrReloadPart_t &part, const vrReloadPart_t &about ) {
	vrReloadPart_t placed;
	placed.origin = about.origin + part.origin * about.axis;
	placed.axis = part.axis * about.axis;
	return placed;
}

static vrReloadPart_t VRReload_Between( const vrReloadPart_t &from, const vrReloadPart_t &to, float fraction ) {
	if ( fraction <= 0.0f ) {
		return from;
	}
	if ( fraction >= 1.0f ) {
		return to;
	}
	vrReloadPart_t part;
	part.origin = from.origin + ( to.origin - from.origin ) * fraction;
	idQuat turned;
	turned.Slerp( from.axis.ToQuat(), to.axis.ToQuat(), fraction );
	part.axis = turned.ToMat3();
	return part;
}

static void VRReload_SetJoint( idJointMat &joint, const vrReloadPart_t &part ) {
	joint.SetRotation( part.axis );
	joint.SetTranslation( part.origin );
}

static float VRReload_Ease( float fraction ) {
	return fraction * fraction * ( 3.0f - 2.0f * fraction );
}

static bool VRReload_ReadFrame( const idAnimator *animator, const vrReloadFrame_t &shown, idJointMat *joints ) {
	const int index = shown.anim != NULL ? animator->GetAnim( shown.anim ) : 0;
	const idAnim *anim = index != 0 ? animator->GetAnim( index ) : NULL;
	const idMD5Anim *md5 = anim != NULL ? anim->MD5Anim( 0 ) : NULL;
	const int time = idMath::Ftoi( idMath::Ceil( ( shown.frame - 1 ) * ( 1000.0f / 24.0f ) ) );
	if ( md5 == NULL || md5->NumJoints() != animator->NumJoints() || time > md5->Length() ) {
		return false;
	}
	gameEdit->ANIM_CreateAnimFrame( animator->ModelHandle(), md5, animator->NumJoints(), joints, time,
		animator->ModelDef()->GetVisualOffset(), animator->RemoveOrigin() );
	return true;
}

/*
================
idVRReload::idVRReload
================
*/
idVRReload::idVRReload( void ) {
	gunJoints = NULL;
	numGunJoints = 0;
	Clear();
}

/*
================
idVRReload::~idVRReload
================
*/
idVRReload::~idVRReload( void ) {
	if ( gunJoints != NULL ) {
		Mem_Free16( gunJoints );
	}
}

/*
================
idVRReload::Clear
================
*/
void idVRReload::Clear( void ) {
	measured = false;
	spec = NULL;
	active = false;
	memset( &gun, 0, sizeof( gun ) );
	VRReload_Reset( state, 0 );
	trigger = false;
	unseenTime = 0;
	drawTime = 0;
	attachHold = fingerHold = HOLD_MAG;
	attached = curled = opened = loose = 0.0f;
	wristDrawn = false;
	dropStarts = false;
	dropTime = 0;
	magDrawnKnown = false;
	shutTime = 0;
	askedTime = 0;
	guideTime = 0;
}

/*
================
idVRReload::Measure

Reads what this gun's animations show, once for its view model. False, and
the gun reloads as it always did, when the model lacks any of it, as a mod's
or an expansion's may.
================
*/
bool idVRReload::Measure( const rvWeapon &weapon ) {
	if ( measured ) {
		return spec != NULL;
	}
	measured = true;
	spec = NULL;
	const idAnimator *animator = weapon.viewAnimator;
	const vrReloadSpec_t *found = NULL;
	for ( int i = 0; i < static_cast<int>( sizeof( vrReloadSpecs ) / sizeof( vrReloadSpecs[ 0 ] ) ); i++ ) {
		if ( idStr::Cmp( weapon.GetClassname(), vrReloadSpecs[ i ].weapon ) == 0
				&& ( vrReloadSpecs[ i ].mod < 0 || vrReloadSpecs[ i ].mod == ( weapon.mods & 1 ) ) ) {
			found = &vrReloadSpecs[ i ];
			break;
		}
	}
	if ( found == NULL || animator == NULL || animator->ModelHandle() == NULL || animator->ModelDef() == NULL ) {
		return false;
	}
	const int numJoints = animator->NumJoints();
	const int *parents = animator->ModelDef()->JointParents();
	bodyJoint = animator->GetJointHandle( found->body );
	const jointHandle_t wristJoint = animator->GetJointHandle( "lft_wrst" );
	const jointHandle_t knuckle = animator->GetJointHandle( "lft_ndx_1" );
	if ( parents == NULL || numJoints != animator->ModelHandle()->NumJoints()
			|| bodyJoint == INVALID_JOINT || wristJoint == INVALID_JOINT || knuckle == INVALID_JOINT ) {
		return false;
	}
	idJointMat *idle = ( idJointMat * )_alloca16( numJoints * sizeof( idJointMat ) );
	idJointMat *shown = ( idJointMat * )_alloca16( numJoints * sizeof( idJointMat ) );
	const vrReloadFrame_t idleFrame = { "idle", 1 };
	if ( !VRReload_ReadFrame( animator, idleFrame, idle ) ) {
		return false;
	}
	bodyIdle = VRReload_Part( idle[ bodyJoint ] );
	const vrReloadPart_t idleWrist = VRReload_About( idle[ wristJoint ], idle[ bodyJoint ] );
	palmLocal = VRReload_About( idle[ knuckle ], idle[ wristJoint ] ).origin * 0.5f;
	foregripPalm = idleWrist.origin + palmLocal * idleWrist.axis;

	numMags = 0;
	for ( int i = 0; i < MAX_MAGS && found->mags[ i ] != NULL; i++ ) {
		mags[ numMags ] = animator->GetJointHandle( found->mags[ i ] );
		if ( mags[ numMags ] == INVALID_JOINT ) {
			return false;
		}
		magShut[ numMags ] = magOpen[ numMags ] = VRReload_About( idle[ mags[ numMags ] ], idle[ bodyJoint ] );
		numMags++;
	}
	numFingers = 0;
	for ( int i = 0; i < numJoints && numFingers < MAX_FINGERS; i++ ) {
		if ( VRBody_IsDescendant( parents, i, wristJoint ) ) {
			fingers[ numFingers++ ] = static_cast<jointHandle_t>( i );
		}
	}

	// the hand on the magazine, or bringing a shell to the gate
	const idJointMat *held = shown;
	if ( found->hold.anim != NULL ) {
		if ( !VRReload_ReadFrame( animator, found->hold, shown ) ) {
			return false;
		}
		holds[ HOLD_MAG ][ VR_HAND_LEFT ] = holds[ HOLD_MAG ][ VR_HAND_RIGHT ] = VRReload_About( shown[ wristJoint ], shown[ bodyJoint ] );
	} else {
		// none shown: the hand that supports the gun, moved under the drum
		held = idle;
		for ( int hand = 0; hand < VR_NUM_HANDS; hand++ ) {
			holds[ HOLD_MAG ][ hand ].axis = idleWrist.axis;
			holds[ HOLD_MAG ][ hand ].origin = idVec3( found->cup[ hand ][ 0 ], found->cup[ hand ][ 1 ], found->cup[ hand ][ 2 ] ) - palmLocal * idleWrist.axis;
		}
	}
	for ( int i = 0; i < numFingers; i++ ) {
		fingerHolds[ HOLD_MAG ][ i ] = VRReload_About( held[ fingers[ i ] ], held[ wristJoint ] );
		fingerHolds[ HOLD_ACTION ][ i ] = fingerHolds[ HOLD_MAG ][ i ];
	}
	shellModel = NULL;
	if ( numMags == 0 ) {
		// a shell between the thumb and the first finger, nose along the barrel
		const jointHandle_t thumbTip = animator->GetJointHandle( "lft_thmb_3" );
		const jointHandle_t fingerTip = animator->GetJointHandle( "lft_ndx_3" );
		shellModel = renderModelManager->FindModel( VR_SHELL_MODEL );
		if ( shellModel != NULL && ( shellModel->IsDefaultModel() || thumbTip == INVALID_JOINT || fingerTip == INVALID_JOINT ) ) {
			shellModel = NULL;
		}
		if ( shellModel != NULL ) {
			const idMat3 &body = shown[ bodyJoint ].ToMat3();
			vrReloadPart_t shell;
			shell.origin = ( shown[ thumbTip ].ToVec3() + shown[ fingerTip ].ToVec3() ) * 0.5f;
			shell.axis[ 0 ] = body[ 2 ];
			shell.axis[ 1 ] = body[ 0 ];
			shell.axis[ 2 ] = body[ 1 ];
			idJointMat joint;
			VRReload_SetJoint( joint, shell );
			shellHeld = VRReload_About( joint, shown[ wristJoint ] );
		}
	}

	// how the gun opens
	openJoints.Clear();
	openParts.Clear();
	if ( found->open.anim != NULL ) {
		if ( !VRReload_ReadFrame( animator, found->open, shown ) ) {
			return false;
		}
		for ( int i = 0; i < numMags; i++ ) {
			magOpen[ i ] = VRReload_About( shown[ mags[ i ] ], shown[ bodyJoint ] );
		}
		for ( int i = 1; i < numJoints; i++ ) {
			const char *name = animator->GetJointName( static_cast<jointHandle_t>( i ) );
			bool skip = i == bodyJoint || idStr::Cmpn( name, "lft_", 4 ) == 0 || idStr::Cmpn( name, "rt_", 3 ) == 0;
			for ( int mag = 0; mag < numMags; mag++ ) {
				skip |= i == mags[ mag ];
			}
			const vrReloadPart_t shut = VRReload_About( idle[ i ], idle[ bodyJoint ] );
			const vrReloadPart_t open = VRReload_About( shown[ i ], shown[ bodyJoint ] );
			if ( !skip && ( !shut.origin.Compare( open.origin, 0.05f ) || !shut.axis.Compare( open.axis, 0.02f ) ) ) {
				openJoints.Append( static_cast<jointHandle_t>( i ) );
				openParts.Append( open );
			}
		}
	}

	// the bolt, slide or pump
	actionJoint = INVALID_JOINT;
	actionTravel.Zero();
	actionLock = 0.0f;
	actionHeld = false;
	if ( found->action != NULL ) {
		actionJoint = animator->GetJointHandle( found->action );
		if ( actionJoint == INVALID_JOINT || !VRReload_ReadFrame( animator, found->back, shown ) ) {
			return false;
		}
		actionShut = VRReload_About( idle[ actionJoint ], idle[ bodyJoint ] );
		actionTravel = VRReload_About( shown[ actionJoint ], shown[ bodyJoint ] ).origin - actionShut.origin;
		if ( actionTravel.LengthSqr() < 0.25f ) {
			return false;
		}
		const vrReloadFrame_t emptyFrame = { "idle_empty", 1 };
		if ( found->rack && VRReload_ReadFrame( animator, emptyFrame, shown ) ) {
			const idVec3 back = VRReload_About( shown[ actionJoint ], shown[ bodyJoint ] ).origin - actionShut.origin;
			actionLock = idMath::ClampFloat( 0.0f, 1.0f, ( back * actionTravel ) / actionTravel.LengthSqr() );
		}
		vrReloadPart_t &grab = holds[ HOLD_ACTION ][ VR_HAND_RIGHT ];
		if ( found->grab.anim != NULL ) {
			if ( !VRReload_ReadFrame( animator, found->grab, shown ) ) {
				return false;
			}
			actionHeld = true;
			grab = VRReload_About( shown[ wristJoint ], shown[ bodyJoint ] );
			grab.origin -= VRReload_About( shown[ actionJoint ], shown[ bodyJoint ] ).origin - actionShut.origin;
			for ( int i = 0; i < numFingers; i++ ) {
				fingerHolds[ HOLD_ACTION ][ i ] = VRReload_About( shown[ fingers[ i ] ], shown[ wristJoint ] );
			}
		} else {
			grab.axis = mat3_identity;
			grab.origin = idVec3( found->over[ 0 ], found->over[ 1 ], found->over[ 2 ] ) - palmLocal;
		}
		holds[ HOLD_ACTION ][ VR_HAND_LEFT ] = grab;
	}

	const char * const sounds[] = { found->soundOut, found->soundIn, found->soundShut, found->soundBack, found->soundForward };
	for ( int i = 0; i < static_cast<int>( sizeof( sounds ) / sizeof( sounds[ 0 ] ) ); i++ ) {
		if ( sounds[ i ] != NULL ) {
			declManager->FindSound( sounds[ i ] );
		}
	}
	spec = found;
	return true;
}

/*
================
idVRReload::Applies
================
*/
bool idVRReload::Applies( const rvWeapon &weapon, vrFrameState_t &frame ) const {
	const idPlayer *player = weapon.owner;
	float trackingYaw;
	if ( gameLocal.isMultiplayer || player == NULL || weapon.viewModel == NULL || !cvarSystem->GetCVarBool( "vr_manualReload" )
			|| weapon.ClipSize() <= 0 || !player->IsVRHandAiming() || player->IsInVehicle() || !player->GetVRView( frame, trackingYaw ) ) {
		return false;
	}
	const bool leftHanded = frame.weaponHand == VR_HAND_LEFT;
	return frame.gripBound[ leftHanded ? VR_HAND_RIGHT : VR_HAND_LEFT ] && frame.unitsPerMetre > 0.0f;
}

/*
================
idVRReload::PutAway

The gun goes away or the hand is needed elsewhere: a magazine it had just
pulled goes back in, and a fresh one or its shells go back to the belt.
================
*/
void idVRReload::PutAway( rvWeapon &weapon ) {
	if ( state.mag == VR_MAG_OLD ) {
		const int total = weapon.AmmoAvailable();
		state.clip = total >= 0 && total < state.oldClip ? total : state.oldClip;
		state.mag = VR_MAG_SEATED;
		weapon.SetClip( state.clip );
	}
	VRReload_Release( state );
	loose = 0.0f;
	dropStarts = false;
}

/*
================
idVRReload::StandDown
================
*/
void idVRReload::StandDown( rvWeapon &weapon ) {
	if ( !active ) {
		return;
	}
	PutAway( weapon );
	active = false;
	attached = curled = opened = 0.0f;
	dropTime = 0;
	wristDrawn = false;
	shutTime = 0;
	if ( cvarSystem->GetCVarInteger( "vr_debug" ) > 0 ) {
		gameLocal.Printf( "VR reload: %s reloads itself\n", weapon.GetClassname() );
	}
}

/*
================
idVRReload::ReadHand

Where the off hand is about the gun this tic, as the tic places both: in the
space the arms are drawn in, which for a left-handed hold is the gun's mirror
image, so that one set of places serves either hand.
================
*/
void idVRReload::ReadHand( const rvWeapon &weapon, const vrFrameState_t &frame, bool busy, vrReloadInput_t &in ) {
	const int weaponHand = frame.weaponHand == VR_HAND_LEFT ? VR_HAND_LEFT : VR_HAND_RIGHT;
	const int offHand = weaponHand == VR_HAND_LEFT ? VR_HAND_RIGHT : VR_HAND_LEFT;
	const bool leftHanded = weaponHand == VR_HAND_LEFT;
	in.magDistance = in.wellDistance = in.actionDistance = in.foregripDistance = VR_RELOAD_FAR_METRES;
	in.grip = frame.gripHeld[ offHand ];
	in.foregrip = frame.twoHanded;
	idVec3 palm;
	idMat3 aimAxis;
	in.tracked = !busy && weapon.owner->GetVRHandPose( offHand, palm, aimAxis, false );
	idVec3 origin = weapon.viewModelOrigin;
	idMat3 axis = weapon.ForeshortenAxis( weapon.viewModelAxis );
	const float scale = Max( axis[ 0 ].Length(), 1e-3f );
	const float metres = scale / frame.unitsPerMetre;
	gun.travel = actionTravel.Length() * metres;
	if ( !in.tracked ) {
		return;
	}
	if ( leftHanded ) {
		VRBody_MirrorPlacement( origin, axis, barrelPoint, barrelNormal, origin, axis );
		aimAxis[ 1 ] = -aimAxis[ 1 ];
	}
	const idVec3 hand = ( palm - origin ) * axis.Transpose() * ( 1.0f / ( scale * scale ) );
	const auto palmOf = [ this ]( const vrReloadPart_t &wristPart ) {
		const vrReloadPart_t placed = VRReload_Place( wristPart, bodyIdle );
		return placed.origin + palmLocal * placed.axis;
	};
	for ( int i = 0; i < 3; i++ ) {
		in.palm[ i ] = hand[ i ] * metres;
	}
	const vrReloadPart_t &hold = holds[ HOLD_MAG ][ weaponHand ];
	in.wellDistance = ( hand - palmOf( hold ) ).Length() * metres;
	if ( numMags > 0 ) {
		in.magDistance = in.wellDistance;
		if ( state.mag != VR_MAG_SEATED ) {
			// or the magazine itself gets there first, however the hand turned it
			idVec3 seat = VRReload_Place( magOpen[ 0 ], bodyIdle ).origin;
			if ( leftHanded ) {
				seat = VRBody_MirrorPoint( seat, barrelPoint, barrelNormal );
			}
			const vrReloadPart_t held = VRReload_Place( hold, bodyIdle );
			vrReloadPart_t free;
			weapon.GetVRFreeWrist( palm, aimAxis, origin, axis, free.origin, free.axis );
			const idVec3 carried = free.origin + ( seat - held.origin ) * held.axis.Transpose() * free.axis;
			in.wellDistance = Min( in.wellDistance, ( carried - seat ).Length() * metres );
		}
	}
	const idVec3 foregrip = bodyIdle.origin + foregripPalm * bodyIdle.axis;
	const float foregripDistance = ( hand - foregrip ).Length() * metres;
	if ( cvarSystem->GetCVarBool( "vr_twoHanded" ) ) {
		in.foregripDistance = foregripDistance;
	}
	if ( actionJoint != INVALID_JOINT ) {
		const idVec3 travel = actionTravel * bodyIdle.axis;
		const idVec3 action = palmOf( holds[ HOLD_ACTION ][ weaponHand ] );
		in.actionDistance = ( hand - action - travel * state.stroke ).Length() * metres;
		idVec3 back = travel;
		back.Normalize();
		in.along = ( ( hand - action ) * back ) * metres;
	}

	// the pouches hang on the body, which the head carries
	if ( frame.head.valid && foregripDistance > 0.15f ) {
		const idVec3 &head = frame.head.origin;
		const vrVec3_t neck = VR_NeckFromHead( VR_Vec3( head.x, head.y, head.z ),
			VR_Vec3( frame.head.axis[ 0 ].x, frame.head.axis[ 0 ].y, frame.head.axis[ 0 ].z ),
			VR_Vec3( frame.head.axis[ 2 ].x, frame.head.axis[ 2 ].y, frame.head.axis[ 2 ].z ), frame.unitsPerMetre );
		const idMat3 heading = VR_TrackingAxis( VR_PoseHeading( frame.head ) );
		const idVec3 &tracked = frame.grip[ offHand ].valid ? frame.grip[ offHand ].origin : frame.aim[ offHand ].origin;
		const idVec3 about = ( tracked - idVec3( neck.x, neck.y, neck.z ) ) * ( 1.0f / frame.unitsPerMetre );
		in.pouch = VRReload_AtPouch( about * heading[ 0 ], about * heading[ 1 ], about * heading[ 2 ] );
	}
}

/*
================
idVRReload::ReportPlaces

Developer aid (vr_debug 1): where the off hand's palm goes for each part of
the gun and which way its controller aims there, about the weapon hand's
controller: metres ahead, left and up, then the directions ahead and up.
================
*/
void idVRReload::ReportPlaces( const rvWeapon &weapon, const vrFrameState_t &frame ) const {
	const int weaponHand = frame.weaponHand == VR_HAND_LEFT ? VR_HAND_LEFT : VR_HAND_RIGHT;
	idVec3 weaponPalm;
	idMat3 weaponAim;
	if ( !weapon.owner->GetVRHandPose( weaponHand, weaponPalm, weaponAim, false ) ) {
		return;
	}
	idVec3 origin = weapon.viewModelOrigin;
	idMat3 axis = weapon.ForeshortenAxis( weapon.viewModelAxis );
	const float scale = Max( axis[ 0 ].Length(), 1e-3f );
	if ( weaponHand == VR_HAND_LEFT ) {
		VRBody_MirrorPlacement( origin, axis, barrelPoint, barrelNormal, origin, axis );
	}
	// the wrist of a controller at the origin that aims along the axes
	vrReloadPart_t free;
	weapon.GetVRFreeWrist( vec3_origin, mat3_identity, vec3_origin, mat3_identity, free.origin, free.axis );
	const auto report = [ & ]( const char *name, const vrReloadPart_t &part, const idVec3 &moved ) {
		const vrReloadPart_t placed = VRReload_Place( part, bodyIdle );
		const idVec3 palm = placed.origin + palmLocal * placed.axis + moved * bodyIdle.axis;
		const idVec3 about = ( origin + palm * axis - weaponPalm ) * weaponAim.Transpose() * ( 1.0f / frame.unitsPerMetre );
		idMat3 aimed = free.axis.Transpose() * placed.axis * axis * ( 1.0f / scale ) * weaponAim.Transpose();
		if ( weaponHand == VR_HAND_LEFT ) {
			aimed[ 1 ] = -aimed[ 1 ];
		}
		gameLocal.Printf( "VR reload place %s: %s, ahead %s, up %s\n", name, about.ToString( 4 ), aimed[ 0 ].ToString( 4 ), aimed[ 2 ].ToString( 4 ) );
	};
	report( numMags > 0 ? "magazine" : "gate", holds[ HOLD_MAG ][ weaponHand ], vec3_origin );
	if ( actionJoint != INVALID_JOINT ) {
		report( "action", holds[ HOLD_ACTION ][ weaponHand ], vec3_origin );
		report( "action back", holds[ HOLD_ACTION ][ weaponHand ], actionTravel );
	}
}

/*
================
idVRReload::Step
================
*/
bool idVRReload::Step( rvWeapon &weapon ) {
	vrFrameState_t frame;
	const bool pressed = weapon.wsfl.reload;
	if ( !Applies( weapon, frame ) || !Measure( weapon ) ) {
		StandDown( weapon );
		return false;
	}
	const bool leftHanded = frame.weaponHand == VR_HAND_LEFT;
	const int offHand = leftHanded ? VR_HAND_RIGHT : VR_HAND_LEFT;
	idVec3 grip;
	weapon.GetVRHold( barrelNormal, grip );
	barrelNormal = VRBody_BarrelNormal( weapon.vrHoldBarrel );
	barrelPoint = weapon.vrHoldMuzzle;
	if ( frame.aim[ offHand ].valid ) {
		unseenTime = 0;
	} else if ( unseenTime == 0 ) {
		unseenTime = gameLocal.time;
	}
	if ( ( leftHanded && !weapon.vrArmsMirrorable ) || ( unseenTime != 0 && gameLocal.time - unseenTime > VR_RELOAD_UNSEEN_MSEC ) ) {
		StandDown( weapon );
		return false;
	}
	const bool busy = weapon.VROffHandBusy();
	if ( !active ) {
		// a reload under way finishes first
		if ( weapon.IsReloading() || weapon.stateThread.CurrentStateIs( "Reload" ) || weapon.stateThread.CurrentStateIs( "EmptyReload" ) ) {
			return false;
		}
		active = true;
		VRReload_Reset( state, weapon.ammoClip );
		state.grip = frame.gripHeld[ offHand ];
		trigger = weapon.wsfl.attack;
		gun.shells = numMags == 0;
		gun.pump = spec->pump;
		gun.rack = spec->rack;
		gun.handful = VR_SHELL_HANDFUL;
		gun.lock = actionLock;
		if ( cvarSystem->GetCVarInteger( "vr_debug" ) > 0 ) {
			gameLocal.Printf( "VR reload: %s is loaded by hand, %d in it\n", weapon.GetClassname(), state.clip );
			ReportPlaces( weapon, frame );
		}
	}
	if ( busy ) {
		PutAway( weapon );
	}

	vrReloadInput_t in;
	memset( &in, 0, sizeof( in ) );
	in.time = gameLocal.time;
	in.eject = pressed && !busy;
	in.clip = weapon.ammoClip;
	in.clipSize = weapon.clipSize;
	in.total = weapon.AmmoAvailable();
	if ( in.total < 0 ) {
		in.total = idMath::INT_MAX;		// it never runs out
	}
	ReadHand( weapon, frame, busy, in );
	const int events = VRReload_Step( gun, in, state );
	if ( state.clip != in.clip ) {
		weapon.SetClip( state.clip );
		if ( ( state.clip == 0 ) != ( in.clip == 0 ) && weapon.stateThread.CurrentStateIs( "Idle" ) ) {
			// it stands otherwise empty
			weapon.SetState( "Idle", 4 );
		}
	}
	Announce( weapon, events );

	// a trigger pulled on a gun that is not ready clicks
	const bool pulled = weapon.wsfl.attack && !trigger;
	trigger = weapon.wsfl.attack;
	if ( pulled && !busy && !VRReload_CanFire( state ) ) {
		askedTime = gameLocal.time;
		weapon.viewModel->StartSound( "snd_noAmmo", SND_CHANNEL_ANY, 0, false, NULL );
		weapon.owner->VREventPulse( true, false, 0.3f, 15, "reload dry fire" );
	}
	return true;
}

/*
================
idVRReload::Need
================
*/
int idVRReload::Need( const rvWeapon &weapon ) const {
	if ( !active ) {
		return VR_NEED_NONE;
	}
	const int total = weapon.AmmoAvailable();
	return VRReload_Need( state, total < 0 ? idMath::INT_MAX : total );
}

/*
================
idVRReload::PlaceGuide

Where a hand goes on the gun as it is drawn now, for the guide. The hand's own
space may be the gun's mirror image.
================
*/
void idVRReload::PlaceGuide( const rvWeapon &weapon, const vrReloadPart_t &body, bool leftHanded, const idVec3 &origin, const idMat3 &axis ) {
	const auto direction = [ this, leftHanded, &axis ]( const idVec3 &about ) {
		idVec3 way = ( leftHanded ? VRBody_MirrorPoint( about, vec3_origin, barrelNormal ) : about ) * axis;
		way.Normalize();
		return way;
	};
	const auto place = [ this, leftHanded, &origin, &axis ]( const idVec3 &point ) {
		return origin + ( leftHanded ? VRBody_MirrorPoint( point, barrelPoint, barrelNormal ) : point ) * axis;
	};
	// what the fingers close on
	const int weaponHand = leftHanded ? VR_HAND_LEFT : VR_HAND_RIGHT;
	const auto graspOf = [ this, &body, weaponHand ]( hold_t hold ) {
		const vrReloadPart_t held = VRReload_Place( holds[ hold ][ weaponHand ], body );
		if ( hold == HOLD_ACTION && !actionHeld ) {
			return held.origin + palmLocal * held.axis;		// only a place is known, no pose
		}
		idVec3 grasp = palmLocal;
		for ( int i = 0; i < numFingers; i++ ) {
			grasp += fingerHolds[ hold ][ i ].origin;
		}
		return held.origin + ( grasp * ( 1.0f / ( numFingers + 1 ) ) ) * held.axis;
	};
	const idVec3 mag = graspOf( HOLD_MAG );
	guideMag = place( mag );
	// it comes out away from the barrel
	idVec3 out = mag - barrelPoint;
	out -= weapon.vrHoldBarrel * ( out * weapon.vrHoldBarrel );
	guideOut = direction( out );
	guideAction = guideMag;
	guideBack.Zero();
	if ( actionJoint != INVALID_JOINT ) {
		const idVec3 travel = actionTravel * body.axis;
		guideAction = place( graspOf( HOLD_ACTION ) + travel * state.stroke );
		guideBack = direction( travel );
	}
	guideGun = place( body.origin + foregripPalm * body.axis );
	if ( wristDrawn ) {
		guideHand = place( wrist.origin + palmLocal * wrist.axis );
	}
	guideTime = Sys_Milliseconds();
}

/*
================
idVRReload::GetGuide
================
*/
bool idVRReload::GetGuide( const rvWeapon &weapon, vrReloadGuide_t &guide ) const {
	guide.valid = false;
	if ( !active || guideTime == 0 || Sys_Milliseconds() - guideTime > VR_GUIDE_STALE_MSEC
			|| cvarSystem->GetCVarInteger( "vr_manualReload" ) != 1 ) {
		return false;
	}
	const int total = weapon.AmmoAvailable();
	guide.valid = true;
	guide.step = VRReload_NextStep( gun, state, total < 0 ? idMath::INT_MAX : total );
	guide.left = VRReload_StepsLeft( gun, state );
	guide.asked = askedTime != 0 && gameLocal.time - askedTime < VR_GUIDE_ASKED_MSEC;
	guide.shells = gun.shells;
	guide.pump = gun.pump;
	guide.action = guide.step == VR_STEP_BACK || guide.step == VR_STEP_FORWARD;
	guide.atHand = guide.step == VR_STEP_OPEN;
	guide.handKnown = wristDrawn;
	guide.hand = guideHand;
	guide.gun = guideGun;
	guide.there = guide.atHand;
	guide.target = guideMag;
	guide.direction.Zero();
	switch ( guide.step ) {
		case VR_STEP_OPEN:
			guide.target = guideHand;
			if ( state.mag == VR_MAG_OLD ) {
				guide.direction.Set( 0.0f, 0.0f, -1.0f );
			}
			break;
		case VR_STEP_PULL:
			guide.direction = guideOut;
			guide.there = state.grab == VR_GRAB_MAG || state.offer == VR_GRAB_MAG;
			break;
		case VR_STEP_POUCH:
			guide.there = state.offer == VR_GRAB_AMMO;
			break;
		case VR_STEP_BACK:
		case VR_STEP_FORWARD:
			guide.target = guideAction;
			guide.direction = guide.step == VR_STEP_BACK ? guideBack : -guideBack;
			guide.there = state.working || state.offer == VR_GRAB_ACTION;
			break;
		default:
			break;
	}
	return true;
}

/*
================
idVRReload::Announce

The stock sounds, played as the hand does what the animation used to, each
with a pulse in the hands that did it.
================
*/
void idVRReload::Announce( rvWeapon &weapon, int events ) {
	const bool magazine = numMags > 0;
	const struct step_t {
		int				event;
		const char *	name;
		const char *	sound;
		float			amplitude;		// 0 for none
		int				msec;
		bool			weaponHand;
		bool			offHand;
	} steps[] = {
		{ VR_RELOAD_POUCH,		"reload pouch",		NULL,					0.25f,	20,	false,	true },
		{ VR_RELOAD_GRABBED,	"reload grab",		NULL,					0.4f,	20,	false,	true },
		{ VR_RELOAD_TAKEN,		"reload take",		NULL,					0.5f,	30,	false,	true },
		{ VR_RELOAD_EJECTED,	"reload eject",		spec->soundOut,			0.4f,	30,	true,	false },
		{ VR_RELOAD_PULLED,		"reload pull",		spec->soundOut,			0.5f,	30,	true,	true },
		{ VR_RELOAD_DROPPED,	"reload drop",		NULL,					0.0f,	0,	false,	true },
		{ VR_RELOAD_SEATED,		"reload seat",		spec->soundIn,			0.7f,	45,	true,	true },
		{ VR_RELOAD_SHELL,		"reload shell",		spec->soundIn,			0.5f,	30,	true,	true },
		{ VR_RELOAD_BACK,		"reload action back",	spec->soundBack,	0.5f,	30,	true,	true },
		{ VR_RELOAD_CASE,		"reload case out",	NULL,					0.0f,	0,	false,	false },
		{ VR_RELOAD_SHUT,		"reload action shut",	spec->soundForward,	0.7f,	40,	true,	true },
	};
	for ( int i = 0; i < static_cast<int>( sizeof( steps ) / sizeof( steps[ 0 ] ) ); i++ ) {
		const step_t &step = steps[ i ];
		if ( !( events & step.event ) ) {
			continue;
		}
		if ( cvarSystem->GetCVarInteger( "vr_debug" ) > 0 ) {
			gameLocal.Printf( "VR %s: %d in the gun, %d carried%s\n", step.name, state.clip, weapon.AmmoAvailable(),
				VRReload_CanFire( state ) ? ", ready" : "" );
		}
		if ( step.sound != NULL ) {
			weapon.viewModel->StartSoundShader( declManager->FindSound( step.sound ), SND_CHANNEL_ANY, 0, false, NULL );
		}
		if ( step.amplitude > 0.0f ) {
			weapon.owner->VREventPulse( step.weaponHand, step.offHand, step.amplitude, step.msec, step.name );
		}
	}
	if ( events & VR_RELOAD_CASE ) {
		weapon.EjectBrass();
	}

	// what the next draw starts from
	if ( ( events & VR_RELOAD_TAKEN ) && magazine ) {
		loose = 1.0f;
		dropStarts = false;
		dropTime = 0;
	}
	if ( magazine && ( ( events & VR_RELOAD_EJECTED ) || ( ( events & VR_RELOAD_DROPPED ) && state.mag == VR_MAG_OUT ) ) ) {
		dropStarts = magDrawnKnown;
		dropVelocity = weapon.owner->GetPhysics()->GetLinearVelocity();
		if ( events & VR_RELOAD_EJECTED ) {
			dropVelocity -= weapon.viewModelAxis[ 2 ] * 40.0f;
		}
	}
	if ( ( events & VR_RELOAD_SEATED ) && spec->soundShut != NULL ) {
		shutTime = gameLocal.time + VR_RELOAD_SHUT_MSEC;
	}
	if ( shutTime != 0 && gameLocal.time >= shutTime ) {
		shutTime = 0;
		if ( state.mag == VR_MAG_SEATED ) {
			weapon.viewModel->StartSoundShader( declManager->FindSound( spec->soundShut ), SND_CHANNEL_ANY, 0, false, NULL );
		}
	}
}

/*
================
idVRReload::Advance

The picture catches up with the hand's work: quick blends between the
controller and the gun's own places, so nothing jumps.
================
*/
void idVRReload::Advance( void ) {
	const int now = Sys_Milliseconds();
	const float seconds = drawTime != 0 ? idMath::ClampFloat( 0.0f, 0.1f, ( now - drawTime ) * 0.001f ) : 0.0f;
	drawTime = now;
	const auto approach = [ seconds ]( float &value, bool up, float perSecond ) {
		value = idMath::ClampFloat( 0.0f, 1.0f, value + ( up ? seconds : -seconds ) * perSecond );
	};
	const bool onMagazine = state.grab == VR_GRAB_MAG && state.mag == VR_MAG_SEATED;
	const bool onAction = state.grab == VR_GRAB_ACTION;
	const bool carrying = state.mag == VR_MAG_OLD || state.mag == VR_MAG_FRESH;
	if ( onMagazine || onAction ) {
		attachHold = fingerHold = onAction ? HOLD_ACTION : HOLD_MAG;
	} else if ( carrying || state.shells > 0 ) {
		fingerHold = HOLD_MAG;
	}
	approach( attached, onMagazine || onAction, 10.0f );
	approach( curled, onMagazine || onAction || carrying || state.shells > 0, 8.0f );
	approach( loose, carrying, 10.0f );
	approach( opened, state.mag != VR_MAG_SEATED || onMagazine || loose > 0.3f, 7.0f );
}

/*
================
idVRReload::PlaceWrist
================
*/
void idVRReload::PlaceWrist( const idJointMat *joints, bool leftHanded, idVec3 &wristOrigin, idMat3 &wristAxis ) {
	Advance();
	if ( attached <= 0.0f ) {
		return;
	}
	const vrReloadPart_t body = VRReload_Part( joints[ bodyJoint ] );
	vrReloadPart_t free;
	free.origin = wristOrigin;
	free.axis = wristAxis;
	vrReloadPart_t held = VRReload_Place( holds[ attachHold ][ leftHanded ? VR_HAND_LEFT : VR_HAND_RIGHT ], body );
	if ( attachHold == HOLD_ACTION ) {
		if ( !actionHeld ) {
			// no pose to take: the hand keeps its own turn over the slide
			held.origin += palmLocal * held.axis - palmLocal * free.axis;
			held.axis = free.axis;
		}
		held.origin += ( actionTravel * state.stroke ) * body.axis;
	}
	const vrReloadPart_t placed = VRReload_Between( free, held, VRReload_Ease( attached ) );
	wristOrigin = placed.origin;
	wristAxis = placed.axis;
}

/*
================
idVRReload::PoseHand

arm are the joints that move with the hand: its wrist first, then the ones
of the forearm. free says how far the hand has left the gun as animated.
================
*/
void idVRReload::PoseHand( idJointMat *joints, int numJoints, const int *parents, const int *arm, int numArm, float free ) {
	if ( gun.pump && state.stroke > 0.0f && free < 1.0f ) {
		// the hand that steadies a pump gun holds its pump
		const idVec3 moved = ( actionTravel * ( state.stroke * ( 1.0f - free ) ) ) * joints[ bodyJoint ].ToMat3();
		for ( int i = 0; i < numJoints; i++ ) {
			bool moves = VRBody_IsDescendant( parents, i, arm[ 0 ] );
			for ( int j = 0; j < numArm; j++ ) {
				moves |= i == arm[ j ];
			}
			if ( moves ) {
				joints[ i ].SetTranslation( joints[ i ].ToVec3() + moved );
			}
		}
	}
	wrist = VRReload_Part( joints[ arm[ 0 ] ] );
	wristDrawn = true;
	const float hold = VRReload_Ease( curled ) * free;
	if ( hold > 0.0f ) {
		for ( int i = 0; i < numFingers; i++ ) {
			const vrReloadPart_t finger = VRReload_Between( VRReload_About( joints[ fingers[ i ] ], joints[ arm[ 0 ] ] ), fingerHolds[ fingerHold ][ i ], hold );
			VRReload_SetJoint( joints[ fingers[ i ] ], VRReload_Place( finger, wrist ) );
		}
	}
}

/*
================
idVRReload::PoseGun
================
*/
const idJointMat *idVRReload::PoseGun( const rvWeapon &weapon, const idJointMat *joints, int numJoints, const int *parents, bool leftHanded,
		const idVec3 &origin, const idMat3 &axis ) {
	if ( !active || joints == NULL || parents == NULL || numJoints != weapon.viewAnimator->NumJoints() ) {
		return joints;
	}
	if ( gunJoints == NULL || numGunJoints != numJoints ) {
		if ( gunJoints != NULL ) {
			Mem_Free16( gunJoints );
		}
		gunJoints = ( idJointMat * )Mem_Alloc16( numJoints * sizeof( gunJoints[ 0 ] ), MA_ANIM );
		numGunJoints = numJoints;
	}
	memcpy( gunJoints, joints, numJoints * sizeof( gunJoints[ 0 ] ) );
	const vrReloadPart_t body = VRReload_Part( joints[ bodyJoint ] );
	PlaceGuide( weapon, body, leftHanded, origin, axis );
	const auto moveJoint = [ this, numJoints, parents ]( jointHandle_t joint, const vrReloadPart_t &part ) {
		const vrReloadPart_t before = VRReload_Part( gunJoints[ joint ] );
		const idMat3 turn = before.axis.Transpose() * part.axis;
		for ( int i = joint + 1; i < numJoints; i++ ) {
			if ( VRBody_IsDescendant( parents, i, joint ) ) {
				const idJointMat child = gunJoints[ i ];
				VRBody_Carry( gunJoints[ i ], child, turn, before.origin, part.origin );
			}
		}
		VRReload_SetJoint( gunJoints[ joint ], part );
	};

	const float open = VRReload_Ease( opened );
	if ( open > 0.0f ) {
		for ( int i = 0; i < openJoints.Num(); i++ ) {
			const vrReloadPart_t part = VRReload_Between( VRReload_About( joints[ openJoints[ i ] ], joints[ bodyJoint ] ), openParts[ i ], open );
			VRReload_SetJoint( gunJoints[ openJoints[ i ] ], VRReload_Place( part, body ) );
		}
	}

	if ( actionJoint != INVALID_JOINT && ( gun.pump || state.stroke > 0.0f || state.chamber != VR_CHAMBER_LOADED ) ) {
		vrReloadPart_t part = actionShut;
		part.origin += actionTravel * state.stroke;
		moveJoint( actionJoint, VRReload_Place( part, body ) );
	}

	if ( numMags == 0 ) {
		return gunJoints;
	}
	const float scale = Max( axis[ 0 ].Length(), 1e-3f );
	vrReloadPart_t seat[ MAX_MAGS ];
	vrReloadPart_t placed[ MAX_MAGS ];
	for ( int i = 0; i < numMags; i++ ) {
		seat[ i ] = VRReload_Place( VRReload_Between( magShut[ i ], magOpen[ i ], open ), body );
		placed[ i ] = seat[ i ];
	}
	bool drawn = true;
	const bool falls = dropStarts || dropTime != 0;
	if ( falls && state.mag == VR_MAG_OUT ) {
		const int now = Sys_Milliseconds();
		if ( dropStarts ) {
			dropStarts = false;
			dropTime = now;
			dropped = magDrawn;
		}
		const float seconds = ( now - dropTime ) * 0.001f;
		vrReloadPart_t fallen;
		fallen.origin = dropped.origin + dropVelocity * seconds + gameLocal.GetGravity() * ( 0.5f * seconds * seconds );
		fallen.axis = dropped.axis * VRBody_AxisRoll( weapon.viewModelAxis[ 1 ], seconds * 5.0f );
		drawn = now - dropTime < VR_RELOAD_DROP_MSEC && fallen.origin.z > weapon.owner->GetPhysics()->GetOrigin().z;
		// from the world into the gun it is still drawn with
		vrReloadPart_t mag;
		mag.origin = ( fallen.origin - origin ) * axis.Transpose() * ( 1.0f / ( scale * scale ) );
		mag.axis = fallen.axis * axis.Transpose() * ( 1.0f / scale );
		for ( int i = numMags - 1; i >= 0; i-- ) {
			idJointMat about, joint;
			VRReload_SetJoint( about, seat[ 0 ] );
			VRReload_SetJoint( joint, seat[ i ] );
			placed[ i ] = VRReload_Place( VRReload_About( joint, about ), mag );
		}
	} else if ( state.mag == VR_MAG_OUT ) {
		drawn = false;
	} else if ( loose > 0.0f ) {
		dropTime = 0;
		// It goes wherever the hand has gone from holding it in the gun. The
		// hand's space may be the gun's mirror image, and so its motion.
		drawn = wristDrawn;
		const vrReloadPart_t held = VRReload_Place( holds[ HOLD_MAG ][ leftHanded ? VR_HAND_LEFT : VR_HAND_RIGHT ], body );
		const idMat3 turn = held.axis.Transpose() * wrist.axis;
		const float along = VRReload_Ease( loose );
		for ( int i = 0; i < numMags; i++ ) {
			vrReloadPart_t mag = VRReload_Place( magOpen[ i ], body );
			if ( leftHanded ) {
				mag.origin = VRBody_MirrorPoint( mag.origin, barrelPoint, barrelNormal );
				for ( int j = 0; j < 3; j++ ) {
					mag.axis[ j ] = VRBody_MirrorPoint( mag.axis[ j ], vec3_origin, barrelNormal );
				}
			}
			mag.origin = wrist.origin + ( mag.origin - held.origin ) * turn;
			mag.axis = mag.axis * turn;
			if ( leftHanded ) {
				mag.origin = VRBody_MirrorPoint( mag.origin, barrelPoint, barrelNormal );
				for ( int j = 0; j < 3; j++ ) {
					mag.axis[ j ] = VRBody_MirrorPoint( mag.axis[ j ], vec3_origin, barrelNormal );
				}
			}
			placed[ i ] = VRReload_Between( seat[ i ], mag, along );
		}
	} else {
		dropTime = 0;
	}
	for ( int i = 0; i < numMags; i++ ) {
		if ( !drawn ) {
			VRBody_Fold( gunJoints[ mags[ i ] ], seat[ i ].origin );
		} else if ( falls || loose > 0.0f || open > 0.0f ) {
			moveJoint( mags[ i ], placed[ i ] );
		}
	}
	if ( drawn && !falls ) {
		magDrawnKnown = true;
		magDrawn.origin = origin + placed[ 0 ].origin * axis;
		magDrawn.axis = placed[ 0 ].axis * axis * ( 1.0f / scale );
	}
	return gunJoints;
}

/*
================
idVRReload::GetShell
================
*/
bool idVRReload::GetShell( const idVec3 &armsOrigin, const idMat3 &armsAxis, bool leftHanded, renderEntity_t &shell ) const {
	if ( !active || state.shells <= 0 || shellModel == NULL || !wristDrawn ) {
		return false;
	}
	const vrReloadPart_t part = VRReload_Place( shellHeld, wrist );
	shell.hModel = shellModel;
	shell.origin = armsOrigin + part.origin * armsAxis;
	shell.axis = part.axis * armsAxis * VR_SHELL_SCALE;
	if ( leftHanded ) {
		// the arms are a mirror image; a shell is its own
		shell.axis[ 1 ] = -shell.axis[ 1 ];
	}
	shell.bounds = shellModel->Bounds();
	return true;
}
