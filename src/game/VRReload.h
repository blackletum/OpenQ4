// Shared SP/MP VR presentation. Quake 4 SDK EULA; see src/game/LICENSE.
#ifndef __GAME_VRRELOAD_H__
#define __GAME_VRRELOAD_H__

#include "VRReloadCore.h"

/*
===============================================================================

	Loading the gun by hand in the headset (VR-10, vr_manualReload).

	Quake 4's view models carry their magazines, cells and drums on joints of
	their own, and their reload animations show where a hand holds each and how
	the gun opens for it. So nothing is drawn that the stock models lack: the
	poses are read from those animations once, and from then on the off hand's
	controller moves the magazine, the bolt or the pump instead of the
	animation. VRReloadCore.h decides what a squeeze does; this places the hand
	about the gun each tic, plays the stock sounds and moves the joints of each
	draw.

	Single player only, as multiplayer's stock weapons have no clips, and only
	for the guns in the table in VRReload.cpp: the rocket launcher and the dark
	matter gun load themselves. Whenever it does not apply (head aim, no grip
	to squeeze, a hand out of sight for a while) the gun reloads as it always
	did.

	Nothing here is saved: a loaded game brings the gun up with its magazine in.

===============================================================================
*/

class idPlayer;
class rvWeapon;
struct vrReloadSpec_t;

// One joint's place about another.
struct vrReloadPart_t {
	idVec3					origin;
	idMat3					axis;
};

// What the reload guide shows this frame (vr_manualReload 1): the off hand's
// next step and where, in the world. VRWristDisplay draws it.
struct vrReloadGuide_t {
	bool					valid;
	bool					strogg;
	int						step;			// vrReloadStep_t
	int						left;			// steps, with this one
	bool					asked;			// the trigger of a gun that is not ready was pulled
	bool					shells;			// loose shells rather than a magazine
	bool					pump;			// the action stays in the hand: pushed forward, not let go
	bool					action;			// the step is the bolt's, slide's or pump's
	bool					there;			// the hand is where it should be, or holds it
	bool					atHand;			// the step is the hand's own: it has no place on the gun
	idVec3					target;			// the part to reach, or the hand
	idVec3					direction;		// the way it moves from there, zero for none
	bool					handKnown;
	idVec3					hand;			// the off hand's palm
	idVec3					gun;			// over where that hand supports the gun
};

class idVRReload {
public:
							idVRReload( void );
							~idVRReload( void );

	// The weapon has a new view model.
	void					Clear( void );

	// One tic, before the weapon's own states run. True while the gun is
	// loaded by hand: it must not start a reload of its own then, nor fire
	// unless CanFire.
	bool					Step( rvWeapon &weapon );
	bool					IsActive( void ) const { return active; }
	bool					CanFire( void ) const { return !active || VRReload_CanFire( state ); }
	bool					IsPumpGun( void ) const { return active && gun.pump; }
	// The off hand's grip has work here, so it takes neither the foregrip nor
	// a world screen (vr_offHandTask).
	bool					HasOffHand( void ) const { return active && ( state.offer != VR_GRAB_NONE || state.grab != VR_GRAB_NONE ); }
	// What the gun waits for, for the display on the wrist (vrReloadNeed_t).
	int						Need( const rvWeapon &weapon ) const;
	// The step the guide shows, as this frame draws the gun; false without one.
	bool					GetGuide( const rvWeapon &weapon, vrReloadGuide_t &guide ) const;

	// Each draw, in the space of the drawn arms' joints: where the off hand's
	// wrist goes instead of its controller, then the hand itself.
	void					PlaceWrist( const idJointMat *joints, bool leftHanded, idVec3 &wristOrigin, idMat3 &wristAxis );
	void					PoseHand( idJointMat *joints, int numJoints, const int *parents, const int *arm, int numArm, float free );
	// Then the gun's own parts. Returns the joints to draw the gun by; origin
	// and axis are where it is drawn.
	const idJointMat *		PoseGun( const rvWeapon &weapon, const idJointMat *joints, int numJoints, const int *parents, bool leftHanded,
								const idVec3 &origin, const idMat3 &axis );
	// The shell in the off hand, about the drawn arms; false without one.
	bool					GetShell( const idVec3 &armsOrigin, const idMat3 &armsAxis, bool leftHanded, renderEntity_t &shell ) const;

private:
	enum { MAX_MAGS = 3, MAX_FINGERS = 24 };
	enum hold_t { HOLD_MAG, HOLD_ACTION, NUM_HOLDS };

	bool					Measure( const rvWeapon &weapon );
	bool					Applies( const rvWeapon &weapon, vrFrameState_t &frame ) const;
	void					StandDown( rvWeapon &weapon );
	void					PutAway( rvWeapon &weapon );
	void					ReadHand( const rvWeapon &weapon, const vrFrameState_t &frame, bool busy, vrReloadInput_t &in );
	void					Announce( rvWeapon &weapon, int events );
	void					ReportPlaces( const rvWeapon &weapon, const vrFrameState_t &frame ) const;
	void					Advance( void );
	void					PlaceGuide( const rvWeapon &weapon, const vrReloadPart_t &body, bool leftHanded, const idVec3 &origin, const idMat3 &axis );

	// what the stock animations show, once per view model
	bool					measured;
	const vrReloadSpec_t *	spec;			// NULL when this gun is not loaded by hand
	jointHandle_t			bodyJoint;		// everything is placed about this one
	vrReloadPart_t			bodyIdle;		// where the idle pose has it in the model
	int						numMags;
	jointHandle_t			mags[ MAX_MAGS ];
	vrReloadPart_t			magShut[ MAX_MAGS ];
	vrReloadPart_t			magOpen[ MAX_MAGS ];	// the same with the gun open for it
	jointHandle_t			actionJoint;
	vrReloadPart_t			actionShut;
	idVec3					actionTravel;	// about the body, to the back
	float					actionLock;		// how far of it the idle pose of an empty gun stays back
	vrReloadPart_t			holds[ NUM_HOLDS ][ VR_NUM_HANDS ];	// the off hand's wrist, by the weapon hand
	bool					actionHeld;		// the animations show a hand on the action
	idVec3					palmLocal;		// from the wrist to the middle of the palm
	idVec3					foregripPalm;
	int						numFingers;
	jointHandle_t			fingers[ MAX_FINGERS ];
	vrReloadPart_t			fingerHolds[ NUM_HOLDS ][ MAX_FINGERS ];
	idList<jointHandle_t>	openJoints;		// the parts that move out of the magazine's way
	idList<vrReloadPart_t>	openParts;
	vrReloadPart_t			shellHeld;		// about the wrist
	idRenderModel *			shellModel;
	idVec3					barrelPoint;	// the plane a left-handed hold mirrors across
	idVec3					barrelNormal;

	// the work under way
	bool					active;
	vrReloadGun_t			gun;
	vrReload_t				state;
	bool					trigger;
	int						unseenTime;		// when the off hand was lost from sight
	int						shutTime;		// when the gun closes on a magazine that went in

	int						askedTime;		// when the trigger last only clicked

	// the picture of it
	int						drawTime;
	int						attachHold;		// hold_t
	int						fingerHold;		// hold_t
	float					attached;		// 0 with the controller, 1 on the gun's part
	float					curled;			// 0 fingers as animated, 1 as they hold
	float					opened;
	float					loose;			// 0 the magazine in its place, 1 with the hand
	bool					wristDrawn;
	vrReloadPart_t			wrist;
	bool					dropStarts;		// the magazine leaves the hand or the gun on the next draw
	int						dropTime;		// since when it falls, 0 not
	idVec3					dropVelocity;
	vrReloadPart_t			dropped;		// where from, in the world
	vrReloadPart_t			magDrawn;		// where the last draw had it, in the world
	bool					magDrawnKnown;
	// for the guide, as the gun was last drawn, in the world
	int						guideTime;		// 0 before
	idVec3					guideMag;		// what a hand on the magazine in the gun closes on, or its loading gate
	idVec3					guideOut;		// the way out of the gun from there
	idVec3					guideAction;	// and what one on the action does
	idVec3					guideBack;		// the way it goes back
	idVec3					guideGun;
	idVec3					guideHand;		// the off hand's palm
	idJointMat *			gunJoints;
	int						numGunJoints;
};

#endif /* !__GAME_VRRELOAD_H__ */
