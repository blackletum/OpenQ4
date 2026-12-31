// Copyright (C) 2026 DarkMatter Productions
// Loading a gun by hand (src/game/VRReloadCore.h, VR-10).
#include "../../../src/game/VRReloadCore.h"
#include <cstdio>
#include <cstdlib>
#include <limits>

static void Check( bool condition, const char *message ) {
	if ( !condition ) {
		std::fprintf( stderr, "VR reload: %s\n", message );
		std::exit( 1 );
	}
}

// shells, pump, rack, handful, travel, lock
static const vrReloadGun_t machinegun = { false, false, true, 0, 0.12f, 0.0f };
static const vrReloadGun_t shotgun = { true, true, false, 4, 0.09f, 0.0f };
static const vrReloadGun_t shotgunMagazine = { false, true, false, 0, 0.09f, 0.0f };
static const vrReloadGun_t hyperblaster = { false, false, false, 0, 0.0f, 0.0f };
static const vrReloadGun_t grenadeLauncher = { false, false, true, 0, 0.08f, 0.71f };

// A gun, the hand that loads it and the rounds carried.
struct bench_t {
	vrReloadGun_t	gun;
	vrReload_t		state;
	vrReloadInput_t	in;

	bench_t( const vrReloadGun_t &gun_, int clip, int clipSize, int total ) : gun( gun_ ), state(), in() {
		VRReload_Reset( state, clip );
		in.time = 1000;
		in.tracked = true;
		in.clip = clip;
		in.clipSize = clipSize;
		in.total = total;
		Away();
	}
	// the hand held out in front, at nothing
	void Away( void ) {
		in.pouch = false;
		in.magDistance = in.wellDistance = in.actionDistance = in.foregripDistance = 0.5f;
		in.palm[0] = 0.5f;
		in.palm[1] = in.palm[2] = 0.0f;
	}
	void AtMagazine( float pulled = 0.0f ) {
		Away();
		in.magDistance = in.wellDistance = pulled;
		in.palm[0] = pulled;
	}
	void AtAction( float pulled = 0.0f ) {
		Away();
		in.actionDistance = 0.02f + pulled;
		in.along = pulled;
	}
	void AtPouch( void ) {
		Away();
		in.pouch = true;
	}
	int Step( void ) {
		in.time += 16;
		const int events = VRReload_Step( gun, in, state );
		in.eject = false;
		in.clip = state.clip;		// what the caller does with it
		Check( in.clip >= 0 && in.clip <= in.clipSize && in.clip <= in.total, "the gun never holds more than fits or is carried" );
		return events;
	}
	int Grip( bool held ) {
		in.grip = held;
		return Step();
	}
	void Fire( void ) {
		Check( VRReload_CanFire( state ), "only a gun that can fire is fired" );
		in.clip--;
		in.total--;
		Step();
	}
	int Eject( void ) {
		in.eject = true;
		return Step();
	}
};

static void TestMagazine( void ) {
	// a machinegun with 10 of 40 and 100 carried: eject, reach, seat, fire
	bench_t gun( machinegun, 10, 40, 100 );
	Check( VRReload_CanFire( gun.state ) && VRReload_Need( gun.state, 100 ) == VR_NEED_NONE, "a drawn gun is ready" );
	Check( gun.Eject() & VR_RELOAD_EJECTED, "the button drops the magazine" );
	Check( gun.state.mag == VR_MAG_OUT && gun.in.clip == 0 && gun.in.total == 100, "it leaves the gun empty and costs no rounds" );
	Check( !VRReload_CanFire( gun.state ) && VRReload_Need( gun.state, 100 ) == VR_NEED_AMMO, "an open gun does not fire" );
	Check( gun.Eject() == 0, "there is nothing more to drop" );
	gun.AtPouch();
	Check( gun.Step() == VR_RELOAD_POUCH, "the pouch is felt once" );
	Check( gun.Step() == 0 && gun.state.offer == VR_GRAB_AMMO, "and not again while the hand stays" );
	Check( gun.Grip( true ) == VR_RELOAD_TAKEN && gun.state.mag == VR_MAG_FRESH, "closing there takes a magazine" );
	gun.AtMagazine( 0.2f );
	Check( gun.Step() == 0, "it seats only near the gun" );
	gun.AtMagazine( 0.05f );
	Check( gun.Step() == VR_RELOAD_SEATED && gun.in.clip == 40 && gun.in.total == 100, "brought there it goes in, full" );
	Check( VRReload_CanFire( gun.state ), "the round already chambered needs no bolt" );
	Check( gun.state.grab == VR_GRAB_DONE && gun.Step() == 0, "the closed hand does nothing more" );
	gun.Grip( false );
	Check( gun.state.grab == VR_GRAB_NONE && gun.state.mag == VR_MAG_SEATED, "letting go leaves the magazine in" );
}

static void TestRunDry( void ) {
	// emptied, it needs its bolt after the magazine
	bench_t gun( machinegun, 2, 40, 12 );
	gun.Fire();
	gun.Fire();
	Check( gun.state.chamber == VR_CHAMBER_EMPTY && VRReload_Need( gun.state, 10 ) == VR_NEED_RELOAD, "the last shot leaves it empty" );
	gun.AtMagazine();
	Check( gun.Grip( true ) == VR_RELOAD_GRABBED && gun.state.mag == VR_MAG_SEATED, "the hand closes on the magazine" );
	gun.AtMagazine( 0.05f );
	Check( gun.Step() == 0, "a small tug does not pull it out" );
	gun.AtMagazine( 0.08f );
	Check( gun.Step() == VR_RELOAD_PULLED && gun.state.mag == VR_MAG_OLD, "a real one does" );
	Check( gun.Step() == 0, "still beside the gun it does not go straight back in" );
	Check( gun.Grip( false ) == VR_RELOAD_DROPPED && gun.state.mag == VR_MAG_OUT, "opening the hand drops it" );
	gun.AtPouch();
	gun.Step();
	gun.Grip( true );
	gun.AtMagazine();
	Check( ( gun.Step() & VR_RELOAD_SEATED ) && gun.in.clip == 10, "the last magazine holds what is left" );
	Check( !VRReload_CanFire( gun.state ) && VRReload_Need( gun.state, 10 ) == VR_NEED_ACTION, "it waits for the bolt" );
	gun.Grip( false );
	gun.AtAction();
	Check( gun.Grip( true ) == VR_RELOAD_GRABBED && gun.state.grab == VR_GRAB_ACTION, "the hand closes on the bolt" );
	gun.AtAction( 0.05f );
	Check( gun.Step() == 0 && gun.state.stroke > 0.4f && gun.state.stroke < 0.43f, "the bolt follows the hand" );
	gun.Grip( false );
	Check( !VRReload_CanFire( gun.state ) && gun.state.stroke == 0.0f, "half a pull chambers nothing" );
	gun.AtAction();
	gun.Grip( true );
	gun.AtAction( 0.10f );
	Check( gun.Step() == VR_RELOAD_BACK && !VRReload_CanFire( gun.state ), "a full pull opens it" );
	Check( gun.Grip( false ) == VR_RELOAD_SHUT && VRReload_CanFire( gun.state ), "let go, it springs shut on a round" );
}

static void TestPutBack( void ) {
	bench_t gun( machinegun, 25, 40, 90 );
	gun.AtMagazine();
	gun.Grip( true );
	gun.AtMagazine( 0.2f );
	Check( gun.Step() == VR_RELOAD_PULLED && gun.in.clip == 0, "pulled out" );
	gun.Step();
	gun.AtMagazine( 0.05f );
	Check( gun.Step() == VR_RELOAD_SEATED && gun.in.clip == 25 && gun.in.total == 90, "the same magazine goes back with the rounds it had" );
	Check( VRReload_CanFire( gun.state ), "over the round still chambered" );

	// the button while the hand holds it leaves it in the hand
	bench_t held( machinegun, 25, 40, 90 );
	held.AtMagazine();
	held.Grip( true );
	Check( held.Eject() == VR_RELOAD_PULLED && held.state.mag == VR_MAG_OLD, "the button hands it over" );
}

static void TestNothingToGain( void ) {
	bench_t full( machinegun, 40, 40, 90 );
	Check( full.Eject() == 0 && full.in.clip == 40, "a full magazine stays in" );
	full.AtMagazine();
	full.Step();
	Check( full.state.offer == VR_GRAB_NONE && full.Grip( true ) == 0, "and cannot be grabbed, so the hand can steady the gun there" );
	bench_t last( machinegun, 7, 40, 7 );
	Check( last.Eject() == 0 && last.in.clip == 7, "nor does the last one with nothing to follow it" );
	bench_t seated( machinegun, 7, 40, 90 );
	seated.AtPouch();
	Check( seated.Step() == 0 && seated.Grip( true ) == 0, "a pouch gives nothing to a gun that is not open" );
	// the bolt of a loaded gun moves and changes nothing
	bench_t loaded( machinegun, 7, 40, 90 );
	loaded.AtAction();
	loaded.Grip( true );
	loaded.AtAction( 0.2f );
	loaded.Step();
	loaded.Grip( false );
	Check( VRReload_CanFire( loaded.state ) && loaded.in.clip == 7 && loaded.in.total == 90, "racking a loaded gun costs nothing" );
}

static void TestDropFresh( void ) {
	bench_t gun( machinegun, 0, 40, 60 );
	gun.Eject();
	gun.AtPouch();
	gun.Step();
	gun.Grip( true );
	gun.Away();
	gun.Step();
	Check( gun.Grip( false ) == VR_RELOAD_DROPPED && gun.state.mag == VR_MAG_OUT && gun.in.total == 60, "a dropped magazine costs no rounds" );
	gun.AtPouch();
	Check( gun.Step() == VR_RELOAD_POUCH && gun.Grip( true ) == VR_RELOAD_TAKEN, "the pouch has another" );
	// lost from sight in the hand, it is kept until the hand opens
	gun.in.tracked = false;
	Check( gun.Step() == 0 && gun.state.mag == VR_MAG_FRESH, "out of sight it stays in the hand" );
	Check( gun.Grip( false ) == VR_RELOAD_DROPPED, "and falls if the hand opens there" );
	gun.in.grip = true;
	gun.Step();
	Check( !gun.state.grip, "a squeeze out of sight waits" );
	gun.in.tracked = true;
	Check( gun.Step() == VR_RELOAD_TAKEN, "and takes when the hand is seen again" );
}

static void TestPump( void ) {
	bench_t gun( shotgun, 8, 8, 20 );
	gun.in.foregrip = true;
	gun.in.along = 0.0f;
	gun.Step();
	gun.in.along = 0.2f;
	Check( gun.Step() == 0 && gun.state.stroke == 0.0f && VRReload_CanFire( gun.state ), "steadying a loaded pump gun never pumps it" );
	gun.Fire();
	Check( !VRReload_CanFire( gun.state ) && VRReload_Need( gun.state, 19 ) == VR_NEED_ACTION, "a shot leaves its case in the chamber" );
	Check( gun.state.stroke == 0.0f, "the stroke starts where the hand is" );
	gun.in.along = 0.24f;
	Check( gun.Step() == 0, "part of a stroke does nothing" );
	gun.in.along = 0.30f;
	Check( gun.Step() == ( VR_RELOAD_BACK | VR_RELOAD_CASE ), "the back of it throws the case out" );
	gun.in.along = 0.34f;
	gun.Step();
	Check( gun.state.stroke <= 1.0f, "the pump stops at its end" );
	gun.in.along = 0.30f;
	Check( gun.Step() == 0 && !VRReload_CanFire( gun.state ), "a gun held open does not fire" );
	gun.in.along = 0.26f;
	Check( gun.Step() == VR_RELOAD_SHUT && VRReload_CanFire( gun.state ), "forward again it is ready, wherever the hand turned" );
	Check( gun.in.clip == 7, "pumping spends nothing" );
	gun.in.along = 0.4f;
	Check( gun.Step() == 0 && gun.state.stroke == 0.0f, "and the pump is locked again" );

	// one-handed: the pump waits for the off hand, and stays back if left there
	gun.Fire();
	gun.in.foregrip = false;
	gun.Away();
	gun.Step();
	Check( !VRReload_CanFire( gun.state ), "one hand cannot pump it" );
	gun.in.foregrip = true;
	gun.in.along = 0.1f;
	gun.Step();
	gun.in.along = 0.2f;
	Check( gun.Step() & VR_RELOAD_BACK, "pulled back" );
	gun.in.foregrip = false;
	Check( gun.Step() == 0 && gun.state.stroke > 0.9f, "it stays back when let go there" );
	gun.in.foregrip = true;
	gun.in.along = 0.5f;
	Check( gun.Step() == 0 && gun.state.stroke > 0.9f, "taken again anywhere it has not moved" );
	gun.in.along = 0.42f;
	Check( gun.Step() == VR_RELOAD_SHUT && VRReload_CanFire( gun.state ), "and closes" );

	// with the two-handed hold off, the hand closes on the pump itself
	bench_t grabbed( shotgun, 8, 8, 20 );
	grabbed.Fire();
	grabbed.AtAction();
	grabbed.in.foregripDistance = VR_RELOAD_FAR_METRES;
	Check( grabbed.Grip( true ) == VR_RELOAD_GRABBED, "the pump can be grabbed" );
	grabbed.in.along = 0.09f;
	Check( grabbed.Step() & VR_RELOAD_CASE, "and worked" );
	grabbed.in.along = 0.0f;
	Check( grabbed.Step() == VR_RELOAD_SHUT && VRReload_CanFire( grabbed.state ), "the same way" );
}

static void TestShells( void ) {
	bench_t gun( shotgun, 2, 8, 7 );
	Check( gun.Eject() == 0, "a tube has nothing to eject" );
	gun.AtPouch();
	Check( gun.Step() == VR_RELOAD_POUCH && gun.Grip( true ) == VR_RELOAD_TAKEN && gun.state.shells == 4, "a handful of shells" );
	Check( VRReload_CanFire( gun.state ), "the gun still fires with shells in the hand" );
	gun.AtMagazine( 0.05f );
	Check( gun.Step() == VR_RELOAD_SHELL && gun.in.clip == 3, "one goes in" );
	Check( gun.Step() == 0, "the next takes a moment" );
	int loaded = 1;
	for ( int i = 0; i < 100; i++ ) {
		loaded += ( gun.Step() & VR_RELOAD_SHELL ) != 0;
	}
	Check( loaded == 4 && gun.in.clip == 6 && gun.state.shells == 0 && gun.state.grab == VR_GRAB_DONE, "then the rest of the handful" );
	gun.Grip( false );
	gun.AtPouch();
	gun.Step();
	gun.Grip( true );
	Check( gun.state.shells == 1, "no more shells than are carried" );
	gun.Away();
	gun.Step();
	Check( gun.Grip( false ) == VR_RELOAD_DROPPED && gun.in.clip == 6 && gun.in.total == 7, "dropped shells are not lost" );

	// loaded from empty, it needs its pump
	bench_t empty( shotgun, 1, 8, 20 );
	empty.Fire();
	empty.AtPouch();
	empty.Step();
	empty.Grip( true );
	empty.AtMagazine();
	Check( ( empty.Step() & VR_RELOAD_SHELL ) && !VRReload_CanFire( empty.state ), "a shell in the tube is not in the chamber" );
	empty.Grip( false );
	empty.in.foregrip = true;
	empty.in.along = 0.0f;
	empty.Step();
	empty.in.along = 0.09f;
	empty.Step();
	empty.in.along = 0.0f;
	Check( empty.Step() == VR_RELOAD_SHUT && VRReload_CanFire( empty.state ), "until it is pumped" );

	// firing with shells in the hand
	bench_t busy( shotgun, 3, 8, 20 );
	busy.AtPouch();
	busy.Step();
	busy.Grip( true );
	busy.Fire();
	Check( busy.state.shells == 4 && busy.state.chamber == VR_CHAMBER_SPENT, "a shot leaves the shells in the hand" );
}

static void TestOtherGuns( void ) {
	// the shotgun's magazine: swapped like any, pumped like the tube
	bench_t clip( shotgunMagazine, 1, 10, 30 );
	clip.Fire();
	clip.Eject();
	clip.AtPouch();
	clip.Step();
	clip.Grip( true );
	clip.AtMagazine();
	Check( ( clip.Step() & VR_RELOAD_SEATED ) && clip.in.clip == 10 && !VRReload_CanFire( clip.state ), "its case is still chambered" );
	clip.Grip( false );
	clip.in.foregrip = true;
	clip.in.along = 0.0f;
	clip.Step();
	clip.in.along = 0.1f;
	Check( clip.Step() & VR_RELOAD_CASE, "the pump throws it out" );
	clip.in.along = 0.0f;
	clip.Step();
	Check( VRReload_CanFire( clip.state ), "and chambers a shell" );

	// a cell closes the hyperblaster by itself
	bench_t cell( hyperblaster, 1, 60, 200 );
	cell.Fire();
	cell.Eject();
	cell.AtPouch();
	cell.Step();
	cell.Grip( true );
	cell.AtMagazine();
	Check( ( cell.Step() & VR_RELOAD_SEATED ) && VRReload_CanFire( cell.state ), "it needs nothing after its cell" );

	// the grenade launcher's slide locks back when it runs dry
	bench_t slide( grenadeLauncher, 1, 8, 9 );
	slide.Step();
	Check( slide.state.stroke == 0.0f, "loaded, its slide is forward" );
	slide.Fire();
	Check( slide.state.stroke == 0.71f && !slide.state.back, "empty, it stays back" );
	slide.Eject();
	slide.AtPouch();
	slide.Step();
	slide.Grip( true );
	slide.AtMagazine();
	slide.Step();
	slide.Grip( false );
	Check( slide.in.clip == 8 && !VRReload_CanFire( slide.state ) && slide.state.stroke == 0.71f, "a drum does not release it" );
	slide.AtAction();
	Check( slide.Grip( true ) == ( VR_RELOAD_GRABBED | VR_RELOAD_BACK ), "it is back already" );
	Check( slide.Grip( false ) == VR_RELOAD_SHUT && VRReload_CanFire( slide.state ), "letting it go closes it" );
}

static void TestNearest( void ) {
	bench_t gun( machinegun, 5, 40, 90 );
	gun.Away();
	gun.in.magDistance = 0.08f;
	gun.in.foregripDistance = 0.05f;
	Check( VRReload_Offer( gun.gun, gun.in, gun.state ) == VR_GRAB_NONE, "nearer the foregrip the hand steadies the gun" );
	gun.in.foregripDistance = 0.10f;
	Check( VRReload_Offer( gun.gun, gun.in, gun.state ) == VR_GRAB_MAG, "nearer the magazine it takes that" );
	gun.in.actionDistance = 0.04f;
	Check( VRReload_Offer( gun.gun, gun.in, gun.state ) == VR_GRAB_ACTION, "nearer the bolt, that" );
	gun.in.foregrip = true;
	Check( VRReload_Offer( gun.gun, gun.in, gun.state ) == VR_GRAB_NONE, "a hand already on the foregrip takes nothing" );
	// the two-handed hold ending beside the magazine is not a grab
	gun.in.grip = true;
	gun.Step();
	gun.in.foregrip = false;
	Check( gun.Step() == 0 && gun.state.grab == VR_GRAB_NONE, "only a fresh squeeze grabs" );
}

static void TestLoadedElsewhere( void ) {
	bench_t gun( machinegun, 5, 40, 90 );
	gun.Eject();
	gun.in.clip = 40;
	const int events = VRReload_Step( gun.gun, gun.in, gun.state );
	Check( events == 0 && gun.state.mag == VR_MAG_SEATED && VRReload_CanFire( gun.state ) && gun.state.clip == 40, "a gun loaded by something else is loaded" );
	VRReload_Reset( gun.state, 0 );
	Check( !VRReload_CanFire( gun.state ) && gun.state.mag == VR_MAG_SEATED && VRReload_Need( gun.state, 9 ) == VR_NEED_RELOAD, "an empty gun comes up empty" );
	Check( VRReload_Need( gun.state, 0 ) == VR_NEED_NONE, "with nothing carried there is nothing to do" );
}

static void TestPouch( void ) {
	const float nan = std::numeric_limits<float>::quiet_NaN();
	Check( VRReload_AtPouch( 0.05f, 0.2f, -0.55f ), "a hip" );
	Check( VRReload_AtPouch( 0.15f, -0.1f, -0.5f ), "the front of the belt" );
	Check( VRReload_AtPouch( -0.05f, 0.25f, -0.8f ), "a hand hanging at the side" );
	Check( VRReload_AtPouch( -0.15f, 0.2f, 0.05f ), "over the shoulder" );
	Check( !VRReload_AtPouch( 0.35f, 0.1f, -0.25f ), "a hand on a raised gun" );
	Check( !VRReload_AtPouch( 0.45f, 0.1f, -0.5f ), "a hand on a gun held low" );
	Check( !VRReload_AtPouch( 0.1f, 0.15f, 0.05f ), "a hand beside the face" );
	Check( !VRReload_AtPouch( 0.0f, 0.7f, -0.5f ), "an arm held out" );
	Check( !VRReload_AtPouch( nan, 0.0f, -0.5f ) && !VRReload_AtPouch( 0.0f, nan, -0.5f ) && !VRReload_AtPouch( 0.0f, 0.0f, nan ), "a hand that is nowhere" );
}

static int Next( const bench_t &gun ) {
	return VRReload_NextStep( gun.gun, gun.state, gun.in.total );
}

// The guide names the next step through every way of loading a gun.
static void TestGuideMagazine( void ) {
	bench_t gun( machinegun, 1, 40, 60 );
	Check( Next( gun ) == VR_STEP_NONE && VRReload_StepsLeft( gun.gun, gun.state ) == 0, "a ready gun needs no guide" );
	gun.Fire();
	Check( Next( gun ) == VR_STEP_PULL && VRReload_StepsLeft( gun.gun, gun.state ) == 4, "run dry: out, fresh, in, bolt" );
	gun.Grip( true );
	Check( Next( gun ) == VR_STEP_OPEN, "a hand closed on nothing opens first" );
	gun.Grip( false );
	gun.AtMagazine();
	gun.Grip( true );
	Check( Next( gun ) == VR_STEP_PULL, "a hand on the magazine pulls" );
	gun.AtMagazine( 0.1f );
	gun.Step();
	Check( Next( gun ) == VR_STEP_OPEN && VRReload_StepsLeft( gun.gun, gun.state ) == 4, "the old one is let go" );
	gun.Grip( false );
	Check( Next( gun ) == VR_STEP_POUCH && VRReload_StepsLeft( gun.gun, gun.state ) == 3, "then a fresh one" );
	gun.AtPouch();
	gun.Step();
	gun.Grip( true );
	Check( Next( gun ) == VR_STEP_SEAT && VRReload_StepsLeft( gun.gun, gun.state ) == 2, "brought to the gun" );
	gun.AtMagazine();
	gun.Step();
	Check( Next( gun ) == VR_STEP_OPEN && VRReload_StepsLeft( gun.gun, gun.state ) == 1, "the hand lets go of it" );
	gun.Grip( false );
	gun.AtAction();
	Check( Next( gun ) == VR_STEP_BACK, "the bolt goes back" );
	gun.Grip( true );
	gun.AtAction( 0.12f );
	gun.Step();
	Check( Next( gun ) == VR_STEP_FORWARD, "and forward" );
	gun.Grip( false );
	Check( Next( gun ) == VR_STEP_NONE && VRReload_CanFire( gun.state ), "and the gun is ready" );

	// swapped with a round chambered, there is no bolt to work
	bench_t swap( machinegun, 9, 40, 60 );
	swap.Eject();
	Check( Next( swap ) == VR_STEP_POUCH && VRReload_StepsLeft( swap.gun, swap.state ) == 2, "a dropped magazine leaves two steps" );
	swap.in.total = 0;
	Check( Next( swap ) == VR_STEP_NONE, "with nothing carried there is none" );
	// a loaded gun whose magazine is held is being swapped
	bench_t held( hyperblaster, 9, 40, 60 );
	held.AtMagazine();
	held.Grip( true );
	Check( Next( held ) == VR_STEP_PULL && VRReload_StepsLeft( held.gun, held.state ) == 3, "a swap begun is guided" );
}

static void TestGuideShotgun( void ) {
	bench_t gun( shotgun, 2, 8, 6 );
	gun.Fire();
	Check( Next( gun ) == VR_STEP_BACK && VRReload_StepsLeft( gun.gun, gun.state ) == 1, "a shot wants the pump" );
	gun.in.grip = gun.in.foregrip = true;
	gun.in.along = 0.0f;
	gun.Step();
	Check( Next( gun ) == VR_STEP_BACK, "the hand that steadies the gun is on the pump" );
	gun.in.along = 0.09f;
	gun.Step();
	Check( Next( gun ) == VR_STEP_FORWARD, "back, then forward" );
	gun.in.along = 0.0f;
	gun.Step();
	Check( Next( gun ) == VR_STEP_NONE, "and it is ready" );
	gun.Fire();
	Check( Next( gun ) == VR_STEP_OPEN && VRReload_StepsLeft( gun.gun, gun.state ) == 3, "empty, the hand leaves the pump: shells, in, pump" );
	gun.in.foregrip = false;
	gun.Grip( false );
	Check( Next( gun ) == VR_STEP_POUCH, "for shells" );
	gun.AtPouch();
	gun.Step();
	gun.Grip( true );
	Check( Next( gun ) == VR_STEP_SEAT && VRReload_StepsLeft( gun.gun, gun.state ) == 2, "which go in at the gate" );
}

// It waits until the player hesitates, stays through the work, and goes.
static void TestGuideShows( void ) {
	vrReloadGuideShow_t show = {};
	const float tic = 0.016f;
	VRReload_ShowGuide( show, VR_STEP_NONE, 0, false, 0, tic );
	Check( !show.shown && show.alpha == 0.0f, "a ready gun shows none" );
	int time = 1000;
	VRReload_ShowGuide( show, VR_STEP_PULL, 4, false, time, tic );
	VRReload_ShowGuide( show, VR_STEP_PULL, 4, false, time + VR_GUIDE_WAIT_MSEC - 10, tic );
	Check( !show.shown, "it waits" );
	VRReload_ShowGuide( show, VR_STEP_POUCH, 3, false, time + VR_GUIDE_WAIT_MSEC + 10, tic );
	Check( !show.shown && show.steps == 4, "a player who gets on with it is left alone" );
	time += VR_GUIDE_WAIT_MSEC * 2 + 20;
	VRReload_ShowGuide( show, VR_STEP_POUCH, 3, false, time, tic );
	Check( show.shown && show.alpha > 0.0f && show.alpha < 1.0f && show.steps == 4 && show.left == 3, "one who hesitates is shown the second of four" );
	for ( int i = 0; i < 20; i++ ) {
		VRReload_ShowGuide( show, VR_STEP_SEAT, 2, false, time += 16, tic );
	}
	Check( show.shown && show.alpha == 1.0f && show.step == VR_STEP_SEAT, "once up it follows at once" );
	VRReload_ShowGuide( show, VR_STEP_POUCH, 3, false, time, tic );
	Check( show.steps == 4 && show.left == 3, "a dropped magazine is a step back" );
	VRReload_ShowGuide( show, VR_STEP_NONE, 0, false, time, tic );
	Check( !show.shown && show.alpha > 0.0f && show.step == VR_STEP_POUCH && show.left == 0 && show.steps == 4, "done, it fades with every step lit" );
	VRReload_ShowGuide( show, VR_STEP_BACK, 1, false, time, tic );
	Check( show.steps == 1 && !show.shown, "the next one counts and waits anew" );
	VRReload_ShowGuide( show, VR_STEP_BACK, 1, true, time, tic );
	Check( show.shown, "a trigger that only clicks asks for it" );
	for ( int i = 0; i < 20; i++ ) {
		VRReload_ShowGuide( show, VR_STEP_NONE, 0, false, time, tic );
	}
	Check( show.alpha == 0.0f && show.step == VR_STEP_NONE, "gone" );
	VRReload_ShowGuide( show, VR_STEP_PULL, 3, false, 5000, tic );
	VRReload_ShowGuide( show, VR_STEP_PULL, 3, false, 100, tic );
	VRReload_ShowGuide( show, VR_STEP_PULL, 3, false, 100 + VR_GUIDE_WAIT_MSEC, 0.0f );
	Check( show.shown && show.alpha == 0.0f, "a clock set back by a load only starts the wait again" );
}

int main( void ) {
	TestGuideMagazine();
	TestGuideShotgun();
	TestGuideShows();
	TestMagazine();
	TestRunDry();
	TestPutBack();
	TestNothingToGain();
	TestDropFresh();
	TestPump();
	TestShells();
	TestOtherGuns();
	TestNearest();
	TestLoadedElsewhere();
	TestPouch();
	std::printf( "VR reload core: all checks passed\n" );
	return 0;
}
