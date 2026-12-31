// Shared SP/MP VR presentation. Quake 4 SDK EULA; see src/game/LICENSE.
#ifndef __GAME_VRRELOADCORE_H__
#define __GAME_VRRELOADCORE_H__

/*
===============================================================================

	What loading a gun by hand decides (VR-10, VRReload.h), free of the engine
	so tools/tests/native/VRReloadCoreTest.cpp runs it directly.

	The weapon hand holds the gun; the off hand's grip does the work. It pulls
	the magazine out or a button drops it, takes a fresh one at the belt or
	over a shoulder, and seats it by bringing it to the gun. A pump is worked
	after every shot, a bolt after loading an empty gun. All distances are in
	metres as the player sees them.

	The rounds in the gun are part of what the player carries, so a magazine
	that is dropped or put back never costs one.

===============================================================================
*/

#include <cmath>

// where the gun's magazine is
enum vrReloadMag_t {
	VR_MAG_SEATED,				// in the gun; a tube is always seated
	VR_MAG_OLD,					// pulled out, still in the off hand
	VR_MAG_OUT,					// the gun is open and the hand empty
	VR_MAG_FRESH				// a new one in the off hand
};

enum vrReloadChamber_t {
	VR_CHAMBER_LOADED,			// ready to fire
	VR_CHAMBER_SPENT,			// a pump gun fired: its case is still in there
	VR_CHAMBER_EMPTY			// nothing in it until the action is worked
};

// what the off hand holds, or would take if it closed now
enum vrReloadGrab_t {
	VR_GRAB_NONE,
	VR_GRAB_MAG,				// the magazine in the gun
	VR_GRAB_ACTION,				// the bolt, slide or pump
	VR_GRAB_AMMO,				// a fresh magazine or a handful of shells
	VR_GRAB_DONE				// it finished its job and has not opened since
};

// what happened in one step, for the sounds, the pulses and the picture
enum vrReloadEvent_t {
	VR_RELOAD_POUCH			= 1 << 0,	// the empty hand reached a pouch that has ammunition for it
	VR_RELOAD_GRABBED		= 1 << 1,	// it closed on the magazine or the action
	VR_RELOAD_TAKEN			= 1 << 2,	// it took ammunition from a pouch
	VR_RELOAD_EJECTED		= 1 << 3,	// the magazine dropped out of the gun
	VR_RELOAD_PULLED		= 1 << 4,	// the hand pulled the magazine out
	VR_RELOAD_DROPPED		= 1 << 5,	// the hand let a magazine or its shells go
	VR_RELOAD_SEATED		= 1 << 6,	// a magazine went in
	VR_RELOAD_SHELL			= 1 << 7,	// a shell went into the tube
	VR_RELOAD_BACK			= 1 << 8,	// the action reached the back of its travel
	VR_RELOAD_CASE			= 1 << 9,	// and threw out a spent case
	VR_RELOAD_SHUT			= 1 << 10	// the action closed
};

// what the gun waits for before it fires again
enum vrReloadNeed_t {
	VR_NEED_NONE,
	VR_NEED_RELOAD,				// it is empty and more is carried
	VR_NEED_AMMO,				// it is open: a fresh magazine
	VR_NEED_ACTION				// loaded, but its action must be worked
};

// what the reload guide shows the off hand to do next
enum vrReloadStep_t {
	VR_STEP_NONE,
	VR_STEP_OPEN,				// open the hand: it is closed on nothing the gun needs, or on an old magazine
	VR_STEP_PULL,				// take hold of the magazine in the gun and pull it out
	VR_STEP_POUCH,				// take ammunition from a pouch
	VR_STEP_SEAT,				// bring what it holds to the gun
	VR_STEP_BACK,				// work the action to the back
	VR_STEP_FORWARD				// and forward again
};

const int VR_GUIDE_WAIT_MSEC = 700;				// a step left alone this long brings the guide up
const float VR_GUIDE_FADE_SECONDS = 0.15f;
const float VR_RELOAD_GRAB_METRES = 0.11f;		// a hand this near a part can close on it
const float VR_RELOAD_PULL_METRES = 0.07f;		// a held magazine comes out after this much
const float VR_RELOAD_SEAT_METRES = 0.09f;		// a magazine or shell this near its place goes in
const float VR_RELOAD_CLEAR_METRES = 0.14f;		// a pulled magazine goes back in only after getting this far
const float VR_RELOAD_BACK_STROKE = 0.7f;		// of the action's travel: open
const float VR_RELOAD_SHUT_STROKE = 0.3f;		// and closed again
const float VR_RELOAD_FAR_METRES = 1000.0f;		// for a part the gun lacks
const int VR_RELOAD_SHELL_MSEC = 280;			// between two shells of one handful

// how the gun loads
struct vrReloadGun_t {
	bool	shells;				// a tube, filled a shell at a time, not a magazine
	bool	pump;				// the action is worked after every shot, by the hand on the foregrip
	bool	rack;				// the action is worked after loading an empty gun
	int		handful;			// shells the hand takes at once
	float	travel;				// how far the action slides, 0 without one
	float	lock;				// how far back it stays when the gun runs dry, 0..1 of the travel
};

struct vrReloadInput_t {
	int		time;				// milliseconds
	bool	tracked;			// the off hand is seen and free to work
	bool	grip;				// it squeezes
	bool	foregrip;			// it steadies the gun in the two-handed hold
	bool	eject;				// the reload button was pressed
	bool	pouch;				// it is at the belt or over a shoulder (VRReload_AtPouch)
	float	palm[3];			// where it is, about the gun
	float	magDistance;		// from holding the seated magazine
	float	wellDistance;		// what it carries, from its place in the gun
	float	actionDistance;		// from holding the action
	float	foregripDistance;	// from the foregrip, far when that hold is off
	float	along;				// how far back the hand is along the action's travel
	int		clip;				// rounds in the gun
	int		clipSize;
	int		total;				// rounds carried, the gun's included
};

struct vrReload_t {
	int		mag;				// vrReloadMag_t
	int		chamber;			// vrReloadChamber_t
	int		grab;				// vrReloadGrab_t
	int		offer;				// vrReloadGrab_t an empty hand would take now
	int		clip;				// rounds in the gun after the step
	int		oldClip;			// rounds in the magazine that was pulled out
	int		shells;				// in the hand
	int		nextShell;			// time the next one may go in
	bool	grip;
	bool	cleared;			// the pulled magazine got clear of the gun
	bool	working;			// the hand moves the action
	bool	back;				// the action went all the way back and has not closed
	float	stroke;				// 0 forward, 1 all the way back
	float	stop;				// along the travel: where the action's front stop is
	float	from[3];			// where the hand closed on the magazine
};

// The gun as it comes up: magazine in, a round chambered if it holds any.
inline void VRReload_Reset( vrReload_t &state, int clip ) {
	state = vrReload_t();
	state.mag = VR_MAG_SEATED;
	state.chamber = clip > 0 ? VR_CHAMBER_LOADED : VR_CHAMBER_EMPTY;
	state.grab = VR_GRAB_NONE;
	state.offer = VR_GRAB_NONE;
	state.clip = clip;
}

inline bool VRReload_CanFire( const vrReload_t &state ) {
	return state.mag == VR_MAG_SEATED && state.chamber == VR_CHAMBER_LOADED && !state.back && state.clip > 0;
}

// Whether the gun has room for ammunition the player carries.
inline bool VRReload_HasRoom( const vrReloadInput_t &in, const vrReload_t &state ) {
	return state.clip < in.clipSize && in.total > state.clip;
}

inline int VRReload_Need( const vrReload_t &state, int total ) {
	if ( total <= 0 ) {
		return VR_NEED_NONE;
	}
	if ( state.mag != VR_MAG_SEATED ) {
		return VR_NEED_AMMO;
	}
	if ( state.clip <= 0 ) {
		return VR_NEED_RELOAD;
	}
	return state.chamber != VR_CHAMBER_LOADED || state.back ? VR_NEED_ACTION : VR_NEED_NONE;
}

// Whether the action must still be worked before the gun fires.
inline bool VRReload_WantsAction( const vrReloadGun_t &gun, const vrReload_t &state ) {
	return gun.travel > 0.0f && ( gun.pump || gun.rack ) && ( state.chamber != VR_CHAMBER_LOADED || state.back );
}

// The next thing to do, for the guide: nothing for a gun that is ready, unless
// the hand has started on it. total is what the player carries.
inline int VRReload_NextStep( const vrReloadGun_t &gun, const vrReload_t &state, int total ) {
	const bool closed = state.grip && ( state.grab == VR_GRAB_NONE || state.grab == VR_GRAB_DONE );
	if ( state.shells > 0 || state.mag == VR_MAG_FRESH ) {
		return VR_STEP_SEAT;
	}
	if ( state.mag == VR_MAG_OLD ) {
		return VR_STEP_OPEN;
	}
	if ( state.mag == VR_MAG_SEATED && state.grab == VR_GRAB_MAG ) {
		return VR_STEP_PULL;
	}
	switch ( VRReload_Need( state, total ) ) {
		case VR_NEED_AMMO:
			return closed ? VR_STEP_OPEN : VR_STEP_POUCH;
		case VR_NEED_RELOAD:
			return closed ? VR_STEP_OPEN : ( gun.shells ? VR_STEP_POUCH : VR_STEP_PULL );
		case VR_NEED_ACTION:
			if ( !VRReload_WantsAction( gun, state ) ) {
				return VR_STEP_NONE;
			}
			return closed && !state.working ? VR_STEP_OPEN : ( state.back ? VR_STEP_FORWARD : VR_STEP_BACK );
		default:
			return VR_STEP_NONE;
	}
}

// How many steps are left with this one: the old magazine out, a fresh one
// taken, put in, and the action worked.
inline int VRReload_StepsLeft( const vrReloadGun_t &gun, const vrReload_t &state ) {
	const int action = VRReload_WantsAction( gun, state ) ? 1 : 0;
	if ( state.shells > 0 || state.mag == VR_MAG_FRESH ) {
		return 1 + action;
	}
	if ( state.mag == VR_MAG_OUT || ( gun.shells && state.clip <= 0 ) ) {
		return 2 + action;
	}
	if ( state.mag == VR_MAG_OLD || state.clip <= 0 || state.grab == VR_GRAB_MAG ) {
		return 3 + action;
	}
	return action;
}

// When the guide shows: only once the player hesitates over a step, or asks by
// pulling the trigger of a gun that is not ready, and then until it is.
struct vrReloadGuideShow_t {
	int		step;				// vrReloadStep_t shown, kept while it fades
	int		since;				// when this step began
	int		steps;				// how many the whole of it takes
	int		left;				// with this one; 0 when it is done
	bool	shown;
	float	alpha;
};

inline void VRReload_ShowGuide( vrReloadGuideShow_t &show, int step, int left, bool asked, int time, float seconds ) {
	if ( step == VR_STEP_NONE ) {
		show.shown = false;
		show.left = 0;
	} else {
		if ( step != show.step || show.left == 0 || time < show.since ) {
			show.since = time;
		}
		if ( show.left == 0 ) {
			show.steps = 0;
		}
		show.step = step;
		show.left = left;
		show.steps = show.steps > left ? show.steps : left;
		show.shown = show.shown || asked || time - show.since >= VR_GUIDE_WAIT_MSEC;
	}
	const float change = seconds > 0.0f ? seconds / VR_GUIDE_FADE_SECONDS : 0.0f;
	show.alpha += show.shown ? change : -change;
	show.alpha = show.alpha < 0.0f ? 0.0f : ( show.alpha > 1.0f ? 1.0f : show.alpha );
	if ( step == VR_STEP_NONE && show.alpha <= 0.0f ) {
		show.step = VR_STEP_NONE;
	}
}

// The hand about the neck, along the head's heading: a magazine pouch all
// around the belt, and a pack behind the shoulders. Both are wide, as they
// are found without looking. The belt starts below where the off hand holds a
// raised gun, and keeps close to the body, where a gun held low is not.
inline bool VRReload_AtPouch( float ahead, float left, float up ) {
	if ( !std::isfinite( ahead ) || !std::isfinite( left ) || !std::isfinite( up ) ) {
		return false;
	}
	if ( up < -0.42f && up > -1.10f && ahead * ahead + left * left < 0.36f * 0.36f ) {
		return true;
	}
	return ahead < -0.02f && ahead > -0.45f && std::fabs( left ) < 0.42f && up > -0.32f && up < 0.32f;
}

// What the empty hand would take if it closed now. The nearest part wins, the
// foregrip's hold among them, so a hand on the foregrip steadies the gun.
inline int VRReload_Offer( const vrReloadGun_t &gun, const vrReloadInput_t &in, const vrReload_t &state ) {
	if ( !in.tracked || in.foregrip ) {
		return VR_GRAB_NONE;
	}
	const bool room = VRReload_HasRoom( in, state );
	if ( in.pouch && room && ( gun.shells || state.mag == VR_MAG_OUT ) ) {
		return VR_GRAB_AMMO;
	}
	int offer = VR_GRAB_NONE;
	float nearest = in.foregripDistance < VR_RELOAD_GRAB_METRES ? in.foregripDistance : VR_RELOAD_GRAB_METRES;
	if ( !gun.shells && room && state.mag == VR_MAG_SEATED && in.magDistance < nearest ) {
		nearest = in.magDistance;
		offer = VR_GRAB_MAG;
	}
	if ( gun.travel > 0.0f && in.actionDistance < nearest ) {
		offer = VR_GRAB_ACTION;
	}
	return offer;
}

// The off hand opens: whatever it carries falls.
inline int VRReload_Release( vrReload_t &state ) {
	int events = 0;
	if ( state.mag == VR_MAG_OLD || state.mag == VR_MAG_FRESH ) {
		state.mag = VR_MAG_OUT;
		events |= VR_RELOAD_DROPPED;
	}
	if ( state.shells > 0 ) {
		state.shells = 0;
		events |= VR_RELOAD_DROPPED;
	}
	state.grab = VR_GRAB_NONE;
	return events;
}

// The action moves with the hand between its two stops. The front stop
// follows a hand that reaches past it, so the stroke counts from wherever the
// hand turns around and needs no exact grip.
inline int VRReload_WorkAction( const vrReloadGun_t &gun, const vrReloadInput_t &in, vrReload_t &state ) {
	int events = 0;
	if ( !( gun.travel > 0.0f ) ) {
		return events;
	}
	// a pump is locked while a live round is chambered, so steadying the gun never works it
	const bool locked = gun.pump && state.chamber == VR_CHAMBER_LOADED && !state.back;
	const bool working = in.tracked && ( state.grab == VR_GRAB_ACTION || ( gun.pump && in.foregrip ) );
	if ( working ) {
		if ( !state.working || locked ) {
			state.stop = in.along - ( locked ? 0.0f : state.stroke * gun.travel );
		}
		const float back = in.along - gun.travel;
		state.stop = state.stop < back ? back : ( state.stop > in.along ? in.along : state.stop );
		state.stroke = ( in.along - state.stop ) / gun.travel;
	} else if ( !gun.pump || state.stroke < 0.6f ) {
		// let go, a bolt springs shut; a pump stays where it was left near the back
		state.stroke = 0.0f;
	}
	state.working = working;
	if ( !state.back && state.stroke >= VR_RELOAD_BACK_STROKE ) {
		state.back = true;
		events |= VR_RELOAD_BACK;
		if ( state.chamber == VR_CHAMBER_SPENT ) {
			events |= VR_RELOAD_CASE;
		}
		state.chamber = VR_CHAMBER_EMPTY;
	}
	if ( state.back && state.stroke <= VR_RELOAD_SHUT_STROKE ) {
		state.back = false;
		state.chamber = state.clip > 0 ? VR_CHAMBER_LOADED : VR_CHAMBER_EMPTY;
		events |= VR_RELOAD_SHUT;
	}
	if ( !working && !state.back && gun.lock > 0.0f && state.chamber == VR_CHAMBER_EMPTY ) {
		state.stroke = gun.lock;
	}
	return events;
}

inline void VRReload_Seat( const vrReloadGun_t &gun, int clip, vrReload_t &state ) {
	state.mag = VR_MAG_SEATED;
	state.grab = VR_GRAB_DONE;
	state.clip = clip;
	if ( !gun.rack && !gun.pump ) {
		state.chamber = clip > 0 ? VR_CHAMBER_LOADED : VR_CHAMBER_EMPTY;
	}
}

// One tic of the off hand's work. The caller puts state.clip rounds in the
// gun afterwards and acts on the events returned (vrReloadEvent_t).
inline int VRReload_Step( const vrReloadGun_t &gun, const vrReloadInput_t &in, vrReload_t &state ) {
	int events = 0;
	if ( in.clip > state.clip ) {
		// something else loaded it: a save, a cheat
		const bool grip = state.grip;
		events |= VRReload_Release( state );
		VRReload_Reset( state, in.clip );
		state.grip = grip;
	} else if ( in.clip < state.clip ) {
		state.chamber = gun.pump ? VR_CHAMBER_SPENT : ( in.clip > 0 ? VR_CHAMBER_LOADED : VR_CHAMBER_EMPTY );
		state.clip = in.clip;
	}

	const int limit = in.total < in.clipSize ? in.total : in.clipSize;
	if ( in.eject && !gun.shells && state.mag == VR_MAG_SEATED && VRReload_HasRoom( in, state ) ) {
		// into the hand that already holds it, else out of the gun
		state.oldClip = state.clip;
		state.clip = 0;
		state.cleared = false;
		state.mag = state.grab == VR_GRAB_MAG ? VR_MAG_OLD : VR_MAG_OUT;
		events |= state.mag == VR_MAG_OLD ? VR_RELOAD_PULLED : VR_RELOAD_EJECTED;
	}

	// a squeeze counts from when the hand is seen, and ends whether it is or not
	const bool grip = in.grip && ( in.tracked || state.grip );
	if ( grip && !state.grip ) {
		state.grab = VRReload_Offer( gun, in, state );
		if ( state.grab == VR_GRAB_AMMO ) {
			if ( gun.shells ) {
				const int room = limit - state.clip;
				state.shells = room < gun.handful ? room : gun.handful;
				state.nextShell = in.time;
			} else {
				state.mag = VR_MAG_FRESH;
			}
			events |= VR_RELOAD_TAKEN;
		} else if ( state.grab != VR_GRAB_NONE ) {
			for ( int i = 0; i < 3; i++ ) {
				state.from[i] = in.palm[i];
			}
			events |= VR_RELOAD_GRABBED;
		}
	} else if ( !grip && state.grip ) {
		events |= VRReload_Release( state );
	}
	state.grip = grip;

	if ( in.tracked ) {
		if ( state.mag == VR_MAG_SEATED && state.grab == VR_GRAB_MAG ) {
			const float x = in.palm[0] - state.from[0], y = in.palm[1] - state.from[1], z = in.palm[2] - state.from[2];
			if ( x * x + y * y + z * z > VR_RELOAD_PULL_METRES * VR_RELOAD_PULL_METRES ) {
				state.mag = VR_MAG_OLD;
				state.oldClip = state.clip;
				state.clip = 0;
				state.cleared = false;
				events |= VR_RELOAD_PULLED;
			}
		} else if ( state.mag == VR_MAG_OLD ) {
			// taken back to the gun it goes in again, with the rounds it had
			if ( in.wellDistance > VR_RELOAD_CLEAR_METRES ) {
				state.cleared = true;
			} else if ( state.cleared && in.wellDistance < VR_RELOAD_SEAT_METRES ) {
				VRReload_Seat( gun, state.oldClip < limit ? state.oldClip : limit, state );
				events |= VR_RELOAD_SEATED;
			}
		} else if ( state.mag == VR_MAG_FRESH ) {
			if ( in.wellDistance < VR_RELOAD_SEAT_METRES ) {
				VRReload_Seat( gun, limit, state );
				events |= VR_RELOAD_SEATED;
			}
		} else if ( state.shells > 0 && in.wellDistance < VR_RELOAD_SEAT_METRES && in.time >= state.nextShell ) {
			if ( state.clip < limit ) {
				state.clip++;
				state.shells--;
				state.nextShell = in.time + VR_RELOAD_SHELL_MSEC;
				events |= VR_RELOAD_SHELL;
			}
			if ( state.clip >= limit ) {
				state.shells = 0;
			}
			if ( state.shells == 0 ) {
				state.grab = VR_GRAB_DONE;
			}
		}
	}

	events |= VRReload_WorkAction( gun, in, state );

	const int offer = grip ? VR_GRAB_NONE : VRReload_Offer( gun, in, state );
	if ( offer == VR_GRAB_AMMO && state.offer != VR_GRAB_AMMO ) {
		events |= VR_RELOAD_POUCH;
	}
	state.offer = offer;
	return events;
}

#endif /* !__GAME_VRRELOADCORE_H__ */
