// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
#ifndef OPENQ4_CROUCH_TOGGLE_H
#define OPENQ4_CROUCH_TOGGLE_H

/*
Toggle Crouch (in_toggleCrouch): each press of Crouch switches between
crouching and standing, on a key, a controller button or a touch button.

Crouch and Jump share one axis of the usercmd, crouch down and jump up, so a
crouch left on cancelled every Jump: the player stood up for as long as Jump
was held, never left the ground and crouched again when it was let go. The
same press could not swim up or leave a vehicle. A press of Jump therefore
ends the crouch and acts at once. Only the press does: with Jump still held
from the last hop, Crouch works in the air as it does on a held key.

Pure, so tools/tests/native/CrouchToggleTest.cpp checks it without the engine.
*/
namespace openq4 {

struct CrouchToggle {
	bool on = false;			// the player crouches

	void Clear() {
		*this = CrouchToggle();
	}

	// One usercmd's buttons. Without the option the crouch is the button itself.
	void Update( bool crouch, bool jump, bool toggle ) {
		if ( !toggle ) {
			on = crouch;
		} else {
			if ( crouch && !crouchHeld ) {
				on = !on;
			}
			if ( jump && !jumpHeld ) {
				on = false;
			}
		}
		crouchHeld = crouch;
		jumpHeld = jump;
	}

private:
	bool crouchHeld = false;
	bool jumpHeld = false;
};

}	// namespace openq4

#endif	// OPENQ4_CROUCH_TOGGLE_H
