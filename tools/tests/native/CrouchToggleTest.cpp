// Copyright (C) 2026 DarkMatter Productions. GPL-3.0-or-later.
// Toggle Crouch (in_toggleCrouch): the production toggle, exercised without the
// engine. It proves that each press of Crouch switches once however long it is
// held, that a press of Jump ends the crouch and rises on the same usercmd,
// that a Jump still held leaves a Crouch in the air alone, and that without the
// option Crouch and Jump cancel each other as they always did.
#include "src/framework/CrouchToggle.h"
#include <cstdio>
#include <cstdlib>

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value); std::exit(1); } } while (0)

// The usercmd's vertical axis as idUsercmdGenLocal::KeyMove and BuildSeatUsercmd set it.
static int Tick(openq4::CrouchToggle &toggle, bool crouch, bool jump, bool option) {
	toggle.Update(crouch, jump, option);
	return (jump ? 127 : 0) - (toggle.on ? 127 : 0);
}

int main() {
	{
		// a press, held for a while, switches once; the next switches back
		openq4::CrouchToggle toggle;
		CHECK(Tick(toggle, false, false, true) == 0);
		for (int i = 0; i < 30; ++i) {
			CHECK(Tick(toggle, true, false, true) == -127);
		}
		for (int i = 0; i < 30; ++i) {
			CHECK(Tick(toggle, false, false, true) == -127);
		}
		for (int i = 0; i < 30; ++i) {
			CHECK(Tick(toggle, true, false, true) == 0);
		}
		CHECK(Tick(toggle, false, false, true) == 0);
	}
	{
		// Jump from a crouch rises at once and leaves the player standing
		openq4::CrouchToggle toggle;
		(void)Tick(toggle, true, false, true);
		CHECK(Tick(toggle, false, false, true) == -127);
		for (int i = 0; i < 30; ++i) {
			CHECK(Tick(toggle, false, true, true) == 127);
		}
		CHECK(Tick(toggle, false, false, true) == 0);

		// also while the press that made the crouch is still down
		CHECK(Tick(toggle, true, false, true) == -127);
		CHECK(Tick(toggle, true, true, true) == 127);
		CHECK(Tick(toggle, true, false, true) == 0);
		CHECK(Tick(toggle, false, false, true) == 0);

		// both pressed at once: the jump wins
		CHECK(Tick(toggle, true, true, true) == 127);
		CHECK(Tick(toggle, false, false, true) == 0);
	}
	{
		// Crouch in the air, Jump still held from the take-off: it stays on
		openq4::CrouchToggle toggle;
		CHECK(Tick(toggle, false, true, true) == 127);
		CHECK(Tick(toggle, true, true, true) == 0);
		CHECK(toggle.on);
		CHECK(Tick(toggle, false, true, true) == 0);
		CHECK(Tick(toggle, false, false, true) == -127);
	}
	{
		// without the option: the button itself, and it cancels Jump as before
		openq4::CrouchToggle toggle;
		CHECK(Tick(toggle, true, false, false) == -127);
		CHECK(Tick(toggle, true, true, false) == 0);
		CHECK(Tick(toggle, true, false, false) == -127);
		CHECK(Tick(toggle, false, false, false) == 0);

		// turned off while crouched: the player stands
		CHECK(Tick(toggle, true, false, true) == -127);
		CHECK(Tick(toggle, false, false, true) == -127);
		CHECK(Tick(toggle, false, false, false) == 0);
	}
	{
		// a new map starts standing
		openq4::CrouchToggle toggle;
		(void)Tick(toggle, true, false, true);
		toggle.Clear();
		CHECK(!toggle.on);
		CHECK(Tick(toggle, false, false, true) == 0);
	}
	std::puts("crouch toggle: ok");
	return 0;
}
